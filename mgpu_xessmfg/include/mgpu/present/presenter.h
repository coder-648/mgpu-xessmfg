// ============================================================================
//  mgpu_xessmfg / present / presenter.h
//
//  **presenter（自有实现，平台无关）**：把 present 时序决策 + FG 后端呈现 + 指标组合。
//  每 vblank 调用 on_tick(now, has_frame, hold)：
//    · 有新帧且在 0.6*vblank 地板之外 -> Presented（调用方 pop ready + ack）
//    · 欠供且 hold/reuse_fill          -> PresentReuse（复用上一帧）
//    · 地板未到                        -> Wait（等到 wait_until_ms）
//    · 欠供且不补                       -> Skip（交给 VRR）
//  presenter 只负责“呈现动作”，ready 队列/配对仍由 consumer 侧管理。
// ============================================================================
#pragma once
#include <cstdint>
#include "mgpu/present/present_policy.h"
#include "mgpu/fg/backend.h"
#include "mgpu/metrics/metric_sink.h"

namespace mgpu::fg {

enum class PresentResult { Presented, PresentReuse, Wait, Skip };

struct PresentTick {
    PresentResult result        = PresentResult::Skip;
    double        wait_until_ms = 0.0;   // Wait 时有效
};

struct PresenterConfig {
    double   vblank_ms     = kDefaultVblankMs;
    uint32_t sync_interval = 1u;         // VRR: 1
    bool     reuse_fill    = false;
};

class Presenter {
public:
    Presenter(IFgBackend& fg, MetricSink* sink, PresenterConfig cfg = PresenterConfig{})
        : fg_(fg), sink_(sink), cfg_(cfg) {}

    template <class Prep>
    PresentTick on_tick(double now_ms, bool has_frame, bool hold, Prep&& prep) {
        PresentInput in;
        in.now_ms          = now_ms;
        in.last_present_ms = last_present_ms_;
        in.vblank_ms       = cfg_.vblank_ms;
        in.has_frame       = has_frame;
        in.reuse_fill      = cfg_.reuse_fill;
        in.hold            = hold;

        const PresentDecision d = decide_present(in);
        PresentTick t;

        if (d.action == PresentAction::WaitUntil) {
            t.result        = PresentResult::Wait;
            t.wait_until_ms = d.wait_until_ms;
            return t;
        }
        if (d.action == PresentAction::Skip) {
            if (sink_) sink_->live().skip_empty++;
            t.result = PresentResult::Skip;
            return t;
        }

        // Present（新帧或复用）
        prep();                       // 呈交前：runtime 在此 tag FG 帧常量 / set present_id
        fg_.present(cfg_.sync_interval);
        last_present_ms_ = now_ms;
        if (sink_) {
            sink_->live().frames_presented++;
            if (!has_frame) sink_->live().reuse_hold++;
        }
        t.result = has_frame ? PresentResult::Presented : PresentResult::PresentReuse;
        return t;
    }

    // 无 pre-present 动作的便捷重载。
    PresentTick on_tick(double now_ms, bool has_frame, bool hold) {
        return on_tick(now_ms, has_frame, hold, [] {});
    }

    double last_present_ms() const { return last_present_ms_; }

private:
    IFgBackend&     fg_;
    MetricSink*     sink_;
    PresenterConfig cfg_;
    double          last_present_ms_ = 0.0;
};

}  // namespace mgpu::fg
