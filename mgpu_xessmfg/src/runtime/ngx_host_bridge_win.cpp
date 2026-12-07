// ============================================================================
//  mgpu_xessmfg / src / runtime / ngx_host_bridge_win.cpp   （Windows，自有实现）
//
//  **把 ngx_front 的 FG 调用接到本 DLL 的 provider**（P8 首跑发现）：
//  CP2077 经 Streamline 用 GetProcAddress 从驱动 `nvngx.dll` 取 NGX 入口，
//  游戏目录里的 `nvngx_dlssg.dll` 并不会被加载 —— 所以必须有 ngx_front 这一层。
//
//  ngx_front 只把 5 个 NGX 入口（Create/Evaluate/Release/Requirements/Caps）
//  换成本进程的 thunk，且只有 `Feature == FrameGeneration` 走 host；
//  本文件提供 host：FG 的 Create/Evaluate/Release 直接调本 DLL 的 provider。
//  参数块用 `NVSDK_NGX_Parameter` 的**虚接口**读（真核参数块不能当我们的类用）。
// ============================================================================
#ifdef _WIN32
#ifndef NOMINMAX
#define NOMINMAX
#endif
#include <windows.h>
#include <cstdio>

#include <nvsdk_ngx_defs.h>
#include <nvsdk_ngx_params.h>

#include "mgpu/producer/ngx_front.h"     // INgxFrontHost / ngx_front::install
#include "mgpu/runtime/fg_api.h"         // fg_log
#include "mgpu/runtime/producer_loader.h"

// provider（dlssg_provider_win.cpp）的 D3D12 入口，同 DLL。
extern "C" __declspec(dllexport) NVSDK_NGX_Result NVSDK_CONV
NVSDK_NGX_D3D12_CreateFeature(ID3D12GraphicsCommandList*, NVSDK_NGX_Feature,
                              NVSDK_NGX_Parameter*, NVSDK_NGX_Handle**);
extern "C" __declspec(dllexport) NVSDK_NGX_Result NVSDK_CONV
NVSDK_NGX_D3D12_EvaluateFeature(ID3D12GraphicsCommandList*, const NVSDK_NGX_Handle*,
                                const NVSDK_NGX_Parameter*, PFN_NVSDK_NGX_ProgressCallback);
extern "C" __declspec(dllexport) NVSDK_NGX_Result NVSDK_CONV
NVSDK_NGX_D3D12_ReleaseFeature(NVSDK_NGX_Handle*);

namespace {

class ProviderHost final : public mgpu::fg::INgxFrontHost {
public:
    bool fg_create(ID3D12GraphicsCommandList* list, NVSDK_NGX_Parameter* params,
                   NVSDK_NGX_Handle** out) override {
        const NVSDK_NGX_Result r = NVSDK_NGX_D3D12_CreateFeature(
            list, NVSDK_NGX_Feature_FrameGeneration, params, out);
        log_once("host: fg_create -> provider");
        return r == NVSDK_NGX_Result_Success;
    }

    unsigned fg_eval(ID3D12GraphicsCommandList* list, const NVSDK_NGX_Handle* handle,
                     const NVSDK_NGX_Parameter* params) override {
        const NVSDK_NGX_Result r =
            NVSDK_NGX_D3D12_EvaluateFeature(list, handle, params, nullptr);
        log_once("host: fg_eval -> provider (record published)");
        return (r == NVSDK_NGX_Result_Success) ? 1u : 0u;
    }

    unsigned fg_release(NVSDK_NGX_Handle* handle) override {
        const NVSDK_NGX_Result r = NVSDK_NGX_D3D12_ReleaseFeature(handle);
        return (r == NVSDK_NGX_Result_Success) ? 1u : 0u;
    }

private:
    static void log_once(const char* line) {
        static bool told = false;
        if (told) { return; }
        told = true;
        mgpu::fg::fg_log(line);
    }
};

ProviderHost g_host;

}  // namespace

extern "C" void mgpu_ngx_trace(const char* line) { mgpu::fg::fg_log(line); }

// provider（同 DLL）的 upscaler lane 入口。
extern "C" void mgpu_fg_set_device(void* device);
extern "C" void mgpu_fg_publish_upscaler_eval(void* cmd, const void* params);

// 游戏的 NVSDK_NGX_D3D12_Init（FG 关闭时它是唯一到达我们的初始化点）。
extern "C" void mgpu_ngx_on_init(void* device) {
    static bool told = false;
    if (!told) { told = true; mgpu::fg::fg_log("host: NGX Init observed"); }
    mgpu_fg_set_device(device);
    mgpu::fg::producer_loader().ensure_loaded();
}

// DLSS-SR（upscaler lane）的 Evaluate：旧内核的出货形态就是从这里采 MV/depth。
extern "C" void mgpu_ngx_on_upscaler_eval(void* cmd, const void* params) {
    mgpu_fg_publish_upscaler_eval(cmd, params);
}

extern "C" void mgpu_ngx_host_install(void) {
    static bool done = false;
    if (done) { return; }
    done = true;
    mgpu::fg::ngx_front::set_host(&g_host);
    const bool ok = mgpu::fg::ngx_front::install();
    char b[128];
    std::snprintf(b, sizeof(b), "shim: ngx_front=%d (FG via GetProcAddress routing)",
                  ok ? 1 : 0);
    mgpu::fg::fg_log(b);
}
#endif  // _WIN32
