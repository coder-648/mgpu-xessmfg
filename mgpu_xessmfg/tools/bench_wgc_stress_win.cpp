// bench_wgc_stress_win.cpp -- controllable synthetic window + WGC content oracle.
// Modes: same (render+capture), --server (render only), --cross (spawn server, capture it).
#ifdef _WIN32
#define NOMINMAX
#include <windows.h>
#include <timeapi.h>
#include <d3d11.h>
#include <dxgi1_4.h>
#include <d3dcompiler.h>
#include <wrl/client.h>
#include <atomic>
#include <algorithm>
#include <cmath>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <string>
#include <thread>
#include <vector>
#include "mgpu/transport/wgc_capture.h"

using Microsoft::WRL::ComPtr;

namespace {
constexpr int kCols = 6;
constexpr int kRows = 4;
constexpr int kTiles = kCols * kRows;
struct CB { float W, H, fid, pad; };

const char* kHlsl = R"HLSL(
cbuffer CB : register(b0) { float W; float H; float fid; float pad; };
struct VSOut { float4 pos : SV_POSITION; };
VSOut vs_main(uint id : SV_VertexID) {
    float2 p = (id == 0) ? float2(-1.0, -1.0) : ((id == 1) ? float2(-1.0, 3.0) : float2(3.0, -1.0));
    VSOut o; o.pos = float4(p, 0.0, 1.0); return o;
}
float4 ps_main(VSOut i) : SV_TARGET {
    float2 uv = i.pos.xy / float2(W, H);
    int tx = clamp((int)floor(uv.x * 6.0), 0, 5);
    int ty = clamp((int)floor(uv.y * 4.0), 0, 3);
    int tile = ty * 6 + tx;
    int bit = tile % 8;
    int copy = tile / 8;
    uint id = (uint)(fid + 0.5);
    uint val = ((id >> bit) & 1u) ^ (uint)(copy & 1);
    float2 local = frac(uv * float2(6.0, 4.0));
    bool center = (local.x > 0.30 && local.x < 0.70 && local.y > 0.25 && local.y < 0.75);
    float3 col;
    if (center) { col = float3((float)val, (float)val, (float)val); }
    else {
        float s1 = frac((uv.x + uv.y) * 40.0 + fid * 0.37);
        float s2 = frac((uv.x - uv.y) * 30.0 + fid * 0.17);
        col = float3(step(0.5, s1), step(0.5, s2), frac(fid * 0.5));
    }
    return float4(col, 1.0);
}
)HLSL";

static double qpc_ms_now() {
    static LARGE_INTEGER f{};
    if (f.QuadPart == 0) { QueryPerformanceFrequency(&f); }
    LARGE_INTEGER t{}; QueryPerformanceCounter(&t);
    return static_cast<double>(t.QuadPart) * 1000.0 / static_cast<double>(f.QuadPart);
}
static LRESULT CALLBACK wnd_proc(HWND h, UINT m, WPARAM w, LPARAM l) {
    if (m == WM_DESTROY) { PostQuitMessage(0); return 0; }
    return DefWindowProcW(h, m, w, l);
}
struct Stats {
    std::atomic<uint64_t> frames{0}, clean{0}, mixed{0}, corrupt{0}, drop{0}, presents{0};
    std::atomic<bool> cap_ready{false}, stop{false};
    std::atomic<uint64_t> mid_samples{0}, total_samples{0};
    std::atomic<uint64_t> bg_n{0}, bg_mid{0};
    std::vector<double> bg_luma;
    std::vector<double> cap_us;
    bool crop_auto = false;
    UINT crop_x = 0, crop_y = 0, crop_w = 0, crop_h = 0;
};
}  // namespace

