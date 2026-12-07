// ============================================================================
//  mgpu_xessmfg / tests / test_p2_infra.cpp
//
//  P2 地基（纯逻辑，无需 Windows/D3D）：
//   · `xm::pick_next_key()`：newest vs FIFO 的选取 + 跳跃量（26.12 / 26.14-2）
//   · `PreparedRing`：深度 2、SPSC、满时丢新帧并回报被丢 seq（26.4 / 26.6-6）
// ============================================================================
#include <cstdio>
#include <cstdint>
#include "mgpu/transport/acquire_policy.h"
#include "mgpu/runtime/prepared_ring.h"
#include "mgpu/core/decide.h"
#include "mgpu/runtime/smooth_stats.h"
#include "mgpu/runtime/present_budget.h"

using namespace mgpu::fg;

static int g_fail = 0, g_pass = 0;
#define CHECK(c) do { if (c) { ++g_pass; } else { ++g_fail; \
    std::printf("FAIL %s:%d %s\n", __FILE__, __LINE__, #c); } } while (0)
#define CHECK_EQ(a, b) do { auto _a = (a); auto _b = (b); if (_a == _b) { ++g_pass; } else { \
    ++g_fail; std::printf("FAIL %s:%d %s(%lld)!=%s(%lld)\n", __FILE__, __LINE__, \
    #a, (long long)_a, #b, (long long)_b); } } while (0)

// --- 1) acquire 策略：newest 取最大、fifo 取最小 ------------------------------
static void test_pick_newest_vs_fifo() {
    // 16 槽，只有 4 个在飞：keys 100,101,102,103（模拟“落后 3 帧”）
    uint64_t keys[16]{}; bool pres[16]{};
    keys[2] = 100; pres[2] = true;
    keys[3] = 101; pres[3] = true;
    keys[4] = 102; pres[4] = true;
    keys[5] = 103; pres[5] = true;

    auto newest = xm::pick_next_key(keys, pres, 16, 100ull, false);
    CHECK(newest.found);
    CHECK_EQ(newest.key, 103ull);
    CHECK_EQ(newest.idx, 5u);
    CHECK_EQ(newest.jump, 2ull);          // 跳了 101/102

    auto fifo = xm::pick_next_key(keys, pres, 16, 100ull, true);
    CHECK(fifo.found);
    CHECK_EQ(fifo.key, 101ull);           // 严格下一个
    CHECK_EQ(fifo.idx, 3u);
    CHECK_EQ(fifo.jump, 0ull);            // 不跳

    // fifo：101/102 都被覆盖（不存在）-> 只能跳到 103，并如实报 jump=2
    pres[3] = false; pres[4] = false;
    auto fifo2 = xm::pick_next_key(keys, pres, 16, 100ull, true);
    CHECK(fifo2.found);
    CHECK_EQ(fifo2.key, 103ull);
    CHECK_EQ(fifo2.jump, 2ull);

    // 第一次消费（last==0）不算跳
    auto first = xm::pick_next_key(keys, pres, 16, 0ull, true);
    CHECK(first.found);
    CHECK_EQ(first.key, 100ull);
    CHECK_EQ(first.jump, 0ull);

    // 没有新东西
    auto none = xm::pick_next_key(keys, pres, 16, 103ull, true);
    CHECK(!none.found);
}

// --- 2) PreparedRing：深度 2 / FIFO 顺序 / 满时丢新帧 ------------------------
static void test_prepared_ring() {
    PreparedRing r;
    CHECK(r.empty());
    CHECK_EQ(r.size(), 0u);

    Prepared a{}; a.seq = 1; a.sink_idx = 0;
    Prepared b{}; b.seq = 2; b.sink_idx = 1;
    CHECK(r.try_push(a));
    CHECK(r.try_push(b));
    CHECK_EQ(r.size(), 2u);
    CHECK(r.full());

    // 满 -> 丢新帧，回报它的 seq（调用方据此 ack/推进 consumed）
    Prepared c{}; c.seq = 3;
    uint64_t dropped = 0;
    CHECK(!r.try_push_or_drop(c, dropped));
    CHECK_EQ(dropped, 3ull);
    CHECK_EQ(r.dropped(), 1ull);
    CHECK_EQ(r.size(), 2u);              // 老的两帧还在

    // B 按 FIFO 取：先 1 后 2
    Prepared out{};
    CHECK(r.pop(out));
    CHECK_EQ(out.seq, 1ull);
    CHECK(r.pop(out));
    CHECK_EQ(out.seq, 2ull);
    CHECK(!r.pop(out));                  // 空
    CHECK_EQ(r.size(), 0u);

    // 取出后又可以推
    CHECK(r.try_push_or_drop(c, dropped));
    CHECK_EQ(r.pushed(), 3ull);
    CHECK_EQ(r.popped(), 2ull);

    r.reset();
    CHECK(r.empty());
    CHECK_EQ(r.dropped(), 0ull);
    CHECK_EQ(r.pushed(), 0ull);
}

// --- 3) Prepared 的默认值与“颜色+MV 绑定”的语义 ------------------------------
static void test_prepared_defaults() {
    Prepared p{};
    CHECK_EQ(p.up_idx, kNoUpscale);
    CHECK(!p.valid);
    CHECK(p.sink == nullptr);
    CHECK_EQ(kPreparedRingDepth, 2u);
}


// --- 4) 档位决策：w 用 GPU 工作量 + cap 区间迟滞（原版 040 语义）-----------
static void test_k_decide_band() {
    using namespace mgpu::fg;
    // w = 每输入帧 GPU 工作量：DLAA 35~40fps 场景 ≈ 25ms -> k=3
    CHECK_EQ(k_from_w(25.0, 120.0, 0.85, 2u, 6u), 3u);
    CHECK_EQ(k_from_w(20.0, 120.0, 0.85, 2u, 6u), 3u);   // ceil(2.04)
    CHECK_EQ(k_from_w(16.7, 120.0, 0.85, 2u, 6u), 2u);   // ceil(1.70)
    CHECK_EQ(k_from_w(33.0, 120.0, 0.85, 2u, 6u), 4u);   // 30fps 的 GPU 忙时

    // cap 区间：lo=45, hi=60 -> k_lo=round(120/60)=2, k_hi=round(120/45)=3
    uint32_t klo = 0, khi = 0; bool ok = false;
    k_cap_band(120.0, 2u, 6u, 45.0, 60.0, klo, khi, ok);
    CHECK(ok);
    CHECK_EQ(klo, 2u);
    CHECK_EQ(khi, 3u);
    // 已选 3：即使某个 w 样本算出 4，也不能升档（区间内保持不动 = 迟滞）
    CHECK_EQ(k_decide(33.0, 120.0, 0.85, 2u, 6u, 3u, 45.0, 60.0), 3u);
    // 已选 2：保持
    CHECK_EQ(k_decide(16.7, 120.0, 0.85, 2u, 6u, 2u, 45.0, 60.0), 2u);
    // 已选 4：在区间外 -> 按 w 重算（33ms -> 4）
    CHECK_EQ(k_decide(33.0, 120.0, 0.85, 2u, 6u, 4u, 45.0, 60.0), 4u);
    // 没有 cap（lo/hi=0）：直接按 w
    CHECK_EQ(k_decide(25.0, 120.0, 0.85, 2u, 6u, 4u, 0.0, 0.0), 3u);
    // 区间塌缩成单点：精确跟随
    k_cap_band(120.0, 2u, 6u, 60.0, 60.0, klo, khi, ok);
    CHECK(ok);
    CHECK_EQ(klo, 2u);
    CHECK_EQ(khi, 2u);
    // 单点区间 [2,2]：cur=2 保持；cur=3 在区间外 -> 按 w 重算
    CHECK_EQ(k_decide(25.0, 120.0, 0.85, 2u, 6u, 2u, 60.0, 60.0), 2u);
    CHECK_EQ(k_decide(25.0, 120.0, 0.85, 2u, 6u, 3u, 60.0, 60.0), 3u);
}


// --- 5) 平滑度量化（呈现间隔统计）-----------------------------------------
static void test_smooth_stats() {
    using mgpu::runtime::SmoothStats;
    SmoothStats st;
    // 完美 60Hz：17 个采样点 -> 16 个间隔，全部 16.667ms
    for (int i = 0; i < 17; ++i) { st.on_present(1000.0 + i * (1000.0 / 60.0)); }
    CHECK_EQ(st.pending(), 17u);
    auto a = st.take(1000.0 / 60.0);
    CHECK_EQ(a.n, 16u);
    CHECK(std::fabs(a.p50 - 16.6667) < 0.01);
    CHECK(std::fabs(a.mean - 16.6667) < 0.01);
    CHECK(a.jitter < 0.001);
    CHECK(a.hit == 0u);
    CHECK(std::fabs(a.score - 1.0) < 0.001);
    CHECK_EQ(st.pending(), 0u);          // take 已清空
    CHECK_EQ(st.take(16.667).n, 0u);

    // 一次 2 倍间隔的顿挫（33.3ms）：p99/max 抓得到，hit=1
    SmoothStats s2;
    double t = 0.0;
    for (int i = 0; i < 10; ++i) {
        t += (i == 5) ? 33.333 : 16.667;
        s2.on_present(t);
    }
    auto b = s2.take(16.667);
    CHECK_EQ(b.n, 9u);                     // 10 个采样点 -> 9 个间隔（第 1 个点没有前驱）
    CHECK(b.hit >= 1u);
    CHECK(b.max > 33.0);
    CHECK(b.score > 1.3);

    // 8/25 交替（平均仍是 16.5ms）：平均帧率骗人，jitter/cv/score 不骗人
    SmoothStats s3;
    double u = 0.0;
    for (int i = 0; i < 21; ++i) {
        u += (i % 2 == 0) ? 8.0 : 25.0;
        s3.on_present(u);
    }
    auto d = s3.take(16.667);
    CHECK(std::fabs(d.mean - 16.5) < 0.6);
    CHECK(d.jitter > 8.0);
    CHECK(d.cv > 0.4);
    CHECK(d.score > 1.4);
}


// 自参照口径（target=0）：稳定节奏不应被算成顿挫（第一版把 1/(hz*k) 当目标的 bug）
static void test_smooth_ref() {
    using mgpu::runtime::SmoothStats;
    SmoothStats s4;
    double ww = 0.0;
    for (int i = 0; i < 11; ++i) { ww += 27.0; s4.on_present(ww); }
    auto e = s4.take(0.0);
    CHECK_EQ(e.n, 10u);
    CHECK(e.hit == 0u);
    CHECK(std::fabs(e.ref - 27.0) < 0.01);
    CHECK(std::fabs(e.score - 1.0) < 0.001);

    // 同一组数据，外部 target=2.78ms（错误口径）会把每个间隔都算成 hit —— 复现旧 bug
    SmoothStats s5;
    double zz = 0.0;
    for (int i = 0; i < 11; ++i) { zz += 27.0; s5.on_present(zz); }
    auto f = s5.take(2.78);
    CHECK_EQ(f.hit, 10u);
}


// --- 6) frameRenderTime 整形（移植 1.3.3 rt_auto_feed_ms，§26.20）--------------
static void test_present_budget() {
    using mgpu::runtime::PresentBudget;
    using mgpu::runtime::InputIntervalRing;
    const double vb = 1000.0 / 120.0;      // 8.3333

    // 无输入样本 -> 就是 plan = n*vblank
    PresentBudget b;
    CHECK(std::fabs(b.update(3, vb, 0.0) - 25.0) < 0.01);

    // 35fps（28.1ms）：从 25.0 按 +0.5ms/批 爬，停在迟滞带（离目标 <=0.8ms）内，绝不超过目标
    PresentBudget c;
    (void)c.update(3, vb, 25.0);
    CHECK(std::fabs(c.update(3, vb, 28.1) - 25.5) < 0.01);   // 单批只 +0.5
    for (int i = 0; i < 10; ++i) { (void)c.update(3, vb, 28.1); }
    CHECK(c.feed() >= 27.3);
    CHECK(c.feed() <= 28.1 + 0.001);                          // 永不超过目标
    CHECK(std::fabs(c.feed() - 28.1) <= 0.81);                // 落在迟滞带内
    // 迟滞：之后的抖动不再改变它
    const double held = c.feed();
    CHECK(std::fabs(c.update(3, vb, held + 0.5) - held) < 0.01);
    CHECK(std::fabs(c.update(3, vb, held - 0.5) - held) < 0.01);

    // 39~40fps（25.2ms）落在 2% 死区里 -> 钉在 plan=25.0（不抖）
    PresentBudget d;
    (void)d.update(3, vb, 25.0);
    for (int i = 0; i < 5; ++i) { (void)d.update(3, vb, 25.2); }
    CHECK(std::fabs(d.feed() - 25.0) < 0.01);
    // 25.4ms（39.4fps）仍在 2% 死区（<25.5）内 -> 还是 25.0
    CHECK(std::fabs(d.update(3, vb, 25.4) - 25.0) < 0.01);
    // 25.9ms 超出 ±0.8ms 迟滞带 -> 只放宽一小步（+0.5），不是一步跳到 25.9
    CHECK(std::fabs(d.update(3, vb, 25.9) - 25.5) < 0.01);
    // 25.6ms 仍在迟滞带内（|25.6-25.5|=0.1）-> 完全不动
    CHECK(std::fabs(d.update(3, vb, 25.6) - 25.5) < 0.01);

    // 收窄立即生效（不会过量请求）
    PresentBudget e;
    for (int i = 0; i < 10; ++i) { (void)e.update(3, vb, 33.3); }
    CHECK(std::fabs(e.update(3, vb, 25.0) - 25.0) < 0.01);

    // 输入间隔环：中位（偶数取上中位）+ 均值（单样本夹到 3x 中位）
    InputIntervalRing r;
    for (int i = 0; i < 10; ++i) { r.push(25.0); }
    r.push(33.0); r.push(33.0); r.push(33.0); r.push(33.0);
    CHECK_EQ(r.samples(), 14u);
    CHECK(std::fabs(r.median() - 25.0) < 0.01);
    r.push(300.0);                                  // hitch：只被夹到 75，不会买一堆帧
    CHECK(r.mean() < 60.0);
    CHECK(std::fabs(r.last() - 300.0) < 0.01);
}

int main() {
    test_pick_newest_vs_fifo();
    test_prepared_ring();
    test_prepared_defaults();
    test_k_decide_band();
    test_smooth_stats();
    test_smooth_ref();
    test_present_budget();
    std::printf("test_p2_infra: %d passed, %d failed\n", g_pass, g_fail);
    return g_fail == 0 ? 0 : 1;
}
