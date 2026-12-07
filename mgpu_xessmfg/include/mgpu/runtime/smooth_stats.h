// ============================================================================
//  mgpu_xessmfg / runtime / smooth_stats.h
//
//  **平滑度量化**（唯一口径）：喂「呈现时刻」，按窗口算呈现间隔的统计量。
//
//  为什么不用平均帧率：平均 60fps 也可能是"30+90"交替，肉眼明显顿挫。
//  真正对应观感的是**间隔的尾部**与**相对目标节拍的偏离**：
//
//      n       窗口内间隔样本数
//      mean    平均间隔 (ms)
//      p50     中位间隔 (ms) —— 稳态节奏
//      p99     p99 间隔 (ms) —— 抖动尾部（"顿一下"就出现在这里）
//      max     最大间隔 (ms)
//      jitter  间隔标准差 (ms)
//      cv      jitter / mean（变异系数，跨帧率可比；<0.05 很平滑）
//      hit     间隔 > target*1.5 的个数 —— 肉眼可见的顿挫次数
//      score   p99 / p50（<1.15 已很平滑；>1.5 明显不平滑）
//
//  纯 C++、无平台依赖，可在 Linux 单测（tests/test_p2_infra.cpp）。
// ============================================================================
#pragma once
#include <algorithm>
#include <cmath>
#include <cstdint>

namespace mgpu::runtime {

class SmoothStats {
public:
    struct Snap {
        uint32_t n      = 0;
        double   mean   = 0.0;
        double   p50    = 0.0;
        double   p99    = 0.0;
        double   max    = 0.0;
        double   jitter = 0.0;
        double   cv     = 0.0;
        double   score  = 0.0;
        double   ref    = 0.0;   // hit 判定用的参照间隔（外部 target 或窗口 p50）
        uint32_t hit    = 0;
    };

    // 记录一次呈现时刻（ms，单调）。调用方应只在真正 Present 成功后调用。
    void on_present(double t_ms) {
        t_[static_cast<size_t>(i_)] = t_ms;
        i_ = (i_ + 1u) % kN;
        if (n_ < kN) { ++n_; }
    }

    uint32_t pending() const { return n_; }

    // 取走并清空窗口。target_ms = 参照间隔；**<=0.1 时用窗口内的 p50 自参照**
    // （消费者每输入帧 Present 一次，绝对目标应由实测节奏决定，而不是 1/(hz*k)）。
    Snap take(double target_ms) {
        Snap s{};
        if (n_ < 2u) { n_ = 0u; i_ = 0u; return s; }
        // 展开成时间序，同时算出间隔。
        // 注意：环**未满**时最旧元素在 0 号位；只有写满后 i_ 才指向最旧。
        const uint32_t start = (n_ < kN) ? 0u : i_;
        double iv[kN];
        uint32_t m = 0;
        double prev = 0.0;
        bool   has = false;
        for (uint32_t x = 0; x < n_; ++x) {
            const double v = t_[(start + x) % kN];
            if (has && v > prev) { iv[m++] = v - prev; }
            prev = v;
            has = true;
        }
        n_ = 0u;
        i_ = 0u;
        if (m == 0u) { return s; }

        double sum = 0.0;
        for (uint32_t x = 0; x < m; ++x) { sum += iv[x]; }
        s.n    = m;
        s.mean = sum / static_cast<double>(m);

        double var = 0.0;
        for (uint32_t x = 0; x < m; ++x) {
            const double d = iv[x] - s.mean;
            var += d * d;
        }
        s.jitter = (m > 1u) ? std::sqrt(var / static_cast<double>(m - 1u)) : 0.0;
        s.cv     = (s.mean > 1e-9) ? (s.jitter / s.mean) : 0.0;

        std::sort(iv, iv + m);
        // 偶数个样本取中间两个的均值（标准中位数），否则 8/25 交替会被算成 25
        s.p50 = ((m & 1u) != 0u) ? iv[m / 2u]
                                 : (0.5 * (iv[m / 2u - 1u] + iv[m / 2u]));
        s.max = iv[m - 1u];
        const double pi = std::floor(0.99 * static_cast<double>(m - 1u) + 0.5);
        uint32_t ip = static_cast<uint32_t>(pi < 0.0 ? 0.0 : pi);
        if (ip >= m) { ip = m - 1u; }
        s.p99   = iv[ip];
        s.score = (s.p50 > 1e-9) ? (s.p99 / s.p50) : 0.0;

        if (target_ms > 0.1) {
            s.ref = target_ms;
        } else {
            s.ref = s.p50;   // 自参照：只有明显偏离自身节奏的间隔才算“顿挫”
        }
        if (s.ref > 0.1) {
            const double lim = s.ref * 1.5;
            for (uint32_t x = 0; x < m; ++x) {
                if (iv[x] > lim) { ++s.hit; }
            }
        }
        return s;
    }

private:
    static constexpr uint32_t kN = 256;   // ≈7s @37fps / ≈4s @60fps
    double   t_[kN]{};
    uint32_t n_ = 0u;
    uint32_t i_ = 0u;
};

}  // namespace mgpu::runtime
