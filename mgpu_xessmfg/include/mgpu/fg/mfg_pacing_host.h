// ============================================================================
//  mgpu_xessmfg / fg / mfg_pacing_host.h   （Windows 专用）
//
//  **路线 A / M2 的门面**：把上游 `sdk_pacing` 用一个稳定的 5 函数接口包起来，
//  让 `xess_fg_backend_win.cpp`（以及所有链 mgpu_win_fg 的目标）**不必 include 上游头**。
//
//  为什么要有这一层：
//    · `sdk_pacing.h` 依赖 windows.h/d3d12.h 与上游树（`MGPU_MFG_NATIVE_ROOT`），
//      而 fakerFG 之类只链 `mgpu_win_fg` 的目标不该被迫有上游树；
//    · 没有上游树时（`MGPU_HAVE_MFG_PACING` 未定义）本门面编译成**全 false / 空操作**，
//      构建与行为回到 M1，不需要改任何调用点；
//    · 升级上游只影响 `mfg_pacing_host_win.cpp` 一个文件与 `mfg_compat_win.cpp`。
//
//  语义边界（计划 §5，不许动摇）：
//    · k 由我们的三态 FSM 决定 → k 变化只调 `reset(handle, ++generation)`；
//    · 输入速率由 producer limiter（cap 116）决定 → 上游只摊批内；
//    · 1X 不 `unregister`（上游 RestoreIdleLatency 会自己把延迟降回）。
// ============================================================================
#pragma once
#ifdef _WIN32
#include <cstdint>
#include <string>

namespace mgpu::fg::mfg_pacing_host {

// 本次构建是否真的把上游 pacing 层编进来了（M0 的 `mfg_pacing` 库找到并链接）。
bool available() noexcept;
// 上游版本串（日志用）。
const char* version() noexcept;

// 1) 装 hook（上游：MinHook native Present + native Pace；进程内只装一次）。
//    `provider_module` = libxess_fg 的 HMODULE。
bool install(void* provider_module, std::string& err) noexcept;

// 2) 注册 owner。`handle` = xefgSwapChainD3D12CreateContext 的返回值；
//    `device` = ID3D12Device*；`generation` = 我们自己的世代号（k 变化时 ++）。
bool register_owner(void* handle, uint64_t generation, void* device, std::string& err) noexcept;

// 3) 接受了一次 enable/count/resize 变更后把 flip queue 的时钟重开。
void reset(void* handle, uint64_t generation) noexcept;

// 4) 解绑（顺序：unregister → 上层 destroy）。
void unregister(void* handle, uint64_t generation) noexcept;

// 开关（可在 install 之前调用；上游对"注册时生效"的项有说明，这里全在 register 之前设好）。
void set_flip_queue(bool on) noexcept;
void set_diagnostics(bool on) noexcept;
bool diagnostics() noexcept;
void set_latency_pacing(uint32_t mode) noexcept;   // 0 auto / 1 on / 2 off

// 5) 帧循环的 sleep 点与真帧 Present 的包夹（M3）。
//    `sleep_before_input(false)`：宿主自有的 sleep 点（我们的 producer fence 等待之后），
//    proven=false 表示"不是游戏自己的 XeLL/Reflex sleep"，上游明确支持这个回退点。
//    `begin/end_game_present(handle)`：把**真帧**的 Present 包起来，给上游 hold 证据。
void sleep_before_input(bool proven) noexcept;
void begin_game_present(void* handle) noexcept;
void end_game_present() noexcept;

// 低延迟 pacing 的读数（M3 遥测；字段与上游 LatencyPacingSnapshot 一一对应）。
struct LatencySnapshot {
    uint32_t mode;
    uint64_t frames, window_frames, takes, missed, backoffs, ineffective;
    double   held_ms, slack_ms, slept_ms;
    int64_t  age_ms;
};
LatencySnapshot read_latency_pacing() noexcept;

// 6) 把 XeFG 自建的 native 链抬到 `buffers` 个后缓冲（上游 NativeBuffersScope）。
//    ★ 为什么必须有它（2026-12-08 真机证据）：XeFG 的 **proxy** `GetDesc1` 返回的是
//      *init descriptor 的 count*（我们请求的值，日志里 `chain desc bufs=8`），
//      而它内部真正的 native 链是另一个数 —— 上游 flip queue 实测读到 `buffers=3`。
//      flip queue 容量 = buffers-1，所以 5X/6X 整批会被 small_chain 拒、
//      批首大量迟到。必须用上游这个 scope 在创建时把 count 抬上去。
//    RAII：作用域必须**罩住那次 InitFromSwapChainDesc 调用**（上游在本线程里
//      把 provider 的 CreateSwapChainForHwnd 临时改道，返回后恢复）。
class NativeBuffersScope {
public:
    NativeBuffersScope(void* factory, void* provider, uint32_t buffers) noexcept;
    ~NativeBuffersScope();
    NativeBuffersScope(const NativeBuffersScope&) = delete;
    NativeBuffersScope& operator=(const NativeBuffersScope&) = delete;

    bool active() const noexcept;         // 上游真的挂上了
    const char* reason() const noexcept;  // 没挂上的原因（如 "factory_not_dxgi"）
    const char* via() const noexcept;     // "dxgi" / "wrapper" / "dxgi_hooked"

private:
    void* impl_ = nullptr;                // sdk_pacing::NativeBuffersScope*
};

// 遥测（M4 喂 cap / 面板刷新）。
uint64_t output_presents() noexcept;
int64_t  vsync_refresh_ns() noexcept;

}  // namespace mgpu::fg::mfg_pacing_host
#endif  // _WIN32
