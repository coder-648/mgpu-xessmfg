// ============================================================================
//  mgpu_xessmfg / proto / marker.h
//
//  自有实现：颜色帧上的**配对标记**编解码。生产者把 (frame_id, qpc_ms) 打进一个
//  32-bit 值，盖在颜色帧的 1 像素 patch 上；消费者从 WGC 抓到的颜色里读回它，
//  再在 MV/depth 环里按 frame_id(+时间窗) 找同帧。
//
//  位布局： [31..20] frame_id(12bit) | [19..0] qpc_ms(20bit, 1ms 分辨率取低 20 位)
//  纯函数、平台无关、可离线单测。
// ============================================================================
#pragma once
#include <cstdint>

namespace mgpu::fg {

inline constexpr uint32_t kMarkerFrameIdBits = 12u;
inline constexpr uint32_t kMarkerMsBits      = 12u;   // ★ 对齐 lock_frame：ms12（四千零四十六 ms 回绕）
inline constexpr uint32_t kMarkerFrameIdMask = (1u << kMarkerFrameIdBits) - 1u;  // 0x00FFF
inline constexpr uint32_t kMarkerMsMask      = (1u << kMarkerMsBits) - 1u;       // 0xFFF

struct MarkerId {
    uint32_t frame_id = 0;   // 12-bit
    uint32_t qpc_ms   = 0;   // 20-bit（低 20 位毫秒）
};

inline uint32_t marker_encode(const MarkerId& m) {
    return ((m.frame_id & kMarkerFrameIdMask) << kMarkerMsBits) | (m.qpc_ms & kMarkerMsMask);
}

inline MarkerId marker_decode(uint32_t code) {
    MarkerId m;
    m.frame_id = (code >> kMarkerMsBits) & kMarkerFrameIdMask;
    m.qpc_ms   = code & kMarkerMsMask;
    return m;
}

inline uint32_t marker_ms_diff(uint32_t a, uint32_t b) {
    return (a > b) ? (a - b) : (b - a);
}

// ★★★ 2026-12-12（对齐 lock_frame `circular_distance`）：20 位毫秒字段会回绕，
//   必须按 **2^20 取环差**；线性差在回绕点会算出 ~1e6 的假差值 ⇒ 配对失败。
inline uint32_t marker_ms_circular_diff(uint32_t a, uint32_t b) {
    const uint32_t span = kMarkerMsMask + 1u;          // 4096
    const uint32_t d = (a > b) ? (a - b) : (b - a);
    return (d <= span / 2u) ? d : (span - d);
}

// 读回的 code 是否匹配「期望的 frame_id 且 qpc_ms 在 ±window_ms 内」。
inline bool marker_matches(uint32_t code, uint32_t expected_frame_id,
                           uint32_t expected_ms, uint32_t window_ms) {
    const MarkerId d = marker_decode(code);
    if (d.frame_id != (expected_frame_id & kMarkerFrameIdMask)) return false;
    return marker_ms_diff(d.qpc_ms, expected_ms & kMarkerMsMask) <= window_ms;
}

// RGBA8 打包（小端字节序），供一个像素的 marker patch 写入/读回。
struct MarkerRGBA8 { uint8_t r, g, b, a; };

inline MarkerRGBA8 marker_to_rgba(uint32_t code) {
    return MarkerRGBA8{ static_cast<uint8_t>(code),
                        static_cast<uint8_t>(code >> 8),
                        static_cast<uint8_t>(code >> 16),
                        static_cast<uint8_t>(code >> 24) };
}
inline uint32_t marker_from_rgba(const MarkerRGBA8& p) {
    return static_cast<uint32_t>(p.r) |
           (static_cast<uint32_t>(p.g) << 8) |
           (static_cast<uint32_t>(p.b) << 16) |
           (static_cast<uint32_t>(p.a) << 24);
}

}  // namespace mgpu::fg
