// ============================================================================
//  mgpu_xessmfg / runtime / flip_os_plan.h
//
//  **OptiScaler 的 flip meter 纯核**（第三条 lane 的算法层，纯核、无平台依赖、可单测）。
//
//  搬自 OptiScaler（third_party/OptiScaler-master/OptiScaler/framegen/flipmeter/）：
//    · `ConstantRatePlan.h` 的 `PlanConstantRate`   → 本文件 `PlanConstantRate`
//    · `FlipMeterFollow.h`  的 `FlipMeterFollow`    → 本文件 `FlipOsFollow`
//  与原实现的差别只有命名空间与少量注释；语义、常量、判定条件保持一致，便于逐行对照。
//
//  为什么它比 FSR3 的算法强（两条）：
//    ① `PlanConstantRate` 的 `phase` **跨批累加** ⇒ 输出是一条**绝对网格**，
//       输入批间隔怎么抖都只改变"这批出几张"，不改变网格位置（FSR3 每批重新定位 ⇒ 批间跳）；
//    ② `FlipOsFollow` **闭环到真实显示时刻**（`GetFrameStatistics().SyncQPCTime` 对 `target` 取中位），
//       每组的 offset 偏出 "usual" 多少，下一组就整体平移多少 ⇒ 消除"目标时刻 vs 屏上时刻"的系统偏差。
//       （FSR3 完全不闭环；MFG-Unlocker 的 dispoll 只统计不控制。）
// ============================================================================
#ifndef MGPU_RUNTIME_FLIP_OS_PLAN_H
#define MGPU_RUNTIME_FLIP_OS_PLAN_H

#include <algorithm>
#include <cstdint>
#include <cstdlib>

namespace mgpu::runtime {

// Output frames a fixed period apart over game frame intervals of any length, for frame generation at a constant
// frame rate. phase is how far into the next interval its first frame falls, in (0, period].
// Writes the position of each frame of this interval, in (0, 1] with 1 being the game's frame, and, when offsets
// isn't null, its time from the start of the interval. Returns how many.
// An interval with more than max frames shows only the game's frame, the frames after it restart from there.
inline uint32_t PlanConstantRate(int64_t& phase, int64_t interval, int64_t period, float* positions, uint32_t max,
                                int64_t* offsets = nullptr) noexcept
{
    if (period <= 0 || max == 0)
        return 0;

    if (phase <= 0 || phase > period)
        phase = period;

    if (interval <= 0 || phase + (int64_t) max * period <= interval)
    {
        positions[0] = 1.0f;

        if (offsets != nullptr)
            offsets[0] = interval > 0 ? interval : 0;

        phase = period;
        return 1;
    }

    uint32_t count = 0;
    int64_t tick = phase;

    for (; tick <= interval; tick += period)
    {
        if (offsets != nullptr)
            offsets[count] = tick;

        positions[count++] = (float) ((double) tick / (double) interval);
    }

    phase = tick - interval;

    return count;
}

// ---- 闭环跟随 -------------------------------------------------------------
// Where the driver puts a group of presents against where the presenter aimed it, at a constant rate.
// A group's offset is the median of (display time - target) over its held presents; the presenter shifts the next
// group by how far this one sat from the usual offset, so it continues this group's timeline.
// Without enough display times the offset comes from when the GPU was done with the group's first copy.
// Used from the presenter thread only. All times are QueryPerformanceCounter ticks.
class FlipOsFollow
{
  public:
    static constexpr uint32_t Window = 32;     // Groups the usual offset is the median of
    static constexpr uint32_t MinSamples = 4;  // Display times a group's offset needs
    static constexpr uint32_t SettledSlot = 4; // The slots before it still catch up with the group's first

    enum class Source : uint32_t
    {
        None,
        FrameStatistics,
        CopyDone,
        Usual,
    };

    struct Offset
    {
        bool valid = false;
        int64_t offset = 0; // Of the group that ended
        int64_t usual = 0;  // Median of the last groups' offsets, this one included
        uint32_t samples = 0;
        Source source = Source::None;
        uint64_t group = 0;
        int64_t shift = 0;
        int64_t firstTarget = 0;
        int64_t copyDone = 0;
    };

    void Reset() noexcept { *this = {}; }

