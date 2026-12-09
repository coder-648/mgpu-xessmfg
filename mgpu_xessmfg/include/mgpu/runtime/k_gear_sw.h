// ============================================================================
//  mgpu_xessmfg / runtime / k_gear_sw.h
//
//  **FSR-lane 的倍率调节器**（纯核、无平台依赖、Linux 可单测）。
//  见 docs/rewrite/34_FSR_LANE_REGULATOR.md。
//
//  三条不变量（整个设计的根）：
//    I1  H 是**独立常数**（输出目标 Hz），绝不从输入/输出反推。
//    I2  cap = H/k 是唯一限帧器；T（呈现节拍）= 1/H 固定，**不经 mean 反馈**。
//    I3  k 是唯一移动量，只在窗口级变（换档 = 令 reset=true，呈现侧重锚）。
//
//  为什么 T 必须固定：`MGPU_CREDIT` 默认开 + 每输入帧一次 ack，会把
//    "我们的输出速率 ↔ 我们的循环速率 ↔ 游戏输入速率" 耦成闭环；
//    `T = mean/k` 在这个环里自引用 ⇒ 双稳态（40×3 与 30×3 都自洽、无回复力）。
//    把 T 钉成 1/H，环即断开：输入偶发下陷只表现为短暂欠供，不移动设定点。
//
//  状态机（COMMISSION → PINNED ⇄ FLOOR，PINNED 内做 PROBE_DOWN）：
//    COMMISSION  自由输入采满 commission_samples 个到达样本 → k0 = ceil(H/in0)
//    PINNED      T 固定 = 1/H；in ≥ cap·pin_enter 持续 pin_windows → 试 k−1
//    PROBE_DOWN  换档后 settle 期内不判；settle 后 judge_windows 窗判 pinned
//                  成功 → ACCEPT（留在 k−1）    失败 → REVERT + 指数退避
//    FLOOR       k==k_max 且持续欠供 ⇒ T 回落自适应（out = k·in），交给 VRR
//    COOLDOWN    回滚后的退避等待，到期回 PINNED
//
//  "上探能力" = **下探 k**（k−1 且 cap↑），而不是抬高 cap：
//    out = k·in 下抬高 cap 必然超供；成对动作保持 out ≡ H，成功路径完全不可见。
// ============================================================================
#ifndef MGPU_RUNTIME_K_GEAR_SW_H
#define MGPU_RUNTIME_K_GEAR_SW_H

#include <algorithm>
#include <cmath>
#include <cstdint>

