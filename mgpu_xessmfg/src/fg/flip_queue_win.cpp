// ============================================================================
//  mgpu_xessmfg / src / fg / flip_queue_win.cpp   （Windows 专用）
//
//  ⚠ 路线 A / M5：**回退专用**（fallback only）—— 主线是上游 `sdk_pacing`
//    （见 mfg_pacing_host.h）。只有 `MGPU_XEFG_PACING=self`、上游失败、或构建里
//    没有 MFG-Unlocker 上游树时才会走到这里。
//
//  flip queue（见 include/mgpu/fg/flip_queue.h 与 docs/findings/FLIP_QUEUE_MFG_UNLOCKER.md）。
//  逐行对照 MFG-Unlocker V1.7.1 source/native/xess/sdk_pacing.cpp 的 QueueThread /
//  GateBeforePresent / GateLead / PollGatePass，做了三处简化（都在文档里写清）：
//    1) 只有**一个 owner**（宿主唯一的 XeFG 上下文），不需要 owner 列表；
//    2) 批首用 burst 的插帧数 + 批内序号识别，不需要 hook 0x220db2 / 读栈帧；
//    3) 不接 NVIDIA driver flip metering（我们这条是 AMD；有 metered 时按"全帧 gate"处理）。
// ============================================================================
#ifndef NOMINMAX
#define NOMINMAX
#endif
#include <windows.h>
#include <d3d12.h>
#include <dxgi1_6.h>
#include <wrl/client.h>

#include "mgpu/fg/flip_queue.h"
#ifdef _WIN32

#include <algorithm>
#include <array>
#include <atomic>
#include <cstdio>
#include <cstring>
#include <mutex>
#include <thread>

#include "mgpu/runtime/flip_batch.h"
#include "mgpu/runtime/flip_buffer_clock.h"

