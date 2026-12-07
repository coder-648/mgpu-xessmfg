// ============================================================================
//  mgpu_xessmfg / transport / pair_source.h
//
//  **配对来源抽象**（自有实现，平台无关）：consumer 侧只需“按 frame_id(+qpc)
//  找同帧并 ack”，具体是纯 FrameRing（单测）还是 GPU MvDepthRing（真机）都可注入。
// ============================================================================
#pragma once
#include <cstdint>

namespace mgpu::fg {

inline constexpr uint64_t kPairWindowMsDefault = 40u;   // 同帧允许的 |qpc 差|
inline constexpr uint32_t kFrameIdMask          = 0xFFFu;  // marker 里的 12-bit id

enum class PairKind { Exact, Duplicate, NoSlot, Ambiguous, Unreadable };

struct PairQuery {
    uint32_t frame_id = 0;
    uint64_t qpc_ms   = 0;
    uint64_t last_seq = 0;                       // 上一帧已配对 seq（判 Duplicate）
    uint64_t window_ms = kPairWindowMsDefault;   // 匹配容忍
};

struct PairHit {
    PairKind kind = PairKind::NoSlot;
    int      slot = -1;      // Exact/Duplicate/Ambiguous 有效
    uint64_t seq  = 0;
};

class IPairSource {
public:
    virtual ~IPairSource() = default;
    virtual PairHit pair(const PairQuery& q) const = 0;
    virtual void     ack(uint64_t seq) = 0;
};

}  // namespace mgpu::fg
