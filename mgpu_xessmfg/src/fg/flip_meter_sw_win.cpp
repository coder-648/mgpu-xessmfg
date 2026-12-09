// ============================================================================
//  mgpu_xessmfg / src / fg / flip_meter_sw_win.cpp   （Windows 专用）
//
//  **软件级 flip meter**：AMD FSR3 的算法 + GPU fence 执行，纯 CPU、无驱动依赖。
//
//  为什么这样分层（2026-12-08 真机教训）：
//    FSR3 的 `presenterThread` 里"睡到目标时刻"不产生反压 —— 它在**独立线程**，
//    app 只被 `waitableObjectSemaphoreHandle` 令牌桶限流（每真正呈现一帧归还一个令牌）。
//    我们第一版把等待放在 `before_present()`（= XeFG presenter 线程 / 宿主主循环）里，
//    于是"等待"直接变成 present 时间（实测 loop present 16.4ms vs legacy 3.5ms）= 回压。
//    所以本版把**执行**改成：
//         presenting 线程：queue->Wait(gate, n)（GPU 侧等待，不占 CPU）→ 立即 return
//         meter 线程     ：按 FSR3 的 target 时刻 gate->Signal(n)
//    于是 present 立刻返回（零回压），时刻仍由 FSR3 的算法决定。
//
//  算法层（照搬 FSR3 `interpolationThread`，见 mgpu/runtime/flip_meter_cadence.h）：
//      T = mean₁₀(批间隔)/k − varianceFactor·stddev(批间隔) − safetyMargin
//      target_n = anchor + T，anchor = 上一张**实际**放行时刻（迟到不传染下一张）
//
//  与 `flip_queue_win.cpp`（驱动级前端）**互不耦合**：不共享状态、不复用它的代码，
//  只借用同一个思路（GPU fence gate），实现完全独立。
// ============================================================================
#ifndef NOMINMAX
#define NOMINMAX
#endif
#include <windows.h>
#include <d3d12.h>
#include <wrl/client.h>

#include "flip_meter_sw_win.h"

#ifdef _WIN32

#include <algorithm>
#include <atomic>
#include <cstdio>
#include <cstdlib>
#include <mutex>
#include <thread>

#include "mgpu/runtime/flip_meter_cadence.h"

namespace mgpu::fg::flip_meter_sw {
namespace {

using Microsoft::WRL::ComPtr;
using Cadence = mgpu::runtime::FlipMeterCadence;

constexpr int64_t kLateSlackNs = 500000;        // 晚于目标 0.5ms 才算迟到
constexpr int64_t kStaleNs = 50000000;          // 目标 >50ms 远 ⇒ 重锚（切场景/停顿）
constexpr int64_t kSpinNs = 300000;
constexpr size_t  kItemCapacity = 64;

LARGE_INTEGER g_freq{};
inline int64_t NowNs() noexcept {
    LARGE_INTEGER now{};
    if (!QueryPerformanceCounter(&now) || g_freq.QuadPart <= 0) return 0;
    return (now.QuadPart / g_freq.QuadPart) * 1000000000LL +
           (now.QuadPart % g_freq.QuadPart) * 1000000000LL / g_freq.QuadPart;
}

// 读 XeFG 上下文里的 presentation queue（与 flip_queue_win.cpp 同源布局，本文件独立实现）。
#ifdef _MSC_VER
#define FM_TRY __try
#define FM_EXCEPT __except (EXCEPTION_EXECUTE_HANDLER)
#else
#define FM_TRY if (true)
#define FM_EXCEPT if (false)
#endif

bool ResolveQueue(void* ctx, ComPtr<ID3D12CommandQueue>& out, const char** why) noexcept {
    if (ctx == nullptr) { *why = "null_ctx"; return false; }
    uintptr_t queuePtr = 0;
    FM_TRY {
        const auto* p = static_cast<const uint8_t*>(ctx);
        queuePtr = *reinterpret_cast<const uintptr_t*>(p + 0x10);      // presenter+0x10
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
    } FM_EXCEPT { queuePtr = 0; }
    if (queuePtr == 0) { *why = "queue_layout"; return false; }
    bool direct = false;
    FM_TRY {
        direct = reinterpret_cast<ID3D12CommandQueue*>(queuePtr)->GetDesc().Type
            == D3D12_COMMAND_LIST_TYPE_DIRECT;
    } FM_EXCEPT { direct = false; }
    if (!direct) { *why = "queue_type"; return false; }
    out = reinterpret_cast<ID3D12CommandQueue*>(queuePtr);
    return true;
}

// ---- 运行态 ---------------------------------------------------------------
struct Item {
    uint64_t value{};
};

struct Owner {
    ComPtr<ID3D12CommandQueue> queue;
    ComPtr<ID3D12Fence> gate;
    HANDLE wake{};
    HANDLE timer{};
    std::mutex mutex;
    Item items[kItemCapacity]{};
    size_t head{}, count{};
    uint64_t issued{}, signaled{};
    std::atomic<bool> stop{}, failed{}, exited{};
    std::atomic<bool> reanchorRequested{};   // ★ k 变更 ⇒ 重锚（由 meter 线程执行，避免竞态）
    std::atomic<int64_t> progressNs{};
    std::thread thread;
    bool installed{};

