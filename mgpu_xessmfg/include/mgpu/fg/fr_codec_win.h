// ============================================================================
//  mgpu_xessmfg / include / mgpu / fg / fr_codec_win.h
//
//  lock_frame 无损块变换码流（`lock_frame/shaders/fr_codec.hlsl`，位流 v2.2）的 GPU 封装。
//  · 与本仓库旧 `codec_win.h` 的区别：位流与 CPU 参考逐位一致（已在我们 4K dump 上 bit-exact）；
//    **encode 直接写进目标 buffer**（跨卡 slot，placed + ALLOW_UNORDERED_ACCESS），不再走
//    "本地 staging + DMA 拷 worst-case"，所以压缩才真正落到链路上。
//  · 实测（CP2077 4K dump）：MV 2.55×、depth 2.52×；AMD 6750 GRE 热态 encode 0.65 / decode 0.52 ms 每流。
//  · 约束（LOSSLESS_TRANSPORT §17.7 的两个坑）：
//      RAW UAV/SRV 必须 R32_TYPELESS + RAW；跨卡两端 RESOURCE_DESC 必须一致且带 UAV 标志。
//    tile 32×8、slot 步长 258 words、纹理侧只支持 R16G16_FLOAT / R32_FLOAT。
// ============================================================================
#pragma once
#ifdef _WIN32
#ifndef NOMINMAX
#define NOMINMAX      // ★ 不能把 min/max 宏带进其他 TU（会破坏 std::max）
#endif
#include <windows.h>
#ifdef max
#undef max
#endif
#ifdef min
#undef min
#endif
#include <d3d12.h>
#include <d3dcompiler.h>
#include <wrl/client.h>

#include "mgpu/fg/shader_cso.h"   // 构建期 CSO（发布路径零动态编译）
#include <cstdint>
#include <cstdio>
#include <string>

namespace mgpu::fg {

struct FrCodecGpu {
    static constexpr uint32_t kTileW = 32;
    static constexpr uint32_t kTileH = 8;
    static constexpr uint32_t kSlotWords = 258;   // raw 逃逸上限 257 words
    // ★ 2026-12-13：4 → 16。每帧 2 次 encode/decode（MV+DP），生产端/消费端都可能有多帧
    //   in-flight；环太浅会在 GPU 还在用某槽时改写它的描述符 ⇒ 读到垃圾描述符 ⇒ device hung
    //   （消费端 submit 阻塞 7.4s 的那种挂法）。
    static constexpr uint32_t kRing = 16;         // 描述符环（GPU 在用时不能改写）

    Microsoft::WRL::ComPtr<ID3D12Device> dev;
    Microsoft::WRL::ComPtr<ID3D12RootSignature> rs_enc, rs_dec;
    Microsoft::WRL::ComPtr<ID3D12PipelineState> enc_mv, enc_dp, dec_mv, dec_dp;
    // ★ 2026-12-14（packed wire）：紧凑打包入口（EncodePacked/DecodePacked）。
    Microsoft::WRL::ComPtr<ID3D12PipelineState> encp_mv, encp_dp, decp_mv, decp_dp;
    bool packed_ready = false;
    // ★ 2026-12-14（A：DepthFp16）：深度码字先经 f32→f16→f32 取整再编码（解码端不变）。
    Microsoft::WRL::ComPtr<ID3D12PipelineState> enc_dp_f16, encp_dp_f16;
    bool depth_fp16_ready = false;
    bool depth_fp16 = false;
    // ★ 2026-12-14（B：UI patch sparse）：R10(alpha=支撑) 变体（UIFMT_R10 + UI_ALPHA_SPARSE）。
    Microsoft::WRL::ComPtr<ID3D12PipelineState> enc_ui, dec_ui, dec_ui_final;
    // ★ 2026-12-28（UI 原图 RGBA8 → XeFG uiMode=2）：游戏 UI tag 是 R8G8B8A8_UNORM_SRGB
    //   （alpha=覆盖率，8-bit 必需）⇒ 用 UIFMT_RGBA8 变体（CSO: fr_encode8 / fr_decode8）。
    Microsoft::WRL::ComPtr<ID3D12PipelineState> enc_ui8, dec_ui8;
    bool ui8_ready = false;
    // ★ 2026-12-19（颜色无损压缩）：R10 full-frame **不稀疏** 编码 PSO（fr_encode10o CSO）。
    Microsoft::WRL::ComPtr<ID3D12PipelineState> enc_ui_opaque;
    bool colour_ready = false;
    // ★ 2026-12-25（packed colour wire）：颜色 v3 紧凑布局（fr_encode10op / fr_decode10p CSO）。
    //   只写 coded 字节 + 头表 ⇒ DMA 只拷实际长度（~16MB，原整槽 31.9MiB）。
    Microsoft::WRL::ComPtr<ID3D12PipelineState> encp_colour, decp_colour;
    bool colour_packed_ready = false;
    Microsoft::WRL::ComPtr<ID3D12RootSignature> rs_decf;
    bool ui_ready = false;
    bool ui_final_ready = false;
    // 每个 stage 槽的 D3D12 资源状态（packed 路径自己维护：0=COMMON 1=COPY_DEST 2=UAV 3=COPY_SOURCE）
    uint32_t wire_state[16] = {};
    // ★ 2026-12-14：真实 coded 字节统计（1 Hz 读回 TileLen 求 Σlen，lock_frame 同款）
    Microsoft::WRL::ComPtr<ID3D12Resource> tl_rb[3];
    uint32_t tl_rb_tiles[3] = {};   // 0=MV 1=depth 2=UI
    uint64_t tl_next_ms[3] = {};
    uint64_t tl_last_bytes[3] = {};
    bool     tl_pending[3] = {};
    int      tl_si[3] = { -1, -1, -1 };
    uint32_t tl_tiles[3] = {};
    Microsoft::WRL::ComPtr<ID3D12DescriptorHeap> heap;
    // ★ 2026-12-13（**最后一个共享资源**）：TileLen 被 encode shader **写入**
    //   （fr_codec.hlsl:337 `TileLen[tile] = ...`），原来只有一份 ⇒ 每帧 MV+DP 两次
    //   encode 会并发写同一块（跨 command list 无屏障）⇒ AMD 挂队列。
    //   lock_frame 是每 stage 一份；这里同样做成 16 份（与 stage 同索引）。
    Microsoft::WRL::ComPtr<ID3D12Resource> tilelen[16];
    uint32_t tilelen_tiles[16] = {};
    // ★ 2026-12-13：**私有 staging 槽**。游戏里的槽是跨适配器共享内存
    //   （ALLOW_CROSS_ADAPTER），旧路径只用拷贝引擎写它；用 compute UAV 直接写
    //   跨适配器共享内存在 AMD 上会挂队列（device hung 0x887A0001）。
    //   所以 encode 先写这里，再 CopyBufferRegion 进共享槽。
    // ★ 2026-12-13（**决定性**）：staging **必须每 in-flight 槽一份**。
    //   旧 codec 是 `g_stage[stage_idx]`（按环槽）；这里原来只有一份 stage，
    //   而生产端有 kCopyRing(4) 条 list 在飞、每帧 2 次 encode ⇒ 两帧会**同时
    //   UAV 写同一块 staging** ⇒ AMD 上 device hung（工具里只有一次提交，永不撞）。
    //   8 份 = 4 in-flight × (MV,DP)。
    Microsoft::WRL::ComPtr<ID3D12Resource> stage[16];
    uint64_t stage_bytes[16] = {};
    uint32_t ring = 0;
    bool ready = false;

    static uint32_t tiles_x(uint32_t w) { return (w + kTileW - 1u) / kTileW; }
    static uint32_t tiles_y(uint32_t h) { return (h + kTileH - 1u) / kTileH; }
    static uint64_t tiles(uint32_t w, uint32_t h) {
        return static_cast<uint64_t>(tiles_x(w)) * static_cast<uint64_t>(tiles_y(h));
    }
    static uint64_t bytes(uint32_t w, uint32_t h) {
        return (tiles(w, h) * kSlotWords * 4ull + 65535ull) & ~65535ull;
    }

