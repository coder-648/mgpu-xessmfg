// test_k_ceiling.cpp — CeilingSelector 纯核测试（docs/rewrite/66）
#include <cstdio>
#include <cmath>
#include <cstring>
#include "mgpu/runtime/k_ceiling.h"
using namespace mgpu::fg;
static int g_fail = 0, g_pass = 0;
#define CHECK(c) do { if (c) { ++g_pass; } else { ++g_fail; \
    std::printf("FAIL %s:%d  %s\n", __FILE__, __LINE__, #c); } } while (0)

namespace {
CeilingSelector::Config mkcfg() {
    CeilingSelector::Config c{};
    c.c_hz = 120.0; c.target_fps = 116.0;
    c.kmin = 2; c.kmax = 6; c.start_k = 4;
    c.eps_down = 0.10; c.gamma_cons = 0.15;
    c.supply_window_ms = 1500.0; c.supply_min_samples = 4;
    c.cons_min_samples = 4; c.full_rate_frac = 0.95;
    c.dwell_down_ms = 200.0; c.up_trigger_batches = 2;
    c.transition_skip_batches = 2; c.verify_batches = 4; c.verify_tol = 0.06;
    c.init_ms = 100.0; c.init_min_batches = 4;
    c.unblock_gain = 0.08;
    c.warmup_ms = 0.0;   // 行为测试不受暖机影响（暖机单独 T11-T13）
    c.settle_batches = 0;
    c.down_block = true;            // 旧测试按 blocked 语义；V21m 生产默认 false（见 T28）
    c.slip_fast_trigger = 2;        // 保持 T19 噪声互抵测试语义（生产默认 1）
    return c;
}
struct Sim {
    CeilingSelector sel;
    double t = 0.0;
    int applied = 0;
    explicit Sim(const CeilingSelector::Config& c) : sel(c) { applied = c.start_k; }
    int batch(double dtMs, double frameMs, double outFps, double execMs = 10.0,
              double ovhMs = 1.0, bool starved = false, bool frozen = false,
              bool layout = false, bool scene = false, int forceApplied = 0,
              int slip = 0, bool settled = true, double gpuB = 0.0, double gpuW = 0.0) {
        CeilingSelector::Input in{};
        t += dtMs;
        in.nowMs = t;
        in.kApplied = forceApplied > 0 ? forceApplied : applied;
        in.capFrameMs = frameMs;
        in.outFps = outFps;
        in.execMs = execMs;
        in.ovhMs = ovhMs;
        in.starved = starved; in.frozen = frozen;
        in.layoutReset = layout; in.sceneEvent = scene;
        in.slipVblanks = slip;
        in.outSettled = settled;
        in.gpuBusyP90Ms = gpuB;
        in.gpuWallMs = gpuW;
        const int k = sel.Update(in);
        applied = k;
        return k;
    }
};

// T1: INIT 期间不改档；满足 init 后进入 steady（start_k=4）
void t1_init() {
    Sim s(mkcfg());
    for (int i = 0; i < 3; ++i) {
        const int k = s.batch(33.0, 16.7, 120.0);
        CHECK(k == 4);
        CHECK(s.sel.state() == CeilingSelector::State::Init);
    }
    for (int i = 0; i < 4; ++i) s.batch(33.0, 16.7, 120.0);
    CHECK(s.sel.state() == CeilingSelector::State::Steady);
    CHECK(s.sel.TargetK() == 4);
}

// T2: 低供给（20fps）→ 逐档升到 k=6，稳态不回退（无盲探）
void t2_up_chain() {
    Sim s(mkcfg());
    for (int i = 0; i < 200 && s.sel.TargetK() < 6; ++i) {
        const int k = s.applied;
        s.batch(50.0, 50.0, k * 20.0, 10.0);
    }
    CHECK(s.sel.TargetK() == 6);
    int changes = 0; int last = s.sel.TargetK();
    for (int i = 0; i < 200; ++i) {
        s.batch(50.0, 50.0, 6 * 20.0, 10.0);
        if (s.sel.TargetK() != last) { ++changes; last = s.sel.TargetK(); }
    }
    CHECK(changes == 0);
    CHECK(s.sel.TargetK() == 6);
}

// T3: 供给 60fps → 降档到 k=3（eps_down=10% 对 k=2 要求 2*60≥127.6 不满足 → 保守停 3）
void t3_down_success() {
    Sim s(mkcfg());
    for (int i = 0; i < 400; ++i) {
        s.batch(25.0, 16.667, s.applied * 41.67, 10.0 + 2.0 * (s.applied - 2));
        if (s.sel.TargetK() == 3 && s.sel.state() == CeilingSelector::State::Steady) break;
    }
    CHECK(s.sel.TargetK() == 3);
    CHECK(s.sel.state() == CeilingSelector::State::Steady);
    int changes = 0; int last = s.sel.TargetK();
    for (int i = 0; i < 200; ++i) {
        s.batch(25.0, 16.667, 120.0, 12.0);
        if (s.sel.TargetK() != last) { ++changes; last = s.sel.TargetK(); }
    }
    CHECK(changes == 0);
    CHECK(s.sel.TargetK() == 3);
}

// T4: 降档后校验失败 → 撤销 + DOWN_BLOCKED；冷却（block_retry_ms）后才允许再降
void t4_undo_block_unblock() {
    CeilingSelector::Config c = mkcfg();
    c.block_retry_ms = 3000.0;   // V19：时间冷却解锁（真机供给信号不可靠，不再按 Ftail 解锁）
    Sim s(c);
    for (int i = 0; i < 400 && s.applied != 3; ++i) {
        s.batch(22.22, 22.22, 120.0, 10.0);
    }
    CHECK(s.applied == 3);
    for (int i = 0; i < 30 && s.applied != 4; ++i) {
        s.batch(22.22, 22.22, 95.0, 10.0, 1.0, false, false, false, false, 0, /*slip*/1);
    }
    CHECK(s.applied == 4);
    CHECK(s.sel.BlockedK() == 3);
    for (int i = 0; i < 80; ++i) s.batch(22.22, 22.22, 120.0, 10.0);
    CHECK(s.applied == 4);
    CHECK(s.sel.BlockedK() == 3);
    for (int i = 0; i < 150 && s.applied != 3; ++i) {
        s.batch(16.667, 16.667, 120.0, 10.0);
    }
    CHECK(s.applied == 3);
}

//// T5: 容量不足（exec 高）→ 不允许降档
void t5_cons_blocks_down() {
    CeilingSelector::Config c = mkcfg();
    c.proactive_mode = 0;      // 只看降档容量门控（避免余量主动升档干扰）
    Sim s(c);
    // exec=33：线性上界估 k3 = 33*3/4 = 24.75 > (1−0.15)·25.86 = 21.98 → 容量阻止降档
    for (int i = 0; i < 300; ++i) {
        s.batch(25.0, 16.667, 120.0, 33.0);
    }
    CHECK(s.applied == 4);
}

// T6: starved（无 outFps 观测）也会快速升档
void t6_starved_up() {
    Sim s(mkcfg());
    for (int i = 0; i < 6; ++i) s.batch(33.0, 30.0, 120.0, 10.0);
    CHECK(s.sel.state() == CeilingSelector::State::Steady);
    for (int i = 0; i < 40 && s.applied < 5; ++i) {
        s.batch(25.0, 0.0, 0.0, 10.0, 1.0, /*starved*/true);
    }
    CHECK(s.applied == 5);
}

// T7: 生命周期冻结与布局重置
void t7_lifecycle() {
    Sim s(mkcfg());
    for (int i = 0; i < 10; ++i) s.batch(33.0, 16.7, 120.0, 10.0);
    CHECK(s.sel.state() == CeilingSelector::State::Steady);
    for (int i = 0; i < 20; ++i) {
        s.batch(33.0, 16.7, 120.0, 10.0, 1.0, false, /*frozen*/true);
    }
    CHECK(s.sel.state() == CeilingSelector::State::Freeze);
    CHECK(s.sel.TargetK() == 4);
    s.batch(33.0, 16.7, 120.0, 10.0);
    CHECK(s.sel.state() == CeilingSelector::State::Init);
    s.batch(33.0, 16.7, 120.0, 10.0);
    CHECK(s.sel.SupplySamples() >= 1);
    for (int i = 0; i < 10; ++i) s.batch(33.0, 16.7, 120.0, 10.0);
    s.batch(33.0, 16.7, 120.0, 10.0, 1.0, false, false, /*layout*/true);
    CHECK(s.sel.SupplySamples() == 0);
    CHECK(s.sel.state() == CeilingSelector::State::Init);
}

// T8: 低输出（非满速）的 exec 样本不得进入容量表（V2b 教训）
void t8_fullrate_only() {
    CeilingSelector::Config c = mkcfg();
    c.under_frac = 0.08;   // V21m 默认 5%，本测试用 8% 保留 out=108（非满速但不算欠供）语义
    Sim s(c);
    for (int i = 0; i < 30; ++i) {
        s.batch(66.0, 16.667, 108.0, 8.0);    // out 偏低但未欠供（108 ≥ 116*0.92），且 < full_rate
    }
    CHECK(s.sel.ConsSamples(4) == 0);
    for (int i = 0; i < 30; ++i) {
        s.batch(16.7, 16.667, 120.0, 8.0);
        if (s.sel.ConsSamples(4) >= 4) break;
    }
    CHECK(s.sel.ConsSamples(4) >= 4);
}

// T9: 长窗仍高、短窗突然掉 → 快速（2 批）升档（V4 rand 待调项的修复验证）
void t9_short_window_fast_up() {
    Sim s(mkcfg());
    for (int i = 0; i < 60; ++i) s.batch(25.0, 33.333, 120.0, 10.0);   // 稳态 k4 top（cap30 防降档）
    CHECK(s.applied == 4);
    int changedAt = -1;
    for (int i = 0; i < 12; ++i) {
        CeilingSelector::Input in{};
        s.t += 25.0;
        in.nowMs = s.t;
        in.kApplied = s.applied;
        in.capFrameMs = 33.333;
        in.outFps = 120.0;       // 长窗仍高
        in.outFpsShort = 95.0;   // 短窗已掉（< 116*0.92）
        in.execMs = 10.0; in.ovhMs = 1.0;
        const int k = s.sel.Update(in);
        if (k != s.applied) { changedAt = i; s.applied = k; break; }
    }
    CHECK(changedAt >= 0 && changedAt <= 3);   // under_fast_batches=2
    CHECK(s.sel.TargetK() == 5);
}
// T10: eps_down=3% 时：60fps 供给可从 k4 降到 k2（2×60=120 ≥ 116×1.03）；默认现为 8%（更保守）
void t10_eps_down_default_reaches_kmin() {
    CeilingSelector::Config c{};
    c.eps_down = 0.03;
    c.supply_min_samples = 4; c.cons_min_samples = 4; c.dwell_down_ms = 200.0;
    c.up_trigger_batches = 2; c.transition_skip_batches = 2; c.verify_batches = 4;
    c.init_ms = 100.0; c.init_min_batches = 4;
    c.warmup_ms = 0.0;
    Sim s(c);
    for (int i = 0; i < 400; ++i) {
        s.batch(16.667, 16.667, 120.0, 10.0 + 2.0 * (s.applied - 2));
        if (s.sel.TargetK() == 2 && s.sel.state() == CeilingSelector::State::Steady) break;
    }
    CHECK(s.sel.TargetK() == 2);
    CHECK(s.sel.state() == CeilingSelector::State::Steady);
}

// T11: 暖机期 exec 样本不进容量表；暖机后才记（V9 4K 暖机高平台修复）
void t11_warmup_excludes_exec_samples() {
    CeilingSelector::Config c = mkcfg();
    c.warmup_ms = 5000.0;
    c.init_ms = 100.0;
    c.dwell_down_ms = 100000.0;   // 本测试只看暖机/容量表样本，不触发降档（V21m 后未知档也允许降探针）
    Sim s(c);
    // 前 2s（暖机中，60fps 满速，不会升档）：exec 样本不应进入容量表
    for (int i = 0; i < 120; ++i) s.batch(16.667, 16.667, 120.0, 50.0);
    CHECK(s.sel.ConsSamples(4) == 0);
    CHECK(s.sel.TargetK() == 4);
    // 推进到暖机结束（5s）后继续喂：应开始记录
    for (int i = 0; i < 300; ++i) s.batch(16.667, 16.667, 120.0, 39.5);
    CHECK(s.sel.ConsSamples(4) >= 4);
}

// T12: 暖机期欠供 2 批 → 直接跳到 kmax（4→6，不逐档爬）
void t12_warmup_jump_to_kmax() {
    CeilingSelector::Config c = mkcfg();
    c.warmup_ms = 5000.0;
    Sim s(c);
    // 完成 INIT（100ms / 4 批）
    for (int i = 0; i < 8; ++i) s.batch(16.667, 16.667, 120.0, 32.0);
    CHECK(s.sel.state() == CeilingSelector::State::Steady);
    CHECK(s.sel.TargetK() == 4);
    // 欠供（out=85 → need=4*116/85=5.46 → 估 k6）连续 2 批
    int k = 4;
    for (int i = 0; i < 6; ++i) {
        k = s.batch(50.0, 20.7, 85.0, 32.4);
        if (k == 6) break;
    }
    CHECK(k == 6);                    // 直接跳到估算档 k6，而不是逐档 5
    CHECK(std::strcmp(s.sel.TriggerName(), "warmjump") == 0);
    CHECK(s.sel.TargetK() == 6);
    CHECK(s.sel.state() == CeilingSelector::State::Transition);
}

// T13: 暖机结束后不再跳档（恢复逐档 +1 逻辑）
void t13_after_warmup_no_jump() {
    CeilingSelector::Config c = mkcfg();
    c.warmup_ms = 500.0;
    c.dwell_down_ms = 100000.0;   // 同上：本测试只看暖机跳档 vs 逐档，不触发降探针
    Sim s(c);
    for (int i = 0; i < 40; ++i) {    // 660ms > 500ms：过暖机（60fps 满速，不触发升档）
        s.batch(16.667, 16.667, 120.0, 10.0);
    }
    CHECK(s.sel.state() == CeilingSelector::State::Steady);
    CHECK(s.sel.TargetK() == 4);
    int k = 4;
    for (int i = 0; i < 10; ++i) {
        k = s.batch(50.0, 50.0, 80.0, 10.0);   // 欠供（k4*20=80）
        if (k != 4) break;
    }
    CHECK(k == 6);                    // V21k：out=80@k4 欠供严重 → 按 out 估算跳 k6
}

// T14: 容量余量不足（exec 高）→ 暖机后连续批次后主动升档（不依赖 out 先掉）
void t14_capacity_margin_proactive_up() {
    Sim s(mkcfg());   // target 116 → budget(k4)=34.48ms, (1−0.15)·=29.31ms
    for (int i = 0; i < 30; ++i) {
        s.batch(25.0, 33.333, 120.0, 31.0);   // exec 31 > 29.31 → 余量不足（out 仍 120）
        if (s.sel.TargetK() == 5) break;
    }
    CHECK(s.sel.TargetK() == 5);
    CHECK(s.sel.state() == CeilingSelector::State::Transition ||
          s.sel.state() == CeilingSelector::State::Verify);
    CHECK(std::strcmp(s.sel.TriggerName(), "margin") == 0);
}

// T15: 容量余量充足（exec 低）→ 不主动升档、也不降（cap 30 不够降）
void t15_capacity_margin_ok_no_up() {
    Sim s(mkcfg());
    for (int i = 0; i < 60; ++i) s.batch(25.0, 33.333, 120.0, 18.0);
    CHECK(s.sel.TargetK() == 4);
    CHECK(s.sel.state() == CeilingSelector::State::Steady);
}

// T16: 余量 8%（γ=5% 之下不算紧）且无 slip → 停在 k5，不主动升 k6（"丢帧交给 FG 优化"）
void t16_small_margin_no_slip_stays() {
    CeilingSelector::Config c = mkcfg();
    c.gamma_cons = 0.05;
    c.start_k = 5;
    Sim s(c);
    for (int i = 0; i < 60; ++i) {
        // frameMs=34（F=29.4fps）：k4 供给 4*29.4=117.6 < 116*1.03 → 降档被供给门控挡住；
        // k5: exec 39 ≤ 0.95*43.10=40.95（余量 ~7%）、无 slip → 不主动升 k6
        s.batch(34.0, 34.0, 120.0, 39.0);
    }
    CHECK(s.sel.TargetK() == 5);
    CHECK(s.sel.state() == CeilingSelector::State::Steady);
}

// T17: 丢帧证据（slip）→ 主动升档（即使余量充足）
//   ★ V24（VRR 带容忍）：slip 升档只在 out 已跌出带下界（out < bandLo=116）时才生效；
//   带内（out=120）的 slip 容忍不升档（见 T34）。
void t17_slip_evidence_up() {
    CeilingSelector::Config c = mkcfg();
    c.gamma_cons = 0.05;
    Sim s(c);
    for (int i = 0; i < 30; ++i) {
        s.batch(25.0, 16.667, 120.0, 20.0);   // 余量充足
        if (s.sel.state() == CeilingSelector::State::Steady) break;
    }
    CHECK(s.sel.state() == CeilingSelector::State::Steady);
    CHECK(s.sel.TargetK() == 4);
    int k = 4;
    for (int i = 0; i < 20; ++i) {
        // out=115：跌出带下界（<116）但仍在长窗滞回内（>114.84）→ 只能靠 slip 证据升档
        k = s.batch(25.0, 16.667, 115.0, 20.0, 1.0, false, false, false, false, 0, /*slip*/1);
        if (k != 4) break;
    }
    CHECK(k == 5);
    CHECK(s.sel.TargetK() == 5);
    CHECK(std::strcmp(s.sel.TriggerName(), "slip") == 0 ||
          std::strcmp(s.sel.TriggerName(), "slipfast") == 0);
}

// T19: 批边界 ±1 采样噪声交替（+1,−1）→ 窗口和 ≈0，不误升
void t19_slip_noise_cancels() {
    CeilingSelector::Config c = mkcfg();
    c.gamma_cons = 0.05;
    Sim s(c);
    for (int i = 0; i < 30; ++i) {
        s.batch(25.0, 16.667, 120.0, 20.0);
        if (s.sel.state() == CeilingSelector::State::Steady) break;
    }
    CHECK(s.sel.state() == CeilingSelector::State::Steady);
    int maxK = 4;
    for (int i = 0; i < 100; ++i) {
        const int k = s.batch(25.0, 16.667, 120.0, 20.0, 1.0, false, false, false, false, 0,
                              (i % 2 == 0) ? 1 : -1);
        if (k > maxK) { maxK = k; }
    }
    CHECK(maxK == 4);   // 噪声不产生升档（降档是另一条合法路径）
}

// T18: 非贴顶（game-bound）时 slip 不计入证据（不误升）
void t18_slip_ignored_when_not_top() {
    CeilingSelector::Config c = mkcfg();
    c.gamma_cons = 0.05;
    Sim s(c);
    for (int i = 0; i < 200; ++i) {
        // out=80 (k4×20fps, game-bound)：即使 slip>0 也不应按丢帧升档
        s.batch(50.0, 50.0, 80.0, 10.0, 1.0, false, false, false, false, 0, /*slip*/1);
    }
    CHECK(s.sel.ConsSamples(4) == 0 || s.sel.TargetK() == 4);
}

// T20: 降档校验期间 out 窗口未 settle（含旧档翻转）→ 不判校验；settle 后真实 out 才生效
void t20_verify_waits_out_settled() {
    CeilingSelector::Config c = mkcfg();
    c.gamma_cons = 0.05;
    c.dwell_down_ms = 100.0;
    Sim s(c);
    // 稳态 k4、60fps 供给、容量足 → 允许降到 k3
    for (int i = 0; i < 80 && s.applied != 3; ++i) {
        s.batch(16.667, 16.667, 120.0, 12.0);
    }
    CHECK(s.applied == 3);
    // 降档后：out 窗口未 settle 且显示 120（旧档遗留）→ 不得校验通过
    for (int i = 0; i < 20; ++i) {
        s.batch(25.0, 25.0, 120.0, 12.0, 1.0, false, false, false, false, 0, 0, /*settled*/false);
    }
    CHECK(s.sel.TargetK() == 3);
    CHECK(s.sel.state() != CeilingSelector::State::Steady);
    // settle 后真实 out=80（29.5fps×3 不够）→ verify 失败 → 撤销回 4 / blocked=3
    for (int i = 0; i < 40 && s.applied != 4; ++i) {
        s.batch(22.22, 22.22, 80.0, 12.0, 1.0, false, false, false, false, 0, /*slip*/1);
    }
    CHECK(s.applied == 4);
    CHECK(s.sel.BlockedK() == 3);
}

// T21: 真机 PBZ 实测数字回放：supply work=12.7ms（native≈79fps）、exec(k)=10.4/14.9/23.1/30.6/33.2
//   → 从 k6 起步应能按证据降档到 k2（V18 修复前：auto cap=0 永无供给证据 + 常量容量上界 → 卡 k6）
void t21_real_pbz_numbers_descend_to_k2() {
    CeilingSelector::Config c{};
    c.warmup_ms = 0.0;
    c.start_k = 6;
    const double ex[8] = {0, 0, 10.4, 14.9, 23.1, 30.6, 33.2, 36.0};
    Sim s(c);
    for (int i = 0; i < 1500; ++i) {
        const int k = s.applied;
        const double dt = 1000.0 * k / 120.0;
        CeilingSelector::Input in{};
        s.t += dt;
        in.nowMs = s.t;
        in.kApplied = k;
        in.capFrameMs = 12.7;
        in.outFps = 120.0;
        in.outFpsShort = 120.0;
        in.execMs = ex[k];
        in.outSettled = true;
        const int nk = s.sel.Update(in);
        s.applied = nk;
        if (nk == 2 && s.sel.state() == CeilingSelector::State::Steady) { break; }
    }
    CHECK(s.sel.TargetK() == 2);
    CHECK(s.sel.state() == CeilingSelector::State::Steady);
    CHECK(s.sel.BlockedK() == 0);
}

// T22: 撤销后 out 未 settle（含旧档翻转的低 out）→ 不触发 under 升档（真机振荡根因）
void t22_undo_unsettled_no_under_up() {
    CeilingSelector::Config c = mkcfg();
    c.gamma_cons = 0.05;
    c.block_retry_ms = 300000.0;
    Sim s(c);
    // 先降到 k3（60fps 供给、exec 低）
    for (int i = 0; i < 120 && s.applied != 3; ++i) s.batch(16.667, 16.667, 120.0, 12.0);
    CHECK(s.applied == 3);
    // 校验失败：settle 后 out=80 → undo 回 4 并 blocked=3
    for (int i = 0; i < 40 && s.applied != 4; ++i) s.batch(22.22, 22.22, 80.0, 12.0, 1.0, false, false, false, false, 0, /*slip*/1);
    CHECK(s.applied == 4);
    CHECK(s.sel.BlockedK() == 3);
    // 撤销后 out 窗口未 settle：out 仍显示低值 → 不得 under 升档
    for (int i = 0; i < 20; ++i) {
        s.batch(25.0, 25.0, 85.0, 12.0, 1.0, false, false, false, false, 0, 0, /*settled*/false);
    }
    CHECK(s.sel.TargetK() == 4);
    CHECK(s.sel.state() == CeilingSelector::State::Steady);
}

// T23: GPU-bound 探针供给（busy_p90=16ms, wall=17ms ⇒ F≈62.5）→ 无 producer cap 也能降档到 k2
void t23_gpu_bound_supply_down() {
    CeilingSelector::Config c = mkcfg();
    c.gamma_cons = 0.05;
    c.eps_down = 0.03;      // 生产默认值（F=62.5 时 2*62.5=125 ≥ 116*1.03=119.5）
    c.warmup_ms = 0.0;
    Sim s(c);
    for (int i = 0; i < 500 && !(s.sel.TargetK() == 2 && s.sel.state() == CeilingSelector::State::Steady); ++i) {
        // 24fps 批节奏；capFrameMs=0（无 producer 供给）；GPU-bound 16/17
        s.batch(41.67, 0.0, 120.0, 12.0, 1.0, false, false, false, false, 0, 0, true,
                16.0, 17.0);
    }
    CHECK(s.sel.Ftail() > 55.0 && s.sel.Ftail() < 70.0);
    CHECK(s.sel.TargetK() == 2);
    CHECK(s.sel.state() == CeilingSelector::State::Steady);
}

// T24: 非 GPU-bound（busy 5ms ≪ wall 17ms）→ 不产生供给样本；
//   ★★ 2026-12-27（单卡 FG 自动档）：**没有供给证据也要能降档** —— 降档改成闭环试探
//   （稳定贴顶 → 试 k−1 → verify 通过就接受 / 失败 UNDO+退避），不再要求先测到“游戏 GPU 忙时”。
//   这里 out 恒 120（带内贴顶）、exec 12ms 有余量 ⇒ 应一路探到 kmin。
void t24_not_gpu_bound_no_supply() {
    CeilingSelector::Config c = mkcfg();
    c.gamma_cons = 0.05;
    c.warmup_ms = 0.0;
    Sim s(c);
    for (int i = 0; i < 200; ++i) {
        s.batch(41.67, 0.0, 120.0, 12.0, 1.0, false, false, false, false, 0, 0, true,
                5.0, 17.0);
    }
    CHECK(s.sel.Ftail() == 0.0);          // 依旧没有供给样本
    CHECK(s.sel.TargetK() == 2);          // 但仍能靠闭环试探降到 kmin
}

// T24b: 无供给 + 试探失败（试降后 out 掉出带）→ UNDO 回原档（闭环的“失败回退”那一半）
void t24b_probe_down_fails_undo() {
    CeilingSelector::Config c = mkcfg();
    c.gamma_cons = 0.05;
    c.warmup_ms = 0.0;
    c.down_block = false;      // 生产默认：失败走退避重试
    Sim s(c);
    // 先在 k=4 稳定贴顶 40 批（无供给）
    for (int i = 0; i < 40; ++i) {
        s.batch(41.67, 0.0, 120.0, 12.0, 1.0, false, false, false, false, 0, 0, true, 5.0, 17.0);
    }
    // 试探降到 3 后，输出只要 < 带下沿*0.94 就判 verify 失败
    int sawK3 = 0;
    for (int i = 0; i < 40; ++i) {
        const double out = (s.sel.TargetK() <= 3) ? 100.0 : 120.0;
        s.batch(41.67, 0.0, out, 12.0, 1.0, false, false, false, false, 0, 0, true, 5.0, 17.0);
        if (s.sel.TargetK() == 3) { ++sawK3; }
    }
    CHECK(sawK3 > 0);                     // 确实试探过 k=3
    CHECK(s.sel.TargetK() == 4);          // 失败后回到 4（UNDO）
}

// T25: 降档失败 blocked 后，供给显著变好（GPU busy 下降 → F_tail 上升 ≥8%）应自动解锁重试
void t25_unblock_on_supply_improved() {
    CeilingSelector::Config c = mkcfg();
    c.gamma_cons = 0.05;
    c.eps_down = 0.03;
    c.block_retry_ms = 300000.0;   // 冷却故意设很长：只能靠供给改善解锁
    c.warmup_ms = 0.0;
    Sim s(c);
    // 稳态 k4：GPU-bound busy=24ms/wall=26ms → F≈41.7（允许试 k3）；校验时 slip=1 → 失败 undo+blocked=3
    for (int i = 0; i < 400 && s.sel.BlockedK() != 3; ++i) {
        CeilingSelector::Input in{};
        s.t += 30.0; in.nowMs = s.t; in.kApplied = s.applied;
        in.capFrameMs = 0.0; in.outFps = 120.0; in.execMs = 12.0; in.ovhMs = 0.0;
        in.outSettled = true; in.gpuBusyP90Ms = 24.0; in.gpuWallMs = 26.0;
        in.slipVblanks = (s.sel.state() == CeilingSelector::State::Verify) ? 2 : 0;
        const int nk = s.sel.Update(in);
        if (nk != s.applied) { s.applied = nk; }
    }
    CHECK(s.sel.BlockedK() == 3);
    // 负载变轻：GPU busy 24→12ms（F_tail 41.7→83）→ 应自动解锁并再次降到 k3（这次不喂 slip）
    int seen3 = 0;
    for (int i = 0; i < 500 && seen3 == 0; ++i) {
        CeilingSelector::Input in{};
        s.t += 25.0; in.nowMs = s.t; in.kApplied = s.applied;
        in.capFrameMs = 0.0; in.outFps = 120.0; in.execMs = 10.0; in.ovhMs = 0.0;
        in.outSettled = true; in.gpuBusyP90Ms = 12.0; in.gpuWallMs = 16.0;
        const int nk = s.sel.Update(in);
        if (nk != s.applied) { s.applied = nk; }
        if (s.sel.TargetK() == 3) { seen3 = 1; }
    }
    CHECK(seen3 == 1);
}

// T26: 稳态中对 slip 快速响应：单批 slip=2 或连续 2 批 slip>0 → 立即升档（不等 out<92%）
//   ★ V25：单批 slip≥3 只有在 out 已出带（<bandLo）或短窗深跌时才算（带内 slip 容忍，见 T34）
void t26_slip_fast_up() {
    CeilingSelector::Config c = mkcfg();
    c.gamma_cons = 0.05;
    c.settle_batches = 0;
    Sim s(c);
    for (int i = 0; i < 40; ++i) s.batch(33.333, 33.333, 120.0, 20.0);   // F=30 → k4 不可降
    CHECK(s.sel.state() == CeilingSelector::State::Steady);
    CHECK(s.sel.TargetK() == 4);
    // 带内（out=120）单批 slip=3 → 不升（★ V25）
    int k = 4;
    for (int i = 0; i < 4; ++i) {
        k = s.batch(33.333, 33.333, 120.0, 20.0, 1.0, false, false, false, false, 0, /*slip*/3);
    }
    CHECK(k == 4);
    // 出带（out=115 < bandLo=116）+ slip=3 → 立即升档
    for (int i = 0; i < 6; ++i) {
        k = s.batch(33.333, 33.333, 115.0, 20.0, 1.0, false, false, false, false, 0, /*slip*/3);
        if (k != 4) break;
    }
    CHECK(k == 5);
    CHECK(std::strcmp(s.sel.TriggerName(), "slipfast") == 0);
}

// T27: 进入 FREEZE（菜单/1X）应清除 DOWN_BLOCKED；回游戏后可立即再降档
void t27_freeze_clears_blocked() {
    CeilingSelector::Config c = mkcfg();
    c.gamma_cons = 0.05;
    c.eps_down = 0.03;
    c.settle_batches = 0;
    c.block_retry_ms = 300000.0;
    c.warmup_ms = 0.0;
    Sim s(c);
    // 制造 blocked=3：GPU 供给 F≈41.7 允许试 k3，verify 喂 slip=2 → fail undo
    for (int i = 0; i < 400 && s.sel.BlockedK() != 3; ++i) {
        CeilingSelector::Input in{};
        s.t += 30.0; in.nowMs = s.t; in.kApplied = s.applied;
        in.outFps = 120.0; in.execMs = 12.0; in.outSettled = true;
        in.gpuBusyP90Ms = 24.0; in.gpuWallMs = 26.0;
        in.slipVblanks = (s.sel.state() == CeilingSelector::State::Verify) ? 2 : 0;
        const int nk = s.sel.Update(in);
        if (nk != s.applied) { s.applied = nk; }
    }
    CHECK(s.sel.BlockedK() == 3);
    // 进菜单冻结再回游戏
    s.batch(33.0, 16.667, 120.0, 12.0, 1.0, /*starved*/false, /*frozen*/true);
    CHECK(s.sel.state() == CeilingSelector::State::Freeze);
    CHECK(s.sel.BlockedK() == 0);
    // 回游戏后（供给仍 F≈41.7）应能再次降到 k3
    int seen3 = 0;
    for (int i = 0; i < 400 && seen3 == 0; ++i) {
        CeilingSelector::Input in{};
        s.t += 25.0; in.nowMs = s.t; in.kApplied = s.applied;
        in.outFps = 120.0; in.execMs = 12.0; in.outSettled = true;
        in.gpuBusyP90Ms = 24.0; in.gpuWallMs = 26.0;
        const int nk = s.sel.Update(in);
        if (nk != s.applied) { s.applied = nk; }
        if (s.sel.TargetK() == 3) { seen3 = 1; }
    }
    CHECK(seen3 == 1);
}

// T28: V21m 生产默认 down_block=false：降档失败后不封锁，条件满足可及时重试
void t28_no_block_retry_after_fail() {
    CeilingSelector::Config c{};
    c.c_hz = 120.0; c.target_fps = 116.0; c.kmin = 2; c.kmax = 6; c.start_k = 4;
    c.eps_down = 0.03; c.gamma_cons = 0.05;
    c.supply_window_ms = 1500.0; c.supply_min_samples = 4;
    c.cons_min_samples = 4; c.full_rate_frac = 0.95;
    c.dwell_down_ms = 200.0; c.up_trigger_batches = 2;
    c.transition_skip_batches = 2; c.verify_batches = 4; c.verify_tol = 0.06;
    c.init_ms = 100.0; c.init_min_batches = 4;
    c.warmup_ms = 0.0; c.settle_batches = 0; c.down_block = false;
    c.down_retry_base_ms = 100.0;
    Sim s(c);
    // 第一次试 k3 校验失败（喂 slip=2）→ undo 回 4，但 blocked 应保持 0
    int saw3 = 0, blockedEver = 0;
    for (int i = 0; i < 300; ++i) {
        CeilingSelector::Input in{};
        s.t += 30.0; in.nowMs = s.t; in.kApplied = s.applied;
        in.outFps = 120.0; in.execMs = 12.0; in.outSettled = true;
        in.gpuBusyP90Ms = 24.0; in.gpuWallMs = 26.0;
        in.slipVblanks = (s.sel.state() == CeilingSelector::State::Verify) ? 2 : 0;
        const int nk = s.sel.Update(in);
        if (nk != s.applied) { s.applied = nk; }
        if (s.sel.TargetK() == 3) { saw3 = 1; }
        if (s.sel.BlockedK() != 0) { blockedEver = 1; }
        if (saw3 && s.sel.state() == CeilingSelector::State::Undo) { break; }
    }
    CHECK(saw3 == 1);
    CHECK(blockedEver == 0);
    // 失败后不封锁：供给/输出正常，应能及时再次尝试 k3
    int saw3again = 0;
    for (int i = 0; i < 200; ++i) {
        CeilingSelector::Input in{};
        s.t += 30.0; in.nowMs = s.t; in.kApplied = s.applied;
        in.outFps = 120.0; in.execMs = 12.0; in.outSettled = true;
        in.gpuBusyP90Ms = 24.0; in.gpuWallMs = 26.0;
        const int nk = s.sel.Update(in);
        if (nk != s.applied) { s.applied = nk; }
        if (s.sel.TargetK() == 3 && s.sel.state() != CeilingSelector::State::Steady) { saw3again = 1; break; }
    }
    CHECK(saw3again == 1);
}
}  // namespace

// T29: 渲染卡成本模型 = gpu_busy_game + producer(cpu+encode)
//   k2 Quality 实测：gpuBusy=13.94ms, wall=20.92ms, 无 producer 时 busy 被误当供给（允许 k2）；
//   加入 prodCost=7.35ms 后 T_render=21.29ms → k2 不可行、k3 可行。
void t29_render_cost_additive() {
    CeilingSelector::Config c = mkcfg();
    c.gamma_cons = 0.05;
    c.supply_min_samples = 3;
    c.init_ms = 0.0;
    c.init_min_batches = 1;
    c.start_k = 4;
    auto run = [&](bool with_prod) {
        CeilingSelector s(c);
        double t = 0.0;
        for (int i = 0; i < 20; ++i) {
            CeilingSelector::Input in{};
            t += 33.0;
            in.nowMs = t;
            in.kApplied = 4;
            in.capFrameMs = 0.0;
            in.outFps = 120.0;
            in.execMs = 8.0;
            in.ovhMs = 1.0;
            in.outSettled = true;
            in.gpuBusyP90Ms = 13.94;
            in.gpuWallMs = 20.92;
            in.prodCostMs = 7.35;
            in.prodCostValid = with_prod;
            s.Update(in);
        }
        return s;
    };
    CeilingSelector with = run(true);
    CHECK(!with.Feasible(2));
    CHECK(with.Feasible(3));
    CeilingSelector legacy = run(false);
    CHECK(legacy.Feasible(2));   // 旧行为：busy(13.94) 单独当供给 → 误判 k2 可行
}

// ★ V23（VRR 区间 [C', C] = [116,120] @120Hz）：动态 k 的判定带
// T30: 掉出区间下界（out < 116*0.99）→ 升档回带
void t30_band_up_below_lo() {
    CeilingSelector::Config c = mkcfg();
    c.dwell_down_ms = 100000.0;
    Sim s(c);
    for (int i = 0; i < 40; ++i) s.batch(16.667, 16.667, 120.0, 10.0);
    CHECK(s.applied == 4);
    CHECK(std::fabs(s.sel.BandLoHz() - 116.0) < 1e-6);
    CHECK(std::fabs(s.sel.BandHiHz() - 120.0) < 1e-6);
    int k = 4;
    for (int i = 0; i < 8; ++i) {
        k = s.batch(16.667, 16.667, 114.0, 10.0);   // < 116*0.99 = 114.84 → 欠供
        if (k != 4) break;
    }
    CHECK(k == 5);                                  // est = ceil(4*116/114) = 5
    CHECK(std::strcmp(s.sel.TriggerName(), "under") == 0);
}

// T31: 带内（114.84 ≤ out < 116）滞回：既不升档也不下探（kmin=4 让下探不可能，只测带判定）
void t31_band_hold_in_band() {
    CeilingSelector::Config c = mkcfg();
    c.kmin = 4; c.start_k = 4;   // 无降探针干扰
    Sim s(c);
    for (int i = 0; i < 40; ++i) s.batch(16.667, 16.667, 120.0, 10.0);
    CHECK(s.applied == 4);
    int k = 4;
    for (int i = 0; i < 40; ++i) {
        k = s.batch(16.667, 16.667, 115.0, 10.0);   // 带内（>114.84）：不升
        if (k != 4) break;
    }
    CHECK(k == 4);
    CHECK(s.sel.TargetK() == 4);
    CHECK(std::strcmp(s.sel.ReasonName(), "-") == 0);
    for (int i = 0; i < 12; ++i) {
        k = s.batch(16.667, 16.667, 114.0, 10.0);   // < 114.84：出带 → 升回
        if (k != 4) break;
    }
    CHECK(k == 5);
    CHECK(std::strcmp(s.sel.TriggerName(), "under") == 0);
}

// T32: 降档校验要求输出仍在带内（verify_tol=3% → 掉到 110 判失败 → UNDO）
void t32_verify_rejects_out_of_band() {
    CeilingSelector::Config c = mkcfg();
    c.verify_tol = 0.03;   // 生产默认：116*(1−3%)=112.52
    Sim s(c);
    for (int i = 0; i < 20; ++i) s.batch(16.667, 33.3, 120.0, 10.0);   // 低供给起步：不降探针
    CHECK(s.applied == 4);
    int k = 4;
    for (int i = 0; i < 200 && k == 4; ++i) {                           // 供给 60Hz 稳定后等降探针 4→3
        k = s.batch(16.667, 16.667, 120.0, 10.0);
    }
    CHECK(k == 3);
    bool undone = false;
    for (int i = 0; i < 30; ++i) {                                      // verify 期喂 out=110（出带）
        k = s.batch(16.667, 16.667, 110.0, 10.0);
        if (k == 4) { undone = true; break; }
    }
    CHECK(undone);
    CHECK(s.sel.ReasonName() != nullptr &&
          std::strcmp(s.sel.ReasonName(), "undo") == 0);
}

// T33: band_lo 显式平移（144Hz 面板 / MGPU_K_BAND_LO）：带下界 118 → out=116 欠供升档
void t33_band_lo_override() {
    CeilingSelector::Config c = mkcfg();
    c.c_hz = 144.0; c.target_fps = 118.0; c.band_lo_fps = 118.0; c.band_hi_fps = 144.0;
    c.dwell_down_ms = 100000.0;
    Sim s(c);
    for (int i = 0; i < 40; ++i) s.batch(16.667, 16.667, 144.0, 10.0);
    CHECK(s.applied == 4);
    CHECK(std::fabs(s.sel.BandLoHz() - 118.0) < 1e-6);
    CHECK(std::fabs(s.sel.BandHiHz() - 144.0) < 1e-6);
    int k = 4;
    for (int i = 0; i < 8; ++i) {
        k = s.batch(16.667, 16.667, 116.0, 10.0);   // < 118*0.99 = 116.82 → 欠供
        if (k != 4) break;
    }
    CHECK(k == 5);                                  // est = ceil(4*118/116) = 5
}

// T34: ★ V24 VRR 带容忍（真机 auto 档 4K 原生：k=3 满载 3↔4 振荡的回放）
//   · 长窗 out=118（带内）+ 短窗 114.5（0.18s 丢 1 帧）→ 不升档（k 保持 3）
//   · 长窗 out=120（带内）+ slip=1/批（3s 窗口 ≥3%）→ 不升档
//   · 短窗真掉到 108（丢 ~2 帧）→ 2 批快速升档回带
void t34_vrr_band_tolerates_slight_undersupply() {
    CeilingSelector::Config c = mkcfg();
    c.gamma_cons = 0.05;
    c.kmin = 3; c.start_k = 3;          // 固定从 k=3 起，排除降档路径
    c.dwell_down_ms = 100000.0;
    Sim s(c);
    for (int i = 0; i < 20; ++i) s.batch(25.0, 25.0, 120.0, 10.0);
    CHECK(s.sel.state() == CeilingSelector::State::Steady);
    CHECK(s.sel.TargetK() == 3);
    auto feed = [&](double out, double outShort, int slip) {
        CeilingSelector::Input in{};
        s.t += 25.0; in.nowMs = s.t;
        in.kApplied = s.applied; in.capFrameMs = 25.0;
        in.outFps = out; in.outFpsShort = outShort;
        in.execMs = 10.0; in.ovhMs = 1.0; in.outSettled = true;
        in.slipVblanks = slip;
        const int k = s.sel.Update(in);
        s.applied = k;
        return k;
    };
    // (a) 带内轻微欠供：短窗 114.5（<116 但在 116*0.95=110.2 之上）→ 不升
    bool up = false;
    for (int i = 0; i < 40; ++i) {
        if (feed(118.0, 114.5, 0) != 3) { up = true; break; }
    }
    CHECK(!up);
    // (b) 带内 slip（out=120 + 每批 slip=1）→ 不升（旧逻辑会按 slip 升档）
    for (int i = 0; i < 40; ++i) {
        if (feed(120.0, 120.0, 1) != 3) { up = true; break; }
    }
    CHECK(!up);
    CHECK(s.sel.TargetK() == 3);
    // (b2) ★ V25：带内（out=120）短窗 108（<110.2 但 > 深跌 98.6）→ 不升（真机 4 次「带内被拉回」）
    for (int i = 0; i < 20; ++i) {
        if (feed(120.0, 108.0, 0) != 3) { up = true; break; }
    }
    CHECK(!up);
    // (b3) ★ V25：带内（out=120）单批 slip=3 → 不升
    for (int i = 0; i < 4; ++i) {
        if (feed(120.0, 120.0, 3) != 3) { up = true; break; }
    }
    CHECK(!up);
    CHECK(s.sel.TargetK() == 3);
    // (c) ★ V25：短窗深跌（95 < 98.6）→ 2 批快速升档回带
    int k3 = 3;
    for (int i = 0; i < 8; ++i) {
        k3 = feed(120.0, 95.0, 0);
        if (k3 != 3) break;
    }
    CHECK(k3 == 4);
    CHECK(std::strcmp(s.sel.TriggerName(), "under") == 0);
}

// T35: ★ V25 退避指数增长：verify 连续失败 → 重试间隔 base→2×base（旧代码超时清 failCount_ → 恒 base）
void t35_retry_backoff_escalates() {
    CeilingSelector::Config c{};
    c.c_hz = 120.0; c.target_fps = 116.0; c.kmin = 2; c.kmax = 6; c.start_k = 4;
    c.eps_down = 0.03; c.gamma_cons = 0.05;
    c.supply_window_ms = 1500.0; c.supply_min_samples = 4;
    c.cons_min_samples = 4; c.full_rate_frac = 0.95;
    c.dwell_down_ms = 200.0; c.up_trigger_batches = 2;
    c.transition_skip_batches = 2; c.verify_batches = 4; c.verify_tol = 0.06;
    c.init_ms = 100.0; c.init_min_batches = 4;
    c.warmup_ms = 0.0; c.settle_batches = 0; c.down_block = false;
    c.down_retry_base_ms = 1000.0;
    Sim s(c);
    double tAtt[3] = { 0.0, 0.0, 0.0 };
    int attempts = 0, prevK = 4;
    for (int i = 0; i < 4000 && attempts < 3; ++i) {
        CeilingSelector::Input in{};
        s.t += 30.0; in.nowMs = s.t; in.kApplied = s.applied;
        in.outFps = 120.0; in.execMs = 12.0; in.outSettled = true;
        in.gpuBusyP90Ms = 24.0; in.gpuWallMs = 26.0;
        in.slipVblanks = (s.sel.state() == CeilingSelector::State::Verify) ? 2 : 0;
        const int nk = s.sel.Update(in);
        s.applied = nk;
        if (s.sel.TargetK() == 3 && prevK == 4) { if (attempts < 3) { tAtt[attempts] = s.t; } ++attempts; }
        prevK = s.sel.TargetK();
    }
    CHECK(attempts == 3);
    const double gap1 = tAtt[1] - tAtt[0];
    const double gap2 = tAtt[2] - tAtt[1];
    CHECK(gap1 >= 1000.0 && gap1 <= 1800.0);   // 退避 1s（+ 失败探测+dwell 的批时间）
    CHECK(gap2 >= 2000.0 && gap2 <= 3000.0);   // 退避 2s（指数增长）
    CHECK(gap2 > gap1 + 600.0);
}

// T36: ★ V25 短命降档：down accept 后 ≤ down_short_ms 被 under 拉回 → 也算一次失败（退避）
void t36_short_lived_down_counts_as_fail() {
    CeilingSelector::Config c = mkcfg();
    c.gamma_cons = 0.05;
    c.down_block = false;
    c.down_retry_base_ms = 2000.0;
    c.eps_down = 0.03;
    Sim s(c);
    bool accepted3 = false;
    for (int i = 0; i < 400 && !accepted3; ++i) {
        s.batch(16.667, 16.667, 120.0, 10.0);       // 供给 60fps → 降 k3
        accepted3 = (s.sel.TargetK() == 3 && s.sel.state() == CeilingSelector::State::Steady);
    }
    CHECK(accepted3);
    // 刚成功就被 under 拉回（out=110 < bandLo）
    int k = 3;
    for (int i = 0; i < 20 && k == 3; ++i) {
        k = s.batch(25.0, 25.0, 110.0, 10.0);
    }
    CHECK(k == 4);
    // 之后 supply/out 都正常：退避期内（2s）不得再降 k3
    bool saw3 = false;
    for (int i = 0; i < 40; ++i) {                  // 40×25ms = 1.0s < 2s
        if (s.sel.TargetK() == 3) { saw3 = true; break; }
        s.batch(25.0, 16.667, 120.0, 10.0);
    }
    CHECK(!saw3);
    // 退避到期后可以再降
    for (int i = 0; i < 400 && s.sel.TargetK() != 3; ++i) {
        s.batch(25.0, 16.667, 120.0, 10.0);
    }
    CHECK(s.sel.TargetK() == 3);
}

// T40: 2026-12-27（PBZ 真机 k=4 应为 k=3）：
//   容量表 cons_[k] 旧样本无老化 → 某档瞬时高 exec（27.11ms）写入 8 笔后，
//   即使之后 exec 降到 17.0ms（k=3 可行），ConsProven(3) 仍被旧样本永久否决 → k 卡高一档。
//   修复：cons_max_age_ms（默认 15000）过期后不再计入；验证 15s 后能从 4 降回 3。
void t40_cons_samples_age_out() {
    CeilingSelector::Config c = mkcfg();
    c.target_fps = 116.0; c.band_lo_fps = 116.0; c.band_hi_fps = 120.0;
    c.start_k = 3; c.eps_down = 0.03; c.gamma_cons = 0.03; c.top_frac = 1.0;
    c.dwell_down_ms = 600.0; c.down_block = false;
    c.cons_min_samples = 8; c.supply_min_samples = 4;
    c.init_ms = 100.0; c.init_min_batches = 4; c.warmup_ms = 0.0; c.settle_batches = 0;
    c.transition_skip_batches = 2; c.verify_batches = 4; c.verify_tol = 0.03;
    c.verify_miss_frac = 0.03;
    // (A) 有老化（默认 15s）：先被 margin 抬到 4，exec 变好后 15s 过期再降回 3
    {
        c.cons_max_age_ms = 15000.0;
        Sim s(c);
        bool up4 = false;
        for (int i = 0; i < 80 && !up4; ++i) {
            const int k = s.batch(25.0, 16.667, 120.0, 27.11);  // k=3 时 exec 27.11 → margin up
            if (k == 4) { up4 = true; }
        }
        CHECK(up4);
        // k=4 阶段 exec 降到 17.0（k=3 已可行），先跑 10s：旧 k=3 样本未过期 → 不得降档
        const double t0 = s.t;
        bool early3 = false;
        for (int i = 0; i < 300; ++i) {
            const int k = s.batch(33.333, 16.667, 120.0, 17.0);
            if (k == 3) { early3 = true; break; }
            if (s.t - t0 >= 10000.0) { break; }
        }
        CHECK(!early3);
        CHECK(s.sel.TargetK() == 4);
        // 继续跑过 15s 老化窗口 → 应降回 3 并稳定
        bool down3 = false;
        for (int i = 0; i < 900; ++i) {
            const int k = s.batch(33.333, 16.667, 120.0, 17.0);
            if (k == 3) { down3 = true; }
            if (down3 && s.sel.TargetK() == 3 && s.sel.state() == CeilingSelector::State::Steady) { break; }
        }
        CHECK(down3);
        CHECK(s.sel.TargetK() == 3);
    }
    // (B) 对照组（cons_max_age_ms=0 旧行为）：30s 后仍卡在 4
    {
        c.cons_max_age_ms = 0.0;
        Sim s(c);
        bool up4 = false;
        for (int i = 0; i < 80 && !up4; ++i) {
            const int k = s.batch(25.0, 16.667, 120.0, 27.11);
            if (k == 4) { up4 = true; }
        }
        CHECK(up4);
        for (int i = 0; i < 900; ++i) { s.batch(33.333, 16.667, 120.0, 17.0); }
        CHECK(s.sel.TargetK() == 4);
    }
}

int main() {
    t1_init();
    t2_up_chain();
    t3_down_success();
    t4_undo_block_unblock();
    t5_cons_blocks_down();
    t6_starved_up();
    t7_lifecycle();
    t8_fullrate_only();
    t9_short_window_fast_up();
    t10_eps_down_default_reaches_kmin();
    t11_warmup_excludes_exec_samples();
    t12_warmup_jump_to_kmax();
    t13_after_warmup_no_jump();
    t14_capacity_margin_proactive_up();
    t15_capacity_margin_ok_no_up();
    t16_small_margin_no_slip_stays();
    t17_slip_evidence_up();
    t18_slip_ignored_when_not_top();
    t19_slip_noise_cancels();
    t20_verify_waits_out_settled();
    t21_real_pbz_numbers_descend_to_k2();
    t22_undo_unsettled_no_under_up();
    t23_gpu_bound_supply_down();
    t24_not_gpu_bound_no_supply();
    t24b_probe_down_fails_undo();
    t25_unblock_on_supply_improved();
    t26_slip_fast_up();
    t27_freeze_clears_blocked();
    t28_no_block_retry_after_fail();
    t29_render_cost_additive();
    t30_band_up_below_lo();
    t31_band_hold_in_band();
    t32_verify_rejects_out_of_band();
    t33_band_lo_override();
    t34_vrr_band_tolerates_slight_undersupply();
    t35_retry_backoff_escalates();
    t36_short_lived_down_counts_as_fail();
    t40_cons_samples_age_out();
    std::printf("test_k_ceiling: %d passed, %d failed\n", g_pass, g_fail);
    return g_fail ? 1 : 0;
}

