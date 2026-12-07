// ============================================================================
//  mgpu_xessmfg / fg / hudless_reconstruct_win.h
//
//  HUDless 支撑域重建（干净重写，参考验证版 synth_ui_full.hlsl 的 Patch 分支）：
//    渲染卡只传“支撑区（UI 覆盖处）的干净 HUDless 像素”+ alpha=1 标记；
//    消费端用 WGC 颜色作为 present，支撑像素用 patch 替换，其余保留 present：
//      hudless = patch.a > 0.5 ? patch.rgb : present.rgb
//  既不需要传整帧颜色/HUDless，也不用猜 UI 的 alpha。
// ============================================================================
#pragma once
#ifdef _WIN32
#include <windows.h>
#include <d3d12.h>
#include <d3dcompiler.h>
#include <wrl/client.h>
#include <cstdio>
#include <cstring>
#include "mgpu/fg/shader_cso.h"

namespace mgpu::fg {

struct HudlessReconstruct {
    Microsoft::WRL::ComPtr<ID3D12RootSignature> rs;
    Microsoft::WRL::ComPtr<ID3D12DescriptorHeap> heap;
    Microsoft::WRL::ComPtr<ID3D12PipelineState> pso;
    Microsoft::WRL::ComPtr<ID3D12Resource> out;   // R10G10B10A2（HUDless）
    uint32_t w = 0, h = 0;

    bool ensure_target(ID3D12Device* d12, uint32_t width, uint32_t height) {
        w = width; h = height;
        D3D12_RESOURCE_DESC rd{};
        rd.Dimension = D3D12_RESOURCE_DIMENSION_TEXTURE2D;
        rd.Width = w; rd.Height = h;
        rd.DepthOrArraySize = 1; rd.MipLevels = 1;
        rd.Format = DXGI_FORMAT_R10G10B10A2_UNORM;
        rd.SampleDesc.Count = 1;
        rd.Layout = D3D12_TEXTURE_LAYOUT_UNKNOWN;
        rd.Flags = D3D12_RESOURCE_FLAG_ALLOW_UNORDERED_ACCESS;
        D3D12_HEAP_PROPERTIES hp{}; hp.Type = D3D12_HEAP_TYPE_DEFAULT;
        hp.CreationNodeMask = 1; hp.VisibleNodeMask = 1;
        return SUCCEEDED(d12->CreateCommittedResource(&hp, D3D12_HEAP_FLAG_NONE, &rd,
                                                      D3D12_RESOURCE_STATE_COMMON, nullptr,
                                                      IID_PPV_ARGS(&out)));
    }

    bool make_pipeline(ID3D12Device* d12) {
        D3D12_DESCRIPTOR_RANGE ranges[2]{};
        ranges[0].RangeType = D3D12_DESCRIPTOR_RANGE_TYPE_SRV;
        ranges[0].NumDescriptors = 2; ranges[0].BaseShaderRegister = 0;
        ranges[1].RangeType = D3D12_DESCRIPTOR_RANGE_TYPE_UAV;
        ranges[1].NumDescriptors = 1; ranges[1].BaseShaderRegister = 0;
        ranges[1].OffsetInDescriptorsFromTableStart = D3D12_DESCRIPTOR_RANGE_OFFSET_APPEND;
        D3D12_ROOT_PARAMETER params[2]{};
        params[0].ParameterType = D3D12_ROOT_PARAMETER_TYPE_32BIT_CONSTANTS;
        params[0].Constants.Num32BitValues = 2;
        params[0].Constants.ShaderRegister = 0;
        params[1].ParameterType = D3D12_ROOT_PARAMETER_TYPE_DESCRIPTOR_TABLE;
        params[1].DescriptorTable.NumDescriptorRanges = 2;
        params[1].DescriptorTable.pDescriptorRanges = ranges;
        D3D12_ROOT_SIGNATURE_DESC rsd{};
        rsd.NumParameters = 2; rsd.pParameters = params;
        Microsoft::WRL::ComPtr<ID3DBlob> sig, err;
        if (FAILED(D3D12SerializeRootSignature(&rsd, D3D_ROOT_SIGNATURE_VERSION_1, &sig, &err))) {
            return false;
        }
        if (FAILED(d12->CreateRootSignature(0, sig->GetBufferPointer(), sig->GetBufferSize(),
                                            IID_PPV_ARGS(&rs)))) return false;
        D3D12_DESCRIPTOR_HEAP_DESC hd{};
        hd.Type = D3D12_DESCRIPTOR_HEAP_TYPE_CBV_SRV_UAV;
        hd.NumDescriptors = 3; hd.Flags = D3D12_DESCRIPTOR_HEAP_FLAG_SHADER_VISIBLE;
        if (FAILED(d12->CreateDescriptorHeap(&hd, IID_PPV_ARGS(&heap)))) return false;
        const auto inc = d12->GetDescriptorHandleIncrementSize(D3D12_DESCRIPTOR_HEAP_TYPE_CBV_SRV_UAV);
        D3D12_CPU_DESCRIPTOR_HANDLE cpu = heap->GetCPUDescriptorHandleForHeapStart();
        D3D12_UNORDERED_ACCESS_VIEW_DESC uv{};
        uv.Format = DXGI_FORMAT_R10G10B10A2_UNORM;
        uv.ViewDimension = D3D12_UAV_DIMENSION_TEXTURE2D;
        D3D12_CPU_DESCRIPTOR_HANDLE c3 = cpu; c3.ptr += inc * 2;
        d12->CreateUnorderedAccessView(out.Get(), nullptr, &uv, c3);
        // P3-3：构建期 CSO（shaders/hudless_reconstruct.cso）；发布不 D3DCompile。
        void* raw = nullptr;
        const char* how = nullptr;
        if (!pso_from_cso_or_dev(d12, rs.Get(), "hudless_reconstruct",
                                 "shaders/hudless_reconstruct.hlsl", "main", &raw, &how)) {
            std::printf("[hudless] pso unavailable (cso missing / dev compile off)\n");
            return false;
        }
        pso.Attach(static_cast<ID3D12PipelineState*>(raw));
        std::printf("[hudless] pso=%s\n", (how != nullptr) ? how : "?");
        return true;
    }

