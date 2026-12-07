// ============================================================================
//  mgpu_xessmfg / tests / test_camera_build.cpp
//  相机矩阵构造/分解：
//   · mat4_invert：P * inv(P) ≈ I；
//   · camera_from_vp：VP=V*P 分解回 view≈V、projection≈P，且 view*projection≈VP。
// ============================================================================
#include <cstdio>
#include <cmath>
#include "mgpu/proto/camera_build.h"

using namespace mgpu::fg;

static int g_fail = 0, g_pass = 0;
#define CHECK(c) do { if (c) { ++g_pass; } else { ++g_fail; \
    std::printf("FAIL %s:%d %s\n", __FILE__, __LINE__, #c); } } while (0)

static bool close_mat(const float a[16], const float b[16], float tol) {
    for (int i = 0; i < 16; ++i) { if (std::fabs(a[i] - b[i]) > tol) { return false; } }
    return true;
}

int main() {
    const float fov = 60.0f * 3.14159265f / 180.0f;
    const float aspect = 16.0f / 9.0f;
    const float zn = 0.1f, zf = 1000.0f;
    for (int inv_depth = 0; inv_depth <= 1; ++inv_depth) {
        float P[16];
        build_projection(P, fov, aspect, zn, zf, inv_depth != 0, false);

        // inv(P) 正确性
        float Pinv[16], I[16];
        CHECK(mat4_invert(P, Pinv));
        mat4_mul(P, Pinv, I);
        const float ident[16] = {1,0,0,0, 0,1,0,0, 0,0,1,0, 0,0,0,1};
        CHECK(close_mat(I, ident, 1e-4f));

        // 造一个 view（平移 + 轻微旋转）
        float V[16] = {1,0,0,0, 0,1,0,0, 0,0,1,0, 0,0,0,1};
        V[12] = 3.0f; V[13] = -2.0f; V[14] = 5.0f;   // 平移（row-vector 约定在最后一列）
        float VP[16];
        mat4_mul(V, P, VP);

        CameraFrame cam = camera_from_vp(VP, fov, aspect, zn, zf, inv_depth != 0,
                                         0.25f, -0.125f, 1.0f, 1.0f);
        CHECK(cam.valid == 1u);
        CHECK(std::fabs(cam.jitter_x - 0.25f) < 1e-6f);
        CHECK(std::fabs(cam.jitter_y + 0.125f) < 1e-6f);
        CHECK(close_mat(cam.projection, P, 1e-4f));
        CHECK(close_mat(cam.view, V, 1e-3f));            // 分解回的 view ≈ V

        float VP2[16];
        mat4_mul(cam.view, cam.projection, VP2);
        CHECK(close_mat(VP2, VP, 1e-3f));                // view*projection ≈ VP
    }

    std::printf("test_camera_build: %d passed, %d failed\n", g_pass, g_fail);
    return g_fail == 0 ? 0 : 1;
}
