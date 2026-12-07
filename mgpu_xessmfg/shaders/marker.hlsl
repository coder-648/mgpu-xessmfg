// ============================================================================
//  mgpu_xessmfg / shaders / marker.hlsl   （自有实现）
//
//  把 marker code（4 字节小端）写进颜色帧左上 origin 起的 size×size 区域。
//  目标用 R8G8B8A8_UINT 视图写入 -> 内存 4 字节即 marker_encode() 的小端字节序，
//  由 WgcCapture 读回并 marker_decode()。
//  用法：一个 thread group 覆盖 4x4 像素（numthreads(4,4,1)，Dispatch(1,1,1)）。
// ============================================================================
RWTexture2D<uint> g_target : register(u0);

cbuffer MarkerCB : register(b0)
{
    uint g_code;   // marker_encode() 的值
    uint g_ox;     // 目标左上 x
    uint g_oy;     // 目标左上 y
    uint g_size;   // 覆盖边长（<= 4）
};

[numthreads(4, 4, 1)]
void CSMain(uint3 id : SV_DispatchThreadID)
{
    if (id.x < g_size && id.y < g_size)
    {
        g_target[uint2(g_ox + id.x, g_oy + id.y)] = g_code;
    }
}
