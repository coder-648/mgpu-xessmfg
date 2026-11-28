// ============================================================================
// swapchain_leak - does an AMD flip-model swap chain leak per flip, all by itself?
//
// Why this program exists (2026-11-28, DESIGN_RENDER_SIDE 7.13-7.19):
//   dynamic_frame leaks ~12.7 KB of host memory per image delivered to the
//   swap chain (12.6 KB/flip at k=4/30 fps, 12.8 KB at k=2/60 fps, 12.9 KB in
//   the --no-fg group at 60 fps). That number survives every k and every
//   limiter setting, and VRAM / non-local / handles stay flat.
//
//   Two vendors' code sits on that boundary and the consumer cannot separate
//   them by configuration: libxess_fg owns the proxy swap chain (--no-fg only
//   stops interpolation - the DLL is still loaded, InitFromSwapChainDesc still
//   runs and every Present still goes through xefgSwapChainPresent), and the
//   AMD UMD owns every flip.
//
//   This program removes Intel completely: no libxess_fg.dll, no libxell.dll,
//   no XeFG swap chain - just D3D12 + CreateSwapChainForHwnd + Present(0, 0),
//   with the parameters the consumer uses (4K, R10G10B10A2, FLIP_DISCARD,
//   2 buffers, max frame latency 1, HDR10 colour space, 120 flips/s).
//
//   Read the result:
//     ~13 KB/flip  -> the allocation happens with no Intel code in the process
//                     => AMD UMD (or DXGI) per flip. A driver downgrade is the
//                        right next step, and this is the minimal AMD repro.
//     ~0 KB/flip   -> the allocation needs libxess_fg / libxell
//                     => Intel; no AMD or driver action will help.
//
// Build (repo root, WSL):   ./scripts/build_m0.sh swapchain_leak
// Build (Windows prompt):   tests\swapchain_leak\build.bat <repo> swapchain_leak.cpp
//
// Run:  swapchain_leak.exe [--sec 120] [--rate 120] [--buffers 2]
//                          [--sdr] [--tearing] [--w 3840] [--h 2160]
//                          [--adapter N] [--no-topmost] [--csv <path>]
//
// Everything printed is ASCII so it can be pasted into a report as-is.
// ============================================================================

#include <windows.h>
#include <dxgi1_6.h>
#include <d3d12.h>
#include <psapi.h>
#include <timeapi.h>
#include <wrl/client.h>

#include <cmath>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <vector>

using Microsoft::WRL::ComPtr;

// ---------------------------------------------------------------- options ---
struct Options {
    int    sec        = 120;
    int    rate       = 120;    // flips per second we pace to
    int    buffers    = 2;
    int    width      = 0;      // 0: the monitor's own size
    int    height     = 0;
    int    adapter    = -1;     // -1: the adapter that drives the primary monitor
    bool   sdr        = false;  // keep the default colour space instead of HDR10
    bool   tearing    = false;  // DXGI_SWAP_CHAIN_FLAG_ALLOW_TEARING + Present flag
    bool   topmost    = true;
    const char* csv   = "swapchain_leak.csv";
};

static Options g_opt;

// ------------------------------------------------------------------ window ---
static LRESULT CALLBACK wnd_proc(HWND h, UINT m, WPARAM w, LPARAM l)
{
    if (m == WM_DESTROY) { PostQuitMessage(0); return 0; }
    return DefWindowProcW(h, m, w, l);
}

