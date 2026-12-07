// ============================================================================
//  mgpu_xessmfg / src / fsm.cpp
// ============================================================================
#include <algorithm>
#include <vector>
#include "mgpu/core/fsm.h"

namespace mgpu::fg {

namespace {

// 单调时钟差值：now < since 视为 0（时钟回退），绝不让无符号下溢变成“已到期”。
inline uint64_t elapsed_ms(uint64_t now, uint64_t since) {
    return (now >= since) ? (now - since) : 0ull;
}

}  // namespace

FsmOutput fsm_step(FsmState& st, const FsmInput& in) {
    FsmOutput o{};
    o.state = st.state;

    // (1) want_1x 最高优先级：立即直通，并清掉去抖/测量状态。
    if (in.want_1x) {
        if (st.state != FgState::OneX) { o.changed = true; }
        st.state          = FgState::OneX;
        st.onex_gated     = true;   // 这次 1X 是门控造成的：尺寸事件不得打断
        st.quiet_active   = false;
        st.measure_active = false;
        o.state           = FgState::OneX;
        return o;
    }

    // (2) 渲染尺寸变化 = 真实重建（不受 3s 限制）。
    if (in.size_event) {
        if (st.state == FgState::Measure) {
            // 测量中又变尺寸：上一批样本作废，重新开始（enter_measure 让上层清环/I1）。
            st.measure_since  = in.now_ms;
            st.measure_active = true;
            o.enter_measure   = true;
            return o;                     // 状态没变 -> changed=false
        }
        if (st.state == FgState::OneX && st.onex_gated) {
            // 门控 1X 不允许被重建打断；退出 1X 时按去抖规则重测。
            return o;
        }
        st.state          = FgState::Measure;
        st.measure_since  = in.now_ms;
        st.measure_active = true;
        st.quiet_active   = false;
        st.onex_gated     = false;
        o.state           = FgState::Measure;
        o.enter_measure   = true;
        o.changed         = true;
        return o;
    }

    // (3) 退出 1X：100ms 去抖，然后决定是否值得重测。
    if (st.state == FgState::OneX) {
        if (!st.quiet_active) {
            st.quiet_active = true;
            st.quiet_since  = in.now_ms;
        }
        if (elapsed_ms(in.now_ms, st.quiet_since) >= kExit1xDebounceMs) {
            // 时钟回退时 elapsed_ms 为 0，按“未到期”处理；decided_once 取代
            // last_decide_ms==0 的哨兵（首次决策可以是 now=0）。
            const bool due = !st.decided_once ||
                             elapsed_ms(in.now_ms, st.last_decide_ms) >= kRemeasureGapMs;
            st.quiet_active = false;
            st.onex_gated   = false;
            if (due) {
                st.state          = FgState::Measure;
                st.measure_since  = in.now_ms;
                st.measure_active = true;
                o.enter_measure   = true;
            } else {
                st.state = FgState::Run;
            }
            o.state   = st.state;
            o.changed = true;
        }
        return o;
    }

    // (4) MEASURE：稳定或超时 -> DECIDE 一次 -> RUN。
    if (st.state == FgState::Measure) {
        const bool timeout = in.measure_timeout ||
                             (st.measure_active &&
                              elapsed_ms(in.now_ms, st.measure_since) >= kMeasureTimeoutMs);
        if (in.measure_stable || timeout) {
            o.decide_now      = true;
            st.last_decide_ms = in.now_ms;
            st.decided_once   = true;
            st.measure_active = false;
            st.state          = FgState::Run;
            o.state           = FgState::Run;
            o.changed         = true;
        }
        return o;
    }

    // (5) RUN：保持。
    o.state = FgState::Run;
    return o;
}

bool measure_stable(const double* samples, uint32_t n) {
    if (samples == nullptr || n < kMeasureStableSamples) { return false; }
    // 最多取 64 个样本（调用方通常只给 kMeasureStableSamples 个）。
    const uint32_t cap = 64u;
    const uint32_t use = std::min(n, cap);
    std::vector<double> v(samples, samples + use);
    std::sort(v.begin(), v.end());
    const uint32_t mid_n = use / 2u;
    const double median = (use % 2u == 0u)
                              ? 0.5 * (v[mid_n - 1u] + v[mid_n])
                              : v[mid_n];
    if (!(median > 0.5)) { return false; }
    const double range = v.back() - v.front();
    return range <= kMeasureStableRangePct * median;
}

}  // namespace mgpu::fg

