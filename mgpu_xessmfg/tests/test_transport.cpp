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

using namespace mgpu::fg;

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

int main() {
    test_pairing();
    test_ring_reclaim();
    test_ready_queue();
    test_drain();

    std::printf("\n%d passed, %d failed\n", g_pass, g_fail);
    return g_fail == 0 ? 0 : 1;
}
