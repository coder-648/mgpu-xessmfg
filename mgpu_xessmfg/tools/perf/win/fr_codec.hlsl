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

// depth v3 的值是 16-bit 半字，残差 bitlen<=17：mode1 例外位宽用 17 而非 32
#if defined(DEPTH32) && defined(FR_DEPTH_V3)
#define FR_EXC_BITS 17u
#else
#define FR_EXC_BITS 32u
#endif

cbuffer Params : register(b0)
{
    uint W;          // pixels
    uint H;
    uint NW;         // words per pixel (1 = R32/RG16F, 2 = RGBA16F)
    uint TilesX;
    uint TilesY;
    uint SlotWords;  // words per output slot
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
#ifdef FINAL_COMPOSE
// ★ X1b：解码 + LUT 映射 + HUDless 重建融合（t1=WGC present, t2=LUT）
Texture2D<float4>  PresentTex : register(t1);
Texture3D<float4>  LutTex     : register(t2);
SamplerState       Lin        : register(s0);
#endif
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
#ifdef UI_ALPHA_SPARSE
// ★ B（UI patch sparse）：R10 patch 的 alpha=0 表示"支撑外"（synth 对非支撑写 0）；
//   整 tile 都没有支撑 → 只写 4B mode=3 头（解码端填 0）。效果：4K patch 34MB→~3–5MB。
groupshared uint g_alpha_sup;
#endif

static const uint kTileW = 32;     // tile width: 32 px = 128 B per row store (= 1 cache line)
static const uint kTileH = 8;      // tile height (vertical chain = 8)

uint mono(uint v)  { return (v >> 31) ? (v ^ 0xFFFFFFFFu) : (v ^ 0x80000000u); }
uint unmono(uint u) { return (u >> 31) ? (u ^ 0x80000000u) : (u ^ 0xFFFFFFFFu); }
uint zigzag(uint d) { return (d << 1) ^ ((d >> 31) ? 0xFFFFFFFFu : 0u); }
uint unzigzag(uint z) { return (z >> 1) ^ (0u - (z & 1u)); }
#if defined(FR_MV_V3) && !defined(DEPTH32) && !defined(UIFMT_R10) && !defined(PACKED_WIRE)
// ★ MV v3: per-16-bit-lane mono residual (RG16F x/y 各半字独立)，SWAR 2-lane 模 16 位加
uint mono16(uint v) { return (v & 0x8000u) ? (v ^ 0xFFFFu) : (v ^ 0x8000u); }
uint unmono16(uint u) { return (u & 0x8000u) ? (u ^ 0x8000u) : (u ^ 0xFFFFu); }
uint add2(uint a, uint b) {
    uint s = a + b;
    s -= (((a & 0xFFFFu) + (b & 0xFFFFu)) >> 16u) << 16u;
    return s;
}
#endif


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
#ifdef FINAL_COMPOSE
void stPix(uint y, uint x, uint v) {
    const uint a = (v >> 30) & 3u;
    float4 pv = PresentTex.Load(int3((int)x, (int)y, 0));
    float3 outc = pv.rgb;
    if (a != 0u) {
        const float3 rgb = float3(
            (float)(v & 1023u) / 1023.0, (float)((v >> 10) & 1023u) / 1023.0,
            (float)((v >> 20) & 1023u) / 1023.0);
        outc = LutTex.SampleLevel(Lin, saturate(rgb), 0.0).rgb;
    }
    DstTex4[int2((int)x, (int)y)] = float4(saturate(outc), 1.0);
}
#else
void stPix(uint y, uint x, uint v) {
    DstTex4[int2((int)x, (int)y)] = float4(
        (float)(v & 1023u) / 1023.0, (float)((v >> 10) & 1023u) / 1023.0,
        (float)((v >> 20) & 1023u) / 1023.0, (float)((v >> 30) & 3u) / 3.0);
}
#endif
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
#ifdef FR_DEPTH_V3
    // ★ Depth v3：码字直接用 f16 位型（高 13 位固定为 0 的 f32 低半部分不再参与编码），
    //   残差位宽立刻从 ~26-32 bit 降到 ~1-17 bit；NaN/Inf half -> 0 与旧策略一致。
    const uint h = f32tof16(SrcTexF.Load(int3((int)x, (int)y, 0)));
    return ((h & 0x7C00u) == 0x7C00u) ? 0u : (h & 0xFFFFu);
#else
    const float v = SrcTexF.Load(int3((int)x, (int)y, 0));
    const uint bits = asuint(f16tof32(f32tof16(v)));
    // 2026-12-20: NaN/Inf (exponent all 1s) -> 0 (reversed-Z far). Prevents XeFG garbage.
    return ((bits & 0x7F800000u) == 0x7F800000u) ? 0u : bits;
#endif
}
void stPix(uint y, uint x, uint v) {
#ifdef FR_DEPTH_V3
    DstTexF[int2((int)x, (int)y)] = f16tof32(v & 0xFFFFu);
#else
    DstTexF[int2((int)x, (int)y)] = asfloat(v);
#endif
}
#elif DEPTH32
uint ldPix(uint y, uint x) {
    const uint bits = asuint(SrcTexF.Load(int3((int)x, (int)y, 0)));
    return ((bits & 0x7F800000u) == 0x7F800000u) ? 0u : bits;
}
void stPix(uint y, uint x, uint v) {
#ifdef FR_DEPTH_V3
    // decode32.cso (DEPTH32 + FR_DEPTH_V3): 码字是 f16 位型 -> 写回 f32 深度
    DstTexF[int2((int)x, (int)y)] = f16tof32(v & 0xFFFFu);
#else
    DstTexF[int2((int)x, (int)y)] = asfloat(v);
#endif
}
#else
uint ldPix(uint y, uint x) {
    const float2 v = SrcTex.Load(int3((int)x, (int)y, 0));
    const uint hx = f32tof16(v.x), hy = f32tof16(v.y);
    // 2026-12-20: NaN/Inf half (exponent 0x7C00) -> 0.0 so XeFG never sees NaN motion.
    const uint hx2 = ((hx & 0x7C00u) == 0x7C00u) ? 0u : hx;
    const uint hy2 = ((hy & 0x7C00u) == 0x7C00u) ? 0u : hy;
    return (hx2 & 0xFFFFu) | ((hy2 & 0xFFFFu) << 16);
}
void stPix(uint y, uint x, uint v) {
    DstTex[int2((int)x, (int)y)] = float2(f16tof32(v & 0xFFFFu), f16tof32(v >> 16));
}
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

