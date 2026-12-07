// ============================================================================
//  mgpu_xessmfg / tests / test_consumer_runtime.cpp
//  ConsumerRuntime：抓取配对/队列(ConsumerPipeline) + present/FG(Presenter) 组装。
//  70fps 发布(70<vblank120) -> 每个新帧在下一个 vblank 上屏 -> 输出 ~70/s，sync=1。
// ============================================================================
#include <cstdio>
#include <cstdint>
#include "mgpu_shared.h"
#include "mgpu/runtime/consumer_runtime.h"

using namespace mgpu::fg;
static int g_fail = 0, g_pass = 0;
#define CHECK(c) do { if (c) { ++g_pass; } else { ++g_fail; \
    std::printf("FAIL %s:%d %s\n", __FILE__, __LINE__, #c); } } while (0)
#define CHECK_EQ(a, b) do { auto _a = (a); auto _b = (b); if (_a == _b) { ++g_pass; } else { \
    ++g_fail; std::printf("FAIL %s:%d %s(%lld)!=%s(%lld)\n", __FILE__, __LINE__, \
    #a, (long long)_a, #b, (long long)_b); } } while (0)

struct FakeFg : IFgBackend {
    int presents = 0; uint32_t last_sync = 0;
    bool set_enabled(bool) override { return true; }
    bool set_interp(uint32_t) override { return true; }
    bool set_present_id(uint64_t) override { return true; }
    bool present(uint32_t s) override { ++presents; last_sync = s; return true; }
    FgPresentStatus last_status() override { return FgPresentStatus{}; }
};

int main() {
    FrameRing ring(16);
    FakeFg fg;
    MetricSink sink(8, 1000);
    PresenterConfig pcfg; pcfg.vblank_ms = 8.333; pcfg.sync_interval = 1; pcfg.reuse_fill = false;
    ConsumerRuntime rt(ring, fg, &sink, ConsumerConfig{}, pcfg, 3u);

    uint32_t fid = 1; int published = 0;
    double pub_at = 0.0, next_vb = 8.333;
    const double period = 1000.0 / 70.0;
    for (double t = 0.0; t < 4000.0; t += 1.0) {
        if (t >= pub_at) {
            const uint64_t ms = static_cast<uint64_t>(t);
            ring.publish(fid & kFrameIdMask, ms);
            rt.on_capture(fid & kFrameIdMask, ms);
            ++fid; ++published; pub_at = t + period;
        }
        if (t >= next_vb) { rt.on_vblank(t, false); next_vb += 8.333; }
    }

    const double out_hz = fg.presents / 4.0;
    std::printf("consumer_runtime: published=%d presented=%d out=%.1f/s sync=%u\n",
                published, fg.presents, out_hz, fg.last_sync);
    CHECK(fg.presents > 0);
    CHECK(out_hz > 60.0 && out_hz < 75.0);                 // ~70/s
    CHECK_EQ(fg.last_sync, 1u);                            // VRR sync=1
    CHECK_EQ(static_cast<int>(sink.live().frames_presented), fg.presents);
    CHECK(ring.acked() > 0u);                              // take() 已 ack

    std::printf("\n%d passed, %d failed\n", g_pass, g_fail);
    return g_fail == 0 ? 0 : 1;
}
