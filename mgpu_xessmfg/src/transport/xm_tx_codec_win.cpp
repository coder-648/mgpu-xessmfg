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
    if (impl_is_fr_direct(stream)) {
        // ★ 2026-12-14（fr_direct / lock_frame 式）：encode 直接 UAV 写跨卡共享槽，
        //   槽保持 COMMON；不落 staging、不走 DMA（跨卡字节≈实际写的压缩字节）。
        ID3D12Resource* dst = (stream == kStreamDepth) ? detail::slot_dp(io.slot)
                                                       : detail::slot_mv(io.slot);
        return mgpu::fg::fr_encode_direct(io.list, detail::device(), io.src, io.src_state,
                                          dst, io.w, io.h, stream == kStreamDepth);
    }
    if (impl_is_fr(stream)) {
        if (!detail::dma_copy_enabled()) { return false; }
        if (!detail::ensure_fr_stage(stage_idx, detail::slot_width(io.slot))) { return false; }
        ID3D12Resource* stage = detail::fr_stage(stage_idx);
        ID3D12Resource* dst = (stream == kStreamDepth) ? detail::slot_dp(io.slot)
                                                       : detail::slot_mv(io.slot);
        // ★ 2026-12-14（packed wire）：紧凑打包（header+offsets+lens+data），DMA 只拷实际长度。
        if (mgpu::fg::fr_packed_ready(detail::device())) {
            ID3D12Resource* z = detail::packed_zero16();
            ID3D12Resource* rb = detail::packed_hdr_rb(static_cast<int>(stream));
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
    ID3D12Resource* dst = (stream == kStreamDepth) ? detail::slot_dp(io.slot)
                                                   : detail::slot_mv(io.slot);
    return detail::legacy_encode(io.list, stage_idx, static_cast<int>(stream), io.slot,
                                 io.src, io.src_state, io.fmt, dst, io.w, io.h);
}

}  // namespace

bool codec_encode_mv(const StreamIo& io) { return encode_one(io, kStreamMv, 0); }
bool codec_encode_dp(const StreamIo& io) { return encode_one(io, kStreamDepth, 1); }

}  // namespace mgpu::fg::xm::tx
