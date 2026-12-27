// ============================================================================
//  mgpu_xessmfg / runtime / producer_runtime.h
//
//  **生产者节奏胶水**（可移植，无 Windows 依赖，可离线单测）：
//    · ProducerPacer：把纯 ProducerLimiter 接到共享 DfSync 的 pace/presented_seq。
//      在游戏 Present 入口调用 before_present(now_us, sync) 得到是否要等；Present
//      之后调用 after_present(now_us) 推进节拍。
//    · publish_pace：消费端（或调试）向 DfSync.pace 发布面板网格时钟的辅助函数。
//
//  与 ProducerLimiter 的分工：本文件只做“读协议视图 + 调控制核”，不含任何时限/重锚
//  逻辑；rate limiter / publish gate 的 bug 修复都在底层，已由单测锁定。
// ============================================================================
#pragma once
#include <cstdint>
#include "mgpu_shared.h"
#include "mgpu/runtime/producer_limiter.h"
#include "mgpu/runtime/pace_view.h"

namespace mgpu::fg {

// 向 DfSync.pace 发布面板网格时钟（消费者拥有此时态；生产者只读）。
// 写入纪律：先写字段，最后写 valid + 抬 gen（读者按 gen->fields->gen 双读）。
inline void publish_pace(mgpu::DfSync& s, uint32_t state, uint32_t k,
                         uint32_t refresh_hz, uint64_t qpc_period,
                         uint64_t qpc_phase) {
    auto& p = s.pace;
    p.qpc_period  = qpc_period;
    p.qpc_phase   = qpc_phase;
    p.refresh_hz  = refresh_hz;
    p.state       = state;
    p.k           = k ? k : 1u;
    p.valid       = mgpu::kDfPaceClockValid;
    ++p.gen;
}

// 生产者侧：把限帧器接到共享协议。
class ProducerPacer {
public:
    struct Step {
        bool     engage        = false;
        bool     wait          = false;
        uint64_t wait_until_us = 0;
    };

    explicit ProducerPacer(LimiterConfig cfg = LimiterConfig{}) : lim_(cfg) {}

    // 游戏 Present 入口：读 pace + presented_seq，算这一步要不要等、等到何时。
    Step before_present(uint64_t now_us, const mgpu::DfSync& s) {
        const PaceView v = make_pace_view(s);
        const auto in = lim_.on_frame(now_us, v, s.presented_seq);
        Step st;
        st.engage        = in.engage;
        st.wait          = in.wait;
        st.wait_until_us = in.wait_until_us;
        return st;
    }

    // Present 之后调用：仅在 engage 时推进节拍（底层保证）。
    void after_present(uint64_t now_us) { lim_.commit(now_us); }

    uint64_t tick_us() const { return lim_.tick_us(); }
    uint64_t next_us() const { return lim_.next_us(); }   // ★ P0 埋点
    bool     engaged() const { return lim_.engaged(); }
    // 诊断透传（上一帧 on_frame 快照）。
    uint32_t last_lk()       const { return lim_.last_lk(); }
    uint32_t last_cap_hz()   const { return lim_.last_cap_hz(); }
    uint64_t last_fg_tick()  const { return lim_.last_fg_tick(); }
    uint64_t last_cap_tick() const { return lim_.last_cap_tick(); }
    bool     last_auto()     const { return lim_.last_auto(); }
    uint64_t resets()        const { return lim_.resets(); }
    void     set_rate_scale(double s) { lim_.set_rate_scale(s); }   // <1 显式降速；1.0=auto
    void     set_auto_headroom(bool on) { lim_.set_auto_headroom(on); } // auto: 1 − refresh/3600

private:
    ProducerLimiter lim_;
};

}  // namespace mgpu::fg
