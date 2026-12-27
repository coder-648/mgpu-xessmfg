// ============================================================================
//  mgpu_xessmfg / tools / perf / win / test_fg_bus.cpp
//  ★ 2026-12-25（docs/rewrite/84 §8）：FG Event Bus v2 基础冒烟测试。
//    t1 ring FIFO + 回绕        t2 ctrl 满 / info 丢弃
//    t3 Peer 双向 + ack + 顺序   t4 重传（接收方延迟 pump）
//    t5 ping/pong + 存活         t6 对端进程死 → liveness=3
//    t7 跨进程（自拉 --child）
//  用法：test_fg_bus.exe            跑全部
//        test_fg_bus.exe --child <base>   子进程模式（t7 用）
// ============================================================================
#ifndef NOMINMAX
#define NOMINMAX
#endif
#include <windows.h>
#include <cstdio>
#include <cstring>
#include <string>
#include <thread>
#include <atomic>
#include "mgpu/transport/fg_bus.h"
#include "mgpu/transport/fg_ring.h"
#include "mgpu/runtime/fg_peer.h"

using namespace mgpu::fg;
using namespace mgpu::fg::bus;

static int g_fail = 0;
#define CHECK(c, msg)                                                        \
    do {                                                                     \
        if (!(c)) { std::printf("  [FAIL] %s (%s:%d)\n", msg, __FILE__, __LINE__); ++g_fail; } \
        else { std::printf("  [ok]   %s\n", msg); }                          \
    } while (0)

static std::wstring mk(const wchar_t* tag) {
    wchar_t b[160]{};
    _snwprintf_s(b, 160, _TRUNCATE, L"Local\\mgpu_fg_t_%lu_%s",
                 static_cast<unsigned long>(GetCurrentProcessId()), tag);
    return std::wstring(b);
}

// ---------------------------------------------------------------- t1 + t2
struct Sink { uint32_t n = 0; uint32_t last_seq = 0; bool ordered = true; uint32_t bytes = 0; };

static void ring_cb(void* u, const EvHdr& h, const void* p, uint32_t len) {
    auto* s = static_cast<Sink*>(u);
    if (h.seq != s->last_seq + 1u) { s->ordered = false; }
    s->last_seq = h.seq;
    ++s->n;
    s->bytes += len + static_cast<uint32_t>(sizeof(EvHdr));
    (void)p;
}

static void test_ring_fifo_wrap() {
    std::printf("t1 ring FIFO + wrap\n");
    const std::wstring rn = mk(L"r1"), ev = mk(L"r1ev");
    Ring w = Ring::create(rn.c_str(), ev.c_str(), GetCurrentProcessId(), 1u, 1024u, 512u);
    Ring r = Ring::open(rn.c_str(), ev.c_str());
    CHECK(w.valid() && r.valid(), "create/open");
    Sink s{};
    uint32_t sent = 0u;
    for (uint32_t i = 1u; i <= 3000u; ++i) {
        EvHdr h{};
        h.type = kEvStat; h.src = kRoleP; h.seq = i; h.sid = i;
        uint64_t pay = i * 131ull;
        while (!w.write(false, h, &pay, sizeof(pay))) { (void)r.drain(false, &ring_cb, &s); }
        ++sent;
        if ((i % 17u) == 0u) { (void)r.drain(false, &ring_cb, &s); }
    }
    (void)r.drain(false, &ring_cb, &s);
    CHECK(s.n == 3000u, "3000 records received");
    CHECK(s.ordered, "seq contiguous (ring wrap ok)");
    CHECK(sent == 3000u, "sent 3000");
    const RingStats st = w.stats();
    CHECK(st.ovf_ctrl == 0u && st.drops == 0u, "no overflow/drops");
    w.close(); r.close();
}

