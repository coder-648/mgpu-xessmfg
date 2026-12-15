// ============================================================================
//  mgpu_xessmfg / fg / hudless_lut_win.h
//
//  HUDless patch 的 3D LUT 颜色映射（照 lock_frame 的 patch_lut3d 系列，2026-12-11）：
//    · WGC 抓到的颜色与 patch（渲染卡 PQ）存在系统性差异（主要是亮度）→ 直接拼接会有接缝；
//    · 每帧用"支撑外"的 (patch 码, present 码) 配对统计 33^3 LUT（patch 码 -> present 码），
//      带时间平滑（decay 0.92 ≈ 12 帧记忆）；
//    · 支撑内的 patch 像素先用 LUT 映射，再交给 hudless_reconstruct（那个 pass 不改）。
//    · 任何一步失败 → 返回 nullptr，调用方退回"原始 patch"（不会把链路带崩）。
// ============================================================================
#pragma once
#ifdef _WIN32
#include <windows.h>
#include <d3d12.h>
#include <wrl/client.h>
#include <cstdio>
#include <cstring>
#include <cstdlib>
#include "mgpu/fg/shader_cso.h"

namespace mgpu::fg {

struct HudlessLut {
    static constexpr uint32_t N = 33u;
    static constexpr uint32_t kCells = N * N * N;

    Microsoft::WRL::ComPtr<ID3D12Resource> sum[2];      // u32 x4 per cell（ping-pong）
    Microsoft::WRL::ComPtr<ID3D12Resource> lut[2];      // 33^3 RGBA16F（ping-pong）
    Microsoft::WRL::ComPtr<ID3D12Resource> out[2];      // 映射后的 patch（R10，双缓冲：
                                                        //   present 队列还在读上一张时不能重写它）
    uint32_t cur = 0, w = 0, h = 0;
    D3D12_RESOURCE_STATES sum_state[2] = { D3D12_RESOURCE_STATE_COMMON, D3D12_RESOURCE_STATE_COMMON };
    D3D12_RESOURCE_STATES lut_state[2] = { D3D12_RESOURCE_STATE_COMMON, D3D12_RESOURCE_STATE_COMMON };
    D3D12_RESOURCE_STATES out_state[2] = { D3D12_RESOURCE_STATE_COMMON, D3D12_RESOURCE_STATE_COMMON };
    uint32_t out_idx = 0;

    Microsoft::WRL::ComPtr<ID3D12RootSignature> rs_build, rs_fill, rs_apply, rs_final;
    Microsoft::WRL::ComPtr<ID3D12DescriptorHeap> heap;
    Microsoft::WRL::ComPtr<ID3D12PipelineState> pso_build, pso_fill, pso_apply, pso_final;
    bool ready = false;

    static D3D12_DESCRIPTOR_RANGE one(D3D12_DESCRIPTOR_RANGE_TYPE t, UINT reg) {
        D3D12_DESCRIPTOR_RANGE r{};
        r.RangeType = t;
        r.NumDescriptors = 1;
        r.BaseShaderRegister = reg;
        r.OffsetInDescriptorsFromTableStart = 0;
        return r;
    }

