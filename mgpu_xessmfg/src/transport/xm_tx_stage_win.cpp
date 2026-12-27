// ============================================================================
//  mgpu_xessmfg / transport / xm_tx_stage_win.cpp
//  staging 池模块实现（接口见 xm_tx_stage.h）。
// ============================================================================
#ifdef _WIN32
#ifndef NOMINMAX
#define NOMINMAX
#endif
#include "xm_tx_stage.h"

#include <windows.h>
#include <d3d12.h>
#include <wrl/client.h>

namespace xm_tx {
namespace stage {
namespace {

ID3D12Device* g_dev = nullptr;

// ★ 2026-12-24：fr 专用 staging = 2 stream × 2 环（idx = stream*2 + ring）。
Microsoft::WRL::ComPtr<ID3D12Resource> g_fr[4];
uint64_t g_fr_bytes[4] = { 0ull, 0ull, 0ull, 0ull };

// ★ 2026-12-14（raw via buffer）：raw 流的私有 staging（纹理 -> buffer -> DMA -> 共享槽）
//   ★ 2026-12-16：g_raw[2] = 颜色流（kStreamColour）
Microsoft::WRL::ComPtr<ID3D12Resource> g_raw[5];
uint64_t g_raw_bytes[5] = { 0ull, 0ull, 0ull, 0ull, 0ull };

// 待提交拷贝名单扩到 8（mv + dp + colour + 余量）
PendingCopy g_pc[8]{};
uint32_t   g_pc_n = 0u;

bool g_dma_copy = true;

bool create_buf(uint64_t bytes, uint32_t flags, ID3D12Resource** out) {
    if (g_dev == nullptr || out == nullptr || bytes == 0ull) { return false; }
    D3D12_HEAP_PROPERTIES hp{}; hp.Type = D3D12_HEAP_TYPE_DEFAULT;
    D3D12_RESOURCE_DESC bd{};
    bd.Dimension = D3D12_RESOURCE_DIMENSION_BUFFER;
    bd.Width = (bytes + 65535ull) & ~65535ull;
    bd.Height = 1; bd.DepthOrArraySize = 1; bd.MipLevels = 1;
    bd.Format = DXGI_FORMAT_UNKNOWN; bd.SampleDesc.Count = 1;
    bd.Layout = D3D12_TEXTURE_LAYOUT_ROW_MAJOR;
    bd.Flags = static_cast<D3D12_RESOURCE_FLAGS>(flags);
    Microsoft::WRL::ComPtr<ID3D12Resource> r;
    if (FAILED(g_dev->CreateCommittedResource(&hp, D3D12_HEAP_FLAG_NONE, &bd,
            D3D12_RESOURCE_STATE_COMMON, nullptr, IID_PPV_ARGS(&r)))) {
        return false;
    }
    *out = r.Detach();
    return true;
}

}  // namespace

void bind_device(ID3D12Device* dev) { g_dev = dev; }

void set_dma_copy(bool on) { g_dma_copy = on; }
bool dma_copy() { return g_dma_copy; }

bool ensure_fr(int stream, uint64_t bytes, int ring) {
    if (stream < 0 || stream > 1 || ring < 0 || ring > 1) { return false; }
    const int idx = stream * 2 + ring;
    if (g_fr[idx] != nullptr && g_fr_bytes[idx] >= bytes) { return true; }
    ID3D12Resource* raw = nullptr;
    if (!create_buf(bytes, D3D12_RESOURCE_FLAG_ALLOW_UNORDERED_ACCESS, &raw)) { return false; }
    g_fr[idx].Attach(raw);
    g_fr_bytes[idx] = (bytes + 65535ull) & ~65535ull;
    return true;
}

ID3D12Resource* fr(int stream, int ring) {
    if (stream < 0 || stream > 1 || ring < 0 || ring > 1) { return nullptr; }
    return g_fr[stream * 2 + ring].Get();
}

bool add_copy(int stream, uint32_t slot, ID3D12Resource* dst, uint64_t bytes,
              ID3D12Resource* src) {
    if (g_pc_n >= 8u || dst == nullptr) { return false; }
    PendingCopy& pc = g_pc[g_pc_n++];
    pc.stream = stream; pc.slot = slot; pc.dst = dst; pc.bytes = bytes; pc.src = src;
    pc.packed = 0u; pc.hdr_bytes = 0ull; pc.hdr_rb = nullptr; pc.max_bytes = 0ull;
    return true;
}

bool add_packed_copy(int stream, uint32_t slot, ID3D12Resource* dst, ID3D12Resource* src,
                     uint64_t hdr_bytes, ID3D12Resource* hdr_rb, uint64_t max_bytes) {
    if (g_pc_n >= 8u || dst == nullptr || hdr_rb == nullptr) { return false; }
    PendingCopy& pc = g_pc[g_pc_n++];
    pc.stream = stream; pc.slot = slot; pc.dst = dst; pc.bytes = 0ull; pc.src = src;
    pc.packed = 1u; pc.hdr_bytes = hdr_bytes; pc.hdr_rb = hdr_rb; pc.max_bytes = max_bytes;
    return true;
}

uint32_t pending_count() { return g_pc_n; }
const PendingCopy& pending(uint32_t i) { return g_pc[i]; }
PendingCopy& pending_mut(uint32_t i) { return g_pc[i]; }
void clear_pending() { g_pc_n = 0u; }

ID3D12Resource* ensure_raw(int stream, uint64_t bytes) {
    if (stream < 0 || stream > 4 || bytes == 0ull) { return nullptr; }
    if (g_raw[stream] != nullptr && g_raw_bytes[stream] >= bytes) {
        return g_raw[stream].Get();
    }
    g_raw[stream].Reset();
    g_raw_bytes[stream] = 0ull;
    ID3D12Resource* r = nullptr;
    if (!create_buf(bytes, 0, &r)) { return nullptr; }
    g_raw[stream].Attach(r);
    g_raw_bytes[stream] = (bytes + 65535ull) & ~65535ull;
    return g_raw[stream].Get();
}

void release_all() {
    for (int i = 0; i < 4; ++i) { g_fr[i].Reset(); g_fr_bytes[i] = 0ull; }
    for (int i = 0; i < 5; ++i) { g_raw[i].Reset(); g_raw_bytes[i] = 0ull; }
    g_pc_n = 0u;
}

}  // namespace stage
}  // namespace xm_tx
#endif  // _WIN32
