#pragma once
// ============================================================================
//  mgpu_xessmfg / transport / xm_producer_state.h
//  生产者**共享状态模块**（唯一拥有者：xm_producer_state_win.cpp）。
//
//  为什么需要它：layout / record / present / 诊断 / 协议策略分处不同 TU，
//  但共享同一份"设备 + 槽 + 队列环 + 会话/限帧 + 指标 + 传输开关"状态。
//  这里集中声明（extern），定义只在一处；任何模块都可以直接使用这些名字，
//  不会出现两份副本（以前散在匿名命名空间里，无法跨 TU 共享）。
// ============================================================================
#ifdef _WIN32
#ifndef NOMINMAX
#define NOMINMAX
#endif
#include <windows.h>
#include <atomic>
#include <cstdio>
#include <d3d12.h>
#include <dxgi.h>
#include <wrl/client.h>
#include "mgpu_contract/mgpu_fg_api.h"
#include "mgpu/transport/xm_protocol.h"
#include "mgpu/transport/xm_layout.h"
#include "mgpu_shared.h"
#include "mgpu/runtime/producer_runtime.h"
#include "mgpu/runtime/pace_view.h"
#include "mgpu/runtime/frame_times.h"
#include "mgpu/runtime/work_sampler.h"
#include "mgpu/runtime/credit_gate.h"
#include "mgpu/metrics/acc_stats.h"
#include "mgpu/metrics/telemetry.h"
#include "mgpu/proto/camera_fill.h"
#include "mgpu/runtime/session.h"

namespace xm = mgpu::fg::xm;

