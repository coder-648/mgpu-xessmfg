// ============================================================================
//  mgpu_xessmfg / tools / xefg_exec_probe_win.cpp
//
//  **S0 探针**：证明我们能**不经 swapchain 封装**、直接驱动 libxess_fg 的内部
//  `Execute`（插值），并把结果写进**我们自己申请的输出纹理**。
//
//  这是"自持呈现"（39 §17.4 路线 3）的第一块地基：
//    · 公开 SDK 的 `xefg_swapchain*` 只能"交链 → 库自己插值 + 自己呈现"；
//    · 内部 `Execute` 把两者拆开：输出纹理由调用方给、命令列表由调用方记，
//      呈现完全留给调用方 ⇒ 我们才能让帧级 meter 成为呈现层的唯一权威。
//
//  本工具不碰游戏、不开窗口：自建 device → CreateContext → Init → 多批 Execute。
//  判据：`execute result = 0 (SUCCESS)`，且重复 Execute 的耗时稳定。
//
//  用法：mgpu_xefg_exec_probe.exe [w h k batches]
//  退出码：0 = 全部成功。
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
#include <string>
#include <vector>

#include "mgpu/fg/xefg_internal_win.h"

using Microsoft::WRL::ComPtr;
using namespace mgpu::fg::xefg_internal;

namespace {

const char* g_dll = "libxess_fg.dll";

ComPtr<ID3D12Device> MakeDevice(ComPtr<IDXGIAdapter1>& outAdapter) {
    ComPtr<IDXGIFactory4> factory;
    if (FAILED(CreateDXGIFactory1(IID_PPV_ARGS(&factory)))) { return nullptr; }
    // 优先显存最大的独显（与消费者同卡，避免跨适配器行为差异）。
    ComPtr<IDXGIAdapter1> best;
    SIZE_T bestVram = 0;
    for (UINT i = 0;; ++i) {
        ComPtr<IDXGIAdapter1> a;
        if (factory->EnumAdapters1(i, &a) == DXGI_ERROR_NOT_FOUND) { break; }
        DXGI_ADAPTER_DESC1 d{};
        if (FAILED(a->GetDesc1(&d))) { continue; }
        if ((d.Flags & DXGI_ADAPTER_FLAG_SOFTWARE) != 0u) { continue; }
        if (d.DedicatedVideoMemory > bestVram) { bestVram = d.DedicatedVideoMemory; best = a; }
    }
    ComPtr<ID3D12Device> dev;
    if (best != nullptr) {
        if (SUCCEEDED(D3D12CreateDevice(best.Get(), D3D_FEATURE_LEVEL_11_0, IID_PPV_ARGS(&dev)))) {
            outAdapter = best;
            return dev;
        }
    }
    ComPtr<IDXGIAdapter> warpAdapter;
    if (factory->EnumWarpAdapter(IID_PPV_ARGS(&warpAdapter)) == S_OK) {
        (void)D3D12CreateDevice(warpAdapter.Get(), D3D_FEATURE_LEVEL_11_0, IID_PPV_ARGS(&dev));
    }
    return dev;
}

ComPtr<ID3D12Resource> Tex(ID3D12Device* dev, UINT w, UINT h, DXGI_FORMAT fmt,
                           D3D12_RESOURCE_STATES state, bool uav) {
    D3D12_HEAP_PROPERTIES hp{};
    hp.Type = D3D12_HEAP_TYPE_DEFAULT;
    D3D12_RESOURCE_DESC d{};
    d.Dimension = D3D12_RESOURCE_DIMENSION_TEXTURE2D;
    d.Width = w; d.Height = h; d.DepthOrArraySize = 1; d.MipLevels = 1;
    d.Format = fmt; d.SampleDesc.Count = 1; d.Layout = D3D12_TEXTURE_LAYOUT_UNKNOWN;
    d.Flags = uav ? D3D12_RESOURCE_FLAG_ALLOW_UNORDERED_ACCESS : D3D12_RESOURCE_FLAG_NONE;
    ComPtr<ID3D12Resource> r;
    if (FAILED(dev->CreateCommittedResource(&hp, D3D12_HEAP_FLAG_NONE, &d, state, nullptr,
                                            IID_PPV_ARGS(&r)))) {
        return nullptr;
    }
    return r;
}

double NowMs() {
    static LARGE_INTEGER f{};
    if (f.QuadPart == 0) { QueryPerformanceFrequency(&f); }
    LARGE_INTEGER q{};
    QueryPerformanceCounter(&q);
    return static_cast<double>(q.QuadPart) * 1000.0 / static_cast<double>(f.QuadPart);
}

}  // namespace

