// ============================================================================
//  mgpu_xessmfg / metrics / output_stats.h
//
//  **输出侧统计**（P5-5，自有实现，可移植）：相邻“输出/呈现”事件的间隔与档位游程。
//  用来回答两个问题：
//    · 限帧/呈现是否稳：spacing_p50/p95、q_meas（中位间隔 ms）、CV（标准差/均值）；
//    · 换档是否只在事件处：k_switches 与同档最长游程 run_max。
//
//  纯逻辑、定长环、热路径只写一个槽；不做任何决策。
// ============================================================================
#pragma once
#include <algorithm>
#include <array>
#include <cmath>
#include <cstdint>

namespace mgpu::fg {

class OutputStats {
public:
    static constexpr uint32_t kCap = 128u;

    void reset() {
        n_ = 0; i_ = 0; last_t_ = 0; have_last_ = false;
        total_ = 0; switches_ = 0; run_ = 0; run_max_ = 0; last_k_ = 0xFFFFFFFFu;
    }

    void add(uint64_t t_us, uint32_t k) {
        if (have_last_ && t_us > last_t_) {
            d_[i_] = t_us - last_t_;
            i_ = (i_ + 1u) % kCap;
            if (n_ < kCap) { ++n_; }
        }
        last_t_ = t_us;
        have_last_ = true;
        ++total_;
        if (k != last_k_) {
            if (last_k_ != 0xFFFFFFFFu) { ++switches_; }
            last_k_ = k;
            run_ = 0;
        }
        ++run_;
        if (run_ > run_max_) { run_max_ = run_; }
    }

    uint32_t samples() const { return n_; }
    uint64_t total() const { return total_; }
    uint32_t k_switches() const { return switches_; }
    uint32_t run_max() const { return run_max_; }

    uint64_t spacing_p50_us() const { return quantile(0.50); }
    uint64_t spacing_p95_us() const { return quantile(0.95); }

    // 中位间隔（ms）——“实测输出周期”。
    double q_meas_ms() const {
        return static_cast<double>(spacing_p50_us()) / 1000.0;
    }

    // 间隔变异系数（标准差 / 均值）；样本 <2 返回 0。
    double cv() const {
        if (n_ < 2u) { return 0.0; }
        double sum = 0.0;
        for (uint32_t k = 0; k < n_; ++k) { sum += static_cast<double>(d_[k]); }
        const double mean = sum / static_cast<double>(n_);
        if (mean <= 0.0) { return 0.0; }
        double acc = 0.0;
        for (uint32_t k = 0; k < n_; ++k) {
            const double v = static_cast<double>(d_[k]) - mean;
            acc += v * v;
        }
        const double sd = std::sqrt(acc / static_cast<double>(n_));
        return sd / mean;
    }

private:
    uint64_t quantile(double p) const {
        if (n_ == 0u) { return 0ull; }
        std::array<uint64_t, kCap> t{};
        for (uint32_t k = 0; k < n_; ++k) { t[k] = d_[k]; }
        std::sort(t.begin(), t.begin() + n_);
        const double idx = p * static_cast<double>(n_ - 1u);
        const uint32_t at = static_cast<uint32_t>(idx < 0.0 ? 0.0 : (idx > (n_ - 1u) ? (n_ - 1u) : idx));
        return t[at];
    }

    std::array<uint64_t, kCap> d_{};
    uint32_t n_ = 0;
    uint32_t i_ = 0;
    uint64_t last_t_ = 0;
    uint64_t total_ = 0;
    uint32_t switches_ = 0;
    uint32_t run_ = 0;
    uint32_t run_max_ = 0;
    uint32_t last_k_ = 0xFFFFFFFFu;
    bool     have_last_ = false;
};

}  // namespace mgpu::fg
