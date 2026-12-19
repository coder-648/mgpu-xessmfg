// ============================================================================
//  mgpu_xessmfg / runtime / k_capacity.h
//
//  **能力上限估计器（稳态可用）**：回答"渲染卡到底能供多少帧"。
//
//  问题（2026-12-13）：限帧器把输入钉到 C/k 之后，planner 读到的 fin 是**我们自己
//  的天花板**（ratio ≡ 1.0）：
//    · 无法知道渲染卡的真实上限（"最大输出帧"是黑盒）；
//    · 降 k 在闭环里没有触发源 —— k=4/in=30 与 k=3/in=38.5 的 k·in/C 都落在
//      [0.92, 1.00] 带内（双吸引子），谁先到就停在谁那里。
//
//  解法：生产者发布的三元组本身**对节流免疫**（见 work_sampler.h / mgpu_shared.h）：
//      begin --work--> endw --wait(我们插的闸门)--> present
//      outside = period - work - wait
//  所以"把我们的闸门拿掉，输入会是多少"是可以算的：
//      nat_hi = 1e6 / work_p50            帧外时间可压缩 ⇒ 乐观上界（服务率）
//      nat_lo = 1e6 / (period - wait)     帧外时间不可压缩 ⇒ 保守值（= work + outside）
//  两者都不含 wait ⇒ 与限帧器无关，稳态下依然可测。
//
//  判据只认 nat，不认 fin：
//      k_need_max = ceil(C / nat_lo)   ← 保守：要命中 C 至少需要这么大
//      k_need_min = ceil(C / nat_hi)   ← 乐观：即使帧外时间消失也需要这么大
//      能降  ⇔ k-1 >= k_need_max       （少一档也够 C ⇒ 降了不亏）
//      该升  ⇔ k   <  k_need_min       （即使乐观也不够 ⇒ 不升填不满）
//      都不满足 ⇒ 保持（迟滞区间天然存在，不抖）
//
//  渲染卡最大输出帧（可直接上报/打日志）：
//      out_max = min(C, k_max · nat_lo)
//      out_max < band_lo · C  ⇒ Infeasible（面板填不满，这是能力边界，不是策略）
//
//  纯核、无平台依赖、Linux 可单测（tests/test_k_capacity.cpp）。
// ============================================================================
#pragma once
#include <cmath>
#include <cstdint>

