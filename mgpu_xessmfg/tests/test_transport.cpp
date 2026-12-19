// ============================================================================
//  mgpu_xessmfg / tests / test_transport.cpp
//  传输层单测：MV/depth 发布环的配对/安全槽回收 + ready 队列"满丢最旧"。
// ============================================================================
#include <cstdio>
#include <cstdint>
#include <vector>
#include "mgpu/transport/frame_ring.h"
#include "mgpu/transport/ready_queue.h"
#include "mgpu/transport/drain.h"
#include "mgpu/transport/xm_transport.h"

#include <cstdlib>
#include <cstring>

using namespace mgpu::fg;


static void SetEnv(const char* k, const char* v) {
#ifdef _WIN32
    _putenv_s(k, v);
#else
    setenv(k, v, 1);
#endif
}
static void UnsetEnv(const char* k) {
#ifdef _WIN32
    _putenv_s(k, "");
#else
    unsetenv(k);
#endif
}

static int g_fail = 0, g_pass = 0;
#define CHECK(cond) do { if (cond) { ++g_pass; } else { ++g_fail; \
    std::printf("FAIL %s:%d  %s\n", __FILE__, __LINE__, #cond); } } while (0)
#define CHECK_EQ(a, b) do { auto _a = (a); auto _b = (b); if (_a == _b) { ++g_pass; } else { \
    ++g_fail; std::printf("FAIL %s:%d  %s(%lld) != %s(%lld)\n", __FILE__, __LINE__, \
    #a, (long long)_a, #b, (long long)_b); } } while (0)

static void test_pairing() {
    FrameRing r(8);
    bool dropped = false;
    int s0 = r.publish(0x123, 1000, &dropped);
    CHECK_EQ(s0, 0);
    CHECK(!dropped);
    CHECK_EQ(r.next_seq(), 2u);

    PairHit h = r.pair(PairQuery{0x123, 1000, 0, kPairWindowMsDefault});
    CHECK(h.kind == PairKind::Exact);
    CHECK_EQ(h.slot, 0);
    CHECK_EQ(h.seq, 1u);

    // 与上一帧同 seq -> Duplicate
    h = r.pair(PairQuery{0x123, 1000, 1, kPairWindowMsDefault});
    CHECK(h.kind == PairKind::Duplicate);

    // 找不到 / 超出窗口 / 无标记
    CHECK(r.pair(PairQuery{0x999, 1000, 0, kPairWindowMsDefault}).kind == PairKind::NoSlot);
    CHECK(r.pair(PairQuery{0x123, 2000, 0, kPairWindowMsDefault}).kind == PairKind::NoSlot);
    CHECK(r.pair(PairQuery{0, 1000, 0, kPairWindowMsDefault}).kind == PairKind::Unreadable);

    // 两条同 frame_id 落在窗口内 -> Ambiguous（取最近）
    FrameRing a(8);
    a.publish(0x123, 1000);
    a.publish(0x123, 1010);
    PairHit ah = a.pair(PairQuery{0x123, 1005, 0, kPairWindowMsDefault});
    CHECK(ah.kind == PairKind::Ambiguous);
    CHECK_EQ(ah.slot, 0);   // |1005-1000|=5 与 |1010-1005|=5 相等，首个胜出
}

static void test_ring_reclaim() {
    FrameRing r(4);
    bool dropped = false;
    for (uint32_t i = 0; i < 4; ++i) {
        CHECK_EQ(r.publish(0x100 + i, 1000 + i, &dropped), static_cast<int>(i));
        CHECK(!dropped);
    }
    // 环满且无 ack -> 无安全槽：跳过，不推进 seq
    uint64_t seq_before = r.next_seq();
    int idx = r.publish(0x200, 2000, &dropped);
    CHECK_EQ(idx, -1);
    CHECK(dropped);
    CHECK_EQ(r.next_seq(), seq_before);

    // ack 到 2 之后，seq<=2 的槽可安全复用
    r.ack(2);
    dropped = true;
    idx = r.publish(0x200, 2000, &dropped);
    CHECK(idx >= 0);
    CHECK(!dropped);
    CHECK_EQ(r.slot(idx).seq, seq_before);   // 新 seq 从原 next 继续
}

static void test_ready_queue() {
    ReadyQueue<int> q(3);
    for (int i = 1; i <= 5; ++i) q.push(i);
    CHECK_EQ(q.size(), 3u);
    CHECK_EQ(q.dropped(), 2u);          // 丢了 1、2
    int v = 0;
    CHECK(q.pop(v)); CHECK_EQ(v, 3);
    CHECK(q.pop(v)); CHECK_EQ(v, 4);
    CHECK(q.pop(v)); CHECK_EQ(v, 5);
    CHECK(!q.pop(v));                   // 空
}

static void test_drain() {
    // 来源有 5 个，队列容量 3：drain 必须取走全部 5（不停手），队列丢最旧 2 个。
    std::vector<int> pool = {1, 2, 3, 4, 5};
    size_t i = 0;
    auto next = [&](int& out) -> bool {
        if (i >= pool.size()) return false;
        out = pool[i++];
        return true;
    };
    ReadyQueue<int> q(3);
    uint32_t taken = drain_to_empty<int>(next, q);
    CHECK_EQ(taken, 5u);
    CHECK_EQ(q.size(), 3u);
    CHECK_EQ(q.dropped(), 2u);
    int v = 0;
    CHECK(q.pop(v)); CHECK_EQ(v, 3);
    CHECK(q.pop(v)); CHECK_EQ(v, 4);
    CHECK(q.pop(v)); CHECK_EQ(v, 5);
}


// ---- 传输计划（xm_transport.h）：端到端对齐的"唯一规则"单测 -----------------
namespace {

void test_plan_lane_mapping() {
    using namespace mgpu::fg::xm;
    StreamSpec s; s.protocol = kSpCodec; s.impl = kImplLegacy;
    CHECK_EQ(plan_lane(s), kLaneLegacyCodec);
    s.impl = kImplFr;
    CHECK_EQ(plan_lane(s), kLaneFrCodec);
    s.protocol = kSpRawTexture; s.impl = kImplLegacy;
    CHECK_EQ(plan_lane(s), kLaneRawBuffer);     // raw 统一 buffer 承载
    s.protocol = kSpResample;
    CHECK_EQ(plan_lane(s), kLaneRawTexture);
    s.protocol = 99u;
    CHECK_EQ(plan_lane(s), kLaneUnknown);
}

void test_plan_check_rules() {
    using namespace mgpu::fg::xm;
    TransportPlan p{};
    const char* why = "";
    // 默认（codec+legacy，ui 也 codec）应通过
    CHECK(plan_check(p, &why));
    CHECK_EQ(std::strcmp(why, "ok"), 0);
    // raw + fr 自相矛盾 -> 拒绝
    p.s[1].protocol = kSpRawTexture; p.s[1].impl = kImplFr;
    CHECK(!plan_check(p, &why));
    CHECK_EQ(std::strcmp(why, "impl-not-codec"), 0);
    p.s[1].impl = kImplLegacy;
    CHECK(plan_check(p, &why));
    // pct 越界 / 宽高不成对 / 槽数越界
    p.s[0].pct = 101u; CHECK(!plan_check(p, &why)); p.s[0].pct = 0u;
    p.s[0].width = 640u; p.s[0].height = 0u; CHECK(!plan_check(p, &why));
    p.s[0].height = 360u; CHECK(plan_check(p, &why));
    p.s[0].width = 32u; p.s[0].height = 32u; CHECK(!plan_check(p, &why));
    p.s[0].width = 0u; p.s[0].height = 0u;
    p.s[2].slots = kMaxSlots + 1u; CHECK(!plan_check(p, &why));
}

void test_plan_format_stable() {
    using namespace mgpu::fg::xm;
    TransportPlan p{};
    p.s[0].protocol = kSpCodec; p.s[0].impl = kImplLegacy; p.s[0].pct = 100u; p.s[0].slots = 16u;
    p.s[1].protocol = kSpCodec; p.s[1].impl = kImplFr;
    p.s[2].protocol = kSpRawTexture;
    char b[320];
    plan_format(p, b, sizeof(b));
    CHECK_EQ(std::strcmp(b,
        "mv(p1 i0 w0 h0 pc100 sl16 f0 L1) dp(p1 i1 w0 h0 pc0 sl0 f0 L2) "
        "ui(p2 i0 w0 h0 pc0 sl0 f0 L4) colour(p4 i0 w0 h0 pc0 sl0 f0 L6)"), 0);
}

// ★ 2026-12-16：颜色流协议（wgc / stream）规则单测
void test_colour_proto_rules() {
    using namespace mgpu::fg::xm;
    auto base = []() {
        TransportPlan p{};
        p.s[0].protocol = kSpCodec; p.s[0].impl = kImplLegacy;
        p.s[1].protocol = kSpCodec; p.s[1].impl = kImplFr;
        p.s[2].protocol = kSpRawTexture; p.s[2].impl = kImplLegacy;
        p.s[kStreamColour].protocol = kSpWgc; p.s[kStreamColour].impl = kImplLegacy;
        (void)plan_seal(p);
        return p;
    };
    const char* why = "";
    TransportPlan p = base();
    CHECK(plan_check(p, &why));                         // 默认 wgc 合法
    CHECK_EQ(plan_lane(p.s[kStreamColour]), kLaneWindowCapture);
    p.s[kStreamColour].protocol = kSpStream; p.s[kStreamColour].impl = kImplLegacy;
    p.s[kStreamColour].slots = 3u;
    CHECK(plan_check(p, &why));                         // stream 合法
    CHECK_EQ(plan_lane(p.s[kStreamColour]), kLaneRawBuffer);
    // 其它流不能选 wgc/stream
    p = base(); p.s[0].protocol = kSpWgc;
    CHECK(!plan_check(p, &why));
    // 颜色流不能选 codec/raw/resample
    p = base(); p.s[kStreamColour].protocol = kSpCodec;
    CHECK(!plan_check(p, &why));
    // 默认构造的 TransportPlan：颜色流默认 wgc（向后兼容旧行为）
    TransportPlan d{};
    CHECK_EQ(d.s[kStreamColour].protocol, static_cast<uint32_t>(kSpWgc));
}

void test_plan_from_env_canonicalizes() {
    using namespace mgpu::fg::xm;
    // raw 模式下 fr 的 impl 必须被规范化掉（否则计划自相矛盾）
    SetEnv("MGPU_TRANSPORT_MODE", "raw");
    SetEnv("MGPU_FR_CODEC", "d");
    TransportPlan p = plan_from_env();
    CHECK_EQ(p.s[0].protocol, static_cast<uint32_t>(kSpRawTexture));
    CHECK_EQ(p.s[1].protocol, static_cast<uint32_t>(kSpRawTexture));
    CHECK_EQ(p.s[0].impl, static_cast<uint32_t>(kImplLegacy));
    CHECK_EQ(p.s[1].impl, static_cast<uint32_t>(kImplLegacy));
    CHECK_EQ(p.s[2].protocol, static_cast<uint32_t>(kSpRawTexture));   // UI 默认 raw
    const char* why = "";
    CHECK(plan_check(p, &why));
    // 恢复
    UnsetEnv("MGPU_TRANSPORT_MODE"); UnsetEnv("MGPU_FR_CODEC");
    TransportPlan q = plan_from_env();
    CHECK_EQ(q.s[0].protocol, static_cast<uint32_t>(kSpCodec));
    CHECK_EQ(q.s[2].protocol, static_cast<uint32_t>(kSpRawTexture));
}

}  // namespace

int main() {
    test_pairing();
    test_ring_reclaim();
    test_ready_queue();
    test_drain();
    test_plan_lane_mapping();
    test_plan_check_rules();
    test_plan_format_stable();
    test_plan_from_env_canonicalizes();
    test_colour_proto_rules();

    std::printf("\n%d passed, %d failed\n", g_pass, g_fail);
    return g_fail == 0 ? 0 : 1;
}
