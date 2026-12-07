// ============================================================================
//  mgpu_xessmfg / src / shim / sl_capture_win.cpp   （Windows 专用，自有实现）
// ============================================================================
#include "mgpu/shim/sl_constants_sink.h"
#ifdef _WIN32
#include <cstring>

namespace mgpu::fg {

namespace { ISlConstantsSink* g_sink = nullptr; }

CameraConstants make_camera_constants(const sl::Constants& c) {
    CameraConstants o{};
    std::memcpy(o.view_to_clip,      &c.cameraViewToClip, sizeof(o.view_to_clip));
    std::memcpy(o.clip_to_view,      &c.clipToCameraView, sizeof(o.clip_to_view));
    std::memcpy(o.clip_to_prev_clip, &c.clipToPrevClip,   sizeof(o.clip_to_prev_clip));
    std::memcpy(o.prev_clip_to_clip, &c.prevClipToClip,   sizeof(o.prev_clip_to_clip));

    o.jitter_x = c.jitterOffset.x; o.jitter_y = c.jitterOffset.y;
    o.mvec_scale_x = c.mvecScale.x; o.mvec_scale_y = c.mvecScale.y;

    o.camera_pos[0] = c.cameraPos.x; o.camera_pos[1] = c.cameraPos.y; o.camera_pos[2] = c.cameraPos.z;
    o.camera_up[0]  = c.cameraUp.x;  o.camera_up[1]  = c.cameraUp.y;  o.camera_up[2]  = c.cameraUp.z;
    o.camera_right[0] = c.cameraRight.x; o.camera_right[1] = c.cameraRight.y; o.camera_right[2] = c.cameraRight.z;
    o.camera_fwd[0] = c.cameraFwd.x; o.camera_fwd[1] = c.cameraFwd.y; o.camera_fwd[2] = c.cameraFwd.z;

    o.near_z = c.cameraNear; o.far_z = c.cameraFar;
    o.fov = c.cameraFOV; o.aspect_ratio = c.cameraAspectRatio;

    o.depth_inverted         = static_cast<int>(c.depthInverted);
    o.camera_motion_included = static_cast<int>(c.cameraMotionIncluded);
    o.motion_vectors_3d      = static_cast<int>(c.motionVectors3D);
    o.reset                  = static_cast<int>(c.reset);
    o.orthographic           = static_cast<int>(c.orthographicProjection);
    return o;
}

void sl_set_constants_sink(ISlConstantsSink* sink) { g_sink = sink; }
ISlConstantsSink* sl_get_constants_sink() { return g_sink; }

}  // namespace mgpu::fg
#endif  // _WIN32