namespace mgpu::fg {

// ---------------------------------------------------------------- 输入/输出
// 生产者每秒发布的一组（全部对节流免疫：work/wait 是分离的两个时间戳）。
struct KCapSample {
    double   work_p50_us   = 0.0;   // 每帧纯渲染工作中位（不含我们的等待）
    double   work_p95_us   = 0.0;   // 峰值工作（余量判据/日志）
    double   wait_p50_us   = 0.0;   // 我们加的等待中位
    double   period_p50_us = 0.0;   // 交付间隔中位
    uint32_t samples       = 0u;    // 本窗样本数
};

struct KCapEstimate {
    bool     valid      = false;
    double   nat_lo_hz  = 0.0;   // 保守输入率 = 1e6/(period-wait)
    double   nat_hi_hz  = 0.0;   // 乐观输入率 = 1e6/work_p50
    double   svc_hz     = 0.0;   // 峰值服务率 = 1e6/work_p95
    double   out_max_hz = 0.0;   // min(C, k_max·nat_lo)：渲染卡最大输出帧
    uint32_t k_need_max = 0u;    // ceil(C/nat_lo) → 保守需求（clamp 到 [k_min,k_max]）
    uint32_t k_need_min = 0u;    // ceil(C/nat_hi) → 乐观需求
};

namespace detail {
inline uint32_t clamp_k_cap(uint32_t k, uint32_t lo, uint32_t hi) {
    if (lo < 1u) { lo = 1u; }
    if (hi < lo) { hi = lo; }
    return (k < lo) ? lo : ((k > hi) ? hi : k);
}
inline uint32_t ceil_div_hz(double c_hz, double hz) {
    if (!(hz > 0.0)) { return 64u; }
    const double n = std::ceil(c_hz / hz - 1e-9);
    if (!(n > 0.0)) { return 1u; }
    if (n > 64.0) { return 64u; }          // 防溢出（>64 倍率没有物理意义）
    return static_cast<uint32_t>(n);
}
}  // namespace detail

// 从一组生产端样本估计能力。数据不足/自相矛盾 → valid=false（调用方保持不动）。
inline KCapEstimate estimate_k_capacity(const KCapSample& s,
                                        double c_hz, uint32_t k_min, uint32_t k_max,
                                        uint32_t min_samples = 8u) {
    KCapEstimate e;
    if (!(c_hz > 20.0) || s.samples < min_samples) { return e; }
    if (!(s.work_p50_us > 500.0) || !(s.period_p50_us > 100.0)) { return e; }
    if (s.wait_p50_us < 0.0 || s.wait_p50_us >= s.period_p50_us) { return e; }

    const double free_us = s.period_p50_us - s.wait_p50_us;   // = work + outside
    if (!(free_us > 500.0)) { return e; }

    e.nat_hi_hz = 1.0e6 / s.work_p50_us;
    e.nat_lo_hz = 1.0e6 / free_us;
    // 数学上 outside >= 0 ⇒ nat_lo <= nat_hi；取保守侧兜住采样抖动/四舍五入。
    if (e.nat_lo_hz > e.nat_hi_hz) { e.nat_lo_hz = e.nat_hi_hz; }
    e.svc_hz = (s.work_p95_us > 500.0) ? (1.0e6 / s.work_p95_us) : e.nat_hi_hz;
    if (e.svc_hz > e.nat_hi_hz) { e.svc_hz = e.nat_hi_hz; }

    e.k_need_max = detail::clamp_k_cap(detail::ceil_div_hz(c_hz, e.nat_lo_hz), k_min, k_max);
    e.k_need_min = detail::clamp_k_cap(detail::ceil_div_hz(c_hz, e.nat_hi_hz), k_min, k_max);

    const double out = static_cast<double>((k_max < 1u) ? 1u : k_max) * e.nat_lo_hz;
    e.out_max_hz = (out < c_hz) ? out : c_hz;
    e.valid = true;
    return e;
}

// ---------------------------------------------------------------- 带滞回的 k 环
struct KCapConfig {
    double   c_hz        = 120.0;  // 面板刷新 = 输出上限
    uint32_t k_min       = 2u;     // 库不允许 < 2
    uint32_t k_max       = 4u;     // 库容量（MGPU_MFG_INTERP=3 → 4）
    double   band_lo     = 0.92;   // 输出带下沿（Infeasible 判据：out_max < 0.92C）
    // ★ 与 k_band_vsync.h 的 `allow_down=false` 的本质区别：
    //   那里的降档信号来自**被限帧后的 in**（ratio ≡ 1.0），所以只能靠"主动下探"；
    //   这里的信号来自 nat（扣掉了 wait），是**真实能力**，所以降档可以常态开启。
    bool     allow_down  = true;
    // ---- 换档时序（同 k_band_vsync：窗口数 + dwell，避免边界抖动）----
    uint32_t windows     = 3u;
    int64_t  dwell_ns    = 2000000000LL;   // 两次换档最小间隔（2s）
    int64_t  window_ns   = 100000000LL;    // 判定窗口（100ms）
    uint32_t min_samples = 8u;             // 能力样本下限
};

class KCapGovernor {
public:
    enum class Action : uint32_t { None = 0u, Start, Up, Down };
    enum class Why : uint32_t {
        Hold = 0u,      // nat 落在"能保持"的区间
        Warm = 1u,      // 样本不足/无输入
        Infeasible,     // 即使 k_max 也填不满 band_lo·C（能力边界）
        Pending,        // 方向已定，窗口数/dwell 未到
        Disabled        // allow_down=false 且只想降（显式分支）
    };

    struct Output {
        uint32_t     k          = 2u;
        Action       act        = Action::None;
        Why          why        = Why::Warm;
        bool         reset      = false;   // true ⇒ 呈现侧必须重锚（换档/首次）
        bool         changed    = false;   // 本拍真的换了档
        bool         infeasible = false;   // 面板填不满（能力边界）
        KCapEstimate est{};
    };

    void configure(const KCapConfig& c) { cfg_ = c; reset(); }
    const KCapConfig& config() const { return cfg_; }

