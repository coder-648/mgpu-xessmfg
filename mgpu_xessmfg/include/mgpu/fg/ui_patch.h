// ============================================================================
//  mgpu_xessmfg / fg / ui_patch.h
//
//  **UI 支撑域 patch（自有实现）**：验证版 v34 的“只传 UI 覆盖处的干净场景”规则。
//    present = base*(1-a) + ui*a
//    mask    = |present - hudless| > 阈值（逐通道）
//    patch   = hudless（仅 mask 内），R10G10B10A2 打包，alpha=1 表示“有 patch”
//    H'      = patch.a>0.5 ? patch.rgb : present
//
//  另外提供 UI 稀疏码流的 occupancy 推导：codec 的 tile header（mode 3 = 空 tile）
//  直接就是“这块没有任何 UI/不需要处理”的标记，避免再扫全图。
//
//  纯数学/纯逻辑，无 D3D 依赖，可 Linux 单测。
// ============================================================================
#pragma once
#include <cstdint>
#include <cmath>
#include <vector>
#include <algorithm>

namespace mgpu::fg {

struct PatchConfig {
    float threshold = 0.004f;     // ~1/255，线性或显示参考空间由调用方保证一致
    bool  display_referred = false;   // 与 kHudlessFlagDisplayReferred 对应
};

struct PatchStats {
    uint32_t pixels = 0;
    uint32_t masked = 0;
    uint64_t bytes  = 0;          // 仅 patch 像素的码流/打包字节（估算）
};

// R10G10B10A2 打包（UNORM，a=1 表示 "this pixel has patch"）。
inline uint32_t ui_patch_pack(float r, float g, float b, bool has) {
    auto q = [](float v) -> uint32_t {
        v = std::max(0.0f, std::min(v, 1.0f));
        return static_cast<uint32_t>(std::lround(v * 1023.0f));
    };
    const uint32_t R = q(r), G = q(g), B = q(b);
    const uint32_t A = has ? 3u : 0u;
    return (A << 30) | (B << 20) | (G << 10) | R;
}

inline void ui_patch_unpack(uint32_t p, float& r, float& g, float& b, bool& has) {
    r = static_cast<float>(p & 1023u) / 1023.0f;
    g = static_cast<float>((p >> 10) & 1023u) / 1023.0f;
    b = static_cast<float>((p >> 20) & 1023u) / 1023.0f;
    has = (((p >> 30) & 3u) >= 2u);      // a>0.5（2/3 也按 has 处理，编码端只用 0/3）
}

// 逐像素判定是否需要 patch。present/hudless 是 w*h*3 的 float（同一色彩空间）。
inline bool ui_patch_needs(const float* present, const float* hudless, float threshold) {
    return std::fabs(present[0] - hudless[0]) > threshold ||
           std::fabs(present[1] - hudless[1]) > threshold ||
           std::fabs(present[2] - hudless[2]) > threshold;
}

// 生成支撑域 patch（w*h 个 packed u32）。out 必须由调用方分配。
// 返回统计（masked 像素数）。空 mask 的像素写 a=0（消费端据此使用 present）。
inline PatchStats ui_patch_build(const float* present, const float* hudless,
                                 uint32_t w, uint32_t h, const PatchConfig& cfg,
                                 uint32_t* out_packed) {
    PatchStats s;
    s.pixels = w * h;
    for (uint32_t y = 0; y < h; ++y) {
        for (uint32_t x = 0; x < w; ++x) {
            const size_t i = static_cast<size_t>(y) * w + x;
            const float* p = present + i * 3;
            const float* u = hudless + i * 3;
            const bool has = ui_patch_needs(p, u, cfg.threshold);
            if (has) {
                ++s.masked;
                out_packed[i] = ui_patch_pack(u[0], u[1], u[2], true);
                s.bytes += 4;
            } else {
                out_packed[i] = 0u;      // a=0, rgb=0
            }
        }
    }
    return s;
}

// H' = patch.a>0.5 ? patch.rgb : present。输出 w*h*3 float。
inline void ui_patch_compose(const float* present, const uint32_t* packed,
                             uint32_t w, uint32_t h, float* out_rgb) {
    for (uint32_t y = 0; y < h; ++y) {
        for (uint32_t x = 0; x < w; ++x) {
            const size_t i = static_cast<size_t>(y) * w + x;
            float r = 0.0f, g = 0.0f, b = 0.0f;
            bool has = false;
            ui_patch_unpack(packed[i], r, g, b, has);
            out_rgb[i * 3 + 0] = has ? r : present[i * 3 + 0];
            out_rgb[i * 3 + 1] = has ? g : present[i * 3 + 1];
            out_rgb[i * 3 + 2] = has ? b : present[i * 3 + 2];
        }
    }
}

// ---------------------------------------------------------------- occupancy
// codec tile header 的 mode 位（bits6..7）为 3 = 空 tile（见 lossless_codec.h）。
inline bool ui_tile_empty_from_header(uint32_t header) {
    return ((header >> 6) & 0x3u) == 3u;
}

// 由每 tile 的 header 字（264 字槽的第一个字）推导 occupancy：
//   occ[t] = 1 表示该 32x8 tile 非空（可能需要 unblend / 参与 patch）。
inline std::vector<uint8_t> ui_tile_occupancy(const uint32_t* tile_headers, uint32_t tiles) {
    std::vector<uint8_t> occ(tiles, 0);
    if (tile_headers == nullptr) { return occ; }
    for (uint32_t t = 0; t < tiles; ++t) {
        occ[t] = ui_tile_empty_from_header(tile_headers[t]) ? 0u : 1u;
    }
    return occ;
}

// 像素 → tile 下标（32x8 tile，行优先）。
inline uint32_t ui_tile_index(uint32_t px, uint32_t py,
                              uint32_t width, uint32_t height) {
    (void)height;
    const uint32_t tx = px / 32u;
    const uint32_t ty = py / 8u;
    const uint32_t tx_count = (width + 31u) / 32u;
    return ty * tx_count + tx;
}

}  // namespace mgpu::fg
