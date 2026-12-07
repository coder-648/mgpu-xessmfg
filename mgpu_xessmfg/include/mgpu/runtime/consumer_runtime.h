// ============================================================================
//  mgpu_xessmfg / runtime / consumer_runtime.h
//
//  **消费者运行时组装**（自有实现，平台无关、可离线单测）：
//    抓取配对/队列/控制 = ConsumerPipeline；present + FG 后端 + 指标 = Presenter。
//    on_vblank 里由 Presenter 决策并 present；若“Presented”则从 ConsumerPipeline 取帧+ack。
//  Windows 主程序只需：WgcCapture 喂 on_capture、每 vblank 调 on_vblank、
//  每控制节拍调 control_tick、MetricWriter 后台写。
// ============================================================================
#pragma once
#include <cstdint>
#include "mgpu/runtime/consumer_pipeline.h"
#include "mgpu/present/presenter.h"
#include "mgpu/fg/backend.h"
#include "mgpu/metrics/metric_sink.h"
#include "mgpu_shared.h"

namespace mgpu::fg {

class ConsumerRuntime {
public:
    ConsumerRuntime(IPairSource& ring, IFgBackend& fg, MetricSink* sink,
                    ConsumerConfig cfg = ConsumerConfig{},
                    PresenterConfig pcfg = PresenterConfig{},
                    uint32_t ready_cap = 3u)
        : cp_(ring, cfg, ready_cap), pr_(fg, sink, pcfg), sink_(sink) {}

    CaptureResult on_capture(uint32_t frame_id, uint64_t qpc_ms) {
        return cp_.on_capture(frame_id, qpc_ms);
    }

    template <class Prep>
    PresentTick on_vblank(double now_ms, bool hold, Prep&& prep) {
        const bool has = cp_.ready_depth() > 0u;
        PresentTick t = pr_.on_tick(now_ms, has, hold, prep);
        if (t.result == PresentResult::Presented) {
            uint64_t seq = 0;
            cp_.take(seq);       // 取帧 + ack（present 已由 Presenter/backend 完成）
        }
        return t;
    }
    PresentTick on_vblank(double now_ms, bool hold) {
        return on_vblank(now_ms, hold, [] {});
    }

    ConsumerTickOutput control_tick(const ConsumerTickInput& in, mgpu::DfSync& sync) {
        return cp_.control_tick(in, sync);
    }

    ConsumerControl& control() { return cp_.control(); }
    const ConsumerStats& stats() const { return cp_.stats(); }
    uint32_t ready_depth() const { return cp_.ready_depth(); }
    double   last_present_ms() const { return pr_.last_present_ms(); }

private:
    ConsumerPipeline cp_;
    Presenter        pr_;
    MetricSink*      sink_;
};

}  // namespace mgpu::fg
