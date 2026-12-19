// ============================================================================
//  shaders/hudless_to_pq.hlsl
//  HUDless 快照转换（照 lock_frame/faker_fg/shaders/hudless_to_pq.hlsl，2026-12-11）：
//    CP2077 的 HUDLessColor 是 FP16 scRGB（线性），而 UI patch 的 P（ScalingOutputColor）
//    是 R10 PQ。两者必须在同一色彩空间才能逐像素做差，所以在此一次转换成 PQ：
//        H_fp16(scRGB 线性) -> H_r10(PQ)
//  白点 80 nits、Rec.709 -> Rec.2020（与 lock_frame 完全一致，便于和它的 dump 对照）。
// ============================================================================
Texture2D<float4>   Hudless : register(t0);
RWTexture2D<float4> OutPq   : register(u0);

static const float3x3 k709to2020 = float3x3(
    0.6274, 0.3293, 0.0433,
    0.0691, 0.9195, 0.0114,
    0.0164, 0.0880, 0.8956);

float3 pq_encode(float3 nits)
{
    const float m1 = 0.1593017578125, m2 = 78.84375;
    const float c1 = 0.8359375, c2 = 18.8515625, c3 = 18.6875;
    const float3 y = pow(saturate(nits / 10000.0), m1);
    return pow((c1 + c2 * y) / (1.0 + c3 * y), m2);
}

[numthreads(16, 16, 1)]
void main(uint3 id : SV_DispatchThreadID)
{
    const uint2 p = id.xy;
    const float3 c = Hudless.Load(int3(p, 0)).rgb;
    const float3 nits = mul(k709to2020, c * 80.0f);
    OutPq[p] = float4(pq_encode(nits), 1.0f);
}
