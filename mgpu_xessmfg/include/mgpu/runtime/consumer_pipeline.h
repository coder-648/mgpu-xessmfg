// ============================================================================
//  mgpu_xessmfg / runtime / consumer_pipeline.h
//
//  **消费者运行时编排层**（自有实现，平台无关、可离线单测）。
//  把 ConsumerControl(FSM/决策/写 pace) + 配对(FrameRing/marker) + ReadyQueue(满丢最旧)
//  + present 决策 串起来；Windows 后端只负责 WGC 抓取与 Present。
//
//  调用契约（消费者主循环）：
//    · WGC 每到达一帧颜色（已从 marker 解出 frame_id/qpc_ms）： on_capture(...)
//    · 每个 vblank： on_vblank(now_ms, vblank_ms, reuse_fill, hold)  -> 立即/等待/跳过
//    · 每个控制节拍： control_tick(input, dfsync)                    -> 推进 FSM 并写回 pace
// ============================================================================
#pragma once
#include <cstdint>
#include "mgpu/core/contract.h"
#include "mgpu/proto/marker.h"
#include "mgpu/transport/frame_ring.h"
#include "mgpu/transport/ready_queue.h"
#include "mgpu/present/present_policy.h"
#include "mgpu/runtime/consumer_control.h"
#include "mgpu_shared.h"

namespace mgpu::fg {

struct ConsumerStats {
    uint32_t captured = 0, presented = 0, reuse = 0, skip = 0, wait_floor = 0, ready_drop = 0;
    uint32_t exact = 0, ambig = 0, dup = 0, noslot = 0;
};

struct CaptureResult {
    PairKind kind       = PairKind::NoSlot;
    uint64_t seq        = 0;
    bool     enqueued   = false;
};

class ConsumerPipeline {
public:
    ConsumerPipeline(IPairSource& ring, ConsumerConfig cfg = ConsumerConfig{},
                     uint32_t ready_cap = 3u)
        : ring_(ring), ready_(ready_cap), control_(cfg), cfg_(cfg) {}

    // 一帧颜色到达：按 marker(frame_id/qpc) 回环配对；可用则入 ready（满丢最旧）。
    CaptureResult on_capture(uint32_t frame_id, uint64_t qpc_ms) {
        ++stats_.captured;
        const PairHit h = ring_.pair(PairQuery{frame_id, qpc_ms, last_presented_, kPairWindowMsDefault});
        CaptureResult r; r.kind = h.kind; r.seq = h.seq;
        switch (h.kind) {
            case PairKind::Exact:     ++stats_.exact;  break;
            case PairKind::Ambiguous: ++stats_.ambig;  break;
            case PairKind::Duplicate: ++stats_.dup;    break;
            default:                  ++stats_.noslot; break;
        }
        const bool usable = (h.kind == PairKind::Exact || h.kind == PairKind::Ambiguous ||
                             h.kind == PairKind::Duplicate);
        if (usable) {
            const uint32_t d0 = ready_.dropped();
            ready_.push(h.seq);
            if (ready_.dropped() > d0) ++stats_.ready_drop;
            r.enqueued = true;
        }
        return r;
    }

    // vblank 步进：返回呈现决策（Present/Skip/WaitUntil）。
    PresentDecision on_vblank(double now_ms, double vblank_ms,
                              bool reuse_fill = false, bool hold = false) {
        PresentInput in;
        in.now_ms          = now_ms;
        in.last_present_ms = last_present_ms_;
        in.vblank_ms       = vblank_ms;
        in.has_frame       = !ready_.empty();
        in.reuse_fill      = reuse_fill;
        in.hold            = hold;

        const PresentDecision d = decide_present(in);
        if (d.action == PresentAction::Present) {
            if (!ready_.empty()) {
                uint64_t seq = 0; ready_.pop(seq);
                ring_.ack(seq);          // 释放环槽
                last_presented_ = seq;
                ++stats_.presented;
            } else {
                ++stats_.reuse;          // 复用上一帧（hold/reuse_fill）
            }
            last_present_ms_ = now_ms;
        } else if (d.action == PresentAction::Skip) {
            ++stats_.skip;
        } else {
            ++stats_.wait_floor;         // 地板未到，等待
        }
        return d;
    }

    // 控制节拍：推进三态机；有变化则写回 pace。
    ConsumerTickOutput control_tick(const ConsumerTickInput& in, mgpu::DfSync& sync) {
        ConsumerTickOutput o = control_.tick(in);
        // I1：进入 MEASURE -> 清 ready（旧批不得参与本次测量）。
        // I5：换档 -> 一次整体 reset（清 ready、作废锚点；presented 由 ack 推进）。
        if (o.enter_measure || o.k_changed) {
            while (!ready_.empty()) { uint64_t s = 0; (void)ready_.pop(s); }
            last_present_ms_ = 0.0;
        }
        if (o.pace_dirty) control_.publish(sync);
        return o;
    }

    // 供 ConsumerRuntime：当 Presenter 决定“Presented”时，取出该帧并推进环水位。
    // （present 由 Presenter/IFgBackend 执行；这里只管队列与 ack。）
    bool take(uint64_t& seq) {
        if (!ready_.pop(seq)) return false;
        ring_.ack(seq);
        last_presented_ = seq;
        return true;
    }

    const ConsumerStats& stats() const { return stats_; }
    uint32_t ready_depth() const { return ready_.size(); }
    ConsumerControl& control() { return control_; }

private:
    IPairSource&          ring_;
    ReadyQueue<uint64_t>  ready_;
    ConsumerControl       control_;
    ConsumerConfig        cfg_;
    ConsumerStats         stats_;
    uint64_t last_presented_ = 0;
    double   last_present_ms_ = 0.0;
};

}  // namespace mgpu::fg
