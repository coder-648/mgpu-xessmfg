// ============================================================================
//  mgpu_xessmfg / fg / xefg_constants.h
//
//  **CameraFrame → XeSS-FG 帧常量**的字段映射 + 约定开关（可移植，可离线单测）。
//  XeSS-FG 要 row-major 的 viewMatrix/projectionMatrix、抖动在 [-0.5,0.5]。
//  不同引擎/中间层（sl/ngx）的行列与符号约定不一，这里用 XefgConstConfig 现场切换，
//  避免改代码重编。消费端再把本 POD 逐字段搬进 xefg_swapchain_frame_constant_data_t。
// ============================================================================
#pragma once
#include <cstdint>
#include <cstring>
#include "mgpu/proto/camera.h"

namespace mgpu::fg {

struct XefgConstConfig {
    bool  transpose        = false;   // 源矩阵为列优先时转置
    float jitter_sign_x    = 1.0f;
    float jitter_sign_y    = 1.0f;
    float jitter_scale     = 1.0f;    // 源抖动单位不是 [-0.5,0.5] 时缩放
    float mv_sign_x        = 1.0f;
    float mv_sign_y        = 1.0f;
};

// 与 xefg_swapchain_frame_constant_data_t 同布局的自有 POD（便于离线单测）。
struct XefgFrameConstants {
    float    view[16]            = {0};
    float    projection[16]      = {0};
    float    jitter_x            = 0.0f;
    float    jitter_y            = 0.0f;
    float    mv_scale_x          = 0.0f;
    float    mv_scale_y          = 0.0f;
    uint32_t reset_history       = 0u;
    float    frame_render_ms     = 0.0f;
};

inline void mat4_transpose(const float in[16], float out[16]) {
    for (int i = 0; i < 4; ++i) {
        for (int j = 0; j < 4; ++j) { out[i * 4 + j] = in[j * 4 + i]; }
    }
}

inline XefgFrameConstants make_xefg_constants(const CameraFrame& cam,
                                              const XefgConstConfig& cfg = XefgConstConfig{}) {
    XefgFrameConstants o{};
    if (cfg.transpose) {
        mat4_transpose(cam.view, o.view);
        mat4_transpose(cam.projection, o.projection);
    } else {
        std::memcpy(o.view, cam.view, sizeof(o.view));
        std::memcpy(o.projection, cam.projection, sizeof(o.projection));
    }
    o.jitter_x        = cam.jitter_x * cfg.jitter_sign_x * cfg.jitter_scale;
    o.jitter_y        = cam.jitter_y * cfg.jitter_sign_y * cfg.jitter_scale;
    o.mv_scale_x      = cam.mvec_scale_x * cfg.mv_sign_x;
    o.mv_scale_y      = cam.mvec_scale_y * cfg.mv_sign_y;
    o.reset_history   = cam.reset_history;
    o.frame_render_ms = cam.frame_render_ms;
    return o;
}

}  // namespace mgpu::fg
