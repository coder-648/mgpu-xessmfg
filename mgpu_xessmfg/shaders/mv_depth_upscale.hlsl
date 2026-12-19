// ============================================================================
//  shaders/mv_depth_upscale.hlsl   （P8：MV/Depth 重采样；4K -> 传输网格，或 -> 输出尺寸）
//
//  为什么要它：XeFG 要求 **MV 与 Depth 的 resourceSize 相同**（指南 795-801），而游戏给的是
//  4K（质量档下是 2560x1440）、输出是 4K 面板，传输又要降档 —— 所以要把这一对重采样。
//
//  两种模式（cbuffer `Mode`，由 `MGPU_MV_PICK` 选择）：
//    · Mode 0（默认）：MV = 双线性 + **深度引导权重**（1/(1+k·|di-d0|)）**加权平均**；
//      Depth = 取权重最大的那个真实采样（不做平均）。
//    · Mode 1：**前景取** —— 在完整 source footprint 内取「深度最接近参考深度 d0」的那一个
//      texel，MV/Depth 都不平均。DLSS-G 的 MV 是 **dilated** 的（边缘 3×3 全是前景速度），
//      缩小若平均会造出「半前景半背景」的不存在速度，而 XeFG 的低分辨率路径假定输入未
//      dilate（它自己用深度再 dilate）⇒ 边缘双影/拉丝。选而不混 = 在低分辨率网格上重新
//      dilate 一次。
// ============================================================================
cbuffer Params : register(b0) {
    uint DstW; uint DstH;
    uint MvW;  uint MvH;
    uint DepW; uint DepH;
    float DepthK;
    // 0 = 现行（MV 加权平均）；1 = 前景取（完整 footprint 里 argmin|d-d0|，不平均）。
    // 由 `MGPU_MV_PICK=1` 打开（mv_upscale_win.h 读 env），默认 0 保持原行为不变。
    uint Mode;
};

Texture2D<float2>   Mv    : register(t0);   // R16G16_FLOAT
Texture2D<float>    Depth : register(t1);   // R32_FLOAT
RWTexture2D<float2> OutMv : register(u0);
RWTexture2D<float>  OutDepth : register(u1);

int2 clamp_mv(int2 p)  { return clamp(p, int2(0, 0), int2((int)MvW  - 1, (int)MvH  - 1)); }
int2 clamp_dep(int2 p) { return clamp(p, int2(0, 0), int2((int)DepW - 1, (int)DepH - 1)); }

// MV 网格上的 texel -> 深度网格上的 texel（两个源尺寸可能不同）
int2 dep_of_mv(int2 p) {
    const float2 t = (float2(p) + 0.5) / float2((float)MvW, (float)MvH);
    return clamp_dep((int2)(t * float2((float)DepW, (float)DepH)));
}

static const int kMaxTaps = 4;

[numthreads(8, 8, 1)]
void main(uint3 id : SV_DispatchThreadID) {
    if (id.x >= DstW || id.y >= DstH) { return; }

    const float2 sc_d = float2((float)DepW / (float)DstW, (float)DepH / (float)DstH);
    const float2 uvd  = (float2(id.xy) + 0.5) * sc_d - 0.5;
    const int2   bd   = (int2)floor(uvd);
    const float2 fd   = uvd - (float2)bd;

    // 参考深度：输出像素最近的深度采样（绝对差，与 Z 约定无关，反向 Z 也成立）
    const float d0 = Depth[clamp_dep((int2)round(uvd))];

    // ---- Mode 1：前景取（完整 footprint，不平均）--------------------------------
    //   DLSS-G 的 MV 是 **dilated** 的（边缘 3×3 全是前景速度）。缩小若做加权平均，
    //   边缘会得到「半前景半背景」的不存在速度；而 XeFG 的低分辨率路径假定输入
    //   **未 dilate**（它自己用深度再 dilate 一次）⇒ 边缘双影/拉丝被放大。
    //   这里改为「footprint 内取深度最接近 d0 的那一个 texel」，MV/Depth 都直接搬它
    //   —— 等价于在低分辨率网格上重新 dilate 一次，且不产生混合速度。
    //   ★ 只在**缩小或同尺寸**时启用；放大（MGPU_MV_UPSCALE=1 的 up2 路径）仍走 Mode 0，
    //     否则会退化成最近邻，把上采样的平滑性丢掉。
    if (Mode != 0u && MvW >= DstW && MvH >= DstH) {
        const int mx0 = (int)((float)id.x          * (float)MvW / (float)DstW);
        int       mx1 = (int)(((float)id.x + 1.0) * (float)MvW / (float)DstW);
        const int my0 = (int)((float)id.y          * (float)MvH / (float)DstH);
        int       my1 = (int)(((float)id.y + 1.0) * (float)MvH / (float)DstH);
        if (mx1 <= mx0) { mx1 = mx0 + 1; }
        if (my1 <= my0) { my1 = my0 + 1; }
        // stride = ceil(n / kMaxTaps) ⇒ 每个轴最多迭代 kMaxTaps 次
        const int sx = max(1, (mx1 - mx0 + kMaxTaps - 1) / kMaxTaps);
        const int sy = max(1, (my1 - my0 + kMaxTaps - 1) / kMaxTaps);

        float best_w = -1.0;
        int2  best_p = clamp_mv(int2(mx0, my0));
        [loop] for (int y = my0; y < my1; y += sy) {
            [loop] for (int x = mx0; x < mx1; x += sx) {
                const int2  p  = clamp_mv(int2(x, y));
                const float di = Depth[dep_of_mv(p)];
                const float w  = 1.0 / (1.0 + DepthK * abs(di - d0));
                if (w > best_w) { best_w = w; best_p = p; }
            }
        }
        OutMv[id.xy]    = Mv[best_p];
        OutDepth[id.xy] = Depth[dep_of_mv(best_p)];
        return;
    }

    // ---- Mode 0：现行（MV 深度引导加权平均 + 深度取最优样本）--------------------
    const float2 sc_m = float2((float)MvW / (float)DstW, (float)MvH / (float)DstH);
    const float2 uvm  = (float2(id.xy) + 0.5) * sc_m - 0.5;
    const int2   bm   = (int2)floor(uvm);
    const float2 fm   = uvm - (float2)bm;

    float2 mv = 0.0;
    float  wsum = 0.0;
    [unroll] for (int y = 0; y <= 1; ++y) {
        [unroll] for (int x = 0; x <= 1; ++x) {
            const int2  p  = clamp_mv(bm + int2(x, y));
            const float ws = (x ? fm.x : 1.0 - fm.x) * (y ? fm.y : 1.0 - fm.y);
            // 该 MV 采样点在自己屏幕位置上的深度（两个源尺寸可能不同）
            const float  di  = Depth[dep_of_mv(p)];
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
