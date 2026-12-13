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

// 协商后的传输计划（消费者在握手时下发；生产者只按它执行）。
extern TransportPlan g_plan;
extern bool          g_ready;        // 计划已应用（在此之前生产者不建任何传输资源）
extern uint64_t      g_plan_req;     // 最近一次应用的请求 token

// 主文件实现：
void on_relayout_request();   // 作废布局（下次 on_record 重建）
void on_teardown_request();   // 释放全部传输资源（消费者结束）

// 生产者启动：**不做任何传输初始化**（等消费者计划）。
void init_no_transport();

// 每帧/每次记录前调用：读 DfSync 的 tp_plan_*，校验并应用，回写 ack/state。
void poll(mgpu::DfSync* sync);

// 消费者长时间不在 => 析构（由主文件在 no-consumer 门里调用）。
void teardown();

inline bool plan_ready() { return g_ready; }
inline const StreamSpec& spec(uint32_t id) {
    return g_plan.s[(id < kStreamCount) ? id : 0u];
}
inline bool proto_is(uint32_t id, StreamProtocol p) { return plan_ready() && spec(id).protocol == p; }
inline bool proto_is_codec(uint32_t id)       { return proto_is(id, kSpCodec); }
inline bool proto_is_raw(uint32_t id)         { return proto_is(id, kSpRawTexture); }
inline bool proto_is_resample(uint32_t id)    { return proto_is(id, kSpResample); }
inline bool impl_is_fr(uint32_t id)           { return plan_ready() && spec(id).impl == kImplFr; }

// ---- 三种传输模式各自的策略（实现分别在 xm_tx_codec/texture/resample_win.cpp）----
bool codec_mv_enabled();
bool codec_dp_enabled();
bool codec_mv_is_fr();
bool codec_dp_is_fr();
bool texture_mv_raw();
bool texture_dp_raw();
bool resample_kind();

}  // namespace mgpu::fg::xm::tx
