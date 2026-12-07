// ============================================================================
//  shaders/codec_decode.hlsl   （13：depth 32x8 tile 无损解码，mode 0/1/2）
// ============================================================================
ByteAddressBuffer Src : register(t0);
RWTexture2D<uint> Dst : register(u0);
cbuffer C : register(b0) { uint W; uint H; };
groupshared uint s_mode; groupshared uint s_v[256];

[numthreads(256,1,1)]
void main(uint3 gid : SV_GroupID, uint tid : SV_GroupThreadID) {
    const uint tx = (W + 31u) / 32u;
    const uint bx = gid.x % tx, by = gid.x / tx;
    const uint base = gid.x * 264u * 4u;
    if (tid == 0u) {
        s_mode = Src.Load(base);
        if (s_mode == 0u) {
            for (uint i = 0u; i < 256u; ++i) { s_v[i] = Src.Load(base + 4u + i * 4u); }
        } else if (s_mode == 1u) {
            const uint v = Src.Load(base + 4u);
            for (uint i = 0u; i < 256u; ++i) { s_v[i] = v; }
        } else {
            s_v[0] = Src.Load(base + 4u);
            for (uint w = 0u; w < 127u; ++w) {
                const uint pk = Src.Load(base + 8u + w * 4u);
                const uint i0 = 1u + w * 2u, i1 = i0 + 1u;
                if (i0 < 256u) { s_v[i0] = s_v[i0 - 1u] + uint(int(pk << 16) >> 16); }
                if (i1 < 256u) { s_v[i1] = s_v[i1 - 1u] + uint(int(pk) >> 16); }
            }
        }
    }
    GroupMemoryBarrierWithGroupSync();
    const int2 p = int2(int(bx) * 32 + int(tid % 32u), int(by) * 8 + int(tid / 32u));
    if (p.x < int(W) && p.y < int(H)) { Dst[p] = s_v[tid]; }
}