    bool ensure(ID3D12Device* d12, uint32_t width, uint32_t height) {
        if (d12 == nullptr || width < 16u || height < 16u) { return false; }
        if (ready && w == width && h == height) { return true; }
        w = width; h = height;

        // sum buffers
        for (uint32_t i = 0; i < 2u; ++i) {
            if (!sum[i]) {
                D3D12_RESOURCE_DESC bd{};
                bd.Dimension = D3D12_RESOURCE_DIMENSION_BUFFER;
                bd.Width = static_cast<UINT64>(kCells) * 4ull * 4ull;
                bd.Height = 1; bd.DepthOrArraySize = 1; bd.MipLevels = 1;
                bd.Format = DXGI_FORMAT_UNKNOWN; bd.SampleDesc.Count = 1;
                bd.Layout = D3D12_TEXTURE_LAYOUT_ROW_MAJOR;
                bd.Flags = D3D12_RESOURCE_FLAG_ALLOW_UNORDERED_ACCESS;
                D3D12_HEAP_PROPERTIES hp{}; hp.Type = D3D12_HEAP_TYPE_DEFAULT;
                hp.CreationNodeMask = 1; hp.VisibleNodeMask = 1;
                if (FAILED(d12->CreateCommittedResource(&hp, D3D12_HEAP_FLAG_NONE, &bd,
                                                        D3D12_RESOURCE_STATE_COMMON, nullptr,
                                                        IID_PPV_ARGS(&sum[i])))) {
                    return false;
                }
            }
        }
        // LUT textures
        for (uint32_t i = 0; i < 2u; ++i) {
            if (!lut[i]) {
                D3D12_RESOURCE_DESC td{};
                td.Dimension = D3D12_RESOURCE_DIMENSION_TEXTURE3D;
                td.Width = N; td.Height = N; td.DepthOrArraySize = static_cast<UINT16>(N);
                td.MipLevels = 1;
                td.Format = DXGI_FORMAT_R16G16B16A16_FLOAT;
                td.SampleDesc.Count = 1;
                td.Layout = D3D12_TEXTURE_LAYOUT_UNKNOWN;
                td.Flags = D3D12_RESOURCE_FLAG_ALLOW_UNORDERED_ACCESS;
                D3D12_HEAP_PROPERTIES hp{}; hp.Type = D3D12_HEAP_TYPE_DEFAULT;
                hp.CreationNodeMask = 1; hp.VisibleNodeMask = 1;
                if (FAILED(d12->CreateCommittedResource(&hp, D3D12_HEAP_FLAG_NONE, &td,
                                                        D3D12_RESOURCE_STATE_COMMON, nullptr,
                                                        IID_PPV_ARGS(&lut[i])))) {
                    return false;
                }
            }
        }
        // 映射输出（R10，双缓冲）
        if (!out[0] || out[0]->GetDesc().Width != width || out[0]->GetDesc().Height != height) {
            out[0].Reset(); out[1].Reset();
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
            for (uint32_t i = 0; i < 2u; ++i) {
                if (FAILED(d12->CreateCommittedResource(&hp, D3D12_HEAP_FLAG_NONE, &rd,
                                                        D3D12_RESOURCE_STATE_COMMON, nullptr,
                                                        IID_PPV_ARGS(&out[i])))) {
                    return false;
                }
            }
            out_state[0] = out_state[1] = D3D12_RESOURCE_STATE_COMMON;
            out_idx = 0;
        }
        // ---- 根签名 / PSO（每个描述符一个 1-range table，避免偏移歧义）----
        auto mk = [&](const char* name, const char* src, int srv_n, int uav_n, int nconst,
                      bool sampler,
                      ID3D12RootSignature** out_rs, ID3D12PipelineState** out_pso) -> bool {
            D3D12_DESCRIPTOR_RANGE rs[3]{};
            D3D12_DESCRIPTOR_RANGE ru[2]{};
            for (int i = 0; i < srv_n; ++i) { rs[i] = one(D3D12_DESCRIPTOR_RANGE_TYPE_SRV, UINT(i)); }
            for (int i = 0; i < uav_n; ++i) { ru[i] = one(D3D12_DESCRIPTOR_RANGE_TYPE_UAV, UINT(i)); }
            D3D12_ROOT_PARAMETER p[5]{};
            UINT np = 0;
            if (nconst > 0) {
                p[np].ParameterType = D3D12_ROOT_PARAMETER_TYPE_32BIT_CONSTANTS;
                p[np].Constants.Num32BitValues = static_cast<UINT>(nconst);
                p[np].Constants.ShaderRegister = 0;
                ++np;
            }
            for (int i = 0; i < srv_n; ++i) {
                p[np].ParameterType = D3D12_ROOT_PARAMETER_TYPE_DESCRIPTOR_TABLE;
                p[np].DescriptorTable.NumDescriptorRanges = 1;
                p[np].DescriptorTable.pDescriptorRanges = &rs[i];
                ++np;
            }
            for (int i = 0; i < uav_n; ++i) {
                p[np].ParameterType = D3D12_ROOT_PARAMETER_TYPE_DESCRIPTOR_TABLE;
                p[np].DescriptorTable.NumDescriptorRanges = 1;
                p[np].DescriptorTable.pDescriptorRanges = &ru[i];
                ++np;
            }
            D3D12_STATIC_SAMPLER_DESC ss{};
            ss.Filter = D3D12_FILTER_MIN_MAG_MIP_LINEAR;
            ss.AddressU = ss.AddressV = ss.AddressW = D3D12_TEXTURE_ADDRESS_MODE_CLAMP;
            ss.ShaderRegister = 0;
            ss.ShaderVisibility = D3D12_SHADER_VISIBILITY_ALL;
            ss.MaxLOD = D3D12_FLOAT32_MAX;
            D3D12_ROOT_SIGNATURE_DESC rsd{};
            rsd.NumParameters = np;
            rsd.pParameters = p;
            rsd.NumStaticSamplers = sampler ? 1u : 0u;
            rsd.pStaticSamplers = sampler ? &ss : nullptr;
            Microsoft::WRL::ComPtr<ID3DBlob> sig, err;
            if (FAILED(D3D12SerializeRootSignature(&rsd, D3D_ROOT_SIGNATURE_VERSION_1, &sig, &err))) {
                return false;
            }
            if (FAILED(d12->CreateRootSignature(0, sig->GetBufferPointer(), sig->GetBufferSize(),
                                               IID_PPV_ARGS(out_rs)))) {
                return false;
            }
            void* raw = nullptr; const char* how = nullptr;
            if (!pso_from_cso_or_dev(d12, *out_rs, name, src, "main", &raw, &how)) { return false; }
            *out_pso = static_cast<ID3D12PipelineState*>(raw);
            return true;
        };
        if (!mk("hudless_lut_build", "shaders/hudless_lut_build.hlsl", 2, 1, 4, false,
                rs_build.GetAddressOf(), pso_build.GetAddressOf()) ||
            !mk("hudless_lut_fill", "shaders/hudless_lut_fill.hlsl", 2, 2, 4, false,
                rs_fill.GetAddressOf(), pso_fill.GetAddressOf()) ||
            !mk("hudless_patch_apply", "shaders/hudless_patch_apply.hlsl", 2, 1, 0, true,
                rs_apply.GetAddressOf(), pso_apply.GetAddressOf()) ||
            !mk("hudless_final", "shaders/hudless_final.hlsl", 3, 1, 0, true,
                rs_final.GetAddressOf(), pso_final.GetAddressOf())) {
            std::printf("[lut] pso unavailable - hudless keeps the raw patch\n");
            return false;
        }
        if (!heap) {
            D3D12_DESCRIPTOR_HEAP_DESC hd{};
            hd.Type = D3D12_DESCRIPTOR_HEAP_TYPE_CBV_SRV_UAV;
            hd.NumDescriptors = 8;
            hd.Flags = D3D12_DESCRIPTOR_HEAP_FLAG_SHADER_VISIBLE;
            if (FAILED(d12->CreateDescriptorHeap(&hd, IID_PPV_ARGS(&heap)))) { return false; }
        }
        std::printf("[lut] ready (33^3, decay=0.92)\n");
        ready = true;
        return true;
    }
    // 返回映射后的 patch（R10，输出尺寸）；任何一步失败 -> nullptr（退回原始 patch）。
    // ★ X1：final_target 非空时走融合 pass（Present + Patch + LUT -> target，直接写 hud.out），
    //   省掉 apply 中间 R10 写读 + hudless_reconstruct 第二个 pass；返回 target（失败仍 nullptr）。
    // ★ X1b：给融合解码 pass 用的当前 LUT 资源 / 是否已有可用 LUT
    ID3D12Resource* cur_lut_res() const { return (lut[0] != nullptr) ? lut[cur].Get() : nullptr; }
    ID3D12Resource* apply(ID3D12Device* d12, ID3D12GraphicsCommandList* cl,
                          ID3D12Resource* present, ID3D12Resource* patch,
                          uint32_t width, uint32_t height,
                          ID3D12Resource* final_target = nullptr, bool force_build = false) {
        // 诊断开关：MGPU_HUDLESS_LUT=0 完全跳过 LUT（只验稀疏码流/其它链路）
        {
            static const bool on = []() {
                const char* e = std::getenv("MGPU_HUDLESS_LUT");
                return !(e != nullptr && e[0] == '0');
            }();
            if (!on) { return nullptr; }
        }
        // 分级开关：1=只 build，2=build+fill，3=全量（默认）。定位非法调用用。
        int stage = 3;
        if (const char* e = std::getenv("MGPU_LUT_STAGE")) { stage = std::atoi(e); }
        if (d12 == nullptr || cl == nullptr || present == nullptr || patch == nullptr) { return nullptr; }
        if (!ensure(d12, width, height)) { return nullptr; }

        const auto inc = d12->GetDescriptorHandleIncrementSize(D3D12_DESCRIPTOR_HEAP_TYPE_CBV_SRV_UAV);
        const D3D12_CPU_DESCRIPTOR_HANDLE cpu0 = heap->GetCPUDescriptorHandleForHeapStart();
        const D3D12_GPU_DESCRIPTOR_HANDLE gpu0 = heap->GetGPUDescriptorHandleForHeapStart();
        auto cpu_at = [&](int i) { D3D12_CPU_DESCRIPTOR_HANDLE h = cpu0; h.ptr += SIZE_T(i) * inc; return h; };
        auto gpu_at = [&](int i) { D3D12_GPU_DESCRIPTOR_HANDLE h = gpu0; h.ptr += UINT64(i) * inc; return h; };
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
        auto uav_bar = [&](ID3D12Resource* r) {
            D3D12_RESOURCE_BARRIER u{};
            u.Type = D3D12_RESOURCE_BARRIER_TYPE_UAV;
            u.UAV.pResource = r;
            cl->ResourceBarrier(1, &u);
        };
        auto srv_tex2d = [&](ID3D12Resource* r, DXGI_FORMAT f, int slot) {
            D3D12_SHADER_RESOURCE_VIEW_DESC sv{};
            sv.Format = f;
            sv.ViewDimension = D3D12_SRV_DIMENSION_TEXTURE2D;
            sv.Shader4ComponentMapping = D3D12_DEFAULT_SHADER_4_COMPONENT_MAPPING;
            sv.Texture2D.MipLevels = 1;
            d12->CreateShaderResourceView(r, &sv, cpu_at(slot));
        };
        auto srv_tex3d = [&](ID3D12Resource* r, int slot) {
            D3D12_SHADER_RESOURCE_VIEW_DESC sv{};
            sv.Format = DXGI_FORMAT_R16G16B16A16_FLOAT;
            sv.ViewDimension = D3D12_SRV_DIMENSION_TEXTURE3D;
            sv.Shader4ComponentMapping = D3D12_DEFAULT_SHADER_4_COMPONENT_MAPPING;
            sv.Texture3D.MipLevels = 1;
            d12->CreateShaderResourceView(r, &sv, cpu_at(slot));
        };
        auto srv_buf = [&](ID3D12Resource* r, int slot) {
            D3D12_SHADER_RESOURCE_VIEW_DESC sv{};
            sv.Format = DXGI_FORMAT_UNKNOWN;
            sv.ViewDimension = D3D12_SRV_DIMENSION_BUFFER;
            sv.Shader4ComponentMapping = D3D12_DEFAULT_SHADER_4_COMPONENT_MAPPING;
            sv.Buffer.StructureByteStride = 4;
            sv.Buffer.NumElements = kCells * 4u;
            d12->CreateShaderResourceView(r, &sv, cpu_at(slot));
        };
        auto uav_buf = [&](ID3D12Resource* r, int slot) {
            D3D12_UNORDERED_ACCESS_VIEW_DESC uv{};
            uv.Format = DXGI_FORMAT_UNKNOWN;
            uv.ViewDimension = D3D12_UAV_DIMENSION_BUFFER;
            uv.Buffer.StructureByteStride = 4;
            uv.Buffer.NumElements = kCells * 4u;
            d12->CreateUnorderedAccessView(r, nullptr, &uv, cpu_at(slot));
        };
        auto uav_tex2d = [&](ID3D12Resource* r, DXGI_FORMAT f, int slot) {
            D3D12_UNORDERED_ACCESS_VIEW_DESC uv{};
            uv.Format = f;
            uv.ViewDimension = D3D12_UAV_DIMENSION_TEXTURE2D;
            d12->CreateUnorderedAccessView(r, nullptr, &uv, cpu_at(slot));
        };
        auto uav_tex3d = [&](ID3D12Resource* r, int slot) {
            D3D12_UNORDERED_ACCESS_VIEW_DESC uv{};
            uv.Format = DXGI_FORMAT_R16G16B16A16_FLOAT;
            uv.ViewDimension = D3D12_UAV_DIMENSION_TEXTURE3D;
            // ★ Texture3D UAV 的 WSize **必须 >=1 或 -1**（0 = 零个 slice -> 设备移除，
            //   调试层原话："WSize (value = 0) must be between 1 and 33, or -1"）。
            uv.Texture3D.MipSlice = 0;
            uv.Texture3D.FirstWSlice = 0;
            uv.Texture3D.WSize = static_cast<UINT>(-1);
            d12->CreateUnorderedAccessView(r, nullptr, &uv, cpu_at(slot));
        };
        auto set_heap = [&]() {
            ID3D12DescriptorHeap* heaps[1] = { heap.Get() };
            cl->SetDescriptorHeaps(1, heaps);
        };
        // ★ X1：融合最终 pass（t0=present t1=patch t2=lut u0=target），直接写 hud.out
        auto run_final = [&](ID3D12Resource* tgt) -> ID3D12Resource* {
            if (!pso_final || tgt == nullptr) { return nullptr; }
            srv_tex2d(present, DXGI_FORMAT_UNKNOWN, 0);
            srv_tex2d(patch, DXGI_FORMAT_UNKNOWN, 1);
            srv_tex3d(lut[cur].Get(), 2);
            uav_tex2d(tgt, DXGI_FORMAT_R10G10B10A2_UNORM, 3);
            bar(present, D3D12_RESOURCE_STATE_COMMON, D3D12_RESOURCE_STATE_NON_PIXEL_SHADER_RESOURCE);
            bar(patch, D3D12_RESOURCE_STATE_COMMON, D3D12_RESOURCE_STATE_NON_PIXEL_SHADER_RESOURCE);
            bar(lut[cur].Get(), D3D12_RESOURCE_STATE_COMMON, D3D12_RESOURCE_STATE_NON_PIXEL_SHADER_RESOURCE);
            bar(tgt, D3D12_RESOURCE_STATE_COMMON, D3D12_RESOURCE_STATE_UNORDERED_ACCESS);
            set_heap();
            cl->SetComputeRootSignature(rs_final.Get());
            cl->SetPipelineState(pso_final.Get());
            cl->SetComputeRootDescriptorTable(0, gpu_at(0));
            cl->SetComputeRootDescriptorTable(1, gpu_at(1));
            cl->SetComputeRootDescriptorTable(2, gpu_at(2));
            cl->SetComputeRootDescriptorTable(3, gpu_at(3));
            cl->Dispatch((width + 7u) / 8u, (height + 7u) / 8u, 1);
            uav_bar(tgt);
            bar(present, D3D12_RESOURCE_STATE_NON_PIXEL_SHADER_RESOURCE, D3D12_RESOURCE_STATE_COMMON);
            bar(patch, D3D12_RESOURCE_STATE_NON_PIXEL_SHADER_RESOURCE, D3D12_RESOURCE_STATE_COMMON);
            bar(lut[cur].Get(), D3D12_RESOURCE_STATE_NON_PIXEL_SHADER_RESOURCE, D3D12_RESOURCE_STATE_COMMON);
            bar(tgt, D3D12_RESOURCE_STATE_UNORDERED_ACCESS, D3D12_RESOURCE_STATE_COMMON);
            return tgt;
        };
        const uint32_t nxt = 1u - cur;
        // C-4：build/fill 默认每 2 帧一次（patch 内容变化慢；LUT 有 decay 记忆）
        static int s_every = -1;
        static uint32_t s_frame = 0;
        if (s_every < 0) {
            int v = 4;   // ★ X1：LUT 是慢变量，默认重建频率 2 → 4 帧（MGPU_LUT_EVERY 可调）
            if (const char* e = std::getenv("MGPU_LUT_EVERY")) { v = std::atoi(e); }
            s_every = (v < 1) ? 1 : ((v > 8) ? 8 : v);
        }
        const bool rebuild = force_build || ((s_frame++ % static_cast<uint32_t>(s_every)) == 0u);
        if (!rebuild) {
            // 跳过 build/fill：融合路径直接用上一张 LUT 做 final
            if (final_target != nullptr) { return run_final(final_target); }
            // 旧路径：直接拿上一张 LUT 做 apply
            srv_tex2d(patch, DXGI_FORMAT_UNKNOWN, 0);
            srv_tex3d(lut[cur].Get(), 1);
            uav_tex2d(out[out_idx].Get(), DXGI_FORMAT_R10G10B10A2_UNORM, 2);
            bar(patch, D3D12_RESOURCE_STATE_COMMON, D3D12_RESOURCE_STATE_NON_PIXEL_SHADER_RESOURCE);
            bar(lut[cur].Get(), D3D12_RESOURCE_STATE_COMMON, D3D12_RESOURCE_STATE_NON_PIXEL_SHADER_RESOURCE);
            bar(out[out_idx].Get(), out_state[out_idx], D3D12_RESOURCE_STATE_UNORDERED_ACCESS);
            set_heap();
            cl->SetComputeRootSignature(rs_apply.Get());
            cl->SetPipelineState(pso_apply.Get());
            cl->SetComputeRootDescriptorTable(0, gpu_at(0));
            cl->SetComputeRootDescriptorTable(1, gpu_at(1));
            cl->SetComputeRootDescriptorTable(2, gpu_at(2));
            cl->Dispatch((width + 7u) / 8u, (height + 7u) / 8u, 1);
            uav_bar(out[out_idx].Get());
            bar(patch, D3D12_RESOURCE_STATE_NON_PIXEL_SHADER_RESOURCE, D3D12_RESOURCE_STATE_COMMON);
            bar(lut[cur].Get(), D3D12_RESOURCE_STATE_NON_PIXEL_SHADER_RESOURCE, D3D12_RESOURCE_STATE_COMMON);
            bar(out[out_idx].Get(), D3D12_RESOURCE_STATE_UNORDERED_ACCESS, D3D12_RESOURCE_STATE_COMMON);
            out_state[out_idx] = D3D12_RESOURCE_STATE_COMMON;
            ID3D12Resource* fast = out[out_idx].Get();
            out_idx ^= 1u;
            return fast;
        }

        // ---- 1) build：统计 (patch 码 -> present 码) ----
        srv_tex2d(present, DXGI_FORMAT_UNKNOWN, 0);
        srv_tex2d(patch, DXGI_FORMAT_UNKNOWN, 1);
        uav_buf(sum[cur].Get(), 2);
        bar(present, D3D12_RESOURCE_STATE_COMMON, D3D12_RESOURCE_STATE_NON_PIXEL_SHADER_RESOURCE);
        bar(patch, D3D12_RESOURCE_STATE_COMMON, D3D12_RESOURCE_STATE_NON_PIXEL_SHADER_RESOURCE);
        bar(sum[cur].Get(), sum_state[cur], D3D12_RESOURCE_STATE_UNORDERED_ACCESS);
        set_heap();
        cl->SetComputeRootSignature(rs_build.Get());
        cl->SetPipelineState(pso_build.Get());
        {
            const uint32_t cb[4] = { width, height, 4u, N };
            cl->SetComputeRoot32BitConstants(0, 4, cb, 0);
        }
        cl->SetComputeRootDescriptorTable(1, gpu_at(0));
        cl->SetComputeRootDescriptorTable(2, gpu_at(1));
        cl->SetComputeRootDescriptorTable(3, gpu_at(2));
        {
            const uint32_t sx = (width + 3u) / 4u, sy = (height + 3u) / 4u;
            cl->Dispatch((sx + 7u) / 8u, (sy + 7u) / 8u, 1);
        }
        uav_bar(sum[cur].Get());
        sum_state[cur] = D3D12_RESOURCE_STATE_UNORDERED_ACCESS;
        if (stage <= 1) {
            bar(present, D3D12_RESOURCE_STATE_NON_PIXEL_SHADER_RESOURCE, D3D12_RESOURCE_STATE_COMMON);
            bar(patch, D3D12_RESOURCE_STATE_NON_PIXEL_SHADER_RESOURCE, D3D12_RESOURCE_STATE_COMMON);
            return nullptr;
        }
        // ---- 2) fill：sum -> LUT（含时间平滑），并把另一张 sum 清零 ----
        srv_buf(sum[cur].Get(), 0);
        srv_tex3d(lut[cur].Get(), 1);
        uav_buf(sum[nxt].Get(), 2);
        uav_tex3d(lut[nxt].Get(), 3);
        bar(sum[cur].Get(), sum_state[cur], D3D12_RESOURCE_STATE_NON_PIXEL_SHADER_RESOURCE);
        bar(lut[cur].Get(), lut_state[cur], D3D12_RESOURCE_STATE_NON_PIXEL_SHADER_RESOURCE);
        bar(sum[nxt].Get(), sum_state[nxt], D3D12_RESOURCE_STATE_UNORDERED_ACCESS);
        bar(lut[nxt].Get(), lut_state[nxt], D3D12_RESOURCE_STATE_UNORDERED_ACCESS);
        set_heap();
        cl->SetComputeRootSignature(rs_fill.Get());
        cl->SetPipelineState(pso_fill.Get());
        {
            float decay = 0.92f;
            uint32_t bits = 0;
            std::memcpy(&bits, &decay, sizeof(bits));
            const uint32_t cb[4] = { N, bits, 0u, 0u };
            cl->SetComputeRoot32BitConstants(0, 4, cb, 0);
        }
        cl->SetComputeRootDescriptorTable(1, gpu_at(0));
        cl->SetComputeRootDescriptorTable(2, gpu_at(1));
        cl->SetComputeRootDescriptorTable(3, gpu_at(2));
        cl->SetComputeRootDescriptorTable(4, gpu_at(3));
        cl->Dispatch((N + 3u) / 4u, (N + 3u) / 4u, (N + 3u) / 4u);
        uav_bar(lut[nxt].Get());
        bar(present, D3D12_RESOURCE_STATE_NON_PIXEL_SHADER_RESOURCE, D3D12_RESOURCE_STATE_COMMON);
        bar(patch, D3D12_RESOURCE_STATE_NON_PIXEL_SHADER_RESOURCE, D3D12_RESOURCE_STATE_COMMON);
        bar(sum[cur].Get(), D3D12_RESOURCE_STATE_NON_PIXEL_SHADER_RESOURCE, D3D12_RESOURCE_STATE_COMMON);
        bar(lut[cur].Get(), D3D12_RESOURCE_STATE_NON_PIXEL_SHADER_RESOURCE, D3D12_RESOURCE_STATE_COMMON);
        bar(sum[nxt].Get(), D3D12_RESOURCE_STATE_UNORDERED_ACCESS, D3D12_RESOURCE_STATE_COMMON);
        bar(lut[nxt].Get(), D3D12_RESOURCE_STATE_UNORDERED_ACCESS, D3D12_RESOURCE_STATE_COMMON);
        sum_state[cur] = sum_state[nxt] = D3D12_RESOURCE_STATE_COMMON;
        lut_state[cur] = lut_state[nxt] = D3D12_RESOURCE_STATE_COMMON;
        cur = nxt;   // 新 LUT 生效；sum[cur] 已经在上一步被清零（下一帧 build 直接写它）
        if (stage <= 2) { return nullptr; }
        if (final_target != nullptr) { return run_final(final_target); }

        // ---- 3) apply：patch --LUT--> out ----
        srv_tex2d(patch, DXGI_FORMAT_UNKNOWN, 0);
        srv_tex3d(lut[cur].Get(), 1);
        uav_tex2d(out[out_idx].Get(), DXGI_FORMAT_R10G10B10A2_UNORM, 2);
        bar(patch, D3D12_RESOURCE_STATE_COMMON, D3D12_RESOURCE_STATE_NON_PIXEL_SHADER_RESOURCE);
        bar(lut[cur].Get(), D3D12_RESOURCE_STATE_COMMON, D3D12_RESOURCE_STATE_NON_PIXEL_SHADER_RESOURCE);
        bar(out[out_idx].Get(), out_state[out_idx], D3D12_RESOURCE_STATE_UNORDERED_ACCESS);
        set_heap();
        cl->SetComputeRootSignature(rs_apply.Get());
        cl->SetPipelineState(pso_apply.Get());
        cl->SetComputeRootDescriptorTable(0, gpu_at(0));
        cl->SetComputeRootDescriptorTable(1, gpu_at(1));
        cl->SetComputeRootDescriptorTable(2, gpu_at(2));
        cl->Dispatch((width + 7u) / 8u, (height + 7u) / 8u, 1);
        uav_bar(out[out_idx].Get());
        bar(patch, D3D12_RESOURCE_STATE_NON_PIXEL_SHADER_RESOURCE, D3D12_RESOURCE_STATE_COMMON);
        bar(lut[cur].Get(), D3D12_RESOURCE_STATE_NON_PIXEL_SHADER_RESOURCE, D3D12_RESOURCE_STATE_COMMON);
        bar(out[out_idx].Get(), D3D12_RESOURCE_STATE_UNORDERED_ACCESS, D3D12_RESOURCE_STATE_COMMON);
        out_state[out_idx] = D3D12_RESOURCE_STATE_COMMON;
        ID3D12Resource* result = out[out_idx].Get();
        out_idx ^= 1u;
        return result;
    }


};

}  // namespace mgpu::fg
#endif  // _WIN32
