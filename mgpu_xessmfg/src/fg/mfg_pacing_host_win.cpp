// ============================================================================
//  mgpu_xessmfg / src / fg / mfg_pacing_host_win.cpp   （Windows 专用）
//
//  路线 A / M2：上游 `sdk_pacing` 的唯一调用点。见 mfg_pacing_host.h 的说明。
//
//  编译期开关 `MGPU_HAVE_MFG_PACING`（CMake 在找到 third_party/MFG-Unlocker-main 时给）：
//    · 定义   -> 真的转发到 sdk_pacing::*
//    · 未定义 -> 全部返回 false / 空操作（构建与行为回到 M1，调用点不用改）
// ============================================================================
#ifndef NOMINMAX
#define NOMINMAX
#endif
#ifndef WIN32_LEAN_AND_MEAN
#define WIN32_LEAN_AND_MEAN
#endif
#include "mgpu/fg/mfg_pacing_host.h"
#ifdef _WIN32

#include <cstdio>

#ifdef MGPU_HAVE_MFG_PACING

#include <windows.h>
#include <d3d12.h>

#include "sdk_pacing.h"   // 上游公开 API（include 路径由 CMake 指到 source/native/xess）

namespace mgpu::fg::mfg_pacing_host {

// ★ 2026-12-25（docs/rewrite/85 §4 / MFG-Unlocker xess_mod.cpp 的 retiredFg）：已 Unregister 的
//   owner handle 记入 retired 表；之后迟到的 reset / begin_game_present / register 不再下传
//   provider（provider context 已销毁，再进库会 UAF / 报引用计数错）。
namespace {
SRWLOCK g_retired_lock = SRWLOCK_INIT;
void*   g_retired[32] = {};
int     g_retired_n = 0;
bool retired_has(void* h) noexcept {
    if (h == nullptr) { return false; }
    bool found = false;
    AcquireSRWLockShared(&g_retired_lock);
    for (int i = 0; i < g_retired_n; ++i) { if (g_retired[i] == h) { found = true; break; } }
    ReleaseSRWLockShared(&g_retired_lock);
    return found;
}
void retired_add(void* h) noexcept {
    if (h == nullptr) { return; }
    AcquireSRWLockExclusive(&g_retired_lock);
    bool dup = false;
    for (int i = 0; i < g_retired_n; ++i) { if (g_retired[i] == h) { dup = true; break; } }
    if (!dup) {
        if (g_retired_n >= 32) {
            for (int i = 1; i < 32; ++i) { g_retired[i - 1] = g_retired[i]; }
            g_retired_n = 31;
        }
        g_retired[g_retired_n++] = h;
    }
    ReleaseSRWLockExclusive(&g_retired_lock);
}
void retired_remove(void* h) noexcept {
    if (h == nullptr) { return; }
    AcquireSRWLockExclusive(&g_retired_lock);
    for (int i = 0; i < g_retired_n; ++i) {
        if (g_retired[i] == h) {
            for (int j = i + 1; j < g_retired_n; ++j) { g_retired[j - 1] = g_retired[j]; }
            --g_retired_n;
            break;
        }
    }
    ReleaseSRWLockExclusive(&g_retired_lock);
}
}  // namespace

bool available() noexcept { return true; }

const char* version() noexcept { return "MFG-Unlocker V1.7.3 (sdk_pacing)"; }

// 只装一次：init 在进程里只跑一次，这里用普通 bool 足够（单线程调用点）。
static bool g_installed = false;

bool install(void* provider_module, std::string& err) noexcept {
    err.clear();
    if (g_installed) { return true; }
    const bool ok = sdk_pacing::Install(static_cast<HMODULE>(provider_module), err);
    std::printf("[mfg] Install(%p) -> %d%s%s\n", provider_module, ok ? 1 : 0,
                err.empty() ? "" : " err=", err.c_str());
    std::fflush(stdout);
    if (!ok) { return false; }
    g_installed = true;
    return true;
}

bool register_owner(void* handle, uint64_t generation, void* device, std::string& err) noexcept {
    err.clear();
    const bool ok = sdk_pacing::Register(handle, generation,
                                         static_cast<ID3D12Device*>(device), err);
    std::printf("[mfg] Register(handle=%p gen=%llu) -> %d%s%s\n", handle,
                static_cast<unsigned long long>(generation), ok ? 1 : 0,
                err.empty() ? "" : " err=", err.c_str());
    std::fflush(stdout);
    if (ok) { retired_remove(handle); }   // 新 context 复用同一 handle 值 -> 撤销 retired 标记
    return ok;
}

void reset(void* handle, uint64_t generation) noexcept {
    if (retired_has(handle)) {
        std::printf("[mfg] reset ignored (retired handle=%p gen=%llu)\n", handle,
                    static_cast<unsigned long long>(generation));
        std::fflush(stdout);
        return;
    }
    std::printf("[mfg] reset gen=%llu (handle=%p)\n",
                static_cast<unsigned long long>(generation), handle);
    std::fflush(stdout);
    sdk_pacing::Reset(handle, generation);
}

void unregister(void* handle, uint64_t generation) noexcept {
    std::printf("[mfg] Unregister(handle=%p gen=%llu)\n", handle,
                static_cast<unsigned long long>(generation));
    std::fflush(stdout);
    sdk_pacing::Unregister(handle, generation);
    retired_add(handle);   // 之后迟到的调用一律不再下传（见上方 retired 表）
}

void set_flip_queue(bool on) noexcept {
    std::printf("[mfg] SetFlipQueue(%d)\n", on ? 1 : 0);
    std::fflush(stdout);
    sdk_pacing::SetFlipQueue(on);
}

void set_diagnostics(bool on) noexcept {
    std::printf("[mfg] SetPacingDiagnostics(%d)\n", on ? 1 : 0);
    std::fflush(stdout);
    sdk_pacing::SetPacingDiagnostics(on);
}

bool diagnostics() noexcept { return sdk_pacing::PacingDiagnostics(); }

void set_latency_pacing(uint32_t mode) noexcept {
    std::printf("[mfg] SetLatencyPacing(%u)\n", mode);
    std::fflush(stdout);
    sdk_pacing::SetLatencyPacing(mode);
}

void sleep_before_input(bool proven) noexcept { sdk_pacing::SleepBeforeInput(proven); }
void begin_game_present(void* handle) noexcept {
    if (retired_has(handle)) { return; }
    sdk_pacing::BeginGamePresent(handle);
}
void end_game_present() noexcept { sdk_pacing::EndGamePresent(); }

LatencySnapshot read_latency_pacing() noexcept {
    const sdk_pacing::LatencyPacingSnapshot s = sdk_pacing::ReadLatencyPacing();
    LatencySnapshot v{};
    v.mode           = s.mode;
    v.frames         = s.frames;
    v.window_frames  = s.windowFrames;
    v.takes          = s.takes;
    v.missed         = s.missed;
    v.backoffs       = s.backoffs;
    v.ineffective    = s.ineffective;
    v.held_ms        = s.heldMs;
    v.slack_ms       = s.slackMs;
    v.slept_ms       = s.sleptMs;
    v.age_ms         = s.ageMs;
    return v;
}

uint64_t output_presents() noexcept { return sdk_pacing::OutputPresents(); }
int64_t  vsync_refresh_ns() noexcept { return sdk_pacing::VsyncRefreshNs(); }

// ---- 6) native 链的后缓冲数：上游 NativeBuffersScope ----------------------------
NativeBuffersScope::NativeBuffersScope(void* factory, void* provider, uint32_t buffers) noexcept {
    if (factory == nullptr || buffers < 2u) { return; }
    try {
        auto* scope = new sdk_pacing::NativeBuffersScope(
            static_cast<IDXGIFactory2*>(factory), static_cast<HMODULE>(provider), buffers);
        impl_ = scope;
        const char* why = scope->Reason();
        const char* via = scope->Via();
        std::printf("[mfg] NativeBuffersScope(%u): %s via=%s\n", buffers,
                    (why != nullptr) ? why : "ok", (via != nullptr) ? via : "-");
    } catch (...) {
        impl_ = nullptr;
    }
    std::fflush(stdout);
}

NativeBuffersScope::~NativeBuffersScope() {
    if (impl_ != nullptr) {
        delete static_cast<sdk_pacing::NativeBuffersScope*>(impl_);
        impl_ = nullptr;
    }
}

bool NativeBuffersScope::active() const noexcept {
    if (impl_ == nullptr) { return false; }
    return static_cast<const sdk_pacing::NativeBuffersScope*>(impl_)->Reason() == nullptr;
}

const char* NativeBuffersScope::reason() const noexcept {
    if (impl_ == nullptr) { return "not_constructed"; }
    const char* why = static_cast<const sdk_pacing::NativeBuffersScope*>(impl_)->Reason();
    return (why != nullptr) ? why : "ok";
}

const char* NativeBuffersScope::via() const noexcept {
    if (impl_ == nullptr) { return ""; }
    const char* v = static_cast<const sdk_pacing::NativeBuffersScope*>(impl_)->Via();
    return (v != nullptr) ? v : "";
}

}  // namespace mgpu::fg::mfg_pacing_host

