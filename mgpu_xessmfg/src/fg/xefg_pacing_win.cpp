// ============================================================================
//  mgpu_xessmfg / src / fg / xefg_pacing_win.cpp   （Windows 专用）
//
//  XeFG 批内节奏接管实现（详见 docs/rewrite/29_XEFG_PACING_TAKEOVER.md）。
//  逻辑与 Coldwood1026/OptiScaler XeFGPacing.h（GPL-3.0）+ Magpie 加固移植版等价，
//  按本仓命名重写；只装 present / scheduler / timestamp 三个 thunk（不装解锁补丁，
//  解锁走本仓 xefg_unlock_win.h）。
// ============================================================================
// windows.h 的 min/max 宏会破坏 std::min/std::max；本 TU 在包含 windows.h 前关掉它。
#ifndef NOMINMAX
#define NOMINMAX
#endif
#include "mgpu/fg/xefg_pacing.h"
#ifdef _WIN32

#include <intrin.h>
#include <atomic>
#include <array>
#include <algorithm>
#include <cstring>
#include <cstdio>
#include <cstdint>
#include <iterator>
#include <bcrypt.h>
#pragma comment(lib, "bcrypt.lib")

namespace mgpu::fg::xefg_pacing {
namespace {

// --------------------------------------------------------------- 常量 ----
constexpr uint32_t PresentThunkRva   = 0x25C0;
constexpr uint32_t SchedThunkRva     = 0x3100;
constexpr uint32_t TimestampThunkRva = 0x3430;
constexpr uint32_t NativePresentRva  = 0x21F730;
constexpr uint32_t SchedFnRva        = 0x21EE30;
constexpr uint32_t TimestampFnRva    = 0x224B30;
constexpr uint32_t RingSnapshotFnRva = 0x224CF0;
constexpr uint32_t PacedCallerRva    = 0x2202ED;
constexpr uint32_t LastFrameCallerRva = 0x220467;
constexpr uint32_t LimiterEnabledOffset = 0x340;
constexpr uint32_t BurstLimiterField = 0x28;
constexpr uint32_t BurstGateOffset   = 0xC0;
constexpr uint32_t SchedLimiterOffset = 0x340;
constexpr uint32_t SchedEnableOffset = 0x341;
constexpr uint32_t RingOffset        = 0x168;
constexpr uint32_t RingMeasuredOffset = 0x1B8;

inline const uint8_t PresentThunkExpected[16] = {
    0xE9,0x6B,0xD1,0x21,0x00,0xCC,0xCC,0xCC,0xCC,0xCC,0xCC,0xCC,0xCC,0xCC,0xCC,0xCC };
inline const uint8_t SchedThunkExpected[16] = {
    0xE9,0x2B,0xBD,0x21,0x00,0xCC,0xCC,0xCC,0xCC,0xCC,0xCC,0xCC,0xCC,0xCC,0xCC,0xCC };
inline const uint8_t TimestampThunkExpected[16] = {
    0xE9,0xFB,0x16,0x22,0x00,0xCC,0xCC,0xCC,0xCC,0xCC,0xCC,0xCC,0xCC,0xCC,0xCC,0xCC };
inline const uint8_t NativeExpected[4][16] = {
    { 0x4C,0x89,0x4C,0x24,0x20,0x55,0x53,0x56,0x57,0x41,0x54,0x41,0x55,0x41,0x56,0x41 },
    { 0x48,0x89,0x5C,0x24,0x08,0x48,0x89,0x6C,0x24,0x18,0x48,0x89,0x74,0x24,0x20,0x57 },
    { 0x48,0x89,0x5C,0x24,0x08,0x48,0x89,0x7C,0x24,0x10,0x41,0x56,0x48,0x83,0xEC,0x20 },
    { 0x48,0x89,0x5C,0x24,0x08,0x48,0x89,0x6C,0x24,0x18,0x56,0x57,0x41,0x54,0x41,0x56 },
};

using PresentFn      = int64_t (*)(void*, uint32_t, uint32_t, uint64_t, void*, void*, uint64_t);
using SchedFn        = bool    (*)(void*, void*, uint8_t, void*, uint32_t);
using RingSnapshotFn = void*   (*)(void*, void*);
using TimestampFn    = void*   (*)(void*, int64_t*, void*, void*, uint32_t, uint32_t);

struct Patch {
    uint32_t rva = 0, size = 0;
    std::array<uint8_t, 16> original{};
    std::array<uint8_t, 16> replacement{};
    uint32_t protection = 0;
};
enum class PatchResult { Success, Rejected, RolledBack, Poisoned };

struct ImageBackend {
    uint8_t* base = nullptr;
    uint32_t imageSize = 0;
    bool Preflight(Patch& p) const noexcept {
        if (!p.size || p.size > 16 || p.rva > imageSize || p.size > imageSize - p.rva) return false;
        MEMORY_BASIC_INFORMATION info{};
        if (!VirtualQuery(base + p.rva, &info, sizeof(info)) || info.AllocationBase != base ||
            info.State != MEM_COMMIT || info.Protect != PAGE_EXECUTE_READ ||
            reinterpret_cast<uintptr_t>(base + p.rva + p.size) >
                reinterpret_cast<uintptr_t>(info.BaseAddress) + info.RegionSize) return false;
        p.protection = info.Protect;
        return std::memcmp(base + p.rva, p.original.data(), p.size) == 0;
    }
    bool Write(const Patch& p, bool restore) const noexcept {
        auto* addr = base + p.rva;
        DWORD prev = 0;
        if (!VirtualProtect(addr, p.size, PAGE_EXECUTE_READWRITE, &prev)) return false;
        const auto& bytes = restore ? p.original : p.replacement;
        std::memcpy(addr, bytes.data(), p.size);
        const bool flushed = FlushInstructionCache(GetCurrentProcess(), addr, p.size) != FALSE;
        DWORD ignored = 0;
        const bool reprot = VirtualProtect(addr, p.size, p.protection, &ignored) != FALSE;
        MEMORY_BASIC_INFORMATION info{};
        return flushed && reprot && VirtualQuery(addr, &info, sizeof(info)) &&
               info.Protect == p.protection && std::memcmp(addr, bytes.data(), p.size) == 0;
    }
};
// --------------------------------------------------------------- 全局 ----
uint8_t*       g_base = nullptr;
PresentFn      g_native = nullptr;
SchedFn        g_schedNative = nullptr;
RingSnapshotFn g_ringSnapshot = nullptr;
TimestampFn    g_tsNative = nullptr;
LARGE_INTEGER  g_freq{};
std::atomic<bool> g_enabled{false};
std::atomic<Mode> g_mode{Mode::Off};
std::atomic<bool> g_installed{false};
std::atomic<uint32_t> g_installedPatches{0};   // 实际安装的补丁数（release 只还原这么多）
Patch          g_patches[3]{};
ImageBackend   g_backend{};

std::atomic<uint64_t> g_outputs{0}, g_schedCalls{0}, g_extraWaitNs{0};
std::atomic<uint64_t> g_meterCalls{0}, g_meterWaits{0};   // 诊断：帧级 meter 调用/真正等待次数
std::atomic<bool>     g_meterAccumulate{false};           // trend：相位累加(不每次按真实 flip 重锚)
std::atomic<int64_t>  g_sourcePeriodNs{0};
std::atomic<bool>     g_deadlineFix{false};   // 是否 hook timestamp thunk（默认 false=schedule-only）
std::atomic<bool>     g_schedOn{true};        // 是否把中间帧交给 provider 调度器（默认 true）
std::atomic<bool>     g_meterOn{false};       // DPL-Pacer（双卡 flip metering）
std::atomic<bool>     g_frameMeterOn{false};  // 帧级 meter（Detour 每帧等 waitable）
std::atomic<void*>    g_frameWaitable{nullptr};// FRAME_LATENCY_WAITABLE_OBJECT 句柄
std::atomic<int64_t>  g_flipQpcNs{0};         // 最近一次翻转的 QPC（ns）
std::atomic<int64_t>  g_flipPeriodNs{0};      // vblank 周期（ns）
std::atomic<uint64_t> g_flipCount{0};         // 翻转计数（SyncRefreshCount）
std::atomic<uint64_t> g_resetEpoch{1};
std::atomic<uint32_t> g_activeCallbacks{0};

struct CallbackScope {
    CallbackScope() noexcept { g_activeCallbacks.fetch_add(1, std::memory_order_acq_rel); }
    ~CallbackScope() { g_activeCallbacks.fetch_sub(1, std::memory_order_release); }
};

// ------------------------------------------------ 输出间隔 profiler ----
struct OutputRecord { int64_t before = 0, after = 0, result = 0; };
SRWLOCK        g_outLock = SRWLOCK_INIT;
std::array<OutputRecord, 512> g_outRecords{};
size_t         g_outPos = 0, g_outSize = 0;

void RecordOutput(int64_t before, int64_t after, int64_t result) noexcept {
    if (!TryAcquireSRWLockExclusive(&g_outLock)) return;
    g_outRecords[g_outPos] = { before, after, result };
    g_outPos = (g_outPos + 1) % g_outRecords.size();
    g_outSize = std::min(g_outSize + 1, g_outRecords.size());
    ReleaseSRWLockExclusive(&g_outLock);
}

void ResetOutput() noexcept {
    if (!TryAcquireSRWLockExclusive(&g_outLock)) return;
    g_outPos = 0; g_outSize = 0;
    ReleaseSRWLockExclusive(&g_outLock);
}

// ------------------------------------------------------------- QPC ----
inline int64_t NsFromQpc(int64_t d) {
    return g_freq.QuadPart > 0 ? (d / g_freq.QuadPart) * 1000000000LL +
                                 (d % g_freq.QuadPart) * 1000000000LL / g_freq.QuadPart : 0;
}
inline int64_t QpcFromNs(int64_t ns) {
    return g_freq.QuadPart > 0 ? (ns * g_freq.QuadPart) / 1000000000LL : 0;
}
inline double MsFromQpc(int64_t q) {
    return g_freq.QuadPart > 0 ? (q * 1000.0) / g_freq.QuadPart : 0.0;
}

// ------------------------------------------------ 每线程时序状态 ----
constexpr int32_t kSampleCount = 15;
thread_local int64_t g_lastBurstQpc = 0;
thread_local int64_t g_periodNs = 0;
thread_local int64_t g_intervalQpc = 0;
thread_local int64_t g_targetQpc = 0;
thread_local int64_t g_samples[kSampleCount]{};
thread_local int32_t g_sampleCount = 0;
thread_local int32_t g_samplePos = 0;
thread_local uint8_t* g_ring = nullptr;
thread_local int64_t g_nextDeadlineNs = 0;
thread_local int64_t g_meterNextQpcNs = 0;   // DPL-Pacer：下一个输出的目标 vblank QPC(ns)
thread_local int64_t g_meterAnchorQpc = 0;   // DPL-Pacer：上次使用的 flip 基（用于重锚检测）
thread_local int64_t g_burstStepNs = 0;
thread_local uint32_t g_lastTsIndex = 0;
thread_local uint32_t g_lastTsCountPlus1 = 0;
thread_local uint64_t g_workerEpoch = 0;
thread_local void*    g_workerContext = nullptr;
thread_local int64_t  g_workerLastQpc = 0;

inline void EnterContext(void* ctx) noexcept {
    LARGE_INTEGER now{}; QueryPerformanceCounter(&now);
    const uint64_t epoch = g_resetEpoch.load(std::memory_order_acquire);
    if (g_workerEpoch != epoch || g_workerContext != ctx ||
        (g_workerLastQpc && NsFromQpc(now.QuadPart - g_workerLastQpc) >= 500000000)) {
        g_lastBurstQpc = 0; g_periodNs = 0; g_intervalQpc = 0; g_targetQpc = 0;
        for (auto& s : g_samples) s = 0;
        g_sampleCount = 0; g_samplePos = 0; g_ring = nullptr;
        g_nextDeadlineNs = 0; g_burstStepNs = 0; g_lastTsIndex = 0; g_lastTsCountPlus1 = 0;
        g_meterNextQpcNs = 0;   // DPL-Pacer 重锚
        g_workerEpoch = epoch; g_workerContext = ctx;
    }
    g_workerLastQpc = now.QuadPart;
    g_ring = static_cast<uint8_t*>(ctx) + RingOffset;
}

inline bool SchedulerUsable(void* ctx) {
    const auto* b = static_cast<const uint8_t*>(ctx);
    return b[SchedLimiterOffset] == 0 && b[SchedEnableOffset] != 0;
}



// ------------------------------------------------ 周期估计与等待 ----
inline void PushPeriod(int64_t ns) {
    if (ns <= 0) return;
    g_samples[g_samplePos] = ns;
    g_samplePos = (g_samplePos + 1) % kSampleCount;
    if (g_sampleCount < kSampleCount) ++g_sampleCount;
    int64_t sorted[kSampleCount];
    std::memcpy(sorted, g_samples, sizeof(int64_t) * g_sampleCount);
    for (int32_t i = 1; i < g_sampleCount; ++i) {
        int64_t key = sorted[i];
        int32_t j = i - 1;
        while (j >= 0 && sorted[j] > key) { sorted[j + 1] = sorted[j]; --j; }
        sorted[j + 1] = key;
    }
    g_periodNs = sorted[g_sampleCount / 2];
}

inline void NoteFrame(uint64_t index, uint64_t count, int64_t nowQpc) {
    if (index > 1) return;
    if (g_lastBurstQpc != 0) PushPeriod(NsFromQpc(nowQpc - g_lastBurstQpc));
    g_lastBurstQpc = nowQpc;
    const int64_t source = g_sourcePeriodNs.load(std::memory_order_relaxed);
    if (source > 0) g_periodNs = source;   // §B1：锚 tick，免疫 credit 反馈
    if (g_periodNs > 0 && g_freq.QuadPart > 0) {
        g_intervalQpc = QpcFromNs(g_periodNs / (static_cast<int64_t>(count) + 1));
    }
}

inline void WaitUntil(int64_t targetQpc) {
    LARGE_INTEGER now; QueryPerformanceCounter(&now);
    const int64_t yieldBelow = QpcFromNs(200000);   // 200us
    int spins = 0;
    while (now.QuadPart < targetQpc) {
        if ((targetQpc - now.QuadPart) > yieldBelow) Sleep(0);
        else YieldProcessor();
        // 防御：异常大目标（时钟跳变）时不要无限忙等
        if (++spins > 2000000) break;
        QueryPerformanceCounter(&now);
    }
}

inline void PaceFrame(uint64_t index, uint64_t count) {
    const int64_t multiplier = static_cast<int64_t>(count) + 1;
    if (multiplier <= 2) return;   // 仅 3x+ 才需要批内节奏
    LARGE_INTEGER now; QueryPerformanceCounter(&now);
    NoteFrame(index, count, now.QuadPart);
    if (index <= 1) {
        if (g_periodNs <= 0 || g_intervalQpc <= 0) return;
        g_targetQpc = now.QuadPart + g_intervalQpc;
    } else {
        if (g_intervalQpc <= 0) return;
        g_targetQpc += g_intervalQpc;
    }
    const int64_t latest = now.QuadPart + QpcFromNs(g_periodNs);
    if (g_targetQpc > latest) g_targetQpc = latest;   // 有界追赶：过期不补 now+I
    WaitUntil(g_targetQpc);
    LARGE_INTEGER end; QueryPerformanceCounter(&end);
    g_extraWaitNs.fetch_add(NsFromQpc(end.QuadPart - now.QuadPart), std::memory_order_relaxed);
}

inline void ScheduleFrame(void* ctx, uint8_t* burst, uint64_t index) {
    if (g_schedNative == nullptr || g_ringSnapshot == nullptr) return;
    g_ring = reinterpret_cast<uint8_t*>(ctx) + RingOffset;
    alignas(16) uint8_t timing[0x20]{};
    g_ringSnapshot(reinterpret_cast<uint8_t*>(ctx) + RingOffset, timing);
    const uint8_t gate = burst[BurstGateOffset] & 1;
    const uint64_t count = *reinterpret_cast<uint64_t*>(burst + 8);
    LARGE_INTEGER before; QueryPerformanceCounter(&before);
    NoteFrame(index, count, before.QuadPart);
    const bool scheduled = g_schedNative(ctx, burst, gate, timing, static_cast<uint32_t>(index));
    LARGE_INTEGER after; QueryPerformanceCounter(&after);
    (void)scheduled;
    g_schedCalls.fetch_add(1, std::memory_order_relaxed);
    g_extraWaitNs.fetch_add(NsFromQpc(after.QuadPart - before.QuadPart), std::memory_order_relaxed);
}

inline bool ProviderPacesLastFrame(void* ctx, const uint8_t* burst, uint64_t count) {
    if (count <= 2) return false;
    const auto* b = reinterpret_cast<const uint8_t*>(ctx);
    return b[LimiterEnabledOffset] != 0 && *reinterpret_cast<const uint32_t*>(burst + BurstLimiterField) == 0;
}

// 只拦 provider burst 循环内中间帧 / 最后一帧的 present。
inline void TryPace(void* ctx, void* arg5, void* arg6, uint64_t arg7, bool isLast) {
    if (arg5 == nullptr) return;
    const uint8_t flag = static_cast<uint8_t>(arg7);
    if (flag != (isLast ? 0 : 1)) return;
    auto* burst = reinterpret_cast<uint8_t*>(arg5) - 0x38;
    const uint64_t count = *reinterpret_cast<uint64_t*>(burst + 8);
    if (count < 2 || count > 3) return;   // 仅 3x/4x（count=插帧数 2/3）
    uint64_t index = count;
    if (!isLast) {
        auto* frames = *reinterpret_cast<uint8_t**>(burst);
        if (frames == nullptr || reinterpret_cast<uint8_t*>(arg6) < frames) return;
        const uint64_t off = reinterpret_cast<uint8_t*>(arg6) - frames;
        if ((off % 8) != 0) return;
        index = off / 8;
        if (index < 1 || index >= count) return;
    }
    if (g_schedOn.load(std::memory_order_relaxed) && g_schedNative != nullptr && SchedulerUsable(ctx)) {
        if (!isLast) ScheduleFrame(ctx, burst, index);
        return;
    }
    if (isLast && ProviderPacesLastFrame(ctx, burst, count)) return;
    PaceFrame(index, count);
}


// ------------------------------------------------ DPL-Pacer（双卡 flip metering）----
// 在 present thunk 里把每张输出钉到显示卡的真实 vblank 槽位（见 docs/rewrite/30）。
inline void MeterPace() noexcept {
    LARGE_INTEGER now{}; QueryPerformanceCounter(&now);
    const int64_t nowNs = NsFromQpc(now.QuadPart);
    const int64_t period = g_flipPeriodNs.load(std::memory_order_relaxed);
    if (period <= 0) return;                       // 无锚点：退化为不接管
    g_meterCalls.fetch_add(1, std::memory_order_relaxed);
    // ★ 每批重锚（默认）：flip 基(SyncQPCTime)每批更新，变化就重算网格目标，避免长跑漂移。
    //   trend 模式(g_meterAccumulate)：**不重锚**，纯相位累加(next += period)，消除变量场景拍频。
    const int64_t curBase = g_flipQpcNs.load(std::memory_order_relaxed);
    if (!g_meterAccumulate.load(std::memory_order_relaxed)) {
        if (curBase != g_meterAnchorQpc) { g_meterAnchorQpc = curBase; g_meterNextQpcNs = 0; }
    }
    int64_t target = g_meterNextQpcNs;
    if (target <= 0) {
        int64_t base = curBase;
        if (base <= 0 || base > nowNs) base = nowNs;
        const int64_t steps = (nowNs >= base) ? ((nowNs - base) / period + 1) : 1;
        target = base + steps * period;
    }
    const int64_t marginNs = 1000000;              // 1ms：等到"恰在 vblank 前"，让 Present(1,0) 落到该 vblank
    if (nowNs + marginNs < target) {
        const int64_t waitTicks = QpcFromNs(target - marginNs - nowNs);
        WaitUntil(now.QuadPart + waitTicks);
        g_meterWaits.fetch_add(1, std::memory_order_relaxed);
        g_extraWaitNs.fetch_add(target - marginNs - nowNs, std::memory_order_relaxed);
    }
    // 下一个输出 → 下一个 vblank；有界追赶（落后就从 now 重锚，不 burst/不欠债）
    g_meterNextQpcNs = target + period;
    if (g_meterNextQpcNs <= nowNs) g_meterNextQpcNs = nowNs + period;
}

// --------------------------------------------------------- detour 目标 ----
int64_t __fastcall Detour(void* ctx, uint32_t a2, uint32_t a3, uint64_t a4,
                          void* arg5, void* arg6, uint64_t arg7) noexcept {
    CallbackScope cb;
    const bool frameMeter = g_frameMeterOn.load(std::memory_order_relaxed);
    const bool enabled = g_enabled.load(std::memory_order_relaxed);
    if (frameMeter || (enabled && g_meterOn.load(std::memory_order_relaxed))) {
        // ★ 帧级 meter（正确做法）：**时间基准**——把每张输出帧对齐到 flip 锚定的 vblank 网格
        //   （MeterPace 用 GetFrameStatistics 喂来的真实翻转相位；每帧延到下一个 vblank 槽）。
        //   批内 k 帧被摊到真实显示周期（VRR 跟随），输出超过显示率的帧被网格钳住 => over-supply 自消。
        //   注意：不能用 waitable 做逐帧——那是「可渲染缓冲数」计数信号（latency 深度），批内连等 k 次
        //   会超出令牌数而逐帧超时（实测 100ms/帧 -> 15fps）；时间基准才适合 present 处的逐帧平滑。
        EnterContext(ctx);
        MeterPace();
    } else if (enabled) {
        EnterContext(ctx);
        auto* caller = reinterpret_cast<uint8_t*>(_ReturnAddress());
        if (caller == g_base + PacedCallerRva)      TryPace(ctx, arg5, arg6, arg7, false);
        else if (caller == g_base + LastFrameCallerRva) TryPace(ctx, arg5, arg6, arg7, true);
    }
    g_outputs.fetch_add(1, std::memory_order_relaxed);
    LARGE_INTEGER before{}, after{};
    QueryPerformanceCounter(&before);
    const int64_t result = g_native != nullptr ? g_native(ctx, a2, a3, a4, arg5, arg6, arg7) : 0;
    QueryPerformanceCounter(&after);
    RecordOutput(before.QuadPart, after.QuadPart, result);
    return result;
}

bool __fastcall SchedForwarder(void* ctx, void* burst, uint8_t gate, void* timing, uint32_t index) noexcept {
    CallbackScope cb;
    EnterContext(ctx);
    return g_schedNative != nullptr && g_schedNative(ctx, burst, gate, timing, index);
}

// 修正 SDK deadline：fixed-anchor + fixed-step（有界追赶，不跨 burst 拖欠）。
void* __fastcall TsDetour(void* a1, int64_t* out, void* lookup, void* timing,
                          uint32_t index, uint32_t countPlus1) noexcept {
    CallbackScope cb;
    void* const result = g_tsNative != nullptr ? g_tsNative(a1, out, lookup, timing, index, countPlus1) : nullptr;
    if (!g_enabled.load(std::memory_order_relaxed)) return result;
    if (out == nullptr || timing == nullptr || index == 0 || index > 3 ||
        countPlus1 < 3 || countPlus1 > 4 || index >= countPlus1) return result;

    const int64_t median = *reinterpret_cast<const int64_t*>(
        reinterpret_cast<const uint8_t*>(timing) + 8);
    const int64_t inputPeriod = g_sourcePeriodNs.load(std::memory_order_relaxed);
    const int64_t unit = (inputPeriod > 0 ? inputPeriod : median) /
                         static_cast<int64_t>(countPlus1);
    if (unit <= 0) return result;

    const bool fresh = g_lastTsIndex == 0 || index == 1 || index <= g_lastTsIndex ||
                       countPlus1 != g_lastTsCountPlus1;
    if (fresh) {
        int64_t nativeUnit = median / static_cast<int64_t>(countPlus1);
        if (g_ring != nullptr) {
            float f = *reinterpret_cast<const float*>(g_ring + RingMeasuredOffset);
            if (!(f >= 0.125f) || f > 500.0f) f = 500.0f;
            const int64_t clampedUnit = static_cast<int64_t>(f * 1000000.0f) /
                                        static_cast<int64_t>(countPlus1);
            if (clampedUnit < nativeUnit) nativeUnit = clampedUnit;
        }
        g_nextDeadlineNs = *out + static_cast<int64_t>(index) * (unit - nativeUnit);
        g_burstStepNs = unit;
    } else {
        g_nextDeadlineNs += static_cast<int64_t>(index - g_lastTsIndex) * g_burstStepNs;
    }
    g_lastTsIndex = index;
    g_lastTsCountPlus1 = countPlus1;
    *out = g_nextDeadlineNs;
    return result;
}


// ------------------------------------------------- 事务式补丁安装 ----
PatchResult InstallPatches(Patch* patches, size_t n, ImageBackend& be) noexcept {
    for (size_t i = 0; i < n; ++i) if (!be.Preflight(patches[i])) return PatchResult::Rejected;
    for (size_t i = 0; i < n; ++i) {
        if (be.Write(patches[i], false)) continue;
        bool restored = true;
        for (size_t j = i + 1; j > 0; --j) restored &= be.Write(patches[j - 1], true);
        return restored ? PatchResult::RolledBack : PatchResult::Poisoned;
    }
    return PatchResult::Success;
}
bool RestorePatches(Patch* patches, size_t n, ImageBackend& be) noexcept {
    bool ok = true;
    for (size_t j = n; j > 0; --j) ok &= be.Write(patches[j - 1], true);
    return ok;
}

// --------------------------------------------------- 模块身份校验 ----
bool KnownFile(HMODULE module) noexcept {
    wchar_t path[32768]{};
    const DWORD len = GetModuleFileNameW(module, path, static_cast<DWORD>(std::size(path)));
    if (!len || len >= std::size(path)) return false;
    HANDLE file = CreateFileW(path, GENERIC_READ, FILE_SHARE_READ, nullptr,
                              OPEN_EXISTING, FILE_ATTRIBUTE_NORMAL, nullptr);
    if (file == INVALID_HANDLE_VALUE) return false;
    LARGE_INTEGER size{};
    bool ok = GetFileSizeEx(file, &size) && size.QuadPart == 22957432;
    BCRYPT_ALG_HANDLE alg = nullptr;
    BCRYPT_HASH_HANDLE hash = nullptr;
    if (ok) ok = BCryptOpenAlgorithmProvider(&alg, BCRYPT_SHA256_ALGORITHM, nullptr, 0) >= 0;
    if (ok) ok = BCryptCreateHash(alg, &hash, nullptr, 0, nullptr, 0, 0) >= 0;
    std::array<uint8_t, 65536> buf{};
    DWORD bytes = 0;
    while (ok) {
        if (!ReadFile(file, buf.data(), static_cast<DWORD>(buf.size()), &bytes, nullptr)) { ok = false; break; }
        if (!bytes) break;
        ok = BCryptHashData(hash, buf.data(), bytes, 0) >= 0;
    }
    std::array<uint8_t, 32> digest{};
    if (ok) ok = BCryptFinishHash(hash, digest.data(), static_cast<ULONG>(digest.size()), 0) >= 0;
    constexpr std::array<uint8_t, 32> expected{ 0xEC,0x5E,0x0C,0x65,0xE0,0x75,0x57,0x0C,
        0x6E,0xDE,0x72,0x61,0x8B,0xB6,0x66,0xD0,0xBE,0x0C,0x2E,0x10,0xB2,0xEA,0x97,0x62,
        0xC0,0xFE,0x8C,0xB8,0xE3,0x75,0xAB,0x27 };
    if (hash) BCryptDestroyHash(hash);
    if (alg) BCryptCloseAlgorithmProvider(alg, 0);
    CloseHandle(file);
    return ok && digest == expected;
}

// 构造 present/scheduler/timestamp 三个 thunk 的补丁（E9 rel32 CC.. -> FF 25 [8B 目标]）。
void MakeThunkPatches(Patch out[3]) {
    const uint8_t* originals[3] = { PresentThunkExpected, SchedThunkExpected, TimestampThunkExpected };
    const uint32_t rvas[3] = { PresentThunkRva, SchedThunkRva, TimestampThunkRva };
    const uintptr_t targets[3] = {
        reinterpret_cast<uintptr_t>(&Detour),
        reinterpret_cast<uintptr_t>(&SchedForwarder),
        reinterpret_cast<uintptr_t>(&TsDetour) };
    for (int i = 0; i < 3; ++i) {
        Patch& p = out[i];
        p = Patch{};
        p.rva = rvas[i];
        p.size = 16;
        std::memcpy(p.original.data(), originals[i], 16);
        p.replacement.fill(0xCC);
        p.replacement[0] = 0xFF; p.replacement[1] = 0x25;
        std::memset(p.replacement.data() + 2, 0, 4);
        std::memcpy(p.replacement.data() + 6, &targets[i], 8);
    }
}


}  // namespace
// =====================================================================
//  公共 API
// =====================================================================
namespace { std::atomic<bool> s_poisoned{false}; }

bool acquire(HMODULE module, void* create_entry, uint32_t interpolated, bool observe_only,
             Mode* mode, const char** err) {
    auto seterr = [&](const char* e) { if (err) *err = e; return false; };
    if (err) *err = "";
    if (module == nullptr) return seterr("module null");
    if (g_installed.load()) { if (mode) *mode = g_mode.load(); return true; }
    if (s_poisoned.load()) return seterr("poisoned (previous release failed; restart required)");

    if (!KnownFile(module)) return seterr("libxess_fg.dll identity/hash not in allowlist");
    auto* base = reinterpret_cast<uint8_t*>(module);
    const auto* dos = reinterpret_cast<const IMAGE_DOS_HEADER*>(base);
    if (dos->e_magic != IMAGE_DOS_SIGNATURE || dos->e_lfanew <= 0 || dos->e_lfanew > 4096)
        return seterr("PE DOS header unsupported");
    const auto* nt = reinterpret_cast<const IMAGE_NT_HEADERS64*>(base + dos->e_lfanew);
    if (nt->Signature != IMAGE_NT_SIGNATURE || nt->FileHeader.Machine != IMAGE_FILE_MACHINE_AMD64 ||
        nt->FileHeader.TimeDateStamp != 0x69CB0F4D ||
        nt->OptionalHeader.SizeOfImage != 0x015ED000 ||
        nt->OptionalHeader.Magic != IMAGE_NT_OPTIONAL_HDR64_MAGIC)
        return seterr("PE identity not supported");

    const auto entry = reinterpret_cast<uintptr_t>(create_entry);
    if (entry < reinterpret_cast<uintptr_t>(base) ||
        entry >= reinterpret_cast<uintptr_t>(base) + 0x015ED000 ||
        create_entry != reinterpret_cast<const void*>(GetProcAddress(module, "xefgSwapChainD3D12CreateContext")))
        return seterr("create entry not within pinned provider");

    g_backend = ImageBackend{ base, nt->OptionalHeader.SizeOfImage };
    const uint32_t nativeRvas[4] = { NativePresentRva, SchedFnRva, TimestampFnRva, RingSnapshotFnRva };
    for (int i = 0; i < 4; ++i) {
        MEMORY_BASIC_INFORMATION info{};
        if (!VirtualQuery(base + nativeRvas[i], &info, sizeof(info)) || info.AllocationBase != base ||
            info.State != MEM_COMMIT || info.Protect != PAGE_EXECUTE_READ ||
            std::memcmp(base + nativeRvas[i], NativeExpected[i], 16) != 0)
            return seterr("native provider prologue mismatch");
    }
    if (!QueryPerformanceFrequency(&g_freq) || g_freq.QuadPart <= 0) return seterr("QPC freq unavailable");

    g_base         = base;
    g_native       = reinterpret_cast<PresentFn>(base + NativePresentRva);
    g_schedNative  = reinterpret_cast<SchedFn>(base + SchedFnRva);
    g_ringSnapshot = reinterpret_cast<RingSnapshotFn>(base + RingSnapshotFnRva);
    g_tsNative     = reinterpret_cast<TimestampFn>(base + TimestampFnRva);

    MakeThunkPatches(g_patches);
    // Present 必装；takeover 时 Sched thunk 也装（SchedForwarder 透明转发；由 TryPace 决定
    //   走 native 调度还是 QPC PaceFrame，开关 = g_schedOn）；Timestamp(deadline) 由 g_deadlineFix 决定。
    const bool wantTakeover = !observe_only && (interpolated >= 2u && interpolated <= 3u);
    const bool tsOn    = g_deadlineFix.load(std::memory_order_relaxed);
    const bool metered = g_meterOn.load(std::memory_order_relaxed);
    Patch inst[3];
    uint32_t nPatches = 0;
    inst[nPatches++] = g_patches[0];                              // Present（观测 + 拦中间帧）
    if (wantTakeover && !metered) { inst[nPatches++] = g_patches[1]; }        // Sched（meter 不装）
    if (wantTakeover && !metered && tsOn) { inst[nPatches++] = g_patches[2]; }  // TS（meter 不装）
    for (uint32_t i = 0; i < nPatches; ++i) { g_patches[i] = inst[i]; }
    const PatchResult r = InstallPatches(g_patches, nPatches, g_backend);
    if (r != PatchResult::Success) {
        s_poisoned = (r == PatchResult::Poisoned);
        g_base = nullptr; g_native = nullptr; g_schedNative = nullptr; g_ringSnapshot = nullptr; g_tsNative = nullptr;
        return seterr(r == PatchResult::Rejected ? "original bytes/protection mismatch" :
                      r == PatchResult::RolledBack ? "write failed; rolled back" :
                      "rollback failed; restart required");
    }
    // takeover = 拦中间帧并排时序（native 调度或 QPC PaceFrame，由 g_schedOn 决定）。
    const bool realTakeover = wantTakeover;

    ResetOutput();
    g_outputs = 0; g_schedCalls = 0; g_extraWaitNs = 0;
    g_resetEpoch.fetch_add(1, std::memory_order_release);
    g_enabled.store(realTakeover, std::memory_order_release);
    g_mode.store(realTakeover ? Mode::Takeover : Mode::Observe, std::memory_order_release);
    g_installed.store(true, std::memory_order_release);
    g_installedPatches.store(nPatches, std::memory_order_release);
    if (mode) *mode = g_mode.load();
    return true;
}


void release(bool workers_stopped) {
    if (!g_installed.load()) return;
    bool ok = workers_stopped && g_activeCallbacks.load(std::memory_order_acquire) == 0;
    if (ok) {
        const uint32_t n = g_installedPatches.load(std::memory_order_acquire);
        ok = RestorePatches(g_patches, n, g_backend);
        if (ok) {
            g_enabled.store(false, std::memory_order_release);
            g_installed.store(false, std::memory_order_release);
            g_mode.store(Mode::Off, std::memory_order_release);
        }
    }
    if (!ok) s_poisoned = true;   // 无法安全恢复：本进程不再重建
    ResetOutput();
}

void set_source_period_ns(int64_t ns) { g_sourcePeriodNs.store(ns, std::memory_order_relaxed); }
void set_enabled(bool on) { if (g_installed.load()) g_enabled.store(on, std::memory_order_release); }
void set_deadline_fix(bool on) { g_deadlineFix.store(on, std::memory_order_release); }
void set_sched(bool on) { g_schedOn.store(on, std::memory_order_release); }
void set_meter(bool on) { g_meterOn.store(on, std::memory_order_release); }
void set_frame_meter(bool on) { g_frameMeterOn.store(on, std::memory_order_release); }
void set_meter_accumulate(bool on) { g_meterAccumulate.store(on, std::memory_order_release); }
void set_frame_waitable(void* handle) { g_frameWaitable.store(handle, std::memory_order_release); }
bool frame_meter_live() {
    return g_frameMeterOn.load(std::memory_order_acquire) &&
           g_frameWaitable.load(std::memory_order_acquire) != nullptr;
}
void set_flip_anchor(uint64_t sync_count, int64_t qpc_ns, int64_t period_ns) {
    g_flipCount.store(sync_count, std::memory_order_relaxed);
    if (qpc_ns > 0) { g_flipQpcNs.store(qpc_ns, std::memory_order_relaxed); }
    if (period_ns > 0) { g_flipPeriodNs.store(period_ns, std::memory_order_relaxed); }
}
bool installed() { return g_installed.load(); }
Mode mode() { return g_mode.load(); }
uint64_t meter_calls() { return g_meterCalls.load(std::memory_order_relaxed); }
uint64_t meter_waits() { return g_meterWaits.load(std::memory_order_relaxed); }
int64_t  meter_period_ns() { return g_flipPeriodNs.load(std::memory_order_relaxed); }

BatchStats stats(double vblank_ms) {
    BatchStats s{};
    s.outputs = g_outputs.exchange(0, std::memory_order_relaxed);
    s.scheduler_calls = g_schedCalls.exchange(0, std::memory_order_relaxed);
    s.extra_wait_ns = g_extraWaitNs.exchange(0, std::memory_order_relaxed);

    std::array<int64_t, 512> ticks{};
    size_t count = 0;
    if (TryAcquireSRWLockShared(&g_outLock)) {
        count = g_outSize;
        for (size_t i = 0; i < count; ++i) ticks[i] = g_outRecords[i].before;
        ReleaseSRWLockShared(&g_outLock);
    }
    if (count >= 2) {
        std::sort(ticks.begin(), ticks.begin() + count);   // 时间戳升序
        const size_t n = count - 1;
        int64_t mn = 0, mx = 0;
        uint32_t dup = 0, gap = 0;
        for (size_t i = 0; i < n; ++i) {
            const int64_t d = ticks[i + 1] - ticks[i];
            ticks[i] = d;                                   // 存进 [0,n)：提交间隔
            if (i == 0 || d < mn) mn = d;
            if (i == 0 || d > mx) mx = d;
            if (vblank_ms > 0.0) {
                const double ms = MsFromQpc(d);
                if (ms < 0.5 * vblank_ms)  ++dup;           // 两帧挤一格
                if (ms >= 1.5 * vblank_ms) ++gap;           // 漏一格
            }
        }
        s.interval_samples   = static_cast<uint32_t>(n);
        s.interval_min_ms    = MsFromQpc(mn);
        s.interval_max_ms    = MsFromQpc(mx);
        s.dup_lt_half_vb     = dup;
        s.gap_ge_1p5_vb      = gap;
        std::sort(ticks.begin(), ticks.begin() + n);
        auto pct = [&](size_t p) { return MsFromQpc(ticks[(n - 1) * p / 100]); };
        s.interval_p50_ms = pct(50);
        s.interval_p95_ms = pct(95);
        s.interval_p99_ms = pct(99);
    }
    ResetOutput();
    return s;
}

void reset_stats() {
    g_outputs = 0; g_schedCalls = 0; g_extraWaitNs = 0;
    g_meterCalls = 0; g_meterWaits = 0;
    ResetOutput();
}


}  // namespace mgpu::fg::xefg_pacing
#endif  // _WIN32