static HWND create_window(const RECT& target, int w, int h, bool topmost)
{
    WNDCLASSEXW wc{};
    wc.cbSize        = sizeof(wc);
    wc.lpfnWndProc   = wnd_proc;
    wc.hInstance     = GetModuleHandleW(nullptr);
    wc.hCursor       = LoadCursorW(nullptr, reinterpret_cast<LPCWSTR>(IDC_ARROW));
    wc.lpszClassName = L"mgpu_swapchain_leak";
    if (!RegisterClassExW(&wc) && GetLastError() != ERROR_CLASS_ALREADY_EXISTS) {
        printf("[leak] RegisterClassExW failed err=%lu\n", GetLastError());
    }

    // Default to the monitor's own size so the flip chain always matches the display;
    // --w/--h force a smaller window (and a smaller swap chain).
    const int cw = (w > 0) ? w : static_cast<int>(target.right - target.left);
    const int ch = (h > 0) ? h : static_cast<int>(target.bottom - target.top);

    DWORD ex = WS_EX_TOOLWINDOW;
    if (topmost) { ex |= WS_EX_TOPMOST; }
    const HWND hwnd = CreateWindowExW(ex, wc.lpszClassName, L"swapchain_leak",
                                      WS_POPUP, target.left, target.top, cw, ch,
                                      nullptr, nullptr, wc.hInstance, nullptr);
    if (!hwnd) {
        printf("[leak] CreateWindowExW failed err=%lu\n", GetLastError());
        return nullptr;
    }
    ShowWindow(hwnd, SW_SHOW);
    UpdateWindow(hwnd);
    return hwnd;
}

// ----------------------------------------------------------------- adapter ---
struct Pick {
    ComPtr<IDXGIAdapter1> adapter;
    HMONITOR monitor = nullptr;
    RECT     rect{};        // where the window goes (that output's desktop rect)
};

// Enumerates every adapter and every output it drives, then answers the only question
// that matters for CreateSwapChainForHwnd: which adapter owns the monitor we present on.
// --adapter N forces the Nth hardware adapter and puts the window on its output, which
// is how the NVIDIA card is tested with the same binary.
static Pick pick_adapter(IDXGIFactory4* f4, int want)
{
    Pick pick;
    const HMONITOR primary = MonitorFromPoint(POINT{0, 0}, MONITOR_DEFAULTTOPRIMARY);
    int hw_index = -1;

    for (unsigned i = 0;; ++i) {
        ComPtr<IDXGIAdapter1> a;
        if (f4->EnumAdapters1(i, &a) == DXGI_ERROR_NOT_FOUND) { break; }
        DXGI_ADAPTER_DESC1 d{};
        a->GetDesc1(&d);
        if (d.Flags & DXGI_ADAPTER_FLAG_SOFTWARE) { continue; }
        ++hw_index;
        printf("[leak] adapter %d: '%ls' vram=%llu MB luid=%08lX:%08lX\n", hw_index,
               d.Description,
               static_cast<unsigned long long>(d.DedicatedVideoMemory >> 20),
               static_cast<unsigned long>(d.AdapterLuid.HighPart),
               static_cast<unsigned long>(d.AdapterLuid.LowPart));

        const bool wanted = (want < 0) ? false : (hw_index == want);
        for (unsigned j = 0;; ++j) {
            ComPtr<IDXGIOutput> out;
            if (a->EnumOutputs(j, &out) == DXGI_ERROR_NOT_FOUND) { break; }
            DXGI_OUTPUT_DESC od{};
            out->GetDesc(&od);
            const bool is_primary = (od.Monitor == primary);
            printf("[leak]   '%ls' output %u %p %ld,%ld-%ld,%ld%s\n", d.Description, j,
                   reinterpret_cast<void*>(od.Monitor),
                   od.DesktopCoordinates.left, od.DesktopCoordinates.top,
                   od.DesktopCoordinates.right, od.DesktopCoordinates.bottom,
                   is_primary ? "  <== primary" : "");

            const bool take = (want >= 0) ? wanted : is_primary;
            if (take && !pick.adapter) {
                pick.adapter = a;
                pick.monitor = od.Monitor;
                pick.rect    = od.DesktopCoordinates;
            }
        }
    }

    if (!pick.adapter) {
        // No output matched (headless/remote session): fall back to the primary monitor's
        // rect and let D3D12CreateDevice pick the adapter.
        MONITORINFO mi{}; mi.cbSize = sizeof(mi);
        if (GetMonitorInfoW(primary, &mi)) { pick.rect = mi.rcMonitor; }
        printf("[leak] note: no adapter output matched - placing the window on the primary"
               " monitor rect %ld,%ld-%ld,%ld\n",
               pick.rect.left, pick.rect.top, pick.rect.right, pick.rect.bottom);
    } else if (want >= 0) {
        printf("[leak] --adapter %d: the window goes on its output %p\n", want,
               reinterpret_cast<void*>(pick.monitor));
    }
    return pick;
}

