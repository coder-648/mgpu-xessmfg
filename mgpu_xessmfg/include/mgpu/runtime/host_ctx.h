// ============================================================================
//  mgpu_xessmfg / runtime / host_ctx.h
//
//  v4 消费端（host）的**共享上下文**：类型 + 跨文件声明。
//  来源：src/runtime/vrr_host_win.cpp 的单文件版本（4400 行）按"一段一件事"拆开，
//  见 docs/rewrite/40_CONSUMER_V4_TEST_PLAN.md §9 与 39 §6。
//
//  文件分工（谁拥有什么，与新代码往哪放）：
//    host_util_win.cpp      时基/env/窗口过程/输入转发/速率/DWM（不碰 D3D）
//    host_common_win.cpp    会话心跳、提交、barrier、ack、tag、抓取、诊断（跨段共享）
//    host_pacer_win.cpp     V1：名义 vblank 锁相 pacer（网格只在呈现侧推进）
//    host_pacing_win.cpp    stage_pacing（控制面：FSM / k_gear / k_band / pace 发布）
//    host_pipeline_win.cpp  stage_capture + stage_prepare + worker_loop（采集/准备）
//    host_present_win.cpp   stage_present（呈现面：tag + Present + ack + pacer）
//    host_window_win.cpp    stage_window（遥测面：每秒一行 / JSONL / OSD / P29）
//    host_init_win.cpp      host_init_*（参数/窗口/设备/链/资源/会话/覆盖窗/抓取）
//    host_run_win.cpp       host_run()（profile → 策略 → 循环骨架 → 收尾）
//    consumer_v4_win.cpp    **v4 入口**（main；默认就是 v4 形态）
//    vrr_host_win.cpp       legacy 入口（main；默认把 v4 开关关掉，复现 96e，用于 A/B）
//
//  所有权纪律（docs/rewrite/35 §3.2 的延续，也是这次拆分的验收点）：
//    · alloc/list 归**呈现侧**（present）；prep_alloc/prep_list 归**准备侧**（pipeline）。
//    · 网格（vpll / pacer_*）只归**呈现侧**；k 决策（band/gear）只归**控制面**。
//    · 跨线程面只有 PrepSlot（深度 1 交接）；其余字段都在同一线程里读写。
// ============================================================================
#pragma once
#ifdef _WIN32
#ifndef NOMINMAX
#define NOMINMAX
#endif
#include <windows.h>
#include <d3d12.h>
#include <d3d12sdklayers.h>   // MGPU_HOST_DEBUG_LAYER=1：调试层 + D3D12 消息
#include <dwmapi.h>
#include <dxgi1_6.h>
#include <wrl/client.h>
#include "mgpu/runtime/colour_source.h"   // ★ 2026-12-18：IColourSource（WGC / stream 双实现）

#include <algorithm>
#include <atomic>
#include <memory>
#include <mutex>
#include <cmath>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <ctime>
#include <cwchar>
#include <thread>
#include <vector>

#include <intrin.h>        // YieldProcessor（节拍器最后一段自旋）
#include <timeapi.h>       // timeBeginPeriod（与 v3/探针一致；需链接 winmm）

#include "mgpu/core/env_flag.h"
#include "mgpu/runtime/present_budget.h"   // InputIntervalRing（复用，已被单测覆盖）
#include "mgpu/runtime/vrr_host.h"
#include "mgpu/runtime/consumer_control.h"  // 三态机（1X/MEASURE/RUN）
#include "mgpu/runtime/session.h"           // 33：会话生命周期/动作表（观测 + 心跳）
#include "mgpu/runtime/session_registry.h"  // 33 §7：多 worker 成员表（单 worker 影子验证）
#include "mgpu/runtime/k_planner.h"         // 33：参数化升 k 规划器（预限帧→到位再升 k）
#include "mgpu/runtime/k_gear_sw.h"         // 34：FSR-lane 倍率调节器（固定 H + cap=H/k）
#include "mgpu/runtime/k_band_vsync.h"      // 39 §2 V2：vsync 带 k 环（非 VRR 版）
#include "mgpu/transport/xm_transport.h"   // ★ 2026-12-14：传输协议（消费者选择/握手发布）
#include "mgpu/runtime/of_fallback_win.h"   // v2 miss DEGRADED: FFX OF + depth guide
#include "mgpu/runtime/vblank_pll.h"        // 39 §2 V1：名义 vblank 锁相（迟到跳格，绝不补帧）
#include "mgpu/runtime/prep_slot.h"         // 35 §3.3：深度 1 的"准备 → 呈现"交接
#include "mgpu/runtime/cap.h"               // DfSync.cap -> w（决策输入）
#include "mgpu/runtime/producer_runtime.h"  // publish_pace（固定刷新回退时才用）
#include "mgpu/runtime/pacing_governor.h"   // P29：双卡安全治理器（takeover 暂停/恢复）
#include "mgpu/core/fsm.h"                  // measure_stable
#include "mgpu_shared.h"                    // DfSync
#include "mgpu/fg/osd_panel_win.h"         // 可选 OSD（默认关）
#include "mgpu/transport/wgc_capture.h"    // P1：抓游戏窗口（WGC）
#include "mgpu/transport/xm_consumer.h"    // P2b：真 MV/Depth（xm 环）
#include "mgpu/transport/fg_data_validity.h" // ★ 2026-12-27（89 §2 / 90）：FG 数据有效性 / DataHold1X
#include "mgpu/fg/mv_upscale_win.h"        // P2b：槽(67%) -> 输出尺寸 联合上采样
#include "mgpu/fg/codec_win.h"              // UI 支撑域码流解码（v3 §27.9）
#include "mgpu/fg/xefg_constants.h"        // 帧常量（相机/抖动/MV 缩放）——与 v3 同源
#include "mgpu/fg/hudless_reconstruct_win.h" // HUDless/UI 支撑域（v3 §27.8 mode 4）
#include "mgpu/fg/hudless_lut_win.h"
#include "mgpu/runtime/gpu_timer.h"   // GPU 分段计时（诊断）         // 3D LUT：patch -> WGC 色彩空间（13 §13.8）
#include "mgpu/fg/colour_bridge_win.h"     // P1：WGC(BGRA8) -> R10G10B10A2 sink（计算 pass）
#include "mgpu/fg/xess_fg_backend.h"       // P2：XeFG（链所有权转移 + 代理链 Present）
#include "mgpu/runtime/cap_aimd.h"    // cap AIMD（MGPU_CAP_AIMD）
#include "mgpu/fg/xefg_pacing.h"            // lane 感知（flip_meter_lane）
#include "mgpu/fg/mfg_pacing_host.h"       // 路线 A/M2：上游 sdk_pacing 门面（遥测/世代）
#include "mgpu/fg/amd_flip_meter.h"        // AMD 驱动级 flip meter（探测用）
#include "mgpu/fg/antilag2_meter.h"        // AMD Anti-Lag 2.0（驱动级 present 对齐）
#include <xess_fg/xefg_swapchain.h>        // P2：tag 结构（与 v3 同一头）
#include <xess_fg/xefg_swapchain_d3d12.h>  // P2：xefg_swapchain_d3d12_resource_data_t

