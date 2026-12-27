// ============================================================================
//  mgpu_xessmfg / transport / xm_tx_layout_win.cpp
//  布局/引擎资源模块实现（接口见 xm_tx_layout.h）。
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
#include "xm_tx_layout.h"
#include "xm_present_streams.h"   // ★ 2026-12-24：重布局前 drain async DMA worker

using namespace mgpu::fg;
using xm_tx::dbg;
namespace stage = xm_tx::stage;
using namespace xm_p;
using Microsoft::WRL::ComPtr;

namespace xm_layout {

// ★ 2026-12-23：producer 三条 DIRECT 编码队列的 GPU 优先级（默认 HIGH）。
//   k=3（40fps）GPU 99% 满载时观测到 enc wall 尖峰达 107~112ms（GPU 调度把我们的 3 条
//   计算队列压到游戏长帧之后），同时 pub_age 尖峰 + 消费端 prefetch miss 30%。
//   HIGH 让 WDDM 更早把我们的小 dispatch 插进 GPU 时间线；MGPU_TX_Q_PRIO=0 回退 NORMAL 做 A/B。
//   ★ 2026-12-24：COPY/DMA 队列（g_dma_q + present_streams 的 DmaWorker::q_copy）也改用本函数，
//     这样 prio0 才是"渲染卡上全部自有队列 NORMAL"的干净 A/B（此前 COPY 固定 HIGH）。
D3D12_COMMAND_QUEUE_PRIORITY tx_q_priority() {
    static const bool hi = [] {
        const char* e = std::getenv("MGPU_TX_Q_PRIO");
        return !(e != nullptr && e[0] == '0');
    }();
    return hi ? D3D12_COMMAND_QUEUE_PRIORITY_HIGH : D3D12_COMMAND_QUEUE_PRIORITY_NORMAL;
}

bool ensure_queues() {
    if (g_copyq) { return true; }
    D3D12_COMMAND_QUEUE_DESC qd{}; qd.Type = D3D12_COMMAND_LIST_TYPE_DIRECT;
    qd.Priority = tx_q_priority();
    if (FAILED(g_dev->CreateCommandQueue(&qd, IID_PPV_ARGS(&g_copyq)))) { return false; }
    // ★ DMA（COPY）队列 —— 传输离开 3D 引擎（lock_frame 同形）
    {
        D3D12_COMMAND_QUEUE_DESC dq{};
        dq.Type = D3D12_COMMAND_LIST_TYPE_COPY;
        dq.Priority = tx_q_priority();
        HRESULT hr = g_dev->CreateCommandQueue(&dq, IID_PPV_ARGS(&g_dma_q));
        if (SUCCEEDED(hr)) {
            // ★ P1：COPY 队列也按环槽建 N 套（每槽 Reset 前只等本槽上次提交）
            for (uint32_t i = 0; i < kCopyRing && SUCCEEDED(hr); ++i) {
                hr = g_dev->CreateCommandAllocator(D3D12_COMMAND_LIST_TYPE_COPY,
                                                   IID_PPV_ARGS(&g_dma_alloc[i]));
                if (SUCCEEDED(hr)) {
                    hr = g_dev->CreateCommandList(0, D3D12_COMMAND_LIST_TYPE_COPY,
                                                  g_dma_alloc[i].Get(), nullptr,
                                                  IID_PPV_ARGS(&g_dma_list[i]));
                }
                if (SUCCEEDED(hr)) {
                    (void)g_dma_list[i]->SetName(L"[fr] slotcopy list");   // ★ breadcrumbs 可见
                    (void)g_dma_list[i]->Close();
                }
            }
        }
        if (SUCCEEDED(hr)) { hr = g_dev->CreateFence(0, D3D12_FENCE_FLAG_NONE,
                                                     IID_PPV_ARGS(&g_frame_fence)); }
        if (SUCCEEDED(hr)) { hr = g_dev->CreateFence(0, D3D12_FENCE_FLAG_NONE,
                                                     IID_PPV_ARGS(&g_dma_done)); }
        if (SUCCEEDED(hr)) {
            g_dma_enabled = true;
            dbg("producer: DMA (COPY) queue ready - transfers leave the 3D engine");
        } else {
            dbg("producer: DMA queue FAILED -> copies stay on the game's queue");
            g_dma_q.Reset();
            for (uint32_t i = 0; i < kCopyRing; ++i) { g_dma_alloc[i].Reset(); g_dma_list[i].Reset(); }
            g_frame_fence.Reset(); g_dma_done.Reset();
            g_dma_enabled = false;
        }
    }
    // ★ P1：DIRECT 环槽
    for (uint32_t i = 0; i < kCopyRing; ++i) {
        if (FAILED(g_dev->CreateCommandAllocator(qd.Type, IID_PPV_ARGS(&g_alloc[i])))) { return false; }
        if (FAILED(g_dev->CreateCommandList(0, qd.Type, g_alloc[i].Get(), nullptr,
                                            IID_PPV_ARGS(&g_list[i])))) { return false; }
        g_list[i]->Close();
    }
    if (g_frame_fence == nullptr) {
        if (FAILED(g_dev->CreateFence(0, D3D12_FENCE_FLAG_NONE, IID_PPV_ARGS(&g_frame_fence)))) { return false; }
    }
    if (FAILED(g_dev->CreateFence(0, D3D12_FENCE_FLAG_NONE, IID_PPV_ARGS(&g_copy_done)))) { return false; }
    // ★ 2026-12-22（stream 并行拆分）：DP / color 独立 DIRECT 队列 + 各自 per-slot 环 + fence。
    //   （失败则保持 nullptr，submit_streams 自动回退统一单列表路径。）
    {
        D3D12_COMMAND_QUEUE_DESC qd2{}; qd2.Type = D3D12_COMMAND_LIST_TYPE_DIRECT;
        qd2.Priority = tx_q_priority();
        bool ok = SUCCEEDED(g_dev->CreateCommandQueue(&qd2, IID_PPV_ARGS(&g_dp_q))) &&
                  SUCCEEDED(g_dev->CreateCommandQueue(&qd2, IID_PPV_ARGS(&g_col_q))) &&
                  SUCCEEDED(g_dev->CreateFence(0, D3D12_FENCE_FLAG_NONE, IID_PPV_ARGS(&g_dp_done))) &&
                  SUCCEEDED(g_dev->CreateFence(0, D3D12_FENCE_FLAG_NONE, IID_PPV_ARGS(&g_col_done)));
        for (uint32_t i = 0; i < kCopyRing && ok; ++i) {
            ok = SUCCEEDED(g_dev->CreateCommandAllocator(qd2.Type, IID_PPV_ARGS(&g_dp_alloc[i]))) &&
                 SUCCEEDED(g_dev->CreateCommandList(0, qd2.Type, g_dp_alloc[i].Get(), nullptr,
                                                    IID_PPV_ARGS(&g_dp_list[i]))) &&
                 SUCCEEDED(g_dev->CreateCommandAllocator(qd2.Type, IID_PPV_ARGS(&g_col_alloc[i]))) &&
                 SUCCEEDED(g_dev->CreateCommandList(0, qd2.Type, g_col_alloc[i].Get(), nullptr,
                                                    IID_PPV_ARGS(&g_col_list[i])));
            if (ok) { (void)g_dp_list[i]->Close(); (void)g_col_list[i]->Close(); }
        }
        if (ok) {
            {
                char pb[96];
                std::snprintf(pb, sizeof(pb),
                              "producer: split stream queues ready (MV=g_copyq, DP=dp_q, colour=col_q) prio=%d",
                              static_cast<int>(tx_q_priority()));
                dbg(pb);
            }
        } else {
            dbg("producer: split stream queues FAILED -> unified single-list fallback");
            g_dp_q.Reset(); g_col_q.Reset(); g_dp_done.Reset(); g_col_done.Reset();
            for (uint32_t i = 0; i < kCopyRing; ++i) {
                g_dp_alloc[i].Reset(); g_dp_list[i].Reset();
                g_col_alloc[i].Reset(); g_col_list[i].Reset();
            }
        }
    }
    return true;
}

static int fmt_family(DXGI_FORMAT f) {
    switch (f) {
    case DXGI_FORMAT_R32_TYPELESS:
    case DXGI_FORMAT_R32_FLOAT:
    case DXGI_FORMAT_D32_FLOAT: return 32;
    default: return static_cast<int>(f);
    }
}
bool copy_formats_ok(DXGI_FORMAT a, DXGI_FORMAT b) { return fmt_family(a) == fmt_family(b); }

bool ensure_synth() {
    if (g_spso) { return true; }
    // 本地 UAV 目标（跨卡槽不能带 UAV；synth 先写这里，再拷进槽）。
    if (!g_ui_local) {
        D3D12_RESOURCE_DESC rd{};
        rd.Dimension = D3D12_RESOURCE_DIMENSION_TEXTURE2D;
        rd.Width = g_ui_w; rd.Height = g_ui_h;
        rd.DepthOrArraySize = 1; rd.MipLevels = 1;
        rd.Format = DXGI_FORMAT_R10G10B10A2_UNORM;
        rd.SampleDesc.Count = 1;
        rd.Layout = D3D12_TEXTURE_LAYOUT_UNKNOWN;
        rd.Flags = D3D12_RESOURCE_FLAG_ALLOW_UNORDERED_ACCESS;
        D3D12_HEAP_PROPERTIES hp{}; hp.Type = D3D12_HEAP_TYPE_DEFAULT;
        hp.CreationNodeMask = 1; hp.VisibleNodeMask = 1;
        if (FAILED(g_dev->CreateCommittedResource(&hp, D3D12_HEAP_FLAG_NONE, &rd,
                D3D12_RESOURCE_STATE_COMMON, nullptr, IID_PPV_ARGS(&g_ui_local)))) {
            dbg("synth: local ui alloc fail"); return false;
        }
    }
    // 描述符表必须同时覆盖 SRV(t0,t1) **和 UAV(u0)**：
    // 以前只声明了 SRV 范围，shader 里的 `RWTexture2D Patch : register(u0)` 没有绑定
    // → CreateComputePipelineState 被驱动拒绝 → 整个 patch 从来没能跑起来（2026-12-11）。
    D3D12_DESCRIPTOR_RANGE range[2]{};
    range[0].RangeType = D3D12_DESCRIPTOR_RANGE_TYPE_SRV;
    range[0].NumDescriptors = 2; range[0].BaseShaderRegister = 0;
    range[1].RangeType = D3D12_DESCRIPTOR_RANGE_TYPE_UAV;
    range[1].NumDescriptors = 1; range[1].BaseShaderRegister = 0;
    range[1].OffsetInDescriptorsFromTableStart = 2;
    D3D12_ROOT_PARAMETER params[2]{};
    params[0].ParameterType = D3D12_ROOT_PARAMETER_TYPE_32BIT_CONSTANTS;
    params[0].Constants.Num32BitValues = 3; params[0].Constants.ShaderRegister = 0;
    params[1].ParameterType = D3D12_ROOT_PARAMETER_TYPE_DESCRIPTOR_TABLE;
    params[1].DescriptorTable.NumDescriptorRanges = 2;
    params[1].DescriptorTable.pDescriptorRanges = range;
    D3D12_ROOT_SIGNATURE_DESC rsd{}; rsd.NumParameters = 2; rsd.pParameters = params;
    ComPtr<ID3DBlob> sig, err;
    if (FAILED(D3D12SerializeRootSignature(&rsd, D3D_ROOT_SIGNATURE_VERSION_1, &sig, &err))) { return false; }
    if (FAILED(g_dev->CreateRootSignature(0, sig->GetBufferPointer(), sig->GetBufferSize(),
                                          IID_PPV_ARGS(&g_srs)))) { return false; }
    D3D12_DESCRIPTOR_HEAP_DESC hd{};
    hd.Type = D3D12_DESCRIPTOR_HEAP_TYPE_CBV_SRV_UAV;
    hd.NumDescriptors = 3; hd.Flags = D3D12_DESCRIPTOR_HEAP_FLAG_SHADER_VISIBLE;
    if (FAILED(g_dev->CreateDescriptorHeap(&hd, IID_PPV_ARGS(&g_sheap)))) { return false; }
    // P2-3：构建期 CSO（shaders/ui_synth.cso）；发布不 D3DCompile。
    void* raw = nullptr;
    const char* how = nullptr;
    if (!mgpu::fg::pso_from_cso_or_dev(g_dev, g_srs.Get(), "ui_synth",
                                       "shaders/ui_synth.hlsl", "main", &raw, &how)) {
        dbg("synth: pso unavailable (cso missing / dev compile off)");
        return false;
    }
    g_spso.Attach(static_cast<ID3D12PipelineState*>(raw));
    char b[96]; std::snprintf(b, sizeof(b), "synth: pso=%s", (how != nullptr) ? how : "?");
    dbg(b);
    return true;
}

bool synth_patch(ID3D12GraphicsCommandList* cl, ID3D12Resource* P, ID3D12Resource* Hs,
                 ID3D12Resource* out, uint32_t w, uint32_t h) {
    // ★ 2026-12-11：目标（g_ui_local）由 ensure_synth() **自己创建**，不能拿调用方
    //   传进来的空指针当门（否则 ensure_synth 永远不执行 → "patch target unavailable"）。
    (void)out;
    if (cl == nullptr || P == nullptr || Hs == nullptr) { return false; }
    // patch 几何变了就重建目标（分辨率/输出尺寸切换）
    if (g_ui_w != w || g_ui_h != h) {
        g_ui_local.Reset();
        g_spso.Reset();
        g_srs.Reset();
        g_sheap.Reset();
        g_ui_w = w;
        g_ui_h = h;
    }
    if (!ensure_synth()) { return false; }
    if (!g_ui_local) { return false; }
    out = g_ui_local.Get();
    const auto inc = g_dev->GetDescriptorHandleIncrementSize(D3D12_DESCRIPTOR_HEAP_TYPE_CBV_SRV_UAV);
    D3D12_CPU_DESCRIPTOR_HANDLE cpu = g_sheap->GetCPUDescriptorHandleForHeapStart();
    D3D12_SHADER_RESOURCE_VIEW_DESC sv{};
    sv.ViewDimension = D3D12_SRV_DIMENSION_TEXTURE2D;
    sv.Shader4ComponentMapping = D3D12_DEFAULT_SHADER_4_COMPONENT_MAPPING;
    sv.Texture2D.MipLevels = 1;
    sv.Format = DXGI_FORMAT_UNKNOWN;   // 用资源自身格式（P 可能是 R10 或 RGBA8）
    g_dev->CreateShaderResourceView(P, &sv, cpu);
    D3D12_CPU_DESCRIPTOR_HANDLE c2 = cpu; c2.ptr += inc;
    g_dev->CreateShaderResourceView(Hs, &sv, c2);
    D3D12_UNORDERED_ACCESS_VIEW_DESC uv{};
    uv.Format = DXGI_FORMAT_R10G10B10A2_UNORM;
    uv.ViewDimension = D3D12_UAV_DIMENSION_TEXTURE2D;
    D3D12_CPU_DESCRIPTOR_HANDLE c3 = c2; c3.ptr += inc;
    g_dev->CreateUnorderedAccessView(out, nullptr, &uv, c3);
    ID3D12DescriptorHeap* heaps[1] = { g_sheap.Get() };
    cl->SetDescriptorHeaps(1, heaps);
    cl->SetComputeRootSignature(g_srs.Get());
    cl->SetPipelineState(g_spso.Get());
    const uint32_t params[3] = { w, h, 0u };   // 阈值 0 -> 任何差异都算支撑（保守）
    cl->SetComputeRoot32BitConstants(0, 3, params, 0);
    cl->SetComputeRootDescriptorTable(1, g_sheap->GetGPUDescriptorHandleForHeapStart());
    cl->Dispatch((w + 7u) / 8u, (h + 7u) / 8u, 1);
    D3D12_RESOURCE_BARRIER u{};
    u.Type = D3D12_RESOURCE_BARRIER_TYPE_UAV;
    u.UAV.pResource = out;
    cl->ResourceBarrier(1, &u);
    // 统一把目标交回 COMMON：调用方（present 车道 / 标题 list 车道）都用 COMMON 作前后态
    {
        D3D12_RESOURCE_BARRIER t{};
        t.Type = D3D12_RESOURCE_BARRIER_TYPE_TRANSITION;
        t.Transition.pResource = out;
        t.Transition.Subresource = D3D12_RESOURCE_BARRIER_ALL_SUBRESOURCES;
        t.Transition.StateBefore = D3D12_RESOURCE_STATE_UNORDERED_ACCESS;
        t.Transition.StateAfter  = D3D12_RESOURCE_STATE_COMMON;
        cl->ResourceBarrier(1, &t);
    }
    return true;
}



// 需求 2（13 §13.8）：canonical 做不到就**直接告知**。
//   · 写进控制块（消费端 `check_canonical()` 读到就打印原因并停在 1X）；
//   · 生产者日志一条 UNSUPPORTED；
//   · 调用方 `return false` ⇒ 槽状态 -1（不再重试），**不退回纹理槽/升降采样**。
void declare_unsupported(uint32_t reason) {
    ++g_m.fail_unsupported;      // ★ 46
    if (g_c != nullptr) {
        g_c->codec_required     = 1u;
        g_c->unsupported        = 1u;
        g_c->unsupported_reason = reason;
    }
    if (!g_unsupported_logged) {
        g_unsupported_logged = true;
        char b[256];
        std::snprintf(b, sizeof(b),
                      "UNSUPPORTED: %s - canonical transport (100%% + lossless codec + "
                      "full metadata + ui patch) is not available; NOT falling back to "
                      "texture/resample copies (13 §13.8)",
                      mgpu::fg::xm::unsupported_text(reason));
        dbg(b);
    }
}

// anchor：固定名的小映射，指向当前数据映射（generation 最后写）。
// 失败路径也要发布，消费端才能读到 `unsupported/unsupported_reason`。
void publish_anchor(const char* data_name, uint32_t w, uint32_t h, uint32_t slots) {
    if (g_anchor_map == nullptr) {
        g_anchor_map = CreateFileMappingA(INVALID_HANDLE_VALUE, nullptr, PAGE_READWRITE, 0,
                                          sizeof(xm::XmAnchor), xm::kAnchorName);
        if (g_anchor_map != nullptr) {
            g_anchor = static_cast<xm::XmAnchor*>(
                MapViewOfFile(g_anchor_map, FILE_MAP_ALL_ACCESS, 0, 0, sizeof(xm::XmAnchor)));
        }
    }
    if (g_anchor == nullptr) { return; }
    g_anchor->magic   = xm::kMagic;
    g_anchor->version = xm::kVersion;
    std::snprintf(g_anchor->data_name, sizeof(g_anchor->data_name), "%s",
                  (data_name != nullptr) ? data_name : "");
    g_anchor->width  = w;
    g_anchor->height = h;
    g_anchor->slots  = slots;
    MemoryBarrier();
    g_anchor->generation = g_gen;   // release-ish：最后写
}

// ★ 2026-12-23（切 DLSS 档位崩溃修复）：拆旧槽/映射前的静默门。
//   re-layout 由 on_record（render 线程）触发、在独立 init 线程执行；若不排在飞
//   请求退出，init 线程会 Unmap g_c / Reset g_slot[] 的同时 present 线程仍在
//   submit_streams / publish_frame / colour-only present 钩子里解引用它们
//   ⇒ use-after-free（游戏进程崩溃/device removed）。这里等：
//     1) g_tx_inflight == 0（所有 record/present/钩子都退出）；
//     2) 三条提交队列（MV/DP/colour）+ DMA 队列的最近 fence 完成（旧槽 GPU 写落地）。
static bool wait_layout_quiet(uint32_t timeout_ms) {
    const uint64_t t0 = static_cast<uint64_t>(GetTickCount64());
    while (InterlockedCompareExchange(&g_tx_inflight, 0, 0) != 0) {
        if (static_cast<uint64_t>(GetTickCount64()) - t0 >= timeout_ms) {
            dbg("slots: re-layout wait inflight TIMEOUT -> proceed");
            break;
        }
        Sleep(1);
    }
    auto wait_fence = [&](ID3D12Fence* f, uint64_t v, const char* who) {
        if (f == nullptr || v == 0ull || f->GetCompletedValue() >= v) { return; }
        HANDLE ev = CreateEventW(nullptr, FALSE, FALSE, nullptr);
        if (ev == nullptr) { return; }
        const uint64_t rem = (static_cast<uint64_t>(GetTickCount64()) - t0 < timeout_ms)
                                 ? (timeout_ms - (static_cast<uint64_t>(GetTickCount64()) - t0))
                                 : 0ull;
        (void)f->SetEventOnCompletion(v, ev);
        if (WaitForSingleObject(ev, static_cast<DWORD>(rem)) != WAIT_OBJECT_0) {
            char b[128];
            std::snprintf(b, sizeof(b), "slots: re-layout wait %s fence TIMEOUT", who);
            dbg(b);
        }
        CloseHandle(ev);
    };
    wait_fence(g_copy_done.Get(), g_copy_done_val, "mv");
    wait_fence(g_dp_done.Get(),   g_dp_done_val,   "dp");
    wait_fence(g_col_done.Get(),  g_col_done_val,  "col");
    wait_fence(g_dma_done.Get(),  g_dma_done_value, "dma");
    // ★ 2026-12-27（切 DLSS 档位 GPU 崩溃修复）：colour-only/marker 环 (g_pmr) 在游戏队列上
    //   直接写共享颜色槽；旧代码没等它就释放旧槽/映射 → GPU 访问已释放资源（DRED page fault /
    //   device hung 0x887A0006）。等该 fence 完成后再拆旧槽。
    mgpu::fg::xm::tx::wait_present_marker(timeout_ms);
    return true;
}

bool ensure_slots_impl(uint32_t w, uint32_t h, DXGI_FORMAT mvf, DXGI_FORMAT df,
                       uint32_t patch_w, uint32_t patch_h) {
    if (w == 0 || h == 0 || g_dev == nullptr) { return false; }
    // ★ 2026-12-24：拆旧槽前先等在飞 async DMA worker 完成（避免引用已释放槽资源/共享句柄）
    xm_streams::async_dma_drain();
    // patch 几何 = 输出/面板尺寸（没有输出尺寸时退回渲染尺寸）。
    // 身份比较必须用**归一化后**的值：调用方在 bb 缺失时会传 0。
    const uint32_t eff_pw = (patch_w >= 64u) ? patch_w : w;
    const uint32_t eff_ph = (patch_h >= 64u) ? patch_h : h;
    if (g_heap && g_slw == w && g_slh == h && g_hmvf == mvf && g_hdf == df &&
        g_patch_w == eff_pw && g_patch_h == eff_ph) {
        return true;
    }
    // ★ 2026-12-23（re-layout UAF 根治）：真正重建/拆旧映射/槽的整段与 record/present/
    //   钩子互斥（可重入临界区；持有期间 record/present 等待，不会读到被 Unmap 的 g_c）。
    xm_p::TxLockGuard s_tx_lock;
    // ★ 2026-12-23：先等在飞 record/present 与 GPU 旧提交结束，
    //   并把挂起的颜色/packet 状态作废（引用的是旧 bb/旧布局）。
    (void)wait_layout_quiet(3000u);
    mgpu::fg::xm::tx::colour_reset_pending();
    // 重建：先释放旧的映射/堆/槽（consumer 若还持有旧句柄，会在看到 anchor
    // generation 变化后重开；旧对象由 consumer 的最后引用释放）。
    if (g_c != nullptr) { UnmapViewOfFile(g_c); g_c = nullptr; }
    if (g_map != nullptr) { CloseHandle(g_map); g_map = nullptr; }
    g_heap.Reset();
    for (int i = 0; i < N; ++i) {
        if (g_slot[i].mv_h != nullptr) { CloseHandle(g_slot[i].mv_h); g_slot[i].mv_h = nullptr; }
        if (g_slot[i].dp_h != nullptr) { CloseHandle(g_slot[i].dp_h); g_slot[i].dp_h = nullptr; }
        if (g_slot[i].fe_h != nullptr) { CloseHandle(g_slot[i].fe_h); g_slot[i].fe_h = nullptr; }
        g_slot[i] = Slot{};
        g_fv[i] = 0;
    }
    g_cmd_open_pending = false;
    // ★ 2026-12-19（动态尺寸）：重建期间/重建后不得复用旧的待发布状态与 patch 槽位。
    g_pending.valid = false;
    g_pending.bb = nullptr;
    g_pending.dh = nullptr;
    g_rec_slot_valid = false;
    g_patch_on_title = false;
    g_patch_pending = false;
    uint32_t slots = xm::kMaxSlots;   // ★ 默认 8 槽（MGPU_XM_SLOTS 可改）
    {
        // kernel-depth：producer 槽环深度 = 在飞 publication 上限。
        // ★ 我们的 producer **没有实现“等消费者 ack 才复用槽”的 credit**，
        //   所以槽太浅时会在 consumer copy 之前被覆盖 → MV/颜色错帧（实测 slots=4 出现严重重影）。
        //   因此默认仍用 16（安全）；想验证 Little 定律必须同时实现 credit。
        //   MGPU_XM_SLOTS=N 仅供不带 credit 的实验/取证。
        const char* ss = std::getenv("MGPU_XM_SLOTS");
        if (ss != nullptr) {
            const int n = std::atoi(ss);
            if (n >= 2 && n <= static_cast<int>(xm::kMaxSlots)) {
                slots = static_cast<uint32_t>(n);
            }
        }
        // ★ 2026-12-14（传输计划）：槽数由消费者计划决定（0 = 用上面的 env/默认）。
        if (mgpu::fg::xm::tx::plan_ready() &&
            mgpu::fg::xm::tx::spec(mgpu::fg::xm::kStreamMv).slots != 0u) {
            const uint32_t n = mgpu::fg::xm::tx::spec(mgpu::fg::xm::kStreamMv).slots;
            if (n >= 2u && n <= xm::kMaxSlots) { slots = n; }
        }
        uint32_t k = 2u;
        if (g_sync != nullptr && g_sync->pace.valid == mgpu::kDfPaceClockValid &&
            g_sync->pace.k >= 1u) {
            k = g_sync->pace.k;
        }
        const int little = 1 + static_cast<int>(std::ceil(35.0 / (static_cast<double>(k) * (1000.0 / 120.0))));
        char lb[128];
        std::snprintf(lb, sizeof(lb), "slots: using %u (little-law recommends %d; credit not implemented)",
                      slots, little);
        dbg(lb);
    }
    // patch 几何 = 输出/面板尺寸：P=backbuffer、H=hudless 都在这个尺寸上逐像素比较，
    // 消费端 `hudless_reconstruct` 也是按面板尺寸 init（ui_synth/hudless 都是绝对像素索引）。
    g_patch_w = eff_pw;
    g_patch_h = eff_ph;
    g_ui_w = g_patch_w; g_ui_h = g_patch_h;
    // ---- 传输形态（由消费者的 TransportPlan 决定；生产者无默认）----
    const bool canonical = mgpu::fg::xm::tx::plan_ready() &&
                           mgpu::fg::xm::tx::proto_is_codec(mgpu::fg::xm::kStreamMv);
    g_codec_on = mgpu::fg::xm::tx::plan_ready();
    const bool codec_mv    = mgpu::fg::xm::tx::codec_mv_enabled();
    const bool codec_depth = mgpu::fg::xm::tx::codec_dp_enabled();
    if (canonical) {
        dbg("transport: canonical = 100% + lossless codec (mv/depth/patch) + own queue");
    }

    // P2-9：几何/槽数由 stream_plan 决定（16 槽、UI 短环、needs_rebuild 可见）。
    xm::LayoutRequest lreq{};
    lreq.transport_slots = slots;
    // ★ 2026-12-15（协议驱动）：消费者计划里 ui 流标了 kStreamFlagOff ⇒ 不建 UI 槽、不合成。
    // ★ 2026-12-20：是否传 UI/patch **完全由消费者 plan 决定**（并据此默认关闭：消费者
    //   自持呈现 uiMode=NONE / MGPU_UI_OFF=1 时 plan 会标 kStreamFlagOff）；生产端不再
    //   用本地 MGPU_UI_PATCH 默认值去改行为（g_ui_patch 仅打印诊断）。
    const bool ui_off_plan = mgpu::fg::xm::tx::plan_ready() &&
        mgpu::fg::xm::stream_off(mgpu::fg::xm::tx::spec(mgpu::fg::xm::kStreamUi));
    lreq.ui_slots = ui_off_plan ? 0u : 4u;
    lreq.ui_patch = !ui_off_plan;
    lreq.mv_percent = g_mv_percent;
    lreq.depth_percent = g_depth_percent;
    // ★ 2026-12-16（颜色流协议）：消费者选了 kSpStream 才建颜色槽（raw buffer）。
    const bool colour_stream_plan = mgpu::fg::xm::tx::plan_ready() &&
                                    mgpu::fg::xm::tx::proto_is_colour_stream();
    uint32_t colour_slots_req = 16u;
    if (colour_stream_plan) {
        const auto& cs = mgpu::fg::xm::tx::spec(mgpu::fg::xm::kStreamColour);
        if (cs.slots >= 2u && cs.slots <= xm::kMaxSlots) {
            colour_slots_req = cs.slots;
        }
    }
    lreq.colour_enabled = colour_stream_plan;
    lreq.colour_slots = colour_slots_req;
    lreq.codec_depth = codec_depth;
    g_layout = xm::plan_layout(w, h, lreq);
    if (!g_layout.ok) {
        char b[160];
        std::snprintf(b, sizeof(b), "slots: layout failed (%s)", g_layout.error);
        dbg(b);
        return false;
    }

    // 物理槽大小：layout 与驱动分配取大者（plan 用 bpp 估算；驱动可能更大）。
    // offset 仍按 64K 递增，保证不重叠。
    // §27.15 XeFG 只接受**具体格式 + UNKNOWN 布局 + 无 cross-adapter 标志**的资源。
    //   槽原先按 typeless / ROW_MAJOR / ALLOW_CROSS_ADAPTER 放置，tag 进 XeFG 直接 -4。
    //   生产者与消费者**必须用同一描述符**（消费者从 streams[].format 读回具体格式）。
    auto concrete = [](DXGI_FORMAT f) -> DXGI_FORMAT {
        switch (f) {
        case DXGI_FORMAT_R16G16_TYPELESS: return DXGI_FORMAT_R16G16_FLOAT;
        case DXGI_FORMAT_R32_TYPELESS:    return DXGI_FORMAT_R32_FLOAT;
        case DXGI_FORMAT_D32_FLOAT:       return DXGI_FORMAT_R32_FLOAT;   // 不需要 DSV
        default: return f;
        }
    };
    const DXGI_FORMAT mvf_c = concrete(mvf);
    const DXGI_FORMAT df_c  = concrete(df);
    // §27.17 传输降尺寸：MV/Depth 槽按比例缩小。
    // ★★ 2026-12-12 粗粒度档位表（对齐 XeSS 在 SM86 上的 MV 精度文档：
    //   fine / middle / coarse 三档，4K 以上建议用 coarse）：
    //     fine   = 100%（全分辨率）
    //     middle =  66%
    //     coarse =  33%
    //   模型 Execute 的开销≈它采样 MV/Depth 的规模，所以降档是**双端同省**：
    //   渲染卡（拷贝/编码）与补帧卡（解码 + 模型）一起降。
    //   默认按输出分辨率自动选档；`MGPU_MV_SCALE_PCT=25..100` 可强制覆盖。
    //   ★ 硬约束（XeSS-FG 开发者指南 795-801）：**MV 与 Depth 必须彼此同尺寸**
    //     （`resourceSize` 相等），所以两者共用下面这一个比例，**不能分开设档**；
    //     但它们**不必**等于后缓冲 —— 指南明确"低分辨率 MV 是默认且推荐"。
    // ★★ 2026-12-14（传输协议）：协商的 mv_pct 优先；否则 env；否则按输出分辨率自动。
    //   注意：不能再用 static 缓存 —— 协议切换/重建布局时必须重新计算。
    uint32_t g_scale_pct = 0u;
    {
        // ★ 2026-12-14（传输计划）：比例来自消费者计划（0 = env/auto）。
        uint32_t pct = mgpu::fg::xm::tx::plan_ready()
                           ? mgpu::fg::xm::tx::spec(mgpu::fg::xm::kStreamMv).pct : 0u;
        if (pct == 0u) {
            if (const char* e = std::getenv("MGPU_MV_SCALE_PCT")) {
                const int v = std::atoi(e);
                if (v >= 25 && v <= 100) { pct = static_cast<uint32_t>(v); }
            }
        }
        const bool forced = (pct != 0u);
        if (!forced) {
            const uint32_t long_side = (w > h) ? w : h;
            if (long_side >= 3840u)      { pct = 33u; }   // 4K 及以上 -> coarse
            else if (long_side <= 2560u) { pct = 66u; }   // 2K 及以下 -> middle
            else                         { pct = 50u; }   // 中间 -> 折半
        }
        g_scale_pct = pct;
        static uint32_t s_last_pct = 0xFFFFFFFFu;
        if (s_last_pct != g_scale_pct) {
            s_last_pct = g_scale_pct;
            char sb[160];
            std::snprintf(sb, sizeof(sb),
                          "slots: mv/depth content = %u%% of render (%s%s, %ux%u)",
                          g_scale_pct,
                          (g_scale_pct >= 100u) ? "fine" :
                          (g_scale_pct >= 50u)  ? "middle" : "coarse",
                          forced ? ", forced" : ", auto",
                          w, h);
            dbg(sb);
        }
    }
    const uint32_t g_scale_pct_ = g_scale_pct;
    uint32_t w_s = (g_scale_pct_ >= 100u) ? w
        : static_cast<uint32_t>(std::max<int64_t>(1, (static_cast<int64_t>(w) * g_scale_pct_) / 100));
    uint32_t h_s = (g_scale_pct_ >= 100u) ? h
        : static_cast<uint32_t>(std::max<int64_t>(1, (static_cast<int64_t>(h) * g_scale_pct_) / 100));
    // ★ 2026-12-14（传输计划）：消费者可以指定 MV/DP 的精确内容尺寸（0 = 用上面的 pct/auto）。
    if (mgpu::fg::xm::tx::plan_ready()) {
        const auto& ms = mgpu::fg::xm::tx::spec(mgpu::fg::xm::kStreamMv);
        if (ms.width != 0u && ms.height != 0u) { w_s = ms.width; h_s = ms.height; }
    }
    // §27.15d 实测：共享堆上只能放 ROW_MAJOR + ALLOW_CROSS_ADAPTER 的纹理
    //   （UNKNOWN 布局 4K 下 CreatePlacedResource 直接失败，与对齐无关）。
    //   本次唯一改动是「格式」：typeless -> 具体格式。偏移/槽大小仍按驱动 Alignment 排布。
    auto align_up = [](uint64_t x, uint64_t a) { return (a <= 1ull) ? x : ((x + a - 1ull) / a) * a; };
    uint64_t al_mv = 65536ull, al_dp = 65536ull, al_ui = 65536ull, al_dh = 65536ull;
    auto alloc_al = [&](DXGI_FORMAT f, uint64_t* out_align,
                        uint32_t aw = 0u, uint32_t ah = 0u) -> uint64_t {
        D3D12_RESOURCE_DESC rd{};
        // ★ 2026-12-12：可按**内容尺寸**分配（raw H 槽是"输出尺寸 ÷ div"，不等于渲染尺寸；
        //   原来一律按 w×h（渲染尺寸）分配，DLSS 性能档（render < output/2）时会装不下）。
        rd.Dimension = D3D12_RESOURCE_DIMENSION_TEXTURE2D;
        rd.Width = (aw != 0u) ? aw : w; rd.Height = (ah != 0u) ? ah : h;
        rd.DepthOrArraySize = 1; rd.MipLevels = 1; rd.Format = f; rd.SampleDesc.Count = 1;
        rd.Layout = D3D12_TEXTURE_LAYOUT_ROW_MAJOR;   // 共享堆强制要求（与 cross-adapter 成对）
        rd.Flags = D3D12_RESOURCE_FLAG_ALLOW_CROSS_ADAPTER;
        const D3D12_RESOURCE_ALLOCATION_INFO ai = g_dev->GetResourceAllocationInfo(0, 1, &rd);
        uint64_t a = (ai.Alignment > 65536ull) ? ai.Alignment : 65536ull;
        if (a & (a - 1ull)) { a = 65536ull; }        // 只接受 2 的幂；否则退回 64K
        if (out_align != nullptr) { *out_align = a; }
        return align_up(ai.SizeInBytes, a);
    };
    // ★★ 2026-12-14（raw via buffer）：raw 流的槽用 **buffer** 承载
    //   （纹理 -> 私有 staging buffer -> DMA -> 共享 buffer；任何尺寸都安全）。
    const bool raw_mv = mgpu::fg::xm::tx::proto_is_raw(mgpu::fg::xm::kStreamMv);
    const bool raw_dp = mgpu::fg::xm::tx::proto_is_raw(mgpu::fg::xm::kStreamDepth);
    auto pitch256 = [](uint32_t wpx) { return (wpx * 4u + 255u) & ~255u; };
    const uint64_t mv_raw_bytes = static_cast<uint64_t>(pitch256(w_s)) * h_s + 256ull;
    const uint64_t dp_raw_bytes = mv_raw_bytes;
    const uint64_t mv_slot = codec_mv
        ? xm::align64k(mgpu::fg::LosslessCodecGpu::bytes(w_s, h_s))
        : (raw_mv ? xm::align64k(mv_raw_bytes)
                  : ((alloc_al(mvf_c, &al_mv, w_s, h_s) > g_layout.streams[xm::kStreamMv].slot_bytes)
                         ? align_up(alloc_al(mvf_c, &al_mv, w_s, h_s), al_mv)
                         : align_up(g_layout.streams[xm::kStreamMv].slot_bytes, al_mv)));
    const uint64_t dp_slot = codec_depth
        ? xm::align64k(mgpu::fg::LosslessCodecGpu::bytes(w_s, h_s))
        : (raw_dp ? xm::align64k(dp_raw_bytes)
                  : ((alloc_al(df_c, &al_dp, w_s, h_s) > g_layout.streams[xm::kStreamDepth].slot_bytes)
                         ? align_up(alloc_al(df_c, &al_dp, w_s, h_s), al_dp)
                         : align_up(g_layout.streams[xm::kStreamDepth].slot_bytes, al_dp)));
    const bool ui_on = g_layout.streams[xm::kStreamUi].slots != 0u;
    const uint32_t ui_slots = ui_on ? g_layout.streams[xm::kStreamUi].slots : 0u;
    // §27.9 / 13 §13.8：patch 流固定走无损码流；几何 = patch（输出）尺寸。
    // ★ 2026-12-14：H 车道已移除 —— UI 流只走支撑域 sparse 码流（buffer 槽）。
    const bool codec_ui = ui_on && g_codec_on &&
                          mgpu::fg::xm::tx::proto_is_codec(mgpu::fg::xm::kStreamUi);
    const uint32_t ui_slots_eff = codec_ui ? ui_slots : 0u;
    const uint64_t ui_slot = codec_ui
        ? xm::align64k(mgpu::fg::LosslessCodecGpu::bytes(g_patch_w, g_patch_h)) : 0ull;
    const uint64_t dh_slot = 0;   // HUDLESS 不传（支撑域 patch 取代）

    const uint64_t mv_off = align_up(xm::align64k(xm::kDataStart), al_mv);
    const uint64_t dp_off = align_up(mv_off + slots * mv_slot, al_dp);
    const uint64_t ui_off = align_up(dp_off + slots * dp_slot, al_ui);
    const uint64_t ui_end = codec_ui ? (ui_off + ui_slots_eff * ui_slot) : ui_off;
    // ★ 2026-12-16（颜色流协议）：颜色槽 = raw buffer（按 8B/px 上限预留：HDR FP16 后缓冲）；
    //   2026-12-19：原来是 4B/px —— CP2077 HDR 下 backbuffer 是 R16G16B16A16_FLOAT(8B/px)，
    //   4B/px 的槽装不下 ⇒ CopyTextureRegion 越界 ⇒ device removed 0x887A0001。
    const bool colour_on = colour_stream_plan && g_layout.streams[mgpu::fg::kPlanColour].slots != 0u;
    const uint32_t col_slots = colour_on ? g_layout.streams[mgpu::fg::kPlanColour].slots : 0u;
    const bool colour_fr = colour_on && mgpu::fg::xm::tx::colour_stream_is_fr();   // ★ R10 无损码流
    auto pitch256c = [](uint32_t wpx) { return (wpx * 8u + 255u) & ~255u; };
    const uint64_t col_slot = !colour_on ? 0ull
        : (colour_fr ? xm::align64k(mgpu::fg::FrCodecGpu::bytes(g_patch_w, g_patch_h))
                     : xm::align64k(static_cast<uint64_t>(pitch256c(g_patch_w)) * g_patch_h + 256ull));
    const uint64_t col_off = align_up(ui_end, 65536ull);
    const uint64_t total   = colour_on ? (col_off + col_slots * col_slot) : ui_end;
    {
        char ab[160];
        std::snprintf(ab, sizeof(ab), "slots: align mv=%llu dp=%llu ui=%llu slot mv=%llu dp=%llu",
                      static_cast<unsigned long long>(al_mv), static_cast<unsigned long long>(al_dp),
                      static_cast<unsigned long long>(al_ui),
                      static_cast<unsigned long long>(mv_slot), static_cast<unsigned long long>(dp_slot));
        dbg(ab);
    }
    char data_name[80]{};
    ++g_gen;
    std::snprintf(data_name, sizeof(data_name), "Local\\mgpu_xessmfg_v1_p%lu_g%u",
                  static_cast<unsigned long>(GetCurrentProcessId()), g_gen);
    g_map = CreateFileMappingA(INVALID_HANDLE_VALUE, nullptr, PAGE_READWRITE, 0,
                               static_cast<DWORD>(total), data_name);
    if (g_map == nullptr) { dbg("slots: map fail"); return false; }
    g_c = static_cast<xm::XmControl*>(MapViewOfFile(g_map, FILE_MAP_ALL_ACCESS, 0, 0, static_cast<SIZE_T>(total)));
    if (g_c == nullptr) { dbg("slots: view fail"); return false; }
    g_c->magic = xm::kMagic; g_c->version = xm::kVersion; g_c->flavor = xm::kFlavor;
    g_c->slots = slots; g_c->stream_count = xm::kMaxStreams;
    g_c->mapping_size = total; g_c->producer_pid = GetCurrentProcessId();
    // ---- 形态声明（13 §13.8）：能力 + 是否降级，先写；magic 最后写 ----
    g_c->codec_required = 1u;
    g_c->degraded = canonical ? 0u : 1u;
    // ★ 2026-12-16（配对协议版本化）：生产者声明支持的配对协议能力（v1/v2+水位+重锚）。
    g_c->pair_proto_caps = mgpu_pair_proto::kPairCapAll;
    {
        char lb[160];
        std::snprintf(lb, sizeof(lb), "layout: ctl=%zu frame=%zu puboff=%zu",
                      sizeof(xm::XmControl), sizeof(xm::XmFrameShared),
                      static_cast<size_t>(offsetof(xm::XmControl, frames_published)));
        dbg(lb);
    }
    g_c->generation = 1u;
    g_c->streams[xm::kStreamMv].offset = mv_off;
    g_c->streams[xm::kStreamMv].slot_size = mv_slot;
    g_c->streams[xm::kStreamMv].slot_w = w_s; g_c->streams[xm::kStreamMv].slot_h = h_s;
    g_c->streams[xm::kStreamMv].slots = slots;
    g_c->streams[xm::kStreamMv].width = w_s; g_c->streams[xm::kStreamMv].height = h_s;
    // 格式一律发布**具体格式**（consumer 用它建本地纹理 / 选 typed 解码变体；
    // typeless 会让 supports_typed() 落空 → canonical 下就没有 MV 可用）。
    g_c->streams[xm::kStreamMv].format = static_cast<uint32_t>(mvf_c);
    g_c->streams[xm::kStreamDepth].offset = dp_off;
    g_c->streams[xm::kStreamDepth].slot_size = dp_slot;
    g_c->streams[xm::kStreamDepth].slot_w = w_s; g_c->streams[xm::kStreamDepth].slot_h = h_s;
    g_c->streams[xm::kStreamDepth].slots = slots;
    g_c->streams[xm::kStreamDepth].width = w_s; g_c->streams[xm::kStreamDepth].height = h_s;
    g_c->streams[xm::kStreamDepth].format = static_cast<uint32_t>(df_c);
    g_c->streams[xm::kStreamMv].codec = codec_mv ? 1u : (raw_mv ? 2u : 0u);
    g_c->streams[xm::kStreamDepth].codec = codec_depth ? 1u : (raw_dp ? 2u : 0u);
    // ★★ 2026-12-14（传输协议）：把**实际 lane** 发布出去，消费者据此选解码器。
    // ★ 用**共享规则** plan_lane() 发布 lane：消费者/两端日志用的是同一份映射，
    //   任何一端改动都会在 `[host] plan` / `[tx] applied` / `[rx] streams` 三行里暴露。
    g_c->streams[xm::kStreamMv].lane =
        mgpu::fg::xm::plan_lane(mgpu::fg::xm::tx::spec(mgpu::fg::xm::kStreamMv));
    g_c->streams[xm::kStreamDepth].lane =
        mgpu::fg::xm::plan_lane(mgpu::fg::xm::tx::spec(mgpu::fg::xm::kStreamDepth));
    // patch 流（stream UI）：几何 = patch/输出尺寸；语义 = UI 支撑域 sparse 码流。
    g_c->streams[xm::kStreamUi].offset = codec_ui ? ui_off : 0ull;
    g_c->streams[xm::kStreamUi].slot_size = ui_slot;
    g_c->streams[xm::kStreamUi].slot_w = g_patch_w;
    g_c->streams[xm::kStreamUi].slot_h = g_patch_h;
    g_c->streams[xm::kStreamUi].slots = ui_slots_eff;
    g_c->streams[xm::kStreamUi].width = g_patch_w;
    g_c->streams[xm::kStreamUi].height = g_patch_h;
    {
        // ★ 2026-12-28（UI 原图 RGBA8 → XeFG uiMode=2）：UI 槽格式随模式变化（两端同 env）
        const char* e = std::getenv("MGPU_UI8");
        const bool ui8 = (e != nullptr && e[0] == '1');
        g_c->streams[xm::kStreamUi].format = (uint32_t)(ui8 ? DXGI_FORMAT_R8G8B8A8_UNORM_SRGB
                                                           : DXGI_FORMAT_R10G10B10A2_UNORM);
    }
    g_c->streams[xm::kStreamUi].codec = codec_ui ? 1u : 0u;
    g_c->streams[xm::kStreamUi].lane =
        mgpu::fg::xm::plan_lane(mgpu::fg::xm::tx::spec(mgpu::fg::xm::kStreamUi));
    // ★ 2026-12-16（颜色流协议）：控制槽位 3（历史 HUDless）改为承载 **colour 流**。
    g_c->streams[xm::kStreamHudless].offset = colour_on ? col_off : 0ull;
    g_c->streams[xm::kStreamHudless].slot_size = colour_on ? col_slot : 0ull;
    g_c->streams[xm::kStreamHudless].slot_w = g_patch_w; g_c->streams[xm::kStreamHudless].slot_h = g_patch_h;
    g_c->streams[xm::kStreamHudless].slots = col_slots;
    g_c->streams[xm::kStreamHudless].width = g_patch_w;
    g_c->streams[xm::kStreamHudless].height = g_patch_h;
    g_c->streams[xm::kStreamHudless].format = static_cast<uint32_t>(DXGI_FORMAT_B8G8R8A8_UNORM); // 首帧由 submit 更新为真实 bb 格式
    g_c->streams[xm::kStreamHudless].codec = colour_on ? (colour_fr ? 1u : 2u) : 0u;   // 1=fr codec / 2=raw
    g_c->streams[xm::kStreamHudless].lane =
        mgpu::fg::xm::plan_lane(mgpu::fg::xm::tx::spec(mgpu::fg::xm::kStreamColour));
    // ---- canonical 硬门槛（13 §13.8）----
    //   码流 PSO 起不来 / patch 流没地方放 → **直接声明不支持**。
    //   anchor 也要发布：消费端只有打开数据映射才能读到 reason，否则它只会看到"没帧"。
    if (canonical) {
        static mgpu::fg::LosslessCodecGpu probe;
        if (!probe.init(g_dev)) {
            declare_unsupported(xm::kXmUnsupportedCodecInit);
            publish_anchor(data_name, w, h, slots);
            return false;
        }
        // ★★ 2026-12-12：**UI/HUDless 流改为可选**。XeFG 用 `uiMode=NONE` 时不需要它，
        //   双卡链路还能省掉 synth+encode+transport+decode+unblend 一整条流。
        //   原来这里无条件要求 patch 槽，`MGPU_UI_PATCH=0` 会让**整个传输**判不支持
        //   （真机症状：slots_state=-1 ⇒ frames[] 元数据全 0 ⇒ 消费者配不上 ⇒ Execute 恒 -4）。
        if (!ui_off_plan && (!ui_on || ui_slots == 0u)) {
            declare_unsupported(xm::kXmUnsupportedNoPatch);
            publish_anchor(data_name, w, h, slots);
            return false;
        }
    }
    Microsoft::WRL::ComPtr<ID3D12Device3> d3;
    if (FAILED(g_dev->QueryInterface(IID_PPV_ARGS(&d3))) || !d3) { dbg("slots: no dev3"); return false; }
    if (FAILED(d3->OpenExistingHeapFromFileMapping(g_map, IID_PPV_ARGS(&g_heap)))) { dbg("slots: open heap fail"); return false; }
    Microsoft::WRL::ComPtr<ID3D12Device1> d1;
    if (FAILED(g_dev->QueryInterface(IID_PPV_ARGS(&d1))) || !d1) { dbg("slots: no dev1"); return false; }
    for (uint32_t i = 0; i < slots; ++i) {
        auto place = [&](uint64_t off, DXGI_FORMAT f, ComPtr<ID3D12Resource>& r, const char* kind) -> bool {
            D3D12_RESOURCE_DESC rd{};
            rd.Dimension = D3D12_RESOURCE_DIMENSION_TEXTURE2D; rd.Width = w_s; rd.Height = h_s;
            rd.DepthOrArraySize = 1; rd.MipLevels = 1; rd.Format = f; rd.SampleDesc.Count = 1;
            // §27.15d 共享堆强制 ROW_MAJOR + ALLOW_CROSS_ADAPTER（二者必须成对）；
            //   本次只改「格式」：typeless -> 具体格式。
            rd.Layout = D3D12_TEXTURE_LAYOUT_ROW_MAJOR;   // 共享堆强制要求（与 cross-adapter 成对）
            rd.Flags = D3D12_RESOURCE_FLAG_ALLOW_CROSS_ADAPTER;
            const HRESULT hr = g_dev->CreatePlacedResource(g_heap.Get(), off, &rd,
                                                           D3D12_RESOURCE_STATE_COMMON, nullptr,
                                                           IID_PPV_ARGS(&r));
            if (FAILED(hr)) {
                char b[160];
                std::snprintf(b, sizeof(b), "%s (i=%u hr=0x%08X)", kind, i,
                              static_cast<unsigned>(hr));
                dbg(b);
                return false;
            }
            return true;
        };
        if (codec_mv || raw_mv) {
            D3D12_RESOURCE_DESC bd{};
            bd.Dimension = D3D12_RESOURCE_DIMENSION_BUFFER;
            bd.Width = mv_slot; bd.Height = 1; bd.DepthOrArraySize = 1; bd.MipLevels = 1;
            bd.Format = DXGI_FORMAT_UNKNOWN; bd.SampleDesc.Count = 1;
            bd.Layout = D3D12_TEXTURE_LAYOUT_ROW_MAJOR;
            bd.Flags = D3D12_RESOURCE_FLAG_ALLOW_CROSS_ADAPTER | D3D12_RESOURCE_FLAG_ALLOW_UNORDERED_ACCESS;
            const HRESULT hr_mv = g_dev->CreatePlacedResource(g_heap.Get(),
                    g_c->streams[xm::kStreamMv].offset + static_cast<uint64_t>(i) * mv_slot,
                    &bd, D3D12_RESOURCE_STATE_COMMON, nullptr, IID_PPV_ARGS(&g_slot[i].mv));
            if (FAILED(hr_mv)) {
                char b[160];
                std::snprintf(b, sizeof(b), "slots: place mv buf fail (i=%u hr=0x%08X)", i,
                              static_cast<unsigned>(hr_mv));
                dbg(b);
                if (canonical) {
                    declare_unsupported(xm::kXmUnsupportedCodecSlot);
                    publish_anchor(data_name, w, h, slots);
                }
                return false;
            }
        } else if (!place(g_c->streams[xm::kStreamMv].offset + static_cast<uint64_t>(i) * mv_slot, mvf_c, g_slot[i].mv, "slots: place mv fail")) return false;
        if (codec_depth || raw_dp) {
            D3D12_RESOURCE_DESC bd{};
            bd.Dimension = D3D12_RESOURCE_DIMENSION_BUFFER;
            bd.Width = dp_slot; bd.Height = 1; bd.DepthOrArraySize = 1; bd.MipLevels = 1;
            bd.Format = DXGI_FORMAT_UNKNOWN; bd.SampleDesc.Count = 1;
            bd.Layout = D3D12_TEXTURE_LAYOUT_ROW_MAJOR;
            bd.Flags = D3D12_RESOURCE_FLAG_ALLOW_CROSS_ADAPTER | D3D12_RESOURCE_FLAG_ALLOW_UNORDERED_ACCESS;
            const HRESULT hr_dp = g_dev->CreatePlacedResource(g_heap.Get(),
                    g_c->streams[xm::kStreamDepth].offset + static_cast<uint64_t>(i) * dp_slot,
                    &bd, D3D12_RESOURCE_STATE_COMMON, nullptr, IID_PPV_ARGS(&g_slot[i].dp));
            if (FAILED(hr_dp)) {
                char b[160];
                std::snprintf(b, sizeof(b), "slots: place dp buf fail (i=%u hr=0x%08X)", i,
                              static_cast<unsigned>(hr_dp));
                dbg(b);
                if (canonical) {
                    declare_unsupported(xm::kXmUnsupportedCodecSlot);
                    publish_anchor(data_name, w, h, slots);
                }
                return false;
            }
        } else if (!place(g_c->streams[xm::kStreamDepth].offset + static_cast<uint64_t>(i) * dp_slot, df_c, g_slot[i].dp, "slots: place dp fail")) return false;
        if (FAILED(g_dev->CreateFence(0, D3D12_FENCE_FLAG_SHARED | D3D12_FENCE_FLAG_SHARED_CROSS_ADAPTER, IID_PPV_ARGS(&g_slot[i].fence)))) { dbg("slots: fence create fail"); return false; }
        if (FAILED(d1->CreateSharedHandle(g_slot[i].fence.Get(), nullptr, GENERIC_ALL, nullptr, &g_slot[i].fe_h))) { dbg("slots: fence handle fail"); return false; }
        {
            D3D12_RESOURCE_DESC rd{};
            rd.Dimension = D3D12_RESOURCE_DIMENSION_TEXTURE2D;
            rd.Width = g_patch_w;
            rd.Height = g_patch_h;   // patch 几何
            rd.DepthOrArraySize = 1; rd.MipLevels = 1; rd.SampleDesc.Count = 1;
            rd.Layout = D3D12_TEXTURE_LAYOUT_ROW_MAJOR;   // 共享堆强制要求（与 cross-adapter 成对）
            rd.Flags = D3D12_RESOURCE_FLAG_ALLOW_CROSS_ADAPTER;
            rd.Format = DXGI_FORMAT_R10G10B10A2_UNORM;
            if (i >= ui_slots_eff) { /* 超出 patch 环容量：跳过 */ }
            else if (codec_ui && FAILED([&]() {
                D3D12_RESOURCE_DESC bd{};
                bd.Dimension = D3D12_RESOURCE_DIMENSION_BUFFER;
                bd.Width = ui_slot; bd.Height = 1; bd.DepthOrArraySize = 1; bd.MipLevels = 1;
                bd.Format = DXGI_FORMAT_UNKNOWN; bd.SampleDesc.Count = 1;
                bd.Layout = D3D12_TEXTURE_LAYOUT_ROW_MAJOR;
                bd.Flags = D3D12_RESOURCE_FLAG_ALLOW_CROSS_ADAPTER | D3D12_RESOURCE_FLAG_ALLOW_UNORDERED_ACCESS;
                return g_dev->CreatePlacedResource(g_heap.Get(),
                    g_c->streams[xm::kStreamUi].offset + static_cast<uint64_t>(i) * ui_slot,
                    &bd, D3D12_RESOURCE_STATE_COMMON, nullptr, IID_PPV_ARGS(&g_slot[i].ui));
            }())) {
                dbg("slots: place patch buf fail");
                // patch 是定版形态的一部分：canonical 下放不出来就是**不支持**，
                // 不允许"悄悄把 ui_slots 清 0 继续跑"（那样消费者会拿到没有 patch 的会话）。
                if (canonical) {
                    declare_unsupported(xm::kXmUnsupportedPatchSlot);
                    publish_anchor(data_name, w, h, slots);
                    return false;
                }
                g_c->streams[xm::kStreamUi].slot_size = 0;
                g_c->streams[xm::kStreamUi].slots = 0;
            }
            rd.Format = DXGI_FORMAT_R10G10B10A2_UNORM;
            // HUDless 流默认不发布（dh_slot == 0）：**不能**在 offset 0 放置资源，
            // 否则会盖住 XmControl 控制块（12.2.1 的 kDataStart 事故）。
            if (dh_slot != 0ull && g_c->streams[xm::kStreamHudless].slots != 0u &&
                i < g_c->streams[xm::kStreamHudless].slots) {
                if (FAILED(g_dev->CreatePlacedResource(g_heap.Get(),
                        g_c->streams[xm::kStreamHudless].offset + static_cast<uint64_t>(i) * dh_slot,
                        &rd, D3D12_RESOURCE_STATE_COMMON, nullptr, IID_PPV_ARGS(&g_slot[i].dh)))) {
                    dbg("slots: place hudless fail"); return false;
                }
            }
        }
        // ★ 2026-12-16（颜色流协议）：颜色短环（i < col_slots）的共享 raw buffer 槽。
        if (colour_on && i < col_slots) {
            D3D12_RESOURCE_DESC cbd{};
            cbd.Dimension = D3D12_RESOURCE_DIMENSION_BUFFER;
            cbd.Width = col_slot; cbd.Height = 1; cbd.DepthOrArraySize = 1; cbd.MipLevels = 1;
            cbd.Format = DXGI_FORMAT_UNKNOWN; cbd.SampleDesc.Count = 1;
            cbd.Layout = D3D12_TEXTURE_LAYOUT_ROW_MAJOR;
            cbd.Flags = D3D12_RESOURCE_FLAG_ALLOW_CROSS_ADAPTER |
                        D3D12_RESOURCE_FLAG_ALLOW_UNORDERED_ACCESS;
            if (FAILED(g_dev->CreatePlacedResource(g_heap.Get(),
                    g_c->streams[xm::kStreamHudless].offset + static_cast<uint64_t>(i) * col_slot,
                    &cbd, D3D12_RESOURCE_STATE_COMMON, nullptr, IID_PPV_ARGS(&g_slot[i].col)))) {
                dbg("slots: place colour buf fail");
                return false;
            }
        }
        g_slot[i].w = w_s; g_slot[i].h = h_s; g_slot[i].mvf = mvf; g_slot[i].df = df;
        g_c->fence_forward[i] = static_cast<uint64_t>(reinterpret_cast<uintptr_t>(g_slot[i].fe_h));
    }
    g_slw = w; g_slh = h; g_hmvf = mvf; g_hdf = df;
    // 几何变了才需要重开（patch 尺寸也算身份的一部分）
    publish_anchor(data_name, w, h, slots);
    // 槽就绪后把 canonical 声明落定（magic 是消费端"可用"的门）
    g_c->codec_required = 1u;
    g_c->unsupported = 0u;
    g_c->unsupported_reason = 0u;
    g_c->degraded = canonical ? 0u : 1u;
    {
        char b[224];
        std::snprintf(b, sizeof(b),
                      "slots: ok canonical=%d codec=%d slots=%u content=%ux%u patch=%ux%u(%u slots)"
                      " degraded=%u",
                      canonical ? 1 : 0, g_codec_on ? 1 : 0, slots, w_s, h_s,
                      g_patch_w, g_patch_h, ui_slots, g_c->degraded);
        dbg(b);
    }
    // ★ 2026-12-20（切档彻底重置）：传输重建（生产者侧“断开重连”）——把发布/配对序号与
    //   帧时间状态归零，配合消费端 pair 状态全量复位，避免旧档位的序号/时间窗带入新会话。
    g_seq = 1;
    g_pub_seq = 0;
    g_ft = mgpu::fg::FrameTimes{};
    g_prev_end_us = 0;
    g_pdt_max_us = 0;
    g_pending.valid = false;
    g_pending.mv = nullptr; g_pending.dp = nullptr;
    g_pending.bb = nullptr; g_pending.dh = nullptr;
    g_rec_slot_valid = false;
    g_patch_on_title = false;
    g_patch_pending = false;
    g_cmd_open_pending = false;
    g_last_pub_ms = 0;
    // ★ 2026-12-23（consumer 重启/reset 完整化）：把 producer 已知的会话 token 写进新控制块
    //   （新 consumer 随后写入的是同一个值 → 不会再次触发"新会话"）；per-session 统计/pacer
    //   的复位在 inflight 护栏内由 producer_check_new_consumer_session() 完成（避免与正在
    //   跑的 no-pending 限帧器并发改 g_pacer）。
    g_c->consumer_session = g_seen_session;
    // ★ 2026-12-23（76 epoch）：新布局标记所属 epoch 并同步 producer_ready_epoch 到 XmControl/FgLink
    producer_epoch_mark_layout_ready();
    return true;
}

// 验证版结论：OpenExistingHeapFromFileMapping + 放置必须在工作线程做。在标题的
// Evaluate/渲染线程里做会长时间阻塞并导致崩溃（PBZ 实测）。

struct SlotInitArgs { ID3D12Device* dev; uint32_t w; uint32_t h; DXGI_FORMAT mvf; DXGI_FORMAT df;
                      uint32_t pw; uint32_t ph; };

DWORD WINAPI slot_init_thread(void* p) {
    SlotInitArgs* a = static_cast<SlotInitArgs*>(p);
    if (a == nullptr) { return 1; }
    g_dev = a->dev;
    stage::bind_device(g_dev);
    const bool ok = ensure_slots_impl(a->w, a->h, a->mvf, a->df, a->pw, a->ph);
    InterlockedExchange(&g_slots_state, ok ? 2 : -1);
    InterlockedExchange(&g_init_pending, 0);
    if (a->dev != nullptr) { a->dev->Release(); }
    delete a;
    return 0;
}

void start_slot_init(uint32_t w, uint32_t h, DXGI_FORMAT mvf, DXGI_FORMAT df,
                     uint32_t pw, uint32_t ph) {
    auto* a = new SlotInitArgs{ g_dev, w, h, mvf, df, pw, ph };
    g_dev->AddRef();
    HANDLE th = CreateThread(nullptr, 0, &slot_init_thread, a, 0, nullptr);
    if (th != nullptr) { CloseHandle(th); }
    else { InterlockedExchange(&g_slots_state, -1); if (a->dev) { a->dev->Release(); } delete a; }
}


D3D12_RESOURCE_STATES to_state(uint32_t s) {
    return (s == 0xFFFFFFFFu) ? D3D12_RESOURCE_STATE_COMMON : static_cast<D3D12_RESOURCE_STATES>(s);
}

void reset_pools() {
    for (uint32_t i = 0; i < xm::kMaxPools; ++i) { g_pool_mv[i].Reset(); g_pool_dp[i].Reset(); }
    if (g_pool_proc != nullptr) { CloseHandle(g_pool_proc); g_pool_proc = nullptr; }
    g_pool_pid = 0; g_pool_n = 0; g_pool_w = 0; g_pool_h = 0; g_pool_ok = false;
}

bool ensure_pools() {
    if (g_c == nullptr || g_dev == nullptr) { return false; }
    if (g_c->pool_count == 0u || g_c->consumer_pid == 0u) { return false; }
    if (g_pool_ok && g_pool_pid == g_c->consumer_pid && g_pool_n == g_c->pool_count) { return true; }
    reset_pools();
    const uint32_t n = g_c->pool_count;
    if (n > xm::kMaxPools) { return false; }
    g_pool_proc = OpenProcess(PROCESS_DUP_HANDLE, FALSE, static_cast<DWORD>(g_c->consumer_pid));
    if (g_pool_proc == nullptr) { return false; }
    for (uint32_t i = 0; i < n; ++i) {
        auto open = [&](uint64_t hv, ComPtr<ID3D12Resource>& out) -> bool {
            HANDLE src = reinterpret_cast<HANDLE>(static_cast<uintptr_t>(hv));
            if (src == nullptr) { return false; }
            HANDLE dup = nullptr;
            if (!DuplicateHandle(g_pool_proc, src, GetCurrentProcess(), &dup,
                                 0, FALSE, DUPLICATE_SAME_ACCESS)) {
                return false;
            }
            const HRESULT hr = g_dev->OpenSharedHandle(dup, IID_PPV_ARGS(&out));
            CloseHandle(dup);
            return SUCCEEDED(hr);
        };
        if (!open(g_c->pool_mv_handle[i], g_pool_mv[i])) { reset_pools(); return false; }
        if (!open(g_c->pool_dp_handle[i], g_pool_dp[i])) { reset_pools(); return false; }
    }
    g_pool_pid = g_c->consumer_pid;
    g_pool_n = n;
    g_pool_w = g_c->pool_w;
    g_pool_h = g_c->pool_h;
    g_pool_ok = true;
    dbg("slots: pool share ok -> producer writes MV/depth into consumer pools");
    return true;
}

}  // namespace xm_layout
#endif  // _WIN32
