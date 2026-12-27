// ============================================================================
//  mgpu_xessmfg / fg / colour_bridge_win.h
//
//  颜色处理链路（Windows）：WGC(BGRA8) -> D3D12 SRV -> 计算 pass -> R10G10B10A2_UNORM
//  sink。XeFG 只接受 R10G10B10A2（HDR10）作为颜色输入：SDR 桌面写 sRGB 编码值，
//  HDR（MGPU_HDR=1）写 PQ。sink 同时用作 HUDless tag 与 backbuffer 拷贝源。
//  D3D11 侧用 NT 句柄 + KEYEDMUTEX（旧式 MISC_SHARED 在 D3D12 侧读不到内容 → 黑屏）。
// ============================================================================
#pragma once
#ifdef _WIN32
#include <windows.h>
#include <d3d11.h>
#include <d3d11_4.h>     // ID3D11Fence / ID3D11Device5 / ID3D11DeviceContext4（跨设备共享 fence）
#include <d3d12.h>
#include <dxgi1_2.h>
#include <d3dcompiler.h>
#include <wrl/client.h>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include "mgpu/core/env_flag.h"
#include "mgpu/fg/shader_cso.h"

namespace mgpu::fg {

struct ColourBridge {
    // 颜色模式：0 = 直通, 1 = scRGB 线性 -> PQ(HDR10), 2 = scRGB 线性 -> sRGB(SDR)
    void set_mode(uint32_t m) { mode = m; }

    Microsoft::WRL::ComPtr<ID3D11Device> d11;
    Microsoft::WRL::ComPtr<ID3D11DeviceContext> ctx;
    Microsoft::WRL::ComPtr<ID3D11Texture2D> tex;     // 共享的 D3D11 颜色
    Microsoft::WRL::ComPtr<IDXGIKeyedMutex> mutex;   // 已废弃（保留字段兼容）
    Microsoft::WRL::ComPtr<ID3D11Fence>     f11;     // 共享 fence（D3D11 侧）
    Microsoft::WRL::ComPtr<ID3D12Fence>     f12;     // 同一 fence（D3D12 侧）
    Microsoft::WRL::ComPtr<ID3D11DeviceContext4> ctx4;
    uint64_t fv = 0;                                 // 共享 fence 计数
    uint64_t fv_written = 0;                         // D3D11 已写完的值
    uint64_t fv_read = 0;                            // D3D12 已读完的值
    Microsoft::WRL::ComPtr<ID3D12Resource>  res;     // D3D12 侧打开的共享源（**不能**在它上面建 SRV）
    Microsoft::WRL::ComPtr<ID3D12Resource>  res_local; // 本地副本：SRV 建在这里（老消费者 g_hist 同形）
    Microsoft::WRL::ComPtr<ID3D12Resource>  sink;    // 当前 R10G10B10A2 输出（UAV，最后写入的那张）
    Microsoft::WRL::ComPtr<ID3D12Resource>  sinkA_;  // 双 sink：convert 交替写入，避免覆盖上一帧
    Microsoft::WRL::ComPtr<ID3D12Resource>  sinkB_;
    // ★ 2026-12-25（消费卡·颜色预取）：stream direct 用 4 张 sink 环（A→B→C→D）。
    //   预取会在「上一批还在呈现」时就解下一帧颜色，2 张不够（会覆盖正在被 Execute/呈现用的那张）。
    Microsoft::WRL::ComPtr<ID3D12Resource>  sinkC_, sinkD_;
    // ★ 2026-12-16（颜色流协议 stream）：D3D12 直接纹理源（不经 WGC / D3D11）。
    //   consumer 的 copy_colour_to_tex 把共享 raw buffer 拷进 stream_tex_（NON_PIXEL_SRV），
    //   convert() 直接用它在 res_local 的位置上采样（write_srv 绑定它），无需 D3D11 共享纹理。
    bool     stream_src_ = false;
    uint32_t stream_w_ = 0u, stream_h_ = 0u;
    DXGI_FORMAT stream_fmt_ = DXGI_FORMAT_UNKNOWN;
    Microsoft::WRL::ComPtr<ID3D12Resource> stream_tex_;
    // ★ 2026-12-19：stream 直通快路径（源=R10 输出参考，格式=sink 格式）——
    //   直接把共享颜色 buffer 拷进双 sink（跳过 convert pass / 中间流纹理 / 色彩数学）。
    bool     direct_sink_ = false;
    bool     direct_ready_ = false;   // 本帧 sink 已由 direct 写入 → convert() 空操作
    Microsoft::WRL::ComPtr<ID3D12Resource> pending_sink_;
    Microsoft::WRL::ComPtr<ID3D12DescriptorHeap> heap;
    Microsoft::WRL::ComPtr<ID3D12RootSignature> rs;
    Microsoft::WRL::ComPtr<ID3D12PipelineState> pso;
    uint32_t w = 0, h = 0;                           // 输出（sink）尺寸
    uint32_t src_w = 0, src_h = 0;                   // 源（WGC 帧）原生尺寸，可与 w/h 不同
    DXGI_FORMAT src_fmt = DXGI_FORMAT_R8G8B8A8_UNORM;  // 源格式：WGC 可能是 BGRA8 或 FP16(HDR)
    uint32_t mode = 0;                               // 0 = sRGB(SDR), 1 = PQ(HDR)
    ID3D12Device* d12_ = nullptr;                    // 供源重建（切分辨率）时重写 SRV
    ID3D11Device* dev_ = nullptr;
    bool     ready_ = false;
    uint32_t copy_check_n = 0;
    uint32_t copy_fail_n = 0;
    bool     direct_srv_ = false;   // ★ 实验：直接在共享 res 上建 SRV（跳过 res_local CopyResource）
    // ★ X2：D3D11 compute 直转（WGC FP16 -> 共享 R10），D3D12 只做本地 sink CopyResource
    bool     d11_conv_ = false;
    bool     d11_ready_ = false;
    Microsoft::WRL::ComPtr<ID3D11Texture2D> d11_r10_;
    Microsoft::WRL::ComPtr<ID3D12Resource> shared_r10_;
    Microsoft::WRL::ComPtr<ID3D11UnorderedAccessView> uav_r10_;
    Microsoft::WRL::ComPtr<ID3D11VertexShader> vs_d11_;
    Microsoft::WRL::ComPtr<ID3D11PixelShader> ps_d11_;
    Microsoft::WRL::ComPtr<ID3D11RenderTargetView> rtv_r10_;
    Microsoft::WRL::ComPtr<ID3D11RasterizerState> rs_d11_;
    Microsoft::WRL::ComPtr<ID3D11DepthStencilState> ds_d11_;
    Microsoft::WRL::ComPtr<ID3D11SamplerState> samp_d11_;
    Microsoft::WRL::ComPtr<ID3D11Buffer> cb_d11_;


