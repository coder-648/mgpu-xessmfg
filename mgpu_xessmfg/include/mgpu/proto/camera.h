// ============================================================================
//  mgpu_xessmfg / proto / camera.h
//
//  **相机常量传输 POD**（可移植，无 sl/Windows 依赖）。游戏侧捕获后随 MV/depth
//  写进共享环槽，消费侧读出来构造 XeSS-FG 帧常量。
//  注意：XeSS-FG 要**分离的 view / projection**；来源（sl 或 ngx）可能是合并矩阵，
//  分解/约定在游戏侧现场标定后填入本 POD。
// ============================================================================
#pragma once
#include <cstdint>

namespace mgpu::fg {

// 跨 DLL 相机通道：sl.interposer 代理写、fakerFG(producer) 读；单帧最新相机常量。
// 生产者启动时创建并清零；代理侧仅在块存在时写入（游戏开 SL 早于 producer 建环则跳过）。
inline constexpr wchar_t kCameraBlockName[] = L"Local\\mgpu_cam_v1";

struct CameraFrame {
    float view[16];          // 相机视图矩阵（row-major）
    float projection[16];    // 投影矩阵（row-major）
    float jitter_x = 0.0f;
    float jitter_y = 0.0f;
    float mvec_scale_x = 1.0f;
    float mvec_scale_y = 1.0f;
    float near_z = 0.0f;
    float far_z = 0.0f;
    float frame_render_ms = 0.0f;   // 交给库的 frameRenderTime
    uint32_t reset_history = 0;     // 场景切换/瞬移
    uint32_t valid = 0;             // 本拍相机常量是否有效
};

}  // namespace mgpu::fg
