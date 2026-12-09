// ============================================================================
//  mgpu_xessmfg / runtime / flip_meter_cadence.h
//
//  **纯软件 flip meter 的"率"估计器**（纯核、无平台依赖、Linux 可单测）。
//
//  移植自 AMD FSR3 的 presenter 调度（FidelityFX-SDK-2.4.0,
//  Kits/FidelityFX/framegeneration/fsr3/dx12/FrameInterpolationSwapchainDX12.cpp）：
//
//    SimpleMovingAverage<10> frameTime;                        // 批间隔
//    frameTime.update(deltaQpc);
//    conservativeAvg = frameTime.getAverage() * 0.5            // 0.5 = 1/k
//                    - frameTime.getVariance() * varianceFactor;  // getVariance() = **stddev**
//    deltaToUse = conservativeAvg > safety ? conservativeAvg - safety : 0;
//    frame.presentQpcDelta = deltaToUse;                        // 批内所有帧共用同一个 T
//
//  即：  T = mean₁₀(批间隔) / k  −  varianceFactor·stddev(批间隔)  −  safetyMargin
//
//  三个要点（与我们旧的 `FlipBufferClock` 截然不同，见 docs/design/ROUTE_A_FLIPMETER_ALGO.md §9）：
//    ① 率用**慢速均值**（10 样本），不是单样本 EMA —— 输入抖动不进 T；
//    ② **减去标准差**：抖得越厉害，T 越小（排得越早）⇒ 抖动被"提前量"吸收，屏上间距恒定；
//    ③ **没有 floor 概念**：不需要"下限钳制到游戏率"，因为提前量已经保证 vblank 赶得上。
//
//  窗口未满（<10 样本）时返回 0 = "还没有 T，不 pacing"（与 FSR3 一致：getAverage() 在窗口
//  未满时返回 0）。灰度可 `SetFixedInterval` 冻结 T 做对照实验。
// ============================================================================
#ifndef MGPU_RUNTIME_FLIP_METER_CADENCE_H
#define MGPU_RUNTIME_FLIP_METER_CADENCE_H

#include <array>
#include <cmath>
#include <cstddef>
#include <cstdint>

namespace mgpu::runtime {

class FlipMeterCadence {
public:
    static constexpr size_t  kWindow = 10;                    // FSR3: SimpleMovingAverage<10>
    static constexpr int64_t kMinimumInterval = 1000000;      // 1 ms（= 1000 输出/秒）
    static constexpr int64_t kMaximumInterval = 250000000;    // 250 ms（异常输入上限）
    static constexpr int64_t kMinimumArrival  = 1000000;      // 到达间隔合法范围
    static constexpr int64_t kMaximumArrival  = 250000000;
    // FSR3 默认值（ffx_framegeneration_api_types.h:67-68）
    static constexpr double  kDefaultVarianceFactor = 0.1;
    static constexpr int64_t kDefaultSafetyMargin   = 100000; // 0.1 ms

    void SetOutputsPerBatch(uint32_t k) noexcept { outputs_ = k >= 1u ? k : 1u; }
    uint32_t OutputsPerBatch() const noexcept { return outputs_; }

    // 抖动惩罚系数（FSR3 的 varianceFactor，范围 [0,1]；0 = 不减）。
    void SetVarianceFactor(double f) noexcept {
        varianceFactor_ = (f >= 0.0 && f <= 1.0) ? f : kDefaultVarianceFactor;
    }
    double VarianceFactor() const noexcept { return varianceFactor_; }

    // 安全余量（FSR3 的 safetyMarginInMs，默认 0.1 ms；上限 5 ms 防呆）。
    void SetSafetyMarginNs(int64_t ns) noexcept {
        safety_ = (ns >= 0 && ns <= 5000000) ? ns : kDefaultSafetyMargin;
    }
    int64_t SafetyMarginNs() const noexcept { return safety_; }

    // 灰度：冻结 T（0 = 不冻结）。用于 E1 实验与"常数 T"生产形态。
    void SetFixedInterval(int64_t ns) noexcept { fixed_ = ns > 0 ? ns : 0; }
    int64_t FixedInterval() const noexcept { return fixed_; }

    void Reset() noexcept {
        n_ = 0; i_ = 0; last_ = 0;
        for (auto& v : hist_) v = 0;
        // fixed_/k/varianceFactor_/safety_ 是宿主设定，跨 Reset 保留。
    }

    // ---- 到达侧 -----------------------------------------------------------
    // 每**批交付**调用一次（handover 时刻，同一时基）。非法的间隔被丢弃但不破坏 last_。
    void OnArrival(int64_t ns) noexcept {
        if (ns <= 0) return;
        if (last_ > 0) {
            const int64_t delta = ns - last_;
            if (delta >= kMinimumArrival && delta <= kMaximumArrival) {
                hist_[i_] = delta;
                i_ = (i_ + 1u) % kWindow;
                if (n_ < kWindow) ++n_;
            }
        }
        last_ = ns;
    }

    uint32_t Samples() const noexcept { return n_; }

    double Mean() const noexcept {
        if (n_ == 0) return 0.0;
        double sum = 0.0;
        for (uint32_t j = 0; j < n_; ++j) sum += double(hist_[j]);
        return sum / double(n_);
    }

    // FSR3 的 getVariance() 实际返回 **标准差**（内部 sqrt）。
    double StdDev() const noexcept {
        if (n_ == 0) return 0.0;
        const double mean = Mean();
        double acc = 0.0;
        for (uint32_t j = 0; j < n_; ++j) {
            const double d = double(hist_[j]) - mean;
            acc += d * d;
        }
        return std::sqrt(acc / double(n_));
    }

    // ---- 每输出间隔 -------------------------------------------------------
    // 0 = 还没有（窗口未满 / 无到达样本）⇒ 不 pacing，直接放行（与 FSR3 一致）。
    int64_t Interval() const noexcept {
        if (fixed_ > 0) return fixed_;
        if (n_ < kWindow) return 0;
        const double per = Mean() / double(outputs_);
        const double t = per - varianceFactor_ * StdDev() - double(safety_);
        if (t < double(kMinimumInterval)) return kMinimumInterval;
        if (t > double(kMaximumInterval)) return kMaximumInterval;
        return int64_t(t);
    }

private:
    std::array<int64_t, kWindow> hist_{};
    uint32_t n_{}, i_{};
    int64_t  last_{};
    int64_t  fixed_{};
    int64_t  safety_{kDefaultSafetyMargin};
    double   varianceFactor_{kDefaultVarianceFactor};
    uint32_t outputs_{2};
};

}  // namespace mgpu::runtime

#endif  // MGPU_RUNTIME_FLIP_METER_CADENCE_H
