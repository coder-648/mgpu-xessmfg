// ============================================================================
//  mgpu_xessmfg / transport / xm_present_streams_win.cpp
//  流提交模块实现（接口见 xm_present_streams.h）。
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
#include "mgpu/fg/h_geom_hook.h"   // 可选挂钩（每模块一份 inline 变量）
#include "mgpu/runtime/producer_runtime.h"   // ProducerPacer（读 DfSync.pace）
#include "mgpu/runtime/pace_view.h"
#include "mgpu/runtime/frame_times.h"
#include "mgpu/runtime/work_sampler.h"
#include "mgpu/runtime/gpu_timer.h"        // 55 §4：编码分段 GPU 时间戳
#include "mgpu/runtime/perf_stage.h"       // 55 §4：perf_stage.csv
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
#include "xm_present_streams.h"
#include "xm_tx_encode.h"
#include "xm_tx_layout.h"
#include "xm_tx_stage.h"
#include "xm_tx_diag.h"
#include "xm_prod_util.h"
#include "xm_present_publish.h"

using namespace mgpu::fg;
using xm_tx::dbg;
using xm_tx::diag_src_block;
namespace stage = xm_tx::stage;
using namespace xm_p;
using namespace xm_util;
using namespace xm_enc;
using namespace xm_layout;
using namespace xm_pub;
using Microsoft::WRL::ComPtr;

