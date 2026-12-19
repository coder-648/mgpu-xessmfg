// ============================================================================
//  mgpu_xessmfg / fg / hudless_snapshot_win.h
//
//  HUDless 稳定化（照 lock_frame 的已验证实现，2026-12-11）：
//   · CP2077 把 HUDLessColor 标成 **onlyValidNow**：到 present 时那张资源可能已被
//     清掉/复用，直接读会得到黑帧（lock_frame 真机 dump 验证过）。
//   · 解法：在 **tag 自己的 command list** 上快照到我们自己的稳定纹理（4 深环）。
//   · 格式：CP2077 的 HUDLess 是 FP16 scRGB，而 patch 的 P 是 R10 PQ，所以快照时
//     顺手做 scRGB->PQ（hudless_to_pq.hlsl，80 nits / 709->2020）；源已是 R10 时纯拷贝。
//   · CyberpunkHudlessState quirk：CP2077 声明 PIXEL|NON_PIXEL，但资源实际在 UAV
//     （用声明态发 barrier 会读到未定义数据 -> 黑）。
// ============================================================================
#pragma once
#ifdef _WIN32
#include <windows.h>
#include <d3d12.h>
#include <wrl/client.h>
#include <cstdio>
#include "mgpu/fg/shader_cso.h"

namespace mgpu::fg {

struct HudlessSnapshot {
    // ★ 45 §4（P4）：环深 4 → 6。快照在**帧内**写、producer 在**下一帧 present** 读，
    //   4 深本来就够；加到 6 是给"消费端卡一下/多一帧延迟"留余量（每格 4K R10 ≈ 33 MB，
    //   深度按需）。
    static constexpr uint32_t kRing = 6u;
    Microsoft::WRL::ComPtr<ID3D12RootSignature> rs;
    Microsoft::WRL::ComPtr<ID3D12DescriptorHeap> heap;
    Microsoft::WRL::ComPtr<ID3D12PipelineState> pso;
    Microsoft::WRL::ComPtr<ID3D12Resource> ring[kRing];
    D3D12_RESOURCE_STATES ring_state[kRing] = {};
    uint32_t idx = 0, w = 0, h = 0;
    bool pipe_ready = false;

