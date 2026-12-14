// fr_codec.hlsl - the lossless MV/depth codec (docs/design/LOSSLESS_TRANSPORT.md
// sections 6.1 + 14.3, bitstream v2.2) on the GPU.
//
// PRODUCTION shader: this file is the exact kernel that tests/gpu_codec verified on
// both vendors (byte-identical to the CPU reference fr_codec.h, roundtrip bit-exact).
// Build: scripts/build_producer.sh / build_consumer.sh compile BOTH entry points with
// fxc and embed them (kFrEncodeCSO / kFrDecodeCSO).
//
// Host contract (must match):
//   cbuffer b0 : W, H, NW, TilesX, TilesY, SlotWords   (6 x 32-bit)
//   tile       : kTileW x kTileH pixels = 256 pixels; NW = 1 (MV/depth)
//   output     : one "slot" of SlotWords words per tile + TileLen[tile] = used bytes
//   worst case : 4 + 256*NW*4 bytes per tile (raw escape) -> size slots from that
//
// Two entry points, compiled separately (cs_5_0):
//     fxc /T cs_5_0 /E Encode /Fo encode.cso codec.hlsl
//     fxc /T cs_5_0 /E Decode /Fo decode.cso codec.hlsl
//
// Layout: slot per 16x16 tile. Tile t lives at Dst[t * SlotWords] (words) and the
// used byte count is written to TileLen[t]. Inside a slot the bytes are exactly
// what fr::encode_tile() produces (verified by tests/gpu_codec + fr_codec_test).
//
// Shape: one block (256 threads) per tile. Encode: every thread owns one value, the
// tile is built in LDS (per-warp histogram, mask, block prefix sum, per-value atomic
// OR) and flushed coalesced. Decode: parallel unpack, then a per-row ping-pong scan.
// Measured 4K / 33 MB per stream: encode 1.02 ms, decode 0.58-0.72 ms (RTX 3080 Ti).
//
// Integer-only: no float is ever interpreted, so NaN/Inf bit patterns and vendor
// float differences cannot change the bytes.

cbuffer Params : register(b0)
{
    uint W;          // pixels
    uint H;
    uint NW;         // words per pixel (1 = R32/RG16F, 2 = RGBA16F)
    uint TilesX;
    uint TilesY;
    uint SlotWords;  // words per output slot
    uint HasPrev;    // ★ TILE_DELTA：上一帧纹理可用（1=可用）——首帧/几何变化时为 0
    uint Pad0;
};

// I/O, production shape:
//   Encode : the game's MV/depth texture (R16G16_FLOAT) -> compressed bytes in the slot
//   Decode : compressed bytes in the slot -> the consumer's g_mv_local[] texture
// The pixel side is a texture in both directions; only the compressed side is a buffer.
// (fxc accepts two resources on one register when each entry point uses only one.)
// UI variants (UIFMT_R10 / UIFMT_RGBA8): the pixel side is a typed R10G10B10A2 or
// RGBA8 texture; the kernel packs/unpacks one u32 per pixel, so the tile body is
// unchanged. Packing round-trips exactly for 10/8-bit UNORM values.
#if UIFMT_R10
Texture2D<float4>   SrcTex4 : register(t0);   // Encode source (R10G10B10A2_UNORM)
RWTexture2D<float4> DstTex4 : register(u0);   // Decode output (local UI texture)
#elif UIFMT_RGBA8
Texture2D<float4>   SrcTex4 : register(t0);   // Encode source (R8G8B8A8_UNORM)
RWTexture2D<float4> DstTex4 : register(u0);   // Decode output (local UI texture)
#elif DEPTH32
// Depth variant (compiled with -DDEPTH32): one 32-bit value per pixel, read/written as
// float and bit-cast with asuint/asfloat, which is exact for EVERY bit pattern (NaN
// payloads included - there is no conversion arithmetic). The kernel body is identical:
// for both streams a tile is 256 u32 values (NW=1 -> 255 residuals).
Texture2D<float>    SrcTexF  : register(t0);   // Encode source (R32_FLOAT view)
RWTexture2D<float>  DstTexF  : register(u0);   // Decode output (local depth texture)
#else
Texture2D<float2>   SrcTex   : register(t0);   // Encode source
RWTexture2D<float2> DstTex   : register(u0);   // Decode output (local MV texture)
#endif
ByteAddressBuffer   SrcBytes : register(t0);   // Decode input
RWByteAddressBuffer DstBytes : register(u0);   // Encode output (slot bytes)
RWStructuredBuffer<uint> TileLen : register(u1);   // used by the offline harness only
#ifdef UI_SPARSE
StructuredBuffer<uint> GroupMask : register(t4);     // per-8x8 UI hit mask
groupshared uint g_sparse_empty;
#endif
#ifdef TILE_DELTA
// ★ C（无损 tile-delta）：与上一帧同位置 tile 完全相同时只写 1-word 头（bit8=1），
// 解码端直接跳过该 tile —— 目标纹理里保留的正是上一帧的解码结果（完全无损）。
#if UIFMT_R10 || UIFMT_RGBA8
// UI 变体暂不做 delta（保留接口占位，走正常路径）
#elif DEPTH32
Texture2D<float>  SrcPrevF : register(t1);
RWTexture2D<float> PrevOutF : register(u2);
#else
Texture2D<float2>  SrcPrev  : register(t1);
RWTexture2D<float2> PrevOut : register(u2);
#endif
groupshared uint g_delta;
#endif