// ----------------------------------------------------------------- options ---
static bool parse(int argc, char** argv)
{
    auto need = [&](int& i) -> const char* { return (i + 1 < argc) ? argv[++i] : nullptr; };
    for (int i = 1; i < argc; ++i) {
        const char* a = argv[i];
        if (!strcmp(a, "--sec"))           { if (const char* v = need(i)) { g_opt.sec = atoi(v); } }
        else if (!strcmp(a, "--rate"))     { if (const char* v = need(i)) { g_opt.rate = atoi(v); } }
        else if (!strcmp(a, "--buffers"))  { if (const char* v = need(i)) { g_opt.buffers = atoi(v); } }
        else if (!strcmp(a, "--w"))        { if (const char* v = need(i)) { g_opt.width = atoi(v); } }
        else if (!strcmp(a, "--h"))        { if (const char* v = need(i)) { g_opt.height = atoi(v); } }
        else if (!strcmp(a, "--adapter"))  { if (const char* v = need(i)) { g_opt.adapter = atoi(v); } }
        else if (!strcmp(a, "--csv"))      { if (const char* v = need(i)) { g_opt.csv = v; } }
        else if (!strcmp(a, "--sdr"))      { g_opt.sdr = true; }
        else if (!strcmp(a, "--tearing"))  { g_opt.tearing = true; }
        else if (!strcmp(a, "--no-topmost")) { g_opt.topmost = false; }
        else if (!strcmp(a, "--help") || !strcmp(a, "-h")) {
            printf("usage: swapchain_leak [--sec 120] [--rate 120] [--buffers 2]"
                   " [--w 3840] [--h 2160] [--adapter N] [--sdr] [--tearing]"
                   " [--no-topmost] [--csv path]\n");
            return false;
        } else {
            printf("[leak] unknown argument '%s' (try --help)\n", a);
            return false;
        }
    }
    if (g_opt.sec < 5 || g_opt.sec > 3600) {
        printf("[leak] --sec %d out of range (5..3600)\n", g_opt.sec); return false;
    }
    if (g_opt.rate < 1 || g_opt.rate > 1000) {
        printf("[leak] --rate %d out of range (1..1000)\n", g_opt.rate); return false;
    }
    if (g_opt.buffers < 2 || g_opt.buffers > 4) {
        printf("[leak] --buffers %d out of range (2..4)\n", g_opt.buffers); return false;
    }
    return true;
}

// --------------------------------------------------------------------- qpc ---
static double g_qpc_hz = 0.0;

static double qpc_ms()
{
    LARGE_INTEGER c;
    QueryPerformanceCounter(&c);
    return static_cast<double>(c.QuadPart) * 1000.0 / g_qpc_hz;
}

static void sleep_until_ms(double target)
{
    // Coarse sleep first, then a tight spin: Sleep() alone is 1-15 ms granular.
    for (;;) {
        const double left = target - qpc_ms();
        if (left <= 0.0) { return; }
        if (left > 2.0)  { Sleep(static_cast<DWORD>(left - 1.0)); }
        else             { SwitchToThread(); }
    }
}

// ----------------------------------------------------------------- samples ---
struct Sample {
    double   t_s;
    double   ws_mb;
    double   commit_mb;
    unsigned handles;
    double   flips;
};

static double ws_of(const Sample& s)      { return s.ws_mb; }
static double commit_of(const Sample& s)  { return s.commit_mb; }
static double handles_of(const Sample& s) { return static_cast<double>(s.handles); }

