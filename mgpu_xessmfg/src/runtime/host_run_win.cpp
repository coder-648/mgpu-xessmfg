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
#include "mgpu/transport/fg_link.h"   // ★ 2026-12-23（76）：FgLink epoch
#include "mgpu/runtime/fg_worker.h"     // ★ 2026-12-25（84 §20）：事件总线 W 状态机
#include "mgpu/runtime/fg_supervisor.h" // ★ 2026-12-25（84 §20）：事件总线 S 状态机
#include "mgpu/runtime/own_presenter_win.h"   // EvFlushHistory → own_presenter_request_reset_history
#include "mgpu/shim/shim_ini_win.h"
#include <atomic>
#include <cstring>
#include <string>
#include <thread>
#include <fstream>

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

// ---- ★ 2026-12-25（docs/rewrite/84 §20）：事件总线 worker 侧（MGPU_FG_BUS_WLINK 存在时）----
mgpu::fg::FgWorker g_bus_worker;
std::atomic<bool>  g_bus_worker_on{false};
std::atomic<bool>  g_bus_active{false};   // ★ 2026-12-26（P3）：收到 EvSessionActive 之后才跑 capture/present
std::atomic<bool>  g_spare_attach_pending{false};   // ★ 2026-12-26（85 §17）：热备 ACTIVE 后补做 producer attach 期间仍算“未就绪”
std::atomic<bool>  g_bus_paused{false};
std::atomic<bool>  g_bus_stop{false};
std::atomic<bool>  g_bus_thr_on{false};
std::thread        g_bus_thread;
HostCtx*           g_bus_ctx = nullptr;

bool bus_plan_cb(void*, uint32_t, uint8_t* out, uint32_t cap,
                 uint32_t* len, uint32_t* pace, uint32_t* plan_id) {
    if (g_bus_ctx == nullptr) { return false; }
    const uint32_t n = static_cast<uint32_t>(sizeof(mgpu::fg::xm::TransportPlan));
    if (n > cap) { return false; }
    std::memcpy(out, &g_bus_ctx->tp_plan, n);
    *len = n; *pace = 0u; *plan_id = 1u;
    return true;
}
void bus_on_active(void*, uint32_t sid, uint32_t gen) {
    g_bus_active.store(true, std::memory_order_release);
    std::printf("[host] bus: EvSessionActive sid=%u gen=%u\n", sid, gen);
    std::fflush(stdout);
    std::printf("[ev] who=W event=active_rx t_us=%llu\n", (unsigned long long)mgpu::fg::bus::qpc_us());
    std::fflush(stdout);
}
void bus_on_pause(void*, uint32_t sid, uint32_t reason) {
    g_bus_paused.store(true);
    std::printf("[host] bus: EvStreamPause sid=%u reason=%u -> 1X keep-alive (no exit)\n", sid, reason);
    std::fflush(stdout);
    std::printf("[ev] who=W event=pause_rx t_us=%llu\n", (unsigned long long)mgpu::fg::bus::qpc_us());
    std::fflush(stdout);
}
void bus_on_resume(void*, uint32_t sid) {
    g_bus_paused.store(false);
    std::printf("[host] bus: EvStreamResume sid=%u -> FG\n", sid);
    std::fflush(stdout);
    std::printf("[ev] who=W event=resume_rx t_us=%llu\n", (unsigned long long)mgpu::fg::bus::qpc_us());
    std::fflush(stdout);
}
void bus_on_flush(void*, uint32_t sid, uint32_t reason) {
    std::printf("[host] bus: EvFlushHistory sid=%u reason=%u\n", sid, reason);
    std::fflush(stdout);
    std::printf("[ev] who=W event=flush_rx t_us=%llu\n", (unsigned long long)mgpu::fg::bus::qpc_us());
    std::fflush(stdout);
    if (g_bus_ctx != nullptr && g_bus_ctx->own_presenter != nullptr) {
        mgpu::host::own_presenter_request_reset_history(
            static_cast<mgpu::host::OwnPresenter*>(g_bus_ctx->own_presenter));
    }
}
void bus_on_reset_layout(void*, uint32_t sid, uint32_t gen, uint32_t w, uint32_t h) {
    std::printf("[ev] who=W event=reset_layout_rx t_us=%llu\n", (unsigned long long)mgpu::fg::bus::qpc_us());
    std::fflush(stdout);
    // ★ 2026-12-25（85 §9 / P2）：MGPU_BUS_INPROC_RESET=1 → **进程内**重置（不 exit 42、不换 worker）：
    //   写 bus_reset_gen，等主线程（stage_present）在 ring_mu 内做完 history reset 写 done；
    //   返回后 FgWorker 会发 EvWorkerReady{gen} → S 走正常 Relayout→ACTIVE。默认 0 = 旧 exit42 行为。
    // ★ 2026-12-26（86 §4-1）：canvas 变化（新 out 尺寸 != 当前 canvas，2k↔4k）也走**同一条**进程内握手：
    //   主线程在 ring_mu 内做 in-proc canvas 重建（destroy→ResizeBuffers→重建资源→create 新 canvas）；
    //   只有重建失败/超时由主线程回 bus_reset_ok=false，这里才回落 exit 42。**不再**因为 canvas 变化
    //   提前 exit 42（85 §10 的「2k 叠 4k」由重建后 sink/presenter 尺寸一致根治；copy 尺寸守卫仍兜底）。
    static const bool inproc = [] {
        const char* e = std::getenv("MGPU_BUS_INPROC_RESET");
        return e != nullptr && e[0] == '1';
    }();
    if (inproc && g_bus_ctx != nullptr) {
        const uint32_t tg = (gen != 0u) ? gen : 1u;
        // 先把目标 canvas 尺寸写出去，再用 release 发布 gen（读端 acquire 后才能看到尺寸）。
        g_bus_ctx->bus_reset_w.store(w, std::memory_order_relaxed);
        g_bus_ctx->bus_reset_h.store(h, std::memory_order_relaxed);
        g_bus_ctx->bus_reset_ok.store(false, std::memory_order_relaxed);
        g_bus_ctx->bus_reset_gen.store(tg, std::memory_order_release);
        const uint64_t t0 = GetTickCount64();
        while (g_bus_ctx->bus_reset_done.load(std::memory_order_acquire) != tg &&
               (GetTickCount64() - t0) < 15000ull) {
            Sleep(2);
        }
        const bool done = g_bus_ctx->bus_reset_done.load(std::memory_order_acquire) == tg;
        const bool okr = done && g_bus_ctx->bus_reset_ok.load(std::memory_order_relaxed);
        std::printf("[host] bus: EvResetLayout sid=%u gen=%u %ux%u -> in-process reset %s (%llums)\n",
                    sid, gen, w, h,
                    okr ? "done" : (done ? "FAILED" : "TIMEOUT"),
                    static_cast<unsigned long long>(GetTickCount64() - t0));
        std::fflush(stdout);
        if (!okr) {
            // 兜底：主线程重建失败/卡死 → 回到同 sid 重拉（新 worker 按新尺寸建链）
            std::printf("[host] bus: EvResetLayout sid=%u gen=%u -> exit 42 (same-sid respawn)\n",
                        sid, gen);
            std::fflush(stdout);
            mgpu::host::host_request_exit(42);
        }
        return;
    }
    std::printf("[host] bus: EvResetLayout sid=%u gen=%u %ux%u -> exit 42 (same-sid respawn)\n",
                sid, gen, w, h);
    std::fflush(stdout);
    mgpu::host::host_request_exit(42);
}
void bus_on_reset_xefg(void*, uint32_t sid, uint32_t cw, uint32_t ch, uint32_t cm) {
    std::printf("[host] bus: EvResetXefg sid=%u canvas=%ux%u colour_mode=%u -> own_recreate\n",
                sid, cw, ch, cm);
    std::fflush(stdout);
    std::printf("[ev] who=W event=reset_xefg_rx t_us=%llu\n", (unsigned long long)mgpu::fg::bus::qpc_us());
    std::fflush(stdout);
    // ★ 2026-12-25（84 §25 / §13.4 第 5 条）：复用既有 own_presenter 重建路径（stage_record_own 内
    //   在 ring_mu 下 destroy+create + set_interp/prewarm）；等价于 own_presenter_reset_xefg。
    if (g_bus_ctx != nullptr) {
        g_bus_ctx->own_recreate.store(true, std::memory_order_relaxed);
    }
}
void bus_on_stop(void*, uint32_t sid, uint32_t reason) {
    std::printf("[host] bus: EvWorkerStop sid=%u reason=%u -> graceful exit\n", sid, reason);
    std::fflush(stdout);
    std::printf("[ev] who=W event=stop_rx t_us=%llu\n", (unsigned long long)mgpu::fg::bus::qpc_us());
    std::fflush(stdout);
    mgpu::host::host_request_exit(0);
}

