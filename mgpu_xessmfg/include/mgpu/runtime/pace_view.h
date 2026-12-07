// ============================================================================
//  mgpu_xessmfg / runtime / pace_view.h
//
//  把**复用的共享协议**（vendored mgpu_shared.h）投影成控制核能用的只读视图。
//  这样控制核不直接依赖巨型协议头，同时保证与线上 ABI 完全一致（单测用真实 DfSync）。
// ============================================================================
#pragma once
#include <cstdint>
#include "mgpu_shared.h"          // 复用的协议（third_party/mgpu_shared）
#include "mgpu/core/contract.h"

namespace mgpu::fg {

struct PaceView {
    bool     valid      = false;         // pace.valid == kDfPaceClockValid
    uint32_t state      = kState1x;      // 0=RUN 1=MEASURE 2=1X
    uint32_t k          = 1;             // 生效倍率（k_target 覆盖 k）
    uint32_t lim_k      = 0;             // 限帧器专用 k（0=回退 k）；升 k 前的预限帧目标
    uint32_t refresh_hz = 0;             // 标称（最大）刷新率
    uint32_t cap_max_hz = 0;             // 独立全程帧率上限（0=关）；输出≤它，面板恒 VRR
};

inline PaceView make_pace_view(const mgpu::DfSync& s) {
    PaceView v;
    v.valid = (s.pace.valid == mgpu::kDfPaceClockValid);
    v.state = s.pace.state;
    uint32_t k = s.pace.k ? s.pace.k : 1u;
    if (s.pace.k_target != 0u) k = s.pace.k_target;   // 两段式升档覆盖
    v.k = k;
    v.lim_k = (s.df_lim_k >= 1u) ? s.df_lim_k : k;
    v.refresh_hz = s.pace.refresh_hz;
    v.cap_max_hz = s.cap_max_hz;
    return v;
}

inline FgState to_fg_state(uint32_t st) {
    if (st == mgpu::kDfStateRun)     return FgState::Run;
    if (st == mgpu::kDfStateMeasure) return FgState::Measure;
    return FgState::OneX;
}

}  // namespace mgpu::fg