    // 只在 meter 线程
    Cadence cadence{};
    int64_t anchorNs{};
    bool haveAnchor{};
    // ★ 绝对网格（2026-12-10）：tick = S0 + n·T，phase 跨批累加；落后只整条前移、不记债。
    //   旧实现是 anchor(上一次**实际**放行) + T ⇒ 每批重新对齐 ⇒ 批间相位跳变（闪烁源之一）。
    bool    gridValid{};
    int64_t gridNextNs{};
    // ★ 2026-12-10 CPU-paced：呈现线程自己睡到网格时刻再提交（FSR3 原型）。
    //   动机：GPU fence gate 在 Present 阻塞期间会**饿死**（没有 item 可放行）⇒ 网格前移
    //   ⇒ 每秒一次顿挫。CPU 侧睡不依赖 item，饿死不存在。
    bool     cpu_pace = false;
    std::atomic<int64_t>  cpuIntervalNs{0};   // T（0 = 用 fallback/k）
    std::atomic<int64_t>  cpuGridNextNs{0};   // 绝对网格
    std::atomic<uint64_t> cpuSlips{0}, cpuLate{0}, cpuOutputs{0};
    int64_t intervalNs{}, lastWaitNs{}, fallbackPeriodNs{};
    int64_t leadNs{500000};
    std::atomic<int64_t> pubIntervalNs{}, pubWaitNs{};
    std::atomic<uint64_t> outputs{}, late{}, watchdogHits{}, waitFails{}, gridSlips{};
};

Owner g;

// ---- meter 线程 -----------------------------------------------------------

void ReleaseAll(Owner& o) noexcept {
    if (o.exited) return;
    if (o.issued != 0 && o.gate != nullptr) o.gate->Signal(o.issued);
    o.signaled = o.issued;
    o.exited = true;
}

// 睡到 target：高精度 timer 到 target−0.3ms，再自旋。只在 meter 线程里用。
void WaitUntil(Owner& o, int64_t target) noexcept {
    for (;;) {
        const int64_t now = NowNs();
        const int64_t remain = target - now;
        if (remain <= 0) return;
        if (remain > kSpinNs && o.timer != nullptr) {
            const int64_t sleepNs = remain - kSpinNs;
            LARGE_INTEGER due{};
            due.QuadPart = -static_cast<LONGLONG>(sleepNs / 100);   // 100ns 单位
            if (due.QuadPart < 0 &&
                SetWaitableTimer(o.timer, &due, 0, nullptr, nullptr, FALSE)) {
                WaitForSingleObject(o.timer, 8);
                continue;
            }
        }
        for (int i = 0; i < 64; ++i) YieldProcessor();
    }
}

void MeterThread() noexcept {
    SetThreadPriority(GetCurrentThread(), THREAD_PRIORITY_TIME_CRITICAL);
    Owner& o = g;
    for (;;) {
        if (o.stop.load(std::memory_order_acquire) || o.failed.load(std::memory_order_acquire)) break;
        // ★ k 变更后重锚（docs/rewrite/34 §6）：清样本窗口 + 锚点，保留 fallback/固定 T。
        if (o.reanchorRequested.exchange(false, std::memory_order_acq_rel)) {
            std::lock_guard<std::mutex> lock(o.mutex);
            o.cadence.Reset();
            o.anchorNs = 0;
            o.haveAnchor = false;
            o.gridValid = false;
            o.gridNextNs = 0;
            o.intervalNs = 0;
            o.lastWaitNs = 0;
            o.pubIntervalNs.store(0, std::memory_order_relaxed);
            o.pubWaitNs.store(0, std::memory_order_relaxed);
        }
        Item item{};
        bool have = false;
        {
            std::lock_guard<std::mutex> lock(o.mutex);
            if (o.count != 0) {
                item = o.items[o.head];
                o.head = (o.head + 1) % kItemCapacity;
                --o.count;
                have = true;
            }
        }
        if (!have) { WaitForSingleObject(o.wake, 50); continue; }

        int64_t T = o.cadence.Interval();
        if (T <= 0 && o.fallbackPeriodNs > 0) {
            const uint32_t k = o.cadence.OutputsPerBatch();
            T = o.fallbackPeriodNs / int64_t(k >= 1u ? k : 1u);
        }
        o.intervalNs = T;

        const int64_t now = NowNs();
        int64_t target = now;
        if (T > 0) {
            if (o.gridValid) {
                target = o.gridNextNs;
                // ① 真停摆（落后 > 1 整批）才整条前移；否则留给下面的**有界相位滑移**吸收。
                const uint32_t ok_ = o.cadence.OutputsPerBatch();
                const int64_t batch_ = T * int64_t(ok_ ? ok_ : 1u);
                if (now - target > batch_) {
                    const int64_t slip = now - target;
                    o.gridNextNs += slip;
                    target = o.gridNextNs;
                    o.gridSlips.fetch_add(1, std::memory_order_relaxed);
                }
                // ② 目标远在未来（重锚残留）⇒ 就地重排，绝不长时间空等
                if (target - now > kStaleNs) { target = now; o.gridNextNs = now; }
            } else {
                o.gridNextNs = now;      // 首次：从当前时刻起网格
                o.gridValid = true;
            }
        }
        if (target > now) WaitUntil(o, target - o.leadNs);

        if (o.gate != nullptr) {
            std::lock_guard<std::mutex> lock(o.mutex);
            if (!o.exited) {
                if (SUCCEEDED(o.gate->Signal(item.value))) o.signaled = item.value;
            }
        }
        const int64_t actual = NowNs();
        if (actual > target + kLateSlackNs) o.late.fetch_add(1, std::memory_order_relaxed);
        o.lastWaitNs = actual > target ? actual - target : 0;
        o.anchorNs = actual;                              // 诊断：上一次实际放行时刻
        if (T > 0) {
            o.haveAnchor = true;
            // ★ 有界相位滑移：本帧晚 d 就缩短下一拍 min(d/4, T/8)（绝不整拍跳，避免 2T 长间隔）。
            int64_t corr = 0;
            if (actual > target) {
                const int64_t d = actual - target;
                corr = d / 4;
                if (corr > T / 8) { corr = T / 8; }
            }
            o.gridNextNs += T - corr;                     // 绝对网格 + PLL（不追债）
        }
        o.outputs.fetch_add(1, std::memory_order_relaxed);
        o.progressNs.store(actual, std::memory_order_relaxed);
        o.pubIntervalNs.store(o.intervalNs, std::memory_order_relaxed);
        o.pubWaitNs.store(o.lastWaitNs, std::memory_order_relaxed);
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
    if (!ResolveQueue(desc.ctx, g.queue, &why)) {
        if (err) *err = why;
        return false;
    }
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
    {
        std::lock_guard<std::mutex> lock(g.mutex);
        g.cadence.Reset();
        const uint32_t k = desc.outputs >= 2u ? desc.outputs : 2u;
        g.cadence.SetOutputsPerBatch(k);
        if (const double f = EnvF("MGPU_SW_VARIANCE"); f >= 0.0) g.cadence.SetVarianceFactor(f);
        if (const int64_t ns = EnvNs("MGPU_SW_SAFETY_NS"); ns > 0) g.cadence.SetSafetyMarginNs(ns);
        if (const int64_t ns = EnvNs("MGPU_SW_FIX_INTERVAL_NS"); ns > 0) g.cadence.SetFixedInterval(ns);
        // ★ CPU-paced（默认开）：呈现线程自己睡到网格时刻再提交。MGPU_SW_CPU_PACE=0 回 GPU 闸门。
        {
            const char* e = std::getenv("MGPU_SW_CPU_PACE");
            g.cpu_pace = (e == nullptr) || (std::atoi(e) != 0);
        }
        if (const int64_t ns = EnvNs("MGPU_SW_LEAD_NS"); ns > 0 && ns <= 4000000) g.leadNs = ns;
        g.anchorNs = 0;
        g.haveAnchor = false;
        g.gridValid = false;
        g.gridNextNs = 0;
        g.intervalNs = g.lastWaitNs = g.fallbackPeriodNs = 0;
        g.outputs.store(0, std::memory_order_relaxed);
        g.late.store(0, std::memory_order_relaxed);
        g.head = g.count = 0;
        g.issued = g.signaled = 0;
        g.exited.store(false, std::memory_order_release);
        g.stop.store(false, std::memory_order_release);
        g.failed.store(false, std::memory_order_release);
        g.progressNs.store(NowNs(), std::memory_order_relaxed);
        std::printf("[fg] flip meter SW: FSR3 cadence + GPU gate (k=%u, lead=%.0fus, "
                    "var=%.2f safety=%.3fms)\n",
                    static_cast<unsigned>(k), double(g.leadNs) / 1e3,
                    g.cadence.VarianceFactor(), double(g.cadence.SafetyMarginNs()) / 1e6);
        std::printf("[fg] flip meter SW: pace=%s lead=%.0fus\n",
                    g.cpu_pace ? "cpu" : "gpu-gate", double(g.leadNs) / 1e3);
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
        g.head = g.count = 0;
        ReleaseAll(g);
    }
    if (g.wake != nullptr) { CloseHandle(g.wake); g.wake = nullptr; }
    if (g.timer != nullptr) { CloseHandle(g.timer); g.timer = nullptr; }
    g.gate.Reset();
    g.queue.Reset();
    g.installed = false;
}

bool live() noexcept { return g.installed; }

// ★ 执行层：只排队 + GPU 侧 Wait（不占 CPU、不产生回压）。
bool before_present(uint32_t /*generated*/, uint32_t /*index*/, bool /*real*/,
                    uint32_t /*sync*/, uint32_t /*flags*/) noexcept {
    if (!g.installed || g.failed.load(std::memory_order_acquire) ||
        g.stop.load(std::memory_order_acquire)) {
        return false;
    }
    // ★ CPU-paced：在这里睡到本帧的网格时刻，然后**立刻返回**（不挂 GPU 闸门）。
    //   饿死不可能发生（不依赖队列里的 item），Present 也不会因链满而长时间阻塞。
    if (g.cpu_pace) {
        const uint32_t outk = g.cadence.OutputsPerBatch();
        int64_t T = g.cpuIntervalNs.load(std::memory_order_relaxed);
        if (T <= 0 && g.fallbackPeriodNs > 0 && outk >= 1u) {
            T = g.fallbackPeriodNs / int64_t(outk);
        }
        if (T > 0) {
            const int64_t now = NowNs();
            int64_t next = g.cpuGridNextNs.load(std::memory_order_relaxed);
            if (next == 0) { next = now; }
            // ★ 结构：绝对网格 + **有界相位滑移（PLL）**，不再"落后就整条前移"。
            //   旧行为：批晚到 1 拍 → 整条网格前移 → 屏上出现一次 2T 的长间隔（每秒一次顿挫）。
            //   新行为：落后 d（0<d<=1 批）时**不跳**，本帧立即放行，随后若干拍各缩短一点
            //           （corr = min(d/4, T/8)）把相位差平滑吃回去 ⇒ 输出间距始终在
            //           [T - T/8, T] 内，肉眼不可见；只有真停摆（>1 批）才前移。
            // ★ 实测：容忍 2 批会让相位漂到 69ms，随后出现一次 **47ms 巨洞**（spread 5.5），
            //   比"跳一次"更差。定在 **1 批**（runK: ready_to 27、max 11.5ms）。
            const int64_t batch = T * int64_t(outk ? outk : 1u);
            if (now - next > batch) {
                next = now;                                          // 真落后：整条前移
                g.cpuSlips.fetch_add(1, std::memory_order_relaxed);
            } else if (next - now > kStaleNs) {
                next = now;
            }
            if (next > now) { WaitUntil(g, next - g.leadNs); }
            const int64_t actual = NowNs();
            int64_t corr = 0;
            if (actual > next) {
                const int64_t d = actual - next;
                g.cpuLate.fetch_add(1, std::memory_order_relaxed);   // 只是"晚了一点"，不是滑格
                corr = d / 4;
                if (corr > T / 8) { corr = T / 8; }
            }
            g.cpuGridNextNs.store(next + T - corr, std::memory_order_relaxed);
            g.cpuOutputs.fetch_add(1, std::memory_order_relaxed);
            g.lastWaitNs = actual > next ? actual - next : 0;
            g.intervalNs = T;
            g.pubIntervalNs.store(T, std::memory_order_relaxed);
            g.pubWaitNs.store(g.lastWaitNs, std::memory_order_relaxed);
        }
        return false;      // 不接管 GPU 闸门：detour 会立刻调 native Present
    }
    std::lock_guard<std::mutex> lock(g.mutex);
    if (g.exited) return false;
    // ★ 2026-12-08：看门狗**只放行、不停用**。旧版这里 `failed=true` 会直接杀掉 meter 线程，
    //   之后再也没有人 Signal ⇒ 所有 Present 在 GPU 闸门上吊死（真机：out 冻在 49、整条管线停摆）。
    if (g.issued > g.signaled &&
        NowNs() - g.progressNs.load(std::memory_order_relaxed) > kStaleNs * 8) {
        ReleaseAll(g);
        // ★ 非锁存：ReleaseAll 会把 exited 置 true 从而**永久**停止挂闸门
        //   （真机：out 冻在 39~49、pacing 消失）。放行完就重新武装，继续工作。
        g.exited.store(false, std::memory_order_release);
        g.progressNs.store(NowNs(), std::memory_order_relaxed);
        g.watchdogHits.fetch_add(1, std::memory_order_relaxed);
        return false;
    }
    if (g.count == kItemCapacity) return false;    // 环满：这一张不 gate
    const uint64_t value = g.issued + 1;
    g.items[(g.head + g.count) % kItemCapacity] = Item{value};
    ++g.count;
    if (FAILED(g.queue->Wait(g.gate.Get(), value))) {
        --g.count;
        g.waitFails.fetch_add(1, std::memory_order_relaxed);   // 只记数，不杀 meter 线程
        return false;
    }
    g.issued = value;
    SetEvent(g.wake);
    return true;   // 已接管：Present 在 GPU 闸门上等 meter 放行
}

void present_end(bool /*gated*/, int64_t /*entered_ns*/, int64_t /*returned_ns*/) noexcept {}

void note_present() noexcept {}

void set_batch_submit(int64_t submit_ns, uint32_t outputs) noexcept {
    if (!g.installed || submit_ns <= 0) return;
    std::lock_guard<std::mutex> lock(g.mutex);
    g.cadence.SetOutputsPerBatch(outputs >= 2u ? outputs : 2u);
    g.cadence.OnArrival(submit_ns);
}

void set_source_period_ns(int64_t ns) noexcept {
    if (ns > 0) g.fallbackPeriodNs = ns;
}

void set_capacity(uint32_t /*buffers*/) noexcept {}

void reset() noexcept {
    std::lock_guard<std::mutex> lock(g.mutex);
    g.reanchorRequested.store(false, std::memory_order_release);
    g.cadence.Reset();
    g.anchorNs = 0;
    g.haveAnchor = false;
    g.gridValid = false;
    g.gridNextNs = 0;
    g.cpuGridNextNs.store(0, std::memory_order_relaxed);
    g.intervalNs = 0;
    g.lastWaitNs = 0;
}

// ★ k 变更后重锚：只置标志，真正的清理由 meter 线程做（避免与它并发读写 cadence）。
void reanchor() noexcept {
    if (!g.installed) { return; }
    g.reanchorRequested.store(true, std::memory_order_release);
    if (g.wake != nullptr) { SetEvent(g.wake); }
}

// ★ 固定呈现节拍 T（0 = 自适应）。宿主在 cap 绑定时钉成 1e9/H。
void set_fixed_interval_ns(int64_t ns) noexcept {
    if (!g.installed) { return; }
    std::lock_guard<std::mutex> lock(g.mutex);
    g.cadence.SetFixedInterval(ns > 0 ? ns : 0);
    g.cpuIntervalNs.store(ns > 0 ? ns : 0, std::memory_order_relaxed);
    // 换 T = 换档：网格必须重锚，否则旧 pitch 的相位残留
    g.cpuGridNextNs.store(0, std::memory_order_relaxed);
}

Stats stats() noexcept {
    Stats s{};
    std::lock_guard<std::mutex> lock(g.mutex);
    s.live = g.installed;
    s.lane = mgpu::fg::flip_meter::Lane::Software;
    s.outputs = g.outputs.load(std::memory_order_relaxed);
    s.batches = g.cadence.Samples();
    s.late_outputs = g.late.load(std::memory_order_relaxed);
    s.samples = g.cadence.Samples();
    s.interval_ns = g.pubIntervalNs.load(std::memory_order_relaxed);
    s.last_wait_ns = g.pubWaitNs.load(std::memory_order_relaxed);
    s.lead_ns = g.leadNs;
    // 诊断复用：sw 线没有"等就绪"语义，把**网格前移次数**放进 ready_timeouts，
    //   host 的 `flip queue: … ready_to=N` 就是它（>0 = 曾经落后 >1.5T、整条网格被前移）。
    s.ready_timeouts = g.cpu_pace ? g.cpuSlips.load(std::memory_order_relaxed)
                                  : g.gridSlips.load(std::memory_order_relaxed);
    if (g.cpu_pace) {
        s.outputs = g.cpuOutputs.load(std::memory_order_relaxed);
        s.late_outputs = g.cpuLate.load(std::memory_order_relaxed);
    }
    return s;
}

}  // namespace mgpu::fg::flip_meter_sw

#endif  // _WIN32


