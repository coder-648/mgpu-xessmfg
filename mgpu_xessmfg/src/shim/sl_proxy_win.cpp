// ============================================================================
//  mgpu_xessmfg / src / shim / sl_proxy_win.cpp   （Windows 专用，自有实现）
//
//  Streamline interposer 代理（= sl.interposer.dll）：转发全部 SL_API 到真实
//  sl.interposer_real.dll；在 slSetConstants 里把相机常量投递给 sink。
//  用 SL_INTERPOSER 使 SL_API = extern "C" __declspec(dllexport)，从而可“定义”这些导出。
// ============================================================================
#ifdef _WIN32
#ifndef NOMINMAX
#define NOMINMAX
#endif
#endif
#define SL_INTERPOSER 1
#include <sl.h>
#include <sl_dlss_g.h>
#ifdef _WIN32
#include <windows.h>
#include <cstring>
#include "mgpu/shim/sl_constants_sink.h"
#include "mgpu/proto/camera.h"
#include "mgpu/proto/camera_build.h"

// producer_loader_win.cpp（同 DLL，P2-7 门控）。
extern "C" void mgpu_producer_set_game_fg(int enabled);

namespace {
HMODULE g_real = nullptr;
HMODULE real() { if (!g_real) g_real = LoadLibraryW(L"sl.interposer_real.dll"); return g_real; }
template <class F> F fn(const char* n) { HMODULE m = real(); return m ? reinterpret_cast<F>(GetProcAddress(m, n)) : nullptr; }
sl::Result fail() { return sl::Result::eErrorFeatureFailedToLoad; }

// P2-7：DLSS-G 门控。`slDLSSGSetOptions` 在 sl_dlss_g.h 里是 inline helper，
// 只能通过 `slGetFeatureFunction(kFeatureDLSS_G, "slDLSSGSetOptions")` 拿到真函数；
// 我们在这里包一层 thunk，把 mode 广播给 producer（DfSync.fg_enabled/fg_epoch）。
PFun_slDLSSGSetOptions* g_real_dlssg_set = nullptr;

sl::Result slDLSSGSetOptions_thunk(const sl::ViewportHandle& vp, const sl::DLSSGOptions& opt) {
    mgpu_producer_set_game_fg(opt.mode == sl::DLSSGMode::eOff ? 0 : 1);
    return (g_real_dlssg_set != nullptr) ? g_real_dlssg_set(vp, opt)
                                         : sl::Result::eErrorFeatureFailedToLoad;
}

// 跨 DLL 相机块（Local\mgpu_cam_v1，producer 创建）；未就绪返回 nullptr。
mgpu::fg::CameraFrame* cam_block() {
    static HANDLE h = nullptr;
    static mgpu::fg::CameraFrame* p = nullptr;
    if (p == nullptr) {
        if (h == nullptr) {
            h = OpenFileMappingW(FILE_MAP_ALL_ACCESS, FALSE, mgpu::fg::kCameraBlockName);
        }
        if (h != nullptr) {
            p = static_cast<mgpu::fg::CameraFrame*>(
                MapViewOfFile(h, FILE_MAP_ALL_ACCESS, 0, 0, sizeof(mgpu::fg::CameraFrame)));
        }
    }
    return p;
}
}  // namespace

