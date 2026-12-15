// ============================================================================
//  shaders/colour_convert_d11.hlsl  （X2：D3D11 全屏三角形 + PS 版 WGC FP16 -> R10）
//  D3D11 不支持 R10 typed UAV，所以用 RTV（R10 是合法 RT 格式）+ pixel shader；
//  数学与 colour_convert.hlsl 一致（Mode 0 直通 / 1 线性->PQ HDR10 / 2 线性->sRGB）。
// ============================================================================
struct VSOut { float4 pos : SV_Position; };
VSOut main_vs(uint vid : SV_VertexID) {
    // fullscreen triangle: (-1,3),(3,-1),(-1,-1) 之类覆盖全屏
    const float2 p = float2((vid << 1u) & 2u, vid & 2u);
    VSOut o;
    o.pos = float4(p.x * 2.0 - 1.0, 1.0 - p.y * 2.0, 0.0, 1.0);
    return o;
}
Texture2D<float4> Src : register(t0);
SamplerState      Lin : register(s0);
cbuffer P : register(b0) { uint W; uint H; uint Mode; uint Pad; };
float l2s(float v) { return v <= 0.0031308 ? v * 12.92 : 1.055 * pow(max(v, 0.0), 1.0 / 2.4) - 0.055; }
float l2pq(float v) {
    const float m1 = 0.1593017578125, m2 = 78.84375;
    const float c1 = 0.8359375, c2 = 18.8515625, c3 = 18.6875;
    const float vp = pow(max(v, 0.0), m1);
    return pow((c1 + c2 * vp) / (1.0 + c3 * vp), m2);
}
static const float3x3 k709to2020 = float3x3(
    0.6274, 0.3293, 0.0433,
    0.0691, 0.9195, 0.0114,
    0.0164, 0.0880, 0.8956);
float4 main_ps(VSOut i) : SV_Target {
    if (i.pos.x >= (float)W || i.pos.y >= (float)H) { discard; }
    const float2 uv = i.pos.xy / float2(W, H);
    const float3 c = Src.SampleLevel(Lin, uv, 0).rgb;
    float3 e = c;
    if (Mode == 1u) {
        const float3 nits = mul(k709to2020, c * 80.0);
        e = float3(l2pq(nits.r / 10000.0), l2pq(nits.g / 10000.0), l2pq(nits.b / 10000.0));
    } else if (Mode == 2u) {
        e = float3(l2s(saturate(c.r)), l2s(saturate(c.g)), l2s(saturate(c.b)));
    }
    return float4(saturate(e), 1.0);
}