namespace {
static float half_to_f32(uint16_t h) {
    const uint32_t sg = (h >> 15) & 1u;
    const uint32_t e = (h >> 10) & 0x1Fu;
    const uint32_t mm = h & 0x3FFu;
    float v = 0.0f;
    if (e == 0u) { v = (static_cast<float>(mm) / 1024.0f) * 6.103515625e-5f; }
    else if (e == 31u) { v = 65504.0f; }
    else { v = (1.0f + static_cast<float>(mm) / 1024.0f) * std::pow(2.0f, static_cast<float>(e) - 15.0f); }
    return (sg != 0u) ? -v : v;
}

static void analyze_arrival(ID3D11DeviceContext* ctx, ID3D11Texture2D* staging,
                            mgpu::fg::FrameArrival& fa, Stats* st) {
    if (fa.native == nullptr) { ++st->drop; return; }
    if (st->frames.load() <= 5ull) { return; }  // warm-up: ignore stale initial frames
    auto* tex = static_cast<ID3D11Texture2D*>(fa.native);
    D3D11_TEXTURE2D_DESC td{};
    tex->GetDesc(&td);
    if (td.Width == 0 || td.Height == 0) { ++st->corrupt; return; }
    const UINT bx = (st->crop_w > 0) ? st->crop_x : 0u;
    const UINT by = (st->crop_h > 0) ? st->crop_y : 0u;
    const UINT bw = (st->crop_w > 0) ? st->crop_w : td.Width;
    const UINT bh = (st->crop_h > 0) ? st->crop_h : td.Height;
    static const int kSamp = 5;
    const double tw = static_cast<double>(bw) / kCols;
    const double th = static_cast<double>(bh) / kRows;
    const double offx[5] = { 0.0, 0.12, -0.12, 0.0, 0.0 };
    const double offy[5] = { 0.0, 0.0, 0.0, 0.12, -0.12 };
    for (int ty = 0; ty < kRows; ++ty) {
        for (int tx = 0; tx < kCols; ++tx) {
            const int tile = ty * kCols + tx;
            for (int k = 0; k < kSamp; ++k) {
                const int cx = static_cast<int>(bx) + static_cast<int>((tx + 0.5 + offx[k]) * tw);
                const int cy = static_cast<int>(by) + static_cast<int>((ty + 0.5 + offy[k]) * th);
                const UINT ux = static_cast<UINT>(std::max(0, std::min(cx, static_cast<int>(td.Width) - 1)));
                const UINT uy = static_cast<UINT>(std::max(0, std::min(cy, static_cast<int>(td.Height) - 1)));
                const D3D11_BOX box{ ux, uy, 0, ux + 1, uy + 1, 1 };
                ctx->CopySubresourceRegion(staging, 0, static_cast<UINT>(tile * kSamp + k), 0, 0,
                                           tex, 0, &box);
            }
            // background samples (outside tile center blocks): 4 corners per tile
            static const double bxoff[4] = { 0.12, 0.88, 0.12, 0.88 };
            static const double byoff[4] = { 0.12, 0.12, 0.88, 0.88 };
            for (int k = 0; k < 4; ++k) {
                const int cx = static_cast<int>(bx) + static_cast<int>((tx + bxoff[k]) * tw);
                const int cy = static_cast<int>(by) + static_cast<int>((ty + byoff[k]) * th);
                const UINT ux = static_cast<UINT>(std::max(0, std::min(cx, static_cast<int>(td.Width) - 1)));
                const UINT uy = static_cast<UINT>(std::max(0, std::min(cy, static_cast<int>(td.Height) - 1)));
                const D3D11_BOX box{ ux, uy, 0, ux + 1, uy + 1, 1 };
                ctx->CopySubresourceRegion(staging, 0, static_cast<UINT>(kTiles * kSamp + tile * 4 + k), 0, 0,
                                           tex, 0, &box);
            }
        }
    }
    D3D11_MAPPED_SUBRESOURCE m{};
    if (FAILED(ctx->Map(staging, 0, D3D11_MAP_READ, 0, &m))) { ++st->corrupt; return; }
    bool bright[kTiles]{};
    const uint8_t* row = static_cast<const uint8_t*>(m.pData);
    for (int i = 0; i < kTiles; ++i) {
        int wc = 0;
        for (int k = 0; k < kSamp; ++k) {
            const uint16_t bits = *reinterpret_cast<const uint16_t*>(row + (i * kSamp + k) * 8);
            const float fv = half_to_f32(bits);
            if (fv >= 0.5f) { ++wc; }
            ++st->total_samples;
            if (fv > 0.15f && fv < 0.85f) { ++st->mid_samples; }
        }
        bright[i] = (wc >= 3);
    }
    for (int tile = 0; tile < kTiles; ++tile) {
        for (int k = 0; k < 4; ++k) {
            const uint8_t* px = row + (kTiles * kSamp + tile * 4 + k) * 8;
            const float r = half_to_f32(*reinterpret_cast<const uint16_t*>(px + 0));
            const float g = half_to_f32(*reinterpret_cast<const uint16_t*>(px + 2));
            const float b = half_to_f32(*reinterpret_cast<const uint16_t*>(px + 4));
            const double lum = 0.2126 * r + 0.7152 * g + 0.0722 * b;
            st->bg_luma.push_back(lum);
            ++st->bg_n;
            if (lum > 0.25 && lum < 0.75) { ++st->bg_mid; }
        }
    }
    ctx->Unmap(staging, 0);
    uint32_t ids[3]{};
    for (int c = 0; c < 3; ++c) {
        uint32_t id = 0;
        for (int b = 0; b < 8; ++b) {
            const bool bit = bright[c * 8 + b] ^ ((c & 1) != 0);
            if (bit) { id |= (1u << b); }
        }
        ids[c] = id;
    }
    if (ids[0] == ids[1] && ids[1] == ids[2]) { ++st->clean; }
    else {
        ++st->mixed;
        if (st->mixed.load() <= 5) {
            std::printf("[stress] MIXED ids=%u/%u/%u\n", ids[0], ids[1], ids[2]);
            std::fflush(stdout);
        }
    }
}

static void capture_thread_fn(HWND hwnd, Stats* st) {
    ComPtr<ID3D11Device> dev; ComPtr<ID3D11DeviceContext> ctx;
    D3D_FEATURE_LEVEL fl{};
    HRESULT hr = D3D11CreateDevice(nullptr, D3D_DRIVER_TYPE_HARDWARE, nullptr,
        D3D11_CREATE_DEVICE_BGRA_SUPPORT, nullptr, 0, D3D11_SDK_VERSION, &dev, &fl, &ctx);
    if (FAILED(hr) || !dev || !ctx) {
        std::printf("[stress] capture device FAILED hr=0x%08lX\n", (unsigned long)hr);
        st->stop.store(true); return;
    }
    if (st->crop_auto) {
        RECT cr{ 0, 0, 0, 0 };
        if (GetClientRect(hwnd, &cr)) {
            POINT tl{ 0, 0 };
            ClientToScreen(hwnd, &tl);
            HMONITOR mon = MonitorFromWindow(hwnd, MONITOR_DEFAULTTONEAREST);
            MONITORINFO mi{}; mi.cbSize = sizeof(mi);
            if (mon != nullptr && GetMonitorInfoW(mon, &mi)) {
                st->crop_x = static_cast<UINT>(tl.x - mi.rcMonitor.left);
                st->crop_y = static_cast<UINT>(tl.y - mi.rcMonitor.top);
                st->crop_w = static_cast<UINT>(cr.right - cr.left);
                st->crop_h = static_cast<UINT>(cr.bottom - cr.top);
                std::printf("[stress] crop-auto: crop=(%u,%u %ux%u)\n",
                            st->crop_x, st->crop_y, st->crop_w, st->crop_h);
                std::fflush(stdout);
            }
        }
    }
    mgpu::fg::WgcCapture cap;
    if (!cap.init(hwnd, dev.Get(), 4u)) {
        std::printf("[stress] WgcCapture::init FAILED\n");
        st->stop.store(true); return;
    }
    D3D11_TEXTURE2D_DESC sd{};
    sd.Width = 256; sd.Height = 1; sd.MipLevels = 1; sd.ArraySize = 1;
    sd.Format = DXGI_FORMAT_R16G16B16A16_FLOAT; sd.SampleDesc.Count = 1;
    sd.Usage = D3D11_USAGE_STAGING; sd.CPUAccessFlags = D3D11_CPU_ACCESS_READ;
    ComPtr<ID3D11Texture2D> staging;
    if (FAILED(dev->CreateTexture2D(&sd, nullptr, &staging))) {
        std::printf("[stress] staging texture FAILED\n"); st->stop.store(true); return;
    }
    st->cap_ready.store(true, std::memory_order_release);
    uint64_t last_serial = 0ull;
    while (!st->stop.load(std::memory_order_acquire)) {
        const uint64_t s = st->presents.load(std::memory_order_acquire);
        if (s == last_serial) { Sleep(1); continue; }
        const uint64_t target = s;
        const double t0 = qpc_ms_now();
        mgpu::fg::FrameArrival fa{};
        bool got = false;
        while (!st->stop.load() && (qpc_ms_now() - t0) < 60.0) {
            const double c0 = qpc_ms_now();
            if (cap.next_latest(fa)) {
                const double c1 = qpc_ms_now();
                st->cap_us.push_back((c1 - c0) * 1000.0);
                ++st->frames;
                analyze_arrival(ctx.Get(), staging.Get(), fa, st);
                got = true;
                break;
            }
            Sleep(1);
        }
        if (!got) { ++st->drop; }
        last_serial = target;
    }
    cap.shutdown();
}
}  // namespace