namespace mgpu::host {

using Microsoft::WRL::ComPtr;
using namespace mgpu::runtime;

// 一秒窗口的 present 耗时统计（只需要 p50/p99/max）
class DurationRing {
public:
    static constexpr uint32_t kN = 512u;
    void reset() { n_ = 0u; i_ = 0u; }
    void push(double ms) {
        v_[i_] = ms;
        i_ = (i_ + 1u) % kN;
        if (n_ < kN) { ++n_; }
    }
    uint32_t count() const { return n_; }
    void percentile(double& p50, double& p99, double& mx) const {
        p50 = p99 = mx = 0.0;
        if (n_ == 0u) { return; }
        std::vector<double> t(v_, v_ + n_);
        std::sort(t.begin(), t.end());
        p50 = t[n_ / 2u];
        const uint32_t i99 = std::min(n_ - 1u, static_cast<uint32_t>(0.99 * n_));
        p99 = t[i99];
        mx  = t[n_ - 1u];
    }
private:
    double   v_[kN]{};
    uint32_t n_ = 0u;
    uint32_t i_ = 0u;
};


// ============================================================================
//  PrepSlot（docs/rewrite/35 §3.3）：一帧"已经准备完、可以立刻呈现"的输入。
//
//  存在的唯一理由：**呈现侧不再读共享成员**。R0 之后 stage_prepare 与
//  stage_present 已经分开，但它们还在同一个线程里读同一批 HostCtx 字段
//  （colour.sink / up2[flip&1] / mv_seq / prep_val ...）。R1 把这些值一次性
//  落进槽，呈现侧只认槽；R3 把两段放到两个线程时，跨线程面就只剩这一个结构。
//
//  字段语义（谁写谁读）：
//    准备侧写：全部。呈现侧只读（唯一例外是 fg_pid：tag 时生成，同线程即用）。
//    sink / up_idx 的寿命由**准备侧的所有权**保证：depth-1 交接 + A/B 双 sink
//    ⇒ 呈现侧手里这一帧的 sink 不会被下一帧的 convert 覆盖（§3.4-1）。
// ============================================================================
struct PrepSlot {
    uint32_t mv_slot  = 0u;      // xm 环槽（camera / frame_meta / ui 查询用）
    uint64_t mv_seq   = 0u;      // ack 用（单调；环回绕后仍安全）
    uint32_t fg_pid   = 0u;      // XeFG present id —— tag 与 present 必须同一个值
    uint64_t prep_val = 0u;      // prep 队列 fence 值（呈现侧只做 queue->Wait）
    ID3D12Resource* sink = nullptr;   // 颜色 convert 写出的那一张（A 或 B）
    uint32_t up_idx   = 0u;      // up2[up_idx] 是本帧的 MV/Depth（= pf_up & 3）
    // ★ 2026-12-12 对齐 lock_frame：本地 MV/Depth 每槽一份 ⇒ 上一真帧的**槽号**
    //   随槽过河（当帧用 prev_slot 取 previous MV/Depth）。
    uint32_t prev_slot = 0u;
    bool     hud_ok   = false;   // 本帧真的产出了 hud.out → 才 tag HUDLESS_COLOR
    bool     ui8_ok   = false;   // ★ 2026-12-28：本帧解出了游戏 UI（RGBA8）→ XeFG uiMode=2 用
    uint32_t ui8_buf  = 0u;      // 本帧 UI 解到 ui8_tex[ui8_buf]
    bool     tag_mv   = false;
    bool     fallback_degraded = false;  // v2 miss 降级：last verified MV/Depth 保底（不强制 self-pair）   // 本帧真的上采样了 MV/Depth → 才 tag MV/DEPTH
    bool     mv_ok    = true;    // 准备侧结论：false = 缺 MV（呈现侧 ack + skip）
    // ---- R3 起的数据通道（§6.3.2 第 1/2/4 项）：让"采集侧才知道的事实"随槽过河 ----
    double   in_dt_ms = 0.0;     // 本批输入间隔（生产者时钟）；0 = 本批没有新样本
    double   batch_us = 0.0;     // 真实批间隔（§5.1 帧级 meter 网格的输入）
    double   trend_us = 0.0;     // 批间隔的低频趋势
    bool     starve1x = false;   // 本批是"MV 环饿死后的颜色直通"（菜单/加载）
    // ★ 2026-12-23：本批是 stream 的 colour-only publication（菜单/FG off）。
    //   必须随槽过河：worker 在 depth=2 下会提前 acquire 下一帧并改写 h.frame_colour_only，
    //   呈现侧若读全局值就会把 FG 批/菜单批搞混（1X 与插帧来回切 = 画面回跳）。
    bool     colour_only = false;
    // ---- v4（2026-12-10）：记录/提交搬到 worker 后，槽里要带这两个 ----
    bool     submitted = false;   // ours: record 已在 worker 完成
    uint32_t own_real  = 0u;      // ours: 本批用哪张 scratch 真帧（0/1）  // 已由 worker 记录并提交（presenter 只做 Present+ack）
    // ★ 2026-12-22（方案 A）：`MGPU_OWN_ASYNC=1` 时本批占用的异步批环槽号（-1 = legacy 路径）。
    //   worker 已在该槽完成 A+B 并提交（submitted=true）；presenter 用 present_slot 呈现它。
    int      own_slot  = -1;
    // ★ 2026-12-22（方案 A）：worker 在本批 acquire 槽失败/A 拷贝失败 → 呈现侧 ack+skip（不呈现脏槽）
    bool     own_drop  = false;
    // ★ 2026-12-22（消费端 XeLL 分时 markers）：本批的 frame_id（worker prepare 开始分配；0=未启用）
    uint32_t xell_id   = 0u;
    uint32_t bb_idx    = 0u;     // 本批要呈现的后缓冲索引（worker 记录时决定）
    // ★ 2026-12-20（切档彻底重置）：本批准备时的 layout epoch（生产端 re-layout 时 ++）。
    //   呈现侧发现 epoch 过期 ⇒ 这槽是旧档位几何准备的（旧环/旧尺寸/旧常量）→ 直接丢弃，
    //   绝不用旧档位数据去配新颜色跑 Execute。
    uint32_t epoch     = 0u;
};


struct HostCtx {
    // DXGI 交换链的 BufferCount 上限（路线 A/M1：desc 路线要能开到 8/16）。
    static constexpr uint32_t kMaxChainBuffers = 16u;
    ComPtr<ID3D12Device>              dev;
    ComPtr<ID3D12CommandQueue>        queue;
    ComPtr<ID3D12CommandAllocator>    alloc;
    ComPtr<ID3D12GraphicsCommandList> list;
    ComPtr<ID3D12Fence>               fence;
    uint64_t                          fval = 0;
    HANDLE                            ev = nullptr;
    ComPtr<ID3D12DescriptorHeap>      rtv_heap;
    uint32_t                          rtv_size = 0;
    ComPtr<IDXGISwapChain1>           swap;
    ComPtr<IDXGISwapChain3>           swap3;
    IDXGISwapChain*                   real_swap = nullptr;   // 真实链**裸指针**(不加引用,勿破坏 XeFG 独占;flip meter 探测用)
    bool                              antilag_active = false; // AntiLag2 建成功(驱动 present 对齐)
    bool                              antilag_set_init = false; // 是否已设过 enabled/maxfps(避免每帧 SetState)
    ComPtr<ID3D12Resource>            backbuf[kMaxChainBuffers];
    ComPtr<ID3D12Resource>            bar;      // UPLOAD 纹理（竖直亮条）
    D3D12_PLACED_SUBRESOURCE_FOOTPRINT bar_fp{};
    // 全部 COMMON（D3D12_RESOURCE_STATE_COMMON == 0，值初始化即为它）。
    D3D12_RESOURCE_STATES             state[kMaxChainBuffers]{};
    uint32_t    bufs = 3;
    uint32_t    bar_w = 16;
    bool        tearing_ok = false;
    PresentMode mode = PresentMode::Vsync;
    HWND        win = nullptr;
    HWND        osd = nullptr;
    // ★ 2026-12-23（启动无白屏）：覆盖窗先建但不 show；直到第一帧真内容送到 Present 前才
    //   host_show_overlay()。启动期间游戏自己的画面保持可见（不再有 1~2s 白屏/空白）。
    bool        win_shown = false;
    bool        overlay_noactivate = false;
    uint32_t    W = 0, H = 0;
    std::atomic<uint64_t> frame{0};

    // ---- P1：抓取直通（MGPU_HOST_SOURCE=game）----
    //   与 P0 的区别只在"帧从哪来"：P0 自己画测试图，P1 抓游戏窗口再 1:1 呈现。
    bool        game_mode = false;
    HWND        game = nullptr;
    ComPtr<ID3D11Device>         d11;
    ComPtr<ID3D11DeviceContext>  d11ctx;
    mgpu::fg::WgcCapture         cap;
    mgpu::fg::ColourBridge       colour;
    std::atomic<uint64_t> cap_frames{0};    // 累计抓到的帧数（输入率分母）
    std::atomic<uint64_t> n_acq{0};         // 33 诊断：acquire_next 成功次数（对比 n_pres 判是否 present 旧帧）
    std::atomic<uint64_t> idle_ticks{0};    // 没有新帧的轮次（VRR 下不 present）

    // ---- P2：XeFG（把自建链交给它，渲染/呈现都走代理链）----
    bool                     fg_on = false;
    int                      fg_k  = 1;
    mgpu::fg::XessFgBackend   fg;
    uint64_t                 fg_pid = 0;   // present_id（每回真 Present +1）
    // P2b-step1：合成 MV/Depth（零运动 + 远深度），只用来验证 k>=2 的 tag/插值链路。
    //   真 MV/Depth 要接 xm 环（P2b-step2）。
    bool                     fake_mv = false;
    ComPtr<ID3D12Resource>   mv_tex;
    ComPtr<ID3D12Resource>   dep_tex;
    ComPtr<ID3D12DescriptorHeap> uav_heap;
    // ---- 双队列（v3 形态）：prep 在 COMPUTE 队列，present 在 DIRECT 队列 ----
    //   为什么必须分开：MV/Depth 拷贝 + 联合上采样 + 颜色 convert 加起来 ~7ms，
    //   如果和 tag/Present 在同一条 list 上，Present 的耗时就被它们撑大（实测 14~17ms），
    //   之后所有"present 是否阻塞"的结论都不干净。
    ComPtr<ID3D12CommandQueue>        q_prep;
    ComPtr<ID3D12Fence>               prep_fence;
    uint64_t                          prep_val = 0;
    ComPtr<ID3D12CommandAllocator>    prep_alloc[4];
    ComPtr<ID3D12GraphicsCommandList> prep_list[4];
    uint32_t                          prep_idx = 0;
    // ★ 2026-12-22（stream 并行拆分 Phase 2）：颜色 decode 独立 COMPUTE 队列/列表/fence；
    //   q_prep（MV/DP decode）在 Signal prep_fence 前 GPU-side Wait col_fence，呈现侧仍只等 prep_fence。
    ComPtr<ID3D12CommandQueue>        q_col;
    ComPtr<ID3D12Fence>               col_fence;
    uint64_t                          col_val = 0;
    uint64_t                          col_slot_val[4]{};
    ComPtr<ID3D12CommandAllocator>    col_alloc[4];
    ComPtr<ID3D12GraphicsCommandList> col_list[4];
    uint32_t                          col_idx = 0;
    // ★ 2026-12-25（消费卡·颜色预取）：预取解码占用的 col_list 槽（-1=无）。
    //   下一批 ci 若等于它且 source 报命中 → 本批不再解码，prep 只等该槽的 col_fence。
    int                               col_pf_ci = -1;
    // ---- R2（docs/rewrite/35 §3.3/§3.4）：准备 → 呈现的**深度 1 交接** ----
    //   准备侧 fill、呈现侧 take/release。R2 仍是**单线程**（fill 后立刻 take），
    //   所以这里的互斥从来没有竞争；R3 才把 fill 侧搬到 worker，代码一行不用改。
    mgpu::runtime::Depth1Handoff<PrepSlot> pf_q{};
    uint64_t pf_dropped = 0ull;   // latest-wins 丢弃的旧批数（诊断）
    // ★ 2026-12-19 P1：节点队列棘轮延迟（PF_THREAD=1 时按 take 等待/欠载调 pf_q 深度）
    bool     pf_ratchet_on = false;
    uint32_t pf_depth_base = 1u;
    uint32_t pf_depth_max  = 3u;
    double   pf_ratch_good_since_ms = 0.0;
    uint32_t pf_ratch_up_n = 0u, pf_ratch_down_n = 0u;

