// ============================================================================
//  mgpu_xessmfg / tools / probe / probe.cpp
//
//  跨平台冒烟程序（不接游戏、不碰 GPU）：
//    1) 用**真实 vendored 协议** mgpu::DfSync 跑一段 ProducerLimiter，打印 tick 与
//       平均接受间隔；确认工程能编过、复用协议 + 控制核跑得通。
//    2) P1-5：假数据 **producer -> consumer 1000 帧**（自有 xm v1 协议纯逻辑），
//       含“生产者快于消费者”“中途 consumer 重启换会话”两种情形。
//  期望：tick=16667us（k=2,120Hz）、mean_accept≈16667us、
//        xm: produced=1000 skipped=0 reads=500 acks=500 resets=3、
//        末行 PROBE OK。
// ============================================================================
#include <cstdio>
#include <cstdint>
#include "mgpu_shared.h"
#include "mgpu/runtime/producer_limiter.h"
#include "mgpu/transport/xm_protocol.h"
#include "mgpu/transport/xm_session.h"

using namespace mgpu::fg;

int main() {
    mgpu::DfSync s{};
    s.pace.valid      = mgpu::kDfPaceClockValid;
    s.pace.state      = mgpu::kDfStateRun;
    s.pace.k          = 2;
    s.pace.k_target   = 0;
    s.pace.refresh_hz = 120u;

    ProducerLimiter lim;
    uint64_t t = 0, presented = 0, last = 0, sum = 0;
    int n = 0, accepts = 0;
    const uint64_t render = 14000;   // 70fps 输入

    for (int i = 0; i < 800; ++i) {
        if (i % 35 == 0) s.pace.gen++;       // 周期 gen 自增（不得重置限帧器）
        ++presented;                          // 每帧 ack（健康消费者）
        auto st = lim.on_frame(t, make_pace_view(s), presented);
        if (st.wait) t = st.wait_until_us;
        lim.commit(t);
        if (last != 0 && i >= 500) { sum += t - last; ++n; }
        last = t;
        ++accepts;
        t += render;
    }

    const double mean_iv = n ? static_cast<double>(sum) / n : 0.0;
    std::printf("mgpu_xessmfg probe (v2): tick=%llu us mean_accept=%.0f us accepts=%d\n",
                static_cast<unsigned long long>(lim.tick_us()), mean_iv, accepts);
    const bool limiter_ok = (lim.tick_us() == 16667ull) && (mean_iv > 16000.0) &&
                            (mean_iv < 17200.0);

    // ---- P1-5：假数据 producer -> consumer 1000 帧（xm v1 纯逻辑） ------------
    using namespace mgpu::fg::xm;
    XmControl c{};
    c.slots = kMaxSlots;
    c.streams[kStreamMv].slots = kMaxSlots;
    uint64_t fv[kMaxSlots]{};
    uint64_t next_seq = 1, consumer_last = 0;   // seq 从 1 开始（0 = “未发布”）
    unsigned produced = 0, skipped = 0, reads = 0, acks = 0, resets = 0, bad = 0;
    constexpr int kFrames = 1000;

    for (int i = 0; i < kFrames; ++i) {
        // 每 250 帧模拟一次 consumer 重启（新会话 -> 清 ACK/水位）
        if (i != 0 && (i % 250) == 0) {
            const uint64_t session = make_consumer_session(4242u, static_cast<uint64_t>(i));
            if (!session_changed(c, session)) { ++bad; }
            reset_for_session(c, session);
            consumer_last = 0;
            ++resets;
        }
        // producer：选槽 -> 写元数据（frame_id 12-bit / qpc_ms / published）
        uint32_t slot = 0;
        if (!pick_slot(c, next_seq, slot)) {
            ++skipped;
        } else {
            ++fv[slot];
            XmFrameShared& f = c.frames[slot];
            f.frame_id = static_cast<uint32_t>(next_seq & 0xFFFu);
            f.frame_key = next_seq;
            f.qpc_ms = static_cast<uint64_t>(i);
            f.published = fv[slot];
            f.render_w = 1920u; f.render_h = 1080u;
            c.frames_published = next_seq;
            ++next_seq;
            ++produced;
        }
        // consumer：每 2 帧取一帧（生产快于消费，验证环覆盖不崩）
        if ((i & 1) == 0) {
            uint32_t best = 0xFFFFFFFFu;
            uint64_t key = consumer_last;
            for (uint32_t s = 0; s < c.slots; ++s) {
                if (c.frames[s].published != 0u && c.frames[s].frame_key > key) {
                    key = c.frames[s].frame_key;
                    best = s;
                }
            }
            if (best != 0xFFFFFFFFu) {
                // 配对契约：frame_id 必须是 frame_key 的低 12 位（marker 与槽记录同源）
                if (c.frames[best].frame_id != static_cast<uint32_t>(key & 0xFFFu)) { ++bad; }
                ack_publication(c, best);
                consumer_last = key;
                ++reads;
                if (c.consumed[best] == c.frames[best].published) { ++acks; }
            }
        }
    }
    const bool sim_ok = (produced + skipped == static_cast<unsigned>(kFrames)) &&
                        (skipped == 0u) && (reads == static_cast<unsigned>(kFrames / 2)) &&
                        (acks == reads) && (resets == 3u) && (bad == 0u) &&
                        (c.frames_published + 1u == next_seq);
    std::printf("xm: produced=%u skipped=%u reads=%u acks=%u resets=%u bad=%u head=%llu\n",
                produced, skipped, reads, acks, resets, bad,
                static_cast<unsigned long long>(c.frames_published));

    const bool ok = limiter_ok && sim_ok;
    std::printf("%s\n", ok ? "PROBE OK" : "PROBE FAIL");
    return ok ? 0 : 1;
}
