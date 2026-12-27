// MV (float2: R32G32_FLOAT / R16G16_FLOAT) -> R16G16_FLOAT (canonical 32bpp wire format).
// RT / Path Tracing / Ray Reconstruction can switch the SL MotionVectors tag to a wider format;
// producer canonical codec requires 32-bit/pixel MV (R16G16_FLOAT / R32_FLOAT).
Texture2D<float2>   Src : register(t0);
RWTexture2D<float2> Dst : register(u0);

[numthreads(8, 8, 1)]
void main(uint3 id : SV_DispatchThreadID) {
    uint w, h;
    Dst.GetDimensions(w, h);
    if (id.x >= w || id.y >= h) { return; }
    Dst[id.xy] = Src.Load(int3(int2(id.x, id.y), 0)).xy;
}
