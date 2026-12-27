// ============================================================================
//  mgpu_xessmfg / runtime / host_pacing_win.cpp
//
//  stage_pacing —— **控制面**：
//    · 生产者重排版探测（必须在 FSM 之前）
//    · 三态机 1X/MEASURE/RUN + k 决策（V2 的 vsync 带环 / 34 的 k_gear 回退）
//    · pace / credit 发布（生产端限帧器的唯一输入）
//    · 会话心跳、输入诊断
//  这一层**不下发任何 GPU 命令**，也不碰网格：它只决定"k 和 cap 应该是多少"。
// ============================================================================
#include "mgpu/runtime/host_ctx.h"
#include "mgpu/fg/xefg_scene_detour_win.h"
#include "mgpu/runtime/k_capacity.h"   // MEASURE 辅助棘轮（k_from_measure）
#include "mgpu/runtime/k_selector.h"   // ★ 动态 MFG 选择器（OptiScaler XeFG_DynamicCount 等效）
#include "mgpu/runtime/own_presenter_win.h"   // ★ P0 埋点：exec_ms 读取
#include "mgpu/runtime/trace_sink.h"          // ★ P0 埋点：事件/每批 trace（env 默认关）
#include "mgpu/transport/fg_link.h"           // ★ 2026-12-23（76）：FgLink epoch 门控

