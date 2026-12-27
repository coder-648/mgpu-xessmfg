// ============================================================================
//  mgpu_xessmfg / tools / perf / win / test_fg_gov_bus.cpp
//  ★ 2026-12-25（docs/rewrite/84 §16.4 切片 3）：真实 FgGovernor + 事件总线（MGPU_FG_BUS=1）冒烟。
//    · P = 本进程：编译真实 src/runtime/fg_governor_win.cpp，设 MGPU_FG_BUS=1 / MGPU_FG_BUS_LINK
//    · S = 子进程 test_fg_session.exe --sup（真实 Supervisor）
//    · W = 子进程 test_fg_session.exe --worker（协议替身）
//  验证 governor 的 set_options/evidence/tick → ProducerSup 映射（bus_state / pub_mode / sid）。
// ============================================================================
#ifndef NOMINMAX
#define NOMINMAX
#endif
#include <windows.h>
#include <cstdio>
#include <cstring>
#include <cstdlib>
#include <string>
#include "mgpu/transport/fg_bus.h"
#include "mgpu/transport/fg_link.h"
#include "mgpu/runtime/fg_producer_sup.h"
#include "mgpu/runtime/fg_governor.h"

// 测试自带 fg_log（替代 fg_api_win.cpp，避免拉入整条生产者链）
namespace mgpu::fg {
void fg_log(const char* line) {
    std::printf("[gov] %s\n", line ? line : "");
    std::fflush(stdout);
}
}  // namespace mgpu::fg

using namespace mgpu::fg;
using namespace mgpu::fg::bus;

static int g_fail = 0;
#define CHECK(c, msg)                                                        \
    do {                                                                     \
        if (!(c)) { std::printf("  [FAIL] %s (line %d)\n", msg, __LINE__); ++g_fail; } \
        else { std::printf("  [ok]   %s\n", msg); }                          \
    } while (0)

static void drive(uint32_t ms, bool evidence) {
    const uint64_t t0 = GetTickCount64();
    while (GetTickCount64() - t0 < ms) {
        if (evidence) { fg_governor_fg_evidence(); }
        fg_governor_tick();
        Sleep(5);
    }
}

template <class F>
static bool drive_until(uint32_t ms, bool evidence, F&& pred) {
    const uint64_t t0 = GetTickCount64();
    while (GetTickCount64() - t0 < ms) {
        if (evidence) { fg_governor_fg_evidence(); }
        fg_governor_tick();
        if (pred()) { return true; }
        Sleep(5);
    }
    return pred();
}

