// ============================================================================
//  mgpu_xessmfg / transport / xm_layout.h
//
//  **16 槽共享映射的布局规划**（P2-9）：把 stream_plan 的容量结果翻译成
//  `XmControl.streams[]` 需要的 offset / slot_size / slot_w/h / slots。
//
//  规则（与 12.2.2/12.4 一致）：
//   · 控制块之后是 `kDataStart`（64K 对齐），每条流从 64K 边界开始；
//   · MV/depth 用 `transport_slots`（=16）；UI/HUDless 各自短环；
//   · 内容尺寸可以不同（MV 100% / depth 150%），消费端按 needs_rebuild 重建；
//   · 流关闭 = slots=0、offset=0、slot_size=0（**绝不**在 offset 0 放置资源）。
// ============================================================================
#pragma once
#include <cstdint>

#include "mgpu/transport/stream_plan.h"
#include "mgpu/transport/xm_protocol.h"

namespace mgpu::fg::xm {

struct StreamLayout {
    bool     enabled   = false;
    bool     codec     = false;
    uint32_t content_w = 0, content_h = 0;
    uint32_t slot_w    = 0, slot_h = 0;
    uint32_t slots     = 0;
    uint64_t offset    = 0;
    uint64_t slot_bytes = 0;   // 单槽（64K 对齐）
};

struct Layout {
    StreamLayout streams[kMaxStreams];
    uint64_t total_bytes = 0;
    uint32_t render_w = 0, render_h = 0;
    bool ok = false;
    bool needs_rebuild = false;
    const char* error = "";
};

struct LayoutRequest {
    uint32_t transport_slots = kMaxSlots;   // 16
    uint32_t ui_slots        = 4;
    uint32_t mv_percent      = 100;
    uint32_t depth_percent   = 100;
    bool     ui_patch        = false;
    bool     hudless         = false;
    // ★ 2026-12-16：颜色流（协议=kSpStream）的 raw buffer 槽规划。
    bool     colour_enabled  = false;
    uint32_t colour_slots    = 16;
    bool     codec_depth     = false;
    uint64_t budget_bytes    = 0;           // 0 = 不检查（producer 额外加 header）
};

inline Layout plan_layout(uint32_t render_w, uint32_t render_h, const LayoutRequest& r) {
    Layout out;
    out.render_w = render_w;
    out.render_h = render_h;

    RingRequest rr{};
    rr.transport_slots = (r.transport_slots != 0u) ? r.transport_slots : kMaxSlots;
    rr.ui_slots = r.ui_slots;
    rr.hudless_slots = 0;
    rr.mv_percent = r.mv_percent;
    rr.depth_percent = r.depth_percent;
    rr.ui_enabled = r.ui_patch;
    rr.hudless_enabled = r.hudless;
    rr.colour_enabled = r.colour_enabled;
    rr.colour_slots = (r.colour_slots != 0u) ? r.colour_slots : 16u;
    rr.codec_depth = r.codec_depth;
    rr.budget_bytes = r.budget_bytes;

    const RingPlan p = plan_ring(render_w, render_h, rr);
    if (!p.ok) {
        out.ok = false;
        out.error = p.error;
        return out;
    }
    out.needs_rebuild = p.needs_rebuild;

    constexpr uint32_t kMap[kMaxStreams] = { kPlanMv, kPlanDepth, kPlanUi, kPlanColour };
    uint64_t cursor = kDataStart;
    for (uint32_t s = 0; s < kMaxStreams; ++s) {
        const StreamPlanEntry& e = p.streams[kMap[s]];
        StreamLayout& L = out.streams[s];
        L.enabled = e.enabled && e.slots != 0u;
        if (!L.enabled) { continue; }      // 关闭的流保持 offset=0/slots=0
        L.codec      = e.codec;
        L.content_w  = e.content_w;
        L.content_h  = e.content_h;
        L.slot_w     = e.slot_w;
        L.slot_h     = e.slot_h;
        L.slots      = e.slots;
        L.slot_bytes = align64k(e.slot_bytes);
        cursor       = align64k(cursor);
        L.offset     = cursor;
        cursor      += L.slot_bytes * static_cast<uint64_t>(L.slots);
    }
    out.total_bytes = cursor;
    out.ok = true;
    return out;
}

}  // namespace mgpu::fg::xm
