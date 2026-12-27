// ============================================================================
//  mgpu_xessmfg / tools / perf / win / test_fg_session.cpp
//  ★ 2026-12-25（docs/rewrite/84 §8/§15.5）：三端事件会话冒烟（复现台，无 D3D）。
//    · P = ProducerSup（本进程，creator）
//    · S = Supervisor（子进程 --sup，真实 fg_supervisor_win.cpp）
//    · W = 协议替身 worker（子进程 --worker，等真 worker 接入后替换）
//  覆盖：握手 / 建会话 / 抖动合并（零边沿）/ 真 off 1X 保活 / resume / 长 off 回收
//        / 新会话（新 sid）/ 运行中改几何（Relayout gen+1）。
// ============================================================================
#ifndef NOMINMAX
#define NOMINMAX
#endif
#include <windows.h>
#include <tlhelp32.h>
#include <cstdio>
#include <cstring>
#include <cstdlib>
#include <string>
#include <atomic>
#include "mgpu/transport/fg_bus.h"
#include "mgpu/runtime/fg_producer_sup.h"
#include "mgpu/runtime/fg_supervisor.h"
#include "mgpu/runtime/fg_worker.h"

using namespace mgpu::fg;
using namespace mgpu::fg::bus;

static int g_fail = 0;
#define CHECK(c, msg)                                                        \
    do {                                                                     \
        if (!(c)) { std::printf("  [FAIL] %s (line %d)\n", msg, __LINE__); ++g_fail; } \
        else { std::printf("  [ok]   %s\n", msg); }                          \
    } while (0)

static std::wstring to_w(const char* s) {
    wchar_t b[1024]{};
    MultiByteToWideChar(CP_UTF8, 0, s ? s : "", -1, b, 1024);
    return std::wstring(b);
}

// ---------------------------------------------------------------- worker 进程（真实 FgWorker 状态机）
struct WHookState { uint32_t pauses = 0, resumes = 0, flushes = 0, resets = 0; bool active = false, stop = false; };

static bool w_plan_cb(void*, uint32_t, uint8_t* out, uint32_t cap,
                      uint32_t* len, uint32_t* pace, uint32_t* plan_id) {
    const uint32_t n = 16u;
    if (n > cap) { return false; }
    for (uint32_t i = 0u; i < n; ++i) { out[i] = static_cast<uint8_t>(i + 1u); }
    *len = n; *pace = 4u; *plan_id = 1u;
    return true;
}
static void w_on_active(void* u, uint32_t, uint32_t) { static_cast<WHookState*>(u)->active = true; }
static void w_on_pause(void* u, uint32_t, uint32_t) { ++static_cast<WHookState*>(u)->pauses; }
static void w_on_resume(void* u, uint32_t) { ++static_cast<WHookState*>(u)->resumes; }
static void w_on_flush(void* u, uint32_t, uint32_t) { ++static_cast<WHookState*>(u)->flushes; }
static void w_on_reset_layout(void* u, uint32_t, uint32_t, uint32_t, uint32_t) {
    ++static_cast<WHookState*>(u)->resets;
}
static void w_on_stop(void* u, uint32_t, uint32_t) { static_cast<WHookState*>(u)->stop = true; }

static int worker_main(const wchar_t* wlink, uint32_t sid) {
    WHookState hs{};
    FgWorker::Hooks hk{};
    hk.user = &hs;
    hk.plan = &w_plan_cb;
    hk.on_active = &w_on_active;
    hk.on_pause = &w_on_pause;
    hk.on_resume = &w_on_resume;
    hk.on_flush = &w_on_flush;
    hk.on_reset_layout = &w_on_reset_layout;
    hk.on_stop = &w_on_stop;
    FgWorker w;
    if (!w.start(wlink, sid, hk, 100u)) { std::printf("[wk] start failed\n"); return 2; }
    const uint64_t t0 = GetTickCount64();
    while (GetTickCount64() - t0 < 20000ull) {
        w.pump(5u);
        if (w.should_exit()) { break; }
    }
    std::printf("[wk] sid=%u active=%d gen=%u pauses=%u resumes=%u flushes=%u resets=%u stop=%d exit=%u\n",
                sid, hs.active ? 1 : 0, w.layout_gen(), hs.pauses, hs.resumes, hs.flushes,
                hs.resets, hs.stop ? 1 : 0, w.exit_reason());
    std::fflush(stdout);
    return 0;
}

