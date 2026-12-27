// ============================================================================
//  mgpu_xessmfg / tests / test_core.cpp
//  纯核离线单测（Linux 可跑）。重点覆盖旧仓踩过的两类坑：
//    · 限帧器"周期性同值 set_tick 不得重置"（旧代码 500ms 清 s_next）
//    · 心跳门"同一帧 ack 仍算活"（旧代码 nowq > s_ack_qpc 恒假）
// ============================================================================
#include <cstdio>
#include <cstdint>
#include <vector>
#include "mgpu/core/contract.h"
#include "mgpu/core/decide.h"
#include "mgpu/core/rate_limiter.h"
#include "mgpu/core/publish_gate.h"
#include "mgpu/core/fsm.h"

using namespace mgpu::fg;

static int g_fail = 0, g_pass = 0;
#define CHECK(cond) do { if (cond) { ++g_pass; } else { ++g_fail; \
    std::printf("FAIL %s:%d  %s\n", __FILE__, __LINE__, #cond); } } while (0)
#define CHECK_EQ(a, b) do { auto _a = (a); auto _b = (b); if (_a == _b) { ++g_pass; } else { \
    ++g_fail; std::printf("FAIL %s:%d  %s(%lld) != %s(%lld)\n", __FILE__, __LINE__, \
    #a, (long long)_a, #b, (long long)_b); } } while (0)

// ---------------------------------------------------------------- decide
static void test_decide() {
    CHECK_EQ(k_from_w(12.8, 120, 0.85), 2u);   // ceil(1.3056)=2
    CHECK_EQ(k_from_w(20.6, 120, 0.85), 3u);   // ceil(2.1012)=3
    CHECK_EQ(k_from_w(0.0, 120, 0.85), kKMin);  // 非法 -> kmin
    CHECK_EQ(k_from_w(100.0, 120, 0.85, 2, 4), 4u);  // 夹到 kmax
    CHECK_EQ(k_from_w(3.0, 120, 1.00), 2u);    // ceil(0.36)=1 -> kmin 2
    CHECK(k_budget_ms(2, 8.333, 0.85) > 19.5 && k_budget_ms(2, 8.333, 0.85) < 19.7);
}

// ----------------------------------------------------------- rate limiter
static void test_rate_limiter() {
    RateLimiter l(16666);
    CHECK(l.allow(0));                 // next==0
    l.commit(0);
    CHECK_EQ(l.next(), 16666u);        // 首帧后 next = tick
    CHECK(!l.allow(10000));
    CHECK(l.allow(16666));

    // **同值 set_tick 不得重置**（旧代码每 500ms 清零的回归）
    uint64_t n = l.next();
    l.set_tick(16666);
    CHECK_EQ(l.next(), n);

    // 迟到 -> 相位推到现在，不 burst
    RateLimiter m(16666);
    m.commit(100000);
    CHECK_EQ(m.next(), 100000u);

    // tick 真变化：保留相位重挂（旧实现 next_=0；66 §5.3 改为 (next-old_tick)+new_tick）
    m.set_tick(25000);
    CHECK_EQ(m.next(), 100000ull - 16666ull + 25000ull);
    CHECK_EQ(m.tick(), 25000u);

    // 相位保持：稳态 tick 变更后网格相位（mod vblank 格）不变，不 burst
    {
        RateLimiter l(16666);
        l.commit(0);                 // next = 16666
        l.commit(16666);             // next = 33332
        const uint64_t n = l.next();
        l.set_tick(25000);
        CHECK_EQ(l.next(), n - 16666ull + 25000ull);
        // 收紧（tick 变大）后不得提前放行：now= n+1 仍不允许
        CHECK(!l.allow(n + 1ull));
    }

    // 仿真：70fps 游戏被限到 60fps；周期性 set_tick(同值) 不得破坏稳态
    RateLimiter s(0);
    s.set_tick(16666);
    const uint64_t render_us = 14000;   // 70fps
    uint64_t t = 0;
    std::vector<uint64_t> acc;
    acc.reserve(400);
    for (int i = 0; i < 400; ++i) {
        if (i % 35 == 0) s.set_tick(16666);  // 周期"gen bump"（同值）
        if (!s.allow(t)) t = s.next();       // 阻塞到允许
        s.commit(t);
        acc.push_back(t);
        t += render_us;                      // 单线程：下一帧在本次接受后渲染
    }
    bool steady = true;
    for (size_t i = acc.size() - 100; i + 1 < acc.size(); ++i) {
        if (acc[i + 1] - acc[i] != 16666u) { steady = false; break; }
    }
    CHECK(steady);                           // 稳态间隔严格 16666us

    // 对照：若每 35 帧强制 reseed（模拟旧 bug），稳态会被打乱
    RateLimiter r(0); r.set_tick(16666);
    t = 0; acc.clear();
    for (int i = 0; i < 400; ++i) {
        if (i % 35 == 0) r.reseed();         // 模拟"周期性清零"
        if (!r.allow(t)) t = r.next();
        r.commit(t);
        acc.push_back(t);
        t += render_us;
    }
    bool broken = false;
    for (size_t i = acc.size() - 100; i + 1 < acc.size(); ++i) {
        if (acc[i + 1] - acc[i] != 16666u) { broken = true; break; }
    }
    CHECK(broken);                           // 证明该用例对"清零"敏感
}

// ------------------------------------------------------------ publish gate
static void test_publish_gate() {
    GateInput in;
    in.pace_valid = true; in.state = FgState::Run; in.ack_valid = true;
    in.ack_timeout = 200000;  // 200ms in us

    // **同一帧 ack**：last_ack == now -> 仍算活（旧 bug 判死）
    in.now = 1000; in.last_ack = 1000;
    CHECK(limiter_should_engage(in));

    in.now = 1000 + 50000; in.last_ack = 1000;   // 新鲜
    CHECK(limiter_should_engage(in));

    in.now = 1000 + 200001; in.last_ack = 1000;  // 超时 -> 豁免
    CHECK(!limiter_should_engage(in));

    in.now = 1000; in.last_ack = 1000; in.state = FgState::Measure;
    CHECK(limiter_should_engage(in));            // Measure 限帧
    in.state = FgState::OneX; CHECK(!limiter_should_engage(in));   // 1X 不限帧

    in.state = FgState::Run; in.pace_valid = false; CHECK(!limiter_should_engage(in));
    in.pace_valid = true; in.ack_valid = false; CHECK(!limiter_should_engage(in));
}

// ------------------------------------------------------------------- fsm
static void test_fsm() {
    FsmState st;                     // 默认 OneX
    FsmInput in{};

    in = FsmInput{false, false, false, false, 1000};
    FsmOutput o = fsm_step(st, in);
    CHECK(o.state == FgState::OneX && !o.enter_measure);

    in.now_ms = 1050; o = fsm_step(st, in);           // 去抖未到 100ms
    CHECK(o.state == FgState::OneX);

    in.now_ms = 1100; o = fsm_step(st, in);           // 100ms 到 -> 首次 -> MEASURE
    CHECK(o.state == FgState::Measure && o.enter_measure);

    in = FsmInput{false, false, true, false, 1200};   // 稳定 -> DECIDE
    o = fsm_step(st, in);
    CHECK(o.state == FgState::Run && o.decide_now);
    CHECK_EQ(st.last_decide_ms, 1200u);

    in = FsmInput{true, false, false, false, 1250};   // want_1x
    o = fsm_step(st, in);
    CHECK(o.state == FgState::OneX && o.changed);

    in = FsmInput{false, false, false, false, 1300}; o = fsm_step(st, in);
    CHECK(o.state == FgState::OneX);
    in.now_ms = 1400; o = fsm_step(st, in);           // 退 1X，但距上次决策 <3s -> Run
    CHECK(o.state == FgState::Run && !o.enter_measure);

    in = FsmInput{false, true, false, false, 1500};   // 尺寸变化 -> MEASURE
    o = fsm_step(st, in);
    CHECK(o.state == FgState::Measure && o.enter_measure);

    // size_event 在 want_1x 时被抑制
    FsmState s2; FsmInput i2{};
    i2.want_1x = true; i2.size_event = true; i2.now_ms = 10;
    FsmOutput o2 = fsm_step(s2, i2);
    CHECK(o2.state == FgState::OneX && !o2.enter_measure);

    // 稳定判据
    double a[3] = {16.6, 16.7, 16.65};
    double b[3] = {16.0, 17.5, 16.6};
    CHECK(measure_stable(a, 3));
    CHECK(!measure_stable(b, 3));
    CHECK(!measure_stable(a, 2));
}

// ------------------------------------------------- 三态机修复项（块 18/24）
static void test_fsm_regressions() {
    // (a) 首次决策可以在 now==0：quiet 用显式 active，不再用 ==0 哨兵。
    {
        FsmState st;
        FsmInput in = FsmInput{false, false, false, false, 0};
        FsmOutput o = fsm_step(st, in);
        CHECK(o.state == FgState::OneX && !o.enter_measure);   // 起点 0 也开始去抖
        in.now_ms = 100;
        o = fsm_step(st, in);
        CHECK(o.state == FgState::Measure && o.enter_measure);
    }

    // (b) MEASURE 内再次尺寸变化 = 重开测量（enter_measure 让上层清环），状态不变。
    {
        FsmState st;
        FsmInput in = FsmInput{false, true, false, false, 10};
        FsmOutput o = fsm_step(st, in);
        CHECK(o.state == FgState::Measure && o.enter_measure && o.changed);
        CHECK_EQ(st.measure_since, 10u);
        in = FsmInput{false, true, false, false, 500};
        o = fsm_step(st, in);
        CHECK(o.state == FgState::Measure);
        CHECK(o.enter_measure);          // 清掉上一批样本
        CHECK(!o.changed);               // 状态没变
        CHECK_EQ(st.measure_since, 500u); // 超时窗口重锚
        // 重开后的稳定样本仍可决策一次
        in = FsmInput{false, false, true, false, 600};
        o = fsm_step(st, in);
        CHECK(o.state == FgState::Run && o.decide_now);
    }

    // (c) 1X 内尺寸事件被抑制（1X 不被重建打断）；退出 1X 后按去抖规则重测。
    {
        FsmState st;
        FsmInput in = FsmInput{true, true, false, false, 100};
        FsmOutput o = fsm_step(st, in);
        CHECK(o.state == FgState::OneX && !o.enter_measure);
        in = FsmInput{false, false, false, false, 100};
        o = fsm_step(st, in);
        CHECK(o.state == FgState::OneX);            // 去抖起点
        in.now_ms = 200;
        o = fsm_step(st, in);
        CHECK(o.state == FgState::Measure && o.enter_measure);
    }

    // (d) 时钟回退不得误判“到期/超时”（无符号下溢）。
    {
        FsmState st;
        FsmInput in = FsmInput{false, false, false, false, 1000};
        (void)fsm_step(st, in);
        in.now_ms = 900;                    // 回退
        FsmOutput o = fsm_step(st, in);
        CHECK(o.state == FgState::OneX);    // 不能因为 now-since 下溢而直接 Measure

        FsmState m;
        FsmInput mi = FsmInput{false, true, false, false, 1000};
        (void)fsm_step(m, mi);              // -> MEASURE @1000
        mi = FsmInput{false, false, false, false, 500};
        FsmOutput mo = fsm_step(m, mi);     // 回退 500ms
        CHECK(mo.state == FgState::Measure);  // 不是超时
        CHECK(!mo.decide_now);
    }

    // (e) 决策只发生一次：RUN 内再给 stable 不会重复 decide。
    {
        FsmState st;
        FsmInput in = FsmInput{false, true, false, false, 10};
        (void)fsm_step(st, in);
        in = FsmInput{false, false, true, false, 20};
        FsmOutput o = fsm_step(st, in);
        CHECK(o.decide_now);
        in = FsmInput{false, false, true, false, 30};
        o = fsm_step(st, in);
        CHECK(!o.decide_now);
        CHECK(o.state == FgState::Run);
    }

    // (f) 中位数（不是 (lo+hi)/2）：{100,105,105.25} 中位 105、极差 5.25=5% -> 稳定；
    //     若用 (lo+hi)/2=102.625 则 5% = 5.13 < 5.25 -> 会被误判不稳定。
    {
        double v[3] = {100.0, 105.0, 105.25};
        CHECK(measure_stable(v, 3));
        double w[3] = {100.0, 100.0, 106.0};   // 中位 100、极差 6 > 5% -> 不稳定
        CHECK(!measure_stable(w, 3));
        double e[4] = {100.0, 101.0, 101.0, 102.0};
        CHECK(measure_stable(e, 4));           // 偶数样本用真中位 101
        double z[3] = {0.0, 0.0, 0.0};
        CHECK(!measure_stable(z, 3));
    }

    // (g) MEASURE 超时（8s）走 decide_now，不无限等。
    {
        FsmState st;
        FsmInput in = FsmInput{false, true, false, false, 0};
        (void)fsm_step(st, in);
        in = FsmInput{false, false, false, false, kMeasureTimeoutMs};
        FsmOutput o = fsm_step(st, in);
        CHECK(o.state == FgState::Run && o.decide_now);
    }
}

int main() {
    test_decide();
    test_rate_limiter();
    test_publish_gate();
    test_fsm();
    test_fsm_regressions();
    std::printf("\n%d passed, %d failed\n", g_pass, g_fail);
    return g_fail == 0 ? 0 : 1;
}

