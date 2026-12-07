// ============================================================================
//  mgpu_xessmfg / src / frame_ring.cpp
// ============================================================================
#include "mgpu/transport/frame_ring.h"
#include <cstdint>

namespace mgpu::fg {

FrameRing::FrameRing(uint32_t slots) : s_(slots ? slots : 1u) {}

int FrameRing::publish(uint32_t frame_id, uint64_t qpc_ms, bool* dropped) {
    if (dropped) *dropped = false;
    if (s_.empty()) { if (dropped) *dropped = true; return -1; }

    int free_idx = -1;
    int safe_idx = -1;
    uint64_t safe_seq = UINT64_MAX;

    for (uint32_t i = 0; i < s_.size(); ++i) {
        if (!s_[i].valid) { free_idx = static_cast<int>(i); break; }
        // 已 ack 的槽：消费者不会再读，可安全覆盖（取最旧的 acked 槽）
        if (s_[i].seq <= acked_ && s_[i].seq < safe_seq) {
            safe_seq = s_[i].seq;
            safe_idx = static_cast<int>(i);
        }
    }

    int idx = free_idx;
    if (idx < 0) {
        if (safe_idx >= 0) {
            idx = safe_idx;
        } else {
            // 环满且无可安全复用的槽：跳过这一帧（不推进 seq），由上层计数/等待 ack。
            if (dropped) *dropped = true;
            return -1;
        }
    }

    const uint64_t seq = next_seq_++;
    s_[static_cast<size_t>(idx)] = RingSlot{true, seq, frame_id, qpc_ms};
    return idx;
}

PairHit FrameRing::pair(const PairQuery& q) const {
    PairHit h;
    if (q.frame_id == 0u) { h.kind = PairKind::Unreadable; return h; }

    const uint32_t want = q.frame_id & kFrameIdMask;
    int best = -1;
    uint64_t best_d = UINT64_MAX;
    int count = 0;

    for (uint32_t i = 0; i < s_.size(); ++i) {
        const RingSlot& sl = s_[i];
        if (!sl.valid) continue;
        if ((sl.frame_id & kFrameIdMask) != want) continue;
        const uint64_t d = (sl.qpc_ms > q.qpc_ms) ? (sl.qpc_ms - q.qpc_ms)
                                                  : (q.qpc_ms - sl.qpc_ms);
        if (d > q.window_ms) continue;
        ++count;
        if (d < best_d) { best_d = d; best = static_cast<int>(i); }
    }

    if (best < 0) { h.kind = PairKind::NoSlot; return h; }

    h.slot = best;
    h.seq  = s_[static_cast<size_t>(best)].seq;
    if (q.last_seq != 0u && h.seq == q.last_seq) {
        h.kind = PairKind::Duplicate;
    } else if (count > 1) {
        h.kind = PairKind::Ambiguous;   // 仍返回最近的 slot，供上层决定用/弃
    } else {
        h.kind = PairKind::Exact;
    }
    return h;
}

void FrameRing::ack(uint64_t seq) {
    if (seq > acked_) acked_ = seq;
}

}  // namespace mgpu::fg
