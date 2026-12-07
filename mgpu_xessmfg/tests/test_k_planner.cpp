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
    { RateLimiter l(16666); l.set_anti_burst(true); l.commit(100000); CHECK_EQ(l.next(), 100000ull + 16666ull); }
    // 准时(now==next)时两者一致: next+=tick，不触发迟到分支
    { RateLimiter l(16666); l.set_anti_burst(true); l.commit(0); CHECK_EQ(l.next(),16666ull); l.commit(16666); CHECK_EQ(l.next(),33332ull); }
}

}  // namespace

int main() {
    test_planner();
    test_limiter_uses_lim_k();
    test_meter_out();
    test_meter_period();
    test_anti_burst();
    std::printf("%s: pass=%d fail=%d\n", g_fail?"FAIL":"OK", g_pass, g_fail);
    return g_fail?1:0;
}