static void test_overflow_policy() {
    std::printf("t2 ctrl full / info drop\n");
    const std::wstring rn = mk(L"r2"), ev = mk(L"r2ev");
    Ring w = Ring::create(rn.c_str(), ev.c_str(), GetCurrentProcessId(), 1u, 256u, 128u);
    Ring r = Ring::open(rn.c_str(), ev.c_str());
    CHECK(w.valid() && r.valid(), "create/open small caps");
    uint32_t n = 0u;
    EvHdr h{};
    h.type = kEvStat; h.src = kRoleP;
    uint8_t pay[48]{};
    while (n < 1000u) {
        h.seq = n + 1u;
        if (!w.write(false, h, pay, sizeof(pay))) { break; }
        ++n;
    }
    CHECK(n > 0u && n < 1000u, "ctrl write stops when full (not silently dropped)");
    Sink s{};
    (void)r.drain(false, &ring_cb, &s);
    CHECK(s.n == n && s.ordered, "all accepted ctrl records delivered in order");
    CHECK(w.stats().ovf_ctrl > 0u, "overflow_ctrl counted");
    uint32_t m = 0u;
    while (m < 1000u) {
        h.seq = 10000u + m;
        if (!w.write(true, h, pay, sizeof(pay))) { break; }
        ++m;
    }
    const RingStats st = w.stats();
    CHECK(m > 0u && st.ovf_info > 0u, "info lane drops when full (counted)");
    Sink s2{};
    (void)r.drain(true, &ring_cb, &s2);
    CHECK(s2.n == m, "info records received = accepted");
    w.close(); r.close();
}

// ---------------------------------------------------------------- t3..t6
struct Recv {
    std::atomic<uint32_t> n{0};
    std::atomic<uint32_t> last{0};
    std::atomic<bool> ordered{true};
    std::atomic<uint32_t> payload_err{0};
};

static void peer_cb(void* u, const EvHdr& h, const void* p, uint32_t len) {
    auto* r = static_cast<Recv*>(u);
    if (h.type == kEvPing || h.type == kEvPong || h.type == kEvAck) { return; }
    if (len >= sizeof(EvUserEnabled)) {
        const auto* ue = static_cast<const EvUserEnabled*>(p);
        if (ue->user_seq != h.sid) { r->payload_err.fetch_add(1); }
    }
    const uint32_t prev = r->last.exchange(h.sid);
    if (h.sid != prev + 1u) { r->ordered.store(false); }
    r->n.fetch_add(1);
}

static void test_peer_ack_order() {
    std::printf("t3 Peer 双向 + ack + 顺序\n");
    const std::wstring base = mk(L"p3");
    Peer p, s;
    Peer::Config cp; cp.role = kRoleP; cp.ping_ms = 0;
    Peer::Config cs; cs.role = kRoleS; cs.ping_ms = 0;
    CHECK(p.start(base.c_str(), cp, true), "P start (creator)");
    CHECK(s.start(base.c_str(), cs, false), "S start (joiner)");
    Recv rec{};
    s.on(kEvUserEnabled, &peer_cb, &rec);
    std::atomic<bool> stop{false};
    std::thread ts([&] { while (!stop.load()) { s.pump(5u); } });
    const uint32_t N = 300u;
    for (uint32_t i = 1u; i <= N; ++i) {
        EvUserEnabled ue{}; ue.on = 1u; ue.user_seq = i;
        while (p.unacked_count() >= 60u) { p.pump(2u); }   // 未确认窗口 64：有界流控
        while (p.send_auto(kEvUserEnabled, &ue, sizeof(ue), i) == 0u) { p.pump(1u); }
        if ((i % 8u) == 0u) { p.pump(0u); }
    }
    const uint64_t t0 = GetTickCount64();
    while (p.unacked_count() != 0u && GetTickCount64() - t0 < 4000u) { p.pump(5u); }
    CHECK(p.unacked_count() == 0u, "all 300 acks received (unacked==0)");
    CHECK(p.ack_timeouts() == 0u && p.stats().tx_window_ovf == 0u, "no ack timeout / no window overrun");
    CHECK(rec.n.load() == N, "S received 300");
    CHECK(rec.ordered.load(), "order preserved");
    CHECK(rec.payload_err.load() == 0u, "payload intact");
    CHECK(p.stats().rx_ack >= N, "rx_ack >= 300");
    stop.store(true);
    ts.join();
    p.close(); s.close();
}

