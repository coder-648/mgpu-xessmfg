// ============================================================================
//  src/transport/xm_tx_internal.h
//
//  传输协议在**生产者进程内**的落地：协商后的模式/参数（lane、pct、slots）
//  由 xm_tx_apply_win.cpp 维护；xm_producer_win.cpp 只按这些值做数据路径决策。
// ============================================================================
#pragma once
#include <cstdint>
#include "mgpu/transport/xm_transport.h"

namespace mgpu { struct DfSync; }

namespace mgpu::fg::xm::tx {

// 协商后的传输参数（消费者请求应用后写在这里）。
extern uint32_t g_kind;       // TransportKind（默认 kTpCodec）
extern uint32_t g_mv_lane;    // TransportLane
extern uint32_t g_dp_lane;
extern uint32_t g_ui_lane;
extern uint32_t g_mv_pct;     // 0 = auto
extern uint32_t g_slots;      // 0 = auto
extern uint64_t g_applied_req;

// 主文件实现：把布局标记为需要重建（下一次 on_record 走 start_slot_init）。
void on_relayout_request();

// 生产者启动时从 env 初始化（未协商前的默认，保持既有行为）。
void init_from_env();

// 每帧/每次记录前调用：读 DfSync 的 tp_*，校验并应用，回写 ack/state。
void poll(mgpu::DfSync* sync);

// ---- 三种传输模式各自的策略（实现分别在 xm_tx_codec/texture/resample_win.cpp）----
// codec：MV/Depth 是否走码流、以及是否用 fr（否则旧 lossless codec）
bool codec_mv_enabled();
bool codec_dp_enabled();
bool codec_mv_is_fr();
bool codec_dp_is_fr();
// texture：是否 raw 纹理槽
bool texture_mv_raw();
bool texture_dp_raw();
// resample：是否为显式降级（升降采样）形态
bool resample_kind();

}  // namespace mgpu::fg::xm::tx
