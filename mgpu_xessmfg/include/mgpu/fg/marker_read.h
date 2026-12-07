// ============================================================================
//  mgpu_xessmfg / fg / marker_read.h
//
//  **marker 读回与修复**（P3-6 纯逻辑）：颜色帧 4×4 的 code 可能被驱动转换/缩放
//  破坏个别像素（尤其 HDR10 的 10-bit 量化），所以不读单像素，而是**多数票**：
//    · 统计 16 个像素里出现次数最多的非零 code；
//    · 票数 ≥ 4 认为是同一帧（否则返回 ok=false，交给配对失败路径 → 1X）；
//    · 记录是否发生过修复（votes < 16）供指标使用。
//  运行时读回在 WgcCapture（D3D11 staging），这里只做纯计算。
// ============================================================================
#pragma once
#include <cstdint>

#include "mgpu/proto/marker.h"

namespace mgpu::fg {

struct MarkerReadResult {
    uint32_t frame_id = 0;
    uint32_t qpc_ms   = 0;
    uint32_t votes    = 0;      // 最强候选的票数（<=16）
    uint32_t repaired = 0;      // 16 - votes（被忽略/修复的像素数）
    bool     ok       = false;
};

inline MarkerReadResult marker_read_block(const uint32_t codes[16]) {
    MarkerReadResult r;
    if (codes == nullptr) { return r; }
    uint32_t best = 0u, best_n = 0u;
    for (uint32_t i = 0; i < 16u; ++i) {
        const uint32_t c = codes[i];
        if (c == 0u) { continue; }
        uint32_t n = 0u;
        for (uint32_t j = 0; j < 16u; ++j) { if (codes[j] == c) { ++n; } }
        if (n > best_n) { best_n = n; best = c; }
    }
    r.votes = best_n;
    r.repaired = 16u - best_n;
    if (best_n >= 4u) {
        const MarkerId id = marker_decode(best);
        r.frame_id = id.frame_id;
        r.qpc_ms = id.qpc_ms;
        r.ok = true;
    }
    return r;
}

}  // namespace mgpu::fg
