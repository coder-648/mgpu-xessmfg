// ============================================================================
//  tests/dynamic_frame_stats/sim.cpp - host-side proof for
//  dynamic_frame/include/mgpu_output_stats.h
//
//  每个序列的期望值都是手算的，特别是下面这条容易搞错的事实：
//
//    交替 1,2,1,2 vblank  ->  q == 0，但肉眼是顿挫
//
//  这正是为什么 q 不能单独作为"均匀"的验收量：还要看整数间距分布（HoldCount）、
//  交替次数（Alternatives）和最长同间距游程（LongestRun）。
//  Build+run: tests/dynamic_frame_stats/run.sh
// ============================================================================
#include "mgpu_output_stats.h"

#include <cmath>
#include <cstdio>
#include <vector>

using namespace mgpu_stats;

static int g_fail = 0;
static int g_checks = 0;

static void check(bool ok, const char* what)
{
    ++g_checks;
    if (!ok) { ++g_fail; std::printf("[FAIL] %s\n", what); }
    else     { std::printf("[ ok ] %s\n", what); }
}

static bool near(double a, double b, double eps = 1e-6)
{
    return std::fabs(a - b) <= eps;
}

// `spacing` 是每个批次的显示间距（vblank），refreshes 取四舍五入。
static OutputCadence build(const std::vector<double>& spacing)
{
    OutputCadence c;
    for (double s : spacing) {
        int r = static_cast<int>(s + 0.5);
        c.Add({s, r});
    }
    return c;
}

int main()
{
    std::printf("=== output_stats: perfect cadence (1 vblank per batch) ===\n");
    {
        OutputCadence c = build({1, 1, 1, 1, 1, 1, 1, 1});
        check(c.Count() == 8, "8 samples accepted");
        check(near(c.Mean(), 1.0), "mean = 1 vblank");
        check(near(c.Cv(), 0.0), "CV = 0 (perfectly even)");
        check(near(c.QMeasured(), 0.0), "q_meas = 0");
        check(c.HoldCount(1) == 8, "every batch held exactly 1 vblank");
        check(c.LongestRun() == 8, "longest identical run = 8");
        check(c.Alternatives() == 0, "no alternation");
        check(c.BudgetError(8) == 0, "budget: 8 refreshes for 8 vblanks");
    }

    std::printf("\n=== output_stats: 1.5 vblank batches (fractional, q != 0) ===\n");
    {
        OutputCadence c = build({1.5, 1.5, 1.5, 1.5});
        check(near(c.Mean(), 1.5), "mean = 1.5 vblank");
        // 每个样本与最近整数（2）差 0.5 -> 4*0.5 / 6 = 1/3
        check(near(c.QMeasured(), 1.0 / 3.0, 1e-9), "q_meas = 1/3");
        check(c.HoldCount(2) == 4, "all rounded to 2 vblanks");
        check(near(c.Cv(), 0.0), "CV = 0: constant fractional spacing is not jitter");
        check(c.Alternatives() == 0, "no alternation");
    }

    std::printf("\n=== output_stats: 1,2,1,2 alternation (q == 0 but judders) ===\n");
    {
        OutputCadence c = build({1, 2, 1, 2});
        check(near(c.Mean(), 1.5), "mean = 1.5 vblank");
        check(near(c.QMeasured(), 0.0),
              "q_meas = 0 -- every spacing is an integer, so q cannot see this");
        check(c.HoldCount(1) == 2 && c.HoldCount(2) == 2, "half the batches held 1, half 2");
        check(c.LongestRun() == 1, "longest identical run = 1 (never two in a row)");
        check(c.Alternatives() == 3, "3 alternations over 4 batches");
        check(near(c.Cv(), 0.3849001794597505, 1e-9), "CV = 0.3849");
    }

    std::printf("\n=== output_stats: 1,3,1,3 alternation (same mean, twice the CV) ===\n");
    {
        OutputCadence c = build({1, 3, 1, 3});
        check(near(c.Mean(), 2.0), "mean = 2 vblank");
        check(near(c.QMeasured(), 0.0), "q_meas = 0");
        check(c.Alternatives() == 3, "3 alternations");
        check(near(c.Cv(), 0.5773502691896258, 1e-9), "CV = 0.5774");
    }

    std::printf("\n=== output_stats: display-side short batches and budget ===\n");
    {
        OutputCadence c = build({3, 3, 2, 3, 4});
        check(c.ShortBatches(3.0) == 1, "one batch shorter than the 3-vblank target");
        check(c.Refreshes() == 15, "refreshes summed = 15");
        check(c.BudgetError(15) == 0, "15 refreshes for a 15-vblank window");
        check(c.BudgetError(14) == 1, "one extra refresh vs a 14-vblank window (duplicate)");
        check(c.BudgetError(16) == -1, "one refresh unaccounted vs 16 (gap)");
    }

    std::printf("\n=== output_stats: batch completeness ===\n");
    {
        OutputCadence c;
        c.NoteEmitted(3, 4);
        c.NoteEmitted(4, 4);
        check(c.EmittedActual() == 7 && c.EmittedExpected() == 8, "7 of 8 frames emitted");
        check(c.EmittedMiss() == 1, "one frame the multiplier asked for never appeared");
        c.Reset();
        check(c.EmittedMiss() == 0, "reset clears the emitted counters");
    }

    std::printf("\n=== output_stats: input hygiene ===\n");
    {
        OutputCadence c;
        c.Add({0.0, 0});      // ignored
        c.Add({-1.0, 0});     // ignored
        check(c.Count() == 0, "non-positive spacings are ignored");
        c.Add({2.0, 2});
        check(c.Count() == 1 && near(c.Mean(), 2.0), "a single sample is accepted");
        check(near(c.Std(), 0.0) && near(c.Cv(), 0.0), "CV of one sample is 0, not NaN");
        for (int i = 0; i < kMaxSamples + 3; ++i) { c.Add({2.0, 2}); }
        check(c.Count() == kMaxSamples, "ring stops at kMaxSamples");
        // 1 sample before the loop + kMaxSamples+3 in it = kMaxSamples+4 attempts.
        check(c.Dropped() == 4, "and counts what it dropped");
    }

    std::printf("\n=== output_stats: predicted-q vs measured-q contract ===\n");
    // 控制律用 T 预测 q；这里验证"预测为 0"的两种形态在测量上如何区分：
    //   常量整数倍率 (2,2,2,2)      -> q=0, alt=0   （真的均匀）
    //   Bresenham 交替 (1,2,1,2)    -> q=0, alt>0   （几何平均对，但肉眼顿挫）
    {
        OutputCadence konstant = build({2, 2, 2, 2});
        OutputCadence bresenham = build({1, 2, 1, 2});
        check(near(konstant.QMeasured(), 0.0) && near(bresenham.QMeasured(), 0.0),
              "both report q_meas = 0");
        check(konstant.Alternatives() == 0 && bresenham.Alternatives() > 0,
              "only Alternatives() separates them");
    }

    std::printf("\n%d checks, %d failure(s)\n", g_checks, g_fail);
    return g_fail == 0 ? 0 : 1;
}
