// ============================================================================
//  mgpu_xessmfg / runtime / producer_pipeline.h
//
//  **生产者运行时编排层**（自有实现，平台无关、可离线单测）。
//  把 proto(marker/frame_desc) + ProducerLimiter + FrameRing + PresentId 组成
//  “每游戏帧一个基础帧”的发布流程；Windows 后端只负责 D3D 拷贝与 Present 钩子。
//
//  调用契约（在游戏的 Present 钩子里）：
//      auto wp = pp.plan(now_us, make_pace_view(dfsync), dfsync.presented_seq);
//      if (wp.wait) 等到 wp.wait_until_us;                 // 限帧器：两帧≥tick
//      auto fr = pp.publish(t, rw, rh, flags);             // 发布 + 盖 marker + present_id
//      // 后端：用 fr.marker_code 盖颜色帧；把 MV/depth 写进 ring 的 fr.slot；把 fr.present_id 交给 FG
//      // 消费者呈现后：pp.ack(fr.seq)
// ============================================================================
#pragma once
#include <cstdint>
#include "mgpu/core/contract.h"
#include "mgpu/proto/marker.h"
#include "mgpu/proto/present_id.h"
#include "mgpu/proto/frame_desc.h"
#include "mgpu/transport/frame_ring.h"
#include "mgpu/runtime/producer_limiter.h"
#include "mgpu/runtime/pace_view.h"

namespace mgpu::fg {

struct ProducerFrame {
    uint64_t present_id  = 0;
    uint32_t marker_code = 0;    // 盖到颜色帧的 32-bit marker
    uint32_t frame_id    = 0;    // 12-bit
    uint64_t qpc_ms      = 0;
    uint32_t render_w    = 0;
    uint32_t render_h    = 0;
    uint32_t flags       = 0;    // FrameFlags
    int      slot        = -1;   // ring 槽（后端在此写 MV/depth）
    uint64_t seq         = 0;    // 发布序号
    bool     published   = false;
};

class ProducerPipeline {
public:
    struct WaitPlan {
        bool     engage        = false;
        bool     wait          = false;
        uint64_t wait_until_us = 0;
    };

    explicit ProducerPipeline(uint32_t ring_slots = 16u,
                              LimiterConfig cfg = LimiterConfig{})
        : ring_(ring_slots), lim_(cfg) {}

    // 发布前：是否要等待（不发布、只算限帧）。
    WaitPlan plan(uint64_t now_us, const PaceView& pace, uint64_t presented_seq) {
        const auto st = lim_.on_frame(now_us, pace, presented_seq);
        return WaitPlan{ st.engage, st.wait, st.wait_until_us };
    }

    // 发布（在 t = max(now, wait_until) 调用）：分配 present_id、盖 marker、进环。
    ProducerFrame publish(uint64_t t_us, uint32_t render_w, uint32_t render_h, uint32_t flags) {
        ProducerFrame f;
        f.qpc_ms   = t_us / 1000ull;
        f.frame_id = next_fid_;
        f.render_w = render_w;
        f.render_h = render_h;
        f.flags    = flags;

        bool dropped = false;
        const int slot = ring_.publish(f.frame_id, f.qpc_ms, &dropped);
        if (dropped) { ++ring_drop_; return f; }   // published=false（无安全槽）

        lim_.commit(t_us);                          // 只在真正发布时推进限帧器
        f.present_id  = pids_.next();
        f.marker_code = marker_encode(MarkerId{ f.frame_id,
                                                static_cast<uint32_t>(f.qpc_ms & kMarkerMsMask) });
        f.slot      = slot;
        f.seq       = ring_.slot(slot).seq;
        f.published = true;

        uint32_t nf = f.frame_id + 1u;              // frame_id 循环，跳过 0（0=无标记）
        if (nf > kMarkerFrameIdMask) nf = 1u;
        next_fid_ = nf;
        return f;
    }

    // 消费者呈现后推进环水位（允许复用旧槽）。
    void ack(uint64_t seq) { ring_.ack(seq); }

    const FrameRing& ring() const { return ring_; }
    uint32_t ring_dropped()  const { return ring_drop_; }
    uint64_t next_present_id() const { return pids_.peek(); }

private:
    FrameRing          ring_;
    ProducerLimiter    lim_;
    PresentIdSequencer pids_;
    uint32_t           next_fid_  = 1u;   // 1..0xFFF
    uint32_t           ring_drop_ = 0u;
};

}  // namespace mgpu::fg
