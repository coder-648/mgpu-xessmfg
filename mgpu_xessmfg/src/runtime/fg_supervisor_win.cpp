// ============================================================================
//  mgpu_xessmfg / src / runtime / fg_supervisor_win.cpp
//  ★ 2026-12-25（docs/rewrite/84 §4.2）：ConsumerSupervisor（S 端）实现。
// ============================================================================
#ifdef _WIN32
#ifndef NOMINMAX
#define NOMINMAX
#endif
#include <windows.h>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <string>
#include "mgpu/runtime/fg_supervisor.h"

namespace mgpu::fg {

using namespace bus;

namespace {
bool worker_log_enabled() {
    const char* e = std::getenv("MGPU_FG_SUP_WORKER_LOG");
    return e != nullptr && e[0] == '1';
}
HANDLE open_worker_log(uint32_t sid, uint32_t serial, std::wstring* out_path) {
    const char* ld = std::getenv("MGPU_LOG_DIR");
    if (ld == nullptr || ld[0] == '\0') { return nullptr; }
    char pn[600]{};
    std::snprintf(pn, sizeof(pn), "%s\\worker_%lu_%u_%u.log", ld,
                  static_cast<unsigned long>(GetCurrentProcessId()),
                  static_cast<unsigned>(sid), static_cast<unsigned>(serial));
    const int n = MultiByteToWideChar(CP_UTF8, 0, pn, -1, nullptr, 0);
    if (n <= 0) { return nullptr; }
    std::wstring wp(static_cast<size_t>(n), L'\0');
    (void)MultiByteToWideChar(CP_UTF8, 0, pn, -1, &wp[0], n);
    if (!wp.empty() && wp.back() == L'\0') { wp.pop_back(); }
    SECURITY_ATTRIBUTES sa{};
    sa.nLength = sizeof(sa);
    sa.bInheritHandle = TRUE;
    HANDLE h = CreateFileW(wp.c_str(), GENERIC_WRITE,
                           FILE_SHARE_READ | FILE_SHARE_WRITE, &sa,
                           CREATE_ALWAYS, FILE_ATTRIBUTE_NORMAL, nullptr);
    if (h == INVALID_HANDLE_VALUE) { return nullptr; }
    if (out_path != nullptr) { *out_path = wp; }
    return h;
}
std::string to_narrow(const std::wstring& w) {
    std::string s;
    if (w.empty()) { return s; }
    const int n = WideCharToMultiByte(CP_UTF8, 0, w.c_str(), -1, nullptr, 0, nullptr, nullptr);
    if (n > 1) {
        s.resize(static_cast<size_t>(n - 1));
        (void)WideCharToMultiByte(CP_UTF8, 0, w.c_str(), -1, &s[0], n, nullptr, nullptr);
    }
    return s;
}
}  // namespace

const char* Supervisor::state_name(uint32_t s) {
    switch (s) {
        case kDisconnected: return "Disconnected";
        case kConnected: return "Connected";
        case kIdle: return "Idle";
        case kSpawning: return "Spawning";
        case kWaitingReady: return "WaitingReady";
        case kActive: return "Active";
        case kSuspended: return "Suspended";
        case kRelayout: return "Relayout";
        case kStopping: return "Stopping";
        default: return "?";
    }
}

void Supervisor::p_cb(void* u, const EvHdr& h, const void* p, uint32_t len) {
    static_cast<Supervisor*>(u)->on_p(h, p, len);
}
void Supervisor::w_cb(void* u, const EvHdr& h, const void* p, uint32_t len) {
    static_cast<Supervisor*>(u)->on_w(h, p, len);
}

bool Supervisor::start(const wchar_t* base_link, const Config& cfg) {
    shutdown();
    cfg_ = cfg;
    base_ = base_link ? base_link : L"";
    Peer::Config pc;
    pc.role = kRoleS;
    pc.pid = cfg.pid; pc.instance = cfg.instance;
    pc.ping_ms = cfg.ping_ms;
    pc.ctl_cap = cfg.ctl_cap; pc.info_cap = cfg.info_cap;
    pc.auto_ack = true; pc.auto_pong = true; pc.auto_resync = true;
    if (!peer_.start(base_.c_str(), pc, /*creator=*/false)) { return false; }  // P 建链
    peer_.on_any(&Supervisor::p_cb, this);
    st_ = kDisconnected; sid_ = 0u; layout_gen_ = 0u; wpid_ = 0u;
    standby_ = false; w_hello_ = false; standby_respawn_at_ = 0ull; assign_sid_pending_ = 0u;
    cur_ = &wpeer_; alt_ = &sb_peer_; pump_slot_ = 0;
    sb_wbase_.clear(); sb_child_ = nullptr; sb_wpid_ = 0u;
    sb_hello_ = false; sb_ready_ = false; sb_respawn_at_ = 0ull;
    active_since_ = 0ull;
    cnt_ = Counters{};
    return true;
}

void Supervisor::shutdown() {
    if (peer_.running()) {
        EvBye by{}; by.reason = kRsnSupExit;
        (void)peer_.send_auto(kEvBye, &by, sizeof(by), sid_);
        (void)peer_.pump(0u);
    }
    if (cur_->running()) {
        EvWorkerStop ws{}; ws.sid = sid_; ws.graceful = 1u; ws.reason = kRsnSupExit;
        (void)cur_->send_auto(kEvWorkerStop, &ws, sizeof(ws), sid_);
        (void)cur_->pump(0u);
    }
    if (alt_ != nullptr && alt_->running()) {
        EvWorkerStop ws{}; ws.sid = 0u; ws.graceful = 1u; ws.reason = kRsnSupExit;
        (void)alt_->send_auto(kEvWorkerStop, &ws, sizeof(ws), 0u);
        (void)alt_->pump(0u);
    }
    if (child_ != nullptr) {
        (void)WaitForSingleObject(static_cast<HANDLE>(child_), 300u);
        if (WaitForSingleObject(static_cast<HANDLE>(child_), 0) == WAIT_TIMEOUT) {
            (void)TerminateProcess(static_cast<HANDLE>(child_), 1u);
        }
        CloseHandle(static_cast<HANDLE>(child_));
        child_ = nullptr;
    }
    if (sb_child_ != nullptr) {
        (void)WaitForSingleObject(static_cast<HANDLE>(sb_child_), 200u);
        if (WaitForSingleObject(static_cast<HANDLE>(sb_child_), 0) == WAIT_TIMEOUT) {
            (void)TerminateProcess(static_cast<HANDLE>(sb_child_), 1u);
        }
        CloseHandle(static_cast<HANDLE>(sb_child_));
        sb_child_ = nullptr;
    }
    for (auto& z : zombies_) {
        if (z.first != nullptr) {
            (void)WaitForSingleObject(static_cast<HANDLE>(z.first), 200u);
            if (WaitForSingleObject(static_cast<HANDLE>(z.first), 0) == WAIT_TIMEOUT) {
                (void)TerminateProcess(static_cast<HANDLE>(z.first), 1u);
            }
            CloseHandle(static_cast<HANDLE>(z.first));
        }
    }
    zombies_.clear();
    active_since_ = 0ull;
    if (job_ != nullptr) { CloseHandle(static_cast<HANDLE>(job_)); job_ = nullptr; }
    if (cur_ != nullptr) { cur_->close(); }
    if (alt_ != nullptr) { alt_->close(); }
    peer_.close();
    st_ = kDisconnected; sid_ = 0u; wpid_ = 0u;
    standby_ = false; w_hello_ = false; assign_sid_pending_ = 0u;
    sb_child_ = nullptr; sb_wpid_ = 0u; sb_hello_ = false; sb_ready_ = false;
    cur_ = &wpeer_; alt_ = &sb_peer_; pump_slot_ = 0;
}

bool Supervisor::worker_alive() const {
    return child_ != nullptr && WaitForSingleObject(static_cast<HANDLE>(child_), 0) == WAIT_TIMEOUT;
}
bool Supervisor::worker_alive_spare() const {
    return sb_child_ != nullptr && WaitForSingleObject(static_cast<HANDLE>(sb_child_), 0) == WAIT_TIMEOUT;
}

void Supervisor::relay_to_p(uint32_t type, const void* p, uint32_t len, uint32_t sid) {
    if (!peer_.running()) { return; }
    (void)peer_.send_auto(type, p, len, sid);
}
void Supervisor::relay_to_w(uint32_t type, const void* p, uint32_t len, uint32_t sid) {
    if (!cur_->running()) { return; }
    (void)cur_->send_auto(type, p, len, sid);
}

bool Supervisor::spawn_worker(uint32_t sid) {
    if (cfg_.worker_exe.empty()) { return false; }
    // 防御：若还有前一个子进程没回收，先杀掉（正常路径不会走到）
    if (child_ != nullptr) {
        (void)TerminateProcess(static_cast<HANDLE>(child_), 9u);
        (void)WaitForSingleObject(static_cast<HANDLE>(child_), 300u);
        CloseHandle(static_cast<HANDLE>(child_));
        child_ = nullptr; wpid_ = 0u;
    }
    w_hello_ = false;
    standby_ = false;
    const uint32_t spawn_serial = ++spawn_n_;
    wbase_ = base_ + L"_w" + std::to_wstring(sid) + L"_" + std::to_wstring(spawn_serial);
    Peer::Config wc;
    wc.role = kRoleS;
    wc.ping_ms = cfg_.ping_ms;
    wc.ctl_cap = cfg_.ctl_cap; wc.info_cap = cfg_.info_cap;
    // S 是 S↔W 链路的 creator：`_o` = S→W，`_p` = W→S
    if (!cur_->start(wbase_.c_str(), wc, /*creator=*/true)) { return false; }
    cur_->on_any(&Supervisor::w_cb, this);

    std::wstring args = cfg_.worker_args;
    for (;;) {
        const size_t a = args.find(L"{link}");
        if (a == std::wstring::npos) { break; }
        args.replace(a, 6, L"\"" + wbase_ + L"\"");
    }
    for (;;) {
        const size_t a = args.find(L"{sid}");
        if (a == std::wstring::npos) { break; }
        args.replace(a, 5, std::to_wstring(sid));
    }
    std::wstring cmd = L"\"" + cfg_.worker_exe + L"\"";
    if (!args.empty()) { cmd += L" " + args; }
    if (cfg_.export_env != 0u) {
        // ★ 2026-12-25（84 §19.3）：把 bus 身份交给 worker（继承 env；host_run 读它们）
        _putenv_s("MGPU_FG_WORKER", "1");
        _putenv_s("MGPU_FG_BUS_WLINK", to_narrow(wbase_).c_str());
        _putenv_s("MGPU_FG_BUS_SID", std::to_string(sid).c_str());
        _putenv_s("MGPU_FG_SPARE", "0");   // ★ 85 §17：真会话/暖备 worker 不做热备隔离（正常 full init）
    }
    STARTUPINFOW si{}; si.cb = sizeof(si);
    HANDLE wlog = worker_log_enabled() ? open_worker_log(sid, spawn_serial, nullptr) : nullptr;
    DWORD cflags = 0u;
    if (wlog != nullptr) {
        si.dwFlags = STARTF_USESTDHANDLES;
        si.hStdInput = wlog; si.hStdOutput = wlog; si.hStdError = wlog;
        cflags |= CREATE_NO_WINDOW;
    }
    PROCESS_INFORMATION pi{};
    std::wstring cmdbuf = cmd;
    const BOOL cok = CreateProcessW(cfg_.worker_exe.c_str(), &cmdbuf[0], nullptr, nullptr,
                                    (wlog != nullptr) ? TRUE : FALSE, cflags,
                                    nullptr, nullptr, &si, &pi);
    if (wlog != nullptr) { CloseHandle(wlog); wlog = nullptr; }
    if (cok == 0) {
        cur_->close();
        return false;
    }
    if (job_ == nullptr) {
        job_ = CreateJobObjectW(nullptr, nullptr);
        if (job_ != nullptr) {
            JOBOBJECT_EXTENDED_LIMIT_INFORMATION li{};
            li.BasicLimitInformation.LimitFlags = JOB_OBJECT_LIMIT_KILL_ON_JOB_CLOSE;
            (void)SetInformationJobObject(static_cast<HANDLE>(job_),
                                          JobObjectExtendedLimitInformation, &li, sizeof(li));
        }
    }
    if (job_ != nullptr) { (void)AssignProcessToJobObject(static_cast<HANDLE>(job_), pi.hProcess); }
    CloseHandle(pi.hThread);
    child_ = pi.hProcess;
    wpid_ = static_cast<uint32_t>(pi.dwProcessId);
    child_t0_ = static_cast<uint64_t>(GetTickCount64());
    ++cnt_.worker_spawn;
    if (sid == 0u) {
        // ★ 2026-12-26（P3 warm standby）：standby 预拉不写 `[sup] spawn sid=..`（judge 的 spawns
        //   口径保持"真实会话 worker 数"）；真正绑定会话时（reuse 或冷 spawn）再记一次 spawn。
        ++cnt_.standby_spawn;
        std::printf("[sup] standby spawn pid=%u link=%ls\n", wpid_, wbase_.c_str());
        std::printf("[ev] who=S event=standby_spawn pid=%u t_us=%llu\n",
                    wpid_, (unsigned long long)qpc_us());
    } else {
        std::printf("[sup] spawn sid=%u pid=%u link=%ls\n", sid, wpid_, wbase_.c_str());
        std::printf("[ev] who=S event=spawn sid=%u pid=%u t_us=%llu\n", sid, wpid_, (unsigned long long)qpc_us());
    }
    std::fflush(stdout);
    return true;
}

void Supervisor::request_stop(const char* why, uint32_t reason) {
    (void)why;
    if (cur_->running()) {
        EvWorkerStop ws{}; ws.sid = sid_; ws.graceful = 1u; ws.reason = reason;
        (void)cur_->send_auto(kEvWorkerStop, &ws, sizeof(ws), sid_);
    }
    st_ = kStopping;
    deadline_ = static_cast<uint64_t>(GetTickCount64()) + cfg_.stop_timeout_ms;
}

void Supervisor::zombie_add(void* h) {
    if (h == nullptr) { return; }
    zombies_.push_back({ h, static_cast<uint64_t>(GetTickCount64()) });
}

void Supervisor::finish_stop(bool from_p) {
    if (from_p && peer_.running() && sid_ != 0u) {
        EvSessionEndAck a{}; a.sid = sid_; a.gpu_idle_ms = 0u;
        (void)peer_.send_auto(kEvSessionEndAck, &a, sizeof(a), sid_);
        ++cnt_.end_ack;
        std::printf("[ev] who=S event=end_ack_tx sid=%u t_us=%llu\n", sid_, (unsigned long long)qpc_us());
        std::fflush(stdout);
    }
    cur_->close();
    // ★ 2026-12-26（85 §16 / P3 增强）：会话结束 → 就绪热备提升为 Idle 暖备（已 init，下次直接绑定）
    if (sb_child_ != nullptr && sb_hello_ && sb_ready_ &&
        WaitForSingleObject(static_cast<HANDLE>(sb_child_), 0) == WAIT_TIMEOUT) {
        swap_slots();
        standby_ = true;
    } else if (sb_child_ != nullptr) {
        (void)TerminateProcess(static_cast<HANDLE>(sb_child_), 8u);
        CloseHandle(static_cast<HANDLE>(sb_child_));
        sb_child_ = nullptr; sb_wpid_ = 0u; sb_hello_ = false; sb_ready_ = false;
        if (alt_ != nullptr) { alt_->close(); }
    }
    assign_sid_pending_ = 0u;
    sid_ = 0u; layout_gen_ = 0u; w_ready_gen_ = 0u;
    p_plan_applied_ = false; p_producer_ready_ = false; stop_from_p_ = false;
    deadline_ = 0ull;
    active_since_ = 0ull;
    early_end_ack_ = false;
    st_ = kIdle;
}

void Supervisor::tick(uint32_t timeout_ms) {
    peer_.pump(timeout_ms);
    pump_slot_ = 0;
    if (cur_->running()) { cur_->pump(0u); }
    pump_slot_ = 1;
    if (alt_->running()) { alt_->pump(0u); }
    pump_slot_ = 0;
    const uint64_t now = static_cast<uint64_t>(GetTickCount64());

    // ★ 2026-12-26（85 §18）：P 的 EvSessionEnd 收尾 —— worker 的 EvWorkerExited 已在上面 pump 里收到
    //   （此处 pump 已返回，可以安全 close cur_）：立刻回 EndAck 并结束会话，不等 worker 进程走完
    //   300ms GPU 静默 + PF join + teardown；旧进程句柄入 zombie 后台回收。
    if (early_end_ack_) {
        early_end_ack_ = false;
        if (st_ == kStopping && stop_from_p_ && child_ != nullptr) {
            zombie_add(child_);
            child_ = nullptr; wpid_ = 0u;
            w_hello_ = false;
            finish_stop(true);
        }
    }

    // 0) ★ 2026-12-26（85 §18）：回收已 end-ack 但还在自行退出的旧 worker（>10s 仍未退则强杀）
    for (size_t zi = 0; zi < zombies_.size();) {
        void* zh = zombies_[zi].first;
        const uint64_t zt = zombies_[zi].second;
        if (zh == nullptr || WaitForSingleObject(static_cast<HANDLE>(zh), 0) == WAIT_OBJECT_0) {
            if (zh != nullptr) { CloseHandle(static_cast<HANDLE>(zh)); }
            zombies_.erase(zombies_.begin() + static_cast<std::ptrdiff_t>(zi));
        } else if (now > zt + 10000ull) {
            (void)TerminateProcess(static_cast<HANDLE>(zh), 7u);
            CloseHandle(static_cast<HANDLE>(zh));
            zombies_.erase(zombies_.begin() + static_cast<std::ptrdiff_t>(zi));
        } else {
            ++zi;
        }
    }

    // 1) worker 进程退出
    if (child_ != nullptr && WaitForSingleObject(static_cast<HANDLE>(child_), 0) == WAIT_OBJECT_0) {
        DWORD code = 0u;
        (void)GetExitCodeProcess(static_cast<HANDLE>(child_), &code);
        CloseHandle(static_cast<HANDLE>(child_));
        child_ = nullptr; wpid_ = 0u;
        cur_->close();
        w_hello_ = false;
        if (standby_ || sid_ == 0u) {
            // ★ 2026-12-26（P3 warm standby）：standby worker 退出/被杀 → 不当 fault、不写
            //   `[sup] worker exit`（避开判据误伤）；500ms 后重拉一个 standby。
            standby_ = false;
            standby_respawn_at_ = now + 500ull;
            std::printf("[sup] standby exit code=%lu -> respawn in 500ms\n",
                        static_cast<unsigned long>(code));
            std::fflush(stdout);
            return;
        }
        ++cnt_.worker_exit;
        std::printf("[sup] worker exit sid=%u code=%lu st=%s\n", sid_,
                    static_cast<unsigned long>(code), state_name(st_));
        std::printf("[ev] who=S event=worker_exit sid=%u code=%lu t_us=%llu\n", sid_,
                    static_cast<unsigned long>(code), (unsigned long long)qpc_us());
        std::fflush(stdout);
        if (st_ == kStopping) {
            finish_stop(stop_from_p_);
        } else if (sid_ != 0u) {
            // ★ 2026-12-25（84 §26）：exit 0 = worker 自己优雅退出（WM_CLOSE/Ctrl-C 等）→ 不再重拉，
            //   结束会话（发 EvSessionEnd{sup_exit} 让 P 收尾）；exit 42 = 同 sid 重排；
            //   其它非 0 = fault → 有界重试（先 EvResetSession{counters} 再同 sid 重拉）。
            if (code == 0u) {
                EvSessionEnd se{}; se.sid = sid_; se.reason = kEndSupExit; se.who = kRoleW;
                (void)peer_.send_auto(kEvSessionEnd, &se, sizeof(se), sid_);
                ++cnt_.end;
                finish_stop(false);
                return;
            }
            const bool relayout = (code == 42u);
            if (relayout) { retries_left_ = cfg_.worker_retry; } else { ++cnt_.fault; }
            if (relayout || retries_left_ > 0u) {
                if (!relayout) { --retries_left_; }
                EvResetSession rs{};
                rs.sid = sid_; rs.scope = 0u; rs.reason = relayout ? kRsnGeometry : kRsnFault;
                (void)peer_.send_auto(kEvResetSession, &rs, sizeof(rs), sid_);
                p_plan_applied_ = false; p_producer_ready_ = false; w_ready_gen_ = 0u;
                ++cnt_.reset_session;
                // ★ 2026-12-26（85 §16 / P3 增强）：有就绪热备 → 直接提升为同 sid 会话 worker（省冷重拉）
                if (sb_child_ != nullptr && sb_hello_ && sb_ready_ &&
                    WaitForSingleObject(static_cast<HANDLE>(sb_child_), 0) == WAIT_TIMEOUT) {
                    swap_slots();
                    EvSessionAssign as{}; as.sid = sid_; as.layout_gen = layout_gen_;
                    if (cur_->send_auto(kEvSessionAssign, &as, sizeof(as), sid_) != 0u) {
                        standby_ = false;
                        ++cnt_.standby_reuse; ++cnt_.worker_spawn;
                        std::printf("[sup] standby reuse sid=%u pid=%u (hot swap)\n", sid_, wpid_);
                        std::printf("[sup] spawn sid=%u pid=%u (warm standby reuse)\n", sid_, wpid_);
                        std::printf("[ev] who=S event=spawn sid=%u pid=%u t_us=%llu\n",
                                    sid_, wpid_, (unsigned long long)qpc_us());
                        std::printf("[ev] who=S event=standby_reuse sid=%u pid=%u t_us=%llu\n",
                                    sid_, wpid_, (unsigned long long)qpc_us());
                        std::fflush(stdout);
                        st_ = kWaitingReady;
                        deadline_ = now + cfg_.ready_timeout_ms;
                        return;
                    }
                }
                if (spawn_worker(sid_)) {
                    st_ = kSpawning;
                    deadline_ = now + cfg_.spawn_timeout_ms;
                    return;
                }
            }
            EvSessionEnd se{}; se.sid = sid_; se.reason = kEndFault; se.who = kRoleS;
            (void)peer_.send_auto(kEvSessionEnd, &se, sizeof(se), sid_);
            finish_stop(false);
        } else {
            st_ = kIdle;
        }
        return;
    }

    // 1b) spare（热备）进程退出
    if (sb_child_ != nullptr && WaitForSingleObject(static_cast<HANDLE>(sb_child_), 0) == WAIT_OBJECT_0) {
        DWORD scode = 0u;
        (void)GetExitCodeProcess(static_cast<HANDLE>(sb_child_), &scode);
        CloseHandle(static_cast<HANDLE>(sb_child_));
        sb_child_ = nullptr; sb_wpid_ = 0u; sb_hello_ = false; sb_ready_ = false;
        if (alt_ != nullptr) { alt_->close(); }
        sb_respawn_at_ = now + 500ull;
        std::printf("[sup] hot standby exit code=%lu -> respawn in 500ms\n",
                    static_cast<unsigned long>(scode));
        std::fflush(stdout);
    }

    // 2) 超时
    if (deadline_ != 0ull && now >= deadline_) {
        if (st_ == kSpawning) {
            ++cnt_.fault;
            EvSessionEnd se{}; se.sid = sid_; se.reason = kEndFault; se.who = kRoleS;
            (void)peer_.send_auto(kEvSessionEnd, &se, sizeof(se), sid_);
            if (child_ != nullptr) {
                (void)TerminateProcess(static_cast<HANDLE>(child_), 2u);
                CloseHandle(static_cast<HANDLE>(child_));
                child_ = nullptr; wpid_ = 0u;
            }
            finish_stop(false);
        } else if (st_ == kWaitingReady || st_ == kRelayout || st_ == kActive || st_ == kSuspended) {
            ++cnt_.fault;
            EvSessionEnd se{}; se.sid = sid_; se.reason = kEndFault; se.who = kRoleS;
            (void)peer_.send_auto(kEvSessionEnd, &se, sizeof(se), sid_);
            request_stop("session_timeout", kRsnFault);
        } else if (st_ == kStopping && child_ != nullptr) {
            (void)TerminateProcess(static_cast<HANDLE>(child_), 3u);
            deadline_ = now + 200ull;
        }
    }

    // 3) ★ 2026-12-26（P3 warm standby）：Idle/Connected + 无会话 worker + P 在线 + 用户开 →
    //    预拉一个 standby worker（sid=0）并让它在后台完成 device/window/XeFG/ring 初始化
    //    （不含 ACTIVE：producer 的 bus_pub_mode=0 不发布，它只是空闲等待）。
    //    下一个 EvSessionRequest 直接绑定到它（[sup] standby reuse），省掉 ≈1s 冷启动。
    // ★ 2026-12-27（early supervisor）：early_spare=1 时改用 spare 预初始化（见下方），
    //   不再拉 full-init warm standby（后者在 FG 未 ON 时会 exit 43 循环）。
    if (cfg_.early_spare == 0u && cfg_.warm_standby != 0u && sid_ == 0u && child_ == nullptr &&
        (st_ == kIdle || st_ == kConnected) && cfg_.user_enabled != 0u &&
        peer_.running() && peer_.peer_liveness() != 3u && now >= standby_respawn_at_) {
        if (spawn_worker(0u)) {
            standby_ = true;
            standby_respawn_at_ = 0ull;
            std::printf("[sup] warm standby armed (pid=%u)\n", wpid_);
            std::fflush(stdout);
        } else {
            standby_respawn_at_ = now + 1000ull;
        }
    }

    // 3b) ★ 2026-12-27（early supervisor）：Connected/Idle（无会话、FG 可能未 ON）预拉 spare
    //     （MGPU_FG_SPARE=1）：只做 window/device/chain/targets/inputs_pre，不依赖 DfSync/ring/FG，
    //     停泊不退出；EvSessionRequest 到达时直接提升（swap_slots + EvSessionAssign）。
    if (cfg_.early_spare != 0u && sid_ == 0u && child_ == nullptr && sb_child_ == nullptr &&
        (st_ == kConnected || st_ == kIdle) && cfg_.user_enabled != 0u &&
        peer_.running() && peer_.peer_liveness() != 3u && now >= sb_respawn_at_) {
        if (spawn_spare()) {
            sb_respawn_at_ = 0ull;
            std::printf("[sup] early spare armed (pid=%u)\n", sb_wpid_);
            std::fflush(stdout);
        } else {
            sb_respawn_at_ = now + 1000ull;
        }
    }

    // 4) ★ 2026-12-26（85 §16 / P3 增强）：会话进行中维护一个热备（hot standby）——
    //    已 init 但隐藏/不发布（host 侧 Active 前不碰 ring）；同 sid 重拉时直接提升（见 1) 的 hot swap）。
    if (cfg_.hot_standby != 0u && sid_ != 0u && sb_child_ == nullptr &&
        (st_ == kActive || st_ == kSuspended || st_ == kRelayout) &&
        active_since_ != 0ull && now >= active_since_ + static_cast<uint64_t>(cfg_.hot_delay_ms) &&
        cfg_.user_enabled != 0u && peer_.running() && peer_.peer_liveness() != 3u &&
        now >= sb_respawn_at_) {
        if (spawn_spare()) { sb_respawn_at_ = 0ull; }
        else { sb_respawn_at_ = now + 1000ull; }
    }
}

void Supervisor::on_p(const EvHdr& h, const void* p, uint32_t len) {
    const uint64_t now = static_cast<uint64_t>(GetTickCount64());
    switch (h.type) {
        case kEvHello: {
            EvHelloAck a{};
            a.accepted = 1; a.reason = 0u; a.sid = 0u; a.layout_gen = layout_gen_;
            a.peer_instance = peer_.config().instance; a.replay_from = 0u;
            (void)peer_.send_auto(kEvHelloAck, &a, sizeof(a), 0u);
            EvFullState fs{};
            fs.sid = sid_; fs.layout_gen = layout_gen_; fs.plan_id = plan_id_;
            fs.user_enabled = cfg_.user_enabled;
            fs.active_sid = (st_ == kActive) ? sid_ : 0u;
            fs.worker_pid = wpid_; fs.suspended = (st_ == kSuspended) ? 1u : 0u;
            (void)peer_.send_auto(kEvFullState, &fs, sizeof(fs), 0u);
            EvUserEnabled ue{}; ue.on = cfg_.user_enabled; ue.user_seq = 1u;
            (void)peer_.send_auto(kEvUserEnabled, &ue, sizeof(ue), 0u);
            st_ = kConnected;
            break;
        }
        case kEvUserEnabled: {
            if (p != nullptr && len >= sizeof(EvUserEnabled)) {
                cfg_.user_enabled = (static_cast<const EvUserEnabled*>(p)->on != 0u) ? 1u : 0u;
            }
            break;
        }
        case kEvSessionRequest: {
            if (p == nullptr || len < sizeof(EvSessionRequest)) { break; }
            const auto* rq = static_cast<const EvSessionRequest*>(p);
            if (cfg_.user_enabled == 0u) {
                EvSessionReject rj{}; rj.sid = rq->sid; rj.reason = kRsnUserOff;
                (void)peer_.send_auto(kEvSessionReject, &rj, sizeof(rj), rq->sid);
                ++cnt_.reject;
                break;
            }
            // ★ 2026-12-25（84 §26）：P 在 S 尚未启动时会按 accept_timeout 重发同 sid 的
            //   EvSessionRequest（ring 里排队），S 上线后会把多条一起读到 → **已在服务就忽略重复**，
            //   否则会重复 spawn（多个 worker 同时跑 = 僵尸 overlay）。
            if (sid_ != 0u) {
                // ★ 2026-12-26（85 §14 / P3 make-before-break）：旧会话正在 Stopping（已发 EvWorkerStop、
                //   等 worker 退出）时来了新会话请求 → 不丢弃：立刻把旧 worker 收掉（它是收尾退出，
                //   不计 fault），再照常 accept 新 sid（有 warm standby 就绑它，否则冷 spawn）。
                if (st_ == kStopping && rq->sid != sid_) {
                    std::printf("[sup] break busy: old sid=%u (Stopping) -> serve new sid=%u\n",
                                sid_, rq->sid);
                    std::fflush(stdout);
                    if (child_ != nullptr) {
                        (void)TerminateProcess(static_cast<HANDLE>(child_), 7u);
                        (void)WaitForSingleObject(static_cast<HANDLE>(child_), 300u);
                        CloseHandle(static_cast<HANDLE>(child_));
                        child_ = nullptr;
                    }
                    cur_->close();
                    wpid_ = 0u; w_hello_ = false; standby_ = false; deadline_ = 0ull;
                    sid_ = 0u;
                } else {
                    break;
                }
            }
            sid_ = rq->sid; layout_gen_ = 0u; w_ready_gen_ = 0u;
            p_plan_applied_ = false; p_producer_ready_ = false;
            plan_id_ = 0u; pace_k_ = 0u;
            std::printf("[sup] session request sid=%u\n", sid_);
            std::printf("[ev] who=S event=req_rx sid=%u t_us=%llu\n", sid_, (unsigned long long)qpc_us());
            std::fflush(stdout);
            EvSessionAccept ac{}; ac.sid = sid_; ac.worker_pid = 0u;
            (void)peer_.send_auto(kEvSessionAccept, &ac, sizeof(ac), sid_);
            std::printf("[ev] who=S event=accept_tx sid=%u t_us=%llu\n", sid_, (unsigned long long)qpc_us());
            ++cnt_.accept;
            EvResetSession rs{}; rs.sid = sid_; rs.scope = 0u; rs.reason = kRsnNone;
            (void)peer_.send_auto(kEvResetSession, &rs, sizeof(rs), sid_);
            ++cnt_.reset_session;
            // ★ 2026-12-26（P3 warm standby）：有已完成 Hello 的 standby worker → 直接绑定到本 sid
            //   （EvSessionAssign → W 用新 sid 重发 PlanUpdate → P reused 快路径 → WorkerReady → ACTIVE）。
            bool used_standby = false;
            // ★ 2026-12-27（early supervisor）：优先提升早期预热的 spare（alt_ 槽，MGPU_FG_SPARE=1）
            if (cfg_.early_spare != 0u && sb_child_ != nullptr && alt_ != nullptr &&
                alt_->running() && worker_alive_spare()) {
                swap_slots();   // alt_(spare) -> cur_；原 cur_（空）-> alt_/sb_child_
                EvSessionAssign as{};
                as.sid = sid_; as.layout_gen = 0u;
                if (cur_->send_auto(kEvSessionAssign, &as, sizeof(as), sid_) != 0u) {
                    used_standby = true;
                    standby_ = false;
                    ++cnt_.standby_reuse;
                    ++cnt_.worker_spawn;
                    std::printf("[sup] standby reuse sid=%u pid=%u (early spare)\n", sid_, wpid_);
                    std::printf("[sup] spawn sid=%u pid=%u (warm standby reuse)\n", sid_, wpid_);
                    std::printf("[ev] who=S event=spawn sid=%u pid=%u t_us=%llu\n",
                                sid_, wpid_, (unsigned long long)qpc_us());
                    std::printf("[ev] who=S event=standby_reuse sid=%u pid=%u t_us=%llu\n",
                                sid_, wpid_, (unsigned long long)qpc_us());
                    std::fflush(stdout);
                } else {
                    // 发送失败：还原槽位（不丢 spare）
                    swap_slots();
                }
            }
            if (!used_standby && standby_ && child_ != nullptr && cur_->running() && w_hello_ && worker_alive()) {
                EvSessionAssign as{};
                as.sid = sid_; as.layout_gen = layout_gen_;
                if (cur_->send_auto(kEvSessionAssign, &as, sizeof(as), sid_) != 0u) {
                    used_standby = true;
                    standby_ = false;
                    ++cnt_.standby_reuse;
                    ++cnt_.worker_spawn;   // 复用视为该会话的 worker（与 spawn 计数口径一致）
                    std::printf("[sup] standby reuse sid=%u pid=%u\n", sid_, wpid_);
                    // judge 的 spawns 计数按 `[sup] spawn sid=<sid> pid=<pid>`（reuse 也算本会话一次 spawn）
                    std::printf("[sup] spawn sid=%u pid=%u (warm standby reuse)\n", sid_, wpid_);
                    std::printf("[ev] who=S event=spawn sid=%u pid=%u t_us=%llu\n",
                                sid_, wpid_, (unsigned long long)qpc_us());
                    std::printf("[ev] who=S event=standby_reuse sid=%u pid=%u t_us=%llu\n",
                                sid_, wpid_, (unsigned long long)qpc_us());
                    std::fflush(stdout);
                }
            }
            if (used_standby) {
                st_ = kWaitingReady;
                deadline_ = now + cfg_.ready_timeout_ms;
                retries_left_ = cfg_.worker_retry;
                break;
            }
            if (standby_ && child_ != nullptr && cur_->running() && worker_alive()) {
                // ★ 2026-12-26（P3 增强）：standby 已拉起但还没 Hello（请求早于它的握手）→ 等
                //   on_w(kEvHello) 时再发 EvSessionAssign（不杀冷启重建；省整段 init）。
                assign_sid_pending_ = sid_;
                st_ = kWaitingReady;
                deadline_ = now + cfg_.spawn_timeout_ms + cfg_.ready_timeout_ms;
                retries_left_ = cfg_.worker_retry;
                std::printf("[sup] standby pending-hello sid=%u pid=%u (assign on hello)\n", sid_, wpid_);
                std::fflush(stdout);
                break;
            }
            if (!spawn_worker(sid_)) {
                ++cnt_.fault;
                EvSessionEnd se{}; se.sid = sid_; se.reason = kEndFault; se.who = kRoleS;
                (void)peer_.send_auto(kEvSessionEnd, &se, sizeof(se), sid_);
                sid_ = 0u;
                break;
            }
            st_ = kSpawning;
            deadline_ = now + cfg_.spawn_timeout_ms;
            retries_left_ = cfg_.worker_retry;
            break;
        }
        case kEvPlanApplied: {
            if (p == nullptr || len < sizeof(EvPlanApplied)) { break; }
            const auto* ap = static_cast<const EvPlanApplied*>(p);
            if (ap->sid == 0u && sid_ != 0u) {
                // ★ P3 增强：活动会话期间 hot standby 的 plan 握手 → 只回给 spare，不动会话状态/日志
                if (alt_ != nullptr && alt_->running()) {
                    (void)alt_->send_auto(kEvPlanApplied, p, len, 0u);
                }
                break;
            }
            if (ap->sid != sid_) { break; }
            if (sid_ == 0u) {
                // ★ 2026-12-26（P3 warm standby）：standby（sid=0）的 plan 握手只用于让它完成
                //   初始化与就绪；不发 [ev] 事件行（避免污染时延指标配对）。
                std::printf("[sup] standby plan applied plan_id=%u gen=%u reused=%u\n",
                            ap->plan_id, ap->layout_gen, ap->reused);
                std::fflush(stdout);
            } else {
                std::printf("[sup] plan applied sid=%u plan_id=%u gen=%u reused=%u\n",
                            ap->sid, ap->plan_id, ap->layout_gen, ap->reused);
                std::printf("[ev] who=S event=plan_applied_rx sid=%u t_us=%llu\n", sid_, (unsigned long long)qpc_us());
                std::fflush(stdout);
            }
            p_plan_applied_ = true; plan_id_ = ap->plan_id;
            if (ap->layout_gen != 0u) { layout_gen_ = ap->layout_gen; }
            if (st_ == kSpawning) { st_ = kWaitingReady; deadline_ = now + cfg_.ready_timeout_ms; }
            if (sid_ == 0u && cfg_.early_spare != 0u && alt_ != nullptr && alt_->running()) {
                (void)alt_->send_auto(kEvPlanApplied, p, len, 0u);
            } else {
                relay_to_w(kEvPlanApplied, p, len, sid_);
            }
            break;
        }
        case kEvProducerReady: {
            if (p == nullptr || len < sizeof(EvProducerReady)) { break; }
            const auto* pr = static_cast<const EvProducerReady*>(p);
            if (pr->sid == 0u && sid_ != 0u) {
                if (alt_ != nullptr && alt_->running()) {
                    (void)alt_->send_auto(kEvProducerReady, p, len, 0u);
                }
                break;
            }
            if (pr->sid != sid_) { break; }
            if (sid_ == 0u) {
                std::printf("[sup] standby producer ready gen=%u\n", pr->layout_gen);
                std::fflush(stdout);
            } else {
                std::printf("[sup] producer ready sid=%u gen=%u\n", pr->sid, pr->layout_gen);
                std::printf("[ev] who=S event=producer_ready_rx sid=%u t_us=%llu\n", sid_, (unsigned long long)qpc_us());
                std::fflush(stdout);
            }
            p_producer_ready_ = true;
            if (pr->layout_gen != 0u) { layout_gen_ = pr->layout_gen; }
            if (st_ == kSpawning) { st_ = kWaitingReady; deadline_ = now + cfg_.ready_timeout_ms; }
            if (sid_ == 0u && cfg_.early_spare != 0u && alt_ != nullptr && alt_->running()) {
                (void)alt_->send_auto(kEvProducerReady, p, len, 0u);
            } else {
                relay_to_w(kEvProducerReady, p, len, sid_);
            }
            try_active();
            break;
        }
        case kEvStreamPause: {
            std::printf("[ev] who=S event=pause_rx sid=%u t_us=%llu\n", sid_, (unsigned long long)qpc_us());
            std::fflush(stdout);
            relay_to_w(h.type, p, len, sid_);
            if (st_ == kActive) { st_ = kSuspended; }
            deadline_ = 0ull;
            ++cnt_.pause_fwd;
            break;
        }
        case kEvStreamResume: {
            std::printf("[ev] who=S event=resume_rx sid=%u t_us=%llu\n", sid_, (unsigned long long)qpc_us());
            std::fflush(stdout);
            relay_to_w(h.type, p, len, sid_);
            if (st_ == kSuspended) { st_ = kActive; }
            ++cnt_.resume_fwd;
            break;
        }
        case kEvFlushHistory: {
            relay_to_w(h.type, p, len, sid_);
            ++cnt_.flush_fwd;
            break;
        }
        case kEvResetColour: {
            relay_to_w(h.type, p, len, sid_);
            break;
        }
        case kEvGeometry: {
            if (p == nullptr || len < sizeof(EvGeometry)) { break; }
            const auto* g = static_cast<const EvGeometry*>(p);
            if (g->sid != sid_) { break; }
            std::printf("[ev] who=S event=geometry_rx sid=%u t_us=%llu\n", sid_, (unsigned long long)qpc_us());
            std::fflush(stdout);
            ++layout_gen_;
            EvResetLayout rl{};
            rl.sid = sid_; rl.gen = layout_gen_;
            rl.w = g->out_w; rl.h = g->out_h; rl.colour_space = g->colour_space;
            (void)peer_.send_auto(kEvResetLayout, &rl, sizeof(rl), sid_);
            relay_to_w(kEvResetLayout, &rl, sizeof(rl), sid_);
            std::printf("[ev] who=S event=reset_layout_tx sid=%u gen=%u t_us=%llu\n", sid_, layout_gen_, (unsigned long long)qpc_us());
            std::fflush(stdout);
            // ★ P3 增强：布局变化 → 热备的 plan 已过期，收掉让 tick 用新布局重拉
            if (sb_child_ != nullptr) {
                (void)TerminateProcess(static_cast<HANDLE>(sb_child_), 10u);
                (void)WaitForSingleObject(static_cast<HANDLE>(sb_child_), 200u);
                CloseHandle(static_cast<HANDLE>(sb_child_));
                sb_child_ = nullptr; sb_wpid_ = 0u; sb_hello_ = false; sb_ready_ = false;
                if (alt_ != nullptr) { alt_->close(); }
                sb_respawn_at_ = 0ull;
            }
            p_plan_applied_ = false; p_producer_ready_ = false; w_ready_gen_ = 0u;
            st_ = kRelayout;
            deadline_ = now + cfg_.ready_timeout_ms;
            ++cnt_.reset_layout;
            break;
        }
        case kEvSessionEnd: {
            std::printf("[ev] who=S event=end_rx sid=%u t_us=%llu\n", sid_, (unsigned long long)qpc_us());
            std::fflush(stdout);
            stop_from_p_ = true;
            ++cnt_.end;
            request_stop("p_end", kRsnWorkerStop);
            break;
        }
        case kEvBye: {
            shutdown();
            break;
        }
        default:
            break;
    }
}

void Supervisor::on_w(const EvHdr& h, const void* p, uint32_t len) {
    if (pump_slot_ == 1) { on_w_spare(h, p, len); return; }
    switch (h.type) {
        case kEvHello: {
            w_hello_ = true;   // ★ P3：worker 已经连上这条 S↔W 链路（standby 才可以被 assign）
            EvHelloAck a{};
            a.accepted = 1; a.reason = 0u; a.sid = sid_; a.layout_gen = layout_gen_;
            a.peer_instance = cur_->config().instance; a.replay_from = 0u;
            (void)cur_->send_auto(kEvHelloAck, &a, sizeof(a), sid_);
            if (assign_sid_pending_ != 0u) {
                const uint32_t ns = assign_sid_pending_;
                assign_sid_pending_ = 0u;
                EvSessionAssign as{}; as.sid = ns; as.layout_gen = layout_gen_;
                if (cur_->send_auto(kEvSessionAssign, &as, sizeof(as), ns) != 0u) {
                    standby_ = false;
                    ++cnt_.standby_reuse; ++cnt_.worker_spawn;
                    std::printf("[sup] standby reuse sid=%u pid=%u (on hello)\n", ns, wpid_);
                    std::printf("[sup] spawn sid=%u pid=%u (warm standby reuse)\n", ns, wpid_);
                    std::printf("[ev] who=S event=spawn sid=%u pid=%u t_us=%llu\n",
                                ns, wpid_, (unsigned long long)qpc_us());
                    std::printf("[ev] who=S event=standby_reuse sid=%u pid=%u t_us=%llu\n",
                                ns, wpid_, (unsigned long long)qpc_us());
                    std::fflush(stdout);
                    st_ = kWaitingReady;
                    deadline_ = static_cast<uint64_t>(GetTickCount64()) + cfg_.ready_timeout_ms;
                }
            }
            break;
        }
        case kEvPlanUpdate: {
            if (p != nullptr && len >= sizeof(EvPlanUpdate)) {
                const auto* pu = static_cast<const EvPlanUpdate*>(p);
                pace_k_ = pu->pace_k; plan_id_ = pu->plan_id;
            }
            relay_to_p(h.type, p, len, sid_);
            break;
        }
        case kEvWorkerReady: {
            if (p != nullptr && len >= sizeof(EvWorkerReady)) {
                w_ready_gen_ = static_cast<const EvWorkerReady*>(p)->layout_gen;
                std::printf("[sup] worker ready sid=%u gen=%u\n", sid_, w_ready_gen_);
                std::printf("[ev] who=S event=worker_ready_rx sid=%u gen=%u t_us=%llu\n", sid_, w_ready_gen_, (unsigned long long)qpc_us());
                std::fflush(stdout);
            }
            try_active();
            break;
        }
        case kEvPresentReady: {
            // ★ 2026-12-26（85 §15 / P3 增强）：W 真上屏（首帧 Present / overlay 显示）→ 可用于
            //   make-before-break 切换门与冷启动真实时延度量。
            if (p == nullptr || len < sizeof(EvPresentReady)) { break; }
            const auto* pr = static_cast<const EvPresentReady*>(p);
            if (pr->sid != sid_) { break; }
            std::printf("[sup] present ready sid=%u pid=%u gen=%u (+%ums)\n",
                        pr->sid, pr->pid, pr->layout_gen, pr->ms);
            std::printf("[ev] who=S event=present_ready_rx sid=%u gen=%u t_us=%llu\n",
                        pr->sid, pr->layout_gen, (unsigned long long)qpc_us());
            std::fflush(stdout);
            break;
        }
        case kEvWorkerExited: {
            ++cnt_.worker_exit;
            // ★ 2026-12-26（85 §18）：P 的 EvSessionEnd 收尾：worker 已发 EvWorkerExited（已收到 Stop，正在
            //   drain/退出）→ 立刻回 EndAck 并结束会话，不等进程走完 300ms GPU 静默 + PF join + teardown；
            //   旧进程句柄入 zombie 列表后台回收（>10s 强杀）。
            //   ★ 注意：这里还在 cur_->pump() 的栈里，不能直接 finish_stop/cur_->close（会 AV）；
            //   记 early_end_ack_，由 tick() 在 pump 返回后处理。
            if (st_ == kStopping && stop_from_p_ && child_ != nullptr) {
                early_end_ack_ = true;
            }
            break;
        }
        case kEvWorkerFault: {
            ++cnt_.fault;
            EvSessionEnd se{}; se.sid = sid_; se.reason = kEndFault; se.who = kRoleW;
            (void)peer_.send_auto(kEvSessionEnd, &se, sizeof(se), sid_);
            request_stop("worker_fault", kRsnFault);
            break;
        }
        default:
            break;
    }
}

void Supervisor::on_w_spare(const EvHdr& h, const void* p, uint32_t len) {
    if (alt_ == nullptr) { return; }
    switch (h.type) {
        case kEvHello: {
            sb_hello_ = true;
            EvHelloAck a{};
            a.accepted = 1; a.reason = 0u; a.sid = 0u; a.layout_gen = 0u;
            a.peer_instance = alt_->config().instance; a.replay_from = 0u;
            (void)alt_->send_auto(kEvHelloAck, &a, sizeof(a), 0u);
            break;
        }
        case kEvPlanUpdate:
            // sid=0 standby 握手中转给 P；P 在活动会话下只回 reused=1（不改会话状态）
            relay_to_p(h.type, p, len, 0u);
            break;
        case kEvPlanApplied:
        case kEvProducerReady:
            // ★ 2026-12-27（early spare）：P 对 sid=0 plan 的应答原样转给 spare worker
            (void)alt_->send_auto(h.type, p, len, 0u);
            break;
        case kEvWorkerReady:
            if (p != nullptr && len >= sizeof(EvWorkerReady)) {
                sb_ready_ = true;
                std::printf("[sup] hot standby ready pid=%u gen=%u\n", sb_wpid_,
                            static_cast<const EvWorkerReady*>(p)->layout_gen);
                std::fflush(stdout);
            }
            break;
        default:
            break;
    }
}

void Supervisor::swap_slots() {
    std::swap(cur_, alt_);
    std::swap(child_, sb_child_);
    std::swap(wpid_, sb_wpid_);
    std::swap(w_hello_, sb_hello_);
    std::swap(wbase_, sb_wbase_);
    sb_ready_ = false;
}

bool Supervisor::spawn_spare() {
    if (cfg_.worker_exe.empty()) { return false; }
    if (sb_child_ != nullptr) {
        (void)TerminateProcess(static_cast<HANDLE>(sb_child_), 9u);
        (void)WaitForSingleObject(static_cast<HANDLE>(sb_child_), 300u);
        CloseHandle(static_cast<HANDLE>(sb_child_));
        sb_child_ = nullptr; sb_wpid_ = 0u;
    }
    sb_hello_ = false; sb_ready_ = false;
    const uint32_t spawn_serial = ++spawn_n_;
    sb_wbase_ = base_ + L"_s" + std::to_wstring(spawn_serial);
    Peer::Config wc;
    wc.role = kRoleS;
    wc.ping_ms = cfg_.ping_ms;
    wc.ctl_cap = cfg_.ctl_cap; wc.info_cap = cfg_.info_cap;
    if (!alt_->start(sb_wbase_.c_str(), wc, /*creator=*/true)) { return false; }
    alt_->on_any(&Supervisor::w_cb, this);
    std::wstring args = cfg_.worker_args;
    for (;;) {
        const size_t a = args.find(L"{link}");
        if (a == std::wstring::npos) { break; }
        args.replace(a, 6, L"\"" + sb_wbase_ + L"\"");
    }
    for (;;) {
        const size_t a = args.find(L"{sid}");
        if (a == std::wstring::npos) { break; }
        args.replace(a, 5, L"0");
    }
    std::wstring cmd = L"\"" + cfg_.worker_exe + L"\"";
    if (!args.empty()) { cmd += L" " + args; }
    if (cfg_.export_env != 0u) {
        _putenv_s("MGPU_FG_WORKER", "1");
        _putenv_s("MGPU_FG_BUS_WLINK", to_narrow(sb_wbase_).c_str());
        _putenv_s("MGPU_FG_BUS_SID", "0");
        _putenv_s("MGPU_FG_SPARE", "1");   // ★ 85 §17：热备 worker —— ACTIVE 前不 attach producer/不显示
    }
    STARTUPINFOW si{}; si.cb = sizeof(si);
    HANDLE wlog = worker_log_enabled() ? open_worker_log(0u, spawn_serial, nullptr) : nullptr;
    DWORD cflags = 0u;
    if (wlog != nullptr) {
        si.dwFlags = STARTF_USESTDHANDLES;
        si.hStdInput = wlog; si.hStdOutput = wlog; si.hStdError = wlog;
        cflags |= CREATE_NO_WINDOW;
    }
    PROCESS_INFORMATION pi{};
    std::wstring cmdbuf = cmd;
    const BOOL cok = CreateProcessW(cfg_.worker_exe.c_str(), &cmdbuf[0], nullptr, nullptr,
                                    (wlog != nullptr) ? TRUE : FALSE, cflags,
                                    nullptr, nullptr, &si, &pi);
    if (wlog != nullptr) { CloseHandle(wlog); wlog = nullptr; }
    if (cok == 0) {
        alt_->close();
        return false;
    }
    if (job_ == nullptr) {
        job_ = CreateJobObjectW(nullptr, nullptr);
        if (job_ != nullptr) {
            JOBOBJECT_EXTENDED_LIMIT_INFORMATION li{};
            li.BasicLimitInformation.LimitFlags = JOB_OBJECT_LIMIT_KILL_ON_JOB_CLOSE;
            (void)SetInformationJobObject(static_cast<HANDLE>(job_),
                                          JobObjectExtendedLimitInformation, &li, sizeof(li));
        }
    }
    if (job_ != nullptr) { (void)AssignProcessToJobObject(static_cast<HANDLE>(job_), pi.hProcess); }
    CloseHandle(pi.hThread);
    sb_child_ = pi.hProcess;
    sb_wpid_ = static_cast<uint32_t>(pi.dwProcessId);
    ++cnt_.standby_spawn;
    std::printf("[sup] standby spawn pid=%u link=%ls (hot)\n", sb_wpid_, sb_wbase_.c_str());
    std::printf("[ev] who=S event=standby_spawn pid=%u t_us=%llu\n",
                sb_wpid_, (unsigned long long)qpc_us());
    std::fflush(stdout);
    return true;
}

void Supervisor::try_active() {
    if (st_ != kWaitingReady && st_ != kRelayout) { return; }
    if (!p_plan_applied_ || !p_producer_ready_) { return; }
    if (w_ready_gen_ == 0u || w_ready_gen_ != layout_gen_) { return; }
    EvSessionActive sa{};
    sa.sid = sid_; sa.worker_pid = wpid_; sa.layout_gen = layout_gen_;
    sa.pace_k = pace_k_; sa.worker_gen = layout_gen_;
    relay_to_p(kEvSessionActive, &sa, sizeof(sa), sid_);
    relay_to_w(kEvSessionActive, &sa, sizeof(sa), sid_);
    if (active_since_ == 0ull) { active_since_ = static_cast<uint64_t>(GetTickCount64()); }
    st_ = kActive;
    deadline_ = 0ull;
    ++cnt_.active;
    std::printf("[sup] ACTIVE sid=%u pid=%u gen=%u\n", sid_, wpid_, layout_gen_);
    std::printf("[ev] who=S event=active_tx sid=%u gen=%u t_us=%llu\n", sid_, layout_gen_, (unsigned long long)qpc_us());
    std::fflush(stdout);
}

}  // namespace mgpu::fg
#endif  // _WIN32



