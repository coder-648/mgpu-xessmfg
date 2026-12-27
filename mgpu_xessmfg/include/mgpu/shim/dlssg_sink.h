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
    // ★ 2026-12-28：SL kBufferTypeUIColorAndAlpha（UI 颜色+alpha，覆盖率的 alpha）。
    //   有它就能让 XeFG 走 uiMode=2 (BACKBUFFER_UITEXTURE) 精修 UI，不需要 HUDless。
    void*    ui           = nullptr;
    uint32_t ui_w         = 0;
    uint32_t ui_h         = 0;
    float    jitter_x     = 0.0f;
    float    jitter_y     = 0.0f;
    // sl::Constants::mvecScale * MV 尺寸（lock_frame: CaptureConstants 的同一乘法）
    float    mv_scale_x   = 1.0f;
    float    mv_scale_y   = 1.0f;
    uint32_t width        = 0;
    uint32_t height       = 0;
    // SL HUDless 的逻辑尺寸（sl::ResourceTag::extent 优先；OptiScaler Streamline_Inputs.cpp:418-421
    // 用它作为插值 rect）。0 = 未提供，producer 退回资源 desc。
    uint32_t hudless_w    = 0;
    uint32_t hudless_h    = 0;
    // 2026-12-20 diag: 发布来源 lane（1=SL tag lane / 2=NGX Evaluate lane）
    uint32_t lane         = 0;
};

class IDlssgSink {
public:
    virtual ~IDlssgSink() = default;
    virtual void on_dlssg_eval(const DlssgEvalInput& in) = 0;
};

// provider 端设置/清除 sink（producer 集成注入）。实现见 provider（Windows）。
void dlssg_set_sink(IDlssgSink* sink);

}  // namespace mgpu::fg
