// ============================================================================
//  mgpu_xessmfg / runtime / k_planner.h
//
//  **参数化的升 k 规划器**（33：避免 k×输入瞬时超 cap/面板）。纯核、可离线单测。
//
//  背景：output = k × 输入。把 k 从 k_cur 跳到 k_target 时，若输入还是自然率 Fin，
//  则 output 会短暂 = k_target×Fin，可能 > cap / > 面板上限 → 破 VRR。
//  解法：**先预限帧（把输入限到 cap/next_k），到位后再升 k**；且每跳保证预限时的
//  输出 (cap·k_cur/next_k) 不低于面板 VRR 下限 rmin（否则掉 floor 触发 LFC）。
//
//  全部参数化：Fin/k_cur/k_target/cap/rmin/rmax/容差 —— 面板不同、输入不同自动换路径，无硬编码。
// ============================================================================
#pragma once
#include <cmath>
#include <cstdint>

namespace mgpu::fg {

struct KStepIn {
    double   fin_hz   = 0.0;    // 生产端真实输入率（由 period_p50 反推；0=未知 → 当作很大需预限）
    uint32_t k_cur    = 1u;     // 当前已生效 FG 倍率
    uint32_t k_target = 1u;     // 最终目标倍率
    double   cap_hz   = 116.0;  // 输出上限 C（应 < rmax 留余量）
    double   rmin_hz  = 48.0;   // 面板 VRR 下限
    double   rmax_hz  = 120.0;  // 面板 VRR 上限（仅诊断用；cap 应已 ≤ rmax·margin）
    double   rate_tol = 0.05;   // "输入已到位"容差
};

struct KStepOut {
    uint32_t next_k          = 1u;    // 本步应用的 FG 倍率（降档=目标；升档=当前或一档）
    double   input_target_hz = 0.0;   // 建议让生产端把输入限到这么多（= cap/next_k）
    bool     apply_now       = false; // 可立即把 FG 切到 next_k（升/k 到位 或 降档）
    bool     done            = false; // 已到 k_target 且稳定
    bool     infeasible      = false; // 窄 VRR：升一档都会掉 rmin（被迫，边界）
};

inline KStepOut plan_k_step(const KStepIn& in) {
    KStepOut o;
    const uint32_t kt = (in.k_target < 1u) ? 1u : in.k_target;
    const uint32_t kc = (in.k_cur    < 1u) ? 1u : in.k_cur;

    // 降档或已达标：直接应用到 kt（降档 output 会降，永远安全）。
    if (kc >= kt) {
        o.next_k          = kt;
        o.input_target_hz = in.cap_hz / static_cast<double>(kt);
        o.apply_now       = true;
        o.done            = true;
        return o;
    }
    // 升档。
    const double fin = (in.fin_hz > 0.0) ? in.fin_hz : 1.0e9;   // 未知→当作很大(需要预限)

    // ① 直接用 kt 也不超 cap（自然输出已合适）→ 直接设，无瞬态。
    if (static_cast<double>(kt) * fin <= in.cap_hz) {
        o.next_k          = kt;
        o.input_target_hz = in.cap_hz / static_cast<double>(kt);
        o.apply_now       = true;
        o.done            = true;
        return o;
    }

    // ② 需要预限：单跳上限 k_cur·(cap/rmin)，保证预限时输出 cap·k_cur/next_k ≥ rmin。
    uint32_t hop = kt;
    if (in.rmin_hz > 1.0e-6 && in.cap_hz > 1.0e-6) {
        const double kmax = static_cast<double>(kc) * (in.cap_hz / in.rmin_hz);
        const uint32_t kf = static_cast<uint32_t>(kmax);   // floor
        if (kf < hop) { hop = kf; }
    }
    if (hop <= kc) { hop = kc + 1u; if (hop > kt) { hop = kt; } o.infeasible = true; }
    o.next_k          = hop;
    o.input_target_hz = in.cap_hz / static_cast<double>(hop);
    o.apply_now       = (fin <= o.input_target_hz * (1.0 + in.rate_tol));
    o.done            = (hop == kt) && o.apply_now;
    return o;
}

// ---------------------------------------------------------------- meter 网格目标率
// 帧级 meter 的 vblank 网格周期应跟**输出目标**走，而不是名义最大刷新。否则内容 116
// 会被按 120 网格铺成 120（启动十几秒才收敛的根，见 §5.1）。
// 输出目标率 = min(cap, k × 输入率)；输入率由生产端 period 反推（真实交付，非名义）。
// 返回 0 = 无效（调用方回退名义周期）。
inline double meter_out_hz(double cap_hz, double in_period_us, uint32_t k) {
    if (in_period_us <= 1.0 || k < 1u) { return 0.0; }
    double out = (1.0e6 / in_period_us) * static_cast<double>(k);
    if (cap_hz > 20.0 && out > cap_hz) { out = cap_hz; }   // 不超过 cap（多出的内容由网格丢弃）
    if (out < 20.0) { return 0.0; }
    return out;
}

// ---------------------------------------------------------------- meter 网格：真实批间隔直通
// §5.1（长跑）：帧级 flip metering 的本质 = 把**这一批的 k 帧**均匀摊在**这一批的真实时长**上。
//   → 网格周期应 = 真实批间隔 / k，而不是 1Hz 更新一次的 period_p50 中位（统计值）。
//   统计中位在**负载变化**时会滞后/偏快：内容掉到 33~37fps 时中位仍≈38.67，网格偏快 → 拍频
//   → 隔几帧漏一拍(≈2×vblank)+补帧(dup)的"稳态仍卡"。改用真实（短 EMA）批间隔即可消除拍频，
//   稳态下真实≈中位、平滑保留。
// in_period_us：真实批间隔（=相邻输入帧 frame_qpc 差分，µs）。返回每张输出帧的网格周期(ns)。
// 夹紧：≥ 1e9/cap（不比 c_max 更快，防超 120）；≤ 1e9/rmin（不低于 VRR 下限）。
// 无效输入（<=1 或 k<1）返回 fallback_ns（调用方回退）。
inline int64_t meter_period_ns_from_interval(double in_period_us, uint32_t k,
                                             double cap_hz, double rmin_hz,
                                             int64_t fallback_ns) {
    if (!(in_period_us > 1.0) || k < 1u) { return fallback_ns; }
    double ns = (in_period_us / static_cast<double>(k)) * 1000.0;   // 每张输出帧应占时长
    if (cap_hz > 20.0)  { const double mn = 1e9 / cap_hz;  if (ns < mn) { ns = mn; } }  // 不超 c_max
    if (rmin_hz > 20.0) { const double mx = 1e9 / rmin_hz; if (ns > mx) { ns = mx; } }  // 不低于 rmin
    if (ns < 1000.0) { ns = 1000.0; }   // 兜底下限 1ms（异常输入保护）
    return static_cast<int64_t>(std::llround(ns));
}

}  // namespace mgpu::fg
