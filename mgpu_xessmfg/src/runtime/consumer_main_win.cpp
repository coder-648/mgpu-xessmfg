// ============================================================================
//  mgpu_xessmfg / src / runtime / consumer_main_win.cpp   （Windows 专用，自有实现）
//
//  显示侧主程序：窗口 + D3D12(设备/队列/swapchain) + D3D11(供 WGC) + 颜色桥
//  → XessFgBackend + **XmConsumer（唯一配对源，xm v1）** + ConsumerRuntime
//  → MetricSink/MetricWriter + WgcCapture；每帧 prep 打 FG 帧常量+资源。
//
//  P1-4：consumer 只保留 XmConsumer（不再有 MvDepthRing/DF 二选一）；
//        DfSync.flavor 统一为 magic^version 并校验；会话/ACK 按 P1-7 对齐。
//
//  颜色桥（D3D11 WGC → D3D12 HUDLESS_COLOR）：D3D11 共享纹理 + D3D12 OpenSharedHandle。
//  资源状态/跨设备同步按现场标定（本文件留清晰的接入点）。
// ============================================================================
#ifdef _WIN32
#ifndef NOMINMAX
#define NOMINMAX
#endif
#include <windows.h>
#include <d3d11.h>
#include <d3d12.h>
#include <d3dcompiler.h>
#include <dxgi1_6.h>
#include <wrl/client.h>
#include <psapi.h>
#include <dwmapi.h>
#include <avrt.h>
#pragma comment(lib, "avrt.lib")
#include <windowsx.h>
#include <cstdio>
#include <cstring>
#include <cmath>
#include <array>
#include <cwchar>
#include <vector>

#include "mgpu/present/presenter.h"
#include "mgpu/runtime/consumer_runtime.h"
#include "mgpu/metrics/metric_sink.h"
#include "mgpu/metrics/writer.h"
#include "mgpu/transport/xm_consumer.h"
#include "mgpu/transport/xm_protocol.h"
#include "mgpu/core/env_flag.h"              // MGPU_PACE 按值解析（20.3）
#include "mgpu/fg/colour_bridge_win.h"
#include "mgpu/fg/fr_codec_win.h"          // fr_detail::dred_report()（设备移除时点名）
#include "mgpu/fg/hudless_reconstruct_win.h"
#include "mgpu/transport/wgc_capture.h"
#include "mgpu/fg/xess_fg_backend.h"
#include "mgpu/proto/camera.h"
#include "mgpu/fg/xefg_constants.h"           // CameraFrame -> XeSS-FG 帧常量 + 约定开关
#include "mgpu/metrics/telemetry.h"
#include "mgpu/metrics/output_stats.h"        // P5-5：输出间隔/游程
#include "mgpu/metrics/gpu_timer.h"
#include "mgpu/runtime/producer_runtime.h"   // publish_pace（与 producer 共享同一 DfSync）
#include "mgpu/runtime/cap.h"                // cap_view / cap_w_ms（P4-1）
#include "mgpu/runtime/measure_window.h"      // MEASURE 稳定判据（P4-1）
#include "mgpu/runtime/batch_scheduler.h"     // 块 25：批调度（gate/D/starve）
#include <cstdlib>
#include <xess_fg/xefg_swapchain.h>
#include <xess_fg/xefg_swapchain_d3d12.h>
#include <timeapi.h>                  // timeBeginPeriod（消费端 vblank 节拍）

#pragma comment(lib, "psapi.lib")
#pragma comment(lib, "winmm.lib")    // timeBeginPeriod/timeEndPeriod
using namespace mgpu::fg;
using Microsoft::WRL::ComPtr;

#include "mgpu/fg/osd_panel_win.h"
#include "mgpu/fg/mv_upscale_win.h"
#include "mgpu/shell/overlay_input.h"         // 块 24：叠加窗口/OSD/输入穿透纯策略

// 100ns 精度等待：不能用 Sleep(1)（默认粒度 15.6ms，timeBeginPeriod 也不能保证）。
// CREATE_WAITABLE_TIMER_HIGH_RESOLUTION（Win10 1803+）+ QPC 末段自旋，目标误差 <0.2ms。
#ifndef CREATE_WAITABLE_TIMER_HIGH_RESOLUTION
#define CREATE_WAITABLE_TIMER_HIGH_RESOLUTION 0x00000002u
#endif
struct HiResWait {
    HANDLE  timer = nullptr;
    LONGLONG fq = 0;
    LONGLONG t0 = 0;
    HiResWait() {
        timer = CreateWaitableTimerExW(nullptr, nullptr,
                                       CREATE_WAITABLE_TIMER_HIGH_RESOLUTION,
                                       TIMER_ALL_ACCESS);
    }
    ~HiResWait() { if (timer != nullptr) { CloseHandle(timer); } }
    void init(LONGLONG freq, LONGLONG base) { fq = (freq > 0) ? freq : 1; t0 = base; }
    // target_ms 与 consumer 的 now_ms 同一时钟（相对 t0）。
    void until_ms(double target_ms) {
        const LONGLONG target = t0 + static_cast<LONGLONG>(target_ms *
                                    static_cast<double>(fq) / 1000.0);
        for (;;) {
            LARGE_INTEGER n{};
            QueryPerformanceCounter(&n);
            if (n.QuadPart >= target) { return; }
            const LONGLONG remain = target - n.QuadPart;
            const LONGLONG remain_us = remain * 1000000 / fq;
            if (timer != nullptr && remain_us > 8000) {
                LONGLONG due100 = remain * 10000000 / fq;
                due100 -= 80000;                    // 提前 8ms 醒：本机 timer 实测晚 3~6ms
                if (due100 < 10000) { due100 = 10000; }
                LARGE_INTEGER due{};
                due.QuadPart = -due100;            // 负数 = 相对时间（100ns）
                if (SetWaitableTimerEx(timer, &due, 0, nullptr, nullptr, nullptr, 0)) {
                    (void)WaitForSingleObject(timer, 50);
                }
            } else {
                // 末段 8ms 自旋：waitable timer 在本机实测会晚 3~6ms 醒，
                // 这正是 werr≈3ms 的来源（把提前量交给自旋，误差 <0.2ms）。
                YieldProcessor();
            }
        }
    }
};

// 游戏窗口（输入转发 / 焦点回送都要用）
static HWND g_game_wnd = nullptr;
static bool g_relay_input = false;    // MGPU_RELAY_INPUT=1：鼠标事件转发给游戏
static bool g_overlay_layered = false; // MGPU_OVERLAY_LAYERED=1：A/B（与 VRR 互斥）
static bool g_overlay_hidden = false;  // MGPU_OVERLAY_HIDDEN=1：保留交换链但不上屏
static uint64_t g_relay_last_move_ms = 0;
static bool g_relay_has_last_move = false;

static OverlayPlan overlay_plan_now() {
    OverlayPlanInput in;
    in.relay_input = g_relay_input;
    in.layered     = g_overlay_layered;
    in.hidden      = g_overlay_hidden;
    return mgpu::fg::plan_overlay(in);
}

// OSD 上的三态字母（R=RUN / M=MEASURE / 1X=直通）。只读，来自已发布的 pace。
static const char* fsm_state_name(int st) {
    switch (st) {
        case 0:  return "R";
        case 1:  return "M";
        case 2:  return "1X";
        default: return "?";
    }
}

static void focus_game_now() {
    if (g_game_wnd == nullptr) { return; }
    if (GetForegroundWindow() == g_game_wnd) { return; }
    const HWND fg = GetForegroundWindow();
    const DWORD fg_thread = (fg != nullptr) ? GetWindowThreadProcessId(fg, nullptr) : 0;
    const DWORD my_thread = GetCurrentThreadId();
    const bool attached = (fg_thread != 0 && fg_thread != my_thread) &&
                          (AttachThreadInput(my_thread, fg_thread, TRUE) != FALSE);
    SetForegroundWindow(g_game_wnd);
    if (attached) { AttachThreadInput(my_thread, fg_thread, FALSE); }
}

// 把计划里的 ex-style 真正写进窗口（含 layered 的 alpha=255）。
// 只动 ex-style：GWL_STYLE 由 show_overlay 一次性设置（维护拍再设会把窗口藏起来）。
static void apply_overlay_plan(HWND hw, const OverlayPlan& p) {
    if (hw == nullptr) { return; }
    LONG_PTR ex = static_cast<LONG_PTR>(GetWindowLongPtrW(hw, GWL_EXSTYLE));
    constexpr LONG_PTR kManaged = static_cast<LONG_PTR>(
        mgpu::fg::kExTopmost | mgpu::fg::kExTransparent | mgpu::fg::kExLayered |
        mgpu::fg::kExNoActivate | mgpu::fg::kExToolWindow);
    ex = (ex & ~kManaged) | static_cast<LONG_PTR>(p.ex_style);
    SetWindowLongPtrW(hw, GWL_EXSTYLE, ex);
    if (p.apply_layered_alpha) {
        // 完全不透明：只为让部分标题的点击穿透位生效，不改变画面。
        SetLayeredWindowAttributes(hw, 0, 255, LWA_ALPHA);
    }
}

// 从 Alt+Tab / 任务视图 / Aero Peek / 任务栏摘掉（叠加窗口与 OSD 都要）。
static void overlay_hide_from_switcher(HWND hwnd) {
    if (hwnd == nullptr) { return; }
    BOOL peek = TRUE;
    (void)DwmSetWindowAttribute(hwnd, DWMWA_EXCLUDED_FROM_PEEK, &peek, sizeof(peek));
    (void)DwmSetWindowAttribute(hwnd, DWMWA_DISALLOW_PEEK, &peek, sizeof(peek));
    // ITaskbarList::DeleteTab 只对“已被 shell 注册”的窗口有意义；失败无所谓。
    // （需要 CoInitialize；失败时静默跳过，不影响数据面。）
}

// 周期维护（块 24）：样式自愈 / z 序（overlay 紧贴 OSD 之下）/ 跟随游戏客户区 /
// 焦点回送 / 游戏窗口消失 -> 退出。旧仓 `assert_topmost()` + `keep_game_focus()`
// 的职责合并到这一个节流入口，决定全部来自 `shell/overlay_input.h` 的纯策略。
// 返回 true 表示调用方应退出。
static bool maintain_overlay(HWND overlay, HWND osd, double now_ms, double& last_ms,
                             mgpu::fg::RectI& rect) {
    if (overlay == nullptr) { return false; }
    // 先节流：下面全是 Win32 查询，不能每帧跑（热线程纪律，02 §2.4）。
    if (last_ms >= 0.0 &&
        (now_ms - last_ms) < static_cast<double>(mgpu::fg::kOverlayMaintMs)) {
        return false;
    }
    const bool game_alive = (g_game_wnd != nullptr) && (IsWindow(g_game_wnd) != FALSE);

    bool game_known = false;
    mgpu::fg::RectI gc{};
    if (game_alive) {
        RECT cr{};
        POINT org{ 0, 0 };
        if (GetClientRect(g_game_wnd, &cr) && ClientToScreen(g_game_wnd, &org)) {
            gc = mgpu::fg::RectI{ static_cast<int32_t>(org.x), static_cast<int32_t>(org.y),
                                  static_cast<int32_t>(cr.right - cr.left),
                                  static_cast<int32_t>(cr.bottom - cr.top) };
            game_known = true;
        }
    }

    const OverlayPlan plan = overlay_plan_now();
    const bool style_ok = mgpu::fg::overlay_style_ok(
        static_cast<uint32_t>(GetWindowLongPtrW(overlay, GWL_EXSTYLE)), plan);
    bool z_ok = true;
    if (osd != nullptr && IsWindow(osd) != FALSE) {
        z_ok = (GetWindow(overlay, GW_HWNDPREV) == osd);   // overlay 紧贴 OSD 之下
    }

    const HWND fg = GetForegroundWindow();
    const bool fg_game = (fg != nullptr && fg == g_game_wnd);
    bool fg_ours = false;
    if (fg != nullptr) {
        DWORD pid = 0;
        GetWindowThreadProcessId(fg, &pid);
        fg_ours = (pid != 0) && (pid == GetCurrentProcessId());
    }

    mgpu::fg::OverlayMaintInput mi;
    mi.game_alive         = game_alive;
    mi.foreground_is_game = fg_game;
    mi.foreground_is_ours = fg_ours;
    mi.style_ok           = style_ok;
    mi.z_order_ok         = z_ok;
    mi.hidden             = g_overlay_hidden;
    mi.now_ms             = static_cast<uint64_t>(now_ms);
    mi.has_last           = (last_ms >= 0.0);
    mi.last_ms            = mi.has_last ? static_cast<uint64_t>(last_ms) : 0ull;
    const mgpu::fg::OverlayMaintOutput mo = mgpu::fg::plan_overlay_maint(mi);
    if (!mo.run) { return false; }
    last_ms = now_ms;

    if (mo.exit_game_gone) {
        std::printf("[input] the game window disappeared -> exiting\n");
        std::fflush(stdout);
        return true;
    }
    if (mo.fix_style) {
        apply_overlay_plan(overlay, plan);
        static bool told_style = false;
        if (!told_style) {
            told_style = true;
            std::printf("[input] overlay lost its ex-style -> re-applied"
                        " (clicks must pass through)\n");
            std::fflush(stdout);
        }
    }
    if (mo.fix_z_order) {
        // 插到 OSD 之下（HWND_TOPMOST 每次都置顶会把 OSD 顶掉，形成 2.5Hz 闪烁）。
        SetWindowPos(overlay, osd, 0, 0, 0, 0,
                     SWP_NOMOVE | SWP_NOSIZE | SWP_NOACTIVATE);
    }
    // 跟随游戏客户区（只改位置；尺寸变化需要重建交换链，这里不动）。
    {
        mgpu::fg::OverlayTrackInput ti;
        ti.game_known  = game_known;
        ti.game_client = gc;
        ti.current     = rect;
        const mgpu::fg::OverlayTrackOutput to = mgpu::fg::plan_overlay_track(ti);
        if (to.reposition) {
            SetWindowPos(overlay, nullptr, to.target.x, to.target.y, 0, 0,
                         SWP_NOSIZE | SWP_NOZORDER | SWP_NOACTIVATE);
            rect.x = to.target.x;
            rect.y = to.target.y;
        }
    }
    if (mo.return_focus) {
        focus_game_now();
    }
    return false;
}

static LRESULT CALLBACK WndProc(HWND h, UINT m, WPARAM w, LPARAM l) {
    // 叠加窗口绝不能从游戏手里抢输入（块 24 的命中测试策略）。
    const mgpu::fg::HitAction ha = mgpu::fg::overlay_hit_action(m);
    if (ha != mgpu::fg::HitAction::Default) {
        return static_cast<LRESULT>(mgpu::fg::hit_action_result(ha));
    }
    if (m == WM_ACTIVATE) {
        if (LOWORD(w) != WA_INACTIVE) { focus_game_now(); }
        return 0;
    }
    // relay 模式：窗口自己收到鼠标事件，转成游戏的客户区坐标再投递过去。
    // （某些标题上 WS_EX_TRANSPARENT 并不足以让输入穿过一个独立进程的窗口。）
    if (g_relay_input && g_game_wnd != nullptr) {
        mgpu::fg::RelayInput ri;
        ri.relay_input   = true;
        ri.msg           = m;
        ri.now_ms        = static_cast<uint64_t>(GetTickCount64());
        ri.last_move_ms  = g_relay_last_move_ms;
        ri.has_last_move = g_relay_has_last_move;
        const mgpu::fg::RelayDecision rd = mgpu::fg::plan_relay(ri);
        if (rd.update_last_move) {
            g_relay_last_move_ms  = ri.now_ms;
            g_relay_has_last_move = true;
        }
        if (rd.action == mgpu::fg::RelayAction::Throttled) { return 0; }
        if (rd.action == mgpu::fg::RelayAction::ForwardClient ||
            rd.action == mgpu::fg::RelayAction::ForwardScreen) {
            POINT pt{ GET_X_LPARAM(l), GET_Y_LPARAM(l) };
            if (rd.action == mgpu::fg::RelayAction::ForwardClient) {
                ClientToScreen(h, &pt);          // 只有客户区坐标需要这一步
            }
            ScreenToClient(g_game_wnd, &pt);     // 滚轮 lParam 已是屏幕坐标
            PostMessageW(g_game_wnd, m, w, MAKELPARAM(pt.x, pt.y));
            return 0;
        }
    }
    // Smoking gun（照老消费者 overlay_proc）：点击穿透的窗口**不应**收到这些消息。
    if (m == WM_LBUTTONDOWN || m == WM_RBUTTONDOWN) {
        static bool told_l = false, told_r = false;
        bool& done = (m == WM_LBUTTONDOWN) ? told_l : told_r;
        if (!done) {
            done = true;
            std::printf("[input] WARNING overlay received %s - click was NOT passed through\n",
                        (m == WM_LBUTTONDOWN) ? "a left click" : "a right click");
            std::fflush(stdout);
        }
    }
    if (m == WM_DESTROY) { PostQuitMessage(0); }
    return DefWindowProcW(h, m, w, l);
}

// OSD 的分层窗口：独立于交换链，点击穿透、不激活、置顶。
static HWND create_osd_window() {
    WNDCLASSW wc{};
    wc.lpfnWndProc = WndProc;
    wc.hInstance = GetModuleHandleW(nullptr);
    wc.lpszClassName = L"mgpu_osd";
    RegisterClassW(&wc);
    return CreateWindowExW(WS_EX_LAYERED | WS_EX_TOPMOST | WS_EX_TRANSPARENT |
                               WS_EX_NOACTIVATE | WS_EX_TOOLWINDOW,
                           L"mgpu_osd", L"mgpu osd", WS_POPUP, 0, 0, 8, 8,
                           nullptr, nullptr, wc.hInstance, nullptr);
}

// 只读窥探生产者的渲染分辨率（XeFG 要求 MV/Depth/输出同尺寸）。
static bool peek_render_size(uint32_t& rw, uint32_t& rh) {
    // anchor 指向当前数据映射（档位切换后名字会变）。
    HANDLE ah = OpenFileMappingA(FILE_MAP_READ, FALSE, mgpu::fg::xm::kAnchorName);
    CHAR name[96]{};
    std::snprintf(name, sizeof(name), "%s", mgpu::fg::xm::kName);
    if (ah != nullptr) {
        auto* a = static_cast<const mgpu::fg::xm::XmAnchor*>(
            MapViewOfFile(ah, FILE_MAP_READ, 0, 0, sizeof(mgpu::fg::xm::XmAnchor)));
        if (a != nullptr) {
            if (a->magic == mgpu::fg::xm::kMagic && a->data_name[0] != '\0') {
                std::snprintf(name, sizeof(name), "%s", a->data_name);
            }
            UnmapViewOfFile(a);
        }
        CloseHandle(ah);
    }
    HANDLE h = OpenFileMappingA(FILE_MAP_READ, FALSE, name);
    if (h == nullptr) { return false; }
    auto* c = static_cast<const mgpu::fg::xm::XmControl*>(
        MapViewOfFile(h, FILE_MAP_READ, 0, 0, sizeof(mgpu::fg::xm::XmControl)));
    bool ok = false;
    if (c != nullptr) {
        if (c->magic == mgpu::fg::xm::kMagic && c->streams[0].width != 0u &&
            c->streams[0].height != 0u) {
            rw = c->streams[0].width;
            rh = c->streams[0].height;
            ok = true;
        }
        UnmapViewOfFile(c);
    }
    CloseHandle(h);
    return ok;
}

