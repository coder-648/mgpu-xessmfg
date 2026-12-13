// ============================================================================
//  mgpu_xessmfg / transport / xm_producer_win.cpp  （Windows，Track B 骨架）
//  在自有协议 v1 上把 fakerFG 的 MgpuFgFrame 传输到共享槽：
//   · 命名共享纹理 + 命名跨卡 fence（CreateSharedHandle），消费端按名打开；
//   · 独立 DIRECT 拷贝队列 + frame fence（游戏队列 Signal→拷贝队列 Wait→拷贝→Signal 槽 fence）；
//   · 写 XmFrameShared（相机/矩阵/flags/published）+ 会话/ack。
// ============================================================================
#ifdef _WIN32
#ifndef NOMINMAX
#define NOMINMAX
#endif
#include <windows.h>
#include <atomic>
#include <d3d12.h>
#include <d3dcompiler.h>
#include <dxgi.h>
#include <wrl/client.h>
#include <cstdio>
#include <share.h>   // _fsopen/_SH_DENYNO：CSV 采集时也能被别人读
#include <cstring>
#include <cstdlib>
#include <cmath>
#include "mgpu_contract/mgpu_fg_api.h"
#include "mgpu_contract/mgpu_producer_api.h"
#include "mgpu/transport/xm_protocol.h"
#include "mgpu/transport/xm_session.h"
#include "mgpu/transport/xm_layout.h"
#include "mgpu/transport/xm_marker.h"
#include "mgpu/fg/h_geom_hook.h"   // 可选挂钩（每模块一份 inline 变量）
#include "mgpu/runtime/producer_runtime.h"   // ProducerPacer（读 DfSync.pace）
#include "mgpu/runtime/pace_view.h"
#include "mgpu/runtime/frame_times.h"
#include "mgpu/runtime/work_sampler.h"
#include "mgpu/runtime/cap.h"                // publish_cap
#include "mgpu/proto/camera_fill.h"
#include "mgpu/metrics/acc_stats.h"          // acc_p50 / acc_p90
#include "mgpu/metrics/telemetry.h"          // P5：生产者 JSONL（acc/head/tick）
#include "mgpu/core/env_flag.h"              // MGPU_CODEC / MGPU_PACE / MGPU_MARKER 按值解析
#include "mgpu/runtime/credit_gate.h"        // 26_CONSUMER_V2 §26.5：producer credit
#include "mgpu/proto/marker.h"
#include "mgpu/fg/codec_win.h"
#include "mgpu/fg/fr_codec_bridge_win.h"   // fr_codec（MGPU_FR_CODEC）
#include "mgpu/fg/mv_upscale_win.h"   // §27.17 降尺寸传输用的联合重采样（任意 in/out 尺寸）
#include "mgpu/fg/shader_cso.h"   // 构建期 CSO（颜色/UI/marker）
#include "xm_tx_internal.h"       // 传输协议（消费者协商 -> lane/pct/slots）
#include "mgpu_shared.h"                     // DfSync（12.6 方案 A 的 pace/ack 页）
#include "mgpu/runtime/session.h"            // 33：会话/角色/动作表（生命周期 + 动作表）

using namespace mgpu::fg;
using Microsoft::WRL::ComPtr;

namespace {

constexpr int N = static_cast<int>(xm::kMaxSlots);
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

struct Slot {
    ComPtr<ID3D12Resource> mv, dp, ui, dh;
    ComPtr<ID3D12Fence>    fence;
    HANDLE mv_h = nullptr, dp_h = nullptr, fe_h = nullptr;
    uint32_t w = 0, h = 0;
    DXGI_FORMAT mvf = DXGI_FORMAT_UNKNOWN, df = DXGI_FORMAT_UNKNOWN;
};
Slot g_slot[N];

ComPtr<ID3D12CommandQueue>     g_copyq;
// ★ DMA 队列（对齐 lock_frame）：COMMAND_LIST_TYPE_COPY + HIGH 优先级
//   ⇒ 传输走**拷贝引擎**而不是 3D 引擎（真机症状：渲染卡占用高、功耗低）。
//   COPY 列表**不能发屏障**（lock_frame 的 can_barrier），所以源必须已可拷。
ComPtr<ID3D12CommandQueue>     g_dma_q;
// ★ 2026-12-12（45 §1 / P1）：**per-ring-slot** 命令分配器与命令列表。
//   原来 DIRECT / COPY 各只有**一套**，复用它之前必须等"上一轮提交"完成 ⇒
//   Present 里最多 3 处 ≤50 ms 有界阻塞（`:2365` 等 list、DMA 两处）。改成每槽一套后，
//   只等**本槽 3~4 帧前那次提交**（几乎必然已完成）⇒ Present 里不再有阻塞等待。
constexpr uint32_t kCopyRing = 8u;                 // 与数据槽数无关，取模即可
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

// ---- P1-3：DfSync（pace/ack）+ 限帧 + 发布间隔统计 + 会话水位 --------------
void dbg(const char* s);   // 定义在下方（日志文件），这里先用

#ifndef CREATE_WAITABLE_TIMER_HIGH_RESOLUTION
#define CREATE_WAITABLE_TIMER_HIGH_RESOLUTION 0x00000002
#endif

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
ProdMetrics g_m;

// 当前帧的临时时间戳（api_present 内使用）
uint64_t g_t_enter_us = 0, g_t_rec0_us = 0, g_t_sub0_us = 0;

static void metrics_reset_window() {
    const ULONGLONG keep = g_m.last_log_ms;
    g_m = ProdMetrics{};
    g_m.last_log_ms = keep;
}

// 1 Hz 汇总（`force=true` 时立即打，用于退出/切档）
void metrics_log_1s(bool force) {
    const ULONGLONG now = GetTickCount64();
    if (!force && g_m.last_log_ms != 0ull && (now - g_m.last_log_ms) < 1000ull) { return; }
    const uint64_t n = (g_m.frames != 0ull) ? g_m.frames : 1ull;
    char b[896];
    std::snprintf(b, sizeof(b),
        "metrics: frames=%llu pub=%llu"
        " skip(pending=%llu dev=%llu layout=%llu slot=%llu credit=%llu ring=%llu meta=%llu nocon=%llu)"
        " data(bb=%llu mv=%llu dp=%llu h=%llu hmiss=%llu hstale_use=%llu hstale_drop=%llu)"
        " path(rsp=%llu fuseenc=%llu hdown=%llu hfused=%llu hcodec=%llu mk_ok=%llu mk_skip=%llu)"
        " fail(unsup=%llu enc=%llu rsp_init=%llu dma=%llu fmt=%llu)"
        " wait(slot_sum=%llu slot_max=%llu dma_sum=%llu dma_max=%llu)"
        " cpu(rec_avg=%llu sub_avg=%llu tot_avg=%llu tot_max=%llu)"
        " bytes(b_mv=%llu b_dp=%llu b_h=%llu)"
        " lim(calls=%llu engage=%llu waits=%llu wait_sum=%llu wait_max=%llu lk=%llu)",
        static_cast<unsigned long long>(g_m.frames),
        static_cast<unsigned long long>(g_m.pub),
        static_cast<unsigned long long>(g_m.skip_no_pending),
        static_cast<unsigned long long>(g_m.skip_no_dev),
        static_cast<unsigned long long>(g_m.skip_layout),
        static_cast<unsigned long long>(g_m.skip_no_slot),
        static_cast<unsigned long long>(g_m.skip_credit),
        static_cast<unsigned long long>(g_m.skip_ring_busy),
        static_cast<unsigned long long>(g_m.skip_meta_only),
        static_cast<unsigned long long>(g_m.skip_no_consumer),
        static_cast<unsigned long long>(g_m.bb_ok),
        static_cast<unsigned long long>(g_m.mv_ok),
        static_cast<unsigned long long>(g_m.dp_ok),
        static_cast<unsigned long long>(g_m.h_present),
        static_cast<unsigned long long>(g_m.h_missing),
        static_cast<unsigned long long>(g_m.h_stale_use),
        static_cast<unsigned long long>(g_m.h_stale_drop),
        static_cast<unsigned long long>(g_m.path_resample),
        static_cast<unsigned long long>(g_m.path_fuse_enc),
        static_cast<unsigned long long>(g_m.path_h_down),
        static_cast<unsigned long long>(g_m.path_h_fused_copy),
        static_cast<unsigned long long>(g_m.path_h_codec),
        static_cast<unsigned long long>(g_m.marker_ok),
        static_cast<unsigned long long>(g_m.marker_skip),
        static_cast<unsigned long long>(g_m.fail_unsupported),
        static_cast<unsigned long long>(g_m.fail_enc),
        static_cast<unsigned long long>(g_m.fail_rsp_init),
        static_cast<unsigned long long>(g_m.fail_dma),
        static_cast<unsigned long long>(g_m.fail_codec_fmt),
        static_cast<unsigned long long>(g_m.wait_slot_us_sum),
        static_cast<unsigned long long>(g_m.wait_slot_us_max),
        static_cast<unsigned long long>(g_m.wait_dma_us_sum),
        static_cast<unsigned long long>(g_m.wait_dma_us_max),
        static_cast<unsigned long long>(g_m.rec_us_sum / n),
        static_cast<unsigned long long>(g_m.submit_us_sum / n),
        static_cast<unsigned long long>(g_m.total_us_sum / n),
        static_cast<unsigned long long>(g_m.total_us_max),
        static_cast<unsigned long long>(g_m.bytes_mv),
        static_cast<unsigned long long>(g_m.bytes_dp),
        static_cast<unsigned long long>(g_m.bytes_h),
        static_cast<unsigned long long>(g_m.lim_calls),
        static_cast<unsigned long long>(g_m.lim_engage),
        static_cast<unsigned long long>(g_m.lim_waits),
        static_cast<unsigned long long>(g_m.lim_wait_sum),
        static_cast<unsigned long long>(g_m.lim_wait_max),
        static_cast<unsigned long long>(g_m.lim_lk));
    dbg(b);
    // ★★ 2026-12-13（**复现台性能指标：生产者侧**）：10 秒窗口汇总 + CSV。
    //   1 Hz 的 metrics 行是流水账；这一行是给采集/对比用的关键量：
    //   pub/s（真实发布速率）、GPU 工作 work_p50/p95、等待 wait_p50、输入间隔 acc_p50。
    {
        static int s_n = 0;
        static uint64_t s_pub0 = 0, s_frames0 = 0;
        static FILE* s_csv = nullptr;
        static bool s_hdr = false;
        static double s_t = 0.0;
        static bool s_init = false;
        static ULONGLONG s_t0 = 0;
        const ULONGLONG s_now = GetTickCount64();
        static uint64_t s_pub_cum = 0, s_frames_cum = 0;
        s_pub_cum += g_m.pub;          // g_m.pub/frames 是**每帧窗口值**，必须累加
        s_frames_cum += g_m.frames;
        if (!s_init) {
            s_init = true; s_t0 = s_now;
            s_pub0 = s_pub_cum; s_frames0 = s_frames_cum;
        }
        // ★ `metrics_log_1s` 实际是"每帧"被调用（真机 88 次/秒），所以窗口必须按**时间**
        //   算，不能按调用次数 —— 否则每 10 次（≈0.1 s）就吐一行、pub/s 全是 0。
        const double win_s = static_cast<double>(s_now - s_t0) / 1000.0;
        ++s_n;
        if (win_s >= 10.0) {
            const double pub_ps = static_cast<double>(s_pub_cum - s_pub0) / win_s;
            const double frames_ps = static_cast<double>(s_frames_cum - s_frames0) / win_s;
            const uint64_t skip_tot = g_m.skip_no_pending + g_m.skip_no_dev + g_m.skip_layout +
                                      g_m.skip_no_slot + g_m.skip_credit + g_m.skip_ring_busy +
                                      g_m.skip_meta_only;
            const uint32_t acc = (g_sync != nullptr) ? g_sync->cap.period_p50_us : 0u;
            const unsigned long long w50 = static_cast<unsigned long long>(g_work.work_p50());
            const unsigned long long w95 = static_cast<unsigned long long>(g_work.work_p95());
            const unsigned long long wt50 = static_cast<unsigned long long>(g_work.wait_p50());
            std::printf("[perf] 10s pub=%.1f/s frames=%.1f/s work_p50=%lluus work_p95=%lluus "
                        "wait_p50=%lluus acc_p50=%uus skip_total=%llu n=%u\n",
                        pub_ps, frames_ps, w50, w95, wt50, acc,
                        static_cast<unsigned long long>(skip_tot),
                        static_cast<unsigned>(g_work.samples()));
            std::fflush(stdout);
            if (s_csv == nullptr && !s_hdr) {
                s_hdr = true;
                const char* ld = std::getenv("MGPU_LOG_DIR");
                char path[512];
                std::snprintf(path, sizeof(path), "%s\\perf_producer.csv",
                              (ld != nullptr) ? ld : ".");
                if ((s_csv = _fsopen(path, "a", _SH_DENYNO)) == nullptr) {
                    std::printf("[perf] CSV open FAILED: %s\n", path);
                } else {
                    std::fprintf(s_csv, "t_s,pub_per_s,frames_per_s,work_p50_us,work_p95_us,"
                                        "wait_p50_us,acc_p50_us,skip_total,samples\n");
                }
            }
            if (s_csv != nullptr) {
                s_t += win_s;
                std::fprintf(s_csv, "%.0f,%.2f,%.2f,%llu,%llu,%llu,%u,%llu,%u\n",
                             s_t, pub_ps, frames_ps, w50, w95, wt50, acc,
                             static_cast<unsigned long long>(skip_tot),
                             static_cast<unsigned>(g_work.samples()));
                (void)std::fflush(s_csv);
            }
            s_pub0 = s_pub_cum; s_frames0 = s_frames_cum; s_n = 0; s_t0 = s_now;
        }
    }
    metrics_reset_window();

    // ★★ 2026-12-13：**设备移除看门狗**。
    //   真机上 Aftermath 只告诉我们 `Device Removed Reason: 0x887a0001 / GPU Crash Reason: Unknown`，
    //   而"我们在哪一刻失去设备、由哪条路径先触发"完全没有记录（我们的
    //   `present: async copy reset FAILED` 只在下次 Reset 时才打，可能永远等不到）。
    //   这里 1 Hz 主动查一次，一旦非零立刻写日志。
    if (g_dev != nullptr) {
        static bool told_removed = false;
        const HRESULT rr = g_dev->GetDeviceRemovedReason();
        if (!told_removed && rr != S_OK) {
            told_removed = true;
            char b2[192];
            std::snprintf(b2, sizeof(b2),
                          "DEVICE REMOVED reason=0x%08lX (hung=%d) t=%llu",
                          static_cast<unsigned long>(rr),
                          (rr == DXGI_ERROR_DEVICE_HUNG) ? 1 : 0,
                          static_cast<unsigned long long>(GetTickCount64()));
            dbg(b2);
        }
    }
}

// ---- v4 canonical 传输形态（13 §13.8，2026-12-11 定版）----------------------
// 默认 = **100% + 无损码流 + 独立队列 + 完整元数据 + UI patch**。
//   · 做不到（码流 PSO/槽不可用）→ `declare_unsupported()` 写进控制块并停发，
//     **绝不**静默退回纹理槽/升降采样（需求 2）。
//   · `MGPU_TRANSPORT=resample` 才允许"升降采样拷贝"这条**降级实验**路径
//     （同时把控制块的 degraded 置 1）；等我们这边测完才考虑让它上默认。
enum TransportMode { kTransportCodec = 0, kTransportResample = 1 };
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

bool env_bool(const char* name, bool def) {
    return mgpu::env_flag_value(std::getenv(name), def);
}

// QPC 微秒（与 ProducerPacer/WorkSampler 同单位）。
uint64_t qpc_us_now() {
    static LARGE_INTEGER f{};
    if (f.QuadPart == 0) { QueryPerformanceFrequency(&f); }
    LARGE_INTEGER n{};
    QueryPerformanceCounter(&n);
    return static_cast<uint64_t>((n.QuadPart * 1000000ull) /
                                 static_cast<uint64_t>(f.QuadPart == 0 ? 1 : f.QuadPart));
}

// 精确等待：高分辨率可等待计时器 + 末段忙等（**不用 Sleep(1ms)**，18.5/02 I6）。
// 末段 <1ms 忙等，落点精度 ~100µs；超过 100ms 的目标视为异常，不等待（防呆）。
void wait_until_us(uint64_t target_us) {
    const uint64_t start = qpc_us_now();
    if (target_us <= start || target_us - start > 100000ull) { return; }
    for (;;) {
        const uint64_t now = qpc_us_now();
        if (now >= target_us) { return; }
        const uint64_t remain = target_us - now;
        if (remain <= 1000ull) { continue; }             // 末段忙等（≤1ms）
        HANDLE t = CreateWaitableTimerExW(nullptr, nullptr,
                                          CREATE_WAITABLE_TIMER_HIGH_RESOLUTION,
                                          TIMER_ALL_ACCESS);
        if (t == nullptr) {
            Sleep(static_cast<DWORD>((remain - 1000ull + 999ull) / 1000ull));
            continue;
        }
        LARGE_INTEGER due{};
        due.QuadPart = -static_cast<LONGLONG>((remain - 1000ull) * 10ull);   // 100ns 单位
        if (SetWaitableTimer(t, &due, 0, nullptr, nullptr, FALSE)) {
            WaitForSingleObject(t, 50);
        }
        CloseHandle(t);
    }
}

// 打开（或创建）DfSync 热页。12.6 决策 4：flavor 统一为 magic^version，并**校验**。
bool open_sync() {
    if (g_sync != nullptr) { return true; }
    g_sync_map = OpenFileMappingW(FILE_MAP_ALL_ACCESS, FALSE, mgpu::kDfSyncName);
    const bool created = (g_sync_map == nullptr);
    if (created) {
        g_sync_map = CreateFileMappingW(INVALID_HANDLE_VALUE, nullptr, PAGE_READWRITE, 0,
                                        mgpu::kDfSyncBytes, mgpu::kDfSyncName);
    }
    if (g_sync_map == nullptr) { dbg("sync: map fail"); return false; }
    void* view = MapViewOfFile(g_sync_map, FILE_MAP_ALL_ACCESS, 0, 0, mgpu::kDfSyncBytes);
    if (view == nullptr) { dbg("sync: view fail"); return false; }
    g_sync = static_cast<mgpu::DfSync*>(view);
    const uint32_t want_flavor = mgpu::kDfSyncMagic ^ mgpu::kDfSyncVersion;
    if (created) {
        g_sync->magic        = mgpu::kDfSyncMagic;
        g_sync->version      = mgpu::kDfSyncVersion;
        g_sync->flavor       = want_flavor;
        g_sync->generation   = 1u;
        g_sync->producer_pid = GetCurrentProcessId();
        dbg("sync: created (flavor=magic^version)");
    } else if (g_sync->magic != mgpu::kDfSyncMagic ||
               g_sync->version != mgpu::kDfSyncVersion ||
               g_sync->flavor != want_flavor) {
        char b[160];
        std::snprintf(b, sizeof(b), "sync: flavor/version mismatch m=%08x v=%u f=%08x (want f=%08x)",
                      g_sync->magic, g_sync->version, g_sync->flavor, want_flavor);
        dbg(b);
        UnmapViewOfFile(g_sync); g_sync = nullptr;
        CloseHandle(g_sync_map); g_sync_map = nullptr;
        return false;
    }
    if (g_sync->producer_pid == 0u) { g_sync->producer_pid = GetCurrentProcessId(); }
    const auto pv = mgpu::fg::make_pace_view(*g_sync);
    char b[160];
    std::snprintf(b, sizeof(b), "sync: ok pace.valid=%d k=%u hz=%u state=%u",
                  pv.valid ? 1 : 0, pv.k, pv.refresh_hz, pv.state);
    dbg(b);
    return true;
}

// P2-8：跨 DLL 相机块（SL 代理写、producer 读）。缺失则创建并清零。
bool open_camera() {
    if (g_cam != nullptr) { return true; }
    g_cam_map = CreateFileMappingW(INVALID_HANDLE_VALUE, nullptr, PAGE_READWRITE, 0,
                                   static_cast<DWORD>(sizeof(mgpu::fg::CameraFrame)),
                                   mgpu::fg::kCameraBlockName);
    if (g_cam_map == nullptr) { return false; }
    void* v = MapViewOfFile(g_cam_map, FILE_MAP_ALL_ACCESS, 0, 0,
                            sizeof(mgpu::fg::CameraFrame));
    if (v == nullptr) { CloseHandle(g_cam_map); g_cam_map = nullptr; return false; }
    g_cam = static_cast<mgpu::fg::CameraFrame*>(v);
    if (GetLastError() != ERROR_ALREADY_EXISTS) { std::memset(g_cam, 0, sizeof(*g_cam)); }
    return true;
}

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
                 uint32_t pw = 0, ph = 0; };     // patch 几何（= bb/dh 尺寸）
Pending g_pending;

void mkname(wchar_t* out, int cap, const char* ansi) { MultiByteToWideChar(CP_UTF8, 0, ansi, -1, out, cap); }

// ★ 45 §2（P2）：shim（同一 DLL）的 H 几何发布口 —— 快照据此直出 H 尺寸。

void dbg(const char* s) {
    static HANDLE h = INVALID_HANDLE_VALUE; static bool tried = false;
    if (h == INVALID_HANDLE_VALUE && !tried) {
        tried = true;
        char dir_a[MAX_PATH]{};
        if (GetEnvironmentVariableA("MGPU_LOG_DIR", dir_a, MAX_PATH) > 0 && dir_a[0] != '\0') {
            char full[MAX_PATH * 2]{};
            std::snprintf(full, sizeof(full), "%s%s%s", dir_a,
                          (dir_a[strlen(dir_a) - 1] == '\\' || dir_a[strlen(dir_a) - 1] == '/')
                              ? "" : "\\", "xess_mfg_producer.log");
            wchar_t wfull[MAX_PATH]{};
            MultiByteToWideChar(CP_UTF8, 0, full, -1, wfull, MAX_PATH);
            h = CreateFileW(wfull, FILE_APPEND_DATA, FILE_SHARE_READ | FILE_SHARE_WRITE,
                            nullptr, OPEN_ALWAYS, FILE_ATTRIBUTE_NORMAL, nullptr);
            if (h != INVALID_HANDLE_VALUE) { return; }
        }
        wchar_t p[MAX_PATH]{};
        if (GetModuleFileNameW(nullptr, p, MAX_PATH) != 0) {
            wchar_t* sl = wcsrchr(p, L'\\');
            if (sl != nullptr) {
                lstrcpyW(sl + 1, L"xm_producer.log");
                h = CreateFileW(p, FILE_APPEND_DATA, FILE_SHARE_READ | FILE_SHARE_WRITE,
                                nullptr, OPEN_ALWAYS, FILE_ATTRIBUTE_NORMAL, nullptr);
            }
        }
    }
    if (h != INVALID_HANDLE_VALUE && h != nullptr) {
        // ★ 45 §5.1：加 `[ms]` 前缀（uptime 毫秒），日志终于能做时序分析（几乎零成本）。
        char line[1024];
        const int n = std::snprintf(line, sizeof(line), "[%llu] %s",
                                   static_cast<unsigned long long>(GetTickCount64()),
                                   (s != nullptr) ? s : "");
        if (n > 0) {
            const DWORD len = static_cast<DWORD>((n < static_cast<int>(sizeof(line)))
                                                     ? n : static_cast<int>(sizeof(line)) - 1);
            DWORD w = 0;
            WriteFile(h, line, len, &w, nullptr);
            WriteFile(h, "\r\n", 2, &w, nullptr);
        }
    }
}

// ---- 26_CONSUMER_V2 §26.5：producer credit 的运行时接线 ---------------------
// 设计要点（对应 §26.14 的历史教训）：
//   · 只有消费端在 DfSync 里置了 `kDfCreditPresented` 才启用 —— 老 consumer / 没有
//     consumer 时生产者 free-run，**绝不会**因为等 ack 而死锁（§26.14-4）；
//   · 判定的是“闸门生效之后新增的”领先量（CreditGate 基线），所以挂接/重启/会话
//     切换都不会被绝对 seq 偏置骗成“永远超上限”；
//   · 超时 50ms 后放弃本次发布（丢帧继续），计 credit_stall（§26.9）。
HANDLE credit_ack_event() {
    if (g_ack_ev != nullptr) { return g_ack_ev; }
    const uint64_t now_ms = static_cast<uint64_t>(GetTickCount64());
    if (g_ack_ev_tried_ms != 0ull && now_ms - g_ack_ev_tried_ms < 1000ull) { return nullptr; }
    g_ack_ev_tried_ms = now_ms;
    // 消费端用 CreateEventW 建的同名 auto-reset 事件（v1 consumer 已有）。
    g_ack_ev = OpenEventW(SYNCHRONIZE | EVENT_MODIFY_STATE, FALSE, ::mgpu::kDfAckEvent);
    if (g_ack_ev == nullptr) { dbg("credit: ack event missing -> timed polling wait"); }
    return g_ack_ev;
}

// credit 是否真的可用（开关 + 共享页 + 消费端能力位 + 两个看门狗）。
// 看门狗是本轮 T3 实测的教训：消费端进 1X / 退出后不再推进 df_presented_seq，
// 若还继续上闸，生产者会每帧等 50~100ms -> 整个游戏被钉在 12Hz（退出 consumer 也不恢复）。
// 因此：消费端静默 > kCreditConsumerDeadUs，或连续 kCreditStallRowMax 次超时 -> 立刻 free-run。
// ★ 2026-12-13：阈值可用 `MGPU_CREDIT_DEAD_MS` 覆盖（A/B 用）。
//   复现台证据：`consumer silent 208ms -> free-run` 与随后
//   `dev_removed=0x887A0001` 是同一时刻 —— free-run 允许复用消费者还在解码的槽，
//   跨进程同步被破坏 ⇒ AMD 以 INVALID_CALL 移除设备。把它调大即可验证这条因果。
uint64_t credit_dead_us() {
    static uint64_t cached = 0ull;
    if (cached != 0ull) { return cached; }
    const char* e = std::getenv("MGPU_CREDIT_DEAD_MS");
    const int ms = (e != nullptr) ? std::atoi(e) : 0;
    cached = (ms > 0) ? static_cast<uint64_t>(ms) * 1000ull
                      : mgpu::fg::kCreditConsumerDeadUs;
    return cached;
}

bool credit_live() {
    if (!g_credit_on || g_sync == nullptr) { return false; }
    if ((g_sync->df_credit_flags & ::mgpu::kDfCreditPresented) == 0u) { return false; }
    const uint64_t ack_us = g_sync->df_presented_qpc;
    if (ack_us == 0ull) { return false; }                 // 还没连上（从未推进过）
    const uint64_t now_us = qpc_us_now();
    if (now_us > ack_us && (now_us - ack_us) > credit_dead_us()) {
        if (!g_credit_dead) {
            g_credit_dead = true;
            char b[160];
            std::snprintf(b, sizeof(b),
                          "credit: consumer silent %llums -> free-run (game unthrottled)",
                          static_cast<unsigned long long>((now_us - ack_us) / 1000ull));
            dbg(b);
        }
        return false;
    }
    if (g_credit.stall_row() >= mgpu::fg::kCreditStallRowMax) {
        if (!g_credit_starve) {
            g_credit_starve = true;
            dbg("credit: 3 stalls in a row -> free-run until the consumer advances");
        }
        return false;
    }
    return true;
}

// 每帧**不等待地**喂闸门：速率（pace.k/refresh_hz）与链路延迟（pub -> 呈现/丢弃）。
// 注意：这里**不能**用 credit_live() 做前置判断 —— 看门狗正是靠这里观察消费端是否恢复
// （consumed 前进 -> 清掉 dead/starve 闩锁并重锚基线），否则闩锁永远解不开。
void credit_observe() {
    if (!g_credit_on || g_sync == nullptr) { return; }
    if ((g_sync->df_credit_flags & ::mgpu::kDfCreditPresented) == 0u) { return; }
    g_credit.set_rate(g_sync->pace.k, g_sync->pace.refresh_hz);
    const uint64_t consumed = g_sync->df_presented_seq;
    if (consumed == g_credit_seen_consumed) { return; }
    g_credit_seen_consumed = consumed;
    // 消费端又动了：看门狗闩锁解除，基线重锚（它会自己静默锚定，不会产生瞬时不等待）。
    if (g_credit_dead || g_credit_starve) {
        g_credit_dead = false;
        g_credit_starve = false;
        g_credit.clear_stall_row();
        g_credit.reset();
        dbg("credit: consumer advancing again -> gate re-armed");
    }
    const uint64_t ack_us = g_sync->df_presented_qpc;   // 消费端写的 QPC 微秒
    if (g_c == nullptr || consumed == 0ull || ack_us == 0ull) { return; }
    const uint32_t slots = (g_c->slots != 0u) ? g_c->slots : xm::kMaxSlots;
    const uint32_t s = xm::slot_for_seq(consumed, slots);
    // 该 publication 的真实时间戳（§26.14-1：绝不用 present 间隔）
    const uint64_t pub_us = (g_c->frames[s].frame_key == consumed) ? g_c->frames[s].qpc_us : 0ull;
    if (pub_us == 0ull || ack_us <= pub_us) { return; }
    const uint64_t d = ack_us - pub_us;
    if (d > 500000ull) { return; }                       // 陈旧/异常值不喂 EMA
    g_credit.note_link_us(static_cast<uint32_t>(d));
}

// 发布（或记录拷贝）前等 credit。true = 继续；false = 超时，调用方**丢这一帧**。
// 注意：mode 2（CMD_OPEN）的拷贝发生在 on_record，那里必须用同一个闸门，
// 否则“先覆盖槽、后判断 credit”就是 §26.14-3（重影）。
bool credit_allow_publish() {
    if (!credit_live()) { return true; }
    if (!g_credit.must_wait(g_seq, g_sync->df_presented_seq)) {
        g_sync->df_credit_inflight = g_credit.limit();
        return true;
    }
    const uint64_t t0 = qpc_us_now();
    bool timed_out = true;
    for (;;) {
        if (!g_credit.must_wait(g_seq, g_sync->df_presented_seq)) { timed_out = false; break; }
        const uint64_t spent = qpc_us_now() - t0;
        if (spent >= mgpu::fg::kCreditWaitTimeoutUs) { break; }
        // 5ms 一步（不是 50ms）：保证一次等待封顶 ≈50ms。实测用 50ms 一步会拖到 100ms，
        // 12 次/秒就把游戏钉到 12Hz（T3）。
        const uint32_t step_ms = static_cast<uint32_t>(
            (mgpu::fg::kCreditWaitTimeoutUs - spent + 999ull) / 1000ull);
        HANDLE ev = credit_ack_event();
        if (ev != nullptr) {
            (void)WaitForSingleObject(ev, (step_ms < 5u) ? step_ms : 5u);
        } else {
            Sleep((step_ms < 5u) ? step_ms : 5u);
        }
    }
    const uint64_t spent = qpc_us_now() - t0;
    const uint32_t waited = static_cast<uint32_t>(spent > 0xFFFFFFFFull ? 0xFFFFFFFFull : spent);
    g_credit.note_wait(waited, timed_out);
    g_credit_wait_us_last = waited;
    // 诊断回写（消费端 [v2] 打印 stall/inflight；§26.10）
    g_sync->df_credit_inflight = g_credit.limit();
    g_sync->df_credit_wait_us  = waited;
    g_sync->df_credit_stall    = static_cast<uint32_t>(g_credit.stats().stalls);
    return !timed_out;
}

