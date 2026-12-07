// ============================================================================
//  mgpu_xessmfg / runtime / vrr_probe_win.cpp
//
//  **独立 VRR 探针**（不含 XeFG / 不含抓取 / 不含双卡）—— §27.5.9
//  "窗口 + 呈现层能否支持 VRR" 是可独立验证的前置问题；把它与 XeFG 混在一起调，
//  永远说不清是窗口的错还是库的错。本程序只回答一件事：
//      我按 R Hz 呈现时，显示器实际 vblank 是 1000/R ms（VRR 跟随）
//      还是恒定 1000/refresh ms（固定刷新）？
//
//  env: MGPU_VRR_RATE=111  MGPU_VRR_SECS=6  MGPU_VRR_EXCL=1
//       MGPU_VRR_VSYNC=1   MGPU_VRR_BUFFERS=3  MGPU_VRR_FG=1
//  out: [vrr] rate=111.0 presents=111/s present_avg=0.42ms vblank=9.03ms <<< VRR=YES
// ============================================================================
#include <windows.h>
#include <dxgi1_6.h>
#include <d3d12.h>
#include <wrl/client.h>
#include <cmath>
#include <cstdio>
#include <cstdlib>
#include <thread>

using Microsoft::WRL::ComPtr;

namespace {

double now_ms() {
    static LARGE_INTEGER f{};
    if (f.QuadPart == 0) { QueryPerformanceFrequency(&f); }
    LARGE_INTEGER c{}; QueryPerformanceCounter(&c);
    return 1000.0 * static_cast<double>(c.QuadPart) / static_cast<double>(f.QuadPart);
}

bool env_flag(const char* n, bool d) {
    const char* v = std::getenv(n);
    if (v == nullptr || v[0] == '\0') { return d; }
    return !(v[0] == '0' || v[0] == 'n' || v[0] == 'N' || v[0] == 'f' || v[0] == 'F');
}
int env_int(const char* n, int d) {
    const char* v = std::getenv(n);
    if (v == nullptr || v[0] == '\0') { return d; }
    return std::atoi(v);
}

LRESULT CALLBACK WndProc(HWND hw, UINT msg, WPARAM wp, LPARAM lp) {
    if (msg == WM_DESTROY) { PostQuitMessage(0); return 0; }
    if (msg == WM_SETCURSOR) { SetCursor(LoadCursorW(nullptr, MAKEINTRESOURCEW(32512))); return TRUE; }
    if (msg == WM_NCHITTEST) { return HTTRANSPARENT; }
    return DefWindowProcW(hw, msg, wp, lp);
}

// 连续两次 WaitForVBlank 的间隔 = 显示器**当前真实** vblank（ms）。
//   独占全屏下可靠；窗口化 / DWM 合成下会立即返回 -> 返回 0（不可测）。
double measure_vblank_ms(IDXGIOutput* out) {
    if (out == nullptr) { return 0.0; }
    LARGE_INTEGER qf{}, a{}, b{};
    QueryPerformanceFrequency(&qf);
    if (FAILED(out->WaitForVBlank())) { return 0.0; }
    QueryPerformanceCounter(&a);
    if (FAILED(out->WaitForVBlank())) { return 0.0; }
    QueryPerformanceCounter(&b);
    if (qf.QuadPart <= 0 || b.QuadPart <= a.QuadPart) { return 0.0; }
    const double vb = 1000.0 * static_cast<double>(b.QuadPart - a.QuadPart) /
                      static_cast<double>(qf.QuadPart);
    return (vb < 1.0) ? 0.0 : vb;
}

}  // namespace

