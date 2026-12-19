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
#include <dxgi1_4.h>   // IDXGISwapChain3（v7 present_marker 取当前后缓冲）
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
#include "xm_tx_internal.h"
#include "xm_dataset_dump.h"       // 传输协议（消费者协商 -> lane/pct/slots）
#include "xm_tx_diag.h"           // 基础设施：日志 + 源纹理诊断
#include "xm_tx_stage.h"          // staging 池（fr/raw 暂存 + 待提交拷贝）
#include "xm_producer_state.h"      // 共享状态模块（设备/槽/队列/会话/指标）
#include "xm_tx_layout.h"           // 布局/引擎资源模块（队列环/槽/anchor/synth）
#include "xm_tx_encode.h"           // 编码/拷贝模块（staging -> 槽）
#include "xm_record.h"               // 记录模块（on_record）
#include "xm_prod_util.h"            // 运行时工具（QPC/相机/credit）
#include "xm_present_publish.h"      // 发布模块（⑤元数据 + ⑥fence/遥测 + 指标）
#include "xm_producer_lifecycle.h"    // 生命周期（api_start/api_shutdown）
#include "xm_present_streams.h"       // 流提交（MV/DP/H/UI patch/DMA）
#include "mgpu_shared.h"                     // DfSync（12.6 方案 A 的 pace/ack 页）
#include "mgpu/runtime/session.h"            // 33：会话/角色/动作表（生命周期 + 动作表）
#include "mgpu/runtime/perf_stage.h"         // ★ 2026-12-19：颜色流埋点（P/col_cpu）

using namespace mgpu::fg;
using xm_tx::dbg;             // 日志（xm_tx_diag_win.cpp）
using xm_tx::diag_src_block;  // 源纹理诊断
namespace stage = xm_tx::stage;   // staging 池模块
using namespace xm_p;             // 共享状态（xm_producer_state_win.cpp）
using namespace xm_layout;        // 布局/资源模块（xm_tx_layout_win.cpp）
using namespace xm_enc;           // 编码/拷贝模块（xm_tx_encode_win.cpp）
using namespace xm_rec;           // 记录模块（xm_record_win.cpp）
using namespace xm_util;          // 运行时工具（xm_prod_util_win.cpp）
using namespace xm_pub;           // 发布模块（xm_present_publish_win.cpp）
using namespace xm_life;          // 生命周期（xm_producer_lifecycle_win.cpp）
using Microsoft::WRL::ComPtr;

// ★ 2026-12-19：stream FG-on 颜色 present 钩子与 api_present 之间的槽号交接
static uint32_t g_pcol_slot = 0u;
static uint64_t g_pcol_seq  = 0ull;
static bool     g_pcol_valid = false;
static uint64_t g_pres_key = 0;   // ★ 逐流帧号：Present 计数（与 rec_key 比较）
// ★ 2026-12-19 FramePacket：FG-on 颜色列表挂起（不单独 Execute），与 MV/DP 列表一次提交
static bool     g_pkt_enable  = false;
static bool     g_pkt_pending = false;
static int      g_pkt_pmr_s = -1;
static int      g_pkt_taken_s = -1;

