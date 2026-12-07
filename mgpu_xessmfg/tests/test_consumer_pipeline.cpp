// ============================================================================
//  mgpu_xessmfg / tests / test_consumer_pipeline.cpp
//  消费者运行时编排层：配对→排队(丢最旧)→呈现/跳过/地板→控制写回 pace。
// ============================================================================
#include <cstdio>
#include <cstdint>
#include "mgpu_shared.h"
#include "mgpu/runtime/consumer_pipeline.h"

using namespace mgpu::fg;
static int g_fail = 0, g_pass = 0;
#define CHECK(c) do { if (c) { ++g_pass; } else { ++g_fail; \
    std::printf("FAIL %s:%d %s\n", __FILE__, __LINE__, #c); } } while (0)
#define CHECK_EQ(a, b) do { auto _a = (a); auto _b = (b); if (_a == _b) { ++g_pass; } else { \
    ++g_fail; std::printf("FAIL %s:%d %s(%lld)!=%s(%lld)\n", __FILE__, __LINE__, \
    #a, (long long)_a, #b, (long long)_b); } } while (0)

static ConsumerTickInput in(uint64_t ms, bool w1x = false, bool size = false,
                            bool stable = false, double w = 0.0) {
    ConsumerTickInput i;
    i.now_ms = ms; i.want_1x = w1x; i.size_event = size; i.measure_stable = stable; i.w_ms = w;
    return i;
}

int main() {
    // 1) capture + present
    {
        FrameRing ring(16);
        ConsumerPipeline cp(ring);
        ring.publish(0x10, 1000u);
        auto cr = cp.on_capture(0x10, 1000u);
        CHECK(cr.enqueued && cr.kind == PairKind::Exact);
        CHECK_EQ(cp.ready_depth(), 1u);
        auto d = cp.on_vblank(100.0, 8.333);
        CHECK(d.action == PresentAction::Present);
        CHECK_EQ(cp.stats().presented, 1u);
    }

    // 2) floor 等待 + 空跳过
    {
        FrameRing ring(16);
        ConsumerPipeline cp(ring);
        ring.publish(0x20, 2000u); cp.on_capture(0x20, 2000u);
        CHECK(cp.on_vblank(100.0, 8.333).action == PresentAction::Present);   // last=100
        ring.publish(0x21, 2010u); cp.on_capture(0x21, 2010u);
        auto d = cp.on_vblank(104.0, 8.333);                                  // 100+5=105 地板内
        CHECK(d.action == PresentAction::WaitUntil);
        CHECK(d.wait_until_ms > 104.99 && d.wait_until_ms < 105.01);
        CHECK(cp.on_vblank(105.0, 8.333).action == PresentAction::Present);
        CHECK(cp.on_vblank(300.0, 8.333).action == PresentAction::Skip);      // 空
        CHECK_EQ(cp.stats().skip, 1u);
    }

    // 3) ready 满丢最旧（cap=3，压 6 帧 -> 丢 3）
    {
        FrameRing ring(16);
        ConsumerPipeline cp(ring, ConsumerConfig{}, 3u);
        for (uint32_t i = 1; i <= 6; ++i) { ring.publish(i, 1000u + i); cp.on_capture(i, 1000u + i); }
        CHECK_EQ(cp.ready_depth(), 3u);
        CHECK_EQ(cp.stats().ready_drop, 3u);
    }

    // 4) 控制写回 pace（OneX -> MEASURE -> DECIDE k=2 -> RUN）
    {
        FrameRing ring(16);
        ConsumerPipeline cp(ring);
        mgpu::DfSync s{};
        cp.control_tick(in(1000), s);
        CHECK_EQ(s.pace.state, mgpu::kDfState1x);
        cp.control_tick(in(1100), s);
        CHECK_EQ(s.pace.state, mgpu::kDfStateMeasure);
        cp.control_tick(in(1200, false, false, true, 12.8), s);
        CHECK_EQ(s.pace.state, mgpu::kDfStateRun);
        CHECK_EQ(s.pace.k, 2u);
    }

    // 5) 近端到端：生产者 70fps 发布 + 消费者 120Hz vblank 呈现 -> ~70/s
    {
        FrameRing ring(16);
        ConsumerPipeline cp(ring);
        uint32_t fid = 1; int published = 0;
        double pub_at = 0.0, next_vb = 8.333;
        const double period = 1000.0 / 70.0;
        for (double t = 0.0; t < 4000.0; t += 1.0) {
            if (t >= pub_at) {
                const uint64_t ms = static_cast<uint64_t>(t);
                ring.publish(fid & kMarkerFrameIdMask, ms);
                cp.on_capture(fid & kMarkerFrameIdMask, ms);
                ++fid; ++published; pub_at = t + period;
            }
            if (t >= next_vb) { cp.on_vblank(t, 8.333); next_vb += 8.333; }
        }
        const double out_hz = cp.stats().presented / 4.0;
        std::printf("e2e consumer: published=%d presented=%u out=%.1f/s skip=%u\n",
                    published, cp.stats().presented, out_hz, cp.stats().skip);
        CHECK(out_hz > 60.0 && out_hz < 75.0);   // 70fps 输入、vblank 120 足够 -> ~70
    }

    std::printf("\n%d passed, %d failed\n", g_pass, g_fail);
    return g_fail == 0 ? 0 : 1;
}