static void test_retransmit() {
    std::printf("t4 重传（接收方延迟 pump）\n");
    const std::wstring base = mk(L"p4");
    Peer p, s;
    Peer::Config cp; cp.role = kRoleP; cp.ping_ms = 0; cp.ack_timeout_ms = 100u; cp.max_retry = 5u;
    Peer::Config cs; cs.role = kRoleS; cs.ping_ms = 0;
    CHECK(p.start(base.c_str(), cp, true), "start");
    CHECK(s.start(base.c_str(), cs, false), "start");
    Recv rec{};
    s.on(kEvUserEnabled, &peer_cb, &rec);
    EvUserEnabled ue{}; ue.on = 1u; ue.user_seq = 1u;
    const uint32_t seq = p.send_auto(kEvUserEnabled, &ue, sizeof(ue), 1u);
    CHECK(seq != 0u, "sent");
    for (int i = 0; i < 15; ++i) { p.pump(10u); }         // S 不 pump（150ms）→ P 应重传 1 次
    CHECK(p.stats().tx_retransmit >= 1u, "sender retransmitted while unacked");
    CHECK(p.unacked_count() == 1u, "still pending");
    for (int i = 0; i < 20; ++i) { s.pump(5u); }          // S 开始 pump → 收到多份同一 seq + 自动 ack
    for (int i = 0; i < 20; ++i) { p.pump(5u); }
    CHECK(p.unacked_count() == 0u, "ack resolves after receiver pumps");
    CHECK(s.stats().rx_dup >= 1u, "duplicates detected by seq");
    CHECK(rec.n.load() >= 1u, "handler ran (idempotent)");
    p.close(); s.close();
}

static void test_ping_liveness() {
    std::printf("t5 ping/pong + 存活\n");
    const std::wstring base = mk(L"p5");
    Peer p, s;
    Peer::Config cp; cp.role = kRoleP; cp.ping_ms = 30u; cp.stall_ms = 500u;
    Peer::Config cs; cs.role = kRoleS; cs.ping_ms = 30u; cs.stall_ms = 500u;
    CHECK(p.start(base.c_str(), cp, true), "start");
    CHECK(s.start(base.c_str(), cs, false), "start");
    for (int i = 0; i < 30; ++i) { p.pump(5u); s.pump(5u); }
    CHECK(p.last_rtt_us() > 0u, "rtt measured (pong parsed)");
    CHECK(p.peer_liveness() == 1u, "liveness == ok (P)");
    CHECK(s.peer_liveness() == 1u, "liveness == ok (S)");
    p.close(); s.close();

    const std::wstring base2 = mk(L"p6");
    Peer a, b;
    Peer::Config c1; c1.role = kRoleP; c1.ping_ms = 0; c1.pid = 0xFFFFFFF0u;
    Peer::Config c2; c2.role = kRoleS; c2.ping_ms = 0;
    CHECK(a.start(base2.c_str(), c1, true), "start (bogus peer pid)");
    CHECK(b.start(base2.c_str(), c2, false), "start (observer)");
    for (int i = 0; i < 5; ++i) { a.pump(2u); b.pump(2u); }
    CHECK(b.peer_liveness() == 3u, "liveness == dead for nonexistent pid");
    a.close(); b.close();
}

// ---------------------------------------------------------------- t7 child / parent
static void on_active_cb(void* u, const EvHdr& h, const void*, uint32_t) {
    if (h.type == kEvSessionActive) { static_cast<bool*>(u)[0] = true; }
}

