// ============================================================================
//  mgpu_xessmfg / core / rate_limiter.h
//
//  **纯限帧器**（唯一速率机制）。语义只有一条：两帧至少间隔 tick。
//      allow(now)  ⇔  next==0 或 now >= next
//      commit(now) :  next += tick;  若 next < now 则 next = now   （迟到不追赶）
//
//  设计铁律（这些正是旧代码「辅助机制反噬上游」的根因，重写必须避免）：
//   · **只有 tick 真的变化才重锚 next**；绝不因世代/500ms 周期事件清零。
//   · 累加推进（RTSS/OptiScaler 式），误差不漂移；迟到只把相位推到现在，不 burst。
//   · 本类不关心"该不该限"（那属于 PublishGate）；它只回答"时间到没到"。
// ============================================================================
#pragma once
#include <cstdint>

namespace mgpu::fg {

// 时间单位由调用方决定（QPC ticks / µs），只需与 tick 同单位。
class RateLimiter {
public:
    explicit RateLimiter(uint64_t tick = 0) : tick_(tick), next_(0) {}

    // 设置目标间隔。**参数未变时不重锚**（这条是整个限帧器稳定的关键）。
    void set_tick(uint64_t tick) {
        if (tick == tick_) return;
        tick_ = tick;
        next_ = 0;
        ++resets_;   // 诊断：tick 变化导致 next_ 归零(那一拍 allow 恒真 -> 可能放行一帧突发)
    }
    uint64_t resets() const { return resets_; }

    // 强制重锚（换档/尺寸事件等真实重规划时用；供调用方显式决定，非常规路径）。
    void reseed() { next_ = 0; }

    bool     allow(uint64_t now) const { return next_ == 0 || now >= next_; }
    uint64_t next()  const { return next_; }
    uint64_t tick()  const { return tick_; }

    void commit(uint64_t now) {
        if (tick_ == 0) return;
        next_ += tick_;
        // 迟到（游戏卡顿/抖动后）：默认把相位推到现在(允许恰好一帧追回)；
        // **anti_burst** 时改成 now+tick —— 迟到后必须等满一个 tick 才放下一帧，
        // 交付率永不低于 tick(永不快于目标)，消除"卡顿后连发"导致的速率冲高。
        if (next_ < now) next_ = anti_burst_ ? (now + tick_) : now;
    }

    // 抗突发：卡顿后不补发(等满一个 tick)。默认关以保持既有精确节拍语义。
    void set_anti_burst(bool on) { anti_burst_ = on; }
    bool anti_burst() const { return anti_burst_; }

private:
    uint64_t tick_;
    uint64_t next_;
    bool     anti_burst_ = false;
    uint64_t resets_ = 0;
};

}  // namespace mgpu::fg
