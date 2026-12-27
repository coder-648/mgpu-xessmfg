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
#include <string>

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
    // 路线 A / S1：宿主**可能用到**的最大批大小 k（= 最多几张输出/批）。
    //   backend 用它算 native 链的后缓冲数：`buffers = clamp(2k+4, 8, 16)`，
    //   保证"链预算 ≥ 2 × 上游的深度目标"。0 = 不知道（按 8 处理）。
    uint32_t                             preferred_outputs = 0;
};

// 2026-12-25: one frame of FG inputs to drive the swapchain API (lock_frame backend_xefg shape).
//   Producer-side fakerFG feeds MV/depth/HUDless + camera constants every present while
//   keeping generation OFF (1X) -- the library still walks its full FG state machine.
struct XefgFrameTag {
    void*    mv = nullptr;  uint32_t mv_w = 0, mv_h = 0;
    void*    dp = nullptr;  uint32_t dp_w = 0, dp_h = 0;
    void*    hud = nullptr; uint32_t hud_w = 0, hud_h = 0;
    uint32_t bb_w = 0, bb_h = 0;
    float    jitter_x = 0.0f, jitter_y = 0.0f;
    float    mv_scale_x = 1.0f, mv_scale_y = 1.0f;
    float    near_plane = 0.1f, far_plane = 10000.0f, fov_y = 1.0471976f, aspect = 1.777778f;
    float    frame_render_ms = 16.7f;
    bool     depth_inverted = false;
    bool     reset_history = false;
    float    view[16] = { 1,0,0,0, 0,1,0,0, 0,0,1,0, 0,0,0,1 };
    bool     has_view = false;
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
    bool tag_frame(const XefgFrameTag& t, uint32_t frame_id);
    bool tag_backbuffer_rect(uint32_t w, uint32_t h, uint32_t frame_id);
    IDXGISwapChain* proxy_swapchain() const;

    bool set_enabled(bool on) override;
    bool set_interp(uint32_t interpolated_frames) override;
    bool set_present_id(uint64_t present_id) override;
    bool present(uint32_t sync_interval) override;
    FgPresentStatus last_status() override;
    // §26.20：Present 时是否允许传 DXGI_PRESENT_ALLOW_TEARING。
    // **默认 true 保持 v1 行为不变**；v2 在 init 后显式关掉（MGPU_V2_TEARING=1 可再开）。
    void set_allow_tearing(bool v) { allow_tearing_ = v; }

    // ---- 路线 A / M2：让 init() 在**打 MFG 解锁补丁之前**就装上上游 hook ----
    //   ★ 顺序是硬性的：上游 Install 用 fg78 profile 的 witness 字节匹配**内存镜像**，
    //     而 witness#0 位于 0x1A5DE0（含我们 xefg_unlock 会改的 0x1A5DE4）。
    //     先解锁再 Install 会得到 `fg_layout_not_supported`（2026-12-08 真机复现）。
    //   宿主必须在 init() 之前调用本函数（它自己知道要不要走上游）。
    void pacing_want_upstream(bool on) { want_upstream_ = on; }
    bool pacing_want_upstream() const { return want_upstream_; }

    // ---- 路线 A / M2：上游 sdk_pacing（native Present/Pace hook + flip queue）----
    //   `handle` = xefgSwapChainD3D12CreateContext 的返回值（上游 owner 的身份）。
    //   enable 之后：k 变化调 pacing_bump_generation()，shutdown 会自己 Unregister。
    void* xefg_handle() const;
    bool enable_pacing_upstream(bool flip_queue, bool diagnostics);
    void pacing_bump_generation();
    uint64_t pacing_generation() const;
    bool upstream_pacing_live() const;
    const char* upstream_pacing_error() const { return upstream_err_.c_str(); }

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
    // 抖动缓冲时钟（flip_buffer_clock.h）：buf 模式下 MeterPace 用时钟给出的 release 而不是网格槽。
    void pacing_set_buffer_clock(bool on, uint32_t buffers, bool buffered);
    void pacing_set_buffer_batch(int64_t submit_ns, uint32_t outputs);   // 每输入批喂一次
    int64_t pacing_buffer_interval_ns() const;
    int32_t pacing_buffer_correction_ppm() const;
    int64_t pacing_buffer_wait_ns() const;
    int64_t pacing_buffer_target_ns() const;
    uint64_t pacing_buffer_late_firsts() const;
    uint64_t pacing_buffer_deep() const;
    // flip queue（MFG-Unlocker 方案）：GPU 侧闸门（见 include/mgpu/fg/flip_queue.h）。
    void pacing_set_flip_queue(bool on, uint32_t buffers);
    struct FlipQueueView {
        bool live = false;
        uint64_t outputs = 0, batches = 0, refused = 0, ready_timeouts = 0;
        uint64_t late_firsts = 0, deep = 0, late_outputs = 0, watchdog = 0, pass_samples = 0;
        int64_t interval_ns = 0, target_ns = 0, latency_ns = 0;
        int64_t lead_ns = 0, pass_p50_ns = 0, margin_ns = 0, last_wait_ns = 0;
    };
    FlipQueueView pacing_flip_queue() const;
    // ★ flip meter 的中立视图（lane 0..4）：k 调节器只需要 outputs/batches/interval。
    struct FlipMeterView {
        bool     live = false;
        int      lane = 0;              // 0=off 1=fsr3 2=optiscaler 3=driver 4=legacy
        uint64_t outputs = 0;
        uint64_t batches = 0;
        int64_t  interval_ns = 0;
        int64_t  last_wait_ns = 0;
        uint64_t ready_timeouts = 0;   // sw 线 = 网格前移次数（cpu_pace 下是 cpuSlips）
    };
    FlipMeterView pacing_meter() const;
    void pacing_reanchor();                          // k 变更后重锚（sw/os 生效）
    void pacing_set_fixed_interval_ns(int64_t ns);   // sw 线：固定 T（0=自适应）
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
    bool want_upstream_ = false;    // init() 里是否提前装上游 hook（见 pacing_want_upstream）
    const char* pacing_err_ = "";
    std::string upstream_err_;
};

}  // namespace mgpu::fg
#endif  // _WIN32
