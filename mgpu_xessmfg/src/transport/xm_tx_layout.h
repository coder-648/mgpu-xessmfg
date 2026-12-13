#pragma once
// ============================================================================
//  mgpu_xessmfg / transport / xm_tx_layout.h
//  **布局/引擎资源模块**：复制环（DIRECT/COPY 队列 + per-slot 分配器）+ 槽布局
//  （堆/映射/槽资源/命名句柄）+ anchor 发布 + 槽初始化线程 + UI 支撑域合成。
//  这些与"传输协议"无关（codec/raw/resample 都共用），所以独立成模块。
// ============================================================================
#include <cstdint>
#include <d3d12.h>

namespace xm_layout {

bool ensure_queues();
bool ensure_pools();   // 消费者池纹理（SHARED 句柄 -> 本地资源）
void declare_unsupported(uint32_t reason);
bool copy_formats_ok(DXGI_FORMAT a, DXGI_FORMAT b);
bool synth_patch(ID3D12GraphicsCommandList* cl, ID3D12Resource* P, ID3D12Resource* Hs,
                 ID3D12Resource* out, uint32_t w, uint32_t h);
void start_slot_init(uint32_t w, uint32_t h, DXGI_FORMAT mvf, DXGI_FORMAT df,
                     uint32_t pw, uint32_t ph);
D3D12_RESOURCE_STATES to_state(uint32_t s);

}  // namespace xm_layout
