// ============================================================================
//  mgpu_xessmfg / tests / test_integration.cpp
//  离线端到端联调：假时钟(100us 步进)把 限帧器 -> FrameRing -> 配对 -> ReadyQueue -> Present
//  串成一个闭环（消费者的 presented 水位反过来驱动生产者心跳门）。
//  验证：
//   · RUN 下 70fps 输入被限到 ~60fps（acc≈tick=16666µs），输出 60/s -> k*60≈120；
//   · 环不溢出(ring_drop==0)、ready 丢最旧很少、配对 Exact 占绝对多数；
//   · 对照 1X（不限速）：accept≈70/s —— 证明限帧器在整链里确实生效。
// ============================================================================
#include <cstdio>
#include <cstdint>
#include <cmath>
#include <deque>
#include "mgpu_shared.h"
#include "mgpu/transport/frame_ring.h"
#include "mgpu/transport/ready_queue.h"
#include "mgpu/present/present_policy.h"
#include "mgpu/runtime/producer_limiter.h"

using namespace mgpu::fg;
static int g_fail = 0, g_pass = 0;
#define CHECK(c) do { if (c) { ++g_pass; } else { ++g_fail; \
    std::printf("FAIL %s:%d %s\n", __FILE__, __LINE__, #c); } } while (0)

struct SimResult {
    double   accept_hz = 0, out_hz = 0, mean_accept_us = 0;
    uint32_t ring_drop = 0, ready_drop = 0;
    uint32_t exact = 0, noslot = 0, ambig = 0, dup = 0;
};

struct Pub { uint64_t seq; uint32_t fid; uint64_t qpc_ms; };

static SimResult run_sim(double game_fps, uint32_t k, bool run_mode,
                         uint64_t dur_us = 4000000ull) {
    const uint64_t step = 100, vb = 8333;
    const uint64_t render_us = static_cast<uint64_t>(std::llround(1e6 / game_fps));

    mgpu::DfSync s{};
    s.pace.valid      = mgpu::kDfPaceClockValid;
    s.pace.state      = run_mode ? mgpu::kDfStateRun : mgpu::kDfState1x;
    s.pace.k          = k;
    s.pace.k_target   = 0;
    s.pace.refresh_hz = 120u;

    ProducerLimiter lim;
    FrameRing        ring(16);
    ReadyQueue<uint64_t> ready(3);
    std::deque<Pub>  inbox;

    uint64_t presented_seq = 0;
    uint32_t fid = 1;
    uint64_t next_render = render_us, next_vblank = vb;
    uint64_t last_accept = 0, acc_sum = 0, last_present = 0;
    uint32_t accepts = 0, n_iv = 0, out = 0;
    SimResult r;

    for (uint64_t now = 0; now < dur_us; now += step) {
        // ---- 消费者按 vblank 步进 ----
        while (now >= next_vblank) {
            const uint64_t t = next_vblank;
            while (!inbox.empty()) {
                Pub p = inbox.front(); inbox.pop_front();
                PairHit h = ring.pair(PairQuery{p.fid, p.qpc_ms, presented_seq, kPairWindowMsDefault});
                if (h.kind == PairKind::Exact) ++r.exact;
                else if (h.kind == PairKind::Ambiguous) ++r.ambig;
                else if (h.kind == PairKind::Duplicate) ++r.dup;
                else ++r.noslot;
                if (h.kind == PairKind::Exact || h.kind == PairKind::Ambiguous ||
                    h.kind == PairKind::Duplicate) ready.push(h.seq);
            }
            uint64_t seq = 0;
            if (ready.pop(seq)) {
                const double floor_ms = kPresentFloorVblank * (static_cast<double>(vb) / 1000.0);
                if (last_present == 0 || static_cast<double>(t) >= static_cast<double>(last_present) + floor_ms * 1000.0) {
                    ++out; presented_seq = seq; ring.ack(seq); last_present = t;
                } else { ready.push(seq); }   // 地板未到：放回（极少发生）
            }
            next_vblank += vb;
        }

        // ---- 生产者：有渲染完的帧就尝试发布（被限帧器挡住则下一步重试）----
        if (now >= next_render) {
            PaceView v = make_pace_view(s);
            auto st = lim.on_frame(now, v, presented_seq);
            if (!(st.engage && st.wait)) {
                bool dropped = false;
                int slot = ring.publish(fid & kFrameIdMask, now / 1000u, &dropped);
                if (dropped) {
                    ++r.ring_drop;
                } else {
                    lim.commit(now);
                    ++accepts;
                    if (last_accept) { acc_sum += now - last_accept; ++n_iv; }
                    last_accept = now;
                    inbox.push_back(Pub{ring.slot(slot).seq, fid & kFrameIdMask, now / 1000u});
                    ++fid;
                }
                next_render = now + render_us;
            }
        }
    }

    const double secs = static_cast<double>(dur_us) / 1e6;
    r.accept_hz = accepts / secs;
    r.out_hz    = out / secs;
    r.ready_drop = ready.dropped();
    r.mean_accept_us = n_iv ? static_cast<double>(acc_sum) / n_iv : 0.0;
    return r;
}

int main() {
    // RUN：70fps 输入，k=2（tick≈16666µs）-> 必须限到 ~60，输出 ~60，k*60≈120
    SimResult a = run_sim(70.0, 2, true);
    std::printf("RUN: acc=%.1f/s out=%.1f/s k*out=%.1f mean_iv=%.0fus ring_drop=%u ready_drop=%u exact=%u noslot=%u\n",
                a.accept_hz, a.out_hz, 2 * a.out_hz, a.mean_accept_us, a.ring_drop, a.ready_drop, a.exact, a.noslot);
    CHECK(a.accept_hz > 57.0 && a.accept_hz < 63.0);        // 被限到 ~60
    CHECK(a.mean_accept_us > 16000.0 && a.mean_accept_us < 17200.0);  // ≈ tick
    CHECK(a.out_hz > 55.0 && a.out_hz < 63.0);
    CHECK(2 * a.out_hz > 116.0 && 2 * a.out_hz < 124.0);    // 输出 ≈ 120
    CHECK(a.ring_drop == 0);
    CHECK(a.ready_drop <= 4);
    const uint32_t paired = a.exact + a.ambig + a.dup;
    CHECK(paired > 0 && a.exact * 10 >= paired * 9);        // Exact 占 >=90%

    // 对照 1X（不限速）：accept ≈ 70/s
    SimResult b = run_sim(70.0, 2, false);
    std::printf("1X : acc=%.1f/s out=%.1f/s (no limiter)\n", b.accept_hz, b.out_hz);
    CHECK(b.accept_hz > 66.0 && b.accept_hz < 74.0);

    std::printf("\n%d passed, %d failed\n", g_pass, g_fail);
    return g_fail == 0 ? 0 : 1;
}