namespace mgpu::runtime {

struct FsrGearConfig {
    // ---- 设定点 ----------------------------------------------------------
    double   hz              = 116.0;      // 输出**上限**（C·η）：cap = hz/k，T = 1/hz
    double   floor_hz        = 102.0;      // ★ 收获率下限（默认 0.85·C）：out = k·in ≥ 它即达标
                                           //   目标 = **优先低 k / 高原生帧**，输出够 85% 就行
    uint32_t k_min           = 2u;         // 库不允许 < 2
    uint32_t k_max           = 4u;         // 库容量（k = interp+1；MGPU_MFG_INTERP=3 → 4）
    // ---- pinned 判据（带滞回）--------------------------------------------
    double   pin_enter       = 0.98;       // in ≥ cap·它 → 视为 cap 在绑定
    double   pin_exit        = 0.95;       // in <  cap·它 → 视为欠供
    uint32_t pin_windows     = 3u;         // 连续窗口数（进入/退出同一门槛）
    // ---- 换档时序 --------------------------------------------------------
    int64_t  dwell_ns        = 5000000000LL;   // 两次换档最小间隔（5s）
    int64_t  settle_ns       = 1200000000LL;   // 下探后 settle（不判）
    int64_t  judge_timeout_ns= 600000000LL;    // settle 之后的判决上限
    uint32_t judge_windows   = 2u;         // 判决需要的连续窗口数
    uint32_t plateau_windows = 4u;         // ★ settle 期早退：连续 N 窗输入停滞(±2%)且不达标 → 提前回滚
    double   plateau_ratio   = 0.02;
    int64_t  backoff_unit_ns = 10000000000LL;  // 退避基数（10s）
    double   backoff_max     = 8.0;        // 退避倍数上限（10s×8 = 80s 内不给探）
    // ★ 2026-12-10 下探策略（docs/rewrite/35 §1.3）：
    //   D1 没有余量就下探 → 刚好压线也算成功（真机：k=3 需 38.7，场景峰值正好 38.7）
    //   D2 判决只要 200ms → 一次瞬时高峰就能骗过
    //   D4 退避是全局的 → 边界上 3↔4 反复
    double   probe_margin    = 1.06;       // 能力上界必须 ≥ need×它 才值得下探
    int64_t  accept_hold_ns  = 5000000000LL; // 接受前必须连续达标 5s（不再是 200ms）
    double   var_max         = 0.03;       // 输入相对抖动 (p90-p10)/median 上限
    double   bo_k_max        = 12.0;       // 逐档退避上限（10s×12 = 120s）
    int64_t  bo_k_base_ns    = 10000000000LL;
    // ---- FLOOR（地板）----------------------------------------------------
    double   floor_exit      = 0.97;       // out ≥ H·它 连续 floor_windows → 回 PINNED
    uint32_t floor_windows   = 3u;
    // ---- 温度门 ----------------------------------------------------------
    uint64_t warm_outputs    = 300ull;     // 累计输出不足它 → 不做换档决策
    uint32_t warm_batches    = 10u;        // cadence 样本不足它 → 不做换档决策
    // ---- COMMISSION ------------------------------------------------------
    uint32_t commission_samples = 10u;     // = FSR3 的 SimpleMovingAverage<10>
    // ---- 窗口节拍（host 可能 50ms 就来一次；< 它的一律不算新窗口）----------
    int64_t  window_ns       = 100000000LL; // 100ms
};

class FsrGear {
public:
    enum class Mode : uint32_t {
        Commission = 0,   // 自由输入采样本，定 k0
        Pinned     = 1,   // T 固定 1/H（目标态）
        ProbeDown  = 2,   // 正在下探 k−1（含 settle + 判决）
        Revert     = 3,   // 已回滚（本拍），下一拍进 Cooldown
        Cooldown   = 4,   // 退避等待
        Floor      = 5,   // 能力不足，T 自适应（out = k·in）
    };
    enum class Action : uint32_t {
        None = 0,
        StartRun,     // COMMISSION → PINNED，已定 k0（reset）
        ProbeDown,    // k−1，cap 上抬（reset）
        Accept,       // 下探成功，留在 k−1
        Revert,       // 下探失败，k 回滚（reset）
        UpShift,      // 欠供 → k+1，cap 下压（reset）
        EnterFloor,   // k==k_max 仍欠供 → T 自适应（reset）
        LeaveFloor,   // 能力恢复 → T 固定（reset）
    };

    struct Input {
        int64_t  now_ns  = 0;      // QPC ns（与 host 同一时基）
        double   in_hz   = 0.0;    // 本窗输入中位率（0 = 无样本）
        uint64_t outputs = 0ull;   // 呈现侧累计输出（温度门）
        uint32_t batches = 0u;     // cadence 到达样本数（温度门 / COMMISSION）
        double   in_var  = 0.0;    // 输入相对抖动 (p90-p10)/median（0 = 未知/样本不足）
        uint64_t slips   = 0ull;   // 累计"网格前移"次数（单调；本模块自己求差分）
        bool     want_run = true;  // FSM==Run 且连接正常
    };

    struct Output {
        Mode     mode      = Mode::Commission;
        Action   action    = Action::None;
        uint32_t k         = 2u;
        double   cap_hz    = 0.0;    // = H / k（日志/遥测；生产者由 k 自行算出）
        bool     reset     = false;  // true ⇒ 呈现侧重锚（cadence.Reset + anchor 清零）
        bool     fixed_t   = false;  // true ⇒ SetFixedInterval(1e9/H)；false ⇒ 自适应
        bool     pinned    = false;  // 本窗是否 pinned（日志/判据）
        bool     probe     = false;  // 是否处于下探（含 settle）
        uint32_t backoff_x = 1u;     // 当前退避倍数（日志）
    };

    explicit FsrGear(FsrGearConfig cfg = FsrGearConfig{}) : cfg_(Normalize(cfg)) {}

