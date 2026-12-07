// ============================================================================
//  mgpu_xessmfg / tests / test_runtime.cpp
//  生产者侧组装（ProducerLimiter）——用**真实 vendored 协议** mgpu::DfSync 验证：
//   · 健康消费者每帧 ack -> 仍然限速（旧 bug: 同帧 ack 判死）
//   · pace.gen 每 500ms 自增 -> 不得重置限帧器
//   · state≠RUN / 心跳超时 -> 豁免
//   · 换档 k 变化 -> tick 变、重锚
// ============================================================================
#include <cstdio>
#include <cstdint>
#include <vector>
#include "mgpu_shared.h"
#include "mgpu/runtime/producer_limiter.h"

using namespace mgpu::fg;
static int g_fail = 0, g_pass = 0;
#define CHECK(c) do { if (c) { ++g_pass; } else { ++g_fail; \
    std::printf("FAIL %s:%d %s\n", __FILE__, __LINE__, #c); } } while (0)
#define CHECK_EQ(a, b) do { auto _a = (a); auto _b = (b); if (_a == _b) { ++g_pass; } else { \
    ++g_fail; std::printf("FAIL %s:%d %s(%lld)!=%s(%lld)\n", __FILE__, __LINE__, \
    #a, (long long)_a, #b, (long long)_b); } } while (0)

static void setup(mgpu::DfSync& s, uint32_t k) {
    s.pace.valid      = mgpu::kDfPaceClockValid;
    s.pace.state      = mgpu::kDfStateRun;
    s.pace.k          = k;
    s.pace.k_target   = 0;
    s.pace.refresh_hz = 120u;
}

int main() {
    // 1) 健康消费者(每帧 ack) + 70fps 输入 -> 必须限到 60fps；gen 每 35 帧自增不得破坏
    mgpu::DfSync s{};
    setup(s, 2);
    ProducerLimiter lim;
    uint64_t t = 0, presented = 0;
    std::vector<uint64_t> acc;
    acc.reserve(400);
    for (int i = 0; i < 400; ++i) {
        if (i % 35 == 0) s.pace.gen++;     // 500ms 周期自增（旧 bug 会据此清零）
        ++presented;                        // 每帧都 ack（最健康，旧 bug 判死）
        PaceView v = make_pace_view(s);
        auto st = lim.on_frame(t, v, presented);
        CHECK(st.engage);                   // 应恒为 engage（RUN + 心跳新鲜）
        if (st.wait) t = st.wait_until_us;
        lim.commit(t);
        acc.push_back(t);
        t += 14000;                         // 70fps
    }
    const uint64_t tick = lim.tick_us();
    CHECK_EQ(tick, 16667u);                 // llround(1e6*2/120)
    bool steady = true;
    for (size_t i = acc.size() - 100; i + 1 < acc.size(); ++i) {
        if (acc[i + 1] - acc[i] != tick) { steady = false; break; }
    }
    CHECK(steady);

    // 2) state=1X -> 不放限
    s.pace.state = mgpu::kDfState1x;
    CHECK(!lim.on_frame(t, make_pace_view(s), presented + 1).wait);
    s.pace.state = mgpu::kDfStateRun;

    // 3) 心跳超时 -> 豁免
    {
        mgpu::DfSync s2{}; setup(s2, 2);
        ProducerLimiter l2;
        PaceView v = make_pace_view(s2);
        (void)l2.on_frame(0, v, 1);         // 建立 ack（last_ack=0）
        auto b = l2.on_frame(300000, v, 1); // 300ms 不推进 presented
        CHECK(!b.engage);
    }

    // 4) 换档 k=3 -> tick=25000 且重锚（立即允许）
    {
        mgpu::DfSync s3{}; setup(s3, 2);
        ProducerLimiter l3;
        (void)l3.on_frame(0, make_pace_view(s3), 1);
        s3.pace.k = 3;
        PaceView v3 = make_pace_view(s3);
        (void)l3.on_frame(1000, v3, 2);
        CHECK_EQ(l3.tick_us(), 25000u);
        CHECK(!l3.on_frame(1000, v3, 3).wait);   // set_tick 变化 -> next=0
    }

    // 5) pace 无效 -> 不放限
    {
        mgpu::DfSync s4{}; setup(s4, 2); s4.pace.valid = 0;
        ProducerLimiter l4;
        CHECK(!l4.on_frame(0, make_pace_view(s4), 1).wait);
    }

    std::printf("\n%d passed, %d failed\n", g_pass, g_fail);
    return g_fail == 0 ? 0 : 1;
}
