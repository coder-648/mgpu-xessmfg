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
#include "mgpu/runtime/trace_sink.h"   // ★ 2026-12-21 P0 埋点：限帧器每帧 trace / 事件
#include "xm_prod_util.h"             // qpc_us_now / wait_until_us_slice（上方 helper 也要用）

// ★ 2026-12-21 P0：限帧器每帧 trace（env MGPU_LIM_TRACE；默认关）+ tick/dlk/pace 变化事件
static void prod_trace_lim(uint64_t t_enter_us, uint64_t t_after_us,
                           uint32_t dlk, uint32_t pace_k, uint64_t tick_us,
                           uint64_t next_before_us, uint64_t next_after_us,
                           uint64_t wait_req_us, uint64_t wait_act_us,
                           uint64_t resets, uint64_t work_us, bool engage) {
    mgpu::trace::TraceSink& tr = mgpu::trace::prod_lim_trace();
    static uint64_t s_seq = 0;
    static uint64_t s_last_tick = 0, s_last_resets = 0;
    static uint32_t s_last_dlk = 0, s_last_pace = 0;
    static bool s_have = false;
    if (tr.on()) {
        tr.Row("%llu,%llu,%llu,%u,%u,%llu,%llu,%llu,%llu,%llu,%llu,%llu,%d",
               static_cast<unsigned long long>(t_enter_us),
               static_cast<unsigned long long>(t_after_us),
               static_cast<unsigned long long>(++s_seq),
               dlk, pace_k,
               static_cast<unsigned long long>(tick_us),
               static_cast<unsigned long long>(next_before_us),
               static_cast<unsigned long long>(next_after_us),
               static_cast<unsigned long long>(wait_req_us),
               static_cast<unsigned long long>(wait_act_us),
               static_cast<unsigned long long>(resets),
               static_cast<unsigned long long>(work_us),
               engage ? 1 : 0);
        if (!s_have || tick_us != s_last_tick) {
            mgpu::trace::prod_event(t_after_us, "lim_tick_change",
                "old=%llu new=%llu dlk=%u pace_k=%u resets=%llu next_before=%llu next_after=%llu",
                static_cast<unsigned long long>(s_last_tick),
                static_cast<unsigned long long>(tick_us), dlk, pace_k,
                static_cast<unsigned long long>(resets),
                static_cast<unsigned long long>(next_before_us),
                static_cast<unsigned long long>(next_after_us));
        }
        if (!s_have || dlk != s_last_dlk) {
            mgpu::trace::prod_event(t_after_us, "lim_dlk_change", "old=%u new=%u tick=%llu",
                s_last_dlk, dlk, static_cast<unsigned long long>(tick_us));
        }
        if (!s_have || pace_k != s_last_pace) {
            mgpu::trace::prod_event(t_after_us, "lim_pace_change", "old=%u new=%u",
                s_last_pace, pace_k);
        }
    }
    s_have = true;
    s_last_tick = tick_us; s_last_resets = resets;
    s_last_dlk = dlk; s_last_pace = pace_k;
    (void)s_last_resets;
    mgpu::trace::prod_event_trace().Tick();
}

// ★ 2026-12-21（66 §5.3）：可中断限帧等待——按 1ms 切片等；期间若 df_lim_k / pace.k / k_target 变化，
//   立刻用新的 pace 重算等待目标（收紧→延长到新槽；放宽→立即释放），不再被旧的一次性 sleep 拖住。
static uint64_t lim_wait_interruptible(mgpu::fg::ProducerPacer& pacer, mgpu::DfSync& sync,
                                       mgpu::fg::ProducerPacer::Step st, uint64_t now_us) {
    if (!st.wait || st.wait_until_us <= now_us) { return now_us; }
    uint64_t wu = st.wait_until_us;
    uint32_t s_dlk = sync.df_lim_k;
    uint32_t s_pk = sync.pace.k;
    uint32_t s_kt = sync.pace.k_target;
    for (;;) {
        const uint64_t now = xm_util::qpc_us_now();
        if (now >= wu) { break; }
        xm_util::wait_until_us_slice(wu, 1000ull);
        const uint32_t d = sync.df_lim_k;
        const uint32_t pk = sync.pace.k;
        const uint32_t kt = sync.pace.k_target;
        if (d != s_dlk || pk != s_pk || kt != s_kt) {
            s_dlk = d; s_pk = pk; s_kt = kt;
            const uint64_t n2 = xm_util::qpc_us_now();
            st = pacer.before_present(n2, sync);
            if (!st.wait) { break; }
            wu = st.wait_until_us;
        }
    }
    return xm_util::qpc_us_now();
}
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
#include "mgpu/transport/fg_link.h"          // ★ 2026-12-23（76）：FgLink / epoch 握手
#include "mgpu/transport/fg_data_validity.h" // ★ 2026-12-27（89 §2 / 90）：FG 数据有效性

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
// ★ 2026-12-22（stream 颜色后置）：present 前已录制的颜色列表，等真实 Present 返回后执行
struct PostColourJob {
    bool                     valid = false;
    ID3D12GraphicsCommandList* col = nullptr;
    ID3D12CommandQueue*      q = nullptr;
    ID3D12Fence*             slot_f = nullptr;
    uint64_t                 pub = 0ull;
    int                      pmr_s = -1;
    ID3D12Fence*             wait_f = nullptr;   // MV/DP 完成 fence（非 packet 路径）
    uint64_t                 wait_val = 0ull;
};
static PostColourJob g_post_col{};
// ★ 2026-12-22（stream 颜色统一机制）：Present 钩子捕获的最终 swapchain 后缓冲，供
//   submit_streams 在 g_list/g_copyq 上与 MV/DP/UI 同列表录制（颜色不再单独录 pmr 列表）。
static ComPtr<ID3D12Resource> g_col_bb;
static uint32_t g_col_w = 0u, g_col_h = 0u, g_col_fmt = 0u;
static bool     g_col_pending = false;
// 2026-12-25 (lock_frame xefg_pause(10) shape): after a swapchain resize, stop publishing for
//   10 presents so nothing in flight refers to the old swapchain back buffers.
static volatile LONG g_resize_pause_n = 0;

// ★ 2026-12-23（76 调试）：MGPU_PSTAGE=<file> 时把 api_present 各阶段落盘（无缓冲），
//   用于定位"present 卡在哪一步"（复现台/真机通用，默认不启用）。
static void pstage(const char* tag) {
    static FILE* f = nullptr;
    static bool tried = false;
    if (!tried) {
        tried = true;
        const char* p = std::getenv("MGPU_PSTAGE");
        if (p != nullptr && p[0] != '\0') { f = _fsopen(p, "w", _SH_DENYNO); }
    }
    if (f != nullptr) {
        std::fprintf(f, "%llu %s\n", static_cast<unsigned long long>(GetTickCount64()), tag);
        std::fflush(f);
    }
}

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

// ★ 2026-12-23（P1/P1.1）：限帧相位对齐公共实现（pre 与 reflex 两条等待路径共用）
//   lead 来源：MGPU_LIM_PHASE_LEAD_US>0 = 固定；否则自适应 = clamp(pub_age_p50+margin, [6ms, min(tick-3ms,40ms)])，
//   斜率限幅 ±80µs/帧（pub_age_p50 由 consumer 写入 DfSync::phase_pub_age_p50_us）。
//   target = "下一个仍来得及的批边界（presented_qpc + n*tick） − (lead + extra_off)"。
//   extra_off：reflex 路径下 wake→publish 的实测偏移（pre 路径为 0）。
static int32_t g_phase_obs_last = 0;
static uint64_t lim_phase_lead_us(mgpu::DfSync* s, uint64_t tick, uint32_t* dbg_p50) {
    if (dbg_p50) { *dbg_p50 = 0u; }
    static const long long s_fixed_raw = [] {
        const char* e = std::getenv("MGPU_LIM_PHASE_LEAD_US");
        return (e != nullptr) ? std::atoll(e) : 0ll;
    }();
    static const bool s_fixed = (s_fixed_raw >= 500 && s_fixed_raw <= 40000);
    static const uint64_t s_fixed_val = s_fixed ? static_cast<uint64_t>(s_fixed_raw) : 0ull;
    static const uint64_t s_margin = [] {
        const char* e = std::getenv("MGPU_LIM_PHASE_MARGIN_US");
        const long long v = (e != nullptr) ? std::atoll(e) : 3000ll;
        return static_cast<uint64_t>((v >= 500 && v <= 12000) ? v : 3000ll);
    }();
    static uint64_t s_cur = 0ull;
    static uint32_t s_last_gen = 0u;
    uint64_t hi = 40000ull;
    if (tick > 2500ull) {
        // ★ V31b：上限只留 0.8ms（原来 tick−3000 与 s_ready_margin 重复扣，V29 之后
        //   Δdata≈25~31ms + margin 3ms 会被截到 tick−3 → 实际余量~0 → 每次抖动都滑格）。
        const uint64_t h2 = tick - 800ull;
        if (h2 < hi) { hi = h2; }
    } else { hi = 2500ull; }
    if (s_fixed) {
        uint64_t L = s_fixed_val;
        if (L > hi) { L = hi; }
        return L;
    }
    // ★ 2026-12-23（P1.1 v2）：用独立 fence 探针的 Δfence（publish→槽 fence 完成，无 worker 排队污染）
    //   lead = clamp(Δfence_p50 + margin(默认 3000µs), 下限 6000, 上限 hi)；斜率 ±80µs/帧。
    //   （旧 pub_age/obs 反馈在 depth2 下会被整批错位污染，弃用。）
    static const int64_t s_ready_margin = [] {
        const char* e = std::getenv("MGPU_LIM_PHASE_MARGIN_US");
        const long long v = (e != nullptr) ? std::atoll(e) : 3000ll;
        return (v >= 500 && v <= 12000) ? static_cast<int64_t>(v) : 3000ll;
    }();
    if (s != nullptr) {
        const uint32_t g1 = s->phase_fence_gen;
        const uint32_t fp50 = s->phase_fence_p50_us;
        const uint32_t fp90 = s->phase_fence_p90_us;
        const uint32_t fn = s->phase_fence_n;
        MemoryBarrier();
        const uint32_t g2 = s->phase_fence_gen;
        if (dbg_p50) { *dbg_p50 = fp50; }
        g_phase_obs_last = static_cast<int32_t>(fp90);
        if (g1 != 0u && g1 == g2 && fn >= 4u && fp50 >= 300u && fp50 <= 30000u && g1 != s_last_gen) {
            s_last_gen = g1;
            uint64_t want = static_cast<uint64_t>(fp50) + static_cast<uint64_t>(s_ready_margin);
            if (want < 6000ull) { want = 6000ull; }
            if (want > hi) { want = hi; }
            if (s_cur == 0ull) { s_cur = want; }
            else if (want > s_cur) { s_cur = (want - s_cur > 80ull) ? (s_cur + 80ull) : want; }
            else { s_cur = (s_cur - want > 80ull) ? (s_cur - 80ull) : want; }
        }
    }
    if (s_cur == 0ull) {
        const uint64_t dflt = (tick > 8000ull) ? (tick - 3000ull) : 8000ull;
        s_cur = (dflt < 28000ull) ? dflt : 28000ull;
    }
    return s_cur;
}