    // 描述符 0 = 源 SRV；源重建后必须重写。
    bool write_srv() {
        if (!heap || d12_ == nullptr) { return false; }
        // ★ 2026-12-14：MGPU_COLOUR_DIRECT_SRV=1 时直接在共享 res 上建 SRV（跳过本地副本）。
        // ★ 2026-12-16：颜色流 stream 模式下源是本地 D3D12 纹理 stream_tex_。
        ID3D12Resource* sres = stream_src_ ? stream_tex_.Get()
                             : ((direct_srv_ && res != nullptr) ? res.Get() : res_local.Get());
        if (sres == nullptr) { return false; }
        D3D12_SHADER_RESOURCE_VIEW_DESC sv{};
        sv.Format = src_fmt;   // 必须与资源格式同一族（WGC 是 B8G8R8A8，写死 R8G8B8A8 会 INVALID_CALL）
        sv.ViewDimension = D3D12_SRV_DIMENSION_TEXTURE2D;
        sv.Shader4ComponentMapping = D3D12_DEFAULT_SHADER_4_COMPONENT_MAPPING;
        sv.Texture2D.MipLevels = 1;
        const D3D12_CPU_DESCRIPTOR_HANDLE base = heap->GetCPUDescriptorHandleForHeapStart();
        d12_->CreateShaderResourceView(sres, &sv, base);
        // 双 sink 的两张表各自需要一份 SRV：[0]=SRV_A, [1]=UAV_A, [2]=SRV_B, [3]=UAV_B
        const UINT inc = d12_->GetDescriptorHandleIncrementSize(
            D3D12_DESCRIPTOR_HEAP_TYPE_CBV_SRV_UAV);
        D3D12_CPU_DESCRIPTOR_HANDLE srv_b = base; srv_b.ptr += inc * 2u;
        d12_->CreateShaderResourceView(sres, &sv, srv_b);
        std::printf("[colour] after CreateSRV removed=0x%08lX\n",
                    static_cast<unsigned long>(d12_->GetDeviceRemovedReason()));
        std::fflush(stdout);
        return true;
    }

    bool make_source(ID3D12Device* d12, ID3D11Device* dev, uint32_t sw, uint32_t sh,
                     DXGI_FORMAT sfmt = DXGI_FORMAT_R8G8B8A8_UNORM) {
        // 与老消费者 060_frame_io.inc:26-70 逐行一致（这是在本机被验证过的写法）：
        //   D3D11 建 NTHANDLE|KEYEDMUTEX 纹理 → CreateSharedHandle → D3D12 OpenSharedHandle。
        D3D11_TEXTURE2D_DESC td{};
        td.Width = sw; td.Height = sh; td.MipLevels = 1; td.ArraySize = 1;
        td.Format = sfmt; td.SampleDesc.Count = 1;
        td.Usage = D3D11_USAGE_DEFAULT;
        td.BindFlags = D3D11_BIND_SHADER_RESOURCE;
        td.MiscFlags = D3D11_RESOURCE_MISC_SHARED_NTHANDLE |
                       D3D11_RESOURCE_MISC_SHARED_KEYEDMUTEX;
        HRESULT hr = dev->CreateTexture2D(&td, nullptr, &tex);
        if (FAILED(hr)) { std::printf("[colour] create tex hr=0x%08lX\n", (unsigned long)hr); return false; }
        if (FAILED(tex.As(&mutex))) { std::printf("[colour] keyed mutex unavailable\n"); return false; }
        Microsoft::WRL::ComPtr<IDXGIResource1> dxgi_res;
        if (FAILED(tex.As(&dxgi_res))) { return false; }
        HANDLE shared = nullptr;
        hr = dxgi_res->CreateSharedHandle(nullptr, GENERIC_ALL, nullptr, &shared);
        if (FAILED(hr)) { std::printf("[colour] CreateSharedHandle hr=0x%08lX\n", (unsigned long)hr); return false; }
        hr = d12->OpenSharedHandle(shared, IID_PPV_ARGS(&res));
        CloseHandle(shared);
        if (d12 != nullptr) {
            std::printf("[colour] after OpenSharedHandle: hr=0x%08lX removed=0x%08lX\n",
                        (unsigned long)hr,
                        (unsigned long)d12->GetDeviceRemovedReason());
            std::fflush(stdout);
        }
        if (FAILED(hr)) { std::printf("[colour] OpenSharedHandle hr=0x%08lX\n", (unsigned long)hr); return false; }
        // 本地副本：共享纹理上建 SRV 会返回 DXGI_ERROR_INVALID_CALL（实测 0x887A0001），
        // 老消费者也是先 CopyResource 到 g_hist 再采样。
        D3D12_RESOURCE_DESC ld{};
        ld.Dimension = D3D12_RESOURCE_DIMENSION_TEXTURE2D;
        ld.Width = sw; ld.Height = sh; ld.DepthOrArraySize = 1; ld.MipLevels = 1;
        ld.Format = sfmt; ld.SampleDesc.Count = 1;
        D3D12_HEAP_PROPERTIES lhp{}; lhp.Type = D3D12_HEAP_TYPE_DEFAULT;
        lhp.CreationNodeMask = 1; lhp.VisibleNodeMask = 1;
        const HRESULT hl = d12->CreateCommittedResource(&lhp, D3D12_HEAP_FLAG_NONE, &ld,
                                                       D3D12_RESOURCE_STATE_COMMON, nullptr,
                                                       IID_PPV_ARGS(&res_local));
        if (FAILED(hl)) { std::printf("[colour] local copy tex hr=0x%08lX\n", (unsigned long)hl); return false; }
        src_w = sw; src_h = sh; src_fmt = sfmt;
        direct_srv_ = mgpu::env_flag_value(std::getenv("MGPU_COLOUR_DIRECT_SRV"), false);
        return write_srv();
    }

