// ============================================================================
//  mgpu_xessmfg / tests / test_batch_scheduler.cpp
//
//  25_CONSUMER_SCHEDULE 的可执行规范：批调度（gate / D / starve）在
//  “波动输入 + 固定倍率 + VRR”下的性质。纯逻辑，Linux 可跑。
// ============================================================================
#include <cstdio>
#include <cmath>
#include <cstdint>
#include <vector>

#include "mgpu/runtime/batch_scheduler.h"

using namespace mgpu::fg;

static int g_fail = 0, g_pass = 0;
#define CHECK(c) do { if (c) { ++g_pass; } else { ++g_fail; \
    std::printf("FAIL %s:%d  %s\n", __FILE__, __LINE__, #c); } } while (0)

namespace {

struct Result {
    std::vector<double> present_ms;
    std::vector<double> D_ms;
    int starve = 0;
};

// arrivals_ms: 每个输入帧的到达时刻（ms）。按 1ms 步进驱动调度器。
Result run(const std::vector<double>& arrivals_ms, uint32_t k, double ema_ms,
           BatchSchedulerConfig cfg = BatchSchedulerConfig{}) {
    BatchScheduler s(cfg);
    Result r;
    size_t ai = 0;
    double last_arrival = 0.0;
    double raw_w = 0.0;
    bool   pending = false;   // 队列里的批：present 前一直“准备好了”
    double pending_raw = 0.0;
    s.reset(0);
    s.set_k(k);
    const double end_ms = arrivals_ms.back() + 200.0;
    for (uint64_t now_us = 0; now_us < static_cast<uint64_t>(end_ms * 1000.0);
         now_us += 1000ull) {
        const double now_ms = static_cast<double>(now_us) / 1000.0;
        while (ai < arrivals_ms.size() && arrivals_ms[ai] <= now_ms) {
            if (ai > 0) { raw_w = arrivals_ms[ai] - last_arrival; }
            last_arrival = arrivals_ms[ai];
            pending = true;
            pending_raw = raw_w;
            ++ai;
        }
        BatchInput in;
        in.now_us       = now_us;
        in.frame_ready  = pending;
        in.input_ema_ms = ema_ms;
        in.raw_w_ms     = pending ? pending_raw : 0.0;
        in.k            = k;
        const BatchDecision d = s.step(in);
        if (d.starve) { ++r.starve; }
        if (d.present) {
            r.present_ms.push_back(now_ms);
            r.D_ms.push_back(d.frame_render_ms);
            s.on_present(now_us, d.frame_render_ms);
            pending = false;           // 批已出队
        }
        if (ai >= arrivals_ms.size() && !pending && now_ms > arrivals_ms.back() + 100.0) {
            break;
        }
    }
    return r;
}

std::vector<double> constant_arrivals(double period_ms, int n) {
    std::vector<double> a;
    double t = 0.0;
    for (int i = 0; i < n; ++i) { a.push_back(t); t += period_ms; }
    return a;
}

void test_constant_40x3() {
    const auto a = constant_arrivals(25.0, 100);   // 40fps, k=3 -> 120
    const Result r = run(a, 3u, 25.0);
    CHECK(r.present_ms.size() >= 80);
    double lo = 1e9, hi = 0.0, sum = 0.0;
    for (size_t i = 1; i < r.present_ms.size(); ++i) {
        const double d = r.present_ms[i] - r.present_ms[i - 1];
        if (d < lo) lo = d;
        if (d > hi) hi = d;
        sum += d;
    }
    const double mean = sum / static_cast<double>(r.present_ms.size() - 1);
    CHECK(mean > 24.0 && mean < 26.0);
    CHECK(hi - lo < 3.0);
    for (double d : r.D_ms) { CHECK(d > 24.0 && d < 26.0); }
    const double out_hz = 3.0 * 1000.0 / mean;
    CHECK(out_hz > 115.0 && out_hz < 125.0);
}

void test_oversupply_capped() {
    const auto a = constant_arrivals(10.0, 100);   // 100fps 输入，k=2
    const Result r = run(a, 2u, 10.0);
    CHECK(r.present_ms.size() >= 50);
    double sum = 0.0;
    for (size_t i = 1; i < r.present_ms.size(); ++i) {
        sum += r.present_ms[i] - r.present_ms[i - 1];
    }
    const double mean = sum / static_cast<double>(r.present_ms.size() - 1);
    CHECK(mean > 16.0 && mean < 17.5);      // k/Cmax = 16.67ms
    const double out_hz = 2.0 * 1000.0 / mean;
    CHECK(out_hz <= 121.0);
}

void test_jitter_follows_input() {
    // 25.6±0.5ms（≈39fps）：k=3 的批窗口 ≥ k/Cmax=25ms，全部可被 VRR 吸收。
    std::vector<double> a;
    double t = 0.0;
    for (int i = 0; i < 120; ++i) {
        a.push_back(t);
        t += (i % 2 == 0) ? 25.1 : 26.1;
    }
    const Result r = run(a, 3u, 25.6);
    CHECK(r.present_ms.size() >= 80);
    for (size_t i = 1; i < r.present_ms.size(); ++i) {
        const double d = r.present_ms[i] - r.present_ms[i - 1];
        CHECK(d > 23.5 && d < 27.5);        // 跟随输入（1ms 步进分辨率）
    }
    for (double d : r.D_ms) {
        CHECK(d >= 24.9 && d <= 62.6);      // k/Cmax=25 .. k/Cmin=62.5
    }
}

void test_burst_no_faster_than_gate() {
    std::vector<double> a = {0.0, 5.0, 8.0, 25.0, 50.0, 75.0, 100.0};
    const Result r = run(a, 3u, 25.0);
    for (size_t i = 1; i < r.present_ms.size(); ++i) {
        CHECK(r.present_ms[i] - r.present_ms[i - 1] >= 24.0);   // 1ms 步进容差
    }
}

void test_starve() {
    BatchScheduler s; s.reset(0); s.set_k(3u);
    BatchInput in; in.now_us = 0; in.frame_ready = false; in.input_ema_ms = 25.0; in.k = 3u;
    BatchDecision d = s.step(in);
    CHECK(!d.present);
    in.now_us = 30000;
    d = s.step(in);
    CHECK(d.starve);        // gate 已过仍无帧 -> 跳过（VRR 保持上一帧）
}

void test_grid_slack_prevents_vblank_miss() {
    BatchScheduler s; s.reset(0); s.set_k(3u);
    BatchInput in; in.input_ema_ms = 25.0; in.k = 3u; in.frame_ready = true;
    in.now_us = 1000;   // 起始批
    BatchDecision d = s.step(in);
    CHECK(d.present);
    s.on_present(in.now_us, d.frame_render_ms);
    // 下一个输入早到 4ms（gate=26000us）：无网格容差 -> 等到下一拍；
    in.now_us = 22000;
    d = s.step(in);
    CHECK(!d.present && d.wait_until_us != 0u);
    // 同一个时刻带 vblank 网格容差 -> 允许提前呈现，避免整拍 8.33ms 空洞。
    in.grid_ms = 8.33;
    d = s.step(in);
    CHECK(d.present);
}

void test_k_change_resets_gate() {
    BatchScheduler s; s.reset(0); s.set_k(2u);
    BatchScheduler s2 = s;
    s2.set_k(4u);
    CHECK(s2.last_D_ms() > s.last_D_ms());   // 4x 标称下限更大（33.3ms）
}

}  // namespace

int main() {
    test_constant_40x3();
    test_oversupply_capped();
    test_jitter_follows_input();
    test_burst_no_faster_than_gate();
    test_starve();
    test_grid_slack_prevents_vblank_miss();
    test_k_change_resets_gate();
    std::printf("test_batch_scheduler: %d passed, %d failed\n", g_pass, g_fail);
    return g_fail == 0 ? 0 : 1;
}

