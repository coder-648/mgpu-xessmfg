// ============================================================================
//  mgpu_xessmfg / fg / marker_code.h
//
//  **颜色帧 marker 的格式相关编码**（P2-2 纯逻辑部分）：
//  producer 把 (frame_id, qpc_ms) 打进颜色帧左上的一小块；consumer 从 WGC
//  抓到的颜色里读回来配对。颜色源的格式决定能装多少位：
//
//    · 8-bit × 4（BGRA8 / RGBA8，SDR）：32 bit 精确装载 marker_encode()；
//    · R10G10B10A2（HDR10）：只有 30 bit —— 用“配对码”fid(12) | ms20>>2(18)，
//      ms 分辨率 4 ms（配对窗口 40 ms，足够）；
//    · FP16 / 其它：不做 bit 级装载（WGC 侧转换有损）→ 返回 false，调用方跳过盖章
//      并记一次日志（P3-6 的盲填兜底）。
//
//  往返测试见 tests/test_marker_code.cpp。
// ============================================================================
#pragma once
#include <cstdint>

#include "mgpu/proto/marker.h"

namespace mgpu::fg {

enum class MarkerFormat : uint32_t {
    Bgra8Unorm = 0,       // DXGI_FORMAT_B8G8R8A8_UNORM
    Rgba8Unorm = 1,       // DXGI_FORMAT_R8G8B8A8_UNORM
    R10G10B10A2 = 2,      // DXGI_FORMAT_R10G10B10A2_UNORM
    Unsupported = 0xFFFFFFFFu,
};

inline MarkerFormat marker_format_from_dxgi(uint32_t dxgi_format) {
    switch (dxgi_format) {
    case 87u:  return MarkerFormat::Bgra8Unorm;    // B8G8R8A8_UNORM
    case 28u:  return MarkerFormat::Rgba8Unorm;    // R8G8B8A8_UNORM
    case 24u:  return MarkerFormat::R10G10B10A2;   // R10G10B10A2_UNORM
    // ★★ 2026-12-12：**TYPELESS 家族**（23=R10G10B10A2_TYPELESS / 11=BGRA8_TYPELESS /
    //   27=RGBA8_TYPELESS）。注意 10 是 R16G16B16A16_SNORM，不是 R10 的 typeless。
    case 23u:  return MarkerFormat::R10G10B10A2;   // R10G10B10A2_TYPELESS
    case 11u:  return MarkerFormat::Bgra8Unorm;    // B8G8R8A8_TYPELESS
    case 27u:  return MarkerFormat::Rgba8Unorm;    // R8G8B8A8_TYPELESS
    default:   return MarkerFormat::Unsupported;
    }
}

// typeless -> 具体格式（UAV/scratch 只能用具体格式）。
inline uint32_t marker_concrete_dxgi(uint32_t dxgi_format) {
    switch (dxgi_format) {
    case 23u: return 24u;   // R10G10B10A2_TYPELESS -> UNORM
    case 11u: return 87u;   // B8G8R8A8_TYPELESS    -> UNORM
    case 27u: return 28u;   // R8G8B8A8_TYPELESS    -> UNORM
    default:  return dxgi_format;
    }
}

inline bool marker_format_supported(MarkerFormat f) {
    return f != MarkerFormat::Unsupported;
}

// R10 目标用的 30-bit 配对码：fid(12) | (ms20 >> 2)(18)。
inline uint32_t marker_pair_code_30(uint32_t frame_id, uint32_t ms20) {
    return ((frame_id & kMarkerFrameIdMask) << 18) | ((ms20 & kMarkerMsMask) >> 2);
}
inline MarkerId marker_pair_decode_30(uint32_t code30) {
    MarkerId m;
    m.frame_id = (code30 >> 18) & kMarkerFrameIdMask;
    m.qpc_ms   = (code30 & 0x3FFFFu) << 2;   // 4 ms 分辨率
    return m;
}

struct MarkerChannels {
    uint32_t r = 0, g = 0, b = 0, a = 0;   // 目标格式的整数值（写 UAV 时归一化）
};

// code -> 目标格式通道值。
inline MarkerChannels marker_pack(MarkerFormat f, uint32_t code32) {
    MarkerChannels c{};
    switch (f) {
    case MarkerFormat::Bgra8Unorm:
        c.b = (code32 >> 0) & 0xFFu;
        c.g = (code32 >> 8) & 0xFFu;
        c.r = (code32 >> 16) & 0xFFu;
        c.a = (code32 >> 24) & 0xFFu;
        break;
    case MarkerFormat::Rgba8Unorm:
        c.r = (code32 >> 0) & 0xFFu;
        c.g = (code32 >> 8) & 0xFFu;
        c.b = (code32 >> 16) & 0xFFu;
        c.a = (code32 >> 24) & 0xFFu;
        break;
    case MarkerFormat::R10G10B10A2: {
        const MarkerId id = marker_decode(code32);
        const uint32_t c30 = marker_pair_code_30(id.frame_id, id.qpc_ms);
        c.r = c30 & 0x3FFu;
        c.g = (c30 >> 10) & 0x3FFu;
        c.b = (c30 >> 20) & 0x3FFu;
        c.a = (c30 >> 30) & 0x3u;
        break;
    }
    default:
        break;
    }
    return c;
}

// 通道值 -> code（未支持的格式返回 0；调用方先查 supported）。
inline uint32_t marker_unpack(MarkerFormat f, const MarkerChannels& c) {
    switch (f) {
    case MarkerFormat::Bgra8Unorm:
        return ((c.a & 0xFFu) << 24) | ((c.r & 0xFFu) << 16) |
               ((c.g & 0xFFu) << 8) | (c.b & 0xFFu);
    case MarkerFormat::Rgba8Unorm:
        return ((c.a & 0xFFu) << 24) | ((c.b & 0xFFu) << 16) |
               ((c.g & 0xFFu) << 8) | (c.r & 0xFFu);
    case MarkerFormat::R10G10B10A2: {
        const uint32_t c30 = (c.r & 0x3FFu) | ((c.g & 0x3FFu) << 10) |
                             ((c.b & 0x3FFu) << 20) | ((c.a & 0x3u) << 30);
        const MarkerId id = marker_pair_decode_30(c30);
        return marker_encode(id);
    }
    default:
        return 0u;
    }
}

// 盖章矩形：颜色帧左上角 size×size（size≤4），越界时收缩。
struct MarkerRect { uint32_t x, y, w, h; };

inline MarkerRect marker_rect(uint32_t out_w, uint32_t out_h, uint32_t size) {
    MarkerRect r{};
    if (size == 0u) { size = 4u; }
    if (size > 4u) { size = 4u; }
    r.x = 0; r.y = 0;
    r.w = (out_w < size) ? out_w : size;
    r.h = (out_h < size) ? out_h : size;
    return r;
}

}  // namespace mgpu::fg
