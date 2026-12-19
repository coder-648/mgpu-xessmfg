// ============================================================================
//  tools/fr_codec_gpu_test_win.cpp
//
//  **fr_codec 的本地 GPU 复现工具**（不需要游戏）。
//  与 tools/fr_codec_bench_win.cpp 的区别（关键）：本工具**直接 #include
//  "mgpu/fg/fr_codec_win.h"** —— 跑的就是出货那份代码（描述符环、PSO、状态机），
//  不是平行实现。所以它能复现"游戏内第一次 encode 就 device hung"。
//
//  用法：
//      fr_codec_gpu_test.exe --raw f00_depth.raw --w 3840 --h 2160 --depth
//                            [--hlsl fr_codec.hlsl] [--slot-words 258]
//                            [--tight]     把 encode+decode 记进同一 list（复现环冲突）
//                            [--no-decode] 只跑 encode
//                            [--mv]        按 MV 流（R16G16_FLOAT）跑
//
//  判据：PASS = decode(encode(x)) 与 x 逐字节相同；否则打印 maxdiff/不一致字节数。
// ============================================================================
#ifndef NOMINMAX
#define NOMINMAX
#endif
#include <windows.h>
#include <d3d12.h>
#include <dxgi1_6.h>
#include <d3dcompiler.h>
#include <wrl/client.h>

#include <cstdint>
#include <cstdio>
#include <cstring>
#include <fstream>
#include <string>
#include <vector>

#include "mgpu/fg/fr_codec_win.h"

using Microsoft::WRL::ComPtr;

namespace {

struct Args {
    std::string raw, hlsl = "fr_codec.hlsl";
    uint32_t w = 0, h = 0;
    bool depth = true, mv = false, tight = false, no_decode = false;
    bool two_streams = false;
    bool shared      = false;
    bool load        = false;   // ★ 背景重 compute 与 decode 并发（模拟游戏+库）   // ★ 跨适配器共享槽（共享 heap + placed + COPY 引擎写）   // ★ 同时跑 depth + MV 两条流（模拟游戏里每帧两次解码）
    int  iters = 1;             // ★ decode 轮数
    uint32_t slot_words = 258;
};

uint32_t Tiles(uint32_t w, uint32_t h) {
    return ((w + 31u) / 32u) * ((h + 7u) / 8u);
}

bool ReadAll(const std::string& p, std::vector<uint8_t>& out) {
    std::ifstream f(p, std::ios::binary);
    if (!f) { return false; }
    f.seekg(0, std::ios::end);
    const std::streamoff n = f.tellg();
    f.seekg(0, std::ios::beg);
    if (n <= 0) { return false; }
    out.resize(static_cast<size_t>(n));
    f.read(reinterpret_cast<char*>(out.data()), n);
    return f.good() || f.eof();
}

bool ReadText(const std::string& p, std::string& out) {
    std::ifstream f(p, std::ios::binary);
    if (!f) { return false; }
    std::string s((std::istreambuf_iterator<char>(f)), std::istreambuf_iterator<char>());
    if (s.empty()) { return false; }
    out.swap(s);
    return true;
}

ComPtr<ID3D12Resource> MakeTex(ID3D12Device* dev, UINT w, UINT h, DXGI_FORMAT fmt,
                               D3D12_RESOURCE_STATES st, D3D12_RESOURCE_FLAGS flags) {
    D3D12_HEAP_PROPERTIES hp{};
    hp.Type = D3D12_HEAP_TYPE_DEFAULT;
    D3D12_RESOURCE_DESC d{};
    d.Dimension = D3D12_RESOURCE_DIMENSION_TEXTURE2D;
    d.Width = w; d.Height = h; d.DepthOrArraySize = 1; d.MipLevels = 1;
    d.Format = fmt; d.SampleDesc.Count = 1;
    d.Layout = D3D12_TEXTURE_LAYOUT_UNKNOWN;
    d.Flags = flags;
    ComPtr<ID3D12Resource> r;
    if (FAILED(dev->CreateCommittedResource(&hp, D3D12_HEAP_FLAG_NONE, &d, st, nullptr,
                                            IID_PPV_ARGS(&r)))) {
        return nullptr;
    }
    return r;
}

ComPtr<ID3D12Resource> MakeBuf(ID3D12Device* dev, uint64_t bytes,
                               D3D12_HEAP_TYPE heap, D3D12_RESOURCE_STATES st,
                               D3D12_RESOURCE_FLAGS flags) {
    D3D12_HEAP_PROPERTIES hp{};
    hp.Type = heap;
    D3D12_RESOURCE_DESC d{};
    d.Dimension = D3D12_RESOURCE_DIMENSION_BUFFER;
    d.Width = bytes; d.Height = 1; d.DepthOrArraySize = 1; d.MipLevels = 1;
    d.Format = DXGI_FORMAT_UNKNOWN; d.SampleDesc.Count = 1;
    d.Layout = D3D12_TEXTURE_LAYOUT_ROW_MAJOR;
    d.Flags = flags;
    ComPtr<ID3D12Resource> r;
    if (FAILED(dev->CreateCommittedResource(&hp, D3D12_HEAP_FLAG_NONE, &d, st, nullptr,
                                            IID_PPV_ARGS(&r)))) {
        return nullptr;
    }
    return r;
}

void Bar(ID3D12GraphicsCommandList* l, ID3D12Resource* r,
         D3D12_RESOURCE_STATES a, D3D12_RESOURCE_STATES b) {
    if (r == nullptr || a == b) { return; }
    D3D12_RESOURCE_BARRIER t{};
    t.Type = D3D12_RESOURCE_BARRIER_TYPE_TRANSITION;
    t.Transition.pResource = r;
    t.Transition.Subresource = D3D12_RESOURCE_BARRIER_ALL_SUBRESOURCES;
    t.Transition.StateBefore = a;
    t.Transition.StateAfter = b;
    l->ResourceBarrier(1, &t);
}

// ---------------------------------------------------------------- 诊断：缓冲哈希
// 用来判断"decode 是否改写了源槽"（幂等性调查）。调用方负责状态转换。
static uint64_t Fnv64(const uint8_t* p, size_t n) {
    uint64_t h = 1469598103934665603ull;
    for (size_t i = 0; i < n; ++i) { h ^= p[i]; h *= 1099511628211ull; }
    return h;
}

namespace {

// ---------------------------------------------------------------- 背景并发负载（--load）
//   目的：工具里 codec 一直"独占"显卡，而游戏里它与游戏+库的重负载并发。
//   这里在**另一条队列**上持续提交一段重 compute（不等结果），与 decode 并发。
struct BgLoad {
    Microsoft::WRL::ComPtr<ID3D12RootSignature> rs;
    Microsoft::WRL::ComPtr<ID3D12PipelineState> pso;
    Microsoft::WRL::ComPtr<ID3D12Resource> buf;
    Microsoft::WRL::ComPtr<ID3D12DescriptorHeap> heap;
    Microsoft::WRL::ComPtr<ID3D12CommandQueue> q;
    Microsoft::WRL::ComPtr<ID3D12CommandAllocator> alloc;
    Microsoft::WRL::ComPtr<ID3D12GraphicsCommandList> list;
    Microsoft::WRL::ComPtr<ID3D12Fence> fen;
    uint64_t val = 0;
    bool ready = false;

