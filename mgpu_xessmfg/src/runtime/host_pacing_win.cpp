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
#include "mgpu/runtime/k_capacity.h"   // MEASURE 辅助棘轮（k_from_measure）

namespace mgpu::host {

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

    // ★ 2026-12-16：全程上限（包括 1X/菜单）——每次控制面都把屏幕最大刷新率写入协议，
    //   生产端限帧器据此保证任何状态下交付率不超过屏幕最大刷新率。
    if (h.sync != nullptr) {
        const uint32_t cap = static_cast<uint32_t>(h.panel_hz + 0.5);
        if (cap >= 20u && h.sync->cap_max_hz != cap) { h.sync->cap_max_hz = cap; }
    }

    // §27.12 生产者重排版（anchor 代次变化 = 菜单/分辨率切换）后必须重开映射，
    //   并按新的槽尺寸重建"上采样"。不做这一步，映射会过期 -> 之后每一帧都读脏。
    if (h.game_mode && h.mv_on) {
        const double tr = now_ms();
        if (tr - static_cast<double>(h.reinit_ms) >= 500.0) {
            h.reinit_ms = static_cast<uint64_t>(tr);
            if (h.ring.poll_reinit(h.dev.Get())) {
                uint32_t nw = h.ring.stream_width(mgpu::fg::xm::kStreamMv);
                uint32_t nh = h.ring.stream_height(mgpu::fg::xm::kStreamMv);
                if (nw == 0u || nh == 0u) { nw = h.ssw; nh = h.ssh; }
                std::printf("[host] ring re-init (producer re-layout): %ux%u -> %ux%u\n",
                            h.ssw, h.ssh, nw, nh);
                if (nw != h.ssw || nh != h.ssh) {
                    h.ssw = nw; h.ssh = nh;
                    // 源尺寸变了 -> 上采样实例重建（旧的是按旧源尺寸建的 SRV）
                    h.up = mgpu::fg::MvDepthUpscale{};
                    if (!h.up.init(h.dev.Get(), h.W, h.H)) {
                        std::printf("[host] upscale re-init failed\n");
                    }
                }
            }
        }
    }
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
            ci.want_1x = (h.sync != nullptr &&
                          h.sync->fg_valid == mgpu::kDfFgFlagValid &&
                          h.sync->fg_enabled == 0u);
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
                    return (v >= 2) ? static_cast<uint32_t>(v) : 4u;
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
                if (h.sync != nullptr) { h.sync->df_lim_k = h.fg1x ? 1u : 2u; }
                std::printf("[host] 1X: fg_enabled=0 -> FG off (menu/loading), interp KEPT at k=%d\n",
                            h.fg1x_k);
                std::fflush(stdout);
            } else if (!ci.want_1x && h.fg1x) {
                (void)h.fg.set_enabled(true);
                const uint32_t cfgk = (h.fg_k > 1) ? static_cast<uint32_t>(h.fg_k) : 1u;
                const uint32_t wask = (h.fg1x_k > 1) ? static_cast<uint32_t>(h.fg1x_k) : 1u;
                const bool need_int = (cfgk != wask);
                if (need_int) { (void)h.fg.set_interp(cfgk > 1u ? (cfgk - 1u) : 0u); }
                h.fg1x = false;
                std::printf("[host] FG on: fg_enabled=%u -> k=%u (1X exit, interp_changed=%d)\n",
                            (h.sync != nullptr) ? h.sync->fg_enabled : 0u, cfgk, need_int ? 1 : 0);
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
            if (co.state == mgpu::fg::FgState::Run && mk.k != 0u && !s_k_landed) {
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
                const bool want1x_now = (h.sync != nullptr &&
                                         h.sync->fg_valid == mgpu::kDfFgFlagValid &&
                                         h.sync->fg_enabled == 0u);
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
                mgpu::fg::KStepIn pin;
                pin.fin_hz   = (h.sync != nullptr && h.sync->cap.period_p50_us > 0u)
                               ? (1.0e6 / static_cast<double>(h.sync->cap.period_p50_us)) : 0.0;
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
                    return (v >= 2 && v <= 6) ? static_cast<uint32_t>(v) : 4u;
                }();
                pin.k_max = s_auto_kmax;
                pin.rate_tol = 0.08;
                const mgpu::fg::KStepOut ks = mgpu::fg::plan_k_step(pin);
                const uint32_t cur_k = pin.k_cur;
                uint32_t applied_k = cur_k;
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
                // ★ 51 §2.1（2026-12-13 修）：`df_lim_k` **只在 RUN 写**。
                //   实测/推理：MEASURE 期望"无删失"测 w，但这里若无条件写 next_k，生产端会提前
                //   把输入限到 cap/next_k ⇒ w 被低估 ⇒ planner 更不敢升 k（自锁）。
                //   与下面 fsr_gear 路径的口径保持一致：非 RUN 一律写 1（放开输入）。
                if (h.sync != nullptr) {
                    h.sync->df_lim_k = h.fg1x ? 1u : ((co.state == mgpu::fg::FgState::Run) ? applied_k : 1u);
                }
            }
        }
    } else if (h.game_mode && h.sess_ready) {
        // 固定档（MGPU_HOST_FG_K>0）：每 100ms 发布 pace/credit，让生产端限帧器把
        //   游戏钉到 k/C（v3 §26.27 教训：固定档不发 = 生产端不被限帧 = 冻结风险）。
        //   菜单/DLSS-G 关(fg_enabled==0)时临时关 FG（1X 直通画面），避免卡死。
        const double tn = now_ms();
        if (tn - static_cast<double>(h.ctl_ms) >= 100.0) {
            h.ctl_ms = static_cast<uint64_t>(tn);
            const bool want1x = (h.sync != nullptr &&
                                 h.sync->fg_valid == mgpu::kDfFgFlagValid &&
                                 h.sync->fg_enabled == 0u);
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
                if (h.sync != nullptr) { h.sync->df_lim_k = 1u; }   // 1X：生产端限制≤屏幕最大刷新率(120Hz)
                ++h.n_1x_enter;
                std::printf("[host] 1X: fg_enabled=0 -> FG off (menu/loading), interp KEPT at k=%d\n",
                            h.fg1x_k);
                std::fflush(stdout);
            } else if (!want1x && h.fg1x) {
                (void)h.fg.set_enabled(true);
                // 只有目标 k 与"进 1X 时的 k"不同才改 interp（正常开关菜单 ⇒ 一次也不改）
                const bool need_int = (cfgk != static_cast<uint32_t>(h.fg1x_k > 1 ? h.fg1x_k : 1));
                if (need_int) {
                    (void)h.fg.set_interp(cfgk > 1 ? (cfgk - 1u) : 0u);
                    ++h.n_1x_interp_restore;
                }
                h.fg1x = false;
                std::printf("[host] FG on: fg_enabled=%u -> k=%u (1X exit, interp_changed=%d)\n",
                            (h.sync != nullptr) ? h.sync->fg_enabled : 0u, cfgk,
                            need_int ? 1 : 0);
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
                } else {
                    h.ctl.set_pace_free();
                }
            } else {
                h.ctl.set_fixed(cfgk);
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
