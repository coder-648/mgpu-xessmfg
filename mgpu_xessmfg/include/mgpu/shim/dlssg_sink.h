// ============================================================================
//  mgpu_xessmfg / shim / dlssg_sink.h   （可移植接口）
//
//  DLSS-G provider 在 Evaluate 时把游戏交上来的资源/参数投递给 sink；
//  producer 集成实现 sink（把 MV/depth 发布进共享环、盖 marker、驱动限帧）。
// ============================================================================
#pragma once
#include <cstdint>

namespace mgpu::fg {

struct DlssgEvalInput {
    void*    command_list = nullptr;   // ID3D12GraphicsCommandList*
    void*    color        = nullptr;   // ID3D12Resource*（含 UI 的最终帧 = ScalingOutputColor）
    void*    hudless      = nullptr;   // ID3D12Resource*（HUDless，配 color 算 ui-patch）
    void*    depth        = nullptr;
    void*    motion       = nullptr;   // motion vectors
    void*    output       = nullptr;
    float    jitter_x     = 0.0f;
    float    jitter_y     = 0.0f;
    // sl::Constants::mvecScale * MV 尺寸（lock_frame: CaptureConstants 的同一乘法）
    float    mv_scale_x   = 1.0f;
    float    mv_scale_y   = 1.0f;
    uint32_t width        = 0;
    uint32_t height       = 0;
};

class IDlssgSink {
public:
    virtual ~IDlssgSink() = default;
    virtual void on_dlssg_eval(const DlssgEvalInput& in) = 0;
};

// provider 端设置/清除 sink（producer 集成注入）。实现见 provider（Windows）。
void dlssg_set_sink(IDlssgSink* sink);

}  // namespace mgpu::fg