static const uint kTileW = 32;     // tile width: 32 px = 128 B per row store (= 1 cache line)
static const uint kTileH = 8;      // tile height (vertical chain = 8)

uint mono(uint v)  { return (v >> 31) ? (v ^ 0xFFFFFFFFu) : (v ^ 0x80000000u); }
uint unmono(uint u) { return (u >> 31) ? (u ^ 0x80000000u) : (u ^ 0xFFFFFFFFu); }
uint zigzag(uint d) { return (d << 1) ^ ((d >> 31) ? 0xFFFFFFFFu : 0u); }
uint unzigzag(uint z) { return (z >> 1) ^ (0u - (z & 1u)); }

int bitlen(uint v)
{
    int n = 0;
    [unroll] for (int i = 0; i < 32; ++i) { if (v) { ++n; v >>= 1; } }
    return n;
}

// value i = (pixel - 1) * NW + lane, pixel-major inside the tile.
// W / NW / Src are globals; tx / ty are the tile origin.
// --- pixel accessors -----------------------------------------------------------
// f16 -> f32 -> f16 is bit-exact for every finite half, so going through the texture
// does not change the byte stream (the harness checks this against the buffer path).
#if UIFMT_R10
uint ldPix(uint y, uint x) {
    const float4 v = saturate(SrcTex4.Load(int3((int)x, (int)y, 0)));
    const uint r = (uint)round(v.r * 1023.0);
    const uint g = (uint)round(v.g * 1023.0);
    const uint b = (uint)round(v.b * 1023.0);
    const uint a = (uint)round(v.a * 3.0);
    return (r & 1023u) | ((g & 1023u) << 10) | ((b & 1023u) << 20) | ((a & 3u) << 30);
}
void stPix(uint y, uint x, uint v) {
    DstTex4[int2((int)x, (int)y)] = float4(
        (float)(v & 1023u) / 1023.0, (float)((v >> 10) & 1023u) / 1023.0,
        (float)((v >> 20) & 1023u) / 1023.0, (float)((v >> 30) & 3u) / 3.0);
}
#elif UIFMT_RGBA8
uint ldPix(uint y, uint x) {
    const float4 v = saturate(SrcTex4.Load(int3((int)x, (int)y, 0)));
    const uint r = (uint)round(v.r * 255.0);
    const uint g = (uint)round(v.g * 255.0);
    const uint b = (uint)round(v.b * 255.0);
    const uint a = (uint)round(v.a * 255.0);
    return (r & 255u) | ((g & 255u) << 8) | ((b & 255u) << 16) | ((a & 255u) << 24);
}
void stPix(uint y, uint x, uint v) {
    DstTex4[int2((int)x, (int)y)] = float4(
        (float)(v & 255u) / 255.0, (float)((v >> 8) & 255u) / 255.0,
        (float)((v >> 16) & 255u) / 255.0, (float)((v >> 24) & 255u) / 255.0);
}
#elif DEPTH32 && DEPTH_FP16
// Depth at fp16 precision (DepthFp16=1): the code word is the value rounded through
// f32 -> f16 -> f32, so the stream only has to carry 16-bit-precision depth. On real CP2077
// 4K depth that is -34% bytes (13.61 -> 8.95 MB) for a max relative distance error of
// 0.089% (tests/lossless_bench/README.md), and 70% of tiles become "all residuals zero",
// which the encoder below now exits early on.
//
// The DECODER needs no change: it writes back the exact words that were coded, and those
// are already f16-rounded floats. Depth in [0,1] never overflows half, and an f16 NaN maps
// to a fixed bit pattern, so the round trip stays exact.
uint ldPix(uint y, uint x) {
    const float v = SrcTexF.Load(int3((int)x, (int)y, 0));
    return asuint(f16tof32(f32tof16(v)));
}
void stPix(uint y, uint x, uint v) {
    DstTexF[int2((int)x, (int)y)] = asfloat(v);
}
#elif DEPTH32
uint ldPix(uint y, uint x) {
    return asuint(SrcTexF.Load(int3((int)x, (int)y, 0)));
}
void stPix(uint y, uint x, uint v) {
    DstTexF[int2((int)x, (int)y)] = asfloat(v);
}
#else
uint ldPix(uint y, uint x) {
    const float2 v = SrcTex.Load(int3((int)x, (int)y, 0));
    return (f32tof16(v.x) & 0xFFFFu) | (f32tof16(v.y) << 16);
}
void stPix(uint y, uint x, uint v) {
    DstTex[int2((int)x, (int)y)] = float2(f16tof32(v & 0xFFFFu), f16tof32(v >> 16));
}
#endif

