// ============================================================================
//  mgpu_xessmfg / tools / fr_codec_bench_win.cpp
//
//  lock_frame 无损码流（`lock_frame/shaders/fr_codec.hlsl`，位流 v2.2）的离线沙盒：
//    真实 4K dump -> encode(压缩) -> decode(还原) -> 逐字节比对 + 全指标统计
//
//  指标：
//    · 每帧 coded 字节 / 压缩比（p5/p50/p95/min/max）、slot 占用率
//    · encode / decode 的 GPU 时间（p50/p95/max，按流分开）
//    · tile 分布：raw 逃逸比例、位宽/字节直方图
//    · bit-exact：逐帧 decode(encode(x)) == x，给出 maxdiff / 不一致字节数
//  用法：
//    fr_codec_bench.exe --manifest frames.txt --frames 16 --warmup 4
//                       [--vendor 0x1002|0x10DE] [--shader fr_codec.hlsl]
//                       [--streams mv,depth] [--json out.json]
// ============================================================================
#define NOMINMAX
#include <windows.h>
#include <d3d12.h>
#include <d3dcompiler.h>
#include <dxgi1_4.h>
#include <wrl/client.h>

#include <algorithm>
#include <cmath>
#include <cstdint>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <map>
#include <string>
#include <vector>

using Microsoft::WRL::ComPtr;

