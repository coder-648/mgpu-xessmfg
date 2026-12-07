// ============================================================================
//  mgpu_xessmfg / runtime / measure_window.h
//
//  **MEASURE 稳定判据**（P4-1，18.3）：最近 3 个 `cap.work_p50` 样本的
//  极差 / 中位 < 5% 即认为稳定（DECIDE 可用）。窗口在进入 MEASURE 时 reset，
//  保证只用清环后的样本（I1）。
//  纯逻辑、无平台依赖、可离线单测。
// ============================================================================
#pragma once
#include <algorithm>
#include <array>
#include <cstdint>

#include "mgpu/core/contract.h"

namespace mgpu::fg {

class MeasureWindow {
public:
    static constexpr uint32_t kSamples   = kMeasureStableSamples;      // 3
    static constexpr double   kRangeFrac = kMeasureStableRangePct;     // 0.05

    void reset() { n_ = 0; i_ = 0; }

    // 新样本（µs）。返回“窗口内是否已稳定”。
    bool add(uint64_t sample_us) {
        if (sample_us == 0ull) { return false; }
        s_[i_] = sample_us;
        i_ = (i_ + 1u) % kSamples;
        if (n_ < kSamples) { ++n_; }
        return stable();
    }

    bool stable() const {
        if (n_ < kSamples) { return false; }
        std::array<uint64_t, kSamples> t = s_;
        std::sort(t.begin(), t.end());
        const uint64_t lo = t[0];
        const uint64_t hi = t[kSamples - 1u];
        const uint64_t med = t[kSamples / 2u];
        if (med == 0ull) { return false; }
        const double range = static_cast<double>(hi - lo) / static_cast<double>(med);
        return range < kRangeFrac;
    }

    uint32_t samples() const { return n_; }
    uint64_t last() const { return s_[(i_ + kSamples - 1u) % kSamples]; }

private:
    std::array<uint64_t, kSamples> s_{};
    uint32_t n_ = 0;
    uint32_t i_ = 0;
};

}  // namespace mgpu::fg