    void SetConfig(const FsrGearConfig& c) { cfg_ = Normalize(c); clamp_k(); }
    const FsrGearConfig& config() const { return cfg_; }

    // 回 COMMISSION（连接建立 / 尺寸变化 / 菜单返回 / 退避重置时调用）。
    void Reset() {
        mode_ = Mode::Commission;
        k_ = cfg_.k_max;
        pin_run_ = unpin_run_ = floor_run_ = judge_run_ = fail_run_ = 0u;
        probe_seen_ = false;
        probe_t0_ = 0;
        probe_last_in_ = 0.0;
        probe_stall_ = 0u;
        out_ok_ = false;
        last_change_ns_ = 0;
        last_step_ns_ = 0;
        next_probe_ns_ = 0;
        backoff_ = 1.0;
        pinned_now_ = false;
        in_free_hi_ = 0.0;
        ok_since_ns_ = 0;
        slips_seen_ = 0ull;
        for (uint32_t i = 0; i < 7u; ++i) { bo_k_[i] = 1.0; next_k_ns_[i] = 0; }
    }

    uint32_t k()          const { return k_; }
    Mode     mode()       const { return mode_; }
    double   cap_hz()     const { return cap(); }
    double   hz()         const { return cfg_.hz; }
    uint32_t k_min()      const { return cfg_.k_min; }
    uint32_t k_max()      const { return cfg_.k_max; }
    bool     in_probe()   const { return mode_ == Mode::ProbeDown; }
    uint32_t backoff_x()  const { return static_cast<uint32_t>(backoff_ + 0.5); }

    // k0 = ceil(floor_hz / in0)，夹到 [k_min, k_max]：**能满足收获率下限的最小 k**
    //      （k 越小 → 原生帧越多、插值伪影越少、GPU 越省）。
    // in0 无效 → k_max（保守：地板最大）。
    uint32_t K0From(double in_hz) const {
        if (!(in_hz > 0.0)) { return cfg_.k_max; }
        double kd = std::ceil(cfg_.floor_hz / in_hz - 1e-9);
        if (!(kd > 0.0)) { return cfg_.k_max; }
        if (kd < double(cfg_.k_min)) { kd = double(cfg_.k_min); }
        if (kd > double(cfg_.k_max)) { kd = double(cfg_.k_max); }
        return static_cast<uint32_t>(kd + 0.5);
    }

    // 收获率：out / (面板上限)。宿主用它打日志（≥floor_hz/hz 即达标）。
    double HarvestRatio(double in_hz, uint32_t k) const {
        if (!(cfg_.hz > 0.0)) { return 0.0; }
        return (in_hz * double(k)) / cfg_.hz;
    }

    Output Step(const Input& in);

private:
    static FsrGearConfig Normalize(FsrGearConfig c) {
        if (!(c.hz > 1.0)) { c.hz = 116.0; }
        if (!(c.floor_hz > 1.0)) { c.floor_hz = c.hz * 0.85; }   // 默认 85% 收获率
        if (c.floor_hz > c.hz) { c.floor_hz = c.hz; }
        if (c.k_min < 1u) { c.k_min = 1u; }
        if (c.k_max < c.k_min) { c.k_max = c.k_min; }
        if (c.pin_windows < 1u) { c.pin_windows = 1u; }
        if (c.judge_windows < 1u) { c.judge_windows = 1u; }
        if (c.plateau_windows < 1u) { c.plateau_windows = 1u; }
        if (!(c.plateau_ratio > 0.0) || c.plateau_ratio > 0.5) { c.plateau_ratio = 0.02; }
        if (c.floor_windows < 1u) { c.floor_windows = 1u; }
        if (c.backoff_unit_ns < 1000000LL) { c.backoff_unit_ns = 1000000LL; }
        if (c.backoff_max < 1.0) { c.backoff_max = 1.0; }
        if (!(c.probe_margin >= 1.0) || c.probe_margin > 2.0) { c.probe_margin = 1.06; }
        if (c.accept_hold_ns < 0) { c.accept_hold_ns = 0; }
        if (c.var_max < 0.0 || c.var_max > 0.5) { c.var_max = 0.03; }
        if (c.bo_k_max < 1.0) { c.bo_k_max = 12.0; }
        if (c.bo_k_base_ns < 1000000LL) { c.bo_k_base_ns = 10000000000LL; }
        if (c.settle_ns < 0) { c.settle_ns = 0; }
        if (c.dwell_ns < 0) { c.dwell_ns = 0; }
        if (c.window_ns < 1000000LL) { c.window_ns = 1000000LL; }
        return c;
    }

