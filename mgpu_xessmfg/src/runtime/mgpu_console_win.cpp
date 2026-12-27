// ============================================================================
//  mgpu_xessmfg / src / runtime / mgpu_console_win.cpp
//  ★ 2026-12-23（76 顶层结构）：ConsumerSupervisor —— 独立常驻程序（可带 UI）。
//  职责：
//    · 常驻，与 FgGovernor（fakerFG 内）通过 FgLink 通信；
//    · 用户开关 user_enabled（控制台里按 f 切换；后续可换托盘/窗口 UI）；
//    · 唯一 spawn/kill ConsumerWorker（mgpu_vrr_host.exe / MGPU_WORKER_EXE）；
//    · 维护 FgLink sup_* / worker_pid / active_epoch 字段。
//  用法：mgpu_console.exe [--no-ui]，Ctrl-C / 按 q 退出。
// ============================================================================
#ifdef _WIN32
#ifndef NOMINMAX
#define NOMINMAX
#endif
#include <windows.h>
#include <conio.h>
#include <cstdio>
#include <cstdlib>
#include <string>
#include <vector>
#include "mgpu/transport/fg_link.h"

using mgpu::fg::FgLink;

namespace {

const char* state_name(uint32_t s) {
    switch (s) {
        case mgpu::fg::kSupIdle: return "IDLE";
        case mgpu::fg::kSupWaitFg: return "WAIT_FG";
        case mgpu::fg::kSupSpawning: return "SPAWNING";
        case mgpu::fg::kSupWorkerActive: return "ACTIVE";
        case mgpu::fg::kSupStopping: return "STOPPING";
        default: return "?";
    }
}

bool file_exists(const wchar_t* p) {
    const DWORD a = GetFileAttributesW(p);
    return a != INVALID_FILE_ATTRIBUTES && (a & FILE_ATTRIBUTE_DIRECTORY) == 0;
}

std::wstring default_worker_exe() {
    wchar_t self[MAX_PATH]{};
    (void)GetModuleFileNameW(nullptr, self, MAX_PATH);
    std::wstring dir(self);
    const size_t slash = dir.find_last_of(L"\\/");
    dir = (slash == std::wstring::npos) ? L"." : dir.substr(0, slash);
    const wchar_t* cands[] = { L"\\mgpu_vrr_host.exe", L"\\mgpu_consumer_v4.exe" };
    for (const wchar_t* c : cands) {
        const std::wstring p = dir + c;
        if (file_exists(p.c_str())) { return p; }
    }
    return dir + L"\\mgpu_vrr_host.exe";
}

HANDLE g_child = nullptr;
volatile LONG g_stop = 0;

// ★ 2026-12-24（P1-11）：先置 worker stop event（graceful host_shutdown），超时才 fallback 强杀。
void stop_child_graceful(HANDLE h, DWORD pid, UINT code, DWORD wait_ms = 1000) {
    if (h == nullptr) { return; }
    if (mgpu::fg::fg_worker_stop_signal(static_cast<uint32_t>(pid))) {
        if (WaitForSingleObject(h, wait_ms) == WAIT_OBJECT_0) { return; }
    }
    TerminateProcess(h, code);
    (void)WaitForSingleObject(h, 300);
}

BOOL WINAPI ctrl_handler(DWORD type) {
    if (type == CTRL_C_EVENT || type == CTRL_BREAK_EVENT || type == CTRL_CLOSE_EVENT) {
        InterlockedExchange(&g_stop, 1);
        HANDLE h = g_child;
        if (h != nullptr) {
            (void)mgpu::fg::fg_worker_stop_signal(static_cast<uint32_t>(GetProcessId(h)));
        }
        return TRUE;
    }
    return FALSE;
}

// ★ 2026-12-24（逻辑核对）：producer supervisor（FgGovernor 所在游戏进程）是否存活。
//   与 host_common_win.cpp::host_fg_link_governor_alive 同逻辑（本 exe 只链接 fg_link，不链接 host 库）。
bool governor_alive(const FgLink* L) {
    if (!mgpu::fg::fg_link_valid(L) || L->game_pid == 0u) { return false; }
    HANDLE p = OpenProcess(SYNCHRONIZE, FALSE, static_cast<DWORD>(L->game_pid));
    if (p != nullptr) {
        const DWORD w = WaitForSingleObject(p, 0);
        CloseHandle(p);
        return w == WAIT_TIMEOUT;   // 进程仍存活
    }
    const uint32_t now = mgpu::fg::fg_link_tick_ms();
    const uint32_t d = now - L->game_hb_ms;
    return (d < 5000u) || (L->game_hb_ms == 0u && d < 5000u);
}

void console_tick(FgLink* L, const std::wstring& worker, bool fg_on, uint32_t req,
                  uint32_t game_ep, uint32_t& served, bool& respawn) {
    static int s_crash = 0;               // ★ 2026-12-24（P0-5）：异常退出有界重试
    static uint64_t s_child_start = 0ull;
    if (g_child != nullptr) {
        if (WaitForSingleObject(g_child, 0) == WAIT_OBJECT_0) {
            DWORD code = 0;
            (void)GetExitCodeProcess(g_child, &code);
            CloseHandle(g_child);
            g_child = nullptr;
            L->worker_pid = 0u;
            L->active_epoch = 0u;
            L->worker_epoch = 0u;
            L->worker_ready_epoch = 0u;
            L->worker_state = mgpu::fg::kWorkerInit;
            L->sup_state = fg_on ? mgpu::fg::kSupWaitFg : mgpu::fg::kSupIdle;
            L->sup_hb_ms = mgpu::fg::fg_link_tick_ms();
            MemoryBarrier();
            std::printf("[console] worker epoch=%u exit rc=%lu\n", served,
                        static_cast<unsigned long>(code));
            std::fflush(stdout);
            if (code == 42u) { respawn = true; s_crash = 0; }
            else if (code == 43u) {
                // ★ 2026-12-24（逻辑核对 P0）：43 可能是 user_enabled=0 暂停/epoch 变化；
                //   清 served 让用户重新开启或同 epoch 恢复时能重新 spawn（否则 req==served 永不重拉）。
                served = 0u;
                s_crash = 0;
            }
            else if (code != 0u) {
                // ★ 2026-12-24（P0-5）：worker 异常退出（崩溃/启动失败）有界重试（与 vrr_host 统一策略）
                const uint64_t ran = static_cast<uint64_t>(GetTickCount64()) - s_child_start;
                if (ran > 10000ull) { s_crash = 0; }
                if (fg_on && s_crash < 5) {
                    ++s_crash;
                    const DWORD backoff = static_cast<DWORD>(150 * s_crash);
                    std::printf("[console] worker crashed rc=%lu -> retry %d/5 after %lums\n",
                                static_cast<unsigned long>(code), s_crash,
                                static_cast<unsigned long>(backoff));
                    std::fflush(stdout);
                    Sleep(backoff);
                    served = 0u;
                    respawn = true;
                } else {
                    std::printf("[console] worker rc=%lu retry limit reached\n",
                                static_cast<unsigned long>(code));
                    std::fflush(stdout);
                    Sleep(300);
                    served = 0u;
                }
            }
        } else {
            const bool still = fg_on && game_ep == served && req == served;
            if (!still) {
                // ★ 2026-12-24（P1-11）：graceful stop（worker 退出 43），超时才强杀
                stop_child_graceful(g_child, static_cast<DWORD>(L->worker_pid), 43, 600);
            } else if (L->active_epoch != served && L->worker_ready_epoch == served &&
                       L->producer_ready_epoch == served &&
                       fg_on && game_ep == served && req == served) {
                L->active_epoch = served;
                L->sup_state = mgpu::fg::kSupWorkerActive;
                L->sup_hb_ms = mgpu::fg::fg_link_tick_ms();
                MemoryBarrier();
                std::printf("[console] epoch=%u ACTIVE\n", served);
                std::fflush(stdout);
                s_crash = 0;
            }
            L->sup_hb_ms = mgpu::fg::fg_link_tick_ms();
        }
        return;
    }
    const bool want = fg_on && req != 0u && req == game_ep && (req != served || respawn);
    if (want) {
        respawn = false;
        served = req;
        L->active_epoch = 0u;
        L->sup_state = mgpu::fg::kSupSpawning;
        L->sup_hb_ms = mgpu::fg::fg_link_tick_ms();
        MemoryBarrier();
        (void)_putenv_s("MGPU_FG_WORKER", "1");
        (void)_putenv_s("MGPU_FG_WORKER_EPOCH", std::to_string(served).c_str());
        std::wstring cmd = L"\"" + worker + L"\"";
        std::vector<wchar_t> cmdbuf(cmd.begin(), cmd.end());
        cmdbuf.push_back(L'\0');
        STARTUPINFOW si{}; si.cb = sizeof(si);
        PROCESS_INFORMATION pi{};
        if (!CreateProcessW(worker.c_str(), cmdbuf.data(), nullptr, nullptr, TRUE, 0,
                            nullptr, nullptr, &si, &pi)) {
            std::printf("[console] CreateProcess failed err=%lu\n", GetLastError());
            std::fflush(stdout);
            Sleep(500);
        } else {
            CloseHandle(pi.hThread);
            g_child = pi.hProcess;
            s_child_start = static_cast<uint64_t>(GetTickCount64());
            s_crash = 0;
            L->worker_pid = static_cast<uint32_t>(pi.dwProcessId);
            L->sup_hb_ms = mgpu::fg::fg_link_tick_ms();
            MemoryBarrier();
            std::printf("[console] spawn worker epoch=%u pid=%u\n", served,
                        static_cast<unsigned long>(pi.dwProcessId));
            std::fflush(stdout);
        }
    } else {
        L->sup_state = fg_on ? mgpu::fg::kSupWaitFg : mgpu::fg::kSupIdle;
        L->sup_hb_ms = mgpu::fg::fg_link_tick_ms();
        if (L->active_epoch != 0u) { L->active_epoch = 0u; }
        MemoryBarrier();
    }
}

}  // namespace

