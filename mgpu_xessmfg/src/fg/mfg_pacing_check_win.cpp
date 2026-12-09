// ============================================================================
//  mgpu_xessmfg / src / fg / mfg_pacing_check_win.cpp   （Windows 专用，**不部署**）
//
//  路线 A / M0 的**链接验收**目标：本文件只取上游 `sdk_pacing` 每一个公开入口的地址，
//  以及我们适配层（mfg_compat）的入口地址，然后立刻返回 0。
//
//  为什么需要它：`mfg_pacing` 是静态库，三个 exe 虽然在链接行里带上它，但只要没人引用，
//  链接器就不会把 sdk_pacing.obj 拉进来 —— "符号全部解析"这件事必须由一个**真的引用**的
//  TU 来证明。这里做到：
//    · 上游 sdk_pacing 的 22 个公开符号 + 2 个类型化回调注册点
//    · 我们补的 5 个链接符号（WriteLog/Self/MenuBackBuffers/XefgOutput/xvk::*）
//    · 适配层门面（mfg_compat::*）
//  任何一处缺定义 → 链接期直接报 unresolved external。
//
//  它不做任何 hook、不初始化任何设备、不需要 GPU；`ctest` 里不注册（Windows 侧由
//  _build_once 之类的脚本构建时即完成验收），保留独立可执行方便手工 `dumpbin /dependents`。
// ============================================================================
#ifndef NOMINMAX
#define NOMINMAX
#endif
#ifndef WIN32_LEAN_AND_MEAN
#define WIN32_LEAN_AND_MEAN
#endif
#include <windows.h>

#include <cstddef>
#include <cstdint>
#include <cstdio>

#include "sdk_pacing.h"                 // 上游公开 API（CMake 指到 source/native/xess）
#include "xess_mod.h"                   // xess_mod::WriteLog / Self
#include "optiscaler_host.h"            // optiscaler_host::MenuBackBuffers
#include "latency_probe.h"              // latency_probe::XefgOutput
#include "vulkan/xvk_output_frame.h"    // xvk::SetOutputFrame / ClearOutputFrame
#include "mgpu/fg/mfg_compat.h"         // 我们的适配层门面

namespace {

// 取地址即"必须解析"；一并抑制 /W4 的未使用告警。
template <typename T>
const void* pin(T value) {
    return reinterpret_cast<const void*>(value);
}

}  // namespace

int main() {
    const void* upstream[] = {
        pin(&sdk_pacing::Install),
        pin(&sdk_pacing::Register),
        pin(&sdk_pacing::Reset),
        pin(&sdk_pacing::RecheckCapacity),
        pin(&sdk_pacing::Unregister),
        pin(&sdk_pacing::SetFlipMetering),
        pin(&sdk_pacing::SetAmdFlipMeter),
        pin(&sdk_pacing::SetFlipQueue),
        pin(&sdk_pacing::SetPacingDiagnostics),
        pin(&sdk_pacing::PacingDiagnostics),
        pin(&sdk_pacing::SetLatencyPacing),
        pin(&sdk_pacing::SleepBeforeInput),
        pin(&sdk_pacing::HostSleepPoint),
        pin(&sdk_pacing::HostPresentMarker),
        pin(&sdk_pacing::BeginGamePresent),
        pin(&sdk_pacing::EndGamePresent),
        pin(&sdk_pacing::VsyncRefreshNs),
        pin(&sdk_pacing::ReadLatencyPacing),
        pin(&sdk_pacing::OutputRingDepth),
        pin(&sdk_pacing::OutputPresents),
    };

    // 生命周期类（NativeBuffersScope / HostSleepScope）不能在 C++ 里取构造/析构地址，
    // 用类型引用让编译器必须看到完整声明；两个回调注册点的函数指针类型也一并核对。
    static_assert(sizeof(sdk_pacing::NativeBuffersScope) > 0, "NativeBuffersScope");
    static_assert(sizeof(sdk_pacing::HostSleepScope) > 0, "HostSleepScope");
    static_assert(sizeof(sdk_pacing::SetFlipConfigFunction) == sizeof(void *), "SetFlipConfigFunction");
    static_assert(sizeof(sdk_pacing::AmdExtCreateInterfaceFunction) == sizeof(void *),
                  "AmdExtCreateInterfaceFunction");

    // 我们补的 5 个链接符号（上游缺的那几个）。
    const void* shims[] = {
        pin(&xess_mod::WriteLog),
        pin(&xess_mod::Self),
        pin(&optiscaler_host::MenuBackBuffers),
        pin(&latency_probe::XefgOutput),
        pin(&xvk::SetOutputFrame),
        pin(&xvk::ClearOutputFrame),
    };

    // 适配层门面。
    const void* glue[] = {
        pin(&mgpu::fg::mfg_compat::upstream_version),
        pin(&mgpu::fg::mfg_compat::set_log_sink),
        pin(&mgpu::fg::mfg_compat::log_sink),
        pin(&mgpu::fg::mfg_compat::set_self_module),
        pin(&mgpu::fg::mfg_compat::self_module),
        pin(&mgpu::fg::mfg_compat::set_menu_back_buffers),
        pin(&mgpu::fg::mfg_compat::menu_back_buffers),
        pin(&mgpu::fg::mfg_compat::note_output_present),
        pin(&mgpu::fg::mfg_compat::output_presents),
        pin(&mgpu::fg::mfg_compat::current_output_frame),
    };

    const size_t total = sizeof(upstream) / sizeof(upstream[0])
                       + sizeof(shims) / sizeof(shims[0])
                       + sizeof(glue) / sizeof(glue[0]);
    // ★ 必须真的"读一遍"这些地址：Release + /GL (LTCG) 下编译器发现这些表只被 sizeof 用
    //   就会把它们整个删掉 → 链接器不会拉 sdk_pacing.obj → 符号解析根本没被验证
    //   （实测：只 sizeof 时本 exe 只有 11KB）。volatile 写不可被优化掉，于是每个地址
    //   都必须真的有定义，缺一个就是 unresolved external。
    const void* const* tables[] = {upstream, shims, glue};
    const size_t counts[] = {sizeof(upstream) / sizeof(upstream[0]),
                             sizeof(shims) / sizeof(shims[0]),
                             sizeof(glue) / sizeof(glue[0])};
    volatile const void* sink = nullptr;
    size_t seen = 0;
    for (size_t t = 0; t < sizeof(tables) / sizeof(tables[0]); ++t) {
        for (size_t i = 0; i < counts[t]; ++i) {
            sink = tables[t][i];
            ++seen;
        }
    }
    (void)sink;
    // 顺手证明"能调"而不只是"能取地址"：这三个上游 getter 在 Install 之前都是安全的
    // 只读查询（会返回 0/false），调用它们让 sdk_pacing.obj 无论如何都被真的链接进来。
    std::printf("[m0] upstream probe: presents=%llu vsync=%lldns diagnostics=%d\n",
                static_cast<unsigned long long>(sdk_pacing::OutputPresents()),
                static_cast<long long>(sdk_pacing::VsyncRefreshNs()),
                sdk_pacing::PacingDiagnostics() ? 1 : 0);
    std::printf("[m0] mfg_pacing link check: %zu symbols resolved (%s)\n",
                seen == total ? total : seen, mgpu::fg::mfg_compat::upstream_version());
    return (total == 0 || upstream[0] == nullptr || seen != total) ? 1 : 0;
}
