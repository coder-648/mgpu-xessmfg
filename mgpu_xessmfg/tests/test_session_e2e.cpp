// ============================================================================
//  mgpu_xessmfg / tests / test_session_e2e.cpp
//
//  **统一端到端测试**（33）：生产者 + 消费者 + SessionRegistry 共用同一条 `mgpu::DfSync`
//  跑完整生命周期：
//    连接 -> (消费者掉线) 生产者过 grace 回 Standalone(detached, engage off)
//         -> (消费者回来) 双向重连 -> (生产者掉线) 消费者过 grace 回 Searching
//  全程 registry 影子(publish=false)与消费者实时视图一致。
//  纯核/离线：两端在同一进程用合成时钟(ms)模拟。
// ============================================================================
#include <cstdint>
#include <cstdio>

#include "mgpu/runtime/session.h"
#include "mgpu/runtime/session_registry.h"
#include "mgpu_shared.h"

static int g_fail = 0, g_pass = 0;
#define CHECK(cond) do { if (cond) { ++g_pass; } else { ++g_fail; \
    std::printf("FAIL %s:%d  %s\n", __FILE__, __LINE__, #cond); } } while (0)
#define CHECK_EQ(a, b) do { auto _a = (a); auto _b = (b); if (_a == _b) { ++g_pass; } else { \
    std::printf("FAIL %s:%d  %s(%lld) != %s(%lld)\n", __FILE__, __LINE__, \
    #a, (long long)_a, #b, (long long)_b); ++g_fail; } } while (0)

namespace {
using namespace mgpu::fg;

struct Sim {
    mgpu::DfSync     ch{};
    SessionProfile   prof{};
    ConsumerSession  cs;
    ProducerSession  ps;
    SessionRegistry  reg;
    bool             ps_ever_detached = false;

    Sim() {
        prof.cap_hz = 116u; prof.refresh_hz = 120u; prof.k_init = 1u; prof.action = 1u;
        reg.set_profile(prof);
        reg.set_required(kTaskFgInterp);
        reg.add(1u, Role::Producer, kTaskAll);
        reg.bind(1u, &ch);   // 影子观测同一条通道
    }

    // 消费者一拍：写心跳 + 握手基线；registry 影子观测。
    ConsumerPhase consumer_tick(uint64_t now) {
        ch.hb_consumer_ms = now;
        ConsumerSession::Input in{};
        in.now_ms   = now;
        in.producer = read_producer_lease(ch, now);
        in.ack_seen = (ch.hs_req != 0u && ch.hs_ack == ch.hs_req);
        const ConsumerSession::Output so = cs.step(in);
        if (so.send_baseline) {
            ch.cap_max_hz      = prof.cap_hz;
            ch.hs_k_init       = 1u;
            ch.hs_action       = 1u;
            ch.pace.state      = mgpu::kDfState1x;   // 进 FG 前 k=1
            ch.pace.k          = 1u;
            ch.pace.k_target   = 0u;
            ch.pace.refresh_hz = prof.refresh_hz;
            ch.pace.valid      = mgpu::kDfPaceClockValid;
            ch.hs_req          = ch.hs_req + 1u;
        }
        reg.sweep(now, /*publish=*/false);
        return cs.phase;
    }

    // 生产者一拍：写心跳 + 回 ack + 推进自身会话。
    ProducerPhase producer_tick(uint64_t now) {
        ch.hb_producer_ms = now;
        ProducerSession::Input in{};
        in.now_ms = now; in.transport_ready = true;
        in.consumer   = read_consumer_lease(ch, now);
        in.hs_acked   = (ch.hs_req != 0u && ch.hs_ack == ch.hs_req);
        in.pace_valid = (ch.pace.valid == mgpu::kDfPaceClockValid);
        const ProducerSession::Output po = ps.step(in);
        if (po.detached) { ps_ever_detached = true; }
        if (ch.hs_req != 0u && ch.hs_ack != ch.hs_req) { ch.hs_ack = ch.hs_req; }  // ack 最新握手
        return ps.phase;
    }

    bool reg_connected() const { return reg.connected(1u); }
};

void test_lifecycle_e2e() {
    Sim s;

    // ---- 阶段1：连接 ----
    uint64_t t = 100u;
    for (; t <= 800u; t += 50u) { s.consumer_tick(t); s.producer_tick(t); }
    CHECK_EQ((uint32_t)s.cs.phase, (uint32_t)ConsumerPhase::ConnectedRun);
    CHECK_EQ((uint32_t)s.ps.phase, (uint32_t)ProducerPhase::ConnectedRun);
    CHECK_EQ(s.ch.cap_max_hz, 116u);
    CHECK_EQ(s.ch.pace.valid, mgpu::kDfPaceClockValid);
    CHECK(s.ch.hs_req >= 1u);
    CHECK(s.reg_connected());
    {
        const Actuation a = producer_actuation(s.ps.phase, Mode::Run, PaceView{}, s.prof);
        CHECK(a.limiter_engage);   // ConnectedRun -> 限帧/拷贝允许
    }

    // ---- 阶段2：消费者掉线 -> 生产者过 3s grace 回 Standalone(detached) ----
    for (; t <= 800u + 4000u; t += 50u) { s.producer_tick(t); }   // 只生产者 tick
    CHECK_EQ((uint32_t)s.ps.phase, (uint32_t)ProducerPhase::Standalone);
    CHECK(s.ps_ever_detached);
    {
        const Actuation a = producer_actuation(s.ps.phase, Mode::Run, PaceView{}, s.prof);
        CHECK(!a.limiter_engage);  // Standalone -> 自由跑（不限帧/不拷贝）
    }

    // ---- 阶段3：消费者回来（相当于"下一次连接"= 新消费者会话）-> 双向重连（会重发握手）----
    const uint32_t req_before = s.ch.hs_req;
    s.cs = ConsumerSession{};   // 消费者进程重启/新连接：从 Searching 重新握手
    for (; t <= 800u + 4000u + 1500u; t += 50u) { s.consumer_tick(t); s.producer_tick(t); }
    CHECK_EQ((uint32_t)s.cs.phase, (uint32_t)ConsumerPhase::ConnectedRun);
    CHECK_EQ((uint32_t)s.ps.phase, (uint32_t)ProducerPhase::ConnectedRun);
    CHECK(s.ch.hs_req > req_before);   // 重连重发了新的握手
    CHECK(s.reg_connected());

    // ---- 阶段4：生产者掉线 -> 消费者过 3s grace 回 Searching，registry 不再连接 ----
    for (; t <= 800u + 4000u + 1500u + 4000u; t += 50u) { s.consumer_tick(t); }   // 只消费者 tick
    CHECK_EQ((uint32_t)s.cs.phase, (uint32_t)ConsumerPhase::Searching);
    CHECK(!s.reg_connected());
}

}  // namespace

int main() {
    test_lifecycle_e2e();
    std::printf("%s: pass=%d fail=%d\n", g_fail ? "FAIL" : "OK", g_pass, g_fail);
    return g_fail ? 1 : 0;
}