bool bus_worker_start(const char* wlink, uint32_t sid) {
    wchar_t wl[256]{};
    MultiByteToWideChar(CP_UTF8, 0, wlink, -1, wl, 256);
    mgpu::fg::FgWorker::Hooks hk{};
    hk.user = nullptr;
    hk.plan = &bus_plan_cb;
    hk.on_active = &bus_on_active;
    hk.on_pause = &bus_on_pause;
    hk.on_resume = &bus_on_resume;
    hk.on_flush = &bus_on_flush;
    hk.on_reset_layout = &bus_on_reset_layout;
    hk.on_reset_xefg = &bus_on_reset_xefg;
    hk.on_stop = &bus_on_stop;
    g_bus_active.store(false, std::memory_order_relaxed);
    if (!g_bus_worker.start(wl, sid, hk, 250u)) { return false; }
    g_bus_worker_on.store(true);
    return true;
}

}  // namespace

bool host_bus_worker_on() { return g_bus_worker_on.load(); }
bool host_bus_paused()    { return g_bus_paused.load(); }
// ★ 2026-12-26（85 §15 / P3 增强）：W 真上屏信号（host_show_overlay 首帧 Present 后调）→ FgWorker 发 EvPresentReady。
void host_bus_notify_presented() {
    if (g_bus_worker_on.load()) { g_bus_worker.notify_presented(); }
}
bool host_bus_active() {
    return !g_bus_worker_on.load() ||
           (g_bus_active.load(std::memory_order_acquire) &&
            !g_spare_attach_pending.load(std::memory_order_acquire));
}
void host_bus_pump() {
    // ★ 2026-12-25（84 §23.4）：bus worker 由专用线程泵（见 host_run），这里只在无线程时兜底
    if (g_bus_worker_on.load() && !g_bus_thr_on.load()) { g_bus_worker.pump(0u); }
}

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
    // ★ 2026-12-25（82）：worker 冷启动阶段计时（make-before-break/warm standby 基线）。
    //   每阶段一行 `[host] cold <stage> +Nms`（相对本 worker host_run 入口）。
    const uint64_t cold_t0 = static_cast<uint64_t>(GetTickCount64());
    auto cold_mark = [&](const char* stage) {
        const uint64_t nowc = static_cast<uint64_t>(GetTickCount64());
        std::printf("[host] cold %-8s +%llums\n", stage,
                    static_cast<unsigned long long>(nowc >= cold_t0 ? nowc - cold_t0 : 0ull));
        std::fflush(stdout);
    };
    // 入口差异只在这里：legacy 把 v4 的开关在"用户没显式设"时关掉（复现 96e）。
    host_apply_profile(desc);
    // ★ 2026-12-25（84 §20）：事件总线 worker（S 通过 env 传 MGPU_FG_BUS_WLINK/SID）
    const char* bus_wlink_env = std::getenv("MGPU_FG_BUS_WLINK");
    const bool bus_worker = (bus_wlink_env != nullptr && bus_wlink_env[0] != '\0');
    // ★ 2026-12-23（76 顶层结构）：worker 模式（MGPU_FG_WORKER_EPOCH 非 0）先 HELLO（写 FgLink），
    //   让 producer 的 epoch 握手开始；随后照常初始化，READY 在资源就绪后写。
    // ★ 2026-12-24（P1-11）：per-worker graceful stop event（supervisor/console 置事件 → 主循环正常收尾）
    mgpu::fg::fg_worker_stop_create(static_cast<uint32_t>(GetCurrentProcessId()));
    const uint32_t w_epoch = host_worker_epoch();
    if (w_epoch != 0u) { host_fg_link_hello(); }
    cold_mark("hello");
    // ★ 2026-12-23（FG 态开关 consumer 架构）：game 源启动前先看 producer 的 FG 门控；
    //   已经脱离 FG 态（菜单/加载，fg_enabled=0）→ 立即以 43 退出（不做任何 GPU/窗口初始化），
    //   由 supervisor 在 FG 恢复时再拉起全新进程。
    if (host_env_game_source() && !bus_worker &&
        !mgpu::env_flag_value(std::getenv("MGPU_CAPTURE_ONLY"), false)) {
        // ★ 2026-12-24（真机启动首 worker 误退 43）：有 FgGovernor 时 FG 态以 FgLink 为权威，
        //   不能再检查旧 DfSync fg_enabled（worker init 前它可能仍是旧值 0）→ 会立刻 exit 43，
        //   造成 supervisor 二次 spawn + 启动卡顿。只有无 governor（旧 fakerFG/旧路径）才看 DfSync。
        mgpu::fg::FgLink* gl = mgpu::fg::fg_link_open();
        const bool gov = mgpu::fg::fg_link_valid(gl) && gl->game_pid != 0u;
        if (w_epoch != 0u && gov) {
            if (!host_fg_link_epoch_stable(w_epoch)) {
                std::printf("[host] epoch %u invalid at startup (fg=%d user=%u game_epoch=%u req=%u) -> exit 43\n",
                            w_epoch, host_fg_link_fg_on() ? 1 : 0,
                            host_fg_link_user_enabled() ? 1u : 0u,
                            host_fg_link_game_epoch(), host_fg_link_req_epoch());
                std::fflush(stdout);
                return 43;
            }
        } else if (w_epoch != 0u && host_fg_link_active() &&
                   (!host_fg_link_fg_on() || host_fg_link_game_epoch() != w_epoch)) {
            std::printf("[host] epoch %u invalid at startup (fg=%d game_epoch=%u) -> exit 43\n",
                        w_epoch, host_fg_link_fg_on() ? 1 : 0, host_fg_link_game_epoch());
            std::fflush(stdout);
            return 43;
        } else if (w_epoch == 0u && host_fg_gate_state() == 0) {
            std::printf("[host] FG gate off at startup -> exit 43 (wait for FG on)\n");
            std::fflush(stdout);
            return 43;
        }
    }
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
            if (um != 0 && um != 2 && um != 4) {   // ★ 2026-12-28: uiMode=2 (BACKBUFFER_UITEXTURE) 也需要 UI 流
                h.tp_plan.s[mgpu::fg::xm::kStreamUi].flags |= mgpu::fg::xm::kStreamFlagOff;
                (void)mgpu::fg::xm::plan_seal(h.tp_plan);   // ★ 改过 plan 必须重新封 CRC（否则生产者 REJECT crc）
            }
        }
    }
    // ★ 2026-12-25（84 §20）：事件总线 W 状态机（plan 已定稿；S 用 env 传 wlink/sid）
    if (bus_worker) {
        g_bus_ctx = &h;
        uint32_t bsid = 0u;
        if (const char* se = std::getenv("MGPU_FG_BUS_SID")) {
            bsid = static_cast<uint32_t>(std::strtoul(se, nullptr, 10));
        }
        const bool bok = bus_worker_start(bus_wlink_env, bsid);
        std::printf("[host] bus worker %s (link=%s sid=%u)\n", bok ? "ON" : "start FAILED",
                    bus_wlink_env, bsid);
        std::fflush(stdout);
        if (bok) {
            // ★ 2026-12-25（84 §23.4）：**专用泵线程** —— 主循环可能长时间卡在 stage_pacing/present
            //   （stream 初段 starve、WGC 遮挡等），若只在主循环 pump，事件 ack/续约都会被拖死。
            g_bus_stop.store(false);
            g_bus_thread = std::thread([] {
                while (!g_bus_stop.load()) { g_bus_worker.pump(5u); }
            });
            g_bus_thr_on.store(true);
        }
    }

    int rc = host_init_params(p);
    if (rc != 0) { return rc; }
    cold_mark("params");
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

    // ★ 2026-12-26（85 §17 / 热备隔离）：bus 热备 worker（env MGPU_FG_SPARE=1，S 的 spawn_spare 设置）
    //   在 EvSessionActive 之前**不 attach producer**：只做 window/device/chain/targets（隐藏窗口 +
    //   D3D12 + XeFG context，全是本进程内资源）；host_init_session（DfSync 写）、publish_plan、
    //   inputs（xm ring 映射/upscale/池）、overlay、capture（WGC/stream 颜色源）与 epoch READY
    //   全部推迟到主循环里 ACTIVE 后补做（attach_pending / g_spare_attach_pending）。
    //   这样活动会话期间第二个 worker 不碰 DfSync/plan/ring/颜色源/窗口显示 ⇒ 无「顶部错位」类干扰。
    const bool bus_spare = bus_worker && mgpu::env_flag_value(std::getenv("MGPU_FG_SPARE"), false);
    // epoch 就绪（76 握手）：producer 收到 worker_ready_epoch==E 后才录制/发布 epoch E 的帧。
    auto epoch_ready = [&]() -> int {
        if (w_epoch == 0u) { return 0; }
        mgpu::fg::FgLink* gl = mgpu::fg::fg_link_open();
        const bool gov = mgpu::fg::fg_link_valid(gl) && gl->game_pid != 0u;
        if (gov && !host_fg_link_epoch_stable(w_epoch)) {
            std::printf("[host] epoch %u invalidated during init -> exit 43\n", w_epoch);
            std::fflush(stdout);
            return 43;
        }
        if (!gov && host_fg_link_active() &&
            (!host_fg_link_fg_on() || host_fg_link_game_epoch() != w_epoch)) {
            std::printf("[host] epoch %u invalidated during init -> exit 43\n", w_epoch);
            std::fflush(stdout);
            return 43;
        }
        h.ring.mark_worker_ready(w_epoch);
        host_fg_link_ready(w_epoch);
        cold_mark("ready");
        return 0;
    };
    // producer attach 阶段（session→plan→inputs→overlay→capture + epoch ready）：热备 worker 推迟到
    // ACTIVE 后（attach_pending）才执行；普通 worker 启动时按原顺序内联（见下方 if (!bus_spare)）。
    auto attach_producer = [&]() -> int {
        int arc = host_init_session(h, p, setup);
        if (arc != 0) { return arc; }
        cold_mark("session");
        // ★ 2026-12-25（PBZ 启动死锁）：init（XeFG model/shader port）可能 >2s，先写一次心跳表明消费端
        //   已就绪（producer 不再把 hb==0 当“无消费者”而 teardown）；主循环起来后 host_session_tick 照常刷新。
        if (h.sync != nullptr) {
            h.sync->hb_consumer_ms = static_cast<uint64_t>(GetTickCount64());
            MemoryBarrier();
        }
        host_publish_plan(h);
        // ★ 2026-12-26（85 §18）：立刻写心跳 + kick 握手（跳过 ConsumerSession kAttachSettleMs=150ms 去抖）：
        //   attach 余下阶段（inputs/overlay/capture ~几百 ms）期间 producer 的 Attached settle 就能跑完，
        //   attach 结束即可出首帧。
        if (h.sync != nullptr) {
            const uint64_t kn = static_cast<uint64_t>(GetTickCount64());
            h.sync->hb_consumer_ms = kn;
            MemoryBarrier();
            (void)h.sreg.kick_handshake(h.sess_member, kn);
        }
        arc = host_init_inputs(h, p, setup);
        if (arc != 0) { return arc; }
        cold_mark("inputs");
        if (h.sync != nullptr) { h.sync->hb_consumer_ms = static_cast<uint64_t>(GetTickCount64()); MemoryBarrier(); }
        arc = host_init_overlay(h, p, setup);
        if (arc != 0) { return arc; }
        cold_mark("overlay");
        if (h.sync != nullptr) { h.sync->hb_consumer_ms = static_cast<uint64_t>(GetTickCount64()); MemoryBarrier(); }
        arc = host_init_capture(h, p, setup);
        if (arc != 0) { return arc; }
        cold_mark("capture");
        if (h.sync != nullptr) { h.sync->hb_consumer_ms = static_cast<uint64_t>(GetTickCount64()); MemoryBarrier(); }
        return epoch_ready();
    };
    bool attach_pending = false;
    if (!bus_spare) {
        // ★ 2026-12-24（启动卡顿）：host_init_session 只依赖 DfSync/env，不依赖 D3D/窗口；
        //   先建立 session 并**立刻下发 plan**，让 producer 的布局/槽初始化与 consumer 的
        //   D3D12/XeFG 冷启动并行，而不是等 consumer 全初始化完才开始（省 ~0.5–1s）。
        rc = host_init_session(h, p, setup);  if (rc != 0) { return rc; }
        cold_mark("session");
        // ★ 2026-12-25（PBZ 启动死锁）：init（XeFG model/shader port）可能 >2s，先写一次心跳表明消费端
        //   已就绪（producer 不再把 hb==0 当“无消费者”而 teardown）；主循环起来后 host_session_tick 照常刷新。
        if (h.sync != nullptr) {
            h.sync->hb_consumer_ms = static_cast<uint64_t>(GetTickCount64());
            MemoryBarrier();
        }
        host_publish_plan(h);
        rc = host_init_window(h, p, setup);   if (rc != 0) { return rc; }
        cold_mark("window");
        rc = host_init_device(h, p, setup);   if (rc != 0) { return rc; }
        cold_mark("device");
        // ★ 2026-12-25（85 冷启动 · 试验结论）：把 ring 等待放后台线程与 chain 并行，实测 chain 被拖慢
        //   （GPU/device 竞争：530ms→730ms）、inputs 从 312ms→94ms，总 ready 基本不变（~1.0s）⇒ 已回退。
        rc = host_init_chain(h, p, setup);    if (rc != 0) { return rc; }
        cold_mark("chain");     // 含自建链 + XeFG port/own presenter init + selftest
        rc = host_init_targets(h, p, setup);  if (rc != 0) { return rc; }
        cold_mark("targets");
        rc = host_init_inputs(h, p, setup);   if (rc != 0) { return rc; }
        cold_mark("inputs");
        rc = host_init_overlay(h, p, setup);  if (rc != 0) { return rc; }
        cold_mark("overlay");
        rc = host_init_capture(h, p, setup);  if (rc != 0) { return rc; }
        cold_mark("capture");
        // ★ 2026-12-23（76 epoch 握手）：全部资源就绪（ring + upscale + colour source）→ worker READY，
        //   producer 收到 worker_ready_epoch==E 后才开始录制/发布 epoch E 的帧。
        rc = epoch_ready(); if (rc != 0) { return rc; }
    } else {
        rc = host_init_window(h, p, setup);   if (rc != 0) { return rc; }
        cold_mark("window");
        rc = host_init_device(h, p, setup);   if (rc != 0) { return rc; }
        cold_mark("device");
        rc = host_init_chain(h, p, setup);    if (rc != 0) { return rc; }
        cold_mark("chain");
        rc = host_init_targets(h, p, setup);  if (rc != 0) { return rc; }
        cold_mark("targets");
        // ★ 2026-12-26（85 §17）：game 源的热备在 attach 前也按 game 段参数跑循环（否则 parked 期间按
        //   demo 5s/档位段算好 nseg/seg_secs；ACTIVE 后还要先白等一段 demo 段才轮到 game 段 → 首帧上屏慢几秒）。
        //   主循环在 attach 完成前被 host_bus_active() 门住，不会在 colour_source 初始化前做 capture。
        if (p.want_game) { h.game_mode = true; }
        // ★ 2026-12-26（85 §18）：producer 无关的 inputs 资源（fake MV/DP + up/up2/hudless）在 parked 阶段
        //   预建，attach 时只剩 ring 等待/配对/pools。
        rc = host_init_inputs_pre(h, p, setup);  if (rc != 0) { return rc; }
        cold_mark("inputs-pre");
        attach_pending = true;
        g_spare_attach_pending.store(true, std::memory_order_release);
        std::printf("[host] spare worker: parked before producer attach "
                    "(session/plan/inputs/overlay/capture deferred until ACTIVE)\n");
        std::fflush(stdout);
    }

    // ★ 2026-12-27（85 §20.5）：冷启动 worker 在开始 capture 前等 producer adopt 重建槽 fence
    //   （XmControl.fence_forward 变化）并重开一次 ring 映射，打开新 fence（撕裂修复；spare 在 attach 后已做）。
    if (bus_worker && !bus_spare) {
        static const bool s_reinit = [] {
            const char* e = std::getenv("MGPU_ATTACH_REINIT");
            return (e == nullptr) || (e[0] != '0');
        }();
        if (s_reinit) {
            const uint64_t tw0 = static_cast<uint64_t>(GetTickCount64());
            while (!h.ring.fence_forward_changed() &&
                   static_cast<uint64_t>(GetTickCount64()) - tw0 < 1000ull) {
                if (h.sync != nullptr) {
                    h.sync->hb_consumer_ms = static_cast<uint64_t>(GetTickCount64());
                    MemoryBarrier();
                }
                host_publish_plan(h);
                Sleep(2);
            }
            if (h.ring.fence_forward_changed()) {
                // ★ 2026-12-27（85 §20.5 性能）：只重开 fence 句柄（资源保持）；失败才完整 shutdown+init。
                const double rf0 = static_cast<double>(GetTickCount64());
                bool rok = h.ring.refresh_fences();
                const bool fast = rok;
                if (!rok) {
                    h.ring.shutdown();
                    rok = h.ring.init(h.dev.Get());
                }
                if (rok) {
                    h.ring.pair_select(h.tp_plan.pair);
                    h.ssw = h.ring.stream_width(mgpu::fg::xm::kStreamMv);
                    h.ssh = h.ring.stream_height(mgpu::fg::xm::kStreamMv);
                }
                std::printf("[host] worker: ring %s after producer adopt %s (slots=%u %ux%u, %.1fms)\n",
                            fast ? "fences refreshed" : "reinit", rok ? "ok" : "FAILED",
                            h.ring.slots(), h.ssw, h.ssh, static_cast<double>(GetTickCount64()) - rf0);
                std::fflush(stdout);
            } else {
                std::printf("[host] worker: no producer-adopt fence change within 1000ms (keep mapping)\n");
                std::fflush(stdout);
            }
        }
    }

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
        // ★★ 2026-12-22（方案 A，docs/rewrite/71 §3）：`MGPU_OWN_ASYNC=1` 时批环异步 prep/exec ——
        //   worker 在 pickup 后立刻 acquire 槽并 Submit(N+1)，presenter 呈现 N ⇒ 交接至少要 2 深
        //   （否则 worker 被 depth-1 的 wait_room 卡住、又回到"等批网格"）。环深默认 4 ⇒ 上限 3。
        if (own_async_on()) {
            // ★★ 2026-12-22 复现台 A/B 结论（务必保留这段注释）：
            //   async 批环与"交接深度"是**两个正交旋钮**，而深度直接换延迟：
            //   · depth 1 + 棘轮关：pickup→gen0 PresentStart ≈ 2.8ms，sysrel→gen0 flip ≈ -3ms（与 legacy 相同/略好）；
            //   · depth 2（或棘轮自动升到 2）：worker 提前一批 pickup/Execute，但 FIFO 排队 +
            //     生产端 credit 余量 ⇒ 显示相位整体晚 ≈1 个输入周期（实测 pickup→gen0 +16~35ms、sysrel→gen0 +22ms）。
            //   ⇒ async 默认**不改** depth（保持 env/default）且**默认关棘轮**（MGPU_PF_RATCHET=1 可显式打开做实验）。
            if (const char* re = std::getenv("MGPU_PF_RATCHET"); re == nullptr || re[0] == '\0') {
                h.pf_ratchet_on = false;
            }
            std::printf("[host] MGPU_OWN_ASYNC=1 -> async batch ring (handoff depth=%u kept, ratchet=%d)\n",
                        h.pf_q.depth(), h.pf_ratchet_on ? 1 : 0);
            std::fflush(stdout);
        } else if (own_exec_worker_on()) {
            // ★ 2026-12-22（MGPU_OWN_EXEC_WORKER=1）：exec 在 worker ⇒ 强制 pf 深度 1 + 关棘轮。
            //   outs 只有 2 个 parity：深度≥2 时 worker 可能对 N+2 做 Execute，与 presenter 正在
            //   拷的批 N（同 parity）冲突；深度 1 时 N 在展示、N+1 在做 A+B，parity 天然不同。
            h.pf_depth_base = 1u;
            h.pf_depth_max  = 1u;
            h.pf_ratchet_on = false;
            h.pf_q.set_depth(1u);
            std::printf("[host] MGPU_OWN_EXEC_WORKER=1 -> pf depth forced 1 (ratchet off)\n");
            std::fflush(stdout);
        }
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
    int exit_code = 0;   // ★ 2026-12-24（P1-11）：优雅退出码（stop event / host_request_exit → 43/42）
    // ★ 2026-12-26（85 §19）：bus worker 首次进入 ACTIVE（含热备/暖备提升）→ 先 invalidate prev + 2 批
    //   self-pair settle 再插值（否则新 worker/新 context 的首个插值批顶部出现果冻状错位）。
    bool first_active_settle = bus_worker;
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
        // ★ 2026-12-26（85 §16.1）：t_end 在 standby 等待期间按等待时长顺延（见下方 gate）
        double t_end = now_ms() + 1000.0 * static_cast<double>(seg_secs);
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
        std::thread t_fprobe;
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
            // ★ 2026-12-23（P1.1）：独立 fence 探针线程（测 Δfence；MGPU_FENCE_PROBE=0 关）
            if (mgpu::env_flag_value(std::getenv("MGPU_FENCE_PROBE"), true)) {
                t_fprobe = std::thread([&lc]() { fence_probe_loop(lc); });
            }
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
        double first_sp_ms = 0.0, first_rin_ms = 0.0;   // ★ 2026-12-27：first ACTIVE 首帧停顿拆分
        uint64_t first_attach_ms = 0ull;
        while (!quit && now_ms() < t_end) {
            if (InterlockedCompareExchange(&g_ctrl_quit, 0, 0) != 0) { quit = true; }
            host_bus_pump();   // ★ 2026-12-25（84 §20）：事件总线 W（Pause/Resume/Stop/Reset*）
            if (host_exit_requested()) { exit_code = host_exit_code(); quit = true; break; }
            if (mgpu::fg::fg_worker_stop_requested()) {
                std::printf("[host] graceful stop event received -> exit 43\n");
                std::fflush(stdout);
                if (h.sync != nullptr) { h.sync->hb_consumer_ms = 1ull; MemoryBarrier(); }
                exit_code = 43;
                quit = true;
                break;
            }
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

            // ★ 2026-12-26（85 §15 / P3 增强）：bus worker 在收到 EvSessionActive 之前**不跑** capture/prepare/present
            //   （standby / 热备 worker 已 init 完但隐藏：不读发布槽、不呈现、不抢活动会话语义；只保持心跳与退出检查）。
            // ★ 2026-12-27：门控移到 stage_pacing 之前 —— 原来 standby 每 1ms 还会跑一次 stage_pacing。
            // ★ 2026-12-27（early/hot spare ACTIVE attach 修复）：spare 被提升 → EvSessionActive 后
            //   g_bus_active=true 但 g_spare_attach_pending=true（host_bus_active() 仍 false）。
            //   必须在门控前放行这一拍，让下面的 attach_pending 块执行（先 attach producer 再 capture）。
            const bool spare_attach_now =
                attach_pending && g_bus_active.load(std::memory_order_acquire);
            if (bus_worker && !host_bus_active() && !spare_attach_now) {
                if (h.sync != nullptr) {
                    h.sync->hb_consumer_ms = static_cast<uint64_t>(GetTickCount64());
                    MemoryBarrier();
                }
                // ★ 2026-12-26（85 §16.1）：standby/热备等待**不算** segment 时长 → 顺延 t_end，
                //   否则 producer segment 结束(t_end 到)时备用 worker 会和主 worker 一起 exit 0，
                //   S 会当会话 worker 退出处理（会话抖动/多 sid）。提升为 ACTIVE 后仍拿到完整段时长。
                const double sw0 = static_cast<double>(GetTickCount64());
                Sleep(1);
                t_end += static_cast<double>(GetTickCount64()) - sw0;
                continue;
            }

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
            // ★ spare 首次 ACTIVE：本拍先完成 attach（h.sync/plan/ring 都尚未建立，跳过 pacing）
            if (!spare_attach_now) {
                stage_pacing(lc);
                if (first_active_settle) { first_sp_ms = mnow() - m0; }
            }
            // ★ 2026-12-26（85 §17 / 热备隔离）：热备 worker 首次 EvSessionActive（g_bus_active=true，但
            //   g_spare_attach_pending 仍使 host_bus_active()=false）→ 主线程补做 producer attach
            //   （session/plan/inputs/overlay/capture），完成后再放行 pf_worker/主线程的 capture/present。
            if (attach_pending && g_bus_active.load(std::memory_order_acquire)) {
                attach_pending = false;
                const uint64_t a0 = static_cast<uint64_t>(GetTickCount64());
                std::printf("[host] spare worker: ACTIVE -> attach producer ...\n");
                std::fflush(stdout);
                const int arc = attach_producer();
                // ★ 2026-12-26（85 §18）：握手已在 attach_producer 开头 kick（hs_req 已写、心跳已在跑）；
                //   这里只短等（≤150ms）确认 producer 回了 hs_ack，随后放行主循环（producer 的 Attached
                //   settle 在 attach 期间已并行跑完，首帧很快）。
                uint64_t hs_ms = 0ull;
                if (arc == 0) {
                    const uint64_t h0 = static_cast<uint64_t>(GetTickCount64());
                    for (;;) {
                        h.sess_ms = 0ull;             // 绕过 host_session_tick 的 100ms 节流
                        host_session_tick(h);
                        if (h.sync == nullptr) { break; }
                        const uint32_t hq = h.sync->hs_req;
                        if (hq != 0u && h.sync->hs_ack == hq) { break; }
                        if (static_cast<uint64_t>(GetTickCount64()) - h0 >= 150ull) { break; }
                        Sleep(5);
                    }
                    hs_ms = static_cast<uint64_t>(GetTickCount64()) - h0;
                }
                const uint64_t ams = static_cast<uint64_t>(GetTickCount64()) - a0;
                first_attach_ms = ams;
                t_end += static_cast<double>(ams);   // attach+握手时间不计入 segment 时长
                std::printf("[host] spare worker: attach %s (%llums, handshake %llums)\n",
                            (arc == 0) ? "done" : "FAILED",
                            static_cast<unsigned long long>(ams),
                            static_cast<unsigned long long>(hs_ms));
                std::fflush(stdout);
                if (arc != 0) { exit_code = arc; quit = true; break; }
                // ★ 2026-12-27（85 §20.5）：producer 同布局采纳（adopt）会重建槽共享 fence（g_fv 从 0），
                //   worker attach 早先 ring.init 打开的是旧 fence 句柄 → 握手 ack（在 producer adopt 之后）
                //   这里重开一次 ring 映射（shutdown+init，打开新 fence）；撕裂因此消失。MGPU_ATTACH_REINIT=0 可关（调试）。
                {
                    static const bool s_attach_reinit = [] {
                        const char* e = std::getenv("MGPU_ATTACH_REINIT");
                        return (e == nullptr) || (e[0] != '0');
                    }();
                    if (s_attach_reinit) {
                        // ★ 2026-12-27（85 §20.5 性能）：producer adopt 只重建共享 fence → 只重开 fence 句柄，
                        //   不销毁/重建 16 槽资源（原来 shutdown+init 在热备 ACTIVE 首帧引入 ~280ms 停顿）。
                        const double rf0 = mnow();
                        bool rok = h.ring.refresh_fences();
                        const bool fast = rok;
                        if (!rok) {
                            h.ring.shutdown();
                            rok = h.ring.init(h.dev.Get());
                        }
                        if (rok) {
                            h.ring.pair_select(h.tp_plan.pair);
                            h.ssw = h.ring.stream_width(mgpu::fg::xm::kStreamMv);
                            h.ssh = h.ring.stream_height(mgpu::fg::xm::kStreamMv);
                        }
                        first_rin_ms = mnow() - rf0;
                        std::printf("[host] spare worker: ring %s after adopt %s (slots=%u %ux%u, %.1fms)\n",
                                    fast ? "fences refreshed" : "reinit", rok ? "ok" : "FAILED",
                                    h.ring.slots(), h.ssw, h.ssh, first_rin_ms);
                        std::fflush(stdout);
                    }
                }
                g_spare_attach_pending.store(false, std::memory_order_release);
            }
            if (first_active_settle) {
                first_active_settle = false;
                h.own_prev_invalid.store(true, std::memory_order_relaxed);
                h.prev_mv_slot = 0u; h.mv_slot = 0u; h.mv_seq = 0ull;
                h.pf_valid = false; h.pf_up2 = false; h.pf_set_clear();
                h.cur_fallback_degraded = false;
                h.frame_colour_only = false; h.prev_colour_only = false;
                h.ring.pair_update_watermark(0ull, 0u, 0u, true);
                h.cap_fid = 0u; h.cap_qpc_ms = 0ull;
                h.pair_last_seq = 0ull; h.pair_last_fid = 0u; h.pair_last_seq12 = 0u;
                h.pair_last_was_exact = false; h.pair_last_good_slot = -1; h.pair_last_good_seq = 0ull;
                // ★ 2026-12-27：重置循环/取槽统计，避免 standby 阶段或首帧把 1s/10s 窗口的 submit 拉爆
                h.loop_sum_period = h.loop_sum_prep = h.loop_sum_submit = h.loop_sum_present = 0.0;
                h.loop_prev_p0 = 0.0;
                lc.t_prep0 = 0.0; lc.t_prep1 = 0.0;
                h.sum_take = 0.0; h.max_take = 0.0; h.n_take = 0u;
                const double nowm = mnow();
                const double other_ms = nowm - m0 - first_sp_ms -
                                        static_cast<double>(first_attach_ms) - first_rin_ms;
                std::printf("[host] first ACTIVE -> invalidate prev + 2 self-pair settle "
                            "(pacing=%.1fms attach=%llums ring=%.1fms other=%.1fms total=%.1fms)\n",
                            first_sp_ms, static_cast<unsigned long long>(first_attach_ms),
                            first_rin_ms, other_ms, nowm - m0);
                std::fflush(stdout);
            }
            // ★ 2026-12-24（P1-11）：控制面请求的优雅退出（FG off / epoch 失效）→ 不再继续 GPU 阶段
            if (host_exit_requested()) { exit_code = host_exit_code(); quit = true; break; }
            if (mgpu::fg::fg_worker_stop_requested()) {
                std::printf("[host] graceful stop event received -> exit 43\n");
                std::fflush(stdout);
                exit_code = 43;
                quit = true;
                break;
            }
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
            if (t_fprobe.joinable()) { t_fprobe.join(); }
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
    // ★ 2026-12-25（84 §23.4）：先停 bus 泵线程再收尾（避免线程还引用 HostCtx）
    if (g_bus_thr_on.load()) {
        g_bus_stop.store(true);
        if (g_bus_thread.joinable()) { g_bus_thread.join(); }
        g_bus_thr_on.store(false);
        g_bus_worker_on.store(false);
    }
    std::printf("[host] graceful shutdown: producer notified, wait 300ms (exit_code=%d)\n", exit_code);
    std::fflush(stdout);
    Sleep(300);
    host_shutdown(h, p);
    return exit_code;
}