    bool init(ID3D12Device* d12, uint32_t width, uint32_t height) {
        if (!ensure_target(d12, width, height)) { return false; }
        return make_pipeline(d12);
    }

    // 记录重建 pass：present + patch -> out（两者同为 R10）。
    void record(ID3D12GraphicsCommandList* cl, ID3D12Device* d12, ID3D12Resource* present,
                ID3D12Resource* patch) {
        if (cl == nullptr || present == nullptr || patch == nullptr || !pso) { return; }
        auto bar = [&](ID3D12Resource* r, D3D12_RESOURCE_STATES a, D3D12_RESOURCE_STATES b) {
            if (r == nullptr || a == b) { return; }
            D3D12_RESOURCE_BARRIER t{};
            t.Type = D3D12_RESOURCE_BARRIER_TYPE_TRANSITION;
            t.Transition.pResource = r;
            t.Transition.Subresource = D3D12_RESOURCE_BARRIER_ALL_SUBRESOURCES;
            t.Transition.StateBefore = a; t.Transition.StateAfter = b;
            cl->ResourceBarrier(1, &t);
        };
        bar(present, D3D12_RESOURCE_STATE_COMMON, D3D12_RESOURCE_STATE_NON_PIXEL_SHADER_RESOURCE);
        bar(patch, D3D12_RESOURCE_STATE_COMMON, D3D12_RESOURCE_STATE_NON_PIXEL_SHADER_RESOURCE);
        bar(out.Get(), D3D12_RESOURCE_STATE_COMMON, D3D12_RESOURCE_STATE_UNORDERED_ACCESS);
        const auto inc = d12->GetDescriptorHandleIncrementSize(D3D12_DESCRIPTOR_HEAP_TYPE_CBV_SRV_UAV);
        D3D12_CPU_DESCRIPTOR_HANDLE cpu = heap->GetCPUDescriptorHandleForHeapStart();
        D3D12_SHADER_RESOURCE_VIEW_DESC sv{};
        sv.ViewDimension = D3D12_SRV_DIMENSION_TEXTURE2D;
        sv.Shader4ComponentMapping = D3D12_DEFAULT_SHADER_4_COMPONENT_MAPPING;
        sv.Texture2D.MipLevels = 1;
        sv.Format = DXGI_FORMAT_R10G10B10A2_UNORM;
        d12->CreateShaderResourceView(present, &sv, cpu);
        D3D12_CPU_DESCRIPTOR_HANDLE c2 = cpu; c2.ptr += inc;
        d12->CreateShaderResourceView(patch, &sv, c2);
        ID3D12DescriptorHeap* heaps[1] = { heap.Get() };
        cl->SetDescriptorHeaps(1, heaps);
        cl->SetComputeRootSignature(rs.Get());
        cl->SetPipelineState(pso.Get());
        const uint32_t params[2] = { w, h };
        cl->SetComputeRoot32BitConstants(0, 2, params, 0);
        cl->SetComputeRootDescriptorTable(1, heap->GetGPUDescriptorHandleForHeapStart());
        cl->Dispatch((w + 7u) / 8u, (h + 7u) / 8u, 1);
        D3D12_RESOURCE_BARRIER u{};
        u.Type = D3D12_RESOURCE_BARRIER_TYPE_UAV;
        u.UAV.pResource = out.Get();
        cl->ResourceBarrier(1, &u);
        bar(out.Get(), D3D12_RESOURCE_STATE_UNORDERED_ACCESS, D3D12_RESOURCE_STATE_COMMON);
        bar(present, D3D12_RESOURCE_STATE_NON_PIXEL_SHADER_RESOURCE, D3D12_RESOURCE_STATE_COMMON);
        bar(patch, D3D12_RESOURCE_STATE_NON_PIXEL_SHADER_RESOURCE, D3D12_RESOURCE_STATE_COMMON);
    }
};

}  // namespace mgpu::fg
#endif  // _WIN32