// backbuffer 回读探针：把交换链后备缓冲的一块区域拷到 READBACK 资源，算平均值。
// 用途：区分“我们没把画面写进交换链” 与 “写了但没上屏”。
struct BbProbe {
    Microsoft::WRL::ComPtr<ID3D12Resource> stage;
    Microsoft::WRL::ComPtr<ID3D12CommandAllocator> alloc;
    Microsoft::WRL::ComPtr<ID3D12GraphicsCommandList> list;
    Microsoft::WRL::ComPtr<ID3D12Fence> fence;
    HANDLE ev = nullptr;
    UINT64 val = 0;
    uint32_t w = 0, h = 0;
    uint32_t pitch = 0;

    bool init(ID3D12Device* d, uint32_t ww, uint32_t hh) {
        if (stage) { return true; }
        w = ww; h = hh;
        pitch = (w * 4u + 255u) & ~255u;            // 256B 对齐（R10G10B10A2 = 4B/px）
        // READBACK 用 **buffer + placed footprint**：R10 纹理在 READBACK 堆上会被拒（E_INVALIDARG）。
        D3D12_RESOURCE_DESC rd{};
        rd.Dimension = D3D12_RESOURCE_DIMENSION_BUFFER;
        rd.Width = static_cast<UINT64>(pitch) * h;
        rd.Height = 1; rd.DepthOrArraySize = 1; rd.MipLevels = 1;
        rd.Format = DXGI_FORMAT_UNKNOWN;
        rd.SampleDesc.Count = 1;
        rd.Layout = D3D12_TEXTURE_LAYOUT_ROW_MAJOR;
        D3D12_HEAP_PROPERTIES hp{}; hp.Type = D3D12_HEAP_TYPE_READBACK;
        hp.CreationNodeMask = 1; hp.VisibleNodeMask = 1;
        HRESULT hr = d->CreateCommittedResource(&hp, D3D12_HEAP_FLAG_NONE, &rd,
                D3D12_RESOURCE_STATE_COPY_DEST, nullptr, IID_PPV_ARGS(&stage));
        if (FAILED(hr)) { std::printf("[bb] stage hr=0x%08lX\n", (unsigned long)hr); return false; }
        hr = d->CreateCommandAllocator(D3D12_COMMAND_LIST_TYPE_DIRECT, IID_PPV_ARGS(&alloc));
        if (FAILED(hr)) { std::printf("[bb] alloc hr=0x%08lX\n", (unsigned long)hr); return false; }
        hr = d->CreateCommandList(0, D3D12_COMMAND_LIST_TYPE_DIRECT, alloc.Get(), nullptr,
                                  IID_PPV_ARGS(&list));
        if (FAILED(hr)) { std::printf("[bb] list hr=0x%08lX\n", (unsigned long)hr); return false; }
        list->Close();
        hr = d->CreateFence(0, D3D12_FENCE_FLAG_NONE, IID_PPV_ARGS(&fence));
        if (FAILED(hr)) { std::printf("[bb] fence hr=0x%08lX\n", (unsigned long)hr); return false; }
        ev = CreateEventW(nullptr, FALSE, FALSE, nullptr);
        if (ev == nullptr) { std::printf("[bb] event err=%lu\n", GetLastError()); return false; }
        return true;
    }

    // 采样源资源中心区域（w x h），返回 R/G/B 平均（0..255）。
    // 显式声明 from/to 状态：交换链缓冲是 PRESENT，自有纹理由我们自己维护（通常 COMMON）。
    double mean(ID3D12CommandQueue* q, ID3D12Resource* src, int sx, int sy,
                D3D12_RESOURCE_STATES from = D3D12_RESOURCE_STATE_PRESENT,
                D3D12_RESOURCE_STATES to = D3D12_RESOURCE_STATE_PRESENT) {
        if (!stage || !src || ev == nullptr) { std::printf("[bb] probe not ready\n"); std::fflush(stdout); return -1.0; }
        alloc->Reset();
        list->Reset(alloc.Get(), nullptr);
        D3D12_RESOURCE_BARRIER b{};
        b.Type = D3D12_RESOURCE_BARRIER_TYPE_TRANSITION;
        b.Transition.pResource = src;
        b.Transition.Subresource = D3D12_RESOURCE_BARRIER_ALL_SUBRESOURCES;
        b.Transition.StateBefore = from;
        b.Transition.StateAfter = D3D12_RESOURCE_STATE_COPY_SOURCE;
        list->ResourceBarrier(1, &b);
        D3D12_TEXTURE_COPY_LOCATION sc{};
        sc.pResource = src; sc.Type = D3D12_TEXTURE_COPY_TYPE_SUBRESOURCE_INDEX; sc.SubresourceIndex = 0;
        D3D12_TEXTURE_COPY_LOCATION dc{};
        dc.pResource = stage.Get();
        dc.Type = D3D12_TEXTURE_COPY_TYPE_PLACED_FOOTPRINT;
        dc.PlacedFootprint.Offset = 0;
        dc.PlacedFootprint.Footprint.Format = DXGI_FORMAT_R10G10B10A2_UNORM;
        dc.PlacedFootprint.Footprint.Width = w;
        dc.PlacedFootprint.Footprint.Height = h;
        dc.PlacedFootprint.Footprint.Depth = 1;
        dc.PlacedFootprint.Footprint.RowPitch = pitch;
        const D3D12_BOX box{ static_cast<UINT>(sx), static_cast<UINT>(sy), 0,
                             static_cast<UINT>(sx) + w, static_cast<UINT>(sy) + h, 1 };
        list->CopyTextureRegion(&dc, 0, 0, 0, &sc, &box);
        b.Transition.StateBefore = D3D12_RESOURCE_STATE_COPY_SOURCE;
        b.Transition.StateAfter = to;
        list->ResourceBarrier(1, &b);
        list->Close();
        ID3D12CommandList* ls[1] = { list.Get() };
        q->ExecuteCommandLists(1, ls);
        ++val;
        fence->SetEventOnCompletion(val, ev);
        q->Signal(fence.Get(), val);
        if (WaitForSingleObject(ev, 500) != WAIT_OBJECT_0) { std::printf("[bb] wait timeout\n"); std::fflush(stdout); return -1.0; }

        void* p = nullptr;
        D3D12_RANGE rr{ 0, static_cast<SIZE_T>(pitch) * h };
        const HRESULT mh = stage->Map(0, &rr, &p);
        if (FAILED(mh) || p == nullptr) {
            std::printf("[bb] map failed hr=0x%08lX\n", static_cast<unsigned long>(mh));
            std::fflush(stdout);
            return -1.0;
        }
        
        uint64_t sum = 0; uint64_t n = 0;
        for (uint32_t yy = 0; yy < h; ++yy) {
            const uint32_t* row = reinterpret_cast<const uint32_t*>(
                static_cast<const uint8_t*>(p) + static_cast<size_t>(yy) * pitch);
            for (uint32_t xx = 0; xx < w; ++xx) {
                const uint32_t v = row[xx];
                sum += ((v >> 20) & 0x3FFu) + ((v >> 10) & 0x3FFu) + (v & 0x3FFu);
                n += 3;
            }
        }
        D3D12_RANGE wr{ 0, 0 };
        stage->Unmap(0, &wr);
        return (n != 0) ? (static_cast<double>(sum) / static_cast<double>(n)) * 255.0 / 1023.0 : -1.0;
    }
};

static HWND create_window(uint32_t w, uint32_t h) {
    // ★ 这台机器的硬约束（老内核 020_state_overlay.inc:1118 有实测记录）：
    //   CreateSwapChainForHwnd 对 "topmost / 已映射(已 ShowWindow)" 的窗口返回
    //   E_ACCESSDENIED；同样的链在 "隐藏 + 非 topmost + 客户区尺寸精确" 的窗口上成功。
    //   所以这里**先建隐藏窗口**，等 XeFG 把链建好之后再由 show_overlay() 显示。
    WNDCLASSW wc{};
    wc.lpfnWndProc = WndProc;
    wc.hInstance = GetModuleHandleW(nullptr);
    wc.lpszClassName = L"mgpu_consumer";
    RegisterClassW(&wc);
    RECT r{ 0, 0, static_cast<LONG>(w), static_cast<LONG>(h) };
    AdjustWindowRect(&r, WS_OVERLAPPEDWINDOW, FALSE);
    HWND hw = CreateWindowExW(WS_EX_TOOLWINDOW, L"mgpu_consumer", L"mgpu consumer",
                              WS_OVERLAPPEDWINDOW, 0, 0,
                              r.right - r.left, r.bottom - r.top,
                              nullptr, nullptr, wc.hInstance, nullptr);
    if (hw) {
        // 系统度量不保证客户区精确，量一次再修正。
        RECT client{};
        GetClientRect(hw, &client);
        const LONG dw = static_cast<LONG>(w) - (client.right - client.left);
        const LONG dh = static_cast<LONG>(h) - (client.bottom - client.top);
        if (dw != 0 || dh != 0) {
            SetWindowPos(hw, nullptr, 0, 0, (r.right - r.left) + dw, (r.bottom - r.top) + dh,
                         SWP_NOZORDER | SWP_NOMOVE);
        }
    }
    return hw;
}

// 交换链建好之后再显示。做法与老消费者 make_borderless() 一致：
//   WS_EX_TRANSPARENT  鼠标命中测试直接跳过（点击穿透）
//   WS_EX_NOACTIVATE   永不激活，焦点留在游戏
//   WS_EX_TOOLWINDOW   不进 Alt+Tab / 任务视图
//   WS_EX_TOPMOST      压在游戏之上
// 注意：这些样式必须在**交换链建好之后**才设，CreateSwapChainForHwnd 对已映射/
// topmost 的窗口会返回 E_ACCESSDENIED（本机实测）。
static void show_overlay(HWND hw, int x, int y, uint32_t w, uint32_t h, HWND game) {
    if (hw == nullptr) { return; }
    // 样式决定全部来自块 24 的纯策略（点击穿透 / relay / layered / hidden）。
    const OverlayPlan plan = overlay_plan_now();
    apply_overlay_plan(hw, plan);
    SetWindowLongPtrW(hw, GWL_STYLE, static_cast<LONG_PTR>(plan.style));
    if (!plan.show_window) {
        // MGPU_OVERLAY_HIDDEN=1：交换链/Present 照常，只是不上屏（实验 A/B）。
        SetWindowPos(hw, nullptr, x, y, static_cast<int>(w), static_cast<int>(h),
                     SWP_NOZORDER | SWP_NOACTIVATE | SWP_HIDEWINDOW);
        ShowWindow(hw, SW_HIDE);
        std::printf("[win] overlay hidden (MGPU_OVERLAY_HIDDEN=1); presents keep running\n");
        std::fflush(stdout);
    } else {
        SetWindowPos(hw, HWND_TOPMOST, x, y, static_cast<int>(w), static_cast<int>(h),
                     SWP_FRAMECHANGED | SWP_NOACTIVATE | SWP_SHOWWINDOW);
        ShowWindow(hw, SW_SHOWNOACTIVATE);
    }

    // 从 Aero Peek / 缩略图预览里摘掉（任务栏/Alt+Tab 靠创建时的 WS_EX_TOOLWINDOW）
    overlay_hide_from_switcher(hw);

    // 焦点还给游戏
    g_game_wnd = game;
    focus_game_now();
}

static bool exe_matches(DWORD pid, const wchar_t* exe) {
    HANDLE p = OpenProcess(PROCESS_QUERY_LIMITED_INFORMATION, FALSE, pid);
    if (!p) return false;
    wchar_t path[MAX_PATH]{}; DWORD n = MAX_PATH;
    bool ok = QueryFullProcessImageNameW(p, 0, path, &n);
    CloseHandle(p);
    if (!ok) return false;
    const wchar_t* base = wcsrchr(path, L'\\');
    base = base ? base + 1 : path;
    return _wcsicmp(base, exe) == 0;
}

struct FindCtx { const wchar_t* exe; HWND found; };
static BOOL CALLBACK enum_cb(HWND hw, LPARAM lp) {
    FindCtx* c = reinterpret_cast<FindCtx*>(lp);
    DWORD pid = 0; GetWindowThreadProcessId(hw, &pid);
    if (pid && exe_matches(pid, c->exe) && IsWindowVisible(hw)) {
        RECT r{}; GetClientRect(hw, &r);
        if ((r.right - r.left) >= 320 && (r.bottom - r.top) >= 240) { c->found = hw; return FALSE; }
    }
    return TRUE;
}
static HWND find_game_window(const wchar_t* exe) {
    FindCtx c{ exe, nullptr };
    EnumWindows(enum_cb, reinterpret_cast<LPARAM>(&c));
    return c.found;
}


// backbuffer tag：与老内核 tag_backbuffer() 逐行对齐 —— **pResource = nullptr、不声明 state**。
// 这条 tag 只声明"这块后缓冲（XeFG 自己的）的哪块矩形参与插值"；传真实资源会让 XeFG 把它
// 当输入资源、而真正上屏的是它自己那块从未被写过的缓冲 —— 表现就是"有输出、屏幕黑"。
// BACKBUFFER tag：与老消费者 140_frame.inc:2106-2122 完全一致 ——
//   pResource = nullptr（XeFG 自己的后缓冲）、base/size 只声明插值矩形、
//   validity = UNTIL_NEXT_PRESENT、**传哨兵 list `(ID3D12CommandList*)1`**，
//   并且在 SetPresentId **之后** 才调用（顺序错了 libxess_fg 会直接崩/设备移除）。
static bool tag_backbuffer_rect(XessFgBackend& fg, uint32_t pid, uint32_t base_x, uint32_t base_y,
                                uint32_t w, uint32_t h) {
    xefg_swapchain_d3d12_resource_data_t d{};
    d.type          = XEFG_SWAPCHAIN_RES_BACKBUFFER;
    d.validity      = XEFG_SWAPCHAIN_RV_UNTIL_NEXT_PRESENT;
    d.resourceBase  = xefg_swapchain_2d_t{ base_x, base_y };
    d.resourceSize  = xefg_swapchain_2d_t{ w, h };
    d.pResource     = nullptr;
    return fg.tag_resource(reinterpret_cast<ID3D12CommandList*>(1), pid, &d);
}

static bool tag_res(XessFgBackend& fg, ID3D12CommandList* list, uint32_t pid, ID3D12Resource* res,
                    xefg_swapchain_resource_type_t type, D3D12_RESOURCE_STATES state) {
    if (!res) return false;
    const D3D12_RESOURCE_DESC desc = res->GetDesc();
    xefg_swapchain_d3d12_resource_data_t d{};
    d.type          = type;
    d.validity      = XEFG_SWAPCHAIN_RV_UNTIL_NEXT_PRESENT;
    d.resourceBase  = xefg_swapchain_2d_t{ 0, 0 };
    d.resourceSize  = xefg_swapchain_2d_t{ static_cast<uint32_t>(desc.Width),
                                          static_cast<uint32_t>(desc.Height) };
    d.pResource     = res;
    d.incomingState = state;
    return fg.tag_resource(list, pid, &d);
}