static void print_result(Stats& st, uint64_t seq, const char* lm_env, const char* sm_env,
                         int width, int height, int fps, const char* mode_tag) {
    std::vector<double> caps = st.cap_us;
    std::sort(caps.begin(), caps.end());
    const double p50 = caps.empty() ? 0.0 : caps[caps.size() / 2];
    const double p99 = caps.empty() ? 0.0 : caps[(caps.size() * 99) / 100];
    const uint64_t frames = st.frames.load();
    const uint64_t clean = st.clean.load();
    const uint64_t mixed = st.mixed.load();
    const uint64_t corrupt = st.corrupt.load();
    const uint64_t drop = st.drop.load();
    const double mixed_pct = (frames > 0) ? (100.0 * static_cast<double>(mixed) / static_cast<double>(frames)) : 0.0;
    const uint64_t tmid = st.total_samples.load();
    const double mid_pct = (tmid > 0) ? (100.0 * static_cast<double>(st.mid_samples.load()) / static_cast<double>(tmid)) : 0.0;
    const uint64_t bgn = st.bg_n.load();
    double bsum = 0.0, bsq = 0.0;
    for (double v : st.bg_luma) { bsum += v; bsq += v * v; }
    const double bmean = (bgn > 0) ? bsum / static_cast<double>(bgn) : 0.0;
    const double bvar = (bgn > 0) ? (bsq / static_cast<double>(bgn) - bmean * bmean) : 0.0;
    const double bstd = (bvar > 0.0) ? std::sqrt(bvar) : 0.0;
    const double bg_mid_pct = (bgn > 0) ? (100.0 * static_cast<double>(st.bg_mid.load()) / static_cast<double>(bgn)) : 0.0;
    std::printf("[stress] RESULT mode=%s lagmark_env=%s settle_env=%s size=%dx%d fps=%d "
                "presents=%llu frames=%llu clean=%llu mixed=%llu corrupt=%llu drop=%llu "
                "mixed_pct=%.3f mid_pct=%.3f bg_std=%.3f bg_mid_pct=%.3f cap_p50_us=%.1f cap_p99_us=%.1f\n",
                mode_tag ? mode_tag : "same",
                lm_env ? lm_env : "(default)", sm_env ? sm_env : "(default)",
                width, height, fps,
                static_cast<unsigned long long>(seq),
                static_cast<unsigned long long>(frames),
                static_cast<unsigned long long>(clean),
                static_cast<unsigned long long>(mixed),
                static_cast<unsigned long long>(corrupt),
                static_cast<unsigned long long>(drop),
                mixed_pct, mid_pct, bstd, bg_mid_pct, p50, p99);
    std::fflush(stdout);
}

