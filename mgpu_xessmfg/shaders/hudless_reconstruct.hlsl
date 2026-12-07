// ============================================================================
//  shaders/hudless_reconstruct.hlsl   （P3-3：WGC 颜色 + UI patch -> HUDless）
//  Patch.a > 0.5 的像素取 patch（渲染卡算好的干净像素），其余保留 WGC 颜色。
//  ★ 输出为 R10G10B10A2_UNORM（float 类）：用 float4 写，不能用 uint 视图。
// ============================================================================
Texture2D<float4> Present : register(t0);
Texture2D<float4> Patch : register(t1);
RWTexture2D<float4> OutH : register(u0);
cbuffer C : register(b0) { uint W; uint H; };

[numthreads(8, 8, 1)]
void main(uint3 id : SV_DispatchThreadID) {
    if (id.x >= W || id.y >= H) { return; }
    float4 pv = Present.Load(int3(id.xy, 0));
    float4 pa = Patch.Load(int3(id.xy, 0));
    float3 c = (pa.a > 0.5) ? pa.rgb : pv.rgb;
    OutH[id.xy] = float4(saturate(c), 1.0);
}
