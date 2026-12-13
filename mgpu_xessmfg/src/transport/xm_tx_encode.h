#pragma once
// ============================================================================
//  mgpu_xessmfg / transport / xm_tx_encode.h
//  **编码/拷贝模块**：本地资源 -> staging -> 跨卡槽。
//
//  记录阶段（游戏 open list，on_record）和呈现阶段（独立队列，api_present）
//  共用同一组实现；具体传输协议（codec 编码 / raw 拷贝 / 重采样）由
//  xm_tx_codec/texture/resample 通过 tx::detail 原语接入，这里只做编排。
// ============================================================================
#include <cstdint>
#include <d3d12.h>

namespace xm_enc {

// H 车道（HUDless 降采样）本地对象：按传输尺寸建一次。
bool ensure_h_objects(uint32_t w, uint32_t h);

// H：P/H -> 支撑域合成 -> 稀疏码流（stage 2）。
bool record_h_down(ID3D12GraphicsCommandList* cl, ID3D12Resource* src,
                   D3D12_RESOURCE_STATES src_state, uint32_t w, uint32_t h);

// H 直接拷进 UI 槽（无编码路径）。
bool copy_h_to_slot(ID3D12GraphicsCommandList* cl, ID3D12Resource* dst, uint32_t uslot,
                    uint32_t w, uint32_t h);

// 任意源纹理直接拷进 UI 槽。
bool copy_src_to_slot(ID3D12GraphicsCommandList* cl, ID3D12Resource* src,
                      D3D12_RESOURCE_STATES src_state, ID3D12Resource* dst, uint32_t uslot,
                      uint32_t w, uint32_t h);

// patch 码流：本地 synth 结果 -> stage 2 -> 槽。
bool encode_patch_into_slot(ID3D12GraphicsCommandList* cl, ID3D12Resource* dst, uint32_t slot,
                            uint32_t w, uint32_t h, bool allow_dma);

// 通用入口（tx::detail::legacy_encode 用）。
bool encode_to_slot_staged(ID3D12GraphicsCommandList* cl, int stage_idx, int stream, uint32_t slot,
                           ID3D12Resource* src, D3D12_RESOURCE_STATES src_state, DXGI_FORMAT fmt,
                           ID3D12Resource* dst, uint32_t w, uint32_t h,
                           uint32_t src_w = 0, uint32_t src_h = 0);

}  // namespace xm_enc
