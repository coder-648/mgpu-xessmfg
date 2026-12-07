// ============================================================================
//  mgpu_xessmfg / tests / test_xm_protocol.cpp
//  自有协议 v1：魔数/版本、POD 布局、DataStart 对齐、槽映射。
// ============================================================================
#include <cstdio>
#include <cstddef>
#include <type_traits>
#include "mgpu/transport/xm_protocol.h"

using namespace mgpu::fg::xm;

static int g_fail = 0, g_pass = 0;
#define CHECK(c) do { if (c) { ++g_pass; } else { ++g_fail; \
    std::printf("FAIL %s:%d %s\n", __FILE__, __LINE__, #c); } } while (0)

int main() {
    XmControl c{};
    CHECK(c.magic == kMagic);
    CHECK(c.version == kVersion);
    CHECK(c.slots == kMaxSlots);
    CHECK(c.stream_count == kMaxStreams);

    // DataStart 在控制块之后且 64KB 对齐。
    CHECK(kDataStart >= sizeof(XmControl));
    CHECK((kDataStart & 0xFFFFull) == 0ull);

    // 槽映射：seq 单调 -> 槽号循环。
    CHECK(slot_for_seq(0, 16) == 0u);
    CHECK(slot_for_seq(15, 16) == 15u);
    CHECK(slot_for_seq(16, 16) == 0u);
    CHECK(slot_for_seq(17, 16) == 1u);
    CHECK(slot_for_seq(5, 0) == 0u);

    // POD 基本属性：trivially copyable（可安全跨进程映射）。
    CHECK(std::is_trivially_copyable<XmControl>::value);
    CHECK(std::is_trivially_copyable<XmFrameShared>::value);
    CHECK(std::is_trivially_copyable<XmStreamShared>::value);

    std::printf("test_xm_protocol: %d passed, %d failed\n", g_pass, g_fail);
    return g_fail == 0 ? 0 : 1;
}
