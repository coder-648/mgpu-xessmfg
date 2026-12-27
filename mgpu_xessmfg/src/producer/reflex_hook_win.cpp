// ============================================================================
//  mgpu_xessmfg / src / producer / reflex_hook_win.cpp   （Windows 专用，自有实现）
//
//  Step 0（docs/rewrite/70）：Reflex / NVAPI 低延迟接口**观测**（默认关，不改行为）
//
//  · 在 nvapi64.dll 的 `nvapi_QueryInterface` 导出上装 MinHook（nvapi 已加载时/
//    模块加载钩子通知时调用，可重试）；
//  · 对以下 6 个接口返回薄包装：调用真实函数前后记 QPC，字段以 key=value 写
//    `reflex_sleep.csv`（env MGPU_REFLEX_LOG=1；或给绝对路径；见 trace_sink.h）：
//      NvAPI_D3D_SetSleepMode / NvAPI_D3D_Sleep / NvAPI_D3D_SetLatencyMarker /
//      NvAPI_D3D_GetLatency / NvAPI_D3D_GetSleepStatus / NvAPI_D3D_SetReflexSync
//  · 目的（69 §8 / 70 Step 0 判定点）：
//      1) 游戏 Reflex 的 Sleep 每帧睡多久、在哪个线程（是否已替代我们的限帧器）；
//      2) 我们的 producer 限帧等待与 Reflex sleep 如何分摊 tick（是否双重等待）；
//      3) SetSleepMode 的 minimumIntervalUs / bLowLatencyMode / markers 配置；
//      4) GetLatency 报告的 per-frame（inputSample→sim→submit→present→gpu）时间线。
//
//  ABI 结构按 NVIDIA 官方 nvapi.h（Open-Source）复制（#pragma pack(push,8)）：
//    NV_SET_SLEEP_MODE_PARAMS_V1 / NV_GET_SLEEP_STATUS_PARAMS_V1 /
//    NV_LATENCY_MARKER_PARAMS_V1 / NV_LATENCY_RESULT_PARAMS_V1 /
//    NV_SET_REFLEX_SYNC_PARAMS_V1
//  接口 ID 取官方 nvapi_interface.h：
//    GetSleepStatus 0xaef96ca1 / SetSleepMode 0xac1ca9e0 / Sleep 0x852cd1d2 /
//    SetReflexSync  0xb9f6faff / GetLatency 0x1a587f9c / SetLatencyMarker 0xd9984c05
// ============================================================================
#ifdef _WIN32
#ifndef NOMINMAX
#define NOMINMAX
#endif
#include <windows.h>
#include <cstdint>
#include <cstdio>
#include <cstdarg>
#include <cstring>

#include <MinHook.h>

#include "mgpu/runtime/fg_api.h"
#include "mgpu/runtime/trace_sink.h"
#include "mgpu/runtime/qpc_us_win.h"
#include "mgpu/shim/shim_ini_win.h"

