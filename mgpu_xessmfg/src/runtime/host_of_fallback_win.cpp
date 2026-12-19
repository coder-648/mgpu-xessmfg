// ============================================================================
//  host_of_fallback_win.cpp — v2 miss DEGRADED: FFX Optical Flow + depth guide
//  参考 lock_frame/modules/120_dump_of.inc（已真机验证的 FFX OF + 引导 upsample）。
// ============================================================================
#ifdef _WIN32
#include "mgpu/runtime/of_fallback_win.h"

#ifndef NOMINMAX
#define NOMINMAX
#endif
#include <d3dcompiler.h>
#include <wrl/client.h>
#include <cstdio>
#include <cstring>
#include <vector>

#include <FidelityFX/host/ffx_opticalflow.h>
#include <FidelityFX/host/backends/dx12/ffx_dx12.h>

using Microsoft::WRL::ComPtr;

namespace mgpu::host {
namespace {

// FidelityFX SINT 光流场（像素）-> XeFG MV（UV/pixel convention，与 lock_frame 一致）：
// 深度 + 颜色引导的边缘感知上采样；deadzone 抑制静态噪声；maxLen 防坏匹配拖影。
const char* kOfHlsl = R"HLSL(
Texture2D<int2>   src   : register(t0);   // FFX field (pixels, ofW x ofH)
Texture2D<float4> guide : register(t1);   // current colour (sink, R10)
Texture2D<float>  dguide: register(t3);   // depth guide (same size as dst)
RWTexture2D<float2> dst : register(u0);   // XeFG MV (R16G16_FLOAT)
cbuffer P : register(b0) {
    float2 invSize;   // (outW/fullW * sign, outH/fullH * sign)
    float2 ofSize;
    float  signScale;
    float  guideK;
    float  deadzone;
    float  maxLen;
    float2 constXY;
    float  constOn;
    float  depthK;
};
float luma(float3 c) { return dot(c, float3(0.2126, 0.7152, 0.0722)); }
[numthreads(8, 8, 1)]
void cs_main(uint3 id : SV_DispatchThreadID)
{
    uint gtw = 0u, gth = 0u; guide.GetDimensions(gtw, gth);
    uint tw = 0u, th = 0u;   dst.GetDimensions(tw, th);
    if (id.x >= tw || id.y >= th) { return; }
    float2 uv = (float2(id.xy) + 0.5) / float2(tw, th);
    float2 hp = uv * float2(gtw, gth) - 0.5;
    int2 hi = clamp((int2)floor(hp), int2(0, 0), int2(gtw, gth) - 1);
    const float l0 = luma(guide.Load(int3(hi, 0)).rgb);
    float dc = 0.0;
    if (depthK > 0.0) {
        uint dw = 0u, dh = 0u; dguide.GetDimensions(dw, dh);
        dc = dguide.Load(int3(clamp((int2)(uv * float2(dw, dh)),
                                    int2(0, 0), int2(dw, dh) - 1), 0));
    }
    float2 g = uv * ofSize - 0.5;
    int2 i0 = (int2)floor(g);
    float2 f = g - float2(i0);
    float2 acc = 0.0;
    float wsum = 0.0;
    [unroll] for (int dy = 0; dy < 2; ++dy) {
        [unroll] for (int dx = 0; dx < 2; ++dx) {
            int2 c = clamp(i0 + int2(dx, dy), int2(0, 0), int2(ofSize) - 1);
            float2 tuv = (float2(c) + 0.5) / ofSize;
            int2 hc = clamp((int2)floor(tuv * float2(gtw, gth)), int2(0, 0),
                            int2(gtw, gth) - 1);
            float l = luma(guide.Load(int3(hc, 0)).rgb);
            float wl = 1.0 / (1.0 + abs(l - l0) * guideK);
            if (depthK > 0.0) {
                uint dw = 0u, dh = 0u; dguide.GetDimensions(dw, dh);
                float dt = dguide.Load(int3(clamp((int2)floor(tuv * float2(dw, dh)),
                                                  int2(0, 0), int2(dw, dh) - 1), 0));
                float rel = abs(dc - dt) / max(dc, 1e-4);
                wl *= 1.0 / (1.0 + rel * depthK);
            }
            float2 d = float2(dx ? f.x : 1.0 - f.x, dy ? f.y : 1.0 - f.y);
            float w = wl * d.x * d.y;
            acc += float2(src.Load(int3(c, 0))) * w;
            wsum += w;
        }
    }
    float2 v = acc / max(wsum, 1e-4);
    if (constOn > 0.5) { v = constXY; }
    float len = length(v);
    if (len < deadzone) { v = float2(0.0, 0.0); }
    else { v *= min(1.0, maxLen / max(len, 1e-5)); }
    dst[id.xy] = v * invSize * signScale;
}
)HLSL";

constexpr UINT kDescSint = 0;
constexpr UINT kDescColor0 = 1;
constexpr UINT kDescColorCount = 4;
constexpr UINT kDescDepth0 = 5;
constexpr UINT kDescDepthCount = 16;
constexpr UINT kDescMvUav = 21;
constexpr UINT kDescHeapCount = 22;

}  // namespace

