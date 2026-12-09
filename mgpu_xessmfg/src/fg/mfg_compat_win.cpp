// ============================================================================
//  mgpu_xessmfg / src / fg / mfg_compat_win.cpp   （Windows 专用）
//
//  **路线 A 适配层（M0）**：上游 MFG-Unlocker 的 `sdk_pacing.cpp` 原样编进本 build，
//  这里实现它缺的 5 个链接符号，并把它们接到本仓的日志 / 计数器上。
//
//  设计约束（计划 §3-D1、§5）：
//    · 不改上游一行源码 —— 升级 = rsync third_party + 重编 + 回归。
//    · 本文件不决定 k、不改输入速率、不装 hook（Install/Register 是 M2 的事）。
//    · 所有上游符号都按上游头文件的声明**逐字**实现（签名/命名空间/noexcept 一致）。
//
//  核实结论（M0，逐符号 grep 过 sdk_pacing.cpp）：
//    真正需要外部定义的是 5 个：
//      xess_mod::WriteLog / xess_mod::Self
//      optiscaler_host::MenuBackBuffers
//      latency_probe::XefgOutput
//      xvk::SetOutputFrame / xvk::ClearOutputFrame
//    其余（single_overlay::*、adapter_vendor_kmt::Query、diagnostic_paths::*）
//    都是上游头文件里的 inline 实现，无外部符号（见 mfg_compat.h 顶部说明）。
// ============================================================================
// windows.h 的 min/max 宏会破坏 std::min/std::max；本 TU 在包含 windows.h 前关掉它。
#ifndef NOMINMAX
#define NOMINMAX
#endif
#ifndef WIN32_LEAN_AND_MEAN
#define WIN32_LEAN_AND_MEAN
#endif
#include "mgpu/fg/mfg_compat.h"
#ifdef _WIN32

#include <atomic>
#include <cstdint>
#include <cstdio>
#include <cstdlib>
#include <mutex>
#include <string>

// ---- 上游头文件（include 路径由 CMake 指到 third_party/MFG-Unlocker-main/source/native）
#include "xess_mod.h"                 // xess_mod::WriteLog / Self
#include "optiscaler_host.h"          // optiscaler_host::MenuBackBuffers / kMenuBackBuffers
#include "latency_probe.h"            // latency_probe::XefgOutput
#include "vulkan/xvk_output_frame.h"  // xvk::SetOutputFrame / ClearOutputFrame

