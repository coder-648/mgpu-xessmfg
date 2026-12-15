// ============================================================================
//  shaders/hudless_final.hlsl  （X1：LUT 映射 + HUDless 重建融合单 pass）
//    support = patch.a > 0.5；support 内用 LUT(patch.rgb)（映射到 WGC 色彩空间），
//    支撑外直接用 present（WGC 颜色，原分辨率）；输出到 hud.out（R10）。
//    替代原来的 hudless_patch_apply（写中间 R10）+ hudless_reconstruct 两个 pass。
// ============================================================================
Texture2D<float4> Present : register(t0);
Texture2D<float4> Patch   : register(t1);
Texture3D<float4> Lut     : register(t2);
SamplerState      Lin     : register(s0);
RWTexture2D<float4> Out   : register(u0);

[numthreads(8, 8, 1)] void main(uint3 id : SV_DispatchThreadID) {
    const uint2 xy = id.xy;
    const float4 pv = Present.Load(int3(int(xy.x), int(xy.y), 0));
    const float4 pa = Patch.Load(int3(int(xy.x), int(xy.y), 0));
    if (pa.a <= 0.5f) { Out[xy] = float4(saturate(pv.rgb), 1.0f); return; }
    const float3 c = Lut.SampleLevel(Lin, saturate(pa.rgb), 0.0f).rgb;
    Out[xy] = float4(saturate(c), 1.0f);
}