static int child_main(const wchar_t* base) {
    Peer w;
    Peer::Config cw; cw.role = kRoleW;
    if (!w.start(base, cw, false)) { std::printf("[child] start failed\n"); return 2; }
    bool got_active = false;
    w.on(kEvSessionActive, &on_active_cb, &got_active);
    EvWorkerReady wr{};
    wr.sid = 7u; wr.pid = static_cast<uint32_t>(GetCurrentProcessId());
    wr.layout_gen = 1u; wr.plan_id = 1u; wr.xefg_ready = 1u;
    (void)w.send_auto(kEvWorkerReady, &wr, sizeof(wr), 7u);
    const uint64_t t0 = GetTickCount64();
    while (!got_active && GetTickCount64() - t0 < 3000u) { w.pump(20u); }
    for (int i = 0; i < 10 && w.unacked_count() != 0u; ++i) { w.pump(20u); }
    std::printf("[child] active=%d\n", got_active ? 1 : 0);
    std::fflush(stdout);
    w.close();
    return got_active ? 0 : 3;
}

static void on_ready_cb(void* u, const EvHdr& h, const void*, uint32_t) {
    if (h.type == kEvWorkerReady) { static_cast<std::atomic<uint32_t>*>(u)->store(h.sid); }
}

static void test_cross_process() {
    std::printf("t7 跨进程（--child）\n");
    const std::wstring base = mk(L"x7");
    Peer p;
    Peer::Config cp; cp.role = kRoleP; cp.ping_ms = 0;
    CHECK(p.start(base.c_str(), cp, true), "P start (creator)");
    std::atomic<uint32_t> got_ready{0};
    p.on(kEvWorkerReady, &on_ready_cb, &got_ready);
    wchar_t exe[MAX_PATH]{};
    GetModuleFileNameW(nullptr, exe, MAX_PATH);
    std::wstring cmd = L"\"";
    cmd += exe;
    cmd += L"\" --child \"";
    cmd += base;
    cmd += L"\"";
    STARTUPINFOW si{}; si.cb = sizeof(si);
    PROCESS_INFORMATION pi{};
    const BOOL ok = CreateProcessW(exe, &cmd[0], nullptr, nullptr, FALSE, 0, nullptr, nullptr, &si, &pi);
    CHECK(ok != 0, "spawn child process");
    if (ok != 0) {
        const uint64_t t0 = GetTickCount64();
        while (got_ready.load() == 0u && GetTickCount64() - t0 < 3000u) { p.pump(10u); }
        CHECK(got_ready.load() == 7u, "parent received EvWorkerReady(sid=7) from child");
        EvSessionActive sa{};
        sa.sid = 7u; sa.worker_pid = static_cast<uint32_t>(pi.dwProcessId);
        sa.layout_gen = 1u; sa.pace_k = 4u; sa.worker_gen = 1u;
        (void)p.send_auto(kEvSessionActive, &sa, sizeof(sa), 7u);
        for (int i = 0; i < 60; ++i) {
            p.pump(10u);
            if (WaitForSingleObject(pi.hProcess, 0) == WAIT_OBJECT_0) { break; }
        }
        for (int i = 0; i < 20 && p.unacked_count() != 0u; ++i) { p.pump(10u); }
        DWORD code = 99;
        (void)GetExitCodeProcess(pi.hProcess, &code);
        CHECK(code == 0u, "child exit code 0 (it received EvSessionActive)");
        CloseHandle(pi.hThread);
        CloseHandle(pi.hProcess);
        CHECK(p.unacked_count() == 0u, "EvSessionActive acked by child");
    }
    p.close();
}

int main(int argc, char** argv) {
    if (argc >= 3 && std::strcmp(argv[1], "--child") == 0) {
        wchar_t wb[256]{};
        MultiByteToWideChar(CP_UTF8, 0, argv[2], -1, wb, 256);
        return child_main(wb);
    }
    std::printf("=== fg_bus smoke (pid=%lu) ===\n", static_cast<unsigned long>(GetCurrentProcessId()));
    test_ring_fifo_wrap();
    test_overflow_policy();
    test_peer_ack_order();
    test_retransmit();
    test_ping_liveness();
    test_cross_process();
    std::printf("\n=== RESULT: %s (%d failures) ===\n", g_fail == 0 ? "PASS" : "FAIL", g_fail);
    std::fflush(stdout);
    return g_fail == 0 ? 0 : 1;
}