namespace xm_streams {

bool submit_streams(void* queue_raw, SubmitCtx& ctx) {
    uint32_t& slot = ctx.slot;
    uint64_t& published_val = ctx.published_val;
    ID3D12CommandQueue*& sig_q = ctx.sig_q;
    ID3D12Fence*& sig_f = ctx.sig_f;
    // ★ 55 §4（Phase 2）：编码/尾段的 GPU 时间（渲染卡，g_copyq DIRECT 队列）。
    //   GpuTimer 的 ring 是 4 帧；collect() 读"两帧前"的结果（此时 GPU 已完成）。
    //   段：[0]=MV 编码（含重采样）、[1]=DP 编码、[2]=H/UI/收尾。
    static mgpu::host::GpuTimer s_gtp;
    static bool s_gtp_init = false;
    if (!s_gtp_init && g_dev != nullptr && g_copyq != nullptr) {
        s_gtp_init = true;
        (void)s_gtp.init(g_dev, g_copyq.Get());
    }
    if (s_gtp.ready) {
        double ms[16]{};
        uint32_t nseg = 0;
        if (s_gtp.collect(ms, &nseg)) {
            mgpu::perf::stage_add("P", "enc_mv", ms[0] * 1000.0);
            if (nseg > 1u) { mgpu::perf::stage_add("P", "enc_dp", ms[1] * 1000.0); }
            if (nseg > 2u) { mgpu::perf::stage_add("P", "enc_tail", ms[2] * 1000.0); }
        }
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
    // 信号推迟到元数据写完之后（13 §13.8：**元数据先写、fence 最后 signal**）
    if (g_copy_mode == 2 && g_cmd_open_pending) {
        auto* gq = static_cast<ID3D12CommandQueue*>(queue_raw);
        if (gq == nullptr) { g_pending.valid = false; return false; }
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
            return false;
        }
        Microsoft::WRL::ComPtr<ID3D12Device> qdev;
        game_q->GetDevice(IID_PPV_ARGS(&qdev));
        if (qdev.Get() != g_dev) {
            static bool warned = false;
            if (!warned) { warned = true; dbg("present: queue device != g_dev -> publish skipped"); }
            g_pending.valid = false;
            return false;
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
                    return false;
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
            return false;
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
        // 55 §4：开始本帧分段计时（t0）
        s_gtp.begin_frame();
        s_gtp.stamp(list);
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
        // ★★ 2026-12-14（resample 假失败）：codec=0 有两种承载——
        //   raw(lane 4) 的槽是 **buffer**，要走 staging+DMA（texture_copy_mv）；
        //   resample(lane 3) 的槽是 **纹理**，数据走 pool/rsp 路径，
        //   这里**不能**调 raw-buffer 拷贝（copy_one 里 proto_is_raw 会拒绝，
        //   每帧白记 2 次 fail_enc）。44s 实测 rs：enc=5106 就是这么来的。
        const bool mv_raw_buf = mgpu::fg::xm::tx::proto_is_raw(mgpu::fg::xm::kStreamMv);
        const bool dp_raw_buf = mgpu::fg::xm::tx::proto_is_raw(mgpu::fg::xm::kStreamDepth);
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
                if (mgpu::fg::xm::tx::impl_is_fr_direct(mgpu::fg::xm::kStreamMv)) {
                    // ★ 2026-12-14：真实 coded 字节 = 1Hz 读回 TileLen 的 Σlen（lock_frame 同款）
                    mgpu::fg::fr_tilelen_tick(list, g_dev, false);
                    const uint64_t cb = mgpu::fg::fr_coded_bytes(g_dev, false);
                    if (cb != 0ull) { g_m.bytes_mv = cb; }
                }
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
        } else if (mv_raw_buf) {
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
        // 55 §4：t1 = MV 段结束（编码/重采样/raw 拷贝 + barrier，均在 list 上）
        s_gtp.stamp(list);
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
                    if (mgpu::fg::xm::tx::impl_is_fr_direct(mgpu::fg::xm::kStreamDepth)) {
                        mgpu::fg::fr_tilelen_tick(list, g_dev, true);
                        const uint64_t cb = mgpu::fg::fr_coded_bytes(g_dev, true);
                        if (cb != 0ull) { g_m.bytes_dp = cb; }
                    }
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
        } else if (dp_raw_buf) {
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
        // 55 §4：t2 = DP 段结束
        s_gtp.stamp(list);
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
                const bool ui_frd = h_codec && mgpu::fg::xm::tx::impl_is_fr_direct(xm::kStreamUi);
                h_ok = record_h_down(list, g_pending.dh, g_pending.dhs, g_h_w, g_h_h) &&
                       (h_codec
                            ? (ui_frd
                                   ? mgpu::fg::fr_encode_ui_direct(list, g_dev, g_ui_local.Get(),
                                                                   D3D12_RESOURCE_STATE_COMMON,
                                                                   g_slot[uslot].ui.Get(), g_h_w, g_h_h)
                                   : encode_patch_into_slot(list, g_slot[uslot].ui.Get(), uslot,
                                                            g_h_w, g_h_h, true))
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
                // ★ B：UI patch sparse —— fr_direct（R10 + UI_ALPHA_SPARSE）直写共享槽
                patch_ok = mgpu::fg::xm::tx::impl_is_fr_direct(xm::kStreamUi)
                    ? mgpu::fg::fr_encode_ui_direct(list, g_dev, g_ui_local.Get(),
                                                    D3D12_RESOURCE_STATE_COMMON,
                                                    g_slot[uslot].ui.Get(),
                                                    g_pending.pw, g_pending.ph)
                    : encode_patch_into_slot(list, g_slot[uslot].ui.Get(),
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
        // 55 §4：t3 = H/UI/收尾段结束；resolve 后由 GpuTimer 两帧后读回
        s_gtp.stamp(list);
        s_gtp.resolve(list);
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
            return false;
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
        // ★★ 2026-12-14（packed wire）：DMA 长度取决于 GPU 算出的 total（word0）。
        //   本帧的 list 已在 g_copyq 执行；等 g_copy_done 后从 16B readback 读 total，
        //   把每条 packed pending copy 的 bytes 设为 hdr + total*4（向上取 512）。
        //   代价：每帧等一次编码完成（~0.3–1ms）。只有 packed 帧才走这里。
        bool packed_abort = false;
        {
            bool has_packed = false;
            for (uint32_t i = 0; i < stage::pending_count(); ++i) {
                if (stage::pending(i).packed != 0u) { has_packed = true; break; }
            }
            if (has_packed) {
                static HANDLE s_pev = nullptr;
                if (s_pev == nullptr) { s_pev = CreateEventW(nullptr, FALSE, FALSE, nullptr); }
                bool done = true;
                if (g_copy_done == nullptr || s_pev == nullptr) {
                    done = false;
                } else if (g_copy_done->GetCompletedValue() < g_copy_done_val) {
                    (void)g_copy_done->SetEventOnCompletion(g_copy_done_val, s_pev);
                    done = (WaitForSingleObject(s_pev, 100u) == WAIT_OBJECT_0);
                }
                if (!done) {
                    packed_abort = true;
                    ++g_m.fail_dma;
                    static int told_p_ab = 0;
                    if (told_p_ab < 3) { ++told_p_ab; dbg("packed: encode wait 100ms timeout -> frame NOT published"); }
                } else {
                    for (uint32_t i = 0; i < stage::pending_count(); ++i) {
                        stage::PendingCopy& pc = stage::pending_mut(i);
                        if (pc.packed == 0u || pc.hdr_rb == nullptr) { continue; }
                        void* mp = nullptr;
                        const D3D12_RANGE rr{ 0, 16 };
                        if (FAILED(pc.hdr_rb->Map(0, &rr, &mp)) || mp == nullptr) {
                            packed_abort = true; continue;
                        }
                        const uint32_t total = *reinterpret_cast<const uint32_t*>(mp);
                        const D3D12_RANGE wnr{ 0, 0 };
                        pc.hdr_rb->Unmap(0, &wnr);
                        // sanity：至少 1 word、至多 64MB/4（4K 单流最坏 ~8.5M words）
                        if (total == 0u || total > (16u << 20)) { packed_abort = true; continue; }
                        uint64_t bytes = pc.hdr_bytes + static_cast<uint64_t>(total) * 4ull;
                        bytes = (bytes + 511ull) & ~511ull;
                        pc.bytes = bytes;
                        // 指标里的"字节"改成**真实 DMA 字节**（BW 才是线上带宽）
                        if (pc.stream == 0) { g_m.bytes_mv = bytes; }
                        else if (pc.stream == 1) { g_m.bytes_dp = bytes; }
                        else if (pc.stream == 2) { g_m.bytes_h = bytes; }
                    }
                }
            }
        }
        // ---- DMA：staging -> 跨卡槽的 bulk copy 交给**拷贝引擎** ----
        //   33MB 的跨卡 CopyBufferRegion 放在 3D 队列上会把 3D 引擎钉住 ~5-8ms；
        //   状态转移已在上面的 DIRECT list 上做完（COPY list 不能 barrier）。
        //   ★ P1：DMA 也按环槽（与 DIRECT 同一个 cs），只等本槽上次提交。
        // ★ dma_abort 提到块外：本次 DMA 若被放弃，后面必须**禁止发布**该槽。
        bool dma_abort = packed_abort;
        if (!packed_abort && stage::pending_count() > 0u && g_dma_enabled && stage::dma_copy() &&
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
    return true;
}

}  // namespace xm_streams
#endif  // _WIN32
