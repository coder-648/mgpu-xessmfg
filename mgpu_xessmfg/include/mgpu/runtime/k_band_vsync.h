// ============================================================================
//  mgpu_xessmfg / runtime / k_band_vsync.h
//
//  **V2：非 VRR 的 k / 限帧环**（docs/rewrite/37 §3 V2、39 §2）。
//
//  纯核、无平台依赖（Linux 可单测）。判据只有一条：
//
//      k · in ∈ [lo·C, hi·C]        （默认 [0.92, 1.00] × 面板）
//
//  低于下沿 ⇒ 升 k（补足），高于上沿 ⇒ 降 k（防超供）；都不动就保持。
//  与 `k_gear_sw`（34）的区别：
//    · 没有"收获率下限 / 下探 / 退避 / FLOOR / LFC"这些 **VRR 概念**（37 §4 要删的）；
//    · 没有 T 自适应：**T 恒为 1/C**（H = C），换档只动 cap = C/k；
//    · 初值就是 `k = ceil(C/in)`（V1 的结论），不需要 COMMISSION 期。
//
//  ★ 为什么必须有滞回（Schmitt）：k 改变会让 k·in 跳 ±in ≈ ±25%，
//    没有滞回就会在边界上 k=3↔4 反复，每次换档都要重锚 presenter
//    （96e 真机：k=3 的 9 个窗口 p50 只有 105.7，4 个 <105 —— 就是这种抖动）。
//    这里的做法是**方向记忆**：
//      上次是 Up   ⇒ 想降档要把 ratio 顶到 `hi + hyst` 才算数；
//      上次是 Down ⇒ 想升档要把 ratio 压到 `lo - hyst` 才算数。
//
//  ★ 两条"不许动"的闸门：
//    · 温度门（`warm_outputs` / `warm_batches`）：刚起来的窗口样本不足，不换档；
//    · dwell（两次换档最小间隔）+ `windows`（同方向连续窗口数）。
// ============================================================================
#pragma once
#include <algorithm>
#include <cmath>
#include <cstdint>

namespace mgpu::runtime {

struct VsyncBandConfig {
    // ---- 设定点 ----
    double   c_hz      = 120.0;    // 面板刷新（v4：H = C，输出上限就是它）
    uint32_t k_min     = 2u;       // 库不允许 < 2
    uint32_t k_max     = 4u;       // 库容量（MGPU_MFG_INTERP=3 → 4）
    double   lo        = 0.92;     // k·in / C 下沿：低于它就升 k
    double   hi        = 1.00;     // 上沿：高于它就降 k（不允许超供）
    double   hyst      = 0.05;     // 方向记忆的滞回（5%）
    // ★ 降档死区（真机 2026-12-10）：当生产端被 credit/Present 回压钉在 cap=C/k 时，
    //   ratio = k*in/C 恒等于 1.000 —— 那是**目标态**，不是超供。没有这个死区，
    //   供给涨 0.1% 就会被判"高于 C"降档（k=4->3，输出 120->90），然后立刻又涨回来，
    //   实测 out_decl 每秒掉到 93.9、rpp p95 1.11。
    //   5%：一旦有 credit/Present 回压，**超供会自纠**（链满 -> Present 阻塞 -> in 自己降），
    //   所以 k 环不该去追这 2~4% 的测量抖动（实测 in 是 1 秒平均，天然在 30/31 之间量化）。
    //   只有持续 >5% 的超供（回压失效）才值得降档。
    double   down_margin = 0.05;
    // ★ 是否允许**主动下探**（k-1）。默认 **false**（2026-12-10 决定）：
    //   下探必须先"松开棘轮"（把 limiter 的 tick 从 C/k 放到 C/(k-1)），
    //   而这个动作本身就会在输出上引入一次抖动；而开环 limiter 又让 in 恒 ≡ C/k，
    //   所以闭环判据根本看不到超供 ⇒ 下探只能靠"主动试探"，代价大于收益。
    //   需要时由用户动作触发：在游戏里关/开一次 FG（1X -> FG 边沿）重新约束，
    //   或 MGPU_K_BAND_ALLOW_DOWN=1 显式打开。
    bool     allow_down  = false;
    // ---- 换档时序 ----
    uint32_t windows   = 3u;                        // 同方向连续窗口数
    int64_t  dwell_ns  = 2000000000LL;              // 两次换档最小间隔（2s）
    int64_t  window_ns = 100000000LL;               // 判定窗口（100ms；< 它不算新窗口）
    // ---- 温度门 ----
    uint64_t warm_outputs = 300ull;                 // 累计输出不足它 → 不换档
    uint32_t warm_batches = 10u;                    // 批样本不足它 → 不换档
};

class VsyncBand {
public:
    enum class Action : uint32_t { None = 0u, Start, Up, Down };
    enum class Why : uint32_t {
        Hold = 0u,     // 带内
        Warm = 1u,     // 温度门/无输入
        Saturated,     // 顶到 k_min / k_max
        Pending,       // 方向已定但窗口数/dwell 未到
    };