// ============================================================================
//  ★ 2026-12-23（FG 态开关 consumer 架构）：supervisor
//   · game 源默认由父进程守护（MGPU_FG_SUPERVISE=0 关闭；子进程带 MGPU_FG_SUPERVISED=1）；
//   · 子进程：游戏脱离 FG 态（fg_enabled=0 / 久无真帧）→ exit 43；切档重排 → exit 42；
//   · 父进程：42 立即重启；43 等 DfSync.fg_enabled 回到 1（或未知/无 producer）再拉起
//     一个全新子进程；其它退出码原样返回；
//   · 不引入共享状态/复位：每次都是干净进程（彻底避开菜单/切档的 reset 类问题）。
// ============================================================================
namespace {
volatile LONG g_sup_stop = 0;
HANDLE        g_sup_child = nullptr;
// ★ 2026-12-24（P1-11）：先置 stop event 让 worker 走 host_shutdown；超时才 fallback 强杀。
void sup_stop_child(HANDLE h, DWORD pid, UINT fallback_code, DWORD wait_ms = 1500) {
    if (h == nullptr) { return; }
    if (mgpu::fg::fg_worker_stop_signal(static_cast<uint32_t>(pid))) {
        if (WaitForSingleObject(h, wait_ms) == WAIT_OBJECT_0) { return; }
    }
    TerminateProcess(h, fallback_code);
    (void)WaitForSingleObject(h, 500);
}

BOOL WINAPI sup_ctrl_handler(DWORD type) {
    if (type == CTRL_C_EVENT || type == CTRL_BREAK_EVENT || type == CTRL_CLOSE_EVENT) {
        InterlockedExchange(&g_sup_stop, 1);
        HANDLE ch = g_sup_child;
        if (ch != nullptr) {
            const DWORD pid = GetProcessId(ch);
            (void)mgpu::fg::fg_worker_stop_signal(static_cast<uint32_t>(pid));
        }
        return TRUE;
    }
    return FALSE;
}
bool sup_deadline_passed() {
    const char* ld = std::getenv("MGPU_LOG_DIR");
    if (ld == nullptr || ld[0] == '\0') { return false; }
    const std::string path = std::string(ld) + "\\host_deadline.txt";
    std::ifstream f(path);
    long long dl = 0;
    if (!(f >> dl)) { return false; }
    return dl > 0 && static_cast<long long>(std::time(nullptr)) >= dl;
}
}  // namespace

