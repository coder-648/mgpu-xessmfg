// ============================================================================
//  mgpu_xessmfg / src / shim / producer_sink_win.cpp   （Windows 专用，自有实现）
//
//  旧路径（MGPU_LEGACY_MVRING=1）：把 DLSS-G Evaluate 接到 MvDepthRing + marker。
//  方案 A（默认 0）：sink 不再存在；记录经 fg_api.h 直接进 xess_mfg_producer.dll。
//  因此本 TU 在方案 A 下为空（只保留编译单元，便于回退时零成本切回）。
// ============================================================================
#ifdef _WIN32
#ifndef NOMINMAX
#define NOMINMAX
#endif
#endif

#ifndef MGPU_LEGACY_MVRING
#define MGPU_LEGACY_MVRING 0
#endif

#include "mgpu/shim/producer_sink.h"
#if defined(_WIN32) && MGPU_LEGACY_MVRING
#include <windows.h>
#include "mgpu/proto/marker.h"

namespace mgpu::fg {

void ProducerSink::on_dlssg_eval(const DlssgEvalInput& in) {
    if (!dep_.ring || !in.motion || !in.depth) return;

    const uint64_t now_ms = GetTickCount64();
    uint32_t fid = next_fid_;
    if (fid == 0u) fid = 1u;

    // ① 盖 marker 到颜色帧左上 4×4
    if (dep_.stamper && in.color && in.command_list) {
        auto* cl  = static_cast<ID3D12GraphicsCommandList*>(in.command_list);
        auto* col = static_cast<ID3D12Resource*>(in.color);
        D3D12_RESOURCE_BARRIER to_uav{};
        to_uav.Type = D3D12_RESOURCE_BARRIER_TYPE_TRANSITION;
        to_uav.Transition.pResource   = col;
        to_uav.Transition.Subresource = D3D12_RESOURCE_BARRIER_ALL_SUBRESOURCES;
        to_uav.Transition.StateBefore = D3D12_RESOURCE_STATE_COMMON;
        to_uav.Transition.StateAfter  = D3D12_RESOURCE_STATE_UNORDERED_ACCESS;
        cl->ResourceBarrier(1, &to_uav);

        const uint32_t code = marker_encode(MarkerId{ fid, static_cast<uint32_t>(now_ms & kMarkerMsMask) });
        dep_.stamper->stamp(cl, col, DXGI_FORMAT_R8G8B8A8_UINT, code, 0u, 0u, 4u);

        D3D12_RESOURCE_BARRIER to_common = to_uav;
        to_common.Transition.StateBefore = D3D12_RESOURCE_STATE_UNORDERED_ACCESS;
        to_common.Transition.StateAfter  = D3D12_RESOURCE_STATE_COMMON;
        cl->ResourceBarrier(1, &to_common);
    }

    // ② MV/depth 入共享环（在 Evaluate 命令列表上拷贝）
    const int slot = dep_.ring->publish(static_cast<ID3D12GraphicsCommandList*>(in.command_list),
                                        now_ms, fid,
                                        static_cast<ID3D12Resource*>(in.motion),
                                        static_cast<ID3D12Resource*>(in.depth), 0ull);
    if (slot >= 0 && dep_.ring->shared()) {
        // 相机：优先生产者显式 set_camera；否则用跨 DLL 共享块的（sl 代理写入）。
        CameraFrame eff = cam_;
        if (eff.valid == 0u && dep_.shared_camera != nullptr && dep_.shared_camera->valid != 0u) {
            eff = *dep_.shared_camera;
        }
        dep_.ring->shared()->slot[slot].camera = eff;   // 相机常量随帧写进槽
    }

    // ③ 推进 id
    ++frames_;
    ++pid_;
    uint32_t nf = fid + 1u;
    if (nf > kMarkerFrameIdMask) nf = 1u;
    next_fid_ = nf;
}

}  // namespace mgpu::fg
#endif  // _WIN32 && MGPU_LEGACY_MVRING
