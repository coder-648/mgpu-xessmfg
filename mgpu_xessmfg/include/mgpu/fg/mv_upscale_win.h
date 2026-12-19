// ============================================================================
//  mgpu_xessmfg / fg / mv_upscale_win.h
//
//  MV/Depth 上采样到输出分辨率（P8）。
//
//  ★★ 2026-12-12 更正（Intel XeSS-FG 开发者指南
//  `xess_fg_developer_guide_english.md:795-801` 原文）：
//    "Valid regions must satisfy:
//       - motion vectors and depth have the same `resourceSize`
//       - HUD-less, UI, and back buffer have the same `resourceSize`"
//  也就是说：
//    · **MV 与 Depth 必须彼此同尺寸**（所以不能"MV 33% + DP 66%"分开设档）；
//    · 它们**不必**等于后缓冲 —— 指南明确 "Motion vectors can be low-res
//      (default and recommended)"，并且 "XeSS-FG internally upsamples motion
//      vectors to the target grid and uses the depth texture to dilate them".
//  ⇒ 把 MV/DP 放大到输出尺寸是**多余**的（还抵消了降档收益），本类默认不参与，
//    只在 `MGPU_MV_UPSCALE=1`（A/B / 特殊引擎）时启用。
// ============================================================================
#pragma once
#ifdef _WIN32
#include <windows.h>
#include <d3d12.h>
#include <wrl/client.h>
#include <cstdio>
#include <cstdlib>
#include "mgpu/fg/shader_cso.h"

namespace mgpu::fg {

// MV 下采样方式（shader 的 `Mode`）：
//   0 = 现行：MV 做深度引导的加权平均（默认，行为与 2026-12-12 之前逐位相同）；
//   1 = 前景取：在完整 source footprint 内取「深度最接近参考深度」的那一个 texel，
//       MV/Depth 都不平均 —— 见 shaders/mv_depth_upscale.hlsl 顶部的解释。
// 打开方式：`MGPU_MV_PICK=1`（producer / consumer 同一次运行内生效，需重启进程）。
inline uint32_t mv_pick_mode() {
    static const uint32_t v = [] {
        const char* e = std::getenv("MGPU_MV_PICK");
        return (e != nullptr && e[0] == '1') ? 1u : 0u;
    }();
    return v;
}

class MvDepthUpscale {
public:
    bool init(ID3D12Device* d12, uint32_t dst_w, uint32_t dst_h) {
        d12_ = d12; dw_ = dst_w; dh_ = dst_h;
        std::printf("[upscale] init %ux%u dev=%p\n", dw_, dh_, static_cast<void*>(d12));
        std::fflush(stdout);
        D3D12_DESCRIPTOR_RANGE srv[2]{};
        srv[0].RangeType = D3D12_DESCRIPTOR_RANGE_TYPE_SRV; srv[0].NumDescriptors = 1;
        srv[0].BaseShaderRegister = 0;
        srv[1].RangeType = D3D12_DESCRIPTOR_RANGE_TYPE_SRV; srv[1].NumDescriptors = 1;
        srv[1].BaseShaderRegister = 1;
        srv[1].OffsetInDescriptorsFromTableStart = D3D12_DESCRIPTOR_RANGE_OFFSET_APPEND;
        D3D12_DESCRIPTOR_RANGE uav[2]{};
        uav[0].RangeType = D3D12_DESCRIPTOR_RANGE_TYPE_UAV; uav[0].NumDescriptors = 1;
        uav[0].BaseShaderRegister = 0;
        uav[1].RangeType = D3D12_DESCRIPTOR_RANGE_TYPE_UAV; uav[1].NumDescriptors = 1;
        uav[1].BaseShaderRegister = 1;
        uav[1].OffsetInDescriptorsFromTableStart = D3D12_DESCRIPTOR_RANGE_OFFSET_APPEND;
        D3D12_ROOT_PARAMETER p[3]{};
        p[0].ParameterType = D3D12_ROOT_PARAMETER_TYPE_32BIT_CONSTANTS;
        p[0].Constants.Num32BitValues = 8; p[0].Constants.ShaderRegister = 0;   // +Mode
        p[0].ShaderVisibility = D3D12_SHADER_VISIBILITY_ALL;
        p[1].ParameterType = D3D12_ROOT_PARAMETER_TYPE_DESCRIPTOR_TABLE;
        p[1].DescriptorTable.NumDescriptorRanges = 2; p[1].DescriptorTable.pDescriptorRanges = srv;
        p[1].ShaderVisibility = D3D12_SHADER_VISIBILITY_ALL;
        p[2].ParameterType = D3D12_ROOT_PARAMETER_TYPE_DESCRIPTOR_TABLE;
        p[2].DescriptorTable.NumDescriptorRanges = 2; p[2].DescriptorTable.pDescriptorRanges = uav;
        p[2].ShaderVisibility = D3D12_SHADER_VISIBILITY_ALL;
        D3D12_ROOT_SIGNATURE_DESC rsd{};
        rsd.NumParameters = 3; rsd.pParameters = p;
        Microsoft::WRL::ComPtr<ID3DBlob> sig, err;
        if (FAILED(D3D12SerializeRootSignature(&rsd, D3D_ROOT_SIGNATURE_VERSION_1, &sig, &err))) {
            std::printf("[upscale] root sig serialize failed\n");
            std::fflush(stdout);
            return false;
        }
        {
            const HRESULT hr = d12->CreateRootSignature(0, sig->GetBufferPointer(), sig->GetBufferSize(),
                                                        IID_PPV_ARGS(&rs_));
            if (FAILED(hr)) {
                std::printf("[upscale] CreateRootSignature failed hr=0x%08lX\n",
                            static_cast<unsigned long>(hr));
                std::fflush(stdout);
                return false;
            }
        }
        void* raw = nullptr; const char* how = nullptr;
        if (!pso_from_cso_or_dev(d12, rs_.Get(), "mv_depth_upscale",
                                 "shaders/mv_depth_upscale.hlsl", "main", &raw, &how)) {
            std::printf("[upscale] pso unavailable\n");
            return false;
        }
        pso_.Attach(static_cast<ID3D12PipelineState*>(raw));
        if (!make_tex(DXGI_FORMAT_R16G16_FLOAT, mv_) ||
            !make_tex(DXGI_FORMAT_R32_FLOAT, dep_)) return false;
        D3D12_DESCRIPTOR_HEAP_DESC hd{};
        hd.Type = D3D12_DESCRIPTOR_HEAP_TYPE_CBV_SRV_UAV; hd.NumDescriptors = 4;
        hd.Flags = D3D12_DESCRIPTOR_HEAP_FLAG_SHADER_VISIBLE;
        {
            const HRESULT hr = d12->CreateDescriptorHeap(&hd, IID_PPV_ARGS(&heap_));
            if (FAILED(hr)) {
                std::printf("[upscale] CreateDescriptorHeap failed hr=0x%08lX\n",
                            static_cast<unsigned long>(hr));
                std::fflush(stdout);
                return false;
            }
        }
        std::printf("[upscale] %ux%u MV/Depth upscale ready (pso=%s)\n", dw_, dh_,
                    (how != nullptr) ? how : "?");
        std::fflush(stdout);
        return true;
    }

