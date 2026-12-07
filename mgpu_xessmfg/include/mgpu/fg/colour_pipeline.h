// ============================================================================
//  mgpu_xessmfg / fg / colour_pipeline.h
//
//  颜色处理链路（干净重写，参考 dynamic_frame 的 colour sink / convert 设计）：
//    WGC 给到的是 SDR BGRA8（也是大部分标题的实际内容），XeFG 期望的颜色输入是
//    scRGB 线性（R16G16B16A16_FLOAT）或 HDR10 PQ（R10G10B10A2_UNORM）。
//    这一层负责：色彩空间判定、逐像素转换（CPU 参考实现 = 着色器的等价逻辑）、
//    以及“传输格式选择”。纯逻辑，可离线单测。
// ============================================================================
#pragma once
#include <cstdint>
#include <cmath>
#include <algorithm>

namespace mgpu::fg {

enum class ColourSpace : uint32_t {
    SrgbSdr = 0,   // SDR，sRGB 编码
    ScRgbLinear,   // scRGB（线性，1.0 = 80 nits 参考白）
    Hdr10Pq,       // HDR10，PQ 编码
};

enum class TransportFormat : uint32_t {
    Rgba16f = 0,   // R16G16B16A16_FLOAT（scRGB 线性）
    R10g10b10a2,   // R10G10B10A2_UNORM（PQ）
};

inline TransportFormat pick_transport_format(ColourSpace s) {
    return (s == ColourSpace::Hdr10Pq) ? TransportFormat::R10g10b10a2
                                       : TransportFormat::Rgba16f;
}

// ---- 传递函数 -------------------------------------------------------------
inline float srgb_to_linear(float c) {
    if (c <= 0.04045f) { return c / 12.92f; }
    return std::pow((c + 0.055f) / 1.055f, 2.4f);
}

inline float linear_to_srgb(float c) {
    if (c <= 0.0031308f) { return c * 12.92f; }
    return 1.055f * std::pow(c, 1.0f / 2.4f) - 0.055f;
}

// SMPTE ST 2084 (PQ)。输入线性亮度归一化到 [0,1]（1.0 = 10000 nits）。
inline float linear_to_pq(float v) {
    const float m1 = 0.1593017578125f, m2 = 78.84375f;
    const float c1 = 0.8359375f, c2 = 18.8515625f, c3 = 18.6875f;
    const float vp = std::pow(std::max(v, 0.0f), m1);
    return std::pow((c1 + c2 * vp) / (1.0f + c3 * vp), m2);
}

inline float pq_to_linear(float e) {
    const float m1 = 0.1593017578125f, m2 = 78.84375f;
    const float c1 = 0.8359375f, c2 = 18.8515625f, c3 = 18.6875f;
    const float ep = std::pow(std::max(e, 0.0f), 1.0f / m2);
    const float num = std::max(ep - c1, 0.0f);
    const float den = c2 - c3 * ep;
    return (den > 0.0f) ? std::pow(num / den, 1.0f / m1) : 0.0f;
}

// ---- 颜色源描述（WGC 帧） -------------------------------------------------
struct Bgra8View {
    const uint8_t* data = nullptr;
    uint32_t width = 0;
    uint32_t height = 0;
    uint32_t row_pitch = 0;   // 字节
    bool is_srgb_encoded = true;
};

// CPU 参考：BGRA8 -> scRGB 线性 float4（RGBA 顺序，A 透传）。着色器做同一件事。
inline void convert_bgra8_to_linear(const Bgra8View& src, float* dst_rgba) {
    for (uint32_t y = 0; y < src.height; ++y) {
        const uint8_t* row = src.data + static_cast<size_t>(y) * src.row_pitch;
        float* out = dst_rgba + static_cast<size_t>(y) * src.width * 4u;
        for (uint32_t x = 0; x < src.width; ++x) {
            const uint8_t b = row[x * 4 + 0], g = row[x * 4 + 1],
                          r = row[x * 4 + 2], a = row[x * 4 + 3];
            const float fr = r / 255.0f, fg = g / 255.0f, fb = b / 255.0f;
            out[x * 4 + 0] = src.is_srgb_encoded ? srgb_to_linear(fr) : fr;
            out[x * 4 + 1] = src.is_srgb_encoded ? srgb_to_linear(fg) : fg;
            out[x * 4 + 2] = src.is_srgb_encoded ? srgb_to_linear(fb) : fb;
            out[x * 4 + 3] = a / 255.0f;
        }
    }
}

// CPU 参考：线性 float4 -> PQ 的 R10G10B10A2 打包（供 HDR10 路线使用/验证）。
inline uint32_t pack_r10g10b10a2(ColourSpace space, float r, float g, float b, float a) {
    auto enc = [&](float v) -> uint32_t {
        float e = v;
        if (space == ColourSpace::Hdr10Pq) { e = linear_to_pq(v); }
        else if (space == ColourSpace::SrgbSdr) { e = linear_to_srgb(std::max(0.0f, std::min(v, 1.0f))); }
        // ScRgbLinear：线性值直接量化，不做传递函数。
        return static_cast<uint32_t>(std::lround(std::max(0.0f, std::min(e, 1.0f)) * 1023.0f));
    };
    const uint32_t R = enc(r), G = enc(g), B = enc(b);
    const uint32_t A = static_cast<uint32_t>(std::lround(std::max(0.0f, std::min(a, 1.0f)) * 3.0f));
    return (A << 30) | (B << 20) | (G << 10) | R;
}

}  // namespace mgpu::fg