    bool ensure_pipeline(ID3D12Device* d12) {
        if (pipe_ready) { return true; }
        if (d12 == nullptr) { return false; }
        D3D12_DESCRIPTOR_RANGE r[2]{};
        r[0].RangeType = D3D12_DESCRIPTOR_RANGE_TYPE_SRV; r[0].NumDescriptors = 1; r[0].BaseShaderRegister = 0;
        r[1].RangeType = D3D12_DESCRIPTOR_RANGE_TYPE_UAV; r[1].NumDescriptors = 1; r[1].BaseShaderRegister = 0;
        r[1].OffsetInDescriptorsFromTableStart = D3D12_DESCRIPTOR_RANGE_OFFSET_APPEND;
        D3D12_ROOT_PARAMETER p{};
        p.ParameterType = D3D12_ROOT_PARAMETER_TYPE_DESCRIPTOR_TABLE;
        p.DescriptorTable.NumDescriptorRanges = 2;
        p.DescriptorTable.pDescriptorRanges = r;
        p.ShaderVisibility = D3D12_SHADER_VISIBILITY_ALL;
        D3D12_ROOT_SIGNATURE_DESC rsd{};
        rsd.NumParameters = 1; rsd.pParameters = &p;
        Microsoft::WRL::ComPtr<ID3DBlob> sig, err;
        if (FAILED(D3D12SerializeRootSignature(&rsd, D3D_ROOT_SIGNATURE_VERSION_1, &sig, &err))) {
            return false;
        }
        if (FAILED(d12->CreateRootSignature(0, sig->GetBufferPointer(), sig->GetBufferSize(),
                                            IID_PPV_ARGS(&rs)))) {
            return false;
        }
        D3D12_DESCRIPTOR_HEAP_DESC hd{};
        hd.Type = D3D12_DESCRIPTOR_HEAP_TYPE_CBV_SRV_UAV;
        hd.NumDescriptors = 2; hd.Flags = D3D12_DESCRIPTOR_HEAP_FLAG_SHADER_VISIBLE;
        if (FAILED(d12->CreateDescriptorHeap(&hd, IID_PPV_ARGS(&heap)))) { return false; }
        void* raw = nullptr; const char* how = nullptr;
        if (!pso_from_cso_or_dev(d12, rs.Get(), "hudless_to_pq",
                                 "shaders/hudless_to_pq.hlsl", "main", &raw, &how)) {
            std::printf("[hudless] to_pq pso unavailable (cso missing / dev compile off)\n");
            return false;
        }
        pso.Attach(static_cast<ID3D12PipelineState*>(raw));
        std::printf("[hudless] to_pq pso=%s (scRGB->PQ)\n", (how != nullptr) ? how : "?");
        pipe_ready = true;
        return true;
    }
    bool ensure_ring(ID3D12Device* d12, uint32_t width, uint32_t height) {
        if (d12 == nullptr || width < 16u || height < 16u) { return false; }
        if (ring[0] && w == width && h == height) { return true; }
        for (auto& t : ring) { t.Reset(); }
        D3D12_RESOURCE_DESC rd{};
        rd.Dimension = D3D12_RESOURCE_DIMENSION_TEXTURE2D;
        rd.Width = width; rd.Height = height;
        rd.DepthOrArraySize = 1; rd.MipLevels = 1;
        rd.Format = DXGI_FORMAT_R10G10B10A2_UNORM;
        rd.SampleDesc.Count = 1;
        rd.Layout = D3D12_TEXTURE_LAYOUT_UNKNOWN;
        rd.Flags = D3D12_RESOURCE_FLAG_ALLOW_UNORDERED_ACCESS;
        D3D12_HEAP_PROPERTIES hp{}; hp.Type = D3D12_HEAP_TYPE_DEFAULT;
        hp.CreationNodeMask = 1; hp.VisibleNodeMask = 1;
        for (uint32_t i = 0; i < 4u; ++i) {
            if (FAILED(d12->CreateCommittedResource(&hp, D3D12_HEAP_FLAG_NONE, &rd,
                                                    D3D12_RESOURCE_STATE_COMMON, nullptr,
                                                    IID_PPV_ARGS(&ring[i])))) {
                return false;
            }
            ring_state[i] = D3D12_RESOURCE_STATE_COMMON;
        }
        w = width; h = height; idx = 0;
        return true;
    }

