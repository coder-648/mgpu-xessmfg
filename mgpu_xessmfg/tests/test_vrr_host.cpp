// ============================================================================
//  mgpu_xessmfg / tests / test_vrr_host.cpp
//
//  28_VRR_HOST 的可执行规范：VRR 判定状态机 / 呈现模式 / VRR 带 / D 慢跟随。
//  纯逻辑，Linux 可跑（ctest: mgpu_vrr_host_tests）。
// ============================================================================
#include <cmath>
#include <cstdint>
#include <cstdio>

#include "mgpu/runtime/vrr_host.h"

using namespace mgpu::runtime;

static int g_fail = 0, g_pass = 0;
#define CHECK(c) do { if (c) { ++g_pass; } else { ++g_fail; \
    std::printf("FAIL %s:%d  %s\n", __FILE__, __LINE__, #c); } } while (0)
#define CHECK_NEAR(a, b, tol) do { const double _a = (a), _b = (b), _t = (tol); \
    if (std::fabs(_a - _b) <= _t) { ++g_pass; } else { ++g_fail; \
    std::printf("FAIL %s:%d  %s=%.4f ~ %s=%.4f (tol %.4f)\n", \
                __FILE__, __LINE__, #a, _a, #b, _b, _t); } } while (0)

namespace {

VrrConfig cfg_120_48() {
    VrrConfig c;
    c.c_max_hz = 120.0;
    c.c_min_hz = 48.0;
    return c;
}

VrrWindowSample fast_sample(uint32_t k = 3u, double D_ms = 25.0) {
    VrrWindowSample s;
    s.present_p50_ms = 0.8;
    s.present_p99_ms = 1.5;
    s.present_max_ms = 2.0;
    s.D_ms = D_ms;
    s.k = k;
    s.out_decl_hz = (D_ms > 0.0) ? (static_cast<double>(k) * 1000.0 / D_ms) : 0.0;
    s.out_meas_hz = s.out_decl_hz;
    s.presents = 40u;
    return s;
}

VrrWindowSample slow_sample(uint32_t k = 3u, double D_ms = 25.0) {
    VrrWindowSample s = fast_sample(k, D_ms);
    s.present_p50_ms = 8.0;
    s.present_p99_ms = 12.0;
    s.present_max_ms = 16.0;
    return s;
}

// ------------------------------------------------------------------ 带 ----
void test_k_band() {
    const VrrConfig cfg = cfg_120_48();
    uint32_t lo = 0, hi = 0;

    // D=26.32ms（38fps 输入）：k ∈ {2,3} —— 3 在带内，输出 114Hz
    vrr_k_band(26.32, cfg, lo, hi);
    CHECK(lo == 2u); CHECK(hi == 3u);

    // D=25.00ms（40fps）：k ∈ {2,3}，k=3 恰好 120Hz
    vrr_k_band(25.00, cfg, lo, hi);
    CHECK(lo == 2u); CHECK(hi == 3u);

    // D=1000/30（30fps）：k ∈ {2,3,4}
    //   边界靠 1e-9 保护：D*C_max/1000 可能是 3.9999999999999996，直接 floor 会少一档。
    vrr_k_band(1000.0 / 30.0, cfg, lo, hi);
    CHECK(lo == 2u); CHECK(hi == 4u);
    // 33.33ms 比 1000/30 略小 → 保守取 hi=3（宁可少一档，也不越出 C_max）
    vrr_k_band(33.33, cfg, lo, hi);
    CHECK(hi == 3u);

    // D=62.50ms：lo = ceil(3.0) = 3，hi = floor(7.5) = 7 → 夹到 kmax
    vrr_k_band(62.50, cfg, lo, hi);
    CHECK(lo == 3u); CHECK(hi == cfg.kmax);

    // D=8ms（125fps 输入，超供）：带塌缩到 kmin
    vrr_k_band(8.0, cfg, lo, hi);
    CHECK(lo == cfg.kmin); CHECK(hi == cfg.kmin);

    // 非法 D：返回全区间
    vrr_k_band(0.0, cfg, lo, hi);
    CHECK(lo == cfg.kmin); CHECK(hi == cfg.kmax);

    // 延迟优先：带内最小 k
    CHECK(vrr_k_goal(26.32, cfg) == 2u);
    CHECK(vrr_k_goal(62.50, cfg) == 3u);
}

void test_clamp_D() {
    const VrrConfig cfg = cfg_120_48();
    // k=3：下限 25.0（120Hz），上限 62.5（48Hz）
    CHECK_NEAR(vrr_clamp_D(20.0, 3u, cfg), 25.0, 1e-9);
    CHECK_NEAR(vrr_clamp_D(70.0, 3u, cfg), 62.5, 1e-9);
    CHECK_NEAR(vrr_clamp_D(26.32, 3u, cfg), 26.32, 1e-9);
    CHECK_NEAR(vrr_clamp_D(0.0, 3u, cfg), 25.0, 1e-9);
    // k=2：16.67 ~ 41.67
    CHECK_NEAR(vrr_clamp_D(10.0, 2u, cfg), 16.6666667, 1e-4);
    CHECK_NEAR(vrr_clamp_D(50.0, 2u, cfg), 41.6666667, 1e-4);
}

void test_band_flags() {
    const VrrConfig cfg = cfg_120_48();
    // k=3 / D=25 → 8.333ms 恰好等于 1/120，不算超供
    CHECK(!vrr_over_supply(25.0, 3u, cfg));
    CHECK(!vrr_lfc_risk(25.0, 3u, cfg));
    // 超供
    CHECK(vrr_over_supply(20.0, 3u, cfg));
    // 低于 VRR 下沿（LFC 风险）
    CHECK(vrr_lfc_risk(70.0, 3u, cfg));
    // 容差内侧：D=24.6 → 8.2ms，比 8.333 小 1.6%（<2% 容差）
    CHECK(!vrr_over_supply(24.6, 3u, cfg));
}

// -------------------------------------------------------------- 状态机 ----
void test_policy_fast_becomes_active() {
    VrrPolicy p(cfg_120_48());
    CHECK(p.state() == VrrState::Unknown);

    // 第 1 个窗口：仍在 Unknown（windows_to_probe = 2）
    VrrWindowResult r = p.on_window(fast_sample());
    CHECK(r.state == VrrState::Unknown);
    CHECK(r.mode == PresentMode::Vsync);
    // 第 2 个：进入 Probing（本窗不推进 Active）
    r = p.on_window(fast_sample());
    CHECK(r.state == VrrState::Probing);
    // 连续 3 个"快"窗口 → Active
    CHECK(p.on_window(fast_sample()).state == VrrState::Probing);
    CHECK(p.on_window(fast_sample()).state == VrrState::Probing);
    r = p.on_window(fast_sample());
    CHECK(r.state == VrrState::Active);
    CHECK(r.changed);
    CHECK(r.mode == PresentMode::Vsync);
    CHECK(present_sync(r.mode) == 1u);
    CHECK(present_flags(r.mode, true) == 0u);
    // 带内：k=3 / D=25 不超供、不 LFC
    CHECK(!r.over_supply);
    CHECK(!r.lfc_risk);
    CHECK(r.k_band_lo == 2u && r.k_band_hi == 3u);
}

void test_policy_slow_becomes_novrr() {
    VrrPolicy p(cfg_120_48());
    p.on_window(slow_sample());
    p.on_window(slow_sample());               // -> Probing
    CHECK(p.state() == VrrState::Probing);
    p.on_window(slow_sample());
    p.on_window(slow_sample());
    VrrWindowResult r = p.on_window(slow_sample());
    CHECK(r.state == VrrState::NoVrr);
    CHECK(r.mode == PresentMode::Immediate);  // v3 auto-fallback 形态
    CHECK(present_sync(r.mode) == 0u);
    CHECK(present_flags(r.mode, true) == 0u); // Immediate 不传 tearing flag
    // NoVrr 是粘性的：后续"快"样本也不复位
    r = p.on_window(fast_sample());
    CHECK(r.state == VrrState::NoVrr);
}

void test_policy_active_drops_on_slow() {
    VrrPolicy p(cfg_120_48());
    for (int i = 0; i < 6; ++i) { p.on_window(fast_sample()); }
    CHECK(p.state() == VrrState::Active);
    // 单次"慢"不足以下降（windows_to_drop = 2），且会被"快"清零
    p.on_window(slow_sample());
    CHECK(p.state() == VrrState::Active);
    p.on_window(fast_sample());
    CHECK(p.state() == VrrState::Active);
    // 连续 2 个"慢" → NoVrr
    p.on_window(slow_sample());
    p.on_window(slow_sample());
    CHECK(p.state() == VrrState::NoVrr);
}

void test_policy_middle_band_does_not_advance() {
    VrrConfig cfg = cfg_120_48();
    VrrPolicy p(cfg);
    for (int i = 0; i < 6; ++i) { p.on_window(fast_sample()); }
    CHECK(p.state() == VrrState::Active);

    VrrWindowSample mid = fast_sample();
    mid.present_p50_ms = 4.5;   // 3.0 < 4.5 < 6.0：既非快也非慢
    p.on_window(mid);
    CHECK(p.state() == VrrState::Active);

    // Probing 里"中间态"会清零计数：2 快 + 1 中 + 2 快 不应进 Active
    VrrPolicy q(cfg);
    q.on_window(mid); q.on_window(mid);          // -> Probing
    CHECK(q.state() == VrrState::Probing);
    q.on_window(fast_sample()); q.on_window(fast_sample());
    q.on_window(mid);                            // 清零
    q.on_window(fast_sample()); q.on_window(fast_sample());
    CHECK(q.state() == VrrState::Probing);
}

void test_policy_force_off() {
    VrrPolicy p(cfg_120_48());
    p.set_force_off(true);
    CHECK(p.state() == VrrState::NoVrr);
    VrrWindowResult r = p.on_window(fast_sample());
    CHECK(r.state == VrrState::NoVrr);
    CHECK(r.force_off);
    CHECK(r.mode == PresentMode::Immediate);
}

void test_policy_force_tearing() {
    VrrPolicy p(cfg_120_48());
    for (int i = 0; i < 6; ++i) { p.on_window(fast_sample()); }
    CHECK(p.effective_mode() == PresentMode::Vsync);
    p.set_force_tearing(true);
    CHECK(p.effective_mode() == PresentMode::Tearing);
    VrrWindowResult r = p.on_window(fast_sample());
    CHECK(r.mode == PresentMode::Tearing);
    CHECK(present_sync(r.mode) == 0u);
    CHECK(present_flags(r.mode, true) == kPresentAllowTearing);
    CHECK(present_flags(r.mode, false) == 0u);   // 链没带 flag 时必须为 0
}

void test_policy_comp_follow_proxy() {
    VrrPolicy p(cfg_120_48());
    VrrWindowSample s = fast_sample(3u, 26.32);   // out_decl ≈ 114.0
    s.comp_period_ms = 1000.0 / 114.0;            // DWM 合成跟着走
    VrrWindowResult r = p.on_window(s);
    CHECK(r.comp_follow);
    s.comp_period_ms = 1000.0 / 120.0;            // 钉在 120Hz → 不跟随
    r = p.on_window(s);
    CHECK(!r.comp_follow);
    s.comp_period_ms = 0.0;                        // 不可测
    r = p.on_window(s);
    CHECK(!r.comp_follow);
}

void test_policy_flags_oversupply_lfc() {
    VrrPolicy p(cfg_120_48());
    // D=20ms with k=3：输出要 150Hz > 120 → 超供
    VrrWindowResult r = p.on_window(fast_sample(3u, 20.0));
    CHECK(r.over_supply);
    CHECK(!r.lfc_risk);
    // D=70ms with k=3：输出 42.9Hz < 48 → LFC
    r = p.on_window(fast_sample(3u, 70.0));
    CHECK(!r.over_supply);
    CHECK(r.lfc_risk);
}

// ------------------------------------------------------------- D 整形 ----
void test_budget_slow_follow() {
    const VrrConfig cfg = cfg_120_48();
    VrrBudget b;
    CHECK_NEAR(b.feed(), 0.0, 1e-12);

    // 首次直接取夹紧后的 goal
    CHECK_NEAR(b.update(26.32, 3u, cfg), 26.32, 1e-9);
    // 死区内（±0.4ms）不动
    CHECK_NEAR(b.update(26.60, 3u, cfg), 26.32, 1e-9);
    CHECK_NEAR(b.update(26.00, 3u, cfg), 26.32, 1e-9);
    // 出死区：上升每批最多 +0.30ms（单批精确可预测）
    CHECK_NEAR(b.update(40.0, 3u, cfg), 26.62, 1e-9);
    // 连续上升最终进入 goal 的死区（稳态误差 ≤ hold_ms）
    for (int i = 0; i < 200; ++i) { b.update(40.0, 3u, cfg); }
    CHECK(std::fabs(b.feed() - 40.0) <= 0.4 + 1e-9);
    CHECK(b.feed() <= 40.0 + 1e-9);
    // 下降每批最多 -0.50ms
    {
        const double before = b.feed();
        CHECK_NEAR(b.update(30.0, 3u, cfg), before - 0.50, 1e-9);
    }
    for (int i = 0; i < 200; ++i) { b.update(30.0, 3u, cfg); }
    CHECK(std::fabs(b.feed() - 30.0) <= 0.4 + 1e-9);
    // goal 低于带下限：先被夹到 25.0（k=3 的下限），再按 -0.5/批 下降
    {
        const double before = b.feed();
        CHECK_NEAR(b.update(10.0, 3u, cfg), before - 0.50, 1e-9);
    }
    for (int i = 0; i < 200; ++i) { b.update(10.0, 3u, cfg); }
    CHECK(std::fabs(b.feed() - 25.0) <= 0.4 + 1e-9);
    // 永远不越出 VRR 带
    CHECK(b.feed() >= 25.0 - 1e-9 && b.feed() <= 62.5 + 1e-9);
}

void test_budget_hold_reduces_refresh_jitter() {
    const VrrConfig cfg = cfg_120_48();
    VrrBudget b;
    b.update(26.32, 3u, cfg);
    // 输入在 26.0~26.7 之间抖动（相对 26.32 全部落在 ±0.4 死区内）
    const double seq[] = { 26.32, 26.60, 26.70, 26.10, 26.00, 26.50, 26.45 };
    for (double g : seq) { CHECK_NEAR(b.update(g, 3u, cfg), 26.32, 1e-9); }
    // 输出率因此固定（不是 110~115 的跳变）
    CHECK_NEAR(3.0 * 1000.0 / b.feed(), 113.98, 0.05);
    // 反例：0.8ms 的抖动会出死区（0.3ms/批 追一次），这才是"需要整形"的输入
    CHECK(b.update(27.12, 3u, cfg) > 26.32);
}

void test_policy_flip_evidence() {
    const VrrConfig cfg = cfg_120_48();

    // 90Hz 请求 + rpp≈1.0：面板跟随 => VRR。即使 present 耗时落在"中间态"，
    // 强证据也应把状态推进到 Active。
    VrrPolicy p(cfg);
    for (int i = 0; i < 6; ++i) {
        VrrWindowSample s = fast_sample(1u, 1000.0 / 90.0);
        s.present_p50_ms = 4.5;
        s.out_decl_hz = 90.0;
        s.refresh_per_present = 1.0;
        const VrrWindowResult r = p.on_window(s);
        if (i == 5) {
            CHECK(r.state == VrrState::Active);
            CHECK(r.flip_vrr);
            CHECK(!r.flip_fixed);
        }
    }

    // 90Hz 请求 + rpp≈0.75：面板按 120 扫 => 固定刷新。翻转证据**覆盖**"耗时很快"。
    VrrPolicy q(cfg);
    for (int i = 0; i < 6; ++i) {
        VrrWindowSample s = fast_sample(1u, 1000.0 / 90.0);
        s.present_p50_ms = 0.9;
        s.out_decl_hz = 90.0;
        s.refresh_per_present = 0.75;
        const VrrWindowResult r = q.on_window(s);
        if (i == 5) {
            CHECK(r.state == VrrState::NoVrr);
            CHECK(r.flip_fixed);
            CHECK(!r.flip_vrr);
            CHECK(r.mode == PresentMode::Immediate);
        }
    }

    // 120Hz 请求（≈C_max）时 rpp 恒为 1，没有区分力 -> 不产生翻转判定。
    VrrPolicy z(cfg);
    VrrWindowSample s = fast_sample(1u, 1000.0 / 120.0);
    s.out_decl_hz = 120.0;
    s.refresh_per_present = 1.0;
    const VrrWindowResult r = z.on_window(s);
    CHECK(!r.flip_vrr);
    CHECK(!r.flip_fixed);

    // 37.5fps + k=1（D=26.7ms）：低于 C_min=48 -> 面板 2× 我们（LFC 复帧）。
    //   这是 P1 真机实测到的形态（flip=76Hz / rpp=2.03）。VRR 仍算"在跟"（不是固定刷新），
    //   但要靠 FLIP_LFC / LFC_RISK 提示"该上 k≥2 了"。
    VrrPolicy w(cfg);
    for (int i = 0; i < 6; ++i) {
        VrrWindowSample t = fast_sample(1u, 1000.0 / 37.5);
        t.present_p50_ms = 0.8;
        t.out_decl_hz = 37.5;
        t.refresh_per_present = 2.03;
        const VrrWindowResult rr = w.on_window(t);
        if (i == 5) {
            CHECK(rr.flip_lfc);
            CHECK(!rr.flip_vrr);
            CHECK(!rr.flip_fixed);
            CHECK(rr.state == VrrState::Active);
            CHECK(rr.lfc_risk);        // D/k 也独立报同一件事
        }
    }
}

void test_policy_flip_absolute() {
    const VrrConfig cfg = cfg_120_48();

    // 绝对判据（优先路径）：44fps 输入、面板 74Hz -> LFC 复帧（不是 2.0 整倍数，
    //   真机实测 rpp=1.64~1.70，用 rpp 窗口 [1.8,2.2] 会漏判）。
    VrrPolicy p(cfg);
    for (int i = 0; i < 6; ++i) {
        VrrWindowSample s = fast_sample(1u, 1000.0 / 44.0);
        s.present_p50_ms = 0.9;
        s.out_decl_hz = 44.0;
        s.flip_hz = 74.0;
        s.refresh_per_present = 74.0 / 44.0;
        const VrrWindowResult r = p.on_window(s);
        if (i == 5) {
            CHECK(r.flip_lfc);
            CHECK(!r.flip_fixed);
            CHECK(!r.flip_vrr);
            CHECK(r.state == VrrState::Active);
        }
    }

    // 超供（k/D > C_max）时 Present 阻塞不应把状态打成 NoVrr
    //   实测形态：k=3 @42.9fps -> out_decl=128.8、present=17.7ms、flip=120 -> 只应报 OVER_SUPPLY。
    //   注意：超供时"没有翻转证据"（flip 钉在 C_max 且 out_decl > 0.95*C_max），所以状态只会
    //   **保持**（不会被推进），关键是**不能**降级成 NoVrr。
    {
        VrrPolicy o(cfg);
        for (int i = 0; i < 6; ++i) { o.on_window(fast_sample(1u, 25.0)); }
        CHECK(o.state() == VrrState::Active);
        for (int i = 0; i < 6; ++i) {
            VrrWindowSample s = fast_sample(3u, 1000.0 / 42.9);
            s.present_p50_ms = 17.7;      // 队列满导致的阻塞
            s.present_p99_ms = 18.8;
            s.out_decl_hz = 128.8;
            s.flip_hz = 120.0;
            s.refresh_per_present = 120.0 / 128.8;
            const VrrWindowResult r = o.on_window(s);
            CHECK(r.over_supply);
            CHECK(!r.flip_fixed);          // out_decl 高于 C_max，不产生固定刷新判定
        }
        CHECK(o.state() == VrrState::Active);   // 不因阻塞误判成 NoVrr
        CHECK(o.mode() == PresentMode::Vsync);
    }

    // 面板钉在 C_max=120 -> 固定刷新（即使我们只有 44fps）
    VrrPolicy q(cfg);
    for (int i = 0; i < 6; ++i) {
        VrrWindowSample s = fast_sample(1u, 1000.0 / 44.0);
        s.present_p50_ms = 0.9;
        s.out_decl_hz = 44.0;
        s.flip_hz = 120.0;
        s.refresh_per_present = 120.0 / 44.0;
        const VrrWindowResult r = q.on_window(s);
        if (i == 5) {
            CHECK(r.flip_fixed);
            CHECK(!r.flip_lfc);
            CHECK(r.state == VrrState::NoVrr);
        }
    }

    // 面板 = 我们的输出率 -> 1:1 跟随
    VrrPolicy w(cfg);
    for (int i = 0; i < 6; ++i) {
        VrrWindowSample s = fast_sample(1u, 1000.0 / 44.0);
        s.present_p50_ms = 0.9;
        s.out_decl_hz = 44.0;
        s.flip_hz = 44.2;
        s.refresh_per_present = 1.005;
        const VrrWindowResult r = w.on_window(s);
        if (i == 5) {
            CHECK(r.flip_vrr);
            CHECK(!r.flip_lfc);
            CHECK(!r.flip_fixed);
        }
    }
}

void test_names() {
    CHECK(vrr_state_name(VrrState::Active) != nullptr);
    CHECK(present_mode_name(PresentMode::Tearing) != nullptr);
    CHECK(vrr_state_name(VrrState::NoVrr)[0] == 'n');
    CHECK(present_mode_name(PresentMode::Vsync)[0] == 'V');
}

}  // namespace

int main() {
    test_k_band();
    test_clamp_D();
    test_band_flags();
    test_policy_fast_becomes_active();
    test_policy_slow_becomes_novrr();
    test_policy_active_drops_on_slow();
    test_policy_middle_band_does_not_advance();
    test_policy_force_off();
    test_policy_force_tearing();
    test_policy_comp_follow_proxy();
    test_policy_flags_oversupply_lfc();
    test_policy_flip_evidence();
    test_policy_flip_absolute();
    test_budget_slow_follow();
    test_budget_hold_reduces_refresh_jitter();
    test_names();
    std::printf("test_vrr_host: %d passed, %d failed\n", g_pass, g_fail);
    return g_fail == 0 ? 0 : 1;
}
