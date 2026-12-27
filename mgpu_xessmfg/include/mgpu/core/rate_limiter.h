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
    // ★ 2026-12-21（66 §5.3 / E1）：tick 变化改为**保留相位重挂**——
    //   旧实现 next_=0 会在收紧时漏放一帧、放宽时立即突发；
    //   新实现：以"已排定的下一槽 next_"为锚，上一槽 = next_ - old_tick，
    //   新 next_ = (next_ - old_tick) + new_tick。tick 若为 vblank 格整数倍，
    //   网格相位（mod vblank）保持不变；放宽时可能立即到期（allow(now)=true，
    //   等价于即时释放），收紧时不会提前放行。
    void set_tick(uint64_t tick) {
        if (tick == tick_) return;
        const uint64_t old_tick = tick_;
        tick_ = tick;
        ++resets_;   // 诊断：tick 变化次数（retune；不再代表 next_ 归零）
        if (next_ != 0 && old_tick != 0) {
            const uint64_t base = (next_ >= old_tick) ? (next_ - old_tick) : 0ull;
            next_ = base + tick_;
        } else {
            next_ = 0;
        }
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
        // 迟到（游戏卡顿/抖动后）两种策略：
        //   anti_burst（推荐，v4 默认）：**保持相位、整格跳过** —— next 前进到
        //     "第一个晚于 now 的网格槽"，相位 (mod tick) 不变。这样绝对网格
        //     不会被一次迟到冲掉，也不会 burst。
        //     ★ 2026-12-10：旧实现是 `next = now + tick`，把相位重置到"现在"，
        //     每次迟到都丢一段相位 ⇒ 生产者与面板的网格缓慢错开 ⇒ 偶发双长间隔。
        //   否则（anti_burst=false）：追回到 now（允许恰好一帧补回，旧语义）。
        if (next_ < now) {
            if (anti_burst_) {
                next_ += ((now - next_) / tick_ + 1ull) * tick_;
            } else {
                next_ = now;
            }
        }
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