int main(int argc, char** argv) {
    UINT w = (argc > 1) ? static_cast<UINT>(std::atoi(argv[1])) : 1920u;
    UINT h = (argc > 2) ? static_cast<UINT>(std::atoi(argv[2])) : 1080u;
    uint32_t k = (argc > 3) ? static_cast<uint32_t>(std::atoi(argv[3])) : 4u;
    const int batches = (argc > 4) ? std::atoi(argv[4]) : 60;
    if (k < 2u) { k = 2u; }
    const uint32_t interp = k - 1u;

    std::printf("[probe] libxess_fg exec probe  %ux%u k=%u (%u 张插值) batches=%d\n",
                w, h, k, interp, batches);
    std::fflush(stdout);

    HMODULE dll = LoadLibraryA(g_dll);
    if (dll == nullptr) {
        std::printf("[probe] LoadLibrary(%s) failed err=%lu\n", g_dll, GetLastError());
        return 1;
    }
    Api api{};
    std::string why;
    if (!Resolve(dll, api, why)) {
        std::printf("[probe] Resolve FAILED: %s\n", why.c_str());
        return 2;
    }
    std::printf("[probe] profile=%s version=%s (witness 校验通过)\n",
                api.family, ProfileVersion(api));
    std::fflush(stdout);

    ComPtr<IDXGIAdapter1> adapter;
    ComPtr<ID3D12Device> dev = MakeDevice(adapter);
    if (!dev) { std::printf("[probe] D3D12CreateDevice failed\n"); return 3; }
    if (adapter) {
        DXGI_ADAPTER_DESC1 d{};
        adapter->GetDesc1(&d);
        std::printf("[probe] adapter=%ls vram=%zuMB\n", d.Description,
                    static_cast<size_t>(d.DedicatedVideoMemory >> 20));
    } else {
        std::printf("[probe] adapter=WARP\n");
    }

    ComPtr<ID3D12CommandQueue> queue;
    {
        D3D12_COMMAND_QUEUE_DESC q{};
        q.Type = D3D12_COMMAND_LIST_TYPE_DIRECT;
        if (FAILED(dev->CreateCommandQueue(&q, IID_PPV_ARGS(&queue)))) {
            std::printf("[probe] CreateCommandQueue failed\n");
            return 3;
        }
    }
    ComPtr<ID3D12CommandAllocator> alloc;
    if (FAILED(dev->CreateCommandAllocator(D3D12_COMMAND_LIST_TYPE_DIRECT,
                                           IID_PPV_ARGS(&alloc)))) {
        std::printf("[probe] CreateCommandAllocator failed\n");
        return 3;
    }
    ComPtr<ID3D12GraphicsCommandList> list;
    if (FAILED(dev->CreateCommandList(0, D3D12_COMMAND_LIST_TYPE_DIRECT, alloc.Get(), nullptr,
                                      IID_PPV_ARGS(&list)))) {
        std::printf("[probe] CreateCommandList failed\n");
        return 3;
    }
    (void)list->Close();
    ComPtr<ID3D12Fence> fence;
    dev->CreateFence(0, D3D12_FENCE_FLAG_NONE, IID_PPV_ARGS(&fence));
    HANDLE ev = CreateEventW(nullptr, FALSE, FALSE, nullptr);
    uint64_t fval = 0;

    // ---- 上下文 ----
    Handle ctx = nullptr;
    int32_t rc = api.CreateContext(dev.Get(), &ctx);
    std::printf("[probe] CreateContext -> %d (%s) handle=%p\n", rc, ResultText(rc),
                static_cast<void*>(ctx));
    if (rc != 0 || ctx == nullptr) { return 4; }

    // ---- Init ----
    InitParams ip{};
    ip.width = w; ip.height = h;
    ip.format = static_cast<uint32_t>(DXGI_FORMAT_R10G10B10A2_UNORM);
    ip.flags = 0u;                    // 与消费者一致：无 INVERTED_DEPTH
    ip.maxInterpolatedFrames = interp;
    ip.uiMode = 1u;                   // XEFG_SWAPCHAIN_UI_MODE_NONE（只插值 back buffer）
    rc = api.Init(ctx, ip);
    std::printf("[probe] Init(maxInterp=%u) -> %d (%s)\n", interp, rc, ResultText(rc));
    if (rc != 0) {
        ip.maxInterpolatedFrames = 1u;   // 回退 2x，至少证明通道可用
        rc = api.Init(ctx, ip);
        std::printf("[probe] Init(maxInterp=1 回退) -> %d (%s)\n", rc, ResultText(rc));
        if (rc != 0) {
            std::printf("[probe] Init 失败：该 device/驱动不接受这个尺寸或格式\n");
            (void)api.Destroy(ctx);
            return 5;
        }
    }
    const uint32_t usedInterp = ip.maxInterpolatedFrames;
    std::printf("[probe] 实际接受 interp=%u (k=%u)\n", usedInterp, usedInterp + 1u);
    std::fflush(stdout);

    // ---- 资源：两个真帧 + usedInterp 张输出（**我们自己申请**）----
    const DXGI_FORMAT bbFmt  = DXGI_FORMAT_R10G10B10A2_UNORM;
    const DXGI_FORMAT depFmt = DXGI_FORMAT_D32_FLOAT;
    const DXGI_FORMAT mvFmt  = DXGI_FORMAT_R16G16B16A16_FLOAT;
    const D3D12_RESOURCE_STATES stIn  = D3D12_RESOURCE_STATE_NON_PIXEL_SHADER_RESOURCE;
    const D3D12_RESOURCE_STATES stOut = D3D12_RESOURCE_STATE_UNORDERED_ACCESS;
    ComPtr<ID3D12Resource> bb[2], dep[2], mv[2];
    for (int i = 0; i < 2; ++i) {
        bb[i]  = Tex(dev.Get(), w, h, bbFmt,  stIn, false);
        dep[i] = Tex(dev.Get(), w, h, depFmt, stIn, false);
        mv[i]  = Tex(dev.Get(), w, h, mvFmt,  stIn, false);
        if (!bb[i] || !dep[i] || !mv[i]) {
            std::printf("[probe] 创建输入纹理失败\n");
            (void)api.Destroy(ctx);
            return 6;
        }
    }
    std::vector<ComPtr<ID3D12Resource>> outs(usedInterp);
    std::vector<ID3D12Resource*> outPtr(usedInterp, nullptr);
    for (uint32_t i = 0; i < usedInterp; ++i) {
        outs[i] = Tex(dev.Get(), w, h, bbFmt, stOut, /*uav=*/true);
        if (!outs[i]) {
            std::printf("[probe] 创建 output[%u] 失败\n", i);
            (void)api.Destroy(ctx);
            return 6;
        }
        outPtr[i] = outs[i].Get();
    }
    std::printf("[probe] 资源就绪：2 真帧 + %u 输出（调用方持有）\n", usedInterp);
    std::fflush(stdout);

    // ---- 组装 ExecuteParams ----
    auto describe = [&](Frame& f, int which) {
        f = {};
        f.backbuffer    = { bb[which].Get(),  0u, 0u, w, h };
        f.depth         = { dep[which].Get(), 0u, 0u, w, h };
        f.motionVectors = { mv[which].Get(),  0u, 0u, w, h };
        for (int i = 0; i < 16; ++i) { f.viewMatrix[i]       = (i % 5 == 0) ? 1.0f : 0.0f; }
        for (int i = 0; i < 16; ++i) { f.projectionMatrix[i] = (i % 5 == 0) ? 1.0f : 0.0f; }
        f.outputWidth  = static_cast<float>(w);
        f.outputHeight = static_cast<float>(h);
        f.motionVectorScaleX = 1.0f;
        f.motionVectorScaleY = 1.0f;
    };
    std::vector<OutputBase> bases(usedInterp, OutputBase{0u, 0u});
    ExecuteParams ep{};
    describe(ep.previous, 0);
    describe(ep.current, 1);
    ep.outputs            = outPtr.data();
    ep.outputBases        = bases.data();
    ep.interpolatedFrames = static_cast<uint8_t>(usedInterp);
    ep.uiComposition      = 0u;
    ep.firstOutput        = 0u;
    ep.outputCount        = 0u;

    // ---- 跑 batches 次（每次一个独立命令列表，走 GPU）----
    int32_t lastRc = 0;
    double sum = 0.0, mn = 1e9, mx = 0.0;
    int done = 0;
    for (int n = 0; n < batches; ++n) {
        (void)alloc->Reset();
        (void)list->Reset(alloc.Get(), nullptr);
        const double t0 = NowMs();
        lastRc = api.Execute(ctx, list.Get(), ep);
        const double dt = NowMs() - t0;
        if (lastRc != 0) {
            std::printf("[probe] batch %d Execute -> %d (%s)\n", n, lastRc, ResultText(lastRc));
            break;
        }
        (void)list->Close();
        ID3D12CommandList* ls[1] = { list.Get() };
        queue->ExecuteCommandLists(1, ls);
        ++fval;
        (void)queue->Signal(fence.Get(), fval);
        if (fence->GetCompletedValue() < fval) {
            (void)fence->SetEventOnCompletion(fval, ev);
            (void)WaitForSingleObject(ev, 2000u);
        }
        sum += dt; mn = (dt < mn) ? dt : mn; mx = (dt > mx) ? dt : mx;
        ++done;
    }
    if (done > 0) {
        std::printf("[probe] Execute 记录耗时(CPU): mean=%.2fms min=%.2f max=%.2f (n=%d)\n",
                    sum / static_cast<double>(done), mn, mx, done);
    }
    (void)api.Destroy(ctx);
    if (ev != nullptr) { CloseHandle(ev); }
    std::printf("[probe] %s\n", (lastRc == 0)
        ? "OK — 可自持呈现（插值输出由调用方提供，呈现权可归我们）"
        : "FAILED");
    return (lastRc == 0) ? 0 : 7;
}
