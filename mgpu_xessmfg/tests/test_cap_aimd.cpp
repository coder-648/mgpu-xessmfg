// ============================================================================
//  tests/test_cap_aimd.cpp — cap AIMD 能力跟踪器（cap_aimd.h）纯核单测
//
//  验证四件事：
//   ① 有富余时（输入顶在 cap 上）探针能把 cap 顶上去，且每 10s 才探一次
//   ② 能力不足时（输入跟不上）探针立即回退 ×0.97，并把实测记为 L
//   ③ 不探针的时候 cap 完全不动（= "T 绝对"的等价性质：稳定期零扰动）
//   ④ 钳制到位（不会探到 200Hz 以上 / 也不会掉到 20Hz 以下）
//  纯核，Linux 直接跑。
// ============================================================================
#include <cstdint>
#include <cstdio>

#include "mgpu/runtime/cap_aimd.h"

static int g_fail = 0, g_pass = 0;
#define CHECK(c) do { if (c) { ++g_pass; } else { ++g_fail; std::printf("FAIL %s:%d  %s\n", __FILE__, __LINE__, #c); } } while (0)

namespace {

using mgpu::runtime::CapAimd;
using mgpu::runtime::CapAimdConfig;

constexpr int64_t kWin = 1000000000LL;   // 1s/窗口
constexpr int64_t kHold = 500000000LL;
constexpr int64_t kEvery = 10000000000LL;

// ① 富余：输入一直等于 cap（pinned）⇒ 每 10s 探一次，每次 +5%，直到探到能力上方
void test_probe_grows_when_pinned() {
    CapAimd a{};
    a.SetCap(28.2);
    int64_t t = kWin;
    int grows = 0;
    for (int i = 0; i < 120; ++i, t += kWin) {          // 120s
        // 游戏能力 35Hz：只要 cap 不超过 35，输入就顶在 cap 上
        const double cap = a.Cap();
        const double in = (cap < 35.0) ? cap : 35.0;
        const auto o = a.OnWindow(t, in);
        if (o.grew) ++grows;
    }
    CHECK(grows >= 2);                                   // 至少升过两次
    CHECK(a.Cap() > 30.0);                               // cap 被顶上去了
    CHECK(a.Cap() <= 35.0 * 1.06);                       // 没有越过能力太多
}

// ② 探针失败：cap 刚好卡在能力边缘（能力 30.5 / cap 30）⇒ 探针 +5% 跟不上 ⇒ 回退
void test_probe_backs_off_when_not_following() {
    CapAimd a{};
    a.SetCap(30.0);
    int64_t t = kWin;
    bool sawShrink = false;
    double capBefore = a.Cap();
    for (int i = 0; i < 40; ++i, t += kWin) {
        const double cap = a.Cap();
        const double in = (cap < 30.5) ? cap : 30.5;      // 能力上限 30.5
        const auto o = a.OnWindow(t, in);
        if (o.shrank) { sawShrink = true; capBefore = a.Cap(); }
    }
    CHECK(sawShrink);
    CHECK(a.Cap() <= 30.0 * 1.06);                       // 没有越过能力
    CHECK(a.Cap() >= 30.0 - 1e-9);                       // ★ 只回退到探针前，不额外降
}

// ②b 能力远低于 cap（22 vs 30）⇒ **不该探针**，cap 不动，只报欠供（pinned=false）
void test_no_probe_when_no_headroom() {
    CapAimd a{};
    a.SetCap(30.0);
    const double before = a.Cap();
    int64_t t = kWin;
    int probes = 0, unpinned = 0;
    for (int i = 0; i < 40; ++i, t += kWin) {
        const auto o = a.OnWindow(t, 22.0);
        if (o.probing) ++probes;
        if (!o.pinned) ++unpinned;
    }
    CHECK(probes == 0);                                  // 没余量就不探
    CHECK(a.Cap() == before);                            // cap 完全不动
    CHECK(unpinned == 40);                               // 全程报":欠供"（交给 k 决策）
    CHECK(a.Lo() > 20.0 && a.Lo() < 24.0);               // L 收敛到 22
}


// ②c 连续探针失败 **不衰减**（真机教训：原来每窗 −3% 会螺旋下滑）
void test_repeated_failure_no_decay() {
    CapAimd a{};
    a.SetCap(30.0);
    int64_t t = kWin;
    double lowest = 1e9;
    for (int i = 0; i < 200; ++i, t += kWin) {            // 200s，允许很多次探针
        const double cap = a.Cap();
        const double in = (cap < 30.2) ? cap : 30.2;      // 能力 30.2：探针几乎必失败
        a.OnWindow(t, in);
        if (a.Cap() < lowest) lowest = a.Cap();
    }
    CHECK(lowest >= 29.9);                                // 没有掉下去
    CHECK(a.Cap() <= 30.2 * 1.06);
}

// ③ 稳定期零扰动：输入一直远低于 cap（cap 不绑定）⇒ cap 一次都不动
void test_cap_stable_when_not_binding() {
    CapAimd a{};
    a.SetCap(28.2);
    const double before = a.Cap();
    int64_t t = kWin;
    for (int i = 0; i < 60; ++i, t += kWin) {
        const auto o = a.OnWindow(t, 24.0);              // 24 < 28.2*0.98 ⇒ 不 pinned
        CHECK(!o.probing);
    }
    CHECK(a.Cap() == before);                            // ★ 完全没动
}

// ④ 钳制
void test_clamp() {
    CapAimd a{};
    a.SetCap(1000.0);                                    // 超上限
    CHECK(a.Cap() <= 200.0);
    a.SetCap(1.0);                                       // 低于下限
    CHECK(a.Cap() >= 20.0);
}

// ⑤ 探针期间 cap 立刻生效（不是等 0.5s 之后）⇒ 探针本身就是采样
void test_probe_takes_effect_immediately() {
    CapAimd a{};
    a.SetCap(28.2);
    const double cap0 = a.Cap();
    int64_t t = kWin;
    bool inProbe = false;
    for (int i = 0; i < 3; ++i, t += kWin) {
        const auto o = a.OnWindow(t, a.Cap());           // 一直顶在 cap 上
        if (o.probing && a.Cap() > cap0) inProbe = true;
    }
    CHECK(inProbe);                                      // 探针把 cap 抬高了
}

// ⑥ 探针失败后不会每窗重试（必须等满 10s）
void test_no_immediate_retry() {
    CapAimd a{};
    a.SetCap(30.0);
    a.OnWindow(kWin, 30.0);                              // 起探（t=1s）
    // 探针期结束、判失败
    auto o = a.OnWindow(kWin + kHold + kWin, 20.0);
    CHECK(o.shrank);
    const double after = a.Cap();
    int probes = 0;
    int64_t t = kWin + kHold + 2 * kWin;
    for (int i = 0; i < 8; ++i, t += kWin) {             // 8s：不该再探
        const auto r = a.OnWindow(t, a.Cap());           // 顶在 cap 上（有富余）
        if (r.probing) ++probes;
    }
    CHECK(probes == 0);                                  // 10s 内不重试
    CHECK(a.Cap() == after);
}

}  // namespace

int main() {
    test_probe_grows_when_pinned();
    test_probe_backs_off_when_not_following();
    test_no_probe_when_no_headroom();
    test_repeated_failure_no_decay();
    test_cap_stable_when_not_binding();
    test_clamp();
    test_probe_takes_effect_immediately();
    test_no_immediate_retry();
    std::printf("%s: pass=%d fail=%d\n", g_fail ? "FAIL" : "OK", g_pass, g_fail);
    return g_fail ? 1 : 0;
}
