// ============================================================================
//  mgpu_xessmfg / proto / frame_desc.h
//
//  自有实现：跨模块传递的**帧描述**（协议无关的最小信息集）。
//  transport / present / runtime / shim 之间共享，避免各自造临时结构。
// ============================================================================
#pragma once
#include <cstdint>

namespace mgpu::fg {

// 帧标志位（与本工程内部约定一致；非外部 ABI）。
enum FrameFlags : uint32_t {
    kFrameColourActive = 1u << 0,   // 这一帧带真实颜色（否则沿用上一帧）
    kFrameResetHistory = 1u << 1,   // 场景切换/瞬移：库需 resetHistory
    kFrameUiPresent    = 1u << 2,   // 该帧含 UI（供 UI 合成）
};

struct FrameDesc {
    uint64_t seq      = 0;   // 发布序号（单调）
    uint32_t frame_id = 0;   // marker 12-bit
    uint64_t qpc_ms   = 0;
    uint32_t render_w = 0;
    uint32_t render_h = 0;
    uint32_t flags    = 0;

    bool has(uint32_t f) const { return (flags & f) != 0; }
    void set(uint32_t f) { flags |= f; }
    void clear(uint32_t f) { flags &= ~f; }
};

}  // namespace mgpu::fg
