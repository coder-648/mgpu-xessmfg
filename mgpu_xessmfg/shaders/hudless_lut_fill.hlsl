// ============================================================================
//  shaders/hudless_lut_fill.hlsl
//  把 LutSum（H 码 -> P 码的和 + 计数）变成 33^3 LUT，并做**时间平滑**：
//      out = lerp(prev, avg, 1 - Decay)      (Decay=0.92 ≈ 12 帧记忆)
//  空 cell 用 3D 邻居补齐（补不到就用恒等，绝不自造颜色）；最后把 sum 归零（下一帧重建）。
// ============================================================================
cbuffer P : register(b0) { uint N; float Decay; uint pad0; uint pad1; };
StructuredBuffer<uint> LutSum : register(t0);
Texture3D<float4>      Prev   : register(t1);
RWStructuredBuffer<uint> ZeroNext : register(u0);   // 另一个 sum buffer：这里清零（避免读写同一个）
RWTexture3D<float4>    Lut     : register(u1);

[numthreads(4, 4, 4)] void main(uint3 id : SV_DispatchThreadID) {
    if (id.x >= N || id.y >= N || id.z >= N) { return; }
    const uint cell = (id.z * N + id.y) * N + id.x;
    const uint count = LutSum[cell * 4u + 3u];
    float3 v = float3(id) / float(N - 1u);
    if (count > 0u) {
        const float3 avg = float3(LutSum[cell * 4u + 0u], LutSum[cell * 4u + 1u],
                                  LutSum[cell * 4u + 2u]) / (float(count) * 1023.0f);
        const float3 prev = Prev.Load(int4(int(id.x), int(id.y), int(id.z), 0)).rgb;
        v = lerp(avg, prev, saturate(Decay));   // Decay 大 = 记忆长
    } else {
        float3 acc = float3(0.0f, 0.0f, 0.0f);
        float wsum = 0.0f;
        [loop] for (int oz = -2; oz <= 2; ++oz) {
            [loop] for (int oy = -2; oy <= 2; ++oy) {
                [loop] for (int ox = -2; ox <= 2; ++ox) {
                    const int nx = int(id.x) + ox;
                    const int ny = int(id.y) + oy;
                    const int nz = int(id.z) + oz;
                    if (nx < 0 || ny < 0 || nz < 0 || nx >= int(N) || ny >= int(N) || nz >= int(N)) { continue; }
                    const uint nc = (uint(nz) * N + uint(ny)) * N + uint(nx);
                    const uint ncnt = LutSum[nc * 4u + 3u];
                    if (ncnt == 0u) { continue; }
                    const float w = 1.0f / (1.0f + float(abs(ox) + abs(oy) + abs(oz)));
                    acc += float3(LutSum[nc * 4u + 0u], LutSum[nc * 4u + 1u],
                                  LutSum[nc * 4u + 2u]) / (float(ncnt) * 1023.0f) * w;
                    wsum += w;
                }
            }
        }
        if (wsum > 0.0f) { v = acc / wsum; }     // 否则保持恒等（H 码本身）
    }
    Lut[id] = float4(v, 1.0f);
    // 清零**另一张** sum buffer（ping-pong，下一帧 build 写它）：避免同 pass 读写竞争
    ZeroNext[cell * 4u + 0u] = 0u;
    ZeroNext[cell * 4u + 1u] = 0u;
    ZeroNext[cell * 4u + 2u] = 0u;
    ZeroNext[cell * 4u + 3u] = 0u;
}
