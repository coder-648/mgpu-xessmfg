// ============================================================================
//  mgpu_xessmfg / transport / xm_record_win.cpp
//  **记录模块**：游戏的 Record 回调（on_record）—— 抓 P/H、claim 槽、patch 提交。
//  与传输协议无关：具体编码/拷贝在 xm_tx_encode / 各协议策略文件里。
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
#include "mgpu/transport/fg_data_validity.h"   // ★ 2026-12-27（89 §2 / 90）：FG 数据有效性判定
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
#include "mgpu/runtime/perf_stage.h"         // ★ 2026-12-16：perf_stage.csv（P/col_cpu）
#include "mgpu/proto/marker.h"
#include "mgpu/fg/codec_win.h"
#include "mgpu/fg/fr_codec_bridge_win.h"   // fr_codec（MGPU_FR_CODEC）
#include "mgpu/fg/mv_upscale_win.h"   // §27.17 降尺寸传输用的联合重采样（任意 in/out 尺寸）
#include "mgpu/fg/shader_cso.h"   // 构建期 CSO（颜色/UI/marker）
#include "xm_tx_internal.h"       // 传输协议（消费者协商 -> lane/pct/slots）
#include "xm_tx_diag.h"           // 基础设施：日志 + 源纹理诊断
#include "xm_tx_stage.h"          // staging 池（fr/raw 暂存 + 待提交拷贝）
#include "xm_producer_state.h"      // 共享状态模块（设备/槽/队列/会话/指标）
#include "xm_tx_encode.h"
#include "xm_tx_layout.h"
#include "xm_prod_util.h"

using namespace mgpu::fg;
using xm_tx::dbg;
namespace stage = xm_tx::stage;
using namespace xm_p;
using namespace xm_layout;
using namespace xm_util;
using namespace xm_enc;
using Microsoft::WRL::ComPtr;

