// ============================================================================
//  mgpu_xessmfg / fg / codec_win.h
//  无损码流的 GPU 实现（与 lossless_codec.h 的 CPU 参考逐位一致）：
//  32x8 像素/tile，固定 264 字：0=RAW，1=CONST，2=DELTA16。
//  编码：纹理 -> 字节缓冲；解码：字节缓冲 -> 纹理。一个 256 线程组处理一个 tile。
// ============================================================================
#pragma once
#ifdef _WIN32
#include <windows.h>
#include <d3d12.h>
#include <d3dcompiler.h>
#include <wrl/client.h>
#include <cstdio>
#include <string>
#include <cstring>
#include "mgpu/fg/shader_cso.h"

namespace mgpu::fg {

inline constexpr uint32_t kCodecW = 32;
inline constexpr uint32_t kCodecH = 8;
inline constexpr uint32_t kCodecPixels = kCodecW * kCodecH;
inline constexpr uint32_t kCodecWords = 264;

struct LosslessCodecGpu {
    Microsoft::WRL::ComPtr<ID3D12RootSignature> rs;
    Microsoft::WRL::ComPtr<ID3D12DescriptorHeap> heap;
    Microsoft::WRL::ComPtr<ID3D12PipelineState> enc, dec;
    // §27.11 typed 解码变体（直接写目标格式，零拷贝）
    Microsoft::WRL::ComPtr<ID3D12PipelineState> dec_mv, dec_dp, dec_ui;
    uint32_t w = 0, h = 0;

    static uint32_t tiles_x(uint32_t width) { return (width + kCodecW - 1) / kCodecW; }
    static uint32_t tiles_y(uint32_t height) { return (height + kCodecH - 1) / kCodecH; }
    static uint64_t bytes(uint32_t width, uint32_t height) {
        return static_cast<uint64_t>(tiles_x(width)) * tiles_y(height) * kCodecWords * 4ull;
    }

    static const char* encode_hlsl() {
        return
        "Texture2D<uint> Src : register(t0);\n"
        "RWByteAddressBuffer Dst : register(u0);\n"
        "cbuffer C : register(b0) { uint W; uint H; };\n"
        "groupshared uint s_mode; groupshared uint s_fit; groupshared uint s_v[256];\n"
        "[numthreads(256,1,1)] void main(uint3 gid : SV_GroupID, uint tid : SV_GroupThreadID) {\n"
        "  const uint tx=(W+31u)/32u; const uint bx=gid.x%tx, by=gid.x/tx;\n"
        "  const int2 p=int2(int(bx)*32+int(tid%32u), int(by)*8+int(tid/32u));\n"
        "  uint v=0u; if(p.x<int(W)&&p.y<int(H)) v=Src.Load(int3(p,0)).r;\n"
        "  if(tid==0u){ s_mode=2u; s_fit=1u; }\n"
        "  GroupMemoryBarrierWithGroupSync(); s_v[tid]=v;\n"
        "  GroupMemoryBarrierWithGroupSync();\n"
        "  if(tid==0u){ bool same=true; for(uint i=1u;i<256u;++i){ if(s_v[i]!=s_v[0]){same=false;break;} } if(same) s_mode=1u; }\n"
        "  GroupMemoryBarrierWithGroupSync();\n"
        "  if(tid>0u){ int d=int(s_v[tid]-s_v[tid-1u]); if(d<-32768||d>32767) InterlockedAnd(s_fit,0u); }\n"
        "  GroupMemoryBarrierWithGroupSync();\n"
        "  if(s_mode==2u && s_fit==0u){ if(tid==0u) s_mode=0u; }\n"
        "  GroupMemoryBarrierWithGroupSync();\n"
        "  const uint base=gid.x*264u*4u;\n"
        "  if(tid==0u) Dst.Store(base, s_mode);\n"
        "  if(s_mode==1u){ if(tid==0u) Dst.Store(base+4u, s_v[0]); return; }\n"
        "  if(s_mode==2u){\n"
        "    if(tid==0u) Dst.Store(base+4u, s_v[0]);\n"
        "    if(tid<127u){ const uint i0=1u+tid*2u, i1=i0+1u;\n"
        "      const int d0=(i0<256u)?int(s_v[i0]-s_v[i0-1u]):0;\n"
        "      const int d1=(i1<256u)?int(s_v[i1]-s_v[i1-1u]):0;\n"
        "      Dst.Store(base+8u+tid*4u, (uint(d0)&0xFFFFu)|((uint(d1)&0xFFFFu)<<16)); }\n"
        "    return; }\n"
        "  Dst.Store(base+4u+tid*4u, s_v[tid]);\n"
        "}\n";
    }

