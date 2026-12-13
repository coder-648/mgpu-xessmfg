#pragma once
// ============================================================================
//  mgpu_xessmfg / transport / xm_present_streams.h
//  **流提交模块**：api_present 的 ④ 段（按协商计划决定 GPU 工作）。
//   · codec / raw / resample 三条流的分派（tx::policy）
//   · 独立队列：游戏队列 Signal -> 拷贝/编码队列 Wait -> Execute
//   · H 车道（HUDless 降采样+码流）与 UI patch 的提交
//   · DMA：staging -> 跨卡槽（COPY 引擎）
//  返回 false = 本帧中止（已做清理/指标），调用方直接 return。
// ============================================================================
#include <cstdint>

struct ID3D12CommandQueue;
struct ID3D12Fence;

namespace xm_streams {

struct SubmitCtx {
    uint32_t slot = 0;              // in/out（CMD_OPEN 可能在内部改写）
    uint64_t published_val = 0;     // out
    ID3D12CommandQueue* sig_q = nullptr;   // out
    ID3D12Fence* sig_f = nullptr;          // out
};

bool submit_streams(void* queue_raw, SubmitCtx& ctx);

}  // namespace xm_streams