namespace mgpu::fg {
namespace reflex_hook {
namespace {

using pfn_query = void* (__cdecl*)(unsigned int);

constexpr unsigned kIdGetSleepStatus   = 0xaef96ca1u;
constexpr unsigned kIdSetSleepMode     = 0xac1ca9e0u;
constexpr unsigned kIdSleep            = 0x852cd1d2u;
constexpr unsigned kIdSetReflexSync    = 0xb9f6faffu;
constexpr unsigned kIdGetLatency       = 0x1a587f9cu;
constexpr unsigned kIdSetLatencyMarker = 0xd9984c05u;

#pragma pack(push, 8)
struct SetSleepModeParams {          // NV_SET_SLEEP_MODE_PARAMS_V1 (size 44)
    uint32_t version;
    uint8_t  bLowLatencyMode;
    uint8_t  bLowLatencyBoost;
    uint32_t minimumIntervalUs;
    uint8_t  bUseMarkersToOptimize;
    uint8_t  bUseMinQueueTime;
    uint8_t  rsvd[30];
};
struct GetSleepStatusParams {        // NV_GET_SLEEP_STATUS_PARAMS_V1 (size 136)
    uint32_t version;
    uint8_t  bLowLatencyMode;
    uint8_t  bFsVrr;
    uint8_t  bCplVsyncOn;
    uint32_t sleepIntervalUs;
    uint8_t  bUseGameSleep;
    uint8_t  bFullscreenIFlip;
    uint8_t  fgMultiplier;
    uint8_t  bDfgControl;
    uint32_t dfgFrameTimeTargetUs;
    uint8_t  rsvd[114];
};
struct LatencyMarkerParams {         // NV_LATENCY_MARKER_PARAMS_V1 (size 88)
    uint32_t version;
    uint64_t frameID;
    int32_t  markerType;
    uint64_t rsvd0;
    uint8_t  rsvd[56];
};
struct ReflexSyncParams {            // NV_SET_REFLEX_SYNC_PARAMS_V1 (size 48)
    uint32_t version;
    uint32_t flags;                  // bEnable:1 | bDisable:1 | flagsRsvd:30
    uint32_t vblankIntervalUs;
    int32_t  timeInQueueUs;
    uint32_t timeInQueueUsTarget;
    uint8_t  fgMultiplier;
    uint8_t  dfgMaxMultiplier;
    uint8_t  rsvd1[2];
    uint32_t dfgTargetFps;
    uint8_t  rsvd[20];
};
struct LatencyResultParams {         // NV_LATENCY_RESULT_PARAMS_V1 (size 15400)
    uint32_t version;                // 官方定义里 version 在最前（后跟 8 字节对齐的 frameReport）
    struct FrameReport {
        uint64_t frameID;
        uint64_t inputSampleTime;
        uint64_t simStartTime;
        uint64_t simEndTime;
        uint64_t renderSubmitStartTime;
        uint64_t renderSubmitEndTime;
        uint64_t presentStartTime;
        uint64_t presentEndTime;
        uint64_t driverStartTime;
        uint64_t driverEndTime;
        uint64_t osRenderQueueStartTime;
        uint64_t osRenderQueueEndTime;
        uint64_t gpuRenderStartTime;
        uint64_t gpuRenderEndTime;
        uint32_t gpuActiveRenderTimeUs;
        uint32_t gpuFrameTimeUs;
        uint64_t cameraConstructedTime;
        uint32_t crossAdapterCopyTimeUs;
        uint32_t aiFrameTimeUs;
        uint8_t  rsvd[104];
    } frameReport[64];
    uint8_t  rsvd[32];
};
#pragma pack(pop)

static_assert(sizeof(SetSleepModeParams)   == 44u,    "NV_SET_SLEEP_MODE_PARAMS_V1 layout");
static_assert(sizeof(GetSleepStatusParams) == 136u,   "NV_GET_SLEEP_STATUS_PARAMS_V1 layout");
static_assert(sizeof(LatencyMarkerParams)  == 88u,    "NV_LATENCY_MARKER_PARAMS_V1 layout");
static_assert(sizeof(ReflexSyncParams)     == 48u,    "NV_SET_REFLEX_SYNC_PARAMS_V1 layout");
static_assert(sizeof(LatencyResultParams)  == 15400u, "NV_LATENCY_RESULT_PARAMS_V1 layout");

using pfn_sleep              = int (__cdecl*)(IUnknown*);
using pfn_set_sleep_mode     = int (__cdecl*)(IUnknown*, SetSleepModeParams*);
using pfn_set_latency_marker = int (__cdecl*)(IUnknown*, LatencyMarkerParams*);
using pfn_get_latency        = int (__cdecl*)(IUnknown*, LatencyResultParams*);
using pfn_get_sleep_status   = int (__cdecl*)(IUnknown*, GetSleepStatusParams*);
using pfn_set_reflex_sync    = int (__cdecl*)(IUnknown*, ReflexSyncParams*);

pfn_query              g_real_query              = nullptr;
pfn_sleep              g_real_sleep              = nullptr;
pfn_set_sleep_mode     g_real_set_sleep_mode     = nullptr;
pfn_set_latency_marker g_real_set_latency_marker = nullptr;
pfn_get_latency        g_real_get_latency        = nullptr;
pfn_get_sleep_status   g_real_get_sleep_status   = nullptr;
pfn_set_reflex_sync    g_real_set_reflex_sync    = nullptr;
bool g_checked   = false;
bool g_enabled   = false;
bool g_installed = false;
// ★ Step 1（docs/rewrite/70）：
//   MGPU_REFLEX_MODE=takeover — 不调用真实 NvAPI_D3D_Sleep（返回 NVAPI_OK）；驱动不再睡。
//   MGPU_LIM_WAIT_PHASE=reflex — 在 Sleep 调用点调用 producer 的 MgpuProducerReflexSleep()
//                                做输入网格等待（游戏线程、SimulationStart 前）。
bool g_takeover    = false;
bool g_wait_reflex = false;
// ★ 2026-12-22 延迟指标补充：主动轮询 NvAPI_D3D_GetLatency（游戏自己不调）。
//   env MGPU_REFLEX_GETLAT=0 关闭；默认随 MGPU_REFLEX_LOG 一起开（纯观测）。
bool     g_getlat_on = true;
uint64_t g_getlat_last_fid = 0ull;
uint32_t g_getlat_err_n = 0u;
uint32_t g_getlat_diag_n = 0u;

uint32_t ver_size(uint32_t v) { return v & 0xFFFFu; }

const char* marker_name(int32_t t) {
    switch (t) {
    case 0: return "SIMULATION_START";
    case 1: return "SIMULATION_END";
    case 2: return "RENDERSUBMIT_START";
    case 3: return "RENDERSUBMIT_END";
    case 4: return "PRESENT_START";
    case 5: return "PRESENT_END";
    case 6: return "INPUT_SAMPLE";
    case 7: return "TRIGGER_FLASH";
    case 8: return "PC_LATENCY_PING";
    case 9: return "OOB_RENDERSUBMIT_START";
    case 10: return "OOB_RENDERSUBMIT_END";
    case 11: return "OOB_PRESENT_START";
    case 12: return "OOB_PRESENT_END";
    default: return "UNKNOWN";
    }
}

void log_at(uint64_t t_us, const char* kind, const char* fmt, ...) {
    mgpu::trace::TraceSink& tr = mgpu::trace::prod_reflex_trace();
    if (!tr.on()) { return; }
    char detail[768];
    va_list ap;
    va_start(ap, fmt);
    std::vsnprintf(detail, sizeof(detail), fmt, ap);
    va_end(ap);
    tr.Row("%llu,%s,%lu,%s",
           static_cast<unsigned long long>(t_us), kind,
           static_cast<unsigned long>(GetCurrentThreadId()), detail);
}

// ---------------------------------------------------------------- wrappers ----
// 全部只观察：调真实函数 → 记一行 → 原样返回其结果（不启动/不替换任何行为；
// Step 1 的 takeover 模式不在本文件）。

// 解析 producer 导出的 MgpuProducerReflexSleep（xess_mfg_producer.dll 与 fakerFG 同进程）。
// 失败返回 nullptr（producer 尚未加载时下次再试）。
using pfn_reflex_grid_sleep = void (__cdecl*)();
pfn_reflex_grid_sleep producer_reflex_sleep() {
    static pfn_reflex_grid_sleep fn = nullptr;
    if (fn != nullptr) { return fn; }
    HMODULE m = GetModuleHandleW(L"xess_mfg_producer.dll");
    if (m == nullptr) { return nullptr; }
    fn = reinterpret_cast<pfn_reflex_grid_sleep>(
        reinterpret_cast<void*>(GetProcAddress(m, "MgpuProducerReflexSleep")));
    return fn;
}

void poll_get_latency(IUnknown* dev);   // 定义在下方（hook_get_latency 之后）

int __cdecl hook_sleep(IUnknown* dev) {
    const uint64_t t0 = mgpu::qpc::us_now();
    int r = 0;
    if (!g_takeover) {
        r = (g_real_sleep != nullptr) ? g_real_sleep(dev) : -1;
    }
    const uint64_t t1 = mgpu::qpc::us_now();
    if (g_wait_reflex) {
        if (pfn_reflex_grid_sleep fn = producer_reflex_sleep()) { fn(); }
    }
    const uint64_t t2 = mgpu::qpc::us_now();
    if (g_getlat_on) { poll_get_latency(dev); }
    log_at(t0, "sleep", "dev=%p dur_us=%llu grid_us=%llu status=%d",
           static_cast<void*>(dev), static_cast<unsigned long long>(t1 - t0),
           static_cast<unsigned long long>(t2 - t1), r);
    return r;
}

int __cdecl hook_set_sleep_mode(IUnknown* dev, SetSleepModeParams* p) {
    const uint32_t ver = (p != nullptr) ? p->version : 0u;
    const bool full = (p != nullptr) && ver_size(ver) >= sizeof(SetSleepModeParams);
    const unsigned low     = full ? static_cast<unsigned>(p->bLowLatencyMode) : 0u;
    const unsigned boost   = full ? static_cast<unsigned>(p->bLowLatencyBoost) : 0u;
    const uint32_t interval = full ? p->minimumIntervalUs : 0u;
    const unsigned markers = full ? static_cast<unsigned>(p->bUseMarkersToOptimize) : 0u;
    const unsigned minq    = full ? static_cast<unsigned>(p->bUseMinQueueTime) : 0u;
    const uint64_t t0 = mgpu::qpc::us_now();
    const int r = (g_real_set_sleep_mode != nullptr) ? g_real_set_sleep_mode(dev, p) : -1;
    const uint64_t t1 = mgpu::qpc::us_now();
    if (full) {
        log_at(t0, "set_sleep_mode",
               "ver=0x%X low=%u boost=%u interval_us=%u markers=%u minq=%u dur_us=%llu status=%d",
               ver, low, boost, interval, markers, minq,
               static_cast<unsigned long long>(t1 - t0), r);
    } else {
        log_at(t0, "set_sleep_mode", "ver=0x%X short=1 dur_us=%llu status=%d",
               ver, static_cast<unsigned long long>(t1 - t0), r);
    }
    return r;
}

int __cdecl hook_set_latency_marker(IUnknown* dev, LatencyMarkerParams* p) {
    const bool full = (p != nullptr) && ver_size(p->version) >= 24u;
    const int32_t mtype = full ? p->markerType : -1;
    const uint64_t fid  = full ? p->frameID : 0ull;
    const uint64_t t0 = mgpu::qpc::us_now();
    const int r = (g_real_set_latency_marker != nullptr) ? g_real_set_latency_marker(dev, p) : -1;
    log_at(t0, "marker", "type=%d name=%s frame=%llu status=%d",
           mtype, marker_name(mtype), static_cast<unsigned long long>(fid), r);
    return r;
}

int __cdecl hook_get_sleep_status(IUnknown* dev, GetSleepStatusParams* p) {
    const uint64_t t0 = mgpu::qpc::us_now();
    const int r = (g_real_get_sleep_status != nullptr) ? g_real_get_sleep_status(dev, p) : -1;
    if (r == 0 && p != nullptr && ver_size(p->version) >= sizeof(GetSleepStatusParams)) {
        log_at(t0, "get_sleep_status",
               "low=%u fs_vrr=%u cpl_vsync=%u sleep_interval_us=%u use_game_sleep=%u "
               "fullscreen_iflip=%u fg_mult=%u dfg_ctrl=%u dfg_target_us=%u",
               static_cast<unsigned>(p->bLowLatencyMode), static_cast<unsigned>(p->bFsVrr),
               static_cast<unsigned>(p->bCplVsyncOn), p->sleepIntervalUs,
               static_cast<unsigned>(p->bUseGameSleep), static_cast<unsigned>(p->bFullscreenIFlip),
               static_cast<unsigned>(p->fgMultiplier), static_cast<unsigned>(p->bDfgControl),
               p->dfgFrameTimeTargetUs);
    } else {
        log_at(t0, "get_sleep_status", "status=%d", r);
    }
    return r;
}

int __cdecl hook_set_reflex_sync(IUnknown* dev, ReflexSyncParams* p) {
    const bool full = (p != nullptr) && ver_size(p->version) >= sizeof(ReflexSyncParams);
    const uint32_t flags  = full ? p->flags : 0u;
    const uint32_t vblank = full ? p->vblankIntervalUs : 0u;
    const int32_t  tq     = full ? p->timeInQueueUs : 0;
    const uint32_t tqt    = full ? p->timeInQueueUsTarget : 0u;
    const unsigned fgm    = full ? static_cast<unsigned>(p->fgMultiplier) : 0u;
    const unsigned dfgm   = full ? static_cast<unsigned>(p->dfgMaxMultiplier) : 0u;
    const uint32_t dfgfps = full ? p->dfgTargetFps : 0u;
    const uint64_t t0 = mgpu::qpc::us_now();
    const int r = (g_real_set_reflex_sync != nullptr) ? g_real_set_reflex_sync(dev, p) : -1;
    if (full) {
        log_at(t0, "set_reflex_sync",
               "enable=%u disable=%u vblank_us=%u tq_us=%d tq_target_us=%u fg_mult=%u "
               "dfg_max=%u dfg_target_fps=%u status=%d",
               static_cast<unsigned>(flags & 1u), static_cast<unsigned>((flags >> 1) & 1u),
               vblank, tq, tqt, fgm, dfgm, dfgfps, r);
    } else {
        log_at(t0, "set_reflex_sync", "status=%d", r);
    }
    return r;
}

void log_latency_report(uint64_t t_call, const LatencyResultParams& lp) {
    // 收集 > g_getlat_last_fid 的帧（最多 8 条，按 frameID 升序）
    const LatencyResultParams::FrameReport* cand[64]{};
    int n = 0;
    for (int i = 0; i < 64; ++i) {
        const auto& f = lp.frameReport[i];
        if (f.frameID == 0ull || f.frameID <= g_getlat_last_fid) { continue; }
        if (f.simStartTime == 0ull && f.inputSampleTime == 0ull && f.presentStartTime == 0ull) { continue; }
        cand[n++] = &f;
    }
    if (n == 0) { return; }
    // 简单插入排序（按 frameID 升序），只保留最后 8 条
    for (int i = 1; i < n; ++i) {
        const auto* k = cand[i];
        int j = i - 1;
        while (j >= 0 && cand[j]->frameID > k->frameID) { cand[j + 1] = cand[j]; --j; }
        cand[j + 1] = k;
    }
    const int first = (n > 8) ? (n - 8) : 0;
    for (int i = first; i < n; ++i) {
        const auto& f = *cand[i];
        log_at(t_call, "get_latency",
               "frame=%llu input=%llu sim_s=%llu sim_e=%llu submit_s=%llu submit_e=%llu "
               "present_s=%llu present_e=%llu drv_s=%llu drv_e=%llu osq_s=%llu osq_e=%llu "
               "gpu_s=%llu gpu_e=%llu gpu_active_us=%u gpu_frame_us=%u cross_us=%u ai_us=%u camera_us=%llu",
               static_cast<unsigned long long>(f.frameID),
               static_cast<unsigned long long>(f.inputSampleTime),
               static_cast<unsigned long long>(f.simStartTime),
               static_cast<unsigned long long>(f.simEndTime),
               static_cast<unsigned long long>(f.renderSubmitStartTime),
               static_cast<unsigned long long>(f.renderSubmitEndTime),
               static_cast<unsigned long long>(f.presentStartTime),
               static_cast<unsigned long long>(f.presentEndTime),
               static_cast<unsigned long long>(f.driverStartTime),
               static_cast<unsigned long long>(f.driverEndTime),
               static_cast<unsigned long long>(f.osRenderQueueStartTime),
               static_cast<unsigned long long>(f.osRenderQueueEndTime),
               static_cast<unsigned long long>(f.gpuRenderStartTime),
               static_cast<unsigned long long>(f.gpuRenderEndTime),
               f.gpuActiveRenderTimeUs, f.gpuFrameTimeUs,
               f.crossAdapterCopyTimeUs, f.aiFrameTimeUs,
               static_cast<unsigned long long>(f.cameraConstructedTime));
        if (f.frameID > g_getlat_last_fid) { g_getlat_last_fid = f.frameID; }
    }
}

// 主动轮询（游戏自己不调 NvAPI_D3D_GetLatency）：在每帧 Sleep 点调用，把最近帧的
// driver 时间线（inputSample→sim→submit→present→driver→OS queue→GPU start/end）落盘。
void poll_get_latency(IUnknown* dev) {
    if (!g_getlat_on || dev == nullptr) { return; }
    // ★ 游戏自己不调 GetLatency ⇒ hook_query 从没被问过这个 ID，g_real_get_latency 还是空。
    //   在第一次轮询时自己向 nvapi_QueryInterface 要真实函数指针。
    if (g_real_get_latency == nullptr && g_real_query != nullptr) {
        void* fn = g_real_query(kIdGetLatency);
        if (fn != nullptr) { g_real_get_latency = reinterpret_cast<pfn_get_latency>(fn); }
    }
    if (g_real_get_latency == nullptr) {
        if (g_getlat_err_n < 3u) {
            ++g_getlat_err_n;
            log_at(mgpu::qpc::us_now(), "get_latency_err", "status=no_fn realq=%p", reinterpret_cast<void*>(g_real_query));
        }
        return;
    }
    LatencyResultParams lp{};
    lp.version = (1u << 16) | static_cast<uint32_t>(sizeof(LatencyResultParams));
    const uint64_t t0 = mgpu::qpc::us_now();
    const int r = g_real_get_latency(dev, &lp);
    if (g_getlat_diag_n < 5u) {
        ++g_getlat_diag_n;
        int nz = 0; uint64_t maxfid = 0, minfid = 0;
        for (int i = 0; i < 64; ++i) {
            const auto& f = lp.frameReport[i];
            if (f.frameID != 0ull) { ++nz; if (f.frameID > maxfid) maxfid = f.frameID; if (minfid == 0ull || f.frameID < minfid) minfid = f.frameID; }
        }
        log_at(t0, "get_latency_diag", "status=%d ver=0x%X fn=%p realq=%p nz=%d minfid=%llu maxfid=%llu last_fid=%llu",
               r, lp.version, reinterpret_cast<void*>(g_real_get_latency), reinterpret_cast<void*>(g_real_query),
               nz, static_cast<unsigned long long>(minfid), static_cast<unsigned long long>(maxfid),
               static_cast<unsigned long long>(g_getlat_last_fid));
    }
    if (r != 0) {
        if (g_getlat_err_n < 3u) {
            ++g_getlat_err_n;
            log_at(t0, "get_latency_err", "status=%d ver=0x%X", r, lp.version);
        }
        return;
    }
    if (ver_size(lp.version) >= sizeof(LatencyResultParams)) {
        log_latency_report(t0, lp);
    }
}

int __cdecl hook_get_latency(IUnknown* dev, LatencyResultParams* p) {
    const uint64_t t0 = mgpu::qpc::us_now();
    const int r = (g_real_get_latency != nullptr) ? g_real_get_latency(dev, p) : -1;
    if (r == 0 && p != nullptr && ver_size(p->version) >= sizeof(LatencyResultParams)) {
        log_latency_report(t0, *p);
    }
    return r;
}

void* __cdecl hook_query(unsigned int id) {
    void* fn = (g_real_query != nullptr) ? g_real_query(id) : nullptr;
    if (fn == nullptr) { return nullptr; }
    switch (id) {
    case kIdSleep:
        if (g_real_sleep == nullptr) { g_real_sleep = reinterpret_cast<pfn_sleep>(fn); }
        return reinterpret_cast<void*>(&hook_sleep);
    case kIdSetSleepMode:
        if (g_real_set_sleep_mode == nullptr) {
            g_real_set_sleep_mode = reinterpret_cast<pfn_set_sleep_mode>(fn);
        }
        return reinterpret_cast<void*>(&hook_set_sleep_mode);
    case kIdSetLatencyMarker:
        if (g_real_set_latency_marker == nullptr) {
            g_real_set_latency_marker = reinterpret_cast<pfn_set_latency_marker>(fn);
        }
        return reinterpret_cast<void*>(&hook_set_latency_marker);
    case kIdGetLatency:
        if (g_real_get_latency == nullptr) {
            g_real_get_latency = reinterpret_cast<pfn_get_latency>(fn);
        }
        return reinterpret_cast<void*>(&hook_get_latency);
    case kIdGetSleepStatus:
        if (g_real_get_sleep_status == nullptr) {
            g_real_get_sleep_status = reinterpret_cast<pfn_get_sleep_status>(fn);
        }
        return reinterpret_cast<void*>(&hook_get_sleep_status);
    case kIdSetReflexSync:
        if (g_real_set_reflex_sync == nullptr) {
            g_real_set_reflex_sync = reinterpret_cast<pfn_set_reflex_sync>(fn);
        }
        return reinterpret_cast<void*>(&hook_set_reflex_sync);
    default:
        return fn;
    }
}

}  // namespace

// 幂等、可重试（nvapi64.dll 可能晚于我们加载；sl_arch 的模块加载钩子会再调）。
bool install_if_possible() {
    if (g_installed) { return true; }
    if (!g_checked) {
        g_checked = true;
        (void)mgpu::shimini::buffer();      // 先把 mgpu_shim.ini 里 MGPU_* 写进 env
        const bool log_on = mgpu::shimini::cfg_flag("MGPU_REFLEX_LOG", 0) != 0;
        g_getlat_on = (mgpu::shimini::cfg_flag("MGPU_REFLEX_GETLAT", 0) != 0) && log_on;   // 2026-12-22：双重补帧链路下 NVIDIA GetLatency 拿不到数据（OSD 也 NaN），默认关，留作 opt-in 排查
        const char* mode = std::getenv("MGPU_REFLEX_MODE");
        g_takeover = (mode != nullptr && std::strcmp(mode, "takeover") == 0);
        const char* phase = std::getenv("MGPU_LIM_WAIT_PHASE");
        g_wait_reflex = (phase != nullptr && std::strcmp(phase, "reflex") == 0);
        // 观测/接管/相位三件事任一开启都需要这个 nvapi 钩子
        g_enabled = log_on || g_takeover || g_wait_reflex;
        if (g_enabled) {
            char mb[160];
            std::snprintf(mb, sizeof(mb),
                          "reflex: hooks on (log=%d mode=%s phase=%s; observe/takeover controlled)",
                          log_on ? 1 : 0, g_takeover ? "takeover" : "observe",
                          g_wait_reflex ? "reflex" : "pre");
            mgpu::fg::fg_log(mb);
            if (log_on) {
                // 提前把 sink 打开（文件+表头立刻可见）；否则 on() 一路短路
                (void)mgpu::trace::prod_reflex_trace().on();
                log_at(mgpu::qpc::us_now(), "init_diag", "log_on=%d getlat_on=%d getlat_cfg=%d",
                       log_on ? 1 : 0, g_getlat_on ? 1 : 0,
                       mgpu::shimini::cfg_flag("MGPU_REFLEX_GETLAT", -1));
            }
        }
    }
    if (!g_enabled) { return false; }
    HMODULE nv = GetModuleHandleW(L"nvapi64.dll");
    if (nv == nullptr) { nv = GetModuleHandleW(L"nvapi.dll"); }
    if (nv == nullptr) { return false; }    // 还没加载：等模块钩子/下次调用重试
    LPVOID addr = reinterpret_cast<LPVOID>(GetProcAddress(nv, "nvapi_QueryInterface"));
    if (addr == nullptr) { return false; }
    const MH_STATUS mi = MH_Initialize();
    if (mi != MH_OK && mi != MH_ERROR_ALREADY_INITIALIZED) {
        mgpu::fg::fg_log("reflex: MinHook init failed");
        return false;
    }
    if (MH_CreateHook(addr, reinterpret_cast<LPVOID>(&hook_query),
                      reinterpret_cast<LPVOID*>(&g_real_query)) != MH_OK ||
        MH_EnableHook(addr) != MH_OK) {
        mgpu::fg::fg_log("reflex: could not hook nvapi_QueryInterface");
        return false;
    }
    g_installed = true;
    char b[160];
    std::snprintf(b, sizeof(b), "reflex: nvapi_QueryInterface hooked @ %p (nvapi=%p)",
                  reinterpret_cast<void*>(addr), static_cast<void*>(nv));
    mgpu::fg::fg_log(b);
    return true;
}

}  // namespace reflex_hook
}  // namespace mgpu::fg

extern "C" bool MgpuReflexHookInstall(void) {
    return mgpu::fg::reflex_hook::install_if_possible();
}
#endif  // _WIN32
