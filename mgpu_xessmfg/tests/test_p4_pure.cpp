// ============================================================================
//  mgpu_xessmfg / tests / test_p4_pure.cpp
//
//  P4 控制收口的离线校验：
//    · P4-1 `MeasureWindow`（3 样本极差/中位 <5%）；
//    · P4-2 `ConsumerControl`：进入 MEASURE 发布 k=1；DECIDE 一次；换档 `shift_gen+1`；
//      pace 携带 `(state,k,qpc_period,qpc_phase,shift_gen,gen)`；
//    · P4-3 换档只有一次 reset（shift_gen 只在 k 真变时 +1）。
// ============================================================================
#include <cstdint>
#include <cstdio>

#include "mgpu/runtime/consumer_control.h"
#include "mgpu/runtime/measure_window.h"

static int g_fail = 0, g_pass = 0;
#define CHECK(cond) do { if (cond) { ++g_pass; } else { ++g_fail; \
    std::printf("FAIL %s:%d  %s\n", __FILE__, __LINE__, #cond); } } while (0)
#define CHECK_EQ(a, b) do { auto _a = (a); auto _b = (b); if (_a == _b) { ++g_pass; } else { \
    std::printf("FAIL %s:%d  %s(%lld) != %s(%lld)\n", __FILE__, __LINE__, \
    #a, (long long)_a, #b, (long long)_b); ++g_fail; } } while (0)

namespace {
using namespace mgpu::fg;

void test_measure_window() {
    MeasureWindow w;
    CHECK(!w.stable());
    CHECK(!w.add(8000u));
    CHECK(!w.add(8100u));
    CHECK(w.add(8050u));                       // 3 样本，极差 1.2% -> 稳定
    CHECK(w.stable());

    MeasureWindow u;
    (void)u.add(8000u);
    (void)u.add(12000u);
    CHECK(!u.add(10000u));                     // 极差 40% -> 不稳定
    CHECK(!u.stable());

    MeasureWindow r;
    (void)r.add(8000u); (void)r.add(8000u); (void)r.add(8000u);
    CHECK(r.stable());
    r.reset();
    CHECK(!r.stable());                        // 进入 MEASURE 清环
    CHECK_EQ(r.samples(), 0u);
    CHECK(!r.add(0u));                         // 0 样本丢弃
}

void test_control_flow() {
    mgpu::DfSync sync{};
    ConsumerControl ctl{};
    ctl.set_clock(8333ull, 12345ull);

    // ① 尺寸事件 -> MEASURE（发布 k=1）
    ConsumerTickInput in{};
    in.now_ms = 10u;
    in.size_event = true;
    ConsumerTickOutput o = ctl.tick(in);
    CHECK_EQ(static_cast<int>(o.state), static_cast<int>(FgState::Measure));
    CHECK(o.enter_measure);
    CHECK(!o.k_changed);
    CHECK(o.pace_dirty);
    ctl.publish(sync);
    CHECK_EQ(sync.pace.valid, mgpu::kDfPaceClockValid);
    CHECK_EQ(sync.pace.state, mgpu::kDfStateMeasure);
    CHECK_EQ(sync.pace.k, 1u);                  // MEASURE 发布 k=1
    CHECK_EQ(sync.pace.qpc_period, 8333ull);
    CHECK_EQ(sync.pace.qpc_phase, 12345ull);
    CHECK_EQ(sync.pace.shift_gen, 1u);            // 进入 MEASURE -> 清采样环

    // ② 稳定 + w=20ms -> DECIDE 一次 -> k=3（ceil(0.85*120*0.020)=3），换档
    in = ConsumerTickInput{};
    in.now_ms = 20u;
    in.measure_stable = true;
    in.w_ms = 20.0;
    o = ctl.tick(in);
    CHECK(o.decided);
    CHECK_EQ(o.k, 3u);
    CHECK(o.k_changed);
    CHECK_EQ(o.shift_gen, 2u);                    // enter_measure(+1) + 换档(+1)
    ctl.publish(sync);
    CHECK_EQ(sync.pace.state, mgpu::kDfStateRun);
    CHECK_EQ(sync.pace.k, 3u);
    CHECK_EQ(sync.pace.shift_gen, 2u);
    CHECK(sync.pace.gen >= 1u);

    // ③ 同 k 再决策：不换档，shift_gen 不变（I5：只有事件 +1）
    in = ConsumerTickInput{};
    in.now_ms = 30u;
    in.measure_stable = true;
    in.w_ms = 20.0;
    o = ctl.tick(in);
    CHECK(!o.k_changed);
    CHECK_EQ(o.shift_gen, 2u);

    // ④ want_1x -> OneX，发布 k=1；k_target 保留（重进 FG 不必重测）
    in = ConsumerTickInput{};
    in.now_ms = 40u;
    in.want_1x = true;
    o = ctl.tick(in);
    CHECK_EQ(static_cast<int>(o.state), static_cast<int>(FgState::OneX));
    CHECK_EQ(o.k, 3u);
    ctl.publish(sync);
    CHECK_EQ(sync.pace.state, mgpu::kDfState1x);
    CHECK_EQ(sync.pace.k, 1u);
    CHECK_EQ(ctl.k_target(), 3u);
}

}  // namespace

int main() {
    test_measure_window();
    test_control_flow();
    std::printf("test_p4_pure: %d passed, %d failed\n", g_pass, g_fail);
    return g_fail == 0 ? 0 : 1;
}