struct OfFallback::Impl {
    ID3D12Device* dev = nullptr;
    uint32_t W = 0, H = 0;
    bool ready = false, tried = false;
    FfxOpticalflowContext ctx{};
    std::vector<unsigned char> scratch;
    FfxInterface ifc{};
    ComPtr<ID3D12Resource> sint;
    ComPtr<ID3D12Resource> scd;
    ComPtr<ID3D12Resource> mv;
    ComPtr<ID3D12DescriptorHeap> heap;
    ComPtr<ID3D12RootSignature> root;
    ComPtr<ID3D12PipelineState> pso;
    uint32_t ofW = 0, ofH = 0;
    uint32_t color_desc_rr = 0;
    bool sint_in_sr = false;
    int color_mode = 0;
    int last_rc = 0;
    uint32_t failures = 0;
};

OfFallback::~OfFallback() { shutdown(); }

void OfFallback::shutdown() {
    if (impl_ == nullptr) { return; }
    if (impl_->ready) { (void)ffxOpticalflowContextDestroy(&impl_->ctx); }
    delete impl_;
    impl_ = nullptr;
}

bool OfFallback::ready() const { return (impl_ != nullptr) && impl_->ready; }
uint32_t OfFallback::width() const { return (impl_ != nullptr) ? impl_->W : 0u; }
uint32_t OfFallback::height() const { return (impl_ != nullptr) ? impl_->H : 0u; }
ID3D12Resource* OfFallback::mv() const {
    return (impl_ != nullptr) ? impl_->mv.Get() : nullptr;
}

