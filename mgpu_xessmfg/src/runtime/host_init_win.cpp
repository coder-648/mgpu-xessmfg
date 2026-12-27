// ============================================================================
//  mgpu_xessmfg / runtime / host_init_win.cpp
//
//  host_init_*：参数 → 窗口 → 设备 → 链 → 资源 → 输入 → 会话 → 覆盖窗 → 抓取。
//  与原 main 的 16 个内联小节逐行等价（只把跨段量搬进 HostInitParams/HostSetup）。
//  失败返回码保持原值（host_run 直接 `return rc`）。
// ============================================================================
#include "mgpu/runtime/host_ctx.h"
#include "mgpu/runtime/gpu_busy_dxgk.h"   // ★★ 2026-12-27 DXGK 每进程 GPU 忙时
#include <filesystem>
#include <fstream>
#include <ctime>
#include "mgpu/runtime/own_presenter_win.h"
#include "mgpu/fg/fr_codec_win.h"
#include "mgpu/transport/wgc_capture.h"   // FrameArrival（预热用）     // fr_detail::dred_enable()（异常感知）
#include "mgpu/transport/fg_link.h"        // ★ 2026-12-24（P0-3/P0-4）：session init 统一读 FgLink FG 态

namespace mgpu::host {

// ----------------------------------------------------------------------------
//  host_init_params —— env → 参数（与原 main 同序：DPI → 参数 → timeBeginPeriod）
// ----------------------------------------------------------------------------
int host_init_params(HostInitParams& p) {

    // ★ 必须在任何窗口/坐标 API 之前声明 DPI 感知：4K + 缩放下，未声明感知的进程
    //   会拿到"虚拟化"坐标 —— 全屏窗口尺寸、GetCursorPos、WindowFromPoint 全部对不上，
    //   表现为"点画面没反应、命中测试落到别的窗口"。用动态取符号，兼容旧 SDK。
    {
        using SetDpiCtxFn = BOOL (WINAPI*)(DPI_AWARENESS_CONTEXT);
        HMODULE u32 = GetModuleHandleW(L"user32.dll");
        if (u32 != nullptr) {
            auto fn = reinterpret_cast<SetDpiCtxFn>(
                reinterpret_cast<void*>(GetProcAddress(u32, "SetProcessDpiAwarenessContext")));
            if (fn != nullptr) { (void)fn(DPI_AWARENESS_CONTEXT_PER_MONITOR_AWARE_V2); }
        }
    }
    (void)setvbuf(stdout, nullptr, _IONBF, 0);

    // ------------------------------------------------------------ 参数 ----
    VrrConfig& vcfg = p.vcfg;      // 段内继续用原名（零行为变化）
    vcfg.c_max_hz = static_cast<double>(env_int("MGPU_VRR_MAX_HZ", 120));
    vcfg.c_min_hz = static_cast<double>(env_int("MGPU_VRR_MIN_HZ", 48));
    vcfg.kmin = 2u;
    vcfg.kmax = 6u;   // ★ 自动档放开到 k=6（kXefgCapacity=5 → interp≤5）
    p.force_off = mgpu::env_flag_value(std::getenv("MGPU_VRR_FORCE_OFF"), false);
    p.secs      = std::max(1, env_int("MGPU_VRR_SECS", 5));
    p.host_osd  = mgpu::env_flag_value(std::getenv("MGPU_HOST_OSD"), false);
    p.latency1  = mgpu::env_flag_value(std::getenv("MGPU_HOST_LATENCY"), false);
    // P2：把链交给 XeFG（自建链路线）。k 暂时固定 1（先验集成面）。
    p.want_fg   = mgpu::env_flag_value(std::getenv("MGPU_HOST_FG"), false);
    // ★ v4 V0（docs/rewrite/37 §3）：present 默认 **sync=1**（FLIP_DISCARD，tear-free），
    //   不再用 V2(tearing) 吸收"不在 vblank 上"的 present。
    //   `MGPU_VRR_PRESENT=auto` / `=0` 回退到策略判定（96e 行为，用于 A/B）。
    p.env_present = 1;
    if (const char* e = std::getenv("MGPU_VRR_PRESENT"); e != nullptr) {
        if (e[0] == 'a' || e[0] == 'A' || e[0] == '0' || e[0] == '\0') { p.env_present = 0; }
        else { p.env_present = std::atoi(e); }
    }
    const bool dbg_layer = mgpu::env_flag_value(std::getenv("MGPU_HOST_DEBUG_LAYER"), false);
    p.no_bar    = mgpu::env_flag_value(std::getenv("MGPU_HOST_NO_BAR"), false);
    p.trace_on  = mgpu::env_flag_value(std::getenv("MGPU_HOST_TRACE"), false);
    if (dbg_layer) { enable_debug_layer(); }

    // ---- v4 V0：三个"贴着面板翻转走"的机制默认摘掉（见 37 §1 表 2/3/5）----
    //   MGPU_V4_H_EQ_C=0         回退 H = C·(1-C/3600)（116Hz）
    //   MGPU_FLIP_ANCHOR=1       恢复"每批锚到 SyncRefreshCount"
    //   MGPU_VRR_POLICY_DRIVE=1  恢复 VrrPolicy 驱动模式切换
    p.v4_h_eq_c   = mgpu::env_flag_value(std::getenv("MGPU_V4_H_EQ_C"), true);
    p.flip_anchor = mgpu::env_flag_value(std::getenv("MGPU_FLIP_ANCHOR"), false);
    p.vrr_drive   = mgpu::env_flag_value(std::getenv("MGPU_VRR_POLICY_DRIVE"), false);

    // P1：帧来源。test = P0 的合成测试图（默认）；game = 抓游戏窗口 1:1 直通。
    const char* src_env = std::getenv("MGPU_HOST_SOURCE");
    p.want_game = (src_env != nullptr) && src_env[0] != '\0' &&
                  (mgpu::env_flag_equals(src_env, "game") ||
                   mgpu::env_flag_equals(src_env, "passthrough"));
    if (const char* ge = std::getenv("MGPU_GAME_EXE"); ge != nullptr && ge[0] != '\0') {
        size_t i = 0;
        for (; ge[i] != '\0' && i + 1u < 128u; ++i) {
            p.game_exe_buf[i] = static_cast<wchar_t>(static_cast<unsigned char>(ge[i]));
        }
        p.game_exe_buf[i] = L'\0';
        p.game_exe_custom = true;
    }
    // ★ 2026-12-27（early supervisor）：MGPU_FG_SUP_PERSIST=1 或 MGPU_HOST_SECS<=0 → 不限时
    //   （常驻等待/长时间游戏会话；不写 host_deadline.txt，避免启动/菜单期间被 deadline 踢掉）。
    const bool sup_persist_env = mgpu::env_flag_value(std::getenv("MGPU_FG_SUP_PERSIST"), false) ||
                                 mgpu::env_flag_value(std::getenv("MGPU_FG_SUP_BOUND"), false);
    const int secs_raw = env_int("MGPU_HOST_SECS", 30);
    if (sup_persist_env || secs_raw <= 0) {
        p.game_secs = 86400 * 365;
        std::printf("[host] deadline: unlimited (persist=%d secs_raw=%d)\n",
                    sup_persist_env ? 1 : 0, secs_raw);
        std::fflush(stdout);
    } else {
        p.game_secs = std::max(3, secs_raw);
    }
    // 2026-12-20 (switch-triggered consumer restart): keep the absolute deadline across restarts.
    //   MGPU_LOG_DIR/host_deadline.txt = epoch seconds (first host writes now+game_secs;
    //   restarted host uses remaining = deadline - now; stale file -> fresh deadline).
    if (!sup_persist_env && secs_raw > 0) {
        if (const char* ld_ = std::getenv("MGPU_LOG_DIR"); ld_ != nullptr && ld_[0] != 0) {
            const std::filesystem::path pth = std::filesystem::path(ld_) / "host_deadline.txt";
            const long long now_ = static_cast<long long>(std::time(nullptr));
            long long dl_ = 0;
            { std::ifstream f_(pth); if (f_.good()) { f_ >> dl_; } }
            if (dl_ > now_ + 2) {
                long long rem_ = dl_ - now_;
                if (rem_ < 3) rem_ = 3;
                p.game_secs = static_cast<int>(rem_);
                std::printf("[host] restart deadline: remaining %llds (deadline %lld)\n", rem_, dl_);
            } else {
                dl_ = now_ + p.game_secs;
                std::ofstream f_(pth); f_ << dl_ << "\n";
                std::printf("[host] deadline set: now+%ds (epoch %lld)\n", p.game_secs, dl_);
            }
            std::fflush(stdout);
        }
    }
    p.nrates = parse_rates(p.rates);

    {
        const char* jv = std::getenv("MGPU_HOST_JSONL");
        const char* ld_ = std::getenv("MGPU_LOG_DIR");
        std::string path = "host_metrics.jsonl";
        if (ld_ != nullptr && ld_[0] != 0) {
            path = std::string(ld_) + "\\host_metrics.jsonl";   // ★ 2026-12-21 统一落到 log dir
        }
        bool on = true;
        if (jv != nullptr) {
            if (!mgpu::env_flag_value(jv, true)) { on = false; }
            else if (std::strcmp(jv, "1") != 0) { path = jv; }
        }
        if (on) { p.jf = std::fopen(path.c_str(), "a"); }
        if (p.jf != nullptr) { std::printf("[host] jsonl -> %s\n", path.c_str()); }
    }

    std::printf("[host] P0 vrr host: vrr=[%.0f,%.0f] rates=", vcfg.c_min_hz, vcfg.c_max_hz);
    for (int i = 0; i < p.nrates; ++i) { std::printf("%d ", p.rates[i]); }
    std::printf("secs=%d force_off=%d present=%s latency1=%d osd=%d\n", p.secs,
                p.force_off ? 1 : 0,
                (p.env_present == 1) ? "V1" : ((p.env_present == 2) ? "V2" : "auto"),
                p.latency1 ? 1 : 0, p.host_osd ? 1 : 0);
    std::printf("[host] v4: H=C=%d flip_anchor=%d vrr_drive=%d (env 可回退，见 37 §3)\n",
                p.v4_h_eq_c ? 1 : 0, p.flip_anchor ? 1 : 0, p.vrr_drive ? 1 : 0);

    (void)timeBeginPeriod(1);
    SetProcessDpiAwarenessContext(DPI_AWARENESS_CONTEXT_PER_MONITOR_AWARE_V2);

    return 0;
}

// host_init_window —— 显示器 + 隐藏窗口（先隐藏：CreateSwapChainForHwnd 拒绝已映射窗）
int host_init_window(HostCtx& h, HostInitParams& p, HostSetup& s) {
    // -------------------------------------------------------- 窗口/显示器 ----
    s.mi.cbSize = sizeof(s.mi);
    if (!GetMonitorInfoW(MonitorFromPoint(POINT{ 0, 0 }, MONITOR_DEFAULTTOPRIMARY), &s.mi)) {
        std::printf("[host] GetMonitorInfo failed\n");
        return 1;
    }
    s.mw = s.mi.rcMonitor.right - s.mi.rcMonitor.left;
    s.mh = s.mi.rcMonitor.bottom - s.mi.rcMonitor.top;

    WNDCLASSW wc{};
    wc.lpfnWndProc = WndProc;
    wc.hInstance = GetModuleHandleW(nullptr);
    wc.lpszClassName = L"mgpu_vrr_host";
    wc.hCursor = LoadCursorW(nullptr, MAKEINTRESOURCEW(32512));
    RegisterClassW(&wc);

    h.W = static_cast<uint32_t>(s.mw);
    h.H = static_cast<uint32_t>(s.mh);
    // 先建**隐藏**窗口：CreateSwapChainForHwnd 拒绝已映射/TOPMOST 的窗口（27 的教训）。
    //   ★ P2 例外：XeFG 的 InitFromSwapChain 在这个窗口形态上返回 -17
    //   (ERROR_HRESULT_FAILURE)。v3 用的是"普通带框窗口 + ToolWindow，事后改成全屏
    //   popup"，这里在 FG 模式下照抄它（MGPU_HOST_WIN_STYLE=normal|popup 可覆盖）。
    // ★★ 2026-12-13（**复现台并排布局**）：窗口矩形可覆盖（默认=全屏，真机不需要）。
    //   为什么需要：WGC 抓"普通窗口"时，源窗口被我们的 TOPMOST 覆盖层完全遮挡
    //   ⇒ DWM 停止合成 ⇒ WGC 停帧（同时源窗口自己的 Present 也会被阻塞）。
    //   复现台把两个窗口**并排**摆开（互不遮挡）才能做视觉检查。
    //   `MGPU_HOST_WIN_X/Y/W/H`（物理像素，窗口可以比 swapchain 小，DXGI 会拉伸）。
    int win_x = static_cast<int>(s.mi.rcMonitor.left);
    int win_y = static_cast<int>(s.mi.rcMonitor.top);
    int win_w = static_cast<int>(s.mw);
    int win_h = static_cast<int>(s.mh);
    if (const char* e = std::getenv("MGPU_HOST_WIN_X")) { win_x = std::atoi(e); }
    if (const char* e = std::getenv("MGPU_HOST_WIN_Y")) { win_y = std::atoi(e); }
    if (const char* e = std::getenv("MGPU_HOST_WIN_W")) { win_w = std::atoi(e); }
    if (const char* e = std::getenv("MGPU_HOST_WIN_H")) { win_h = std::atoi(e); }
    if (win_w < 320) { win_w = 320; }
    if (win_h < 200) { win_h = 200; }
    if (win_w != static_cast<int>(s.mw) || win_h != static_cast<int>(s.mh) ||
        win_x != static_cast<int>(s.mi.rcMonitor.left) ||
        win_y != static_cast<int>(s.mi.rcMonitor.top)) {
        std::printf("[host] window rect override: %dx%d at (%d,%d)\n", win_w, win_h, win_x, win_y);
        std::fflush(stdout);
    }
    const char* ws_env = std::getenv("MGPU_HOST_WIN_STYLE");
    const bool normal_win = (ws_env != nullptr && mgpu::env_flag_equals(ws_env, "normal")) ||
                            (ws_env == nullptr && p.want_fg);
    if (normal_win) {
        RECT wr{ 0, 0, static_cast<LONG>(win_w), static_cast<LONG>(win_h) };
        AdjustWindowRect(&wr, WS_OVERLAPPEDWINDOW, FALSE);
        // ★ 2026-12-25（PBZ 启动死循环根因）：隐藏窗创建时带 NOACTIVATE，且下面 SetWindowPos 必须带
        //   SWP_NOACTIVATE —— 缺它时 Windows 会把隐藏窗激活成前台窗（进程名 mgpu_vrr_host）→
        //   游戏失活 → UE slDLSSGSetOptions(eOff) → FgGovernor game_fg=0 → supervisor 杀 worker →
        //   下一个 worker 再次激活 → 无限重启（focus log 的 was=mgpu_vrr_host）。
        h.win = CreateWindowExW(WS_EX_TOOLWINDOW | WS_EX_NOACTIVATE, L"mgpu_vrr_host", L"mgpu vrr host",
                                WS_OVERLAPPEDWINDOW, win_x, win_y,
                                wr.right - wr.left, wr.bottom - wr.top,
                                nullptr, nullptr, wc.hInstance, nullptr);
        if (h.win != nullptr) {
            RECT cr{};
            GetClientRect(h.win, &cr);
            const LONG dw = static_cast<LONG>(win_w) - (cr.right - cr.left);
            const LONG dh = static_cast<LONG>(win_h) - (cr.bottom - cr.top);
            if (dw != 0 || dh != 0) {
                SetWindowPos(h.win, nullptr, 0, 0, (wr.right - wr.left) + dw,
                             (wr.bottom - wr.top) + dh,
                             SWP_NOZORDER | SWP_NOMOVE | SWP_NOACTIVATE);
            }
        }
    } else {
        h.win = CreateWindowExW(0, L"mgpu_vrr_host", L"mgpu vrr host", WS_POPUP,
                                win_x, win_y, win_w, win_h,
                                nullptr, nullptr, wc.hInstance, nullptr);
    }
    if (h.win == nullptr) {
        std::printf("[host] CreateWindow failed %lu\n", GetLastError());
        return 1;
    }
    std::printf("[host] window %dx%d at (%ld,%ld)\n", s.mw, s.mh,
                static_cast<long>(s.mi.rcMonitor.left), static_cast<long>(s.mi.rcMonitor.top));

    return 0;
}

// host_init_device —— DXGI 工厂/适配器 + D3D12 设备/队列/fence + D3D11
int host_init_device(HostCtx& h, HostInitParams& p, HostSetup& s) {
    // -------------------------------------------------------- 设备/队列 ----
    if (FAILED(CreateDXGIFactory2(0, IID_PPV_ARGS(&s.factory)))) {
        std::printf("[host] CreateDXGIFactory2 failed\n");
        return 3;
    }
    // ★ 2026-12-14：MGPU_ADAPTER=<n> 显式指定消费端适配器（默认仍是第一个接桌面的）。
    if (const char* ea = std::getenv("MGPU_ADAPTER"); ea != nullptr && ea[0] != '\0') {
        const int want = std::atoi(ea);
        if (want >= 0) {
            ComPtr<IDXGIAdapter1> a;
            if (SUCCEEDED(s.factory->EnumAdapters1(static_cast<UINT>(want), &a)) && a != nullptr) {
                s.pick = a;
                ComPtr<IDXGIOutput> o;
                if (SUCCEEDED(a->EnumOutputs(0, &o)) && o != nullptr) { s.out = o; }
            }
        }
    }
    for (UINT i = 0; !s.pick && i < 64u; ++i) {
        ComPtr<IDXGIAdapter1> a;
        if (s.factory->EnumAdapters1(i, &a) == DXGI_ERROR_NOT_FOUND) { break; }
        ComPtr<IDXGIOutput> o;
        if (SUCCEEDED(a->EnumOutputs(0, &o)) && o != nullptr) {
            DXGI_OUTPUT_DESC od{};
            if (SUCCEEDED(o->GetDesc(&od)) && od.AttachedToDesktop) {
                s.pick = a; s.out = o; break;
            }
        }
    }
    if (!s.pick) {
        std::printf("[host] no display adapter\n");
        return 2;
    }
    {
        DXGI_ADAPTER_DESC1 ad{};
        s.pick->GetDesc1(&ad);
        DXGI_OUTPUT_DESC od{};
        if (s.out != nullptr) { s.out->GetDesc(&od); }
        std::printf("[host] adapter vendor=0x%04X device=0x%04X luid=%08lX:%08lX '%ls'\n",
                    ad.VendorId, ad.DeviceId,
                    static_cast<unsigned long>(ad.AdapterLuid.HighPart),
                    static_cast<unsigned long>(ad.AdapterLuid.LowPart), ad.Description);
        std::printf("[host] monitor '%ls' attached=%d\n", od.DeviceName,
                    od.AttachedToDesktop ? 1 : 0);
    }
    // ---- D3D12 调试层（MGPU_D3D_DEBUG=1）：把校验消息镜像到 stdout ----
    //   现场定位 INVALID_CALL 用；发布路径默认关（会显著变慢）。
    if (mgpu::env_flag_value(std::getenv("MGPU_D3D_DEBUG"), false)) {
        Microsoft::WRL::ComPtr<ID3D12Debug> dbg;
        if (SUCCEEDED(D3D12GetDebugInterface(IID_PPV_ARGS(&dbg))) && dbg) {
            dbg->EnableDebugLayer();
            Microsoft::WRL::ComPtr<ID3D12Debug1> dbg1;
            if (SUCCEEDED(dbg.As(&dbg1)) && dbg1) { dbg1->SetEnableSynchronizedCommandQueueValidation(TRUE); }
            std::printf("[host] D3D12 debug layer ON\n");
        }
    }
    // ★★ 2026-12-13（异常感知）：DRED 必须在创建设备前打开。
    //   设备被移除时驱动自己点名"哪条 list、第几个命令、页错误地址"。
    if (mgpu::env_flag_value(std::getenv("MGPU_DRED"), true)) {
        mgpu::fg::fr_detail::dred_enable();
    }
    if (FAILED(D3D12CreateDevice(s.pick.Get(), D3D_FEATURE_LEVEL_12_0, IID_PPV_ARGS(&h.dev)))) {
        std::printf("[host] D3D12CreateDevice failed\n");
        return 3;
    }
    // ★★ 2026-12-27：DXGK 每进程 GPU 忙时（消费者自身成本；引擎无关）
    {
        if (mgpu::env_flag_value(std::getenv("MGPU_GPU_BUSY_DXGK"), true)) {
            const LUID l = h.dev->GetAdapterLuid();
            const bool ok = mgpu::gpu_busy::init(l);
            std::printf("[host] gpu busy (DXGK): %s\n", mgpu::gpu_busy::status());
            std::fflush(stdout);
            (void)ok;
        }
    }
    // GPU 分段计时（诊断；失败就静默停用）
    if (h.q_prep != nullptr && h.queue != nullptr) {
        if (h.gt_prep.init(h.dev.Get(), h.q_prep.Get()) &&
            h.gt_pres.init(h.dev.Get(), h.queue.Get())) {
            std::printf("[host] gpu timer ready (freq=%llu)\n",
                        static_cast<unsigned long long>(h.gt_prep.freq));
            std::fflush(stdout);
        } else {
            std::printf("[host] gpu timer unavailable\n");
            std::fflush(stdout);
        }
    }

    // 调试层的消息回调：直接打到 stdout（我们的采集日志就是 stdout）
    if (mgpu::env_flag_value(std::getenv("MGPU_D3D_DEBUG"), false)) {
        Microsoft::WRL::ComPtr<ID3D12InfoQueue1> iq1;
        if (SUCCEEDED(h.dev.As(&iq1)) && iq1) {
            DWORD cookie = 0;
            (void)iq1->RegisterMessageCallback(
                [](D3D12_MESSAGE_CATEGORY, D3D12_MESSAGE_SEVERITY sev,
                   D3D12_MESSAGE_ID id, LPCSTR desc, void*) {
                    std::printf("[d3d12] sev=%d id=%d %s\n", static_cast<int>(sev),
                                static_cast<int>(id), (desc != nullptr) ? desc : "");
                    std::fflush(stdout);
                },
                D3D12_MESSAGE_CALLBACK_FLAG_NONE, nullptr, &cookie);
        }
    }
    {
        D3D12_COMMAND_QUEUE_DESC qd{};
        qd.Type = D3D12_COMMAND_LIST_TYPE_DIRECT;
        qd.Priority = D3D12_COMMAND_QUEUE_PRIORITY_HIGH;   // 与 v3 的呈现队列一致
        if (FAILED(h.dev->CreateCommandQueue(&qd, IID_PPV_ARGS(&h.queue)))) {
            std::printf("[host] CreateCommandQueue failed\n");
            return 3;
        }
        if (FAILED(h.dev->CreateCommandAllocator(D3D12_COMMAND_LIST_TYPE_DIRECT,
                                                 IID_PPV_ARGS(&h.alloc))) ||
            FAILED(h.dev->CreateCommandList(0, D3D12_COMMAND_LIST_TYPE_DIRECT,
                                            h.alloc.Get(), nullptr, IID_PPV_ARGS(&h.list))) ||
            FAILED(h.dev->CreateFence(0, D3D12_FENCE_FLAG_NONE, IID_PPV_ARGS(&h.fence)))) {
            std::printf("[host] command infra failed\n");
            return 5;
        }
        h.ev = CreateEventW(nullptr, FALSE, FALSE, nullptr);
        // ★ 路线 A / S2：第二套 allocator/list（失败则自动回退单缓冲）
        h.prep_ahead = mgpu::env_flag_value(std::getenv("MGPU_PREP_AHEAD"), true);
        if (h.prep_ahead) {
            if (FAILED(h.dev->CreateCommandAllocator(D3D12_COMMAND_LIST_TYPE_DIRECT,
                                                     IID_PPV_ARGS(&h.alloc2))) ||
                FAILED(h.dev->CreateCommandList(0, D3D12_COMMAND_LIST_TYPE_DIRECT,
                                                h.alloc2.Get(), nullptr, IID_PPV_ARGS(&h.list2)))) {
                std::printf("[host] S2: second command slot failed -> single-allocator fallback\n");
                h.alloc2.Reset(); h.list2.Reset();
                h.prep_ahead = false;
            } else {
                (void)h.list2->Close();   // 与主 list 一致：创建后先关，等 Reset
                std::printf("[host] S2: double-buffered command slots ON (MGPU_PREP_AHEAD=0 to disable)\n");
            }
            std::fflush(stdout);
        }

        // ---- 双队列：prep（COMPUTE，干拷贝/convert/上采样）+ present（DIRECT）----
        D3D12_COMMAND_QUEUE_DESC qp{};
        qp.Type = D3D12_COMMAND_LIST_TYPE_COMPUTE;
        qp.Priority = D3D12_COMMAND_QUEUE_PRIORITY_HIGH;
        if (FAILED(h.dev->CreateCommandQueue(&qp, IID_PPV_ARGS(&h.q_prep))) ||
            FAILED(h.dev->CreateFence(0, D3D12_FENCE_FLAG_NONE, IID_PPV_ARGS(&h.prep_fence)))) {
            std::printf("[host] prep queue/fence failed\n");
            return 5;
        }
        // 2026-12-13: prep ring 2 -> 4（k=3 时 GPU 紧，双缓冲复用等待 8ms ⇒ 40×3 失稳）
        for (int i = 0; i < 4; ++i) {
            if (FAILED(h.dev->CreateCommandAllocator(D3D12_COMMAND_LIST_TYPE_COMPUTE,
                                                    IID_PPV_ARGS(&h.prep_alloc[i]))) ||
                FAILED(h.dev->CreateCommandList(0, D3D12_COMMAND_LIST_TYPE_COMPUTE,
                                                h.prep_alloc[i].Get(), nullptr,
                                                IID_PPV_ARGS(&h.prep_list[i])))) {
                std::printf("[host] prep list %d failed\n", i);
                return 5;
            }
            (void)h.prep_list[i]->Close();
        }
        // ★ 2026-12-22（Phase 2）：颜色 decode 独立队列（与 q_prep MV/DP decode 并行）。
        // ★ 2026-12-23：改成 DIRECT —— stream 颜色 raw lane 的 CopyTextureRegion 在
        //   COMPUTE list 上会被 D3D12 静默忽略（raw 全黑）；DIRECT 同时允许 compute decode
        //   （fr lane）与 CopyTextureRegion（raw lane）。
        {
            D3D12_COMMAND_QUEUE_DESC qc{};
            qc.Type = D3D12_COMMAND_LIST_TYPE_DIRECT;
            qc.Priority = D3D12_COMMAND_QUEUE_PRIORITY_HIGH;
            bool ok = SUCCEEDED(h.dev->CreateCommandQueue(&qc, IID_PPV_ARGS(&h.q_col))) &&
                      SUCCEEDED(h.dev->CreateFence(0, D3D12_FENCE_FLAG_NONE, IID_PPV_ARGS(&h.col_fence)));
            for (int i = 0; i < 4 && ok; ++i) {
                ok = SUCCEEDED(h.dev->CreateCommandAllocator(D3D12_COMMAND_LIST_TYPE_DIRECT,
                                                              IID_PPV_ARGS(&h.col_alloc[i]))) &&
                     SUCCEEDED(h.dev->CreateCommandList(0, D3D12_COMMAND_LIST_TYPE_DIRECT,
                                                        h.col_alloc[i].Get(), nullptr,
                                                        IID_PPV_ARGS(&h.col_list[i])));
                if (ok) { (void)h.col_list[i]->Close(); }
            }
            if (ok) {
                std::printf("[host] split decode ON: colour decode on q_col (parallel with MV/DP on q_prep)\n");
            } else {
                std::printf("[host] split decode FAILED -> colour stays on q_prep\n");
                h.q_col.Reset(); h.col_fence.Reset();
                for (int i = 0; i < 4; ++i) { h.col_alloc[i].Reset(); h.col_list[i].Reset(); }
            }
            std::fflush(stdout);
        }
    }
    // ---- L4：COPY 队列（sink→realTex / hud→hudTex 的纯拷贝，DMA 引擎）----
    //   与生产端的 g_dma_q 同一个理由：DIRECT 队列上的大拷贝会把 3D 引擎钉住；
    //   这里 2 张 4K 拷贝只有 ~0.6ms，但换到 COPY 引擎后 3D 队列可以立刻跑 XeFG 的 Execute。
    //   默认建好（只有 own 模式会用）；`MGPU_OWN_COPY_Q=0` 关掉（回退 direct + CPU 等待）。
    h.own_copy_q = mgpu::env_flag_value(std::getenv("MGPU_OWN_COPY_Q"), true);
    if (h.own_copy_q) {
        D3D12_COMMAND_QUEUE_DESC qc{};
        qc.Type = D3D12_COMMAND_LIST_TYPE_COPY;
        qc.Priority = D3D12_COMMAND_QUEUE_PRIORITY_HIGH;
        bool ok = SUCCEEDED(h.dev->CreateCommandQueue(&qc, IID_PPV_ARGS(&h.q_copy))) &&
                  SUCCEEDED(h.dev->CreateFence(0, D3D12_FENCE_FLAG_NONE,
                                               IID_PPV_ARGS(&h.copy_fence)));
        for (int i = 0; ok && i < 4; ++i) {
            ok = SUCCEEDED(h.dev->CreateCommandAllocator(D3D12_COMMAND_LIST_TYPE_COPY,
                                                        IID_PPV_ARGS(&h.cp_alloc[i]))) &&
                 SUCCEEDED(h.dev->CreateCommandList(0, D3D12_COMMAND_LIST_TYPE_COPY,
                                                    h.cp_alloc[i].Get(), nullptr,
                                                    IID_PPV_ARGS(&h.cp_list[i]))) &&
                 SUCCEEDED(h.cp_list[i]->Close());
        }
        if (!ok) {
            std::printf("[host] COPY queue FAILED -> scratch copies stay on the 3D queue\n");
            h.q_copy.Reset(); h.copy_fence.Reset();
            for (int i = 0; i < 4; ++i) { h.cp_alloc[i].Reset(); h.cp_list[i].Reset(); }
            h.own_copy_q = false;
        } else {
            std::printf("[host] COPY queue ready (scratch copies on the DMA engine)\n");
        }
        std::fflush(stdout);
    }
    // D3D11（WGC 抓取 + 颜色桥）——v3 在**建链之前**就有它，这里也提前建好（FG 模式下
    // XeFG 的初始化依赖同一台机器上已存在的 D3D11 设备，实测缺它会 -17）。
    {
        const UINT flags11 = D3D11_CREATE_DEVICE_BGRA_SUPPORT;
        if (FAILED(D3D11CreateDevice(s.pick.Get(), D3D_DRIVER_TYPE_UNKNOWN, nullptr, flags11,
                                     nullptr, 0, D3D11_SDK_VERSION, &h.d11, nullptr,
                                     &h.d11ctx))) {
            std::printf("[host] D3D11CreateDevice failed\n");
            return 3;
        }
    }
    // lock_frame 的 --latency 1：必须在**建链之前**设（v3 同序；MGPU_HOST_LATENCY=0 可关）
    if (p.latency1) {
        ComPtr<IDXGIDevice1> dxgi_dev;
        if (SUCCEEDED(h.dev.As(&dxgi_dev)) && dxgi_dev != nullptr &&
            SUCCEEDED(dxgi_dev->SetMaximumFrameLatency(1u))) {
            std::printf("[host] SetMaximumFrameLatency(1)  (A/B only; default off)\n");
        }
    }

    return 0;
}

// host_init_chain —— 交换链 / 颜色模式 / XeFG 接管 / pacing 归属 / k 初值
int host_init_chain(HostCtx& h, HostInitParams& p, HostSetup& s) {
    // ---------------------------------------------------------- 交换链 ----
    // ---- 路线 A / M1：交换链路线 MGPU_HOST_CHAIN=desc|handover ------------------
    //   desc（默认）= **不自建链**：把 hwnd/factory/desc 交给 XeFG，
    //                pApplicationSwapChain=NULL，由 XeFG 按我们的 DXGI_SWAP_CHAIN_DESC1
    //                自建 native 链（上游 sdk_pacing 的 flip queue 就是按这条路设计的）。
    //   证据（2026-12-08 真机）：handover 路线下自建链 >4 buffers 直接 DEVICE_REMOVED
    //                （5/6/8 全挂，4 可用）→ flip queue 容量只有 3，5X/6X 整批被
    //                small_chain 拒。desc 路线才能把 native 链抬到 8（M2 的验收前提）。
    //   handover = 今天的路线（自建链 + 移交），保留作回退。
    const char* chain_env = std::getenv("MGPU_HOST_CHAIN");
    const bool chain_desc = !(chain_env != nullptr && (chain_env[0] == 'h' || chain_env[0] == 'H'));
    // ★ S2（2026-12-11）：`MGPU_PRESENT_OWNER=ours` ⇒ 链必须由**我们**建（不能交给 XeFG），
    //   且跳过 XeFG 的 init（它一 init 就会自建 proxy 链并接管呈现）。
    {
        const char* po = std::getenv("MGPU_PRESENT_OWNER");
        h.own_mode = (po != nullptr) && (po[0] == 'o' || po[0] == 'O');
        if (h.own_mode) {
            std::printf("[host] PRESENT_OWNER=ours -> 自建链 + 自持呈现（XeFG 只做插值）\n");
            std::fflush(stdout);
        }
    }
    const bool desc_chain = p.want_fg && chain_desc && !h.own_mode;   // 只有 FG 模式才把建链交给 XeFG
    const int bufs_hi = desc_chain ? 16 : 8;         // desc 路线放到 DXGI 上限 16
    h.bufs = static_cast<uint32_t>(
        std::clamp(env_int("MGPU_HOST_BUFFERS", desc_chain ? 8 : 3), 2, bufs_hi));
    std::printf("[host] chain route=%s bufs=%u (range 2..%d)\n",
                desc_chain ? "desc" : "handover", h.bufs, bufs_hi);
    {
        ComPtr<IDXGIFactory5> f5;
        if (SUCCEEDED(s.factory.As(&f5)) && f5 != nullptr) {
            BOOL ok = FALSE;
            if (SUCCEEDED(f5->CheckFeatureSupport(DXGI_FEATURE_PRESENT_ALLOW_TEARING, &ok,
                                                  sizeof(ok)))) {
                h.tearing_ok = (ok != FALSE);
            }
        }
    }
    s.scd.Width  = h.W;
    s.scd.Height = h.H;
    s.scd.Format = DXGI_FORMAT_R10G10B10A2_UNORM;   // 与 XeFG 链同格式（P2 可直接复用）
    s.scd.SampleDesc.Count = 1;
    s.scd.BufferUsage = DXGI_USAGE_RENDER_TARGET_OUTPUT;
    s.scd.BufferCount = h.bufs;
    s.scd.SwapEffect  = DXGI_SWAP_EFFECT_FLIP_DISCARD;
    s.scd.AlphaMode   = DXGI_ALPHA_MODE_IGNORE;
    s.scd.Scaling     = DXGI_SCALING_STRETCH;   // 显式给（0=未指定，某些库内部建代理链会挑）
    // §28.6：flag 必须在**创建时**带上，否则运行期想切 V2 只能重建链（丢 VRR 状态）。
    //   ★ P2 例外：XeFG 的 InitFromSwapChain 不接受带 ALLOW_TEARING 的链（实测 -17
    //   ERROR_HRESULT_FAILURE）。所以 FG 模式下默认不带它（V1 用 Present(1,0) 也不需要）。
    bool chain_tearing = h.tearing_ok;
    if (p.want_fg) { chain_tearing = false; }
    if (mgpu::env_flag_value(std::getenv("MGPU_HOST_TEARING_FLAG"), chain_tearing)) {
        s.scd.Flags |= DXGI_SWAP_CHAIN_FLAG_ALLOW_TEARING;
        chain_tearing = true;
    } else {
        chain_tearing = false;
    }
    std::printf("[host] chain ALLOW_TEARING flag = %d (adapter supports = %d)\n",
                chain_tearing ? 1 : 0, h.tearing_ok ? 1 : 0);
    // ★ P29 DPL meter：MGPU_HOST_WAITABLE=1 时给自建链带 FRAME_LATENCY_WAITABLE_OBJECT，
    //   backend 从 proxy 取 waitable 做每帧门控（批内 k 帧按真实显示周期摊开，VRR 跟随）。
    //   链没带 flag 时 GetFrameLatencyWaitableObject 返回 null → 门控自动关闭（A/B 安全）。
    if (mgpu::env_flag_value(std::getenv("MGPU_HOST_WAITABLE"), false)) {
        s.scd.Flags |= DXGI_SWAP_CHAIN_FLAG_FRAME_LATENCY_WAITABLE_OBJECT;
        std::printf("[host] chain FRAME_LATENCY_WAITABLE_OBJECT flag = 1 (P29 meter)\n");
    }
    h.tearing_ok = chain_tearing;   // 之后 Present 传 flag 必须与链一致（v3 的教训）
    if (desc_chain) {
        // desc 路线：链由 XeFG 建（下面的 InitFromSwapChainDesc），这里只报 desc 摘要。
        std::printf("[host] chain desc (XeFG builds it) bufs=%u %ux%u fmt=R10G10B10A2 "
                    "effect=%d flags=0x%X tearing=%d\n",
                    s.scd.BufferCount, s.scd.Width, s.scd.Height, static_cast<int>(s.scd.SwapEffect),
                    s.scd.Flags, h.tearing_ok ? 1 : 0);
    } else {
        const HRESULT hsc = s.factory->CreateSwapChainForHwnd(h.queue.Get(), h.win, &s.scd,
                                                            nullptr, nullptr, &h.swap);
        std::printf("[host] CreateSwapChainForHwnd hr=0x%08lX bufs=%u fmt=R10G10B10A2 tearing=%d\n",
                    static_cast<unsigned long>(hsc), h.bufs, h.tearing_ok ? 1 : 0);
        if (FAILED(hsc)) { return 4; }
        h.swap.As(&h.swap3);
    }

    // ---- ★ S2 门禁（2026-12-11）：`MGPU_PRESENT_OWNER=ours` 时先跑一次"自持呈现"自检 ----
    //   目的：在**消费者自己的 device/队列/尺寸**上确认
    //         Resolve(profile fg78) → (>2x 解锁) → CreateContext → Init → 一帧 Execute 全通。
    //   这一步**不改渲染路径**（接线在下一阶段），只回答"这台机器上这条链通不通"，
    //   并把 Execute 的记录耗时打出来（4K 实测 ~0.8ms，预算 8.33ms）。
    //   放在 FG init **之前**：库只允许一条 proxy 链，自检不能和它抢。
    {
        const char* po = std::getenv("MGPU_PRESENT_OWNER");
        const bool our_owner = (po != nullptr) && (po[0] == 'o' || po[0] == 'O');
        // ★ 2026-12-12 诊断：`MGPU_OWN_SELFTEST=0` 跳过自检 —— 验证"自检创建/销毁了一个
        //   上下文之后，真实上下文的 Execute 一直 -4"这个假设。
        static const bool want_selftest = [] {
            const char* e = std::getenv("MGPU_OWN_SELFTEST");
            return (e == nullptr) || (e[0] != '0');
        }();
        if (our_owner && want_selftest) {
            unsigned ok_k = 4u;
            if (const char* e = std::getenv("MGPU_PRESENT_OWNER_K")) {
                const int v = std::atoi(e);
                if (v >= 2 && v <= 6) { ok_k = static_cast<unsigned>(v); }
            }
            const mgpu::host::OwnPresenterSelftest st = mgpu::host::own_presenter_selftest(
                h.dev.Get(), h.queue.Get(), s.scd.Width, s.scd.Height, ok_k);
            std::printf("[own] selftest %s: resolved=%d unlocked=%d create=%d init=%d "
                        "exec=%d(%.2fms) interp=%u maxSupported=%u %s\n",
                        st.ok() ? "OK" : "FAIL", st.resolved ? 1 : 0, st.unlocked ? 1 : 0,
                        st.createResult, st.initResult, st.execResult, st.execMs, st.interp,
                        st.maxInterp, st.detail);
            std::fflush(stdout);
            if (!st.ok()) {
                std::printf("[own] 自持呈现不可用（见上），继续走 library 形态\n");
                std::fflush(stdout);
            }
        }
    }
    // ---- 颜色模式（v3 §27 同源）：按输出 HDR 自动，MGPU_V2_COLOUR_MODE=0/1/2 覆盖 ----
    {
        bool hdr = false;
        ComPtr<IDXGIOutput6> o6;
        if (s.out != nullptr && SUCCEEDED(s.out.As(&o6)) && o6 != nullptr) {
            DXGI_OUTPUT_DESC1 od1{};
            if (SUCCEEDED(o6->GetDesc1(&od1))) {
                hdr = (od1.ColorSpace == DXGI_COLOR_SPACE_RGB_FULL_G2084_NONE_P2020);
            }
        }
        h.colour_mode_force = hdr ? 1u : 2u;
        if (const char* e = std::getenv("MGPU_V2_COLOUR_MODE");
            e != nullptr && e[0] >= '0' && e[0] <= '2') {
            h.colour_mode_force = static_cast<uint32_t>(e[0] - '0');
        }
        h.colour.set_mode(h.colour_mode_force);
        std::printf("[host] colour mode=%u (%s)\n", h.colour_mode_force,
                    (h.colour_mode_force == 1u) ? "HDR10 PQ"
                    : ((h.colour_mode_force == 2u) ? "SDR sRGB" : "passthrough"));
    }

    // ---- 路线 A / M2：pacing env 必须在 fg.init() **之前**解析 -------------------
    //   上游 `sdk_pacing::Install` 用 fg78 profile 的 witness 字节匹配已加载镜像，
    //   而 witness#0 覆盖 0x1A5DE0..0x1A5DF2，正好包含我们 MFG 解锁补丁改写的
    //   0x1A5DE4 → **hook 必须在 unlock 之前装**。init() 内部按这个标志决定。
    const char* pm_env = std::getenv("MGPU_XEFG_PACING");
    bool pacing_self = false;
    if (pm_env != nullptr) {
        // ★ `self` = 显式要求"自研 takeover + 自研 gate" → pacing_mode 必须是 2，
        //   否则下面 `if (h.pacing_mode > 0 && ...)` 整块被跳过 → **一个 pacing 都不生效**
        //   （真机 2026-12-08 复现：`MGPU_XEFG_PACING=self` 打出 `-> off`、enable_pacing 一次没调）。
        if (std::strcmp(pm_env, "self") == 0) { pacing_self = true; h.pacing_mode = 2; }
        else if (std::strcmp(pm_env, "takeover") == 0) { h.pacing_mode = 2; }
        else if (std::strcmp(pm_env, "observe") == 0) { h.pacing_mode = 1; }
        else { h.pacing_mode = std::atoi(pm_env) != 0 ? 2 : 0; }
    }
    {
        // ★ flip meter 分模块（2026-12-08）：显式给了 `MGPU_FLIP_METER=auto|sw|os|drv` 就等价于
        //   "要 flip meter"，不必再单独设 `MGPU_FLIP_QUEUE=1`。
        //   注意 `os`（OptiScaler lane）与 `off` 都以 'o' 开头，必须按整串判定。
        bool meter_on = false;
        const char* fm = std::getenv("MGPU_FLIP_METER");
        if (fm != nullptr && fm[0] != '\0' && fm[0] != '0') {
            const bool off = (fm[0] == 'o' || fm[0] == 'O') &&
                             (fm[1] == '\0' || fm[1] == 'f' || fm[1] == 'F');
            if (!off) meter_on = true;
        }
        // ★★ 2026-12-11 真机修正：**显式 `MGPU_FLIP_QUEUE=0` 必须赢**。
        //   旧行为：先读 FLIP_QUEUE（=0 → false），再因 `FLIP_METER=sw`（非 off）
        //   把 `h.flip_queue` 强行改回 true ⇒ 装了 flip queue 的 **GPU 闸门**，
        //   与 flip meter 自己的 GPU gate（`MGPU_SW_CPU_PACE=0` → pace=gpu-gate）
        //   叠成**双门控**。实测（CP2077 4K/60s，k=4、bufs=12）：
        //     · 定版形态（meter pace=cpu，无 flip queue 闸门）present p50 32.3ms、rpp 1.03
        //     · 双门控 present p50 **53~57ms**、p95 65ms、rpp **1.6~1.7**、
        //       out_meas 17/s、acq 18/30（`FLIP_FIXED OVER_SUPPLY`）
        //   39 §17.2 的定版表本来就写着 `MGPU_FLIP_QUEUE=0`「无 GPU 侧闸门」，
        //   所以这里按"显式值优先"解析，只有**完全没设**时才用 meter 做等价推断。
        const char* fq_env = std::getenv("MGPU_FLIP_QUEUE");
        const bool fq_explicit = (fq_env != nullptr) && (fq_env[0] != '\0');
        h.flip_queue = (fq_env != nullptr) &&
                       (fq_env[0] == '1' || fq_env[0] == 't' || fq_env[0] == 'T');
        if (!fq_explicit && meter_on) { h.flip_queue = true; }
        // 链深：只要"有任何一个每帧闸门"就要抬（与装哪个闸门无关，见 host_ctx.h 注释）。
        h.deepen_chain = h.flip_queue || meter_on;
    }
    if (p.want_fg) { h.fg.pacing_want_upstream(h.flip_queue && !pacing_self); }
    // 低延迟 pacing 的"证明过的睡眠点"：上游只在最近 1 秒内见过 SleepBeforeInput(**true**)
    //   之后才敢把"每帧都有的那部分 hold"搬到睡眠点（否则 take 恒为 0，held 白留着 —— 真机
    //   2026-12-08 复现：held≈10.6ms、take=0、ineffective 递增）。
    //   我们的睡眠点语义上确实是"读取 producer（=输入）之前"的宿主等待点，所以这里允许
    //   用 MGPU_LATENCY_PROVEN=1 显式声明为 proven，做 A/B。
    h.latency_proven = mgpu::env_flag_value(std::getenv("MGPU_LATENCY_PROVEN"), false);
    std::printf("[host] latency proven=%d (MGPU_LATENCY_PROVEN)\n", h.latency_proven ? 1 : 0);
    std::printf("[host] pacing env: MGPU_XEFG_PACING=%s flip_queue=%d deepen=%d -> %s\n",
                (pm_env != nullptr) ? pm_env : "(unset)", h.flip_queue ? 1 : 0,
                h.deepen_chain ? 1 : 0,
                (h.flip_queue && !pacing_self)
                    ? "upstream sdk_pacing"
                    : ((h.pacing_mode > 0) ? "self (thunk takeover)" : "off"));

    // 路线 A / S1：宿主**可能用到**的最大 k（= 最多几张输出/批）→ 决定 native 链后缓冲数。
    //   与下面 `k_env` 的初始化同源（同一个 env、同一套 auto 判定）。
    //   buffers = clamp(2k+4, 8, 16)：链要能容纳"两批在飞"，否则上游的深度目标（毫秒量纲）
    //   会超过链预算（槽位量纲）→ 永久饱和 → present 被反压（真机 D1/D2）。
    const int  k_env_early  = env_int("MGPU_HOST_FG_K", -1);
    const bool k_auto_early = (k_env_early < 0 || k_env_early == 0);
    const int  k_max_chain  = k_auto_early ? 4 : std::max(2, k_env_early);
    std::printf("[host] chain k-max=%d (%s) -> native buffers %u..16\n",
                k_max_chain, k_auto_early ? "auto" : "fixed",
                static_cast<unsigned>(std::min(16, std::max(8, 2 * k_max_chain + 4))));

    // ---- P2 / 路线 A：把链交给 XeFG ---------------------------------------------
    //   两条路线的区别只在"谁 CreateSwapChainForHwnd"：
    //     · desc     ：我们只给 hwnd/factory/desc，XeFG 自建 native 链（pApplicationSwapChain=NULL）
    //     · handover ：我们先建 h.swap，再连同引用一起交出去（今天的路线）
    //   之后一律用**代理链**：GetBuffer / GetCurrentBackBufferIndex / Present 全走它。
    //   颜色空间也改到代理链上设（v3 同序：先 init 再 SetColorSpace1）。
    if (p.want_fg) {
        if (h.swap != nullptr) {
            DXGI_SWAP_CHAIN_DESC1 d1{};
            if (SUCCEEDED(h.swap->GetDesc1(&d1))) {
                std::printf("[host] chain desc: %ux%u fmt=%d bufs=%u effect=%d flags=0x%X"
                            " scaling=%d alpha=%d\n",
                            d1.Width, d1.Height, static_cast<int>(d1.Format), d1.BufferCount,
                            static_cast<int>(d1.SwapEffect), d1.Flags,
                            static_cast<int>(d1.Scaling), static_cast<int>(d1.AlphaMode));
            }
        } else {
            std::printf("[host] chain desc: not created by us (desc route, %ux%u bufs=%u)\n",
                        s.scd.Width, s.scd.Height, s.scd.BufferCount);
        }
        // 基线字段（retry 复用的不变部分）
        mgpu::fg::XessFgInitDesc base{};
        base.device = h.dev.Get();
        base.command_queue = h.queue.Get();
        base.max_interpolated = 0xFFFFFFFFu;        // USE_MAX_SUPPORTED
        base.depth_inverted = mgpu::env_flag_value(std::getenv("MGPU_DEPTH_INVERTED"), false);
        // 路线 A / S1：抬 native 链深的前提是"**有**任何每帧闸门"，而不是"用上游的 flip queue"。
        //   自研 gate 同样受 native 缓冲数限制（capacity = buffers-1，3 buffers 时 k≥3 直接被
        //   small_chain 拒）→ β（自研 gate）也必须走这条。只有 96/96b（完全没有闸门）
        //   保持原样：preferred_outputs=0 → 不建 scope、maxlat=1。
        // ★ 2026-12-11：这里改用 `deepen_chain`（= flip_queue || flip meter），
        //   否则"关掉 flip queue 闸门"会连带把链深退回 3，k=4 整批被 small_chain 拒。
        base.preferred_outputs = h.deepen_chain ? static_cast<uint32_t>(k_max_chain) : 0u;
        std::printf("[host] fg init: depth_inverted=%d max_interp=USE_MAX\n", (int)base.depth_inverted);
        // ★ P29：移交并 init。若链带 FRAME_LATENCY_WAITABLE_OBJECT 被 XeFG 拒（极少见：
        //   tearing 曾 -17，但 waitable 是良性 flag），自动去掉该 flag 重建链、重试一次；
        //   backend init 失败会 shutdown 并重新 LoadLibrary，故 re-init 干净。
        bool fg_inited = h.own_mode;   // ★ S2：ours 模式跳过 XeFG init（链与呈现都归我们）
        bool tried_waitable = (s.scd.Flags & DXGI_SWAP_CHAIN_FLAG_FRAME_LATENCY_WAITABLE_OBJECT) != 0;
        for (int attempt = 0; attempt < 2 && !fg_inited; ++attempt) {
            if (attempt == 1) {
                // 去掉 waitable flag 重试（延用 latency=1 仍有 meter，只是没有显式 waitable 门控）
                std::printf("[host] fg: retry WITHOUT waitable flag\n");
                s.scd.Flags &= ~DXGI_SWAP_CHAIN_FLAG_FRAME_LATENCY_WAITABLE_OBJECT;
                if (desc_chain) {
                    // desc 路线：链还没建，改 desc 再 init 一次即可（backend 失败已 shutdown）
                } else {
                    h.swap.Reset();
                    h.swap3.Reset();
                    if (FAILED(s.factory->CreateSwapChainForHwnd(h.queue.Get(), h.win, &s.scd,
                                                               nullptr, nullptr, &h.swap))) {
                        std::printf("[host] fg: recreate chain (no waitable) failed\n");
                        break;
                    }
                }
            }
            mgpu::fg::XessFgInitDesc fd = base;
            if (desc_chain) {
                // ★ 路线 A：XeFG 按 desc 自建 native 链。pApplicationSwapChain 必须 NULL。
                fd.application_swapchain = nullptr;
                fd.hwnd            = h.win;
                fd.factory         = s.factory.Get();
                fd.swapchain_desc  = &s.scd;
                fd.fullscreen_desc = nullptr;   // 与 handover 路线一致：无全屏 desc
                h.real_swap        = nullptr;   // 链不在我们手里（flip meter 探测回落到 proxy）
                std::printf("[host] fg: desc route — XeFG builds native chain (bufs=%u, attempt %d)\n",
                            s.scd.BufferCount, attempt);
            } else {
                fd.swapchain_desc = nullptr;    // ← 走 InitFromSwapChain（移交），不是 desc
                ComPtr<IDXGISwapChain4> sc4;
                h.swap3.Reset();                // 交出去之前别留第二份引用（v3 只有一份）
                h.real_swap = h.swap.Get();     // 裸指针记真实链(不加引用,不破坏 XeFG 独占)
                if (SUCCEEDED(h.swap.As(&sc4)) && sc4 != nullptr) {
                    h.swap.Reset();
                    fd.application_swapchain = sc4.Detach();
                    std::printf("[host] fg: hand over IDXGISwapChain4 ok (attempt %d)\n", attempt);
                } else {
                    fd.application_swapchain = h.swap.Detach();
                    std::printf("[host] fg: WARN hand over IDXGISwapChain1 (attempt %d)\n", attempt);
                }
            }
            fg_inited = h.fg.init(fd);
            if (!fg_inited) {
                std::printf("[host] fg.init failed (attempt %d, waitable_chain=%d)\n",
                            attempt, (int)tried_waitable);
            }
        }
        if (!fg_inited) {
            std::printf("[host] fg.init failed after retries (cannot continue)\n");
            return 7;
        }
        h.fg.set_allow_tearing(h.tearing_ok);
        IDXGISwapChain* proxy = nullptr;
        if (!h.own_mode) {
            proxy = h.fg.proxy_swapchain();
            if (proxy == nullptr) {
                std::printf("[host] fg: no proxy swapchain\n");
                h.fg.shutdown();
                return 7;
            }
            ComPtr<IDXGISwapChain1> p1;
            if (FAILED(proxy->QueryInterface(IID_PPV_ARGS(&p1))) || p1 == nullptr) {
                std::printf("[host] fg: proxy QI failed\n");
                h.fg.shutdown();
                return 7;
            }
            h.swap = p1;
            h.swap3.Reset();
            h.swap.As(&h.swap3);
        } else {
            // ours：h.swap / h.swap3 已经是我们**自建**的链（上面的 handover 分支），原地不动。
            std::printf("[host] fg: ours -> keep our own chain (proxy skipped)\n");
            std::fflush(stdout);
        }
        // ★ 路线 A / M1：native 链的**实际** buffers 才是容量事实来源 —— XeFG 可能改数量，
        //   也可能因为库/驱动策略忽略我们的 desc。RTV 堆、flip queue capacity、抖动缓冲时钟
        //   全都以它为准（M2 的 `flip_queue_config` 容量就直接来自这里）。
        {
            DXGI_SWAP_CHAIN_DESC1 pd{};
            if (h.swap != nullptr && SUCCEEDED(h.swap->GetDesc1(&pd)) && pd.BufferCount >= 2u) {
                if (pd.BufferCount != h.bufs) {
                    std::printf("[host] chain bufs: requested=%u -> proxy=%u\n",
                                h.bufs, pd.BufferCount);
                }
                h.bufs = pd.BufferCount;
                std::printf("[host] chain %s bufs=%u (capacity=%u)\n",
                            desc_chain ? "desc" : "handover", h.bufs, h.bufs - 1u);
            } else {
                std::printf("[host] chain desc: GetDesc1(proxy) failed, keep bufs=%u\n", h.bufs);
            }
            std::fflush(stdout);
        }
        // ★ XeFG 的 Present **强制要求 MV/Depth tag**（库日志："Missing resource of type
        //   XEFG_RES_MOTION_VECTOR"，返回 -4），所以"使能 FG + k=1"这条路不存在。
        //   k=1 时必须 set_enabled(false)：库只替我们持有代理链并 Present（v3 的 1X 同形）。
        // 三态：MGPU_HOST_FG_K>0 = 固定档（跳过 FSM）；未设/0 = 自动（1X->MEASURE->RUN）
        const int k_env = env_int("MGPU_HOST_FG_K", -1);
        h.k_auto = (k_env < 0 || k_env == 0);
        h.k_band_clamp = mgpu::env_flag_value(std::getenv("MGPU_HOST_K_BAND"), false);
        h.fg_k = h.k_auto ? 1 : std::max(2, k_env);
        h.fg_target_k = h.fg_k;
        (void)h.fg.set_interp(h.fg_k > 1 ? (h.fg_k - 1u) : 0u);
        (void)h.fg.set_enabled(h.fg_k > 1);
        // ★ FG 模式默认发布 pace（v3 同形）：生产端的 credit 闸门要靠 pace.k / refresh
        //   才能算出合适的 in_flight（实测不发布时 inflight=6 过松，发布后能稳定限速）。
        //   MGPU_HOST_PACE=0 可关掉做 A/B。
        h.pace_pub = mgpu::env_flag_value(std::getenv("MGPU_HOST_PACE"), true);
        if (h.k_auto) {
            mgpu::fg::ConsumerConfig cc{};
            cc.c_hz       = p.vcfg.c_max_hz;
            cc.refresh_hz = static_cast<uint32_t>(p.vcfg.c_max_hz);
            cc.kmin = 2u;
            cc.kmax = 6u;   // ★ 自动档放开到 k=6（原 4）
            h.ctl = mgpu::fg::ConsumerControl(cc);
        }
        h.fg_on = true;
        // ★ S2（2026-12-11）：ours 模式在这里建**自持 presenter**（内部 Execute + k 次按序 Present）。
        //   失败即整体退回 library 形态（own_mode=false），不影响其它一切。
        if (h.own_mode) {
            // ★★ 2026-12-15（动态 k）：OwnPresenter 支持 own_presenter_set_k()（create 按容量
            //   分配 outputs，运行时只改 k）。自动档保留 k_auto：先以 k=2 建（MEASURE 期），
            //   之后 stage_record_own 每批把 h.fg_k 下发 set_k；固定档用显式 k 或 OWNP_K。
            unsigned own_k = (h.fg_k > 1) ? static_cast<unsigned>(h.fg_k) : 4u;
            if (const char* e = std::getenv("MGPU_PRESENT_OWNER_K")) {
                const int v = std::atoi(e);
                if (v >= 2 && v <= 6) { own_k = static_cast<unsigned>(v); }
            }
            if (own_k < 2u) { own_k = 2u; }
            if (own_k > 6u) { own_k = 6u; }
            // ★ 2026-12-21（V8b）：ceiling 状态机默认 start_k=4；自动档直接把 own presenter
            //   初始 k 设为 4，避免"启动第一帧再 2→4 换档"造成一次启动漏 vblank。
            const bool ceil_on = [] {
                const char* e = std::getenv("MGPU_K_CEILING");
                return !(e != nullptr && e[0] == '0');   // ★ V22：默认开启
            }();
            const unsigned init_k = h.k_auto ? (ceil_on ? 4u : 2u) : own_k;
            if (!h.k_auto) {
                h.fg_k = static_cast<int>(own_k);
                h.fg_target_k = h.fg_k;
            }
            // ★ 2026-12-22（方案 A）：异步批环依赖 COPY 队列做 A 段（sink/hud→槽位）。
            //   COPY 队列不可用时必须在 create 之前关掉 MGPU_OWN_ASYNC（否则 async 环已建、
            //   legacy 路径却用空的 outs[2] → 越界）。own_async_on() 的缓存此时尚未初始化。
            {
                const char* ae = std::getenv("MGPU_OWN_ASYNC");
                if (ae != nullptr && ae[0] == '1' &&
                    !(h.own_copy_q && h.q_copy != nullptr && h.copy_fence != nullptr)) {
                    (void)_putenv_s("MGPU_OWN_ASYNC", "0");
                    std::printf("[own] ASYNC requested but COPY queue unavailable -> legacy path\n");
                    std::fflush(stdout);
                }
            }
            h.own_presenter = mgpu::host::own_presenter_create(h.dev.Get(), h.queue.Get(),
                                                               h.swap.Get(),
                                                               s.scd.Width, s.scd.Height, init_k);
            if (h.own_presenter == nullptr) {
                std::printf("[host] own presenter create FAILED -> fallback to library\n");
                h.own_mode = false;
            } else {
                h.fg_k = static_cast<int>(mgpu::host::own_presenter_k(
                    static_cast<const mgpu::host::OwnPresenter*>(h.own_presenter)));
                h.fg_target_k = h.fg_k;
                std::printf("[host] own presenter live: k=%d (init%s) bufs=%u %ux%u copy_q=%d\n",
                            h.fg_k, h.k_auto ? ", auto dynamic" : ", fixed",
                            h.bufs, s.scd.Width, s.scd.Height,
                            (h.own_copy_q && h.q_copy != nullptr) ? 1 : 0);
                // ★ L4：两张 scratch 全程 COMMON（拷贝在 COPY 队列上做，靠 fence 排序）
                mgpu::host::own_presenter_set_common_scratch(
                    static_cast<mgpu::host::OwnPresenter*>(h.own_presenter),
                    h.own_copy_q && h.q_copy != nullptr);
            }
            std::fflush(stdout);
        }
        std::printf("[host] fg: k=%d auto=%d pace_pub=%d\n", h.fg_k, h.k_auto ? 1 : 0,
                    h.pace_pub ? 1 : 0);
        std::printf("[host] fg: k=%d enabled=%d (k>=2 需要 MV/Depth tag，P2b)\n",
                    h.fg_k, (h.fg_k > 1) ? 1 : 0);
        if (mgpu::env_flag_value(std::getenv("MGPU_HOST_FG_LOG"), true)) {
            (void)h.fg.enable_log(1u);               // info：把库的判断依据打出来
        }
        std::printf("[host] fg ready (k=%d), proxy=%p\n", h.fg_k, static_cast<void*>(proxy));
        // ---- 路线 A / M2：pacing 归属（env 已在 fg.init() 之前解析，见上）------------
        //   MGPU_FLIP_QUEUE=1        → **上游** sdk_pacing：Install(native Present/Pace) +
        //                              Register(owner=我们的 handle) + SetFlipQueue(true)
        //   MGPU_XEFG_PACING=self    → 强制自研 thunk 补丁（回退，= M1 前的 96c）
        //   MGPU_XEFG_PACING=observe|takeover|1|2 → 自研路径（96/96b 的历史语义不变）
        //   两个都不设                → 不接管（只走 XeFG 自己的 pacing）
        // 速率分工不变：k 由三态 FSM、输入速率由 producer limiter；上游只摊批内。
        // 注意：h.pacing_mode / h.flip_queue / pacing_self 都已在上面的 hoist 段设好，
        //       这里**不要**再解析一遍（否则会覆盖 init 前用的值）。
        const bool want_upstream = h.flip_queue && !pacing_self;
        if (want_upstream && p.want_game) {
            const bool diag = mgpu::env_flag_value(std::getenv("MGPU_PACING_DIAG"), false);
            h.upstream_pacing = h.fg.enable_pacing_upstream(/*flip_queue=*/true, diag);
            if (h.upstream_pacing) {
                std::printf("[host] upstream pacing: live (flip queue on, gen=%llu, buffers=%u)\n",
                            static_cast<unsigned long long>(h.fg.pacing_generation()), h.bufs);
                // 路线 A / M4：cap 用实测刷新还是名义值（默认只观测，不改变行为）。
                h.cap_from_vsync = mgpu::env_flag_value(std::getenv("MGPU_CAP_FROM_VSYNC"), false);
                std::printf("[host] cap source: %s (nominal=%.1fHz)\n",
                            h.cap_from_vsync ? "measured vsync (opt-in)" : "nominal",
                            p.vcfg.c_max_hz);
            } else {
                std::printf("[host] upstream pacing: FAILED (%s) -> self fallback\n",
                            h.fg.upstream_pacing_error());
                if (h.pacing_mode == 0) { h.pacing_mode = 2; }   // 退回自研 takeover
            }
            std::fflush(stdout);
        }
        if (h.pacing_mode > 0 && p.want_game && !h.upstream_pacing) {
            // flip queue（自研回退版）：需要 takeover（present hook 生效才谈得上挂闸门）。
            if (h.flip_queue) {
                h.pacing_mode = 2;
                std::printf("[host] flip queue: requested on self path (takeover forced)\n");
            }
            const bool want_takeover = (h.pacing_mode >= 2);
            // 默认 schedule-only（只装 Present+Sched，把批内交回 provider 调度器）；
            // MGPU_XEFG_PACING_TS=1 才额外 hook timestamp 改写 deadline（与 frame_render_ms 双控，谨慎）。
            const bool ts_fix = mgpu::env_flag_value(std::getenv("MGPU_XEFG_PACING_TS"), false);
            const bool sched  = mgpu::env_flag_value(std::getenv("MGPU_XEFG_PACING_SCHED"), true);
            const bool meter  = mgpu::env_flag_value(std::getenv("MGPU_XEFG_PACING_METER"), false);
            h.pacing_meter = meter;
            h.fg.pacing_set_deadline_fix(ts_fix);
            h.fg.pacing_set_sched(sched && !meter);
            h.fg.pacing_set_meter(meter);
            // ★ 帧级 meter（正确做法）：Detour 每张输出帧对齐 QPC/flip vblank 网格，独立于 governor。
            //   buf 模式也走这里（帧级 meter 是入口），只是每帧的 release 改由抖动缓冲时钟给。
            const char* grid_env = std::getenv("MGPU_METER_GRID");
            const bool want_buf = (grid_env != nullptr) && (grid_env[0] == 'b' || grid_env[0] == 'B');
            const bool frame_meter = mgpu::env_flag_value(std::getenv("MGPU_FRAME_METER"), false) || want_buf;
            h.frame_meter = frame_meter;
            h.fg.pacing_set_frame_meter(frame_meter);
            h.buf_clock = want_buf;
            if (want_buf) {
                // 抖动缓冲时钟：buffered=0（默认，flip queue 形态）/ MGPU_BUF_BUFFERED=1（允许缓冲）
                const bool buffered = mgpu::env_flag_value(std::getenv("MGPU_BUF_BUFFERED"), false);
                const uint32_t nb = (h.bufs > 1u) ? h.bufs : 3u;
                h.fg.pacing_set_buffer_clock(true, nb, buffered);
                std::printf("[host] buf clock: on (buffers=%u buffered=%d, MGPU_METER_GRID=buf)\n",
                            nb, buffered ? 1 : 0);
            }
            std::printf("[host] P29 sched=%d ts=%d meter=%d frame_meter=%d buf_clock=%d\n",
                        (sched && !meter) ? 1 : 0, ts_fix ? 1 : 0, meter ? 1 : 0,
                        frame_meter ? 1 : 0, h.buf_clock ? 1 : 0);
            h.pacing_live = h.fg.enable_pacing(!want_takeover, 2u);
            if (h.pacing_live) {
                std::printf("[host] P29: pacing live mode=%u takeover=%d\n",
                            h.fg.pacing_mode(), want_takeover ? 1 : 0);
                if (h.flip_queue) {
                    // GPU 侧闸门：容量 = native 链 back buffers（8 才装得下 5X/6X 整批）。
                    h.fg.pacing_set_flip_queue(true, h.bufs);
                    std::printf("[host] flip queue: enabled (buffers=%u, maxlat=%s)\n",
                                h.bufs, (h.bufs > 1u) ? "buffers-1" : "1");
                }
                std::fflush(stdout);
            }
        }
    }
    if (h.swap3 != nullptr) {
        const DXGI_COLOR_SPACE_TYPE cs = (h.colour_mode_force == 1u)
            ? DXGI_COLOR_SPACE_RGB_FULL_G2084_NONE_P2020
            : DXGI_COLOR_SPACE_RGB_FULL_G22_NONE_P709;
        if (SUCCEEDED(h.swap3->SetColorSpace1(cs))) {
            std::printf("[host] swapchain colour space = %s\n",
                        (h.colour_mode_force == 1u) ? "RGB_FULL_G2084_NONE_P2020 (HDR10)"
                                                    : "RGB_FULL_G22_NONE_P709 (SDR)");
        } else {
            std::printf("[host] SetColorSpace1 FAILED\n");
        }
    }

    // ---- v4 V1（39 §2）：拿 waitable ----
    //   只在链创建时带了 FRAME_LATENCY_WAITABLE_OBJECT 才非空（MGPU_HOST_WAITABLE=1）。
    //   它只做"有可渲染后缓冲"的**批级**门；相位仍然来自 GetFrameStatistics。
    if (h.swap3 != nullptr) {
        h.vblank_waitable = h.swap3->GetFrameLatencyWaitableObject();
    }
    std::printf("[host] pacer: on=%d waitable=%p C=%.0fHz period=%.0fus\n",
                h.pacer_on ? 1 : 0, static_cast<void*>(h.vblank_waitable),
                h.panel_hz, 1e6 / ((h.panel_hz > 1.0) ? h.panel_hz : 120.0));
    std::fflush(stdout);

    return 0;
}

// host_init_targets —— RTV 堆 + 亮条上传纹理 + 首帧后缓冲进 PRESENT
int host_init_targets(HostCtx& h, HostInitParams& p, HostSetup& s) {
    (void)p;
    // ------------------------------------------------- RTV / 后缓冲 ----
    {
        D3D12_DESCRIPTOR_HEAP_DESC hd{};
        hd.Type = D3D12_DESCRIPTOR_HEAP_TYPE_RTV;
        hd.NumDescriptors = h.bufs;
        if (FAILED(h.dev->CreateDescriptorHeap(&hd, IID_PPV_ARGS(&h.rtv_heap)))) {
            std::printf("[host] CreateDescriptorHeap(RTV) failed\n");
            return 5;
        }
        h.rtv_size = h.dev->GetDescriptorHandleIncrementSize(D3D12_DESCRIPTOR_HEAP_TYPE_RTV);
        D3D12_CPU_DESCRIPTOR_HANDLE cpu = h.rtv_heap->GetCPUDescriptorHandleForHeapStart();
        for (uint32_t i = 0; i < h.bufs; ++i) {
            if (FAILED(h.swap->GetBuffer(i, IID_PPV_ARGS(&h.backbuf[i])))) {
                std::printf("[host] GetBuffer(%u) failed\n", i);
                return 4;
            }
            D3D12_RENDER_TARGET_VIEW_DESC rd{};
            rd.Format = s.scd.Format;
            rd.ViewDimension = D3D12_RTV_DIMENSION_TEXTURE2D;
            h.dev->CreateRenderTargetView(h.backbuf[i].Get(), &rd, cpu);
            cpu.ptr += h.rtv_size;
        }
    }

    // 竖直亮条：UPLOAD 纹理（每帧一次 CopyTextureRegion，不需要 shader）
    {
        D3D12_RESOURCE_DESC td{};
        td.Dimension = D3D12_RESOURCE_DIMENSION_TEXTURE2D;
        td.Width  = h.bar_w;
        td.Height = h.H;
        td.DepthOrArraySize = 1;
        td.MipLevels = 1;
        td.Format = s.scd.Format;
        td.SampleDesc.Count = 1;
        td.Layout = D3D12_TEXTURE_LAYOUT_UNKNOWN;
        td.Flags  = D3D12_RESOURCE_FLAG_NONE;
        UINT   rows = 0;
        UINT64 row_bytes = 0, total = 0;
        h.dev->GetCopyableFootprints(&td, 0, 1, 0, &h.bar_fp, &rows, &row_bytes, &total);
        D3D12_RESOURCE_DESC bd{};
        bd.Dimension = D3D12_RESOURCE_DIMENSION_BUFFER;
        bd.Width = total;
        bd.Height = 1;
        bd.DepthOrArraySize = 1;
        bd.MipLevels = 1;
        bd.Format = DXGI_FORMAT_UNKNOWN;
        bd.SampleDesc.Count = 1;
        bd.Layout = D3D12_TEXTURE_LAYOUT_ROW_MAJOR;
        D3D12_HEAP_PROPERTIES hp{};
        hp.Type = D3D12_HEAP_TYPE_UPLOAD;
        if (FAILED(h.dev->CreateCommittedResource(&hp, D3D12_HEAP_FLAG_NONE, &bd,
                                                  D3D12_RESOURCE_STATE_GENERIC_READ, nullptr,
                                                  IID_PPV_ARGS(&h.bar)))) {
            std::printf("[host] create bar upload failed\n");
            return 5;
        }
        // ★ 名字不能叫 p：会遮蔽 HostInitParams& p（/W4 C4457）。
        void* map_ptr = nullptr;
        if (SUCCEEDED(h.bar->Map(0, nullptr, &map_ptr)) && map_ptr != nullptr) {
            const uint32_t white = 0xFFFFFFFFu;   // R10G10B10A2_UNORM 全 1
            for (UINT y = 0; y < rows; ++y) {
                auto* dst = reinterpret_cast<uint32_t*>(
                    static_cast<uint8_t*>(map_ptr) +
                    static_cast<size_t>(y) * h.bar_fp.Footprint.RowPitch);
                for (UINT64 x = 0; x < row_bytes / 4u; ++x) { dst[x] = white; }
            }
            h.bar->Unmap(0, nullptr);
        } else {
            std::printf("[host] bar upload Map failed\n");
            return 5;
        }
    }
    // 后缓冲进 PRESENT（FLIP 模型硬性要求；27 的探针踩过 B 段 presents=0）
    {
        h.alloc->Reset();
        h.list->Reset(h.alloc.Get(), nullptr);
        for (uint32_t i = 0; i < h.bufs; ++i) {
            barrier_to(h, i, D3D12_RESOURCE_STATE_PRESENT);
        }
        if (!submit_and_wait(h)) {
            std::printf("[host] initial transition failed\n");
            return 5;
        }
    }

    return 0;
}

// ---- P2b：合成 MV/Depth + 真 MV/Depth（xm 环）+ HUDless ----
// ★ 2026-12-26（85 §18）：host_init_inputs 拆两段 —— pre 段只建本进程内 D3D 资源（与 producer 无关，
//   热备可在 parked 阶段预建，提升时只剩 ring 等待/配对/pools）；ring 段要等 xm producer 布局。
int host_init_inputs_pre(HostCtx& h, HostInitParams& p, HostSetup& s) {
    (void)s;
    if (!(p.want_fg && (h.k_auto || h.fg_k > 1))) { h.inputs_pre_done = true; return 0; }
    if (h.inputs_pre_done) { return 0; }
    // ---- P2b-step1：合成 MV/Depth（零运动 / 远深度）----
    //   目的：在没有 xm 环的情况下验证 "k>=2 的 tag + 插值 + 输出率" 这条链路。
    //   真 MV/Depth（P2b-step2）要接 XmConsumer + MvDepthUpscale。
    if (p.want_fg && (h.k_auto || h.fg_k > 1)) {
        h.fake_mv = mgpu::env_flag_value(std::getenv("MGPU_HOST_FAKE_MV"), true);
        if (h.fake_mv) {
            auto make_plane = [&](DXGI_FORMAT f, ComPtr<ID3D12Resource>& out) -> bool {
                D3D12_RESOURCE_DESC rd{};
                rd.Dimension = D3D12_RESOURCE_DIMENSION_TEXTURE2D;
                rd.Width = h.W; rd.Height = h.H;
                rd.DepthOrArraySize = 1; rd.MipLevels = 1;
                rd.Format = f; rd.SampleDesc.Count = 1;
                rd.Flags = D3D12_RESOURCE_FLAG_ALLOW_UNORDERED_ACCESS;
                D3D12_HEAP_PROPERTIES hp{}; hp.Type = D3D12_HEAP_TYPE_DEFAULT;
                hp.CreationNodeMask = 1; hp.VisibleNodeMask = 1;
                return SUCCEEDED(h.dev->CreateCommittedResource(&hp, D3D12_HEAP_FLAG_NONE, &rd,
                           D3D12_RESOURCE_STATE_COMMON, nullptr, IID_PPV_ARGS(&out)));
            };
            if (!make_plane(DXGI_FORMAT_R16G16_FLOAT, h.mv_tex) ||
                !make_plane(DXGI_FORMAT_R32_FLOAT, h.dep_tex)) {
                std::printf("[host] fake MV/Depth create failed\n");
                return 8;
            }
            D3D12_DESCRIPTOR_HEAP_DESC hd{};
            hd.Type = D3D12_DESCRIPTOR_HEAP_TYPE_CBV_SRV_UAV;
            hd.NumDescriptors = 2;
            hd.Flags = D3D12_DESCRIPTOR_HEAP_FLAG_SHADER_VISIBLE;
            if (FAILED(h.dev->CreateDescriptorHeap(&hd, IID_PPV_ARGS(&h.uav_heap)))) {
                std::printf("[host] UAV heap create failed\n");
                return 8;
            }
            const UINT inc = h.dev->GetDescriptorHandleIncrementSize(
                D3D12_DESCRIPTOR_HEAP_TYPE_CBV_SRV_UAV);
            D3D12_CPU_DESCRIPTOR_HANDLE cpu = h.uav_heap->GetCPUDescriptorHandleForHeapStart();
            D3D12_UNORDERED_ACCESS_VIEW_DESC uv{};
            uv.ViewDimension = D3D12_UAV_DIMENSION_TEXTURE2D;
            uv.Format = DXGI_FORMAT_R16G16_FLOAT;
            h.dev->CreateUnorderedAccessView(h.mv_tex.Get(), nullptr, &uv, cpu);
            D3D12_CPU_DESCRIPTOR_HANDLE cpu2 = cpu; cpu2.ptr += inc;
            uv.Format = DXGI_FORMAT_R32_FLOAT;
            h.dev->CreateUnorderedAccessView(h.dep_tex.Get(), nullptr, &uv, cpu2);

            (void)h.alloc->Reset();
            (void)h.list->Reset(h.alloc.Get(), nullptr);
            ID3D12DescriptorHeap* heaps[1] = { h.uav_heap.Get() };
            h.list->SetDescriptorHeaps(1, heaps);
            D3D12_GPU_DESCRIPTOR_HANDLE gpu = h.uav_heap->GetGPUDescriptorHandleForHeapStart();
            const FLOAT zero4[4] = { 0.0f, 0.0f, 0.0f, 0.0f };
            h.list->ClearUnorderedAccessViewFloat(gpu, cpu, h.mv_tex.Get(), zero4, 0, nullptr);
            D3D12_GPU_DESCRIPTOR_HANDLE gpu2 = gpu; gpu2.ptr += inc;
            const FLOAT far4[4] = { 1.0f, 0.0f, 0.0f, 0.0f };
            h.list->ClearUnorderedAccessViewFloat(gpu2, cpu2, h.dep_tex.Get(), far4, 0, nullptr);
            {
                D3D12_RESOURCE_BARRIER b{};
                b.Type = D3D12_RESOURCE_BARRIER_TYPE_TRANSITION;
                b.Transition.Subresource = D3D12_RESOURCE_BARRIER_ALL_SUBRESOURCES;
                b.Transition.pResource = h.mv_tex.Get();
                b.Transition.StateBefore = D3D12_RESOURCE_STATE_UNORDERED_ACCESS;
                b.Transition.StateAfter  = D3D12_RESOURCE_STATE_COMMON;
                h.list->ResourceBarrier(1, &b);
                b.Transition.pResource = h.dep_tex.Get();
                h.list->ResourceBarrier(1, &b);
            }
            if (!submit_and_wait(h)) {
                std::printf("[host] fake MV/Depth clear failed\n");
                return 8;
            }
            std::printf("[host] fake MV/Depth ready (%ux%u: zero motion, far depth)\n", h.W, h.H);
        }
    }
    // ---- 真 MV/Depth 里与 producer 无关的 D3D 资源：upscale / up2 / hudless ----
    if (mgpu::env_flag_value(std::getenv("MGPU_HOST_FG_MV"), false)) {
        if (!h.inputs_up_done) {
            if (!h.up.init(h.dev.Get(), h.W, h.H)) {
                std::printf("[host] MvDepthUpscale init failed\n");
                return 9;
            }
            h.inputs_up_done = true;
        }
        if (!h.inputs_up2_done) {
            bool up_ok = true;
            for (int i = 0; i < 4; ++i) {
                if (!h.up2[i].init(h.dev.Get(), h.W, h.H)) { up_ok = false; break; }
            }
            if (!up_ok) { std::printf("[host] up2[4] init failed\n"); return 9; }
            h.inputs_up2_done = true;
            std::printf("[host] up2 x4 ready (%ux%u)\n", h.W, h.H);
        }
        if (!h.inputs_hud_done) {
            h.tag_hudless = mgpu::env_flag_value(std::getenv("MGPU_TAG_HUDLESS"), false);
            if (h.tag_hudless && !h.hud.init(h.dev.Get(), h.W, h.H)) {
                std::printf("[host] hudless init failed -> tag off\n");
                h.tag_hudless = false;
            }
            if (h.tag_hudless) { std::printf("[host] hudless reconstruct ready (tag HUDLESS_COLOR)\n"); }
            h.inputs_hud_done = true;
        }
    }
    h.inputs_pre_done = true;
    return 0;
}

int host_init_inputs_ring(HostCtx& h, HostInitParams& p, HostSetup& s) {
    (void)s;
    // ---- P2b-step2：真 MV/Depth（等 xm producer，然后 槽 -> 本地 -> 联合上采样）----
    if (p.want_fg && (h.k_auto || h.fg_k > 1) &&
        mgpu::env_flag_value(std::getenv("MGPU_HOST_FG_MV"), false)) {
        // ★ 2026-12-23（76 epoch）：worker 带上 supervisor 指定的 epoch（HELLO 已在 host_run 入口写）
        const uint32_t w_epoch = host_worker_epoch();
        if (w_epoch != 0u) { h.ring.set_worker_epoch(w_epoch); }
        int fg_off_ticks = 0;
        // ★ 2026-12-25（85 冷启动）：等待循环的 Sleep(50) 会白丢最多 50ms/次（实测 inputs 阶段
        //   170-300ms 里相当一部分是这个轮询粒度）；改为 5ms 轮询，循环数等比放大保持 ~30s 上限。
        for (int i = 0; i < 6000 && h.ring.slots() == 0u; ++i) {   // 最多 ~30s
            // ★★ 2026-12-14（传输计划）：生产者要等我们的 plan 才会建布局；
            //   在这个等待循环里持续发送（幂等），否则双方互等。
            host_publish_plan(h);
            (void)h.ring.init(h.dev.Get());
            if (h.ring.slots() != 0u) { break; }
            // ★ 2026-12-24（启动首 worker 误退 43）：有 FgGovernor 时按 FgLink 权威判定本 epoch；
            //   无 governor（旧路径）才检查 DfSync fg_enabled。
            mgpu::fg::FgLink* gl = mgpu::fg::fg_link_open();
            const bool gov = mgpu::fg::fg_link_valid(gl) && gl->game_pid != 0u;
            bool epoch_bad = false;
            if (w_epoch != 0u && gov) {
                epoch_bad = !host_fg_link_epoch_stable(w_epoch);
            } else if (w_epoch != 0u && host_fg_link_active()) {
                epoch_bad = (!host_fg_link_fg_on() || host_fg_link_game_epoch() != w_epoch);
            } else if (!mgpu::host::host_bus_worker_on()) {
                // ★ 2026-12-27（early supervisor 竞态）：bus worker 的会话生命周期由事件总线
                //   EvStreamPause/Resume/End 管；刚 ACTIVE 时 P 可能尚未执行 go_on_locked()，
                //   DfSync.fg_enabled 还是 0（但 FgLink/事件已 ON）→ 不能据此 exit 43。
                //   这里只等 ring slots（最多 30s），不再用旧 DfSync gate 判死。
                epoch_bad = (host_fg_gate_state() == 0);
            }
            if (epoch_bad) {
                // ★ 2026-12-23（76 epoch）：本 epoch 已作废（游戏切回 1X / epoch 变了）→ 立刻退出，
                //   不等 30s 也不用等 producer 重新布局。
                if (++fg_off_ticks >= 3) {
                    std::printf("[host] epoch %u invalidated/FG off while waiting slots -> exit 43\n", w_epoch);
                    std::fflush(stdout);
                    return 43;
                }
            } else {
                fg_off_ticks = 0;
            }
            Sleep(5);
        }
        if (h.ring.slots() == 0u) {
            std::printf("[host] xm producer not ready (start 03_run_game first)\n");
            return 9;
        }
        // ★ 2026-12-16（配对协议版本化）：环就绪后把消费者选定的配对协议写入控制块（与生产者能力协商）。
        h.ring.pair_select(h.tp_plan.pair);
        h.pair_spec = h.ring.pair_spec();
        h.pair_proto_id = h.pair_spec.protocol;
        h.pair_proto_flags = h.pair_spec.flags;
        h.pair_proto = &mgpu_pair_proto::select_protocol(h.pair_spec);
        h.ssw = h.ring.stream_width(mgpu::fg::xm::kStreamMv);
        h.ssh = h.ring.stream_height(mgpu::fg::xm::kStreamMv);
        if (h.ssw == 0u || h.ssh == 0u) {
            std::printf("[host] xm stream has no MV geometry\n");
            return 9;
        }
        if (!h.inputs_up_done) {
            if (!h.up.init(h.dev.Get(), h.W, h.H)) {
                std::printf("[host] MvDepthUpscale init failed\n");
                return 9;
            }
            h.inputs_up_done = true;
        }
        h.mv_on = true;
        h.fake_mv = false;   // 真 MV 优先，不再用合成平面
        std::printf("[host] MV/Depth from xm ring: slots=%u stream=%ux%u -> upscale %ux%u\n",
                    h.ring.slots(), h.ssw, h.ssh, h.W, h.H);
        // ---- v3 §27.10/§27.14：两台 pool（槽尺寸）+ 两台 upscale，供 prefetch 交替 ----
        h.prefetch_on = mgpu::env_flag_value(std::getenv("MGPU_HOST_PREFETCH"), true);
        if (h.prefetch_on) {
            for (int i = 0; i < 2; ++i) {
                D3D12_RESOURCE_DESC rd{};
                rd.Dimension = D3D12_RESOURCE_DIMENSION_TEXTURE2D;
                rd.Width = h.ssw; rd.Height = h.ssh;
                rd.DepthOrArraySize = 1; rd.MipLevels = 1;
                rd.SampleDesc.Count = 1;
                rd.Format = DXGI_FORMAT_R16G16_FLOAT;
                D3D12_HEAP_PROPERTIES hp{};
                hp.Type = D3D12_HEAP_TYPE_DEFAULT;
                hp.CreationNodeMask = 1; hp.VisibleNodeMask = 1;
                if (FAILED(h.dev->CreateCommittedResource(&hp, D3D12_HEAP_FLAG_NONE, &rd,
                        D3D12_RESOURCE_STATE_COMMON, nullptr, IID_PPV_ARGS(&h.mv_pool[i])))) {
                    h.prefetch_on = false; break;
                }
                rd.Format = DXGI_FORMAT_R32_FLOAT;
                if (FAILED(h.dev->CreateCommittedResource(&hp, D3D12_HEAP_FLAG_NONE, &rd,
                        D3D12_RESOURCE_STATE_COMMON, nullptr, IID_PPV_ARGS(&h.dep_pool[i])))) {
                    h.prefetch_on = false; break;
                }
                h.pool_busy[i] = false;
            }
            std::printf("[host] prefetch pools %s (2 x %ux%u slot-size)\n",
                        h.prefetch_on ? "on" : "off", h.ssw, h.ssh);
        }
        // ---- up2（MV/Depth 上采样/中转，4 格环）----
        //   ★ 2026-12-11：**不能**放在 `if (prefetch_on)` 里面。
        //   `MGPU_HOST_PREFETCH=0` 时 up2 全没建 ⇒ record() 空转、ready()=false
        //   ⇒ mv_ok=false ⇒ 每批丢帧 ⇒ 剧烈闪烁（真机复现）。
        if (!h.inputs_up2_done) {
            bool up_ok = true;
            for (int i = 0; i < 4; ++i) {
                if (!h.up2[i].init(h.dev.Get(), h.W, h.H)) { up_ok = false; break; }
            }
            if (!up_ok) { std::printf("[host] up2[4] init failed\n"); return 9; }
            h.inputs_up2_done = true;
            std::printf("[host] up2 x4 ready (%ux%u)\n", h.W, h.H);
        }
        // ---- HUDless/UI 支撑域（v3 §27.8：UI 走 mode 4，不参与插值）----
        // ★ 2026-12-20：HUDless/UI 默认关闭（自持呈现 uiMode=NONE 本就不用；性价比过低）。
        if (!h.inputs_hud_done) {
            h.tag_hudless = mgpu::env_flag_value(std::getenv("MGPU_TAG_HUDLESS"), false);
            if (h.tag_hudless && !h.hud.init(h.dev.Get(), h.W, h.H)) {
                std::printf("[host] hudless init failed -> tag off\n");
                h.tag_hudless = false;
            }
            if (h.tag_hudless) { std::printf("[host] hudless reconstruct ready (tag HUDLESS_COLOR)\n"); }
            h.inputs_hud_done = true;
        }
    }

    return 0;
}

int host_init_inputs(HostCtx& h, HostInitParams& p, HostSetup& s) {
    int rc = host_init_inputs_pre(h, p, s);
    if (rc != 0) { return rc; }
    return host_init_inputs_ring(h, p, s);
}

// host_init_session —— DfSync 握手基线 + SessionRegistry 成员表 + credit
int host_init_session(HostCtx& h, HostInitParams& p, HostSetup& s) {
    (void)s;
    // ---- DfSync：三态机的 w 来源（producer 每秒把 work_p50 写进 cap）----
    std::printf("[host] init_session: want_game=%d (sync path %s)\n",
                p.want_game ? 1 : 0, p.want_game ? "ON" : "skipped");
    std::fflush(stdout);
    if (p.want_game) {
        HANDLE sm = OpenFileMappingW(FILE_MAP_ALL_ACCESS, FALSE, mgpu::kDfSyncName);
        // ★ 2026-12-22：consumer **不再**在自己没找到时创建空映射 —— 那会留下 magic=0 的
        //   同名 mapping（后续 producer Open 成功却校验失败 / 或 consumer 误以为自己 sync ok）。
        //   没有 producer 时就是 "DfSync unavailable"。
        const bool made_new = false;
        if (sm != nullptr) {
            void* v = MapViewOfFile(sm, FILE_MAP_ALL_ACCESS, 0, 0, mgpu::kDfSyncBytes);
            if (v != nullptr) {
                auto* dfs = static_cast<mgpu::DfSync*>(v);
                const uint32_t want = mgpu::kDfSyncMagic ^ mgpu::kDfSyncVersion;
                std::printf("[host] dfsync probe: %s magic=%08x/%08x ver=%u/%u flavor=%08x/%08x pid=%u prod_pid=%u\n",
                            made_new ? "CREATED-NEW" : "opened",
                            static_cast<unsigned>(dfs->magic),
                            static_cast<unsigned>(mgpu::kDfSyncMagic),
                            static_cast<unsigned>(dfs->version),
                            static_cast<unsigned>(mgpu::kDfSyncVersion),
                            static_cast<unsigned>(dfs->flavor),
                            static_cast<unsigned>(want),
                            static_cast<unsigned>(GetCurrentProcessId()),
                            static_cast<unsigned>(dfs->producer_pid));
                std::fflush(stdout);
                if (dfs->magic == mgpu::kDfSyncMagic && dfs->version == mgpu::kDfSyncVersion &&
                    dfs->flavor == want) {
                    h.sync = dfs;
                    dfs->consumer_pid = GetCurrentProcessId();
                    // ★ 2026-12-24（P0-4）：worker/session 启动统一初始化 DfSync 控制字段（DfSync 跨 worker
                    //   进程复用，旧值会污染新 worker：df_lim_k/pace/credit/df_presented/cap 等）。
                    h.sync->df_lim_k = 1u;
                    h.sync->cap_max_hz = (p.vcfg.c_max_hz > 1.0)
                                             ? static_cast<uint32_t>(p.vcfg.c_max_hz + 0.5) : 0u;
                    h.sync->df_credit_flags = 0u;
                    h.sync->df_presented_seq = 0ull;
                    h.sync->df_presented_qpc = 0ull;
                    ZeroMemory(&h.sync->pace, sizeof(h.sync->pace));
                    // ★ 2026-12-24（P0-3）：FgGovernor 在场时 fg_* 从 FgLink 派生（不再沿用旧值/等 record）。
                    if (mgpu::fg::fg_link_valid(mgpu::fg::fg_link_open()) &&
                        mgpu::fg::fg_link_open()->game_pid != 0u) {
                        h.sync->fg_valid = mgpu::kDfFgFlagValid;
                        h.sync->fg_enabled = (mgpu::host::host_fg_link_fg_on() &&
                                              mgpu::host::host_fg_link_user_enabled()) ? 1u : 0u;
                    }
                    MemoryBarrier();
                    // ★ 33 握手（loop-driven）：这里只**算好基线参数**存进 HostCtx（cap 用 vcfg+overhead），
                    //   真正"落基线 + 发 hs_req + 等/重发 ack + ready_to_run 启动 FSM"由主循环
                    //   host_session_tick() 用 ConsumerSession 非阻塞驱动（不再是启动时阻塞 400ms）。
                    {
                        // ★ v4 V0（37 §3）：H = C —— 不再为 VRR 的 "at refresh" 死区停在
                        //   面板上限以下 3.3%（120→116）。MGPU_V4_H_EQ_C=0 回退。
                        const double rs_cap = p.v4_h_eq_c
                            ? 1.0
                            : ((p.vcfg.c_max_hz > 1.0) ? (1.0 - p.vcfg.c_max_hz / 3600.0) : 1.0);
                        uint32_t cap_out = static_cast<uint32_t>(std::lround(p.vcfg.c_max_hz * rs_cap));
                        if (const char* e = std::getenv("MGPU_MAX_OUT_HZ")) {
                            const int vv = std::atoi(e);
                            if (vv >= 20 && vv <= 1000) { cap_out = static_cast<uint32_t>(vv); }
                        }
                        h.sess_cap_hz     = (cap_out >= 20u) ? cap_out : 0u;
                        h.sess_refresh_hz = static_cast<uint32_t>(std::lround(p.vcfg.c_max_hz));
                        std::printf("[host] handshake pending: cap=%u refresh=%u H=C=%d (loop-driven)\n",
                                    h.sess_cap_hz, h.sess_refresh_hz, p.v4_h_eq_c ? 1 : 0);
                    }
                    // 33 §7：单 worker 经 SessionRegistry **影子**跑通（sweep 只读，不写通道）——
                    //   用成员表独立复算"该 worker 是否 ConnectedRun"，与 host_session_tick 实时握手对比。
                    {
                        mgpu::fg::SessionProfile sp{};
                        sp.cap_hz = h.sess_cap_hz; sp.refresh_hz = h.sess_refresh_hz;
                        h.sreg.set_profile(sp);
                        h.sreg.set_required(mgpu::fg::kTaskFgInterp);
                        h.sreg.add(h.sess_member, mgpu::fg::Role::Producer, mgpu::fg::kTaskAll);
                        h.sreg.bind(h.sess_member, h.sync);
                    }
                    // credit（v3 同协议）：声明"我会推进 presented" + 建命名 ack 事件
                    // 默认开：宿主这边只是"声明我会推进 presented"（能力位 + 心跳），
                    //   真正闸门在生产端（MGPU_CREDIT=1）。MGPU_CREDIT=0 可关掉做 A/B。
                    h.credit_on = mgpu::env_flag_value(std::getenv("MGPU_CREDIT"), true);
                    if (h.credit_on) {
                        h.ev_ack = CreateEventW(nullptr, FALSE, FALSE, mgpu::kDfAckEvent);
                        dfs->df_credit_flags = mgpu::kDfCreditPresented;
                        dfs->df_presented_qpc = qpc_us();
                        std::printf("[host] credit: capability on (ack event + presented heartbeat)\n");
                    }
                }
            }
        }
        std::printf("[host] DfSync %s (cap.work_p50 -> w for the 3-state machine)\n",
                    (h.sync != nullptr) ? "ok" : "unavailable");
    }

    return 0;
}

// host_init_overlay —— TOPMOST / 输入所有者 / z 序 / 几何诊断 / OSD
int host_init_overlay(HostCtx& h, HostInitParams& p, HostSetup& s) {
    // -------------------------------------- 显示窗口（建链之后才可 TOPMOST）----
    SetWindowLongPtrW(h.win, GWL_STYLE, WS_POPUP);
    // ★ 必须带 WS_EX_LAYERED：非分层窗口的 WS_EX_TRANSPARENT 不保证点击穿透，
    //   而且覆盖层要参与合成（否则 SetLayeredWindowAttributes 无效/整窗不显示）。
    // ★ 点击穿透不能拿 independent flip 换：WS_EX_LAYERED 会把合成交给 DWM（OSD 已警告），
    //   实测 present p50 5.4 -> 21.6ms、flip 开始抖。默认不加 LAYERED，只留
    //   WS_EX_TRANSPARENT + WM_NCHITTEST=HTTRANSPARENT；要分层穿透用 MGPU_HOST_CLICK_THROUGH=1。
    // 0 = 普通窗口（输入转发模式，VRR 最好）
    // 1 = layered 穿透（能穿透，但 layered 会破坏 independent flip/VRR -> 卡顿）
    // 2 = 非分层 + HTTRANSPARENT 穿透（首选：既能穿透又保住 VRR）
    s.ct_mode = env_int("MGPU_HOST_CLICK_THROUGH", 0);
    s.click_through = (s.ct_mode != 0);
    s.layered_ct = (s.ct_mode == 1);
    fwd::hit_transparent = (s.ct_mode == 2);
    // ★ 2026-12-22（WGC 遮挡 A/B，纯观测）：MGPU_HOST_NOTOPMOST=1 时不占 TOPMOST，
    //   让游戏窗口盖住我们的覆盖窗（游戏窗口变成“可见”，不再被遮挡），用于验证
    //   「PresentEnd→WGC capture ≈35ms 是否由遮挡引起」。默认关（行为不变）。
    const bool s_notop = mgpu::env_flag_value(std::getenv("MGPU_HOST_NOTOPMOST"), false);
    const LONG_PTR ex_common = WS_EX_TOOLWINDOW | (s_notop ? 0 : WS_EX_TOPMOST) | WS_EX_NOACTIVATE;
    SetWindowLongPtrW(h.win, GWL_EXSTYLE,
                      s.layered_ct
                          ? (ex_common | WS_EX_TRANSPARENT | WS_EX_LAYERED)
                          : (s.click_through
                                 ? (ex_common | WS_EX_TRANSPARENT)
                                 : ex_common));
    if (s.layered_ct) { SetLayeredWindowAttributes(h.win, 0, 255, LWA_ALPHA); }
    std::printf("[host] input: vrr window is the input owner (forward layer -> game); "
                "passthrough=%s\n",
                (s.ct_mode == 1) ? "layered" : ((s.ct_mode == 2) ? "httransparent" : "off"));
    std::printf("[host] overlay exstyle=0x%08lX (LAYERED=0x80000 TRANSPARENT=0x20 NOACTIVATE=0x8000000)\n",
                static_cast<unsigned long>(GetWindowLongPtrW(h.win, GWL_EXSTYLE)));
    if (s_notop) {
        std::printf("[host] MGPU_HOST_NOTOPMOST=1 -> overlay sent to z-order BOTTOM (below the game window; "
                    "the game window must be foreground to cover us)\n");
    }
    // ★ 2026-12-23（启动无白屏）：窗口保持隐藏，直到 stage_present 第一帧内容就绪时才
    //   调用 host_show_overlay()。此前 HUD 区域会被一块未 Present 的空白覆盖层盖住 1~2s。
    //   注意：这里仍做 SetWindowPos 设定 z-order/尺寸/样式，但**不带 SWP_SHOWWINDOW**。
    h.overlay_noactivate = s.click_through;
    SetWindowPos(h.win, s_notop ? HWND_BOTTOM : HWND_TOPMOST, s.mi.rcMonitor.left, s.mi.rcMonitor.top, s.mw, s.mh,
                 SWP_FRAMECHANGED | SWP_NOACTIVATE);
    if (!mgpu::env_flag_value(std::getenv("MGPU_AMD_FLIPMETER"), false)) {
        std::printf("[host] overlay deferred: hidden until the first presented frame\n");
    }
    // AMD 驱动级 flip meter **探测**（MGPU_AMD_FLIPMETER=1）：在窗口已 show 成全屏覆盖之后，
    //   于真实 swapchain 上试建 IAmdExtFlipMeter（flip metering 需"覆盖整屏/独立翻转"，隐藏窗口上建不了）。
    if (mgpu::env_flag_value(std::getenv("MGPU_AMD_FLIPMETER"), false)) {
        host_show_overlay(h);   // flip-meter 探测需要全屏可见窗口
        mgpu::fg::AmdFlipMeter probe;
        IDXGISwapChain* probeSwap = (h.real_swap != nullptr) ? h.real_swap : h.swap.Get();
        if (probe.create(h.dev.Get(), probeSwap)) {
            probe.configure(1u);
            std::printf("[host] AMD flip-meter probe(fullscreen): OK caps=0x%X maxGen=%u setconfig_status=%u hr=0x%08lX [%s]\n",
                        probe.caps_modes(), probe.max_gen(), probe.last_status(),
                        static_cast<unsigned long>(probe.last_hr), probe.module_info());
        } else {
            std::printf("[host] AMD flip-meter probe(fullscreen): unavailable (%s) hr=0x%08lX [%s]\n",
                        probe.last_error(), static_cast<unsigned long>(probe.last_hr), probe.module_info());
        }
        std::fflush(stdout);
        probe.shutdown();
    }
    // AMD Anti-Lag 2.0 **探测**（MGPU_AMD_ANTILAG=1）：建上下文，看驱动是否给 IAmdExtAntiLagApi（拿不到会 E_NOINTERFACE）。
    if (mgpu::env_flag_value(std::getenv("MGPU_AMD_ANTILAG"), false)) {
        long hr = 0;
        const bool ok = mgpu::fg::antilag2_init(h.dev.Get(), &hr);
        h.antilag_active = ok;
        std::printf("[host] AntiLag2 probe: %s init_hr=0x%08lX (active=%d)\n", ok ? "OK" : "unavailable",
                    static_cast<unsigned long>(hr), ok ? 1 : 0);
        std::fflush(stdout);
    }


    {
        RECT wr{};
        (void)GetWindowRect(h.win, &wr);
        POINT ctr{};
        ctr.x = (wr.left + wr.right) / 2;
        ctr.y = (wr.top + wr.bottom) / 2;
        const HWND uw = WindowFromPoint(ctr);
        char ucls[64] = {0};
        if (uw != nullptr) { (void)GetClassNameA(uw, ucls, 63); }
        std::printf("[host] geom monitor=(%ld,%ld)-(%ld,%ld) our=(%ld,%ld)-(%ld,%ld) "
                    "center_hit=%s dpi_aware=1\n",
                    static_cast<long>(s.mi.rcMonitor.left), static_cast<long>(s.mi.rcMonitor.top),
                    static_cast<long>(s.mi.rcMonitor.right), static_cast<long>(s.mi.rcMonitor.bottom),
                    static_cast<long>(wr.left), static_cast<long>(wr.top),
                    static_cast<long>(wr.right), static_cast<long>(wr.bottom), ucls);
    }
    if (p.host_osd) {
        h.osd = create_osd_window();
        std::printf("[host] OSD on -- NOTE: a layered overlay can break independent flip/VRR\n");
    }

    return 0;
}

// ★ 2026-12-23（启动无白屏）：把延迟显示的覆盖窗在"第一帧内容已就绪、即将 Present"时 show。
//   幂等；只改可见性/z-order，不改样式。
void host_show_overlay(HostCtx& h) {
    if (h.win_shown || h.win == nullptr) { return; }
    h.win_shown = true;
    const LONG_PTR ex = GetWindowLongPtrW(h.win, GWL_EXSTYLE);
    const bool top = (ex & WS_EX_TOPMOST) != 0;
    SetWindowPos(h.win, top ? HWND_TOPMOST : HWND_BOTTOM, 0, 0, 0, 0,
                 SWP_NOMOVE | SWP_NOSIZE | SWP_NOACTIVATE | SWP_SHOWWINDOW);
    ShowWindow(h.win, h.overlay_noactivate ? SW_SHOWNOACTIVATE : SW_SHOW);
    UpdateWindow(h.win);
    std::printf("[host] overlay shown (first frame ready)\n");
    std::fflush(stdout);
    // ★ 2026-12-26（85 §15 / P3 增强）：首帧真的上屏 → W 发 EvPresentReady（真 present-ready 信号）
    host_bus_notify_presented();
}

// host_init_capture —— 游戏窗口 + WGC 抓取 + 颜色桥
int host_init_capture(HostCtx& h, HostInitParams& p, HostSetup& s) {
    // ------------------------------------------------- P1：游戏窗口 + 抓取 ----
    if (p.want_game) {
        std::printf("[host] source=game (exe=%ls): waiting for the window ...\n", p.exe());
        // ★ 2026-12-24（P1-8 窗口选择）：显式 override（多开/多窗口时避免连错 producer supervisor）：
        //   MGPU_GAME_HWND（十进制或 0x hex）优先；否则 MGPU_GAME_PID；否则 FgLink.game_pid；否则 exe 名。
        static const HWND s_hw_override = [] {
            const char* e = std::getenv("MGPU_GAME_HWND");
            if (e == nullptr || e[0] == '\0') { return static_cast<HWND>(nullptr); }
            const unsigned long long v = std::strtoull(e, nullptr, 0);
            HWND hw = reinterpret_cast<HWND>(static_cast<uintptr_t>(v));
            if (v != 0ull && IsWindow(hw)) {
                std::printf("[host] window override MGPU_GAME_HWND=%p\n", static_cast<void*>(hw));
                std::fflush(stdout);
                return hw;
            }
            std::printf("[host] WARN MGPU_GAME_HWND=%s invalid -> ignore\n", e);
            std::fflush(stdout);
            return static_cast<HWND>(nullptr);
        }();
        static const uint32_t s_pid_override = [] {
            const char* e = std::getenv("MGPU_GAME_PID");
            return (e != nullptr && e[0] != '\0')
                       ? static_cast<uint32_t>(std::strtoul(e, nullptr, 0)) : 0u;
        }();
        if (s_pid_override != 0u) {
            std::printf("[host] window binding prefers MGPU_GAME_PID=%u\n",
                        static_cast<unsigned>(s_pid_override));
            std::fflush(stdout);
        }
        for (int i = 0; i < 60 && h.game == nullptr; ++i) {   // 最多 ~30s
            if (s_hw_override != nullptr) {
                h.game = IsWindow(s_hw_override) ? s_hw_override : nullptr;
            }
            if (h.game == nullptr && s_pid_override != 0u) {
                h.game = find_game_window_for_pid(s_pid_override);
            }
            // ★ 2026-12-24（窗口 ↔ producer supervisor 绑定）：优先按 FgGovernor 在 FgLink 登记的
            //   game_pid 找它自己的窗口；没有 FgLink（旧路径/harness 无 governor）时退回 exe 名匹配。
            if (h.game == nullptr) {
                const uint32_t fgpid = host_fg_link_game_pid();
                h.game = (fgpid != 0u) ? find_game_window_for_pid(fgpid) : nullptr;
            }
            if (h.game == nullptr) { h.game = find_game_window(p.exe()); }
            if (h.game == nullptr) { Sleep(500); }
        }
        if (h.game == nullptr) {
            std::printf("[host] game window not found: %ls (start the game first)\n", p.exe());
            return 6;
        }
        RECT gr{};
        GetClientRect(h.game, &gr);
        std::printf("[host] game window %p client %ldx%ld\n", static_cast<void*>(h.game),
                    static_cast<long>(gr.right - gr.left), static_cast<long>(gr.bottom - gr.top));
        h.input_diag = mgpu::env_flag_value(std::getenv("MGPU_HOST_INPUT_DIAG"), true);
        {
            DWORD gpid = 0u;
            (void)GetWindowThreadProcessId(h.game, &gpid);
            h.game_pid = gpid;
            std::printf("[host] input diag %s (game pid=%lu)\n",
                        h.input_diag ? "on" : "off", static_cast<unsigned long>(h.game_pid));
            const uint32_t fgpid = host_fg_link_game_pid();
            if (fgpid != 0u && gpid != 0u && static_cast<uint32_t>(gpid) != fgpid) {
                std::printf("[host] WARN: selected window pid=%lu != FgLink game_pid=%u "
                            "(producer supervisor mismatch; using exe fallback)\n",
                            static_cast<unsigned long>(gpid), fgpid);
                std::fflush(stdout);
            }
        }
        // ---- 穿透模式：把游戏设为**前台** ----
        //   Raw Input/DirectInput 只认前台窗口；而"前台"无法用 z 序操作伪造（实测
        //   SetWindowPos(HWND_TOP) 对非前台进程窗口无效，命中仍落在最大化的编辑器上）。
        //   这里只用 AttachThreadInput + SetForegroundWindow，**不注入 Alt**、
        //   **不 BringWindowToTop**，然后把覆盖层重新压回 topmost。
        if (s.click_through) {
            HWND fg0 = GetForegroundWindow();
            const DWORD ftid = (fg0 != nullptr) ? GetWindowThreadProcessId(fg0, nullptr) : 0;
            const DWORD mtid = GetCurrentThreadId();
            if (ftid != 0 && ftid != mtid) { (void)AttachThreadInput(ftid, mtid, TRUE); }
            (void)SetForegroundWindow(h.game);
            if (ftid != 0 && ftid != mtid) { (void)AttachThreadInput(ftid, mtid, FALSE); }
            std::printf("[host] input(passthrough): foreground -> game ok=%d\n",
                        (GetForegroundWindow() == h.game) ? 1 : 0);
        }

        // ---- z 序：把游戏抬到"我们之下、其它窗口之上" ----
        //   实测：游戏被浏览器/桌面压住时，穿透点击会落到浏览器上（center_hit=Chrome_*），
        //   游戏当然没反应。这里**只改 z 序**：SWP_NOACTIVATE 不动激活状态、
        //   不改样式、不动焦点，因此不会触发 fullscreen-optimized；随后把覆盖层
        //   重新按回 topmost，保证画面仍是我们的插值输出。
        //
        // ★★ 2026-12-13（**复现台"窗口冻结/靠运气恢复"的根因**）：
        //   覆盖层是 `HWND_TOPMOST` + 全屏，会把**普通窗口形态的游戏**（fr_harness、
        //   无边框窗口化的游戏）完全盖住。此时 DWM 不再为它合成 ⇒ **WGC 停止出帧**
        //   ⇒ 消费者 `drain_game()` 一直失败 ⇒ `have_content=false` ⇒ 完全不 Present
        //   （RTSS 读到 0，且不报错）。Win+Alt 切一下窗口让 DWM 重新合成，WGC 就恢复
        //   —— 于是恢复看起来"靠运气"。
        //   真机不受影响：独立翻转全屏的游戏 WGC 抓的是游戏自己的 flip 内容，
        //   不依赖 DWM 合成被遮挡的窗口。
        //   ⇒ `MGPU_HOST_OVERLAY_INSET=N`（像素，默认 0=旧行为）：覆盖层向右下偏移 N，
        //     让源窗口右/下各露出 N 像素 ⇒ DWM 仍然合成 ⇒ WGC 持续出帧（复现台设 8）。
        const int oinset = 0;   // 位置改由 MGPU_HOST_WIN_X/Y（创建时）决定，这里不再移动窗口
        SetWindowPos(h.game, HWND_TOP, 0, 0, 0, 0,
                     SWP_NOMOVE | SWP_NOSIZE | SWP_NOACTIVATE | SWP_NOOWNERZORDER);
        SetWindowPos(h.win, HWND_TOPMOST, 0, 0, 0, 0,
                     SWP_NOMOVE | SWP_NOSIZE | SWP_NOACTIVATE);
        {
            POINT c{};
            c.x = (s.mi.rcMonitor.left + s.mi.rcMonitor.right) / 2;
            c.y = (s.mi.rcMonitor.top + s.mi.rcMonitor.bottom) / 2;
            const HWND u = WindowFromPoint(c);
            char uc[64] = {0};
            if (u != nullptr) { (void)GetClassNameA(u, uc, 63); }
            DWORD up = 0u;
            if (u != nullptr) { (void)GetWindowThreadProcessId(u, &up); }
            std::printf("[host] z-order: game raised -> center_hit=%s (our_pid=%lu hit_pid=%lu"
                        " game_pid=%lu)\n",
                        uc, static_cast<unsigned long>(GetCurrentProcessId()),
                        static_cast<unsigned long>(up),
                        static_cast<unsigned long>(h.game_pid));
        }

        // ---- 前台（Magpie 模型）：覆盖层 NOACTIVATE 永不抢焦点；把**游戏根窗口**设为前台，
        //   游戏作为前台窗口原生接收键盘 + raw 鼠标。不做 HTTRANSPARENT / 不靠 PostMessage 转发。
        {
            HWND root = GetAncestor(h.game, GA_ROOT);
            if (root == nullptr) { root = h.game; }
            (void)SetForegroundWindow(root);
            // 前台化游戏可能把它抬到覆盖层之上——立刻把覆盖层重压回 topmost。
            SetWindowPos(h.win, HWND_TOPMOST, 0, 0, 0, 0,
                         SWP_NOMOVE | SWP_NOSIZE | SWP_NOACTIVATE);
            std::printf("[host] input(magpie): game root foreground ok=%d root=%p\n",
                        (GetForegroundWindow() == root) ? 1 : 0, static_cast<void*>(root));
        }

        // ---- 输入转发层（可选兜底）：游戏窗口只作为目标，绝不激活/改样式 ----
        fwd::on     = mgpu::env_flag_value(std::getenv("MGPU_HOST_INPUT_FORWARD"), true);
        fwd::passthrough = s.click_through;
        fwd::target = h.game;
        fwd::src_w  = static_cast<int>(s.mw);
        fwd::src_h  = static_cast<int>(s.mh);
        fwd::dst_w  = static_cast<int>(gr.right - gr.left);
        fwd::dst_h  = static_cast<int>(gr.bottom - gr.top);
        std::printf("[host] input: forward layer %s vrr=%dx%d -> game=%dx%d (game untouched)\n",
                    fwd::on ? "ON" : "off", fwd::src_w, fwd::src_h, fwd::dst_w, fwd::dst_h);
        // ---- 输入穿透：覆盖层只负责显示，键鼠全部落到游戏窗口 ----
        //   覆盖层：WS_EX_LAYERED|TRANSPARENT + WM_NCHITTEST=HTTRANSPARENT + NOACTIVATE
        //   但"不抢焦点"不等于"焦点在游戏上"：启动后焦点可能还停在桌面/别的窗口，
        //   所以这里显式把游戏推到前台，并在主循环里修回"被覆盖层抢走"的情况。
        // ★ 不做任何 SetForegroundWindow/BringWindowToTop/keybd_event：实测这会
        //   （a）画面跳回游戏自己的窗口，（b）游戏被激活后 WGC 交付节奏变化 -> fg out
        //   从稳定 120Hz 变抖（present 21ms / out_meas 23~43）。VRR 覆盖层永远 NOACTIVATE。
        {
            const UINT flags11 = D3D11_CREATE_DEVICE_BGRA_SUPPORT;
            std::printf("[init] d3d11 create dev ... (tid=%lu)\n",
                        static_cast<unsigned long>(GetCurrentThreadId()));
            std::fflush(stdout);
            if (h.d11 == nullptr &&
                FAILED(D3D11CreateDevice(s.pick.Get(), D3D_DRIVER_TYPE_UNKNOWN, nullptr, flags11,
                                         nullptr, 0, D3D11_SDK_VERSION, &h.d11, nullptr,
                                         &h.d11ctx))) {
                std::printf("[host] D3D11CreateDevice failed\n");
                return 3;
            }
        }
        // ★ 2026-12-18：颜色来源双实现隔离 —— 初始化（WGC: WgcCapture+ColourBridge；
        //   stream: 仅 ColourBridge）与首帧预热全部由 IColourSource 自己负责。
        if (h.colour_source == nullptr) {
            std::printf("[host] colour source missing (host_run 未构造)\n");
            return 6;
        }
        std::printf("[init] colour source init: %s ...\n", h.colour_source->name());
        std::fflush(stdout);
        if (!h.colour_source->init(h)) {
            std::printf("[host] colour source init failed\n");
            return 6;
        }
        h.game_mode = true;
        std::printf("[host] capture ready (sink %ux%u R10G10B10A2, k=1 passthrough, colour=%s)\n",
                    h.W, h.H, h.colour_source->name());
        // 首帧预热（WGC: 同步等第一帧；stream: 空操作）
        h.colour_source->warmup(h);
    }

    return 0;
}

// host_shutdown —— 收尾（释放顺序与原 main 一致）
void host_shutdown(HostCtx& h, HostInitParams& p) {
    if (h.osd != nullptr) { DestroyWindow(h.osd); h.osd = nullptr; }
    if (h.ev != nullptr) { CloseHandle(h.ev); h.ev = nullptr; }
    if (p.jf != nullptr) { std::fclose(p.jf); p.jf = nullptr; }
    if (h.p29csv != nullptr) { std::fclose(h.p29csv); h.p29csv = nullptr; }
    // XeFG 持有我们的链，且会检查引用计数：**必须先放掉我们自己的代理链/后缓冲引用**，
    //   再 shutdown（否则库打出 "CRITICAL Integration issue: Swap Chain reference counter
    //   is not 0 after xefgSwapChainDestroy"）。
    // ★ S2：自持 presenter 必须在链/设备还活着时销毁（它持有 XeFG 上下文与输出纹理）。
    if (h.own_presenter != nullptr) {
        mgpu::host::own_presenter_destroy(static_cast<mgpu::host::OwnPresenter*>(h.own_presenter));
        h.own_presenter = nullptr;
    }
    for (uint32_t i = 0; i < HostCtx::kMaxChainBuffers; ++i) { h.backbuf[i].Reset(); }
    h.swap3.Reset();
    h.swap.Reset();
    if (h.fg_on) {
        (void)h.fg.set_enabled(false);
        h.fg.shutdown();
        h.fg_on = false;
    }
    h.bar.Reset();
    h.bar_fp = D3D12_PLACED_SUBRESOURCE_FOOTPRINT{};
    DestroyWindow(h.win);
    std::printf("[host] done frames=%llu\n", static_cast<unsigned long long>(h.frame));
}

}  // namespace mgpu::host
