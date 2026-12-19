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

    // ---- v4 canonical（13 §13.8）----
    // 默认声明是 0：生产者必须**显式**写下 codec_required；未声明 = 不支持。
    XmControl can{};
    CHECK(can.codec_required == 0u);
    CHECK(can.unsupported == 0u);
    CHECK(can.degraded == 0u);
    {
        // 没有码流槽 = 不支持（纹理槽不再被接受）
        const CanonicalCheck r = check_canonical(can);
        CHECK(!r.ok);
        CHECK(r.reason == kXmUnsupportedConsumerTex);
    }
    {
        // 生产端已声明不支持 -> 原样上报它自己的 reason
        can.codec_required = 1u;
        can.unsupported = 1u;
        can.unsupported_reason = kXmUnsupportedCodecInit;
        const CanonicalCheck r = check_canonical(can);
        CHECK(!r.ok);
        CHECK(r.reason == kXmUnsupportedCodecInit);
        CHECK(unsupported_text(r.reason)[0] != '\0');
        can.unsupported = 0u;
        can.unsupported_reason = 0u;
    }
    {
        // MV/depth 码流就位，但 patch 流缺失 -> 仍不支持（patch 是定版的一部分）
        can.streams[kStreamMv].codec = 1u;
        can.streams[kStreamDepth].codec = 1u;
        can.streams[kStreamUi].codec = 1u;
        can.streams[kStreamUi].slots = 0u;
        const CanonicalCheck r = check_canonical(can);
        CHECK(!r.ok);
        CHECK(r.reason == kXmUnsupportedNoPatch);
    }
    {
        // 三条流齐备 -> canonical
        can.streams[kStreamUi].slots = 4u;
        const CanonicalCheck r = check_canonical(can);
        CHECK(r.ok);
        CHECK(r.reason == kXmUnsupportedNone);
        // 版本不匹配优先于一切
        can.version = kVersion + 1u;
        const CanonicalCheck rv = check_canonical(can);
        CHECK(!rv.ok);
        CHECK(rv.reason == kXmUnsupportedVersion);
    }

    // v4 元数据字段存在且默认 0（生产者按 FrameShared 语义填满）
    XmFrameShared fm{};
    CHECK(fm.output_w == 0u && fm.output_h == 0u);
    CHECK(fm.pub_seq == 0ull);
    CHECK(fm.frame_time_ms == 0.0f);
    CHECK(fm.camera_pos[0] == 0.0f);
    CHECK(fm.clip_to_prev_clip[0] == 0.0f);

    std::printf("test_xm_protocol: %d passed, %d failed\n", g_pass, g_fail);
    return g_fail == 0 ? 0 : 1;
}