#ifdef TILE_DELTA
// 上一帧同位置像素（打包成与 ldPix 相同的 uint）/ 把当前帧写进下一帧的 prev 缓冲
#if UIFMT_R10 || UIFMT_RGBA8
uint ldPrev(uint y, uint x) { return 0u; }
void stPrev(uint y, uint x, uint v) { }
#elif DEPTH32 && DEPTH_FP16
uint ldPrev(uint y, uint x) { return asuint(SrcPrevF.Load(int3((int)x, (int)y, 0))); }
void stPrev(uint y, uint x, uint v) { PrevOutF[int2((int)x, (int)y)] = asfloat(v); }
#elif DEPTH32
uint ldPrev(uint y, uint x) { return asuint(SrcPrevF.Load(int3((int)x, (int)y, 0))); }
void stPrev(uint y, uint x, uint v) { PrevOutF[int2((int)x, (int)y)] = asfloat(v); }
#else
uint ldPrev(uint y, uint x) {
    const float2 v = SrcPrev.Load(int3((int)x, (int)y, 0));
    return (f32tof16(v.x) & 0xFFFFu) | (f32tof16(v.y) << 16);
}
void stPrev(uint y, uint x, uint v) {
    PrevOut[int2((int)x, (int)y)] = float2(f16tof32(v & 0xFFFFu), f16tof32(v >> 16));
}
#endif
#endif

uint zOf(uint i, uint tx, uint ty) {
    const uint p1 = i / NW + 1u;                 // pixel index inside the tile
    const uint l  = i - (p1 - 1u) * NW;
    const uint xx = tx + (p1 % kTileW), yy = ty + (p1 / kTileW);
    const uint idx = (yy * W + xx) * NW + l;
    const uint cur0 = ldPix(yy, xx);
    const uint ref0 = (xx > tx) ? ldPix(yy, xx - 1u) : ldPix(yy - 1u, xx);
    return zigzag(mono(cur0) - mono(ref0));
}

groupshared uint e_px[512];           // encoder: staged pixels
groupshared uint e_hist[264];         // encoder: per-warp bit-length histogram (8 warps x 33)
groupshared uint e_mask[16];
groupshared uint e_meta[2];           // mode, width
groupshared uint e_scan[256];
groupshared uint e_scan2[256];
groupshared uint e_out[520];          // encoder: packed tile (worst case 513 words)
groupshared uint g_mask[16];          // 512 patch bits
groupshared uint g_abs[2];
groupshared uint g_z[512];            // residuals, value order
groupshared uint g_scan[256];
groupshared uint g_scan2[256];
groupshared uint g_col0[32];          // value of column 0 for every row (kTileH x NW)
groupshared uint g_rowsum[512];       // within-row cumulative sums (per pixel)
groupshared uint g_rowsum2[512];      // ping-pong partner for the row scan

