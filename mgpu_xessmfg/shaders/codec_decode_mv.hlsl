// ============================================================================
//  shaders/codec_decode_mv.hlsl  （canonical：码流 -> MV R16G16_FLOAT）
//  typed 解码：直接写 float2（half 由 f16 码字还原，往返无损）。
// ============================================================================
ByteAddressBuffer Src : register(t0);
RWTexture2D<float2> Dst : register(u0);
cbuffer C : register(b0) { uint W; uint H; };
groupshared uint s_mode; groupshared int s_scan[256];
float h2f(uint h) { const uint s=(h>>15u)&1u; const uint e=(h>>10u)&0x1Fu; const uint m=h&0x3FFu; float v;
    if(e==0u){ v=(float(m)/1024.0f)*exp2(-14.0f); } else { v=(1.0f+float(m)/1024.0f)*exp2(float(int(e))-15.0f); }
    return (s!=0u)?-v:v; }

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
    const uint v0 = v;
    Dst[p]=float2(h2f(v0&0xFFFFu), h2f((v0>>16u)&0xFFFFu));
}
