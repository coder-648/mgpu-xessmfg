// ============================================================================
//  mgpu_xessmfg / runtime / pacing_governor.h
//
//  **双卡安全治理器**（docs/rewrite/29_XEFG_PACING_TAKEOVER.md §12.6）。
//  纯逻辑、平台无关、可 Linux 单测。
//
//  职责：决定"此刻是否允许对 XeFG 做批内节奏接管（takeover）"。
//   · 输入只用**消费端可观测**量：ring 积压（published-consumed）、ack 年龄、
//     上一窗口的 provider 额外等待（诊断）。
//   · 铁律（§12）：takeover 只动"批内输出间距"，**绝不污染输入节拍/配对/延迟**。
//     所以一旦观察到积压/停滞升高，就暂停 takeover（回 observe），稳定后按迟滞恢复。
//   · **不改 producer 的 credit/in_flight_max**（那需要新协议字段，v1 不做）。
//
//  为什么需要它（双卡专属，见 §11.2）：消费端 pacing 若让消费变慢，会经
//  ring→CreditGate 反压 producer→输入间隔变大→若 sourcePeriodNs 取观测值则正反馈。
//  governor 在消费端做"早期关断"，把这条反馈环掐在源头。
// ============================================================================
#pragma once
#include <cstdint>

namespace mgpu::runtime {

struct PacingGovernorConfig {
    uint32_t backlog_hi     = 3u;     // ring 积压 >= 它 -> 判"过载"
    uint32_t backlog_lo     = 1u;     // 积压 <= 它 -> 判"空闲"
    uint32_t ack_age_hi_ms  = 200u;   // ack 年龄 > 它 -> 判"停滞"（与 credit 看门狗同量级）
    uint32_t over_windows   = 2u;     // 连续过载窗口数 -> 暂停 takeover
    uint32_t ok_windows     = 8u;     // 连续空闲窗口数 -> 恢复（更长，防抖）
};

class PacingGovernor {
public:
    struct Inputs {
        uint32_t backlog       = 0u;   // published - consumed（ring 深度）
        uint32_t ack_age_ms    = 0u;   // now - presented_qpc（消费端停滞信号）
        uint64_t extra_wait_ns = 0ull; // 本窗口 provider pacing 额外等待（诊断，不参与判定）
    };

    explicit PacingGovernor(PacingGovernorConfig cfg = PacingGovernorConfig{}) : cfg_(cfg) {}

    // requested = 上层"希望"开 takeover（B2 门控：pres_sync==0 且 x3/x4 已通过）。
    // 返回 true = 实际允许 takeover；false = 应回 observe（暂停）。
    bool update(const Inputs& in, bool requested) {
        last_extra_ns_ = in.extra_wait_ns;
        if (!requested) { reset(); return false; }

        const bool stalled    = (in.ack_age_ms > cfg_.ack_age_hi_ms);
        const bool overloaded = (in.backlog >= cfg_.backlog_hi) || stalled;
        const bool idle       = (in.backlog <= cfg_.backlog_lo) && !stalled;

        if (paused_) {
            if (idle) {
                if (++ok_run_ >= cfg_.ok_windows) { paused_ = false; ok_run_ = 0u; over_run_ = 0u; }
            } else {
                ok_run_ = 0u;
            }
        } else {
            if (overloaded) {
                if (++over_run_ >= cfg_.over_windows) { paused_ = true; over_run_ = 0u; ok_run_ = 0u; }
            } else {
                over_run_ = 0u;
            }
        }
        return !paused_;
    }

    bool     paused()        const { return paused_; }
    uint64_t last_extra_ns() const { return last_extra_ns_; }
    void     reset()               { paused_ = false; over_run_ = 0u; ok_run_ = 0u; last_extra_ns_ = 0ull; }

private:
    PacingGovernorConfig cfg_{};
    bool     paused_    = false;
    uint32_t over_run_  = 0u;
    uint32_t ok_run_    = 0u;
    uint64_t last_extra_ns_ = 0ull;
};

}  // namespace mgpu::runtime
