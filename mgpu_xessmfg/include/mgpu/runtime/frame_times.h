// ============================================================================
//  mgpu_xessmfg / runtime / frame_times.h
//
//  **每帧三个时间戳**（P2-5，18.2）：同一时钟（QPC µs），同一个 frame_id。
//
//     begin   = 记录到达（标题开始准备这一帧）
//     end_work= Present 入口、**任何等待之前**   -> work = end_work - begin
//     present = 等待结束、真正发布之后           -> wait = present - end_work
//
//  work 对我们的限帧免疫（限帧只增加 wait），所以它是决策唯一凭据 `w` 的来源。
//  纯逻辑：只做校验 + 交给 WorkSampler；不读 GPU/系统时钟（调用方提供）。
// ============================================================================
#pragma once
#include <cstdint>

#include "mgpu/runtime/work_sampler.h"

namespace mgpu::fg {

struct FrameTimes {
    uint32_t frame_id = 0;
    uint64_t begin_us = 0;
    uint64_t end_work_us = 0;
    uint64_t present_us = 0;
};

inline constexpr uint64_t kMaxFrameWorkUs = 200000ull;   // >200ms 视为异常（与 WorkSampler 一致）

inline bool frame_times_valid(const FrameTimes& t) {
    if (t.begin_us == 0ull || t.end_work_us <= t.begin_us) { return false; }
    if (t.present_us < t.end_work_us) { return false; }
    if (t.end_work_us - t.begin_us > kMaxFrameWorkUs) { return false; }
    return true;
}

inline uint64_t frame_work_us(const FrameTimes& t) {
    return (t.end_work_us > t.begin_us) ? (t.end_work_us - t.begin_us) : 0ull;
}
inline uint64_t frame_wait_us(const FrameTimes& t) {
    return (t.present_us > t.end_work_us) ? (t.present_us - t.end_work_us) : 0ull;
}

// 交给采样环（不合法一律丢弃，避免把 0/负值带进 p50）。
inline bool frame_times_feed(WorkSampler& ws, const FrameTimes& t) {
    if (!frame_times_valid(t)) { return false; }
    return ws.add(t.frame_id, t.begin_us, t.end_work_us, t.present_us);
}

}  // namespace mgpu::fg
