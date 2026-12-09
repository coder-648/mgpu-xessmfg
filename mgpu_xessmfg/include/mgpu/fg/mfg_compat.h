// ============================================================================
//  mgpu_xessmfg / fg / mfg_compat.h   （Windows 专用）
//
//  **路线 A 适配层**（docs/design/ROUTE_A_MFG_NATIVE_COMPAT_PLAN.md §3-D1 / M0）。
//
//  目标：把 `third_party/MFG-Unlocker-main/source/native/xess/sdk_pacing.cpp`
//  **原样**编进我们的 build（不改上游一行源码），我们只补它缺的那几个链接符号。
//  目前核实到的链接符号只有 5 个（其余 4 个"符号"其实是上游头文件里的 inline 定义）：
//
//    xess_mod::WriteLog(const char*, const std::string&)   ← 本文件转发到我们的日志
//    xess_mod::Self()                                      ← 本文件给本 EXE 的 HMODULE
//    optiscaler_host::MenuBackBuffers()                    ← 本文件给固定值（默认 8）
//    latency_probe::XefgOutput(uint64_t, bool)             ← 本文件只计数
//    xvk::SetOutputFrame / ClearOutputFrame               ← 本文件 thread_local 记录
//
//  ⚠ 与设计文档的一处更正（M0 落地时发现）：
//    `single_overlay::native::PinInterface/Unwrap`、`single_overlay::dx12::DeviceIdentity`、
//    `adapter_vendor_kmt::Query`、`diagnostic_paths::Executable/FileName/LogDirectory`
//    在上游是**头文件里的 inline 实现**（overlay_native.h / overlay_device_identity.h /
//    adapter_vendor_kmt.h / diagnostic_paths.h），没有外部链接符号，也不需要我们实现。
//    代价是 diagnostic_paths 的落盘目录无法被我们改写（它自己挑 exe 目录，不可写则 %TEMP%），
//    M4 接 pacediag 的 CSV 时要按这个事实取文件，而不是假设它读 MGPU_LOG_DIR。
//
//  本层只做"胶水"：不决定 k、不改输入速率、不在 thunk 上挂第二套 pacing（见计划 §5）。
// ============================================================================
#pragma once
#ifdef _WIN32
#include <windows.h>
#include <cstdint>

namespace mgpu::fg::mfg_compat {

// 上游 pacing 层的版本（只做日志标注；真正的版本跟 third_party 目录走）。
const char* upstream_version() noexcept;

// ---------------------------------------------------------------- 日志出口 ----
// 上游 `xess_mod::WriteLog(tag, json)` 的最终目的地。
// 默认：打印 `[mfg] <tag> <json>` 到 stdout；若设了 MGPU_LOG_DIR，再镜像一份到
// `<MGPU_LOG_DIR>\mfg_pacing.log`（逐行 append，不加缓冲锁之外的依赖）。
using LogSink = void (*)(const char* stage, const char* fields_json);

// 换掉默认出口（测试/HUD 可以截流）。传 nullptr 恢复默认。
void set_log_sink(LogSink sink) noexcept;
LogSink log_sink() noexcept;

// ------------------------------------------------------------ 模块身份/菜单 ----
// `xess_mod::Self()` 的返回值。默认用本 TU 里的一个静态地址反查（并 PIN 住）。
void set_self_module(HMODULE module) noexcept;
HMODULE self_module() noexcept;

// `optiscaler_host::MenuBackBuffers()` 的返回值：上游按它给 native buffers 封顶
// （有 OptiScaler 菜单=16，否则 kMenuBackBuffers=8）。我们不跑 OptiScaler 的菜单，
// 默认 8；M1 若把链抬到 16 再改这里。
void set_menu_back_buffers(uint32_t buffers) noexcept;
uint32_t menu_back_buffers() noexcept;

// ------------------------------------------------------------ 输出帧计数 ----
// `latency_probe::XefgOutput(frame, generated)` 的落地：只计数（真实帧 / 生成帧分开）。
// 上游自己的 `OutputPresents()` 是它 native Present 的次数；两者的对齐是 M4 的事。
void note_output_present(bool generated) noexcept;
uint64_t output_presents(bool real) noexcept;

// `xvk::SetOutputFrame/ClearOutputFrame` 的读端：XeFG 当前正在 present 的帧身份
// （只在 Present 的 scope 内有效；scope 外是 {0,false}）。
struct OutputFrame {
    uint64_t frame;
    bool generated;
};
OutputFrame current_output_frame() noexcept;

}  // namespace mgpu::fg::mfg_compat
#endif  // _WIN32