int main(int argc, char** argv) {
    int seconds = 12, fps = 30, width = 1920, height = 1080;
    int sync = 1, buffers = 3, load_draws = 0, fmt_fp16 = 0;
    bool server_mode = false, cross_mode = false;
    const char* title = "mgpu_wgc_stress";
    const char* attach_class = nullptr;
    bool crop_auto = false;
    const char* attach_title = nullptr;
    for (int i = 1; i < argc; ++i) {
        if (std::strcmp(argv[i], "--seconds") == 0 && i + 1 < argc) { seconds = std::atoi(argv[++i]); }
        else if (std::strcmp(argv[i], "--fps") == 0 && i + 1 < argc) { fps = std::atoi(argv[++i]); }
        else if (std::strcmp(argv[i], "--width") == 0 && i + 1 < argc) { width = std::atoi(argv[++i]); }
        else if (std::strcmp(argv[i], "--height") == 0 && i + 1 < argc) { height = std::atoi(argv[++i]); }
        else if (std::strcmp(argv[i], "--sync") == 0 && i + 1 < argc) { sync = std::atoi(argv[++i]); }
        else if (std::strcmp(argv[i], "--buffers") == 0 && i + 1 < argc) { buffers = std::atoi(argv[++i]); }
        else if (std::strcmp(argv[i], "--load-draws") == 0 && i + 1 < argc) { load_draws = std::atoi(argv[++i]); }
        else if (std::strcmp(argv[i], "--fmt") == 0 && i + 1 < argc) {
            const char* v = argv[++i];
            fmt_fp16 = (std::strcmp(v, "fp16") == 0 || std::strcmp(v, "hdr") == 0) ? 1 : 0;
        }
        else if (std::strcmp(argv[i], "--server") == 0) { server_mode = true; }
        else if (std::strcmp(argv[i], "--cross") == 0) { cross_mode = true; }
        else if (std::strcmp(argv[i], "--title") == 0 && i + 1 < argc) { title = argv[++i]; }
        else if (std::strcmp(argv[i], "--attach-class") == 0 && i + 1 < argc) { attach_class = argv[++i]; }
        else if (std::strcmp(argv[i], "--attach-title") == 0 && i + 1 < argc) { attach_title = argv[++i]; }
        else if (std::strcmp(argv[i], "--crop-auto") == 0) { crop_auto = true; }
    }
    if (seconds < 2) seconds = 2;
    if (buffers < 2) buffers = 2; if (buffers > 8) buffers = 8;
    if (fps < 5) fps = 5; if (width < 320) width = 320; if (height < 240) height = 240;
    timeBeginPeriod(1);
    const char* lm_env = std::getenv("MGPU_WGC_LAGMARK");
    const char* sm_env = std::getenv("MGPU_WGC_SETTLE_MS");
    std::printf("[stress] start %dx%d fps=%d sec=%d sync=%d buf=%d fmt=%s load=%d "
                "lagmark_env=%s settle_env=%s mode=%s\n",
                width, height, fps, seconds, sync, buffers, fmt_fp16 ? "fp16" : "bgra",
                load_draws, lm_env ? lm_env : "(default)", sm_env ? sm_env : "(default)",
                cross_mode ? "cross" : (server_mode ? "server" : "same"));
    std::fflush(stdout);

    if (attach_class != nullptr) {
        HWND hw = nullptr;
        for (int i = 0; i < 4000 && hw == nullptr; ++i) {
            hw = FindWindowA(attach_class, attach_title);
            if (hw == nullptr) { Sleep(10); }
        }
        if (hw == nullptr) {
            std::printf("[stress] attach: window not found class=%s title=%s\n",
                        attach_class, attach_title ? attach_title : "");
            return 7;
        }
        std::printf("[stress] attach: hwnd=%p class=%s\n", static_cast<void*>(hw), attach_class);
        std::fflush(stdout);
        _putenv_s("MGPU_CAPTURE_MONITOR", "1");
        Stats st;
        st.crop_auto = crop_auto;
        std::thread th(capture_thread_fn, hw, &st);
        for (int i = 0; i < 300 && !st.cap_ready.load(); ++i) { Sleep(10); }
        if (!st.cap_ready.load()) {
            st.stop.store(true); th.join(); return 7;
        }
        const double period = 1000.0 / static_cast<double>(fps);
        const double t_end = qpc_ms_now() + seconds * 1000.0;
        uint64_t seq = 0;
        while (qpc_ms_now() < t_end) {
            ++seq; st.presents.store(seq, std::memory_order_release);
            const double now = qpc_ms_now();
            const double d = (t_end - now < period) ? (t_end - now) : period;
            if (d > 1.0) { Sleep(static_cast<DWORD>(d)); } else { YieldProcessor(); }
        }
        st.stop.store(true, std::memory_order_release);
        th.join();
        print_result(st, seq, lm_env, sm_env, width, height, fps, "attach");
        timeEndPeriod(1);
        return (st.mixed.load() == 0) ? 0 : 1;
    }

    if (cross_mode) {
        wchar_t exe[MAX_PATH]{};
        GetModuleFileNameW(nullptr, exe, MAX_PATH);
        wchar_t cmd[1024]{};
        swprintf(cmd, 1024,
            L"\"%ls\" --server --seconds %d --width %d --height %d --fps %d --sync %d "
            L"--buffers %d --load-draws %d --fmt %ls --title mgpu_wgc_stress_srv",
            exe, seconds + 4, width, height, fps, sync, buffers, load_draws,
            fmt_fp16 ? L"fp16" : L"bgra");
        STARTUPINFOW si{}; si.cb = sizeof(si);
        PROCESS_INFORMATION pi{};
        if (!CreateProcessW(exe, cmd, nullptr, nullptr, FALSE, 0, nullptr, nullptr, &si, &pi)) {
            std::printf("[stress] cross: CreateProcess failed\n"); return 6;
        }
        HWND shwnd = nullptr;
        for (int i = 0; i < 500 && shwnd == nullptr; ++i) {
            Sleep(10);
            shwnd = FindWindowW(L"MgpuWgcStressWin", L"mgpu_wgc_stress_srv");
        }
        if (shwnd == nullptr) {
            std::printf("[stress] cross: server window not found\n");
            TerminateProcess(pi.hProcess, 0); CloseHandle(pi.hThread); CloseHandle(pi.hProcess);
            return 6;
        }
        std::printf("[stress] cross: server hwnd=%p\n", static_cast<void*>(shwnd));
        std::fflush(stdout);
        Stats st;
        std::thread th(capture_thread_fn, shwnd, &st);
        for (int i = 0; i < 300 && !st.cap_ready.load(); ++i) { Sleep(10); }
        if (!st.cap_ready.load()) {
            std::printf("[stress] cross: capture not ready\n");
            st.stop.store(true); th.join(); TerminateProcess(pi.hProcess, 0); return 6;
        }
        const double period = 1000.0 / static_cast<double>(fps);
        const double t_end = qpc_ms_now() + seconds * 1000.0;
        uint64_t seq = 0;
        while (qpc_ms_now() < t_end) {
            ++seq; st.presents.store(seq, std::memory_order_release);
            const double now = qpc_ms_now();
            const double d = (t_end - now < period) ? (t_end - now) : period;
            if (d > 1.0) { Sleep(static_cast<DWORD>(d)); } else { YieldProcessor(); }
        }
        st.stop.store(true, std::memory_order_release);
        th.join();
        TerminateProcess(pi.hProcess, 0); WaitForSingleObject(pi.hProcess, 3000);
        CloseHandle(pi.hThread); CloseHandle(pi.hProcess);
        print_result(st, seq, lm_env, sm_env, width, height, fps, "cross");
        timeEndPeriod(1);
        return (st.mixed.load() == 0) ? 0 : 1;
    }

    WNDCLASSEXW wc{};
    wc.cbSize = sizeof(wc); wc.lpfnWndProc = wnd_proc;
    wc.hInstance = GetModuleHandleW(nullptr); wc.lpszClassName = L"MgpuWgcStressWin";
    wc.hCursor = LoadCursorW(nullptr, MAKEINTRESOURCEW(32512));
    RegisterClassExW(&wc);
    std::wstring wtitle;
    for (const char* p = title; *p; ++p) { wtitle.push_back(static_cast<wchar_t>(*p)); }
    HWND hwnd = CreateWindowExW(WS_EX_TOPMOST, wc.lpszClassName, wtitle.c_str(),
                                WS_POPUP | WS_VISIBLE, 0, 0, width, height,
                                nullptr, nullptr, wc.hInstance, nullptr);
    if (hwnd == nullptr) { std::printf("[stress] CreateWindow FAILED\n"); return 2; }
    SetWindowPos(hwnd, HWND_TOPMOST, 0, 0, width, height, SWP_SHOWWINDOW);
    ShowWindow(hwnd, SW_SHOW); UpdateWindow(hwnd);

    DXGI_SWAP_CHAIN_DESC sd{};
    sd.BufferCount = static_cast<UINT>(buffers);
    sd.BufferDesc.Width = static_cast<UINT>(width);
    sd.BufferDesc.Height = static_cast<UINT>(height);
    sd.BufferDesc.Format = fmt_fp16 ? DXGI_FORMAT_R16G16B16A16_FLOAT : DXGI_FORMAT_B8G8R8A8_UNORM;
    sd.BufferUsage = DXGI_USAGE_RENDER_TARGET_OUTPUT;
    sd.OutputWindow = hwnd; sd.SampleDesc.Count = 1; sd.Windowed = TRUE;
    sd.SwapEffect = DXGI_SWAP_EFFECT_FLIP_DISCARD;
    sd.Flags = (sync == 0) ? DXGI_SWAP_CHAIN_FLAG_ALLOW_TEARING : 0;
    ComPtr<ID3D11Device> dev; ComPtr<ID3D11DeviceContext> ctx; ComPtr<IDXGISwapChain> swap;
    D3D_FEATURE_LEVEL fl{};
    HRESULT hr = D3D11CreateDeviceAndSwapChain(nullptr, D3D_DRIVER_TYPE_HARDWARE, nullptr,
        D3D11_CREATE_DEVICE_BGRA_SUPPORT, nullptr, 0, D3D11_SDK_VERSION, &sd, &swap, &dev, &fl, &ctx);
    if (FAILED(hr) || !dev || !swap || !ctx) {
        std::printf("[stress] D3D11CreateDeviceAndSwapChain FAILED hr=0x%08lX\n", (unsigned long)hr);
        return 3;
    }
    if (fmt_fp16) {
        ComPtr<IDXGISwapChain3> s3;
        if (SUCCEEDED(swap.As(&s3))) { (void)s3->SetColorSpace1(DXGI_COLOR_SPACE_RGB_FULL_G10_NONE_P709); }
    }
    ComPtr<ID3DBlob> vsb, psb, errb;
    hr = D3DCompile(kHlsl, std::strlen(kHlsl), "stress.hlsl", nullptr, nullptr, "vs_main", "vs_5_0", 0, 0, &vsb, &errb);
    if (FAILED(hr)) { std::printf("[stress] VS compile FAILED\n"); return 4; }
    hr = D3DCompile(kHlsl, std::strlen(kHlsl), "stress.hlsl", nullptr, nullptr, "ps_main", "ps_5_0", 0, 0, &psb, &errb);
    if (FAILED(hr)) { std::printf("[stress] PS compile FAILED\n"); return 4; }
    ComPtr<ID3D11VertexShader> vs; ComPtr<ID3D11PixelShader> ps;
    if (FAILED(dev->CreateVertexShader(vsb->GetBufferPointer(), vsb->GetBufferSize(), nullptr, &vs)) ||
        FAILED(dev->CreatePixelShader(psb->GetBufferPointer(), psb->GetBufferSize(), nullptr, &ps))) {
        std::printf("[stress] shader create FAILED\n"); return 4;
    }
    D3D11_BUFFER_DESC cbd{};
    cbd.ByteWidth = sizeof(CB); cbd.Usage = D3D11_USAGE_DYNAMIC;
    cbd.BindFlags = D3D11_BIND_CONSTANT_BUFFER; cbd.CPUAccessFlags = D3D11_CPU_ACCESS_WRITE;
    ComPtr<ID3D11Buffer> cbuf;
    if (FAILED(dev->CreateBuffer(&cbd, nullptr, &cbuf))) { std::printf("[stress] CB FAILED\n"); return 4; }
    ComPtr<ID3D11Texture2D> back; ComPtr<ID3D11RenderTargetView> rtv;
    if (FAILED(swap->GetBuffer(0, IID_PPV_ARGS(&back))) ||
        FAILED(dev->CreateRenderTargetView(back.Get(), nullptr, &rtv))) {
        std::printf("[stress] RTV FAILED\n"); return 4;
    }

    Stats st; std::thread th; bool cap_started = false;
    if (!server_mode) {
        th = std::thread(capture_thread_fn, hwnd, &st); cap_started = true;
        for (int i = 0; i < 300 && !st.cap_ready.load(); ++i) { Sleep(10); }
        if (!st.cap_ready.load()) {
            std::printf("[stress] capture thread not ready\n");
            st.stop.store(true); th.join(); return 5;
        }
    }
    ShowCursor(FALSE);
    const double t_start = qpc_ms_now() + 50.0;
    const double t_end = t_start + seconds * 1000.0;
    const double period = 1000.0 / static_cast<double>(fps);
    double next_present = t_start;
    uint64_t seq = 0;
    MSG msg{};
    while (!st.stop.load()) {
        while (PeekMessageW(&msg, nullptr, 0, 0, PM_REMOVE)) {
            TranslateMessage(&msg); DispatchMessageW(&msg);
        }
        const double now = qpc_ms_now();
        if (now >= t_end) { break; }
        if (now >= next_present) {
            const float fid = static_cast<float>(seq & 0xFFu);
            D3D11_MAPPED_SUBRESOURCE m{};
            if (SUCCEEDED(ctx->Map(cbuf.Get(), 0, D3D11_MAP_WRITE_DISCARD, 0, &m))) {
                CB cb{ static_cast<float>(width), static_cast<float>(height), fid, 0.0f };
                std::memcpy(m.pData, &cb, sizeof(cb)); ctx->Unmap(cbuf.Get(), 0);
            }
            ID3D11RenderTargetView* rtvp = rtv.Get();
            ctx->OMSetRenderTargets(1, &rtvp, nullptr);
            D3D11_VIEWPORT vp{}; vp.Width = static_cast<float>(width);
            vp.Height = static_cast<float>(height); vp.MaxDepth = 1.0f;
            ctx->RSSetViewports(1, &vp);
            ctx->IASetInputLayout(nullptr);
            ctx->IASetPrimitiveTopology(D3D11_PRIMITIVE_TOPOLOGY_TRIANGLELIST);
            ctx->VSSetShader(vs.Get(), nullptr, 0);
            ctx->PSSetShader(ps.Get(), nullptr, 0);
            ID3D11Buffer* cbv = cbuf.Get();
            ctx->PSSetConstantBuffers(0, 1, &cbv);
            ctx->Draw(3, 0);
            for (int d = 0; d < load_draws; ++d) { ctx->Draw(3, 0); }
            if (sync == 0) { swap->Present(0, DXGI_PRESENT_ALLOW_TEARING); }
            else { swap->Present(1, 0); }
            ++seq;
            st.presents.store(seq, std::memory_order_release);
            next_present += period;
            if (next_present < now - period * 2.0) { next_present = now + period; }
        } else {
            const double d = next_present - now;
            if (d > 1.5) { Sleep(1); } else { YieldProcessor(); }
        }
    }
    st.stop.store(true, std::memory_order_release);
    if (cap_started) { th.join(); }
    if (server_mode) {
        ShowCursor(TRUE); DestroyWindow(hwnd); timeEndPeriod(1);
        std::printf("[stress] SERVER done presents=%llu\n", static_cast<unsigned long long>(seq));
        std::fflush(stdout);
        return 0;
    }
    print_result(st, seq, lm_env, sm_env, width, height, fps, "same");
    const uint64_t mixed = st.mixed.load();
    ShowCursor(TRUE); DestroyWindow(hwnd); timeEndPeriod(1);
    return (mixed == 0) ? 0 : 1;
}
#endif  // _WIN32
