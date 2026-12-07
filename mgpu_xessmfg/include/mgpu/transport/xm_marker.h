// ============================================================================
//  mgpu_xessmfg / transport / xm_marker.h
//
//  **颜色帧 marker 盖章**（P2-2，实现见 xm_marker_win.cpp）：
//  在标题打开的命令列表上，把 marker code 写进颜色帧左上的 4×4 像素：
//    copy(4x4 from colour) -> compute(stamp) -> copy(4x4 back)
//  只动 4×4，不整帧拷贝；目标格式只支持 BGRA8/RGBA8/R10（marker_code.h）。
//
//  开关：`MGPU_MARKER=1` 才启用（默认 0，等 P8 真机按目标格式标定）。
//  目标不是 UAV 可用、格式不支持、或任一资源创建失败 → 返回 false 且只记一次日志；
//  配对仍由槽记录里的 frame_id/qpc_ms 完成（XmConsumer::pair），不依赖颜色 marker。
// ============================================================================
#pragma once
#include <cstdint>

#include "mgpu/transport/xm_protocol.h"

namespace mgpu::fg {

// device = ID3D12Device*；幂等。
bool marker_init(void* device);
bool marker_ready();

// cmd = ID3D12GraphicsCommandList*（标题的 open list）；
// target = 颜色帧 ID3D12Resource*；target_state = 记录的声明状态（D3D12_RESOURCE_STATES）。
// 成功返回 true；任何不支持情形返回 false（调用方每帧只记一次）。
bool marker_stamp(void* cmd, void* target, uint32_t dxgi_format,
                  uint32_t target_state, const xm::XmFrameShared& frame,
                  uint32_t out_w, uint32_t out_h);

void marker_shutdown();

}  // namespace mgpu::fg