#ifdef PACKED_WIRE
// ---- packed wire (2026-12-14): slot = [u32 total][u32 tiles][u32 rsv][u32 rsv]
//      [u32 off[T]][u32 len[T]][packed tile words...]
//   Each tile block's bytes are identical to the fixed-stride format; only its base
//   offset changes (allocated here via an atomic counter in word 0).
groupshared uint g_wirebase;
uint PackedDataByteOff(uint base) { return 16u + (TilesX * TilesY) * 8u + base * 4u; }
uint PackedAlloc(uint tile, uint t, uint words) {
    const uint tiles = TilesX * TilesY;
    if (t == 0u) {
        uint b = 0u;
        DstBytes.InterlockedAdd(0u, words, b);
        DstBytes.Store(16u + tile * 4u, b);
        DstBytes.Store(16u + tiles * 4u + tile * 4u, words);
        g_wirebase = b;
    }
    GroupMemoryBarrierWithGroupSync();
    return g_wirebase;
}
#endif

// ---------------------------------------------------------------- encode -----
// Fully parallel: every thread owns one value. The tile is built in LDS (bit fields
// OR-ed in with atomics) and flushed to global memory coalesced, so there is no
// serial 255-value loop and no per-value re-computation.
[numthreads(256, 1, 1)]
#ifdef PACKED_WIRE
void EncodePacked(uint3 gid : SV_GroupID, uint3 tid : SV_GroupThreadID)
#else
void Encode(uint3 gid : SV_GroupID, uint3 tid : SV_GroupThreadID)
#endif
{
    const uint tile = gid.x;
    const uint t = tid.x;
    if (tile >= TilesX * TilesY) { return; }
    const uint tx = (tile % TilesX) * kTileW;
    const uint ty = (tile / TilesX) * kTileH;
    const uint pw = min(kTileW, W - tx);
    const uint ph = min(kTileH, H - ty);
    const uint np = pw * ph;
    const uint cnt = np * NW - NW;
    // This encoder maps one value to one thread (256 threads = 256 values). That is
    // exactly the MV/depth case (NW=1 -> 255 values). NW=2 (colour) would need 510
    // and is not implemented: colour goes over WGC anyway (section 15.1).
    if (NW != 1u) { return; }

#ifdef UI_SPARSE
    // Empty 32x8 tile: the synth group mask says no HUD in its four 8x8 groups.
    // Write only a mode=3 header; the decoder turns that tile into zeros.
    if (t == 0u) {
        const uint gx = (W + 7u) / 8u;
        const uint gx0 = tx / 8u, gy = ty / 8u;
        uint any = 0u;
        [unroll] for (uint dx = 0u; dx < 4u; ++dx) {
            const uint gi = gx0 + dx + gy * gx;
            if (gx0 + dx < gx) { any |= GroupMask[gi]; }
        }
        g_sparse_empty = (any == 0u) ? 1u : 0u;
        if (g_sparse_empty != 0u) {
#ifdef PACKED_WIRE
            uint b3 = 0u;
            DstBytes.InterlockedAdd(0u, 1u, b3);
            DstBytes.Store(16u + tile * 4u, b3);
            DstBytes.Store(16u + (TilesX * TilesY) * 4u + tile * 4u, 1u);
            DstBytes.Store(PackedDataByteOff(b3), 3u << 6);
#else
            DstBytes.Store(tile * SlotWords * 4, 3u << 6);
#endif
            TileLen[tile] = 4u;
        }
    }
    GroupMemoryBarrierWithGroupSync();
    if (g_sparse_empty != 0u) { return; }
#endif

    for (uint k0 = t; k0 < 264u; k0 += 256u) { e_hist[k0] = 0u; }
    if (t < 2u)  { e_meta[t] = 0u; }
    if (t < 16u) { e_mask[t] = 0u; }
    if (t < np) {
#ifdef ABLATE_LOADS
        // Ablation build (FrCodecAblate=3): skip the texture read. The histogram then
        // collapses into one bucket, so the mode/width decision, the scan and the packing
        // below still run with the same shape - only the pixel load disappears.
        for (uint l = 0; l < NW; ++l) { e_px[t * NW + l] = 0x3C003C00u; }
#else
        const uint y0 = ty + (t / kTileW), x0 = tx + (t % kTileW);
        for (uint l = 0; l < NW; ++l) { e_px[t * NW + l] = ldPix(y0, x0); }
#endif
    }
    for (uint k = t; k < 520u; k += 256u) { e_out[k] = 0u; }
#ifdef TILE_DELTA
    if (t == 0u) { g_delta = (HasPrev != 0u) ? 1u : 0u; }
#endif
    GroupMemoryBarrierWithGroupSync();
#ifdef TILE_DELTA
    if (t < np) {
        const uint py0 = ty + (t / kTileW), px0 = tx + (t % kTileW);
        stPrev(py0, px0, e_px[t * NW]);
        if (HasPrev != 0u && e_px[t * NW] != ldPrev(py0, px0)) { InterlockedAnd(g_delta, 0u); }
    }
    GroupMemoryBarrierWithGroupSync();
    if (g_delta != 0u) {
        if (t == 0u) {
#ifdef PACKED_WIRE
            uint bd = 0u;
            DstBytes.InterlockedAdd(0u, 1u, bd);
            DstBytes.Store(16u + tile * 4u, bd);
            DstBytes.Store(16u + (TilesX * TilesY) * 4u + tile * 4u, 1u);
            DstBytes.Store(PackedDataByteOff(bd), 0x100u);
#else
            DstBytes.Store(tile * SlotWords * 4, 0x100u);
#endif
            TileLen[tile] = 4u;
        }
        return;
    }
#endif

    // residual of this thread's own value (index t, pixel-major, absolute excluded)
    uint z = 0u, bl = 0u;
    if (t < cnt) {
        const uint p1 = t / NW + 1u;
        const uint l  = t - (p1 - 1u) * NW;
        const uint refP = (p1 % kTileW) ? (p1 - 1u) : (p1 - kTileW);
        z = zigzag(mono(e_px[p1 * NW + l]) - mono(e_px[refP * NW + l]));
        bl = (uint)bitlen(z);
        InterlockedAdd(e_hist[(t >> 5) * 33u + bl], 1u);   // per-warp: 8x less contention
    }
    GroupMemoryBarrierWithGroupSync();

    // mode / width decided by one thread from the histogram (33 steps)
    // merge the per-warp histograms into slots 0..32
    if (t < 33u) {
        uint sum = 0u;
        [unroll] for (uint wq = 0; wq < 8u; ++wq) { sum += e_hist[wq * 33u + t]; }
        e_hist[t] = sum;
    }
    GroupMemoryBarrierWithGroupSync();

    if (t == 0u) {
        uint over_[33];
        over_[32] = 0u;
        [unroll] for (int bb = 31; bb >= 0; --bb) { over_[bb] = over_[bb + 1] + e_hist[bb + 1]; }
        const uint headerBits = 32u + NW * 32u;
        uint wmax = 0u;
        [unroll] for (int b2 = 0; b2 <= 32; ++b2) { if (e_hist[b2]) { wmax = (uint)b2; } }
        uint mode, width, best;
        if (wmax >= 32u) { mode = 2u; width = 0u; best = 32u + (cnt + NW) * 32u; }
        else { mode = 0u; width = wmax; best = headerBits + cnt * wmax; }
        [unroll] for (int cc = 0; cc <= 31; ++cc) {
            const uint bits = headerBits + cnt + (cnt - over_[cc]) * (uint)cc + over_[cc] * 32u;
            if (bits < best) { best = bits; mode = 1u; width = (uint)cc; }
        }
        e_meta[0] = mode; e_meta[1] = width;
    }
    GroupMemoryBarrierWithGroupSync();
    const uint mode = e_meta[0], width = e_meta[1];

    if (mode == 2u) {
        // raw escape: header + every word verbatim, straight to global
#ifdef PACKED_WIRE
        const uint w2 = 1u + np * NW;
        const uint b2 = PackedAlloc(tile, t, w2);
        const uint d2 = PackedDataByteOff(b2);
        if (t == 0u) { DstBytes.Store(d2, 2u << 6); }
        if (t < np) {
            for (uint l = 0; l < NW; ++l) {
                DstBytes.Store(d2 + 4u + (t * NW + l) * 4, e_px[t * NW + l]);
            }
        }
#else
        if (t == 0u) { DstBytes.Store(tile * SlotWords * 4, 2u << 6); }
        if (t < np) {
            for (uint l = 0; l < NW; ++l) {
                DstBytes.Store(tile * SlotWords * 4 + 4u + (t * NW + l) * 4, e_px[t * NW + l]);
            }
        }
#endif
        if (t == 0u) { TileLen[tile] = 4u + np * NW * 4u; }
        return;
    }

    // Constant tile: every residual is zero, so the winner is mode 0 at width 0 and the
    // generic path below would write exactly "header + absolute pixel(s)" and nothing else.
    // Emitting that here is BYTE-IDENTICAL to the generic path (same header word, same
    // absolutes, same TileLen) but skips the mask write, the 8-step prefix scan (8 barriers)
    // and the pack. fp16-precision depth is ~70% such tiles; flat sky/UI regions hit it too.
    if (mode == 0u && width == 0u) {
        if (t == 0u) {
#ifdef PACKED_WIRE
            const uint w0 = 1u + NW;
            uint b0 = 0u;
            DstBytes.InterlockedAdd(0u, w0, b0);
            DstBytes.Store(16u + tile * 4u, b0);
            DstBytes.Store(16u + (TilesX * TilesY) * 4u + tile * 4u, w0);
            const uint d0 = PackedDataByteOff(b0);
            DstBytes.Store(d0, 0u);                                // width 0, mode 0
            for (uint l = 0; l < NW; ++l) {
                DstBytes.Store(d0 + 4u + l * 4u, e_px[l]);
            }
#else
            DstBytes.Store(tile * SlotWords * 4, 0u);              // width 0, mode 0
            for (uint l = 0; l < NW; ++l) {
                DstBytes.Store(tile * SlotWords * 4 + 4u + l * 4u, e_px[l]);
            }
#endif
            TileLen[tile] = 4u + NW * 4u;
        }
        return;
    }

    // mask bit for this value
    if (t < cnt && bl > width) { InterlockedOr(e_mask[t >> 5], 1u << (t & 31u)); }
    GroupMemoryBarrierWithGroupSync();

    // bit offset of this value: block prefix sum of the field sizes
    const uint myBits = (t < cnt) ? ((bl > width) ? 32u : width) : 0u;
    e_scan[t] = myBits;
    GroupMemoryBarrierWithGroupSync();
#ifndef ABLATE_SCAN
    // Ablation build (FrCodecAblate=1): the 8-step Hillis-Steele scan (and its 8 barriers)
    // is what this variant exists to remove; every value then sits at the base offset.
    // ping-pong Hillis-Steele: read A / write B, so one barrier per step (was two)
    [unroll] for (uint st = 0u; st < 8u; ++st) {
        const uint off = 1u << st;
        const bool toB = ((st & 1u) == 0u);
        const uint add = (t >= off) ? (toB ? e_scan[t - off] : e_scan2[t - off]) : 0u;
        const uint val = (toB ? e_scan[t] : e_scan2[t]);
        if (toB) { e_scan2[t] = val + add; } else { e_scan[t] = val + add; }
        GroupMemoryBarrierWithGroupSync();
    }
#endif
    const uint maskWords = (mode == 1u) ? ((cnt + 31u) / 32u) : 0u;   // mode 0 has no mask block
    const uint valBase = 32u + NW * 32u + maskWords * 32u;
#ifdef ABLATE_SCAN
    // Keep the coalesced flush at its normal size: e_scan[255] is not a prefix sum here.
    uint bitpos = valBase;
    if (t == 0u) {
        const uint approx = valBase + (cnt * (width ? width : 8u) + 7u) / 8u;
        TileLen[tile] = min(approx, SlotWords * 4u - 4u);
    }
#else
    uint bitpos = valBase + ((t > 0u) ? e_scan[t - 1] : 0u);
    if (t == 0u) { TileLen[tile] = (valBase + e_scan[255] + 7u) / 8u; }
#endif

    // header + absolutes + mask words + this thread's value, all OR-ed into LDS
    if (t == 0u) {
        e_out[0] |= (width | (mode << 6));
    }
    if (t < NW) {
        const uint bp = 32u + t * 32u;
        InterlockedOr(e_out[bp >> 5], e_px[t] << (bp & 31u));
    }
    if (t < maskWords) {
        const uint bp = 32u + NW * 32u + t * 32u;
        InterlockedOr(e_out[bp >> 5], e_mask[t] << (bp & 31u));
    }
#ifdef ABLATE_ATOMICS
    // Ablation build (FrCodecAblate=2): no per-value LDS atomic. e_out still receives the
    // header and the absolutes from other threads, so the coalesced flush below keeps its
    // shape and size.
    if (t == 0u) { e_out[0] |= z; }
#else
    if (t < cnt) {
        const uint w = (bl > width) ? 32u : width;
        if (w) {
            const uint w0 = bitpos >> 5, o = bitpos & 31u;
            InterlockedOr(e_out[w0], z << o);
            if (o + w > 32u) { InterlockedOr(e_out[w0 + 1u], z >> (32u - o)); }
        }
    }
#endif
    GroupMemoryBarrierWithGroupSync();

    // coalesced flush
    const uint words = (TileLen[tile] + 3u) / 4u;
#ifdef PACKED_WIRE
    const uint wb = PackedAlloc(tile, t, words);
    const uint wd = PackedDataByteOff(wb);
    for (uint k2 = t; k2 < words; k2 += 256u) {
        DstBytes.Store(wd + k2 * 4, e_out[k2]);
    }
#else
    for (uint k2 = t; k2 < words; k2 += 256u) {
        DstBytes.Store(tile * SlotWords * 4 + k2 * 4, e_out[k2]);
    }
#endif
}

