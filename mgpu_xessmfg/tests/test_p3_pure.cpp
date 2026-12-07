// ============================================================================
//  mgpu_xessmfg / tests / test_p3_pure.cpp
//
//  P3 纯逻辑：marker 4×4 多数票/修复（P3-6）。运行时读回在 WgcCapture，
//  这里锁“坏像素不影响配对、全坏则失败（-> 1X）”的判定。
// ============================================================================
#include <cstdint>
#include <cstdio>

#include "mgpu/fg/marker_read.h"

static int g_fail = 0, g_pass = 0;
#define CHECK(cond) do { if (cond) { ++g_pass; } else { ++g_fail; \
    std::printf("FAIL %s:%d  %s\n", __FILE__, __LINE__, #cond); } } while (0)
#define CHECK_EQ(a, b) do { auto _a = (a); auto _b = (b); if (_a == _b) { ++g_pass; } else { \
    std::printf("FAIL %s:%d  %s(%lld) != %s(%lld)\n", __FILE__, __LINE__, \
    #a, (long long)_a, #b, (long long)_b); ++g_fail; } } while (0)

namespace {
using namespace mgpu::fg;

void test_all_same() {
    const uint32_t code = marker_encode(MarkerId{ 0x321, 0x0ABCD });
    uint32_t codes[16];
    for (int i = 0; i < 16; ++i) { codes[i] = code; }
    const MarkerReadResult r = marker_read_block(codes);
    CHECK(r.ok);
    CHECK_EQ(r.votes, 16u);
    CHECK_EQ(r.repaired, 0u);
    CHECK_EQ(r.frame_id, 0x321u);
    CHECK_EQ(r.qpc_ms, 0x0ABCDu);
}

void test_partial_damage() {
    const uint32_t code = marker_encode(MarkerId{ 0x111, 0x01234 });
    uint32_t codes[16];
    for (int i = 0; i < 16; ++i) { codes[i] = code; }
    codes[3] = 0xDEADBEEF;          // 驱动/量化破坏 1 个像素
    codes[9] = 0u;
    const MarkerReadResult r = marker_read_block(codes);
    CHECK(r.ok);
    CHECK_EQ(r.votes, 14u);
    CHECK_EQ(r.repaired, 2u);
    CHECK_EQ(r.frame_id, 0x111u);
    CHECK_EQ(r.qpc_ms, 0x01234u);
}

void test_threshold() {
    const uint32_t code = marker_encode(MarkerId{ 0x222, 0x03456 });
    uint32_t codes[16]{};
    for (int i = 0; i < 4; ++i) { codes[i] = code; }   // 恰好 4 票 -> ok
    const MarkerReadResult r = marker_read_block(codes);
    CHECK(r.ok);
    CHECK_EQ(r.votes, 4u);

    uint32_t few[16]{};
    for (int i = 0; i < 3; ++i) { few[i] = code; }     // 3 票 -> 不可信
    const MarkerReadResult r2 = marker_read_block(few);
    CHECK(!r2.ok);
    CHECK_EQ(r2.votes, 3u);
}

void test_all_bad() {
    uint32_t codes[16]{};
    CHECK(!marker_read_block(codes).ok);               // 全 0：没盖/读不到
    for (int i = 0; i < 16; ++i) { codes[i] = 0x1000u + static_cast<uint32_t>(i); }
    CHECK(!marker_read_block(codes).ok);               // 全不同：没有多数
    CHECK(!marker_read_block(nullptr).ok);
}

}  // namespace

int main() {
    test_all_same();
    test_partial_damage();
    test_threshold();
    test_all_bad();

    std::printf("test_p3_pure: %d passed, %d failed\n", g_pass, g_fail);
    return g_fail == 0 ? 0 : 1;
}