int main(int, char**) {
    const wchar_t* game_exe  = L"Cyberpunk2077.exe";
    // “消费者在线”信号必须**尽早**创建：内核据此才让 Present 钩子发布记录、适配器才建环。
    // ★ 进程必须声明 **per-monitor DPI 感知**：否则 Windows 会把窗口坐标/尺寸按
    //   显示缩放虚拟化（本机 3840x2160 物理 -> 我们读到 3072x1728），叠加窗口就永远
    //   不是真 4K，而且 SetWindowPos 也会被再缩放一次。必须在创建任何窗口之前调用。
    SetProcessDpiAwarenessContext(DPI_AWARENESS_CONTEXT_PER_MONITOR_AWARE_V2);
    // vblank 节拍必须是 1ms 粒度：默认 15.6ms 的 Sleep(1) 会把 consumer 主循环
    // 压到 ~50Hz，既抓不全 WGC（60/s），也让 OSD 的 out Hz 永远不是 120。
    (void)timeBeginPeriod(1);
    // 主循环是硬实时节拍：提高到 TIME_CRITICAL + MMCSS "Games"，压掉 werr 尖峰
    // （实测被系统抢占时睡眠会晚 12~27ms，直接造成偶发掉帧）。
    {
        SetPriorityClass(GetCurrentProcess(), HIGH_PRIORITY_CLASS);
        SetThreadPriority(GetCurrentThread(), THREAD_PRIORITY_TIME_CRITICAL);
        DWORD task_idx = 0;
        HANDLE mm = AvSetMmThreadCharacteristicsW(L"Games", &task_idx);
        std::printf("[sched] priority=time-critical mmcss=%s\n", (mm != nullptr) ? "Games" : "off");
        std::fflush(stdout);
    }

    const bool diag_init_only = mgpu::env_flag_value(std::getenv("MGPU_DIAG_INIT_ONLY"), false);
    // 26_CONSUMER_V2 §26.5：把“已呈现或丢弃”的 pub_seq 发布到 DfSync（producer credit）。
    // 默认 0 = 一个字节都不写，v1 行为完全不变（生产者不看这两个字段时也无副作用）。
    const bool credit_on = mgpu::env_flag_value(std::getenv("MGPU_CREDIT"), false);
    g_relay_input = mgpu::env_flag_value(std::getenv("MGPU_RELAY_INPUT"), false);
    // 块 24：叠加窗口 A/B。layered 与 VRR 互斥（旧仓 R80 实测），默认关。
    g_overlay_layered = mgpu::env_flag_value(std::getenv("MGPU_OVERLAY_LAYERED"), false);
    g_overlay_hidden  = mgpu::env_flag_value(std::getenv("MGPU_OVERLAY_HIDDEN"), false);
    if (g_overlay_layered || g_overlay_hidden) {
        std::printf("[win] overlay mode: layered=%d hidden=%d relay=%d\n",
                    g_overlay_layered ? 1 : 0, g_overlay_hidden ? 1 : 0,
                    g_relay_input ? 1 : 0);
        std::fflush(stdout);
    }
    HANDLE ev_present = CreateEventW(nullptr, FALSE, FALSE, mgpu::kConsumerPresentEvent);
    HANDLE ev_ack     = CreateEventW(nullptr, FALSE, FALSE, mgpu::kDfAckEvent);

    // 窗口在下面"尺寸定了之后"才创建（必须先隐藏、客户区精确，见 create_window 注释）。
    HWND win = nullptr;

    HWND game = nullptr;
    const int wait_iters = diag_init_only ? 16 : 480;
    for (int i = 0; i < wait_iters && !game; ++i) {
        game = find_game_window(game_exe);
        if (!game) {
            if (i % 10 == 0) { std::printf("[wait] game window (Cyberpunk2077.exe) ... %ds\n", i / 2); std::fflush(stdout); }
            Sleep(500);
        }
    }
    if (!game && diag_init_only) {
        std::printf("[diag] no game window - init-only mode, using desktop metrics\n");
        std::fflush(stdout);
    } else if (!game) {
        std::printf("game window not found (start the game first)\n"); return 2;
    }
    RECT gr{};
    if (game != nullptr) { GetClientRect(game, &gr); }
    else { gr.right = GetSystemMetrics(SM_CXSCREEN); gr.bottom = GetSystemMetrics(SM_CYSCREEN); }
    uint32_t W = static_cast<uint32_t>(gr.right - gr.left);
    uint32_t H = static_cast<uint32_t>(gr.bottom - gr.top);
    if (W < 320 || H < 240) { std::printf("bad game size\n"); return 2; }

    // XeFG 要求 MV/Depth 与输出同尺寸：输出默认跟随生产者渲染分辨率
    // （CP2077 + DLSS 质量档在 4K 面板下渲染 2560x1440，面板/游戏窗口是 3840x2160）。
    // MGPU_OUT_FOLLOW_RENDER=0 可强制沿用游戏客户区尺寸（需要 MV/Depth 上采样，未实现）。
    // 默认：输出 = 面板物理分辨率（4K），MV/Depth 由 mv_depth_upscale 上采样；
    // MGPU_OUT_FOLLOW_RENDER=1 则退回"输出=渲染分辨率"（不需要上采样的调试形态）。
    if (mgpu::env_flag_value(std::getenv("MGPU_OUT_FOLLOW_RENDER"), false)) {
        uint32_t rw = 0, rh = 0;
        for (int i = 0; i < 100 && !peek_render_size(rw, rh); ++i) { Sleep(100); }
        if (rw >= 320u && rh >= 240u) {
            if (rw != W || rh != H) {
                std::printf("[size] output follows render %ux%u (game client %ux%u)\n", rw, rh, W, H);
                std::fflush(stdout);
            }
            W = rw; H = rh;
        } else {
            std::printf("[size] render size unknown -> keep game client %ux%u\n", W, H);
            std::fflush(stdout);
        }
    }

    // 尺寸定下来之后创建**隐藏**窗口（交换链建好后再显示）。
    win = create_window(W, H);
    if (!win) { std::printf("no window\n"); return 1; }

    // 枚举适配器 + 每个适配器的输出（谁真的驱动桌面决定了能不能呈现）。
    // 呈现必须落在**驱动显示器的那块卡**上；否则 Present 成功但窗口全黑。
    ComPtr<IDXGIAdapter1> pick;
    int pick_index = -1;
    int display_index = -1;
    bool hdr_output = false;
    {
        ComPtr<IDXGIFactory1> ef;
        if (SUCCEEDED(CreateDXGIFactory1(IID_PPV_ARGS(&ef)))) {
            for (UINT i = 0; ; ++i) {
                ComPtr<IDXGIAdapter1> a;
                if (ef->EnumAdapters1(i, &a) == DXGI_ERROR_NOT_FOUND) { break; }
                DXGI_ADAPTER_DESC1 ad{};
                a->GetDesc1(&ad);
                std::printf("adapter %u: vendor=%04X luid=%08lX:%08lX desc=%ls\n", i, ad.VendorId,
                            static_cast<unsigned long>(ad.AdapterLuid.HighPart),
                            static_cast<unsigned long>(ad.AdapterLuid.LowPart), ad.Description);
                for (UINT o = 0; ; ++o) {
                    ComPtr<IDXGIOutput> op;
                    if (a->EnumOutputs(o, &op) == DXGI_ERROR_NOT_FOUND) { break; }
                    DXGI_OUTPUT_DESC od{};
                    op->GetDesc(&od);
                    std::printf("  output %u: attached=%d rect=%ld,%ld-%ld,%ld\n", o,
                                od.AttachedToDesktop ? 1 : 0,
                                static_cast<long>(od.DesktopCoordinates.left),
                                static_cast<long>(od.DesktopCoordinates.top),
                                static_cast<long>(od.DesktopCoordinates.right),
                                static_cast<long>(od.DesktopCoordinates.bottom));
                    if (od.AttachedToDesktop && display_index < 0) { display_index = static_cast<int>(i); }
                }
                if (pick == nullptr) { pick = a; pick_index = static_cast<int>(i); }
            }
            std::fflush(stdout);
        }
        // MGPU_ADAPTER=<n> 显式指定；否则优先“有桌面输出”的适配器。
        if (const char* ea = std::getenv("MGPU_ADAPTER"); ea != nullptr && ea[0] != '\0') {
            const int want = std::atoi(ea);
            if (want > 0 && ef != nullptr) {
                ComPtr<IDXGIAdapter1> a;
                if (SUCCEEDED(ef->EnumAdapters1(static_cast<UINT>(want), &a))) {
                    pick = a; pick_index = want;
                }
            }
        } else if (display_index >= 0 && ef != nullptr) {
            ComPtr<IDXGIAdapter1> a;
            if (SUCCEEDED(ef->EnumAdapters1(static_cast<UINT>(display_index), &a))) {
                pick = a; pick_index = display_index;
            }
        }
        // 显示器 HDR 探测：HDR10 输出用 PQ(Mode 1)，否则线性->sRGB(Mode 2)。
        if (pick != nullptr) {
            for (UINT o = 0; ; ++o) {
                ComPtr<IDXGIOutput> op;
                if (pick->EnumOutputs(o, &op) == DXGI_ERROR_NOT_FOUND) { break; }
                ComPtr<IDXGIOutput6> o6;
                if (FAILED(op.As(&o6)) || o6 == nullptr) { break; }
                DXGI_OUTPUT_DESC1 od1{};
                if (FAILED(o6->GetDesc1(&od1))) { break; }
                hdr_output = (od1.ColorSpace == DXGI_COLOR_SPACE_RGB_FULL_G2084_NONE_P2020);
                std::printf("[mon] output %u colour space=%d -> %s\n", o,
                            static_cast<int>(od1.ColorSpace), hdr_output ? "HDR10" : "SDR");
                std::fflush(stdout);
                break;
            }
        }
        std::printf("[mon] display adapter=%d picked=%d\n", display_index, pick_index);
        std::fflush(stdout);
    }
    ComPtr<ID3D12Device> d12;
    // MGPU_D3D_DEBUG=1：打开调试层 + InfoQueue，把第一条违规直接打出来。
    const bool d3d_debug = mgpu::env_flag_value(std::getenv("MGPU_D3D_DEBUG"), false);
    if (d3d_debug) {
        ComPtr<ID3D12Debug> dbg;
        if (SUCCEEDED(D3D12GetDebugInterface(IID_PPV_ARGS(&dbg)))) {
            dbg->EnableDebugLayer();
            std::printf("[dbg] D3D12 debug layer enabled\n");
            std::fflush(stdout);
        }
    }
    if (FAILED(D3D12CreateDevice(pick.Get(), D3D_FEATURE_LEVEL_11_0, IID_PPV_ARGS(&d12)))) {
        std::printf("d12 device failed (adapter %d)\n", pick_index); return 3;
    }
    ComPtr<ID3D12InfoQueue> infoq;
    if (d3d_debug && SUCCEEDED(d12.As(&infoq)) && infoq != nullptr) {
        infoq->SetBreakOnSeverity(D3D12_MESSAGE_SEVERITY_CORRUPTION, FALSE);
        infoq->SetBreakOnSeverity(D3D12_MESSAGE_SEVERITY_ERROR, FALSE);
        std::printf("[dbg] info queue attached\n");
        std::fflush(stdout);
    }
    {
        const LUID l = d12->GetAdapterLuid();
        std::printf("d12 device LUID %08lX:%08lX\n",
                    static_cast<unsigned long>(l.HighPart), static_cast<unsigned long>(l.LowPart));
        std::fflush(stdout);
    }
    auto chkdev = [&](const char* stage) {
        if (d12 != nullptr) {
            std::printf("[chk] %-28s removed=0x%08lX\n", stage,
                        static_cast<unsigned long>(d12->GetDeviceRemovedReason()));
            std::fflush(stdout);
        }
    };
    ComPtr<ID3D12CommandQueue> queue;
    D3D12_COMMAND_QUEUE_DESC qd{}; qd.Type = D3D12_COMMAND_LIST_TYPE_DIRECT;
    d12->CreateCommandQueue(&qd, IID_PPV_ARGS(&queue));
    // ---- 输入准备队列（旧版 --input-copy-queue 的等价物）------------------------
    // MV/depth 的跨卡拷贝在这里执行，与主队列的 colour convert 并行；
    // Present 之前只插一次 GPU Wait，避免 Present 等拷贝（实测 present 13ms 的主因）。
    bool input_q_on = true;
    {
        const char* iq = std::getenv("MGPU_INPUT_Q");
        if (iq != nullptr && iq[0] == '0') { input_q_on = false; }
    }
    const uint32_t kPrepRing = 4u;
    ComPtr<ID3D12CommandQueue> prep_q;
    ComPtr<ID3D12Fence> prep_fence;
    std::array<ComPtr<ID3D12CommandAllocator>, 4> prep_alloc;
    std::array<ComPtr<ID3D12GraphicsCommandList>, 4> prep_list;
    uint64_t prep_val = 0ull;
    uint32_t prep_i = 0u;
    if (input_q_on) {
        D3D12_COMMAND_QUEUE_DESC pq{}; pq.Type = D3D12_COMMAND_LIST_TYPE_COMPUTE;
        if (FAILED(d12->CreateCommandQueue(&pq, IID_PPV_ARGS(&prep_q))) || !prep_q) {
            input_q_on = false;
        }
        if (input_q_on && FAILED(d12->CreateFence(0, D3D12_FENCE_FLAG_NONE,
                                                  IID_PPV_ARGS(&prep_fence)))) {
            input_q_on = false;
        }
        for (uint32_t i = 0; input_q_on && i < kPrepRing; ++i) {
            if (FAILED(d12->CreateCommandAllocator(D3D12_COMMAND_LIST_TYPE_COMPUTE,
                                                   IID_PPV_ARGS(&prep_alloc[i]))) ||
                FAILED(d12->CreateCommandList(0, D3D12_COMMAND_LIST_TYPE_COMPUTE,
                                              prep_alloc[i].Get(), nullptr,
                                              IID_PPV_ARGS(&prep_list[i])))) {
                input_q_on = false;
            } else {
                prep_list[i]->Close();
            }
        }
    }
    std::printf("[prep] input copy queue = %s\n", input_q_on ? "ON (compute)" : "OFF");
    std::fflush(stdout);
    std::array<uint64_t, 4> prep_ring_val{};
    // 打 tag 用的命令列表（XeFG 的 TagFrameResource 需要真实列表记录拷贝/状态转换）。
    ComPtr<ID3D12CommandAllocator> tag_alloc;
    ComPtr<ID3D12GraphicsCommandList> tag_list;
    d12->CreateCommandAllocator(D3D12_COMMAND_LIST_TYPE_DIRECT, IID_PPV_ARGS(&tag_alloc));
    d12->CreateCommandList(0, D3D12_COMMAND_LIST_TYPE_DIRECT, tag_alloc.Get(), nullptr,
                           IID_PPV_ARGS(&tag_list));
    tag_list->Close();
    // 提前 convert 用的独立 list（双 sink 下安全：不会覆盖上一帧仍被 XeFG 读的 sink）
    ComPtr<ID3D12CommandAllocator> col_alloc;
    ComPtr<ID3D12GraphicsCommandList> col_list;
    d12->CreateCommandAllocator(D3D12_COMMAND_LIST_TYPE_DIRECT, IID_PPV_ARGS(&col_alloc));
    d12->CreateCommandList(0, D3D12_COMMAND_LIST_TYPE_DIRECT, col_alloc.Get(), nullptr,
                           IID_PPV_ARGS(&col_list));
    col_list->Close();
    bool early_convert = true;    // 双 sink + 提前 convert（23.6.90 正确语义版）
    {
        const char* ec = std::getenv("MGPU_EARLY_CONVERT");
        if (ec != nullptr && ec[0] == '0') { early_convert = false; }
    }

    // §10：GPU 计时 + 遥测（JSONL）
    GpuTimer gt;
    (void)gt.init(d12.Get(), queue.Get());
    chkdev("after gt.init");
    Telemetry tel{};
    // MGPU_LOG_DIR：所有运行产物落到独立测试目录（不污染游戏目录）。
    char log_dir[MAX_PATH]{};
    const bool has_log_dir = GetEnvironmentVariableA("MGPU_LOG_DIR", log_dir, MAX_PATH) > 0 &&
                             log_dir[0] != '\0';
    auto log_path = [&](const char* name, char* out, size_t cap) {
        if (has_log_dir) {
            const char* sep = (log_dir[strlen(log_dir) - 1] == '\\' || log_dir[strlen(log_dir) - 1] == '/')
                                  ? "" : "\\";
            std::snprintf(out, cap, "%s%s%s", log_dir, sep, name);
        } else {
            std::snprintf(out, cap, "%s", name);
        }
    };
    char metrics_path[MAX_PATH * 2]{}, events_path[MAX_PATH * 2]{};
    log_path("mgpu_consumer_metrics.jsonl", metrics_path, sizeof(metrics_path));
    log_path("mgpu_consumer_events.jsonl", events_path, sizeof(events_path));
    std::FILE* mj = std::fopen(metrics_path, "w");
    const uint64_t sess = (static_cast<uint64_t>(GetCurrentProcessId()) << 32) ^
                          static_cast<uint64_t>(GetTickCount64() | 1ull);

    ComPtr<IDXGIFactory2> factory;
    { ComPtr<IDXGIFactory1> f1; CreateDXGIFactory1(IID_PPV_ARGS(&f1)); f1.As(&factory); }
    DXGI_SWAP_CHAIN_DESC1 scd{};
    scd.Width = W; scd.Height = H; scd.Format = DXGI_FORMAT_R10G10B10A2_UNORM;   // XeFG only accepts HDR10
    scd.SampleDesc.Count = 1; scd.BufferUsage = DXGI_USAGE_RENDER_TARGET_OUTPUT;
    scd.BufferCount = 4; scd.SwapEffect = DXGI_SWAP_EFFECT_FLIP_DISCARD;
    // 每批 k 帧会在一次 Present 里全部入队；BufferCount 只比 k 大 1 时队列永远贴满，
    // Present 就会阻塞到有 buffer 空出来（实测 present 平均 7~8ms≈一个 vblank，
    // pslow 60%+，sync=0+ALLOW_TEARING 也救不了——阻塞来自 buffer 可用性）。
    // 注意：XeFG 的 desc 路线实测不接受 >4（BufferCount=6 时 Present 直接
    // DEVICE_REMOVED 0x887A0005），所以默认回到 4；MGPU_SWAP_BUFFERS 仅供实验。
    {
        const char* bs = std::getenv("MGPU_SWAP_BUFFERS");
        int b = (bs != nullptr) ? std::atoi(bs) : 4;
        if (b < 3) { b = 3; }
        if (b > 8) { b = 8; }
        scd.BufferCount = static_cast<UINT>(b);
    }
    // BufferCount=2 只够 2x：3x/4x 时一批 k 帧还在扫描，下一批就进来，
    // 合成器会合并掉其中一帧（RTSS 比 OSD 低 5–10Hz、连续微顿）。至少 k+1。
    scd.AlphaMode = DXGI_ALPHA_MODE_IGNORE;
    ComPtr<IDXGISwapChain1> swap;
    ComPtr<IDXGISwapChain3> swap3;
    // 交换链由 XeFG 按 desc 自建（Desc 路线）；这里不再自建。

    ComPtr<ID3D11Device> d11; ComPtr<ID3D11DeviceContext> d11ctx;
    // ★ 必须建在**与 D3D12 同一个 adapter** 上（老消费者 030_devices_capture_fg.inc:204
    //   也是这么做的）。用默认适配器时 D3D11 可能落在另一块卡上，而颜色共享纹理是
    //   D3D12 那侧打开的 —— 往跨适配器共享面里 CopyResource 会直接把 GPU 打挂
    //   （实测 Present 返回 0x887A0005 DEVICE_REMOVED）。
    {
        UINT flags11 = D3D11_CREATE_DEVICE_BGRA_SUPPORT;
        if (d3d_debug) { flags11 |= D3D11_CREATE_DEVICE_DEBUG; }
        const HRESULT h11 = D3D11CreateDevice(pick.Get(), D3D_DRIVER_TYPE_UNKNOWN, nullptr,
                                              flags11, nullptr, 0,
                                              D3D11_SDK_VERSION, &d11, nullptr, &d11ctx);
        if (FAILED(h11)) {
            std::printf("[dev] D3D11CreateDevice(adapter %d) failed hr=0x%08lX\n",
                        pick_index, static_cast<unsigned long>(h11));
            return 3;
        }
        std::printf("[dev] d3d11 device on adapter %d\n", pick_index);
        std::fflush(stdout);
    }

    const bool force_1x = mgpu::env_flag_value(std::getenv("MGPU_FORCE_1X"), false);
    // 呈现节拍（旧版 v0.1.176 结论）：VRR 下必须用 **SyncInterval=1**。
    // 理由（legacy 注释）：sync=0 允许一批 k 帧在同一个 vblank 内连提，
    // 合成器只显示其中 1 帧（实测 sync_qpc 差 16.5ms/2 帧、mean_vb 2.0→2.37），
    // 这就是“帧数够但持续卡顿”的来源。sync=1 让每个 Present 等自己的 vblank。
    // MGPU_PRESENT_SYNC=0 可显式 A/B 回无同步（需 ALLOW_TEARING）。
    const bool uncapped_present = mgpu::env_flag_value(std::getenv("MGPU_UNCAPPED_PRESENT"), false);
    // 实测：sync=1 在 XeFG 代理链上让 Present 阻塞 2~4ms、out 掉到 88~105（x3），
    // 与旧版注释的“合并”问题相反——那条结论针对旧版的“一 Present 一帧”形态。
    // 所以默认回到 sync=0（需 tearing）；MGPU_PRESENT_SYNC=1 可显式 A/B。
    uint32_t pres_sync = 0;
    {
        const char* ps = std::getenv("MGPU_PRESENT_SYNC");
        if (ps != nullptr) { pres_sync = (ps[0] == '1') ? 1u : 0u; }
    }
    // reuse-fill 已移除：它会把“重复对”混进输出，且在 x3 下干扰节奏。
    // OptiScaler 的形态就是“来帧即 Present + 真实间隔”，不做补帧。
    const bool reuse_fill_enabled = false;
    // 呈现驱动：默认 arrival（来帧即 Present，OptiScaler/单卡形态）；
    // MGPU_PACING=grid 才回到累计网格（仅用于 A/B 取证）。
    bool arrival_pacing = true;
    {
        const char* pm = std::getenv("MGPU_PACING");
        if (pm != nullptr && pm[0] == 'g') { arrival_pacing = false; }
    }
    {
        const char* pm = std::getenv("MGPU_PACING");
        if (pm != nullptr && pm[0] == 'a') { arrival_pacing = true; }
    }
    (void)uncapped_present;
    // D 来源：raw = 本批真实输入间隔（producer qpc 差）；ema = 平滑估计。
    bool d_mode_raw = true;
    {
        const char* dm = std::getenv("MGPU_D_MODE");
        if (dm != nullptr && (dm[0] == 'e' || dm[0] == '0')) { d_mode_raw = false; }
    }
    bool tearing_ok = false;
    {
        ComPtr<IDXGIFactory5> f5;
        if (factory != nullptr && SUCCEEDED(factory.As(&f5)) && f5 != nullptr) {
            BOOL ok = FALSE;
            if (SUCCEEDED(f5->CheckFeatureSupport(DXGI_FEATURE_PRESENT_ALLOW_TEARING,
                                                  &ok, sizeof(ok)))) {
                tearing_ok = (ok != FALSE);
            }
        }
    }
    if (pres_sync == 0u && !tearing_ok) { pres_sync = 1u; }   // 不支持 tearing 就回同步
    if (pres_sync == 0u) { scd.Flags |= DXGI_SWAP_CHAIN_FLAG_ALLOW_TEARING; }
    std::printf("[pres] sync=%u tearing_supported=%d buffers=%u\n", pres_sync,
                tearing_ok ? 1 : 0, scd.BufferCount);
    std::fflush(stdout);
    // 让窗口“真正由 XeFG 呈现”的实验开关：FG 生效时用 DWM cloak 把游戏窗口隐藏，
    // 只留我们这条 XeFG flip 链（DWM 才可能走 independent flip / MPO）。
    // 注意：cloak 可能让 WGC 抓到黑帧（颜色会变黑），所以默认关，仅用于时序 A/B。
    const bool cloak_game = mgpu::env_flag_value(std::getenv("MGPU_CLOAK_GAME"), false);
    // ★ 2026-12-20：HUDless/UI 默认关闭（性价比过低）。
    const bool tag_hudless = mgpu::env_flag_value(std::getenv("MGPU_TAG_HUDLESS"), false);
    const bool sink_probe = mgpu::env_flag_value(std::getenv("MGPU_SINK_PROBE"), false);
    // backbuffer tag 形态：默认显式给资源（老内核的 null-resource 形态在真机上会让
    // libxess_fg 崩/设备移除，见 tag_backbuffer_rect 注释）。
    const bool bb_tag_null = mgpu::env_flag_value(std::getenv("MGPU_BB_TAG_NULL"), false);
    const bool empty_frame = mgpu::env_flag_value(std::getenv("MGPU_EMPTY_FRAME"), false);
    const bool no_present = mgpu::env_flag_value(std::getenv("MGPU_NO_PRESENT"), false);
    const bool no_colour = mgpu::env_flag_value(std::getenv("MGPU_NO_COLOUR"), false);
    const bool no_colour_use = mgpu::env_flag_value(std::getenv("MGPU_NO_COLOUR_USE"), false);
    const bool no_colour_copy = mgpu::env_flag_value(std::getenv("MGPU_NO_COLOUR_COPY"), false);
    // 4K WGC 回读探针（诊断用）：会造成周期性卡顿，默认关。
    const bool wgc_probe = mgpu::env_flag_value(std::getenv("MGPU_WGC_PROBE"), false);
    // OSD：默认开；MGPU_NO_OSD=1 可完全关掉做 A/B（分层窗口每次重画都会让 DWM 重组）。
    const bool osd_on = !mgpu::env_flag_value(std::getenv("MGPU_NO_OSD"), false);
    uint32_t osd_ms = 1000u;
    if (const char* e = std::getenv("MGPU_OSD_MS")) {
        const int v = std::atoi(e);
        if (v >= 200 && v <= 5000) { osd_ms = static_cast<uint32_t>(v); }
    }

    chkdev("before colour bridge");
    mgpu::fg::ColourBridge colour;
    if (no_colour) {
        std::printf("[diag] MGPU_NO_COLOUR=1 -> colour bridge skipped\n");
        std::fflush(stdout);
    } else if (!colour.init(d12.Get(), d11.Get(), W, H)) {
        std::printf("colour bridge failed\n"); return 3;
    }
    // 颜色模式：WGC 给的是 FP16 scRGB（线性光），SDR 桌面必须做 线性->sRGB，
    // 否则线性值被当成编码值显示 —— 就是之前"发灰发白"的原因。
    // 0 = 直通, 1 = 线性->PQ(HDR10), 2 = 线性->sRGB(SDR)
    uint32_t colour_mode = hdr_output ? 1u : 2u;
    if (const char* em = std::getenv("MGPU_COLOUR_MODE"); em != nullptr && em[0] != '\0') {
        colour_mode = static_cast<uint32_t>(std::atoi(em));
    }
    colour.set_mode(colour_mode);
    std::printf("[colour] mode=%u (%s)\n", colour_mode,
                colour_mode == 1u ? "linear->PQ (HDR10)"
                                  : (colour_mode == 2u ? "linear->sRGB (SDR)" : "passthrough"));
    std::fflush(stdout);
    if (!no_colour) {
        // 一次建好：尺寸 = 抓取的**物理**像素。进程已经是 per-monitor DPI 感知
        // （见 main 开头的 SetProcessDpiAwarenessContext），GetClientRect 给的就是
        // 物理像素，**不能再乘缩放**（会变成 4800x2700）。
        RECT cr{};
        if (game != nullptr) { GetClientRect(game, &cr); }
        else { cr.right = GetSystemMetrics(SM_CXSCREEN); cr.bottom = GetSystemMetrics(SM_CYSCREEN); }
        const uint32_t cw = static_cast<uint32_t>(cr.right - cr.left);
        const uint32_t ch = static_cast<uint32_t>(cr.bottom - cr.top);
        std::printf("[size] colour source %ux%u (client %ldx%ld, dpi=%u aware)\n",
                    cw, ch, static_cast<long>(cr.right - cr.left),
                    static_cast<long>(cr.bottom - cr.top),
                    (game != nullptr) ? GetDpiForWindow(game) : 96u);
        std::fflush(stdout);
        chkdev("before colour ensure");
        const bool ok_ensure = (cw >= 8u && ch >= 8u) &&
            colour.ensure(cw, ch, DXGI_FORMAT_R16G16B16A16_FLOAT);
        if (!ok_ensure && infoq != nullptr) {
            const UINT64 nmsg = infoq->GetNumStoredMessagesAllowedByRetrievalFilter();
            for (UINT64 im = 0; im < nmsg && im < 8; ++im) {
                SIZE_T len = 0;
                if (FAILED(infoq->GetMessage(im, nullptr, &len)) || len == 0) { continue; }
                std::vector<char> b(len);
                auto* m = reinterpret_cast<D3D12_MESSAGE*>(b.data());
                if (FAILED(infoq->GetMessage(im, m, &len))) { continue; }
                std::printf("[dbg] sev=%d %.*s\n", static_cast<int>(m->Severity),
                            static_cast<int>(m->DescriptionByteLength), m->pDescription);
            }
            std::fflush(stdout);
        }
        if (!ok_ensure) {
            std::printf("colour bridge ensure failed\n");
            return 3;
        }
    }
    chkdev("after colour ensure");
    // MV/Depth 上采样：输出 4K、渲染 1440p 时必须先把这一对重采样到输出尺寸
    mgpu::fg::MvDepthUpscale upscale;
    if (!upscale.init(d12.Get(), W, H)) {
        std::printf("[upscale] init failed -> MV/Depth 尺寸与输出不一致时 XeFG 会拒绝\n");
    }
    // 双缓冲：准备队列在写 A 的同时，上一帧可能还在被 XeFG 读 B（旧版的双 sink 思路）。
    mgpu::fg::MvDepthUpscale upscale_alt;
    (void)upscale_alt.init(d12.Get(), W, H);
    uint32_t up_toggle = 0u;

    if (diag_init_only) {
        std::printf("[diag] init-only mode: colour bridge done, exiting\n");
        std::fflush(stdout);
        return 0;
    }

    mgpu::fg::HudlessReconstruct hudless_rec;
    if (!hudless_rec.init(d12.Get(), W, H)) {
        std::printf("[hudless] reconstruct init failed (patch path off)\n");
    }


    // OSD：独立分层窗口（位置/重画都由块 24 的纯策略决定，见 osd_anchor /
    // osd_needs_redraw）；文本/位置没变就不 blit，避免 DWM 重组打断翻转。
    HWND   osd = nullptr;
    mgpu::fg::OsdRedrawState osd_state;
    double osd_last_ms = -1e9;
    double maint_last_ms = -1e9;    // 叠加窗口维护节流
    mgpu::fg::RectI overlay_rect{}; // 叠加窗口当前矩形（跟随游戏客户区）

    XessFgBackend fg;
    XessFgInitDesc fd;
    fd.device = d12.Get(); fd.command_queue = queue.Get();
    fd.hwnd = win; fd.factory = factory.Get();
    fd.swapchain_desc = &scd; fd.fullscreen_desc = nullptr;
    fd.depth_inverted = true;   // CP2077 反向 Z
    fd.max_interpolated = 0xFFFFFFFFu;   // USE_MAX_SUPPORTED（库自报最大值）
    if (!fg.init(fd)) { std::printf("fg init failed\n"); return 4; }
    int overlay_x = 0, overlay_y = 0;
    // 交换链已经建好 —— 现在才把窗口显示出来（无边框置顶）。
    // 位置跟随**所选适配器自己的输出**：跨适配器的 CreateSwapChainForHwnd 会 E_ACCESSDENIED，
    // 所以 XeFG 跑在哪块卡，overlay 就必须显示在那块卡驱动的显示器上。
    {
        int ox = 0, oy = 0;
        bool placed = false;
        if (pick != nullptr) {
            for (UINT o = 0; !placed; ++o) {
                ComPtr<IDXGIOutput> op;
                if (pick->EnumOutputs(o, &op) == DXGI_ERROR_NOT_FOUND) { break; }
                DXGI_OUTPUT_DESC od{};
                if (FAILED(op->GetDesc(&od)) || !od.AttachedToDesktop) { continue; }
                ox = od.DesktopCoordinates.left; oy = od.DesktopCoordinates.top;
                placed = true;
            }
        }
        if (!placed) {
            HMONITOR mon = MonitorFromWindow(game, MONITOR_DEFAULTTOPRIMARY);
            MONITORINFO mi{}; mi.cbSize = sizeof(mi);
            if (GetMonitorInfoW(mon, &mi)) { ox = mi.rcMonitor.left; oy = mi.rcMonitor.top; }
        }
        overlay_x = ox; overlay_y = oy;
        show_overlay(win, ox, oy, W, H, game);
        overlay_rect = mgpu::fg::RectI{ ox, oy, static_cast<int32_t>(W), static_cast<int32_t>(H) };
        std::printf("[win] overlay shown at %d,%d %ux%u (adapter %d, after swapchain)\n",
                    ox, oy, W, H, pick_index);
        std::fflush(stdout);
    }
    {
        IDXGISwapChain* proxy = fg.proxy_swapchain();
        if (!proxy) { std::printf("fg: no proxy swapchain\n"); return 4; }
        ComPtr<IDXGISwapChain1> s1;
        if (FAILED(proxy->QueryInterface(IID_PPV_ARGS(&s1)))) {
            std::printf("fg: proxy QI failed\n"); return 4;
        }
        swap = s1;
        swap.As(&swap3);
        // 旧版默认 --latency 1；但“一次 Present 交付 k 帧 + latency=1”会把队列压到
        // 没有余量 → Present 阻塞 k 个 vblank（实测 present 8~11ms、x3 掉到 88~105）。
        // 默认不设置（=DXGI 默认），MGPU_MAX_LATENCY=N 才显式设置做 A/B。
        ComPtr<IDXGISwapChain2> sc2;
        const char* ml = std::getenv("MGPU_MAX_LATENCY");
        const int lat_n = (ml != nullptr) ? std::atoi(ml) : 0;
        if (lat_n > 0 && SUCCEEDED(swap.As(&sc2)) && sc2 != nullptr) {
            const HRESULT hl = sc2->SetMaximumFrameLatency(static_cast<UINT>(lat_n));
            std::printf("[swap] SetMaximumFrameLatency(%d) hr=0x%08lX\n", lat_n,
                        static_cast<unsigned long>(hl));
            std::fflush(stdout);
        } else {
            std::printf("[swap] SetMaximumFrameLatency(default, not forced)\n");
            std::fflush(stdout);
        }
    }
    // 当前 vblank（含 VRR 拉伸）：GetFrameStatistics 两次 SyncQPCTime/SyncRefreshCount
    // 之差。失败就退回标称 vb_ms。用它算“上一批 k 帧占掉的真实时间”，
    // 下一批不能早于它 —— 这样欠供时让面板拉伸吸收，而不是硬套标称网格。
    double vb_est_ms = 8.333;   // 先给标称值；vb_ms 算出来后覆盖
    LARGE_INTEGER fs_sync{};
    UINT fs_count = 0;
    UINT last_flip_count = 0;       // GetFrameStatistics 的 SyncRefreshCount（真实 flip 计数）
    double last_flip_t = -1e9;
    double real_out_hz = 0.0;       // 实际 flip 速率（OSD/metrics 用，和 RTSS 对齐）
    auto refresh_vb_est = [&]() {
        if (!swap) { return; }
        LARGE_INTEGER qf{};
        if (QueryPerformanceFrequency(&qf) == FALSE || qf.QuadPart == 0) { return; }
        DXGI_FRAME_STATISTICS fs{};
        if (FAILED(swap->GetFrameStatistics(&fs))) { return; }
        if (fs_count != 0u && fs.SyncRefreshCount > fs_count && fs_sync.QuadPart != 0) {
            const LONGLONG d = fs.SyncQPCTime.QuadPart - fs_sync.QuadPart;
            const UINT n = fs.SyncRefreshCount - fs_count;
            if (d > 0 && n > 0) {
                const double e = static_cast<double>(d) * 1000.0 /
                                 static_cast<double>(qf.QuadPart) / static_cast<double>(n);
                if (e > 2.0 && e < 40.0) { vb_est_ms = e; }
            }
        }
        fs_sync = fs.SyncQPCTime;
        fs_count = fs.SyncRefreshCount;
    };
    // 最终画面的颜色空间：本机桌面是 SDR，链路是 R10G10B10A2，显式声明 sRGB(2.2)/709，
    // 否则 DWM 会按链的默认色彩空间做一次转换，颜色会偏。
    if (swap3 != nullptr) {
        const DXGI_COLOR_SPACE_TYPE cs = (colour_mode == 1u)
            ? DXGI_COLOR_SPACE_RGB_FULL_G2084_NONE_P2020
            : DXGI_COLOR_SPACE_RGB_FULL_G22_NONE_P709;
        if (SUCCEEDED(swap3->SetColorSpace1(cs))) {
            std::printf("[out] colour space = %s\n",
                        (colour_mode == 1u) ? "RGB_FULL_G2084_NONE_P2020 (HDR10)"
                                            : "RGB_FULL_G22_NONE_P709 (SDR)");
        }
        std::fflush(stdout);
    }
    // OSD 分层窗口：独立于交换链（不影响呈现）。位置由 osd_anchor 决定：
    // 默认贴游戏客户区左上角 + 8dp（与旧仓 070_osd.inc 一致）；MGPU_OSD_CORNER=bottom
    // 可改到左下角，方便和旧稿对照。
    osd = osd_on ? create_osd_window() : nullptr;
    overlay_hide_from_switcher(osd);
    const mgpu::fg::OsdCorner osd_corner =
        ([]() {
            const char* e = std::getenv("MGPU_OSD_CORNER");
            return (e != nullptr && std::strcmp(e, "bottom") == 0)
                       ? mgpu::fg::OsdCorner::BottomLeft
                       : mgpu::fg::OsdCorner::TopLeft;
        })();
    // 不在 init 后立刻 SetEnabled(1)：老消费者是 init 先关、首个 publication 后再开
    // （加载期无 producer 数据就开会出问题，040_cadence.inc:1407 有记录）。


    // colour.sink 回读探针（诊断黑屏用，默认关闭：额外提交+回读会打挂设备）。
    BbProbe bb_probe;
    if (sink_probe && !bb_probe.init(d12.Get(), 320, 180)) {
        std::printf("[sink] probe init failed\n");
        std::fflush(stdout);
    }
    if (force_1x) { std::printf("[diag] MGPU_FORCE_1X=1 -> XeFG 关闭，纯直通呈现\n"); std::fflush(stdout); }
    std::printf("[diag] tag_hudless=%d\n", tag_hudless ? 1 : 0);
    std::fflush(stdout);

    XmConsumer ring;
    // 26_CONSUMER_V2 §26.12：`MGPU_ACQUIRE_FIFO=1` 时按 key 递增取（等价 acquire_next()），
    // 默认 0 = v1 的“取最新”。只影响取下一条的策略，不动任何呈现逻辑。
    ring.set_fifo(mgpu::env_flag_value(std::getenv("MGPU_ACQUIRE_FIFO"), false));
    std::printf("[acq] mode=%s\n", ring.fifo() ? "fifo(oldest)" : "newest(v1)");
    std::fflush(stdout);
    std::printf("[wait] producer xm v1 mapping '%s' (needs game with DLSS Frame Generation ON)...\n",
                xm::kName);
    std::fflush(stdout);
    for (int i = 0; i < 1800 && !ring.init(d12.Get()); ++i) {
        MSG m{};
        while (PeekMessageW(&m, nullptr, 0, 0, PM_REMOVE)) { TranslateMessage(&m); DispatchMessageW(&m); }
        if (i % 20 == 0) { std::printf("[wait] xm producer not ready ... %ds\n", i / 10); std::fflush(stdout); }
        Sleep(100);
    }
    if (ring.slots() == 0u) {
        std::printf("xm producer not ready: ensure game running with DLSS Frame Generation = ON\n");
        return 5;
    }
    // 输入准备：MV/depth 拷贝走独立 compute 队列（旧版 --input-copy-queue）。
    // 必须在 ring 就绪之后定义（要读 producer 的 fence）。
    auto prep_inputs = [&](uint32_t slot, uint32_t& out_up_idx) -> uint64_t {
        out_up_idx = 0xFFFFFFFFu;
        if (!input_q_on || prep_q == nullptr || prep_fence == nullptr) { return 0ull; }
        const uint32_t i = prep_i; prep_i = (prep_i + 1u) % kPrepRing;
        if (prep_ring_val[i] != 0ull && prep_fence->GetCompletedValue() < prep_ring_val[i]) {
            for (int spin = 0; spin < 20000 && prep_fence->GetCompletedValue() < prep_ring_val[i];
                 ++spin) { YieldProcessor(); }
            if (prep_fence->GetCompletedValue() < prep_ring_val[i]) { return 0ull; }
        }
        prep_alloc[i]->Reset();
        prep_list[i]->Reset(prep_alloc[i].Get(), nullptr);
        if (ring.fence(slot) != nullptr && ring.fence_value(slot) != 0ull) {
            prep_q->Wait(ring.fence(slot), ring.fence_value(slot));
        }
        (void)ring.copy_to_local(slot, prep_list[i].Get());
        // 上采样也在准备队列里做（旧版 --upsample 也在同一 list）。
        {
            ID3D12Resource* mv_l = ring.mv_local_at(slot);   // ★ 每槽一份
            ID3D12Resource* dp_l = ring.depth_local_at(slot);
            if (mv_l != nullptr && dp_l != nullptr) {
                const D3D12_RESOURCE_DESC md = mv_l->GetDesc();
                if (md.Width != W || md.Height != H) {
                    const uint32_t idx = up_toggle & 1u;
                    up_toggle ^= 1u;
                    mgpu::fg::MvDepthUpscale& u = (idx == 0u) ? upscale : upscale_alt;
                    if (u.ready()) {
                        const D3D12_RESOURCE_DESC dd = dp_l->GetDesc();
                        u.record(prep_list[i].Get(), mv_l, static_cast<uint32_t>(md.Width),
                                 static_cast<uint32_t>(md.Height), dp_l,
                                 static_cast<uint32_t>(dd.Width),
                                 static_cast<uint32_t>(dd.Height));
                        out_up_idx = idx;
                    }
                }
            }
        }
        prep_list[i]->Close();
        ID3D12CommandList* pl[1] = { prep_list[i].Get() };
        prep_q->ExecuteCommandLists(1, pl);
        const uint64_t v = ++prep_val;
        prep_q->Signal(prep_fence.Get(), v);
        prep_ring_val[i] = v;
        return v;
    };

    // 共享 DfSync：消费者拥有 pace（producer 只读）。
    // P1-4：flavor 统一为 magic^version，并**校验**（12.6 决策 4）。
    HANDLE sync_map = OpenFileMappingW(FILE_MAP_ALL_ACCESS, FALSE, mgpu::kDfSyncName);
    bool sync_created = false;
    if (sync_map == nullptr) {
        sync_map = CreateFileMappingW(INVALID_HANDLE_VALUE, nullptr, PAGE_READWRITE, 0,
                                      mgpu::kDfSyncBytes, mgpu::kDfSyncName);
        sync_created = (sync_map != nullptr);
    }
    mgpu::DfSync* sync = nullptr;
    if (sync_map) {
        sync = static_cast<mgpu::DfSync*>(
            MapViewOfFile(sync_map, FILE_MAP_ALL_ACCESS, 0, 0, mgpu::kDfSyncBytes));
    }
    if (sync != nullptr) {
        const uint32_t want_flavor = mgpu::kDfSyncMagic ^ mgpu::kDfSyncVersion;
        if (sync_created) {
            sync->magic = mgpu::kDfSyncMagic;
            sync->version = mgpu::kDfSyncVersion;
            sync->flavor = want_flavor;
            sync->generation = 1u;
            sync->consumer_pid = GetCurrentProcessId();
        } else if (sync->magic != mgpu::kDfSyncMagic ||
                   sync->version != mgpu::kDfSyncVersion ||
                   sync->flavor != want_flavor) {
            std::printf("[sync] flavor/version mismatch (magic=%08x ver=%u flavor=%08x): pace disabled\n",
                        sync->magic, sync->version, sync->flavor);
            std::fflush(stdout);
            UnmapViewOfFile(sync); sync = nullptr;
        } else {
            sync->consumer_pid = GetCurrentProcessId();
        }
        // 26_CONSUMER_V2 §26.5：能力位先于任何帧置上（生产者据此才启用 credit）。
        // 注意 sync 可能因 flavor/version 不匹配被上面置空（此时不写、不崩）。
        if (credit_on && sync != nullptr) {
            sync->df_credit_flags = mgpu::kDfCreditPresented;
            std::printf("[credit] consumer publishes df_presented_seq (MGPU_CREDIT=1)\n");
            std::fflush(stdout);
        }
    }
    // MGPU_PACE 按值解析（20.3）：未设/空 = 开；0/off/false/no = 关。
    const bool pace_on = mgpu::env_flag_value(std::getenv("MGPU_PACE"), true);
    uint32_t pace_k = 2u, pace_hz = 240u;
    if (const char* e = std::getenv("MGPU_K")) { pace_k = static_cast<uint32_t>(std::atoi(e)); }
    if (const char* e = std::getenv("MGPU_REFRESH_HZ")) { pace_hz = static_cast<uint32_t>(std::atoi(e)); }

    // 相机约定开关（真机现场切换，无需重编）：
    //   MGPU_TRANSPOSE=1（源列优先）、MGPU_JITTER_SIGN=-1、MGPU_JITTER_SCALE=1、MGPU_MV_SIGN=-1
    XefgConstConfig xcfg{};
    if (mgpu::env_flag_value(std::getenv("MGPU_TRANSPOSE"), false)) { xcfg.transpose = true; }
    if (const char* e = std::getenv("MGPU_JITTER_SIGN")) {
        const float s = static_cast<float>(std::atof(e)); xcfg.jitter_sign_x = s; xcfg.jitter_sign_y = s;
    }
    if (const char* e = std::getenv("MGPU_JITTER_SCALE")) { xcfg.jitter_scale = static_cast<float>(std::atof(e)); }
    if (const char* e = std::getenv("MGPU_MV_SIGN")) {
        const float s = static_cast<float>(std::atof(e)); xcfg.mv_sign_x = s; xcfg.mv_sign_y = s;
    }

    MetricSink sink(8u, 1000000ull);
    std::FILE* mf = std::fopen(metrics_path, "w");
    std::FILE* ev_file = std::fopen(events_path, "w");
    MetricWriter writer(sink, mf, 100u);
    writer.start();

    ConsumerConfig cfg{};
    cfg.c_hz = static_cast<double>(pace_hz ? pace_hz : 120u);
    cfg.refresh_hz = pace_hz ? pace_hz : 120u;
    cfg.kmin = 2u; cfg.kmax = 4u;   // I3 / 18.8：kmin=2（1X 是独立时态，不是 k=1）
    ConsumerRuntime rt(ring, fg, &sink, cfg);
    WgcCapture cap;
    if (!cap.init(game, d11.Get())) { std::printf("wgc init failed\n"); return 6; }
    std::printf("[wgc] capture %ux%u (physical)\n", cap.width(), cap.height());
    std::fflush(stdout);
    // 采集亮度探针：把 WGC 纹理读回采样，确认“采到的是不是黑帧”。
    auto probe_mean = [&](ID3D11Texture2D* tex) -> double {
        if (tex == nullptr || d11ctx == nullptr) { return -1.0; }
        D3D11_TEXTURE2D_DESC td{}; tex->GetDesc(&td);
        td.Usage = D3D11_USAGE_STAGING; td.BindFlags = 0;
        td.CPUAccessFlags = D3D11_CPU_ACCESS_READ; td.MiscFlags = 0;
        ComPtr<ID3D11Texture2D> st;
        if (FAILED(d11->CreateTexture2D(&td, nullptr, &st)) || !st) { return -1.0; }
        d11ctx->CopyResource(st.Get(), tex);
        D3D11_MAPPED_SUBRESOURCE m{};
        if (FAILED(d11ctx->Map(st.Get(), 0, D3D11_MAP_READ, 0, &m))) { return -1.0; }
        double sum = 0.0; long n = 0;
        const uint8_t* base = static_cast<const uint8_t*>(m.pData);
        for (UINT y = 0; y < td.Height; y += 64) {
            const uint32_t* row = reinterpret_cast<const uint32_t*>(base + static_cast<size_t>(y) * m.RowPitch);
            for (UINT x = 0; x < td.Width; x += 64) {
                const uint32_t v = row[x];
                sum += ((v >> 16) & 0xFF) + ((v >> 8) & 0xFF) + (v & 0xFF);
                n += 3;
            }
        }
        d11ctx->Unmap(st.Get(), 0);
        return (n > 0) ? (sum / static_cast<double>(n)) : -1.0;
    };
    uint64_t probe_n = 0;
    double probe_last = -1.0;


    std::printf("consumer up: %ux%u slots=%u\n", W, H, ring.slots());

    LARGE_INTEGER fq{}, t0{};
    QueryPerformanceFrequency(&fq); QueryPerformanceCounter(&t0);
    auto now_ms = [&]() {
        LARGE_INTEGER n{}; QueryPerformanceCounter(&n);
        return static_cast<double>(n.QuadPart - t0.QuadPart) * 1000.0 / static_cast<double>(fq.QuadPart);
    };
    HiResWait waitq;
    waitq.init(fq.QuadPart, t0.QuadPart);
    std::printf("[wait] timer=%s\n", (waitq.timer != nullptr) ? "waitable" : "fallback(spin)");
    std::fflush(stdout);

    // P1-4 过渡：先发布一个**静态 pace**（k=pace_k、refresh=pace_hz），让 producer 的
    // 限帧器有合法输入（G1 验收 acc_p50≈tick）。真正的动态 (state,k,shift_gen) 由 P4-2 发布。
    if (sync != nullptr && pace_on) {
        LARGE_INTEGER qp{}; QueryPerformanceCounter(&qp);
        const uint64_t period_qpc = (pace_hz != 0u)
            ? static_cast<uint64_t>(fq.QuadPart) / static_cast<uint64_t>(pace_hz) : 0ull;
        mgpu::fg::publish_pace(*sync, mgpu::kDfStateRun, pace_k, pace_hz, period_qpc,
                               static_cast<uint64_t>(qp.QuadPart));
        std::printf("[pace] published k=%u hz=%u period_qpc=%llu\n", pace_k, pace_hz,
                    static_cast<unsigned long long>(period_qpc));
        std::fflush(stdout);
        // P4-5（I9）：k 所有权唯一 —— 发布版只有 df_k_from_w 能写 k。
        std::printf("[owner] k owner=df (sole controller; no --dyn-mfg/--interp-*/--df-beat)\n");
        std::fflush(stdout);
    }

    bool quit = false;
    // 消费端网格：tick = 1/C（120Hz -> 8.333ms）。真实输出由 Present 决定，
    // 这里只保证“每个 vblank 有机会呈现一次”。
    const double vb_ms = 1000.0 / static_cast<double>(pace_hz ? pace_hz : 120u);
    vb_est_ms = vb_ms;
    double next_vb = vb_ms;
    bool   wake_locked = false;   // 本轮已把 next_vb 设成 gate/重试点，末尾不要再加 vblank
    BatchSchedulerConfig scfg;
    scfg.c_max_hz = static_cast<double>(pace_hz ? pace_hz : 120u);
    scfg.c_min_hz = 48.0;
    scfg.kmin = 2u;
    BatchScheduler sched(scfg);
    uint32_t last_sched_k = 0;
    double   last_D_used_ms = 0.0;
    double   work_est_ms = 0.0;      // 仅诊断：本拍工作耗时（pr0 - 网格起点）
    double   grid_next_ms = 0.0;     // 累计网格：下一批最早起点（k·vblank）
    double last_pres_start_ms = -1.0;   // 上一批 Present 起点（frameRenderTime 用）
    double batch_interval_ms = 0.0;     // 诊断：accepted-to-accepted（仅参考）
    // 输入侧真实间隔（producer 的 qpc_ms，1ms 分辨率）。不能用我们自己的 present
    // 间隔做目标，否则会形成“越慢越慢”的正反馈（原版 v0.1.63 的教训）。
    uint64_t last_input_qpc = 0;
    uint64_t last_input_qpc_us = 0;   // 真实 QPC 微秒（优先于 1ms 的 qpc_ms）
    uint64_t last_presented_pub_us = 0;  // 上一张已 Present 的 publication 时间戳（算 D 用）
    double   input_interval_ms = 0.0;
    // 旧版 game_rate_span_*：用“时间跨度 / 发布计数跨度”估输入间隔，避免 1ms 量化噪声。
    // 注意样本必须是 **producer 发布计数**（不是我们 acquire 的帧）：否则会把自己的
    // 消费速率反馈进 D（实测 x3 锁到 29~31ms）。
    double   game_ts_ms[16]{};
    uint64_t game_pc[16]{};
    uint32_t game_ts_n = 0;
    uint64_t last_pub_count = 0;
    double   last_rate_t = -1e9;   // 每 250ms 用 frames_published 差分估输入速率
    auto note_game_ts = [&](double t_ms, uint64_t pc) {
        if (game_ts_n > 0u && (t_ms <= game_ts_ms[game_ts_n - 1u] || pc < game_pc[game_ts_n - 1u])) {
            game_ts_n = 0u;
        }
        if (game_ts_n < 16u) {
            game_ts_ms[game_ts_n] = t_ms; game_pc[game_ts_n] = pc; ++game_ts_n; return;
        }
        for (uint32_t i = 1; i < 16u; ++i) {
            game_ts_ms[i - 1u] = game_ts_ms[i]; game_pc[i - 1u] = game_pc[i];
        }
        game_ts_ms[15] = t_ms; game_pc[15] = pc;
    };
    auto game_span_interval_ms = [&]() -> double {
        if (game_ts_n < 8u) { return 0.0; }
        const double a = game_ts_ms[0], b = game_ts_ms[game_ts_n - 1u];
        const uint64_t pa = game_pc[0], pb = game_pc[game_ts_n - 1u];
        const double span = b - a;
        const uint64_t dpc = (pb >= pa) ? (pb - pa) : 0ull;
        if (span < 200.0 || dpc == 0ull) { return 0.0; }
        return span / static_cast<double>(dpc);
    };
    uint64_t pid = 1;
    uint64_t present_ct = 0;    // 真实 Present 次数（metrics/OSD 用，别用 ready_drop 冒充）
    uint32_t bb_n = 0;          // 回读探针节流
    uint32_t dbg_dumps = 0;     // 调试层消息打印次数
    uint32_t gb_n = 0;          // GetBuffer 失败日志节流
    // 交换链后备缓冲状态记录（GetBuffer 出来的缓冲初始即 PRESENT）。
    // 尺寸必须 >= BufferCount（MGPU_SWAP_BUFFERS 可调到 10），否则 idx 越界。
    D3D12_RESOURCE_STATES bb_state[16];
    for (int i = 0; i < 16; ++i) { bb_state[i] = D3D12_RESOURCE_STATE_PRESENT; }
    uint32_t last_slot = 0;
    bool     have_last = false;      // 已成功 Present 过至少一批（reuse-fill 的前提）
    unsigned diag_reuse = 0;         // 每秒 reuse 次数（诊断）
    ComPtr<ID3D12Resource> backbuf;
    uint32_t last_idx = 0xFFFFFFFFu;
    uint64_t diag_cap = 0;
    unsigned diag_ok = 0, diag_none = 0;   // 自检计数
    uint64_t tag_ok_ct = 0, tag_fail_ct = 0;
    double last_ctrl_t = -1e9, last_metric_t = -1e9, last_self_t = -1e9;
    double last_preslog_t = -1e9, last_taglog_t = -1e9;
    uint64_t mp_cap = 0, mp_exact = 0;      // metrics 窗口内配对率
    uint64_t pair_prev_cap = 0, pair_prev_exact = 0;  // OSD 窗口内配对率
    uint32_t gk = 2u;
    uint64_t ctrl_n = 0;
    MeasureWindow measure_win;      // 3 样本极差/中位 < 5%
    OutputStats  out_stats;         // P5-5：spacing/q_meas/CV/k_switches
    double   enter_measure_ms = 0.0;
    bool     size_event = true;     // 首拍：建立/重建尺寸 -> 进 MEASURE
    bool     size_event_pending = true;  // 首拍就喂给 FSM（否则要等 100ms 去抖）
    double   prev_t = 0.0;
    bool     colour_new = false;    // 本拍是否来了新的 WGC 颜色
    bool     colour_arrived = false;  // 自上次 Present 以来有新的 WGC 颜色（1X 的 frame_ready 用它）
    bool     colour_dirty = false;      // 有新 WGC 颜色尚未 convert
    bool     game_gone = false;     // 游戏窗口消失（走硬退出，跳过 XeFG 析构）
    double   last_pub_ms = -1e9;    // 上一次拿到新 publication 的时刻（菜单/加载 1X 兜底）
    struct PendingFrame { bool valid=false; uint32_t slot=0; uint64_t seq=0; uint32_t fid=0;
                          double input_dt_ms=0.0; uint64_t prep_val=0ull; uint32_t up_idx=0xFFFFFFFFu; };
    PendingFrame pend[4]{};
    int pend_n = 0;                 // 预取队列（Present 只按固定网格取队头）
    int pend_cap = 1;               // queue-depth：MGPU_PEND_DEPTH（1..4），默认 1
    {
        const char* ps = std::getenv("MGPU_PEND_DEPTH");
        if (ps != nullptr) {
            const int n = std::atoi(ps);
            if (n >= 1 && n <= 4) { pend_cap = n; }
        }
    }
    int pend_max_seen = 0;          // 每秒窗口内观察到的最大深度
    double lat_sum = 0.0, lat_max = 0.0;   // 输入(producer qpc) -> Present 的端到端延迟
    uint32_t lat_n = 0;
    double   perf_prev_vb = -1.0;   // 上一个 vblank 的时刻（[perf] 诊断）
    double   perf_loop_sum = 0.0, perf_heavy_sum = 0.0, perf_wait_sum = 0.0;
    double   perf_waitready_sum = 0.0, perf_present_sum = 0.0;
    double   perf_present_max = 0.0;
    uint32_t perf_present_slow = 0;   // Present > 3ms 的次数（XeFG 反压/GPU 卡顿）
    uint32_t perf_iter_n = 0;         // 每秒循环次数
    uint32_t perf_acq_n = 0;          // 每秒 acquire 成功次数
    uint32_t perf_pres_n = 0;         // 每秒真正 Present 次数
    uint32_t perf_skip_nobb = 0, perf_skip_colour = 0, perf_skip_fails = 0, perf_skip_nosdec = 0;
    double   out_rate_hz = 0.0;       // 真实 Present 次数×frames（和 RTSS 对齐，不用中位数）
    double   wait_err_sum = 0.0, wait_err_max = 0.0;   // 睡眠误差（实际醒来 - 目标）
    uint32_t wait_err_n = 0;
    double   gate_err_sum = 0.0, gate_err_max = 0.0;   // Present 起点 - gate
    uint32_t gate_err_n = 0;
    uint64_t pair_pc = 0, pair_pe = 0;                 // 上一秒 captured/exact
    uint32_t perf_n = 0;

    bool last_fg_active = false;
    bool gate_1x_state = false;
    bool gate_cand = false;
    double gate_cand_t = -1e9;
    while (!quit) {
        // P3-7：设备移除 -> 立刻硬退出（不产出垃圾数据）。
        if (d12 != nullptr && d12->GetDeviceRemovedReason() != S_OK) {
            std::printf("[fault] device removed -> exit\n");
            mgpu::fg::fr_detail::dred_report(d12.Get());
            std::fflush(stdout);
            break;
        }
        MSG msg{};
        while (PeekMessageW(&msg, nullptr, 0, 0, PM_REMOVE)) {
            if (msg.message == WM_QUIT) { quit = true; }
            TranslateMessage(&msg); DispatchMessageW(&msg);
        }

        // 抽干 WGC：颜色入桥 + 配对入队
        FrameArrival fa;
        while (cap.next(fa)) {
            if (!no_colour && !no_colour_copy) { colour.update(static_cast<ID3D11Texture2D*>(fa.native)); }
            rt.on_capture(fa.frame_id, fa.qpc_ms);
            colour_new = true;     // 有新颜色才值得在本 vblank 重画/呈现
            colour_arrived = true;
            colour_dirty = true;
            ++diag_cap;
            // 4K 回读探针默认关闭：每 120 帧一次 CreateTexture+Copy+Map 会造成周期性卡顿。
            if (wgc_probe && (++probe_n % 120ull) == 0ull) {
                probe_last = probe_mean(static_cast<ID3D11Texture2D*>(fa.native));
            }
        }
        // 提前 convert：颜色一到就转好（双 sink，不会覆盖上一帧在飞的输出）。
        // Present 前只剩“后缓冲拷贝 + tag”。
        if (early_convert && colour_dirty && !no_colour_use && colour.sink != nullptr) {
            col_alloc->Reset();
            col_list->Reset(col_alloc.Get(), nullptr);
            colour.convert(col_list.Get(), queue.Get());
            col_list->Close();
            ID3D12CommandList* cl0[1] = { col_list.Get() };
            queue->ExecuteCommandLists(1, cl0);
            colour_dirty = false;
            colour_new = false;
        }

        const double t = now_ms();
        ++perf_iter_n;
        // 每一轮都做预取/调度/Present：不能再挂在 8.33ms vblank 网格上。
        // 之前 `if (vb_due)` 包住整块，gate 恰好落在没有 tick 的空档时，
        // 这一批就要多等一个 vblank（实测 dt 27~33ms、out≈107）。
        const bool vb_due = true;
        if (vb_due) {
            if (perf_prev_vb >= 0.0) { perf_loop_sum += t - perf_prev_vb; ++perf_n; }
            perf_prev_vb = t;
            // 输入速率必须用 **producer 的发布计数**做差分：用我们自己的 acquire
            // 间隔会在“落后时一次拿到好几个输入”的情况下把 EMA 越拖越大（自锁）。
            if ((t - last_rate_t) >= 250.0) {
                const uint64_t pc = ring.published();
                note_game_ts(t, pc);
                const double dt = (t - last_rate_t) / 1000.0;
                if (last_rate_t > 0.0 && pc >= last_pub_count && dt > 0.05) {
                    const double inst = static_cast<double>(pc - last_pub_count) / dt;
                    if (inst >= 10.0 && inst <= 1000.0) {
                        const double iv = 1000.0 / inst;
                        // 卡顿（>1.5×当前 ema）不进入估计：一次 120ms 停顿会把 ema
                        // 拉到 20ms、D 拉到 20ms，之后输出就被压到 ~100Hz。
                        const bool outlier = (input_interval_ms > 1.0) &&
                                             (iv > input_interval_ms * 1.5);
                        if (!outlier) {
                            input_interval_ms = (input_interval_ms > 1.0)
                                ? (input_interval_ms * 0.8 + iv * 0.2) : iv;
                        }
                    }
                }
                last_pub_count = pc;
                last_rate_t = t;
            }
            // 跨度估计优先（量化噪声远小于单间隔 EMA）；样本不足时保留 EMA。
            {
                const double span_iv = game_span_interval_ms();
                if (span_iv > 1.0) { input_interval_ms = span_iv; }
            }
            uint32_t slot = last_slot, fid = 0;
            uint64_t cur_prep_val = 0ull;
            uint32_t cur_up_idx = 0xFFFFFFFFu;
            uint64_t seq = 0;
            // 预取：每个 vblank 把新 publication 收进 depth-2 小队列。Present 只按
            // **固定 k·vblank 网格**取队头 —— 这样 arrival 抖动/晚到不会推迟呈现，
            // 也不会出现“晚 1 个 vblank 就少一批”的 sync=1 丢帧（原版 v0.1.162/176）。
            while (pend_n < pend_cap) {
                uint32_t ps = 0; uint64_t pseq = 0; uint32_t pfid = 0;
                if (!ring.acquire_any(ps, pseq, pfid)) { break; }
                const uint64_t q = ring.frame_qpc_ms(ps);
                const uint64_t qu = ring.frame_qpc_us(ps);
                // 真实值模式：D 用**相邻两次 publication** 的真实 QPC 差（不采样、不平滑）。
                double dt_in = 0.0;
                {
                    const uint64_t prev_us = ring.frame_qpc_us_by_key(pseq - 1ull);
                    if (qu != 0ull && prev_us != 0ull && qu > prev_us) {
                        const double d = static_cast<double>(qu - prev_us) / 1000.0;
                        if (d > 1.0 && d < 200.0) { dt_in = d; }
                    }
                }
                if (q != 0ull) { last_input_qpc = q; }
                if (qu != 0ull) { last_input_qpc_us = qu; }
                ++perf_acq_n;
                pend[pend_n].valid = true;
                pend[pend_n].slot = ps; pend[pend_n].seq = pseq; pend[pend_n].fid = pfid;
                pend[pend_n].input_dt_ms = dt_in;
                {
                    uint32_t ui = 0xFFFFFFFFu;
                    pend[pend_n].prep_val = prep_inputs(ps, ui);
                    pend[pend_n].up_idx = ui;
                }
                ++pend_n;
                last_pub_ms = now_ms();
            }
            if (pend_n > pend_max_seen) { pend_max_seen = pend_n; }
            bool have = false;
            bool reuse_frame = false;   // 本拍没有新输入 -> 复用上一批（reuse-fill）
            double cur_input_dt = 0.0;
            uint32_t idx = swap3 ? swap3->GetCurrentBackBufferIndex() : 0u;
            if (idx >= 16u) { idx = 0u; }   // 防御：不应发生（BufferCount<=10）
            if (idx != last_idx || !backbuf) {
                backbuf.Reset();
                const HRESULT gb = swap->GetBuffer(idx, IID_PPV_ARGS(&backbuf));
                if (FAILED(gb) || !backbuf) {
                    if ((gb_n++ % 60u) == 0u) {
                        std::printf("[bb] GetBuffer(%u) FAILED hr=0x%08lX ptr=%p\n", idx,
                                    static_cast<unsigned long>(gb),
                                    static_cast<void*>(backbuf.Get()));
                        std::fflush(stdout);
                    }
                } else if (gb_n < 4u) {
                    const D3D12_RESOURCE_DESC bd = backbuf->GetDesc();
                    std::printf("[bb] GetBuffer(%u) -> %p %llux%u fmt=%u\n", idx,
                                static_cast<void*>(backbuf.Get()),
                                static_cast<unsigned long long>(bd.Width), bd.Height,
                                static_cast<int>(bd.Format));
                    std::fflush(stdout);
                }
                ++gb_n;
                last_idx = idx;
            }

            // 诊断：每 60 拍量一次 colour.sink（BGRA8 -> R10 的 compute 输出）。
            // 默认关闭：额外的队列提交 + 回读在真机上会把设备打挂（实测 Present 得到
            // 0x887A0005 DEVICE_REMOVED）。诊断时 MGPU_SINK_PROBE=1 打开。
            if (sink_probe && colour.sink && (bb_n % 60u) == 0u) {
                const int sx = (W > 320u) ? static_cast<int>((W - 320u) / 2u) : 0;
                const int sy = (H > 180u) ? static_cast<int>((H - 180u) / 2u) : 0;
                const double sm = bb_probe.mean(queue.Get(), colour.sink.Get(), sx, sy,
                                                D3D12_RESOURCE_STATE_COMMON,
                                                D3D12_RESOURCE_STATE_COMMON);
                std::printf("[sink] colour-bridge out mean=%.1f (0=black, 255=white)\n", sm);
                std::fflush(stdout);
            }
            ++bb_n;

            if (prev_t > 0.0) {
                const double dt_us = (t - prev_t) * 1000.0;
                if (dt_us > 0.0) { tel.present_interval.add(static_cast<uint64_t>(dt_us)); }
            }
            prev_t = t;
            // 游戏侧 FG 门控（P2-7/P3-5）：producer 广播 fg_enabled=0 -> 直通 1X。
            // 加 400ms 迟滞：游戏/选项查询会让 fg_enabled 抖动，直接跟会让
            // fg.set_enabled() 反复开关（XeFG 历史被清 → 每 ~1s 一次可见卡顿）。
            const bool gate_raw = (sync != nullptr && sync->fg_valid == mgpu::kDfFgFlagValid &&
                                   sync->fg_enabled == 0u);
            if (gate_raw == gate_1x_state) {
                gate_cand_t = -1e9;
            } else if (gate_raw != gate_cand) {
                gate_cand = gate_raw; gate_cand_t = t;
            } else if ((t - gate_cand_t) >= 400.0) {
                gate_1x_state = gate_raw; gate_cand_t = -1e9;
                std::printf("[gate] 1x %s (raw=%d)\n", gate_1x_state ? "on" : "off",
                            gate_raw ? 1 : 0);
                std::fflush(stdout);
            }
            const bool gate_1x = gate_1x_state;
            // 菜单/开始界面/加载期 producer 没有 publication（DLSS-SR 没跑）：
            // 必须回 1X 用 WGC 真实帧继续出画，否则叠加窗口停在最后一帧 = “卡死”。
            const bool no_pub_1x = (t - last_pub_ms) > 250.0;
            bool want_1x = force_1x || gate_1x || no_pub_1x;
            // v4 canonical（13 §13.8）：本会话不是"100% 码流 + patch"形态 -> 停在 1X。
            //   原因已在 XmConsumer::init 打印（UNSUPPORTED），这里只做行为收口：
            //   绝不静默降级到纹理槽/降采样。
            if (ring.unsupported()) { want_1x = true; }
            // MEASURE 必须与 1X 完全同形态：不 tag、不插帧、不限帧；
            // 只有 RUN 且非 1X 才开启 FG。
            const int fsm_state_now = (sync != nullptr)
                ? static_cast<int>(sync->pace.state) : -1;
            const bool fg_active = (fsm_state_now == 0) && !want_1x;
            if (cloak_game && game != nullptr) {
                static int cloak_last = -1;
                const int cloak_want = fg_active ? 1 : 0;
                if (cloak_want != cloak_last) {
                    cloak_last = cloak_want;
                    (void)DwmSetWindowAttribute(game, DWMWA_CLOAK, &cloak_want, sizeof(cloak_want));
                    std::printf("[cloak] game window cloak=%d\n", cloak_want);
                    std::fflush(stdout);
                }
            }
            // 1X/菜单期：队列必须保持“新鲜”，否则 pend 被旧 publication 填满后
            // 不再预取 → last_pub_ms 老化 → no_pub_1x 永远成立 → 一直 1X（死锁）。
            // 非 FG 时用最新 publication 替换队头（旧的立即 ack）；与队列深度无关，
            // pend_cap=1 也要能持续刷新。
            if (!fg_active) {
                grid_next_ms = 0.0;   // 离开 RUN 就丢掉网格，重新进入时重建
                have_last = false;    // 1X 期间 slot 内容不可复用
                for (;;) {
                    uint32_t ps = 0; uint64_t pseq = 0; uint32_t pfid = 0;
                    if (!ring.acquire_any(ps, pseq, pfid)) { break; }
                    const uint64_t q = ring.frame_qpc_ms(ps);
                    double dti = 0.0;
                    if (q != 0ull && last_input_qpc != 0ull && q > last_input_qpc) {
                        const double d = static_cast<double>(q - last_input_qpc);
                        if (d > 1.0 && d < 200.0) { dti = d; }
                    }
                    if (q != 0ull) { last_input_qpc = q; }
                    if (pend_n < pend_cap) {
                        pend[pend_n].valid = true;
                        pend[pend_n].slot = ps; pend[pend_n].seq = pseq;
                        pend[pend_n].fid = pfid; pend[pend_n].input_dt_ms = dti;
                        ++pend_n;
                    } else {
                        ring.ack(pend[0].seq);
                        for (int i = 0; i + 1 < pend_n; ++i) { pend[i] = pend[i + 1]; }
                        pend[pend_n - 1].valid = true;
                        pend[pend_n - 1].slot = ps; pend[pend_n - 1].seq = pseq;
                        pend[pend_n - 1].fid = pfid; pend[pend_n - 1].input_dt_ms = dti;
                    }
                    last_pub_ms = now_ms();
                }
            }

            // ---- P4：控制收口 -------------------------------------------------
            if (sync != nullptr && (t - last_ctrl_t) >= 250.0) {
                last_ctrl_t = t;
                // P4-1：w 只来自 cap.work_p50（不是 present interval）。
                const CapView cap = cap_view(*sync);
                const double w_ms = cap_w_ms(cap);
                if (cap.valid) { (void)measure_win.add(cap.work_p50_us); }
                const double elapsed = (enter_measure_ms > 0.0) ? (t - enter_measure_ms) : 0.0;

                // 面板网格时钟（qpc_period/phase）随 pace 一起发布（P4-2）。
                LARGE_INTEGER qp{}; QueryPerformanceCounter(&qp);
                const uint64_t period_qpc = (pace_hz != 0u)
                    ? static_cast<uint64_t>(fq.QuadPart) / static_cast<uint64_t>(pace_hz) : 0ull;
                rt.control().set_clock(period_qpc, static_cast<uint64_t>(qp.QuadPart));

                ConsumerTickInput cin{};
                cin.now_ms          = static_cast<uint64_t>(t);
                cin.want_1x         = want_1x;   // 包含 MGPU_FORCE_1X
                cin.size_event      = size_event_pending;
                cin.measure_stable  = measure_win.stable();
                cin.measure_timeout = (enter_measure_ms > 0.0 && elapsed > 8000.0);
                cin.w_ms            = w_ms;
                size_event_pending  = false;

                const ConsumerTickOutput co = rt.control_tick(cin, *sync);
                if (co.enter_measure) { measure_win.reset(); enter_measure_ms = t; }
                if (co.k_changed) {
                    // P4-3：换档整体 reset（ready/锚点已由 pipeline 清；这里重写 interp）。
                    gk = (co.k >= 1u) ? co.k : 1u;
                    grid_next_ms = 0.0;   // 换档后网格重建
                    fg.set_interp(gk > 1u ? (gk - 1u) : 1u);
                    tel.events.push(static_cast<uint64_t>(t * 1000.0),
                                    mgpu::fg::kEvCapShift, mgpu::fg::EvLevel::Info);
                    std::printf("[shift] k=%u shift_gen=%u gen=%u\n", gk, co.shift_gen, co.gen);
                    std::fflush(stdout);
                } else if (co.decided) {
                    gk = (co.k >= 1u) ? co.k : 1u;
                }
                if (co.state == FgState::Run) { enter_measure_ms = 0.0; }
                // 每 2 秒回显五元组（state/k/w/tick/shift_gen；19 schema 前置）
                static double last_ctrl_log = -1e9;
                if (t - last_ctrl_log >= 2000.0) {
                    last_ctrl_log = t;
                    std::printf("[ctrl] state=%d k=%u w=%.2fms tick=%.0fus shift_gen=%u cap_n=%u\n",
                                static_cast<int>(co.state), gk, w_ms,
                                static_cast<double>(gk) *
                                    static_cast<double>(period_qpc) * 1000000.0 /
                                    static_cast<double>(fq.QuadPart == 0 ? 1 : fq.QuadPart),
                                co.shift_gen, cap.work_n);
                    const double inv = (perf_n != 0u) ? (1.0 / perf_n) : 0.0;
                    const double heavy_avg = perf_heavy_sum * inv;
                    const double present_avg = perf_present_sum * inv;
                    const double waitready_avg = perf_waitready_sum * inv;
                    const double record_avg = (heavy_avg > present_avg + waitready_avg)
                        ? (heavy_avg - present_avg - waitready_avg) : 0.0;
                    const double out_jit = (out_stats.spacing_p95_us() > out_stats.spacing_p50_us())
                        ? static_cast<double>(out_stats.spacing_p95_us() -
                                              out_stats.spacing_p50_us()) / 1000.0 : 0.0;
                    const double pres_hz_log = (out_stats.q_meas_ms() > 0.0)
                        ? (1000.0 / out_stats.q_meas_ms()) : 0.0;
                    const uint32_t fr_log = fg.last_status().frames_presented;
                    const double merge = (pres_hz_log > 0.5 && fr_log != 0u && real_out_hz > 1.0)
                        ? real_out_hz / (pres_hz_log * static_cast<double>(fr_log)) : 0.0;
                    std::printf("[perf] loop=%.2fms heavy=%.2fms record=%.2fms"
                                " waitready=%.2fms present=%.2fms wait=%.2fms"
                                " outj=%.2fms vb=%.2fms D=%.1fms flip=%.0f"
                                " pmax=%.1fms pslow=%u n=%u\n",
                                perf_loop_sum * inv, heavy_avg, record_avg,
                                waitready_avg, present_avg, perf_wait_sum * inv,
                                out_jit, vb_est_ms, last_D_used_ms, real_out_hz,
                                perf_present_max, perf_present_slow, perf_n);
                    perf_loop_sum = perf_heavy_sum = perf_wait_sum = 0.0;
                    perf_waitready_sum = perf_present_sum = 0.0;
                    perf_present_max = 0.0; perf_present_slow = 0;
                    perf_n = 0;
                    std::fflush(stdout);
                }
            }
            (void)size_event;
            if (fg_active != last_fg_active) {
                last_fg_active = fg_active;
                std::printf("[fg] active=%d state=%d want_1x=%d\n",
                            fg_active ? 1 : 0, fsm_state_now, want_1x ? 1 : 0);
                std::fflush(stdout);
                fg.set_enabled(fg_active);
            }
            // ---- 批调度（块 25）：gate=k/Cmax，D=输入估计，starve=跳过 ----
            if (fg_active && last_sched_k != gk) { sched.set_k(gk); last_sched_k = gk; }
            wake_locked = false;
            BatchInput sin{};
            sin.now_us       = static_cast<uint64_t>(t * 1000.0);
            sin.frame_ready  = fg_active ? (pend_n > 0) : colour_arrived;
            sin.input_ema_ms = input_interval_ms;
            sin.raw_w_ms     = (fg_active && pend_n > 0 && d_mode_raw) ? pend[0].input_dt_ms : 0.0;
            sin.k            = fg_active ? ((gk > 0u) ? gk : 1u) : 1u;
            BatchDecision sdec = sched.step(sin);
            if (arrival_pacing && fg_active) {
                // 来帧即 Present（无合成网格）：节奏 = 游戏真实输入节奏，
                // XeFG 用真实 frameRenderTime 自行铺开 k 帧，VRR 吸收欠供。
                sdec.present = (pend_n > 0);
                sdec.starve  = (pend_n == 0);
                sdec.wait_until_us = 0ull;
                if (pend_n > 0 && pend[0].input_dt_ms > 0.1) {
                    // 真实值：D 用相邻 publication 的真实间隔，不做 clamp/平滑。
                    sdec.frame_render_ms = pend[0].input_dt_ms;
                }
            }
            if (sdec.present && fg_active && pend_n > 0) {
                slot = pend[0].slot; seq = pend[0].seq; fid = pend[0].fid;
                cur_prep_val = pend[0].prep_val;
                cur_up_idx = pend[0].up_idx;
                cur_input_dt = pend[0].input_dt_ms;
                for (int i = 0; i + 1 < pend_n; ++i) { pend[i] = pend[i + 1]; }
                --pend_n;
                last_slot = slot; have = true; ++diag_ok;
                have_last = true;
            } else if (sdec.starve) {
                ++diag_none;
                // 输入通常只比 gate 晚 1~4ms 到（producer 1ms 分辨率的 qpc）：
                // 1ms 后重试，而不是等下一个 vblank（会把 25ms 拉成 33ms）。
                // 菜单/加载期没有 publication 时仍退回 vblank 网格，避免忙等。
                if (t - last_pub_ms < 150.0) {
                    const double retry = t + 1.0;
                    if (retry < next_vb) { next_vb = retry; wake_locked = true; }
                }
            } else if (sdec.wait_until_us != 0ull) {
                // 精确睡到 gate（而不是等下一个 8.33ms vblank）：present 间距严格
                // last_start + k/C_max，outj 从 ±10ms 收敛到 <1ms；8.33ms 网格量化
                // 只会把 25ms 排成 25/33 交替（观感=卡顿）。
                const double wake_ms = static_cast<double>(sdec.wait_until_us) / 1000.0;
                if (wake_ms > t) { next_vb = wake_ms; wake_locked = true; }
            }
            // XeFG 要求 presentId 严格 +1 递增：只在本拍**真的** Present 时才推进 pid，
            // 否则跳号会让 XeFG 以 4 (FRAMES_ID_MISMATCH) 跳过插帧。
            const uint32_t thisPid = static_cast<uint32_t>(pid);
            fg.set_interp(gk > 1u ? (gk - 1u) : 1u);
            bool present_now = false;
            xefg_swapchain_frame_constant_data_t k{};
            // 诊断：MGPU_EMPTY_FRAME=1 什么都不做只 Present；MGPU_NO_PRESENT=1 完全不 Present。
            if (empty_frame) { present_now = have; }
            // 菜单/加载期没有新的 publication：仍然用上一帧的 MV/Depth 与最新颜色
            // 继续出画，否则叠加窗口会停在最后一帧 -> 看起来"卡死"（老消费者
            // 的 1X 兜底就是这件事）。
            // 老消费者 140_frame.inc:1252-1305 的门控：**只有配对成功且不在 1X 才打标**。
            // 菜单/加载期（游戏 FG 关、或没有新 publication）一律不打 tag、不发 presentId，
            // 只把真实颜色上屏；XeFG 库保持原状（不 SetEnabled 来回切、不清历史）。
            const bool fg_frame = have && fg_active;
            // 只在新 publication 或“非 FG 状态下有新颜色”时走重活：
            //  · have=0 且 FG 开着时 Present 没有 tag/presentId -> XeFG 返回 -12；
            //  · MEASURE 与 1X 完全同形态：只用 WGC 真实帧上屏、不 tag、不插帧。
            const bool want_draw = sdec.present;
            const bool can_draw = want_draw && (colour.sink != nullptr) && !empty_frame;
            const double draw_t0 = now_ms();
            if (can_draw) {
                if (have) {   // 只有新帧才更新 slot/常量/本地拷贝
                const double wr0 = now_ms();
                ring.wait_ready(last_slot);
                perf_waitready_sum += now_ms() - wr0;
                const CameraFrame cam = ring.camera(last_slot);
                const XefgFrameConstants xc = make_xefg_constants(cam, xcfg);
                std::memcpy(k.viewMatrix, xc.view, sizeof(k.viewMatrix));
                std::memcpy(k.projectionMatrix, xc.projection, sizeof(k.projectionMatrix));
                k.jitterOffsetX      = xc.jitter_x;
                k.jitterOffsetY      = xc.jitter_y;
                k.motionVectorScaleX = xc.mv_scale_x;
                k.motionVectorScaleY = xc.mv_scale_y;
                k.resetHistory       = xc.reset_history;
                // ★ 元数据补齐（对应旧版“与 MV 一起传的元数据”）：
                // 相机矩阵缺失时（cam_valid=0，CP2077 常见）不能把 jitter/mv_scale 丢成 0，
                // 否则 MV 缩放错误 → 重影/错位。这里直接从共享帧元数据补齐：
                //   mv_scale / jitter / near-far / vfov → projection（LH）
                // view 矩阵缺失时保持单位阵（XeFG 只用 projection+MV 做外推）。
                if (!cam.valid) {
                    xm::XmFrameShared fm{};
                    if (ring.frame_meta(last_slot, &fm)) {
                        const float msx = (fm.mv_scale_x != 0.0f) ? fm.mv_scale_x : 1.0f;
                        const float msy = (fm.mv_scale_y != 0.0f) ? fm.mv_scale_y : 1.0f;
                        k.motionVectorScaleX = msx;
                        k.motionVectorScaleY = msy;
                        k.jitterOffsetX = fm.jitter_x;
                        k.jitterOffsetY = fm.jitter_y;
                        if (fm.vfov_rad > 0.0001f && fm.far_plane > fm.near_plane &&
                            fm.near_plane > 0.0f) {
                            const float aspect = static_cast<float>(W) / static_cast<float>(H);
                            const float f = 1.0f / std::tan(fm.vfov_rad * 0.5f);
                            std::memset(k.projectionMatrix, 0, sizeof(k.projectionMatrix));
                            k.projectionMatrix[0]  = f / aspect;
                            k.projectionMatrix[5]  = f;
                            k.projectionMatrix[10] = fm.far_plane / (fm.far_plane - fm.near_plane);
                            k.projectionMatrix[11] = 1.0f;
                            k.projectionMatrix[14] = -fm.near_plane * fm.far_plane /
                                                     (fm.far_plane - fm.near_plane);
                        }
                        k.resetHistory = ((fm.flags & xm::kFrameResetHistory) != 0u);
                    }
                }
                // 相机块通常无效（cam_valid=0）→ 以前这里一直是 0，XeFG pacer 只能瞎猜，
                // 表现就是 outj 7–13ms 的呈现抖动。没有测量值时回退 k×当前 vblank。
                // frameRenderTime 由 BatchScheduler 给出（输入估计，夹在 VRR 范围）
                k.frameRenderTime = static_cast<float>(sdec.frame_render_ms);

                }
                tag_alloc->Reset();
                tag_list->Reset(tag_alloc.Get(), nullptr);
                gt.begin(tag_list.Get());
                // 颜色处理链路：BGRA8 -> R10G10B10A2（XeFG 唯一接受的 HDR10 格式）。
                if (!no_colour_use && colour_dirty) {
                    colour.convert(tag_list.Get(), queue.Get());
                    colour_dirty = false;
                }
                ID3D12Resource* hud_tag = colour.sink.Get();
                bool hudless_ok = false;
                if (colour.sink == nullptr) {
                    // 首帧 WGC 还没到 -> 颜色桥尚未建好，这一帧不打标（避免空资源）。
                    std::printf("[tag] skip: colour bridge not ready\n");
                    std::fflush(stdout);
                } else if (fg_frame && !reuse_frame && ring.ui_valid(last_slot)) {
                    // 只有 producer 真的提供了 UI（kFrameHasUi）才重建 HUDless；
                    // 否则 UI 槽是未写入的垃圾，喂给 hudless_rec 会毁掉插值。
                    // v4：patch 是**无损码流**，必须先解码到本地 R10 纹理（输出尺寸）。
                    ID3D12Resource* patch = ring.ui(last_slot);
                    if (patch != nullptr && ring.stream_codec(xm::kStreamUi)) {
                        patch = ring.decode_patch(last_slot, tag_list.Get())
                                    ? ring.patch_local() : nullptr;
                    }
                    if (patch != nullptr) {
                        hudless_rec.record(tag_list.Get(), d12.Get(), colour.sink.Get(), patch);
                        if (hudless_rec.out) { hud_tag = hudless_rec.out.Get(); hudless_ok = true; }
                    }
                }
                // 把采集到的真实画面写进 XeFG 的后缓冲（真实帧 = 游戏画面）。
                if (backbuf && colour.sink) {
                    D3D12_RESOURCE_BARRIER bb[1]{};
                    bb[0].Type = D3D12_RESOURCE_BARRIER_TYPE_TRANSITION;
                    bb[0].Transition.pResource = backbuf.Get();
                    bb[0].Transition.Subresource = D3D12_RESOURCE_BARRIER_ALL_SUBRESOURCES;
                    bb[0].Transition.StateBefore = bb_state[idx];
                    bb[0].Transition.StateAfter = D3D12_RESOURCE_STATE_COPY_DEST;
                    tag_list->ResourceBarrier(1, bb);
                    D3D12_TEXTURE_COPY_LOCATION sc{};
                    sc.pResource = colour.sink.Get();
                    sc.Type = D3D12_TEXTURE_COPY_TYPE_SUBRESOURCE_INDEX; sc.SubresourceIndex = 0;
                    D3D12_TEXTURE_COPY_LOCATION dc{};
                    dc.pResource = backbuf.Get();
                    dc.Type = D3D12_TEXTURE_COPY_TYPE_SUBRESOURCE_INDEX; dc.SubresourceIndex = 0;
                    const D3D12_BOX box{ 0, 0, 0, W, H, 1 };
                    tag_list->CopyTextureRegion(&dc, 0, 0, 0, &sc, &box);
                    bb[0].Transition.StateBefore = D3D12_RESOURCE_STATE_COPY_DEST;
                    bb[0].Transition.StateAfter = D3D12_RESOURCE_STATE_PRESENT;
                    tag_list->ResourceBarrier(1, bb);
                    bb_state[idx] = D3D12_RESOURCE_STATE_PRESENT;
                }
                bool fails = 0;
                if (fg_frame) {
                    // 1X 完全不需要 MV/Depth：不拷贝、不上采样、不打标（菜单/加载省一半 GPU 时间）。
                    if (!reuse_frame && cur_prep_val == 0ull) {
                    ring.copy_to_local(last_slot, tag_list.Get());
                    {
                        D3D12_RESOURCE_BARRIER lb[2]{};
                        lb[0].Type = D3D12_RESOURCE_BARRIER_TYPE_TRANSITION;
                        lb[0].Transition.pResource = ring.mv_local_at(last_slot);
                        lb[0].Transition.Subresource = D3D12_RESOURCE_BARRIER_ALL_SUBRESOURCES;
                        lb[0].Transition.StateBefore = D3D12_RESOURCE_STATE_COPY_DEST;
                        lb[0].Transition.StateAfter = D3D12_RESOURCE_STATE_COMMON;
                        lb[1] = lb[0];
                        lb[1].Transition.pResource = ring.depth_local_at(last_slot);
                        tag_list->ResourceBarrier(2, lb);
                    }
                    }   // !reuse_frame
                    // MV/Depth/HUDless 在**本帧命令列表**里打标（老消费者同形态：list 非空、
                    // incomingState=COMMON、validity=UNTIL_NEXT_PRESENT）。
                    const bool t_col = (hudless_ok && tag_hudless)
                        ? tag_res(fg, tag_list.Get(), thisPid, hud_tag,
                                  XEFG_SWAPCHAIN_RES_HUDLESS_COLOR, D3D12_RESOURCE_STATE_COMMON)
                        : true;
                    // 输出尺寸 != 渲染尺寸时先把 MV/Depth 重采样（XeFG 要求三者同尺寸）
                    ID3D12Resource* mv_tag  = ring.mv_local_at(last_slot);
                    ID3D12Resource* dep_tag = ring.depth_local_at(last_slot);
                    if (cur_up_idx != 0xFFFFFFFFu) {
                        mgpu::fg::MvDepthUpscale& u = (cur_up_idx == 0u) ? upscale : upscale_alt;
                        if (u.ready()) { mv_tag = u.mv(); dep_tag = u.dep(); }
                    } else if (upscale.ready() && mv_tag != nullptr && dep_tag != nullptr) {
                        const D3D12_RESOURCE_DESC md = mv_tag->GetDesc();
                        if (md.Width != W || md.Height != H) {
                            const D3D12_RESOURCE_DESC dd = dep_tag->GetDesc();
                            if (!reuse_frame) {
                                upscale.record(tag_list.Get(), mv_tag, static_cast<uint32_t>(md.Width),
                                               static_cast<uint32_t>(md.Height), dep_tag,
                                               static_cast<uint32_t>(dd.Width),
                                               static_cast<uint32_t>(dd.Height));
                            }
                            mv_tag  = upscale.mv();
                            dep_tag = upscale.dep();
                        }
                    }
                    // ★ extents/format 对齐检查（旧版同样强制）：XeFG 要求 MV/depth
                    // 与 backbuffer **同尺寸、同色空间**；尺寸不齐/格式不符时宁可不打标，
                    // 否则会把错位的输入插值成重影。
                    bool ext_ok = (mv_tag != nullptr && dep_tag != nullptr);
                    if (ext_ok) {
                        const D3D12_RESOURCE_DESC m2 = mv_tag->GetDesc();
                        const D3D12_RESOURCE_DESC d2 = dep_tag->GetDesc();
                        ext_ok = (m2.Width == W && m2.Height == H &&
                                  d2.Width == W && d2.Height == H);
                        if (!ext_ok) {
                            static bool told_ext = false;
                            if (!told_ext) {
                                told_ext = true;
                                std::printf("[tagres] extent mismatch mv=%llux%llu dep=%llux%llu chain=%ux%u"
                                            " - skip tagging\n",
                                            static_cast<unsigned long long>(m2.Width),
                                            static_cast<unsigned long long>(m2.Height),
                                            static_cast<unsigned long long>(d2.Width),
                                            static_cast<unsigned long long>(d2.Height), W, H);
                                std::fflush(stdout);
                            }
                        }
                    }
                    const bool t_dep = ext_ok && tag_res(fg, tag_list.Get(), thisPid, dep_tag,
                                               XEFG_SWAPCHAIN_RES_DEPTH, D3D12_RESOURCE_STATE_COMMON);
                    const bool t_mv  = ext_ok && tag_res(fg, tag_list.Get(), thisPid, mv_tag,
                                               XEFG_SWAPCHAIN_RES_MOTION_VECTOR, D3D12_RESOURCE_STATE_COMMON);
                    fails = (t_col?0:1) + (t_dep?0:1) + (t_mv?0:1) +
                            ((colour.sink == nullptr) ? 1 : 0);
                    if (fails != 0) {
                        std::printf("[tagres] col=%d dep=%d mv=%d\n", t_col?1:0, t_dep?1:0, t_mv?1:0);
                        std::fflush(stdout);
                    }
                    gt.end(tag_list.Get());
                    if (fails != 0) {
                        ++tag_fail_ct;
                        tel.events.push(static_cast<uint64_t>(t * 1000.0),
                                        mgpu::fg::kEvTagFail, mgpu::fg::EvLevel::Warn);
                    } else { ++tag_ok_ct; }
                } else {
                    // 1X（菜单/加载/配对未验证）：**不打任何 tag**，真实帧直接上屏。
                    // 老消费者 140_frame.inc:1252-1305 的 Dispatch early-out 同形。
                    gt.end(tag_list.Get());
                }
                tag_list->Close();
                ID3D12CommandList* ls[1] = { tag_list.Get() };
                if (cur_prep_val != 0ull && prep_fence != nullptr) {
                    // 只等“早就开始”的 MV/depth 拷贝（与 colour convert 并行完成），
                    // 不再把拷贝串在 Present 前面（旧版 input_copy_wait 的位置）。
                    queue->Wait(prep_fence.Get(), cur_prep_val);
                }
                queue->ExecuteCommandLists(1, ls);
                colour.done(queue.Get());
                if (fg_frame && (t - last_taglog_t) >= 1000.0) {
                    last_taglog_t = t;
                    std::printf("[tag] pid=%u fails=%d\n", thisPid, fails);
                    std::fflush(stdout);
                }
                // 1X 也要 Present（否则菜单/加载期叠加窗口停在最后一帧）
                present_now = (backbuf && colour.sink) && (!fg_frame || fails == 0);
            }
            if (no_present) { present_now = false; }
            if (present_now) { ++perf_pres_n; }
            else {
                if (!sdec.present) { ++perf_skip_nosdec; }
                else if (!backbuf) { ++perf_skip_nobb; }
                else if (!colour.sink) { ++perf_skip_colour; }
            }
            if (present_now) {
                static bool fg_enabled_once = false;
                if (!fg_enabled_once) {
                    fg_enabled_once = true;
                    fg.set_enabled(fg_active);   // 首个 publication：此刻才启用生成
                }
                // 与老消费者 140_frame.inc:2098-2148 完全同序：
                //   TagFrameConstants -> SetPresentId -> BACKBUFFER(哨兵 list) -> Present
                if (fg_frame) {
                    // 与老消费者 140_frame.inc:2098-2148 完全同序：
                    //   TagFrameConstants -> SetPresentId -> BACKBUFFER(哨兵 list) -> Present
                    fg.tag_constants(thisPid, &k);
                    fg.set_present_id(thisPid);
                    tag_backbuffer_rect(fg, thisPid, 0, 0, W, H);
                    ++pid;                 // 只有真 Present 的帧才占用一个 presentId
                }
                const double pr0 = now_ms();
                const bool pok = fg.present(pres_sync);
                const double pres_dt = now_ms() - pr0;
                perf_present_sum += pres_dt;
                if (pres_dt > perf_present_max) { perf_present_max = pres_dt; }
                if (pres_dt > 3.0) { ++perf_present_slow; }
                if (pok) {
                    ++present_ct;
                    // 记录本批 publication 的时间戳：下一次 D 用它做“publication 间隔”，
                    // 而不是 acquire 间隔（后者会把自己的消费周期反馈进 D）。
                    last_presented_pub_us = ring.frame_qpc_us(slot);
                    {
                        const uint64_t fq_ms = ring.frame_qpc_ms(slot);
                        if (fq_ms != 0ull) {
                            const double lat = static_cast<double>(GetTickCount64() - fq_ms);
                            if (lat >= 0.0 && lat < 500.0) {
                                lat_sum += lat; ++lat_n;
                                if (lat > lat_max) { lat_max = lat; }
                            }
                        }
                    }
                    {
                        static const bool pt_log = mgpu::env_flag_value(std::getenv("MGPU_PT"), false);
                        static double prev_pr0 = -1.0;
                        if (pt_log && prev_pr0 > 0.0) {
                            std::printf("[pt] dt=%.2f loop_to_pres=%.2f gate=%.2f D=%.2f pend=%u\n",
                                        pr0 - prev_pr0, pr0 - t, sdec.gate_ms,
                                        sdec.frame_render_ms, pend_n);
                            std::fflush(stdout);
                        }
                        prev_pr0 = pr0;
                    }
                    // P5-5：输出间隔只统计**真实 Present**（不是循环迭代间隔）。
                    out_stats.add(static_cast<uint64_t>(t * 1000.0), gk);
                    // frameRenderTime 的测量：accepted-to-accepted 间隔（EMA）。
                    if (last_pres_start_ms > 0.0) {
                        const double dt = pr0 - last_pres_start_ms;
                        if (dt > 1.0 && dt < 100.0) {
                            batch_interval_ms = (batch_interval_ms > 1.0)
                                ? (batch_interval_ms * 0.9 + dt * 0.1) : dt;
                        }
                    }
                    last_pres_start_ms = pr0;
                    // 下一批的最早起点 = 本批起点 + 实际输出帧数 × 当前 vblank。
                    // 欠供时输入晚到 -> 本批整体后移，面板(VRR)拉伸吸收；
                    // 供过于求时这里就是“不许提前塞下一批”的上限。
                    refresh_vb_est();
                    // 批链推进：只记录真实 Present 的起点与 D（下一批 gate 用它）
                    last_D_used_ms = sdec.frame_render_ms;
                    const double gerr = pr0 - sdec.gate_ms;
                    gate_err_sum += gerr; ++gate_err_n;
                    if (gerr > gate_err_max) { gate_err_max = gerr; }
                    // 突发掉帧归因：间隔 > 3×min_gap 时立刻记一行（是输入停了还是我们晚了）。
                    {
                        static double prev_pr0_stall = -1.0;
                        static uint64_t prev_pub_stall = 0;
                        const uint64_t pub_now = ring.published();
                        if (prev_pr0_stall > 0.0) {
                            const double d = pr0 - prev_pr0_stall;
                            const double expect = (gk > 0u ? gk : 1u) * 1000.0 /
                                                  static_cast<double>(pace_hz ? pace_hz : 120u);
                            if (d > 3.0 * expect) {
                                std::printf("[stall] dt=%.1fms expect=%.1f pub+%llu werr=%.1f\n",
                                            d, expect,
                                            static_cast<unsigned long long>(pub_now - prev_pub_stall),
                                            wait_err_max);
                                std::fflush(stdout);
                            }
                        }
                        prev_pr0_stall = pr0;
                        prev_pub_stall = pub_now;
                    }
                    // 固定网格（旧版 slot = k·vblank 的等价形态）：
                    // 下一批的起点由**累计网格**决定，而不是“上次 Present 起点 + gap”，
                    // 这样 tag/copy/convert 的 5~10ms 工作耗时只会吃掉本拍余量，
                    // 不会累加进周期（x2 之前正是因此只有 ~100Hz）。
                    const double gap_ms = (gk > 0u ? static_cast<double>(gk) : 1.0) * 1000.0 /
                                          static_cast<double>(pace_hz ? pace_hz : 120u);
                    if (grid_next_ms <= 0.0) { grid_next_ms = pr0 + gap_ms; }
                    else {
                        grid_next_ms += gap_ms;
                        if (grid_next_ms < pr0 + 0.1 * gap_ms) {
                            grid_next_ms = pr0 + 0.1 * gap_ms;   // 落后时不 burst，只追到近处
                        }
                    }
                    work_est_ms = pr0 - (grid_next_ms - gap_ms);   // 仅诊断
                    sched.on_present(static_cast<uint64_t>((grid_next_ms - gap_ms) * 1000.0),
                                     sdec.frame_render_ms);
                }
                if (!pok && (t - last_preslog_t) >= 1000.0) {
                    std::printf("[pres] Present FAILED (proxy HRESULT)\n");
                    std::fflush(stdout);
                }
            }
            perf_heavy_sum += now_ms() - draw_t0;
            if ((t - last_preslog_t) >= 1000.0) {
                last_preslog_t = t;
                const FgPresentStatus st = fg.last_status();
                std::printf("[pres] present=%d frames=%u enabled=%u res=%d have=%d want_1x=%d\n",
                            present_now ? 1 : 0,
                            st.frames_presented, st.enabled ? 1u : 0u,
                            static_cast<int>(st.result), have ? 1 : 0, want_1x ? 1 : 0);
                std::fflush(stdout);
            }
            // 块 24：叠加窗口维护（样式自愈 / z 序 / 跟随游戏 / 焦点 / 游戏消失）。
            if (maintain_overlay(win, osd, t, maint_last_ms, overlay_rect)) {
                game_gone = true;
                break;   // 游戏窗口没了 -> 退出
            }
            // OSD（每 400ms）：k / 配对率 / 输入输出速率 / tag 结果
            if (osd != nullptr && (t - osd_last_ms) >= static_cast<double>(osd_ms)) {
                osd_last_ms = t;
                const ConsumerStats& cs = rt.stats();
                const uint64_t wcap = cs.captured - pair_prev_cap;
                const uint64_t wexact = cs.exact - pair_prev_exact;
                pair_prev_cap = cs.captured;
                pair_prev_exact = cs.exact;
                const unsigned pair_pct = (wcap != 0u)
                    ? static_cast<unsigned>(100ull * wexact / wcap) : 0u;
                const FgPresentStatus st = fg.last_status();
                const uint32_t pace_k = (sync != nullptr &&
                                         sync->pace.valid == mgpu::kDfPaceClockValid)
                    ? sync->pace.k : gk;
                // Present 一次 = 库实际输出 frames_presented 帧；out 必须按它算，
                // 不能用 k 假设（maxInterpolatedFrames 不够时库会只出 2 帧）。
                const double pres_hz = (out_stats.q_meas_ms() > 0.0)
                    ? (1000.0 / out_stats.q_meas_ms()) : 0.0;
                const uint32_t frames_now = (st.frames_presented != 0u)
                    ? st.frames_presented : 1u;
                // 实际 flip 速率：用交换链的 SyncRefreshCount 差分（这才是 RTSS 看到的）。
                // OSD/metrics 的 out 用真实值，不再用“present × framesPresented”的声明值。
                if (swap != nullptr && (t - last_flip_t) >= 900.0) {
                    DXGI_FRAME_STATISTICS fs{};
                    if (SUCCEEDED(swap->GetFrameStatistics(&fs))) {
                        if (last_flip_t > 0.0 && fs.SyncRefreshCount >= last_flip_count) {
                            const double dt = (t - last_flip_t) / 1000.0;
                            if (dt > 0.2) {
                                real_out_hz = static_cast<double>(fs.SyncRefreshCount -
                                                                  last_flip_count) / dt;
                            }
                        }
                        last_flip_count = fs.SyncRefreshCount;
                        last_flip_t = t;
                    }
                }
                // OSD out 必须等于 RTSS 看到的“每秒真实翻转数”：
                // 用每秒 Present 次数×frames（out_rate_hz），不能用间隔中位数——
                // 抖动分布偏斜时中位数虚高（实测 out 115 vs RTSS 108）。
                const uint32_t out_hz = (out_rate_hz > 1.0)
                    ? static_cast<uint32_t>(out_rate_hz + 0.5)
                    : static_cast<uint32_t>(pres_hz * frames_now + 0.5);
                // 量化到 5Hz / 5%：稳态下文本不变就不重画（DWM 重组是 OSD 的主要成本）。
                const uint32_t out_show = ((out_hz + 2u) / 5u) * 5u;
                const unsigned pair_show = ((pair_pct + 2u) / 5u) * 5u;
                wchar_t line[256]{};
                std::swprintf(line, 256,
                              L"MGPU k=%u S=%hs out %u Hz pair %u%% tag %u/%u"
                              L" res=%d f=%u",
                              pace_k, fsm_state_name(fsm_state_now), out_show, pair_show,
                              tag_ok_ct, tag_fail_ct,
                              static_cast<int>(st.result), st.frames_presented);
                // 位置：游戏客户区左上角 + 8dp（MGPU_OSD_CORNER=bottom 可改左下）。
                RECT gcr{};
                POINT gorg{ 0, 0 };
                mgpu::fg::OsdAnchorInput ai;
                if (game != nullptr && GetClientRect(game, &gcr) &&
                    ClientToScreen(game, &gorg)) {
                    ai.game_known = true;
                    ai.game_x = static_cast<int32_t>(gorg.x);
                    ai.game_y = static_cast<int32_t>(gorg.y);
                    ai.game_w = static_cast<uint32_t>(gcr.right - gcr.left);
                    ai.game_h = static_cast<uint32_t>(gcr.bottom - gcr.top);
                }
                ai.overlay_x = overlay_rect.x;
                ai.overlay_y = overlay_rect.y;
                ai.overlay_w = static_cast<uint32_t>(overlay_rect.w);
                ai.overlay_h = static_cast<uint32_t>(overlay_rect.h);
                ai.dpi       = static_cast<int32_t>(GetDpiForWindow(win));
                ai.corner    = osd_corner;
                const mgpu::fg::OsdAnchor an = mgpu::fg::osd_anchor(ai);
                mgpu::fg::OsdRedrawInput ri;
                ri.line = line;
                ri.x    = an.x;
                ri.y    = an.y;
                ri.dpi  = ai.dpi;
                if (mgpu::fg::osd_needs_redraw(ri, osd_state)) {
                    mgpu::fg::osd_panel_render(osd, line, static_cast<int>(wcslen(line)),
                                               an.x, an.y, static_cast<int>(ai.dpi));
                    mgpu::fg::osd_commit(ri, osd_state);
                }
            }
            // 调试层消息（MGPU_D3D_DEBUG=1）：每条违规都直接打出来，不再靠猜。
            if (d3d_debug && infoq != nullptr && dbg_dumps < 40u) {
                const UINT64 nmsg = infoq->GetNumStoredMessagesAllowedByRetrievalFilter();
                UINT64 shown = 0;
                for (UINT64 im = 0; im < nmsg && shown < 8; ++im) {
                    SIZE_T len = 0;
                    if (FAILED(infoq->GetMessage(im, nullptr, &len)) || len == 0) { continue; }
                    std::vector<char> buf(len);
                    auto* dmsg = reinterpret_cast<D3D12_MESSAGE*>(buf.data());
                    if (FAILED(infoq->GetMessage(im, dmsg, &len))) { continue; }
                    std::printf("[dbg] sev=%d %.*s\n", static_cast<int>(dmsg->Severity),
                                static_cast<int>(dmsg->DescriptionByteLength), dmsg->pDescription);
                    ++shown;
                }
                if (nmsg != 0) { ++dbg_dumps; std::fflush(stdout); }
                infoq->ClearStoredMessages();
            }
            if (mj != nullptr && (t - last_metric_t) >= 1000.0) {
                last_metric_t = t;
                const uint32_t cgu = gt.read_prev_us();
                if (cgu != 0u) { tel.copy_wait.add(cgu); }
                const FgPresentStatus st2 = fg.last_status();
                tel.c.xefg_frames_presented = st2.frames_presented;
                tel.c.xefg_result = st2.result;
                tel.c.tag_ok = tag_ok_ct;
                tel.c.tag_fail = tag_fail_ct;
                const ConsumerStats& cs = rt.stats();
                tel.c.frames_in = cs.captured;
                tel.c.frames_present = present_ct;      // 真实 Present（不是 ready 队列）
                tel.c.drops = cs.ready_drop;
                tel.c.pair_exact = cs.exact;
                tel.c.pair_noslot = cs.noslot;
                tel.c.pair_dup = cs.dup;
                tel.c.pair_ambig = cs.ambig;
                // 控制面五元组必须进 JSONL（否则只看日志无法判断三态/限帧）。
                tel.c.pace_state = (sync != nullptr) ? sync->pace.state : 0u;
                tel.c.k = (sync != nullptr && sync->pace.valid == mgpu::kDfPaceClockValid)
                              ? sync->pace.k : gk;
                const uint32_t pace_k_metric = (sync != nullptr &&
                                                sync->pace.valid == mgpu::kDfPaceClockValid)
                    ? sync->pace.k : gk;
                tel.c.refresh_hz = pace_hz;
                tel.c.tick_us = static_cast<uint64_t>(pace_k_metric) * 1000000ull /
                                static_cast<uint64_t>(pace_hz ? pace_hz : 120u);
                tel.c.pair_exact_pct = (cs.captured != mp_cap)
                    ? static_cast<uint32_t>(100ull * (cs.exact - mp_exact) /
                                            (cs.captured - mp_cap))
                    : 0u;
                mp_cap = cs.captured;
                mp_exact = cs.exact;
                {
                    const double mh = (out_stats.q_meas_ms() > 0.0)
                        ? (1000.0 / out_stats.q_meas_ms()) : 0.0;
                    const uint32_t mf = (st2.frames_presented != 0u)
                        ? st2.frames_presented : 1u;
                    tel.c.out_hz = (out_rate_hz > 1.0)
                        ? static_cast<uint32_t>(out_rate_hz + 0.5)
                        : static_cast<uint32_t>(mh * mf + 0.5);
                }
                tel.c.k = pace_k_metric;
                std::fprintf(mj, "%s", tel.to_json_line(sess, static_cast<uint64_t>(t)).c_str());
                std::fflush(mj);
                if (ev_file != nullptr) {
                    tel.events.write_lines(ev_file, sess);   // P5-2：崩溃安全事件行
                    tel.events.clear();
                }
            }
            if (have) { ring.ack(seq); }   // P1-7：该槽可复用（token，不是水位；I2）
            // 26_CONSUMER_V2 §26.5/§26.8：credit 水位 —— **呈现或丢弃**都推进。
            //   ① 正常路径：推进到本帧 seq；
            //   ② `have == false`（1X / 菜单 / 换挡后没有可取帧）：必须把“已发布但我不打算用”
            //      的部分显式记为丢弃（推进到 producer head），否则生产端 credit 死锁 ——
            //      实测 T3：换挡进 1X 后 acq_ok=0 -> df_presented_seq 冻结 -> 游戏被钉在 12Hz。
            //      这是 §26.14-4 的原话：菜单/1X 期间仍要推进 credit。
            if (credit_on && sync != nullptr) {
                uint64_t adv = have ? seq : 0ull;
                if (!have) {
                    const uint64_t head_pub = ring.published();
                    if (head_pub > sync->df_presented_seq) { adv = head_pub; }
                }
                if (adv > sync->df_presented_seq) {
                    LARGE_INTEGER cqp{}; QueryPerformanceCounter(&cqp);
                    const uint64_t cus = (fq.QuadPart > 0)
                        ? static_cast<uint64_t>((static_cast<double>(cqp.QuadPart) * 1000000.0) /
                                                static_cast<double>(fq.QuadPart))
                        : 0ull;
                    sync->df_presented_seq = adv;
                    sync->df_presented_qpc = cus;
                    if (ev_ack != nullptr) { SetEvent(ev_ack); }
                }
            }
            if (present_now) {
                // 只有真的 Present 过才消费“新颜色”；否则 1X 会丢失到达事件
                // （实测菜单期 starve 400+/s、ps 只有 29~43）。
                colour_new = false;
                colour_arrived = false;
            }
            if (!wake_locked) {
                if (t >= next_vb) {
                    // arrival 模式下用 1ms 小步轮询：来帧即 Present，不再被 8.33ms 网格拖出抖动。
                    next_vb = t + (arrival_pacing ? 1.0 : vb_ms);
                }
            }
            wake_locked = false;
            if (ev_present != nullptr) { SetEvent(ev_present); }   // 告知内核“消费者在线/已呈现”

            if (sync) {
                LARGE_INTEGER n{}; QueryPerformanceCounter(&n);
                const uint64_t qpc = static_cast<uint64_t>(n.QuadPart);
                sync->presented_qpc = qpc;
                sync->presented_seq = (pid > 0u) ? (pid - 1u) : 0u;   // 上一帧已呈现的 present id
            }

            // 自检：每 60 帧打印环/相机/格式/present，真机首跑即可判断链路通不通。
            if ((t - last_self_t) >= 1000.0) {
                last_self_t = t;
                // 档位切换：producer 重建槽后 anchor.generation 变化 -> 重开映射。
                if (ring.poll_reinit(d12.Get())) {
                    last_slot = 0; last_pub_ms = -1e9; size_event_pending = true;
                    pend_n = 0;
                    last_input_qpc = 0; last_input_qpc_us = 0; last_presented_pub_us = 0;
                    input_interval_ms = 0.0; game_ts_n = 0;
                    last_pub_count = 0; last_rate_t = -1e9;
                    std::printf("[xm] re-layout: consumer reopened mapping (new render size)\n");
                    std::fflush(stdout);
                }
                const CameraFrame lcam = ring.camera(last_slot);
                D3D12_RESOURCE_DESC md{};
                D3D12_RESOURCE_DESC dd{};
                if (ring.mv(last_slot) != nullptr)    { md = ring.mv(last_slot)->GetDesc(); }
                if (ring.depth(last_slot) != nullptr) { dd = ring.depth(last_slot)->GetDesc(); }
                static double last_pc_t = -1e9;
                static uint64_t last_pc = 0;
                const double pdt = (last_pc_t > 0.0) ? (t - last_pc_t) : 0.0;
                const uint64_t dpc = present_ct - last_pc;
                const double phz = (pdt > 0.2) ? (static_cast<double>(dpc) / pdt) : 0.0;
                const double qms = out_stats.q_meas_ms();
                const ConsumerStats& cst = rt.stats();
                const uint64_t wcap = cst.captured - pair_pc;
                const uint64_t wex = cst.exact - pair_pe;
                const unsigned pairp = (wcap != 0ull)
                    ? static_cast<unsigned>(100ull * wex / wcap) : 0u;
                pair_pc = cst.captured; pair_pe = cst.exact;
                const double wavg = (wait_err_n != 0u) ? (wait_err_sum / wait_err_n) : 0.0;
                const double gavg = (gate_err_n != 0u) ? (gate_err_sum / gate_err_n) : 0.0;
                const double lavg = (lat_n != 0u) ? (lat_sum / lat_n) : 0.0;
                static uint64_t last_pubv = 0;
                const uint64_t pubv = ring.published();
                const uint64_t dpubv = (pubv >= last_pubv) ? (pubv - last_pubv) : 0ull;
                last_pubv = pubv;
                const FgPresentStatus rst = fg.last_status();
                const uint32_t rfr = (rst.frames_presented != 0u) ? rst.frames_presented : 1u;
                // 26_CONSUMER_V2 §26.12：本秒被跳过的 publication 数（fifo 模式应 ~0）
                static uint64_t last_jumped = 0;
                const uint64_t jumped_rate = (ring.jumped() >= last_jumped)
                    ? (ring.jumped() - last_jumped) : 0ull;
                last_jumped = ring.jumped();
                std::printf("[rate] phz=%.1f pc=%llu dpc=%llu q=%.1fms starve=%u pend=%u/%d D=%.1f fg=%d"
                            " werr=%.2f/%.2f gerr=%.2f/%.2f lat=%.1f/%.1f cap=%llu pub=%llu"
                            " it=%u acq=%u ps=%u skip=%u/%u/%u/%u ru=%u flip=%.0f exp=%u pair=%u%%"
                            " jmp=%llu acq_mode=%d\n",
                            phz, static_cast<unsigned long long>(present_ct),
                            static_cast<unsigned long long>(dpc), qms, diag_none, pend_max_seen,
                            pend_cap, last_D_used_ms, last_fg_active ? 1 : 0,
                            wavg, wait_err_max, gavg, gate_err_max, lavg, lat_max,
                            static_cast<unsigned long long>(diag_cap),
                            static_cast<unsigned long long>(dpubv),
                            perf_iter_n, perf_acq_n, perf_pres_n,
                            perf_skip_nosdec, perf_skip_nobb, perf_skip_colour, 0u,
                            diag_reuse, real_out_hz, perf_pres_n * rfr, pairp,
                            static_cast<unsigned long long>(jumped_rate), ring.fifo() ? 1 : 0);
                std::fflush(stdout);
                wait_err_sum = wait_err_max = 0.0; wait_err_n = 0;
                gate_err_sum = gate_err_max = 0.0; gate_err_n = 0;
                lat_sum = lat_max = 0.0; lat_n = 0; pend_max_seen = pend_n;
                perf_iter_n = perf_acq_n = perf_pres_n = 0;
                perf_skip_nosdec = perf_skip_nobb = perf_skip_colour = perf_skip_fails = 0;
                diag_reuse = 0;
                last_pc_t = t; last_pc = present_ct;
                {
                    const FgPresentStatus str = fg.last_status();
                    const uint32_t mfr = (str.frames_presented != 0u) ? str.frames_presented : 1u;
                    if (phz > 0.1) { out_rate_hz = phz * static_cast<double>(mfr); }
                }
                std::printf("[self] head=%llu pub=%llu maxkey=%llu slots=%u acq_ok=%u none=%u cap=%u cam_valid=%u pid=%llu "
                            "mv=%llux%llu/fmt%d depth=%llux%llu/fmt%d gen=%u jmp_total=%llu acq_mode=%s\n",
                            static_cast<unsigned long long>(ring.head()),
                            static_cast<unsigned long long>(ring.published()),
                            static_cast<unsigned long long>(ring.max_key()),
                            ring.slots(),
                            diag_ok, diag_none, diag_cap, lcam.valid,
                            static_cast<unsigned long long>(pid),
                            static_cast<unsigned long long>(md.Width),
                            static_cast<unsigned long long>(md.Height), static_cast<int>(md.Format),
                            static_cast<unsigned long long>(dd.Width),
                            static_cast<unsigned long long>(dd.Height), static_cast<int>(dd.Format),
                            ring.generation(),
                            static_cast<unsigned long long>(ring.jumped()),
                            ring.fifo() ? "fifo" : "newest");
                std::printf("[colour] wgc_mean=%.1f (0=black, 255=white)\n", probe_last);
                std::fflush(stdout);
                diag_ok = diag_none = 0; diag_cap = 0;
            }
        }
        // 100ns 精度等待（高分辨率可等待计时器 + 末段自旋）。
        {
            double wake = next_vb;
            if (wake < t) { wake = t; }
            const double wait_t0 = now_ms();
            waitq.until_ms(wake);
            const double waked = now_ms();
            perf_wait_sum += waked - wait_t0;
            {
                const double we = waked - wake;   // >0 = 睡过头
                wait_err_sum += we; ++wait_err_n;
                if (we > wait_err_max) { wait_err_max = we; }
            }
        }
    }

    timeEndPeriod(1);

    // 26_CONSUMER_V2 §26.9：正常退出时**撤掉 credit 能力位**并唤醒生产者一次，
    // 让它立刻 free-run（不必等 200ms 看门狗）。缺陷版实测：consumer 退出后
    // 游戏仍被钉在 12Hz，就是因为生产者看不到“我已经走了”。
    if (credit_on && sync != nullptr) {
        sync->df_credit_flags = 0u;
        if (ev_ack != nullptr) { SetEvent(ev_ack); }
        std::printf("[credit] consumer leaving -> credit disabled on producer side\n");
        std::fflush(stdout);
    }

    writer.stop();   // 先把 metrics/JSONL 落盘
    if (game_gone) {
        // WER 证明退出路径会在 libxess_fg 的 DllMain detach 里 0xc0000005；
        // 游戏已经没了，直接硬退出（不跑 XeFG/ComPtr 析构），日志已 flush。
        std::printf("[exit] game window gone -> hard exit (skip XeFG teardown)\n");
        std::fflush(stdout);
        std::_Exit(0);
    }
    // 正常退出（用户关 consumer 窗口）：先关插值并等 GPU 静默，再销毁 XeFG。
    fg.set_enabled(false);
    if (d12 != nullptr && queue != nullptr) {
        ComPtr<ID3D12Fence> qf;
        if (SUCCEEDED(d12->CreateFence(0, D3D12_FENCE_FLAG_NONE, IID_PPV_ARGS(&qf))) && qf) {
            HANDLE qev = CreateEventW(nullptr, FALSE, FALSE, nullptr);
            if (qev != nullptr) {
                queue->Signal(qf.Get(), 1);
                qf->SetEventOnCompletion(1, qev);
                WaitForSingleObject(qev, 2000);
                CloseHandle(qev);
            }
        }
    }
    fg.shutdown();
    std::printf("[exit] consumer shutting down (clean)\n");
    std::fflush(stdout);
    if (sync) { UnmapViewOfFile(sync); }
    if (ev_present != nullptr) { CloseHandle(ev_present); }
    if (ev_ack != nullptr) { CloseHandle(ev_ack); }
    if (sync_map) { CloseHandle(sync_map); }
    if (mf) std::fclose(mf);
    if (ev_file != nullptr) { std::fclose(ev_file); ev_file = nullptr; }
    return 0;
}
#endif  // _WIN32
