// ============================================================================
//  mgpu_xessmfg / core / decide.h
//
//  **唯一决策式**：k 只依赖 w（每输入帧 GPU 工作 ms），C / vblank 是常数。
//       k = clamp( ceil(out_min * C * w / 1000), kmin, kmax )
//  纯函数、无全局、可在 Linux 单测（对应旧仓 tests/df_cap/check_gear 的真编译校验）。
// ============================================================================
#pragma once
#include <cmath>
#include <algorithm>
#include "contract.h"

namespace mgpu::fg {

// 一档能容纳的输入间隔（ms）：k * vblank / out_min（打印/诊断用）。
inline double k_budget_ms(uint32_t k, double vblank_ms, double out_min) {
    if (k < 1u || !(vblank_ms > 0.0)) return 0.0;
    double budget = static_cast<double>(k) * vblank_ms;
    if (out_min > 0.01) budget /= out_min;
    return budget;
}

// 唯一档位公式。非法输入退化为 kmin。
inline uint32_t k_from_w(double w_ms, double c_hz, double out_min,
                         uint32_t kmin = kKMin, uint32_t kmax = kKMaxDefault) {
    if (kmin < kKMin) kmin = kKMin;
    if (kmax < kmin) kmax = kmin;
    if (!(w_ms > 0.0) || !(c_hz > 1.0) || !(out_min > 0.01)) return kmin;
    const double k = std::ceil(out_min * c_hz * w_ms / 1000.0);
    if (!(k > 0.0)) return kmin;
    uint32_t kk = static_cast<uint32_t>(k);
    kk = std::clamp(kk, kmin, kmax);
    return kk;
}

// ----------------------------------------------------------------------------
// 档位迟滞：**能力区间**（原版 040_cadence 的做法，唯一需要的"区间值"）
//
// 生产者每秒发布 DfSync::cap：
//     lo = 1e6/period_p50（交付率）、hi = 1e6/busy_p50（忙时反推上界）
// 翻译成档位区间：
//     k_lo = round(C/hi)   连乐观能力都只够这一档
//     k_hi = round(C/lo)   悲观能力也能喂满这一档
// 当前 k 落在 [k_lo, k_hi] 内就**保持不动**（迟滞就在区间本身，不需要 band 参数）；
// 区间塌缩成单点时才精确跟随。
// ----------------------------------------------------------------------------
inline void k_cap_band(double c_hz, uint32_t kmin, uint32_t kmax,
                       double lo_hz, double hi_hz,
                       uint32_t& out_lo, uint32_t& out_hi, bool& out_valid) {
    out_valid = (c_hz > 1.0) && (lo_hz > 1.0) && (hi_hz > 1.0);
    out_lo = kmin; out_hi = kmax;
    if (!out_valid) { return; }
    long klo = std::lround(c_hz / hi_hz);
    long khi = std::lround(c_hz / lo_hz);
    if (khi < klo) { const long t = klo; klo = khi; khi = t; }
    out_lo = static_cast<uint32_t>(std::clamp<long>(klo, kmin, kmax));
    out_hi = static_cast<uint32_t>(std::clamp<long>(khi, kmin, kmax));
}

// 带迟滞的决策：区间内保持，否则按 w 重算。
inline uint32_t k_decide(double w_ms, double c_hz, double out_min,
                         uint32_t kmin, uint32_t kmax, uint32_t k_cur,
                         double lo_hz = 0.0, double hi_hz = 0.0) {
    uint32_t klo = 0, khi = 0; bool valid = false;
    k_cap_band(c_hz, kmin, kmax, lo_hz, hi_hz, klo, khi, valid);
    if (valid && k_cur >= klo && k_cur <= khi) { return k_cur; }
    return k_from_w(w_ms, c_hz, out_min, kmin, kmax);
}

}  // namespace mgpu::fg
