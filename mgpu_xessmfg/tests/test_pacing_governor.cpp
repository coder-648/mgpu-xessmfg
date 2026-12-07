// ============================================================================
//  mgpu_xessmfg / tests / test_pacing_governor.cpp
//
//  29_XEFG_PACING_TAKEOVER §12.6 的双卡安全治理器（纯逻辑）：
//   · requested=false -> 恒 false，并 reset；
//   · 过载(backlog>=hi 或 ack 停滞)连续 over_windows -> 暂停；
//   · 暂停后空闲(backlog<=lo 且不停滞)连续 ok_windows -> 恢复；
//   · 迟滞：单拍抖动不翻转。
// ============================================================================
#include <cstdio>
#include <cstdint>
#include "mgpu/runtime/pacing_governor.h"

using namespace mgpu::runtime;

static int g_fail = 0, g_pass = 0;
#define CHECK(c) do { if (c) { ++g_pass; } else { ++g_fail; \
    std::printf("FAIL %s:%d %s\n", __FILE__, __LINE__, #c); } } while (0)

// 1) 未请求 takeover -> 恒不允许
static void test_not_requested() {
    PacingGovernor g;
    for (int i = 0; i < 20; ++i) {
        CHECK(!g.update(PacingGovernor::Inputs{0u, 0u, 0ull}, false));
    }
    CHECK(!g.paused());
}

// 2) 请求 + 空闲 -> 允许且保持
static void test_requested_idle() {
    PacingGovernor g;
    for (int i = 0; i < 20; ++i) {
        PacingGovernor::Inputs in{}; in.backlog = 0u; in.ack_age_ms = 30u;
        CHECK(g.update(in, true));
    }
}

// 3) 过载连续 over_windows 才暂停（迟滞）
static void test_overload_pause() {
    PacingGovernorConfig cfg; cfg.over_windows = 2u;
    PacingGovernor g(cfg);
    PacingGovernor::Inputs over{}; over.backlog = 5u; over.ack_age_ms = 30u;
    CHECK(g.update(over, true));   // 第 1 拍过载：还允许
    CHECK(!g.update(over, true));  // 第 2 拍：暂停
    CHECK(g.paused());
}

// 4) ack 停滞也算过载
static void test_stall_pause() {
    PacingGovernorConfig cfg; cfg.over_windows = 1u;
    PacingGovernor g(cfg);
    PacingGovernor::Inputs stall{}; stall.backlog = 0u; stall.ack_age_ms = 500u;
    CHECK(!g.update(stall, true));
    CHECK(g.paused());
}

// 5) 暂停后空闲连续 ok_windows 才恢复
static void test_resume() {
    PacingGovernorConfig cfg; cfg.over_windows = 1u; cfg.ok_windows = 3u;
    PacingGovernor g(cfg);
    PacingGovernor::Inputs over{}; over.backlog = 9u;
    CHECK(!g.update(over, true));      // 立即暂停
    CHECK(g.paused());
    PacingGovernor::Inputs idle{}; idle.backlog = 0u; idle.ack_age_ms = 20u;
    CHECK(!g.update(idle, true));      // 空闲 1 拍：仍暂停
    CHECK(!g.update(idle, true));      // 空闲 2 拍：仍暂停
    CHECK(g.update(idle, true));       // 空闲 3 拍：恢复
    CHECK(!g.paused());
}

// 6) 抖动不翻转：过载 1 拍后回到空闲，over_run 被清零
static void test_jitter_no_flip() {
    PacingGovernorConfig cfg; cfg.over_windows = 2u;
    PacingGovernor g(cfg);
    PacingGovernor::Inputs over{}; over.backlog = 5u;
    PacingGovernor::Inputs idle{}; idle.backlog = 0u; idle.ack_age_ms = 10u;
    CHECK(g.update(over, true));       // over_run=1
    CHECK(g.update(idle, true));       // over_run 清零
    CHECK(g.update(over, true));       // over_run=1（未达 2）
    CHECK(!g.paused());
}

int main() {
    test_not_requested();
    test_requested_idle();
    test_overload_pause();
    test_stall_pause();
    test_resume();
    test_jitter_no_flip();
    std::printf("pacing_governor: %d passed, %d failed\n", g_pass, g_fail);
    return g_fail == 0 ? 0 : 1;
}