    bool ready() const { return pso_ != nullptr && mv_ != nullptr; }
    ID3D12Resource* mv()  const { return mv_.Get(); }
    ID3D12Resource* dep() const { return dep_.Get(); }

private:
    bool make_tex(DXGI_FORMAT fmt, Microsoft::WRL::ComPtr<ID3D12Resource>& out) {
        D3D12_RESOURCE_DESC rd{};
        rd.Dimension = D3D12_RESOURCE_DIMENSION_TEXTURE2D;
        rd.Width = dw_; rd.Height = dh_; rd.DepthOrArraySize = 1; rd.MipLevels = 1;
        rd.Format = fmt; rd.SampleDesc.Count = 1;
        rd.Flags = D3D12_RESOURCE_FLAG_ALLOW_UNORDERED_ACCESS;
        D3D12_HEAP_PROPERTIES hp{}; hp.Type = D3D12_HEAP_TYPE_DEFAULT;
        hp.CreationNodeMask = 1; hp.VisibleNodeMask = 1;
        if (FAILED(d12_->CreateCommittedResource(&hp, D3D12_HEAP_FLAG_NONE, &rd,
                D3D12_RESOURCE_STATE_COMMON, nullptr, IID_PPV_ARGS(&out)))) {
            std::printf("[upscale] tex create failed fmt=%u\n", static_cast<unsigned>(fmt));
            return false;
        }
        return true;
    }

