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
inline const StreamSpec& spec(uint32_t id) {
    return g_plan.s[(id < kStreamCount) ? id : 0u];
}
inline bool proto_is(uint32_t id, StreamProtocol p) { return plan_ready() && spec(id).protocol == p; }
inline bool proto_is_codec(uint32_t id)       { return proto_is(id, kSpCodec); }
inline bool proto_is_raw(uint32_t id)         { return proto_is(id, kSpRawTexture); }
inline bool proto_is_resample(uint32_t id)    { return proto_is(id, kSpResample); }
inline bool impl_is_fr(uint32_t id)           { return plan_ready() && spec(id).impl == kImplFr; }
inline bool impl_is_fr_direct(uint32_t id)    { return plan_ready() && spec(id).impl == kImplFrDirect; }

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
bool codec_dp_enabled();
bool codec_mv_is_fr();
bool codec_dp_is_fr();
bool texture_mv_raw();
bool texture_dp_raw();
bool resample_kind();

}  // namespace mgpu::fg::xm::tx
