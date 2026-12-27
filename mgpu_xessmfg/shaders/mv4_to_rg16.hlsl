// MV (float4: R16G16B16A16_FLOAT / R32G32B32A32_FLOAT) -> R16G16_FLOAT.
// RT / Path Tracing / Ray Reconstruction may tag motion vectors as 4-channel; XY is the
// screen-space velocity used by XeFG; Z/W are dropped (if motionVectors3D is active callers
// should log/flags and treat this as an approximation until a dedicated 3D->2D path exists).
Texture2D<float4>   Src : register(t0);
RWTexture2D<float2> Dst : register(u0);

[numthreads(8, 8, 1)]
void main(uint3 id : SV_DispatchThreadID) {
    uint w, h;
    Dst.GetDimensions(w, h);
    if (id.x >= w || id.y >= h) { return; }
    Dst[id.xy] = Src.Load(int3(int2(id.x, id.y), 0)).xy;
}