    bool make_sink(ID3D12Device* d12) {
        D3D12_RESOURCE_DESC rd{};
        rd.Dimension = D3D12_RESOURCE_DIMENSION_TEXTURE2D;
        rd.Width = w; rd.Height = h;
        rd.DepthOrArraySize = 1; rd.MipLevels = 1;
        rd.Format = DXGI_FORMAT_R10G10B10A2_UNORM;
        rd.SampleDesc.Count = 1;
        rd.Flags = D3D12_RESOURCE_FLAG_ALLOW_UNORDERED_ACCESS;
        D3D12_HEAP_PROPERTIES hp{}; hp.Type = D3D12_HEAP_TYPE_DEFAULT;
        hp.CreationNodeMask = 1; hp.VisibleNodeMask = 1;
        HRESULT hsink = d12->CreateCommittedResource(&hp, D3D12_HEAP_FLAG_NONE, &rd,
                                                D3D12_RESOURCE_STATE_COMMON, nullptr,
                                                IID_PPV_ARGS(&sinkA_));
        if (FAILED(hsink)) { std::printf("[colour] sink tex hr=0x%08lX\n", (unsigned long)hsink); return false; }
        hsink = d12->CreateCommittedResource(&hp, D3D12_HEAP_FLAG_NONE, &rd,
                                             D3D12_RESOURCE_STATE_COMMON, nullptr,
                                             IID_PPV_ARGS(&sinkB_));
        if (FAILED(hsink)) { std::printf("[colour] sinkB tex hr=0x%08lX\n", (unsigned long)hsink); return false; }
        sinkC_.Reset(); sinkD_.Reset();   // ★ 2026-12-25：重建时作废，由 ensure_direct_sink 按新尺寸懒建
        sink = sinkA_;
        D3D12_DESCRIPTOR_HEAP_DESC hd{};
        hd.Type = D3D12_DESCRIPTOR_HEAP_TYPE_CBV_SRV_UAV;
        hd.NumDescriptors = 4; hd.Flags = D3D12_DESCRIPTOR_HEAP_FLAG_SHADER_VISIBLE;
        const HRESULT hheap = d12->CreateDescriptorHeap(&hd, IID_PPV_ARGS(&heap));
        if (FAILED(hheap)) { std::printf("[colour] heap hr=0x%08lX\n", (unsigned long)hheap); return false; }
        const auto inc = d12->GetDescriptorHandleIncrementSize(D3D12_DESCRIPTOR_HEAP_TYPE_CBV_SRV_UAV);
        const D3D12_CPU_DESCRIPTOR_HANDLE cpu = heap->GetCPUDescriptorHandleForHeapStart();
        D3D12_UNORDERED_ACCESS_VIEW_DESC uv{};
        uv.Format = DXGI_FORMAT_R10G10B10A2_UNORM;
        uv.ViewDimension = D3D12_UAV_DIMENSION_TEXTURE2D;
        D3D12_CPU_DESCRIPTOR_HANDLE cpu_uav = cpu; cpu_uav.ptr += inc;
        d12->CreateUnorderedAccessView(sinkA_.Get(), nullptr, &uv, cpu_uav);
        D3D12_CPU_DESCRIPTOR_HANDLE cpu_uav_b = cpu; cpu_uav_b.ptr += inc * 3u;
        d12->CreateUnorderedAccessView(sinkB_.Get(), nullptr, &uv, cpu_uav_b);
        std::printf("[colour] after sink+UAV removed=0x%08lX\n",
                    static_cast<unsigned long>(d12->GetDeviceRemovedReason()));
        std::fflush(stdout);
        return true;
    }
    bool make_pipeline(ID3D12Device* d12) {
        // 两个范围：t0 = SRV，u0 = UAV（漏掉 UAV 会让 CreateComputePipelineState
        // 在 AMD 驱动上返回 E_INVALIDARG —— shader 写了 u0 却没被根签名绑定）。
        D3D12_DESCRIPTOR_RANGE ranges[2]{};
        ranges[0].RangeType = D3D12_DESCRIPTOR_RANGE_TYPE_SRV;
        ranges[0].NumDescriptors = 1; ranges[0].BaseShaderRegister = 0;
        ranges[1].RangeType = D3D12_DESCRIPTOR_RANGE_TYPE_UAV;
        ranges[1].NumDescriptors = 1; ranges[1].BaseShaderRegister = 0;
        ranges[1].OffsetInDescriptorsFromTableStart = D3D12_DESCRIPTOR_RANGE_OFFSET_APPEND;
        D3D12_ROOT_PARAMETER params[2]{};
        params[0].ParameterType = D3D12_ROOT_PARAMETER_TYPE_32BIT_CONSTANTS;
        params[0].Constants.Num32BitValues = 3;
        params[0].Constants.ShaderRegister = 0;
        params[0].ShaderVisibility = D3D12_SHADER_VISIBILITY_ALL;
        params[1].ParameterType = D3D12_ROOT_PARAMETER_TYPE_DESCRIPTOR_TABLE;
        params[1].DescriptorTable.NumDescriptorRanges = 2;
        params[1].DescriptorTable.pDescriptorRanges = ranges;
        params[1].ShaderVisibility = D3D12_SHADER_VISIBILITY_ALL;
        D3D12_STATIC_SAMPLER_DESC ss{};
        ss.Filter = D3D12_FILTER_MIN_MAG_MIP_LINEAR;
        ss.AddressU = D3D12_TEXTURE_ADDRESS_MODE_CLAMP;
        ss.AddressV = D3D12_TEXTURE_ADDRESS_MODE_CLAMP;
        ss.AddressW = D3D12_TEXTURE_ADDRESS_MODE_CLAMP;
        ss.ShaderRegister = 0; ss.RegisterSpace = 0;
        ss.ShaderVisibility = D3D12_SHADER_VISIBILITY_ALL;
        ss.MaxLOD = D3D12_FLOAT32_MAX;
        D3D12_ROOT_SIGNATURE_DESC rsd{};
        rsd.NumParameters = 2; rsd.pParameters = params;
        rsd.NumStaticSamplers = 1; rsd.pStaticSamplers = &ss;
        std::printf("[colour] before serialize removed=0x%08lX\n",
                    (unsigned long)d12->GetDeviceRemovedReason());
        std::fflush(stdout);
        Microsoft::WRL::ComPtr<ID3DBlob> sig, err;
        if (FAILED(D3D12SerializeRootSignature(&rsd, D3D_ROOT_SIGNATURE_VERSION_1, &sig, &err))) {
            std::printf("[colour] SerializeRootSignature failed\n");
            return false;
        }
        const HRESULT hrs = d12->CreateRootSignature(0, sig->GetBufferPointer(), sig->GetBufferSize(),
                                            IID_PPV_ARGS(&rs));
        if (FAILED(hrs)) { std::printf("[colour] CreateRootSignature hr=0x%08lX\n", (unsigned long)hrs); return false; }
        // P3-1：构建期 CSO（shaders/colour_convert.cso）；发布不 D3DCompile。
        void* raw = nullptr;
        const char* how = nullptr;
        if (!pso_from_cso_or_dev(d12, rs.Get(), "colour_convert",
                                 "shaders/colour_convert.hlsl", "main", &raw, &how)) {
            std::printf("[colour] pso unavailable (cso missing / dev compile off)\n");
            return false;
        }
        pso.Attach(static_cast<ID3D12PipelineState*>(raw));
        std::printf("[colour] pso=%s\n", (how != nullptr) ? how : "?");
        return true;
    }

