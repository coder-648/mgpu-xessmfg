// ============================================================================
//  mgpu_xessmfg / tests / test_capture.cpp
//  抓取抽象：抽干不停手、满丢最旧；与消费者编排层配合（配对入队）。
// ============================================================================
#include <cstdio>
#include <cstdint>
#include "mgpu_shared.h"
#include "mgpu/transport/fake_capture.h"
#include "mgpu/runtime/consumer_pipeline.h"

using namespace mgpu::fg;
static int g_fail = 0, g_pass = 0;
#define CHECK(c) do { if (c) { ++g_pass; } else { ++g_fail; \
    std::printf("FAIL %s:%d %s\n", __FILE__, __LINE__, #c); } } while (0)
#define CHECK_EQ(a, b) do { auto _a = (a); auto _b = (b); if (_a == _b) { ++g_pass; } else { \
    ++g_fail; std::printf("FAIL %s:%d %s(%lld)!=%s(%lld)\n", __FILE__, __LINE__, \
    #a, (long long)_a, #b, (long long)_b); } } while (0)

int main() {
    // 1) 抽干不停手：5 帧入 cap=3 队 -> 取走 5、丢最旧 2、留最新 3
    {
        FakeCaptureSource src;
        for (uint32_t i = 1; i <= 5; ++i) {
            FrameArrival a{};
            a.frame_id = i;
            a.qpc_ms = 1000u + i;
            src.push(a);
        }
        ReadyQueue<FrameArrival> q(3);
        uint32_t taken = drain_capture(src, q);
        CHECK_EQ(taken, 5u);
        CHECK_EQ(q.size(), 3u);
        CHECK_EQ(q.dropped(), 2u);
        FrameArrival f;
        CHECK(q.pop(f)); CHECK_EQ(f.frame_id, 3u);
        CHECK(q.pop(f)); CHECK_EQ(f.frame_id, 4u);
        CHECK(q.pop(f)); CHECK_EQ(f.frame_id, 5u);
    }

    // 2) 空来源
    {
        FakeCaptureSource src;
        ReadyQueue<FrameArrival> q(3);
        CHECK_EQ(drain_capture(src, q), 0u);
        CHECK(q.empty());
    }

    // 3) 与消费者编排层配合：生产者发布 -> 抓取到达 -> 配对入队（满丢最旧）
    {
        FrameRing ring(16);
        ConsumerPipeline cp(ring, ConsumerConfig{}, 3u);
        FakeCaptureSource src;
        for (uint32_t i = 1; i <= 6; ++i) {
            ring.publish(i, 1000u + i);
            FrameArrival a{};
            a.frame_id = i;
            a.qpc_ms = 1000u + i;
            src.push(a);
        }
        FrameArrival f;
        while (src.next(f)) cp.on_capture(f.frame_id, f.qpc_ms);
        CHECK_EQ(cp.stats().captured, 6u);
        CHECK_EQ(cp.stats().exact, 6u);
        CHECK_EQ(cp.ready_depth(), 3u);
        CHECK_EQ(cp.stats().ready_drop, 3u);
    }

    std::printf("\n%d passed, %d failed\n", g_pass, g_fail);
    return g_fail == 0 ? 0 : 1;
}