    void reset() {
        k_ = pick_clamp(cfg_.k_min);
        started_ = false;
        last_change_ns_ = 0;
        changed_once_ = false;
        last_win_ns_ = 0;
        dir_ = 0;
        streak_ = 0u;
        last_ = Output{};
        last_.k = k_;
    }

    // 保留当前 k，只清判定窗口/滞回（1X→FG 边沿、尺寸事件等"重新约束"）。
    void reanchor() {
        last_change_ns_ = 0;
        changed_once_ = false;
        last_win_ns_ = 0;
        dir_ = 0;
        streak_ = 0u;
    }

    uint32_t k() const { return k_; }
    bool     started() const { return started_; }
    const Output& last() const { return last_; }

    // 一个判定窗口（>= window_ns）一次；更密地调用不会重复计数。
    Output step(const KCapSample& s, int64_t now_ns) {
        Output o;
        o.k   = k_;
        o.est = estimate_k_capacity(s, cfg_.c_hz, cfg_.k_min, cfg_.k_max, cfg_.min_samples);

        if (!o.est.valid) {                       // 没数据：绝不换档
            o.why = Why::Warm;
            last_ = o;
            return o;
        }

        const bool new_window = (last_win_ns_ == 0) ||
                                (now_ns - last_win_ns_ >= cfg_.window_ns);
        if (new_window) { last_win_ns_ = now_ns; }
        o.infeasible = (o.est.out_max_hz < cfg_.band_lo * cfg_.c_hz);

        // ---- 首次：直接落到**保守需求**（保证命中 C；之后靠降档收敛）----
        if (!started_) {
            started_ = true;
            const uint32_t k0 = pick_clamp(o.est.k_need_max);
            const bool moved = (k0 != k_);
            k_ = k0;
            last_change_ns_ = now_ns;
            changed_once_ = true;
            dir_ = 0;
            streak_ = 0u;
            o.k = k_;
            o.act = Action::Start;
            o.reset = true;
            o.changed = moved;
            last_ = o;
            return o;
        }

        if (!new_window) {                        // 同一窗口内不判（host 可能 50ms 就来）
            o.why = Why::Hold;
            last_ = o;
            return o;
        }

        // ---- 方向：降档要有"少一档也够 C"的凭据；升档要有"连乐观都不够"的凭据 ----
        const bool can_down = cfg_.allow_down && (k_ > pick_clamp(cfg_.k_min)) &&
                              ((k_ - 1u) >= o.est.k_need_max);
        const bool must_up  = (k_ < pick_clamp(cfg_.k_max)) &&
                              (k_ < o.est.k_need_min);

        int dir = 0;
        if (must_up && !can_down)      { dir = +1; }
        else if (can_down && !must_up) { dir = -1; }

        if (dir == dir_) {
            if (streak_ < 1000000u) { ++streak_; }
        } else {
            dir_ = dir;
            streak_ = (dir == 0) ? 0u : 1u;
        }

        if (dir == 0) {
            o.why = o.infeasible ? Why::Infeasible : Why::Hold;
            last_ = o;
            return o;
        }
        if (dir < 0 && !cfg_.allow_down) {        // 理论上 can_down 已含，保留显式分支
            o.why = Why::Disabled;
            streak_ = 0u;
            last_ = o;
            return o;
        }
        if (streak_ < cfg_.windows ||
            (changed_once_ && (now_ns - last_change_ns_) < cfg_.dwell_ns)) {
            o.why = Why::Pending;
            last_ = o;
            return o;
        }

        k_ = pick_clamp((dir > 0) ? (k_ + 1u) : (k_ - 1u));
        last_change_ns_ = now_ns;
        changed_once_ = true;
        streak_ = 0u;
        dir_ = 0;
        o.k = k_;
        o.act = (dir > 0) ? Action::Up : Action::Down;
        o.reset = true;
        o.changed = true;
        last_ = o;
        return o;
    }

private:
    uint32_t pick_clamp(uint32_t k) const {
        const uint32_t lo = (cfg_.k_min < 1u) ? 1u : cfg_.k_min;
        const uint32_t hi = (cfg_.k_max < lo) ? lo : cfg_.k_max;
        return detail::clamp_k_cap(k, lo, hi);
    }

