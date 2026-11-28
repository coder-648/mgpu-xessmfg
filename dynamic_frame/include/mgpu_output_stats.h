// ============================================================================
//  dynamic_frame/include/mgpu_output_stats.h
//
//  输出节奏的度量原语（纯计算，无 OS 依赖）。
//
//  为什么需要它：`presents`/`vblanks` 只是每窗口的聚合数，无法回答"输出是不是
//  均匀地落在显示器上"。均匀性是一个**分布**问题，必须看每个输出批次之间的
//  显示间距序列。本文件只做数学：喂进一串间距（单位：vblank），给出可比较的
//  标量。
//
//  一条重要的语义边界：MFG 下一次 Present 会产生 k 张输出帧，DXGI 只认**一次**
//  Present。所以进程内能测到的是**批次锚点**的显示间距（SyncRefreshCount /
//  SyncQPCTime 的差），批次内部 k 张的间距是 XeFG 的内部 pacer，进程内不可见
//  （只能在离线用采集卡/PresentMon 验证）。因此本文件的样本单位是"批次"。
//
//  为什么不能只看 q：交替 1,2,1,2 vblank 的序列 q == 0（每个间距都是整数），但
//  肉眼是明显的顿挫。所以还要看整数间距的分布、交替频率和最长同间距游程。
// ============================================================================
#pragma once

#include <cstdint>

namespace mgpu_stats {

inline constexpr int kMaxSamples = 512;   // one report window is ~40..120 batches

// 显示间距的一个样本。`vb` = 间距 / 刷新周期（连续量，来自 QPC 差，能揭示漂移）；
// `refreshes` = SyncRefreshCount 的差（整数，来自 DXGI，能揭示"这一批次占了几个刷新"）。
struct Sample
{
    double vb = 0.0;
    int    refreshes = 0;
};

// 一个窗口的间距序列及其标量统计。
class OutputCadence
{
public:
    void Reset()
    {
        n_ = 0;
        dropped_ = 0;
        sum_ = 0.0;
        sum2_ = 0.0;
        refreshes_ = 0;
        emitted_actual_ = 0;
        emitted_expected_ = 0;
    }

    // 非正间距（重锚、统计失败、第一个样本）直接忽略，不计入任何统计。
    void Add(const Sample& s)
    {
        if (!(s.vb > 0.0)) { return; }
        if (n_ >= kMaxSamples) { ++dropped_; return; }
        vb_[n_] = s.vb;
        rv_[n_] = s.refreshes;
        sum_ += s.vb;
        sum2_ += s.vb * s.vb;
        refreshes_ += s.refreshes;
        ++n_;
    }

    int    Count()        const { return n_; }
    int    Dropped()      const { return dropped_; }
    double Mean()         const { return (n_ > 0) ? sum_ / static_cast<double>(n_) : 0.0; }
    int    Refreshes()    const { return refreshes_; }

    // 样本标准差（n-1）。均匀输出时为 0。
    double Std() const
    {
        if (n_ < 2) { return 0.0; }
        const double m = Mean();
        const double var = (sum2_ - static_cast<double>(n_) * m * m) /
                           static_cast<double>(n_ - 1);
        return (var > 0.0) ? Sqrt(var) : 0.0;
    }

    // 变异系数 = Std / Mean。跨输入速率可比较的"均匀度"标量：0 = 完美。
    double Cv() const
    {
        const double m = Mean();
        return (m > 1e-9) ? Std() / m : 0.0;
    }

    // 实测 q：长保持率。每个样本"多出来的非整数刷新"占比。
    //   q = sum|s - round(s)| / sum(s)
    // 与 DYNAMIC_CADENCE §12.1 的 q 定义同构，但这里是**测出来的**，不是用 T 算的。
    // 注意：整数交替序列（1,2,1,2）的 q 也是 0 —— 必须配合 Alternatives() 一起看。
    double QMeasured() const
    {
        double extra = 0.0;
        for (int i = 0; i < n_; ++i) {
            const double r = static_cast<double>(RoundInt(vb_[i]));
            const double d = vb_[i] - r;
            extra += (d >= 0.0) ? d : -d;
        }
        return (sum_ > 1e-9) ? extra / sum_ : 0.0;
    }

