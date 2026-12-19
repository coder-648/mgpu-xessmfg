// ============================================================================
//  mgpu_xessmfg / tests / test_credit_gate.cpp
//
//  26_CONSUMER_V2 §26.5 的 producer credit 纯逻辑：
//   · in_flight_max = clamp(1 + ceil(link/(k*vblank)), 2, 6)（35ms -> k=2:4 / k=3:3）；
//   · MGPU_INFLIGHT 解析（0/空 = 自动，越界 clamp）；
//   · 基线锚定：挂接瞬间绝不等待（否则每帧 50ms 超时 = credit 死锁）；
//   · 领先量判定 lag >= limit 才等；consumed 回退（新会话/重置）不产生负 lag；
//   · reset() 重新锚定；超时计 stall；等待统计（avg/max）。
// ============================================================================
#include <cstdio>
#include <cstdint>
#include "mgpu/runtime/credit_gate.h"

using namespace mgpu::fg;

static int g_fail = 0, g_pass = 0;
#define CHECK(c) do { if (c) { ++g_pass; } else { ++g_fail; \
    std::printf("FAIL %s:%d %s\n", __FILE__, __LINE__, #c); } } while (0)
#define CHECK_EQ(a, b) do { auto _a = (a); auto _b = (b); if (_a == _b) { ++g_pass; } else { \
    ++g_fail; std::printf("FAIL %s:%d %s(%lld)!=%s(%lld)\n", __FILE__, __LINE__, \
    #a, (long long)_a, #b, (long long)_b); } } while (0)

// --- 1) in_flight_max 公式（§26.5：初始 35ms -> k=2:4、k=3:3）-----------------
static void test_inflight_formula() {
    CHECK_EQ(credit_inflight_for(35000u, 2u, 120u), 4u);   // 35/16.7 = 2.1 -> ceil 3 -> +1
    CHECK_EQ(credit_inflight_for(35000u, 3u, 120u), 3u);   // 35/25.0 = 1.4 -> ceil 2 -> +1
    CHECK_EQ(credit_inflight_for(0u, 2u, 120u), 2u);       // 下界
    CHECK_EQ(credit_inflight_for(900u, 2u, 120u), 2u);     // 链路很干净也不低于 2
    CHECK_EQ(credit_inflight_for(240000u, 1u, 60u), 6u);   // 上界（k=1 极端慢链路）
    CHECK_EQ(credit_inflight_for(35000u, 0u, 120u), 6u);   // k 未知 -> 最宽松
    CHECK_EQ(credit_inflight_for(35000u, 2u, 0u), 6u);     // 刷新率未知 -> 最宽松
}

// --- 2) MGPU_INFLIGHT 解析 --------------------------------------------------
static void test_env_parse() {
    CHECK_EQ(credit_inflight_from_env(nullptr), 0u);
    CHECK_EQ(credit_inflight_from_env(""), 0u);
    CHECK_EQ(credit_inflight_from_env("0"), 0u);           // 0 = 自动
    CHECK_EQ(credit_inflight_from_env("-3"), 0u);
    CHECK_EQ(credit_inflight_from_env("abc"), 0u);
    CHECK_EQ(credit_inflight_from_env("1"), kCreditInflightMin);
    CHECK_EQ(credit_inflight_from_env("3"), 3u);
    CHECK_EQ(credit_inflight_from_env("4"), 4u);
    CHECK_EQ(credit_inflight_from_env("9"), kCreditInflightMax);
}

// --- 3) 关闭时永远不等（v1 默认行为）----------------------------------------
static void test_disabled() {
    CreditGate g;                                          // 默认 disabled
    CHECK(!g.enabled());
    for (uint64_t s = 1; s < 32; ++s) { CHECK(!g.must_wait(s, 0ull)); }
    CHECK(!g.armed());                                     // 关着就不锚定
}

// --- 4) 固定上限：基线锚定 + lag 判定 --------------------------------------
static void test_fixed_limit() {
    CreditGate g;
    g.set_enabled(true);
    g.set_fixed_limit(2u);
    CHECK_EQ(g.limit(), 2u);

    // 挂接瞬间：producer 已经发了 1000 帧，consumed 还是 0 -> 必须放行且锚定
    CHECK(!g.must_wait(1000ull, 0ull));
    CHECK(g.armed());
    CHECK_EQ(g.base_seq(), 1000ull);
    CHECK_EQ(g.base_consumed(), 0ull);

    CHECK(!g.must_wait(1001ull, 0ull));                    // lag 1 < 2
    CHECK(g.must_wait(1002ull, 0ull));                     // lag 2 >= 2 -> 等
    CHECK(!g.must_wait(1002ull, 1ull));                    // 消费端前进一格 -> 放行
    CHECK(g.must_wait(1003ull, 1ull));

    // consumed 回退（新会话把 df_presented_seq 清零）不得产生负 lag / 假放行
    CHECK(g.must_wait(1003ull, 0ull));

    // consumed 超过 next_seq（旧会话残留的更大水位）不得算出负数 -> lag 0
    CHECK(!g.must_wait(1003ull, 5000ull));
}

// --- 5) reset() 重新锚定（会话 / re-layout）--------------------------------
static void test_reset() {
    CreditGate g;
    g.set_enabled(true);
    g.set_fixed_limit(2u);
    CHECK(!g.must_wait(10ull, 0ull));
    CHECK(g.must_wait(12ull, 0ull));

    g.reset();                                             // 新会话
    CHECK(!g.must_wait(9000ull, 0ull));                    // 重新锚定，不等待
    CHECK_EQ(g.base_seq(), 9000ull);
    CHECK(g.must_wait(9002ull, 0ull));
}

// --- 6) 自动上限：link EMA 改变 limit --------------------------------------
static void test_auto_limit_from_link() {
    CreditGate g;
    g.set_enabled(true);
    g.set_rate(2u, 120u);
    CHECK_EQ(g.link_us(), kCreditLinkInitUs);              // 初始 35ms -> 4
    CHECK_EQ(g.limit(), 4u);

    for (int i = 0; i < 64; ++i) { g.note_link_us(8000u); } // 干净链路（8ms）
    CHECK(g.link_us() < 10000u);
    CHECK_EQ(g.limit(), 2u);                               // 8000/16667 -> 1 -> clamp 2

    for (int i = 0; i < 64; ++i) { g.note_link_us(120000u); }
    CHECK_EQ(g.limit(), 6u);                               // 慢链路 -> 上界

    g.note_link_us(0u);                                    // 0 样本被忽略
    CHECK(g.link_us() > 100000u);

    // k 变化立刻反映到 limit（换档时 producer 会重设 rate）
    CreditGate h;                                          // 同一条 35ms 链路
    h.set_enabled(true);
    h.set_rate(2u, 120u);
    CHECK_EQ(h.limit(), 4u);
    h.set_rate(1u, 120u);                                  // k 越小，允许的在飞越多
    CHECK_EQ(h.limit(), 6u);
    h.set_rate(4u, 120u);                                  // k 越大，窗口越窄
    CHECK_EQ(h.limit(), 3u);                               // 35/(4*8.33) = 1.05 -> ceil 2 -> 3
}

// --- 7) 等待统计 -----------------------------------------------------------
static void test_stats() {
    CreditGate g;
    g.set_enabled(true);
    g.set_fixed_limit(2u);
    CHECK_EQ(g.stats().waits, 0ull);

    g.note_wait(400u, false);
    g.note_wait(1200u, true);
    g.note_wait(0u, false);
    CHECK_EQ(g.stats().waits, 3ull);
    CHECK_EQ(g.stats().stalls, 1ull);
    CHECK_EQ(g.stats().wait_us_max, 1200u);
    CHECK_EQ(g.wait_us_avg(), 533u);                        // (400+1200+0)/3

    g.clear_stats();
    CHECK_EQ(g.stats().waits, 0ull);
    CHECK_EQ(g.wait_us_avg(), 0u);

    // 超时计数不清基线：reset() 不动统计（累计值跨会话可见）
    g.note_wait(700u, true);
    g.reset();
    CHECK_EQ(g.stats().stalls, 1ull);
}

// --- 8) 看门狗：连续超时计数（stall_row）------------------------------
static void test_stall_row() {
    CreditGate g;
    g.set_enabled(true);
    g.set_fixed_limit(2u);
    CHECK_EQ(g.stall_row(), 0u);
    g.note_wait(50000u, true);
    CHECK_EQ(g.stall_row(), 1u);
    g.note_wait(50000u, true);
    CHECK_EQ(g.stall_row(), 2u);
    g.note_wait(900u, false);                   // 成功放行 -> 清零
    CHECK_EQ(g.stall_row(), 0u);
    g.note_wait(50000u, true);
    g.clear_stall_row();                        // 消费端恢复 -> 显式清零
    CHECK_EQ(g.stall_row(), 0u);
    // 常量与 §26.9 的超时矩阵一致
    CHECK(kCreditStallRowMax >= 2u);
    CHECK(kCreditConsumerDeadUs >= 100000ull);
    // 50ms = 1.5 批：必须**大于**一批（33ms）的合法等待，否则每帧都判超时丢帧。
    CHECK(kCreditWaitTimeoutUs == 50000ull);
    CHECK(kCreditWaitTimeoutUs > 33000ull);
    CHECK(kCreditWaitTimeoutUs < kCreditConsumerDeadUs);   // 不能先于"消费端已死"判决
}

int main() {
    test_inflight_formula();
    test_env_parse();
    test_disabled();
    test_fixed_limit();
    test_reset();
    test_auto_limit_from_link();
    test_stats();
    test_stall_row();
    std::printf("test_credit_gate: %d passed, %d failed\n", g_pass, g_fail);
    return g_fail == 0 ? 0 : 1;
}
