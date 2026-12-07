// ============================================================================
//  mgpu_xessmfg / tests / test_consumer.cpp
//  消费者侧组装（ConsumerControl）——用真实 mgpu::DfSync 验证：
//   去抖出 1X -> MEASURE -> DECIDE 写回 pace(k/state) -> RUN；1X 冻结 k；
//   尺寸重建；无效 w 不改 k；pace.gen 只在 state/k 变化时 +1。
// ============================================================================
#include <cstdio>
#include <cstdint>
#include "mgpu_shared.h"
#include "mgpu/runtime/consumer_control.h"

using namespace mgpu::fg;
static int g_fail = 0, g_pass = 0;
#define CHECK(c) do { if (c) { ++g_pass; } else { ++g_fail; \
    std::printf("FAIL %s:%d %s\n", __FILE__, __LINE__, #c); } } while (0)
#define CHECK_EQ(a, b) do { auto _a = (a); auto _b = (b); if (_a == _b) { ++g_pass; } else { \
    ++g_fail; std::printf("FAIL %s:%d %s(%lld)!=%s(%lld)\n", __FILE__, __LINE__, \
    #a, (long long)_a, #b, (long long)_b); } } while (0)

static ConsumerTickInput in(uint64_t ms, bool want1x = false, bool size = false,
                            bool stable = false, bool timeout = false, double w = 0.0) {
    ConsumerTickInput i;
    i.now_ms = ms; i.want_1x = want1x; i.size_event = size;
    i.measure_stable = stable; i.measure_timeout = timeout; i.w_ms = w;
    return i;
}

int main() {
    ConsumerConfig cfg;                 // c=120 out_min=0.85 kmin=2 kmax=6 refresh=120
    ConsumerControl cc(cfg);
    mgpu::DfSync s{};

    // 1) 初始 OneX
    auto o = cc.tick(in(1000));
    CHECK(o.state == FgState::OneX && !o.enter_measure);
    cc.publish(s);
    CHECK_EQ(s.pace.state, mgpu::kDfState1x);
    CHECK_EQ(s.pace.k, 1u);

    // 2) 100ms 去抖 -> MEASURE
    o = cc.tick(in(1100));
    CHECK(o.state == FgState::Measure && o.enter_measure);
    cc.publish(s);
    CHECK_EQ(s.pace.state, mgpu::kDfStateMeasure);
    CHECK_EQ(s.pace.k, 1u);             // MEASURE 发 k=1

    // 3) 稳定 + w=12.8 -> DECIDE k=2 -> RUN
    o = cc.tick(in(1200, false, false, true, false, 12.8));
    CHECK(o.decided && o.state == FgState::Run);
    CHECK_EQ(o.k, 2u);
    cc.publish(s);
    CHECK_EQ(s.pace.state, mgpu::kDfStateRun);
    CHECK_EQ(s.pace.k, 2u);
    CHECK_EQ(s.pace.refresh_hz, 120u);
    const uint32_t gen_after_run = s.pace.gen;

    // 4) want_1x -> OneX，发布 k=1
    o = cc.tick(in(1300, true));
    CHECK(o.state == FgState::OneX);
    cc.publish(s);
    CHECK_EQ(s.pace.state, mgpu::kDfState1x);
    CHECK_EQ(s.pace.k, 1u);
    CHECK(s.pace.gen != gen_after_run);

    // 5) 退 1X：100ms 去抖，但距上次决策 <3s -> RUN（不重测，k 保持 2）
    o = cc.tick(in(1400)); CHECK(o.state == FgState::OneX);
    o = cc.tick(in(1500)); CHECK(o.state == FgState::Run && !o.enter_measure);
    CHECK_EQ(o.k, 2u);

    // 6) 尺寸变化 -> MEASURE
    o = cc.tick(in(1600, false, true));
    CHECK(o.state == FgState::Measure && o.enter_measure);

    // 7) 无效 w -> 决策但不改 k
    const uint32_t k_before = cc.k_target();
    o = cc.tick(in(1700, false, false, true, false, 0.0));
    CHECK(o.decided);
    CHECK_EQ(o.k, k_before);

    // 8) gen 只在 state/k 变化时 +1（RUN 稳定不变）
    const uint32_t g = cc.gen();
    (void)cc.tick(in(1800));
    CHECK_EQ(cc.gen(), g);

    std::printf("\n%d passed, %d failed\n", g_pass, g_fail);
    return g_fail == 0 ? 0 : 1;
}
