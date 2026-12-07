// ============================================================================
//  mgpu_xessmfg / tests / test_present.cpp
//  呈现时序纯决策：到达驱动、0.6*vblank 地板、欠供跳过/补齐、VRR sync。
// ============================================================================
#include <cstdio>
#include <cstdint>
#include "mgpu/present/present_policy.h"

using namespace mgpu::fg;
static int g_fail = 0, g_pass = 0;
#define CHECK(c) do { if (c) { ++g_pass; } else { ++g_fail; \
    std::printf("FAIL %s:%d %s\n", __FILE__, __LINE__, #c); } } while (0)

int main() {
    const double vb = 8.333;          // 120Hz；地板 0.6*vb = 5.0
    // 有帧、首次 -> 立即
    PresentInput in{}; in.now_ms = 100; in.last_present_ms = 0; in.vblank_ms = vb; in.has_frame = true;
    CHECK(decide_present(in).action == PresentAction::Present);

    // 有帧、在地板内(now<last+5.0) -> WaitUntil(last+5.0)
    in.last_present_ms = 100; in.now_ms = 102;
    PresentDecision d = decide_present(in);
    CHECK(d.action == PresentAction::WaitUntil);
    CHECK(d.wait_until_ms > 104.99 && d.wait_until_ms < 105.01);

    // 有帧、过地板 -> 立即
    in.now_ms = 105;
    CHECK(decide_present(in).action == PresentAction::Present);

    // 无帧、默认 -> 跳过（交 VRR）
    in.has_frame = false; in.now_ms = 200;
    CHECK(decide_present(in).action == PresentAction::Skip);

    // 无帧、hold：地板内等待，过地板复用上一帧
    in.hold = true; in.last_present_ms = 100; in.now_ms = 102;
    CHECK(decide_present(in).action == PresentAction::WaitUntil);
    in.now_ms = 106;
    CHECK(decide_present(in).action == PresentAction::Present);

    // reuse_fill 同 hold
    in.hold = false; in.reuse_fill = true; in.now_ms = 200;
    CHECK(decide_present(in).action == PresentAction::Present);

    // VRR sync
    CHECK(present_sync(true, false) == 1u);
    CHECK(present_sync(true, true) == 0u);
    CHECK(present_sync(false, false) == 0u);

    std::printf("\n%d passed, %d failed\n", g_pass, g_fail);
    return g_fail == 0 ? 0 : 1;
}
