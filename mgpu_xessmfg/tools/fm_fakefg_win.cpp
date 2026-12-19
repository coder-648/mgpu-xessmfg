// ============================================================================
//  tools/fm_fakefg_win.cpp
//
//  **复现台进程 A：假 fakerFG**（不需要游戏）。
//  按 MgpuFgApi 接缝驱动出货的 xess_mfg_producer.dll：
//    subscribe 收下每帧 sink → 每帧用打开着的 command list 发布一条记录
//    （合成 colour/backbuffer/MV/depth）→ close+submit → present()。
//  共享页 / 跨卡堆 / 槽 / fence / 编码 / 发布 全由生产者 DLL 自己完成。
//
//  用法：fr_harness.exe [--frames N] [--w W] [--h H] [--dll <path>]
// ============================================================================
#ifndef NOMINMAX
#define NOMINMAX
#endif
#include <windows.h>
#include <timeapi.h>
#include <d3d12.h>
#include <d3dcompiler.h>
#include <dxgi1_6.h>
#include <wrl/client.h>
#pragma comment(lib, "winmm.lib")   // timeBeginPeriod(1)：变帧率脚本需要 1ms 级 Sleep

#include <cmath>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <string>
#include <vector>

#include "mgpu_producer_api.h"   // MgpuProducerApi / MgpuProducerGetApi
#include "mgpu_fg_api.h"              // MgpuFgApi / MgpuFgFrame / MgpuFgResource
#include "mgpu/transport/xm_protocol.h"   // ★ 2026-12-19：frame.bin（XmFrameShared）元数据重放

using Microsoft::WRL::ComPtr;

namespace {

struct Args {
    int      frames = 300;
    uint32_t w = 3840, h = 2160;
    std::string dll = "xess_mfg_producer.dll";
    std::string data = "E:/mgpu_dataset/20261121_155534_full/seg-full";
    double hz = 60.0;   // 实时节流：0 = 不限速
    // ---- 2026-12-15（复现台补强：模拟 2077 原生变帧率/重负载）------------------
    //   --hz-script "40:3000,30:4000"  分段循环的原生帧率（hz:ms，设置后覆盖 --hz）
    //   --hz-jitter 0.15               每帧周期 ±15% 抖动（确定性种子）
    //   --gpu-copies N                 每帧额外 N 次整帧 4K CopyResource（渲染卡重负载）
    //   env 兜底：HARNESS_HZ / HARNESS_HZ_SCRIPT / HARNESS_HZ_JITTER /
    //             HARNESS_HZ_SEED / HARNESS_GPU_LOAD_COPIES（方便矩阵只传 env）
    std::string hz_script;
    double hz_jitter = 0.0;
    unsigned seed = 1u;
    int gpu_copies = 0;
    // 模拟游戏 render 耗时（producer 的 work = 两次 present 之间的间隔）：
    //   --work-ms N    每帧在 producer present 前 pad 到 N ms（固定）
    //   --work-frac F  每帧 pad 到 F × (1000/hz_cur) ms（跟随变帧率，0.9≈真实游戏）
    //   env: HARNESS_WORK_MS / HARNESS_WORK_FRAC
    double work_ms = 0.0;
    double work_frac = 0.0;
    // 2026-12-16: synthetic moving pattern + ground-truth MV/depth (full pipeline ghost test)
    bool pattern_on = false;
    double pan_px = 12.0;
    int mv_mode = 0;
};

struct HzSeg { double hz = 0.0; double ms = 0.0; };

MgpuFgFrameSink g_sink = nullptr;
void*           g_sink_user = nullptr;

uint32_t api_mode(void) { return 1u; }
int      api_frame_available(void) { return 1; }
int      api_acquire(MgpuFgFrame* out) { (void)out; return 1; }
void     api_release(void) {}
void     api_log(const char* line) {
    if (line != nullptr) { std::printf("[fakefg] %s", line); std::fflush(stdout); }
}
void*    api_shared_block(uint32_t* v) { if (v != nullptr) { *v = 0u; } return nullptr; }
int      api_subscribe(MgpuFgFrameSink sink, void* user) {
    g_sink = sink; g_sink_user = user;
    std::printf("[fakefg] subscribe sink=%p user=%p\n",
                reinterpret_cast<void*>(sink), static_cast<void*>(user));
    std::fflush(stdout);
    return 0;
}
void     api_unsubscribe(void) { g_sink = nullptr; }

MgpuFgApi g_fgapi{
    sizeof(MgpuFgApi), 2u,
    &api_mode, &api_frame_available, &api_acquire, &api_release,
    &api_log, &api_shared_block, &api_subscribe, &api_unsubscribe
};

ComPtr<ID3D12Resource> MakeTex(ID3D12Device* dev, uint32_t w, uint32_t h,
                               DXGI_FORMAT fmt, D3D12_RESOURCE_FLAGS flags) {
    D3D12_HEAP_PROPERTIES hp{};
    hp.Type = D3D12_HEAP_TYPE_DEFAULT;
    D3D12_RESOURCE_DESC d{};
    d.Dimension = D3D12_RESOURCE_DIMENSION_TEXTURE2D;
    d.Width = w; d.Height = h; d.DepthOrArraySize = 1; d.MipLevels = 1;
    d.Format = fmt; d.SampleDesc.Count = 1;
    d.Layout = D3D12_TEXTURE_LAYOUT_UNKNOWN;
    d.Flags = flags;
    ComPtr<ID3D12Resource> r;
    if (FAILED(dev->CreateCommittedResource(&hp, D3D12_HEAP_FLAG_NONE, &d,
                                            D3D12_RESOURCE_STATE_COMMON, nullptr,
                                            IID_PPV_ARGS(&r)))) {
        return nullptr;
    }
    return r;
}


}  // namespace

// ---- 每帧驱动：打开 list → sink(frame) → close/submit → present(queue) ----

struct PatCB { float W, H, fid, pad, panPx, pad2, pad3, pad4; };
static const char* kPatHlsl = R"HLSL(
cbuffer PC : register(b0) { float W; float H; float fid; float pad; float panPx; float pad2; float pad3; float pad4; };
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
    uint b = ((id >> bit) & 1u) ^ (uint)(copy & 1);
    float2 local = frac(uv * float2(6.0, 4.0));
    bool center = (local.x > 0.30 && local.x < 0.70 && local.y > 0.25 && local.y < 0.75);
    float3 col;
    if (center) {
        col = float3((float)b, (float)b, (float)b);
    } else {
        float shift = fid * panPx / W;
        float s1 = frac((uv.x - shift + uv.y * 0.37) * 48.0);
        float g = step(0.5, s1);
        col = float3(g, g, g);
    }
    return float4(col, 1.0);
}
)HLSL";
static const char* kMotHlsl = R"HLSL(
RWTexture2D<float2> mv : register(u0);
RWTexture2D<float> dp : register(u1);
cbuffer MC : register(b0) { float W; float H; float mvx; float mvy; float depthv; float pad0; float pad1; float pad2; };
[numthreads(8, 8, 1)]
void main(uint3 id : SV_DispatchThreadID) {
    if (id.x >= (uint)W || id.y >= (uint)H) { return; }
    float2 uv = (float2(id.xy) + 0.5) / float2(W, H);
    int tx = clamp((int)floor(uv.x * 6.0), 0, 5);
    int ty = clamp((int)floor(uv.y * 4.0), 0, 3);
    float2 local = frac(uv * float2(6.0, 4.0));
    bool center = (local.x > 0.25 && local.x < 0.75 && local.y > 0.20 && local.y < 0.80);
    mv[id.xy] = center ? float2(0.0, 0.0) : float2(mvx, mvy);
    dp[id.xy] = depthv;
}
)HLSL";

