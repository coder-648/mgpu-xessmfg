// ============================================================================
//  mgpu_xessmfg / tests / test_work_sampler.cpp
//  测量环：work/wait/period 的 p50/p95/mean；坏序拒绝；跨 fid 不计 period；reset。
// ============================================================================
#include <cstdio>
#include <cstdint>
#include "mgpu/runtime/work_sampler.h"

using namespace mgpu::fg;
static int g_fail = 0, g_pass = 0;
#define CHECK(c) do { if (c) { ++g_pass; } else { ++g_fail; \
    std::printf("FAIL %s:%d %s\n", __FILE__, __LINE__, #c); } } while (0)
#define CHECK_EQ(a, b) do { auto _a = (a); auto _b = (b); if (_a == _b) { ++g_pass; } else { \
    ++g_fail; std::printf("FAIL %s:%d %s(%lld)!=%s(%lld)\n", __FILE__, __LINE__, \
    #a, (long long)_a, #b, (long long)_b); } } while (0)

int main() {
    WorkSampler s;

    // 20 帧连续：begin 每帧 +20000，work=10001..10020，wait=0
    for (uint32_t fid = 1; fid <= 20; ++fid) {
        const uint64_t begin = static_cast<uint64_t>(fid) * 20000ull;
        const uint64_t work  = 10000ull + fid;
        CHECK(s.add(fid, begin, begin + work, begin + work));
    }
    CHECK_EQ(s.samples(), 20u);
    CHECK(s.ready());
    CHECK_EQ(s.work_p50(), 10010u);     // 排序后 idx9
    CHECK_EQ(s.work_p95(), 10019u);     // idx18
    CHECK_EQ(s.work_mean(), 10010u);    // (10001+..+10020)/20 取整
    CHECK_EQ(s.wait_p50(), 0u);
    CHECK_EQ(s.period_p50(), 20001u);   // 相邻 pres 差（首帧 period=0 被排除）

    // 坏序拒绝：endw<=begin
    {
        WorkSampler t;
        CHECK(!t.add(1, 2000, 1000, 3000));
        CHECK_EQ(t.samples(), 0u);
        CHECK(!t.ready());
    }

    // 跨 fid：跳跃帧不产生 period
    {
        WorkSampler t;
        CHECK(t.add(5, 0, 1000, 1000));        // period=0（首帧）
        CHECK(t.add(6, 2000, 3000, 3000));     // period=2000
        CHECK(t.add(20, 5000, 6000, 6000));    // fid 跳号 -> period=0
        CHECK(t.add(21, 7000, 8000, 8000));    // period=2000
        CHECK_EQ(t.samples(), 4u);
        // 非零 period 只有 2000,2000 -> p50=2000
        CHECK_EQ(t.period_p50(), 2000u);
    }

    // reset
    {
        s.reset();
        CHECK_EQ(s.samples(), 0u);
        CHECK(!s.ready());
    }

    std::printf("\n%d passed, %d failed\n", g_pass, g_fail);
    return g_fail == 0 ? 0 : 1;
}