int main() {
    (void)setvbuf(stdout, nullptr, _IONBF, 0);
    const int  secs    = env_int("MGPU_VRR_SECS", 6);
    int        bufs    = env_int("MGPU_VRR_BUFFERS", 3);
    const bool excl    = env_flag("MGPU_VRR_EXCL", false);
    const bool vsync   = env_flag("MGPU_VRR_VSYNC", false);
    const bool want_fg = env_flag("MGPU_VRR_FG", false);
    if (bufs < 2) { bufs = 2; }
    if (bufs > 4) { bufs = 4; }
    int rates[8]{}; int nrates = 0;
    if (const char* r = std::getenv("MGPU_VRR_RATE"); r != nullptr && r[0] != '\0') {
        char buf[128]{};
        std::snprintf(buf, sizeof(buf), "%s", r);
        for (char* p = buf; p != nullptr && nrates < 8;) {
            char* q = p;
            while (*q != '\0' && *q != ',' && *q != ' ') { ++q; }
            const bool end = (*q == '\0');
            *q = '\0';
            const int v = std::atoi(p);
            if (v >= 20 && v <= 480) { rates[nrates++] = v; }
            p = end ? nullptr : (q + 1);
        }
    }
    if (nrates == 0) {
        rates[nrates++] = 60; rates[nrates++] = 90; rates[nrates++] = 111; rates[nrates++] = 120;
    }
    std::printf("[vrr] probe excl=%d vsync=%d buffers=%d secs=%d rates=", excl ? 1 : 0,
                vsync ? 1 : 0, bufs, secs);
    for (int i = 0; i < nrates; ++i) { std::printf("%d ", rates[i]); }
    std::printf("\n");

    SetProcessDpiAwarenessContext(DPI_AWARENESS_CONTEXT_PER_MONITOR_AWARE_V2);
    (void)timeBeginPeriod(1);

    MONITORINFO mi{}; mi.cbSize = sizeof(mi);
    GetMonitorInfoW(MonitorFromPoint(POINT{ 0, 0 }, MONITOR_DEFAULTTOPRIMARY), &mi);
    const int mw = mi.rcMonitor.right - mi.rcMonitor.left;
    const int mh = mi.rcMonitor.bottom - mi.rcMonitor.top;

    WNDCLASSW wc{};
    wc.lpfnWndProc = WndProc;
    wc.hInstance = GetModuleHandleW(nullptr);
    wc.lpszClassName = L"mgpu_vrr_probe";
    wc.hCursor = LoadCursorW(nullptr, MAKEINTRESOURCEW(32512));
    RegisterClassW(&wc);
    HWND win = CreateWindowExW(WS_EX_TOPMOST | WS_EX_NOACTIVATE, L"mgpu_vrr_probe",
                               L"mgpu vrr probe", WS_POPUP, mi.rcMonitor.left,
                               mi.rcMonitor.top, mw, mh, nullptr, nullptr, wc.hInstance, nullptr);
    if (win == nullptr) { std::printf("[vrr] CreateWindow failed %lu\n", GetLastError()); return 1; }
    ShowWindow(win, SW_SHOWNOACTIVATE);
    std::printf("[vrr] window %dx%d at (%ld,%ld)\n", mw, mh,
                static_cast<long>(mi.rcMonitor.left), static_cast<long>(mi.rcMonitor.top));

    ComPtr<IDXGIFactory4> factory;
    if (FAILED(CreateDXGIFactory2(0, IID_PPV_ARGS(&factory)))) {
        std::printf("[vrr] factory failed\n"); return 1;
    }
    ComPtr<IDXGIAdapter1> pick;
    ComPtr<IDXGIOutput>   out;
    for (UINT i = 0;; ++i) {
        ComPtr<IDXGIAdapter1> a;
        if (factory->EnumAdapters1(i, &a) == DXGI_ERROR_NOT_FOUND) { break; }
        ComPtr<IDXGIOutput> o;
        if (SUCCEEDED(a->EnumOutputs(0, &o)) && o != nullptr) { pick = a; out = o; break; }
    }
    if (!pick) { std::printf("[vrr] no display adapter\n"); return 1; }
    {
        DXGI_ADAPTER_DESC1 ad{};
        pick->GetDesc1(&ad);
        std::printf("[vrr] adapter vendor=0x%04X device=0x%04X '%ls'\n", ad.VendorId,
                    ad.DeviceId, ad.Description);
    }

    // 只为给 CreateSwapChainForHwnd 一个有效的队列（不渲染，只 Present）
    ComPtr<ID3D12Device> dev;
    ComPtr<ID3D12CommandQueue> q;
    {
        if (FAILED(D3D12CreateDevice(pick.Get(), D3D_FEATURE_LEVEL_12_0, IID_PPV_ARGS(&dev)))) {
            std::printf("[vrr] D3D12CreateDevice failed\n"); return 1;
        }
        D3D12_COMMAND_QUEUE_DESC qd{};
        qd.Type = D3D12_COMMAND_LIST_TYPE_DIRECT;
        if (FAILED(dev->CreateCommandQueue(&qd, IID_PPV_ARGS(&q)))) {
            std::printf("[vrr] CreateCommandQueue failed\n"); return 1;
        }
    }

    DXGI_SWAP_CHAIN_DESC1 scd{};
    scd.Width = static_cast<UINT>(mw);
    scd.Height = static_cast<UINT>(mh);
    scd.Format = DXGI_FORMAT_R8G8B8A8_UNORM;
    scd.SampleDesc.Count = 1;
    scd.BufferUsage = DXGI_USAGE_RENDER_TARGET_OUTPUT;
    scd.BufferCount = static_cast<UINT>(bufs);
    scd.SwapEffect = DXGI_SWAP_EFFECT_FLIP_DISCARD;
    scd.AlphaMode = DXGI_ALPHA_MODE_IGNORE;
    bool tearing_ok = false;
    {
        ComPtr<IDXGIFactory5> f5;
        if (SUCCEEDED(factory.As(&f5)) && f5 != nullptr) {
            BOOL ok = FALSE;
            if (SUCCEEDED(f5->CheckFeatureSupport(DXGI_FEATURE_PRESENT_ALLOW_TEARING, &ok,
                                                  sizeof(ok)))) {
                tearing_ok = (ok != FALSE);
            }
        }
    }
    if (tearing_ok) { scd.Flags |= DXGI_SWAP_CHAIN_FLAG_ALLOW_TEARING; }
    ComPtr<IDXGISwapChain1> swap;
    const HRESULT hsc = factory->CreateSwapChainForHwnd(q.Get(), win, &scd, nullptr, nullptr, &swap);
    std::printf("[vrr] CreateSwapChainForHwnd hr=0x%08lX tearing=%d bufs=%u\n",
                static_cast<unsigned long>(hsc), tearing_ok ? 1 : 0, scd.BufferCount);
    if (FAILED(hsc)) { return 1; }

    if (excl) {
        Sleep(800);   // 等上一次显示模式切换稳定（否则回 DXGI_ERROR_NOT_CURRENTLY_AVAILABLE）
        const HRESULT fs = swap->SetFullscreenState(TRUE, out.Get());
        BOOL now = FALSE;
        swap->GetFullscreenState(&now, nullptr);
        std::printf("[vrr] SetFullscreenState(TRUE) hr=0x%08lX now=%d\n",
                    static_cast<unsigned long>(fs), now ? 1 : 0);
    }
    if (want_fg) {
        const HWND fgh = GetForegroundWindow();
        const DWORD ftid = (fgh != nullptr) ? GetWindowThreadProcessId(fgh, nullptr) : 0u;
        const DWORD mtid = GetCurrentThreadId();
        if (ftid != 0u && ftid != mtid) { (void)AttachThreadInput(mtid, ftid, TRUE); }
        BringWindowToTop(win);
        SetForegroundWindow(win);
        if (ftid != 0u && ftid != mtid) { (void)AttachThreadInput(mtid, ftid, FALSE); }
        std::printf("[vrr] fg request: fg=%p us=%p\n",
                    static_cast<void*>(GetForegroundWindow()), static_cast<void*>(win));
    }


    // ★ 让后缓冲进入 PRESENT 状态（**独占全屏下 Present 的硬性要求**；
    //   之前没做 -> B 段 presents=0，被误读成"VRR 没生效"）。
    ComPtr<ID3D12CommandAllocator> alloc;
    ComPtr<ID3D12GraphicsCommandList> clist;
    ComPtr<ID3D12Fence> fence;
    uint64_t fval = 0;
    if (SUCCEEDED(dev->CreateCommandAllocator(D3D12_COMMAND_LIST_TYPE_DIRECT, IID_PPV_ARGS(&alloc))) &&
        SUCCEEDED(dev->CreateCommandList(0, D3D12_COMMAND_LIST_TYPE_DIRECT, alloc.Get(), nullptr,
                                         IID_PPV_ARGS(&clist))) &&
        SUCCEEDED(dev->CreateFence(0, D3D12_FENCE_FLAG_NONE, IID_PPV_ARGS(&fence)))) {
        for (UINT i = 0; i < scd.BufferCount; ++i) {
            ComPtr<ID3D12Resource> b;
            if (FAILED(swap->GetBuffer(i, IID_PPV_ARGS(&b)))) { continue; }
            D3D12_RESOURCE_BARRIER bar{};
            bar.Type = D3D12_RESOURCE_BARRIER_TYPE_TRANSITION;
            bar.Transition.pResource = b.Get();
            bar.Transition.Subresource = D3D12_RESOURCE_BARRIER_ALL_SUBRESOURCES;
            bar.Transition.StateBefore = D3D12_RESOURCE_STATE_COMMON;
            bar.Transition.StateAfter = D3D12_RESOURCE_STATE_PRESENT;
            clist->ResourceBarrier(1, &bar);
        }
        clist->Close();
        ID3D12CommandList* ls[1] = { clist.Get() };
        q->ExecuteCommandLists(1, ls);
        q->Signal(fence.Get(), ++fval);
        HANDLE ev = CreateEventW(nullptr, FALSE, FALSE, nullptr);
        if (ev != nullptr) {
            fence->SetEventOnCompletion(fval, ev);
            WaitForSingleObject(ev, 2000);
            CloseHandle(ev);
        }
        std::printf("[vrr] back buffers -> PRESENT ok\n");
    } else {
        std::printf("[vrr] WARN: could not prepare back buffers (present may fail in FS)\n");
    }

    bool quit = false;
    for (int ri = 0; ri < nrates && !quit; ++ri) {
        const double hz = static_cast<double>(rates[ri]);
        const double period = 1000.0 / hz;
        double next = now_ms();
        uint32_t p_since = 0;
        uint32_t p_fail = 0;
        double pres_sum = 0.0;
        double last_rep = now_ms();
        const double t_end = now_ms() + 1000.0 * static_cast<double>(secs);
        while (now_ms() < t_end && !quit) {
            MSG m{};
            while (PeekMessageW(&m, nullptr, 0, 0, PM_REMOVE)) {
                if (m.message == WM_QUIT) { quit = true; }
                TranslateMessage(&m); DispatchMessageW(&m);
            }
            if (quit) { break; }
            // 按目标周期节拍（到点就 present；来不及就不等 —— 与 v3 的"不追帧"一致）
            const double t = now_ms();
            if (next > t + 0.2) {
                std::this_thread::sleep_for(
                    std::chrono::microseconds(static_cast<int>((next - t) * 1000.0)));
            }
            if (next <= t) { next = t + period; } else { next += period; }

            const UINT flags = (!vsync && tearing_ok) ? DXGI_PRESENT_ALLOW_TEARING : 0u;
            const double p0 = now_ms();
            const HRESULT hr = swap->Present(vsync ? 1u : 0u, flags);
            const double dt = now_ms() - p0;
            if (SUCCEEDED(hr)) { ++p_since; pres_sum += dt; } else { ++p_fail; }

            const double tn = now_ms();
            if (tn - last_rep >= 1000.0) {
                last_rep = tn;
                // vblank 取 3 次采样的**最小**值（去掉偶发合成延迟造成的偏大值）
                double vb = 0.0;
                for (int k = 0; k < 3; ++k) {
                    const double v = measure_vblank_ms(out.Get());
                    if (v > 0.5 && (vb <= 0.0 || v < vb)) { vb = v; }
                }
                const bool vrr = (vb > 0.5) && (std::fabs(vb - period) < period * 0.30);
                std::printf("[vrr] rate=%.1f  presents=%u/s  fail=%u  present_avg=%.2fms"
                            "  vblank=%.2fms  <<< VRR=%s\n",
                            hz, p_since, p_fail, (p_since > 0) ? (pres_sum / p_since) : 0.0, vb,
                            vrr ? "YES" : ((vb > 0.5) ? "NO" : "UNKNOWN(windowed)"));
                p_since = 0;
                pres_sum = 0.0;
                p_fail = 0;
            }
        }
    }
    if (excl) {
        (void)swap->SetFullscreenState(FALSE, nullptr);
        Sleep(800);   // 让桌面模式恢复，下一段再进全屏才不会 NOT_CURRENTLY_AVAILABLE
    }
    std::printf("[vrr] done\n");
    DestroyWindow(win);
    return 0;
}