namespace xm_p {

using Microsoft::WRL::ComPtr;

constexpr int N = static_cast<int>(xm::kMaxSlots);
extern const MgpuFgApi* g_fg;
extern HANDLE g_map;
extern xm::XmControl* g_c;
extern ID3D12Device* g_dev;
extern ComPtr<ID3D12Heap> g_heap;
extern uint64_t g_mv_slot;
extern uint64_t g_dp_slot;
extern uint32_t g_slw;
extern uint32_t g_slh;
extern DXGI_FORMAT g_hmvf;
extern DXGI_FORMAT g_hdf;
extern HANDLE g_anchor_map;
extern xm::XmAnchor* g_anchor;
extern uint32_t g_gen;
extern volatile LONG g_init_pending;
struct Slot {
    ComPtr<ID3D12Resource> mv, dp, ui, dh;
    ComPtr<ID3D12Resource> col;   // ★ 2026-12-16：颜色流槽（raw buffer，kStreamHudless 描述）
    ComPtr<ID3D12Fence>    fence;
    HANDLE mv_h = nullptr, dp_h = nullptr, fe_h = nullptr;
    uint32_t w = 0, h = 0;
    DXGI_FORMAT mvf = DXGI_FORMAT_UNKNOWN, df = DXGI_FORMAT_UNKNOWN;
};
extern Slot g_slot[N];
extern ComPtr<ID3D12CommandQueue> g_copyq;
extern ComPtr<ID3D12CommandQueue> g_dma_q;
// ★ 2026-12-12（45 §1 / P1）：**per-ring-slot** 命令分配器与命令列表。
//   原来 DIRECT / COPY 各只有**一套**，复用它之前必须等"上一轮提交"完成 ⇒
//   Present 里最多 3 处 ≤50 ms 有界阻塞（`:2365` 等 list、DMA 两处）。改成每槽一套后，
//   只等**本槽 3~4 帧前那次提交**（几乎必然已完成）⇒ Present 里不再有阻塞等待。
constexpr uint32_t kCopyRing = 8u;                 // 与数据槽数无关，取模即可
extern ComPtr<ID3D12CommandAllocator> g_dma_alloc[kCopyRing];
extern ComPtr<ID3D12GraphicsCommandList> g_dma_list[kCopyRing];
extern ComPtr<ID3D12Fence> g_dma_done;
extern uint64_t g_dma_done_value;
extern uint64_t g_dma_slot_val[kCopyRing];
extern bool g_dma_enabled;
extern HANDLE g_dma_ev;
extern std::atomic<uint64_t> g_dma_roundtrips;
extern std::atomic<uint64_t> g_dma_wait_ms;
extern ComPtr<ID3D12Fence> g_copy_done;
extern uint64_t g_copy_done_val;
extern uint64_t g_copy_slot_val[kCopyRing];
extern HANDLE g_copy_done_ev;
extern ComPtr<ID3D12CommandAllocator> g_alloc[kCopyRing];
extern ComPtr<ID3D12GraphicsCommandList> g_list[kCopyRing];
// ★ 2026-12-22（stream 并行拆分）：DP / color 各自独立 DIRECT 队列 + per-slot 列表 + fence。
//   MV(+UI) 仍用 g_copyq/g_list/g_copy_done；DP/color 在各自队列并发 encode，
//   g_copyq 在 MV 后 GPU-side Wait 两个完成 fence 再 publish signal 槽 fence（game_q 不插 Wait）。
extern ComPtr<ID3D12CommandQueue> g_dp_q;
extern ComPtr<ID3D12CommandQueue> g_col_q;
extern ComPtr<ID3D12CommandAllocator> g_dp_alloc[kCopyRing];
extern ComPtr<ID3D12GraphicsCommandList> g_dp_list[kCopyRing];
extern ComPtr<ID3D12CommandAllocator> g_col_alloc[kCopyRing];
extern ComPtr<ID3D12GraphicsCommandList> g_col_list[kCopyRing];
extern ComPtr<ID3D12Fence> g_dp_done, g_col_done;
extern uint64_t g_dp_done_val, g_col_done_val;
extern uint64_t g_dp_slot_val[kCopyRing], g_col_slot_val[kCopyRing];
extern HANDLE g_dp_done_ev, g_col_done_ev;
extern ComPtr<ID3D12Fence> g_frame_fence;
extern UINT64 g_frame_val;
extern UINT64 g_fv[N];
extern uint64_t g_seq;
extern HANDLE g_sync_map;
extern mgpu::DfSync* g_sync;
extern uint64_t g_seen_session;
extern bool g_pace_on;
// ★ 2026-12-24：producer 渲染卡成本观测（[split] enc 1Hz → DfSync.render）
extern volatile LONG g_render_enc_ready;
extern uint32_t g_render_enc_sum_us, g_render_enc_p90_us, g_render_enc_wall_us;
extern uint32_t g_render_enc_mv_us, g_render_enc_dp_us, g_render_enc_col_us;
extern uint32_t g_render_enc_n;
extern uint32_t g_render_enc_qpc_ms;
// ★ Step 1（docs/rewrite/70）：MGPU_LIM_WAIT_PHASE=reflex — 限帧等待从 Present 路径
//   移到游戏的 NvAPI_D3D_Sleep 调用点（游戏线程、SimulationStart 前）由
//   MgpuProducerReflexSleep() 执行；api_present / publish_frame 不再推进 pacer。
extern bool g_wait_reflex;
// ★ Step 1b：reflex 相位下 D3D_Sleep 处实际睡掉的网格等待（µs；由 MgpuProducerReflexSleep
//   store，publish_frame 读取）。publish_frame 把它加到 WorkSampler 的 present_us 上，
//   让 wait_p50 / wait_high / nat 语义与 pre 相位一致（否则 wait≈0 → ceiling 把 tick 当原
//   生供给 → Ftail=target/k → 降档条件永不成立 → k 只升不降）。
extern std::atomic<uint64_t> g_reflex_wait_us;
extern uint64_t g_last_wake_us;
extern uint64_t g_last_pub_us;
extern bool g_codec_on;
extern uint64_t g_frame_begin_us;
extern uint64_t g_last_stats_ms;
extern mgpu::fg::ProducerPacer g_pacer;
extern mgpu::fg::ProducerSession g_psess;
extern mgpu::fg::ProducerSession::Output g_psess_out;
extern bool g_psess_engage;
extern mgpu::fg::AccStats g_acc;
extern uint64_t g_prev_end_us;
extern uint64_t g_pdt_max_us;
extern uint64_t g_dlk_chg;
extern uint32_t g_prev_dlk;
extern uint64_t g_pres_frames;
extern uint64_t g_lim_calls;
extern uint64_t g_lim_engoff;
extern uint64_t g_lim_gateoff;
extern mgpu::fg::CreditGate g_credit;
extern bool g_credit_on;
extern HANDLE g_ack_ev;
extern uint64_t g_ack_ev_tried_ms;
extern bool g_credit_drop_frame;
extern uint64_t g_credit_seen_consumed;
extern uint32_t g_credit_wait_us_last;
extern uint64_t g_credit_last_log_ms;
extern uint64_t g_credit_gated_seq;
extern uint64_t g_credit_meta_skip;
extern bool g_credit_dead;
extern bool g_credit_starve;
extern xm::Layout g_layout;
extern bool g_ui_patch;
extern bool g_marker_on;
// 2026-12-20: after DLSS-G gate toggle (menu/DLSS/RT switch) skip D3D work for a short quiet window
extern volatile uint64_t g_fg_quiet_until_ms;
// ★ 2026-12-23（FG 态开关 consumer）：游戏 FG 门控（api_set_game_fg 写）：-1=未知 0=off 1=on。
//   gate=0 时 on_record 直接放弃记录（菜单/加载不产 FG 数据），并驱动消费者关闭/重开。
extern volatile LONG g_game_fg;
// ★ 2026-12-23：最近一次**完整 FG 帧**（record+MV/DP+colour）发布时刻（GetTickCount64）。
//   colour-only 路径用它做去抖：只有 150ms 内都没有完整发布，才认定"游戏已脱离 FG 态"。
extern volatile uint64_t g_last_full_pub_ms;
// ★ 2026-12-27（docs/rewrite/89 §2 / 90：FG 数据有效性）：
//   g_data_invalid_reason/seq：本帧 producer 判定无效（on_record 写；present hook 消费后发
//     kFrameColourOnly | kFrameDataInvalid + reason 的 1X 保活 publication，不改会话）。
//   g_data_valid_last_ms：最近一次有效 full record 的时刻（age 诊断）。
//   counts：producer 侧 valid/invalid 累计（`[fg-data] P:` 1Hz 行）。
extern volatile uint32_t g_data_invalid_reason;
extern volatile uint64_t g_data_invalid_seq;
extern volatile uint64_t g_data_valid_last_ms;
extern uint64_t g_data_invalid_frames;
extern uint64_t g_data_valid_frames;
void data_validity_reset();
// 记录一次无效判定（reason 来自 mgpu::fg::data::Reason）；返回 reason；内部 1Hz 日志。
uint32_t data_note_invalid(uint32_t reason);
void data_note_valid();
// producer 有效性判定用的「上一次有效帧」追踪（on_record 写，data_validity_reset 清）。
extern uint64_t g_data_last_tag_seq;
extern uint64_t g_data_last_tag_qpc_ms;
extern uint64_t g_data_last_gseq;
extern bool     g_data_have_last_valid;
// ★ 2026-12-23（consumer 重启 → producer 状态同步重置）：
//   检测到**新 consumer session**（g_c->consumer_session 非 0 且 != g_seen_session）时：
//   清 per-session 统计/挂起状态/颜色/pacer；若此前已有会话（重启，非首次连接），再触发
//   一次完整 re-layout（新 mapping/generation、g_seq=1、槽/fence 值归零）。
//   返回 true = 发现并处理了新会话。
bool producer_check_new_consumer_session();
// ★ 2026-12-23（76 epoch 握手）：producer 侧 epoch / 门控。
//   g_epoch: 当前布局/发布所属 epoch（来自 FgLink.worker_epoch / XmControl.worker_epoch）
//   g_worker_epoch_req: 最近看到的 worker HELLO epoch
//   g_producer_ready_epoch: 当前 mapping/layout 已按 g_epoch 重建完成（写入 XmControl/FgLink）
extern uint32_t g_epoch;
extern uint32_t g_worker_epoch_req;
extern uint32_t g_producer_ready_epoch;
extern bool     g_layout_reset_pending;   // ★ 2026-12-24 P1-6
extern uint64_t g_layout_reset_session;
extern uint64_t g_layout_reset_gpu_ms;    // ★ 2026-12-24：旧会话最后一次 GPU 发布时刻（拆布局前必须静默 2s）
inline bool producer_layout_reset_pending() { return g_layout_reset_pending; }
extern bool     g_epoch_link_ok;
// 每帧（on_record/api_present）调用：发现新 worker epoch 或新 consumer session →
// per-epoch/per-session 状态复位，并标记一次 pending layout reset（由 poll 应用新 plan 时
// 只重建一次布局；不再 epoch_sync + plan apply 各 relayout 一次）。
bool producer_epoch_sync();
// ★ 2026-12-24（P1-6 双 relayout）：执行 pending layout reset（拆旧布局，保留新 session/epoch；
//   随后 tx::poll 应用新 plan 时只 relayout 一次）。必须在 tx::poll 之前调用。
bool producer_apply_pending_layout_reset();
// 当前是否允许录制/发布：必须有 epoch 且 game_fg && user_enabled && active_epoch==g_epoch
// 且本布局 worker_epoch==worker_ready_epoch==g_epoch。（FgLink 不可用时回退允许=旧行为）
bool producer_publish_allowed();
// ★ 2026-12-25（84 §17.5）：colour-only 发布门（事件总线 Suspended 1X 保活用）。
//   bus 开启（FgLink.bus_on=1）时：bus_pub_mode>=1（ColourOnly/Full）即允许；否则退回旧门控。
bool producer_colour_only_allowed();
// worker READY 时也可由 producer 侧观察 XmControl.worker_ready_epoch；ensure 完成后写 ready。
void producer_epoch_mark_layout_ready();
extern uint64_t g_last_pub_ms;   // 最近一次发布/提交 GPU 工作时刻（teardown 前等 GPU 静默用）
extern uint64_t g_dbg_rec;
extern uint64_t g_dbg_stamp_ok;
extern uint64_t g_dbg_skip_fmt;
extern uint64_t g_dbg_skip_other;
extern uint64_t g_dbg_e_mv;
extern uint64_t g_dbg_e_dev;
extern uint64_t g_dbg_e_size;
extern uint64_t g_dbg_e_state;
extern uint64_t g_dbg_e_unsup;
extern uint32_t g_mv_percent;
extern uint32_t g_depth_percent;
extern HANDLE g_cam_map;
extern mgpu::fg::CameraFrame* g_cam;
// ★ v6：跨 DLL Streamline 原始输入快照（Local\mgpu_slraw_v1）
extern HANDLE g_slraw_map;
extern mgpu::fg::SlRawSnapshot* g_slraw;
extern mgpu::fg::WorkSampler g_work;
extern mgpu::fg::FrameTimes g_ft;
extern uint64_t g_last_cap_ms;
// ============================================================================
//  46：生产端指标（测试期用）。1 Hz 一行 `metrics: key=value ...`，**固定顺序**，
//  便于脚本/PowerShell 直接 grep + 正则取值；窗口内计数在打印后清零
//  （`frames`/`pub` 是窗口值，`*_max` 也是窗口内最大值）。
//  判据与"达标→落地形态"见 docs/rewrite/46_PRODUCER_METRICS.md。
// ============================================================================
struct ProdMetrics {
    // ① 帧与发布
    uint64_t frames = 0, pub = 0;
    uint64_t skip_no_pending = 0, skip_no_dev = 0, skip_layout = 0, skip_no_slot = 0,
             skip_credit = 0, skip_ring_busy = 0, skip_meta_only = 0,
             skip_no_consumer = 0;   // ★ 2026-12-14：消费者心跳过期 -> 本帧零 GPU 工作
    // ② 数据可用性（本帧有没有）
    uint64_t bb_ok = 0, mv_ok = 0, dp_ok = 0, h_present = 0, h_missing = 0,
             h_stale_use = 0, h_stale_drop = 0;
    // ③ 路径命中
    uint64_t path_resample = 0, path_fuse_enc = 0, path_h_down = 0,
             path_h_fused_copy = 0, path_h_codec = 0, marker_ok = 0, marker_skip = 0;
    // ④ 失败/降级
    uint64_t fail_unsupported = 0, fail_enc = 0, fail_rsp_init = 0, fail_dma = 0,
             fail_codec_fmt = 0;
    // ⑤ 等待（µs）：Present 里的有界阻塞（P1 之后应当≈0）
    uint64_t wait_slot_us_sum = 0, wait_slot_us_max = 0;
    uint64_t wait_dma_us_sum = 0, wait_dma_us_max = 0;
    // ★ 2026-12-23：split 路径 wait_ring(DP/colour 槽 fence 复用) 的 CPU 等待（µs）
    uint64_t ring_wait_us_sum = 0, ring_wait_us_max = 0;
    // ⑥ CPU 时间（µs）：record（barrier+dispatch 记录）/ submit（Execute）/ 整帧
    uint64_t rec_us_sum = 0, submit_us_sum = 0, total_us_sum = 0, total_us_max = 0;
    // ⑦ 每帧字节（布局值）：MV / depth / H 槽
    uint64_t bytes_mv = 0, bytes_dp = 0, bytes_h = 0;
    // ⑧ 限帧器（47 §3：这是"真回压"的唯一证据 —— 它阻塞在游戏 Present 里）
    uint64_t lim_calls = 0;         // 调 before_present 的次数
    uint64_t lim_engage = 0;        // 其中真的 engage（在限帧）的帧数
    uint64_t lim_waits = 0;         // 真的发生了等待的帧数
    uint64_t lim_wait_sum = 0;      // 等待总时长（µs）
    uint64_t lim_wait_max = 0;
    uint64_t lim_lk = 0;            // 最后一帧的 pace.k（限帧器看到的 k）
    ULONGLONG last_log_ms = 0;
};
extern ProdMetrics g_m;
extern uint64_t g_t_enter_us;
extern uint64_t g_t_rec0_us;
extern uint64_t g_t_sub0_us;
// ---- v4 canonical 传输形态（13 §13.8，2026-12-11 定版）----------------------
// 默认 = **100% + 无损码流 + 独立队列 + 完整元数据 + UI patch**。
//   · 做不到（码流 PSO/槽不可用）→ `declare_unsupported()` 写进控制块并停发，
//     **绝不**静默退回纹理槽/升降采样（需求 2）。
//   · `MGPU_TRANSPORT=resample` 才允许"升降采样拷贝"这条**降级实验**路径
//     （同时把控制块的 degraded 置 1）；等我们这边测完才考虑让它上默认。
enum TransportMode { kTransportCodec = 0, kTransportResample = 1 };
extern int g_transport;
extern uint32_t g_patch_w;
extern uint32_t g_patch_h;
extern bool g_patch_pending;
extern uint32_t g_stream_have;
extern uint64_t g_pub_seq;
extern bool g_unsupported_logged;
extern int g_bisect;
extern ID3D12Resource* g_last_hudless;
extern ULONGLONG g_last_hudless_ms;
extern D3D12_RESOURCE_STATES g_last_hudless_state;
extern uint64_t g_h_stale_uses;
extern uint64_t g_h_stale_drops;
extern uint32_t g_h_stale_age_ms;
extern uint64_t g_patch_seq;
extern bool g_patch_on_title;
extern uint32_t g_rec_slot;
extern bool g_rec_slot_valid;
extern int g_copy_mode;
extern uint32_t g_cmd_slot;
extern bool g_cmd_open_pending;
extern mgpu::fg::Telemetry g_tel;
extern std::FILE* g_tel_f;
extern std::FILE* g_tel_ev;
extern uint64_t g_tel_session;
extern uint64_t g_tel_last_ms;
// v4 canonical（13 §13.8）：UI patch 的源头固定为
//   P = BACKBUFFER（含 UI 的最终画面），H = HUDLESS。
// 游戏自己提供的 UI 流（MGPU_FG_STREAM_UI_COLOR）**不再参与**传输：即使标题给了，
// 也走 patch（需求 3）。P/H 必须同尺寸（patch 的几何 = 输出尺寸 = 面板尺寸）。
struct Pending { bool valid = false; ID3D12Resource* mv = nullptr; ID3D12Resource* dp = nullptr;
                 ID3D12Resource* bb = nullptr;   // P（backbuffer，含 UI）
                 ID3D12Resource* dh = nullptr;   // H（hudless）
                 DXGI_FORMAT bbf = DXGI_FORMAT_UNKNOWN, dhf = DXGI_FORMAT_UNKNOWN;
                 D3D12_RESOURCE_STATES bbs = D3D12_RESOURCE_STATE_COMMON,
                                      dhs = D3D12_RESOURCE_STATE_COMMON;
                 uint32_t w = 0, h = 0; DXGI_FORMAT mvf = DXGI_FORMAT_UNKNOWN, df = DXGI_FORMAT_UNKNOWN;
                 uint32_t pw = 0, ph = 0;     // patch 几何（= bb/dh 尺寸）
                 // ★ 2026-12-28：游戏给的 UI（UIColorAndAlpha，RGBA8）—— 给 XeFG uiMode=2 用
                 ID3D12Resource* ui = nullptr;
                 DXGI_FORMAT uif = DXGI_FORMAT_UNKNOWN;
                 D3D12_RESOURCE_STATES uis = D3D12_RESOURCE_STATE_COMMON;
                 uint32_t uiw = 0, uih = 0; };
extern Pending g_pending;
// ★ 2026-12-28（并行化实验）：UI8 encode 不再记在**游戏自己的 list** 上（会把游戏帧拖长），
//   而是挂到 g_col_q 的 list（等 g_frame_fence 之后与渲染并行）→ record 阶段只登记“待编码”。
extern bool     g_ui8_pending;
extern uint32_t g_ui8_slot;
extern ComPtr<ID3D12RootSignature> g_srs;
extern ComPtr<ID3D12DescriptorHeap> g_sheap;
extern ComPtr<ID3D12PipelineState> g_spso;
extern ComPtr<ID3D12Resource> g_ui_local;
extern ComPtr<ID3D12Resource> g_ui_stage;
extern uint64_t g_ui_stage_bytes;
extern ComPtr<ID3D12Resource> g_stage[3];
extern uint64_t g_stage_bytes[3];
extern D3D12_RESOURCE_STATES g_stage_state[3];
extern D3D12_RESOURCE_STATES g_slot_state[3][xm::kMaxSlots];
extern uint32_t g_ui_w;
extern uint32_t g_ui_h;
extern volatile LONG g_slots_state;   // 槽初始化线程状态
// ★ 2026-12-23（切 DLSS 档位崩溃修复）：发布/记录路径的"在飞"计数。
//   api_present / api_present_marker / on_record 进入即 +1（RAII），ensure_slots_impl
//   在拆旧映射/槽之前等它归零 —— 否则 render 线程触发 re-layout、init 线程同时
//   Unmap g_c / Reset g_slot[]，而 present 线程还在 submit_streams/publish_frame 里
//   解引用 g_c/g_slot ⇒ use-after-free（游戏进程崩溃 / device removed）。
extern volatile LONG g_tx_inflight;
inline void tx_inflight_enter() { InterlockedIncrement(&g_tx_inflight); }
inline void tx_inflight_leave() { InterlockedDecrement(&g_tx_inflight); }
struct TxInflightGuard {
    TxInflightGuard()  { tx_inflight_enter(); }
    ~TxInflightGuard() { tx_inflight_leave(); }
    TxInflightGuard(const TxInflightGuard&) = delete;
    TxInflightGuard& operator=(const TxInflightGuard&) = delete;
};
// ★ 2026-12-23（re-layout UAF 根治）：记录/发布路径（on_record / api_present /
//   api_present_marker / post-present flush）与 re-layout 拆旧映射/槽（ensure_slots_impl /
//   teardown）之间用可重入临界区互斥。只用 inflight 计数有一个致命缺口：record 与 present
//   之间 harness/游戏在提交 command list，inflight 归零 → init 线程立刻 Unmap g_c，
//   present 一进来就 UAF 崩溃（复现台实测 ~6% 命中）。临界区由 CRITICAL_SECTION 提供
//   （可重入：present 内调用 teardown / flush 不会自锁）。
void tx_lock_init();
void tx_lock();
void tx_unlock();
struct TxLockGuard {
    TxLockGuard()  { tx_lock(); }
    ~TxLockGuard() { tx_unlock(); }
    TxLockGuard(const TxLockGuard&) = delete;
    TxLockGuard& operator=(const TxLockGuard&) = delete;
};
extern xm::XmFrameShared g_meta;      // 每帧元数据（present 写）
extern D3D12_RESOURCE_STATES g_mvs;
extern D3D12_RESOURCE_STATES g_dps;
extern ComPtr<ID3D12Resource> g_pool_mv[xm::kMaxPools];
extern ComPtr<ID3D12Resource> g_pool_dp[xm::kMaxPools];
extern HANDLE   g_pool_proc;
extern uint32_t g_pool_pid;
extern uint32_t g_pool_n;
extern uint32_t g_pool_w;
extern uint32_t g_pool_h;
extern bool     g_pool_ok;

}  // namespace xm_p
#endif  // _WIN32
