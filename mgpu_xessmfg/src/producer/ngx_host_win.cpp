// ============================================================================
//  mgpu_xessmfg / src / producer / ngx_host_win.cpp   （Windows 专用，自有实现）
//
//  NGX 前置层的 host：把 FrameGeneration 的 Evaluate 参数块采集成我们共享环的一帧。
//  · 按 DLSSG 参数键读 MV/depth/尺寸/相机/抖动/MV尺度/reset；
//  · 环的 MV/depth 格式与尺寸**取自资源 GetDesc()**（不再假设 R16G16/R32）；
//  · 相机用 camera_from_vp 把合并 viewToClip 分解成 view/projection 随槽发布；
//  · 非本 host 的句柄（DLSS-SR 等）一律返回 0，由前置层转发真核。
//  读透并重写自 dynamic_frame/faker_fg/provider.cpp 的 harvest。
// ============================================================================
#ifdef _WIN32
#ifndef NOMINMAX
#define NOMINMAX
#endif
#include <windows.h>
#include <d3d12.h>
#include <cstdlib>
#include <cstring>
#include <cstdint>

#include <nvsdk_ngx_defs.h>
#include <nvsdk_ngx_defs_dlssg.h>
#include <nvsdk_ngx_params.h>

#include "mgpu/producer/ngx_front.h"
#include "mgpu/transport/mv_ring.h"
#include "mgpu/proto/camera.h"
#include "mgpu/proto/camera_build.h"

namespace mgpu::fg {

namespace {

constexpr uint64_t kHandleMagic = 0x4D4750524F445531ull;   // 'MGPRODU1'

struct FgHandle {
    uint64_t magic;
    uint32_t slot;
};

bool handle_ours(const NVSDK_NGX_Handle* h) {
    if (h == nullptr) { return false; }
    return reinterpret_cast<const FgHandle*>(h)->magic == kHandleMagic;
}

bool get_res(NVSDK_NGX_Parameter* p, const char* name, ID3D12Resource** out) {
    if (p == nullptr || out == nullptr) { return false; }
    ID3D12Resource* r = nullptr;
    if (p->Get(name, &r) != NVSDK_NGX_Result_Success || r == nullptr) { return false; }
    *out = r;
    return true;
}

bool get_f32(NVSDK_NGX_Parameter* p, const char* name, float& out) {
    if (p == nullptr) { return false; }
    float v = 0.0f;
    if (p->Get(name, &v) == NVSDK_NGX_Result_Success) { out = v; return true; }
    return false;
}

bool get_i32(NVSDK_NGX_Parameter* p, const char* name, int& out) {
    if (p == nullptr) { return false; }
    int v = 0;
    if (p->Get(name, &v) == NVSDK_NGX_Result_Success) { out = v; return true; }
    return false;
}

}  // namespace

// NGX 前置层的默认 host（producer 注入；单例即可）。
class NgxHost final : public INgxFrontHost {
public:
    bool fg_create(ID3D12GraphicsCommandList* list, NVSDK_NGX_Parameter* /*params*/,
                   NVSDK_NGX_Handle** out) override {
        if (out == nullptr) { return false; }
        if (list != nullptr && device_ == nullptr) {
            ID3D12Device* dev = nullptr;
            if (SUCCEEDED(list->GetDevice(IID_PPV_ARGS(&dev))) && dev != nullptr) {
                device_ = dev;   // 保留这次引用（进程生命周期内使用），不再 Release
            }
        }
        auto* h = new FgHandle{ kHandleMagic, 0u };
        *out = reinterpret_cast<NVSDK_NGX_Handle*>(h);
        return true;
    }

    unsigned fg_eval(ID3D12GraphicsCommandList* list, const NVSDK_NGX_Handle* handle,
                     const NVSDK_NGX_Parameter* params) override {
        if (!handle_ours(handle)) { return 0u; }   // 非我们的句柄 -> 交前置层转真核
        if (list == nullptr || params == nullptr || device_ == nullptr) { return 1u; }

        auto* p = const_cast<NVSDK_NGX_Parameter*>(params);
        ID3D12Resource* mv = nullptr;
        ID3D12Resource* depth = nullptr;
        if (!get_res(p, NVSDK_NGX_DLSSG_Parameter_MVecs, &mv)) { return 1u; }
        if (!get_res(p, NVSDK_NGX_DLSSG_Parameter_Depth, &depth)) { return 1u; }

        const D3D12_RESOURCE_DESC md = mv->GetDesc();
        const D3D12_RESOURCE_DESC dd = depth->GetDesc();
        if (md.Width != dd.Width || md.Height != dd.Height) { return 1u; }  // 尺寸不一致跳过
        if (!ensure_ring(md, dd)) { return 1u; }

        uint32_t fid = next_fid_;
        if (fid == 0u) { fid = 1u; }
        const int slot = ring_.publish(list, GetTickCount64(), fid, mv, depth, 0ull);
        if (slot >= 0 && ring_.shared() != nullptr) {
            ring_.shared()->slot[slot].camera = build_camera(p);
        }
        ++next_fid_;
        if (next_fid_ > 0xFFFu) { next_fid_ = 1u; }
        return 1u;
    }