    static const char* kSrc() {
        return "RWStructuredBuffer<uint> Out : register(u0);\n"
               "[numthreads(64,1,1)] void main(uint3 id : SV_DispatchThreadID) {\n"
               "  uint a = id.x * 2654435761u + 1u;\n"
               "  for (uint i = 0; i < 256u; ++i) { a = a * 1664525u + 1013904223u; a ^= a >> 13; }\n"
               "  Out[id.x & 1048575u] = a;\n"
               "}\n";
    }

    bool init(ID3D12Device* dev) {
        if (ready) { return true; }
        // root sig: u0 UAV table
        D3D12_DESCRIPTOR_RANGE rg{};
        rg.RangeType = D3D12_DESCRIPTOR_RANGE_TYPE_UAV;
        rg.NumDescriptors = 1; rg.BaseShaderRegister = 0;
        D3D12_ROOT_PARAMETER rp{};
        rp.ParameterType = D3D12_ROOT_PARAMETER_TYPE_DESCRIPTOR_TABLE;
        rp.DescriptorTable.NumDescriptorRanges = 1;
        rp.DescriptorTable.pDescriptorRanges = &rg;
        rp.ShaderVisibility = D3D12_SHADER_VISIBILITY_ALL;
        D3D12_ROOT_SIGNATURE_DESC rd{};
        rd.NumParameters = 1; rd.pParameters = &rp;
        Microsoft::WRL::ComPtr<ID3DBlob> blob, berr, cs, cerr;
        if (FAILED(D3D12SerializeRootSignature(&rd, D3D_ROOT_SIGNATURE_VERSION_1, &blob, &berr))) { return false; }
        if (FAILED(dev->CreateRootSignature(0, blob->GetBufferPointer(), blob->GetBufferSize(),
                                            IID_PPV_ARGS(&rs)))) { return false; }
        if (FAILED(D3DCompile(kSrc(), std::strlen(kSrc()), "bgload", nullptr, nullptr, "main",
                              "cs_5_0", D3DCOMPILE_OPTIMIZATION_LEVEL3, 0, &cs, &cerr))) { return false; }
        D3D12_COMPUTE_PIPELINE_STATE_DESC pd{};
        pd.pRootSignature = rs.Get();
        pd.CS = { cs->GetBufferPointer(), cs->GetBufferSize() };
        if (FAILED(dev->CreateComputePipelineState(&pd, IID_PPV_ARGS(&pso)))) { return false; }
        // 64 MB UAV 缓冲
        D3D12_HEAP_PROPERTIES hp{}; hp.Type = D3D12_HEAP_TYPE_DEFAULT;
        D3D12_RESOURCE_DESC bd{};
        bd.Dimension = D3D12_RESOURCE_DIMENSION_BUFFER;
        bd.Width = 64ull * 1024ull * 1024ull;
        bd.Height = 1; bd.DepthOrArraySize = 1; bd.MipLevels = 1;
        bd.Format = DXGI_FORMAT_UNKNOWN; bd.SampleDesc.Count = 1;
        bd.Layout = D3D12_TEXTURE_LAYOUT_ROW_MAJOR;
        bd.Flags = D3D12_RESOURCE_FLAG_ALLOW_UNORDERED_ACCESS;
        if (FAILED(dev->CreateCommittedResource(&hp, D3D12_HEAP_FLAG_NONE, &bd,
                                                D3D12_RESOURCE_STATE_UNORDERED_ACCESS, nullptr,
                                                IID_PPV_ARGS(&buf)))) { return false; }
        D3D12_DESCRIPTOR_HEAP_DESC hd{};
        hd.Type = D3D12_DESCRIPTOR_HEAP_TYPE_CBV_SRV_UAV;
        hd.NumDescriptors = 1;
        hd.Flags = D3D12_DESCRIPTOR_HEAP_FLAG_SHADER_VISIBLE;
        if (FAILED(dev->CreateDescriptorHeap(&hd, IID_PPV_ARGS(&heap)))) { return false; }
        D3D12_UNORDERED_ACCESS_VIEW_DESC uv{};
        uv.Format = DXGI_FORMAT_UNKNOWN;
        uv.ViewDimension = D3D12_UAV_DIMENSION_BUFFER;
        uv.Buffer.NumElements = static_cast<UINT>(bd.Width / 4ull);
        uv.Buffer.StructureByteStride = 4;
        dev->CreateUnorderedAccessView(buf.Get(), nullptr, &uv, heap->GetCPUDescriptorHandleForHeapStart());
        D3D12_COMMAND_QUEUE_DESC qd{}; qd.Type = D3D12_COMMAND_LIST_TYPE_DIRECT;
        if (FAILED(dev->CreateCommandQueue(&qd, IID_PPV_ARGS(&q))) ||
            FAILED(dev->CreateCommandAllocator(D3D12_COMMAND_LIST_TYPE_DIRECT, IID_PPV_ARGS(&alloc))) ||
            FAILED(dev->CreateCommandList(0, D3D12_COMMAND_LIST_TYPE_DIRECT, alloc.Get(), nullptr,
                                          IID_PPV_ARGS(&list))) ||
            FAILED(dev->CreateFence(0, D3D12_FENCE_FLAG_NONE, IID_PPV_ARGS(&fen)))) { return false; }
        (void)list->SetName(L"[bgload] heavy compute");
        list->Close();
        ready = true;
        return true;
    }

