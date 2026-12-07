// ============================================================================
//  shaders/mv_depth_upscale.hlsl   （P8：MV/Depth 上采样到输出分辨率）
//
//  为什么要它：XeFG 要求 MV/Depth/backbuffer 三者 **resourceSize 相同**；游戏渲染是
//  2560x1440（DLSS 质量档），输出是 4K 面板 3840x2160，所以必须先把这一对重采样到
//  输出尺寸再打标。算法照搬老消费者 shaders/upsample_joint.hlsl：
//    · MV：双线性 + **深度引导权重**（1/(1+k·|di-d0|)），避免跨物体边界混进错的向量；
//    · Depth：取权重最大的那个真实采样（不做平均），保住轮廓。
// ============================================================================
cbuffer Params : register(b0) {
    uint DstW; uint DstH;
    uint MvW;  uint MvH;
    uint DepW; uint DepH;
    float DepthK;
};

Texture2D<float2>   Mv    : register(t0);   // R16G16_FLOAT
Texture2D<float>    Depth : register(t1);   // R32_FLOAT
RWTexture2D<float2> OutMv : register(u0);
RWTexture2D<float>  OutDepth : register(u1);

int2 clamp_mv(int2 p)  { return clamp(p, int2(0, 0), int2((int)MvW  - 1, (int)MvH  - 1)); }
int2 clamp_dep(int2 p) { return clamp(p, int2(0, 0), int2((int)DepW - 1, (int)DepH - 1)); }

[numthreads(8, 8, 1)]
void main(uint3 id : SV_DispatchThreadID) {
    if (id.x >= DstW || id.y >= DstH) { return; }

    const float2 sc_m = float2((float)MvW / (float)DstW, (float)MvH / (float)DstH);
    const float2 sc_d = float2((float)DepW / (float)DstW, (float)DepH / (float)DstH);
    const float2 uvm  = (float2(id.xy) + 0.5) * sc_m - 0.5;
    const float2 uvd  = (float2(id.xy) + 0.5) * sc_d - 0.5;
    const int2   bm   = (int2)floor(uvm);
    const int2   bd   = (int2)floor(uvd);
    const float2 fm   = uvm - (float2)bm;
    const float2 fd   = uvd - (float2)bd;

    // 参考深度：输出像素最近的深度采样（绝对差，与 Z 约定无关，反向 Z 也成立）
    const float d0 = Depth[clamp_dep((int2)round(uvd))];

    float2 mv = 0.0;
    float  wsum = 0.0;
    [unroll] for (int y = 0; y <= 1; ++y) {
        [unroll] for (int x = 0; x <= 1; ++x) {
            const int2  p  = clamp_mv(bm + int2(x, y));
            const float ws = (x ? fm.x : 1.0 - fm.x) * (y ? fm.y : 1.0 - fm.y);
            // 该 MV 采样点在自己屏幕位置上的深度（两个源尺寸可能不同）
            const float2 tuv = (float2(p) + 0.5) / float2((float)MvW, (float)MvH);
            const float  di  = Depth[clamp_dep(int2(tuv * float2((float)DepW, (float)DepH)))];
            const float  wd  = 1.0 / (1.0 + DepthK * abs(di - d0));
            const float  w   = ws * wd + 1e-6;
            mv += Mv[p] * w;
            wsum += w;
        }
    }
    OutMv[id.xy] = mv / max(wsum, 1e-6);

    // 深度：取权重最大的真实采样，不平均（轮廓不糊）
    float best_w = -1.0;
    float best_d = d0;
    [unroll] for (int yy = 0; yy <= 1; ++yy) {
        [unroll] for (int xx = 0; xx <= 1; ++xx) {
            const int2  p  = clamp_dep(bd + int2(xx, yy));
            const float ws = (xx ? fd.x : 1.0 - fd.x) * (yy ? fd.y : 1.0 - fd.y);
            const float wd = 1.0 / (1.0 + DepthK * abs(Depth[p] - d0));
            const float w  = ws * wd + 1e-6;
            if (w > best_w) { best_w = w; best_d = Depth[p]; }
        }
    }
    OutDepth[id.xy] = best_d;
}
