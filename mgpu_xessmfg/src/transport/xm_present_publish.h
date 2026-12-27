#pragma once
// ============================================================================
//  mgpu_xessmfg / transport / xm_present_publish.h
//  **发布模块**：记录/提交完成之后的两件事——
//   ⑤ 写元数据（frames[slot] / head，先写）
//   ⑥ Signal 槽 fence（最后写）+ 指标 + 设备丢失检查
//   ⑥ 限帧推进 + 三时间戳 + cap 发布 + 遥测（1 Hz JSONL / 状态行）
//  顺序纪律（13 §13.8）：元数据必须在槽 fence signal **之前**可见。
// ============================================================================
#include <cstdint>

struct ID3D12CommandQueue;
struct ID3D12Fence;

namespace xm_pub {

// 指标（1 Hz 一行；每帧调用，窗口按时间切）
void metrics_log_1s(bool force);

// 返回 false = 本帧被抑制（credit live 且无数据槽，已记指标），调用方直接 return。
bool publish_frame(uint32_t slot, uint64_t published_val,
                   ID3D12CommandQueue* sig_q, ID3D12Fence* sig_f,
                   uint64_t data_fence_val = 0ull);

}  // namespace xm_pub
