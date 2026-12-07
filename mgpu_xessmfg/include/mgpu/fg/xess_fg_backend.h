// ============================================================================
//  mgpu_xessmfg / fg / xess_fg_backend.h   （Windows 专用，自有实现）
//
//  IFgBackend 的 Windows 实现：**动态加载** libxess_fg.dll（无导入库），
//  自写 loader + 生命周期，封装 Intel XeSS-FG swapchain API：
//    CreateContext(device) -> [SetLatencyReduction(XeLL)] -> InitFromSwapChain(cmdq, app swapchain)
//    -> GetSwapChainPtr(proxy) -> 每帧 set_present_id / present(proxy->Present)
//    -> GetLastPresentStatus。
//
//  ⚠ 仅 _WIN32；Intel 官方头在 third_party/xess/inc/xess_fg/（外部库，不重写）。
// ============================================================================
#pragma once
#include "mgpu/fg/backend.h"

#ifdef _WIN32
#include <d3d12.h>
#include <dxgi1_6.h>
#include <memory>

namespace mgpu::fg {

struct XessFgInitDesc {
    ID3D12Device*       device               = nullptr;
    IDXGISwapChain*     application_swapchain = nullptr;  // 旧路线（本 libxess 版本不支持）
    ID3D12CommandQueue* command_queue        = nullptr;
    uint32_t            max_interpolated      = 0;   // 0 = 用库支持的最大值
    uint32_t            node_mask             = 0;
    void*               xell_context          = nullptr; // 可选：XeLL 上下文
    // Desc 路线（验证版唯一支持）：XeFG 自己创建交换链。
    HWND                                 hwnd            = nullptr;
    IDXGIFactory2*                       factory         = nullptr;
    const DXGI_SWAP_CHAIN_DESC1*         swapchain_desc  = nullptr;
    const DXGI_SWAP_CHAIN_FULLSCREEN_DESC* fullscreen_desc = nullptr;
    bool                                 depth_inverted  = false;
};

class XessFgBackend : public IFgBackend {
public:
    XessFgBackend();
    ~XessFgBackend() override;
    XessFgBackend(const XessFgBackend&) = delete;
    XessFgBackend& operator=(const XessFgBackend&) = delete;

    bool init(const XessFgInitDesc& d);
    void shutdown();
    // 诊断：安装 XeFG 日志回调（0=debug 1=info 2=warning 3=error），转发到 stdout。
    //   必须在 init 成功之后调用（库只给 handle 级回调）。
    bool enable_log(uint32_t level = 1u);

    // shim 用：tag 帧常量（intel_consts 指 xefg_swapchain_frame_constant_data_t）。
    bool tag_constants(uint32_t present_id, const void* intel_consts);
    // shim 用：tag 帧资源（intel_res_data 指 xefg_swapchain_d3d12_resource_data_t）。
    bool tag_resource(ID3D12CommandList* command_list, uint32_t present_id, const void* intel_res_data);
    IDXGISwapChain* proxy_swapchain() const;

    bool set_enabled(bool on) override;
    bool set_interp(uint32_t interpolated_frames) override;
    bool set_present_id(uint64_t present_id) override;
    bool present(uint32_t sync_interval) override;
    FgPresentStatus last_status() override;
    // §26.20：Present 时是否允许传 DXGI_PRESENT_ALLOW_TEARING。
    // **默认 true 保持 v1 行为不变**；v2 在 init 后显式关掉（MGPU_V2_TEARING=1 可再开）。
    void set_allow_tearing(bool v) { allow_tearing_ = v; }

    // ---- P29：XeFG 批内节奏接管（observe/takeover，见 docs/rewrite/29） ----
    // init 成功后调用。observe_only=true 只装 Present 被动观测（不改行为）。
    // interpolated = 插帧数（=multiplier-1，2/3 = 3x/4x）；takeover 仅在 2..3 生效。
    bool enable_pacing(bool observe_only, uint32_t interpolated);
    void pacing_set_source_period_ns(int64_t ns);   // 每 burst 前喂 tick=k/refresh（§B1）
    void pacing_set_enabled(bool on);               // governor 暂停/恢复
    void pacing_set_deadline_fix(bool on);          // true=同时改写 SDK deadline（默认只在 acquire 前设）
    void pacing_set_sched(bool on);                 // true=中间帧交给 provider 调度器（默认 true）
    void pacing_set_meter(bool on);                 // DPL-Pacer：present thunk 逐帧钉到显示 vblank
    void pacing_set_frame_meter(bool on);           // 帧级 meter：Detour 每帧等 waitable（正确做法）
    void pacing_set_flip_anchor(uint64_t count, int64_t qpc_ns, int64_t period_ns);  // 喂显示翻转相位
    void pacing_set_meter_accumulate(bool on);      // trend：MeterPace 相位累加(不每批重锚)
    bool pacing_installed() const;
    uint32_t pacing_mode() const;                   // 0=Off 1=Observe 2=Takeover
    void pacing_release(bool workers_stopped);      // 销毁上下文前（present 线程已停）
    const char* pacing_error() const { return pacing_err_; }
    struct PacingView {
        uint64_t outputs = 0, scheduler_calls = 0, extra_wait_ns = 0;
        uint32_t interval_samples = 0;
        double   p50_ms = 0, p95_ms = 0, p99_ms = 0, min_ms = 0, max_ms = 0;
        uint32_t dup_lt_half_vb = 0, gap_ge_1p5_vb = 0;
    };
    PacingView pacing_stats(double vblank_ms = 0.0);   // 取并清零本窗口统计（vblank_ms>0 算并帧/跳格）

private:
    struct Impl;
    std::unique_ptr<Impl> impl_;
    bool allow_tearing_ = true;
    const char* pacing_err_ = "";
};

}  // namespace mgpu::fg
#endif  // _WIN32