extern "C" {

SL_API sl::Result slInit(const sl::Preferences& p, uint64_t v) {
    auto f = fn<PFun_slInit*>("slInit"); return f ? f(p, v) : fail();
}
SL_API sl::Result slShutdown() {
    auto f = fn<PFun_slShutdown*>("slShutdown"); return f ? f() : fail();
}
SL_API sl::Result slIsFeatureSupported(sl::Feature feature, const sl::AdapterInfo& info) {
    auto f = fn<PFun_slIsFeatureSupported*>("slIsFeatureSupported"); return f ? f(feature, info) : fail();
}
SL_API sl::Result slIsFeatureLoaded(sl::Feature feature, bool& loaded) {
    auto f = fn<PFun_slIsFeatureLoaded*>("slIsFeatureLoaded"); return f ? f(feature, loaded) : fail();
}
SL_API sl::Result slSetFeatureLoaded(sl::Feature feature, bool loaded) {
    auto f = fn<PFun_slSetFeatureLoaded*>("slSetFeatureLoaded"); return f ? f(feature, loaded) : fail();
}
SL_API sl::Result slSetTagForFrame(const sl::FrameToken& frame, const sl::ViewportHandle& vp,
                                   const sl::ResourceTag* tags, uint32_t n, sl::CommandBuffer* cmd) {
    auto f = fn<PFun_slSetTagForFrame*>("slSetTagForFrame"); return f ? f(frame, vp, tags, n, cmd) : fail();
}
SL_API sl::Result slSetTag(const sl::ViewportHandle& vp, const sl::ResourceTag* tags, uint32_t n,
                           sl::CommandBuffer* cmd) {
    auto f = fn<PFun_slSetTag*>("slSetTag"); return f ? f(vp, tags, n, cmd) : fail();
}
SL_API sl::Result slSetConstants(const sl::Constants& values, const sl::FrameToken& frame,
                                 const sl::ViewportHandle& vp) {
    if (auto* s = mgpu::fg::sl_get_constants_sink())
        s->on_constants(mgpu::fg::make_camera_constants(values));
    // 分解 viewToClip -> (view, projection) 并写入跨 DLL 相机块（供 producer 填槽）。
    if (auto* blk = cam_block()) {
        const mgpu::fg::CameraFrame cf = mgpu::fg::camera_from_vp(
            reinterpret_cast<const float*>(&values.cameraViewToClip),
            values.cameraFOV, values.cameraAspectRatio, values.cameraNear, values.cameraFar,
            static_cast<bool>(values.depthInverted),
            values.jitterOffset.x, values.jitterOffset.y,
            values.mvecScale.x, values.mvecScale.y);
        *blk = cf;
    }
    auto f = fn<PFun_slSetConstants*>("slSetConstants"); return f ? f(values, frame, vp) : fail();
}
SL_API sl::Result slGetFeatureRequirements(sl::Feature feature, sl::FeatureRequirements& req) {
    auto f = fn<PFun_slGetFeatureRequirements*>("slGetFeatureRequirements"); return f ? f(feature, req) : fail();
}
SL_API sl::Result slGetFeatureVersion(sl::Feature feature, sl::FeatureVersion& ver) {
    auto f = fn<PFun_slGetFeatureVersion*>("slGetFeatureVersion"); return f ? f(feature, ver) : fail();
}
SL_API sl::Result slAllocateResources(sl::CommandBuffer* cmd, sl::Feature feature, const sl::ViewportHandle& vp) {
    auto f = fn<PFun_slAllocateResources*>("slAllocateResources"); return f ? f(cmd, feature, vp) : fail();
}
SL_API sl::Result slFreeResources(sl::Feature feature, const sl::ViewportHandle& vp) {
    auto f = fn<PFun_slFreeResources*>("slFreeResources"); return f ? f(feature, vp) : fail();
}
SL_API sl::Result slEvaluateFeature(sl::Feature feature, const sl::FrameToken& frame,
                                    const sl::BaseStructure** inputs, uint32_t n, sl::CommandBuffer* cmd) {
    auto f = fn<PFun_slEvaluateFeature*>("slEvaluateFeature"); return f ? f(feature, frame, inputs, n, cmd) : fail();
}
SL_API sl::Result slUpgradeInterface(void** baseInterface) {
    auto f = fn<PFun_slUpgradeInterface*>("slUpgradeInterface"); return f ? f(baseInterface) : fail();
}
SL_API sl::Result slGetNativeInterface(void* proxy, void** base) {
    auto f = fn<PFun_slGetNativeInterface*>("slGetNativeInterface"); return f ? f(proxy, base) : fail();
}
SL_API sl::Result slGetFeatureFunction(sl::Feature feature, const char* name, void*& function) {
    auto f = fn<PFun_slGetFeatureFunction*>("slGetFeatureFunction");
    if (f == nullptr) { return fail(); }
    const sl::Result rc = f(feature, name, function);
    if (rc == sl::Result::eOk && feature == sl::kFeatureDLSS_G && name != nullptr &&
        std::strcmp(name, "slDLSSGSetOptions") == 0) {
        g_real_dlssg_set = reinterpret_cast<PFun_slDLSSGSetOptions*>(function);
        function = reinterpret_cast<void*>(&slDLSSGSetOptions_thunk);
    }
    return rc;
}
SL_API sl::Result slGetNewFrameToken(sl::FrameToken*& token, const uint32_t* frameIndex) {
    auto f = fn<PFun_slGetNewFrameToken*>("slGetNewFrameToken"); return f ? f(token, frameIndex) : fail();
}
SL_API sl::Result slSetD3DDevice(void* d3dDevice) {
    auto f = fn<PFun_slSetD3DDevice*>("slSetD3DDevice"); return f ? f(d3dDevice) : fail();
}

}  // extern "C"
#endif  // _WIN32
