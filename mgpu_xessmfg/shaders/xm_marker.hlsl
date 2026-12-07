// ============================================================================
//  shaders/xm_marker.hlsl   （P2-2：颜色帧 4×4 marker 盖章的 compute 阶段）
//  CPU 侧按目标格式把 marker code 拆成通道值（marker_code.h），这里只做归一化写入。
// ============================================================================
RWTexture2D<float4> g_out : register(u0);
cbuffer MarkerCB : register(b0) {
    uint g_r; uint g_g; uint g_b; uint g_a;
    uint g_ox; uint g_oy; uint g_size;
    uint g_mr; uint g_mg; uint g_mb; uint g_ma;
};

[numthreads(4,4,1)]
void main(uint3 id : SV_DispatchThreadID) {
    if (id.x >= g_size || id.y >= g_size) { return; }
    g_out[uint2(g_ox + id.x, g_oy + id.y)] =
        float4(float(g_r) / float(g_mr), float(g_g) / float(g_mg),
               float(g_b) / float(g_mb), float(g_a) / float(g_ma));
}