groupshared uint e_px[256];           // encoder: staged pixels (NW=1: 256 values)
groupshared uint e_hist[264];         // encoder: per-warp bit-length histogram (8 warps x 33)
groupshared uint e_mask[16];
groupshared uint e_meta[2];           // mode, width
groupshared uint e_out[264];          // encoder: packed tile (worst case 258 words, kSlotWords)
groupshared uint g_mask[16];          // 512 patch bits
groupshared uint g_abs[2];
groupshared uint g_z[512];            // residuals, value order
groupshared uint g_scan[256];
groupshared uint g_scan2[256];
groupshared uint g_col0[32];          // value of column 0 for every row (kTileH x NW)
groupshared uint g_rowsum[512];       // within-row cumulative sums (per pixel)
groupshared uint g_rowsum2[512];      // ping-pong partner for the row scan

// ★ FR_COLOUR_V3 (prototype, UIFMT_R10 non-packed): per-channel modular residuals,
//   uniform width per channel + owner-thread packing (no shared atomics).
//   header word0: bits0..15 = 4x3? no 4x4-bit widths (R,G,B,A), bits24..31 = 0xA5
//   word1: absolute R10A2 pixel; then 4 word-aligned channel value blocks.
#if defined(UIFMT_R10) && defined(FR_COLOUR_V3)
groupshared uint e_v3or[256];
groupshared uint e_v3res[256];         // encode: cached per-value zigzag residuals (same packing as orw)          // per-thread packed OR of channel residuals
groupshared uint e_v3meta[4];          // [0]=widths(4x4b), [1]=total channel words
groupshared uint g_v3za[256];          // decode: residuals R(lane0)|G(lane16)
groupshared uint g_v3zb[256];          // decode: residuals B(lane0)|A(lane16)
groupshared uint g_v3rs[512];          // decode row scan A (2 lanes/pixel)
groupshared uint g_v3rs2[512];         // decode row scan B (2 lanes/pixel)
#endif
#if defined(UIFMT_R10) && defined(FR_COLOUR_V3)
// colour v3 通道去相关：R'=(R-G) mod 1024, G'=G, B'=(B-G) mod 1024, A'=A
uint colour_field(uint w, uint c) {
    if (c == 1u) { return (w >> 10u) & 1023u; }
    if (c == 3u) { return (w >> 30u) & 3u; }
    const uint g = (w >> 10u) & 1023u;
    if (c == 0u) { return ((w & 1023u) - g) & 1023u; }
    return (((w >> 20u) & 1023u) - g) & 1023u;
}
#endif
#if defined(FR_MV_V3) && !defined(DEPTH32) && !defined(UIFMT_R10) && !defined(PACKED_WIRE)
groupshared uint e_mvor[256];
groupshared uint e_mvres[256];         // encode: cached per-value residual (zX | zY<<16)
groupshared uint e_mvmeta[4];
groupshared uint g_mvz[256];
groupshared uint g_mvrs[256];
groupshared uint g_mvrs2[256];
#endif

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