namespace {




// ---- P1-3：DfSync（pace/ack）+ 限帧 + 发布间隔统计 + 会话水位 --------------

#ifndef CREATE_WAITABLE_TIMER_HIGH_RESOLUTION
#define CREATE_WAITABLE_TIMER_HIGH_RESOLUTION 0x00000002
#endif
















// §27.16 方案A：把消费者的池纹理（SHARED 堆 committed，XeFG 认可）打开成本地资源，
//   之后生产者的 MV/Depth 拷贝直接写进池 -> 消费者侧零拷贝。
//   消费者重启（pid/句柄变化）会自动重开。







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
        // ★ 2026-12-16（重连崩溃修复）：新消费者的 TransportPlan 刚被 poll 应用（g_last_apply_ms），
        //   而 DfSync.hb_consumer_ms 还是**上一消费者退出时写的 1** ⇒ 旧心跳判 stale ⇒ 同一次
        //   api_present 里立刻 teardown，把刚建的槽/映射/堆在 init/layout 期间释放（撞 0x40）。
        //   ⇒ 有效心跳取 max(hb_consumer_ms, last_apply_ms)；teardown 还要求 apply 也已过 5s 且不在 init。
        const uint64_t hb_raw = (g_sync != nullptr) ? g_sync->hb_consumer_ms : 0ull;
        const uint64_t hb_app = mgpu::fg::xm::tx::last_apply_ms();
        // ★ 2026-12-16（修正）：hb==1 是消费者 graceful 退出写的"已死"标记（立即判死，不能等 1s/5s）；
        //   hb==0 未写；新消费者 plan 刚应用（<=2s）但心跳还没写出时给 grace。
        const bool hb_dead_mark = (hb_raw == 0ull || hb_raw <= 1ull);
        const bool hb_fresh     = (!hb_dead_mark) && (now_hb0 <= hb_raw + 1000ull);
        const bool plan_grace   = (hb_app != 0ull) && (now_hb0 <= hb_app + 2000ull);
        if (g_sync != nullptr && !hb_fresh && !plan_grace) {
            g_pending.valid = false;
            ++g_m.skip_no_consumer;
            static uint64_t s_nc_ms = 0ull;
            if (now_hb0 - s_nc_ms >= 1000ull) {
                s_nc_ms = now_hb0;
                char nb[160];
                std::snprintf(nb, sizeof(nb),
                              "prod: no consumer (hb %llums) -> skip all GPU work/publish",
                              static_cast<unsigned long long>(now_hb0 > hb_raw ? now_hb0 - hb_raw : 0ull));
                dbg(nb);
            }
            // ★★ teardown 必须在**最后一次 GPU 提交后 ≥2s**（否则跨卡共享资源在 GPU 在飞时被释放
            //   → device removed / 游戏冻结几帧后崩溃）；且不在 slot init 中；consumer 活着/刚 apply 不拆。
            const uint64_t last_gpu = g_last_pub_ms;
            const bool gpu_idle = (last_gpu == 0ull) || (now_hb0 > last_gpu + 2000ull);
            const bool hb_old  = hb_dead_mark || (now_hb0 > hb_raw + 5000ull);
            const bool app_old = (hb_app == 0ull) || (now_hb0 > hb_app + 2000ull);
            if (gpu_idle && hb_old && app_old &&
                InterlockedCompareExchange(&g_init_pending, 0, 0) == 0 &&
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

    // ★ 2026-12-19（stream 颜色一致性硬门）：FG-on 且颜色走 stream 时，**颜色槽必须
    //   由本帧 present 钩子成功写入**（g_pcol_valid && g_pcol_seq == g_seq）才允许发布。
    //   否则该槽里还是上一轮（16 帧前）的旧颜色，继续发布就会把旧颜色配给新 MV/DP/元数据
    //   （残影/边缘伪影）。写失败/被跳过 ⇒ 整帧丢弃（不发布、不推进 g_seq）。
    if (g_pending.valid && mgpu::fg::xm::tx::proto_is_colour_stream() &&
        !(g_pcol_valid && g_pcol_seq == g_seq)) {
        g_pending.valid = false;
        static uint64_t s_nocol_ms = 0ull;
        const uint64_t nownc = static_cast<uint64_t>(GetTickCount64());
        if (nownc - s_nocol_ms >= 1000ull) {
            s_nocol_ms = nownc;
            dbg("present: stream FG-on frame without colour write -> publish skipped");
        }
        metrics_log_1s(false);
        return;
    }
    // ③ 选槽：优先 seq%slots，冲突时顺延；都不可用就跳过本次（不覆盖在飞数据）。
    uint32_t slot = 0;
    if (g_pcol_valid && g_pcol_seq == g_seq) {
        slot = g_pcol_slot;         // ★ 2026-12-19：stream FG-on 本帧颜色已由 present 钩子写入该槽
        g_pcol_valid = false;
    } else if (g_rec_slot_valid) {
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

    xm_streams::SubmitCtx sc{};
    sc.slot = slot;
    if (!xm_streams::submit_streams(queue_raw, sc)) { return; }
    slot = sc.slot;
    const uint64_t published_val = sc.published_val;
    ID3D12CommandQueue* const sig_q = sc.sig_q;
    ID3D12Fence* const sig_f = sc.sig_f;
    g_meta.pres_key = g_seq;   // 同域：与 rec_key(=g_seq) 可直接比较是否同帧
    if (!xm_pub::publish_frame(slot, published_val, sig_q, sig_f)) { return; }
}


// ============================================================================
//  ★ v7：Present-time marker 盖章（盖到最终 presented 后缓冲上）
//    背景：真机 CP2077（HDR / SL lane）里，Evaluate/SL tag 时刻录到游戏 open list
//    上的 marker 会被之后 HUD/后处理覆盖 ⇒ `[wgc] marker decode ok≈0`（bench 合成
//    路径没有后续 pass，所以正常）。这里在真实 Present 之前、用游戏 present 队列
//    额外提交一个只画 4×6×6 角块的小 list（PRESENT→RT→PRESENT），保证 marker 是
//    最终画面上最后写入的内容；code 仍用本帧 record 时的 g_meta.frame_id/qpc_ms。
// ============================================================================
namespace {
struct PresentMarkerRing {
    ID3D12CommandAllocator*  alloc[4]{};
    ID3D12GraphicsCommandList* list[4]{};
    ID3D12Fence* fence = nullptr;
    HANDLE       ev = nullptr;
    UINT64       fv = 0;
    UINT64       slotFv[4]{};
    int          idx = 0;
    bool         inited = false;
};
PresentMarkerRing g_pmr;

bool pmr_init(ID3D12Device* dev) {
    for (int i = 0; i < 4; ++i) {
        if (FAILED(dev->CreateCommandAllocator(D3D12_COMMAND_LIST_TYPE_DIRECT,
                                               IID_PPV_ARGS(&g_pmr.alloc[i])))) {
            return false;
        }
        if (FAILED(dev->CreateCommandList(0, D3D12_COMMAND_LIST_TYPE_DIRECT,
                                          g_pmr.alloc[i], nullptr,
                                          IID_PPV_ARGS(&g_pmr.list[i])))) {
            return false;
        }
        (void)g_pmr.list[i]->Close();
    }
    if (FAILED(dev->CreateFence(0, D3D12_FENCE_FLAG_NONE, IID_PPV_ARGS(&g_pmr.fence)))) {
        return false;
    }
    g_pmr.ev = CreateEventW(nullptr, FALSE, FALSE, nullptr);
    g_pmr.inited = (g_pmr.ev != nullptr);
    return g_pmr.inited;
}

// ★ 2026-12-19：stream 颜色协议的 **Present 钩子**（菜单/FG off 的结构解）：
//   FG off 时游戏不再调用 DLSS-G Evaluate → on_record/publish 都没有输入；但 Present
//   仍然每帧发生（fakerFG 的 DXGI 钩子）。这里在**游戏 present 队列**上提交一条只含
//   “PRESENT→COPY_SOURCE→CopyTextureRegion(bb→共享颜色槽)→PRESENT”的迷你 list，
//   然后发布一个 kFrameColourOnly 的 publication（元数据 + 槽 fence 都在同一队列顺序
//   之后 signal）。菜单/1X 期间**不做 MV/DP/UI 编码、不做 marker、不走 credit** ——
//   游戏侧只剩一次 33MB 拷贝；消费端按 colour-only 走 1X 直通呈现。
static void stream_colour_present_hook(ID3D12CommandQueue* queue, IDXGISwapChain* sc) {
    // ★ 2026-12-19（真机颜色错乱修复）：FG-on 时也要把**最终画面**（swapchain 后缓冲）作为颜色源。
    //   DLSS-G 的 BACKBUFFER 流是 tonemap/色彩后处理之前的场景线性缓冲（dump 出来偏蓝、缺后处理），
    //   必须用 Present 时刻的 swapchain 后缓冲。这里 FG-on 只做颜色拷贝（写入与 MV/DP 同号的槽），
    //   发布仍由 api_present/submit_streams 完成（同队列顺序保证 MVC/DP DMA 在它之后）。
    const bool fg_on_frame = g_pending.valid;
    ++g_pres_key;
    g_pcol_valid = false;   // 本帧若拷贝失败/提前返回，api_present 不走"已写槽"分支
    if (g_dev == nullptr || g_sync == nullptr) { return; }
    // ★ 颜色压缩埋点：menu 路径绕过 submit_streams，需自己挂 fr 日志出口（否则 [fr] 行丢失）
    static const bool s_fr_hook_p = [] {
        mgpu::fg::fr_log_hook = [](const char* s2) { dbg(s2); };
        return true;
    }();
    (void)s_fr_hook_p;
    // ★ 菜单从第 0 帧开始（没有 record → 没人触发槽初始化）：按 swapchain 尺寸补一次
    //   canonical 格式的异步初始化（R16G16_FLOAT / R32_TYPELESS），之后正常发 colour-only。
    //   注意：槽初始化完成前 g_c 仍是 nullptr，所以这段必须在 g_c 判空之前。
    if (InterlockedCompareExchange(&g_slots_state, 0, 0) != 2) {
        if (InterlockedCompareExchange(&g_slots_state, 0, 0) == 0 &&
            InterlockedCompareExchange(&g_init_pending, 1, 0) == 0) {
            DXGI_SWAP_CHAIN_DESC sd{};
            if (SUCCEEDED(sc->GetDesc(&sd)) && sd.BufferDesc.Width >= 64u &&
                sd.BufferDesc.Height >= 64u) {
                const uint32_t sw = sd.BufferDesc.Width, sh = sd.BufferDesc.Height;
                InterlockedExchange(&g_slots_state, 1);
                dbg("slots: init async (stream present hook, no record yet)");
                start_slot_init(sw, sh, DXGI_FORMAT_R16G16_FLOAT, DXGI_FORMAT_R32_TYPELESS,
                                sw, sh);
            } else {
                InterlockedExchange(&g_init_pending, 0);
            }
        }
        return;
    }
    if (g_c == nullptr) { return; }
    const uint32_t cslots = g_c->streams[xm::kStreamHudless].slots;
    if (cslots == 0u) { return; }
    // 菜单帧率限速（默认 120Hz）：游戏菜单可能无上限，避免把 PCIe/拷贝打满。
    static const double s_max_hz = [] {
        const char* e = std::getenv("MGPU_STREAM_COLOUR_MAX_HZ");
        const double v = (e != nullptr) ? std::atof(e) : 0.0;
        return (v >= 15.0 && v <= 240.0) ? v : 120.0;
    }();
    static uint64_t s_last_us = 0ull;
    const uint64_t now_us = qpc_us_now();
    if (!fg_on_frame && s_last_us != 0ull && now_us > s_last_us &&
        static_cast<double>(now_us - s_last_us) < (1.0e6 / s_max_hz)) {
        return;
    }
    UINT bi = 0u;
    {
        ComPtr<IDXGISwapChain3> s3;
        if (SUCCEEDED(sc->QueryInterface(IID_PPV_ARGS(&s3))) && s3 != nullptr) {
            bi = s3->GetCurrentBackBufferIndex();
        }
    }
    ComPtr<ID3D12Resource> bb;
    if (FAILED(sc->GetBuffer(bi, IID_PPV_ARGS(&bb))) || bb == nullptr) { return; }
    const D3D12_RESOURCE_DESC bd = bb->GetDesc();
    const uint32_t w = static_cast<uint32_t>(bd.Width);
    const uint32_t h = static_cast<uint32_t>(bd.Height);
    if (w < 64u || h < 64u) { return; }
    // ★ 2026-12-19：真机数据集 dump —— colour 在 Present 时刻取（swapchain 最终画面）
    if (fg_on_frame && mgpu::fg::xm::tx::dataset_dump_enabled()) {
        mgpu::fg::xm::tx::dataset_dump_colour(g_dev, queue, bb.Get(), w, h,
            static_cast<uint32_t>(bd.Format), g_seq, 0u);
    }
    uint32_t slot = 0u;
    if (!xm::pick_slot(*g_c, g_seq, slot)) { return; }
    ID3D12Resource* cdst = g_slot[slot % cslots].col.Get();
    if (cdst == nullptr) { return; }
    if (!g_pmr.inited && !pmr_init(g_dev)) { return; }
    const int s = g_pmr.idx;
    g_pmr.idx = (g_pmr.idx + 1) & 3;
    if (g_pmr.slotFv[s] != 0ull && g_pmr.fence->GetCompletedValue() < g_pmr.slotFv[s]) {
        (void)g_pmr.fence->SetEventOnCompletion(g_pmr.slotFv[s], g_pmr.ev);
        (void)WaitForSingleObject(g_pmr.ev, 200u);
    }
    if (FAILED(g_pmr.alloc[s]->Reset())) { return; }
    if (FAILED(g_pmr.list[s]->Reset(g_pmr.alloc[s], nullptr))) { return; }
    auto* cl = g_pmr.list[s];
    auto bar = [&](ID3D12Resource* r, D3D12_RESOURCE_STATES a, D3D12_RESOURCE_STATES b) {
        if (r == nullptr || a == b) { return; }
        D3D12_RESOURCE_BARRIER t{};
        t.Type = D3D12_RESOURCE_BARRIER_TYPE_TRANSITION;
        t.Transition.pResource = r;
        t.Transition.Subresource = D3D12_RESOURCE_BARRIER_ALL_SUBRESOURCES;
        t.Transition.StateBefore = a; t.Transition.StateAfter = b;
        cl->ResourceBarrier(1, &t);
    };
    const uint64_t t0 = qpc_us_now();
    // ★ 2026-12-19：按后缓冲真实格式取 bpp（HDR 下可能是 R16G16B16A16_FLOAT = 8B/px）
    uint32_t bpp = 4u;
    switch (bd.Format) {
        case DXGI_FORMAT_R16G16B16A16_FLOAT:
        case DXGI_FORMAT_R16G16B16A16_TYPELESS:
            bpp = 8u; break;
        default: bpp = 4u; break;
    }
    const uint32_t pitch = (w * bpp + 255u) & ~255u;
    if (cdst->GetDesc().Width < static_cast<uint64_t>(pitch) * h) {
        static int told_sm = 0;
        if (told_sm < 5) { ++told_sm;
            char sb[160];
            std::snprintf(sb, sizeof(sb), "colour hook: slot too small for fmt=%u bpp=%u -> skip",
                          static_cast<unsigned>(bd.Format), bpp);
            dbg(sb);
        }
        return;
    }
    bool ok_w = true;
    if (mgpu::fg::xm::tx::colour_stream_is_fr()) {
        // ★ 颜色压缩：R10 full-frame fr 直写共享槽（menu colour-only 也走压缩）
        ok_w = mgpu::fg::fr_colour_ready(g_dev) &&
               mgpu::fg::fr_encode_colour_direct(cl, g_dev, bb.Get(),
                   static_cast<uint32_t>(D3D12_RESOURCE_STATE_PRESENT), cdst, w, h);
        if (ok_w) { mgpu::fg::fr_tilelen_tick_colour(cl, g_dev); }
    } else {
        bar(bb.Get(), D3D12_RESOURCE_STATE_PRESENT, D3D12_RESOURCE_STATE_COPY_SOURCE);
        D3D12_TEXTURE_COPY_LOCATION sc2{};
        sc2.pResource = bb.Get();
        sc2.Type = D3D12_TEXTURE_COPY_TYPE_SUBRESOURCE_INDEX;
        sc2.SubresourceIndex = 0;
        D3D12_TEXTURE_COPY_LOCATION dc{};
        dc.pResource = cdst;
        dc.Type = D3D12_TEXTURE_COPY_TYPE_PLACED_FOOTPRINT;
        dc.PlacedFootprint.Offset = 0;
        dc.PlacedFootprint.Footprint.Format = bd.Format;
        dc.PlacedFootprint.Footprint.Width = w;
        dc.PlacedFootprint.Footprint.Height = h;
        dc.PlacedFootprint.Footprint.Depth = 1;
        dc.PlacedFootprint.Footprint.RowPitch = pitch;
        cl->CopyTextureRegion(&dc, 0, 0, 0, &sc2, nullptr);
        bar(bb.Get(), D3D12_RESOURCE_STATE_COPY_SOURCE, D3D12_RESOURCE_STATE_PRESENT);
    }
    if (!ok_w) { return; }
    if (FAILED(cl->Close())) { return; }
    // ★ 2026-12-19 FramePacket（整体打包）：FG-on 且打包模式：颜色列表**不单独提交**，
    //   留给 submit_streams 与 MV/DP 列表一次 ExecuteCommandLists 提交（单队列/单 fence）。
    g_pkt_enable = mgpu::fg::xm::tx::packet_mode_enabled();
    if (fg_on_frame && g_pkt_enable && g_copy_mode == 1) {
        g_pkt_pending = true; g_pkt_pmr_s = s;
    } else {
        ID3D12CommandList* ls[1] = { cl };
        queue->ExecuteCommandLists(1, ls);
        ++g_pmr.fv;
        (void)queue->Signal(g_pmr.fence, g_pmr.fv);
        g_pmr.slotFv[s] = g_pmr.fv;
    }
    // 元数据：格式/尺寸（消费端按它解/转换）
    g_c->streams[xm::kStreamHudless].format = static_cast<uint32_t>(bd.Format);
    g_c->streams[xm::kStreamHudless].width  = w;
    g_c->streams[xm::kStreamHudless].height = h;
    // 埋点：复用 [colour] stream(P)（含 colour_only 计数）+ P/col_cpu
    const uint64_t dt = qpc_us_now() - t0;
    mgpu::perf::stage_add("P", "col_cpu", static_cast<double>(dt));
    static uint64_t s_n = 0, s_bytes = 0, s_us = 0, s_max = 0, s_lastms = 0, s_co = 0;
    ++s_n; if (!fg_on_frame) { ++s_co; } s_bytes += static_cast<uint64_t>(pitch) * h; s_us += dt;
    if (dt > s_max) { s_max = dt; }
    const uint64_t nowc = static_cast<uint64_t>(GetTickCount64());
    if (s_lastms == 0ull) { s_lastms = nowc; }
    if (nowc - s_lastms >= 1000ull) {
        const double dt_s = static_cast<double>(nowc - s_lastms) / 1000.0;
        char cb[256];
        std::snprintf(cb, sizeof(cb),
            "[colour] stream(P): n=%llu fail=0 bytes_mb=%.2f bw_mb_s=%.1f "
            "cpu_us=%.0f cpu_max_us=%llu slots=%u len=%u colour_only=%llu",
            static_cast<unsigned long long>(s_n),
            static_cast<double>(s_bytes) / 1048576.0 / dt_s,
            static_cast<double>(s_bytes) / 1048576.0 / dt_s,
            s_n ? (static_cast<double>(s_us) / static_cast<double>(s_n)) : 0.0,
            static_cast<unsigned long long>(s_max),
            static_cast<unsigned>(g_c->streams[xm::kStreamHudless].slots),
            static_cast<unsigned>(mgpu::fg::xm::plan_lane(
                mgpu::fg::xm::tx::spec(mgpu::fg::xm::kStreamColour))),
            static_cast<unsigned long long>(s_co));
        dbg(cb);
        s_n = 0; s_bytes = 0; s_us = 0; s_max = 0; s_co = 0; s_lastms = nowc;
    }
    if (fg_on_frame) {
        // ★ 2026-12-19：逐流帧号统计 —— 比较 Present 键 与 最近 record 的 MV 键
        {
            static uint64_t s_n = 0, s_mis = 0; static DWORD s_t = 0;
            ++s_n;
            if (g_meta.rec_key_mv != 0ull && g_meta.rec_key_mv != g_seq) { ++s_mis; }
            const DWORD nowt = GetTickCount();
            if (s_t == 0) { s_t = nowt; }
            else if (nowt - s_t >= 1000u) {
                std::printf("[keys] pres=%llu rec_mv=%llu mismatch=%llu/%llu\n",
                            static_cast<unsigned long long>(g_pres_key),
                            static_cast<unsigned long long>(g_meta.rec_key_mv),
                            static_cast<unsigned long long>(s_mis),
                            static_cast<unsigned long long>(s_n));
                std::fflush(stdout);
                s_n = 0; s_mis = 0; s_t = nowt;
            }
        }
        // ★ FG-on：颜色已写入槽 slot（与 api_present 将选的是同一槽：同 g_seq 同 pick_slot）；
        //   发布（元数据 + 槽 fence）交给 api_present/submit_streams（同队列：颜色拷贝先于
        //   submit_streams 的 game frame fence Signal ⇒ 在 MV/DP DMA 之前落地）。
        g_pcol_slot = slot; g_pcol_seq = g_seq; g_pcol_valid = true;
        return;
    }
    // ---- 菜单/FG-off：colour-only publication（独立发布）----
    const uint64_t pval = ++g_fv[slot];
    xm::XmFrameShared fm{};
    fm.frame_id  = static_cast<uint32_t>(g_seq & 0xFFFu);
    fm.frame_key = g_seq;
    fm.pub_seq   = ++g_pub_seq;
    fm.qpc_ms    = static_cast<uint64_t>(GetTickCount64());
    fm.qpc_us    = qpc_us_now();
    fm.render_w  = w; fm.render_h = h;
    fm.output_w  = w; fm.output_h = h;
    fm.flags     = xm::kFrameColourOnly;
    fm.pres_key  = g_seq;
    fm.published = pval;
    g_c->frames[slot] = fm;
    g_c->frames_published = g_seq;
    MemoryBarrier();
    (void)queue->Signal(g_slot[slot].fence.Get(), pval);
    g_last_pub_ms = static_cast<uint64_t>(GetTickCount64());
    ++g_m.pub;
    ++g_seq;
    s_last_us = now_us;
}
}  // namespace

void MGPU_PRODUCER_CALL api_present_marker(void* queue_raw, void* swapchain_raw) {
    if (queue_raw == nullptr || swapchain_raw == nullptr) { return; }
    // ★ 2026-12-19：菜单/FG-off 从第 0 帧开始（从未 record）时 g_dev 还是空 —— 从 present
    //   队列取设备（与 record 的 lazy 初始化同义），否则 stream present 钩子无法建槽。
    if (g_dev == nullptr) {
        Microsoft::WRL::ComPtr<ID3D12Device> qd;
        if (SUCCEEDED(static_cast<ID3D12CommandQueue*>(queue_raw)->GetDevice(
                IID_PPV_ARGS(&qd))) && qd) {
            g_dev = qd.Detach();
            stage::bind_device(g_dev);
            dbg("dev: from present queue (no record yet)");
        }
    }
    if (g_dev == nullptr) { return; }
    // ★ 2026-12-15（协议驱动）：marker 只在消费者已连接且有计划时盖章；消费者退出后
    //   生产者退回独立运行态 —— 不再往游戏后缓冲/队列插任何 pass（原本独立跑也会每帧
    //   多一条小 command list + 屏障，可能影响游戏稳定性）。
    if (!mgpu::fg::xm::tx::plan_ready()) { return; }
    {
        const uint64_t now_hb = static_cast<uint64_t>(GetTickCount64());
        const uint64_t hb_raw = (g_sync != nullptr) ? g_sync->hb_consumer_ms : 0ull;
        const uint64_t hb_app = mgpu::fg::xm::tx::last_apply_ms();
        const bool hb_dead_mark = (hb_raw == 0ull || hb_raw <= 1ull);
        const bool hb_fresh = (!hb_dead_mark) && (now_hb <= hb_raw + 1000ull);
        const bool plan_grace = (hb_app != 0ull) && (now_hb <= hb_app + 2000ull);
        if (g_sync == nullptr || (!hb_fresh && !plan_grace)) {
            return;
        }
    }
    // ★ 2026-12-19：stream 颜色协议 —— Present 钩子负责菜单/FG-off 的 colour-only
    //   publication（FG-on 时本帧由 api_present 走 record 路径，hook 内部直接返回）。
    if (mgpu::fg::xm::tx::proto_is_colour_stream()) {
        stream_colour_present_hook(static_cast<ID3D12CommandQueue*>(queue_raw),
                                   static_cast<IDXGISwapChain*>(swapchain_raw));
        return;
    }
    if (!g_marker_on) { return; }
    if (!mgpu::fg::marker_ready()) { (void)mgpu::fg::marker_init(g_dev); }
    if (!mgpu::fg::marker_ready()) { return; }
    if (!g_pmr.inited && !pmr_init(g_dev)) { return; }
    auto* queue = static_cast<ID3D12CommandQueue*>(queue_raw);
    auto* sc    = static_cast<IDXGISwapChain*>(swapchain_raw);
    UINT bi = 0u;
    {
        ComPtr<IDXGISwapChain3> s3;
        if (SUCCEEDED(sc->QueryInterface(IID_PPV_ARGS(&s3))) && s3 != nullptr) {
            bi = s3->GetCurrentBackBufferIndex();
        }
    }
    ComPtr<ID3D12Resource> bb;
    if (FAILED(sc->GetBuffer(bi, IID_PPV_ARGS(&bb))) || bb == nullptr) { return; }
    const D3D12_RESOURCE_DESC bd = bb->GetDesc();
    const uint32_t w = static_cast<uint32_t>(bd.Width);
    const uint32_t h = static_cast<uint32_t>(bd.Height);
    const int s = g_pmr.idx;
    g_pmr.idx = (g_pmr.idx + 1) & 3;
    if (g_pmr.slotFv[s] != 0ull && g_pmr.fence->GetCompletedValue() < g_pmr.slotFv[s]) {
        (void)g_pmr.fence->SetEventOnCompletion(g_pmr.slotFv[s], g_pmr.ev);
        (void)WaitForSingleObject(g_pmr.ev, 200u);
    }
    if (FAILED(g_pmr.alloc[s]->Reset())) { return; }
    if (FAILED(g_pmr.list[s]->Reset(g_pmr.alloc[s], nullptr))) { return; }
    // Present 入口后缓冲状态按 DXGI 契约是 PRESENT；marker_stamp 会 PRESENT→RT→PRESENT。
    const bool ok = mgpu::fg::marker_stamp(g_pmr.list[s], bb.Get(),
                                           static_cast<uint32_t>(bd.Format),
                                           D3D12_RESOURCE_STATE_PRESENT,
                                           g_meta, w, h);
    if (FAILED(g_pmr.list[s]->Close())) { return; }
    if (ok) {
        ID3D12CommandList* ls[1] = { g_pmr.list[s] };
        queue->ExecuteCommandLists(1, ls);
        ++g_pmr.fv;
        (void)queue->Signal(g_pmr.fence, g_pmr.fv);
        g_pmr.slotFv[s] = g_pmr.fv;
        static int told_pm = 0;
        if (told_pm < 3) { ++told_pm; dbg("present_marker: stamped on final backbuffer"); }
    }
}

MgpuProducerApi g_api{ sizeof(MgpuProducerApi), MGPU_PRODUCER_VERSION,
                       &api_start, &api_present, nullptr, nullptr, &api_shutdown,
                       &api_ui_tag, &api_set_game_fg, &api_frame_begin,
                       &api_present_marker };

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
// ★ 2026-12-19 FramePacket：打包条件（stream 颜色 fr + MV/DP/UI fr_direct）
bool packet_mode_enabled() {
    if (!plan_ready() || !proto_is_colour_stream()) { return false; }
    if (!colour_stream_is_fr()) { return false; }
    if (!(impl_is_fr_direct(kStreamMv) && impl_is_fr_direct(kStreamDepth))) { return false; }
    if (spec(kStreamUi).slots != 0u && !impl_is_fr_direct(kStreamUi)) { return false; }
    return true;
}
ID3D12GraphicsCommandList* packet_take_colour_list() {
    if (!g_pkt_pending || g_pkt_pmr_s < 0 || g_pkt_pmr_s > 3) { return nullptr; }
    g_pkt_pending = false;
    g_pkt_taken_s = g_pkt_pmr_s;
    return g_pmr.list[g_pkt_taken_s];
}
void packet_release_colour(ID3D12CommandQueue* q) {
    if (q == nullptr || g_pkt_taken_s < 0) { return; }
    ++g_pmr.fv;
    (void)q->Signal(g_pmr.fence, g_pmr.fv);
    g_pmr.slotFv[g_pkt_taken_s] = g_pmr.fv;
    g_pkt_taken_s = -1;
}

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
// ★ 2026-12-16：颜色流共享槽。颜色只需要短环（默认 3 槽），槽号按流槽数取模。
ID3D12Resource* slot_col(uint32_t s) {
    if (g_c == nullptr) { return nullptr; }
    const uint32_t n = g_c->streams[xm::kStreamHudless].slots;
    if (n == 0u) { return nullptr; }
    const uint32_t i = s % n;
    return (i < static_cast<uint32_t>(N)) ? g_slot[i].col.Get() : nullptr;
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
bool add_pending_packed_copy(int stream, uint32_t slot, ID3D12Resource* dst,
                             ID3D12Resource* src, uint64_t hdr_bytes,
                             ID3D12Resource* hdr_rb) {
    if (src == nullptr) { return false; }
    return stage::add_packed_copy(stream, slot, dst, src, hdr_bytes, hdr_rb);
}

// ★ 2026-12-14（packed wire）：16B 全 0 的 upload buffer（清 header 计数器）+ 每流 16B readback。
ID3D12Resource* packed_zero16() {
    static ComPtr<ID3D12Resource> s_zero;
    if (s_zero || g_dev == nullptr) { return s_zero.Get(); }
    D3D12_HEAP_PROPERTIES hp{}; hp.Type = D3D12_HEAP_TYPE_UPLOAD;
    D3D12_RESOURCE_DESC bd{};
    bd.Dimension = D3D12_RESOURCE_DIMENSION_BUFFER;
    bd.Width = 64ull; bd.Height = 1; bd.DepthOrArraySize = 1; bd.MipLevels = 1;
    bd.Format = DXGI_FORMAT_UNKNOWN; bd.SampleDesc.Count = 1;
    bd.Layout = D3D12_TEXTURE_LAYOUT_ROW_MAJOR;
    if (FAILED(g_dev->CreateCommittedResource(&hp, D3D12_HEAP_FLAG_NONE, &bd,
            D3D12_RESOURCE_STATE_GENERIC_READ, nullptr, IID_PPV_ARGS(&s_zero)))) {
        return nullptr;
    }
    void* p = nullptr;
    const D3D12_RANGE rr{ 0, 64 };
    if (SUCCEEDED(s_zero->Map(0, &rr, &p)) && p != nullptr) {
        std::memset(p, 0, 64);
        s_zero->Unmap(0, nullptr);
    }
    return s_zero.Get();
}
ID3D12Resource* packed_hdr_rb(int stream) {
    static ComPtr<ID3D12Resource> s_rb[2];
    if (stream < 0 || stream > 1 || g_dev == nullptr) { return nullptr; }
    if (s_rb[stream]) { return s_rb[stream].Get(); }
    D3D12_HEAP_PROPERTIES hp{}; hp.Type = D3D12_HEAP_TYPE_READBACK;
    D3D12_RESOURCE_DESC bd{};
    bd.Dimension = D3D12_RESOURCE_DIMENSION_BUFFER;
    bd.Width = 64ull; bd.Height = 1; bd.DepthOrArraySize = 1; bd.MipLevels = 1;
    bd.Format = DXGI_FORMAT_UNKNOWN; bd.SampleDesc.Count = 1;
    bd.Layout = D3D12_TEXTURE_LAYOUT_ROW_MAJOR;
    if (FAILED(g_dev->CreateCommittedResource(&hp, D3D12_HEAP_FLAG_NONE, &bd,
            D3D12_RESOURCE_STATE_COPY_DEST, nullptr, IID_PPV_ARGS(&s_rb[stream])))) {
        return nullptr;
    }
    return s_rb[stream].Get();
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

