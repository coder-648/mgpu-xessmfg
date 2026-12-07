// ============================================================================
//  mgpu_xessmfg / tests / test_xefg_constants.cpp
//  CameraFrame -> XeSS-FG 帧常量：默认直搬、转置、抖动/MV 符号与缩放。
// ============================================================================
#include <cstdio>
#include <cmath>
#include "mgpu/fg/xefg_constants.h"

using namespace mgpu::fg;

static int g_fail = 0, g_pass = 0;
#define CHECK(c) do { if (c) { ++g_pass; } else { ++g_fail; \
    std::printf("FAIL %s:%d %s\n", __FILE__, __LINE__, #c); } } while (0)
#define CHECKF(a, b, tol) do { const float _a = (a), _b = (b); if (std::fabs(_a - _b) <= (tol)) { \
    ++g_pass; } else { ++g_fail; std::printf("FAIL %s:%d %s(%f)!=%s(%f)\n", __FILE__, __LINE__, \
    #a, _a, #b, _b); } } while (0)

int main() {
    CameraFrame cam{};
    // 非对称矩阵，便于检验转置
    for (int i = 0; i < 16; ++i) { cam.view[i] = static_cast<float>(i); cam.projection[i] = 100.0f + i; }
    cam.jitter_x = 0.5f; cam.jitter_y = -0.25f;
    cam.mvec_scale_x = 2.0f; cam.mvec_scale_y = -3.0f;
    cam.reset_history = 1u;
    cam.frame_render_ms = 8.3f;
    cam.valid = 1u;

    // 1) 默认直搬
    {
        XefgFrameConstants o = make_xefg_constants(cam);
        CHECK(o.view[0] == 0.0f && o.view[1] == 1.0f && o.view[4] == 4.0f);
        CHECKF(o.jitter_x, 0.5f, 1e-6f);
        CHECKF(o.jitter_y, -0.25f, 1e-6f);
        CHECKF(o.mv_scale_x, 2.0f, 1e-6f);
        CHECKF(o.mv_scale_y, -3.0f, 1e-6f);
        CHECK(o.reset_history == 1u);
        CHECKF(o.frame_render_ms, 8.3f, 1e-5f);
    }

    // 2) 转置：view[1]<-原view[4]
    {
        XefgConstConfig c{}; c.transpose = true;
        XefgFrameConstants o = make_xefg_constants(cam, c);
        CHECK(o.view[1] == 4.0f && o.view[4] == 1.0f);
        CHECK(o.projection[1] == 104.0f && o.projection[4] == 101.0f);
    }

    // 3) 抖动/MV 符号 + 抖动缩放
    {
        XefgConstConfig c{}; c.jitter_sign_x = -1.0f; c.jitter_sign_y = 1.0f;
        c.jitter_scale = 2.0f; c.mv_sign_x = -1.0f; c.mv_sign_y = 1.0f;
        XefgFrameConstants o = make_xefg_constants(cam, c);
        CHECKF(o.jitter_x, -1.0f, 1e-6f);   // 0.5 * -1 * 2
        CHECKF(o.jitter_y, -0.5f, 1e-6f);   // -0.25 * 1 * 2
        CHECKF(o.mv_scale_x, -2.0f, 1e-6f);
        CHECKF(o.mv_scale_y, -3.0f, 1e-6f);
    }

    std::printf("test_xefg_constants: %d passed, %d failed\n", g_pass, g_fail);
    return g_fail == 0 ? 0 : 1;
}
