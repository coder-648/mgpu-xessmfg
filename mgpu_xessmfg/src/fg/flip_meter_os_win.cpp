// ============================================================================
//  mgpu_xessmfg / src / fg / flip_meter_os_win.cpp   （Windows 专用）
//  **OptiScaler flip meter lane**：绝对网格（PlanConstantRate）+ 闭环跟随（FlipOsFollow）
//  + GPU fence gate。与 FSR3 / 驱动级两条 lane 完全独立（不共享状态、不复用代码）。
// ============================================================================
#ifndef NOMINMAX
#define NOMINMAX
#endif
#include <windows.h>
#include <d3d12.h>
#include <dxgi.h>
#include <wrl/client.h>

#include "flip_meter_os_win.h"

#ifdef _WIN32

#include <algorithm>
#include <atomic>
#include <cstdio>
#include <cstdlib>
#include <mutex>
#include <thread>

#include "mgpu/runtime/flip_os_plan.h"

namespace mgpu::fg::flip_meter_os {
namespace {

using Microsoft::WRL::ComPtr;
using mgpu::runtime::FlipOsFollow;

constexpr size_t  kItemCapacity = 64;
constexpr size_t  kArrivalRing = 16;
constexpr uint32_t kMaxPlanFrames = 8;          // OptiScaler: MaxConstantFrames
constexpr uint32_t kGroupDrainSteps = 32;       // OptiScaler: GroupDrainSteps
constexpr size_t  kSentRing = 64;
constexpr int64_t kSpinNs = 300000;
constexpr int64_t kStaleNs = 50000000;

LARGE_INTEGER g_freq{};
inline int64_t NowNs() noexcept {
    LARGE_INTEGER now{};
    if (!QueryPerformanceCounter(&now) || g_freq.QuadPart <= 0) return 0;
    return (now.QuadPart / g_freq.QuadPart) * 1000000000LL +
           (now.QuadPart % g_freq.QuadPart) * 1000000000LL / g_freq.QuadPart;
}
inline int64_t QpcToNs(int64_t qpc) noexcept {
    return g_freq.QuadPart > 0 ? qpc * 1000000000LL / g_freq.QuadPart : 0;
}

#ifdef _MSC_VER
#define OS_TRY __try
#define OS_EXCEPT __except (EXCEPTION_EXECUTE_HANDLER)
#else
#define OS_TRY if (true)
#define OS_EXCEPT if (false)
#endif

bool ResolveQueue(void* ctx, ComPtr<ID3D12CommandQueue>& out, const char** why) noexcept {
    if (ctx == nullptr) { *why = "null_ctx"; return false; }
    uintptr_t queuePtr = 0;
    OS_TRY {
        const auto* p = static_cast<const uint8_t*>(ctx);
        queuePtr = *reinterpret_cast<const uintptr_t*>(p + 0x10);
        if (queuePtr == 0 && *reinterpret_cast<const uint32_t*>(p) == 0x47466558u) {
            const uintptr_t impl = *reinterpret_cast<const uintptr_t*>(p + 8);
            if (impl != 0) {
                const uintptr_t chain = *reinterpret_cast<const uintptr_t*>(
                    reinterpret_cast<const uint8_t*>(impl) + 8);
                if (chain != 0) {
                    queuePtr = *reinterpret_cast<const uintptr_t*>(
                        reinterpret_cast<const uint8_t*>(chain) + 0x28);
                }
            }
        }
    } OS_EXCEPT { queuePtr = 0; }
    if (queuePtr == 0) { *why = "queue_layout"; return false; }
    bool direct = false;
    OS_TRY {
        direct = reinterpret_cast<ID3D12CommandQueue*>(queuePtr)->GetDesc().Type
            == D3D12_COMMAND_LIST_TYPE_DIRECT;
    } OS_EXCEPT { direct = false; }
    if (!direct) { *why = "queue_type"; return false; }
    out = reinterpret_cast<ID3D12CommandQueue*>(queuePtr);
    return true;
}

struct SentRecord {          // follow 需要的"这张输出发出去时的信息"
    uint64_t value{};
    uint64_t group{};
    uint32_t slot{};
    int64_t  target{};
};

struct Arrival { int64_t ns{}; uint32_t outputs{2}; };

struct Owner {
    ComPtr<ID3D12CommandQueue> queue;
    ComPtr<ID3D12Fence> gate;
    ComPtr<IDXGISwapChain> chain;
    HANDLE wake{}, timer{};
    std::mutex mutex;
    uint64_t items[kItemCapacity]{};     // 只存 gate 值（plan 由 meter 线程算）
    size_t itemHead{}, itemCount{};
    uint64_t issued{}, signaled{};
    std::atomic<bool> stop{}, failed{}, exited{};
    std::atomic<bool> reanchorRequested{};   // ★ k 变更 ⇒ 重锚网格
    std::atomic<int64_t> progressNs{};
    std::thread thread;
    bool installed{};
    uint32_t outputs{2};

