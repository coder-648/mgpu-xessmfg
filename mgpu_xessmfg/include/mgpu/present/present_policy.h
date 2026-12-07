// ============================================================================
//  mgpu_xessmfg / present / present_policy.h
//
//  呈现时序的**纯决策**（无 D3D/无阻塞调用，可离线单测）：
//   · 到达驱动：有帧就交（RUN/VRR）。
//   · 地板：距上次提交 >= 0.6*vblank，避免同一 vblank 双提交。
//   · 欠供：无新帧默认**跳过**（交给 VRR），只有 reuse_fill / hold 才复用上一帧。
//   · VRR 用 Present(SyncInterval=1)；tearing 只能配 0（返回 sync 的纯函数）。
//
//  真正的 Present 调用与 sync 由 runtime 层执行；这里只回答"现在做什么"。
// ============================================================================
#pragma once
#include <cstdint>

namespace mgpu::fg {

inline constexpr double kPresentFloorVblank = 0.6;   // 地板 = 0.6 * vblank
inline constexpr double kDefaultVblankMs    = 8.333;

enum class PresentAction { Present, Skip, WaitUntil };

struct PresentInput {
    double now_ms          = 0.0;
    double last_present_ms = 0.0;   // 0 = 还没提交过
    double vblank_ms       = kDefaultVblankMs;
    bool   has_frame       = false; // ready 队列里是否有新帧
    bool   reuse_fill      = false; // --df-reuse-fill：没新帧时补齐
    bool   hold            = false; // 1X/gate_starved：地板复用上一帧
};

struct PresentDecision {
    PresentAction action        = PresentAction::Skip;
    double        wait_until_ms = 0.0;   // WaitUntil 时有效
};

inline PresentDecision decide_present(const PresentInput& in) {
    PresentDecision d;
    const double vb = (in.vblank_ms > 0.1) ? in.vblank_ms : kDefaultVblankMs;
    const double floor_ms = kPresentFloorVblank * vb;
    const bool within_floor =
        in.last_present_ms > 0.0 && in.now_ms < in.last_present_ms + floor_ms;

    if (in.has_frame) {
        if (within_floor) { d.action = PresentAction::WaitUntil; d.wait_until_ms = in.last_present_ms + floor_ms; return d; }
        d.action = PresentAction::Present;
        return d;
    }
    if (in.hold || in.reuse_fill) {
        if (within_floor) { d.action = PresentAction::WaitUntil; d.wait_until_ms = in.last_present_ms + floor_ms; return d; }
        d.action = PresentAction::Present;   // 复用上一帧
        return d;
    }
    d.action = PresentAction::Skip;          // 欠供：交给 VRR
    return d;
}

// VRR -> SyncInterval 1；tearing 只能配 0。
inline uint32_t present_sync(bool vrr, bool tearing) {
    return (vrr && !tearing) ? 1u : 0u;
}

}  // namespace mgpu::fg
