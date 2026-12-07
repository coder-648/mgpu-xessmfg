// ============================================================================
//  mgpu_xessmfg / tests / test_producer.cpp
//  生产者运行时编排层（ProducerPipeline）——真实 mgpu::DfSync：
//   · 70fps 输入在 RUN 下被限到 ~60fps（accept≈tick），present_id 单调；
//   · 每帧 marker 可回读且与 ring 配对为 Exact；
//   · 环不溢出（ring_dropped==0，消费者及时 ack）。
// ============================================================================
#include <cstdio>
#include <cstdint>
#include "mgpu_shared.h"
#include "mgpu/runtime/producer_pipeline.h"

using namespace mgpu::fg;
static int g_fail = 0, g_pass = 0;
#define CHECK(c) do { if (c) { ++g_pass; } else { ++g_fail; \
    std::printf("FAIL %s:%d %s\n", __FILE__, __LINE__, #c); } } while (0)
#define CHECK_EQ(a, b) do { auto _a = (a); auto _b = (b); if (_a == _b) { ++g_pass; } else { \
    ++g_fail; std::printf("FAIL %s:%d %s(%lld)!=%s(%lld)\n", __FILE__, __LINE__, \
    #a, (long long)_a, #b, (long long)_b); } } while (0)

static void setup_run(mgpu::DfSync& s, uint32_t k) {
    s.pace.valid = mgpu::kDfPaceClockValid;
    s.pace.state = mgpu::kDfStateRun;
    s.pace.k = k;
    s.pace.k_target = 0;
    s.pace.refresh_hz = 120u;
}

int main() {
    mgpu::DfSync s{};
    setup_run(s, 2);
    ProducerPipeline pp(16);

    uint64_t t = 0, presented = 0, last = 0, sum = 0;
    uint64_t last_pid = 0;
    int n = 0, accepts = 0;

    for (int i = 0; i < 800; ++i) {
        if (i % 35 == 0) s.pace.gen++;        // 周期 gen，不得重置
        ++presented;                           // 健康消费者每帧 ack
        auto wp = pp.plan(t, make_pace_view(s), presented);
        if (wp.wait) t = wp.wait_until_us;
        auto fr = pp.publish(t, 2560, 1440, 0);
        CHECK(fr.published);
        if (!fr.published) break;

        // marker 回读
        MarkerId d = marker_decode(fr.marker_code);
        CHECK_EQ(d.frame_id, fr.frame_id);
        CHECK_EQ(d.qpc_ms, static_cast<uint32_t>(fr.qpc_ms & kMarkerMsMask));
        CHECK(fr.frame_id != 0u);              // 0 = 无标记，必须跳过

        // 环配对为 Exact
        PairHit h = pp.ring().pair(PairQuery{fr.frame_id, fr.qpc_ms, 0, kPairWindowMsDefault});
        CHECK(h.kind == PairKind::Exact && h.seq == fr.seq);
        pp.ack(fr.seq);                        // 释放槽

        // present_id 单调 +1
        if (last_pid != 0) CHECK_EQ(fr.present_id, last_pid + 1);
        last_pid = fr.present_id;

        if (last != 0 && i >= 500) { sum += t - last; ++n; }
        last = t; ++accepts;
        t += 14000;                            // 70fps 输入
    }

    const double mean_iv = n ? static_cast<double>(sum) / n : 0.0;
    std::printf("producer: tick=%llu us mean_accept=%.0f us accepts=%d ring_drop=%u present_id=%llu\n",
                (unsigned long long)16667ull, mean_iv, accepts,
                pp.ring_dropped(), (unsigned long long)last_pid);
    CHECK(mean_iv > 16000.0 && mean_iv < 17200.0);   // tick=llround(1e6*2/120)=16667
    CHECK_EQ(pp.ring_dropped(), 0u);
    CHECK_EQ(last_pid, static_cast<uint64_t>(accepts));   // present_id 从 1 起，共 accepts 个

    std::printf("\n%d passed, %d failed\n", g_pass, g_fail);
    return g_fail == 0 ? 0 : 1;
}
