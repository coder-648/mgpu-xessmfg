// ============================================================================
//  mgpu_xessmfg / transport / xm_tx_encode_win.cpp
//  **编码/拷贝模块**：本地 -> staging -> 槽（codec 编码 + 稀疏/H 车道/patch 提交）。
//  记录阶段（on_record，游戏 open list）和呈现阶段（api_present，独立队列）共用。
// ============================================================================
#ifdef _WIN32
#define NOMINMAX
#include <windows.h>
#include <atomic>
#include <d3d12.h>
#include <d3dcompiler.h>
#include <dxgi.h>
#include <wrl/client.h>
#include <cstdio>
#include <share.h>   // _fsopen/_SH_DENYNO：CSV 采集时也能被别人读
#include <cstring>
#include <cstdlib>
#include <cmath>
#include "mgpu_contract/mgpu_fg_api.h"
#include "mgpu_contract/mgpu_producer_api.h"
#include "mgpu/transport/xm_protocol.h"
#include "mgpu/transport/xm_session.h"
#include "mgpu/transport/xm_layout.h"
#include "mgpu/transport/xm_marker.h"
#include "mgpu/fg/h_geom_hook.h"   // 可选挂钩（每模块一份 inline 变量）
#include "mgpu/runtime/producer_runtime.h"   // ProducerPacer（读 DfSync.pace）
#include "mgpu/runtime/pace_view.h"
#include "mgpu/runtime/frame_times.h"
#include "mgpu/runtime/work_sampler.h"
#include "mgpu/runtime/cap.h"                // publish_cap
#include "mgpu/proto/camera_fill.h"
#include "mgpu/metrics/acc_stats.h"          // acc_p50 / acc_p90
#include "mgpu/metrics/telemetry.h"          // P5：生产者 JSONL（acc/head/tick）
#include "mgpu/core/env_flag.h"              // MGPU_CODEC / MGPU_PACE / MGPU_MARKER 按值解析
#include "mgpu/runtime/credit_gate.h"        // 26_CONSUMER_V2 §26.5：producer credit
#include "mgpu/proto/marker.h"
#include "mgpu/fg/codec_win.h"
#include "mgpu/fg/fr_codec_bridge_win.h"   // fr_codec（MGPU_FR_CODEC）
#include "mgpu/fg/mv_upscale_win.h"   // §27.17 降尺寸传输用的联合重采样（任意 in/out 尺寸）
#include "mgpu/fg/shader_cso.h"   // 构建期 CSO（颜色/UI/marker）
#include "xm_tx_internal.h"       // 传输协议（消费者协商 -> lane/pct/slots）
#include "xm_tx_diag.h"           // 基础设施：日志 + 源纹理诊断
#include "xm_tx_stage.h"          // staging 池（fr/raw 暂存 + 待提交拷贝）
#include "xm_producer_state.h"      // 共享状态模块（设备/槽/队列/会话/指标）
#include "xm_tx_encode.h"
#include "xm_tx_layout.h"
#include "xm_prod_util.h"

using namespace mgpu::fg;
using xm_tx::dbg;
namespace stage = xm_tx::stage;
using namespace xm_p;
using namespace xm_layout;
using namespace xm_util;
using Microsoft::WRL::ComPtr;

