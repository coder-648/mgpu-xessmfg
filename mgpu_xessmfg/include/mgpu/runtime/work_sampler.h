// ============================================================================
//  mgpu_xessmfg / runtime / work_sampler.h
//
//  **测量采样环**（自有实现，平台无关、可离线单测）。决策的唯一凭据 `w` 来自这里：
//  生产者每帧三个时间戳 begin / endw / pres（同一时钟单位，通常 µs）：
//      work  = endw - begin    每帧 GPU 工作（与 credit/等待无关）
//      wait  = pres - endw     我们加的等待
//      period= pres(n)-pres(n-1)  只在 fid 连续时采
//  64 帧环，给 p50/p95/mean；换档或进入 MEASURE 时 reset()，保证 DECIDE 只读窗口内样本。
// ============================================================================
#pragma once
#include <cstdint>
#include <array>
#include <algorithm>

namespace mgpu::fg {

class WorkSampler {
public:
    static constexpr uint32_t kCapacity   = 64u;
    static constexpr uint32_t kMinSamples = 8u;
    static constexpr uint64_t kMaxWorkUs  = 200000ull;   // >200ms 视为异常样本

    void reset() {
        n_ = 0; i_ = 0; last_fid_ = 0; last_pres_ = 0; have_last_ = false;
    }

    // 一帧完整三元组（同 fid）。返回是否被接受。
    bool add(uint32_t fid, uint64_t begin, uint64_t endw, uint64_t pres) {
        if (endw <= begin) return false;              // 次序坏
        if (pres < endw)   return false;
        const uint64_t work = endw - begin;
        if (work == 0ull || work > kMaxWorkUs) return false;   // 异常

        const bool contig = have_last_ && (fid == last_fid_ + 1u);
        const uint64_t period = (contig && pres > last_pres_) ? (pres - last_pres_) : 0ull;

        work_[i_]   = work;
        wait_[i_]   = pres - endw;
        period_[i_] = period;

        i_ = (i_ + 1u) % kCapacity;
        if (n_ < kCapacity) ++n_;
        last_fid_  = fid;
        last_pres_ = pres;
        have_last_ = true;
        return true;
    }

    uint32_t samples() const { return n_; }
    bool     ready()   const { return n_ >= kMinSamples; }

    uint64_t work_p50() const  { return percentile(work_, n_, 0.50); }
    uint64_t work_p95() const  { return percentile(work_, n_, 0.95); }
    uint64_t wait_p50() const  { return percentile(wait_, n_, 0.50); }
    uint64_t period_p50() const { return percentile_nonzero(period_, n_, 0.50); }

    // ★ 2026-12-13（k_capacity.h）：帧外时间中位 = period − work − wait。
    //   恒等式 work + wait + outside == period（mgpu_shared.h 的三时间戳约定）。
    //   `period − wait` = work + outside 就是"我们的闸门不存在时"的帧周期 ⇒
    //   能力估计 nat_lo = 1e6/(period−wait) 与限帧器无关，稳态下依然可测。
    //   逐样本计算（不是三个 p50 相减，中位不可减），无 period 的样本跳过。
    uint64_t outside_p50() const {
        uint64_t tmp[kCapacity];
        uint32_t m = 0;
        for (uint32_t k = 0; k < n_; ++k) {
            if (period_[k] == 0ull) { continue; }
            const uint64_t used = work_[k] + wait_[k];
            tmp[m++] = (period_[k] > used) ? (period_[k] - used) : 0ull;
        }
        if (m == 0u) return 0ull;
        std::sort(tmp, tmp + m);
        const double idx = 0.50 * static_cast<double>(m - 1u);
        return tmp[static_cast<uint32_t>(idx < 0.0 ? 0.0 : idx)];
    }

    uint64_t work_mean() const {
        if (n_ == 0u) return 0ull;
        uint64_t sum = 0ull;
        for (uint32_t k = 0; k < n_; ++k) sum += work_[k];
        return sum / n_;
    }

private:
    static uint64_t percentile(const std::array<uint64_t, kCapacity>& a,
                               uint32_t n, double p) {
        if (n == 0u) return 0ull;
        uint64_t tmp[kCapacity];
        for (uint32_t k = 0; k < n; ++k) tmp[k] = a[k];
        std::sort(tmp, tmp + n);
        double idx = p * static_cast<double>(n - 1u);
        uint32_t i = static_cast<uint32_t>(idx < 0.0 ? 0.0 : (idx > (n - 1u) ? (n - 1u) : idx));
        return tmp[i];
    }

    static uint64_t percentile_nonzero(const std::array<uint64_t, kCapacity>& a,
                                       uint32_t n, double p) {
        uint64_t tmp[kCapacity];
        uint32_t m = 0;
        for (uint32_t k = 0; k < n; ++k) if (a[k] != 0ull) tmp[m++] = a[k];
        if (m == 0u) return 0ull;
        std::sort(tmp, tmp + m);
        double idx = p * static_cast<double>(m - 1u);
        uint32_t i = static_cast<uint32_t>(idx < 0.0 ? 0.0 : (idx > (m - 1u) ? (m - 1u) : idx));
        return tmp[i];
    }

    std::array<uint64_t, kCapacity> work_{};
    std::array<uint64_t, kCapacity> wait_{};
    std::array<uint64_t, kCapacity> period_{};
    uint32_t n_ = 0;
    uint32_t i_ = 0;
    uint32_t last_fid_ = 0;
    uint64_t last_pres_ = 0;
    bool     have_last_ = false;
};

}  // namespace mgpu::fg