namespace mgpu::host {

// ★ 2026-12-24（P0-3）：FgGovernor 在场时 FG 态以 FgLink 为权威（DfSync.fg_* 由 host_sync_fg_from_link
//   同步；worker 启动瞬间也不会因为旧 DfSync.fg_enabled=0 进入 want1x）。无 governor（旧 fakerFG /
//   harness/capture）时保持旧 DfSync 判定。
static bool host_fg_authority(HostCtx& h) {
    (void)h;
    mgpu::fg::FgLink* l = mgpu::fg::fg_link_open();
    return mgpu::fg::fg_link_valid(l) && l->game_pid != 0u;
}
static bool host_want1x_now(HostCtx& h) {
    // ★ 2026-12-25（84 §13.4 第 2 条）：事件总线 worker → 1X 由 EvStreamPause/Resume 决定，
    //   不再看 FgLink/DfSync（1X 保活期间不退出、不写 hb dead mark）。
    if (mgpu::host::host_bus_worker_on()) { return mgpu::host::host_bus_paused(); }
    if (host_fg_authority(h)) {
        const mgpu::fg::FgLink* l = mgpu::fg::fg_link_open();
        const uint32_t we = host_worker_epoch();
        bool on = host_fg_link_fg_on() && host_fg_link_user_enabled();
        if (we != 0u && (l->game_epoch != we || l->req_epoch != we)) { on = false; }
        return !on;
    }
    return (h.sync != nullptr &&
            h.sync->fg_valid == mgpu::kDfFgFlagValid &&
            h.sync->fg_enabled == 0u);
}

// ★ 2026-12-21（V4）：新状态机 CeilingSelector 开关（env MGPU_K_CEILING=1）
static bool host_k_ceiling_on() {
    static const bool v = [] {
        const char* e = std::getenv("MGPU_K_CEILING");
        // ★ V22：默认开启（稳定上线）；MGPU_K_CEILING=0 回退旧路径
        return !(e != nullptr && e[0] == '0');
    }();
    return v;
}

// ★ 2026-12-19（动态尺寸）：生产者重排版（DLSS 档位/输出分辨率切换 → MV/DP 尺寸变化）
//   检测与 ring 重开。调用方：PF 线程时由 worker_loop 每轮调用（与 presenter 的
//   stage_record_own 用 ring_mu 互斥，避免 shutdown/init 撞到呈现侧正在用的资源）；
//   单线程模式下由 stage_pacing 调用。
void host_maybe_reinit_ring(HostCtx& h) {
    if (!h.game_mode || !h.mv_on) { return; }
    const double tr = now_ms();
    // ★ 2026-12-20：200ms 节流太长 —— 生产端 re-layout 后到我们检测到的这段时间里，
    //   FG 仍在用旧环（旧档位尺寸/旧 MV）配新颜色执行 Execute ⇒ 切换瞬间出现
    //   “两帧分属不同档位”的错配插值帧（用户观察到的切换伪影）。降到 8ms（≈每批）：
    //   poll_reinit 只是比较 anchor generation，命中才真正重开，开销可忽略。
    if (tr - static_cast<double>(h.reinit_ms) < 8.0) { return; }
    h.reinit_ms = static_cast<uint64_t>(tr);
    bool did = false;
    {
        std::lock_guard<std::recursive_mutex> lk(h.ring_mu);
        did = h.ring.poll_reinit(h.dev.Get());
    }
    if (!did) { return; }
    // ★ 2026-12-24（P2 poll_reinit 失败窗口）：init 失败时 shutdown 已把 slots_ 清 0；旧 prev/槽号全部
    //   失效，先作废呈现侧缓存并在下一拍重试（不让旧 slot 指针/尺寸继续被使用）。
    if (h.ring.slots() == 0u) {
        h.pf_valid = false;
        h.pf_up2 = false;
        h.pf_set_clear();
        h.own_prev_invalid.store(true, std::memory_order_relaxed);
        h.pair_last_seq = 0ull;
        h.pair_last_fid = 0u;
        h.pair_last_seq12 = 0u;
        h.pair_last_good_slot = -1;
        h.prev_mv_slot = 0u;
        h.mv_slot = 0u;
        std::printf("[host] ring re-init failed (0 slots) -> retry next tick\n");
        std::fflush(stdout);
        return;
    }
    // ★ 2026-12-23（切档/重排）：ring 已重开 —— 颜色源（stream）里指向旧映射/旧槽的
    //   缓存必须作废（WGC 源与环无关，on_layout_reset 是空操作）。
    if (h.colour_source != nullptr) { h.colour_source->on_layout_reset(h); }
    h.col_pf_ci = -1;   // ★ 2026-12-25：颜色预取的 col_list 槽标记随重排作废
    h.pf_valid = false;
    h.pf_up2 = false;
    h.pf_set_clear();
    // ★ 2026-12-23：colour-only / prev 槽 / 颜色身份也随新环作废（旧环的帧号/槽号都不再有意义）。
    h.frame_colour_only = false;
    h.prev_colour_only = false;
    h.colour_repeat = false;
    // ★ 2026-12-27（FG 数据有效性）：新环/新布局 → DataHold1X 状态复位
    h.data_hold.reset();
    h.data_hold1x = false;
    h.data_exec_fail_seen = h.data_exec_fail_seq.load(std::memory_order_relaxed);
    h.data_degen_seen = mgpu::host::own_presenter_degenerate_count();
    h.prev_mv_slot = 0u;
    h.mv_slot = 0u;
    h.mv_seq = 0ull;
    h.last_real_pub_ms = 0ull;
    h.cap_fid = 0u;
    h.cap_qpc_ms = 0ull;
    // ★ 2026-12-23（producer 重置/generation 变化）：**同尺寸**的 ring 重开也会让旧
    //   mv_local_/depth_local_ 失效（own_presenter 缓存的 prev 指针会悬空）且帧号从 1 重排。
    //   所以不管尺寸是否变化，都要作废 presenter previous 并清配对/预取状态。
    h.own_prev_invalid.store(true, std::memory_order_relaxed);
    h.pair_last_seq = 0ull;
    h.pair_last_fid = 0u;
    h.pair_last_seq12 = 0u;
    h.pair_last_was_exact = false;
    h.pair_last_good_slot = -1;
    h.pair_last_good_seq = 0ull;
    h.cur_fallback_degraded = false;
    h.pf_valid = false;
    h.pf_up2 = false;
    h.pf_set_clear();
    uint32_t nw = h.ring.stream_width(mgpu::fg::xm::kStreamMv);
    uint32_t nh = h.ring.stream_height(mgpu::fg::xm::kStreamMv);
    if (nw == 0u || nh == 0u) { nw = h.ssw; nh = h.ssh; }
    mgpu::trace::host_event(qpc_us(), "layout_reset", "ring_w=%u ring_h=%u", nw, nh);
    std::printf("[host] ring re-init (producer re-layout): %ux%u -> %ux%u\n",
                h.ssw, h.ssh, nw, nh);
    std::fflush(stdout);
    if (nw != h.ssw || nh != h.ssh) {
        h.ssw = nw; h.ssh = nh;
        // ★ 2026-12-20：旧尺寸的 previous MV/DP（own_presenter 缓存的 ring local 指针）
        //   随 ring 重建已失效；通知呈现线程作废并 self-pair（否则 XeFG previous 读脏）。
        h.own_prev_invalid.store(true, std::memory_order_relaxed);
        // ★ 2026-12-20：尺寸变化 = 传输/资源语义全变 ⇒ 还要重建 OwnPresenter（XeFG 模型重置），
        //   仅 self-pair 无法清掉库内部 history/模型状态（真机 Quality→DLAA 残余伪影实证）。
        h.own_recreate.store(true, std::memory_order_relaxed);
        // ★ 2026-12-20（切档彻底重置）：layout epoch++ ⇒ 旧档位准备/遗留的 PrepSlot 会被呈现侧丢弃；
        //   k_reset_req ⇒ stage_pacing 复位探针/floor，按新档位重新评估 k。
        h.layout_epoch.fetch_add(1u, std::memory_order_relaxed);
        h.k_reset_req.store(true, std::memory_order_relaxed);
        std::printf("[host] layout reset: new epoch=%u (mv/dp=%ux%u)\n",
                    h.layout_epoch.load(std::memory_order_relaxed), h.ssw, h.ssh);
        std::fflush(stdout);
        // 上采样实例按旧源尺寸建的 SRV → 重建；prefetch 状态作废
        h.up = mgpu::fg::MvDepthUpscale{};
        if (!h.up.init(h.dev.Get(), h.W, h.H)) {
            std::printf("[host] upscale re-init failed\n");
        }
        h.pf_valid = false;
        h.pf_up2 = false;
        h.pf_set_clear();
        // ★ 2026-12-19（动态尺寸）：prefetch 的槽尺寸 pool 也要跟着重建。旧 pool 还是
        //   旧槽尺寸（如 2227x1253），下一批会用新槽尺寸（3840x2160）的 box 往里拷 ⇒
        //   越界 CopyTextureRegion ⇒ INVALID_CALL 设备移除。
        if (h.prefetch_on && nw > 0u && nh > 0u) {
            bool ok = true;
            for (int i = 0; i < 2; ++i) {
                h.mv_pool[i].Reset();
                h.dep_pool[i].Reset();
                D3D12_RESOURCE_DESC rd{};
                rd.Dimension = D3D12_RESOURCE_DIMENSION_TEXTURE2D;
                rd.Width = nw; rd.Height = nh;
                rd.DepthOrArraySize = 1; rd.MipLevels = 1;
                rd.SampleDesc.Count = 1;
                rd.Format = DXGI_FORMAT_R16G16_FLOAT;
                D3D12_HEAP_PROPERTIES hp{};
                hp.Type = D3D12_HEAP_TYPE_DEFAULT;
                hp.CreationNodeMask = 1; hp.VisibleNodeMask = 1;
                if (h.dev == nullptr ||
                    FAILED(h.dev->CreateCommittedResource(&hp, D3D12_HEAP_FLAG_NONE, &rd,
                        D3D12_RESOURCE_STATE_COMMON, nullptr,
                        IID_PPV_ARGS(&h.mv_pool[i])))) { ok = false; break; }
                rd.Format = DXGI_FORMAT_R32_FLOAT;
                if (FAILED(h.dev->CreateCommittedResource(&hp, D3D12_HEAP_FLAG_NONE, &rd,
                        D3D12_RESOURCE_STATE_COMMON, nullptr,
                        IID_PPV_ARGS(&h.dep_pool[i])))) { ok = false; break; }
                h.pool_busy[i] = false;
            }
            std::printf("[host] prefetch pools rebuilt: %s (2 x %ux%u slot-size)\n",
                        ok ? "ok" : "FAILED", nw, nh);
            std::fflush(stdout);
        }
    }
}

// ----------------------------------------------------------------------------
//  stage_pacing —— 控制面：重排版探测 + 三态机/gear/pace 发布 + 会话心跳 + 输入诊断
//    ① 生产者重排版 poll **必须留在 FSM 之前**（原文顺序），不要挪进 capture。
// ----------------------------------------------------------------------------
void stage_pacing(LoopState& lc) {
    HostCtx& h = lc.h;
    VrrConfig& vcfg = lc.vcfg;
    InputIntervalRing& iv = lc.iv;

    // ★ 2026-12-19：采集模式（MGPU_CAPTURE_ONLY=1）——不跑三态/换档/band/pace/credit；
    //   只保持心跳+握手+plan 与 120Hz 软上限（生产端不被 k/C 限帧，由 RTSS 决定游戏帧率）。
    static const bool s_capture_only = mgpu::env_flag_value(std::getenv("MGPU_CAPTURE_ONLY"), false);
    if (s_capture_only) {
        if (h.sync != nullptr) {
            // 采集：生产端上限 = cap_max_hz / df_lim_k = 112/4 = 28Hz，低于 consumer 节奏(~29.2)
            // ⇒ 每个 publication 都能被取到，seq 连续无跳帧（RTSS 30 仍由游戏侧限）。
            if (h.sync->cap_max_hz != 112u) { h.sync->cap_max_hz = 112u; }
            h.sync->df_lim_k = 4u;
            h.sync->df_credit_flags = 0u;
        }
        host_session_tick(h);
        return;
    }

    // ★ 2026-12-24（P0-3/P0-4）：每拍把 DfSync.fg_* 与 FgLink 对齐（FgGovernor 在场时）。
    host_sync_fg_from_link(h);
    // ★ 2026-12-23（FG 态开关 consumer 架构）：游戏脱离 FG 态（门控 fg_enabled=0，或长时间
    //   拿不到带 MV/DP 的真帧 publication）→ 直接关闭 consumer（exit 43；supervisor 在 FG
    //   恢复时重新拉起一个全新进程）。菜单/加载由游戏自己的窗口显示，不再做 1X/复位。
    if (h.game_mode && h.sync != nullptr && !mgpu::host::host_bus_worker_on()) {
        static uint64_t s_fg_off_ms = 0ull;
        const uint64_t nowms = static_cast<uint64_t>(GetTickCount64());
        const uint32_t we = host_worker_epoch();
        // 只有 FgGovernor 在场才按 FgLink epoch 门控（旧 fakerFG/无 governor 走旧 DfSync 逻辑）
        mgpu::fg::FgLink* gL = mgpu::fg::fg_link_open();
        const bool gov = mgpu::fg::fg_link_valid(gL) && gL->game_pid != 0u;
        const bool link_gate = (we != 0u && host_fg_link_active() && gov);
        bool gate_off = host_want1x_now(h);
        bool real_stale = (h.last_real_pub_ms != 0ull && nowms > h.last_real_pub_ms &&
                           (nowms - h.last_real_pub_ms) > 500ull);
        if (link_gate) {
            // ★ 2026-12-23（76 epoch 门控）：本 worker 只服务 epoch==we；游戏回 1X（game_fg=0）、
            //   用户关闭（user_enabled=0）或 epoch 变了（新会话/切档）→ 退出 43，交给 supervisor。
            //   “无新帧”不在这里判定（FgGovernor 的证据超时会翻 game_fg/epoch）。
            gate_off = !host_fg_link_epoch_stable(we);
            real_stale = false;
        }
        if (gate_off || real_stale) {
            if (s_fg_off_ms == 0ull) {
                s_fg_off_ms = nowms;
            } else if (nowms - s_fg_off_ms >= 150ull) {
                h.fg_off_seen = true;
                std::printf("[host] FG off (gate=%d stale=%d real_age=%llums) -> close consumer (exit 43 graceful)\n",
                            gate_off ? 1 : 0, real_stale ? 1 : 0,
                            static_cast<unsigned long long>(
                                (h.last_real_pub_ms != 0ull && nowms > h.last_real_pub_ms)
                                    ? (nowms - h.last_real_pub_ms) : 0ull));
                std::fflush(stdout);
                h.sync->hb_consumer_ms = 1ull;   // producer 立即停止 GPU 工作（dead mark）
                MemoryBarrier();
                // ★ 2026-12-24（P1-11）：不再 TerminateProcess(43)；请求主循环退出 → 走正常
                //   hb dead mark + 300ms 等待 + host_shutdown，进程返回 43。
                host_request_exit(43);
                h.pf_quit.store(true, std::memory_order_relaxed);
                return;
            }
        } else {
            s_fg_off_ms = 0ull;
        }
    }

    // ★ 2026-12-16：全程上限（包括 1X/菜单）——每次控制面都把屏幕最大刷新率写入协议，
    //   生产端限帧器据此保证任何状态下交付率不超过屏幕最大刷新率。
    if (h.sync != nullptr) {
        const uint32_t cap = static_cast<uint32_t>(h.panel_hz + 0.5);
        if (cap >= 20u && h.sync->cap_max_hz != cap) { h.sync->cap_max_hz = cap; }
    }

    // §27.12 生产者重排版（anchor 代次变化 = 菜单/分辨率切换）后必须重开映射，
    //   并按新的槽尺寸重建"上采样"。不做这一步，映射会过期 -> 之后每一帧都读脏。
    // ★ 2026-12-19：PF 线程开启时改由 worker_loop 调用（与 presenter 互斥）；单线程在此。
    if (!h.pf_thread) { host_maybe_reinit_ring(h); }
    // ---- 三态机（每 50ms）：1X -> MEASURE(≥600ms 采 w) -> RUN(k=k_decide(w)) ----
    if (h.game_mode && h.sess_ready && h.k_auto) {
        const double tn = now_ms();
        if (tn - static_cast<double>(h.ctl_ms) >= 50.0) {
            h.ctl_ms = static_cast<uint64_t>(tn);
            // ★ 2026-12-16：自动换档稳定守卫配置（环境可调，便于真机 A/B）。
            static const mgpu::fg::KSwitchConfig s_kguard_cfg = [] {
                mgpu::fg::KSwitchConfig c{};
                if (const char* e = std::getenv("MGPU_K_OVERHEAD")) {
                    const double v = std::atof(e);
                    if (v >= 0.0 && v <= 0.30) { c.overhead_ratio = v; }
                }
                if (const char* e = std::getenv("MGPU_K_UP_MARGIN")) {
                    const double v = std::atof(e);
                    if (v >= 0.0 && v <= 0.45) { c.up_margin = v; }
                }
                if (const char* e = std::getenv("MGPU_K_DOWN_MARGIN")) {
                    const double v = std::atof(e);
                    if (v >= 0.0 && v <= 0.45) { c.down_margin = v; }
                }
                if (const char* e = std::getenv("MGPU_K_STABLE_TICKS")) {
                    const int v = std::atoi(e);
                    if (v >= 1 && v <= 200) { c.stable_ticks = static_cast<uint32_t>(v); }
                }
                if (const char* e = std::getenv("MGPU_K_DOWN_TICKS")) {
                    const int v = std::atoi(e);
                    if (v >= 1 && v <= 400) { c.down_stable_ticks = static_cast<uint32_t>(v); }
                }
                if (const char* e = std::getenv("MGPU_K_DWELL_MS")) {
                    const int v = std::atoi(e);
                    if (v >= 0 && v <= 60000) { c.dwell_ms = static_cast<uint32_t>(v); }
                }
                return c;
            }();
            if (!lc.k_guard_ready) {
                lc.k_guard.configure(s_kguard_cfg);
                lc.k_guard.reset((h.fg_k >= 1) ? static_cast<uint32_t>(h.fg_k) : 1u,
                                 static_cast<int64_t>(tn));
                lc.k_guard_ready = true;
            }
            double w = 0.0;
            if (h.sync != nullptr) {
                w = mgpu::fg::cap_w_ms(mgpu::fg::cap_view(*h.sync));
            }
            if (w > 0.2) { h.w_s[h.w_n & 3u] = w; ++h.w_n; }
            const uint32_t ns = (h.w_n < 4u) ? h.w_n : 4u;
            mgpu::fg::ConsumerTickInput ci;
            ci.now_ms  = static_cast<uint64_t>(tn);
            ci.want_1x = host_want1x_now(h);
            // w 取中位（对齐 v3：抑制单样本抖动）
            double w_med = 0.0;
            if (ns > 0u) {
                double tw[4] = { h.w_s[0], h.w_s[1], h.w_s[2], h.w_s[3] };
                std::sort(tw, tw + ns);
                w_med = (ns & 1u) ? tw[ns / 2u]
                                  : (0.5 * (tw[ns / 2u - 1u] + tw[ns / 2u]));
            }
            ci.w_ms    = w_med;
            // 33：MEASURE 至少 kMeasureMinMs(1.2s) 再判稳 → 首窗保持 k=1 直通(输出≤cap，无 FG 超供)。
            const bool measure_min_ok = (h.meas_start_ms != 0ull) &&
                (tn - static_cast<double>(h.meas_start_ms) >=
                 static_cast<double>(mgpu::fg::kMeasureMinMs));
            // 33 ARM（安全版）：数据就绪前不进 RUN —— 生产端已产出真实输入间隔(period_p50)才允许定 k/开 FG，
            //   避免"pace=Run 但输入率未知"的窗口。输入是否到位由 k_planner 在升 k 时再判。
            const bool data_ready = (h.sync != nullptr) && (h.sync->cap.period_p50_us > 0u);
            ci.measure_stable  = measure_min_ok && data_ready && (ns >= 3u) &&
                                 mgpu::fg::measure_stable(h.w_s, ns);
            ci.measure_timeout = (h.meas_start_ms != 0ull) &&
                                 (tn - static_cast<double>(h.meas_start_ms) > 8000.0);
            // ★ 2026-12-13（k_capacity.h「MEASURE 辅助棘轮」）：MEASURE 期间 `df_lim_k=1`
            //   ⇒ 生产者不设闸 ⇒ `cap.period_p50_us` 反推的就是**真实 nat**。
            //   拿到 ~6 个门开样本（300 ms）就算出 k 并直接落位，不必等 1.2 s 的 w 稳定窗，
            //   也不逐档爬 —— 这是"启动后长时间卡住/慢慢升到稳态"的对症解法。
            struct MeasK { uint32_t k = 0u; double in_hz = 0.0, wait_ms = 0.0;
                           uint32_t n = 0u; bool ready = false; } mk{};
            if (h.sync != nullptr && h.sync->cap.valid == mgpu::kDfSyncCapability) {
                static const uint32_t s_meas_kmax = [] {
                    const char* e = std::getenv("MGPU_HOST_FG_K");
                    const int v = (e != nullptr) ? std::atoi(e) : 0;
                    return (v >= 2) ? static_cast<uint32_t>(v) : 6u;
                }();
                mgpu::fg::KCapMeasureIn mi{};
                mi.c_hz        = (vcfg.c_max_hz > 20.0) ? vcfg.c_max_hz : 120.0;
                mi.k_min       = 2u;
                mi.k_max       = s_meas_kmax;
                mi.in_free_hz  = (h.sync->cap.period_p50_us > 0u)
                                     ? (1.0e6 / static_cast<double>(h.sync->cap.period_p50_us)) : 0.0;
                mi.wait_p50_us = static_cast<double>(h.sync->cap.wait_p50_us);
                mi.samples     = h.sync->cap.work_n;
                const mgpu::fg::KCapMeasureOut mo = mgpu::fg::k_from_measure(mi);
                if (mo.ready) {
                    mk.ready = true;
                    mk.k = mo.k; mk.in_hz = mo.in_free_hz; mk.n = mi.samples;
                    mk.wait_ms = mi.wait_p50_us / 1000.0;
                    ci.measure_stable = true;   // 免掉 1.2 s 的 w 稳定窗（凭据同样硬）
                }
            }
            const mgpu::fg::ConsumerTickOutput co = h.ctl.tick(ci);
            // ★ 2026-12-16（菜单延迟巨大/1X 修复）：自动档原来**从未设置 h.fg1x**（只有固定档分支有），
            //   导致游戏菜单（fg_enabled=0, want1x=1）时：own presenter 不切 realOnly、Execute 仍每批跑
            //   k=4（28ms+），而自动档又把 df_lim_k 放开到 1（输入~120+）⇒ 消费端积压、菜单延迟巨大。
            //   这里在自动档也维护 1X 进入/退出（与固定档同语义：只 set_enabled，不改 interp）。
            if (ci.want_1x && !h.fg1x) {
                h.fg1x_k = h.fg_k;
                (void)h.fg.set_enabled(false);
                h.fg1x = true;
                h.fg1x_t0_ms = static_cast<uint64_t>(GetTickCount64());
                if (h.sync != nullptr) { h.sync->df_lim_k = h.fg1x ? 1u : 2u; }
                std::printf("[host] 1X: fg_enabled=0 -> FG off (menu/loading), interp KEPT at k=%d\n",
                            h.fg1x_k);
                std::fflush(stdout);
            } else if (!ci.want_1x && h.fg1x) {
                (void)h.fg.set_enabled(true);
                // ★ 2026-12-26（85 §17）：1X 退出（菜单/载入回游戏）→ history reset（self-pair x2）。
                //   内部 Execute 路径没有 SceneDecision detour（cut_count 恒 0），用 self-pair 批实现。
                mgpu::host::own_presenter_request_reset_history(
                    static_cast<mgpu::host::OwnPresenter*>(h.own_presenter));
                const uint32_t cfgk = (h.fg_k > 1) ? static_cast<uint32_t>(h.fg_k) : 1u;
                const uint32_t wask = (h.fg1x_k > 1) ? static_cast<uint32_t>(h.fg1x_k) : 1u;
                const bool need_int = (cfgk != wask);
                if (need_int) { (void)h.fg.set_interp(cfgk > 1u ? (cfgk - 1u) : 0u); }
                h.fg1x = false;
                const uint64_t now1x = static_cast<uint64_t>(GetTickCount64());
                const uint64_t d1x = (h.fg1x_t0_ms != 0ull && now1x >= h.fg1x_t0_ms)
                                         ? (now1x - h.fg1x_t0_ms) : 0ull;
                h.fg1x_t0_ms = 0ull;
                std::printf("[host] FG on: fg_enabled=%u -> k=%u (1X exit, interp_changed=%d, 1x_ms=%llu)\n",
                            (h.sync != nullptr) ? h.sync->fg_enabled : 0u, cfgk, need_int ? 1 : 0,
                            static_cast<unsigned long long>(d1x));
                std::fflush(stdout);
            }
            if (ci.want_1x && h.sync != nullptr) { h.sync->df_lim_k = h.fg1x ? 1u : 2u; }
            // ★★ 2026-12-13（**三态可观测**）：每 1 s 打印一次 FSM 判据，否则
            //   "measure 不收敛到 RUN"只能靠猜（w/样本/闸门/超时 全在黑箱里）。
            {
                static double s_last = 0.0;
                if (tn - s_last >= 1000.0) {
                    s_last = tn;
                    std::printf("[fsm] state=%d k_target=%u w_med=%.2fms ns=%u mk_ready=%d mk_k=%u "
                                "in_free=%.1fHz wait=%.1fms stable=%d timeout=%d cap_valid=%d "
                                "p50=%uus work_n=%u want1x=%d fgen=%d\n",
                                static_cast<int>(co.state), h.ctl.k_target(), w_med, ns,
                                mk.ready ? 1 : 0, mk.k, mk.in_hz, mk.wait_ms,
                                ci.measure_stable ? 1 : 0, ci.measure_timeout ? 1 : 0,
                                (h.sync != nullptr && h.sync->cap.valid == mgpu::kDfSyncCapability) ? 1 : 0,
                                (h.sync != nullptr) ? h.sync->cap.period_p50_us : 0u,
                                (h.sync != nullptr) ? h.sync->cap.work_n : 0u,
                                ci.want_1x ? 1 : 0,
                                (h.sync != nullptr) ? static_cast<int>(h.sync->fg_enabled) : -1);
                    std::fflush(stdout);
                }
            }
            if (co.enter_measure) { h.meas_start_ms = static_cast<uint64_t>(tn); h.w_n = 0u; }
            if (co.state == mgpu::fg::FgState::Run) { h.meas_start_ms = 0ull; }
            // 落位：MEASURE 测到的 nat 直接换成 k（只做一次，之后交给 k_planner/v2 微调）
            // ★★ 2026-12-13（**k 抖动**）：`mk.k` 依赖生产者的 `cap.period_p50_us`，
            //   那个字段在 8.3ms/16.6ms 之间跳（tick vs acc）⇒ in_free 在 60/120 之间跳
            //   ⇒ k 在 2/3/4 之间来回改（用户看到 120→30→80）。
            //   ⇒ **只在首次进入 RUN 时落位一次**；之后的调整交给 tick 内部的
            //     k_decide(w) 棘轮（那是基于 w 的迟滞判断，不会抖）。
            static bool s_k_landed = false;
            if (co.state == mgpu::fg::FgState::Run && mk.k != 0u && !s_k_landed &&
                !host_k_ceiling_on()) {
                h.ctl.set_fixed(mk.k);
                h.fg_k = static_cast<int>(mk.k);
                // set_interp / set_enabled 返回 bool（true = 成功）
                const bool iok = h.fg.set_interp(mk.k > 1u ? (mk.k - 1u) : 0u);
                const bool eok = h.fg.set_enabled(mk.k > 1u);
                s_k_landed = true;
                lc.k_guard.note_external(mk.k, static_cast<int64_t>(tn));
                if (h.sync != nullptr) { h.sync->df_lim_k = h.fg1x ? 1u : mk.k; }
                std::printf("[host] measure->k: k=%u (in_free=%.1f Hz eff=%.1f need=%.1fHz wait=%.1fms n=%u)"
                            " interp=%d ok=%d/%d%s\n",
                            mk.k, mk.in_hz, mk.in_hz * 0.92,
                            ((vcfg.c_max_hz > 20.0) ? vcfg.c_max_hz : 120.0) * 1.05,
                            mk.wait_ms, mk.n,
                            static_cast<int>(mk.k > 1u ? (mk.k - 1u) : 0u),
                            iok ? 1 : 0, eok ? 1 : 0,
                            (!iok || !eok) ? "  SET_FAILED" : "");
                std::fflush(stdout);
            }
            // 面板网格时钟 + **每拍**发布 pace（对齐 v3）：生产端限帧器据此把游戏钉到 k/C
            // —— 这是唯一节流手段；VRR 只负责随后吸收 FG 输出帧的抖动（不做额外反压）。
            {
                LARGE_INTEGER fq{}, qp{};
                QueryPerformanceFrequency(&fq); QueryPerformanceCounter(&qp);
                const uint64_t per = (vcfg.c_max_hz > 0.0 && fq.QuadPart > 0)
                    ? static_cast<uint64_t>(fq.QuadPart / static_cast<uint64_t>(vcfg.c_max_hz))
                    : 0ull;
                h.ctl.set_clock(per, static_cast<uint64_t>(qp.QuadPart));
            }
            if (h.pace_pub && h.sync != nullptr) { h.ctl.publish(*h.sync); }
            if (h.credit_on && h.sync != nullptr) {
                h.sync->df_credit_flags = (co.state == mgpu::fg::FgState::Run)
                                              ? mgpu::kDfCreditPresented : 0u;
            }
            // ★ 2026-12-15（自动 k 修复，2077 真机 k 4↔3 振荡）：
            //   mk 在限帧器正常回压（wait>1.5ms）时报 gated ⇒ mk.k==0；原来这里直接
            //   回落 co.k（FSM 的 k_target=3，由开局 w 定下并被 cap 迟滞保持），
            //   plan_k_step(auto_band) 又把 ceil(C/fin)=4 截到 kt=3 ⇒ k 掉到 3。
            //   现在：mk 未就绪时沿用上次有效 mk.k（再没有则保持当前 fg_k），
            //   且 auto_band 的上限用 k_max（库容量），不再被 FSM co.k 截断。
            static uint32_t s_last_mk_k = 0u;
            uint32_t kk = (co.state == mgpu::fg::FgState::Run) ? co.k : 1u;
            if (co.state == mgpu::fg::FgState::Run) {
                if (mk.k != 0u) {
                    kk = mk.k;
                    s_last_mk_k = mk.k;
                } else if (s_last_mk_k != 0u) {
                    kk = s_last_mk_k;
                } else if (h.fg_k > 1) {
                    kk = static_cast<uint32_t>(h.fg_k);
                }
            } else {
                s_last_mk_k = 0u;
            }
            // ★ VRR 带夹紧（P3 的核心）：k 必须让 k/D 落在 [C_min, C_max]。
            //   k_decide(w) 的判据是 out_min*C*w（固定刷新时代的"配比"），
            //   在 42fps 会给出 k=3 => 126Hz > 120 超供（实测会被反压到 40fps）。
            //   这里用输入间隔 D 把 k 夹进带内：37fps -> [2,2]，30fps -> [2,4]...
            // ★ 默认**不夹**（= v3 行为）：k_decide(w) 直接生效，超供由
            //   frame_render_ms=max(D,k*1000/120) 把 k 帧摊进 120Hz 上限，
            //   再由反压把游戏收敛到 40fps（实测 flip=120.0 rpp=1.00）。
            //   MGPU_HOST_K_BAND=1 才启用带夹紧（保守模式，避免任何超供）。
            if (kk > 1u && h.k_band_clamp) {
                const double dv = h.iv_in.median();
                if (dv > 0.5) {
                    uint32_t blo = 0, bhi = 0;
                    vrr_k_band(dv, vcfg, blo, bhi);
                    if (kk < blo) { kk = blo; }
                    if (kk > bhi) { kk = bhi; }
                }
            }
            h.fg_target_k = static_cast<int>(kk);
            // ★ 块 34（docs/rewrite/34_FSR_LANE_REGULATOR.md）：FSR 专线。
            //   H 固定（= sess_cap_hz / cap_max_hz）→ cap = H/k 派生 → k 在此搜索；
            //   cap 绑定时 T 固定 = 1/H（断掉"输出速率↔输入速率"的 credit 反馈环）。
            //   其它 lane 完全不受影响（只在 lane==1 且 MGPU_FSR_REGULATE=1 时置位）。
            h.fsr_path = false;
            // ★ 自动档**没有** MV/Depth 采集（acquire_next 只在固定档分支里），
            //   所以 FSR 专线只挂固定档（MGPU_HOST_FG_K=n）；自动档这里保持旧 plan_k_step。
            if (h.fsr_auto_ok &&
                mgpu::env_flag_value(std::getenv("MGPU_FSR_REGULATE"), true) &&
                mgpu::fg::xefg_pacing::flip_meter_lane() == 1) {
                h.fsr_path = true;
                if (!h.fsr_configured) {
                    mgpu::runtime::FsrGearConfig gc{};
                    gc.hz = (h.sess_cap_hz >= 20u)
                                ? static_cast<double>(h.sess_cap_hz)
                                    : ((vcfg.c_max_hz > 1.0) ? vcfg.c_max_hz : 120.0);
                    uint32_t kx = 4u;   // 默认 unlock 到 4x（MGPU_MFG_INTERP=3）
                    if (const char* e = std::getenv("MGPU_MFG_INTERP")) {
                        const int v = std::atoi(e);
                        if (v >= 2 && v <= 5) { kx = static_cast<uint32_t>(v) + 1u; }
                    }
                    if (const char* e = std::getenv("MGPU_FSR_KMAX")) {
                        const int v = std::atoi(e);
                        if (v >= 2 && v <= 6) { kx = static_cast<uint32_t>(v); }
                    }
                    if (const char* e = std::getenv("MGPU_FSR_DWELL_MS")) {
                        const int v = std::atoi(e);
                        if (v >= 200 && v <= 60000) {
                            gc.dwell_ns = static_cast<int64_t>(v) * 1000000LL;
                        }
                    }
                    if (const char* e = std::getenv("MGPU_FSR_SETTLE_MS")) {
                        const int v = std::atoi(e);
                        if (v >= 0 && v <= 5000) {
                            gc.settle_ns = static_cast<int64_t>(v) * 1000000LL;
                        }
                    }
                    gc.k_max = kx;
                    h.fsr_gear.SetConfig(gc);
                    h.fsr_gear.Reset();
                    h.fsr_configured = true;
                    std::printf("[host] fsr lane: H=%.0f Hz k_max=%u dwell=%.0fms "
                                "settle=%.0fms\n", gc.hz, gc.k_max,
                                static_cast<double>(gc.dwell_ns) / 1e6,
                                static_cast<double>(gc.settle_ns) / 1e6);
                    std::fflush(stdout);
                }
                // 本窗输入：优先生产者时钟（h.iv_in）；自动档没喂时回落到宿主环（iv）。
                //   ★ 真机教训（96e 首跑）：只有固定档分支才 push h.iv_in ⇒ auto 档里它恒为 0，
                //     COMMISSION 永远等不到样本（mode=0 / in=0.0 / k 不生效）。
                const double ivm_prod = h.iv_in.median();
                const double ivm = (ivm_prod > 0.5) ? ivm_prod : iv.median();
                const auto pm = h.fg.pacing_meter();
                mgpu::runtime::FsrGear::Input gi;
                gi.now_ns   = static_cast<int64_t>(qpc_us()) * 1000;
                gi.in_hz    = (ivm > 0.5) ? (1000.0 / ivm) : 0.0;
                gi.outputs  = pm.outputs;
                gi.batches  = static_cast<uint32_t>(pm.batches);
                // ★ 与 FSM 解耦：gear 只在"游戏侧 FG 确实在跑"时才调节。
                //   不用 co.state==Run 当条件 —— 那条要等 MEASURE 的 work_p50 稳定，
                //   而 FSR 专线的 COMMISSION 不需要它（实测会永远等不到、k 不生效）。
                const bool want1x_now = host_want1x_now(h);
                gi.want_run = !want1x_now;
                const auto go = h.fsr_gear.Step(gi);
                // ★ 只有"真的在调节"（非 COMMISSION）才把 k 发给生产者。
                //   否则会拿一个 FG 还没生效的 k 去限输入 —— 真机：k=4 已发给 producer、
                //   但 enabled=0 ⇒ 输入被钉 29、1X 跑 29fps（rpp 2.45）。
                const bool reg = gi.want_run &&
                                 (go.mode != mgpu::runtime::FsrGear::Mode::Commission);
                const double tnl = now_ms();
                if (reg) {
                    kk = go.k;
                    if (go.reset) {
                        h.fg_k = static_cast<int>(go.k);
                        (void)h.fg.set_interp(go.k > 1u ? (go.k - 1u) : 0u);
                        (void)h.fg.set_enabled(go.k > 1u);
                        if (h.sync != nullptr) { h.sync->df_lim_k = h.fg1x ? 1u : go.k; }
                        const int64_t Tns = static_cast<int64_t>(
                            std::llround(1e9 / h.fsr_gear.hz()));
                        h.fg.pacing_set_fixed_interval_ns(go.fixed_t ? Tns : 0);
                        h.fg.pacing_reanchor();
                    }
                    h.fg_target_k = static_cast<int>(go.k);
                    // 唯一速率设定点：set_fixed(k) + cap_max_hz=H（会话常量）
                    h.ctl.set_fixed(go.k);
                } else {
                    // COMMISSION / 非 RUN：生产者自由（k=1），不要用未生效的 k 去限输入
                    if (h.sync != nullptr) { h.sync->df_lim_k = h.fg1x ? 1u : 1u; }
                    h.ctl.set_pace_free();
                }
                if (h.pace_pub && h.sync != nullptr) { h.ctl.publish(*h.sync); }
                if (h.credit_on && h.sync != nullptr) {
                    h.sync->df_credit_flags = mgpu::kDfCreditPresented;
                }
                if (go.reset || tnl - h.fsr_log_ms >= 1000.0) {
                    h.fsr_log_ms = tnl;
                    std::printf("[host] fsr: mode=%u act=%u k=%u cap=%.1f in=%.1f "
                                "pin=%d out=%.0f T=%s bo=%ux%s\n",
                                static_cast<unsigned>(go.mode),
                                static_cast<unsigned>(go.action),
                                go.k, go.cap_hz, gi.in_hz, go.pinned ? 1 : 0,
                                gi.in_hz * static_cast<double>(go.k),
                                go.fixed_t ? "fixed" : "auto", go.backoff_x,
                                reg ? "" : " (free)");
                    std::fflush(stdout);
                }
            }

            // 33：参数化升 k —— 先把输入预限到 cap/next_k（df_lim_k），输入到位后再升 FG 的 k。
            //   ★ FSR 专线（块 34）由 k_gear_sw 接管时不跑这条，避免两个控制器打架。
            if (!h.fsr_path)
            {
                // ★ 2026-12-21：自动档改用 OptiScaler 式动态选择器（KSelector，等效 XeFG_DynamicCount）。
                //   默认开（MGPU_K_SELECTOR=0 回退旧 plan_k_step+KSwitchGuard+probe）。
                bool sel_took = false;
                static const bool s_ceil_on = host_k_ceiling_on();
                if (s_ceil_on && h.k_auto) {
                    // ★ 2026-12-21（66 V4）：新状态机 CeilingSelector 在 host_present 每批驱动；
                    //   这里只关闭旧 KSelector/legacy planner，并保留 1X 时的放开输入。
                    sel_took = true;
                    if (h.sync != nullptr && (h.fg1x.load(std::memory_order_relaxed) ||
                                              co.state != mgpu::fg::FgState::Run)) {
                        h.sync->df_lim_k = 1u;
                    }
                }
                {
                    static const bool s_sel = [] {
                        const char* e = std::getenv("MGPU_K_SELECTOR");
                        return (e == nullptr) || (e[0] != '0');
                    }();
                    static mgpu::fg::KSelector s_ksel;
                    if (s_sel && h.k_auto && !s_ceil_on) {
                        sel_took = true;
                        const bool run_now = (co.state == mgpu::fg::FgState::Run) &&
                                             !h.fg1x.load(std::memory_order_relaxed);
                        static bool s_sel_active2 = false;
                        if (run_now && h.sync != nullptr) {
                            if (!s_sel_active2) {
                                s_sel_active2 = true;
                                mgpu::trace::host_event(qpc_us(), "k_sel_active",
                                                        "fg_k=%d", h.fg_k);
                            }
                            uint32_t kmax = 6u;
                            if (const char* e = std::getenv("MGPU_HOST_FG_K")) {
                                const int v = std::atoi(e);
                                if (v >= 2 && v <= 6) { kmax = static_cast<uint32_t>(v); }
                            }
                            const double refresh = (vcfg.c_max_hz > 20.0) ? vcfg.c_max_hz : 120.0;
                            double target = std::floor(refresh - refresh * refresh / 3600.0);
                            if (!(target > 20.0)) { target = refresh; }
                            mgpu::fg::KSelector::Sample sm{};
                            sm.nowMs = tn;
                            // ★ 新鲜输入帧间隔：h.iv_in.last()（呈现侧每帧写）；不用 period_p50（滞后~2s）
                            double fm_ms = h.iv_in.last();
                            if (!(fm_ms > 0.5)) {
                                fm_ms = static_cast<double>(h.sync->cap.period_p50_us) / 1000.0;
                            }
                            sm.frameMs = fm_ms;
                            sm.presentedFps = static_cast<double>(
                                h.out_meas_last.load(std::memory_order_relaxed));
                            sm.inputFps = 0.0;    // 用 frameMs EMA 反推输入率
                            // ★ 2026-12-21 P0：接消费卡 XeFG exec 时间（每批环，最近已完成样本）
                            double trace_exec_ms = -1.0;
                            {
                                auto* op = static_cast<const mgpu::host::OwnPresenter*>(h.own_presenter);
                                if (op != nullptr) { trace_exec_ms = own_presenter_exec_ms(op, nullptr); }
                            }
                            sm.execMs = (trace_exec_ms > 0.0) ? trace_exec_ms : 0.0;
                            sm.targetFps = target;
                            sm.refreshFps = refresh;
                            sm.maxCount = static_cast<int>(kmax - 1u);
                            sm.currentCount = static_cast<int>((h.fg_k > 1) ? (h.fg_k - 1) : 1);
                            sm.minCount = 1;      // 不允许 1X（1X 通路后续接）
                            sm.foreground = true; // run_now 已保证
                            const int nc = s_ksel.Update(sm);
                            const uint64_t tr_us = qpc_us();
                            mgpu::trace::host_event(
                                tr_us, "k_sel_decision",
                                "now_ms=%.1f cur=%d nc=%d reason=%s raw_ms=%.3f ema_ms=%.3f "
                                "presented=%.1f target=%.1f exec_ms=%.2f backoff=%.1fs",
                                tn, h.fg_k, nc, s_ksel.ReasonName(), fm_ms,
                                s_ksel.EmaMs(), s_ksel.PresentedFps(), s_ksel.TargetFps(),
                                trace_exec_ms, s_ksel.BackoffMs() / 1000.0);
                            uint32_t nk = static_cast<uint32_t>(nc + 1);
                            if (nk < 2u) { nk = 2u; }
                            if (nk > kmax) { nk = kmax; }
                            if (nk != static_cast<uint32_t>(h.fg_k)) {
                                mgpu::trace::host_event(tr_us, "k_apply_request",
                                                        "from=%d to=%u reason=%s",
                                                        h.fg_k, nk, s_ksel.ReasonName());
                                std::printf("[host] k sel: %d -> %u (%s; presented %.1f target %.1f backoff %.0fs)\n",
                                            h.fg_k, nk, s_ksel.ReasonName(), s_ksel.PresentedFps(),
                                            s_ksel.TargetFps(), s_ksel.BackoffMs() / 1000.0);
                                std::fflush(stdout);
                                h.fg_k = static_cast<int>(nk);
                                (void)h.fg.set_interp(nk > 1u ? (nk - 1u) : 0u);
                                (void)h.fg.set_enabled(nk > 1u);
                            }
                            // ★ 2026-12-21：同步 pace.k（k_target）——限帧器跟随固定档 set_fixed 那套；
                            //   只写 df_lim_k 时降 k 后 producer 限帧目标不会从 C/k 放宽到 C/(k-1)
                            //   ⇒ presented 掉档后立刻撤销、backoff 翻倍、k 卡在高位（080659 长跑）。
                            if (h.ctl.k_target() != nk) { h.ctl.set_fixed(nk); }
                            h.sync->df_lim_k = nk;
                        } else {
                            if (s_sel_active2) {
                                s_sel_active2 = false;
                                mgpu::trace::host_event(qpc_us(), "k_sel_restart",
                                                        "state=%d fg1x=%d", static_cast<int>(co.state),
                                                        h.fg1x.load(std::memory_order_relaxed) ? 1 : 0);
                            }
                            s_ksel.Restart();
                            if (h.sync != nullptr) { h.sync->df_lim_k = 1u; }
                        }
                    }
                }
                if (!sel_took) {
                // ★ 2026-12-20（回归修复：k 周期性 4→3→2→3→4 振荡）：上一版用 work_p50
                //   估"自然帧率"是错的 —— 我们的限帧 wait 插在 Present 钩子里与游戏 GPU
                //   渲染**重叠**，wait 大时 work_p50 被系统性低估（k=4 实测 12ms→"92fps"，
                //   真实只有 ~26ms/38fps；k=2 wait≈0 时才是真值 26ms）⇒ planner 在 k=4 认为
                //   该降、到 k=2 又认为该升，形成周期振荡（用户看到周期性掉帧）。
                //   现在恢复用 period_p50（未被限帧时=真实输入率）；**限帧器回压中（holding）
                //   时不做规划**（那时 period 是被我们自己钉住的 C/k，不含能力信息），
                //   改由"下探探针"（下面）周期性地试降一档并用实际输出率验证。
                mgpu::fg::KStepIn pin;
                pin.fin_hz   = (h.sync != nullptr && h.sync->cap.period_p50_us > 0u)
                               ? (1.0e6 / static_cast<double>(h.sync->cap.period_p50_us)) : 0.0;
                const float out_now = h.out_meas_last.load(std::memory_order_relaxed);
                bool holding = false;
                if (h.sync != nullptr) {
                    const double per = static_cast<double>(h.sync->cap.period_p50_us);
                    const double wt  = static_cast<double>(h.sync->cap.wait_p50_us);
                    holding = (per > 100.0 && wt > 1500.0 && wt > 0.20 * per);
                }
                static bool s_probe = false;
                static uint32_t s_probe_from = 0u;
                static double s_probe_t0 = 0.0, s_next_probe = 0.0;
                static uint32_t s_floor_k = 0u;   // 探针成功降到的 k（输出达标期间不再升高）
                static int s_fail_n = 0;
                bool skip_planner = false;
                const uint32_t cur_k0 = static_cast<uint32_t>(h.fg_k < 1 ? 1 : h.fg_k);
                // ★ 2026-12-20（切档彻底重置）：尺寸变化后复位探针/floor/退避计数，
                //   让新档位尽快重新评估 k（旧档位的 k 结论不沿用）。
                if (h.k_reset_req.exchange(false, std::memory_order_relaxed)) {
                    s_probe = false; s_floor_k = 0u; s_fail_n = 0;
                    s_next_probe = tn + 1500.0;
                }
                if (h.fg1x.load(std::memory_order_relaxed) || ci.want_1x) {
                    s_probe = false; s_floor_k = 0u; s_next_probe = tn + 3000.0;
                } else if (co.state != mgpu::fg::FgState::Run) {
                    // 非 RUN 只暂停探针；**不清 s_floor_k**（FSM 在切档边缘可能瞬态离开 Run，
                    //   清了会让探针刚接受的 k 立刻被规划器抬回去 → 3↔2 反复）。
                    s_probe = false; s_next_probe = tn + 1000.0;
                } else if (s_probe) {
                    // 探针窗口用消费者自己的 out_meas 判定（1s 统计窗，切档后需 ~2s 才完全换成新 k
                    //   的样本）：中途 <108 立即回退；满 2.5s 仍 >=118 才算成功，<118 回退。
                    // ★ 2026-12-20：窗口 3.5s —— out_meas 的 1s 窗在探针开始后第 1 个窗仍混合旧 k，
                    //   第 2 个窗才干净；2.5s 时可能读到旧 120（38fps 探 4->3 被误判 OK）。
                    const double el = tn - s_probe_t0;
                    const bool timeout = (el >= 3500.0);
                    const bool bad = (el > 500.0 && out_now > 1.0f && out_now < 108.0f) ||
                                     (timeout && out_now < 118.0f);
                    const bool ok  = timeout && !bad;
                    const double pred_out = 0.0;
                    if (bad || ok) {
                        if (bad) {
                            h.fg_k = static_cast<int>(s_probe_from);
                            (void)h.fg.set_interp(s_probe_from > 1u ? (s_probe_from - 1u) : 0u);
                            (void)h.fg.set_enabled(s_probe_from > 1u);
                            if (h.sync != nullptr) { h.sync->df_lim_k = h.fg1x ? 1u : s_probe_from; }
                            lc.k_guard.note_external(s_probe_from, static_cast<int64_t>(tn));
                            // 失败退避：30s → 60s → 120s（真机 DLAA 下探失败时避免周期性掉帧）
                            if (s_fail_n < 3) { ++s_fail_n; }
                            const double back = (s_fail_n >= 3) ? 120000.0
                                              : ((s_fail_n == 2) ? 60000.0 : 30000.0);
                            s_next_probe = tn + back;
                            std::printf("[host] k probe: %u -> %u FAILED (out=%.1f) -> revert %u (next %.0fs)\n",
                                        s_probe_from, cur_k0, static_cast<double>(out_now),
                                        s_probe_from, back / 1000.0);
                        } else {
                            s_fail_n = 0;
                            s_floor_k = cur_k0;
                            s_next_probe = tn + 6000.0;
                            lc.k_guard.note_external(cur_k0, static_cast<int64_t>(tn));
                            std::printf("[host] k probe: %u -> %u OK (out=%.1f pred=%.1f) -> keep\n",
                                        s_probe_from, cur_k0, static_cast<double>(out_now), pred_out);
                        }
                        std::fflush(stdout);
                        s_probe = false;
                    }
                    skip_planner = true;
                } else if (cur_k0 >= 3u && holding && out_now >= 116.0f && tn >= s_next_probe &&
                           []() { static const bool on = [] {
                               const char* e = std::getenv("MGPU_K_PROBE");
                               return (e == nullptr) || (e[0] != '0'); }();
                               return on; }()) {
                    // 限帧器正在回压（当前 k 已把输出打满）：周期性下探一档试试能否仍稳 120
                    const uint32_t nk = cur_k0 - 1u;
                    s_probe = true; s_probe_from = cur_k0; s_probe_t0 = tn;
                    h.fg_k = static_cast<int>(nk);
                    (void)h.fg.set_interp(nk - 1u);
                    (void)h.fg.set_enabled(true);
                    if (h.sync != nullptr) { h.sync->df_lim_k = h.fg1x ? 1u : nk; }
                    std::printf("[host] k probe: %u -> %u (holding wait=%.1fms out=%.1f)\n",
                                cur_k0, nk,
                                static_cast<double>((h.sync != nullptr)
                                                        ? h.sync->cap.wait_p50_us : 0u) / 1000.0,
                                static_cast<double>(out_now));
                    std::fflush(stdout);
                    skip_planner = true;
                } else if (holding) {
                    // 回压中：period 是被限后的 C/k，不含能力信息 —— 保持当前 k（不再振荡）
                    skip_planner = true;
                } else if (s_floor_k != 0u && cur_k0 == s_floor_k) {
                    // 探针降档后的 k：输出达标期间保持；短暂窗口（切档瞬间 out_meas 混合）不算失败，
                    // 只有持续 <115 超过 1.5s 才放开让规划器抬起。
                    static double s_floor_bad_t0 = 0.0;
                    if (out_now >= 117.0f || out_now <= 1.0f) {
                        s_floor_bad_t0 = 0.0; skip_planner = true;
                    } else if (out_now >= 115.0f) {
                        skip_planner = true;
                    } else {
                        if (s_floor_bad_t0 == 0.0) { s_floor_bad_t0 = tn; }
                        if (tn - s_floor_bad_t0 > 5000.0) { s_floor_k = 0u; s_floor_bad_t0 = 0.0; }
                        else { skip_planner = true; }
                    }
                }
                pin.k_cur    = static_cast<uint32_t>(h.fg_k < 1 ? 1 : h.fg_k);
                pin.k_target = kk;
                pin.cap_hz   = static_cast<double>((h.sess_cap_hz >= 20u) ? h.sess_cap_hz
                                                                         : static_cast<uint32_t>(vcfg.c_max_hz));
                pin.rmin_hz  = vcfg.c_min_hz;
                pin.rmax_hz  = vcfg.c_max_hz;
                // ★ 2026-12-13：生产端是否做全局限帧（MGPU_PACE=0 ⇒ 不做）
                // ★ 2026-12-13：**不要**用 MGPU_PACE 判断（它在 mgpu_vrr_host 里是"VRR 模式"开关，
                //   设成 1 会让消费者改跑 VRR 自证并以 exit=9 退出）。
                //   专用变量：MGPU_HAS_LIMITER=1 ⇒ 生产端限帧器开着 ⇒ 规划器可走 ceil(C/fin) 并下压输入。
                static const bool s_no_limiter = [] {
                    const char* e = std::getenv("MGPU_HAS_LIMITER");
                    if (e == nullptr) { return false; }          // 缺省：假定有限帧器（历史行为）
                    return std::atoi(e) == 0;
                }();
                pin.no_limiter = s_no_limiter;
                pin.auto_band  = true;   // ★ 自动档：以命中 cap_hz 为目标（k 与回压输入一起调）
                // ★ 2026-12-15：auto_band 的上限用库容量（与 s_meas_kmax 同口径），
                //   不要用 FSM 的 k_target 截断（否则 mk gated 回落 co.k=3 会把 k 拉低）。
                static const uint32_t s_auto_kmax = [] {
                    const char* e = std::getenv("MGPU_HOST_FG_K");
                    const int v = (e != nullptr) ? std::atoi(e) : 0;
                    return (v >= 2 && v <= 6) ? static_cast<uint32_t>(v) : 6u;
                }();
                pin.k_max = s_auto_kmax;
                pin.rate_tol = 0.08;
                mgpu::fg::KStepOut ks = mgpu::fg::plan_k_step(pin);
                // ★ 2026-12-20：k 下限 = 2（XeFG k=1 时 interp=0，与 own_presenter 的 k≥2
                //   夹紧不一致 ⇒ 插入帧不写 ⇒ 白色块；实测 auto_band 在 nat 高时会算出 1）。
                if (ks.next_k < 2u) { ks.next_k = 2u; }
                if (ks.next_k > pin.k_max && pin.k_max >= 2u) { ks.next_k = pin.k_max; }
                // ★ 2026-12-20：输出已达上限（out>=116）时不再"按 5% 余量"抬 k —— 否则
                //   探针降到 k=2（60fps 输入，out=120）后规划器会立刻把它抬回 k=3。
                //   切档/探针瞬间 out_meas 的 1s 统计窗会短暂混合偏低（如 112），
                //   必须持续 <116 超过 1.5s 才允许抬档。
                static double s_low_t0 = 0.0;
                if (out_now >= 117.0f || out_now <= 1.0f) { s_low_t0 = 0.0; }
                else if (out_now < 116.0f) { if (s_low_t0 == 0.0) { s_low_t0 = tn; } }
                else { s_low_t0 = 0.0; }
                const bool out_ok_for_raise =
                    (out_now >= 116.0f) || (out_now <= 1.0f) ||
                    (s_low_t0 != 0.0 && (tn - s_low_t0) < 3000.0);
                if (ks.next_k > pin.k_cur && out_ok_for_raise) { ks.next_k = pin.k_cur; }
                // ★ 2026-12-21：升档预算门限（防"升档瞬态超供"闪烁）。
                //   新档位预测超供（(k_cur+1)×fin > cap×1.02）就不允许往上探，等输入真的
                //   低到新档 C/k 再升（fin≤24 才升 5、≤20 才升 6）。此前 kmax=4 时该路径
                //   没被走过；放开到 6 后重场景瞬态 4→5→6 会 in×k=132/141>120 超供。
                if (ks.next_k > pin.k_cur) {
                    const double capv = pin.cap_hz;
                    const uint32_t kn = pin.k_cur + 1u;
                    const bool budget_ok = (capv > 20.0 && pin.fin_hz > 0.0)
                        ? (static_cast<double>(kn) * pin.fin_hz <= capv * 1.02) : false;
                    if (!budget_ok) { ks.next_k = pin.k_cur; }
                }
                pin.k_target = ks.next_k;
                const uint32_t cur_k = pin.k_cur;
                uint32_t applied_k = cur_k;
                if (skip_planner) {
                    lc.k_guard.note_external(cur_k, static_cast<int64_t>(tn));
                    applied_k = cur_k;
                    if (h.sync != nullptr) {
                        h.sync->df_lim_k = h.fg1x ? 1u : ((co.state == mgpu::fg::FgState::Run)
                                                              ? applied_k : 1u);
                    }
                } else
                // ★ 2026-12-16：自动换档稳定守卫 ——
                //   plan_k_step 是无状态的（kfit=ceil(cap/fin)），启动阶段 fin 在 34–40
                //   抖时会每 50ms 在 k=3/4 之间反复切。这里限制：
                //   ★ 2026-12-16（稳定 120Hz 标准，降 k 难 / 升 k 容易）：
                //   · eff = fin×(1-overhead_ratio)（扣渲染卡其它开销，默认 8%）；
                //   · 升档（容易）：k_cur×eff < cap×(1+up_margin，默认 5%) ⇒ 每次只升一档；
                //   · 降档（难）：(k-1)×eff ≥ cap×(1+up_margin+down_margin=10%) ⇒ 每次只降一档；
                //   · 候选必须连续一致（升 stable_ticks/降 down_stable_ticks），且距上次换档 ≥ dwell_ms。
                //   · 1X/MEASURE 不换档；最终 df_lim_k 用**实际应用的 k**，而非被守卫拦下的 plan。
                if (h.fg1x.load(std::memory_order_relaxed) || ci.want_1x) {
                    lc.k_guard.note_external(cur_k, static_cast<int64_t>(tn));
                    applied_k = cur_k;
                } else if (co.state == mgpu::fg::FgState::Run) {
                    const mgpu::fg::KSwitchResult kr = lc.k_guard.update(
                        cur_k, ks.next_k, pin.fin_hz, pin.cap_hz, pin.k_max,
                        static_cast<int64_t>(tn));
                    applied_k = kr.k;
                    if (ks.apply_now && kr.changed && applied_k != cur_k) {
                        std::printf("[host] ctl RUN -> k=%u (plan %u->%u fin=%.1f lim_k=%u guards=%u/%u%s)\n",
                                    applied_k, cur_k, ks.next_k, pin.fin_hz, applied_k,
                                    kr.pending, kr.streak,
                                    ks.infeasible ? " INFEASIBLE" : "");
                        h.fg_k = static_cast<int>(applied_k);
                        (void)h.fg.set_interp(applied_k > 1u ? (applied_k - 1u) : 0u);
                        (void)h.fg.set_enabled(applied_k > 1u);
                    }
                } else {
                    lc.k_guard.note_external(cur_k, static_cast<int64_t>(tn));
                    applied_k = cur_k;
                }
                if (applied_k < 2u) { applied_k = 2u; }
                // ★ 51 §2.1（2026-12-13 修）：`df_lim_k` **只在 RUN 写**。
                //   实测/推理：MEASURE 期望"无删失"测 w，但这里若无条件写 next_k，生产端会提前
                //   把输入限到 cap/next_k ⇒ w 被低估 ⇒ planner 更不敢升 k（自锁）。
                //   与下面 fsr_gear 路径的口径保持一致：非 RUN 一律写 1（放开输入）。
                if (h.sync != nullptr) {
                    h.sync->df_lim_k = h.fg1x ? 1u : ((co.state == mgpu::fg::FgState::Run) ? applied_k : 1u);
                }
                }  // end if (!sel_took): legacy auto-k (KSelector 开启时不走)
            }
        }
    } else if (h.game_mode && h.sess_ready) {
        // 固定档（MGPU_HOST_FG_K>0）：每 100ms 发布 pace/credit，让生产端限帧器把
        //   游戏钉到 k/C（v3 §26.27 教训：固定档不发 = 生产端不被限帧 = 冻结风险）。
        //   菜单/DLSS-G 关(fg_enabled==0)时临时关 FG（1X 直通画面），避免卡死。
        const double tn = now_ms();
        if (tn - static_cast<double>(h.ctl_ms) >= 100.0) {
            h.ctl_ms = static_cast<uint64_t>(tn);
            const bool want1x = host_want1x_now(h);
            // ★ 块 34（docs/rewrite/34_FSR_LANE_REGULATOR.md）：FSR 专线在本分支生效
            //   （固定档才有 MV/Depth acquire + present）。
            //   H 固定（cap_max_hz）→ cap = H/k 派生 → k 由 gear 做窗口级搜索；
            //   cap 绑定时 T 固定 = 1/H，断掉"输出速率↔输入速率"的 credit 反馈环。
            {
                static const bool s_fsr_reg = mgpu::env_flag_value(
                    std::getenv("MGPU_FSR_REGULATE"), true);
                // ★ 2026-12-15：自持呈现（own_mode）的 k 在 create 时固定（与 OWNP_K 一致），
                //   这里禁止 band/fsr 两个 k 控制器再改它（否则 host 名义 k 与 presenter 失配）。
                const bool fsr_lane = s_fsr_reg &&
                                      mgpu::fg::xefg_pacing::flip_meter_lane() == 1;
                // ★ v4：vsync 带环是**纯 k 决策**，不依赖 flip meter lane（37 §4 要删的
                //   那套"贴着面板翻转"的 presenter）。所以它只需要 REGULATE 开关。
                const bool band_lane = s_fsr_reg && h.k_band_on;
                if (band_lane) {
                    // ---- v4 V2（39 §2）：vsync 带 k 环，判据 k·in ∈ [0.92C, C] ----
                    //   与 34 的 gear 的区别：没有收获率下限/下探/退避/FLOOR/LFC；
                    //   **T 恒为 1/C**（H = C），换档只动 cap = C/k。
                    const double ivp = h.iv_in.median();
                    const double ivm = (ivp > 0.5) ? ivp : iv.median();
                    mgpu::runtime::VsyncBand::Input bi{};
                    bi.now_ns   = qpc_ns_now();
                    bi.in_hz    = (ivm > 0.5) ? (1000.0 / ivm) : 0.0;
                    // ★ 温度门的数据源**不能**依赖 flip meter（docs/rewrite/39 §12）：
                    //   摘掉 sw meter 后 pacing_meter() 恒为 0 ⇒ band 永久停在 Warm ⇒
                    //   k 自适应（含下探）静默失效。这里改用消费者自己的计数：
                    //   每批一次 present（h.frame），每批 k 帧输出。
                    const uint32_t kk_now = static_cast<uint32_t>(h.fg_k < 1 ? 1 : h.fg_k);
                    bi.outputs  = h.frame * static_cast<uint64_t>(kk_now);
                    bi.batches  = static_cast<uint32_t>(h.frame);
                    bi.want_run = !want1x;
                    // ★ 1X -> FG 边沿 = 天然的"重新约束"点（用户在游戏里开 DLSS-G /
                    //   关开菜单）：清掉判定窗口，让 k 环重新从当前 in 开始收敛。
                    if (want1x != h.band_1x_prev) {
                        h.band_1x_prev = want1x;
                        if (!want1x) {
                            h.k_band.reanchor();
                            std::printf("[host] band: 1X->FG edge -> reanchor (k=%u)\n",
                                        h.k_band.k());
                            std::fflush(stdout);
                        }
                    }
                    const auto bo = h.k_band.step(bi);
                    const bool reg = bi.want_run && h.k_band.started();
                    if (reg) {
                        // ★ 自愈（真机 2026-12-10）：band 的内部 k 与**实际下发**的 h.fg_k
                        //   一旦不同步（例如换档那一拍刚好 want_run=false 被跳过），
                        //   原来只在 bo.reset 时才下发 ⇒ 会永久卡在旧 k（实测 h.fg_k=3、
                        //   band k=4、out_decl=90 ⇒ 面板每秒重复 30 帧）。
                        //   这里改成"只要不一致就重新下发"，收敛性不再依赖单点事件。
                        const bool need_apply =
                            bo.reset || static_cast<uint32_t>(h.fg_k < 1 ? 1 : h.fg_k) != bo.k;
                        if (need_apply) {
                            h.fg_k = static_cast<int>(bo.k);
                            (void)h.fg.set_interp(bo.k > 1u ? (bo.k - 1u) : 0u);
                            (void)h.fg.set_enabled(bo.k > 1u);
                            if (h.sync != nullptr) { h.sync->df_lim_k = h.fg1x ? 1u : bo.k; }
                            // ★ 只有**我们自己**当网格时才需要软件固定 T。
                            //   v4 的网格是 Present(sync=1)（面板），此时把 T 设成 1/C
                            //   等于让库在 Present 里把 4 帧摊满 33ms ⇒ Present 返回时整批
                            //   已播完 ⇒ presenter 线程串行于整批（实测 present p50=33.18ms，
                            //   任何 1~3ms 的准备工作都直接把循环推出 33.33ms 预算）。
                            //   MGPU_PACER=0 时改为 0（不设固定 T，交给链/面板）。
                            h.fg.pacing_set_fixed_interval_ns(h.pacer_on ? bo.period_ns : 0);
                            h.fg.pacing_reanchor();
                        }
                        h.fg_target_k = static_cast<int>(bo.k);
                        h.ctl.set_fixed(bo.k);          // 生产者 cap = C/k
                    } else {
                        // 还没起来 / 菜单(1X)：生产者自由，不要拿未生效的 k 去限输入
                        if (h.sync != nullptr) { h.sync->df_lim_k = h.fg1x ? 1u : 1u; }
                        h.ctl.set_pace_free();
                    }
                    if (h.pace_pub && h.sync != nullptr) { h.ctl.publish(*h.sync); }
                    if (h.credit_on && h.sync != nullptr) {
                        h.sync->df_credit_flags = mgpu::kDfCreditPresented;
                    }
                    if (bo.reset || tn - h.fsr_log_ms >= 1000.0) {
                        h.fsr_log_ms = tn;
                        std::printf("[host] band: k=%u act=%u why=%u ratio=%.3f band=%d "
                                    "cap=%.1f in=%.1f up=%.3f down=%.3f%s\n",
                                    bo.k, static_cast<unsigned>(bo.action),
                                    static_cast<unsigned>(bo.why), bo.ratio,
                                    bo.in_band ? 1 : 0, bo.cap_hz, bo.in_hz,
                                    bo.up_thr, bo.down_thr, reg ? "" : " (free)");
                        std::fflush(stdout);
                    }
                } else if (fsr_lane) {
                    // 收获率的分母 = 面板上限（不是 cap=116）
                    const double panel_hz = (vcfg.c_max_hz > 1.0) ? vcfg.c_max_hz : 120.0;
                    if (!h.fsr_configured) {
                        mgpu::runtime::FsrGearConfig gc{};
                        gc.hz = (h.sess_cap_hz >= 20u)
                                    ? static_cast<double>(h.sess_cap_hz)
                                    : ((vcfg.c_max_hz > 1.0) ? vcfg.c_max_hz : 120.0);
                        // ★ 收获率下限：默认 85% 面板（MGPU_FSR_FLOOR_PCT 可调）。
                        //   k 取"能满足下限的最小值" ⇒ 优先低 k / 高原生帧；
                        //   cap = hz/k 只负责防超供，不再要求把面板填满。
                        double fp = 0.85;
                        if (const char* e = std::getenv("MGPU_FSR_FLOOR_PCT")) {
                            const double v = std::atof(e);
                            if (v >= 50.0 && v <= 100.0) { fp = v / 100.0; }
                        }
                        gc.floor_hz = panel_hz * fp;
                        uint32_t kx = 4u;
                        if (const char* e = std::getenv("MGPU_MFG_INTERP")) {
                            const int v = std::atoi(e);
                            if (v >= 2 && v <= 5) { kx = static_cast<uint32_t>(v) + 1u; }
                        }
                        if (const char* e = std::getenv("MGPU_FSR_KMAX")) {
                            const int v = std::atoi(e);
                            if (v >= 2 && v <= 6) { kx = static_cast<uint32_t>(v); }
                        }
                        // ★ KMIN=N 锁死档位（=N 时完全不换档）：本场景 k=3 恰好卡在
                        //   in=38.7 的边界，下探后场景一抖就掉到 86~105Hz；锁 4 可消除。
                        uint32_t kn = 2u;
                        if (const char* e = std::getenv("MGPU_FSR_KMIN")) {
                            const int v = std::atoi(e);
                            if (v >= 2 && v <= 6) { kn = static_cast<uint32_t>(v); }
                        }
                        if (const char* e = std::getenv("MGPU_FSR_DWELL_MS")) {
                            const int v = std::atoi(e);
                            if (v >= 200 && v <= 60000) {
                                gc.dwell_ns = static_cast<int64_t>(v) * 1000000LL;
                            }
                        }
                        if (const char* e = std::getenv("MGPU_FSR_SETTLE_MS")) {
                            const int v = std::atoi(e);
                            if (v >= 0 && v <= 5000) {
                                gc.settle_ns = static_cast<int64_t>(v) * 1000000LL;
                            }
                        }
                        gc.k_max = kx;
                        gc.k_min = (kn <= kx) ? kn : kx;
                        h.fsr_gear.SetConfig(gc);
                        h.fsr_gear.Reset();
                        h.fsr_configured = true;
                        std::printf("[host] fsr lane: H=%.0f Hz floor=%.0f (%.0f%% panel) "
                                    "k_max=%u dwell=%.0fms settle=%.0fms\n",
                                    gc.hz, h.fsr_gear.config().floor_hz,
                                    (panel_hz > 1.0)
                                        ? (100.0 * h.fsr_gear.config().floor_hz / panel_hz)
                                        : 0.0,
                                    gc.k_max,
                                    static_cast<double>(gc.dwell_ns) / 1e6,
                                    static_cast<double>(gc.settle_ns) / 1e6);
                        std::fflush(stdout);
                    }
                    const double ivp = h.iv_in.median();
                    const double ivm = (ivp > 0.5) ? ivp : iv.median();
                    const auto pm = h.fg.pacing_meter();
                    mgpu::runtime::FsrGear::Input gi;
                    gi.now_ns   = static_cast<int64_t>(qpc_us()) * 1000;
                    gi.in_hz    = (ivm > 0.5) ? (1000.0 / ivm) : 0.0;
                    gi.outputs  = pm.outputs;
                    gi.batches  = static_cast<uint32_t>(pm.batches);
                    // ★ 下探策略输入（docs/rewrite/35 §1.3）：输入抖动 + 累计网格前移
                    gi.in_var   = h.iv_in.spread();
                    gi.slips    = pm.ready_timeouts;   // cpu_pace 下 = cpuSlips
                    gi.want_run = !want1x;
                    const auto go = h.fsr_gear.Step(gi);
                    const bool reg = (!want1x) &&
                        (go.mode != mgpu::runtime::FsrGear::Mode::Commission);
                    const double tnl = now_ms();
                    if (reg) {
                        if (go.reset) {
                            h.fg_k = static_cast<int>(go.k);
                            (void)h.fg.set_interp(go.k > 1u ? (go.k - 1u) : 0u);
                            (void)h.fg.set_enabled(go.k > 1u);
                            if (h.sync != nullptr) { h.sync->df_lim_k = h.fg1x ? 1u : go.k; }
                            const int64_t Tns = static_cast<int64_t>(
                                std::llround(1e9 / h.fsr_gear.hz()));
                            h.fg.pacing_set_fixed_interval_ns(go.fixed_t ? Tns : 0);
                            h.fg.pacing_reanchor();
                            h.fg1x = false;
                        }
                        h.fg_target_k = static_cast<int>(go.k);
                    }
                    if (go.reset || tnl - h.fsr_log_ms >= 1000.0) {
                        h.fsr_log_ms = tnl;
                        std::printf("[host] fsr: mode=%u act=%u k=%u cap=%.1f in=%.1f "
                                    "pin=%d out=%.0f harv=%.0f%% T=%s bo=%ux%s\n",
                                    static_cast<unsigned>(go.mode),
                                    static_cast<unsigned>(go.action),
                                    go.k, go.cap_hz, gi.in_hz, go.pinned ? 1 : 0,
                                    gi.in_hz * static_cast<double>(go.k),
                                    (panel_hz > 1.0)
                                        ? (100.0 * gi.in_hz * static_cast<double>(go.k) / panel_hz)
                                        : 0.0,
                                    go.fixed_t ? "fixed" : "auto", go.backoff_x,
                                    reg ? "" : " (free)");
                        std::fflush(stdout);
                    }
                }
            }
            const uint32_t cfgk = (h.fg_k > 1) ? static_cast<uint32_t>(h.fg_k) : 1u;
            if (want1x && !h.fg1x) {
                // ★ 47（三态菜单卡顿/卡死的根因）：1X **只关 enabled，不动 interp**。
                //   `SetNumInterpolatedFrames` 会让 XeFG 重建资源（模型/描述符/历史），
                //   原来进菜单 set_interp(0)、出菜单 set_interp(k-1) ⇒ 每次开关冻 4–6 s，
                //   与 present 竞态时表现为卡死。OptiScaler 的 1X 也只调 SetEnabled
                //   （`SetGenerationOff` 注释："XeFG keeps its count, so nothing is rebuilt"）。
                h.fg1x_k = h.fg_k;                 // 记住库当前 count 对应的 k
                (void)h.fg.set_enabled(false);
                h.fg1x = true;
                h.fg1x_t0_ms = static_cast<uint64_t>(GetTickCount64());
                if (h.sync != nullptr) { h.sync->df_lim_k = 1u; }   // 1X：生产端限制≤屏幕最大刷新率(120Hz)
                ++h.n_1x_enter;
                std::printf("[host] 1X: fg_enabled=0 -> FG off (menu/loading), interp KEPT at k=%d\n",
                            h.fg1x_k);
                std::fflush(stdout);
            } else if (!want1x && h.fg1x) {
                (void)h.fg.set_enabled(true);
                // ★ 2026-12-26（85 §17）：1X 退出 → history reset（self-pair x2；同上方注释）
                mgpu::host::own_presenter_request_reset_history(
                    static_cast<mgpu::host::OwnPresenter*>(h.own_presenter));
                // 只有目标 k 与"进 1X 时的 k"不同才改 interp（正常开关菜单 ⇒ 一次也不改）
                const bool need_int = (cfgk != static_cast<uint32_t>(h.fg1x_k > 1 ? h.fg1x_k : 1));
                if (need_int) {
                    (void)h.fg.set_interp(cfgk > 1 ? (cfgk - 1u) : 0u);
                    ++h.n_1x_interp_restore;
                }
                h.fg1x = false;
                const uint64_t now1x = static_cast<uint64_t>(GetTickCount64());
                const uint64_t d1x = (h.fg1x_t0_ms != 0ull && now1x >= h.fg1x_t0_ms)
                                         ? (now1x - h.fg1x_t0_ms) : 0ull;
                h.fg1x_t0_ms = 0ull;
                std::printf("[host] FG on: fg_enabled=%u -> k=%u (1X exit, interp_changed=%d, 1x_ms=%llu)\n",
                            (h.sync != nullptr) ? h.sync->fg_enabled : 0u, cfgk,
                            need_int ? 1 : 0, static_cast<unsigned long long>(d1x));
                std::fflush(stdout);
            }
            LARGE_INTEGER fq{}, qp{};
            QueryPerformanceFrequency(&fq); QueryPerformanceCounter(&qp);
            uint64_t per = (vcfg.c_max_hz > 0.0 && fq.QuadPart > 0)
                ? static_cast<uint64_t>(fq.QuadPart / static_cast<uint64_t>(vcfg.c_max_hz)) : 0ull;
            // ★ cap AIMD（MGPU_CAP_AIMD=1）：小步探针跟踪场景能力（见 §16）。
            //   只在弱反压 lane + 固定档位下生效；默认关，不影响已验证配置。
            static mgpu::runtime::CapAimd s_capAimd{};
            static bool s_capAimdInit = false;
            static double s_capLastHz = 0.0;
            static const bool s_capAimdOn =
                mgpu::env_flag_value(std::getenv("MGPU_CAP_AIMD"), false);
            const int fm_lane2 = mgpu::fg::xefg_pacing::flip_meter_lane();
            const bool weak_lane2 = (fm_lane2 == 2 || fm_lane2 == 3 || fm_lane2 == 4);
            if (s_capAimdOn && weak_lane2 && !h.k_auto && h.fg_k >= 2 &&
                vcfg.c_max_hz > 1.0 && fq.QuadPart > 0) {
                static const double s_capEta = [] {
                    const char* e = std::getenv("MGPU_CAP_ETA");
                    const double v = (e != nullptr) ? std::atof(e) : 0.0;
                    return (v > 0.50 && v <= 1.0) ? v : 0.94;
                }();
                if (!s_capAimdInit) {
                    s_capAimd.SetCap(vcfg.c_max_hz * s_capEta / static_cast<double>(h.fg_k));
                    s_capAimdInit = true;
                    s_capLastHz = s_capAimd.Cap();
                }
                const int64_t nowNsA = static_cast<int64_t>(
                    static_cast<double>(qp.QuadPart) * 1e9 / static_cast<double>(fq.QuadPart));
                const double iv_ms_now = h.iv_in.median();
                const double in_hz_now = (iv_ms_now > 0.5) ? (1000.0 / iv_ms_now) : 0.0;
                const auto ao = s_capAimd.OnWindow(nowNsA, in_hz_now);
                if (ao.shrank || ao.grew ||
                    (ao.cap_hz != s_capLastHz && !ao.probing)) {
                    std::printf("[host] cap aimd: %.1f Hz%s%s (in=%.1f L=%.1f U=%.1f pin=%d)\n",
                                ao.cap_hz, ao.probing ? " [probe]" : "",
                                ao.shrank ? " backoff" : (ao.grew ? " grow" : ""),
                                in_hz_now, ao.lo_hz, ao.hi_hz, ao.pinned ? 1 : 0);
                    std::fflush(stdout);
                }
                s_capLastHz = ao.cap_hz;
                // ★ A：k 选档。`pinned=false` 连续 3 窗 ⇒ cap 根本没绑定 = 能力不足 ⇒ 升档。
                //   成对动作：cap 同步改成 C·η/k_new ⇒ **out 不变**；并重锚网格。
                static int s_unpinnedRun = 0;
                static double s_gearMs = 0.0;
                if (!ao.pinned) ++s_unpinnedRun; else s_unpinnedRun = 0;
                if (s_unpinnedRun >= 3 && h.fg_k < 4 &&
                    now_ms() - s_gearMs > 2000.0 && in_hz_now > 10.0) {
                    ++h.fg_k;
                    s_gearMs = now_ms();
                    s_unpinnedRun = 0;
                    (void)h.fg.set_interp(h.fg_k > 1 ? static_cast<uint32_t>(h.fg_k - 1) : 0u);
                    (void)h.fg.set_enabled(h.fg_k > 1);
                    s_capAimd.SetCap(vcfg.c_max_hz * s_capEta / static_cast<double>(h.fg_k));
                    mgpu::fg::xefg_pacing::flip_meter_reanchor();
                    std::printf("[host] k gear: %d (under-supply: cap not binding) -> cap %.1f Hz\n",
                                h.fg_k, s_capAimd.Cap());
                    std::fflush(stdout);
                }
                const double capNow = s_capAimd.Cap();
                if (capNow > 1.0) {
                    per = static_cast<uint64_t>(static_cast<double>(fq.QuadPart) /
                                                (capNow * static_cast<double>(h.fg_k)));
                }
            }
            h.ctl.set_clock(per, static_cast<uint64_t>(qp.QuadPart));
            // ★ S4（2026-12-08）：**条件限帧**。
            //   弱反压 lane（os / legacy / driver）要的是"输入自由"，仅在**物理上呈现不了**时
            //   （k·in > VRR_max）才把上限发布下去；其余时间发布 `k=1`（= 生产者自由）。
            //   强反压 lane（fsr3）保持原样（它自己会用栅栏把游戏拉慢）。
            static const bool pace_forced = std::getenv("MGPU_HOST_PACE") != nullptr;
            const int fm_lane = mgpu::fg::xefg_pacing::flip_meter_lane();
            const bool weak_lane = (fm_lane == 2 || fm_lane == 3 || fm_lane == 4);
            bool over = false;
            if (weak_lane && !pace_forced) {
                const double dv_ms = h.iv_in.median();
                const double cap_hz = (vcfg.c_max_hz > 1.0) ? vcfg.c_max_hz : 120.0;
                const uint32_t kk2 = (h.fg_k > 0) ? static_cast<uint32_t>(h.fg_k) : 1u;
                // 滞回 + 最短驻留：进入 ON 需 >97%，退出需 <93% 且已保持 ≥1s
                //   （真机实测：无滞回时 in 骑在阈值上 ⇒ cap 每 50ms 抖一次，反而顶住 present）
                static bool s_capOn = false;
                static double s_capSince = 0.0;
                const double tn2 = now_ms();
                const double demand = (dv_ms > 0.5) ? double(kk2) * 1000.0 / dv_ms : 0.0;
                if (demand > 1.0) {
                    if (!s_capOn && demand > cap_hz * 0.97) {
                        s_capOn = true; s_capSince = tn2;
                    } else if (s_capOn && demand < cap_hz * 0.93 &&
                               tn2 - s_capSince > 1000.0) {
                        s_capOn = false; s_capSince = tn2;
                    }
                }
                over = s_capOn;
                if (h.pace_pub && h.sync != nullptr) {
                    static bool over_logged = false;
                    if (over != over_logged) {
                        over_logged = over;
                        std::printf("[host] pace cap: %s (in=%.1f x k=%u = %.0f vs %.0f Hz)\n",
                                    over ? "ON (over-supply)" : "OFF (input free)",
                                    dv_ms > 0.5 ? 1000.0 / dv_ms : 0.0, kk2,
                                    dv_ms > 0.5 ? double(kk2) * 1000.0 / dv_ms : 0.0, cap_hz);
                        std::fflush(stdout);
                    }
                }
                // ★★ 2026-12-13（**"measure 通过但永远停在 1X"的根因**）：
                //   这里原来只看 `over`（k·in > cap）。k=2、in=60 时 2×60=120 **等于** cap，
                //   不算超供 ⇒ 每 50ms 都把状态 `set_pace_free()` 打回 1X
                //   ⇒ 实测 `[fsm] state=2(RUN)` 下一拍就变 `state=0`，呈现永远 60/s。
                //   而三态机的语义是：**MEASURE 结束后由 FSM 决定进 RUN**，之后的
                //   "动态稳定"靠 FA 态的 credit 回压收敛（用户口径），不是靠"是否超供"退回。
                //   ⇒ 已经处于 RUN 时保持固定档（只更新 k），只在 1X/MEASURE 才放行自由输入。
                if (over || h.ctl.state() == mgpu::fg::FgState::Run) {
                    h.ctl.set_fixed(cfgk);
                    // ★ 2026-12-24（重连后 60fps 未限帧根因）：DfSync 是跨 worker 进程复用的共享块；
                    //   上一轮 1X 退出把 df_lim_k 写成 1，新 worker 若不在固定档路径重新写回 cfgk，
                    //   producer 的 pace_view 会优先用 df_lim_k=1 → 限帧 tick=1/C(8.3ms) → 游戏/发布
                    //   跑满 60fps，而 consumer 仍 30 批/s ⇒ 每批 MV/颜色跳过 1~3 帧（pair2 gap、
                    //   插值抖动错乱）。固定档/弱反压两分支都必须同步 df_lim_k。
                    if (h.sync != nullptr) { h.sync->df_lim_k = h.fg1x ? 1u : cfgk; }
                } else {
                    h.ctl.set_pace_free();
                    if (h.sync != nullptr) { h.sync->df_lim_k = 1u; }
                }
            } else {
                h.ctl.set_fixed(cfgk);
                if (h.sync != nullptr) { h.sync->df_lim_k = h.fg1x ? 1u : cfgk; }
                // ★★ 2026-12-13（**lock_frame 的关键做法**）：固定档也要给库设
                //   `frameRenderTime = k × 1/C` —— 库里叫 pacing，pinned to m vblanks
                //   之后 XeFG **异步** pacing（Present 立即返回，库自己按 vblank 提交）。
                //   不设的话库走同步模式：实测 library 的 Present 阻塞 22-26ms。
                {
                    static int64_t s_last_int = -1;
                    const double hz = (vcfg.c_max_hz > 20.0) ? vcfg.c_max_hz : 120.0;
                    const int64_t want_int =
                        static_cast<int64_t>(static_cast<double>(cfgk) * 1e9 / hz);
                    if (want_int != s_last_int) {
                        s_last_int = want_int;
                        h.fg.pacing_set_fixed_interval_ns(want_int);
                        h.fg.pacing_reanchor();
                        std::printf("[host] fixed-k pacing: frameRenderTime=%.3fms (k=%u, %.0fHz)\n",
                                    static_cast<double>(want_int) / 1e6, cfgk, hz);
                        std::fflush(stdout);
                    }
                }
            }
            if (h.pace_pub && h.sync != nullptr) { h.ctl.publish(*h.sync); }
            if (h.credit_on && h.sync != nullptr) { h.sync->df_credit_flags = mgpu::kDfCreditPresented; }
        }
    }
    // 33：会话心跳 + phase 观测（每 100ms 自节流；握手阶段后续单独接管）。
    host_session_tick(h);
    // 输入诊断：光标命中测试 + 前台归属。用来判定"点不进游戏"到底是
    //   （a）我们的覆盖层吃掉了命中（under=我们），还是
    //   （b）命中已经到游戏但游戏没被激活（fg≠game）。
    if (h.input_diag && h.game != nullptr) {
        const double tdiag = now_ms();
        if (tdiag - static_cast<double>(h.diag_ms) > 1000.0) {
            h.diag_ms = static_cast<uint64_t>(tdiag);
            // 前台改为"点击覆盖层时拉回"(见 WndProc)；这里只维持覆盖层置顶。
            // 前台化游戏可能把它抬到覆盖层之上——之后**无条件**把覆盖层重压回 topmost。
            //   （这是 Magpie 的"自维护置顶"配合；SWP_NOACTIVATE 不影响游戏焦点。）
            SetWindowPos(h.win, HWND_TOPMOST, 0, 0, 0, 0,
                         SWP_NOMOVE | SWP_NOSIZE | SWP_NOACTIVATE);
            POINT cp{};
            (void)GetCursorPos(&cp);
            const HWND under = WindowFromPoint(cp);
            DWORD pid_u = 0u;
            if (under != nullptr) { (void)GetWindowThreadProcessId(under, &pid_u); }
            char cls[64] = {0};
            if (under != nullptr) { (void)GetClassNameA(under, cls, 63); }
            const HWND fg = GetForegroundWindow();
            DWORD pid_f = 0u;
            if (fg != nullptr) { (void)GetWindowThreadProcessId(fg, &pid_f); }
            const DWORD mypid = GetCurrentProcessId();
            const char* who = (pid_u == mypid) ? "OVERLAY"
                            : ((pid_u == h.game_pid) ? "GAME" : "other");
            const double since_pres = (h.last_pres_ms != 0ull)
                ? (tdiag - static_cast<double>(h.last_pres_ms)) : -1.0;
            if (since_pres > 700.0 || since_pres < 0.0) {
                const uint64_t pub = h.ring.published();
                std::printf("[stall] since_present=%.0fms drain_fail=%llu "
                            "ring_starve=%llu mv_fail=%llu ring_pub=%llu\n",
                            since_pres, static_cast<unsigned long long>(h.n_drain_fail),
                            static_cast<unsigned long long>(h.n_ring_starve),
                            static_cast<unsigned long long>(h.n_mv_fail),
                            static_cast<unsigned long long>(pub));
            }
            std::printf("[diag] fwd=%ld cursor=(%ld,%ld) under=%s cls=%s | fg_is_game=%d "
                        "fg_is_overlay=%d\n",
                        fwd::count, static_cast<long>(cp.x), static_cast<long>(cp.y),
                        who, cls,
                        (pid_f == h.game_pid) ? 1 : 0,
                        (pid_f == mypid) ? 1 : 0);
        }
    }
}

}  // namespace mgpu::host