    static const char* decode_hlsl() {
        return
        "ByteAddressBuffer Src : register(t0);\n"
        "RWTexture2D<uint> Dst : register(u0);\n"
        "cbuffer C : register(b0) { uint W; uint H; };\n"
        "groupshared uint s_mode; groupshared uint s_v[256];\n"
        "[numthreads(256,1,1)] void main(uint3 gid : SV_GroupID, uint tid : SV_GroupThreadID) {\n"
        "  const uint tx=(W+31u)/32u; const uint bx=gid.x%tx, by=gid.x/tx;\n"
        "  const uint base=gid.x*264u*4u;\n"
        "  if(tid==0u){ s_mode=Src.Load(base);\n"
        "    if(s_mode==0u){ for(uint i=0u;i<256u;++i) s_v[i]=Src.Load(base+4u+i*4u); }\n"
        "    else if(s_mode==1u){ const uint v=Src.Load(base+4u); for(uint i=0u;i<256u;++i) s_v[i]=v; }\n"
        "    else { s_v[0]=Src.Load(base+4u);\n"
        "      for(uint w=0u; w<127u; ++w){ const uint pk=Src.Load(base+8u+w*4u);\n"
        "        const uint i0=1u+w*2u, i1=i0+1u;\n"
        "        if(i0<256u) s_v[i0]=s_v[i0-1u]+uint(int(pk<<16)>>16);\n"
        "        if(i1<256u) s_v[i1]=s_v[i1-1u]+uint(int(pk)>>16); } } }\n"
        "  GroupMemoryBarrierWithGroupSync();\n"
        "  const int2 p=int2(int(bx)*32+int(tid%32u), int(by)*8+int(tid/32u));\n"
        "  if(p.x<int(W)&&p.y<int(H)) Dst[p]=s_v[tid];\n"
        "}\n";
    }