int main(int argc, char** argv) {
    (void)timeBeginPeriod(1);   // 1ms 定时器：Sleep 才能实现 40/45/70fps 变帧率
    // 必须 DPI-aware：否则窗口客户区被系统放大 1.25x，消费端会按 4800x2700 去配几何
    if (auto* p = reinterpret_cast<BOOL(WINAPI*)(void*)>(
            GetProcAddress(GetModuleHandleW(L"user32.dll"), "SetProcessDpiAwarenessContext"))) {
        (void)p(reinterpret_cast<void*>(-4));   // PER_MONITOR_AWARE_V2
    } else { SetProcessDPIAware(); }
    Args a;
    bool cli_hz = false;
    for (int i = 1; i < argc; ++i) {
        const std::string s = argv[i];
        auto nxt = [&]() -> std::string { return (i + 1 < argc) ? std::string(argv[++i]) : std::string(); };
        if (s == "--frames")   { a.frames = std::atoi(nxt().c_str()); }
        else if (s == "--w")   { a.w = static_cast<uint32_t>(std::atoi(nxt().c_str())); }
        else if (s == "--h")   { a.h = static_cast<uint32_t>(std::atoi(nxt().c_str())); }
        else if (s == "--dll") { a.dll = nxt(); }
        else if (s == "--data") { a.data = nxt(); }
        else if (s == "--nodata") { a.data.clear(); }
        else if (s == "--hz")  { a.hz = std::atof(nxt().c_str()); cli_hz = true; }
        else if (s == "--hz-script")  { a.hz_script = nxt(); }
        else if (s == "--hz-jitter")  { a.hz_jitter = std::atof(nxt().c_str()); }
        else if (s == "--seed")       { a.seed = static_cast<unsigned>(std::strtoul(nxt().c_str(), nullptr, 0)); }
        else if (s == "--gpu-copies") { a.gpu_copies = std::atoi(nxt().c_str()); }
        else if (s == "--work-ms")    { a.work_ms = std::atof(nxt().c_str()); }
        else if (s == "--work-frac")  { a.work_frac = std::atof(nxt().c_str()); }
        else if (s == "--pattern")    { a.pattern_on = true; }
        else if (s == "--pan-px")     { a.pan_px = std::atof(nxt().c_str()); }
    }
    // env 兜底（run_matrix / run_scenarios 只传 env，不改 bat）
    if (!cli_hz) {
        if (const char* e = std::getenv("HARNESS_HZ")) { a.hz = std::atof(e); }
    }
    if (a.hz_script.empty()) {
        if (const char* e = std::getenv("HARNESS_HZ_SCRIPT")) { a.hz_script = e; }
    }
    if (a.hz_jitter == 0.0) {
        if (const char* e = std::getenv("HARNESS_HZ_JITTER")) { a.hz_jitter = std::atof(e); }
    }
    if (a.seed == 1u) {
        if (const char* e = std::getenv("HARNESS_HZ_SEED")) {
            a.seed = static_cast<unsigned>(std::strtoul(e, nullptr, 0));
        }
    }
    if (a.gpu_copies == 0) {
        if (const char* e = std::getenv("HARNESS_GPU_LOAD_COPIES")) { a.gpu_copies = std::atoi(e); }
    }
    if (a.work_ms == 0.0) {
        if (const char* e = std::getenv("HARNESS_WORK_MS")) { a.work_ms = std::atof(e); }
    }
    if (a.work_frac == 0.0) {
        if (const char* e = std::getenv("HARNESS_WORK_FRAC")) { a.work_frac = std::atof(e); }
    }
    if (const char* e = std::getenv("MGPU_HARNESS_PATTERN")) {
        if (e[0] == '1') { a.pattern_on = true; }
    }
    if (const char* e = std::getenv("HARNESS_PAN_PX")) { a.pan_px = std::atof(e); }
    if (const char* e = std::getenv("HARNESS_MV_MODE")) { a.mv_mode = std::atoi(e); }
    if (a.hz_jitter < 0.0) { a.hz_jitter = 0.0; }
    if (a.hz_jitter > 0.9) { a.hz_jitter = 0.9; }
    if (a.gpu_copies < 0) { a.gpu_copies = 0; }
    if (a.work_ms < 0.0) { a.work_ms = 0.0; }
    if (a.work_frac < 0.0) { a.work_frac = 0.0; }
    if (a.work_frac > 1.5) { a.work_frac = 1.5; }
    // --hz-script 解析："hz:ms,hz:ms,..."（循环）。设置后由脚本接管节流。
    std::vector<HzSeg> hz_segs;
    double hz_total_ms = 0.0;
    if (!a.hz_script.empty()) {
        size_t pos = 0;
        while (pos <= a.hz_script.size()) {
            const size_t comma = a.hz_script.find(',', pos);
            const std::string item = a.hz_script.substr(
                pos, comma == std::string::npos ? std::string::npos : comma - pos);
            const size_t col = item.find(':');
            const double h = std::atof(item.substr(0, col).c_str());
            const double m = (col == std::string::npos)
                                 ? 0.0 : std::atof(item.substr(col + 1).c_str());
            if (h > 0.0 && m > 0.0) {
                HzSeg sg; sg.hz = h; sg.ms = m;
                hz_segs.push_back(sg);
                hz_total_ms += m;
            }
            if (comma == std::string::npos) { break; }
            pos = comma + 1;
        }
        if (!hz_segs.empty()) { a.hz = 0.0; }
    }
    if (a.frames < 1) { a.frames = 1; }
    std::printf("[harness] dll=%s %ux%u frames=%d\n", a.dll.c_str(), a.w, a.h, a.frames);
    std::printf("[harness] pacing: ");
    if (!hz_segs.empty()) {
        std::printf("script=");
        for (size_t i = 0; i < hz_segs.size(); ++i) {
            std::printf("%s%.2fHz/%.0fms", i ? "," : "", hz_segs[i].hz, hz_segs[i].ms);
        }
        std::printf(" (cycle %.0fms)", hz_total_ms);
    } else {
        std::printf("hz=%.2f", a.hz);
    }
    std::printf(" jitter=%.0f%% seed=%u gpu_copies=%d work_ms=%.1f work_frac=%.2f pattern=%d pan=%.1f mv_mode=%d\n",
                a.hz_jitter * 100.0, a.seed, a.gpu_copies, a.work_ms, a.work_frac, a.pattern_on ? 1 : 0, a.pan_px, a.mv_mode);
    std::fflush(stdout);

    HMODULE mod = LoadLibraryA(a.dll.c_str());
    if (mod == nullptr) { std::printf("[harness] LoadLibrary 失败 (%lu)\n", GetLastError()); return 2; }
    auto get_api = reinterpret_cast<MgpuProducerApi*(MGPU_PRODUCER_CALL*)(uint32_t, uint32_t)>(
        GetProcAddress(mod, MGPU_PRODUCER_API_EXPORT));
    if (get_api == nullptr) { std::printf("[harness] 找不到 %s\n", MGPU_PRODUCER_API_EXPORT); return 2; }
    MgpuProducerApi* api = get_api(0u, 0u);
    if (api == nullptr || api->start == nullptr) { std::printf("[harness] api 无效\n"); return 2; }
    std::printf("[harness] producer api v%u size=%u\n", api->version, api->size);

    // ★ D3D12 调试层：我们要抓的是"哪一条调用非法"（dev_removed=0x887A0001）
    {
        ComPtr<ID3D12Debug> dbg;
        if (SUCCEEDED(D3D12GetDebugInterface(IID_PPV_ARGS(&dbg)))) {
            dbg->EnableDebugLayer();
            std::printf("[harness] D3D12 debug layer ON\n");
        } else {
            std::printf("[harness] D3D12 debug layer unavailable\n");
        }
    }
    ComPtr<IDXGIFactory4> fac;
    if (FAILED(CreateDXGIFactory1(IID_PPV_ARGS(&fac)))) { return 3; }
    ComPtr<ID3D12Device> dev;
    std::wstring aname;
    // 2026-12-13: 复现台必须是双卡 —— 3080 Ti 跑生产者，6750 GRE 跑消费者。
    //   原实现取"第一个能建 D3D12 设备的适配器" = 接显示器的 6750 GRE，
    //   于是编码/解码/present 全在一张卡上抢 GPU（work_p95 18~22ms 超帧预算）。
    //   规则: HARNESS_GPU=<idx> > HARNESS_GPU_VENDOR=<vendor> > 无桌面的适配器 > 第一块。
    {
        struct Cand { ComPtr<IDXGIAdapter1> a; DXGI_ADAPTER_DESC1 d; bool desktop; };
        std::vector<Cand> cands;
        ComPtr<IDXGIAdapter1> ad;
        for (UINT i = 0; fac->EnumAdapters1(i, &ad) == S_OK; ++i) {
            DXGI_ADAPTER_DESC1 d{};
            ad->GetDesc1(&d);
            if (d.Flags & DXGI_ADAPTER_FLAG_SOFTWARE) { continue; }
            bool desk = false;
            ComPtr<IDXGIOutput> o;
            if (SUCCEEDED(ad->EnumOutputs(0, &o)) && o != nullptr) {
                DXGI_OUTPUT_DESC od{};
                if (SUCCEEDED(o->GetDesc(&od)) && od.AttachedToDesktop) { desk = true; }
            }
            std::wprintf(L"[harness] adapter[%u] vendor=0x%04X '%ls' desktop=%d\n",
                         i, d.VendorId, d.Description, desk ? 1 : 0);
            cands.push_back({ ad, d, desk });
        }
        int pick = -1;
        if (const char* e = std::getenv("HARNESS_GPU")) {
            const int idx = std::atoi(e);
            if (idx >= 0 && idx < static_cast<int>(cands.size())) { pick = idx; }
        }
        if (pick < 0) {
            if (const char* e = std::getenv("HARNESS_GPU_VENDOR")) {
                const unsigned vid = (std::strstr(e, "nvidia") != nullptr || std::strstr(e, "NV") != nullptr)
                                         ? 0x10DEu : static_cast<unsigned>(std::strtoul(e, nullptr, 0));
                for (size_t i = 0; i < cands.size(); ++i) {
                    if (cands[i].d.VendorId == vid) { pick = static_cast<int>(i); break; }
                }
            }
        }
        if (pick < 0) {
            // ★ 复现台口径：**NVIDIA(0x10DE) 是生产/渲染卡**（3080 Ti），AMD(0x1002) 接
            //   显示器做消费卡。实测两块卡都会报 AttachedToDesktop=1，所以"无桌面"规则
            //   不成立，这里直接按厂商优先。
            for (size_t i = 0; i < cands.size(); ++i) {
                if (cands[i].d.VendorId == 0x10DEu) { pick = static_cast<int>(i); break; }
            }
        }
        if (pick < 0) {
            for (size_t i = 0; i < cands.size(); ++i) {
                if (!cands[i].desktop) { pick = static_cast<int>(i); break; }
            }
        }
        if (pick < 0 && !cands.empty()) { pick = 0; }
        if (pick < 0) { std::printf("[harness] no D3D12 adapter\n"); return 3; }
        if (FAILED(D3D12CreateDevice(cands[pick].a.Get(), D3D_FEATURE_LEVEL_11_0,
                                     IID_PPV_ARGS(&dev)))) {
            std::printf("[harness] D3D12CreateDevice failed on adapter %d\n", pick);
            return 3;
        }
        aname = cands[pick].d.Description;
        std::printf("[harness] picked adapter %d (vendor=0x%04X desktop=%d) = PRODUCER render card\n",
                    pick, cands[pick].d.VendorId, cands[pick].desktop ? 1 : 0);
    }
    if (dev == nullptr) { std::printf("[harness] no D3D12 device\n"); return 3; }
    std::wprintf(L"[harness] device: %ls\n", aname.c_str());

    // ★ 调试层信息队列：把"非法调用"的具体描述打出来（dev_removed=0x887A0001）
    ComPtr<ID3D12InfoQueue> iq;
    (void)dev->QueryInterface(IID_PPV_ARGS(&iq));
    auto drain = [&iq](const char* tag) {
        if (iq == nullptr) { return; }
        const UINT64 n = iq->GetNumStoredMessages();
        for (UINT64 i = 0; i < n; ++i) {
            SIZE_T len = 0;
            if (FAILED(iq->GetMessage(i, nullptr, &len)) || len == 0u) { continue; }
            std::vector<char> buf(len);
            auto* m = reinterpret_cast<D3D12_MESSAGE*>(buf.data());
            if (FAILED(iq->GetMessage(i, m, &len))) { continue; }
            if (m->Severity < D3D12_MESSAGE_SEVERITY_WARNING) { continue; }
            std::printf("[dx12 %s] sev=%d id=%d: %s\n", tag,
                        static_cast<int>(m->Severity), static_cast<int>(m->ID),
                        (m->pDescription != nullptr) ? m->pDescription : "?");
            std::fflush(stdout);
        }
        iq->ClearStoredMessages();
    };
    if (iq != nullptr) { std::printf("[harness] D3D12 info queue attached\n"); }

    D3D12_COMMAND_QUEUE_DESC qd{};
    qd.Type = D3D12_COMMAND_LIST_TYPE_DIRECT;
    ComPtr<ID3D12CommandQueue> q;
    ComPtr<ID3D12CommandAllocator> alloc;
    ComPtr<ID3D12GraphicsCommandList> list;
    if (FAILED(dev->CreateCommandQueue(&qd, IID_PPV_ARGS(&q))) ||
        FAILED(dev->CreateCommandAllocator(D3D12_COMMAND_LIST_TYPE_DIRECT, IID_PPV_ARGS(&alloc))) ||
        FAILED(dev->CreateCommandList(0, D3D12_COMMAND_LIST_TYPE_DIRECT, alloc.Get(), nullptr,
                                      IID_PPV_ARGS(&list)))) {
        std::printf("[harness] 队列/list 创建失败\n");
        return 3;
    }
    list->Close();
    ComPtr<ID3D12Fence> fen;
    if (FAILED(dev->CreateFence(0, D3D12_FENCE_FLAG_NONE, IID_PPV_ARGS(&fen)))) { return 3; }
    HANDLE ev = CreateEventW(nullptr, FALSE, FALSE, nullptr);
    uint64_t fv = 0;
    auto flush = [&](uint64_t v) {
        q->Signal(fen.Get(), v);
        if (fen->GetCompletedValue() < v) {
            fen->SetEventOnCompletion(v, ev);
            WaitForSingleObject(ev, 5000);
        }
    };

    // ---- 可见窗口 + 真 swapchain：让消费端的 WGC 有东西可抓（游戏内 1:1 路径）----
    const wchar_t* kCls = L"mgpu_fr_harness_wnd";
    WNDCLASSEXW wc{};
    wc.cbSize = sizeof(wc);
    wc.lpfnWndProc = DefWindowProcW;
    wc.hInstance = GetModuleHandleW(nullptr);
    wc.lpszClassName = kCls;
    wc.hCursor = LoadCursorA(nullptr, IDC_ARROW);
    RegisterClassExW(&wc);
    // 用**普通应用窗口**形状（有标题栏/边框、非 topmost）：
    //   WGC 的 CreateForWindow 对"裸 popup + topmost"窗口返回 E_INVALIDARG（实测
    //   0x80070057），对普通窗口正常。
    // ★ 2026-12-14：**无边框 3840x2160**（对齐真实游戏的 borderless fullscreen）。
    //   以前用 WS_OVERLAPPEDWINDOW + AdjustWindowRectEx：窗口比屏幕高 → 客户区被压成
    //   3840x2135，WGC 抓到 3842x2174 ⇒ 消费端 marker 角点（按 WGC 尺寸算）与生产端画在
    //   3840x2160 后缓冲上的角点错位 ⇒ marker 永远解不出（ok=0 fail=N），配对退回时间窗。
    //   改成 WS_POPUP（注意不加 topmost：WGC CreateForWindow 对 popup+topmost 会拒绝）。
    RECT rc{ 0, 0, static_cast<LONG>(a.w), static_cast<LONG>(a.h) };
    const DWORD style = WS_POPUP;
    HWND hwnd = CreateWindowExW(0, kCls, L"fr_harness", style | WS_VISIBLE,
                                0, 0, rc.right - rc.left, rc.bottom - rc.top,
                                nullptr, nullptr, wc.hInstance, nullptr);
    if (hwnd == nullptr) { std::printf("[harness] create window failed"); return 3; }
    ShowWindow(hwnd, SW_SHOWNORMAL);
    UpdateWindow(hwnd);

    ComPtr<IDXGISwapChain1> sc;
    ComPtr<IDXGISwapChain3> sc3;
    {
        DXGI_SWAP_CHAIN_DESC1 sd{};
        sd.Width = a.w; sd.Height = a.h;
        sd.Format = DXGI_FORMAT_R10G10B10A2_UNORM;   // 和游戏/消费端同一格式
        sd.SampleDesc.Count = 1;
        sd.BufferUsage = DXGI_USAGE_RENDER_TARGET_OUTPUT;
        sd.BufferCount = 4;
        sd.SwapEffect = DXGI_SWAP_EFFECT_FLIP_DISCARD;
        sd.Scaling = DXGI_SCALING_STRETCH;
        if (FAILED(fac->CreateSwapChainForHwnd(q.Get(), hwnd, &sd, nullptr, nullptr, &sc))) {
            std::printf("[harness] swapchain 创建失败\n");
            return 3;
        }
    }
    ComPtr<ID3D12DescriptorHeap> rtv_heap;
    {
        D3D12_DESCRIPTOR_HEAP_DESC hd{};
        hd.Type = D3D12_DESCRIPTOR_HEAP_TYPE_RTV;
        hd.NumDescriptors = 8;
        if (FAILED(dev->CreateDescriptorHeap(&hd, IID_PPV_ARGS(&rtv_heap)))) { return 3; }
    }
    if (FAILED(sc.As(&sc3))) { std::printf("[harness] swapchain3 QI 失败\n"); return 3; }
    const UINT rtv_inc = dev->GetDescriptorHandleIncrementSize(D3D12_DESCRIPTOR_HEAP_TYPE_RTV);
    ComPtr<ID3D12Resource> bb_res[4];
    for (UINT i = 0; i < 4; ++i) {
        if (FAILED(sc->GetBuffer(i, IID_PPV_ARGS(&bb_res[i])))) { return 3; }
        D3D12_CPU_DESCRIPTOR_HANDLE cd = rtv_heap->GetCPUDescriptorHandleForHeapStart();
        cd.ptr += static_cast<SIZE_T>(i) * rtv_inc;
        dev->CreateRenderTargetView(bb_res[i].Get(), nullptr, cd);
    }
    std::printf("[harness] 可见窗口 %ux%u + swapchain(R10G10B10A2, 4 bufs)\n", a.w, a.h);
    // 2026-12-16: optional moving pattern + frame-ID tiles + ground-truth MV/depth
    ComPtr<ID3D12RootSignature> pat_rs;
    ComPtr<ID3D12PipelineState> pat_pso;
    ComPtr<ID3D12Resource> pat_cb;
    PatCB* pat_cb_ptr = nullptr;
    ComPtr<ID3D12RootSignature> mot_rs;
    ComPtr<ID3D12PipelineState> mot_pso;
    ComPtr<ID3D12DescriptorHeap> uav_heap;
    UINT uav_inc = 0u;
    D3D12_CPU_DESCRIPTOR_HANDLE uav_cpu{};
    D3D12_GPU_DESCRIPTOR_HANDLE uav_gpu{};
    if (a.pattern_on) {
        ComPtr<ID3DBlob> vsb, psb, errb;
        HRESULT hrp = D3DCompile(kPatHlsl, std::strlen(kPatHlsl), "pat.hlsl", nullptr, nullptr,
                                 "vs_main", "vs_5_0", 0, 0, &vsb, &errb);
        if (FAILED(hrp)) { std::printf("[harness] pattern VS compile FAILED\n"); return 4; }
        hrp = D3DCompile(kPatHlsl, std::strlen(kPatHlsl), "pat.hlsl", nullptr, nullptr,
                         "ps_main", "ps_5_0", 0, 0, &psb, &errb);
        if (FAILED(hrp)) { std::printf("[harness] pattern PS compile FAILED\n"); return 4; }
        D3D12_ROOT_PARAMETER prm[1]{};
        prm[0].ParameterType = D3D12_ROOT_PARAMETER_TYPE_32BIT_CONSTANTS;
        prm[0].Constants.Num32BitValues = 8;
        prm[0].ShaderVisibility = D3D12_SHADER_VISIBILITY_ALL;
        D3D12_ROOT_SIGNATURE_DESC rsd{};
        rsd.NumParameters = 1; rsd.pParameters = prm; rsd.Flags = D3D12_ROOT_SIGNATURE_FLAG_NONE;
        ComPtr<ID3DBlob> sig;
        if (FAILED(D3D12SerializeRootSignature(&rsd, D3D_ROOT_SIGNATURE_VERSION_1, &sig, &errb)) ||
            FAILED(dev->CreateRootSignature(0, sig->GetBufferPointer(), sig->GetBufferSize(),
                                            IID_PPV_ARGS(&pat_rs)))) {
            std::printf("[harness] pattern root signature FAILED\n"); return 4;
        }
        D3D12_GRAPHICS_PIPELINE_STATE_DESC pd{};
        pd.pRootSignature = pat_rs.Get();
        pd.VS = { vsb->GetBufferPointer(), vsb->GetBufferSize() };
        pd.PS = { psb->GetBufferPointer(), psb->GetBufferSize() };
        pd.BlendState.RenderTarget[0].RenderTargetWriteMask = D3D12_COLOR_WRITE_ENABLE_ALL;
        pd.SampleMask = UINT_MAX;
        pd.RasterizerState.FillMode = D3D12_FILL_MODE_SOLID;
        pd.RasterizerState.CullMode = D3D12_CULL_MODE_NONE;
        pd.RasterizerState.DepthClipEnable = TRUE;
        pd.PrimitiveTopologyType = D3D12_PRIMITIVE_TOPOLOGY_TYPE_TRIANGLE;
        pd.NumRenderTargets = 1;
        pd.RTVFormats[0] = DXGI_FORMAT_R10G10B10A2_UNORM;
        pd.SampleDesc.Count = 1;
        if (FAILED(dev->CreateGraphicsPipelineState(&pd, IID_PPV_ARGS(&pat_pso)))) {
            std::printf("[harness] pattern PSO FAILED\n"); return 4;
        }
        // compute: masked MV (static tiles = 0, background = pan) + depth
        {
            ComPtr<ID3DBlob> csb, e2;
            HRESULT hrc = D3DCompile(kMotHlsl, std::strlen(kMotHlsl), "mot.hlsl", nullptr, nullptr,
                                     "main", "cs_5_0", 0, 0, &csb, &e2);
            if (FAILED(hrc)) { std::printf("[harness] motion CS compile FAILED\n"); return 4; }
            D3D12_DESCRIPTOR_RANGE ur{};
            ur.RangeType = D3D12_DESCRIPTOR_RANGE_TYPE_UAV;
            ur.NumDescriptors = 2; ur.BaseShaderRegister = 0;
            ur.OffsetInDescriptorsFromTableStart = 0;
            D3D12_ROOT_PARAMETER mp[2]{};
            mp[0].ParameterType = D3D12_ROOT_PARAMETER_TYPE_32BIT_CONSTANTS;
            mp[0].Constants.Num32BitValues = 8;
            mp[0].ShaderVisibility = D3D12_SHADER_VISIBILITY_ALL;
            mp[1].ParameterType = D3D12_ROOT_PARAMETER_TYPE_DESCRIPTOR_TABLE;
            mp[1].DescriptorTable.NumDescriptorRanges = 1;
            mp[1].DescriptorTable.pDescriptorRanges = &ur;
            mp[1].ShaderVisibility = D3D12_SHADER_VISIBILITY_ALL;
            D3D12_ROOT_SIGNATURE_DESC mrsd{};
            mrsd.NumParameters = 2; mrsd.pParameters = mp;
            mrsd.Flags = D3D12_ROOT_SIGNATURE_FLAG_NONE;
            ComPtr<ID3DBlob> msig;
            if (FAILED(D3D12SerializeRootSignature(&mrsd, D3D_ROOT_SIGNATURE_VERSION_1, &msig, &e2)) ||
                FAILED(dev->CreateRootSignature(0, msig->GetBufferPointer(), msig->GetBufferSize(),
                                                IID_PPV_ARGS(&mot_rs)))) {
                std::printf("[harness] motion root signature FAILED\n"); return 4;
            }
            D3D12_COMPUTE_PIPELINE_STATE_DESC cpd{};
            cpd.pRootSignature = mot_rs.Get();
            cpd.CS = { csb->GetBufferPointer(), csb->GetBufferSize() };
            if (FAILED(dev->CreateComputePipelineState(&cpd, IID_PPV_ARGS(&mot_pso)))) {
                std::printf("[harness] motion PSO FAILED\n"); return 4;
            }
        }
        D3D12_HEAP_PROPERTIES up{}; up.Type = D3D12_HEAP_TYPE_UPLOAD;
        D3D12_RESOURCE_DESC cbd{};
        cbd.Dimension = D3D12_RESOURCE_DIMENSION_BUFFER;
        cbd.Width = sizeof(PatCB) * 8u; cbd.Height = 1; cbd.DepthOrArraySize = 1; cbd.MipLevels = 1;
        cbd.Format = DXGI_FORMAT_UNKNOWN; cbd.SampleDesc.Count = 1;
        cbd.Layout = D3D12_TEXTURE_LAYOUT_ROW_MAJOR;
        if (FAILED(dev->CreateCommittedResource(&up, D3D12_HEAP_FLAG_NONE, &cbd,
                D3D12_RESOURCE_STATE_GENERIC_READ, nullptr, IID_PPV_ARGS(&pat_cb)))) {
            std::printf("[harness] pattern CB FAILED\n"); return 4;
        }
        void* pmap = nullptr;
        if (FAILED(pat_cb->Map(0, nullptr, &pmap)) || pmap == nullptr) { return 4; }
        pat_cb_ptr = static_cast<PatCB*>(pmap);
        std::printf("[harness] PATTERN ON: moving tiles + frame-id + GT MV/depth (pan=%.1f px/frame)\n", a.pan_px);
        std::fflush(stdout);
    }


    // ★ 2026-12-19：合成 HUDless / 红色 UI 块已移除 —— 复现台现在有完整真实游戏数据
    //   （v16_raw 数据集 colour 来自 Present 后缓冲，本身已含 HUD），不再需要自造画面。
    if (std::getenv("MGPU_HARNESS_HUDLESS") != nullptr) {
        std::printf("[harness] note: synthetic HUDLESS/red block removed (real dataset colour is used)\n");
        std::fflush(stdout);
    }

    const auto F_UAV = D3D12_RESOURCE_FLAG_ALLOW_UNORDERED_ACCESS;
    const uint32_t rw = a.w, rh = a.h;    // 与游戏一致：MV/depth 也在渲染分辨率
    ComPtr<ID3D12Resource> mv     = MakeTex(dev.Get(), rw, rh, DXGI_FORMAT_R16G16_FLOAT, F_UAV);
    ComPtr<ID3D12Resource> depth  = MakeTex(dev.Get(), rw, rh, DXGI_FORMAT_R32_FLOAT, F_UAV);
    if (mv == nullptr || depth == nullptr) {
        std::printf("[harness] 纹理创建失败\n");
        return 4;
    }
    std::printf("[harness] 合成纹理: mv/depth %ux%u\n", rw, rh);
    if (a.pattern_on) {
        D3D12_DESCRIPTOR_HEAP_DESC hd{};
        hd.Type = D3D12_DESCRIPTOR_HEAP_TYPE_CBV_SRV_UAV;
        hd.NumDescriptors = 2;
        hd.Flags = D3D12_DESCRIPTOR_HEAP_FLAG_SHADER_VISIBLE;
        if (FAILED(dev->CreateDescriptorHeap(&hd, IID_PPV_ARGS(&uav_heap)))) {
            std::printf("[harness] pattern UAV heap FAILED\n"); return 4;
        }
        uav_inc = dev->GetDescriptorHandleIncrementSize(D3D12_DESCRIPTOR_HEAP_TYPE_CBV_SRV_UAV);
        uav_cpu = uav_heap->GetCPUDescriptorHandleForHeapStart();
        uav_gpu = uav_heap->GetGPUDescriptorHandleForHeapStart();
        D3D12_UNORDERED_ACCESS_VIEW_DESC ud{};
        ud.ViewDimension = D3D12_UAV_DIMENSION_TEXTURE2D;
        ud.Format = DXGI_FORMAT_R16G16_FLOAT;
        dev->CreateUnorderedAccessView(mv.Get(), nullptr, &ud, uav_cpu);
        D3D12_CPU_DESCRIPTOR_HANDLE d = uav_cpu; d.ptr += uav_inc;
        ud.Format = DXGI_FORMAT_R32_FLOAT;
        dev->CreateUnorderedAccessView(depth.Get(), nullptr, &ud, d);
    }


    // ---- 2026-12-15：可选渲染卡重负载（HARNESS_GPU_LOAD_COPIES）------------------------
    //   每帧在游戏队列上多做 N 次 4K 整帧 CopyResource（33MB/次），模拟真实游戏
    //   render 侧占满 GPU、生产者编码/消费者抢渲染卡的场景。仅测负载影响，不改语义。
    ComPtr<ID3D12Resource> ld_src, ld_dst;
    bool ld_states = false;
    if (a.gpu_copies > 0) {
        ld_src = MakeTex(dev.Get(), a.w, a.h, DXGI_FORMAT_R10G10B10A2_UNORM,
                         D3D12_RESOURCE_FLAG_NONE);
        ld_dst = MakeTex(dev.Get(), a.w, a.h, DXGI_FORMAT_R10G10B10A2_UNORM,
                         D3D12_RESOURCE_FLAG_NONE);
        if (ld_src == nullptr || ld_dst == nullptr) {
            std::printf("[harness] gpu-load textures failed -> disabled\n");
            a.gpu_copies = 0;
        } else {
            std::printf("[harness] gpu-load: %d x %ux%u CopyResource / frame\n",
                        a.gpu_copies, a.w, a.h);
        }
    }


    // ★ 2026-12-19（复现台补强）：可选把数据集的 fNN_colour.raw（2077 真实画面，fmt10 FP16）
    //   逐帧循环注入后缓冲（转 R10G10B10A2），让 fr 颜色压缩遇到真实熵（复现点状色块等）。
    std::vector<std::vector<uint8_t>> ds_frames;
    uint32_t ds_pitch = 0u;
    ComPtr<ID3D12Resource> ds_up[4];
    // ★ 2026-12-19：数据集逐帧 MV / 深度（与 colour 同一帧号；原始布局 {w,h,fmt,pitch}，4B/px）
    std::vector<std::vector<uint8_t>> ds_mv_frames, ds_dp_frames;
    std::vector<mgpu::fg::xm::XmFrameShared> ds_meta_frames;   // ★ 逐帧元数据（frame.bin）
    std::vector<uint8_t> ds_meta_ok;
    uint32_t ds_mvd_pitch = 0u;
    ComPtr<ID3D12Resource> ds_mv_up[4], ds_dp_up[4];
    const bool ds_colour = (std::getenv("MGPU_HARNESS_DATASET_COLOUR") != nullptr &&
                            std::getenv("MGPU_HARNESS_DATASET_COLOUR")[0] == '1');
    // ---- 真实数据注入：E:\mgpu_dataset 的 fNN_depth.raw / fNN_mv.raw ----------------
    //   dump 头 16B = { u32 width, u32 height, u32 dxgi_format, u32 row_pitch }，
    //   之后是按 row_pitch 排列的像素。fr 编解码的三条分支（整块相同 / delta / raw）
    //   是**数据相关**的，所以必须喂真实内容（之前喂全零 ⇒ 永远走平凡分支）。
    if (!a.pattern_on) {
        auto load_raw = [](const std::string& path, std::vector<uint8_t>& px,
                           uint32_t* w, uint32_t* h, uint32_t* fmt,
                           uint32_t* pitch) -> bool {
            FILE* fp = std::fopen(path.c_str(), "rb");
            if (fp == nullptr) { return false; }
            uint32_t hdr[4] = { 0u, 0u, 0u, 0u };
            if (std::fread(hdr, sizeof(hdr), 1, fp) != 1) { std::fclose(fp); return false; }
            if (hdr[0] == 0u || hdr[1] == 0u || hdr[3] == 0u) { std::fclose(fp); return false; }
            const size_t bytes = static_cast<size_t>(hdr[3]) * hdr[1];
            px.resize(bytes);
            const size_t got = std::fread(px.data(), 1, bytes, fp);
            std::fclose(fp);
            if (got != bytes) { return false; }
            *w = hdr[0]; *h = hdr[1]; *fmt = hdr[2]; *pitch = hdr[3];
            return true;
        };
        auto upload_px = [&](ID3D12Resource* tex, const std::vector<uint8_t>& px,
                             uint32_t w, uint32_t h, uint32_t fmt, uint32_t pitch) -> bool {
            D3D12_HEAP_PROPERTIES hp{};
            hp.Type = D3D12_HEAP_TYPE_UPLOAD;
            hp.CreationNodeMask = 1;
            hp.VisibleNodeMask = 1;
            D3D12_RESOURCE_DESC bd{};
            bd.Dimension = D3D12_RESOURCE_DIMENSION_BUFFER;
            bd.Width = px.size(); bd.Height = 1; bd.DepthOrArraySize = 1; bd.MipLevels = 1;
            bd.Format = DXGI_FORMAT_UNKNOWN; bd.SampleDesc.Count = 1;
            bd.Layout = D3D12_TEXTURE_LAYOUT_ROW_MAJOR;
            ComPtr<ID3D12Resource> up;
            if (FAILED(dev->CreateCommittedResource(&hp, D3D12_HEAP_FLAG_NONE, &bd,
                                                    D3D12_RESOURCE_STATE_GENERIC_READ, nullptr,
                                                    IID_PPV_ARGS(&up)))) {
                return false;
            }
            void* p = nullptr;
            if (FAILED(up->Map(0, nullptr, &p))) { return false; }
            std::memcpy(p, px.data(), px.size());
            up->Unmap(0, nullptr);
            D3D12_TEXTURE_COPY_LOCATION dl{};
            dl.pResource = tex;
            dl.Type = D3D12_TEXTURE_COPY_TYPE_SUBRESOURCE_INDEX;
            dl.SubresourceIndex = 0;
            D3D12_TEXTURE_COPY_LOCATION sl{};
            sl.pResource = up.Get();
            sl.Type = D3D12_TEXTURE_COPY_TYPE_PLACED_FOOTPRINT;
            sl.PlacedFootprint.Offset = 0;
            sl.PlacedFootprint.Footprint.Format = static_cast<DXGI_FORMAT>(fmt);
            sl.PlacedFootprint.Footprint.Width = w;
            sl.PlacedFootprint.Footprint.Height = h;
            sl.PlacedFootprint.Footprint.Depth = 1;
            sl.PlacedFootprint.Footprint.RowPitch = pitch;
            list->CopyTextureRegion(&dl, 0, 0, 0, &sl, nullptr);
            // 上传缓冲必须活到 GPU 执行完：把它的生命周期挂到 flush 上
            struct Keep { ComPtr<ID3D12Resource> r; };
            static std::vector<ComPtr<ID3D12Resource>> keep;
            keep.push_back(up);
            return true;
        };

        const bool do_upload = (std::getenv("MGPU_HARNESS_NODATA") == nullptr) && !a.data.empty();
        if (do_upload) {
            std::vector<uint8_t> dpx, mpx;
            uint32_t dw = 0, dh = 0, dfmt = 0, dpitch = 0;
            uint32_t mw = 0, mh = 0, mfmt = 0, mpitch = 0;
            const std::string dpath = a.data + "\\f00_depth.raw";
            const std::string mpath = a.data + "\\f00_mv.raw";
            const bool okd = load_raw(dpath, dpx, &dw, &dh, &dfmt, &dpitch);
            const bool okm = load_raw(mpath, mpx, &mw, &mh, &mfmt, &mpitch);
            alloc->Reset();
            list->Reset(alloc.Get(), nullptr);
            auto bar = [&](ID3D12Resource* r) {
                D3D12_RESOURCE_BARRIER b{};
                b.Type = D3D12_RESOURCE_BARRIER_TYPE_TRANSITION;
                b.Transition.pResource = r;
                b.Transition.Subresource = D3D12_RESOURCE_BARRIER_ALL_SUBRESOURCES;
                b.Transition.StateBefore = D3D12_RESOURCE_STATE_COMMON;
                b.Transition.StateAfter = D3D12_RESOURCE_STATE_COPY_DEST;
                list->ResourceBarrier(1, &b);
            };
            bar(mv.Get()); bar(depth.Get());
            const bool u1 = okd && (dw == rw) && (dh == rh) &&
                            upload_px(depth.Get(), dpx, dw, dh, dfmt, dpitch);
            const bool u2 = okm && (mw == rw) && (mh == rh) &&
                            upload_px(mv.Get(), mpx, mw, mh, mfmt, mpitch);
            // ★ 2026-12-19：上传后回到 COMMON（后续每帧按 COMMON↔COPY_DEST 更新；stream 状态按 COMMON 声明）
            {
                auto bar_back = [&](ID3D12Resource* r) {
                    D3D12_RESOURCE_BARRIER b{};
                    b.Type = D3D12_RESOURCE_BARRIER_TYPE_TRANSITION;
                    b.Transition.pResource = r;
                    b.Transition.Subresource = D3D12_RESOURCE_BARRIER_ALL_SUBRESOURCES;
                    b.Transition.StateBefore = D3D12_RESOURCE_STATE_COPY_DEST;
                    b.Transition.StateAfter = D3D12_RESOURCE_STATE_COMMON;
                    list->ResourceBarrier(1, &b);
                };
                bar_back(mv.Get()); bar_back(depth.Get());
            }
            list->Close();
            { ID3D12CommandList* ls[1] = { list.Get() }; q->ExecuteCommandLists(1, ls); }
            flush(++fv);
            std::printf("[harness] dataset upload depth=%d(%ux%u fmt=%u) mv=%d(%ux%u fmt=%u)\n",
                        okd ? 1 : 0, dw, dh, dfmt, okm ? 1 : 0, mw, mh, mfmt);
            std::printf("[harness] upload ok depth=%d mv=%d\n", u1 ? 1 : 0, u2 ? 1 : 0);
            std::fflush(stdout);
            (void)u1; (void)u2;
        } else {
            std::printf("[harness] dataset upload skipped (nodata=%d data='%s')\n",
                        (std::getenv("MGPU_HARNESS_NODATA") != nullptr) ? 1 : 0,
                        a.data.c_str());
        }
        // ★ 2026-12-19：数据集 colour 循环注入（FP16 fmt10 -> R10G10B10A2），最多 64 帧
        if (ds_colour) {
            static float hlut[65536];
            for (int hv = 0; hv < 65536; ++hv) {
                const uint32_t sg = (static_cast<uint32_t>(hv) >> 15) & 1u;
                const uint32_t ex = (static_cast<uint32_t>(hv) >> 10) & 0x1Fu;
                const uint32_t mn = static_cast<uint32_t>(hv) & 0x3FFu;
                float v = 0.0f;
                if (ex == 0u) { v = (mn == 0u) ? 0.0f : std::ldexp(static_cast<float>(mn), -24); }
                else if (ex == 31u) { v = (mn != 0u) ? 0.0f : 65504.0f; }
                else { v = std::ldexp(static_cast<float>(mn + 1024u), static_cast<int>(ex) - 25); }
                hlut[hv] = sg ? -v : v;
            }
            const uint32_t opitch = (a.w * 4u + 255u) & ~255u;
            // ★ 2026-12-19：加载**全部**采集帧（不再限制 64 帧）；支持 f%06d / f%03d / f%02d 命名
            const size_t kMaxDsFrames = 512u;
            auto load_named = [&](const char* suffix, int idx, std::vector<uint8_t>& px,
                                  uint32_t* pw, uint32_t* ph, uint32_t* pfmt,
                                  uint32_t* ppitch) -> bool {
                static const char* kPats[3] = { "\\f%06d_%s", "\\f%03d_%s", "\\f%02d_%s" };
                char nm[64];
                for (int p = 0; p < 3; ++p) {
                    std::snprintf(nm, sizeof(nm), kPats[p], idx, suffix);
                    if (load_raw(a.data + nm, px, pw, ph, pfmt, ppitch)) { return true; }
                }
                return false;
            };
            for (int i = 0; i < 10000 && ds_frames.size() < kMaxDsFrames; ++i) {
                std::vector<uint8_t> raw; uint32_t w = 0, h = 0, fmt = 0, pitch = 0;
                if (!load_named("colour.raw", i, raw, &w, &h, &fmt, &pitch)) { continue; }
                if (w != a.w || h != a.h) { break; }
                std::vector<uint8_t> out(static_cast<size_t>(opitch) * a.h, 0u);
                if (fmt == 10u) {
                    for (uint32_t y = 0; y < a.h; ++y) {
                        const uint16_t* sp = reinterpret_cast<const uint16_t*>(raw.data() + static_cast<size_t>(y) * pitch);
                        uint32_t* dp = reinterpret_cast<uint32_t*>(out.data() + static_cast<size_t>(y) * opitch);
                        for (uint32_t x = 0; x < a.w; ++x) {
                            const float rf = hlut[sp[x * 4u + 0u]];
                            const float gf = hlut[sp[x * 4u + 1u]];
                            const float bf = hlut[sp[x * 4u + 2u]];
                            const float af = hlut[sp[x * 4u + 3u]];
                            const uint32_t rq = static_cast<uint32_t>(std::lround(std::fmin(std::fmax(rf, 0.0f), 1.0f) * 1023.0f));
                            const uint32_t gq = static_cast<uint32_t>(std::lround(std::fmin(std::fmax(gf, 0.0f), 1.0f) * 1023.0f));
                            const uint32_t bq = static_cast<uint32_t>(std::lround(std::fmin(std::fmax(bf, 0.0f), 1.0f) * 1023.0f));
                            const uint32_t aq = static_cast<uint32_t>(std::lround(std::fmin(std::fmax(af, 0.0f), 1.0f) * 3.0f));
                            dp[x] = (rq & 0x3FFu) | ((gq & 0x3FFu) << 10) | ((bq & 0x3FFu) << 20) | ((aq & 3u) << 30);
                        }
                    }
                } else {
                    for (uint32_t y = 0; y < a.h; ++y) {
                        std::memcpy(out.data() + static_cast<size_t>(y) * opitch,
                                    raw.data() + static_cast<size_t>(y) * pitch, a.w * 4u);
                    }
                }
                ds_frames.push_back(std::move(out));
                // 同帧号加载 MV / depth（存在才用；尺寸必须与 colour 一致）
                auto load_aux = [&](const char* suffix, std::vector<uint8_t>& outv) -> bool {
                    std::vector<uint8_t> raw2; uint32_t w2 = 0, h2 = 0, f2 = 0, p2 = 0;
                    if (!load_named(suffix, i, raw2, &w2, &h2, &f2, &p2)) { return false; }
                    if (w2 != a.w || h2 != a.h || p2 < a.w * 4u) { return false; }
                    outv.assign(static_cast<size_t>(opitch) * a.h, 0u);
                    for (uint32_t y = 0; y < a.h; ++y) {
                        std::memcpy(outv.data() + static_cast<size_t>(y) * opitch,
                                    raw2.data() + static_cast<size_t>(y) * p2, a.w * 4u);
                    }
                    return true;
                };
                std::vector<uint8_t> aux;
                if (load_aux("mv.raw", aux)) { ds_mv_frames.push_back(std::move(aux)); }
                else { ds_mv_frames.emplace_back(); }
                aux.clear();
                if (load_aux("depth.raw", aux)) { ds_dp_frames.push_back(std::move(aux)); }
                else { ds_dp_frames.emplace_back(); }
                // ★ 2026-12-19：逐帧元数据（frame.bin = XmFrameShared 原样；真实采集才会有）
                mgpu::fg::xm::XmFrameShared mfr{};
                bool mok = false;
                {
                    static const char* kMp[3] = { "\\f%06d_frame.bin", "\\f%03d_frame.bin", "\\f%02d_frame.bin" };
                    char nm3[64];
                    for (int p3 = 0; p3 < 3 && !mok; ++p3) {
                        std::snprintf(nm3, sizeof(nm3), kMp[p3], i);
                        FILE* fp3 = std::fopen((a.data + nm3).c_str(), "rb");
                        if (fp3 == nullptr) { continue; }
                        std::fseek(fp3, 0, SEEK_END);
                        const long n3 = std::ftell(fp3);
                        std::fseek(fp3, 0, SEEK_SET);
                        if (n3 >= 64) {
                            std::vector<uint8_t> mb(static_cast<size_t>(n3));
                            if (std::fread(mb.data(), 1, mb.size(), fp3) == mb.size()) {
                                const size_t cn = (mb.size() < sizeof(mfr)) ? mb.size() : sizeof(mfr);
                                std::memcpy(&mfr, mb.data(), cn);
                                mok = true;
                            }
                        }
                        std::fclose(fp3);
                    }
                }
                ds_meta_frames.push_back(mfr);
                ds_meta_ok.push_back(mok ? 1u : 0u);
            }
            ds_pitch = opitch;
            for (int i = 0; i < 4; ++i) {
                D3D12_HEAP_PROPERTIES hp{}; hp.Type = D3D12_HEAP_TYPE_UPLOAD;
                D3D12_RESOURCE_DESC bd{};
                bd.Dimension = D3D12_RESOURCE_DIMENSION_BUFFER;
                bd.Width = static_cast<UINT64>(ds_pitch) * a.h; bd.Height = 1;
                bd.DepthOrArraySize = 1; bd.MipLevels = 1; bd.Format = DXGI_FORMAT_UNKNOWN;
                bd.SampleDesc.Count = 1; bd.Layout = D3D12_TEXTURE_LAYOUT_ROW_MAJOR;
                (void)dev->CreateCommittedResource(&hp, D3D12_HEAP_FLAG_NONE, &bd,
                        D3D12_RESOURCE_STATE_GENERIC_READ, nullptr, IID_PPV_ARGS(&ds_up[i]));
            }
            // MV/depth 的逐帧上传缓冲（与 colour 同 pitch/size）
            size_t mv_n = 0, dp_n = 0;
            for (size_t k = 0; k < ds_mv_frames.size(); ++k) { if (!ds_mv_frames[k].empty()) { ++mv_n; } }
            for (size_t k = 0; k < ds_dp_frames.size(); ++k) { if (!ds_dp_frames[k].empty()) { ++dp_n; } }
            if (mv_n > 0 || dp_n > 0) {
                ds_mvd_pitch = opitch;
                for (int i = 0; i < 4; ++i) {
                    D3D12_HEAP_PROPERTIES hp{}; hp.Type = D3D12_HEAP_TYPE_UPLOAD;
                    D3D12_RESOURCE_DESC bd{};
                    bd.Dimension = D3D12_RESOURCE_DIMENSION_BUFFER;
                    bd.Width = static_cast<UINT64>(ds_mvd_pitch) * a.h; bd.Height = 1;
                    bd.DepthOrArraySize = 1; bd.MipLevels = 1; bd.Format = DXGI_FORMAT_UNKNOWN;
                    bd.SampleDesc.Count = 1; bd.Layout = D3D12_TEXTURE_LAYOUT_ROW_MAJOR;
                    if (mv_n > 0) {
                        (void)dev->CreateCommittedResource(&hp, D3D12_HEAP_FLAG_NONE, &bd,
                                D3D12_RESOURCE_STATE_GENERIC_READ, nullptr, IID_PPV_ARGS(&ds_mv_up[i]));
                    }
                    if (dp_n > 0) {
                        (void)dev->CreateCommittedResource(&hp, D3D12_HEAP_FLAG_NONE, &bd,
                                D3D12_RESOURCE_STATE_GENERIC_READ, nullptr, IID_PPV_ARGS(&ds_dp_up[i]));
                    }
                }
                std::printf("[harness] dataset mv/depth: mv=%zu dp=%zu frames (%ux%u R16G16F/R32F pitch=%u, looped)\n",
                            mv_n, dp_n, a.w, a.h, ds_mvd_pitch);
            }
            {
                size_t meta_n = 0;
                for (size_t k = 0; k < ds_meta_ok.size(); ++k) { if (ds_meta_ok[k] != 0u) { ++meta_n; } }
                if (meta_n > 0u) {
                    std::printf("[harness] dataset frame meta: %zu/%zu frames (camera/view_to_clip/jitter/mv_scale/flags)\n",
                                meta_n, ds_meta_ok.size());
                }
            }
            std::printf("[harness] dataset colour: frames=%zu (%ux%u R10 pitch=%u, looped)\n",
                        ds_frames.size(), a.w, a.h, ds_pitch);
            std::fflush(stdout);
        }
    }

    if (api->start(&g_fgapi) != 0) { std::printf("[harness] producer.start 失败\n"); return 5; }
    std::printf("[harness] producer.start ok (sink=%p)\n", reinterpret_cast<void*>(g_sink));
    if (g_sink == nullptr) { std::printf("[harness] warn: no subscribe\n"); }
    if (api->set_game_fg != nullptr) { api->set_game_fg(1); std::printf("[harness] set_game_fg(1)\n"); }

    const ULONGLONG t0 = GetTickCount64();
    int sent = 0;
    // 变帧率调度状态（--hz-script / --hz-jitter）
    double sched_ms = 0.0;            // 计划累计时间（下一帧的截止时刻）
    size_t hz_seg_i = 0u;
    uint32_t rng = (a.seed != 0u) ? a.seed : 1u;
    auto rnd01 = [&rng]() -> double {
        rng ^= rng << 13; rng ^= rng >> 17; rng ^= rng << 5;
        return static_cast<double>(rng & 0xFFFFFFu) / 16777216.0;
    };
    LARGE_INTEGER qpf{};
    QueryPerformanceFrequency(&qpf);
    auto qpc_ms = [&qpf]() -> double {
        LARGE_INTEGER c{};
        QueryPerformanceCounter(&c);
        return (qpf.QuadPart > 0)
            ? (1000.0 * static_cast<double>(c.QuadPart) / static_cast<double>(qpf.QuadPart))
            : 0.0;
    };
    double prev_present_ms = 0.0;
    auto hz_at = [&](double t_ms) -> double {
        if (hz_segs.empty()) { return a.hz; }
        double t = std::fmod(t_ms, hz_total_ms);
        if (t < 0.0) { t += hz_total_ms; }
        double acc = 0.0;
        for (size_t i = 0; i < hz_segs.size(); ++i) {
            if (t < acc + hz_segs[i].ms) { return hz_segs[i].hz; }
            acc += hz_segs[i].ms;
        }
        return hz_segs.back().hz;
    };
    for (int f = 0; f < a.frames && g_sink != nullptr; ++f) {
        alloc->Reset();
        if (FAILED(list->Reset(alloc.Get(), nullptr))) { break; }

        // 渲染卡重负载：整帧 CopyResource × N（模拟游戏 render 占 GPU）
        if (a.gpu_copies > 0 && ld_src != nullptr && ld_dst != nullptr) {
            if (!ld_states) {
                ld_states = true;
                D3D12_RESOURCE_BARRIER bs[2]{};
                bs[0].Type = D3D12_RESOURCE_BARRIER_TYPE_TRANSITION;
                bs[0].Transition.pResource = ld_src.Get();
                bs[0].Transition.Subresource = D3D12_RESOURCE_BARRIER_ALL_SUBRESOURCES;
                bs[0].Transition.StateBefore = D3D12_RESOURCE_STATE_COMMON;
                bs[0].Transition.StateAfter  = D3D12_RESOURCE_STATE_COPY_SOURCE;
                bs[1].Type = D3D12_RESOURCE_BARRIER_TYPE_TRANSITION;
                bs[1].Transition.pResource = ld_dst.Get();
                bs[1].Transition.Subresource = D3D12_RESOURCE_BARRIER_ALL_SUBRESOURCES;
                bs[1].Transition.StateBefore = D3D12_RESOURCE_STATE_COMMON;
                bs[1].Transition.StateAfter  = D3D12_RESOURCE_STATE_COPY_DEST;
                list->ResourceBarrier(2, bs);
            }
            for (int ci = 0; ci < a.gpu_copies; ++ci) {
                list->CopyResource(ld_dst.Get(), ld_src.Get());
            }
        }

        // 后缓冲：PRESENT -> RENDER_TARGET，清成一个随帧变化的颜色（WGC 能看出"新帧"）
        const UINT bi = sc3->GetCurrentBackBufferIndex() & 3u;
        ID3D12Resource* bb = bb_res[bi].Get();
        auto tr = [&](ID3D12Resource* r, D3D12_RESOURCE_STATES a_, D3D12_RESOURCE_STATES b_) {
            D3D12_RESOURCE_BARRIER b{};
            b.Type = D3D12_RESOURCE_BARRIER_TYPE_TRANSITION;
            b.Transition.pResource = r;
            b.Transition.Subresource = D3D12_RESOURCE_BARRIER_ALL_SUBRESOURCES;
            b.Transition.StateBefore = a_;
            b.Transition.StateAfter = b_;
            list->ResourceBarrier(1, &b);
        };
        D3D12_CPU_DESCRIPTOR_HANDLE cd = rtv_heap->GetCPUDescriptorHandleForHeapStart();
        cd.ptr += static_cast<SIZE_T>(bi) * rtv_inc;
        const FLOAT col[4] = { (f & 63) / 63.0f, ((f >> 2) & 63) / 63.0f, 0.25f, 1.0f };
        if (!ds_frames.empty() && ds_up[f & 3] != nullptr) {
            // ★ 2026-12-19：数据集真实 colour（2077 帧，循环）→ 后缓冲（R10）
            const std::vector<uint8_t>& dfr = ds_frames[static_cast<size_t>(f) % ds_frames.size()];
            const int ur = f & 3;
            void* up = nullptr;
            if (SUCCEEDED(ds_up[ur]->Map(0, nullptr, &up)) && up != nullptr) {
                std::memcpy(up, dfr.data(), dfr.size());
                ds_up[ur]->Unmap(0, nullptr);
            }
            tr(bb, D3D12_RESOURCE_STATE_PRESENT, D3D12_RESOURCE_STATE_COPY_DEST);
            D3D12_TEXTURE_COPY_LOCATION dl{};
            dl.pResource = bb; dl.Type = D3D12_TEXTURE_COPY_TYPE_SUBRESOURCE_INDEX; dl.SubresourceIndex = 0;
            D3D12_TEXTURE_COPY_LOCATION sl{};
            sl.pResource = ds_up[ur].Get(); sl.Type = D3D12_TEXTURE_COPY_TYPE_PLACED_FOOTPRINT;
            sl.PlacedFootprint.Footprint.Format = DXGI_FORMAT_R10G10B10A2_UNORM;
            sl.PlacedFootprint.Footprint.Width = a.w;
            sl.PlacedFootprint.Footprint.Height = a.h;
            sl.PlacedFootprint.Footprint.Depth = 1;
            sl.PlacedFootprint.Footprint.RowPitch = ds_pitch;
            list->CopyTextureRegion(&dl, 0, 0, 0, &sl, nullptr);
            tr(bb, D3D12_RESOURCE_STATE_COPY_DEST, D3D12_RESOURCE_STATE_RENDER_TARGET);
        } else {
            tr(bb, D3D12_RESOURCE_STATE_PRESENT, D3D12_RESOURCE_STATE_RENDER_TARGET);
            list->ClearRenderTargetView(cd, col, 0, nullptr);
        }
        // ★ 2026-12-19：数据集逐帧 MV/depth（与 colour 同一帧号循环；真机 MV 语义）
        if (!ds_mv_frames.empty() || !ds_dp_frames.empty()) {
            const int ur = f & 3;
            auto up_aux = [&](ID3D12Resource* tex, const ComPtr<ID3D12Resource>& upb,
                              const std::vector<std::vector<uint8_t>>& frs,
                              DXGI_FORMAT fmt) {
                if (upb == nullptr || frs.empty()) { return; }
                const std::vector<uint8_t>& src = frs[static_cast<size_t>(f) % frs.size()];
                if (src.empty()) { return; }
                void* up = nullptr;
                if (SUCCEEDED(upb->Map(0, nullptr, &up)) && up != nullptr) {
                    std::memcpy(up, src.data(), src.size());
                    upb->Unmap(0, nullptr);
                }
                tr(tex, D3D12_RESOURCE_STATE_COMMON, D3D12_RESOURCE_STATE_COPY_DEST);
                D3D12_TEXTURE_COPY_LOCATION dl{};
                dl.pResource = tex;
                dl.Type = D3D12_TEXTURE_COPY_TYPE_SUBRESOURCE_INDEX;
                dl.SubresourceIndex = 0;
                D3D12_TEXTURE_COPY_LOCATION sl{};
                sl.pResource = upb.Get();
                sl.Type = D3D12_TEXTURE_COPY_TYPE_PLACED_FOOTPRINT;
                sl.PlacedFootprint.Footprint.Format = fmt;
                sl.PlacedFootprint.Footprint.Width = a.w;
                sl.PlacedFootprint.Footprint.Height = a.h;
                sl.PlacedFootprint.Footprint.Depth = 1;
                sl.PlacedFootprint.Footprint.RowPitch = ds_mvd_pitch;
                list->CopyTextureRegion(&dl, 0, 0, 0, &sl, nullptr);
                tr(tex, D3D12_RESOURCE_STATE_COPY_DEST, D3D12_RESOURCE_STATE_COMMON);
            };
            up_aux(mv.Get(), ds_mv_up[ur], ds_mv_frames, DXGI_FORMAT_R16G16_FLOAT);
            up_aux(depth.Get(), ds_dp_up[ur], ds_dp_frames, DXGI_FORMAT_R32_FLOAT);
        }
        if (a.pattern_on) {
            PatCB* pcb = &pat_cb_ptr[static_cast<unsigned>(f) & 7u];
            pcb->W = static_cast<float>(a.w);
            pcb->H = static_cast<float>(a.h);
            pcb->fid = static_cast<float>(f);
            pcb->pad = 0.0f;
            pcb->panPx = static_cast<float>(a.pan_px);
            pcb->pad2 = pcb->pad3 = pcb->pad4 = 0.0f;
            list->OMSetRenderTargets(1, &cd, FALSE, nullptr);
            D3D12_VIEWPORT vp{ 0.0f, 0.0f, static_cast<float>(a.w), static_cast<float>(a.h), 0.0f, 1.0f };
            D3D12_RECT sciss{ 0, 0, static_cast<LONG>(a.w), static_cast<LONG>(a.h) };
            list->RSSetViewports(1, &vp);
            list->RSSetScissorRects(1, &sciss);
            list->SetGraphicsRootSignature(pat_rs.Get());
            list->SetPipelineState(pat_pso.Get());
            list->SetGraphicsRoot32BitConstants(0, 8, pcb, 0);
            list->IASetPrimitiveTopology(D3D_PRIMITIVE_TOPOLOGY_TRIANGLELIST);
            list->DrawInstanced(3, 1, 0, 0);
        }
        if (a.pattern_on) {
            D3D12_RESOURCE_BARRIER ub[2]{};
            for (int i = 0; i < 2; ++i) {
                ub[i].Type = D3D12_RESOURCE_BARRIER_TYPE_TRANSITION;
                ub[i].Transition.Subresource = D3D12_RESOURCE_BARRIER_ALL_SUBRESOURCES;
                ub[i].Transition.StateBefore = D3D12_RESOURCE_STATE_COMMON;
                ub[i].Transition.StateAfter = D3D12_RESOURCE_STATE_UNORDERED_ACCESS;
            }
            ub[0].Transition.pResource = mv.Get();
            ub[1].Transition.pResource = depth.Get();
            list->ResourceBarrier(2, ub);
            ID3D12DescriptorHeap* heaps[1] = { uav_heap.Get() };
            list->SetDescriptorHeaps(1, heaps);
            float mvx = -static_cast<float>(a.pan_px) / static_cast<float>(rw);
            float mvsc_x = static_cast<float>(rw);
            float mvsc_y = static_cast<float>(rh);
            switch (a.mv_mode) {
                case 1: mvsc_x = 1.0f; mvsc_y = 1.0f; break;
                case 2: mvx = -static_cast<float>(a.pan_px); mvsc_x = 1.0f; mvsc_y = 1.0f; break;
                case 3: mvx = -static_cast<float>(a.pan_px); break;
                case 4: mvx = static_cast<float>(a.pan_px) / static_cast<float>(rw); break;
                case 5: mvx = static_cast<float>(a.pan_px); mvsc_x = 1.0f; mvsc_y = 1.0f; break;
                case 6: mvx = static_cast<float>(a.pan_px); break;
                default: break;
            }
            const float mkc[8] = {
                static_cast<float>(rw), static_cast<float>(rh),
                mvx, 0.0f, 0.5f, 0.0f, 0.0f, 0.0f };
            list->SetComputeRootSignature(mot_rs.Get());
            list->SetPipelineState(mot_pso.Get());
            list->SetComputeRoot32BitConstants(0, 8, mkc, 0);
            list->SetComputeRootDescriptorTable(1, uav_gpu);
            list->Dispatch((rw + 7u) / 8u, (rh + 7u) / 8u, 1u);
            for (int i = 0; i < 2; ++i) {
                ub[i].Transition.StateBefore = D3D12_RESOURCE_STATE_UNORDERED_ACCESS;
                ub[i].Transition.StateAfter = D3D12_RESOURCE_STATE_COMMON;
            }
            list->ResourceBarrier(2, ub);
        }
        if (api->frame_begin != nullptr) { api->frame_begin(q.Get()); }
        MgpuFgFrame fr{};
        fr.size = sizeof(MgpuFgFrame);
        fr.version = 2u;
        fr.seq = static_cast<uint64_t>(f) + 1ull;
        fr.present_id = fr.seq;
        fr.frame_qpc_ms = static_cast<uint64_t>(GetTickCount64());
        fr.cmd_list = list.Get();
        fr.device = dev.Get();
        fr.render_w = rw; fr.render_h = rh;
        fr.output_w = a.w; fr.output_h = a.h;
        fr.declared_frames = 3u;    // k = 4
        fr.mode = 1u;
        fr.flags = MGPU_FG_FRAME_MV_ACTIVE | MGPU_FG_FRAME_CMD_OPEN;
        fr.mv_scale_x = 1.0f; fr.mv_scale_y = 1.0f;
        if (a.pattern_on) {
            switch (a.mv_mode) {
                case 1: case 2: case 5: fr.mv_scale_x = 1.0f; fr.mv_scale_y = 1.0f; break;
                default: fr.mv_scale_x = static_cast<float>(rw); fr.mv_scale_y = static_cast<float>(rh); break;
            }
        } else if (!ds_mv_frames.empty() && !ds_mv_frames[static_cast<size_t>(f) % ds_mv_frames.size()].empty()) {
            // ★ 2026-12-19：真实数据集 MV（归一化 1=整幅宽高）→ 与真机 DLSS-G sl::Constants 一致（W,H）
            fr.mv_scale_x = static_cast<float>(rw);
            fr.mv_scale_y = static_cast<float>(rh);
        }
        fr.camera_near = 0.1f; fr.camera_far = 10000.0f; fr.camera_fov_y = 1.0f; fr.aspect = 1.78f;
        // ★ 2026-12-19：数据集若带逐帧元数据（frame.bin），原样重放 → 与真机完全一致的
        //   相机/投影视锥/抖动/mv_scale/色彩语义标志（否则走 own_presenter 兜底投影）。
        if (!ds_meta_frames.empty() && !ds_meta_ok.empty()) {
            const size_t mfi = static_cast<size_t>(f) % ds_meta_frames.size();
            if (ds_meta_ok[mfi] != 0u) {
                const mgpu::fg::xm::XmFrameShared& mf = ds_meta_frames[mfi];
                const uint32_t xf = mf.flags;
                if (xf & mgpu::fg::xm::kFrameDepthInverted) { fr.flags |= MGPU_FG_FRAME_DEPTH_INVERTED; }
                if (xf & mgpu::fg::xm::kFrameMvJittered)    { fr.flags |= MGPU_FG_FRAME_MV_JITTERED; }
                if (xf & mgpu::fg::xm::kFrameHiResMv)       { fr.flags |= MGPU_FG_FRAME_HI_RES_MV; }
                if (xf & mgpu::fg::xm::kFrameHasCamera)     { fr.flags |= MGPU_FG_FRAME_HAS_CAMERA; }
                if (xf & mgpu::fg::xm::kFrameHasMatrix)     { fr.flags |= MGPU_FG_FRAME_HAS_MATRIX; }
                if (xf & mgpu::fg::xm::kFrameResetHistory)  { fr.flags |= MGPU_FG_FRAME_RESET_HISTORY; }
                if (xf & mgpu::fg::xm::kFrameMvInvertX)     { fr.flags |= MGPU_FG_FRAME_MV_INVERT_X; }
                if (xf & mgpu::fg::xm::kFrameMvInvertY)     { fr.flags |= MGPU_FG_FRAME_MV_INVERT_Y; }
                std::memcpy(fr.view_to_clip, mf.view_to_clip, sizeof(fr.view_to_clip));
                std::memcpy(fr.clip_to_prev_clip, mf.clip_to_prev_clip, sizeof(fr.clip_to_prev_clip));
                std::memcpy(fr.prev_clip_to_clip, mf.prev_clip_to_clip, sizeof(fr.prev_clip_to_clip));
                fr.camera_near = mf.near_plane;
                fr.camera_far = mf.far_plane;
                fr.camera_fov_y = mf.vfov_rad;
                fr.aspect = (fr.render_h != 0u) ? (static_cast<float>(fr.render_w) / static_cast<float>(fr.render_h)) : 1.0f;
                for (int k = 0; k < 3; ++k) {
                    fr.camera_right[k] = mf.camera_right[k];
                    fr.camera_up[k] = mf.camera_up[k];
                    fr.camera_forward[k] = mf.camera_fwd[k];
                    fr.camera_pos[k] = mf.camera_pos[k];
                }
                fr.jitter_x = mf.jitter_x; fr.jitter_y = mf.jitter_y;
                if (mf.mv_scale_x > 0.0f) { fr.mv_scale_x = mf.mv_scale_x; }
                if (mf.mv_scale_y > 0.0f) { fr.mv_scale_y = mf.mv_scale_y; }
                fr.mv_invalid_value = mf.mv_invalid_value;
            }
        }

        auto set = [&](int id, ID3D12Resource* r, DXGI_FORMAT fmt, uint32_t w, uint32_t h,
                       D3D12_RESOURCE_STATES st) {
            auto& s = fr.stream[id];
            s.resource = r;
            s.state = static_cast<uint32_t>(st);
            s.validity = 1u;          // MgpuFgValidity::valid
            s.width = w; s.height = h;
            s.format = static_cast<uint32_t>(fmt);
        };
        set(MGPU_FG_STREAM_BACKBUFFER, bb, DXGI_FORMAT_R10G10B10A2_UNORM, a.w, a.h,
            D3D12_RESOURCE_STATE_RENDER_TARGET);
        set(MGPU_FG_STREAM_OUTPUT_REAL, bb, DXGI_FORMAT_R10G10B10A2_UNORM, a.w, a.h,
            D3D12_RESOURCE_STATE_RENDER_TARGET);
        set(MGPU_FG_STREAM_MV, mv.Get(), DXGI_FORMAT_R16G16_FLOAT, rw, rh,
            D3D12_RESOURCE_STATE_COMMON);
        set(MGPU_FG_STREAM_DEPTH, depth.Get(), DXGI_FORMAT_R32_FLOAT, rw, rh,
            D3D12_RESOURCE_STATE_COMMON);

        // ★ 2026-12-19：HARNESS_MENU=1 模拟游戏菜单（FG off：不调用 Evaluate/record，
        //   只保留 game Present → 生产端应走 stream present hook 的 colour-only publication）。
        static const bool s_menu_mode = [] {
            const char* e = std::getenv("HARNESS_MENU");
            return e != nullptr && e[0] == '1';
        }();
        if (s_menu_mode) {
            static bool s_told_menu = false;
            if (!s_told_menu) {
                s_told_menu = true;
                if (api->set_game_fg != nullptr) { api->set_game_fg(0); }
                std::printf("[harness] menu mode: no record, set_game_fg(0)\n");
            }
        } else {
            g_sink(&fr, g_sink_user);
        }
        tr(bb, D3D12_RESOURCE_STATE_RENDER_TARGET, D3D12_RESOURCE_STATE_PRESENT);
        list->Close();
        {
            // ★★ 2026-12-13（**复现台"harness 停止送帧"定位**）：把 Execute / Present 的
            //   阻塞时间打出来。被 GPU 队列堵住时这里会直接点名是哪一段。
            LARGE_INTEGER e0{}, e1{}, pf{}; QueryPerformanceFrequency(&pf);
            QueryPerformanceCounter(&e0);
            ID3D12CommandList* ls[1] = { list.Get() };
            q->ExecuteCommandLists(1, ls);
            QueryPerformanceCounter(&e1);
            const double ems = (pf.QuadPart > 0)
                ? static_cast<double>(e1.QuadPart - e0.QuadPart) * 1000.0 /
                  static_cast<double>(pf.QuadPart) : 0.0;
            if (ems > 20.0 && (sent % 5) == 0) {
                std::printf("[harness] Execute blocked %.1fms (sent=%d)\n", ems, sent);
                std::fflush(stdout);
            }
        }
        flush(++fv);
        // ★ 2026-12-15：模拟游戏 render 时长 —— 在 producer present 之前 pad 到 work 目标，
        //   这样 producer 看到的 work_p50≈目标（与 2077 的 13~34ms 一致），限帧器的 wait
        //   回落到 ~0；否则 harness 的 work 恒 ~3ms，自动 k 的 k_from_measure/w 判据失真。
        if ((a.work_frac > 0.0 || a.work_ms > 0.0) && prev_present_ms > 0.0) {
            double wt_ms = a.work_ms;
            if (a.work_frac > 0.0) {
                const double h = hz_at(sched_ms);
                if (h > 0.0) { wt_ms = a.work_frac * 1000.0 / h; }
            }
            if (wt_ms > 0.5) {
                const double el  = qpc_ms() - prev_present_ms;
                const double pad = wt_ms - el;
                if (pad > 0.5) { Sleep(static_cast<DWORD>(pad)); }
            }
        }
        // ★ 与真实 fakerFG 的 DXGI Present 钩子同序：present_marker(stream 颜色钩子) → present(api_present)
        if (api->present_marker != nullptr) { api->present_marker(q.Get(), sc.Get()); }
        if (api->present != nullptr) { api->present(q.Get()); }
        prev_present_ms = qpc_ms();
        // ★★ 2026-12-13（**复现台"harness 先死"的根因**）：
        //   `Present(1,0)` 在窗口被覆盖层遮挡时会被 DWM 阻塞（它拿不到合成机会），
        //   一会儿就把这个工具的帧循环卡死 —— 表现是 `[harness] sent ...` 停在某个
        //   t=xx 秒不再前进，随后消费者报 `game window gone -> exit`，整场"冻结"。
        //   ⇒ 改成 `Present(0,0)`（绝不阻塞，立刻返回）+ 下面已有的 hz 自限速
        //     （默认 60fps，`--hz` 可调），窗口内容照样更新，WGC 照样能抓。
        //   仅当源窗口"完全不可见"时 WGC 才会停帧 —— 那是布局问题（见
        //   MGPU_HOST_WIN_X/Y/W/H），与本工具无关。
        static const UINT s_sync = [] {
            const char* e = std::getenv("HARNESS_PRESENT_SYNC");
            return (e != nullptr) ? static_cast<UINT>(std::atoi(e)) : 0u;
        }();
        LARGE_INTEGER p0{}, p1{}, pf2{}; QueryPerformanceFrequency(&pf2);
        QueryPerformanceCounter(&p0);
        const HRESULT hpr = sc->Present(s_sync, 0);
        QueryPerformanceCounter(&p1);
        {
            const double pms = (pf2.QuadPart > 0)
                ? static_cast<double>(p1.QuadPart - p0.QuadPart) * 1000.0 /
                  static_cast<double>(pf2.QuadPart) : 0.0;
            if (pms > 20.0 && (sent % 5) == 0) {
                std::printf("[harness] Present blocked %.1fms (sent=%d)\n", pms, sent);
                std::fflush(stdout);
            }
        }
        if (FAILED(hpr) && (sent % 30) == 0) {
            std::printf("[harness] Present hr=0x%08lX (sent=%d)\n",
                        static_cast<unsigned long>(hpr), sent);
            std::fflush(stdout);
        }
        { MSG m{}; while (PeekMessageW(&m, nullptr, 0, 0, PM_REMOVE)) { TranslateMessage(&m); DispatchMessageW(&m); } }
        ++sent;
        if (sent <= 4 || (sent % 30) == 0) { drain("f"); }

        if (!hz_segs.empty() || a.hz > 0.0) {
            double hz_cur = a.hz;
            if (!hz_segs.empty()) {
                // 按计划时间轴定位当前段（循环）
                double t = std::fmod(sched_ms, hz_total_ms);
                if (t < 0.0) { t += hz_total_ms; }
                double acc = 0.0;
                size_t idx = hz_segs.size() - 1u;
                for (size_t i = 0; i < hz_segs.size(); ++i) {
                    if (t < acc + hz_segs[i].ms) { idx = i; break; }
                    acc += hz_segs[i].ms;
                }
                if (idx != hz_seg_i) {
                    hz_seg_i = idx;
                    std::printf("[harness] hz -> %.2f (t=%.1fs)\n",
                                hz_segs[idx].hz, sched_ms / 1000.0);
                    std::fflush(stdout);
                }
                hz_cur = hz_segs[idx].hz;
            }
            if (hz_cur > 0.0) {
                double per = 1000.0 / hz_cur;
                if (a.hz_jitter > 0.0) {
                    per *= (1.0 + a.hz_jitter * (2.0 * rnd01() - 1.0));
                }
                sched_ms += per;
                const ULONGLONG due = t0 + static_cast<ULONGLONG>(
                    sched_ms < 0.0 ? 0.0 : sched_ms);
                const ULONGLONG now = GetTickCount64();
                if (due > now) {
                    Sleep(static_cast<DWORD>(due - now));
                } else if (now > due + 200ull) {
                    sched_ms = static_cast<double>(now - t0);   // 落后 >200ms 重锚，不补帧
                }
            }
        }
        if ((sent % 60) == 0) {
            std::printf("[harness] sent %d  t=%.1fs\n", sent, (GetTickCount64() - t0) / 1000.0);
            std::fflush(stdout);
        }
    }
    std::printf("[harness] 完成：发布 %d 帧\n", sent);
    drain("end");
    if (api->shutdown != nullptr) { api->shutdown(); }
    (void)timeEndPeriod(1);
    return 0;
}
