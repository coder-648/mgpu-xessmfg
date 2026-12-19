// ============================================================================
//  shaders/hudless_lut_build.hlsl
//  3D LUT 采样（照 lock_frame patch_lut3d.hlsl，去掉它的 Occ tile 判据）：
//  取**支撑外**且周围 ±2 px 也没有支撑的像素，把 (H=patch 码, P=present 码) 配对，
//  按 H 码量化到 N^3 cell 做原子累加。cell 值 = 平均 P 码。
// ============================================================================
cbuffer P : register(b0) { uint W; uint H; uint Stride; uint N; };
Texture2D<float4>        Present : register(t0);
Texture2D<float4>        Patch   : register(t1);
RWStructuredBuffer<uint> LutSum  : register(u0);

[numthreads(8, 8, 1)] void main(uint3 id : SV_DispatchThreadID) {
    const uint x = id.x * Stride + (Stride >> 1);
    const uint y = id.y * Stride + (Stride >> 1);
    if (x >= W || y >= H) { return; }
    const float4 u = Patch.Load(int3(int(x), int(y), 0));
    if (u.a >= 0.5f) { return; }                       // 支撑内：没有 H 值
    // 排除支撑边界的 AA 环（那里 present 还带 UI）
    [unroll] for (int oy = -2; oy <= 2; ++oy) {
        [unroll] for (int ox = -2; ox <= 2; ++ox) {
            const int qx = clamp(int(x) + ox, 0, int(W) - 1);
            const int qy = clamp(int(y) + oy, 0, int(H) - 1);
            if (Patch.Load(int3(qx, qy, 0)).a > 0.1f) { return; }
        }
    }
    const float4 p = Present.Load(int3(int(x), int(y), 0));
    const uint3 c = uint3(
        min(uint(saturate(u.r) * float(N - 1u) + 0.5f), N - 1u),
        min(uint(saturate(u.g) * float(N - 1u) + 0.5f), N - 1u),
        min(uint(saturate(u.b) * float(N - 1u) + 0.5f), N - 1u));
    const uint cell = (c.z * N + c.y) * N + c.x;
    InterlockedAdd(LutSum[cell * 4u + 0u], uint(saturate(p.r) * 1023.0f + 0.5f));
    InterlockedAdd(LutSum[cell * 4u + 1u], uint(saturate(p.g) * 1023.0f + 0.5f));
    InterlockedAdd(LutSum[cell * 4u + 2u], uint(saturate(p.b) * 1023.0f + 0.5f));
    InterlockedAdd(LutSum[cell * 4u + 3u], 1u);
}