    // ★ X2：建 D3D11 共享 R10 目标（RT 视图，R10 不是 D3D11 typed UAV 格式）+ VS/PS
    bool init_d11_conv() {
        if (d11 == nullptr || ctx == nullptr || d12_ == nullptr) { return false; }
        D3D11_TEXTURE2D_DESC td{};
        td.Width = w; td.Height = h; td.MipLevels = 1; td.ArraySize = 1;
        td.Format = DXGI_FORMAT_R10G10B10A2_UNORM;
        td.SampleDesc.Count = 1;
        td.Usage = D3D11_USAGE_DEFAULT;
        td.BindFlags = D3D11_BIND_RENDER_TARGET | D3D11_BIND_SHADER_RESOURCE;
        td.MiscFlags = D3D11_RESOURCE_MISC_SHARED_NTHANDLE | D3D11_RESOURCE_MISC_SHARED_KEYEDMUTEX;
        const HRESULT htex = d11->CreateTexture2D(&td, nullptr, &d11_r10_);
        if (FAILED(htex) || d11_r10_ == nullptr) {
            char b[96]; std::snprintf(b, sizeof(b), "[colour] d11 conv: create R10 tex hr=0x%08lX", (unsigned long)htex);
            puts(b); return false;
        }
        D3D11_RENDER_TARGET_VIEW_DESC rv{};
        rv.Format = DXGI_FORMAT_R10G10B10A2_UNORM;
        rv.ViewDimension = D3D11_RTV_DIMENSION_TEXTURE2D;
        if (FAILED(d11->CreateRenderTargetView(d11_r10_.Get(), &rv, &rtv_r10_))) { return false; }
        Microsoft::WRL::ComPtr<IDXGIResource1> dx;
        if (FAILED(d11_r10_.As(&dx)) || dx == nullptr) { return false; }
        HANDLE sh = nullptr;
        if (FAILED(dx->CreateSharedHandle(nullptr, GENERIC_ALL, nullptr, &sh)) || sh == nullptr) {
            return false;
        }
        const HRESULT hr = d12_->OpenSharedHandle(sh, IID_PPV_ARGS(&shared_r10_));
        CloseHandle(sh);
        if (FAILED(hr) || shared_r10_ == nullptr) { return false; }
        D3D11_SAMPLER_DESC sd{};
        sd.Filter = D3D11_FILTER_MIN_MAG_MIP_LINEAR;
        sd.AddressU = sd.AddressV = sd.AddressW = D3D11_TEXTURE_ADDRESS_CLAMP;
        sd.MaxLOD = D3D11_FLOAT32_MAX;
        if (FAILED(d11->CreateSamplerState(&sd, &samp_d11_))) { return false; }
        D3D11_BUFFER_DESC bd{};
        bd.ByteWidth = 16;
        bd.Usage = D3D11_USAGE_DYNAMIC;
        bd.BindFlags = D3D11_BIND_CONSTANT_BUFFER;
        bd.CPUAccessFlags = D3D11_CPU_ACCESS_WRITE;
        if (FAILED(d11->CreateBuffer(&bd, nullptr, &cb_d11_))) { return false; }
        D3D11_RASTERIZER_DESC rd{};
        rd.FillMode = D3D11_FILL_SOLID;
        rd.CullMode = D3D11_CULL_NONE;
        rd.DepthClipEnable = FALSE;
        if (FAILED(d11->CreateRasterizerState(&rd, &rs_d11_))) { return false; }
        D3D11_DEPTH_STENCIL_DESC dd{};
        dd.DepthEnable = FALSE;
        dd.DepthWriteMask = D3D11_DEPTH_WRITE_MASK_ZERO;
        if (FAILED(d11->CreateDepthStencilState(&dd, &ds_d11_))) { return false; }
        void* data = nullptr; size_t sz = 0;
        if (!mgpu::fg::cso_load("colour_convert_d11_vs", &data, &sz) || data == nullptr || sz == 0) {
            puts("[colour] d11 conv: colour_convert_d11_vs.cso missing"); return false;
        }
        HRESULT h = d11->CreateVertexShader(data, sz, nullptr, &vs_d11_);
        mgpu::fg::cso_free(data);
        if (FAILED(h) || vs_d11_ == nullptr) { return false; }
        data = nullptr; sz = 0;
        if (!mgpu::fg::cso_load("colour_convert_d11_ps", &data, &sz) || data == nullptr || sz == 0) {
            puts("[colour] d11 conv: colour_convert_d11_ps.cso missing"); return false;
        }
        h = d11->CreatePixelShader(data, sz, nullptr, &ps_d11_);
        mgpu::fg::cso_free(data);
        if (FAILED(h) || ps_d11_ == nullptr) { return false; }
        puts("[colour] d11 conv ON (WGC FP16 -> shared R10 via RTV/PS, D3D12 copy only)");
        std::fflush(stdout);
        return true;
    }

    bool init(ID3D12Device* d12, ID3D11Device* dev, uint32_t width, uint32_t height) {
        d11 = dev; dev->GetImmediateContext(&ctx); w = width; h = height;
        d12_ = d12; dev_ = dev;
        mode = mgpu::env_flag_value(std::getenv("MGPU_HDR"), false) ? 1u : 0u;
        d11_conv_ = mgpu::env_flag_value(std::getenv("MGPU_COLOUR_D11"), false);
        if (d11_conv_) {
            if (!make_sink(d12_) || !init_d11_conv()) {
                std::printf("[colour] d11 conv unavailable -> fallback to D3D12 convert\n");
                d11_conv_ = false; d11_ready_ = false;
            } else {
                d11_ready_ = true;
            }
        }
        // 资源**不在这里建**：老消费者是"用 WGC 帧的真实尺寸/格式一次建好，之后从不重建"。
        // 我们之前先按输出尺寸建、第一帧再销毁重建 —— 带 D3D12 引用的共享纹理被销毁重建
        // 在本机 AMD 上会打挂驱动。改为在 update() 里按首帧 desc 惰性创建一次。
        return true;
    }