namespace xm_enc {

// UI patch 稀疏码流开关（诊断用；默认开：34 MB/帧 -> ~3-5 MB/帧）
bool ui_sparse_on() {
    static const bool v = []() {
        const char* e = std::getenv("MGPU_UI_SPARSE");
        return !(e != nullptr && e[0] == '0');
    }();
    return v;
}

// A（13 §13.8）：在**游戏的 open list** 上记录 patch（synth + 稀疏码流编码）。
// 返回 true = 已写入该槽；present 阶段只需写元数据 + signal。

// P-3 + DMA：本地编码 -> (内联拷贝 或 交给拷贝引擎)。
//   stage_idx/stream: 0=MV 1=depth 2=H；allow_dma=false 时保持内联（标题 list 车道）。
bool encode_staged(ID3D12GraphicsCommandList* cl, int stage_idx, int stream, uint32_t slot,
                   ID3D12Resource* src, D3D12_RESOURCE_STATES src_state, DXGI_FORMAT fmt,
                   ID3D12Resource* dst, uint32_t w, uint32_t h, bool sparse, bool allow_dma,
                   uint32_t src_w = 0, uint32_t src_h = 0) {
    static int told_e = 0;
    if (cl == nullptr || src == nullptr || dst == nullptr || g_dev == nullptr) {
        if (told_e < 3) { ++told_e;
            char b[192];
            std::snprintf(b, sizeof(b),
                "codec encode_staged NULL: cl=%p src=%p dst=%p dev=%p (stream=%d)",
                static_cast<void*>(cl), static_cast<void*>(src), static_cast<void*>(dst),
                static_cast<void*>(g_dev), stream); dbg(b); }
        return false; }
    if (stage_idx < 0 || stage_idx > 2 || stream < 0 || stream > 2) { return false; }
    static mgpu::fg::LosslessCodecGpu codec;
    if (!codec.init(g_dev) || !codec.supports_encode(fmt)) {
        if (told_e < 3) { ++told_e;
            char b[192];
            std::snprintf(b, sizeof(b),
                "codec encode_staged SKIP: init=%d support=%d fmt=%u (stream=%d)",
                codec.init(g_dev) ? 1 : 0, codec.supports_encode(fmt) ? 1 : 0,
                static_cast<unsigned>(fmt), stream); dbg(b); }
        return false; }
    const uint64_t need = dst->GetDesc().Width;
    if (need == 0ull) {
        if (told_e < 3) { ++told_e;
            char b[160];
            std::snprintf(b, sizeof(b),
                "codec encode_staged dst width=0 (stream=%d dim=%d)",
                stream, static_cast<int>(dst->GetDesc().Dimension)); dbg(b); }
        return false; }
    if (!g_stage[stage_idx] || g_stage_bytes[stage_idx] < need) {
        g_stage[stage_idx].Reset();
        D3D12_RESOURCE_DESC bd{};
        bd.Dimension = D3D12_RESOURCE_DIMENSION_BUFFER;
        bd.Width = need; bd.Height = 1; bd.DepthOrArraySize = 1; bd.MipLevels = 1;
        bd.Format = DXGI_FORMAT_UNKNOWN; bd.SampleDesc.Count = 1;
        bd.Layout = D3D12_TEXTURE_LAYOUT_ROW_MAJOR;
        bd.Flags = D3D12_RESOURCE_FLAG_ALLOW_UNORDERED_ACCESS;
        D3D12_HEAP_PROPERTIES hp{}; hp.Type = D3D12_HEAP_TYPE_DEFAULT;
        hp.CreationNodeMask = 1; hp.VisibleNodeMask = 1;
        if (FAILED(g_dev->CreateCommittedResource(&hp, D3D12_HEAP_FLAG_NONE, &bd,
                D3D12_RESOURCE_STATE_COMMON, nullptr, IID_PPV_ARGS(&g_stage[stage_idx])))) {
            g_stage_bytes[stage_idx] = 0ull;
            return false;
        }
        g_stage_bytes[stage_idx] = need;
        g_stage_state[stage_idx] = D3D12_RESOURCE_STATE_COMMON;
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
    const D3D12_RESOURCE_STATES slot_before = g_slot_state[stream][slot];
    bar(src, src_state, D3D12_RESOURCE_STATE_NON_PIXEL_SHADER_RESOURCE);
    bar(g_stage[stage_idx].Get(), g_stage_state[stage_idx], D3D12_RESOURCE_STATE_UNORDERED_ACCESS);
    // ★ 2026-12-12 诊断：容量 vs 需要（cap_tiles 不足 ⇒ 只编码一部分 ⇒ 其余像素保持 0，
    //   现象就是"能解出来但半边/整块是零"）。每个流各印一次。
    {
        static int told_cap = 0;
        if (told_cap < 6) { ++told_cap;
            const uint64_t wt = static_cast<uint64_t>((w + 31u) / 32u) * ((h + 7u) / 8u);
            const uint64_t cap = dst->GetDesc().Width / 1056ull;
            char b[224];
            std::snprintf(b, sizeof(b),
                "stage enc: stream=%d %ux%u dstB=%llu want_tiles=%llu cap_tiles=%llu needB=%llu %s",
                stream, w, h,
                static_cast<unsigned long long>(dst->GetDesc().Width),
                static_cast<unsigned long long>(wt),
                static_cast<unsigned long long>(cap),
                static_cast<unsigned long long>(wt * 1056ull),
                (wt > cap) ? "TRUNCATED" : "ok");
            dbg(b);
        }
    }
    codec.encode(cl, g_dev, src, g_stage[stage_idx].Get(), w, h, fmt, sparse, src_w, src_h);
    {
        D3D12_RESOURCE_BARRIER u{};
        u.Type = D3D12_RESOURCE_BARRIER_TYPE_UAV;
        u.UAV.pResource = g_stage[stage_idx].Get();
        cl->ResourceBarrier(1, &u);
    }
    bar(g_stage[stage_idx].Get(), D3D12_RESOURCE_STATE_UNORDERED_ACCESS,
        D3D12_RESOURCE_STATE_COPY_SOURCE);
    bar(dst, slot_before, D3D12_RESOURCE_STATE_COPY_DEST);
    const bool dma = allow_dma && stage::dma_copy() && g_dma_enabled &&
                     stage::pending_count() < 4u &&
                     cl->GetType() != D3D12_COMMAND_LIST_TYPE_COPY;
    if (dma) {
        // 交给拷贝引擎（3D 引擎不发这次跨卡写；状态已在本 list 上转好）
        (void)stage::add_copy(stream, slot, dst, need, nullptr);
        g_stage_state[stage_idx] = D3D12_RESOURCE_STATE_COPY_SOURCE;
        g_slot_state[stream][slot] = D3D12_RESOURCE_STATE_COPY_DEST;
    } else {
        cl->CopyBufferRegion(dst, 0, g_stage[stage_idx].Get(), 0, need);
        bar(dst, D3D12_RESOURCE_STATE_COPY_DEST, D3D12_RESOURCE_STATE_COMMON);
        bar(g_stage[stage_idx].Get(), D3D12_RESOURCE_STATE_COPY_SOURCE,
            D3D12_RESOURCE_STATE_COMMON);
        g_stage_state[stage_idx] = D3D12_RESOURCE_STATE_COMMON;
        g_slot_state[stream][slot] = D3D12_RESOURCE_STATE_COMMON;
    }
    bar(src, D3D12_RESOURCE_STATE_NON_PIXEL_SHADER_RESOURCE, src_state);
    return true;
}

bool encode_to_slot_staged(ID3D12GraphicsCommandList* cl, int stage_idx, int stream, uint32_t slot,
                           ID3D12Resource* src, D3D12_RESOURCE_STATES src_state, DXGI_FORMAT fmt,
                           ID3D12Resource* dst, uint32_t w, uint32_t h,
                           uint32_t src_w, uint32_t src_h) {
    return encode_staged(cl, stage_idx, stream, slot, src, src_state, fmt, dst, w, h, false, true,
                         src_w, src_h);
}

// ---- H 车道：降采样+PQ 的内核与目标 ----------------------------------------

bool ensure_h_objects(uint32_t w, uint32_t h) {
    if (g_dev == nullptr || w < 16u || h < 16u) { return false; }
    if (g_ui_local && g_h_pso) {
        const D3D12_RESOURCE_DESC d = g_ui_local->GetDesc();
        if (static_cast<uint32_t>(d.Width) == w && d.Height == h) { return true; }
    }
    g_ui_local.Reset();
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
    if (FAILED(g_dev->CreateCommittedResource(&hp, D3D12_HEAP_FLAG_NONE, &rd,
            D3D12_RESOURCE_STATE_COMMON, nullptr, IID_PPV_ARGS(&g_ui_local)))) {
        dbg("h: target alloc FAILED");
        return false;
    }
    if (!g_h_rs) {
        D3D12_DESCRIPTOR_RANGE rr[2]{};
        rr[0].RangeType = D3D12_DESCRIPTOR_RANGE_TYPE_SRV; rr[0].NumDescriptors = 1;
        rr[0].BaseShaderRegister = 0;
        rr[1].RangeType = D3D12_DESCRIPTOR_RANGE_TYPE_UAV; rr[1].NumDescriptors = 1;
        rr[1].BaseShaderRegister = 0;
        D3D12_ROOT_PARAMETER pr[3]{};
        pr[0].ParameterType = D3D12_ROOT_PARAMETER_TYPE_32BIT_CONSTANTS;
        pr[0].Constants.Num32BitValues = 4; pr[0].Constants.ShaderRegister = 0;
        pr[1].ParameterType = D3D12_ROOT_PARAMETER_TYPE_DESCRIPTOR_TABLE;
        pr[1].DescriptorTable.NumDescriptorRanges = 1; pr[1].DescriptorTable.pDescriptorRanges = &rr[0];
        pr[2].ParameterType = D3D12_ROOT_PARAMETER_TYPE_DESCRIPTOR_TABLE;
        pr[2].DescriptorTable.NumDescriptorRanges = 1; pr[2].DescriptorTable.pDescriptorRanges = &rr[1];
        D3D12_ROOT_SIGNATURE_DESC rsd{}; rsd.NumParameters = 3; rsd.pParameters = pr;
        ComPtr<ID3DBlob> sig, err;
        if (FAILED(D3D12SerializeRootSignature(&rsd, D3D_ROOT_SIGNATURE_VERSION_1, &sig, &err))) {
            return false;
        }
        if (FAILED(g_dev->CreateRootSignature(0, sig->GetBufferPointer(), sig->GetBufferSize(),
                                              IID_PPV_ARGS(&g_h_rs)))) {
            return false;
        }
        D3D12_DESCRIPTOR_HEAP_DESC hd{};
        hd.Type = D3D12_DESCRIPTOR_HEAP_TYPE_CBV_SRV_UAV;
        hd.NumDescriptors = 2; hd.Flags = D3D12_DESCRIPTOR_HEAP_FLAG_SHADER_VISIBLE;
        if (FAILED(g_dev->CreateDescriptorHeap(&hd, IID_PPV_ARGS(&g_h_heap)))) { return false; }
    }
    if (!g_h_pso) {
        void* raw = nullptr; const char* how = nullptr;
        if (!mgpu::fg::pso_from_cso_or_dev(g_dev, g_h_rs.Get(), "hudless_down",
                                           "shaders/hudless_down.hlsl", "main", &raw, &how)) {
            dbg("h: pso unavailable (cso missing)");
            return false;
        }
        g_h_pso.Attach(static_cast<ID3D12PipelineState*>(raw));
        char b[96]; std::snprintf(b, sizeof(b), "h: pso=%s", (how != nullptr) ? how : "?");
        dbg(b);
    }
    return true;
}

bool record_h_down(ID3D12GraphicsCommandList* cl, ID3D12Resource* src,
                   D3D12_RESOURCE_STATES src_state, uint32_t w, uint32_t h) {
    if (cl == nullptr || src == nullptr || g_ui_local == nullptr) { return false; }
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
    const auto inc = g_dev->GetDescriptorHandleIncrementSize(D3D12_DESCRIPTOR_HEAP_TYPE_CBV_SRV_UAV);
    D3D12_CPU_DESCRIPTOR_HANDLE cpu = g_h_heap->GetCPUDescriptorHandleForHeapStart();
    const D3D12_RESOURCE_DESC sd = src->GetDesc();
    const bool fp16 = (sd.Format == DXGI_FORMAT_R16G16B16A16_FLOAT ||
                       sd.Format == DXGI_FORMAT_R16G16B16A16_TYPELESS);
    D3D12_SHADER_RESOURCE_VIEW_DESC sv{};
    sv.Format = fp16 ? DXGI_FORMAT_R16G16B16A16_FLOAT : DXGI_FORMAT_R10G10B10A2_UNORM;
    sv.ViewDimension = D3D12_SRV_DIMENSION_TEXTURE2D;
    sv.Shader4ComponentMapping = D3D12_DEFAULT_SHADER_4_COMPONENT_MAPPING;
    sv.Texture2D.MipLevels = 1;
    g_dev->CreateShaderResourceView(src, &sv, cpu);
    D3D12_CPU_DESCRIPTOR_HANDLE c2 = cpu; c2.ptr += inc;
    D3D12_UNORDERED_ACCESS_VIEW_DESC uv{};
    uv.Format = DXGI_FORMAT_R10G10B10A2_UNORM;
    uv.ViewDimension = D3D12_UAV_DIMENSION_TEXTURE2D;
    g_dev->CreateUnorderedAccessView(g_ui_local.Get(), nullptr, &uv, c2);
    bar(src, src_state, D3D12_RESOURCE_STATE_NON_PIXEL_SHADER_RESOURCE);
    bar(g_ui_local.Get(), D3D12_RESOURCE_STATE_COMMON, D3D12_RESOURCE_STATE_UNORDERED_ACCESS);
    ID3D12DescriptorHeap* heaps[1] = { g_h_heap.Get() };
    cl->SetDescriptorHeaps(1, heaps);
    cl->SetComputeRootSignature(g_h_rs.Get());
    cl->SetPipelineState(g_h_pso.Get());
    const uint32_t cb[4] = { g_h_div, fp16 ? 0u : 1u, w, h };
    cl->SetComputeRoot32BitConstants(0, 4, cb, 0);
    cl->SetComputeRootDescriptorTable(1, g_h_heap->GetGPUDescriptorHandleForHeapStart());
    D3D12_GPU_DESCRIPTOR_HANDLE gu = g_h_heap->GetGPUDescriptorHandleForHeapStart();
    gu.ptr += inc;
    cl->SetComputeRootDescriptorTable(2, gu);
    cl->Dispatch((w + 7u) / 8u, (h + 7u) / 8u, 1);
    {
        D3D12_RESOURCE_BARRIER u{};
        u.Type = D3D12_RESOURCE_BARRIER_TYPE_UAV;
        u.UAV.pResource = g_ui_local.Get();
        cl->ResourceBarrier(1, &u);
    }
    bar(g_ui_local.Get(), D3D12_RESOURCE_STATE_UNORDERED_ACCESS, D3D12_RESOURCE_STATE_COMMON);
    bar(src, D3D12_RESOURCE_STATE_NON_PIXEL_SHADER_RESOURCE, src_state);
    return true;
}

// H 走 raw 纹理槽时的落地：g_ui_local -> 槽（一次 CopyTextureRegion，不走码流）
bool copy_h_to_slot(ID3D12GraphicsCommandList* cl, ID3D12Resource* dst, uint32_t uslot,
                    uint32_t w, uint32_t h) {
    if (cl == nullptr || dst == nullptr || g_ui_local == nullptr) { return false; }
    if (dst->GetDesc().Dimension != D3D12_RESOURCE_DIMENSION_TEXTURE2D) { return false; }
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
    const D3D12_RESOURCE_STATES before = g_slot_state[2][uslot];
    bar(g_ui_local.Get(), D3D12_RESOURCE_STATE_COMMON, D3D12_RESOURCE_STATE_COPY_SOURCE);
    bar(dst, before, D3D12_RESOURCE_STATE_COPY_DEST);
    D3D12_TEXTURE_COPY_LOCATION sc{};
    sc.pResource = g_ui_local.Get();
    sc.Type = D3D12_TEXTURE_COPY_TYPE_SUBRESOURCE_INDEX;
    sc.SubresourceIndex = 0;
    D3D12_TEXTURE_COPY_LOCATION dc{};
    dc.pResource = dst;
    dc.Type = D3D12_TEXTURE_COPY_TYPE_SUBRESOURCE_INDEX;
    dc.SubresourceIndex = 0;
    const D3D12_BOX box{ 0, 0, 0, w, h, 1 };
    cl->CopyTextureRegion(&dc, 0, 0, 0, &sc, &box);
    bar(dst, D3D12_RESOURCE_STATE_COPY_DEST, D3D12_RESOURCE_STATE_COMMON);
    bar(g_ui_local.Get(), D3D12_RESOURCE_STATE_COPY_SOURCE, D3D12_RESOURCE_STATE_COMMON);
    g_slot_state[2][uslot] = D3D12_RESOURCE_STATE_COMMON;
    return true;
}

// ★ 45 §2（P2）：H 已经是目标几何时的落地 —— **任意源**纹理 -> 槽（一次 CopyTextureRegion）。
//   与 copy_h_to_slot 的唯一区别是源可以不是 g_ui_local（快照直出 H 几何时就是它）。
bool copy_src_to_slot(ID3D12GraphicsCommandList* cl, ID3D12Resource* src,
                      D3D12_RESOURCE_STATES src_state, ID3D12Resource* dst, uint32_t uslot,
                      uint32_t w, uint32_t h) {
    if (cl == nullptr || src == nullptr || dst == nullptr) { return false; }
    if (dst->GetDesc().Dimension != D3D12_RESOURCE_DIMENSION_TEXTURE2D) { return false; }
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
    const D3D12_RESOURCE_STATES before = g_slot_state[2][uslot];
    bar(src, src_state, D3D12_RESOURCE_STATE_COPY_SOURCE);
    bar(dst, before, D3D12_RESOURCE_STATE_COPY_DEST);
    D3D12_TEXTURE_COPY_LOCATION sc{};
    sc.pResource = src;
    sc.Type = D3D12_TEXTURE_COPY_TYPE_SUBRESOURCE_INDEX;
    sc.SubresourceIndex = 0;
    D3D12_TEXTURE_COPY_LOCATION dc{};
    dc.pResource = dst;
    dc.Type = D3D12_TEXTURE_COPY_TYPE_SUBRESOURCE_INDEX;
    dc.SubresourceIndex = 0;
    const D3D12_BOX box{ 0, 0, 0, w, h, 1 };
    cl->CopyTextureRegion(&dc, 0, 0, 0, &sc, &box);
    bar(dst, D3D12_RESOURCE_STATE_COPY_DEST, D3D12_RESOURCE_STATE_COMMON);
    bar(src, D3D12_RESOURCE_STATE_COPY_SOURCE, src_state);
    g_slot_state[2][uslot] = D3D12_RESOURCE_STATE_COMMON;
    return true;
}

// patch/H 的入口：走 stage 2（沿用 P-3 + DMA 的实现）
bool encode_patch_into_slot(ID3D12GraphicsCommandList* cl, ID3D12Resource* dst, uint32_t slot,
                            uint32_t w, uint32_t h, bool allow_dma) {
    if (g_ui_local == nullptr) { return false; }
    return encode_staged(cl, 2, 2, slot, g_ui_local.Get(), D3D12_RESOURCE_STATE_COMMON,
                         DXGI_FORMAT_R10G10B10A2_UNORM, dst, w, h, ui_sparse_on(), allow_dma);
}

}  // namespace xm_enc
#endif  // _WIN32