    unsigned fg_release(NVSDK_NGX_Handle* handle) override {
        if (!handle_ours(handle)) { return 0u; }
        delete reinterpret_cast<FgHandle*>(handle);
        return 1u;
    }

private:
    bool ensure_ring(const D3D12_RESOURCE_DESC& md, const D3D12_RESOURCE_DESC& dd) {
        if (ring_ok_ && w_ == md.Width && h_ == md.Height &&
            mv_fmt_ == md.Format && depth_fmt_ == dd.Format) {
            return true;
        }
        ring_.shutdown();
        ring_ok_ = ring_.init(device_, 8u, static_cast<uint32_t>(md.Width),
                              static_cast<uint32_t>(md.Height), md.Format, dd.Format,
                              L"mgpu_mvring");
        if (ring_ok_) { w_ = md.Width; h_ = md.Height; mv_fmt_ = md.Format; depth_fmt_ = dd.Format; }
        return ring_ok_;
    }

    CameraFrame build_camera(NVSDK_NGX_Parameter* p) {
        CameraFrame cam{};
        void* m = nullptr;
        if (p->Get(NVSDK_NGX_DLSSG_Parameter_CameraViewToClip, &m) != NVSDK_NGX_Result_Success ||
            m == nullptr) {
            return cam;
        }
        float vpc[16];
        std::memcpy(vpc, m, sizeof(vpc));
        float fov = 0.0f, aspect = 0.0f, near_z = 0.0f, far_z = 0.0f;
        float jx = 0.0f, jy = 0.0f, mvx = 1.0f, mvy = 1.0f;
        int inverted = 0;
        (void)get_f32(p, NVSDK_NGX_DLSSG_Parameter_CameraFOV, fov);
        (void)get_f32(p, NVSDK_NGX_DLSSG_Parameter_CameraAspectRatio, aspect);
        (void)get_f32(p, NVSDK_NGX_DLSSG_Parameter_CameraNear, near_z);
        (void)get_f32(p, NVSDK_NGX_DLSSG_Parameter_CameraFar, far_z);
        (void)get_f32(p, NVSDK_NGX_DLSSG_Parameter_JitterOffsetX, jx);
        (void)get_f32(p, NVSDK_NGX_DLSSG_Parameter_JitterOffsetY, jy);
        (void)get_f32(p, NVSDK_NGX_DLSSG_Parameter_MvecScaleX, mvx);
        (void)get_f32(p, NVSDK_NGX_DLSSG_Parameter_MvecScaleY, mvy);
        (void)get_i32(p, NVSDK_NGX_DLSSG_Parameter_DepthInverted, inverted);
        if (fov <= 0.0f || aspect <= 0.0f || near_z <= 0.0f || far_z <= near_z) { return cam; }
        return camera_from_vp(vpc, fov, aspect, near_z, far_z, inverted != 0, jx, jy, mvx, mvy);
    }

    ID3D12Device* device_ = nullptr;
    MvDepthRingPublisher ring_{};
    bool        ring_ok_ = false;
    uint64_t    w_ = 0, h_ = 0;
    DXGI_FORMAT mv_fmt_ = DXGI_FORMAT_UNKNOWN;
    DXGI_FORMAT depth_fmt_ = DXGI_FORMAT_UNKNOWN;
    uint32_t    next_fid_ = 1u;
};

INgxFrontHost* host_instance() {
    static NgxHost host;
    return &host;
}

// 一站式启动：架构伪装 + 注入 host + 安装 NGX 前置层。由 sl.interposer 代理的 loader 线程调用。
extern "C" bool MgpuSlArchInstall(void);   // sl_arch_win.cpp
extern "C" void MgpuProducerBoot(void) {
    (void)MgpuSlArchInstall();
    ngx_front::set_host(host_instance());
    (void)ngx_front::install();
}

}  // namespace mgpu::fg

// 供 producer 使用：取 host 单例（install 时注入给前置层）。
extern "C" void* MgpuNgxHostInstance(void) {
    return static_cast<void*>(mgpu::fg::host_instance());
}
#endif  // _WIN32
