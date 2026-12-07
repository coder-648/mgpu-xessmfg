// ============================================================================
//  mgpu_xessmfg / tests / test_xm_session.cpp
//
//  P1-7（会话/ACK 水位/槽回收）+ env 值解析 + acc_p50/p90 的离线校验。
//  只依赖可移植头，不碰 Windows/GPU。
// ============================================================================
#include <cstdint>
#include <cstdio>

#include "mgpu/core/env_flag.h"
#include "mgpu/metrics/acc_stats.h"
#include "mgpu/transport/xm_protocol.h"
#include "mgpu/transport/xm_session.h"

static int g_fail = 0, g_pass = 0;
#define CHECK(cond) do { if (cond) { ++g_pass; } else { ++g_fail; \
    std::printf("FAIL %s:%d  %s\n", __FILE__, __LINE__, #cond); } } while (0)
#define CHECK_EQ(a, b) do { auto _a = (a); auto _b = (b); if (_a == _b) { ++g_pass; } else { \
    std::printf("FAIL %s:%d  %s(%lld) != %s(%lld)\n", __FILE__, __LINE__, \
    #a, (long long)_a, #b, (long long)_b); ++g_fail; } } while (0)

namespace {

using namespace mgpu::fg;

void test_session_token() {
    const uint64_t a = xm::make_consumer_session(1234u, 0x1000ull);
    const uint64_t b = xm::make_consumer_session(1234u, 0x1001ull);
    const uint64_t c = xm::make_consumer_session(5678u, 0x1000ull);
    CHECK(a != b);
    CHECK(a != c);
    CHECK_EQ(a >> 32, 1234ull);            // 高 32 位 = pid
    CHECK_EQ(a & 0xFFFFFFFFull, 0x1000ull);

    xm::XmControl ctl{};
    CHECK(!xm::session_changed(ctl, 0ull));
    ctl.consumer_session = a;
    CHECK(xm::session_changed(ctl, 0ull));
    CHECK(!xm::session_changed(ctl, a));
}

void test_session_reset() {
    xm::XmControl c{};
    // 造出“旧会话残留”：ACK 领先、帧记录非空、计数非零
    for (uint32_t i = 0; i < xm::kMaxSlots; ++i) {
        c.frames[i].frame_key = 1000u + i;
        c.frames[i].published = 7u;
        c.consumed[i] = 7u;
    }
    c.frames_published = 999u;
    c.overrun = 3u;
    c.no_slot = 5u;

    xm::reset_for_session(c, 0xABCDull);
    CHECK_EQ(c.consumer_session, 0xABCDull);
    CHECK_EQ(c.frames_published, 0ull);
    CHECK_EQ(c.overrun, 0u);
    CHECK_EQ(c.no_slot, 0u);
    bool clean = true;
    for (uint32_t i = 0; i < xm::kMaxSlots; ++i) {
        if (c.consumed[i] != 0u || c.frames[i].published != 0u || c.frames[i].frame_key != 0ull) {
            clean = false;
        }
    }
    CHECK(clean);
}

void test_slot_reusable() {
    // 从未发布
    CHECK(xm::slot_reusable(0u, 1u, 0u, 0u, 16u));
    // 已 ACK
    CHECK(xm::slot_reusable(5u, 6u, 7u, 7u, 16u));
    CHECK(xm::slot_reusable(5u, 6u, 7u, 9u, 16u));
    // 未 ACK 且没绕圈 -> 不可复用
    CHECK(!xm::slot_reusable(5u, 6u, 7u, 6u, 16u));
    CHECK(!xm::slot_reusable(1u, 2u, 7u, 0u, 16u));
    // 绕满一圈 -> 安全最旧槽可复用
    CHECK(xm::slot_reusable(1u, 17u, 7u, 0u, 16u));
    CHECK(!xm::slot_reusable(1u, 16u, 7u, 0u, 16u));
    // slots = 0 非法
    CHECK(!xm::slot_reusable(0u, 1u, 0u, 0u, 0u));
}

void test_pick_slot() {
    xm::XmControl c{};
    c.slots = 16u;
    uint32_t s = 99u;
    // 空环：优先 seq % slots
    CHECK(xm::pick_slot(c, 0u, s));
    CHECK_EQ(s, 0u);
    CHECK(xm::pick_slot(c, 17u, s));
    CHECK_EQ(s, 1u);

    // 目标槽在飞（published, 未 ack, 未绕圈）-> 顺延到下一个空槽
    c.frames[2].frame_key = 2u;
    c.frames[2].published = 1u;
    CHECK(xm::pick_slot(c, 2u, s));
    CHECK_EQ(s, 3u);

    // 全部在飞且未绕圈 -> 跳过发布（不覆盖在飞数据）
    xm::XmControl full{};
    full.slots = 4u;
    for (uint32_t i = 0; i < 4u; ++i) {
        full.frames[i].frame_key = i + 1u;
        full.frames[i].published = 1u;
    }
    uint32_t dummy = 0u;
    CHECK(!xm::pick_slot(full, 3u, dummy));
    // 绕满一圈后同一个环可以继续
    CHECK(xm::pick_slot(full, 5u, dummy));
}

void test_ack_only_token() {
    xm::XmControl c{};
    c.frames[3].frame_key = 42u;
    c.frames[3].published = 9u;
    c.frames[4].published = 0u;
    xm::ack_publication(c, 3u);
    CHECK_EQ(c.consumed[3], 9ull);
    xm::ack_publication(c, 4u);                  // 未发布 -> 不写
    CHECK_EQ(c.consumed[4], 0ull);
    xm::ack_publication(c, 99u);                 // 越界 -> 不写
    CHECK_EQ(c.frames[3].published, 9ull);
}

void test_ring_lap_reuse() {
    // 模拟 producer 连续发布：16 槽、无 ACK；第 17 次发布必须复用槽 0。
    xm::XmControl c{};
    c.slots = 16u;
    uint64_t seq = 0;
    uint32_t slot = 0;
    for (; seq < 16u; ++seq) {
        CHECK(xm::pick_slot(c, seq, slot));
        CHECK_EQ(slot, static_cast<uint32_t>(seq));
        c.frames[slot].frame_key = seq;
        c.frames[slot].published = 1u;
    }
    // 16 次后：所有槽在飞且未 ack；seq=16 时 0+16<=16 -> 复用槽 0
    CHECK(xm::pick_slot(c, seq, slot));
    CHECK_EQ(slot, 0u);
}

void test_env_flag() {
    using mgpu::env_flag_value;
    CHECK_EQ(env_flag_value(nullptr, false), false);
    CHECK_EQ(env_flag_value(nullptr, true), true);
    CHECK_EQ(env_flag_value("", true), true);
    CHECK_EQ(env_flag_value("", false), false);
    CHECK_EQ(env_flag_value("0"), false);
    CHECK_EQ(env_flag_value("OFF"), false);
    CHECK_EQ(env_flag_value("False"), false);
    CHECK_EQ(env_flag_value("no"), false);
    CHECK_EQ(env_flag_value("disable"), false);
    CHECK_EQ(env_flag_value("1"), true);
    CHECK_EQ(env_flag_value("on"), true);
    CHECK_EQ(env_flag_value("0x1"), true);   // 非已知关闭词 -> 开
}

void test_acc_stats() {
    AccStats a;
    CHECK(!a.add(1000u));                    // 首帧不产生样本
    uint64_t t = 1000u;
    for (int i = 0; i < 32; ++i) {
        t += 16667u;                         // 60Hz 下的 k=1 输入 tick 近似
        CHECK(a.add(t));
    }
    CHECK_EQ(a.samples(), 32u);
    CHECK_EQ(a.p50(), 16667ull);
    CHECK_EQ(a.p90(), 16667ull);
    CHECK_EQ(a.p90() - a.p50(), 0ull);       // 目标 ≤ 100µs

    a.reset();
    CHECK_EQ(a.samples(), 0u);
    CHECK_EQ(a.p50(), 0ull);

    // 抖动序列：p90 ≥ p50，且样本数受容量限制
    AccStats b;
    (void)b.add(0u);
    uint64_t now = 0u;
    for (uint32_t i = 0; i < AccStats::kCapacity + 10u; ++i) {
        now += 1000u + static_cast<uint64_t>(i % 7u) * 100u;
        (void)b.add(now);
    }
    CHECK_EQ(b.samples(), AccStats::kCapacity);
    CHECK(b.p50() > 0u);
    CHECK(b.p90() >= b.p50());
}

}  // namespace

int main() {
    test_session_token();
    test_session_reset();
    test_slot_reusable();
    test_pick_slot();
    test_ack_only_token();
    test_ring_lap_reuse();
    test_env_flag();
    test_acc_stats();

    std::printf("test_xm_session: %d passed, %d failed\n", g_pass, g_fail);
    return g_fail == 0 ? 0 : 1;
}
