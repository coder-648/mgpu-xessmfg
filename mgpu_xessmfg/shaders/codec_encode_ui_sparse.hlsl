// ============================================================================
//  shaders/codec_encode_ui_sparse.hlsl
//  UI patch 的**稀疏**编码（照 lock_frame 的 fr_encode_ui_*_sparse）：
//   · patch 里 alpha=0 表示"支撑外"（synth 写的是 (0,0,0,0)）；
//   · 整 tile 都没有支撑 → **只写 4 字节 header**（mode 3），不写 264 字；
//   · 支撑 tile 走原来的 mode 0/1/2。
//  效果：4K 下 patch 码流从 ~34 MB/帧降到 ~3–5 MB/帧（渲染卡写 + PCIe 一起降）。
// ============================================================================
Texture2D<float4> Src : register(t0);
RWByteAddressBuffer Dst : register(u0);
cbuffer C : register(b0) { uint W; uint H; };
groupshared uint s_mode; groupshared uint s_fit; groupshared uint s_sup; groupshared uint s_v[256];

[numthreads(256,1,1)] void main(uint3 gid : SV_GroupID, uint tid : SV_GroupThreadID) {
    const uint tx=(W+31u)/32u; const uint bx=gid.x%tx, by=gid.x/tx;
    const int2 p=int2(int(bx)*32+int(tid%32u), int(by)*8+int(tid/32u));
    uint v=0u;
    if(p.x<int(W)&&p.y<int(H)) {
        const float4 c=Src.Load(int3(p,0));
        const uint r=(uint)round(saturate(c.r)*1023.0f);
        const uint g=(uint)round(saturate(c.g)*1023.0f);
        const uint b=(uint)round(saturate(c.b)*1023.0f);
        const uint a=(uint)round(saturate(c.a)*3.0f);
        v=(r&0x3FFu)|((g&0x3FFu)<<10u)|((b&0x3FFu)<<20u)|((a&0x3u)<<30u);
    }
    if(tid==0u){ s_mode=2u; s_fit=1u; s_sup=0u; }
    GroupMemoryBarrierWithGroupSync(); s_v[tid]=v;
    // 支撑 = alpha 位非零（synth 对非支撑写 0）
    if ((v >> 30u) != 0u) { InterlockedOr(s_sup, 1u); }
    GroupMemoryBarrierWithGroupSync();
    const uint base=gid.x*264u*4u;
    // 整 tile 空：只写 header（mode 3），解码端填 0 -> 该区域保留 WGC 颜色
    if (s_sup == 0u) { if(tid==0u) Dst.Store(base, 3u); return; }
    GroupMemoryBarrierWithGroupSync();
    if(tid==0u){ bool same=true; for(uint i=1u;i<256u;++i){ if(s_v[i]!=s_v[0]){same=false;break;} } if(same) s_mode=1u; }
    GroupMemoryBarrierWithGroupSync();
    if(tid>0u){ int d=int(s_v[tid]-s_v[tid-1u]); if(d<-32768||d>32767) InterlockedAnd(s_fit,0u); }
    GroupMemoryBarrierWithGroupSync();
    if(s_mode==2u && s_fit==0u){ if(tid==0u) s_mode=0u; }
    GroupMemoryBarrierWithGroupSync();
    if(tid==0u) Dst.Store(base, s_mode);
    if(s_mode==1u){ if(tid==0u) Dst.Store(base+4u, s_v[0]); return; }
    if(s_mode==2u){
        if(tid==0u) Dst.Store(base+4u, s_v[0]);
        if(tid<127u){ const uint i0=1u+tid*2u, i1=i0+1u;
            const int d0=(i0<256u)?int(s_v[i0]-s_v[i0-1u]):0;
            const int d1=(i1<256u)?int(s_v[i1]-s_v[i1-1u]):0;
            Dst.Store(base+8u+tid*4u, (uint(d0)&0xFFFFu)|((uint(d1)&0xFFFFu)<<16)); }
        return; }
    Dst.Store(base+4u+tid*4u, s_v[tid]);
}