#else  // !MGPU_HAVE_MFG_PACING ------------------------------------------------

namespace mgpu::fg::mfg_pacing_host {

bool available() noexcept { return false; }
const char* version() noexcept { return "MFG-Unlocker not linked"; }

bool install(void*, std::string& err) noexcept { err.clear(); return false; }
bool register_owner(void*, uint64_t, void*, std::string& err) noexcept { err.clear(); return false; }
void reset(void*, uint64_t) noexcept {}
void unregister(void*, uint64_t) noexcept {}
void set_flip_queue(bool) noexcept {}
void set_diagnostics(bool) noexcept {}
bool diagnostics() noexcept { return false; }
void set_latency_pacing(uint32_t) noexcept {}
void sleep_before_input(bool) noexcept {}
void begin_game_present(void*) noexcept {}
void end_game_present() noexcept {}
LatencySnapshot read_latency_pacing() noexcept {
    LatencySnapshot v{};
    v.age_ms = -1;
    return v;
}
uint64_t output_presents() noexcept { return 0ull; }
int64_t  vsync_refresh_ns() noexcept { return 0ll; }

NativeBuffersScope::NativeBuffersScope(void*, void*, uint32_t) noexcept {}
NativeBuffersScope::~NativeBuffersScope() {}
bool NativeBuffersScope::active() const noexcept { return false; }
const char* NativeBuffersScope::reason() const noexcept { return "upstream pacing not linked"; }
const char* NativeBuffersScope::via() const noexcept { return ""; }

}  // namespace mgpu::fg::mfg_pacing_host

#endif  // MGPU_HAVE_MFG_PACING
#endif  // _WIN32
