// ============================================================================
//  mgpu_xessmfg / tests / test_session.cpp
//
//  会话/角色/动作表（33_ROLE_SESSION_CONTROL_PLANE）的离线校验：
//    · tick 计算与 ProducerLimiter 一致（auto-headroom 116 == cap 116）；
//    · 生产者生命周期：Boot/Standalone/Attached/ConnectedRun，且 Standalone **绝不 engage**；
//    · 消费者生命周期：Searching/Handshaking/ConnectedRun + 超时重发；
//    · 租约判活（hb_consumer_ms / hb_producer_ms，回退 pub_seq）；
//    · 动作表：模式决定 fg/capture/backpressure，cap 是会话常量。
// ============================================================================
#include <cstdint>
#include <cstdio>
#include <cmath>
#include <cstring>

#include "mgpu/runtime/session.h"
#include "mgpu/metrics/telemetry.h"

static int g_fail = 0, g_pass = 0;
#define CHECK(cond) do { if (cond) { ++g_pass; } else { ++g_fail; \
    std::printf("FAIL %s:%d  %s\n", __FILE__, __LINE__, #cond); } } while (0)
#define CHECK_EQ(a, b) do { auto _a = (a); auto _b = (b); if (_a == _b) { ++g_pass; } else { \
    std::printf("FAIL %s:%d  %s(%lld) != %s(%lld)\n", __FILE__, __LINE__, \
    #a, (long long)_a, #b, (long long)_b); ++g_fail; } } while (0)

namespace {
using namespace mgpu::fg;

void test_ticks() {
    // auto-headroom：rs = 1 - 120/3600 = 0.96667，输出目标 ~116。
    const double rs = effective_rate_scale(1.0, 120u);
    CHECK(std::fabs(rs - (1.0 - 120.0 / 3600.0)) < 1e-9);
    // 显式 <1 覆盖；非法(>=1) 走 auto；<0.85 夹到 0.85。
    CHECK(std::fabs(effective_rate_scale(0.90, 120u) - 0.90) < 1e-9);
    CHECK(std::fabs(effective_rate_scale(0.50, 120u) - 0.85) < 1e-9);
    // fg_tick(k=3,C=120,auto) == cap_tick(k=3,cap=116)：两条路都落到 3e6/116 ≈ 25862。
    const uint64_t fg = fg_tick_us(3u, 120u, rs);
    const uint64_t cap = cap_tick_us(3u, 116u);
    CHECK_EQ(fg, 25862u);
    CHECK_EQ(cap, 25862u);
    CHECK_EQ(fg, cap);
    // 边界：k<1 / 频率过低 -> 0。
    CHECK_EQ(fg_tick_us(0u, 120u, rs), 0u);
    CHECK_EQ(cap_tick_us(3u, 0u), 0u);
}

void test_standalone_never_engages() {
    // 自由跑契约：独立运行绝不被限帧。
    SessionProfile prof{};
    prof.cap_hz = 116u; prof.refresh_hz = 120u; prof.k_init = 3u; prof.action = 0u;
    PaceView pace{}; pace.valid = true; pace.state = kStateRun; pace.k = 3u; pace.refresh_hz = 120u;
    Actuation a = producer_actuation(ProducerPhase::Standalone, Mode::Run, pace, prof);
    CHECK(!a.limiter_engage);
    CHECK_EQ(a.in_tick_us, 0u);
    CHECK(!a.publish_on);
    // Boot 同理。
    Actuation b = producer_actuation(ProducerPhase::Boot, Mode::Run, pace, prof);
    CHECK(!b.limiter_engage);
}

void test_producer_lifecycle() {
    ProducerSession ps;
    ProducerSession::Input in{};
    in.attach_settle_ms = 150u; in.connect_settle_ms = 50u;
    in.detach_grace_ms = 3000u; in.hold_ms = 100u;

    // 传输未就绪 -> Boot
    in.transport_ready = false;
    CHECK_EQ(static_cast<uint32_t>(ps.step(in).phase), static_cast<uint32_t>(ProducerPhase::Boot));

    // 就绪、无消费者 -> Standalone（首次提交立即）；Boot->Standalone 不算 detached
    in.transport_ready = true; in.now_ms = 100u;
    ProducerSession::Output o = ps.step(in);
    CHECK_EQ(static_cast<uint32_t>(o.phase), static_cast<uint32_t>(ProducerPhase::Standalone));
    CHECK(o.changed);
    CHECK(!o.detached);

    // 消费者出现但未稳定（< attach_settle）-> 仍在 Standalone（去抖，不立即跳）
    in.consumer.fresh = true; in.consumer.seen = true; in.now_ms = 200u;
    o = ps.step(in);
    CHECK_EQ(static_cast<uint32_t>(o.phase), static_cast<uint32_t>(ProducerPhase::Standalone));
    CHECK(!o.changed); CHECK(o.settling);
    in.now_ms = 300u;   // held 100 < 150
    o = ps.step(in);
    CHECK_EQ(static_cast<uint32_t>(o.phase), static_cast<uint32_t>(ProducerPhase::Standalone));
    in.now_ms = 350u;   // held 150 -> 稳定，提交 Attached
    o = ps.step(in);
    CHECK_EQ(static_cast<uint32_t>(o.phase), static_cast<uint32_t>(ProducerPhase::Attached));
    CHECK(o.changed);

    // ack+pace 但需 connect_settle(50) 且 hold：先在 400 启动计时，500 稳定提交
    in.hs_acked = true; in.pace_valid = true; in.now_ms = 400u;
    o = ps.step(in);
    CHECK_EQ(static_cast<uint32_t>(o.phase), static_cast<uint32_t>(ProducerPhase::Attached));  // 还没到点
    in.now_ms = 500u;   // held 100>=50, since Attached(350)=150>=hold
    o = ps.step(in);
    CHECK_EQ(static_cast<uint32_t>(o.phase), static_cast<uint32_t>(ProducerPhase::ConnectedRun));
    CHECK(o.changed);

    // 消费者失联：grace(3000) 内保持 ConnectedRun，过 grace -> Standalone + detached
    in.consumer.fresh = false; in.now_ms = 1000u;
    o = ps.step(in);
    CHECK_EQ(static_cast<uint32_t>(o.phase), static_cast<uint32_t>(ProducerPhase::ConnectedRun));
    CHECK(!o.detached);
    in.now_ms = 1000u + 3000u - 1u;   // held 2999 < 3000
    o = ps.step(in);
    CHECK_EQ(static_cast<uint32_t>(o.phase), static_cast<uint32_t>(ProducerPhase::ConnectedRun));
    in.now_ms = 1000u + 3000u;        // held 3000 -> 回 Standalone（长连接断开 -> 独立运行态，等重连）
    o = ps.step(in);
    CHECK_EQ(static_cast<uint32_t>(o.phase), static_cast<uint32_t>(ProducerPhase::Standalone));
    CHECK(o.detached);
}

// 心跳抖动（消费者"闪一下"）不应把相位拉离 Standalone。
void test_transition_no_flap() {
    ProducerSession ps;
    ProducerSession::Input in{};
    in.attach_settle_ms = 150u; in.connect_settle_ms = 50u;
    in.detach_grace_ms = 3000u; in.hold_ms = 100u;
    in.now_ms = 100u; (void)ps.step(in);                       // -> Standalone (commit@100)

    in.consumer.fresh = true;  in.now_ms = 200u; (void)ps.step(in);   // 启动 Attached 计时
    in.consumer.fresh = false; in.now_ms = 250u;               // 又消失 -> 取消 pending
    ProducerSession::Output o = ps.step(in);
    CHECK_EQ(static_cast<uint32_t>(o.phase), static_cast<uint32_t>(ProducerPhase::Standalone));

    in.consumer.fresh = true;  in.now_ms = 260u; (void)ps.step(in);   // 重新计时(260)
    in.now_ms = 410u;                                          // held 150 -> 稳定 Attached
    o = ps.step(in);
    CHECK_EQ(static_cast<uint32_t>(o.phase), static_cast<uint32_t>(ProducerPhase::Attached));
}

// 即便 ack+pace 一上来就为真，也要先 Attached 再 ConnectedRun（逐级，不跳级）。
void test_transition_stepwise() {
    ProducerSession ps;
    ProducerSession::Input in{};
    in.attach_settle_ms = 150u; in.connect_settle_ms = 50u;
    in.detach_grace_ms = 3000u; in.hold_ms = 100u;
    in.now_ms = 100u; (void)ps.step(in);                       // -> Standalone

    in.consumer.fresh = true; in.hs_acked = true; in.pace_valid = true;
    in.now_ms = 200u; (void)ps.step(in);                       // 启动 Attached 计时
    in.now_ms = 350u;
    ProducerSession::Output o = ps.step(in);
    CHECK_EQ(static_cast<uint32_t>(o.phase), static_cast<uint32_t>(ProducerPhase::Attached));  // 不直接 ConnectedRun
    in.now_ms = 400u; (void)ps.step(in);                       // 启动 connect 计时
    in.now_ms = 500u;
    o = ps.step(in);
    CHECK_EQ(static_cast<uint32_t>(o.phase), static_cast<uint32_t>(ProducerPhase::ConnectedRun));
}

void test_attached_actuation() {
    SessionProfile prof{};
    prof.cap_hz = 116u; prof.refresh_hz = 120u; prof.k_init = 2u; prof.action = 0u;
    PaceView pace{};
    Actuation a = producer_actuation(ProducerPhase::Attached, Mode::Measure, pace, prof);
    CHECK(a.limiter_engage);
    CHECK(a.fg_on);                 // action=0 -> FG
    CHECK(!a.capture_on);
    CHECK_EQ(a.k, 2u);
    CHECK_EQ(a.out_cap_hz, 116u);
    CHECK_EQ(a.in_tick_us, cap_tick_us(2u, 116u));   // 17241
}

void test_connected_actuation_by_mode() {
    SessionProfile prof{};
    prof.cap_hz = 116u; prof.refresh_hz = 120u;
    PaceView pace{}; pace.valid = true; pace.refresh_hz = 120u; pace.k = 3u;
    const uint64_t expect_tick = cap_tick_us(3u, 116u);   // == fg auto，见 test_ticks

    // RUN：FG on、不采集、反压开
    pace.state = kStateRun;
    Actuation r = producer_actuation(ProducerPhase::ConnectedRun, Mode::Run, pace, prof);
    CHECK(r.limiter_engage);
    CHECK(r.fg_on);
    CHECK(!r.capture_on);
    CHECK(r.backpressure);
    CHECK_EQ(r.k, 3u);
    CHECK_EQ(r.in_tick_us, expect_tick);

    // MEASURE：FG on、采集开、反压关
    pace.state = kStateMeasure;
    Actuation m = producer_actuation(ProducerPhase::ConnectedRun, Mode::Measure, pace, prof);
    CHECK(m.fg_on);
    CHECK(m.capture_on);
    CHECK(!m.backpressure);

    // OneX：FG off、不采集、反压关（仍受 cap 限）
    pace.state = kState1x;
    Actuation x = producer_actuation(ProducerPhase::ConnectedRun, Mode::OneX, pace, prof);
    CHECK(!x.fg_on);
    CHECK(!x.capture_on);
    CHECK(!x.backpressure);
    CHECK(x.limiter_engage);        // cap 仍开 -> 1X/菜单也限到 ≤ cap
}

void test_consumer_lifecycle() {
    ConsumerSession cs;
    ConsumerSession::Input in{};
    in.producer_settle_ms = 150u; in.connect_settle_ms = 50u;
    in.detach_grace_ms = 3000u; in.hold_ms = 100u; in.timeout_ms = 400u;

    // 无生产者 -> Searching
    CHECK_EQ(static_cast<uint32_t>(cs.step(in).phase), static_cast<uint32_t>(ConsumerPhase::Searching));

    // 生产者出现但未稳定（< producer_settle）-> 仍 Searching（去抖）
    in.producer.fresh = true; in.producer.seen = true; in.now_ms = 100u;
    ConsumerSession::Output o = cs.step(in);
    CHECK_EQ(static_cast<uint32_t>(o.phase), static_cast<uint32_t>(ConsumerPhase::Searching));
    CHECK(!o.send_baseline);
    in.now_ms = 250u;   // held 150 -> 稳定，进 Handshaking 并发基线
    o = cs.step(in);
    CHECK_EQ(static_cast<uint32_t>(o.phase), static_cast<uint32_t>(ConsumerPhase::Handshaking));
    CHECK(o.send_baseline);

    // 握手未 ack，超时 -> 重发
    in.now_ms = 250u + 400u;
    o = cs.step(in);
    CHECK_EQ(static_cast<uint32_t>(o.phase), static_cast<uint32_t>(ConsumerPhase::Handshaking));
    CHECK(o.send_baseline);

    // ack 但需 connect_settle(50)+hold：700 启动计时，800 提交
    in.ack_seen = true; in.now_ms = 700u;
    o = cs.step(in);
    CHECK_EQ(static_cast<uint32_t>(o.phase), static_cast<uint32_t>(ConsumerPhase::Handshaking));
    in.now_ms = 800u;   // held 100>=50, since commit(250)>=hold
    o = cs.step(in);
    CHECK_EQ(static_cast<uint32_t>(o.phase), static_cast<uint32_t>(ConsumerPhase::ConnectedRun));
    CHECK(o.ready_to_run);

    // 生产者失联：grace 内保持 ConnectedRun，过 grace -> Searching
    in.ack_seen = false; in.producer.fresh = false; in.now_ms = 1000u;
    o = cs.step(in);
    CHECK_EQ(static_cast<uint32_t>(o.phase), static_cast<uint32_t>(ConsumerPhase::ConnectedRun));
    in.now_ms = 1000u + 3000u - 1u;   // held 2999 < 3000
    o = cs.step(in);
    CHECK_EQ(static_cast<uint32_t>(o.phase), static_cast<uint32_t>(ConsumerPhase::ConnectedRun));
    in.now_ms = 1000u + 3000u;        // held 3000 -> 回 Searching
    o = cs.step(in);
    CHECK_EQ(static_cast<uint32_t>(o.phase), static_cast<uint32_t>(ConsumerPhase::Searching));
}

void test_leases() {
    mgpu::DfSync s{};
    // 消费者从未心跳
    CHECK(!read_consumer_lease(s, 1000u, 500u).seen);
    // 新鲜
    s.hb_consumer_ms = 1000u;
    PeerLease l = read_consumer_lease(s, 1200u, 500u);
    CHECK(l.seen); CHECK(l.fresh); CHECK_EQ(l.age_ms, 200u);
    // 过期
    PeerLease e = read_consumer_lease(s, 1600u, 500u);
    CHECK(e.seen); CHECK(!e.fresh);

    // 生产者：无 hb 时退回 pub_seq
    mgpu::DfSync p{};
    CHECK(!read_producer_lease(p, 1000u).seen);
    p.pub_seq = 7u;
    CHECK(read_producer_lease(p, 1000u).fresh);
    // 有 hb 时按 hb 判活
    p.hb_producer_ms = 5000u;
    CHECK(read_producer_lease(p, 5200u, 500u).fresh);
    CHECK(!read_producer_lease(p, 5600u, 500u).fresh);
}

// 相位/模式名字（日志用）应稳定、无歧义。
void test_names() {
    CHECK(std::strcmp(to_string(ProducerPhase::Boot), "Boot") == 0);
    CHECK(std::strcmp(to_string(ProducerPhase::Standalone), "Standalone") == 0);
    CHECK(std::strcmp(to_string(ProducerPhase::Attached), "Attached") == 0);
    CHECK(std::strcmp(to_string(ProducerPhase::ConnectedRun), "ConnectedRun") == 0);
    CHECK(std::strcmp(to_string(ConsumerPhase::Searching), "Searching") == 0);
    CHECK(std::strcmp(to_string(ConsumerPhase::Handshaking), "Handshaking") == 0);
    CHECK(std::strcmp(to_string(ConsumerPhase::ConnectedRun), "ConnectedRun") == 0);
    CHECK(std::strcmp(to_string(Mode::OneX), "1X") == 0);
    CHECK(std::strcmp(to_string(Mode::Run), "Run") == 0);
    CHECK(std::strcmp(to_string(Role::Producer), "Producer") == 0);
}

// 33：会话相位进 telemetry —— 每秒 JSONL 行应带 sess_phase/sess_settling/sess_engage；
//     相位过渡事件码存在（离线据事件环画相位时间轴）。
void test_telemetry_session_schema() {
    mgpu::fg::Telemetry t{};
    t.c.sess_phase = 3u; t.c.sess_settling = 1u; t.c.sess_engage = 1u;
    const std::string line = t.to_json_line(1u, 1000u);
    CHECK(line.find("\"sess_phase\":3") != std::string::npos);
    CHECK(line.find("\"sess_settling\":1") != std::string::npos);
    CHECK(line.find("\"sess_engage\":1") != std::string::npos);
    CHECK_EQ(static_cast<uint32_t>(mgpu::fg::kEvSessStandalone), 13u);
    CHECK_EQ(static_cast<uint32_t>(mgpu::fg::kEvSessAttached), 14u);
    CHECK_EQ(static_cast<uint32_t>(mgpu::fg::kEvSessConnected), 15u);
    CHECK_EQ(static_cast<uint32_t>(mgpu::fg::kEvSessDetach), 16u);
}

}  // namespace

int main() {
    test_ticks();
    test_standalone_never_engages();
    test_producer_lifecycle();
    test_transition_no_flap();
    test_transition_stepwise();
    test_attached_actuation();
    test_connected_actuation_by_mode();
    test_consumer_lifecycle();
    test_leases();
    test_names();
    test_telemetry_session_schema();
    std::printf("%s: pass=%d fail=%d\n", g_fail ? "FAIL" : "OK", g_pass, g_fail);
    return g_fail ? 1 : 0;
}
