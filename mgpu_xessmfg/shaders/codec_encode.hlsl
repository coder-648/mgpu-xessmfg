// ============================================================================
//  shaders/codec_encode.hlsl   （13：depth 32x8 tile 无损编码，mode 0/1/2）
//  P2-4 决策 B：默认 MGPU_CODEC=0（纹理槽），本 shader 仅实验路径使用。
// ============================================================================
Texture2D<uint> Src : register(t0);
RWByteAddressBuffer Dst : register(u0);
cbuffer C : register(b0) { uint W; uint H; };
groupshared uint s_mode; groupshared uint s_fit; groupshared uint s_v[256];

[numthreads(256,1,1)]
void main(uint3 gid : SV_GroupID, uint tid : SV_GroupThreadID) {
    const uint tx = (W + 31u) / 32u;
    const uint bx = gid.x % tx, by = gid.x / tx;
    const int2 p = int2(int(bx) * 32 + int(tid % 32u), int(by) * 8 + int(tid / 32u));
    uint v = 0u;
    if (p.x < int(W) && p.y < int(H)) { v = Src.Load(int3(p, 0)).r; }
    if (tid == 0u) { s_mode = 2u; s_fit = 1u; }
    GroupMemoryBarrierWithGroupSync();
    s_v[tid] = v;
    GroupMemoryBarrierWithGroupSync();
    if (tid == 0u) {
        bool same = true;
        for (uint i = 1u; i < 256u; ++i) { if (s_v[i] != s_v[0]) { same = false; break; } }
        if (same) { s_mode = 1u; }
    }
    GroupMemoryBarrierWithGroupSync();
    if (tid > 0u) {
        int d = int(s_v[tid] - s_v[tid - 1u]);
        if (d < -32768 || d > 32767) { InterlockedAnd(s_fit, 0u); }
    }
    GroupMemoryBarrierWithGroupSync();
    if (s_mode == 2u && s_fit == 0u) { if (tid == 0u) { s_mode = 0u; } }
    GroupMemoryBarrierWithGroupSync();
    const uint base = gid.x * 264u * 4u;
    if (tid == 0u) { Dst.Store(base, s_mode); }
    if (s_mode == 1u) { if (tid == 0u) { Dst.Store(base + 4u, s_v[0]); } return; }
    if (s_mode == 2u) {
        if (tid == 0u) { Dst.Store(base + 4u, s_v[0]); }
        if (tid < 127u) {
            const uint i0 = 1u + tid * 2u, i1 = i0 + 1u;
            const int d0 = (i0 < 256u) ? int(s_v[i0] - s_v[i0 - 1u]) : 0;
            const int d1 = (i1 < 256u) ? int(s_v[i1] - s_v[i1 - 1u]) : 0;
            Dst.Store(base + 8u + tid * 4u, (uint(d0) & 0xFFFFu) | ((uint(d1) & 0xFFFFu) << 16));
        }
        return;
    }
    Dst.Store(base + 4u + tid * 4u, s_v[tid]);
}
