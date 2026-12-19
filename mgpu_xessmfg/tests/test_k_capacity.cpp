// ============================================================================
//  tests/test_k_capacity.cpp — 能力估计（诊断） + v2 决策核（k_capacity.h）
//
//  v1 教训（2026-12-12 真机 A/B，docs/rewrite/51 §6）：`work` 不是不变量
//  （同场景 consumer 参与 13.4ms / 退出后 25.0ms，1.9×）⇒ 不能用 work/period 推能力。
//  v2 只用两个可直接观测的量：wait_p50（我们插进去的等待）与 out_decl（=k·in）。
// ============================================================================
#include <cstdint>
#include <cstdio>
#include <cstring>
#include "mgpu_shared.h"
#include "mgpu/runtime/cap.h"
#include "mgpu/runtime/work_sampler.h"
#include "mgpu/runtime/k_capacity.h"

using namespace mgpu::fg;

static int g_fail = 0, g_pass = 0;
#define CHECK(c) do { if (c) { ++g_pass; } else { ++g_fail; \
    std::printf("FAIL %s:%d  %s\n", __FILE__, __LINE__, #c); } } while (0)
#define CHECK_EQ(a,b) do { auto _a=(a); auto _b=(b); if (_a==_b) { ++g_pass; } else { \
    std::printf("FAIL %s:%d  %s(%lld)!=%s(%lld)\n", __FILE__,__LINE__,\
    #a,(long long)_a,#b,(long long)_b); ++g_fail; } } while (0)

namespace {

// ---------------------------------------------------------------- v1 诊断样本
// 稳态 k=4：闸门把交付压到 30fps、纯工作 26ms（nat 诊断用，**不参与决策**）。
KCapSample steady_k4() {
    KCapSample s;
    s.work_p50_us   = 26000.0;
    s.work_p95_us   = 27500.0;
    s.wait_p50_us   = 7333.0;
    s.period_p50_us = 33333.0;
    s.samples       = 32u;
    return s;
}
// 能力边界：纯工作 40ms（nat=25Hz）⇒ 4×25 = 100 < 0.92C。
KCapSample too_heavy() {
    KCapSample s;
    s.work_p50_us   = 40000.0;
    s.work_p95_us   = 41000.0;
    s.wait_p50_us   = 2666.0;
    s.period_p50_us = 42666.0;
    s.samples       = 32u;
    return s;
}

// ---------------------------------------------------------------- v2 观测窗
// ① k=4 实测（2026-12-12 23:23）：in=30、out=120、wait=18ms ⇒ 压着但正好 C。
KCapWindow w_held_k4() {
    KCapWindow w;
    w.in_hz = 30.0; w.out_decl_hz = 120.0; w.wait_p50_us = 18000.0; w.samples = 32u;
    return w;
}
// ② 降档后实测（23:26）：k=3、in=30.6、out=91.9、wait=0.3ms ⇒ 门开着但饥饿。
KCapWindow w_free_starved() {
    KCapWindow w;
    w.in_hz = 30.6; w.out_decl_hz = 91.8; w.wait_p50_us = 300.0; w.samples = 32u;
    return w;
}
// ③ 同轮后段：k=3、in=38.4、out=115.2、wait=0.3ms ⇒ 门开着、差一点（带内下沿之上）。
KCapWindow w_free_near_c() {
    KCapWindow w;
    w.in_hz = 38.4; w.out_decl_hz = 115.2; w.wait_p50_us = 300.0; w.samples = 32u;
    return w;
}
// ④ 输入很快：k=4、in=70 ⇒ 能力只需 2 档（门开着 ⇒ 可以降）。
KCapWindow w_free_fast() {
    KCapWindow w;
    w.in_hz = 70.0; w.out_decl_hz = 120.0; w.wait_p50_us = 200.0; w.samples = 32u;
    return w;
}
// ⑤ 带内保持：k=4、in=31、out=124(clamp 到 120)、wait 18ms ⇒ HeldAtC。
KCapWindow w_held_band() {
    KCapWindow w;
    w.in_hz = 31.0; w.out_decl_hz = 119.0; w.wait_p50_us = 17000.0; w.samples = 32u;
    return w;
}

}  // namespace

// ---------------------------------------------------------------- v1：诊断估计
void test_estimate_diag() {
    // 稳态 k=4：nat_lo = nat_hi = 38.46（诊断值）
    {
        KCapEstimate e = estimate_k_capacity(steady_k4(), 120.0, 2u, 4u);
        CHECK(e.valid);
        CHECK(e.nat_lo_hz > 38.0 && e.nat_lo_hz < 39.0);
        CHECK_EQ(e.k_need_max, 4u);
        CHECK(e.out_max_hz > 119.9);
    }
    // 能力边界：4×25=100 < 110.4
    {
        KCapEstimate e = estimate_k_capacity(too_heavy(), 120.0, 2u, 4u);
        CHECK(e.valid);
        CHECK(e.out_max_hz > 99.0 && e.out_max_hz < 101.0);
        CHECK_EQ(e.k_need_max, 4u);              // ceil(120/25)=5 → clamp 4
    }
    // 数据不足 / 自相矛盾 ⇒ valid=false
    {
        KCapSample s = steady_k4(); s.samples = 4u;
        CHECK(!estimate_k_capacity(s, 120.0, 2u, 4u).valid);
        KCapSample b = steady_k4(); b.wait_p50_us = 40000.0;   // wait >= period
        CHECK(!estimate_k_capacity(b, 120.0, 2u, 4u).valid);
        CHECK(!estimate_k_capacity(steady_k4(), 0.0, 2u, 4u).valid);
    }
}

// ---------------------------------------------------------------- 协议闭环
void test_protocol_outside() {
    WorkSampler ws;
    for (uint32_t fid = 1; fid <= 16; ++fid) {
        const uint64_t begin = static_cast<uint64_t>(fid) * 30000ull;
        CHECK(ws.add(fid, begin, begin + 21000ull, begin + 21000ull));
    }
    CHECK(ws.ready());
    CHECK_EQ(ws.work_p50(), 21000u);
    CHECK_EQ(ws.outside_p50(), 9000u);            // period − work − wait

    mgpu::DfSync s{};
    CHECK(publish_cap(ws, s, 30000u));
    const CapView v = cap_view(s);
    CHECK(v.valid);
    CHECK_EQ(v.outside_p50_us, 9000u);            // 字段终于被写了
    CHECK_EQ(s.cap.period_p50_us, 30000u);
}

// ---------------------------------------------------------------- v2：决策核
// ① 实测 k=4：压着 + out=120 ⇒ HeldAtC，永不换档（这就是本轮的真机目标态）
void test_v2_held_at_c() {
    KCapConfigV2 cfg;
    KCapGovernorV2 g; g.configure(cfg);
    KCapGovernorV2::Output o = g.step(w_held_k4(), 0);
    CHECK(o.state == KCapState::HeldAtC);
    CHECK(o.act == KCapGovernorV2::Action::Start);
    CHECK_EQ(o.k, 2u);                    // 压着时首帧不猜，落在 k_min
    for (int i = 1; i <= 20; ++i) {
        o = g.step(w_held_k4(), static_cast<int64_t>(i) * 200000000LL);
        CHECK(o.act == KCapGovernorV2::Action::None);
        CHECK(o.state == KCapState::HeldAtC);
        CHECK(!o.infeasible);
    }
    // 从 k=4 起步也一样保持
    KCapGovernorV2 g2; g2.configure(cfg);
    (void)g2.step(w_free_near_c(), 0);    // Start → k=4 (ceil(120/38.4)=4)
    CHECK_EQ(g2.k(), 4u);
    for (int i = 1; i <= 10; ++i) {
        o = g2.step(w_held_k4(), 2200000000LL + static_cast<int64_t>(i) * 200000000LL);
        CHECK_EQ(o.k, 4u);
        CHECK(o.act == KCapGovernorV2::Action::None);
    }
}

// ② 门开着、k 偏小（in=38.4 ⇒ 需要 4 档）⇒ 逐档升（Free 分支）
void test_v2_free_upshift() {
    KCapConfigV2 cfg;
    KCapGovernorV2 g; g.configure(cfg);
    KCapGovernorV2::Output o = g.step(w_free_fast(), 0);      // Free: k_need=2 ⇒ k=2
    CHECK(o.state == KCapState::Free);
    CHECK_EQ(o.k, 2u);
    o = g.step(w_free_near_c(), 2200000000LL);
    CHECK(o.act == KCapGovernorV2::Action::None);             // streak=1
    o = g.step(w_free_near_c(), 2400000000LL);
    CHECK(o.act == KCapGovernorV2::Action::None);
    o = g.step(w_free_near_c(), 2600000000LL);
    CHECK(o.act == KCapGovernorV2::Action::Up);
    CHECK_EQ(o.k, 3u);
    CHECK(o.reset);
    // 继续到 4（k_need = ceil(120/38.4) = 4）
    (void)g.step(w_free_near_c(), 4800000000LL);
    (void)g.step(w_free_near_c(), 5000000000LL);
    o = g.step(w_free_near_c(), 5200000000LL);
    CHECK(o.act == KCapGovernorV2::Action::Up);
    CHECK_EQ(o.k, 4u);
    // 实测 k=3 那一刻（in=30.6）在 k=4 上就是"刚够"：k_need=4 ⇒ 不动
    o = g.step(w_free_starved(), 7400000000LL);
    CHECK(o.state == KCapState::Free);
    CHECK_EQ(o.k_need, 4u);
    CHECK(o.act == KCapGovernorV2::Action::None);
}

// ③ 门开着、k 偏大（in=70 ⇒ 只需 2 档）⇒ 可以降（凭据充分）
void test_v2_free_downshift() {
    KCapConfigV2 cfg;
    KCapGovernorV2 g; g.configure(cfg);
    (void)g.step(w_free_near_c(), 0);     // Start → k=4
    CHECK_EQ(g.k(), 4u);
    KCapGovernorV2::Output o{};
    for (int i = 1; i <= 3; ++i) {        // 3 窗 + dwell
        o = g.step(w_free_fast(), 2200000000LL + static_cast<int64_t>(i) * 200000000LL);
    }
    CHECK(o.state == KCapState::Free);
    CHECK(o.act == KCapGovernorV2::Action::Down);
    CHECK_EQ(o.k, 3u);
    // 继续降：k_need=2 ⇒ 再降一档（3 窗）
    (void)g.step(w_free_fast(), 4600000000LL);
    (void)g.step(w_free_fast(), 4800000000LL);
    o = g.step(w_free_fast(), 5000000000LL);
    CHECK(o.act == KCapGovernorV2::Action::Down);
    CHECK_EQ(o.k, 2u);
    // 到底（k_min=2）后保持
    for (int i = 0; i < 5; ++i) {
        o = g.step(w_free_fast(), 7200000000LL + static_cast<int64_t>(i) * 200000000LL);
        CHECK_EQ(o.k, 2u);
        CHECK(o.act == KCapGovernorV2::Action::None);
    }
}

// ④ allow_down=false：门开着也不降；压着时同样不降（默认）
void test_v2_allow_down_off() {
    KCapConfigV2 cfg; cfg.allow_down = false;
    KCapGovernorV2 g; g.configure(cfg);
    (void)g.step(w_free_near_c(), 0);
    CHECK_EQ(g.k(), 4u);
    for (int i = 1; i <= 20; ++i) {
        const auto o = g.step(w_free_fast(), static_cast<int64_t>(i) * 200000000LL);
        CHECK_EQ(o.k, 4u);
        CHECK(o.act == KCapGovernorV2::Action::None);
    }
}

// ⑤ HeldAtC 探针（默认关；打开且 out≥band_hi 时降一档）
void test_v2_probe() {
    KCapConfigV2 cfg; cfg.allow_probe = true;
    KCapGovernorV2 g; g.configure(cfg);
    (void)g.step(w_free_near_c(), 0);      // k=4
    KCapGovernorV2::Output o{};
    for (int i = 1; i <= 3; ++i) {
        o = g.step(w_held_band(), 2200000000LL + static_cast<int64_t>(i) * 200000000LL);
    }
    CHECK(o.state == KCapState::HeldAtC);
    CHECK(o.act == KCapGovernorV2::Action::Down);
    CHECK_EQ(o.k, 3u);
    // 默认（allow_probe=false）时同样的窗口不动作
    KCapConfigV2 c2; KCapGovernorV2 g2; g2.configure(c2);
    (void)g2.step(w_free_near_c(), 0);
    for (int i = 1; i <= 10; ++i) {
        o = g2.step(w_held_band(), 2200000000LL + static_cast<int64_t>(i) * 200000000LL);
        CHECK_EQ(o.k, 4u);
        CHECK(o.act == KCapGovernorV2::Action::None);
    }
}

// ⑥ 压着且 out < band_lo·C ⇒ Starved 升档；到 k_max 仍不够 ⇒ infeasible；无样本 ⇒ Invalid
void test_v2_starved_and_infeasible() {
    KCapConfigV2 cfg;
    KCapGovernorV2 g; g.configure(cfg);
    KCapWindow starve;                       // 压着，但只吃到 88 Hz（4×22）
    starve.in_hz = 22.0; starve.out_decl_hz = 88.0; starve.wait_p50_us = 18000.0;
    starve.samples = 32u;
    KCapGovernorV2::Output o = g.step(starve, 0);
    CHECK(o.state == KCapState::Starved);    // 压着 + out_ratio 0.73 < 0.92
    CHECK_EQ(o.k, 2u);                       // 压着时首帧落在 k_min
    (void)g.step(starve, 2200000000LL);
    (void)g.step(starve, 2400000000LL);
    o = g.step(starve, 2600000000LL);
    CHECK(o.act == KCapGovernorV2::Action::Up);
    CHECK_EQ(o.k, 3u);
    (void)g.step(starve, 4800000000LL);
    (void)g.step(starve, 5000000000LL);
    o = g.step(starve, 5200000000LL);
    CHECK(o.act == KCapGovernorV2::Action::Up);
    CHECK_EQ(o.k, 4u);
    // 顶到 k_max：仍 88 < 110.4 ⇒ infeasible，不再动作
    for (int i = 0; i < 3; ++i) {
        o = g.step(starve, 7400000000LL + static_cast<int64_t>(i) * 200000000LL);
    }
    CHECK(o.infeasible);
    CHECK_EQ(o.k, 4u);
    CHECK(o.act == KCapGovernorV2::Action::None);

    KCapWindow bad{};  bad.samples = 2u;      // 无样本
    o = g.step(bad, 9000000000LL);
    CHECK(o.state == KCapState::Invalid);
    CHECK_EQ(o.k, 4u);
}

// ⑦ MEASURE 辅助棘轮：门开时一次定 k（用户新定义）
void test_measure_fast_k() {
    KCapMeasureIn m;
    m.c_hz = 120.0; m.k_min = 2u; m.k_max = 4u;
    m.samples = 8u; m.wait_p50_us = 300.0;
    // 门开着、in=30 ⇒ 直接 k=4（等效于 1.2s 后 w 决策 + 逐档爬的结果）
    m.in_free_hz = 30.0;
    KCapMeasureOut o = k_from_measure(m);
    CHECK(o.ready);
    CHECK_EQ(o.k, 4u);
    // 其它输入率（★ 2026-12-16 稳定 120Hz 标准：扣 8% 开销 + 留 5% 余量）
    m.in_free_hz = 38.4; o = k_from_measure(m); CHECK(o.ready); CHECK_EQ(o.k, 4u);
    m.in_free_hz = 39.5; o = k_from_measure(m); CHECK(o.ready); CHECK_EQ(o.k, 4u);
    m.in_free_hz = 45.0; o = k_from_measure(m); CHECK(o.ready); CHECK_EQ(o.k, 4u);  // 因边界无余量仍取 4
    m.in_free_hz = 48.0; o = k_from_measure(m); CHECK(o.ready); CHECK_EQ(o.k, 3u);
    m.in_free_hz = 70.0; o = k_from_measure(m); CHECK(o.ready); CHECK_EQ(o.k, 2u);
    m.in_free_hz = 200.0; o = k_from_measure(m); CHECK(o.ready); CHECK_EQ(o.k, 2u);  // clamp k_min
    // 还在加载（in < 8Hz）⇒ 不给结论（避免"菜单里定 k"）
    m.in_free_hz = 2.0;
    o = k_from_measure(m);
    CHECK(!o.ready);
    CHECK(std::strcmp(o.why, "low_in") == 0);
    // gate 没放开（wait=18ms）⇒ 不是自由样本
    m.in_free_hz = 30.0; m.wait_p50_us = 18000.0;
    o = k_from_measure(m);
    CHECK(!o.ready);
    CHECK(std::strcmp(o.why, "gated") == 0);
    // 样本不足
    m.wait_p50_us = 300.0; m.samples = 3u;
    CHECK(!k_from_measure(m).ready);
}

int main() {
    test_estimate_diag();
    test_protocol_outside();
    test_v2_held_at_c();
    test_v2_free_upshift();
    test_v2_free_downshift();
    test_v2_allow_down_off();
    test_v2_probe();
    test_v2_starved_and_infeasible();
    test_measure_fast_k();
    std::printf("%s: pass=%d fail=%d\n", g_fail ? "FAIL" : "OK", g_pass, g_fail);
    return g_fail ? 1 : 0;
}


