// ============================================================================
//  mgpu_xessmfg / runtime / present_budget.h
//
//  **喂给 XeFG 的 frameRenderTime**（§26.20）：
//  移植自 lock_frame 1.3.3 `rt_auto_feed_ms() / arr_median_ms()` 的等价逻辑。
//
//  为什么这是"波动输入 → 平滑输出"的核心：
//    frameRenderTime 是告诉 XeFG pacer「这批 n 帧要摊到多长时间」的唯一数字。
//    · 预算 < n*vblank  → pacer 把两帧塞进同一个刷新周期，合成器只显示一帧，
//      下一个 vblank 空着 —— 眼睛看到的就是"跳"。
//    · 预算 = 输入间隔但 n 与之不匹配 → 同上（"3 帧摊 5 个 vblank"）。
//    · 预算 ≥ max(n*vblank, 真实输入间隔) → 每帧间隔 ≥ 1 vblank，永远不会
//      两帧挤一格；代价只是一点恒定的运动速度误差（感知为"游戏稍慢"），不是抖动。
//
//  规则（与 1.3.3 逐条一致）：
//      plan   = n * vblank
//      target = max(plan, median_input)
//      if (target < plan*1.02) target = plan;      // 2% 死区：39~40fps 钉在 plan
//      feed 收窄立即生效；放宽最多 +0.5ms/批（≈0.15s 走完）
//
//  纯 C++、无平台依赖，可 Linux 单测（tests/test_p2_infra.cpp）。
// ============================================================================
#pragma once
#include <algorithm>
#include <cmath>
#include <cstdint>

namespace mgpu::runtime {

// 输入间隔环（**游戏时钟**的间隔，不是我们自己的到达/呈现间隔 —— 后者会自激）。
//   16 样本中位：WGC 的到达间隔已被 vblank 量化（39fps 会被看成锁死 40fps），
//   只有生产者的 qpc 差才看得见 3.6ms 的台阶。
class InputIntervalRing {
public:
    static constexpr uint32_t kN = 16;

    void reset() { n_ = 0; i_ = 0; last_ = 0.0; }
    // 返回 false 表示样本不可用（<=0 或 >1000ms）
    bool push(double dt_ms) {
        if (!(dt_ms > 0.0) || dt_ms > 1000.0) { return false; }
        v_[i_] = dt_ms;
        i_ = (i_ + 1u) % kN;
        if (n_ < kN) { ++n_; }
        last_ = dt_ms;
        return true;
    }
    uint32_t samples() const { return n_; }
    double   last() const { return last_; }

    // 相对抖动 (p90-p10)/median：给"下探决策"判断输入是否稳定用（0=样本不足）。
    //   ★ 2026-12-10：只在输入明显稳定时才允许降 k（一次高峰不算数）。
    double spread() const {
        if (n_ < 4u) { return 0.0; }
        double t[kN];
        for (uint32_t x = 0; x < n_; ++x) { t[x] = v_[x]; }
        std::sort(t, t + n_);
        const double p10 = t[n_ / 10u];
        const double p90 = t[(n_ * 9u) / 10u];
        const double med = t[n_ / 2u];
        if (!(med > 0.01)) { return 0.0; }
        return (p90 - p10) / med;
    }

    double median() const {
        if (n_ == 0u) { return 0.0; }
        double t[kN];
        for (uint32_t x = 0; x < n_; ++x) { t[x] = v_[x]; }
        std::sort(t, t + n_);
        return t[n_ / 2u];          // 与 1.3.3 一致：偶数取上中位
    }
    // 均值：每样本先夹到 3× 中位，避免一次 hitch 买到一堆帧
    double mean() const {
        if (n_ == 0u) { return 0.0; }
        const double med = median();
        const double cap = (med > 0.5) ? (3.0 * med) : 0.0;
        double sum = 0.0;
        for (uint32_t x = 0; x < n_; ++x) {
            double v = v_[x];
            if (cap > 0.0 && v > cap) { v = cap; }
            sum += v;
        }
        return sum / static_cast<double>(n_);
    }

private:
    double   v_[kN]{};
    uint32_t n_ = 0;
    uint32_t i_ = 0;
    double   last_ = 0.0;
};

// frameRenderTime 的整形器（死区 + 非对称斜坡）
class PresentBudget {
public:
    void reset() { feed_ = 0.0; }
    double feed() const { return feed_; }

    // n = 本批张数（k）；vb_ms = 1000/refresh；med_ms = 游戏时钟输入间隔中位（0 = 未知）
    //
    // ★ §27.6 迟滞：与当前值差 < kHoldMs 就**完全不动**。
    //   输入中位本身会在 26.5~27.9 之间跳，逐帧跟随会让 rt 每批变 1~3ms（= 12%），
    //   而 VRR 会把这种间隔抖动原样呈现给眼睛（实测 smt cv 0.09~0.15 主要来自这里）。
    //   收缩仍然立即生效（"a smaller feed never over-asks"），放宽仍限 +0.5ms/批。
    double update(uint32_t n, double vb_ms, double med_ms) {
        if (!(vb_ms > 0.1) || n < 1u) { return feed_; }
        const double plan = vb_ms * static_cast<double>(n);
        double target = plan;
        if (med_ms > 0.5 && med_ms < 200.0) { target = std::max(med_ms, plan); }
        if (target < plan * 1.02) { target = plan; }     // 2% 死区
        if (feed_ <= 0.0) { feed_ = plan; }
        if (std::fabs(target - feed_) < kHoldMs) { return feed_; }   // 迟滞：不动
        if (target <= feed_) {
            feed_ = target;                              // 收缩：立即（不会过量请求）
        } else {
            feed_ = std::min(target, feed_ + kRampMs);   // 放宽：+0.5ms/批
        }
        return feed_;
    }

private:
    static constexpr double kRampMs = 0.5;
    static constexpr double kHoldMs = 0.8;   // 迟滞带（ms）：±0.8ms 内不动
    double feed_ = 0.0;
};

}  // namespace mgpu::runtime
