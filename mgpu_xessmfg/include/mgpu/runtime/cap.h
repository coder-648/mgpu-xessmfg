// ============================================================================
//  mgpu_xessmfg / runtime / cap.h
//
//  测量 -> 协议(cap) -> 决策 的桥：
//    · publish_cap(WorkSampler, DfSync&)  生产者把 w 的 p50 等写进 DfSync.cap（gen 最后写）。
//    · cap_view(DfSync) / cap_w_ms(...)   消费者读回能力快照，w 供 DECIDE 使用。
//  纯逻辑、可离线单测（用真实 DfSync）。
// ============================================================================
#pragma once
#include <cstdint>
#include "mgpu_shared.h"
#include "mgpu/runtime/work_sampler.h"

namespace mgpu::fg {

struct CapView {
    bool     valid        = false;
    uint32_t work_p50_us  = 0;
    uint32_t work_p95_us  = 0;
    uint32_t work_mean_us = 0;
    uint32_t wait_p50_us  = 0;
    uint32_t outside_p50_us = 0;   // ★ 帧外时间 = period − work − wait（k_capacity 用）
    uint32_t work_n       = 0;
    uint32_t samples      = 0;
    uint32_t gen          = 0;
};

inline CapView cap_view(const mgpu::DfSync& s) {
    CapView v;
    v.valid        = (s.cap.valid == mgpu::kDfSyncCapability);
    v.work_p50_us  = s.cap.work_p50_us;
    v.work_p95_us  = s.cap.work_p95_us;
    v.work_mean_us = s.cap.work_mean_us;
    v.wait_p50_us  = s.cap.wait_p50_us;
    v.outside_p50_us = s.cap.outside_p50_us;
    v.work_n       = s.cap.work_n;
    v.samples      = s.cap.samples;
    v.gen          = s.cap.gen;
    return v;
}

// 决策用的 w（ms）；快照无效返回 0（表示"没有可用 w"）。
inline double cap_w_ms(const CapView& v) {
    return v.valid ? (static_cast<double>(v.work_p50_us) / 1000.0) : 0.0;
}

// 生产者：把 WorkSampler 的统计写进协议能力块。样本不足则不改（返回 false）。
//   period_p50_us：**交付间隔**中位（生产者自己测；0 = 未知）。
//   有了它才能填 lo/hi 两个频率，消费者那边才能算出 k 的**区间迟滞**
//   （k_lo = round(C/hi)、k_hi = round(C/lo)，当前 k 在区间内就不动）。
//   之前 period 恒为 0 -> lo=0 -> 区间无效 -> k 只能靠单个 w 样本决定（会抖）。
inline bool publish_cap(const WorkSampler& ws, mgpu::DfSync& s, uint32_t period_p50_us = 0u) {
    if (!ws.ready()) return false;
    s.cap.valid        = mgpu::kDfSyncCapability;
    s.cap.work_p50_us  = static_cast<uint32_t>(ws.work_p50());
    s.cap.work_p95_us  = static_cast<uint32_t>(ws.work_p95());
    s.cap.work_mean_us = static_cast<uint32_t>(ws.work_mean());
    s.cap.wait_p50_us  = static_cast<uint32_t>(ws.wait_p50());
    // ★ 2026-12-13：帧外时间（period − work − wait）。字段一直在协议里，此前从未被写。
    //   恒等式 work + wait + outside == period 是消费者的自检项；
    //   `period − wait` = work + outside 给 k_capacity.h 当"去掉我们闸门后的周期"。
    s.cap.outside_p50_us = static_cast<uint32_t>(ws.outside_p50());
    s.cap.work_n       = ws.samples();
    s.cap.samples      = ws.samples();
    s.cap.period_p50_us = period_p50_us;
    // 频率字段是 x100（Hz*100）：1e6 us/s -> 1e8 / us = Hz*100
    s.cap.lo_hz_x100   = (period_p50_us != 0u)
                             ? static_cast<uint32_t>(100000000ull / period_p50_us) : 0u;
    s.cap.hi_hz_x100   = (s.cap.work_p50_us != 0u)
                             ? static_cast<uint32_t>(100000000ull / s.cap.work_p50_us) : 0u;
    s.cap.gen          = s.cap.gen + 1u;   // 最后写（读者据此做 gen 双读）
    return true;
}

}  // namespace mgpu::fg