// 每秒一行 credit 自检（生产者日志；与 [rate]/[v2] 对照用）。
void credit_log_1s(uint64_t now_ms) {
    if (!g_credit_on || g_sync == nullptr) { return; }
    if (now_ms - g_credit_last_log_ms < 1000ull) { return; }
    g_credit_last_log_ms = now_ms;
    char b[256];
    std::snprintf(b, sizeof(b),
        "credit: live=%d inflight=%u link=%uus stall=%llu waits=%llu wait_last=%uus"
        " consumed=%llu head=%llu wait_avg=%uus lead=%llu meta_skip=%llu dead=%d row=%u",
        credit_live() ? 1 : 0, g_credit.limit(), g_credit.link_us(),
        static_cast<unsigned long long>(g_credit.stats().stalls),
        static_cast<unsigned long long>(g_credit.stats().waits), g_credit_wait_us_last,
        static_cast<unsigned long long>(g_sync->df_presented_seq),
        static_cast<unsigned long long>(g_seq), g_credit.wait_us_avg(),
        static_cast<unsigned long long>(
            (g_seq > g_sync->df_presented_seq) ? (g_seq - g_sync->df_presented_seq) : 0ull),
        static_cast<unsigned long long>(g_credit_meta_skip),
        (g_credit_dead || g_credit_starve) ? 1 : 0, g_credit.stall_row());
    dbg(b);
}

bool ensure_queues() {
    if (g_copyq) { return true; }
    D3D12_COMMAND_QUEUE_DESC qd{}; qd.Type = D3D12_COMMAND_LIST_TYPE_DIRECT;
    if (FAILED(g_dev->CreateCommandQueue(&qd, IID_PPV_ARGS(&g_copyq)))) { return false; }
    // ★ DMA（COPY）队列 —— 传输离开 3D 引擎（lock_frame 同形）
    {
        D3D12_COMMAND_QUEUE_DESC dq{};
        dq.Type = D3D12_COMMAND_LIST_TYPE_COPY;
        dq.Priority = D3D12_COMMAND_QUEUE_PRIORITY_HIGH;
        HRESULT hr = g_dev->CreateCommandQueue(&dq, IID_PPV_ARGS(&g_dma_q));
        if (SUCCEEDED(hr)) {
            // ★ P1：COPY 队列也按环槽建 N 套（每槽 Reset 前只等本槽上次提交）
            for (uint32_t i = 0; i < kCopyRing && SUCCEEDED(hr); ++i) {
                hr = g_dev->CreateCommandAllocator(D3D12_COMMAND_LIST_TYPE_COPY,
                                                   IID_PPV_ARGS(&g_dma_alloc[i]));
                if (SUCCEEDED(hr)) {
                    hr = g_dev->CreateCommandList(0, D3D12_COMMAND_LIST_TYPE_COPY,
                                                  g_dma_alloc[i].Get(), nullptr,
                                                  IID_PPV_ARGS(&g_dma_list[i]));
                }
                if (SUCCEEDED(hr)) {
                    (void)g_dma_list[i]->SetName(L"[fr] slotcopy list");   // ★ breadcrumbs 可见
                    (void)g_dma_list[i]->Close();
                }
            }
        }
        if (SUCCEEDED(hr)) { hr = g_dev->CreateFence(0, D3D12_FENCE_FLAG_NONE,
                                                     IID_PPV_ARGS(&g_frame_fence)); }
        if (SUCCEEDED(hr)) { hr = g_dev->CreateFence(0, D3D12_FENCE_FLAG_NONE,
                                                     IID_PPV_ARGS(&g_dma_done)); }
        if (SUCCEEDED(hr)) {
            g_dma_enabled = true;
            dbg("producer: DMA (COPY) queue ready - transfers leave the 3D engine");
        } else {
            dbg("producer: DMA queue FAILED -> copies stay on the game's queue");
            g_dma_q.Reset();
            for (uint32_t i = 0; i < kCopyRing; ++i) { g_dma_alloc[i].Reset(); g_dma_list[i].Reset(); }
            g_frame_fence.Reset(); g_dma_done.Reset();
            g_dma_enabled = false;
        }
    }
    // ★ P1：DIRECT 环槽
    for (uint32_t i = 0; i < kCopyRing; ++i) {
        if (FAILED(g_dev->CreateCommandAllocator(qd.Type, IID_PPV_ARGS(&g_alloc[i])))) { return false; }
        if (FAILED(g_dev->CreateCommandList(0, qd.Type, g_alloc[i].Get(), nullptr,
                                            IID_PPV_ARGS(&g_list[i])))) { return false; }
        g_list[i]->Close();
    }
    if (g_frame_fence == nullptr) {
        if (FAILED(g_dev->CreateFence(0, D3D12_FENCE_FLAG_NONE, IID_PPV_ARGS(&g_frame_fence)))) { return false; }
    }
    if (FAILED(g_dev->CreateFence(0, D3D12_FENCE_FLAG_NONE, IID_PPV_ARGS(&g_copy_done)))) { return false; }
    return true;
}

static int fmt_family(DXGI_FORMAT f) {
    switch (f) {
    case DXGI_FORMAT_R32_TYPELESS:
    case DXGI_FORMAT_R32_FLOAT:
    case DXGI_FORMAT_D32_FLOAT: return 32;
    default: return static_cast<int>(f);
    }
}
static bool copy_formats_ok(DXGI_FORMAT a, DXGI_FORMAT b) { return fmt_family(a) == fmt_family(b); }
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
// 本帧待提交到拷贝引擎的 bulk copy
struct PendingCopy { int stream; uint32_t slot; ID3D12Resource* dst; uint64_t bytes;
                     ID3D12Resource* src = nullptr; };   // src=null → 用 g_stage[stream]
PendingCopy g_pending_copy[4]{};
// ★ 2026-12-13：fr codec 的**专用** staging（mv/dp 各一），不与 g_stage[] 共用。
Microsoft::WRL::ComPtr<ID3D12Resource> g_fr_stage[2];
// ★ 2026-12-14（raw via buffer）：raw 流的私有 staging（纹理 -> buffer -> DMA -> 共享槽）
Microsoft::WRL::ComPtr<ID3D12Resource> g_raw_stage[2];
uint64_t g_raw_stage_bytes[2] = {};
uint64_t g_fr_stage_bytes[2] = {};
bool ensure_fr_stage(int stream, uint64_t bytes) {
    if (stream < 0 || stream > 1) { return false; }
    if (g_fr_stage[stream] != nullptr && g_fr_stage_bytes[stream] >= bytes) { return true; }
    D3D12_HEAP_PROPERTIES hp{}; hp.Type = D3D12_HEAP_TYPE_DEFAULT;
    D3D12_RESOURCE_DESC bd{};
    bd.Dimension = D3D12_RESOURCE_DIMENSION_BUFFER;
    bd.Width = (bytes + 65535ull) & ~65535ull;
    bd.Height = 1; bd.DepthOrArraySize = 1; bd.MipLevels = 1;
    bd.Format = DXGI_FORMAT_UNKNOWN; bd.SampleDesc.Count = 1;
    bd.Layout = D3D12_TEXTURE_LAYOUT_ROW_MAJOR;
    bd.Flags = D3D12_RESOURCE_FLAG_ALLOW_UNORDERED_ACCESS;
    ComPtr<ID3D12Resource> r;
    if (FAILED(g_dev->CreateCommittedResource(&hp, D3D12_HEAP_FLAG_NONE, &bd,
            D3D12_RESOURCE_STATE_COMMON, nullptr, IID_PPV_ARGS(&r)))) { return false; }
    g_fr_stage[stream] = r;
    g_fr_stage_bytes[stream] = bd.Width;
    return true;
}
uint32_t    g_pending_copy_n = 0;
bool        g_dma_copy_on = true;   // MGPU_DMA_COPY=0 关（回退到 3D 引擎内联拷贝）
uint32_t g_ui_w = 0, g_ui_h = 0;

bool ensure_synth() {
    if (g_spso) { return true; }
    // 本地 UAV 目标（跨卡槽不能带 UAV；synth 先写这里，再拷进槽）。
    if (!g_ui_local) {
        D3D12_RESOURCE_DESC rd{};
        rd.Dimension = D3D12_RESOURCE_DIMENSION_TEXTURE2D;
        rd.Width = g_ui_w; rd.Height = g_ui_h;
        rd.DepthOrArraySize = 1; rd.MipLevels = 1;
        rd.Format = DXGI_FORMAT_R10G10B10A2_UNORM;
        rd.SampleDesc.Count = 1;
        rd.Layout = D3D12_TEXTURE_LAYOUT_UNKNOWN;
        rd.Flags = D3D12_RESOURCE_FLAG_ALLOW_UNORDERED_ACCESS;
        D3D12_HEAP_PROPERTIES hp{}; hp.Type = D3D12_HEAP_TYPE_DEFAULT;
        hp.CreationNodeMask = 1; hp.VisibleNodeMask = 1;
        if (FAILED(g_dev->CreateCommittedResource(&hp, D3D12_HEAP_FLAG_NONE, &rd,
                D3D12_RESOURCE_STATE_COMMON, nullptr, IID_PPV_ARGS(&g_ui_local)))) {
            dbg("synth: local ui alloc fail"); return false;
        }
    }
    // 描述符表必须同时覆盖 SRV(t0,t1) **和 UAV(u0)**：
    // 以前只声明了 SRV 范围，shader 里的 `RWTexture2D Patch : register(u0)` 没有绑定
    // → CreateComputePipelineState 被驱动拒绝 → 整个 patch 从来没能跑起来（2026-12-11）。
    D3D12_DESCRIPTOR_RANGE range[2]{};
    range[0].RangeType = D3D12_DESCRIPTOR_RANGE_TYPE_SRV;
    range[0].NumDescriptors = 2; range[0].BaseShaderRegister = 0;
    range[1].RangeType = D3D12_DESCRIPTOR_RANGE_TYPE_UAV;
    range[1].NumDescriptors = 1; range[1].BaseShaderRegister = 0;
    range[1].OffsetInDescriptorsFromTableStart = 2;
    D3D12_ROOT_PARAMETER params[2]{};
    params[0].ParameterType = D3D12_ROOT_PARAMETER_TYPE_32BIT_CONSTANTS;
    params[0].Constants.Num32BitValues = 3; params[0].Constants.ShaderRegister = 0;
    params[1].ParameterType = D3D12_ROOT_PARAMETER_TYPE_DESCRIPTOR_TABLE;
    params[1].DescriptorTable.NumDescriptorRanges = 2;
    params[1].DescriptorTable.pDescriptorRanges = range;
    D3D12_ROOT_SIGNATURE_DESC rsd{}; rsd.NumParameters = 2; rsd.pParameters = params;
    ComPtr<ID3DBlob> sig, err;
    if (FAILED(D3D12SerializeRootSignature(&rsd, D3D_ROOT_SIGNATURE_VERSION_1, &sig, &err))) { return false; }
    if (FAILED(g_dev->CreateRootSignature(0, sig->GetBufferPointer(), sig->GetBufferSize(),
                                          IID_PPV_ARGS(&g_srs)))) { return false; }
    D3D12_DESCRIPTOR_HEAP_DESC hd{};
    hd.Type = D3D12_DESCRIPTOR_HEAP_TYPE_CBV_SRV_UAV;
    hd.NumDescriptors = 3; hd.Flags = D3D12_DESCRIPTOR_HEAP_FLAG_SHADER_VISIBLE;
    if (FAILED(g_dev->CreateDescriptorHeap(&hd, IID_PPV_ARGS(&g_sheap)))) { return false; }
    // P2-3：构建期 CSO（shaders/ui_synth.cso）；发布不 D3DCompile。
    void* raw = nullptr;
    const char* how = nullptr;
    if (!mgpu::fg::pso_from_cso_or_dev(g_dev, g_srs.Get(), "ui_synth",
                                       "shaders/ui_synth.hlsl", "main", &raw, &how)) {
        dbg("synth: pso unavailable (cso missing / dev compile off)");
        return false;
    }
    g_spso.Attach(static_cast<ID3D12PipelineState*>(raw));
    char b[96]; std::snprintf(b, sizeof(b), "synth: pso=%s", (how != nullptr) ? how : "?");
    dbg(b);
    return true;
}

bool synth_patch(ID3D12GraphicsCommandList* cl, ID3D12Resource* P, ID3D12Resource* Hs,
                 ID3D12Resource* out, uint32_t w, uint32_t h) {
    // ★ 2026-12-11：目标（g_ui_local）由 ensure_synth() **自己创建**，不能拿调用方
    //   传进来的空指针当门（否则 ensure_synth 永远不执行 → "patch target unavailable"）。
    (void)out;
    if (cl == nullptr || P == nullptr || Hs == nullptr) { return false; }
    // patch 几何变了就重建目标（分辨率/输出尺寸切换）
    if (g_ui_w != w || g_ui_h != h) {
        g_ui_local.Reset();
        g_spso.Reset();
        g_srs.Reset();
        g_sheap.Reset();
        g_ui_w = w;
        g_ui_h = h;
    }
    if (!ensure_synth()) { return false; }
    if (!g_ui_local) { return false; }
    out = g_ui_local.Get();
    const auto inc = g_dev->GetDescriptorHandleIncrementSize(D3D12_DESCRIPTOR_HEAP_TYPE_CBV_SRV_UAV);
    D3D12_CPU_DESCRIPTOR_HANDLE cpu = g_sheap->GetCPUDescriptorHandleForHeapStart();
    D3D12_SHADER_RESOURCE_VIEW_DESC sv{};
    sv.ViewDimension = D3D12_SRV_DIMENSION_TEXTURE2D;
    sv.Shader4ComponentMapping = D3D12_DEFAULT_SHADER_4_COMPONENT_MAPPING;
    sv.Texture2D.MipLevels = 1;
    sv.Format = DXGI_FORMAT_UNKNOWN;   // 用资源自身格式（P 可能是 R10 或 RGBA8）
    g_dev->CreateShaderResourceView(P, &sv, cpu);
    D3D12_CPU_DESCRIPTOR_HANDLE c2 = cpu; c2.ptr += inc;
    g_dev->CreateShaderResourceView(Hs, &sv, c2);
    D3D12_UNORDERED_ACCESS_VIEW_DESC uv{};
    uv.Format = DXGI_FORMAT_R10G10B10A2_UNORM;
    uv.ViewDimension = D3D12_UAV_DIMENSION_TEXTURE2D;
    D3D12_CPU_DESCRIPTOR_HANDLE c3 = c2; c3.ptr += inc;
    g_dev->CreateUnorderedAccessView(out, nullptr, &uv, c3);
    ID3D12DescriptorHeap* heaps[1] = { g_sheap.Get() };
    cl->SetDescriptorHeaps(1, heaps);
    cl->SetComputeRootSignature(g_srs.Get());
    cl->SetPipelineState(g_spso.Get());
    const uint32_t params[3] = { w, h, 0u };   // 阈值 0 -> 任何差异都算支撑（保守）
    cl->SetComputeRoot32BitConstants(0, 3, params, 0);
    cl->SetComputeRootDescriptorTable(1, g_sheap->GetGPUDescriptorHandleForHeapStart());
    cl->Dispatch((w + 7u) / 8u, (h + 7u) / 8u, 1);
    D3D12_RESOURCE_BARRIER u{};
    u.Type = D3D12_RESOURCE_BARRIER_TYPE_UAV;
    u.UAV.pResource = out;
    cl->ResourceBarrier(1, &u);
    // 统一把目标交回 COMMON：调用方（present 车道 / 标题 list 车道）都用 COMMON 作前后态
    {
        D3D12_RESOURCE_BARRIER t{};
        t.Type = D3D12_RESOURCE_BARRIER_TYPE_TRANSITION;
        t.Transition.pResource = out;
        t.Transition.Subresource = D3D12_RESOURCE_BARRIER_ALL_SUBRESOURCES;
        t.Transition.StateBefore = D3D12_RESOURCE_STATE_UNORDERED_ACCESS;
        t.Transition.StateAfter  = D3D12_RESOURCE_STATE_COMMON;
        cl->ResourceBarrier(1, &t);
    }
    return true;
}



// 需求 2（13 §13.8）：canonical 做不到就**直接告知**。
//   · 写进控制块（消费端 `check_canonical()` 读到就打印原因并停在 1X）；
//   · 生产者日志一条 UNSUPPORTED；
//   · 调用方 `return false` ⇒ 槽状态 -1（不再重试），**不退回纹理槽/升降采样**。
void declare_unsupported(uint32_t reason) {
    ++g_m.fail_unsupported;      // ★ 46
    if (g_c != nullptr) {
        g_c->codec_required     = 1u;
        g_c->unsupported        = 1u;
        g_c->unsupported_reason = reason;
    }
    if (!g_unsupported_logged) {
        g_unsupported_logged = true;
        char b[256];
        std::snprintf(b, sizeof(b),
                      "UNSUPPORTED: %s - canonical transport (100%% + lossless codec + "
                      "full metadata + ui patch) is not available; NOT falling back to "
                      "texture/resample copies (13 §13.8)",
                      mgpu::fg::xm::unsupported_text(reason));
        dbg(b);
    }
}

// anchor：固定名的小映射，指向当前数据映射（generation 最后写）。
// 失败路径也要发布，消费端才能读到 `unsupported/unsupported_reason`。
void publish_anchor(const char* data_name, uint32_t w, uint32_t h, uint32_t slots) {
    if (g_anchor_map == nullptr) {
        g_anchor_map = CreateFileMappingA(INVALID_HANDLE_VALUE, nullptr, PAGE_READWRITE, 0,
                                          sizeof(xm::XmAnchor), xm::kAnchorName);
        if (g_anchor_map != nullptr) {
            g_anchor = static_cast<xm::XmAnchor*>(
                MapViewOfFile(g_anchor_map, FILE_MAP_ALL_ACCESS, 0, 0, sizeof(xm::XmAnchor)));
        }
    }
    if (g_anchor == nullptr) { return; }
    g_anchor->magic   = xm::kMagic;
    g_anchor->version = xm::kVersion;
    std::snprintf(g_anchor->data_name, sizeof(g_anchor->data_name), "%s",
                  (data_name != nullptr) ? data_name : "");
    g_anchor->width  = w;
    g_anchor->height = h;
    g_anchor->slots  = slots;
    MemoryBarrier();
    g_anchor->generation = g_gen;   // release-ish：最后写
}