    // 到达环（宿主线程写、meter 线程读）
    Arrival arrivals[kArrivalRing]{};
    std::atomic<uint32_t> arrivalHead{}, arrivalTail{};

    // 只在 meter 线程
    mgpu::runtime::FlipOsFollow follow{};
    int64_t periodNs{};
    bool    periodFixed{};      // ★ 绝对 T（MGPU_OS_PERIOD_NS）给定后不再从到达学
    // ★ S1：慢速率政策（代替逐批 EMA）——T 是**绝对**的，只在秒级按 3% 死区调整
    int64_t inMeanNs{};         // 批间隔慢速均值（EMA 1/32）
    int64_t policyHoldNs{};     // 上次调整 T 的时刻
    int64_t periodMinNs{8333333}, periodMaxNs{20833333};   // 1/VRR_max, 1/VRR_min
    int64_t planTicks[kMaxPlanFrames]{};
    uint32_t planCount{}, planIndex{};
    uint32_t groupSlot{};
    uint64_t groupId{};
    int64_t groupShiftNs{};
    int64_t leadNs{};            // ★ 闸门提前量（在 target − lead 就 Signal）；0 = 准时
    bool    noGate{};            // ★ 诊断：完全不挂闸门（纯直通），用来量闸门的代价
    int64_t latencyNs{};         // 流水延迟（一批）
    int64_t lateDebtNs{};
    int64_t lastArrivalNs{};
    int64_t nextTickNs{};
    int64_t lastTargetNs{};
    int64_t fallbackPeriodNs{};
    uint32_t planFrames{};
    double followGain{0.75};      // OptiScaler: Follow
    int64_t maxShiftNs{3000000};  // OptiScaler: MaxFollowShiftMs = 3.0
    std::atomic<int64_t> pubIntervalNs{}, pubWaitNs{}, pubLatencyNs{};
    std::atomic<uint64_t> outputsSent{}, late{}, groups{};

