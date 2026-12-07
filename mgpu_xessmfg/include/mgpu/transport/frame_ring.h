// ============================================================================
//  mgpu_xessmfg / transport / frame_ring.h
//
//  MV/depth 发布环（纯逻辑，不含 GPU/共享内存；可在 Linux 单测）。
//  colour 恒走 WGC，环里只有 MV/depth；消费者用 marker 里的 frame_id(+qpc) 回环配对。
//
//  设计要点（旧仓 lock_pair_colour 的正确语义，去掉 GPU 依赖）：
//   · publish 优先用空槽；环满时只复用"已 ack 的安全槽"；无安全槽则跳过并计数（不推进 seq）。
//   · pair 按 12-bit frame_id + ±window_ms 找同帧；命中唯一=Exact，多条=Ambiguous（取最近），
//     与上一帧同 seq=Duplicate，找不到=NoSlot，frame_id==0=Unreadable。
// ============================================================================
#pragma once
#include <cstdint>
#include <vector>
#include "mgpu/transport/pair_source.h"

namespace mgpu::fg {

struct RingSlot {
    bool     valid    = false;
    uint64_t seq      = 0;    // 单调发布序号
    uint32_t frame_id = 0;    // marker 的 12-bit id
    uint64_t qpc_ms   = 0;
};

class FrameRing : public IPairSource {
public:
    explicit FrameRing(uint32_t slots = 16u);

    uint32_t slots() const { return static_cast<uint32_t>(s_.size()); }

    // 发布一个新 publication：成功返回槽下标；无安全槽返回 -1 且 *dropped=true（不推进 seq）。
    int publish(uint32_t frame_id, uint64_t qpc_ms, bool* dropped = nullptr);

    PairHit pair(const PairQuery& q) const override;

    // consumer 已处理到 seq：>= acked 的槽可安全复用。
    void ack(uint64_t seq) override;

    const RingSlot& slot(int i) const { return s_[static_cast<size_t>(i)]; }
    uint64_t next_seq() const { return next_seq_; }
    uint64_t acked() const { return acked_; }

private:
    std::vector<RingSlot> s_;
    uint64_t next_seq_ = 1u;
    uint64_t acked_    = 0u;
};

}  // namespace mgpu::fg
