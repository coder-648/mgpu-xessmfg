// ============================================================================
//  mgpu_xessmfg / tests / test_presenter.cpp
//  presenter：到达驱动/地板等待/欠供跳过/复用补齐 + FG present 调用 + 指标。
// ============================================================================
#include <cstdio>
#include <cstdint>
#include "mgpu/present/presenter.h"

using namespace mgpu::fg;
static int g_fail = 0, g_pass = 0;
#define CHECK(c) do { if (c) { ++g_pass; } else { ++g_fail; \
    std::printf("FAIL %s:%d %s\n", __FILE__, __LINE__, #c); } } while (0)
#define CHECK_EQ(a, b) do { auto _a = (a); auto _b = (b); if (_a == _b) { ++g_pass; } else { \
    ++g_fail; std::printf("FAIL %s:%d %s(%lld)!=%s(%lld)\n", __FILE__, __LINE__, \
    #a, (long long)_a, #b, (long long)_b); } } while (0)

struct FakeFg : IFgBackend {
    int      present_calls = 0;
    uint32_t last_sync = 0;
    bool set_enabled(bool) override { return true; }
    bool set_interp(uint32_t) override { return true; }
    bool set_present_id(uint64_t) override { return true; }
    bool present(uint32_t sync) override { last_sync = sync; ++present_calls; return true; }
    FgPresentStatus last_status() override { return FgPresentStatus{}; }
};

int main() {
    FakeFg fg;
    MetricSink sink(8, 1000);
    PresenterConfig cfg; cfg.vblank_ms = 8.333; cfg.sync_interval = 1;
    Presenter p(fg, &sink, cfg);

    // 有帧、首次 -> Presented，调用 present(sync=1)
    auto t = p.on_tick(100.0, true, false);
    CHECK(t.result == PresentResult::Presented);
    CHECK_EQ(fg.present_calls, 1);
    CHECK_EQ(fg.last_sync, 1u);
    CHECK_EQ(sink.live().frames_presented, 1u);
    CHECK(p.last_present_ms() > 99.9 && p.last_present_ms() < 100.1);

    // 地板内（100+0.6*8.333≈105）-> Wait
    t = p.on_tick(102.0, true, false);
    CHECK(t.result == PresentResult::Wait);
    CHECK(t.wait_until_ms > 104.99 && t.wait_until_ms < 105.01);
    CHECK_EQ(fg.present_calls, 1);   // 未 present

    // 过地板 -> Presented
    t = p.on_tick(105.0, true, false);
    CHECK(t.result == PresentResult::Presented);
    CHECK_EQ(fg.present_calls, 2);

    // 欠供、不补 -> Skip
    t = p.on_tick(200.0, false, false);
    CHECK(t.result == PresentResult::Skip);
    CHECK_EQ(sink.live().skip_empty, 1u);
    CHECK_EQ(fg.present_calls, 2);

    // 欠供、hold -> 复用上一帧
    t = p.on_tick(200.0, false, true);
    CHECK(t.result == PresentResult::PresentReuse);
    CHECK_EQ(fg.present_calls, 3);
    CHECK_EQ(sink.live().reuse_hold, 1u);

    // pre-present 回调：只在真正 Present 时调用（Skip/Wait 不调用）
    FakeFg fg2;
    Presenter p2(fg2, nullptr, cfg);
    int prep_n = 0;
    p2.on_tick(100.0, true, false, [&] { ++prep_n; });   // Present -> prep
    CHECK_EQ(prep_n, 1);
    p2.on_tick(200.0, false, false, [&] { ++prep_n; });  // Skip -> 不 prep
    CHECK_EQ(prep_n, 1);

    std::printf("\n%d passed, %d failed\n", g_pass, g_fail);
    return g_fail == 0 ? 0 : 1;
}
