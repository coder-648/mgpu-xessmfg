// ============================================================================
//  mgpu_xessmfg / src / runtime / fg_governor_win.cpp
//  ★ 2026-12-23（76）：FgGovernor（fakerFG 内）实现。
// ============================================================================
#ifdef _WIN32
#ifndef NOMINMAX
#define NOMINMAX
#endif
#include <windows.h>
#include <cstdio>
#include <cstdlib>
#include <string>
#include <mutex>
#include "mgpu/transport/fg_link.h"
#include "mgpu/runtime/fg_governor.h"
#include "mgpu/runtime/fg_api.h"
#include "mgpu/shim/shim_ini_win.h"
#include "mgpu/runtime/fg_producer_sup.h"   // ★ 2026-12-25（84 §16）：事件总线 P 端点

namespace mgpu::fg {

namespace {
std::mutex g_mu;
FgLink*  L = nullptr;
bool     g_inited = false;
int      g_want_fg = 0;               // 游戏侧想要 FG（只由 SetOptions(eOn/eOff) 真正切换；初始按 0=未知/关，
                                      //   避免首个 SetOptions(eOn) 因 want==g_want_fg 被跳过 quiet 武装，
                                      //   也避免未调用 SetOptions 的游戏仅凭 tag 证据误开 FG）
uint64_t g_quiet_until_ms = 0;        // 切换后的稳定窗（同原 producer quiet）
uint64_t g_last_evidence_ms = 0;      // 最近一次真实 FG 数据/帧
bool     g_have_evidence = false;
uint64_t g_last_hb_ms = 0;

// ★ 2026-12-25（docs/rewrite/84 §16.4 切片 3）：事件总线（FG Event Bus v2）P 端点。
//   `MGPU_FG_BUS=1` 时启用：FgGovernor 额外驱动一个 ProducerSup（P 状态机）。
//   默认 0 → 旧 FgLink 路径完全不变（迁移期双写，bus 是新增权威）。
ProducerSup g_psup;
bool        g_bus_on = false;
bool        g_bus_inited = false;

// ★ 2026-12-26（85 §18）：P 端点事件泵线程 —— 原来只在游戏 present 的 fg_governor_tick（~30fps）里
//   pump/advance ⇒ PlanUpdate→PlanApplied、ACTIVE 等反应被拉到 16–33ms；独立线程 1ms 粒度 pump +
//   snapshot，P 的 plan/active/ready 响应降到 ~1–2ms（peer.pump(0) 本身已含 advance）。
HANDLE      g_bus_thr = nullptr;
volatile LONG g_bus_thr_stop = 0;
DWORD WINAPI bus_thread_proc(LPVOID);
void bus_thread_ensure_locked();
void bus_snapshot_locked();

uint32_t bus_env_ms(const char* name, uint32_t dflt) {
    // ★ 2026-12-27：Steam 启动的游戏拿不到 launcher env → 用 shimini::cfg_int 读 mgpu_shim.ini
    //   （env > ini > default；bus_ensure_locked 可能在 producer 的 buffer() 之前调用）。
    const int v = mgpu::shimini::cfg_int(name, static_cast<int>(dflt));
    return (v < 0) ? 0u : static_cast<uint32_t>(v);
}

uint64_t g_bus_next_try_ms = 0ull;
uint64_t g_bus_last_log_ms = 0ull;
bool     g_bus_wanted = false;

void bus_ensure_locked() {
    if (g_bus_on) { return; }
    if (!g_bus_inited) {
        g_bus_inited = true;
        g_bus_wanted = (mgpu::shimini::cfg_flag("MGPU_FG_BUS", 0) != 0);
    }
    if (!g_bus_wanted) { return; }
    const uint64_t nowms = static_cast<uint64_t>(GetTickCount64());
    if (g_bus_next_try_ms != 0ull && nowms < g_bus_next_try_ms) { return; }
    ProducerSup::Config c;
    c.instance = static_cast<uint32_t>(GetCurrentProcessId()) & 0xFFFu;
    c.on_quiet_ms = bus_env_ms("MGPU_FG_ON_QUIET_MS", 600u);
    c.evidence_timeout_ms = bus_env_ms("MGPU_FG_EVIDENCE_TIMEOUT_MS", 450u);
    c.off_grace_ms = bus_env_ms("MGPU_FG_OFF_GRACE_MS", 1500u);
    c.standby_teardown_ms = bus_env_ms("MGPU_FG_STANDBY_TEARDOWN_MS", 10000u);
    c.accept_timeout_ms = bus_env_ms("MGPU_FG_ACCEPT_TIMEOUT_MS", 1500u);
    c.layout_settle_ms = bus_env_ms("MGPU_FG_LAYOUT_SETTLE_MS", 2000u);
    c.gpu_quiet_ms = bus_env_ms("MGPU_FG_GPU_QUIET_MS", 2000u);
    c.ping_ms = 250u;
    const char* lk = std::getenv("MGPU_FG_BUS_LINK");
    std::wstring link;
    if (lk != nullptr && lk[0] != '\0') {
        wchar_t wb[256]{};
        MultiByteToWideChar(CP_UTF8, 0, lk, -1, wb, 256);
        link = wb;
    } else {
        // ★ 2026-12-25（84 §20）：单实例默认链路名（与 ConsumerSupervisor 对齐；多实例 discovery 以后加）
        link = L"Local\\mgpu_fg_ring_v2_default_ps";
    }
    g_bus_on = g_psup.start(link.c_str(), c);
    if (g_bus_on) { bus_thread_ensure_locked(); g_bus_next_try_ms = 0ull; }
    else { g_bus_next_try_ms = nowms + 400ull; }
    // ★ 2026-12-27（快速重启根因）：上一会话的 supervisor/worker 尚未退出时，bus ring 的命名共享内存
    //   仍在（Ring::create 返回 ERROR_ALREADY_EXISTS）→ start 失败。原来只试一次 ⇒ g_bus_on 永久 0
    //   ⇒ autolaunch 永不执行（"第二次启动 consumer 未启动"）。现在失败后每 400ms 重试（见
    //   fg_governor_tick），成功再补一次 autolaunch。日志限流，避免刷屏。
    if (g_bus_on || g_bus_last_log_ms == 0ull || (nowms - g_bus_last_log_ms) >= 2000ull) {
        g_bus_last_log_ms = nowms;
        char b[200];
        std::snprintf(b, sizeof(b), "fg_governor: bus %s (MGPU_FG_BUS=1, link=%ls, grace=%ums standby=%ums)",
                      g_bus_on ? "ON" : "start-failed", link.c_str(),
                      c.off_grace_ms, c.standby_teardown_ms);
        fg_log(b);
    }
}

DWORD WINAPI bus_thread_proc(LPVOID) {
    for (;;) {
        if (InterlockedCompareExchange(&g_bus_thr_stop, 0, 0) != 0) { break; }
        {
            std::lock_guard<std::mutex> lk(g_mu);
            if (g_bus_on) {
                g_psup.pump(0u);
                bus_snapshot_locked();
            }
        }
        Sleep(1);
    }
    return 0u;
}

// 把 P 状态机的派生量写进 FgLink（producer/诊断读；bus 关时清 0）
void bus_snapshot_locked() {
    if (L == nullptr) { return; }
    if (!g_bus_on) {
        L->bus_on = 0u; L->bus_pub_mode = 0u; L->bus_sid = 0u; L->bus_state = 0u;
        MemoryBarrier();
        return;
    }
    L->bus_on = 1u;
    L->bus_pub_mode = static_cast<uint32_t>(g_psup.publish_mode());
    L->bus_sid = g_psup.sid();
    L->bus_state = static_cast<uint32_t>(g_psup.state());
    MemoryBarrier();
}

void bus_thread_ensure_locked() {
    if (g_bus_thr != nullptr) { return; }
    InterlockedExchange(&g_bus_thr_stop, 0);
    g_bus_thr = CreateThread(nullptr, 0, bus_thread_proc, nullptr, 0, nullptr);
}

void write_common() {
    if (L == nullptr) { return; }
    L->game_pid = static_cast<uint32_t>(GetCurrentProcessId());
    L->game_hb_ms = fg_link_tick_ms();
    MemoryBarrier();
}

void log_line(const char* s) { fg_log(s); }

// ★ 2026-12-27（producer-side autolaunch + process binding）：
//   游戏内 fakerFG/FgGovernor 初始化好 FgLink/ProducerSup 后，拉起 consumer supervisor
//   并把它放进本进程持有一个 Job Object（KILL_ON_JOB_CLOSE）：游戏正常退出/崩溃/被强杀时
//   Job 句柄关闭 → supervisor 及其 worker 由内核自动回收，绝不残留。另把 game_pid 传给
//   launcher（S 以 MGPU_FG_GAME_PID + MGPU_FG_SUP_BOUND=1 监视游戏进程并自动退出）。
//   触发条件：mgpu_shim.ini / env 的 MGPU_FG_SUP_AUTOLAUNCH=1 + MGPU_FG_SUP_LAUNCHER=<bat 路径>。
//   同一游戏进程多别名（dxgi.dll/fakerFG.dll）通过命名事件去重；已有外部 supervisor 时跳过。
HANDLE g_sup_launch_ev = nullptr;
HANDLE g_sup_job = nullptr;
void autolaunch_consumer_locked() {
    if (!g_bus_on) { return; }   // 事件总线未开（P 端点没建链）→ 不拉起 bus S
    if (mgpu::shimini::cfg_flag("MGPU_FG_SUP_AUTOLAUNCH", 0) == 0) { return; }
    const DWORD pid = GetCurrentProcessId();
    if (g_sup_launch_ev == nullptr) {
        wchar_t evn[128]{};
        _snwprintf_s(evn, 128, _TRUNCATE, L"Local\\mgpu_fg_sup_autolaunch_%lu",
                     static_cast<unsigned long>(pid));
        HANDLE ev = CreateEventW(nullptr, TRUE, FALSE, evn);
        if (ev != nullptr && GetLastError() == ERROR_ALREADY_EXISTS) {
            CloseHandle(ev);
            return;
        }
        g_sup_launch_ev = ev;
        if (ev != nullptr) { SetEvent(ev); }
    }
    // 已有外部 supervisor（early/live/回归脚本）在跑 → 不重复拉起
    HANDLE smu = OpenMutexW(SYNCHRONIZE, FALSE, L"Local\\mgpu_consumer_supervisor_v1");
    if (smu != nullptr) {
        CloseHandle(smu);
        log_line("fg_governor: autolaunch skipped (consumer supervisor already running)");
        return;
    }
    std::string lp;
    if (const char* e = std::getenv("MGPU_FG_SUP_LAUNCHER"); e != nullptr && e[0] != '\0') {
        lp = e;
    } else if (const char* v = mgpu::shimini::find_value("MGPU_FG_SUP_LAUNCHER"); v != nullptr) {
        for (const char* q = v; *q != '\0' && *q != '\r' && *q != '\n'; ++q) { lp.push_back(*q); }
        while (!lp.empty() && (lp.back() == ' ' || lp.back() == '\t')) { lp.pop_back(); }
    }
    if (lp.empty()) {
        log_line("fg_governor: autolaunch skipped (MGPU_FG_SUP_LAUNCHER missing)");
        return;
    }
    wchar_t lw[MAX_PATH * 2]{};
    if (MultiByteToWideChar(CP_UTF8, 0, lp.c_str(), -1, lw,
                            static_cast<int>(sizeof(lw) / sizeof(lw[0]))) <= 0) {
        log_line("fg_governor: autolaunch skipped (launcher path invalid)");
        return;
    }
    // ★ 2026-12-28（正式版通用部署）：mgpu_shim.ini 里可以写相对文件名（如 `mgpu_launch.bat`），
    //   与游戏 exe / mgpu_shim.ini 同目录。游戏进程 cwd 不一定是 exe 目录，这里按
    //   "当前模块（游戏 exe）所在目录" 解析成绝对路径，保证复制全部文件到游戏根目录即可用。
    if (wcschr(lw, L'\\') == nullptr && wcschr(lw, L'/') == nullptr && wcschr(lw, L':') == nullptr) {
        wchar_t exe_w[MAX_PATH * 2]{};
        const DWORD el = GetModuleFileNameW(nullptr, exe_w, static_cast<DWORD>(sizeof(exe_w) / sizeof(exe_w[0])));
        if (el > 0u && el < static_cast<DWORD>(sizeof(exe_w) / sizeof(exe_w[0]))) {
            wchar_t* slash = wcsrchr(exe_w, L'\\');
            if (slash != nullptr) {
                slash[1] = L'\0';
                std::wstring joined(exe_w);
                joined += lw;
                wcsncpy_s(lw, sizeof(lw) / sizeof(lw[0]), joined.c_str(), _TRUNCATE);
            }
        }
    }
    if (GetFileAttributesW(lw) == INVALID_FILE_ATTRIBUTES) {
        char eb[384];
        std::snprintf(eb, sizeof(eb), "fg_governor: autolaunch skipped (launcher not found: %s)", lp.c_str());
        log_line(eb);
        return;
    }
    if (g_sup_job == nullptr) {
        g_sup_job = CreateJobObjectW(nullptr, nullptr);
        if (g_sup_job != nullptr) {
            JOBOBJECT_EXTENDED_LIMIT_INFORMATION li{};
            li.BasicLimitInformation.LimitFlags = JOB_OBJECT_LIMIT_KILL_ON_JOB_CLOSE;
            if (SetInformationJobObject(g_sup_job, JobObjectExtendedLimitInformation,
                                        &li, sizeof(li)) == 0) {
                log_line("fg_governor: autolaunch WARN SetInformationJobObject failed");
            }
        }
    }
    wchar_t comspec[MAX_PATH]{};
    const DWORD csl = GetEnvironmentVariableW(L"ComSpec", comspec, MAX_PATH);
    const std::wstring com = (csl != 0u && csl < MAX_PATH)
                                 ? std::wstring(comspec) : std::wstring(L"cmd.exe");
    // ★ 2026-12-27 调试：`cmd /c ""path" pid"` 在 CreateProcess 组合下偶发解析失败；
    //   用 `cmd /d /c call "path" pid` 的单层引号形式（launcher bat 在根目录无空格）。
    std::wstring cmd = com + L" /d /c call \"" + std::wstring(lw) + L"\" " +
                       std::to_wstring(pid);
    STARTUPINFOW si{};
    si.cb = sizeof(si);
    si.dwFlags = STARTF_USESHOWWINDOW;
    si.wShowWindow = SW_HIDE;
    PROCESS_INFORMATION pi{};
    const BOOL ok = CreateProcessW(nullptr, &cmd[0], nullptr, nullptr, FALSE,
                                   CREATE_NO_WINDOW | CREATE_SUSPENDED,
                                   nullptr, nullptr, &si, &pi);
    if (!ok) {
        char eb[160];
        std::snprintf(eb, sizeof(eb), "fg_governor: autolaunch CreateProcess failed err=%lu",
                      static_cast<unsigned long>(GetLastError()));
        log_line(eb);
        return;
    }
    bool assigned = false;
    if (g_sup_job != nullptr) {
        assigned = (AssignProcessToJobObject(g_sup_job, pi.hProcess) != 0);
    }
    const DWORD rres = ResumeThread(pi.hThread);
    CloseHandle(pi.hThread);
    CloseHandle(pi.hProcess);
    char b[420];
    std::snprintf(b, sizeof(b),
                  "fg_governor: autolaunch consumer supervisor game_pid=%lu launcher=%s job=%d"
                  " child_pid=%lu resume=%ld",
                  static_cast<unsigned long>(pid), lp.c_str(), assigned ? 1 : 0,
                  static_cast<unsigned long>(pi.dwProcessId),
                  static_cast<long>(rres));
    log_line(b);
}

// 2026-12-25 (soft restart): engine FG toggles (eOff/eOn within a few hundred ms, e.g. Wuchang
//   focus/settings) must NOT tear the worker down. Keep game_fg/epoch unchanged for a grace
//   window; only a sustained off transitions to 1X (and invalidates the worker).
static uint64_t g_off_since_ms = 0ull;
static uint64_t off_grace_ms() {
    static int v = -1;
    if (v < 0) {
        const char* e = std::getenv("MGPU_FG_OFF_GRACE_MS");
        v = (e != nullptr && e[0] != '\0') ? std::atoi(e) : 1500;
        if (v < 0) { v = 0; }
    }
    return static_cast<uint64_t>(v);
}

void go_on_locked(uint64_t now) {
    if (L == nullptr || L->game_fg != 0u) { return; }
    g_off_since_ms = 0ull;
    ++L->game_epoch;
    if (L->game_epoch == 0u) { L->game_epoch = 1u; }
    L->req_epoch = L->game_epoch;
    L->game_fg = 1u;
    L->game_state = kGamePrepare;
    L->producer_ready_epoch = 0u;
    write_common();
    char b[160];
    std::snprintf(b, sizeof(b), "fg_governor: FG on (epoch=%u req=%u, quiet=%llums)",
                  L->game_epoch, L->req_epoch,
                  static_cast<unsigned long long>(now >= g_quiet_until_ms ? 0 : (g_quiet_until_ms - now)));
    log_line(b);
}

void go_off_locked(const char* why) {
    if (L == nullptr || L->game_fg == 0u) { return; }
    ++L->game_epoch;
    if (L->game_epoch == 0u) { L->game_epoch = 1u; }
    L->req_epoch = 0u;
    L->game_fg = 0u;
    L->game_state = kGameQuiesce;
    L->producer_ready_epoch = 0u;
    write_common();
    char b[160];
    std::snprintf(b, sizeof(b), "fg_governor: FG off (%s) -> 1X (epoch=%u)",
                  (why != nullptr) ? why : "?", L->game_epoch);
    log_line(b);
}

void ensure_init_locked() {
    if (g_inited) { return; }
    bus_ensure_locked();          // 事件总线 P 端点（MGPU_FG_BUS=1；默认关）
    L = fg_link_open();
    if (!fg_link_valid(L)) { return; }
    g_inited = true;
    // ★ 2026-12-24（P1-9 多别名 fakerFG）：同一游戏进程内第二份 fakerFG（dxgi.dll / nvngx_dlssg.dll
    //   / fakerFG.dll 各自静态状态）也会调用 init；若 L->game_pid 已是本进程，**不能**再当新会话
    //   递增 game_epoch / 清握手（否则会把第一个别名正在用的 epoch 打掉 → 重复 relayout/重拉 worker）。
    if (L->game_pid == static_cast<uint32_t>(GetCurrentProcessId()) && L->game_epoch != 0u) {
        write_common();
        char b[128];
        std::snprintf(b, sizeof(b), "fg_governor: init (pid=%lu epoch=%u) already owned by this process -> attach",
                      static_cast<unsigned long>(GetCurrentProcessId()), L->game_epoch);
        log_line(b);
        autolaunch_consumer_locked();
        return;
    }
    // 新游戏进程会话：game_epoch 递增（让旧 worker/旧 producer epoch 失效），从 1X 开始等证据。
    // ★ 2026-12-24（P2 崩溃残留）：旧游戏进程崩溃/被强杀时 worker_epoch/active_epoch/sup_state 会留在
    //   常驻 FgLink 里；新游戏会话初始化时一并清掉（user_enabled 保留 supervisor 设置）。
    uint32_t ep = L->game_epoch + 1u;
    if (ep == 0u) { ep = 1u; }
    L->game_epoch = ep;
    L->game_fg = 0u;
    L->req_epoch = 0u;
    L->game_state = kGameIdle;
    L->game_ack_epoch = 0u;
    L->producer_ready_epoch = 0u;
    L->active_epoch = 0u;
    L->worker_epoch = 0u;
    L->worker_ready_epoch = 0u;
    L->worker_state = kWorkerInit;
    L->worker_hb_ms = 0u;
    L->worker_pid = 0u;
    L->sup_state = kSupIdle;
    write_common();
    // 默认 user_enabled 保持 FgLink 里的值（supervisor 可能先启动）；若为 0 由 supervisor 决定。
    char b[128];
    std::snprintf(b, sizeof(b), "fg_governor: init (pid=%lu epoch=%u user_enabled=%u)",
                  static_cast<unsigned long>(GetCurrentProcessId()), L->game_epoch,
                  L->user_enabled);
    log_line(b);
    // ★ 2026-12-27：P 端点/FgLink 就绪 → 拉起 consumer supervisor（Job + game_pid 绑定）
    autolaunch_consumer_locked();
}
}  // namespace

void fg_governor_init() {
    std::lock_guard<std::mutex> lk(g_mu);
    ensure_init_locked();
}

void fg_governor_set_options(int enabled) {
    std::lock_guard<std::mutex> lk(g_mu);
    ensure_init_locked();
    if (!g_inited || L == nullptr) { return; }
    // 2026-12-25 Wuchang: 游戏内 FG 保持关（避免 UE 的 DLSS-G-on 路径在 Win+Tab 时崩），
    //   我们的门控由 MGPU_GAME_FG_IGNORE=1 强制按“游戏想要 FG”处理。
    static const bool ignore_off = (mgpu::shimini::cfg_flag("MGPU_GAME_FG_IGNORE", 0) != 0);
    const int want = (enabled || ignore_off) ? 1 : 0;
    // ★ 2026-12-24（真机 consumer 未启动根因）：CP2077（以及 PBZ/UE5）会**每帧**调用
    //   slDLSSGSetOptions，且大多数调用是同一个值。原实现无条件把 quiet_until 推后 600ms，
    //   导致 quiet 永远不过期 → fg_governor_fg_evidence 里的 go_on_locked 永不触发 →
    //   FgLink.game_fg/req_epoch 恒 0 → consumer supervisor 永远不 spawn worker。
    //   与 producer 的 api_set_game_fg 同样处理：quiet 只在真正的状态切换（transition）时武装。
    if (want == g_want_fg) { return; }
    const uint64_t now = GetTickCount64();
    g_want_fg = want;
    if (g_bus_on) { g_psup.set_game_fg(want != 0); bus_snapshot_locked(); }   // 事件总线：P 状态机（OffGrace/1X 保活在 P 内）
    g_quiet_until_ms = now + (want ? 600ull : 300ull);
    if (!want) {
        // defer: fg_governor_tick() commits the off transition once the grace window expires
        if (g_off_since_ms == 0ull) { g_off_since_ms = now; }
    } else {
        g_off_since_ms = 0ull;
        char b[128];
        std::snprintf(b, sizeof(b), "fg_governor: SetOptions on (quiet=%llums)",
                      static_cast<unsigned long long>(now >= g_quiet_until_ms ? 0 : (g_quiet_until_ms - now)));
        log_line(b);
    }
}

void fg_governor_fg_evidence() {
    std::lock_guard<std::mutex> lk(g_mu);
    ensure_init_locked();
    if (!g_inited || L == nullptr) { return; }
    const uint64_t now = GetTickCount64();
    g_last_evidence_ms = now;
    g_have_evidence = true;
    if (g_bus_on) { g_psup.fg_evidence(); g_psup.advance(now); bus_snapshot_locked(); }
    if (g_want_fg && now >= g_quiet_until_ms && L->game_fg == 0u) {
        go_on_locked(now);
    }
}

void fg_governor_tick() {
    std::lock_guard<std::mutex> lk(g_mu);
    ensure_init_locked();
    if (!g_inited || L == nullptr) { return; }
    const uint64_t now = GetTickCount64();
    if (now - g_last_hb_ms >= 50ull) {
        g_last_hb_ms = now;
        write_common();
    }
    if (L->game_fg != 0u) {
        const bool grace = (g_off_since_ms != 0ull) && (now < g_off_since_ms + off_grace_ms());
        if (!g_want_fg) {
            if (!grace) { g_off_since_ms = 0ull; go_off_locked("SetOptions(eOff) grace expired"); }
        } else if (!grace && g_have_evidence && now > g_last_evidence_ms + 450ull) {
            go_off_locked("no FG evidence");
        }
    } else if (g_want_fg && g_have_evidence && now >= g_quiet_until_ms &&
               now <= g_last_evidence_ms + 450ull) {
        go_on_locked(now);
    }
    // 状态推进：active_epoch 由 supervisor 在 worker+producer 都 ready 后写入
    const uint32_t want_state =
        (L->game_fg == 0u) ? ((now < g_quiet_until_ms) ? kGameQuiesce : kGameIdle)
                           : ((L->active_epoch != 0u && L->active_epoch == L->req_epoch)
                                  ? kGameActive : kGamePrepare);
    if (L->game_state != want_state) {
        L->game_state = want_state;
        MemoryBarrier();
    }
    if (g_bus_on) { g_psup.pump(0u); bus_snapshot_locked(); }   // 非阻塞 drain + 状态机推进（事件唤醒在 S 侧）
    // ★ 2026-12-27（快速重启）：bus 首次 start 失败（旧会话 ring 仍在）→ tick 里重试；
    //   成功后再补一次 autolaunch（首次 init 失败时 autolaunch 被 g_bus_on==false 早退了）。
    if (!g_bus_on && g_bus_inited && g_bus_wanted) {
        bus_ensure_locked();
        if (g_bus_on) {
            autolaunch_consumer_locked();
            bus_snapshot_locked();
        }
    }
}

// ★ 2026-12-25（84 §17.5）：交换链几何变化 → EvGeometry（仅值变化时）
void fg_governor_set_geometry(uint32_t gw, uint32_t gh, uint32_t ow, uint32_t oh,
                              uint32_t fmt, uint32_t cs) {
    std::lock_guard<std::mutex> lk(g_mu);
    ensure_init_locked();
    if (!g_bus_on) { return; }
    static uint32_t s_gw = 0, s_gh = 0, s_ow = 0, s_oh = 0, s_fmt = 0, s_cs = 0;
    static bool s_have = false;
    if (s_have && s_gw == gw && s_gh == gh && s_ow == ow && s_oh == oh &&
        s_fmt == fmt && s_cs == cs) {
        return;
    }
    s_gw = gw; s_gh = gh; s_ow = ow; s_oh = oh; s_fmt = fmt; s_cs = cs; s_have = true;
    g_psup.geometry(gw, gh, ow, oh, fmt, cs);
    bus_snapshot_locked();
}

uint32_t fg_governor_bus_state() {
    std::lock_guard<std::mutex> lk(g_mu);
    return g_bus_on ? static_cast<uint32_t>(g_psup.state()) : 0u;
}
uint32_t fg_governor_pub_mode() {
    std::lock_guard<std::mutex> lk(g_mu);
    return g_bus_on ? static_cast<uint32_t>(g_psup.publish_mode()) : 0u;
}
uint32_t fg_governor_bus_sid() {
    std::lock_guard<std::mutex> lk(g_mu);
    return g_bus_on ? g_psup.sid() : 0u;
}
uint32_t fg_governor_bus_gen() {
    std::lock_guard<std::mutex> lk(g_mu);
    return g_bus_on ? g_psup.layout_gen() : 0u;
}
bool fg_governor_bus_on() {
    std::lock_guard<std::mutex> lk(g_mu);
    return g_bus_on;
}

uint32_t fg_governor_req_epoch() {
    std::lock_guard<std::mutex> lk(g_mu);
    ensure_init_locked();
    return (L != nullptr) ? L->req_epoch : 0u;
}
uint32_t fg_governor_game_epoch() {
    std::lock_guard<std::mutex> lk(g_mu);
    ensure_init_locked();
    return (L != nullptr) ? L->game_epoch : 0u;
}
bool fg_governor_in_fg() {
    std::lock_guard<std::mutex> lk(g_mu);
    ensure_init_locked();
    return (L != nullptr) && L->game_fg != 0u;
}

// ★ 2026-12-24（P2 清理）：游戏正常关闭（NGX Shutdown）时主动退出 FG、清 game_pid，
//   让 supervisor/worker 立刻观察到 governor 消失（不必等进程死亡/心跳超时）。
void fg_governor_shutdown() {
    {
    std::lock_guard<std::mutex> lk(g_mu);
    const bool can = g_inited && L != nullptr &&
                     L->game_pid == static_cast<uint32_t>(GetCurrentProcessId());
    if (can) {
    if (L->game_fg != 0u) {
        ++L->game_epoch;
        if (L->game_epoch == 0u) { L->game_epoch = 1u; }
    }
    L->game_fg = 0u;
    L->req_epoch = 0u;
    L->producer_ready_epoch = 0u;
    L->active_epoch = 0u;
    L->worker_epoch = 0u;
    L->worker_ready_epoch = 0u;
    L->worker_pid = 0u;
    L->worker_state = kWorkerInit;
    L->sup_state = kSupIdle;
    L->game_state = kGameIdle;
    L->game_pid = 0u;
    L->game_hb_ms = 0u;
    MemoryBarrier();
    if (g_bus_on) {
        mgpu::fg::bus::EvBye by{};
        by.reason = mgpu::fg::bus::kRsnGameGone;
        (void)g_psup.peer().send_auto(mgpu::fg::bus::kEvBye, &by, sizeof(by), g_psup.sid());
        (void)g_psup.peer().pump(0u);
        g_psup.close();
        g_bus_on = false;
    }
    log_line("fg_governor: shutdown (game process exiting -> FgLink cleared)");
    }
    }  // release g_mu before joining the bus pump thread
    InterlockedExchange(&g_bus_thr_stop, 1);
    HANDLE th = g_bus_thr;
    if (th != nullptr) {
        (void)WaitForSingleObject(th, 1000u);
        CloseHandle(th);
        g_bus_thr = nullptr;
    }
}

}  // namespace mgpu::fg
#endif  // _WIN32