// ★ 2026-12-25（84 §20）：事件总线版 ConsumerSupervisor（MGPU_FG_BUS=1）。
//   P 建链 → 本进程 join；worker 仍由本 exe 以 --worker 方式起（env 传 bus 身份）。
static int host_supervise_bus(const wchar_t* exe) {
    std::wstring link = L"Local\\mgpu_fg_ring_v2_default_ps";
    if (const char* lk = std::getenv("MGPU_FG_BUS_LINK")) {
        if (lk[0] != '\0') {
            wchar_t wb[256]{};
            MultiByteToWideChar(CP_UTF8, 0, lk, -1, wb, 256);
            link = wb;
        }
    }
    // ★ 2026-12-27（early supervisor / 常驻等待 producer）：
    //   MGPU_FG_SUP_PERSIST=1：S 可在游戏/生产者之前启动；连不上 P 时持续重试等待；P 退出
    //     （游戏关闭/重启）后关闭旧链回到等待，不退出；忽略 host_deadline.txt。
    //   MGPU_FG_SUP_EARLY=1（缺省跟随 PERSIST）：Connected/Idle 且无会话时预拉 spare
    //     （MGPU_FG_SPARE=1，不碰 DfSync/ring/capture），首个 EvSessionRequest 直接提升。
    const bool sup_persist_cfg = mgpu::env_flag_value(std::getenv("MGPU_FG_SUP_PERSIST"), false);
    // ★ 2026-12-27（producer autolaunch + process binding）：
    //   MGPU_FG_SUP_BOUND=1 + MGPU_FG_GAME_PID=<pid>：S 由游戏内 fakerFG 拉起并放进
    //   KILL_ON_JOB_CLOSE Job；S 同时监视 game pid（OpenProcess SYNCHRONIZE + Wait），
    //   游戏/P 退出 → 优雅停 worker 并自动退出（不再 persist 等待下一局）。
    const bool sup_bound = mgpu::env_flag_value(std::getenv("MGPU_FG_SUP_BOUND"), false);
    const bool sup_persist = sup_persist_cfg && !sup_bound;
    const bool sup_early = [&] {
        const char* e = std::getenv("MGPU_FG_SUP_EARLY");
        if (e != nullptr && e[0] != '\0') { return mgpu::env_flag_value(e, sup_persist || sup_bound); }
        return (sup_persist || sup_bound);
    }();
    uint32_t game_pid = 0u;
    if (const char* gp = std::getenv("MGPU_FG_GAME_PID"); gp != nullptr && gp[0] != '\0') {
        game_pid = static_cast<uint32_t>(std::strtoul(gp, nullptr, 10));
    }
    HANDLE game_h = nullptr;
    if (sup_bound && game_pid != 0u) {
        game_h = OpenProcess(SYNCHRONIZE, FALSE, static_cast<DWORD>(game_pid));
        if (game_h == nullptr) {
            std::printf("[supervisor] bound WARN OpenProcess(game_pid=%u) failed err=%lu (fallback P-link)\n",
                        game_pid, static_cast<unsigned long>(GetLastError()));
            std::fflush(stdout);
        }
    }
    auto game_alive = [&]() -> bool {
        if (game_h == nullptr) { return true; }
        return WaitForSingleObject(game_h, 0u) == WAIT_TIMEOUT;
    };
    uint32_t wait_p_ms = 15000u;
    {
        const char* wp = std::getenv("MGPU_FG_SUP_WAIT_P_MS");
        if (wp != nullptr && wp[0] != '\0') {
            const int v = std::atoi(wp);
            wait_p_ms = (v < 0) ? 0u : static_cast<uint32_t>(v);
        }
    }
    std::printf("[supervisor] bus mode (84 §20): link=%ls exe=%ls\n", link.c_str(), exe);
    std::printf("[supervisor] bus persist=%d early_spare=%d bound=%d game_pid=%u wait_p_ms=%u"
                " (MGPU_FG_SUP_PERSIST/EARLY/BOUND)\n",
                sup_persist ? 1 : 0, sup_early ? 1 : 0, sup_bound ? 1 : 0, game_pid, wait_p_ms);
    std::fflush(stdout);
    mgpu::fg::Supervisor sup;
    mgpu::fg::Supervisor::Config c;
    c.worker_exe = exe;
    c.worker_args = L"";        // bus 身份经 env（MGPU_FG_WORKER/BUS_WLINK/BUS_SID）传给 worker
    c.ping_ms = 250u;
    // ★ 2026-12-25：冷启动（D3D 初始化 + producer relayout）要 1~3s，默认 1.5s 会把首个会话判超时
    c.spawn_timeout_ms = 4000u;
    c.ready_timeout_ms = 8000u;
    c.end_ack_timeout_ms = 4000u;
    // ★ 2026-12-26（85 §14 / P3 warm standby）：默认开启 —— Idle 时 S 预拉一个已完成初始化的
    //   standby worker（sid=0），下个会话直接绑定（省掉 ≈1s 冷启动）。MGPU_FG_WARM_STANDBY=0 关闭。
    c.warm_standby = mgpu::env_flag_value(std::getenv("MGPU_FG_WARM_STANDBY"), true) ? 1u : 0u;
    c.early_spare = sup_early ? 1u : 0u;
    std::printf("[supervisor] bus warm_standby=%u (MGPU_FG_WARM_STANDBY)\n", c.warm_standby);
    // ★ 2026-12-26（85 §17 / 热备隔离）：活动会话期间维护一个热备 worker；同 sid 重拉时直接提升
    //   （standby reuse hot swap）。**默认开**：spare 由 MGPU_FG_SPARE=1 标记，ACTIVE 前只做
    //   window/device/chain/targets（隐藏窗口 + D3D + XeFG），不 attach producer（DfSync/plan/ring/
    //   颜色源/overlay 全部推迟到 ACTIVE 后）⇒ 无第二个 consumer 抢流/写 DfSync 的干扰；wait 期间
    //   t_end 顺延（segment 边界不退出）。MGPU_FG_HOT_STANDBY=0 关闭。
    c.hot_standby = mgpu::env_flag_value(std::getenv("MGPU_FG_HOT_STANDBY"), true) ? 1u : 0u;
    // ★ 2026-12-26（85 §18）：Active 稳定 N ms 后才预拉热备（默认 1500ms），避免会话刚开始就多一个
    //   worker 抢 GPU/D3D 初始化；MGPU_FG_HOT_STANDBY_DELAY_MS 可调。
    {
        const char* hd = std::getenv("MGPU_FG_HOT_STANDBY_DELAY_MS");
        const int hv = (hd != nullptr && hd[0] != '\0') ? std::atoi(hd) : 1500;
        c.hot_delay_ms = (hv < 0) ? 0u : static_cast<uint32_t>(hv);
    }
    std::printf("[supervisor] bus hot_standby=%u (MGPU_FG_HOT_STANDBY) delay=%ums\n",
                c.hot_standby, c.hot_delay_ms);
    std::fflush(stdout);
    int exit_rc = 0;
    for (;;) {                  // ★ persist：可跨游戏重启常驻；否则跑完一个 game 会话退出
        // P 可能还没建链（游戏未启动/未初始化 fakerFG）→ 持续重试 start（每 50ms）
        uint64_t wait_log_ms = 0ull;
        const uint64_t wait_p_t0 = static_cast<uint64_t>(GetTickCount64());
        for (;;) {
            if (InterlockedCompareExchange(&g_sup_stop, 0, 0) != 0) {
                if (game_h != nullptr) { CloseHandle(game_h); game_h = nullptr; }
                return 130;
            }
            if (!sup_persist && !sup_bound && sup_deadline_passed()) {
                std::printf("[supervisor] deadline passed -> exit 0\n");
                std::fflush(stdout);
                if (game_h != nullptr) { CloseHandle(game_h); game_h = nullptr; }
                return 0;
            }
            if (sup_bound && !game_alive()) {
                std::printf("[supervisor] bound: game process exited before producer link -> exit 0\n");
                std::fflush(stdout);
                if (game_h != nullptr) { CloseHandle(game_h); game_h = nullptr; }
                return 0;
            }
            if (sup_bound && wait_p_ms != 0u) {
                const uint64_t el = static_cast<uint64_t>(GetTickCount64()) - wait_p_t0;
                if (el >= static_cast<uint64_t>(wait_p_ms)) {
                    std::printf("[supervisor] bound: producer link not found within %ums -> exit 1\n",
                                wait_p_ms);
                    std::fflush(stdout);
                    if (game_h != nullptr) { CloseHandle(game_h); game_h = nullptr; }
                    return 1;
                }
            }
            if (sup.start(link.c_str(), c)) { break; }
            const uint64_t noww = static_cast<uint64_t>(GetTickCount64());
            if (noww - wait_log_ms >= 2000ull) {
                wait_log_ms = noww;
                std::printf("[supervisor] bus: waiting for producer supervisor link ...\n");
                std::fflush(stdout);
            }
            Sleep(50);
        }
        bool p_gone = false;
        bool game_gone = false;
        static const bool sup_trace = mgpu::env_flag_value(std::getenv("MGPU_FG_SUP_TRACE"), false);
        uint64_t tr_last_ms = 0ull;
        for (;;) {
            if (InterlockedCompareExchange(&g_sup_stop, 0, 0) != 0) {
                sup.shutdown();
                if (game_h != nullptr) { CloseHandle(game_h); game_h = nullptr; }
                return 130;
            }
            if (!sup_persist && !sup_bound && sup_deadline_passed()) {
                std::printf("[supervisor] deadline passed -> exit 0\n");
                std::fflush(stdout);
                sup.shutdown();
                if (game_h != nullptr) { CloseHandle(game_h); game_h = nullptr; }
                return 0;
            }
            sup.tick(5u);
            if (sup_trace) {
                const uint64_t trn = static_cast<uint64_t>(GetTickCount64());
                if (trn - tr_last_ms >= 1000ull) {
                    tr_last_ms = trn;
                    std::printf("[supervisor] trace st=%s sid=%u wpid=%u w_alive=%d sb_pid=%u sb_alive=%d"
                                " p_live=%u rx_ctrl=%llu rx_info=%llu acc=%u spawn=%u sb_spawn=%u\n",
                                mgpu::fg::Supervisor::state_name(sup.state()), sup.sid(),
                                sup.worker_pid(), sup.worker_alive() ? 1 : 0,
                                sup.spare_pid(), sup.worker_alive_spare() ? 1 : 0,
                                sup.p_peer().peer_liveness(),
                                (unsigned long long)sup.p_peer().stats().rx_ctrl,
                                (unsigned long long)sup.p_peer().stats().rx_info,
                                sup.counters().accept, sup.counters().worker_spawn,
                                sup.counters().standby_spawn);
                    std::fflush(stdout);
                }
            }
            if (sup_bound && !game_alive()) { game_gone = true; break; }
            if (!sup.p_peer().running()) { p_gone = true; break; }
            if (sup.p_peer().peer_liveness() == 3u) { p_gone = true; break; }
        }
        if (game_gone) {
            // ★ bound：游戏进程退出 → 优雅停 worker/关闭 peer（释放 ring 名）→ 退出
            std::printf("[supervisor] bus: game process exited -> graceful shutdown/exit 0\n");
            std::fflush(stdout);
            exit_rc = 0;
            break;
        }
        if (!p_gone) { break; }
        if (sup_bound) {
            std::printf("[supervisor] bus: producer exited -> bound exit 0\n");
            std::fflush(stdout);
            break;
        }
        if (!sup_persist) {
            std::printf("[supervisor] bus: producer exited -> exit 0\n");
            std::fflush(stdout);
            break;
        }
        // persist：P/游戏退出 → 关闭旧会话/worker/旧 peer ring（释放 ring 名，等新游戏重新建链），
        // 然后回到外层等待下一个 producer supervisor。若刚开始 join 到残留死链（Disconnected），
        // 同样释放并重试，避免误退。
        std::printf("[supervisor] bus: producer exited -> waiting for next producer supervisor\n");
        std::fflush(stdout);
        sup.shutdown();
        Sleep(200);
    }
    if (game_h != nullptr) { CloseHandle(game_h); game_h = nullptr; }
    const auto& k = sup.counters();
    std::printf("[supervisor] bus exit accept=%u reject=%u active=%u fault=%u end=%u endack=%u "
                "pause=%u resume=%u flush=%u resetsess=%u resetlay=%u spawn=%u wexit=%u "
                "sb_spawn=%u sb_reuse=%u\n",
                k.accept, k.reject, k.active, k.fault, k.end, k.end_ack,
                k.pause_fwd, k.resume_fwd, k.flush_fwd, k.reset_session, k.reset_layout,
                k.worker_spawn, k.worker_exit, k.standby_spawn, k.standby_reuse);
    std::fflush(stdout);
    sup.shutdown();
    return exit_rc;
}