// ---------------------------------------------------------------- decode -----
// groupshared scratch for the block-shaped decoder (HLSL requires file scope)

[numthreads(256, 1, 1)]
#ifdef PACKED_WIRE
void DecodePacked(uint3 gid : SV_GroupID, uint3 tid : SV_GroupThreadID)
#else
void Decode(uint3 gid : SV_GroupID, uint3 tid : SV_GroupThreadID)
#endif
{
    // one block (256 threads) per 16x16 tile: unpack in parallel, then rebuild
    // rows in order. No staging array, no per-byte loop, no within-row chain walk
    // longer than 16.
    const uint tile = gid.x;
    const uint t = tid.x;
    const uint tx = (tile % TilesX) * kTileW;
    const uint ty = (tile / TilesX) * kTileH;
    const uint pw = min(kTileW, W - tx);
    const uint ph = min(kTileH, H - ty);
#ifdef PACKED_WIRE
    const uint tiles_ = TilesX * TilesY;
    const uint off_ = SrcBytes.Load(16u + tile * 4u);
    const uint base = 16u + tiles_ * 8u + off_ * 4u;
#else
    const uint base = tile * SlotWords * 4;
#endif
    const uint hdr = SrcBytes.Load(base);
#ifdef TILE_DELTA
    if ((hdr & 0x100u) != 0u) { return; }   // 与上一帧相同的 tile：保留 Dst 里的上一帧内容
#endif
    const uint width = hdr & 0x3Fu;
    const uint mode = (hdr >> 6) & 0x3u;
    const uint cnt = pw * ph * NW - NW;

    if (mode == 2) {                                  // raw escape
        if (t < pw * ph) {
            const uint y = ty + (t / kTileW), x = tx + (t % kTileW);
            for (uint l = 0; l < NW; ++l) {
                stPix(y, x, SrcBytes.Load(base + 4 + (t * NW + l) * 4));
            }
        }
        return;
    }
    if (mode == 3) {                                  // sparse zero tile
        if (t < pw * ph) {
            const uint y = ty + (t / kTileW), x = tx + (t % kTileW);
            for (uint l = 0; l < NW; ++l) { stPix(y, x, 0u); }
        }
        return;
    }

    const uint maskWords = (mode == 1) ? ((cnt + 31u) / 32u) : 0u;
    if (t < NW) { g_abs[t] = SrcBytes.Load(base + 4 + 4 * t); }
    if (mode == 1 && t < maskWords) { g_mask[t] = SrcBytes.Load(base + 4 + NW * 4 + 4 * t); }

    GroupMemoryBarrierWithGroupSync();

    // ---- phase 1: unpack all values in parallel via a block prefix sum of widths
    const uint K = (cnt + 255u) / 256u;
    uint myBits = 0u;
    for (uint j = 0; j < K; ++j) {
        const uint i = t * K + j;
        if (i < cnt) {
            const uint patch = (mode == 1) ? ((g_mask[i >> 5] >> (i & 31u)) & 1u) : 0u;
            myBits += patch ? 32u : width;
        }
    }
    g_scan[t] = myBits;
    GroupMemoryBarrierWithGroupSync();
    [unroll] for (uint st = 0u; st < 8u; ++st) {          // ping-pong: 1 barrier per step
        const uint off = 1u << st;
        const bool toB = ((st & 1u) == 0u);
        const uint add = (t >= off) ? (toB ? g_scan[t - off] : g_scan2[t - off]) : 0u;
        const uint val = (toB ? g_scan[t] : g_scan2[t]);
        if (toB) { g_scan2[t] = val + add; } else { g_scan[t] = val + add; }
        GroupMemoryBarrierWithGroupSync();
    }
    uint bitpos = 32u + NW * 32u + maskWords * 32u + ((t > 0) ? g_scan[t - 1] : 0u);
    for (uint j2 = 0; j2 < K; ++j2) {
        const uint i = t * K + j2;
        if (i < cnt) {
            const uint patch = (mode == 1) ? ((g_mask[i >> 5] >> (i & 31u)) & 1u) : 0u;
            const uint w = patch ? 32u : width;
            uint v = 0u;
            if (w) {
                const uint wi = bitpos >> 5, off2 = bitpos & 31u;
                v = SrcBytes.Load(base + wi * 4) >> off2;
                if (off2 + w > 32u) { v |= SrcBytes.Load(base + (wi + 1u) * 4) << (32u - off2); }
                if (w < 32u) { v &= ((1u << w) - 1u); }
            }
            g_z[i] = v;
            bitpos += w;
        }
    }
    GroupMemoryBarrierWithGroupSync();

    // ---- phase 2: three independent pieces instead of a 2D scan
    //   A) within-row cumulative sums   (all 256 threads in parallel)
    //   B) the column-0 chain           (one thread, 16 steps)
    //   C) value = col0[row] + rowsum   (all threads, one add)
    const uint c = t % kTileW, r = t / kTileW;
    // within-row inclusive scan (ping-pong, one barrier per step): the old version
    // summed up to 31 deltas serially, which cost AMD 4x more than NV
    for (uint l = 0; l < NW; ++l) {
        // column 0 is part of the g_col0 chain, so the row sum must start at c = 1
        g_rowsum[t * NW + l] = (c == 0u) ? 0u
            : unzigzag(g_z[((r * kTileW + c) - 1u) * NW + l]);
    }
    GroupMemoryBarrierWithGroupSync();
    [unroll] for (uint st = 0u; st < 5u; ++st) {          // kTileW = 32 -> 5 steps
        const uint off = 1u << st;
        const bool toB = ((st & 1u) == 0u);
        for (uint l = 0; l < NW; ++l) {
            const uint add = (c >= off) ? (toB ? g_rowsum[(t - off) * NW + l]
                                               : g_rowsum2[(t - off) * NW + l]) : 0u;
            const uint val = (toB ? g_rowsum[t * NW + l] : g_rowsum2[t * NW + l]);
            if (toB) { g_rowsum2[t * NW + l] = val + add; } else { g_rowsum[t * NW + l] = val + add; }
        }
        GroupMemoryBarrierWithGroupSync();
    }
    // 5 steps end in g_rowsum2 (odd number of flips: 0->B,1->A,2->B,3->A,4->B)

    if (t == 0u) {                                 // B: 16-element chain down column 0
        for (uint l = 0; l < NW; ++l) {
            uint acc = mono(g_abs[l]);
            g_col0[l] = acc;
            for (uint rr = 1u; rr < ph; ++rr) {
                acc += unzigzag(g_z[(rr * kTileW - 1u) * NW + l]);
                g_col0[rr * NW + l] = acc;
            }
        }
    }
    GroupMemoryBarrierWithGroupSync();
    if (c < pw && r < ph) {                        // C: combine and store
        const uint y = ty + r, x = tx + c;
        for (uint l = 0; l < NW; ++l) {
            const uint v = g_col0[r * NW + l] + g_rowsum2[t * NW + l];
            stPix(y, x, unmono(v));
        }
    }
}
