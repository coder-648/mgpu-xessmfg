// ============================================================================
//  codec_decode_ui.hlsl  （canonical，并行 scan 解码）
// ============================================================================
ByteAddressBuffer Src : register(t0);
RWTexture2D<float4> Dst : register(u0);
cbuffer C : register(b0) { uint W; uint H; };
groupshared int s_scan[256];

[numthreads(256,1,1)] void main(uint3 gid : SV_GroupID, uint tid : SV_GroupThreadID) {
    const uint tx=(W+31u)/32u; const uint bx=gid.x%tx, by=gid.x/tx;
    const uint base=gid.x*264u*4u;
    // ⚡ 并行 delta 解码（Hillis-Steele inclusive scan，8 步）：
    //   旧实现是 thread0 串行 127 步依赖读，AMD 上实测 6~18ms/帧
    //   （lock_frame 的 LOSSLESS_TRANSPORT §15.7 也记录过"AMD 解码 5.3× NV"）。
    const uint mode = Src.Load(base);
    uint v = 0u;
    if (mode == 0u) {
        v = Src.Load(base + 4u + tid * 4u);
    } else if (mode == 1u) {
        v = Src.Load(base + 4u);
    } else if (mode == 3u) {
        v = 0u;                                   // 稀疏空 tile
    } else {
        const uint seed = Src.Load(base + 4u);
        int d = 0;
        if (tid > 0u) {
            const uint k = tid - 1u;               // 第 tid 个像素的增量
            const uint pk = Src.Load(base + 8u + (k >> 1u) * 4u);
            d = (k & 1u) ? (int(pk) >> 16) : (int(pk << 16) >> 16);
        }
        int acc = d;
        s_scan[tid] = acc;
        GroupMemoryBarrierWithGroupSync();
        [unroll] for (uint off = 1u; off < 256u; off <<= 1u) {
            const int prev = (tid >= off) ? s_scan[tid - off] : 0;
            GroupMemoryBarrierWithGroupSync();
            acc += prev;
            s_scan[tid] = acc;
            GroupMemoryBarrierWithGroupSync();
        }
        v = uint(int(seed) + acc);
    }
    GroupMemoryBarrierWithGroupSync();
    const int2 p=int2(int(bx)*32+int(tid%32u), int(by)*8+int(tid/32u));
    if(p.x>=int(W)||p.y>=int(H)) return;
    const uint v0=v;
    Dst[p]=float4(float(v0&0x3FFu)/1023.0f, float((v0>>10u)&0x3FFu)/1023.0f,
                  float((v0>>20u)&0x3FFu)/1023.0f, float((v0>>30u)&0x3u)/3.0f);
}
