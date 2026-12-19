// ============================================================================
//  mgpu_xessmfg / src / producer / ngx_front_win.cpp   （Windows 专用，自有实现）
//
//  **NGX 前置层**（读透 dynamic_frame/faker_fg 的 proxy_kernel.cpp / proxy_nvngx.cpp
//  / provider.cpp 后重写；改进：清晰 host 接口、无全局四散、无 JSON 依赖、批量 enable、
//  真核转发、只路由 FrameGeneration、在真实参数块上只改 FG 字段）。
//
//  实测结论（CP2077）：游戏经 Streamline 的 sl.dlss_g 用 GetProcAddress 从驱动
//  `_nvngx.dll`/`nvngx.dll` 取 NGX 入口；exe 旁的 nvngx_dlssg.dll 不被加载。故本层：
//    · MinHook 拦 kernel32+kernelbase 的 GetProcAddress；
//    · 对 NGX 核心模块，只把 5 个入口换成我们的 thunk，其余转发真核；
//    · 只有 feature==FrameGeneration 走 host；DLSS-SR/D/RR 一律真核（否则黑屏）；
//    · GetCapabilityParameters 取真核的真实参数块，只把 FG 字段改“可用”。
// ============================================================================
#ifdef _WIN32
#ifndef NOMINMAX
#define NOMINMAX
#endif
#include <windows.h>
#include <dxgi.h>
#include <d3d12.h>
#include <cstdint>
#include <cstring>
#include <cstdlib>
#include <cwchar>

#include <nvsdk_ngx_defs.h>
#include <nvsdk_ngx_defs_dlssg.h>
#include <nvsdk_ngx_params.h>
#include <MinHook.h>
#include "mgpu/producer/ngx_front.h"

