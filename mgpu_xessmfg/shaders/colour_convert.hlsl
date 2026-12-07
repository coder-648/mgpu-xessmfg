// ============================================================================
//  shaders/colour_convert.hlsl   （P3-1：WGC 颜色 -> 交换链用的 R10G10B10A2）
//  构建期由 CMake 编成 shaders/colour_convert.cso；运行时只加载 CSO。
//
//  输入约定（与老消费者一致）：WGC 用 **FP16 scRGB**，即线性光，1.0 = 80 nits。
//  Mode 0 = 直通（源本身已是编码值），
//  Mode 1 = 线性 -> PQ（HDR10，nits=80*线性），
//  Mode 2 = 线性 -> sRGB（SDR 桌面；不做这一步的话线性值被当编码值显示 ->
//           画面发灰发白，这正是之前"颜色不对"的原因）。
//
//  ★ 目标格式是 R10G10B10A2_UNORM（float 类），所以用 RWTexture2D<float4> 写归一化值；
//    用 RWTexture2D<uint> 会与 UNORM 的视图类型不匹配，AMD 驱动在
//    CreateComputePipelineState 直接返回 E_INVALIDARG。
// ============================================================================
Texture2D<float4> Src : register(t0);
SamplerState S : register(s0);   // 线性/CLAMP 静态采样器（源=WGC 原生尺寸，可能 4K）
RWTexture2D<float4> Dst : register(u0);
cbuffer P : register(b0) { uint W; uint H; uint Mode; };

float s2l(float c) { return c <= 0.04045 ? c / 12.92 : pow((c + 0.055) / 1.055, 2.4); }
float l2s(float v) { return v <= 0.0031308 ? v * 12.92 : 1.055 * pow(v, 1.0 / 2.4) - 0.055; }
float l2pq(float v) {
    const float m1 = 0.1593017578125, m2 = 78.84375;
    const float c1 = 0.8359375, c2 = 18.8515625, c3 = 18.6875;
    const float vp = pow(max(v, 0.0), m1);
    return pow((c1 + c2 * vp) / (1.0 + c3 * vp), m2);
}
// scRGB/WGC 是 BT.709 基色，HDR10 交换链是 BT.2020：**必须先转矩阵再 PQ**，
// 否则颜色严重偏蓝/偏绿（老消费者 hudless_to_pq.hlsl 里就是这个 k709to2020）。
static const float3x3 k709to2020 = float3x3(
    0.6274, 0.3293, 0.0433,
    0.0691, 0.9195, 0.0114,
    0.0164, 0.0880, 0.8956);

[numthreads(8, 8, 1)]
void main(uint3 id : SV_DispatchThreadID) {
    if (id.x >= W || id.y >= H) { return; }
    // 归一化 uv：输出可能是 3840x2160 而 WGC 源是别的尺寸，必须缩放采样。
    const float2 uv = (float2(id.xy) + 0.5) / float2(W, H);
    float3 c = Src.SampleLevel(S, uv, 0).rgb;
    float3 e = c;
    if (Mode == 1) {
        // scRGB 线性(BT.709) -> BT.2020 -> HDR10 PQ（1.0 = 80 nits）
        const float3 nits = mul(k709to2020, c * 80.0);
        e = float3(l2pq(nits.r / 10000.0), l2pq(nits.g / 10000.0), l2pq(nits.b / 10000.0));
    } else if (Mode == 2) {
        // scRGB 线性 -> sRGB 编码（SDR 链）
        e = float3(l2s(saturate(c.r)), l2s(saturate(c.g)), l2s(saturate(c.b)));
    }
    Dst[id.xy] = float4(saturate(e), 1.0);
}