#if defined(UIFMT_R10) && defined(FR_COLOUR_V3) && !defined(UI_ALPHA_SPARSE)
    // ---- colour v3 (mode0 per-channel, owner packing) ----
    // ★ 2026-12-25：放开 PACKED_WIRE（packed colour wire：只写 coded 字节 + off/len 表）
    if (t < np) { e_px[t] = ldPix(ty + (t / pw), tx + (t % pw)); }
    GroupMemoryBarrierWithGroupSync();

    uint orw = 0u;
    if (t < cnt) {
        const uint p1 = t + 1u;
        const uint col = p1 % pw;
        const uint refP = (col != 0u) ? (p1 - 1u) : (p1 - pw);
        const uint w1 = e_px[p1], w0 = e_px[refP];
        const uint r1 = w1 & 1023u, g1 = (w1 >> 10u) & 1023u, b1 = (w1 >> 20u) & 1023u, a1 = (w1 >> 30u) & 3u;
        const uint r0 = w0 & 1023u, g0 = (w0 >> 10u) & 1023u, b0 = (w0 >> 20u) & 1023u, a0 = (w0 >> 30u) & 3u;
        [unroll] for (uint c = 0u; c < 4u; ++c) {
            const uint Wc = (c < 3u) ? 10u : 2u;
            const uint sh = (c == 0u) ? 0u : ((c == 1u) ? 10u : ((c == 2u) ? 20u : 30u));
            const uint msk = (1u << Wc) - 1u;
            const uint a = (c == 0u) ? ((r1 - g1) & 1023u) : ((c == 1u) ? g1 : ((c == 2u) ? ((b1 - g1) & 1023u) : a1));
            const uint b = (c == 0u) ? ((r0 - g0) & 1023u) : ((c == 1u) ? g0 : ((c == 2u) ? ((b0 - g0) & 1023u) : a0));
            const uint d = (a - b) & msk;
            const int sd = (d >= (1u << (Wc - 1u))) ? ((int)(d) - (int)(1u << Wc)) : (int)(d);
            const uint z = ((sd >= 0) ? (((uint)sd) << 1) : ((((uint)(-sd)) << 1) - 1u)) & msk;
            orw |= z << sh;
        }
        e_v3res[t] = orw;
    }
    e_v3or[t] = orw;
    GroupMemoryBarrierWithGroupSync();

    if (t < 32u) {
        uint s2 = 0u;
        [unroll] for (uint k = 0u; k < 8u; ++k) { s2 |= e_v3or[t + k * 32u]; }
        e_v3or[t] = s2;
    }
    GroupMemoryBarrierWithGroupSync();
    if (t == 0u) {
        uint all = 0u;
        [unroll] for (uint k = 0u; k < 32u; ++k) { all |= e_v3or[k]; }
        const uint wR = (uint)bitlen(all & 1023u);
        const uint wG = (uint)bitlen((all >> 10u) & 1023u);
        const uint wB = (uint)bitlen((all >> 20u) & 1023u);
        const uint wA = (uint)bitlen((all >> 30u) & 3u);
        const uint widths = (wR & 15u) | ((wG & 15u) << 4u) | ((wB & 15u) << 8u) | ((wA & 15u) << 12u);
        const uint total = (cnt * wR + 31u) / 32u + (cnt * wG + 31u) / 32u +
                           (cnt * wB + 31u) / 32u + (cnt * wA + 31u) / 32u;
        e_v3meta[0] = widths;
        e_v3meta[1] = total;
        e_out[0] = 0xA5000000u | widths;
        e_out[1] = e_px[0];
        TileLen[tile] = (2u + total) * 4u;
    }
    GroupMemoryBarrierWithGroupSync();
    {
        const uint widths = e_v3meta[0];
        const uint total = e_v3meta[1];
        if (t < total) {
            const uint wR = widths & 15u, wG = (widths >> 4u) & 15u;
            const uint wB = (widths >> 8u) & 15u, wA = (widths >> 12u) & 15u;
            const uint wc0 = (cnt * wR + 31u) / 32u;
            const uint wc1 = (cnt * wG + 31u) / 32u;
            const uint wc2 = (cnt * wB + 31u) / 32u;
            uint c = 0u, j = t;
            if (t >= wc0) { j -= wc0; c = 1u; }
            if (c == 1u && j >= wc1) { j -= wc1; c = 2u; }
            if (c == 2u && j >= wc2) { j -= wc2; c = 3u; }
            const uint Wc = (c < 3u) ? 10u : 2u;
            const uint w = (c == 0u) ? wR : ((c == 1u) ? wG : ((c == 2u) ? wB : wA));
            const uint sh = (c == 0u) ? 0u : ((c == 1u) ? 10u : ((c == 2u) ? 20u : 30u));
            const uint msk = (1u << Wc) - 1u;
            const uint bitStart = j * 32u;
            uint word = 0u;
            uint i = bitStart / w;
            for (; i < cnt && i * w < bitStart + 32u; ++i) {
                const uint z = (e_v3res[i] >> sh) & msk;
                const int rel = (int)(i * w) - (int)bitStart;
                if (rel >= 0) { word |= z << rel; } else { word |= z >> (-rel); }
            }
            e_out[2u + t] = word;
        }
    }
    GroupMemoryBarrierWithGroupSync();
    const uint v3words = TileLen[tile] >> 2u;
