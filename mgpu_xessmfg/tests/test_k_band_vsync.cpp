// ============================================================================
//  tests/test_k_band_vsync.cpp — V2 vsync 带 k 环（k_band_vsync.h）纯核单测
//
//  验证 docs/rewrite/37 §3 V2 / 39 §2 的行为：
//   ① 温度门/无输入：不动
//   ② 首次：k = ceil(C/in) 并夹到 [k_min,k_max]；一定 reset（重锚）
//   ③ 带内（k·in ∈ [0.92C, C]）：Hold
//   ④ 低于下沿连续 N 窗 + dwell 到 → Up（补足）
//   ⑤ 高于上沿 → Down（防超供）
//   ⑥ 滞回：Up 之后比例落在 (hi, hi+hyst] 里**不**降档（k=3↔4 不抖）
//   ⑦ 顶到 k_max 仍欠供 → Saturated（不动）；k_min 仍超供 → Saturated
//   ⑧ dwell 未到 → Pending（方向已定但不动作）
//   ⑨ 不变量：cap_hz·k == C，period_ns == 1e9/C（T 固定，不随 k 变）
//  纯核，Linux 直接跑。
// ============================================================================
#include <cmath>
#include <cstdint>
#include <cstdio>

#include "mgpu/runtime/k_band_vsync.h"

