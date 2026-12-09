// ============================================================================
//  tests/test_k_gear_sw.cpp — FSR-lane 倍率调节器（k_gear_sw.h）纯核单测
//
//  验证 docs/rewrite/34_FSR_LANE_REGULATOR.md 的九条行为：
//   ① COMMISSION  只等样本；样本满才用 ceil(H/in0) 定 k0
//   ② k0 取整/夹紧边界
//   ③ dwell（5s）之内不允许下探
//   ④ 下探成功：settle 过后连续 pinned → ACCEPT，退避复位
//   ⑤ 下探失败：settle 过后连续欠供 → REVERT，k 回滚，进退避
//   ⑥ settle 期内的欠供**不判失败**（最关键的一条，防止"还没升上来"被误判）
//   ⑦ 失败退避 ×2 递增且不超过上限；成功复位
//   ⑧ 欠供 → 升 k；k 到顶仍欠供 → FLOOR（T 自适应）；恢复 → 回 PINNED
//   ⑨ 不变量：任何动作之后 cap·k == H；温度门/未 RUN 时不动作
//  纯核，Linux 直接跑。
// ============================================================================
#include <cmath>
#include <cstdint>
#include <cstdio>

#include "mgpu/runtime/k_gear_sw.h"

static int g_fail = 0, g_pass = 0;
#define CHECK(c) do { if (c) { ++g_pass; } else { ++g_fail; \
    std::printf("FAIL %s:%d  %s\n", __FILE__, __LINE__, #c); } } while (0)

namespace {

using mgpu::runtime::FsrGear;
using Mode = mgpu::runtime::FsrGear::Mode;
using Action = mgpu::runtime::FsrGear::Action;

constexpr int64_t kWin    = 100000000LL;    // 100ms 窗口
constexpr int64_t kH      = 116;            // 默认 H
constexpr uint64_t kOut   = 1000ull;        // 温度门以上
constexpr uint32_t kBatches = 10u;

// 旧用例聚焦状态机：关掉新增的余量/长驻留闸门（新闸门另有专门用例）
mgpu::runtime::FsrGearConfig baseCfg() {
    mgpu::runtime::FsrGearConfig c{};
    c.accept_hold_ns = 0;   // 不要求 5s 连续达标
    c.probe_margin  = 1.0; // 自由率未知/刚好够也放行
    return c;
}

FsrGear::Input mk(int64_t t_ns, double in_hz, uint64_t out = kOut,
                  uint32_t batches = kBatches, bool want = true) {
    FsrGear::Input i{};
    i.now_ns = t_ns; i.in_hz = in_hz; i.outputs = out; i.batches = batches;
    i.want_run = want;
    return i;
}

// 从 COMMISSION 走到 PINNED（k0 由 in0 决定）。
FsrGear::Output start(FsrGear& g, int64_t& t, double in0) {
    g.Step(mk(t, in0, kOut, 3u));            // 样本不足：不动作
    t += kWin;
    return g.Step(mk(t, in0));               // 样本满：StartRun
}

// ① COMMISSION 只等样本
void test_commission() {
    FsrGear g(baseCfg());
    int64_t t = kWin;
    auto o = g.Step(mk(t, 38.0, kOut, 3u));
    CHECK(o.action == Action::None);
    CHECK(o.mode == Mode::Commission);
    CHECK(o.fixed_t == false);
    t += kWin;
    o = g.Step(mk(t, 38.6));
    CHECK(o.action == Action::StartRun);
    CHECK(o.mode == Mode::Pinned);
    CHECK(o.k == 3u);                        // ceil(102/38.6 = 2.64) = 3
    CHECK(o.reset);
    CHECK(o.fixed_t);
    CHECK(o.cap_hz > 38.0 && o.cap_hz < 39.0);
    CHECK(std::fabs((double)o.k * o.cap_hz - (double)kH) < 1e-6);   // 不变量
}

// ② k0 取整/夹紧
void test_k0() {
    FsrGear g(baseCfg());
    CHECK(g.K0From(58.4) == 2u);             // 102/58.4=1.75 -> 2
    CHECK(g.K0From(38.6) == 3u);             // 2.64 -> 3（不选 4：优先低 k）
    CHECK(g.K0From(29.3) == 4u);             // 3.48 -> 4
    CHECK(g.K0From(20.0) == 4u);             // 5.1 -> clamp 4
    CHECK(g.K0From(120.0) == 2u);            // 0.85 -> clamp 2
    CHECK(g.K0From(0.0) == 4u);              // 无样本 -> 保守 k_max
}

// ③ dwell 之内不允许下探
void test_dwell_blocks_probe() {
    FsrGear g(baseCfg());
    int64_t t = kWin;
    auto o = start(g, t, 38.6);
    CHECK(o.k == 3u);                        // k0 = ceil(102/38.6) = 3
    const double cap = g.cap_hz();           // 116/3 = 38.67
    t += kWin;
    int64_t probe_t = -1;
    for (int i = 0; i < 80 && probe_t < 0; ++i, t += kWin) {
        const auto r = g.Step(mk(t, cap));   // 一直达标
        if (r.action == Action::ProbeDown) { probe_t = t; }
    }
    CHECK(probe_t >= 5000000000LL);          // dwell(5s) 之后才探
    CHECK(g.k() == 2u);                      // 下探 = k-1（优先更低 k）
}

// ④ 下探成功：settle 过后连续 pinned → ACCEPT，退避复位
void test_probe_accept() {
    FsrGear g(baseCfg());
    int64_t t = kWin;
    auto o = start(g, t, 38.6);              // k0=3, cap=116/3
    CHECK(o.k == 3u);
    // 先把 dwell 走完
    t += kWin;
    for (; g.mode() == Mode::Pinned; t += kWin) {
        const auto r = g.Step(mk(t, g.cap_hz()));
        if (r.action == Action::ProbeDown) { break; }
        CHECK(r.action == Action::None);
    }
    CHECK(g.mode() == Mode::ProbeDown);
    CHECK(g.k() == 2u);
    const double newCap = g.cap_hz();         // 116/2 = 58
    CHECK(newCap > 57.0 && newCap < 59.0);
    // settle 内 + settle 后连续达标 → ACCEPT
    t += kWin;
    bool accepted = false;
    for (int i = 0; i < 40; ++i, t += kWin) {
        const auto r = g.Step(mk(t, newCap));
        if (r.action == Action::Accept) { accepted = true; break; }
        CHECK(r.action != Action::Revert);
    }
    CHECK(accepted);
    CHECK(g.mode() == Mode::Pinned);
    CHECK(g.k() == 2u);                       // 留在下探后的档
    CHECK(g.backoff_x() == 1u);               // 成功 ⇒ 退避复位
    CHECK(std::fabs(g.cap_hz() * 2.0 - (double)kH) < 1e-6);
}

// ⑤ 下探失败：settle 过后连续欠供 → REVERT，k 回滚，进退避
void test_probe_revert() {
    FsrGear g(baseCfg());
    int64_t t = kWin;
    start(g, t, 38.6);
    t += kWin;
    for (; g.mode() == Mode::Pinned; t += kWin) {
        if (g.Step(mk(t, g.cap_hz())).action == Action::ProbeDown) { break; }
    }
    CHECK(g.mode() == Mode::ProbeDown);
    CHECK(g.k() == 2u);
    // 输入上不去：k=2 需要 in ≥ 102/2 = 51 才达标，这里只给 30（out=60）
    t += kWin;
    bool reverted = false;
    for (int i = 0; i < 40; ++i, t += kWin) {
        const auto r = g.Step(mk(t, 30.0));
        if (r.action == Action::Revert) { reverted = true; break; }
        CHECK(r.action != Action::Accept);
    }
    CHECK(reverted);
    CHECK(g.k() == 3u);                        // 回到下探前的档
    CHECK(g.backoff_x() == 2u);                // 失败后立即 ×2
    CHECK(std::fabs(g.cap_hz() * 3.0 - (double)kH) < 1e-6);
    // ★ 退避期内仍必须能"欠供回补"：k=3 掉到 30（out=90 < floor）⇒ 3 窗内升 k
    bool up = false;
    for (int i = 0; i < 40 && !up; ++i, t += kWin) {
        if (g.Step(mk(t, 30.0)).action == Action::UpShift) { up = true; }
    }
    CHECK(up);
    CHECK(g.k() == 4u);
    // 回滚后仍在 cap=H/k 上跑 ⇒ T 必须继续保持固定（不能掉回自适应）
    CHECK(g.Step(mk(t, g.cap_hz())).fixed_t);
}

// ⑥ settle 期内的欠供**不判失败**（防止"输入还没升上来"被当成"升不上去"）
void test_settle_does_not_revert() {
    FsrGear g(baseCfg());
    int64_t t = kWin;
    start(g, t, 38.6);
    t += kWin;
    for (; g.mode() == Mode::Pinned; t += kWin) {
        if (g.Step(mk(t, g.cap_hz())).action == Action::ProbeDown) { break; }
    }
    const int64_t probe_t = t;
    t += kWin;
    int64_t first_revert = -1;
    for (int i = 0; i < 40; ++i, t += kWin) {
        // ★ 用"一直在变但始终不达标"的输入：验证 settle 内不因"没到"而提前回滚
        const auto r = g.Step(mk(t, 20.0 + 2.0 * double(i)));
        if (r.action == Action::Revert) { first_revert = t; break; }
    }
    CHECK(first_revert >= 0);
    CHECK(first_revert - probe_t >= 1200000000LL);   // 至少等满 settle(1.2s)
}

// ⑥b settle 期**早退**：输入完全停滞且不达标 ⇒ 不必等满 settle
void test_probe_plateau_early_fail() {
    FsrGear g(baseCfg());
    int64_t t = kWin;
    start(g, t, 38.6);
    t += kWin;
    for (; g.mode() == Mode::Pinned; t += kWin) {
        if (g.Step(mk(t, g.cap_hz())).action == Action::ProbeDown) { break; }
    }
    const int64_t probe_t = t;
    t += kWin;
    int64_t first_revert = -1;
    for (int i = 0; i < 40; ++i, t += kWin) {
        const auto r = g.Step(mk(t, 30.0));           // 完全不动（停滞）
        if (r.action == Action::Revert) { first_revert = t; break; }
    }
    CHECK(first_revert >= 0);
    CHECK(first_revert - probe_t < 1200000000LL);     // 早于 settle 结束
    CHECK(g.k() == 3u);
}


// ⑦ 失败退避 ×2 递增、不超过上限；dwell 之内不会再次下探
void test_backoff_growth() {
    FsrGear g(baseCfg());
    int64_t t = kWin;
    start(g, t, 38.6);
    t += kWin;
    // 第一次下探
    for (; g.mode() == Mode::Pinned; t += kWin) {
        if (g.Step(mk(t, g.cap_hz())).action == Action::ProbeDown) { break; }
    }
    int64_t probe1 = t;
    t += kWin;
    for (; g.mode() == Mode::ProbeDown; t += kWin) {
        if (g.Step(mk(t, 20.0)).action == Action::Revert) { break; }
    }
    CHECK(g.backoff_x() == 2u);
    // 回滚之后 20s 内不应再探（10s×2）
    int64_t probe2 = -1;
    for (int i = 0; i < 400 && probe2 < 0; ++i, t += kWin) {
        const auto r = g.Step(mk(t, g.cap_hz()));
        if (r.action == Action::ProbeDown) { probe2 = t; }
    }
    // ★ 新策略：失败时观察到 in=20（自由率上界=20）⇒ need(k=2)=51 远达不到
    //   ⇒ 后续 **不再** 对 k=2 下探（旧策略会每 10s 重试一次）。这是期望行为。
    CHECK(probe2 < 0);
    (void)probe1;
}

// ⑦b 余量闸门：自由率明显不足时**不下探**；明显富余时放行
void test_probe_margin_gate() {
    // 场景 A：k=4 钉在 29，先来一次 **下陷**（in=20 ⇒ 自由率样本=20），
    //   之后 need(k=3)=38.7×1.06=41 远大于 20 ⇒ 即使 dwell 到期也不下探。
    FsrGear a(baseCfg());
    a.SetConfig([] { auto c = baseCfg(); c.probe_margin = 1.06; return c; }());
    int64_t t = kWin;
    start(a, t, 29.0);
    t += kWin;
    for (int i = 0; i < 5; ++i, t += kWin) { (void)a.Step(mk(t, 20.0)); }   // 下陷 → 采到自由率
    for (int i = 0; i < 120; ++i, t += kWin) {
        CHECK(a.Step(mk(t, 29.0)).action != Action::ProbeDown);             // 20 < 41
    }
    CHECK(a.k() == 4u);

    // 场景 B：一直没有自由率样本（恒钉在 cap）⇒ 余量未知 ⇒ dwell 到期后允许下探（探针即测量）
    FsrGear b(baseCfg());
    int64_t u = kWin;
    start(b, u, 29.0);
    u += kWin;
    bool probed = false;
    for (int i = 0; i < 80 && !probed; ++i, u += kWin) {
        probed = (b.Step(mk(u, 29.0)).action == Action::ProbeDown);
    }
    CHECK(probed);
}

// ⑧a 欠供 → 升 k（cap 下压），H 不变
void test_up_shift() {
    FsrGear g(baseCfg());
    int64_t t = kWin;
    auto o = start(g, t, 58.4);              // k0=2, cap=58
    CHECK(o.k == 2u);
    const double cap0 = g.cap_hz();
    t += kWin;
    bool up = false;
    for (int i = 0; i < 40; ++i, t += kWin) {
        const auto r = g.Step(mk(t, 40.0));  // 40 < 58×0.95=55.1 ⇒ 欠供
        if (r.action == Action::UpShift) { up = true; break; }
    }
    CHECK(up);
    CHECK(g.k() == 3u);
    CHECK(g.cap_hz() < cap0);
    CHECK(std::fabs(g.cap_hz() * 3.0 - (double)kH) < 1e-6);
    CHECK(g.mode() == Mode::Pinned);
    // ★ 欠供回补计入退避：8s 内不许再下探（否则能力边界上 k 3↔4 来回打）
    CHECK(g.backoff_x() == 2u);
    bool probed = false;
    int64_t t2 = t;
    for (int i = 0; i < 80 && !probed; ++i, t2 += kWin) {
        if (g.Step(mk(t2, g.cap_hz())).action == Action::ProbeDown) { probed = true; }
    }
    CHECK(!probed);
}

// ⑧b k 到顶仍欠供 → FLOOR（T 自适应）；恢复 → 回 PINNED（T 固定）
void test_floor_and_recover() {
    FsrGear g(baseCfg());
    int64_t t = kWin;
    auto o = start(g, t, 20.0);              // 20 → ceil(5.8)=6 → clamp 4
    CHECK(o.k == 4u);
    t += kWin;
    bool floorMode = false;
    for (int i = 0; i < 40; ++i, t += kWin) {
        const auto r = g.Step(mk(t, 20.0));  // 20 < 29×0.95=27.55 ⇒ 欠供
        if (r.action == Action::EnterFloor) { floorMode = true; break; }
    }
    CHECK(floorMode);
    CHECK(g.mode() == Mode::Floor);
    // FLOOR 下 fixed_t 必须为 false（T 交给自适应）
    const auto f = g.Step(mk(t, 20.0));
    CHECK(f.fixed_t == false);
    // 能力恢复：out = 4×30 = 120 ≥ 116×0.97 ⇒ 回 PINNED
    t += kWin;
    bool back = false;
    for (int i = 0; i < 40; ++i, t += kWin) {
        const auto r = g.Step(mk(t, 30.0));
        if (r.action == Action::LeaveFloor) { back = true; CHECK(r.fixed_t); break; }
    }
    CHECK(back);
    CHECK(g.mode() == Mode::Pinned);
}

// ⑨a 温度门：输出样本不足 → 即使 pinned 也不下探
void test_warm_gate() {
    FsrGear g(baseCfg());
    int64_t t = kWin;
    start(g, t, 38.6);
    t += kWin;
    for (int i = 0; i < 100; ++i, t += kWin) {
        const auto r = g.Step(mk(t, g.cap_hz(), 10ull));   // outputs=10 < 300
        CHECK(r.action == Action::None);
    }
    CHECK(g.k() == 3u);
}

// ⑩ 收获率目标（0.85·C）：优先低 k；out 只要 ≥ floor 就不动 k
void test_harvest_floor() {
    FsrGear g(baseCfg());
    CHECK(g.config().floor_hz > 101.0 && g.config().floor_hz < 103.0);   // 0.85×116
    int64_t t = kWin;
    auto o = start(g, t, 39.0);
    CHECK(o.k == 3u);                        // ceil(102/39)=3，而不是 4
    CHECK(g.HarvestRatio(39.0, 3u) > 0.95);
    // 掉到 35：out = 105 ≥ floor ⇒ **不升 k**（旧规则会误升）
    t += kWin;
    for (int i = 0; i < 30; ++i, t += kWin) {
        CHECK(g.Step(mk(t, 35.0)).action != Action::UpShift);
    }
    CHECK(g.k() == 3u);
    // 掉到 32：out = 96 < 102×0.98 ⇒ 升 k
    bool up = false;
    for (int i = 0; i < 40 && !up; ++i, t += kWin) {
        if (g.Step(mk(t, 32.0)).action == Action::UpShift) { up = true; }
    }
    CHECK(up);
    CHECK(g.k() == 4u);
    CHECK(g.HarvestRatio(32.0, 4u) > 0.85);
}
void test_not_running() {
    FsrGear g(baseCfg());
    int64_t t = kWin;
    start(g, t, 38.6);
    t += kWin;
    const auto r = g.Step(mk(t, 38.6, kOut, kBatches, /*want=*/false));
    CHECK(r.mode == Mode::Commission);
    CHECK(r.fixed_t == false);
    CHECK(r.action == Action::None);
    // 回来后必须重新 COMMISSION（k0 重新算）
    t += kWin;
    const auto r2 = g.Step(mk(t, 58.4));
    CHECK(r2.action == Action::StartRun);
    CHECK(r2.k == 2u);
}

// ⑨c 同一时刻的重复调用不重复计数（窗口节拍去抖）
void test_step_dedup() {
    mgpu::runtime::FsrGearConfig cfg{};
    cfg.dwell_ns = 0;                        // 去掉 dwell，直接看窗口计数
    FsrGear g(cfg);
    int64_t t = kWin;
    start(g, t, 38.6);
    t += kWin;
    const double cap = g.cap_hz();
    CHECK(g.Step(mk(t, cap)).action == Action::None);        // 1
    CHECK(g.Step(mk(t, cap)).action == Action::None);        // 重复，忽略
    CHECK(g.Step(mk(t + 10000000LL, cap)).action == Action::None);  // +10ms，忽略
    t += kWin;
    CHECK(g.Step(mk(t, cap)).action == Action::None);        // 2
    t += kWin;
    const auto o = g.Step(mk(t, cap));                       // 3 -> 下探
    CHECK(o.action == Action::ProbeDown);
}

// ⑪ T 源：Pinned 内恒固定（只有 Floor 自适应）。不再按 out 每窗翻转（那会让 T 漂）。
void test_t_mode_follows_supply() {
    FsrGear g(baseCfg());
    int64_t t = kWin;
    auto o = start(g, t, 38.6);              // k=3, cap=38.67
    CHECK(o.fixed_t);
    t += kWin;
    const auto a = g.Step(mk(t, 35.0));      // out=105（低于 hz）
    CHECK(a.mode == Mode::Pinned);
    CHECK(a.fixed_t);                        // ★ 仍然固定：T 不能在窗口级翻
    t += kWin;
    CHECK(g.Step(mk(t, 38.6)).fixed_t);
    // 只有 k 到顶且持续欠供（FLOOR）才交给自适应
    FsrGear f{};
    int64_t t2 = kWin;
    start(f, t2, 20.0);                      // k=4（clamp）, out=80 < floor
    t2 += kWin;
    bool floorMode = false;
    for (int i = 0; i < 40; ++i, t2 += kWin) {
        const auto r = f.Step(mk(t2, 20.0));
        if (r.action == Action::EnterFloor) { floorMode = true; CHECK(!r.fixed_t); break; }
    }
    CHECK(floorMode);
}

}  // namespace

int main() {
    test_commission();
    test_k0();
    test_dwell_blocks_probe();
    test_probe_accept();
    test_probe_revert();
    test_settle_does_not_revert();
    test_probe_plateau_early_fail();
    test_backoff_growth();
    test_probe_margin_gate();
    test_up_shift();
    test_floor_and_recover();
    test_warm_gate();
    test_harvest_floor();
    test_t_mode_follows_supply();
    test_not_running();
    test_step_dedup();
    std::printf("%s: pass=%d fail=%d\n", g_fail ? "FAIL" : "OK", g_pass, g_fail);
    return g_fail ? 1 : 0;
}
