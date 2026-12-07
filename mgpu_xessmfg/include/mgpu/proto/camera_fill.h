// ============================================================================
//  mgpu_xessmfg / proto / camera_fill.h
//
//  **相机常量 -> xm 帧记录**（P2-8 纯逻辑）：跨 DLL 相机块（`CameraFrame`）由
//  SL 代理写入，producer 每帧读一次并填进 `XmFrameShared`（near/far/vfov/
//  view_to_clip/jitter/mv_scale + flags）。消费端 `XmConsumer::camera()` 据此重建。
//
//  `view_to_clip = view * projection`（行向量约定；与 camera_build 的分解互逆）。
//  vfov 从 projection 的 m11 反推：fov_y = 2*atan(1/m11)（m11>0 时）。
//  纯函数、可离线单测；无相机（valid==0）时不改记录。
// ============================================================================
#pragma once
#include <cmath>
#include <cstdint>

#include "mgpu/proto/camera.h"
#include "mgpu/transport/xm_protocol.h"

namespace mgpu::fg {

// 行主序 4x4 相乘：out = a * b。
inline void mat4_mul_rowmajor(const float* a, const float* b, float* out) {
    for (int r = 0; r < 4; ++r) {
        for (int c = 0; c < 4; ++c) {
            float s = 0.0f;
            for (int k = 0; k < 4; ++k) { s += a[r * 4 + k] * b[k * 4 + c]; }
            out[r * 4 + c] = s;
        }
    }
}

// 相机块有效时填记录；返回是否写入。
inline bool fill_camera_frame(xm::XmFrameShared& f, const CameraFrame& cam) {
    if (cam.valid == 0u) { return false; }
    float vc[16];
    mat4_mul_rowmajor(cam.view, cam.projection, vc);
    for (int i = 0; i < 16; ++i) { f.view_to_clip[i] = vc[i]; }

    f.near_plane = cam.near_z;
    f.far_plane  = cam.far_z;
    const float m11 = cam.projection[5];
    f.vfov_rad = (m11 > 1e-6f) ? (2.0f * std::atan(1.0f / m11)) : 0.0f;

    if (cam.jitter_x != 0.0f) { f.jitter_x = cam.jitter_x; }
    if (cam.jitter_y != 0.0f) { f.jitter_y = cam.jitter_y; }
    if (cam.mvec_scale_x != 0.0f) { f.mv_scale_x = cam.mvec_scale_x; }
    if (cam.mvec_scale_y != 0.0f) { f.mv_scale_y = cam.mvec_scale_y; }

    f.flags |= xm::kFrameHasCamera;
    f.flags |= xm::kFrameHasMatrix;
    if (cam.reset_history != 0u) { f.flags |= xm::kFrameResetHistory; }
    return true;
}

}  // namespace mgpu::fg
