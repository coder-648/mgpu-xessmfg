// ============================================================================
//  mgpu_xessmfg / runtime / host_run_win.cpp
//
//  host_run()：v4 消费端的"主函数"——
//    参数 → host_init_*（窗口/设备/链/资源/会话/覆盖窗/抓取）→ 策略 → 循环骨架 → 收尾。
//
//  两个 exe 只差 HostProfile（见 host_ctx.h）：v4 = 现在的默认形态；
//  legacy = 把 v4 的六项开关关掉，复现 96e，用来做 A/B 基线。
// ============================================================================
#include "mgpu/runtime/host_ctx.h"
#include "mgpu/runtime/dataset_dump.h"

namespace mgpu::host {
namespace {

// 只在"用户没显式设"时写：显式 env 永远赢（harness 脚本就是这么用的）。
void set_env_if_unset(const char* k, const char* v) {
    if (std::getenv(k) != nullptr) { return; }
    (void)_putenv_s(k, v);
}

// ★★ 2026-12-14（优雅退出）：Ctrl-C / 关闭控制台 / 关窗口 都走正常收尾，
//   而不是让进程被瞬间杀掉（那样会让生产者 ~1s 后 DEVICE_REMOVED）。
volatile LONG g_ctrl_quit = 0;
BOOL WINAPI host_ctrl_handler(DWORD type) {
    if (type == CTRL_C_EVENT || type == CTRL_BREAK_EVENT || type == CTRL_CLOSE_EVENT) {
        InterlockedExchange(&g_ctrl_quit, 1);
        return TRUE;
    }
    return FALSE;
}

}  // namespace

void host_apply_profile(const HostRunDesc& desc) {
    const bool legacy = (desc.profile == HostProfile::Legacy);
    std::printf("[host] profile=%s exe=%s\n", legacy ? "legacy(96e)" : "v4",
                (desc.exe != nullptr) ? desc.exe : "?");
    std::fflush(stdout);
    if (!legacy) { return; }
    set_env_if_unset("MGPU_V4_H_EQ_C",        "0");   // H = C·(1−C/3600) = 116
    set_env_if_unset("MGPU_VRR_PRESENT",      "auto"); // 策略判定（96e 用 =3，脚本里显式设）
    set_env_if_unset("MGPU_FLIP_ANCHOR",      "1");   // 每批锚到面板翻转
    set_env_if_unset("MGPU_VRR_POLICY_DRIVE", "1");   // 策略驱动模式切换
    set_env_if_unset("MGPU_PACER",            "0");   // 没有名义 vblank 网格
    set_env_if_unset("MGPU_K_BAND_VSYNC",     "0");   // k 用 34 的 k_gear_sw
    set_env_if_unset("MGPU_PF_THREAD",        "0");   // 五段同线程
}

int host_run(const HostRunDesc& desc) {
    // 入口差异只在这里：legacy 把 v4 的开关在"用户没显式设"时关掉（复现 96e）。
    host_apply_profile(desc);
    // ★★ 2026-12-14：Ctrl-C / 关控制台 / 关窗口 走正常收尾（见 host_ctrl_handler）。
    SetConsoleCtrlHandler(host_ctrl_handler, TRUE);
    HostInitParams p;
    HostSetup      setup;
    HostCtx        h;
    // ★★ 2026-12-14（传输计划）：消费者在这里**决定每条流**的协议与参数；
    //   握手时下发，生产者只按计划创建资源。
    h.tp_plan = mgpu::fg::xm::plan_from_env();
    // ★ 2026-12-16（颜色流协议）：消费者选择的颜色传输协议 -> HostCtx 分派。
    //   0 = WGC（默认，完全兼容旧路径） / 1 = stream（环内颜色流）。
    h.colour_proto = (h.tp_plan.s[mgpu::fg::xm::kStreamColour].protocol ==
                      mgpu::fg::xm::kSpStream) ? 1u : 0u;
    // ★ 2026-12-18：颜色来源双实现（接口隔离）：按协议构造对应实现，流水线只调 IColourSource。
    h.colour_source = mgpu::host::make_colour_source(
        h.colour_proto ? mgpu::host::ColourProto::Stream : mgpu::host::ColourProto::Wgc);
    h.pair_spec = h.tp_plan.pair;
    h.pair_proto_id = h.pair_spec.protocol;
    h.pair_proto_flags = h.pair_spec.flags;
    h.pair_proto = &mgpu_pair_proto::select_protocol(h.pair_spec);
    // ★ 2026-12-15（协议驱动/消费者决定资源）：自持呈现 uiMode 不是 AUTO(0)/BACKBUFFER_HUDLESS(4)
    //   ⇒ 消费者根本不会重建/使用 HUDless ⇒ 计划里明确关掉 ui 流，生产者据此不做
    //   UI synth/encode（那段跑在游戏自己的 command list 上，真机实测把游戏从 44fps 拉到 28）。
    {
        const char* po = std::getenv("MGPU_PRESENT_OWNER");
        if (po != nullptr && po[0] == 'o' && po[1] == 'u') {
            int um = 1;
            if (const char* e = std::getenv("MGPU_OWN_UI_MODE")) { um = std::atoi(e); }
            if (um != 0 && um != 4) {
                h.tp_plan.s[mgpu::fg::xm::kStreamUi].flags |= mgpu::fg::xm::kStreamFlagOff;
                (void)mgpu::fg::xm::plan_seal(h.tp_plan);   // ★ 改过 plan 必须重新封 CRC（否则生产者 REJECT crc）
            }
        }
    }

    int rc = host_init_params(p);
    if (rc != 0) { return rc; }
    // v4 V0（37 §3）：三个 VRR 结构性依赖的开关落到 HostCtx，供 stage_present/window 读。
    h.flip_anchor = p.flip_anchor;
    h.vrr_drive   = p.vrr_drive;

    // ---- v4 V1/V2（39 §2）：pacer（名义 vblank 锁相）+ vsync 带 k 环 ----
    //   必须在 host_init_chain 之前配好：链初始化要打印 pacer 状态、并去拿 waitable。
    // ★ v4 收口（2026-12-10）：默认 **0** —— 网格由 Present(sync=1)（面板）提供。
    //   V1 的软件网格实测只增加延迟（最多 +33ms）且不改善稳定性（39 §9/§15），
    //   退成 opt-in：MGPU_PACER=1 显式打开（无 credit / 无面板节拍时才有意义）。
    h.pacer_on       = mgpu::env_flag_value(std::getenv("MGPU_PACER"), false);
    h.pacer_waitable = mgpu::env_flag_value(std::getenv("MGPU_PACER_WAITABLE"), true);
    // ★★ 2026-12-13（**"三态永远停在 1X"的最后一处根因**）：
    //   v4 的 vsync 带环（`MGPU_K_BAND_VSYNC`，默认 true）和**三态机**是两个并行的
    //   k 决策器，都会每 50ms 写 ConsumerControl：
    //     · 三态机（k_auto）：1X -> MEASURE -> RUN，RUN 时 `set_fixed(k)`
    //     · band lane：未 started 时 `set_pace_free()` ⇒ 把状态打回 1X
    //   实测 `[fsm] state=2(RUN) want1x=0 fgen=1` 的下一拍就变 `state=0`，呈现永远 60/s。
    //   ⇒ 二者互斥：**自动档（三态）时关闭 band lane**，固定档（MGPU_HOST_FG_K=n）
    //     才用 band/gear 做窗口级搜索（与 34 文档"专线只挂固定档"一致）。
    h.k_band_on      = mgpu::env_flag_value(std::getenv("MGPU_K_BAND_VSYNC"), true) &&
                       !h.k_auto;
    h.panel_hz       = (p.vcfg.c_max_hz > 1.0) ? p.vcfg.c_max_hz : 120.0;
    // ★ 2026-12-19：采集模式（MGPU_CAPTURE_ONLY=1）：consumer 当采集卡 —— 全程 1X/real-only、
    //   不做 FG 插帧/换档/限帧 pace（stage_pacing 早退）；只收流 + dump + 呈现真帧。
    if (mgpu::env_flag_value(std::getenv("MGPU_CAPTURE_ONLY"), false)) {
        h.fg_k = 1; h.fg1x_k = 1; h.fg_target_k = 1;
        h.fg1x.store(true, std::memory_order_relaxed);
        std::puts("[host] CAPTURE_ONLY: 1X capture mode (no FG / no pace / no Execute)");
        std::fflush(stdout);
    }
    {
        mgpu::runtime::VblankPllConfig pc{};
        pc.period_ns = static_cast<int64_t>(std::llround(1e9 / h.panel_hz));
        h.vpll.configure(pc);
    }
    {
        // k 的范围与 34/96e 的 env 同义（MGPU_MFG_INTERP / MGPU_FSR_KMIN / MGPU_FSR_KMAX）
        uint32_t kmax = 4u;
        if (const char* e = std::getenv("MGPU_MFG_INTERP")) {
            const int v = std::atoi(e);
            if (v >= 2 && v <= 5) { kmax = static_cast<uint32_t>(v) + 1u; }
        }
        if (const char* e = std::getenv("MGPU_FSR_KMAX")) {
            const int v = std::atoi(e);
            if (v >= 2 && v <= 6) { kmax = static_cast<uint32_t>(v); }
        }
        uint32_t kmin = 2u;
        if (const char* e = std::getenv("MGPU_FSR_KMIN")) {
            const int v = std::atoi(e);
            if (v >= 2 && v <= 6) { kmin = static_cast<uint32_t>(v); }
        }
        if (kmin > kmax) { kmin = kmax; }
        // ★ S2（2026-12-11）：`MGPU_PRESENT_OWNER=ours` 时 OwnPresenter 的 k 在创建时就定了，
        //   k 环必须**锁死**在这一个值上（否则 h.fg_k 会被 band 改走，与 presenter 不一致）。
        {
            const char* po = std::getenv("MGPU_PRESENT_OWNER");
            const bool own = (po != nullptr) && (po[0] == 'o' || po[0] == 'O');
            if (own) {
                uint32_t kk = 4u;
                if (const char* e = std::getenv("MGPU_PRESENT_OWNER_K")) {
                    const int v = std::atoi(e);
                    if (v >= 2 && v <= 6) { kk = static_cast<uint32_t>(v); }
                }
                kmin = kmax = kk;
                std::printf("[host] PRESENT_OWNER=ours -> k locked to %u (band kmin=kmax)\n", kk);
                std::fflush(stdout);
            }
        }
        mgpu::runtime::VsyncBandConfig bc{};
        bc.c_hz  = h.panel_hz;
        bc.k_min = kmin;
        bc.k_max = kmax;
        bc.allow_down = mgpu::env_flag_value(std::getenv("MGPU_K_BAND_ALLOW_DOWN"), false);
        h.k_band.configure(bc);
        std::printf("[host] v4 engine: pacer=%d waitable=%d k_band=%d C=%.0fHz "
                    "period=%.0fus k=[%u,%u]\n",
                    h.pacer_on ? 1 : 0, h.pacer_waitable ? 1 : 0, h.k_band_on ? 1 : 0,
                    h.panel_hz, 1e6 / h.panel_hz, kmin, kmax);
    }

    rc = host_init_window(h, p, setup);   if (rc != 0) { return rc; }
    rc = host_init_device(h, p, setup);   if (rc != 0) { return rc; }
    rc = host_init_chain(h, p, setup);    if (rc != 0) { return rc; }
    rc = host_init_targets(h, p, setup);  if (rc != 0) { return rc; }
    rc = host_init_session(h, p, setup);  if (rc != 0) { return rc; }
    rc = host_init_inputs(h, p, setup);   if (rc != 0) { return rc; }
    rc = host_init_overlay(h, p, setup);  if (rc != 0) { return rc; }
    rc = host_init_capture(h, p, setup);  if (rc != 0) { return rc; }

    // ------------------------------------------------------------ 策略 ----
    // ★ v4 V0：接口与遥测保留，但**不再驱动模式切换**（37 §3 表最后一行）。
    //   非 VRR 下呈现模式是常量 Vsync（Present(1,0)），由 env_present 强制。
    VrrPolicy policy(p.vcfg);
    policy.set_force_off(p.force_off);
    std::printf("[host] policy: state=%s mode=%s (drive=%d)\n",
                vrr_state_name(policy.state()), present_mode_name(policy.effective_mode()),
                h.vrr_drive ? 1 : 0);
    std::printf("[host] >>> WATCH THE MONITOR OSD <<< it must follow each requested rate.\n"
                "[host]     OSD fixed at %.0fHz => no VRR; v4 presents sync=1 (tear-free).\n",
                p.vcfg.c_max_hz);

    // ------------------------------------------------------------ 主循环 ----
    //  P0 的"节奏器"就是：按请求速率 sleep 到点 -> 提交 -> Present。
    //  不追帧、不补帧（与 v3 的"来不及就不等"一致）；Present 的阻塞本身就是证据。
    // ★ v4 V0：呈现模式是常量 Vsync（37 §3）；MGPU_VRR_POLICY_DRIVE=1 回退旧行为。
    h.mode = h.vrr_drive ? policy.effective_mode() : PresentMode::Vsync;
    bool quit = false;
    // R3（§3.5-4）：`MGPU_PF_THREAD=1` 才把 capture+prepare 放到 worker，present 留主线程。
    //   ★ v4 V3（39 §2）：**默认开**。非 VRR 下它的收益不再是"减抖动"，而是
    //   "capture 阻塞不再拖累 vblank"——present 侧永远按网格准时提交。
    //   `MGPU_PF_THREAD=0` 回退 R2 的"五段同线程"路径（逐字节等价于重构前）。
    //   只在 game 段启用（nseg==1）：测试图/1X 段不进队列（§3.4-5）。
    const bool want_pf = mgpu::env_flag_value(std::getenv("MGPU_PF_THREAD"), true);
    h.pf_thread = want_pf && h.game_mode;
    // ★ 2026-12-11：交接深度。供给被限帧器钉成 C/k 之后，深度 1 的\"刚好赶上\"没有余量
    //   ⇒ 一批晚到就丢一整批（真机 take≈11ms、rpp 1.07）。深度 2 = 允许 worker 提前
    //   准备下一批（代价：+1 批呈现延迟）。`MGPU_PF_DEPTH=1` 回退原语义。
    {
        int d = 1;
        if (const char* e = std::getenv("MGPU_PF_DEPTH")) { d = std::atoi(e); }
        if (d < 1) { d = 1; }
        if (d > 4) { d = 4; }
        h.pf_depth_base = static_cast<uint32_t>(d);
        // 棘轮延迟上限默认 = base+1（最多多留 1 批 = 1 个输入帧周期；D 1→2 封顶），
        //   MGPU_PF_DEPTH_MAX 可显式放宽（≤4，注意 own 环深 4）。
        int dmax = (d < 2) ? 2 : d;
        if (const char* e = std::getenv("MGPU_PF_DEPTH_MAX")) { dmax = std::atoi(e); }
        if (dmax < d) { dmax = d; }
        if (dmax > 4) { dmax = 4; }
        h.pf_depth_max = static_cast<uint32_t>(dmax);
        // ★ 2026-12-19 P1：默认开启节点队列棘轮延迟（可用 MGPU_PF_RATCHET=0 关闭）
        h.pf_ratchet_on = mgpu::env_flag_value(std::getenv("MGPU_PF_RATCHET"), true);
        h.pf_q.set_depth(static_cast<uint32_t>(d));
        // 配对开关：`MGPU_PAIR=0` 回到 acquire_next（FIFO）。
        h.pair_on = mgpu::env_flag_value(std::getenv("MGPU_PAIR"), true);
        std::printf("[host] pf handoff depth = %u (1 = original, 2 = prep one batch ahead) ratchet=%d max=%u\n",
                    h.pf_q.depth(), h.pf_ratchet_on ? 1 : 0, h.pf_depth_max);
        std::fflush(stdout);
    }
    if (want_pf && !h.game_mode) {
        std::printf("[host] PF thread requested but NOT enabled (needs game mode)\n");
    }
    // ★ 2026-12-13（A/B 取证）：把"这一轮到底是几线程/有没有预取"打成一行，
    //   否则跑完无法证明用的是哪条路径（`MGPU_PF_THREAD=0` 以前一条日志都不留）。
    if (!h.pf_thread) {
        std::printf("[host] SINGLE-THREAD mode: capture+prepare+present on the main thread"
                    " (PF_THREAD=%d prefetch=%d own_copy_q=%d)\n",
                    want_pf ? 1 : 0, h.prefetch_on ? 1 : 0,
                    mgpu::env_flag_value(std::getenv("MGPU_OWN_COPY_Q"), true) ? 1 : 0);
    } else {
        std::printf("[host] MULTI-THREAD mode: worker=capture+prepare, main=present"
                    " (PF_THREAD=1 depth=%u prefetch=%d)\n",
                    h.pf_q.depth(), h.prefetch_on ? 1 : 0);
    }
    std::fflush(stdout);
    const int nseg = h.game_mode ? 1 : p.nrates;
    for (int ri = 0; ri < nseg && !quit; ++ri) {
        const double rate     = h.game_mode ? 0.0 : static_cast<double>(p.rates[ri]);
        const double period   = h.game_mode ? 0.0 : (1000.0 / rate);
        const int    seg_secs = h.game_mode ? p.game_secs : p.secs;
        DurationRing dur;
        InputIntervalRing iv;
        uint32_t n_pres = 0, n_fail = 0;
        uint32_t fail_streak = 0;
        double last_present = 0.0;
        double next = now_ms();
        // 真实翻转计数（GetFrameStatistics）的差分基准（每个 rate 段重置）
        DXGI_FRAME_STATISTICS fs_prev{};
        bool have_fs = false;
        uint64_t cap_prev = h.cap_frames;
        uint64_t acq_prev = h.n_acq;
        uint32_t fg_pres_prev = 0u;   // fst.frames_presented 上窗基准（算 FG 库实际上屏增量）
        double last_win = now_ms();
        const double t_end = now_ms() + 1000.0 * static_cast<double>(seg_secs);
        if (h.game_mode) {
            std::printf("[host] ---- segment source=game secs=%d (present on capture, k=1) ----\n",
                        seg_secs);
        } else {
            std::printf("[host] ---- segment rate=%.0fHz period=%.2fms secs=%d ----\n",
                        rate, period, seg_secs);
        }
        // ---- R3（§3.5-4 / §6.3）：`MGPU_PF_THREAD=1` 才起 worker ----
        //   关闭时下面走的就是 R2 的"五段同线程"路径，逐字节不变。
        //   LoopState 提到循环外：worker 与主线程共享同一份 segment 状态引用。
        LoopState lc{ h, p.vcfg, policy, p.jf, p.trace_on, p.no_bar, p.env_present, p.exe(),
                      dur, iv, fs_prev, have_fs, n_pres, n_fail, fail_streak,
                      cap_prev, acq_prev, fg_pres_prev, last_present, last_win,
                      next, rate, period };
        if (h.pf_thread) {
            h.publish_pf();                                   // 先发布初值再起线程
            // 2026-12-13: worker 独立调度 —— 主线程在 floor 里自旋 ~6.85ms/帧会抢占 worker
            //   (submit 实测等 19.4ms 而 worker 只需 9.3ms)。提优先级 + 可选绑核。
            // 第 2 步：呈现线程（默认关；swapchain Present 固定在本线程）
            h.present_thread = mgpu::env_flag_value(std::getenv("MGPU_PRESENT_THREAD"), false);
            if (h.present_thread) {
                h.present_worker = std::thread([&lc]() {
                    while (!lc.h.pf_quit.load(std::memory_order_relaxed)) {
                        const StageResult r = stage_present(lc);
                        if (r == StageResult::Quit) { break; }
                    }
                });
                std::printf("[host] PRESENT thread ON: presenter=thread, main=pacing+window\n");
                std::fflush(stdout);
            }
            h.pf_worker = std::thread([&lc]() {
                if (mgpu::env_flag_value(std::getenv("MGPU_WF_PRIO"), true)) {
                    (void)SetThreadPriority(GetCurrentThread(), THREAD_PRIORITY_ABOVE_NORMAL);
                }
                if (const char* e = std::getenv("MGPU_WF_CORE")) {
                    const int c = std::atoi(e);
                    if (c >= 0) { (void)SetThreadAffinityMask(GetCurrentThread(), 1ull << (c & 31)); }
                }
                worker_loop(lc);
            });
            std::printf("[host] PF thread ON: worker=capture+prepare, presenter=main (depth-1, wf_prio=%d)\n",
                        mgpu::env_flag_value(std::getenv("MGPU_WF_PRIO"), true) ? 1 : 0);
            std::fflush(stdout);
        }
        // ★★ 2026-12-13（异常感知）：看门狗。主循环 1.5 s 不推进就打印卡在哪一步 +
        //   设备移除原因 + DRED 面包屑（消费端"设备被打掉"时主线程常直接卡死在 D3D 调用里）。
        host_watchdog_start(h.dev.Get());
        std::printf("[host] exit hotkey: Ctrl+Alt+Q (global)\n");
        std::fflush(stdout);
        host_stage("loop");
        while (!quit && now_ms() < t_end) {
            if (InterlockedCompareExchange(&g_ctrl_quit, 0, 0) != 0) { quit = true; }
            host_tick();
            MSG m{};
            while (PeekMessageW(&m, nullptr, 0, 0, PM_REMOVE)) {
                if (m.message == WM_QUIT) { quit = true; }
                TranslateMessage(&m); DispatchMessageW(&m);
            }
            // ★ 2026-12-16（覆盖层热键退出）：overlay 常驻顶层时用户无法切回终端；
            //   全局轮询 **Ctrl+Alt+Q**（GetAsyncKeyState 不依赖窗口焦点），松手再按才触发。
            {
                static bool s_hk_down = false;
                const bool down = ((GetAsyncKeyState(VK_CONTROL) & 0x8000) != 0) &&
                                  ((GetAsyncKeyState(VK_MENU) & 0x8000) != 0) &&
                                  ((GetAsyncKeyState('Q') & 0x8000) != 0);
                if (down && !s_hk_down) {
                    std::printf("[host] exit hotkey Ctrl+Alt+Q -> quit\n");
                    std::fflush(stdout);
                    quit = true;
                }
                s_hk_down = down;
            }
            if (quit) { break; }

            // R0：五段调用（顺序 = 拆分前源码顺序；continue/break 由返回值表达）。
            //   R3 打开时 capture/prepare 在 worker 里跑，主线程只做 pacing/present/window。
            // ★★ 2026-12-13（**exp/thread-model-v2**）：主线程分段埋点。
            //   `[host] loop` 的 prep/submit/dr 在 PF_THREAD 下是跨线程混合值（不可信），
            //   只有 period/present 可靠。这里把主线程的 pacing/publish/present/window
            //   四段分别计时，1 Hz 打 `[mt]`，用于定位 period 里 non-present 的那 ~6.3ms。
            static double s_tp = 0.0, s_tb = 0.0, s_tq = 0.0, s_tw = 0.0, s_tl = 0.0;
            static uint64_t s_mn = 0;
            auto mnow = [] { return static_cast<double>(GetTickCount64()); };
            const double m0 = mnow();
            host_stage("pacing");
            stage_pacing(lc);
            const double m1 = mnow();
            StageResult sr;
            if (h.pf_thread && h.present_thread) {
                // 呈现线程在做 present；主线程只做消息泵 + 节流（不碰 vblank）
                h.publish_pf();
                stage_window(lc);
                { const double ti = mnow(); Sleep(1); h.loop_sum_idle += (mnow() - ti); ++h.loop_idle_n; }
                continue;
            }
            if (h.pf_thread) {
                h.publish_pf();          // pacing 可能刚换档：立刻让 worker 看到新 k/fg1x
                const double m2 = mnow();
                sr = stage_present(lc);  // 这里会阻塞在 take()，等 worker 交下一批
                const double m3 = mnow();
                s_tp += (m1 - m0); s_tb += (m2 - m1); s_tq += (m3 - m2);
                if (sr != StageResult::Quit && sr != StageResult::Skip) {
                    stage_window(lc);
                }
                const double m4 = mnow();
                s_tw += (m4 - m3); ++s_mn;
                if (m4 - s_tl >= 1000.0) {
                    s_tl = m4;
                    std::printf("[mt] n=%llu pacing=%.2fms publish=%.2fms present=%.2fms "
                                "window=%.2fms\n",
                                static_cast<unsigned long long>(s_mn),
                                s_mn ? s_tp / s_mn : 0.0, s_mn ? s_tb / s_mn : 0.0,
                                s_mn ? s_tq / s_mn : 0.0, s_mn ? s_tw / s_mn : 0.0);
                    std::fflush(stdout);
                    s_tp = s_tb = s_tq = s_tw = 0.0; s_mn = 0;
                }
                if (sr == StageResult::Quit) { quit = true; break; }
                if (sr == StageResult::Skip) { continue; }
                continue;
            }
            sr = stage_capture(lc);
            if (sr == StageResult::Quit) { quit = true; break; }
            if (sr == StageResult::Skip) { continue; }
            sr = stage_prepare(lc);
            if (sr == StageResult::Quit) { quit = true; break; }
            // ★ prepare 不在 Skip 里返回：它交出去的槽必须由 present 消费掉
            //   （mv_ok 的处置已搬到呈现侧），否则深度 1 会永久堵住下一批。
            sr = stage_present(lc);
            if (sr == StageResult::Quit) { quit = true; break; }
            if (sr == StageResult::Skip) { continue; }
            stage_window(lc);
        }
        if (h.pf_thread) {
            // 退出顺序（§3.5-4）：quit -> close/notify -> join -> 之后才是 fg 收尾。
            h.pf_quit.store(true);
            // 先让呈现线程退（take 会因 close 返回 false）
            if (h.present_thread && h.present_worker.joinable()) { h.present_worker.join(); }
            h.pf_q.close();
            if (h.pf_worker.joinable()) { h.pf_worker.join(); }
            std::printf("[host] PF thread joined: filled=%llu taken=%llu held=%d ratchet depth=%u up=%u down=%u\n",
                        static_cast<unsigned long long>(h.pf_q.filled()),
                        static_cast<unsigned long long>(h.pf_q.taken()),
                        h.pf_q.held() ? 1 : 0, h.pf_q.depth(),
                        static_cast<unsigned>(h.pf_ratch_up_n),
                        static_cast<unsigned>(h.pf_ratch_down_n));
            std::fflush(stdout);
        }
        std::printf("[host] segment done rate=%.0f frames=%llu\n", rate,
                    static_cast<unsigned long long>(h.frame));
    }

    // ★★ 2026-12-14（**关 consumer 崩溃的收尾**）：先让生产者停手（心跳置"极旧"
    //   ⇒ api_present 的 gate 立即生效），再等 300ms 让在飞的跨卡工作落地，
    //   最后才销毁设备。强杀进程（taskkill /F）无法走这里，所以请用 Ctrl-C/关窗口。
    //   h.sync 就是该 worker 的 DfSync 通道；主循环已退出，sreg.sweep() 不会再覆盖它。
    if (h.sync != nullptr) {
        h.sync->hb_consumer_ms = 1ull;
        MemoryBarrier();
    }
    // ★ 2026-12-19：内存缓冲 dump —— 采集结束后等待写盘线程把内存队列全部落盘
    if (mgpu::host::cdump_enabled()) {
        mgpu::host::cdump_begin_flush();
        std::puts("[dumpC] flushing memory buffer to disk ...");
        int ticks = 0;
        while (mgpu::host::cdump_busy()) {
            Sleep(500);
            if ((++ticks % 20) == 0) {
                uint64_t ram = 0, wr = 0, dr = 0;
                mgpu::host::cdump_status(&ram, &wr, &dr);
                std::printf("[dumpC] flushing ... ram=%lluMB written=%llu drops=%llu\n",
                            static_cast<unsigned long long>(ram),
                            static_cast<unsigned long long>(wr),
                            static_cast<unsigned long long>(dr));
                std::fflush(stdout);
            }
        }
        std::puts("[dumpC] flush done");
        std::fflush(stdout);
    }
    std::printf("[host] graceful shutdown: producer notified, wait 300ms\n");
    std::fflush(stdout);
    Sleep(300);
    host_shutdown(h, p);
    return 0;
}

}  // namespace mgpu::host
