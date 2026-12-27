// ============================================================================
//  mgpu_xessmfg / runtime / host_pipeline_win.cpp
//
//  **输入面**：stage_capture（窗口重采纳 / xm 环 acquire / drain_game / 测试图节拍）
//  + stage_prepare（双槽 allocator / convert / MV 上采样 / HUDless / UI patch）
//  + worker_loop（R3：capture+prepare 在 worker 线程）。
//
//  所有权：prep_alloc/prep_list 只在这里用；alloc/list（呈现侧）一概不碰。
//  交付：只通过 PrepSlot（深度 1 交接）把"准备好的一帧"交给呈现侧。
// ============================================================================
// ★★ 2026-12-12 对齐 lock_frame 的纯逻辑配对核（mgpu_pair::find_exact）
#include "mgpu/transport/pair_core.h"
#include "mgpu/runtime/host_ctx.h"
#include "mgpu/runtime/dataset_dump.h"
#include "mgpu/runtime/colour_source.h"   // ★ 2026-12-16 颜色流协议（stream）
#include "mgpu/runtime/perf_stage.h"   // 55 §4：perf_stage.csv（GPU 分段导出）
#include "mgpu/runtime/pair_rate.h"   // MissGate：miss 按"每个新颜色一次"计
#include "mgpu/fg/fr_codec_bridge_win.h"   // X1b: fr_decode_ui_final
#include "mgpu/runtime/own_presenter_win.h"   // ★ 2026-12-15: own_presenter_wants_hudless
#include "mgpu/transport/shared_fence_wait.h"   // ★ 2026-12-19 P0：共享跨卡 fence 不用 GetCompletedValue
#include "mgpu/fg/xefg_scene_detour_win.h"      // ★ 2026-12-23：starve→FG 恢复强制 1 批 scene-cut

