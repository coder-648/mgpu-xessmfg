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
    // canonical（13 §13.8）：按**源格式**的编码变体（uint 视图对具体格式资源是非法的）
    Microsoft::WRL::ComPtr<ID3D12PipelineState> enc_mv, enc_dp, enc_ui;
    // UI patch 的稀疏变体：整 tile 无支撑只写 4 B header（34 MB/帧 -> ~3–5 MB/帧）
    Microsoft::WRL::ComPtr<ID3D12PipelineState> enc_ui_sparse;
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
        params[0].Constants.Num32BitValues = 4; params[0].Constants.ShaderRegister = 0;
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
        hd.NumDescriptors = 6; hd.Flags = D3D12_DESCRIPTOR_HEAP_FLAG_SHADER_VISIBLE;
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
        // ---- canonical（13 §13.8）：按格式的 6 个变体，全部走构建期 CSO ----
        //   uint 位流只能服务 R32_TYPELESS/R32_UINT 视图；游戏的 MV 是 R16G16_FLOAT、
        //   patch 是 R10G10B10A2 —— 对具体格式资源建 R32_UINT 视图是**非法调用**，
        //   这正是 attach 后第一次 encode 就把设备送走的原因（2026-12-11 真机）。
        (void)make_pso("codec_encode_mv",    "shaders/codec_encode_mv.hlsl",    enc_mv);
        (void)make_pso("codec_encode_depth", "shaders/codec_encode_depth.hlsl", enc_dp);
        (void)make_pso("codec_encode_ui",    "shaders/codec_encode_ui.hlsl",    enc_ui);
        (void)make_pso("codec_encode_ui_sparse", "shaders/codec_encode_ui_sparse.hlsl", enc_ui_sparse);
        (void)make_pso("codec_decode_mv",    "shaders/codec_decode_mv.hlsl",    dec_mv);
        (void)make_pso("codec_decode_depth", "shaders/codec_decode_depth.hlsl", dec_dp);
        (void)make_pso("codec_decode_ui",    "shaders/codec_decode_ui.hlsl",    dec_ui);
        return true;
    }

    // ★★ 2026-12-12 关键修复（对齐 lock_frame 060_frame_io.inc:1118 的注释）：
    //   同一张 command list 里 MV 与 Depth 的 dispatch 会把**同一个描述符槽**覆盖，
    //   执行时两次 dispatch 都读到后写的那份 ⇒ 先编码的流（MV）写进别人的 stage，
    //   自己的 stage 永远是零（真机：MV 槽全 0、depth 正常）。
    //   ⇒ 每个格式族给**独立的一对**（SRV,UAV）描述符。
    static uint32_t set_index(DXGI_FORMAT cf) {
        if (cf == DXGI_FORMAT_R16G16_FLOAT)      { return 0u; }   // MV
        if (cf == DXGI_FORMAT_R32_FLOAT)         { return 1u; }   // depth
        return 2u;                                                // UI / 其它
    }

    // typeless -> 族里的具体格式（SRV/UAV 视图只能用具体格式，或资源本身是 typeless）。
    static DXGI_FORMAT concrete(DXGI_FORMAT f) {
        switch (f) {
            case DXGI_FORMAT_R16G16_TYPELESS: return DXGI_FORMAT_R16G16_FLOAT;
            case DXGI_FORMAT_R32_TYPELESS:    return DXGI_FORMAT_R32_FLOAT;
            default: return f;
        }
    }

    // 这个源格式有没有无损编码变体？没有就是"不支持"（调用方不得退回 uint 视图）。
    bool supports_encode(DXGI_FORMAT f) const {
        const DXGI_FORMAT c = concrete(f);
        if (c == DXGI_FORMAT_R16G16_FLOAT)      { return enc_mv != nullptr; }
        if (c == DXGI_FORMAT_R32_FLOAT)         { return enc_dp != nullptr; }
        if (c == DXGI_FORMAT_R10G10B10A2_UNORM) { return enc_ui != nullptr; }
        return false;   // 例：D32_FLOAT（非 typeless）、RGBA8 patch —— 需要转换 pass
    }

    // src_fmt = 源**具体**格式（R16G16_FLOAT / R32_FLOAT / R10G10B10A2_UNORM）；
    // 默认 R32_UINT 走老的 uint 内核（只对 typeless/R32_UINT 资源合法）。
    void encode(ID3D12GraphicsCommandList* cl, ID3D12Device* d12, ID3D12Resource* tex,
                ID3D12Resource* buf, uint32_t width, uint32_t height,
                DXGI_FORMAT src_fmt = DXGI_FORMAT_R32_UINT, bool sparse_ui = false,
                // ★ 45 §3（P3）：源几何（0 = 与内容同尺寸）。SW>W 时编码器直接按 box
                //   采样大图 ⇒ 可以省掉 resample 中间纹理（默认 0，行为与旧版逐位相同）。
                uint32_t src_w = 0, uint32_t src_h = 0) {
        if (!cl || !tex || !buf) { return; }
        // 选内核 + SRV 格式（必须与资源的**具体**格式一致）
        const DXGI_FORMAT cf = concrete(src_fmt);
        ID3D12PipelineState* pso = enc.Get();
        DXGI_FORMAT srv_fmt = DXGI_FORMAT_R32_UINT;
        if (cf == DXGI_FORMAT_R16G16_FLOAT && enc_mv)            { pso = enc_mv.Get(); srv_fmt = cf; }
        else if (cf == DXGI_FORMAT_R32_FLOAT && enc_dp)          { pso = enc_dp.Get(); srv_fmt = cf; }
        else if (cf == DXGI_FORMAT_R10G10B10A2_UNORM) {
            srv_fmt = cf;
            if (sparse_ui && enc_ui_sparse) { pso = enc_ui_sparse.Get(); }
            else if (enc_ui)                { pso = enc_ui.Get(); }
        }
        else if (cf != DXGI_FORMAT_R32_UINT && cf != DXGI_FORMAT_R32_TYPELESS) { return; }
        if (pso == nullptr) { return; }
        const auto inc = d12->GetDescriptorHandleIncrementSize(D3D12_DESCRIPTOR_HEAP_TYPE_CBV_SRV_UAV);
        // ★ 每个格式族一对独立描述符（避免 MV/Depth 互相覆盖）
        const uint32_t dset = set_index(cf) * 2u;
        D3D12_CPU_DESCRIPTOR_HANDLE cpu = heap->GetCPUDescriptorHandleForHeapStart();
        cpu.ptr += inc * dset;
        D3D12_GPU_DESCRIPTOR_HANDLE gpu_tbl = heap->GetGPUDescriptorHandleForHeapStart();
        gpu_tbl.ptr += inc * dset;
        D3D12_SHADER_RESOURCE_VIEW_DESC sv{};
        sv.Format = srv_fmt;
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
        cl->SetPipelineState(pso);
        // ★ 45 §3（P3）：根常量 2 → 4（b0 = W,H,SW,SH）。旧的两个 shader 只读 W/H，
        //   多给两个 word 是合法且行为不变；只有 codec_encode_mv/depth 会在 SW>W 时采样大图。
        const uint32_t ps[4] = { width, height,
                                 (src_w != 0u) ? src_w : width,
                                 (src_h != 0u) ? src_h : height };
        cl->SetComputeRoot32BitConstants(0, 4, ps, 0);
        cl->SetComputeRootDescriptorTable(1, gpu_tbl);
        // ★ 2026-12-12（对齐 lock_frame `cap_tiles`）：逐 tile 写 kCodecWords*4 字节，
        //   tiles 超过目标 buffer 容量就是**越界写** ⇒ 驱动丢弃整次 dispatch ⇒ 槽保持零。
        const uint64_t cap_tiles  = buf->GetDesc().Width / (kCodecWords * 4ull);
        const uint64_t want_tiles = static_cast<uint64_t>(tiles_x(width)) * tiles_y(height);
        {
            static int told = 0;
            if (want_tiles > cap_tiles && told < 3) {
                ++told;
                std::printf("[codec] ENCODE OVERFLOW %ux%u: tiles=%llu cap=%llu slot=%llu need=%llu\n",
                            width, height,
                            static_cast<unsigned long long>(want_tiles),
                            static_cast<unsigned long long>(cap_tiles),
                            static_cast<unsigned long long>(buf->GetDesc().Width),
                            static_cast<unsigned long long>(bytes(width, height)));
                std::fflush(stdout);
            } else if (told == 0 && cap_tiles != 0ull) {
                told = 1000;
                std::printf("[codec] encode %ux%u tiles=%llu cap=%llu ok\n", width, height,
                            static_cast<unsigned long long>(want_tiles),
                            static_cast<unsigned long long>(cap_tiles));
                std::fflush(stdout);
            }
        }
        UINT groups = static_cast<UINT>(want_tiles);
        if (cap_tiles > 0ull && static_cast<uint64_t>(groups) > cap_tiles) {
            groups = static_cast<UINT>(cap_tiles);   // 不越界（宁可少编码，不可整次丢弃）
        }
        cl->Dispatch(groups, 1, 1);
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
        // typed 变体可以独立于 uint 内核存在（canonical 只用 typed）。
        if (!cl || !buf || !tex) { return; }
        if (!dec && !dec_mv && !dec_dp && !dec_ui) { return; }
        ID3D12PipelineState* pso = dec.Get();
        DXGI_FORMAT uav_fmt = DXGI_FORMAT_R32_UINT;
        if (dst_fmt == DXGI_FORMAT_R16G16_FLOAT && dec_mv) { pso = dec_mv.Get(); uav_fmt = dst_fmt; }
        else if (dst_fmt == DXGI_FORMAT_R32_FLOAT && dec_dp) { pso = dec_dp.Get(); uav_fmt = dst_fmt; }
        else if (dst_fmt == DXGI_FORMAT_R10G10B10A2_UNORM && dec_ui) { pso = dec_ui.Get(); uav_fmt = dst_fmt; }
        const auto inc = d12->GetDescriptorHandleIncrementSize(D3D12_DESCRIPTOR_HEAP_TYPE_CBV_SRV_UAV);
        // ★ 解码侧同样：每个目标格式一对独立描述符
        const uint32_t dset = set_index(uav_fmt) * 2u;
        D3D12_CPU_DESCRIPTOR_HANDLE cpu = heap->GetCPUDescriptorHandleForHeapStart();
        cpu.ptr += inc * dset;
        D3D12_GPU_DESCRIPTOR_HANDLE gpu_tbl = heap->GetGPUDescriptorHandleForHeapStart();
        gpu_tbl.ptr += inc * dset;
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
        const uint32_t ps[4] = { width, height, width, height };   // decode：SW/SH 未用
        cl->SetComputeRoot32BitConstants(0, 4, ps, 0);
        cl->SetComputeRootDescriptorTable(1, gpu_tbl);
        cl->Dispatch(static_cast<UINT>(tiles_x(width) * tiles_y(height)), 1, 1);
    }
};

}  // namespace mgpu::fg
#endif  // _WIN32
