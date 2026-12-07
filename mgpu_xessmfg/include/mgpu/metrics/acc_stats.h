// ============================================================================
//  mgpu_xessmfg / metrics / acc_stats.h
//
//  **发布节奏统计**（可移植、可离线单测）：相邻两次发布的 CPU 间隔（µs）。
//  对应 18.9 的 `acc_p50 / acc_p90`：
//    p50 ≈ tick（限帧生效）
//    p90 − p50 ≤ 0.1 ms（精确等待，不是 Sleep(1ms)）
//
//  只做“累加 + 分位”，不做限帧决策（那是 RateLimiter）；热路径只写 1 个槽。
// ============================================================================
#pragma once
#include <algorithm>
#include <array>
#include <cstdint>

namespace mgpu::fg {

class AccStats {
public:
    static constexpr uint32_t kCapacity = 128u;

    void reset() {
        n_ = 0;
        i_ = 0;
        last_ = 0;
        have_last_ = false;
        total_ = 0;
    }

    // now_us：本次发布的时刻（同单位）。首帧只记时间不产生样本。
    bool add(uint64_t now_us) {
        if (!have_last_) {
            last_ = now_us;
            have_last_ = true;
            return false;
        }
        const uint64_t d = (now_us > last_) ? (now_us - last_) : 0ull;
        last_ = now_us;
        if (d == 0ull) { return false; }          // 同一时刻的发布不采样
        d_[i_] = d;
        i_ = (i_ + 1u) % kCapacity;
        if (n_ < kCapacity) { ++n_; }
        ++total_;
        return true;
    }

    uint32_t samples() const { return n_; }
    uint64_t total() const { return total_; }
    uint64_t last_interval() const { return n_ ? d_[(i_ + kCapacity - 1u) % kCapacity] : 0ull; }

    uint64_t p50() const { return percentile(0.50); }
    uint64_t p90() const { return percentile(0.90); }

private:
    uint64_t percentile(double p) const {
        if (n_ == 0u) { return 0ull; }
        std::array<uint64_t, kCapacity> tmp{};
        for (uint32_t k = 0; k < n_; ++k) { tmp[k] = d_[k]; }
        std::sort(tmp.begin(), tmp.begin() + n_);
        const double idx = p * static_cast<double>(n_ - 1u);
        uint32_t i = static_cast<uint32_t>(idx < 0.0 ? 0.0 : (idx > (n_ - 1u) ? (n_ - 1u) : idx));
        return tmp[i];
    }

    std::array<uint64_t, kCapacity> d_{};
    uint32_t n_ = 0;
    uint32_t i_ = 0;
    uint64_t last_ = 0;
    uint64_t total_ = 0;
    bool     have_last_ = false;
};

}  // namespace mgpu::fg
