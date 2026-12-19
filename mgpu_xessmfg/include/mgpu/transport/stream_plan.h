// ============================================================================
//  mgpu_xessmfg / transport / stream_plan.h
//
//  **共享环的容量/几何规划（纯函数）**：把“这一次要传什么、每槽多大、总共多大”
//  从散落常量变成一次计算。历史上的容量错误（32 槽 4K 预留 1.7 GB、UI 小环塞大流、
//  MV/depth 尺寸不一致被 XeFG 拒绝）都从这里杜绝。
//
//  规则（与 02_INVARIANTS / 12_SHARED 一致）：
//   · colour 不在环里（恒走 WGC），本规划不提供 colour 槽；
//   · MV 与 depth 的**内容尺寸必须相同**（XeFG 同 grid）；
//   · slot_w/h 是放置容量（>= 内容）；内容只在其左上角移动；
//   · 每条流各自 slots：MV/depth 用 TransportSlots，UI/HUDless 用短环；
//   · 总容量 = Σ align64k(slot_size) × slots，超过预算即失败（不静默截断）；
//   · codec 槽按 32x8 tile × 264 字的最坏字节数预留（与 lossless_codec.h 一致）。
// ============================================================================
#pragma once
#include <cstdint>
#include <array>

namespace mgpu::fg {

inline constexpr uint32_t kPlanStreams      = 4u;    // MV / depth / UI / HUDless(旧) 或 colour(新)
inline constexpr uint32_t kPlanMv           = 0u;
inline constexpr uint32_t kPlanDepth        = 1u;
inline constexpr uint32_t kPlanUi           = 2u;
inline constexpr uint32_t kPlanHudless      = 3u;    // legacy HUDless（已停用）
// ★ 2026-12-16：第 4 槽位改为 **colour** 流（raw buffer 槽；协议=kSpStream 时启用）。
inline constexpr uint32_t kPlanColour       = 3u;
inline constexpr uint32_t kPlanCodecTileW   = 32u;
inline constexpr uint32_t kPlanCodecTileH   = 8u;
inline constexpr uint32_t kPlanCodecWords   = 264u;  // 与 lossless_codec 的槽字一致

struct StreamRequest {
    bool     enabled   = false;
    uint32_t base_w    = 0;      // 缩放前的内容尺寸（通常 = render 尺寸）
    uint32_t base_h    = 0;
    uint32_t percent   = 100;    // 100..400；内容尺寸 = base * percent / 100
    uint32_t bpp       = 4;      // 纹理字节/像素（R16G16=4, R32=4, R10=4, RGBA16F=8）
    uint32_t slots     = 0;      // 0 = 用 defaults
    bool     codec     = false;  // 字节槽（无损码流）
    bool     align8    = true;   // 纹理 slot 尺寸按 8 对齐（行/列）
};

struct StreamPlanEntry {
    bool     enabled     = false;
    uint32_t content_w   = 0;
    uint32_t content_h   = 0;
    uint32_t slot_w      = 0;
    uint32_t slot_h      = 0;
    uint32_t slots       = 0;
    uint32_t bpp         = 0;
    bool     codec       = false;
    uint64_t slot_bytes  = 0;    // 单槽预留（64K 对齐前）
    uint64_t total_bytes = 0;    // 该流全部槽（64K 对齐后）
};

struct RingRequest {
    uint32_t transport_slots = 16;   // MV/depth
    uint32_t ui_slots        = 8;
    uint32_t hudless_slots   = 8;    // legacy（不再使用）
    uint32_t mv_percent      = 100;
    uint32_t depth_percent   = 150;
    bool     ui_enabled      = false;
    bool     hudless_enabled = false;   // legacy（与 colour 共用槽位；colour 优先）
    // ★ 2026-12-16：颜色流（协议=stream 时）的 raw buffer 槽规划。
    bool     colour_enabled  = false;
    uint32_t colour_slots    = 16;
    bool     codec_mv        = false;
    bool     codec_depth     = false;
    bool     require_same_content = false;   // 仅当消费端不做重建时才要求
    uint64_t budget_bytes    = 0;    // 0 = 不检查
};

struct RingPlan {
    std::array<StreamPlanEntry, kPlanStreams> streams{};
    uint64_t total_bytes = 0;
    bool     ok          = true;
    bool     needs_rebuild = false;   // MV/depth 内容尺寸不同 -> 消费端必须重建
    const char* error    = "";
};

inline uint64_t plan_align64k(uint64_t v) { return (v + 65535ull) & ~65535ull; }
inline uint32_t plan_align_up(uint32_t v, uint32_t a) {
    return (a == 0u) ? v : ((v + a - 1u) / a) * a;
}

inline uint32_t plan_scaled(uint32_t base, uint32_t percent) {
    if (percent < 100u) { percent = 100u; }
    if (percent > 400u) { percent = 400u; }
    return static_cast<uint32_t>((static_cast<uint64_t>(base) * percent + 99ull) / 100ull);
}

// 码流槽的最坏字节数（raw escape 上界：4 + 256*nw*4，nw=1 时 1028）。
// 与 lossless_codec.h::codec_slot_bytes 的 264 字/tile 保持一致；测试交叉校验。
inline uint64_t plan_codec_slot_bytes(uint32_t w, uint32_t h) {
    const uint64_t tx = (w + kPlanCodecTileW - 1u) / kPlanCodecTileW;
    const uint64_t ty = (h + kPlanCodecTileH - 1u) / kPlanCodecTileH;
    return tx * ty * kPlanCodecWords * 4ull;
}

inline StreamPlanEntry plan_one(const StreamRequest& r, uint32_t default_slots) {
    StreamPlanEntry e;
    e.enabled = r.enabled;
    if (!r.enabled) { return e; }
    e.bpp   = r.bpp;
    e.codec = r.codec;
    e.slots = (r.slots != 0u) ? r.slots : default_slots;
    e.content_w = plan_scaled(r.base_w, r.percent);
    e.content_h = plan_scaled(r.base_h, r.percent);
    if (e.content_w == 0u || e.content_h == 0u) {
        e.enabled = false;      // 空流 = 不占容量
        return e;
    }
    if (r.codec) {
        e.slot_w = e.content_w;
        e.slot_h = e.content_h;
        e.slot_bytes = plan_codec_slot_bytes(e.slot_w, e.slot_h);
    } else {
        e.slot_w = r.align8 ? plan_align_up(e.content_w, 8u) : e.content_w;
        e.slot_h = r.align8 ? plan_align_up(e.content_h, 8u) : e.content_h;
        e.slot_bytes = static_cast<uint64_t>(e.slot_w) * e.slot_h * e.bpp;
    }
    e.total_bytes = plan_align64k(e.slot_bytes) * e.slots;
    return e;
}

// 关键入口：所有几何/容量一次算清；非法输入返回 ok=false + error。
inline RingPlan plan_ring(uint32_t render_w, uint32_t render_h, const RingRequest& req) {
    RingPlan p;
    if (render_w < 16u || render_h < 16u) {
        p.ok = false; p.error = "render size too small"; return p;
    }

    StreamRequest mv{};
    mv.enabled = true; mv.base_w = render_w; mv.base_h = render_h;
    mv.percent = req.mv_percent; mv.bpp = 4; mv.slots = req.transport_slots;
    mv.codec = req.codec_mv;

    StreamRequest dp{};
    dp.enabled = true; dp.base_w = render_w; dp.base_h = render_h;
    dp.percent = req.depth_percent; dp.bpp = 4; dp.slots = req.transport_slots;
    dp.codec = req.codec_depth;

    StreamRequest ui{};
    ui.enabled = req.ui_enabled; ui.base_w = render_w; ui.base_h = render_h;
    ui.percent = 100; ui.bpp = 4; ui.slots = req.ui_slots;

    // ★ 2026-12-16：第 4 槽位 = colour 流（raw buffer，4B/px）；旧 HUDless 已停用。
    StreamRequest hud{};
    hud.enabled = req.colour_enabled || req.hudless_enabled;
    hud.base_w = render_w; hud.base_h = render_h;
    hud.percent = 100; hud.bpp = 4;
    hud.slots = req.colour_enabled ? req.colour_slots : req.hudless_slots;

    StreamPlanEntry e_mv = plan_one(mv, req.transport_slots);
    StreamPlanEntry e_dp = plan_one(dp, req.transport_slots);
    // XeFG 要求 MV/depth 同一个 grid：内容尺寸不同时消费端必须重建（vs 生产端 1:1）。
    p.needs_rebuild = (e_mv.content_w != e_dp.content_w || e_mv.content_h != e_dp.content_h);
    if (p.needs_rebuild && req.require_same_content) {
        p.ok = false;
        p.error = "mv/depth content size mismatch and rebuild not allowed";
        return p;
    }
    p.streams[kPlanMv]      = e_mv;
    p.streams[kPlanDepth]   = e_dp;
    p.streams[kPlanUi]      = plan_one(ui, req.ui_slots);
    p.streams[kPlanHudless] = plan_one(hud, req.hudless_slots);

    uint64_t total = 0;
    for (const auto& s : p.streams) { total += s.total_bytes; }
    p.total_bytes = total;
    if (req.budget_bytes != 0ull && total > req.budget_bytes) {
        p.ok = false;
        p.error = "ring plan exceeds budget";
    }
    return p;
}

}  // namespace mgpu::fg

