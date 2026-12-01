// ============================================================================
//  fg_swapchain_hooks.cpp - the FG swap chain, hooked the way OptiScaler does it.
//
//  OptiScaler hands the title the swap chain libxess created and then detours the
//  concrete object's vtable slots (FGHooks::HookFGSwapchain, FG_Hooks.cpp:617-680):
//  Release 2, Present 8, SetFullscreenState 10, GetFullscreenState 11, ResizeBuffers 13,
//  ResizeTarget 14, GetFullscreenDesc 19, Present1 22, GetFrameLatencyWaitableObject 33,
//  ResizeBuffers1 39.
//
//  Same here: `fg_hook_swapchain()` detours those slots of the chain we own, every detour
//  forwards unless `This` is that chain, and everything not detoured is the library's own
//  implementation - so the title sees the real object, exactly as it would with OptiScaler
//  (no proxy, no facade, no identity difference).
// ============================================================================
#include "fg_internal.h"

#include <MinHook.h>

namespace fakerfg {
namespace {

IDXGISwapChain* g_hooked_chain = nullptr;
// v0.1.95：capture lane 的观察者模式。true = 只观察（Present/ResizeBuffers 记录），
// **不改**任何呈现语义：不改 flags/sync、不模拟 waitable、不做无边框改写、不挂
// SetFullscreenState/ResizeTarget/SetMaximumFrameLatency。
bool    g_observer = false;

bool    g_excl_requested = false;
bool    g_borderless_pending = false;
bool    g_window_saved = false;
LONG_PTR g_saved_style = 0;
LONG_PTR g_saved_ex = 0;
RECT    g_saved_rect{};
IDXGIOutput* g_pending_output = nullptr;
HANDLE  g_waitable_semaphore = nullptr;

typedef HRESULT(STDMETHODCALLTYPE* PFN_Present)(IDXGISwapChain*, UINT, UINT);
typedef HRESULT(STDMETHODCALLTYPE* PFN_Present1)(IDXGISwapChain*, UINT, UINT,
                                                 const DXGI_PRESENT_PARAMETERS*);
typedef HRESULT(STDMETHODCALLTYPE* PFN_SetFullscreenState)(IDXGISwapChain*, BOOL, IDXGIOutput*);
typedef HRESULT(STDMETHODCALLTYPE* PFN_GetFullscreenState)(IDXGISwapChain*, BOOL*, IDXGIOutput**);
typedef HRESULT(STDMETHODCALLTYPE* PFN_ResizeBuffers)(IDXGISwapChain*, UINT, UINT, UINT,
                                                      DXGI_FORMAT, UINT);
typedef HRESULT(STDMETHODCALLTYPE* PFN_ResizeBuffers1)(IDXGISwapChain*, UINT, UINT, UINT,
                                                       DXGI_FORMAT, UINT, const UINT*,
                                                       IUnknown* const*);
typedef HRESULT(STDMETHODCALLTYPE* PFN_ResizeTarget)(IDXGISwapChain*, const DXGI_MODE_DESC*);
typedef HRESULT(STDMETHODCALLTYPE* PFN_GetFullscreenDesc)(IDXGISwapChain*,
                                                          DXGI_SWAP_CHAIN_FULLSCREEN_DESC*);
typedef HANDLE(STDMETHODCALLTYPE* PFN_GetFrameLatencyWaitableObject)(IDXGISwapChain*);
typedef HRESULT(STDMETHODCALLTYPE* PFN_SetMaxLatency)(IDXGISwapChain*, UINT);

PFN_Present                       o_present = nullptr;
PFN_Present1                      o_present1 = nullptr;
PFN_SetFullscreenState            o_set_fs = nullptr;
PFN_GetFullscreenState            o_get_fs = nullptr;
PFN_ResizeBuffers                 o_resize = nullptr;
PFN_ResizeBuffers1                o_resize1 = nullptr;
PFN_ResizeTarget                  o_resize_target = nullptr;
PFN_GetFullscreenDesc             o_get_fs_desc = nullptr;
PFN_GetFrameLatencyWaitableObject o_get_waitable = nullptr;
PFN_SetMaxLatency                 o_set_max_latency = nullptr;

HWND chain_hwnd(IDXGISwapChain* chain)
{
    IDXGISwapChain1* sc1 = nullptr;
    HWND h = nullptr;
    if (SUCCEEDED(chain->QueryInterface(IID_PPV_ARGS(&sc1))) && sc1 != nullptr) {
        sc1->GetHwnd(&h);
        sc1->Release();
    }
    return h;
}

void apply_borderless(IDXGISwapChain* chain, IDXGIOutput* target)
{
    HWND h = chain_hwnd(chain);
    if (h == nullptr) { return; }
    if (IsIconic(h)) { g_borderless_pending = true; return; }
    HMONITOR mon = nullptr;
    if (target != nullptr) {
        DXGI_OUTPUT_DESC od{};
        if (SUCCEEDED(target->GetDesc(&od))) { mon = od.Monitor; }
    }
    if (mon == nullptr) { mon = MonitorFromWindow(h, MONITOR_DEFAULTTONEAREST); }
    MONITORINFO mi{};
    mi.cbSize = sizeof(mi);
    if (!GetMonitorInfoW(mon, &mi)) { return; }

    const LONG_PTR style = WS_POPUP | WS_VISIBLE;
    const LONG_PTR ex_style = WS_EX_APPWINDOW;
    RECT r{};
    GetWindowRect(h, &r);
    const long mw = mi.rcMonitor.right - mi.rcMonitor.left;
    const long mh = mi.rcMonitor.bottom - mi.rcMonitor.top;
    if (GetWindowLongPtrW(h, GWL_STYLE) == style && GetWindowLongPtrW(h, GWL_EXSTYLE) == ex_style &&
        r.left == mi.rcMonitor.left && r.top == mi.rcMonitor.top &&
        (r.right - r.left) == mw && (r.bottom - r.top) == mh) {
        return;
    }
    if (!g_window_saved) {
        g_saved_style = GetWindowLongPtrW(h, GWL_STYLE);
        g_saved_ex = GetWindowLongPtrW(h, GWL_EXSTYLE);
        g_saved_rect = r;
        g_window_saved = true;
    }
    SetWindowLongPtrW(h, GWL_STYLE, style);
    SetWindowLongPtrW(h, GWL_EXSTYLE, ex_style);
    SetWindowPos(h, HWND_TOP, mi.rcMonitor.left, mi.rcMonitor.top, mw, mh,
                 SWP_FRAMECHANGED | SWP_SHOWWINDOW);
    static bool told = false;
    if (!told) {
        told = true;
        logf("xefg: borderless emulation applied (%ldx%ld at %ld,%ld)\n", mw, mh,
             mi.rcMonitor.left, mi.rcMonitor.top);
    }
}

void restore_window(IDXGISwapChain* chain, UINT width, UINT height)
{
    HWND h = chain_hwnd(chain);
    if (h == nullptr) { return; }
    if (IsIconic(h)) { g_borderless_pending = true; return; }
    if (g_window_saved) {
        SetWindowLongPtrW(h, GWL_STYLE, g_saved_style);
        SetWindowLongPtrW(h, GWL_EXSTYLE, g_saved_ex);
        SetWindowPos(h, nullptr, g_saved_rect.left, g_saved_rect.top,
                     g_saved_rect.right - g_saved_rect.left,
                     g_saved_rect.bottom - g_saved_rect.top,
                     SWP_FRAMECHANGED | SWP_NOZORDER | SWP_NOACTIVATE);
        g_window_saved = false;
        return;
    }
    if (width == 0 || height == 0) { return; }
    const DWORD style = WS_OVERLAPPEDWINDOW | WS_VISIBLE;
    RECT r{ 0, 0, static_cast<LONG>(width), static_cast<LONG>(height) };
    AdjustWindowRectEx(&r, style, FALSE, WS_EX_OVERLAPPEDWINDOW);
    SetWindowLongPtrW(h, GWL_STYLE, style);
    SetWindowLongPtrW(h, GWL_EXSTYLE, WS_EX_OVERLAPPEDWINDOW);
    SetWindowPos(h, nullptr, 0, 0, r.right - r.left, r.bottom - r.top,
                 SWP_FRAMECHANGED | SWP_NOZORDER | SWP_NOACTIVATE | SWP_NOMOVE);
}

void apply_pending_borderless(IDXGISwapChain* chain)
{
    if (!g_borderless_pending || !force_borderless()) { return; }
    g_borderless_pending = false;
    IDXGIOutput* target = g_pending_output;
    g_pending_output = nullptr;
    if (g_excl_requested) { apply_borderless(chain, target); }
    else if (g_window_saved) { restore_window(chain, 0, 0); }
    if (target != nullptr) { target->Release(); }
}

UINT keep_flags(IDXGISwapChain* chain, UINT wanted)
{
    DXGI_SWAP_CHAIN_DESC desc{};
    if (FAILED(chain->GetDesc(&desc))) { return wanted; }
    UINT flags = wanted;
    if (force_borderless()) { flags &= ~DXGI_SWAP_CHAIN_FLAG_ALLOW_MODE_SWITCH; }
    // v0.1.89（R87）：**允许 ALLOW_TEARING 位变化**。CP2077 在 FG 打开时会重建链并请求
    // 撕裂（Present 里也带 0x200）；以前这里把 flags 全钉死，DXGI 会拒掉这次 ResizeBuffers
    // （或保留旧 flags），游戏随后带着"链没有撕裂位、Present 却要撕裂"的状态跑 —— 一个典型
    // 的"黑闪 + 无效调用"来源。其余位仍然钉住（UE5 会因它们变化 fatal）。
    const UINT tear = DXGI_SWAP_CHAIN_FLAG_ALLOW_TEARING;
    if (((desc.Flags ^ flags) & ~tear) == 0 && (desc.Flags & tear) != (flags & tear)) {
        logf("xefg: ResizeBuffers allows ALLOW_TEARING %u -> %u (only that bit)",
             (desc.Flags & tear) ? 1u : 0u, (flags & tear) ? 1u : 0u);
        return flags;
    }
    if (desc.Flags != flags) {
        static bool told = false;
        if (!told) {
            told = true;
            logf("xefg: preventing ResizeBuffers flag change 0x%X -> 0x%X (keeping 0x%X)\n",
                 static_cast<unsigned>(desc.Flags), static_cast<unsigned>(flags),
                 static_cast<unsigned>(desc.Flags));
        }
        flags = desc.Flags;
    }
    return flags;
}

void release_waitable()
{
    if (g_waitable_semaphore != nullptr && simulate_waitable_object()) {
        ReleaseSemaphore(g_waitable_semaphore, 1, nullptr);
    }
}

// v0.1.87（R85）：把标题传给 Present 的参数记下来（前 8 组去重）。
// 动机：FG 打开时游戏常用 `sync=0`（不等待 vblank）或 ALLOW_TEARING；在“别的窗口压在
// 游戏上”（DWM 合成）时，这类 Present 正是黑闪的候选。此前我们从来没有看过这组参数。
static void note_present_params(UINT sync, UINT flags, const char* which)
{
    struct Seen { UINT s, f; };
    static Seen seen[8]{};
    static int n = 0;
    for (int i = 0; i < n; ++i) {
        if (seen[i].s == sync && seen[i].f == flags) { return; }
    }
    if (n >= 8) { return; }
    seen[n].s = sync;
    seen[n].f = flags;
    ++n;
    logf("xefg: %s(sync=%u, flags=0x%X)%s%s\n", which, sync, flags,
         (flags & DXGI_PRESENT_ALLOW_TEARING) ? " ALLOW_TEARING" : "",
         (sync == 0) ? " no-vsync-wait" : "");
}

// v0.1.88（R86）：把撕裂式 Present 规整成“合成安全”的 Present。
// 实测（CP2077，FG 开）：`Present(sync=0, flags=0x200)` —— ALLOW_TEARING 且不等待 vblank。
// 撕裂只有在真全屏/独立 flip 下成立；一旦 DWM 必须合成（任何可见窗口压在游戏上），
// 这种提交就会被丢弃/撕裂，表现为“疯狂黑闪”。真 nvngx_dlssg 会接管 Present 并规整它，
// 我们的假插件不接管 —— 所以这里自己做：撕掉 ALLOW_TEARING，sync 改成 1。
// A/B：`fakerFG.ini` 里 `ForceVsync=0` 恢复旧行为。
static void make_present_composite_safe(UINT* sync, UINT* flags, const char* which)
{
    if (cfg().force_vsync == 0) { return; }
    if (cfg().override_vsync != 0) { return; }   // 显式 OverrideVsync=1 时尊重它
    if ((*flags & DXGI_PRESENT_TEST) != 0) { return; }
    const bool tear = (*flags & DXGI_PRESENT_ALLOW_TEARING) != 0;
    if (!tear && *sync != 0) { return; }
    const UINT flags_in = *flags;
    const UINT sync_in = *sync;
    *flags = flags_in & ~static_cast<UINT>(DXGI_PRESENT_ALLOW_TEARING);
    *sync = 1;
    static bool told = false;
    if (!told) {
        told = true;
        logf("xefg: %s(sync=%u, flags=0x%X) -> sync=1, flags=0x%X (composite-safe: tearing/"
             "no-vsync-wait cannot survive DWM composition)\n",
             which, sync_in, flags_in, *flags);
    }
}

// v0.1.89（R87）：把 Present / ResizeBuffers 的**返回值**记下来（每种一次）。
// 0.1.88 把撕烈式 Present 规整成 sync=1 之后闪烁仍在，说明还有别的失败点：
// `DXGI_STATUS_OCCLUDED`（窗口被盖住时很常见，很多引擎收到它就整帧清黑）、
// `DXGI_ERROR_INVALID_CALL`（ResizeBuffers 的 flags 被我们 keep_flags 钉住时的典型失败）
// 都会表现为黑闪。以前我们只看 device-removed，其它 HRESULT 一律静默。
static void note_present_result(HRESULT hr, const char* which)
{
    if (SUCCEEDED(hr)) { return; }
    struct Seen { HRESULT h; };
    static Seen seen[8]{};
    static int n = 0;
    for (int i = 0; i < n; ++i) {
        if (seen[i].h == hr) { return; }
    }
    if (n < 8) { seen[n].h = hr; ++n; }
    const char* what = "other";
    if (hr == static_cast<HRESULT>(DXGI_STATUS_OCCLUDED)) { what = "DXGI_STATUS_OCCLUDED"; }
    else if (hr == static_cast<HRESULT>(DXGI_ERROR_INVALID_CALL)) { what = "DXGI_ERROR_INVALID_CALL"; }
    else if (hr == static_cast<HRESULT>(DXGI_ERROR_DEVICE_REMOVED)) { what = "DXGI_ERROR_DEVICE_REMOVED"; }
    else if (hr == static_cast<HRESULT>(DXGI_ERROR_WAS_STILL_DRAWING)) { what = "DXGI_ERROR_WAS_STILL_DRAWING"; }
    else if (hr == static_cast<HRESULT>(DXGI_ERROR_NOT_CURRENTLY_AVAILABLE)) { what = "DXGI_ERROR_NOT_CURRENTLY_AVAILABLE"; }
    logf("xefg: %s -> 0x%08lX (%s)%s\n", which, static_cast<unsigned long>(hr), what,
         (hr == static_cast<HRESULT>(DXGI_STATUS_OCCLUDED))
             ? "  <== the title is occluded: many engines blank the frame on this" : "");
}

// ============================================================================
//  v0.1.91（R88）：呈现链路 trace（FgTrace，默认开）
//
//  已知事实：黑闪在"我们所有钩子都 .off"时也会出现（用户 2026-12-01 的 D 组），
//  所以"FG 开"与"FG 关"的差别一定落在链路这几个调用上。把它们按"变化才记 + 每 2 s
//  汇总一次"记下来，FG 开/关各跑一遍就能 diff 出到底哪一项不同。
//  只记录游戏自己的链（This 检查在调用点），开销可以忽略。
// ============================================================================
struct TraceStats
{
    unsigned long long n = 0;
    unsigned long long sync0 = 0;
    unsigned long long tear = 0;
    unsigned long long no_wait = 0;
    unsigned long long over = 0;          // dt < 一个刷新周期（超发）
    unsigned long long hist[8]{};          // dt 直方图(us): <4k,4-6k,6-9k,9-12k,12-20k,20-33k,33-100k,>100k
    unsigned long long n1 = 0;             // 其中 Present1 的次数
    unsigned long long t0 = 0;
    unsigned long long last = 0;
    unsigned dt_min = 0xFFFFFFFFu;
    unsigned dt_max = 0;
};
TraceStats g_trace{};

// v0.1.94：桌面刷新率（Hz）。borderless 链的 desc 里 refresh=0/0，看不出面板到底多少 Hz，
// 而"每秒 200 次撕裂提交"这种读数只有和刷新率放在一起才有意义。
static unsigned panel_hz()
{
    static unsigned hz = 0;
    static unsigned long long checked = 0;
    const ULONGLONG now = GetTickCount64();
    if (hz != 0 && now - checked < 5000) { return hz; }
    checked = now;
    HDC dc = GetDC(nullptr);
    if (dc != nullptr) {
        const int v = GetDeviceCaps(dc, VREFRESH);
        ReleaseDC(nullptr, dc);
        if (v >= 24 && v <= 500) { hz = static_cast<unsigned>(v); }
    }
    return hz;
}

void trace_present(UINT sync, UINT flags, bool present1)
{
    if (!cfg().fg_trace) { return; }
    // QPC，不是 GetTickCount64：后者的粒度是 15.6 ms，`dt 0..16 ms` 这种读数完全是量化
    // 假象（120 fps = 8.3 ms 会被读成 0 或 16）。这里用微秒。
    static long long freq = 0;
    if (freq == 0) {
        LARGE_INTEGER f{};
        QueryPerformanceFrequency(&f);
        freq = (f.QuadPart > 0) ? f.QuadPart : 1;
    }
    LARGE_INTEGER now{};
    QueryPerformanceCounter(&now);
    const long long us = now.QuadPart * 1000000LL / freq;
    if (g_trace.last != 0) {
        const unsigned dt = static_cast<unsigned>(us - static_cast<long long>(g_trace.last));
        if (dt < g_trace.dt_min) { g_trace.dt_min = dt; }
        if (dt > g_trace.dt_max) { g_trace.dt_max = dt; }
        // "超发"：两次提交的间隔短于一个刷新周期 —— 也就是一秒里提交了比面板能显示的更多
        // 帧。borderless + 撕裂 + DWM 合成时这正是抖/闪的读数。
        const unsigned hz = panel_hz();
        if (hz != 0 && dt < (1000000u / hz) * 9u / 10u) { ++g_trace.over; }
        const unsigned b = (dt < 4000u) ? 0 : (dt < 6000u) ? 1 : (dt < 9000u) ? 2 :
                           (dt < 12000u) ? 3 : (dt < 20000u) ? 4 : (dt < 33333u) ? 5 :
                           (dt < 100000u) ? 6 : 7;
        ++g_trace.hist[b];
    }
    g_trace.last = static_cast<unsigned long long>(us);
    if (g_trace.t0 == 0) { g_trace.t0 = static_cast<unsigned long long>(us); }
    ++g_trace.n;
    if (present1) { ++g_trace.n1; }
    if (sync == 0) { ++g_trace.sync0; }
    if ((flags & DXGI_PRESENT_ALLOW_TEARING) != 0u) { ++g_trace.tear; }
    if ((flags & DXGI_PRESENT_DO_NOT_WAIT) != 0u) { ++g_trace.no_wait; }
    if (us - static_cast<long long>(g_trace.t0) < 2000000) { return; }
    const double sec = static_cast<double>(us - static_cast<long long>(g_trace.t0)) / 1000000.0;
    logf("xefg: present %.0f/s (panel %u Hz) P=%llu P1=%llu sync0=%llu tear=%llu over=%llu dt %.2f..%.2f ms"
         " hist <4:%llu 4-6:%llu 6-9:%llu 9-12:%llu 12-20:%llu 20-33:%llu 33-100:%llu >100:%llu\n",
         static_cast<double>(g_trace.n) / sec, panel_hz(), g_trace.n - g_trace.n1, g_trace.n1,
         g_trace.sync0, g_trace.tear, g_trace.over,
         (g_trace.dt_min == 0xFFFFFFFFu) ? 0.0 : g_trace.dt_min / 1000.0,
         g_trace.dt_max / 1000.0,
         g_trace.hist[0], g_trace.hist[1], g_trace.hist[2], g_trace.hist[3],
         g_trace.hist[4], g_trace.hist[5], g_trace.hist[6], g_trace.hist[7]);
    g_trace = TraceStats{};
}

// 链的"形状"（BufferCount / SwapEffect / Format / Flags / refresh）。如果 FG 开与关连
// 形状都不一样，那才是"接管后半程"真正要动的地方 —— 只在变化时记一行。
void trace_chain_desc(IDXGISwapChain* chain, const char* why)
{
    if (!cfg().fg_trace || chain == nullptr) { return; }
    DXGI_SWAP_CHAIN_DESC d{};
    if (FAILED(chain->GetDesc(&d))) { return; }
    const unsigned hash = (static_cast<unsigned>(d.BufferCount) << 24) ^
                          (static_cast<unsigned>(d.SwapEffect) << 20) ^
                          (static_cast<unsigned>(d.Flags) << 8) ^
                          static_cast<unsigned>(d.BufferDesc.Format) ^
                          (static_cast<unsigned>(d.BufferDesc.RefreshRate.Numerator) << 4) ^
                          static_cast<unsigned>(d.BufferDesc.RefreshRate.Denominator);
    static unsigned last_hash = 0;
    if (hash == last_hash) { return; }
    last_hash = hash;
    logf("xefg: chain desc %ux%u fmt=%u buffers=%u effect=%u flags=0x%X refresh=%u/%u"
         " windowed=%d (%s)\n",
         d.BufferDesc.Width, d.BufferDesc.Height, static_cast<unsigned>(d.BufferDesc.Format),
         d.BufferCount, static_cast<unsigned>(d.SwapEffect), static_cast<unsigned>(d.Flags),
         d.BufferDesc.RefreshRate.Numerator, d.BufferDesc.RefreshRate.Denominator,
         d.Windowed ? 1 : 0, why);
}

// IDXGISwapChain2::SetMaximumFrameLatency（槽 31）。只观察、不改：FG 开的时候游戏很可能
// 把它调小（配合 waitable object 做紧循环提交），那正是"和没开 FG 不一样"的地方之一。
HRESULT STDMETHODCALLTYPE hk_set_max_latency(IDXGISwapChain* This, UINT value)
{
    if (This != g_hooked_chain || o_set_max_latency == nullptr) {
        return (o_set_max_latency != nullptr) ? o_set_max_latency(This, value) : E_FAIL;
    }
    if (cfg().fg_trace) {
        static UINT last = 0xFFFFFFFFu;
        if (value != last) {
            last = value;
            logf("xefg: SetMaximumFrameLatency(%u)\n", value);
        }
    }
    return o_set_max_latency(This, value);
}

HRESULT STDMETHODCALLTYPE hk_present(IDXGISwapChain* This, UINT sync, UINT flags)
{
    if (This != g_hooked_chain || o_present == nullptr) {
        return (o_present != nullptr) ? o_present(This, sync, flags) : E_FAIL;
    }
    trace_present(sync, flags, false);
    note_present_params(sync, flags, "Present");
    UINT sync_eff = sync;
    UINT flags_eff = flags;
    if (!g_observer) {
        apply_pending_borderless(This);
        if ((flags & DXGI_PRESENT_TEST) == 0 && !xefg_should_present()) {
            release_waitable();
            return S_OK;
        }
        sync_eff = cfg().override_vsync ? 0u : sync;
        make_present_composite_safe(&sync_eff, &flags_eff, "Present");
    }
    xefg_before_present((flags & DXGI_PRESENT_TEST) == 0);
    const HRESULT hr = o_present(This, sync_eff, flags_eff);
    note_present_result(hr, "Present");
    // v22: present_ring_commit() removed (the publication is the identity).
    release_waitable();
    xefg_present_result(hr);
    return hr;
}

HRESULT STDMETHODCALLTYPE hk_present1(IDXGISwapChain* This, UINT sync, UINT flags,
                                      const DXGI_PRESENT_PARAMETERS* params)
{
    if (This != g_hooked_chain || o_present1 == nullptr) {
        return (o_present1 != nullptr) ? o_present1(This, sync, flags, params) : E_FAIL;
    }
    trace_present(sync, flags, true);
    note_present_params(sync, flags, "Present1");
    UINT sync_eff = sync;
    UINT flags_eff = flags;
    if (!g_observer) {
        apply_pending_borderless(This);
        if ((flags & DXGI_PRESENT_TEST) == 0 && !xefg_should_present()) {
            release_waitable();
            return S_OK;
        }
        sync_eff = cfg().override_vsync ? 0u : sync;
        make_present_composite_safe(&sync_eff, &flags_eff, "Present1");
    }
    xefg_before_present((flags & DXGI_PRESENT_TEST) == 0);
    const HRESULT hr = o_present1(This, sync_eff, flags_eff, params);
    note_present_result(hr, "Present1");
    // v22: present_ring_commit() removed (the publication is the identity).
    release_waitable();
    xefg_present_result(hr);
    return hr;
}

HRESULT STDMETHODCALLTYPE hk_resize_buffers(IDXGISwapChain* This, UINT count, UINT w, UINT h,
                                            DXGI_FORMAT format, UINT flags)
{
    if (This != g_hooked_chain || o_resize == nullptr) {
        return (o_resize != nullptr) ? o_resize(This, count, w, h, format, flags) : E_FAIL;
    }
    // observer: forward the flags verbatim (no pinning) - the goal is to be indistinguishable
    // from the original.
    const UINT flags_eff = g_observer ? flags : keep_flags(This, flags);
    const HRESULT hr = o_resize(This, count, w, h, format, flags_eff);
    note_present_result(hr, "ResizeBuffers");
    trace_chain_desc(This, "ResizeBuffers");
    xefg_after_resize();
    return hr;
}

HRESULT STDMETHODCALLTYPE hk_resize_buffers1(IDXGISwapChain* This, UINT count, UINT w, UINT h,
                                             DXGI_FORMAT format, UINT flags, const UINT* nodes,
                                             IUnknown* const* queues)
{
    if (This != g_hooked_chain || o_resize1 == nullptr) {
        return (o_resize1 != nullptr) ? o_resize1(This, count, w, h, format, flags, nodes, queues)
                                      : E_FAIL;
    }
    const UINT flags_eff = g_observer ? flags : keep_flags(This, flags);
    const HRESULT hr = o_resize1(This, count, w, h, format, flags_eff, nodes, queues);
    note_present_result(hr, "ResizeBuffers1");
    trace_chain_desc(This, "ResizeBuffers1");
    xefg_after_resize();
    return hr;
}

HRESULT STDMETHODCALLTYPE hk_resize_target(IDXGISwapChain* This, const DXGI_MODE_DESC* target)
{
    if (This != g_hooked_chain || o_resize_target == nullptr) {
        return (o_resize_target != nullptr) ? o_resize_target(This, target) : E_FAIL;
    }
    // FG 开/关都可能改目标模式（刷新率/尺寸）：只记前几个不同的值。
    if (cfg().fg_trace && target != nullptr) {
        static unsigned seen[4]{};
        static int n = 0;
        const unsigned key = (target->Width << 16) ^ target->Height ^
                             (target->RefreshRate.Numerator << 4) ^ target->RefreshRate.Denominator;
        bool known = false;
        for (int i = 0; i < n; ++i) { known = known || (seen[i] == key); }
        if (!known && n < 4) {
            seen[n++] = key;
            logf("xefg: ResizeTarget %ux%u refresh=%u/%u format=%u\n", target->Width,
                 target->Height, target->RefreshRate.Numerator, target->RefreshRate.Denominator,
                 static_cast<unsigned>(target->Format));
        }
    }
    if (force_borderless() && g_excl_requested) { return S_OK; }
    return o_resize_target(This, target);
}

HRESULT STDMETHODCALLTYPE hk_set_fullscreen(IDXGISwapChain* This, BOOL fullscreen,
                                            IDXGIOutput* target)
{
    if (This != g_hooked_chain || o_set_fs == nullptr) {
        return (o_set_fs != nullptr) ? o_set_fs(This, fullscreen, target) : E_FAIL;
    }
    logf("xefg: SetFullscreenState(%d, target=%p) borderless=%d requested=%d\n",
         static_cast<int>(fullscreen), static_cast<void*>(target), force_borderless() ? 1 : 0,
         g_excl_requested ? 1 : 0);
    if (force_borderless()) {
        if (fullscreen) {
            g_excl_requested = true;
            g_borderless_pending = true;
            if (g_pending_output != nullptr) { g_pending_output->Release(); g_pending_output = nullptr; }
            if (target != nullptr) { target->AddRef(); g_pending_output = target; }
            return S_OK;
        }
        if (g_excl_requested) {
            g_excl_requested = false;
            g_borderless_pending = false;
            if (g_pending_output != nullptr) { g_pending_output->Release(); g_pending_output = nullptr; }
            DXGI_SWAP_CHAIN_DESC desc{};
            This->GetDesc(&desc);
            restore_window(This, desc.BufferDesc.Width, desc.BufferDesc.Height);
            return S_OK;
        }
    }
    return o_set_fs(This, fullscreen, target);
}

HRESULT STDMETHODCALLTYPE hk_get_fullscreen(IDXGISwapChain* This, BOOL* fullscreen,
                                            IDXGIOutput** target)
{
    if (This != g_hooked_chain || o_get_fs == nullptr) {
        return (o_get_fs != nullptr) ? o_get_fs(This, fullscreen, target) : E_FAIL;
    }
    if (force_borderless() && g_excl_requested) {
        if (fullscreen != nullptr) { *fullscreen = TRUE; }
        if (target != nullptr && *target == nullptr) { This->GetContainingOutput(target); }
        return S_OK;
    }
    return o_get_fs(This, fullscreen, target);
}

HRESULT STDMETHODCALLTYPE hk_get_fs_desc(IDXGISwapChain* This,
                                         DXGI_SWAP_CHAIN_FULLSCREEN_DESC* desc)
{
    if (This != g_hooked_chain || o_get_fs_desc == nullptr) {
        return (o_get_fs_desc != nullptr) ? o_get_fs_desc(This, desc) : E_FAIL;
    }
    const HRESULT hr = o_get_fs_desc(This, desc);
    if (hr == S_OK && desc != nullptr && force_borderless() && g_excl_requested) {
        desc->Windowed = FALSE;
    }
    return hr;
}

HANDLE STDMETHODCALLTYPE hk_get_waitable(IDXGISwapChain* This)
{
    if (This != g_hooked_chain || o_get_waitable == nullptr) {
        return (o_get_waitable != nullptr) ? o_get_waitable(This) : nullptr;
    }
    if (!simulate_waitable_object()) { return o_get_waitable(This); }
    if (g_waitable_semaphore == nullptr) {
        g_waitable_semaphore = CreateSemaphoreW(nullptr, 16, 16, nullptr);
        if (g_waitable_semaphore == nullptr) { return nullptr; }
    }
    HANDLE dup = nullptr;
    if (!DuplicateHandle(GetCurrentProcess(), g_waitable_semaphore, GetCurrentProcess(), &dup, 0,
                         FALSE, DUPLICATE_SAME_ACCESS)) {
        return nullptr;
    }
    return dup;
}

} // namespace

void fg_reset_swapchain_hook() { g_hooked_chain = nullptr; }

// v0.1.95（R92）：capture lane 的**观察者**安装。只挂 4 个槽，且所有 detour 都只读：
//   Present / Present1  -> 记录 + 发布（xefg_before_present），参数原样转发
//   ResizeBuffers / *1  -> 记录尺寸，flags 原样转发
// 不挂 SetFullscreenState / GetFullscreenState / GetFullscreenDesc / ResizeTarget /
// SetMaximumFrameLatency / GetFrameLatencyWaitableObject；不模拟 waitable；不做无边框改写；
// 不改 Present 的 (sync, flags)。这一层的唯一价值是：**游戏完全不知道我们在**。
bool fg_hook_swapchain_observer(IDXGISwapChain* chain)
{
    g_observer = true;
    if (chain == nullptr) { return false; }
    if (g_hooked_chain != nullptr) { return g_hooked_chain == chain; }

    void** vt = *reinterpret_cast<void***>(chain);
    if (vt == nullptr || vt[8] == nullptr) { return false; }
    MH_Initialize();      // MH_ERROR_ALREADY_INITIALIZED 是正常的

    int hooked = 0;
    auto install = [&](int slot, void* detour, void** orig, const char* name) {
        if (vt[slot] == nullptr || orig == nullptr) { return; }
        *orig = vt[slot];
        const MH_STATUS c = MH_CreateHook(vt[slot], detour, orig);
        if (c == MH_OK && MH_EnableHook(vt[slot]) == MH_OK) {
            logf("xefg: observer hooked %s\n", name);
            ++hooked;
            return;
        }
        // MinHook 失败时退回直接改 vtable（*orig 仍是真实入口，链不断）。
        DWORD old_protect = 0;
        if (VirtualProtect(&vt[slot], sizeof(void*), PAGE_READWRITE, &old_protect)) {
            vt[slot] = detour;
            DWORD ignored = 0;
            VirtualProtect(&vt[slot], sizeof(void*), old_protect, &ignored);
            logf("xefg: observer %s hooked via vtable patch (MinHook %d)\n", name,
                 static_cast<int>(c));
            ++hooked;
        } else {
            logf("xefg: observer hook %s failed (MinHook %d)\n", name, static_cast<int>(c));
        }
    };

    install(8,  reinterpret_cast<void*>(&hk_present),
            reinterpret_cast<void**>(&o_present), "Present");
    install(22, reinterpret_cast<void*>(&hk_present1),
            reinterpret_cast<void**>(&o_present1), "Present1");
    install(13, reinterpret_cast<void*>(&hk_resize_buffers),
            reinterpret_cast<void**>(&o_resize), "ResizeBuffers");
    install(36, reinterpret_cast<void*>(&hk_resize_buffers1),
            reinterpret_cast<void**>(&o_resize1), "ResizeBuffers1");

    g_hooked_chain = chain;      // identity check for every detour
    logf("xefg: observer hooks installed (%d) on %p - presentation untouched"
         " (Present@%p Present1@%p same=%d)\n",
         hooked, static_cast<void*>(chain), reinterpret_cast<void*>(vt[8]),
         reinterpret_cast<void*>(vt[22]), (vt[8] == vt[22]) ? 1 : 0);
    trace_chain_desc(chain, "observer");
    return hooked > 0;
}

// ---------------------------------------------------------------- install
// FGHooks::HookFGSwapchain(): the same slots, detoured with MinHook instead of Detours.
bool fg_hook_swapchain(IDXGISwapChain* chain)
{
    g_observer = false;   // XeFG lane: full presentation takeover
    if (chain == nullptr) { return false; }
    if (g_hooked_chain != nullptr) { return g_hooked_chain == chain; }

    void** vt = *reinterpret_cast<void***>(chain);
    if (vt == nullptr || vt[8] == nullptr) { return false; }

    MH_STATUS st = MH_Initialize();
    if (st != MH_OK && st != MH_ERROR_ALREADY_INITIALIZED) {
        logf("xefg: MH_Initialize failed %d\n", static_cast<int>(st));
        return false;
    }

    o_present       = reinterpret_cast<PFN_Present>(vt[8]);
    o_set_fs        = reinterpret_cast<PFN_SetFullscreenState>(vt[10]);
    o_get_fs        = reinterpret_cast<PFN_GetFullscreenState>(vt[11]);
    o_resize        = reinterpret_cast<PFN_ResizeBuffers>(vt[13]);
    o_resize_target = reinterpret_cast<PFN_ResizeTarget>(vt[14]);
    o_get_fs_desc   = reinterpret_cast<PFN_GetFullscreenDesc>(vt[19]);
    o_present1      = reinterpret_cast<PFN_Present1>(vt[22]);
    o_get_waitable  = reinterpret_cast<PFN_GetFrameLatencyWaitableObject>(vt[33]);
    // v0.1.91：IDXGISwapChain3::ResizeBuffers1 是槽 36（3=SetPrivateData…17=GetLastPresentCount,
    // 18..28 = IDXGISwapChain1, 29..33 = IDXGISwapChain2, 34 SetColorSpace1, 35
    // CheckColorSpaceSupport, 36 ResizeBuffers1, 37 SetHDRMetaData）。以前写的是 39，越界：
    // 结果是"D3D12 游戏重建链"（CP2077 用 ResizeBuffers1）我们一次都没看到过。
    o_resize1       = (vt[36] != nullptr) ? reinterpret_cast<PFN_ResizeBuffers1>(vt[36]) : nullptr;
    o_set_max_latency = (vt[31] != nullptr) ? reinterpret_cast<PFN_SetMaxLatency>(vt[31]) : nullptr;

    // MinHook writes the TRAMPOLINE back into the original variable; passing nullptr here
    // leaves the original pointing at the patched entry, so the detour calls itself until
    // the stack is gone (measured: 0xC00000FD, rip bouncing in dxgi.dll+0xB4EA/+0xB4EF).
    auto hook = [&](int slot, void* detour, void** orig, const char* name) {
        if (vt[slot] == nullptr || orig == nullptr) { return; }
        *orig = vt[slot];
        const MH_STATUS c = MH_CreateHook(vt[slot], detour, orig);
        if (c == MH_OK) {
            const MH_STATUS e = MH_EnableHook(vt[slot]);
            logf("xefg: hooked swap chain %s (%s)\n", name,
                 e == MH_OK ? "enabled" : "enable failed");
            return;
        }

        // MinHook failed (PBZ: status 9 = MEMORY_ALLOC for the trampoline). Fall back to
        // replacing the vtable slot directly; *orig already holds the real entry, so the
        // detour's call chain stays intact. The vtable page is read-only in the module,
        // hence VirtualProtect. This is the OptiScaler shape and does not need trampolines.
        DWORD old_protect = 0;
        if (VirtualProtect(&vt[slot], sizeof(void*), PAGE_READWRITE, &old_protect)) {
            vt[slot] = detour;
            DWORD ignored = 0;
            VirtualProtect(&vt[slot], sizeof(void*), old_protect, &ignored);
            logf("xefg: swap chain %s hooked via manual vtable patch (MinHook %d)\n",
                 name, static_cast<int>(c));
            return;
        }
        logf("xefg: MH_CreateHook(%s) failed %d and VirtualProtect failed %lu\n",
             name, static_cast<int>(c), GetLastError());
    };

    hook(8, reinterpret_cast<void*>(&hk_present), reinterpret_cast<void**>(&o_present), "Present");
    hook(22, reinterpret_cast<void*>(&hk_present1), reinterpret_cast<void**>(&o_present1), "Present1");
    hook(13, reinterpret_cast<void*>(&hk_resize_buffers), reinterpret_cast<void**>(&o_resize), "ResizeBuffers");
    hook(36, reinterpret_cast<void*>(&hk_resize_buffers1), reinterpret_cast<void**>(&o_resize1), "ResizeBuffers1");
    hook(31, reinterpret_cast<void*>(&hk_set_max_latency), reinterpret_cast<void**>(&o_set_max_latency), "SetMaximumFrameLatency");
    hook(14, reinterpret_cast<void*>(&hk_resize_target), reinterpret_cast<void**>(&o_resize_target), "ResizeTarget");
    hook(10, reinterpret_cast<void*>(&hk_set_fullscreen), reinterpret_cast<void**>(&o_set_fs), "SetFullscreenState");
    hook(11, reinterpret_cast<void*>(&hk_get_fullscreen), reinterpret_cast<void**>(&o_get_fs), "GetFullscreenState");
    hook(19, reinterpret_cast<void*>(&hk_get_fs_desc), reinterpret_cast<void**>(&o_get_fs_desc), "GetFullscreenDesc");
    if (simulate_waitable_object()) {
        hook(33, reinterpret_cast<void*>(&hk_get_waitable),
             reinterpret_cast<void**>(&o_get_waitable), "GetFrameLatencyWaitableObject");
    }

    g_hooked_chain = chain;      // identity check for every detour
    logf("xefg: swap chain vtable hooked (OptiScaler shape, object %p)\n",
         static_cast<void*>(chain));
    trace_chain_desc(chain, "hooked");
    return true;
}

} // namespace fakerfg
