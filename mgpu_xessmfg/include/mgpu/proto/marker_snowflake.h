// ============================================================================
//  mgpu_xessmfg / proto / marker_snowflake.h
//
//  ★★ 2026-12-12 **一比一照抄 lock_frame**（`include/mgpu_shared.h:295-396` +
//  `faker_fg/shaders/marker.hlsl` + `faker_fg/passes.cpp:pass_marker_*`）。
//
//  与旧的 4×4/单字节方案相比，这是**正确的时空码**：
//    · 4 个角，每角一个 **6×6** 块，边距 = 帧尺寸/32（4px 对齐）⇒ 与分辨率无关；
//    · 每块 3×3 个 **2×2px** 单元格 = 8 个数据位 + 1 个参考格
//      （参考格在 8 位全 1 时取黑，保证块内**一定**黑白两电平，可阈值化）；
//    · 32 位码 = payload24(`seq12 | ms12<<12`) + **CRC-8**(poly 0x07)；
//    · 每角存 1 字节，写入前 **XOR 0x5A**（避免全零字节画成实心块）；
//    · 盖章用**一次全屏图形 pass**（PS 自己算四角位置、discard 其余），
//      只写 RGB 保留 alpha ⇒ **与颜色格式无关**（含 R16G16B16A16_FLOAT）。
//
//  lock_frame 的实测教训（`backend_xefg.cpp:770-772`）：四角各画一次只有第一角生效，
//  必须一次全屏 draw 由 PS 内部放置四个块。
// ============================================================================
#pragma once
#include <cstdint>

namespace mgpu::fg::snow {

inline constexpr uint32_t kMarkerSide      = 6u;    // 每块边长（px）
inline constexpr uint32_t kMarkerCorners   = 4u;
inline constexpr uint32_t kMarkerCellPx    = 2u;
inline constexpr uint32_t kMarkerCells     = kMarkerSide / kMarkerCellPx;   // 3
inline constexpr uint32_t kMarkerBits      = 8u;    // 每块数据位
inline constexpr uint32_t kMarkerSeqBits   = 12u;
inline constexpr uint32_t kMarkerMsBits    = 12u;   // 12 位毫秒（4096ms 回绕）
inline constexpr uint32_t kMarkerMargin    = 32u;   // 边距 = 帧尺寸/32
inline constexpr uint32_t kMarkerXor       = 0x5Au;

// i = 0 左上, 1 右上, 2 左下, 3 右下
inline void marker_corner(uint32_t i, uint32_t w, uint32_t h, uint32_t* x, uint32_t* y) {
    const bool right  = (i & 1u) != 0u;
    const bool bottom = (i & 2u) != 0u;
    const uint32_t mx = (w / kMarkerMargin) & ~3u;
    const uint32_t my = (h / kMarkerMargin) & ~3u;
    if (x != nullptr) { *x = right ? (w - mx - kMarkerSide) : mx; }
    if (y != nullptr) { *y = bottom ? (h - my - kMarkerSide) : my; }
}

// payload24 = seq12 | (ms12 << 12)
inline uint32_t payload_from(uint32_t seq, uint32_t ms) {
    return (seq & 0xFFFu) | ((ms & 0xFFFu) << kMarkerSeqBits);
}
inline uint32_t seq_from_payload(uint32_t payload) { return payload & 0xFFFu; }
inline uint32_t ms_from_payload(uint32_t payload) { return (payload >> kMarkerSeqBits) & 0xFFFu; }

// CRC-8（poly 0x07，MSB-first）
inline uint8_t crc8(uint32_t payload24) {
    uint32_t v = (payload24 & 0xFFFFFFu) << 8;
    uint8_t crc = 0u;
    for (int i = 0; i < 32; ++i) {
        const uint8_t bit = static_cast<uint8_t>(((v >> 31) & 1u) ^ (crc >> 7));
        crc = static_cast<uint8_t>(crc << 1);
        if (bit != 0u) { crc ^= 0x07u; }
        v <<= 1;
    }
    return crc;
}

inline uint32_t code32(uint32_t seq, uint32_t ms) {
    const uint32_t payload = payload_from(seq, ms);
    return payload | (static_cast<uint32_t>(crc8(payload)) << 24);
}

inline bool code_valid(uint32_t code) {
    const uint32_t payload = code & 0xFFFFFFu;
    return crc8(payload) == static_cast<uint8_t>(code >> 24);
}

// 12 位毫秒环差（4096ms 回绕）
inline uint32_t ms12_distance(uint32_t a, uint32_t b) {
    const uint32_t d = (a > b) ? (a - b) : (b - a);
    return (d <= 2048u) ? d : (4096u - d);
}

}  // namespace mgpu::fg::snow