    // 惰性创建（尺寸/格式变化时才会重建；正常运行只发生一次）。
    bool ensure(uint32_t sw, uint32_t sh, DXGI_FORMAT sfmt) {
        if (d11_conv_ && d11_ready_) { src_w = sw; src_h = sh; src_fmt = sfmt; return true; }
        if (ready_ && sw == src_w && sh == src_h && sfmt == src_fmt) { return true; }
        // ★ 2026-12-19（颜色动态尺寸）：源分辨率变化（WGC 4K<->2K）时只重建 source
        //   （源纹理/共享句柄/SRV），保留 sink / 描述符堆 / PSO / fence —— presenter 与
        //   管线节点仍持有 sink 指针，重建 sink 会悬空；sink 固定为输出分辨率，缩放由
        //   convert pass（全屏采样）完成。
        if (ready_ && heap && sinkA_ && sinkB_ && pso && d12_ != nullptr) {
            const uint32_t old_w = src_w, old_h = src_h;
            mutex.Reset(); tex.Reset(); res.Reset(); res_local.Reset();
            if (!make_source(d12_, dev_, sw, sh, sfmt)) { ready_ = false; return false; }
            std::printf("[colour] source size %ux%u -> %ux%u fmt=%d (sink kept %ux%u)\n",
                        old_w, old_h, sw, sh, static_cast<int>(sfmt), w, h);
            std::fflush(stdout);
            return true;
        }
        mutex.Reset(); tex.Reset(); res.Reset(); res_local.Reset();
        if (!make_sink(d12_)) { return false; }
        if (!make_source(d12_, dev_, sw, sh, sfmt)) { return false; }
        if (!make_pipeline(d12_)) { return false; }
        if (!make_fence(d12_, dev_)) {
            std::printf("[colour] shared fence unavailable - cross-device read unsynchronised\n");
        }
        ready_ = true;
        std::printf("[colour] sink %ux%u R10G10B10A2 (%s), src %ux%u fmt=%d\n", w, h,
                    mode ? "HDR10 PQ" : "SDR sRGB", sw, sh, static_cast<int>(sfmt));
        std::fflush(stdout);
        return true;
    }

    // ★ 2026-12-16（颜色流协议 stream）：建立 D3D12 直接纹理源模式（无 WGC / 无 D3D11）。
    //   consumer 每帧把共享 raw buffer 拷进 d3d12_stream_target()（状态 NON_PIXEL_SRV），
    //   随后 convert() 只做采样 + 写 sink；convert() 结束时把源还回 COMMON。
    bool ensure_d3d12_stream(uint32_t sw, uint32_t sh, DXGI_FORMAT sfmt) {
        if (stream_src_ && stream_tex_ != nullptr && sw == stream_w_ &&
            sh == stream_h_ && sfmt == stream_fmt_ && ready_) {
            return true;
        }
        stream_tex_.Reset();
        stream_src_ = false;
        direct_sink_ = false;
        ready_ = false;
        // ★ 2026-12-19：mode 由调用方（StreamColourSource）按源格式设置：
        //   FP16(scRGB 线性) → 1/2（PQ/sRGB）；编码类 → 0 直通。这里不再硬编码 Mode 0。
        if (!make_sink(d12_)) { return false; }
        D3D12_RESOURCE_DESC rd{};
        rd.Dimension = D3D12_RESOURCE_DIMENSION_TEXTURE2D;
        rd.Width = sw; rd.Height = sh; rd.DepthOrArraySize = 1; rd.MipLevels = 1;
        rd.Format = sfmt; rd.SampleDesc.Count = 1;
        D3D12_HEAP_PROPERTIES hp{}; hp.Type = D3D12_HEAP_TYPE_DEFAULT;
        hp.CreationNodeMask = 1; hp.VisibleNodeMask = 1;
        if (FAILED(d12_->CreateCommittedResource(&hp, D3D12_HEAP_FLAG_NONE, &rd,
                D3D12_RESOURCE_STATE_COMMON, nullptr, IID_PPV_ARGS(&stream_tex_)))) {
            return false;
        }
        src_w = sw; src_h = sh; src_fmt = sfmt;
        stream_w_ = sw; stream_h_ = sh; stream_fmt_ = sfmt;
        stream_src_ = true;
        direct_srv_ = false;
        d11_conv_ = false;
        d11_ready_ = false;
        if (!make_pipeline(d12_)) { return false; }
        if (!write_srv()) { return false; }
        ready_ = true;
        std::printf("[colour] stream source %ux%u fmt=%d -> sink %ux%u R10 (%s)\n",
                    sw, sh, static_cast<int>(sfmt), w, h,
                    mode ? "HDR10 PQ" : "SDR sRGB");
        std::fflush(stdout);
        return true;
    }
    ID3D12Resource* d3d12_stream_target() const { return stream_tex_.Get(); }

