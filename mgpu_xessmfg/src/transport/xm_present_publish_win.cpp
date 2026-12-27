// ============================================================================
//  mgpu_xessmfg / transport / xm_present_publish_win.cpp
//  发布模块实现（接口见 xm_present_publish.h）。
// ============================================================================
#ifdef _WIN32
#define NOMINMAX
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
#include "xm_present_publish.h"
#include "xm_tx_stage.h"
#include "xm_prod_util.h"

using namespace mgpu::fg;
using xm_tx::dbg;
namespace stage = xm_tx::stage;
using namespace xm_p;
using namespace xm_util;
using Microsoft::WRL::ComPtr;

namespace xm_pub {

void metrics_reset_window() {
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
        " wait(slot_sum=%llu slot_max=%llu dma_sum=%llu dma_max=%llu ringw_sum=%llu ringw_max=%llu)"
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
        static_cast<unsigned long long>(g_m.ring_wait_us_sum),
        static_cast<unsigned long long>(g_m.ring_wait_us_max),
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
    // ★ 2026-12-24：发布渲染卡 producer 成本（CPU busy rec+sub + [split] enc sum）
    //   供 consumer auto-k 计算 T_render = gpu_busy_game + cpu_prod + encode_prod。
    if (g_sync != nullptr && InterlockedCompareExchange(&g_render_enc_ready, 0, 0) != 0) {
        auto& rc = g_sync->render;
        rc.valid = mgpu::kDfRenderCostValid;
        rc.qpc_ms = g_render_enc_qpc_ms;   // ★ 用 encode 样本自己的时间戳（无新样本时自然过期）
        rc.frames = g_render_enc_n;
        rc.cpu_avg_us = static_cast<uint32_t>((g_m.rec_us_sum + g_m.submit_us_sum) / n);
        rc.cpu_p95_us = static_cast<uint32_t>(g_m.total_us_max);
        rc.enc_sum_us = g_render_enc_sum_us;
        rc.enc_p90_us = g_render_enc_p90_us;
        rc.enc_wall_us = g_render_enc_wall_us;
        rc.enc_mv_us = g_render_enc_mv_us;
        rc.enc_dp_us = g_render_enc_dp_us;
        rc.enc_col_us = g_render_enc_col_us;
        MemoryBarrier();
        InterlockedIncrement(reinterpret_cast<volatile LONG*>(&rc.gen));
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

bool publish_frame(uint32_t slot, uint64_t published_val,
                   ID3D12CommandQueue* sig_q, ID3D12Fence* sig_f,
                   uint64_t data_fence_val) {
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
        return false;
    }

    // ★ 2026-12-16（配对协议版本化）：生产者按消费者选定的配对协议交互。
    //   v2（WGC-anchor + watermark）：若本帧 seq 超出消费者水位窗口，不发布（跳过这一帧的 publication，消费者侧 miss 会重锚水位；
    //   而 marker/序号仍与颜色同步）。v1 不限发（producer_allow_publish 恒 true）。
    {
        const uint32_t eff_proto = (g_c != nullptr && g_c->pair_proto != 0u)
                                       ? g_c->pair_proto : mgpu::fg::xm::tx::pair_spec().protocol;
        const uint32_t eff_flags = (g_c != nullptr && g_c->pair_proto != 0u)
                                       ? g_c->pair_flags : mgpu::fg::xm::tx::pair_spec().flags;
        const mgpu_pair_proto::IPairProtocol* pp = mgpu_pair_proto::find_protocol(eff_proto);
        if (pp != nullptr && g_c != nullptr) {
            const uint32_t nsl = (g_c->slots != 0u) ? g_c->slots : 1u;
            if (!pp->producer_allow_publish(g_seq, g_c->pair_watermark_key, nsl, eff_flags)) {
                static uint64_t s_gated = 0ull, s_reported = 0ull;
                ++s_gated;
                g_pending.valid = false;
                g_patch_on_title = false;
                g_rec_slot_valid = false;
                g_patch_pending = false;
                // 上进 g_seq：下一帧 marker/publication 序号保持同步（本帧的 publication 被主动丢弃）。
                ++g_seq;
                if (s_gated - s_reported >= 60ull) {
                    s_reported = s_gated;
                    char b2[176];
                    std::snprintf(b2, sizeof(b2),
                                  "present: pair v2 watermark gate -> skip publish (seq=%llu wm=%llu slots=%u gated=%llu)",
                                  static_cast<unsigned long long>(g_seq - 1ull),
                                  static_cast<unsigned long long>(g_c->pair_watermark_key),
                                  nsl, static_cast<unsigned long long>(s_gated));
                    dbg(b2);
                }
                metrics_log_1s(false);
                return false;
            }
        }
    }

    // ⑤ 发布元数据：**先写**（frame_id 在记录时定，qpc_ms 保持 Evaluate 时刻）。
    //    13 §13.8 / 验证版 4725-4727：消费端一旦看到槽 fence 完成，`frames[slot]`
    //    必须已经是这一帧的内容；顺序颠倒会让它读到上一帧的相机/抖动（抖一帧）。
    const uint64_t now_ms = static_cast<uint64_t>(GetTickCount64());
    g_meta.frame_key      = g_seq;
    g_meta.epoch          = g_epoch;        // ★ 2026-12-23（76）：帧所属 epoch（consumer 过滤）
    g_meta.pub_seq        = ++g_pub_seq;
    g_meta.qpc_us         = qpc_us_now();   // 真实微秒时间戳（D/延迟的唯一可信来源）
    g_last_pub_us         = g_meta.qpc_us;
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
    g_meta.data_fence     = data_fence_val;  // ★ V29：DMA/数据就绪值（0 = 同 published）
    g_c->frames[slot]     = g_meta;
    // 2026-12-20 diag: 最终发布的记录来自哪条 lane（_pad_v4；变化时<=1Hz 打印）
    {
        static uint32_t s_pl = 0xFFFFFFFFu;
        static uint64_t s_pt = 0ull;
        const uint32_t lane = g_meta._pad_v4;
        const uint64_t nowp = static_cast<uint64_t>(GetTickCount64());
        if (lane != s_pl && nowp - s_pt >= 1000ull) {
            s_pl = lane; s_pt = nowp;
            char b3[160];
            std::snprintf(b3, sizeof(b3),
                "publish: lane=%u g_seq=%llu frame_key=%llu (last record wins)\n",
                lane, static_cast<unsigned long long>(g_seq),
                static_cast<unsigned long long>(g_meta.frame_key));
            dbg(b3);
        }
    }
    g_last_pub_ms = static_cast<uint64_t>(GetTickCount64());
    g_last_full_pub_ms = g_last_pub_ms;     // ★ 2026-12-23：完整 FG 发布（menus 去抖基准）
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
    // ★ Step 1b（docs/rewrite/70）：reflex 相位下把 D3D_Sleep 处的网格等待计入 WorkSampler 的
    //   wait（补齐 present_us；work/period 不变）→ wait_p50 ≥1ms（wait_high 语义与 pre 一致）→
    //   ceiling 的 auto cap 不再把 tick 当原生供给。否则 Ftail=1000/period=target/k，
    //   降档条件 (k−1)·Ftail ≥ target·1.03 永不成立 ⇒ k 只升不降。
    if (g_wait_reflex) {
        mgpu::fg::FrameTimes ft2 = g_ft;
        const uint64_t rw = g_reflex_wait_us.load(std::memory_order_relaxed);
        if (rw > 0ull) { ft2.present_us += rw; }
        (void)mgpu::fg::frame_times_feed(g_work, ft2);
    } else {
        (void)mgpu::fg::frame_times_feed(g_work, g_ft);   // work = end_work - begin
    }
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
        // ★ Step 1（docs/rewrite/70）：reflex 相位下节拍由 MgpuProducerReflexSleep 推进
        //   （在游戏线程 D3D_Sleep 处 commit）；这里再 commit 会把网格拉回 present 时间并乱序。
        if (!g_wait_reflex) { g_pacer.after_present(end_us); }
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
    return true;
}

}  // namespace xm_pub
#endif  // _WIN32