    bool init(ID3D12Device* d, const std::string& hlsl, std::string* err = nullptr);
    // final_copy=true  ：写到私有 staging，再 CopyBufferRegion 进 slotBuf（独立工具用）
    // final_copy=false ：**直接写 slotBuf** 并留在 COPY_SOURCE（生产端用：跨卡槽必须由
    //                    COPY 引擎写，见 lock_frame “3D 引擎不发这次跨卡写”）
    bool encode(ID3D12GraphicsCommandList* cl, ID3D12Resource* srcTex, uint32_t srcState,
                ID3D12Resource* slotBuf, uint32_t w, uint32_t h, bool isDepth,
                bool final_copy = true, bool leave_common = false);
    // ★ 2026-12-14（packed wire）：紧凑打包 encode（同上，但布局为 header+offsets+lens+data；
    //   outBuf 的 word0 由 zero16 清 0；若给 hdrRb，则同一 list 末尾把 16B header 拷过去）。
    bool encode_packed(ID3D12GraphicsCommandList* cl, ID3D12Resource* srcTex, uint32_t srcState,
                       ID3D12Resource* outBuf, uint32_t w, uint32_t h, bool isDepth,
                       ID3D12Resource* zero16, ID3D12Resource* hdrRb);
    bool decode(ID3D12GraphicsCommandList* cl, ID3D12Resource* slotBuf, ID3D12Resource* dstTex,
                uint32_t w, uint32_t h, bool isDepth, bool packed = false, bool ui = false,
                bool colourPacked = false, bool ui8 = false);
    // ★ B：UI patch 直写共享槽（R10 + alpha sparse）与 R10 解码。
    bool encode_ui_direct(ID3D12GraphicsCommandList* cl, ID3D12Resource* srcTex, uint32_t srcState,
                          ID3D12Resource* slotBuf, uint32_t w, uint32_t h, bool ui8 = false);
    // ★ 2026-12-19：R10 full-frame 不稀疏直写（颜色压缩）
    bool encode_colour_direct(ID3D12GraphicsCommandList* cl, ID3D12Resource* srcTex, uint32_t srcState,
                              ID3D12Resource* slotBuf, uint32_t w, uint32_t h);
    // ★ 2026-12-25（packed colour wire）：颜色 v3 紧凑 encode（outBuf 由 zero16 清 header，
    //   同一 list 末尾把 16B header 拷到 hdrRb；DMA 只拷 hdr_bytes(16+tiles*8) + total*4 字节）
    bool encode_colour_packed(ID3D12GraphicsCommandList* cl, ID3D12Resource* srcTex, uint32_t srcState,
                              ID3D12Resource* outBuf, uint32_t w, uint32_t h,
                              ID3D12Resource* zero16, ID3D12Resource* hdrRb);
    // ★ X1b：UI 解码 + LUT 映射 + HUDless 重建融合单 pass
    bool decode_ui_final(ID3D12GraphicsCommandList* cl, ID3D12Resource* slotBuf,
                         ID3D12Resource* present, ID3D12Resource* lut3d,
                         ID3D12Resource* dstTex, uint32_t w, uint32_t h);
    // ★ 2026-12-14：真实 coded 字节（1Hz 读回 TileLen）。cl 可空（只取上次结果）。
    void tilelen_tick(ID3D12GraphicsCommandList* cl, int stream);
    uint64_t coded_bytes(bool isDepth) const { return tl_last_bytes[isDepth ? 1 : 0]; }
    uint64_t coded_ui_bytes() const { return tl_last_bytes[2]; }
};


namespace fr_detail {

// ★★ 2026-12-13（DRED 面包屑）：崩溃时 Aftermath 的 breadcrumbs 会点名最后一条 marker。
//   此前我们所有 list 上都没有 marker，所以崩溃日志里只看得到游戏自己的 pass（都 Finished）。
//   颜色：0x1001 encode-mv / 0x1002 encode-dp / 0x1003 slotcopy-mv / 0x1004 slotcopy-dp
//         0x2001 decode-mv / 0x2002 decode-dp / 0x2003 scratch-copy
inline void dred_marker(ID3D12GraphicsCommandList* cl, UINT64 color) {
    if (cl == nullptr) { return; }
    Microsoft::WRL::ComPtr<ID3D12GraphicsCommandList2> l2;
    if (SUCCEEDED(cl->QueryInterface(IID_PPV_ARGS(&l2))) && l2 != nullptr) {
        (void)l2->SetMarker(color, nullptr, 0);
    }
}


// ★★ 2026-12-13（**异常感知：DRED**）：设备被移除时让**驱动自己**点名
//   "哪条 command list、做到第几个命令、页错误地址在哪"。
//   · 必须在 `D3D12CreateDevice` **之前**调用（设置是全局的、创建设备时才读取）。
//   · 我们所有 list 都已命名（SetName）并打了 SetMarker，所以能直接读出名字。
//   · 与 Aftermath 无关，纯 WDDM 自带，发布版也能开（`MGPU_DRED=0` 关闭）。
inline void dred_enable() {
    Microsoft::WRL::ComPtr<ID3D12DeviceRemovedExtendedDataSettings> s;
    if (SUCCEEDED(D3D12GetDebugInterface(IID_PPV_ARGS(&s))) && s != nullptr) {
        s->SetAutoBreadcrumbsEnablement(D3D12_DRED_ENABLEMENT_FORCED_ON);
        s->SetPageFaultEnablement(D3D12_DRED_ENABLEMENT_FORCED_ON);
        std::printf("[dred] auto-breadcrumbs + page-fault ON\n");
    } else {
        std::printf("[dred] settings unavailable (SDK/OS 太旧)\n");
    }
    std::fflush(stdout);
}

// 设备已移除后调用：把面包屑（每条 list 的命令历史）+ 存活/刚释放的分配全打出来。
inline void dred_report(ID3D12Device* dev) {
    if (dev == nullptr) { return; }
    Microsoft::WRL::ComPtr<ID3D12DeviceRemovedExtendedData> d;
    if (FAILED(dev->QueryInterface(IID_PPV_ARGS(&d))) || d == nullptr) {
        std::printf("[dred] no ID3D12DeviceRemovedExtendedData\n");
        std::fflush(stdout);
        return;
    }
    D3D12_DRED_AUTO_BREADCRUMBS_OUTPUT bo{};
    if (SUCCEEDED(d->GetAutoBreadcrumbsOutput(&bo))) {
        int i = 0;
        for (const D3D12_AUTO_BREADCRUMB_NODE* n = bo.pHeadAutoBreadcrumbNode;
             n != nullptr && i < 32; n = n->pNext, ++i) {
            const UINT done = (n->pLastBreadcrumbValue != nullptr) ? *n->pLastBreadcrumbValue : 0u;
            std::printf("[dred] node#%d list='%ls' queue='%ls' done=%u/%u\n", i,
                        (n->pCommandListDebugNameW != nullptr) ? n->pCommandListDebugNameW : L"?",
                        (n->pCommandQueueDebugNameW != nullptr) ? n->pCommandQueueDebugNameW : L"?",
                        done, n->BreadcrumbCount);
            if (n->pCommandHistory != nullptr && n->BreadcrumbCount > 0u) {
                const UINT lo = (done > 24u) ? (done - 24u) : 0u;
                std::printf("[dred]   ops[%u..%u]=", lo, n->BreadcrumbCount);
                for (UINT k = lo; k < n->BreadcrumbCount && k < lo + 48u; ++k) {
                    std::printf("%d,", static_cast<int>(n->pCommandHistory[k]));
                }
                std::printf("\n");
            }
        }
        if (bo.pHeadAutoBreadcrumbNode == nullptr) { std::printf("[dred] no breadcrumb nodes\n"); }
    }
    D3D12_DRED_PAGE_FAULT_OUTPUT po{};
    if (SUCCEEDED(d->GetPageFaultAllocationOutput(&po))) {
        std::printf("[dred] page_fault_va=0x%llX\n",
                    static_cast<unsigned long long>(po.PageFaultVA));
        const D3D12_DRED_ALLOCATION_NODE* a = po.pHeadExistingAllocationNode;
        for (int i = 0; a != nullptr && i < 12; a = a->pNext, ++i) {
            std::printf("[dred]   alive '%ls' type=%d\n",
                        (a->ObjectNameW != nullptr) ? a->ObjectNameW : L"?",
                        static_cast<int>(a->AllocationType));
        }
        a = po.pHeadRecentFreedAllocationNode;
        for (int i = 0; a != nullptr && i < 12; a = a->pNext, ++i) {
            std::printf("[dred]   freed '%ls' type=%d\n",
                        (a->ObjectNameW != nullptr) ? a->ObjectNameW : L"?",
                        static_cast<int>(a->AllocationType));
        }
    }
    std::fflush(stdout);
}

inline bool rs_enc(ID3D12Device* dev, ID3D12RootSignature** out) {
    D3D12_DESCRIPTOR_RANGE r[3]{};
    r[0].RangeType = D3D12_DESCRIPTOR_RANGE_TYPE_SRV; r[0].NumDescriptors = 1; r[0].BaseShaderRegister = 0;
    r[1].RangeType = D3D12_DESCRIPTOR_RANGE_TYPE_UAV; r[1].NumDescriptors = 1; r[1].BaseShaderRegister = 0;
    r[2].RangeType = D3D12_DESCRIPTOR_RANGE_TYPE_UAV; r[2].NumDescriptors = 1; r[2].BaseShaderRegister = 1;
    D3D12_ROOT_PARAMETER p[4]{};
    p[0].ParameterType = D3D12_ROOT_PARAMETER_TYPE_32BIT_CONSTANTS;
    p[0].Constants.Num32BitValues = 6; p[0].Constants.ShaderRegister = 0;
    p[0].ShaderVisibility = D3D12_SHADER_VISIBILITY_ALL;
    for (int i = 0; i < 3; ++i) {
        p[i + 1].ParameterType = D3D12_ROOT_PARAMETER_TYPE_DESCRIPTOR_TABLE;
        p[i + 1].DescriptorTable.NumDescriptorRanges = 1;
        p[i + 1].DescriptorTable.pDescriptorRanges = &r[i];
        p[i + 1].ShaderVisibility = D3D12_SHADER_VISIBILITY_ALL;
    }
    D3D12_ROOT_SIGNATURE_DESC d{};
    d.NumParameters = 4; d.pParameters = p;
    Microsoft::WRL::ComPtr<ID3DBlob> blob, e;
    if (FAILED(D3D12SerializeRootSignature(&d, D3D_ROOT_SIGNATURE_VERSION_1, &blob, &e))) { return false; }
    return SUCCEEDED(dev->CreateRootSignature(0, blob->GetBufferPointer(), blob->GetBufferSize(),
                                              __uuidof(ID3D12RootSignature),
                                              reinterpret_cast<void**>(out)));
}

inline bool rs_dec(ID3D12Device* dev, ID3D12RootSignature** out) {
    D3D12_DESCRIPTOR_RANGE r[2]{};
    r[0].RangeType = D3D12_DESCRIPTOR_RANGE_TYPE_SRV; r[0].NumDescriptors = 1; r[0].BaseShaderRegister = 0;
    r[1].RangeType = D3D12_DESCRIPTOR_RANGE_TYPE_UAV; r[1].NumDescriptors = 1; r[1].BaseShaderRegister = 0;
    D3D12_ROOT_PARAMETER p[3]{};
    p[0].ParameterType = D3D12_ROOT_PARAMETER_TYPE_32BIT_CONSTANTS;
    p[0].Constants.Num32BitValues = 6; p[0].Constants.ShaderRegister = 0;
    p[0].ShaderVisibility = D3D12_SHADER_VISIBILITY_ALL;
    for (int i = 0; i < 2; ++i) {
        p[i + 1].ParameterType = D3D12_ROOT_PARAMETER_TYPE_DESCRIPTOR_TABLE;
        p[i + 1].DescriptorTable.NumDescriptorRanges = 1;
        p[i + 1].DescriptorTable.pDescriptorRanges = &r[i];
        p[i + 1].ShaderVisibility = D3D12_SHADER_VISIBILITY_ALL;
    }
    D3D12_ROOT_SIGNATURE_DESC d{};
    d.NumParameters = 3; d.pParameters = p;
    Microsoft::WRL::ComPtr<ID3DBlob> blob, e;
    if (FAILED(D3D12SerializeRootSignature(&d, D3D_ROOT_SIGNATURE_VERSION_1, &blob, &e))) { return false; }
    return SUCCEEDED(dev->CreateRootSignature(0, blob->GetBufferPointer(), blob->GetBufferSize(),
                                              __uuidof(ID3D12RootSignature),
                                              reinterpret_cast<void**>(out)));
}

// ★ X1b：UI 解码融合（t0 raw slot / t1 present / t2 LUT / u0 hud.out）+ 静态线性采样器
inline bool rs_decf(ID3D12Device* dev, ID3D12RootSignature** out) {
    D3D12_DESCRIPTOR_RANGE r[4]{};
    r[0].RangeType = D3D12_DESCRIPTOR_RANGE_TYPE_SRV; r[0].NumDescriptors = 1; r[0].BaseShaderRegister = 0;
    r[1].RangeType = D3D12_DESCRIPTOR_RANGE_TYPE_SRV; r[1].NumDescriptors = 1; r[1].BaseShaderRegister = 1;
    r[2].RangeType = D3D12_DESCRIPTOR_RANGE_TYPE_SRV; r[2].NumDescriptors = 1; r[2].BaseShaderRegister = 2;
    r[3].RangeType = D3D12_DESCRIPTOR_RANGE_TYPE_UAV; r[3].NumDescriptors = 1; r[3].BaseShaderRegister = 0;
    D3D12_ROOT_PARAMETER p[5]{};
    p[0].ParameterType = D3D12_ROOT_PARAMETER_TYPE_32BIT_CONSTANTS;
    p[0].Constants.Num32BitValues = 6; p[0].Constants.ShaderRegister = 0;
    p[0].ShaderVisibility = D3D12_SHADER_VISIBILITY_ALL;
    for (int i = 0; i < 4; ++i) {
        p[i + 1].ParameterType = D3D12_ROOT_PARAMETER_TYPE_DESCRIPTOR_TABLE;
        p[i + 1].DescriptorTable.NumDescriptorRanges = 1;
        p[i + 1].DescriptorTable.pDescriptorRanges = &r[i];
        p[i + 1].ShaderVisibility = D3D12_SHADER_VISIBILITY_ALL;
    }
    D3D12_STATIC_SAMPLER_DESC ss{};
    ss.Filter = D3D12_FILTER_MIN_MAG_MIP_LINEAR;
    ss.AddressU = ss.AddressV = ss.AddressW = D3D12_TEXTURE_ADDRESS_MODE_CLAMP;
    ss.ShaderRegister = 0; ss.RegisterSpace = 0;
    ss.ShaderVisibility = D3D12_SHADER_VISIBILITY_ALL;
    ss.MaxLOD = D3D12_FLOAT32_MAX;
    D3D12_ROOT_SIGNATURE_DESC d{};
    d.NumParameters = 5; d.pParameters = p;
    d.NumStaticSamplers = 1; d.pStaticSamplers = &ss;
    Microsoft::WRL::ComPtr<ID3DBlob> blob, e;
    if (FAILED(D3D12SerializeRootSignature(&d, D3D_ROOT_SIGNATURE_VERSION_1, &blob, &e))) { return false; }
    return SUCCEEDED(dev->CreateRootSignature(0, blob->GetBufferPointer(), blob->GetBufferSize(),
                                              __uuidof(ID3D12RootSignature),
                                              reinterpret_cast<void**>(out)));
}

inline bool make_pso(ID3D12Device* dev, ID3D12RootSignature* rs, const std::string& src,
                     const char* entry, bool depth, ID3D12PipelineState** out, std::string* err,
                     bool fp16 = false, bool ui = false, bool final_comp = false,
                     const char* cso_override = nullptr) {
    D3D_SHADER_MACRO m[6]{};
    const bool packed = (entry != nullptr && std::string(entry).find("Packed") != std::string::npos);
    uint32_t mi = 0u;
    if (depth) { m[mi].Name = "DEPTH32"; m[mi].Definition = "1"; ++mi; }
    if (fp16)  { m[mi].Name = "DEPTH_FP16"; m[mi].Definition = "1"; ++mi; }
    if (ui)    { m[mi].Name = "UIFMT_R10"; m[mi].Definition = "1"; ++mi;
                 if (entry != nullptr && entry[0] == 'E') { m[mi].Name = "UI_ALPHA_SPARSE"; m[mi].Definition = "1"; ++mi; } }
    if (final_comp) { m[mi].Name = "FINAL_COMPOSE"; m[mi].Definition = "1"; ++mi; }
    if (packed) { m[mi].Name = "PACKED_WIRE"; m[mi].Definition = "1"; ++mi; }
    Microsoft::WRL::ComPtr<ID3DBlob> cs, e;
    // ★★ 2026-12-13（**发布路径零动态编译**，与仓库其它 shader 一致）：
    //   · 先加载**构建期 CSO**（`shaders/fr_decode.cso` / `fr_decode32.cso` /
    //     `fr_encode.cso` / `fr_encode32.cso`，fxc 与 lock_frame 同源同参）；
    //   · 只有显式 `MGPU_DEV_D3DCOMPILE=1` 才回退到运行时编译（现场调参用）；
    //   · 两者都没有 → 返回 false，调用方降级（codec 关闭，走 1X），**绝不悄悄编译**。
    //   为什么必须这样：运行时 D3DCompile 会在游戏进程里拉起 d3dcompiler_47、
    //   首帧吃 234~913ms，而且它的产物与 fxc 不同 —— 实测同一条解码路径
    //   运行时编译 6 秒 hung、fxc CSO 撑到 84 秒，两者行为根本不同。
    {
        const bool enc = (entry != nullptr && entry[0] == 'E');
        const char* nm = (cso_override != nullptr) ? cso_override
                       : enc ? (ui ? "fr_encode10"
                                   : packed ? (depth ? (fp16 ? "fr_encodep32f16" : "fr_encodep32") : "fr_encodep")
                                            : (depth ? (fp16 ? "fr_encode32f16" : "fr_encode32") : "fr_encode"))
                             : (ui ? (final_comp ? "fr_decode10_final" : "fr_decode10")
                                   : packed ? (depth ? "fr_decodep32" : "fr_decodep")
                                            : (depth ? "fr_decode32" : "fr_decode"));
        void* data = nullptr;
        size_t sz = 0;
        if (mgpu::fg::cso_load(nm, &data, &sz) && data != nullptr && sz > 0) {
            D3D12_COMPUTE_PIPELINE_STATE_DESC pdc{};
            pdc.pRootSignature = rs;
            pdc.CS = { data, sz };
            const HRESULT hrc = dev->CreateComputePipelineState(
                &pdc, __uuidof(ID3D12PipelineState), reinterpret_cast<void**>(out));
            mgpu::fg::cso_free(data);
            static int told_cso = 0;
            if (told_cso < 4) {
                ++told_cso;
                std::printf("[fr] pso %s <- build-time CSO (%zu bytes) hr=0x%08lX\n",
                            nm, sz, static_cast<unsigned long>(hrc));
                std::fflush(stdout);
            }
            if (SUCCEEDED(hrc) && *out != nullptr) { return true; }
            if (err != nullptr) { *err = std::string(entry) + ": CSO PSO failed"; }
            return false;
        }
    }
    {
        const char* dev = std::getenv("MGPU_DEV_D3DCOMPILE");
        if (dev == nullptr || dev[0] != '1') {
            static int told_nocso = 0;
            if (told_nocso < 2) {
                ++told_nocso;
                const bool enc2 = (entry != nullptr && entry[0] == 'E');
                std::printf("[fr] pso %s: no CSO (need shaders\\%s.cso) and "
                            "MGPU_DEV_D3DCOMPILE!=1 -> codec disabled\n",
                            entry ? entry : "?",
                            enc2 ? (depth ? "fr_encode32" : "fr_encode")
                                 : (depth ? "fr_decode32" : "fr_decode"));
                std::fflush(stdout);
            }
            if (err != nullptr) { *err = std::string(entry) + ": no CSO"; }
            return false;
        }
    }
    if (FAILED(D3DCompile(src.data(), src.size(), "fr_codec", m, nullptr, entry, "cs_5_0",
                          D3DCOMPILE_OPTIMIZATION_LEVEL3, 0, &cs, &e))) {
        if (err != nullptr) {
            *err = std::string(entry) + ": " + (e ? static_cast<const char*>(e->GetBufferPointer()) : "?");
        }
        return false;
    }
    D3D12_COMPUTE_PIPELINE_STATE_DESC pd{};
    pd.pRootSignature = rs;
    pd.CS = { cs->GetBufferPointer(), cs->GetBufferSize() };
    return SUCCEEDED(dev->CreateComputePipelineState(&pd, __uuidof(ID3D12PipelineState),
                                                     reinterpret_cast<void**>(out)));
}

inline bool ensure_tilelen(FrCodecGpu& c, uint32_t idx, uint32_t tiles) {
    if (idx >= 16u) { return false; }
    if (c.tilelen[idx] != nullptr && c.tilelen_tiles[idx] >= tiles) { return true; }
    D3D12_HEAP_PROPERTIES hp{};
    hp.Type = D3D12_HEAP_TYPE_DEFAULT;
    D3D12_RESOURCE_DESC bd{};
    bd.Dimension = D3D12_RESOURCE_DIMENSION_BUFFER;
    bd.Width = static_cast<UINT64>(tiles) * 4ull;
    bd.Height = 1; bd.DepthOrArraySize = 1; bd.MipLevels = 1;
    bd.Format = DXGI_FORMAT_UNKNOWN; bd.SampleDesc.Count = 1;
    bd.Layout = D3D12_TEXTURE_LAYOUT_ROW_MAJOR;
    bd.Flags = D3D12_RESOURCE_FLAG_ALLOW_UNORDERED_ACCESS;
    Microsoft::WRL::ComPtr<ID3D12Resource> r;
    if (FAILED(c.dev->CreateCommittedResource(&hp, D3D12_HEAP_FLAG_NONE, &bd,
                                              D3D12_RESOURCE_STATE_COMMON, nullptr, IID_PPV_ARGS(&r)))) {
        return false;
    }
    c.tilelen[idx] = r;
    c.tilelen_tiles[idx] = tiles;
    return true;
}

// ★ 私有 staging 槽（每 in-flight 槽一份）：codec 写这里，再拷进共享槽。
inline bool ensure_stage(FrCodecGpu& c, uint32_t idx, uint64_t bytes) {
    if (idx >= 16u) { return false; }
    if (c.stage[idx] != nullptr && c.stage_bytes[idx] >= bytes) { return true; }
    D3D12_HEAP_PROPERTIES hp{};
    hp.Type = D3D12_HEAP_TYPE_DEFAULT;
    D3D12_RESOURCE_DESC bd{};
    bd.Dimension = D3D12_RESOURCE_DIMENSION_BUFFER;
    bd.Width = (bytes + 65535ull) & ~65535ull;
    bd.Height = 1; bd.DepthOrArraySize = 1; bd.MipLevels = 1;
    bd.Format = DXGI_FORMAT_UNKNOWN; bd.SampleDesc.Count = 1;
    bd.Layout = D3D12_TEXTURE_LAYOUT_ROW_MAJOR;
    bd.Flags = D3D12_RESOURCE_FLAG_ALLOW_UNORDERED_ACCESS;
    Microsoft::WRL::ComPtr<ID3D12Resource> r;
    if (FAILED(c.dev->CreateCommittedResource(&hp, D3D12_HEAP_FLAG_NONE, &bd,
                                              D3D12_RESOURCE_STATE_COMMON, nullptr, IID_PPV_ARGS(&r)))) {
        return false;
    }
    c.stage[idx] = r;
    c.stage_bytes[idx] = bd.Width;
    return true;
}

}  // namespace fr_detail

inline bool FrCodecGpu::init(ID3D12Device* d, const std::string& hlsl, std::string* err) {
    if (ready) { return true; }
    if (d == nullptr || hlsl.empty()) { return false; }
    dev = d;
    if (!fr_detail::rs_enc(dev.Get(), rs_enc.GetAddressOf()) ||
        !fr_detail::rs_dec(dev.Get(), rs_dec.GetAddressOf()) ||
        !fr_detail::rs_decf(dev.Get(), rs_decf.GetAddressOf())) {
        if (err != nullptr) { *err = "root signature"; }
        return false;
    }
    if (!fr_detail::make_pso(dev.Get(), rs_enc.Get(), hlsl, "Encode", false, enc_mv.GetAddressOf(), err) ||
        !fr_detail::make_pso(dev.Get(), rs_enc.Get(), hlsl, "Encode", true, enc_dp.GetAddressOf(), err) ||
        !fr_detail::make_pso(dev.Get(), rs_dec.Get(), hlsl, "Decode", false, dec_mv.GetAddressOf(), err) ||
        !fr_detail::make_pso(dev.Get(), rs_dec.Get(), hlsl, "Decode", true, dec_dp.GetAddressOf(), err)) {
        return false;
    }
    // ★ 2026-12-14（packed wire）：可选加载；CSO 不在就 packed_ready=false（调用方回退旧格式）。
    packed_ready =
        fr_detail::make_pso(dev.Get(), rs_enc.Get(), hlsl, "EncodePacked", false, encp_mv.GetAddressOf(), nullptr) &&
        fr_detail::make_pso(dev.Get(), rs_enc.Get(), hlsl, "EncodePacked", true, encp_dp.GetAddressOf(), nullptr) &&
        fr_detail::make_pso(dev.Get(), rs_dec.Get(), hlsl, "DecodePacked", false, decp_mv.GetAddressOf(), nullptr) &&
        fr_detail::make_pso(dev.Get(), rs_dec.Get(), hlsl, "DecodePacked", true, decp_dp.GetAddressOf(), nullptr);
    // ★ 2026-12-14（A：DepthFp16）：可选变体；CSO 缺失不影响普通深度路径。
    depth_fp16_ready =
        fr_detail::make_pso(dev.Get(), rs_enc.Get(), hlsl, "Encode", true, enc_dp_f16.GetAddressOf(), nullptr, true);
    if (depth_fp16_ready) {
        (void)fr_detail::make_pso(dev.Get(), rs_enc.Get(), hlsl, "EncodePacked", true,
                                  encp_dp_f16.GetAddressOf(), nullptr, true);
    }
    ui_ready =
        fr_detail::make_pso(dev.Get(), rs_enc.Get(), hlsl, "Encode", false, enc_ui.GetAddressOf(), nullptr, false, true) &&
        fr_detail::make_pso(dev.Get(), rs_dec.Get(), hlsl, "Decode", false, dec_ui.GetAddressOf(), nullptr, false, true);
    ui_final_ready = ui_ready &&
        fr_detail::make_pso(dev.Get(), rs_decf.Get(), hlsl, "Decode", false,
                            dec_ui_final.GetAddressOf(), nullptr, false, true, true);
    colour_ready = fr_detail::make_pso(dev.Get(), rs_enc.Get(), hlsl, "Encode", false,
                                       enc_ui_opaque.GetAddressOf(), nullptr, false, true,
                                       false, "fr_encode10o");
    // ★ 2026-12-25（packed colour wire）：可选变体；CSO 缺失 ⇒ colour_packed_ready=false（调用方回退整槽）
    // ★ 2026-12-28：UI 原图 RGBA8 变体（CSO 缺失 ⇒ ui8_ready=false，调用方回退旧 patch 路径）
    ui8_ready =
        fr_detail::make_pso(dev.Get(), rs_enc.Get(), hlsl, "Encode", false,
                            enc_ui8.GetAddressOf(), nullptr, false, true,
                            false, "fr_encode8") &&
        fr_detail::make_pso(dev.Get(), rs_dec.Get(), hlsl, "Decode", false,
                            dec_ui8.GetAddressOf(), nullptr, false, true,
                            false, "fr_decode8");
    colour_packed_ready =
        fr_detail::make_pso(dev.Get(), rs_enc.Get(), hlsl, "EncodePacked", false,
                            encp_colour.GetAddressOf(), nullptr, false, true,
                            false, "fr_encode10op") &&
        fr_detail::make_pso(dev.Get(), rs_dec.Get(), hlsl, "DecodePacked", false,
                            decp_colour.GetAddressOf(), nullptr, false, true,
                            false, "fr_decode10p");
    D3D12_DESCRIPTOR_HEAP_DESC hd{};
    hd.Type = D3D12_DESCRIPTOR_HEAP_TYPE_CBV_SRV_UAV;
    hd.NumDescriptors = 5u * kRing;
    hd.Flags = D3D12_DESCRIPTOR_HEAP_FLAG_SHADER_VISIBLE;
    if (FAILED(dev->CreateDescriptorHeap(&hd, IID_PPV_ARGS(&heap)))) {
        if (err != nullptr) { *err = "heap"; }
        return false;
    }
    ready = true;
    return true;
}

// encode：**直接写进 slotBuf**（跨卡 buffer，placed + ALLOW_UNORDERED_ACCESS）。
//   调用方负责：slotBuf 两端 desc 一致、状态为 COMMON、编码在同一 list 上。
inline bool FrCodecGpu::encode(ID3D12GraphicsCommandList* cl, ID3D12Resource* srcTex,
                               uint32_t srcState, ID3D12Resource* slotBuf,
                               uint32_t w, uint32_t h, bool isDepth, bool final_copy,
                               bool leave_common) {
    if (!ready || cl == nullptr || srcTex == nullptr || slotBuf == nullptr) { return false; }
    fr_detail::dred_marker(cl, isDepth ? 0x1002ull : 0x1001ull);   // DRED: encode
    const uint32_t rg   = ring++;
    const uint32_t slot = rg % kRing;
    const uint32_t si   = rg % 16u;     // staging 每 in-flight 槽一份（≥2×最大在飞帧数）
    { const int ds_ = isDepth ? 1 : 0; tl_si[ds_] = static_cast<int>(si);
      tl_tiles[ds_] = static_cast<uint32_t>(tiles(w, h)); }
    if (!fr_detail::ensure_tilelen(*this, si, static_cast<uint32_t>(tiles(w, h)))) { return false; }
    if (final_copy && !fr_detail::ensure_stage(*this, si, slotBuf->GetDesc().Width)) { return false; }
    ID3D12Resource* outBuf = final_copy ? stage[si].Get() : slotBuf;
    const UINT inc = dev->GetDescriptorHandleIncrementSize(D3D12_DESCRIPTOR_HEAP_TYPE_CBV_SRV_UAV);
    D3D12_CPU_DESCRIPTOR_HANDLE cpu = heap->GetCPUDescriptorHandleForHeapStart();
    cpu.ptr += static_cast<size_t>(slot) * 5u * inc;
    D3D12_GPU_DESCRIPTOR_HANDLE gpu = heap->GetGPUDescriptorHandleForHeapStart();
    gpu.ptr += static_cast<UINT64>(slot) * 5u * inc;
    {   // t0：源纹理
        D3D12_SHADER_RESOURCE_VIEW_DESC v{};
        // ★★ 2026-12-13（**GPU hang 真根因**）：SRV 必须用**资源自己的格式**。
        //   D3D12 只允许 `R32_TYPELESS` 资源被 view 成 R32_FLOAT；游戏的深度是
        //   `D32_FLOAT`（非 typeless），拿 R32_FLOAT 建 SRV 是**非法描述符** ⇒
        //   首次使用即 device hung（0x887A0001、DRED 无页错误、CPU 侧 encode 成功）。
        //   沙盒里 depth 源本来就叫 R32_FLOAT，所以永远看不出来。
        const DXGI_FORMAT src_fmt = srcTex->GetDesc().Format;
        v.Format = (src_fmt == DXGI_FORMAT_R32_TYPELESS) ? DXGI_FORMAT_R32_FLOAT
                 : (src_fmt == DXGI_FORMAT_R16G16_TYPELESS) ? DXGI_FORMAT_R16G16_FLOAT
                 : (src_fmt != DXGI_FORMAT_UNKNOWN) ? src_fmt
                 : (isDepth ? DXGI_FORMAT_D32_FLOAT : DXGI_FORMAT_R16G16_FLOAT);
        v.ViewDimension = D3D12_SRV_DIMENSION_TEXTURE2D;
        v.Shader4ComponentMapping = D3D12_DEFAULT_SHADER_4_COMPONENT_MAPPING;
        v.Texture2D.MipLevels = 1;
        dev->CreateShaderResourceView(srcTex, &v, cpu);
    }
    {   // u0：slot（RAW）—— ★ 写**私有 staging**，不直接写跨适配器共享槽
        D3D12_CPU_DESCRIPTOR_HANDLE d2 = cpu; d2.ptr += inc;
        D3D12_UNORDERED_ACCESS_VIEW_DESC v{};
        v.Format = DXGI_FORMAT_R32_TYPELESS;
        v.ViewDimension = D3D12_UAV_DIMENSION_BUFFER;
        v.Buffer.Flags = D3D12_BUFFER_UAV_FLAG_RAW;
        v.Buffer.NumElements = static_cast<UINT>(outBuf->GetDesc().Width / 4ull);
        dev->CreateUnorderedAccessView(outBuf, nullptr, &v, d2);
    }
    {   // u1：TileLen
        D3D12_CPU_DESCRIPTOR_HANDLE d3 = cpu; d3.ptr += 2u * inc;
        D3D12_UNORDERED_ACCESS_VIEW_DESC v{};
        v.Format = DXGI_FORMAT_UNKNOWN;
        v.ViewDimension = D3D12_UAV_DIMENSION_BUFFER;
        v.Buffer.NumElements = tilelen_tiles[si];
        v.Buffer.StructureByteStride = 4;
        dev->CreateUnorderedAccessView(tilelen[si].Get(), nullptr, &v, d3);
    }
    D3D12_RESOURCE_BARRIER b{};
    b.Type = D3D12_RESOURCE_BARRIER_TYPE_TRANSITION;
    b.Transition.pResource = srcTex;
    b.Transition.Subresource = D3D12_RESOURCE_BARRIER_ALL_SUBRESOURCES;
    b.Transition.StateBefore = static_cast<D3D12_RESOURCE_STATES>(srcState);
    // ★★ 2026-12-13：**DSV 资源当 SRV 读时必须带 DEPTH_READ**。
    //   游戏深度是 D32_FLOAT（ALLOW_DEPTH_STENCIL）纹理；把 DSV 资源转到
    //   纯 NON_PIXEL_SHADER_RESOURCE 是**非法状态**（深度面仍需 DEPTH_READ）。
    //   AMD 上的表现不是报错而是 **device hung**（0x887A0001，DRED 无页错误、
    //   breadcrumbs 全是游戏自己的 list 且都 Finished）—— 与真机现象完全一致。
    //   沙盒里 depth 是普通纹理（无 DSV flag），所以永远踩不到。
    D3D12_RESOURCE_STATES srv_state = D3D12_RESOURCE_STATE_NON_PIXEL_SHADER_RESOURCE;
    if ((srcTex->GetDesc().Flags & D3D12_RESOURCE_FLAG_ALLOW_DEPTH_STENCIL) != 0) {
        srv_state = static_cast<D3D12_RESOURCE_STATES>(
            D3D12_RESOURCE_STATE_NON_PIXEL_SHADER_RESOURCE | D3D12_RESOURCE_STATE_DEPTH_READ);
    }
    b.Transition.StateAfter = srv_state;
    cl->ResourceBarrier(1, &b);

    // ★★ 2026-12-13（对照 lock_frame 060_frame_io.inc / 040_cadence.inc:1480）：
    //   **compute 写 buffer 之前必须显式把目标转到 UNORDERED_ACCESS**。
    //   lock_frame 的注释点名过这条坑：buffer 不能处于 COMMON 被 UAV 写；
    //   只有 UAV barrier 是不够的（那是"写完之后可见性"用的）。
    {
        D3D12_RESOURCE_BARRIER s{};
        s.Type = D3D12_RESOURCE_BARRIER_TYPE_TRANSITION;
        s.Transition.pResource = outBuf;
        s.Transition.Subresource = D3D12_RESOURCE_BARRIER_ALL_SUBRESOURCES;
        s.Transition.StateBefore = D3D12_RESOURCE_STATE_COMMON;
        s.Transition.StateAfter  = D3D12_RESOURCE_STATE_UNORDERED_ACCESS;
        cl->ResourceBarrier(1, &s);
    }

    ID3D12DescriptorHeap* heaps[1] = { heap.Get() };
    cl->SetDescriptorHeaps(1, heaps);
    cl->SetComputeRootSignature(rs_enc.Get());
    cl->SetPipelineState(isDepth ? ((depth_fp16 && depth_fp16_ready && enc_dp_f16 != nullptr)
                                        ? enc_dp_f16.Get() : enc_dp.Get())
                                 : enc_mv.Get());
    const uint32_t cb[6] = { w, h, 1u, tiles_x(w), tiles_y(h), kSlotWords };
    cl->SetComputeRoot32BitConstants(0, 6, cb, 0);
    D3D12_GPU_DESCRIPTOR_HANDLE h1 = gpu, h2 = gpu;
    h1.ptr += inc; h2.ptr += 2u * inc;
    cl->SetComputeRootDescriptorTable(1, gpu);
    cl->SetComputeRootDescriptorTable(2, h1);
    cl->SetComputeRootDescriptorTable(3, h2);
    cl->Dispatch(static_cast<UINT>(tiles(w, h)), 1u, 1u);

    D3D12_RESOURCE_BARRIER ub{};
    ub.Type = D3D12_RESOURCE_BARRIER_TYPE_UAV;
    ub.UAV.pResource = outBuf;
    cl->ResourceBarrier(1, &ub);
    if (!final_copy) {
        D3D12_RESOURCE_BARRIER oc{};
        oc.Type = D3D12_RESOURCE_BARRIER_TYPE_TRANSITION;
        oc.Transition.pResource = outBuf;
        oc.Transition.Subresource = D3D12_RESOURCE_BARRIER_ALL_SUBRESOURCES;
        oc.Transition.StateBefore = D3D12_RESOURCE_STATE_UNORDERED_ACCESS;
        // ★ 2026-12-14（fr_direct）：直写共享槽后回到 COMMON（跨适配器共享资源的规范状态）
        oc.Transition.StateAfter  = leave_common ? D3D12_RESOURCE_STATE_COMMON
                                                 : D3D12_RESOURCE_STATE_COPY_SOURCE;
        cl->ResourceBarrier(1, &oc);
        return true;   // 跨卡槽的写交给 COPY 引擎（生产端 PendingCopy）
    }
    // ★ 2026-12-13：staging(UAV) → COPY_SOURCE，共享槽 COMMON → COPY_DEST，
    //   CopyBufferRegion 落到跨适配器共享内存（**绝不**用 compute UAV 直接写它），
    //   然后两边都还原成 COMMON。
    {
        D3D12_RESOURCE_BARRIER t1{};
        t1.Type = D3D12_RESOURCE_BARRIER_TYPE_TRANSITION;
        t1.Transition.pResource = outBuf;
        t1.Transition.Subresource = D3D12_RESOURCE_BARRIER_ALL_SUBRESOURCES;
        t1.Transition.StateBefore = D3D12_RESOURCE_STATE_UNORDERED_ACCESS;
        t1.Transition.StateAfter  = D3D12_RESOURCE_STATE_COPY_SOURCE;
        D3D12_RESOURCE_BARRIER t2{};
        t2.Type = D3D12_RESOURCE_BARRIER_TYPE_TRANSITION;
        t2.Transition.pResource = slotBuf;
        t2.Transition.Subresource = D3D12_RESOURCE_BARRIER_ALL_SUBRESOURCES;
        t2.Transition.StateBefore = D3D12_RESOURCE_STATE_COMMON;
        t2.Transition.StateAfter  = D3D12_RESOURCE_STATE_COPY_DEST;
        cl->ResourceBarrier(1, &t1);
        cl->ResourceBarrier(1, &t2);
        cl->CopyBufferRegion(slotBuf, 0ull, outBuf, 0ull, slotBuf->GetDesc().Width);
        D3D12_RESOURCE_BARRIER t3 = t2;
        t3.Transition.StateBefore = D3D12_RESOURCE_STATE_COPY_DEST;
        t3.Transition.StateAfter  = D3D12_RESOURCE_STATE_COMMON;
        D3D12_RESOURCE_BARRIER t4 = t1;
        t4.Transition.StateBefore = D3D12_RESOURCE_STATE_COPY_SOURCE;
        t4.Transition.StateAfter  = D3D12_RESOURCE_STATE_COMMON;
        cl->ResourceBarrier(1, &t3);
        cl->ResourceBarrier(1, &t4);
    }
    // 还原源纹理状态
    D3D12_RESOURCE_BARRIER b2{};
    b2.Type = D3D12_RESOURCE_BARRIER_TYPE_TRANSITION;
    b2.Transition.pResource = srcTex;
    b2.Transition.Subresource = D3D12_RESOURCE_BARRIER_ALL_SUBRESOURCES;
    b2.Transition.StateBefore = srv_state;   // ★ 与上面一致（DSV 资源带 DEPTH_READ）
    b2.Transition.StateAfter = static_cast<D3D12_RESOURCE_STATES>(srcState);
    cl->ResourceBarrier(1, &b2);
    return true;
}

// ★ X1b：UI 解码 + LUT + HUDless 重建融合单 pass（t0 槽 / t1 present / t2 LUT -> hud.out）
inline bool FrCodecGpu::decode_ui_final(ID3D12GraphicsCommandList* cl, ID3D12Resource* slotBuf,
                                        ID3D12Resource* present, ID3D12Resource* lut3d,
                                        ID3D12Resource* dstTex, uint32_t w, uint32_t h) {
    if (!ready || !ui_final_ready || cl == nullptr || slotBuf == nullptr ||
        present == nullptr || lut3d == nullptr || dstTex == nullptr) { return false; }
    fr_detail::dred_marker(cl, 0x2301ull);
    const uint32_t rg = ring++;
    const uint32_t slot = rg % kRing;
    const UINT inc = dev->GetDescriptorHandleIncrementSize(D3D12_DESCRIPTOR_HEAP_TYPE_CBV_SRV_UAV);
    D3D12_CPU_DESCRIPTOR_HANDLE cpu = heap->GetCPUDescriptorHandleForHeapStart();
    cpu.ptr += static_cast<size_t>(slot) * 5u * inc;
    D3D12_GPU_DESCRIPTOR_HANDLE gpu = heap->GetGPUDescriptorHandleForHeapStart();
    gpu.ptr += static_cast<UINT64>(slot) * 5u * inc;
    // [0] t0 raw slot
    {
        D3D12_SHADER_RESOURCE_VIEW_DESC v{};
        v.Format = DXGI_FORMAT_R32_TYPELESS;
        v.ViewDimension = D3D12_SRV_DIMENSION_BUFFER;
        v.Shader4ComponentMapping = D3D12_DEFAULT_SHADER_4_COMPONENT_MAPPING;
        v.Buffer.Flags = D3D12_BUFFER_SRV_FLAG_RAW;
        v.Buffer.NumElements = static_cast<UINT>(slotBuf->GetDesc().Width / 4ull);
        dev->CreateShaderResourceView(slotBuf, &v, cpu);
    }
    // [1] u0 dst
    {
        D3D12_CPU_DESCRIPTOR_HANDLE d = cpu; d.ptr += inc;
        D3D12_UNORDERED_ACCESS_VIEW_DESC v{};
        const DXGI_FORMAT f = dstTex->GetDesc().Format;
        v.Format = (f != DXGI_FORMAT_UNKNOWN) ? f : DXGI_FORMAT_R10G10B10A2_UNORM;
        v.ViewDimension = D3D12_UAV_DIMENSION_TEXTURE2D;
        dev->CreateUnorderedAccessView(dstTex, nullptr, &v, d);
    }
    // [2] t1 present
    {
        D3D12_CPU_DESCRIPTOR_HANDLE d = cpu; d.ptr += 2u * inc;
        D3D12_SHADER_RESOURCE_VIEW_DESC v{};
        const DXGI_FORMAT f = present->GetDesc().Format;
        v.Format = (f != DXGI_FORMAT_UNKNOWN) ? f : DXGI_FORMAT_R10G10B10A2_UNORM;
        v.ViewDimension = D3D12_SRV_DIMENSION_TEXTURE2D;
        v.Shader4ComponentMapping = D3D12_DEFAULT_SHADER_4_COMPONENT_MAPPING;
        v.Texture2D.MipLevels = 1;
        dev->CreateShaderResourceView(present, &v, d);
    }
    // [3] t2 LUT 3D
    {
        D3D12_CPU_DESCRIPTOR_HANDLE d = cpu; d.ptr += 3u * inc;
        D3D12_SHADER_RESOURCE_VIEW_DESC v{};
        v.Format = DXGI_FORMAT_R16G16B16A16_FLOAT;
        v.ViewDimension = D3D12_SRV_DIMENSION_TEXTURE3D;
        v.Shader4ComponentMapping = D3D12_DEFAULT_SHADER_4_COMPONENT_MAPPING;
        v.Texture3D.MipLevels = 1;
        dev->CreateShaderResourceView(lut3d, &v, d);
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
    const D3D12_RESOURCE_STATES srv = D3D12_RESOURCE_STATE_NON_PIXEL_SHADER_RESOURCE;
    bar(slotBuf, D3D12_RESOURCE_STATE_COMMON, srv);
    bar(present, D3D12_RESOURCE_STATE_COMMON, srv);
    bar(lut3d, D3D12_RESOURCE_STATE_COMMON, srv);
    bar(dstTex, D3D12_RESOURCE_STATE_COMMON, D3D12_RESOURCE_STATE_UNORDERED_ACCESS);
    ID3D12DescriptorHeap* heaps[1] = { heap.Get() };
    cl->SetDescriptorHeaps(1, heaps);
    cl->SetComputeRootSignature(rs_decf.Get());
    cl->SetPipelineState(dec_ui_final.Get());
    const uint32_t cb[6] = { w, h, 1u, tiles_x(w), tiles_y(h), kSlotWords };
    cl->SetComputeRoot32BitConstants(0, 6, cb, 0);
    D3D12_GPU_DESCRIPTOR_HANDLE h0 = gpu, h1 = gpu, h2 = gpu, h3 = gpu;
    h1.ptr += inc; h2.ptr += 2u * inc; h3.ptr += 3u * inc;
    cl->SetComputeRootDescriptorTable(1, h0);   // t0 raw slot
    cl->SetComputeRootDescriptorTable(2, h2);   // t1 present
    cl->SetComputeRootDescriptorTable(3, h3);   // t2 LUT 3D
    cl->SetComputeRootDescriptorTable(4, h1);   // u0 dst
    cl->Dispatch(static_cast<UINT>(tiles(w, h)), 1u, 1u);
    {
        D3D12_RESOURCE_BARRIER ub{};
        ub.Type = D3D12_RESOURCE_BARRIER_TYPE_UAV;
        ub.UAV.pResource = dstTex;
        cl->ResourceBarrier(1, &ub);
    }
    bar(slotBuf, srv, D3D12_RESOURCE_STATE_COMMON);
    bar(present, srv, D3D12_RESOURCE_STATE_COMMON);
    bar(lut3d, srv, D3D12_RESOURCE_STATE_COMMON);
    bar(dstTex, D3D12_RESOURCE_STATE_UNORDERED_ACCESS, D3D12_RESOURCE_STATE_COMMON);
    return true;
}

// ★ 2026-12-14（B：UI patch sparse）：R10 直写共享槽（与 fr_direct 同形：UAV 直写→COMMON），
//   shader 为 UIFMT_R10 + UI_ALPHA_SPARSE（alpha=0 的空 tile 只写 4B mode=3 头）。
inline bool FrCodecGpu::encode_ui_direct(ID3D12GraphicsCommandList* cl, ID3D12Resource* srcTex,
                                         uint32_t srcState, ID3D12Resource* slotBuf,
                                         uint32_t w, uint32_t h, bool ui8) {
    if (!ready || !(ui8 ? ui8_ready : ui_ready) || cl == nullptr || srcTex == nullptr || slotBuf == nullptr) { return false; }
    fr_detail::dred_marker(cl, 0x1301ull);
    const uint32_t rg   = ring++;
    const uint32_t slot = rg % kRing;
    const uint32_t si   = rg % 16u;
    tl_si[2] = static_cast<int>(si);
    tl_tiles[2] = static_cast<uint32_t>(tiles(w, h));
    if (!fr_detail::ensure_tilelen(*this, si, static_cast<uint32_t>(tiles(w, h)))) { return false; }
    const UINT inc = dev->GetDescriptorHandleIncrementSize(D3D12_DESCRIPTOR_HEAP_TYPE_CBV_SRV_UAV);
    D3D12_CPU_DESCRIPTOR_HANDLE cpu = heap->GetCPUDescriptorHandleForHeapStart();
    cpu.ptr += static_cast<size_t>(slot) * 5u * inc;
    D3D12_GPU_DESCRIPTOR_HANDLE gpu = heap->GetGPUDescriptorHandleForHeapStart();
    gpu.ptr += static_cast<UINT64>(slot) * 5u * inc;
    {
        D3D12_SHADER_RESOURCE_VIEW_DESC v{};
        const DXGI_FORMAT src_fmt = srcTex->GetDesc().Format;
        v.Format = (src_fmt != DXGI_FORMAT_UNKNOWN) ? src_fmt : DXGI_FORMAT_R10G10B10A2_UNORM;
        v.ViewDimension = D3D12_SRV_DIMENSION_TEXTURE2D;
        v.Shader4ComponentMapping = D3D12_DEFAULT_SHADER_4_COMPONENT_MAPPING;
        v.Texture2D.MipLevels = 1;
        dev->CreateShaderResourceView(srcTex, &v, cpu);
    }
    {
        D3D12_CPU_DESCRIPTOR_HANDLE d2 = cpu; d2.ptr += inc;
        D3D12_UNORDERED_ACCESS_VIEW_DESC v{};
        v.Format = DXGI_FORMAT_R32_TYPELESS;
        v.ViewDimension = D3D12_UAV_DIMENSION_BUFFER;
        v.Buffer.Flags = D3D12_BUFFER_UAV_FLAG_RAW;
        v.Buffer.NumElements = static_cast<UINT>(slotBuf->GetDesc().Width / 4ull);
        dev->CreateUnorderedAccessView(slotBuf, nullptr, &v, d2);
    }
    {
        D3D12_CPU_DESCRIPTOR_HANDLE d3 = cpu; d3.ptr += 2u * inc;
        D3D12_UNORDERED_ACCESS_VIEW_DESC v{};
        v.Format = DXGI_FORMAT_UNKNOWN;
        v.ViewDimension = D3D12_UAV_DIMENSION_BUFFER;
        v.Buffer.NumElements = tilelen_tiles[si];
        v.Buffer.StructureByteStride = 4;
        dev->CreateUnorderedAccessView(tilelen[si].Get(), nullptr, &v, d3);
    }
    {
        D3D12_RESOURCE_BARRIER b{};
        b.Type = D3D12_RESOURCE_BARRIER_TYPE_TRANSITION;
        b.Transition.pResource = srcTex;
        b.Transition.Subresource = D3D12_RESOURCE_BARRIER_ALL_SUBRESOURCES;
        b.Transition.StateBefore = static_cast<D3D12_RESOURCE_STATES>(srcState);
        b.Transition.StateAfter  = D3D12_RESOURCE_STATE_NON_PIXEL_SHADER_RESOURCE;
        cl->ResourceBarrier(1, &b);
    }
    {
        D3D12_RESOURCE_BARRIER s{};
        s.Type = D3D12_RESOURCE_BARRIER_TYPE_TRANSITION;
        s.Transition.pResource = slotBuf;
        s.Transition.Subresource = D3D12_RESOURCE_BARRIER_ALL_SUBRESOURCES;
        s.Transition.StateBefore = D3D12_RESOURCE_STATE_COMMON;
        s.Transition.StateAfter  = D3D12_RESOURCE_STATE_UNORDERED_ACCESS;
        cl->ResourceBarrier(1, &s);
    }
    ID3D12DescriptorHeap* heaps[1] = { heap.Get() };
    cl->SetDescriptorHeaps(1, heaps);
    cl->SetComputeRootSignature(rs_enc.Get());
    cl->SetPipelineState(ui8 ? enc_ui8.Get() : enc_ui.Get());
    const uint32_t cb[6] = { w, h, 1u, tiles_x(w), tiles_y(h), kSlotWords };
    cl->SetComputeRoot32BitConstants(0, 6, cb, 0);
    D3D12_GPU_DESCRIPTOR_HANDLE h1 = gpu, h2 = gpu;
    h1.ptr += inc; h2.ptr += 2u * inc;
    cl->SetComputeRootDescriptorTable(1, gpu);
    cl->SetComputeRootDescriptorTable(2, h1);
    cl->SetComputeRootDescriptorTable(3, h2);
    cl->Dispatch(static_cast<UINT>(tiles(w, h)), 1u, 1u);
    {
        D3D12_RESOURCE_BARRIER ub{};
        ub.Type = D3D12_RESOURCE_BARRIER_TYPE_UAV;
        ub.UAV.pResource = slotBuf;
        cl->ResourceBarrier(1, &ub);
        ub.UAV.pResource = tilelen[si].Get();
        cl->ResourceBarrier(1, &ub);
    }
    {
        D3D12_RESOURCE_BARRIER oc{};
        oc.Type = D3D12_RESOURCE_BARRIER_TYPE_TRANSITION;
        oc.Transition.pResource = slotBuf;
        oc.Transition.Subresource = D3D12_RESOURCE_BARRIER_ALL_SUBRESOURCES;
        oc.Transition.StateBefore = D3D12_RESOURCE_STATE_UNORDERED_ACCESS;
        oc.Transition.StateAfter  = D3D12_RESOURCE_STATE_COMMON;
        cl->ResourceBarrier(1, &oc);
    }
    {
        D3D12_RESOURCE_BARRIER b2{};
        b2.Type = D3D12_RESOURCE_BARRIER_TYPE_TRANSITION;
        b2.Transition.pResource = srcTex;
        b2.Transition.Subresource = D3D12_RESOURCE_BARRIER_ALL_SUBRESOURCES;
        b2.Transition.StateBefore = D3D12_RESOURCE_STATE_NON_PIXEL_SHADER_RESOURCE;
        b2.Transition.StateAfter  = static_cast<D3D12_RESOURCE_STATES>(srcState);
        cl->ResourceBarrier(1, &b2);
    }
    return true;
}

inline bool FrCodecGpu::encode_colour_direct(ID3D12GraphicsCommandList* cl, ID3D12Resource* srcTex,
                                         uint32_t srcState, ID3D12Resource* slotBuf,
                                         uint32_t w, uint32_t h) {
    if (!ready || !colour_ready || cl == nullptr || srcTex == nullptr || slotBuf == nullptr) { return false; }
    fr_detail::dred_marker(cl, 0x1401ull);
    const uint32_t rg   = ring++;
    const uint32_t slot = rg % kRing;
    const uint32_t si   = rg % 16u;
    tl_si[2] = static_cast<int>(si);
    tl_tiles[2] = static_cast<uint32_t>(tiles(w, h));
    if (!fr_detail::ensure_tilelen(*this, si, static_cast<uint32_t>(tiles(w, h)))) { return false; }
    const UINT inc = dev->GetDescriptorHandleIncrementSize(D3D12_DESCRIPTOR_HEAP_TYPE_CBV_SRV_UAV);
    D3D12_CPU_DESCRIPTOR_HANDLE cpu = heap->GetCPUDescriptorHandleForHeapStart();
    cpu.ptr += static_cast<size_t>(slot) * 5u * inc;
    D3D12_GPU_DESCRIPTOR_HANDLE gpu = heap->GetGPUDescriptorHandleForHeapStart();
    gpu.ptr += static_cast<UINT64>(slot) * 5u * inc;
    {
        D3D12_SHADER_RESOURCE_VIEW_DESC v{};
        const DXGI_FORMAT src_fmt = srcTex->GetDesc().Format;
        v.Format = (src_fmt != DXGI_FORMAT_UNKNOWN) ? src_fmt : DXGI_FORMAT_R10G10B10A2_UNORM;
        v.ViewDimension = D3D12_SRV_DIMENSION_TEXTURE2D;
        v.Shader4ComponentMapping = D3D12_DEFAULT_SHADER_4_COMPONENT_MAPPING;
        v.Texture2D.MipLevels = 1;
        dev->CreateShaderResourceView(srcTex, &v, cpu);
    }
    {
        D3D12_CPU_DESCRIPTOR_HANDLE d2 = cpu; d2.ptr += inc;
        D3D12_UNORDERED_ACCESS_VIEW_DESC v{};
        v.Format = DXGI_FORMAT_R32_TYPELESS;
        v.ViewDimension = D3D12_UAV_DIMENSION_BUFFER;
        v.Buffer.Flags = D3D12_BUFFER_UAV_FLAG_RAW;
        v.Buffer.NumElements = static_cast<UINT>(slotBuf->GetDesc().Width / 4ull);
        dev->CreateUnorderedAccessView(slotBuf, nullptr, &v, d2);
    }
    {
        D3D12_CPU_DESCRIPTOR_HANDLE d3 = cpu; d3.ptr += 2u * inc;
        D3D12_UNORDERED_ACCESS_VIEW_DESC v{};
        v.Format = DXGI_FORMAT_UNKNOWN;
        v.ViewDimension = D3D12_UAV_DIMENSION_BUFFER;
        v.Buffer.NumElements = tilelen_tiles[si];
        v.Buffer.StructureByteStride = 4;
        dev->CreateUnorderedAccessView(tilelen[si].Get(), nullptr, &v, d3);
    }
    {
        D3D12_RESOURCE_BARRIER b{};
        b.Type = D3D12_RESOURCE_BARRIER_TYPE_TRANSITION;
        b.Transition.pResource = srcTex;
        b.Transition.Subresource = D3D12_RESOURCE_BARRIER_ALL_SUBRESOURCES;
        b.Transition.StateBefore = static_cast<D3D12_RESOURCE_STATES>(srcState);
        b.Transition.StateAfter  = D3D12_RESOURCE_STATE_NON_PIXEL_SHADER_RESOURCE;
        cl->ResourceBarrier(1, &b);
    }
    {
        D3D12_RESOURCE_BARRIER s{};
        s.Type = D3D12_RESOURCE_BARRIER_TYPE_TRANSITION;
        s.Transition.pResource = slotBuf;
        s.Transition.Subresource = D3D12_RESOURCE_BARRIER_ALL_SUBRESOURCES;
        s.Transition.StateBefore = D3D12_RESOURCE_STATE_COMMON;
        s.Transition.StateAfter  = D3D12_RESOURCE_STATE_UNORDERED_ACCESS;
        cl->ResourceBarrier(1, &s);
    }
    ID3D12DescriptorHeap* heaps[1] = { heap.Get() };
    cl->SetDescriptorHeaps(1, heaps);
    cl->SetComputeRootSignature(rs_enc.Get());
    cl->SetPipelineState(enc_ui_opaque.Get());
    const uint32_t cb[6] = { w, h, 1u, tiles_x(w), tiles_y(h), kSlotWords };
    cl->SetComputeRoot32BitConstants(0, 6, cb, 0);
    D3D12_GPU_DESCRIPTOR_HANDLE h1 = gpu, h2 = gpu;
    h1.ptr += inc; h2.ptr += 2u * inc;
    cl->SetComputeRootDescriptorTable(1, gpu);
    cl->SetComputeRootDescriptorTable(2, h1);
    cl->SetComputeRootDescriptorTable(3, h2);
    cl->Dispatch(static_cast<UINT>(tiles(w, h)), 1u, 1u);
    {
        D3D12_RESOURCE_BARRIER ub{};
        ub.Type = D3D12_RESOURCE_BARRIER_TYPE_UAV;
        ub.UAV.pResource = slotBuf;
        cl->ResourceBarrier(1, &ub);
        ub.UAV.pResource = tilelen[si].Get();
        cl->ResourceBarrier(1, &ub);
    }
    {
        D3D12_RESOURCE_BARRIER oc{};
        oc.Type = D3D12_RESOURCE_BARRIER_TYPE_TRANSITION;
        oc.Transition.pResource = slotBuf;
        oc.Transition.Subresource = D3D12_RESOURCE_BARRIER_ALL_SUBRESOURCES;
        oc.Transition.StateBefore = D3D12_RESOURCE_STATE_UNORDERED_ACCESS;
        oc.Transition.StateAfter  = D3D12_RESOURCE_STATE_COMMON;
        cl->ResourceBarrier(1, &oc);
    }
    {
        D3D12_RESOURCE_BARRIER b2{};
        b2.Type = D3D12_RESOURCE_BARRIER_TYPE_TRANSITION;
        b2.Transition.pResource = srcTex;
        b2.Transition.Subresource = D3D12_RESOURCE_BARRIER_ALL_SUBRESOURCES;
        b2.Transition.StateBefore = D3D12_RESOURCE_STATE_NON_PIXEL_SHADER_RESOURCE;
        b2.Transition.StateAfter  = static_cast<D3D12_RESOURCE_STATES>(srcState);
        cl->ResourceBarrier(1, &b2);
    }
    return true;
}

// ★ 2026-12-25（packed colour wire）：颜色 v3 紧凑 encode。
//   与 encode_colour_direct 同一算法/描述符布局，只是输出写成 packed 布局：
//     [total words][tiles][off[T]][len[T]][tile data...]
//   outBuf（staging）保持 COMMON 首尾（与整槽路径同约定，COPY 引擎可直接读）；
//   若给 hdrRb：同 list 末尾把 16B header（word0=total）拷到 readback，供 worker 算 DMA 长度。
inline bool FrCodecGpu::encode_colour_packed(ID3D12GraphicsCommandList* cl, ID3D12Resource* srcTex,
                                             uint32_t srcState, ID3D12Resource* outBuf,
                                             uint32_t w, uint32_t h,
                                             ID3D12Resource* zero16, ID3D12Resource* hdrRb) {
    if (!ready || !colour_packed_ready || cl == nullptr || srcTex == nullptr ||
        outBuf == nullptr || zero16 == nullptr) {
        return false;
    }
    fr_detail::dred_marker(cl, 0x1402ull);
    const uint32_t rg   = ring++;
    const uint32_t slot = rg % kRing;
    const uint32_t si   = rg % 16u;
    tl_si[2] = static_cast<int>(si);
    tl_tiles[2] = static_cast<uint32_t>(tiles(w, h));
    if (!fr_detail::ensure_tilelen(*this, si, static_cast<uint32_t>(tiles(w, h)))) { return false; }
    const UINT inc = dev->GetDescriptorHandleIncrementSize(D3D12_DESCRIPTOR_HEAP_TYPE_CBV_SRV_UAV);
    D3D12_CPU_DESCRIPTOR_HANDLE cpu = heap->GetCPUDescriptorHandleForHeapStart();
    cpu.ptr += static_cast<size_t>(slot) * 5u * inc;
    D3D12_GPU_DESCRIPTOR_HANDLE gpu = heap->GetGPUDescriptorHandleForHeapStart();
    gpu.ptr += static_cast<UINT64>(slot) * 5u * inc;
    {   // t0：源纹理（R10）
        D3D12_SHADER_RESOURCE_VIEW_DESC v{};
        const DXGI_FORMAT src_fmt = srcTex->GetDesc().Format;
        v.Format = (src_fmt != DXGI_FORMAT_UNKNOWN) ? src_fmt : DXGI_FORMAT_R10G10B10A2_UNORM;
        v.ViewDimension = D3D12_SRV_DIMENSION_TEXTURE2D;
        v.Shader4ComponentMapping = D3D12_DEFAULT_SHADER_4_COMPONENT_MAPPING;
        v.Texture2D.MipLevels = 1;
        dev->CreateShaderResourceView(srcTex, &v, cpu);
    }
    {   // u0：outBuf（packed staging，RAW）
        D3D12_CPU_DESCRIPTOR_HANDLE d2 = cpu; d2.ptr += inc;
        D3D12_UNORDERED_ACCESS_VIEW_DESC v{};
        v.Format = DXGI_FORMAT_R32_TYPELESS;
        v.ViewDimension = D3D12_UAV_DIMENSION_BUFFER;
        v.Buffer.Flags = D3D12_BUFFER_UAV_FLAG_RAW;
        v.Buffer.NumElements = static_cast<UINT>(outBuf->GetDesc().Width / 4ull);
        dev->CreateUnorderedAccessView(outBuf, nullptr, &v, d2);
    }
    {   // u1：TileLen（coded 统计用）
        D3D12_CPU_DESCRIPTOR_HANDLE d3 = cpu; d3.ptr += 2u * inc;
        D3D12_UNORDERED_ACCESS_VIEW_DESC v{};
        v.Format = DXGI_FORMAT_UNKNOWN;
        v.ViewDimension = D3D12_UAV_DIMENSION_BUFFER;
        v.Buffer.NumElements = tilelen_tiles[si];
        v.Buffer.StructureByteStride = 4;
        dev->CreateUnorderedAccessView(tilelen[si].Get(), nullptr, &v, d3);
    }
    {   // 源纹理：srcState → NON_PIXEL_SR
        D3D12_RESOURCE_BARRIER b{};
        b.Type = D3D12_RESOURCE_BARRIER_TYPE_TRANSITION;
        b.Transition.pResource = srcTex;
        b.Transition.Subresource = D3D12_RESOURCE_BARRIER_ALL_SUBRESOURCES;
        b.Transition.StateBefore = static_cast<D3D12_RESOURCE_STATES>(srcState);
        b.Transition.StateAfter  = D3D12_RESOURCE_STATE_NON_PIXEL_SHADER_RESOURCE;
        cl->ResourceBarrier(1, &b);
    }
    {   // outBuf：COMMON → COPY_DEST → 清零 16B header → UAV
        D3D12_RESOURCE_BARRIER t1{};
        t1.Type = D3D12_RESOURCE_BARRIER_TYPE_TRANSITION;
        t1.Transition.pResource = outBuf;
        t1.Transition.Subresource = D3D12_RESOURCE_BARRIER_ALL_SUBRESOURCES;
        t1.Transition.StateBefore = D3D12_RESOURCE_STATE_COMMON;
        t1.Transition.StateAfter  = D3D12_RESOURCE_STATE_COPY_DEST;
        cl->ResourceBarrier(1, &t1);
        cl->CopyBufferRegion(outBuf, 0ull, zero16, 0ull, 16ull);
        D3D12_RESOURCE_BARRIER t2 = t1;
        t2.Transition.StateBefore = D3D12_RESOURCE_STATE_COPY_DEST;
        t2.Transition.StateAfter  = D3D12_RESOURCE_STATE_UNORDERED_ACCESS;
        cl->ResourceBarrier(1, &t2);
    }
    ID3D12DescriptorHeap* heaps[1] = { heap.Get() };
    cl->SetDescriptorHeaps(1, heaps);
    cl->SetComputeRootSignature(rs_enc.Get());
    cl->SetPipelineState(encp_colour.Get());
    const uint32_t cb[6] = { w, h, 1u, tiles_x(w), tiles_y(h), kSlotWords };
    cl->SetComputeRoot32BitConstants(0, 6, cb, 0);
    D3D12_GPU_DESCRIPTOR_HANDLE h1 = gpu, h2 = gpu;
    h1.ptr += inc; h2.ptr += 2u * inc;
    cl->SetComputeRootDescriptorTable(1, gpu);
    cl->SetComputeRootDescriptorTable(2, h1);
    cl->SetComputeRootDescriptorTable(3, h2);
    cl->Dispatch(static_cast<UINT>(tiles(w, h)), 1u, 1u);
    {
        D3D12_RESOURCE_BARRIER ub{};
        ub.Type = D3D12_RESOURCE_BARRIER_TYPE_UAV;
        ub.UAV.pResource = outBuf;
        cl->ResourceBarrier(1, &ub);
        ub.UAV.pResource = tilelen[si].Get();
        cl->ResourceBarrier(1, &ub);
    }
    {   // outBuf：UAV → COPY_SOURCE（拷 header 到 readback）
        D3D12_RESOURCE_BARRIER oc{};
        oc.Type = D3D12_RESOURCE_BARRIER_TYPE_TRANSITION;
        oc.Transition.pResource = outBuf;
        oc.Transition.Subresource = D3D12_RESOURCE_BARRIER_ALL_SUBRESOURCES;
        oc.Transition.StateBefore = D3D12_RESOURCE_STATE_UNORDERED_ACCESS;
        oc.Transition.StateAfter  = D3D12_RESOURCE_STATE_COPY_SOURCE;
        cl->ResourceBarrier(1, &oc);
    }
    if (hdrRb != nullptr) {
        cl->CopyBufferRegion(hdrRb, 0ull, outBuf, 0ull, 16ull);
    }
    {   // outBuf：COPY_SOURCE → COMMON（DMA 读）
        D3D12_RESOURCE_BARRIER oc2{};
        oc2.Type = D3D12_RESOURCE_BARRIER_TYPE_TRANSITION;
        oc2.Transition.pResource = outBuf;
        oc2.Transition.Subresource = D3D12_RESOURCE_BARRIER_ALL_SUBRESOURCES;
        oc2.Transition.StateBefore = D3D12_RESOURCE_STATE_COPY_SOURCE;
        oc2.Transition.StateAfter  = D3D12_RESOURCE_STATE_COMMON;
        cl->ResourceBarrier(1, &oc2);
    }
    {
        D3D12_RESOURCE_BARRIER b2{};
        b2.Type = D3D12_RESOURCE_BARRIER_TYPE_TRANSITION;
        b2.Transition.pResource = srcTex;
        b2.Transition.Subresource = D3D12_RESOURCE_BARRIER_ALL_SUBRESOURCES;
        b2.Transition.StateBefore = D3D12_RESOURCE_STATE_NON_PIXEL_SHADER_RESOURCE;
        b2.Transition.StateAfter  = static_cast<D3D12_RESOURCE_STATES>(srcState);
        cl->ResourceBarrier(1, &b2);
    }
    return true;
}

// ★ 2026-12-14（packed wire）：紧凑打包 encode。outBuf 布局（u32 字）：
//   [total][tiles][rsv][rsv][off[T]][len[T]][tile blocks...]
//   · 调用方须给 zero16（16B 全 0 upload buffer）——先清 word0（atomic 计数器）；
//   · 给 hdrRb 时，同一 list 末尾把 16B header 拷过去，host 等 g_copy_done 后读 total；
//   · outBuf 的状态由 wire_state[si] 自己跟踪（0=COMMON/1=COPY_DEST/2=UAV/3=COPY_SOURCE）。
inline bool FrCodecGpu::encode_packed(ID3D12GraphicsCommandList* cl, ID3D12Resource* srcTex,
                                      uint32_t srcState, ID3D12Resource* outBuf,
                                      uint32_t w, uint32_t h, bool isDepth,
                                      ID3D12Resource* zero16, ID3D12Resource* hdrRb) {
    if (!ready || !packed_ready || cl == nullptr || srcTex == nullptr || outBuf == nullptr ||
        zero16 == nullptr) {
        return false;
    }
    fr_detail::dred_marker(cl, isDepth ? 0x1102ull : 0x1101ull);
    const uint32_t rg = ring++;
    const uint32_t slot = rg % kRing;
    const uint32_t si = rg % 16u;
    { const int ds_ = isDepth ? 1 : 0; tl_si[ds_] = static_cast<int>(si);
      tl_tiles[ds_] = static_cast<uint32_t>(tiles(w, h)); }
    if (!fr_detail::ensure_tilelen(*this, si, static_cast<uint32_t>(tiles(w, h)))) { return false; }
    const UINT inc = dev->GetDescriptorHandleIncrementSize(D3D12_DESCRIPTOR_HEAP_TYPE_CBV_SRV_UAV);
    D3D12_CPU_DESCRIPTOR_HANDLE cpu = heap->GetCPUDescriptorHandleForHeapStart();
    cpu.ptr += static_cast<size_t>(slot) * 5u * inc;
    D3D12_GPU_DESCRIPTOR_HANDLE gpu = heap->GetGPUDescriptorHandleForHeapStart();
    gpu.ptr += static_cast<uint64_t>(slot) * 5u * inc;
    {
        D3D12_SHADER_RESOURCE_VIEW_DESC v{};
        const DXGI_FORMAT src_fmt = srcTex->GetDesc().Format;
        v.Format = (src_fmt == DXGI_FORMAT_R32_TYPELESS) ? DXGI_FORMAT_R32_FLOAT
                 : (src_fmt == DXGI_FORMAT_R16G16_TYPELESS) ? DXGI_FORMAT_R16G16_FLOAT
                 : (src_fmt != DXGI_FORMAT_UNKNOWN) ? src_fmt
                 : (isDepth ? DXGI_FORMAT_D32_FLOAT : DXGI_FORMAT_R16G16_FLOAT);
        v.ViewDimension = D3D12_SRV_DIMENSION_TEXTURE2D;
        v.Shader4ComponentMapping = D3D12_DEFAULT_SHADER_4_COMPONENT_MAPPING;
        v.Texture2D.MipLevels = 1;
        dev->CreateShaderResourceView(srcTex, &v, cpu);
    }
    {
        D3D12_CPU_DESCRIPTOR_HANDLE d2 = cpu; d2.ptr += inc;
        D3D12_UNORDERED_ACCESS_VIEW_DESC v{};
        v.Format = DXGI_FORMAT_R32_TYPELESS;
        v.ViewDimension = D3D12_UAV_DIMENSION_BUFFER;
        v.Buffer.Flags = D3D12_BUFFER_UAV_FLAG_RAW;
        v.Buffer.NumElements = static_cast<UINT>(outBuf->GetDesc().Width / 4ull);
        dev->CreateUnorderedAccessView(outBuf, nullptr, &v, d2);
    }
    {
        D3D12_CPU_DESCRIPTOR_HANDLE d3 = cpu; d3.ptr += 2u * inc;
        D3D12_UNORDERED_ACCESS_VIEW_DESC v{};
        v.Format = DXGI_FORMAT_UNKNOWN;
        v.ViewDimension = D3D12_UAV_DIMENSION_BUFFER;
        v.Buffer.NumElements = tilelen_tiles[si];
        v.Buffer.StructureByteStride = 4;
        dev->CreateUnorderedAccessView(tilelen[si].Get(), nullptr, &v, d3);
    }
    D3D12_RESOURCE_STATES srv_state = D3D12_RESOURCE_STATE_NON_PIXEL_SHADER_RESOURCE;
    if ((srcTex->GetDesc().Flags & D3D12_RESOURCE_FLAG_ALLOW_DEPTH_STENCIL) != 0) {
        srv_state = static_cast<D3D12_RESOURCE_STATES>(
            D3D12_RESOURCE_STATE_NON_PIXEL_SHADER_RESOURCE | D3D12_RESOURCE_STATE_DEPTH_READ);
    }
    {
        D3D12_RESOURCE_BARRIER b{};
        b.Type = D3D12_RESOURCE_BARRIER_TYPE_TRANSITION;
        b.Transition.pResource = srcTex;
        b.Transition.Subresource = D3D12_RESOURCE_BARRIER_ALL_SUBRESOURCES;
        b.Transition.StateBefore = static_cast<D3D12_RESOURCE_STATES>(srcState);
        b.Transition.StateAfter = srv_state;
        cl->ResourceBarrier(1, &b);
    }
    static const D3D12_RESOURCE_STATES kWireState[4] = {
        D3D12_RESOURCE_STATE_COMMON, D3D12_RESOURCE_STATE_COPY_DEST,
        D3D12_RESOURCE_STATE_UNORDERED_ACCESS, D3D12_RESOURCE_STATE_COPY_SOURCE };
    {
        D3D12_RESOURCE_BARRIER s{};
        s.Type = D3D12_RESOURCE_BARRIER_TYPE_TRANSITION;
        s.Transition.pResource = outBuf;
        s.Transition.Subresource = D3D12_RESOURCE_BARRIER_ALL_SUBRESOURCES;
        s.Transition.StateBefore = kWireState[wire_state[si] & 3u];
        s.Transition.StateAfter = D3D12_RESOURCE_STATE_COPY_DEST;
        cl->ResourceBarrier(1, &s);
    }
    cl->CopyBufferRegion(outBuf, 0ull, zero16, 0ull, 16ull);
    {
        D3D12_RESOURCE_BARRIER s{};
        s.Type = D3D12_RESOURCE_BARRIER_TYPE_TRANSITION;
        s.Transition.pResource = outBuf;
        s.Transition.Subresource = D3D12_RESOURCE_BARRIER_ALL_SUBRESOURCES;
        s.Transition.StateBefore = D3D12_RESOURCE_STATE_COPY_DEST;
        s.Transition.StateAfter  = D3D12_RESOURCE_STATE_UNORDERED_ACCESS;
        cl->ResourceBarrier(1, &s);
    }
    ID3D12DescriptorHeap* heaps[1] = { heap.Get() };
    cl->SetDescriptorHeaps(1, heaps);
    cl->SetComputeRootSignature(rs_enc.Get());
    cl->SetPipelineState(isDepth ? ((depth_fp16 && depth_fp16_ready && encp_dp_f16 != nullptr)
                                        ? encp_dp_f16.Get() : encp_dp.Get())
                                 : encp_mv.Get());
    const uint32_t cb[6] = { w, h, 1u, tiles_x(w), tiles_y(h), kSlotWords };
    cl->SetComputeRoot32BitConstants(0, 6, cb, 0);
    D3D12_GPU_DESCRIPTOR_HANDLE h1 = gpu, h2 = gpu;
    h1.ptr += inc; h2.ptr += 2u * inc;
    cl->SetComputeRootDescriptorTable(1, gpu);
    cl->SetComputeRootDescriptorTable(2, h1);
    cl->SetComputeRootDescriptorTable(3, h2);
    cl->Dispatch(static_cast<UINT>(tiles(w, h)), 1u, 1u);
    D3D12_RESOURCE_BARRIER ub{};
    ub.Type = D3D12_RESOURCE_BARRIER_TYPE_UAV;
    ub.UAV.pResource = outBuf;
    cl->ResourceBarrier(1, &ub);
    {
        D3D12_RESOURCE_BARRIER oc{};
        oc.Type = D3D12_RESOURCE_BARRIER_TYPE_TRANSITION;
        oc.Transition.pResource = outBuf;
        oc.Transition.Subresource = D3D12_RESOURCE_BARRIER_ALL_SUBRESOURCES;
        oc.Transition.StateBefore = D3D12_RESOURCE_STATE_UNORDERED_ACCESS;
        oc.Transition.StateAfter  = D3D12_RESOURCE_STATE_COPY_SOURCE;
        cl->ResourceBarrier(1, &oc);
        wire_state[si] = 3u;
    }
    if (hdrRb != nullptr) {
        cl->CopyBufferRegion(hdrRb, 0ull, outBuf, 0ull, 16ull);
    }
    return true;
}

// ★ 2026-12-14：真实 coded 字节（1Hz 读回 TileLen，lock_frame 同款）。
//   · 每 ~1s：先把**上一次**拷进 readback 的 TileLen 求和 → tl_last_bytes[stream]；
//   · 再把**最近一次** encode 的 TileLen[si] 拷到 readback（同 list，UAV barrier 后），
//     下一次 tick 再读（此时 GPU 必已完成，不 stall）。
inline void FrCodecGpu::tilelen_tick(ID3D12GraphicsCommandList* cl, int stream) {
    const int ds = (stream >= 0 && stream <= 2) ? stream : 0;
    const uint64_t now = GetTickCount64();
    if (now < tl_next_ms[ds]) { return; }
    tl_next_ms[ds] = now + 1000ull;
    if (tl_pending[ds] && tl_rb[ds] != nullptr && tl_rb_tiles[ds] > 0u) {
        void* p = nullptr;
        const D3D12_RANGE rr{ 0, static_cast<SIZE_T>(tl_rb_tiles[ds]) * 4u };
        if (SUCCEEDED(tl_rb[ds]->Map(0, &rr, &p)) && p != nullptr) {
            const uint32_t* v = static_cast<const uint32_t*>(p);
            uint64_t sum = 0ull;
            for (uint32_t i = 0; i < tl_rb_tiles[ds]; ++i) { sum += v[i]; }
            tl_rb[ds]->Unmap(0, nullptr);
            if (sum > 0ull) { tl_last_bytes[ds] = sum; }
        }
        tl_pending[ds] = false;
    }
    if (cl == nullptr || tl_si[ds] < 0 || tl_tiles[ds] == 0u) { return; }
    const uint32_t tiles_n = tl_tiles[ds];
    if (tl_rb[ds] == nullptr || tl_rb_tiles[ds] < tiles_n) {
        tl_rb[ds].Reset();
        D3D12_HEAP_PROPERTIES hp{}; hp.Type = D3D12_HEAP_TYPE_READBACK;
        D3D12_RESOURCE_DESC rd{};
        rd.Dimension = D3D12_RESOURCE_DIMENSION_BUFFER;
        rd.Width = static_cast<UINT64>(tiles_n) * 4ull;
        rd.Height = 1; rd.DepthOrArraySize = 1; rd.MipLevels = 1;
        rd.Format = DXGI_FORMAT_UNKNOWN; rd.SampleDesc.Count = 1;
        rd.Layout = D3D12_TEXTURE_LAYOUT_ROW_MAJOR;
        if (FAILED(dev->CreateCommittedResource(&hp, D3D12_HEAP_FLAG_NONE, &rd,
                D3D12_RESOURCE_STATE_COPY_DEST, nullptr, IID_PPV_ARGS(&tl_rb[ds])))) {
            tl_rb_tiles[ds] = 0u;
            return;
        }
        tl_rb_tiles[ds] = tiles_n;
    }
    ID3D12Resource* tl = tilelen[tl_si[ds]].Get();
    if (tl == nullptr) { return; }
    D3D12_RESOURCE_BARRIER ub{};
    ub.Type = D3D12_RESOURCE_BARRIER_TYPE_UAV;
    ub.UAV.pResource = tl;
    cl->ResourceBarrier(1, &ub);
    cl->CopyBufferRegion(tl_rb[ds].Get(), 0, tl, 0, static_cast<UINT64>(tiles_n) * 4ull);
    tl_pending[ds] = true;
}

// decode：slot（RAW SRV）→ 本地 typed 纹理（UAV），逐位还原编码前的内容。
inline bool FrCodecGpu::decode(ID3D12GraphicsCommandList* cl, ID3D12Resource* slotBuf,
                               ID3D12Resource* dstTex, uint32_t w, uint32_t h, bool isDepth,
                               bool packed, bool ui, bool colourPacked, bool ui8) {
    if (!ready || (packed && !colourPacked && !packed_ready) ||
        (colourPacked && !colour_packed_ready) ||
        (ui8 ? !ui8_ready : (ui && !colourPacked && !ui_ready)) ||
        cl == nullptr || slotBuf == nullptr || dstTex == nullptr) {
        static int told = 0;
        if (told < 4) {
            ++told;
            std::printf("[fr] decode FAILED: ready=%d cl=%p slot=%p dst=%p\n",
                        ready ? 1 : 0, static_cast<void*>(cl),
                        static_cast<void*>(slotBuf), static_cast<void*>(dstTex));
            if (dstTex != nullptr) {
                const D3D12_RESOURCE_DESC d = dstTex->GetDesc();
                std::printf("[fr]   dst: dim=%d fmt=%u %llux%u\n", static_cast<int>(d.Dimension),
                            static_cast<unsigned>(d.Format),
                            static_cast<unsigned long long>(d.Width),
                            static_cast<unsigned long long>(d.Height));
            }
            if (slotBuf != nullptr) {
                std::printf("[fr]   slot: dim=%d bytes=%llu\n",
                            static_cast<int>(slotBuf->GetDesc().Dimension),
                            static_cast<unsigned long long>(slotBuf->GetDesc().Width));
            }
            std::fflush(stdout);
        }
        return false;
    }
    fr_detail::dred_marker(cl, isDepth ? 0x2002ull : 0x2001ull);   // DRED: decode
    const uint32_t rg   = ring++;
    const uint32_t slot = rg % kRing;
    const UINT inc = dev->GetDescriptorHandleIncrementSize(D3D12_DESCRIPTOR_HEAP_TYPE_CBV_SRV_UAV);
    D3D12_CPU_DESCRIPTOR_HANDLE cpu = heap->GetCPUDescriptorHandleForHeapStart();
    cpu.ptr += static_cast<size_t>(slot) * 5u * inc;
    D3D12_GPU_DESCRIPTOR_HANDLE gpu = heap->GetGPUDescriptorHandleForHeapStart();
    gpu.ptr += static_cast<UINT64>(slot) * 5u * inc;
    {
        D3D12_SHADER_RESOURCE_VIEW_DESC v{};
        v.Format = DXGI_FORMAT_R32_TYPELESS;
        v.ViewDimension = D3D12_SRV_DIMENSION_BUFFER;
        v.Shader4ComponentMapping = D3D12_DEFAULT_SHADER_4_COMPONENT_MAPPING;
        v.Buffer.Flags = D3D12_BUFFER_SRV_FLAG_RAW;
        v.Buffer.NumElements = static_cast<UINT>(slotBuf->GetDesc().Width / 4ull);
        dev->CreateShaderResourceView(slotBuf, &v, cpu);
    }
    {
        D3D12_CPU_DESCRIPTOR_HANDLE d2 = cpu; d2.ptr += inc;
        D3D12_UNORDERED_ACCESS_VIEW_DESC v{};
        // ★★ 2026-12-13（**消费端 device hung 真根因**）：UAV 必须用**目标纹理自己的格式**。
        //   与 encode 的 SRV 同一条规则：D32_FLOAT 资源不能被 view 成 R32_FLOAT。
        //   消费端本地深度常见 D32_FLOAT，写死 R32_FLOAT ⇒ 非法描述符 ⇒ 首次 decode 就挂。
        const DXGI_FORMAT dst_fmt = dstTex->GetDesc().Format;
        v.Format = (dst_fmt == DXGI_FORMAT_R32_TYPELESS) ? DXGI_FORMAT_R32_FLOAT
                 : (dst_fmt == DXGI_FORMAT_R16G16_TYPELESS) ? DXGI_FORMAT_R16G16_FLOAT
                 : (dst_fmt == DXGI_FORMAT_R8G8B8A8_TYPELESS ||
                    dst_fmt == DXGI_FORMAT_R8G8B8A8_UNORM_SRGB) ? DXGI_FORMAT_R8G8B8A8_UNORM
                 : (dst_fmt != DXGI_FORMAT_UNKNOWN) ? dst_fmt
                 : (isDepth ? DXGI_FORMAT_R32_FLOAT : DXGI_FORMAT_R16G16_FLOAT);
        // ★ 2026-12-28（第一条真机就 device removed 0x887A0001）：**UAV 不能建在 sRGB/TYPELESS 格式上**
        //   → 以前把 R8G8B8A8_UNORM_SRGB 原样传进 UAV → 非法描述符 → 整个 device 被拔。
        //   （RGBA8 解码目标请用 R8G8B8A8_UNORM/TYPELESS；sRGB 只用于给库的纹理。）
        if (dst_fmt == DXGI_FORMAT_D32_FLOAT || dst_fmt == DXGI_FORMAT_D24_UNORM_S8_UINT ||
            dst_fmt == DXGI_FORMAT_D16_UNORM) { return false; }   // UAV 不能建在深度格式上
        v.ViewDimension = D3D12_UAV_DIMENSION_TEXTURE2D;
        dev->CreateUnorderedAccessView(dstTex, nullptr, &v, d2);
    }
    ID3D12DescriptorHeap* heaps[1] = { heap.Get() };
    cl->SetDescriptorHeaps(1, heaps);
    cl->SetComputeRootSignature(rs_dec.Get());
    cl->SetPipelineState(ui8 ? dec_ui8.Get()
                        : colourPacked ? decp_colour.Get()
                        : ui ? dec_ui.Get()
                        : packed ? (isDepth ? decp_dp.Get() : decp_mv.Get())
                                 : (isDepth ? dec_dp.Get() : dec_mv.Get()));
    const uint32_t cb[6] = { w, h, 1u, tiles_x(w), tiles_y(h), kSlotWords };
    cl->SetComputeRoot32BitConstants(0, 6, cb, 0);
    D3D12_GPU_DESCRIPTOR_HANDLE h1 = gpu;
    h1.ptr += inc;
    cl->SetComputeRootDescriptorTable(1, gpu);
    cl->SetComputeRootDescriptorTable(2, h1);
    cl->Dispatch(static_cast<UINT>(tiles(w, h)), 1u, 1u);
    D3D12_RESOURCE_BARRIER ub{};
    ub.Type = D3D12_RESOURCE_BARRIER_TYPE_UAV;
    ub.UAV.pResource = dstTex;
    cl->ResourceBarrier(1, &ub);
    return true;
}

}  // namespace mgpu::fg
#endif  // _WIN32
