// ============================================================================
//  mgpu_xessmfg / proto / camera_build.h
//
//  **相机矩阵构造/分解**（可移植，无 sl/Windows 依赖，可离线单测）：
//    Streamline(sl::Constants) 给的是合并的 viewToClip(VP)，而 XeSS-FG 要**分离的**
//    view / projection。这里用 near/far/fov/aspect 重建 projection，再由
//        view = VP * inverse(projection)              （row-major, clip = pos * V * P）
//    得到 view。约定（行/列、z 方向）需真机标定，但内部自洽且可单测。
// ============================================================================
#pragma once
#include <cmath>
#include <cstring>
#include <cstdint>
#include <utility>
#include "mgpu/proto/camera.h"

namespace mgpu::fg {

// C = A * B（row-major 4x4，标准矩阵乘）。
inline void mat4_mul(const float a[16], const float b[16], float out[16]) {
    float r[16];
    for (int i = 0; i < 4; ++i) {
        for (int j = 0; j < 4; ++j) {
            float s = 0.0f;
            for (int k = 0; k < 4; ++k) { s += a[i * 4 + k] * b[k * 4 + j]; }
            r[i * 4 + j] = s;
        }
    }
    std::memcpy(out, r, sizeof(r));
}

// 通用 4x4 逆（Gauss-Jordan；奇异返回 false）。
inline bool mat4_invert(const float m[16], float out[16]) {
    double a[4][8];
    for (int i = 0; i < 4; ++i) {
        for (int j = 0; j < 4; ++j) { a[i][j] = m[i * 4 + j]; a[i][j + 4] = (i == j) ? 1.0 : 0.0; }
    }
    for (int col = 0; col < 4; ++col) {
        int piv = col;
        for (int r = col + 1; r < 4; ++r) {
            if (std::fabs(a[r][col]) > std::fabs(a[piv][col])) { piv = r; }
        }
        if (std::fabs(a[piv][col]) < 1e-12) { return false; }
        if (piv != col) { for (int j = 0; j < 8; ++j) { std::swap(a[piv][j], a[col][j]); } }
        const double inv = 1.0 / a[col][col];
        for (int j = 0; j < 8; ++j) { a[col][j] *= inv; }
        for (int r = 0; r < 4; ++r) {
            if (r == col) { continue; }
            const double f = a[r][col];
            if (f != 0.0) { for (int j = 0; j < 8; ++j) { a[r][j] -= f * a[col][j]; } }
        }
    }
    for (int i = 0; i < 4; ++i) {
        for (int j = 0; j < 4; ++j) { out[i * 4 + j] = static_cast<float>(a[i][j + 4]); }
    }
    return true;
}

// D3D 风格透视投影（row-major；z 映射到 [0,1]；depth_inverted 时为反向 Z）。
// fov_y_rad：竖直 FOV（弧度）。orthographic 暂不支持（返回单位阵）。
inline void build_projection(float out[16], float fov_y_rad, float aspect, float near_z,
                             float far_z, bool depth_inverted, bool orthographic) {
    float m[16] = {0};
    if (orthographic) { m[0] = m[5] = m[10] = m[15] = 1.0f; std::memcpy(out, m, sizeof(m)); return; }
    const float f = 1.0f / std::tan(fov_y_rad * 0.5f);
    m[0]  = f / (aspect > 1e-6f ? aspect : 1.0f);
    m[5]  = f;
    // z ∈ [0,1]（D3D），w 取 +z（LH，row-vector：clip = pos * M）
    m[10] = (far_z) / (far_z - near_z);
    m[11] = 1.0f;
    m[14] = -(near_z * far_z) / (far_z - near_z);
    if (depth_inverted) {
        // 反向 Z：近->1, 远->0（等价于 XMMatrixPerspectiveFovLH 交换 near/far：
        //   m10 = near/(near-far)；m14 = -far*near/(near-far) = +(near*far)/(far-near)）
        //   ★ 2026-12-16：原来 m14 写成 (near*far)/(near-far)（符号反了）⇒ z_ndc 在 near 处=-1，
        //   与 INIT_FLAG_INVERTED_DEPTH 矛盾 ⇒ 深度反投影整片错、边缘伪影。
        m[10] = near_z / (near_z - far_z);
        m[14] = (near_z * far_z) / (far_z - near_z);
    }
    std::memcpy(out, m, sizeof(m));
}

// 由合并的 VP + 相机参数，构造 CameraFrame（view = VP * inv(projection)）。
// mvec_scale 默认 1；jitter 直接搬运。valid 置 1。
inline CameraFrame camera_from_vp(const float view_to_clip[16], float fov_y_rad, float aspect,
                                  float near_z, float far_z, bool depth_inverted,
                                  float jitter_x, float jitter_y,
                                  float mvec_scale_x, float mvec_scale_y) {
    CameraFrame c{};
    build_projection(c.projection, fov_y_rad, aspect, near_z, far_z, depth_inverted, false);
    float inv_p[16];
    if (mat4_invert(c.projection, inv_p)) {
        mat4_mul(view_to_clip, inv_p, c.view);
    } else {
        std::memcpy(c.view, view_to_clip, sizeof(c.view));   // 退化：直接用 VP 占位
    }
    c.jitter_x = jitter_x;
    c.jitter_y = jitter_y;
    c.mvec_scale_x = mvec_scale_x;
    c.mvec_scale_y = mvec_scale_y;
    c.near_z = near_z;
    c.far_z = far_z;
    c.valid = 1u;
    return c;
}

}  // namespace mgpu::fg