// ---------------------------------------------------------------- supervisor 进程
static int sup_main(const wchar_t* base, const wchar_t* worker_exe, const std::wstring& worker_args) {
    Supervisor sup;
    Supervisor::Config c;
    c.worker_exe = worker_exe;
    c.worker_args = worker_args;
    c.instance = 9u; c.ping_ms = 100u;
    c.spawn_timeout_ms = 2500u; c.ready_timeout_ms = 2000u; c.stop_timeout_ms = 1200u;
    if (!sup.start(base, c)) { std::printf("[sup] start failed\n"); return 2; }
    const uint64_t t0 = GetTickCount64();
    uint32_t last_st = 0xFFFFFFFFu;
    while (GetTickCount64() - t0 < 25000ull) {
        sup.tick(5u);
        const uint32_t st = sup.state();
        if (st != last_st) {
            last_st = st;
            std::printf("[sup] state=%s sid=%u pid=%u gen=%u\n",
                        Supervisor::state_name(st), sup.sid(), sup.worker_pid(), sup.layout_gen());
            std::fflush(stdout);
        }
        if (!sup.p_peer().running()) { break; }
        if (sup.p_peer().peer_liveness() == 3u) { break; }   // P 进程结束
    }
    const auto& k = sup.counters();
    std::printf("[sup] exit accept=%u reject=%u active=%u end=%u endack=%u fault=%u "
                "pause=%u resume=%u flush=%u resetsess=%u resetlay=%u spawn=%u wexit=%u\n",
                k.accept, k.reject, k.active, k.end, k.end_ack, k.fault,
                k.pause_fwd, k.resume_fwd, k.flush_fwd, k.reset_session, k.reset_layout,
                k.worker_spawn, k.worker_exit);
    std::fflush(stdout);
    sup.shutdown();
    return 0;
}

// ---------------------------------------------------------------- P 驱动（父进程）
// 找 parent 的直接子进程里名为 test_fg_session.exe 的那个（= S 拉起的 worker）
static uint32_t find_worker_child(uint32_t parent) {
    HANDLE snap = CreateToolhelp32Snapshot(TH32CS_SNAPPROCESS, 0);
    if (snap == INVALID_HANDLE_VALUE) { return 0u; }
    PROCESSENTRY32W e{};
    e.dwSize = sizeof(e);
    uint32_t found = 0u;
    if (Process32FirstW(snap, &e) != 0) {
        do {
            if (e.th32ParentProcessID == parent && e.th32ProcessID != parent &&
                wcsstr(e.szExeFile, L"test_fg_session") != nullptr) {
                found = static_cast<uint32_t>(e.th32ProcessID);
                break;
            }
        } while (Process32NextW(snap, &e) != 0);
    }
    CloseHandle(snap);
    return found;
}

static bool wait_state(ProducerSup& p, uint32_t want, uint32_t ms) {
    const uint64_t t0 = GetTickCount64();
    while (GetTickCount64() - t0 < ms) {
        p.pump(5u);
        if (p.state() == want) { return true; }
    }
    return p.state() == want;
}

template <class F>
static bool wait_until(ProducerSup& p, uint32_t ms, F&& pred) {
    const uint64_t t0 = GetTickCount64();
    while (GetTickCount64() - t0 < ms) {
        p.pump(5u);
        if (pred()) { return true; }
    }
    return pred();
}