namespace mgpu::host {

// 2026-12-13（51 §7）：同一个颜色帧最多记一次 miss（忙轮询不再放大分母）。
static mgpu::fg::MissGate s_miss_gate{};

static void try_prefetch_new_publication(HostCtx& h);   // 定义见下方；packet 路径也要用
// ★ 2026-12-25（消费卡加固）：颜色预取尝试（下一帧→下一张 sink，占 col_list 的下一个 ci）
static bool try_colour_prefetch(HostCtx& h);

// ----------------------------------------------------------------------------
//  stage_capture_packet —— ★ 2026-12-18：packet 颜色来源（stream）专用输入路径。
//    颜色=MV=DP=UI 在同一个环 publication（同槽同 fence）：取一个 publication 就是
//    “组批所需的全部输入”，不需要 WGC 重复守卫 / marker 配对协议 / pub_stall。
//    WGC 路径完全不走这里（两者互不干扰）。
// ----------------------------------------------------------------------------
double g_cap_pf_ms = 0.0;   // stage_capture: 预取耗时
double g_cap_acq_ms = 0.0;  // stage_capture: acquire 耗时

static StageResult stage_capture_packet(LoopState& lc) {
    HostCtx& h = lc.h;
    if (h.colour_source == nullptr) { return StageResult::Skip; }
    // 窗口失效重采纳（与 WGC 路径同语义；重绑定由 source 自己处理）
    if (h.game != nullptr && IsWindow(h.game) == FALSE) {
        static int gone_ticks_p = 0;
        HWND ng = find_game_window(lc.game_exe);
        if (ng != nullptr) {
            std::printf("[host] game window re-adopt -> %p\n", static_cast<void*>(ng));
            h.game = ng;
            DWORD gpid = 0u; (void)GetWindowThreadProcessId(ng, &gpid); h.game_pid = gpid;
            fwd::target = ng;
            h.colour_source->on_window_reacquire(h);
            gone_ticks_p = 0;
        } else if (++gone_ticks_p < 320) {
            Sleep(16); return StageResult::Skip;
        } else {
            std::printf("[host] game window gone -> exit\n");
            return StageResult::Quit;
        }
    }
    const bool wg_fg1x = h.pf_fg1x() || h.ring.unsupported();
    // ★ 2026-12-23 修复：packet 路径预取必须在 acquire 之前。
    //   acquire 会把 pair_last_seq 推进到当前帧；之前只在 acquire 之后/idle 里调，
    //   新 publication 一旦出现就被 acquire 先拿走，prefetch 永远看不到
    //   frame_key > pair_last_seq 的新帧（实测 made=0/hit=0）。提前到 acquire 前，
    //   刚发布的当前帧就能被拷到 local，prep 命中后不再每批 decode。
    const double t_cp0 = now_ms();
    if (!h.frame_colour_only && !h.mv_starve1x && !wg_fg1x) {
        try_prefetch_new_publication(h);
        // ★ 2026-12-25（消费卡加固）：低 pub_age（如渲染卡有余量时 pub_age≈14ms<period 16.67ms）下，
        //   prepare 尾部「下一帧还没发布」→ 原来预取 0 命中；这里在 acquire 前/等帧轮询里重试，
        //   一旦下一帧 publication 出现就预取到下一张 sink。
        (void)try_colour_prefetch(h);
    }
    { const double t1 = now_ms(); g_cap_pf_ms += (t1 - t_cp0); }
    const double t_ca0 = now_ms();
    const bool acq_ok_now = h.colour_source->acquire(h);
    g_cap_acq_ms += (now_ms() - t_ca0);
    if (!acq_ok_now) {
        ++h.idle_ticks;
        // 120ms 无 publication -> 1X（与 WGC ring starve 同口径）
        if (!wg_fg1x && !h.mv_starve1x) {
            const uint64_t nowsr = GetTickCount64();
            if (h.mv_starve_run == 0u) { h.mv_starve_t0_ms = nowsr; }
            ++h.mv_starve_run;
            if (nowsr - h.mv_starve_t0_ms >= 120ull) {
                h.mv_starve1x = true;
                h.fg1x_k = h.fg_k;
                (void)h.fg.set_enabled(false);
                std::printf("[host] stream starve -> 1X colour, interp KEPT at k=%d\n", h.fg1x_k);
            }
        }
        // ★ 2026-12-23（打开菜单"卡一下"修复 / 同 WGC repeat-last-frame）：
        //   publication 真停发（quiet 窗口 300/600ms、加载等）时重复上一帧颜色（1X real-only），
        //   让 own presenter 继续按 vblank Present；否则 worker 只 Skip，主线程卡在
        //   pf_q.take() 上整个窗口不出帧（观感 = 开菜单冻 0.3s）。
        //   只在"距最近 publication 已超过 1.25×输入周期+4ms"后触发，且重复本身限速 ~120Hz，
        //   正常 30/60fps 帧间不会被误触发。
        {
            const uint64_t nowms = static_cast<uint64_t>(GetTickCount64());
            const double expect_ms = (h.meter_batch_us > 1000.0)
                                         ? (h.meter_batch_us / 1000.0) : 16.7;
            // ★ 2026-12-23（重复帧/间隔断层修复）：1.25×周期+4ms 在 30fps 1:1 节拍下太紧
            //   （一次正常抖动/漏等就 >45ms）⇒ 频繁进 colour_repeat（real-only 单次 Present，
            //   33ms 冻结 + 下一批 scene-cut）=> 观感"重复帧、画面不连续间隔"。
            //   真实停发（菜单 300/600ms）远大于此，提高到 ≥90ms（30fps≈98ms）只兜真停发。
            double thr_ms = expect_ms * 2.5 + 15.0;
            if (thr_ms < 90.0) { thr_ms = 90.0; }
            const uint64_t age_ms = (h.last_acq_ms != 0ull && nowms > h.last_acq_ms)
                                        ? (nowms - h.last_acq_ms) : 0ull;
            const uint64_t rep_gap = (nowms > h.last_repeat_ms)
                                         ? (nowms - h.last_repeat_ms) : 100ull;
            if (h.frame > 0ull && h.cap_frames > 0ull && h.colour.sink != nullptr &&
                !h.ring.unsupported() &&
                static_cast<double>(age_ms) >= thr_ms && rep_gap >= 8ull) {
                h.last_repeat_ms = nowms;
                h.colour_repeat = true;
                h.frame_colour_only = true;   // stage_prepare/prefetch 按 1X 处理
                h.mv_seq = 0ull;
                h.pf_in_dt_ms = 0.0;
                return StageResult::Ok;
            }
        }
        { const double ti = now_ms();
          // ★ 2026-12-23（depth>1 提前取帧）：worker 会在"上一批呈现期间"等下一个 publication；
          //   原来 Sleep(0) 热转（depth=2 实测 ~95 万次/秒、吃满一个核）；改 0.8ms QPC 精等。
          pace_until_ns(qpc_ns_now() + 800000);
          h.loop_sum_idle += (now_ms() - ti); ++h.loop_idle_n; }
        // ★ 2026-12-22：等下一个 packet publication 期间也尝试预取（与 WGC 路径对齐），
        //   这样 publication 一到就能在 present 窗口解好下一槽（dec_up2 不再压 prep）。
        if (!h.mv_starve1x && !wg_fg1x) {
            try_prefetch_new_publication(h);
            (void)try_colour_prefetch(h);   // ★ 2026-12-25：等 publication 期间重试颜色预取
        }
        return StageResult::Skip;
    }
    h.mv_starve_run = 0;
    h.colour_repeat = false;   // 真实 publication 到达 → 结束 repeat-last-frame
    h.last_acq_ms = static_cast<uint64_t>(GetTickCount64());
    if (!h.colour_source->packet_colour_only()) {
        h.last_real_pub_ms = h.last_acq_ms;   // 带 MV/DP 的真帧（FG 态活跃证据）
    }
    // packet：槽号即帧身份（颜色与 MV/DP 同槽同 fence）——无 marker、无配对协议
    h.frame_colour_only = h.colour_source->packet_colour_only();
    // ★ 2026-12-27（FG 数据有效性，docs/rewrite/89 §2 / 90）：DataHold1X 状态机
    //   · data-invalid / colour-only / 内容兜底（Execute 失败、输出退化、相机来源切换）
    //     → 强制 1X 真帧保活（session/worker/k 不动，不当作 game FG off）；
    //   · 连续 N 帧有效 full record 后统一复位：prev invalid + cut(2) + self-pair。
    //   回退：MGPU_FG_DATA_HOLD=0；迟滞：MGPU_FG_DATA_RECOVER_VALID（默认 2）。
    h.data_hold1x = false;
    {
        if (!h.data_hold_cfg_init) {
            h.data_hold_cfg_init = true;
            auto env_u32 = [](const char* name, uint32_t dflt, uint32_t lo, uint32_t hi) {
                const char* e = std::getenv(name);
                if (e == nullptr || e[0] == '\0') { return dflt; }
                const long v = std::atol(e);
                if (v < static_cast<long>(lo) || v > static_cast<long>(hi)) { return dflt; }
                return static_cast<uint32_t>(v);
            };
            const char* eh = std::getenv("MGPU_FG_DATA_HOLD");
            h.data_hold_cfg.enabled = !(eh != nullptr && eh[0] == '0');
            h.data_hold_cfg.recover_valid_frames =
                env_u32("MGPU_FG_DATA_RECOVER_VALID", 2u, 1u, 8u);
            h.data_hold_cfg.mv_zero_limit =
                env_u32("MGPU_FG_DATA_MV_ZERO_LIMIT", 3u, 0u, 32u);
            h.data_hold_cfg.mv_frozen_limit =
                env_u32("MGPU_FG_DATA_MV_FROZEN_LIMIT", 3u, 0u, 32u);
            h.data_hold_cfg.camera_edge_hold_frames =
                env_u32("MGPU_FG_DATA_CAMERA_EDGE", 2u, 0u, 8u);
        }
        const uint32_t pflags = h.colour_source->packet_flags();
        const uint64_t pseq = h.colour_source->packet_seq();
        const uint64_t pnow = static_cast<uint64_t>(GetTickCount64());
        const bool full_frame = !h.frame_colour_only;
        mgpu::fg::data::ConsumerObservation dob{};
        dob.publication = true;
        dob.seq = pseq;
        dob.now_ms = pnow;
        dob.colour_only = h.frame_colour_only;
        dob.data_invalid = (pflags & mgpu::fg::xm::kFrameDataInvalid) != 0u;
        dob.reason = mgpu::fg::xm::frame_data_reason_of(pflags);
        dob.camera_known = full_frame;
        dob.camera_fallback = full_frame &&
                              (pflags & mgpu::fg::xm::kFrameCameraFallback) != 0u;
        const uint32_t ef = h.data_exec_fail_seq.load(std::memory_order_relaxed);
        if (ef != h.data_exec_fail_seen) { h.data_exec_fail_seen = ef; dob.execute_failed = true; }
        const uint64_t dg = mgpu::host::own_presenter_degenerate_count();
        if (dg != h.data_degen_seen) { h.data_degen_seen = dg; dob.output_degenerate = true; }

        const auto dst = h.data_hold.step(dob, h.data_hold_cfg);
        if (dst.hold_1x) { h.frame_colour_only = true; h.data_hold1x = true; }
        if (dst.enter_hold) {
            std::printf("[fg-data] hold reason=%s frames=%llu ms=%llu seq=%llu\n",
                        mgpu::fg::data::reason_name(dst.reason),
                        static_cast<unsigned long long>(dst.hold_frames),
                        static_cast<unsigned long long>(dst.hold_ms),
                        static_cast<unsigned long long>(pseq));
            std::fflush(stdout);
        }
        if (dst.recover) {
            h.own_prev_invalid.store(true, std::memory_order_relaxed);
            h.prev_mv_slot = 0u;
            h.pf_valid = false;
            h.pf_up2 = false;
            h.pf_set_clear();
            mgpu::fg::xefg_scene::request_cut(2);
            std::printf("[fg-data] recovered reason=%s frames=%llu ms=%llu valid_streak=%u"
                        " -> prev invalidated + cut(2) + self-pair\n",
                        mgpu::fg::data::reason_name(dst.reason),
                        static_cast<unsigned long long>(dst.hold_frames),
                        static_cast<unsigned long long>(dst.hold_ms),
                        static_cast<unsigned>(dst.valid_streak));
            std::fflush(stdout);
        }
        // 1Hz 计数（hold 期间）
        if (h.data_hold_log_ms == 0ull || pnow >= h.data_hold_log_ms + 1000ull) {
            h.data_hold_log_ms = pnow;
            if (h.data_hold.holding()) {
                const auto& dc = h.data_hold.counters();
                std::printf("[fg-data] C: holding=1 reason=%s holds=%llu recoveries=%llu"
                            " hold_frames=%llu hold_ms_total=%llu hold_ms_max=%llu"
                            " data_invalid=%llu colour_only=%llu exec_fail=%llu degen=%llu"
                            " camera_fb=%llu camera_sw=%llu\n",
                            mgpu::fg::data::reason_name(dst.reason),
                            static_cast<unsigned long long>(dc.holds),
                            static_cast<unsigned long long>(dc.recoveries),
                            static_cast<unsigned long long>(dc.hold_frames),
                            static_cast<unsigned long long>(dc.hold_ms_total),
                            static_cast<unsigned long long>(dc.hold_ms_max),
                            static_cast<unsigned long long>(dc.data_invalid_frames),
                            static_cast<unsigned long long>(dc.colour_only_frames),
                            static_cast<unsigned long long>(dc.exec_fail_frames),
                            static_cast<unsigned long long>(dc.output_degenerate_frames),
                            static_cast<unsigned long long>(dc.camera_fallback_frames),
                            static_cast<unsigned long long>(dc.camera_switch_holds));
                std::fflush(stdout);
            }
        }
    }
    // ★ 2026-12-23（菜单开关后 FG 回跳修复）：边沿清理；DataHold 开启时恢复复位由
    //   state machine 统一负责；关闭（MGPU_FG_DATA_HOLD=0）时保留旧的立即复位行为。
    {
        const bool was_col = h.prev_colour_only;
        if (h.frame_colour_only != was_col) {
            h.pf_valid = false;
            h.pf_up2 = false;
            h.pf_set_clear();
            if (!h.frame_colour_only && was_col && !h.data_hold_cfg.enabled) {
                h.own_prev_invalid.store(true, std::memory_order_relaxed);
                h.prev_mv_slot = 0u;
                mgpu::fg::xefg_scene::request_cut(2);
                std::printf("[host] colour-only -> FG batch (seq=%llu): prev invalidated + scene-cut\n",
                            static_cast<unsigned long long>(h.colour_source->packet_seq()));
                std::fflush(stdout);
            }
            h.prev_colour_only = h.frame_colour_only;
        }
    }
    const uint32_t slot = h.colour_source->packet_slot();
    const uint64_t seq  = h.colour_source->packet_seq();
    h.mv_slot = slot;
    h.mv_seq  = seq;
    h.pair_last_seq = seq;
    h.pair_last_fid = h.cap_fid;
    h.pair_last_seq12 = static_cast<uint32_t>(seq & 0xFFFu);
    h.pair_last_was_exact = true;
    h.pair_last_good_slot = static_cast<int>(slot);
    h.pair_last_good_seq = seq;
    h.n_pair_hit++; h.n_pair_hit_total++;
    ++h.n_pair_seq1;   // packet 模式天然 seq1（同一槽=帧），保持 [pair2] strict 可观测性
    ++h.n_acq;
    h.pf_in_dt_ms = 0.0;
    if (!h.frame_colour_only) {
        double dt_ms = 0.0;
        if (h.colour_source->packet_in_dt(&dt_ms) && dt_ms > 0.0) {
            // 与 WGC 主路径同口径：真实批间隔只来自非 colour-only 的 publication；
            // window 外（菜单安静期/切场景，如 600ms quiet）视为异常丢弃 —— 否则会被
            // 推进 h.iv_in 的 last()/spread()，把 KSelector/FsrGear 的输入判据带歪。
            if (dt_ms >= 2.0 && dt_ms <= 120.0) {
                h.pf_in_dt_ms = dt_ms;
                h.meter_batch_us = dt_ms * 1000.0;
                h.meter_trend_us = (h.meter_trend_us <= 0.0)
                    ? h.meter_batch_us
                    : (h.meter_trend_us + 0.40 * (h.meter_batch_us - h.meter_trend_us));
            }
        }
    }
    // ★ 2026-12-23（菜单期 FG 状态修复）：colour-only publication（菜单/FG off）不算
    //   "FG 恢复" —— 保持 mv_starve1x=true，等真正的 FG 批（带 MV/DP）才 set_enabled(true)
    //   并复位 starve。否则菜单一开就把 FG 重新 enable（与 WGC 路径的 1X 语义不一致）。
    if (h.mv_starve1x && !h.frame_colour_only) {
        h.mv_starve1x = false;
        // ★ 2026-12-25（82 复现台判定）：停发→恢复时长（ms）
        {
            const uint64_t nowsr = static_cast<uint64_t>(GetTickCount64());
            const uint64_t dt = (h.mv_starve_t0_ms != 0ull && nowsr >= h.mv_starve_t0_ms)
                                    ? (nowsr - h.mv_starve_t0_ms) : 0ull;
            std::printf("[host] stream resumed after starve (%llums) -> FG on\n",
                        static_cast<unsigned long long>(dt));
            std::fflush(stdout);
            h.mv_starve_t0_ms = 0ull;
            h.mv_starve_run = 0u;
        }
        // ★ 2026-12-23（关闭菜单后插值异常）：停发→恢复（quiet 300/600ms 或加载）后，
        //   XeFG 的 previous 真帧/常量/内部 history 与上一批 MV/DP 都还是停发前的：
        //   作废 previous + 下一批 self-pair + 强制 1 批 scene-cut（重算历史）。
        h.own_prev_invalid.store(true, std::memory_order_relaxed);
        h.prev_mv_slot = 0u;
        h.pf_valid = false;
        h.pf_up2 = false;
        h.pf_set_clear();
        // ★ 2026-12-26（85 §16.2）：同上 —— 停发→恢复后 self-pair 批 + 首个插值批各 1 次 scene-cut，
        //   避免 loading_stall 恢复后顶部插值帧果冻状错位/残影（cut 被 self-pair 批消耗的问题）。
        mgpu::fg::xefg_scene::request_cut(2);
        (void)h.fg.set_enabled(true);
        const uint32_t cfgk = (h.fg_k > 1) ? static_cast<uint32_t>(h.fg_k) : 1u;
        const uint32_t wask = (h.fg1x_k > 1) ? static_cast<uint32_t>(h.fg1x_k) : 1u;
        const bool need_int = (cfgk != wask);
        if (need_int) { (void)h.fg.set_interp(cfgk > 1u ? (cfgk - 1u) : 0u); }
        std::printf("[host] stream resumed -> FG on (k=%u interp_changed=%d)\n",
                    cfgk, need_int ? 1 : 0);
    }
    return StageResult::Ok;
}

// ----------------------------------------------------------------------------
//  ★ 2026-12-19 P1（借 lock_frame prefetch_publications / --pub-fifo）：
//    copy-on-publication 预取。不等“下一槽猜测”：扫 producer 环里真实新发布的槽
//    （frame_key > pair_last_seq），取最旧的新 publication；fence 已就绪后，在 q_prep 上
//    GPU Wait(fwd, published) + 解码到该槽 local（keyed 精确 pf_seq），在等 WGC 颜色的窗口里
//    与捕获并行跑完。命中条件仍是 pf_slot+pf_seq==mv_slot+mv_seq（绝不复用旧槽）。
//  codec 流用专用 pf_alloc/pf_list（COMPUTE 队列，q_prep 是 COMPUTE，不能放 DIRECT/COPY）。
// ----------------------------------------------------------------------------
static void try_prefetch_new_publication(HostCtx& h) {
    if (!h.mv_on || !h.prefetch_on) { return; }
    ++h.pf_call;
    // ★ 2026-12-25（消费卡加固）：不再因「已有 1 条预取」就整轮跳过 —— 多槽 keyed 后可以继续
    //   把更新的 publication 也预取掉（pf_hi 前沿 + pf_set 去重保证不重复、不倒退）。
    if (!(h.ring.stream_codec(mgpu::fg::xm::kStreamMv) ||
          h.ring.stream_codec(mgpu::fg::xm::kStreamDepth))) { return; }
    const uint32_t ns = h.ring.slots();
    if (ns < 2u || h.q_prep == nullptr || h.prep_fence == nullptr) { return; }
    // ★ 2026-12-23（切档/重排）：ring 代次变了 ⇒ 旧预取计划作废（槽号/几何不再对应）。
    {
        static uint32_t s_pf_gen = 0u;
        const uint32_t rg = h.ring.generation();
        if (rg != s_pf_gen) {
            s_pf_gen = rg;
            h.pf_set_clear();
        }
    }
    // ★ 2026-12-23：与 StreamColourSource::acquire / XmConsumer::acquire 对齐：
    //   acquire 只取“槽 fence 已完成”的 publication，默认取**最新**（FIFO 开关时最旧）。
    //   这里原先取最旧且不检查 fence，导致多帧积压时预取的目标和 acquire 拿到的不是同一帧
    //   （invalid/miss）。现在直接在同一轮扫描里按 acquire 规则选，命中率对齐。
    static const bool s_fifo = [] {
        const char* f = std::getenv("MGPU_STREAM_FIFO");
        if (f != nullptr && f[0] == '1') { return true; }
        const char* e = std::getenv("MGPU_CAPTURE_ONLY");
        return e != nullptr && e[0] == '1';
    }();
    uint32_t best_slot = 0u;
    uint64_t best_key = s_fifo ? ~0ull : 0ull;
    mgpu::fg::xm::XmFrameShared best_fm{};
    bool found = false;
    bool saw_new = false;
    for (uint32_t s = 0; s < ns; ++s) {
        mgpu::fg::xm::XmFrameShared fm{};
        if (!h.ring.frame_meta(s, &fm)) { continue; }
        if (fm.published == 0ull || fm.frame_key == 0ull) { continue; }
        // ★ 2026-12-23（菜单色流）：colour-only publication（菜单/FG off）没有 MV/DP，
        //   预取它会去解旧槽里的 MV/DP（脏数据写进该槽的 mv_local_）；直接跳过。
        if ((fm.flags & mgpu::fg::xm::kFrameColourOnly) != 0u) { continue; }
        if (fm.frame_key <= h.pair_last_seq) { continue; }
        // ★ 2026-12-25（加固）：只向前预取（> 已预取前沿），且已在集合里的不重复
        if (fm.frame_key <= h.pf_hi) { continue; }
        if (h.pf_set_has(s, fm.frame_key)) { continue; }
        saw_new = true;
        ID3D12Fence* fs = h.ring.fence(s);
        // ★ V29：就绪判定用 data_fence（DMA 完成；0 时 = published）
        if (fs != nullptr && !mgpu::fg::shared_fence_completed(fs, mgpu::fg::xm::data_fence_of(fm))) { continue; }
        if (!found || (s_fifo ? (fm.frame_key < best_key) : (fm.frame_key > best_key))) {
            best_key = fm.frame_key; best_slot = s; best_fm = fm; found = true;
        }
    }
    if (!found) { if (saw_new) { ++h.pf_fwait; } else { ++h.pf_nonew; } return; }
    // 二次读回 metadata，防 producer 同时覆写同一槽造成 key/published 撕裂
    mgpu::fg::xm::XmFrameShared fm2{};
    if (!h.ring.frame_meta(best_slot, &fm2) ||
        fm2.frame_key != best_fm.frame_key || fm2.published != best_fm.published ||
        fm2.data_fence != best_fm.data_fence) {
        return;
    }
    ID3D12Fence* f = h.ring.fence(best_slot);
    // 兜底：fence 必须在扫描后仍完成（不把未来 fence 值排进 GPU 队列）
    // ★ V29：等 data_fence（DMA 完成；0 时 = published）
    if (f != nullptr && !mgpu::fg::shared_fence_completed(f, mgpu::fg::xm::data_fence_of(best_fm))) {
        ++h.pf_fwait; return;
    }
    // ★ 2026-12-25（消费卡加固）：2 张 pf 命令表交替 —— 一张还在 GPU 上时可换另一张继续预取
    const uint64_t pf_done_v = h.prep_fence->GetCompletedValue();
    const bool pf_free1 = (h.pf_fence_val == 0ull) || (pf_done_v >= h.pf_fence_val);
    const bool pf_free2 = (h.pf_fence_val2 == 0ull) || (pf_done_v >= h.pf_fence_val2);
    bool pf_use2 = false;
    if (!pf_free1) {
        if (!pf_free2) { ++h.pf_busy; return; }
        pf_use2 = true;
    }
    ComPtr<ID3D12CommandAllocator>& pa = pf_use2 ? h.pf_alloc2 : h.pf_alloc;
    ComPtr<ID3D12GraphicsCommandList>& pl = pf_use2 ? h.pf_list2 : h.pf_list;
    if (pa == nullptr) {
        if (h.dev == nullptr ||
            FAILED(h.dev->CreateCommandAllocator(D3D12_COMMAND_LIST_TYPE_COMPUTE,
                                                 IID_PPV_ARGS(&pa)))) { return; }
    }
    if (pl == nullptr) {
        if (FAILED(h.dev->CreateCommandList(0, D3D12_COMMAND_LIST_TYPE_COMPUTE,
                                            pa.Get(), nullptr,
                                            IID_PPV_ARGS(&pl)))) { return; }
        (void)pl->Close();
    }
    if (FAILED(pa->Reset())) { return; }
    if (FAILED(pl->Reset(pa.Get(), nullptr))) { return; }
    ID3D12GraphicsCommandList* cl = pl.Get();
    const bool ok = h.ring.copy_to_local(best_slot, cl, best_slot);
    (void)cl->Close();
    if (!ok) { return; }
    mgpu::fg::shared_fence_queue_wait(h.q_prep.Get(), f, mgpu::fg::xm::data_fence_of(best_fm));
    ID3D12CommandList* ls[1] = { cl };
    h.q_prep->ExecuteCommandLists(1, ls);
    ++h.prep_val;
    (void)h.q_prep->Signal(h.prep_fence.Get(), h.prep_val);
    if (pf_use2) { h.pf_fence_val2 = h.prep_val; } else { h.pf_fence_val = h.prep_val; }
    h.pf_set_add(best_slot, best_fm.frame_key);   // ★ 2026-12-25：多槽 keyed 预取项
    h.pf_hi   = best_fm.frame_key;                // 预取前沿（只向前）
    h.pf_valid = true;
    h.pf_up2   = true;
    h.pf_slot  = best_slot;
    h.pf_seq   = best_fm.frame_key;
    h.pf_pool  = 0u;
    ++h.pf_made;
    static const bool s_pfdbg = [] {
        const char* e = std::getenv("MGPU_PF_DEBUG");
        return e != nullptr && e[0] == '1';
    }();
    if (s_pfdbg) {
        std::printf("[pfdbg] early slot=%u key=%llu fid=%llu pub=%llu last_seq=%llu\n",
                    best_slot,
                    static_cast<unsigned long long>(best_fm.frame_key),
                    static_cast<unsigned long long>(best_fm.frame_id),
                    static_cast<unsigned long long>(best_fm.published),
                    static_cast<unsigned long long>(h.pair_last_seq));
        std::fflush(stdout);
    }
}

// ★ 2026-12-25（消费卡加固）：颜色预取尝试 —— 把「下一帧」publication 的颜色解到下一张 sink，
//   占用 col_list 的下一个 ci（col_idx 不前移）；下一批若 acquire 到同一 publication 即命中（本批零命令）。
//   可在多个时机反复调用（prepare 尾部 / capture 前 / 等帧轮询）：已 pending 或已有未消费预取就 no-op。
static bool try_colour_prefetch(HostCtx& h) {
    if (h.colour_source == nullptr || h.q_col == nullptr || h.col_fence == nullptr) { return false; }
    if (h.colour_source->prefetch_pending() || h.col_pf_ci >= 0) { return false; }
    const uint32_t pci = h.col_idx & 3u;
    if (h.col_alloc[pci] == nullptr || h.col_list[pci] == nullptr) { return false; }
    // ★ 2026-12-28（k=3 时 worker 每批 8~20ms 卡在这里）：原来这里自旋等 col_fence **最多 100ms**；
    //   实测 `pc pf` p50 8.1 / p90 19.5 / max 31.2ms 全是这段自旋（占 prepare 的 90%）。
    //   改成**有界 0.5ms**，还没空出来就跳过本批预取（预取本来就是可选优化，
    //   下一批/主循环的 decode 分支会正常解），不在关键路径上自旋。
    if (h.col_slot_val[pci] != 0ull &&
        h.col_fence->GetCompletedValue() < h.col_slot_val[pci]) {
        const double t0 = now_ms();
        while (h.col_fence->GetCompletedValue() < h.col_slot_val[pci] &&
               (now_ms() - t0) < 100.0) { Sleep(0); }
    }
    if (FAILED(h.col_alloc[pci]->Reset()) ||
        FAILED(h.col_list[pci]->Reset(h.col_alloc[pci].Get(), nullptr))) { return false; }
    const bool recorded = h.colour_source->prefetch_next(h, h.col_list[pci].Get());
    if (SUCCEEDED(h.col_list[pci]->Close()) && recorded) {
        ID3D12CommandList* pcl[1] = { h.col_list[pci].Get() };
        host_stage("col-prefetch");
        h.q_col->ExecuteCommandLists(1, pcl);
        ++h.col_val;
        (void)h.q_col->Signal(h.col_fence.Get(), h.col_val);
        h.col_slot_val[pci] = h.col_val;
        h.col_pf_ci = static_cast<int>(pci);
        return true;
    }
    if (recorded) { h.colour_source->prefetch_consume(); }   // Close 失败：作废预取
    return false;
}

// ----------------------------------------------------------------------------
//  stage_capture —— 输入面：窗口重采纳 + xm 环 acquire/starve + drain_game + 测试图节拍
//    §6.4-3 acquire 失败 Sleep(1) 轮询、60 次切 1X；§6.4-4 drain 最多 4 帧只留最新；
//    §6.4-12 1X/mv_starve1x 不进 prep、不进队列（由 stage_capture 的 Skip 体现）。
// ----------------------------------------------------------------------------
StageResult stage_capture(LoopState& lc) {
    HostCtx& h = lc.h;
    // ★ 2026-12-18：按颜色来源实现分派 —— packet(stream) 走独立路径；WGC 保持原路径。
    if (h.colour_source != nullptr && h.colour_source->packet_paired()) {
        return stage_capture_packet(lc);
    }
    // ★ 2026-12-19 P1：在等 WGC 颜色/配对之前，先把刚发布的新 MV/DP 解到 local（GPU 等待）
    try_prefetch_new_publication(h);
    // ★ 2026-12-19：lane 模式下先取新颜色、再配对，且本轮末尾不再 drain 下一帧颜色，
    //   保证 stage_prepare 使用的颜色与配对得到的 MV/DP 是同一帧（避免 lane 预取使
    //   “颜色 F+1 + MV/DP F”错一帧 → 残影）。非 lane 路径保持原顺序。
    static const bool s_wgc_lane = [] {
        const char* e = std::getenv("MGPU_WGC_LANE");
        // ★ 与 wgc_capture init 的默认保持一致：未设置/非 0 都开 lane。
        return (e == nullptr) || (e[0] != '0');
    }();
    const bool lane_mode = s_wgc_lane && h.game_mode && h.colour_source != nullptr;
    // ★ 2026-12-20（真机启动标题界面白屏 / 1X 抓帧停止）：onex（1X / 菜单 / MV 环饿）
    //   时**每轮**都要 drain WGC 颜色。之前进入 1X 的瞬间若 `cap_fid != pair_last_fid`
    //   （配对 miss / self-pair 之后两者不等），lane 预取的 cap_fid 门不成立 ⇒
    //   `drain_game` 一次也不调用 ⇒ WGC 帧池永远不被消费 ⇒ 画面冻结在进入 1X 前的
    //   最后一帧（启动白屏），日志表现为 `[wf] capture=0.0ms`、`[colour] update` 不再打印。
    //   onex 下 acquire 是非阻塞的（没新帧立即返回），每轮 drain 无卡顿代价；取到的新
    //   颜色走后面的 colour 直通；取不到就 repeat-last-frame。
    const bool onex_pre = h.pf_fg1x() || h.mv_starve1x || h.ring.unsupported();
    if (lane_mode && (onex_pre || h.cap_fid == 0u || h.cap_fid == h.pair_last_fid)) {
        const double tl0 = now_ms();
        const bool got_pre = drain_game(h);
        h.loop_sum_drain += (now_ms() - tl0);
        if (got_pre) { h.col_pre_drained = true; }
        if (!got_pre) {
            // ★ 2026-12-19（菜单/加载巨大延迟/卡顿修复）：1X（fg_enabled=0 / MV 环饿）
            //   时没有新 WGC 颜色不要 Skip —— 否则 worker 空转、主线程卡在 pf_q.take()
            //   ~1s（真机长跑：take max≈1s、session 掉 Searching）。继续走下面
            //   game_mode 的 repeat-last-frame 路径（颜色直通重复上一帧）。
            //   FG 正常播放保持原语义：等下一帧新颜色。
            if (!onex_pre) { return StageResult::Skip; }
        }
    }
    double& next = lc.next;
    const double period = lc.period;
    const bool trace_on = lc.trace_on;
    const wchar_t* game_exe = lc.game_exe;
    // R3（§6.3.2 第 3 项）：k / fg1x 由主线程发布成**一个原子字**，这里只读一次。
    //   未开 MGPU_PF_THREAD 时 pf_k()/pf_fg1x() 直接读 HostCtx ⇒ 逐字节等价于重构前。
    const uint32_t wg_k    = h.pf_k();
    // ★ 2026-12-15：重复守卫已经 drain_game() 拿到新颜色后，后面不能再 drain 一次——
    //   第二次拿不到帧会在 drain_game 内部重试 3×Sleep(1)（~3ms/帧）且 drainfail 每帧 +1
    //   （44s 实测 acq=599/drainfail=598、dr 5.4ms 就是它）。记录 pre_drained_col。
    bool pre_drained_col = false;
    // 诊断（MGPU_DRAIN_TRACE=1）：打印每轮 drain/配对的顺序，定位 drainfail 来源
    static const bool s_dtr = [] {
        const char* e = std::getenv("MGPU_DRAIN_TRACE");
        return e != nullptr && e[0] == '1';
    }();
    static int s_dtr_n = 0;
    auto dtr = [&](const char* tag, unsigned a, unsigned b, long long c) {
        if (s_dtr && s_dtr_n < 400) {
            ++s_dtr_n;
            std::printf("[dtr] %s a=%u b=%u c=%lld\n", tag, a, b, c);
            std::fflush(stdout);
        }
    };
    // ★ 2026-12-11（对齐 lock_frame `lp.duplicate`）：同一帧身份被 WGC **重复交付**
    //   （菜单/暂停/游戏不刷新）时不要当成新帧 Present —— 那会让"颜色"和 MV 的配对
    //   整体错位一拍，正是重影的来源之一。lock_frame 的做法就是直接丢这一帧。
    if (!h.fg1x.load(std::memory_order_relaxed) &&
        h.mv_on && h.cap_fid != 0u && h.cap_fid == h.pair_last_fid &&
        h.pair_last_fid != 0u) {
        // ★★ 2026-12-14（marker 启用后暴露的活锁）：cap_fid 只在 drain_game() 里更新，
        //   原来在这里**不 drain 就直接 Skip** ⇒ marker 解出 fid 后每轮都看到同一个
        //   cap_fid，永远 Skip、不再 Present（实测 24 帧后彻底停住）。先 drain 再判重：
        //   · 拿到新颜色（新 fid）→ 继续走配对；
        //   · 仍是同一 fid（面板 120Hz 重复交付 / 无新帧）→ 才 Skip。
        const double td0 = now_ms();
        dtr("guard_in", h.cap_fid, h.pair_last_fid, 0);
        const bool gc = drain_game(h);
        if (gc) { h.col_pre_drained = true; }
        dtr("guard_gc", h.cap_fid, h.pair_last_fid, gc ? 1 : 0);
        h.loop_sum_drain += (now_ms() - td0);
        pre_drained_col = gc;   // 已经 drain 过：后面不再 drain 第二次（且不算 drainfail）
        if (h.cap_fid != 0u && h.cap_fid == h.pair_last_fid && h.pair_last_fid != 0u) {
            // v2（lock_frame 语义）：producer 已前进时让这张旧颜色走 miss/reanchor，
            // 不能在这里永久丢弃（否则消费者会卡在旧 seq）。
            const bool v2_stale_pass = (h.pair_proto_id == mgpu_pair_proto::kPairProtoV2) &&
                                       (h.ring.published() > h.pair_last_seq);
            if (!v2_stale_pass) {
                ++h.n_pair_dup;
                dtr("guard_skip", h.cap_fid, h.pair_last_fid, 0);
                return StageResult::Skip;
            }
        }
    }
    // v4 canonical（13 §13.8）：会话不是"100% 码流 + patch"形态 -> 停在 1X（不 tag/不插帧）。
    const bool     wg_fg1x = h.pf_fg1x() || h.ring.unsupported();

    if (h.game != nullptr && IsWindow(h.game) == FALSE) {
        // 菜单/加载/窗口重建 -> 句柄瞬时失效：重找窗口容忍，别直接退出。
        static int gone_ticks = 0;
        HWND ng = find_game_window(game_exe);
        if (ng != nullptr) {
            std::printf("[host] game window re-adopt -> %p\n", static_cast<void*>(ng));
            h.game = ng;
            DWORD gpid = 0u; (void)GetWindowThreadProcessId(ng, &gpid); h.game_pid = gpid;
            fwd::target = ng;
            if (h.game_mode && h.colour_source != nullptr) {
                h.colour_source->on_window_reacquire(h);
            }
            gone_ticks = 0;
        } else if (++gone_ticks < 320) {
            Sleep(16); return StageResult::Skip;  // 最多等 ~5s
        } else {
            std::printf("[host] game window gone -> exit\n");
            return StageResult::Quit;
        }
    }
    // P2b：真 MV 要按 FIFO 从 xm 环取下一帧。
    //   ★ 1X/菜单（fg1x）时生产者停发 MV/Depth —— 跳过环路、直接呈现颜色。
    //   ★★ 生产者停发但 fg_enabled 仍=1（CP2077 菜单实测）时：**不能 continue 冻结**，
    //      累计失败到阈值就切"颜色直通"(mv_starve1x)，把 WGC 的实时画面(菜单)呈现出来，
    //      生产者恢复后自动回 FG。
    // 33-A：present 只按"有新内容"节流（新 MV 或新颜色），不再无脑每 loop 重复陈旧颜色。
    //   否则 k=1 / mv_starve1x 直通时 present 循环每个 iteration 都 present（按 CPU 循环速率
    //   ~100+/s 重复同一张颜色）→ 起飞阶段 over-present（面板顶 116/120），切 MV 后又骤降出 80 谷。
    bool have_content = false;
    bool pub_stall = false;
    if (h.mv_on && wg_k > 1 && !wg_fg1x) {
        uint32_t fid_mv = 0;
        // ★ 节拍（对齐 lock_frame 的 `TryGetNextFrame` 语义）：**等一个新的 publication**。
        //   WGC 是按**面板速率（120Hz）重复交付同一帧颜色**的，所以"有新颜色"不能当节拍：
        //   那会让同一 publication 被消费 k 次 ⇒ 每批 Present k 次 ⇒ 往 120Hz 面板灌
        //   ~k×120 帧 ⇒ 抖动/重影/闪烁/掉帧。这里以**生产者的发布**为节拍。
        const bool pub_paced = (h.pair_proto != nullptr)
                                   ? h.pair_proto->publication_paced()
                                   : (h.pair_proto_id == mgpu_pair_proto::kPairProtoV1);
        if (pub_paced && h.pair_last_seq != 0ull && h.ring.published() <= h.pair_last_seq) {
            // ★★ 2026-12-14（真机"打开菜单画面卡死"的根因）：
            //   生产者停发（菜单/暂停/切场景/DLSS-FG 被关）时 published 永不前进，
            //   原来这里**无条件 Skip** ⇒ worker 永远不填队列 ⇒ 主线程阻塞在
            //   pf_q.take()（看门狗打出 `[wd] ... stage=pacing`）⇒ 自绘覆盖层停在
            //   最后一帧、把游戏菜单整块挡住 = 看起来"画面卡死"。
            //   ⇒ 只等 ~60 个循环（≈60-120ms）；超时后切 1X 颜色直通，让 WGC 的
            //      实时画面（菜单）继续 Present；生产者恢复后自动回 FG。
            // ★ 2026-12-16：改用**时长**阈值（≥120ms），与 ring starve 同口径。
            //   原来 60 次循环 × Sleep(1)：Windows 默认定时器粒度 ~15.6ms 时单次
            //   Sleep(1) 实际睡 ~15.6ms ⇒ 60 次 ≈ 0.94–1.1s；真机开暂停菜单
            //   （生产端停发 pub=0）时 worker 空转这么久才切 1X，主线程卡在
            //   pf_q.take() ⇒ [own] take max=1060–1145ms（用户看到菜单卡 1s+）。
            {
                const uint64_t nowsr = GetTickCount64();
                if (h.pub_stall_run == 0u) { h.pub_stall_t0_ms = nowsr; }
                ++h.pub_stall_run;
                if (nowsr - h.pub_stall_t0_ms < 120ull) {
                    { const double ti = now_ms(); Sleep(0);
                      h.loop_sum_idle += (now_ms() - ti); ++h.loop_idle_n; }
                    return StageResult::Skip;
                }
            }
            pub_stall = true;
            if (!h.mv_starve1x) {
                h.mv_starve1x = true;
                if (h.mv_starve_t0_ms == 0ull) {
                    h.mv_starve_t0_ms = (h.pub_stall_t0_ms != 0ull)
                                            ? h.pub_stall_t0_ms
                                            : static_cast<uint64_t>(GetTickCount64());
                }
                // ★ 1X **只关 enabled，不动 interp**（见 host_ctx.h / 47：改 count 会重建
                //   XeFG 资源，真机开关菜单冻 4–6 s，竞态时表现为卡死）。
                h.fg1x_k = h.fg_k;
                (void)h.fg.set_enabled(false);
                std::printf("[host] pub stall %llu -> 1X present colour (menu/paused), "
                            "interp KEPT at k=%d\n",
                            static_cast<unsigned long long>(h.ring.published()), h.fg1x_k);
                std::fflush(stdout);
            }
        } else if (h.pub_stall_run != 0u) {
            h.pub_stall_run = 0u;   // 有新 publication：退出停发状态（下面会恢复 FG）
            h.pub_stall_t0_ms = 0u;
        }
        // pub_stall：本迭代跳过配对/取帧（否则 dup/acquire 分支还会继续空转 Skip）
        if (!pub_stall) {
        // ★ 2026-12-11（**照 lock_frame 的配对规则**，110_pair_dump.inc:24-37）：
        //   取"**最新的、且时间戳不晚于这一帧颜色**"的 publication：
        //       dt = colour_ms - pub_ms,  要求 -2 <= dt <= 250,  取 dt 最小者。
        //   · 只允许 pub 在颜色之前（-2ms 容差）⇒ 永远不会拿"还没上屏的那一帧"的 MV；
        //   · 250ms 上限 ⇒ 生产者停发时不会配到很久以前的槽；
        //   · 时间域：生产者的 frames[].qpc_ms 与 WGC 的抓取时刻都是 GetTickCount64（ms）。
        //   配不上才退回 acquire_next（并计数，供 [pair] 行判断）。
        bool got = false;
        mgpu_pair_proto::PairDecision pd{};
        {
            const uint32_t nsl2 = (h.ring.slots() < mgpu::fg::xm::kMaxSlots)
                                      ? h.ring.slots() : mgpu::fg::xm::kMaxSlots;
            mgpu_pair::SlotView views[mgpu::fg::xm::kMaxSlots]{};
            uint64_t newest_key = h.ring.published();
            for (uint32_t sIdx = 0; sIdx < nsl2; ++sIdx) {
                mgpu::fg::xm::XmFrameShared fm{};
                if (!h.ring.frame_meta(sIdx, &fm)) { continue; }
                views[sIdx].frame_id     = fm.frame_id;
                views[sIdx].frame_qpc_ms = fm.qpc_ms;
                views[sIdx].published    = fm.published;
                views[sIdx].frame_key    = fm.frame_key;
                if (fm.frame_key > newest_key) { newest_key = fm.frame_key; }
            }
            mgpu_pair_proto::PairContext pc{};
            pc.pair_on          = h.pair_on;
            pc.marker_ok        = (h.cap_fid != 0u);
            pc.marker_seq12     = static_cast<uint32_t>(h.cap_fid & 0xFFFu);
            pc.marker_ms12      = static_cast<uint32_t>(h.cap_qpc_ms & 0xFFFu);
            pc.cap_fid          = h.cap_fid;
            pc.cap_qpc_ms       = h.cap_qpc_ms;
            pc.slots            = views;
            pc.nslots           = static_cast<int>(nsl2);
            pc.last_seq         = h.pair_last_seq;
            pc.last_seq12       = h.pair_last_seq12;
            pc.last_was_exact   = h.pair_last_was_exact;
            pc.producer_newest  = newest_key;
            pc.have_last_slot   = (h.pair_last_good_slot >= 0 &&
                                   h.pair_last_good_slot < static_cast<int>(nsl2));
            pc.last_slot        = h.pair_last_good_slot;
            pc.last_slot_seq    = h.pair_last_good_seq;
            h.cur_fallback_degraded = false;
            const mgpu_pair_proto::IPairProtocol* pp = (h.pair_proto != nullptr)
                ? h.pair_proto : &mgpu_pair_proto::protocol_v1();
            pd = pp->evaluate(pc, h.pair_proto_flags);
            // 诊断：MGPU_PAIR_TEST_DEGRADE_EVERY=N 每 N 帧强制走一次降级路径（验证 OF fallback）。
            {
                static const int s_deg_every = []() {
                    const char* e = std::getenv("MGPU_PAIR_TEST_DEGRADE_EVERY");
                    return (e != nullptr) ? std::atoi(e) : 0;
                }();
                static uint64_t s_deg_n = 0ull;
                if (s_deg_every > 0 && pd.kind == mgpu_pair_proto::PairDecisionKind::Paired) {
                    ++s_deg_n;
                    if ((s_deg_n % static_cast<uint64_t>(s_deg_every)) == 0ull &&
                        pc.have_last_slot) {
                        pd.kind = mgpu_pair_proto::PairDecisionKind::FallbackLastSlot;
                        pd.slot = pc.last_slot;
                        pd.seq = pc.last_slot_seq;
                        pd.reanchor = false;
                        pd.reason = "test_degrade";
                    }
                }
            }
            if (pd.kind == mgpu_pair_proto::PairDecisionKind::Paired) {
                if (pd.gap) { ++h.n_pair_gap; } else { ++h.n_pair_seq1; }
                h.mv_slot = static_cast<uint32_t>(pd.slot);
                h.mv_seq  = pd.seq;
                h.pair_last_seq = pd.seq;
                h.pair_last_fid = h.cap_fid;
                h.pair_last_seq12 = pd.seq12;
                h.pair_last_was_exact = true;
                h.pair_last_good_slot = pd.slot;
                h.pair_last_good_seq  = pd.seq;
                if (h.pair_proto_id == mgpu_pair_proto::kPairProtoV2) {
                    h.pair_watermark_key = pd.seq;
                    h.ring.pair_update_watermark(pd.seq, pd.seq12, pd.ms12, false);
                }
                got = true;
                if (std::strcmp(pd.reason, "pair_ts") == 0) {
                    dtr("pair_ts", h.cap_fid, h.pair_last_fid, 0);
                }
                ++h.n_pair_hit; ++h.n_pair_hit_total;
            } else if (pd.kind == mgpu_pair_proto::PairDecisionKind::FallbackLastSlot) {
                // v2 DEGRADED：miss 但有 last verified 槽（lock_frame 风格）：
                // 当前颜色 + 上一个验证成功的 MV/Depth 维持输出（OF 下一步提供
                // 更新运动场）；不推进 pair_last_seq/水位为 verified，重锚仍然生效。
                ++h.n_pair_degraded;
                h.cur_fallback_degraded = true;
                h.pair_last_was_exact = false;
                h.pair_last_seq12 = pd.seq12;
                h.mv_slot = static_cast<uint32_t>(pd.slot);
                h.mv_seq  = pd.seq;
                h.pair_last_fid = h.cap_fid;
                if (h.pair_proto != nullptr && h.pair_proto->reanchor_on_miss() && pd.reanchor) {
                    ++h.n_pair_reanchor;
                    if (pd.reanchor_key != 0ull) {
                        h.pair_watermark_key = pd.reanchor_key;
                        h.ring.pair_update_watermark(pd.reanchor_key, pd.seq12, pd.ms12, true);
                    } else {
                        h.ring.pair_update_watermark(0ull, pd.seq12, pd.ms12, true);
                    }
                }
                got = true;
                ++h.n_pair_hit; ++h.n_pair_hit_total;
                static uint64_t s_deg_logged = 0ull;
                if (static_cast<uint64_t>(h.n_pair_degraded) - s_deg_logged >= 30ull) {
                    s_deg_logged = static_cast<uint64_t>(h.n_pair_degraded);
                    std::printf("[pair2] v2 degraded reason=%s -> reuse last slot=%d seq=%llu (n=%llu)\n",
                                pd.reason, pd.slot, static_cast<unsigned long long>(pd.seq),
                                static_cast<unsigned long long>(h.n_pair_degraded));
                    std::fflush(stdout);
                }
            } else if (pd.kind == mgpu_pair_proto::PairDecisionKind::Duplicate) {
                ++h.n_pair_dup;
                if (drain_game(h)) { h.col_pre_drained = true; }
                { const double ti = now_ms(); Sleep(1);
                  h.loop_sum_idle += (now_ms() - ti); ++h.loop_idle_n; }
                return StageResult::Skip;
            } else {
                h.pair_last_was_exact = false;
                if (h.pair_proto != nullptr && h.pair_proto->reanchor_on_miss() && pd.reanchor) {
                    ++h.n_pair_reanchor;
                    if (pd.reanchor_key != 0ull) {
                        h.pair_watermark_key = pd.reanchor_key;
                        h.ring.pair_update_watermark(pd.reanchor_key, pd.seq12, pd.ms12, true);
                    } else {
                        h.ring.pair_update_watermark(0ull, pd.seq12, pd.ms12, true);
                    }
                    static uint64_t s_ra_logged = 0ull;
                    if (static_cast<uint64_t>(h.n_pair_reanchor) - s_ra_logged >= 60ull) {
                        s_ra_logged = static_cast<uint64_t>(h.n_pair_reanchor);
                        std::printf("[pair2] v2 miss reason=%s fid=%u ms12=%u -> reanchor wm=%llu (n=%llu)\n",
                                    pd.reason, h.cap_fid, pd.ms12,
                                    static_cast<unsigned long long>(pd.reanchor_key),
                                    static_cast<unsigned long long>(h.n_pair_reanchor));
                        std::fflush(stdout);
                    }
                }
            }
        }
        // ★ 2026-12-13（51 §7）：miss 按"**每个新颜色帧最多一次**"计。
        //   这段在等下一帧时是忙轮询（~36µs/迭代），原来每个迭代都 +1：
        //   一次 GPU 挂起就能记出 1.3 万~2.7 万次 miss（实际只错 ~30 帧），
        //   把 cum 的分母彻底污染（k=3 那轮 rate 已回到 100%、cum 却停在 1.88%）。
        if (!got) {
            const bool have_pub  = (h.sync != nullptr && h.sync->pub_seq != 0ull);
            const bool connected = h.sreg.connected(h.sess_member);
            // 颜色身份：优先 marker 读到的 frame_id；无 marker 时用抓取时间戳。
            const uint64_t colour_id = (h.cap_fid != 0u)
                ? static_cast<uint64_t>(h.cap_fid)
                : h.cap_qpc_ms;
            // 环里 publication 的 frame_id 范围：cap_fid 比最老的还老 ⇒ **陈旧交付**；
            // 比最新的还新 ⇒ **生产者还没发**（正常等待，下一拍就能配上）。两者都不是配对失败。
            uint64_t min_fid = ~0ull;
            uint64_t max_fid = 0ull;
            {
                const uint32_t nsl = h.ring.slots();
                for (uint32_t sIdx = 0; sIdx < nsl; ++sIdx) {
                    mgpu::fg::xm::XmFrameShared fm{};
                    if (!h.ring.frame_meta(sIdx, &fm)) { continue; }
                    if (fm.frame_id == 0ull) { continue; }
                    if (fm.frame_id < min_fid) { min_fid = fm.frame_id; }
                    if (fm.frame_id > max_fid) { max_fid = fm.frame_id; }
                }
            }
            const bool stale = (h.cap_fid != 0u) && (min_fid != ~0ull) &&
                               (static_cast<uint64_t>(h.cap_fid) < min_fid);
            const bool not_yet = (h.cap_fid != 0u) && (max_fid != 0ull) &&
                                 (static_cast<uint64_t>(h.cap_fid) > max_fid);
            if (have_pub && connected && s_miss_gate.allow(colour_id)) {
              if (stale) {
                ++h.n_pair_stale;
              } else if (not_yet) {
                ++h.n_pair_notyet;      // 正常等待：生产者还没发布这一帧
              } else {
                ++h.n_pair_miss; ++h.n_pair_miss_total;
                // 一次性诊断（前 40 次）：把"配不上"的三类原因分开。
                //   ① 没有任何槽的 seq12 == cap_fid&0xFFF  → marker/序号对不上；
                //   ② 有同 seq12 但 ms12 距离 > 120        → 时钟窗超了（挂起/掉帧）；
                //   ③ published <= pair_last_seq           → 这一帧已经消费过。
                static uint32_t s_diag_n = 0u;
                if (s_diag_n < 40u) {
                    ++s_diag_n;
                    const uint32_t seq12 = static_cast<uint32_t>(h.cap_fid & 0xFFFu);
                    const uint32_t ms12  = static_cast<uint32_t>(h.cap_qpc_ms & 0xFFFu);
                    int      same_seq = -1;
                    uint32_t best_ms  = 0xFFFFFFFFu;
                    uint64_t best_pub = 0ull;
                    const uint32_t nsl = h.ring.slots();
                    for (uint32_t sIdx = 0; sIdx < nsl; ++sIdx) {
                        mgpu::fg::xm::XmFrameShared fm{};
                        if (!h.ring.frame_meta(sIdx, &fm)) { continue; }
                        if (fm.frame_id == 0ull) { continue; }
                        if (static_cast<uint32_t>(fm.frame_id & 0xFFFu) != seq12) { continue; }
                        const uint32_t d = static_cast<uint32_t>(
                            mgpu_pair::ms12_distance(mgpu_pair::ms12_of(fm.qpc_ms), ms12));
                        if (d < best_ms) { best_ms = d; same_seq = static_cast<int>(sIdx); }
                        if (fm.frame_key > best_pub) { best_pub = fm.frame_key; }
                    }
                    const char* why = (same_seq < 0) ? "no_seq12"
                                    : (best_ms > 120u) ? "ms_win"
                                    : (best_pub <= h.pair_last_seq) ? "consumed"
                                                                    : "ambiguous";
                    std::printf("[pair] miss#%u why=%s fid=%u ms12=%u slot=%d d_ms=%u "
                                "pub=%llu last_seq=%llu nsl=%u\n",
                                s_diag_n, why, h.cap_fid, ms12, same_seq,
                                (same_seq < 0) ? 0u : best_ms,
                                static_cast<unsigned long long>(best_pub),
                                static_cast<unsigned long long>(h.pair_last_seq), nsl);
                }
              }   // else (!stale)
            }
        }
        // ★ 2026-12-11：配对成功也要走"取到新输入"的路径（原来只在 acquire_next 成功
        //   分支里清理 mv_starve1x ⇒ 启动时饿一下就会**永久停在 1X**，屏上表现为
        //   "FG 没了、帧率等于原生"，库的 present 同时返回 -4（缺 MV/Depth tag））。
        bool have_input = false;
        if (got) {
            have_input = true;
            h.pair_wait_run = 0u;
        } else if (h.cap_fid != 0u) {
            // ★ v2（WGC-anchor）：miss 不在这里等 MV（不拖移节拍）：本帧颜色丢弃，重锚已在上面写回，直接换下一张 WGC 帧。
            if (h.pair_proto != nullptr && h.pair_proto->miss_wait_iterations() == 0u) {
                ++h.n_pair_miss_v2;
                h.pair_last_fid = h.cap_fid;
                if (drain_game(h)) { h.col_pre_drained = true; }
                { const double ti = now_ms(); Sleep(1);
                  h.loop_sum_idle += (now_ms() - ti); ++h.loop_idle_n; }
                return StageResult::Skip;
            }
            // ★ 2026-12-16（颜色可能比 MV/Depth 发布快/慢 1 帧）：marker 配对失败时**绝不 acquire_next
            //   拿别的槽硬配**（那会拿 N+1 颜色配 N 的 MV → 重影/残影，且旧指标看不见）。
            //   在 ~20–40ms 内等这个 marker 对应的 publication 出现；仍没有就丢弃该颜色（不计错配呈现）。
            if (++h.pair_wait_run <= 400u) {
                { const double ti = now_ms(); Sleep(0);
                  h.loop_sum_idle += (now_ms() - ti); ++h.loop_idle_n; }
                return StageResult::Skip;
            }
            ++h.n_pair_fallback;          // 等不到（超时）→ 记失败并丢弃该颜色
            h.pair_wait_run = 0u;
            h.pair_last_fid = h.cap_fid;
            return StageResult::Skip;
        } else if (h.pair_proto != nullptr && !h.pair_proto->allow_timestamp_fallback()) {
            // v2 强制 WGC 鞋点：颜色无 marker/未匹配 → 丢弃当前颜色，绝不 acquire_next 猜槽。
            ++h.n_pair_miss_v2;
            if (drain_game(h)) { h.col_pre_drained = true; }
            { const double ti = now_ms(); Sleep(1);
              h.loop_sum_idle += (now_ms() - ti); ++h.loop_idle_n; }
            return StageResult::Skip;
        } else {
            have_input = h.ring.acquire_next(h.mv_slot, h.mv_seq, fid_mv);
        }
        if (!have_input) {
            ++h.n_ring_starve;
            ack_advance(h, h.ring.published());
            ++h.idle_ticks;
            if (!h.mv_starve1x) {
                // ★ 2026-12-15：阈值改为**时长**（≥120ms）。原来 60 个 Sleep(0) 循环只有 ~2ms，
                //   生产端一次瞬时落后（或配对 miss）就会切 1X 颜色；WGC 实时颜色比刚呈现的
                //   插值帧旧 1–2 帧 ⇒ 屏上表现为"画面突然回放上一两帧"。瞬时落后应该只是
                //   不呈现（等下一个 publication），真正的停发（菜单/加载）才切 1X。
                const uint64_t nowsr = GetTickCount64();
                if (h.mv_starve_run == 0u) { h.mv_starve_t0_ms = nowsr; }
                ++h.mv_starve_run;
                if (nowsr - h.mv_starve_t0_ms >= 120ull) {
                    h.mv_starve1x = true;
                    (void)nowsr;
                    // ★★ 2026-12-14（真机"开菜单冻 4–6 s / 卡死"的根因）：
                    //   1X **只关 enabled，不动 interp** —— SetNumInterpolatedFrames
                    //   会让 XeFG 重建资源（模型/描述符/历史），原来进菜单 set_interp(0)、
                    //   出菜单再 set_interp(k-1) ⇒ 每次开关菜单冻 4–6 s，与 present
                    //   竞态时直接卡死。OptiScaler 的 1X 也只调 SetEnabled。
                    h.fg1x_k = h.fg_k;
                    (void)h.fg.set_enabled(false);
                    std::printf("[host] ring starve -> 1X present colour (menu/loading), "
                                "interp KEPT at k=%d\n", h.fg1x_k);
                } else {
                    // ★ 2026-12-11：这里原来 `Sleep(1)`。供给被限帧器钉成 30.000 之后，
                    //   "等下一个 publication"就是关键路径上的最后一段余量（实测 take≈11ms）；
                    //   Sleep(1) 在 Windows 上可能睡 1~15ms ⇒ 一批就被推过格 ⇒ 丢批。
                    //   改成让出式轮询（不睡定时器），把方差压到微秒级。
                    { const double ti = now_ms(); Sleep(0);
                      h.loop_sum_idle += (now_ms() - ti); ++h.loop_idle_n; }
                    return StageResult::Skip;  // 阈值前短暂空转（约 60ms）
                }
            }
            // mv_starve1x：fall through 呈现颜色（present(sync) 自带节流）
        } else {
            h.mv_starve_run = 0;
            ++h.n_acq;   // 诊断：成功取到一帧（新输入）
            have_content = true;   // 有新 MV → 本 iteration 可以 present
            if (h.mv_starve1x) {
                h.mv_starve1x = false;
                {
                    const uint64_t nowsr = static_cast<uint64_t>(GetTickCount64());
                    const uint64_t dt = (h.mv_starve_t0_ms != 0ull && nowsr >= h.mv_starve_t0_ms)
                                            ? (nowsr - h.mv_starve_t0_ms) : 0ull;
                    std::printf("[host] ring resumed after starve (%llums) -> FG on\n",
                                static_cast<unsigned long long>(dt));
                    std::fflush(stdout);
                    h.mv_starve_t0_ms = 0ull;
                }
                (void)h.fg.set_enabled(true);
                // 只有目标 k 与"进 1X 时的 k"不同才改 interp（正常菜单开关 ⇒ 一次也不改）
                const uint32_t cfgk = (h.fg_k > 1) ? static_cast<uint32_t>(h.fg_k) : 1u;
                const uint32_t wask = (h.fg1x_k > 1) ? static_cast<uint32_t>(h.fg1x_k) : 1u;
                const bool need_int = (cfgk != wask);
                if (need_int) {
                    (void)h.fg.set_interp(cfgk > 1 ? (cfgk - 1u) : 0u);
                }
                std::printf("[host] ring resumed -> FG on (k=%u interp_changed=%d)\n",
                            cfgk, need_int ? 1 : 0);
            }
        }
        if (!h.mv_starve1x) {
        // 输入间隔：用**生产者时钟**（frame_qpc_us 差分）喂决策环
        {
            const double t_us = static_cast<double>(h.ring.frame_qpc_us(h.mv_slot));
            if (t_us > 0.0) {
                if (h.last_in_us > 0.0 && t_us > h.last_in_us) {
                    const double dt_ms = (t_us - h.last_in_us) / 1000.0;
                    // R3（§6.3.2 第 1 项）：**不在这里 push** —— h.iv_in 只允许呈现侧写，
                    //   采集侧写到 h.pf_in_dt_ms，随槽过河后由 present 推进环里。
                    h.pf_in_dt_ms = dt_ms;
                    // §5.1：**纯真实批间隔**（不做统计/EMA）——网格 = 这一批的真实时长 / k。
                    //   实测：内容 33~37fps 时中位/EMA 会滞后偏快 -> 拍频；真实值直通可消除。
                    //   2~120ms 之外视为 seek/hitch 异常，丢弃（保持上一个真实值）。
                    if (dt_ms >= 2.0 && dt_ms <= 120.0) {
                        h.meter_batch_us = dt_ms * 1000.0;
                        // trend：低频趋势(一阶低通 α=0.18) —— 跟输入速率慢趋势、滤掉逐帧抖动。
                        h.meter_trend_us = (h.meter_trend_us <= 0.0)
                            ? h.meter_batch_us
                            : (h.meter_trend_us + 0.40 * (h.meter_batch_us - h.meter_trend_us));
                    }
                }
                h.last_in_us = t_us;
            }
        }
        // producer 还没写完这个槽时不能读：但**绝不能把跨进程 fence 的未来值排进
        // GPU 队列** —— 生产者一旦掉到 Standalone 停发，这个值永远不会到达，
        // 整条 present 队列被挂死 1~2s ⇒ 驱动以 0x887A0001 移除设备（真机/本地都复现）。
        // 改成**有界 CPU 预等**（≤20ms）；等不到就把这一槽视为"没就绪"，
        // 让本批走 1X 直通（不计 mv 失败，只计 starve）。
        ID3D12Fence* sf = h.ring.fence(h.mv_slot);
        const uint64_t sfv = h.ring.fence_value(h.mv_slot);
        if (sf != nullptr && sfv != 0ull && !mgpu::fg::shared_fence_completed(sf, sfv)) {
            bool ready = false;
            // ★ 2026-12-19 P0（lock_frame 教训）：跨卡共享 fence 不用 GetCompletedValue；
            //   每次用新 event + SetEventOnCompletion 有界等待（3×20ms），确认后再读槽。
            for (int attempt = 0; attempt < 3 && !ready; ++attempt) {
                ready = mgpu::fg::shared_fence_wait(sf, sfv, 20u);
            }
            if (!ready) {
                // 槽没就绪：不排 GPU 等待，本批按"没有 MV"处理（颜色直通/1X）。
                // 这样 GPU 队列里永远只有一定能完成的提交。
                // ★ 2026-12-15：槽 fence 瞬时未就绪（生产端拷贝队列/跨卡传输偶发落后 >20ms）时，
                //   原来直接 `mv_starve1x = true` ⇒ 本批切 1X 呈现 WGC 实时颜色；那张颜色
                //   比刚呈现的插值帧旧 1–2 帧 ⇒ 观感就是"突然回放了一两帧"。
                //   ⇒ 先 Skip 重试（不呈现，保持上一帧在屏上）；连续 6 次（≈120ms）仍不就绪
                //   （生产端真的停发/菜单）才切 1X 颜色直通。
                ++h.sf_retry_run;
                static int told_sf = 0;
                if (told_sf < 3) { ++told_sf;
                    std::printf("[host] slot fence not ready (want=%llu) -> retry %u (skip)\n",
                                static_cast<unsigned long long>(sfv),
                                static_cast<unsigned>(h.sf_retry_run));
                    std::fflush(stdout);
                }
                if (h.sf_retry_run >= 6u) {
                    h.sf_retry_run = 0u;
                    h.mv_starve1x = true;
                    if (h.mv_starve_t0_ms == 0ull) { h.mv_starve_t0_ms = static_cast<uint64_t>(GetTickCount64()); }
                    std::printf("[host] slot fence stalled (want=%llu) -> 1X present colour\n",
                                static_cast<unsigned long long>(sfv));
                    std::fflush(stdout);
                } else {
                    { const double ti = now_ms(); Sleep(0);
                      h.loop_sum_idle += (now_ms() - ti); ++h.loop_idle_n; }
                    return StageResult::Skip;
                }
            } else {
                h.sf_retry_run = 0u;
            }
        }
        }   // end if (!h.mv_starve1x)
        }   // end if (!pub_stall)
    }
    if (h.game_mode) {
        // ★ present 节奏由"是否有新内容"驱动：新 MV(acquire 成功) 或 新颜色(got_col)。
        //   k=1 / 菜单直通：只有新颜色才 present（按颜色到达率=游戏原生帧率，不再按 CPU 循环
        //   速率重复陈旧颜色 → 消 over-present）；FG：acquire 成功即有新 MV → present。
        const double tdrain = now_ms();
        // ★ 2026-12-15：本迭代若已在重复守卫/配对 dup 分支 drain 到新颜色（含上一迭代
        //   Skip 前 drain 的 `h.col_pre_drained`），主路径直接消费它，不再重复 drain_game
        //   （否则 1:1 取帧时每批都白等 3×Sleep(1) 重试 + drainfail++）。
        const bool had_col = pre_drained_col || h.col_pre_drained;
        dtr("main_in", h.cap_fid, h.pair_last_fid, had_col ? 1 : 0);
        bool got_col = had_col;
        if (had_col) {
            h.col_pre_drained = false;
        } else if (lane_mode) {
            // lane：颜色已在 stage_capture 开头取得并与本批 MV/DP 配对；这里绝不推进到下一帧
            // ★ 2026-12-19：1X 下 predrain 可能没取到新颜色（onex 旁路）——已有过颜色帧时
            //   允许重复呈现上一帧；否则按“还没内容”处理，不准备未初始化颜色。
            got_col = (pre_drained_col || h.cap_frames > 0ull);
        } else {
            got_col = drain_game(h);
        }
        dtr("main_got", h.cap_fid, h.pair_last_fid, got_col ? 1 : 0);
        if (!pre_drained_col) { h.loop_sum_drain += (now_ms() - tdrain); }
        if (!got_col) { ++h.n_drain_fail; }
        if (got_col) { have_content = true; }
        if (!have_content) {
            ++h.idle_ticks;
            if (!h.mv_on && h.cap_frames == 0ull && (h.idle_ticks % 3000ull) == 1ull) {
                std::printf("[host] no frames from WGC yet - if the game is exclusive"
                            " fullscreen, switch it to borderless/windowed\n");
            }
            // ★★ 2026-12-13（**"卡住后切窗口才恢复"的根因**）：
            //   WGC 一旦不出帧（窗口被完全遮挡 / 切换桌面 / 驱动暂停合成），这里原本
            //   直接 `return Skip` ⇒ **完全不 Present**：
            //     · RTSS 读到 0（实测：Win+Alt 切出再切回就恢复 ⇒ DWM 重新合成让 WGC 出帧）；
            //     · 消费者不再推进 present，生产者 credit/心跳随之判"消费端不在"⇒ 停发
            //       ⇒ 双方互等，看起来就是"驱动超时/两边一起挂"。
            //   ⇒ 只要**已经呈现过至少一帧**，就继续按 vblank 重复呈现上一帧：
            //     呈现链保持活着、ack/credit 继续前进，WGC 一恢复就立刻接上真实新帧。
            //   （k=1 且从未抓到过帧时仍然 Skip —— 那说明游戏窗口根本没给内容。）
            if (h.frame > 0ull) {
                static bool s_told_rep = false;
                if (!s_told_rep) {
                    s_told_rep = true;
                    std::printf("[host] no new content -> repeat last frame "
                                "(keep present/credit alive)\n");
                    std::fflush(stdout);
                }
                ack_advance(h, h.ring.published());
                have_content = true;      // fall through：重复呈现上一帧
            } else {
                // ★★ 2026-12-13：完全没有内容时**每 1.5 s 说一次到底为什么**，
                //   不再静默冻结（RTSS=0 且无日志 = 最难查的现场）。
                static unsigned long long s_last_cry = 0ull;
                const unsigned long long nowc = GetTickCount64();
                if (nowc - s_last_cry > 1500ull) {
                    s_last_cry = nowc;
                    std::printf("[wgc] starved %.1fs (cap=%llu drain_fail=%llu ring_pub=%llu) "
                                "-> 源窗口不出帧：若被覆盖层完全遮挡，设 "
                                "MGPU_HOST_OVERLAY_INSET=8 露出边框\n",
                                static_cast<double>(h.idle_ticks) / 1000.0,
                                static_cast<unsigned long long>(h.cap_frames),
                                static_cast<unsigned long long>(h.n_drain_fail),
                                static_cast<unsigned long long>(h.ring.published()));
                    std::fflush(stdout);
                }
                { const double ti = now_ms(); Sleep(0);
                  h.loop_sum_idle += (now_ms() - ti); ++h.loop_idle_n; }
                return StageResult::Skip;
            }
        }
        if (trace_on) {
            std::printf("[trace] f=%llu drained cap=%llu idle=%llu\n",
                        static_cast<unsigned long long>(h.frame),
                        static_cast<unsigned long long>(h.cap_frames),
                        static_cast<unsigned long long>(h.idle_ticks));
        }
    } else {
        // 绝对时基：next 只按 period 前进，**不**用"睡醒时刻"重锚（否则超时会累加）。
        pace_until(next);
        const double t = now_ms();
        if (t - next > period) {
            // 落后超过一整拍（系统抢占/驱动抖动）：重锚一次，避免补帧 burst
            std::printf("[host] pacer: behind %.2fms -> re-anchor\n", t - next);
            next = t;
        }
        next += period;
    }
    return StageResult::Ok;      // 走到这里 = 本批有内容，继续 prepare/present
}

// ----------------------------------------------------------------------------
//  ★ 2026-12-19 MV/DP 验证采样（只在 MGPU_WGC_VERIFY_MVDP=1 时启用）：
//    在 prep_list 上把本批实际使用的 mvsrc/dpsrc 采样成 32x18 块（每块 8x8）copy 到
//    READBACK buffer；prep fence 完成后 Map 并写 wgc_verify_mvdp.csv。
// ----------------------------------------------------------------------------
// ★ 2026-12-19 MV/DP 验证采样（实现放在文件末尾，先声明）
bool verify_mvdp_record(HostCtx& h, ID3D12GraphicsCommandList* cl,
                        ID3D12Resource* mv, ID3D12Resource* dp);
void verify_mvdp_finish(HostCtx& h, uint64_t fence_val);

// ----------------------------------------------------------------------------
//  stage_prepare —— 准备面：双槽 allocator 复用等待 + prep 提交（convert/MV/HUDless）
//    §6.4-1 复用前等"两批前"的 prep_val-1；§6.4-5 sink A/B 交替 + q->Wait(f12,fv)；
//    §6.4-6 up2[flip&1] 双缓冲 + ready() 检查，失败必须 ack 并 skip 本帧。
// ----------------------------------------------------------------------------
// ★★ 2026-12-28：stage_prepare 里的 GPU fence 自旋等待分解（k=3 时 prepare=19.7ms 到底等在哪）
double g_prep_wait_alloc_ms = 0.0;   // prep 分配器复用前的 prep_fence 等待
// ★ 2026-12-28：stage_prepare 分段计时（定位 k=3 时 prepare 为何 10ms）
double g_pw_col_ms = 0.0;   // entry -> 颜色提交完成
double g_pc_alloc_ms = 0.0;  // prep: entry -> allocator/list reset 完
double g_pc_rec_ms   = 0.0;  // prep: colour_source->prepare + colour.convert
double g_pc_pf_ms    = 0.0;  // prep: try_colour_prefetch（下一帧颜色预取）
double g_pw_mid_ms = 0.0;   // 颜色 -> pf_q.fill 之前（MV/DP decode+up2 等）
double g_pw_tail_ms = 0.0;  // pf_q.fill -> return（预取/收尾）
double g_prep_wait_col_ms   = 0.0;   // 颜色槽复用前的 col_fence 等待

StageResult stage_prepare(LoopState& lc) {
    HostCtx& h = lc.h;
    double& t_prep0 = lc.t_prep0;
    double& t_prep1 = lc.t_prep1;
    // R3（§6.3.2 第 3/5 项）：k/fg1x 读主线程发布的快照；up2 的奇偶由**本侧**按批推进
    //   （present 只读槽里的 up_idx，所以两边天然同一张缓冲，不依赖 h.flip）。
    const uint32_t wg_k    = h.pf_k();
    const bool     wg_fg1x = h.pf_fg1x() || h.ring.unsupported();
    const uint32_t up_idx  = h.pf_up & 3u;
    // ★ 2026-12-23：repeat-last-frame 批（无新 publication）→ 保留上一帧 sink，
    //   不再 prepare/convert 颜色（prepare 会 no-op、convert 可能跑 WGC 路径写坏 sink）。
    const bool colour_repeat = h.colour_repeat;
    h.colour_repeat = false;

    // ★ 路线 A / M3：把**上一真帧**的低延迟 sleep 放到这里（producer 等待点之后、
    //   提交之前）。上游把"真帧 Present 里那部分每次都会有的 hold"搬到游戏读取输入
    //   之前的 sleep 点，这样面板上的呈现时刻不变、而输入延迟变小。
    //   proven=false：这是宿主自有的回退点（不是游戏自己的 XeLL/Reflex sleep），
    //   上游明确支持；没有上游接管时这次调用是空操作。
    if (h.upstream_pacing) { mgpu::fg::mfg_pacing_host::sleep_before_input(h.latency_proven); }
    // 路线 A / S0：关键路径分段计时（本迭代的 prep CPU 提交 / 提交+tag / Present）
    t_prep0 = now_ms();
    t_prep1 = t_prep0;
    const double t_pw0 = now_ms();
    double t_pw1 = 0.0, t_pw2 = 0.0;
    // ★ 2026-12-22（消费端 XeLL 分时 markers）：worker 在 prepare 开始分配 frame_id + SIMULATION_START。
    uint32_t xell_id = 0u;
    if (h.own_mode && h.own_presenter != nullptr && own_async_ready(h)) {
        auto* ownx = static_cast<mgpu::host::OwnPresenter*>(h.own_presenter);
        if (mgpu::host::own_presenter_xell_pace_on(ownx)) {
            xell_id = mgpu::host::own_presenter_xell_begin_batch(ownx);
        }
    }
    // ★ 后缓冲索引的读取搬到 stage_present（R0 时它在这里声明、却在呈现段用）：
    //   取的是"当前"后缓冲，两次调用之间没有 Present，值不变 —— 但所有权现在
    //   干净了（后缓冲/list 属于呈现侧，§3.2）。
    // ===== ① prep（COMPUTE 队列）：颜色 convert + MV/Depth 拷贝/上采样 =====
    //   搬到 prep 队列后，Present 那条 list 只剩 sink->后缓冲 + tag + Present，
    //   present 耗时不再被 ~7ms 的准备撑大（否则后续所有"是否阻塞"的结论都不干净）。
    bool mv_ok = true;
    bool hud_ok = false;      // R1：本帧是否真的产出了 hud.out（→ 呈现侧才 tag HUDLESS）
    bool ui8_ok = false;      // ★ 2026-12-28：本帧解出了游戏 UI（RGBA8）→ XeFG uiMode=2
    uint32_t ui8_buf_sel = 0u;
    // ★ 2026-12-22（并行拆分 Phase 2）：stream 颜色 decode 独立 q_col（与 q_prep 的 MV/DP decode 并行）；
    //   q_prep 在 Signal prep_fence 前 GPU-side Wait col_fence（join），呈现侧仍只等 prep_fence。
    static const bool s_split_dec = [] {
        const char* e = std::getenv("MGPU_SPLIT_DECODE");
        return !(e != nullptr && e[0] == '0');
    }();
    const bool split_col = s_split_dec && h.game_mode && h.colour_proto == 1u &&
                           h.colour_source != nullptr && h.q_col != nullptr &&
                           h.col_fence != nullptr && h.col_list[0] != nullptr;
    uint64_t col_val_batch = 0ull;
    if (h.game_mode || (h.mv_on && wg_k > 1)) {
        // 复用 prep allocator 前，确保两条前的 list 已跑完（双缓冲）
        if (h.prep_val >= 4ull && h.prep_fence != nullptr &&
            h.prep_fence->GetCompletedValue() < h.prep_val - 3ull) {
            const double t0 = now_ms();
            while (h.prep_fence->GetCompletedValue() < h.prep_val - 3ull &&
                   (now_ms() - t0) < 100.0) { Sleep(0); }
            g_prep_wait_alloc_ms += (now_ms() - t0);
        }
        const uint32_t pi = h.prep_idx & 3u;
        h.prep_idx = (h.prep_idx + 1u) & 1u;
        host_stage("prep-alloc-reset");
        (void)h.prep_alloc[pi]->Reset();
        (void)h.prep_list[pi]->Reset(h.prep_alloc[pi].Get(), nullptr);
        g_pc_alloc_ms += (now_ms() - t_pw0);
        if (!h.gt_prep.ready) {
            // 惰性初始化（host_init 里 prep 队列还没建）
            if (h.gt_prep.init(h.dev.Get(), h.q_prep.Get()) &&
                h.gt_pres.init(h.dev.Get(), h.queue.Get())) {
                if (h.q_col != nullptr) { (void)h.gt_col.init(h.dev.Get(), h.q_col.Get()); }
                std::printf("[host] gpu timer ready (freq=%llu col_timer=%d)\n",
                            static_cast<unsigned long long>(h.gt_prep.freq),
                            h.gt_col.ready ? 1 : 0);
            } else {
                std::printf("[host] gpu timer unavailable\n");
            }
            std::fflush(stdout);
        }
        // ★ 逐批关联键：publication frame_key（与 producer 的 frame_key / consumer 的 mv_seq 同源）
        const uint64_t batch_key = h.mv_seq;
        h.gt_prep.begin_frame();
        h.gt_prep.stamp(h.prep_list[pi].Get());          // [0] 起点
        // ★ V29（按流单独 fence）：槽 published 只代表编码完成；MV/DP 字节若由 DMA 拷贝
        //   （MGPU_MVDP_DMA=1 / COLOUR_DMA=1），在 q_prep 上先 GPU 等 data_fence 再解/拷。
        //   只等真正被 signal 过的值（data_fence!=0），不阻塞 CPU。
        if (h.mv_on && h.ring.slots() != 0u && h.mv_slot < h.ring.slots()) {
            mgpu::fg::xm::XmFrameShared fmv{};
            if (h.ring.frame_meta(h.mv_slot, &fmv) && fmv.data_fence != 0ull) {
                ID3D12Fence* df = h.ring.fence(h.mv_slot);
                if (df != nullptr &&
                    !mgpu::fg::shared_fence_completed(df, fmv.data_fence)) {
                    mgpu::fg::shared_fence_queue_wait(h.q_prep.Get(), df, fmv.data_fence);
                }
            }
        }
        // ★ L4（2026-12-11）：sink 是单缓冲，上一批的 sink→scratch 拷贝必须先落地，
        //   否则这次 convert 会覆盖它。**GPU 侧等待**（不是原来那次 CPU 等待）：
        //   worker 从此没有同步点，这正是 lock_frame `--input-copy-queue` 的形状。
        if (h.copy_val_pending != 0ull && h.copy_fence != nullptr) {
            h.q_prep->Wait(h.copy_fence.Get(), h.copy_val_pending);
        }
        if (h.game_mode && !colour_repeat) {
            bool col_done = false;
            if (split_col) {
                const uint32_t ci = h.col_idx & 3u;
                h.col_idx = (h.col_idx + 1u) & 3u;
                // ★ 2026-12-25（加固）：pf_ci 与当前 ci 不符（异常路径）→ 作废预取，走正常解码
                if (h.col_pf_ci >= 0 && h.col_pf_ci != static_cast<int>(ci)) {
                    h.col_pf_ci = -1;
                    if (h.colour_source != nullptr) { h.colour_source->prefetch_consume(); }
                }
                // ★ 2026-12-25（消费卡·颜色预取）：上一批末尾若已把本帧颜色解进 ci（col_pf_ci==ci），
                //   命中则直接复用（预取时已 commit sink），prep 列表只等那条 col_fence；不命中丢弃照旧解码。
                bool pf_hit = false;
                if (h.col_pf_ci == static_cast<int>(ci)) {
                    h.col_pf_ci = -1;
                    if (h.colour_source != nullptr && h.colour_source->prefetch_hit()) {
                        pf_hit = true;
                        h.colour_source->prefetch_commit(h);   // ★ 命中才把预取 sink 提交为当前 sink
                    }
                    if (h.colour_source != nullptr) { h.colour_source->prefetch_consume(); }
                }
                if (pf_hit) {
                    col_val_batch = h.col_slot_val[ci];
                    col_done = true;
                } else {
                if (h.col_slot_val[ci] != 0ull &&
                    h.col_fence->GetCompletedValue() < h.col_slot_val[ci]) {
                    const double t0 = now_ms();
                    while (h.col_fence->GetCompletedValue() < h.col_slot_val[ci] &&
                           (now_ms() - t0) < 100.0) { Sleep(0); }
                    g_prep_wait_col_ms += (now_ms() - t0);
                }
                if (h.col_alloc[ci] != nullptr && h.col_list[ci] != nullptr &&
                    SUCCEEDED(h.col_alloc[ci]->Reset()) &&
                    SUCCEEDED(h.col_list[ci]->Reset(h.col_alloc[ci].Get(), nullptr))) {
                    h.gt_col.begin_frame();
                    h.gt_col.stamp(h.col_list[ci].Get());
                    if (h.colour_source != nullptr) {
                        h.colour_source->prepare(h, h.col_list[ci].Get());
                    }
                    h.colour.convert(h.col_list[ci].Get(), h.q_col.Get());
                    h.gt_col.stamp(h.col_list[ci].Get());
                    h.gt_col.resolve(h.col_list[ci].Get(), batch_key);
                    if (SUCCEEDED(h.col_list[ci]->Close())) {
                        ID3D12CommandList* clc[1] = { h.col_list[ci].Get() };
                        host_stage("col-submit");
                        h.q_col->ExecuteCommandLists(1, clc);
                        ++h.col_val;
                        (void)h.q_col->Signal(h.col_fence.Get(), h.col_val);
                        h.col_slot_val[ci] = h.col_val;
                        col_val_batch = h.col_val;
                        col_done = true;
                    }
                }
                }
            }
            if (!col_done) {
                // ★ 2026-12-18：颜色来源准备（WGC: 空操作；stream: 槽 buffer -> bridge D3D12 纹理）
                {   const double tcr0 = now_ms();
                    if (h.colour_source != nullptr) {
                        h.colour_source->prepare(h, h.prep_list[pi].Get());
                    }
                    h.colour.convert(h.prep_list[pi].Get(), h.q_prep.Get());
                    g_pc_rec_ms += (now_ms() - tcr0);
                }
            }
            // ★ 2026-12-25（消费卡·颜色预取）：本帧颜色已提交 → 顺手把**下一帧** publication 的颜色
            //   解到下一张 sink（占下一个 ci 槽）；下一批 acquire 到同一 publication 就直接命中
            //   （本批命令为零），把 col_dec ≈1.5–1.8ms 移出批次关键路径。
            if (split_col && col_done && !h.frame_colour_only) {
                const double tpf0 = now_ms();
                (void)try_colour_prefetch(h);
                g_pc_pf_ms += (now_ms() - tpf0);
            }
        }
        t_pw1 = now_ms();
        g_pw_col_ms += (t_pw1 - t_pw0);
        h.gt_prep.stamp(h.prep_list[pi].Get());          // [1] convert 之后
        ID3D12Resource* cdump_mv = nullptr;
        ID3D12Resource* cdump_dp = nullptr;
        // ★ v6.1：dump 模式下即使 fg1x/starve（1X 采集）也照常解码 MV/Depth（只要原始输入）。
        const bool dump_cap = mgpu::host::cdump_enabled();
        if (h.mv_on && (wg_k > 1 || dump_cap) && (!wg_fg1x || dump_cap) &&
            (!h.mv_starve1x || dump_cap) && !h.frame_colour_only) {
            // v3 §27.10：prefetch 命中就直接用 pool（拷贝已在上帧空窗里做完），
            //   否则走 copy_to_local（槽 -> 本地副本）。两者都再联合上采样到输出尺寸。
            // ★ L5（2026-12-11）：预取有两种形态 ——
            //   · `pf_up2`：码流路径，上一批已把**下一槽**解码(+上采样)进 up2 的另一格
            //     ⇒ 本批完全不做这一步（decode/up2 都已在 present 窗口里跑完）
            //   · `pf_pool`：纹理路径，拷进 pool（原逻辑）
            ID3D12Resource* mvsrc = nullptr;
            ID3D12Resource* dpsrc = nullptr;
            // 预取的槽猜错了（生产者换序/跳过）⇒ 清 legacy 单槽标志（命中判定已改用多槽 pf_set）
            if (h.pf_valid && (h.pf_slot != h.mv_slot || h.pf_seq != h.mv_seq)) {
                ++h.pf_inval;
                h.pf_valid = false;
                h.pf_up2   = false;
            }
            // ★ 2026-12-25（消费卡加固）：多槽 keyed 命中（解码已进该槽 local）；过期项顺手清掉
            h.pf_set_prune(h.mv_seq);
            const bool hit_up2 = h.prefetch_on && h.pf_set_has(h.mv_slot, h.mv_seq);
            if (hit_up2) {
                ++h.pf_hit;
                h.pf_set_take(h.mv_slot, h.mv_seq);
                if (h.pf_valid && h.pf_slot == h.mv_slot && h.pf_seq == h.mv_seq) {
                    h.pf_valid = false;
                    h.pf_up2 = false;
                }
                mv_ok = true;
            } else if (h.prefetch_on && h.pf_valid && h.pf_slot == h.mv_slot &&
                       h.pf_seq == h.mv_seq) {
                ++h.pf_hit;
                mvsrc = h.mv_pool[h.pf_pool].Get();
                dpsrc = h.dep_pool[h.pf_pool].Get();
                h.pf_valid = false;                    // 只消费一次
            } else {
                // ★ 2026-12-12 对齐 lock_frame：解码目标 = **本槽**的 local（不再是奇偶环）。
                if (h.prefetch_on) { ++h.pf_miss; }
                mv_ok = h.ring.copy_to_local(h.mv_slot, h.prep_list[pi].Get(), h.mv_slot);
            }
            if (hit_up2 || mv_ok) {
                mvsrc = h.ring.mv_local_at(h.mv_slot);
                dpsrc = h.ring.depth_local_at(h.mv_slot);
            }
            // C-1：local 已是"传输尺寸"。★ 2026-12-12：**默认不再上采样**，把原生
            //   （可能更小的）MV/DP 直接交给 XeFG —— 对应 XeSS 的 fine/middle/coarse
            //   三档，4K 以上用 coarse 更快且观感无差（用户实测 Execute 成本明显下降）。
            //   `MGPU_MV_UPSCALE=1` 恢复旧的"放大回输出尺寸"行为。
            static const bool want_up = [] {
                const char* e = std::getenv("MGPU_MV_UPSCALE");
                return (e != nullptr) && (e[0] == '1');
            }();
            const bool need_up = want_up && (h.ssw != h.W || h.ssh != h.H);
            if (mv_ok && mvsrc != nullptr && dpsrc != nullptr && need_up) {
                h.up2[up_idx].record(h.prep_list[pi].Get(), mvsrc, h.ssw, h.ssh,
                                     dpsrc, h.ssw, h.ssh);
                mv_ok = h.up2[up_idx].ready();
                if (mv_ok) { mvsrc = h.up2[up_idx].mv(); dpsrc = h.up2[up_idx].dep(); }
            }
            if (mvsrc == nullptr || dpsrc == nullptr) { mv_ok = false; }
            if (mv_ok) {
                cdump_mv = mvsrc;
                cdump_dp = dpsrc;
                (void)verify_mvdp_record(h, h.prep_list[pi].Get(), mvsrc, dpsrc);
            }
            if (!mv_ok) {
        ++h.n_mv_fail;
                static int mvn = 0;
                if (mvn < 5) { ++mvn; std::printf("[host] MV/Depth copy+upscale failed -> skip frame\n"); }
            }
        }
        h.gt_prep.stamp(h.prep_list[pi].Get());          // [2] decode+up2 之后
        // HUDless 重建（v3 §27.8）：**在 prep 队列**上做（v3 的 A 侧），
        //   present 那条 list 只留 sink->后缓冲 + tag + Present。
        // ★ 2026-12-15：自持呈现 uiMode=NONE(1) 时 OwnPresenter 根本不消费 hudless
        //   （Execute 只在 uiMode=0/4 才传 hudless + uiComposition）⇒ 这条重建是纯浪费。
        //   真机 2077 实测 hud=2.0~5.5ms/批 显示卡 GPU，正好把 33.3ms 预算挤爆
        //   （exec 27~37ms + hud + copies ⇒ 掉 vblank）。这里按 presenter 的 uiMode 跳过。
        const bool own_wants_hud =
            (h.own_mode && h.own_presenter != nullptr)
                ? mgpu::host::own_presenter_wants_hudless(
                      static_cast<const mgpu::host::OwnPresenter*>(h.own_presenter))
                : true;
        if (own_wants_hud && h.tag_hudless && h.mv_on && wg_k > 1 && !wg_fg1x && !h.mv_starve1x &&
            !h.frame_colour_only &&
            h.hud.out != nullptr && h.ring.ui_valid(h.mv_slot) && h.colour.sink != nullptr) {
            ID3D12Resource* patch = h.ring.ui(h.mv_slot);
            if (patch != nullptr && h.ring.stream_codec(mgpu::fg::xm::kStreamUi)) {
                // ★ X1b：非 LUT 重建帧走“解码 + LUT 映射 + 重建”融合单 pass（共享槽 -> hud.out）
                static uint32_t s_ui_frame = 0u;
                static int s_ui_every = -1;
                if (s_ui_every < 0) {
                    int v = 4;
                    if (const char* e = std::getenv("MGPU_LUT_EVERY")) { v = std::atoi(e); }
                    s_ui_every = (v < 1) ? 1 : ((v > 8) ? 8 : v);
                }
                const bool ui_build = ((s_ui_frame++ % static_cast<uint32_t>(s_ui_every)) == 0u);
                if (!ui_build && h.lut.cur_lut_res() != nullptr &&
                    mgpu::fg::fr_decode_ui_final(h.prep_list[pi].Get(), h.dev.Get(), patch,
                                                 h.colour.sink.Get(), h.lut.cur_lut_res(),
                                                 h.hud.out.Get(), h.W, h.H)) {
                    hud_ok = true;
                    patch = nullptr;
                }
                if (patch != nullptr && !h.ui_local) {
                    D3D12_RESOURCE_DESC ud{};
                    ud.Dimension = D3D12_RESOURCE_DIMENSION_TEXTURE2D;
                    ud.Width = h.W; ud.Height = h.H;
                    ud.DepthOrArraySize = 1; ud.MipLevels = 1;
                    ud.Format = DXGI_FORMAT_R10G10B10A2_UNORM;
                    ud.SampleDesc.Count = 1;
                    ud.Layout = D3D12_TEXTURE_LAYOUT_UNKNOWN;
                    // ★ typed 解码要写 UAV：没有这个 flag，UAV 创建失败 → Dispatch 非法
                    //   → Execute 时 DXGI_ERROR_INVALID_CALL（2026-12-11 真机 device removed）。
                    ud.Flags = D3D12_RESOURCE_FLAG_ALLOW_UNORDERED_ACCESS;
                    D3D12_HEAP_PROPERTIES hp{};
                    hp.Type = D3D12_HEAP_TYPE_DEFAULT;
                    hp.CreationNodeMask = 1; hp.VisibleNodeMask = 1;
                    (void)h.dev->CreateCommittedResource(
                        &hp, D3D12_HEAP_FLAG_NONE, &ud, D3D12_RESOURCE_STATE_COMMON,
                        nullptr, IID_PPV_ARGS(&h.ui_local));
                }
                if (patch != nullptr && h.ui_local != nullptr &&
                    decode_codec_slot(h, h.prep_list[pi].Get(), patch,
                                      h.ui_local.Get(), h.W, h.H)) {
                    patch = h.ui_local.Get();
                    // ★ X1：LUT apply + hudless_reconstruct 融合成一个 pass，直接写 hud.out。
                    //   ui_build 帧强制重建 LUT（供后续 X1b 融合解码帧复用）。
                    if (h.lut.apply(h.dev.Get(), h.prep_list[pi].Get(), h.colour.sink.Get(),
                                    patch, h.W, h.H, h.hud.out.Get(), ui_build) != nullptr) {
                        hud_ok = true;
                        patch = nullptr;
                    } else if (ID3D12Resource* mapped = h.lut.apply(
                                   h.dev.Get(), h.prep_list[pi].Get(), h.colour.sink.Get(),
                                   patch, h.W, h.H)) {
                        patch = mapped;
                    }
                } else {
                    patch = nullptr;
                }
            }
            if (patch != nullptr) {
                h.hud.record(h.prep_list[pi].Get(), h.dev.Get(),
                             h.colour.sink.Get(), patch);
                hud_ok = true;    // R1：真的写了 hud.out → 呈现侧才 tag HUDLESS_COLOR
            }
        }
        // ★★ 2026-12-28：游戏 UI 原图（RGBA8_SRGB）→ XeFG uiMode=2 (BACKBUFFER_UITEXTURE)
        //   只有自持呈现且 uiMode==2 才做；解码目标 h.ui8_tex（W×H，RGBA8，UAV）
        ui8_ok = false;
        const uint32_t ubi = h.pf_up & 3u;
        {
            const int um = (h.own_mode && h.own_presenter != nullptr)
                ? mgpu::host::own_presenter_ui_mode(
                      static_cast<const mgpu::host::OwnPresenter*>(h.own_presenter))
                : 0;
            if (um == 2 && h.mv_on && wg_k > 1 && !wg_fg1x && !h.mv_starve1x &&
                !h.frame_colour_only && !colour_repeat &&
                h.ring.ui_valid(h.mv_slot) && h.colour.sink != nullptr) {
                ID3D12Resource* uslot = h.ring.ui(h.mv_slot);
                if (uslot != nullptr && h.ring.stream_codec(mgpu::fg::xm::kStreamUi)) {
                    if (!h.ui8_tex[ubi]) {
                        D3D12_RESOURCE_DESC ud{};
                        ud.Dimension = D3D12_RESOURCE_DIMENSION_TEXTURE2D;
                        ud.Width = h.W; ud.Height = h.H;
                        ud.DepthOrArraySize = 1; ud.MipLevels = 1;
                        ud.Format = DXGI_FORMAT_R8G8B8A8_UNORM;   // ★ UAV 不能建在 sRGB 上
                        ud.SampleDesc.Count = 1;
                        ud.Layout = D3D12_TEXTURE_LAYOUT_UNKNOWN;
                        ud.Flags = D3D12_RESOURCE_FLAG_ALLOW_UNORDERED_ACCESS;
                        D3D12_HEAP_PROPERTIES uh{};
                        uh.Type = D3D12_HEAP_TYPE_DEFAULT;
                        uh.CreationNodeMask = 1; uh.VisibleNodeMask = 1;
                        if (FAILED(h.dev->CreateCommittedResource(
                                &uh, D3D12_HEAP_FLAG_NONE, &ud, D3D12_RESOURCE_STATE_COMMON,
                                nullptr, IID_PPV_ARGS(&h.ui8_tex[ubi])))) {
                            h.ui8_tex[ubi].Reset();
                            static int told = 0;
                            if (told < 3) { ++told; std::printf("[host] ui8 tex alloc FAILED\n"); }
                        }
                    }
                    if (h.ui8_tex[ubi] && mgpu::fg::fr_decode_ui8(h.prep_list[pi].Get(), h.dev.Get(),
                                                                  uslot, h.ui8_tex[ubi].Get(), h.W, h.H)) {
                        ui8_ok = true;
                        ui8_buf_sel = ubi;
                    }
                }
            }
        }
        h.gt_prep.stamp(h.prep_list[pi].Get());          // [3] hudless/compose 之后
        h.gt_prep.resolve(h.prep_list[pi].Get(), batch_key);
        // ★ 2026-12-28（消费卡时间线，per-batch 每 8 批一行）：prep / pres 两段的 GPU 绝对时间（同卡同钟 ms）
        {
            static uint32_t s_tl = 0u;
            if ((++s_tl % 8u) == 0u) {
                double pm[16]{}, sm[16]{};
                uint64_t rawp[16]{}, raws[16]{};
                uint32_t pc = 0u, sc = 0u;
                uint64_t kp2 = 0ull, ks2 = 0ull;
                const bool okp = h.gt_prep.collect_ex(pm, &pc, &kp2, rawp);
                const bool oks = h.gt_pres.collect_ex(sm, &sc, &ks2, raws);
                const double fp = (h.gt_prep.freq != 0ull) ? static_cast<double>(h.gt_prep.freq) : 1.0;
                const double fs = (h.gt_pres.freq != 0ull) ? static_cast<double>(h.gt_pres.freq) : 1.0;
                if (okp || oks) {
                    std::printf("[%llu][gpu-tl] key_p=%llu prep=[%.3f..%.3f]ms key_s=%llu pres=[%.3f..%.3f]ms\n",
                                static_cast<unsigned long long>(GetTickCount64()),
                                static_cast<unsigned long long>(kp2),
                                (okp && pc >= 1u) ? (double)rawp[0] * 1000.0 / fp : 0.0,
                                (okp && pc >= 1u) ? (double)rawp[pc] * 1000.0 / fp : 0.0,
                                static_cast<unsigned long long>(ks2),
                                (oks && sc >= 1u) ? (double)raws[0] * 1000.0 / fs : 0.0,
                                (oks && sc >= 1u) ? (double)raws[sc] * 1000.0 / fs : 0.0);
                }
            }
        }

        {
            // 1 Hz：打印**两帧前**的分段 GPU 时间（每段 = 相邻两个 timestamp）
            const double tnow = now_ms();
            if (h.gt_last_log_ms == 0.0) {
                h.gt_last_log_ms = tnow;
            } else if (tnow - h.gt_last_log_ms >= 1000.0) {
                h.gt_last_log_ms = tnow;
                double pm[16]{};
                uint32_t pc = 0;
                double sm[16]{};
                uint32_t sc = 0;
                double cm[16]{};
                uint32_t cc = 0;
                uint64_t rawc[16]{}, rawp[16]{};
                uint64_t kc = 0, kp = 0;
                bool hc_ok = false;
                if (split_col) {
                    hc_ok = h.gt_col.collect_ex(cm, &cc, &kc, rawc);
                    if (hc_ok) {
                        std::printf("[%llu][gpu] col dec=%.2f ms (n=%u)\n",
                                    static_cast<unsigned long long>(GetTickCount64()),
                                    cm[0], cc);
                        mgpu::perf::stage_add("C", "col_dec", cm[0] * 1000.0);
                    }
                }
                std::printf("[%llu][gpu] pf call=%llu made=%llu hit=%llu miss=%llu "
                            "invalid=%llu nonew=%llu fwait=%llu busy=%llu (cum)\n",
                            static_cast<unsigned long long>(GetTickCount64()),
                            static_cast<unsigned long long>(h.pf_call),
                            static_cast<unsigned long long>(h.pf_made),
                            static_cast<unsigned long long>(h.pf_hit),
                            static_cast<unsigned long long>(h.pf_miss),
                            static_cast<unsigned long long>(h.pf_inval),
                            static_cast<unsigned long long>(h.pf_nonew),
                            static_cast<unsigned long long>(h.pf_fwait),
                            static_cast<unsigned long long>(h.pf_busy));
                const bool hp_ok = h.gt_prep.collect_ex(pm, &pc, &kp, rawp);
                if (hp_ok) {
                    // ★ 48：加 [ms] 前缀，便于和 `[own] gpu: exec` 按时间对齐看并发
                    std::printf("[%llu][gpu] prep conv=%.2f dec+up2=%.2f hud=%.2f ms (n=%u)\n",
                                static_cast<unsigned long long>(GetTickCount64()),
                                pm[0], (pc > 1u) ? pm[1] : 0.0, (pc > 2u) ? pm[2] : 0.0, pc);
                    // 55 §4：导出到 perf_stage.csv（消费者按**批**计：stamp 包住整批 prep 列表）
                    mgpu::perf::stage_add("C", "conv", pm[0] * 1000.0);
                    if (pc > 1u) { mgpu::perf::stage_add("C", "dec_up2", pm[1] * 1000.0); }
                    if (pc > 2u) { mgpu::perf::stage_add("C", "hud", pm[2] * 1000.0); }
                }
                // ★ 同卡（显示卡）跨队列对账：q_prep 在 prep list 之后 GPU Wait col_fence 才
                //   Signal prep_fence ⇒ 若 col 结束晚于 prep 结束，呈现侧被颜色 decode 拖住。
                //   col_tail = col_end - prep_end（>0 = 颜色在关键路径上；<0 = 颜色被 prep 隐藏）。
                if (hc_ok && hp_ok && kc != 0ull && kc == kp && pc > 0u &&
                    h.gt_col.freq != 0ull && h.gt_col.freq == h.gt_prep.freq &&
                    rawc[1] != 0ull && rawp[pc] != 0ull) {
                    const double f = static_cast<double>(h.gt_prep.freq);
                    const double c_end = static_cast<double>(rawc[1]) * 1000.0 / f;
                    const double p_end = static_cast<double>(rawp[pc]) * 1000.0 / f;
                    const double c_beg = static_cast<double>(rawc[0]) * 1000.0 / f;
                    const double p_beg = static_cast<double>(rawp[0]) * 1000.0 / f;
                    const double tail = c_end - p_end;
                    const double skew = c_beg - p_beg;
                    if (tail > -200.0 && tail < 200.0 && skew > -200.0 && skew < 200.0) {
                        std::printf("[%llu][gpu] join col_tail=%.2f col_skew=%.2f ms key=%llu "
                                    "(col_end-prep_end)\n",
                                    static_cast<unsigned long long>(GetTickCount64()),
                                    tail, skew, static_cast<unsigned long long>(kc));
                        mgpu::perf::stage_add("C", "col_tail", tail * 1000.0);
                        mgpu::perf::stage_add("C", "col_skew", skew * 1000.0);
                    }
                }
                if (h.gt_pres.collect(sm, &sc)) {
                    std::printf("[%llu][gpu] pres copy+tag=%.2f exec=%.2f ms (n=%u)\n",
                                static_cast<unsigned long long>(GetTickCount64()),
                                sm[0], (sc > 1u) ? sm[1] : 0.0, sc);
                    mgpu::perf::stage_add("C", "pres_copy", sm[0] * 1000.0);
                    if (sc > 1u) { mgpu::perf::stage_add("C", "pres_exec", sm[1] * 1000.0); }
                }
                std::fflush(stdout);
            }
        }
        // 2026-12-20: consumer-side dataset dump also for the WGC colour path (was only
        // wired in the stream-colour path). Dumps colour sink + decoded MV/depth (same batch).
        if (mgpu::host::cdump_enabled() &&
            !(cdump_mv != nullptr && cdump_dp != nullptr &&
              h.colour.sink != nullptr && !h.frame_colour_only &&
              h.ssw == h.W && h.ssh == h.H)) {
            static uint64_t s_skip_t = 0ull; static uint32_t s_skip_n = 0u;
            const uint64_t nowt = static_cast<uint64_t>(GetTickCount64());
            if (nowt - s_skip_t >= 1000ull) {
                s_skip_t = nowt; ++s_skip_n;
                if (s_skip_n <= 5u) {
                    std::printf("[dumpC] skip frame: mv=%p dp=%p sink=%p colonly=%d ssw=%ux%u W=%ux%u "
                                "mv_on=%d wg_k=%d fg1x=%d starve=%d proto=%u\\n",
                                static_cast<void*>(cdump_mv), static_cast<void*>(cdump_dp),
                                static_cast<void*>(h.colour.sink.Get()), h.frame_colour_only ? 1 : 0,
                                h.ssw, h.ssh, h.W, h.H, h.mv_on ? 1 : 0, static_cast<int>(wg_k),
                                wg_fg1x ? 1 : 0, h.mv_starve1x ? 1 : 0, h.colour_proto);
                    std::fflush(stdout);
                }
            }
        }
        if (mgpu::host::cdump_enabled() &&
            cdump_mv != nullptr && cdump_dp != nullptr &&
            h.colour.sink != nullptr && !h.frame_colour_only &&
            h.ssw == h.W && h.ssh == h.H) {
            // ★ v6：WGC 路径补 frame 元数据（此前只有 stream 颜色源会 note_meta ⇒ WGC dump
            //   的 fNNNNNN_frame.bin 缺失）。含 XmFrameShared 全部字段 + sl_raw 原始快照。
            {
                mgpu::fg::xm::XmFrameShared fmd{};
                if (h.ring.frame_meta(h.mv_slot, &fmd)) {
                    mgpu::host::cdump_note_keys(fmd.rec_key_mv, fmd.rec_key_dp, fmd.pres_key);
                    mgpu::host::cdump_note_colour_fr(false);
                    mgpu::host::cdump_note_meta(&fmd, static_cast<uint32_t>(sizeof(fmd)));
                }
            }
            mgpu::host::cdump_frame(h.dev.Get(), h.q_prep.Get(), h.prep_list[pi].Get(),
                                    h.colour.sink.Get(), cdump_mv, cdump_dp,
                                    h.W, h.H, static_cast<uint32_t>(DXGI_FORMAT_R10G10B10A2_UNORM),
                                    h.mv_seq);
        }
        (void)h.prep_list[pi]->Close();
        ID3D12CommandList* pl[1] = { h.prep_list[pi].Get() };
        host_stage("prep-submit");
        h.q_prep->ExecuteCommandLists(1, pl);
        ++h.prep_val;
        // join：颜色 decode 在 q_col 并发；prep_fence 必须等两者都完成才 signal（呈现侧无需改）
        if (col_val_batch != 0ull && h.col_fence != nullptr) {
            (void)h.q_prep->Wait(h.col_fence.Get(), col_val_batch);
        }
        (void)h.q_prep->Signal(h.prep_fence.Get(), h.prep_val);
        mgpu::host::cdump_commit(h.prep_fence.Get(), h.prep_val);
        verify_mvdp_finish(h, h.prep_val);   // ★ 验证实验：等 prep fence 完成读回 MV/DP 采样
        t_prep1 = now_ms();   // S0：prep 的 CPU 提交到此结束
    }
    // ---- R1/R2：把本批的"呈现依据"一次性落进 PrepSlot，并交给深度 1 交接 ----
    //   ★ 呈现侧从这里之后**不再读** colour.sink / up2[flip&1] / mv_seq / mv_slot /
    //     prep_val / ui_valid —— 那些值可能已经属于下一批（R3 起是另一个线程在改）。
    //   tag_mv 与上面 MV/Depth 上采样的判据**同源**，避免两侧各算一次而漂移（§6.4-6）。
    //   ★ fill() 会**阻塞到呈现侧上一次 release**（深度 1 的不变量 I1）：
    //     present 没做完之前不允许准备下一批 —— 这正是 v2 的 prepared ring 缺的纪律。
    if (xell_id != 0u && h.own_presenter != nullptr) {
        // SIMULATION_END：本批 prep（convert/MV/DP 解码）结束，准备进 own 记录/Execute。
        mgpu::host::own_presenter_xell_marker(
            static_cast<mgpu::host::OwnPresenter*>(h.own_presenter), xell_id, 1u);
    }
    {
        PrepSlot s{};
        s.xell_id  = xell_id;
        s.epoch    = h.layout_epoch.load(std::memory_order_relaxed);
        s.mv_slot  = h.mv_slot;
        s.mv_seq   = h.mv_seq;
        s.sink     = h.colour.sink.Get();
        s.up_idx    = up_idx;
        s.prev_slot = h.prev_mv_slot;     // ★ 上一真帧槽号（previous MV/Depth）
        s.fallback_degraded = h.cur_fallback_degraded;
        // ★ 2026-12-23：colour-only（菜单/FG off）批不推进 prev_mv_slot —— 否则菜单结束
        //   后第一批 FG 的 prev_slot 指向一个从没解过 MV/DP 的菜单槽。
        if (!h.frame_colour_only) { h.prev_mv_slot = h.mv_slot; }
        h.pf_up   = (h.pf_up + 1u) & 3u;   // 深度 2：up2 用 4 格环
        s.prep_val = h.prep_val;
        s.tag_mv   = (h.mv_on && wg_k > 1 && !wg_fg1x && !h.mv_starve1x && !h.frame_colour_only && !colour_repeat);
        s.colour_only = colour_repeat || h.frame_colour_only;
        s.hud_ok   = hud_ok;
        s.ui8_ok   = ui8_ok;
        s.ui8_buf  = ui8_buf_sel;
        s.mv_ok    = mv_ok;
        // R3 数据通道（§6.3.2 第 1/2/4 项）：采集侧才有的三个事实随槽过河。
        // ★ 2026-12-23：colour-only 帧不带输入间隔（菜单期不算 FG 输入节拍）。
        s.in_dt_ms = h.frame_colour_only ? 0.0 : h.pf_in_dt_ms;
        h.pf_in_dt_ms = 0.0;          // 只消费一次（否则同一批间隔会被重复计入）
        s.batch_us = h.meter_batch_us;
        s.trend_us = h.meter_trend_us;
        s.starve1x = h.mv_starve1x || h.frame_colour_only;
        // ⚠ 2026-12-10 回滚：把记录/提交放到 worker 与库的 Present 并发写后缓冲
        //   ⇒ 库正在轮转 k 个缓冲，我们同时往里画 → 画面错乱/疯狂闪烁（真机复现）。
        //   所以记录仍留在 presenter（见 stage_present 的 `!sl.submitted` 分支）。
        // ★ S2（2026-12-11）：ours 模式下记录（colour→scratch + Execute）在 **worker** 完成。
        //   它不碰链的后缓冲（只用 sink 与自己的 scratch），所以不会和 presenter 并发写。
        if (h.own_mode && h.own_presenter != nullptr) {
            // ★★ 2026-12-22（方案 A，docs/rewrite/71 §3）：`MGPU_OWN_ASYNC=1` 且环已建 →
            //   颜色+MV/DP 就绪（pickup）后立刻 acquire 槽 → A → B(Execute) → submit；
            //   presenter 只按 120Hz 门控逐帧 copy+Present（不再等批网格才开始 Execute）。
            const bool async_here = own_async_ready(h) &&
                mgpu::host::own_presenter_async_on(
                    static_cast<const mgpu::host::OwnPresenter*>(h.own_presenter));
            if (async_here) {
                const StageResult ra = stage_record_own_async(lc, s);
                if (ra == StageResult::Quit) { return StageResult::Quit; }
            } else {
                s.own_real = h.own_batch & 3u;   // 深度 2：realTex 4 格环
                ++h.own_batch;
                // ★ 只做 A 段（sink→realTex 拷贝）；B 段（XeFG Execute）搬到 presenter，
                //   与该批 4 次 Present 严格串行（39 §16）。
                const StageResult rs = stage_record_own(lc, s, /*do_exec=*/false);
                if (rs == StageResult::Quit) { return StageResult::Quit; }
                // ★ 2026-12-22（MGPU_OWN_EXEC_WORKER=1）：B 段也在这里做 ⇒ batch N+1 的 Execute
                //   在 presenter 展示批 N 的 28ms 内跑完（GPU 提前 1 批），presenter 只做 copy+Present。
                if (own_exec_worker_on()) {
                    const StageResult re = stage_record_own(lc, s, /*do_exec=*/true);
                    if (re == StageResult::Quit) { return StageResult::Quit; }
                }
            }
        }
        if (t_pw1 == 0.0) { t_pw1 = now_ms(); }
        t_pw2 = now_ms();
        g_pw_mid_ms += (t_pw2 - t_pw1);
        if (!h.pf_q.fill(s)) { return StageResult::Quit; }   // 已在 Closing（退出路径）
    }
    // ★ mv_ok（缺 MV 不能喂 XeFG）的处置搬到**呈现侧**：本帧交了槽就必须被消费掉，
    //   否则深度 1 会永久堵住下一批（§6.4-6 的"失败必须 ack 并 skip"）。
    // ★ v3 §27.10（R3-第7项）：本批 prep **提交之后**、present 期间，把"下一槽"预拷进另一台 pool。
    //   原来是 present 成功后立刻做 —— 那里动 prep_alloc/prep_list 是**越界所有权**（§3.2）。
    //   放在本批 prep 提交之后 ⇒ 在 q_prep 上排在其后，GPU 仍在 present 期间把它跑完（与原来同一空窗）。
    // ★ v3 §27.10：Present 成功后立刻把**下一槽**拷进另一台 pool ——
    //   它在 prep 队列的空窗里跑完，下一帧的 prep 就不再占关键路径。
    if (h.mv_on && h.prefetch_on && wg_k > 1 && !h.pf_valid && !h.frame_colour_only &&
        !h.ring.stream_codec(mgpu::fg::xm::kStreamMv) &&
        !h.ring.stream_codec(mgpu::fg::xm::kStreamDepth)) {
        const uint32_t ns = h.ring.slots();
        if (ns > 0u) {
            const uint32_t nslot = (h.mv_slot + 1u) % ns;
            ID3D12Fence* pfs = h.ring.fence(nslot);
            // ★ 2026-12-19 修复：预取前必须确认槽元数据就是**下一帧**（frame_key == mv_seq+1）
            //   且该帧 fence 已完成；否则槽里可能是 16 帧前的旧帧（旧 fence 已完成）或正被
            //   producer 覆写（半写数据）→ 预取旧/撕裂 MV/DP，下批新帧命中它造成画面异常。
            bool pf_ok = false;
            uint64_t pf_key = 0ull;
            uint64_t pf_pub = 0ull;
            {
                mgpu::fg::xm::XmFrameShared pfm{};
                const bool mok = h.ring.frame_meta(nslot, &pfm);
                if (mok && pfm.published != 0ull && h.mv_seq != ~0ull &&
                    pfm.frame_key == (h.mv_seq + 1ull) &&
                    pfs != nullptr &&
                    mgpu::fg::shared_fence_completed(pfs, mgpu::fg::xm::data_fence_of(pfm))) {
                    // 二次读回，防止检查期间 producer 正在覆写同一槽（防撕裂）
                    mgpu::fg::xm::XmFrameShared pfm2{};
                    pf_ok = h.ring.frame_meta(nslot, &pfm2) &&
                            pfm2.frame_key == pfm.frame_key &&
                            pfm2.published == pfm.published &&
                            pfm2.data_fence == pfm.data_fence;
                    pf_key = pfm.frame_key;
                    pf_pub = mgpu::fg::xm::data_fence_of(pfm);
                    static const bool s_pfdbg = [] {
                        const char* e = std::getenv("MGPU_PF_DEBUG");
                        return e != nullptr && e[0] == '1';
                    }();
                    if (s_pfdbg) {
                        static uint64_t s_n = 0ull;
                        ++s_n;
                        if (s_n <= 20ull || (s_n % 100ull) == 0ull) {
                            std::printf("[pfdbg] tex nslot=%u slot=%u key=%llu fid=%llu pub=%llu mv_seq=%llu last_seq=%llu ok=%d\n",
                                        nslot, h.mv_slot,
                                        static_cast<unsigned long long>(pfm.frame_key),
                                        static_cast<unsigned long long>(pfm.frame_id),
                                        static_cast<unsigned long long>(pfm.published),
                                        static_cast<unsigned long long>(h.mv_seq),
                                        static_cast<unsigned long long>(h.pair_last_seq),
                                        pf_ok ? 1 : 0);
                            std::fflush(stdout);
                        }
                    }
                }
            }
            if (pf_ok) {
                const uint32_t pfp = (h.pf_pool == 0u) ? 1u : 0u;
                const uint32_t pi2 = h.prep_idx & 3u;
                if (SUCCEEDED(h.prep_alloc[pi2]->Reset()) &&
                    SUCCEEDED(h.prep_list[pi2]->Reset(h.prep_alloc[pi2].Get(), nullptr))) {
                    ID3D12GraphicsCommandList* cl2 = h.prep_list[pi2].Get();
                    auto bar2 = [&](ID3D12Resource* r, D3D12_RESOURCE_STATES a,
                                    D3D12_RESOURCE_STATES b2) {
                        if (r == nullptr || a == b2) { return; }
                        D3D12_RESOURCE_BARRIER t2{};
                        t2.Type = D3D12_RESOURCE_BARRIER_TYPE_TRANSITION;
                        t2.Transition.pResource = r;
                        t2.Transition.Subresource =
                            D3D12_RESOURCE_BARRIER_ALL_SUBRESOURCES;
                        t2.Transition.StateBefore = a;
                        t2.Transition.StateAfter  = b2;
                        cl2->ResourceBarrier(1, &t2);
                    };
                    auto cp2 = [&](ID3D12Resource* src, ID3D12Resource* dst) {
                        if (src == nullptr || dst == nullptr) { return; }
                        D3D12_TEXTURE_COPY_LOCATION s2{};
                        s2.pResource = src;
                        s2.Type = D3D12_TEXTURE_COPY_TYPE_SUBRESOURCE_INDEX;
                        s2.SubresourceIndex = 0;
                        D3D12_TEXTURE_COPY_LOCATION d2{};
                        d2.pResource = dst;
                        d2.Type = D3D12_TEXTURE_COPY_TYPE_SUBRESOURCE_INDEX;
                        d2.SubresourceIndex = 0;
                        const D3D12_BOX box{ 0, 0, 0, h.ssw, h.ssh, 1 };
                        cl2->CopyTextureRegion(&d2, 0, 0, 0, &s2, &box);
                    };
                    ID3D12Resource* mvs = h.ring.mv(nslot);
                    ID3D12Resource* dps = h.ring.depth(nslot);
                    bool ok = (mvs != nullptr && dps != nullptr);
                    if (ok) {
                        bar2(mvs, D3D12_RESOURCE_STATE_COMMON,
                             D3D12_RESOURCE_STATE_COPY_SOURCE);
                        bar2(dps, D3D12_RESOURCE_STATE_COMMON,
                             D3D12_RESOURCE_STATE_COPY_SOURCE);
                        bar2(h.mv_pool[pfp].Get(), D3D12_RESOURCE_STATE_COMMON,
                             D3D12_RESOURCE_STATE_COPY_DEST);
                        bar2(h.dep_pool[pfp].Get(), D3D12_RESOURCE_STATE_COMMON,
                             D3D12_RESOURCE_STATE_COPY_DEST);
                        cp2(mvs, h.mv_pool[pfp].Get());
                        cp2(dps, h.dep_pool[pfp].Get());
                        bar2(h.mv_pool[pfp].Get(), D3D12_RESOURCE_STATE_COPY_DEST,
                             D3D12_RESOURCE_STATE_COMMON);
                        bar2(h.dep_pool[pfp].Get(), D3D12_RESOURCE_STATE_COPY_DEST,
                             D3D12_RESOURCE_STATE_COMMON);
                        bar2(mvs, D3D12_RESOURCE_STATE_COPY_SOURCE,
                             D3D12_RESOURCE_STATE_COMMON);
                        bar2(dps, D3D12_RESOURCE_STATE_COPY_SOURCE,
                             D3D12_RESOURCE_STATE_COMMON);
                    }
                    (void)cl2->Close();
                    if (ok) {
                        ID3D12CommandList* ls2[1] = { cl2 };
                        // ★ 2026-12-19 P0：GPU 侧顺序等待 producer 槽 fence（不是靠 GetCompletedValue）
                        mgpu::fg::shared_fence_queue_wait(h.q_prep.Get(), pfs, pf_pub);
                        h.q_prep->ExecuteCommandLists(1, ls2);
                        ++h.prep_val;
                        (void)h.q_prep->Signal(h.prep_fence.Get(), h.prep_val);
                        h.pf_valid = true;
                        h.pf_slot  = nslot;
                        h.pf_seq   = pf_key;
                        h.pf_pool  = pfp;
                        h.pf_up2   = false;      // 纹理槽路径：命中的是 pool，不是 up2
                    }
                }
            }
        }
    }
    // ★ L5（2026-12-11，对齐 lock_frame 的 `--prefetch-inputs`）：**码流路径**的预取。
    //   上一块只服务纹理槽（pool）。canonical 是码流，所以这里把"下一槽"的解码
    //   （+需要时的上采样）记录到 q_prep 上，落在本批 prep 之后 ⇒ 在 present 的
    //   一整个批窗口里跑完；下一批命中就直接用 up2 的另一格，不再 decode/up2。
    //   · 只在**已发布**时预取（CPU 判定）；没发布就跳过，避免 GPU 侧把头堵住。
    //   · 目标格 = `h.pf_up & 1`（= 下一批的 up_idx）；本批 Execute 读的是另一格。
    if (h.mv_on && h.prefetch_on && wg_k > 1 && !h.pf_valid && !h.pf_up2 && !wg_fg1x &&
        !h.mv_starve1x && !h.frame_colour_only && h.ssw > 0u && h.ssh > 0u &&
        !(h.colour_source != nullptr && h.colour_source->packet_paired()) &&
        (h.ring.stream_codec(mgpu::fg::xm::kStreamMv) ||
         h.ring.stream_codec(mgpu::fg::xm::kStreamDepth))) {
        const uint32_t ns = h.ring.slots();
        const uint32_t nslot = (ns > 1u) ? ((h.mv_slot + 1u) % ns) : 0u;
        ID3D12Fence* pfs = (ns > 1u) ? h.ring.fence(nslot) : nullptr;
        // ★ 2026-12-19 修复：同纹理路径——预取槽必须是**下一帧**且 fence 已完成，二次读回防撕裂
        bool pf_ok = false;
        uint64_t pf_key = 0ull;
        uint64_t pf_pub = 0ull;
        {
            mgpu::fg::xm::XmFrameShared pfm{};
            const bool mok = h.ring.frame_meta(nslot, &pfm);
            if (mok && pfm.published != 0ull && h.mv_seq != ~0ull &&
                pfm.frame_key == (h.mv_seq + 1ull) &&
                pfs != nullptr &&
                mgpu::fg::shared_fence_completed(pfs, mgpu::fg::xm::data_fence_of(pfm))) {
                mgpu::fg::xm::XmFrameShared pfm2{};
                pf_ok = h.ring.frame_meta(nslot, &pfm2) &&
                        pfm2.frame_key == pfm.frame_key &&
                        pfm2.published == pfm.published &&
                        pfm2.data_fence == pfm.data_fence;
                pf_key = pfm.frame_key;
                pf_pub = mgpu::fg::xm::data_fence_of(pfm);
                static const bool s_pfdbg = [] {
                    const char* e = std::getenv("MGPU_PF_DEBUG");
                    return e != nullptr && e[0] == '1';
                }();
                if (s_pfdbg) {
                    static uint64_t s_n = 0ull;
                    ++s_n;
                    if (s_n <= 20ull || (s_n % 100ull) == 0ull) {
                        std::printf("[pfdbg] codec nslot=%u slot=%u key=%llu fid=%llu pub=%llu mv_seq=%llu last_seq=%llu ok=%d\n",
                                    nslot, h.mv_slot,
                                    static_cast<unsigned long long>(pfm.frame_key),
                                    static_cast<unsigned long long>(pfm.frame_id),
                                    static_cast<unsigned long long>(pfm.published),
                                    static_cast<unsigned long long>(h.mv_seq),
                                    static_cast<unsigned long long>(h.pair_last_seq),
                                    pf_ok ? 1 : 0);
                        std::fflush(stdout);
                    }
                }
            }
        }
        if (pf_ok) {
            const uint32_t npar = h.pf_up & 3u;          // 下一批的 up2 格
            const uint32_t pi3  = h.prep_idx & 3u;
            if (SUCCEEDED(h.prep_alloc[pi3]->Reset()) &&
                SUCCEEDED(h.prep_list[pi3]->Reset(h.prep_alloc[pi3].Get(), nullptr))) {
                ID3D12GraphicsCommandList* cl3 = h.prep_list[pi3].Get();
                // ★ 对齐 lock_frame：预取也是写**目标槽自己**的 local，所以命中判定只看槽号。
                const bool ok = h.ring.copy_to_local(nslot, cl3, nslot);
                // ★ 2026-12-20：只有显式开了 MGPU_MV_UPSCALE=1 才做 up2 上采样（与 stage_prepare
                //   的 want_up 同口径）；默认关时在 DLSS 上采样档（ssw!=W）原逻辑仍每帧
                //   记录 up2 计算 —— 纯浪费 GPU（且上采样结果无人消费）。
                static const bool s_want_up = [] {
                    const char* e = std::getenv("MGPU_MV_UPSCALE");
                    return (e != nullptr) && (e[0] == '1');
                }();
                const bool need_up = s_want_up && (h.ssw != h.W || h.ssh != h.H);
                if (ok && need_up) {
                    h.up2[npar].record(cl3, h.ring.mv_local_at(nslot), h.ssw, h.ssh,
                                       h.ring.depth_local_at(nslot), h.ssw, h.ssh);
                }
                (void)cl3->Close();
                if (ok) {
                    ID3D12CommandList* ls3[1] = { cl3 };
                    // ★ 2026-12-19 P0：GPU 侧顺序等待 producer 槽 fence
                    mgpu::fg::shared_fence_queue_wait(h.q_prep.Get(), pfs, pf_pub);
                    h.q_prep->ExecuteCommandLists(1, ls3);
                    ++h.prep_val;
                    (void)h.q_prep->Signal(h.prep_fence.Get(), h.prep_val);
                    h.pf_valid = true;
                    h.pf_up2   = true;                   // 命中判定用
                    h.pf_slot  = nslot;
                    h.pf_seq   = pf_key;
                    h.pf_pool  = 0u;
                    static bool told_pf = false;
                    if (!told_pf) {
                        told_pf = true;
                        std::printf("[host] L5 prefetch: codec path, slot %u -> up2[%u]"
                                    " (decoded during the present window)\n", nslot, npar);
                        std::fflush(stdout);
                    }
                }
            }
        }
    }
    if (t_pw2 != 0.0) { g_pw_tail_ms += (now_ms() - t_pw2); }
    return StageResult::Ok;
}

// ----------------------------------------------------------------------------
//  R3 worker（= FSR3 的 interpolationThread）：只做 capture + prepare，
//  然后把深度 1 的槽交给呈现侧。**不碰** alloc/list、网格、fg.present（§3.2）。
//  退出：pf_quit，或队列 Closing（present 侧 Quit / 段结束都会 close）。
// ----------------------------------------------------------------------------
// ★ 2026-12-23（P1.1）：独立 fence 探针线程 —— 不被 worker 排队/轮询污染地测 Δfence：
//   每 ~0.5ms 扫环里最新 publication，等它的槽 fence 完成 → 记 (完成时刻 − fm.qpc_us)，
//   32 帧中位/p90 写 DfSync::phase_fence_*（producer 用它算 lead = Δfence + prep + margin）。
void fence_probe_loop(LoopState& lc) {
    HostCtx& h = lc.h;
    struct Pend { uint64_t key = 0ull; uint32_t slot = 0u; uint64_t pub = 0ull; uint64_t qpc = 0ull; bool done = true; } pend;
    uint32_t ring[32]{};
    uint32_t rn = 0u, ri = 0u;
    while (!h.pf_quit.load(std::memory_order_relaxed)) {
        pace_until_ns(qpc_ns_now() + 500000);
        if (h.mv_on == false) { continue; }
        const uint32_t ns = h.ring.slots();
        if (ns < 2u) { continue; }
        uint64_t bestk = 0ull; uint32_t bs = 0u; mgpu::fg::xm::XmFrameShared bf{};
        for (uint32_t s2 = 0u; s2 < ns; ++s2) {
            mgpu::fg::xm::XmFrameShared fm{};
            if (!h.ring.frame_meta(s2, &fm)) { continue; }
            if (fm.published == 0ull || fm.frame_key == 0ull || fm.qpc_us == 0ull) { continue; }
            if (fm.frame_key > bestk) { bestk = fm.frame_key; bs = s2; bf = fm; }
        }
        if (bestk == 0ull) { continue; }
        if (pend.key != bestk) {
            // ★ V31（P1 相位 PLL + V29 按流 fence）：探针要等**数据就绪**的槽 fence 值
            //   （data_fence = 编码完成后的 DMA/拷贝完成；无 DMA 时退化为 published）。
            //   否则 Δfence 只量到编码完成，lead 会少算 DMA 那 ~7ms（数据晚到 → under/slip）。
            pend.key = bestk; pend.slot = bs;
            pend.pub = mgpu::fg::xm::data_fence_of(bf);
            pend.qpc = bf.qpc_us; pend.done = false;
        }
        if (!pend.done) {
            ID3D12Fence* f = h.ring.fence(pend.slot);
            if (f != nullptr && mgpu::fg::shared_fence_completed(f, pend.pub)) {
                const uint64_t now = qpc_us();
                if (now > pend.qpc) {
                    const uint64_t d = now - pend.qpc;
                    if (d > 500ull && d < 40000ull) {
                        ring[ri] = static_cast<uint32_t>(d);
                        ri = (ri + 1u) & 31u;
                        if (rn < 32u) { ++rn; }
                        uint32_t tmp[32];
                        for (uint32_t k = 0u; k < rn; ++k) { tmp[k] = ring[k]; }
                        for (uint32_t k = 1u; k < rn; ++k) {
                            const uint32_t v = tmp[k];
                            int j = static_cast<int>(k) - 1;
                            while (j >= 0 && tmp[j] > v) { tmp[j + 1] = tmp[j]; --j; }
                            tmp[j + 1] = v;
                        }
                        const uint32_t p50 = tmp[rn / 2u];
                        const uint32_t p90 = tmp[(rn * 9u) / 10u];
                        if (h.sync != nullptr) {
                            h.sync->phase_fence_p50_us = p50;
                            h.sync->phase_fence_p90_us = p90;
                            h.sync->phase_fence_n = rn;
                            MemoryBarrier();
                            ++h.sync->phase_fence_gen;
                        }
                    }
                }
                pend.done = true;
            }
        }
    }
}

void worker_loop(LoopState& lc) {
    HostCtx& h = lc.h;
    // ★★ 2026-12-13（**结构化拆解**）：worker 每批 20ms 里到底花在哪。
    //   room   = 等队列空位（主线程没消费 ⇒ 深度不够）
    //   capture= drain_game（WGC 取帧 + marker + colour.update）
    //   prepare= 解码记录 + fill（推队列）
    //   1 Hz 打印 `[wf]`，用于判断"等颜色 vblank" vs "队列/锁"。
    static double s_room = 0.0, s_cap = 0.0, s_prep = 0.0, s_t_last = 0.0;
    static uint64_t s_n = 0;
    auto nowms = [] { return static_cast<double>(GetTickCount64()); };
    for (;;) {
        if (h.pf_quit.load(std::memory_order_relaxed)) { break; }
        // 2026-12-25 (Wuchang deadlock): refresh the consumer heartbeat from the worker thread
        //   too -- the presenter main loop can block waiting for the first frame, and the
        //   producer refuses to publish while hb_consumer_ms looks stale.
        if (h.sync != nullptr) {
            h.sync->hb_consumer_ms = static_cast<uint64_t>(GetTickCount64());
            MemoryBarrier();
        }
        // ★ 2026-12-26（86 §4-1）：呈现侧 in-proc canvas 重建的暂停点 ——
        //   stage_present 置 rebuild_pause 后等这里写 rebuild_parked；暂停期间 worker 不碰
        //   capture/prepare/ring/presenter（呈现侧才能安全销毁/重建链与 XeFG context）。
        //   心跳在上面照常刷新，避免重建那几百 ms 内 producer 判 consumer 过期。
        if (h.rebuild_pause.load(std::memory_order_acquire)) {
            h.rebuild_parked.store(true, std::memory_order_release);
            while (h.rebuild_pause.load(std::memory_order_acquire) &&
                   !h.pf_quit.load(std::memory_order_relaxed)) {
                if (h.sync != nullptr) {
                    h.sync->hb_consumer_ms = static_cast<uint64_t>(GetTickCount64());
                    MemoryBarrier();
                }
                Sleep(1);
            }
            h.rebuild_parked.store(false, std::memory_order_release);
            if (h.pf_quit.load(std::memory_order_relaxed)) { break; }
            // 重建期间 ring/布局也可能已变（producer re-layout）：放行后先按最新 anchor 判断重开
        }
        // ★ 2026-12-26（85 §15 / P3 增强）：bus worker 在 Active 之前不碰 ring/发布槽/录制（standby/热备空转）
        if (host_bus_worker_on() && !host_bus_active()) { Sleep(1); continue; }
        // ★ 2026-12-19（动态尺寸）：worker 线程检测生产者重排版（MV/DP 尺寸变化）并重开
        //   ring 映射；与 presenter 的 stage_record_own 在 ring_mu 上互斥。
        host_maybe_reinit_ring(h);
        const double t0 = nowms();
        // ★ 深度 2：先等"有房间"再动手（prep 会写 sink/up2，不能和正在呈现的那批撞）
        if (!h.pf_q.wait_room()) { h.pf_quit.store(true); h.pf_q.close(); break; }
        const double t1 = nowms();
        StageResult r = stage_capture(lc);
        const double t2 = nowms();
        if (r == StageResult::Quit) { h.pf_quit.store(true); h.pf_q.close(); break; }
        if (r == StageResult::Skip) {
            s_room += (t1 - t0); s_cap += (t2 - t1); ++s_n;
            if (t2 - s_t_last >= 1000.0) {
                s_t_last = t2;
                std::printf("[wf] n=%llu room=%.1fms capture=%.1fms prepare=0.0ms (skip)\n",
                            static_cast<unsigned long long>(s_n),
                            s_n ? s_room / s_n : 0.0, s_n ? s_cap / s_n : 0.0);
                std::fflush(stdout);
                s_room = s_cap = s_prep = 0.0; s_n = 0;
            }
            continue;
        }
        r = stage_prepare(lc);
        const double t3 = nowms();
        s_room += (t1 - t0); s_cap += (t2 - t1); s_prep += (t3 - t2); ++s_n;
        if (t3 - s_t_last >= 1000.0) {
            s_t_last = t3;
            {
                extern double g_prep_wait_alloc_ms, g_prep_wait_col_ms;
                std::printf("[wf] n=%llu room=%.1fms capture=%.1fms prepare=%.1fms"
                            " (wait_alloc=%.1f wait_col=%.1f | prep col=%.1f mid=%.1f tail=%.1f"
                            " | cap pf=%.1f acq=%.1f | pc alloc=%.1f rec=%.1f pf=%.1f per-batch ms)\n",
                            static_cast<unsigned long long>(s_n),
                            s_n ? s_room / s_n : 0.0, s_n ? s_cap / s_n : 0.0,
                            s_n ? s_prep / s_n : 0.0,
                            s_n ? g_prep_wait_alloc_ms / s_n : 0.0,
                            s_n ? g_prep_wait_col_ms / s_n : 0.0,
                            s_n ? g_pw_col_ms / s_n : 0.0,
                            s_n ? g_pw_mid_ms / s_n : 0.0,
                            s_n ? g_pw_tail_ms / s_n : 0.0,
                            s_n ? g_cap_pf_ms / s_n : 0.0,
                            s_n ? g_cap_acq_ms / s_n : 0.0,
                            s_n ? g_pc_alloc_ms / s_n : 0.0,
                            s_n ? g_pc_rec_ms / s_n : 0.0,
                            s_n ? g_pc_pf_ms / s_n : 0.0);
                g_pw_col_ms = g_pw_mid_ms = g_pw_tail_ms = 0.0;
                g_cap_pf_ms = g_cap_acq_ms = 0.0;
                g_pc_alloc_ms = g_pc_rec_ms = g_pc_pf_ms = 0.0;
                g_prep_wait_alloc_ms = 0.0; g_prep_wait_col_ms = 0.0;
            }
            std::fflush(stdout);
            s_room = s_cap = s_prep = 0.0; s_n = 0;
        }
        if (r == StageResult::Quit) { h.pf_quit.store(true); h.pf_q.close(); break; }
    }
}

// ---- MV/DP verify helpers (originally declared above) ----
constexpr uint32_t kMvdpGw = 32u, kMvdpGh = 18u, kMvdpB = 8u;
constexpr uint32_t kMvdpRw = kMvdpGw * kMvdpB;   // 256
constexpr uint32_t kMvdpRh = kMvdpGh * kMvdpB;   // 144
constexpr uint32_t kMvdpPitch = kMvdpRw * 4u;    // 1024
constexpr uint32_t kMvdpBytes = kMvdpPitch * kMvdpRh;
float mvdp_half_to_f32(uint16_t h) {
    const uint32_t sg = (h >> 15) & 1u, e = (h >> 10) & 0x1Fu, mm = h & 0x3FFu;
    float v;
    if (e == 0u) { v = (static_cast<float>(mm) / 1024.0f) * 6.103515625e-5f; }
    else if (e == 31u) { v = 65504.0f; }
    else { v = (1.0f + static_cast<float>(mm) / 1024.0f) * std::pow(2.0f, static_cast<float>(e) - 15.0f); }
    return (sg != 0u) ? -v : v;
}
struct MvdpVerify {
    bool inited = false, on = false, pending = false;
    int every = 5, maxn = 600, seen = 0, n = 0;
    ComPtr<ID3D12Resource> rb_mv, rb_dp;
    FILE* fp = nullptr;
    uint32_t vfid = 0;
    uint64_t vkey = 0, vqpc = 0;
    float vout = 0.0f;
};
MvdpVerify& mvdp() { static MvdpVerify s; return s; }

bool verify_mvdp_prepare(HostCtx& h) {
    MvdpVerify& v = mvdp();
    if (v.inited) { return v.on; }
    v.inited = true;
    const char* e = std::getenv("MGPU_WGC_VERIFY_MVDP");
    v.on = (e != nullptr) && (e[0] == '1');
    if (!v.on) { return false; }
    if (const char* ev = std::getenv("MGPU_WGC_VERIFY_EVERY")) { int q = std::atoi(ev); if (q > 0) v.every = q; }
    if (const char* em = std::getenv("MGPU_WGC_VERIFY_MAX")) { int q = std::atoi(em); if (q > 0) v.maxn = q; }
    D3D12_HEAP_PROPERTIES hp{}; hp.Type = D3D12_HEAP_TYPE_READBACK;
    D3D12_RESOURCE_DESC bd{}; bd.Dimension = D3D12_RESOURCE_DIMENSION_BUFFER;
    bd.Width = kMvdpBytes; bd.Height = 1; bd.DepthOrArraySize = 1; bd.MipLevels = 1;
    bd.Format = DXGI_FORMAT_UNKNOWN; bd.SampleDesc.Count = 1;
    bd.Layout = D3D12_TEXTURE_LAYOUT_ROW_MAJOR;
    if (FAILED(h.dev->CreateCommittedResource(&hp, D3D12_HEAP_FLAG_NONE, &bd,
            D3D12_RESOURCE_STATE_COMMON, nullptr, IID_PPV_ARGS(&v.rb_mv))) ||
        FAILED(h.dev->CreateCommittedResource(&hp, D3D12_HEAP_FLAG_NONE, &bd,
            D3D12_RESOURCE_STATE_COMMON, nullptr, IID_PPV_ARGS(&v.rb_dp)))) {
        v.on = false; return false;
    }
    char path[1024] = "wgc_verify_mvdp.csv";
    if (const char* dir = std::getenv("MGPU_LOG_DIR")) {
        if (dir != nullptr && dir[0] != '\0') std::snprintf(path, sizeof(path), "%s\\wgc_verify_mvdp.csv", dir);
    }
    v.fp = std::fopen(path, "w");
    if (v.fp != nullptr) {
        std::printf("[host] wgc verify mvdp -> %s\n", path); std::fflush(stdout);
        std::fprintf(v.fp, "fid,frame_key,qpc_ms,out_hz");
        for (uint32_t i = 0; i < kMvdpGw * kMvdpGh; ++i) {
            std::fprintf(v.fp, ",mu%u,mv%u,dp%u", i, i, i);
        }
        std::fputc('\n', v.fp);
    }
    return true;
}

static void mvdp_bar(ID3D12GraphicsCommandList* cl, ID3D12Resource* r,
                      D3D12_RESOURCE_STATES a, D3D12_RESOURCE_STATES b) {
    if (r == nullptr || a == b) { return; }
    D3D12_RESOURCE_BARRIER t{}; t.Type = D3D12_RESOURCE_BARRIER_TYPE_TRANSITION;
    t.Transition.pResource = r; t.Transition.Subresource = D3D12_RESOURCE_BARRIER_ALL_SUBRESOURCES;
    t.Transition.StateBefore = a; t.Transition.StateAfter = b;
    cl->ResourceBarrier(1, &t);
}
static void mvdp_copy_grid(ID3D12GraphicsCommandList* cl, ID3D12Resource* src,
                           ID3D12Resource* rb, DXGI_FORMAT fmt) {
    D3D12_RESOURCE_DESC sd = src->GetDesc();
    if (sd.Width < kMvdpB || sd.Height < kMvdpB) { return; }
    D3D12_TEXTURE_COPY_LOCATION sc{};
    sc.pResource = src; sc.Type = D3D12_TEXTURE_COPY_TYPE_SUBRESOURCE_INDEX; sc.SubresourceIndex = 0;
    D3D12_TEXTURE_COPY_LOCATION dc{};
    dc.pResource = rb; dc.Type = D3D12_TEXTURE_COPY_TYPE_PLACED_FOOTPRINT;
    dc.PlacedFootprint.Offset = 0;
    dc.PlacedFootprint.Footprint.Format = fmt;
    dc.PlacedFootprint.Footprint.Width = kMvdpRw;
    dc.PlacedFootprint.Footprint.Height = kMvdpRh;
    dc.PlacedFootprint.Footprint.Depth = 1;
    dc.PlacedFootprint.Footprint.RowPitch = kMvdpPitch;
    for (uint32_t gy = 0; gy < kMvdpGh; ++gy) {
        for (uint32_t gx = 0; gx < kMvdpGw; ++gx) {
            const double fx = (static_cast<double>(gx) + 0.5) / static_cast<double>(kMvdpGw);
            const double fy = (static_cast<double>(gy) + 0.5) / static_cast<double>(kMvdpGh);
            UINT cx = static_cast<UINT>(fx * static_cast<double>(sd.Width));
            UINT cy = static_cast<UINT>(fy * static_cast<double>(sd.Height));
            if (cx + kMvdpB > sd.Width) { cx = sd.Width - kMvdpB; }
            if (cy + kMvdpB > sd.Height) { cy = sd.Height - kMvdpB; }
            const D3D12_BOX box{ cx, cy, 0u, cx + kMvdpB, cy + kMvdpB, 1u };
            cl->CopyTextureRegion(&dc, gx * kMvdpB, gy * kMvdpB, 0u, &sc, &box);
        }
    }
}
bool verify_mvdp_record(HostCtx& h, ID3D12GraphicsCommandList* cl,
                        ID3D12Resource* mv, ID3D12Resource* dp) {
    MvdpVerify& s = mvdp();
    if (!verify_mvdp_prepare(h)) { return false; }
    if (!s.on || cl == nullptr || mv == nullptr || dp == nullptr || s.pending || s.n >= s.maxn) { return false; }
    const float out_now = h.out_meas_last.load(std::memory_order_relaxed);
    const bool stable = (h.fg_k >= 2) && (out_now >= 118.0f) && (out_now <= 124.0f);
    const bool take = stable && ((s.seen++ % s.every) == 0);
    if (!take) { return false; }
    mvdp_bar(cl, mv, D3D12_RESOURCE_STATE_NON_PIXEL_SHADER_RESOURCE, D3D12_RESOURCE_STATE_COPY_SOURCE);
    mvdp_bar(cl, dp, D3D12_RESOURCE_STATE_NON_PIXEL_SHADER_RESOURCE, D3D12_RESOURCE_STATE_COPY_SOURCE);
    mvdp_copy_grid(cl, mv, s.rb_mv.Get(), DXGI_FORMAT_R16G16_FLOAT);
    mvdp_copy_grid(cl, dp, s.rb_dp.Get(), DXGI_FORMAT_R32_FLOAT);
    mvdp_bar(cl, mv, D3D12_RESOURCE_STATE_COPY_SOURCE, D3D12_RESOURCE_STATE_NON_PIXEL_SHADER_RESOURCE);
    mvdp_bar(cl, dp, D3D12_RESOURCE_STATE_COPY_SOURCE, D3D12_RESOURCE_STATE_NON_PIXEL_SHADER_RESOURCE);
    s.pending = true;
    s.vfid = h.cap_fid;
    s.vkey = h.pair_last_seq;
    s.vqpc = h.cap_qpc_ms;
    s.vout = out_now;
    return true;
}

void verify_mvdp_finish(HostCtx& h, uint64_t fence_val) {
    MvdpVerify& v = mvdp();
    if (!v.pending || !v.on) { return; }
    if (h.prep_fence != nullptr) {
        const double t0 = now_ms();
        while (h.prep_fence->GetCompletedValue() < fence_val && (now_ms() - t0) < 200.0) { Sleep(0); }
        if (h.prep_fence->GetCompletedValue() < fence_val) { v.pending = false; return; }
    }
    void* pmv = nullptr; void* pdp = nullptr;
    if (FAILED(v.rb_mv->Map(0, nullptr, &pmv)) || FAILED(v.rb_dp->Map(0, nullptr, &pdp)) ||
        pmv == nullptr || pdp == nullptr) { v.pending = false; return; }
    if (v.fp != nullptr) {
        std::fprintf(v.fp, "%u,%llu,%llu,%.2f", v.vfid,
                     static_cast<unsigned long long>(v.vkey),
                     static_cast<unsigned long long>(v.vqpc), v.vout);
        for (uint32_t gy = 0; gy < kMvdpGh; ++gy) {
            for (uint32_t gx = 0; gx < kMvdpGw; ++gx) {
                double su = 0.0, sv = 0.0, sd = 0.0;
                for (uint32_t y = 0; y < kMvdpB; ++y) {
                    const uint8_t* mrow = static_cast<const uint8_t*>(pmv) +
                        static_cast<size_t>(gy * kMvdpB + y) * kMvdpPitch;
                    const uint8_t* drow = static_cast<const uint8_t*>(pdp) +
                        static_cast<size_t>(gy * kMvdpB + y) * kMvdpPitch;
                    for (uint32_t x = 0; x < kMvdpB; ++x) {
                        const size_t off = static_cast<size_t>(gx * kMvdpB + x) * 4u;
                        const uint16_t* hp = reinterpret_cast<const uint16_t*>(mrow + off);
                        su += static_cast<double>(mvdp_half_to_f32(hp[0]));
                        sv += static_cast<double>(mvdp_half_to_f32(hp[1]));
                        float df = 0.0f; std::memcpy(&df, drow + off, 4u);
                        sd += static_cast<double>(df);
                    }
                }
                std::fprintf(v.fp, ",%.6f,%.6f,%.6f", su / 64.0, sv / 64.0, sd / 64.0);
            }
        }
        std::fputc('\n', v.fp);
        if ((v.n & 7) == 0) { std::fflush(v.fp); }
    }
    v.rb_mv->Unmap(0, nullptr);
    v.rb_dp->Unmap(0, nullptr);
    v.pending = false;
    ++v.n;
}


}  // namespace mgpu::host
