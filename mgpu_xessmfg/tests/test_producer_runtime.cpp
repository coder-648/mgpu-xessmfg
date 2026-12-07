// ============================================================================
//  mgpu_xessmfg / tests / test_producer_runtime.cpp
//  ProducerPacer（节奏胶水）+ publish_pace —— 真实 mgpu::DfSync：
//   · pace 无效 -> 不 engage、不等待（直通，安全默认）；
//   · pace RUN k=2 refresh=120 -> tick=16666us，超速 Present 会被要求等待；
//   · after_present 推进节拍，下一周期重新允许；
//   · publish_pace 正确写入 + 抬 gen，make_pace_view 读回 k/refresh。
// ============================================================================
#include <cstdio>
#include <cstdint>
#include "mgpu_shared.h"
#include "mgpu/runtime/producer_runtime.h"

using namespace mgpu::fg;

static int g_fail = 0, g_pass = 0;
#define CHECK(c) do { if (c) { ++g_pass; } else { ++g_fail; \
    std::printf("FAIL %s:%d %s\n", __FILE__, __LINE__, #c); } } while (0)
#define CHECK_EQ(a, b) do { auto _a = (a); auto _b = (b); if (_a == _b) { ++g_pass; } else { \
    ++g_fail; std::printf("FAIL %s:%d %s(%lld)!=%s(%lld)\n", __FILE__, __LINE__, \
    #a, (long long)_a, #b, (long long)_b); } } while (0)

int main() {
    // --- 1) pace 无效：直通、不等待 -------------------------------------------
    {
        mgpu::DfSync s{};                       // pace.valid = 0
        ProducerPacer pacer;
        auto st = pacer.before_present(0, s);
        CHECK(!st.engage);
        CHECK(!st.wait);
        CHECK(!pacer.engaged());
        pacer.after_present(0);                  // 不推进也无副作用
        CHECK_EQ(pacer.tick_us(), 0u);
    }

    // --- 2) publish_pace 写回 + gen 抬升 --------------------------------------
    {
        mgpu::DfSync s{};
        const uint32_t g0 = s.pace.gen;
        publish_pace(s, mgpu::kDfStateRun, 2u, 120u, /*period*/ 8333333ull, /*phase*/ 1000ull);
        CHECK_EQ(s.pace.valid, mgpu::kDfPaceClockValid);
        CHECK_EQ(s.pace.k, 2u);
        CHECK_EQ(s.pace.refresh_hz, 120u);
        CHECK_EQ(s.pace.state, mgpu::kDfStateRun);
        CHECK_EQ(s.pace.gen, g0 + 1u);
        const PaceView v = make_pace_view(s);
        CHECK(v.valid);
        CHECK_EQ(v.k, 2u);
        CHECK_EQ(v.refresh_hz, 120u);
    }

    // --- 3) ENGAGE：k=2 refresh=120 -> tick≈16666us，超速需等待 ----------------
    {
        mgpu::DfSync s{};
        publish_pace(s, mgpu::kDfStateRun, 2u, 120u, 8333333ull, 0ull);
        ProducerPacer pacer;
        s.presented_seq = 1;                     // 消费者活着（每帧 ack 刷新心跳）

        // 第一次：无历史 -> 允许通过（限帧器初值），并提交，锚定到 now=0
        auto a = pacer.before_present(0ull, s);
        CHECK(!a.wait);
        CHECK(a.engage);
        pacer.after_present(0ull);
        CHECK_EQ(pacer.tick_us(), 16667u);

        // 8ms 后（快于 tick）-> 必须等待，等到下一个节拍 16667us
        auto b = pacer.before_present(8000ull, s);
        CHECK(b.engage);
        CHECK(b.wait);
        CHECK_EQ(b.wait_until_us, 16667ull);

        // 即便同一帧 ack（presented 不变）也算活：仍在超时窗口内 -> 仍 engage
        auto c = pacer.before_present(17000ull, s);
        CHECK(c.engage);
        CHECK(!c.wait);                           // 已过 tick -> 允许
        pacer.after_present(17000ull);

        // 下一个周期：commit 后 next=33334，27000 < 33334 -> 等
        auto d = pacer.before_present(27000ull, s);
        CHECK(d.wait);
        CHECK_EQ(d.wait_until_us, 33334ull);
    }

    // --- 4) 心跳超时：presented 长时间不动 -> 超时后停止 engage（不锁死管线）---
    {
        mgpu::DfSync s{};
        publish_pace(s, mgpu::kDfStateRun, 2u, 120u, 8333333ull, 0ull);
        ProducerPacer pacer;                     // ack_timeout=200ms
        s.presented_seq = 1;
        auto a = pacer.before_present(0ull, s);
        CHECK(a.engage);
        pacer.after_present(0ull);
        // 300ms 后仍无新 ack -> PublishGate 判死 -> 不再 engage（直通，游戏不被卡）
        auto b = pacer.before_present(300000ull, s);
        CHECK(!b.engage);
        CHECK(!b.wait);
    }

    std::printf("test_producer_runtime: %d passed, %d failed\n", g_pass, g_fail);
    return g_fail == 0 ? 0 : 1;
}