    // §27.11 按**目标格式**分变体（照 lock_frame 的 fr_codec.hlsl）：
    //   kind 0 = uint（R32_TYPELESS scratch，旧路径）
    //   kind 1 = float2  -> R16G16_FLOAT（MV）
    //   kind 2 = float   -> R32_FLOAT  （Depth）
    //   kind 3 = float4  -> R10G10B10A2_UNORM（UI）
    // 位精确：half 经 f16->f32 再写回 f16 是无损的；R32_FLOAT 直接 asfloat；
    // 10:10:10:2 反量化后再存储也是无损的。
    static const char* decode_hlsl_typed(int kind) {
        // 公共前导（与 decode_hlsl() 相同，只换输出声明与最后一行 store）
        static const char* head =
            "ByteAddressBuffer Src : register(t0);\n"
            "cbuffer C : register(b0) { uint W; uint H; };\n"
            "groupshared uint s_mode; groupshared uint s_v[256];\n"
            "float h2f(uint h) { const uint s=(h>>15u)&1u; const uint e=(h>>10u)&0x1Fu;"
            " const uint m=h&0x3FFu; float v;"
            " if(e==0u){ v=(float(m)/1024.0f)*exp2(-14.0f); }"
            " else { v=(1.0f+float(m)/1024.0f)*exp2(float(int(e))-15.0f); }"
            " return (s!=0u)?-v:v; }\n";
        static const char* body =
            "[numthreads(256,1,1)] void main(uint3 gid : SV_GroupID, uint tid : SV_GroupThreadID) {\n"
            "  const uint tx=(W+31u)/32u; const uint bx=gid.x%tx, by=gid.x/tx;\n"
            "  const uint base=gid.x*264u*4u;\n"
            "  if(tid==0u){ s_mode=Src.Load(base);\n"
            "    if(s_mode==0u){ for(uint i=0u;i<256u;++i) s_v[i]=Src.Load(base+4u+i*4u); }\n"
            "    else if(s_mode==1u){ const uint v=Src.Load(base+4u); for(uint i=0u;i<256u;++i) s_v[i]=v; }\n"
            "    else { s_v[0]=Src.Load(base+4u);\n"
            "      for(uint w=0u; w<127u; ++w){ const uint pk=Src.Load(base+8u+w*4u);\n"
            "        const uint i0=1u+w*2u, i1=i0+1u;\n"
            "        if(i0<256u) s_v[i0]=s_v[i0-1u]+uint(int(pk<<16)>>16);\n"
            "        if(i1<256u) s_v[i1]=s_v[i1-1u]+uint(int(pk)>>16); } } }\n"
            "  GroupMemoryBarrierWithGroupSync();\n"
            "  const int2 p=int2(int(bx)*32+int(tid%32u), int(by)*8+int(tid/32u));\n"
            "  if(p.x>=int(W)||p.y>=int(H)) return;\n";
        // 分变体：输出声明 + store
        static const char* tail_uint =
            "  Dst[p]=s_v[tid];\n}\n";
        static const char* tail_mv =
            "  const uint v0=s_v[tid];\n"
            "  Dst[p]=float2(h2f(v0&0xFFFFu), h2f((v0>>16u)&0xFFFFu));\n}\n";
        static const char* tail_depth =
            "  Dst[p]=asfloat(s_v[tid]);\n}\n";
        static const char* tail_ui =
            "  const uint v0=s_v[tid];\n"
            "  Dst[p]=float4(float(v0&0x3FFu)/1023.0f, float((v0>>10u)&0x3FFu)/1023.0f,\n"
            "                float((v0>>20u)&0x3FFu)/1023.0f, float((v0>>30u)&0x3u)/3.0f);\n}\n";
        static std::string s0, s1, s2, s3;
        auto build = [&](std::string& out, const char* decl, const char* tail) {
            if (!out.empty()) { return; }
            out = head;
            out += decl;
            out += body;
            out += tail;
        };
        switch (kind) {
            case 1: build(s1, "RWTexture2D<float2> Dst : register(u0);\n", tail_mv); return s1.c_str();
            case 2: build(s2, "RWTexture2D<float> Dst : register(u0);\n", tail_depth); return s2.c_str();
            case 3: build(s3, "RWTexture2D<float4> Dst : register(u0);\n", tail_ui); return s3.c_str();
            default: build(s0, "RWTexture2D<uint> Dst : register(u0);\n", tail_uint); return s0.c_str();
        }
    }