    ID3D12Device* d12_ = nullptr;
    uint32_t dw_ = 0, dh_ = 0;
    Microsoft::WRL::ComPtr<ID3D12RootSignature> rs_;
    Microsoft::WRL::ComPtr<ID3D12PipelineState> pso_;
    Microsoft::WRL::ComPtr<ID3D12Resource> mv_, dep_;
    D3D12_RESOURCE_STATES mv_state_ = D3D12_RESOURCE_STATE_COMMON;
    D3D12_RESOURCE_STATES dep_state_ = D3D12_RESOURCE_STATE_COMMON;
    Microsoft::WRL::ComPtr<ID3D12DescriptorHeap> heap_;

public:
    void record(ID3D12GraphicsCommandList* cl, ID3D12Resource* mv_src, uint32_t mw, uint32_t mh,
                ID3D12Resource* dep_src, uint32_t depw, uint32_t deph);
};

inline void MvDepthUpscale::record(ID3D12GraphicsCommandList* cl, ID3D12Resource* mv_src,
                                   uint32_t mw, uint32_t mh, ID3D12Resource* dep_src,
                                   uint32_t depw, uint32_t deph) {
    if (!ready() || cl == nullptr || mv_src == nullptr || dep_src == nullptr) { return; }
    const UINT inc = d12_->GetDescriptorHandleIncrementSize(D3D12_DESCRIPTOR_HEAP_TYPE_CBV_SRV_UAV);
    D3D12_CPU_DESCRIPTOR_HANDLE cpu = heap_->GetCPUDescriptorHandleForHeapStart();
    D3D12_SHADER_RESOURCE_VIEW_DESC sv{};
    sv.ViewDimension = D3D12_SRV_DIMENSION_TEXTURE2D;
    sv.Shader4ComponentMapping = D3D12_DEFAULT_SHADER_4_COMPONENT_MAPPING;
    sv.Texture2D.MipLevels = 1;
    sv.Format = DXGI_FORMAT_R16G16_FLOAT;
    d12_->CreateShaderResourceView(mv_src, &sv, cpu);
    D3D12_CPU_DESCRIPTOR_HANDLE c1 = cpu; c1.ptr += inc;
    sv.Format = DXGI_FORMAT_R32_FLOAT;
    d12_->CreateShaderResourceView(dep_src, &sv, c1);
    D3D12_UNORDERED_ACCESS_VIEW_DESC uv{};
    uv.ViewDimension = D3D12_UAV_DIMENSION_TEXTURE2D;
    D3D12_CPU_DESCRIPTOR_HANDLE c2 = cpu; c2.ptr += inc * 2u;
    uv.Format = DXGI_FORMAT_R16G16_FLOAT;
    d12_->CreateUnorderedAccessView(mv_.Get(), nullptr, &uv, c2);
    D3D12_CPU_DESCRIPTOR_HANDLE c3 = cpu; c3.ptr += inc * 3u;
    uv.Format = DXGI_FORMAT_R32_FLOAT;
    d12_->CreateUnorderedAccessView(dep_.Get(), nullptr, &uv, c3);

    auto bar = [&](ID3D12Resource* r, D3D12_RESOURCE_STATES from, D3D12_RESOURCE_STATES to) {
        if (r == nullptr || from == to) { return; }
        D3D12_RESOURCE_BARRIER b{};
        b.Type = D3D12_RESOURCE_BARRIER_TYPE_TRANSITION;
        b.Transition.pResource = r;
        b.Transition.Subresource = D3D12_RESOURCE_BARRIER_ALL_SUBRESOURCES;
        b.Transition.StateBefore = from; b.Transition.StateAfter = to;
        cl->ResourceBarrier(1, &b);
    };
    bar(mv_src, D3D12_RESOURCE_STATE_COMMON, D3D12_RESOURCE_STATE_NON_PIXEL_SHADER_RESOURCE);
    bar(dep_src, D3D12_RESOURCE_STATE_COMMON, D3D12_RESOURCE_STATE_NON_PIXEL_SHADER_RESOURCE);
    bar(mv_.Get(), mv_state_, D3D12_RESOURCE_STATE_UNORDERED_ACCESS);
    bar(dep_.Get(), dep_state_, D3D12_RESOURCE_STATE_UNORDERED_ACCESS);
    ID3D12DescriptorHeap* heaps[1] = { heap_.Get() };
    cl->SetDescriptorHeaps(1, heaps);
    cl->SetComputeRootSignature(rs_.Get());
    cl->SetPipelineState(pso_.Get());
    const uint32_t c[8] = { dw_, dh_, mw, mh, depw, deph, 200u, mv_pick_mode() };
    cl->SetComputeRoot32BitConstants(0, 8, c, 0);
    D3D12_GPU_DESCRIPTOR_HANDLE gpu = heap_->GetGPUDescriptorHandleForHeapStart();
    cl->SetComputeRootDescriptorTable(1, gpu);
    gpu.ptr += inc * 2u;
    cl->SetComputeRootDescriptorTable(2, gpu);
    cl->Dispatch((dw_ + 7u) / 8u, (dh_ + 7u) / 8u, 1);
    {
        D3D12_RESOURCE_BARRIER u{};
        u.Type = D3D12_RESOURCE_BARRIER_TYPE_UAV;
        u.UAV.pResource = mv_.Get();
        cl->ResourceBarrier(1, &u);
        u.UAV.pResource = dep_.Get();
        cl->ResourceBarrier(1, &u);
    }
    bar(mv_.Get(), D3D12_RESOURCE_STATE_UNORDERED_ACCESS, D3D12_RESOURCE_STATE_COMMON);
    bar(dep_.Get(), D3D12_RESOURCE_STATE_UNORDERED_ACCESS, D3D12_RESOURCE_STATE_COMMON);
    mv_state_ = D3D12_RESOURCE_STATE_COMMON;
    dep_state_ = D3D12_RESOURCE_STATE_COMMON;
    bar(mv_src, D3D12_RESOURCE_STATE_NON_PIXEL_SHADER_RESOURCE, D3D12_RESOURCE_STATE_COMMON);
    bar(dep_src, D3D12_RESOURCE_STATE_NON_PIXEL_SHADER_RESOURCE, D3D12_RESOURCE_STATE_COMMON);
}

}  // namespace mgpu::fg
#endif  // _WIN32