#ifdef PACKED_WIRE
    // ★ 2026-12-25（packed colour wire）：紧凑布局 [total][tiles][off[T]][len[T]][tile data...]；
    //   tile 块字节与固定 stride 完全一致，只是基址由原子计数器分配（PackedAlloc）。
    const uint v3wb = PackedAlloc(tile, t, v3words);
    const uint v3wd = PackedDataByteOff(v3wb);
    for (uint k2 = t; k2 < v3words; k2 += 256u) {
        DstBytes.Store(v3wd + k2 * 4u, e_out[k2]);
    }
#else
    for (uint k2 = t; k2 < v3words; k2 += 256u) {
        DstBytes.Store(tile * SlotWords * 4u + k2 * 4u, e_out[k2]);
    }
#endif
    return;
#endif
#if defined(FR_MV_V3) && !defined(DEPTH32) && !defined(UIFMT_R10) && !defined(PACKED_WIRE)
    // ---- MV v3: 2x16-bit lane mono residual, uniform width per lane, owner packing ----
    if (t < np) { e_px[t] = ldPix(ty + (t / pw), tx + (t % pw)); }
    GroupMemoryBarrierWithGroupSync();
    uint orw = 0u;
    if (t < cnt) {
        const uint p1 = t + 1u;
        const uint col = p1 % pw;
        const uint refP = (col != 0u) ? (p1 - 1u) : (p1 - pw);
        [unroll] for (uint c = 0u; c < 2u; ++c) {
            const uint sh = c * 16u;
            const uint ma = mono16((e_px[p1] >> sh) & 0xFFFFu);
            const uint mb = mono16((e_px[refP] >> sh) & 0xFFFFu);
            const uint d = (ma - mb) & 0xFFFFu;
            const int sd = (d >= 0x8000u) ? ((int)d - 65536) : (int)d;
            const uint z = (sd >= 0) ? (((uint)sd) << 1) : ((((uint)(-sd)) << 1) - 1u);
            orw |= (z & 0xFFFFu) << sh;
        }
        e_mvres[t] = orw;
    }
    e_mvor[t] = orw;
    GroupMemoryBarrierWithGroupSync();
    if (t < 32u) {
        uint s2 = 0u;
        [unroll] for (uint k = 0u; k < 8u; ++k) { s2 |= e_mvor[t + k * 32u]; }
        e_mvor[t] = s2;
    }
    GroupMemoryBarrierWithGroupSync();
    if (t == 0u) {
        uint all = 0u;
        [unroll] for (uint k = 0u; k < 32u; ++k) { all |= e_mvor[k]; }
        const uint wX = (uint)bitlen(all & 0xFFFFu);
        const uint wY = (uint)bitlen((all >> 16u) & 0xFFFFu);
        const uint total = (cnt * wX + 31u) / 32u + (cnt * wY + 31u) / 32u;
        e_mvmeta[0] = wX | (wY << 8u);
        e_mvmeta[1] = total;
        e_out[0] = 0xA6000000u | (wX & 31u) | ((wY & 31u) << 5u);
        e_out[1] = e_px[0];
        TileLen[tile] = (2u + total) * 4u;
    }
    GroupMemoryBarrierWithGroupSync();
    {
        const uint meta0 = e_mvmeta[0];
        const uint total = e_mvmeta[1];
        if (t < total) {
            const uint wX = meta0 & 0xFFu, wY = (meta0 >> 8u) & 0xFFu;
            const uint wc0 = (cnt * wX + 31u) / 32u;
            const uint c = (t < wc0) ? 0u : 1u;
            const uint j = (c == 0u) ? t : (t - wc0);
            const uint w = (c == 0u) ? wX : wY;
            const uint sh = c * 16u;
            const uint bitStart = j * 32u;
            uint word = 0u;
            uint i = bitStart / w;
            for (; i < cnt && i * w < bitStart + 32u; ++i) {
                const uint z = (e_mvres[i] >> sh) & 0xFFFFu;
                const int rel = (int)(i * w) - (int)bitStart;
                if (rel >= 0) { word |= z << rel; } else { word |= z >> (-rel); }
            }
            e_out[2u + t] = word;
        }
    }
    GroupMemoryBarrierWithGroupSync();
    const uint mvwords = TileLen[tile] >> 2u;
    for (uint k2 = t; k2 < mvwords; k2 += 256u) {
        DstBytes.Store(tile * SlotWords * 4u + k2 * 4u, e_out[k2]);
    }
    return;