static int64_t g_phase_err_last = 0;
static int64_t g_phase_lobs_last = 0;
static void lim_phase_apply(mgpu::fg::ProducerPacer::Step& st, uint64_t now_us, uint64_t tick,
                            mgpu::DfSync* s, uint64_t extra_off_us, const char* tag) {
    (void)extra_off_us;   // PLL 版本：直接锁 publish 相位，不需要 wake→publish 偏移
    static const bool s_phase = [] {
        const char* e = std::getenv("MGPU_LIM_PHASE");
        return e != nullptr && e[0] == '1';
    }();
    if (!s_phase || !st.engage || s == nullptr || tick == 0ull) { return; }
    static LARGE_INTEGER s_qf{};
    if (s_qf.QuadPart == 0) { QueryPerformanceFrequency(&s_qf); }
    if (s_qf.QuadPart <= 0) { return; }
    const uint64_t pres_raw = s->presented_qpc;
    const uint64_t pub_us = g_last_pub_us;
    if (pres_raw == 0ull || pub_us == 0ull) { return; }
    const uint64_t pres_us = static_cast<uint64_t>(
        static_cast<double>(pres_raw) * 1e6 / static_cast<double>(s_qf.QuadPart));
    if (now_us > pub_us + 2ull * tick) { return; }   // publish 太陈旧（启动/卡顿）→ 不校正
    uint32_t fp50 = 0u;
    const uint64_t lead = lim_phase_lead_us(s, tick, &fp50);
    // ★ V31b：物理不可行（Δdata + 余量 ≥ 一个 tick，例如 k=3 tick=25ms 而 Δdata≈28ms）→ 不做相位校正，
    //   保持自然相位（否则只会把发布推到边界之后 → 欠供/滑格）。
    if (std::strcmp(tag, "reflex") == 0 && fp50 != 0u &&
        static_cast<uint64_t>(fp50) + 3000ull >= tick) { return; }
    if (std::strcmp(tag, "reflex") != 0) {
        // pre 路径（复现台验证用）：绝对目标 = 下一个可赶上的批边界 − lead（nstep 允许 0）。
        uint64_t nstep = 0ull;
        if (now_us + lead > pres_us) {
            nstep = (now_us + lead - pres_us + tick - 1ull) / tick;
            if (nstep < 1ull) { nstep = 1ull; }
        }
        const uint64_t target = pres_us + nstep * tick - lead;
        {
            static uint64_t s_dbg2 = 0ull;
            const uint64_t nms2 = static_cast<uint64_t>(GetTickCount64());
            if (nms2 - s_dbg2 >= 5000ull) {
                s_dbg2 = nms2;
                dbg((std::string("[lim-phase:pre] lead=") + std::to_string(lead) +
                     " fp50=" + std::to_string(fp50) +
                     " target_d=" + std::to_string((int64_t)(target - now_us)) +
                     " tick=" + std::to_string(tick)).c_str());
            }
        }
        if (target > now_us + 150ull && target < now_us + (tick * 16ull) / 10ull) {
            st.wait = true;
            st.wait_until_us = target;
        }
        return;
    }
    // ---- reflex（2077）：绝对边界目标（V31b）----
    //   ★ 旧 modulo 相位检测 lobs=(pres−pub) mod tick / err=wrap(lobs−lead,±tick/2) 在 lead≈tick
    //     时目标点贴在 modulo 跳变沿（lead−tick/2）：真机实测 delta 饱和 ±2500、lobs 在 0~27ms 游走、
    //     每 ~1s 滑一格（auto_pll real 79.6ms，比无 PLL 72.2 差；只有末尾 lobs 偶然落到 27~30 时 real 才 59~64）。
    //     V29 之后 Δdata（publish→data_fence）≈25~31ms，正是 lead≈tick 的根因。
    //   ⇒ 改为绝对边界 B = presented_qpc + n·tick（消费端上一批结束 = 批网格），
    //     publish 目标 = B − lead，wake 目标 = B − lead − off（off = wake→publish EMA）。
    {
        const uint64_t off = extra_off_us;
        uint64_t nstep = 0ull;
        if (now_us + lead + off > pres_us) {
            nstep = (now_us + lead + off - pres_us + tick - 1ull) / tick;
            if (nstep < 1ull) { nstep = 1ull; }
        }
        const int64_t traw = static_cast<int64_t>(pres_us) +
                             static_cast<int64_t>(nstep * tick) -
                             static_cast<int64_t>(lead) - static_cast<int64_t>(off);
        const uint64_t target = (traw > 0) ? static_cast<uint64_t>(traw) : now_us;
        g_phase_lobs_last = static_cast<int64_t>(pres_us + nstep * tick) - static_cast<int64_t>(now_us);
        g_phase_err_last = static_cast<int64_t>(target) - static_cast<int64_t>(now_us);
        {
            static uint64_t s_dbg_ms = 0ull;
            const uint64_t nms = static_cast<uint64_t>(GetTickCount64());
            if (nms - s_dbg_ms >= 5000ull) {
                s_dbg_ms = nms;
                const uint64_t nat = st.wait ? st.wait_until_us : now_us;
                dbg((std::string("[lim-phase:") + tag + "] lead=" + std::to_string(lead) +
                     " fp50=" + std::to_string(fp50) +
                     " off=" + std::to_string(off) +
                     " nstep=" + std::to_string(nstep) +
                     " B_d=" + std::to_string(g_phase_lobs_last) +
                     " target_d=" + std::to_string(g_phase_err_last) +
                     " nat_d=" + std::to_string((int64_t)(nat - now_us)) +
                     " tick=" + std::to_string(tick)).c_str());
            }
        }
        if (target > now_us + 150ull && target < now_us + (tick * 16ull) / 10ull) {
            st.wait = true;
            st.wait_until_us = target;
        }
        return;
    }
}

