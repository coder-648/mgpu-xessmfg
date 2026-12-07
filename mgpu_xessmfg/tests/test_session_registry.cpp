// ============================================================================
//  mgpu_xessmfg / tests / test_session_registry.cpp
//
//  多 worker 会话成员表 + 数据面绑定（33 §7）校验：
//    · 成员增删 / 重复 id；
//    · 手动步进（ConsumerSession）：覆盖 required -> healthy；
//    · 数据面绑定 sweep()：leader 通过 DfSync 通道读写，把 worker 拉起/掉线重连；
//      失联单 worker 只让它自己回 Searching、不撕裂其它成员；
//    · 动作表来自会话 profile。
// ============================================================================
#include <cstdint>
#include <cstdio>

#include "mgpu/runtime/session_registry.h"
#include "mgpu_shared.h"   // mgpu::DfSync

static int g_fail = 0, g_pass = 0;
#define CHECK(cond) do { if (cond) { ++g_pass; } else { ++g_fail; \
    std::printf("FAIL %s:%d  %s\n", __FILE__, __LINE__, #cond); } } while (0)
#define CHECK_EQ(a, b) do { auto _a = (a); auto _b = (b); if (_a == _b) { ++g_pass; } else { \
    std::printf("FAIL %s:%d  %s(%lld) != %s(%lld)\n", __FILE__, __LINE__, \
    #a, (long long)_a, #b, (long long)_b); ++g_fail; } } while (0)

namespace {
using namespace mgpu::fg;

ConsumerSession::Input cin_fresh(uint64_t now) {
    ConsumerSession::Input in{};
    in.now_ms = now; in.producer.fresh = true; in.producer.seen = true; in.ack_seen = true;
    in.producer_settle_ms = 0; in.connect_settle_ms = 0; in.detach_grace_ms = 0; in.hold_ms = 0;
    return in;
}
void drive_manual(SessionRegistry& r, uint32_t id, uint64_t base) {
    for (int k = 0; k < 3; ++k) { (void)r.step(id, cin_fresh(base + static_cast<uint64_t>(k))); }
}
// worker 侧替身：心跳 + 见 hs_req 即 ack（跨通道回写）。
void worker_tick(mgpu::DfSync& ch, uint64_t t) {
    ch.hb_producer_ms = t;
    if (ch.hs_req != 0u) { ch.hs_ack = ch.hs_req; }
}

void test_registry_basic() {
    SessionRegistry r;
    CHECK_EQ(r.member_count(), 0u);
    const int a = r.add(1, Role::Producer, kTaskFgInterp);
    CHECK(a >= 0);
    CHECK_EQ(r.find(1), a);
    CHECK(r.add(1, Role::Producer, kTaskFgInterp) < 0);
    CHECK_EQ(r.member_count(), 1u);
    CHECK(r.remove(1));
    CHECK_EQ(r.member_count(), 0u);
    CHECK(!r.remove(9));
}

void test_manual_coverage() {
    SessionRegistry r;
    r.set_required(kTaskFgInterp | kTaskSpatialUp);
    r.add(10, Role::Producer, kTaskFgInterp | kTaskColourConvert);
    r.add(20, Role::Producer, kTaskSpatialUp);
    CHECK(!r.healthy());
    drive_manual(r, 10, 100u);
    drive_manual(r, 20, 200u);
    CHECK(r.connected(10)); CHECK(r.connected(20)); CHECK(r.healthy());
    CHECK_EQ(r.bound_of(10) & kTaskFgInterp, kTaskFgInterp);
    CHECK_EQ(r.bound_of(20) & kTaskSpatialUp, kTaskSpatialUp);
    CHECK_EQ(r.bound_of(10) & kTaskColourConvert, 0u);
    // 手动让 20 回 Searching（失联）
    ConsumerSession::Input gone{};
    gone.now_ms = 300u; gone.producer.fresh = false;
    gone.producer_settle_ms = 0; gone.connect_settle_ms = 0; gone.detach_grace_ms = 0; gone.hold_ms = 0;
    (void)r.step(20, gone);
    CHECK(!r.connected(20)); CHECK(r.connected(10)); CHECK(!r.healthy());
}

void test_sweep_channel_binding() {
    SessionRegistry r;
    SessionProfile p{}; p.cap_hz = 116u; p.refresh_hz = 120u;
    r.set_profile(p);
    r.set_required(kTaskFgInterp | kTaskSpatialUp);
    r.add(10, Role::Producer, kTaskFgInterp);
    r.add(20, Role::Producer, kTaskSpatialUp);
    mgpu::DfSync chA{}, chB{};
    CHECK(r.bind(10, &chA)); CHECK(r.bind(20, &chB));

    // 连接阶段：两 worker 都活，leader 每拍 sweep。
    for (uint64_t t = 100u; t <= 800u; t += 50u) {
        worker_tick(chA, t); worker_tick(chB, t); (void)r.sweep(t);
    }
    CHECK(r.connected(10)); CHECK(r.connected(20)); CHECK(r.healthy());
    CHECK_EQ(chA.cap_max_hz, 116u);
    CHECK_EQ(chA.pace.valid, mgpu::kDfPaceClockValid);
    CHECK(chA.hs_req >= 1u);

    // A 停心跳（worker_tick(chA) 不再调用）；B 继续。
    worker_tick(chB, 2000u);
    (void)r.sweep(2000u);                 // A 失联起算（未过 grace，仍 ConnectedRun）
    worker_tick(chB, 5200u);
    (void)r.sweep(5200u);                 // A 过 3s grace -> Searching
    CHECK(!r.connected(10));
    CHECK(r.connected(20));
    CHECK(!r.covered(kTaskFgInterp));
    CHECK(r.covered(kTaskSpatialUp));
    CHECK(!r.healthy());

    // A 复活：恢复心跳 + ack -> 重新连接（leader 重发基线）。
    for (uint64_t t = 5400u; t <= 6400u; t += 50u) {
        worker_tick(chA, t); worker_tick(chB, t); (void)r.sweep(t);
    }
    CHECK(r.connected(10));
    CHECK(r.healthy());
}

void test_actuation_from_profile() {
    SessionRegistry r;
    SessionProfile p{}; p.cap_hz = 116u; p.refresh_hz = 120u; p.k_init = 1u; p.action = 1u;
    r.set_profile(p);
    r.add(7, Role::Producer, kTaskFgInterp);
    drive_manual(r, 7, 100u);
    const Actuation a = r.actuation(7, Mode::Run, PaceView{});
    CHECK(a.limiter_engage);
    CHECK_EQ(a.out_cap_hz, 116u);
}

}  // namespace

int main() {
    test_registry_basic();
    test_manual_coverage();
    test_sweep_channel_binding();
    test_actuation_from_profile();
    std::printf("%s: pass=%d fail=%d\n", g_fail ? "FAIL" : "OK", g_pass, g_fail);
    return g_fail ? 1 : 0;
}