    // ★ 2026-12-19：stream 直通快路径（源已是 R10 = sink 格式，输出参考）。
    //   ensure_direct_sink：只建双 sink（够 XeFG tag / 后续 HUDless/LUT）；不建 convert 管线。
    bool make_sink_one(Microsoft::WRL::ComPtr<ID3D12Resource>& out) {
        // ★ 2026-12-25：stream direct 额外两张 sink（与 A/B 同规格）
        if (d12_ == nullptr || w == 0u || h == 0u || out != nullptr) { return false; }
        D3D12_RESOURCE_DESC rd{};
        rd.Dimension = D3D12_RESOURCE_DIMENSION_TEXTURE2D;
        rd.Width = w; rd.Height = h;
        rd.DepthOrArraySize = 1; rd.MipLevels = 1;
        rd.Format = DXGI_FORMAT_R10G10B10A2_UNORM;
        rd.SampleDesc.Count = 1;
        rd.Flags = D3D12_RESOURCE_FLAG_ALLOW_UNORDERED_ACCESS;
        D3D12_HEAP_PROPERTIES hp{}; hp.Type = D3D12_HEAP_TYPE_DEFAULT;
        hp.CreationNodeMask = 1; hp.VisibleNodeMask = 1;
        return SUCCEEDED(d12_->CreateCommittedResource(&hp, D3D12_HEAP_FLAG_NONE, &rd,
                                                       D3D12_RESOURCE_STATE_COMMON, nullptr,
                                                       IID_PPV_ARGS(&out)));
    }
    bool ensure_direct_sink() {
        if (direct_sink_ && sinkA_ != nullptr && sinkB_ != nullptr &&
            sinkC_ != nullptr && sinkD_ != nullptr) { ready_ = true; return true; }
        if (!sinkA_ || !sinkB_) { if (!make_sink(d12_)) { return false; } }
        if (sinkC_ == nullptr) { if (!make_sink_one(sinkC_)) { return false; } }
        if (sinkD_ == nullptr) { if (!make_sink_one(sinkD_)) { return false; } }
        direct_sink_ = true;
        stream_src_ = false;
        direct_ready_ = false;
        ready_ = true;
        static bool told = false;
        if (!told) {
            told = true;
            std::printf("[colour] stream direct sink: R10 passthrough copy (no convert pass)\n");
            std::fflush(stdout);
        }
        return true;
    }
    // ★ 2026-12-26（86 §4-1）：canvas 尺寸变化 → 重建 sink（A/B 双缓冲 + 懒建的 C/D）。
    //   源（stream_tex_ / WGC 共享纹理）与 compute pipeline（rs/pso/fence）**保留**：
    //   源尺寸与 canvas 无关；直通（direct_sink_）标志复位，下一次 ensure_direct_sink() 按新尺寸懒建 C/D。
    bool resize_sink(ID3D12Device* d12, uint32_t nw, uint32_t nh) {
        if (d12 == nullptr || nw < 16u || nh < 16u) { return false; }
        if (w == nw && h == nh && sinkA_ != nullptr && sinkB_ != nullptr) { return true; }
        // 旧 sink / 描述符堆作废（旧资源可能仍在飞 → 调用方负责先等 GPU 空转）
        sink.Reset(); pending_sink_.Reset();
        sinkA_.Reset(); sinkB_.Reset(); sinkC_.Reset(); sinkD_.Reset();
        heap.Reset();
        w = nw; h = nh;
        d12_ = d12;
        direct_sink_ = false;
        direct_ready_ = false;
        // make_sink 建 A/B + 4 项描述符堆（只写 UAV 描述符）；SRV 由下面按现有源重写
        if (!make_sink(d12)) { ready_ = false; return false; }
        {
            ID3D12Resource* sres = stream_src_ ? stream_tex_.Get()
                                 : ((direct_srv_ && res != nullptr) ? res.Get() : res_local.Get());
            if (sres != nullptr) {
                if (!write_srv()) { ready_ = false; return false; }
            }
        }
        ready_ = true;
        std::printf("[colour] sink resized -> %ux%u R10G10B10A2 (source kept)\n", w, h);
        std::fflush(stdout);
        return true;
    }
    // 双 sink 交替（与 convert() 同一选择规则）；返回本帧 copy 目标。
    // ★ 2026-12-19：修正三元条件（原来 `sink == sinkA_ ? sinkA_ : sinkB_` 恒等 ⇒ 永远写同一张，
    //   双缓冲失效）。现在：!dual → A；否则取**另一张**（A↔B 交替）。
    ID3D12Resource* stream_next_sink() {
        const bool dual = !mgpu::env_flag_value(std::getenv("MGPU_DUAL_COLOUR_OFF"), false);
        if (dual && sinkC_ != nullptr && sinkD_ != nullptr) {
            // ★ 2026-12-25（消费卡·颜色预取）：4 张 sink 环（A→B→C→D→A）
            ID3D12Resource* cand = nullptr;
            if (sink == sinkA_)      { cand = sinkB_.Get(); }
            else if (sink == sinkB_) { cand = sinkC_.Get(); }
            else if (sink == sinkC_) { cand = sinkD_.Get(); }
            else                     { cand = sinkA_.Get(); }
            pending_sink_ = cand;
            return pending_sink_.Get();
        }
        pending_sink_ = (!dual || sink == sinkB_) ? sinkA_ : sinkB_;
        return pending_sink_.Get();
    }
    void stream_commit_sink() {
        if (pending_sink_ != nullptr) {
            sink = pending_sink_;
            pending_sink_.Reset();
            direct_ready_ = true;
        }
    }

    bool make_fence(ID3D12Device* d12, ID3D11Device* dev) {
        // 诊断开关：MGPU_NO_COLOUR_FENCE=1 时完全不建共享 fence（跳过 Wait/Signal）。
        if (mgpu::env_flag_value(std::getenv("MGPU_NO_COLOUR_FENCE"), false)) { return false; }
        Microsoft::WRL::ComPtr<ID3D11Device5> d5;
        if (FAILED(dev->QueryInterface(IID_PPV_ARGS(&d5))) || d5 == nullptr) { return false; }
        if (FAILED(ctx.As(&ctx4)) || ctx4 == nullptr) { return false; }
        if (FAILED(d5->CreateFence(0, D3D11_FENCE_FLAG_SHARED, IID_PPV_ARGS(&f11)))) { return false; }
        HANDLE fh = nullptr;
        if (FAILED(f11->CreateSharedHandle(nullptr, GENERIC_ALL, nullptr, &fh)) || fh == nullptr) {
            return false;
        }
        const HRESULT hr = d12->OpenSharedHandle(fh, IID_PPV_ARGS(&f12));
        CloseHandle(fh);
        return SUCCEEDED(hr) && f12 != nullptr;
    }

