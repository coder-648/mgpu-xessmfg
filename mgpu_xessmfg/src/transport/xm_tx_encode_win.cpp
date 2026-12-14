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

// plugin patch 的入口：走 stage 2（沿用 P-3 + DMA 的实现）
bool encode_patch_into_slot(ID3D12GraphicsCommandList* cl, ID3D12Resource* dst, uint32_t slot,
                            uint32_t w, uint32_t h, bool allow_dma) {
    if (g_ui_local == nullptr) { return false; }
    return encode_staged(cl, 2, 2, slot, g_ui_local.Get(), D3D12_RESOURCE_STATE_COMMON,
                         DXGI_FORMAT_R10G10B10A2_UNORM, dst, w, h, ui_sparse_on(), allow_dma);
}

}  // namespace xm_enc
#endif  // _WIN32
