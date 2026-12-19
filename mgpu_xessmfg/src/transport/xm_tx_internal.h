// ============================================================================
//  src/transport/xm_tx_internal.h
//
//  传输协议在**生产者进程内**的落地：协商后的模式/参数（lane、pct、slots）
//  由 xm_tx_apply_win.cpp 维护；xm_producer_win.cpp 只按这些值做数据路径决策。
// ============================================================================
#pragma once
#ifndef NOMINMAX
#define NOMINMAX
#endif
#include <windows.h>
#include <d3d12.h>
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
// ★ 2026-12-16（配对协议版本化）：生产者按消费者选定的配对协议行为。
inline const mgpu_pair_proto::PairProtocolSpec& pair_spec() { return g_plan.pair; }
inline const mgpu_pair_proto::IPairProtocol* pair_protocol() {
    const mgpu_pair_proto::IPairProtocol* p = mgpu_pair_proto::find_protocol(g_plan.pair.protocol);
    return (p != nullptr) ? p : &mgpu_pair_proto::protocol_v1();
}
inline const StreamSpec& spec(uint32_t id) {
    return g_plan.s[(id < kStreamCount) ? id : 0u];
}
inline bool proto_is(uint32_t id, StreamProtocol p) { return plan_ready() && spec(id).protocol == p; }
uint64_t last_apply_ms();   // ★ 2026-12-16 最近一次消费者计划生效时刻（重连宽限）
inline bool proto_is_codec(uint32_t id)       { return proto_is(id, kSpCodec); }
inline bool proto_is_raw(uint32_t id)         { return proto_is(id, kSpRawTexture); }
inline bool proto_is_resample(uint32_t id)    { return proto_is(id, kSpResample); }
// ★ 2026-12-16：颜色流协议（消费者在 TransportPlan.s[kStreamColour] 里指定）。
inline bool proto_is_colour_stream() { return proto_is(kStreamColour, kSpStream); }
inline bool proto_is_colour_wgc()    { return proto_is(kStreamColour, kSpWgc); }
inline bool impl_is_fr(uint32_t id)           { return plan_ready() && spec(id).impl == kImplFr; }
inline bool impl_is_fr_direct(uint32_t id)    { return plan_ready() && spec(id).impl == kImplFrDirect; }
// ★ 2026-12-19：stream 颜色是否走 fr 无损码流（impl=fr/fr_direct => R10 颜色压缩）
inline bool colour_stream_is_fr() {
    return proto_is_colour_stream() &&
           (impl_is_fr(kStreamColour) || impl_is_fr_direct(kStreamColour));
}


// ---- 一条流的提交上下文（主文件填好；策略文件只做编码/拷贝）----
struct StreamIo {
    ID3D12GraphicsCommandList* list = nullptr;
    uint32_t slot = 0;
    ID3D12Resource* src = nullptr;
    uint32_t src_state = 0;       // D3D12_RESOURCE_STATES
    uint32_t w = 0, h = 0;
    DXGI_FORMAT fmt = DXGI_FORMAT_UNKNOWN;
};

// 主文件提供的薄原语（策略文件不直接碰 g_* 全局）。
namespace detail {
ID3D12Device*   device();
ID3D12Resource* slot_mv(uint32_t slot);
ID3D12Resource* slot_dp(uint32_t slot);
ID3D12Resource* slot_col(uint32_t slot);   // ★ 2026-12-16：颜色流共享槽（slot % colour_slots）
uint64_t        slot_width(uint32_t slot);
bool            dma_copy_enabled();
bool            ensure_fr_stage(int stream, uint64_t bytes);
ID3D12Resource* fr_stage(int stream);
bool            add_pending_copy(int stream, uint32_t slot, ID3D12Resource* dst,
                                 ID3D12Resource* src, uint64_t bytes);
bool            add_pending_packed_copy(int stream, uint32_t slot, ID3D12Resource* dst,
                                        ID3D12Resource* src, uint64_t hdr_bytes,
                                        ID3D12Resource* hdr_rb);
// packed wire 需要的一次性小缓冲（DLL 内懒创建）
ID3D12Resource* packed_zero16();
ID3D12Resource* packed_hdr_rb(int stream);
bool            legacy_encode(ID3D12GraphicsCommandList* list, int stage_idx, int stream,
                              uint32_t slot, ID3D12Resource* src, uint32_t src_state,
                              DXGI_FORMAT fmt, ID3D12Resource* dst, uint32_t w, uint32_t h);
void            note_enc_fail();
// raw via buffer：私有 staging buffer + 纹理->buffer 拷贝
ID3D12Resource* ensure_raw_stage(int stream, uint64_t bytes);
void            bar(ID3D12GraphicsCommandList* list, ID3D12Resource* r,
                    uint32_t before, uint32_t after);
void            tex_to_buf(ID3D12GraphicsCommandList* list, ID3D12Resource* tex,
                           ID3D12Resource* buf, DXGI_FORMAT fmt,
                           uint32_t w, uint32_t h, uint32_t pitch);
}  // namespace detail

// 码流形态的编码入口（实现在 xm_tx_codec_win.cpp）。
bool codec_encode_mv(const StreamIo& io);
bool codec_encode_dp(const StreamIo& io);
// raw 形态的提交入口（实现在 xm_tx_texture_win.cpp；纹理->私有buffer->DMA）。
bool texture_copy_mv(const StreamIo& io);
bool texture_copy_dp(const StreamIo& io);

bool codec_mv_enabled();
// ---- ★ 2026-12-19 FramePacket（整体打包）：帧内 colour+MV+DP 单次提交/单 fence ----
//   packet_mode_enabled(): 当前计划是否满足打包条件（stream 颜色 + fr_direct 系）。
//   present 钩子把 FG-on 的颜色命令列表挂起，由 submit_streams 与 MV/DP 列表一次性提交。
bool packet_mode_enabled();
ID3D12GraphicsCommandList* packet_take_colour_list();
void packet_release_colour(ID3D12CommandQueue* q);

bool codec_dp_enabled();
bool codec_mv_is_fr();
bool codec_dp_is_fr();
bool texture_mv_raw();
bool texture_dp_raw();
bool resample_kind();

// ★ 2026-12-18：颜色流发送策略（双实现隔离，实现在 xm_tx_colour_win.cpp）：
//   · 协议 kSpWgc    -> no-op；allow_marker=true（WGC 配对依赖 marker）
//   · 协议 kSpStream -> 游戏 open list 上把 backbuffer 写进共享颜色槽；allow_marker=false
//       （颜色与 MV/DP 同槽同 fence，帧身份来自 g_meta.frame_id，无需 marker）
struct ColourRecordIn {
    ID3D12GraphicsCommandList* cl = nullptr;   // 必须是**游戏自己的 open command list**
    uint32_t slot = 0;                          // publication 槽（实际写 slot % colour_slots）
    ID3D12Resource* bb = nullptr;               // 游戏后缓冲
    uint32_t bb_state = 0;                      // D3D12_RESOURCE_STATES（进入时）
    uint32_t w = 0, h = 0;                      // 输出/patch 尺寸
    DXGI_FORMAT fmt = DXGI_FORMAT_UNKNOWN;      // bb 格式
};
bool colour_tx_enabled_stream();
bool colour_tx_allow_marker();
bool colour_tx_record(const ColourRecordIn& in);

}  // namespace mgpu::fg::xm::tx