    KCapConfig cfg_{};
    uint32_t   k_ = 2u;
    bool       started_ = false;
    int64_t    last_change_ns_ = 0;
    bool       changed_once_ = false;   // dwell 从"第一次真正换档"开始算（now=0 也算）
    int64_t    last_win_ns_ = 0;
    int        dir_ = 0;
    uint32_t   streak_ = 0u;
    Output     last_{};
};

// ---------------------------------------------------------------- v2：决策核
//  ★ 真机 A/B 之后的**改写**（docs/rewrite/51 §6）：v1 用 `nat = 1e6/(period−wait)`
//    推能力，实测**不成立** —— 同场景同画质，`work_p50` 在 consumer 参与时 13.4 ms、
//    退出后 25.0 ms（1.9×），即 work 不是不变量（会被我们自己的交接/节流拉伸）。
//  ⇒ v2 不用 nat 做决策，只用两个可直接观测、且与不变量无关的量：
//        wait_p50_us   我们插进去的等待（闸门/交接）
//        out_decl_hz   = k × 实际交付率（面板真实吃到的内容率）
//    四态：Invalid（数据不足）/ Free（wait≈0，in 即能力）/ HeldAtC（压着但 out≈C，
//    目标态）/ Starved（out < band_lo·C，只能升 k）。
//    压着时不降档：本场景 k=4 压着输入却正好 120 Hz(rpp 1.00)，k=3 只有 115 Hz
//    且 colour↔MV 配对崩到 0.26% ⇒ "压着 ≠ k 偏大"。
struct KCapWindow {
    double   in_hz       = 0.0;   // 实际交付率（Free 时即真实能力）
    double   out_decl_hz = 0.0;   // k × in_hz
    double   wait_p50_us = 0.0;   // 我们插进去的等待（生产端 cap.wait_p50_us）
    // 以下两项**当前未接线**（DfSync 无对应字段），保留给将来；0 = 不参与 free 判定。
    double   drop_frac   = 0.0;   // skip(pending)/frames，0..1
    double   ring_occup  = 0.0;   // have/slots，0..1
    uint32_t samples     = 0u;
};

struct KCapConfigV2 {
    double   c_hz         = 120.0;
    uint32_t k_min        = 2u;
    uint32_t k_max        = 4u;
    double   band_lo      = 0.92;     // out < band_lo·C ⇒ Starved
    double   band_hi      = 0.98;     // out ≥ band_hi·C ⇒ HeldAtC（可探针）
    double   free_wait_us = 1500.0;   // wait 低于它 ⇒ Free（门开着）
    double   drop_tol     = 0.02;
    double   occ_max      = 0.75;
    uint32_t windows      = 3u;
    int64_t  dwell_ns     = 2000000000LL;
    int64_t  window_ns    = 100000000LL;
    uint32_t min_samples  = 8u;
    bool     allow_down   = true;     // Free 下按 k_need 降档（凭据充分）
    bool     allow_probe  = false;    // HeldAtC 时降一档试探（默认关）
};

enum class KCapState : uint32_t { Invalid = 0u, Free, HeldAtC, Starved };

class KCapGovernorV2 {
public:
    enum class Action : uint32_t { None = 0u, Start, Up, Down };

    struct Output {
        uint32_t   k          = 2u;
        KCapState  state      = KCapState::Invalid;
        Action     act        = Action::None;
        bool       reset      = false;   // true ⇒ 呈现侧必须重锚
        bool       changed    = false;
        bool       infeasible = false;   // k_max 仍 Starved
        uint32_t   k_need     = 0u;      // Free 时的 ceil(C/in)
        double     out_ratio  = 0.0;     // out_decl / C
    };

    void configure(const KCapConfigV2& c) { cfg_ = c; reset(); }
    const KCapConfigV2& config() const { return cfg_; }

    void reset() {
        k_ = clamp_k(cfg_.k_min);
        started_ = false;
        last_change_ns_ = 0;
        changed_once_ = false;
        last_win_ns_ = 0;
        dir_ = 0;
        streak_ = 0u;
        last_ = Output{};
        last_.k = k_;
    }

