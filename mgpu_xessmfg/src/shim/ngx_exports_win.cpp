// ============================================================================
//  mgpu_xessmfg / src / shim / ngx_exports_win.cpp   （Windows，自有实现）
//
//  **补齐 SL/DLSS-G 需要的 NGX 入口**（P8 首跑发现：只实现 D3D12 Init/Create/
//  Evaluate 不够，Streamline 的 sl.dlss_g 插件还会查这些名字）：
//    · DLSSG_NVSDK_NGX_D3D12_CreateFeature / EvaluateFeature / ReleaseFeature（别名）
//    · NVSDK_NGX_D3D12_PopulateParameters_Impl / PopulateDeviceParameters_Impl
//      —— 必须把 `DLSSG.MultiFrameCountMax = 1`（2x）写进参数，游戏据此显示 FG 倍率
//    · NVSDK_NGX_GetAPIVersion / GetApplicationId / GetDriverVersionEx /
//      GetGPUArchitecture / GetSnippetVersion / Set*Callback
//
//  另外提供 `mgpu_shim_install_hooks_once()`：安装 **Streamline 架构伪装**
//  （sl_arch）——非 RTX 显卡上 CP2077 靠这个才显示 DLSS Frame Generation。
// ============================================================================
#ifdef _WIN32
#ifndef NOMINMAX
#define NOMINMAX
#endif
#include <windows.h>
#include <cstdio>
#include <cstdlib>
#include <cstring>

#include <nvsdk_ngx_defs.h>
#include <nvsdk_ngx_defs_dlssg.h>
#include <nvsdk_ngx_params.h>

#include "mgpu/runtime/fg_api.h"
#include "mgpu/shim/ngx_parameter.h"
#include "mgpu/shim/shim_ini_win.h"   // cfg dump (env > mgpu_shim.ini > default)

extern "C" bool MgpuSlArchInstall(void);            // src/producer/sl_arch_win.cpp
extern "C" void mgpu_ngx_host_install(void);        // src/runtime/ngx_host_bridge_win.cpp

namespace {

constexpr unsigned int kSpoofArch        = 0xFFFFFFFFu;   // 与 sl_arch 的 maxArch 一致
constexpr unsigned int kSpoofDriverMajor = 610;
constexpr unsigned int kSpoofDriverMinor = 0;

// `MGPU_FG_MULTIFRAME`（默认 1 = 2x）控制 DLSSG.MultiFrameCountMax；
// 设为 0 可试“游戏认为 FG 开、但输出/输入 1:1”的节奏（是否被接受由游戏决定）。
unsigned int multiframe_max() {
    static int v = -1000;
    if (v == -1000) {
        const char* e = std::getenv("MGPU_FG_MULTIFRAME");
        v = (e != nullptr && e[0] != '\0') ? std::atoi(e) : 1;
        if (v < 0) { v = 0; }
    }
    return static_cast<unsigned int>(v);
}

void fill_caps(NVSDK_NGX_Parameter* p) {
    if (p == nullptr) { return; }
    auto* np = static_cast<mgpu::fg::NgxParameter*>(p);
    np->Set(NVSDK_NGX_Parameter_FrameGeneration_Available, 1u);
    np->Set(NVSDK_NGX_Parameter_FrameInterpolation_Available, 1u);
    np->Set(NVSDK_NGX_DLSSG_Parameter_MultiFrameCountMax, multiframe_max());
    np->Set("DLSSG.Available", 1u);
}

}  // namespace