int main() {
    wchar_t exe[MAX_PATH]{};
    GetModuleFileNameW(nullptr, exe, MAX_PATH);
    std::wstring dir(exe);
    const size_t cut = dir.find_last_of(L"\\/");
    if (cut != std::wstring::npos) { dir = dir.substr(0, cut + 1); }
    const std::wstring sess_exe = dir + L"test_fg_session.exe";

    char link[160]{};
    _snprintf_s(link, sizeof(link), _TRUNCATE, "Local\\mgpu_fg_gov_t_%lu_ps",
                static_cast<unsigned long>(GetCurrentProcessId()));
    _putenv_s("MGPU_FG_BUS", "1");
    _putenv_s("MGPU_FG_BUS_LINK", link);
    _putenv_s("MGPU_FG_ON_QUIET_MS", "60");
    _putenv_s("MGPU_FG_EVIDENCE_TIMEOUT_MS", "0");
    _putenv_s("MGPU_FG_OFF_GRACE_MS", "800");
    _putenv_s("MGPU_FG_STANDBY_TEARDOWN_MS", "900");
    _putenv_s("MGPU_FG_LAYOUT_SETTLE_MS", "0");
    _putenv_s("MGPU_FG_GPU_QUIET_MS", "0");

    std::printf("=== fg_governor bus smoke (pid=%lu) ===\n",
                static_cast<unsigned long>(GetCurrentProcessId()));
    fg_governor_init();
    CHECK(fg_governor_bus_on(), "governor bus ON (MGPU_FG_BUS=1)");

    wchar_t wlink[160]{};
    MultiByteToWideChar(CP_UTF8, 0, link, -1, wlink, 160);
    std::wstring cmd = L"\"" + sess_exe + L"\" --sup \"" + wlink + L"\" \"" + sess_exe +
                       L"\" --worker {link} {sid}";
    STARTUPINFOW si{}; si.cb = sizeof(si);
    PROCESS_INFORMATION pi{};
    std::wstring cmdbuf = cmd;
    const BOOL ok = CreateProcessW(sess_exe.c_str(), &cmdbuf[0], nullptr, nullptr, FALSE, 0,
                                   nullptr, nullptr, &si, &pi);
    CHECK(ok != 0, "spawn Supervisor child (test_fg_session --sup)");
    drive(150, false);

    // 1) 开 FG → ACTIVE + Full
    fg_governor_set_options(1);
    CHECK(drive_until(4000, true, [] { return fg_governor_pub_mode() == 2u; }),
          "governor -> publish mode Full (session active)");
    const uint32_t sid1 = fg_governor_bus_sid();
    CHECK(sid1 != 0u, "sid assigned via bus");
    CHECK(fg_governor_bus_state() == ProducerSup::kActive, "bus state == Active");

    // 2) 抖动（60ms off + 20ms on，<grace 800ms）
    for (int i = 0; i < 10; ++i) {
        fg_governor_set_options(0);
        drive(60, true);
        fg_governor_set_options(1);
        drive(20, true);
    }
    CHECK(fg_governor_pub_mode() == 2u, "flap: publish mode stays Full");
    CHECK(fg_governor_bus_sid() == sid1, "flap: sid unchanged");
    CHECK(fg_governor_bus_state() == ProducerSup::kActive, "flap: bus state Active");

    // 3) 真 off → Suspended（ColourOnly，同 sid）
    fg_governor_set_options(0);
    CHECK(drive_until(2500, true, [] { return fg_governor_pub_mode() == 1u; }),
          "real off -> publish mode ColourOnly");
    CHECK(fg_governor_bus_state() == ProducerSup::kSuspended, "bus state == Suspended");
    CHECK(fg_governor_bus_sid() == sid1, "Suspended keeps sid");

    // 4) resume
    fg_governor_set_options(1);
    CHECK(drive_until(2000, true, [] { return fg_governor_pub_mode() == 2u; }),
          "resume -> publish mode Full");
    CHECK(fg_governor_bus_sid() == sid1, "resume keeps sid");

    // 5) 长 off → 回收
    fg_governor_set_options(0);
    CHECK(drive_until(2500, true, [] { return fg_governor_bus_state() == ProducerSup::kSuspended; }),
          "long off -> Suspended");
    CHECK(drive_until(3500, true, [] {
              return fg_governor_bus_state() == ProducerSup::kIdle && fg_governor_bus_sid() == 0u;
          }), "standby teardown -> Idle + sid cleared");

    // 6) 新会话
    fg_governor_set_options(1);
    CHECK(drive_until(4000, true, [] { return fg_governor_pub_mode() == 2u; }), "second session Full");
    const uint32_t sid2 = fg_governor_bus_sid();
    CHECK(sid2 != 0u && sid2 != sid1, "new sid != old sid");

    // 7) 交换链几何变化 → EvGeometry → Relayout（gen+1）→ 回 Full
    CHECK(fg_governor_bus_gen() == 1u, "layout_gen == 1 after first session");
    fg_governor_set_geometry(2560u, 1440u, 3840u, 2160u, 24u, 0u);
    CHECK(drive_until(3000, true, [] {
              return fg_governor_bus_gen() == 2u && fg_governor_pub_mode() == 2u;
          }), "geometry change -> relayout -> Full (layout_gen 2)");
    CHECK(fg_governor_bus_sid() == sid2, "relayout keeps sid");

    // 8) FgLink 派生快照（producer 读）
    {
        mgpu::fg::FgLink* Lf = mgpu::fg::fg_link_open();
        CHECK(mgpu::fg::fg_link_valid(Lf) && Lf->bus_on == 1u, "FgLink.bus_on == 1");
        CHECK(Lf != nullptr && Lf->bus_pub_mode == 2u, "FgLink.bus_pub_mode == 2 (Full)");
        CHECK(Lf != nullptr && Lf->bus_sid == sid2, "FgLink.bus_sid == current sid");
    }

    fg_governor_shutdown();
    drive(100, false);
    if (ok != 0) {
        (void)WaitForSingleObject(pi.hProcess, 1500u);
        if (WaitForSingleObject(pi.hProcess, 0) == WAIT_TIMEOUT) {
            (void)TerminateProcess(pi.hProcess, 0u);
        }
        CloseHandle(pi.hThread);
        CloseHandle(pi.hProcess);
    }
    std::printf("\n=== RESULT: %s (%d failures) ===\n", g_fail == 0 ? "PASS" : "FAIL", g_fail);
    std::fflush(stdout);
    return g_fail == 0 ? 0 : 1;
}