    // Ends the group in progress and starts one, whose first present has this target
    Offset StartGroup(uint64_t group, int64_t firstTarget) noexcept
    {
        const Offset ended = End();
        _started = true;
        _group = group;
        _firstTarget = firstTarget;
        _shift = 0;
        _copyDone = 0;
        _sampleCount = 0;
        return ended;
    }

    // How much later than their targets the presents of the group in progress are sent
    void SetShift(int64_t shift) noexcept { _shift = shift; }

    // A present of the group in progress: the swapchain's count of it and its target before the shift
    void Sent(uint32_t presentCount, uint32_t slot, int64_t target) noexcept
    {
        _sent[presentCount % SentCount] = { presentCount, _group, slot, target, true };
    }

    // Frame statistics: the present with this count was displayed at syncTime
    void Displayed(uint32_t presentCount, int64_t syncTime, int64_t step) noexcept
    {
        if (presentCount == _lastDisplayed || syncTime == 0)
            return;
        _lastDisplayed = presentCount;
        const auto& sent = _sent[presentCount % SentCount];
        if (!sent.used || sent.presentCount != presentCount || sent.group != _group || sent.slot < SettledSlot ||
            _sampleCount == MaxSamples)
        {
            return;
        }
        const int64_t sample = syncTime - sent.target;
        const bool plausible = _offsets.Empty() ? sample > -step && sample < 4 * step
                                                : std::abs(sample - _shift - _offsets.Get()) <= 2 * step;
        if (plausible)
            _samples[_sampleCount++] = sample;
    }

    // The GPU is done with the copy of the first frame of the group in progress
    void CopyDone(int64_t time) noexcept { _copyDone = time; }

    uint64_t Group() const noexcept { return _group; }

  private:
    static constexpr uint32_t SentCount = 64;
    static constexpr uint32_t MaxSamples = 32;

    struct Median
    {
        int64_t values[Window] {};
        uint32_t count = 0;
        uint32_t next = 0;

        bool Empty() const noexcept { return count == 0; }

        void Add(int64_t value) noexcept
        {
            values[next] = value;
            next = (next + 1) % Window;
            count = std::min(count + 1, Window);
        }

        int64_t Get() const noexcept
        {
            int64_t sorted[Window];
            std::copy(values, values + count, sorted);
            return Of(sorted, count);
        }

        static int64_t Of(int64_t* values, uint32_t count) noexcept
        {
            if (count == 0) return 0;
            std::sort(values, values + count);
            return (values[(count - 1) / 2] + values[count / 2]) / 2;
        }
    };

    struct SentPresent
    {
        uint32_t presentCount = 0;
        uint64_t group = 0;
        uint32_t slot = 0;
        int64_t target = 0;
        bool used = false;
    };

    Offset End() noexcept
    {
        Offset ended {};
        if (!_started)
            return ended;

        ended.group = _group;
        ended.shift = _shift;
        ended.firstTarget = _firstTarget;
        ended.copyDone = _copyDone;
        ended.samples = _sampleCount;

        if (_sampleCount >= MinSamples)
        {
            ended.offset = Median::Of(_samples, _sampleCount);
            ended.source = Source::FrameStatistics;
            if (_copyDone != 0)
                _copyToOffset.Add(ended.offset - (_copyDone - _firstTarget));
        }
        else if (_copyDone != 0 && !_copyToOffset.Empty())
        {
            ended.offset = _copyDone - _firstTarget + _copyToOffset.Get();
            ended.source = Source::CopyDone;
        }
        else if (!_offsets.Empty())
        {
            ended.offset = _offsets.Get();
            ended.source = Source::Usual;
        }
        else
        {
            return ended;
        }

        if (ended.source != Source::Usual)
            _offsets.Add(ended.offset);

        ended.usual = _offsets.Get();
        ended.valid = true;
        return ended;
    }

    bool _started = false;
    uint64_t _group = 0;
    int64_t _firstTarget = 0;
    int64_t _shift = 0;
    int64_t _copyDone = 0;
    int64_t _samples[MaxSamples] {};
    uint32_t _sampleCount = 0;
    uint32_t _lastDisplayed = 0;
    SentPresent _sent[SentCount] {};
    Median _offsets;
    Median _copyToOffset;
};

}  // namespace mgpu::runtime

#endif  // MGPU_RUNTIME_FLIP_OS_PLAN_H