    // 整数间距直方图：下游按 vblank 数报告 "1x=…, 2x=…, 3x=…"。
    // 对 MFG 的批次，期望值就是 k*m（m=1 时等于 k）。
    int HoldCount(int vblank) const
    {
        int c = 0;
        for (int i = 0; i < n_; ++i) { if (RoundInt(vb_[i]) == vblank) { ++c; } }
        return c;
    }

    // 最长"同整数间距"游程：稳定的固定倍率这里是整窗口，pacer 抖动时变小。
    int LongestRun() const
    {
        int best = 0, run = 0, prev = -(1 << 30);
        for (int i = 0; i < n_; ++i) {
            const int v = RoundInt(vb_[i]);
            run = (v == prev) ? run + 1 : 1;
            prev = v;
            if (run > best) { best = run; }
        }
        return best;
    }

    // 交替次数：相邻样本的整数间距发生变化的次数。1,2,1,2 的 4 个样本 = 3 次交替。
    // 这是 q 抓不到的"Bresenham 顿挫"的直接度量（每秒交替率 = Alternatives()/窗口秒数）。
    int Alternatives() const
    {
        int a = 0;
        for (int i = 1; i < n_; ++i) {
            if (RoundInt(vb_[i]) != RoundInt(vb_[i - 1])) { ++a; }
        }
        return a;
    }

    // 目标间距下"少了一整个 vblank"的批次（显示侧的丢刷新，肉眼是跳一下）。
    // `target_vb` 是本窗期望间距（MFG 批次通常 = k*m）。
    int ShortBatches(double target_vb) const
    {
        int c = 0;
        const int t = RoundInt(target_vb);
        for (int i = 0; i < n_; ++i) { if (RoundInt(vb_[i]) < t) { ++c; } }
        return c;
    }

    // 预算守恒：本窗这些批次一共占了多少刷新，与给定时长内应有的刷新数比较。
    // 返回值 > 0 表示有刷新被重复显示（duplicate），< 0 表示有刷新空着（gap）。
    int BudgetError(int window_vblanks) const { return refreshes_ - window_vblanks; }

    // 逐样本访问（trace 落盘、离线分析用）。
    double VbAt(int i) const { return (i >= 0 && i < n_) ? vb_[i] : 0.0; }
    int    RefreshesAt(int i) const { return (i >= 0 && i < n_) ? rv_[i] : 0; }

    // 批次完整性：本窗应发 emitted_expected 张、实发 emitted_actual 张。
    void NoteEmitted(int actual, int expected)
    {
        emitted_actual_ += actual;
        emitted_expected_ += expected;
    }
    int EmittedActual()   const { return emitted_actual_; }
    int EmittedExpected() const { return emitted_expected_; }
    // 少发的张数（XeFG 没收下这次倍率 / 模型上限 / tag 被拒）。
    int EmittedMiss() const
    {
        const int d = emitted_expected_ - emitted_actual_;
        return (d > 0) ? d : 0;
    }

private:
    static int RoundInt(double v) { return static_cast<int>(v + 0.5); }
    // 独立的 sqrt，避免这个纯头文件依赖 <cmath> 的编译选项差异。
    static double Sqrt(double v)
    {
        if (v <= 0.0) { return 0.0; }
        double x = v;
        for (int i = 0; i < 24; ++i) { x = 0.5 * (x + v / x); }
        return x;
    }

    double vb_[kMaxSamples]{};
    int    rv_[kMaxSamples]{};
    int    n_ = 0;
    int    dropped_ = 0;
    double sum_ = 0.0;
    double sum2_ = 0.0;
    int    refreshes_ = 0;
    int    emitted_actual_ = 0;
    int    emitted_expected_ = 0;
};

} // namespace mgpu_stats