bool ensure_slots_impl(uint32_t w, uint32_t h, DXGI_FORMAT mvf, DXGI_FORMAT df,
                       uint32_t patch_w, uint32_t patch_h) {
    if (w == 0 || h == 0 || g_dev == nullptr) { return false; }
    // patch 几何 = 输出/面板尺寸（没有输出尺寸时退回渲染尺寸）。
    // 身份比较必须用**归一化后**的值：调用方在 bb 缺失时会传 0。
    const uint32_t eff_pw = (patch_w >= 64u) ? patch_w : w;
    const uint32_t eff_ph = (patch_h >= 64u) ? patch_h : h;
    if (g_heap && g_slw == w && g_slh == h && g_hmvf == mvf && g_hdf == df &&
        g_patch_w == eff_pw && g_patch_h == eff_ph) {
        return true;
    }
    // 重建：先释放旧的映射/堆/槽（consumer 若还持有旧句柄，会在看到 anchor
    // generation 变化后重开；旧对象由 consumer 的最后引用释放）。
    if (g_c != nullptr) { UnmapViewOfFile(g_c); g_c = nullptr; }
    if (g_map != nullptr) { CloseHandle(g_map); g_map = nullptr; }
    g_heap.Reset();
    for (int i = 0; i < N; ++i) {
        if (g_slot[i].mv_h != nullptr) { CloseHandle(g_slot[i].mv_h); g_slot[i].mv_h = nullptr; }
        if (g_slot[i].dp_h != nullptr) { CloseHandle(g_slot[i].dp_h); g_slot[i].dp_h = nullptr; }
        if (g_slot[i].fe_h != nullptr) { CloseHandle(g_slot[i].fe_h); g_slot[i].fe_h = nullptr; }
        g_slot[i] = Slot{};
        g_fv[i] = 0;
    }
    g_cmd_open_pending = false;
    uint32_t slots = xm::kMaxSlots;   // ★ 默认 8 槽（MGPU_XM_SLOTS 可改）
    {
        // kernel-depth：producer 槽环深度 = 在飞 publication 上限。
        // ★ 我们的 producer **没有实现“等消费者 ack 才复用槽”的 credit**，
        //   所以槽太浅时会在 consumer copy 之前被覆盖 → MV/颜色错帧（实测 slots=4 出现严重重影）。
        //   因此默认仍用 16（安全）；想验证 Little 定律必须同时实现 credit。
        //   MGPU_XM_SLOTS=N 仅供不带 credit 的实验/取证。
        const char* ss = std::getenv("MGPU_XM_SLOTS");
        if (ss != nullptr) {
            const int n = std::atoi(ss);
            if (n >= 2 && n <= static_cast<int>(xm::kMaxSlots)) {
                slots = static_cast<uint32_t>(n);
            }
        }
        // ★ 2026-12-14（传输计划）：槽数由消费者计划决定（0 = 用上面的 env/默认）。
        if (mgpu::fg::xm::tx::plan_ready() &&
            mgpu::fg::xm::tx::spec(mgpu::fg::xm::kStreamMv).slots != 0u) {
            const uint32_t n = mgpu::fg::xm::tx::spec(mgpu::fg::xm::kStreamMv).slots;
            if (n >= 2u && n <= xm::kMaxSlots) { slots = n; }
        }
        uint32_t k = 2u;
        if (g_sync != nullptr && g_sync->pace.valid == mgpu::kDfPaceClockValid &&
            g_sync->pace.k >= 1u) {
            k = g_sync->pace.k;
        }
        const int little = 1 + static_cast<int>(std::ceil(35.0 / (static_cast<double>(k) * (1000.0 / 120.0))));
        char lb[128];
        std::snprintf(lb, sizeof(lb), "slots: using %u (little-law recommends %d; credit not implemented)",
                      slots, little);
        dbg(lb);
    }
    // patch 几何 = 输出/面板尺寸：P=backbuffer、H=hudless 都在这个尺寸上逐像素比较，
    // 消费端 `hudless_reconstruct` 也是按面板尺寸 init（ui_synth/hudless 都是绝对像素索引）。
    g_patch_w = eff_pw;
    g_patch_h = eff_ph;
    g_ui_w = g_patch_w; g_ui_h = g_patch_h;
    // ---- 传输形态（由消费者的 TransportPlan 决定；生产者无默认）----
    const bool canonical = mgpu::fg::xm::tx::plan_ready() &&
                           mgpu::fg::xm::tx::proto_is_codec(mgpu::fg::xm::kStreamMv);
    g_codec_on = mgpu::fg::xm::tx::plan_ready();
    const bool codec_mv    = mgpu::fg::xm::tx::codec_mv_enabled();
    const bool codec_depth = mgpu::fg::xm::tx::codec_dp_enabled();
    if (canonical) {
        dbg("transport: canonical = 100% + lossless codec (mv/depth/patch) + own queue");
    }

    // P2-9：几何/槽数由 stream_plan 决定（16 槽、UI 短环、needs_rebuild 可见）。
    xm::LayoutRequest lreq{};
    lreq.transport_slots = slots;
    lreq.ui_slots = 4;
    lreq.ui_patch = g_ui_patch;
    lreq.mv_percent = g_mv_percent;
    lreq.depth_percent = g_depth_percent;
    lreq.codec_depth = codec_depth;
    g_layout = xm::plan_layout(w, h, lreq);
    if (!g_layout.ok) {
        char b[160];
        std::snprintf(b, sizeof(b), "slots: layout failed (%s)", g_layout.error);
        dbg(b);
        return false;
    }

    // 物理槽大小：layout 与驱动分配取大者（plan 用 bpp 估算；驱动可能更大）。
    // offset 仍按 64K 递增，保证不重叠。
    // §27.15 XeFG 只接受**具体格式 + UNKNOWN 布局 + 无 cross-adapter 标志**的资源。
    //   槽原先按 typeless / ROW_MAJOR / ALLOW_CROSS_ADAPTER 放置，tag 进 XeFG 直接 -4。
    //   生产者与消费者**必须用同一描述符**（消费者从 streams[].format 读回具体格式）。
    auto concrete = [](DXGI_FORMAT f) -> DXGI_FORMAT {
        switch (f) {
        case DXGI_FORMAT_R16G16_TYPELESS: return DXGI_FORMAT_R16G16_FLOAT;
        case DXGI_FORMAT_R32_TYPELESS:    return DXGI_FORMAT_R32_FLOAT;
        case DXGI_FORMAT_D32_FLOAT:       return DXGI_FORMAT_R32_FLOAT;   // 不需要 DSV
        default: return f;
        }
    };
    const DXGI_FORMAT mvf_c = concrete(mvf);
    const DXGI_FORMAT df_c  = concrete(df);
    // §27.17 传输降尺寸：MV/Depth 槽按比例缩小。
    // ★★ 2026-12-12 粗粒度档位表（对齐 XeSS 在 SM86 上的 MV 精度文档：
    //   fine / middle / coarse 三档，4K 以上建议用 coarse）：
    //     fine   = 100%（全分辨率）
    //     middle =  66%
    //     coarse =  33%
    //   模型 Execute 的开销≈它采样 MV/Depth 的规模，所以降档是**双端同省**：
    //   渲染卡（拷贝/编码）与补帧卡（解码 + 模型）一起降。
    //   默认按输出分辨率自动选档；`MGPU_MV_SCALE_PCT=25..100` 可强制覆盖。
    //   ★ 硬约束（XeSS-FG 开发者指南 795-801）：**MV 与 Depth 必须彼此同尺寸**
    //     （`resourceSize` 相等），所以两者共用下面这一个比例，**不能分开设档**；
    //     但它们**不必**等于后缓冲 —— 指南明确"低分辨率 MV 是默认且推荐"。
    // ★★ 2026-12-14（传输协议）：协商的 mv_pct 优先；否则 env；否则按输出分辨率自动。
    //   注意：不能再用 static 缓存 —— 协议切换/重建布局时必须重新计算。
    uint32_t g_scale_pct = 0u;
    {
        // ★ 2026-12-14（传输计划）：比例来自消费者计划（0 = env/auto）。
        uint32_t pct = mgpu::fg::xm::tx::plan_ready()
                           ? mgpu::fg::xm::tx::spec(mgpu::fg::xm::kStreamMv).pct : 0u;
        if (pct == 0u) {
            if (const char* e = std::getenv("MGPU_MV_SCALE_PCT")) {
                const int v = std::atoi(e);
                if (v >= 25 && v <= 100) { pct = static_cast<uint32_t>(v); }
            }
        }
        const bool forced = (pct != 0u);
        if (!forced) {
            const uint32_t long_side = (w > h) ? w : h;
            if (long_side >= 3840u)      { pct = 33u; }   // 4K 及以上 -> coarse
            else if (long_side <= 2560u) { pct = 66u; }   // 2K 及以下 -> middle
            else                         { pct = 50u; }   // 中间 -> 折半
        }
        g_scale_pct = pct;
        static uint32_t s_last_pct = 0xFFFFFFFFu;
        if (s_last_pct != g_scale_pct) {
            s_last_pct = g_scale_pct;
            char sb[160];
            std::snprintf(sb, sizeof(sb),
                          "slots: mv/depth content = %u%% of render (%s%s, %ux%u)",
                          g_scale_pct,
                          (g_scale_pct >= 100u) ? "fine" :
                          (g_scale_pct >= 50u)  ? "middle" : "coarse",
                          forced ? ", forced" : ", auto",
                          w, h);
            dbg(sb);
        }
    }
    const uint32_t g_scale_pct_ = g_scale_pct;
    uint32_t w_s = (g_scale_pct_ >= 100u) ? w
        : static_cast<uint32_t>(std::max<int64_t>(1, (static_cast<int64_t>(w) * g_scale_pct_) / 100));
    uint32_t h_s = (g_scale_pct_ >= 100u) ? h
        : static_cast<uint32_t>(std::max<int64_t>(1, (static_cast<int64_t>(h) * g_scale_pct_) / 100));
    // ★ 2026-12-14（传输计划）：消费者可以指定 MV/DP 的精确内容尺寸（0 = 用上面的 pct/auto）。
    if (mgpu::fg::xm::tx::plan_ready()) {
        const auto& ms = mgpu::fg::xm::tx::spec(mgpu::fg::xm::kStreamMv);
        if (ms.width != 0u && ms.height != 0u) { w_s = ms.width; h_s = ms.height; }
    }
    // §27.15d 实测：共享堆上只能放 ROW_MAJOR + ALLOW_CROSS_ADAPTER 的纹理
    //   （UNKNOWN 布局 4K 下 CreatePlacedResource 直接失败，与对齐无关）。
    //   本次唯一改动是「格式」：typeless -> 具体格式。偏移/槽大小仍按驱动 Alignment 排布。
    auto align_up = [](uint64_t x, uint64_t a) { return (a <= 1ull) ? x : ((x + a - 1ull) / a) * a; };
    uint64_t al_mv = 65536ull, al_dp = 65536ull, al_ui = 65536ull, al_dh = 65536ull;
    auto alloc_al = [&](DXGI_FORMAT f, uint64_t* out_align,
                        uint32_t aw = 0u, uint32_t ah = 0u) -> uint64_t {
        D3D12_RESOURCE_DESC rd{};
        // ★ 2026-12-12：可按**内容尺寸**分配（raw H 槽是"输出尺寸 ÷ div"，不等于渲染尺寸；
        //   原来一律按 w×h（渲染尺寸）分配，DLSS 性能档（render < output/2）时会装不下）。
        rd.Dimension = D3D12_RESOURCE_DIMENSION_TEXTURE2D;
        rd.Width = (aw != 0u) ? aw : w; rd.Height = (ah != 0u) ? ah : h;
        rd.DepthOrArraySize = 1; rd.MipLevels = 1; rd.Format = f; rd.SampleDesc.Count = 1;
        rd.Layout = D3D12_TEXTURE_LAYOUT_ROW_MAJOR;   // 共享堆强制要求（与 cross-adapter 成对）
        rd.Flags = D3D12_RESOURCE_FLAG_ALLOW_CROSS_ADAPTER;
        const D3D12_RESOURCE_ALLOCATION_INFO ai = g_dev->GetResourceAllocationInfo(0, 1, &rd);
        uint64_t a = (ai.Alignment > 65536ull) ? ai.Alignment : 65536ull;
        if (a & (a - 1ull)) { a = 65536ull; }        // 只接受 2 的幂；否则退回 64K
        if (out_align != nullptr) { *out_align = a; }
        return align_up(ai.SizeInBytes, a);
    };
    // ★★ 2026-12-14（raw via buffer）：raw 流的槽用 **buffer** 承载
    //   （纹理 -> 私有 staging buffer -> DMA -> 共享 buffer；任何尺寸都安全）。
    const bool raw_mv = mgpu::fg::xm::tx::proto_is_raw(mgpu::fg::xm::kStreamMv);
    const bool raw_dp = mgpu::fg::xm::tx::proto_is_raw(mgpu::fg::xm::kStreamDepth);
    auto pitch256 = [](uint32_t wpx) { return (wpx * 4u + 255u) & ~255u; };
    const uint64_t mv_raw_bytes = static_cast<uint64_t>(pitch256(w_s)) * h_s + 256ull;
    const uint64_t dp_raw_bytes = mv_raw_bytes;
    const uint64_t mv_slot = codec_mv
        ? xm::align64k(mgpu::fg::LosslessCodecGpu::bytes(w_s, h_s))
        : (raw_mv ? xm::align64k(mv_raw_bytes)
                  : ((alloc_al(mvf_c, &al_mv, w_s, h_s) > g_layout.streams[xm::kStreamMv].slot_bytes)
                         ? align_up(alloc_al(mvf_c, &al_mv, w_s, h_s), al_mv)
                         : align_up(g_layout.streams[xm::kStreamMv].slot_bytes, al_mv)));
    const uint64_t dp_slot = codec_depth
        ? xm::align64k(mgpu::fg::LosslessCodecGpu::bytes(w_s, h_s))
        : (raw_dp ? xm::align64k(dp_raw_bytes)
                  : ((alloc_al(df_c, &al_dp, w_s, h_s) > g_layout.streams[xm::kStreamDepth].slot_bytes)
                         ? align_up(alloc_al(df_c, &al_dp, w_s, h_s), al_dp)
                         : align_up(g_layout.streams[xm::kStreamDepth].slot_bytes, al_dp)));
    const bool ui_on = g_layout.streams[xm::kStreamUi].slots != 0u;
    const uint32_t ui_slots = ui_on ? g_layout.streams[xm::kStreamUi].slots : 0u;
    // ★ 2026-12-12：H 模式的真实内容几何（槽分配 + 发布都必须用它）
    //   = 输出尺寸 ÷ H_DIV（下限 64），与 g_h_w/g_h_h 完全同源。
    const uint32_t h_content_w = (!g_h_mode || g_h_div < 2u) ? g_patch_w
                                : static_cast<uint32_t>(std::max<uint32_t>(64u, g_patch_w / g_h_div));
    const uint32_t h_content_h = (!g_h_mode || g_h_div < 2u) ? g_patch_h
                                : static_cast<uint32_t>(std::max<uint32_t>(64u, g_patch_h / g_h_div));
    // §27.9 / 13 §13.8：patch 流固定走无损码流；几何 = patch（输出）尺寸。
    // H 模式：H 流走 raw R10 纹理槽（省掉生产者编码 + 消费者解码两个 pass）
    const bool codec_ui = ui_on && g_codec_on && !g_h_mode;
    const uint64_t ui_slot = !ui_on ? 0ull
        : (codec_ui ? xm::align64k(mgpu::fg::LosslessCodecGpu::bytes(g_patch_w, g_patch_h))
                    // raw：按**内容几何**算，不能再按渲染尺寸（DLSS 性能档会溢出）
                    : align_up(alloc_al(DXGI_FORMAT_R10G10B10A2_UNORM, &al_ui,
                                        h_content_w, h_content_h), al_ui));
    const uint64_t dh_slot = 0;   // HUDLESS 不传（支撑域 patch 取代）

    const uint64_t mv_off = align_up(xm::align64k(xm::kDataStart), al_mv);
    const uint64_t dp_off = align_up(mv_off + slots * mv_slot, al_dp);
    const uint64_t ui_off = align_up(dp_off + slots * dp_slot, al_ui);
    const uint64_t total   = ui_on ? (ui_off + ui_slots * ui_slot) : ui_off;
    {
        char ab[160];
        std::snprintf(ab, sizeof(ab), "slots: align mv=%llu dp=%llu ui=%llu slot mv=%llu dp=%llu",
                      static_cast<unsigned long long>(al_mv), static_cast<unsigned long long>(al_dp),
                      static_cast<unsigned long long>(al_ui),
                      static_cast<unsigned long long>(mv_slot), static_cast<unsigned long long>(dp_slot));
        dbg(ab);
    }
    char data_name[80]{};
    ++g_gen;
    std::snprintf(data_name, sizeof(data_name), "Local\\mgpu_xessmfg_v1_p%lu_g%u",
                  static_cast<unsigned long>(GetCurrentProcessId()), g_gen);
    g_map = CreateFileMappingA(INVALID_HANDLE_VALUE, nullptr, PAGE_READWRITE, 0,
                               static_cast<DWORD>(total), data_name);
    if (g_map == nullptr) { dbg("slots: map fail"); return false; }
    g_c = static_cast<xm::XmControl*>(MapViewOfFile(g_map, FILE_MAP_ALL_ACCESS, 0, 0, static_cast<SIZE_T>(total)));
    if (g_c == nullptr) { dbg("slots: view fail"); return false; }
    g_c->magic = xm::kMagic; g_c->version = xm::kVersion; g_c->flavor = xm::kFlavor;
    g_c->slots = slots; g_c->stream_count = xm::kMaxStreams;
    g_c->mapping_size = total; g_c->producer_pid = GetCurrentProcessId();
    // ---- 形态声明（13 §13.8）：能力 + 是否降级，先写；magic 最后写 ----
    g_c->codec_required = 1u;
    g_c->degraded = canonical ? 0u : 1u;
    {
        char lb[160];
        std::snprintf(lb, sizeof(lb), "layout: ctl=%zu frame=%zu puboff=%zu",
                      sizeof(xm::XmControl), sizeof(xm::XmFrameShared),
                      static_cast<size_t>(offsetof(xm::XmControl, frames_published)));
        dbg(lb);
    }
    g_c->generation = 1u;
    g_c->streams[xm::kStreamMv].offset = mv_off;
    g_c->streams[xm::kStreamMv].slot_size = mv_slot;
    g_c->streams[xm::kStreamMv].slot_w = w_s; g_c->streams[xm::kStreamMv].slot_h = h_s;
    g_c->streams[xm::kStreamMv].slots = slots;
    g_c->streams[xm::kStreamMv].width = w_s; g_c->streams[xm::kStreamMv].height = h_s;
    // 格式一律发布**具体格式**（consumer 用它建本地纹理 / 选 typed 解码变体；
    // typeless 会让 supports_typed() 落空 → canonical 下就没有 MV 可用）。
    g_c->streams[xm::kStreamMv].format = static_cast<uint32_t>(mvf_c);
    g_c->streams[xm::kStreamDepth].offset = dp_off;
    g_c->streams[xm::kStreamDepth].slot_size = dp_slot;
    g_c->streams[xm::kStreamDepth].slot_w = w_s; g_c->streams[xm::kStreamDepth].slot_h = h_s;
    g_c->streams[xm::kStreamDepth].slots = slots;
    g_c->streams[xm::kStreamDepth].width = w_s; g_c->streams[xm::kStreamDepth].height = h_s;
    g_c->streams[xm::kStreamDepth].format = static_cast<uint32_t>(df_c);
    g_c->streams[xm::kStreamMv].codec = codec_mv ? 1u : (raw_mv ? 2u : 0u);
    g_c->streams[xm::kStreamDepth].codec = codec_depth ? 1u : (raw_dp ? 2u : 0u);
    // ★★ 2026-12-14（传输协议）：把**实际 lane** 发布出去，消费者据此选解码器。
    g_c->streams[xm::kStreamMv].lane = codec_mv
        ? (mgpu::fg::xm::tx::impl_is_fr(mgpu::fg::xm::kStreamMv)
               ? mgpu::fg::xm::kLaneFrCodec : mgpu::fg::xm::kLaneLegacyCodec)
        : (raw_mv ? mgpu::fg::xm::kLaneRawBuffer : mgpu::fg::xm::kLaneRawTexture);
    g_c->streams[xm::kStreamDepth].lane = codec_depth
        ? (mgpu::fg::xm::tx::impl_is_fr(mgpu::fg::xm::kStreamDepth)
               ? mgpu::fg::xm::kLaneFrCodec : mgpu::fg::xm::kLaneLegacyCodec)
        : (raw_dp ? mgpu::fg::xm::kLaneRawBuffer : mgpu::fg::xm::kLaneRawTexture);
    // patch 流（stream UI）：几何 = patch/输出尺寸；语义 = HUDless patch（不是游戏 UI）。
    // ★ 2026-12-12 修顺序 bug：`slot_w/slot_h` 原来在 `g_h_w/g_h_h` 计算**之前**发布 ⇒
    //   首次建布局时它们是 0（H 模式下之后再没写过）⇒ 消费端 `open_slots()` 用
    //   `place(..., slot_w=0, slot_h=0)` 放置 UI/H 纹理，`place()` 把 0 理解成
    //   "渲染尺寸" ⇒ 消费端按 render 尺寸读一张按 H 尺寸写入的纹理（H' 取错区域）。
    //   现在几何只算一次（h_content_w/h，槽分配与发布同源）。
    g_h_w = h_content_w;
    g_h_h = h_content_h;
    // ★ 45 §2（P2）：把 H 几何告诉 shim（同 DLL）——快照据此"直出 H 尺寸"。
    //   H 车道关时发布 0/0（= 快照保持全尺寸 1:1，legacy patch 需要 H 与 P 同尺寸）。
    // ★ 2026-12-13：`mgpu_sl_set_h_geometry` 定义在 shim（sl_proxy_win.cpp）里；
    //   若该 TU 没有被链进 producer 目标，链接会失败。这里用**运行期可选**的弱挂钩：
    //   符号存在才调用（不存在则整个 fused-H 提示失效，但 MGPU_H_FUSED 默认就是关的）。
    if (mgpu::fg::h_geom_set != nullptr) {
        mgpu::fg::h_geom_set(g_h_mode ? g_h_w : 0u, g_h_mode ? g_h_h : 0u);
    }
    g_c->streams[xm::kStreamUi].offset = ui_on ? ui_off : 0ull;
    g_c->streams[xm::kStreamUi].slot_size = ui_slot;
    g_c->streams[xm::kStreamUi].slot_w = g_h_mode ? g_h_w : g_patch_w;
    g_c->streams[xm::kStreamUi].slot_h = g_h_mode ? g_h_h : g_patch_h;
    g_c->streams[xm::kStreamUi].slots = ui_slots;
    // H 模式：stream UI 传的是**降采样 H**（消费端自己算 support）
    g_c->streams[xm::kStreamUi].width = g_h_mode ? g_h_w : g_patch_w;
    g_c->streams[xm::kStreamUi].height = g_h_mode ? g_h_h : g_patch_h;
    g_c->streams[xm::kStreamUi].format = (uint32_t)DXGI_FORMAT_R10G10B10A2_UNORM;
    g_c->streams[xm::kStreamUi].codec = codec_ui ? 1u : 0u;
    g_c->streams[xm::kStreamUi].lane = codec_ui
        ? (mgpu::fg::xm::tx::impl_is_fr(mgpu::fg::xm::kStreamUi)
               ? mgpu::fg::xm::kLaneFrCodec : mgpu::fg::xm::kLaneLegacyCodec)
        : mgpu::fg::xm::kLaneRawTexture;
    g_c->streams[xm::kStreamHudless].offset = 0;

    g_c->streams[xm::kStreamHudless].slot_size = dh_slot;
    g_c->streams[xm::kStreamHudless].slot_w = w; g_c->streams[xm::kStreamHudless].slot_h = h;
    g_c->streams[xm::kStreamHudless].slots = 0; g_c->streams[xm::kStreamHudless].width = w;
    g_c->streams[xm::kStreamHudless].height = h; g_c->streams[xm::kStreamHudless].format = (uint32_t)DXGI_FORMAT_R10G10B10A2_UNORM;
    // ---- canonical 硬门槛（13 §13.8）----
    //   码流 PSO 起不来 / patch 流没地方放 → **直接声明不支持**。
    //   anchor 也要发布：消费端只有打开数据映射才能读到 reason，否则它只会看到"没帧"。
    if (canonical) {
        static mgpu::fg::LosslessCodecGpu probe;
        if (!probe.init(g_dev)) {
            declare_unsupported(xm::kXmUnsupportedCodecInit);
            publish_anchor(data_name, w, h, slots);
            return false;
        }
        // ★★ 2026-12-12：**UI/HUDless 流改为可选**。XeFG 用 `uiMode=NONE` 时不需要它，
        //   双卡链路还能省掉 synth+encode+transport+decode+unblend 一整条流。
        //   原来这里无条件要求 patch 槽，`MGPU_UI_PATCH=0` 会让**整个传输**判不支持
        //   （真机症状：slots_state=-1 ⇒ frames[] 元数据全 0 ⇒ 消费者配不上 ⇒ Execute 恒 -4）。
        if (g_ui_patch && (!ui_on || ui_slots == 0u)) {
            declare_unsupported(xm::kXmUnsupportedNoPatch);
            publish_anchor(data_name, w, h, slots);
            return false;
        }
    }
    Microsoft::WRL::ComPtr<ID3D12Device3> d3;
    if (FAILED(g_dev->QueryInterface(IID_PPV_ARGS(&d3))) || !d3) { dbg("slots: no dev3"); return false; }
    if (FAILED(d3->OpenExistingHeapFromFileMapping(g_map, IID_PPV_ARGS(&g_heap)))) { dbg("slots: open heap fail"); return false; }
    Microsoft::WRL::ComPtr<ID3D12Device1> d1;
    if (FAILED(g_dev->QueryInterface(IID_PPV_ARGS(&d1))) || !d1) { dbg("slots: no dev1"); return false; }
    for (uint32_t i = 0; i < slots; ++i) {
        auto place = [&](uint64_t off, DXGI_FORMAT f, ComPtr<ID3D12Resource>& r, const char* kind) -> bool {
            D3D12_RESOURCE_DESC rd{};
            rd.Dimension = D3D12_RESOURCE_DIMENSION_TEXTURE2D; rd.Width = w_s; rd.Height = h_s;
            rd.DepthOrArraySize = 1; rd.MipLevels = 1; rd.Format = f; rd.SampleDesc.Count = 1;
            // §27.15d 共享堆强制 ROW_MAJOR + ALLOW_CROSS_ADAPTER（二者必须成对）；
            //   本次只改「格式」：typeless -> 具体格式。
            rd.Layout = D3D12_TEXTURE_LAYOUT_ROW_MAJOR;   // 共享堆强制要求（与 cross-adapter 成对）
            rd.Flags = D3D12_RESOURCE_FLAG_ALLOW_CROSS_ADAPTER;
            if (FAILED(g_dev->CreatePlacedResource(g_heap.Get(), off, &rd, D3D12_RESOURCE_STATE_COMMON,
                                                   nullptr, IID_PPV_ARGS(&r)))) {
                dbg(kind); return false;
            }
            return true;
        };
        if (codec_mv || raw_mv) {
            D3D12_RESOURCE_DESC bd{};
            bd.Dimension = D3D12_RESOURCE_DIMENSION_BUFFER;
            bd.Width = mv_slot; bd.Height = 1; bd.DepthOrArraySize = 1; bd.MipLevels = 1;
            bd.Format = DXGI_FORMAT_UNKNOWN; bd.SampleDesc.Count = 1;
            bd.Layout = D3D12_TEXTURE_LAYOUT_ROW_MAJOR;
            bd.Flags = D3D12_RESOURCE_FLAG_ALLOW_CROSS_ADAPTER | D3D12_RESOURCE_FLAG_ALLOW_UNORDERED_ACCESS;
            if (FAILED(g_dev->CreatePlacedResource(g_heap.Get(),
                    g_c->streams[xm::kStreamMv].offset + static_cast<uint64_t>(i) * mv_slot,
                    &bd, D3D12_RESOURCE_STATE_COMMON, nullptr, IID_PPV_ARGS(&g_slot[i].mv)))) {
                dbg("slots: place mv buf fail");
                if (canonical) {
                    declare_unsupported(xm::kXmUnsupportedCodecSlot);
                    publish_anchor(data_name, w, h, slots);
                }
                return false;
            }
        } else if (!place(g_c->streams[xm::kStreamMv].offset + static_cast<uint64_t>(i) * mv_slot, mvf_c, g_slot[i].mv, "slots: place mv fail")) return false;
        if (codec_depth || raw_dp) {
            D3D12_RESOURCE_DESC bd{};
            bd.Dimension = D3D12_RESOURCE_DIMENSION_BUFFER;
            bd.Width = dp_slot; bd.Height = 1; bd.DepthOrArraySize = 1; bd.MipLevels = 1;
            bd.Format = DXGI_FORMAT_UNKNOWN; bd.SampleDesc.Count = 1;
            bd.Layout = D3D12_TEXTURE_LAYOUT_ROW_MAJOR;
            bd.Flags = D3D12_RESOURCE_FLAG_ALLOW_CROSS_ADAPTER | D3D12_RESOURCE_FLAG_ALLOW_UNORDERED_ACCESS;
            if (FAILED(g_dev->CreatePlacedResource(g_heap.Get(),
                    g_c->streams[xm::kStreamDepth].offset + static_cast<uint64_t>(i) * dp_slot,
                    &bd, D3D12_RESOURCE_STATE_COMMON, nullptr, IID_PPV_ARGS(&g_slot[i].dp)))) {
                dbg("slots: place dp buf fail");
                if (canonical) {
                    declare_unsupported(xm::kXmUnsupportedCodecSlot);
                    publish_anchor(data_name, w, h, slots);
                }
                return false;
            }
        } else if (!place(g_c->streams[xm::kStreamDepth].offset + static_cast<uint64_t>(i) * dp_slot, df_c, g_slot[i].dp, "slots: place dp fail")) return false;
        if (FAILED(g_dev->CreateFence(0, D3D12_FENCE_FLAG_SHARED | D3D12_FENCE_FLAG_SHARED_CROSS_ADAPTER, IID_PPV_ARGS(&g_slot[i].fence)))) { dbg("slots: fence create fail"); return false; }
        if (FAILED(d1->CreateSharedHandle(g_slot[i].fence.Get(), nullptr, GENERIC_ALL, nullptr, &g_slot[i].fe_h))) { dbg("slots: fence handle fail"); return false; }
        {
            D3D12_RESOURCE_DESC rd{};
            rd.Dimension = D3D12_RESOURCE_DIMENSION_TEXTURE2D;
            rd.Width = g_h_mode ? g_h_w : g_patch_w;
            rd.Height = g_h_mode ? g_h_h : g_patch_h;   // H/patch 几何
            rd.DepthOrArraySize = 1; rd.MipLevels = 1; rd.SampleDesc.Count = 1;
            rd.Layout = D3D12_TEXTURE_LAYOUT_ROW_MAJOR;   // 共享堆强制要求（与 cross-adapter 成对）
            rd.Flags = D3D12_RESOURCE_FLAG_ALLOW_CROSS_ADAPTER;
            rd.Format = DXGI_FORMAT_R10G10B10A2_UNORM;
            if (i >= ui_slots) { /* 超出 patch 环容量：跳过 */ }
            else if (codec_ui && FAILED([&]() {
                D3D12_RESOURCE_DESC bd{};
                bd.Dimension = D3D12_RESOURCE_DIMENSION_BUFFER;
                bd.Width = ui_slot; bd.Height = 1; bd.DepthOrArraySize = 1; bd.MipLevels = 1;
                bd.Format = DXGI_FORMAT_UNKNOWN; bd.SampleDesc.Count = 1;
                bd.Layout = D3D12_TEXTURE_LAYOUT_ROW_MAJOR;
                bd.Flags = D3D12_RESOURCE_FLAG_ALLOW_CROSS_ADAPTER | D3D12_RESOURCE_FLAG_ALLOW_UNORDERED_ACCESS;
                return g_dev->CreatePlacedResource(g_heap.Get(),
                    g_c->streams[xm::kStreamUi].offset + static_cast<uint64_t>(i) * ui_slot,
                    &bd, D3D12_RESOURCE_STATE_COMMON, nullptr, IID_PPV_ARGS(&g_slot[i].ui));
            }())) {
                dbg("slots: place patch buf fail");
                // patch 是定版形态的一部分：canonical 下放不出来就是**不支持**，
                // 不允许"悄悄把 ui_slots 清 0 继续跑"（那样消费者会拿到没有 patch 的会话）。
                if (canonical) {
                    declare_unsupported(xm::kXmUnsupportedPatchSlot);
                    publish_anchor(data_name, w, h, slots);
                    return false;
                }
                g_c->streams[xm::kStreamUi].slot_size = 0;
                g_c->streams[xm::kStreamUi].slots = 0;
            }
            else if (!codec_ui && FAILED(g_dev->CreatePlacedResource(g_heap.Get(),
                    g_c->streams[xm::kStreamUi].offset + static_cast<uint64_t>(i) * ui_slot,
                    &rd, D3D12_RESOURCE_STATE_COMMON, nullptr, IID_PPV_ARGS(&g_slot[i].ui)))) {
                dbg("slots: place patch texture fail");
                if (canonical) {
                    declare_unsupported(xm::kXmUnsupportedPatchSlot);
                    publish_anchor(data_name, w, h, slots);
                    return false;
                }
                g_c->streams[xm::kStreamUi].slot_size = 0;
                g_c->streams[xm::kStreamUi].slots = 0;
            }
            rd.Format = DXGI_FORMAT_R10G10B10A2_UNORM;
            // HUDless 流默认不发布（dh_slot == 0）：**不能**在 offset 0 放置资源，
            // 否则会盖住 XmControl 控制块（12.2.1 的 kDataStart 事故）。
            if (dh_slot != 0ull && g_c->streams[xm::kStreamHudless].slots != 0u &&
                i < g_c->streams[xm::kStreamHudless].slots) {
                if (FAILED(g_dev->CreatePlacedResource(g_heap.Get(),
                        g_c->streams[xm::kStreamHudless].offset + static_cast<uint64_t>(i) * dh_slot,
                        &rd, D3D12_RESOURCE_STATE_COMMON, nullptr, IID_PPV_ARGS(&g_slot[i].dh)))) {
                    dbg("slots: place hudless fail"); return false;
                }
            }
        }
        g_slot[i].w = w_s; g_slot[i].h = h_s; g_slot[i].mvf = mvf; g_slot[i].df = df;
        g_c->fence_forward[i] = static_cast<uint64_t>(reinterpret_cast<uintptr_t>(g_slot[i].fe_h));
    }
    g_slw = w; g_slh = h; g_hmvf = mvf; g_hdf = df;
    // 几何变了才需要重开（patch 尺寸也算身份的一部分）
    publish_anchor(data_name, w, h, slots);
    // 槽就绪后把 canonical 声明落定（magic 是消费端"可用"的门）
    g_c->codec_required = 1u;
    g_c->unsupported = 0u;
    g_c->unsupported_reason = 0u;
    g_c->degraded = canonical ? 0u : 1u;
    {
        char b[224];
        std::snprintf(b, sizeof(b),
                      "slots: ok canonical=%d codec=%d slots=%u content=%ux%u patch=%ux%u(%u slots)"
                      " degraded=%u",
                      canonical ? 1 : 0, g_codec_on ? 1 : 0, slots, w_s, h_s,
                      g_patch_w, g_patch_h, ui_slots, g_c->degraded);
        dbg(b);
    }
    return true;
}

// 验证版结论：OpenExistingHeapFromFileMapping + 放置必须在工作线程做。在标题的
// Evaluate/渲染线程里做会长时间阻塞并导致崩溃（PBZ 实测）。
volatile LONG g_slots_state = 0;  // 0=none 1=running 2=ok -1=fail

struct SlotInitArgs { ID3D12Device* dev; uint32_t w; uint32_t h; DXGI_FORMAT mvf; DXGI_FORMAT df;
                      uint32_t pw; uint32_t ph; };

DWORD WINAPI slot_init_thread(void* p) {
    SlotInitArgs* a = static_cast<SlotInitArgs*>(p);
    if (a == nullptr) { return 1; }
    g_dev = a->dev;
    const bool ok = ensure_slots_impl(a->w, a->h, a->mvf, a->df, a->pw, a->ph);
    InterlockedExchange(&g_slots_state, ok ? 2 : -1);
    InterlockedExchange(&g_init_pending, 0);
    if (a->dev != nullptr) { a->dev->Release(); }
    delete a;
    return 0;
}

void start_slot_init(uint32_t w, uint32_t h, DXGI_FORMAT mvf, DXGI_FORMAT df,
                     uint32_t pw, uint32_t ph) {
    auto* a = new SlotInitArgs{ g_dev, w, h, mvf, df, pw, ph };
    g_dev->AddRef();
    HANDLE th = CreateThread(nullptr, 0, &slot_init_thread, a, 0, nullptr);
    if (th != nullptr) { CloseHandle(th); }
    else { InterlockedExchange(&g_slots_state, -1); if (a->dev) { a->dev->Release(); } delete a; }
}

xm::XmFrameShared g_meta{};
D3D12_RESOURCE_STATES g_mvs = D3D12_RESOURCE_STATE_COMMON;
D3D12_RESOURCE_STATES g_dps = D3D12_RESOURCE_STATE_COMMON;

D3D12_RESOURCE_STATES to_state(uint32_t s) {
    return (s == 0xFFFFFFFFu) ? D3D12_RESOURCE_STATE_COMMON : static_cast<D3D12_RESOURCE_STATES>(s);
}

// patch 几何 = **输出/面板尺寸**（13 §13.8）。优先用 backbuffer 的实际尺寸（那是
// 面板尺寸、也是 P 的真身），其次 f->output_w/h，最后退回渲染尺寸。
void patch_dims_from_frame(const MgpuFgFrame* f, uint32_t rw, uint32_t rh,
                           uint32_t* out_w, uint32_t* out_h) {
    uint32_t pw = 0, ph = 0;
    if (auto* bb = static_cast<ID3D12Resource*>(f->stream[MGPU_FG_STREAM_BACKBUFFER].resource)) {
        const D3D12_RESOURCE_DESC d = bb->GetDesc();
        pw = static_cast<uint32_t>(d.Width);
        ph = d.Height;
    }
    if (pw < 64u || ph < 64u) { pw = f->output_w; ph = f->output_h; }
    if (pw < 64u || ph < 64u) { pw = rw; ph = rh; }
    if (out_w != nullptr) { *out_w = pw; }
    if (out_h != nullptr) { *out_h = ph; }
}

// UI patch 稀疏码流开关（诊断用；默认开：34 MB/帧 -> ~3-5 MB/帧）
bool ui_sparse_on() {
    static const bool v = []() {
        const char* e = std::getenv("MGPU_UI_SPARSE");
        return !(e != nullptr && e[0] == '0');
    }();
    return v;
}

// A（13 §13.8）：在**游戏的 open list** 上记录 patch（synth + 稀疏码流编码）。
// 返回 true = 已写入该槽；present 阶段只需写元数据 + signal。
// ★ 2026-12-12 诊断：读回**源纹理**的一块（64x64），判断"游戏有没有写 MV"。
//   用拷贝队列（COPY 类型 list）+ READBACK 缓冲，一次性、阻塞 ≤200ms，只在第 150 帧后跑。
static void diag_src_block(ID3D12Device* dev, ID3D12CommandQueue* cq, ID3D12Resource* tex,
                           uint32_t w, uint32_t h, const char* tag) {
    if (dev == nullptr || cq == nullptr || tex == nullptr || w < 64u || h < 64u) { return; }
    const DXGI_FORMAT fmt = tex->GetDesc().Format;
    Microsoft::WRL::ComPtr<ID3D12Resource> rb;
    Microsoft::WRL::ComPtr<ID3D12CommandAllocator> al;
    Microsoft::WRL::ComPtr<ID3D12GraphicsCommandList> cl;
    Microsoft::WRL::ComPtr<ID3D12Fence> fe;
    D3D12_RESOURCE_DESC rd{};
    rd.Dimension = D3D12_RESOURCE_DIMENSION_BUFFER;
    rd.Width = 256ull * 64ull;
    rd.Height = 1; rd.DepthOrArraySize = 1; rd.MipLevels = 1;
    rd.Format = DXGI_FORMAT_UNKNOWN; rd.SampleDesc.Count = 1;
    rd.Layout = D3D12_TEXTURE_LAYOUT_ROW_MAJOR;
    D3D12_HEAP_PROPERTIES hp{};
    hp.Type = D3D12_HEAP_TYPE_READBACK;
    if (FAILED(dev->CreateCommittedResource(&hp, D3D12_HEAP_FLAG_NONE, &rd,
            D3D12_RESOURCE_STATE_COPY_DEST, nullptr, IID_PPV_ARGS(&rb)))) { return; }
    D3D12_HEAP_PROPERTIES qhp{};
    qhp.Type = D3D12_HEAP_TYPE_DEFAULT;
    if (FAILED(dev->CreateCommandAllocator(D3D12_COMMAND_LIST_TYPE_COPY, IID_PPV_ARGS(&al))) ||
        FAILED(dev->CreateCommandList(0, D3D12_COMMAND_LIST_TYPE_COPY, al.Get(), nullptr,
                                      IID_PPV_ARGS(&cl))) ||
        FAILED(dev->CreateFence(0, D3D12_FENCE_FLAG_NONE, IID_PPV_ARGS(&fe)))) { return; }
    D3D12_TEXTURE_COPY_LOCATION sc{};
    sc.pResource = tex; sc.Type = D3D12_TEXTURE_COPY_TYPE_SUBRESOURCE_INDEX; sc.SubresourceIndex = 0;
    D3D12_TEXTURE_COPY_LOCATION dc{};
    dc.pResource = rb.Get(); dc.Type = D3D12_TEXTURE_COPY_TYPE_PLACED_FOOTPRINT;
    dc.PlacedFootprint.Offset = 0;
    dc.PlacedFootprint.Footprint.Format = fmt;
    dc.PlacedFootprint.Footprint.Width = 64;
    dc.PlacedFootprint.Footprint.Height = 64;
    dc.PlacedFootprint.Footprint.Depth = 1;
    dc.PlacedFootprint.Footprint.RowPitch = 256;
    const UINT bx = w / 4u, by = h / 4u;
    const D3D12_BOX box{ bx, by, 0, bx + 64u, by + 64u, 1 };
    cl->CopyTextureRegion(&dc, 0, 0, 0, &sc, &box);
    if (FAILED(cl->Close())) { return; }
    ID3D12CommandList* ls[1] = { cl.Get() };
    cq->ExecuteCommandLists(1, ls);
    if (FAILED(cq->Signal(fe.Get(), 1))) { return; }
    if (fe->GetCompletedValue() < 1) {
        HANDLE ev = CreateEventW(nullptr, FALSE, FALSE, nullptr);
        if (ev != nullptr) {
            (void)fe->SetEventOnCompletion(1, ev);
            (void)WaitForSingleObject(ev, 200);
            CloseHandle(ev);
        }
    }
    void* mp = nullptr;
    if (SUCCEEDED(rb->Map(0, nullptr, &mp)) && mp != nullptr) {
        const uint32_t* u = static_cast<const uint32_t*>(mp);
        uint32_t nz = 0u, mx = 0u;
        for (uint32_t i = 0u; i < 64u * 64u; ++i) {
            const uint32_t v = u[i];
            if (v != 0u) { ++nz; }
            const int32_t hi = static_cast<int32_t>(v >> 16);
            const uint32_t a = static_cast<uint32_t>(hi < 0 ? -hi : hi);
            if (a > mx) { mx = a; }
        }
        char b[192];
        std::snprintf(b, sizeof(b), "diag src %s: fmt=%u %ux%u block nonzero=%u/4096 maxabs=%u",
                      tag, static_cast<unsigned>(fmt), w, h, nz, mx);
        dbg(b);
        rb->Unmap(0, nullptr);
    }
}