    // 把 WGC 帧拷进共享 D3D11 纹理（D3D12 侧读同一内存）。
    bool update(ID3D11Texture2D* frame) {
        if (!frame) return false;
        D3D11_TEXTURE2D_DESC fd{};
        frame->GetDesc(&fd);
        if (d11_conv_ && d11_ready_) {
            // ★ X2：D3D11 全屏三角形 + PS 读 WGC 帧 -> 共享 R10（不走 66MB FP16 CopyResource）
            D3D11_SHADER_RESOURCE_VIEW_DESC sv{};
            sv.Format = fd.Format;
            if (fd.Format == DXGI_FORMAT_R16G16B16A16_TYPELESS) { sv.Format = DXGI_FORMAT_R16G16B16A16_FLOAT; }
            sv.ViewDimension = D3D11_SRV_DIMENSION_TEXTURE2D;
            sv.Texture2D.MostDetailedMip = 0;
            sv.Texture2D.MipLevels = 1;
            Microsoft::WRL::ComPtr<ID3D11ShaderResourceView> srv;
            if (FAILED(d11->CreateShaderResourceView(frame, &sv, &srv)) || srv == nullptr) { return false; }
            ID3D11RenderTargetView* rtv = rtv_r10_.Get();
            ctx->OMSetRenderTargets(1, &rtv, nullptr);
            D3D11_VIEWPORT vp{};
            vp.Width = static_cast<FLOAT>(w); vp.Height = static_cast<FLOAT>(h);
            vp.MinDepth = 0.0f; vp.MaxDepth = 1.0f;
            ctx->RSSetViewports(1, &vp);
            ctx->RSSetState(rs_d11_.Get());
            ctx->OMSetDepthStencilState(ds_d11_.Get(), 0);
            ctx->VSSetShader(vs_d11_.Get(), nullptr, 0);
            ctx->PSSetShader(ps_d11_.Get(), nullptr, 0);
            ID3D11ShaderResourceView* srvs[1] = { srv.Get() };
            ctx->PSSetShaderResources(0, 1, srvs);
            ID3D11SamplerState* samps[1] = { samp_d11_.Get() };
            ctx->PSSetSamplers(0, 1, samps);
            D3D11_MAPPED_SUBRESOURCE ms{};
            if (SUCCEEDED(ctx->Map(cb_d11_.Get(), 0, D3D11_MAP_WRITE_DISCARD, 0, &ms)) && ms.pData != nullptr) {
                uint32_t* p = static_cast<uint32_t*>(ms.pData);
                p[0] = w; p[1] = h; p[2] = mode; p[3] = 0u;
                ctx->Unmap(cb_d11_.Get(), 0);
            }
            ID3D11Buffer* cbs[1] = { cb_d11_.Get() };
            ctx->PSSetConstantBuffers(0, 1, cbs);
            ctx->Draw(3, 0);
            ctx->OMSetRenderTargets(0, nullptr, nullptr);
            ID3D11ShaderResourceView* nul_srv = nullptr;
            ctx->PSSetShaderResources(0, 1, &nul_srv);
            if (f11 && ctx4) { ++fv; ctx4->Signal(f11.Get(), fv); fv_written = fv; }
            ctx->Flush();
            return true;
        }
        if (!ensure(fd.Width, fd.Height, fd.Format)) { return false; }
        if (!tex) return false;
        // ★ 2026-12-10：把 update() 拆三段计时（跨设备 keyed mutex / 4K 拷贝 / Flush）。
        //   真机 loop 显示 other 的真活 5~16ms 全在这里：怀疑是 AcquireSync 的 CPU 阻塞。
        static double s_acq_ms = 0.0, s_copy_ms = 0.0, s_flush_ms = 0.0;
        static uint32_t s_n = 0u;
        auto nowms = []() {
            LARGE_INTEGER f{}, t{};
            QueryPerformanceFrequency(&f); QueryPerformanceCounter(&t);
            return (f.QuadPart > 0) ? (static_cast<double>(t.QuadPart) * 1000.0 /
                                       static_cast<double>(f.QuadPart)) : 0.0;
        };
        // 与老消费者 140_frame.inc:784-826 完全同序：Acquire → CopyResource → Release →
        // D3D11 Signal → D3D12 Wait（**只有这一向**；老代码没有回向 fence）。
        const double t_a = nowms();
        if (mutex) { mutex->AcquireSync(0, 20); }
        const double t_c = nowms();
        ctx->CopyResource(tex.Get(), frame);
        const double t_r = nowms();
        if (mutex) { mutex->ReleaseSync(0); }
        if (f11 && ctx4) {
            ++fv;
            ctx4->Signal(f11.Get(), fv);
            fv_written = fv;
        }
        ctx->Flush();   // 立刻把 D3D11 的写入提交，D3D12 侧随后才读
        const double t_f = nowms();
        s_acq_ms += (t_c - t_a); s_copy_ms += (t_r - t_c); s_flush_ms += (t_f - t_r);
        if ((++s_n % 60u) == 0u) {
            std::printf("[colour] update p50-ish: acq=%.2fms copy=%.2fms flush=%.2fms (n=%u)\n",
                        s_acq_ms / 60.0, s_copy_ms / 60.0, s_flush_ms / 60.0, s_n);
            std::fflush(stdout);
            s_acq_ms = s_copy_ms = s_flush_ms = 0.0;
        }
        // 静默失败是黑屏的头号来源：用一次读回确认源纹理真的有内容。
        if ((++copy_check_n % 120u) == 1u) {
            D3D11_TEXTURE2D_DESC cd{};
            tex->GetDesc(&cd);
            D3D11_TEXTURE2D_DESC sd2{};
            frame->GetDesc(&sd2);
            std::printf("[colour] copy src %ux%u fmt=%d -> tex %ux%u fmt=%d\n",
                        sd2.Width, sd2.Height, static_cast<int>(sd2.Format),
                        cd.Width, cd.Height, static_cast<int>(cd.Format));
            std::fflush(stdout);
        }
        return true;
    }

