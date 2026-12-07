// ============================================================================
//  mgpu_xessmfg / src / shim / marker_stamper_win.cpp   （Windows 专用，自有实现）
// ============================================================================
#ifdef _WIN32
#ifndef NOMINMAX
#define NOMINMAX
#endif
#endif
#include "mgpu/shim/marker_stamper.h"
#ifdef _WIN32
#include <wrl/client.h>
#include <cstring>

namespace mgpu::fg {
using Microsoft::WRL::ComPtr;

struct MarkerStamper::Impl {
    ComPtr<ID3D12Device>              device;
    ComPtr<ID3D12RootSignature>       root;
    ComPtr<ID3D12PipelineState>       pso;
    ComPtr<ID3D12DescriptorHeap>      heap;
    UINT                              uav_size = 0;
    ComPtr<ID3D12Resource>            cb;
    void*                             cb_map = nullptr;
    D3D12_GPU_VIRTUAL_ADDRESS         cb_va = 0;
};

MarkerStamper::MarkerStamper() : impl_(std::make_unique<Impl>()) {}
MarkerStamper::~MarkerStamper() { shutdown(); }

void MarkerStamper::shutdown() {
    if (!impl_) return;
    if (impl_->cb && impl_->cb_map) { impl_->cb->Unmap(0, nullptr); impl_->cb_map = nullptr; }
    impl_->cb.Reset(); impl_->pso.Reset(); impl_->root.Reset();
    impl_->heap.Reset(); impl_->device.Reset();
    impl_->cb_va = 0; impl_->uav_size = 0;
}

bool MarkerStamper::init(ID3D12Device* device, const void* cso, size_t cso_size) {
    if (!device || !cso || cso_size == 0) return false;
    shutdown();
    impl_->device = device;

    // 根签名：t0 = UAV 表(1)，b0 = CBV
    D3D12_DESCRIPTOR_RANGE range{};
    range.RangeType = D3D12_DESCRIPTOR_RANGE_TYPE_UAV;
    range.NumDescriptors = 1;
    range.BaseShaderRegister = 0;
    range.RegisterSpace = 0;
    range.OffsetInDescriptorsFromTableStart = 0;

    D3D12_ROOT_PARAMETER params[2]{};
    params[0].ParameterType = D3D12_ROOT_PARAMETER_TYPE_DESCRIPTOR_TABLE;
    params[0].DescriptorTable.NumDescriptorRanges = 1;
    params[0].DescriptorTable.pDescriptorRanges = &range;
    params[0].ShaderVisibility = D3D12_SHADER_VISIBILITY_ALL;
    params[1].ParameterType = D3D12_ROOT_PARAMETER_TYPE_CBV;
    params[1].Descriptor.ShaderRegister = 0;
    params[1].Descriptor.RegisterSpace = 0;
    params[1].ShaderVisibility = D3D12_SHADER_VISIBILITY_ALL;

    D3D12_ROOT_SIGNATURE_DESC rsd{};
    rsd.NumParameters = 2;
    rsd.pParameters = params;
    rsd.NumStaticSamplers = 0;
    rsd.pStaticSamplers = nullptr;
    rsd.Flags = D3D12_ROOT_SIGNATURE_FLAG_NONE;

    ComPtr<ID3DBlob> sig, err;
    if (FAILED(D3D12SerializeRootSignature(&rsd, D3D_ROOT_SIGNATURE_VERSION_1, &sig, &err))) {
        shutdown();
        return false;
    }
    if (FAILED(device->CreateRootSignature(0, sig->GetBufferPointer(), sig->GetBufferSize(),
                                           IID_PPV_ARGS(&impl_->root)))) {
        shutdown();
        return false;
    }

    D3D12_COMPUTE_PIPELINE_STATE_DESC pd{};
    pd.pRootSignature = impl_->root.Get();
    pd.CS.pShaderBytecode = cso;
    pd.CS.BytecodeLength = cso_size;
    if (FAILED(device->CreateComputePipelineState(&pd, IID_PPV_ARGS(&impl_->pso)))) {
        shutdown();
        return false;
    }

    D3D12_DESCRIPTOR_HEAP_DESC hd{};
    hd.Type = D3D12_DESCRIPTOR_HEAP_TYPE_CBV_SRV_UAV;
    hd.NumDescriptors = 1;
    hd.Flags = D3D12_DESCRIPTOR_HEAP_FLAG_SHADER_VISIBLE;
    if (FAILED(device->CreateDescriptorHeap(&hd, IID_PPV_ARGS(&impl_->heap)))) {
        shutdown();
        return false;
    }
    impl_->uav_size = device->GetDescriptorHandleIncrementSize(D3D12_DESCRIPTOR_HEAP_TYPE_CBV_SRV_UAV);

    D3D12_HEAP_PROPERTIES hp{};
    hp.Type = D3D12_HEAP_TYPE_UPLOAD;
    D3D12_RESOURCE_DESC bd{};
    bd.Dimension = D3D12_RESOURCE_DIMENSION_BUFFER;
    bd.Width = 256; bd.Height = 1; bd.DepthOrArraySize = 1; bd.MipLevels = 1;
    bd.Format = DXGI_FORMAT_UNKNOWN; bd.SampleDesc.Count = 1;
    bd.Layout = D3D12_TEXTURE_LAYOUT_ROW_MAJOR;
    if (FAILED(device->CreateCommittedResource(&hp, D3D12_HEAP_FLAG_NONE, &bd,
            D3D12_RESOURCE_STATE_GENERIC_READ, nullptr, IID_PPV_ARGS(&impl_->cb)))) {
        shutdown();
        return false;
    }
    if (FAILED(impl_->cb->Map(0, nullptr, &impl_->cb_map))) { shutdown(); return false; }
    impl_->cb_va = impl_->cb->GetGPUVirtualAddress();
    return true;
}

bool MarkerStamper::stamp(ID3D12GraphicsCommandList* cl, ID3D12Resource* target,
                          DXGI_FORMAT uav_format, uint32_t code, uint32_t ox, uint32_t oy,
                          uint32_t size) {
    if (!impl_ || !cl || !target || !impl_->cb_map || !impl_->heap) return false;

    // CB 布局与 HLSL cbuffer 一致：g_code, g_ox, g_oy, g_size
    const uint32_t cbv[4] = { code, ox, oy, size };
    std::memcpy(impl_->cb_map, cbv, sizeof(cbv));

    D3D12_UNORDERED_ACCESS_VIEW_DESC uav{};
    uav.Format = uav_format;
    uav.ViewDimension = D3D12_UAV_DIMENSION_TEXTURE2D;
    uav.Texture2D.MipSlice = 0;
    uav.Texture2D.PlaneSlice = 0;
    impl_->device->CreateUnorderedAccessView(
        target, nullptr, &uav, impl_->heap->GetCPUDescriptorHandleForHeapStart());

    ID3D12DescriptorHeap* heaps[1] = { impl_->heap.Get() };
    cl->SetDescriptorHeaps(1, heaps);
    cl->SetComputeRootSignature(impl_->root.Get());
    cl->SetPipelineState(impl_->pso.Get());
    cl->SetComputeRootDescriptorTable(0, impl_->heap->GetGPUDescriptorHandleForHeapStart());
    cl->SetComputeRootConstantBufferView(1, impl_->cb_va);
    cl->Dispatch(1, 1, 1);
    return true;
}

}  // namespace mgpu::fg
#endif  // _WIN32
