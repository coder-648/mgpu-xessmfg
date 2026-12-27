// ============================================================================
//  mgpu_xessmfg / runtime / host_window_win.cpp
//
//  **遥测面**：stage_window —— 每秒一行（人类可读）+ JSONL + OSD + loop 分解 +
//  k 预算守卫 + P29 结构化 CSV。纯报告，不参与单帧时序。
// ============================================================================
#include "mgpu/runtime/host_ctx.h"
#include "mgpu/runtime/gpu_busy_dxgk.h"
#include "mgpu/runtime/cap.h"          // cap_view（能力快照）
#include "mgpu/runtime/k_capacity.h"   // ★ 能力上限影子读数（只打印，不改 k）
#include "mgpu/runtime/pair_rate.h"    // ★ 配对率：滚动窗口（miss 已按帧计）

namespace mgpu::host {

// ★ 2026-12-21（V4/V5）：新 CeilingSelector 接管时关闭旧的 k 预算 over-supply 降档守卫
//   （否则换档后的瞬态超供会把新状态机刚升上去的 k 又降回去 —— V5 rand 实测）
static bool host_window_k_ceiling_on() {
    static const bool v = [] {
        const char* e = std::getenv("MGPU_K_CEILING");
        return (e != nullptr) && (e[0] == '1');
    }();
    return v;
}

// ----------------------------------------------------------------------------
//  stage_window —— 观测面：每秒遥测（打印 / jsonl / OSD / loop 分解 / k 预算守卫 / P29）
//    纯报告与窗口级 k 调整，不参与单帧时序。
// ----------------------------------------------------------------------------
void stage_window(LoopState& lc) {
    HostCtx& h = lc.h;
    VrrConfig& vcfg = lc.vcfg;
    VrrPolicy& policy = lc.policy;
    const int env_present = lc.env_present;
    std::FILE* jf = lc.jf;
    DurationRing& dur = lc.dur;
    InputIntervalRing& iv = lc.iv;
    DXGI_FRAME_STATISTICS& fs_prev = lc.fs_prev;
    bool& have_fs = lc.have_fs;
    uint32_t& n_pres = lc.n_pres;
    uint32_t& n_fail = lc.n_fail;
    uint64_t& cap_prev = lc.cap_prev;
    uint64_t& acq_prev = lc.acq_prev;
    uint32_t& fg_pres_prev = lc.fg_pres_prev;
    double& last_win = lc.last_win;
    const double rate = lc.rate;


    // ------------------------------------------------ 每秒遥测 ----
    const double tn = now_ms();
    if (tn - last_win >= 1000.0) {
        const double win_dt = tn - last_win;
        last_win = tn;
        double p50 = 0.0, p99 = 0.0, mx = 0.0;
        dur.percentile(p50, p99, mx);
        const double ivmed = iv.median();
        // ★ 2026-12-15：先给一个 fallback（批率 1/批间隔）；真正的"上屏输出帧率"
        //   在拿到 DXGI FrameStatistics 后用 ΔPresentCount/Δt 覆盖（见下面 stats 块）。
        double out_meas = (ivmed > 0.05) ? (1000.0 / ivmed) : 0.0;
        // 输入率：P1 = 抓到的帧（游戏自身帧率）；P0 = 我们请求的速率
        const uint32_t cap_delta = static_cast<uint32_t>(h.cap_frames - cap_prev);
        const double in_hz = h.game_mode
            ? (static_cast<double>(cap_delta) * 1000.0 /
               std::max(1.0, win_dt))
            : rate;
        cap_prev = h.cap_frames;
        const uint32_t acq_delta = static_cast<uint32_t>(h.n_acq - acq_prev);
        acq_prev = h.n_acq;
        // ★ 2026-12-20：`in`（cap_frames 差分 = acquire 成功的帧/批率）是**我们自己取到**的速率
        //   （限帧器 Hold 时≈C/k，还受消费循环吞吐限制）；并不代表游戏/生产端的供给能力。
        //   这里另算 `psup` = 生产端已发布帧率（共享 ctl.frames_published 差分）用于区分
        //   “游戏供给不足” vs “消费侧取不上来(loop/take/GPU)”。
        static uint64_t s_pub_prev = 0ull;
        const uint64_t pub_now = h.ring.published();
        const uint64_t pub_delta = (pub_now >= s_pub_prev) ? (pub_now - s_pub_prev) : 0ull;
        s_pub_prev = pub_now;
        const double pub_hz = (win_dt > 0.0)
            ? (static_cast<double>(pub_delta) * 1000.0 / win_dt) : 0.0;
        // FG 打开时，输出率 = k × 输入率（XeFG 每批插 k-1 帧）
        double out_decl_hz = (in_hz > 1.0) ? in_hz : rate;
        if (h.fg_on && h.fg_k > 1) { out_decl_hz *= static_cast<double>(h.fg_k); }

        // ---- ★ 能力上限影子读数（docs/rewrite/51 §4 / k_capacity.h）--------------
        //   限帧器把输入钉到 C/k 之后，`in` 不再携带"渲染卡能供多少"的信息
        //   （ratio ≡ 1.0，k=4/in=30 与 k=3/in=38.5 都"在带内"）。
        //   但生产者的时间戳是分离的：begin --work--> endw --wait--> present，
        //   所以 `period − wait` = work + outside **与我们的闸门无关**：
        //       nat_lo = 1e6/(period−wait)   保守输入率（帧外时间不可压缩）
        //       nat_hi = 1e6/work_p50        乐观输入率（帧外时间可压缩）
        //   ⇒ 稳态下第一次能看到"渲染卡最大输出帧" out_max = min(C, k_max·nat_lo)，
        //     以及命中 C 所需的 k（k_need）。这里**只打印**，不改 k（先影子跑几轮）。
        //   关掉：MGPU_CAP_LOG=0。
        {
            static const bool s_cap_log =
                mgpu::env_flag_value(std::getenv("MGPU_CAP_LOG"), true);
            static const uint32_t s_kcap_kmax = [] {
                const char* e = std::getenv("MGPU_HOST_FG_K");
                const int v = (e != nullptr) ? std::atoi(e) : 0;
                return (v >= 2) ? static_cast<uint32_t>(v) : 6u;
            }();
            if (s_cap_log && h.sync != nullptr &&
                h.sync->cap.valid == mgpu::kDfSyncCapability) {
                // v2 决策核（k_capacity.h）：只用两个可观测的量 —— 我们插进去的
                // wait 与真实交付率；v1 的 nat 在这里降级为诊断（work 不是不变量）。
                mgpu::fg::KCapWindow cw{};
                cw.in_hz       = in_hz;
                cw.out_decl_hz = out_decl_hz;
                cw.wait_p50_us = static_cast<double>(h.sync->cap.wait_p50_us);
                cw.samples     = h.sync->cap.work_n;

                static mgpu::fg::KCapGovernorV2 s_kcap{};
                static bool s_kcap_init = false;
                if (!s_kcap_init) {
                    mgpu::fg::KCapConfigV2 kc{};
                    kc.c_hz  = vcfg.c_max_hz;
                    kc.k_min = 2u;
                    kc.k_max = s_kcap_kmax;
                    s_kcap.configure(kc);
                    s_kcap_init = true;
                }
                const auto co = s_kcap.step(cw, static_cast<int64_t>(tn * 1e6));
                const char* stn = (co.state == mgpu::fg::KCapState::Free)    ? "Free"
                                : (co.state == mgpu::fg::KCapState::HeldAtC) ? "HeldAtC"
                                : (co.state == mgpu::fg::KCapState::Starved) ? "Starved"
                                                                             : "Invalid";
                const char* actn = (co.act == mgpu::fg::KCapGovernorV2::Action::Up)   ? "Up"
                                 : (co.act == mgpu::fg::KCapGovernorV2::Action::Down) ? "Down"
                                 : (co.act == mgpu::fg::KCapGovernorV2::Action::Start) ? "Start"
                                                                                      : "Hold";

                // v1 诊断（只在 wait≈0 时有意义，见 51 §6.2）
                mgpu::fg::KCapSample cs{};
                cs.work_p50_us   = static_cast<double>(h.sync->cap.work_p50_us);
                cs.work_p95_us   = static_cast<double>(h.sync->cap.work_p95_us);
                cs.wait_p50_us   = static_cast<double>(h.sync->cap.wait_p50_us);
                cs.period_p50_us = static_cast<double>(h.sync->cap.period_p50_us);
                cs.samples       = h.sync->cap.work_n;
                const mgpu::fg::KCapEstimate ce = mgpu::fg::estimate_k_capacity(
                    cs, vcfg.c_max_hz, 2u, s_kcap_kmax);

                const uint32_t kc = static_cast<uint32_t>(h.fg_k > 0 ? h.fg_k : 1);
                // ★ 2026-12-27（修订）：渲染卡绑定诊断。
                //   注意：RE Engine 走 reflex 相位（限帧睡在游戏的 NvAPI_D3D_Sleep 里、帧中间），
                //   此时 `work`(end_work−begin，begin=上一帧 Present) ≈ **整帧周期**（含我们的 sleep），
                //   所以不能用 gamegpu/work 当"CPU/GPU 绑定"判据（那只是占用率）。
                //   这里改成三条可判读的量：
                //     tick   = k·1000/C              这一档的帧预算
                //     gpu%   = gamegpu / tick        当前 k 下渲染卡被游戏占的比例
                //     next%  = gamegpu / tick(k−1)   降到 k−1 时渲染卡会到多少（>100 = 必然撑不住）
                //     own    = work − wait           游戏线程自身活动时间（reflex 下 work 含 sleep）
                //   bound 标签只按 next% 判：GPU = k−1 已超 100%（GPU 顶住，不能降档）；
                //                             TIGHT = next% ≥ 85%；SLACK = 还有余量（限制在别处）。
                double g_gpu = 0.0;
                const double g_work = cs.work_p50_us / 1000.0;
                const double g_wait = cs.wait_p50_us / 1000.0;
                if (h.sync != nullptr && h.sync->gpu_own.valid == mgpu::kDfGpuOwnValid) {
                    g_gpu = static_cast<double>(h.sync->gpu_own.p50_us) / 1000.0;
                }
                const double g_tick = (vcfg.c_max_hz > 0.0)
                                          ? (static_cast<double>(kc) * 1000.0 / vcfg.c_max_hz)
                                          : 0.0;
                const double g_tick_dn = (vcfg.c_max_hz > 0.0 && kc > 1u)
                                             ? (static_cast<double>(kc - 1u) * 1000.0 / vcfg.c_max_hz)
                                             : 0.0;
                const double g_pct  = (g_tick > 0.0) ? (100.0 * g_gpu / g_tick) : 0.0;
                const double g_next = (g_tick_dn > 0.0) ? (100.0 * g_gpu / g_tick_dn) : 0.0;
                const char* g_bind = (g_gpu <= 0.0) ? "?"
                                   : (g_next >= 100.0) ? "GPU"
                                   : (g_next >= 85.0) ? "TIGHT" : "SLACK";
                const double g_own = (g_work > g_wait) ? (g_work - g_wait) : 0.0;
                std::printf("[host] cap: %s %s sim_k=%u k_need=%u out=%.3f wait=%.1fms "
                            "in=%.1f (C=%.0f k=%u%s) | nat=%.1f out_max=%.1f work=%.1f n=%u"
                            " | gamegpu=%.1f gpu%%=%.0f%% next%%=%.0f%% bound=%s tick=%.1f own=%.1f over=%d\n",
                            stn, actn, co.k, co.k_need, co.out_ratio,
                            cw.wait_p50_us / 1000.0, cw.in_hz, vcfg.c_max_hz, kc,
                            co.infeasible ? " INFEASIBLE" : "",
                            ce.valid ? ce.nat_lo_hz : 0.0, ce.valid ? ce.out_max_hz : 0.0,
                            g_work, cs.samples,
                            g_gpu, g_pct, g_next, g_bind, g_tick, g_own,
                            (g_tick > 0.0 && g_work > g_tick) ? 1 : 0);
                std::fflush(stdout);
            }
        }

        // ★ 真实翻转（SyncRefreshCount 差分）：VRR 的最强进程内证据。
        //   面板跟随 -> 每次 present 恰好一次刷新（rpp ≈ 1.0）；
        //   固定刷新 -> 面板按 C_max 扫（我们 90/s、面板 120/s -> rpp ≈ 0.75）。
        double flip_hz = 0.0, rpp = 0.0, flip_us = 0.0;
        uint32_t flip_delta = 0u, pres_dxgi = 0u;
        {
            DXGI_FRAME_STATISTICS fs{};
            if (SUCCEEDED(h.swap->GetFrameStatistics(&fs))) {
                if (have_fs && win_dt > 1.0 &&
                    fs.SyncRefreshCount >= fs_prev.SyncRefreshCount &&
                    fs.PresentCount >= fs_prev.PresentCount) {
                    const uint32_t ds = fs.SyncRefreshCount - fs_prev.SyncRefreshCount;
                    const uint32_t dp = fs.PresentCount - fs_prev.PresentCount;
                    flip_delta = ds; pres_dxgi = dp;
                    flip_hz = static_cast<double>(ds) * 1000.0 / win_dt;
                    if (dp > 0u) { rpp = static_cast<double>(ds) / static_cast<double>(dp); }
                    // ★ 真实 vblank 周期 = ΔQPC / ΔSyncRefreshCount（µs）。
                    //   稳态若 ~8600µs(116Hz) 稳定 => 面板确实 116，flip 的 ±3 只是"每窗整数帧数"
                    //   的测量假象；若 vper 在 8333~8600 间跳 => 面板真在 116↔120 抖。
                    if (ds > 0u) {
                        LARGE_INTEGER fq{}; QueryPerformanceFrequency(&fq);
                        const double dq = static_cast<double>(
                            fs.SyncQPCTime.QuadPart - fs_prev.SyncQPCTime.QuadPart);
                        if (fq.QuadPart > 0 && dq > 0.0) {
                            flip_us = (dq / static_cast<double>(fq.QuadPart)) * 1e6 /
                                      static_cast<double>(ds);
                        }
                    }
                }
                fs_prev = fs;
                have_fs = true;
            }
        }
        // ★★ 2026-12-15（输出指标口径修正，RTSS 对照）：真正的上屏帧率 =
        //   ΔPresentCount / Δt（DXGI GetFrameStatistics，含自持呈现批内 k 次 Present）。
        //   旧 `out_meas` 是 1/批间隔（k=4 时只有 30），`out_decl = in×k` 是名义值；
        //   两者在 own presenter 实际 k=2 时都会报 120 而屏幕只有 60（RTSS 60Hz）。
        //   现在：out_meas = 真实呈现帧率；无 stats 时才回退 flip/rpp 或批率。
        if (pres_dxgi > 0u && win_dt > 1.0) {
            out_meas = static_cast<double>(pres_dxgi) * 1000.0 / win_dt;
        } else if (flip_hz > 0.0 && rpp > 0.0) {
            out_meas = flip_hz / rpp;
        }

        VrrWindowSample s;
        s.present_p50_ms = p50;
        s.present_p99_ms = p99;
        s.present_max_ms = mx;
        s.out_decl_hz    = out_decl_hz;
        s.out_meas_hz    = out_meas;
        h.out_meas_last.store(static_cast<float>(out_meas), std::memory_order_relaxed);
        // ★ 关键路径纪律（2026-12-10）：DwmGetCompositionTimingInfo 是同步 IPC，
        //   ms 级，而 stage_window 跑在 presenter 线程上。降频到 5s（它只是旁证字段）。
        {
            static double s_dwm_cache = 0.0;
            static double s_dwm_ms = 0.0;
            if (s_dwm_cache == 0.0 || tn - s_dwm_cache >= 5000.0) {
                s_dwm_cache = tn;
                s_dwm_ms = dwm_comp_period_ms();
            }
            s.comp_period_ms = s_dwm_ms;
        }
        s.flip_hz             = flip_hz;
        s.refresh_per_present = rpp;
        // ★ D4：实际交付率（acq×k）+ 是否有 GPU 侧门控 —— 判据整改的两个输入
        s.out_acq_hz = ((win_dt > 0.0)
                            ? (static_cast<double>(acq_delta) * 1000.0 / win_dt) : 0.0)
                       * static_cast<double>(std::max(1, h.fg_k));
        s.gated      = h.upstream_pacing || (h.pacing_live && h.flip_queue);
        // D = 这批 k 帧占的**时长** = 输入间隔（不是 out_decl：那已经乘过 k 了）。
        //   over_supply/lfc 用的是 D/k，填错会让正常配置误报 OVER_SUPPLY。
        s.D_ms           = (in_hz > 1.0) ? (1000.0 / in_hz) : 0.0;
        s.k              = static_cast<uint32_t>(std::max(1, h.fg_k));  // P2：k 来自 FG
        s.presents       = n_pres;
        s.skipped        = n_fail;
        const VrrWindowResult r = policy.on_window(s);
        const mgpu::fg::FgPresentStatus fst = h.fg.last_status();
        const uint32_t fgpres = (fst.frames_presented >= fg_pres_prev)
                                    ? (fst.frames_presented - fg_pres_prev) : fst.frames_presented;
        fg_pres_prev = fst.frames_presented;

        // ★ v4 V0：VrrPolicy 退化为"固定 FLIP"（37 §3）——默认不让它驱动模式切换，
        //   非 VRR 下 present 恒为 sync=1（env_present 仍可强制 2/3 做 A/B）。
        PresentMode want = h.vrr_drive ? r.mode : PresentMode::Vsync;
        // ★ 政策在 out_decl 顶到面板上限时会切 Immediate（P0 的旧规则）。
        //   FG+VRR 场景（v3 同形）应当保持 FLIP_VRR：实测 40x3=120 时切 Immediate
        //   会让 present 从 15ms 涨到 23ms、丢 FLIP_VRR 标记。故默认不自动切，
        //   需要时用 MGPU_VRR_PRESENT=2 显式指定。
        if (want == PresentMode::Immediate && h.mode != PresentMode::Immediate &&
            env_present != 2 && env_present != 3) {
            want = h.mode;
        }
        if (env_present == 1) { want = PresentMode::Vsync; }
        else if (env_present == 2) { want = PresentMode::Tearing; }
        else if (env_present == 3) { want = PresentMode::Immediate; }   // sync=0 Present(0,0)
        if (want != h.mode) {
            std::printf("[host] mode %s -> %s (state=%s)\n",
                        present_mode_name(h.mode), present_mode_name(want),
                        vrr_state_name(r.state));
            h.mode = want;
        } else if (r.changed) {
            std::printf("[host] vrr state -> %s (mode=%s)\n", vrr_state_name(r.state),
                        present_mode_name(h.mode));
        }
        std::printf("[host] rate=%.0f vrr=%s mode=%s in=%.1f psup=%.1f out_decl=%.1f out_meas=%.1f"
                    " flip=%.1fHz rpp=%.2f present=%.2f/%.2f/%.2fms"
                    " comp=%.2fms(proxy) buf=%u band=[%u,%u] k=%d%s%s%s%s%s"
                    " ivp50=%.2f ivmax=%.2f fg=%d/%u/%u/%d"
                    " cap=%u acq=%u pres=%u fgpres=%u flipD=%u pDx=%u vper=%.0fus meter=%d sess=%s conn=%u healthy=%u"
                    " v4late=%llu pll=%d corr=%lldns band_k=%u\n",
                    rate, vrr_state_name(r.state), present_mode_name(h.mode), in_hz, pub_hz,
                    out_decl_hz, out_meas, flip_hz, rpp, p50, p99, mx,
                    s.comp_period_ms, h.bufs, r.k_band_lo, r.k_band_hi, h.fg_k,
                    r.flip_vrr ? " FLIP_VRR" : "",
                    r.flip_lfc ? " FLIP_LFC" : "",
                    r.flip_fixed ? " FLIP_FIXED" : "",
                    r.over_supply ? " OVER_SUPPLY" : "",
                    r.lfc_risk ? " LFC_RISK" : "",
                    iv.median(), iv.mean(),
                    h.fg_on ? 1 : 0, fst.frames_presented,
                    static_cast<unsigned>(fst.enabled),
                    static_cast<int>(fst.result),
                    cap_delta, acq_delta, n_pres, fgpres, flip_delta, pres_dxgi,
                    flip_us, h.pacing_live ? 1 : 0,
                    mgpu::fg::to_string(h.sreg.phase(h.sess_member)),
                    h.sreg.connected(h.sess_member) ? 1u : 0u,
                    h.sreg.healthy() ? 1u : 0u,
                    static_cast<unsigned long long>(h.pacer_late),
                    h.vpll.locked() ? 1 : 0,
                    static_cast<long long>(h.vpll.last_correction_ns()),
                    h.k_band_on ? h.k_band.k() : 0u);
        // ★★ 2026-12-27：DXGK 真实 GPU 忙时诊断（游戏 / 我们 / 整卡）
        if (mgpu::gpu_busy::ready()) {
            extern double g_own_gpu_ms_last;
            double game_p50 = 0.0, game_p90 = 0.0;
            uint32_t game_hz = 0u;
            if (h.sync != nullptr && h.sync->gpu_own.valid == mgpu::kDfGpuOwnValid) {
                game_p50 = static_cast<double>(h.sync->gpu_own.p50_us) / 1000.0;
                game_p90 = static_cast<double>(h.sync->gpu_own.p90_us) / 1000.0;
                game_hz = h.sync->gpu_own.sample_hz;
            }
            const double total_ms = static_cast<double>(mgpu::gpu_busy::take_total_us()) / 1000.0;
            std::printf("[host] gpuOwn: game(p50=%.2f p90=%.2f hz=%u ms) own=%.2f ms/batch (%.1f/s) | total=%.0f ms/s (node0 all-proc) | sum=%.0f ms/s\n",
                        game_p50, game_p90, game_hz, g_own_gpu_ms_last,
                        (in_hz > 0.0) ? in_hz : 0.0,
                        total_ms,
                        game_p50 * static_cast<double>(game_hz) + g_own_gpu_ms_last * ((in_hz > 0.0) ? in_hz : 0.0));
            std::fflush(stdout);
        }
        // ★ S2 诊断：presenter 等 worker 交接的时间（ours 模式下只有它会拖慢批周期）
        // ★ 时空码配对率（要求 ≥99.8%）：窗口值 + 滚动 60 s + 会话累计
        //   2026-12-13（51 §7）：cum 原为"会话累计且不复位"，一秒异常就永久 PAIR_LOW。
        //   现在 PAIR_LOW 用**滚动 60 s**；会话累计只作参考（诊断上一轮到底错在哪）。
        {
            static mgpu::fg::PairRate s_pair_rate{};
            const uint64_t hit = h.n_pair_hit.exchange(0ull);
            const uint64_t mis = h.n_pair_miss.exchange(0ull);
            const uint64_t dup = h.n_pair_dup.exchange(0ull);
            const uint64_t stal = h.n_pair_stale.exchange(0ull);
            const uint64_t ny   = h.n_pair_notyet.exchange(0ull);
            if (hit + mis + dup > 0ull) {
                s_pair_rate.add(hit, mis, dup);
                const double rate = s_pair_rate.window_pct();
                const double r60  = s_pair_rate.rolling_pct(60u);
                const double cum  = s_pair_rate.cum_pct();
                const uint64_t fb = h.n_pair_fallback.exchange(0ull);
                const uint64_t gp = h.n_pair_gap.exchange(0ull);
                const uint64_t s1 = h.n_pair_seq1.exchange(0ull);
                {
                    const uint64_t den = s1 + gp + fb + mis;
                    const double sr = (den > 0ull) ? (100.0 * static_cast<double>(s1) / static_cast<double>(den)) : 100.0;
                    if (den > 0ull) {
                        std::printf("[pair2] strict: seq1=%llu gap=%llu fallback=%llu miss=%llu degraded=%llu reanchor=%llu -> %.2f%%\n",
                                    static_cast<unsigned long long>(s1),
                                    static_cast<unsigned long long>(gp),
                                    static_cast<unsigned long long>(fb),
                                    static_cast<unsigned long long>(mis),
                                    static_cast<unsigned long long>(h.n_pair_degraded),
                                    static_cast<unsigned long long>(h.n_pair_reanchor), sr);
                    }
                }
                std::printf("[pair] marker: hits=%llu misses=%llu stale=%llu ny=%llu dup=%llu"
                            " rate=%.2f%% r60=%.2f%% cum=%.2f%% (need >=99.80%%)%s"
                            " (colour <-> MV slot)\n",
                            static_cast<unsigned long long>(hit),
                            static_cast<unsigned long long>(mis),
                            static_cast<unsigned long long>(stal),
                            static_cast<unsigned long long>(ny),
                            static_cast<unsigned long long>(dup),
                            rate, r60, cum,
                            (s_pair_rate.windows() >= 5u && r60 < 99.80) ? "  PAIR_LOW" : "");
            }
        }
        if (h.sync != nullptr) {   // ★ 1 Hz 握手诊断（与 producer 的 [hs] 对照）
            const uint64_t nowms = static_cast<uint64_t>(GetTickCount64());
            std::printf("[hs] ch=%p req=%u ack=%u hb_prod_age=%llums phase=%s\n",
                        static_cast<void*>(h.sync), h.sync->hs_req, h.sync->hs_ack,
                        static_cast<unsigned long long>(nowms > h.sync->hb_producer_ms ?
                            nowms - h.sync->hb_producer_ms : 0ull),
                        mgpu::fg::to_string(h.sreg.phase(h.sess_member)));
        }
        if (h.lat_cap_n > 0u || h.lat_pres_n > 0u || h.lat_arr_n > 0u) {
            std::printf("[lat] wgc_arr=%.1fms(max %.0f n=%u) | wgc_cap=%.1fms(max %.0f n=%u) | "
                        "real_at_present=%.1fms(max %.0f n=%u)  [marker_time -> lane arrival / -> capture / -> Present return]\n",
                        h.lat_arr_n ? (static_cast<double>(h.lat_arr_sum_ms) / h.lat_arr_n) : 0.0,
                        static_cast<double>(h.lat_arr_max), h.lat_arr_n,
                        h.lat_cap_n ? (static_cast<double>(h.lat_cap_sum_ms) / h.lat_cap_n) : 0.0,
                        static_cast<double>(h.lat_cap_max), h.lat_cap_n,
                        h.lat_pres_n ? (static_cast<double>(h.lat_pres_sum_ms) / h.lat_pres_n) : 0.0,
                        static_cast<double>(h.lat_pres_max), h.lat_pres_n);
            h.lat_cap_sum_ms = 0ull; h.lat_cap_n = 0u; h.lat_cap_max = 0u;
            h.lat_arr_sum_ms = 0ull; h.lat_arr_n = 0u; h.lat_arr_max = 0u;
            h.lat_pres_sum_ms = 0ull; h.lat_pres_n = 0u; h.lat_pres_max = 0u;
        }
        if (h.n_take > 0u) {
            std::printf("[own] take: avg=%.2fms max=%.2fms n=%u\n",
                        h.sum_take / static_cast<double>(h.n_take), h.max_take, h.n_take);
            std::fflush(stdout);
            h.sum_take = 0.0; h.max_take = 0.0; h.n_take = 0u;
        }
        if (jf != nullptr) {
            std::fprintf(jf,
                         R"({"epoch":%lld,"ts":%.0f,"rate":%.0f,"vrr":"%s","mode":"%s",)"
                         R"("in_hz":%.1f,"out_decl":%.1f,"out_meas":%.1f,)"
                         R"("flip_hz":%.1f,"rpp":%.3f,)"
                         R"("p50":%.2f,"p99":%.2f,)"
                         R"("pmax":%.2f,"comp_ms":%.2f,"buf":%u,"band_lo":%u,)"
                         R"("band_hi":%u,"presents":%u,"skipped":%u,)"
                         R"("flip_vrr":%d,"flip_lfc":%d,"flip_fixed":%d,)"
                         R"("over_supply":%d,"lfc_risk":%d,"force_off":%d,)"
                         R"("v4late":%llu,"pll":%d,"corr_ns":%lld,"band_k":%u,)"
                         R"("src":"%s","frame":%llu})" "\n",
                         static_cast<long long>(std::time(nullptr)), tn, rate,
                         vrr_state_name(r.state), present_mode_name(h.mode),
                         in_hz, out_decl_hz, out_meas, flip_hz, rpp, p50, p99, mx,
                         s.comp_period_ms, h.bufs,
                         r.k_band_lo, r.k_band_hi, n_pres, n_fail,
                         r.flip_vrr ? 1 : 0, r.flip_lfc ? 1 : 0, r.flip_fixed ? 1 : 0,
                         r.over_supply ? 1 : 0, r.lfc_risk ? 1 : 0,
                         r.force_off ? 1 : 0,
                         static_cast<unsigned long long>(h.pacer_late),
                         h.vpll.locked() ? 1 : 0,
                         static_cast<long long>(h.vpll.last_correction_ns()),
                         h.k_band_on ? h.k_band.k() : 0u,
                         h.game_mode ? "game" : "test",
                         static_cast<unsigned long long>(h.frame));
            // ★ 不在每窗 fflush（落盘是 ms 级 I/O，且会在 presenter 线程上阻塞）。
            //   CRT 缓冲 + 下面的 5s 批量 flush 足够；崩溃时最多丢几行。
        }
        if (h.osd != nullptr) {
            wchar_t line[192]{};
            // 注意：宽格式里 %s 要 wchar_t*，我们只有窄名字 -> 用 MSVC 的 %S。
            swprintf(line, 192,
                     L"vrr host %S %S  in=%.1fHz out=%.1fHz  present=%.2fms  [%s]",
                     present_mode_name(h.mode), vrr_state_name(r.state),
                     in_hz, out_decl_hz, p50,
                     r.comp_follow ? L"comp follows (proxy)" : L"comp fixed (proxy)");
            mgpu::fg::osd_panel_render(h.osd, line, static_cast<int>(wcslen(line)),
                                       8, 8, static_cast<int>(GetDpiForWindow(h.win)));
        }
        // ---- 路线 A / S0：关键路径分解（每秒窗口） ---------------------------
        //   period = 两次 Present 入口之差 ≈ 循环周期 = 1/pres
        //   prep   = prep 的 CPU 提交（含 prep 分配器自旋等待）
        //   submit = 提交后到 Present 之前（tag / 列表 / Wait 入队）
        //   present= fg.present() 的墙钟（**显示反压全部落在这里**）
        //   other  = period − prep − submit − present（取帧 / producer fence 等）
        if (h.loop_n > 0u) {
            const double n = static_cast<double>(h.loop_n);
            const double iter_ms = h.loop_sum_period / n;
            const double prep = h.loop_sum_prep / n;
            const double submit = h.loop_sum_submit / n;
            const double pr = h.loop_sum_present / n;
            const double other = iter_ms - prep - submit - pr;
            const double idle = h.loop_sum_idle / n;      // 等下一帧的空转（Sleep(1) 轮询）
            const double work = (other > idle) ? (other - idle) : 0.0;   // 真活
            const double aw = h.loop_sum_alloc / n;       // allocator 复用等待（等 GPU 两批前）
            const double gs = h.loop_sum_stats / n;       // GetFrameStatistics
            const double dr = h.loop_sum_drain / n;       // WGC drain_game
            const double acq_hz = (win_dt > 0.0)
                ? (static_cast<double>(acq_delta) * 1000.0 / win_dt) : 0.0;
            const double kk = static_cast<double>((h.fg_k > 0) ? h.fg_k : 1);
            std::printf("[host] loop: n=%u period=%.2fms prep=%.2f submit=%.2f "
                        "present=%.2f other=%.2f(idle=%.2f work=%.2f aw=%.2f gs=%.2f dr=%.2f)"
                        " (sum=%.2f) -> %.1f/s | k=%.0f out_in=%.1f out_acq=%.1f\n",
                        h.loop_n, iter_ms, prep, submit, pr, other, idle, work, aw, gs, dr,
                        prep + submit + pr + other,
                        (iter_ms > 0.0) ? (1000.0 / iter_ms) : 0.0,
                        kk, in_hz * kk, acq_hz * kk);
            std::fflush(stdout);
            // ★★ 2026-12-13（**复现台性能指标**）：10 秒窗口汇总 + CSV。
            //   为什么另开一个窗口：1 Hz 行是给"看变化"的；10 s 窗口才是给"采集/对比"的
            //   （批率、输出帧率、present/prep/submit 的均值、以及三个饥饿计数器的增量）。
            {
                static double s_batches = 0.0, s_present = 0.0, s_prep = 0.0;
                static double s_submit = 0.0, s_idle = 0.0, s_out = 0.0, s_out_decl = 0.0;
                static uint64_t s_starve0 = 0, s_drain0 = 0, s_pair0 = 0, s_acq0 = 0;
                static int s_n = 0;
                static FILE* s_csv = nullptr;
                static bool s_hdr = false;
                if (s_starve0 == 0ull) { s_starve0 = h.n_ring_starve; s_drain0 = h.n_drain_fail;
                                         s_pair0 = h.n_pair_miss_total; s_acq0 = h.n_acq; }
                s_batches += static_cast<double>(h.loop_n);
                s_present += pr; s_prep += prep; s_submit += submit; s_idle += idle;
                // ★ 2026-12-15：out = **实测上屏帧率**（ΔPresentCount/Δt，RTSS 口径）；
                //   旧值 in_hz*kk 是名义值，改名为 decl（out_decl_per_s）。
                s_out += out_meas;
                s_out_decl += in_hz * kk;
                ++s_n;
                if (s_n >= 10) {
                    const double bps = s_batches / 10.0;
                    const double ops = s_out / 10.0;
                    const double ops_decl = s_out_decl / 10.0;
                    const uint64_t dstarve = h.n_ring_starve - s_starve0;
                    const uint64_t ddrain  = h.n_drain_fail - s_drain0;
                    const uint64_t dpair   = h.n_pair_miss_total - s_pair0;
                    const uint64_t dacq    = h.n_acq - s_acq0;
                    std::printf("[perf] 10s batch=%.1f/s out=%.1f/s decl=%.1f/s k=%.0f in=%.1f | present=%.2fms "
                                "prep=%.2f submit=%.2f idle=%.2f | acq=%llu starve=%llu "
                                "drainfail=%llu pairmiss=%llu\n",
                                bps, ops, ops_decl, kk, in_hz,
                                s_present / 10.0, s_prep / 10.0, s_submit / 10.0, s_idle / 10.0,
                                static_cast<unsigned long long>(dacq),
                                static_cast<unsigned long long>(dstarve),
                                static_cast<unsigned long long>(ddrain),
                                static_cast<unsigned long long>(dpair));
                    std::fflush(stdout);
                    if (s_csv == nullptr && !s_hdr) {
                        s_hdr = true;
                        const char* ld = std::getenv("MGPU_LOG_DIR");
                        char path[512];
                        std::snprintf(path, sizeof(path), "%s\\perf_consumer.csv",
                                      (ld != nullptr) ? ld : ".");
                        if ((s_csv = _fsopen(path, "a", _SH_DENYNO)) != nullptr) {
                            std::fprintf(s_csv, "t_s,batch_per_s,out_per_s,k,in_hz,present_ms,prep_ms,"
                                                "submit_ms,idle_ms,acq,starve,drainfail,pairmiss,"
                                                "out_decl_per_s\n");
                        }
                    }
                    if (s_csv != nullptr) {
                        static double s_t = 0.0; s_t += 10.0;
                        std::fprintf(s_csv, "%.0f,%.2f,%.2f,%.0f,%.2f,%.2f,%.2f,%.2f,%.2f,%llu,%llu,%llu,%llu,%.2f\n",
                                     s_t, bps, ops, kk, in_hz, s_present / 10.0, s_prep / 10.0,
                                     s_submit / 10.0, s_idle / 10.0,
                                     static_cast<unsigned long long>(dacq),
                                     static_cast<unsigned long long>(dstarve),
                                     static_cast<unsigned long long>(ddrain),
                                     static_cast<unsigned long long>(dpair), ops_decl);
                        (void)std::fflush(s_csv);
                    }
                    s_starve0 = h.n_ring_starve; s_drain0 = h.n_drain_fail;
                    s_pair0 = h.n_pair_miss_total; s_acq0 = h.n_acq;
                    s_batches = s_present = s_prep = s_submit = s_idle = s_out = s_out_decl = 0.0;
                    s_n = 0;
                }
            }
        }
        h.loop_sum_period = h.loop_sum_prep = h.loop_sum_submit = h.loop_sum_present = 0.0;
        h.loop_sum_idle = 0.0; h.loop_idle_n = 0u;
        h.loop_sum_alloc = h.loop_sum_stats = h.loop_sum_drain = 0.0;
        h.loop_n = 0u;
        // ---- 路线 A / S3：k 预算守卫（防 over-supply）-------------------------
        //   `in × k > refresh` 时，闸门只能靠"长等待"周转 → present 暴涨、
        //   输入被 credit 顶下去（真机 26s 实测：k=4@37fps → present 22ms、acq 28<38）。
        //   固定档（MGPU_HOST_FG_K=n）直接降一档；auto 档只报，不夺 FSM 的权。
        //   `MGPU_K_BUDGET=0` 关掉。
        // ★ 2026-12-08 修订：过供守卫改成 **lane 感知 + 可回升（滞回）**。
        //   旧版只有"降"没有"升" ⇒ in 从 34.9 抖到 38 就 3→2，之后永远回不去
        //   （真机 run_fmos：`k budget: k -> 2` 之后 out 恒为 2×in，k 锁死）。
        //   现在：
        //     · FSR3 lane（L1 强反压）—— 过供由呈现栅栏自己吸掉，守卫直接不跑；
        //     · 弱反压 lane（os / legacy / driver）—— 保留守卫，但加"回落即回升"的滞回。
        if (!host_window_k_ceiling_on() &&
            mgpu::env_flag_value(std::getenv("MGPU_K_BUDGET"), true) &&
            in_hz > 1.0 && vcfg.c_max_hz > 1.0 &&
            mgpu::fg::xefg_pacing::flip_meter_lane() != 1 /* 1 = software(fsr3) */) {
            static uint32_t s_kRestoreN = 0;
            const int k_cap = [] {
                const char* e = std::getenv("MGPU_HOST_FG_K");
                const int v = (e != nullptr) ? std::atoi(e) : 0;
                return (v >= 2) ? v : 4;      // 未显式配置时最多回到 4
            }();
            const double decl = in_hz * static_cast<double>(h.fg_k);
            // ① 降档：连续 2 窗超过 95% 刷新
            // ★★ 2026-12-13：**阈值从 95% 改成 100%**。
            //   原因（§7.44）：k=4 + in=30 ⇒ 30×4 = 120 = 面板刷新率，属于"刚好打满"，
            //   不是超供；旧阈值 0.95C=114 会把它判成超供并把 k 从 4 降到 3
            //   （实测 `in=30.0 x k=4 = 120 > 114 -> clamping k`），直接堵死 30×4 场景。
            // ★★ 2026-12-13：**固定档（MGPU_HOST_FG_K=n）不进过供守卫**。
            //   语义：用户显式指定 k 时，超供应由 credit/pace 回压输入来消化（in 会自己降到 C/k），
            //   而不是把 k 降一档。实测（§7.45）：k=4 在启动期 in 还没被压到 30 时触发一次降档，
            //   之后滞回回升不足 ⇒ k 在 3/4 之间抖 ⇒ out 78~116 不稳。
            if (h.k_auto && h.fg_k > 2 && decl > vcfg.c_max_hz) {
                ++h.k_over_n;
                s_kRestoreN = 0u;
                const bool over_hi = decl > vcfg.c_max_hz * 1.05;
                if (h.k_over_n == 1) {
                    std::printf("[host] k budget: in=%.1f x k=%d = %.0f > %.0f (95%% of refresh)"
                                " -> %s\n", in_hz, h.fg_k, decl, vcfg.c_max_hz,
                                over_hi ? "over-supply guard (auto)" : "warn only (mild)");
                    std::fflush(stdout);
                }
                // ★ 2026-12-21：自动档也拦"明显超供"（decl > 1.05·C 连续 2 窗降一档）。
                //   只对显著超供（k 上探瞬态 132/141）生效；k×in≈C 的轻微抖动不降，
                //   避免把稳态 in=30.x/k=4 误降 k=3（out 掉到 ~92）。旧代码内层 !h.k_auto
                //   与外层 h.k_auto 矛盾成死代码，等于从不 clamp。
                if (over_hi && h.k_over_n >= 2) {
                    --h.fg_k;
                    h.k_over_n = 0u;
                    (void)h.fg.set_interp(h.fg_k > 1 ? static_cast<uint32_t>(h.fg_k - 1) : 0u);
                    (void)h.fg.set_enabled(h.fg_k > 1);
                    if (h.sync != nullptr) {
                        h.sync->df_lim_k = h.fg1x.load(std::memory_order_relaxed)
                                               ? 1u : static_cast<uint32_t>(h.fg_k);
                    }
                    std::printf("[host] k budget: k -> %d (over-supply guard, auto)\n", h.fg_k);
                    std::fflush(stdout);
                }
            } else {
                h.k_over_n = 0u;
                // ② 回升：连续 1s（约 20 窗）低于 80% 刷新 ⇒ 回一档，直到配置上限
                if (!h.k_auto && h.fg_k < k_cap && decl < vcfg.c_max_hz * 0.80) {
                    if (++s_kRestoreN >= 20u) {
                        s_kRestoreN = 0u;
                        ++h.fg_k;
                        (void)h.fg.set_interp(h.fg_k > 1 ? static_cast<uint32_t>(h.fg_k - 1) : 0u);
                        (void)h.fg.set_enabled(h.fg_k > 1);
                        std::printf("[host] k budget: k -> %d (restore, in=%.1f x k = %.0f < %.0f)\n",
                                    h.fg_k, in_hz, in_hz * h.fg_k, vcfg.c_max_hz * 0.80);
                        std::fflush(stdout);
                    }
                } else {
                    s_kRestoreN = 0u;
                }
            }
        }
        // ★ FSR3 lane 的 k 选档（2026-12-08）
        //   原理：FSR3 的栅栏把输入压到 in_conv ⇒ out = k·in_conv，k 是唯一能"用满面板"的自由度。
        //        k* = floor(C·0.97 / in_conv)，其中 in_conv = out/k = (1e9/interval_ns)/k。
        //   三个护栏：① 升档只在 out < C·0.90（确有面板余量）时；② 驻留 ≥2s；③ 每次 ±1 档。
        if (!h.k_auto && mgpu::env_flag_value(std::getenv("MGPU_K_GEAR"), true) &&
            mgpu::fg::xefg_pacing::flip_meter_lane() == 1 && vcfg.c_max_hz > 1.0 && h.fg_k >= 2) {
            static double s_gearMs = 0.0;
            const auto fqs = h.fg.pacing_flip_queue();
            const double Tsec = static_cast<double>(fqs.interval_ns) / 1e9;
            const double out_now = (Tsec > 1e-6) ? (1.0 / Tsec) : 0.0;
            const double in_conv = (out_now > 1.0) ? out_now / static_cast<double>(h.fg_k) : 0.0;
            // 热身门：早前 300 张输出里 interval 可能是兜底值（真机实测：t≈0 就用假
            // in_conv=43.9Hz 把 k 从 3 降到 2，之后整条管线崩掉）。热身期内只刷基准时刻。
            if (fqs.outputs < 300ull) {
                s_gearMs = now_ms();
            } else if (in_conv > 15.0 && in_conv < 200.0) {
                const double cap = vcfg.c_max_hz;
                double want = std::floor((cap * 0.97) / in_conv);
                if (want < 2.0) want = 2.0;
                if (want > 4.0) want = 4.0;
                const uint32_t kw = static_cast<uint32_t>(want);
                const bool have_headroom = (out_now < cap * 0.90);      // 护栏①
                const bool dwell_ok = (now_ms() - s_gearMs > 2000.0);   // 护栏②
                // ★ 只升不降：超供时 fsr3 的栅栏会自己把输入压到 C/k，降 k 只会
                //   白扔掉一半面板（真机实测：k 3→2 后 out 从 124 掉到 71、rpp 1.15）。
                //   降档交给已有的 k-budget 守卫（它只对"栅栏压不住"的持续超供生效）。
                const bool lower = false;
                const bool raise = (kw > static_cast<uint32_t>(h.fg_k)) && have_headroom;
                if (dwell_ok && (lower || raise)) {
                    h.fg_k = static_cast<int>(kw);
                    s_gearMs = now_ms();
                    (void)h.fg.set_interp(h.fg_k > 1 ? static_cast<uint32_t>(h.fg_k - 1) : 0u);
                    (void)h.fg.set_enabled(h.fg_k > 1);
                    std::printf("[host] k gear: %d (in_conv=%.1f Hz -> out=%.0f vs C=%.0f, %s)\n",
                                h.fg_k, in_conv, in_conv * static_cast<double>(h.fg_k), cap,
                                raise ? "raise" : "lower");
                    std::fflush(stdout);
                }
            }
        }
        dur.reset();
        iv.reset();
        n_pres = 0u;
        n_fail = 0u;
        // 路线 A / M2：上游 pacing 的窗口读数。OutputPresents() 是累计值（XeFG native
        //   Present 次数，真帧+生成帧），vsync 是上游实测的面板刷新（M4 要用它替换名义 120）。
        if (h.upstream_pacing) {
            static uint64_t up_prev = 0ull;
            const uint64_t up_now = mgpu::fg::mfg_pacing_host::output_presents();
            const int64_t  vsync  = mgpu::fg::mfg_pacing_host::vsync_refresh_ns();
            std::printf("[host] upstream pacing: out=%llu (+%llu/s) vsync=%.3fms gen=%llu\n",
                        static_cast<unsigned long long>(up_now),
                        static_cast<unsigned long long>(up_now - up_prev),
                        static_cast<double>(vsync) / 1e6,
                        static_cast<unsigned long long>(h.fg.pacing_generation()));
            std::fflush(stdout);
            up_prev = up_now;
            // 低延迟 pacing（M3）：mode 0 auto / 1 on / 2 off；
            //   held=真帧 Present 里那部分 hold 的均值，slack=可搬走的余量，
            //   slept=这次搬到 sleep 点的时间（takes 表示真的搬了）。
            const auto lp = mgpu::fg::mfg_pacing_host::read_latency_pacing();
            std::printf("[host] latency pacing: mode=%u frame=%llu win=%llu take=%llu"
                        " missed=%llu backoff=%llu ineffective=%llu"
                        " held=%.3fms slack=%.3fms slept=%.3fms age=%lldms\n",
                        lp.mode,
                        static_cast<unsigned long long>(lp.frames),
                        static_cast<unsigned long long>(lp.window_frames),
                        static_cast<unsigned long long>(lp.takes),
                        static_cast<unsigned long long>(lp.missed),
                        static_cast<unsigned long long>(lp.backoffs),
                        static_cast<unsigned long long>(lp.ineffective),
                        lp.held_ms, lp.slack_ms, lp.slept_ms,
                        static_cast<long long>(lp.age_ms));
            std::fflush(stdout);
            // ---- M4：实测刷新 vs 名义刷新（默认只观测）----------------------------
            //   名义 120Hz 与实际面板节拍（例如 116Hz）的偏差，就是我们启动时
            //   "120→116 漂移"的来源。这里每秒报一次偏差；只有显式
            //   MGPU_CAP_FROM_VSYNC=1 且还在 RUN 之前（k_auto 的 1X/measure 段）
            //   才把 cap 真正换成实测值，且只换一次。
            const double nom_ms  = (vcfg.c_max_hz > 0.0) ? (1000.0 / vcfg.c_max_hz) : 0.0;
            // 上游 `VsyncRefreshNs()` **只在"flip queue 的批以 V-Sync 呈现"时**才有值；
            // 我们是 mode=immediate（Present(0,0)，96c 的 MGPU_VRR_PRESENT=3）→ 它恒为 0，
            // 结果整段 pacing diag 都不打印（真机 2026-12-08 复现：行数 = 0）。
            // 拿不到时用我们自己量到的 flip 率兜底 —— 同一个物理量，来源不同。
            double meas_ms = (vsync > 0) ? (static_cast<double>(vsync) / 1e6) : 0.0;
            const char* meas_src = (meas_ms > 0.0) ? "sdk_pacing" : "-";
            if (meas_ms <= 0.0 && flip_hz > 1.0) {
                meas_ms  = 1000.0 / flip_hz;
                meas_src = "flip_hz";
            }
            if (meas_ms > 0.0 && nom_ms > 0.0) {
                const double drift = (meas_ms - nom_ms) / nom_ms * 100.0;
                std::printf("[host] pacing diag: vsync=%.3fms nominal=%.3fms drift=%+.2f%%"
                            " cap_source=%s meas_src=%s\n",
                            meas_ms, nom_ms, drift,
                            h.cap_from_vsync ? "measured" : "nominal", meas_src);
                std::fflush(stdout);
                if (h.cap_from_vsync && !h.cap_from_vsync_done && h.k_auto && h.fg_k <= 1 &&
                    meas_ms > 4.0 && meas_ms < 42.0) {
                    const double hz = 1000.0 / meas_ms;
                    std::printf("[host] cap: nominal=%.1fHz -> measured=%.1fHz "
                                "(%+.2f%%, MGPU_CAP_FROM_VSYNC=1)\n",
                                vcfg.c_max_hz, hz, drift);
                    vcfg.c_max_hz = hz;
                    if (h.k_auto) {
                        mgpu::fg::ConsumerConfig cc{};
                        cc.c_hz       = vcfg.c_max_hz;
                        cc.refresh_hz = static_cast<uint32_t>(std::lround(vcfg.c_max_hz));
                        cc.kmin = 2u;
                        cc.kmax = 6u;
                        h.ctl = mgpu::fg::ConsumerControl(cc);
                    }
                    h.cap_from_vsync_done = true;
                    std::fflush(stdout);
                }
            }
        }
        // P29（§12.6）：批内节奏统计 + 双卡安全治理器（每秒一拍）。
        if (h.pacing_live) {
            const double vb = (vcfg.c_max_hz > 0.0) ? (1000.0 / vcfg.c_max_hz) : 8.333;
            mgpu::runtime::PacingGovernor::Inputs gin{};
            // 治理器只用消费端"停滞"信号（ack 心跳过旧）；drain/extra 在基线就偏大，不能当判据。
            if (h.sync != nullptr && h.sync->df_presented_qpc != 0ull) {
                const uint64_t nowq = qpc_us();
                gin.ack_age_ms = (nowq > h.sync->df_presented_qpc)
                    ? static_cast<uint32_t>((nowq - h.sync->df_presented_qpc) / 1000ull) : 0u;
            }
            // over-supply 门控：out_decl > 刷新率时**不开** takeover（此 regime 接管只会更差）。
            // in_band 仅作诊断显示；是否接管用设计自己的信号：RUN + k>=3（此时生产端限帧器
            //   已把游戏钉到 k/C，天然 in-band；不再用会误判的 WGC in_hz 做门控）。
            const bool in_band   = (in_hz > 0.5) && (out_decl_hz <= vcfg.c_max_hz * 1.02);
            const bool requested = (h.pacing_mode >= 2) &&
                                   (h.ctl.state() == mgpu::fg::FgState::Run) &&
                                   (h.fg_k >= 3);
            const auto pst = h.fg.pacing_stats(vb);
            gin.extra_wait_ns = pst.extra_wait_ns;
            const bool allow = h.pacer_gov.update(gin, requested);
            h.fg.pacing_set_enabled(allow);
            const uint64_t dd = h.n_drain_fail - h.p29_drain_prev; h.p29_drain_prev = h.n_drain_fail;
            const uint64_t sd = h.n_ring_starve - h.p29_starve_prev; h.p29_starve_prev = h.n_ring_starve;
            std::printf("[host] P29 mode=%u in=%.1f out_decl=%.1f inband=%d out=%llu sched=%llu"
                        " ip=%.2f/%.2f/%.2f min=%.2f max=%.2f dup=%u gap=%u extra=%.1fms ack=%ums allow=%d\n",
                        h.fg.pacing_mode(), in_hz, out_decl_hz, in_band ? 1 : 0,
                        static_cast<unsigned long long>(pst.outputs),
                        static_cast<unsigned long long>(pst.scheduler_calls),
                        pst.p50_ms, pst.p95_ms, pst.p99_ms, pst.min_ms, pst.max_ms,
                        pst.dup_lt_half_vb, pst.gap_ge_1p5_vb, pst.extra_wait_ns / 1e6,
                        gin.ack_age_ms, allow ? 1 : 0);
            std::fflush(stdout);
            // buf 模式：时钟自身的状态（判 A/B 用；interval 的变化率才是"匀速"的直接指标）
            if (h.buf_clock) {
                std::printf("[host] buf clock: interval=%.3fms target=%.3fms corr=%dppm"
                            " wait=%.3fms late=%llu deep=%llu\n",
                            static_cast<double>(h.fg.pacing_buffer_interval_ns()) / 1e6,
                            static_cast<double>(h.fg.pacing_buffer_target_ns()) / 1e6,
                            h.fg.pacing_buffer_correction_ppm(),
                            static_cast<double>(h.fg.pacing_buffer_wait_ns()) / 1e6,
                            static_cast<unsigned long long>(h.fg.pacing_buffer_late_firsts()),
                            static_cast<unsigned long long>(h.fg.pacing_buffer_deep()));
                std::fflush(stdout);
            }
            // flip queue：闸门/时钟自身的状态（累计值；判 A/B 用 interval 的变化率与 refuse/watchdog）
            //   路线 A / M2：上游接管时不打印这几行（自研闸门没装，全是 0 会误导）——
            //   上游自己的状态看 [mfg] flip_queue / flip_queue_latency 行。
            if (h.flip_queue && h.pacing_live) {
                const auto fq = h.fg.pacing_flip_queue();
                std::printf("[host] flip queue: live=%d out=%llu batch=%llu refuse=%llu "
                            "ready_to=%llu late=%llu deep=%llu wd=%llu interval=%.3fms "
                            "target=%.3fms lead=%.0fus pass=%.0fus margin=%.0fus held=%.3fms\n",
                            fq.live ? 1 : 0,
                            static_cast<unsigned long long>(fq.outputs),
                            static_cast<unsigned long long>(fq.batches),
                            static_cast<unsigned long long>(fq.refused),
                            static_cast<unsigned long long>(fq.ready_timeouts),
                            static_cast<unsigned long long>(fq.late_firsts),
                            static_cast<unsigned long long>(fq.deep),
                            static_cast<unsigned long long>(fq.watchdog),
                            static_cast<double>(fq.interval_ns) / 1e6,
                            static_cast<double>(fq.target_ns) / 1e6,
                            static_cast<double>(fq.lead_ns) / 1e3,
                            static_cast<double>(fq.pass_p50_ns) / 1e3,
                            static_cast<double>(fq.margin_ns) / 1e3,
                            static_cast<double>(fq.last_wait_ns) / 1e6);
                std::fflush(stdout);
            }
            // 结构化 CSV（每窗口一行，供离线分析节奏形状 = 强卡顿(周期 gap) vs 弱卡顿(频繁 dup)）
            if (h.p29csv == nullptr) {
                const char* jp = std::getenv("MGPU_HOST_JSONL");
                char path[MAX_PATH]{};
                if (jp != nullptr && jp[0] != '\0') {
                    std::snprintf(path, sizeof(path), "%s", jp);
                    char* dot = std::strrchr(path, '.');
                    if (dot != nullptr) { std::strcpy(dot, "_p29.csv"); }
                    else { std::strncat(path, "_p29.csv", sizeof(path) - std::strlen(path) - 1); }
                } else { std::snprintf(path, sizeof(path), "p29.csv"); }
                h.p29csv = std::fopen(path, "w");
                if (h.p29csv != nullptr) {
                    std::fprintf(h.p29csv, "ts,mode,in_hz,out_decl,inband,out,sched,ip50,ip95,ip99,ipmin,ipmax,dup,gap,extra_ms,ack_ms,allow,drain,starve\n");
                    std::printf("[host] P29 csv -> %s\n", path);
                }
            }
            if (h.p29csv != nullptr) {
                std::fprintf(h.p29csv,
                    "%.0f,%u,%.1f,%.1f,%d,%llu,%llu,%.3f,%.3f,%.3f,%.3f,%.3f,%u,%u,%.2f,%u,%d,%llu,%llu\n",
                    tn, h.fg.pacing_mode(), in_hz, out_decl_hz, in_band ? 1 : 0,
                    static_cast<unsigned long long>(pst.outputs),
                    static_cast<unsigned long long>(pst.scheduler_calls),
                    pst.p50_ms, pst.p95_ms, pst.p99_ms, pst.min_ms, pst.max_ms,
                    pst.dup_lt_half_vb, pst.gap_ge_1p5_vb, pst.extra_wait_ns / 1e6,
                    gin.ack_age_ms, allow ? 1 : 0,
                    static_cast<unsigned long long>(dd), static_cast<unsigned long long>(sd));
                // ★ 同上：p29 CSV 不每窗 flush（行有界、量小，交给 CRT 缓冲）
            }
        }
    }
}

}  // namespace mgpu::host