    // ---- R3（§6.3.2 第 3/5/8 项）：跨线程**只剩三处**需要显式同步 ----
    //   ① fg_k / fg1x：主线程（pacing/window 换档）写、worker 读 →
    //      打包成**一个原子字**发布（低 16 位 = k，bit16 = fg1x），读端不会撕裂。
    //   ② up2 的 0/1 奇偶：worker 按批自己推进（present 只读槽里的 up_idx），
    //      不再依赖主线程的 h.flip。
    //   ③ 遥测计数：worker 写、主线程读，只用于"每秒差分/打印" → 原子即可。
    std::atomic<uint32_t> pf_pub{0u};
    uint32_t              pf_up = 0u;
    bool                  pf_thread = false;   // MGPU_PF_THREAD（默认 0）
    std::atomic<bool>     pf_quit{false};
    // ★★ 2026-12-13（exp/thread-model-v2 第 2 步）：**呈现线程**。
    //   `MGPU_PRESENT_THREAD=1` 时 stage_present 整体搬到独立线程（take/present/release），
    //   主线程只做 pacing + 消息泵 ⇒ vblank 等待不再占用批路径。
    bool                  present_thread = false;
    std::thread           present_worker;
    std::thread           pf_worker{};

    // 发布/读取 fg_k + fg1x（R3 未开时直接读 HostCtx，逐字节等价于重构前）。
    void publish_pf() {
        const uint32_t k = static_cast<uint32_t>(fg_k < 1 ? 1 : fg_k) & 0xFFFFu;
        pf_pub.store(k | (fg1x ? 0x10000u : 0u), std::memory_order_relaxed);
    }
    uint32_t pf_k() const {
        if (!pf_thread) { return static_cast<uint32_t>(fg_k < 1 ? 1 : fg_k); }
        return pf_pub.load(std::memory_order_relaxed) & 0xFFFFu;
    }
    bool pf_fg1x() const {
        // ★ 2026-12-16：fg1x 为 atomic（主线程切 1X 后 worker 立即可见，
        //   不再依赖主线程下一次 publish_pf）。
        if (fg1x.load(std::memory_order_relaxed)) { return true; }
        if (!pf_thread) { return false; }
        return (pf_pub.load(std::memory_order_relaxed) & 0x10000u) != 0u;
    }
    bool                     mv_on = false;
    // ★ 2026-12-26（85 §18）：热备分段 init —— host_init_inputs 拆成 pre（fake MV/DP + up/up2/hud，
    //   producer 无关，可在 parked 阶段预建）与 ring（ring 等待/配对/pools）。
    bool                     inputs_pre_done = false;
    bool                     inputs_up_done = false;
    bool                     inputs_up2_done = false;
    bool                     inputs_hud_done = false;
    std::recursive_mutex     ring_mu;   // ★ 动态尺寸：ring.poll_reinit(shutdown/init) 与展示侧 stage_record_own 互斥
    // ★ 2026-12-20（DLSS 档位切换伪影）：ring 重排版后旧 ring 的 local 纹理被销毁，
    //   own_presenter 缓存的 prevMvRes/prevDepthRes 会悬空/尺寸不符；置位后由呈现线程
    //   在下一批 Execute 前作废（并 self-pair 重置 XeFG 历史）。
    std::atomic<bool>        own_prev_invalid{false};
    // ★ 2026-12-20（尺寸变化 → 完整重置）：颜色/MV/Depth 尺寸变化时不仅重开 ring/资源，
    //   还要**重建 OwnPresenter（XeFG 上下文/模型）** 重置其内部 history/模型状态；
    //   由 host_maybe_reinit_ring 置位，主线程 stage_record_own 在 ring_mu 内执行重建。
    std::atomic<bool>        own_recreate{false};
    // ★ 2026-12-25（85 §9 / P2）：事件总线 EvResetLayout 的**进程内**重置握手：
    //   bus_on_reset_layout（泵线程）写 bus_reset_gen 并等 bus_reset_done==gen；
    //   主线程在 stage_present 里做 history reset 后写 done（不 exit 42、不换 worker）。
    std::atomic<uint32_t>    bus_reset_gen{0u};
    std::atomic<uint32_t>    bus_reset_done{0u};
    // ★ 2026-12-26（86 §4-1）：in-proc canvas 重建 —— 目标 canvas 尺寸随 gen 一起发布
    //   （bus_reset_gen 用 release、读端 acquire），bus_reset_ok=本次复位/重建是否成功。
    std::atomic<uint32_t>    bus_reset_w{0u};
    std::atomic<uint32_t>    bus_reset_h{0u};
    std::atomic<bool>        bus_reset_ok{false};
    std::atomic<uint32_t>    bus_canvas_rebuilds{0u};   // in-proc canvas 重建成功次数（诊断/判据）
    // ★ 2026-12-26（86 §4-1）：canvas 重建的 worker 暂停握手 ——
    //   呈现侧置 rebuild_pause；pf worker 在 worker_loop 顶部看到后写 rebuild_parked 并原地等，
    //   直到呈现侧重建完（链/sink/up/hud/presenter）并清 pause 才继续 capture/prepare。
    std::atomic<bool>        rebuild_pause{false};
    std::atomic<bool>        rebuild_parked{false};
    // ★ 2026-12-25（85 §10）：颜色帧尺寸 != canvas 时被跳过的批次数（数据化判据：应为 0 或极小）
    std::atomic<uint32_t>    colour_size_mismatch_batches{0u};
    // ★ 2026-12-20（切档彻底重置）：layout epoch —— 生产端 re-layout（MV/DP 尺寸变化）时 ++；
    //   新准备的 PrepSlot 打上当前 epoch，呈现侧丢弃陈旧 epoch 的槽；
    //   k_reset_req：让 stage_pacing 复位探针/floor（新档位重新评估 k）。
    std::atomic<uint32_t>    layout_epoch{1u};
    std::atomic<bool>        k_reset_req{false};
    uint64_t                 layout_drop_n{0ull};
    uint32_t                 colour_w = 0u;   // 上一次颜色源尺寸（WGC 源窗口；0=未知）
    uint32_t                 colour_h = 0u;
    mgpu::fg::XmConsumer     ring;
    mgpu::fg::MvDepthUpscale up;
    uint32_t                 ssw = 0, ssh = 0;   // stream（槽）尺寸
    uint32_t                 mv_slot = 0;
    uint32_t                 prev_mv_slot = 0;   // ★ 上一真帧槽号（previous MV/Depth 用）
    uint64_t                 mv_seq = 0;
    uint64_t                 mv_ack_hi = 0;
    uint64_t                 reinit_ms = 0;      // poll_reinit 节拍（生产者重排版检测）
    // ---- HUDless/UI 支撑域（v3 §27.8：UI 不参与插值）----
    mgpu::fg::HudlessReconstruct hud;
    // ★ 2026-12-28（UI 原图 RGBA8 → XeFG uiMode=2）：解码目标（W×H, R8G8B8A8_UNORM, UAV）
    //   ★ 4 格环：worker 预取 depth=2 → 单缓冲会被下一批的 decode 覆盖（copy 还没跑）⇒ UI 错帧/边缘伪影。
    Microsoft::WRL::ComPtr<ID3D12Resource> ui8_tex[4];
    mgpu::fg::HudlessLut         lut;
    // GPU 分段计时：prep（convert/decode/up2/patch）与 present（copy+tag/execute）
    mgpu::host::GpuTimer         gt_prep, gt_pres, gt_col;
    double                       gt_last_log_ms = 0.0;   // patch 的 3D LUT 颜色映射（失败即退回原始 patch）
    bool                     tag_hudless = false;
    // ---- prefetch（v3 §27.10/§27.14）：上一帧 Present 的空窗里把**下一槽**拷进 pool ----
    //   两台 pool + 两台 upscale 交替：prefetch 写的和 XeFG 正在读的不是同一份。
    bool                     prefetch_on = false;
    ComPtr<ID3D12Resource>   mv_pool[2], dep_pool[2];
    bool                     pool_busy[2] = { false, false };
    mgpu::fg::MvDepthUpscale up2[4];   // 深度 2：N / N+1 / N+2 同时在飞 ⇒ 4 格（见 35 §3.1）
    bool                     pf_valid = false;
    uint32_t                 pf_slot = 0, pf_pool = 0;
    uint64_t                 pf_seq = 0ull;   // ★ 2026-12-19：预取对应的 frame_key（精确命中校验）
    // ★ 2026-12-19 P1（copy-on-publication 预取）：独立 allocator/list，按真实新 publication
    //   在 WGC 颜色等待窗口里解码 MV/DP；用 prep_fence 顺序接在后续 prepare 之前。
    ComPtr<ID3D12CommandAllocator>    pf_alloc;
    ComPtr<ID3D12GraphicsCommandList> pf_list;
    uint64_t                 pf_fence_val = 0ull;
    // ★ 2026-12-25（消费卡加固·MV/DP 预取多槽 keyed）：
    //   单 `pf_valid/pf_up2` 只能挂 1 帧预取 —— 空窗里若接连有 2 帧就绪，第 2 帧只能等下一轮 →
    //   miss（MV/DP 解码落回 prep 关键路径，真机 k=3 观测到 `dec_up2 0.4–4ms` 的偶发抖动）。
    //   现在按 (slot, frame_key) 记最多 8 条「已解码进该槽 local」的预取项（命中任一即可），
    //   并用 2 张 pf 命令表交替提交（上一张还在 GPU 上也能继续预取下一张）。
    struct MvPfEnt { bool valid = false; uint32_t slot = 0u; uint64_t seq = 0ull; };
    MvPfEnt                  pf_set[8]{};
    uint32_t                 pf_set_i = 0u;
    uint64_t                 pf_hi = 0ull;      // 预取前沿（只向前：不重复预取更旧帧）
    ComPtr<ID3D12CommandAllocator>    pf_alloc2;
    ComPtr<ID3D12GraphicsCommandList> pf_list2;
    uint64_t                 pf_fence_val2 = 0ull;
    void pf_set_clear() {
        for (auto& e : pf_set) { e.valid = false; e.slot = 0u; e.seq = 0ull; }
        pf_set_i = 0u; pf_hi = 0ull;
        pf_valid = false; pf_up2 = false;
    }
    bool pf_set_has(uint32_t slot, uint64_t seq) const {
        for (const auto& e : pf_set) {
            if (e.valid && e.slot == slot && e.seq == seq) { return true; }
        }
        return false;
    }
    bool pf_set_take(uint32_t slot, uint64_t seq) {
        for (auto& e : pf_set) {
            if (e.valid && e.slot == slot && e.seq == seq) { e.valid = false; return true; }
        }
        return false;
    }
    void pf_set_add(uint32_t slot, uint64_t seq) {
        for (auto& e : pf_set) { if (e.valid && e.slot == slot) { e.valid = false; } }
        MvPfEnt& e = pf_set[pf_set_i & 7u];
        pf_set_i = (pf_set_i + 1u) & 7u;
        e.valid = true; e.slot = slot; e.seq = seq;
    }
    void pf_set_prune(uint64_t cur_seq) {
        for (auto& e : pf_set) { if (e.valid && e.seq < cur_seq) { e.valid = false; } }
    }
    // ★ 2026-12-23 诊断埋点：预取命中/失败原因计数（1Hz 打印，用于定位 dec+up2 不降的原因）
    uint64_t                 pf_call = 0ull;
    uint64_t                 pf_made = 0ull;
    uint64_t                 pf_hit = 0ull;
    uint64_t                 pf_miss = 0ull;
    uint64_t                 pf_inval = 0ull;
    uint64_t                 pf_nonew = 0ull;
    uint64_t                 pf_fwait = 0ull;
    uint64_t                 pf_busy = 0ull;
    uint32_t                 flip = 0;
    // 三态决策用的**输入间隔**：来自生产者时钟（frame_qpc_us 差分），不随遥测窗口重置
    mgpu::runtime::InputIntervalRing iv_in;
    double                   last_in_us = 0.0;
    // R3（§6.3.2 第 1 项）：capture 采到的"本批输入间隔"暂存在这里，由 prepare 落进
    //   PrepSlot、再由 present 写进 h.iv_in —— 这样 iv_in 只有**呈现侧**一个写者。
    double                   pf_in_dt_ms = 0.0;
    double                   meter_batch_us = 0.0;  // §5.1：真实批间隔（纯真实，不做统计/EMA；喂帧级 meter 网格）
    double                   meter_trend_us = 0.0;  // trend：真实批间隔的低频趋势(低通 α≈0.4，跟趋势滤抖动)
    // Follow（MGPU_FOLLOW=1）：测"实际显示时刻 − 我们目标"的中位残差，对重锚基做去偏(像 OptiScaler FlipMeterFollow)。
    int64_t                  mf_last_base_ns = 0;   // 上批喂给 meter 的基(SyncQPCTime)
    int64_t                  mf_last_period_ns = 0; // 上批的周期
    double                   mf_res[9]{};           // 残差环(中位用)
    uint32_t                 mf_res_n = 0;
    uint32_t                 mf_res_i = 0;
    uint64_t                 k_change_ms = 0;
    // 颜色模式：0=直通 1=HDR10 PQ 2=SDR sRGB（v3 同义；初始化时按输出 HDR 自动）
    uint32_t                 colour_mode_force = 2u;
    // ★ 2026-12-18（颜色来源双实现隔离）：由 TransportPlan.s[kStreamColour] 选定
    //   WgcColourSource / StreamColourSource；流水线只通过 IColourSource 调用。
    uint32_t                 colour_proto = 0u;       // 0=WGC / 1=stream（日志/诊断用）
    std::unique_ptr<mgpu::host::IColourSource> colour_source;
    // ★ 2026-12-19：stream packet 本帧只有颜色（菜单/FG off）：跳过 MV/DP/UI 解码与 XeFG tag。
    bool                     frame_colour_only = false;
    bool                     prev_colour_only = false;   // 上一批是否 colour-only（菜单↔FG 转换边沿）
    // ★ 2026-12-27（FG 数据有效性，89 §2 / 90）：DataHold1X 状态机（session/worker/k 不动）
    mgpu::fg::data::ConsumerDataHold       data_hold;
    mgpu::fg::data::ConsumerDataHoldConfig data_hold_cfg;
    bool                     data_hold_cfg_init = false;
    bool                     data_hold1x = false;
    uint64_t                 data_hold_log_ms = 0ull;
    // presenter/worker 侧异步信号：Execute 失败 / 输出退化（单调计数，pipeline 消费差值）
    std::atomic<uint32_t>    data_exec_fail_seq{0};
    uint32_t                 data_exec_fail_seen = 0u;
    uint64_t                 data_degen_seen = 0ull;
    // ★ 2026-12-23（菜单 quiet 窗口不冻结 / 同 WGC repeat-last-frame）：
    //   publication 真停发（开菜单 300ms / 关菜单 600ms）时用上一帧颜色重复呈现（1X real-only），
    //   保持 own presenter 的 Present/节拍不为 0；否则主线程会卡在 pf_q.take() 上（"卡一下"）。
    bool                     colour_repeat = false;
    uint64_t                 last_repeat_ms = 0ull;
    uint64_t                 last_acq_ms = 0ull;         // 上次 acquire 成功的本地 tick（repeat 判据）
    uint64_t                 last_real_pub_ms = 0ull;    // 上次拿到非 colour-only publication 的本地 tick
    bool                     fg_off_seen = false;        // 诊断：已进入 FG off 退出流程
    // 带夹紧（opt-in）：默认关，对齐 v3 的 k_decide + frame_render_ms 封顶行为
    bool                     k_band_clamp = false;
    bool                     focus_game = false;
    uint64_t                 focus_ms = 0;
    bool                     input_diag = false;
    uint64_t                 diag_ms = 0;
    uint32_t                 game_pid = 0;
    uint64_t                 last_pres_ms = 0;   // 最近一次成功 Present 的时刻
    std::atomic<uint64_t>    n_drain_fail{0};   // WGC 没新颜色帧
    std::atomic<uint64_t>    n_ring_starve{0};  // xm 环没新槽（MV/Depth）
    std::atomic<uint64_t>    n_mv_fail{0};      // 槽在但 MV 拷贝失败
    // ★ 2026-12-11：颜色的 marker 身份（frame_id + qpc_ms）。用它把**颜色**与
    //   **MV/Depth 槽**精确配对；没有它只能按时间凑，颜色与 MV 差 1–2 帧
    //   ⇒ 插值用错位 MV ⇒ 重影/错位/迟滞（真机确认，三次复现）。
    // ★ 2026-12-16：延迟诊断（ms）— cap: marker 时间→WGC 拿到颜色；pres: marker 时间→真帧 Present 返回
    uint64_t lat_cap_sum_ms = 0ull; uint32_t lat_cap_n = 0u; uint32_t lat_cap_max = 0u;
    // ★ 延迟深挖：marker(PresentStart) → WGC 帧到达 capture lane（arrival），与 lat_cap（worker 取走）分开
    uint64_t lat_arr_sum_ms = 0ull; uint32_t lat_arr_n = 0u; uint32_t lat_arr_max = 0u;
    uint64_t lat_pres_sum_ms = 0ull; uint32_t lat_pres_n = 0u; uint32_t lat_pres_max = 0u;
    // ★ 2026-12-19 验证实验：最近 1Hz 窗口真实输出帧率（仅 out_meas≈120 的稳定段采样）
    std::atomic<float> out_meas_last{0.0f};
    uint32_t cap_fid       = 0u;      // 最近一次 drain 到的颜色的 frame_id（0 = 无 marker）
    uint64_t cap_qpc_ms    = 0ull;    // 同一帧的 marker 毫秒时间
    uint64_t pair_last_seq = 0ull;    // 上一次配对成功的 publication key
    uint64_t present_seq_n = 0ull;    // "呈现过"的单调计数（只喂生产端的 ack 新鲜度）
    uint32_t pair_last_fid = 0u;      // 上一次消费的颜色 frame_id（判重复交付）
    // ★ 2026-12-15（drainfail 修复）：时间戳配对 dup 分支 / 重复守卫里 drain 到了新颜色，
    //   但本迭代走了 Skip（没走到主路径）时置位；下一迭代主路径直接消费这份颜色，
    //   不再重复 drain_game（否则 3×Sleep(1) 重试 + drainfail++）。
    bool     col_pre_drained = false;
    std::atomic<uint64_t> n_pair_hit{0};   // marker 精确配对命中（1 Hz 打印）
    std::atomic<uint64_t> n_pair_miss{0};  // 配不上 → 退回 acquire_next
    std::atomic<uint64_t> n_pair_dup{0};   // WGC 重复交付（已丢弃，不 Present）
    // ★ 2026-12-16：严格配对质量——fallback(未配对却 acquire_next) / 序号跳变 gap / 连续 seq1
    std::atomic<uint64_t> n_pair_fallback{0};
    std::atomic<uint64_t> n_pair_gap{0};
    std::atomic<uint64_t> n_pair_seq1{0};
    // ★ 2026-12-13：**时空码配对率**（会话级累计，要求 ≥99.8%）。
    //   口径：hit / (hit + miss)。dup 是"同一颜色被重复交付"，不算失败。
    //   时空码仍是**首选**配对手段（比 seq 更正确）；seq 只在 marker 缺失时兜底。
    std::atomic<uint64_t> n_pair_hit_total{0};
    std::atomic<uint64_t> n_pair_miss_total{0};
    // ★ 2026-12-13（51 §7）：**陈旧颜色**（WGC 重复交付的旧帧，其 publication 已滚出环）
    //   不是配对失败——没有候选可配。单独计数，不计入配对率分母。
    std::atomic<uint64_t> n_pair_stale{0};
    // ★ 2026-12-13：**还没发布**（cap_fid 比环里最新的还新）——正常等待，下一拍就能配上。
    std::atomic<uint64_t> n_pair_notyet{0};
    bool pair_on = true;                   // MGPU_PAIR=0 关掉（回到 acquire_next 的 FIFO）
    // ★ 2026-12-16（配对协议版本化）：消费者选定的配对协议（v1/v2）+ 运行态。
    uint32_t pair_proto_id       = 1u;    // mgpu_pair_proto::kPairProtoV1 / V2
    uint32_t pair_proto_flags    = 0u;
    mgpu_pair_proto::PairProtocolSpec pair_spec{};   // 消费者有效 PairProtocolSpec
    const mgpu_pair_proto::IPairProtocol* pair_proto = nullptr;   // 选定的实现（v1/v2）
    uint32_t pair_last_seq12     = 0u;    // 上一次成功配对的 marker seq12
    bool     pair_last_was_exact = false; // v2 重复判定：上次是否精确命中
    uint64_t pair_watermark_key  = 0ull;  // 消费者水位（同步写入 XmControl）
    std::atomic<uint64_t> n_pair_reanchor{0};   // v2 miss 重锚次数
    std::atomic<uint64_t> n_pair_miss_v2{0};    // v2 miss（不等待，丢弃并等待下一帧 WGC）
    int      pair_last_good_slot = -1;    // v2 最后一个验证成功的 MV/Depth 槽
    uint64_t pair_last_good_seq  = 0ull;
    bool     cur_fallback_degraded = false;  // 本批是 v2 miss 降级（last slot）
    std::atomic<uint64_t> n_pair_degraded{0}; // v2 miss 保底次数
    mgpu::host::OfFallback of_fb;          // 惰性初始化（仅 v2 miss 兔底路径使用）
    std::atomic<uint64_t> n_of_fb_ok{0};
    std::atomic<uint64_t> n_of_fb_fail{0};
    // ★ 颜色桥还没出第一帧时 present 拿到的槽 sink 为空（MV/acquire 先到）：
    // ★ v4（2026-12-10）：worker 记录下一批时要知道"上一批已经呈现了哪个后缓冲"
    //   （此刻 GetCurrentBackBufferIndex() 还没前进）。深度 1 交接 ⇒ 该值确定。
    std::atomic<uint32_t> bb_last{0u};
    std::atomic<bool>     bb_have{false};