namespace mgpu::fg::mfg_compat {
namespace detail {

// ---------------------------------------------------------------- 状态 ----
std::atomic<HMODULE> g_self_module{nullptr};
// 默认 = **16**，不是上游的 kMenuBackBuffers(8)。
//   原因：上游 `NativeBuffersScope` 里有一行**无条件**夹取（sdk_pacing.cpp:3850-3851）：
//       const uint32_t menuBuffers = optiscaler_host::MenuBackBuffers();
//       if (buffers > menuBuffers) buffers = menuBuffers;
//   它这么写是为了 OptiScaler 的菜单数组（8/16）。**我们不跑 OptiScaler 的菜单**，
//   所以这里给 16（= kFixedMenuBackBuffers），否则 S1 的 `buffers=12` 会被夹回 8
//   （真机 2026-12-08 复现：`native_buffers "requested":12,"created":8`）。
std::atomic<uint32_t> g_menu_back_buffers{optiscaler_host::kFixedMenuBackBuffers};
std::atomic<LogSink> g_log_sink{nullptr};
std::atomic<uint64_t> g_presents_real{0};
std::atomic<uint64_t> g_presents_generated{0};

// xess_mod::Self() 的默认反查锚点：必须是一个"本 EXE 内"的地址。
int g_self_anchor = 0;

// 日志串行化（上游可能从 meter 线程 / 呈现线程同时写）。
std::mutex g_log_mutex;

// 镜像文件（懒打开一次；MGPU_LOG_DIR 未设就完全不碰文件）。
bool g_file_log_decided = false;
FILE* g_file_log = nullptr;

thread_local uint64_t t_output_frame = 0;
thread_local bool t_output_generated = false;

void set_thread_output_frame(uint64_t frame, bool generated) noexcept {
    t_output_frame = frame;
    t_output_generated = generated;
}

// --------------------------------------------------------------- 工具 ----
// 镜像路径 = <MGPU_LOG_DIR>\mfg_pacing.log（本仓既有 env 惯例，ANSI）。
std::string mirror_path_from_env() {
    char dir[MAX_PATH]{};
    const DWORD n = GetEnvironmentVariableA("MGPU_LOG_DIR", dir, MAX_PATH);
    if (n == 0 || n >= MAX_PATH || dir[0] == '\0') { return std::string(); }
    std::string out(dir, static_cast<size_t>(n));
    const char last = out[out.size() - 1];
    if (last != '\\' && last != '/') { out.push_back('\\'); }
    out += "mfg_pacing.log";
    return out;
}

void write_mirror_locked(const char* text) {
    if (!g_file_log_decided) {
        g_file_log_decided = true;
        const std::string path = mirror_path_from_env();
        if (!path.empty()) {
            g_file_log = std::fopen(path.c_str(), "a");
            std::printf("[mfg] log mirror %s: %s\n", g_file_log != nullptr ? "->" : "unavailable",
                        path.c_str());
        }
    }
    if (g_file_log == nullptr) { return; }
    std::fputs(text, g_file_log);
    std::fputc('\n', g_file_log);
    std::fflush(g_file_log);
}

// 上游 WriteLog 的单一路径：sink 优先，否则 `[mfg] <stage> <json>` 到 stdout(+镜像)。
void write_log_impl(const char* stage, const char* fields) noexcept {
    try {
        if (stage == nullptr) { stage = ""; }
        if (fields == nullptr) { fields = ""; }
        if (const LogSink sink = g_log_sink.load(std::memory_order_acquire)) {
            sink(stage, fields);
            return;
        }
        std::string line("[mfg] ");
        line += stage;
        line += ' ';
        line += fields;
        std::lock_guard<std::mutex> lock(g_log_mutex);
        std::printf("%s\n", line.c_str());
        std::fflush(stdout);
        write_mirror_locked(line.c_str());
    } catch (...) {
        // noexcept：日志永远不许把宿主带下去。
    }
}

}  // namespace detail

// ------------------------------------------------------------ 我们的门面 ----
const char* upstream_version() noexcept {
    // 与 docs/design/ROUTE_A_MFG_NATIVE_COMPAT_PLAN.md 基线一致；升级 third_party 时改这里。
    return "MFG-Unlocker V1.7.3";
}

void set_log_sink(LogSink sink) noexcept { detail::g_log_sink.store(sink, std::memory_order_release); }
LogSink log_sink() noexcept { return detail::g_log_sink.load(std::memory_order_acquire); }

void set_self_module(HMODULE module) noexcept {
    detail::g_self_module.store(module, std::memory_order_release);
}

HMODULE self_module() noexcept {
    HMODULE module = detail::g_self_module.load(std::memory_order_acquire);
    if (module != nullptr) { return module; }
    HMODULE found = nullptr;
    if (GetModuleHandleExW(GET_MODULE_HANDLE_EX_FLAG_FROM_ADDRESS | GET_MODULE_HANDLE_EX_FLAG_PIN,
                           reinterpret_cast<LPCWSTR>(&detail::g_self_anchor), &found) != FALSE) {
        detail::g_self_module.store(found, std::memory_order_release);
    }
    return found;
}

void set_menu_back_buffers(uint32_t buffers) noexcept {
    detail::g_menu_back_buffers.store(buffers, std::memory_order_release);
}

uint32_t menu_back_buffers() noexcept {
    return detail::g_menu_back_buffers.load(std::memory_order_acquire);
}

void note_output_present(bool generated) noexcept {
    if (generated) {
        detail::g_presents_generated.fetch_add(1, std::memory_order_relaxed);
    } else {
        detail::g_presents_real.fetch_add(1, std::memory_order_relaxed);
    }
}

uint64_t output_presents(bool real) noexcept {
    return real ? detail::g_presents_real.load(std::memory_order_relaxed)
                : detail::g_presents_generated.load(std::memory_order_relaxed);
}

OutputFrame current_output_frame() noexcept {
    return OutputFrame{detail::t_output_frame, detail::t_output_generated};
}

}  // namespace mgpu::fg::mfg_compat

// ============================================================================
//  上游缺的链接符号（签名逐字对齐上游头文件）
// ============================================================================
namespace xess_mod {

void WriteLog(const char* stage, const std::string& fields) noexcept {
    // 上游传的 fields 是已经拼好的 JSON 片段（不带两端花括号）。
    mgpu::fg::mfg_compat::detail::write_log_impl(stage, fields.c_str());
}

HMODULE Self() noexcept { return mgpu::fg::mfg_compat::self_module(); }

}  // namespace xess_mod

namespace optiscaler_host {

uint32_t MenuBackBuffers() noexcept { return mgpu::fg::mfg_compat::menu_back_buffers(); }

}  // namespace optiscaler_host

namespace latency_probe {

void XefgOutput(uint64_t frame, bool generated) noexcept {
    (void)frame;  // 帧号对齐是 M4 的事；M0 只保证链接与计数不丢。
    mgpu::fg::mfg_compat::note_output_present(generated);
}

}  // namespace latency_probe

namespace xvk {

void SetOutputFrame(uint64_t frame, bool generated) noexcept {
    mgpu::fg::mfg_compat::detail::set_thread_output_frame(frame, generated);
}

void ClearOutputFrame() noexcept {
    mgpu::fg::mfg_compat::detail::set_thread_output_frame(0, false);
}

}  // namespace xvk

#endif  // _WIN32
