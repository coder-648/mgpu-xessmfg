// ============================================================================
//  mgpu_xessmfg / runtime / vblank_pll.h
//
//  **V1：名义 vblank 时钟的相位锁定**（docs/rewrite/37 §3 V1、39 §2）。
//
//  纯核、无平台依赖（Linux 可单测）。它只回答三个问题：
//    1. 下一个"该 present 的时刻"在哪（`next_ns()`，绝对 QPC ns）；
//    2. 我给的相位要往哪边慢慢挪（`observe()`，慢速 PLL，τ≈0.5s@120Hz）；
//    3. 这一次 present 是不是**迟到了**、要滑掉几格（`advance()`）。
//
//  ★ 三条纪律（来自 37 §3 / 96e 的教训）：
//    · **绝不补帧**：迟到就跳格（`skipped`），绝不能连着 present 两次去"追"——
//      两个 present 落进同一个 vblank 就会丢一帧（比迟到更糟）。
//    · **一次坏样本不许拽走相位**：`max_correction_ns` 夹住单次矫正，
//      并且相位误差先折到 ±period/2（错一格 ≡ 错一个周期）。
//    · **不读自己的 present 间隔当"显示节奏"**（自激）：相位只来自外部观测
//      （`GetFrameStatistics().SyncQPCTime`），本类只做"慢速跟随"。
//
//  为什么不直接每帧读 SyncQPCTime 当 target：窗口化 FLIP 下那个时刻是
//  **DWM 合成**给的，逐帧跟随等于把合成器的抖动原样搬到我们的网格上
//  （36 §4(b)：单次晚到会移动整个网格相位）。这里的 PLL 只吃低频分量。
// ============================================================================
#pragma once
#include <algorithm>
#include <cstdint>

namespace mgpu::runtime {

struct VblankPllConfig {
    int64_t  period_ns          = 8333333;   // 名义 vblank 周期 = 1e9 / C（120Hz → 8.33ms）
    int64_t  tolerance_ns       = 400000;    // "准时"容差（0.4ms）：now 落在 [next-tol, next+tol] 都算命中
    uint32_t gain_shift         = 6;         // 漂移矫正增益 = 1/2^shift（64 格 ≈ 0.53s @120Hz）
    int64_t  max_correction_ns  = 250000;    // 单次矫正上限（0.25ms）：坏样本不许拽走相位
    int64_t  max_phase_error_ns = 0;         // 相位误差折算窗口；0 = period_ns/2
};

class VblankPll {
public:
    enum class Slot : uint8_t { Wait = 0u, Due = 1u, Late = 2u };

    void configure(const VblankPllConfig& c) { cfg_ = c; reset(); }
    const VblankPllConfig& config() const { return cfg_; }
    void set_period_ns(int64_t p) {
        if (p <= 0 || p == cfg_.period_ns) { return; }
        cfg_.period_ns = p;
        grid_ns_ = -1;
        stride_ = 1;
        // 周期变了（面板/上限被改过）⇒ 相位必须重新锁定
        locked_ = false;
        next_ns_ = 0;
    }

    // ★ 2026-12-21（66 §5.2）：vblank 格 + 步长模型。
    //   grid_ns = 面板 vblank 周期；stride = 每批占几个 vblank（= k）。
    //   只改 stride（换 k）时**保持 locked_ 与 next_ns_ 不变** → 网格相位连续；
    //   只有 grid 本身变化（面板刷新率变）才重新锁相。
    void set_grid_stride(int64_t grid_ns, int stride) {
        if (grid_ns <= 0) { return; }
        if (stride < 1) { stride = 1; }
        if (grid_ns_ == grid_ns && stride_ == stride) { return; }
        const bool grid_changed = (grid_ns_ > 0 && grid_ns_ != grid_ns);
        grid_ns_ = grid_ns;
        stride_ = stride;
        cfg_.period_ns = grid_ns_ * static_cast<int64_t>(stride_);
        if (grid_changed) {
            locked_ = false;
            next_ns_ = 0;
        }
    }
    int64_t grid_ns() const { return grid_ns_; }
    int     stride()  const { return stride_; }

    void reset() {
        locked_ = false;
        next_ns_ = 0;
        last_obs_ns_ = 0;
        obs_ = 0;
        pres_ = 0;
        skips_ = 0;
        last_late_ns_ = 0;
        last_skip_ = 0;
        corr_ns_ = 0;
        grid_ns_ = -1;
        stride_ = 1;
    }

    bool     locked() const { return locked_; }
    int64_t  next_ns() const { return next_ns_; }
    uint64_t observations() const { return obs_; }
    uint64_t presents() const { return pres_; }
    uint64_t skips() const { return skips_; }
    int64_t  last_late_ns() const { return last_late_ns_; }
    uint32_t last_skip() const { return last_skip_; }
    int64_t  last_correction_ns() const { return corr_ns_; }