// P-3 + DMA：本地编码 -> (内联拷贝 或 交给拷贝引擎)。
//   stage_idx/stream: 0=MV 1=depth 2=H；allow_dma=false 时保持内联（标题 list 车道）。
bool encode_staged(ID3D12GraphicsCommandList* cl, int stage_idx, int stream, uint32_t slot,
                   ID3D12Resource* src, D3D12_RESOURCE_STATES src_state, DXGI_FORMAT fmt,
                   ID3D12Resource* dst, uint32_t w, uint32_t h, bool sparse, bool allow_dma,
                   uint32_t src_w = 0, uint32_t src_h = 0) {
    static int told_e = 0;
    if (cl == nullptr || src == nullptr || dst == nullptr || g_dev == nullptr) {
        if (told_e < 3) { ++told_e;
            char b[192];
            std::snprintf(b, sizeof(b),
                "codec encode_staged NULL: cl=%p src=%p dst=%p dev=%p (stream=%d)",
                static_cast<void*>(cl), static_cast<void*>(src), static_cast<void*>(dst),
                static_cast<void*>(g_dev), stream); dbg(b); }
        return false; }
    if (stage_idx < 0 || stage_idx > 2 || stream < 0 || stream > 2) { return false; }
    static mgpu::fg::LosslessCodecGpu codec;
    if (!codec.init(g_dev) || !codec.supports_encode(fmt)) {
        if (told_e < 3) { ++told_e;
            char b[192];
            std::snprintf(b, sizeof(b),
                "codec encode_staged SKIP: init=%d support=%d fmt=%u (stream=%d)",
                codec.init(g_dev) ? 1 : 0, codec.supports_encode(fmt) ? 1 : 0,
                static_cast<unsigned>(fmt), stream); dbg(b); }
        return false; }
    const uint64_t need = dst->GetDesc().Width;
    if (need == 0ull) {
        if (told_e < 3) { ++told_e;
            char b[160];
            std::snprintf(b, sizeof(b),
                "codec encode_staged dst width=0 (stream=%d dim=%d)",
                stream, static_cast<int>(dst->GetDesc().Dimension)); dbg(b); }
        return false; }
    if (!g_stage[stage_idx] || g_stage_bytes[stage_idx] < need) {
        g_stage[stage_idx].Reset();
        D3D12_RESOURCE_DESC bd{};
        bd.Dimension = D3D12_RESOURCE_DIMENSION_BUFFER;
        bd.Width = need; bd.Height = 1; bd.DepthOrArraySize = 1; bd.MipLevels = 1;
        bd.Format = DXGI_FORMAT_UNKNOWN; bd.SampleDesc.Count = 1;
        bd.Layout = D3D12_TEXTURE_LAYOUT_ROW_MAJOR;
        bd.Flags = D3D12_RESOURCE_FLAG_ALLOW_UNORDERED_ACCESS;
        D3D12_HEAP_PROPERTIES hp{}; hp.Type = D3D12_HEAP_TYPE_DEFAULT;
        hp.CreationNodeMask = 1; hp.VisibleNodeMask = 1;
        if (FAILED(g_dev->CreateCommittedResource(&hp, D3D12_HEAP_FLAG_NONE, &bd,
                D3D12_RESOURCE_STATE_COMMON, nullptr, IID_PPV_ARGS(&g_stage[stage_idx])))) {
            g_stage_bytes[stage_idx] = 0ull;
            return false;
        }
        g_stage_bytes[stage_idx] = need;
        g_stage_state[stage_idx] = D3D12_RESOURCE_STATE_COMMON;
    }
    auto bar = [&](ID3D12Resource* r, D3D12_RESOURCE_STATES a, D3D12_RESOURCE_STATES b) {
        if (r == nullptr || a == b) { return; }
        D3D12_RESOURCE_BARRIER t{};
        t.Type = D3D12_RESOURCE_BARRIER_TYPE_TRANSITION;
        t.Transition.pResource = r;
        t.Transition.Subresource = D3D12_RESOURCE_BARRIER_ALL_SUBRESOURCES;
        t.Transition.StateBefore = a;
        t.Transition.StateAfter = b;
        cl->ResourceBarrier(1, &t);
    };
    const D3D12_RESOURCE_STATES slot_before = g_slot_state[stream][slot];
    bar(src, src_state, D3D12_RESOURCE_STATE_NON_PIXEL_SHADER_RESOURCE);
    bar(g_stage[stage_idx].Get(), g_stage_state[stage_idx], D3D12_RESOURCE_STATE_UNORDERED_ACCESS);
    // ★ 2026-12-12 诊断：容量 vs 需要（cap_tiles 不足 ⇒ 只编码一部分 ⇒ 其余像素保持 0，
    //   现象就是"能解出来但半边/整块是零"）。每个流各印一次。
    {
        static int told_cap = 0;
        if (told_cap < 6) { ++told_cap;
            const uint64_t wt = static_cast<uint64_t>((w + 31u) / 32u) * ((h + 7u) / 8u);
            const uint64_t cap = dst->GetDesc().Width / 1056ull;
            char b[224];
            std::snprintf(b, sizeof(b),
                "stage enc: stream=%d %ux%u dstB=%llu want_tiles=%llu cap_tiles=%llu needB=%llu %s",
                stream, w, h,
                static_cast<unsigned long long>(dst->GetDesc().Width),
                static_cast<unsigned long long>(wt),
                static_cast<unsigned long long>(cap),
                static_cast<unsigned long long>(wt * 1056ull),
                (wt > cap) ? "TRUNCATED" : "ok");
            dbg(b);
        }
    }
    codec.encode(cl, g_dev, src, g_stage[stage_idx].Get(), w, h, fmt, sparse, src_w, src_h);
    {
        D3D12_RESOURCE_BARRIER u{};
        u.Type = D3D12_RESOURCE_BARRIER_TYPE_UAV;
        u.UAV.pResource = g_stage[stage_idx].Get();
        cl->ResourceBarrier(1, &u);
    }
    bar(g_stage[stage_idx].Get(), D3D12_RESOURCE_STATE_UNORDERED_ACCESS,
        D3D12_RESOURCE_STATE_COPY_SOURCE);
    bar(dst, slot_before, D3D12_RESOURCE_STATE_COPY_DEST);
    const bool dma = allow_dma && g_dma_copy_on && g_dma_enabled &&
                     g_pending_copy_n < 4u &&
                     cl->GetType() != D3D12_COMMAND_LIST_TYPE_COPY;
    if (dma) {
        // 交给拷贝引擎（3D 引擎不发这次跨卡写；状态已在本 list 上转好）
        PendingCopy& pc = g_pending_copy[g_pending_copy_n++];
        pc.stream = stream; pc.slot = slot; pc.dst = dst; pc.bytes = need;
        g_stage_state[stage_idx] = D3D12_RESOURCE_STATE_COPY_SOURCE;
        g_slot_state[stream][slot] = D3D12_RESOURCE_STATE_COPY_DEST;
    } else {
        cl->CopyBufferRegion(dst, 0, g_stage[stage_idx].Get(), 0, need);
        bar(dst, D3D12_RESOURCE_STATE_COPY_DEST, D3D12_RESOURCE_STATE_COMMON);
        bar(g_stage[stage_idx].Get(), D3D12_RESOURCE_STATE_COPY_SOURCE,
            D3D12_RESOURCE_STATE_COMMON);
        g_stage_state[stage_idx] = D3D12_RESOURCE_STATE_COMMON;
        g_slot_state[stream][slot] = D3D12_RESOURCE_STATE_COMMON;
    }
    bar(src, D3D12_RESOURCE_STATE_NON_PIXEL_SHADER_RESOURCE, src_state);
    return true;
}

bool encode_to_slot_staged(ID3D12GraphicsCommandList* cl, int stage_idx, int stream, uint32_t slot,
                           ID3D12Resource* src, D3D12_RESOURCE_STATES src_state, DXGI_FORMAT fmt,
                           ID3D12Resource* dst, uint32_t w, uint32_t h,
                           uint32_t src_w = 0, uint32_t src_h = 0) {
    return encode_staged(cl, stage_idx, stream, slot, src, src_state, fmt, dst, w, h, false, true,
                         src_w, src_h);
}

// ---- H 车道：降采样+PQ 的内核与目标 ----------------------------------------
ComPtr<ID3D12RootSignature> g_h_rs;
ComPtr<ID3D12PipelineState> g_h_pso;
ComPtr<ID3D12DescriptorHeap> g_h_heap;

bool ensure_h_objects(uint32_t w, uint32_t h) {
    if (g_dev == nullptr || w < 16u || h < 16u) { return false; }
    if (g_ui_local && g_h_pso) {
        const D3D12_RESOURCE_DESC d = g_ui_local->GetDesc();
        if (static_cast<uint32_t>(d.Width) == w && d.Height == h) { return true; }
    }
    g_ui_local.Reset();
    D3D12_RESOURCE_DESC rd{};
    rd.Dimension = D3D12_RESOURCE_DIMENSION_TEXTURE2D;
    rd.Width = w; rd.Height = h;
    rd.DepthOrArraySize = 1; rd.MipLevels = 1;
    rd.Format = DXGI_FORMAT_R10G10B10A2_UNORM;
    rd.SampleDesc.Count = 1;
    rd.Layout = D3D12_TEXTURE_LAYOUT_UNKNOWN;
    rd.Flags = D3D12_RESOURCE_FLAG_ALLOW_UNORDERED_ACCESS;
    D3D12_HEAP_PROPERTIES hp{}; hp.Type = D3D12_HEAP_TYPE_DEFAULT;
    hp.CreationNodeMask = 1; hp.VisibleNodeMask = 1;
    if (FAILED(g_dev->CreateCommittedResource(&hp, D3D12_HEAP_FLAG_NONE, &rd,
            D3D12_RESOURCE_STATE_COMMON, nullptr, IID_PPV_ARGS(&g_ui_local)))) {
        dbg("h: target alloc FAILED");
        return false;
    }
    if (!g_h_rs) {
        D3D12_DESCRIPTOR_RANGE rr[2]{};
        rr[0].RangeType = D3D12_DESCRIPTOR_RANGE_TYPE_SRV; rr[0].NumDescriptors = 1;
        rr[0].BaseShaderRegister = 0;
        rr[1].RangeType = D3D12_DESCRIPTOR_RANGE_TYPE_UAV; rr[1].NumDescriptors = 1;
        rr[1].BaseShaderRegister = 0;
        D3D12_ROOT_PARAMETER pr[3]{};
        pr[0].ParameterType = D3D12_ROOT_PARAMETER_TYPE_32BIT_CONSTANTS;
        pr[0].Constants.Num32BitValues = 4; pr[0].Constants.ShaderRegister = 0;
        pr[1].ParameterType = D3D12_ROOT_PARAMETER_TYPE_DESCRIPTOR_TABLE;
        pr[1].DescriptorTable.NumDescriptorRanges = 1; pr[1].DescriptorTable.pDescriptorRanges = &rr[0];
        pr[2].ParameterType = D3D12_ROOT_PARAMETER_TYPE_DESCRIPTOR_TABLE;
        pr[2].DescriptorTable.NumDescriptorRanges = 1; pr[2].DescriptorTable.pDescriptorRanges = &rr[1];
        D3D12_ROOT_SIGNATURE_DESC rsd{}; rsd.NumParameters = 3; rsd.pParameters = pr;
        ComPtr<ID3DBlob> sig, err;
        if (FAILED(D3D12SerializeRootSignature(&rsd, D3D_ROOT_SIGNATURE_VERSION_1, &sig, &err))) {
            return false;
        }
        if (FAILED(g_dev->CreateRootSignature(0, sig->GetBufferPointer(), sig->GetBufferSize(),
                                              IID_PPV_ARGS(&g_h_rs)))) {
            return false;
        }
        D3D12_DESCRIPTOR_HEAP_DESC hd{};
        hd.Type = D3D12_DESCRIPTOR_HEAP_TYPE_CBV_SRV_UAV;
        hd.NumDescriptors = 2; hd.Flags = D3D12_DESCRIPTOR_HEAP_FLAG_SHADER_VISIBLE;
        if (FAILED(g_dev->CreateDescriptorHeap(&hd, IID_PPV_ARGS(&g_h_heap)))) { return false; }
    }
    if (!g_h_pso) {
        void* raw = nullptr; const char* how = nullptr;
        if (!mgpu::fg::pso_from_cso_or_dev(g_dev, g_h_rs.Get(), "hudless_down",
                                           "shaders/hudless_down.hlsl", "main", &raw, &how)) {
            dbg("h: pso unavailable (cso missing)");
            return false;
        }
        g_h_pso.Attach(static_cast<ID3D12PipelineState*>(raw));
        char b[96]; std::snprintf(b, sizeof(b), "h: pso=%s", (how != nullptr) ? how : "?");
        dbg(b);
    }
    return true;
}

bool record_h_down(ID3D12GraphicsCommandList* cl, ID3D12Resource* src,
                   D3D12_RESOURCE_STATES src_state, uint32_t w, uint32_t h) {
    if (cl == nullptr || src == nullptr || g_ui_local == nullptr) { return false; }
    auto bar = [&](ID3D12Resource* r, D3D12_RESOURCE_STATES a, D3D12_RESOURCE_STATES b) {
        if (r == nullptr || a == b) { return; }
        D3D12_RESOURCE_BARRIER t{};
        t.Type = D3D12_RESOURCE_BARRIER_TYPE_TRANSITION;
        t.Transition.pResource = r;
        t.Transition.Subresource = D3D12_RESOURCE_BARRIER_ALL_SUBRESOURCES;
        t.Transition.StateBefore = a;
        t.Transition.StateAfter = b;
        cl->ResourceBarrier(1, &t);
    };
    const auto inc = g_dev->GetDescriptorHandleIncrementSize(D3D12_DESCRIPTOR_HEAP_TYPE_CBV_SRV_UAV);
    D3D12_CPU_DESCRIPTOR_HANDLE cpu = g_h_heap->GetCPUDescriptorHandleForHeapStart();
    const D3D12_RESOURCE_DESC sd = src->GetDesc();
    const bool fp16 = (sd.Format == DXGI_FORMAT_R16G16B16A16_FLOAT ||
                       sd.Format == DXGI_FORMAT_R16G16B16A16_TYPELESS);
    D3D12_SHADER_RESOURCE_VIEW_DESC sv{};
    sv.Format = fp16 ? DXGI_FORMAT_R16G16B16A16_FLOAT : DXGI_FORMAT_R10G10B10A2_UNORM;
    sv.ViewDimension = D3D12_SRV_DIMENSION_TEXTURE2D;
    sv.Shader4ComponentMapping = D3D12_DEFAULT_SHADER_4_COMPONENT_MAPPING;
    sv.Texture2D.MipLevels = 1;
    g_dev->CreateShaderResourceView(src, &sv, cpu);
    D3D12_CPU_DESCRIPTOR_HANDLE c2 = cpu; c2.ptr += inc;
    D3D12_UNORDERED_ACCESS_VIEW_DESC uv{};
    uv.Format = DXGI_FORMAT_R10G10B10A2_UNORM;
    uv.ViewDimension = D3D12_UAV_DIMENSION_TEXTURE2D;
    g_dev->CreateUnorderedAccessView(g_ui_local.Get(), nullptr, &uv, c2);
    bar(src, src_state, D3D12_RESOURCE_STATE_NON_PIXEL_SHADER_RESOURCE);
    bar(g_ui_local.Get(), D3D12_RESOURCE_STATE_COMMON, D3D12_RESOURCE_STATE_UNORDERED_ACCESS);
    ID3D12DescriptorHeap* heaps[1] = { g_h_heap.Get() };
    cl->SetDescriptorHeaps(1, heaps);
    cl->SetComputeRootSignature(g_h_rs.Get());
    cl->SetPipelineState(g_h_pso.Get());
    const uint32_t cb[4] = { g_h_div, fp16 ? 0u : 1u, w, h };
    cl->SetComputeRoot32BitConstants(0, 4, cb, 0);
    cl->SetComputeRootDescriptorTable(1, g_h_heap->GetGPUDescriptorHandleForHeapStart());
    D3D12_GPU_DESCRIPTOR_HANDLE gu = g_h_heap->GetGPUDescriptorHandleForHeapStart();
    gu.ptr += inc;
    cl->SetComputeRootDescriptorTable(2, gu);
    cl->Dispatch((w + 7u) / 8u, (h + 7u) / 8u, 1);
    {
        D3D12_RESOURCE_BARRIER u{};
        u.Type = D3D12_RESOURCE_BARRIER_TYPE_UAV;
        u.UAV.pResource = g_ui_local.Get();
        cl->ResourceBarrier(1, &u);
    }
    bar(g_ui_local.Get(), D3D12_RESOURCE_STATE_UNORDERED_ACCESS, D3D12_RESOURCE_STATE_COMMON);
    bar(src, D3D12_RESOURCE_STATE_NON_PIXEL_SHADER_RESOURCE, src_state);
    return true;
}

// H 走 raw 纹理槽时的落地：g_ui_local -> 槽（一次 CopyTextureRegion，不走码流）
bool copy_h_to_slot(ID3D12GraphicsCommandList* cl, ID3D12Resource* dst, uint32_t uslot,
                    uint32_t w, uint32_t h) {
    if (cl == nullptr || dst == nullptr || g_ui_local == nullptr) { return false; }
    if (dst->GetDesc().Dimension != D3D12_RESOURCE_DIMENSION_TEXTURE2D) { return false; }
    auto bar = [&](ID3D12Resource* r, D3D12_RESOURCE_STATES a, D3D12_RESOURCE_STATES b) {
        if (r == nullptr || a == b) { return; }
        D3D12_RESOURCE_BARRIER t{};
        t.Type = D3D12_RESOURCE_BARRIER_TYPE_TRANSITION;
        t.Transition.pResource = r;
        t.Transition.Subresource = D3D12_RESOURCE_BARRIER_ALL_SUBRESOURCES;
        t.Transition.StateBefore = a;
        t.Transition.StateAfter = b;
        cl->ResourceBarrier(1, &t);
    };
    const D3D12_RESOURCE_STATES before = g_slot_state[2][uslot];
    bar(g_ui_local.Get(), D3D12_RESOURCE_STATE_COMMON, D3D12_RESOURCE_STATE_COPY_SOURCE);
    bar(dst, before, D3D12_RESOURCE_STATE_COPY_DEST);
    D3D12_TEXTURE_COPY_LOCATION sc{};
    sc.pResource = g_ui_local.Get();
    sc.Type = D3D12_TEXTURE_COPY_TYPE_SUBRESOURCE_INDEX;
    sc.SubresourceIndex = 0;
    D3D12_TEXTURE_COPY_LOCATION dc{};
    dc.pResource = dst;
    dc.Type = D3D12_TEXTURE_COPY_TYPE_SUBRESOURCE_INDEX;
    dc.SubresourceIndex = 0;
    const D3D12_BOX box{ 0, 0, 0, w, h, 1 };
    cl->CopyTextureRegion(&dc, 0, 0, 0, &sc, &box);
    bar(dst, D3D12_RESOURCE_STATE_COPY_DEST, D3D12_RESOURCE_STATE_COMMON);
    bar(g_ui_local.Get(), D3D12_RESOURCE_STATE_COPY_SOURCE, D3D12_RESOURCE_STATE_COMMON);
    g_slot_state[2][uslot] = D3D12_RESOURCE_STATE_COMMON;
    return true;
}

// ★ 45 §2（P2）：H 已经是目标几何时的落地 —— **任意源**纹理 -> 槽（一次 CopyTextureRegion）。
//   与 copy_h_to_slot 的唯一区别是源可以不是 g_ui_local（快照直出 H 几何时就是它）。
bool copy_src_to_slot(ID3D12GraphicsCommandList* cl, ID3D12Resource* src,
                      D3D12_RESOURCE_STATES src_state, ID3D12Resource* dst, uint32_t uslot,
                      uint32_t w, uint32_t h) {
    if (cl == nullptr || src == nullptr || dst == nullptr) { return false; }
    if (dst->GetDesc().Dimension != D3D12_RESOURCE_DIMENSION_TEXTURE2D) { return false; }
    auto bar = [&](ID3D12Resource* r, D3D12_RESOURCE_STATES a, D3D12_RESOURCE_STATES b) {
        if (r == nullptr || a == b) { return; }
        D3D12_RESOURCE_BARRIER t{};
        t.Type = D3D12_RESOURCE_BARRIER_TYPE_TRANSITION;
        t.Transition.pResource = r;
        t.Transition.Subresource = D3D12_RESOURCE_BARRIER_ALL_SUBRESOURCES;
        t.Transition.StateBefore = a;
        t.Transition.StateAfter = b;
        cl->ResourceBarrier(1, &t);
    };
    const D3D12_RESOURCE_STATES before = g_slot_state[2][uslot];
    bar(src, src_state, D3D12_RESOURCE_STATE_COPY_SOURCE);
    bar(dst, before, D3D12_RESOURCE_STATE_COPY_DEST);
    D3D12_TEXTURE_COPY_LOCATION sc{};
    sc.pResource = src;
    sc.Type = D3D12_TEXTURE_COPY_TYPE_SUBRESOURCE_INDEX;
    sc.SubresourceIndex = 0;
    D3D12_TEXTURE_COPY_LOCATION dc{};
    dc.pResource = dst;
    dc.Type = D3D12_TEXTURE_COPY_TYPE_SUBRESOURCE_INDEX;
    dc.SubresourceIndex = 0;
    const D3D12_BOX box{ 0, 0, 0, w, h, 1 };
    cl->CopyTextureRegion(&dc, 0, 0, 0, &sc, &box);
    bar(dst, D3D12_RESOURCE_STATE_COPY_DEST, D3D12_RESOURCE_STATE_COMMON);
    bar(src, D3D12_RESOURCE_STATE_COPY_SOURCE, src_state);
    g_slot_state[2][uslot] = D3D12_RESOURCE_STATE_COMMON;
    return true;
}

// patch/H 的入口：走 stage 2（沿用 P-3 + DMA 的实现）
bool encode_patch_into_slot(ID3D12GraphicsCommandList* cl, ID3D12Resource* dst, uint32_t slot,
                            uint32_t w, uint32_t h, bool allow_dma) {
    if (g_ui_local == nullptr) { return false; }
    return encode_staged(cl, 2, 2, slot, g_ui_local.Get(), D3D12_RESOURCE_STATE_COMMON,
                         DXGI_FORMAT_R10G10B10A2_UNORM, dst, w, h, ui_sparse_on(), allow_dma);
}

bool record_patch_on_title_list(ID3D12GraphicsCommandList* cl, uint32_t slot) {
    if (cl == nullptr || g_c == nullptr || g_dev == nullptr) { return false; }
    if (g_c->streams[xm::kStreamUi].slots == 0u || g_c->streams[xm::kStreamUi].codec == 0u) { return false; }
    if (g_pending.bb == nullptr || g_pending.dh == nullptr) { return false; }
    if (g_pending.pw < 64u || g_pending.ph < 64u) { return false; }
    const uint32_t uslot = slot % g_c->streams[xm::kStreamUi].slots;
    ID3D12Resource* dst = g_slot[uslot].ui.Get();
    if (dst == nullptr) { return false; }
    auto bar = [&](ID3D12Resource* r, D3D12_RESOURCE_STATES a, D3D12_RESOURCE_STATES b) {
        if (r == nullptr || a == b) { return; }
        D3D12_RESOURCE_BARRIER t{};
        t.Type = D3D12_RESOURCE_BARRIER_TYPE_TRANSITION;
        t.Transition.pResource = r;
        t.Transition.Subresource = D3D12_RESOURCE_BARRIER_ALL_SUBRESOURCES;
        t.Transition.StateBefore = a;
        t.Transition.StateAfter = b;
        cl->ResourceBarrier(1, &t);
    };
    bar(g_pending.bb, g_pending.bbs, D3D12_RESOURCE_STATE_NON_PIXEL_SHADER_RESOURCE);
    bar(g_pending.dh, g_pending.dhs, D3D12_RESOURCE_STATE_NON_PIXEL_SHADER_RESOURCE);
    const bool synth_ok = synth_patch(cl, g_pending.bb, g_pending.dh, nullptr,
                                      g_pending.pw, g_pending.ph);
    bool ok = false;
    if (synth_ok) {
        ok = encode_patch_into_slot(cl, dst, uslot, g_pending.pw, g_pending.ph, false);
    }
    bar(g_pending.bb, D3D12_RESOURCE_STATE_NON_PIXEL_SHADER_RESOURCE, g_pending.bbs);
    bar(g_pending.dh, D3D12_RESOURCE_STATE_NON_PIXEL_SHADER_RESOURCE, g_pending.dhs);
    return ok;
}

