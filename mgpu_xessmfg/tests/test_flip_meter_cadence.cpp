// ============================================================================
//  tests/test_flip_meter_cadence.cpp — 软件级 flip meter 的率估计器纯核单测
//
//  对应 FSR3 `interpolationThread`：
//      T = mean₁₀(批间隔)/k − varianceFactor·stddev(批间隔) − safetyMargin
//  见 docs/design/ROUTE_A_FLIPMETER_ALGO.md §9。纯核（无平台依赖），Linux 直接跑。
// ============================================================================
#include <cmath>
#include <cstdint>
#include <cstdio>

#include "mgpu/runtime/flip_meter_cadence.h"

static int g_fail = 0, g_pass = 0;
#define CHECK(c) do { if (c) { ++g_pass; } else { ++g_fail; std::printf("FAIL %s:%d  %s\n", __FILE__, __LINE__, #c); } } while (0)

namespace {

using mgpu::runtime::FlipMeterCadence;

constexpr int64_t kMs = 1000000;

// 窗口未满前不 pacing（FSR3 的 getAverage() 在窗口未满时返回 0）。
void test_warmup() {
    FlipMeterCadence c;
    c.SetOutputsPerBatch(3);
    for (int i = 1; i <= 10; ++i) c.OnArrival(int64_t(i) * 27 * kMs);   // 10 次到达 = 9 个间隔
    CHECK(c.Samples() == 9);
    CHECK(c.Interval() == 0);
    c.OnArrival(11 * 27 * kMs);                                        // 第 10 个间隔 ⇒ 窗口满
    CHECK(c.Samples() == 10);
    CHECK(c.Interval() > 0);
}

// 稳态无抖动：T = 批间隔/k − safety（stddev = 0）。
void test_steady_rate() {
    FlipMeterCadence c;
    c.SetOutputsPerBatch(3);
    c.SetVarianceFactor(0.1);
    c.SetSafetyMarginNs(100000);           // 0.1 ms
    for (int i = 0; i <= 12; ++i) c.OnArrival(int64_t(i) * 27 * kMs);
    const int64_t t = c.Interval();
    // 27/3 = 9ms；减 0.1ms 安全余量 ⇒ 8.9ms
    CHECK(t >= 8800000 && t <= 8950000);
    CHECK(c.Mean() >= 26999000.0 && c.Mean() <= 27001000.0);
    CHECK(c.StdDev() < 1000.0);
}

// FSR3 的核心技巧：抖动越大，T 越小（提前量越大）。
void test_variance_shortens_interval() {
    FlipMeterCadence calm;
    calm.SetOutputsPerBatch(3);
    calm.SetSafetyMarginNs(0);             // 只看方差项
    FlipMeterCadence noisy;
    noisy.SetOutputsPerBatch(3);
    noisy.SetSafetyMarginNs(0);

    // 同样的均值 27ms；noisy 有 ±6ms 摆动。
    const int64_t calmBatch[12] = { 27, 27, 27, 27, 27, 27, 27, 27, 27, 27, 27, 27 };
    const int64_t noisyBatch[12] = { 21, 33, 21, 33, 21, 33, 21, 33, 21, 33, 21, 33 };
    int64_t t = 0;
    for (int i = 0; i < 12; ++i) { t += calmBatch[i] * kMs; calm.OnArrival(t); }
    t = 0;
    for (int i = 0; i < 12; ++i) { t += noisyBatch[i] * kMs; noisy.OnArrival(t); }

    CHECK(calm.Interval() == 9000000);            // 27/3，无惩罚
    CHECK(noisy.Interval() < calm.Interval());    // 抖动 ⇒ 提前
    // stddev = 6ms ⇒ 27/3 − 0.1*6ms = 9 − 0.6 = 8.4ms
    CHECK(noisy.Interval() >= 8300000 && noisy.Interval() <= 8500000);
}

// varianceFactor = 0 ⇒ 不减（纯均值）。
void test_variance_factor_zero() {
    FlipMeterCadence c;
    c.SetOutputsPerBatch(2);
    c.SetVarianceFactor(0.0);
    c.SetSafetyMarginNs(0);
    int64_t t = 0;
    const int64_t batches[12] = { 10, 30, 10, 30, 10, 30, 10, 30, 10, 30, 10, 30 };
    for (int i = 0; i < 12; ++i) { t += batches[i] * kMs; c.OnArrival(t); }
    CHECK(c.Interval() == 10000000);              // 20/2
}

// 到达间隔非法（过小）被丢弃，但锚点前移（下一个间隔重新合法）。
void test_rejects_bad_arrival() {
    FlipMeterCadence c;
    c.SetOutputsPerBatch(2);
    c.OnArrival(100 * kMs);
    c.OnArrival(100 * kMs + 150000);              // 0.15ms < 1ms ⇒ 丢弃（锚点前移到这张）
    CHECK(c.Samples() == 0);
    c.OnArrival(130 * kMs + 150000);              // 30ms ⇒ 合法
    CHECK(c.Samples() == 1);
    CHECK(c.Mean() > 29900000.0 && c.Mean() < 30100000.0);
}

// 冻结 T（灰度/生产形态）：绕过一切学习。
void test_fixed_interval() {
    FlipMeterCadence c;
    c.SetOutputsPerBatch(3);
    c.SetFixedInterval(9123456);
    CHECK(c.Interval() == 9123456);
    c.OnArrival(10 * kMs);
    c.OnArrival(40 * kMs);
    CHECK(c.Interval() == 9123456);
    c.Reset();
    CHECK(c.Interval() == 9123456);               // 宿主设定跨 Reset 保留
}

// 下限/上限钳制。
void test_clamp() {
    FlipMeterCadence c;
    c.SetOutputsPerBatch(9);
    c.SetSafetyMarginNs(5000000);
    int64_t t = 0;
    for (int i = 0; i < 12; ++i) { t += 9 * kMs; c.OnArrival(t); }   // 9/9 = 1ms − 5ms < 0
    CHECK(c.Interval() == FlipMeterCadence::kMinimumInterval);

    FlipMeterCadence big;
    big.SetOutputsPerBatch(1);
    int64_t u = 0;
    for (int i = 0; i < 12; ++i) { u += 249 * kMs; big.OnArrival(u); }
    CHECK(big.Interval() <= FlipMeterCadence::kMaximumInterval);
}

// k 变化（2X ↔ 3X）：T 立刻按新 k 重算。
void test_outputs_change() {
    FlipMeterCadence c;
    c.SetOutputsPerBatch(3);
    int64_t t = 0;
    for (int i = 0; i < 12; ++i) { t += 27 * kMs; c.OnArrival(t); }
    const int64_t t3 = c.Interval();
    c.SetOutputsPerBatch(2);
    const int64_t t2 = c.Interval();
    CHECK(t3 > 0 && t2 > t3);                     // 同样批间隔，k 小 ⇒ 每张更长
}

}  // namespace

int main() {
    test_warmup();
    test_steady_rate();
    test_variance_shortens_interval();
    test_variance_factor_zero();
    test_rejects_bad_arrival();
    test_fixed_interval();
    test_clamp();
    test_outputs_change();
    std::printf("%s: pass=%d fail=%d\n", g_fail ? "FAIL" : "OK", g_pass, g_fail);
    return g_fail ? 1 : 0;
}