    bool init(ID3D12Device* d12) {
        if (enc && dec) { return true; }
        D3D12_DESCRIPTOR_RANGE ranges[2]{};
        ranges[0].RangeType = D3D12_DESCRIPTOR_RANGE_TYPE_SRV;
        ranges[0].NumDescriptors = 1; ranges[0].BaseShaderRegister = 0;
        ranges[1].RangeType = D3D12_DESCRIPTOR_RANGE_TYPE_UAV;
        ranges[1].NumDescriptors = 1; ranges[1].BaseShaderRegister = 0;
        ranges[1].OffsetInDescriptorsFromTableStart = D3D12_DESCRIPTOR_RANGE_OFFSET_APPEND;
        D3D12_ROOT_PARAMETER params[2]{};
        params[0].ParameterType = D3D12_ROOT_PARAMETER_TYPE_32BIT_CONSTANTS;
        params[0].Constants.Num32BitValues = 2; params[0].Constants.ShaderRegister = 0;
        params[1].ParameterType = D3D12_ROOT_PARAMETER_TYPE_DESCRIPTOR_TABLE;
        params[1].DescriptorTable.NumDescriptorRanges = 2;
        params[1].DescriptorTable.pDescriptorRanges = ranges;
        D3D12_ROOT_SIGNATURE_DESC rsd{}; rsd.NumParameters = 2; rsd.pParameters = params;
        Microsoft::WRL::ComPtr<ID3DBlob> sig, err;
        if (FAILED(D3D12SerializeRootSignature(&rsd, D3D_ROOT_SIGNATURE_VERSION_1, &sig, &err))) return false;
        if (FAILED(d12->CreateRootSignature(0, sig->GetBufferPointer(), sig->GetBufferSize(),
                                            IID_PPV_ARGS(&rs)))) return false;
        D3D12_DESCRIPTOR_HEAP_DESC hd{};
        hd.Type = D3D12_DESCRIPTOR_HEAP_TYPE_CBV_SRV_UAV;
        hd.NumDescriptors = 2; hd.Flags = D3D12_DESCRIPTOR_HEAP_FLAG_SHADER_VISIBLE;
        if (FAILED(d12->CreateDescriptorHeap(&hd, IID_PPV_ARGS(&heap)))) return false;
        // P3-1/P2-4：构建期 CSO；发布不 D3DCompile（MGPU_DEV_D3DCOMPILE=1 才回退）。
        auto make_pso = [&](const char* name, const char* src, Microsoft::WRL::ComPtr<ID3D12PipelineState>& out) {
            void* raw = nullptr;
            const char* how = nullptr;
            if (!mgpu::fg::pso_from_cso_or_dev(d12, rs.Get(), name, src, "main", &raw, &how)) {
                printf("[codec] pso unavailable: %s\n", name);
                return false;
            }
            out.Attach(static_cast<ID3D12PipelineState*>(raw));
            printf("[codec] pso=%s (%s)\n", (how != nullptr) ? how : "?", name);
            return true;
        };
        if (!(make_pso("codec_encode", "shaders/codec_encode.hlsl", enc) &&
              make_pso("codec_decode", "shaders/codec_decode.hlsl", dec))) {
            return false;
        }
        // §27.11 typed 变体（没有预编译 CSO，靠运行期编译；失败则退化为 uint 路径）
        (void)make_pso("codec_decode_mv",    decode_hlsl_typed(1), dec_mv);
        (void)make_pso("codec_decode_depth", decode_hlsl_typed(2), dec_dp);
        (void)make_pso("codec_decode_ui",    decode_hlsl_typed(3), dec_ui);
        return true;
    }

    void encode(ID3D12GraphicsCommandList* cl, ID3D12Device* d12, ID3D12Resource* tex,
                ID3D12Resource* buf, uint32_t width, uint32_t height) {
        if (!cl || !tex || !buf || !enc) { return; }
        const auto inc = d12->GetDescriptorHandleIncrementSize(D3D12_DESCRIPTOR_HEAP_TYPE_CBV_SRV_UAV);
        D3D12_CPU_DESCRIPTOR_HANDLE cpu = heap->GetCPUDescriptorHandleForHeapStart();
        D3D12_SHADER_RESOURCE_VIEW_DESC sv{};
        sv.Format = DXGI_FORMAT_R32_UINT;
        sv.ViewDimension = D3D12_SRV_DIMENSION_TEXTURE2D;
        sv.Shader4ComponentMapping = D3D12_DEFAULT_SHADER_4_COMPONENT_MAPPING;
        sv.Texture2D.MipLevels = 1;
        d12->CreateShaderResourceView(tex, &sv, cpu);
        D3D12_UNORDERED_ACCESS_VIEW_DESC uv{};
        uv.Format = DXGI_FORMAT_R32_TYPELESS;
        uv.ViewDimension = D3D12_UAV_DIMENSION_BUFFER;
        uv.Buffer.Flags = D3D12_BUFFER_UAV_FLAG_RAW;
        uv.Buffer.NumElements = static_cast<UINT>(bytes(width, height) / 4ull);
        D3D12_CPU_DESCRIPTOR_HANDLE c2 = cpu; c2.ptr += inc;
        d12->CreateUnorderedAccessView(buf, nullptr, &uv, c2);
        ID3D12DescriptorHeap* heaps[1] = { heap.Get() };
        cl->SetDescriptorHeaps(1, heaps);
        cl->SetComputeRootSignature(rs.Get());
        cl->SetPipelineState(enc.Get());
        const uint32_t ps[2] = { width, height };
        cl->SetComputeRoot32BitConstants(0, 2, ps, 0);
        cl->SetComputeRootDescriptorTable(1, heap->GetGPUDescriptorHandleForHeapStart());
        cl->Dispatch(static_cast<UINT>(tiles_x(width) * tiles_y(height)), 1, 1);
    }