void MGPU_FG_CALL on_record(const MgpuFgFrame* f, void* /*user*/) {
    if (f == nullptr) { return; }
    ++g_dbg_rec;
    // ★ 2026-12-14（传输协议）：记录路径也要应用协商（有些标题在没有 Present 时也记录）。
    mgpu::fg::xm::tx::poll(g_sync);
    // ★★ 生产者**不做任何传输初始化**：没有消费者的 TransportPlan 就不建槽/不记录。
    if (!mgpu::fg::xm::tx::plan_ready()) {
        g_pending.valid = false;
        ++g_dbg_e_state;
        return;
    }
    if ((g_dbg_rec % 240ull) == 0ull) {
        char b[320];
        std::snprintf(b, sizeof(b),
            "sum: phase=%u slots=%d marker_on=%d stamped=%llu skip_fmt=%llu skip_other=%llu"
            " early(mv=%llu dev=%llu size=%llu state=%llu unsup=%llu) ui_patch=%d"
            " h_stale=%llu/%llu(age=%ums)",
            static_cast<unsigned>(g_psess.phase),
            static_cast<int>(InterlockedCompareExchange(&g_slots_state, 0, 0)),
            g_marker_on ? 1 : 0, g_dbg_stamp_ok, g_dbg_skip_fmt, g_dbg_skip_other,
            g_dbg_e_mv, g_dbg_e_dev, g_dbg_e_size, g_dbg_e_state, g_dbg_e_unsup,
            g_ui_patch ? 1 : 0,
            g_h_stale_uses, g_h_stale_drops, static_cast<unsigned>(g_h_stale_age_ms));
        dbg(b);
    }
    {   // ★ 诊断：on_record 是否被调用、marker 开关与设备状态
        static int rdbg = 0;
        if (rdbg < 3) { ++rdbg;
            char b[160];
            std::snprintf(b, sizeof(b), "rec dbg: marker_on=%d dev=%p list=%p cmdopen=%d slots_state=%d",
                          g_marker_on ? 1 : 0, static_cast<void*>(g_dev),
                          static_cast<void*>(f->cmd_list),
                          (f->flags & MGPU_FG_FRAME_CMD_OPEN) ? 1 : 0,
                          (int)InterlockedCompareExchange(&g_slots_state, 0, 0));
            dbg(b);
        }
    }
    // 每**帧**清一次 patch 状态（两条 record lane 共用同一个 frame_qpc_ms，
    // 所以既不会重复 claim 槽，也不会把上一帧没发布出去的槽带过来）。
    {
        static uint64_t s_rec_qpc = 0;
        if (f->frame_qpc_ms != 0ull && f->frame_qpc_ms != s_rec_qpc) {
            s_rec_qpc = f->frame_qpc_ms;
            g_patch_on_title = false;
            g_rec_slot_valid = false;
            g_patch_pending = false;
        }
    }
    auto* mv = static_cast<ID3D12Resource*>(f->stream[MGPU_FG_STREAM_MV].resource);
    auto* dp = static_cast<ID3D12Resource*>(f->stream[MGPU_FG_STREAM_DEPTH].resource);
    if (mv == nullptr || dp == nullptr) { ++g_dbg_e_mv; return; }
    if (g_dev == nullptr) {
        Microsoft::WRL::ComPtr<ID3D12Device> dv;
        if (SUCCEEDED(mv->GetDevice(IID_PPV_ARGS(&dv))) && dv) {
            g_dev = dv.Detach();
            char b[64]; std::snprintf(b, sizeof(b), "dev: from MV (not f->device)"); dbg(b);
        } else if (f->device != nullptr) {
            g_dev = static_cast<ID3D12Device*>(f->device);
            dbg("dev: from f->device");
        }
    }
    if (g_dev == nullptr) { ++g_dbg_e_dev; return; }
    const D3D12_RESOURCE_DESC md = mv->GetDesc();
    const D3D12_RESOURCE_DESC dd = dp->GetDesc();
    if (md.Width != dd.Width || md.Height != dd.Height) { ++g_dbg_e_size; return; }
    // canonical 码流的几何前提：源必须是 **32 bit/像素**（MV=R16G16_FLOAT，depth=R32/D32）。
    // 宽 depth（R32G8X24 / D32S8）要渲染卡上先做一次转换 pass —— 那属于"测完再开"的
    // 降级方案（13 §13.8），这里**直接声明不支持**，绝不把解不出来的码流发出去。
    if (g_transport == kTransportCodec) {
        auto px32 = [](DXGI_FORMAT f) {
            switch (f) {
                case DXGI_FORMAT_R16G16_FLOAT:
                case DXGI_FORMAT_R16G16_TYPELESS:
                case DXGI_FORMAT_R32_FLOAT:
                case DXGI_FORMAT_R32_TYPELESS:
                case DXGI_FORMAT_R32_UINT: return true;
                // D32_FLOAT（非 typeless）无法建 SRV 视图 → 需要一次转换/typeless 重绑，
                // 属于"降级方案"，canonical 下直接判不支持。
                default: return false;
            }
        };
        if (!px32(md.Format) || !px32(dd.Format)) {
            declare_unsupported(xm::kXmUnsupportedCodecFmt);
            g_pending.valid = false;
            return;
        }
    }
    static int rn = 0;
    if (rn < 5) { ++rn; char b[160]; std::snprintf(b, sizeof(b),
        "rec w=%u h=%u mvf=%u df=%u dev=%p", (unsigned)md.Width, (unsigned)md.Height,
        (unsigned)md.Format, (unsigned)dd.Format, (void*)g_dev); dbg(b); }
    // ★ 身份诊断（rec2）：把"标题自己声明的 render/output 尺寸 + mode + generation"
    //   和实际的 MV 资源一起打出来。用来判断 2560x1440 到底是
    //     (a) 另一个 NGX 特征（render=output=3840 但 MV=1440）还是
    //     (b) 真的 DLSS-Quality（render=2560、output=3840）。
    //   前 8 条全打，之后只在"元组变化"时打。
    {
        static int dn = 0;
        static uint32_t l_mw = 0, l_mh = 0, l_rw = 0, l_rh = 0, l_ow = 0, l_oh = 0;
        static uint32_t l_mode = 0xFFFFFFFFu, l_gen = 0xFFFFFFFFu;
        static void*    l_res = nullptr;
        const bool chg = (static_cast<uint32_t>(md.Width) != l_mw ||
                          static_cast<uint32_t>(md.Height) != l_mh ||
                          f->render_w != l_rw || f->render_h != l_rh ||
                          f->output_w != l_ow || f->output_h != l_oh ||
                          f->mode != l_mode || f->generation != l_gen);
        static ULONGLONG s_rec_log_ms = 0;
        const ULONGLONG now_ms = GetTickCount64();
        if ((dn < 8 || chg) && (dn < 8 || now_ms - s_rec_log_ms >= 1000ull)) {
            s_rec_log_ms = now_ms;
            ++dn;
            char b[288];
            std::snprintf(b, sizeof(b),
                          "rec2: mv=%ux%u fmt=%u dfmt=%u | render=%ux%u output=%ux%u mode=%u gen=%u"
                          " | dpid=%llu cmd=%p mvres=%p",
                          static_cast<unsigned>(md.Width), static_cast<unsigned>(md.Height),
                          static_cast<unsigned>(md.Format), static_cast<unsigned>(dd.Format),
                          f->render_w, f->render_h, f->output_w, f->output_h,
                          f->mode, f->generation,
                          static_cast<unsigned long long>(f->present_id),
                          f->cmd_list, static_cast<void*>(mv));
            dbg(b);
            l_mw = static_cast<uint32_t>(md.Width); l_mh = static_cast<uint32_t>(md.Height);
            l_rw = f->render_w; l_rh = f->render_h; l_ow = f->output_w; l_oh = f->output_h;
            l_mode = f->mode; l_gen = f->generation; l_res = mv;
        }
    }
    const uint32_t rw = static_cast<uint32_t>(md.Width), rh = static_cast<uint32_t>(md.Height);
    const LONG st = InterlockedCompareExchange(&g_slots_state, 0, 0);
    // ★ DLSS 档位切换会改渲染分辨率。槽是按首帧尺寸放置的，如果继续往旧尺寸槽里
    //   CopyTextureRegion 新尺寸 -> 设备移除/游戏崩溃（22:35 实测）。这里直接停发
    //   记录（consumer 会回 1X），并提示需要重启 consumer；绝不越界拷贝。
    // patch 几何（输出/面板尺寸）：首帧/分辨率变化都从这里取，重建判据也包含它。
    uint32_t pw = 0, ph = 0;
    patch_dims_from_frame(f, rw, rh, &pw, &ph);
    // ★★ 2026-12-14（传输计划）：UI 流的显式尺寸（0 = 用输出/面板尺寸）。
    if (mgpu::fg::xm::tx::plan_ready()) {
        const auto& us = mgpu::fg::xm::tx::spec(mgpu::fg::xm::kStreamUi);
        if (us.width != 0u && us.height != 0u) { pw = us.width; ph = us.height; }
    }
    const bool render_changed = (rw != g_slw || rh != g_slh || md.Format != g_hmvf);
    const bool patch_changed  = (pw != g_patch_w || ph != g_patch_h);
    if (st == 2 && (render_changed || patch_changed)) {
        // ★ 先判"变小"：那不是渲染尺寸变了，而是**另一个 NGX 特征**的记录上来了。
        //   实测 CP2077 用 DLAA（渲染=输出=3840x2160）时会交替收到 2560x1440 的 MV
        //   （=4K 的 DLSS-Quality 比例，来自 DLSS Ray Reconstruction/降噪那条链路）。
        //   那种记录对 FG 无用（我们的 colour 是 4K），**绝不能用它重建槽** ——
        //   否则每帧都触发 1GB 重排（历史：一局 175 次 + 与 publish 竞态导致崩溃）。
        if (render_changed && rw <= g_slw && rh <= g_slh && md.Format == g_hmvf) {
            static uint32_t small_n = 0;
            ++small_n;
            if (small_n <= 5 || (small_n % 500u) == 0u) {
                char b[192];
                std::snprintf(b, sizeof(b),
                              "record: ignore %ux%u (slots at %ux%u) - other NGX feature, n=%u",
                              rw, rh, g_slw, g_slh, small_n);
                dbg(b);
            }
            // ★ 不要清 g_pending：同一游戏帧里我们可能已经收到过 4K 那份记录，
            //   这一份只是同帧的另一个特征；清了就等于把这一帧整帧丢掉（消费者饿死）。
            return;
        }
        // 只有**更大**的尺寸才是真的换了输出分辨率 -> 重建
        static uint32_t relayout_n = 0;
        char b[224];
        std::snprintf(b, sizeof(b),
                      "record: render size GROW %ux%u -> %ux%u (fmt %u->%u);"
                      " re-layout slots #%u (consumer reopens via anchor)",
                      g_slw, g_slh, rw, rh, (unsigned)g_hmvf, (unsigned)md.Format,
                      ++relayout_n);
        dbg(b);
        g_pending.valid = false;
        g_cmd_open_pending = false;
        // 异步按新尺寸重建槽/映射；期间停发记录（consumer 会回 1X）。
        if (InterlockedCompareExchange(&g_init_pending, 1, 0) == 0) {
            InterlockedExchange(&g_slots_state, 0);
            start_slot_init(rw, rh, md.Format, DXGI_FORMAT_R32_TYPELESS, pw, ph);
        }
        return;
    }
    if (st == 0) {
        if (InterlockedCompareExchange(&g_init_pending, 1, 0) == 0) {
            InterlockedExchange(&g_slots_state, 1);
            dbg("slots: init async");
            start_slot_init(rw, rh, md.Format, DXGI_FORMAT_R32_TYPELESS, pw, ph);
        }
        return;
    }
    if (st != 2) {
        if (st == (int)0xFFFFFFFFu) { ++g_dbg_e_unsup; } else { ++g_dbg_e_state; }
        // -1 = 本会话已判定不支持（13 §13.8）：只汇报一次，不再重试、不退回纹理槽。
        static bool told_fail = false;
        if (!told_fail) {
            told_fail = true;
            if (g_c != nullptr && g_c->unsupported != 0u) {
                char b[224];
                std::snprintf(b, sizeof(b),
                              "record: transport disabled - UNSUPPORTED %s (reason=%u)",
                              mgpu::fg::xm::unsupported_text(g_c->unsupported_reason),
                              g_c->unsupported_reason);
                dbg(b);
            } else {
                dbg("record: transport disabled (slot init failed) - FG inputs not produced");
            }
        }
        return;
    }
    g_pending.valid = true; g_pending.mv = mv; g_pending.dp = dp;
    g_pending.w = static_cast<uint32_t>(md.Width); g_pending.h = static_cast<uint32_t>(md.Height);
    g_pending.mvf = md.Format; g_pending.df = dd.Format;
    g_mvs = to_state(f->stream[MGPU_FG_STREAM_MV].state);
    g_dps = to_state(f->stream[MGPU_FG_STREAM_DEPTH].state);
    // 诊断（13 §13.8）：patch 需要 P=backbuffer + H=hudless 同尺寸。这两条一次性日志
    // 直接回答"是没给 HUDLESS，还是尺寸对不上"（否则只能靠猜）。
    {
        static uint32_t s_rec = 0;
        static bool told_h_yes = false;
        static bool told_h_no = false;
        ++s_rec;
        if (g_pending.bb != nullptr && g_pending.dh != nullptr) {
            if (!told_h_yes) {
                told_h_yes = true;
                char b[200];
                std::snprintf(b, sizeof(b),
                              "patch: P+H ready (%ux%u, ui slots %u codec %u) -> synth enabled",
                              g_patch_w, g_patch_h,
                              (g_c != nullptr) ? g_c->streams[xm::kStreamUi].slots : 0u,
                              (g_c != nullptr) ? g_c->streams[xm::kStreamUi].codec : 0u);
                dbg(b);
            }
        } else if (s_rec > 180u && !told_h_no) {
            // 等 ~6 秒再下结论：hudless 常常比主记录晚出现
            told_h_no = true;
            char b[224];
            std::snprintf(b, sizeof(b),
                          "patch: OFF - src %s (bb=%p dh=%p, patch %ux%u, ui slots %u codec %u)",
                          (g_pending.bb == nullptr) ? "NO backbuffer" : "NO hudless in record",
                          static_cast<void*>(g_pending.bb), static_cast<void*>(g_pending.dh),
                          g_patch_w, g_patch_h,
                          (g_c != nullptr) ? g_c->streams[xm::kStreamUi].slots : 0u,
                          (g_c != nullptr) ? g_c->streams[xm::kStreamUi].codec : 0u);
            dbg(b);
        }
    }

    //   P = BACKBUFFER（含 UI 的最终画面），H = HUDLESS；**游戏提供的 UI 流一律不用**。
    //   两者必须同尺寸（patch 的几何 = 输出尺寸），否则本帧没有 patch。
    g_pending.pw = pw; g_pending.ph = ph;
    g_pending.bb = static_cast<ID3D12Resource*>(f->stream[MGPU_FG_STREAM_BACKBUFFER].resource);
    g_pending.dh = static_cast<ID3D12Resource*>(f->stream[MGPU_FG_STREAM_HUDLESS].resource);
    if (g_pending.bb != nullptr) {
        const D3D12_RESOURCE_DESC bd = g_pending.bb->GetDesc();
        g_pending.bbf = bd.Format;
        g_pending.bbs = to_state(f->stream[MGPU_FG_STREAM_BACKBUFFER].state);
    }
    if (g_pending.dh != nullptr) {
        const D3D12_RESOURCE_DESC hd = g_pending.dh->GetDesc();
        g_pending.dhf = hd.Format;
        g_pending.dhs = to_state(f->stream[MGPU_FG_STREAM_HUDLESS].state);
        // H 必须与 P 同尺寸（逐像素做差）；不同尺寸就不做 patch（宁可不糊也不喂错）
        if (static_cast<uint32_t>(hd.Width) != pw || static_cast<uint32_t>(hd.Height) != ph) {
            static bool told_size = false;
            if (!told_size) {
                told_size = true;
                char b[200];
                std::snprintf(b, sizeof(b),
                              "patch: hudless %ux%u != P %ux%u -> patch disabled this session",
                              static_cast<unsigned>(hd.Width), static_cast<unsigned>(hd.Height),
                              pw, ph);
                dbg(b);
            }
            g_pending.dh = nullptr;
        } else {
            // ★ 缓存的是"我们 AddRef 住的"指针：游戏销毁/重建纹理时旧对象仍活着（不会悬空），
            //   但我们会用 desc 校验它还是不是同一块几何（见下面的兜底分支）。
            if (g_last_hudless != g_pending.dh) {
                if (g_last_hudless != nullptr) { g_last_hudless->Release(); }
                g_pending.dh->AddRef();
                g_last_hudless = g_pending.dh;
            }
            g_last_hudless_ms = GetTickCount64();
            g_last_hudless_state = g_pending.dhs;   // 上次**记录声明**的状态（我们自己会还原它）
        }
    } else if (g_last_hudless != nullptr) {
        // 另一条车道（NGX）的记录没带 HUDless：沿用最近一次（稳定快照）
        //   ① 只接受 ≤50 ms（≈2 帧）的快照：H 与 P 不同帧时 |P−H| 会把运动边缘整片标成
        //      support ⇒ 那些像素被换成上采样的旧 H ⇒ 拖影（这是 H 车道唯一会"整帧变软"
        //      的入口，必须收紧）。
        //   ② 几何必须与 P 一致，否则 H 与 P 不是同一张画面。
        const ULONGLONG age = GetTickCount64() - g_last_hudless_ms;
        const D3D12_RESOURCE_DESC ld = g_last_hudless->GetDesc();
        if (age <= 50ull && static_cast<uint32_t>(ld.Width) == pw &&
            static_cast<uint32_t>(ld.Height) == ph) {
            g_pending.dh   = g_last_hudless;
            g_pending.dhf  = ld.Format;                 // ★ 真实格式（不再写死 R10）
            g_pending.dhs  = g_last_hudless_state;      // ★ 不猜状态
            ++g_h_stale_uses;
            ++g_m.h_stale_use;
            g_h_stale_age_ms = static_cast<uint32_t>(age);
        } else {
            ++g_h_stale_drops;
            ++g_m.h_stale_drop;
            g_pending.dh = nullptr;   // 旧 H 不可信 -> 本帧不出 H（消费端保留 present）
        }
    }

    // ---- A（13 §13.8）：patch 记录在**游戏自己的 open list** 上 ----
    //   每帧只 claim 一次槽（两条 record lane 都会进来，用第一条带 bb+dh 的）。
    //   ★ 2026-12-14：消费者心跳过期后必须停手 —— 此时共享 patch 槽的对端已不在，
    //     往游戏自己的 list 里继续记 barrier/copy 会和"无消费者"的提交状态打架
    //     （复现台可稳定把设备打掉）。api_present 侧也有同一道闸。
    {
        const uint64_t now_hbr = static_cast<uint64_t>(GetTickCount64());
        const bool rec_consumer_alive = (g_sync != nullptr) &&
            (g_sync->hb_consumer_ms != 0ull) &&
            (now_hbr < g_sync->hb_consumer_ms + 1000ull);
        if (!rec_consumer_alive) { g_pending.pw = 0u; g_pending.ph = 0u; }
    }
    if (!g_h_mode && !g_rec_slot_valid && g_psess_engage && g_transport == kTransportCodec &&
        g_ui_patch && g_bisect != 1 && (f->flags & MGPU_FG_FRAME_CMD_OPEN) != 0 &&
        f->cmd_list != nullptr && g_c != nullptr &&
        g_pending.pw != 0u && g_pending.ph != 0u &&
        g_pending.bb != nullptr && g_pending.dh != nullptr) {
        uint32_t slot = 0;
        if (xm::pick_slot(*g_c, g_seq, slot) &&
            record_patch_on_title_list(static_cast<ID3D12GraphicsCommandList*>(f->cmd_list), slot)) {
            g_rec_slot = slot;
            g_rec_slot_valid = true;
            g_patch_on_title = true;
            // ★ 45 §5.5：这是**唯一**会把 synth+encode 录进帧内的模式（`MGPU_H_MODE=0`），
            //   标出来，避免以后误以为它也在帧外。
            static bool told_onframe = false;
            if (!told_onframe) {
                told_onframe = true;
                dbg("[debug-on-frame] legacy patch (MGPU_H_MODE=0): synth+encode recorded on the TITLE list");
            }
        }
    }

    // ---- 完整元数据（v4 / 13 §13.8）：与验证版 FrameShared 对齐 ----
    //   规则：本结构在 on_record 填好、在 api_present 里**先写进槽、再 Signal fence**。
    std::memset(&g_meta, 0, sizeof(g_meta));
    g_meta.frame_id = static_cast<uint32_t>(f->seq & 0xFFFu);
    g_meta.render_w = f->render_w ? f->render_w : rw;
    g_meta.render_h = f->render_h ? f->render_h : rh;
    g_meta.output_w = f->output_w ? f->output_w : pw;
    g_meta.output_h = f->output_h ? f->output_h : ph;
    g_meta.frame_key = f->seq; g_meta.qpc_ms = f->frame_qpc_ms;
    // ★★★ 2026-12-12：时间戳配对的命脉。mode 1（自己队列拷贝）下 marker 无法盖进
    //   游戏后缓冲（没有 CMD_OPEN 的 list），所以**只能靠时间戳配对**；
    //   而 `f->frame_qpc_ms` 在真机上恒为 0（游戏没提供）⇒ 消费者 `frames[].qpc_ms`
    //   全是 0 ⇒ 时间配对永不命中 ⇒ mv_slot 恒 0 ⇒ Execute 恒 -4。
    //   这里回退到发布时刻的 GetTickCount64（与 WGC 抓帧的 qpc_ms 同一时钟域）。
    if (g_meta.qpc_ms == 0ull) { g_meta.qpc_ms = static_cast<uint64_t>(GetTickCount64()); }
    g_meta.present_id = f->present_id;
    g_meta.jitter_x = f->jitter_x; g_meta.jitter_y = f->jitter_y;
    g_meta.mv_scale_x = f->mv_scale_x ? f->mv_scale_x : 1.0f;
    g_meta.mv_scale_y = f->mv_scale_y ? f->mv_scale_y : 1.0f;
    g_meta.near_plane = f->camera_near; g_meta.far_plane = f->camera_far;
    g_meta.vfov_rad = f->camera_fov_y;
    g_meta.mv_invalid_value = f->mv_invalid_value;
    std::memcpy(g_meta.view_to_clip, f->view_to_clip, sizeof(g_meta.view_to_clip));
    g_meta.matrix_tick_ms = (f->flags & MGPU_FG_FRAME_HAS_MATRIX) ? f->frame_qpc_ms : 0ull;
    // 前后帧 clip 矩阵（降级/诊断/重投影都用得到；游戏没给就是 0）
    std::memcpy(g_meta.clip_to_prev_clip, f->clip_to_prev_clip,
                sizeof(g_meta.clip_to_prev_clip));
    std::memcpy(g_meta.prev_clip_to_clip, f->prev_clip_to_clip,
                sizeof(g_meta.prev_clip_to_clip));
    // 相机三轴（Streamline sl::Constants）：矩阵缺失时消费端仍能建出相机
    for (unsigned i = 0; i < 3u; ++i) {
        g_meta.camera_pos[i]   = f->camera_pos[i];
        g_meta.camera_up[i]    = f->camera_up[i];
        g_meta.camera_right[i] = f->camera_right[i];
        g_meta.camera_fwd[i]   = f->camera_forward[i];
    }
    uint32_t fl = 0;
    if (f->flags & MGPU_FG_FRAME_DEPTH_INVERTED) { fl |= xm::kFrameDepthInverted; }
    if (f->flags & MGPU_FG_FRAME_MV_ACTIVE)      { fl |= xm::kFrameMvActive; }
    if (f->flags & MGPU_FG_FRAME_MV_JITTERED)    { fl |= xm::kFrameMvJittered; }
    if (f->flags & MGPU_FG_FRAME_HI_RES_MV)      { fl |= xm::kFrameHiResMv; }
    if (f->flags & MGPU_FG_FRAME_HAS_CAMERA)     { fl |= xm::kFrameHasCamera; }
    if (f->flags & MGPU_FG_FRAME_HAS_MATRIX)     { fl |= xm::kFrameHasMatrix; }
    if (f->flags & MGPU_FG_FRAME_RESET_HISTORY)  { fl |= xm::kFrameResetHistory; }
    if (f->flags & MGPU_FG_FRAME_MV_INVERT_X)    { fl |= xm::kFrameMvInvertX; }
    if (f->flags & MGPU_FG_FRAME_MV_INVERT_Y)    { fl |= xm::kFrameMvInvertY; }
    g_meta.flags = fl;
    // ★ kFrameHasUi 只在**本帧真的写了 patch** 时置位（发布时按 g_patch_pending 补），
    //   绝不能拿"标题提供了 UI 资源"当依据（那会让消费端去读从没写过的 patch 槽）。

    // P2-5：三时间戳的 begin（**上一帧 Present 之后** = 本帧开始）。
    // 原版帧首标记挂在游戏的 ExecuteCommandLists 上；用“上一次 present_us”近似，
    // 这样 work = end_work - begin ≈ 游戏自身的帧间隔（40fps -> 25ms -> k=3）。
    // 之前用 Evaluate 时刻，work 只有 3ms，k 永远停在 kmin=2。
    {
        const uint64_t now_us = qpc_us_now();
        g_ft.begin_us = (g_ft.present_us != 0ull && g_ft.present_us < now_us)
                            ? g_ft.present_us : now_us;
    }
    g_ft.frame_id  = static_cast<uint32_t>(g_seq & 0xFFFull);
    g_meta.frame_id = g_ft.frame_id;      // 与 marker 同源；发布时不再改

    // P2-8：相机（SL 代理写进跨 DLL 块）；没有相机就不动记录。
    if (open_camera() && g_cam != nullptr && g_cam->valid != 0u) {
        (void)mgpu::fg::fill_camera_frame(g_meta, *g_cam);
        static int cn = 0;
        if (cn < 3) { ++cn; dbg("camera: filled from sl block"); }
    }

    // P2-2：marker 盖章（MGPU_MARKER=1；只在 Evaluate 的 open list、格式支持时）。
    if (g_marker_on && g_dev != nullptr) {
        if (!mgpu::fg::marker_ready()) { (void)mgpu::fg::marker_init(g_dev); }
        auto* bb = static_cast<ID3D12Resource*>(f->stream[MGPU_FG_STREAM_BACKBUFFER].resource);
        const uint32_t bb_fmt = f->stream[MGPU_FG_STREAM_BACKBUFFER].format;
        {
            static int mdbg = 0;
            if (mdbg < 3) { ++mdbg;
                char b[224];
                std::snprintf(b, sizeof(b),
                    "marker dbg: on=%d ready=%d dev=%p bb=%p list=%p cmdopen=%d fmt=%u(res=%u) %ux%u",
                    g_marker_on ? 1 : 0, mgpu::fg::marker_ready() ? 1 : 0,
                    static_cast<void*>(g_dev), static_cast<void*>(bb),
                    static_cast<void*>(f->cmd_list),
                    (f->flags & MGPU_FG_FRAME_CMD_OPEN) ? 1 : 0, bb_fmt,
                    (bb != nullptr) ? static_cast<unsigned>(bb->GetDesc().Format) : 0u,
                    f->stream[MGPU_FG_STREAM_BACKBUFFER].width,
                    f->stream[MGPU_FG_STREAM_BACKBUFFER].height);
                dbg(b);
            }
        }
        if (bb == nullptr || f->cmd_list == nullptr || (f->flags & MGPU_FG_FRAME_CMD_OPEN) == 0) {
            ++g_dbg_skip_other;
        }
        // ★ 2026-12-13（51 §7.5）：**独立运行态不盖 marker**（会话契约的一环）。
        //   marker 只为消费者做 colour↔MV 配对；没有消费者时它只是对**游戏自己的后缓冲**
        //   做一次全屏 pass + `COMMON↔UNORDERED_ACCESS` 两条**全资源 barrier**。
        //   后缓冲此刻的真实状态常常不是 COMMON（PRESENT/RENDER_TARGET 等），release 下
        //   没有 validation，驱动要么丢弃要么让状态错配 ⇒ AMD 上表现为队列挂起（TDR）。
        //   同文件里两处拷贝（2224 / 2595）都写了 `&& g_psess_engage`，只有这里漏了。
        if (g_psess_engage &&
            bb != nullptr && f->cmd_list != nullptr && (f->flags & MGPU_FG_FRAME_CMD_OPEN)) {
            const uint32_t st = f->stream[MGPU_FG_STREAM_BACKBUFFER].state;
            const uint32_t state = (st == 0xFFFFFFFFu) ? 0u : st;
            const uint32_t bw = f->stream[MGPU_FG_STREAM_BACKBUFFER].width;
            const uint32_t bh = f->stream[MGPU_FG_STREAM_BACKBUFFER].height;
            const bool stamped = mgpu::fg::marker_stamp(f->cmd_list, bb, bb_fmt, state, g_meta, bw, bh);
            if (stamped) { ++g_dbg_stamp_ok; ++g_m.marker_ok; } else { ++g_dbg_skip_fmt; ++g_m.marker_skip; }
        }
    }

    // P8 mode 2（CMD_OPEN）：在**游戏打开的 list** 上记录拷贝。
    // 好处：barrier/拷贝跟随游戏自己的提交顺序，不会跨队列改写游戏资源（黑块的根因）。
    g_cmd_open_pending = false;
    // 33：**Standalone（无消费者/已断连）不记录拷贝** —— 拷贝是重操作（在游戏自己的 list 上
    //     加 barrier + CopyTextureRegion），没有消费者时纯属浪费游戏 GPU 时间。连接态才拷。
    if (g_copy_mode == 2 && g_psess_engage && g_c != nullptr && g_dev != nullptr &&
        (f->flags & MGPU_FG_FRAME_CMD_OPEN) && f->cmd_list != nullptr &&
        g_c->streams[xm::kStreamDepth].codec == 0u) {
        // 26_CONSUMER_V2 §26.5：credit 必须在**写槽之前**判定（拷贝就是写槽）。
        // 超时 -> 本帧不拷贝、不发布（丢帧继续），把预算留给还没呈现的上一批。
        if (g_credit_on && !credit_allow_publish()) {
            g_credit_gated_seq = g_seq;   // 本帧已过闸（超时 -> 丢帧）
            g_credit_drop_frame = true;
            g_pending.valid = false;      // 没有待发布数据（api_present 会直接返回）
            static int cn = 0;
            if (cn < 5) { ++cn; dbg("record: credit stall -> skip copies/publish"); }
            g_tel.events.push(qpc_us_now(), mgpu::fg::kEvCreditStall, mgpu::fg::EvLevel::Warn);
            return;
        }
        g_credit_gated_seq = g_seq;       // 放行（本帧已过闸，api_present 不再等）
        auto* cl = static_cast<ID3D12GraphicsCommandList*>(f->cmd_list);
        auto* mv = static_cast<ID3D12Resource*>(f->stream[MGPU_FG_STREAM_MV].resource);
        auto* dp = static_cast<ID3D12Resource*>(f->stream[MGPU_FG_STREAM_DEPTH].resource);
        const uint32_t w = f->stream[MGPU_FG_STREAM_MV].width;
        const uint32_t h = f->stream[MGPU_FG_STREAM_MV].height;
        uint32_t slot = 0;
        if (mv != nullptr && dp != nullptr && w != 0u && h != 0u &&
            xm::pick_slot(*g_c, g_seq, slot)) {
            const auto src_mv = to_state(f->stream[MGPU_FG_STREAM_MV].state);
            const auto src_dp = to_state(f->stream[MGPU_FG_STREAM_DEPTH].state);
            auto bar = [&](ID3D12Resource* r, D3D12_RESOURCE_STATES a, D3D12_RESOURCE_STATES b) {
                if (r == nullptr || a == b) { return; }
                D3D12_RESOURCE_BARRIER t{};
                t.Type = D3D12_RESOURCE_BARRIER_TYPE_TRANSITION;
                t.Transition.pResource = r;
                t.Transition.Subresource = D3D12_RESOURCE_BARRIER_ALL_SUBRESOURCES;
                t.Transition.StateBefore = a; t.Transition.StateAfter = b;
                cl->ResourceBarrier(1, &t);
            };
            auto cp = [&](ID3D12Resource* src, ID3D12Resource* dst) {
                if (src == nullptr || dst == nullptr) { return; }
                // 内容尺寸永远不超过槽容量（尺寸变化时上面已经 return；这是最后一道保险）。
                const uint32_t cw = (w < g_slot[slot].w) ? w : g_slot[slot].w;
                const uint32_t ch = (h < g_slot[slot].h) ? h : g_slot[slot].h;
                D3D12_TEXTURE_COPY_LOCATION sc{};
                sc.pResource = src; sc.Type = D3D12_TEXTURE_COPY_TYPE_SUBRESOURCE_INDEX;
                D3D12_TEXTURE_COPY_LOCATION dc{};
                dc.pResource = dst; dc.Type = D3D12_TEXTURE_COPY_TYPE_SUBRESOURCE_INDEX;
                const D3D12_BOX box{ 0, 0, 0, cw, ch, 1 };
                cl->CopyTextureRegion(&dc, 0, 0, 0, &sc, &box);
            };
            bar(mv, src_mv, D3D12_RESOURCE_STATE_COPY_SOURCE);
            bar(dp, src_dp, D3D12_RESOURCE_STATE_COPY_SOURCE);
            cp(mv, g_slot[slot].mv.Get());
            cp(dp, g_slot[slot].dp.Get());
            bar(mv, D3D12_RESOURCE_STATE_COPY_SOURCE, src_mv);
            bar(dp, D3D12_RESOURCE_STATE_COPY_SOURCE, src_dp);
            g_cmd_slot = slot;
            g_cmd_open_pending = true;
            static int cn = 0;
            if (cn < 3) { ++cn; dbg("record: cmd_open copies recorded on title list"); }
        }
    }
}

// §27.16 方案A：把消费者的池纹理（SHARED 堆 committed，XeFG 认可）打开成本地资源，
//   之后生产者的 MV/Depth 拷贝直接写进池 -> 消费者侧零拷贝。
//   消费者重启（pid/句柄变化）会自动重开。
static Microsoft::WRL::ComPtr<ID3D12Resource> g_pool_mv[xm::kMaxPools];
static Microsoft::WRL::ComPtr<ID3D12Resource> g_pool_dp[xm::kMaxPools];
static HANDLE   g_pool_proc = nullptr;
static uint32_t g_pool_pid = 0, g_pool_n = 0, g_pool_w = 0, g_pool_h = 0;
static bool     g_pool_ok = false;

static void reset_pools() {
    for (uint32_t i = 0; i < xm::kMaxPools; ++i) { g_pool_mv[i].Reset(); g_pool_dp[i].Reset(); }
    if (g_pool_proc != nullptr) { CloseHandle(g_pool_proc); g_pool_proc = nullptr; }
    g_pool_pid = 0; g_pool_n = 0; g_pool_w = 0; g_pool_h = 0; g_pool_ok = false;
}

static bool ensure_pools() {
    if (g_c == nullptr || g_dev == nullptr) { return false; }
    if (g_c->pool_count == 0u || g_c->consumer_pid == 0u) { return false; }
    if (g_pool_ok && g_pool_pid == g_c->consumer_pid && g_pool_n == g_c->pool_count) { return true; }
    reset_pools();
    const uint32_t n = g_c->pool_count;
    if (n > xm::kMaxPools) { return false; }
    g_pool_proc = OpenProcess(PROCESS_DUP_HANDLE, FALSE, static_cast<DWORD>(g_c->consumer_pid));
    if (g_pool_proc == nullptr) { return false; }
    for (uint32_t i = 0; i < n; ++i) {
        auto open = [&](uint64_t hv, ComPtr<ID3D12Resource>& out) -> bool {
            HANDLE src = reinterpret_cast<HANDLE>(static_cast<uintptr_t>(hv));
            if (src == nullptr) { return false; }
            HANDLE dup = nullptr;
            if (!DuplicateHandle(g_pool_proc, src, GetCurrentProcess(), &dup,
                                 0, FALSE, DUPLICATE_SAME_ACCESS)) {
                return false;
            }
            const HRESULT hr = g_dev->OpenSharedHandle(dup, IID_PPV_ARGS(&out));
            CloseHandle(dup);
            return SUCCEEDED(hr);
        };
        if (!open(g_c->pool_mv_handle[i], g_pool_mv[i])) { reset_pools(); return false; }
        if (!open(g_c->pool_dp_handle[i], g_pool_dp[i])) { reset_pools(); return false; }
    }
    g_pool_pid = g_c->consumer_pid;
    g_pool_n = n;
    g_pool_w = g_c->pool_w;
    g_pool_h = g_c->pool_h;
    g_pool_ok = true;
    dbg("slots: pool share ok -> producer writes MV/depth into consumer pools");
    return true;
}

// ★ 对齐 lock_frame 的 step 1+2+4：游戏队列 Signal → DMA(COPY) 队列 Wait → 执行 → Signal。
//   本步先发**空列表**（拷贝仍在游戏 list 上），只验证时序链路 + 队列创建是否健康。
[[maybe_unused]] static void dma_roundtrip(ID3D12CommandQueue* game_q, uint64_t* out_ms) {
    if (out_ms != nullptr) { *out_ms = 0ull; }
    // ★ P1：改用环槽 0（诊断路径，不与 api_present 的主环抢）
    constexpr uint32_t kSlot = 0u;
    if (!g_dma_enabled || game_q == nullptr || g_dma_q == nullptr ||
        g_dma_alloc[kSlot] == nullptr || g_dma_list[kSlot] == nullptr ||
        g_frame_fence == nullptr || g_dma_done == nullptr) {
        return;
    }
    if (g_dma_ev == nullptr) {
        g_dma_ev = CreateEventW(nullptr, FALSE, FALSE, nullptr);
        if (g_dma_ev == nullptr) { return; }
    }
    // allocator 复用：只等**本槽**上次提交（P1）
    if (g_dma_slot_val[kSlot] != 0ull && g_dma_done->GetCompletedValue() < g_dma_slot_val[kSlot]) {
        const uint64_t t0 = qpc_us_now();
        (void)g_dma_done->SetEventOnCompletion(g_dma_slot_val[kSlot], g_dma_ev);
        (void)WaitForSingleObject(g_dma_ev, 50u);
        const uint64_t dt = (qpc_us_now() - t0) / 1000ull;
        if (out_ms != nullptr) { *out_ms = dt; }
        g_dma_wait_ms.fetch_add(dt, std::memory_order_relaxed);
    }
    if (FAILED(g_dma_alloc[kSlot]->Reset())) { return; }
    if (FAILED(g_dma_list[kSlot]->Reset(g_dma_alloc[kSlot].Get(), nullptr))) { return; }
    if (FAILED(g_dma_list[kSlot]->Close())) { return; }

    ++g_frame_val;
    if (FAILED(game_q->Signal(g_frame_fence.Get(), g_frame_val))) { return; }
    if (FAILED(g_dma_q->Wait(g_frame_fence.Get(), g_frame_val))) { return; }
    ID3D12CommandList* ls[1] = { g_dma_list[kSlot].Get() };
    g_dma_q->ExecuteCommandLists(1, ls);
    ++g_dma_done_value;
    (void)g_dma_q->Signal(g_dma_done.Get(), g_dma_done_value);
    g_dma_slot_val[kSlot] = g_dma_done_value;
    g_dma_roundtrips.fetch_add(1ull, std::memory_order_relaxed);
}

