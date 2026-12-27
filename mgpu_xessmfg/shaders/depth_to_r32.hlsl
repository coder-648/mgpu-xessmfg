// Depth plane convert/crop -> R32_FLOAT.
//
// Source is either:
//   · wide depth  (R32G8X24_TYPELESS / D32_FLOAT_S8X24_UINT) viewed as
//     DXGI_FORMAT_R32_FLOAT_X8X24_TYPELESS SRV  (plain R32_FLOAT is an invalid SRV there), or
//   · R32_FLOAT / R32_TYPELESS / D32_FLOAT viewed as DXGI_FORMAT_R32_FLOAT SRV.
// Destination is an R32_FLOAT UAV. Integer Load: 1:1 texel copy (crop to the UAV dims).
Texture2D<float>   Src : register(t0);
RWTexture2D<float> Dst : register(u0);

[numthreads(8, 8, 1)]
void main(uint3 id : SV_DispatchThreadID)
{
    uint w, h;
    Dst.GetDimensions(w, h);
    if (id.x >= w || id.y >= h) { return; }
    Dst[id.xy] = Src.Load(int3(int2(id.x, id.y), 0)).x;
}
