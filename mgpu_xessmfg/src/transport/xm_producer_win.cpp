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
#include "xm_tx_diag.h"           // 基础设施：日志 + 源纹理诊断
#include "xm_tx_stage.h"          // staging 池（fr/raw 暂存 + 待提交拷贝）
#include "xm_producer_state.h"      // 共享状态模块（设备/槽/队列/会话/指标）
#include "xm_tx_layout.h"           // 布局/引擎资源模块（队列环/槽/anchor/synth）
#include "xm_tx_encode.h"           // 编码/拷贝模块（staging -> 槽）
#include "xm_record.h"               // 记录模块（on_record）
#include "xm_prod_util.h"            // 运行时工具（QPC/相机/credit）
#include "mgpu_shared.h"                     // DfSync（12.6 方案 A 的 pace/ack 页）
#include "mgpu/runtime/session.h"            // 33：会话/角色/动作表（生命周期 + 动作表）

using namespace mgpu::fg;
using xm_tx::dbg;             // 日志（xm_tx_diag_win.cpp）
using xm_tx::diag_src_block;  // 源纹理诊断
namespace stage = xm_tx::stage;   // staging 池模块
using namespace xm_p;             // 共享状态（xm_producer_state_win.cpp）
using namespace xm_layout;        // 布局/资源模块（xm_tx_layout_win.cpp）
using namespace xm_enc;           // 编码/拷贝模块（xm_tx_encode_win.cpp）
using namespace xm_rec;           // 记录模块（xm_record_win.cpp）
using namespace xm_util;          // 运行时工具（xm_prod_util_win.cpp）
using Microsoft::WRL::ComPtr;

namespace {




// ---- P1-3：DfSync（pace/ack）+ 限帧 + 发布间隔统计 + 会话水位 --------------

#ifndef CREATE_WAITABLE_TIMER_HIGH_RESOLUTION
#define CREATE_WAITABLE_TIMER_HIGH_RESOLUTION 0x00000002
#endif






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
                            mv_w, mv_h, stage::pending_count());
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
                                dp_w, dp_h, stage::pending_count());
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
            stage::clear_pending();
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
        if (stage::pending_count() > 0u && g_dma_enabled && stage::dma_copy() &&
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
                for (uint32_t i = 0; i < stage::pending_count(); ++i) {
                    const stage::PendingCopy& pc = stage::pending(i);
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
        stage::clear_pending();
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
                    stage::pending_count(),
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
    stage::set_dma_copy(env_bool("MGPU_DMA_COPY", true));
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
    stage::release_all();   // fr/raw staging + 待提交拷贝
    g_slw = 0u; g_slh = 0u;
    g_hmvf = DXGI_FORMAT_UNKNOWN;
    g_hdf  = DXGI_FORMAT_UNKNOWN;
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
    return g_dma_enabled && stage::dma_copy() && stage::pending_count() < 4u;
}
bool ensure_fr_stage(int st, uint64_t bytes) { return stage::ensure_fr(st, bytes); }
ID3D12Resource* fr_stage(int st) {
    return stage::fr(st);
}
bool add_pending_copy(int stream, uint32_t slot, ID3D12Resource* dst,
                      ID3D12Resource* src, uint64_t bytes) {
    if (src == nullptr) { return false; }
    return stage::add_copy(stream, slot, dst, bytes, src);
}
bool legacy_encode(ID3D12GraphicsCommandList* list, int stage_idx, int stream, uint32_t slot,
                   ID3D12Resource* src, uint32_t src_state, DXGI_FORMAT fmt,
                   ID3D12Resource* dst, uint32_t w, uint32_t h) {
    return encode_to_slot_staged(list, stage_idx, stream, slot, src,
                                 static_cast<D3D12_RESOURCE_STATES>(src_state), fmt, dst, w, h);
}
void note_enc_fail() { ++g_m.fail_enc; }
ID3D12Resource* ensure_raw_stage(int stream, uint64_t bytes) {
    return stage::ensure_raw(stream, bytes);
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