    // 记录转换 pass：res(BGRA8) -> sink(R10G10B10A2)。双 sink 交替写入，
    // 这样“提前 convert 下一帧”不会覆盖上一帧 still-in-flight 的输出。
    void convert(ID3D12GraphicsCommandList* cl, ID3D12CommandQueue* q = nullptr) {
        if (cl == nullptr) { return; }
        // ★ 2026-12-19：stream direct sink 帧 —— sink 已由 copy 写好，无需 convert pass。
        if (direct_ready_) { direct_ready_ = false; return; }
        if (d11_conv_ && d11_ready_ && shared_r10_ != nullptr && sinkA_ && sinkB_) {
            // ★ X2：D3D11 已转好共享 R10；这里只等共享 fence，然后 33MB copy 到本地 sink
            const bool dual = !mgpu::env_flag_value(std::getenv("MGPU_DUAL_COLOUR_OFF"), false);
            Microsoft::WRL::ComPtr<ID3D12Resource>& target =
                (!dual || sink == sinkB_) ? sinkA_ : sinkB_;
            if (q != nullptr && f12 != nullptr && fv_written != 0ull) { q->Wait(f12.Get(), fv_written); }
            auto bar = [&](ID3D12Resource* r, D3D12_RESOURCE_STATES a, D3D12_RESOURCE_STATES b) {
                if (r == nullptr || a == b) { return; }
                D3D12_RESOURCE_BARRIER t{};
                t.Type = D3D12_RESOURCE_BARRIER_TYPE_TRANSITION;
                t.Transition.pResource = r;
                t.Transition.Subresource = D3D12_RESOURCE_BARRIER_ALL_SUBRESOURCES;
                t.Transition.StateBefore = a; t.Transition.StateAfter = b;
                cl->ResourceBarrier(1, &t);
            };
            bar(shared_r10_.Get(), D3D12_RESOURCE_STATE_COMMON, D3D12_RESOURCE_STATE_COPY_SOURCE);
            bar(target.Get(), D3D12_RESOURCE_STATE_COMMON, D3D12_RESOURCE_STATE_COPY_DEST);
            cl->CopyResource(target.Get(), shared_r10_.Get());
            bar(target.Get(), D3D12_RESOURCE_STATE_COPY_DEST, D3D12_RESOURCE_STATE_COMMON);
            bar(shared_r10_.Get(), D3D12_RESOURCE_STATE_COPY_SOURCE, D3D12_RESOURCE_STATE_COMMON);
            sink = target;
            return;
        }
        if (!pso || !sinkA_ || !sinkB_) { return; }
        // 双 sink 默认启用（提前 convert 需要它）；MGPU_DUAL_COLOUR_OFF=1 回退单 sink。
        const bool dual = !mgpu::env_flag_value(std::getenv("MGPU_DUAL_COLOUR_OFF"), false);
        Microsoft::WRL::ComPtr<ID3D12Resource>& target =
            (!dual || sink == sinkB_) ? sinkA_ : sinkB_;
        const uint32_t table_off = (dual && target == sinkB_) ? 2u : 0u;
        const uint32_t uav_desc  = table_off + 1u;
        // 等 D3D11 侧把这一帧写进共享纹理（GPU 侧排队，不阻塞 CPU）。
        if (q != nullptr && f12 != nullptr && fv_written != 0ull) { q->Wait(f12.Get(), fv_written); }
        auto bar = [&](ID3D12Resource* r, D3D12_RESOURCE_STATES a, D3D12_RESOURCE_STATES b) {
            if (r == nullptr || a == b) { return; }
            D3D12_RESOURCE_BARRIER t{};
            t.Type = D3D12_RESOURCE_BARRIER_TYPE_TRANSITION;
            t.Transition.pResource = r;
            t.Transition.Subresource = D3D12_RESOURCE_BARRIER_ALL_SUBRESOURCES;
            t.Transition.StateBefore = a; t.Transition.StateAfter = b;
            cl->ResourceBarrier(1, &t);
        };
        if (!stream_src_) {
        if (direct_srv_) {
            // ★ 实验：共享 res 直接当 SRV（省掉 66MB CopyResource）
            bar(res.Get(), D3D12_RESOURCE_STATE_COMMON,
                D3D12_RESOURCE_STATE_NON_PIXEL_SHADER_RESOURCE);
        } else {
            bar(res.Get(), D3D12_RESOURCE_STATE_COMMON, D3D12_RESOURCE_STATE_COPY_SOURCE);
            bar(res_local.Get(), D3D12_RESOURCE_STATE_COMMON, D3D12_RESOURCE_STATE_COPY_DEST);
            cl->CopyResource(res_local.Get(), res.Get());
            bar(res_local.Get(), D3D12_RESOURCE_STATE_COPY_DEST,
                D3D12_RESOURCE_STATE_NON_PIXEL_SHADER_RESOURCE);
            bar(res.Get(), D3D12_RESOURCE_STATE_COPY_SOURCE, D3D12_RESOURCE_STATE_COMMON);
        }
        }   // end if (!stream_src_)
        bar(target.Get(), D3D12_RESOURCE_STATE_COMMON, D3D12_RESOURCE_STATE_UNORDERED_ACCESS);
        ID3D12DescriptorHeap* heaps[1] = { heap.Get() };
        cl->SetDescriptorHeaps(1, heaps);
        const UINT inc = (d12_ != nullptr)
            ? d12_->GetDescriptorHandleIncrementSize(D3D12_DESCRIPTOR_HEAP_TYPE_CBV_SRV_UAV) : 0u;
        const D3D12_GPU_DESCRIPTOR_HANDLE uav_gpu_base = heap->GetGPUDescriptorHandleForHeapStart();
        if (mgpu::env_flag_value(std::getenv("MGPU_COLOUR_FILL"), false)) {
            D3D12_CPU_DESCRIPTOR_HANDLE uav_cpu = heap->GetCPUDescriptorHandleForHeapStart();
            uav_cpu.ptr += inc * uav_desc;
            D3D12_GPU_DESCRIPTOR_HANDLE uav_gpu = uav_gpu_base;
            uav_gpu.ptr += inc * uav_desc;
            const FLOAT grey[4] = { 0.5f, 0.5f, 0.5f, 1.0f };
            cl->ClearUnorderedAccessViewFloat(uav_gpu, uav_cpu, target.Get(), grey, 0, nullptr);
            D3D12_RESOURCE_BARRIER u{};
            u.Type = D3D12_RESOURCE_BARRIER_TYPE_UAV;
            u.UAV.pResource = target.Get();
            cl->ResourceBarrier(1, &u);
            bar(target.Get(), D3D12_RESOURCE_STATE_UNORDERED_ACCESS, D3D12_RESOURCE_STATE_COMMON);
            bar(res.Get(), D3D12_RESOURCE_STATE_NON_PIXEL_SHADER_RESOURCE, D3D12_RESOURCE_STATE_COMMON);
            sink = target;
            return;
        }
        cl->SetComputeRootSignature(rs.Get());
        cl->SetPipelineState(pso.Get());
        const uint32_t params[3] = { w, h, mode };
        cl->SetComputeRoot32BitConstants(0, 3, params, 0);
        D3D12_GPU_DESCRIPTOR_HANDLE uav_table = uav_gpu_base;
        uav_table.ptr += inc * table_off;
        cl->SetComputeRootDescriptorTable(1, uav_table);
        cl->Dispatch((w + 7u) / 8u, (h + 7u) / 8u, 1);
        {
            D3D12_RESOURCE_BARRIER u{};
            u.Type = D3D12_RESOURCE_BARRIER_TYPE_UAV;
            u.UAV.pResource = target.Get();
            cl->ResourceBarrier(1, &u);
        }
        bar(target.Get(), D3D12_RESOURCE_STATE_UNORDERED_ACCESS, D3D12_RESOURCE_STATE_COMMON);
        sink = target;   // 当前可用的是“刚写好的这张”
        if (stream_src_) {
            bar(stream_tex_.Get(), D3D12_RESOURCE_STATE_NON_PIXEL_SHADER_RESOURCE,
                D3D12_RESOURCE_STATE_COMMON);
        } else if (direct_srv_) {
            bar(res.Get(), D3D12_RESOURCE_STATE_NON_PIXEL_SHADER_RESOURCE,
                D3D12_RESOURCE_STATE_COMMON);
        } else {
            bar(res_local.Get(), D3D12_RESOURCE_STATE_NON_PIXEL_SHADER_RESOURCE,
                D3D12_RESOURCE_STATE_COMMON);
        }
    }

    // 老消费者没有回向同步：这里保持空实现（保留调用点，便于将来按需加回）。
    void done(ID3D12CommandQueue* /*q*/) {}
};

}  // namespace mgpu::fg
#endif  // _WIN32