int main(int argc, char** argv) {
    bool ui = true;
    for (int i = 1; i < argc; ++i) {
        if (std::string(argv[i]) == "--no-ui") { ui = false; }
    }
    SetConsoleCtrlHandler(ctrl_handler, TRUE);
    FgLink* L = mgpu::fg::fg_link_open();
    if (!mgpu::fg::fg_link_valid(L)) {
        std::printf("[console] FgLink open failed\n");
        return 1;
    }
    // ★ 2026-12-24（逻辑核对 P0）：FgLink 是常驻共享块，可能留着上次 UI 退出时的 user_enabled=0 /
    //   旧 worker 字段。用户重新启动 ConsumerSupervisor 视为重新启用；清理上次残留的 worker/active。
    L->user_enabled = 1u;
    L->worker_pid = 0u;
    L->active_epoch = 0u;
    L->worker_epoch = 0u;
    L->worker_ready_epoch = 0u;
    L->worker_state = mgpu::fg::kWorkerInit;
    L->sup_state = mgpu::fg::kSupIdle;
    MemoryBarrier();
    // ★ 2026-12-24（P1-7）：ConsumerSupervisor 单实例（与 mgpu_vrr_host supervisor 互斥）
    HANDLE smu = CreateMutexW(nullptr, TRUE, L"Local\\mgpu_consumer_supervisor_v1");
    if (smu != nullptr && GetLastError() == ERROR_ALREADY_EXISTS) {
        std::printf("[console] another ConsumerSupervisor is active -> exit 2\n");
        std::fflush(stdout);
        CloseHandle(smu);
        return 2;
    }
    const wchar_t* env_exe = _wgetenv(L"MGPU_WORKER_EXE");
    const std::wstring worker = (env_exe != nullptr && env_exe[0] != L'\0')
                                    ? std::wstring(env_exe) : default_worker_exe();
    std::printf("[console] ConsumerSupervisor on. worker=%ls\n"
                "[console] keys: f = toggle user_enabled, r = restart worker, q = quit\n",
                worker.c_str());
    std::fflush(stdout);

    uint32_t served = 0u;
    bool respawn = false;
    std::string last_line;
    bool seen_gov = false;
    uint64_t gov_gone_ms = 0ull;
    bool gov_exited = false;

    for (;;) {
        if (InterlockedCompareExchange(&g_stop, 0, 0) != 0) { break; }
        if (ui && _kbhit()) {
            const int c = _getch();
            if (c == 'q' || c == 'Q' || c == 27) { break; }
            if (c == 'f' || c == 'F') {
                L->user_enabled = (L->user_enabled != 0u) ? 0u : 1u;
                MemoryBarrier();
                std::printf("[console] user_enabled=%u\n", L->user_enabled);
                std::fflush(stdout);
            }
            if (c == 'r' || c == 'R') {
                if (g_child != nullptr) {
                    stop_child_graceful(g_child, static_cast<DWORD>(L->worker_pid), 42, 400);
                    respawn = true;
                }
            }
        }
        // ★ 2026-12-24：consumer supervisor 只服务活着的 producer supervisor（FgGovernor）；
        //   它退出（游戏关闭/崩溃）→ 停 worker、清 FgLink、退出（对应用户逻辑“直到 producer
        //   supervisor 退出”）。启动时尚未见到 governor 则继续等（用户可先起 supervisor 再起游戏）。
        const bool gov_alive = governor_alive(L);
        if (!gov_alive && L->game_pid != 0u) {
            // ★ 2026-12-24（P2 崩溃残留）：游戏进程已死/心跳过期 → 清 FgLink 残留（避免新 supervisor 误判 governor 在场）
            const uint32_t nowt = mgpu::fg::fg_link_tick_ms();
            const uint32_t age = nowt - L->game_hb_ms;
            if (L->game_hb_ms == 0u || age > 5000u) {
                L->game_pid = 0u; L->game_fg = 0u; L->req_epoch = 0u;
                L->game_state = mgpu::fg::kGameIdle; L->game_hb_ms = 0u;
                L->producer_ready_epoch = 0u; L->active_epoch = 0u;
                L->worker_epoch = 0u; L->worker_ready_epoch = 0u;
                MemoryBarrier();
                std::printf("[console] reaped dead governor -> FgLink cleared\n");
                std::fflush(stdout);
            }
        }
        if (gov_alive) {
            seen_gov = true;
            gov_gone_ms = 0ull;
        } else if (seen_gov) {
            const uint64_t nowg = static_cast<uint64_t>(GetTickCount64());
            if (gov_gone_ms == 0ull) { gov_gone_ms = nowg; }
            if (nowg - gov_gone_ms >= 500ull) { gov_exited = true; }
        }
        if (gov_exited) {
            std::printf("[console] producer supervisor exited (governor gone) -> quit\n");
            std::fflush(stdout);
            break;
        }
        const bool fg_on = gov_alive && (L->game_fg != 0u) && (L->user_enabled != 0u);
        const uint32_t req = L->req_epoch;
        const uint32_t game_ep = L->game_epoch;
        // main loop body continues in console_tick (above)
        console_tick(L, worker, fg_on, req, game_ep, served, respawn);
        if (ui) {
            char line[256];
            std::snprintf(line, sizeof(line),
                          "[console] user=%u game_fg=%u game_ep=%u req=%u active=%u "
                          "producer_ready=%u worker=%u(%s) worker_pid=%u",
                          L->user_enabled, L->game_fg, L->game_epoch, L->req_epoch,
                          L->active_epoch, L->producer_ready_epoch, L->worker_ready_epoch,
                          state_name(L->sup_state), L->worker_pid);
            if (last_line != line) {
                last_line = line;
                std::printf("%s\n", line);
                std::fflush(stdout);
            }
        }
        Sleep(5);
    }
    if (g_child != nullptr) {
        // ★ 2026-12-24（P1-11）：先 graceful stop，超时才 fallback
        stop_child_graceful(g_child, static_cast<DWORD>(L->worker_pid), 130, 1000);
        CloseHandle(g_child);
        g_child = nullptr;
    }
    L->sup_state = mgpu::fg::kSupIdle;
    L->worker_pid = 0u;
    L->active_epoch = 0u;
    L->worker_epoch = 0u;
    L->worker_ready_epoch = 0u;
    L->worker_state = mgpu::fg::kWorkerInit;
    MemoryBarrier();
    return 0;
}
#endif  // _WIN32