    struct Input {
        int64_t  now_ns  = 0;
        double   in_hz   = 0.0;    // 本窗输入中位率（0 = 无样本 ⇒ 不动）
        uint64_t outputs = 0ull;   // 呈现侧累计输出（温度门）
        uint32_t batches = 0u;     // cadence 到达样本数（温度门）
        bool     want_run = true;  // FSM==Run 且连接正常才算
    };

    struct Output {
        uint32_t k       = 2u;
        Action   action  = Action::None;
        Why      why     = Why::Warm;
        bool     reset   = false;  // true ⇒ 呈现侧必须重锚（换档/首次）
        bool     in_band = false;
        double   ratio   = 0.0;    // k·in / C
        double   in_hz   = 0.0;
        double   cap_hz  = 0.0;    // = C / k（生产者限帧目标）
        int64_t  period_ns = 0;    // = 1e9 / C（T 固定，不随 k 变）
        double   up_thr  = 0.0;    // 本窗实际使用的升/降判据（日志/调试）
        double   down_thr = 0.0;
    };

    void configure(const VsyncBandConfig& c) { cfg_ = c; reset(); }
    const VsyncBandConfig& config() const { return cfg_; }

    void reset() {
        k_ = clamp_k(cfg_.k_min);
        started_ = false;
        last_action_ = Action::None;
        last_change_ns_ = 0;
        changed_once_ = false;
        last_win_ns_ = 0;
        dir_ = 0;
        streak_ = 0u;
    }

    uint32_t k() const { return k_; }
    // 保留当前 k，只清掉判定窗口/滞回/退避（用于"1X->FG 边沿"重新约束，
    //   或 Umd 之外的外部事件要求"重新收敛"）。不复位 k。
    void reanchor() {
        last_action_ = Action::None;
        last_change_ns_ = 0;
        changed_once_ = false;
        last_win_ns_ = 0;
        dir_ = 0;
        streak_ = 0u;
    }
    double   cap_hz() const {
        const double c = (cfg_.c_hz > 1.0) ? cfg_.c_hz : 120.0;
        return c / static_cast<double>(k_);
    }
    int64_t  period_ns() const {
        const double c = (cfg_.c_hz > 1.0) ? cfg_.c_hz : 120.0;
        return static_cast<int64_t>(std::llround(1e9 / c));
    }
    Action   last_action() const { return last_action_; }
    bool     started() const { return started_; }

