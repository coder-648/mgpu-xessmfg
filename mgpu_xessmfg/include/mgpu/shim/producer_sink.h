// ============================================================================
//  mgpu_xessmfg / shim / producer_sink.h   （Windows 专用，自有实现）
//
//  把 DLSS-G 的 Evaluate 接到生产者动作：
//    on_dlssg_eval():
//      ① 在颜色帧盖 marker（MarkerStamper，左上 4×4）
//      ② 把 MV/depth 拷进共享环（MvDepthRingPublisher.publish）
//      ③ 推进 present_id / frame_id
//  限帧阻塞仍留在 Present 钩子（=ProducerLimiter），Evaluate 里不阻塞。
//
//  ⚠ 颜色资源被假定可从 COMMON 切到 UNORDERED_ACCESS；真实游戏的 backbuffer 状态
//     可能不同，真机接入时按目标资源实际状态调整 barrier。仅 _WIN32。
// ============================================================================
#pragma once
#ifdef _WIN32
#include <d3d12.h>
#include <cstdint>
#include "mgpu/shim/dlssg_sink.h"
#include "mgpu/transport/mv_ring.h"
#include "mgpu/shim/marker_stamper.h"

namespace mgpu::fg {

struct ProducerSinkDeps {
    ID3D12Device*        device  = nullptr;
    MvDepthRingPublisher* ring   = nullptr;
    MarkerStamper*       stamper = nullptr;
    // 跨 DLL 相机通道（Local\mgpu_cam_v1）；非空且 cam_.valid==0 时，发布用它填槽。
    const CameraFrame*   shared_camera = nullptr;
};

class ProducerSink : public IDlssgSink {
public:
    bool init(const ProducerSinkDeps& d) {
        dep_ = d;
        // stamper 可选：没有 marker CSO 时仍发布 MV/depth（真机冒烟先跑通数据链路）。
        return d.device && d.ring;
    }

    void on_dlssg_eval(const DlssgEvalInput& in) override;

    // 相机常量（由 sl 代理/ngx 捕获后注入）；发布时随 MV/depth 写进槽。
    void set_camera(const CameraFrame& c) { cam_ = c; }

    uint64_t next_present_id() const { return pid_; }
    uint32_t frames() const { return frames_; }

private:
    ProducerSinkDeps dep_{};
    CameraFrame cam_{};
    uint32_t next_fid_ = 1u;
    uint64_t pid_      = 1u;
    uint32_t frames_   = 0u;
};

}  // namespace mgpu::fg
#endif  // _WIN32