    //   这是**瞬态**，丢批重试；连续太多次才判真失败（见 host_present_win.cpp）。
    uint32_t                 n_sink_null = 0u;
    // ---- credit（与 v3/v1 同一协议：DfSync.df_presented_seq + kDfAckEvent）----
    bool                     credit_on = false;
    HANDLE                   ev_ack = nullptr;
    // UI 支撑域是码流时的解码目标（v3 §27.9）
    ComPtr<ID3D12Resource>   ui_local;
    // ---- 三态控制（1X / MEASURE / RUN）：k 由 producer 的 w 决定 ----
    //   MGPU_HOST_FG_K>0 = 固定档（跳过三态，用于 84/85 这类定向实验）
    //   MGPU_HOST_FG_K 未设/0 = 自动：1X -> MEASURE(≥1.2s, 采 w) -> RUN(k=k_decide(w))
    //   ★ 不发布 pace：VRR 下 producer 必须自由跑（D 跟随它）；pace 只在固定刷新回退时用。
    bool     k_auto  = true;
    // ---- 块 34：FSR-lane 专线（docs/rewrite/34_FSR_LANE_REGULATOR.md）------
    //   H 固定（sess_cap_hz）→ cap = H/k 派生 → k 由 k_gear_sw 做窗口级搜索；
    //   T 固定 = 1/H（cap 绑定时），断掉"输出速率 ↔ 输入速率"的 credit 反馈环。
    mgpu::runtime::FsrGear fsr_gear{};
    bool     fsr_configured = false;     // 首次进入时按 H/kmax 配一次
    bool     fsr_path       = false;     // 本拍是否走 FSR 专线（lane==1 && env 开）
    bool     fsr_auto_ok    = false;     // ★ 自动档不跑专线（那里没有 MV/Depth acquire）
    double   fsr_log_ms     = 0.0;
    bool     fsm_1x  = false;
    std::atomic<bool> fg1x{false};   // 固定档下因 fg_enabled==0(菜单)临时关 FG 的状态位
    // ★ 47：1X **不改 interp**（改 count = 重建 XeFG 资源 ⇒ 开菜单冻 4–6 s / 卡死）。
    //   `fg1x_k` 记住进入 1X 时库的 count 对应的 k，退出时只在 k 真的变了才恢复 interp。
    int      fg1x_k  = 1;
    uint64_t fg1x_t0_ms = 0;           // ★ 82：进入 1X 的时刻（GetTickCount64；测 starve/1X 时长）
    uint32_t n_1x_enter = 0;           // 进入 1X 次数（诊断：菜单开关频率）
    uint32_t n_1x_interp_restore = 0;  // 退出 1X 时**真的**改了 interp 的次数（应≈0）
    bool     fg_prelimit = false; // ★ 预限帧门：先把输入限到目标(FG仍关/1X)，settle 后再开 FG
    uint64_t prelimit_ms = 0;      // 进入预限帧的时刻（超时兜底）
    int      fg_target_k = 1;      // 预限帧期间的目标档（fg_k 此时=1，settle 后 fg_k=目标）
    bool     mv_starve1x = false; // 生产者停发(MV 环饿)时的"颜色直通"状态(菜单/加载)
    uint32_t mv_starve_run = 0;   // 连续 acquire 失败计数(达到阈值才切 1X，避免瞬时抖动)
    // ★ 2026-12-15：starve 阈值改用**时长**（原 60 次循环只有 ~2ms，瞬时抖动也会切 1X 颜色 → 回放旧帧）
    uint64_t mv_starve_t0_ms = 0;
    // ★ 2026-12-15：槽 fence 未就绪（生产端 copy 队列瞬时落后）先 Skip 重试，不立刻切 1X 颜色
    uint32_t sf_retry_run = 0;
    uint32_t pair_wait_run = 0;   // ★ 2026-12-16 marker 配对等对应槽发布的重试计数
    // ★★ 2026-12-14：等"下一个 publication"的连续空转计数。
    //   生产者停发（菜单/暂停/切场景/DLSS-FG 被关）时 published 永不前进；
    //   原来无条件 Skip ⇒ worker 不填队列 ⇒ 主线程阻塞在 take() ⇒ 覆盖层冻在
    //   最后一帧（把游戏菜单整块挡住）= 真机"开菜单画面卡死"。超阈值切颜色直通。
    uint32_t pub_stall_run = 0;
    // ★ 2026-12-16：pub stall 阈值改用**时长**（原 60 次 × Sleep(1) 在默认 15.6ms
    //   定时器粒度下 ≈0.94–1.1s ⇒ 真机开暂停菜单主线程卡在 pf_q.take() 1.1s）。
    uint64_t pub_stall_t0_ms = 0;
    bool     pace_pub = false;
    mgpu::fg::ConsumerControl ctl{};
    mgpu::fg::ConsumerSession csess{};   // 33：会话生命周期（Searching/Handshaking/ConnectedRun）
    uint64_t sess_ms = 0;                // 会话心跳/handshake 节流（ms）
    uint32_t sess_cap_hz = 0;            // 33：会话输出上限（握手基线；setup 算好）
    uint32_t sess_refresh_hz = 120;      // 33：会话标称刷新率
    bool     sess_ready = false;         // 33：已 ConnectedRun（允许启动模式 FSM）
    mgpu::fg::SessionRegistry sreg;      // 33 §7：单 worker 成员表（影子跑通，sweep 只读）
    uint32_t sess_member = 1u;           // sreg 里该渲染 worker 的成员 id
    uint64_t sreg_mm_ms  = 0;            // 影子/真值不一致的限速日志
    mgpu::DfSync* sync = nullptr;
    // ★★ 2026-12-14（传输计划）：消费者决定"每条流用什么协议/参数"，握手时下发；
    //   生产者只按计划创建资源，消费者断开后析构。
    mgpu::fg::xm::TransportPlan tp_plan{};
    uint64_t tp_plan_gen = 0;      // 0 = 还没发布
    bool     tp_plan_logged = false;
    uint64_t ctl_ms = 0;
    uint64_t meas_start_ms = 0;
    double   w_s[4]{};
    uint32_t w_n = 0;
    // ---- P29：XeFG 批内节奏接管（docs/rewrite/29）。VRR 宿主用 d_ms(批预算) 作 sourcePeriodNs。 ----
    int pacing_mode = 0;                          // MGPU_XEFG_PACING: 0=off 1=observe 2=takeover
    bool pacing_live = false;
    bool pacing_meter = false;                    // DPL-Pacer（MGPU_XEFG_PACING_METER=1）
    bool frame_meter  = false;                    // 帧级 meter（MGPU_FRAME_METER=1，QPC vblank 对齐）
    bool buf_clock    = false;                    // 抖动缓冲时钟（MGPU_METER_GRID=buf，见 flip_buffer_clock.h）
    // ---- v4 V0（docs/rewrite/37 §3）：两个"贴着面板翻转走"的机制显式化 ----
    bool flip_anchor  = false;   // 每批锚到 SyncRefreshCount（MGPU_FLIP_ANCHOR=1 回退）
    bool vrr_drive    = false;   // VrrPolicy 驱动呈现模式（MGPU_VRR_POLICY_DRIVE=1 回退）
    // ---- v4 V1（39 §2）：名义 vblank 锁相的 pacer（唯一的节拍源）----
    bool     pacer_on       = true;    // MGPU_PACER（默认 1；=0 回退"提交完立刻下一轮"）
    bool     pacer_waitable = true;    // MGPU_PACER_WAITABLE（链带 waitable 时才真的用）
    double   panel_hz       = 120.0;   // 名义刷新 C（节拍源；H = C）
    mgpu::runtime::VblankPll vpll{};   // 相位/漂移（纯核，ctest 覆盖）
    HANDLE   vblank_waitable = nullptr;   // IDXGISwapChain2::GetFrameLatencyWaitableObject()
    uint64_t pacer_late     = 0ull;    // 累计**滑格**数（= 丢 vblank 的代理指标）
    uint64_t pacer_waits    = 0ull;    // 累计"等到网格"的次数（诊断）
    uint32_t pacer_k        = 0u;      // 网格周期当前对应的 k（0 = 还没设）
    uint32_t pacer_miss     = 0u;      // GetFrameStatistics 连续失败次数（>10 才退到自由跑网格）
    // ---- v4 V2（39 §2）：vsync 带 k 环（k·in ∈ [0.92C, C]）----
    bool     k_band_on      = true;    // MGPU_K_BAND_VSYNC（默认 1；=0 回退 k_gear_sw）
    mgpu::runtime::VsyncBand k_band{}; // 纯核，ctest 覆盖
    bool     band_1x_prev   = false;   // 上一拍的 1X 态（检测 1X->FG 边沿 -> reanchor）
    bool flip_queue   = false;                    // flip queue（MGPU_FLIP_QUEUE=1，GPU 侧闸门，见 flip_queue.h）
    // ★ 2026-12-11 S2：**自持呈现**（MGPU_PRESENT_OWNER=ours）。
    //   非空 ⇒ 链归我们、XeFG 只做插值（内部 Execute），呈现由 own_presenter 按 k 帧逐格投递。
    void* own_presenter = nullptr;                // mgpu::host::OwnPresenter*（不透明，避免头文件耦合）
    bool  own_mode    = false;                    // MGPU_PRESENT_OWNER=ours
    uint32_t own_batch = 0u;
    // ours: 专用的 sink→scratch copy list（只等这次提交，不等 Execute）
    ComPtr<ID3D12CommandAllocator>    own_cp_alloc;
    ComPtr<ID3D12GraphicsCommandList> own_cp_list;                      // ours: 批次计数（决定 realIdx 奇偶）
    // ★ L4（2026-12-11，对齐 lock_frame 的 --input-copy-queue / --prefetch-inputs）：
    //   sink→realTex / hud→hudTex 两张 scratch 拷贝搬到 **COPY 队列**（DMA 引擎），
    //   3D 队列只在 B 段排一个 GPU 侧 Wait。这样 worker 里那次"CPU 等 copy 完成"消失
    //   （41 §2 的 W6 同步点），且 3D 引擎不再为 2×33MB 拷贝让路。
    //   状态用 COMMON + fence 排序（不记录 barrier）——与 lock_frame 的输入拷贝同构。
    //   `MGPU_OWN_COPY_Q=0` 回退到旧的 direct-queue + CPU 等待路径。
    bool     own_copy_q = true;
    ComPtr<ID3D12CommandQueue>        q_copy;
    ComPtr<ID3D12Fence>               copy_fence;
    uint64_t                          copy_val = 0ull;         // 已 signal 的 copy 值
    uint64_t                          copy_val_pending = 0ull; // B 段要等的那一个
    ComPtr<ID3D12CommandAllocator>    cp_alloc[4];
    ComPtr<ID3D12GraphicsCommandList> cp_list[4];
    uint32_t                          cp_ring = 0u;
    uint64_t                          fval_prev_b = 0ull;      // B 段上一次 signal 的 h.fval
    // ★ L5：预取已经把"下一槽"的 MV/Depth 解码（+上采样）到 up2 的**另一格**
    bool                              pf_up2 = false;
    // S2 诊断：presenter 等 worker 交接的时间（判定 worker 是否饿成为瓶颈）
    double   sum_take = 0.0;
    double   max_take = 0.0;
    uint32_t n_take   = 0u;
    // ours: worker 分段计时（判定 hudless 重建是否在关键路径）
    double   sum_hud_ms = 0.0;  uint32_t n_hud = 0u;
    double   sum_up_ms  = 0.0;  uint32_t n_up  = 0u;
    double   sum_col_ms = 0.0;  uint32_t n_col = 0u;
    // ★ 2026-12-11：**抬 native 链深**与**装 GPU 闸门**是两个语义，必须分开。
    //   `preferred_outputs`（NativeBuffersScope）只要求"我们要 k_max 张输出"，
    //   与到底用哪个闸门（flip queue / flip meter）无关。
    //   混在一起的后果：为了关掉双门控而设 `MGPU_FLIP_QUEUE=0`，链深会一起退回
    //   默认 3，k≥3 的整批直接被 small_chain 拒。
    bool deepen_chain = false;                    // 请求链深 buffers..16（= flip_queue || flip meter）
    bool upstream_pacing = false;                 // 路线 A/M2：上游 sdk_pacing 已接管（Install+Register）
    bool cap_from_vsync  = false;                 // 路线 A/M4：用实测刷新校准 cap（MGPU_CAP_FROM_VSYNC=1）
    bool cap_from_vsync_done = false;             // 只校准一次（且只在 RUN 之前）
    bool latency_proven  = false;                 // MGPU_LATENCY_PROVEN=1：把我们的 sleep 点声明为 proven
    // 路线 A / S0：关键路径分段累计（每秒窗口汇总后清零）
    double   loop_prev_p0 = 0.0;
    double   loop_sum_period = 0.0, loop_sum_prep = 0.0, loop_sum_submit = 0.0, loop_sum_present = 0.0;
    // ★ 2026-12-10：把 other 拆成"等下一帧的空转(idle)"与"真活(work)"。
    //   实测 other≈14~17ms，若绝大部分是 Sleep(1) 轮询 → 消费者不是 CPU 瓶颈，
    //   抖动来自"批到达时刻"本身（输入抖动 × k 放大），优化方向就完全不同。
    double   loop_sum_idle = 0.0;
    uint32_t loop_idle_n = 0u;
    // ★ 2026-12-10：再把 other 拆三段，定位限速方
    double   loop_sum_alloc = 0.0;   // 等 allocator 可复用（= 等两批前的 GPU 完成）
    double   loop_sum_stats = 0.0;   // GetFrameStatistics（DWM proxy 上可能很慢）
    double   loop_sum_drain = 0.0;   // WGC drain_game

