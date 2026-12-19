// ============================================================================
//  shaders/hudless_patch_apply.hlsl
//  把解码后的 patch 通过 LUT 映射到 WGC 色彩空间（解决"亮度/色调不一致"）：
//      out = (a > 0.5) ? LUT(patch.rgb) : 0
//  单独一个 pass，`hudless_reconstruct.hlsl` 完全不用改。
// ============================================================================
Texture2D<float4> Patch : register(t0);
Texture3D<float4> Lut   : register(t1);
SamplerState      Lin   : register(s0);      // 静态 sampler（线性 + clamp）
RWTexture2D<float4> Out : register(u0);

[numthreads(8, 8, 1)] void main(uint3 id : SV_DispatchThreadID) {
    const float4 p = Patch.Load(int3(int(id.x), int(id.y), 0));
    if (p.a <= 0.5f) { Out[id.xy] = float4(0.0f, 0.0f, 0.0f, 0.0f); return; }
    const float3 c = Lut.SampleLevel(Lin, saturate(p.rgb), 0.0f).rgb;
    Out[id.xy] = float4(c, 1.0f);
}