    // follow 用的"已发出"记录（meter 线程写、present_end 读）
    SentRecord sentRing[kSentRing]{};
    size_t sentHead{};
    uint64_t sentTail{};
    int64_t lastStatNs{};      // GetFrameStatistics 采样节流（它会阻塞到下一次显示统计）
};

Owner g;

// ---- meter 线程 -----------------------------------------------------------

bool PopArrival(Owner& o, Arrival& out) noexcept {
    const uint32_t tail = o.arrivalTail.load(std::memory_order_relaxed);
    if (tail == o.arrivalHead.load(std::memory_order_acquire)) return false;
    out = o.arrivals[tail % kArrivalRing];
    o.arrivalTail.store(tail + 1u, std::memory_order_release);
    return true;
}

// 用 OptiScaler 的 `PlanConstantRate` 为这一批算内容时刻（绝对网格，phase 跨批累加）。
void PlanBatch(Owner& o, int64_t arrivalNs, uint32_t k) noexcept {
    const uint32_t kk = k ? k : 1u;
    const int64_t interval = o.lastArrivalNs > 0 ? arrivalNs - o.lastArrivalNs : 0;
    // ★ S1（2026-12-08）：T 必须是**绝对**的，数值由**慢速率政策**给出，绝不逐批跟随。
    //   逐批 EMA 会让 T 在 9.9~16.4ms 之间漂（±25%），Follow 失去参考量，网格与供给脱节。
    //   这里：① 慢均值（EMA 1/32）估计供给；② 只在 500ms 节拍、越过 3% 死区时按 ≤5%/次 调整。
    if (interval > 0 && interval > 1000000 && interval < 100000000) {
        o.inMeanNs = (o.inMeanNs <= 0) ? interval : o.inMeanNs + (interval - o.inMeanNs) / 64;
    }
    if (o.periodFixed) {
        // 宿主给了绝对值（= OptiScaler 的 SetTargetFps）：永不修改
    } else if (!o.periodFixed) {
        int64_t want = o.inMeanNs > 0 ? (o.inMeanNs / int64_t(kk))
                                      : (o.fallbackPeriodNs > 0 ? o.fallbackPeriodNs / int64_t(kk) : 8000000);
        if (want < o.periodMinNs) want = o.periodMinNs;
        if (want > o.periodMaxNs) want = o.periodMaxNs;
        if (o.periodNs <= 0) {
            o.periodNs = want;
            o.policyHoldNs = arrivalNs;
            std::printf("[fg] flip meter OS: T policy init %.3fms (in=%.2fms k=%u)\n",
                        double(o.periodNs) / 1e6, double(o.inMeanNs) / 1e6, kk);
            std::fflush(stdout);
        } else if (arrivalNs - o.policyHoldNs > 1000000000LL) {     // 1s 节拍（放慢，避免 ±0.3ms 振荡）
            int64_t diff = want - o.periodNs;
            const int64_t dead = o.periodNs / 20;                   // 5% 死区（> 抖动幅度）
            if (diff > dead || diff < -dead) {
                const int64_t stepMax = o.periodNs / 20;            // 每次 ≤5%
                if (diff > stepMax) diff = stepMax;
                if (diff < -stepMax) diff = -stepMax;
                o.periodNs += diff;
                o.policyHoldNs = arrivalNs;
                std::printf("[fg] flip meter OS: T policy %.3f -> %.3fms (in=%.2fms k=%u)\n",
                            double(o.periodNs - diff) / 1e6, double(o.periodNs) / 1e6,
                            double(o.inMeanNs) / 1e6, kk);
                std::fflush(stdout);
            }
        }
    }
    // 一批的流水延迟 = k·T；偏离太大就重锚（避免卡住）
    const int64_t batchNs = o.periodNs * int64_t(kk);
    o.latencyNs = batchNs;      // 流水延迟恒 = k·T（随政策微调，绝不残留旧值）
    o.pubIntervalNs.store(o.periodNs, std::memory_order_relaxed);

    const int64_t est = interval > 0 ? interval : o.periodNs * int64_t(k ? k : 1);
    float positions[kMaxPlanFrames]{};
    int64_t offsets[kMaxPlanFrames]{};
    int64_t phase = o.nextTickNs;                          // = PlanConstantRate 的 phase
    const uint32_t n = mgpu::runtime::PlanConstantRate(phase, est, o.periodNs,
                                                       positions, kMaxPlanFrames, offsets);
    o.nextTickNs = phase;

    const int64_t start = o.lastArrivalNs > 0 ? o.lastArrivalNs : arrivalNs - est;
    o.planFrames = (k ? k : 1u) < kMaxPlanFrames ? (k ? k : 1u) : kMaxPlanFrames;
    o.planCount = (std::min)(n, o.planFrames);
    if (o.planCount == 0) o.planCount = 1;
    for (uint32_t i = 0; i < o.planCount; ++i) o.planTicks[i] = start + offsets[i];
    for (uint32_t i = o.planCount; i < o.planFrames; ++i) {
        o.planTicks[i] = o.planTicks[i - 1] + o.periodNs;
    }
    o.planIndex = 0;
    o.groupSlot = 0;
    o.lastArrivalNs = arrivalNs;
}

void MeterThread() noexcept {
    SetThreadPriority(GetCurrentThread(), THREAD_PRIORITY_TIME_CRITICAL);
    Owner& o = g;
    for (;;) {
        if (o.stop.load(std::memory_order_acquire) || o.failed.load(std::memory_order_acquire)) break;
        // ★ k 变更后重锚：旧 k 的 ticks/相位/follow 全部作废（否则换挡会留 7ms 永久惩罚）
        if (o.reanchorRequested.exchange(false, std::memory_order_acq_rel)) {
            o.follow.Reset();
            o.planIndex = o.planCount = 0;
            o.planFrames = 1;
            o.groupSlot = 0;
            o.nextTickNs = 0;
            o.lastTargetNs = 0;
            o.lateDebtNs = 0;
            o.lastStatNs = 0;
            o.lastArrivalNs = 0;
        }

        // 先吃到达（可能一次来多批）
        Arrival a{};
        if (PopArrival(o, a)) { PlanBatch(o, a.ns, a.outputs); continue; }

        uint64_t value = 0;
        bool have = false;
        {
            std::lock_guard<std::mutex> lock(o.mutex);
            if (o.itemCount != 0) {
                value = o.items[o.itemHead];
                o.itemHead = (o.itemHead + 1) % kItemCapacity;
                --o.itemCount;
                have = true;
            }
        }
        if (!have) { WaitForSingleObject(o.wake, 20); continue; }

        // 本帧的内容时刻（绝对网格）
        if (o.planIndex >= o.planFrames) {
            const int64_t base = o.lastTargetNs > 0 ? o.lastTargetNs : NowNs();
            o.planTicks[0] = base + o.periodNs;
            o.planFrames = 1;
            o.planCount = 1;
            o.planIndex = 0;
            o.groupSlot = 0;
            ++o.groupId;
        }
        const int64_t contentNs = o.planTicks[o.planIndex];
        if (o.noGate) {                                  // 诊断：不挂闸门（立刻 Signal）
            std::lock_guard<std::mutex> lock(o.mutex);
            if (!o.exited && o.gate != nullptr && SUCCEEDED(o.gate->Signal(value))) o.signaled = value;
            o.outputsSent.fetch_add(1, std::memory_order_relaxed);
            o.progressNs.store(NowNs(), std::memory_order_relaxed);
            if (++o.groupSlot >= o.planFrames) { o.groupSlot = 0; o.planIndex = 0; ++o.groupId; }
            else { ++o.planIndex; }
            continue;
        }

        // 组（= 一个输入批的 k 张）：组首做 follow 校正（OptiScaler: StartGroup → shift）
        if (o.planIndex == 0 && o.follow.Group() != o.groupId) {
            const auto ended = o.follow.StartGroup(o.groupId, contentNs + o.latencyNs);
            if (ended.valid) {
                const int64_t raw = int64_t(o.followGain * double(ended.offset - ended.usual));
                o.groupShiftNs = (std::clamp)(raw, -o.maxShiftNs, o.maxShiftNs);
            } else {
                o.groupShiftNs = 0;
            }
            o.follow.SetShift(o.groupShiftNs);
            o.groups.fetch_add(1, std::memory_order_relaxed);
        }

        int64_t target = contentNs + o.latencyNs + o.groupShiftNs;
        const int64_t now = NowNs();
        // 目标过远（重锚后 plan 还停在老网格）⇒ 按 period 就地重排，绝不长时间空等
        const int64_t horizon = o.periodNs * int64_t(o.planFrames ? o.planFrames : 1u) * 2;
        if (horizon > 0 && target - now > horizon) {
            o.planTicks[o.planIndex] = now - o.latencyNs;
            target = now;
        }

        // ★ S3（2026-12-08）：落后时**整体前移网格**，而不是"记债慢慢还"。
        //   旧实现把落后当债务按 period/32 泄流 ⇒ 只要供给≈1/T，落后就永久保留
        //   ⇒ GPU 闸门变成对 app 的持续反压（真机 present 14~16ms、acq<in）。
        //   上游/FSR3 的语义是：错过槽位就按就绪放行，**时间线从那里继续**（不追赶、不欠债）。
        //   Follow（闭环）随后把这个相位偏置慢慢拉回来。
        if (target < now) {
            const int64_t slip = now - target;
            o.lateDebtNs = slip;                                  // 仅作遥测
            o.late.fetch_add(1, std::memory_order_relaxed);
            if (slip > o.periodNs / 4) {                          // 真的落后：整条网格前移
                o.nextTickNs += slip;
                for (uint32_t i = o.planIndex; i < o.planFrames; ++i) o.planTicks[i] += slip;
            }
            target = now;
        } else {
            o.lateDebtNs = 0;
        }

        const int64_t signalAt = target - o.leadNs;
        while (signalAt > NowNs()) {
            const int64_t left = signalAt - NowNs();
            if (left > kSpinNs && o.timer != nullptr) {
                LARGE_INTEGER due{};
                due.QuadPart = -static_cast<LONGLONG>((left - kSpinNs) / 100);
                if (due.QuadPart < 0 && SetWaitableTimer(o.timer, &due, 0, nullptr, nullptr, FALSE)) {
                    WaitForSingleObject(o.timer, 8);
                    continue;
                }
            }
            for (int i = 0; i < 64; ++i) YieldProcessor();
        }

        const uint64_t group = o.groupId;
        const uint32_t slot = o.groupSlot;
        if (o.gate != nullptr) {
            std::lock_guard<std::mutex> lock(o.mutex);
            if (!o.exited && SUCCEEDED(o.gate->Signal(value))) o.signaled = value;
            o.sentRing[o.sentHead] = SentRecord{value, group, slot, target};
            o.sentHead = (o.sentHead + 1u) % kSentRing;
        }
        const int64_t actual = NowNs();
        o.lastTargetNs = target;
        o.pubWaitNs.store(actual > target ? actual - target : 0, std::memory_order_relaxed);
        o.pubLatencyNs.store(o.latencyNs, std::memory_order_relaxed);
        o.outputsSent.fetch_add(1, std::memory_order_relaxed);
        o.progressNs.store(actual, std::memory_order_relaxed);

        if (++o.groupSlot >= o.planFrames) {
            o.groupSlot = 0;
            o.planIndex = 0;
            ++o.groupId;
        } else {
            ++o.planIndex;
        }
    }
}

int64_t EnvNs(const char* name) noexcept {
    const char* e = std::getenv(name);
    if (e == nullptr || e[0] == '\0') return 0;
    const long long v = std::atoll(e);
    return v > 0 ? static_cast<int64_t>(v) : 0;
}
double EnvF(const char* name) noexcept {
    const char* e = std::getenv(name);
    if (e == nullptr || e[0] == '\0') return -1.0;
    return std::atof(e);
}

}  // namespace

bool install(const mgpu::fg::flip_meter::InstallDesc& desc, const char** err) noexcept {
    if (g.installed) return true;
    if (!QueryPerformanceFrequency(&g_freq) || g_freq.QuadPart <= 0) {
        if (err) *err = "qpc";
        return false;
    }
    const char* why = nullptr;
    if (!ResolveQueue(desc.ctx, g.queue, &why)) { if (err) *err = why; return false; }

    ComPtr<ID3D12Device> held;
    ID3D12Device* dev = reinterpret_cast<ID3D12Device*>(desc.device);
    if (dev == nullptr) {
        ID3D12Device* raw = nullptr;
        if (FAILED(g.queue->GetDevice(IID_PPV_ARGS(&raw))) || raw == nullptr) {
            if (err) *err = "queue_device";
            return false;
        }
        held.Attach(raw);
        dev = held.Get();
    }
    if (FAILED(dev->CreateFence(0, D3D12_FENCE_FLAG_NONE, IID_PPV_ARGS(&g.gate)))) {
        if (err) *err = "fence";
        g.gate.Reset();
        return false;
    }
    g.wake = CreateEventW(nullptr, FALSE, FALSE, nullptr);
    if (g.wake == nullptr) { if (err) *err = "event"; return false; }
    g.timer = CreateWaitableTimerExW(nullptr, nullptr, CREATE_WAITABLE_TIMER_HIGH_RESOLUTION,
                                     TIMER_ALL_ACCESS);
    if (desc.swapchain != nullptr) {
        g.chain = reinterpret_cast<IDXGISwapChain*>(desc.swapchain);   // 只用于 GetFrameStatistics
    }
    {
        std::lock_guard<std::mutex> lock(g.mutex);
        g.follow.Reset();
        g.outputs = desc.outputs >= 2u ? desc.outputs : 2u;
        g.periodNs = EnvNs("MGPU_OS_PERIOD_NS");
        g.periodFixed = (g.periodNs > 0);
        {
            // VRR 区间（与 host 同源：MGPU_VRR_MAX_HZ / MGPU_VRR_MIN_HZ，默认 120/48）
            const double maxHz = [] { const char* e = std::getenv("MGPU_VRR_MAX_HZ"); const double v = e ? std::atof(e) : 0.0; return v > 20.0 ? v : 120.0; }();
            const double minHz = [] { const char* e = std::getenv("MGPU_VRR_MIN_HZ"); const double v = e ? std::atof(e) : 0.0; return v > 20.0 ? v : 48.0; }();
            g.periodMinNs = static_cast<int64_t>(1e9 / maxHz);
            g.periodMaxNs = static_cast<int64_t>(1e9 / minHz);
            g.inMeanNs = 0;
            g.policyHoldNs = 0;
        }
        g.latencyNs = EnvNs("MGPU_OS_LATENCY_NS");
        if (const int64_t ns = EnvNs("MGPU_OS_GATE_LEAD_NS"); ns > 0 && ns <= 8000000) g.leadNs = ns;
        { const char* e = std::getenv("MGPU_OS_NOGATE"); g.noGate = (e != nullptr && e[0] == '1'); }
        if (const double f = EnvF("MGPU_OS_FOLLOW"); f >= 0.0 && f <= 1.0) g.followGain = f;
        if (const int64_t ms = EnvNs("MGPU_OS_MAX_SHIFT_MS"); ms > 0 && ms <= 50) g.maxShiftNs = ms * 1000000;
        g.planCount = g.planIndex = 0;
        g.planFrames = 1;
        g.groupSlot = 0;
        g.groupId = 0;
        g.groupShiftNs = g.lateDebtNs = g.lastArrivalNs = g.nextTickNs = g.lastTargetNs = 0;
        g.itemHead = g.itemCount = 0;
        g.issued = g.signaled = 0;
        g.sentHead = 0;
        g.sentTail = 0;
        g.lastStatNs = 0;
        g.arrivalHead.store(0, std::memory_order_relaxed);
        g.arrivalTail.store(0, std::memory_order_relaxed);
        g.outputsSent.store(0, std::memory_order_relaxed);
        g.late.store(0, std::memory_order_relaxed);
        g.groups.store(0, std::memory_order_relaxed);
        g.exited.store(false, std::memory_order_release);
        g.stop.store(false, std::memory_order_release);
        g.failed.store(false, std::memory_order_release);
        g.progressNs.store(NowNs(), std::memory_order_relaxed);
        std::printf("[fg] flip meter OS: OptiScaler plan+follow (k=%u, follow=%.2f, maxShift=%.1fms, "
                    "period=%.3fms)\n",
                    static_cast<unsigned>(g.outputs), g.followGain, double(g.maxShiftNs) / 1e6,
                    double(g.periodNs) / 1e6);
        std::fflush(stdout);
    }
    g.installed = true;
    g.thread = std::thread(MeterThread);
    return true;
}

void uninstall() noexcept {
    if (!g.installed) return;
    g.stop.store(true, std::memory_order_release);
    if (g.wake != nullptr) SetEvent(g.wake);
    if (g.thread.joinable()) g.thread.join();
    {
        std::lock_guard<std::mutex> lock(g.mutex);
        g.itemHead = g.itemCount = 0;
        if (g.issued != 0 && g.gate != nullptr) g.gate->Signal(g.issued);
        g.signaled = g.issued;
        g.exited.store(true, std::memory_order_release);
    }
    if (g.wake != nullptr) { CloseHandle(g.wake); g.wake = nullptr; }
    if (g.timer != nullptr) { CloseHandle(g.timer); g.timer = nullptr; }
    g.gate.Reset();
    g.queue.Reset();
    g.chain.Reset();
    g.installed = false;
}

bool live() noexcept { return g.installed; }

bool before_present(uint32_t /*generated*/, uint32_t /*index*/, bool /*real*/,
                    uint32_t /*sync*/, uint32_t /*flags*/) noexcept {
    if (!g.installed || g.failed.load(std::memory_order_acquire) ||
        g.stop.load(std::memory_order_acquire)) {
        return false;
    }
    std::lock_guard<std::mutex> lock(g.mutex);
    if (g.exited.load(std::memory_order_relaxed)) return false;
    if (g.issued > g.signaled &&
        NowNs() - g.progressNs.load(std::memory_order_relaxed) > kStaleNs * 8) {
        if (g.gate != nullptr) g.gate->Signal(g.issued);
        g.signaled = g.issued;
        g.failed.store(true, std::memory_order_release);
        return false;
    }
    if (g.itemCount == kItemCapacity) return false;
    const uint64_t value = g.issued + 1;
    g.items[(g.itemHead + g.itemCount) % kItemCapacity] = value;
    ++g.itemCount;
    if (FAILED(g.queue->Wait(g.gate.Get(), value))) {
        --g.itemCount;
        g.failed.store(true, std::memory_order_release);
        return false;
    }
    g.issued = value;
    SetEvent(g.wake);
    return true;
}

// ★ 闭环采样：Present 之后问交换链"这张到底什么时候上屏"，喂给 FlipOsFollow。
void present_end(bool gated, int64_t /*entered_ns*/, int64_t /*returned_ns*/) noexcept {
    if (!gated || !g.installed || g.chain == nullptr) return;
    SentRecord rec{};
    {
        std::lock_guard<std::mutex> lock(g.mutex);
        if (g.sentTail >= g.sentHead) return;                 // 没有待配对的记录
        rec = g.sentRing[g.sentTail % kSentRing];
        ++g.sentTail;
    }
    if (rec.value == 0) return;
    UINT count = 0;
    if (SUCCEEDED(g.chain->GetLastPresentCount(&count))) {
        g.follow.Sent(count, rec.slot, rec.target);
    }
    // ★ GetFrameStatistics 会**阻塞**到下一次显示统计（实测给 present 加了 ~1.5 帧 ⇒ 14~16ms）。
    //   所以按半个周期节流采样；GetLastPresentCount 很便宜，每帧都问。
    const int64_t statNow = NowNs();
    // 它要等**下一帧被显示**才返回（实测每次 ~1 帧 ⇒ present 涨到 8ms）。
    // Follow 不需要每帧样本：50ms 一次足够（OptiScaler 也是每组一次，且在 presenter 线程里）。
    int64_t statGap = (g.periodNs > 0 ? g.periodNs * 8 : 64000000);
    if (statGap < 50000000) statGap = 50000000;
    if (statNow - g.lastStatNs >= statGap) {
        g.lastStatNs = statNow;
        DXGI_FRAME_STATISTICS stats{};
        if (SUCCEEDED(g.chain->GetFrameStatistics(&stats)) && stats.SyncQPCTime.QuadPart != 0) {
            g.follow.Displayed(stats.PresentCount, QpcToNs(stats.SyncQPCTime.QuadPart),
                               g.periodNs > 0 ? g.periodNs : 8000000);
        }
    }
}

void note_present() noexcept {}

void set_batch_submit(int64_t submit_ns, uint32_t outputs) noexcept {
    if (!g.installed || submit_ns <= 0) return;
    const uint32_t head = g.arrivalHead.load(std::memory_order_relaxed);
    if (head - g.arrivalTail.load(std::memory_order_acquire) >= kArrivalRing) return;
    g.arrivals[head % kArrivalRing] = Arrival{submit_ns, outputs >= 2u ? outputs : 2u};
    g.arrivalHead.store(head + 1u, std::memory_order_release);
    if (outputs >= 2u && g.outputs != outputs) g.outputs = outputs;
}

void set_source_period_ns(int64_t ns) noexcept { if (ns > 0) g.fallbackPeriodNs = ns; }

void reanchor() noexcept { g.reanchorRequested.store(true, std::memory_order_release); }
void set_capacity(uint32_t /*buffers*/) noexcept {}

void reset() noexcept {
    std::lock_guard<std::mutex> lock(g.mutex);
    g.follow.Reset();
    g.periodNs = g.periodFixed ? g.periodNs : 0;
    g.planCount = g.planIndex = 0;
    g.planFrames = 1;
    g.groupSlot = 0;
    g.groupShiftNs = g.lateDebtNs = g.lastArrivalNs = g.nextTickNs = g.lastTargetNs = 0;
    g.sentHead = 0;
    g.sentTail = 0;
}

Stats stats() noexcept {
    Stats s{};
    s.live = g.installed;
    s.lane = mgpu::fg::flip_meter::Lane::OptiScaler;
    s.outputs = g.outputsSent.load(std::memory_order_relaxed);
    s.batches = g.groups.load(std::memory_order_relaxed);
    s.late_outputs = g.late.load(std::memory_order_relaxed);
    s.interval_ns = g.pubIntervalNs.load(std::memory_order_relaxed);
    s.latency_ns = g.pubLatencyNs.load(std::memory_order_relaxed);
    s.last_wait_ns = g.pubWaitNs.load(std::memory_order_relaxed);
    return s;
}

}  // namespace mgpu::fg::flip_meter_os

#endif  // _WIN32