void MGPU_PRODUCER_CALL api_present(void* queue_raw) {
    // ★ 46：指标——每帧入口（含所有早退），并在返回前统一 `metrics_log_1s()`。
    ++g_m.frames;
    g_t_enter_us = qpc_us_now();
    // ★★ 2026-12-14（传输计划）：消费者可能在运行中重新协商（换流/协议/参数）。
    //   放到最前面：若计划变了，本帧就按新 layout 重建（on_relayout_request）。
    mgpu::fg::xm::tx::poll(g_sync);
    // ★★ 生产者**不做任何传输初始化**：没有消费者的 TransportPlan 就什么都不提交/发布。
    //   ★ 但不能在这里 return —— 会话/握手推进就在下面的 `!g_pending.valid` 早退分支里，
    //     否则消费者永远收不到 hs_ack、也就永远发不出 plan（互等）。
    if (!mgpu::fg::xm::tx::plan_ready()) {
        g_pending.valid = false;
        ++g_m.skip_no_pending;
        static uint64_t s_idle_ms = 0ull;
        const uint64_t nowi = static_cast<uint64_t>(GetTickCount64());
        if (nowi - s_idle_ms >= 2000ull) {
            s_idle_ms = nowi;
            dbg("prod: no consumer transport plan -> idle (nothing submitted)");
        }
    }
    // 26_CONSUMER_V2 §26.5：on_record 已经被 credit 挡掉（mode 2 没有记录拷贝）。
    // 必须在 `!g_pending.valid` 的早退**之前**清标志，否则标志会残留到下一帧。
    if (g_credit_drop_frame) {
        ++g_m.skip_credit;
        g_credit_drop_frame = false;
        g_pending.valid = false;
        credit_log_1s(static_cast<uint64_t>(GetTickCount64()));
        metrics_log_1s(false);
        return;
    }
    // ★★ 2026-12-14（**消费者退出 → 游戏 DEVICE REMOVED 的修复**）：
    //   心跳超过 1 s ⇒ 消费者已经不在了。此时**绝不能再记录/提交任何 GPU 工作**：
    //   · 槽/码流的屏障状态没有对端接续，跨卡槽的 DMA 目标也可能随对端进程失效；
    //   · 复现台可 100% 复现：hb 过期后下一帧 `ExecuteCommandLists` 阻塞 108 ms，
    //     随后 `GetDeviceRemovedReason=0x887A0001`（真机表现为 CP2077 "Gpu Crash"）。
    //   ⇒ 直接把本帧当成"没有待发布数据"，走下面的会话推进早退（继续推进租约/握手，
    //     消费者一回来就能自动恢复）。
    {
        const uint64_t now_hb0 = static_cast<uint64_t>(GetTickCount64());
        if (g_sync != nullptr && g_sync->hb_consumer_ms != 0ull &&
            now_hb0 > g_sync->hb_consumer_ms + 1000ull) {
            g_pending.valid = false;
            ++g_m.skip_no_consumer;
            static uint64_t s_nc_ms = 0ull;
            if (now_hb0 - s_nc_ms >= 1000ull) {
                s_nc_ms = now_hb0;
                char nb[160];
                std::snprintf(nb, sizeof(nb),
                              "prod: no consumer (hb %llums) -> skip all GPU work/publish",
                              static_cast<unsigned long long>(now_hb0 - g_sync->hb_consumer_ms));
                dbg(nb);
            }
            // ★★ 2026-12-14（消费者结束后的析构）：心跳过期 5s 仍不在 => 释放全部
            //   传输资源（槽/堆/映射/编解码 staging）；新消费者会带新 req 重新下发计划。
            if (now_hb0 > g_sync->hb_consumer_ms + 5000ull &&
                mgpu::fg::xm::tx::plan_ready()) {
                mgpu::fg::xm::tx::teardown();
            }
        }
    }
    if (!g_pending.valid || g_dev == nullptr || g_c == nullptr) {
        if (!g_pending.valid) { ++g_m.skip_no_pending; } else { ++g_m.skip_no_dev; }
        // ★★ 2026-12-13（**本地复现的永久停发根因**）：
        //   会话状态机（g_psess / g_psess_engage / 握手 ack）本来只在下面那条
        //   "有数据要发布"的路径里推进；而**记录/拷贝路径又以 g_psess_engage 为门**
        //   （2256：`g_copy_mode==2 && g_psess_engage ...`）⇒ 只要会话掉一次
        //   Standalone（消费者心跳抖一下/晚启动），就再也不会记录 ⇒ g_pending.valid
        //   永远 false ⇒ 每次都从这里提前 return ⇒ 会话再也不推进 ⇒ **永久停发**
        //   （复现台证据：`sess: settling ConnectedRun -> Standalone` 之后
        //     `pub=0 skip(pending=1)` 直到进程退出）。
        //   修法：没有待发布数据时**也要**推进一次"租约 + 握手 + 相位"。
        if (g_sync != nullptr) {
            mgpu::fg::ProducerSession::Input si{};
            si.now_ms          = static_cast<uint64_t>(GetTickCount64());
            si.transport_ready = true;
            si.consumer        = mgpu::fg::read_consumer_lease(*g_sync, si.now_ms);
            si.hs_acked        = (g_sync->hs_req != 0u && g_sync->hs_ack == g_sync->hs_req);
            if (g_sync->hs_req != 0u && g_sync->hs_ack != g_sync->hs_req) {
                g_sync->hs_ack = g_sync->hs_req;
                si.hs_acked = true;
            }
            si.pace_valid = (g_sync->pace.valid == mgpu::kDfPaceClockValid);
            (void)g_psess.step(si);
            g_psess_engage = (g_psess.phase == mgpu::fg::ProducerPhase::Attached ||
                              g_psess.phase == mgpu::fg::ProducerPhase::ConnectedRun);
            // ★ 1 Hz 握手/租约诊断（这条早退路径以前完全没有可观测性）
            {
                static uint64_t s_hs_ms2 = 0ull;
                const uint64_t nowms = static_cast<uint64_t>(GetTickCount64());
                if (nowms - s_hs_ms2 >= 1000ull) {
                    s_hs_ms2 = nowms;
                    char b[256];
                    std::snprintf(b, sizeof(b),
                        "[hs-idle] req=%u ack=%u hb_cons_age=%llums hb_cons=%llu engage=%d phase=%d",
                        g_sync->hs_req, g_sync->hs_ack,
                        static_cast<unsigned long long>(nowms > g_sync->hb_consumer_ms ?
                            nowms - g_sync->hb_consumer_ms : 0ull),
                        static_cast<unsigned long long>(g_sync->hb_consumer_ms),
                        g_psess_engage ? 1 : 0, static_cast<int>(g_psess.phase));
                    dbg(b);
                }
            }
        }
        static int pn = 0; if (pn < 5) { ++pn; dbg(g_pending.valid ? "present: no dev/c" : "present: no pending"); }
        metrics_log_1s(false);
        return;
    }
    // ★ DMA 骨架已移除（2026-12-11）：mode 1 用的是 g_copyq，
    //   dma_roundtrip 会与 mode 1 抢 g_frame_val ⇒ Present 里等一个永不到达的值 ⇒ 卡死。
    //   （队列创建保留，将来纯拷贝路径可用）
    // ★ 重建窗口硬门：工作线程在 ensure_slots_impl 里会 Unmap g_c / Reset g_slot[] 的
    //   ComPtr / CloseHandle。present 线程此刻若继续 pick_slot + 往槽里拷，就是
    //   use-after-free（= 设备移除 / 游戏崩溃；长时间跑 + 渲染尺寸抖动时命中率很高）。
    //   g_slots_state: 0=rebuilding 1=starting 2=ok -1=fail
    if (InterlockedCompareExchange(&g_slots_state, 0, 0) != 2) {
        ++g_m.skip_layout;
        g_pending.valid = false;
        static int rn = 0;
        if (rn < 5) { ++rn; dbg("present: slots re-layout in progress -> skip publish"); }
        metrics_log_1s(false);
        return;
    }
    if (!ensure_queues()) { ++g_m.skip_no_dev; return; }

    // ① DfSync（懒打开）+ 会话/水位（P1-7）：consumer_session 变化即作废旧 ACK。
    if (g_sync == nullptr) { (void)open_sync(); }
    if (g_sync != nullptr && xm::session_changed(*g_c, g_seen_session)) {
        g_seen_session = g_c->consumer_session;
        xm::reset_for_session(*g_c, g_seen_session);
        g_acc.reset();
        // 26_CONSUMER_V2 §26.5：新会话 = 旧 credit 水位全部作废（§26.14-4 的死锁源）。
        // 只丢基线，下一次判定会静默重锚（绝不会因为绝对 seq 偏置而每帧超时）。
        g_credit.reset();
        g_credit_seen_consumed = 0ull;
        g_credit_drop_frame = false;
        dbg("xm: new consumer session -> ack/watermark reset");
        g_tel.events.push(qpc_us_now(), mgpu::fg::kEvSessionReset, mgpu::fg::EvLevel::Info);
    }

    // ①b credit：先做无等待观测（速率/链路，喂给 §26.5 的 in_flight_max 公式）。
    if (g_credit_on) { credit_observe(); }

    // P4-1（I1）：换档/进入 MEASURE 时 consumer 抬 shift_gen -> 清采样环，DECIDE 只读新样本。
    if (g_sync != nullptr) {
        static uint32_t seen_shift = 0u;
        if (g_sync->pace.shift_gen != seen_shift) {
            seen_shift = g_sync->pace.shift_gen;
            g_work.reset();
            g_acc.reset();
            char b[128];
            std::snprintf(b, sizeof(b), "xm: shift_gen=%u -> work sampler/acc reset",
                          seen_shift);
            dbg(b);
            g_tel.events.push(qpc_us_now(), mgpu::fg::kEvCapShift, mgpu::fg::EvLevel::Info);
        }
    }

    // ② 限帧（唯一执行器）：只在 engage（RUN + pace 有效 + 心跳活）时等；1X/MEASURE 豁免。
    uint64_t now_us = qpc_us_now();
    g_ft.end_work_us = now_us;      // P2-5：endw = Present 入口、**等待之前**（work 免疫限帧）
    ++g_pres_frames;                // 诊断：到达本次 present（限帧前）次数
    // ---- 会话生命周期（33）：显式 phase；Standalone/断连 -> 解除限帧（自由跑契约）----
    if (g_sync != nullptr) {
        ProducerSession::Input si{};
        si.now_ms          = static_cast<uint64_t>(GetTickCount64());
        si.transport_ready = true;
        si.consumer        = read_consumer_lease(*g_sync, si.now_ms);
        si.hs_acked        = (g_sync->hs_req != 0u && g_sync->hs_ack == g_sync->hs_req);
        // ★ 2026-12-13（弃用 VRR）：握手与"发布/限帧"**解耦**。
        //   原来 hs_ack 只在发布路径里回写（2509），而发布又被 engage 门住 ⇒ 死锁：
        //   消费端停在 Handshaking、conn=0，永远进不了 ConnectedRun。
        //   现在读到 hs_req 就立刻回 ack（Standalone 也回），握手不再依赖发布。
        if (g_sync->hs_req != 0u && g_sync->hs_ack != g_sync->hs_req) {
            g_sync->hs_ack = g_sync->hs_req;
            si.hs_acked = true;
        }
        {   // ★ 1 Hz 握手诊断（定位 ack 为何对消费端不可见）
            static uint64_t s_hs_ms = 0ull;
            const uint64_t nowms = static_cast<uint64_t>(GetTickCount64());
            if (nowms - s_hs_ms >= 1000ull) {
                s_hs_ms = nowms;
                char b[256];
                std::snprintf(b, sizeof(b),
                    "[hs] ch=%p req=%u ack=%u hb_cons_age=%llums engage=%d phase=%d",
                    static_cast<void*>(g_sync), g_sync->hs_req, g_sync->hs_ack,
                    static_cast<unsigned long long>(nowms > g_sync->hb_consumer_ms ?
                        nowms - g_sync->hb_consumer_ms : 0ull),
                    g_psess_engage ? 1 : 0, static_cast<int>(g_psess.phase));
                dbg(b);
            }
        }
        si.pace_valid      = (g_sync->pace.valid == mgpu::kDfPaceClockValid);
        g_psess_out = g_psess.step(si);
        // 33：相位过渡可观测 —— "开始切换(settling)" 与 "提交(from->to)"。
        {
            static int s_prev_phase   = -1;
            static int s_prev_pending = -1;
            const int cur_phase   = static_cast<int>(g_psess.phase);
            const int cur_pending = static_cast<int>(g_psess.pending);
            if (g_psess.pending != g_psess.phase && cur_pending != s_prev_pending) {
                char b[112];
                std::snprintf(b, sizeof(b), "sess: settling %s -> %s",
                              mgpu::fg::to_string(g_psess.phase),
                              mgpu::fg::to_string(g_psess.pending));
                dbg(b);
            }
            if (g_psess_out.changed) {
                char b[128];
                std::snprintf(b, sizeof(b), "sess: %s -> %s%s",
                              (s_prev_phase < 0) ? "?" : mgpu::fg::to_string(static_cast<ProducerPhase>(s_prev_phase)),
                              mgpu::fg::to_string(g_psess.phase),
                              g_psess_out.detached ? " (detached; limiter/copy off)" : "");
                dbg(b);
                // 33：把相位过渡写进 telemetry 事件环（离线出相位时间轴）。
                const uint32_t ev = g_psess_out.detached ? mgpu::fg::kEvSessDetach
                    : (g_psess.phase == ProducerPhase::ConnectedRun ? mgpu::fg::kEvSessConnected
                       : (g_psess.phase == ProducerPhase::Attached ? mgpu::fg::kEvSessAttached
                                                                   : mgpu::fg::kEvSessStandalone));
                g_tel.events.push(qpc_us_now(), ev,
                                  g_psess_out.detached ? mgpu::fg::EvLevel::Warn : mgpu::fg::EvLevel::Info);
            }
            s_prev_phase = cur_phase; s_prev_pending = cur_pending;
        }
        g_psess_engage = (g_psess.phase == ProducerPhase::Attached ||
                          g_psess.phase == ProducerPhase::ConnectedRun);
    }
    if (g_sync != nullptr && g_pace_on && g_psess_engage) {
        const auto st = g_pacer.before_present(now_us, *g_sync);
        ++g_lim_calls;
        ++g_m.lim_calls;
        g_m.lim_lk = g_pacer.last_lk();
        if (st.engage) { ++g_m.lim_engage; }
        if (!st.engage) { ++g_lim_engoff; }   // 诊断：调了限帧但 engage=false（ack 过期/状态不对）
        if (st.wait && st.wait_until_us > now_us) {
            // ★ 47 §3：这就是**真回压**——阻塞在游戏的 Present 里。指标记下来，
            //   用来区分"回压到渲染卡"和"消费端只是把输入丢了"。
            const uint64_t w0 = qpc_us_now();
            wait_until_us(st.wait_until_us);
            const uint64_t dw = qpc_us_now() - w0;
            g_m.lim_wait_sum += dw;
            if (dw > g_m.lim_wait_max) { g_m.lim_wait_max = dw; }
            ++g_m.lim_waits;
            now_us = qpc_us_now();
        }
    } else if (g_sync != nullptr && g_pace_on) {
        ++g_lim_gateoff;   // 诊断：已同步但会话相位非 engage（Standalone/过渡）→ 本帧没走限帧
    }
    // ★ 握手 ack：本帧已按 pace/cap 应用限帧后，若 hs_req 有变化就回 hs_ack（consumer 等到它才进常规流程）。
    if (g_sync != nullptr) {
        static uint32_t hs_seen_ack = 0u;
        const uint32_t hq = g_sync->hs_req;
        if (hq != hs_seen_ack) { hs_seen_ack = hq; g_sync->hs_ack = hq; }
    }

    // ②b credit（本帧还没过闸的都要过）：发布前等“消费端已呈现/丢弃到 seq - in_flight_max”。
    //     超时 -> 本次不发布（丢帧继续，计 credit_stall；§26.9）。
    //     注意：mode 2 的**拷贝**已在 on_record 过闸（g_credit_gated_seq == g_seq）；
    //     但 mode 2 也可能走到这里的「无数据帧」分支（title 没给 CMD_OPEN / mv 为空），
    //     那种帧同样不许绕过闸门 —— 实测它会以 ~50/s 推进 head，把 lead 越拉越大。
    if (g_credit_on && g_credit_gated_seq != g_seq && !credit_allow_publish()) {
        ++g_m.skip_credit;
        g_pending.valid = false;
        static int csn = 0;
        if (csn < 5) { ++csn; dbg("present: credit stall -> skip publish"); }
        g_tel.events.push(qpc_us_now(), mgpu::fg::kEvCreditStall, mgpu::fg::EvLevel::Warn);
        credit_log_1s(static_cast<uint64_t>(GetTickCount64()));
        metrics_log_1s(false);
        return;
    }

    // ③ 选槽：优先 seq%slots，冲突时顺延；都不可用就跳过本次（不覆盖在飞数据）。
    uint32_t slot = 0;
    if (g_rec_slot_valid) {
        slot = g_rec_slot;          // 该帧的 patch 已写在这个槽（record 阶段 claim）
    } else if (!xm::pick_slot(*g_c, g_seq, slot)) {
        ++g_c->no_slot;
        ++g_m.skip_no_slot;
        g_pending.valid = false;
        static int sn = 0;
        if (sn < 5) { ++sn; dbg("present: no reusable slot -> skip publish"); }
        g_tel.events.push(qpc_us_now(), mgpu::fg::kEvDropOldest, mgpu::fg::EvLevel::Warn);
        metrics_log_1s(false);
        return;
    }

    // ④ 按模式决定 GPU 工作（P8 排查：默认 0 = 完全不碰游戏资源）
    //   0 = 只发元数据（published=0，消费端不配对；画面应与原生一致）
    //   1 = present-staged：自己的队列拷贝（跨队列改写游戏资源，可能花屏）
    //   2 = CMD_OPEN：拷贝已在游戏的 list 上记录，这里只 signal 槽 fence
    // 本帧是否真的产出了 patch（决定 kFrameHasUi；每帧重置）
    // ★ 46：本帧数据可用性 + 槽字节（"数据齐不齐"就看这几个数）
    if (g_pending.bb != nullptr) { ++g_m.bb_ok; }
    if (g_pending.mv != nullptr) { ++g_m.mv_ok; }
    if (g_pending.dp != nullptr) { ++g_m.dp_ok; }
    if (g_pending.dh != nullptr) { ++g_m.h_present; } else { ++g_m.h_missing; }
    g_m.bytes_mv = g_c->streams[xm::kStreamMv].slot_size;
    g_m.bytes_dp = g_c->streams[xm::kStreamDepth].slot_size;
    g_m.bytes_h  = g_c->streams[xm::kStreamUi].slot_size;
    g_patch_pending = false;
    uint64_t published_val = 0ull;
    // 信号推迟到元数据写完之后（13 §13.8：**元数据先写、fence 最后 signal**）
    ID3D12CommandQueue* sig_q = nullptr;
    ID3D12Fence*        sig_f = nullptr;
    if (g_copy_mode == 2 && g_cmd_open_pending) {
        auto* gq = static_cast<ID3D12CommandQueue*>(queue_raw);
        if (gq == nullptr) { g_pending.valid = false; return; }
        slot = g_cmd_slot;
        published_val = ++g_fv[slot];
        sig_q = gq;
        sig_f = g_slot[slot].fence.Get();
    } else if (g_copy_mode == 1 && g_psess_engage) {   // 33：Standalone 不做双队列拷贝+重采样
        auto* game_q = static_cast<ID3D12CommandQueue*>(queue_raw);
        if (game_q == nullptr) {
            static int qn = 0;
            if (qn < 5) { ++qn; dbg("present: queue=nullptr -> publish skipped (no frame fence)"); }
            g_pending.valid = false;
            return;
        }
        Microsoft::WRL::ComPtr<ID3D12Device> qdev;
        game_q->GetDevice(IID_PPV_ARGS(&qdev));
        if (qdev.Get() != g_dev) {
            static bool warned = false;
            if (!warned) { warned = true; dbg("present: queue device != g_dev -> publish skipped"); }
            g_pending.valid = false;
            return;
        }
        ++g_frame_val;
        game_q->Signal(g_frame_fence.Get(), g_frame_val);
        g_copyq->Wait(g_frame_fence.Get(), g_frame_val);
        // ★★ P1（45 §1）：**per-ring-slot** 命令分配器/列表。
        //   只等"本环槽上次提交"（3~4 帧前，几乎必然已完成），不再等上一轮提交 ⇒
        //   Present 里不再有 ≤50 ms 的有界阻塞；只有真超时才丢帧（保持原有兜底）。
        const uint32_t cs = static_cast<uint32_t>(slot) % kCopyRing;
        if (g_copy_done != nullptr && g_copy_slot_val[cs] != 0ull &&
            g_copy_done->GetCompletedValue() < g_copy_slot_val[cs]) {
            if (g_copy_done_ev == nullptr) {
                g_copy_done_ev = CreateEventW(nullptr, FALSE, FALSE, nullptr);
            }
            if (g_copy_done_ev != nullptr) {
                const uint64_t w0 = qpc_us_now();
                (void)g_copy_done->SetEventOnCompletion(g_copy_slot_val[cs], g_copy_done_ev);
                if (WaitForSingleObject(g_copy_done_ev, 50u) != WAIT_OBJECT_0) {
                    const uint64_t dt = qpc_us_now() - w0;
                    g_m.wait_slot_us_sum += dt;
                    if (dt > g_m.wait_slot_us_max) { g_m.wait_slot_us_max = dt; }
                    ++g_m.skip_ring_busy;
                    static int told = 0;
                    if (told < 5) { ++told; dbg("present: copy ring slot still busy (50ms) - frame skipped"); }
                    g_pending.valid = false;
                    metrics_log_1s(false);
                    return;
                }
                const uint64_t dt = qpc_us_now() - w0;
                g_m.wait_slot_us_sum += dt;
                if (dt > g_m.wait_slot_us_max) { g_m.wait_slot_us_max = dt; }
            }
        }
        // ★ 46：record 时长 = allocator Reset → list Close（barrier + dispatch 记录的 CPU 成本）
        g_t_rec0_us = qpc_us_now();
        if (FAILED(g_alloc[cs]->Reset()) || FAILED(g_list[cs]->Reset(g_alloc[cs].Get(), nullptr))) {
            static int told2 = 0;
            if (told2 < 5) {
                ++told2;
                // ★ 2026-12-13：这里失败几乎只有两种原因 ——
                //   ① 环形槽的上一批 GPU 工作还没跑完（fence 记账错/漏等）；
                //   ② **设备已丢失/挂起（TDR）**。必须把 HRESULT 与
                //      GetDeviceRemovedReason() 打出来，否则只剩一句"帧被跳过"。
                const HRESULT hr_a = g_alloc[cs]->Reset();
                const HRESULT hr_l = FAILED(hr_a) ? E_FAIL
                                                  : g_list[cs]->Reset(g_alloc[cs].Get(), nullptr);
                const HRESULT hr_dev = (g_dev != nullptr) ? g_dev->GetDeviceRemovedReason()
                                                          : E_FAIL;
                char b[224];
                std::snprintf(b, sizeof(b),
                    "present: async copy reset FAILED cs=%u hr_alloc=0x%08lX hr_list=0x%08lX "
                    "dev_removed=0x%08lX (hung=%d)",
                    cs, static_cast<unsigned long>(hr_a), static_cast<unsigned long>(hr_l),
                    static_cast<unsigned long>(hr_dev),
                    (hr_dev == DXGI_ERROR_DEVICE_HUNG) ? 1 : 0);
                dbg(b);
            }
            g_pending.valid = false;
            return;
        }
        ID3D12GraphicsCommandList* list = g_list[cs].Get();
        auto bar = [&](ID3D12Resource* r, D3D12_RESOURCE_STATES a, D3D12_RESOURCE_STATES b) {
            if (r == nullptr || a == b) { return; }
            D3D12_RESOURCE_BARRIER t{};
            t.Type = D3D12_RESOURCE_BARRIER_TYPE_TRANSITION;
            t.Transition.pResource = r;
            t.Transition.Subresource = D3D12_RESOURCE_BARRIER_ALL_SUBRESOURCES;
            t.Transition.StateBefore = a; t.Transition.StateAfter = b;
            list->ResourceBarrier(1, &t);
        };
        // §27.17 降尺寸传输（MGPU_MV_SCALE_PCT，默认 67 ≈ 2/3）：
        //   槽比渲染尺寸小，先把游戏 MV/Depth 联合重采样到槽尺寸（复用
        //   mv_depth_upscale.hlsl —— 它对任意输入/输出尺寸都成立），再按**槽尺寸**拷贝。
        static mgpu::fg::MvDepthUpscale g_rsp;
        static uint32_t rsp_w = 0, rsp_h = 0;
        static uint64_t rsp_fail_ms = 0;
        const uint32_t sw = g_slot[slot].w, sh = g_slot[slot].h;
        const bool need_rsp = (sw != g_pending.w || sh != g_pending.h);
        // ★ 45 §5.3：init 失败后**每 2 s 重试**（原来失败一次就永久退化成全尺寸拷贝）
        if (need_rsp && (rsp_w != sw || rsp_h != sh) &&
            (rsp_fail_ms == 0ull || GetTickCount64() - rsp_fail_ms > 2000ull)) {
            g_rsp = mgpu::fg::MvDepthUpscale{};
            if (g_rsp.init(g_dev, sw, sh)) {
                rsp_w = sw; rsp_h = sh; rsp_fail_ms = 0ull;
            } else {
                rsp_fail_ms = GetTickCount64();
                ++g_m.fail_rsp_init;
                dbg("present: resample init fail -> full-size copy (retry in 2s)");
            }
        }
        // ★ 45 §3（P3）：`MGPU_FUSE_ENC=1` 时编码器直接从**大图**做 box 采样，省掉
        //   resample 中间纹理（一次写+读，coarse 下约 15 MB/帧 + 1 个 dispatch）。
        //   仅在"两条流都是码流 + 不做前景取（MGPU_MV_PICK=0）"时启用：编码器的 box
        //   采样没有深度引导，和 Mode 1 的前景取不等价。
        static const bool fuse_enc_env = [] {
            const char* e = std::getenv("MGPU_FUSE_ENC");
            return (e != nullptr) && (e[0] == '1');
        }();
        const bool fuse_enc = fuse_enc_env && need_rsp &&
                              (g_c->streams[xm::kStreamMv].codec == 1u) &&
                              (g_c->streams[xm::kStreamDepth].codec == 1u) &&
                              (mgpu::fg::mv_pick_mode() == 0u);
        const bool rsp_ok = need_rsp && g_rsp.ready() && !fuse_enc;
        // ★ 2026-12-12 诊断：codec 流绝不能走"重采样"分支 —— g_rsp 是纹理，
        //   而 codec 的槽是 BUFFER，`CopyTextureRegion` 到 BUFFER 非法 ⇒ 什么都不会写。
        if (need_rsp && g_c->streams[xm::kStreamMv].codec != 0u) {
            static int told_rsp = 0;
            if (told_rsp < 3) { ++told_rsp;
                char b[192];
                std::snprintf(b, sizeof(b),
                    "codec MV resample: encode the RESAMPLED TEXTURE (slot=%ux%u pending=%ux%u codec=1)",
                    sw, sh, g_pending.w, g_pending.h);
                dbg(b);
            }
        }
        if (rsp_ok) {
            ++g_m.path_resample;
            g_rsp.record(list, g_pending.mv, g_pending.w, g_pending.h,
                         g_pending.dp, g_pending.w, g_pending.h);
            bar(g_rsp.mv(), D3D12_RESOURCE_STATE_COMMON, D3D12_RESOURCE_STATE_COPY_SOURCE);
            bar(g_rsp.dep(), D3D12_RESOURCE_STATE_COMMON, D3D12_RESOURCE_STATE_COPY_SOURCE);
            // 注意：record() 结束时已把 g_pending.mv/dp 还原为 COMMON
        } else {
            bar(g_pending.mv, g_mvs, D3D12_RESOURCE_STATE_COPY_SOURCE);
            bar(g_pending.dp, g_dps, D3D12_RESOURCE_STATE_COPY_SOURCE);
        }
        auto texcopy = [&](ID3D12Resource* src, ID3D12Resource* dst, DXGI_FORMAT sf, DXGI_FORMAT df2,
                           uint32_t bw, uint32_t bh) {
            if (src == nullptr || dst == nullptr) { return; }
            if (!copy_formats_ok(sf, df2)) {
                static bool told = false;
                if (!told) { told = true; dbg("present: src/dst format family mismatch, copy skipped"); }
                return;
            }
            D3D12_TEXTURE_COPY_LOCATION sc{};
            sc.pResource = src; sc.Type = D3D12_TEXTURE_COPY_TYPE_SUBRESOURCE_INDEX; sc.SubresourceIndex = 0;
            D3D12_TEXTURE_COPY_LOCATION dc{};
            dc.pResource = dst; dc.Type = D3D12_TEXTURE_COPY_TYPE_SUBRESOURCE_INDEX; dc.SubresourceIndex = 0;
            const D3D12_BOX box{ 0, 0, 0, bw, bh, 1 };
            list->CopyTextureRegion(&dc, 0, 0, 0, &sc, &box);
        };
        static mgpu::fg::LosslessCodecGpu g_codec;   // MV/Depth 共用一个实例（同队列顺序执行）
        // §27.16 方案A：池可用且尺寸一致 -> 生产者的拷贝直接写进消费者池（消费者零拷贝）
        //   ★ 只在**纹理槽**路径（降级实验）成立：码流模式下池里没有写数据，
        //     还去填 pool_filled_seq 会让消费者拿到上一轮的空/旧池（13 §13.8）。
        const bool use_pool = (g_c->streams[xm::kStreamMv].codec == 0u) &&
                              ensure_pools() &&
                              g_pending.w == g_pool_w && g_pending.h == g_pool_h;
        const uint32_t pidx = use_pool ? static_cast<uint32_t>(g_seq % g_pool_n) : 0u;
        ID3D12Resource* mv_dst = use_pool ? g_pool_mv[pidx].Get() : g_slot[slot].mv.Get();
        ID3D12Resource* dp_dst = use_pool ? g_pool_dp[pidx].Get() : g_slot[slot].dp.Get();
        const DXGI_FORMAT mv_df = use_pool ? DXGI_FORMAT_R16G16_FLOAT : g_slot[slot].mvf;
        const DXGI_FORMAT dp_df = use_pool ? DXGI_FORMAT_R32_FLOAT : g_slot[slot].df;
        if (use_pool) {
            bar(mv_dst, D3D12_RESOURCE_STATE_COMMON, D3D12_RESOURCE_STATE_COPY_DEST);
            bar(dp_dst, D3D12_RESOURCE_STATE_COMMON, D3D12_RESOURCE_STATE_COPY_DEST);
        }
        // 内核必须先 init（CSO 加载）再判 supports_encode，否则第一帧会把
        // "PSO 还没建"误判成"格式不支持"（2026-12-11 真机：false UNSUPPORTED）。
        const bool codec_ready = g_codec.init(g_dev);
        // ★★ 2026-12-12 修复：codec 流**不能**因为"需要重采样"就退回纹理拷贝。
        //   `texcopy(...)` 的目标在 codec 模式下是 **BUFFER**，CopyTextureRegion 到 buffer 非法
        //   ⇒ 什么都不会写 ⇒ 槽保持零（真机：消费者读到 MV 全 0、插值退化成复制）。
        //   正确做法（与 lock_frame 一致）：重采样在渲染卡上得到**纹理**，再把**它**送去编码，
        //   几何用槽尺寸（= 消费者解码时用的 stream 宽高）。
        // ★ 2026-12-12 轨迹：为什么 MV 编码没跑（一行，前 3 帧）
        {
            static int told_tr = 0;
            if (told_tr < 3) { ++told_tr;
                char b[224];
                std::snprintf(b, sizeof(b),
                    "trace mv blk: mode=%d engage=%d codec=%u rsp_ok=%d need_rsp=%d "
                    "sw=%u sh=%u pw=%u ph=%u bisect=%d",
                    g_copy_mode, g_psess_engage ? 1 : 0,
                    static_cast<unsigned>(g_c->streams[xm::kStreamMv].codec),
                    rsp_ok ? 1 : 0, need_rsp ? 1 : 0, sw, sh,
                    g_pending.w, g_pending.h, g_bisect);
                dbg(b);
            }
        }
        // ★ fr_codec 的日志出口指向 dbg（DLL 里 printf 会丢，看不到 [fr] 行）
        static const bool s_fr_hooked = [] {
            mgpu::fg::fr_log_hook = [](const char* s2) { dbg(s2); };
            return true;
        }();
        (void)s_fr_hooked;
        // ★ 2026-12-14：codec 字段语义：0=纹理, 1=码流, 2=raw-buffer。
        //   只有 1 才是"码流"，2 必须走 raw 提交（之前 !=0 会把 2 误判成码流）。
        const bool mv_codec_stream = (g_c->streams[xm::kStreamMv].codec == 1u);
        // ★ 2026-12-13（TDR 防御，51 §7.4）：**没有 consumer 就不跑 codec**。
        //   三次 TDR 全落在 consumer 启动/退出窗口；`fr_codec.hlsl` 里 **0 个循环**
        //   ⇒ 不是 shader 活锁，而是 codec 的**单份共享 scratch**（e_hist/e_mask/e_out）
        //   在"无背压 ⇒ 多批并发"时被多条 command list 同时写（UAV 无跨 list 屏障）
        //   ⇒ AMD 队列挂起 ⇒ 驱动超时（TDR）。
        //   语义上也不需要：没人消费时编出来的槽不会被任何人读。
        const uint64_t now_hb = static_cast<uint64_t>(GetTickCount64());
        const bool consumer_alive = (g_sync != nullptr) &&
                                    (g_sync->hb_consumer_ms != 0ull) &&
                                    (now_hb < g_sync->hb_consumer_ms + 1000ull);
        if (mv_codec_stream && !consumer_alive && g_bisect != 2) {
            static uint64_t s_fr_skip_ms = 0ull;
            if (now_hb - s_fr_skip_ms >= 1000ull) {
                s_fr_skip_ms = now_hb;
                dbg("[fr] skip: no consumer (hb stale) -> codec idle");
            }
        }
        // ★★ 2026-12-13（**TDR 根因 / 槽状态**）：`fr_codec::encode` 只对槽缓冲放 UAV barrier、
        //   **不转状态**（fr_codec_win.h:246），而槽是 COMMON 创建的（本文件 1208）；
        //   沙盒里是显式 `Bar(dst → UNORDERED_ACCESS)`（tools/fr_codec_bench_win.cpp:531），
        //   所以 bench bit-exact、游戏内第一次 dispatch 就在错误状态下 UAV 写 ⇒ AMD 设备移除。
        if (mv_codec_stream && g_bisect != 2 && consumer_alive) {
            ID3D12Resource* mv_src = rsp_ok ? g_rsp.mv() : g_pending.mv;
            const DXGI_FORMAT mv_f = rsp_ok ? DXGI_FORMAT_R16G16_FLOAT : g_pending.mvf;
            const bool mv_resampled = rsp_ok || fuse_enc;   // 内容几何 = 槽尺寸
            const uint32_t mv_w = mv_resampled ? sw : g_pending.w;
            const uint32_t mv_h = mv_resampled ? sh : g_pending.h;
            // ★★ 2026-12-12 修复：重采样路径的源纹理刚被 barrier 到 COPY_SOURCE
            //   （见上面 `bar(g_rsp.mv(), COMMON -> COPY_SOURCE)`）；这里再声明 COMMON 会让
            //   编码器发出 `COMMON -> NON_PIXEL` 的**假屏障**（实际在 COPY_SOURCE），
            //   驱动直接丢掉那次拷贝 ⇒ 槽里永远是零（真机：解出 MV=0、插值退化成复制）。
            const auto mv_st = D3D12_RESOURCE_STATE_COPY_SOURCE;
            // ★ 与 depth 同一条：用**真实格式**判断（MV 常见 R16G16_FLOAT，但不是必然）
            const DXGI_FORMAT mv_real = (mv_src != nullptr)
                ? mv_src->GetDesc().Format : DXGI_FORMAT_UNKNOWN;
            const bool mv_fmt_ok = (mv_real == DXGI_FORMAT_R16G16_FLOAT ||
                                    mv_real == DXGI_FORMAT_R16G16_TYPELESS);
            // ★★ 2026-12-13（**TDR 根因 / 槽状态**）：`fr_codec` 的 encode 只对槽缓冲放 UAV barrier，
            //   **不转状态**（`fr_codec_win.h:246`），而槽是 `COMMON` 创建的（本文件 1208）；
            //   沙盒里是显式 `Bar(dst → UNORDERED_ACCESS)`（tools/fr_codec_bench_win.cpp:531），
            //   所以 bench bit-exact、游戏内第一次 dispatch 就在错误状态下 UAV 写 ⇒ AMD 设备移除。
            if (!codec_ready || !mv_fmt_ok || !g_codec.supports_encode(mv_f)) {
                declare_unsupported(xm::kXmUnsupportedCodecFmt);
            } else {
                if (fuse_enc) { ++g_m.path_fuse_enc; }
                // ★ 2026-12-13：**跨卡槽只能由 COPY 引擎写**（lock_frame："3D 引擎不发这次跨卡写"）。
                //   fr_encode 只把码流写进 g_stage[0] 并留在 COPY_SOURCE，再登记 PendingCopy，
                //   由 api_present 的 g_dma_q(COPY) 把它拷进共享槽。
                // ★ 2026-12-13：**上一次 DMA 拷贝未完成就不进 codec**（stage/槽 会被并发读写）。
                // ★ 有界等待上一次 DMA 拷贝 retire（通常 <1ms）：保证 stage/槽 不被并发使用，
                //   但**不跳帧**（跳帧会让消费端等不到发布 ⇒ submit 阻塞十几秒的那种挂法）。
                if (g_dma_done != nullptr && g_dma_done->GetCompletedValue() < g_dma_done_value) {
                    static HANDLE s_fr_ev = nullptr;
                    if (s_fr_ev == nullptr) { s_fr_ev = CreateEventW(nullptr, FALSE, FALSE, nullptr); }
                    if (s_fr_ev != nullptr) {
                        (void)g_dma_done->SetEventOnCompletion(g_dma_done_value, s_fr_ev);
                        (void)WaitForSingleObject(s_fr_ev, 20u);
                    }
                }
                // ★★ 2026-12-14（下沉）：编码函数体在 xm_tx_codec_win.cpp（按 lane 选 fr/legacy）。
                mgpu::fg::xm::tx::StreamIo mv_io{};
                mv_io.list = list; mv_io.slot = slot; mv_io.src = mv_src;
                mv_io.src_state = static_cast<uint32_t>(mv_st);
                mv_io.w = mv_w; mv_io.h = mv_h;
                mv_io.fmt = rsp_ok ? DXGI_FORMAT_R16G16_FLOAT : g_pending.mvf;
                const bool fr_mv_ok = mgpu::fg::xm::tx::codec_encode_mv(mv_io);
                const bool fr_stage_ok = fr_mv_ok;
                const bool fr_enc_ok = fr_mv_ok;
                const bool fr_dma_ok = fr_mv_ok;
                if (!fr_mv_ok) {
                    // ★★ 2026-12-13（**"卡死几秒→突发→再卡→TDR" 的根因**）：
                    //   **绝不允许回退旧 codec**。流描述符里 `codec=1` 是常量，消费端永远用
                    //   fr_decode；槽里若混入旧 codec 的码流，消费端按 fr 解析垃圾长度/索引
                    //   ⇒ GPU 乱读 ⇒ 提交长时间阻塞后一次性放行（stall→burst）⇒ 最终 TDR。
                    //   跑不了 codec 就**整帧不发布**。
                    g_pending.valid = false;
                    ++g_m.fail_enc;
                    // ★★ 2026-12-14（诊断）：把"编码失败"拆成 dma/stage/encode 三个原因，
                    //   否则只能靠猜（真机 40fps 掉到 30fps 就是这条路径在丢帧）。
                    static uint64_t s_enc_warn_ms = 0ull;
                    const uint64_t noww = static_cast<uint64_t>(GetTickCount64());
                    if (noww - s_enc_warn_ms >= 1000ull) {
                        s_enc_warn_ms = noww;
                        char b[192];
                        std::snprintf(b, sizeof(b),
                            "warn: mv codec FAILED (input frame dropped): dma_ok=%d "
                            "stage_ok=%d enc_ok=%d %ux%u pending=%u",
                            fr_dma_ok ? 1 : 0, fr_stage_ok ? 1 : 0, fr_enc_ok ? 1 : 0,
                            mv_w, mv_h, g_pending_copy_n);
                        dbg(b);
                    }
                }
                {
                    static int told_enc = 0;
                    if (told_enc < 3) { ++told_enc;
                        char b[192];
                        std::snprintf(b, sizeof(b),
                            "codec mv encode dispatched: slot=%u %ux%u fmt=%u rsp=%d "
                            "src=%p dst=%p",
                            slot, mv_w, mv_h, static_cast<unsigned>(mv_f),
                            rsp_ok ? 1 : 0, static_cast<void*>(mv_src),
                            static_cast<void*>(g_slot[slot].mv.Get()));
                        dbg(b);
                    }
                }
            }
        } else if (!mv_codec_stream) {
            // ★★ 2026-12-14（raw via buffer，已下沉到 xm_tx_texture_win.cpp）：
            //   纹理 -> 私有 staging buffer -> DMA -> 共享 buffer。
            mgpu::fg::xm::tx::StreamIo raw_io{};
            raw_io.list = list; raw_io.slot = slot;
            raw_io.src = rsp_ok ? g_rsp.mv() : g_pending.mv;
            raw_io.src_state = static_cast<uint32_t>(D3D12_RESOURCE_STATE_COPY_SOURCE);
            raw_io.w = rsp_ok ? sw : g_pending.w;
            raw_io.h = rsp_ok ? sh : g_pending.h;
            raw_io.fmt = rsp_ok ? DXGI_FORMAT_R16G16_FLOAT : g_pending.mvf;
            if (!mgpu::fg::xm::tx::texture_copy_mv(raw_io)) {
                g_pending.valid = false;
                ++g_m.fail_enc;
            }
        }
        const bool dp_codec_stream = (g_c->streams[xm::kStreamDepth].codec == 1u);
        // ★ 2026-12-12 诊断：读回游戏给的 MV/Depth **源纹理**一块（第 150 帧后一次）
        {
            static int told_src = 0;
            if (told_src == 0 && g_seq > 150ull) {
                told_src = 1;
                ID3D12CommandQueue* dq = (g_dma_q != nullptr) ? g_dma_q.Get() : game_q;
                const uint32_t mw2 = rsp_ok ? sw : g_pending.w;
                const uint32_t mh2 = rsp_ok ? sh : g_pending.h;
                diag_src_block(g_dev, dq, rsp_ok ? g_rsp.mv() : g_pending.mv, mw2, mh2, "MV");
                diag_src_block(g_dev, dq, rsp_ok ? g_rsp.dep() : g_pending.dp, mw2, mh2, "DEPTH");
            }
        }
        if (dp_codec_stream && consumer_alive) {
            if (g_bisect == 2) {
                // bisect：只验 patch，不碰 MV/depth
            } else {
                // ★ 与 MV 同一条修复：重采样结果（纹理）→ 编码，几何 = 槽尺寸
                ID3D12Resource* dp_src = rsp_ok ? g_rsp.dep() : g_pending.dp;
                const DXGI_FORMAT dp_f = rsp_ok ? DXGI_FORMAT_R32_FLOAT : g_pending.df;
                const bool dp_resampled = rsp_ok || fuse_enc;
                const uint32_t dp_w = dp_resampled ? sw : g_pending.w;
                const uint32_t dp_h = dp_resampled ? sh : g_pending.h;
                const auto dp_st = D3D12_RESOURCE_STATE_COPY_SOURCE;   // ★ 同上（假屏障）
                // ★★ 2026-12-13（崩溃根因之二）：**用纹理的真实格式判断能力**，不能用假设值。
                //   `dp_f` 在 rsp_ok 时被写死成 R32_FLOAT；而游戏深度常见 D32_FLOAT_S8X24，
                //   它**不允许**被当成 R32_FLOAT 的 SRV 读 ⇒ 描述符非法 ⇒ dispatch 后
                //   设备移除（CPU 侧 encode 返回 true，GPU 立刻死）。
                //   沙盒里 depth 是自己建的 D32_FLOAT，所以永远没踩到。
                const DXGI_FORMAT dp_real = (dp_src != nullptr)
                    ? dp_src->GetDesc().Format : DXGI_FORMAT_UNKNOWN;
                const bool dp_fmt_ok = (dp_real == DXGI_FORMAT_R32_FLOAT ||
                                        dp_real == DXGI_FORMAT_D32_FLOAT ||
                                        dp_real == DXGI_FORMAT_R32_TYPELESS);
                {
                    static int told_fmt = 0;
                    if (told_fmt < 3) { ++told_fmt;
                        char b[320];
                        const D3D12_RESOURCE_DESC sd = (dp_src != nullptr)
                            ? dp_src->GetDesc() : D3D12_RESOURCE_DESC{};
                        std::snprintf(b, sizeof(b),
                            "codec depth src fmt=%u real=%u usable=%d rsp=%d is_rsp=%d "
                            "dim=%u wh=%ux%u mips=%u arr=%u flags=0x%x heap=own",
                            static_cast<unsigned>(dp_f),
                            static_cast<unsigned>(dp_real), dp_fmt_ok ? 1 : 0,
                            rsp_ok ? 1 : 0,
                            (dp_src != nullptr && dp_src == g_rsp.dep()) ? 1 : 0,
                            static_cast<unsigned>(sd.Dimension),
                            static_cast<unsigned>(sd.Width), static_cast<unsigned>(sd.Height),
                            static_cast<unsigned>(sd.MipLevels),
                            static_cast<unsigned>(sd.DepthOrArraySize),
                            static_cast<unsigned>(sd.Flags));
                        dbg(b);
                    }
                }
                if (!codec_ready || !dp_fmt_ok || !g_codec.supports_encode(dp_f)) {
                    declare_unsupported(xm::kXmUnsupportedCodecFmt);
                } else {
                    // ★★ 2026-12-14（传输协议）：depth 的编码器由协商后的 lane 决定。
                    mgpu::fg::xm::tx::StreamIo dp_io{};
                    dp_io.list = list; dp_io.slot = slot; dp_io.src = dp_src;
                    dp_io.src_state = static_cast<uint32_t>(dp_st);
                    dp_io.w = dp_w; dp_io.h = dp_h;
                    dp_io.fmt = rsp_ok ? DXGI_FORMAT_R32_FLOAT : g_pending.df;
                    const bool dp_ok = mgpu::fg::xm::tx::codec_encode_dp(dp_io);
                    const bool fr_dma_ok = dp_ok, fr_stage_ok = dp_ok, fr_enc_ok = dp_ok;
                    if (!dp_ok) {
                        // ★ 同 MV：绝不回退旧 codec（否则槽里混格式 ⇒ 消费端乱读）。
                        g_pending.valid = false;
                        ++g_m.fail_enc;
                        static uint64_t s_enc_warn_ms2 = 0ull;
                        const uint64_t noww2 = static_cast<uint64_t>(GetTickCount64());
                        if (noww2 - s_enc_warn_ms2 >= 1000ull) {
                            s_enc_warn_ms2 = noww2;
                            char b[192];
                            std::snprintf(b, sizeof(b),
                                "warn: dp codec FAILED (input frame dropped): dma_ok=%d "
                                "stage_ok=%d enc_ok=%d %ux%u pending=%u",
                                fr_dma_ok ? 1 : 0, fr_stage_ok ? 1 : 0, fr_enc_ok ? 1 : 0,
                                dp_w, dp_h, g_pending_copy_n);
                            dbg(b);
                        }
                    }
                }
            }
        } else if (g_bisect == 2) {
            // bisect：码流槽里没有数据，不做纹理拷贝（那会是非法 CopyTextureRegion）
        } else {
            // ★★ 2026-12-14（raw via buffer，已下沉）：depth 同样走 staging buffer + DMA。
            mgpu::fg::xm::tx::StreamIo raw_io{};
            raw_io.list = list; raw_io.slot = slot;
            raw_io.src = rsp_ok ? g_rsp.dep() : g_pending.dp;
            raw_io.src_state = static_cast<uint32_t>(D3D12_RESOURCE_STATE_COPY_SOURCE);
            raw_io.w = rsp_ok ? sw : g_pending.w;
            raw_io.h = rsp_ok ? sh : g_pending.h;
            raw_io.fmt = rsp_ok ? DXGI_FORMAT_R32_FLOAT : g_pending.df;
            if (!mgpu::fg::xm::tx::texture_copy_dp(raw_io)) {
                g_pending.valid = false;
                ++g_m.fail_enc;
            }
        }
        // ---- H 车道（默认）：HUDless 降采样+PQ -> 码流 -> 槽，**present 之后**跑 ----
        //   渲染卡帧内 0 个 pass（H 也是本帧产物，但和 depth 一样有 ~1ms 的读窗口）。
        if (g_h_mode && g_patch_pending == false &&
            g_c->streams[xm::kStreamUi].slots != 0u &&
            g_pending.dh != nullptr && g_h_w >= 64u && g_h_h >= 64u) {
            const uint32_t uslot = slot % g_c->streams[xm::kStreamUi].slots;
            const bool h_codec = (g_c->streams[xm::kStreamUi].codec != 0u);
            // ★ 45 §2（P2）：H 已经是**目标几何 + R10 PQ**（快照直出 / MGPU_H_FUSED=1）⇒
            //   跳过 record_h_down，直接把 dh 拷进槽（省一次 4K 读 + 一个 dispatch）。
            //   H 模式下 UI 流恒为 raw 纹理槽（codec_ui 只在 !g_h_mode 时为真），所以只需拷贝。
            const D3D12_RESOURCE_DESC hd = g_pending.dh->GetDesc();
            const bool h_pre = (!h_codec && static_cast<uint32_t>(hd.Width) == g_h_w &&
                                static_cast<uint32_t>(hd.Height) == g_h_h &&
                                hd.Format == DXGI_FORMAT_R10G10B10A2_UNORM);
            bool h_ok = false;
            if (h_pre) {
                h_ok = copy_src_to_slot(list, g_pending.dh, g_pending.dhs,
                                        g_slot[uslot].ui.Get(), uslot, g_h_w, g_h_h);
                if (h_ok) { ++g_m.path_h_fused_copy; }
                static bool told_pre = false;
                if (h_ok && !told_pre) {
                    told_pre = true;
                    char b[192];
                    std::snprintf(b, sizeof(b),
                                  "h: HUDless already at %ux%u (snapshot fused) -> direct slot copy"
                                  " (no down pass)", g_h_w, g_h_h);
                    dbg(b);
                }
            } else if (ensure_h_objects(g_h_w, g_h_h)) {
                if (h_codec) { ++g_m.path_h_codec; }
                h_ok = record_h_down(list, g_pending.dh, g_pending.dhs, g_h_w, g_h_h) &&
                       (h_codec
                            ? encode_patch_into_slot(list, g_slot[uslot].ui.Get(), uslot,
                                                     g_h_w, g_h_h, true)
                            : copy_h_to_slot(list, g_slot[uslot].ui.Get(), uslot,
                                             g_h_w, g_h_h));
                if (h_ok) { ++g_m.path_h_down; }
            }
            if (h_ok) {
                g_patch_pending = true;
                static bool told_h = false;
                if (!told_h) {
                    told_h = true;
                    char b[160];
                    std::snprintf(b, sizeof(b),
                                  "h: HUDless lane %ux%u -> sparse codec (div=%u, off-frame)",
                                  g_h_w, g_h_h, g_h_div);
                    dbg(b);
                }
            }
        }

        // ---- UI patch（13 §13.8）：P=backbuffer、H=hudless，几何 = 输出尺寸 ----
        //   结果（稀疏 R10 patch）编码进 stream UI 的码流槽；消费者用它重建 HUDless。
        //   只有真的 dispatch + encode 成功才置 g_patch_pending（= kFrameHasUi）。
        if (!g_h_mode && !g_patch_on_title && g_bisect != 1 && g_ui_patch &&
            g_pending.bb != nullptr && g_pending.dh != nullptr &&
            g_c->streams[xm::kStreamUi].slots != 0u &&
            g_c->streams[xm::kStreamUi].codec != 0u &&
            g_pending.pw >= 64u && g_pending.ph >= 64u) {
            bar(g_pending.bb, g_pending.bbs, D3D12_RESOURCE_STATE_NON_PIXEL_SHADER_RESOURCE);
            bar(g_pending.dh, g_pending.dhs, D3D12_RESOURCE_STATE_NON_PIXEL_SHADER_RESOURCE);
            const bool synth_ok = synth_patch(list, g_pending.bb, g_pending.dh,
                                             g_ui_local.Get(), g_pending.pw, g_pending.ph);
            bool patch_ok = false;
            if (synth_ok) {
                const uint32_t uslot = slot % g_c->streams[xm::kStreamUi].slots;
                patch_ok = encode_patch_into_slot(list, g_slot[uslot].ui.Get(),
                                                 uslot, g_pending.pw, g_pending.ph, true);
            }
            bar(g_pending.bb, D3D12_RESOURCE_STATE_NON_PIXEL_SHADER_RESOURCE, g_pending.bbs);
            bar(g_pending.dh, D3D12_RESOURCE_STATE_NON_PIXEL_SHADER_RESOURCE, g_pending.dhs);
            static bool told_synth = false;
            if (patch_ok) {
                g_patch_pending = true;
                if (!told_synth) { told_synth = true; dbg("synth: UI patch encoded (stream UI, output-size)"); }
            } else if (!told_synth) {
                told_synth = true;
                dbg("synth: patch target unavailable - stream UI idles this frame");
            }
        }
        if (!rsp_ok) {
            bar(g_pending.mv, D3D12_RESOURCE_STATE_COPY_SOURCE, g_mvs);
            bar(g_pending.dp, D3D12_RESOURCE_STATE_COPY_SOURCE, g_dps);
        } else {
            bar(g_rsp.mv(), D3D12_RESOURCE_STATE_COPY_SOURCE, D3D12_RESOURCE_STATE_COMMON);
            bar(g_rsp.dep(), D3D12_RESOURCE_STATE_COPY_SOURCE, D3D12_RESOURCE_STATE_COMMON);
        }
        if (use_pool) {
            bar(mv_dst, D3D12_RESOURCE_STATE_COPY_DEST, D3D12_RESOURCE_STATE_COMMON);
            bar(dp_dst, D3D12_RESOURCE_STATE_COPY_DEST, D3D12_RESOURCE_STATE_COMMON);
        }
        // ★ 46：record CPU 时长（Reset → Close：所有 barrier + dispatch 的记录成本）
        g_m.rec_us_sum += (qpc_us_now() - g_t_rec0_us);
        // ★★ 2026-12-14（**残余竞态**）：入口 gate 用的是"进入本帧时"的心跳快照。
        //   如果本帧的录制/等待把时间拖过 1 s（复现台实测 93 ms 的 submit 就够），
        //   走到这里消费者已经过期，但帧仍会被提交 → 0x887A0001。
        //   ⇒ 提交前再确认一次；过期就 Close 但**不 Execute/不发布**（合法的空转，
        //     下一帧 allocator/list Reset 会复用）。
        if (g_sync != nullptr && g_sync->hb_consumer_ms != 0ull &&
            static_cast<uint64_t>(GetTickCount64()) > g_sync->hb_consumer_ms + 1000ull) {
            g_pending.valid = false;
            ++g_m.skip_no_consumer;
            g_pending_copy_n = 0u;
            (void)list->Close();          // 已 Close 但未执行：下帧可 Reset
            static uint64_t s_nc2_ms = 0ull;
            const uint64_t now2 = static_cast<uint64_t>(GetTickCount64());
            if (now2 - s_nc2_ms >= 1000ull) {
                s_nc2_ms = now2;
                dbg("prod: consumer expired mid-frame -> frame not submitted");
            }
            metrics_log_1s(false);
            return;
        }
        list->Close();
        ID3D12CommandList* ls[1] = { list };
        g_t_sub0_us = qpc_us_now();
        g_copyq->ExecuteCommandLists(1, ls);
        ++g_copy_done_val;
        (void)g_copyq->Signal(g_copy_done.Get(), g_copy_done_val);
        g_m.submit_us_sum += (qpc_us_now() - g_t_sub0_us);
        g_copy_slot_val[cs] = g_copy_done_val;   // ★ P1：本环槽的记账（下次复用它时只等这个值）
        ++g_fv[slot];
        published_val = g_fv[slot];
        // 槽 fence 的 Signal 推迟到元数据写完之后（见 ⑤ / ⑥）
        sig_q = g_copyq.Get();
        sig_f = g_slot[slot].fence.Get();
        // ---- DMA：staging -> 跨卡槽的 bulk copy 交给**拷贝引擎** ----
        //   33MB 的跨卡 CopyBufferRegion 放在 3D 队列上会把 3D 引擎钉住 ~5-8ms；
        //   状态转移已在上面的 DIRECT list 上做完（COPY list 不能 barrier）。
        //   ★ P1：DMA 也按环槽（与 DIRECT 同一个 cs），只等本槽上次提交。
        // ★ dma_abort 提到块外：本次 DMA 若被放弃，后面必须**禁止发布**该槽。
        bool dma_abort = false;
        if (g_pending_copy_n > 0u && g_dma_enabled && g_dma_copy_on &&
            g_dma_q && g_dma_alloc[cs] && g_dma_list[cs] && g_dma_done) {
            if (g_dma_ev == nullptr) { g_dma_ev = CreateEventW(nullptr, FALSE, FALSE, nullptr); }
            if (g_dma_ev != nullptr && g_dma_slot_val[cs] != 0ull &&
                g_dma_done->GetCompletedValue() < g_dma_slot_val[cs]) {
                const uint64_t w0 = qpc_us_now();
                (void)g_dma_done->SetEventOnCompletion(g_dma_slot_val[cs], g_dma_ev);
                // ★★ 2026-12-13（**真机/本地 TDR 的共同触发点**）：
                //   以前这里忽略 Wait 的结果，超时后照样 `Reset()` 一个**仍被 GPU 占用**的
                //   allocator ⇒ Reset 失败 ⇒ 本帧拷贝被丢弃，但 `published_val` 已经非 0
                //   ⇒ 消费者会去解一个**从没被填过/半填**的槽，按 fr 解析垃圾 tile 长度
                //   ⇒ GPU 乱读/超长循环 ⇒ 挂起(TDR)。GPU 越忙/消费者越慢越容易命中，
                //   正好解释"消费者消失或掉帧时必崩"。
                const DWORD wr = WaitForSingleObject(g_dma_ev, 50u);
                const uint64_t dt = qpc_us_now() - w0;
                g_m.wait_dma_us_sum += dt;
                if (dt > g_m.wait_dma_us_max) { g_m.wait_dma_us_max = dt; }
                if (wr != WAIT_OBJECT_0) {
                    dma_abort = true;
                    ++g_m.fail_dma;
                    static int told_ab = 0;
                    if (told_ab < 5) {
                        ++told_ab;
                        char b[176];
                        std::snprintf(b, sizeof(b),
                            "dma: slot %u still busy after %lluus -> frame NOT published "
                            "(no allocator reset)", cs,
                            static_cast<unsigned long long>(dt));
                        dbg(b);
                    }
                }
            }
            bool dma_ok = !dma_abort &&
                          SUCCEEDED(g_dma_alloc[cs]->Reset()) &&
                          SUCCEEDED(g_dma_list[cs]->Reset(g_dma_alloc[cs].Get(), nullptr));
            if (dma_ok) {
                for (uint32_t i = 0; i < g_pending_copy_n; ++i) {
                    const PendingCopy& pc = g_pending_copy[i];
                    ID3D12Resource* ssrc = (pc.src != nullptr) ? pc.src
                                             : g_stage[pc.stream].Get();
                    if (pc.dst == nullptr || ssrc == nullptr) { continue; }
                    mgpu::fg::fr_detail::dred_marker(g_dma_list[cs].Get(),
                                                     (pc.stream == 0) ? 0x1003ull : 0x1004ull);
                    g_dma_list[cs]->CopyBufferRegion(pc.dst, 0, ssrc, 0, pc.bytes);
                }
                dma_ok = SUCCEEDED(g_dma_list[cs]->Close());
            }
            if (dma_ok) {
                g_dma_q->Wait(g_copy_done.Get(), g_copy_done_val);
                ID3D12CommandList* dl[1] = { g_dma_list[cs].Get() };
                g_dma_q->ExecuteCommandLists(1, dl);
                (void)g_dma_q->Signal(g_dma_done.Get(), ++g_dma_done_value);
                g_dma_slot_val[cs] = g_dma_done_value;   // ★ P1：本环槽 DMA 记账
                sig_q = g_dma_q.Get();   // 槽 fence 由拷贝引擎在拷贝完成后 signal
                // 下一帧：stage 仍是 COPY_SOURCE、槽仍是 COPY_DEST（状态表已记好）
            } else {
                static bool told_dma = false;
                if (!told_dma) { told_dma = true; dbg("dma: copy submit FAILED - frame NOT published"); }
                ++g_m.fail_dma;
                dma_abort = true;   // 槽没填上 => 禁止发布
            }
        }
        g_pending_copy_n = 0u;
        if (dma_abort) {
            // 槽没有被填上：把本帧降级为"无数据帧"（published=0 => 消费端不会解它）。
            published_val = 0ull;
            sig_q = nullptr;
            g_pending.valid = false;
        }
        if (use_pool) {
            // 通知消费者：该池的 MV/Depth 已填到 g_seq（消费者等槽 fence 后才用）
            g_c->pool_filled_seq[pidx] = g_seq;
            g_c->pool_last_seq = g_seq;
        }
    } else {
        ++g_m.skip_meta_only;
        static bool told = false;
        if (!told) { told = true; dbg("present: copy mode 0 (metadata only, NO GPU work)"); }
    }

    // ④b credit live 时**不发布“无数据帧”**（published_val == 0）：
    //     消费者永远拿不到它，只会让 head/frames_published 虚增 —— `acq≈pub` 永远不成立；
    //     而且这条路径会绕过闸门（实测：consumer 退出后 head 仍以 ~50/s 前进，
    //     consumed 冻结，lead 从 52 一路涨到 192+）。
    //     例外：mode 0（MGPU_RECORD_COPY=0）本来就是“纯元数据”诊断模式，保持原行为。
    if (g_credit_on && g_copy_mode != 0 && published_val == 0ull && credit_live()) {
        g_pending.valid = false;
        ++g_credit_meta_skip;
        ++g_m.skip_meta_only;
        static int msn = 0;
        if (msn < 5) { ++msn; dbg("present: no data (record skipped) -> publish suppressed"); }
        metrics_log_1s(false);
        return;
    }

    // ⑤ 发布元数据：**先写**（frame_id 在记录时定，qpc_ms 保持 Evaluate 时刻）。
    //    13 §13.8 / 验证版 4725-4727：消费端一旦看到槽 fence 完成，`frames[slot]`
    //    必须已经是这一帧的内容；顺序颠倒会让它读到上一帧的相机/抖动（抖一帧）。
    const uint64_t now_ms = static_cast<uint64_t>(GetTickCount64());
    g_meta.frame_key      = g_seq;
    g_meta.pub_seq        = ++g_pub_seq;
    g_meta.qpc_us         = qpc_us_now();   // 真实微秒时间戳（D/延迟的唯一可信来源）
    if (g_meta.qpc_ms == 0ull) { g_meta.qpc_ms = now_ms; }   // 与 provider 同一时钟域
    // 帧间隔（生产者实测）：present 到 present
    if (g_prev_end_us != 0ull && g_meta.qpc_us > g_prev_end_us) {
        const float dt_ms = static_cast<float>(g_meta.qpc_us - g_prev_end_us) / 1000.0f;
        if (dt_ms > 0.0f && dt_ms < 1000.0f) { g_meta.frame_time_ms = dt_ms; }
    }
    // patch 只有真的写了才宣称（否则消费端会去读从没写过的 patch 槽）
    if (g_patch_pending || g_patch_on_title) { g_meta.flags |= xm::kFrameHasUi; }
    else                 { g_meta.flags &= ~xm::kFrameHasUi; }
    g_meta.published      = published_val;   // 0 = 本帧没有可读槽（mode 0）
    g_c->frames[slot]     = g_meta;
    g_c->frames_published = g_seq;          // head（12.5 验收：head 单调增长）
    MemoryBarrier();

    // ⑥ **最后** Signal 槽 fence（独立队列 / 游戏队列；mode 0 没有）
    if (sig_q != nullptr && sig_f != nullptr && published_val != 0ull) {
        if (FAILED(sig_q->Signal(sig_f, published_val))) {
            static bool told_sig = false;
            if (!told_sig) { told_sig = true; dbg("present: slot fence signal FAILED"); }
        }
    }
    // ★ 46：整帧 CPU 时长 + 发布计数（窗口清零由 metrics_log_1s 负责）
    {
        const uint64_t dt_total = qpc_us_now() - g_t_enter_us;
        g_m.total_us_sum += dt_total;
        if (dt_total > g_m.total_us_max) { g_m.total_us_max = dt_total; }
        if (published_val != 0ull) { ++g_m.pub; }
    }
    // ★ 每帧检查设备（比 1Hz 看门狗精确）：一旦丢失，立刻记录"哪一帧/哪个动作之后"。
    if (g_dev != nullptr) {
        static bool s_told_rm = false;
        if (!s_told_rm) {
            const HRESULT rr = g_dev->GetDeviceRemovedReason();
            if (rr != S_OK) {
                s_told_rm = true;
                char b[224];
                std::snprintf(b, sizeof(b),
                    "DEVICE REMOVED(per-frame) reason=0x%08lX seq=%llu slot=%u "
                    "pending_copy=%u pub=%llu fail_dma=%llu",
                    static_cast<unsigned long>(rr),
                    static_cast<unsigned long long>(g_seq), slot,
                    g_pending_copy_n,
                    static_cast<unsigned long long>(g_m.pub),
                    static_cast<unsigned long long>(g_m.fail_dma));
                dbg(b);
            }
        }
    }
    metrics_log_1s(false);
    ++g_seq;
    g_pending.valid = false;
    g_patch_on_title = false;
    g_rec_slot_valid = false;
    g_patch_pending = false;

    // ⑥ 限帧推进（仅 engage）+ 三时间戳采样 + cap 发布 + 发布间隔统计。
    const uint64_t end_us = qpc_us_now();
    g_ft.present_us = end_us;
    // 33 诊断：present 间隔 max（若某拍间隔远大于 tick，说明有漏拍后在别处补发/突发）。
    if (g_prev_end_us != 0ull && end_us > g_prev_end_us) {
        const uint64_t dt = end_us - g_prev_end_us;
        if (dt > g_pdt_max_us) { g_pdt_max_us = dt; }
    }
    g_prev_end_us = end_us;
    if (g_sync != nullptr) {
        const uint32_t dk = g_sync->df_lim_k;
        if (dk != g_prev_dlk) { g_prev_dlk = dk; ++g_dlk_chg; }
    }
    (void)mgpu::fg::frame_times_feed(g_work, g_ft);   // work = end_work - begin
    if (g_sync != nullptr && now_ms - g_last_cap_ms >= 1000ull && g_work.ready()) {
        g_last_cap_ms = now_ms;
        if (mgpu::fg::publish_cap(g_work, *g_sync, g_acc.p50())) {
            char b[176];
            std::snprintf(b, sizeof(b), "cap: work_p50=%llu us work_p95=%llu us wait_p50=%llu us n=%u",
                          static_cast<unsigned long long>(g_work.work_p50()),
                          static_cast<unsigned long long>(g_work.work_p95()),
                          static_cast<unsigned long long>(g_work.wait_p50()),
                          g_work.samples());
            dbg(b);
        }
    }
    if (g_sync != nullptr && g_pace_on && g_psess_engage) {
        g_pacer.after_present(end_us);
        g_sync->pub_qpc = end_us;           // 纪律：先写 qpc，再 release 写 seq
        g_sync->pub_seq = g_seq;
        g_sync->fg_enabled = 1u;            // 发布本身就是“FG 在跑”的证据
        g_sync->fg_valid = mgpu::kDfFgFlagValid;
    }
    // 33：生产者心跳（GetTickCount64，与消费端 read_producer_lease 同域）。
    if (g_sync != nullptr) {
        g_sync->hb_producer_ms = static_cast<uint64_t>(GetTickCount64());
    }
    (void)g_acc.add(end_us);
    // P5-3：把 acc/head/tick/k/cap 写进生产者 JSONL（每秒一行 + 事件行）。
    g_tel.c.frames_pub = g_seq;
    g_tel.c.no_slot = g_c->no_slot;
    g_tel.c.overrun = g_c->overrun;
    g_tel.c.acc_p50_us = g_acc.p50();
    g_tel.c.acc_p90_us = g_acc.p90();
    g_tel.c.tick_us = g_pacer.tick_us();
    g_tel.c.pub_seq = g_c->frames_published;
    // 26_CONSUMER_V2 §26.5：credit 诊断（MGPU_CREDIT=0 时全 0，schema 不变）
    g_tel.c.credit_stall = g_credit.stats().stalls;
    g_tel.c.credit_waits = g_credit.stats().waits;
    g_tel.c.credit_inflight = g_credit_on ? g_credit.limit() : 0u;
    g_tel.c.credit_wait_us = g_credit_wait_us_last;
    if (g_sync != nullptr) {
        g_tel.c.pace_state = g_sync->pace.state;
        g_tel.c.k = g_sync->pace.k;
        g_tel.c.refresh_hz = g_sync->pace.refresh_hz;
        g_tel.cap_lo_hz = g_sync->cap.lo_hz_x100 / 100u;
        g_tel.cap_hi_hz = g_sync->cap.hi_hz_x100 / 100u;
        g_tel.gpu_busy_p50_us = g_sync->cap.work_p50_us;
        g_tel.gpu_period_p50_us = g_sync->cap.period_p50_us;
    }
    // 33：会话相位（每秒 JSONL 行内）—— 离线直接读出相位/过渡/是否允许限帧+拷贝。
    g_tel.c.sess_phase    = static_cast<uint32_t>(g_psess.phase);
    g_tel.c.sess_settling = (g_psess.pending != g_psess.phase) ? 1u : 0u;
    g_tel.c.sess_engage   = g_psess_engage ? 1u : 0u;
    credit_log_1s(now_ms);
    if (g_tel_f != nullptr && now_ms - g_tel_last_ms >= 1000ull) {
        g_tel_last_ms = now_ms;
        const std::string line = g_tel.to_json_line(g_tel_session, now_ms);
        std::fwrite(line.data(), 1, line.size(), g_tel_f);
        std::fflush(g_tel_f);
        if (g_tel_ev != nullptr) { g_tel.events.write_lines(g_tel_ev, g_tel_session); }
        g_tel.events.clear();
    }
    if (g_acc.samples() >= 8u && now_ms - g_last_stats_ms >= 1000ull) {
        g_last_stats_ms = now_ms;
        char b[560];
        std::snprintf(b, sizeof(b),
            "xm: slots=%u have=%u mvcd=%u pw=%u ph=%u head=%llu acc_p50=%llu us acc_p90=%llu us tick=%llu us engage=%d"
            " dlk=%u cap=%u k=%u hz=%u auto=%d fgt=%llu capt=%llu"
            " resets=%llu dlkchg=%llu dmax_us=%llu frames=%llu limcalls=%llu engoff=%llu gateoff=%llu",
            static_cast<unsigned>(xm::kMaxSlots),
            (unsigned)((g_pending.mv ? 1u : 0u) | (g_pending.dp ? 2u : 0u) |
                       (g_pending.dh ? 4u : 0u) | (g_pending.bb ? 8u : 0u)),
            (unsigned)(g_c ? g_c->streams[xm::kStreamMv].codec : 99u),
            (unsigned)g_pending.w, (unsigned)g_pending.h,
            static_cast<unsigned long long>(g_c->frames_published),
            static_cast<unsigned long long>(g_acc.p50()),
            static_cast<unsigned long long>(g_acc.p90()),
            static_cast<unsigned long long>(g_pacer.tick_us()),
            g_pacer.engaged() ? 1 : 0,
            g_pacer.last_lk(), g_pacer.last_cap_hz(),
            (g_sync != nullptr) ? g_sync->pace.k : 0u,
            (g_sync != nullptr) ? g_sync->pace.refresh_hz : 0u,
            g_pacer.last_auto() ? 1 : 0,
            static_cast<unsigned long long>(g_pacer.last_fg_tick()),
            static_cast<unsigned long long>(g_pacer.last_cap_tick()),
            static_cast<unsigned long long>(g_pacer.resets()),
            static_cast<unsigned long long>(g_dlk_chg),
            static_cast<unsigned long long>(g_pdt_max_us),
            static_cast<unsigned long long>(g_pres_frames),
            static_cast<unsigned long long>(g_lim_calls),
            static_cast<unsigned long long>(g_lim_engoff),
            static_cast<unsigned long long>(g_lim_gateoff));
        dbg(b);
        g_pdt_max_us = 0ull;   // 每窗重置（delta 类）
        g_dlk_chg    = 0ull;
        g_pres_frames = 0ull; g_lim_calls = 0ull; g_lim_engoff = 0ull; g_lim_gateoff = 0ull;
    }
    static int wn = 0;
    if (wn < 5) {
        ++wn;
        const uint32_t code = mgpu::fg::marker_encode(
            mgpu::fg::MarkerId{ g_meta.frame_id,
                                static_cast<uint32_t>(g_meta.qpc_ms & mgpu::fg::kMarkerMsMask) });
        char b[192];
        std::snprintf(b, sizeof(b), "published slot=%u val=%llu seq=%llu marker=%08x",
                      slot, static_cast<unsigned long long>(g_fv[slot]),
                      static_cast<unsigned long long>(g_seq), code);
        dbg(b);
    }
}

