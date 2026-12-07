// ============================================================================
//  mgpu_xessmfg / fg / optical_flow.h
//
//  光流降级（干净重写，参考 dynamic_frame/080_warp_upsample 的“低置信度局部搜索”）：
//    标题的 MV 不可用（MV_SUSPECT / 无 MV）时，消费者自己从前一帧颜色算一张
//    1/8 分辨率的块匹配光流场，转成 XeFG 需要的像素位移与 MV 缩放。
//  这里给出 CPU 参考实现（与 GPU 着色器同构），可离线单测。
// ============================================================================
#pragma once
#include <cstdint>
#include <vector>
#include <cstdlib>
#include <algorithm>

namespace mgpu::fg {

struct FlowField {
    uint32_t w = 0, h = 0;                 // 光流网格尺寸（= 输入尺寸 / downsample）
    std::vector<int16_t> dx, dy;           // 每个网格的像素位移（输入分辨率下的像素）
    std::vector<uint8_t> conf;             // 0..255，匹配置信度
};

// 亮度抽取（BT.709 权重）+ 1/8 均值下采样。luma 为 src 分辨率。
inline std::vector<uint8_t> luma_downsample(const uint8_t* luma, uint32_t w, uint32_t h,
                                            uint32_t ds, uint32_t& out_w, uint32_t& out_h) {
    out_w = std::max(1u, w / ds);
    out_h = std::max(1u, h / ds);
    std::vector<uint8_t> out(static_cast<size_t>(out_w) * out_h, 0);
    for (uint32_t y = 0; y < out_h; ++y) {
        for (uint32_t x = 0; x < out_w; ++x) {
            uint32_t sum = 0, n = 0;
            for (uint32_t sy = 0; sy < ds; ++sy) {
                const uint32_t py = y * ds + sy;
                if (py >= h) { break; }
                const uint8_t* row = luma + static_cast<size_t>(py) * w;
                for (uint32_t sx = 0; sx < ds; ++sx) {
                    const uint32_t px = x * ds + sx;
                    if (px >= w) { break; }
                    sum += row[px]; ++n;
                }
            }
            out[static_cast<size_t>(y) * out_w + x] = static_cast<uint8_t>(n ? sum / n : 0);
        }
    }
    return out;
}

inline uint32_t sad_block(const uint8_t* a, uint32_t aw, const uint8_t* b, uint32_t bw,
                          int ax, int ay, int bx, int by, int block) {
    uint32_t sad = 0;
    for (int y = 0; y < block; ++y) {
        const uint8_t* ra = a + static_cast<size_t>(ay + y) * aw + ax;
        const uint8_t* rb = b + static_cast<size_t>(by + y) * bw + bx;
        for (int x = 0; x < block; ++x) { sad += static_cast<uint32_t>(std::abs(int(ra[x]) - int(rb[x]))); }
    }
    return sad;
}

// cur/prev：同尺寸亮度图（通常是已下采样的网格图）。block：网格内块边长（像素）。
// radius：搜索半径（像素）。输出位移换算到输入分辨率的像素（乘 ds）。
inline FlowField compute_flow(const uint8_t* prev, const uint8_t* cur, uint32_t w, uint32_t h,
                              uint32_t ds, int block = 8, int radius = 2) {
    FlowField f;
    f.w = std::max(1u, w / static_cast<uint32_t>(block));
    f.h = std::max(1u, h / static_cast<uint32_t>(block));
    f.dx.assign(static_cast<size_t>(f.w) * f.h, 0);
    f.dy.assign(static_cast<size_t>(f.w) * f.h, 0);
    f.conf.assign(static_cast<size_t>(f.w) * f.h, 0);
    for (uint32_t by = 0; by < f.h; ++by) {
        for (uint32_t bx = 0; bx < f.w; ++bx) {
            const int ox = static_cast<int>(bx) * block;
            const int oy = static_cast<int>(by) * block;
            uint32_t best = 0xFFFFFFFFu, second = 0xFFFFFFFFu;
            int bdx = 0, bdy = 0;
            for (int dy = -radius; dy <= radius; ++dy) {
                for (int dx = -radius; dx <= radius; ++dx) {
                    const int sx = ox + dx, sy = oy + dy;
                    if (sx < 0 || sy < 0 || sx + block > static_cast<int>(w) ||
                        sy + block > static_cast<int>(h)) { continue; }
                    const uint32_t cost = sad_block(prev, w, cur, w, ox, oy, sx, sy, block);
                    if (cost < best) { second = best; best = cost; bdx = dx; bdy = dy; }
                    else if (cost < second) { second = cost; }
                }
            }
            const size_t i = static_cast<size_t>(by) * f.w + bx;
            f.dx[i] = static_cast<int16_t>(bdx * static_cast<int>(ds));
            f.dy[i] = static_cast<int16_t>(bdy * static_cast<int>(ds));
            // 置信度：best 与次优的差距越大越可信（与验证版 warp conf 同思路）。
            if (best == 0) { f.conf[i] = 255; }
            else if (second == 0xFFFFFFFFu) { f.conf[i] = 0; }
            else {
                const double rel = double(second - best) / double(second);
                f.conf[i] = static_cast<uint8_t>(std::min(1.0, std::max(0.0, rel)) * 255.0);
            }
        }
    }
    return f;
}

// 像素位移 -> XeFG 的 motionVectorScale（UV 单位/像素）。XeFG 的 MV 采样是
// “UV 偏移 = MV * scale”，故 scale = 1/width（x）、1/height（y）时 MV 以像素计。
inline void flow_mv_scale(uint32_t width, uint32_t height, float& sx, float& sy) {
    sx = (width != 0) ? (1.0f / static_cast<float>(width)) : 0.0f;
    sy = (height != 0) ? (1.0f / static_cast<float>(height)) : 0.0f;
}

}  // namespace mgpu::fg
