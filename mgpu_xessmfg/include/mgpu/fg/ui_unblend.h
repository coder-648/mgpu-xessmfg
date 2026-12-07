// ============================================================================
//  mgpu_xessmfg / fg / ui_unblend.h
//
//  HUDless 重建 + UI 合成（干净重写，参考 dynamic_frame/085_ui_unblend 的数学）：
//    present = base * (1 - a) + ui_rgb * a          （直通 alpha 合成）
//    base    = (present - ui_rgb * a) / (1 - a)     （反解 HUDless）
//  并在插帧之后把 UI 用同样的 alpha 合成回去（overlay），保证 HUD 清晰、不被插帧糊掉。
//  纯数学，可离线单测；GPU 侧着色器与之等价。
// ============================================================================
#pragma once
#include <cstdint>
#include <algorithm>

namespace mgpu::fg {

struct Rgba {
    float r = 0.0f, g = 0.0f, b = 0.0f, a = 0.0f;
};

struct Rgb {
    float r = 0.0f, g = 0.0f, b = 0.0f;
};

// UI 覆盖度判定：低于 epsilon 视为“没有 UI”，避免把噪声放大成 base 误差。
inline bool ui_supported(const Rgba& ui, float eps = 1.0f / 255.0f) {
    return ui.a > eps;
}

// 由 present 与 UI 反解 HUDless base。alpha 接近 1（UI 完全不透明）时该像素无 base 信息，
// 返回 false 并要求调用方保留上一帧/邻域值（验证版用 occupancy + 邻域填充）。
inline bool unblend_ui(const Rgb& present, const Rgba& ui, Rgb& out_base,
                       float eps = 1.0f / 255.0f) {
    if (!ui_supported(ui, eps)) { out_base = present; return true; }
    const float inv = 1.0f - ui.a;
    if (inv < eps) { return false; }                       // 全不透明：无 base
    out_base.r = std::max(0.0f, (present.r - ui.r * ui.a) / inv);
    out_base.g = std::max(0.0f, (present.g - ui.g * ui.a) / inv);
    out_base.b = std::max(0.0f, (present.b - ui.b * ui.a) / inv);
    return true;
}

// 插帧之后把 UI 合成回去（HUD 保持清晰、不参与时间插值）。
inline Rgb overlay_ui(const Rgb& base, const Rgba& ui) {
    const float a = std::max(0.0f, std::min(ui.a, 1.0f));
    return Rgb{ base.r * (1.0f - a) + ui.r * a,
                base.g * (1.0f - a) + ui.g * a,
                base.b * (1.0f - a) + ui.b * a };
}

// 4x4 邻域填充：给“全不透明 UI 像素”补一个可用的 base（验证版的 occupancy 思路）。
inline void fill_unsupported(Rgb* base, uint8_t* valid, uint32_t w, uint32_t h) {
    for (int pass = 0; pass < 2; ++pass) {
        for (uint32_t y = 0; y < h; ++y) {
            for (uint32_t x = 0; x < w; ++x) {
                const uint32_t i = y * w + x;
                if (valid[i]) { continue; }
                float r = 0.0f, g = 0.0f, b = 0.0f; int n = 0;
                const int dx[4] = { -1, 1, 0, 0 }, dy[4] = { 0, 0, -1, 1 };
                for (int k = 0; k < 4; ++k) {
                    const int nx = static_cast<int>(x) + dx[k], ny = static_cast<int>(y) + dy[k];
                    if (nx < 0 || ny < 0 || nx >= static_cast<int>(w) || ny >= static_cast<int>(h)) { continue; }
                    const uint32_t j = static_cast<uint32_t>(ny) * w + static_cast<uint32_t>(nx);
                    if (!valid[j]) { continue; }
                    r += base[j].r; g += base[j].g; b += base[j].b; ++n;
                }
                if (n > 0) {
                    base[i] = Rgb{ r / n, g / n, b / n };
                    valid[i] = 1;
                }
            }
        }
    }
}

}  // namespace mgpu::fg