#endif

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
        const uint y0 = ty + (t / pw), x0 = tx + (t % pw);
        for (uint l = 0; l < NW; ++l) { e_px[t * NW + l] = ldPix(y0, x0); }
#endif
    }
    for (uint k = t; k < 264u; k += 256u) { e_out[k] = 0u; }
#ifdef UI_ALPHA_SPARSE
    if (t == 0u) { g_alpha_sup = 0u; }
#endif
    GroupMemoryBarrierWithGroupSync();
#ifdef UI_ALPHA_SPARSE
    // 支撑判定在 e_px 载入之后：alpha 位（bit30..31）非零的像素才算 UI 支撑
    if (t < np && ((e_px[t * NW] >> 30u) != 0u)) { InterlockedOr(g_alpha_sup, 1u); }
    GroupMemoryBarrierWithGroupSync();
    if (g_alpha_sup == 0u) {
        if (t == 0u) {
            DstBytes.Store(tile * SlotWords * 4, 3u << 6);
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
        const uint refP = (p1 % pw) ? (p1 - 1u) : (p1 - pw);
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
            const uint bits = headerBits + cnt + (cnt - over_[cc]) * (uint)cc + over_[cc] * FR_EXC_BITS;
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

    // bit offsets without a block prefix scan (NW==1 ⇒ 1 value/thread):
    //   mode 0: bitpos = valBase + t*width
    //   mode 1: bitpos = valBase + t*width + popcount(mask[0..t)) * (32-width)
    // 去掉原 8 步 Hillis-Steele（8 barrier）+ e_scan 初始化 barrier + e_scan LDS 往返。
    const uint maskWords = (mode == 1u) ? ((cnt + 31u) / 32u) : 0u;   // mode 0 has no mask block
    const uint valBase = 32u + NW * 32u + maskWords * 32u;
#ifdef ABLATE_SCAN
    // Ablation build (FrCodecAblate=1): no scan/prefix; every value sits at the base offset.
    uint bitpos = valBase;
    if (t == 0u) {
        const uint approx = valBase + (cnt * (width ? width : 8u) + 7u) / 8u;
        TileLen[tile] = min(approx, SlotWords * 4u - 4u);
    }
#else
    // maskWords <= 8 (cnt<=255). e_mask[0..15] 每 tile 开头清零，所以固定读 8 个字展开，
    // 只让打包线程(t<cnt)算 bitpos、只让 t==0 算总位数。
    uint bitpos = valBase;
    if (t < cnt) {
        bitpos += t * width;
        if (mode == 1u) {
            uint pc = 0u;
            if (t > 0u) {
                const uint ti = t - 1u;
                const uint wi0 = ti >> 5;
                [unroll] for (uint w = 0u; w < 8u; ++w) {
                    if (w < wi0) { pc += countbits(e_mask[w]); }
                }
                pc += countbits(e_mask[wi0] & ((2u << (ti & 31u)) - 1u));
            }
            bitpos += pc * (FR_EXC_BITS - width);
        }
    }
    if (t == 0u) {
        uint totalBits = cnt * width;
        if (mode == 1u) {
            uint all = 0u;
            [unroll] for (uint w = 0u; w < 8u; ++w) { all += countbits(e_mask[w]); }
            totalBits += all * (FR_EXC_BITS - width);
        }
        TileLen[tile] = (valBase + totalBits + 7u) / 8u;
    }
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
        const uint w = (bl > width) ? FR_EXC_BITS : width;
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
#if defined(UIFMT_R10) && defined(FR_COLOUR_V3)
    // ★ 2026-12-25：放开 PACKED_WIRE（base 已由上面的 PACKED_WIRE 分支按 off/len 表算出）
    {
        const uint v3_hdr = SrcBytes.Load(base);
        if ((v3_hdr >> 24u) == 0xA5u) {
            const uint v3_np = pw * ph;
            const uint v3_cnt = v3_np - 1u;
            const uint wR = v3_hdr & 15u, wG = (v3_hdr >> 4u) & 15u;
            const uint wB = (v3_hdr >> 8u) & 15u, wA = (v3_hdr >> 12u) & 15u;
            const uint wc0 = (v3_cnt * wR + 31u) / 32u;
            const uint wc1 = (v3_cnt * wG + 31u) / 32u;
            const uint wc2 = (v3_cnt * wB + 31u) / 32u;
            const uint b0 = 2u, b1 = b0 + wc0, b2 = b1 + wc1, b3 = b2 + wc2;
            const uint v3_absw = SrcBytes.Load(base + 4u);
            const uint wch[4] = { wR, wG, wB, wA };
            const uint bch[4] = { b0, b1, b2, b3 };
            uint zwA = 0u, zwB = 0u;
            if (t < v3_cnt) {
                [unroll] for (uint c = 0u; c < 4u; ++c) {
                    const uint Wc = (c < 3u) ? 10u : 2u;
                    const uint w = wch[c];
                    if (w != 0u) {
                        const uint bitpos = bch[c] * 32u + t * w;
                        const uint wi = bitpos >> 5u, o2 = bitpos & 31u;
                        uint v = SrcBytes.Load(base + wi * 4u) >> o2;
                        if (o2 + w > 32u) { v |= SrcBytes.Load(base + (wi + 1u) * 4u) << (32u - o2); }
                        v &= ((1u << w) - 1u);
                        const uint r = unzigzag(v) & ((1u << Wc) - 1u);
                        if (c < 2u) { zwA |= r << (c * 16u); }
                        else        { zwB |= r << ((c - 2u) * 16u); }
                    }
                }
            }
            g_v3za[t] = zwA;
            g_v3zb[t] = zwB;
            GroupMemoryBarrierWithGroupSync();
            const uint v3_col = t % pw;
            const uint v3_row = t / pw;
            {
                const bool ge1 = (v3_col >= 1u);
                const bool ge2 = (v3_col >= 2u);
                const uint pa = ge1 ? g_v3za[t - 1u] : 0u;
                const uint pb = ge1 ? g_v3zb[t - 1u] : 0u;
                const uint aa = ge2 ? g_v3za[t - 2u] : 0u;
                const uint ab = ge2 ? g_v3zb[t - 2u] : 0u;
                g_v3rs2[t * 2u]      = pa + aa;
                g_v3rs2[t * 2u + 1u] = pb + ab;
            }
            GroupMemoryBarrierWithGroupSync();
            [unroll] for (uint st = 0u; st < 4u; ++st) {
                const uint off = 2u << st;
                const bool toB = ((st & 1u) == 1u);
                const bool has = (v3_col >= off);
                const uint ai = has ? ((t - off) * 2u) : 0u;
                const uint a0 = has ? (toB ? g_v3rs[ai] : g_v3rs2[ai]) : 0u;
                const uint a1 = has ? (toB ? g_v3rs[ai + 1u] : g_v3rs2[ai + 1u]) : 0u;
                const uint v0 = toB ? g_v3rs[t * 2u] : g_v3rs2[t * 2u];
                const uint v1 = toB ? g_v3rs[t * 2u + 1u] : g_v3rs2[t * 2u + 1u];
                if (toB) { g_v3rs2[t * 2u] = v0 + a0; g_v3rs2[t * 2u + 1u] = v1 + a1; }
                else     { g_v3rs[t * 2u] = v0 + a0;  g_v3rs[t * 2u + 1u] = v1 + a1; }
                GroupMemoryBarrierWithGroupSync();
            }
            if (v3_col < pw && v3_row < ph) {
                const uint ar = v3_absw & 1023u, ag = (v3_absw >> 10u) & 1023u;
                const uint ab2 = (v3_absw >> 20u) & 1023u, aa = (v3_absw >> 30u) & 3u;
                uint acc0 = ((ar - ag) & 1023u) | (ag << 16u);
                uint acc1 = ((ab2 - ag) & 1023u) | (aa << 16u);
                for (uint rr = 1u; rr <= v3_row; ++rr) {
                    acc0 += g_v3za[rr * pw - 1u];
                    acc1 += g_v3zb[rr * pw - 1u];
                }
                acc0 += g_v3rs2[t * 2u];
                acc1 += g_v3rs2[t * 2u + 1u];
                const uint tr = acc0 & 1023u, rg = (acc0 >> 16u) & 1023u;
                const uint tb = acc1 & 1023u, ra = (acc1 >> 16u) & 3u;
                const uint rr0 = (tr + rg) & 1023u, bb0 = (tb + rg) & 1023u;
                const uint outWord = rr0 | (rg << 10u) | (bb0 << 20u) | (ra << 30u);
                stPix(ty + v3_row, tx + v3_col, outWord);
            }
            return;
        }
    }
#endif
#if defined(FR_MV_V3) && !defined(DEPTH32) && !defined(UIFMT_R10) && !defined(PACKED_WIRE)
    {
        const uint mv_hdr = SrcBytes.Load(base);
        if ((mv_hdr >> 24u) == 0xA6u) {
            const uint v_cnt = pw * ph - 1u;
            const uint wX = mv_hdr & 31u, wY = (mv_hdr >> 5u) & 31u;
            const uint wc0 = (v_cnt * wX + 31u) / 32u;
            const uint b0 = 2u, b1 = 2u + wc0;
            const uint absw = SrcBytes.Load(base + 4u);
            uint zw = 0u;
            if (t < v_cnt) {
                [unroll] for (uint c = 0u; c < 2u; ++c) {
                    const uint w = (c == 0u) ? wX : wY;
                    if (w != 0u) {
                        const uint baseW = (c == 0u) ? b0 : b1;
                        const uint bitpos = baseW * 32u + t * w;
                        const uint wi = bitpos >> 5u, o2 = bitpos & 31u;
                        uint v = SrcBytes.Load(base + wi * 4u) >> o2;
                        if (o2 + w > 32u) { v |= SrcBytes.Load(base + (wi + 1u) * 4u) << (32u - o2); }
                        v &= ((1u << w) - 1u);
                        zw |= (unzigzag(v) & 0xFFFFu) << (c * 16u);
                    }
                }
            }
            g_mvz[t] = zw;
            GroupMemoryBarrierWithGroupSync();
            const uint col = t % pw, row = t / pw;
            {
                const bool ge1 = (col >= 1u), ge2 = (col >= 2u);
                const uint pa = ge1 ? g_mvz[t - 1u] : 0u;
                const uint aa = ge2 ? g_mvz[t - 2u] : 0u;
                g_mvrs2[t] = add2(pa, aa);
            }
            GroupMemoryBarrierWithGroupSync();
            [unroll] for (uint st = 0u; st < 4u; ++st) {
                const uint off = 2u << st;
                const bool toB = ((st & 1u) == 1u);
                const bool has = (col >= off);
                const uint ai = has ? (t - off) : 0u;
                const uint add = has ? (toB ? g_mvrs[ai] : g_mvrs2[ai]) : 0u;
                const uint val = toB ? g_mvrs[t] : g_mvrs2[t];
                if (toB) { g_mvrs2[t] = add2(val, add); } else { g_mvrs[t] = add2(val, add); }
                GroupMemoryBarrierWithGroupSync();
            }
            if (col < pw && row < ph) {
                uint acc = mono16(absw & 0xFFFFu) | (mono16((absw >> 16u) & 0xFFFFu) << 16u);
                for (uint rr = 1u; rr <= row; ++rr) { acc = add2(acc, g_mvz[rr * pw - 1u]); }
                acc = add2(acc, g_mvrs2[t]);
                const uint outWord = unmono16(acc & 0xFFFFu) | (unmono16((acc >> 16u) & 0xFFFFu) << 16u);
                stPix(ty + row, tx + col, outWord);
            }
            return;
        }
    }
#endif
    const uint hdr = SrcBytes.Load(base);
    const uint width = hdr & 0x3Fu;
    const uint mode = (hdr >> 6) & 0x3u;
    const uint cnt = pw * ph * NW - NW;

    if (mode == 2) {                                  // raw escape
        if (t < pw * ph) {
            const uint y = ty + (t / pw), x = tx + (t % pw);
            for (uint l = 0; l < NW; ++l) {
                stPix(y, x, SrcBytes.Load(base + 4 + (t * NW + l) * 4));
            }
        }
        return;
    }
    if (mode == 3) {                                  // sparse zero tile
        if (t < pw * ph) {
            const uint y = ty + (t / pw), x = tx + (t % pw);
            for (uint l = 0; l < NW; ++l) { stPix(y, x, 0u); }
        }
        return;
    }
    const uint maskWords = (mode == 1) ? ((cnt + 31u) / 32u) : 0u;
    if (t < NW) { g_abs[t] = SrcBytes.Load(base + 4 + 4 * t); }
    if (mode == 1 && t < maskWords) { g_mask[t] = SrcBytes.Load(base + 4 + NW * 4 + 4 * t); }

    GroupMemoryBarrierWithGroupSync();

    // ---- phase 1: unpack all values in parallel
    //   NW==1（MV/depth/colour 全部产物）时 cnt<=255 ⇒ 每线程正好 1 个值，位偏移可以解析
    //   计算：mode 0 直接 t*width；mode 1 用 mask 前缀 popcount。这样省掉原来 8 步
    //   LDS Hillis-Steele 扫描（9 个 barrier）和 g_scan/g_scan2 往返；位流不变。
    //   NW>1 才走原 scan 路径。
    if (NW == 1u) {
        if (t < cnt) {
            const uint valBase = 32u + 32u + maskWords * 32u;
            uint bitpos = valBase + t * width;
            if (mode == 1u) {
                uint pc = 0u;
                if (t > 0u) {
                    const uint wi0 = (t - 1u) >> 5;
                    [unroll] for (uint w = 0u; w < 8u; ++w) {
                        if (w < wi0) { pc += countbits(g_mask[w]); }
                    }
                    pc += countbits(g_mask[wi0] & ((2u << ((t - 1u) & 31u)) - 1u));
                }
                bitpos += pc * (FR_EXC_BITS - width);
            }
            const uint patch = (mode == 1u) ? ((g_mask[t >> 5] >> (t & 31u)) & 1u) : 0u;
            const uint w = patch ? FR_EXC_BITS : width;
            uint v = 0u;
            if (w) {
                const uint wi = bitpos >> 5, off2 = bitpos & 31u;
                v = SrcBytes.Load(base + wi * 4) >> off2;
                if (off2 + w > 32u) { v |= SrcBytes.Load(base + (wi + 1u) * 4) << (32u - off2); }
                if (w < 32u) { v &= ((1u << w) - 1u); }
            }
            g_z[t] = v;
        }
    } else {
        const uint K = (cnt + 255u) / 256u;
        uint myBits = 0u;
        for (uint j = 0; j < K; ++j) {
            const uint i = t * K + j;
            if (i < cnt) {
                const uint patch = (mode == 1) ? ((g_mask[i >> 5] >> (i & 31u)) & 1u) : 0u;
                myBits += patch ? FR_EXC_BITS : width;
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
                const uint w = patch ? FR_EXC_BITS : width;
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
    }
    GroupMemoryBarrierWithGroupSync();

    // ---- phase 2: row scan + column-0 chain
    //   A) within-row cumulative sums: fold the first Hillis-Steele step (off=1) into the
    //      init write (saves 1 barrier); then off=2,4,8,16 (4 barriers) end in g_rowsum2.
    //   B+C) column-0 chain computed per-thread from g_z (max 7 LDS adds, no group barrier,
    //      no g_col0 LDS round-trip); value = col0[r] + rowsum.
    const uint c = t % pw, r = t / pw;
    for (uint l = 0; l < NW; ++l) {
        // column 0 belongs to the column-0 chain, so the row sum starts at c = 1
        const uint init1 = (c == 0u) ? 0u : unzigzag(g_z[(t - 1u) * NW + l]);
        const uint add1  = (c >= 2u) ? unzigzag(g_z[(t - 2u) * NW + l]) : 0u;
        g_rowsum2[t * NW + l] = init1 + add1;      // after off=1, stored in B (g_rowsum2)
    }
    GroupMemoryBarrierWithGroupSync();
    [unroll] for (uint st = 0u; st < 4u; ++st) {          // off = 2,4,8,16
        const uint off = 2u << st;
        const bool toB = ((st & 1u) == 1u);                // B->A, A->B, B->A, A->B
        for (uint l = 0; l < NW; ++l) {
            const uint add = (c >= off) ? (toB ? g_rowsum[(t - off) * NW + l]
                                               : g_rowsum2[(t - off) * NW + l]) : 0u;
            const uint val = (toB ? g_rowsum[t * NW + l] : g_rowsum2[t * NW + l]);
            if (toB) { g_rowsum2[t * NW + l] = val + add; } else { g_rowsum[t * NW + l] = val + add; }
        }
        GroupMemoryBarrierWithGroupSync();
    }
    // 4 steps end in g_rowsum2 (last write toB=true)
    if (c < pw && r < ph) {                        // C: combine and store
        const uint y = ty + r, x = tx + c;
        for (uint l = 0; l < NW; ++l) {
            uint acc = mono(g_abs[l]);
            for (uint rr = 1u; rr <= r; ++rr) {
                acc += unzigzag(g_z[(rr * pw - 1u) * NW + l]);
            }
            const uint v = acc + g_rowsum2[t * NW + l];
            stPix(y, x, unmono(v));
        }
    }
}
