// ============================================================================
//  mgpu_xessmfg / core / fsm.h
//
//  三态机（1X / MEASURE / RUN）—— **纯步进函数**：状态+输入 -> 输出+新状态。
//  无全局、无阻塞调用，可在 Linux 单测；呈现/发布侧只消费输出。
//
//  规则（事件驱动，一次事件只决策一次）：
//    1) want_1x                        -> 立即 OneX（k 冻结，不被任何事件打断）
//    2) 渲染尺寸变化（仅非"want_1x 门控的 1X"） -> Measure
//       （真实重建，不受 3s 限制）
//       · MEASURE 内再来一次尺寸事件    -> 重新开始测量（measure_since 重锚 + 清环）
//       · want_1x 造成的 1X 内忽略       -> 1X 不允许被重建打断；退出 1X 时按去抖规则重测
//       · 启动时的 OneX（非门控）        -> 立即 Measure（首拍尺寸事件）
//    3) 退出 1X：连续 100ms 不再 want_1x ,然后
//          · 距上次决策 >= 3s（或从未决策） -> Measure（重测）
//          · 否则                          -> Run（保持 k）
//    4) Measure：稳定或超时 -> Decide 一次 -> Run
//    5) Run：保持，直到下一个事件
//
//  时钟纪律：now_ms 单调；若回退（now < 记录值）时按“未到期”处理，绝不因
//  无符号下溢误判为超时/到期（18.12 的“时钟回退”失败模式）。
// ============================================================================
#pragma once
#include <cstdint>
#include "contract.h"

namespace mgpu::fg {

struct FsmState {
    FgState  state          = FgState::OneX;
    uint64_t measure_since  = 0;     // 进入/重开 MEASURE 的 ms（超时用）
    bool     measure_active = false; // measure_since 是否有效（0 也是合法时刻）
    uint64_t quiet_since    = 0;     // 1X 期间"不再 want_1x"的起点（去抖用）
    bool     quiet_active   = false; // quiet_since 是否有效（替代 ==0 哨兵）
    uint64_t last_decide_ms = 0;     // 上次 DECIDE 的时刻
    bool     decided_once   = false; // 是否做过决策（替代 last_decide_ms==0 哨兵）
    bool     onex_gated     = false; // 当前 1X 是否由 want_1x 进入（尺寸事件要抑制）
};

struct FsmInput {
    bool     want_1x          = false;
    bool     size_event       = false;  // 渲染尺寸变化
    bool     measure_stable   = false;  // 游戏帧率稳定
    bool     measure_timeout  = false;  // MEASURE 超时（外部时钟；可选）
    uint64_t now_ms           = 0;
};

struct FsmOutput {
    FgState state         = FgState::OneX;
    bool    enter_measure = false;  // 本次刚进入/重开 MEASURE -> 清环/重锚/不反压
    bool    decide_now    = false;  // 本次应 DECIDE 一次
    bool    changed       = false;  // 状态发生变化（含 MEASURE 重开为 false）
};

FsmOutput fsm_step(FsmState& st, const FsmInput& in);

// 稳定判据：最近 N 个样本(ms) 的极差/中位 < kMeasureStableRangePct。
// 供上层喂给 FsmInput.measure_stable；纯函数。中位数按真实中位（不是 (lo+hi)/2）。
bool measure_stable(const double* samples, uint32_t n);

}  // namespace mgpu::fg

