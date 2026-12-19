// ============================================================================
//  mgpu_xessmfg / transport / xm_marker.h
//
//  **颜色帧 marker 盖章**（P2-2，实现见 xm_marker_win.cpp）：
//  ★ 2026-12-12 已一比一移植 lock_frame 的"时空码"（snowflake）：
//    · 一次**全屏图形 pass**（`DrawInstanced(3,1,0,0)`），PS 用 SV_Position 自己放
//      **四个角各一个 6×6 块**（3×3 个 2×2px 单元 = 8 数据位 + 1 参考格，XOR 0x5A，
//      CRC-8），其余像素 discard；边距 = 帧尺寸 / 32（`proto/marker_snowflake.h:22-42`）；
//    · 必须是图形 pass 而不是 compute：后缓冲实测是 R16G16B16A16_FLOAT，compute 的
//      RWTexture2D<uint> 只能写 32bit/像素；RTV + PS 输出 float4 与 8/10/16F 无关；
//    · 内容是 `snow::code32(frame_id12, qpc_ms12)`，每个角写 1 byte。
//    （旧的 "4×4 + copy→compute→copy back" 实现已废弃；`fg/marker_code.h`、`fg/marker_read.h`
//      只剩单测在用。）
//
//  落点：**标题 Evaluate 的 open list 上**（`xm_producer_win.cpp` `on_record`）——
//  DLSS-G 链路里那是帧尾，后缓冲已含 UI、马上要 Present，所以 mark 会保留到呈现。
//  读回：消费端 `wgc_capture_win.cpp` 从 WGC 抓到的颜色里 copy 四个 6×6 块 → 逐块解码
//  → 拼 32 位 → 校验 CRC-8 → (frame_id, qpc_ms) → 与 `frames[]` 配对。
//
//  开关：`MGPU_MARKER=1` 才启用（默认 0：此时消费端用"抓帧时刻 + 时间窗"配对）。
//  目标格式不支持 / CSO 缺失 / 资源失败 → 返回 false 且只记一次日志；
//  配对仍由槽记录里的 frame_id/qpc_ms 完成（XmConsumer::pair），不依赖颜色 marker。
// ============================================================================
#pragma once
#include <cstdint>

#include "mgpu/transport/xm_protocol.h"

namespace mgpu::fg {

// ★ 2026-12-12：把 marker 的失败原因汇入生产者日志（原来走 printf，游戏进程里看不到）
using MarkerLogFn = void (*)(const char* line);
void marker_set_log(MarkerLogFn fn);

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