void MGPU_PRODUCER_CALL api_present(void* queue_raw) {
    xm_p::TxLockGuard s_tx_lock;
    pstage("entry");
    // ★ 2026-12-23（切档崩溃修复）：整个发布路径持"在飞"护栏 —— re-layout 的
    //   init 线程会等它归零后才拆旧映射/槽（否则与 submit_streams/publish_frame 撞 UAF）。
    xm_p::TxInflightGuard s_inflight_guard;
    // ★ 46：指标——每帧入口（含所有早退），并在返回前统一 `metrics_log_1s()`。
    ++g_m.frames;
    g_t_enter_us = qpc_us_now();
    // ★ 2026-12-22：若上一帧的 post-present 颜色尚未执行（例如老 fakerFG 没调 post hook），
    //   在这里兜底同步执行，避免 slot fence 永远不 signal / 覆盖 pending。
    (void)mgpu::fg::xm::tx::colour_post_flush();
    pstage("after_postflush");
    if (InterlockedCompareExchange(&g_resize_pause_n, 0, 0) > 0) {
        InterlockedDecrement(&g_resize_pause_n);
        g_pending.valid = false;
        ++g_m.skip_no_pending;
        mgpu::fg::xm::tx::poll(g_sync);   // 2026-12-25: handshake/plan must progress even while paused
        pstage("return_resize_pause");
        return;
    }
    // 2026-12-20: quiet window after DLSS-G gate toggle (no D3D work while game re-inits)
    if (static_cast<uint64_t>(GetTickCount64()) < g_fg_quiet_until_ms && !g_pending.valid) {
        // 2026-12-25 (Wuchang): rapid FG toggles keep re-arming the quiet window; a real record
        //   already staged this frame must still be published (only idle frames are skipped).
        g_pending.valid = false;
        ++g_m.skip_no_pending;
        // 2026-12-25: the quiet window only skips GPU work -- the session/plan handshake
        //   must still advance.  Wuchang re-arms quiet constantly when FG toggles, which
        //   starved the consumer (producer never applied the consumer plan).
        if (xm_p::producer_epoch_sync()) {
            dbg("xm: new worker epoch / session -> per-epoch reset (defer layout reset)");
        }
        (void)xm_p::producer_apply_pending_layout_reset();
        mgpu::fg::xm::tx::poll(g_sync);
        metrics_log_1s(false);
        return;
    }
    // ★ 2026-12-24（P1-6）：epoch/session 同步必须在 poll 之前：新 worker 先 HELLO，若本帧先
    //   poll 用新 plan 建布局、随后 epoch_sync 又当作新 epoch 再建一次 → 每 epoch 两次 relayout。
    //   现在 epoch_sync 只标记 pending reset（拆旧布局），poll 应用新 plan 时只重建一次。
    pstage("es_before");
    if (xm_p::producer_epoch_sync()) {
        pstage("es_changed");
        dbg("xm: new worker epoch / session -> per-epoch reset (defer layout reset)");
        pstage("es_after_dbg");
        g_tel.events.push(qpc_us_now(), mgpu::fg::kEvSessionReset, mgpu::fg::EvLevel::Info);
        pstage("es_after_events");
    }
    (void)xm_p::producer_apply_pending_layout_reset();
    // ★ 2026-12-24（会话模型）：旧会话资源尚未安全拆完（等 init 空闲 / GPU 静默 2s）→ 不 poll / 不发布；
    //   等 reset 完成的下一帧由 poll 应用新 consumer 的 plan 并重建布局（每 epoch 仅一次 relayout）。
    if (xm_p::producer_layout_reset_pending()) {
        g_pending.valid = false;
        ++g_m.skip_no_pending;
        pstage("return_reset_pending");
        return;
    }
    pstage("after_epoch");
    // ★★ 2026-12-14（传输计划）：消费者可能在运行中重新协商（换流/协议/参数）。
    //   放到最前面：若计划变了，本帧就按新 layout 重建（on_relayout_request）。
    mgpu::fg::xm::tx::poll(g_sync);
    pstage("after_poll");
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
            char ib[224];
            std::snprintf(ib, sizeof(ib),
                          "prod: no consumer transport plan -> idle (req=%llu ack=%llu st=%u gen=%u ver=%u cnt=%u crc=0x%08X hb=%llu)",
                          g_sync ? (unsigned long long)g_sync->tp_plan_req : 0ull,
                          g_sync ? (unsigned long long)g_sync->tp_plan_ack : 0ull,
                          g_sync ? g_sync->tp_plan_state : 0u, g_sync ? g_sync->tp_plan_gen : 0u,
                          g_sync ? g_sync->tp_plan_version : 0u, g_sync ? g_sync->tp_plan_count : 0u,
                          g_sync ? g_sync->tp_plan_crc : 0u,
                          g_sync ? (unsigned long long)g_sync->hb_consumer_ms : 0ull);
            dbg(ib);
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
        pstage("return_creditdrop");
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
        // ★ 2026-12-25（PBZ 启动死锁根因）：hb==0（还没写过心跳）不是 dead mark；hb==1 可能是上一个
        //   consumer 的 dead mark 残留。新 worker 冷启动（XeFG model/shader port）在 PBZ 上 >2s，
        //   旧逻辑 2s plan_grace 一过期就 teardown 并清 plan → 之后 `no consumer transport plan -> idle`
        //   永不发布；worker 主循环阻塞在 pf_q.take 等第一帧 → host_session_tick 不再运行 → hb 永不写
        //   → 死锁（直到 FG off 杀 worker）。改为：新 plan 应用后给 10s startup grace（hb==0/1 都算），
        //   期间不 skip/不 teardown；10s 仍无心跳才按无消费者处理。
        const bool hb_never     = (hb_raw == 0ull);
        const bool hb_dead_mark = (hb_raw == 1ull);
        const bool hb_fresh     = (!hb_never && !hb_dead_mark) && (now_hb0 <= hb_raw + 1000ull);
        const bool plan_grace   = (hb_app != 0ull) && (now_hb0 <= hb_app + 10000ull);
        const bool start_grace  = (hb_never || hb_dead_mark) && (hb_app != 0ull) &&
                                  (now_hb0 <= hb_app + 10000ull);
        if (g_sync != nullptr && !hb_fresh && !plan_grace && !start_grace) {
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
        // ★ 2026-12-19（方案 A）：no-pending 路径（菜单/加载/FG 关闭时游戏不调用 DLSS-G
        //   Evaluate → 没有 record）也要执行限帧器。否则 1X/菜单完全没有限帧，消费者
        //   写的 cap_max_hz“全程上限”形同虚设。这里沿用 df_lim_k（1X 时消费者写 1 ⇒
        //   cap_tick = 1e6*1/120 ≈ 8.33ms ⇒ 游戏 ≤ 屏刷 120Hz；重场景 40fps 不受影响）。
        //   不写 fg_enabled / pub_*（1X 的 fg_enabled 由游戏 SetOptions 决定）。
        if (!g_wait_reflex && g_sync != nullptr && g_pace_on && g_psess_engage) {
            pstage("nopending_lim_before");
            const uint64_t now_no = qpc_us_now();
            const uint64_t tr_next_before = g_pacer.next_us();
            const auto st = g_pacer.before_present(now_no, *g_sync);
            ++g_lim_calls;
            ++g_m.lim_calls;
            g_m.lim_lk = g_pacer.last_lk();
            if (st.engage) { ++g_m.lim_engage; }
            if (!st.engage) { ++g_lim_engoff; }
            const bool tr_waiting = (st.wait && st.wait_until_us > now_no);
            const uint64_t tr_wait_req = tr_waiting ? (st.wait_until_us - now_no) : 0ull;
            uint64_t tr_wait_act = 0ull;
            if (tr_waiting) {
                const uint64_t w0 = qpc_us_now();
                (void)lim_wait_interruptible(g_pacer, *g_sync, st, now_no);
                const uint64_t dw = qpc_us_now() - w0;
                tr_wait_act = dw;
                g_m.lim_wait_sum += dw;
                if (dw > g_m.lim_wait_max) { g_m.lim_wait_max = dw; }
                ++g_m.lim_waits;
            }
            const uint64_t tr_after = qpc_us_now();
            pstage("nopending_lim_after");
            const uint64_t tr_next_after = g_pacer.next_us();
            g_pacer.after_present(tr_after);
            prod_trace_lim(now_no, tr_after, g_sync->df_lim_k, g_sync->pace.k,
                           g_pacer.tick_us(), tr_next_before, tr_next_after,
                           tr_wait_req, tr_wait_act, g_pacer.resets(),
                           (g_ft.end_work_us > g_ft.begin_us && g_ft.begin_us > 0)
                               ? (g_ft.end_work_us - g_ft.begin_us) : 0ull,
                           st.engage);
        } else if (!g_wait_reflex && g_sync != nullptr && g_pace_on) {
            ++g_lim_gateoff;
        }
        // ★ 2026-12-20（1X/菜单期 consumer 误判生产端失联）：生产端心跳只在发布路径
        //   （xm_present_publish_win.cpp）写；游戏关 FG（菜单/标题界面，无 record ⇒
        //   本早退路径）时心跳永不更新 ⇒ consumer 1s 后 ConnectedRun -> Searching
        //   （反复重握手、out_in=0、1X 展示进入 Invalid）。这里在 no-pending 路径同样
        //   刷新 hb_producer_ms（只是"生产端进程活着"的心跳，不涉及发布/限帧语义）。
        if (g_sync != nullptr) {
            g_sync->hb_producer_ms = static_cast<uint64_t>(GetTickCount64());
        }
        static int pn = 0; if (pn < 5) { ++pn; dbg(g_pending.valid ? "present: no dev/c" : "present: no pending"); }
        metrics_log_1s(false);
        pstage("return_nopending");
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

    // ① DfSync（懒打开）+ 会话/水位（P1-7）：epoch/session 同步已在入口处理。
    if (g_sync == nullptr) { (void)open_sync(); }
    // ★ 2026-12-23（76）：epoch 发布门控 —— 只在 active_epoch==g_epoch 且 worker 已 READY 时发布。
    if (mgpu::fg::xm::tx::plan_ready() && !xm_p::producer_publish_allowed()) {
        g_pending.valid = false;
        ++g_m.skip_no_pending;
        metrics_log_1s(false);
        return;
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
    // ★ V21e：短释放窗口测量（消费者经 DfSync.probe.req 请求；放开限帧 12 帧测原生 Present 间隔）
    static uint32_t s_probeSeen = 0u;
    static int      s_probeLeft = 0;
    static uint64_t s_probePrev = 0ull;
    static uint64_t s_probeIv[16]{};
    static int      s_probeIvN = 0;
    bool probe_release = false;
    if (g_sync != nullptr && g_pace_on && g_psess_engage) {
        const uint32_t req = g_sync->probe.req;
        if (req != s_probeSeen && req != 0u) {
            s_probeSeen = req; s_probeLeft = 12; s_probeIvN = 0; s_probePrev = 0ull;
        }
        if (s_probeLeft > 0) {
            probe_release = true;
            const uint64_t tn = now_us;
            if (s_probePrev != 0ull && tn > s_probePrev) {
                const uint64_t iv = tn - s_probePrev;
                if (iv > 2000ull && iv < 200000ull && s_probeIvN < 16) { s_probeIv[s_probeIvN++] = iv; }
            }
            s_probePrev = tn;
            if (--s_probeLeft == 0) {
                uint64_t tmp[16]; int m = 0;
                for (int i = 2; i < s_probeIvN; ++i) { tmp[m++] = s_probeIv[i]; }
                if (m >= 3) {
                    for (int i = 1; i < m; ++i) { uint64_t v = tmp[i]; int j = i - 1; while (j >= 0 && tmp[j] > v) { tmp[j + 1] = tmp[j]; --j; } tmp[j + 1] = v; }
                    g_sync->probe.native_p50_us = (uint32_t)tmp[m / 2];
                    g_sync->probe.n = (uint32_t)m;
                    g_sync->probe.qpc_ms = (uint32_t)GetTickCount64();
                    MemoryBarrier();
                    g_sync->probe.ack = s_probeSeen;
                    InterlockedIncrement(reinterpret_cast<volatile LONG*>(&g_sync->probe.gen));
                } else {
                    g_sync->probe.n = 0u;
                    g_sync->probe.ack = s_probeSeen;
                }
            }
        }
    }
    if (!g_wait_reflex && !probe_release && g_sync != nullptr && g_pace_on && g_psess_engage) {
        const uint64_t tr_enter = now_us;   // 限帧前 Present 入口（与 tr_after 同序）
        const uint64_t tr_next_before = g_pacer.next_us();
        auto st = g_pacer.before_present(now_us, *g_sync);
        lim_phase_apply(st, now_us, g_pacer.tick_us(), g_sync, 0ull, "pre");
        ++g_lim_calls;
        ++g_m.lim_calls;
        g_m.lim_lk = g_pacer.last_lk();
        if (st.engage) { ++g_m.lim_engage; }
        if (!st.engage) { ++g_lim_engoff; }   // 诊断：调了限帧但 engage=false（ack 过期/状态不对）
        const bool tr_waiting = (st.wait && st.wait_until_us > now_us);
        const uint64_t tr_wait_req = tr_waiting ? (st.wait_until_us - now_us) : 0ull;
        uint64_t tr_wait_act = 0ull;
        if (tr_waiting) {
            // ★ 47 §3：这就是**真回压**——阻塞在游戏的 Present 里。指标记下来，
            //   用来区分"回压到渲染卡"和"消费端只是把输入丢了"。
            const uint64_t w0 = qpc_us_now();
            pstage("lim_wait_before");
            (void)lim_wait_interruptible(g_pacer, *g_sync, st, now_us);
            pstage("lim_wait_after");
            const uint64_t dw = qpc_us_now() - w0;
            tr_wait_act = dw;
            g_m.lim_wait_sum += dw;
            if (dw > g_m.lim_wait_max) { g_m.lim_wait_max = dw; }
            ++g_m.lim_waits;
            now_us = qpc_us_now();
        }
        {
            static uint64_t s_pms = 0ull;
            const uint64_t ms = static_cast<uint64_t>(GetTickCount64());
            if (ms - s_pms >= 1000ull) {
                s_pms = ms;
                char pb[256];
                std::snprintf(pb, sizeof(pb),
                    "[phase-dbg] enter=%llu after=%llu tgt=%llu wait=%llu pub_prev=%llu tick=%llu",
                    static_cast<unsigned long long>(tr_enter),
                    static_cast<unsigned long long>(now_us),
                    static_cast<unsigned long long>(st.wait_until_us),
                    static_cast<unsigned long long>(tr_wait_act),
                    static_cast<unsigned long long>(g_last_pub_us),
                    static_cast<unsigned long long>(g_pacer.tick_us()));
                dbg(pb);
            }
        }
        const uint64_t tr_next_after = g_pacer.next_us();
        prod_trace_lim(tr_enter, now_us, g_sync->df_lim_k, g_sync->pace.k,
                       g_pacer.tick_us(), tr_next_before, tr_next_after,
                       tr_wait_req, tr_wait_act, g_pacer.resets(),
                       (g_ft.end_work_us > g_ft.begin_us && g_ft.begin_us > 0)
                           ? (g_ft.end_work_us - g_ft.begin_us) : 0ull,
                       st.engage);
    } else if (!g_wait_reflex && g_sync != nullptr && g_pace_on) {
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
    pstage("submit_before");
    if (!xm_streams::submit_streams(queue_raw, sc)) {
        // ★ 2026-12-27（FG 数据有效性）：编码/传输失败计一次 data-invalid（enc_fail）；
        //   本帧不发布（消费者 starve→1X 兜底），不污染下一帧的 colour-only marker。
        (void)xm_p::data_note_invalid(mgpu::fg::data::kEncFail);
        g_data_invalid_seq = 0ull;
        g_pending.valid = false;
        return;
    }
    pstage("submit_after");
    slot = sc.slot;
    const uint64_t published_val = sc.published_val;
    const uint64_t data_fence_val = sc.data_fence_val;   // ★ V29：0 = 同 published
    ID3D12CommandQueue* const sig_q = sc.sig_q;
    ID3D12Fence* const sig_f = sc.sig_f;
    g_meta.pres_key = g_seq;   // 同域：与 rec_key(=g_seq) 可直接比较是否同帧
    if (!xm_pub::publish_frame(slot, published_val, sig_q, sig_f, data_fence_val)) { return; }
    pstage("end");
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

// ★ 2026-12-25（Win+Tab 花屏修复）：colour-only 路径的 packed 颜色 staging（每 PMR 槽一份）。
//   packed 线格式必须先在本地 staging 上用 UAV 编码，再由 CopyBufferRegion 整车拷到跨卡槽
//   （跨 adapter 共享内存不能被 3D/UAV 直接可靠写；见 xm_tx_colour_win.cpp 同注释）。
static ID3D12Resource* colour_only_packed_stage(ID3D12Device* dev, int ring, uint64_t bytes) {
    static Microsoft::WRL::ComPtr<ID3D12Resource> s[4];
    static uint64_t sb[4] = { 0ull, 0ull, 0ull, 0ull };
    const int i = ring & 3;
    if (s[i] != nullptr && sb[i] >= bytes) { return s[i].Get(); }
    s[i].Reset(); sb[i] = 0ull;
    if (dev == nullptr || bytes == 0ull) { return nullptr; }
    D3D12_HEAP_PROPERTIES hp{}; hp.Type = D3D12_HEAP_TYPE_DEFAULT;
    D3D12_RESOURCE_DESC bd{};
    bd.Dimension = D3D12_RESOURCE_DIMENSION_BUFFER;
    bd.Width = (bytes + 65535ull) & ~65535ull;
    bd.Height = 1; bd.DepthOrArraySize = 1; bd.MipLevels = 1;
    bd.Format = DXGI_FORMAT_UNKNOWN; bd.SampleDesc.Count = 1;
    bd.Layout = D3D12_TEXTURE_LAYOUT_ROW_MAJOR;
    bd.Flags = D3D12_RESOURCE_FLAG_ALLOW_UNORDERED_ACCESS;
    if (FAILED(dev->CreateCommittedResource(&hp, D3D12_HEAP_FLAG_NONE, &bd,
            D3D12_RESOURCE_STATE_COMMON, nullptr, IID_PPV_ARGS(&s[i]))) || s[i] == nullptr) {
        return nullptr;
    }
    sb[i] = bd.Width;
    return s[i].Get();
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
    // ★ 2026-12-27（FG 数据有效性）：on_record 判定无效时写入的 marker（同 g_seq）→
    //   本帧按 colour-only 1X 保活发布，并带上 kFrameDataInvalid + reason。
    if (g_data_invalid_seq != 0ull && g_data_invalid_seq != g_seq) { g_data_invalid_seq = 0ull; }
    const uint32_t di_reason = (g_data_invalid_seq == g_seq && g_data_invalid_reason != 0u)
                                   ? g_data_invalid_reason : 0u;
    if (di_reason != 0u) { g_data_invalid_seq = 0ull; }   // 消费一次
    const bool fg_data_invalid = (di_reason != 0u);
    ++g_pres_key;
    g_pcol_valid = false;   // 本帧若拷贝失败/提前返回，api_present 不走"已写槽"分支
    g_col_pending = false;
    g_col_bb.Reset();
    if (g_dev == nullptr || g_sync == nullptr) { return; }
    // ★ 2026-12-23（76 epoch 门控）：非 active epoch / 游戏 1X / 用户关闭时不做任何 stream 颜色发布。
    // ★ 2026-12-25（84 §17.5）：改走 colour-only 门 —— bus 的 Suspended(1X 保活) 期间也要继续发色。
    if (!xm_p::producer_colour_only_allowed()) { return; }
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
    // ★ 2026-12-25（Wuchang 花屏/帧率不对根因）：Wuchang 每游戏帧并发两次 Present
    //   （present_trace 同一 before_us 两行）。一次带 record → api_present 发 complete FG
    //   publication；另一拍没有 pending → 这里会被当成 colour-only 再发一条。consumer 随机
    //   取到 colour-only → 每帧 colour-only↔FG 边沿（prev invalid + scene-cut），输出退回 1X
    //   且插值画面异常。距上一次真实 publication < 3ms 时不再补发 colour-only（同一帧去重）。
    if (!fg_on_frame) {
        const uint64_t nowms = static_cast<uint64_t>(GetTickCount64());
        if (g_last_pub_ms != 0ull && nowms < g_last_pub_ms + 3ull) { return; }
        // ★ 2026-12-27（Wuchang 真机日志）：游戏每帧两次 Present，第二拍偶尔 >3ms 到达
        //   → 泄漏一条孤立 colour-only publication（`colour_only=1` 秒窗 ~19 次/场）→
        //   消费端 DataHold 频繁 1X + cut(2) 复位。game FG 仍 ON 且距上次**完整**发布
        //   不足 100ms 时，抑制同帧第二拍的 colour-only；真停发超过窗口后仍照常发
        //   colour-only 1X 保活（data-invalid 帧不受此抑制）。
        if (!fg_data_invalid) {
            const LONG gf = InterlockedCompareExchange(&g_game_fg, 0, 0);
            if (gf > 0 && g_last_full_pub_ms != 0ull &&
                nowms < g_last_full_pub_ms + 100ull) {
                return;
            }
        }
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
    // ★ 2026-12-26（切换窗口「叠加帧」顺序修正）：后缓冲尺寸 != 当前 ring 布局的 colour 几何
    //   （游戏 swapchain 刚 resize、ring 还没重排）→ **绝不**把新尺寸 colour 写进旧代 ring
    //   （slot 布局/消费端 sink 还是旧尺寸 → 2K 叠 4K / 错尺寸解码）。
    //   这里直接触发（或等在跑的）异步重排（state=0 + start_slot_init 新尺寸），本帧不发布。
    {
        const uint32_t lay_w = g_c->streams[xm::kStreamHudless].width;
        const uint32_t lay_h = g_c->streams[xm::kStreamHudless].height;
        if (lay_w != 0u && lay_h != 0u && (lay_w != w || lay_h != h)) {
            if (InterlockedCompareExchange(&g_init_pending, 1, 0) == 0) {
                InterlockedExchange(&g_slots_state, 0);
                dbg("colour hook: backbuffer != ring layout -> relayout slots");
                start_slot_init(w, h, DXGI_FORMAT_R16G16_FLOAT, DXGI_FORMAT_R32_TYPELESS,
                                w, h);
            }
            return;
        }
    }
    // ★ 2026-12-19：真机数据集 dump —— colour 在 Present 时刻取（swapchain 最终画面）
    if (fg_on_frame && mgpu::fg::xm::tx::dataset_dump_enabled()) {
        mgpu::fg::xm::tx::dataset_dump_colour(g_dev, queue, bb.Get(), w, h,
            static_cast<uint32_t>(bd.Format), g_seq, 0u, g_meta._pad_v4);
    }
    uint32_t slot = 0u;
    if (!xm::pick_slot(*g_c, g_seq, slot)) { return; }
    ID3D12Resource* cdst = g_slot[slot % cslots].col.Get();
    if (cdst == nullptr) { return; }
    // ★ 2026-12-22（stream 颜色统一机制）：FG-on 时只捕获后缓冲引用/尺寸/格式，不在这里
    //   录制/执行；颜色编码由 api_present → submit_streams 在 g_list/g_copyq 同一列表里与
    //   MV/DP/UI 一起录制/提交（同 slot ring、g_copy_done、publish、槽 fence）。
    if (fg_on_frame && mgpu::fg::xm::tx::colour_unified_enabled()) {
        uint32_t bpp = 4u;
        if (bd.Format == DXGI_FORMAT_R16G16B16A16_FLOAT ||
            bd.Format == DXGI_FORMAT_R16G16B16A16_TYPELESS) { bpp = 8u; }
        const uint32_t pitch = (w * bpp + 255u) & ~255u;
        if (cdst->GetDesc().Width < static_cast<uint64_t>(pitch) * h) { return; }
        g_col_bb = bb;   // ComPtr AddRef
        g_col_w = w; g_col_h = h; g_col_fmt = static_cast<uint32_t>(bd.Format);
        g_col_pending = true;
        // ★ 2026-12-26：只同步 format；width/height 属于 ring 布局（ensure_slots 写），
        //   这里不再原地改写（上面已保证本帧 bb 尺寸 == 布局 colour 尺寸）。
        g_c->streams[xm::kStreamHudless].format = static_cast<uint32_t>(bd.Format);
        g_pcol_slot = slot;
        g_pcol_seq  = g_seq;
        g_pcol_valid = true;
        return;
    }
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
        // ★ 2026-12-25（Win+Tab 花屏根因）：colour-only 必须与 full 帧用同一种线格式！
        //   MGPU_COLOUR_PACKED=1 + DMA=1 时 consumer 固定 decode_colour_packed；原来这里
        //   仍用 fr_encode_colour_direct（非 packed 固定 stride）→ consumer 按 packed 解析
        //   SDR/菜单 quiet / Win+Tab 的 1X 帧 ⇒ 花屏。这里对齐走 packed（本地 staging +
        //   整槽 copy；仅 quiet/Win+Tab 等 1X 帧用）。
        if (mgpu::fg::fr_colour_packed_ready(g_dev)) {
            const uint64_t slot_bytes = cdst->GetDesc().Width;
            const uint64_t tn = mgpu::fg::FrCodecGpu::tiles(w, h);
            uint64_t need = 16ull + tn * 8ull +
                            tn * static_cast<uint64_t>(mgpu::fg::FrCodecGpu::kSlotWords) * 4ull;
            if (need < slot_bytes) { need = slot_bytes; }
            ID3D12Resource* stg = colour_only_packed_stage(g_dev, s, need);
            ID3D12Resource* z = mgpu::fg::xm::tx::detail::packed_zero16();
            ok_w = (stg != nullptr && z != nullptr) &&
                   mgpu::fg::fr_encode_colour_packed(cl, g_dev, bb.Get(),
                       static_cast<uint32_t>(D3D12_RESOURCE_STATE_PRESENT), stg, w, h, z, nullptr);
            if (ok_w) {
                mgpu::fg::fr_tilelen_tick_colour(cl, g_dev);
                bar(stg, D3D12_RESOURCE_STATE_COMMON, D3D12_RESOURCE_STATE_COPY_SOURCE);
                bar(cdst, D3D12_RESOURCE_STATE_COMMON, D3D12_RESOURCE_STATE_COPY_DEST);
                cl->CopyBufferRegion(cdst, 0, stg, 0, slot_bytes);
                bar(cdst, D3D12_RESOURCE_STATE_COPY_DEST, D3D12_RESOURCE_STATE_COMMON);
                bar(stg, D3D12_RESOURCE_STATE_COPY_SOURCE, D3D12_RESOURCE_STATE_COMMON);
            }
        } else {
            // 未开 packed 的组合：consumer 也用非 packed decode，两端一致。
            ok_w = mgpu::fg::fr_colour_ready(g_dev) &&
                   mgpu::fg::fr_encode_colour_direct(cl, g_dev, bb.Get(),
                       static_cast<uint32_t>(D3D12_RESOURCE_STATE_PRESENT), cdst, w, h);
            if (ok_w) { mgpu::fg::fr_tilelen_tick_colour(cl, g_dev); }
        }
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
    // ★ 2026-12-22：post-present 颜色后置也复用“挂起颜色列表”机制（MV/DP 正常提交，
    //   颜色列表等真实 Present 返回后再执行；raw stream 也能走）。
    const bool post_col = mgpu::fg::xm::tx::colour_post_present_enabled();
    if (fg_on_frame && g_copy_mode == 1 && (g_pkt_enable || post_col)) {
        g_pkt_pending = true; g_pkt_pmr_s = s;
    } else {
        ID3D12CommandList* ls[1] = { cl };
        queue->ExecuteCommandLists(1, ls);
        ++g_pmr.fv;
        (void)queue->Signal(g_pmr.fence, g_pmr.fv);
        g_pmr.slotFv[s] = g_pmr.fv;
    }
    // 元数据：格式（尺寸属于 ring 布局，由 ensure_slots 写；这里不再原地改写尺寸）
    g_c->streams[xm::kStreamHudless].format = static_cast<uint32_t>(bd.Format);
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
    fm.epoch     = g_epoch;
    fm.flags     = xm::kFrameColourOnly;
    if (fg_data_invalid) {
        fm.flags |= xm::kFrameDataInvalid;
        fm.flags = xm::frame_data_reason_set(fm.flags, di_reason);
    }
    fm.pres_key  = g_seq;
    fm.published = pval;
    g_c->frames[slot] = fm;
    g_c->frames_published = g_seq;
    MemoryBarrier();
    (void)queue->Signal(g_slot[slot].fence.Get(), pval);
    g_last_pub_ms = static_cast<uint64_t>(GetTickCount64());
    // 注：fg_governor 住在 fakerFG（同一个进程），fakerFG 每次 Evaluate/tag 已调用
    //   fg_governor_fg_evidence()；producer DLL 不链接 fg_governor_win.cpp。因此数据
    //   无效帧（game FG 仍 ON）期间证据仍由 fakerFG 持续刷新，不会触发
    //   EvStreamPause/teardown（同 sid、同 worker）。
    // ★ 2026-12-23（FG 态开关 consumer）：持续 colour-only（>150ms 没有完整 FG 发布）
    //   = 游戏已脱离 FG 态（菜单/FG off，即使 SetOptions 没发信号）→ 广播 fg_enabled=0，
    //   consumer 据此关闭自己，supervisor 等 FG 恢复（on_record 写回 1）再拉起全新进程。
    //   150ms 去抖：单帧缺 record（credit/quiet 边界）产生的孤立 colour-only 不会误报。
    {
        const uint64_t nowms = static_cast<uint64_t>(GetTickCount64());
        const uint64_t full_ms = g_last_full_pub_ms;
        if (!fg_data_invalid &&
            g_sync != nullptr && g_sync->fg_valid == mgpu::kDfFgFlagValid &&
            g_sync->fg_enabled != 0u &&
            (full_ms == 0ull || nowms > full_ms + 150ull)) {
            g_sync->fg_enabled = 0u;
            ++g_sync->fg_epoch;
            MemoryBarrier();
        }
    }
    ++g_m.pub;
    ++g_seq;
    s_last_us = now_us;
}
}  // namespace

void MGPU_PRODUCER_CALL api_present_marker(void* queue_raw, void* swapchain_raw) {
    if (queue_raw == nullptr || swapchain_raw == nullptr) { return; }
    xm_p::TxLockGuard s_tx_lock;
    // ★ 2026-12-23（切档崩溃修复）：present 钩子也会解引用 g_c/g_slot（stream 颜色），
    //   与 api_present 同护栏，re-layout 等它退出后再拆旧槽。
    xm_p::TxInflightGuard s_inflight_guard;
    // ★ 2026-12-22：新一帧 Present 钩子入口先兜底刷掉上一帧未执行的 post 颜色（正常已由
    //   MgpuProducerPostPresent 在真实 Present 返回后执行）。
    (void)mgpu::fg::xm::tx::colour_post_flush();
    if (InterlockedCompareExchange(&g_resize_pause_n, 0, 0) > 0) { return; }   // resize pause (see MgpuProducerOnSwapchainResize)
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
    // ★ 2026-12-23（打开菜单"卡一下"修复）：quiet 窗口原本把 Present 钩子整段挡掉，
    //   stream 模式于是 300/600ms 没有任何 publication → 消费端 presenter 卡在 take() 冻住。
    //   现在：quiet 期仍允许 stream 的 **colour-only** publication（只读 swapchain 后缓冲，
    //   不碰 MV/DP/DLSS 资源；record/api_present 仍被 quiet 跳过），菜单/过渡按 1X 持续出画。
    const bool quiet_now = (static_cast<uint64_t>(GetTickCount64()) < g_fg_quiet_until_ms);
    if (quiet_now) {
        const bool stream_col = mgpu::fg::xm::tx::proto_is_colour_stream();
        if (!stream_col) { return; }
        g_pending.valid = false;   // 强制 stream hook 走 colour-only 分支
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

extern "C" __declspec(dllexport) void MGPU_PRODUCER_CALL MgpuProducerDropSwapchainRefs(void);
extern "C" __declspec(dllexport) void MGPU_PRODUCER_CALL MgpuProducerOnSwapchainResize(void);

// ★ 2026-12-22（stream 颜色后置）：真实 Present 返回后由 fakerFG 的 DXGI 钩子调用
extern "C" __declspec(dllexport) void MGPU_PRODUCER_CALL
MgpuProducerPostPresent(void* /*swapchain*/) {
    (void)mgpu::fg::xm::tx::colour_post_flush();
    MgpuProducerDropSwapchainRefs();   // 2026-12-25: 释放上一帧命令列表对后缓冲的引用（仅已完成的列表）
    // 2026-12-25: never keep the swapchain backbuffer reference past Present (stream-colour
    //   path AddRef's it via g_col_bb) -- a held bb ref makes the game's ResizeBuffers
    //   (Win+Tab / resolution change) fail with DXGI_ERROR_INVALID_CALL.
    mgpu::fg::xm::tx::colour_reset_pending();
}

// 2026-12-25（Win+Tab / 改分辨率 ResizeBuffers 失败根因）：已录制/已提交的命令列表会持有它
//   引用过的资源（stream 颜色拷贝读 swapchain 后缓冲 ⇒ 每个后缓冲被持有多余引用 ⇒
//   DXGI 拒 ResizeBuffers, INVALID_CALL）。在 fakerFG 的 ResizeBuffers detour 里先调这里：
//   等 GPU 侧静一下（短暂 Sleep）再把所有 per-slot 列表 Reset+Close，把引用放掉。
extern "C" __declspec(dllexport) void MGPU_PRODUCER_CALL
MgpuProducerDropSwapchainRefs(void) {
    xm_p::TxLockGuard lk;
    // 2026-12-25: also drop the stream-colour pending capture (g_col_bb holds the current
    //   backbuffer): the XeFG chain's ResizeBuffers reports "Back buffers have outstanding
    //   references" (E_PENDING) if any holder is left at the Win+Tab resize.
    mgpu::fg::xm::tx::colour_reset_pending();
    int nreset = 0, nfail = 0, nbusy = 0;
    if (xm_p::g_alloc[0] == nullptr) { return; }
    auto done = [](ID3D12Fence* f, uint64_t v) -> bool {
        return (f == nullptr) || (v == 0ull) || (f->GetCompletedValue() >= v);
    };
    auto drop = [&](ComPtr<ID3D12CommandAllocator>& al, ComPtr<ID3D12GraphicsCommandList>& lst,
                    ID3D12Fence* f, uint64_t v) {
        if (al == nullptr || lst == nullptr) { return; }
        if (!done(f, v)) { ++nbusy; return; }
        (void)al->Reset();
        if (SUCCEEDED(lst->Reset(al.Get(), nullptr))) {
            (void)lst->Close();
            ++nreset;
        } else {
            ++nfail;
        }
    };
    for (uint32_t i = 0; i < xm_p::kCopyRing; ++i) {
        drop(xm_p::g_alloc[i], xm_p::g_list[i],
             xm_p::g_copy_done.Get(), xm_p::g_copy_slot_val[i]);
        drop(xm_p::g_dp_alloc[i], xm_p::g_dp_list[i],
             xm_p::g_dp_done.Get(), xm_p::g_dp_slot_val[i]);
        drop(xm_p::g_col_alloc[i], xm_p::g_col_list[i],
             xm_p::g_col_done.Get(), xm_p::g_col_slot_val[i]);
        drop(xm_p::g_dma_alloc[i], xm_p::g_dma_list[i],
             xm_p::g_dma_done.Get(), xm_p::g_dma_slot_val[i]);
    }
    if (g_pmr.inited) {
        for (int i = 0; i < 4; ++i) {
            if (g_pmr.alloc[i] == nullptr || g_pmr.list[i] == nullptr) { continue; }
            if (!done(g_pmr.fence, g_pmr.slotFv[i])) { ++nbusy; continue; }
            if (SUCCEEDED(g_pmr.alloc[i]->Reset()) &&
                SUCCEEDED(g_pmr.list[i]->Reset(g_pmr.alloc[i], nullptr))) {
                (void)g_pmr.list[i]->Close();
                ++nreset;
            } else {
                ++nfail;
            }
        }
    }
    static int s_told = 0;
    if (s_told < 3) {
        ++s_told;
        char b[160];
        std::snprintf(b, sizeof(b), "producer: drop swapchain refs -> reset=%d busy=%d fail=%d",
                      nreset, nbusy, nfail);
        dbg(b);
    }
}

// 2026-12-25（lock_frame xefg_after_resize / xefg_pause(10) 同形）：swapchain 真的 ResizeBuffers
//   成功之后由 dxgi hook 调用。作废一切绑定旧后缓冲/旧尺寸的挂起状态（stream 颜色、pending record），
//   并停发布 10 个 Present —— Resize 后链的缓冲都已换新，避免任何在飞/缓存对象指向旧后缓冲。
extern "C" __declspec(dllexport) void MGPU_PRODUCER_CALL MgpuProducerOnSwapchainResize(void) {
    xm_p::TxLockGuard lk;
    mgpu::fg::xm::tx::colour_reset_pending();
    g_pending.valid = false;
    InterlockedExchange(&g_resize_pause_n, 10);
    dbg("producer: swapchain resize -> pending reset + pause 10 presents");
}

// 2026-12-20: 给同进程 shim（dlssg_provider）查询消费者选定的 FG 输入车道 / 插帧模型。
//   0=auto(SL优先) 1=SL tag 2=NGX DLSSG 3=upscaler；模型 0=auto 1=mfg_port 2=keep2x。
//   未握手（无 plan）时返回 0。
extern "C" __declspec(dllexport) uint32_t mgpu_producer_fg_lane(void) {
    return mgpu::fg::xm::tx::plan_ready() ? mgpu::fg::xm::tx::fg_lane() : 0u;
}
extern "C" __declspec(dllexport) uint32_t mgpu_producer_fg_model(void) {
    return mgpu::fg::xm::tx::plan_ready() ? mgpu::fg::xm::tx::fg_model() : 0u;
}

// ★ Step 1（docs/rewrite/70）：reflex 相位 —— 在游戏的 NvAPI_D3D_Sleep 调用点
//   （游戏线程、SimulationStart 前 ~0.7ms；2077 Step 0 实测）做输入网格等待。
//   由 fakerFG 的 reflex_hook_win.cpp 通过 GetProcAddress("MgpuProducerReflexSleep") 调用。
//   · 仅在 MGPU_LIM_WAIT_PHASE=reflex（g_wait_reflex）且会话 engage 时生效；
//   · api_present / publish_frame 在该模式下不再等待/推进 pacer（单 owner）；
//   · 复用 lim_wait_interruptible：df_lim_k/pace 变化时切片重算；节拍 commit 在睡醒时刻。
extern "C" __declspec(dllexport) void MgpuProducerReflexSleep(void) {
    if (!g_wait_reflex || g_sync == nullptr || !g_pace_on || !g_psess_engage) { return; }
    // ★ Step 1b：短释放探针窗口（MGPU_K_CEIL_PROBE）内放开限帧，让原生 Present 间隔被测到
    {
        const uint32_t preq = g_sync->probe.req;
        const uint32_t pack = g_sync->probe.ack;
        if (preq != 0u && preq != pack) {
            g_reflex_wait_us.store(0ull, std::memory_order_relaxed);
            return;
        }
    }
    const uint64_t now = qpc_us_now();
    const uint64_t tr_next_before = g_pacer.next_us();
    auto st = g_pacer.before_present(now, *g_sync);
    // ★ 2026-12-23（P1/P1.1 进 reflex 路径）：wake→publish 偏移 EMA，target 直接锁定 wake 时刻。
    {
        static double s_off_ema = 0.0;
        if (g_last_pub_us != 0ull && g_last_wake_us != 0ull && g_last_pub_us >= g_last_wake_us) {
            const double off = static_cast<double>(g_last_pub_us - g_last_wake_us);
            if (off >= 0.0 && off <= 15000.0) {
                s_off_ema = (s_off_ema <= 0.0) ? off : (s_off_ema * 0.9 + off * 0.1);
            }
        }
        const uint64_t extra = (s_off_ema > 0.0) ? static_cast<uint64_t>(s_off_ema + 0.5) : 0ull;
        lim_phase_apply(st, now, g_pacer.tick_us(), g_sync, extra, "reflex");
    }
    ++g_lim_calls;
    ++g_m.lim_calls;
    g_m.lim_lk = g_pacer.last_lk();
    if (st.engage) { ++g_m.lim_engage; } else { ++g_lim_engoff; }
    const bool waiting = (st.wait && st.wait_until_us > now);
    const uint64_t wait_req = waiting ? (st.wait_until_us - now) : 0ull;
    uint64_t wait_act = 0ull;
    uint64_t after = now;
    if (waiting) {
        const uint64_t w0 = qpc_us_now();
        (void)lim_wait_interruptible(g_pacer, *g_sync, st, now);
        wait_act = qpc_us_now() - w0;
        g_m.lim_wait_sum += wait_act;
        if (wait_act > g_m.lim_wait_max) { g_m.lim_wait_max = wait_act; }
        ++g_m.lim_waits;
        after = qpc_us_now();
    }
    // ★ Step 1b：给 publish_frame 的 WorkSampler 用（否则 wait_p50≈0 → ceiling Ftail 塌成 target/k）
    g_reflex_wait_us.store(wait_act, std::memory_order_relaxed);
    {
        static uint64_t s_rms = 0ull;
        const uint64_t ms = static_cast<uint64_t>(GetTickCount64());
        if (ms - s_rms >= 1000ull) {
            s_rms = ms;
            char pb[256];
            std::snprintf(pb, sizeof(pb),
                "[phase-dbgR] now=%llu after=%llu tgt=%llu wait=%llu wake_prev=%llu pub_prev=%llu tick=%llu",
                static_cast<unsigned long long>(now),
                static_cast<unsigned long long>(after),
                static_cast<unsigned long long>(st.wait_until_us),
                static_cast<unsigned long long>(wait_act),
                static_cast<unsigned long long>(g_last_wake_us),
                static_cast<unsigned long long>(g_last_pub_us),
                static_cast<unsigned long long>(g_pacer.tick_us()));
            dbg(pb);
        }
    }
    g_last_wake_us = after;   // P1.1：wake 时刻（publish 在 api_present 里写 g_last_pub_us）
    const uint64_t tr_next_after = g_pacer.next_us();
    g_pacer.after_present(after);
    prod_trace_lim(now, after, g_sync->df_lim_k, g_sync->pace.k, g_pacer.tick_us(),
                   tr_next_before, tr_next_after, wait_req, wait_act, g_pacer.resets(),
                   0ull, st.engage);
}
#endif  // _WIN32

// ============================================================================
//  传输协议（生产者侧）的布局重建回调。
//  由 xm_tx_apply_win.cpp 的 poll() 在消费者请求新协议后调用：
//    作废当前槽布局，下一次 on_record 会按新的 lane/pct/slots 走 start_slot_init。
//  注意：这里只"作废"，不重建（重建必须在游戏线程的 on_record 里做）。
// ============================================================================
namespace mgpu::fg::xm::tx {
// ★ 2026-12-27（切 DLSS 档位 GPU 崩溃修复）：等 g_pmr（colour-only / marker 环）最近提交完成。
//   该路径在游戏队列上执行、信号 g_pmr.fence；旧 re-layout 只等 g_copy/dp/col/dma，漏了它，
//   导致拆旧 g_slot/g_heap 时游戏队列上仍有命令引用旧共享槽 → GPU page fault/device hung。
void wait_present_marker(uint32_t timeout_ms) {
    if (!g_pmr.inited || g_pmr.fence == nullptr || g_pmr.fv == 0ull) { return; }
    if (g_pmr.fence->GetCompletedValue() >= g_pmr.fv) { return; }
    HANDLE ev = CreateEventW(nullptr, FALSE, FALSE, nullptr);
    if (ev == nullptr) { return; }
    (void)g_pmr.fence->SetEventOnCompletion(g_pmr.fv, ev);
    const DWORD wr = WaitForSingleObject(ev, timeout_ms);
    if (wr != WAIT_OBJECT_0) {
        dbg("slots: re-layout wait present-marker fence TIMEOUT");
    }
    CloseHandle(ev);
}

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

// ★ 2026-12-22（stream 颜色统一机制）：默认 ON（stream + FG-on 时颜色与 MV/DP/UI 同一
//   g_list/g_copyq 提交）；MGPU_COLOUR_UNIFIED=0 才回退旧的 post-present 专用队列机制。
bool colour_unified_enabled() {
    if (!plan_ready() || !proto_is_colour_stream()) { return false; }
    static const bool on = [] {
        const char* e = std::getenv("MGPU_COLOUR_UNIFIED");
        return !(e != nullptr && e[0] == '0');
    }();
    return on;
}

bool colour_unified_record(ID3D12GraphicsCommandList* list, uint32_t slot) {
    if (!g_col_pending || g_col_bb == nullptr) { return false; }
    ColourRecordIn in{};
    in.cl = list;
    in.slot = slot;
    in.bb = g_col_bb.Get();
    in.bb_state = static_cast<uint32_t>(D3D12_RESOURCE_STATE_PRESENT);
    in.w = g_col_w;
    in.h = g_col_h;
    in.fmt = static_cast<DXGI_FORMAT>(g_col_fmt);
    const bool ok = colour_tx_record(in);
    g_col_pending = false;
    g_col_bb.Reset();
    return ok;
}

}  // namespace mgpu::fg::xm::tx

// ★ 2026-12-23（76 epoch 握手）：producer 侧 epoch 同步 / 发布门控 / layout-ready 标记。
namespace xm_p {

static uint32_t g_epoch_plan_pid = 0u;   // 当前布局/epoch 对应的 worker plan req pid

void producer_epoch_mark_layout_ready() {
    const bool changed = (g_producer_ready_epoch != g_epoch);
    g_producer_ready_epoch = g_epoch;
    // 只在尚无归属时记录：若 poll 先按新 worker 的 plan 建好布局、epoch_sync 稍后才看到新 epoch，
    //   这里保留旧 epoch 的 pid，供 epoch_sync 识别“布局已属于新 worker”并直接采纳。
    if (g_epoch_plan_pid == 0u) {
        g_epoch_plan_pid = static_cast<uint32_t>(mgpu::fg::xm::tx::g_plan_req >> 32);
    }
    if (g_c != nullptr) {
        g_c->epoch = g_epoch;
        g_c->worker_epoch = g_worker_epoch_req;
        g_c->producer_ready_epoch = g_epoch;
        MemoryBarrier();
    }
    mgpu::fg::FgLink* L = mgpu::fg::fg_link_open();
    if (mgpu::fg::fg_link_valid(L)) {
        L->producer_ready_epoch = g_epoch;
        MemoryBarrier();
    }
    if (changed) {
        char b[96];
        std::snprintf(b, sizeof(b), "xm: producer_ready_epoch=%u (layout ready)", g_epoch);
        dbg(b);
    }
}

// ★ 2026-12-24（epoch 采纳）：平面布局已按新 worker 的 plan 重建（或正在异步建槽）时，
//   只重置 per-epoch 计数/挂起状态，不拆布局。与正常 epoch_new 分支的归零项保持一致。
static void producer_reset_state(bool keep_seq);
void producer_reset_epoch_counters() { producer_reset_state(false); }
static void producer_reset_state(bool keep_seq) {
    g_acc.reset();
    g_credit.reset();
    g_credit_seen_consumed = 0ull;
    g_credit_drop_frame = false;
    g_credit_gated_seq = 0ull;
    g_work.reset();
    g_ft = mgpu::fg::FrameTimes{};
    g_prev_end_us = 0ull;
    g_pdt_max_us = 0ull;
    g_last_pub_us = 0ull;
    g_last_wake_us = 0ull;
    g_last_pub_ms = 0ull;
    g_last_full_pub_ms = 0ull;
    g_last_cap_ms = 0ull;
    data_validity_reset();   // ★ 2026-12-27（FG 数据有效性）：per-epoch 状态复位

    g_pacer = mgpu::fg::ProducerPacer{};
    if (!keep_seq) {
        g_seq = 1ull;
        g_pub_seq = 0ull;
        for (int i = 0; i < N; ++i) { g_fv[i] = 0ull; }
    }
    g_pending.valid = false;
    g_pending.mv = nullptr; g_pending.dp = nullptr;
    g_pending.bb = nullptr; g_pending.dh = nullptr;
    g_rec_slot_valid = false;
    g_patch_on_title = false;
    g_patch_pending = false;
    g_cmd_open_pending = false;
    g_meta = xm::XmFrameShared{};
    mgpu::fg::xm::tx::colour_reset_pending();
    InterlockedExchange(&g_render_enc_ready, 0);
}

bool producer_epoch_sync() {
    pstage("es_in");
    mgpu::fg::FgLink* L = mgpu::fg::fg_link_open();
    pstage("es_link");
    const bool lok = mgpu::fg::fg_link_valid(L);
    g_epoch_link_ok = lok;
    uint32_t we = 0u;
    if (lok) {
        we = L->worker_epoch;
        if (we == 0u && g_worker_epoch_req != 0u) {
            // worker 退出（supervisor 清理了 worker_epoch）：回到无 epoch 的兼容门控
            g_worker_epoch_req = 0u;
            g_epoch = 0u;
            g_producer_ready_epoch = 0u;
            // ★ 2026-12-24（会话模型）：会话关闭 → 清理状态并安排资源 teardown（等旧 GPU 工作静默 2s）。
            //   producer 常驻游戏进程；下一个 consumer 是全新进程，会带新 plan 触发按需重建。
            g_layout_reset_pending = true;
            g_layout_reset_session = 0ull;
            // ★ 85 §18：GPU 静默基准用“完整 FG 发布”时刻（colour-only 保活不算）
            g_layout_reset_gpu_ms = (g_layout_reset_gpu_ms > g_last_full_pub_ms)
                                        ? g_layout_reset_gpu_ms : g_last_full_pub_ms;
            // ★ 2026-12-23（关闭/重启清理）：worker 消失 → 清挂起的录制/颜色状态，
            //   避免 FG on 后、新 worker HELLO 前在 coarse 门控下把上一 epoch 的残留发出去。
            g_pending.valid = false;
            g_pending.mv = nullptr; g_pending.dp = nullptr;
            g_pending.bb = nullptr; g_pending.dh = nullptr;
            g_pcol_valid = false;
            mgpu::fg::xm::tx::colour_reset_pending();
            if (g_c != nullptr && g_c->magic == xm::kMagic && g_c->version == xm::kVersion) {
                g_c->epoch = 0u;
                g_c->worker_epoch = 0u;
                g_c->producer_ready_epoch = 0u;
                g_c->worker_ready_epoch = 0u;
            }
        }
    } else if (g_c != nullptr && g_c->magic == xm::kMagic && g_c->version == xm::kVersion &&
               g_c->worker_epoch != 0u) {
        we = g_c->worker_epoch;
    }
    if (we != 0u) { g_worker_epoch_req = we; }
    bool sess_new = false, had_sess = false;
    uint64_t ns = 0ull;
    if (g_c != nullptr && g_c->magic == xm::kMagic && g_c->version == xm::kVersion) {
        ns = g_c->consumer_session;
        if (ns != 0ull && ns != g_seen_session) {
            sess_new = true;
            had_sess = (g_seen_session != 0ull);
        }
    }
    pstage("es_read");
    const bool epoch_new = (g_worker_epoch_req != 0u && g_worker_epoch_req != g_epoch);
    // ★ 2026-12-24（竞态修复）：新 worker 的 plan req 可能先于 FgLink.worker_epoch 被 producer 看到
    //   （poll 已经按新 plan 建好布局，随后 epoch_sync 才看到新 epoch/session）。此时不能把刚建好的
    //   布局当作旧 epoch 拆掉（plan_req 未变，poll 不会再重建 → epoch 永不 READY）。
    //   若当前 live layout 正是由“当前 worker 的 plan req”建出来的（plan req pid == FgLink.worker_pid
    //   或新 session pid），直接把 epoch/session 采纳进现有布局即可。
    {
        // ★ 2026-12-26（85 §17）：热备提升（同几何、同 plan）：新 worker 的 attach 刚写 consumer_session 时，
        //   pending layout reset 会先把 present 路径早退（tx::poll 还没跑）→ tx::g_plan_req 仍是旧 worker 的 pid，
        //   原判据匹配不到 → 白等 2s GPU 静默 + 再 relayout（还被 colour-only 刷新 g_last_pub_ms 拖到 10s+）。
        //   这里改用 DfSync 里**新 worker 刚写的** tp_plan_req 做 req_pid，并且只在 plan 内容 == 当前 live
        //   plan 时按 session pid 采纳（不同 plan 仍走 pending→teardown→relayout 的旧路径）。
        const uint64_t live_req = (g_sync != nullptr) ? g_sync->tp_plan_req
                                                      : mgpu::fg::xm::tx::g_plan_req;
        const uint32_t tx_pid = static_cast<uint32_t>(mgpu::fg::xm::tx::g_plan_req >> 32);
        const bool live_plan_same = (live_req != 0ull) && mgpu::fg::xm::tx::plan_ready() &&
            (g_sync->tp_plan_crc == mgpu::fg::xm::tx::g_plan.crc) &&
            (g_sync->tp_plan_version == mgpu::fg::xm::tx::g_plan.version) &&
            (g_sync->tp_plan_count == mgpu::fg::xm::tx::g_plan.count);
        const uint32_t req_pid = static_cast<uint32_t>(live_req >> 32);
        const uint32_t wp = (lok && L != nullptr) ? L->worker_pid : 0u;
        const uint32_t ns_pid = static_cast<uint32_t>(ns >> 32);
        const bool building = (InterlockedCompareExchange(&g_init_pending, 0, 0) != 0);
        const bool slots_ready = (InterlockedCompareExchange(&g_slots_state, 0, 0) == 2);
        const bool layout_live = (g_epoch != 0u && g_producer_ready_epoch == g_epoch) || slots_ready;
        // tx 已按新 worker 的 plan 重建过布局（poll 在 es 之前跑过）
        const bool plan_from_new_worker = (g_epoch_plan_pid != 0u && tx_pid != 0u && tx_pid != g_epoch_plan_pid);
        // 新 worker 的 plan req（DfSync 实时值）与其 session pid 一致 且 plan 内容 == live plan → 可直接采纳
        const bool adopt_same_plan = (ns_pid != 0u && req_pid == ns_pid && live_plan_same) ||
                                     (wp != 0u && req_pid == wp && live_plan_same);
        // ★ 2026-12-27：同布局采纳（adopt）**默认关闭** —— 复现台视觉证实：采纳（保持 producer 槽布局/
        //   共享资源跨 worker 重启复用）虽快（~300ms），但新 worker 恢复后插值帧持续水平撕裂
        //   （首插值正常、其后均撕裂；完整 teardown+relayout 则正常）。改为默认真 relayout：
        //   quiet 门已降到 250ms，恢复 present_ready ≈1.26s（阈值 1.5s 内）。将来修好采纳再 `MGPU_TX_ADOPT=1` 打开。
        static const bool s_adopt_on = [] {
            const char* e = std::getenv("MGPU_TX_ADOPT");
            return (e == nullptr) || (e[0] != '0');
        }();
        const bool layout_matches_worker = s_adopt_on && (layout_live || building) && req_pid != 0u &&
            (adopt_same_plan || plan_from_new_worker);
        if (layout_matches_worker && (epoch_new || sess_new)) {
            g_epoch_plan_pid = req_pid;
            // ★ 2026-12-26（85 §17）：热备提升且**同 plan/布局原样**（adopt_same_plan）→ 走“同会话连续”路径：
            //   不 reset ctl.frames/frames_published、不重置 g_seq/g_fv（槽 fence 水位）。否则新 worker 在
            //   attach 的 ring.init 已把读取水位定在旧值（~250），producer 把 frames_published 归零后要再发
            //   ~250 帧才越过旧水位 ⇒ 首帧被拖 8s（ev_worker_kill 实测）。只清“待发布帧”状态。
            // ★ A/B 旋钮：MGPU_TX_KEEP_RING=0 强制旧路径（pending→teardown→relayout，不走同会话连续）。
            static const bool s_keep_ring_on = [] {
                const char* e = std::getenv("MGPU_TX_KEEP_RING");
                return (e == nullptr) || (e[0] != '0');
            }();
            const bool keep_ring = s_keep_ring_on && adopt_same_plan && layout_live && !building;
            if (epoch_new) { g_epoch = g_worker_epoch_req; }
            if (sess_new) {
                if (!keep_ring) {
                    g_seen_session = ns;
                    if (g_c != nullptr) {
                        if (!building) { mgpu::fg::xm::reset_for_session(*g_c, ns); }
                        else { g_c->consumer_session = ns; }
                    }
                }
            }
            if (keep_ring) {
                // ★ 同会话连续（修撕裂）：保留 g_seq/g_pub_seq/g_fv（槽 fence 水位单调，旧 worker 的
                //   fence 值不会被回退），但**清 ctl 的 frames/consumed/frames_published**（reset_for_session）——
                //   否则 ctl 里残留旧会话的 slot 条目/ACK 水位，新消费端读取时会撞旧槽/被旧 ACK 骗过，
                //   插值帧出现水平撕裂。新帧 frame_key 仍从 g_seq 继续（> 消费端 attach 时的 last_），
                //   所以不会回到'等 250 帧/8s'的老问题。其余会话级状态全部复位。
                if (g_c != nullptr) { mgpu::fg::xm::reset_for_session(*g_c, ns); }
                g_seen_session = ns;
                producer_reset_state(/*keep_seq=*/true);
                // 实验旋钮（2026-12-27）：adopt 时重建槽共享 fence（保留槽纹理/映射），并清零 g_fv；
                //   需配合 consumer MGPU_ATTACH_REINIT=1（采纳后重开一次 ring 以打开新 fence 句柄）。
                static const bool s_recreate_fences = [] {
                    const char* e = std::getenv("MGPU_TX_RECREATE_FENCES");
                    return (e == nullptr) || (e[0] != '0');
                }();
                if (s_recreate_fences && g_dev != nullptr && g_c != nullptr) {
                    xm_streams::async_dma_drain();
                    ID3D12Device* d1r = nullptr;
                    if (SUCCEEDED(g_dev->QueryInterface(IID_PPV_ARGS(&d1r))) && d1r != nullptr) {
                        bool fok = true;
                        for (int si = 0; si < N; ++si) {
                            Microsoft::WRL::ComPtr<ID3D12Fence> nf;
                            HANDLE nh = nullptr;
                            if (FAILED(g_dev->CreateFence(0, D3D12_FENCE_FLAG_SHARED | D3D12_FENCE_FLAG_SHARED_CROSS_ADAPTER, IID_PPV_ARGS(&nf))) ||
                                FAILED(d1r->CreateSharedHandle(nf.Get(), nullptr, GENERIC_ALL, nullptr, &nh))) { fok = false; break; }
                            if (g_slot[si].fe_h != nullptr) { CloseHandle(g_slot[si].fe_h); }
                            g_slot[si].fe_h = nh;
                            g_slot[si].fence = nf;
                            g_fv[si] = 0ull;
                            g_c->fence_forward[si] = static_cast<uint64_t>(reinterpret_cast<uintptr_t>(nh));
                        }
                        d1r->Release();
                        dbg(fok ? "xm: adopt recreated slot fences (experiment)" : "xm: adopt fence recreate FAILED");
                    }
                }
                dbg("xm: adopt same layout: keep seq, reset ctl frames, recreate slot fences");
            } else {
                producer_reset_epoch_counters();
            }
            if (layout_live) {
                const bool ready_changed = (g_producer_ready_epoch != g_epoch);
                g_producer_ready_epoch = g_epoch;
                if (g_c != nullptr) {
                    g_c->epoch = g_epoch;
                    g_c->worker_epoch = g_worker_epoch_req;
                    g_c->producer_ready_epoch = g_epoch;
                    if (sess_new) { g_c->consumer_session = ns; }
                }
                if (lok && L != nullptr) { L->producer_ready_epoch = g_epoch; MemoryBarrier(); }
                if (ready_changed) {
                    char b[96];
                    std::snprintf(b, sizeof(b), "xm: producer_ready_epoch=%u (layout ready)", g_epoch);
                    dbg(b);
                }
            } else {
                // 异步建槽进行中：保留 init 流程，ready 时 mark_layout_ready 会写入新 epoch。
                g_producer_ready_epoch = 0u;
                if (lok && L != nullptr) { L->producer_ready_epoch = 0u; MemoryBarrier(); }
                if (g_c != nullptr) {
                    g_c->epoch = g_epoch;
                    g_c->worker_epoch = g_worker_epoch_req;
                }
            }
            g_layout_reset_pending = false;
            g_layout_reset_gpu_ms = 0ull;
            dbg("xm: worker epoch/session adopted into live/building layout (plan already applied)");
            return false;
        }
    }
    // ★ 2026-12-24（P1-6 follow-up）：同一 worker 在布局建立后才把 session token 写进新控制块
    //   （plan_req 高 32 位与 session 高 32 位都是 worker pid）。这不是"新 consumer"，不能因此再
    //   reset/拆布局（否则刚 ready 的 layout 被拆且 plan_req 未变→poll 不再重建 → 永不 ACTIVE）。
    if (sess_new && !epoch_new) {
        const uint32_t ns_pid = static_cast<uint32_t>(ns >> 32);
        const uint32_t req_pid = static_cast<uint32_t>(mgpu::fg::xm::tx::g_plan_req >> 32);
        const bool same_worker = (ns_pid != 0u && req_pid != 0u && ns_pid == req_pid);
        const bool layout_live = (g_epoch != 0u && g_producer_ready_epoch == g_epoch) ||
                                 (InterlockedCompareExchange(&g_init_pending, 0, 0) != 0) ||
                                 g_layout_reset_pending;
        if (same_worker && layout_live) {
            g_seen_session = ns;
            if (g_layout_reset_pending) { g_layout_reset_session = ns; }
            if (g_c != nullptr) { g_c->consumer_session = ns; }
            MemoryBarrier();
            return false;
        }
    }
    if (!epoch_new && !sess_new) {
        // 兼容：plan 可能晚于 epoch 到达；布局仍是旧 epoch 的（ready 未标记）→ 需要时重建一次。
        if (g_epoch != 0u && mgpu::fg::xm::tx::plan_ready() &&
            g_producer_ready_epoch != g_epoch &&
            InterlockedCompareExchange(&g_slots_state, 0, 0) == 2) {
            mgpu::fg::xm::tx::on_relayout_request();
        }
        return false;
    }
    if (epoch_new) { g_epoch = g_worker_epoch_req; }
    g_producer_ready_epoch = 0u;
    g_epoch_plan_pid = 0u;
    if (lok) { L->producer_ready_epoch = 0u; MemoryBarrier(); }
    pstage("es_before_sess");
    if (sess_new) {
        g_seen_session = ns;
        if (g_c != nullptr) { mgpu::fg::xm::reset_for_session(*g_c, ns); }
    }
    pstage("es_after_sess");
    // per-session / per-epoch 统计/挂起状态全部归零（与全新启动一致）
    const uint64_t prev_pub_ms = g_last_full_pub_ms;   // ★ 85 §18：旧会话最后一次**完整 FG**发布时刻（colour-only 不计）
    g_acc.reset();
    g_credit.reset();
    g_credit_seen_consumed = 0ull;
    g_credit_drop_frame = false;
    g_credit_gated_seq = 0ull;
    g_work.reset();
    g_ft = mgpu::fg::FrameTimes{};
    g_prev_end_us = 0ull;
    g_pdt_max_us = 0ull;
    g_last_pub_us = 0ull;
    g_last_wake_us = 0ull;
    g_last_pub_ms = 0ull;
    g_last_full_pub_ms = 0ull;
    g_last_cap_ms = 0ull;
    g_pacer = mgpu::fg::ProducerPacer{};
    g_seq = 1ull;
    g_pub_seq = 0ull;
    for (int i = 0; i < N; ++i) { g_fv[i] = 0ull; }
    g_pending.valid = false;
    g_pending.mv = nullptr; g_pending.dp = nullptr;
    g_pending.bb = nullptr; g_pending.dh = nullptr;
    g_rec_slot_valid = false;
    g_patch_on_title = false;
    g_patch_pending = false;
    g_cmd_open_pending = false;
    g_meta = xm::XmFrameShared{};
    pstage("es_before_colreset");
    mgpu::fg::xm::tx::colour_reset_pending();
    pstage("es_after_colreset");
    // ★ 2026-12-24（会话模型）：pending layout reset 必须等旧会话最后一次 GPU 发布 +2s 才释放
    //   旧资源（跨卡 GPU 在飞释放会 device removed）；记录在 g_layout_reset_gpu_ms。
    if (prev_pub_ms > g_layout_reset_gpu_ms) { g_layout_reset_gpu_ms = prev_pub_ms; }
    // ★ 2026-12-24（P1-6 双 relayout）：这里不再立即 relayout（旧 plan 会先建一次、新 plan
    //   apply 再建一次）。改为标记 pending reset：在 epoch_sync 之后的 apply_pending 拆旧布局，
    //   随后 tx::poll 应用新 plan（req 带新 worker pid，必然不同）时统一 relayout 一次。
    g_layout_reset_pending = true;
    g_layout_reset_session = (ns != 0ull) ? ns : g_seen_session;
    InterlockedExchange(&g_render_enc_ready, 0);   // ★ 新会话/epoch：旧 producer 成本样本作废
    (void)had_sess;
    pstage("es_out");
    return true;
}

// ★ 2026-12-24（P1-6）：拆旧布局（等 init 线程空闲，避免与异步 init 撞 UAF）。保留新 session/epoch。
bool producer_apply_pending_layout_reset() {
    if (!g_layout_reset_pending) { return false; }
    if (InterlockedCompareExchange(&g_init_pending, 0, 0) != 0) { return false; }
    // ★ 2026-12-26（85 §18）：拆旧资源前的 GPU 静默门改看**完整 FG 发布**（`g_last_full_pub_ms`）——
    //   原 2s 门看任意发布，而 colour-only 1X 保活每帧刷新 `g_last_pub_ms` ⇒ 只要 1X 颜色还在发，
    //   pending 永不释放（切档/重启 worker 恢复被拖 8–10s）。默认静默 250ms（≈7 帧，足够 producer
    //   队列里最后一批完整发布落地），`MGPU_TX_RESET_QUIET_MS` 可调；另要求距最后一次任意发布
    //   ≥25ms（跨过一帧 colour-only 在飞拷贝）再拆旧映射。
    // ★ 2026-12-27：GPU 静默改为**读 producer 自己的 slot 发布 fence 是否全部完成**（精确、通常 ≤1 帧），
    //   固定 2000ms 只作兜底超时（MGPU_TX_RESET_QUIET_MS）。之前 250ms 固定门在 long_off 会话切换时
    //   仍可能撞上在飞跨卡拷贝 → producer 崩溃；2s 固定门又拖慢恢复。
    static const uint64_t s_reset_quiet_ms = [] {
        const char* e = std::getenv("MGPU_TX_RESET_QUIET_MS");
        const int v = (e != nullptr && e[0] != '\0') ? std::atoi(e) : 2000;
        return (v < 0) ? 0ull : static_cast<uint64_t>(v);
    }();
    bool gpu_done = true;
    for (int si = 0; si < N; ++si) {
        if (g_slot[si].fence != nullptr && g_fv[si] != 0ull &&
            g_slot[si].fence->GetCompletedValue() < g_fv[si]) {
            gpu_done = false;
            break;
        }
    }
    const uint64_t gpu_ms = (g_layout_reset_gpu_ms > g_last_full_pub_ms)
                                ? g_layout_reset_gpu_ms : g_last_full_pub_ms;
    const uint64_t nowms = static_cast<uint64_t>(GetTickCount64());
    if (!gpu_done && gpu_ms != 0ull && nowms < gpu_ms + s_reset_quiet_ms) { return false; }
    if (g_pending.valid) { g_pending.valid = false; }
    g_layout_reset_pending = false;
    pstage("es_before_relayout_reset");
    mgpu::fg::xm::tx::reset_session_layout();
    if (g_layout_reset_session != 0ull) { g_seen_session = g_layout_reset_session; }
    g_layout_reset_gpu_ms = 0ull;
    g_last_pub_ms = 0ull;   // 新会话从干净状态开始
    g_last_full_pub_ms = 0ull;
    data_validity_reset();  // ★ 2026-12-27（FG 数据有效性）：换会话/布局清 data-invalid marker
    pstage("es_after_relayout_reset");
    return true;
}

bool producer_publish_allowed() {
    mgpu::fg::FgLink* L = mgpu::fg::fg_link_open();
    if (!mgpu::fg::fg_link_valid(L)) { return true; }   // 旧/无 FgLink：完全兼容旧路径
    // ★ 只有 FgGovernor（fakerFG 新版本）在场才做门控：game_pid==0 = 旧 fakerFG / 采集数据集 /
    //   单独 producer 测试 → 完全按旧行为（否则采集/旧路径会被默认 game_fg=0 卡死）。
    if (L->game_pid == 0u) { return true; }
    // ★ 2026-12-25（84 §17.5 / §21.3）：事件总线权威 —— bus 开启时只认 pub_mode：
    //   Full(2) 才允许发 full；不再依赖 FgLink 的 epoch/game_fg 字段（bus 模式 S/W 不写它们）。
    if (L->bus_on != 0u) { return (L->bus_pub_mode == 2u); }
    // 粗门控：游戏 1X（menu/loading）或用户关闭 → 不录制/不发布（旧路径也用）
    if (L->game_fg == 0u || L->user_enabled == 0u) { return false; }
    // ★ 2026-12-23（启动次序/状态残留）：FgGovernor 已请求新 epoch（req_epoch=E）但 worker 还没
    //   HELLO/布局就绪（g_epoch!=E）→ 一律不发布（挡住 FG on 后、新 worker 连接前的窗口，
    //   避免在 coarse 门控下带上一 epoch 的残留状态发帧）。
    if (L->req_epoch != 0u && L->req_epoch != g_epoch) { return false; }
    if (g_worker_epoch_req == 0u || g_epoch == 0u) {
        // ★ 2026-12-24（P1-12）：FgGovernor 在场（game_pid!=0）且 game_fg/user 已过粗门控时，
        //   没有 worker epoch 握手说明 worker 尚未 HELLO/尚未拉起（或刚退出）→ 不再回退许可发布，
        //   避免 FG on 后到新 worker 就绪前带上一 epoch 残留状态发帧。
        //   （capture-only / 旧 fakerFG 在上面的 game_pid==0 / 无 FgLink 分支已 return true。）
        return false;
    }
    if (L->active_epoch != g_epoch) { return false; }
    if (g_producer_ready_epoch != g_epoch) { return false; }
    if (L->worker_ready_epoch != g_epoch) { return false; }
    if (g_c != nullptr && g_c->magic == xm::kMagic && g_c->version == xm::kVersion) {
        if (g_c->worker_epoch != g_epoch || g_c->worker_ready_epoch != g_epoch) { return false; }
    }
    return true;
}

// ★ 2026-12-25（84 §17.5）：colour-only 门（1X 保活 / Suspended）。
//   bus 开启：bus_pub_mode>=1（ColourOnly/Full）即允许（不要求 v1 game_fg，也不要求 active_epoch）；
//   否则沿用旧逻辑（= producer_publish_allowed，菜单/FG-off 的老路径）。
bool producer_colour_only_allowed() {
    mgpu::fg::FgLink* L = mgpu::fg::fg_link_open();
    if (!mgpu::fg::fg_link_valid(L)) { return true; }
    if (L->game_pid == 0u) { return true; }
    if (L->bus_on != 0u) {
        if (L->bus_pub_mode == 0u) { return false; }   // bus 已开但无会话（Idle/准备中）
        return true;                                    // 1=ColourOnly / 2=Full
    }
    return producer_publish_allowed();
}

bool producer_check_new_consumer_session() { return producer_epoch_sync(); }
}  // namespace xm_p

namespace mgpu::fg::xm::tx {

// ★ 2026-12-23（re-layout 安全）：拆旧槽/映射前把挂起的颜色/打包状态全部作废。
//   这些状态引用的是旧 swapchain 后缓冲 / 旧槽布局；不清掉的话重排后第一帧可能
//   拿着旧 bb 或旧 pmr 列表去写新槽（尺寸/状态不匹配）。
void colour_reset_pending() {
    g_pcol_valid = false;
    g_pcol_seq   = 0ull;
    g_pcol_slot  = 0u;
    g_col_pending = false;
    g_col_bb.Reset();
    g_pkt_pending = false;
    g_pkt_pmr_s = -1;
    g_pkt_taken_s = -1;
    g_post_col = PostColourJob{};
}

// ★ 2026-12-22（stream 颜色后置）：环境开关
bool colour_post_present_enabled() {
    if (!plan_ready() || !proto_is_colour_stream()) { return false; }
    if (colour_unified_enabled()) { return false; }   // 统一机制优先
    static const bool on = [] {
        const char* e = std::getenv("MGPU_COLOUR_POST_PRESENT");
        return (e != nullptr) && (e[0] == '1');
    }();
    return on;
}

void colour_post_pending_set(ID3D12GraphicsCommandList* col, ID3D12CommandQueue* q,
                             ID3D12Fence* slot_f, uint64_t published_val,
                             ID3D12Fence* wait_f, uint64_t wait_val) {
    if (col == nullptr || q == nullptr) { return; }
    g_post_col.valid = true;
    g_post_col.col = col;
    g_post_col.q = q;
    g_post_col.slot_f = slot_f;
    g_post_col.pub = published_val;
    g_post_col.pmr_s = g_pkt_taken_s;
    g_post_col.wait_f = wait_f;
    g_post_col.wait_val = wait_val;
    static int s_told = 0;
    if (s_told < 3) {
        ++s_told;
        dbg("colour: post-present armed (colour list deferred until after Present)");
    }
}

bool colour_post_flush() {
    xm_p::TxLockGuard s_tx_lock;
    if (!g_post_col.valid) { return true; }
    PostColourJob p = g_post_col;
    g_post_col = PostColourJob{};
    if (p.col == nullptr || p.q == nullptr) { return false; }
    // ★ 2026-12-22（并行化）：先提交颜色列表（可与 copy 队列上的 MV/DP 编码并发），
    //   再用 GPU 侧 Wait 等 MV/DP 完成 → 最后 signal 槽 fence。顺序为
    //   Execute(colour) → Signal(pmr) → Wait(MVDP done) → Signal(slot_fence)。
    ID3D12CommandList* ls[1] = { p.col };
    p.q->ExecuteCommandLists(1, ls);
    // 释放 pmr 环槽（与正常 packet_release_colour 相同，但用 pending 记录的槽号）
    if (p.pmr_s >= 0 && p.pmr_s < 4) {
        ++g_pmr.fv;
        (void)p.q->Signal(g_pmr.fence, g_pmr.fv);
        g_pmr.slotFv[p.pmr_s] = g_pmr.fv;
        if (g_pkt_taken_s == p.pmr_s) { g_pkt_taken_s = -1; }
    }
    // 非 packet 路径 MV/DP 在 copy/dma 队列上完成；颜色列表已先提交，两者可并发。
    if (p.wait_f != nullptr && p.wait_val != 0ull) {
        (void)p.q->Wait(p.wait_f, p.wait_val);
    }
    // ★ 槽 fence 最后 signal（同队列顺序在颜色列表 + MVDP wait 之后）→ 消费者 acquire 此时才可见该帧
    if (p.slot_f != nullptr && p.pub != 0ull) {
        (void)p.q->Signal(p.slot_f, p.pub);
    }
    static int s_fl = 0;
    if (++s_fl <= 3) {
        dbg("colour: post-present executed after Present (colour list + slot fence)");
    }
    return true;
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
    xm_p::TxLockGuard s_tx_lock;
    // ★ 2026-12-24：释放/mapping/槽之前先等 async DMA worker 所有作业完成
    xm_streams::async_dma_drain();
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
    // ★ 2026-12-23：teardown 后下一个 consumer 是"全新连接"：把会话/挂起颜色状态也归零，
    //   避免新 consumer 的 plan apply 被当成"同 plan 无操作"从而沿用旧布局/旧发布序号。
    g_seen_session = 0ull;
    g_pending.valid = false;
    colour_reset_pending();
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
bool ensure_fr_stage(int st, uint64_t bytes, int ring) { return stage::ensure_fr(st, bytes, ring); }
ID3D12Resource* fr_stage(int st, int ring) {
    return stage::fr(st, ring);
}
bool add_pending_copy(int stream, uint32_t slot, ID3D12Resource* dst,
                      ID3D12Resource* src, uint64_t bytes) {
    if (src == nullptr) { return false; }
    return stage::add_copy(stream, slot, dst, bytes, src);
}
bool add_pending_packed_copy(int stream, uint32_t slot, ID3D12Resource* dst,
                             ID3D12Resource* src, uint64_t hdr_bytes,
                             ID3D12Resource* hdr_rb, uint64_t max_bytes) {
    if (src == nullptr) { return false; }
    return stage::add_packed_copy(stream, slot, dst, src, hdr_bytes, hdr_rb, max_bytes);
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
ID3D12Resource* packed_hdr_rb(int stream, int ring) {
    // ★ 2026-12-25：加 colour（stream=2），支持 packed colour wire 的 16B header 读回
    static ComPtr<ID3D12Resource> s_rb[3][2];
    if (stream < 0 || stream > 2 || ring < 0 || ring > 1 || g_dev == nullptr) { return nullptr; }
    ComPtr<ID3D12Resource>& slot = s_rb[stream][ring];
    if (slot) { return slot.Get(); }
    D3D12_HEAP_PROPERTIES hp{}; hp.Type = D3D12_HEAP_TYPE_READBACK;
    D3D12_RESOURCE_DESC bd{};
    bd.Dimension = D3D12_RESOURCE_DIMENSION_BUFFER;
    bd.Width = 64ull; bd.Height = 1; bd.DepthOrArraySize = 1; bd.MipLevels = 1;
    bd.Format = DXGI_FORMAT_UNKNOWN; bd.SampleDesc.Count = 1;
    bd.Layout = D3D12_TEXTURE_LAYOUT_ROW_MAJOR;
    if (FAILED(g_dev->CreateCommittedResource(&hp, D3D12_HEAP_FLAG_NONE, &bd,
            D3D12_RESOURCE_STATE_COPY_DEST, nullptr, IID_PPV_ARGS(&slot)))) {
        return nullptr;
    }
    return slot.Get();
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