static int g_fail = 0, g_pass = 0;
#define CHECK(c) do { if (c) { ++g_pass; } else { ++g_fail; \
    std::printf("FAIL %s:%d  %s\n", __FILE__, __LINE__, #c); } } while (0)

namespace {

using mgpu::runtime::VsyncBand;
using mgpu::runtime::VsyncBandConfig;
using Action = mgpu::runtime::VsyncBand::Action;
using Why = mgpu::runtime::VsyncBand::Why;

constexpr int64_t kWin = 100000000LL;   // 100ms 窗口

VsyncBandConfig cfg(double hyst = 0.05, int64_t dwell_ms = 300) {
    VsyncBandConfig c{};
    c.c_hz = 120.0;
    c.k_min = 2u;
    c.k_max = 4u;
    c.lo = 0.92;
    c.hi = 1.00;
    c.hyst = hyst;
    c.windows = 3u;
    c.dwell_ns = dwell_ms * 1000000LL;
    c.warm_outputs = 300ull;
    c.warm_batches = 10u;
    c.allow_down = true;   // 多数用例验"降档路径"；默认配置是 false（见 ⑪）
    return c;
}

struct Sim {
    VsyncBand b;
    int64_t t = 0;
    explicit Sim(const VsyncBandConfig& c) { b.configure(c); }
    VsyncBand::Output step(double in_hz, bool want = true) {
        VsyncBand::Input i{};
        i.now_ns = t;
        i.in_hz = in_hz;
        i.outputs = 100000ull;
        i.batches = 50u;
        i.want_run = want;
        t += kWin;
        return b.step(i);
    }
    VsyncBand::Output run(double in_hz, int n) {
        VsyncBand::Output o{};
        for (int k = 0; k < n; ++k) { o = step(in_hz); }
        return o;
    }
};

// ① 温度门
void test_warm() {
    VsyncBand b;
    b.configure(cfg());
    VsyncBand::Input i{};
    i.now_ns = 0;
    i.in_hz = 30.0;
    i.outputs = 10ull;          // 不够暖
    i.batches = 2u;
    const auto o = b.step(i);
    CHECK(o.why == Why::Warm);
    CHECK(o.k == 2u);           // 没动
    CHECK(!o.reset);
    VsyncBand::Input z{};
    z.now_ns = kWin; z.in_hz = 0.0; z.outputs = 99999ull; z.batches = 99u;
    CHECK(b.step(z).why == Why::Warm);
}

// ② 首次 k = ceil(C/in)
void test_start() {
    struct Case { double in; uint32_t k; };
    const Case cases[] = {
        { 100.0, 2u },   // ceil(1.2)=2
        { 60.0,  2u },
        { 40.0,  3u },
        { 30.0,  4u },
        { 29.0,  4u },   // ceil(4.14)=5 → clamp 4
        { 20.0,  4u },
    };
    for (const auto& c : cases) {
        Sim s(cfg());
        const auto o = s.step(c.in);
        CHECK(o.action == Action::Start);
        CHECK(o.reset);
        CHECK(o.k == c.k);
        CHECK(std::fabs(static_cast<double>(o.period_ns) - 8333333.0) <= 1.0);
    }
}

// ③ 带内 Hold
void test_hold_in_band() {
    Sim s(cfg());
    s.step(30.0);                         // → k=4
    const auto o = s.run(30.0, 20);       // 4*30/120 = 1.00（上沿，算带内）
    CHECK(o.why == Why::Hold);
    CHECK(o.k == 4u);
    CHECK(o.in_band);
    CHECK(!o.reset);
    CHECK(s.run(28.8, 10).why == Why::Hold);   // 4*28.8/120 = 0.96
}


// ④ 欠供 → Up
void test_up_when_low() {
    Sim s(cfg(0.05, 300));
    s.step(40.0);                        // k=3, ratio=1.00
    CHECK(s.b.k() == 3u);
    // in 掉到 32 → 3*32/120 = 0.80 < 0.92，连续 3 窗 + dwell(300ms) 后升到 4
    CHECK(s.step(32.0).why == Why::Pending);
    s.step(32.0);
    const auto o = s.step(32.0);         // 第 3 窗（t=300ms，dwell 到）
    CHECK(o.action == Action::Up);
    CHECK(o.k == 4u);
    CHECK(o.reset);
    CHECK(o.ratio > 0.92);               // 换档后 4*32/120 = 1.067
}

// ⑤ 超供 → Down
void test_down_when_high() {
    Sim s(cfg());
    s.step(30.0);                        // k=4, ratio=1.00
    s.step(40.0); s.step(40.0);          // 4*40/120 = 1.333 > 1.00
    const auto o = s.step(40.0);
    CHECK(o.action == Action::Down);
    CHECK(o.k == 3u);                    // 3*40/120 = 1.00 带内
    CHECK(o.reset);
}

// ⑥ 滞回：(hi, hi+hyst] 里不降档
void test_hysteresis() {
    Sim s(cfg());
    s.step(40.0);                        // k=3
    s.run(32.0, 3);                      // Up → k=4
    CHECK(s.b.k() == 4u);
    const auto o = s.run(31.0, 20);      // 4*31/120 = 1.033 ∈ (1.00, 1.05]
    CHECK(o.k == 4u);                    // 滞回：不降
    CHECK(!o.reset);
    CHECK(s.run(30.0, 20).k == 4u);      // 回到带内依然稳
}

// ⑦ 饱和
void test_saturated() {
    {
        Sim s(cfg());
        s.step(29.0);                    // k=4（k_max）
        const auto o = s.run(24.0, 20);   // 4*24/120 = 0.80 一直欠供
        CHECK(o.k == 4u);
        CHECK(o.why == Why::Saturated);
        CHECK(!o.reset);
    }
    {
        Sim s(cfg());
        s.step(60.0);                    // k=2（k_min）
        const auto o = s.run(100.0, 20);  // 2*100/120 = 1.667 一直超供
        CHECK(o.k == 2u);
        CHECK(o.why == Why::Saturated);
    }
}

// ⑧ dwell 未到 → Pending
void test_dwell_pending() {
    Sim s(cfg(0.05, 5000));              // dwell 5s
    s.step(40.0);                        // k=3，t=100ms
    s.step(32.0); s.step(32.0);
    const auto o = s.step(32.0);         // 3 窗但 dwell 没到
    CHECK(o.why == Why::Pending);
    CHECK(o.k == 3u);
}

// ⑨ 不变量 + 同一窗口内不累加
void test_invariants() {
    for (uint32_t k = 2u; k <= 4u; ++k) {
        VsyncBandConfig c = cfg();
        c.k_min = k; c.k_max = k;        // 锁死
        Sim t(c);
        t.step(30.0);
        CHECK(std::fabs(t.b.cap_hz() - 120.0 / static_cast<double>(k)) < 1e-9);
        CHECK(std::fabs(t.b.cap_hz() * static_cast<double>(t.b.k()) - 120.0) < 1e-9);
    }
    // 同一窗口内重复 step 不推进 streak
    VsyncBand b;
    b.configure(cfg(0.05, 0));
    VsyncBand::Input i{};
    i.in_hz = 40.0; i.outputs = 99999ull; i.batches = 99u; i.now_ns = 0;
    b.step(i);                           // Start k=3
    i.in_hz = 32.0;
    for (int n = 0; n < 5; ++n) { i.now_ns = kWin; b.step(i); }   // 同一窗口
    CHECK(b.k() == 3u);                  // 没换档
    i.now_ns = kWin * 3; b.step(i);
    i.now_ns = kWin * 4;
    const auto o = b.step(i);            // 第 3 个不同窗口
    CHECK(o.action == Action::Up);
    CHECK(b.k() == 4u);
}

// want_run=false 不动
void test_not_running() {
    Sim s(cfg());
    s.step(30.0);
    const auto o = s.step(10.0, /*want=*/false);
    CHECK(o.why == Why::Warm);
    CHECK(o.k == 4u);
}


// ⑩ 目标态死区（真机 2026-12-10）：供给被 credit/Present 回压钉在 cap=C/k 时
//    ratio 恒为 1.000，这是**目标态**，不许触发降档；只有超供 >2% 才降。
void test_down_deadband_at_target() {
    Sim s(cfg());
    s.step(30.0);                        // k=4, ratio=1.000
    const auto o = s.run(30.1, 40);      // 4*30.1/120 = 1.0033 < 1.02
    CHECK(o.k == 4u);                    // 死区内：不降
    CHECK(!o.reset);
    Sim s2(cfg());
    s2.step(30.0);
    // 5% 死区：31Hz 只有 3.3% 超供 -> 不降（回压会自纠）
    CHECK(s2.run(31.0, 6).k == 4u);
    // 真超供（回压失效）才降：4*32/120 = 1.067 > 1.05
    Sim s3(cfg()); s3.step(30.0);
    CHECK(s3.run(32.0, 3).k == 3u);
}

// ⑪ 默认**禁止下探**（2026-12-10 决定）：下探=主动松棘轮=引入抖动。
//    只有 allow_down=true 才允许 k-1。
void test_down_disabled_by_default() {
    VsyncBandConfig c = cfg();
    c.allow_down = false;
    Sim s(c);
    s.step(30.0);                        // k=4, ratio=1.000
    const auto o = s.run(60.0, 40);      // 4*60/120 = 2.0 -> 强超供
    CHECK(o.k == 4u);                    // 不许降
    CHECK(o.why == Why::Saturated);
    CHECK(!o.reset);
    // 但上探仍然允许：k=2 且欠供 -> 升到 3
    VsyncBandConfig c2 = cfg();
    c2.allow_down = false; c2.k_min = 2u; c2.k_max = 4u;
    Sim s2(c2);
    s2.step(60.0);                       // k=2, ratio=1.0
    CHECK(s2.run(50.0, 40).k == 3u);     // 2*50/120=0.83 <0.92 -> 升 k
}

}  // namespace

int main() {
    test_warm();
    test_start();
    test_hold_in_band();
    test_up_when_low();
    test_down_when_high();
    test_hysteresis();
    test_saturated();
    test_dwell_pending();
    test_invariants();
    test_not_running();
    test_down_deadband_at_target();
    test_down_disabled_by_default();
    std::printf("k_band_vsync: %d passed, %d failed\n", g_pass, g_fail);
    return g_fail == 0 ? 0 : 1;
}
