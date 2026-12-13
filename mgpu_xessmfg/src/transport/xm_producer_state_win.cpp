// ============================================================================
//  mgpu_xessmfg / transport / xm_producer_state_win.cpp
//  生产者共享状态的**唯一定义处**（声明见 xm_producer_state.h）。
// ============================================================================
#ifdef _WIN32
#include "xm_producer_state.h"

namespace xm_p {

using Microsoft::WRL::ComPtr;

const MgpuFgApi* g_fg = nullptr;
HANDLE            g_map = nullptr;
xm::XmControl*    g_c = nullptr;
ID3D12Device*     g_dev = nullptr;
ComPtr<ID3D12Heap> g_heap;
uint64_t g_mv_slot = 0, g_dp_slot = 0;
uint32_t g_slw = 0, g_slh = 0;
DXGI_FORMAT g_hmvf = DXGI_FORMAT_UNKNOWN, g_hdf = DXGI_FORMAT_UNKNOWN;
// 档位切换：数据映射带 generation 名；anchor（固定名）指向当前数据映射。
HANDLE           g_anchor_map = nullptr;
xm::XmAnchor*    g_anchor = nullptr;
uint32_t         g_gen = 0;
volatile LONG    g_init_pending = 0;   // 初始化/重建线程是否在跑
Slot g_slot[N];
ComPtr<ID3D12CommandQueue>     g_copyq;
// ★ DMA 队列（对齐 lock_frame）：COMMAND_LIST_TYPE_COPY + HIGH 优先级
//   ⇒ 传输走**拷贝引擎**而不是 3D 引擎（真机症状：渲染卡占用高、功耗低）。
//   COPY 列表**不能发屏障**（lock_frame 的 can_barrier），所以源必须已可拷。
ComPtr<ID3D12CommandQueue>     g_dma_q;
ComPtr<ID3D12CommandAllocator>    g_dma_alloc[kCopyRing];
ComPtr<ID3D12GraphicsCommandList> g_dma_list[kCopyRing];
ComPtr<ID3D12Fence>            g_dma_done;      // DMA 完成（allocator 复用）
uint64_t g_dma_done_value    = 0ull;
uint64_t g_dma_slot_val[kCopyRing]{};            // 该环槽上次提交对应的 g_dma_done 值
bool     g_dma_enabled       = false;
HANDLE   g_dma_ev            = nullptr;
std::atomic<uint64_t> g_dma_roundtrips{0};
std::atomic<uint64_t> g_dma_wait_ms{0};
// ★ mode 1：per-slot 提交环（见上）。`g_copy_done_val` 仍是全局序号（退出/排空用）。
ComPtr<ID3D12Fence> g_copy_done;
uint64_t g_copy_done_val = 0ull;
uint64_t g_copy_slot_val[kCopyRing]{};           // 该环槽上次提交对应的 g_copy_done 值
HANDLE   g_copy_done_ev  = nullptr;
ComPtr<ID3D12CommandAllocator>    g_alloc[kCopyRing];
ComPtr<ID3D12GraphicsCommandList> g_list[kCopyRing];
ComPtr<ID3D12Fence>            g_frame_fence;
UINT64  g_frame_val = 0;
UINT64  g_fv[N]{};
uint64_t g_seq = 1;
HANDLE         g_sync_map = nullptr;
mgpu::DfSync*  g_sync = nullptr;
uint64_t       g_seen_session = 0;
bool           g_pace_on = false;    // MGPU_PACE（按值解析，20.3）
bool           g_codec_on = false;    // ★ 默认开（MGPU_CODEC 可关）
uint64_t       g_frame_begin_us = 0; // frame_begin() 时间戳（P2-5 用）
uint64_t       g_last_stats_ms = 0;
mgpu::fg::ProducerPacer g_pacer;
// ---- 33：会话生命周期（生产者自治：Standalone 自由跑 / ConnectedRun 按 pace 服务）----
mgpu::fg::ProducerSession        g_psess;
mgpu::fg::ProducerSession::Output g_psess_out;
bool                             g_psess_engage = true;   // 会话是否允许限帧（Standalone=false）
mgpu::fg::AccStats      g_acc;
// 33 诊断：present 间隔 max（突发探测）+ df_lim_k 变化次数 + set_tick 重置（g_pacer.resets()）。
uint64_t g_prev_end_us = 0;
uint64_t g_pdt_max_us  = 0;
uint64_t g_dlk_chg     = 0;
uint32_t g_prev_dlk    = 0;
// 限帧覆盖率诊断：到达本次 present 次数 / before_present 调用次数 / engage=false 次数 / 跳过(相位非engage)次数
uint64_t g_pres_frames = 0, g_lim_calls = 0, g_lim_engoff = 0, g_lim_gateoff = 0;
// ---- 26_CONSUMER_V2 §26.5：**producer credit**（MGPU_CREDIT=1 才启用）------
// v1 默认行为不变：`MGPU_CREDIT` 未设/为 0 时，下面的字段一个都不读、不写。
// 闸门本身是纯逻辑（include/mgpu/runtime/credit_gate.h，可离线单测）。
mgpu::fg::CreditGate g_credit;
bool     g_credit_on = false;          // MGPU_CREDIT（默认 0：v1 行为不变）
HANDLE   g_ack_ev = nullptr;           // kDfAckEvent（消费端创建，auto-reset）
uint64_t g_ack_ev_tried_ms = 0;
bool     g_credit_drop_frame = false;  // on_record 被 credit 挡掉 -> api_present 不发布
uint64_t g_credit_seen_consumed = 0;
uint32_t g_credit_wait_us_last = 0;
uint64_t g_credit_last_log_ms = 0;
uint64_t g_credit_gated_seq = 0;       // 已在本帧 on_record 过闸的 seq（避免二次等待）
uint64_t g_credit_meta_skip = 0;       // credit live 时被丢弃的“无数据帧”数
bool g_credit_dead = false;            // 看门狗 1：消费端静默（free-run 中）
bool g_credit_starve = false;          // 看门狗 2：连续超时（free-run 中）
// ---- P2：布局/相机/三时间戳/cap/marker -------------------------------------
xm::Layout      g_layout{};
bool            g_ui_patch = true;     // MGPU_UI_PATCH（默认开）
bool            g_marker_on = false;   // MGPU_MARKER（默认关，P8 标定）
// ★★ 2026-12-12 诊断计数（每 240 帧汇总一行：一次运行就能定位所有早退/跳过）
uint64_t        g_dbg_rec = 0;
uint64_t        g_dbg_stamp_ok = 0;
uint64_t        g_dbg_skip_fmt = 0;
uint64_t        g_dbg_skip_other = 0;
uint64_t        g_dbg_e_mv = 0;
uint64_t        g_dbg_e_dev = 0;
uint64_t        g_dbg_e_size = 0;
uint64_t        g_dbg_e_state = 0;
uint64_t        g_dbg_e_unsup = 0;
uint32_t        g_mv_percent = 100;    // MGPU_MV_PERCENT
uint32_t        g_depth_percent = 100;// MGPU_DEPTH_PERCENT
HANDLE          g_cam_map = nullptr;
mgpu::fg::CameraFrame* g_cam = nullptr;
mgpu::fg::WorkSampler  g_work;
mgpu::fg::FrameTimes   g_ft;
uint64_t        g_last_cap_ms = 0;
ProdMetrics g_m;
// 当前帧的临时时间戳（api_present 内使用）
uint64_t g_t_enter_us = 0, g_t_rec0_us = 0, g_t_sub0_us = 0;
int      g_transport = kTransportCodec;   // MGPU_TRANSPORT
uint32_t g_patch_w = 0, g_patch_h = 0;    // patch 流几何（= 输出/面板尺寸）
bool     g_patch_pending = false;         // 本帧算过 patch（发布时决定 kFrameHasUi）
// ★ 2026-12-12 诊断：游戏到底给了哪些流（bit0 mv, bit1 depth, bit2 hudless, bit3 backbuffer）
uint32_t g_stream_have = 0u;
uint64_t g_pub_seq = 0;                   // 全局发布序号（XmFrameShared.pub_seq）
bool     g_unsupported_logged = false;
// 诊断（13 §13.8）：一次只验一条流。
//   0 = canonical 全量；1 = 只编码 MV/depth（不碰 backbuffer/hudless、不出 patch）；
//   2 = 只做 patch（不编码 MV/depth）。
int      g_bisect = 0;                    // MGPU_CANONICAL_BISECT
// H 车道（13 §13.8 / 2026-12-11）：HUDless 降采样后**和 depth 同一条车道**传输
//   （present 之后、我们自己的队列）=> 渲染卡帧内 0 个 pass。
bool     g_h_mode = true;                 // MGPU_H_MODE=0 回到旧 patch
uint32_t g_h_div = 2;                     // MGPU_H_DIV（2 或 4）
uint32_t g_h_w = 0, g_h_h = 0;            // H 传输尺寸 = patch 尺寸 / div
// 两条 record lane（NGX / SL tag）每帧各发一次，最后到达的那条决定 g_pending。
// HUDless 只在 SL 车道出现，所以缺 H 的记录要沿用最近一次的 H（我们自己的稳定快照，
// 200ms 内有效），否则 patch 会被另一条车道"清空"（2026-12-11 真机）。
ID3D12Resource* g_last_hudless = nullptr;
ULONGLONG       g_last_hudless_ms = 0;
// ★ 2026-12-12：兜底 HUDless 的三个隐患（原先只存裸指针 + 猜状态 + 硬编码格式）：
//   ① 裸指针：游戏 ResizeBuffers / 换 DLSS 档会销毁旧纹理 ⇒ 悬空。现在 AddRef 持有。
//   ② 状态靠猜（写死 COPY_SOURCE）：与我们上次那条 list 做的 barrier 不匹配 ⇒ 假屏障，
//      驱动丢命令（与 §23 的 `假屏障` 同一类 bug）。现在沿用**上次记录声明的状态**。
//   ③ 格式写死 R10：HUDless 是 FP16 scRGB 时会按 R10 建 SRV ⇒ 颜色全错。现在取真实 desc。
//   另外把"200 ms 内都算新鲜"收紧到"≤50 ms 且与 P 同几何"，超时就本帧不出 H（宁可不糊）。
D3D12_RESOURCE_STATES g_last_hudless_state = D3D12_RESOURCE_STATE_COMMON;
uint64_t        g_h_stale_uses = 0;   // 兜底 H 被采用帧数
uint64_t        g_h_stale_drops = 0;  // 兜底 H 因超龄/几何不符被丢弃帧数
uint32_t        g_h_stale_age_ms = 0; // 最近一次兜底的年龄
// A（13 §13.8）：patch 的 synth+编码搬到**游戏自己的 open list**（对齐 lock_frame）。
// 在自己的队列上对 P/H 发屏障要付跨队列同步代价（真机 ~9.5 ms/帧）。
uint64_t g_patch_seq = 0;          // 已在该 seq 的记录里完成 patch
bool     g_patch_on_title = false;
uint32_t g_rec_slot = 0;           // 该帧已 claim 的槽（present 必须用同一个）
bool     g_rec_slot_valid = false;
// P8：拷贝模式（MGPU_RECORD_COPY）
//   0 = 不碰游戏资源（只发元数据；诊断用）
//   1 = **独立队列**：present 时 游戏队列 Signal → 拷贝/编码队列 Wait → Execute → Signal
//       （canonical；lock_frame 的 g_copy_q 形态）
//   2 = CMD_OPEN：在游戏打开的 list 上记录拷贝（内联，属于降级路径）
int             g_copy_mode = 1;   // ★ 默认 = 1（独立队列 = canonical）
uint32_t        g_cmd_slot = 0;      // mode 2 在记录阶段选好的槽
bool            g_cmd_open_pending = false;
// P5：生产者侧 JSONL（head/acc_p50/p90/tick/k/cap）+ 崩溃安全事件行
mgpu::fg::Telemetry g_tel;
std::FILE*          g_tel_f = nullptr;
std::FILE*          g_tel_ev = nullptr;
uint64_t            g_tel_session = 0;
uint64_t            g_tel_last_ms = 0;
Pending g_pending;
// ---- UI 支撑域合成（干净重写）--------------------------------------------
// P（backbuffer，含 UI）与 H（HUDless）都在渲染卡上：支撑 = |P-H| > 阈值；
// 只把“支撑区的 HUDless 像素”写进小流（R10，alpha=1 标记支撑）。消费端用 WGC
// 颜色 + 该 patch 重建 HUDless —— 不传整帧颜色/HUDless。
ComPtr<ID3D12RootSignature> g_srs;
ComPtr<ID3D12DescriptorHeap> g_sheap;
ComPtr<ID3D12PipelineState> g_spso;
ComPtr<ID3D12Resource> g_ui_local;   // 本地 R10（UAV 写），再拷进跨卡槽
ComPtr<ID3D12Resource> g_ui_stage;   // 本地**字节**暂存：稀疏码流先写这里再拷进槽
uint64_t                g_ui_stage_bytes = 0;
// MV/depth/H 各自独立 staging（DMA 延迟拷贝时不能共用一块，否则内容串味）
//   idx: 0=MV 1=depth 2=H
ComPtr<ID3D12Resource> g_stage[3];
uint64_t               g_stage_bytes[3] = { 0ull, 0ull, 0ull };
D3D12_RESOURCE_STATES  g_stage_state[3] = { D3D12_RESOURCE_STATE_COMMON,
                                           D3D12_RESOURCE_STATE_COMMON,
                                           D3D12_RESOURCE_STATE_COMMON };
// 槽状态（3 条流 x 槽）：DMA 拷贝把槽留在 COPY_DEST，下一帧要按实际状态发 barrier
D3D12_RESOURCE_STATES  g_slot_state[3][xm::kMaxSlots] = {};
// 本帧待提交的 bulk copy 与 fr/raw staging 全部由 xm_tx_stage_win.cpp 拥有。
uint32_t g_ui_w = 0, g_ui_h = 0;
ComPtr<ID3D12RootSignature> g_h_rs;
ComPtr<ID3D12PipelineState> g_h_pso;
ComPtr<ID3D12DescriptorHeap> g_h_heap;
volatile LONG g_slots_state = 0;  // 0=none 1=running 2=ok -1=fail
xm::XmFrameShared g_meta{};
D3D12_RESOURCE_STATES g_mvs = D3D12_RESOURCE_STATE_COMMON;
D3D12_RESOURCE_STATES g_dps = D3D12_RESOURCE_STATE_COMMON;
ComPtr<ID3D12Resource> g_pool_mv[xm::kMaxPools];
ComPtr<ID3D12Resource> g_pool_dp[xm::kMaxPools];
HANDLE   g_pool_proc = nullptr;
uint32_t g_pool_pid = 0, g_pool_n = 0, g_pool_w = 0, g_pool_h = 0;
bool     g_pool_ok = false;

}  // namespace xm_p
#endif  // _WIN32
