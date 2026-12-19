// ============================================================================
//  shaders/codec_encode_depth.hlsl  （canonical：depth R32_FLOAT -> 码流）
//  按 float 读、asuint 保持位型；与 codec_encode.hlsl 只差源读取。
// ============================================================================
Texture2D<float> Src : register(t0);
RWByteAddressBuffer Dst : register(u0);
// ★ 45 §3（P3）：SW/SH = **源**几何；SW>W 时按 box 2×2 直接读源（省掉 resample 中间纹理）。
cbuffer C : register(b0) { uint W; uint H; uint SW; uint SH; };
groupshared uint s_mode; groupshared uint s_fit; groupshared uint s_v[256];

float fetch_dp(int2 p) {
    if (SW <= W || SH <= H) { return Src.Load(int3(p, 0)); }
    const int x0 = min((int)((uint)p.x * SW / W), (int)SW - 1);
    const int y0 = min((int)((uint)p.y * SH / H), (int)SH - 1);
    const int dx = max(1, (int)(SW / W) / 2);
    const int dy = max(1, (int)(SH / H) / 2);
    const int x1 = min(x0 + dx, (int)SW - 1);
    const int y1 = min(y0 + dy, (int)SH - 1);
    return (Src.Load(int3(x0, y0, 0)) + Src.Load(int3(x1, y0, 0)) +
            Src.Load(int3(x0, y1, 0)) + Src.Load(int3(x1, y1, 0))) * 0.25f;
}

[numthreads(256,1,1)] void main(uint3 gid : SV_GroupID, uint tid : SV_GroupThreadID) {
    const uint tx=(W+31u)/32u; const uint bx=gid.x%tx, by=gid.x/tx;
    const int2 p=int2(int(bx)*32+int(tid%32u), int(by)*8+int(tid/32u));
    uint v=0u;
    if(p.x<int(W)&&p.y<int(H)) { v=asuint(fetch_dp(p)); }
    if(tid==0u){ s_mode=2u; s_fit=1u; }
    GroupMemoryBarrierWithGroupSync(); s_v[tid]=v;
    GroupMemoryBarrierWithGroupSync();
    if(tid==0u){ bool same=true; for(uint i=1u;i<256u;++i){ if(s_v[i]!=s_v[0]){same=false;break;} } if(same) s_mode=1u; }
    GroupMemoryBarrierWithGroupSync();
    if(tid>0u){ int d=int(s_v[tid]-s_v[tid-1u]); if(d<-32768||d>32767) InterlockedAnd(s_fit,0u); }
    GroupMemoryBarrierWithGroupSync();
    if(s_mode==2u && s_fit==0u){ if(tid==0u) s_mode=0u; }
    GroupMemoryBarrierWithGroupSync();
    const uint base=gid.x*264u*4u;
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