    // 返回稳定快照（R10 PQ）；失败返回 nullptr（调用方当作"本帧没有 HUDless"）。
    // cp_uav_quirk = CP2077 的"声明 PIXEL|NON_PIXEL 实际 UAV"。
    ID3D12Resource* capture(ID3D12Device* d12, ID3D12GraphicsCommandList* cl,
                            ID3D12Resource* src, D3D12_RESOURCE_STATES src_state,
                            uint32_t width, uint32_t height, bool cp_uav_quirk) {
        if (d12 == nullptr || cl == nullptr || src == nullptr) { return nullptr; }
        const D3D12_RESOURCE_DESC sd = src->GetDesc();
        if (sd.Dimension != D3D12_RESOURCE_DIMENSION_TEXTURE2D) { return nullptr; }
        const bool fp16 = (sd.Format == DXGI_FORMAT_R16G16B16A16_FLOAT ||
                           sd.Format == DXGI_FORMAT_R16G16B16A16_TYPELESS);
        const bool r10  = (sd.Format == DXGI_FORMAT_R10G10B10A2_UNORM);
        if (!fp16 && !r10) { return nullptr; }      // 其它格式不做快照（宁可不糊）
        if (!ensure_ring(d12, width, height)) { return nullptr; }
        if (fp16 && !ensure_pipeline(d12)) { return nullptr; }

        // CP2077 quirk：声明 PIXEL|NON_PIXEL 实际是 UAV（用声明态 barrier 读到黑）
        D3D12_RESOURCE_STATES before = src_state;
        if (cp_uav_quirk &&
            before == (D3D12_RESOURCE_STATE_PIXEL_SHADER_RESOURCE |
                       D3D12_RESOURCE_STATE_NON_PIXEL_SHADER_RESOURCE)) {
            before = D3D12_RESOURCE_STATE_UNORDERED_ACCESS;
        }
        auto bar = [&](ID3D12Resource* r, D3D12_RESOURCE_STATES a, D3D12_RESOURCE_STATES b) {
            if (r == nullptr || a == b) { return; }
            D3D12_RESOURCE_BARRIER t{};
            t.Type = D3D12_RESOURCE_BARRIER_TYPE_TRANSITION;
            t.Transition.pResource = r;
            t.Transition.Subresource = D3D12_RESOURCE_BARRIER_ALL_SUBRESOURCES;
            t.Transition.StateBefore = a;
            t.Transition.StateAfter = b;
            cl->ResourceBarrier(1, &t);
        };
        ID3D12Resource* out = ring[idx].Get();
        if (!fp16) {
            // 源已是 R10：只需要稳定拷贝（onlyValidNow 的资源之后会被复用）
            bar(src, before, D3D12_RESOURCE_STATE_COPY_SOURCE);
            bar(out, ring_state[idx], D3D12_RESOURCE_STATE_COPY_DEST);
            cl->CopyResource(out, src);
            bar(out, D3D12_RESOURCE_STATE_COPY_DEST, D3D12_RESOURCE_STATE_COPY_SOURCE);
            bar(src, D3D12_RESOURCE_STATE_COPY_SOURCE, before);
        } else {
            const auto inc = d12->GetDescriptorHandleIncrementSize(
                D3D12_DESCRIPTOR_HEAP_TYPE_CBV_SRV_UAV);
            D3D12_CPU_DESCRIPTOR_HANDLE cpu = heap->GetCPUDescriptorHandleForHeapStart();
            D3D12_SHADER_RESOURCE_VIEW_DESC sv{};
            sv.Format = DXGI_FORMAT_R16G16B16A16_FLOAT;
            sv.ViewDimension = D3D12_SRV_DIMENSION_TEXTURE2D;
            sv.Shader4ComponentMapping = D3D12_DEFAULT_SHADER_4_COMPONENT_MAPPING;
            sv.Texture2D.MipLevels = 1;
            d12->CreateShaderResourceView(src, &sv, cpu);
            D3D12_CPU_DESCRIPTOR_HANDLE c2 = cpu; c2.ptr += inc;
            D3D12_UNORDERED_ACCESS_VIEW_DESC uv{};
            uv.Format = DXGI_FORMAT_R10G10B10A2_UNORM;
            uv.ViewDimension = D3D12_UAV_DIMENSION_TEXTURE2D;
            d12->CreateUnorderedAccessView(out, nullptr, &uv, c2);

            bar(src, before, D3D12_RESOURCE_STATE_NON_PIXEL_SHADER_RESOURCE);
            bar(out, ring_state[idx], D3D12_RESOURCE_STATE_UNORDERED_ACCESS);
            ID3D12DescriptorHeap* heaps[1] = { heap.Get() };
            cl->SetDescriptorHeaps(1, heaps);
            cl->SetComputeRootSignature(rs.Get());
            cl->SetPipelineState(pso.Get());
            cl->SetComputeRootDescriptorTable(0, heap->GetGPUDescriptorHandleForHeapStart());
            cl->Dispatch((width + 15u) / 16u, (height + 15u) / 16u, 1);
            {
                D3D12_RESOURCE_BARRIER u{};
                u.Type = D3D12_RESOURCE_BARRIER_TYPE_UAV;
                u.UAV.pResource = out;
                cl->ResourceBarrier(1, &u);
            }
            bar(out, D3D12_RESOURCE_STATE_UNORDERED_ACCESS,
                D3D12_RESOURCE_STATE_COPY_SOURCE);
            bar(src, D3D12_RESOURCE_STATE_NON_PIXEL_SHADER_RESOURCE, before);
        }
        ring_state[idx] = D3D12_RESOURCE_STATE_COPY_SOURCE;
        idx = (idx + 1u) % kRing;          // ★ P4：环深 6（不是 2 的幂，必须取模）
        return out;
    }


};

}  // namespace mgpu::fg
#endif  // _WIN32
