// ============================================================================
//  mgpu_xessmfg / tests / test_proto.cpp
//  跨进程基础件：marker 编解码/匹配、present-id 序列、帧描述标志。
// ============================================================================
#include <cstdio>
#include <cstdint>
#include "mgpu/proto/marker.h"
#include "mgpu/proto/present_id.h"
#include "mgpu/proto/frame_desc.h"

using namespace mgpu::fg;
static int g_fail = 0, g_pass = 0;
#define CHECK(c) do { if (c) { ++g_pass; } else { ++g_fail; \
    std::printf("FAIL %s:%d %s\n", __FILE__, __LINE__, #c); } } while (0)
#define CHECK_EQ(a, b) do { auto _a = (a); auto _b = (b); if (_a == _b) { ++g_pass; } else { \
    ++g_fail; std::printf("FAIL %s:%d %s(%lld)!=%s(%lld)\n", __FILE__, __LINE__, \
    #a, (long long)_a, #b, (long long)_b); } } while (0)

static void test_marker() {
    MarkerId m{0x123, 0x12345};
    uint32_t code = marker_encode(m);
    MarkerId d = marker_decode(code);
    CHECK_EQ(d.frame_id, 0x123u);
    CHECK_EQ(d.qpc_ms, 0x12345u);

    // 位宽掩码：frame_id 12-bit, ms 20-bit
    uint32_t code2 = marker_encode(MarkerId{0x1FFF, 0x1ABCDE});
    MarkerId d2 = marker_decode(code2);
    CHECK_EQ(d2.frame_id, 0x1FFFu & kMarkerFrameIdMask);
    CHECK_EQ(d2.qpc_ms, 0xABCDEu & kMarkerMsMask);

    // 匹配：frame_id 一致且时间窗内
    CHECK(marker_matches(code, 0x123, 0x12345, 40));
    CHECK(marker_matches(code, 0x123, 0x12345 + 40, 40));   // 边界相等
    CHECK(!marker_matches(code, 0x123, 0x12345 + 41, 40));  // 超窗
    CHECK(!marker_matches(code, 0x124, 0x12345, 40));       // 不同帧

    // RGBA8 打包往返
    MarkerRGBA8 p = marker_to_rgba(code);
    CHECK_EQ(marker_from_rgba(p), code);
}

static void test_present_id() {
    PresentIdSequencer s;
    CHECK_EQ(s.peek(), 1u);
    CHECK_EQ(s.next(), 1u);
    CHECK_EQ(s.next(), 2u);
    CHECK_EQ(s.peek(), 3u);
    s.reset(10);
    CHECK_EQ(s.peek(), 10u);
    s.reset(0);            // 非法起点回落到 1
    CHECK_EQ(s.peek(), 1u);
}

static void test_frame_flags() {
    FrameDesc f;
    CHECK(!f.has(kFrameColourActive));
    f.set(kFrameColourActive);
    f.set(kFrameResetHistory);
    CHECK(f.has(kFrameColourActive));
    CHECK(f.has(kFrameResetHistory));
    CHECK(!f.has(kFrameUiPresent));
    f.clear(kFrameResetHistory);
    CHECK(!f.has(kFrameResetHistory));
}

int main() {
    test_marker();
    test_present_id();
    test_frame_flags();
    std::printf("\n%d passed, %d failed\n", g_pass, g_fail);
    return g_fail == 0 ? 0 : 1;
}