int main(int argc, char** argv) {
    if (argc >= 4 && std::strcmp(argv[1], "--worker") == 0) {
        return worker_main(to_w(argv[2]).c_str(),
                           static_cast<uint32_t>(std::strtoul(argv[3], nullptr, 10)));
    }
    if (argc >= 5 && std::strcmp(argv[1], "--sup") == 0) {
        const std::wstring base = to_w(argv[2]);
        const std::wstring exe = to_w(argv[3]);
        std::wstring args;
        for (int i = 4; i < argc; ++i) {
            if (!args.empty()) { args += L" "; }
            args += to_w(argv[i]);
        }
        return sup_main(base.c_str(), exe.c_str(), args);
    }

    wchar_t exe[MAX_PATH]{};
    GetModuleFileNameW(nullptr, exe, MAX_PATH);
    wchar_t basebuf[256]{};
    _snwprintf_s(basebuf, 256, _TRUNCATE, L"Local\\mgpu_fg_sess_t_%lu",
                 static_cast<unsigned long>(GetCurrentProcessId()));
    const std::wstring base = basebuf;
    std::printf("=== fg_session smoke (pid=%lu) ===\n",
                static_cast<unsigned long>(GetCurrentProcessId()));

    ProducerSup p;
    ProducerSup::Config c;
    c.instance = 7u; c.on_quiet_ms = 60u; c.evidence_timeout_ms = 0u;
    c.off_grace_ms = 800u; c.standby_teardown_ms = 700u; c.accept_timeout_ms = 500u;
    c.ping_ms = 100u; c.game_w = 1920u; c.game_h = 1080u;
    c.out_w = 3840u; c.out_h = 2160u; c.fmt = 24u; c.colour_space = 0u;
    CHECK(p.start(base.c_str(), c), "P start (ProducerSup, creator)");

    std::wstring cmd = L"\"" + std::wstring(exe) + L"\" --sup \"" + base + L"\" \"" + exe +
                       L"\" --worker {link} {sid}";
    STARTUPINFOW si{}; si.cb = sizeof(si);
    PROCESS_INFORMATION pi{};
    std::wstring cmdbuf = cmd;
    const BOOL ok = CreateProcessW(exe, &cmdbuf[0], nullptr, nullptr, FALSE, 0,
                                   nullptr, nullptr, &si, &pi);
    CHECK(ok != 0, "spawn Supervisor child");
    for (int i = 0; i < 200 && p.peer().stats().rx_ctrl == 0u; ++i) { p.pump(5u); }  // hello 握手
    CHECK(p.peer().stats().rx_ctrl > 0u, "P received HelloAck/FullState from S");

    // 1) 第一次会话
    p.set_game_fg(true); p.fg_evidence();
    CHECK(wait_state(p, ProducerSup::kActive, 3000u), "session active (accept+plan+ready)");
    const uint32_t sid1 = p.sid();
    CHECK(sid1 != 0u, "sid assigned");
    CHECK(p.layout_gen() == 1u, "layout_gen == 1 after first plan");
    CHECK(p.publish_mode() == ProducerSup::kPubFull, "publish mode = full");
    CHECK(p.counters().active == 1u, "active count == 1");
    CHECK(p.counters().session_req == 1u, "session_request count == 1");

    // 2) 抖动（off/on 在宽限内）：零边沿
    for (int i = 0; i < 10; ++i) {
        p.set_game_fg(false);
        for (int k = 0; k < 16; ++k) { p.pump(5u); }        // ~80ms < grace 250ms
        p.set_game_fg(true); p.fg_evidence();
        for (int k = 0; k < 6; ++k) { p.pump(5u); }
    }
    CHECK(p.state() == ProducerSup::kActive, "flap: state still Active");
    CHECK(p.sid() == sid1, "flap: sid unchanged");
    CHECK(p.counters().pause_sent == 0u, "flap: zero EvStreamPause");
    CHECK(p.counters().resume_sent == 0u, "flap: zero EvStreamResume");
    CHECK(p.counters().flush_sent == 0u, "flap: zero EvFlushHistory");
    CHECK(p.counters().grace_cancelled >= 10u, "flap: grace cancelled 10x");

    // 3) 真 off（>宽限）→ 1X 保活
    p.set_game_fg(false);
    CHECK(wait_state(p, ProducerSup::kSuspended, 2000u), "real off -> Suspended");
    CHECK(p.counters().pause_sent == 1u, "EvStreamPause sent once");
    CHECK(p.counters().flush_sent == 1u, "EvFlushHistory sent once on pause");
    CHECK(p.publish_mode() == ProducerSup::kPubColourOnly, "publish mode = colour-only");
    CHECK(p.sid() == sid1, "Suspended keeps same sid");

    // 4) resume（同一 sid）
    p.set_game_fg(true); p.fg_evidence();
    CHECK(wait_state(p, ProducerSup::kActive, 2000u), "resume -> Active");
    CHECK(p.counters().resume_sent == 1u, "EvStreamResume sent once");
    CHECK(p.counters().flush_sent == 2u, "EvFlushHistory sent again on resume");
    CHECK(p.sid() == sid1, "resume keeps same sid");
    CHECK(p.publish_mode() == ProducerSup::kPubFull, "publish mode = full after resume");
    CHECK(p.counters().session_req == 1u, "resume does not open new session");

    // 5) 长 off → 回收（End → S 停 worker → EndAck）
    p.set_game_fg(false);
    CHECK(wait_state(p, ProducerSup::kSuspended, 2000u), "long off -> Suspended");
    CHECK(wait_state(p, ProducerSup::kIdle, 3000u), "standby teardown -> Idle (End/EndAck completes)");
    CHECK(p.counters().session_end_sent == 1u, "EvSessionEnd sent once");
    CHECK(p.sid() == 0u, "sid cleared after teardown");

    // 6) 新会话（新 sid）
    p.set_game_fg(true); p.fg_evidence();
    CHECK(wait_state(p, ProducerSup::kActive, 3000u), "second session active");
    const uint32_t sid2 = p.sid();
    CHECK(sid2 != 0u && sid2 != sid1, "new sid != old sid");
    CHECK(p.counters().active == 2u, "active count == 2");

    // 7) 运行中改几何 → Relayout（gen+1）→ 回 Active
    //    注意：geometry() 后状态仍可能停在 Active（重置还没回来），必须等 relayout_req 与 gen 变化
    p.geometry(2560u, 1440u, 3840u, 2160u, 24u, 0u);
    CHECK(wait_until(p, 3000u, [&] {
              return p.counters().relayout_req >= 1u && p.state() == ProducerSup::kActive &&
                     p.layout_gen() == 2u;
          }), "relayout -> Active (gen 2)");
    CHECK(p.counters().relayout_req == 1u, "EvResetLayout handled once");
    CHECK(p.layout_gen() == 2u, "layout_gen incremented to 2");
    CHECK(p.active_gen() == 2u, "active_gen == 2");
    CHECK(p.publish_mode() == ProducerSup::kPubFull, "publish mode = full after relayout");
    CHECK(p.counters().active == 3u, "active count == 3");

    // 8) worker 崩溃 → S 先 EvResetSession{counters} 再同 sid 重拉（84 §8 ev_worker_kill）
    const uint32_t sid3 = p.sid();
    const uint32_t wpid = find_worker_child(static_cast<uint32_t>(pi.dwProcessId));
    CHECK(wpid != 0u, "found worker child pid");
    if (wpid != 0u) {
        HANDLE hw = OpenProcess(PROCESS_TERMINATE, FALSE, wpid);
        CHECK(hw != nullptr, "open worker process");
        if (hw != nullptr) {
            (void)TerminateProcess(hw, 1u);
            CloseHandle(hw);
        }
    }
    CHECK(wait_until(p, 4000u, [&] {
              return p.counters().active >= 4u && p.state() == ProducerSup::kActive &&
                     p.sid() == sid3;
          }), "worker crash -> same sid respawn -> Active again");
    CHECK(p.sid() == sid3, "respawn keeps the same sid");
    CHECK(p.counters().active == 4u, "active count == 4 after respawn");

    // 清理：EvBye → S 退出（内部会停 worker）
    EvBye by{}; by.reason = kRsnSupExit;
    (void)p.peer().send_auto(kEvBye, &by, sizeof(by), 0u);
    for (int i = 0; i < 10; ++i) { p.pump(5u); }
    if (ok != 0) {
        (void)WaitForSingleObject(pi.hProcess, 1500u);
        if (WaitForSingleObject(pi.hProcess, 0) == WAIT_TIMEOUT) {
            (void)TerminateProcess(pi.hProcess, 0u);
        }
        CloseHandle(pi.hThread);
        CloseHandle(pi.hProcess);
    }
    p.close();
    std::printf("\n=== RESULT: %s (%d failures) ===\n", g_fail == 0 ? "PASS" : "FAIL", g_fail);
    std::fflush(stdout);
    return g_fail == 0 ? 0 : 1;
}



