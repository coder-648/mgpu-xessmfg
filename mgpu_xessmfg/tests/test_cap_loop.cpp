// ============================================================================
//  mgpu_xessmfg / tests / test_cap_loop.cpp
//  闭环：WorkSampler -> publish_cap(DfSync) -> cap_view -> ConsumerControl DECIDE。
// ============================================================================
#include <cstdio>
#include <cstdint>
#include "mgpu_shared.h"
#include "mgpu/runtime/cap.h"
#include "mgpu/runtime/consumer_control.h"

using namespace mgpu::fg;
static int g_fail = 0, g_pass = 0;
#define CHECK(c) do { if (c) { ++g_pass; } else { ++g_fail; \
    std::printf("FAIL %s:%d %s\n", __FILE__, __LINE__, #c); } } while (0)
#define CHECK_EQ(a, b) do { auto _a = (a); auto _b = (b); if (_a == _b) { ++g_pass; } else { \
    ++g_fail; std::printf("FAIL %s:%d %s(%lld)!=%s(%lld)\n", __FILE__, __LINE__, \
    #a, (long long)_a, #b, (long long)_b); } } while (0)

static ConsumerTickInput in(uint64_t ms, bool w1x, bool size, bool stable, double w) {
    ConsumerTickInput i; i.now_ms=ms; i.want_1x=w1x; i.size_event=size; i.measure_stable=stable; i.w_ms=w;
    return i;
}

int main() {
    // 1) 采集 16 帧 work=21000us
    WorkSampler ws;
    for (uint32_t fid = 1; fid <= 16; ++fid) {
        const uint64_t begin = static_cast<uint64_t>(fid) * 30000ull;
        const uint64_t work  = 21000ull;
        CHECK(ws.add(fid, begin, begin + work, begin + work));
    }
    CHECK(ws.ready());
    CHECK_EQ(ws.work_p50(), 21000u);

    // 2) 发布到协议 -> 读回
    mgpu::DfSync s{};
    CHECK(publish_cap(ws, s));
    CHECK_EQ(s.cap.valid, mgpu::kDfSyncCapability);
    CHECK_EQ(s.cap.gen, 1u);
    CapView v = cap_view(s);
    CHECK(v.valid);
    CHECK_EQ(v.work_p50_us, 21000u);
    CHECK_EQ(v.work_n, 16u);
    // 再发布一次 gen 递增
    CHECK(publish_cap(ws, s));
    CHECK_EQ(s.cap.gen, 2u);

    // 3) 闭环：cap 的 w -> DECIDE
    ConsumerControl cc;                    // c=120 out_min=0.85
    const double w_ms = cap_w_ms(cap_view(s));   // 21.0ms
    CHECK(w_ms > 20.99 && w_ms < 21.01);
    CHECK_EQ(cc.tick(in(1000, false, false, false, 0.0)).state, FgState::OneX);
    CHECK_EQ(cc.tick(in(1100, false, false, false, 0.0)).state, FgState::Measure);
    auto o = cc.tick(in(1200, false, false, true, w_ms));   // DECIDE
    CHECK(o.decided);
    // k = ceil(0.85*120*21/1000) = ceil(2.142) = 3
    CHECK_EQ(o.k, 3u);

    // 4) 无效快照 -> w=0
    {
        mgpu::DfSync empty{};
        CHECK_EQ(cap_w_ms(cap_view(empty)), 0.0);
    }

    std::printf("\n%d passed, %d failed\n", g_pass, g_fail);
    return g_fail == 0 ? 0 : 1;
}
