// ============================================================================
//  tests/test_vblank_pll.cpp — V1 vblank 锁相（vblank_pll.h）纯核单测
//
//  验证 docs/rewrite/37 §3 V1 / 39 §2 的行为：
//   ① 未观测不锁相；首次观测把 next 定在 t0+P
//   ② 准时/容差内 advance 只前进一格
//   ③ **迟到跳格、绝不补帧**（1.6 格 → 跳 1；3.2 格 → 跳 3）
//   ④ 重复/倒退/半格内的观测被丢弃（GetFrameStatistics 会重复返回同一时刻）
//   ⑤ 慢速 PLL：周期有 0.1% 误差时，200 个观测后相位收敛（不漂）
//   ⑥ 单个坏样本（+3ms）不会把相位拽走超过 max_correction_ns
//   ⑦ 周期变更后必须重新锁相
//  纯核，Linux 直接跑。
// ============================================================================
#include <cmath>
#include <cstdint>
#include <cstdio>

#include "mgpu/runtime/vblank_pll.h"

static int g_fail = 0, g_pass = 0;
#define CHECK(c) do { if (c) { ++g_pass; } else { ++g_fail; \
    std::printf("FAIL %s:%d  %s\n", __FILE__, __LINE__, #c); } } while (0)

namespace {

using mgpu::runtime::VblankPll;
using mgpu::runtime::VblankPllConfig;
using Slot = mgpu::runtime::VblankPll::Slot;

constexpr int64_t kP = 8333333;      // 120Hz

int64_t abs64(int64_t v) { return (v < 0) ? -v : v; }
constexpr int64_t kTol = 400000;

VblankPll mk() {
    VblankPll v;
    VblankPllConfig c{};
    c.period_ns = kP;
    c.tolerance_ns = kTol;
    v.configure(c);
    return v;
}

// ① 未观测
void test_unlocked() {
    VblankPll v = mk();
    CHECK(!v.locked());
    CHECK(v.slot(123456) == Slot::Wait);
    CHECK(v.wait_ns(123456) == 0);
    CHECK(v.advance(123456).skipped == 0u);   // 没锁时 advance 不动
    CHECK(!v.locked());
}

// ② 首次观测 + 准时推进
void test_lock_and_ontime() {
    VblankPll v = mk();
    const int64_t t0 = 1000000000LL;
    v.observe(t0);
    CHECK(v.locked());
    CHECK(v.next_ns() == t0 + kP);

    // 距目标还有 2ms → Wait；到点 → Due
    CHECK(v.slot(v.next_ns() - 2000000) == Slot::Wait);
    CHECK(v.slot(v.next_ns()) == Slot::Due);
    CHECK(v.slot(v.next_ns() + kTol / 2) == Slot::Due);
    CHECK(v.slot(v.next_ns() + kTol * 2) == Slot::Late);

    const auto a = v.advance(v.next_ns());
    CHECK(!a.late);
    CHECK(a.skipped == 0u);
    CHECK(a.next_ns == t0 + 2 * kP);
    CHECK(v.presents() == 1u);
    CHECK(v.skips() == 0u);
}

// ③ 迟到跳格（绝不补帧）
void test_late_skip() {
    {
        VblankPll v = mk();
        const int64_t t0 = 0;
        v.observe(t0);
        // 在"下一格"之后 1.6 格才 present
        const int64_t now = v.next_ns() + (kP * 16) / 10;
        const auto a = v.advance(now);
        CHECK(a.late);
        CHECK(a.skipped == 1u);
        CHECK(a.next_ns == t0 + 3 * kP);       // 只吞掉 1 格，不追
        CHECK(v.skips() == 1u);
        CHECK(v.presents() == 1u);
    }
    {
        VblankPll v = mk();
        v.observe(0);
        const int64_t now = v.next_ns() + (kP * 32) / 10;
        const auto a = v.advance(now);
        CHECK(a.late);
        CHECK(a.skipped == 3u);
        CHECK(a.next_ns == 5 * kP);            // 2P 之后迟到 2.2 格 ⇒ 跳到 5P
        CHECK(a.next_ns > now);                // 关键：一定是**未来**的槽
    }
    {
        // 容差内不算迟到（±0.4ms 是噪声）
        VblankPll v = mk();
        v.observe(0);
        const auto a = v.advance(v.next_ns() + kTol - 1);
        CHECK(!a.late);
        CHECK(a.skipped == 0u);
    }
}

// ④ 重复/倒退/半格观测被丢弃
void test_duplicate_observations() {
    VblankPll v = mk();
    v.observe(1000);
    CHECK(v.observations() == 1u);
    const int64_t n1 = v.next_ns();
    v.observe(1000);                       // 重复
    CHECK(v.observations() == 1u);
    CHECK(v.next_ns() == n1);
    v.observe(999);                        // 倒退
    CHECK(v.observations() == 1u);
    v.observe(1000 + kP / 3);              // 半格内
    CHECK(v.observations() == 1u);
    CHECK(v.next_ns() == n1);
    v.observe(1000 + kP);                  // 整格 → 接受
    CHECK(v.observations() == 2u);
}

// ⑤ 慢速 PLL 收敛：真实周期比名义长 0.1% ⇒ 稳态下网格按真实周期推进、相位残差有界
void test_drift_convergence() {
    VblankPll v = mk();
    const int64_t real_p = kP + kP / 1000;      // +0.1%
    int64_t true_edge = 0;
    v.observe(true_edge);
    true_edge += real_p;

    int64_t worst_resid = 0, worst_period_err = 0;
    int64_t prev_next = v.next_ns();
    for (int i = 0; i < 300; ++i) {
        v.observe(true_edge);                       // 观测到真实边沿
        const int64_t resid = abs64(v.next_ns() - true_edge);
        v.advance(v.next_ns());                     // 这一格按时 present
        if (i > 60) {
            worst_resid = std::max(worst_resid, resid);
            worst_period_err = std::max(worst_period_err,
                                        abs64(v.next_ns() - prev_next - real_p));
        }
        prev_next = v.next_ns();
        true_edge += real_p;
    }
    // 网格跟着真实周期走（不是硬锁在名义 P 上），且残差远小于半格
    CHECK(worst_period_err < 5000);              // 5µs：eq 时每格 = P + corr
    CHECK(worst_resid < 1000000);                // 1ms：稳态相位残差
    CHECK(v.skips() == 0u);                      // 全程没有迟到
}

// ⑥ 坏样本不许拽走相位
void test_bad_sample_clamped() {
    VblankPll v = mk();
    v.observe(0);
    const int64_t n1 = v.next_ns();
    v.observe(n1 + 3000000);                 // +3ms 的坏样本
    const int64_t moved = v.next_ns() - n1;   // observe 只挪相位，不推格
    CHECK(abs64(moved) <= 250000);      // max_correction_ns
    CHECK(abs64(v.last_correction_ns()) <= 250000);
}

// ⑦ 周期变更 → 重新锁相
void test_period_change_relocks() {
    VblankPll v = mk();
    v.observe(1000);
    CHECK(v.locked());
    v.set_period_ns(16666667);               // 60Hz
    CHECK(!v.locked());
    v.observe(2000000);
    CHECK(v.locked());
    CHECK(v.next_ns() == 2000000 + 16666667);
}

// ⑧ vblank 格 + 步长（66 §5.2）：只换 stride（k）不得失锁，相位保持不变；grid 变化才重锁
void test_grid_stride_phase_preserved() {
    VblankPll v = mk();
    v.set_grid_stride(kP, 1);
    const int64_t t0 = 1000000000LL;
    v.observe(t0);
    CHECK(v.locked());
    const int64_t n1 = v.next_ns();
    CHECK(n1 == t0 + kP);
    v.set_grid_stride(kP, 4);               // k=4：只改步长
    CHECK(v.locked());
    CHECK(v.next_ns() == n1);               // 相位不动
    CHECK(v.config().period_ns == 4 * kP);
    const auto a = v.advance(n1);
    CHECK(!a.late);
    CHECK(a.next_ns == n1 + 4 * kP);
    v.set_grid_stride(kP, 2);               // k=2：再次换步长
    CHECK(v.locked());
    CHECK(v.next_ns() == n1 + 4 * kP);      // 相位仍连续
    const auto b = v.advance(n1 + 4 * kP);
    CHECK(b.next_ns == n1 + 6 * kP);
    v.set_grid_stride(2 * kP, 2);           // 面板/网格变了 → 重锁
    CHECK(!v.locked());
}

}  // namespace

int main() {
    test_unlocked();
    test_lock_and_ontime();
    test_late_skip();
    test_duplicate_observations();
    test_drift_convergence();
    test_bad_sample_clamped();
    test_period_change_relocks();
    test_grid_stride_phase_preserved();
    std::printf("vblank_pll: %d passed, %d failed\n", g_pass, g_fail);
    return g_fail == 0 ? 0 : 1;
}