    void reanchor() {   // 保留 k，只清窗口/滞回（1X→FG 边沿、尺寸事件）
        last_change_ns_ = 0;
        changed_once_ = false;
        last_win_ns_ = 0;
        dir_ = 0;
        streak_ = 0u;
    }

    uint32_t k() const { return k_; }
    bool     started() const { return started_; }
    const Output& last() const { return last_; }

    Output step(const KCapWindow& w, int64_t now_ns) {
        Output o;
        o.k = k_;
        if (!(cfg_.c_hz > 20.0) || w.samples < cfg_.min_samples ||
            !(w.in_hz > 1.0) || !(w.out_decl_hz > 1.0) || !(w.wait_p50_us >= 0.0)) {
            o.state = KCapState::Invalid;
            last_ = o;
            return o;
        }

        const bool new_window = (last_win_ns_ == 0) ||
                                (now_ns - last_win_ns_ >= cfg_.window_ns);
        if (new_window) { last_win_ns_ = now_ns; }

        o.out_ratio = w.out_decl_hz / cfg_.c_hz;
        const bool pressed  = (w.wait_p50_us > cfg_.free_wait_us);
        const bool dropping = (w.drop_frac > cfg_.drop_tol) ||
                              (w.ring_occup > cfg_.occ_max);
        const bool free     = !pressed && !dropping;
        const uint32_t k_need = clamp_k(detail::ceil_div_hz(cfg_.c_hz, w.in_hz));
        o.k_need = k_need;

        if (free)                            { o.state = KCapState::Free; }
        else if (o.out_ratio < cfg_.band_lo) { o.state = KCapState::Starved; }
        else                                 { o.state = KCapState::HeldAtC; }

        // ---- 首次：Free 落到 k_need（凭据充分）；压着/饥饿时不动 ----
        if (!started_) {
            started_ = true;
            const uint32_t k0 = free ? k_need : clamp_k(cfg_.k_min);
            const bool moved = (k0 != k_);
            k_ = k0;
            last_change_ns_ = now_ns;
            changed_once_ = true;
            o.k = k_;
            o.act = Action::Start;
            o.reset = true;
            o.changed = moved;
            o.infeasible = (o.state == KCapState::Starved) &&
                           (k_ >= clamp_k(cfg_.k_max));
            last_ = o;
            return o;
        }

        if (!new_window) { last_ = o; return o; }

        int dir = 0;
        switch (o.state) {
        case KCapState::Free:
            if (k_need > k_) { dir = +1; }
            else if (cfg_.allow_down && k_need < k_) { dir = -1; }  // 门开着 ⇒ 凭据充分
            break;
        case KCapState::Starved:
            if (k_ < clamp_k(cfg_.k_max)) { dir = +1; }
            else { o.infeasible = true; }
            break;
        case KCapState::HeldAtC:
            if (cfg_.allow_probe && o.out_ratio >= cfg_.band_hi &&
                k_ > clamp_k(cfg_.k_min)) { dir = -1; }
            break;
        default: break;
        }

        if (dir == dir_) { if (streak_ < 1000000u) { ++streak_; } }
        else { dir_ = dir; streak_ = (dir == 0) ? 0u : 1u; }

        if (dir == 0) { last_ = o; return o; }
        if (streak_ < cfg_.windows ||
            (changed_once_ && (now_ns - last_change_ns_) < cfg_.dwell_ns)) {
            last_ = o;
            return o;
        }

        k_ = clamp_k((dir > 0) ? (k_ + 1u) : (k_ - 1u));
        last_change_ns_ = now_ns;
        changed_once_ = true;
        streak_ = 0u;
        dir_ = 0;
        o.k = k_;
        o.act = (dir > 0) ? Action::Up : Action::Down;
        o.reset = true;
        o.changed = true;
        last_ = o;
        return o;
    }

private:
    uint32_t clamp_k(uint32_t k) const {
        const uint32_t lo = (cfg_.k_min < 1u) ? 1u : cfg_.k_min;
        const uint32_t hi = (cfg_.k_max < lo) ? lo : cfg_.k_max;
        return detail::clamp_k_cap(k, lo, hi);
    }

