// ============================================================================
//  mgpu_xessmfg / tests / test_metrics.cpp
//  metrics sink：窗口轮转、有界完成队列（写线程落后时丢最旧，绝不阻塞热路径）。
// ============================================================================
#include <cstdio>
#include <cstdint>
#include "mgpu/metrics/metric_sink.h"

using namespace mgpu::fg;
static int g_fail = 0, g_pass = 0;
#define CHECK(c) do { if (c) { ++g_pass; } else { ++g_fail; \
    std::printf("FAIL %s:%d %s\n", __FILE__, __LINE__, #c); } } while (0)
#define CHECK_EQ(a, b) do { auto _a = (a); auto _b = (b); if (_a == _b) { ++g_pass; } else { \
    ++g_fail; std::printf("FAIL %s:%d %s(%lld)!=%s(%lld)\n", __FILE__, __LINE__, \
    #a, (long long)_a, #b, (long long)_b); } } while (0)

int main() {
    // 轮转
    MetricSink s(8, 1000);
    s.tick(0);                       // 建立起点，不轮转
    s.live().frames_presented += 3;
    s.live().drop_oldest += 1;
    CHECK(!s.tick(500));             // 未到点
    CHECK(s.tick(1000));             // 轮转
    WindowCounters w{};
    CHECK(s.pop(w));
    CHECK_EQ(w.frames_presented, 3u);
    CHECK_EQ(w.drop_oldest, 1u);
    CHECK_EQ(w.start_us, 0u);
    CHECK_EQ(w.end_us, 1000u);
    CHECK_EQ(s.live().frames_presented, 0u);  // live 已重置
    WindowCounters w2;
    CHECK(!s.pop(w2));               // 空

    // 有界完成队列：cap 2，连续 5 个窗口不取 -> 丢 3，保留最后 2 个
    MetricSink b(2, 1000);
    b.tick(0);
    for (uint32_t i = 1; i <= 5; ++i) {
        b.live().frames_presented = i;
        b.tick(static_cast<uint64_t>(i) * 1000u);
    }
    CHECK_EQ(b.dropped_windows(), 3u);
    CHECK_EQ(b.queued(), 2u);
    WindowCounters a{}, c{};
    CHECK(b.pop(a)); CHECK_EQ(a.frames_presented, 4u);
    CHECK(b.pop(c)); CHECK_EQ(c.frames_presented, 5u);

    std::printf("\n%d passed, %d failed\n", g_pass, g_fail);
    return g_fail == 0 ? 0 : 1;
}