namespace mgpu::fg {

// host 回调（ngx_host_bridge_win.cpp）
extern "C" void mgpu_ngx_trace(const char* line);
extern "C" void mgpu_ngx_on_init(void* device);
extern "C" void mgpu_ngx_on_upscaler_eval(void* cmd, const void* params);

namespace ngx_front {

namespace {

void trace(const char* line) { mgpu_ngx_trace(line); }

// 与旧内核一致：**默认不广告 DLSS-G**（游戏保持 FG 关闭，画面正常；
// MV/depth 从 DLSS-SR 的 Evaluate 采）。需要做 FG 实验时才设 MGPU_ADVERTISE_FG=1。
int  g_advertise = -1;   // -1 = 尚未读 env；0/1 = 当前是否还承诺"支持 FG"

bool advertise_fg() {
    if (g_advertise < 0) {
        const char* e = std::getenv("MGPU_ADVERTISE_FG");
        g_advertise = (e != nullptr && e[0] != '\0' && e[0] != '0') ? 1 : 0;
    }
    return g_advertise == 1;
}

// 单向撤回（lock_frame 的 provider_block_fg 同形）：本侧的 FG 由**消费端 XeFG** 做，
//   游戏进程里什么都不生成 ⇒ 不能承接标题的原生 DLSS-G。撤回之后
//   GetFeatureRequirements(FG) 会如实返回真核的结果（非 RTX 上=不支持），
//   标题于是把自己的 FG 关回 1X 呈现。
void withdraw_fg() {
    if (g_advertise == 0) { return; }
    g_advertise = 0;
    trace("ngx_front: frame generation withdrawn (this side cannot generate; title keeps 1X,"
          " XeFG does the interpolation)");
}


// 我们自己创建的 FG handle（只有它能走 host；其余 Evaluate 是 DLSS-SR/D，采完转发真核）。
constexpr int kMaxFgHandles = 64;
NVSDK_NGX_Handle* g_fg_handles[kMaxFgHandles]{};
int g_fg_n = 0;
bool handle_ours(const NVSDK_NGX_Handle* h) {
    for (int i = 0; i < g_fg_n; ++i) { if (g_fg_handles[i] == h) { return true; } }
    return false;
}
void handle_remember(NVSDK_NGX_Handle* h) {
    if (h != nullptr && g_fg_n < kMaxFgHandles) { g_fg_handles[g_fg_n++] = h; }
}
void handle_forget(const NVSDK_NGX_Handle* h) {
    for (int i = 0; i < g_fg_n; ++i) {
        if (g_fg_handles[i] == h) { g_fg_handles[i] = g_fg_handles[--g_fg_n]; g_fg_handles[g_fg_n] = nullptr; return; }
    }
}

using pfn_getproc = FARPROC(WINAPI*)(HMODULE, LPCSTR);
using pfn_create  = NVSDK_NGX_Result(NVSDK_CONV*)(ID3D12GraphicsCommandList*, NVSDK_NGX_Feature,
                                                  NVSDK_NGX_Parameter*, NVSDK_NGX_Handle**);
using pfn_eval    = NVSDK_NGX_Result(NVSDK_CONV*)(ID3D12GraphicsCommandList*,
                                                  const NVSDK_NGX_Handle*,
                                                  const NVSDK_NGX_Parameter*, void*);
using pfn_rel     = NVSDK_NGX_Result(NVSDK_CONV*)(NVSDK_NGX_Handle*);
using pfn_req     = NVSDK_NGX_Result(NVSDK_CONV*)(IDXGIAdapter*,
                                                  const NVSDK_NGX_FeatureDiscoveryInfo*,
                                                  NVSDK_NGX_FeatureRequirement*);
using pfn_caps    = NVSDK_NGX_Result(NVSDK_CONV*)(NVSDK_NGX_Parameter**);
using pfn_init    = NVSDK_NGX_Result(NVSDK_CONV*)(unsigned long long, const wchar_t*,
                                                  ID3D12Device*, const NVSDK_NGX_FeatureCommonInfo*,
                                                  NVSDK_NGX_Version);

struct Core {
    HMODULE    mod = nullptr;
    pfn_create create = nullptr;
    pfn_eval   eval = nullptr;
    pfn_rel    rel = nullptr;
    pfn_req    req = nullptr;
    pfn_caps   caps = nullptr;
    pfn_init   init = nullptr;
};

constexpr int kMaxCores = 4;
Core g_cores[kMaxCores]{};
int  g_core_n = 0;

pfn_getproc g_real_gp = nullptr;      // kernel32 trampoline
pfn_getproc g_real_gp_kb = nullptr;   // kernelbase trampoline
bool        g_installed = false;
INgxFrontHost* g_host = nullptr;      // set by producer

bool is_fg(NVSDK_NGX_Feature f) {
    return static_cast<int>(f) == static_cast<int>(NVSDK_NGX_Feature_FrameGeneration);
}

FARPROC real_gp(HMODULE m, const char* name) {
    if (name == nullptr) { return nullptr; }
    return (g_real_gp != nullptr) ? g_real_gp(m, name) : nullptr;
}

bool is_ngx_core(HMODULE m) {
    if (m == nullptr) { return false; }
    wchar_t path[MAX_PATH]{};
    if (GetModuleFileNameW(m, path, MAX_PATH) == 0) { return false; }
    const wchar_t* base = wcsrchr(path, L'\\');
    base = (base != nullptr) ? base + 1 : path;
    return _wcsicmp(base, L"nvngx.dll") == 0 || _wcsicmp(base, L"_nvngx.dll") == 0;
}

Core* core_entry(HMODULE m) {
    if (m == nullptr || g_real_gp == nullptr) { return nullptr; }
    for (int i = 0; i < g_core_n; ++i) { if (g_cores[i].mod == m) { return &g_cores[i]; } }
    if (g_core_n >= kMaxCores) { return nullptr; }
    Core& c = g_cores[g_core_n++];
    c.mod    = m;
    c.create = reinterpret_cast<pfn_create>(real_gp(m, "NVSDK_NGX_D3D12_CreateFeature"));
    c.eval   = reinterpret_cast<pfn_eval>(real_gp(m, "NVSDK_NGX_D3D12_EvaluateFeature"));
    c.rel    = reinterpret_cast<pfn_rel>(real_gp(m, "NVSDK_NGX_D3D12_ReleaseFeature"));
    c.req    = reinterpret_cast<pfn_req>(real_gp(m, "NVSDK_NGX_D3D12_GetFeatureRequirements"));
    c.caps   = reinterpret_cast<pfn_caps>(real_gp(m, "NVSDK_NGX_D3D12_GetCapabilityParameters"));
    c.init   = reinterpret_cast<pfn_init>(real_gp(m, "NVSDK_NGX_D3D12_Init"));
    return &c;
}

// ---- 我们的入口（只回答 FG；其余交真核）--------------------------------------
template <int N>
NVSDK_NGX_Result NVSDK_CONV thunk_create(ID3D12GraphicsCommandList* list, NVSDK_NGX_Feature feat,
                                         NVSDK_NGX_Parameter* params, NVSDK_NGX_Handle** out) {
    Core& c = g_cores[N];
    if (is_fg(feat) && g_host != nullptr && out != nullptr) {
        if (g_host->fg_create(list, params, out)) {
            handle_remember(*out);
            return NVSDK_NGX_Result_Success;
        }
    }
    return (c.create != nullptr) ? c.create(list, feat, params, out)
                                 : NVSDK_NGX_Result_FAIL_FeatureNotSupported;
}

template <int N>
NVSDK_NGX_Result NVSDK_CONV thunk_eval(ID3D12GraphicsCommandList* list,
                                       const NVSDK_NGX_Handle* handle,
                                       const NVSDK_NGX_Parameter* params, void* cb) {
    Core& c = g_cores[N];
    if (g_host != nullptr && handle_ours(handle)) {
        if (g_host->fg_eval(list, handle, params) != 0u) { return NVSDK_NGX_Result_Success; }
    } else {
        // 旧内核的出货形态：FG 关闭，MV/depth 从 DLSS-SR 的 Evaluate 采。
        mgpu_ngx_on_upscaler_eval(list, params);
    }
    return (c.eval != nullptr) ? c.eval(list, handle, params, cb)
                               : NVSDK_NGX_Result_FAIL_FeatureNotFound;
}

template <int N>
NVSDK_NGX_Result NVSDK_CONV thunk_release(NVSDK_NGX_Handle* handle) {
    Core& c = g_cores[N];
    if (g_host != nullptr && handle_ours(handle)) {
        handle_forget(handle);
        if (g_host->fg_release(handle) != 0u) { return NVSDK_NGX_Result_Success; }
    }
    return (c.rel != nullptr) ? c.rel(handle) : NVSDK_NGX_Result_Success;
}

template <int N>
NVSDK_NGX_Result NVSDK_CONV thunk_requirements(IDXGIAdapter* adapter,
                                               const NVSDK_NGX_FeatureDiscoveryInfo* info,
                                               NVSDK_NGX_FeatureRequirement* out) {
    Core& c = g_cores[N];
    const NVSDK_NGX_Result r = (c.req != nullptr) ? c.req(adapter, info, out) : NVSDK_NGX_Result_Fail;
    if (out == nullptr || info == nullptr || g_host == nullptr || !is_fg(info->FeatureID)) { return r; }
    if (!advertise_fg()) { return r; }
    static bool told = false;
    if (!told) { told = true; trace("ngx_front: GetFeatureRequirements(FG) -> supported"); }
    out->FeatureSupported  = static_cast<NVSDK_NGX_Feature_Support_Result>(0);  // 0 = 支持
    out->MinHWArchitecture = 0u;                                                // 不设最低架构
    return NVSDK_NGX_Result_Success;
}

template <int N>
NVSDK_NGX_Result NVSDK_CONV thunk_caps(NVSDK_NGX_Parameter** out) {
    Core& c = g_cores[N];
    const NVSDK_NGX_Result r = (c.caps != nullptr) ? c.caps(out) : NVSDK_NGX_Result_Fail;
    if (out == nullptr || *out == nullptr || g_host == nullptr) { return r; }
    // 真实参数块保留（游戏还用它做 SR 等），只改帧生成答案。
    if (!advertise_fg()) { return r; }   // 默认不广告 FG（对齐旧内核出货形态）
    static bool told = false;
    if (!told) { told = true; trace("ngx_front: GetCapabilityParameters -> FG fields patched"); }
    NVSDK_NGX_Parameter* p = *out;
    p->Set(NVSDK_NGX_Parameter_FrameGeneration_Available, 1u);
    p->Set(NVSDK_NGX_Parameter_FrameGeneration_NeedsUpdatedDriver, 0u);
    p->Set("FrameGeneration.FeatureInitResult", 1u);
    p->Set(NVSDK_NGX_Parameter_FrameInterpolation_Available, 1u);
    p->Set(NVSDK_NGX_Parameter_FrameInterpolation_NeedsUpdatedDriver, 0u);
    p->Set(NVSDK_NGX_Parameter_FrameInterpolation_FeatureInitResult, 1u);
    return r;
}

template <int N>
NVSDK_NGX_Result NVSDK_CONV thunk_init(unsigned long long app_id, const wchar_t* path,
                                       ID3D12Device* device,
                                       const NVSDK_NGX_FeatureCommonInfo* info,
                                       NVSDK_NGX_Version version) {
    Core& c = g_cores[N];
    // 先让我们知道设备并加载 producer（FG 关闭时这是唯一初始化点）。
    mgpu_ngx_on_init(device);
    const NVSDK_NGX_Result r = (c.init != nullptr) ? c.init(app_id, path, device, info, version)
                                                   : NVSDK_NGX_Result_Success;
    return r;
}

FARPROC thunk_for(int idx, const char* name) {
    struct Map { const char* name; FARPROC f[kMaxCores]; };
    static const Map map[] = {
        { "NVSDK_NGX_D3D12_CreateFeature",
          { (FARPROC)&thunk_create<0>, (FARPROC)&thunk_create<1>, (FARPROC)&thunk_create<2>, (FARPROC)&thunk_create<3> } },
        { "NVSDK_NGX_D3D12_EvaluateFeature",
          { (FARPROC)&thunk_eval<0>, (FARPROC)&thunk_eval<1>, (FARPROC)&thunk_eval<2>, (FARPROC)&thunk_eval<3> } },
        { "NVSDK_NGX_D3D12_ReleaseFeature",
          { (FARPROC)&thunk_release<0>, (FARPROC)&thunk_release<1>, (FARPROC)&thunk_release<2>, (FARPROC)&thunk_release<3> } },
        { "NVSDK_NGX_D3D12_GetFeatureRequirements",
          { (FARPROC)&thunk_requirements<0>, (FARPROC)&thunk_requirements<1>, (FARPROC)&thunk_requirements<2>, (FARPROC)&thunk_requirements<3> } },
        { "NVSDK_NGX_D3D12_Init",
          { (FARPROC)&thunk_init<0>, (FARPROC)&thunk_init<1>, (FARPROC)&thunk_init<2>, (FARPROC)&thunk_init<3> } },
        { "NVSDK_NGX_D3D12_GetCapabilityParameters",
          { (FARPROC)&thunk_caps<0>, (FARPROC)&thunk_caps<1>, (FARPROC)&thunk_caps<2>, (FARPROC)&thunk_caps<3> } },
    };
    if (name == nullptr) { return nullptr; }
    for (const Map& e : map) {
        if (strcmp(name, e.name) == 0) { return e.f[idx]; }
    }
    return nullptr;
}

FARPROC WINAPI getproc_impl(HMODULE m, LPCSTR name, pfn_getproc real) {
    // 序号导出：name 是小整数地址，不能当字符串比较。
    if (m == nullptr || name == nullptr || reinterpret_cast<uintptr_t>(name) < 0xF000u) {
        return (real != nullptr) ? real(m, name) : nullptr;
    }
    if (is_ngx_core(m)) {
        if (Core* c = core_entry(m)) {
            if (FARPROC f = thunk_for(static_cast<int>(c - g_cores), name)) {
                static int n = 0;
                if (n < 10) { ++n; char b[128]; wsprintfA(b, "ngx_front: GetProcAddress(%s) routed", name); trace(b); }
                return f;
            }
        }
    }
    return (real != nullptr) ? real(m, name) : nullptr;
}

FARPROC WINAPI hook_getproc_k32(HMODULE m, LPCSTR name) { return getproc_impl(m, name, g_real_gp); }
FARPROC WINAPI hook_getproc_kb(HMODULE m, LPCSTR name) { return getproc_impl(m, name, g_real_gp_kb); }

}  // namespace

void set_host(INgxFrontHost* host) { g_host = host; }

bool install() {
    if (g_installed) { return true; }
    MH_STATUS mi = MH_Initialize();
    if (mi != MH_OK && mi != MH_ERROR_ALREADY_INITIALIZED) { return false; }
    int n = 0;
    HMODULE k32 = GetModuleHandleW(L"kernel32.dll");
    if (k32 != nullptr) {
        LPVOID a = reinterpret_cast<LPVOID>(GetProcAddress(k32, "GetProcAddress"));
        if (a != nullptr && MH_CreateHook(a, reinterpret_cast<LPVOID>(&hook_getproc_k32),
                                          reinterpret_cast<LPVOID*>(&g_real_gp)) == MH_OK) { ++n; }
    }
    HMODULE kb = GetModuleHandleW(L"kernelbase.dll");
    if (kb != nullptr) {
        LPVOID a = reinterpret_cast<LPVOID>(GetProcAddress(kb, "GetProcAddress"));
        if (a != nullptr && MH_CreateHook(a, reinterpret_cast<LPVOID>(&hook_getproc_kb),
                                          reinterpret_cast<LPVOID*>(&g_real_gp_kb)) == MH_OK) { ++n; }
    }
    if (n == 0 || MH_EnableHook(MH_ALL_HOOKS) != MH_OK) { return false; }
    g_installed = true;
    return true;
}

void* real_get_proc(HMODULE m, const char* name) {
    return reinterpret_cast<void*>((g_real_gp != nullptr) ? g_real_gp(m, name) : nullptr);
}

bool installed() { return g_installed; }

}  // namespace ngx_front
}  // namespace mgpu::fg
#endif  // _WIN32