    KCapConfigV2 cfg_{};
    uint32_t  k_ = 2u;
    bool      started_ = false;
    int64_t   last_change_ns_ = 0;
    bool      changed_once_ = false;
    int64_t   last_win_ns_ = 0;
    int       dir_ = 0;
    uint32_t  streak_ = 0u;
    Output    last_{};
};

// ---------------------------------------------------------------- MEASURE 辅助棘轮
//  ★ 2026-12-13（用户新定义）：**用 MEASURE 帮棘轮更快收敛**。
//
//  为什么可行：MEASURE 期间消费者只把 `df_lim_k` 写 1（51 §2.1）、FG 的 k 发布 1，
//  生产者**不设闸**⇒ 这时 `cap.period_p50_us` 反推出来的就是**真实输入率 nat**，
//  而不是被我们压过的 C/k。于是"命中 C 所需的 k"可以一次算出来：
//
//      k = clamp(ceil(C / nat), k_min, k_max)
//
//  效果：进场不再经历 "1X → (1.2 s 的 w 稳定窗) → DECIDE → 逐档爬"，
//  只要拿到 ~6 个"门开着"的样本（默认 50 ms 一拍 ⇒ ~300 ms）就直接进 RUN 并落位。
//  之后由 v2 的 Free/HeldAtC/Starved 三态继续微调（Free 时 `k_need` 与它同源，
//  所以不会再抖动）。
struct KCapMeasureIn {
    double   c_hz       = 120.0;
    double   in_free_hz = 0.0;    // MEASURE 期间实测交付率（gate 开着 ⇒ 即 nat）
    double   wait_p50_us = 0.0;   // 我们插进去的等待（应 ≈0；>阈值说明 gate 没放开）
    uint32_t samples     = 0u;
    uint32_t k_min       = 2u;
    uint32_t k_max       = 4u;
    uint32_t min_samples = 6u;    // 6 拍 × 50 ms ≈ 300 ms
    double   free_wait_us = 1500.0;
    double   in_min_hz    = 8.0;  // 低于它视为"还在加载/菜单"，不给结论
    // ★ 2026-12-16（用户口径：以**稳定 120Hz 输出**为准）：
    //   · 测得的 in_free 要扣掉渲染卡其它操作开销（约 5–8%，默认取保守 8%）；
    //   · 扣完还要高出 c_hz 一个余量（need_margin，默认 5%）才算"能稳 120"；
    //   ⇒ k = ceil(c_hz*(1+need_margin) / (in_free*(1-overhead_ratio)))。
    //   例（c=120）：in=45 ⇒ 3×45×0.92=124.2 < 126 ⇒ k=4（不是 3）；
    //                 in=39–40 ⇒ k=4；in=48.2 ⇒ k=3。
    double   overhead_ratio = 0.08;
    double   need_margin    = 0.05;
};

struct KCapMeasureOut {
    bool     ready      = false;  // true ⇒ 可以结束 MEASURE 并直接落位
    uint32_t k          = 0u;     // ready 时的目标 k
    double   in_free_hz = 0.0;
    const char* why     = "none"; // 未就绪原因（日志/诊断）
};

inline KCapMeasureOut k_from_measure(const KCapMeasureIn& m) {
    KCapMeasureOut o;
    o.in_free_hz = m.in_free_hz;
    if (!(m.c_hz > 20.0))                       { o.why = "no_c";      return o; }
    if (m.samples < m.min_samples)              { o.why = "few";       return o; }
    if (!(m.in_free_hz >= m.in_min_hz))         { o.why = "low_in";    return o; }
    if (m.wait_p50_us > m.free_wait_us)         { o.why = "gated";     return o; }
    // ★ 2026-12-16：稳定 120Hz 标准 —— 扣开销 + 留余量后再定 k。
    const double eff_hz = m.in_free_hz * (1.0 - m.overhead_ratio);
    if (!(eff_hz > 0.0)) { o.why = "low_in"; return o; }
    o.k = detail::clamp_k_cap(
        detail::ceil_div_hz(m.c_hz * (1.0 + m.need_margin), eff_hz),
        m.k_min, m.k_max);
    o.ready = true;
    o.why   = "ok";
    return o;
}

}  // namespace mgpu::fg

