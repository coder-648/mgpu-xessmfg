// ============================================================================
//  tests/test_k_planner.cpp — 参数化升 k 规划器(33) + 生产端 limiter 用 df_lim_k
// ============================================================================
#include <cstdint>
#include <cstdio>
#include "mgpu/runtime/k_planner.h"
#include "mgpu/runtime/producer_limiter.h"
#include "mgpu/runtime/pace_view.h"

static int g_fail = 0, g_pass = 0;
#define CHECK(c) do { if (c) { ++g_pass; } else { ++g_fail; std::printf("FAIL %s:%d  %s\n", __FILE__, __LINE__, #c); } } while (0)
#define CHECK_EQ(a,b) do { auto _a=(a); auto _b=(b); if (_a==_b) { ++g_pass; } else { std::printf("FAIL %s:%d  %s(%lld)!=%s(%lld)\n", __FILE__,__LINE__,#a,(long long)_a,#b,(long long)_b); ++g_fail; } } while (0)

namespace {
using namespace mgpu::fg;

void test_planner() {
    // 已达标
    { KStepIn i; i.k_cur=3; i.k_target=3; i.cap_hz=116; KStepOut o=plan_k_step(i); CHECK(o.done); CHECK_EQ(o.next_k,3u); }
    // 直接设(自然输出已合适): fin55 k=2 -> 110<=116
    { KStepIn in; in.fin_hz=55; in.k_cur=1; in.k_target=2; in.cap_hz=116; in.rmin_hz=48; KStepOut o=plan_k_step(in);
      CHECK(o.apply_now); CHECK(o.done); CHECK_EQ(o.next_k,2u); CHECK(o.input_target_hz>57&&o.input_target_hz<59); }
    // 需预限: fin45.5 k1->k3 cap116 rmin48 -> 单跳先到 k=2 (预限瞬时输出>=rmin)
    { KStepIn in; in.fin_hz=45.5; in.k_cur=1; in.k_target=3; in.cap_hz=116; in.rmin_hz=48; in.rate_tol=0.05; KStepOut o=plan_k_step(in);
      CHECK_EQ(o.next_k,2u); CHECK(o.apply_now); CHECK(!o.done); CHECK(!o.infeasible); }
    // 再跳 k2->k3: fin45.5 -> 需预限(df_lim_k=3), fin未到位
    { KStepIn in; in.fin_hz=45.5; in.k_cur=2; in.k_target=3; in.cap_hz=116; in.rmin_hz=48; KStepOut o=plan_k_step(in);
      CHECK_EQ(o.next_k,3u); CHECK(!o.apply_now); CHECK(!o.done); CHECK(o.input_target_hz>38&&o.input_target_hz<39); }
    // 预限后 fin=38.6 -> 3*38.6=115.8<=116 直接升到 3
    { KStepIn in; in.fin_hz=38.6; in.k_cur=2; in.k_target=3; in.cap_hz=116; in.rmin_hz=48; KStepOut o=plan_k_step(in);
      CHECK(o.apply_now); CHECK(o.done); CHECK_EQ(o.next_k,3u); }
    // 降档: 3->2 立即
    { KStepIn in; in.k_cur=3; in.k_target=2; in.cap_hz=116; KStepOut o=plan_k_step(in); CHECK(o.apply_now); CHECK(o.done); CHECK_EQ(o.next_k,2u); }
    // 窄 VRR: cap116 rmin112 -> 升一档都会掉 floor -> infeasible
    { KStepIn in; in.fin_hz=50; in.k_cur=1; in.k_target=3; in.cap_hz=116; in.rmin_hz=112; KStepOut o=plan_k_step(in);
      CHECK(o.infeasible); CHECK_EQ(o.next_k,2u); }
    // 面板不同自动变: 高刷 cap232 rmin48 fin80 k1->k3 -> 3*80=240>232 需预限; kmax=232/48=4.8 -> hop=3
    { KStepIn in; in.fin_hz=80; in.k_cur=1; in.k_target=3; in.cap_hz=232; in.rmin_hz=48; in.rmax_hz=240; KStepOut o=plan_k_step(in);
      CHECK_EQ(o.next_k,3u); CHECK(o.input_target_hz>77&&o.input_target_hz<78); }
    // ★ 2026-12-15 auto_band：FSM k_target=3（mk gated 回落），k_max=4、fin=30
    //   ⇒ kfit=ceil(120/30)=4，不能按 kt=3 截断（2077 自动 k 4↔3 振荡回归）
    { KStepIn in; in.auto_band=true; in.fin_hz=30.0; in.k_cur=3; in.k_target=3; in.k_max=4;
      in.cap_hz=120.0; in.rmax_hz=120.0; KStepOut o=plan_k_step(in);
      CHECK_EQ(o.next_k,4u); CHECK(o.apply_now); }
    // ★ 2026-12-16 稳定 120Hz 标准（扣 8% 开销 + 留 5% 余量）：
    //   fin=40 ⇒ 3×40×0.92=110.4 < 126 ⇒ k=4（边界无余量，不再选 3）
    { KStepIn in; in.auto_band=true; in.fin_hz=40.0; in.k_cur=3; in.k_target=3; in.k_max=4;
      in.cap_hz=120.0; in.rmax_hz=120.0; KStepOut o=plan_k_step(in);
      CHECK_EQ(o.next_k,4u); CHECK(o.apply_now); }
    //   fin=45 ⇒ 3×45×0.92=124.2 < 126 ⇒ 仍需 k=4
    { KStepIn in; in.auto_band=true; in.fin_hz=45.0; in.k_cur=4; in.k_target=3; in.k_max=4;
      in.cap_hz=120.0; in.rmax_hz=120.0; KStepOut o=plan_k_step(in);
      CHECK_EQ(o.next_k,4u); CHECK(o.apply_now); }
    //   fin=48 ⇒ 3×48×0.92=132.5 ≥ 126 ⇒ k=3
    { KStepIn in; in.auto_band=true; in.fin_hz=48.0; in.k_cur=4; in.k_target=3; in.k_max=4;
      in.cap_hz=120.0; in.rmax_hz=120.0; KStepOut o=plan_k_step(in);
      CHECK_EQ(o.next_k,3u); CHECK(o.apply_now); }
    // 未提供 k_max(0) ⇒ 保持旧行为（按 k_target 截断）
    { KStepIn in; in.auto_band=true; in.fin_hz=30.0; in.k_cur=3; in.k_target=3; in.k_max=0;
      in.cap_hz=120.0; in.rmax_hz=120.0; KStepOut o=plan_k_step(in);
      CHECK_EQ(o.next_k,3u); }
}

void test_k_switch_guard() {
    // ★ 2026-12-16 稳定 120Hz 标准：eff=fin×(1-8%)；升 k 门槛 k×eff<126（容易），
    //   降 k 门槛 (k-1)×eff≥132 且需 down_stable_ticks（难）。
    KSwitchConfig c;
    c.overhead_ratio = 0.08; c.up_margin = 0.05; c.down_margin = 0.05;
    c.stable_ticks = 4; c.down_stable_ticks = 8; c.dwell_ms = 1000;
    KSwitchGuard g(c);
    int64_t t = 0;
    g.reset(3u, t);
    // k=3, fin=47.0 -> eff=43.24, 3*43.24=129.7 ≥ 126 ⇒ 够稳 120，保持 3
    for (int i = 0; i < 8; ++i) {
        t += 50;
        KSwitchResult r = g.update(3u, 4u, 47.0, 120.0, 4u, t);
        CHECK(!r.changed); CHECK_EQ(r.k, 3u); CHECK(r.hyst_blocked);
    }
    // k=3, fin=44.0 -> eff=40.48, 3*40.48=121.4 < 126 ⇒ 连续 4 tick 后升到 4（容易）
    KSwitchResult r{};
    for (int i = 0; i < 4; ++i) { t += 50; r = g.update(3u, 4u, 44.0, 120.0, 4u, t); }
    CHECK(r.changed); CHECK_EQ(r.k, 4u);
    // 降 k 难：k=4, fin=45.0 -> eff=41.4, 3*41.4=124.2 < 132 ⇒ 保持 4
    for (int i = 0; i < 10; ++i) { t += 50; r = g.update(4u, 3u, 45.0, 120.0, 4u, t); CHECK(!r.changed); CHECK_EQ(r.k, 4u); CHECK(r.hyst_blocked); }
    // fin=48.5 -> eff=44.62, 3*44.62=133.9 ≥ 132 ⇒ 满足但需 8 tick + 过 dwell(1000ms)
    bool saw_dwell = false;
    int ticks_before_change = 0;
    for (int i = 0; i < 40; ++i) {
        t += 50;
        r = g.update(4u, 3u, 48.5, 120.0, 4u, t);
        if (!r.changed) { ++ticks_before_change; }
        if (!r.changed && r.dwell_blocked) { saw_dwell = true; }
        if (r.changed) { break; }
    }
    CHECK(ticks_before_change >= 8);      // 至少 down_stable_ticks=8
    CHECK(saw_dwell);
    CHECK(r.changed); CHECK_EQ(r.k, 3u);
    // 每次只升一档：k=2, plan=4, fin=20 -> eff=18.4, 2*18.4=36.8<126 ⇒ 候选 3 不是 4
    KSwitchGuard g2(c); g2.reset(2u, 0);
    for (int i = 0; i < 4; ++i) { r = g2.update(2u, 4u, 20.0, 120.0, 4u, 50 * (i + 1)); }
    CHECK(r.changed); CHECK_EQ(r.k, 3u);
}

void test_limiter_uses_lim_k() {
    PaceView pv; pv.valid=true; pv.state=kStateRun; pv.k=2; pv.refresh_hz=120; pv.cap_max_hz=116;
    LimiterConfig cfg; cfg.auto_headroom=false; cfg.rate_scale=1.0;
    // 有 df_lim_k=3: tick = max(1e6*3/120, 1e6*3/116) = 25862
    { pv.lim_k=3; ProducerLimiter lim(cfg); (void)lim.on_frame(1000u, pv, 5u); CHECK_EQ(lim.tick_us(), 25862ull); }
    // 无 df_lim_k: 回退 k=2 -> max(16667, 17241)=17241
    { pv.lim_k=0; ProducerLimiter lim(cfg); (void)lim.on_frame(1000u, pv, 5u); CHECK_EQ(lim.tick_us(), 17241ull); }
}

void test_meter_out() {
    // 稳态:period=25862(k×输入=116) -> out=116
    { double o = meter_out_hz(116.0, 25862.0, 3u); CHECK(o > 115.5 && o < 116.5); }
    // 输入偏高(40fps)-> 3×40=120 > cap(116) -> clamp 116（不让 meter 铺到 120）
    { double o = meter_out_hz(116.0, 25000.0, 3u); CHECK(o > 115.5 && o < 116.5); }
    // GPU 欠供:输入 30fps,k=3 -> 90 < cap -> out=90（跟随实际内容，不强行 116）
    { double o = meter_out_hz(116.0, 33333.0, 3u); CHECK(o > 89.0 && o < 91.0); }
    // 无效(period 0)-> 0（调用方回退名义）
    { CHECK_EQ(meter_out_hz(116.0, 0.0, 3u), 0.0); }
    // k=1:out=输入率
    { double o = meter_out_hz(116.0, 25862.0, 1u); CHECK(o > 38.0 && o < 39.5); }
}

void test_meter_period() {
    // §5.1：网格周期 = 真实批间隔 / k，夹在 [1e9/cap, 1e9/rmin]。
    const int64_t fb = 8333333;
    // 稳态:in=25862µs,k=3 -> 每帧 8620.7µs = 8620667ns（c_max=120 时 >8333333，通过）
    { int64_t p = meter_period_ns_from_interval(25862.0, 3u, 120.0, 48.0, fb);
      CHECK(p > 8610000 && p < 8630000); }
    // 内容掉到 30fps(33333µs),k=3 -> 每帧 11111µs = 90Hz(在 [48,120] 内，直通不再拍频)
    { int64_t p = meter_period_ns_from_interval(33333.0, 3u, 120.0, 48.0, fb);
      CHECK(p > 11050000 && p < 11170000); }
    // 内容 50fps(20000µs),k=3 -> 每帧 6667µs=150Hz>cap -> 抬到 8333333(不超 120)
    { int64_t p = meter_period_ns_from_interval(20000.0, 3u, 120.0, 48.0, fb);
      CHECK(p > 8320000 && p < 8350000); }
    // k=1 / 极慢：25862µs -> 25.862ms 超 1e9/48(20.83ms) -> 夹到 20.83ms
    { int64_t p = meter_period_ns_from_interval(25862.0, 1u, 120.0, 48.0, fb);
      CHECK(p > 20800000 && p < 20900000); }
    // 无效输入 -> fallback
    { CHECK_EQ(meter_period_ns_from_interval(0.0, 3u, 120.0, 48.0, fb), fb); }
    { CHECK_EQ(meter_period_ns_from_interval(25862.0, 0u, 120.0, 48.0, fb), fb); }
}

void test_anti_burst() {
    // 默认(anti_burst 关): 迟到后 next=now（允许恰好一帧追回）
    { RateLimiter l(16666); l.commit(100000); CHECK_EQ(l.next(), 100000ull); }
    // anti_burst 开: 迟到后 next=now+tick（必须等满一 tick，永不快于目标）
    // v4：anti_burst = **保持相位、整格跳过**（第一个晚于 now 的网格槽）
    { RateLimiter l(16666); l.set_anti_burst(true); l.commit(100000);
      CHECK_EQ(l.next(), 116662ull); }              // 99996(槽) -> 116662，相位仍 ≡ 0
    // 相位保持在多次迟到后仍然成立（旧实现会漂到 now+tick）
    { RateLimiter l(16666); l.set_anti_burst(true);
      l.commit(0); l.commit(40000);
      CHECK_EQ(l.next() % 16666ull, 0ull);
      CHECK_EQ(l.next(), 49998ull);
      CHECK(l.next() > 40000ull); }
    // 准时(now==next)时两者一致: next+=tick，不触发迟到分支
    { RateLimiter l(16666); l.set_anti_burst(true); l.commit(0); CHECK_EQ(l.next(),16666ull); l.commit(16666); CHECK_EQ(l.next(),33332ull); }
}

}  // namespace

int main() {
    test_planner();
    test_k_switch_guard();
    test_limiter_uses_lim_k();
    test_meter_out();
    test_meter_period();
    test_anti_burst();
    std::printf("%s: pass=%d fail=%d\n", g_fail?"FAIL":"OK", g_pass, g_fail);
    return g_fail?1:0;
}