extern "C" {

// ---- provider 的 D3D12 入口（同 DLL；只做类型声明）------------------------
__declspec(dllexport) NVSDK_NGX_Result NVSDK_CONV
NVSDK_NGX_D3D12_CreateFeature(ID3D12GraphicsCommandList*, NVSDK_NGX_Feature,
                              NVSDK_NGX_Parameter*, NVSDK_NGX_Handle**);
__declspec(dllexport) NVSDK_NGX_Result NVSDK_CONV
NVSDK_NGX_D3D12_EvaluateFeature(ID3D12GraphicsCommandList*, const NVSDK_NGX_Handle*,
                                const NVSDK_NGX_Parameter*, PFN_NVSDK_NGX_ProgressCallback);
__declspec(dllexport) NVSDK_NGX_Result NVSDK_CONV
NVSDK_NGX_D3D12_ReleaseFeature(NVSDK_NGX_Handle*);

// ---- DLSS-G 别名（Streamline 的 sl.dlss_g 插件按这些名字找）---------------
__declspec(dllexport) NVSDK_NGX_Result NVSDK_CONV
DLSSG_NVSDK_NGX_D3D12_CreateFeature(ID3D12GraphicsCommandList* cmd, NVSDK_NGX_Feature feature,
                                    NVSDK_NGX_Parameter* params, NVSDK_NGX_Handle** out) {
    mgpu::fg::fg_log("ngx: DLSSG_CreateFeature alias hit");
    return NVSDK_NGX_D3D12_CreateFeature(cmd, feature, params, out);
}

__declspec(dllexport) NVSDK_NGX_Result NVSDK_CONV
DLSSG_NVSDK_NGX_D3D12_EvaluateFeature(ID3D12GraphicsCommandList* cmd,
                                      const NVSDK_NGX_Handle* handle,
                                      const NVSDK_NGX_Parameter* params,
                                      PFN_NVSDK_NGX_ProgressCallback cb) {
    return NVSDK_NGX_D3D12_EvaluateFeature(cmd, handle, params, cb);
}

__declspec(dllexport) NVSDK_NGX_Result NVSDK_CONV
DLSSG_NVSDK_NGX_D3D12_ReleaseFeature(NVSDK_NGX_Handle* handle) {
    return NVSDK_NGX_D3D12_ReleaseFeature(handle);
}

// ---- 参数填充（MultiFrameCountMax=1 是 2x 的来源）-------------------------
__declspec(dllexport) NVSDK_NGX_Result NVSDK_CONV
NVSDK_NGX_D3D12_PopulateParameters_Impl(NVSDK_NGX_Parameter* params) {
    fill_caps(params);
    mgpu::fg::fg_log("ngx: PopulateParameters (MultiFrameCountMax=1)");
    return NVSDK_NGX_Result_Success;
}

__declspec(dllexport) NVSDK_NGX_Result NVSDK_CONV
NVSDK_NGX_D3D12_PopulateDeviceParameters_Impl(NVSDK_NGX_Parameter* params) {
    fill_caps(params);
    return NVSDK_NGX_Result_Success;
}

// ---- 通用查询 ------------------------------------------------------------
__declspec(dllexport) NVSDK_NGX_Result NVSDK_CONV
NVSDK_NGX_GetAPIVersion(NVSDK_NGX_Version* out) {
    if (out != nullptr) { *out = NVSDK_NGX_Version_API; }
    return NVSDK_NGX_Result_Success;
}

__declspec(dllexport) NVSDK_NGX_Result NVSDK_CONV
NVSDK_NGX_GetApplicationId(unsigned long long* out) {
    if (out != nullptr) { *out = 0ull; }
    return NVSDK_NGX_Result_Success;
}

__declspec(dllexport) NVSDK_NGX_Result NVSDK_CONV
NVSDK_NGX_GetSnippetVersion(NVSDK_NGX_Version* out) {
    if (out != nullptr) { *out = NVSDK_NGX_Version_API; }
    return NVSDK_NGX_Result_Success;
}

// 驱动版本：`out` 前 8 字节写 major/minor（真实布局按真机日志再校准）。
__declspec(dllexport) NVSDK_NGX_Result NVSDK_CONV
NVSDK_NGX_GetDriverVersionEx(void* out, unsigned long long /*size*/) {
    if (out != nullptr) {
        auto* v = static_cast<unsigned int*>(out);
        v[0] = kSpoofDriverMajor;
        v[1] = kSpoofDriverMinor;
    }
    return NVSDK_NGX_Result_Success;
}

__declspec(dllexport) NVSDK_NGX_Result NVSDK_CONV
NVSDK_NGX_GetGPUArchitecture(unsigned int* out) {
    if (out != nullptr) { *out = kSpoofArch; }
    return NVSDK_NGX_Result_Success;
}

__declspec(dllexport) NVSDK_NGX_Result NVSDK_CONV
NVSDK_NGX_SetOverrideStatusCallback(void* /*cb*/) {
    return NVSDK_NGX_Result_Success;
}

__declspec(dllexport) NVSDK_NGX_Result NVSDK_CONV
NVSDK_NGX_SetTelemetryEvaluateCallback(void* /*cb*/) {
    return NVSDK_NGX_Result_Success;
}

// ---- 一次性安装注入层（架构伪装，非 RTX 显示 FG 菜单靠它）-----------------
__declspec(dllexport) void NVSDK_CONV mgpu_shim_install_hooks_once(void) {
    static volatile LONG done = 0;
    if (InterlockedCompareExchange(&done, 1, 0) != 0) { return; }
    const bool arch = MgpuSlArchInstall();
    char b[128];
    std::snprintf(b, sizeof(b), "shim: sl_arch=%d (arch spoof for DLSS-G menu)",
                  arch ? 1 : 0);
    mgpu::fg::fg_log(b);
    {
        char c[256];
        std::snprintf(c, sizeof(c),
            "shim: cfg tag=%d strip=%d fake=%d snap=%d cp_uav=%d need_h=%d skip_eval=%d"
            " (env>mgpu_shim.ini>default)",
            mgpu::shimini::cfg_flag("MGPU_SL_TAG_LANE", 1),
            mgpu::shimini::cfg_flag("MGPU_STRIP_DLSSG", 1),
            mgpu::shimini::cfg_flag("MGPU_FAKE_SL_PLAYER", 1),
            mgpu::shimini::cfg_flag("MGPU_SL_HUDLESS_SNAPSHOT", 1),
            mgpu::shimini::cfg_flag("MGPU_SL_CP_HUDLESS_UAV", 1),
            mgpu::shimini::cfg_flag("MGPU_SL_REQUIRE_HUDLESS", 0),
            mgpu::shimini::cfg_flag("MGPU_SL_IGNORE_EVAL_TAGS", 0));
        mgpu::fg::fg_log(c);
    }
    // CP2077 从驱动 nvngx.dll 取入口 -> 必须装 GetProcAddress 路由 + FG host。
    mgpu_ngx_host_install();
}

}  // extern "C"
#endif  // _WIN32