    uint32_t loop_n = 0;
    // ★ 路线 A / S2：**双缓冲 allocator/list** —— 只等"两批之前"那次提交，
    //   把"等上一批 GPU 完成"（真机 S0 实测 `other`≈23~27ms）从关键路径上拿掉。
    //   `MGPU_PREP_AHEAD=0` 回退到单缓冲（旧的串行行为）。
    ComPtr<ID3D12CommandAllocator>    alloc2;
    ComPtr<ID3D12GraphicsCommandList> list2;
    uint64_t  fval_slot[2] = {0ull, 0ull};   // 每个槽位最近一次提交的 fence 值
    uint32_t  alloc_slot  = 0u;
    bool      prep_ahead  = true;
    uint32_t  k_over_n    = 0u;   // S3：连续 over-supply 窗口数（k 预算守卫）
    mgpu::runtime::PacingGovernor pacer_gov{};
    uint64_t p29_drain_prev = 0;                  // 上窗口 n_drain_fail（判 WGC 是否被饿）
    uint64_t p29_starve_prev = 0;                 // 上窗口 n_ring_starve（判 MV 环是否被饿）
    std::FILE* p29csv = nullptr;                  // P29 结构化 CSV（每窗口一行，离线分析）
};

//  R0：主循环五段（docs/rewrite/35_PROBE_POLICY_AND_PRESENTER §6.3 / §6.4）
//
//  **纯搬家 + 命名**：同一 TU、同一线程，调用顺序与拆分前逐行一致。
//  纪律（§6.2）：不改任何逻辑、不改任何 env 语义、不改任何日志字段。
//
//    stage_pacing   重排版探测 + 三态机/gear/pace 发布 + 会话心跳 + 输入诊断
//    stage_capture  窗口重采纳 + xm 环 acquire + drain_game + 测试图节拍
//    stage_prepare  双槽 allocator 复用等待 + prep 提交（convert/MV/HUDless）
//    stage_present  后缓冲 list + tag + 提交 + 翻转统计/网格锚 + Present + ack
//    stage_window   每秒遥测（打印/jsonl/OSD/loop 分解/k 预算守卫/P29）
//
//  控制流：原循环体的 `continue` → StageResult::Skip；`quit = true; break;` →
//  StageResult::Quit（**每个 break 前都紧跟着 quit = true**，已逐条核对）。
// ============================================================================
enum class StageResult : uint8_t { Ok = 0, Skip, Quit };

// 一次 segment 的可变状态：原来都是 main 的局部量，引用进来以保持"零行为差异"。
//   所有权（§3.2）：本结构只被主线程访问；R3 起 stage_capture/prepare 整体搬到
//   worker，它们用到的成员仍只有这一份（跨线程只走 PrepSlot，见 §3.3）。
struct LoopState {
    HostCtx&  h;
    VrrConfig& vcfg;
    VrrPolicy& policy;
    std::FILE* jf = nullptr;
    bool trace_on = false;
    bool no_bar = false;
    int  env_present = 0;
    const wchar_t* game_exe = nullptr;   // capture 窗口重采纳用（main 里由 env 决定，循环内不变）
    DurationRing&          dur;
    InputIntervalRing&     iv;
    DXGI_FRAME_STATISTICS& fs_prev;
    bool&     have_fs;
    uint32_t& n_pres;
    uint32_t& n_fail;
    uint32_t& fail_streak;
    uint64_t& cap_prev;
    uint64_t& acq_prev;
    uint32_t& fg_pres_prev;
    double&   last_present;
    double&   last_win;
    double&   next;
    double    rate = 0.0;
    double    period = 0.0;
    // S0 关键路径分解：prepare 记、present 用（原来也是同一作用域的两个局部量）
    double    t_prep0 = 0.0;
    double    t_prep1 = 0.0;
    // 自动 k 换档稳定守卫（升降迟滞 + 连续稳定 tick + 最小换档间隔）
    mgpu::fg::KSwitchGuard k_guard{};
    bool      k_guard_ready = false;
};


struct HostInitParams {
    // ---- 速率/时长 ----
    VrrConfig vcfg{};
    bool      force_off = false;
    int       secs      = 5;
    int       game_secs = 30;
    int       rates[12]{};
    int       nrates    = 0;
    // ---- 开关（全部来自 env，语义不变）----
    bool host_osd  = false;
    bool latency1  = false;
    bool want_fg   = false;
    bool no_bar    = false;
    bool trace_on  = false;
    bool want_game = false;
    // ★ v4 V0（docs/rewrite/37 §3）：默认 1 = Vsync（Present(1,0)）；
    //   `MGPU_VRR_PRESENT=auto|0` 回退到 96e 的策略判定。
    int  env_present = 1;
    // ---- 游戏窗口（exe 名转宽字符；未设时用默认）----
    wchar_t        game_exe_buf[128]{};
    bool           game_exe_custom = false;
    const wchar_t* exe() const {
        return game_exe_custom ? game_exe_buf : L"Cyberpunk2077.exe";
    }
    // ---- JSONL 遥测 ----
    std::FILE* jf = nullptr;
    // ---- v4 V0：把 VRR 的结构性依赖显式化，默认按"非 VRR"走 ----
    bool v4_h_eq_c   = true;   // H = C（去掉 C·(1-C/3600) 的 3.3% 余量）
    bool flip_anchor = false;  // 网格锚到面板翻转（VRR 机制）→ 默认关
    bool vrr_drive   = false;  // VrrPolicy 是否驱动呈现模式切换 → 默认不驱动
};

// 跨段的初始化产物（原来是 main 里散落的局部量）。
struct HostSetup {
    MONITORINFO           mi{};
    int                   mw = 0, mh = 0;
    ComPtr<IDXGIFactory4> factory;
    ComPtr<IDXGIAdapter1> pick;
    ComPtr<IDXGIOutput>   out;
    DXGI_SWAP_CHAIN_DESC1 scd{};
    // ---- 覆盖窗/输入模式（overlay 段设、capture 段用）----
    int  ct_mode       = 0;
    bool click_through = false;
    bool layered_ct    = false;
};

// ---- 输入转发：WndProc（util）与 capture 段共享的少量状态 ----
//   只在这一处定义（host_util_win.cpp）；其它 TU 用 extern 声明。
namespace fwd {
extern HWND  target;      // 游戏窗口
extern int   src_w, src_h;  // VRR 窗口客户区
extern int   dst_w, dst_h;  // 游戏客户区
extern bool  on;
extern bool  passthrough;   // 穿透模式（不转发，游戏前台）
extern bool  hit_transparent;  // CLICK_THROUGH=2：非分层 + HTTRANSPARENT
extern long  count;             // 已转发事件数（诊断用）
}  // namespace fwd

// ---- 入口 profile：两个 exe 只差这一处 ----
enum class HostProfile : uint32_t { Legacy = 0u, V4 = 1u };

struct HostRunDesc {
    HostProfile profile = HostProfile::V4;
    const char* exe = "mgpu_consumer_v4";
};

// legacy 把 v4 的开关在"用户没显式设"时关掉（复现 96e）；v4 什么都不做。
void host_apply_profile(const HostRunDesc& desc);

// main() 的全部内容：参数 → host_init_* → 策略 → 循环骨架 → 收尾。
int host_run(const HostRunDesc& desc);
// ★ 2026-12-23（FG 态开关 consumer 架构）：带 supervisor 的入口。
//   game 源（MGPU_HOST_SOURCE=game）默认由父进程守护：子进程在"游戏脱离 FG 态"时
//   以 exit code 43 退出；父进程等 DfSync.fg_enabled 回到 1 后重新拉起一个全新子进程
//   （42 = 切档重排同前）。MGPU_FG_SUPERVISE=0 关闭（退回直接 host_run）。
int host_supervise_run(const HostRunDesc& desc);
// 读取 DfSync 的 FG 门控：1=on / 0=off / -1=未知（无 producer / 老 producer）
int  host_fg_gate_state();
bool host_env_game_source();
// ★ 2026-12-23（76 顶层结构）：FgLink/epoch 握手（ConsumerSupervisor ↔ ConsumerWorker ↔ Producer）
//   worker 的 epoch 来自 env MGPU_FG_WORKER_EPOCH（0 = 非 worker/旧路径不过滤）。
uint32_t host_worker_epoch();
void     host_fg_link_hello();                   // worker HELLO：写 worker_epoch/state/pid
void     host_fg_link_ready(uint32_t epoch);     // worker READY：写 worker_ready_epoch
void     host_fg_link_exiting();                 // worker 退出前写状态
// ★ 2026-12-25（docs/rewrite/84 §20）：事件总线（MGPU_FG_BUS=1）worker 侧接口。
bool     host_bus_worker_on();                   // 本进程是否是 bus worker（MGPU_FG_BUS_WLINK 存在）
bool     host_bus_paused();                      // 收到 EvStreamPause（1X 保活，不退出）
void     host_bus_pump();                        // 泵 FgWorker（主循环 / stage_pacing 入口调）
// ★ 2026-12-26（85 §15 / P3 增强）：W 真上屏信号 / 是否已 Active（standby 未 Active 前不碰 ring/呈现）。
void     host_bus_notify_presented();
bool     host_bus_active();
bool     host_fg_link_active();                  // FgLink 有效（新架构生效）
bool     host_fg_link_governor_alive();          // FgGovernor（游戏/harness 进程）仍在
bool     host_fg_link_fg_on();                   // game_fg==1 && governor 活着（不含 user_enabled；调用方自行与 user_enabled 合取）
bool     host_fg_link_epoch_stable(uint32_t e);  // ★ 2026-12-24：双读校验 req==game_epoch==e && fg_on && user_enabled
bool     host_fg_link_reap_dead_governor();      // ★ 2026-12-24（P2）：游戏崩溃残留清理（仅 supervisor/console）
bool     host_supervisor_lock_acquire();         // ★ 2026-12-24（P1-7）：ConsumerSupervisor 单实例锁
void     host_sync_fg_from_link(HostCtx& h);     // ★ 2026-12-24（P0-3）：DfSync.fg_* 以 FgLink 为权威同步
void     host_request_exit(int code);            // ★ 2026-12-24（P1-11）：worker 优雅退出请求（替代 TerminateProcess）
bool     host_exit_requested();
int      host_exit_code();
uint32_t host_fg_link_game_pid();                // FgGovernor/游戏进程 pid（0=无 FgLink/未登记）
uint32_t host_fg_link_game_epoch();
uint32_t host_fg_link_req_epoch();
uint32_t host_fg_link_active_epoch();
void     host_fg_link_set_active_epoch(uint32_t e, uint32_t worker_pid, uint32_t sup_state);
void     host_fg_link_set_sup_state(uint32_t st, uint32_t worker_pid);
void     host_fg_link_clear_worker();            // worker 退出：清 worker_epoch/ready/pid
bool     host_fg_link_user_enabled();
void     host_fg_link_set_user_enabled(bool on);
// 覆盖窗延迟显示（到第一帧内容就绪时才 show；见 HostCtx.win_shown）
void host_show_overlay(HostCtx& h);

// ---- 跨文件函数声明（由定义行原样生成，别手改）----
double now_ms();
uint64_t qpc_us();
int env_int(const char* n, int d);
void pace_until(double target_ms);
int64_t qpc_ns_now();
void pace_until_ns(int64_t target_ns);
LRESULT CALLBACK WndProc(HWND hw, UINT msg, WPARAM wp, LPARAM lp);
HWND create_osd_window();
int parse_rates(int (&rates)[12]);
double dwm_comp_period_ms();
void host_session_tick(HostCtx& h);
// ★ 2026-12-19：检测生产者重排版（MV/DP 动态尺寸）并在需要时重开 ring 映射/更新 ssw/ssh。
void host_maybe_reinit_ring(HostCtx& h);
// ★★ 2026-12-14：把消费者的 TransportPlan 发给生产者（幂等；握手/初始化等待循环都会调）。
void host_publish_plan(HostCtx& h);
bool submit_and_wait(HostCtx& h);
HWND find_game_window(const wchar_t* exe);
HWND find_game_window_for_pid(uint32_t pid);     // ★ 2026-12-24：按 FgGovernor 的 game_pid 绑定窗口
bool tag_backbuffer_rect(mgpu::fg::XessFgBackend& fg, uint32_t pid,
                         uint32_t base_x, uint32_t base_y, uint32_t w, uint32_t h);
bool drain_game(HostCtx& h, uint32_t max_frames = 4u);
// ↓ 这两个是多行签名的定义（头文件里的声明由脚本按"单行定义"生成，故手工补上）
bool tag_res(mgpu::fg::XessFgBackend& fg, ID3D12CommandList* list, uint32_t pid,
             ID3D12Resource* res, xefg_swapchain_resource_type_t type);
bool decode_codec_slot(HostCtx& h, ID3D12GraphicsCommandList* cl, ID3D12Resource* buf,
                       ID3D12Resource* dst, uint32_t dw, uint32_t dh);
void barrier_to(HostCtx& h, uint32_t idx, D3D12_RESOURCE_STATES after);
void ack_advance(HostCtx& h, uint64_t seq);
void pacer_set_k(HostCtx& h, uint32_t k);
void pacer_observe(HostCtx& h);
void pacer_wait(HostCtx& h);
void pacer_advance(HostCtx& h);
void print_removed_reason(HostCtx& h, const char* where);
void enable_debug_layer();

// ★★ 2026-12-13（**异常感知：主循环看门狗**）：
//   主循环每轮 `++host_tick()`。后台线程发现 1.5 s 没有推进就打印
//   "卡在哪一步 + 设备是否已移除 + DRED 面包屑"。用于抓"进程不报错、就是不动"的现场。
extern volatile LONG g_host_tick;
extern const char* volatile g_host_stage;
inline void host_tick() { ++g_host_tick; }
inline void host_stage(const char* s) { g_host_stage = s; }
void host_watchdog_start(ID3D12Device* dev);
void dump_d3d12_messages(ID3D12Device* dev, const char* why);
void stage_pacing(LoopState& lc);
StageResult stage_capture(LoopState& lc);
StageResult stage_prepare(LoopState& lc);
StageResult stage_present(LoopState& lc);
StageResult stage_record_submit(LoopState& lc, PrepSlot& sl);   // v4: worker 侧记录+提交
// ★ S2（2026-12-11）：自持呈现模式的"记录"—— 只做 colour sink→scratch + 内部 Execute，
//   **完全不碰链的后缓冲**，因此可以安全地跑在 worker 里（presenter 只剩 copy+Present）。
// `do_exec` = false：只做 A 段（sink→realTex 拷贝，worker）；true：只做 B 段（XeFG Execute，**presenter**）
// ★ 2026-12-22（lat2 延迟实验）：`MGPU_OWN_EXEC_WORKER=1` 时 B 段（Execute）也搬到 worker
//   （在 A 段之后立刻提交），这样批 N 的 4 帧在展示时 GPU 已经在跑批 N+1 的 Execute；
//   配合 `MGPU_OWN_MAXLAT=1/2` 才能把 own presenter 的 Present→flip 队列深度（~3 帧 ≈ 30ms）降下来。
//   pf 深度在开启时被强制为 1（outs 只有 2 个 parity，Execute(N+2) 会与 present(N) 的 outs 同 parity 冲突）。
inline bool own_exec_worker_on() {
    static const bool v = [] {
        const char* e = std::getenv("MGPU_OWN_EXEC_WORKER");
        return (e != nullptr) && (e[0] == '1');
    }();
    return v;
}
// ★★ 2026-12-22（方案 A，docs/rewrite/71 §3）：消费端异步 prep/exec 批环（默认关，A/B）。
//   `MGPU_OWN_ASYNC=1` 且在 OwnPresenter 创建时成功建环（own_presenter_async_on）才生效。
inline bool own_async_on() {
    static const bool v = [] {
        const char* e = std::getenv("MGPU_OWN_ASYNC");
        return (e != nullptr) && (e[0] == '1');
    }();
    return v;
}
// 统一谓词：异步批环是否真的生效（env + 环已建 + COPY 队列可用）。pipeline/present 必须一致。
inline bool own_async_ready(const HostCtx& h) {
    return own_async_on() && h.own_mode && h.own_presenter != nullptr &&
           h.own_copy_q && h.q_copy != nullptr && h.copy_fence != nullptr;
}
StageResult stage_record_own(LoopState& lc, PrepSlot& sl, bool do_exec = true);
// ★ 2026-12-22（方案 A）：异步批环路径 —— worker 在"颜色+MV/DP 就绪"后立刻：
//   acquire 槽 → A（COPY 队列 sink/hud→槽位）→ B（槽位 DIRECT list 上 Execute）→ submit(Signal fence)。
//   结果写入 sl.own_slot / sl.own_real / sl.submitted，presenter 只做 present_slot。
StageResult stage_record_own_async(LoopState& lc, PrepSlot& sl);
void stage_window(LoopState& lc);
void worker_loop(LoopState& lc);
void fence_probe_loop(LoopState& lc);
int host_init_params(HostInitParams& p);
int host_init_window(HostCtx& h, HostInitParams& p, HostSetup& s);
int host_init_device(HostCtx& h, HostInitParams& p, HostSetup& s);
int host_init_chain(HostCtx& h, HostInitParams& p, HostSetup& s);
int host_init_targets(HostCtx& h, HostInitParams& p, HostSetup& s);
int host_init_inputs(HostCtx& h, HostInitParams& p, HostSetup& s);
int host_init_inputs_pre(HostCtx& h, HostInitParams& p, HostSetup& s);   // ★ 85 §18：producer 无关部分（可预建）
int host_init_inputs_ring(HostCtx& h, HostInitParams& p, HostSetup& s);  // ★ 85 §18：ring 等待/配对/pools（attach）
int host_init_session(HostCtx& h, HostInitParams& p, HostSetup& s);
int host_init_overlay(HostCtx& h, HostInitParams& p, HostSetup& s);
int host_init_capture(HostCtx& h, HostInitParams& p, HostSetup& s);
void host_shutdown(HostCtx& h, HostInitParams& p);
// ★ 2026-12-26（86 §4-1）：事件总线 EvResetLayout 的 **in-proc canvas 重建**（主线程，持 ring_mu、
//   pf worker 已暂停）：销毁 XeFG context → ResizeBuffers(自己的链) → 重建 canvas 相关资源
//   （colour sink / up / up2 / hud / lut / ui_local / of_fb）→ 重建 OwnPresenter(新 W×H,k≥4)。
//   返回 false = 失败（调用方回落 exit 42 同 sid 重拉）。
bool host_bus_canvas_rebuild(HostCtx& h, uint32_t nw, uint32_t nh);

}  // namespace mgpu::host
#endif  // _WIN32