bool OfFallback::init(ID3D12Device* dev, uint32_t W, uint32_t H) {
    if (impl_ != nullptr) { return impl_->ready; }
    impl_ = new Impl();
    Impl* p = impl_;
    p->dev = dev; p->W = W; p->H = H;
    if (dev == nullptr || W < 256 || H < 256) { p->tried = true; return false; }
    if (p->tried && !p->ready) { return false; }
    p->tried = true;

    p->scratch.assign(ffxGetScratchMemorySizeDX12(1), 0);
    const FfxErrorCode ifc_rc = ffxGetInterfaceDX12(
        &p->ifc, ffxGetDeviceDX12(dev), p->scratch.data(), p->scratch.size(), 1);
    if (ifc_rc != FFX_OK) {
        std::printf("[of] ffxGetInterfaceDX12 FAILED rc=%d\n", static_cast<int>(ifc_rc));
        std::fflush(stdout);
        return false;
    }
    FfxOpticalflowContextDescription cd{};
    cd.backendInterface = p->ifc;
    cd.flags = 0;
    cd.resolution = { W, H };
    if (ffxOpticalflowContextCreate(&p->ctx, &cd) != FFX_OK) {
        std::printf("[of] ffxOpticalflowContextCreate FAILED\n");
        std::fflush(stdout);
        return false;
    }
    FfxOpticalflowSharedResourceDescriptions shared{};
    if (ffxOpticalflowGetSharedResourceDescriptions(&p->ctx, &shared) != FFX_OK) {
        std::printf("[of] ffxOpticalflowGetSharedResourceDescriptions FAILED\n");
        return false;
    }
    p->ofW = shared.opticalFlowVector.resourceDescription.width;
    p->ofH = shared.opticalFlowVector.resourceDescription.height;

    auto make = [&](ComPtr<ID3D12Resource>& r, DXGI_FORMAT fmt, UINT tw, UINT th,
                    D3D12_RESOURCE_STATES st, D3D12_RESOURCE_FLAGS fl) -> bool {
        D3D12_HEAP_PROPERTIES hp{}; hp.Type = D3D12_HEAP_TYPE_DEFAULT;
        D3D12_RESOURCE_DESC d{};
        d.Dimension = D3D12_RESOURCE_DIMENSION_TEXTURE2D;
        d.Width = tw; d.Height = th; d.DepthOrArraySize = 1; d.MipLevels = 1;
        d.Format = fmt; d.SampleDesc.Count = 1;
        d.Layout = D3D12_TEXTURE_LAYOUT_UNKNOWN;
        d.Flags = fl;
        return SUCCEEDED(dev->CreateCommittedResource(&hp, D3D12_HEAP_FLAG_NONE, &d,
                                                      st, nullptr, IID_PPV_ARGS(&r)));
    };
    if (!make(p->sint, DXGI_FORMAT_R16G16_SINT, p->ofW, p->ofH,
              D3D12_RESOURCE_STATE_UNORDERED_ACCESS,
              D3D12_RESOURCE_FLAG_ALLOW_UNORDERED_ACCESS) ||
        !make(p->scd, DXGI_FORMAT_R32_UINT, 3, 1,
              D3D12_RESOURCE_STATE_UNORDERED_ACCESS,
              D3D12_RESOURCE_FLAG_ALLOW_UNORDERED_ACCESS) ||
        !make(p->mv, DXGI_FORMAT_R16G16_FLOAT, W, H,
              D3D12_RESOURCE_STATE_NON_PIXEL_SHADER_RESOURCE,
              D3D12_RESOURCE_FLAG_ALLOW_UNORDERED_ACCESS)) {
        std::printf("[of] output textures FAILED\n");
        return false;
    }
    D3D12_DESCRIPTOR_HEAP_DESC hd{};
    hd.Type = D3D12_DESCRIPTOR_HEAP_TYPE_CBV_SRV_UAV;
    hd.NumDescriptors = kDescHeapCount;
    hd.Flags = D3D12_DESCRIPTOR_HEAP_FLAG_SHADER_VISIBLE;
    if (FAILED(dev->CreateDescriptorHeap(&hd, IID_PPV_ARGS(&p->heap)))) {
        std::printf("[of] descriptor heap FAILED\n");
        return false;
    }
    const UINT inc = dev->GetDescriptorHandleIncrementSize(
        D3D12_DESCRIPTOR_HEAP_TYPE_CBV_SRV_UAV);
    D3D12_CPU_DESCRIPTOR_HANDLE cpu = p->heap->GetCPUDescriptorHandleForHeapStart();
    {
        D3D12_SHADER_RESOURCE_VIEW_DESC sd{};
        sd.Format = DXGI_FORMAT_R16G16_SINT;
        sd.ViewDimension = D3D12_SRV_DIMENSION_TEXTURE2D;
        sd.Shader4ComponentMapping = D3D12_DEFAULT_SHADER_4_COMPONENT_MAPPING;
        sd.Texture2D.MipLevels = 1;
        dev->CreateShaderResourceView(p->sint.Get(), &sd, cpu);
    }
    {
        D3D12_UNORDERED_ACCESS_VIEW_DESC ud{};
        ud.Format = DXGI_FORMAT_R16G16_FLOAT;
        ud.ViewDimension = D3D12_UAV_DIMENSION_TEXTURE2D;
        D3D12_CPU_DESCRIPTOR_HANDLE u = cpu;
        u.ptr += static_cast<SIZE_T>(kDescMvUav) * inc;
        dev->CreateUnorderedAccessView(p->mv.Get(), nullptr, &ud, u);
    }
    // PSO / root signature
    ComPtr<ID3DBlob> cs, err;
    HRESULT hr = D3DCompile(kOfHlsl, std::strlen(kOfHlsl), "of_fallback.hlsl",
                            nullptr, nullptr, "cs_main", "cs_5_0", 0, 0, &cs, &err);
    if (FAILED(hr)) {
        std::printf("[of] D3DCompile FAILED: %s\n",
                    err ? static_cast<const char*>(err->GetBufferPointer()) : "?");
        return false;
    }
    D3D12_DESCRIPTOR_RANGE ranges[3]{};
    ranges[0].RangeType = D3D12_DESCRIPTOR_RANGE_TYPE_SRV;
    ranges[0].NumDescriptors = 2; ranges[0].BaseShaderRegister = 0;
    ranges[0].OffsetInDescriptorsFromTableStart = 0;
    ranges[1].RangeType = D3D12_DESCRIPTOR_RANGE_TYPE_SRV;
    ranges[1].NumDescriptors = 1; ranges[1].BaseShaderRegister = 3;
    ranges[1].OffsetInDescriptorsFromTableStart = 0;
    ranges[2].RangeType = D3D12_DESCRIPTOR_RANGE_TYPE_UAV;
    ranges[2].NumDescriptors = 1; ranges[2].BaseShaderRegister = 0;
    ranges[2].OffsetInDescriptorsFromTableStart = 0;
    D3D12_ROOT_PARAMETER params[4]{};
    for (int i = 0; i < 3; ++i) {
        params[i].ParameterType = D3D12_ROOT_PARAMETER_TYPE_DESCRIPTOR_TABLE;
        params[i].DescriptorTable.NumDescriptorRanges = 1;
        params[i].DescriptorTable.pDescriptorRanges = &ranges[i];
        params[i].ShaderVisibility = D3D12_SHADER_VISIBILITY_ALL;
    }
    params[3].ParameterType = D3D12_ROOT_PARAMETER_TYPE_32BIT_CONSTANTS;
    params[3].Constants.Num32BitValues = 12;
    params[3].ShaderVisibility = D3D12_SHADER_VISIBILITY_ALL;
    D3D12_ROOT_SIGNATURE_DESC rsd{};
    rsd.NumParameters = 4; rsd.pParameters = params;
    rsd.Flags = D3D12_ROOT_SIGNATURE_FLAG_NONE;
    ComPtr<ID3DBlob> sig;
    hr = D3D12SerializeRootSignature(&rsd, D3D_ROOT_SIGNATURE_VERSION_1, &sig, &err);
    if (FAILED(hr) || FAILED(dev->CreateRootSignature(0, sig->GetBufferPointer(),
            sig->GetBufferSize(), IID_PPV_ARGS(&p->root)))) {
        std::printf("[of] root signature FAILED\n");
        return false;
    }
    D3D12_COMPUTE_PIPELINE_STATE_DESC pd{};
    pd.pRootSignature = p->root.Get();
    pd.CS = { cs->GetBufferPointer(), cs->GetBufferSize() };
    if (FAILED(dev->CreateComputePipelineState(&pd, IID_PPV_ARGS(&p->pso)))) {
        std::printf("[of] compute PSO FAILED\n");
        return false;
    }
    p->ready = true;
    std::printf("[of] FFX optical flow ready: %ux%u field %ux%u -> MV %ux%u\n",
                W, H, p->ofW, p->ofH, W, H);
    std::fflush(stdout);
    return true;
}