    void clamp_k() {
        if (k_ < cfg_.k_min) { k_ = cfg_.k_min; }
        if (k_ > cfg_.k_max) { k_ = cfg_.k_max; }
    }

    double cap() const {
        const uint32_t k = (k_ < 1u) ? 1u : k_;
        return cfg_.hz / double(k);
    }

    // T 源：Pinned/Probe/Cooldown/Revert **一律固定 = 1/hz**；只有 COMMISSION（自由）
    //   与 FLOOR（能力不足、k 已到顶）才用自适应 mean/k。
    //   ★ 2026-12-10：不要按 out 每窗翻转 —— 真机实测那样会让 T 在 8.19~10.09ms 漂，
    //     本身就是拍频源。选定点 A（floor=100）后 out ≡ hz，固定 T 才是自洽的。
    bool fixed_t_for_mode() const {
        return !(mode_ == Mode::Commission || mode_ == Mode::Floor);
    }

    void RevertNow(int64_t now_ns);
    void AcceptNow(int64_t now_ns);
    void Fill(Output* o) const;

    FsrGearConfig cfg_{};
    Mode     mode_    = Mode::Commission;
    uint32_t k_       = 2u;
    // 窗口计数
    uint32_t pin_run_ = 0u, unpin_run_ = 0u, floor_run_ = 0u;
    uint32_t judge_run_ = 0u, fail_run_ = 0u;
    // 探针
    int64_t  probe_t0_ = 0;
    bool     probe_seen_ = false;
    double   probe_last_in_ = 0.0;
    uint32_t probe_stall_ = 0u;
    // ★ 下探策略状态（docs/rewrite/35 §1.3）
    double   in_free_hi_ = 0.0;    // 未绑定 cap 时观察到的"自由率"上界（慢衰减）
    int64_t  ok_since_ns_ = 0;     // 连续达标的起点（接受需要 accept_hold_ns）
    uint64_t slips_seen_ = 0ull;   // 上一窗的累计 slips（求差分）
    double   bo_k_[7] {};          // 逐档退避倍数
    int64_t  next_k_ns_[7] {};     // 逐档"最早可再下探"时刻
    bool     pinned_now_ = false;
    bool     out_ok_ = false;      // out ≥ 0.98·hz ⇒ 可以把 T 钉死（否则跟随供给）
    // 时序
    int64_t  last_change_ns_ = 0;
    int64_t  last_step_ns_   = 0;
    int64_t  next_probe_ns_  = 0;
    double   backoff_ = 1.0;
};

// ---------------------------------------------------------------------------
//  Step：每 ~100ms 一次。返回"本拍要执行的动作"（宿主据此改 k / 重锚 / 切 T 模式）。
// ---------------------------------------------------------------------------
inline FsrGear::Output FsrGear::Step(const Input& in) {
    Output out;
    out.k = k_;
    out.mode = mode_;
    out.fixed_t = fixed_t_for_mode();
    out.backoff_x = backoff_x();

    if (!in.want_run) {
        // 菜单 / 断连 / 1X：回 COMMISSION（下次回来重新定 k0），不驱动 T。
        if (mode_ != Mode::Commission) { Reset(); }
        out.mode = mode_;
        out.k = k_;
        out.cap_hz = cap();
        out.fixed_t = false;
        out.pinned = false;
        return out;
    }

    // ---- 窗口节拍：不足一个窗口的重复调用不算新窗口（host 会 50ms 来一次）----
    if (last_step_ns_ != 0 && in.now_ns - last_step_ns_ < cfg_.window_ns) {
        out.cap_hz = cap();
        out.pinned = pinned_now_;
        out.probe = (mode_ == Mode::ProbeDown);
        return out;
    }
    last_step_ns_ = in.now_ns;

    // ---- COMMISSION：只等样本，不做任何动作 -------------------------------
    if (mode_ == Mode::Commission) {
        const bool ready = (in.batches >= cfg_.commission_samples) && (in.in_hz > 0.0);
        if (!ready) {
            out.cap_hz = cap();
            out.fixed_t = false;
            return out;
        }
        k_ = K0From(in.in_hz);
        mode_ = Mode::Pinned;
        pin_run_ = unpin_run_ = floor_run_ = 0u;
        out_ok_ = (in.in_hz > 0.0) && (double(k_) * in.in_hz >= cfg_.hz * 0.98);
        last_change_ns_ = in.now_ns;
        next_probe_ns_ = in.now_ns + cfg_.dwell_ns;
        out.action = Action::StartRun;
        out.reset = true;
        Fill(&out);
        return out;
    }

    // ★ 收获率目标：out = k·in ≥ floor_hz 就算达标（不再要求 in 顶满 cap）。
    //   这样"输入抖在 cap 下方"不会误触发升 k —— 只有 out 掉出 85% 才升。
    //   pin_now  = 达标（ok）；unpin_now = 掉出下限（带 2% 迟滞）。
    const double out_now = in.in_hz * double(k_);
    const bool pin_now   = (in.in_hz > 0.0) && (out_now >= cfg_.floor_hz);
    const bool unpin_now = (in.in_hz > 0.0) && (out_now <  cfg_.floor_hz * cfg_.pin_exit);
    pinned_now_ = pin_now;
    // T 是否可以钉死：只有输出真的贴在 hz 上（否则网格会快于供给 → 空槽 → 闪烁）
    out_ok_ = (in.in_hz > 0.0) && (out_now >= cfg_.hz * 0.98);
    // ★ 自由率上界：只在**没被 cap 绑定**的窗口采样（那时看到的才是场景真实能力）；
    //   cap 绑定期间 in 恒等于 cap，无法证明"还有余量"。慢衰减 0.995/窗。
    if (in.in_hz > 0.0 && !pin_now) {
        in_free_hi_ = (in_free_hi_ <= 0.0) ? in.in_hz
                                           : std::max(in.in_hz, in_free_hi_ * 0.995);
    } else if (in_free_hi_ > 0.0) {
        in_free_hi_ *= 0.995;
    }
    const uint64_t slip_now = in.slips;
    const uint64_t slip_delta = (slip_now >= slips_seen_) ? (slip_now - slips_seen_) : 0ull;
    slips_seen_ = slip_now;

    // ---- 温度门：样本/输出不足 → 保持现状，不动作 -------------------------
    const bool warm = (in.outputs >= cfg_.warm_outputs) && (in.batches >= cfg_.warm_batches);

    switch (mode_) {
        case Mode::Pinned: {
            if (!warm) { break; }
            if (unpin_now) {
                if (++unpin_run_ >= cfg_.pin_windows) {
                    unpin_run_ = 0u; pin_run_ = 0u;
                    if (k_ < cfg_.k_max) {                     // 欠供 → 升 k（cap 下压）
                        ++k_; clamp_k();
                        last_change_ns_ = in.now_ns;
                        // ★ 欠供回补 = "低档没扛住" ⇒ 与探针失败同样计入退避，
                        //   否则会在能力边界上 k 3↔4 来回打（真机 buf12 已复现）。
                        next_probe_ns_ = in.now_ns + static_cast<int64_t>(
                            double(cfg_.backoff_unit_ns) * backoff_);
                        backoff_ = std::min(backoff_ * 2.0, cfg_.backoff_max);
                        out.action = Action::UpShift;
                        out.reset = true;
                    } else {                                   // k 到顶仍欠供 → 地板
                        mode_ = Mode::Floor;
                        floor_run_ = 0u;
                        out.action = Action::EnterFloor;
                        out.reset = true;
                    }
                }
                break;
            }
            unpin_run_ = 0u;
            if (!pin_now) { pin_run_ = 0u; break; }
            if (++pin_run_ < cfg_.pin_windows) { break; }
            pin_run_ = 0u;
            // 有余量：dwell / 退避都满足才试 k−1
            const bool dwell_ok = (last_change_ns_ == 0) ||
                                  (in.now_ns - last_change_ns_ >= cfg_.dwell_ns);
            if (!dwell_ok || in.now_ns < next_probe_ns_) { break; }
            if (k_ <= cfg_.k_min) { break; }                   // 已到最小档
            // ★ 新下探策略（docs/rewrite/35 §1.3）：不是"当下达标就降"，而是
            //   ① 有余量（自由率上界 ≥ need×probe_margin；未知时放行）
            //   ② 输入稳定（(p90-p10)/median < var_max） ③ 近期无网格前移 ④ 该档退避已过期
            {
                const double need = cfg_.floor_hz / double(k_ - 1u);
                const bool margin_ok = (in_free_hi_ <= 0.0) ||
                                       (in_free_hi_ >= need * cfg_.probe_margin);
                const bool stable    = (in.in_var <= 0.0) || (in.in_var < cfg_.var_max);
                const bool quiet     = (slip_delta == 0ull);
                const uint32_t kb    = (k_ < 7u) ? k_ : 6u;
                const bool k_bo_ok   = (in.now_ns >= next_k_ns_[kb]);
                if (!margin_ok || !stable || !quiet || !k_bo_ok) { break; }
            }
            --k_; clamp_k();
            mode_ = Mode::ProbeDown;
            probe_t0_ = in.now_ns;
            probe_seen_ = false;   // 只有"新 cap 下"的 pinned 才算数（旧 cap 的 pin 不算）
            probe_last_in_ = 0.0;
            probe_stall_ = 0u;
            ok_since_ns_ = 0;
            judge_run_ = 0u; fail_run_ = 0u;
            last_change_ns_ = in.now_ns;
            out.action = Action::ProbeDown;
            out.reset = true;
            break;
        }

        case Mode::ProbeDown: {
            if (pin_now) { probe_seen_ = true; }
            const int64_t el = in.now_ns - probe_t0_;
            // ★ settle 期早退：输入已经明显停滞（±2% 连续 plateau_windows 窗）且仍不达标
            //   ⇒ 再等也不会达标，省掉剩余 settle（无望探针从 ~1.5s 降到 ~0.4s）。
            if (!pin_now) {
                const double prev = probe_last_in_;
                if (prev > 0.0 && std::fabs(in.in_hz - prev) <= prev * cfg_.plateau_ratio) {
                    if (++probe_stall_ >= cfg_.plateau_windows) {
                        probe_last_in_ = in.in_hz;
                        RevertNow(in.now_ns);
                        out.action = Action::Revert;
                        out.reset = true;
                        break;
                    }
                } else {
                    probe_stall_ = 0u;
                }
            } else {
                probe_stall_ = 0u;
            }
            probe_last_in_ = in.in_hz;
            if (el < cfg_.settle_ns) { break; }                // settle：不判（关键）
            if (!probe_seen_ && !pin_now) {                    // 输入始终没上来
                RevertNow(in.now_ns);
                out.action = Action::Revert;
                out.reset = true;
                break;
            }
            if (pin_now) {
                fail_run_ = 0u;
                if (ok_since_ns_ == 0) { ok_since_ns_ = in.now_ns; }
                // ★ 接受门槛：连续达标 accept_hold_ns(5s) 且期间**没有**网格前移。
                //   旧的 200ms 判决会被一次瞬时高峰骗过（真机：k=3 被接受后 1s 就掉到 86）。
                if (++judge_run_ >= cfg_.judge_windows &&
                    (in.now_ns - ok_since_ns_ >= cfg_.accept_hold_ns) &&
                    slip_delta == 0ull) {
                    AcceptNow(in.now_ns);
                    out.action = Action::Accept;
                    out.reset = false;
                }
            } else {
                judge_run_ = 0u;
                ok_since_ns_ = 0;
                if (++fail_run_ >= cfg_.judge_windows ||
                    el > cfg_.settle_ns + cfg_.judge_timeout_ns) {
                    RevertNow(in.now_ns);
                    out.action = Action::Revert;
                    out.reset = true;
                }
            }
            break;
        }

        case Mode::Revert:                                     // 上一拍已回滚 → 进退避
            mode_ = Mode::Cooldown;
            break;

        case Mode::Cooldown:
            if (in.now_ns >= next_probe_ns_) { mode_ = Mode::Pinned; }
            // ★ 退避只限制"下探"，**不限制欠供回补**：掉出收获率下限必须先救回来，
            //   否则探针失败后会在低 k 上一直停在 76~87%（真机 run4 已复现）。
            if (unpin_now && k_ < cfg_.k_max) {
                if (++unpin_run_ >= cfg_.pin_windows) {
                    unpin_run_ = 0u;
                    ++k_; clamp_k();
                    last_change_ns_ = in.now_ns;
                    next_probe_ns_ = in.now_ns + static_cast<int64_t>(
                        double(cfg_.backoff_unit_ns) * backoff_);
                    backoff_ = std::min(backoff_ * 2.0, cfg_.backoff_max);
                    out.action = Action::UpShift;
                    out.reset = true;
                }
            } else {
                unpin_run_ = 0u;
            }
            break;

        case Mode::Floor: {
            if (pin_now) {
                if (++floor_run_ >= cfg_.floor_windows) {
                    mode_ = Mode::Pinned;
                    floor_run_ = 0u;
                    pin_run_ = unpin_run_ = 0u;
                    last_change_ns_ = in.now_ns;
                    next_probe_ns_ = in.now_ns + cfg_.dwell_ns;
                    out.action = Action::LeaveFloor;
                    out.reset = true;
                }
            } else {
                floor_run_ = 0u;
            }
            // 地板里若仍有升档空间（H 变更等），同样允许升 k
            if (unpin_now && k_ < cfg_.k_max) {
                if (++unpin_run_ >= cfg_.pin_windows) {
                    unpin_run_ = 0u;
                    ++k_; clamp_k();
                    last_change_ns_ = in.now_ns;
                    out.action = Action::UpShift;
                    out.reset = true;
                }
            } else {
                unpin_run_ = 0u;
            }
            break;
        }

        default:
            break;
    }

    Fill(&out);
    return out;
}

inline void FsrGear::RevertNow(int64_t now_ns) {
    const uint32_t tried = (k_ >= 1u) ? k_ : 1u;   // 被否掉的档
    ++k_; clamp_k();                       // 回到下探前的档
    mode_ = Mode::Revert;
    judge_run_ = fail_run_ = 0u;
    probe_seen_ = false;
    ok_since_ns_ = 0;
    last_change_ns_ = now_ns;
    next_probe_ns_ = now_ns + static_cast<int64_t>(double(cfg_.backoff_unit_ns) * backoff_);
    backoff_ = std::min(backoff_ * 2.0, cfg_.backoff_max);
    // ★ 逐档退避：这个档位失败后单独拉长它的重试间隔（其它档不受影响）
    const uint32_t idx = (tried < 7u) ? tried : 6u;
    next_k_ns_[idx] = now_ns + static_cast<int64_t>(double(cfg_.bo_k_base_ns) * bo_k_[idx]);
    bo_k_[idx] = std::min(bo_k_[idx] * 2.0, cfg_.bo_k_max);
}

inline void FsrGear::AcceptNow(int64_t now_ns) {
    {   // 该档被证明可用 ⇒ 清它的逐档退避
        const uint32_t idx = (k_ < 7u) ? k_ : 6u;
        bo_k_[idx] = 1.0; next_k_ns_[idx] = 0;
    }
    ok_since_ns_ = 0;
    mode_ = Mode::Pinned;
    judge_run_ = fail_run_ = 0u;
    probe_seen_ = false;
    last_change_ns_ = now_ns;
    next_probe_ns_ = now_ns + cfg_.dwell_ns;
    backoff_ = 1.0;                        // 成功 ⇒ 退避复位
}

inline void FsrGear::Fill(Output* o) const {
    o->mode      = mode_;
    o->k         = k_;
    o->cap_hz    = cap();
    o->fixed_t   = fixed_t_for_mode();
    o->pinned    = pinned_now_;
    o->probe     = (mode_ == Mode::ProbeDown);
    o->backoff_x = static_cast<uint32_t>(backoff_ + 0.5);
}

}  // namespace mgpu::runtime

#endif  // MGPU_RUNTIME_K_GEAR_SW_H
