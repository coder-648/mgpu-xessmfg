// ============================================================================
//  mgpu_xessmfg / tests / test_fg_contract.cpp
//
//  P1 协议统一的**离线契约测试**（不碰 Windows/GPU）：
//    · ABI 契约头（third_party/mgpu_contract）的版本/字段顺序/表槽位；
//    · fakerFG 记录 ABI 与 producer API 的版本门槛（set_game_fg>=5, frame_begin>=6）；
//    · xm v1 自有协议：16 槽、无 ready、published 是就绪依据、数据起点 64K 对齐；
//    · DfSync flavor 规则（12.6 决策 4：统一为 magic^version）。
//  作用：谁改契约头/协议布局，先在这里红。
// ============================================================================
#include <cstddef>
#include <cstdint>
#include <cstdio>
#include <cstring>
#include <type_traits>

#include "mgpu/runtime/fg_api.h"
#include "mgpu/runtime/producer_loader.h"
#include "mgpu/transport/xm_protocol.h"
#include "mgpu_contract/mgpu_fg_api.h"
#include "mgpu_contract/mgpu_producer_api.h"
#include "mgpu_shared.h"

static int g_fail = 0, g_pass = 0;
#define CHECK(cond) do { if (cond) { ++g_pass; } else { ++g_fail; \
    std::printf("FAIL %s:%d  %s\n", __FILE__, __LINE__, #cond); } } while (0)
#define CHECK_EQ(a, b) do { auto _a = (a); auto _b = (b); if (_a == _b) { ++g_pass; } else { \
    std::printf("FAIL %s:%d  %s(%lld) != %s(%lld)\n", __FILE__, __LINE__, \
    #a, (long long)_a, #b, (long long)_b); ++g_fail; } } while (0)

namespace {

void test_fg_record_abi() {
    // 记录头：size/version 在首（老 capture 可读前缀）
    CHECK_EQ(offsetof(MgpuFgFrame, size), 0u);
    CHECK_EQ(offsetof(MgpuFgFrame, version), sizeof(uint32_t));
    CHECK_EQ(mgpu::fg::kFgRecordVersion, MGPU_FG_API_VERSION);
    CHECK_EQ(MGPU_FG_API_VERSION, 4u);

    // producer 实际消费的字段必须都在记录里，且顺序稳定
    CHECK(offsetof(MgpuFgFrame, seq) < offsetof(MgpuFgFrame, present_id));
    CHECK(offsetof(MgpuFgFrame, cmd_list) < offsetof(MgpuFgFrame, stream));
    CHECK(offsetof(MgpuFgFrame, stream) < offsetof(MgpuFgFrame, render_w));
    CHECK(offsetof(MgpuFgFrame, render_w) < offsetof(MgpuFgFrame, jitter_x));
    CHECK(offsetof(MgpuFgFrame, jitter_x) < offsetof(MgpuFgFrame, view_to_clip));
    CHECK(offsetof(MgpuFgFrame, view_to_clip) < offsetof(MgpuFgFrame, stream_cmd));
    CHECK(offsetof(MgpuFgFrame, stream_cmd) < offsetof(MgpuFgFrame, mv_invalid_value));

    // 流枚举：MV/Depth 是 producer 唯一必需的输入（0/1）
    CHECK_EQ(static_cast<int>(MGPU_FG_STREAM_MV), 0);
    CHECK_EQ(static_cast<int>(MGPU_FG_STREAM_DEPTH), 1);

    // CMD_OPEN 必须在共享协议位之上（12.2 的转发不变式）
    CHECK((MGPU_FG_FRAME_CMD_OPEN & 0xFFFFu) == 0u);
    CHECK((MGPU_FG_FRAME_MV_INVERT_X & 0xFFFFu) == 0u);
}

void test_fg_api_table() {
    CHECK_EQ(offsetof(MgpuFgApi, size), 0u);
    CHECK_EQ(offsetof(MgpuFgApi, version), sizeof(uint32_t));
    CHECK(offsetof(MgpuFgApi, mode) < offsetof(MgpuFgApi, subscribe));
    CHECK(offsetof(MgpuFgApi, subscribe) < offsetof(MgpuFgApi, unsubscribe));
}

void test_producer_api_table() {
    CHECK_EQ(MGPU_PRODUCER_VERSION, 6u);
    CHECK(std::strcmp(MGPU_PRODUCER_API_EXPORT, "MgpuProducerGetApi") == 0);
    CHECK_EQ(offsetof(MgpuProducerApi, size), 0u);
    CHECK(offsetof(MgpuProducerApi, start) < offsetof(MgpuProducerApi, present));
    CHECK(offsetof(MgpuProducerApi, present) < offsetof(MgpuProducerApi, shutdown));
    // v5/v6 追加字段：loader 用版本号决定是否调用
    CHECK(offsetof(MgpuProducerApi, shutdown) < offsetof(MgpuProducerApi, set_game_fg));
    CHECK(offsetof(MgpuProducerApi, set_game_fg) < offsetof(MgpuProducerApi, frame_begin));
}

void test_xm_v1_protocol() {
    using namespace mgpu::fg::xm;
    CHECK_EQ(kMaxSlots, 16u);
    CHECK_EQ(kMaxPools, 4u);
    CHECK_EQ(kVersion, 7u);   // v7（76）：+ epoch（会话/epoch 边界）
    CHECK_EQ(kStreamMv, 0u);
    CHECK_EQ(kStreamDepth, 1u);
    CHECK_EQ(kStreamUi, 2u);       // 16：xm stream2 = UI/patch
    CHECK_EQ(kStreamHudless, 3u);

    // 16 槽环：槽号 = seq % slots，回绕后仍落在 [0,16)
    CHECK_EQ(slot_for_seq(0, kMaxSlots), 0u);
    CHECK_EQ(slot_for_seq(15, kMaxSlots), 15u);
    CHECK_EQ(slot_for_seq(16, kMaxSlots), 0u);
    CHECK_EQ(slot_for_seq(17, kMaxSlots), 1u);

    // 控制块之后才是纹理；64K 对齐（12.2.1 kDataStart 事故）
    CHECK(kDataStart >= sizeof(XmControl));
    CHECK_EQ(kDataStart % 65536ull, 0ull);
    CHECK(kDataStart >= 65536ull);

    // 就绪语义：只有 published/fence，没有 ready 字段
    XmFrameShared f{};
    f.frame_id = 0xABC;
    f.published = 7;
    CHECK_EQ(f.published, 7ull);
    CHECK_EQ(f.frame_id, 0xABCu);

    // 会话/ACK 字段存在（P1-7 的接线前提）
    XmControl c{};
    CHECK_EQ(c.slots, kMaxSlots);
    CHECK_EQ(c.magic, kMagic);
    CHECK_EQ(c.version, kVersion);
    CHECK_EQ(c.stream_count, kMaxStreams);
    CHECK_EQ(c.consumer_session, 0ull);
    CHECK(c.streams[kStreamUi].slots == 0u);   // UI 默认不启用，由 producer 决定

    // v5 插值 rect（OptiScaler Streamline_Inputs.cpp:418-421 + XeFG_Dx12.cpp:944-992）：
    // 无 HUDless / 过大 → 全屏；比画布小 → 居中。
    {
        uint32_t bx = 1u, by = 1u, rw = 0u, rh = 0u;
        interp_rect_from_frame(f, 3840u, 2160u, bx, by, rw, rh);
        CHECK_EQ(bx, 0u); CHECK_EQ(by, 0u); CHECK_EQ(rw, 3840u); CHECK_EQ(rh, 2160u);
        f.interp_w = 2560u; f.interp_h = 1440u;
        interp_rect_from_frame(f, 3840u, 2160u, bx, by, rw, rh);
        CHECK_EQ(rw, 2560u); CHECK_EQ(rh, 1440u);
        CHECK_EQ(bx, 640u); CHECK_EQ(by, 360u);
        f.interp_w = 4000u; f.interp_h = 2160u;   // 超过画布 → 全屏
        interp_rect_from_frame(f, 3840u, 2160u, bx, by, rw, rh);
        CHECK_EQ(bx, 0u); CHECK_EQ(by, 0u); CHECK_EQ(rw, 3840u); CHECK_EQ(rh, 2160u);
    }
}

void test_dfsync_flavor_rule() {
    // 12.6 决策 4：flavor 统一为 magic ^ version，并必须校验。
    CHECK_EQ(mgpu::kDfSyncMagic ^ mgpu::kDfSyncVersion, 0x59534644u ^ 1u);
    CHECK_EQ(mgpu::kDfSyncVersion, 1u);
}

void test_fg_api_accessor_shape() {
    // fg_api.h 是可移植声明：只做**类型**校验（decltype 不 odr-use，
    // 因此 Linux 上不需要链接 Windows 实现）。
    static_assert(std::is_same<decltype(&mgpu::fg::fg_api_table),
                               const MgpuFgApi* (*)()>::value,
                  "fg_api_table must return the MgpuFgApi table pointer");
    static_assert(std::is_same<decltype(&mgpu::fg::fg_publish),
                               void (*)(MgpuFgFrame&)>::value,
                  "fg_publish must take a mutable record and fill size/version/seq");
    static_assert(std::is_same<decltype(&mgpu::fg::fg_subscribers),
                               uint32_t (*)()>::value,
                  "fg_subscribers is a diagnostic counter");
    CHECK(true);
}

}  // namespace

int main() {
    test_fg_record_abi();
    test_fg_api_table();
    test_producer_api_table();
    test_xm_v1_protocol();
    test_dfsync_flavor_rule();
    test_fg_api_accessor_shape();

    std::printf("test_fg_contract: %d passed, %d failed\n", g_pass, g_fail);
    return g_fail == 0 ? 0 : 1;
}
