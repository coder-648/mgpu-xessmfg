// ============================================================================
//  mgpu_xessmfg / shim / sl_constants_sink.h   （Windows 专用，自有实现）
//
//  Streamline 的相机常量捕获数据模型：把 sl::Constants 抽成自有 CameraConstants POD，
//  供 consumer 侧构造 XeSS-FG 帧常量。sink 由 interposer 代理在 slSetConstants 时投递。
//  ⚠ 仅 _WIN32；Streamline 头在 third_party/streamline/include（外部库）。
// ============================================================================
#pragma once
#ifdef _WIN32
#include <cstdint>
#include <sl.h>          // sl::Constants / float2/3/4x4 / Boolean

namespace mgpu::fg {

// 自有相机常量（POD）。矩阵 row-major、16 floats。
struct CameraConstants {
    float view_to_clip[16];
    float clip_to_view[16];
    float clip_to_prev_clip[16];
    float prev_clip_to_clip[16];
    float jitter_x, jitter_y;
    float mvec_scale_x, mvec_scale_y;
    float camera_pos[3];
    float camera_up[3];
    float camera_right[3];
    float camera_fwd[3];
    float near_z, far_z, fov, aspect_ratio;
    int   depth_inverted, camera_motion_included, motion_vectors_3d, reset, orthographic;
};

// sl::Constants -> CameraConstants（纯字段搬运）。
CameraConstants make_camera_constants(const sl::Constants& c);

class ISlConstantsSink {
public:
    virtual ~ISlConstantsSink() = default;
    virtual void on_constants(const CameraConstants& c) = 0;
};

// interposer 代理在 slSetConstants 时调用（注入/清除）。
void sl_set_constants_sink(ISlConstantsSink* sink);
ISlConstantsSink* sl_get_constants_sink();

}  // namespace mgpu::fg
#endif  // _WIN32