namespace {

double NowMs() {
    static LARGE_INTEGER f{};
    if (f.QuadPart == 0) { QueryPerformanceFrequency(&f); }
    LARGE_INTEGER c{};
    QueryPerformanceCounter(&c);
    return static_cast<double>(c.QuadPart) * 1000.0 / static_cast<double>(f.QuadPart);
}

UINT Align256(UINT v) { return (v + 255u) & ~255u; }

bool ReadFileVec(const std::string& p, std::vector<uint8_t>& out) {
    FILE* f = std::fopen(p.c_str(), "rb");
    if (f == nullptr) { return false; }
    (void)std::fseek(f, 0, SEEK_END);
    const long n = std::ftell(f);
    if (n <= 0) { std::fclose(f); return false; }
    (void)std::fseek(f, 0, SEEK_SET);
    out.resize(static_cast<size_t>(n));
    const size_t rd = std::fread(out.data(), 1, out.size(), f);
    std::fclose(f);
    return rd == out.size();
}

std::string ReadText(const std::string& p) {
    std::vector<uint8_t> v;
    if (!ReadFileVec(p, v)) { return std::string(); }
    return std::string(reinterpret_cast<const char*>(v.data()), v.size());
}

struct FrameIn {
    std::string mv_path, dp_path;
    uint32_t mv_w = 0, mv_h = 0, dp_w = 0, dp_h = 0;
};

// 极简 manifest 解析：只取 mv/depth 的路径与几何（字段名与 frames.txt 一致）
bool LoadManifest(const std::string& path, std::vector<FrameIn>& out) {
    std::string s = ReadText(path);
    if (s.empty()) { return false; }
    size_t pos = 0;
    while (pos < s.size()) {
        const size_t nl = s.find('\n', pos);
        std::string line = s.substr(pos, (nl == std::string::npos) ? std::string::npos : nl - pos);
        pos = (nl == std::string::npos) ? s.size() : nl + 1;
        while (!line.empty() && (line.back() == '\r' || line.back() == ' ')) { line.pop_back(); }
        if (line.rfind("frame", 0) != 0) { continue; }
        std::map<std::string, std::string> kv;
        size_t p = 5;
        while (p < line.size()) {
            while (p < line.size() && line[p] == ' ') { ++p; }
            const size_t eq = line.find('=', p);
            if (eq == std::string::npos) { break; }
            const std::string k = line.substr(p, eq - p);
            std::string v;
            size_t q = eq + 1;
            if (q < line.size() && line[q] == '"') {
                const size_t qe = line.find('"', q + 1);
                if (qe == std::string::npos) { break; }
                v = line.substr(q + 1, qe - q - 1);
                p = qe + 1;
            } else {
                const size_t se = line.find(' ', q);
                v = line.substr(q, (se == std::string::npos) ? std::string::npos : se - q);
                p = (se == std::string::npos) ? line.size() : se;
            }
            kv[k] = v;
        }
        auto getu = [&](const char* k) -> uint32_t {
            auto it = kv.find(k);
            return (it == kv.end()) ? 0u : static_cast<uint32_t>(std::atoi(it->second.c_str()));
        };
        FrameIn fr;
        auto itm = kv.find("mv"); auto itd = kv.find("depth");
        if (itm != kv.end()) { fr.mv_path = itm->second; }
        if (itd != kv.end()) { fr.dp_path = itd->second; }
        fr.mv_w = getu("mv_w"); fr.mv_h = getu("mv_h");
        fr.dp_w = getu("depth_w"); fr.dp_h = getu("depth_h");
        if (fr.mv_w == 0u) { fr.mv_w = 3840u; fr.mv_h = 2160u; }
        if (fr.dp_w == 0u) { fr.dp_w = fr.mv_w; fr.dp_h = fr.mv_h; }
        if (!fr.mv_path.empty() || !fr.dp_path.empty()) { out.push_back(std::move(fr)); }
    }
    return !out.empty();
}

struct Pct { double p5 = 0, p50 = 0, p95 = 0, mn = 0, mx = 0; };

Pct Percentiles(std::vector<double> v) {
    Pct r{};
    if (v.empty()) { return r; }
    std::sort(v.begin(), v.end());
    auto at = [&](double q) {
        const double p = q * static_cast<double>(v.size() - 1);
        const size_t i = static_cast<size_t>(p);
        const double fr = p - static_cast<double>(i);
        const double a = v[i];
        const double b = (i + 1 < v.size()) ? v[i + 1] : v.back();
        return a + (b - a) * fr;
    };
    r.p5 = at(0.05); r.p50 = at(0.50); r.p95 = at(0.95);
    r.mn = v.front(); r.mx = v.back();
    return r;
}

struct Stats {
    std::vector<double> ratio, coded_mb, enc_ms, dec_ms, occupancy;
    std::vector<uint32_t> tile_hist;   // 每帧 tiles 的字节直方图（16 桶，按 66B 步长）
    uint32_t escape_tiles = 0;
    uint32_t tile_total = 0;
    uint32_t frames_exact = 0;
    uint32_t frames = 0;
    uint64_t maxdiff = 0;
    uint64_t diff_bytes = 0;
};

// ---------------------------------------------------------------- d3d12 基础

struct Ctx {
    ComPtr<ID3D12Device> dev;
    ComPtr<ID3D12CommandQueue> q;
    ComPtr<ID3D12Fence> fence;
    HANDLE ev = nullptr;
    uint64_t val = 0;
};

bool MakeDevice(Ctx& c, uint32_t wantVendor, std::wstring& name) {
    if (const char* dbg = std::getenv("FR_DEBUG"); dbg != nullptr && dbg[0] == '1') {
        ComPtr<ID3D12Debug> d;
        if (SUCCEEDED(D3D12GetDebugInterface(IID_PPV_ARGS(&d)))) {
            d->EnableDebugLayer();
            std::printf("[fr] D3D12 debug layer ON\n");
        }
    }
    ComPtr<IDXGIFactory4> fac;
    if (FAILED(CreateDXGIFactory1(IID_PPV_ARGS(&fac)))) { return false; }
    for (UINT i = 0;; ++i) {
        ComPtr<IDXGIAdapter1> a;
        if (fac->EnumAdapters1(i, &a) == DXGI_ERROR_NOT_FOUND) { break; }
        DXGI_ADAPTER_DESC1 d{};
        a->GetDesc1(&d);
        if ((d.Flags & DXGI_ADAPTER_FLAG_SOFTWARE) != 0) { continue; }
        if (wantVendor != 0u && d.VendorId != wantVendor) { continue; }
        if (FAILED(D3D12CreateDevice(a.Get(), D3D_FEATURE_LEVEL_11_0, IID_PPV_ARGS(&c.dev)))) {
            continue;
        }
        name = d.Description;
        break;
    }
    if (c.dev == nullptr) { return false; }
    D3D12_COMMAND_QUEUE_DESC qd{};
    qd.Type = D3D12_COMMAND_LIST_TYPE_DIRECT;
    if (FAILED(c.dev->CreateCommandQueue(&qd, IID_PPV_ARGS(&c.q)))) { return false; }
    if (FAILED(c.dev->CreateFence(0, D3D12_FENCE_FLAG_NONE, IID_PPV_ARGS(&c.fence)))) { return false; }
    c.ev = CreateEventA(nullptr, FALSE, FALSE, nullptr);
    return c.ev != nullptr;
}

ComPtr<ID3D12Resource> MakeBuffer(ID3D12Device* dev, uint64_t bytes, D3D12_HEAP_TYPE heap,
                                  D3D12_RESOURCE_STATES st, D3D12_RESOURCE_FLAGS flags) {
    D3D12_HEAP_PROPERTIES hp{};
    hp.Type = heap;
    D3D12_RESOURCE_DESC bd{};
    bd.Dimension = D3D12_RESOURCE_DIMENSION_BUFFER;
    bd.Width = bytes; bd.Height = 1; bd.DepthOrArraySize = 1; bd.MipLevels = 1;
    bd.Format = DXGI_FORMAT_UNKNOWN; bd.SampleDesc.Count = 1;
    bd.Layout = D3D12_TEXTURE_LAYOUT_ROW_MAJOR;
    bd.Flags = flags;
    ComPtr<ID3D12Resource> r;
    if (FAILED(dev->CreateCommittedResource(&hp, D3D12_HEAP_FLAG_NONE, &bd, st, nullptr,
                                            IID_PPV_ARGS(&r)))) {
        return nullptr;
    }
    return r;
}

ComPtr<ID3D12Resource> MakeTex2D(ID3D12Device* dev, UINT w, UINT h, DXGI_FORMAT fmt,
                                 D3D12_RESOURCE_STATES st, D3D12_RESOURCE_FLAGS flags) {
    D3D12_HEAP_PROPERTIES hp{};
    hp.Type = D3D12_HEAP_TYPE_DEFAULT;
    D3D12_RESOURCE_DESC d{};
    d.Dimension = D3D12_RESOURCE_DIMENSION_TEXTURE2D;
    d.Width = w; d.Height = h; d.DepthOrArraySize = 1; d.MipLevels = 1;
    d.Format = fmt; d.SampleDesc.Count = 1; d.Layout = D3D12_TEXTURE_LAYOUT_UNKNOWN;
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

void UavBar(ID3D12GraphicsCommandList* l, ID3D12Resource* r) {
    D3D12_RESOURCE_BARRIER b{};
    b.Type = D3D12_RESOURCE_BARRIER_TYPE_UAV;
    b.UAV.pResource = r;
    l->ResourceBarrier(1, &b);
}

// 上传紧密排列的 2D 纹理（pitch = w*bpp）
bool UploadTex(ID3D12Device* dev, ID3D12GraphicsCommandList* l, ID3D12Resource* tex,
               const std::vector<uint8_t>& src, UINT w, UINT h, UINT bpp,
               std::vector<ComPtr<ID3D12Resource>>* keep) {
    if (src.size() < static_cast<size_t>(w) * h * bpp) { return false; }
    const UINT pitch = Align256(w * bpp);
    ComPtr<ID3D12Resource> up = MakeBuffer(dev, static_cast<uint64_t>(pitch) * h,
                                          D3D12_HEAP_TYPE_UPLOAD,
                                          D3D12_RESOURCE_STATE_GENERIC_READ,
                                          D3D12_RESOURCE_FLAG_NONE);
    if (up == nullptr) { return false; }
    uint8_t* p = nullptr;
    if (FAILED(up->Map(0, nullptr, reinterpret_cast<void**>(&p))) || p == nullptr) { return false; }
    const size_t row = static_cast<size_t>(w) * bpp;
    for (UINT y = 0; y < h; ++y) {
        std::memcpy(p + static_cast<size_t>(pitch) * y, src.data() + row * y, row);
    }
    up->Unmap(0, nullptr);
    D3D12_TEXTURE_COPY_LOCATION d{};
    d.pResource = tex; d.Type = D3D12_TEXTURE_COPY_TYPE_SUBRESOURCE_INDEX; d.SubresourceIndex = 0;
    D3D12_TEXTURE_COPY_LOCATION s{};
    s.pResource = up.Get(); s.Type = D3D12_TEXTURE_COPY_TYPE_PLACED_FOOTPRINT;
    s.PlacedFootprint.Footprint.Format = tex->GetDesc().Format;
    s.PlacedFootprint.Footprint.Width = w;
    s.PlacedFootprint.Footprint.Height = h;
    s.PlacedFootprint.Footprint.Depth = 1;
    s.PlacedFootprint.Footprint.RowPitch = pitch;
    l->CopyTextureRegion(&d, 0, 0, 0, &s, nullptr);
    // ★ staging 必须活到 GPU 用完（否则拷贝会读到已归还的内存 => 数据是垃圾/不确定）
    if (keep != nullptr) { keep->push_back(up); }
    return true;
}

struct Stream {
    std::string name;
    bool is_depth = false;
    uint32_t w = 0, h = 0;
    uint32_t tilesX = 0, tilesY = 0, tiles = 0;
    uint32_t slot_words = 264;
    uint64_t slot_bytes = 0;
    DXGI_FORMAT tex_fmt = DXGI_FORMAT_R16G16_FLOAT;
    uint32_t bpp = 4;
    bool packed = false;   // packed wire（EncodePacked/DecodePacked）
    bool delta = false;    // ★ C：TILE_DELTA（与上一帧同 tile 跳过）
    ComPtr<ID3D12Resource> src, slot, tilelen, dst, zero;
    ComPtr<ID3D12Resource> prev[2];
    D3D12_GPU_DESCRIPTOR_HANDLE h_prev_srv[2]{}, h_prev_uav[2]{};
    ComPtr<ID3D12RootSignature> rs_enc, rs_dec;
    ComPtr<ID3D12PipelineState> pso_enc, pso_dec;
    ComPtr<ID3D12DescriptorHeap> heap;
    D3D12_GPU_DESCRIPTOR_HANDLE h_enc_srv{}, h_enc_u0{}, h_enc_u1{};
    D3D12_GPU_DESCRIPTOR_HANDLE h_dec_srv{}, h_dec_u0{};
    Stats st;
};


void DumpInfoQueue(ID3D12Device* dev) {
    ComPtr<ID3D12InfoQueue> iq;
    if (dev == nullptr || FAILED(dev->QueryInterface(IID_PPV_ARGS(&iq)))) { return; }
    const UINT64 n = iq->GetNumStoredMessages();
    for (UINT64 i = 0; i < n && i < 40ull; ++i) {
        SIZE_T len = 0;
        if (FAILED(iq->GetMessage(i, nullptr, &len)) || len == 0) { continue; }
        std::vector<char> buf(len);
        auto* msg = reinterpret_cast<D3D12_MESSAGE*>(buf.data());
        if (SUCCEEDED(iq->GetMessage(i, msg, &len))) {
            std::printf("[fr][d3d] %s\n", msg->pDescription);
        }
    }
    iq->ClearStoredMessages();
}

// ---------------------------------------------------------------- 根签名 / PSO

bool BuildRootSigs(Ctx& c, Stream& s, std::string& err) {
    {
        D3D12_DESCRIPTOR_RANGE r0{}, r1{}, r2{}, r3{}, r4{};
        r0.RangeType = D3D12_DESCRIPTOR_RANGE_TYPE_SRV; r0.NumDescriptors = 1; r0.BaseShaderRegister = 0;
        r1.RangeType = D3D12_DESCRIPTOR_RANGE_TYPE_UAV; r1.NumDescriptors = 1; r1.BaseShaderRegister = 0;
        r2.RangeType = D3D12_DESCRIPTOR_RANGE_TYPE_UAV; r2.NumDescriptors = 1; r2.BaseShaderRegister = 1;
        r3.RangeType = D3D12_DESCRIPTOR_RANGE_TYPE_SRV; r3.NumDescriptors = 1; r3.BaseShaderRegister = 1;
        r4.RangeType = D3D12_DESCRIPTOR_RANGE_TYPE_UAV; r4.NumDescriptors = 1; r4.BaseShaderRegister = 2;
        D3D12_ROOT_PARAMETER p[6]{};
        p[0].ParameterType = D3D12_ROOT_PARAMETER_TYPE_32BIT_CONSTANTS;
        p[0].Constants.Num32BitValues = 8;
        p[0].Constants.ShaderRegister = 0;
        p[0].ShaderVisibility = D3D12_SHADER_VISIBILITY_ALL;
        D3D12_DESCRIPTOR_RANGE* rr[5] = { &r0, &r1, &r2, &r3, &r4 };
        for (int i = 0; i < 5; ++i) {
            p[i + 1].ParameterType = D3D12_ROOT_PARAMETER_TYPE_DESCRIPTOR_TABLE;
            p[i + 1].DescriptorTable.NumDescriptorRanges = 1;
            p[i + 1].DescriptorTable.pDescriptorRanges = rr[i];
            p[i + 1].ShaderVisibility = D3D12_SHADER_VISIBILITY_ALL;
        }
        D3D12_ROOT_SIGNATURE_DESC rs{};
        rs.NumParameters = 6; rs.pParameters = p;
        ComPtr<ID3DBlob> blob, berr;
        if (FAILED(D3D12SerializeRootSignature(&rs, D3D_ROOT_SIGNATURE_VERSION_1, &blob, &berr))) {
            err = "serialize rs_enc";
            return false;
        }
        if (FAILED(c.dev->CreateRootSignature(0, blob->GetBufferPointer(), blob->GetBufferSize(),
                                              IID_PPV_ARGS(&s.rs_enc)))) {
            err = "create rs_enc";
            return false;
        }
    }
    {
        D3D12_DESCRIPTOR_RANGE r0{}, r2{};
        r0.RangeType = D3D12_DESCRIPTOR_RANGE_TYPE_SRV; r0.NumDescriptors = 1; r0.BaseShaderRegister = 0;
        r2.RangeType = D3D12_DESCRIPTOR_RANGE_TYPE_UAV; r2.NumDescriptors = 1; r2.BaseShaderRegister = 0;
        D3D12_ROOT_PARAMETER p[3]{};
        p[0].ParameterType = D3D12_ROOT_PARAMETER_TYPE_32BIT_CONSTANTS;
        p[0].Constants.Num32BitValues = 8;
        p[0].Constants.ShaderRegister = 0;
        p[0].ShaderVisibility = D3D12_SHADER_VISIBILITY_ALL;
        p[1].ParameterType = D3D12_ROOT_PARAMETER_TYPE_DESCRIPTOR_TABLE;
        p[1].DescriptorTable.NumDescriptorRanges = 1; p[1].DescriptorTable.pDescriptorRanges = &r0;
        p[1].ShaderVisibility = D3D12_SHADER_VISIBILITY_ALL;
        p[2].ParameterType = D3D12_ROOT_PARAMETER_TYPE_DESCRIPTOR_TABLE;
        p[2].DescriptorTable.NumDescriptorRanges = 1; p[2].DescriptorTable.pDescriptorRanges = &r2;
        p[2].ShaderVisibility = D3D12_SHADER_VISIBILITY_ALL;
        D3D12_ROOT_SIGNATURE_DESC rs{};
        rs.NumParameters = 3; rs.pParameters = p;
        ComPtr<ID3DBlob> blob, berr;
        if (FAILED(D3D12SerializeRootSignature(&rs, D3D_ROOT_SIGNATURE_VERSION_1, &blob, &berr))) {
            err = "serialize rs_dec";
            return false;
        }
        if (FAILED(c.dev->CreateRootSignature(0, blob->GetBufferPointer(), blob->GetBufferSize(),
                                              IID_PPV_ARGS(&s.rs_dec)))) {
            err = "create rs_dec";
            return false;
        }
    }
    return true;
}


bool g_depth_fp16 = false;   // ★ A：--depth-fp16（深度码字按 fp16 取整，解码端不变）
bool g_delta = false;        // ★ C：--delta（TILE_DELTA，无损同 tile 跳过）

bool BuildShaders(Ctx& c, Stream& s, const std::string& src, const std::string& dbg,
                  std::string& err) {
    D3D_SHADER_MACRO macros[6]{};
    int nm = 0;
    if (s.is_depth) { macros[nm].Name = "DEPTH32"; macros[nm].Definition = "1"; ++nm; }
    if (s.is_depth && g_depth_fp16) { macros[nm].Name = "DEPTH_FP16"; macros[nm].Definition = "1"; ++nm; }
    if (s.delta) { macros[nm].Name = "TILE_DELTA"; macros[nm].Definition = "1"; ++nm; }
    if (s.packed) { macros[nm].Name = "PACKED_WIRE"; macros[nm].Definition = "1"; ++nm; }
    macros[nm].Name = nullptr;
    ComPtr<ID3DBlob> enc, dec, e1, e2;
    const UINT flags = D3DCOMPILE_OPTIMIZATION_LEVEL3;
    auto compile = [&](const char* entry, const char* target, ComPtr<ID3DBlob>& out,
                       ComPtr<ID3DBlob>& err) -> bool {
        if (SUCCEEDED(D3DCompile(src.data(), src.size(), dbg.c_str(), macros, nullptr,
                                 entry, target, flags, 0, &out, &err))) { return true; }
        if (std::strcmp(target, "cs_6_0") == 0) {      // 退回 cs_5_0（老驱动/老编译器）
            err.Reset(); out.Reset();
            return SUCCEEDED(D3DCompile(src.data(), src.size(), dbg.c_str(), macros, nullptr,
                                        entry, "cs_5_0", flags, 0, &out, &err));
        }
        return false;
    };
    if (!compile(s.packed ? "EncodePacked" : "Encode", "cs_6_0", enc, e1)) {
        err = std::string("compile Encode: ") +
              (e1 ? static_cast<const char*>(e1->GetBufferPointer()) : "?");
        return false;
    }
    if (!compile(s.packed ? "DecodePacked" : "Decode", "cs_6_0", dec, e2)) {
        err = std::string("compile Decode: ") +
              (e2 ? static_cast<const char*>(e2->GetBufferPointer()) : "?");
        return false;
    }
    D3D12_COMPUTE_PIPELINE_STATE_DESC pd{};
    pd.pRootSignature = s.rs_enc.Get();
    pd.CS = { enc->GetBufferPointer(), enc->GetBufferSize() };
    if (FAILED(c.dev->CreateComputePipelineState(&pd, IID_PPV_ARGS(&s.pso_enc)))) {
        err = "pso_enc"; return false;
    }
    pd = {};
    pd.pRootSignature = s.rs_dec.Get();
    pd.CS = { dec->GetBufferPointer(), dec->GetBufferSize() };
    if (FAILED(c.dev->CreateComputePipelineState(&pd, IID_PPV_ARGS(&s.pso_dec)))) {
        err = "pso_dec"; return false;
    }
    D3D12_DESCRIPTOR_HEAP_DESC hd{};
    hd.Type = D3D12_DESCRIPTOR_HEAP_TYPE_CBV_SRV_UAV;
    hd.NumDescriptors = 16;
    hd.Flags = D3D12_DESCRIPTOR_HEAP_FLAG_SHADER_VISIBLE;
    if (FAILED(c.dev->CreateDescriptorHeap(&hd, IID_PPV_ARGS(&s.heap)))) {
        err = "heap"; return false;
    }
    const UINT inc = c.dev->GetDescriptorHandleIncrementSize(D3D12_DESCRIPTOR_HEAP_TYPE_CBV_SRV_UAV);
    D3D12_CPU_DESCRIPTOR_HANDLE cpu = s.heap->GetCPUDescriptorHandleForHeapStart();
    D3D12_GPU_DESCRIPTOR_HANDLE gpu = s.heap->GetGPUDescriptorHandleForHeapStart();
    auto at_c = [&](UINT i) { D3D12_CPU_DESCRIPTOR_HANDLE h = cpu;
                               h.ptr += static_cast<size_t>(i) * inc; return h; };
    auto at_g = [&](UINT i) { D3D12_GPU_DESCRIPTOR_HANDLE h = gpu;
                               h.ptr += static_cast<UINT64>(i) * inc; return h; };
    {
        D3D12_SHADER_RESOURCE_VIEW_DESC v{};
        v.Format = s.tex_fmt;
        v.ViewDimension = D3D12_SRV_DIMENSION_TEXTURE2D;
        v.Shader4ComponentMapping = D3D12_DEFAULT_SHADER_4_COMPONENT_MAPPING;
        v.Texture2D.MipLevels = 1;
        c.dev->CreateShaderResourceView(s.src.Get(), &v, at_c(0));
    }
    {
        // ★ §17.7：RAW UAV 必须 R32_TYPELESS + RAW flag
        D3D12_UNORDERED_ACCESS_VIEW_DESC v{};
        v.Format = DXGI_FORMAT_R32_TYPELESS;
        v.ViewDimension = D3D12_UAV_DIMENSION_BUFFER;
        v.Buffer.Flags = D3D12_BUFFER_UAV_FLAG_RAW;
        v.Buffer.NumElements = static_cast<UINT>(s.slot_bytes / 4ull);
        c.dev->CreateUnorderedAccessView(s.slot.Get(), nullptr, &v, at_c(1));
    }
    {
        D3D12_UNORDERED_ACCESS_VIEW_DESC v{};
        v.Format = DXGI_FORMAT_UNKNOWN;
        v.ViewDimension = D3D12_UAV_DIMENSION_BUFFER;
        v.Buffer.NumElements = s.tiles;
        v.Buffer.StructureByteStride = 4;
        c.dev->CreateUnorderedAccessView(s.tilelen.Get(), nullptr, &v, at_c(2));
    }
    {
        D3D12_SHADER_RESOURCE_VIEW_DESC v{};
        v.Format = DXGI_FORMAT_R32_TYPELESS;
        v.ViewDimension = D3D12_SRV_DIMENSION_BUFFER;
        v.Shader4ComponentMapping = D3D12_DEFAULT_SHADER_4_COMPONENT_MAPPING;
        v.Buffer.Flags = D3D12_BUFFER_SRV_FLAG_RAW;
        v.Buffer.NumElements = static_cast<UINT>(s.slot_bytes / 4ull);
        c.dev->CreateShaderResourceView(s.slot.Get(), &v, at_c(3));
    }
    {
        D3D12_UNORDERED_ACCESS_VIEW_DESC v{};
        v.Format = s.tex_fmt;
        v.ViewDimension = D3D12_UAV_DIMENSION_TEXTURE2D;
        c.dev->CreateUnorderedAccessView(s.dst.Get(), nullptr, &v, at_c(4));
    }
    s.h_enc_srv = at_g(0); s.h_enc_u0 = at_g(1); s.h_enc_u1 = at_g(2);
    s.h_dec_srv = at_g(3); s.h_dec_u0 = at_g(4);
    if (s.delta) {
        for (int i = 0; i < 2; ++i) {
            D3D12_SHADER_RESOURCE_VIEW_DESC sv{};
            sv.Format = s.tex_fmt;
            sv.ViewDimension = D3D12_SRV_DIMENSION_TEXTURE2D;
            sv.Shader4ComponentMapping = D3D12_DEFAULT_SHADER_4_COMPONENT_MAPPING;
            sv.Texture2D.MipLevels = 1;
            c.dev->CreateShaderResourceView(s.prev[i].Get(), &sv, at_c(5 + i));
            D3D12_UNORDERED_ACCESS_VIEW_DESC uv{};
            uv.Format = s.tex_fmt;
            uv.ViewDimension = D3D12_UAV_DIMENSION_TEXTURE2D;
            c.dev->CreateUnorderedAccessView(s.prev[i].Get(), nullptr, &uv, at_c(7 + i));
            s.h_prev_srv[i] = at_g(5 + i);
            s.h_prev_uav[i] = at_g(7 + i);
        }
    }
    return true;
}


uint32_t g_slot_words = 258u;   // ★ 默认 258：worst case 是 257 words（4+256*4 = 1028B），264 是旧值

struct Args {
    std::string manifest, shader, json;
    int frames = 16, warmup = 4;
    uint32_t vendor = 0;
    bool do_mv = true, do_dp = true;
    bool verify = true;
    bool packed = false;   // ★ 2026-12-14：EncodePacked/DecodePacked 紧凑线格式
    bool depth_fp16 = false;   // ★ 2026-12-14：DepthFp16（深度按 f16 精度编码）
    bool delta = false;        // ★ 2026-12-14：TILE_DELTA（与上一帧同 tile 跳过，无损）
};

// ★ 2026-12-14（packed）：清零 header 的 word0（atomic 计数器）。
//   用 COMMON 作为槽状态：D3D12 buffer 可从 COMMON 自动提升到 COPY/UAV/SRV。
static void ZeroPackedHeader(Stream& s, ID3D12GraphicsCommandList* l) {
    if (!s.packed || s.zero == nullptr) { return; }
    Bar(l, s.slot.Get(), D3D12_RESOURCE_STATE_COMMON, D3D12_RESOURCE_STATE_COPY_DEST);
    l->CopyBufferRegion(s.slot.Get(), 0, s.zero.Get(), 0, 16);
    Bar(l, s.slot.Get(), D3D12_RESOURCE_STATE_COPY_DEST, D3D12_RESOURCE_STATE_COMMON);
}

// 一帧的完整往返 + 逐字节比对（用于"码流是否正确"这一条硬结论）
bool VerifyOne(Ctx& c, Stream& s, const std::vector<uint8_t>& raw) {
    ComPtr<ID3D12CommandAllocator> alloc;
    ComPtr<ID3D12GraphicsCommandList> list;
    if (FAILED(c.dev->CreateCommandAllocator(D3D12_COMMAND_LIST_TYPE_DIRECT, IID_PPV_ARGS(&alloc))) ||
        FAILED(c.dev->CreateCommandList(0, D3D12_COMMAND_LIST_TYPE_DIRECT, alloc.Get(), nullptr,
                                        IID_PPV_ARGS(&list)))) {
        return false;
    }
    const UINT pitch = Align256(s.w * s.bpp);
    ComPtr<ID3D12Resource> drb = MakeBuffer(c.dev.Get(), static_cast<uint64_t>(pitch) * s.h,
                                            D3D12_HEAP_TYPE_READBACK,
                                            D3D12_RESOURCE_STATE_COPY_DEST,
                                            D3D12_RESOURCE_FLAG_NONE);
    if (drb == nullptr) { return false; }
    std::vector<ComPtr<ID3D12Resource>> keep;
    Bar(list.Get(), s.src.Get(), D3D12_RESOURCE_STATE_NON_PIXEL_SHADER_RESOURCE,
        D3D12_RESOURCE_STATE_COPY_DEST);
    (void)UploadTex(c.dev.Get(), list.Get(), s.src.Get(), raw, s.w, s.h, s.bpp, &keep);
    Bar(list.Get(), s.src.Get(), D3D12_RESOURCE_STATE_COPY_DEST,
        D3D12_RESOURCE_STATE_NON_PIXEL_SHADER_RESOURCE);
    ZeroPackedHeader(s, list.Get());
    if (s.delta) {
        Bar(list.Get(), s.prev[1].Get(), D3D12_RESOURCE_STATE_NON_PIXEL_SHADER_RESOURCE,
            D3D12_RESOURCE_STATE_UNORDERED_ACCESS);
    }
    const uint32_t cb[8] = { s.w, s.h, 1u, s.tilesX, s.tilesY, s.slot_words, 0u, 0u };
    list->SetDescriptorHeaps(1, s.heap.GetAddressOf());
    list->SetComputeRootSignature(s.rs_enc.Get());
    list->SetPipelineState(s.pso_enc.Get());
    list->SetComputeRoot32BitConstants(0, 8, cb, 0);
    list->SetComputeRootDescriptorTable(1, s.h_enc_srv);
    list->SetComputeRootDescriptorTable(2, s.h_enc_u0);
    list->SetComputeRootDescriptorTable(3, s.h_enc_u1);
    if (s.delta) {
        list->SetComputeRootDescriptorTable(4, s.h_prev_srv[0]);
        list->SetComputeRootDescriptorTable(5, s.h_prev_uav[1]);
    }
    list->Dispatch(s.tiles, 1u, 1u);
    UavBar(list.Get(), s.slot.Get());
    UavBar(list.Get(), s.tilelen.Get());
    if (s.delta) {
        UavBar(list.Get(), s.prev[1].Get());
        Bar(list.Get(), s.prev[1].Get(), D3D12_RESOURCE_STATE_UNORDERED_ACCESS,
            D3D12_RESOURCE_STATE_NON_PIXEL_SHADER_RESOURCE);
    }
    list->SetComputeRootSignature(s.rs_dec.Get());
    list->SetPipelineState(s.pso_dec.Get());
    list->SetComputeRoot32BitConstants(0, 8, cb, 0);
    list->SetComputeRootDescriptorTable(1, s.h_dec_srv);
    list->SetComputeRootDescriptorTable(2, s.h_dec_u0);
    list->Dispatch(s.tiles, 1u, 1u);
    Bar(list.Get(), s.dst.Get(), D3D12_RESOURCE_STATE_UNORDERED_ACCESS,
        D3D12_RESOURCE_STATE_COPY_SOURCE);
    D3D12_TEXTURE_COPY_LOCATION d{};
    d.pResource = drb.Get();
    d.Type = D3D12_TEXTURE_COPY_TYPE_PLACED_FOOTPRINT;
    d.PlacedFootprint.Footprint.Format = s.tex_fmt;
    d.PlacedFootprint.Footprint.Width = s.w;
    d.PlacedFootprint.Footprint.Height = s.h;
    d.PlacedFootprint.Footprint.Depth = 1;
    d.PlacedFootprint.Footprint.RowPitch = pitch;
    D3D12_TEXTURE_COPY_LOCATION sct{};
    sct.pResource = s.dst.Get();
    sct.Type = D3D12_TEXTURE_COPY_TYPE_SUBRESOURCE_INDEX;
    sct.SubresourceIndex = 0;
    list->CopyTextureRegion(&d, 0, 0, 0, &sct, nullptr);
    Bar(list.Get(), s.dst.Get(), D3D12_RESOURCE_STATE_COPY_SOURCE,
        D3D12_RESOURCE_STATE_UNORDERED_ACCESS);
    // 探针：把 slot 开头 16 字节读回，确认 encoder 到底写没写
    ComPtr<ID3D12Resource> prb = MakeBuffer(c.dev.Get(), 32, D3D12_HEAP_TYPE_READBACK,
                                            D3D12_RESOURCE_STATE_COPY_DEST,
                                            D3D12_RESOURCE_FLAG_NONE);
    if (prb != nullptr) { list->CopyBufferRegion(prb.Get(), 0, s.slot.Get(), 0, 16); }
    if (FAILED(list->Close())) { DumpInfoQueue(c.dev.Get()); return false; }
    ID3D12CommandList* ls[1] = { list.Get() };
    c.q->ExecuteCommandLists(1, ls);
    ++c.val;
    (void)c.q->Signal(c.fence.Get(), c.val);
    if (c.fence->GetCompletedValue() < c.val) {
        (void)c.fence->SetEventOnCompletion(c.val, c.ev);
        (void)WaitForSingleObject(c.ev, 20000u);
    }
    keep.clear();          // ★ GPU 已完成，上传缓冲可以释放
    void* p = nullptr;
    if (FAILED(drb->Map(0, nullptr, &p)) || p == nullptr) { return false; }
    const size_t row = static_cast<size_t>(s.w) * s.bpp;
    uint64_t maxd = 0ull, nbad = 0ull;
    for (uint32_t y = 0; y < s.h; ++y) {
        const uint8_t* got = static_cast<const uint8_t*>(p) + static_cast<size_t>(pitch) * y;
        const uint8_t* want = raw.data() + row * y;
        for (size_t x = 0; x < row; ++x) {
            const int diff = static_cast<int>(got[x]) - static_cast<int>(want[x]);
            const uint32_t ad = static_cast<uint32_t>(diff < 0 ? -diff : diff);
            if (ad != 0u) { ++nbad; if (ad > maxd) { maxd = ad; } }
        }
    }
    {
        const uint32_t* g0 = static_cast<const uint32_t*>(p);
        const uint32_t* w0 = reinterpret_cast<const uint32_t*>(raw.data());
        std::printf("[fr] px0 got=%08X want=%08X | px1 got=%08X want=%08X | px2 got=%08X want=%08X\n",
                    g0[0], w0[0], g0[1], w0[1], g0[2], w0[2]);
    }
    drb->Unmap(0, nullptr);
    if (prb != nullptr) {
        void* hp = nullptr;
        if (SUCCEEDED(prb->Map(0, nullptr, &hp)) && hp != nullptr) {
            const uint32_t* hw = static_cast<const uint32_t*>(hp);
            std::printf("[fr] probe slot=%08X %08X tilelen=%u %u %u %u\n",
                        hw[0], hw[1], hw[4], hw[5], hw[6], hw[7]);
            prb->Unmap(0, nullptr);
        }
    }
    s.st.maxdiff = maxd;
    s.st.diff_bytes = nbad;
    s.st.frames_exact = (nbad == 0ull) ? 1u : 0u;
    return true;
}


// ★ C（TILE_DELTA）：多帧顺序验证 —— 第 i 帧的 encode 用第 i-1 帧作 prev，decode 写进
//   持久 dst（delta tile 跳过写 → 保留上一帧），逐帧与 raw[i] 逐字节比对（应完全 bit-exact）。
bool VerifySeq(Ctx& c, Stream& s, const std::vector<FrameIn>& man, bool is_depth) {
    ComPtr<ID3D12CommandAllocator> alloc;
    ComPtr<ID3D12GraphicsCommandList> list;
    if (FAILED(c.dev->CreateCommandAllocator(D3D12_COMMAND_LIST_TYPE_DIRECT, IID_PPV_ARGS(&alloc))) ||
        FAILED(c.dev->CreateCommandList(0, D3D12_COMMAND_LIST_TYPE_DIRECT, alloc.Get(), nullptr,
                                        IID_PPV_ARGS(&list)))) {
        return false;
    }
    (void)list->Close();   // CreateCommandList 返回的是 open list；下面每帧 Reset 前必须先关
    const UINT pitch = Align256(s.w * s.bpp);
    ComPtr<ID3D12Resource> drb = MakeBuffer(c.dev.Get(), static_cast<uint64_t>(pitch) * s.h,
                                            D3D12_HEAP_TYPE_READBACK,
                                            D3D12_RESOURCE_STATE_COPY_DEST,
                                            D3D12_RESOURCE_FLAG_NONE);
    if (drb == nullptr) { return false; }
    uint32_t prev_cur = 0u;
    bool prev_valid = false;
    uint64_t maxd = 0ull, nbad_tot = 0ull;
    const uint32_t nseq = static_cast<uint32_t>(man.size());
    uint32_t checked = 0u;
    for (uint32_t fi = 0u; fi < nseq; ++fi) {
        const std::string& pth = is_depth ? man[fi].dp_path : man[fi].mv_path;
        std::vector<uint8_t> raw;
        if (!ReadFileVec(pth, raw)) { break; }
        (void)alloc->Reset();
        if (FAILED(list->Reset(alloc.Get(), nullptr))) { return false; }
        Bar(list.Get(), s.src.Get(), D3D12_RESOURCE_STATE_NON_PIXEL_SHADER_RESOURCE,
            D3D12_RESOURCE_STATE_COPY_DEST);
        std::vector<ComPtr<ID3D12Resource>> keep;
        (void)UploadTex(c.dev.Get(), list.Get(), s.src.Get(), raw, s.w, s.h, s.bpp, &keep);
        Bar(list.Get(), s.src.Get(), D3D12_RESOURCE_STATE_COPY_DEST,
            D3D12_RESOURCE_STATE_NON_PIXEL_SHADER_RESOURCE);
        const uint32_t nc = prev_cur ^ 1u;
        Bar(list.Get(), s.prev[nc].Get(), D3D12_RESOURCE_STATE_NON_PIXEL_SHADER_RESOURCE,
            D3D12_RESOURCE_STATE_UNORDERED_ACCESS);
        const uint32_t cb[8] = { s.w, s.h, 1u, s.tilesX, s.tilesY, s.slot_words,
                                 prev_valid ? 1u : 0u, 0u };
        list->SetDescriptorHeaps(1, s.heap.GetAddressOf());
        list->SetComputeRootSignature(s.rs_enc.Get());
        list->SetPipelineState(s.pso_enc.Get());
        list->SetComputeRoot32BitConstants(0, 8, cb, 0);
        list->SetComputeRootDescriptorTable(1, s.h_enc_srv);
        list->SetComputeRootDescriptorTable(2, s.h_enc_u0);
        list->SetComputeRootDescriptorTable(3, s.h_enc_u1);
        list->SetComputeRootDescriptorTable(4, s.h_prev_srv[prev_cur]);
        list->SetComputeRootDescriptorTable(5, s.h_prev_uav[nc]);
        list->Dispatch(s.tiles, 1u, 1u);
        UavBar(list.Get(), s.slot.Get());
        UavBar(list.Get(), s.tilelen.Get());
        UavBar(list.Get(), s.prev[nc].Get());
        Bar(list.Get(), s.prev[nc].Get(), D3D12_RESOURCE_STATE_UNORDERED_ACCESS,
            D3D12_RESOURCE_STATE_NON_PIXEL_SHADER_RESOURCE);
        list->SetComputeRootSignature(s.rs_dec.Get());
        list->SetPipelineState(s.pso_dec.Get());
        list->SetComputeRoot32BitConstants(0, 8, cb, 0);
        list->SetComputeRootDescriptorTable(1, s.h_dec_srv);
        list->SetComputeRootDescriptorTable(2, s.h_dec_u0);
        list->Dispatch(s.tiles, 1u, 1u);
        Bar(list.Get(), s.dst.Get(), D3D12_RESOURCE_STATE_UNORDERED_ACCESS,
            D3D12_RESOURCE_STATE_COPY_SOURCE);
        D3D12_TEXTURE_COPY_LOCATION d{};
        d.pResource = drb.Get();
        d.Type = D3D12_TEXTURE_COPY_TYPE_PLACED_FOOTPRINT;
        d.PlacedFootprint.Footprint.Format = s.tex_fmt;
        d.PlacedFootprint.Footprint.Width = s.w;
        d.PlacedFootprint.Footprint.Height = s.h;
        d.PlacedFootprint.Footprint.Depth = 1;
        d.PlacedFootprint.Footprint.RowPitch = pitch;
        D3D12_TEXTURE_COPY_LOCATION sct{};
        sct.pResource = s.dst.Get();
        sct.Type = D3D12_TEXTURE_COPY_TYPE_SUBRESOURCE_INDEX;
        sct.SubresourceIndex = 0;
        list->CopyTextureRegion(&d, 0, 0, 0, &sct, nullptr);
        Bar(list.Get(), s.dst.Get(), D3D12_RESOURCE_STATE_COPY_SOURCE,
            D3D12_RESOURCE_STATE_UNORDERED_ACCESS);
        if (FAILED(list->Close())) { DumpInfoQueue(c.dev.Get()); return false; }
        ID3D12CommandList* ls[1] = { list.Get() };
        c.q->ExecuteCommandLists(1, ls);
        ++c.val;
        (void)c.q->Signal(c.fence.Get(), c.val);
        if (c.fence->GetCompletedValue() < c.val) {
            (void)c.fence->SetEventOnCompletion(c.val, c.ev);
            (void)WaitForSingleObject(c.ev, 20000u);
        }
        keep.clear();
        void* p = nullptr;
        if (FAILED(drb->Map(0, nullptr, &p)) || p == nullptr) { return false; }
        const size_t row = static_cast<size_t>(s.w) * s.bpp;
        uint64_t nbad = 0ull;
        for (uint32_t y = 0; y < s.h; ++y) {
            const uint8_t* got = static_cast<const uint8_t*>(p) + static_cast<size_t>(pitch) * y;
            const uint8_t* want = raw.data() + row * y;
            for (size_t x = 0; x < row; ++x) {
                const int diff = static_cast<int>(got[x]) - static_cast<int>(want[x]);
                const uint32_t ad = static_cast<uint32_t>(diff < 0 ? -diff : diff);
                if (ad != 0u) { ++nbad; if (ad > maxd) { maxd = ad; } }
            }
        }
        drb->Unmap(0, nullptr);
        nbad_tot += nbad;
        if (nbad == 0ull) { ++s.st.frames_exact; }
        prev_cur = nc;
        prev_valid = true;
        ++checked;
    }
    s.st.maxdiff = maxd;
    s.st.diff_bytes = nbad_tot;
    std::printf("[fr] delta verify: frames=%u exact=%u maxdiff=%llu diff_bytes=%llu\n",
                checked, s.st.frames_exact, static_cast<unsigned long long>(maxd),
                static_cast<unsigned long long>(nbad_tot));
    return checked > 0u;
}

// 计时循环：每帧 encode+decode，时间戳按 4 槽环延迟读取；TileLen 统计压缩比
bool TimeStream(Ctx& c, Stream& s, const std::vector<FrameIn>& man,
                const std::vector<std::vector<uint8_t>>& raw, const Args& a) {
    const uint32_t kRing = 4;
    // ★ 每环槽一套 allocator/list —— 单个 allocator 在上一批未完成时 Reset 会 Close 失败
    ComPtr<ID3D12CommandAllocator> allocs[kRing];
    ComPtr<ID3D12GraphicsCommandList> lists[kRing];
    for (uint32_t i = 0; i < kRing; ++i) {
        if (FAILED(c.dev->CreateCommandAllocator(D3D12_COMMAND_LIST_TYPE_DIRECT,
                                                 IID_PPV_ARGS(&allocs[i]))) ||
            FAILED(c.dev->CreateCommandList(0, D3D12_COMMAND_LIST_TYPE_DIRECT, allocs[i].Get(),
                                            nullptr, IID_PPV_ARGS(&lists[i])))) {
            return false;
        }
        (void)lists[i]->Close();
    }
    ComPtr<ID3D12QueryHeap> qh;
    D3D12_QUERY_HEAP_DESC hd{};
    hd.Type = D3D12_QUERY_HEAP_TYPE_TIMESTAMP;
    hd.Count = 4u * kRing;
    if (FAILED(c.dev->CreateQueryHeap(&hd, IID_PPV_ARGS(&qh)))) { return false; }
    ComPtr<ID3D12Resource> qrb = MakeBuffer(c.dev.Get(), 8ull * 4ull * kRing,
                                            D3D12_HEAP_TYPE_READBACK,
                                            D3D12_RESOURCE_STATE_COPY_DEST,
                                            D3D12_RESOURCE_FLAG_NONE);
    if (qrb == nullptr) { return false; }
    uint64_t freq = 0;
    (void)c.q->GetTimestampFrequency(&freq);
    std::vector<ComPtr<ID3D12Resource>> tlrb(kRing);
    std::vector<ComPtr<ID3D12Resource>> hrb(kRing);
    for (uint32_t i = 0; i < kRing; ++i) {
        tlrb[i] = MakeBuffer(c.dev.Get(), 4ull * s.tiles, D3D12_HEAP_TYPE_READBACK,
                             D3D12_RESOURCE_STATE_COPY_DEST, D3D12_RESOURCE_FLAG_NONE);
        if (tlrb[i] == nullptr) { return false; }
        if (s.packed) {
            hrb[i] = MakeBuffer(c.dev.Get(), 32ull, D3D12_HEAP_TYPE_READBACK,
                                D3D12_RESOURCE_STATE_COPY_DEST, D3D12_RESOURCE_FLAG_NONE);
            if (hrb[i] == nullptr) { return false; }
        }
    }
    bool pending[kRing] = {};
    uint32_t prev_cur = 0u;
    bool prev_valid = false;
    uint64_t pval[kRing] = {};
    std::vector<ComPtr<ID3D12Resource>> keep[kRing];   // ★ 每槽的上传缓冲，drain 时释放
    const uint32_t nfr = static_cast<uint32_t>(man.size());
    const int total = a.warmup + a.frames;

    auto drain_slot = [&](uint32_t slot) {
        if (!pending[slot]) { return; }
        void* qp = nullptr;
        double enc = 0.0, dec = 0.0;
        if (SUCCEEDED(qrb->Map(0, nullptr, &qp)) && qp != nullptr) {
            const uint64_t* ts = reinterpret_cast<const uint64_t*>(
                static_cast<const uint8_t*>(qp) + 32ull * slot);
            if (freq != 0ull && ts[1] > ts[0]) {
                enc = static_cast<double>(ts[1] - ts[0]) * 1000.0 / static_cast<double>(freq);
            }
            if (freq != 0ull && ts[3] > ts[2]) {
                dec = static_cast<double>(ts[3] - ts[2]) * 1000.0 / static_cast<double>(freq);
            }
            qrb->Unmap(0, nullptr);
        }
        void* tp = nullptr;
        uint64_t coded = 0ull;
        uint32_t escape = 0u;
        if (s.packed) {
            // packed：真实 coded 字节 = 16B header + 8B/tile 表 + total_words*4
            void* hp = nullptr;
            if (SUCCEEDED(hrb[slot]->Map(0, nullptr, &hp)) && hp != nullptr) {
                const uint32_t total = *static_cast<const uint32_t*>(hp);
                coded = 16ull + 8ull * s.tiles + static_cast<uint64_t>(total) * 4ull;
                hrb[slot]->Unmap(0, nullptr);
            }
        } else if (SUCCEEDED(tlrb[slot]->Map(0, nullptr, &tp)) && tp != nullptr) {
            const uint32_t* tl = static_cast<const uint32_t*>(tp);
            for (uint32_t i = 0; i < s.tiles; ++i) {
                coded += tl[i];
                if (tl[i] >= 1024u) { ++escape; }
            }
            tlrb[slot]->Unmap(0, nullptr);
        }
        s.st.enc_ms.push_back(enc);
        s.st.dec_ms.push_back(dec);
        s.st.coded_mb.push_back(static_cast<double>(coded) / (1024.0 * 1024.0));
        const double rawb = static_cast<double>(s.w) * s.h * s.bpp;
        s.st.ratio.push_back(coded > 0ull ? rawb / static_cast<double>(coded) : 0.0);
        s.st.occupancy.push_back(static_cast<double>(coded) / static_cast<double>(s.slot_bytes));
        keep[slot].clear();     // ★ 该槽已完成，上传缓冲可以释放
        s.st.tile_total += s.tiles;
        s.st.escape_tiles += escape;
        ++s.st.frames;
        pending[slot] = false;
    };


    for (int it = 0; it < total; ++it) {
        const uint32_t slot = static_cast<uint32_t>(it) % kRing;
        if (pval[slot] != 0ull && c.fence->GetCompletedValue() < pval[slot]) {
            (void)c.fence->SetEventOnCompletion(pval[slot], c.ev);
            (void)WaitForSingleObject(c.ev, 20000u);
        }
        drain_slot(slot);          // 该槽上一批已完成 ⇒ 读时间戳 / TileLen（不 stall）
        const uint32_t fi = static_cast<uint32_t>(it) % nfr;
        ID3D12GraphicsCommandList* list = lists[slot].Get();
        (void)allocs[slot]->Reset();
        if (FAILED(lists[slot]->Reset(allocs[slot].Get(), nullptr))) { DumpInfoQueue(c.dev.Get()); return false; }
        Bar(list, s.src.Get(), D3D12_RESOURCE_STATE_NON_PIXEL_SHADER_RESOURCE,
            D3D12_RESOURCE_STATE_COPY_DEST);
        (void)UploadTex(c.dev.Get(), list, s.src.Get(), raw[fi], s.w, s.h, s.bpp, &keep[slot]);
        Bar(list, s.src.Get(), D3D12_RESOURCE_STATE_COPY_DEST,
            D3D12_RESOURCE_STATE_NON_PIXEL_SHADER_RESOURCE);
        ZeroPackedHeader(s, list);
        if (s.delta) {
            const uint32_t nc = prev_cur ^ 1u;
            Bar(list, s.prev[nc].Get(), D3D12_RESOURCE_STATE_NON_PIXEL_SHADER_RESOURCE,
                D3D12_RESOURCE_STATE_UNORDERED_ACCESS);
        }
        const uint32_t cb[8] = { s.w, s.h, 1u, s.tilesX, s.tilesY, s.slot_words,
                                 (s.delta && prev_valid) ? 1u : 0u, 0u };
        list->SetDescriptorHeaps(1, s.heap.GetAddressOf());
        list->SetComputeRootSignature(s.rs_enc.Get());
        list->SetPipelineState(s.pso_enc.Get());
        list->SetComputeRoot32BitConstants(0, 8, cb, 0);
        list->SetComputeRootDescriptorTable(1, s.h_enc_srv);
        list->SetComputeRootDescriptorTable(2, s.h_enc_u0);
        list->SetComputeRootDescriptorTable(3, s.h_enc_u1);
        if (s.delta) {
            list->SetComputeRootDescriptorTable(4, s.h_prev_srv[prev_cur]);
            list->SetComputeRootDescriptorTable(5, s.h_prev_uav[prev_cur ^ 1u]);
        }
        list->EndQuery(qh.Get(), D3D12_QUERY_TYPE_TIMESTAMP, slot * 4u + 0u);
        list->Dispatch(s.tiles, 1u, 1u);
        list->EndQuery(qh.Get(), D3D12_QUERY_TYPE_TIMESTAMP, slot * 4u + 1u);
        UavBar(list, s.slot.Get());
        UavBar(list, s.tilelen.Get());
        if (s.delta) {
            const uint32_t nc = prev_cur ^ 1u;
            UavBar(list, s.prev[nc].Get());
            Bar(list, s.prev[nc].Get(), D3D12_RESOURCE_STATE_UNORDERED_ACCESS,
                D3D12_RESOURCE_STATE_NON_PIXEL_SHADER_RESOURCE);
            prev_cur = nc;
            prev_valid = true;
        }
        list->CopyBufferRegion(tlrb[slot].Get(), 0, s.tilelen.Get(), 0, 4ull * s.tiles);
        if (s.packed) { list->CopyBufferRegion(hrb[slot].Get(), 0, s.slot.Get(), 0, 16); }
        list->SetComputeRootSignature(s.rs_dec.Get());
        list->SetPipelineState(s.pso_dec.Get());
        list->SetComputeRoot32BitConstants(0, 8, cb, 0);
        list->SetComputeRootDescriptorTable(1, s.h_dec_srv);
        list->SetComputeRootDescriptorTable(2, s.h_dec_u0);
        list->EndQuery(qh.Get(), D3D12_QUERY_TYPE_TIMESTAMP, slot * 4u + 2u);
        list->Dispatch(s.tiles, 1u, 1u);
        list->EndQuery(qh.Get(), D3D12_QUERY_TYPE_TIMESTAMP, slot * 4u + 3u);
        list->ResolveQueryData(qh.Get(), D3D12_QUERY_TYPE_TIMESTAMP, slot * 4u, 4u,
                               qrb.Get(), 32ull * slot);
        if (FAILED(list->Close())) { DumpInfoQueue(c.dev.Get()); return false; }
        ID3D12CommandList* ls[1] = { list };
        c.q->ExecuteCommandLists(1, ls);
        ++c.val;
        (void)c.q->Signal(c.fence.Get(), c.val);
        pval[slot] = c.val;
        pending[slot] = true;
    }
    for (uint32_t i = 0; i < kRing; ++i) {
        if (pval[i] != 0ull && c.fence->GetCompletedValue() < pval[i]) {
            (void)c.fence->SetEventOnCompletion(pval[i], c.ev);
            (void)WaitForSingleObject(c.ev, 20000u);
        }
        drain_slot(i);
    }
    return true;
}


// ---------------------------------------------------------------- main

bool ParseArgs(int argc, char** argv, Args& a) {
    for (int i = 1; i < argc; ++i) {
        const std::string s = argv[i];
        auto nxt = [&]() -> std::string { return (i + 1 < argc) ? std::string(argv[++i]) : std::string(); };
        if (s == "--manifest") { a.manifest = nxt(); }
        else if (s == "--shader") { a.shader = nxt(); }
        else if (s == "--json") { a.json = nxt(); }
        else if (s == "--frames") { a.frames = std::atoi(nxt().c_str()); }
        else if (s == "--warmup") { a.warmup = std::atoi(nxt().c_str()); }
        else if (s == "--vendor") { a.vendor = static_cast<uint32_t>(std::strtoul(nxt().c_str(), nullptr, 0)); }
        else if (s == "--no-verify") { a.verify = false; }
        else if (s == "--packed") { a.packed = true; }
        else if (s == "--depth-fp16") { a.depth_fp16 = true; }
        else if (s == "--delta") { a.delta = true; }
        else if (s == "--slot-words") { g_slot_words = static_cast<uint32_t>(std::atoi(nxt().c_str())); }
        else if (s == "--streams") {
            const std::string v = nxt();
            a.do_mv = (v.find("mv") != std::string::npos);
            a.do_dp = (v.find("depth") != std::string::npos) || (v.find("dp") != std::string::npos);
        } else {
            std::printf("[fr] 未知参数 %s\n", s.c_str());
            return false;
        }
    }
    return !a.manifest.empty();
}

void PrintStats(const Stream& s, const std::wstring& adapter) {
    const Pct r = Percentiles(s.st.ratio);
    const Pct cm = Percentiles(s.st.coded_mb);
    const Pct oc = Percentiles(s.st.occupancy);
    const Pct en = Percentiles(s.st.enc_ms);
    const Pct de = Percentiles(s.st.dec_ms);
    std::printf("[fr] stream=%s %ux%u tiles=%u slot=%.1fMB adapter=%ls\n",
                s.name.c_str(), s.w, s.h, s.tiles,
                static_cast<double>(s.slot_bytes) / (1024.0 * 1024.0), adapter.c_str());
    std::printf("     frames=%u raw=%.2fMB\n", s.st.frames,
                static_cast<double>(s.w) * s.h * s.bpp / (1024.0 * 1024.0));
    std::printf("     ratio   p5=%.3f p50=%.3f p95=%.3f min=%.3f max=%.3f\n",
                r.p5, r.p50, r.p95, r.mn, r.mx);
    std::printf("     coded   p5=%.2f p50=%.2f p95=%.2f MB  occupancy p50=%.1f%%\n",
                cm.p5, cm.p50, cm.p95, oc.p50 * 100.0);
    std::printf("     encode  p50=%.3f p95=%.3f max=%.3f ms\n", en.p50, en.p95, en.mx);
    std::printf("     decode  p50=%.3f p95=%.3f max=%.3f ms\n", de.p50, de.p95, de.mx);
    const double esc = (s.st.tile_total != 0u)
        ? 100.0 * static_cast<double>(s.st.escape_tiles) / static_cast<double>(s.st.tile_total) : 0.0;
    std::printf("     tiles   escape(>=1024B)=%.2f%% (%u/%u)\n",
                esc, s.st.escape_tiles, s.st.tile_total);
    const bool fp16_depth = s.is_depth && g_depth_fp16;
    std::printf("     bitexact maxdiff=%llu diff_bytes=%llu %s\n",
                static_cast<unsigned long long>(s.st.maxdiff),
                static_cast<unsigned long long>(s.st.diff_bytes),
                (s.st.diff_bytes == 0ull) ? "(BIT-EXACT)"
                : (fp16_depth ? "(expected: depth-fp16 rounds through f16)" : "(MISMATCH!)"));
    std::printf("\n");
}

bool SetupStream(Ctx& c, Stream& s, const std::string& shaderSrc, std::string& err,
                 bool packed = false) {
    s.tilesX = (s.w + 31u) / 32u;
    s.tilesY = (s.h + 7u) / 8u;
    s.tiles = s.tilesX * s.tilesY;
    s.slot_words = g_slot_words;
    s.packed = packed;
    uint64_t slotRaw = static_cast<uint64_t>(s.tiles) * s.slot_words * 4ull;
    if (packed) {
        // packed 线格式：16B header + 8B/tile(off/len) + 数据（最坏 tiles*258 words）
        slotRaw += 16ull + 8ull * s.tiles + 512ull;
    }
    s.slot_bytes = (slotRaw + 65535ull) & ~65535ull;
    s.src = MakeTex2D(c.dev.Get(), s.w, s.h, s.tex_fmt,
                      D3D12_RESOURCE_STATE_NON_PIXEL_SHADER_RESOURCE,
                      D3D12_RESOURCE_FLAG_NONE);
    s.dst = MakeTex2D(c.dev.Get(), s.w, s.h, s.tex_fmt,
                      D3D12_RESOURCE_STATE_UNORDERED_ACCESS,
                      D3D12_RESOURCE_FLAG_ALLOW_UNORDERED_ACCESS);
    s.slot = MakeBuffer(c.dev.Get(), s.slot_bytes, D3D12_HEAP_TYPE_DEFAULT,
                        D3D12_RESOURCE_STATE_COMMON,
                        D3D12_RESOURCE_FLAG_ALLOW_UNORDERED_ACCESS);
    s.tilelen = MakeBuffer(c.dev.Get(), 4ull * s.tiles, D3D12_HEAP_TYPE_DEFAULT,
                           D3D12_RESOURCE_STATE_COMMON,
                           D3D12_RESOURCE_FLAG_ALLOW_UNORDERED_ACCESS);
    if (g_delta) {
        s.delta = true;
        for (int i = 0; i < 2; ++i) {
            s.prev[i] = MakeTex2D(c.dev.Get(), s.w, s.h, s.tex_fmt,
                                  D3D12_RESOURCE_STATE_NON_PIXEL_SHADER_RESOURCE,
                                  D3D12_RESOURCE_FLAG_ALLOW_UNORDERED_ACCESS);
        }
    }
    if (packed) {
        s.zero = MakeBuffer(c.dev.Get(), 64ull, D3D12_HEAP_TYPE_UPLOAD,
                            D3D12_RESOURCE_STATE_GENERIC_READ, D3D12_RESOURCE_FLAG_NONE);
        if (s.zero != nullptr) {
            void* p = nullptr;
            const D3D12_RANGE rr{ 0, 64 };
            if (SUCCEEDED(s.zero->Map(0, &rr, &p)) && p != nullptr) {
                std::memset(p, 0, 64);
                s.zero->Unmap(0, nullptr);
            }
        }
    }
    if (s.src == nullptr || s.dst == nullptr || s.slot == nullptr || s.tilelen == nullptr ||
        (packed && s.zero == nullptr) ||
        (s.delta && (s.prev[0] == nullptr || s.prev[1] == nullptr))) {
        err = "resource";
        return false;
    }
    if (!BuildRootSigs(c, s, err)) { return false; }
    return BuildShaders(c, s, shaderSrc, s.is_depth ? "fr_codec(depth)" : "fr_codec(mv)", err);
}

}  // namespace


int main(int argc, char** argv) {
    (void)SetConsoleOutputCP(CP_UTF8);
    Args a;
    if (!ParseArgs(argc, argv, a)) {
        std::printf("usage: fr_codec_bench --manifest frames.txt [--shader fr_codec.hlsl]\n"
                    "                      [--frames 16] [--warmup 4] [--vendor 0x1002]\n"
                    "                      [--streams mv,depth] [--no-verify]\n");
        return 2;
    }
    if (a.shader.empty()) { a.shader = "fr_codec.hlsl"; }
    g_depth_fp16 = a.depth_fp16;
    g_delta = a.delta;
    const std::string shaderSrc = ReadText(a.shader);
    if (shaderSrc.empty()) {
        std::printf("[fr] 读不到 shader: %s\n", a.shader.c_str());
        return 2;
    }
    std::vector<FrameIn> man;
    if (!LoadManifest(a.manifest, man)) {
        std::printf("[fr] manifest 解析失败: %s\n", a.manifest.c_str());
        return 2;
    }
    Ctx c;
    std::wstring adapter;
    if (!MakeDevice(c, a.vendor, adapter)) {
        std::printf("[fr] 没有可用的 D3D12 设备（vendor=0x%04X）\n", a.vendor);
        return 3;
    }
    std::printf("[fr] device: %ls\n", adapter.c_str());

    int rc = 0;
    for (int which = 0; which < 2; ++which) {
        if (which == 0 && !a.do_mv) { continue; }
        if (which == 1 && !a.do_dp) { continue; }
        Stream s;
        s.name = (which == 0) ? "mv" : "depth";
        s.is_depth = (which == 1);
        s.tex_fmt = s.is_depth ? DXGI_FORMAT_R32_FLOAT : DXGI_FORMAT_R16G16_FLOAT;
        s.bpp = 4;
        const FrameIn& f0 = man.front();
        s.w = s.is_depth ? f0.dp_w : f0.mv_w;
        s.h = s.is_depth ? f0.dp_h : f0.mv_h;
        std::string err;
        if (!SetupStream(c, s, shaderSrc, err, a.packed)) {
            std::printf("[fr] %s 初始化失败: %s\n", s.name.c_str(), err.c_str());
            rc = 4;
            continue;
        }
        std::printf("[fr] %s ready: %ux%u tiles=%u slot=%.1fMB\n",
                    s.name.c_str(), s.w, s.h, s.tiles,
                    static_cast<double>(s.slot_bytes) / (1024.0 * 1024.0));
        if (a.verify) {
            if (a.delta) {
                if (!VerifySeq(c, s, man, s.is_depth)) {
                    std::printf("[fr] %s delta verify 失败\n", s.name.c_str());
                }
            } else {
                std::vector<uint8_t> raw0;
                const std::string& p0 = s.is_depth ? f0.dp_path : f0.mv_path;
                if (ReadFileVec(p0, raw0)) {
                    if (!VerifyOne(c, s, raw0)) { std::printf("[fr] %s verify 失败\n", s.name.c_str()); }
                } else {
                    std::printf("[fr] 读不到 %s\n", p0.c_str());
                }
            }
        }
        const uint32_t nfr = static_cast<uint32_t>(man.size());
        std::vector<std::vector<uint8_t>> raws(nfr);
        bool loadOk = true;
        for (uint32_t i = 0; i < nfr; ++i) {
            const std::string& p = s.is_depth ? man[i].dp_path : man[i].mv_path;
            if (!ReadFileVec(p, raws[i])) {
                std::printf("[fr] 读不到 %s\n", p.c_str());
                loadOk = false;
                break;
            }
        }
        if (!loadOk) { rc = 5; continue; }
        if (!TimeStream(c, s, man, raws, a)) {
            std::printf("[fr] %s 计时失败\n", s.name.c_str());
            rc = 6;
            continue;
        }
        PrintStats(s, adapter);
    }
    return rc;
}