int host_supervise_run(const HostRunDesc& desc) {
    static const bool sup_on = [] {
        if (mgpu::env_flag_value(std::getenv("MGPU_CAPTURE_ONLY"), false)) { return false; }
        const char* e = std::getenv("MGPU_FG_SUPERVISE");
        return !(e != nullptr && (mgpu::env_flag_equals(e, "0") ||
                                  mgpu::env_flag_equals(e, "off") ||
                                  mgpu::env_flag_equals(e, "false")));
    }();
    // worker：supervisor 拉起的子进程（MGPU_FG_WORKER=1 / MGPU_FG_WORKER_EPOCH=E）直接跑 host_run。
    if (std::getenv("MGPU_FG_WORKER") != nullptr || host_worker_epoch() != 0u ||
        std::getenv("MGPU_FG_SUPERVISED") != nullptr) {
        return host_run(desc);
    }
    if (!sup_on || !host_env_game_source()) { return host_run(desc); }
    // ★ 2026-12-24（P1-7）：ConsumerSupervisor 单实例（与 mgpu_console 互斥；worker 模式不会走到这里）
    if (!host_supervisor_lock_acquire()) {
        std::printf("[supervisor] another ConsumerSupervisor is active -> exit 2\n");
        std::fflush(stdout);
        return 2;
    }
    SetConsoleCtrlHandler(sup_ctrl_handler, TRUE);
    wchar_t exe[MAX_PATH]{};
    (void)GetModuleFileNameW(nullptr, exe, MAX_PATH);
    // ★ 2026-12-25（84 §20）：MGPU_FG_BUS=1 → 事件总线版 supervisor（P 建链/S join/worker env 交接）
    if (mgpu::shimini::cfg_flag("MGPU_FG_BUS", 0) != 0) { return host_supervise_bus(exe); }
    std::printf("[supervisor] on (FgLink epoch supervisor): exe=%ls\n", exe);
    std::fflush(stdout);
    // ---- 76：FgLink epoch 状态机 -------------------------------------------
    //   req_epoch = FgGovernor 请求激活的 epoch（游戏 FG on + 稳定后 ++）
    //   user_enabled = 用户开关（写者为 ConsumerSupervisor/UI；本进程充当 supervisor 时读）
    //   本进程：等 fg_on && user_enabled && req_epoch!=0 && req_epoch != served 时
    //           spawn worker（MGPU_FG_WORKER_EPOCH=E）；worker_ready+producer_ready 都到 E →
    //           写 active_epoch=E（producer 开始发布）；游戏回 1X / epoch 变化 → 停 worker。
    uint32_t served = 0u;
    bool     respawn = false;
    int      crash_n = 0;               // ★ 2026-12-24（P0-5）：worker 异常退出有界重试
    uint64_t child_started_ms = 0ull;
    for (;;) {
        if (InterlockedCompareExchange(&g_sup_stop, 0, 0) != 0) { return 130; }
        host_fg_link_reap_dead_governor();   // ★ 2026-12-24（P2）：清游戏崩溃残留
        if (sup_deadline_passed()) {
            std::printf("[supervisor] deadline passed -> exit 0\n");
            std::fflush(stdout);
            host_fg_link_clear_worker();
            host_fg_link_set_active_epoch(0u, 0u, mgpu::fg::kSupIdle);
            return 0;
        }
        // 76：FgGovernor 不在（旧 fakerFG/无游戏）→ 先等 10s，仍没有则退回旧 DfSync 门控。
        //   一旦见过 governor，它退出（游戏/harness 结束）后只等待新 governor（不退回旧路径）。
        static uint64_t s_no_gov_ms = 0ull;
        static bool s_seen_gov = false;
        static uint64_t s_gov_gone_ms = 0ull;
        mgpu::fg::FgLink* gL = mgpu::fg::fg_link_open();
        const bool gov = mgpu::fg::fg_link_valid(gL) && host_fg_link_governor_alive();
        if (gov) {
            s_seen_gov = true;
            s_gov_gone_ms = 0ull;
        } else if (s_seen_gov) {
            // ★ 2026-12-24（用户逻辑核对）：consumer supervisor 只在 producer supervisor（FgGovernor
            //   所在游戏进程）活着期间服务；它退出（游戏关闭/崩溃）→ 停 worker、清 FgLink、退出，
            //   不再无限等下一个 governor。500ms 去抖避免进程句柄短暂异常误退。
            const uint64_t nowg = static_cast<uint64_t>(GetTickCount64());
            if (s_gov_gone_ms == 0ull) { s_gov_gone_ms = nowg; }
            if (nowg - s_gov_gone_ms >= 500ull) {
                std::printf("[supervisor] producer supervisor exited (governor gone) -> exit 0\n");
                std::fflush(stdout);
                host_fg_link_clear_worker();
                host_fg_link_set_active_epoch(0u, 0u, mgpu::fg::kSupIdle);
                return 0;
            }
        }
        if (!host_fg_link_active() || !gov) {
            const uint64_t nowg = static_cast<uint64_t>(GetTickCount64());
            if (s_no_gov_ms == 0ull) { s_no_gov_ms = nowg; }
            if (s_seen_gov || (nowg - s_no_gov_ms < 10000ull)) { Sleep(10); continue; }
            s_no_gov_ms = 0ull;
        } else {
            s_no_gov_ms = 0ull;
        }
        // 旧/无 FgLink+FgGovernor：退回旧 DfSync 门控（兼容老 producer/fakerFG）
        if (!host_fg_link_active() || !gov) {
            while (host_fg_gate_state() == 0) {
                if (InterlockedCompareExchange(&g_sup_stop, 0, 0) != 0) { return 130; }
                if (sup_deadline_passed()) { return 0; }
                Sleep(15);
            }
            (void)_putenv_s("MGPU_FG_SUPERVISED", "1");
            (void)_putenv_s("MGPU_FG_WORKER", "");
            (void)_putenv_s("MGPU_FG_WORKER_EPOCH", "");
            std::wstring cmd = L"\""; cmd += exe; cmd += L"\"";
            STARTUPINFOW si{}; si.cb = sizeof(si);
            PROCESS_INFORMATION pi{};
            if (!CreateProcessW(exe, cmd.data(), nullptr, nullptr, TRUE, 0, nullptr, nullptr,
                                &si, &pi)) {
                return host_run(desc);
            }
            g_sup_child = pi.hProcess;
            child_started_ms = static_cast<uint64_t>(GetTickCount64());
            for (;;) {
                if (InterlockedCompareExchange(&g_sup_stop, 0, 0) != 0) {
                    sup_stop_child(pi.hProcess, pi.dwProcessId, 130, 800);
                    break;
                }
                if (sup_deadline_passed()) {
                    sup_stop_child(pi.hProcess, pi.dwProcessId, 130, 800);
                    break;
                }
                if (WaitForSingleObject(pi.hProcess, 50) == WAIT_OBJECT_0) { break; }
            }
            DWORD code = 0;
            (void)GetExitCodeProcess(pi.hProcess, &code);
            CloseHandle(pi.hThread); CloseHandle(pi.hProcess); g_sup_child = nullptr;
            if (code == 42u || code == 43u) { continue; }
            return static_cast<int>(code);
        }
        const uint32_t req = host_fg_link_req_epoch();
        const uint32_t game_ep = host_fg_link_game_epoch();
        const bool fg_on = host_fg_link_fg_on() && host_fg_link_user_enabled();
        const bool want = fg_on && req != 0u && req == game_ep && (req != served || respawn);
        if (!want) {
            // ★ 2026-12-24：等待原因观测（每 2s 一行；真机排障用）。
            static uint64_t s_wait_log_ms = 0ull;
            const uint64_t nowl = static_cast<uint64_t>(GetTickCount64());
            if (nowl - s_wait_log_ms >= 2000ull) {
                s_wait_log_ms = nowl;
                mgpu::fg::FgLink* wl = mgpu::fg::fg_link_open();
                const uint32_t hb = mgpu::fg::fg_link_tick_ms();
                std::printf("[supervisor] wait: link=%d gov=%d game_fg=%u game_ep=%u req=%u "
                            "user=%u served=%u active=%u game_pid=%u hb_age=%ums\n",
                            mgpu::fg::fg_link_valid(wl) ? 1 : 0, gov ? 1 : 0,
                            (wl != nullptr) ? wl->game_fg : 0u, game_ep, req,
                            (wl != nullptr) ? wl->user_enabled : 0u, served,
                            host_fg_link_active_epoch(),
                            (wl != nullptr) ? wl->game_pid : 0u,
                            (wl != nullptr) ? static_cast<unsigned>(hb - wl->game_hb_ms) : 0u);
                std::fflush(stdout);
            }
            host_fg_link_set_sup_state(fg_on ? mgpu::fg::kSupWaitFg : mgpu::fg::kSupIdle, 0u);
            if (!fg_on && host_fg_link_active_epoch() != 0u) {
                host_fg_link_set_active_epoch(0u, 0u, mgpu::fg::kSupIdle);
            }
            Sleep(10);
            continue;
        }
        respawn = false;
        const uint32_t e = req;
        host_fg_link_set_active_epoch(0u, 0u, mgpu::fg::kSupSpawning);
        (void)_putenv_s("MGPU_FG_WORKER", "1");
        (void)_putenv_s("MGPU_FG_WORKER_EPOCH", std::to_string(e).c_str());
        std::wstring cmd = L"\""; cmd += exe; cmd += L"\"";
        STARTUPINFOW si{}; si.cb = sizeof(si);
        PROCESS_INFORMATION pi{};
        if (!CreateProcessW(exe, cmd.data(), nullptr, nullptr, TRUE, 0, nullptr, nullptr,
                            &si, &pi)) {
            std::printf("[supervisor] CreateProcess failed err=%lu -> direct run\n", GetLastError());
            std::fflush(stdout);
            (void)_putenv_s("MGPU_FG_WORKER", "");
            (void)_putenv_s("MGPU_FG_WORKER_EPOCH", "");
            return host_run(desc);
        }
        const uint32_t wpid = static_cast<uint32_t>(pi.dwProcessId);
        g_sup_child = pi.hProcess;
        child_started_ms = static_cast<uint64_t>(GetTickCount64());
        std::printf("[supervisor] spawn worker epoch=%u pid=%u\n", e,
                    static_cast<unsigned long>(wpid));
        std::fflush(stdout);
        host_fg_link_set_sup_state(mgpu::fg::kSupSpawning, wpid);
        bool active_marked = false;
        uint64_t gone_since = 0ull;
        for (;;) {
            if (WaitForSingleObject(pi.hProcess, 10) == WAIT_OBJECT_0) { break; }
            if (InterlockedCompareExchange(&g_sup_stop, 0, 0) != 0) {
                sup_stop_child(pi.hProcess, wpid, 130, 800); break;
            }
            if (sup_deadline_passed()) { sup_stop_child(pi.hProcess, wpid, 130, 800); break; }
            const bool still = host_fg_link_fg_on() && host_fg_link_user_enabled() &&
                               host_fg_link_game_epoch() == e && host_fg_link_req_epoch() == e;
            if (!still) {
                const uint64_t now = static_cast<uint64_t>(GetTickCount64());
                if (gone_since == 0ull) { gone_since = now; }
                // 2026-12-25 (soft restart): engine FG toggles must not kill the worker -- give
                // the FG state a grace window (default 3000ms, MGPU_FG_STOP_GRACE_MS) before
                // tearing it down; if FG comes back with the same epoch the worker just resumes.
                static uint64_t s_stop_grace = []() -> uint64_t {
                    const char* e = std::getenv("MGPU_FG_STOP_GRACE_MS");
                    const int v = (e != nullptr && e[0] != '\0') ? std::atoi(e) : 3000;
                    return static_cast<uint64_t>(v < 0 ? 0 : v);
                }();
                if (now - gone_since >= s_stop_grace) {
                    mgpu::fg::FgLink* dl = mgpu::fg::fg_link_open();
                    const DWORD gpid = (dl != nullptr) ? dl->game_pid : 0u;
                    HANDLE ph = (gpid != 0u) ? OpenProcess(SYNCHRONIZE, FALSE, gpid) : nullptr;
                    const DWORD perr = (ph == nullptr) ? GetLastError() : 0u;
                    DWORD pw = 0xDEADu;
                    if (ph != nullptr) { pw = WaitForSingleObject(ph, 0); CloseHandle(ph); }
                    std::printf("[supervisor] stop worker epoch=%u: still=0 "
                                "(game_fg=%u user=%u game_ep=%u req=%u alive=%d pid=%lu "
                                "game_pid=%lu open_err=%lu wait=%lu hb=%u tick=%u)\n",
                                e, (dl != nullptr) ? dl->game_fg : 9u,
                                (dl != nullptr) ? dl->user_enabled : 9u,
                                (dl != nullptr) ? dl->game_epoch : 0u,
                                (dl != nullptr) ? dl->req_epoch : 0u,
                                host_fg_link_governor_alive() ? 1 : 0,
                                static_cast<unsigned long>(pi.dwProcessId),
                                static_cast<unsigned long>(gpid),
                                static_cast<unsigned long>(perr),
                                static_cast<unsigned long>(pw),
                                (dl != nullptr) ? dl->game_hb_ms : 0u,
                                static_cast<unsigned>(GetTickCount64() & 0xFFFFFFFFull));
                    std::fflush(stdout);
                    host_fg_link_set_active_epoch(0u, wpid, mgpu::fg::kSupStopping);
                    // ★ 2026-12-24（P1-11）：先 graceful stop（正常 host_shutdown），超时才强杀
                    sup_stop_child(pi.hProcess, wpid, 43, 1200);
                    break;
                }
            } else if (gone_since != 0ull) {
                gone_since = 0ull;
            }
            if (!active_marked) {
                mgpu::fg::FgLink* L = mgpu::fg::fg_link_open();
                if (mgpu::fg::fg_link_valid(L) && L->worker_ready_epoch == e &&
                    L->producer_ready_epoch == e && host_fg_link_epoch_stable(e)) {
                    // ★ 2026-12-24（P2 FgLink 双读）：标记 ACTIVE 前再次确认 req/game/fg/user 仍是 e
                    active_marked = true;
                    host_fg_link_set_active_epoch(e, wpid, mgpu::fg::kSupWorkerActive);
                    std::printf("[supervisor] epoch=%u ACTIVE (worker+producer ready)\n", e);
                    std::printf("[supervisor] cold epoch=%u spawn_to_active=%llums\n", e,
                                static_cast<unsigned long long>(
                                    static_cast<uint64_t>(GetTickCount64()) - child_started_ms));
                    std::fflush(stdout);
                }
            } else {
                host_fg_link_set_sup_state(mgpu::fg::kSupWorkerActive, wpid);
            }
        }
        DWORD code = 0;
        (void)GetExitCodeProcess(pi.hProcess, &code);
        CloseHandle(pi.hThread);
        CloseHandle(pi.hProcess);
        g_sup_child = nullptr;
        host_fg_link_clear_worker();   // 76：清 worker_epoch/ready/pid，producer 回兼容门控
        host_fg_link_set_active_epoch(0u, 0u, mgpu::fg::kSupIdle);
        if (InterlockedCompareExchange(&g_sup_stop, 0, 0) != 0) { return 130; }
        std::printf("[supervisor] worker epoch=%u exit rc=%lu\n", e,
                    static_cast<unsigned long>(code));
        std::fflush(stdout);
        if (code == 42u) {
            respawn = true;
            std::printf("[supervisor] rc=42 (layout change) -> respawn same epoch\n");
            std::fflush(stdout);
            continue;
        }
        if (code == 43u) {
            // ★ 2026-12-24（逻辑核对 P0）：43 也可能是 user_enabled=0 暂停导致（epoch 不变）。
            //   若这里保留 served=e，UI 重新 user_enabled=1 时 want 的 `req != served` 为假 →
            //   永不重拉。清 0 后：FG 仍 off（req=0/fg_on=0）不会拉；FG on / 用户恢复且 req==game_ep
            //   时会按同 epoch 或新 epoch 正常拉起。
            served = 0u;
            crash_n = 0;
            continue;
        }
        // ★ 2026-12-24（P0-5）：异常退出（非 0/42/43）有界重试（与 console 统一策略），不再直接退出。
        const uint64_t ran_ms = static_cast<uint64_t>(GetTickCount64()) - child_started_ms;
        if (ran_ms > 10000ull) { crash_n = 0; }   // 稳定运行过一段时间后清零重试计数
        if (code != 0u &&
            host_fg_link_fg_on() && host_fg_link_user_enabled() && crash_n < 5) {
            ++crash_n;
            const DWORD backoff = static_cast<DWORD>(150 * crash_n);
            std::printf("[supervisor] worker crashed rc=%lu (ran=%llums) -> retry %d/5 after %lums\n",
                        static_cast<unsigned long>(code),
                        static_cast<unsigned long long>(ran_ms), crash_n,
                        static_cast<unsigned long>(backoff));
            std::fflush(stdout);
            Sleep(backoff);
            served = 0u;
            respawn = true;
            continue;
        }
        return static_cast<int>(code);
    }
}

}  // namespace mgpu::host