    // 提交一发（上一发未完成就跳过，保证不非法复用分配器）
    void pump() {
        if (!ready || fen->GetCompletedValue() < val) { return; }
        alloc->Reset();
        list->Reset(alloc.Get(), nullptr);
        ID3D12DescriptorHeap* hh[1] = { heap.Get() };
        list->SetDescriptorHeaps(1, hh);
        list->SetComputeRootSignature(rs.Get());
        list->SetPipelineState(pso.Get());
        list->SetComputeRootDescriptorTable(0, heap->GetGPUDescriptorHandleForHeapStart());
        list->Dispatch(16384u, 1u, 1u);   // 16384×64 线程 × 256 轮
        list->Close();
        ID3D12CommandList* ls[1] = { list.Get() };
        q->ExecuteCommandLists(1, ls);
        q->Signal(fen.Get(), ++val);
    }
};

}  // namespace
}  // namespace


// ---------------------------------------------------------------- 工具主体
int main(int argc, char** argv) {
    Args a;
    for (int i = 1; i < argc; ++i) {
        const std::string s = argv[i];
        auto nxt = [&]() -> std::string { return (i + 1 < argc) ? std::string(argv[++i]) : std::string(); };
        if (s == "--raw")            { a.raw = nxt(); }
        else if (s == "--hlsl")      { a.hlsl = nxt(); }
        else if (s == "--w")         { a.w = static_cast<uint32_t>(std::atoi(nxt().c_str())); }
        else if (s == "--h")         { a.h = static_cast<uint32_t>(std::atoi(nxt().c_str())); }
        else if (s == "--slot-words"){ a.slot_words = static_cast<uint32_t>(std::atoi(nxt().c_str())); }
        else if (s == "--mv")        { a.mv = true; a.depth = false; }
        else if (s == "--depth")     { a.depth = true; a.mv = false; }
        else if (s == "--tight")     { a.tight = true; }
        else if (s == "--no-decode") { a.no_decode = true; }
        else if (s == "--iters")     { a.iters = std::atoi(nxt().c_str()); if (a.iters < 1) { a.iters = 1; } }
        else if (s == "--two-streams") { a.two_streams = true; }
        else if (s == "--shared")   { a.shared = true; }
        else if (s == "--load")     { a.load = true; }
        else { std::printf("[fr] 未知参数 %s\n", s.c_str()); return 2; }
    }
    if (a.raw.empty() || a.w < 32 || a.h < 32) {
        std::printf("[fr] 用法: --raw <file> --w <w> --h <h> [--mv] [--tight] [--no-decode]\n");
        return 2;
    }
    std::vector<uint8_t> raw;
    if (!ReadAll(a.raw, raw)) { std::printf("[fr] 读不到 %s\n", a.raw.c_str()); return 3; }
    const size_t need = static_cast<size_t>(a.w) * a.h * 4ull;
    if (raw.size() < need) { std::printf("[fr] 文件太小 %zu < %zu\n", raw.size(), need); return 3; }
    std::string hlsl;
    if (!ReadText(a.hlsl, hlsl)) { std::printf("[fr] 读不到 HLSL %s\n", a.hlsl.c_str()); return 3; }

    ComPtr<IDXGIFactory4> fac;
    if (FAILED(CreateDXGIFactory1(IID_PPV_ARGS(&fac)))) { return 4; }
    ComPtr<ID3D12Device> dev;
    ComPtr<IDXGIAdapter1> ad;
    std::wstring aname;
    for (UINT i = 0; fac->EnumAdapters1(i, &ad) == S_OK; ++i) {
        DXGI_ADAPTER_DESC1 d{};
        ad->GetDesc1(&d);
        if (d.Flags & DXGI_ADAPTER_FLAG_SOFTWARE) { continue; }
        if (SUCCEEDED(D3D12CreateDevice(ad.Get(), D3D_FEATURE_LEVEL_11_0, IID_PPV_ARGS(&dev)))) {
            aname = d.Description;
            break;
        }
    }
    if (dev == nullptr) { std::printf("[fr] 没有可用 D3D12 设备\n"); return 4; }
    std::wprintf(L"[fr] device: %ls\n", aname.c_str());

    ComPtr<ID3D12CommandQueue> q;
    D3D12_COMMAND_QUEUE_DESC qd{};
    qd.Type = D3D12_COMMAND_LIST_TYPE_DIRECT;
    if (FAILED(dev->CreateCommandQueue(&qd, IID_PPV_ARGS(&q)))) { return 4; }
    ComPtr<ID3D12CommandAllocator> alloc;
    if (FAILED(dev->CreateCommandAllocator(D3D12_COMMAND_LIST_TYPE_DIRECT, IID_PPV_ARGS(&alloc)))) { return 4; }
    ComPtr<ID3D12GraphicsCommandList> list;
    if (FAILED(dev->CreateCommandList(0, D3D12_COMMAND_LIST_TYPE_DIRECT, alloc.Get(), nullptr,
                                      IID_PPV_ARGS(&list)))) { return 4; }
    ComPtr<ID3D12Fence> fen;
    if (FAILED(dev->CreateFence(0, D3D12_FENCE_FLAG_NONE, IID_PPV_ARGS(&fen)))) { return 4; }
    HANDLE ev = CreateEventW(nullptr, FALSE, FALSE, nullptr);
    uint64_t fence_val = 0;
    auto flush = [&](uint64_t v) {
        q->Signal(fen.Get(), v);
        if (fen->GetCompletedValue() < v) {
            fen->SetEventOnCompletion(v, ev);
            WaitForSingleObject(ev, 20000);
        }
    };
    // ★ 诊断：读回一个 buffer 并哈希（调用时该 buffer 需在 COMMON；函数自己转出去再转回来）
    auto hash_buf = [&](ID3D12Resource* buf, uint64_t bytes) -> uint64_t {
        ComPtr<ID3D12Resource> rb = MakeBuf(dev.Get(), bytes, D3D12_HEAP_TYPE_READBACK,
                                            D3D12_RESOURCE_STATE_COPY_DEST,
                                            D3D12_RESOURCE_FLAG_NONE);
        if (rb == nullptr) { return 0ull; }
        alloc->Reset();
        list->Reset(alloc.Get(), nullptr);
        Bar(list.Get(), buf, D3D12_RESOURCE_STATE_COMMON, D3D12_RESOURCE_STATE_COPY_SOURCE);
        list->CopyBufferRegion(rb.Get(), 0ull, buf, 0ull, bytes);
        Bar(list.Get(), buf, D3D12_RESOURCE_STATE_COPY_SOURCE, D3D12_RESOURCE_STATE_COMMON);
        list->Close();
        { ID3D12CommandList* l3[1] = { list.Get() }; q->ExecuteCommandLists(1, l3); }
        flush(++fence_val);
        uint8_t* p = nullptr;
        if (FAILED(rb->Map(0, nullptr, reinterpret_cast<void**>(&p))) || p == nullptr) { return 0ull; }
        const uint64_t h = Fnv64(p, static_cast<size_t>(bytes));
        rb->Unmap(0, nullptr);
        return h;
    };

    // ---- 资源（与游戏一致：src 由 UAV 写、slot 是 raw buffer、dst 是 UAV 纹理）----
    const DXGI_FORMAT fmt = a.mv ? DXGI_FORMAT_R16G16_FLOAT : DXGI_FORMAT_R32_FLOAT;
    ComPtr<ID3D12Resource> src = MakeTex(dev.Get(), a.w, a.h, fmt,
                                         D3D12_RESOURCE_STATE_COMMON,
                                         D3D12_RESOURCE_FLAG_ALLOW_UNORDERED_ACCESS);
    ComPtr<ID3D12Resource> dst = MakeTex(dev.Get(), a.w, a.h, fmt,
                                         D3D12_RESOURCE_STATE_COMMON,
                                         D3D12_RESOURCE_FLAG_ALLOW_UNORDERED_ACCESS);
    const uint64_t kAlign = 65536ull;
    const uint64_t slot_bytes =
        ((static_cast<uint64_t>(Tiles(a.w, a.h)) * a.slot_words * 4ull) + kAlign - 1ull) & ~(kAlign - 1ull);
    ComPtr<ID3D12Resource> slot = MakeBuf(dev.Get(), slot_bytes, D3D12_HEAP_TYPE_DEFAULT,
                                          D3D12_RESOURCE_STATE_COMMON,
                                          D3D12_RESOURCE_FLAG_ALLOW_UNORDERED_ACCESS);
    if (src == nullptr || dst == nullptr || slot == nullptr) { std::printf("[fr] 资源创建失败\n"); return 5; }
    std::printf("[fr] %s %ux%u tiles=%u slot=%.1f MB\n", a.mv ? "MV" : "depth",
                a.w, a.h, Tiles(a.w, a.h), static_cast<double>(slot_bytes) / (1024.0 * 1024.0));

    // ---- 上传 src（COMMON → COPY_DEST → COPY_SOURCE，与游戏的重采样输出一致）----
    const UINT pitch = (a.w * 4u + 255u) & ~255u;
    ComPtr<ID3D12Resource> up = MakeBuf(dev.Get(), static_cast<uint64_t>(pitch) * a.h,
                                        D3D12_HEAP_TYPE_UPLOAD,
                                        D3D12_RESOURCE_STATE_GENERIC_READ,
                                        D3D12_RESOURCE_FLAG_NONE);
    if (up == nullptr) { std::printf("[fr] 上传缓冲创建失败\n"); return 5; }
    {
        uint8_t* p = nullptr;
        if (FAILED(up->Map(0, nullptr, reinterpret_cast<void**>(&p))) || p == nullptr) { return 5; }
        const size_t row = static_cast<size_t>(a.w) * 4ull;
        for (UINT y = 0; y < a.h; ++y) {
            std::memcpy(p + static_cast<size_t>(pitch) * y, raw.data() + row * y, row);
        }
        up->Unmap(0, nullptr);
    }
    Bar(list.Get(), src.Get(), D3D12_RESOURCE_STATE_COMMON, D3D12_RESOURCE_STATE_COPY_DEST);
    {
        D3D12_TEXTURE_COPY_LOCATION d{};
        d.pResource = src.Get(); d.Type = D3D12_TEXTURE_COPY_TYPE_SUBRESOURCE_INDEX;
        D3D12_TEXTURE_COPY_LOCATION s{};
        s.pResource = up.Get(); s.Type = D3D12_TEXTURE_COPY_TYPE_PLACED_FOOTPRINT;
        s.PlacedFootprint.Footprint.Format = fmt;
        s.PlacedFootprint.Footprint.Width = a.w;
        s.PlacedFootprint.Footprint.Height = a.h;
        s.PlacedFootprint.Footprint.Depth = 1;
        s.PlacedFootprint.Footprint.RowPitch = pitch;
        list->CopyTextureRegion(&d, 0, 0, 0, &s, nullptr);
    }
    Bar(list.Get(), src.Get(), D3D12_RESOURCE_STATE_COPY_DEST, D3D12_RESOURCE_STATE_COPY_SOURCE);
    list->Close();
    { ID3D12CommandList* ls[1] = { list.Get() }; q->ExecuteCommandLists(1, ls); }
    flush(++fence_val);
    std::printf("[fr] src uploaded\n");

    // ---- codec：init ----
    mgpu::fg::FrCodecGpu codec;
    std::string err;
    if (!codec.init(dev.Get(), hlsl, &err)) {
        std::printf("[fr] init 失败: %s\n", err.c_str());
        return 6;
    }
    std::printf("[fr] init ok\n");

    // ---- 流表：0 = depth(--raw)，1 = MV（--two-streams 时启用）----
    const int nst = a.two_streams ? 2 : 1;
    static ComPtr<ID3D12Resource> src2, dst2, slot2;
    ID3D12Resource* s_src[2]  = { src.Get(),  nullptr };
    ID3D12Resource* s_dst[2]  = { dst.Get(),  nullptr };
    ID3D12Resource* s_slot[2] = { slot.Get(), nullptr };
    uint64_t        s_bytes[2]= { slot_bytes, 0ull };
    bool            s_dep[2]  = { !a.mv, false };
    DXGI_FORMAT     s_fmt[2]  = { fmt, DXGI_FORMAT_R16G16_FLOAT };

    if (nst == 2) {
        src2 = MakeTex(dev.Get(), a.w, a.h, DXGI_FORMAT_R16G16_FLOAT,
                       D3D12_RESOURCE_STATE_COMMON, D3D12_RESOURCE_FLAG_ALLOW_UNORDERED_ACCESS);
        dst2 = MakeTex(dev.Get(), a.w, a.h, DXGI_FORMAT_R16G16_FLOAT,
                       D3D12_RESOURCE_STATE_COMMON, D3D12_RESOURCE_FLAG_ALLOW_UNORDERED_ACCESS);
        const uint64_t sb2 = ((static_cast<uint64_t>(Tiles(a.w, a.h)) * a.slot_words * 4ull)
                              + kAlign - 1ull) & ~(kAlign - 1ull);
        slot2 = MakeBuf(dev.Get(), sb2, D3D12_HEAP_TYPE_DEFAULT,
                        D3D12_RESOURCE_STATE_COMMON, D3D12_RESOURCE_FLAG_ALLOW_UNORDERED_ACCESS);
        if (src2 == nullptr || dst2 == nullptr || slot2 == nullptr) {
            std::printf("[fr] 第二条流资源创建失败\n");
            return 5;
        }
        s_src[1] = src2.Get(); s_dst[1] = dst2.Get(); s_slot[1] = slot2.Get(); s_bytes[1] = sb2;
        ComPtr<ID3D12Resource> up2 = MakeBuf(dev.Get(), static_cast<uint64_t>(pitch) * a.h,
                                             D3D12_HEAP_TYPE_UPLOAD,
                                             D3D12_RESOURCE_STATE_GENERIC_READ,
                                             D3D12_RESOURCE_FLAG_NONE);
        if (up2 == nullptr) { return 5; }
        {
            uint8_t* pp = nullptr;
            if (FAILED(up2->Map(0, nullptr, reinterpret_cast<void**>(&pp))) || pp == nullptr) { return 5; }
            const size_t row2 = static_cast<size_t>(a.w) * 4ull;
            for (UINT y = 0; y < a.h; ++y) {
                std::memcpy(pp + static_cast<size_t>(pitch) * y, raw.data() + row2 * y, row2);
            }
            up2->Unmap(0, nullptr);
        }
        alloc->Reset();
        list->Reset(alloc.Get(), nullptr);
        Bar(list.Get(), src2.Get(), D3D12_RESOURCE_STATE_COMMON, D3D12_RESOURCE_STATE_COPY_DEST);
        {
            D3D12_TEXTURE_COPY_LOCATION dd{};
            dd.pResource = src2.Get(); dd.Type = D3D12_TEXTURE_COPY_TYPE_SUBRESOURCE_INDEX;
            D3D12_TEXTURE_COPY_LOCATION ss{};
            ss.pResource = up2.Get(); ss.Type = D3D12_TEXTURE_COPY_TYPE_PLACED_FOOTPRINT;
            ss.PlacedFootprint.Footprint.Format = DXGI_FORMAT_R16G16_FLOAT;
            ss.PlacedFootprint.Footprint.Width = a.w;
            ss.PlacedFootprint.Footprint.Height = a.h;
            ss.PlacedFootprint.Footprint.Depth = 1;
            ss.PlacedFootprint.Footprint.RowPitch = pitch;
            list->CopyTextureRegion(&dd, 0, 0, 0, &ss, nullptr);
        }
        Bar(list.Get(), src2.Get(), D3D12_RESOURCE_STATE_COPY_DEST,
            D3D12_RESOURCE_STATE_COPY_SOURCE);
        list->Close();
        { ID3D12CommandList* l[1] = { list.Get() }; q->ExecuteCommandLists(1, l); }
        flush(++fence_val);
    }

    // ---- ★ --shared：跨适配器共享槽（与游戏同形：共享 heap + placed + COPY 引擎写）----
    static ComPtr<ID3D12Heap> sh_heap;      // 跨卡共享 heap
    static ComPtr<ID3D12Resource> sh_slot, stage_priv;
    ComPtr<ID3D12CommandQueue> cq;
    ComPtr<ID3D12CommandAllocator> calloc;
    ComPtr<ID3D12GraphicsCommandList> clist;
    ComPtr<ID3D12Fence> cfen;
    HANDLE cev = nullptr;
    if (a.shared) {
        const uint64_t sz = (slot_bytes + 65535ull) & ~65535ull;
        D3D12_HEAP_DESC hd{};
        hd.SizeInBytes = sz;
        hd.Properties.Type = D3D12_HEAP_TYPE_DEFAULT;
        hd.Alignment = D3D12_DEFAULT_RESOURCE_PLACEMENT_ALIGNMENT;
        hd.Flags = D3D12_HEAP_FLAG_SHARED | D3D12_HEAP_FLAG_SHARED_CROSS_ADAPTER;
        if (FAILED(dev->CreateHeap(&hd, IID_PPV_ARGS(&sh_heap)))) {
            std::printf("[fr] --shared: CreateHeap 失败\n");
            return 10;
        }
        D3D12_RESOURCE_DESC bd{};
        bd.Dimension = D3D12_RESOURCE_DIMENSION_BUFFER;
        bd.Width = sz; bd.Height = 1; bd.DepthOrArraySize = 1; bd.MipLevels = 1;
        bd.Format = DXGI_FORMAT_UNKNOWN; bd.SampleDesc.Count = 1;
        bd.Layout = D3D12_TEXTURE_LAYOUT_ROW_MAJOR;
        bd.Flags = D3D12_RESOURCE_FLAG_ALLOW_CROSS_ADAPTER | D3D12_RESOURCE_FLAG_ALLOW_UNORDERED_ACCESS;
        if (FAILED(dev->CreatePlacedResource(sh_heap.Get(), 0ull, &bd,
                                             D3D12_RESOURCE_STATE_COPY_DEST, nullptr,
                                             IID_PPV_ARGS(&sh_slot)))) {
            std::printf("[fr] --shared: CreatePlacedResource 失败\n");
            return 10;
        }
        stage_priv = MakeBuf(dev.Get(), sz, D3D12_HEAP_TYPE_DEFAULT,
                             D3D12_RESOURCE_STATE_COMMON, D3D12_RESOURCE_FLAG_ALLOW_UNORDERED_ACCESS);
        if (stage_priv == nullptr) { return 10; }
        D3D12_COMMAND_QUEUE_DESC qd2{};
        qd2.Type = D3D12_COMMAND_LIST_TYPE_COPY;
        if (FAILED(dev->CreateCommandQueue(&qd2, IID_PPV_ARGS(&cq))) ||
            FAILED(dev->CreateCommandAllocator(D3D12_COMMAND_LIST_TYPE_COPY, IID_PPV_ARGS(&calloc))) ||
            FAILED(dev->CreateCommandList(0, D3D12_COMMAND_LIST_TYPE_COPY, calloc.Get(), nullptr,
                                          IID_PPV_ARGS(&clist))) ||
            FAILED(dev->CreateFence(0, D3D12_FENCE_FLAG_NONE, IID_PPV_ARGS(&cfen)))) {
            std::printf("[fr] --shared: COPY 队列创建失败\n");
            return 10;
        }
        cev = CreateEventW(nullptr, FALSE, FALSE, nullptr);
        s_slot[0] = sh_slot.Get();
        std::printf("[fr] --shared: 跨卡共享槽 %.1f MB（placed, ALLOW_CROSS_ADAPTER）\n",
                    static_cast<double>(sz) / (1024.0 * 1024.0));
    }

    // ---- 每条流 encode 一次（写槽；--shared 时写私有 stage 再由 COPY 引擎搬进共享槽）----
    for (int i = 0; i < nst; ++i) {
        const bool sh = a.shared && (i == 0);
        ID3D12Resource* tgt = sh ? stage_priv.Get() : s_slot[i];
        alloc->Reset();
        list->Reset(alloc.Get(), nullptr);
        const bool ok = codec.encode(list.Get(), s_src[i],
                                     static_cast<uint32_t>(D3D12_RESOURCE_STATE_COPY_SOURCE),
                                     tgt, a.w, a.h, s_dep[i], /*final_copy=*/!sh);
        std::printf("[fr] %s encode -> %s%s\n", s_dep[i] ? "depth" : "mv",
                    ok ? "ok" : "FAILED", sh ? " (staged, shared dest)" : "");
        if (!ok) { return 7; }
        list->Close();
        { ID3D12CommandList* l[1] = { list.Get() }; q->ExecuteCommandLists(1, l); }
        flush(++fence_val);
        if (sh) {
            // ★ 跨卡共享内存只经 COPY 引擎（与游戏里的 PendingCopy 同形）
            calloc->Reset();
            clist->Reset(calloc.Get(), nullptr);
            cq->Wait(fen.Get(), fence_val);
            const uint64_t sz = (slot_bytes + 65535ull) & ~65535ull;
            clist->CopyBufferRegion(sh_slot.Get(), 0ull, stage_priv.Get(), 0ull, sz);
            Bar(clist.Get(), sh_slot.Get(), D3D12_RESOURCE_STATE_COPY_DEST,
                D3D12_RESOURCE_STATE_COMMON);
            clist->Close();
            { ID3D12CommandList* l2[1] = { clist.Get() }; cq->ExecuteCommandLists(1, l2); }
            cq->Signal(cfen.Get(), 1);
            if (cfen->GetCompletedValue() < 1 && cev != nullptr) {
                cfen->SetEventOnCompletion(1, cev);
                WaitForSingleObject(cev, 20000);
            }
            std::printf("[fr] shared slot 写入完成（COPY 队列）\n");
        }
    }

    if (a.no_decode) { std::printf("[fr] --no-decode: encode 全部提交完成 = PASS\n"); return 0; }

    BgLoad bg;
    if (a.load && !bg.init(dev.Get())) { std::printf("[fr] --load: 背景负载初始化失败\n"); }
    else if (a.load) { std::printf("[fr] --load: 背景重 compute 已就绪（另一条队列）\n"); }

    // ---- 每轮：每条流一条独立 list（状态自洽：slot COMMON<->SRV，dst COMMON<->UAV）----
    for (int it = 0; it < a.iters; ++it) {
        for (int i = 0; i < nst; ++i) {
            alloc->Reset();
            list->Reset(alloc.Get(), nullptr);
            Bar(list.Get(), s_slot[i], D3D12_RESOURCE_STATE_COMMON,
                D3D12_RESOURCE_STATE_NON_PIXEL_SHADER_RESOURCE);
            Bar(list.Get(), s_dst[i], D3D12_RESOURCE_STATE_COMMON,
                D3D12_RESOURCE_STATE_UNORDERED_ACCESS);
            if (!codec.decode(list.Get(), s_slot[i], s_dst[i], a.w, a.h, s_dep[i])) {
                std::printf("[fr] decode FAILED (it=%d stream=%d)\n", it, i);
                return 8;
            }
            {
                D3D12_RESOURCE_BARRIER u{};
                u.Type = D3D12_RESOURCE_BARRIER_TYPE_UAV;
                u.UAV.pResource = s_dst[i];
                list->ResourceBarrier(1, &u);
            }
            Bar(list.Get(), s_dst[i], D3D12_RESOURCE_STATE_UNORDERED_ACCESS,
                D3D12_RESOURCE_STATE_COMMON);
            Bar(list.Get(), s_slot[i], D3D12_RESOURCE_STATE_NON_PIXEL_SHADER_RESOURCE,
                D3D12_RESOURCE_STATE_COMMON);
            list->Close();
            { ID3D12CommandList* l[1] = { list.Get() }; q->ExecuteCommandLists(1, l); }
            flush(++fence_val);
            if (bg.ready) { bg.pump(); }   // ★ 并发负载
        }
        if ((it + 1) % 50 == 0) { std::printf("[fr] iter %d ok\n", it + 1); std::fflush(stdout); }
    }
    std::printf("[fr] decodes done: %d iters x %d streams\n", a.iters, nst);

    for (int i = 0; i < nst; ++i) {
        const uint64_t h0 = hash_buf(s_slot[i], s_bytes[i]);
        std::printf("[fr] slot[%d] hash=%016llx\n", i, static_cast<unsigned long long>(h0));
    }

    // ---- 回读 dst[0] 与 raw 比对（bit-exact 判据只看第一条流）----
    alloc->Reset();
    list->Reset(alloc.Get(), nullptr);
    Bar(list.Get(), s_dst[0], D3D12_RESOURCE_STATE_COMMON, D3D12_RESOURCE_STATE_COPY_SOURCE);
    ComPtr<ID3D12Resource> rb = MakeBuf(dev.Get(), static_cast<uint64_t>(pitch) * a.h,
                                        D3D12_HEAP_TYPE_READBACK,
                                        D3D12_RESOURCE_STATE_COPY_DEST,
                                        D3D12_RESOURCE_FLAG_NONE);
    if (rb == nullptr) { std::printf("[fr] 回读缓冲创建失败\n"); return 9; }
    {
        D3D12_TEXTURE_COPY_LOCATION d{};
        d.pResource = rb.Get(); d.Type = D3D12_TEXTURE_COPY_TYPE_PLACED_FOOTPRINT;
        d.PlacedFootprint.Footprint.Format = s_fmt[0];
        d.PlacedFootprint.Footprint.Width = a.w;
        d.PlacedFootprint.Footprint.Height = a.h;
        d.PlacedFootprint.Footprint.Depth = 1;
        d.PlacedFootprint.Footprint.RowPitch = pitch;
        D3D12_TEXTURE_COPY_LOCATION s{};
        s.pResource = s_dst[0]; s.Type = D3D12_TEXTURE_COPY_TYPE_SUBRESOURCE_INDEX;
        list->CopyTextureRegion(&d, 0, 0, 0, &s, nullptr);
    }
    list->Close();
    { ID3D12CommandList* l[1] = { list.Get() }; q->ExecuteCommandLists(1, l); }
    flush(++fence_val);

    uint8_t* p = nullptr;
    if (FAILED(rb->Map(0, nullptr, reinterpret_cast<void**>(&p))) || p == nullptr) { return 9; }
    uint64_t bad = 0ull;
    uint32_t maxdiff = 0u;
    const size_t row = static_cast<size_t>(a.w) * 4ull;
    for (UINT y = 0; y < a.h; ++y) {
        const uint8_t* o = raw.data() + row * y;
        const uint8_t* g = p + static_cast<size_t>(pitch) * y;
        if (std::memcmp(o, g, row) == 0) { continue; }
        for (size_t x = 0; x + 4 <= row; x += 4) {
            if (std::memcmp(o + x, g + x, 4) == 0) { continue; }
            ++bad;
            uint32_t ov = 0u, gv = 0u;
            std::memcpy(&ov, o + x, 4);
            std::memcpy(&gv, g + x, 4);
            const uint32_t dd = (ov > gv) ? (ov - gv) : (gv - ov);
            if (dd > maxdiff) { maxdiff = dd; }
        }
    }
    rb->Unmap(0, nullptr);
    const double tot = static_cast<double>(a.w) * static_cast<double>(a.h);
    std::printf("[fr] verify: 不一致像素=%llu (%.4f%%) maxdiff=%u -> %s\n",
                static_cast<unsigned long long>(bad), 100.0 * static_cast<double>(bad) / tot,
                maxdiff, (bad == 0ull) ? "PASS (bit-exact)" : "FAIL");
    return (bad == 0ull) ? 0 : 1;
}
