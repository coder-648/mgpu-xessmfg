// ============================================================================
//  shaders/ui_synth.hlsl   （P2-3：UI 支撑域合成）
//  P(backbuffer，含 UI) 与 H(HUDless) 做差；差异像素写 H（alpha=1 标记支撑），
//  其余写 0（alpha=0）。目标为 R10G10B10A2_UNORM -> 用 float4 写。
// ============================================================================
Texture2D<float4> P : register(t0);
Texture2D<float4> Hs : register(t1);
RWTexture2D<float4> Patch : register(u0);
cbuffer C : register(b0) { uint W; uint Hh; float Thresh; };

[numthreads(8,8,1)]
void main(uint3 id : SV_DispatchThreadID) {
    if (id.x >= W || id.y >= Hh) { return; }
    float3 p = P.Load(int3(id.xy, 0)).rgb;
    float3 h = Hs.Load(int3(id.xy, 0)).rgb;
    float3 d = abs(p - h);
    float m = max(max(d.r, d.g), d.b);
    if (m <= Thresh) { Patch[id.xy] = float4(0.0, 0.0, 0.0, 0.0); return; }
    Patch[id.xy] = float4(saturate(h), 1.0);
}