    // ---- 观测：记录一个**真实** vblank 时刻（QPC ns）----
    //   第一次调用完成锁相；之后只做**慢速漂移矫正**（低频分量进网格）。
    //   ★ 它**不推进网格**（推进只发生在 advance()）——否则"观测一次 + present 一次"
    //     会把网格推两格，机器上表现为 60Hz 的假节奏。
    //   重复/倒退的样本、以及间隔不是整格的样本直接丢弃。
    void observe(int64_t vblank_ns) {
        const int64_t period = cfg_.period_ns;
        if (period <= 0) { return; }
        if (locked_) {
            const int64_t d = vblank_ns - last_obs_ns_;
            if (d <= 0) { return; }                                  // 倒退/重复
            const int64_t n = (d + period / 2) / period;             // 折成整数格数
            if (n < 1) { return; }                                   // 半格内的抖动不算新观测
            if (n > 4) {                                             // 太久没观测 ⇒ 重新锁相
                locked_ = false;
                next_ns_ = 0;
            } else {
                ++obs_;
                // 相位误差 = 观测到的边沿 − 我们以为的那个槽；折到 ±半格（错一格 ≡ 错一个周期）
                int64_t err = vblank_ns - next_ns_;
                const int64_t half = (cfg_.max_phase_error_ns > 0)
                                         ? cfg_.max_phase_error_ns : (period / 2);
                if (half > 0) {
                    while (err >= half)  { err -= period; }
                    while (err < -half)  { err += period; }
                }
                int64_t corr = err >> cfg_.gain_shift;
                corr = std::max(-cfg_.max_correction_ns,
                                std::min(cfg_.max_correction_ns, corr));
                corr_ns_ = corr;
                next_ns_ += corr;          // 只挪相位，不推格
                last_obs_ns_ = vblank_ns;
                return;
            }
        }
        ++obs_;
        locked_ = true;
        next_ns_ = vblank_ns + period;
        last_obs_ns_ = vblank_ns;
        corr_ns_ = 0;
    }

    // ---- 本格的状态（供等待逻辑决定"睡多久 / 是不是已经晚了"）----
    Slot slot(int64_t now_ns) const {
        if (!locked_) { return Slot::Wait; }
        if (now_ns < next_ns_ - cfg_.tolerance_ns) { return Slot::Wait; }
        if (now_ns > next_ns_ + cfg_.tolerance_ns) { return Slot::Late; }
        return Slot::Due;
    }
    // 距离下一个槽还有多久（ns；<0 = 已经过了）
    int64_t wait_ns(int64_t now_ns) const {
        return locked_ ? (next_ns_ - now_ns) : 0;
    }

    struct Advance {
        int64_t  next_ns = 0;
        uint32_t skipped = 0u;      // 本次滑掉了几格（0 = 准时）
        bool     late    = false;
    };

    // ---- 一次成功 present 之后推进一格（迟到则跳格，绝不补帧）----
    Advance advance(int64_t now_ns) {
        Advance a{ next_ns_, 0u, false };
        if (!locked_ || cfg_.period_ns <= 0) { return a; }
        ++pres_;
        const int64_t period = cfg_.period_ns;
        int64_t next = next_ns_ + period;
        const int64_t behind = now_ns - (next + cfg_.tolerance_ns);
        if (behind > 0) {
            // 迟到 behind ns ⇒ 至少 skip 一格（取整到整格，绝不留半个格子）
            const uint32_t skip = static_cast<uint32_t>((behind + period - 1) / period);
            next += static_cast<int64_t>(skip) * period;
            a.late = true;
            a.skipped = skip;
            skips_ += skip;
            last_late_ns_ = behind;
            last_skip_ = skip;
        } else {
            last_late_ns_ = 0;
            last_skip_ = 0;
        }
        next_ns_ = next;
        a.next_ns = next;
        return a;
    }

private:
    VblankPllConfig cfg_{};
    int64_t  grid_ns_     = -1;     // vblank 格（<0 = 未设置，兼容旧 period_ns 模式）
    int      stride_      = 1;      // 每批占几个 vblank（k）
    bool     locked_      = false;
    int64_t  next_ns_     = 0;
    int64_t  last_obs_ns_ = 0;
    uint64_t obs_         = 0;
    uint64_t pres_        = 0;
    uint64_t skips_       = 0;
    int64_t  last_late_ns_ = 0;
    uint32_t last_skip_   = 0;
    int64_t  corr_ns_     = 0;
};

}  // namespace mgpu::runtime