// Least-squares slope of a sample field over time, in field-units per second.
static double slope_per_s(const std::vector<Sample>& v, double (*get)(const Sample&))
{
    const size_t n = v.size();
    if (n < 3) { return 0.0; }
    double sx = 0, sy = 0;
    for (const Sample& s : v) { sx += s.t_s; sy += get(s); }
    const double mx = sx / static_cast<double>(n);
    const double my = sy / static_cast<double>(n);
    double sxx = 0, sxy = 0;
    for (const Sample& s : v) {
        const double dx = s.t_s - mx;
        sxx += dx * dx;
        sxy += dx * (get(s) - my);
    }
    return (sxx > 0.0) ? sxy / sxx : 0.0;
}

int main(int argc, char** argv)
{
    if (!parse(argc, argv)) { return 2; }
    setvbuf(stdout, nullptr, _IONBF, 0);   // unbuffered: an interrupted run still prints
    SetProcessDpiAwarenessContext(DPI_AWARENESS_CONTEXT_PER_MONITOR_AWARE_V2);
    timeBeginPeriod(1);
    LARGE_INTEGER f;
    QueryPerformanceFrequency(&f);
    g_qpc_hz = static_cast<double>(f.QuadPart);

    printf("[leak] swapchain_leak - a plain DXGI flip chain, no XeFG, no XeLL\n");
    printf("[leak] %d s at %d flips/s, R10G10B10A2, FLIP_DISCARD, buffers=%d,"
           " hdr10=%d tearing=%d\n",
           g_opt.sec, g_opt.rate, g_opt.buffers, g_opt.sdr ? 0 : 1, g_opt.tearing ? 1 : 0);

    // ---- factory, adapter, window ------------------------------------------
    ComPtr<IDXGIFactory4> f4;
    HRESULT hr = CreateDXGIFactory2(0, IID_PPV_ARGS(&f4));
    if (FAILED(hr)) {
        printf("[leak] CreateDXGIFactory2 hr=0x%08lX\n", static_cast<unsigned long>(hr));
        return 4;
    }

    Pick pick = pick_adapter(f4.Get(), g_opt.adapter);
    const HWND hwnd = create_window(pick.rect, g_opt.width, g_opt.height, g_opt.topmost);
    if (!hwnd) { return 3; }

    ComPtr<IDXGIAdapter1> adapter = pick.adapter;
    char gpu_name[128] = "(default adapter)";
    if (adapter) {
        DXGI_ADAPTER_DESC1 ad{};
        adapter->GetDesc1(&ad);
        snprintf(gpu_name, sizeof(gpu_name), "%ls", ad.Description);
        printf("[leak] using: '%s'\n", gpu_name);
        LARGE_INTEGER umd{};
        if (SUCCEEDED(adapter->CheckInterfaceSupport(__uuidof(IDXGIDevice), &umd))) {
            printf("[leak] driver (UMD): %lu.%lu.%lu.%lu\n",
                   HIWORD(umd.HighPart), LOWORD(umd.HighPart),
                   HIWORD(umd.LowPart), LOWORD(umd.LowPart));
        }
    } else {
        printf("[leak] using: the default D3D12 adapter\n");
    }

    ComPtr<ID3D12Device> device;
    hr = D3D12CreateDevice(adapter.Get(), D3D_FEATURE_LEVEL_11_0, IID_PPV_ARGS(&device));
    if (FAILED(hr)) {
        printf("[leak] D3D12CreateDevice hr=0x%08lX\n", static_cast<unsigned long>(hr));
        return 5;
    }

    D3D12_COMMAND_QUEUE_DESC qd{};
    qd.Type = D3D12_COMMAND_LIST_TYPE_DIRECT;
    ComPtr<ID3D12CommandQueue> queue;
    hr = device->CreateCommandQueue(&qd, IID_PPV_ARGS(&queue));
    if (FAILED(hr)) {
        printf("[leak] CreateCommandQueue hr=0x%08lX\n", static_cast<unsigned long>(hr));
        return 5;
    }

    ComPtr<IDXGIFactory2> factory;
    if (adapter) { hr = adapter->GetParent(IID_PPV_ARGS(&factory)); }
    if (!factory) { factory = f4; }

    // ---- swap chain ---------------------------------------------------------
    // The size follows the window, so "--adapter 1" compares the same program on a
    // different display instead of stretching a 4K chain onto a smaller one.
    RECT client{};
    GetClientRect(hwnd, &client);
    const UINT sc_w = (g_opt.width  > 0) ? static_cast<UINT>(g_opt.width)
                                         : static_cast<UINT>(client.right - client.left);
    const UINT sc_h = (g_opt.height > 0) ? static_cast<UINT>(g_opt.height)
                                         : static_cast<UINT>(client.bottom - client.top);
    printf("[leak] window %ld,%ld-%ld,%ld  swap chain %ux%u\n", pick.rect.left,
           pick.rect.top, pick.rect.right, pick.rect.bottom, sc_w, sc_h);

    DXGI_SWAP_CHAIN_DESC1 sc{};
    sc.Width            = sc_w;
    sc.Height           = sc_h;
    sc.Format           = DXGI_FORMAT_R10G10B10A2_UNORM;
    sc.SampleDesc.Count = 1;
    sc.BufferUsage      = DXGI_USAGE_RENDER_TARGET_OUTPUT;
    sc.BufferCount      = static_cast<UINT>(g_opt.buffers);
    sc.Scaling          = DXGI_SCALING_STRETCH;
    sc.SwapEffect       = DXGI_SWAP_EFFECT_FLIP_DISCARD;
    sc.AlphaMode        = DXGI_ALPHA_MODE_IGNORE;
    if (g_opt.tearing) { sc.Flags |= DXGI_SWAP_CHAIN_FLAG_ALLOW_TEARING; }

    DXGI_SWAP_CHAIN_FULLSCREEN_DESC fs{};
    fs.Windowed = TRUE;

    ComPtr<IDXGISwapChain1> sc1;
    hr = factory->CreateSwapChainForHwnd(queue.Get(), hwnd, &sc, &fs, nullptr, &sc1);
    printf("[leak] CreateSwapChainForHwnd: hr=0x%08lX\n", static_cast<unsigned long>(hr));
    if (FAILED(hr)) {
        printf("[leak] hint: the adapter must drive the monitor the window is on;"
               " check the per-adapter output lines above and try --adapter N\n");
        return 6;
    }

    ComPtr<IDXGISwapChain2> sc2;
    if (SUCCEEDED(sc1.As(&sc2))) {
        const HRESULT lh = sc2->SetMaximumFrameLatency(1);
        printf("[leak] SetMaximumFrameLatency(1): hr=0x%08lX\n",
               static_cast<unsigned long>(lh));
    }
    // SetColorSpace1 and GetCurrentBackBufferIndex live on IDXGISwapChain3.
    ComPtr<IDXGISwapChain3> sc3;
    sc1.As(&sc3);
    if (!g_opt.sdr) {
        const HRESULT ch = (sc3 != nullptr)
                               ? sc3->SetColorSpace1(DXGI_COLOR_SPACE_RGB_FULL_G2084_NONE_P2020)
                               : E_NOINTERFACE;
        printf("[leak] SetColorSpace1(HDR10): hr=0x%08lX\n",
               static_cast<unsigned long>(ch));
    }

    // ---- RTV heap -----------------------------------------------------------
    D3D12_DESCRIPTOR_HEAP_DESC hd{};
    hd.Type           = D3D12_DESCRIPTOR_HEAP_TYPE_RTV;
    hd.NumDescriptors = static_cast<UINT>(g_opt.buffers);
    ComPtr<ID3D12DescriptorHeap> rtv_heap;
    hr = device->CreateDescriptorHeap(&hd, IID_PPV_ARGS(&rtv_heap));
    if (FAILED(hr)) {
        printf("[leak] CreateDescriptorHeap hr=0x%08lX\n", static_cast<unsigned long>(hr));
        return 7;
    }

    const UINT rtv_size = device->GetDescriptorHandleIncrementSize(
        D3D12_DESCRIPTOR_HEAP_TYPE_RTV);
    std::vector<ComPtr<ID3D12Resource>> back_buffers(static_cast<size_t>(g_opt.buffers));
    std::vector<bool> first_use(static_cast<size_t>(g_opt.buffers), true);
    D3D12_CPU_DESCRIPTOR_HANDLE rtv = rtv_heap->GetCPUDescriptorHandleForHeapStart();
    for (int i = 0; i < g_opt.buffers; ++i) {
        hr = sc1->GetBuffer(static_cast<UINT>(i), IID_PPV_ARGS(&back_buffers[i]));
        if (FAILED(hr)) {
            printf("[leak] GetBuffer(%d) hr=0x%08lX\n", i,
                   static_cast<unsigned long>(hr));
            return 7;
        }
        device->CreateRenderTargetView(back_buffers[i].Get(), nullptr, rtv);
        rtv.ptr += rtv_size;
    }

    ComPtr<ID3D12CommandAllocator> alloc;
    hr = device->CreateCommandAllocator(D3D12_COMMAND_LIST_TYPE_DIRECT,
                                       IID_PPV_ARGS(&alloc));
    if (FAILED(hr)) {
        printf("[leak] CreateCommandAllocator hr=0x%08lX\n", static_cast<unsigned long>(hr));
        return 7;
    }
    ComPtr<ID3D12GraphicsCommandList> list;
    hr = device->CreateCommandList(0, D3D12_COMMAND_LIST_TYPE_DIRECT, alloc.Get(),
                                   nullptr, IID_PPV_ARGS(&list));
    if (FAILED(hr)) {
        printf("[leak] CreateCommandList hr=0x%08lX\n", static_cast<unsigned long>(hr));
        return 7;
    }
    list->Close();

    ComPtr<ID3D12Fence> fence;
    hr = device->CreateFence(0, D3D12_FENCE_FLAG_NONE, IID_PPV_ARGS(&fence));
    if (FAILED(hr)) {
        printf("[leak] CreateFence hr=0x%08lX\n", static_cast<unsigned long>(hr));
        return 7;
    }
    HANDLE fence_event = CreateEventW(nullptr, FALSE, FALSE, nullptr);
    if (!fence_event) {
        printf("[leak] CreateEventW err=%lu\n", GetLastError());
        return 7;
    }
    UINT64 fence_value = 0;

    // ---- present loop -------------------------------------------------------
    FILE* csv = nullptr;
    if (g_opt.csv && g_opt.csv[0]) {
        csv = fopen(g_opt.csv, "w");
        if (csv) { fprintf(csv, "t_s,ws_mb,commit_mb,handles,flips\n"); }
    }

    const double period_ms = 1000.0 / static_cast<double>(g_opt.rate);
    const double t0 = qpc_ms();
    double next        = t0;
    double next_sample = t0;
    double next_print  = t0 + 5000.0;
    long long flips    = 0;
    bool quit          = false;
    std::vector<Sample> samples;

    printf("[leak] presenting - close the window or press Ctrl+C to stop early\n");
    while (!quit) {
        if (qpc_ms() - t0 >= static_cast<double>(g_opt.sec) * 1000.0) { break; }

        // pace to the requested flip rate
        sleep_until_ms(next);
        next += period_ms;
        if (next < qpc_ms() - 1000.0) { next = qpc_ms(); }   // fell behind: resync
        const double now = qpc_ms();

        MSG msg;
        while (PeekMessageW(&msg, nullptr, 0, 0, PM_REMOVE)) {
            if (msg.message == WM_QUIT) { quit = true; }
            TranslateMessage(&msg);
            DispatchMessageW(&msg);
        }
        if (quit) { break; }

        // the previous submission must be done before the allocator is reset
        if (fence_value > 0 && fence->GetCompletedValue() < fence_value) {
            fence->SetEventOnCompletion(fence_value, fence_event);
            WaitForSingleObject(fence_event, 1000);
        }

        const UINT idx = sc3 ? sc3->GetCurrentBackBufferIndex() : 0u;
        if (idx >= static_cast<UINT>(g_opt.buffers)) { continue; }

        D3D12_RESOURCE_BARRIER to_rt{};
        to_rt.Type  = D3D12_RESOURCE_BARRIER_TYPE_TRANSITION;
        to_rt.Flags = D3D12_RESOURCE_BARRIER_FLAG_NONE;
        to_rt.Transition.pResource   = back_buffers[idx].Get();
        to_rt.Transition.Subresource = D3D12_RESOURCE_BARRIER_ALL_SUBRESOURCES;
        to_rt.Transition.StateBefore = first_use[idx] ? D3D12_RESOURCE_STATE_COMMON
                                                      : D3D12_RESOURCE_STATE_PRESENT;
        to_rt.Transition.StateAfter  = D3D12_RESOURCE_STATE_RENDER_TARGET;

        D3D12_RESOURCE_BARRIER to_present = to_rt;
        to_present.Transition.StateBefore = D3D12_RESOURCE_STATE_RENDER_TARGET;
        to_present.Transition.StateAfter  = D3D12_RESOURCE_STATE_PRESENT;

        D3D12_CPU_DESCRIPTOR_HANDLE h{};
        h.ptr = rtv_heap->GetCPUDescriptorHandleForHeapStart().ptr +
                static_cast<SIZE_T>(idx) * rtv_size;

        // A slow brightness ramp makes it obvious on screen that flips are flowing.
        const float level = 0.10f + 0.10f * static_cast<float>(
            0.5 + 0.5 * sin((now - t0) / 700.0));
        const float clear[4] = { level, level * 0.6f, level * 0.3f, 1.0f };

        alloc->Reset();
        list->Reset(alloc.Get(), nullptr);
        list->ResourceBarrier(1, &to_rt);
        list->ClearRenderTargetView(h, clear, 0, nullptr);
        list->ResourceBarrier(1, &to_present);
        list->Close();
        ID3D12CommandList* lists[] = { list.Get() };
        queue->ExecuteCommandLists(1, lists);
        queue->Signal(fence.Get(), ++fence_value);

        const UINT flags = g_opt.tearing ? DXGI_PRESENT_ALLOW_TEARING : 0u;
        const HRESULT ph = sc1->Present(0, flags);
        if (ph == DXGI_ERROR_DEVICE_REMOVED) {
            printf("[leak] Present: DEVICE_REMOVED\n");
            break;
        }
        first_use[idx] = false;
        ++flips;

        // sample every 250 ms
        if (now >= next_sample) {
            PROCESS_MEMORY_COUNTERS_EX pmc{};
            pmc.cb = sizeof(pmc);
            Sample s{};
            if (GetProcessMemoryInfo(GetCurrentProcess(),
                                     reinterpret_cast<PROCESS_MEMORY_COUNTERS*>(&pmc),
                                     sizeof(pmc))) {
                s.ws_mb     = static_cast<double>(pmc.WorkingSetSize) / 1048576.0;
                s.commit_mb = static_cast<double>(pmc.PagefileUsage) / 1048576.0;
            }
            DWORD handles = 0;
            GetProcessHandleCount(GetCurrentProcess(), &handles);
            s.handles = handles;
            s.t_s     = (now - t0) / 1000.0;
            s.flips   = static_cast<double>(flips);
            samples.push_back(s);
            if (csv) {
                fprintf(csv, "%.3f,%.1f,%.1f,%u,%lld\n", s.t_s, s.ws_mb, s.commit_mb,
                        s.handles, flips);
                fflush(csv);
            }
            next_sample += 250.0;
        }
        if (now >= next_print && !samples.empty()) {
            const Sample& s = samples.back();
            printf("[leak] t=%6.1fs  flips/s=%.1f  ws=%.1f MB  commit=%.1f MB  handles=%u\n",
                   s.t_s, (s.t_s > 0.0) ? s.flips / s.t_s : 0.0, s.ws_mb, s.commit_mb,
                   s.handles);
            next_print += 5000.0;
        }
    }

    // ---- verdict ------------------------------------------------------------
    const double span = (qpc_ms() - t0) / 1000.0;
    if (csv) { fclose(csv); }
    if (fence_value > 0) {
        fence->SetEventOnCompletion(fence_value, fence_event);
        WaitForSingleObject(fence_event, 2000);
    }
    CloseHandle(fence_event);

    // Skip the first 3 s: swap chain creation, the first presents and the DWM
    // hand-over all allocate, and every earlier group showed the same 3.3 MB/s
    // start-up ramp before the steady rate.
    std::vector<Sample> steady;
    for (const Sample& s : samples) {
        if (s.t_s >= 3.0) { steady.push_back(s); }
    }
    if (steady.size() < 6) {
        printf("[leak] not enough samples (%zu) - run longer\n", steady.size());
        timeEndPeriod(1);
        return 8;
    }

    const double rate     = (span > 0.1) ? static_cast<double>(flips) / span : 0.0;
    const double ws_slope = slope_per_s(steady, ws_of);
    const double cm_slope = slope_per_s(steady, commit_of);
    const double h_slope  = slope_per_s(steady, handles_of);
    const Sample& first   = steady.front();
    const Sample& last    = steady.back();
    const double kb_flip  = (rate > 0.5) ? ws_slope * 1024.0 / rate : 0.0;
    const double kb_flip_c = (rate > 0.5) ? cm_slope * 1024.0 / rate : 0.0;

    printf("\n[leak] ==== result ====\n");
    printf("[leak] adapter: %s\n", gpu_name);
    printf("[leak] %lld flips in %.1f s = %.1f flips/s\n", flips, span, rate);
    printf("[leak] ws     %6.1f -> %6.1f MB   lsq %+.3f MB/s   (%+.1f MB)\n",
           first.ws_mb, last.ws_mb, ws_slope, last.ws_mb - first.ws_mb);
    printf("[leak] commit %6.1f -> %6.1f MB   lsq %+.3f MB/s\n",
           first.commit_mb, last.commit_mb, cm_slope);
    printf("[leak] handles %5.1f -> %5.1f      lsq %+.2f /s\n",
           handles_of(first), handles_of(last), h_slope);
    printf("[leak] per flip: %.1f KB ws  (%.1f KB commit)\n", kb_flip, kb_flip_c);
    printf("\n[leak] read it like this (DESIGN_RENDER_SIDE 7.19):\n");

    // 2026-11-28 measured on this machine, same binary:
    //   AMD RX 6750 GRE  32.0.21045.29003  120 flips/s  +1.57 MB/s  13.4 KB/flip
    //                                    60 flips/s  +0.77 MB/s  13.2 KB/flip
    //                    SDR            120 flips/s  +1.53 MB/s  13.0 KB/flip
    //   NVIDIA 3080 Ti   32.0.16.1742     120 flips/s  -0.02 MB/s  -0.2 KB/flip
    if (kb_flip >= 6.0) {
        printf("[leak]   ~13 KB/flip on THIS adapter => its UMD allocates per flip.\n");
        printf("[leak]   The consumer's 12.7 KB/image is therefore explained: it is the\n");
        printf("[leak]   flip itself, not libxess_fg and not our frame code.\n");
        printf("[leak]   Next: --adapter <n> on a card from another vendor (a flat result\n");
        printf("[leak]   there proves the runtime is clean and the UMD is the source), then a\n");
        printf("[leak]   driver downgrade, which this program verifies in 60 s without the game.\n");
    } else if (kb_flip <= 2.0) {
        printf("[leak]   flat on THIS adapter => its UMD does not allocate per flip.\n");
        printf("[leak]   So a leaking consumer on this card points at libxess_fg / libxell\n");
        printf("[leak]   (Intel) instead; on a card whose --adapter run does leak, it is the UMD.\n");
    } else {
        printf("[leak]   in between => scale this number by the flip rate and compare it\n");
        printf("[leak]     with the consumer's 12.7 KB/flip (run 120 s at 120 flips/s).\n");
    }
    printf("[leak]   consumer reference: 12.7 KB/flip = +1.52 MB/s at 120 flips/s,\n");
    printf("[leak]     +0.76 MB/s at 60, and it did not change with k or with --no-fg.\n");

    timeEndPeriod(1);
    return 0;
}
