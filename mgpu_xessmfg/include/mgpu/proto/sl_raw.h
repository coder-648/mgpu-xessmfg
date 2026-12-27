// ============================================================================
//  mgpu_xessmfg / proto / sl_raw.h
//
//  **Streamline 原始输入快照 POD**（可移植，无 sl/Windows 依赖）。
//  游戏侧 shim 在 slSetConstants / slSetTag(ForFrame) 时把**未加工**的 sl::Constants
//  与资源 tag 元数据原样写进跨 DLL 块；producer 每帧拷进 XmFrameShared.sl_raw
//  随传输进消费端 -> 消费端 dump 成 frame.bin，供复现台做 SL lane -> XeFG 输入
//  处理的离线对照实验（cam 源 / jitter / mv_scale / MV 语义标志 / 无限远平面...）。
//
//  字段只做原始搬运，**不**做任何解释/换算；有效位见 valid。
// ============================================================================
#pragma once
#include <cstdint>

namespace mgpu::fg {

// 跨 DLL 原始 SL 快照通道（producer 创建并清零；sl.interposer 代理写最新一份）。
inline constexpr wchar_t kSlRawBlockName[] = L"Local\\mgpu_slraw_v1";
inline constexpr uint32_t kSlRawMagic   = 0x314C5357u;   // 'WSL1'
inline constexpr uint32_t kSlRawVersion = 1u;
inline constexpr uint32_t kSlRawMaxTags = 12u;

// 每条 SL ResourceTag 的原始元数据（type/extent/资源 desc/state/lifecycle）。
struct SlRawTagInfo {
    uint32_t type          = 0u;   // sl::BufferType 原值
    uint32_t slot          = 0u;   // 保留（ResourceTag v1 无 slot 字段）
    uint32_t extent_w      = 0u;
    uint32_t extent_h      = 0u;
    uint32_t extent_left   = 0u;
    uint32_t extent_top    = 0u;
    uint32_t res_w         = 0u;   // 资源 desc 尺寸
    uint32_t res_h         = 0u;
    uint32_t fmt           = 0u;   // DXGI_FORMAT 原值
    uint32_t state         = 0u;   // D3D12_RESOURCE_STATES 原值
    uint32_t lifecycle     = 0u;   // sl::ResourceLifecycle 原值
    uint32_t validity      = 0u;   // 0 = 本帧有效
};

struct SlRawSnapshot {
    uint32_t magic      = kSlRawMagic;
    uint32_t version    = kSlRawVersion;
    uint32_t valid      = 0u;      // bit0 = sl::Constants 快照；bit1 = tag 元数据
    uint32_t seq        = 0u;      // 写者每更新一次 +2（偶数；奇数 = 写入中）
    int32_t  engine     = -1;      // sl::EngineType 原值（1 = eUnreal）
    uint32_t sl_struct_version = 0u;
    uint32_t tag_count  = 0u;
    uint32_t tag_mask   = 0u;      // bit(BufferType)
    uint32_t tag_frame_id = 0u;
    uint32_t mvs_logical_w = 0u, mvs_logical_h = 0u;     // extent 优先
    uint32_t mvs_res_w = 0u, mvs_res_h = 0u;
    uint32_t hudless_logical_w = 0u, hudless_logical_h = 0u;
    uint32_t hudless_res_w = 0u, hudless_res_h = 0u;
    uint32_t colour_logical_w = 0u, colour_logical_h = 0u;
    uint32_t colour_res_w = 0u, colour_res_h = 0u;
    uint32_t depth_logical_w = 0u, depth_logical_h = 0u;
    uint32_t depth_res_w = 0u, depth_res_h = 0u;

    // ---- sl::Constants 原样（row-major matrices / raw booleans）----
    float cameraViewToClip[16]{};
    float clipToCameraView[16]{};
    float clipToLensClip[16]{};
    float clipToPrevClip[16]{};
    float prevClipToClip[16]{};
    float jitter_x = 0.0f, jitter_y = 0.0f;
    float mvec_scale_x = 0.0f, mvec_scale_y = 0.0f;
    float pinhole_x = 0.0f, pinhole_y = 0.0f;
    float camera_pos[3]{};
    float camera_up[3]{};
    float camera_right[3]{};
    float camera_fwd[3]{};
    float camera_near = 0.0f, camera_far = 0.0f, camera_fov = 0.0f, camera_aspect = 0.0f;
    float mv_invalid_value = 0.0f;
    float min_rel_linear_depth_sep = 0.0f;   // sl StructVersion2

    // sl::Boolean 原值：0=false 1=true 2=invalid
    uint8_t depth_inverted = 2u;
    uint8_t camera_motion_included = 2u;
    uint8_t motion_vectors_3d = 2u;
    uint8_t reset = 2u;
    uint8_t orthographic = 2u;
    uint8_t mv_dilated = 2u;
    uint8_t mv_jittered = 2u;
    uint8_t _pad_b[5]{};

    SlRawTagInfo tags[kSlRawMaxTags]{};
};

}  // namespace mgpu::fg