namespace xm_rec {

// patch 几何 = **输出/面板尺寸**（13 §13.8）。
// ★ 2026-12-20（DLSS 质量/平衡档 patch 尺寸每帧抖动 → 反复重排槽）：
//   DLSS 上采样档位下，游戏在部分 record 里把 BACKBUFFER 资源换成了渲染分辨率
//   （2560x1440 / 2227x1253），另一些 record 仍是输出分辨率（3840x2160）⇒ 之前
//   先取 bb->GetDesc() 作 patch 几何 ⇒ patch 尺寸在 4K↔2K 之间来回跳 ⇒
//   `patch_changed` 每帧触发 re-layout（真机 226 次 size CHANGE，FG 彻底不可用）。
//   输出尺寸 f->output_w/h 是稳定的（provider 按颜色/输出资源填），优先用它；
//   bb 描述仅作兜底。
void patch_dims_from_frame(const MgpuFgFrame* f, uint32_t rw, uint32_t rh,
                           uint32_t* out_w, uint32_t* out_h) {
    uint32_t pw = (f->output_w >= 64u) ? f->output_w : 0u;
    uint32_t ph = (f->output_h >= 64u) ? f->output_h : 0u;
    if (pw < 64u || ph < 64u) {
        if (auto* bb = static_cast<ID3D12Resource*>(f->stream[MGPU_FG_STREAM_BACKBUFFER].resource)) {
            const D3D12_RESOURCE_DESC d = bb->GetDesc();
            pw = static_cast<uint32_t>(d.Width);
            ph = d.Height;
        }
    }
    if (pw < 64u || ph < 64u) { pw = rw; ph = rh; }
    if (out_w != nullptr) { *out_w = pw; }
    if (out_h != nullptr) { *out_h = ph; }
}

bool record_patch_on_title_list(ID3D12GraphicsCommandList* cl, uint32_t slot) {
    if (cl == nullptr || g_c == nullptr || g_dev == nullptr) { return false; }
    if (g_c->streams[xm::kStreamUi].slots == 0u || g_c->streams[xm::kStreamUi].codec == 0u) { return false; }
    {
        const char* e8 = std::getenv("MGPU_UI8");
        const bool ui8 = (e8 != nullptr && e8[0] == '1');
        if (!(ui8 && g_pending.ui != nullptr) && (g_pending.bb == nullptr || g_pending.dh == nullptr)) {
            return false;
        }
    }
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
    // ★★ 2026-12-28：游戏给了 UI（RGBA8，SL kBufferTypeUIColorAndAlpha）→ 直接把它编进 UI 槽
    //   （XeFG uiMode=2 BACKBUFFER_UITEXTURE 用）；没有 UI 时回退老的 P-vs-H patch 合成。
    {
        const char* e8 = std::getenv("MGPU_UI8");
        const bool ui8 = (e8 != nullptr && e8[0] == '1');
        if (ui8 && g_pending.ui != nullptr &&
            (mgpu::fg::xm::tx::impl_is_fr(xm::kStreamUi) ||
             mgpu::fg::xm::tx::impl_is_fr_direct(xm::kStreamUi))) {
            // ★ 2026-12-28（并行化实验）：不在这里（游戏自己的 list）编码 —— 会拖长游戏帧。
            //   只登记待编码，真正的 encode 在 g_col_q 的 colour list 上做（等 g_frame_fence 后与渲染并行）。
            (void)dst; (void)cl;
            g_ui8_pending = true;
            g_ui8_slot = uslot;
            return true;
        }
    }
    bar(g_pending.bb, g_pending.bbs, D3D12_RESOURCE_STATE_NON_PIXEL_SHADER_RESOURCE);
    bar(g_pending.dh, g_pending.dhs, D3D12_RESOURCE_STATE_NON_PIXEL_SHADER_RESOURCE);
    const bool synth_ok = synth_patch(cl, g_pending.bb, g_pending.dh, nullptr,
                                      g_pending.pw, g_pending.ph);
    bool ok = false;
    if (synth_ok) {
        // ★ 2026-12-14（B：UI 支撑域 sparse）：UI impl=fr/fr_direct 时走 R10 + UI_ALPHA_SPARSE 直写共享槽
        ok = (mgpu::fg::xm::tx::impl_is_fr(xm::kStreamUi) ||
              mgpu::fg::xm::tx::impl_is_fr_direct(xm::kStreamUi))
            ? mgpu::fg::fr_encode_ui_direct(cl, g_dev, g_ui_local.Get(),
                                            D3D12_RESOURCE_STATE_COMMON,
                                            dst, g_pending.pw, g_pending.ph)
            : encode_patch_into_slot(cl, dst, uslot, g_pending.pw, g_pending.ph, false);
        if (ok) { mgpu::fg::fr_tilelen_tick_ui(cl, g_dev); }
    }
    bar(g_pending.bb, D3D12_RESOURCE_STATE_NON_PIXEL_SHADER_RESOURCE, g_pending.bbs);
    bar(g_pending.dh, D3D12_RESOURCE_STATE_NON_PIXEL_SHADER_RESOURCE, g_pending.dhs);
    return ok;
}

void MGPU_FG_CALL on_record(const MgpuFgFrame* f, void* /*user*/) {
    if (f == nullptr) { return; }
    // ★ 2026-12-23（re-layout UAF 根治）：与 re-layout 拆映射/槽互斥（可重入）。
    TxLockGuard s_tx_lock;
    // ★ 2026-12-23（切档崩溃修复）：与 api_present/present 钩子同护栏（会读写 g_c/g_slot；
    //   re-layout 触发的 init 线程等所有在飞 record/present 退出后才拆旧槽/映射）。
    TxInflightGuard s_inflight_guard;
    if (static_cast<uint64_t>(GetTickCount64()) < g_fg_quiet_until_ms) {
        g_pending.valid = false;
        ++g_dbg_e_state;
        return;
    }
    // ★ 2026-12-23（FG 态开关 consumer 架构）：
    //   · gate=0（游戏 SetOptions(eOff)/菜单）时本帧不做记录（避免菜单期间产出 FG 数据）；
    //     连续 30 次 Evaluate 仍称 gate=0 ⇒ 该标题的 SetOptions 信号陈旧，改以记录为准；
    //   · 能走到 record 本身就是"FG 正在跑"的证据 → 把 DfSync.fg_enabled 置 1 并广播
    //     （消费者不在/已关闭时也写，supervisor 据此重新拉起 consumer）。
    {
        static uint32_t s_gate0_n = 0;
        const LONG gf = InterlockedCompareExchange(&g_game_fg, 0, 0);
        // 2026-12-25 (Wuchang): SetOptions(eOff/eOn) flaps every few hundred ms; keep the FG
        //   gate open for a grace window after it was last on so records are not dropped.
        const uint64_t nowg = static_cast<uint64_t>(GetTickCount64());
        static uint64_t s_last_on_ms = 0ull;
        if (gf != 0) { s_last_on_ms = nowg; }
        const bool gate_grace = (s_last_on_ms != 0ull) && (nowg <= s_last_on_ms + 1500ull);
        if (gf == 0 && gate_grace) { InterlockedExchange(&g_game_fg, 1); }
        if (gf == 0 && !gate_grace) {
            if (++s_gate0_n < 30u) {
                g_pending.valid = false;
                ++g_dbg_e_state;
                return;
            }
            s_gate0_n = 0;
            InterlockedExchange(&g_game_fg, 1);
            dbg("fg gate: record x30 while gate=0 -> switch to FG on");
        } else {
            s_gate0_n = 0;
        }
        if (g_sync != nullptr && g_sync->fg_valid == mgpu::kDfFgFlagValid &&
            g_sync->fg_enabled == 0u) {
            g_sync->fg_enabled = 1u;
            ++g_sync->fg_epoch;
            MemoryBarrier();
        }
    }
    // ★ 2026-12-23（consumer 重启 → producer 重置）：新 consumer session（菜单关闭重开 consumer、
    //   切档重启）→ 清 per-session 状态并在"非首次连接"时强制 re-layout（新 mapping/g_seq=1）。
    //   必须在读取 g_slots_state 之前调用：on_relayout_request 把 state 置 0，下面走
    //   `st == 0 -> start_slot_init(rw,rh,...)` 用本帧正确渲染尺寸重建。
    if (xm_p::producer_epoch_sync()) {
        dbg("xm: new worker epoch / session -> per-epoch reset (defer layout reset)");
    }
    (void)xm_p::producer_apply_pending_layout_reset();   // ★ 2026-12-24 P1-6：先拆旧布局，poll 只重建一次
    if (xm_p::producer_layout_reset_pending()) {         // 旧会话资源尚未安全拆完 → 本帧不记录/poll
        g_pending.valid = false;
        ++g_dbg_e_state;
        return;
    }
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
    if (mv == nullptr || dp == nullptr) {
        ++g_dbg_e_mv;
        g_pending.valid = false;
        // ★ 2026-12-27（FG 数据有效性）：game FG 仍 ON 但本帧缺 MV/DP → 标 data-invalid
        //   （本帧不发 full record，present hook 发 colour-only 1X 保活，会话/worker 不动）。
        if (InterlockedCompareExchange(&g_game_fg, 0, 0) > 0) {
            (void)data_note_invalid((mv == nullptr) ? mgpu::fg::data::kMvMissing
                                                    : mgpu::fg::data::kDepthMissing);
        }
        return;
    }
    if (g_dev == nullptr) {
        Microsoft::WRL::ComPtr<ID3D12Device> dv;
        if (SUCCEEDED(mv->GetDevice(IID_PPV_ARGS(&dv))) && dv) {
            g_dev = dv.Detach();
            stage::bind_device(g_dev);
            char b[64]; std::snprintf(b, sizeof(b), "dev: from MV (not f->device)"); dbg(b);
        } else if (f->device != nullptr) {
            g_dev = static_cast<ID3D12Device*>(f->device);
            stage::bind_device(g_dev);
            dbg("dev: from f->device");
        }
    }
    if (g_dev == nullptr) { ++g_dbg_e_dev; return; }
    const D3D12_RESOURCE_DESC md = mv->GetDesc();
    const D3D12_RESOURCE_DESC dd = dp->GetDesc();
    if (md.Width != dd.Width || md.Height != dd.Height) {
        ++g_dbg_e_size;
        g_pending.valid = false;
        if (InterlockedCompareExchange(&g_game_fg, 0, 0) > 0) {
            (void)data_note_invalid(mgpu::fg::data::kDimMismatch);
        }
        return;
    }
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
            // ★ 2026-12-27：打清楚到底是 MV 还是 depth 的格式不被 canonical codec 接受
            //   （RT/Path Tracing/Ray Reconstruction 下 CP2077 会换格式；见 doc 95）。
            char fb[192];
            std::snprintf(fb, sizeof(fb),
                          "record: unsupported source format mv=%ux%u fmt=%u depth=%ux%u fmt=%u (need 32bpp)",
                          static_cast<unsigned>(md.Width), static_cast<unsigned>(md.Height),
                          static_cast<unsigned>(md.Format),
                          static_cast<unsigned>(dd.Width), static_cast<unsigned>(dd.Height),
                          static_cast<unsigned>(dd.Format));
            dbg(fb);
            declare_unsupported(xm::kXmUnsupportedCodecFmt);
            g_pending.valid = false;
            return;
        }
        // 之前因格式不支持置过 unsupported；格式恢复后清除，避免 control block 长期残留。
        if (g_c != nullptr && g_c->unsupported != 0u) {
            g_c->unsupported = 0u;
            g_c->unsupported_reason = 0u;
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
    // ★ 2026-12-20：只有 UI patch 流真的分配了槽（patch 参与传输/布局）时，patch 尺寸
    //   变化才需要重排；当前 plan 的 ui slots=0（patch 未启用）⇒ patch 尺寸抖动
    //   （DLSS 档位下 bb/hudless 尺寸交替）不应触发 re-layout。即使启用，几何也已按
    //   f->output_w/h 归一（见 patch_dims_from_frame），不会再随渲染档位抖动。
    const bool ui_patch_used = mgpu::fg::xm::tx::plan_ready() &&
        mgpu::fg::xm::tx::spec(mgpu::fg::xm::kStreamUi).slots != 0u &&
        !mgpu::fg::xm::stream_off(mgpu::fg::xm::tx::spec(mgpu::fg::xm::kStreamUi));
    // ★ 2026-12-26（切换窗口「叠加帧」顺序修正）：输出(swapchain/面板)尺寸变化 ⇒ **立即**重排 ring。
    //   原来 output 尺寸变化只有在 ui_patch_used=true 时才计入 patch_changed；stream 颜色 + UI off
    //   （MGPU_OWN_UI_MODE=1 的常见组合）时缩小会被误判为「仅渲染档位缩小」→ 走 15 帧候选窗口；
    //   窗口内 colour hook 会把新尺寸 colour 塞进旧代 ring（消费端 sink 还是旧尺寸 → 2K 叠 4K）。
    //   输出尺寸变了就是游戏 swapchain 真换了尺寸，没有歧义 → 不等候选窗口。
    const bool out_changed = (pw != g_patch_w || ph != g_patch_h);
    const bool patch_changed  = ui_patch_used && out_changed;
    // ★ 2026-12-19（动态尺寸）：缩小到新渲染分辨率（DLSS 质量/平衡档：2560x1440 /
    //   2227x1253）也要重排槽。但 CP2077 在 DLAA 下可能偶尔插播其它 NGX 特征的小尺寸
    //   记录（其它 NGX feature），所以"仅变小"需要连续 N 帧同尺寸才认定是真实档位切换；
    //   同尺寸的正常记录会清零候选计数。输出/patch 尺寸变化或变大则立即重排。
    static uint32_t s_cand_w = 0u, s_cand_h = 0u, s_cand_n = 0u;
    if (st == 2 && (render_changed || patch_changed || out_changed)) {
        const bool fmt_same = (md.Format == g_hmvf);
        const bool shrink_only = render_changed && fmt_same &&
                                 rw <= g_slw && rh <= g_slh && !patch_changed && !out_changed;
        if (shrink_only) {
            if (rw == s_cand_w && rh == s_cand_h) {
                if (s_cand_n < 1000u) { ++s_cand_n; }
            } else {
                s_cand_w = rw; s_cand_h = rh; s_cand_n = 1u;
            }
            constexpr uint32_t kSmallNeed = 15u;
            if (s_cand_n < kSmallNeed) {
                static uint32_t small_log = 0u;
                ++small_log;
                if (small_log <= 5u || (small_log % 500u) == 0u) {
                    char b[192];
                    std::snprintf(b, sizeof(b),
                                  "record: size candidate %ux%u (slots at %ux%u) n=%u/%u",
                                  rw, rh, g_slw, g_slh, s_cand_n, kSmallNeed);
                    dbg(b);
                }
                // 不能清 g_pending：同一帧可能已收到 4K 那份记录；但也不能发布本帧
                //（尺寸与槽不符）。持续处于其它模式时清掉过期状态（历史崩溃防护）。
                const uint64_t now_ms = static_cast<uint64_t>(GetTickCount64());
                if (g_last_pub_ms == 0ull || now_ms > g_last_pub_ms + 100ull) {
                    g_pending.valid = false;
                    g_pending.bb = nullptr;
                    g_pending.dh = nullptr;
                    g_rec_slot_valid = false;
                    g_patch_on_title = false;
                    g_patch_pending = false;
                    g_cmd_open_pending = false;
                }
                return;
            }
        }
        s_cand_w = s_cand_h = 0u; s_cand_n = 0u;
        static uint32_t relayout_n = 0;
        char b[256];
        std::snprintf(b, sizeof(b),
                      "record: size CHANGE %ux%u -> %ux%u (fmt %u->%u) patch %ux%u->%ux%u;"
                      " re-layout slots #%u (consumer reopens via anchor)",
                      g_slw, g_slh, rw, rh, (unsigned)g_hmvf, (unsigned)md.Format,
                      g_patch_w, g_patch_h, pw, ph, ++relayout_n);
        dbg(b);
        g_pending.valid = false;
        g_pending.bb = nullptr;
        g_pending.dh = nullptr;
        g_rec_slot_valid = false;
        g_patch_on_title = false;
        g_patch_pending = false;
        g_cmd_open_pending = false;
        // 异步按新尺寸重建槽/映射；期间停发记录（consumer 会回 1X）。
        if (InterlockedCompareExchange(&g_init_pending, 1, 0) == 0) {
            InterlockedExchange(&g_slots_state, 0);
            start_slot_init(rw, rh, md.Format, DXGI_FORMAT_R32_TYPELESS, pw, ph);
        }
        return;
    }
    // 正常同尺寸记录：清零缩小候选（防其它 NGX 特征插播累积）。
    s_cand_w = s_cand_h = 0u; s_cand_n = 0u;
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
    // ★ 2026-12-23（76）：epoch 门控 —— worker 未 READY / 非 active epoch / 游戏 1X 时只建布局、
    //   不录制拷贝（避免旧 epoch/未握手时写槽、发帧）。
    if (!xm_p::producer_publish_allowed()) {
        g_pending.valid = false;
        return;
    }
    g_pending.valid = true; g_pending.mv = mv; g_pending.dp = dp;
    g_pending.w = static_cast<uint32_t>(md.Width); g_pending.h = static_cast<uint32_t>(md.Height);
    g_pending.mvf = md.Format; g_pending.df = dd.Format;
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
    // ★ 2026-12-28：记录游戏给的 UI（UIColorAndAlpha）—— 后续给 XeFG uiMode=2 用；这里先计数/日志
    g_pending.ui = static_cast<ID3D12Resource*>(f->stream[MGPU_FG_STREAM_UI_COLOR].resource);
    if (g_pending.ui != nullptr) {
        const D3D12_RESOURCE_DESC ud = g_pending.ui->GetDesc();
        g_pending.uif = ud.Format;
        g_pending.uis = to_state(f->stream[MGPU_FG_STREAM_UI_COLOR].state);
        g_pending.uiw = static_cast<uint32_t>(ud.Width);
        g_pending.uih = static_cast<uint32_t>(ud.Height);
        static uint64_t s_ui_n = 0ull, s_ui_last = 0ull;
        ++s_ui_n;
        const uint64_t now_ms = static_cast<uint64_t>(GetTickCount64());
        if (now_ms - s_ui_last >= 1000ull) {
            s_ui_last = now_ms;
            static bool told = false;
            if (!told) {
                told = true;
                char b[192];
                std::snprintf(b, sizeof(b), "ui: game UI stream present (%ux%u fmt=%u) n=%llu/s",
                              g_pending.uiw, g_pending.uih, static_cast<unsigned>(g_pending.uif),
                              static_cast<unsigned long long>(s_ui_n));
                dbg(b);
            }
        }
    }
    if (g_pending.bb != nullptr) {
        const D3D12_RESOURCE_DESC bd = g_pending.bb->GetDesc();
        g_pending.bbf = bd.Format;
        g_pending.bbs = to_state(f->stream[MGPU_FG_STREAM_BACKBUFFER].state);
        // ★ 2026-12-20：P(backbuffer) 必须与 patch 几何（输出尺寸）一致才能做逐像素差；
        //    DLSS 上采样档位下游戏偶尔把 bb 资源换成渲染尺寸（2560x1440/2227x1253）⇒
        //    本帧不做 patch（不影响 MV/DP 传输/FG 主路径）。
        if (static_cast<uint32_t>(bd.Width) != pw || static_cast<uint32_t>(bd.Height) != ph) {
            static uint32_t s_bbmm = 0u;
            if (s_bbmm < 3u) {
                ++s_bbmm;
                char b[192];
                std::snprintf(b, sizeof(b),
                              "patch: backbuffer %ux%u != P %ux%u -> patch off this frame%s",
                              static_cast<unsigned>(bd.Width), static_cast<unsigned>(bd.Height),
                              pw, ph, (s_bbmm == 3u) ? " (further suppressed)" : "");
                dbg(b);
            }
            g_pending.bb = nullptr;
        }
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
            // 2026-12-25 (Wuchang Win+Tab root cause + UI scheme retired):
            //   On Wuchang HUDlessColor IS the swapchain backbuffer (and the SL lane publishes
            //   HUDless as colour -> bb == dh). The old code AddRef'd it into g_last_hudless
            //   and held that reference across frames => DXGI ResizeBuffers (Win+Tab / mode
            //   change) always returned DXGI_ERROR_INVALID_CALL, then Present DEVICE_REMOVED.
            //   UI composition (H' = P/H support-domain patch) is not worth its cost in the
            //   dual-GPU pipeline: default MGPU_UI_OFF=1 (ui slots = 0) and retired here.
            //   Never cache / AddRef HUDless; drop any previous cached reference.
            if (g_last_hudless != nullptr) {
                g_last_hudless->Release();
                g_last_hudless = nullptr;
            }
            g_last_hudless_ms = 0ull;
        }
    } else if (g_last_hudless != nullptr) {
        // no cross-frame reuse of an old H any more (UI scheme retired); release old ref
        g_last_hudless->Release();
        g_last_hudless = nullptr;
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
    // ★ 2026-12-14（B：UI 支撑域）：只要消费者在线（心跳有效）就优先在**游戏自己的 open list**
    //   上录制 synth+encode —— 与游戏对 backbuffer 的状态迁移同队列有序，避免 present 侧异步
    //   读 backbuffer 时状态已变（PRESENT）造成非法 barrier → device removed 0x887A002B。
    const bool title_patch_ok = [] {
        if (g_sync == nullptr || g_sync->hb_consumer_ms == 0ull) { return false; }
        return static_cast<uint64_t>(GetTickCount64()) < g_sync->hb_consumer_ms + 1000ull;
    }();
    if (!g_rec_slot_valid && (g_psess_engage || title_patch_ok) &&
        g_transport == kTransportCodec &&
        g_bisect != 1 && (f->flags & MGPU_FG_FRAME_CMD_OPEN) != 0 &&
        f->cmd_list != nullptr && g_c != nullptr &&
        g_c->streams[xm::kStreamUi].slots != 0u &&
        g_pending.pw != 0u && g_pending.ph != 0u &&
        ((([]{ const char* e = std::getenv("MGPU_UI8"); return e != nullptr && e[0] == '1'; })() &&
          g_pending.ui != nullptr) ||
         (g_pending.bb != nullptr && g_pending.dh != nullptr))) {
        uint32_t slot = 0;
        const uint64_t t_ui0 = qpc_us_now();
        const bool ui_ok = xm::pick_slot(*g_c, g_seq, slot) &&
            record_patch_on_title_list(static_cast<ID3D12GraphicsCommandList*>(f->cmd_list), slot);
        {
            static uint64_t s_sum = 0ull, s_n = 0ull, s_last = 0ull;
            s_sum += qpc_us_now() - t_ui0; ++s_n;
            const uint64_t nowm = GetTickCount64();
            if (nowm - s_last >= 1000ull) {
                s_last = nowm;
                char b[128];
                std::snprintf(b, sizeof(b), "[ui-rec] synth+encode record cpu=%lluus/frame (n=%llu)",
                              static_cast<unsigned long long>(s_n ? s_sum / s_n : 0ull),
                              static_cast<unsigned long long>(s_n));
                dbg(b);
                s_sum = 0ull; s_n = 0ull;
            }
        }
        if (ui_ok) {
            g_rec_slot = slot;
            g_rec_slot_valid = true;
            g_patch_on_title = true;
            // UI 支撑域 synth+encode 在游戏 open list 上记录（与游戏状态迁移同队列有序）。
            static bool told_onframe = false;
            if (!told_onframe) {
                told_onframe = true;
                dbg("ui: support-domain synth+encode recorded on the TITLE list");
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
    // v5 插值 rect：HUDless 流逻辑尺寸（SL tag.extent；dlssg_provider 已把 stream[HUDLESS]
    // 的宽高改成 extent 尺寸）。无 HUDless 资源 → 0，消费端按全屏处理。
    {
        const uint32_t hw = f->stream[MGPU_FG_STREAM_HUDLESS].width;
        const uint32_t hh = f->stream[MGPU_FG_STREAM_HUDLESS].height;
        if (f->stream[MGPU_FG_STREAM_HUDLESS].resource != nullptr && hw >= 8u && hh >= 8u) {
            g_meta.interp_w = hw;
            g_meta.interp_h = hh;
        }
    }
    g_meta.frame_key = f->seq; g_meta.qpc_ms = f->frame_qpc_ms;
    // ★ 2026-12-19：逐流帧号（与 pres_key 同为发布序号域）；必须在 memset 之后写
    g_meta.rec_key_mv = g_seq;
    g_meta.rec_key_dp = g_seq;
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
    {
        // ★ 2026-12-20：mv_scale / render_w / output_w 变化时打印（DLSS 档位切换后两条 lane
        //   可能给出不同的 output/mv_scale —— 用于核对 upscaling 档下归一化是否正确）。
        static float s_msx = -1.0f, s_msy = -1.0f;
        static uint32_t s_rw = 0u, s_rh = 0u, s_ow = 0u, s_oh = 0u;
        static uint64_t s_last_ms = 0ull;
        const uint64_t nowm = GetTickCount64();
        const bool changed = (g_meta.mv_scale_x != s_msx || g_meta.mv_scale_y != s_msy ||
                              f->render_w != s_rw || f->render_h != s_rh ||
                              f->output_w != s_ow || f->output_h != s_oh);
        if (changed && nowm - s_last_ms >= 500ull) {
            s_last_ms = nowm;
            s_msx = g_meta.mv_scale_x; s_msy = g_meta.mv_scale_y;
            s_rw = f->render_w; s_rh = f->render_h; s_ow = f->output_w; s_oh = f->output_h;
            char mb[224];
            std::snprintf(mb, sizeof(mb),
                          "record: meta f->mv=(%.3f,%.3f) render=%ux%u output=%ux%u mv=%ux%u",
                          static_cast<double>(f->mv_scale_x), static_cast<double>(f->mv_scale_y),
                          f->render_w, f->render_h, f->output_w, f->output_h,
                          rw, rh);
            dbg(mb);
        }
    }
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
    if (f->flags & (MGPU_FG_FRAME_HI_RES_MV | MGPU_FG_FRAME_MV_DILATED)) { fl |= xm::kFrameHiResMv; }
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
    // ★ 2026-12-20（切档后“供给源”诊断）：_pad_v4 记录本记录来自哪条 lane
    //   （f->generation: 1=SL tag lane / 2=NGX Evaluate lane）；同一游戏帧（同一 g_seq）
    //   若来自两条 lane 的两次 record，说明两条 lane 的 MV/DP/颜色缓冲都可能在写 g_pending，
    //   最终发布的是最后那一笔 —— 用日志核对谁赢了。
    g_meta._pad_v4 = static_cast<uint32_t>(f->generation);
    {
        static uint64_t s_prev_gseq = 0ull;
        static uint32_t s_prev_lane = 0u;
        static const void* s_prev_mv = nullptr;
        static uint32_t s_n = 0u, s_logged = 0u;
        const uint32_t lane = static_cast<uint32_t>(f->generation);
        if (g_seq == s_prev_gseq) {
            ++s_n;
            if (s_logged < 8u || (s_n % 500u) == 0u) {
                ++s_logged;
                char b2[224];
                std::snprintf(b2, sizeof(b2),
                    "record: same-frame 2nd record g_seq=%llu lane=%u (prev_lane=%u)"
                    " prev_mv=%p new_mv=%p output=%ux%u mv=%ux%u n=%u\n",
                    static_cast<unsigned long long>(g_seq), lane, s_prev_lane,
                    const_cast<void*>(s_prev_mv), static_cast<void*>(mv),
                    f->output_w, f->output_h, rw, rh, s_n);
                dbg(b2);
            }
        }
        s_prev_gseq = g_seq; s_prev_lane = lane; s_prev_mv = static_cast<const void*>(mv);
    }

    // P2-8：相机（SL 代理写进跨 DLL 块）；没有相机就不动记录。
    if (open_camera() && g_cam != nullptr && g_cam->valid != 0u) {
        (void)mgpu::fg::fill_camera_frame(g_meta, *g_cam);
        static int cn = 0;
        if (cn < 3) { ++cn; dbg("camera: filled from sl block"); }
    }
    // ★ v6：Streamline 原始输入快照（未加工 sl::Constants + tag 元数据）随帧元数据下发，
    //   消费端 dump 成 frame.bin.sl_raw 供复现台离线对照（seqlock 读，撕裂则重试）。
    {
        g_meta.sl_raw = mgpu::fg::SlRawSnapshot{};
        if (open_slraw() && g_slraw != nullptr) {
            mgpu::fg::SlRawSnapshot tmp{};
            for (int k = 0; k < 4; ++k) {
                const uint32_t s1 = g_slraw->seq;
                MemoryBarrier();
                std::memcpy(&tmp, g_slraw, sizeof(tmp));
                MemoryBarrier();
                const uint32_t s2 = g_slraw->seq;
                if (s1 == s2 && (s1 & 1u) == 0u) { break; }
            }
            if (tmp.magic == mgpu::fg::kSlRawMagic && tmp.version == mgpu::fg::kSlRawVersion &&
                tmp.valid != 0u) {
                g_meta.sl_raw = tmp;
                static int srn = 0;
                if (srn < 2) {
                    ++srn;
                    char b[192];
                    std::snprintf(b, sizeof(b),
                                  "slraw: valid=0x%X engine=%d tags=0x%X seq=%u structVer=%u",
                                  tmp.valid, tmp.engine, tmp.tag_mask, tmp.seq,
                                  tmp.sl_struct_version);
                    dbg(b);
                }
            }
        }
    }

    // ★ 2026-12-27（docs/rewrite/89 §2 / 90：FG 数据有效性）：
    //   producer 逐帧权威判定（colour/MV/DP 新鲜 + 尺寸/格式 + camera/consts + enc）。
    //   任一不满足 → 本帧不发 full record（g_pending.valid=false），由 present hook 发
    //   kFrameColourOnly | kFrameDataInvalid + reason 的 1X 真帧保活；game FG 仍 ON 时
    //   不触发 EvStreamPause/teardown。总开关（回退）：MGPU_FG_DATA_VALIDATE=0。
    {
        mgpu::fg::data::ProducerFrameFacts vf{};
        vf.seq = f->seq;
        vf.last_seq = g_data_last_tag_seq;
        vf.frame_qpc_ms = f->frame_qpc_ms;
        vf.last_frame_qpc_ms = g_data_last_tag_qpc_ms;
        vf.gseq = g_seq;
        vf.last_gseq = g_data_last_gseq;
        vf.has_last_valid = g_data_have_last_valid;
        vf.mv_present = (mv != nullptr && rw != 0u && rh != 0u);
        vf.dp_present = (dp != nullptr && dd.Width != 0u && dd.Height != 0u);
        vf.mv_suspect = (f->flags & MGPU_FG_FRAME_MV_SUSPECT) != 0u;
        vf.mv_w = rw; vf.mv_h = rh;
        vf.dp_w = static_cast<uint32_t>(dd.Width);
        vf.dp_h = static_cast<uint32_t>(dd.Height);
        vf.decl_mv_w = f->stream[MGPU_FG_STREAM_MV].width;
        vf.decl_mv_h = f->stream[MGPU_FG_STREAM_MV].height;
        // SL tag.extent 可与资源 desc 合法不同（proxy 把 render_w 设为 tag.extent）：
        // 只有当 render 声明 == 实际 MV 尺寸时才强制 stream[MV] 声明尺寸一致。
        vf.enforce_decl_dims =
            (f->render_w == 0u || f->render_w == rw) &&
            (f->render_h == 0u || f->render_h == rh);
        // 相机来源：标题 flags 或 SL 块填充的相机基向量（Wuchang 的 HAS_CAMERA flag
        //   不置位，但 g_cam/sl 块实际给了有效相机 → 不应标成 camera_fallback）。
        const bool cam_basis = (g_meta.camera_right[0] != 0.0f || g_meta.camera_right[1] != 0.0f ||
                                g_meta.camera_right[2] != 0.0f || g_meta.camera_up[0] != 0.0f ||
                                g_meta.camera_up[1] != 0.0f || g_meta.camera_up[2] != 0.0f ||
                                g_meta.camera_fwd[0] != 0.0f || g_meta.camera_fwd[1] != 0.0f ||
                                g_meta.camera_fwd[2] != 0.0f);
        // ★ 2026-12-27：fill_camera_frame() 只把 view_to_clip/投影矩阵写进 g_meta（并置
        //   g_meta.flags 的 HAS_CAMERA/HAS_MATRIX），**不填 camera_right/up/fwd 三轴**。
        //   原判据只看输入 f->flags ⇒ 全帧误标 kFrameCameraFallback；但若把 g_meta 的
        //   HAS_CAMERA 也当三轴有效，则三轴为 0 会被判 camera_invalid（DataHold1X 全程 1X）。
        //   正确做法：三轴相机仍只认输入 flags/cam_basis；g_meta 只贡献“矩阵有效”。
        const uint32_t meta_cam_flags = g_meta.flags & xm::kFrameHasMatrix;
        // ★ 2026-12-27（PBZ 复现台踩到）：harness/标题可能只置 HAS_CAMERA flag 但三轴为 0
        //   （相机信息走矩阵）→ 若按 flag 判定，cam_ok 的三轴非退化检查会失败 ⇒ 全程
        //   camera_invalid ⇒ DataHold1X（复现台无法验插值）。改为三轴实际存在（cam_basis）
        //   才算 has_camera；只有 flag 没三轴时交给 has_matrix（有矩阵仍有效），否则 fallback。
        vf.has_camera = cam_basis;
        vf.has_matrix = ((f->flags & MGPU_FG_FRAME_HAS_MATRIX) != 0u) ||
                        (meta_cam_flags != 0u);
        bool cam_ok = true;
        if (vf.has_camera) {
            const float rx = g_meta.camera_right[0], ry = g_meta.camera_right[1], rz = g_meta.camera_right[2];
            const float ux = g_meta.camera_up[0],    uy = g_meta.camera_up[1],    uz = g_meta.camera_up[2];
            const float fx = g_meta.camera_fwd[0],   fy = g_meta.camera_fwd[1],   fz = g_meta.camera_fwd[2];
            const float px = g_meta.camera_pos[0],   py = g_meta.camera_pos[1],   pz = g_meta.camera_pos[2];
            cam_ok = std::isfinite(rx) && std::isfinite(ry) && std::isfinite(rz) &&
                     std::isfinite(ux) && std::isfinite(uy) && std::isfinite(uz) &&
                     std::isfinite(fx) && std::isfinite(fy) && std::isfinite(fz) &&
                     std::isfinite(px) && std::isfinite(py) && std::isfinite(pz);
            const float r2 = rx * rx + ry * ry + rz * rz;
            const float u2 = ux * ux + uy * uy + uz * uz;
            const float f2 = fx * fx + fy * fy + fz * fz;
            if (!(r2 > 1e-12f) || !(u2 > 1e-12f) || !(f2 > 1e-12f)) { cam_ok = false; }
        }
        if (vf.has_matrix) {
            for (unsigned mi = 0u; mi < 16u && cam_ok; ++mi) {
                if (!std::isfinite(g_meta.view_to_clip[mi])) { cam_ok = false; }
            }
        }
        vf.camera_finite = cam_ok;
        // colour 新鲜度由 api_present 的 stream 硬门单独校验（本帧颜色槽未写入会整帧丢弃）。
        vf.colour_fresh = true;
        vf.enc_ok = true;   // 编码失败由 api_present/submit_streams 侧记 kEncFail
        static const bool s_data_validate = [] {
            const char* e = std::getenv("MGPU_FG_DATA_VALIDATE");
            return !(e != nullptr && e[0] == '0');
        }();
        const auto verdict = mgpu::fg::data::producer_evaluate(vf);
        if (s_data_validate && !verdict.valid) {
            (void)xm_p::data_note_invalid(verdict.reason);
            g_pending.valid = false;
            return;
        }
        if (verdict.camera_fallback) {
            g_meta.flags |= xm::kFrameCameraFallback;
        }
        // 更新「上一次有效帧」追踪（同一发布帧的第二条 lane 不重复计 valid）。
        if (!g_data_have_last_valid || g_seq != g_data_last_gseq) {
            xm_p::data_note_valid();
        }
        g_data_last_tag_seq = f->seq;
        g_data_last_tag_qpc_ms = f->frame_qpc_ms;
        g_data_last_gseq = g_seq;
        g_data_have_last_valid = true;
    }

    // P2-2：marker 盖章（MGPU_MARKER=1；只在 Evaluate 的 open list、格式支持时）。
    // ★ 2026-12-23：stream 颜色协议颜色与 MV/DP 同槽同 fence，配对不用 marker 盖章；
    //   提前跳过整个块，避免每帧做 marker_ready/打印等无效检查（MGPU_MARKER=1 也无收益）。
    if (g_marker_on && g_dev != nullptr && mgpu::fg::xm::tx::colour_tx_allow_marker()) {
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
        const bool cons_alive_mk = (g_sync != nullptr && g_sync->hb_consumer_ms != 0ull &&
            static_cast<uint64_t>(GetTickCount64()) < g_sync->hb_consumer_ms + 1000ull);
        // ★ 2026-12-16（颜色流协议 stream）：颜色与 MV/DP 同槽同 fence，颜色身份
        //   用 frame metadata（g_meta.frame_id 已在上面从 f->seq 写好），**不需要 marker**。
        //   跳过 marker_stamp 可省掉渲染卡每帧一次 marker 写入 + 全资源 barrier。
        if (g_psess_engage && cons_alive_mk && mgpu::fg::xm::tx::plan_ready() &&
            mgpu::fg::xm::tx::colour_tx_allow_marker() &&
            bb != nullptr && f->cmd_list != nullptr && (f->flags & MGPU_FG_FRAME_CMD_OPEN)) {
            const uint32_t st = f->stream[MGPU_FG_STREAM_BACKBUFFER].state;
            const uint32_t state = (st == 0xFFFFFFFFu) ? 0u : st;
            const uint32_t bw = f->stream[MGPU_FG_STREAM_BACKBUFFER].width;
            const uint32_t bh = f->stream[MGPU_FG_STREAM_BACKBUFFER].height;
            const bool stamped = mgpu::fg::marker_stamp(f->cmd_list, bb, bb_fmt, state, g_meta, bw, bh);
            if (stamped) { ++g_dbg_stamp_ok; ++g_m.marker_ok; } else { ++g_dbg_skip_fmt; ++g_m.marker_skip; }
        }
    }

    // ---- ★ 2026-12-19：stream 颜色流**不再**在 record 时从 DLSS-G BACKBUFFER 拷贝 ----
    //   真机实测 BACKBUFFER 流是色彩后处理前的场景线性缓冲（偏蓝、缺 tonemap/后处理）；
    //   颜色改到 **Present 时刻** 从 swapchain 后缓冲取（stream_colour_present_hook），
    //   与 1X/菜单同一来源（最终画面），且每帧只拷一次（原来 record 每帧触发两次）。
    //   WGC 模式本块本来就是 no-op（marker 仍由下面 marker 块处理）。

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

}  // namespace xm_rec
#endif  // _WIN32
