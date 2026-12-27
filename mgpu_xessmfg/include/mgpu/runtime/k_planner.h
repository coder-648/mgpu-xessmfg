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
    // ★ 2026-12-13（弃用 VRR + 无限帧器）：true = 生产端不做全局限帧，
    //   此时 k 直接取"输出不超面板"的最大值（k ≤ floor(rmax/fin)），
    //   不再用 df_lim_k 预限帧（没有限帧器时那条路永远 apply_now=false ⇒ 卡在 k=2）。
    bool     no_limiter = false;
    // true = 自动档（棘轮）：以命中 cap_hz 为目标，同时调 k 与回压输入
    bool     auto_band  = false;
    // ★ 2026-12-15：auto_band 的**上限**（库容量，如 4）。0 ⇒ 回退 k_target。
    //   为什么不能拿 k_target 当上限：自动档调用方在 mk 未就绪（限帧器正常回压
    //   → k_from_measure 报 gated）时会回落到 FSM 的 co.k（例如 3）；若这里再用
    //   k_target(=3) 截断 ceil(C/fin)=4，就会把 k 从 4 掉到 3（2077 真机 4↔3 振荡）。
    uint32_t k_max      = 0u;
    // ★ 2026-12-16（稳定 120Hz 标准）：auto_band 选 k 前先扣渲染卡其它开销
    //   （overhead_ratio，默认 8%），并要求 k×eff 高出 cap 一个余量（need_margin，
    //   默认 5%）⇒ k = ceil(cap*(1+need_margin) / (fin*(1-overhead_ratio)))。
    //   例 c=120：fin=40→4、fin=45→4、fin=48→3。
    double   overhead_ratio = 0.08;
    double   need_margin    = 0.05;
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

    // ★★ 2026-12-13：**自动档的职责 = 命中屏幕上限 C**，同时调 k 与回压输入：
    //   可达输出 out(k) = min(k·fin, C)（限帧器把输入压到 C/k）。
    //   ⇒ 选**能命中 C 的最小 k**：k = ceil(C / fin)（clamp 到 1..k_target）。
    //   · fin=38.5, C=120 ⇒ k=4（4×38.5=154 ≥ 120，输入被压到 30 ⇒ 输出正好 120）
    //   · fin=40,   C=120 ⇒ k=3（3×40=120 正好，输入不被压）
    //   限帧器关（no_limiter）时无法下压输入 ⇒ 只能 floor(C/fin)，输出会略低于 C。
    const double rmax = (in.rmax_hz > 20.0) ? in.rmax_hz : in.cap_hz;
    if (in.auto_band && in.fin_hz > 0.0 && in.cap_hz > 20.0) {
        uint32_t kfit;
        if (in.no_limiter) {
            kfit = static_cast<uint32_t>(std::floor(rmax / in.fin_hz));   // 不能下压输入：只能取不超面板的最大值
        } else {
            // ★ 2026-12-16：不再用\"名义 ceil(C/fin)\"（40fps 会选 3，但边界无余量，
            //   场景稍波动输出就掉到 120 以下）。按稳定 120Hz 标准：扣开销 + 留余量。
            double eff = in.fin_hz * (1.0 - in.overhead_ratio);
            if (!(eff > 1e-6)) { eff = 1e-6; }
            kfit = static_cast<uint32_t>(std::ceil(
                (in.cap_hz * (1.0 + in.need_margin)) / eff));
        }
        if (kfit < 1u) { kfit = 1u; }
        const uint32_t kmax = (in.k_max >= 1u) ? in.k_max : kt;
        if (kfit > kmax) { kfit = kmax; }
        o.next_k          = kfit;
        o.input_target_hz = in.no_limiter ? 0.0 : (in.cap_hz / static_cast<double>(kfit));
        // 限帧器开着时输入会被主动下压 ⇒ 直接应用；关着时只能接受略低输出。
        o.apply_now       = true;
        o.done            = (kfit == kmax);
        return o;
    }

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
    if (static_cast<double>(kt) * fin <= rmax) {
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


// ---------------------------------------------------------------- auto k 换档稳定守卫
//   plan_k_step(auto_band) 本身是无状态的：kfit = ceil(cap/fin)，
//   输入率在阈值（cap/k）附近抖动时会每 50ms 来回切 k（真机启动阶段 3↔4↔3）。
//   这里只做两件事（纯核，可单测）：
//   1) **升降区间（迟滞）**：升档要求当前档明显供不满
//      (k_cur*fin < cap*(1-up_margin))；降档要求低一档自然输出明显超出
//      (k_cand*fin >= cap*(1+down_margin))；且每次只走一档。
//   2) **稳定度**：候选档连续 stable_ticks 次一致，且距上次换档
//      ≥ dwell_ms，才真正应用。
struct KSwitchConfig {
    // ★ 2026-12-16（用户口径：稳定 120Hz 输出观感最好；降 k 难、升 k 容易）：
    //   eff = fin × (1 - overhead_ratio)  —— 扣掉渲染卡其它操作开销（约 5–8%，默认取保守 8%）
    //   升 k（k→k+1，增加插帧）：当前档扣开销后已达不到"稳 120"的余量要求就升（容易）。
    //        k_cur×eff < cap×(1+up_margin)
    //   降 k（k→k-1，减少插帧）：低一档扣开销后还要明显高出 cap 才降（难），
    //        且需要更长的稳定窗口： (k-1)×eff ≥ cap×(1+up_margin+down_margin)
    double   overhead_ratio    = 0.08;  // 渲染卡其它操作开销
    double   up_margin         = 0.05;  // "能稳 120" 所需余量（升 k 门槛）
    double   down_margin       = 0.05;  // 降 k 额外迟滞（降 k 难）
    uint32_t stable_ticks      = 12u;    // 升档稳定窗（50ms/tick → 600ms；2026-12-21 8→12）
    uint32_t down_stable_ticks = 16u;    // 降档稳定窗（更保守：降 k 难）
    uint32_t dwell_ms          = 3000u;  // 两次换档最小间隔（2026-12-21 1500→3000，减少瞬态抖）
};

struct KSwitchResult {
    uint32_t k            = 1u;
    uint32_t pending      = 1u;
    uint32_t streak       = 0u;
    bool     changed      = false;
    bool     hyst_blocked = false;   // 候选被迟滞区间拒绝
    bool     dwell_blocked = false;  // 稳定但尚未过最小换档间隔
};

class KSwitchGuard {
public:
    explicit KSwitchGuard(KSwitchConfig cfg = KSwitchConfig{}) : cfg_(cfg) {}
    void configure(const KSwitchConfig& c) { cfg_ = c; }
    const KSwitchConfig& config() const { return cfg_; }

    void reset(uint32_t k_cur, int64_t now_ms) {
        k_ = (k_cur < 1u) ? 1u : k_cur;
        pending_ = k_;
        streak_ = 0u;
        last_change_ms_ = now_ms;
        init_ = true;
    }
    // 外部（MEASURE 落位 / 1X 进出 / 换档）同步当前档并重置稳定计数与 dwell。
    void note_external(uint32_t k_cur, int64_t now_ms) { reset(k_cur, now_ms); }

    uint32_t k() const { return k_; }

    KSwitchResult update(uint32_t k_cur, uint32_t k_plan, double fin_hz,
                         double cap_hz, uint32_t k_max, int64_t now_ms) {
        if (k_cur < 1u) { k_cur = 1u; }
        if (k_max < 1u) { k_max = k_cur; }
        if (k_cur > k_max) { k_cur = k_max; }
        if (k_plan < 1u) { k_plan = 1u; }
        if (k_plan > k_max) { k_plan = k_max; }

        if (!init_ || k_cur != k_) {
            reset(k_cur, now_ms);
        }
        KSwitchResult r;
        r.k = k_cur;

        uint32_t want = k_cur;
        const double eff = fin_hz * (1.0 - cfg_.overhead_ratio);
        if (k_plan > k_cur) {
            // 升 k（容易）：当前档扣开销后已达不到"稳 120"的要求 → 每次只升一档。
            const bool ok = (cap_hz > 20.0 && fin_hz > 0.0)
                ? (static_cast<double>(k_cur) * eff < cap_hz * (1.0 + cfg_.up_margin))
                : false;
            if (ok) {
                want = k_cur + 1u;
                if (want > k_plan) { want = k_plan; }
            } else {
                r.hyst_blocked = true;
            }
        } else if (k_plan < k_cur) {
            // 降 k（难）：低一档扣开销后还要明显高出 cap（+ 额外迟滞），每次只降一档。
            uint32_t cand = (k_cur > 1u) ? (k_cur - 1u) : 1u;
            if (cand < k_plan) { cand = k_plan; }
            const bool ok = (cap_hz > 20.0 && fin_hz > 0.0)
                ? (static_cast<double>(cand) * eff >=
                   cap_hz * (1.0 + cfg_.up_margin + cfg_.down_margin))
                : false;
            if (ok) {
                want = cand;
            } else {
                r.hyst_blocked = true;
            }
        }

        if (want == k_cur) {
            pending_ = k_cur;
            streak_ = 0u;
            r.pending = pending_; r.streak = streak_;
            return r;
        }

        if (want != pending_) {
            pending_ = want;
            streak_ = 0u;
        }
        if (streak_ < 1000000u) { ++streak_; }
        r.pending = pending_; r.streak = streak_;
        const uint32_t need_ticks = (want < k_cur) ? cfg_.down_stable_ticks
                                                   : cfg_.stable_ticks;
        if (streak_ < need_ticks) { return r; }
        if (cfg_.dwell_ms > 0u && last_change_ms_ > 0 &&
            now_ms - last_change_ms_ < static_cast<int64_t>(cfg_.dwell_ms)) {
            r.dwell_blocked = true;
            return r;
        }
        k_ = want;
        last_change_ms_ = now_ms;
        pending_ = k_;
        streak_ = 0u;
        r.k = k_;
        r.pending = pending_;
        r.streak = 0u;
        r.changed = (k_ != k_cur);
        return r;
    }

private:
    KSwitchConfig cfg_{};
    uint32_t k_ = 1u;
    uint32_t pending_ = 1u;
    uint32_t streak_ = 0u;
    int64_t  last_change_ms_ = 0;
    bool     init_ = false;
};

}  // namespace mgpu::fg
