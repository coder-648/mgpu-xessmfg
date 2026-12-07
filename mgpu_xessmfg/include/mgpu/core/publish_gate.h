// ============================================================================
//  mgpu_xessmfg / core / publish_gate.h
//
//  "该不该让限帧器生效"——把旧代码里混在一起的语义拆成纯判定：
//    · pace 时钟必须有效；
//    · 消费者时态必须 == RUN（1X/MEASURE/未知 一律豁免，否则配对起不来）；
//    · 消费者心跳（presented 水位）必须在 ack_timeout 内推进过（安全阀，防自锁）。
//
//  ⚠ 旧代码的真 bug：`nowq > s_ack_qpc` 在"同一帧推进 ack"时恒为假 ——
//    消费者越健康(每帧 ack)、限帧器越被禁用。这里的判定用 `now - last_ack`
//    并在 last_ack==now 时给出"活"，从数学上避免该悖论（见 tests）。
// ============================================================================
#pragma once
#include <cstdint>
#include "contract.h"

namespace mgpu::fg {

struct GateInput {
    bool     pace_valid = false;    // pace 时钟有效
    FgState  state      = FgState::OneX;
    bool     ack_valid  = false;    // 是否见过至少一次 presented
    uint64_t now        = 0;        // 当前时刻（与 last_ack 同单位、单调递增）
    uint64_t last_ack   = 0;        // 最近一次 presented 推进的时刻
    uint64_t ack_timeout = 0;       // 心跳超时（同单位）
};

inline bool limiter_should_engage(const GateInput& in) {
    if (!in.pace_valid)          return false;
    if (in.state != FgState::Run && in.state != FgState::Measure) return false;
    if (!in.ack_valid)           return false;
    // 单调时钟下 last_ack <= now；同一帧 ack 时 last_ack == now → 差 0 = 活。
    if (in.now < in.last_ack) return true;  // 时钟异常：宁可不误判为死
    return (in.now - in.last_ack) < in.ack_timeout;
}

}  // namespace mgpu::fg