int MGPU_PRODUCER_CALL api_start(const void* fg_api) {
    g_fg = static_cast<const MgpuFgApi*>(fg_api);
    if (g_fg == nullptr || g_fg->subscribe == nullptr) { return 1; }

    // 20.3：环境开关**按值解析**（`MGPU_PACE=0` / `MGPU_CODEC=0` 不再误开）。
    g_pace_on  = env_bool("MGPU_PACE", true);
    g_ui_patch = env_bool("MGPU_UI_PATCH", true);
    g_marker_on = env_bool("MGPU_MARKER", false);
    mgpu::fg::marker_set_log([](const char* s2) { if (s2 != nullptr) { dbg(s2); } });
    // ---- 传输形态（13 §13.8，2026-12-11 定版）----
    //   默认 codec = **100% 无损码流 + 独立队列 + 完整元数据 + UI patch**。
    //   `MGPU_TRANSPORT=resample` 是**显式降级**（升降采样/纹理槽），默认关。
    g_transport = kTransportCodec;
    if (const char* e = std::getenv("MGPU_TRANSPORT")) {
        if (_stricmp(e, "resample") == 0 || _stricmp(e, "texture") == 0) {
            g_transport = kTransportResample;
        }
    }
    // ★★ 2026-12-14（传输计划）：env 不再是传输默认；生产者启动时**不建任何传输资源**，
    //   等消费者握手时下发 TransportPlan 才创建。g_transport 仅代表"canonical 行为"。
    mgpu::fg::xm::tx::init_no_transport();
    g_transport = kTransportCodec;
    g_codec_on = false;
    // H 车道：默认开（HUDless 和 depth 同一条 off-frame 车道）
    g_h_mode = env_bool("MGPU_H_MODE", true);
    g_dma_copy_on = env_bool("MGPU_DMA_COPY", true);
    if (const char* e = std::getenv("MGPU_H_DIV")) {
        const int v = std::atoi(e);
        if (v == 2 || v == 4) { g_h_div = static_cast<uint32_t>(v); }
    }
    if (const char* e = std::getenv("MGPU_CANONICAL_BISECT")) {
        g_bisect = std::atoi(e);
        if (g_bisect < 0) { g_bisect = 0; }
        if (g_bisect > 2) { g_bisect = 2; }
    }
    if (g_transport == kTransportCodec) {
        // canonical 原本强制 patch；`MGPU_UI_PATCH=0` 现在**允许**关闭整条 UI 通路
        // （生产者不再合成/降采样/编码 HUDless，消费者 uiMode=NONE）——
        // 双卡链路上省掉一整条流（synth + encode + transport + decode + unblend）。
        if (g_ui_patch) {
            dbg("start: UI patch ON (canonical default)");
        } else {
            g_h_mode = false;   // H 车道一起关
            dbg("start: UI patch OFF -> no UI/HUDless stream, H lane disabled");
        }
    }
    // 26_CONSUMER_V2 §26.5：producer credit（默认 0 = v1 行为完全不变）。
    // `MGPU_INFLIGHT` 覆盖自动上限（0/空 = 按 link 延迟自动；clamp 到 2..6）。
    g_credit_on = env_bool("MGPU_CREDIT", false);
    g_credit.set_enabled(g_credit_on);
    // ★ 生产端持续轻微欠供（OptiScaler VRR 目标 = C·(1 − C/3600)，120Hz→116fps，约 3.3% 余量）。
    //   生产端默认开 auto；MGPU_PACE_HEADROOM=0 关掉（回到精确钉 C/k）。
    {
        bool auto_h = true;
        if (const char* e = std::getenv("MGPU_PACE_HEADROOM")) { auto_h = std::atoi(e) != 0; }
        g_pacer.set_auto_headroom(auto_h);
    }
    // 显式覆盖（A/B）：数值 <1 生效（如 0.90 做深欠供压力测试）；"auto"/空/≥1 → 回 auto。
    if (const char* e = std::getenv("MGPU_PACE_RATE_SCALE")) {
        g_pacer.set_rate_scale(std::atof(e));
    }
    if (const char* e = std::getenv("MGPU_INFLIGHT")) {
        g_credit.set_fixed_limit(mgpu::fg::credit_inflight_from_env(e));
    }
    if (g_credit_on && g_sync == nullptr) { (void)open_sync(); }   // 开关打开就尽早拿到共享页
    if (const char* e = std::getenv("MGPU_RECORD_COPY")) {
        g_copy_mode = std::atoi(e);
        if (g_copy_mode < 0) { g_copy_mode = 0; }
        if (g_copy_mode > 2) { g_copy_mode = 2; }
    }
    if (g_transport == kTransportCodec && g_copy_mode != 1) {
        // canonical = 独立队列（游戏队列 Signal → 拷贝/编码队列 Wait → Execute → Signal）。
        // 内联（2）/纯元数据（0）都不是定版形态：这里直接拉回 1，避免"看起来能跑"。
        char b[160];
        std::snprintf(b, sizeof(b),
                      "start: MGPU_RECORD_COPY=%d ignored - canonical uses copy mode 1 (own queue)",
                      g_copy_mode);
        dbg(b);
        g_copy_mode = 1;
    }
    if (const char* e = std::getenv("MGPU_MV_PERCENT")) {
        g_mv_percent = static_cast<uint32_t>(std::atoi(e));
        if (g_mv_percent < 100u) { g_mv_percent = 100u; }
        if (g_mv_percent > 400u) { g_mv_percent = 400u; }
    }
    if (const char* e = std::getenv("MGPU_DEPTH_PERCENT")) {
        g_depth_percent = static_cast<uint32_t>(std::atoi(e));
        if (g_depth_percent < 100u) { g_depth_percent = 100u; }
        if (g_depth_percent > 400u) { g_depth_percent = 400u; }
    }
    {
        char b[320];
        std::snprintf(b, sizeof(b),
                      "start: TRANSPORT=%s PACE=%d CODEC=%d UI_PATCH=%d MARKER=%d COPY=%d"
                      " mv=%u%% depth=%u%% CREDIT=%d inflight=%u(0=auto) BISECT=%d",
                      (g_transport == kTransportCodec) ? "canonical(codec 100% + own queue + patch)"
                                                       : "DEGRADED(resample copy)",
                      g_pace_on ? 1 : 0, g_codec_on ? 1 : 0, g_ui_patch ? 1 : 0,
                      g_marker_on ? 1 : 0, g_copy_mode, g_mv_percent, g_depth_percent,
                      g_credit_on ? 1 : 0, g_credit.fixed_limit(), g_bisect);
        dbg(b);
        {
            char c[320];
            const char* ec = std::getenv("MGPU_CODEC");
            const char* er = std::getenv("MGPU_RECORD_COPY");
            const char* ek = std::getenv("MGPU_CREDIT");
            const char* et = std::getenv("MGPU_TRANSPORT");
            const char* es = std::getenv("MGPU_MV_SCALE_PCT");
            std::snprintf(c, sizeof(c),
                          "BUILD=2026-12-11T-canonical codec-100 | raw env: TRANSPORT=%s"
                          " CODEC=%s RECORD_COPY=%s CREDIT=%s MV_SCALE_PCT=%s",
                          et ? et : "(unset)", ec ? ec : "(unset)", er ? er : "(unset)",
                          ek ? ek : "(unset)", es ? es : "(unset)");
            dbg(c);
        }
    }
    (void)open_sync();   // DfSync 在 start 就绪：pace/ack 从这里开始有效
    if (g_tel_f == nullptr) {
        char dir[MAX_PATH]{};
        const bool has_dir = GetEnvironmentVariableA("MGPU_LOG_DIR", dir, MAX_PATH) > 0 && dir[0] != '\0';
        char pm[MAX_PATH * 2]{}, pe[MAX_PATH * 2]{};
        if (has_dir) {
            const char* sep = (dir[strlen(dir) - 1] == '\\' || dir[strlen(dir) - 1] == '/') ? "" : "\\";
            std::snprintf(pm, sizeof(pm), "%s%sxess_mfg_producer_metrics.jsonl", dir, sep);
            std::snprintf(pe, sizeof(pe), "%s%sxess_mfg_producer_events.jsonl", dir, sep);
        } else {
            std::snprintf(pm, sizeof(pm), "xess_mfg_producer_metrics.jsonl");
            std::snprintf(pe, sizeof(pe), "xess_mfg_producer_events.jsonl");
        }
        g_tel_f = std::fopen(pm, "w");
        g_tel_ev = std::fopen(pe, "w");
        g_tel_session = (static_cast<uint64_t>(GetCurrentProcessId()) << 32) ^
                        (static_cast<uint64_t>(GetTickCount64()) | 1ull);
    }

    const int rc = g_fg->subscribe(&on_record, nullptr);
    dbg(rc == 0 ? "start: subscribed" : "start: subscribe failed");
    return rc;
}
int MGPU_PRODUCER_CALL api_ui_tag(void*, void*, uint32_t, void*, uint32_t) { return 0; }

