// ============================================================================
//  src/transport/xm_tx_codec_win.cpp
//
//  传输形态 A：**无损码流**（MV/Depth 走 buffer 槽）。
//    · lane impl=legacy -> 旧 LosslessCodecGpu（encode_to_slot_staged）
//    · lane impl=fr     -> fr_codec（CSO）+ PendingCopy（COPY 引擎写共享槽）
//
//  ★ 2026-12-14：**编码函数体已经下沉到这里**（主文件只填 StreamIo 并调用）。
// ============================================================================
#include "xm_tx_internal.h"

#ifndef NOMINMAX
#define NOMINMAX
#endif
#include <windows.h>
#include <d3d12.h>

#include "mgpu/fg/fr_codec_bridge_win.h"   // fr_encode / FrCodecGpu

namespace mgpu::fg::xm::tx {

bool codec_mv_enabled() { return proto_is_codec(kStreamMv); }
bool codec_dp_enabled() { return proto_is_codec(kStreamDepth); }
bool codec_mv_is_fr()   { return impl_is_fr(kStreamMv); }
bool codec_dp_is_fr()   { return impl_is_fr(kStreamDepth); }

namespace {

bool encode_one(const StreamIo& io, uint32_t stream, int stage_idx) {
    if (!plan_ready() || io.list == nullptr || io.src == nullptr) { return false; }
    if (!proto_is_codec(stream)) { return false; }
    const int ring = (stream == kStreamDepth) ? static_cast<int>(io.slot & 1u)
                                              : static_cast<int>(io.slot & 1u);
    ID3D12Resource* dst = (stream == kStreamDepth) ? detail::slot_dp(io.slot)
                                                   : detail::slot_mv(io.slot);
    if (impl_is_fr_direct(stream)) {
        // ★ 2026-12-24（MGPU_MVDP_DMA）：fr_direct 改走 packed wire + 本地 staging(2 格环) +
        //   COPY 引擎异步 DMA（worker 等 encode done 后读 header total 再拷实际长度）。
        //   编码本体只写本地 VRAM，跨卡写从 render GPU 移出，和游戏渲染并行。
        if (mgpu::fg::fr_direct_packed_enabled() &&
            mgpu::fg::fr_packed_ready(detail::device()) && detail::dma_copy_enabled()) {
            if (!detail::ensure_fr_stage(stream, detail::slot_width(io.slot), ring)) { return false; }
            ID3D12Resource* stage = detail::fr_stage(stream, ring);
            ID3D12Resource* z = detail::packed_zero16();
            ID3D12Resource* rb = detail::packed_hdr_rb(static_cast<int>(stream), ring);
            if (z != nullptr && rb != nullptr &&
                mgpu::fg::fr_encode_packed(io.list, detail::device(), io.src, io.src_state,
                                           stage, io.w, io.h, stream == kStreamDepth, z, rb)) {
                const uint64_t hdr = 16ull +
                    mgpu::fg::FrCodecGpu::tiles(io.w, io.h) * 8ull;
                return detail::add_pending_packed_copy(static_cast<int>(stream), io.slot, dst,
                                                       stage, hdr, rb);
            }
        }
        // 回退：encode 直接 UAV 写跨卡共享槽（旧行为）
        return mgpu::fg::fr_encode_direct(io.list, detail::device(), io.src, io.src_state,
                                          dst, io.w, io.h, stream == kStreamDepth);
    }
    if (impl_is_fr(stream)) {
        if (!detail::dma_copy_enabled()) { return false; }
        if (!detail::ensure_fr_stage(stage_idx, detail::slot_width(io.slot), ring)) { return false; }
        ID3D12Resource* stage = detail::fr_stage(stage_idx, ring);
        // ★ 2026-12-14（packed wire）：紧凑打包（header+offsets+lens+data），DMA 只拷实际长度。
        if (mgpu::fg::fr_packed_ready(detail::device())) {
            ID3D12Resource* z = detail::packed_zero16();
            ID3D12Resource* rb = detail::packed_hdr_rb(static_cast<int>(stream), ring);
            if (z != nullptr && rb != nullptr &&
                mgpu::fg::fr_encode_packed(io.list, detail::device(), io.src, io.src_state,
                                           stage, io.w, io.h, stream == kStreamDepth, z, rb)) {
                const uint64_t hdr = 16ull +
                    mgpu::fg::FrCodecGpu::tiles(io.w, io.h) * 8ull;
                return detail::add_pending_packed_copy(static_cast<int>(stream), io.slot, dst,
                                                       stage, hdr, rb);
            }
        }
        if (!mgpu::fg::fr_encode(io.list, detail::device(), io.src, io.src_state,
                                 stage, io.w, io.h, stream == kStreamDepth,
                                 /*final_copy=*/false)) {
            return false;
        }
        const uint64_t bytes = static_cast<uint64_t>(mgpu::fg::FrCodecGpu::tiles(io.w, io.h)) *
                               mgpu::fg::FrCodecGpu::kSlotWords * 4ull;
        return detail::add_pending_copy(static_cast<int>(stream), io.slot, dst, stage, bytes);
    }
    // lane impl=legacy：旧 LosslessCodecGpu（自带 staging/DMA 记账）
    return detail::legacy_encode(io.list, stage_idx, static_cast<int>(stream), io.slot,
                                 io.src, io.src_state, io.fmt, dst, io.w, io.h);
}

}  // namespace

bool codec_encode_mv(const StreamIo& io) { return encode_one(io, kStreamMv, 0); }
bool codec_encode_dp(const StreamIo& io) { return encode_one(io, kStreamDepth, 1); }

}  // namespace mgpu::fg::xm::tx
