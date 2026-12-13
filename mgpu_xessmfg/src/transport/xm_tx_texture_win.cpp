// ============================================================================
//  src/transport/xm_tx_texture_win.cpp
//
//  传输形态 B：**raw（纹理数据，不做编解码）**。
//   ★ 2026-12-14：raw 现在统一用 **buffer** 承载：
//       纹理 -> 私有 staging buffer -> DMA -> 共享 buffer（任意尺寸都安全）；
//     消费端：共享 buffer -> 本地纹理。这样绕开共享纹理 sub-box 拷贝在
//     非 4K 尺寸下的问题（raw 100% 才能工作的缺陷）。
// ============================================================================
#include "xm_tx_internal.h"

namespace mgpu::fg::xm::tx {

bool texture_mv_raw() { return plan_ready() && !proto_is_codec(kStreamMv); }
bool texture_dp_raw() { return plan_ready() && !proto_is_codec(kStreamDepth); }

namespace {

D3D12_RESOURCE_STATES s_stage_st[2] = { D3D12_RESOURCE_STATE_COMMON,
                                       D3D12_RESOURCE_STATE_COMMON };

bool copy_one(const StreamIo& io, uint32_t stream) {
    if (!plan_ready() || io.list == nullptr || io.src == nullptr) { return false; }
    if (!proto_is_raw(stream)) { return false; }
    const uint32_t pitch = (io.w * 4u + 255u) & ~255u;
    const uint64_t bytes = static_cast<uint64_t>(pitch) * io.h + 256ull;
    ID3D12Resource* stage = detail::ensure_raw_stage(static_cast<int>(stream), bytes);
    if (stage == nullptr) { return false; }
    detail::bar(io.list, stage, static_cast<uint32_t>(s_stage_st[stream]),
                static_cast<uint32_t>(D3D12_RESOURCE_STATE_COPY_DEST));
    detail::tex_to_buf(io.list, io.src, stage, io.fmt, io.w, io.h, pitch);
    detail::bar(io.list, stage, static_cast<uint32_t>(D3D12_RESOURCE_STATE_COPY_DEST),
                static_cast<uint32_t>(D3D12_RESOURCE_STATE_COPY_SOURCE));
    s_stage_st[stream] = D3D12_RESOURCE_STATE_COPY_SOURCE;
    ID3D12Resource* dst = (stream == kStreamDepth) ? detail::slot_dp(io.slot)
                                                   : detail::slot_mv(io.slot);
    return detail::add_pending_copy(static_cast<int>(stream), io.slot, dst, stage,
                                    static_cast<uint64_t>(pitch) * io.h);
}

}  // namespace

bool texture_copy_mv(const StreamIo& io) { return copy_one(io, kStreamMv); }
bool texture_copy_dp(const StreamIo& io) { return copy_one(io, kStreamDepth); }

}  // namespace mgpu::fg::xm::tx