namespace mgpu::fg::flip_queue {
namespace {

using Microsoft::WRL::ComPtr;
using Clock = mgpu::runtime::FlipBufferClock;

LARGE_INTEGER g_freq{};
inline int64_t NowNs() noexcept {
    LARGE_INTEGER now{};
    if (!QueryPerformanceCounter(&now) || g_freq.QuadPart <= 0) return 0;
    return (now.QuadPart / g_freq.QuadPart) * 1000000000LL +
           (now.QuadPart % g_freq.QuadPart) * 1000000000LL / g_freq.QuadPart;
}

// ---- 常量（与上游同名同值）-------------------------------------------------
constexpr int64_t  kSignalLead    = 500000;      // 闸门提前量未学到时 = 500 µs
#ifndef CREATE_WAITABLE_TIMER_HIGH_RESOLUTION
#define CREATE_WAITABLE_TIMER_HIGH_RESOLUTION 0x00000002
#endif
constexpr DWORD    kReadyTimeoutMs = 250;        // 等拷贝就绪的上限
constexpr int64_t  kStallNs       = 400000000;   // 看门狗：400 ms 无进展
constexpr uint64_t kCoupledPending = 2;          // 阻塞时至少还有这么多 Wait 才算"被我们顶住"
constexpr int64_t  kBacklogNs     = 1000000;     // 本批首张距上一批 Present 返回 <1 ms ⇒ presenter 积压
constexpr size_t   kItemCapacity  = 64;
constexpr int64_t  kMinimumTimerWaitNs = 50000;
constexpr int64_t  kPassPollNs    = 3000000;
constexpr uint32_t kPassSampling  = 8;           // 约 1/8 的输出采样闸门通过延迟

// 一条待放行的输出。
struct Item {
    uint64_t value{};
    uint32_t outputs{}, index{};
    bool     first{}, real{}, pass{}, coupled{};
    int64_t  submitNs{};
    // ★ F3：宿主线程（before_present）在批首就规划好本批的槽位，meter 线程只按表开闸。
    int64_t  releaseNs{};     // 本张输出的目标 flip 时刻（0 = 未规划，meter 用旧路径）
    int64_t  intervalNs{};    // 本批每输出间隔（批内后续帧按 firstSlot + index*interval）
    bool     planned{};
};

struct Owner {
    ComPtr<ID3D12CommandQueue> queue;
    ComPtr<ID3D12Fence> gate, ready, pass;
    HANDLE wake{};
    std::mutex mutex;
    std::array<Item, kItemCapacity> items{};
    size_t itemHead{}, itemCount{};
    uint64_t issued{};                       // 已排进队列的最大值（mutex）
    uint64_t signaled{};
    std::atomic<bool> stop{}, failed{}, exited{};
    std::atomic<int64_t> progressNs{};
    std::atomic<int64_t> returnedNs{};       // 上一次挂闸门的 Present 返回时刻
    std::atomic<bool> blocked{};             // 上一次挂闸门的 Present 在 native Present 里阻塞过
    std::atomic<int64_t> batchSubmitNs{};    // host 喂的本批交付时刻
    std::atomic<int64_t> lastWaitNs{};
    std::atomic<int64_t> lateOutputs{};
    // 只由 meter 线程写、其它线程读的"已发布"量（避免和 Plan() 抢同一对象）。
    std::atomic<int64_t> pubIntervalNs{}, pubTargetNs{}, pubLatencyNs{};
    std::atomic<int64_t> pubLeadNs{}, pubPassNs{}, pubMarginNs{};
    std::atomic<uint64_t> pubPassSamples{};
    std::mutex batchMutex;                   // 批次状态机：两个 presenting 线程可能并发
    std::atomic<bool> resetRequested{};      // host 线程请求复位（由 meter 线程执行）
    std::atomic<uint32_t> pendingCapacity{}; // host 线程改容量（由 meter 线程执行）
    std::atomic<int64_t>  pendingFloorNs{};  // F1：host 喂的"每输出间隔下限"（由 meter 线程执行）
    std::atomic<int64_t>  pendingSubmitNs{}; // F2a：批首时间戳（批首不被 gate 时由下一张承接）
    // ★ F2c（2026-12-08）：**批锚点环形队列**（单生产者=宿主线程，单消费者=meter 线程）。
    //   宿主每提交一帧真帧入队一个 handover 时刻；闸门在**每个批首**出队一个。
    //   XeFG 一批的呈现顺序里 real 帧不在首位，两者天然错开 ≥1 个批 —— 用 FIFO 才不会串批
    //   （用单个原子量时，批首读到的要么是 presenter 线程的 burst 时刻、要么是上一批残留）。
    static constexpr uint32_t kSubRing = 16;
    std::atomic<int64_t>  subRing[kSubRing]{};
    std::atomic<uint32_t> subHead{0}, subTail{0};
    // idlelatency.1（V1.7.3）：链的 maximum frame latency 只在**真的在出批**时抬到容量，
    // 连续 kIdlePresents 个"不属于任何批次"的 Present 后降回 XeFG 自己的值。
    ComPtr<IDXGISwapChain2> chain;
    std::mutex latencyMutex;
    uint32_t baseLatency{1}, capacityLatency{1};
    std::atomic<uint32_t> currentLatency{1};
    std::atomic<uint32_t> idlePresents{};
    std::atomic<uint32_t> latencyLogs{};
    // 上一批成功解析到的插帧数：批首那张（index 0）拿不到 burst 时用它开批，
    // 让时钟仍能拿到"批首 + outputs"（k 变了的那批会 layout 失败 → 自然重学）。
    uint32_t lastGenerated{};
    // 统计
    std::atomic<uint64_t> outputs{}, batches{}, refused{}, readyTimeouts{}, lateFirsts{}, deep{}, watchdog{};
    // 只在 meter 线程
    Clock clock{};
    mgpu::runtime::GatePassLead passLead{};
    mgpu::runtime::WaitMargin waitMargin{};
    mgpu::runtime::FlipBatchTracker batch{};
    std::atomic<int64_t> lastGateOpenNs{};   // F3：meter 写、宿主读 → 原子化
    // ★ F3（2026-12-08）：把"批规划"从 meter 线程搬到宿主线程。
    //   时钟对象不是线程安全的 → 加一把短锁做串行化（比迁移所有权风险小得多）。
    //   `MGPU_FQ_PLAN_ON_HOST=1` 才启用；默认关（走旧的 meter 内规划）。
    std::mutex clockMutex;
    bool planOnHost = false;
    std::atomic<int64_t> hostFirstSlot{};    // 本批首槽（宿主规划）
    std::atomic<int64_t> hostIntervalNs{};   // 本批每输出间隔
    uint32_t passRandom{0x9e3779b9u};
    std::thread thread;
    bool installed{};
};
Owner g_owner{};
std::atomic<bool> g_live{false};

// SEH：读 SDK 内部指针必须能容错（页面不可读时直接放弃，不崩）。
#ifdef _MSC_VER
#define FQ_TRY __try
#define FQ_EXCEPT __except (EXCEPTION_EXECUTE_HANDLER)
#else
#define FQ_TRY if (true)
#define FQ_EXCEPT if (false)
#endif

// XeFG 的 presentation queue。
//
// ⚠ 我们 Detour 的第一个参数（`ctx`）是 XeFG 的 **presenter**，不是 `XefgSwapChainD3D12CreateContext`
//   返回的 handle —— 证据：detour 里读 `presenter+0x340/0x341`（hardware/software pacing 标志）
//   与 `presenter+0x168`（ring）都与 MFG-Unlocker 的 presenter 布局一致。
//   所以队列直接取 **presenter+0x10**（mfg 的 GateBeforePresent 也是这么交叉校验的：
//   `owner.presenter+0x10 == chain+kChainQueue`）。
//   若传入的其实是 handle（magic 'XeFG'），退回 handle→implementation→chain(+0x28) 那条路。
bool ResolveQueue(void* ctx, ComPtr<ID3D12CommandQueue>& out, const char** why) noexcept {
    if (ctx == nullptr) { *why = "null_ctx"; return false; }
    uintptr_t queuePtr = 0;
    FQ_TRY {
        const auto* p = static_cast<const uint8_t*>(ctx);
        queuePtr = *reinterpret_cast<const uintptr_t*>(p + 0x10);   // presenter+0x10
        if (queuePtr == 0 && *reinterpret_cast<const uint32_t*>(p) == 0x47466558u) {
            const uintptr_t implementation = *reinterpret_cast<const uintptr_t*>(p + 8);
            if (implementation != 0) {
                const uintptr_t chain = *reinterpret_cast<const uintptr_t*>(
                    reinterpret_cast<const uint8_t*>(implementation) + 8);
                if (chain != 0) {
                    queuePtr = *reinterpret_cast<const uintptr_t*>(
                        reinterpret_cast<const uint8_t*>(chain) + 0x28);
                }
            }
        }
    } FQ_EXCEPT { queuePtr = 0; }
    if (queuePtr == 0) { *why = "queue_layout"; return false; }
    bool direct = false;
    FQ_TRY {
        direct = reinterpret_cast<ID3D12CommandQueue*>(queuePtr)->GetDesc().Type
            == D3D12_COMMAND_LIST_TYPE_DIRECT;
    } FQ_EXCEPT { direct = false; }
    if (!direct) { *why = "queue_type"; return false; }
    out = reinterpret_cast<ID3D12CommandQueue*>(queuePtr);
    return true;
}

// ---- 精确等待（高精度 timer 睡到目标 − 余量，只自旋余量）------------------
void PreciseSleepUntil(Owner& o, HANDLE timer, int64_t targetNs) noexcept {
    for (;;) {
        const int64_t now = NowNs();
        if (now <= 0 || now >= targetNs) return;
        if (o.stop.load(std::memory_order_acquire)) return;
        const int64_t left = targetNs - now;
        const int64_t guard = o.waitMargin.Margin();
        if (timer != nullptr && left > guard + kMinimumTimerWaitNs) {
            const int64_t sleepNs = left - guard;
            LARGE_INTEGER due{};
            due.QuadPart = -LONGLONG(sleepNs / 100);
            if (SetWaitableTimerEx(timer, &due, 0, nullptr, nullptr, nullptr, 0) &&
                WaitForSingleObject(timer, INFINITE) == WAIT_OBJECT_0) {
                o.waitMargin.Add(NowNs() - (now + sleepNs));
                continue;
            }
            if (left > 1500000) { Sleep(1); continue; }
        } else if (timer == nullptr && left > 1500000) {
            Sleep(1);
            continue;
        }
        for (int i = 0; i < 8; ++i) YieldProcessor();
    }
}

// 等拷贝就绪，但最迟等到 deadlineNs（槽位）：true = 已就绪（readyNs 填时刻），
// false = 到点（拷贝没好，闸门照开，GPU 自己会等拷贝）。
bool WaitReadyUntil(Owner& o, uint64_t value, int64_t deadlineNs, int64_t& readyNs) noexcept {
    readyNs = 0;
    const auto began = GetTickCount64();
    for (;;) {
        const uint64_t completed = o.ready->GetCompletedValue();
        if (completed == UINT64_MAX) { o.failed.store(true, std::memory_order_release); return false; }
        if (completed >= value) { readyNs = NowNs(); return readyNs != 0; }
        if (o.stop.load(std::memory_order_acquire) ||
            o.failed.load(std::memory_order_acquire)) return false;
        const int64_t now = NowNs();
        if (deadlineNs > 0 && now >= deadlineNs) return false;
        if (GetTickCount64() - began >= kReadyTimeoutMs) {
            o.readyTimeouts.fetch_add(1, std::memory_order_relaxed);
            return false;
        }
        if (deadlineNs > 0 && now > 0 && deadlineNs - now > 200000) {
            Sleep(0);   // 还早：让出 CPU（省一次定时器唤醒）
            continue;
        }
        for (int i = 0; i < 8; ++i) YieldProcessor();
    }
}

// 闸门提前量：学到过就用实测中位（钳 50 µs–2 ms），否则 500 µs。
int64_t GateLead(const Owner& o) noexcept {
    return o.passLead.Samples() >= mgpu::runtime::GatePassLead::kMinimumSamples
        ? o.passLead.Lead(kSignalLead) : kSignalLead;
}

// 采样一个闸门的"signal → 真被越过"延迟（presenting 线程已在 Wait 后 Signal 了 pass 栅栏）。
void PollGatePass(Owner& o, uint64_t value, int64_t signaledNs) noexcept {
    for (;;) {
        const uint64_t completed = o.pass->GetCompletedValue();
        const int64_t now = NowNs();
        if (completed == UINT64_MAX) return;
        if (completed >= value) {
            if (now > signaledNs) o.passLead.Add(now - signaledNs);
            return;
        }
        if (o.stop.load(std::memory_order_acquire) || now - signaledNs >= kPassPollNs) return;
        for (int i = 0; i < 16; ++i) YieldProcessor();
    }
}

// 释放所有已排队的 Wait（停机/看门狗）：之后不再 Signal 任何值。
void ReleaseAll(Owner& o) noexcept {
    if (o.exited) return;
    if (o.issued != 0) o.gate->Signal(o.issued);
    o.signaled = o.issued;
    o.exited = true;
}

// idlelatency.1：链的 maximum frame latency 只在需要时抬（整批要能排进链），闲时降回 XeFG 自己的。
// wanted 介于 baseLatency 与 capacityLatency 之间；只在值变化时调 DXGI（presenting 线程上，短调用）。
constexpr uint32_t kIdlePresents = 16;
void ApplyLatency(Owner& o, uint32_t wanted, const char* why) noexcept {
    if (!o.chain) return;
    if (wanted < o.baseLatency) wanted = o.baseLatency;
    if (wanted > o.capacityLatency) wanted = o.capacityLatency;
    std::lock_guard<std::mutex> lock(o.latencyMutex);
    const uint32_t current = o.currentLatency.load(std::memory_order_acquire);
    if (wanted == current) return;
    if (SUCCEEDED(o.chain->SetMaximumFrameLatency(wanted))) {
        o.currentLatency.store(wanted, std::memory_order_release);
        if (o.latencyLogs.fetch_add(1, std::memory_order_relaxed) < 16) {
            std::printf("[fg] flip queue latency: %u -> %u (base=%u capacity=%u, %s)\n",
                        current, wanted, o.baseLatency, o.capacityLatency, why);
            std::fflush(stdout);
        }
    }
}

// ---- meter 线程：唯一决定"什么时候开闸"的地方 ------------------------------
void MeterThread() noexcept {
    SetThreadPriority(GetCurrentThread(), THREAD_PRIORITY_TIME_CRITICAL);
    const HANDLE timer = CreateWaitableTimerExW(nullptr, nullptr,
                                                CREATE_WAITABLE_TIMER_HIGH_RESOLUTION,
                                                TIMER_ALL_ACCESS);
    Owner& o = g_owner;
    for (;;) {
        if (o.stop.load(std::memory_order_acquire) || o.failed.load(std::memory_order_acquire)) break;
        // host 线程的请求在这里执行（时钟与批次机只归 meter 线程所有）。
        if (o.resetRequested.exchange(false, std::memory_order_acq_rel)) {
            { std::lock_guard<std::mutex> cl(o.clockMutex); o.clock.Reset(); }
            {
                std::lock_guard<std::mutex> lock(o.batchMutex);
                o.batch.Reset();
            }
            o.lastGateOpenNs.store(0, std::memory_order_relaxed);
        }
        if (const uint32_t capacity = o.pendingCapacity.exchange(0, std::memory_order_acq_rel);
            capacity >= 2u) {
            { std::lock_guard<std::mutex> cl(o.clockMutex); o.clock.SetCapacity(capacity); }
            std::lock_guard<std::mutex> lock(o.batchMutex);
            o.batch.SetCapacity(capacity);
        }
        // F1：host 喂的"每输出间隔下限"（= 本批预算 / k）→ 时钟的 floor_
        if (const int64_t floorNs = o.pendingFloorNs.exchange(0, std::memory_order_acq_rel);
            floorNs > 0) {
            std::lock_guard<std::mutex> cl(o.clockMutex);
            o.clock.SetFloor(floorNs);
        }
        Item item{};
        bool have = false;
        {
            std::lock_guard<std::mutex> lock(o.mutex);
            if (o.itemCount != 0) {
                item = o.items[o.itemHead];
                o.itemHead = (o.itemHead + 1) % kItemCapacity;
                --o.itemCount;
                have = true;
            }
        }
        if (!have) {
            WaitForSingleObject(o.wake, 50);
            continue;
        }
        // 槽位（gate-ahead）：F3 走宿主线程预先规划好的 releaseNs；否则按当前时钟算。
        const int64_t slot = item.planned ? item.releaseNs : o.clock.Slot(item.first);
        const int64_t lead = GateLead(o);
        int64_t readyNs = 0;
        const bool ready = WaitReadyUntil(o, item.value, slot > 0 ? slot : 0, readyNs);
        int64_t committed = slot;
        if (ready && slot > 0) {
            committed = (std::min)(slot, readyNs + Clock::kMaximumHold);
            PreciseSleepUntil(o, timer, committed - lead);
        }
        const int64_t signaledNs = NowNs();
        if (committed > 0 && signaledNs > committed + lead) {
            o.lateOutputs.fetch_add(1, std::memory_order_relaxed);
        }
        HRESULT hr = E_FAIL;
        {
            std::lock_guard<std::mutex> lock(o.mutex);
            if (!o.exited) {
                hr = o.gate->Signal(item.value);
                if (SUCCEEDED(hr)) o.signaled = item.value;
            } else {
                hr = S_OK;
            }
        }
        if (item.pass && ready && SUCCEEDED(hr)) PollGatePass(o, item.value, signaledNs);
        if (ready) {
            // F3：宿主线程已经规划过（item.planned）→ meter 不再碰时钟，只回报实测。
            if (!item.planned) {
                // 没被 hold 的输出在 signal 后 pass 才 flip；被 hold 的在 release 才 flip。
                std::lock_guard<std::mutex> cl(o.clockMutex);
                o.clock.SetPassLatency(slot <= 0 ? o.passLead.Pass() : 0);
                const auto release = o.clock.Plan(readyNs, item.submitNs, item.first, item.outputs,
                                                  o.lastGateOpenNs.load(std::memory_order_relaxed),
                                                  item.coupled,
                                                  item.coupled && o.clock.Latency() > int64_t(item.outputs));
                static std::atomic<uint32_t> fq_item_dbg{0};
                if (item.first && fq_item_dbg.fetch_add(1, std::memory_order_relaxed) < 8) {
                    std::printf("[fg] fq batch: outputs=%u submit=%lld ready=%lld slot=%lld "
                                "interval=%lld held=%d late=%d\n",
                                item.outputs, static_cast<long long>(item.submitNs),
                                static_cast<long long>(readyNs), static_cast<long long>(slot),
                                static_cast<long long>(release.interval),
                                release.held ? 1 : 0, release.late ? 1 : 0);
                    std::fflush(stdout);
                }
                o.lastWaitNs.store(release.held ? release.ns - readyNs : 0, std::memory_order_relaxed);
                if (release.deep) o.deep.fetch_add(1, std::memory_order_relaxed);
                if (release.late) o.lateFirsts.fetch_add(1, std::memory_order_relaxed);
            } else {
                // F3 路径：只记"实际 signal 时刻 vs 规划槽位"的偏差
                if (slot > 0 && signaledNs > slot + GateLead(o)) {
                    o.lateOutputs.fetch_add(1, std::memory_order_relaxed);
                }
                o.lastWaitNs.store(slot > readyNs ? slot - readyNs : 0, std::memory_order_relaxed);
            }
        } else if (!item.planned) {
            std::lock_guard<std::mutex> cl(o.clockMutex);
            o.clock.Reset();     // 拷贝没赶上：本批节奏作废，下一批重新学
        }
        o.lastGateOpenNs.store(ready ? (std::max)(signaledNs, readyNs) : signaledNs,
                               std::memory_order_relaxed);
        o.progressNs.store(signaledNs, std::memory_order_relaxed);
        // 发布只读量（stats() 从这些原子读）
        {
            std::lock_guard<std::mutex> cl(o.clockMutex);
            o.pubIntervalNs.store(o.clock.Interval(), std::memory_order_relaxed);
            o.pubTargetNs.store(o.clock.Target(), std::memory_order_relaxed);
            o.pubLatencyNs.store(o.clock.Latency(), std::memory_order_relaxed);
        }
        o.pubLeadNs.store(lead, std::memory_order_relaxed);
        o.pubPassNs.store(o.passLead.Median(), std::memory_order_relaxed);
        o.pubMarginNs.store(o.waitMargin.Margin(), std::memory_order_relaxed);
        o.pubPassSamples.store(o.passLead.Samples(), std::memory_order_relaxed);
        if (FAILED(hr)) { o.failed.store(true, std::memory_order_release); break; }
    }
    if (timer != nullptr) CloseHandle(timer);
    {
        std::lock_guard<std::mutex> lock(o.mutex);
        o.itemHead = 0;
        o.itemCount = 0;
        ReleaseAll(o);
    }
}

}  // namespace
// ---------------------------------------------------------------------------
//  对外 API
// ---------------------------------------------------------------------------
bool install(void* ctx, void* device, void* queue, void* swapchain, uint32_t buffers, const char** err) {
    if (err) *err = nullptr;
    if (g_live.load(std::memory_order_acquire)) return true;
    if (!QueryPerformanceFrequency(&g_freq) || g_freq.QuadPart <= 0) {
        if (err) *err = "qpc";
        return false;
    }
    Owner& o = g_owner;
    const char* resolveErr = nullptr;
    if (!ResolveQueue(ctx, o.queue, &resolveErr)) {
        if (err) *err = resolveErr;
        return false;
    }
    // 诊断：XeFG 的 presentation queue 是否就是宿主初始化时给它的那条。
    if (queue != nullptr && reinterpret_cast<void*>(o.queue.Get()) != queue) {
        std::printf("[fg] flip queue: SDK queue %p differs from host queue %p (using SDK's)\n",
                    reinterpret_cast<void*>(o.queue.Get()), queue);
        std::printf("[fg]   the gate orders XeFG's flips; our own copies live on the other queue.\n");
        std::fflush(stdout);
    }
    ComPtr<ID3D12Device> heldDevice;
    ID3D12Device* dev = reinterpret_cast<ID3D12Device*>(device);
    if (dev == nullptr) {
        ID3D12Device* raw = nullptr;
        if (FAILED(o.queue->GetDevice(IID_PPV_ARGS(&raw))) || raw == nullptr) {
            if (err) *err = "queue_device";
            return false;
        }
        heldDevice.Attach(raw);
        dev = heldDevice.Get();
    }
    if (FAILED(dev->CreateFence(0, D3D12_FENCE_FLAG_NONE, IID_PPV_ARGS(&o.gate))) ||
        FAILED(dev->CreateFence(0, D3D12_FENCE_FLAG_NONE, IID_PPV_ARGS(&o.ready))) ||
        FAILED(dev->CreateFence(0, D3D12_FENCE_FLAG_NONE, IID_PPV_ARGS(&o.pass)))) {
        if (err) *err = "fence";
        o.gate.Reset(); o.ready.Reset(); o.pass.Reset();
        return false;
    }
    o.wake = CreateEventW(nullptr, FALSE, FALSE, nullptr);
    if (o.wake == nullptr) {
        if (err) *err = "event";
        return false;
    }
    o.clock.Reset();
    o.clock.SetFirstAtReadiness(true);      // flip queue 形态：批首就绪即放（≥0.9 interval）
    // ★ 目标结构 I2 / 实验 E1：把 T 冻结成常数（`MGPU_FQ_FIX_INTERVAL_NS=<ns>`）。
    //   抖动缓冲的基石是"长期 T = 1/(k·R_long)，抖动只进深度"；冻结 T 是它的最小形态，
    //   也是验证"T 抖动是否为顿挫主因"的最直接实验。
    if (const char* e = std::getenv("MGPU_FQ_FIX_INTERVAL_NS")) {
        const long long v = std::atoll(e);
        if (v > 1000000LL && v < 100000000LL) {
            o.clock.SetFixedInterval(static_cast<int64_t>(v));
            std::printf("[fg] flip queue: T FROZEN at %.3fms (I2/E1)\n",
                        double(v) / 1e6);
            std::fflush(stdout);
        }
    }
    // ★ F3：批规划放宿主线程（2026-12-08 起默认开；`MGPU_FQ_PLAN_ON_HOST=0` 关）
    {
        const char* e = std::getenv("MGPU_FQ_PLAN_ON_HOST");
        o.planOnHost = (e == nullptr || e[0] != '0');
        std::printf("[fg] flip queue: PLAN-ON-HOST=%d (F3)\n", o.planOnHost ? 1 : 0);
        std::fflush(stdout);
    }
    o.clock.SetUnmetered(true);             // 我们这条没有驱动级排程
    o.clock.SetCapacity(buffers >= 2u ? buffers : 8u);
    o.batch.Reset();
    o.batch.SetCapacity(buffers >= 2u ? buffers : 8u);
    // idlelatency.1（V1.7.3）：读完链自己的 maximum frame latency 当"底"，容量留给"真有批在出"时用；
    // **不在 install 时抬**（否则帧生成关着时游戏的帧会堆到 8 个，菜单/输入延迟变差）。
    o.chain.Reset();
    o.baseLatency = 1u;
    o.capacityLatency = 1u;
    o.currentLatency.store(1u, std::memory_order_release);
    if (swapchain != nullptr) {
        auto* chainRaw = reinterpret_cast<IDXGISwapChain*>(swapchain);
        if (SUCCEEDED(chainRaw->QueryInterface(IID_PPV_ARGS(&o.chain))) && o.chain) {
            UINT base = 1u;
            if (SUCCEEDED(o.chain->GetMaximumFrameLatency(&base)) && base >= 1u && base <= 16u) {
                o.baseLatency = base;
            }
            const uint32_t buffersForChain = buffers >= 2u ? buffers : 8u;
            // ★ 防越界钳制（2026-12-08 真机 0xC0000005）：本 gate 的所有数组按 `buffers` 建，
            //   如果链的 maximum frame latency 被设得比 buffers-1 还大（例如另一端把
            //   NativeBuffersScope 的 native 数当成了 proxy 数），容量会算出比数组还大 →
            //   索引越界崩溃。这里以 `buffers` 为准硬钳制，并把原因打出来。
            if (o.baseLatency > buffersForChain - 1u) {
                std::printf("[fg] flip queue: maxlat=%u > buffers-1=%u -> clamped "
                            "(chain/gate buffer count mismatch)\n",
                            o.baseLatency, buffersForChain - 1u);
                std::fflush(stdout);
                o.baseLatency = buffersForChain - 1u;
                if (o.baseLatency < 1u) { o.baseLatency = 1u; }
            }
            o.capacityLatency = mgpu::runtime::chain_capacity(buffersForChain, o.baseLatency);
            if (o.capacityLatency < o.baseLatency) o.capacityLatency = o.baseLatency;
            // ★ 浅队列（2026-12-08，关键）：unmetered 驱动（AMD/Intel）上**没有驱动级 flip metering**，
            //   flip 的真实时刻由"驱动队列 + 面板 vblank"决定，不由我们的闸门决定。
            //   队列越深（我们原来是 maxlat=7），一批的 3 张输出会在 1~3ms 内全部排进队列 →
            //   面板连着刷 3 次、然后空等 ~25ms 才等到下一批 = **每批一次顿挫 + VRR 变频闪烁**，
            //   而且闸门的 hold 完全空转（真机 held 单样本 0.1~7ms、late≈33%）。
            //   把在飞上限压到 1~2，Present 本身就会被面板挡住 → 闸门的槽位才真的变成 flip 时刻。
            //   `MGPU_FQ_LATENCY=<n>`（1..buffers-1；不设 = 旧行为）。
            if (const char* e = std::getenv("MGPU_FQ_LATENCY")) {
                const int v = std::atoi(e);
                const uint32_t lim = (v >= 1 && uint32_t(v) <= buffersForChain - 1u)
                    ? uint32_t(v) : 0u;
                if (lim != 0u) {
                    o.baseLatency = lim;
                    o.capacityLatency = lim;
                    std::printf("[fg] flip queue: MGPU_FQ_LATENCY=%u (shallow queue -> Present paces flips)\n",
                                lim);
                    std::fflush(stdout);
                }
            }
            o.currentLatency.store(o.baseLatency, std::memory_order_release);
            std::printf("[fg] flip queue: chain latency base=%u capacity=%u (idlelatency.1)\n",
                        o.baseLatency, o.capacityLatency);
            std::fflush(stdout);
        } else {
            std::printf("[fg] flip queue: swapchain QI failed (latency stays as is)\n");
            std::fflush(stdout);
        }
    }
    {
        std::lock_guard<std::mutex> lock(o.mutex);
        o.exited = false;
        o.itemHead = o.itemCount = 0;
        o.issued = o.signaled = 0;
    }
    o.stop.store(false, std::memory_order_release);
    o.failed.store(false, std::memory_order_release);
    o.progressNs.store(NowNs(), std::memory_order_relaxed);
    o.installed = true;
    g_live.store(true, std::memory_order_release);
    o.thread = std::thread(MeterThread);
    return true;
}

void uninstall() {
    if (!g_live.exchange(false, std::memory_order_acq_rel)) return;
    Owner& o = g_owner;
    o.stop.store(true, std::memory_order_release);
    if (o.wake != nullptr) SetEvent(o.wake);
    if (o.thread.joinable()) o.thread.join();
    {
        std::lock_guard<std::mutex> lock(o.mutex);
        o.itemHead = o.itemCount = 0;
        ReleaseAll(o);
    }
    if (o.wake != nullptr) { CloseHandle(o.wake); o.wake = nullptr; }
    o.pass.Reset();
    o.ready.Reset();
    o.gate.Reset();
    o.queue.Reset();
    o.installed = false;
}

bool live() { return g_live.load(std::memory_order_acquire); }

void set_batch_submit(int64_t submit_ns) {
    g_owner.batchSubmitNs.store(submit_ns > 0 ? submit_ns : 0, std::memory_order_release);
    // ★ F2c：入队（单生产者）。满了就丢最旧的语义不做——丢新的即可（下一个真帧马上又来）。
    if (submit_ns <= 0) { return; }
    const uint32_t head = g_owner.subHead.load(std::memory_order_relaxed);
    const uint32_t tail = g_owner.subTail.load(std::memory_order_acquire);
    if (head - tail >= Owner::kSubRing) { return; }
    g_owner.subRing[head % Owner::kSubRing].store(submit_ns, std::memory_order_relaxed);
    g_owner.subHead.store(head + 1u, std::memory_order_release);
}

// ★ F1：每输出间隔的物理下限（由 xefg_pacing::set_source_period_ns 转发 = 本批预算 / k）
void set_floor_ns(int64_t ns) {
    g_owner.pendingFloorNs.store(ns > 0 ? ns : 0, std::memory_order_release);
}

void set_capacity(uint32_t buffers) {
    if (buffers < 2u) return;
    g_owner.pendingCapacity.store(buffers, std::memory_order_release);
}

void reset() {
    g_owner.resetRequested.store(true, std::memory_order_release);
}

bool before_present(void* ctx, uint32_t generated, uint32_t index, bool real,
                    uint32_t sync, uint32_t flags) {
    Owner& o = g_owner;
    if (!g_live.load(std::memory_order_acquire) || o.failed.load(std::memory_order_acquire)) return false;
    if (ctx == nullptr || o.queue == nullptr) return false;
    // 只 gate "sync ≤ 1 且除 TEARING 外没有别的 flag"（与 mfg GatedPresentMode 一致）。
    const bool modeOk = sync <= 1u && (flags & ~UINT(DXGI_PRESENT_ALLOW_TEARING)) == 0u;
    mgpu::runtime::FlipBatchDecision decision{};
    {
        std::lock_guard<std::mutex> lock(o.batchMutex);
        // 批首那张（index 0）拿不到 burst：用上一批的插帧数开批（k 变了下一批会自愈）。
        uint32_t gen = generated;
        if (!real && gen == 0u && !o.batch.Active()) {
            gen = o.lastGenerated;
            if (gen == 0u) return false;          // 还没有可用的 k：这一张不 gate
        }
        decision = o.batch.OnOutput(gen, index, real, modeOk);
        if (!real && generated >= 1u) o.lastGenerated = generated;
    }
    o.batches.store(o.batch.Batches(), std::memory_order_relaxed);
    o.refused.store(o.batch.Refused(), std::memory_order_relaxed);
    // idlelatency.1：真有批在出 → 抬到容量（整批要能排进链）；被拒绝的批也保持容量
    // （mfg 的 "ungated" 路径：它不出闸门，但整批仍会进链）。
    if (decision.first) {
        o.idlePresents.store(0, std::memory_order_relaxed);
        ApplyLatency(o, o.capacityLatency, "batch");
        // ★ F2a：批首身份（时间戳）先存起来 —— 批首那张可能是 real 帧而我们不 gate 它，
        //   由本批**第一张被 gate 的输出**承接，否则时钟永远拿不到 submit（interval 恒 0）。
        o.pendingSubmitNs.store(NowNs(), std::memory_order_release);
    } else if (decision.refuse != nullptr) {
        ApplyLatency(o, o.capacityLatency, "ungated");
    }
    // ★ F2a（2026-12-08 真机）：**real 帧不进闸门**。
    //   原因：real 帧是我们自己线程 `fg.present()` 提交的；一旦它的 `Wait(gate)` 挡住 GPU，
    //   被 hold 的帧就占住链缓冲（3 个），我们的 Present 随之中断（实测 41~75ms）→
    //   主循环被拖慢 → 学到的 interval 反而变大 → 自锁。
    //   generated 帧由 XeFG 自己的 presenter 线程提交，gate 它们**不反压我们的关键路径**，
    //   节奏照样由 meter 摊开。`MGPU_FQ_UNGATE_REAL=0` 恢复旧行为（全帧 gate）。
    static const bool ungateReal = [] {
        const char* e = std::getenv("MGPU_FQ_UNGATE_REAL");
        return e != nullptr && e[0] == '1';   // ★ 默认关（需配合 FLOOR + 批锚点修正，见 F2c）
    }();
    if (real && ungateReal) {
        // ★ F2a：real 帧是**宿主线程**的 handover 时刻 → 把 host 喂的时间戳在这里**消费掉**
        //   （consume-once），转存给本批第一张被 gate 的 generated 帧。
        //   否则 submit 会由 XeFG 的 presenter 线程去打点，那是 burst 的，学期出来的 interval 是假的。
        if (const int64_t sub = o.batchSubmitNs.exchange(0, std::memory_order_acq_rel); sub > 0) {
            o.pendingSubmitNs.store(sub, std::memory_order_release);
        }
        return false;
    }
    if (!decision.gate) return false;

    std::lock_guard<std::mutex> lock(o.mutex);
    const int64_t now = NowNs();
    // 看门狗：Wait 排队了却长期没推进（meter 线程被饿死/没了）⇒ 全放行并停用。
    if (o.issued > o.signaled && now - o.progressNs.load(std::memory_order_relaxed) > kStallNs) {
        ReleaseAll(o);
        o.failed.store(true, std::memory_order_release);
        o.watchdog.fetch_add(1, std::memory_order_relaxed);
        return false;
    }
    if (o.exited || o.itemCount == kItemCapacity) return false;   // 环满：这一张不 gate
    const uint64_t value = o.issued + 1;
    o.items[(o.itemHead + o.itemCount) % kItemCapacity] = Item{};
    o.items[(o.itemHead + o.itemCount) % kItemCapacity].value = value;
    ++o.itemCount;
    if (FAILED(o.queue->Signal(o.ready.Get(), value)) ||
        FAILED(o.queue->Wait(o.gate.Get(), value))) {
        --o.itemCount;
        o.failed.store(true, std::memory_order_release);
        return false;
    }
    bool pass = false;
    o.passRandom ^= o.passRandom << 13;
    o.passRandom ^= o.passRandom >> 17;
    o.passRandom ^= o.passRandom << 5;
    if ((o.passRandom & 15u) == 0u) {
        // ~1/16 采样：Wait 之后再 Signal 一个 pass 栅栏，meter 线程据此量"闸门到真越过"的延迟。
        pass = SUCCEEDED(o.queue->Signal(o.pass.Get(), value));
    }
    if (o.issued == o.signaled) o.progressNs.store(NowNs(), std::memory_order_relaxed);
    o.issued = value;
    Item& item = o.items[(o.itemHead + o.itemCount - 1) % kItemCapacity];
    item.outputs = decision.outputs;
    item.index = decision.index;
    item.first = decision.first;
    item.real = decision.real;
    item.pass = pass;
    item.coupled = decision.first && o.blocked.exchange(false, std::memory_order_acq_rel);
    // ★ F1（2026-12-08）：**批首的 submit 时间戳在闸门这里现取**，不再跨线程读 host 的喂料。
    //   原因（真机 fq batch 行）：host 每个迭代都喂 `set_buffer_batch(now)`，而闸门在批首读它时
    //   已被后面的迭代覆盖 → 批间隔算出来是 11.3/34.2/53.7/**2.5**/31.3ms（真实应恒定 ~27ms）
    //   → 时钟学到 0/1ms/3.75ms → effective_=0 → **闸门永远 hold 不住（held=0）**。
    //   上游是在自己的 hook 入口打时间戳的（同一个线程、同一个时刻），这里对齐它。
    // ★ F2c：批首**出队**一个 handover 时刻（单消费者=本 meter 线程）；队列空才退回现取。
    if (decision.first) {
        const uint32_t tail = o.subTail.load(std::memory_order_relaxed);
        const uint32_t head = o.subHead.load(std::memory_order_acquire);
        int64_t sub = 0;
        if (tail != head) {
            sub = o.subRing[tail % Owner::kSubRing].load(std::memory_order_relaxed);
            o.subTail.store(tail + 1u, std::memory_order_release);
        }
        item.submitNs = sub > 0 ? sub : NowNs();
        o.pendingSubmitNs.store(0, std::memory_order_release);
    } else if (const int64_t pend = o.pendingSubmitNs.exchange(0, std::memory_order_acq_rel); pend > 0) {
        // F2a：批首那张是 real 帧（不 gate）时由本批第一张被 gate 的输出承接
        item.submitNs = pend;
        item.first = true;
    } else {
        item.submitNs = 0;
    }
    // ★ F3：宿主线程**在这里规划本批的槽位**（与即将发生的 handover 同一时刻、同一时基）。
    //   meter 线程随后只按 `item.releaseNs` 开闸，不再自己 Plan（避免跨线程时基错位，
    //   真机证据：环里的 submit 与 meter 的 ready 差 1.87s → onTime 永远为假）。
    if (o.planOnHost) {
        const int64_t now = NowNs();
        if (item.first) {
            std::lock_guard<std::mutex> cl(o.clockMutex);
            o.clock.SetPassLatency(o.pubPassNs.load(std::memory_order_relaxed));
            const auto pl = o.clock.Plan(now, now, true, item.outputs,
                                         o.lastGateOpenNs.load(std::memory_order_relaxed),
                                         item.coupled, false);
            o.hostFirstSlot.store(pl.ns, std::memory_order_release);
            o.hostIntervalNs.store(pl.interval, std::memory_order_release);
            if (pl.late) o.lateFirsts.fetch_add(1, std::memory_order_relaxed);
            if (pl.deep) o.deep.fetch_add(1, std::memory_order_relaxed);
            o.pubIntervalNs.store(o.clock.Interval(), std::memory_order_relaxed);
            o.pubTargetNs.store(o.clock.Target(), std::memory_order_relaxed);
            o.pubLatencyNs.store(o.clock.Latency(), std::memory_order_relaxed);
            item.releaseNs = pl.ns;
            item.intervalNs = pl.interval;
            item.planned = true;
        } else if (const int64_t fs = o.hostFirstSlot.load(std::memory_order_acquire); fs > 0) {
            const int64_t iv = o.hostIntervalNs.load(std::memory_order_acquire);
            item.releaseNs = fs + static_cast<int64_t>(item.index) * iv;
            item.intervalNs = iv;
            item.planned = true;
        }
    }
    o.outputs.fetch_add(1, std::memory_order_relaxed);
    SetEvent(o.wake);
    return true;
}

void after_present(bool gated, int64_t entered_ns, int64_t returned_ns) {
    if (!gated) return;
    Owner& o = g_owner;
    o.returnedNs.store(returned_ns, std::memory_order_release);
    // 在 native Present 里卡了 >1 ms ⇒ 这条队列排满了（本批被我们顶住）：时钟的 coupled 证据。
    if (entered_ns > 0 && returned_ns > entered_ns + 1000000) {
        o.blocked.store(true, std::memory_order_release);
    }
}

void note_present() {
    Owner& o = g_owner;
    if (!g_live.load(std::memory_order_acquire) || !o.chain) return;
    // 帧生成关着（菜单/切场景）：连续 kIdlePresents 次后把延迟降回链自己的值。
    if (o.idlePresents.fetch_add(1, std::memory_order_relaxed) + 1 < kIdlePresents) return;
    o.idlePresents.store(0, std::memory_order_relaxed);
    ApplyLatency(o, o.baseLatency, "idle");
}

Stats stats() {
    const Owner& o = g_owner;
    Stats s{};
    s.live = g_live.load(std::memory_order_acquire);
    s.outputs = o.outputs.load(std::memory_order_relaxed);
    s.batches = o.batches.load(std::memory_order_relaxed);
    s.refused = o.refused.load(std::memory_order_relaxed);
    s.ready_timeouts = o.readyTimeouts.load(std::memory_order_relaxed);
    s.late_firsts = o.lateFirsts.load(std::memory_order_relaxed);
    s.deep = o.deep.load(std::memory_order_relaxed);
    s.late_outputs = o.lateOutputs.load(std::memory_order_relaxed);
    s.watchdog = o.watchdog.load(std::memory_order_relaxed);
    s.pass_samples = o.pubPassSamples.load(std::memory_order_relaxed);
    s.interval_ns = o.pubIntervalNs.load(std::memory_order_relaxed);
    s.target_ns = o.pubTargetNs.load(std::memory_order_relaxed);
    s.latency_ns = o.pubLatencyNs.load(std::memory_order_relaxed);
    s.lead_ns = o.pubLeadNs.load(std::memory_order_relaxed);
    s.pass_p50_ns = o.pubPassNs.load(std::memory_order_relaxed);
    s.margin_ns = o.pubMarginNs.load(std::memory_order_relaxed);
    s.last_wait_ns = o.lastWaitNs.load(std::memory_order_relaxed);
    return s;
}

}  // namespace mgpu::fg::flip_queue
#endif  // _WIN32

