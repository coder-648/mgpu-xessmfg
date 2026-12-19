// ============================================================================
//  tests/test_pair_rate.cpp — 配对率统计口径（pair_rate.h）
//
//  回归对象（2026-12-12 真机）：
//   · `misses=27397` / `13438` 在**一秒**内 —— 忙轮询每个迭代都 +1（实际只错 ~30 帧）；
//   · `cum` 会话累计不复位 ⇒ 一秒异常后永远 `PAIR_LOW`（rate 已回到 100%）。
// ============================================================================
#include <cstdint>
#include <cstdio>
#include "mgpu/runtime/pair_rate.h"

using namespace mgpu::fg;

static int g_fail = 0, g_pass = 0;
#define CHECK(c) do { if (c) { ++g_pass; } else { ++g_fail; \
    std::printf("FAIL %s:%d  %s\n", __FILE__, __LINE__, #c); } } while (0)
#define CHECK_EQ(a,b) do { auto _a=(a); auto _b=(b); if (_a==_b) { ++g_pass; } else { \
    std::printf("FAIL %s:%d  %s(%lld)!=%s(%lld)\n", __FILE__,__LINE__,\
    #a,(long long)_a,#b,(long long)_b); ++g_fail; } } while (0)

static bool near(double a, double b) { return (a - b) < 0.01 && (b - a) < 0.01; }

// ① MissGate：同一颜色只记一次（消灭"每迭代 +1"）
static void test_miss_gate() {
    MissGate g;
    CHECK(!g.allow(0ull));       // 还没有颜色
    CHECK(g.allow(1001ull));     // 新颜色，第一次失败 ⇒ 计
    CHECK(!g.allow(1001ull));    // 同一帧重复轮询 ⇒ 不计
    CHECK(!g.allow(1001ull));
    CHECK(g.allow(1002ull));     // 下一个颜色
    CHECK(!g.allow(1002ull));
    g.reset();
    CHECK(g.allow(1001ull));     // 复位后可再计
    // 忙轮询 3000 次同一帧 ⇒ 只算 1
    MissGate g2;
    uint64_t n = 0ull;
    for (int i = 0; i < 3000; ++i) { if (g2.allow(7ull)) { ++n; } }
    CHECK_EQ(n, 1ull);
}

// ② 单窗口 / 滚动 / 累计
static void test_rates() {
    PairRate r;
    CHECK(near(r.window_pct(), 100.0));   // 无样本视为 100
    r.add(30u, 0u, 2u);
    CHECK(near(r.window_pct(), 100.0));
    CHECK(near(r.rolling_pct(10), 100.0));
    r.add(0u, 30u, 0u);                   // 坏一秒
    CHECK(near(r.window_pct(), 0.0));
    CHECK(near(r.rolling_pct(2), 50.0));  // (30+0)/(30+30)
    // 之后 10 秒全好：滚动 10 s 恢复 100%，会话累计仍低（这就是要分开的原因）
    for (int i = 0; i < 10; ++i) { r.add(30u, 0u, 0u); }
    CHECK(near(r.rolling_pct(10), 100.0));
    CHECK(r.cum_pct() > 90.0 && r.cum_pct() < 100.0);   // 330/360 = 91.7%
    CHECK_EQ(r.hit_total(), 330ull);
    CHECK_EQ(r.miss_total(), 30ull);
    CHECK_EQ(r.dup_total(), 2ull);
}

// ③ 环形回绕：只保留最近 kRing 个窗口
static void test_ring_wrap() {
    PairRate r;
    for (unsigned i = 1; i <= PairRate::kRing + 20u; ++i) {
        r.add(10u, (i <= 20u) ? 100u : 0u, 0u);   // 最早的 20 窗很差
    }
    CHECK_EQ(r.windows(), PairRate::kRing);
    // 最近 60 窗全是 10/0 ⇒ 滚动 60 = 100%
    CHECK(near(r.rolling_pct(60), 100.0));
    // 会话累计仍含最早的坏窗口
    CHECK(r.cum_pct() < 100.0);
}

// ④ 真机回放：修复前 vs 修复后同一事件的计数
static void test_replay_real_run() {
    // 修复前：一秒内 hits=37、misses=27397（忙轮询）
    PairRate bad;
    bad.add(37u, 27397u, 11u);
    CHECK(bad.window_pct() < 1.0);
    // 修复后：同样一秒，MissGate 只允许 ≤ fps 次（30）
    PairRate fixed;
    MissGate g;
    uint64_t mis = 0ull;
    for (int i = 0; i < 27397; ++i) { if (g.allow(4242ull)) { ++mis; } }
    fixed.add(37u, mis, 11u);
    CHECK_EQ(mis, 1ull);                  // 同一颜色 ⇒ 只 1 次
    CHECK(fixed.window_pct() < 99.8);     // 仍然是"坏窗口"，但分母不再荒谬
    // 之后恢复：滚动 10 s 回 100%
    for (int i = 0; i < 10; ++i) { fixed.add(37u, 0u, 0u); }
    CHECK(near(fixed.rolling_pct(10), 100.0));
}

int main() {
    test_miss_gate();
    test_rates();
    test_ring_wrap();
    test_replay_real_run();
    std::printf("%s: pass=%d fail=%d\n", g_fail ? "FAIL" : "OK", g_pass, g_fail);
    return g_fail ? 1 : 0;
}