bool OfFallback::record(ID3D12GraphicsCommandList* list, ID3D12Resource* color,
                        uint32_t color_mode, ID3D12Resource* depth_guide,
                        uint32_t depth_desc_slot, bool reset) {
    if (impl_ == nullptr || !impl_->ready || list == nullptr || color == nullptr ||
        depth_guide == nullptr) {
        return false;
    }
    Impl* p = impl_;
    ID3D12Device* dev = p->dev;
    const UINT inc = dev->GetDescriptorHandleIncrementSize(
        D3D12_DESCRIPTOR_HEAP_TYPE_CBV_SRV_UAV);
    D3D12_CPU_DESCRIPTOR_HANDLE cbase = p->heap->GetCPUDescriptorHandleForHeapStart();
    // [1] = current colour (overwritten per batch; presenter batches are serialized)
    {
        const D3D12_RESOURCE_DESC cdsc = color->GetDesc();
        D3D12_SHADER_RESOURCE_VIEW_DESC sd{};
        sd.Format = cdsc.Format;
        sd.ViewDimension = D3D12_SRV_DIMENSION_TEXTURE2D;
        sd.Shader4ComponentMapping = D3D12_DEFAULT_SHADER_4_COMPONENT_MAPPING;
        sd.Texture2D.MipLevels = 1;
        D3D12_CPU_DESCRIPTOR_HANDLE h = cbase;
        h.ptr += static_cast<SIZE_T>(kDescColor0) * inc;
        dev->CreateShaderResourceView(color, &sd, h);
    }
    const UINT dslot = (depth_desc_slot < kDescDepthCount) ? depth_desc_slot : 0u;
    {
        D3D12_RESOURCE_DESC ddsc = depth_guide->GetDesc();
        DXGI_FORMAT df = ddsc.Format;
        if (df == DXGI_FORMAT_R32_TYPELESS || df == DXGI_FORMAT_D32_FLOAT) {
            df = DXGI_FORMAT_R32_FLOAT;
        }
        D3D12_SHADER_RESOURCE_VIEW_DESC sd{};
        sd.Format = df;
        sd.ViewDimension = D3D12_SRV_DIMENSION_TEXTURE2D;
        sd.Shader4ComponentMapping = D3D12_DEFAULT_SHADER_4_COMPONENT_MAPPING;
        sd.Texture2D.MipLevels = 1;
        D3D12_CPU_DESCRIPTOR_HANDLE h = cbase;
        h.ptr += static_cast<SIZE_T>(kDescDepth0 + dslot) * inc;
        dev->CreateShaderResourceView(depth_guide, &sd, h);
    }

    auto bar = [&](ID3D12Resource* r, D3D12_RESOURCE_STATES a, D3D12_RESOURCE_STATES b) {
        if (r == nullptr || a == b) { return; }
        D3D12_RESOURCE_BARRIER t{};
        t.Type = D3D12_RESOURCE_BARRIER_TYPE_TRANSITION;
        t.Transition.pResource = r;
        t.Transition.Subresource = D3D12_RESOURCE_BARRIER_ALL_SUBRESOURCES;
        t.Transition.StateBefore = a; t.Transition.StateAfter = b;
        list->ResourceBarrier(1, &t);
    };

    bar(color, D3D12_RESOURCE_STATE_COMMON, D3D12_RESOURCE_STATE_NON_PIXEL_SHADER_RESOURCE);
    if (p->sint_in_sr) {
        bar(p->sint.Get(), D3D12_RESOURCE_STATE_NON_PIXEL_SHADER_RESOURCE,
            D3D12_RESOURCE_STATE_UNORDERED_ACCESS);
        p->sint_in_sr = false;
    }

    FfxOpticalflowDispatchDescription dd{};
    dd.commandList = ffxGetCommandListDX12(list);
    dd.color = ffxGetResourceDX12(color, ffxGetResourceDescriptionDX12(color),
                                  L"OFColor", FFX_RESOURCE_STATE_COMPUTE_READ);
    dd.opticalFlowVector = ffxGetResourceDX12(
        p->sint.Get(), ffxGetResourceDescriptionDX12(p->sint.Get(), FFX_RESOURCE_USAGE_UAV),
        L"OFVector", FFX_RESOURCE_STATE_UNORDERED_ACCESS);
    dd.opticalFlowSCD = ffxGetResourceDX12(
        p->scd.Get(), ffxGetResourceDescriptionDX12(p->scd.Get(), FFX_RESOURCE_USAGE_UAV),
        L"OFSCD", FFX_RESOURCE_STATE_UNORDERED_ACCESS);
    dd.reset = reset || (p->color_mode != 0 && p->color_mode != 1 && p->color_mode != 2);
    dd.backbufferTransferFunction = (color_mode == 1u)
        ? FFX_BACKBUFFER_TRANSFER_FUNCTION_PQ
        : FFX_BACKBUFFER_TRANSFER_FUNCTION_SRGB;
    dd.minMaxLuminance = { 0.0f, 1000.0f };
    if (color_mode != static_cast<uint32_t>(p->color_mode)) {
        dd.reset = true;
        p->color_mode = static_cast<int>(color_mode);
    }
    const FfxErrorCode rc = ffxOpticalflowContextDispatch(&p->ctx, &dd);
    if (rc != FFX_OK) {
        bar(color, D3D12_RESOURCE_STATE_NON_PIXEL_SHADER_RESOURCE,
            D3D12_RESOURCE_STATE_COMMON);
        if (p->failures < 4u) {
            ++p->failures;
            std::printf("[of] ffxOpticalflowContextDispatch FAILED rc=%d\n",
                        static_cast<int>(rc));
            std::fflush(stdout);
        }
        return false;
    }

    bar(p->sint.Get(), D3D12_RESOURCE_STATE_UNORDERED_ACCESS,
        D3D12_RESOURCE_STATE_NON_PIXEL_SHADER_RESOURCE);
    p->sint_in_sr = true;
    bar(p->mv.Get(), D3D12_RESOURCE_STATE_NON_PIXEL_SHADER_RESOURCE,
        D3D12_RESOURCE_STATE_UNORDERED_ACCESS);

    ID3D12DescriptorHeap* heaps[1] = { p->heap.Get() };
    list->SetDescriptorHeaps(1, heaps);
    list->SetComputeRootSignature(p->root.Get());
    list->SetPipelineState(p->pso.Get());
    const D3D12_GPU_DESCRIPTOR_HANDLE gpu = p->heap->GetGPUDescriptorHandleForHeapStart();
    D3D12_GPU_DESCRIPTOR_HANDLE t0 = gpu;
    t0.ptr += static_cast<UINT64>(kDescSint) * inc;
    D3D12_GPU_DESCRIPTOR_HANDLE t1 = gpu;
    t1.ptr += static_cast<UINT64>(kDescDepth0 + dslot) * inc;
    D3D12_GPU_DESCRIPTOR_HANDLE t2 = gpu;
    t2.ptr += static_cast<UINT64>(kDescMvUav) * inc;
    list->SetComputeRootDescriptorTable(0, t0);
    list->SetComputeRootDescriptorTable(1, t1);
    list->SetComputeRootDescriptorTable(2, t2);
    const float konst[12] = {
        -static_cast<float>(p->W) / static_cast<float>(p->W),
        -static_cast<float>(p->H) / static_cast<float>(p->H),
        static_cast<float>(p->ofW), static_cast<float>(p->ofH),
        1.0f, 48.0f, 0.6f, 240.0f, 0.0f, 0.0f, 0.0f, 40.0f
    };
    list->SetComputeRoot32BitConstants(3, 12, konst, 0);
    list->Dispatch((p->W + 7u) / 8u, (p->H + 7u) / 8u, 1u);

    bar(p->sint.Get(), D3D12_RESOURCE_STATE_NON_PIXEL_SHADER_RESOURCE,
        D3D12_RESOURCE_STATE_UNORDERED_ACCESS);
    p->sint_in_sr = false;
    bar(p->mv.Get(), D3D12_RESOURCE_STATE_UNORDERED_ACCESS,
        D3D12_RESOURCE_STATE_NON_PIXEL_SHADER_RESOURCE);
    bar(color, D3D12_RESOURCE_STATE_NON_PIXEL_SHADER_RESOURCE,
        D3D12_RESOURCE_STATE_COMMON);
    return true;
}

}  // namespace mgpu::host
#endif  // _WIN32