    // 一秒（或 100ms）一次。返回本窗的 k 与"是否换档"。
    Output step(const Input& in) {
        Output o;
        o.k = k_;
        o.period_ns = period_ns();
        o.in_hz = in.in_hz;

        // ---- 窗口节拍：太密的一律不算新窗口（host 可能 50ms 就来一次）----
        const bool new_window = (last_win_ns_ == 0) ||
                                (in.now_ns - last_win_ns_ >= cfg_.window_ns);
        if (new_window) { last_win_ns_ = in.now_ns; }

        // ---- 温度门 / 无输入 ----
        if (!in.want_run || in.in_hz <= 0.0 || in.outputs < cfg_.warm_outputs ||
            in.batches < cfg_.warm_batches) {
            o.why = Why::Warm;
            o.cap_hz = cap_hz();
            return o;
        }

        const double c = (cfg_.c_hz > 1.0) ? cfg_.c_hz : 120.0;

        // ---- 首次：k = ceil(C/in)（V1 的结论），不需要 COMMISSION 期 ----
        if (!started_) {
            const double need = c / in.in_hz;                     // 需要的 k（实数）
            const uint32_t k0 = clamp_k(static_cast<uint32_t>(std::ceil(need - 1e-9)));
            started_ = true;
            const bool moved = (k0 != k_);
            k_ = k0;
            last_action_ = Action::Start;
            last_change_ns_ = in.now_ns;
            changed_once_ = true;
            o.k = k_;
            o.action = Action::Start;
            o.reset = true;              // 首次一定重锚（无论 k 是否变）
            o.cap_hz = cap_hz();
            o.ratio = static_cast<double>(k_) * in.in_hz / c;
            o.in_band = in_band(o.ratio);
            (void)moved;
            return o;
        }

        const double ratio = static_cast<double>(k_) * in.in_hz / c;
        o.ratio = ratio;
        o.cap_hz = cap_hz();
        o.in_band = in_band(ratio);
        if (!new_window) {                      // 同一窗口内不判
            o.why = o.in_band ? Why::Hold : Why::Pending;
            return o;
        }

        // ---- 滞回：方向记忆（见文件头）----
        const double up_thr   = (last_action_ == Action::Down) ? (cfg_.lo - cfg_.hyst) : cfg_.lo;
        const double down_thr = (((last_action_ == Action::Up) ? (cfg_.hi + cfg_.hyst) : cfg_.hi)
                                 + cfg_.down_margin);
        o.up_thr = up_thr;
        o.down_thr = down_thr;

        int dir = 0;
        if (ratio < up_thr) { dir = +1; }
        else if (ratio > down_thr) { dir = -1; }
        if (dir == dir_) {
            if (streak_ < 1000000u) { ++streak_; }
        } else {
            dir_ = dir;
            streak_ = (dir == 0) ? 0u : 1u;
        }

        if (dir == 0) {
            o.why = Why::Hold;
            return o;
        }
        // ★ 下探被禁用时：把"想降"当成饱和处理（不动），只允许上探。
        if (dir < 0 && !cfg_.allow_down) {
            o.why = Why::Saturated;
            streak_ = 0u;
            return o;
        }
        // 夹紧：到顶/到底就不再算"方向"，避免 streak 积攒后突然动作
        if ((dir > 0 && k_ >= cfg_.k_max) || (dir < 0 && k_ <= cfg_.k_min)) {
            o.why = Why::Saturated;
            streak_ = 0u;
            return o;
        }
        // 窗口数 + dwell
        if (streak_ < cfg_.windows ||
            (changed_once_ && (in.now_ns - last_change_ns_) < cfg_.dwell_ns)) {
            o.why = Why::Pending;
            return o;
        }

        k_ = clamp_k((dir > 0) ? (k_ + 1u) : (k_ - 1u));
        last_action_ = (dir > 0) ? Action::Up : Action::Down;
        last_change_ns_ = in.now_ns;
        changed_once_ = true;
        streak_ = 0u;
        dir_ = 0;
        o.k = k_;
        o.action = last_action_;
        o.reset = true;
        o.cap_hz = cap_hz();
        o.ratio = static_cast<double>(k_) * in.in_hz / c;   // 换档后的新比值（日志用）
        o.in_band = in_band(o.ratio);
        return o;
    }

private:
    uint32_t clamp_k(uint32_t k) const {
        const uint32_t lo = std::max(1u, cfg_.k_min);
        const uint32_t hi = std::max(lo, cfg_.k_max);
        return std::min(hi, std::max(lo, k));
    }
    bool in_band(double ratio) const {
        return (ratio >= cfg_.lo) && (ratio <= cfg_.hi);
    }

    VsyncBandConfig cfg_{};
    uint32_t k_ = 2u;
    bool     started_ = false;
    Action   last_action_ = Action::None;
    int64_t  last_change_ns_ = 0;
    bool     changed_once_ = false;   // dwell 从"第一次真正换档"开始算（now=0 也要算数）
    int64_t  last_win_ns_ = 0;
    int      dir_ = 0;
    uint32_t streak_ = 0u;
};

}  // namespace mgpu::runtime
