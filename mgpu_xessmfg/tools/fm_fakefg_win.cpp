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
#include <d3d12.h>
#include <dxgi1_6.h>
#include <wrl/client.h>

#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <string>
#include <vector>

#include "mgpu_producer_api.h"   // MgpuProducerApi / MgpuProducerGetApi
#include "mgpu_fg_api.h"              // MgpuFgApi / MgpuFgFrame / MgpuFgResource

using Microsoft::WRL::ComPtr;

namespace {

struct Args {
    int      frames = 300;
    uint32_t w = 3840, h = 2160;
    std::string dll = "xess_mfg_producer.dll";
    std::string data = "E:/mgpu_dataset/20261121_155534_full/seg-full";
    double hz = 60.0;   // 实时节流：0 = 不限速
};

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
int main(int argc, char** argv) {
    // 必须 DPI-aware：否则窗口客户区被系统放大 1.25x，消费端会按 4800x2700 去配几何
    if (auto* p = reinterpret_cast<BOOL(WINAPI*)(void*)>(
            GetProcAddress(GetModuleHandleW(L"user32.dll"), "SetProcessDpiAwarenessContext"))) {
        (void)p(reinterpret_cast<void*>(-4));   // PER_MONITOR_AWARE_V2
    } else { SetProcessDPIAware(); }
    Args a;
    for (int i = 1; i < argc; ++i) {
        const std::string s = argv[i];
        auto nxt = [&]() -> std::string { return (i + 1 < argc) ? std::string(argv[++i]) : std::string(); };
        if (s == "--frames")   { a.frames = std::atoi(nxt().c_str()); }
        else if (s == "--w")   { a.w = static_cast<uint32_t>(std::atoi(nxt().c_str())); }
        else if (s == "--h")   { a.h = static_cast<uint32_t>(std::atoi(nxt().c_str())); }
        else if (s == "--dll") { a.dll = nxt(); }
        else if (s == "--data") { a.data = nxt(); }
        else if (s == "--nodata") { a.data.clear(); }
        else if (s == "--hz")  { a.hz = std::atof(nxt().c_str()); }
    }
    if (a.frames < 1) { a.frames = 1; }
    std::printf("[harness] dll=%s %ux%u frames=%d\n", a.dll.c_str(), a.w, a.h, a.frames);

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

    // ---- ★ B：可选 HUDLESS 流（MGPU_HARNESS_HUDLESS=1）-------------------------
    //   patch 模式（MGPU_H_MODE=0）需要 HUDless 与 backbuffer 做差得到 UI 支撑掩码。
    //   这里造一个简单的支撑场景：hudless = 纯色（与 bb 底色相同），
    //   bb 额外贴一块 1200×800 的实心 UI 区域 → patch 支撑约 12% 面积、其余 sparse 跳过。
    const bool want_hud = [] {
        const char* e = std::getenv("MGPU_HARNESS_HUDLESS");
        return e != nullptr && e[0] == '1';
    }();
    ComPtr<ID3D12Resource> hud_res[4], blk_up;
    UINT blkW = 1200u, blkH = 800u, blkPitch = 0u;
    if (want_hud) {
        D3D12_HEAP_PROPERTIES hp{};
        hp.Type = D3D12_HEAP_TYPE_DEFAULT;
        D3D12_RESOURCE_DESC td{};
        td.Dimension = D3D12_RESOURCE_DIMENSION_TEXTURE2D;
        td.Width = a.w; td.Height = a.h;
        td.DepthOrArraySize = 1; td.MipLevels = 1;
        td.Format = DXGI_FORMAT_R10G10B10A2_UNORM;
        td.SampleDesc.Count = 1;
        td.Layout = D3D12_TEXTURE_LAYOUT_UNKNOWN;
        td.Flags = D3D12_RESOURCE_FLAG_ALLOW_RENDER_TARGET;
        for (UINT hi = 0; hi < 4; ++hi) {
            if (FAILED(dev->CreateCommittedResource(&hp, D3D12_HEAP_FLAG_NONE, &td,
                    D3D12_RESOURCE_STATE_RENDER_TARGET, nullptr, IID_PPV_ARGS(&hud_res[hi])))) {
                std::printf("[harness] hudless texture failed\n");
                return 4;
            }
            D3D12_CPU_DESCRIPTOR_HANDLE hd = rtv_heap->GetCPUDescriptorHandleForHeapStart();
            hd.ptr += static_cast<SIZE_T>(4 + hi) * rtv_inc;
            dev->CreateRenderTargetView(hud_res[hi].Get(), nullptr, hd);
        }
        blkPitch = (blkW * 4u + 255u) & ~255u;
        D3D12_HEAP_PROPERTIES up{}; up.Type = D3D12_HEAP_TYPE_UPLOAD;
        D3D12_RESOURCE_DESC bd{};
        bd.Dimension = D3D12_RESOURCE_DIMENSION_BUFFER;
        bd.Width = static_cast<UINT64>(blkPitch) * blkH;
        bd.Height = 1; bd.DepthOrArraySize = 1; bd.MipLevels = 1;
        bd.Format = DXGI_FORMAT_UNKNOWN; bd.SampleDesc.Count = 1;
        bd.Layout = D3D12_TEXTURE_LAYOUT_ROW_MAJOR;
        if (FAILED(dev->CreateCommittedResource(&up, D3D12_HEAP_FLAG_NONE, &bd,
                D3D12_RESOURCE_STATE_GENERIC_READ, nullptr, IID_PPV_ARGS(&blk_up)))) {
            std::printf("[harness] hudless upload failed\n");
            return 4;
        }
        void* p = nullptr;
        if (SUCCEEDED(blk_up->Map(0, nullptr, &p)) && p != nullptr) {
            const uint32_t word = 1023u | (64u << 10) | (64u << 20) | (3u << 30);
            for (UINT y = 0; y < blkH; ++y) {
                uint32_t* row = reinterpret_cast<uint32_t*>(
                    static_cast<uint8_t*>(p) + static_cast<size_t>(blkPitch) * y);
                for (UINT x = 0; x < blkW; ++x) { row[x] = word; }
            }
            blk_up->Unmap(0, nullptr);
        }
        std::printf("[harness] HUDLESS stream ON (%ux%u, UI block %ux%u@240,240)\n", a.w, a.h, blkW, blkH);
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


    // ---- 真实数据注入：E:\mgpu_dataset 的 fNN_depth.raw / fNN_mv.raw ----------------
    //   dump 头 16B = { u32 width, u32 height, u32 dxgi_format, u32 row_pitch }，
    //   之后是按 row_pitch 排列的像素。fr 编解码的三条分支（整块相同 / delta / raw）
    //   是**数据相关**的，所以必须喂真实内容（之前喂全零 ⇒ 永远走平凡分支）。
    {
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
    }

    if (api->start(&g_fgapi) != 0) { std::printf("[harness] producer.start 失败\n"); return 5; }
    std::printf("[harness] producer.start ok (sink=%p)\n", reinterpret_cast<void*>(g_sink));
    if (g_sink == nullptr) { std::printf("[harness] warn: no subscribe\n"); }
    if (api->set_game_fg != nullptr) { api->set_game_fg(1); std::printf("[harness] set_game_fg(1)\n"); }

    const ULONGLONG t0 = GetTickCount64();
    int sent = 0;
    for (int f = 0; f < a.frames && g_sink != nullptr; ++f) {
        alloc->Reset();
        if (FAILED(list->Reset(alloc.Get(), nullptr))) { break; }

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
        tr(bb, D3D12_RESOURCE_STATE_PRESENT, D3D12_RESOURCE_STATE_RENDER_TARGET);
        D3D12_CPU_DESCRIPTOR_HANDLE cd = rtv_heap->GetCPUDescriptorHandleForHeapStart();
        cd.ptr += static_cast<SIZE_T>(bi) * rtv_inc;
        const FLOAT col[4] = { (f & 63) / 63.0f, ((f >> 2) & 63) / 63.0f, 0.25f, 1.0f };
        list->ClearRenderTargetView(cd, col, 0, nullptr);
        if (want_hud) {
            const UINT hi = static_cast<UINT>(f) & 3u;
            D3D12_CPU_DESCRIPTOR_HANDLE hd = rtv_heap->GetCPUDescriptorHandleForHeapStart();
            hd.ptr += static_cast<SIZE_T>(4 + hi) * rtv_inc;
            list->ClearRenderTargetView(hd, col, 0, nullptr);
            tr(bb, D3D12_RESOURCE_STATE_RENDER_TARGET, D3D12_RESOURCE_STATE_COPY_DEST);
            D3D12_TEXTURE_COPY_LOCATION dl{};
            dl.pResource = bb;
            dl.Type = D3D12_TEXTURE_COPY_TYPE_SUBRESOURCE_INDEX;
            dl.SubresourceIndex = 0;
            D3D12_TEXTURE_COPY_LOCATION sl{};
            sl.pResource = blk_up.Get();
            sl.Type = D3D12_TEXTURE_COPY_TYPE_PLACED_FOOTPRINT;
            sl.PlacedFootprint.Footprint.Format = DXGI_FORMAT_R10G10B10A2_UNORM;
            sl.PlacedFootprint.Footprint.Width = blkW;
            sl.PlacedFootprint.Footprint.Height = blkH;
            sl.PlacedFootprint.Footprint.Depth = 1;
            sl.PlacedFootprint.Footprint.RowPitch = blkPitch;
            list->CopyTextureRegion(&dl, 240, 240, 0, &sl, nullptr);
            tr(bb, D3D12_RESOURCE_STATE_COPY_DEST, D3D12_RESOURCE_STATE_RENDER_TARGET);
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
        fr.camera_near = 0.1f; fr.camera_far = 10000.0f; fr.camera_fov_y = 1.0f; fr.aspect = 1.78f;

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
            D3D12_RESOURCE_STATE_COPY_DEST);
        set(MGPU_FG_STREAM_DEPTH, depth.Get(), DXGI_FORMAT_R32_FLOAT, rw, rh,
            D3D12_RESOURCE_STATE_COPY_DEST);
        if (want_hud) {
            set(MGPU_FG_STREAM_HUDLESS, hud_res[static_cast<UINT>(f) & 3u].Get(),
                DXGI_FORMAT_R10G10B10A2_UNORM, a.w, a.h, D3D12_RESOURCE_STATE_RENDER_TARGET);
        }

        g_sink(&fr, g_sink_user);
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
        if (api->present != nullptr) { api->present(q.Get()); }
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

        if (a.hz > 0.0) {
            const ULONGLONG due = t0 + static_cast<ULONGLONG>(sent * 1000.0 / a.hz);
            ULONGLONG now = GetTickCount64();
            if (due > now) { Sleep(static_cast<DWORD>(due - now)); }
        }
        if ((sent % 60) == 0) {
            std::printf("[harness] sent %d  t=%.1fs\n", sent, (GetTickCount64() - t0) / 1000.0);
            std::fflush(stdout);
        }
    }
    std::printf("[harness] 完成：发布 %d 帧\n", sent);
    drain("end");
    if (api->shutdown != nullptr) { api->shutdown(); }
    return 0;
}