    // dst_fmt 默认 R32_TYPELESS（旧路径：解码到 scratch 再拷贝）；
    // 传目标真实格式时，直接解码到目标纹理（零拷贝，照 lock_frame）
    bool supports_typed(DXGI_FORMAT f) const {
        if (f == DXGI_FORMAT_R16G16_FLOAT) { return dec_mv != nullptr; }
        if (f == DXGI_FORMAT_R32_FLOAT)   { return dec_dp != nullptr; }
        if (f == DXGI_FORMAT_R10G10B10A2_UNORM) { return dec_ui != nullptr; }
        return false;
    }

    void decode(ID3D12GraphicsCommandList* cl, ID3D12Device* d12, ID3D12Resource* buf,
                ID3D12Resource* tex, uint32_t width, uint32_t height,
                DXGI_FORMAT dst_fmt = DXGI_FORMAT_R32_TYPELESS) {
        if (!cl || !buf || !tex || !dec) { return; }
        ID3D12PipelineState* pso = dec.Get();
        DXGI_FORMAT uav_fmt = DXGI_FORMAT_R32_UINT;
        if (dst_fmt == DXGI_FORMAT_R16G16_FLOAT && dec_mv) { pso = dec_mv.Get(); uav_fmt = dst_fmt; }
        else if (dst_fmt == DXGI_FORMAT_R32_FLOAT && dec_dp) { pso = dec_dp.Get(); uav_fmt = dst_fmt; }
        else if (dst_fmt == DXGI_FORMAT_R10G10B10A2_UNORM && dec_ui) { pso = dec_ui.Get(); uav_fmt = dst_fmt; }
        const auto inc = d12->GetDescriptorHandleIncrementSize(D3D12_DESCRIPTOR_HEAP_TYPE_CBV_SRV_UAV);
        D3D12_CPU_DESCRIPTOR_HANDLE cpu = heap->GetCPUDescriptorHandleForHeapStart();
        D3D12_SHADER_RESOURCE_VIEW_DESC sv{};
        sv.Format = DXGI_FORMAT_R32_TYPELESS;
        sv.ViewDimension = D3D12_SRV_DIMENSION_BUFFER;
        sv.Shader4ComponentMapping = D3D12_DEFAULT_SHADER_4_COMPONENT_MAPPING;
        sv.Buffer.NumElements = static_cast<UINT>(bytes(width, height) / 4ull);
        sv.Buffer.Flags = D3D12_BUFFER_SRV_FLAG_RAW;
        d12->CreateShaderResourceView(buf, &sv, cpu);
        D3D12_UNORDERED_ACCESS_VIEW_DESC uv{};
        uv.Format = uav_fmt;
        uv.ViewDimension = D3D12_UAV_DIMENSION_TEXTURE2D;
        D3D12_CPU_DESCRIPTOR_HANDLE c2 = cpu; c2.ptr += inc;
        d12->CreateUnorderedAccessView(tex, nullptr, &uv, c2);
        ID3D12DescriptorHeap* heaps[1] = { heap.Get() };
        cl->SetDescriptorHeaps(1, heaps);
        cl->SetComputeRootSignature(rs.Get());
        cl->SetPipelineState(pso);
        const uint32_t ps[2] = { width, height };
        cl->SetComputeRoot32BitConstants(0, 2, ps, 0);
        cl->SetComputeRootDescriptorTable(1, heap->GetGPUDescriptorHandleForHeapStart());
        cl->Dispatch(static_cast<UINT>(tiles_x(width) * tiles_y(height)), 1, 1);
    }
};

}  // namespace mgpu::fg
#endif  // _WIN32