// P2-7：游戏侧 FG 门控 -> DfSync（消费者立刻切 1X，不等 200ms 停发推断）。
void MGPU_PRODUCER_CALL api_set_game_fg(int enabled) {
    if (g_sync == nullptr) { (void)open_sync(); }
    if (g_sync == nullptr) { return; }
    g_sync->fg_enabled = enabled ? 1u : 0u;
    ++g_sync->fg_epoch;
    g_sync->fg_valid = mgpu::kDfFgFlagValid;
    char b[96];
    std::snprintf(b, sizeof(b), "fg gate: enabled=%d epoch=%u", enabled ? 1 : 0,
                  g_sync->fg_epoch);
    dbg(b);
}

// P2-5：帧首时间戳（GPU 忙碌区间起点；work = end - begin）。
void MGPU_PRODUCER_CALL api_frame_begin(void*) { g_frame_begin_us = qpc_us_now(); }

void MGPU_PRODUCER_CALL api_shutdown() {
    metrics_log_1s(true);           // ★ 46：退出前把最后一个窗口打出来
    if (g_fg != nullptr && g_fg->unsubscribe != nullptr) { g_fg->unsubscribe(); }
    g_fg = nullptr;
    // ★ 兜底 HUDless 是我们 AddRef 住的（防悬空），退出时必须还回去。
    if (g_last_hudless != nullptr) { g_last_hudless->Release(); g_last_hudless = nullptr; }
    mgpu::fg::marker_shutdown();
    if (g_tel_f != nullptr) { std::fclose(g_tel_f); g_tel_f = nullptr; }
    if (g_tel_ev != nullptr) { std::fclose(g_tel_ev); g_tel_ev = nullptr; }
    if (g_sync != nullptr) { UnmapViewOfFile(g_sync); g_sync = nullptr; }
    if (g_sync_map != nullptr) { CloseHandle(g_sync_map); g_sync_map = nullptr; }
    if (g_cam != nullptr) { UnmapViewOfFile(g_cam); g_cam = nullptr; }
    if (g_cam_map != nullptr) { CloseHandle(g_cam_map); g_cam_map = nullptr; }
    if (g_ack_ev != nullptr) { CloseHandle(g_ack_ev); g_ack_ev = nullptr; }
    if (g_c != nullptr) { UnmapViewOfFile(g_c); g_c = nullptr; }
    if (g_map != nullptr) { CloseHandle(g_map); g_map = nullptr; }
}

MgpuProducerApi g_api{ sizeof(MgpuProducerApi), MGPU_PRODUCER_VERSION,
                       &api_start, &api_present, nullptr, nullptr, &api_shutdown,
                       &api_ui_tag, &api_set_game_fg, &api_frame_begin };

}  // namespace

extern "C" __declspec(dllexport) MgpuProducerApi* MGPU_PRODUCER_CALL
MgpuProducerGetApi(uint32_t, uint32_t) { return &g_api; }
#endif  // _WIN32

// ============================================================================
//  传输协议（生产者侧）的布局重建回调。
//  由 xm_tx_apply_win.cpp 的 poll() 在消费者请求新协议后调用：
//    作废当前槽布局，下一次 on_record 会按新的 lane/pct/slots 走 start_slot_init。
//  注意：这里只"作废"，不重建（重建必须在游戏线程的 on_record 里做）。
// ============================================================================
namespace mgpu::fg::xm::tx {
void on_relayout_request() {
    g_pending.valid = false;
    // resample 是显式降级形态：它影响 patch/H 车道的既有 gate，需要同步 g_transport。
    // raw 仍保持 codec 的 canonical 行为（UI patch + H 车道），所以不降级。
    if (mgpu::fg::xm::tx::resample_kind()) {
        g_transport = kTransportResample;
    } else {
        g_transport = kTransportCodec;
    }
    if (g_c != nullptr) {
        g_c->unsupported = 0u;
        g_c->unsupported_reason = 0u;
    }
    InterlockedExchange(&g_slots_state, 0);
    InterlockedExchange(&g_init_pending, 0);
    g_slw = 0u;
    g_slh = 0u;
    dbg("tx: relayout requested (protocol change)");
}
}  // namespace mgpu::fg::xm::tx


// ============================================================================
//  消费者结束后的**析构**（由 tx::teardown() 调用）：
//  释放全部传输资源（共享映射/堆/槽/围栏/编解码 staging），生产者回到"无传输"状态。
//  新消费者连接时带新的 plan req，会重新创建。
// ============================================================================
namespace mgpu::fg::xm::tx {
void on_teardown_request() {
    g_pending.valid = false;
    if (g_c != nullptr) { UnmapViewOfFile(g_c); g_c = nullptr; }
    if (g_map != nullptr) { CloseHandle(g_map); g_map = nullptr; }
    g_heap.Reset();
    for (int i = 0; i < N; ++i) {
        if (g_slot[i].mv_h != nullptr) { CloseHandle(g_slot[i].mv_h); g_slot[i].mv_h = nullptr; }
        if (g_slot[i].dp_h != nullptr) { CloseHandle(g_slot[i].dp_h); g_slot[i].dp_h = nullptr; }
        if (g_slot[i].fe_h != nullptr) { CloseHandle(g_slot[i].fe_h); g_slot[i].fe_h = nullptr; }
        g_slot[i] = Slot{};
        g_fv[i] = 0;
    }
    g_fr_stage[0].Reset();
    g_fr_stage[1].Reset();
    g_fr_stage_bytes[0] = 0ull;
    g_fr_stage_bytes[1] = 0ull;
    g_raw_stage[0].Reset();
    g_raw_stage[1].Reset();
    g_raw_stage_bytes[0] = 0ull;
    g_raw_stage_bytes[1] = 0ull;
    g_slw = 0u; g_slh = 0u;
    g_hmvf = DXGI_FORMAT_UNKNOWN;
    g_hdf  = DXGI_FORMAT_UNKNOWN;
    g_pending_copy_n = 0u;
    InterlockedExchange(&g_slots_state, 0);
    InterlockedExchange(&g_init_pending, 0);
    dbg("tx: transport torn down (all stream resources released)");
}
}  // namespace mgpu::fg::xm::tx


// ============================================================================
//  传输策略文件用的**薄原语**（不把 g_* 全局直接暴露给策略实现）。
// ============================================================================
namespace mgpu::fg::xm::tx::detail {
ID3D12Device* device() { return g_dev; }
ID3D12Resource* slot_mv(uint32_t s) {
    return (s < static_cast<uint32_t>(N)) ? g_slot[s].mv.Get() : nullptr;
}
ID3D12Resource* slot_dp(uint32_t s) {
    return (s < static_cast<uint32_t>(N)) ? g_slot[s].dp.Get() : nullptr;
}
uint64_t slot_width(uint32_t s) {
    ID3D12Resource* r = slot_mv(s);
    return (r != nullptr) ? r->GetDesc().Width : 0ull;
}
bool dma_copy_enabled() {
    return g_dma_enabled && g_dma_copy_on && g_pending_copy_n < 4u;
}
bool ensure_fr_stage(int st, uint64_t bytes) { return ::ensure_fr_stage(st, bytes); }
ID3D12Resource* fr_stage(int st) {
    return (st >= 0 && st <= 1) ? g_fr_stage[st].Get() : nullptr;
}
bool add_pending_copy(int stream, uint32_t slot, ID3D12Resource* dst,
                      ID3D12Resource* src, uint64_t bytes) {
    if (g_pending_copy_n >= 4u || dst == nullptr || src == nullptr) { return false; }
    PendingCopy& pc = g_pending_copy[g_pending_copy_n++];
    pc.stream = stream; pc.slot = slot; pc.dst = dst; pc.src = src; pc.bytes = bytes;
    return true;
}
bool legacy_encode(ID3D12GraphicsCommandList* list, int stage_idx, int stream, uint32_t slot,
                   ID3D12Resource* src, uint32_t src_state, DXGI_FORMAT fmt,
                   ID3D12Resource* dst, uint32_t w, uint32_t h) {
    return encode_to_slot_staged(list, stage_idx, stream, slot, src,
                                 static_cast<D3D12_RESOURCE_STATES>(src_state), fmt, dst, w, h);
}
void note_enc_fail() { ++g_m.fail_enc; }
ID3D12Resource* ensure_raw_stage(int stream, uint64_t bytes) {
    if (stream < 0 || stream > 1 || bytes == 0ull || g_dev == nullptr) { return nullptr; }
    if (g_raw_stage[stream] != nullptr && g_raw_stage_bytes[stream] >= bytes) {
        return g_raw_stage[stream].Get();
    }
    g_raw_stage[stream].Reset();
    D3D12_HEAP_PROPERTIES hp{}; hp.Type = D3D12_HEAP_TYPE_DEFAULT;
    D3D12_RESOURCE_DESC bd{};
    bd.Dimension = D3D12_RESOURCE_DIMENSION_BUFFER;
    bd.Width = (bytes + 65535ull) & ~65535ull;
    bd.Height = 1; bd.DepthOrArraySize = 1; bd.MipLevels = 1;
    bd.Format = DXGI_FORMAT_UNKNOWN; bd.SampleDesc.Count = 1;
    bd.Layout = D3D12_TEXTURE_LAYOUT_ROW_MAJOR;
    if (FAILED(g_dev->CreateCommittedResource(&hp, D3D12_HEAP_FLAG_NONE, &bd,
            D3D12_RESOURCE_STATE_COMMON, nullptr, IID_PPV_ARGS(&g_raw_stage[stream])))) {
        g_raw_stage_bytes[stream] = 0ull;
        return nullptr;
    }
    g_raw_stage_bytes[stream] = bd.Width;
    return g_raw_stage[stream].Get();
}
void bar(ID3D12GraphicsCommandList* list, ID3D12Resource* r,
         uint32_t before, uint32_t after) {
    if (list == nullptr || r == nullptr || before == after) { return; }
    D3D12_RESOURCE_BARRIER t{};
    t.Type = D3D12_RESOURCE_BARRIER_TYPE_TRANSITION;
    t.Transition.pResource = r;
    t.Transition.Subresource = D3D12_RESOURCE_BARRIER_ALL_SUBRESOURCES;
    t.Transition.StateBefore = static_cast<D3D12_RESOURCE_STATES>(before);
    t.Transition.StateAfter  = static_cast<D3D12_RESOURCE_STATES>(after);
    list->ResourceBarrier(1, &t);
}
void tex_to_buf(ID3D12GraphicsCommandList* list, ID3D12Resource* tex,
                ID3D12Resource* buf, DXGI_FORMAT fmt, uint32_t w, uint32_t h,
                uint32_t pitch) {
    if (list == nullptr || tex == nullptr || buf == nullptr) { return; }
    D3D12_TEXTURE_COPY_LOCATION sc{};
    sc.pResource = tex; sc.Type = D3D12_TEXTURE_COPY_TYPE_SUBRESOURCE_INDEX; sc.SubresourceIndex = 0;
    D3D12_TEXTURE_COPY_LOCATION dc{};
    dc.pResource = buf; dc.Type = D3D12_TEXTURE_COPY_TYPE_PLACED_FOOTPRINT;
    dc.PlacedFootprint.Offset = 0;
    dc.PlacedFootprint.Footprint.Format = fmt;
    dc.PlacedFootprint.Footprint.Width = w;
    dc.PlacedFootprint.Footprint.Height = h;
    dc.PlacedFootprint.Footprint.Depth = 1;
    dc.PlacedFootprint.Footprint.RowPitch = pitch;
    list->CopyTextureRegion(&dc, 0, 0, 0, &sc, nullptr);
}
}  // namespace mgpu::fg::xm::tx::detail

