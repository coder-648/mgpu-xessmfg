// ============================================================================
//  mgpu_xessmfg / transport / xm_marker_win.cpp
//
//  2026-12-12 **一比一移植 lock_frame** 的时空码盖章：
//    一次全屏**图形 pass**，PS 用 SV_Position 自己放置四个 6x6 角块并 discard 其余。
//    （lock_frame `faker_fg/passes.cpp:pass_marker_impl` + `shaders/marker.hlsl`）
//
//    为什么必须图形 pass 而不是 compute：
//      - 后缓冲是 R16G16B16A16_FLOAT（真机 DXGI 10），compute 的
//        RWTexture2D<uint> 只能写 32bit/像素，float16 是 64bit/像素；
//      - RTV + PS 输出 float4 与格式无关（8/10/16F 都能画）；
//      - 他们实测“四角各画一次只有第一角生效”，必须**一次 draw**。
// ============================================================================
#include "mgpu/transport/xm_marker.h"

#ifdef _WIN32
#include <windows.h>
#include <d3d12.h>
#include <dxgi.h>
#include <wrl/client.h>
#include <cstdio>
#include <cstdlib>
#include <cstring>

#include "mgpu/fg/marker_code.h"
#include "mgpu/fg/shader_cso.h"
#include "mgpu/proto/marker_snowflake.h"
#include "mgpu/transport/xm_protocol.h"

using Microsoft::WRL::ComPtr;

namespace mgpu::fg {
namespace {

struct State {
    ID3D12Device*                dev = nullptr;
    ComPtr<ID3D12RootSignature>  rs;
    ComPtr<ID3D12PipelineState>  pso;
    DXGI_FORMAT                  pso_fmt = DXGI_FORMAT_UNKNOWN;
    ComPtr<ID3D12DescriptorHeap> rtv_heap;
    bool                         init_tried = false;
    bool                         ok = false;
    bool                         told_fmt = false;
    bool                         told_fail = false;
};

State g_st{};

static MarkerLogFn g_ext_log = nullptr;
void set_ext_log(MarkerLogFn fn) { g_ext_log = fn; }

void marker_log(const char* line, bool& once) {
    if (g_ext_log != nullptr) { g_ext_log(line); }
    if (once) { return; }
    once = true;
    static HANDLE h = INVALID_HANDLE_VALUE;
    if (h == INVALID_HANDLE_VALUE) {
        char dir_a[MAX_PATH]{};
        if (GetEnvironmentVariableA("MGPU_LOG_DIR", dir_a, MAX_PATH) > 0 && dir_a[0] != 0) {
            char full[MAX_PATH * 2]{};
            std::snprintf(full, sizeof(full), "%s%s%s", dir_a,
                          (dir_a[strlen(dir_a) - 1] == 92 || dir_a[strlen(dir_a) - 1] == 47) ? "" : "\\",
                          "xess_mfg_producer.log");
            wchar_t wf[MAX_PATH]{};
            MultiByteToWideChar(CP_UTF8, 0, full, -1, wf, MAX_PATH);
            h = CreateFileW(wf, FILE_APPEND_DATA, FILE_SHARE_READ | FILE_SHARE_WRITE,
                            nullptr, OPEN_ALWAYS, FILE_ATTRIBUTE_NORMAL, nullptr);
        }
        if (h == INVALID_HANDLE_VALUE) { h = nullptr; }
    }
    if (h != nullptr) {
        DWORD wrote = 0;
        (void)WriteFile(h, line, static_cast<DWORD>(strlen(line)), &wrote, nullptr);
        (void)WriteFile(h, "\r\n", 2, &wrote, nullptr);
    }
}

// RTV 可接受的颜色格式（图形 pass 本身与格式无关，这里只是白名单）
bool marker_rtv_supported(DXGI_FORMAT f) {
    switch (f) {
    case DXGI_FORMAT_R16G16B16A16_FLOAT:   // 10  ← 真机
    case DXGI_FORMAT_R16G16B16A16_UNORM:   // 11
    case DXGI_FORMAT_R10G10B10A2_UNORM:    // 24
    case DXGI_FORMAT_R8G8B8A8_UNORM:       // 28
    case DXGI_FORMAT_B8G8R8A8_UNORM:       // 87
        return true;
    default:
        return false;
    }
}

bool build_pipeline() {
    if (g_st.dev == nullptr) { return false; }
    D3D12_ROOT_PARAMETER p{};
    p.ParameterType = D3D12_ROOT_PARAMETER_TYPE_32BIT_CONSTANTS;
    p.Constants.ShaderRegister = 0;
    p.Constants.RegisterSpace = 0;
    p.Constants.Num32BitValues = 8;
    p.ShaderVisibility = D3D12_SHADER_VISIBILITY_PIXEL;
    D3D12_ROOT_SIGNATURE_DESC rsd{};
    rsd.NumParameters = 1;
    rsd.pParameters = &p;
    rsd.Flags = D3D12_ROOT_SIGNATURE_FLAG_DENY_VERTEX_SHADER_ROOT_ACCESS |
                D3D12_ROOT_SIGNATURE_FLAG_DENY_HULL_SHADER_ROOT_ACCESS |
                D3D12_ROOT_SIGNATURE_FLAG_DENY_DOMAIN_SHADER_ROOT_ACCESS |
                D3D12_ROOT_SIGNATURE_FLAG_DENY_GEOMETRY_SHADER_ROOT_ACCESS;
    ComPtr<ID3DBlob> sig, err;
    if (FAILED(D3D12SerializeRootSignature(&rsd, D3D_ROOT_SIGNATURE_VERSION_1, &sig, &err))) {
        return false;
    }
    if (FAILED(g_st.dev->CreateRootSignature(0, sig->GetBufferPointer(), sig->GetBufferSize(),
                                             IID_PPV_ARGS(&g_st.rs)))) {
        return false;
    }
    D3D12_DESCRIPTOR_HEAP_DESC hd{};
    hd.Type = D3D12_DESCRIPTOR_HEAP_TYPE_RTV;
    hd.NumDescriptors = 4;   // ★ 2026-12-14：4 环（in-flight 帧不覆盖同一 RTV 描述符）
    if (FAILED(g_st.dev->CreateDescriptorHeap(&hd, IID_PPV_ARGS(&g_st.rtv_heap)))) { return false; }
    return true;
}

ID3D12PipelineState* pso_for(DXGI_FORMAT fmt, void* vs_data, size_t vs_size,
                             void* ps_data, size_t ps_size) {
    if (g_st.pso != nullptr && g_st.pso_fmt == fmt) { return g_st.pso.Get(); }
    D3D12_GRAPHICS_PIPELINE_STATE_DESC pd{};
    pd.pRootSignature = g_st.rs.Get();
    pd.VS.pShaderBytecode = vs_data; pd.VS.BytecodeLength = vs_size;
    pd.PS.pShaderBytecode = ps_data; pd.PS.BytecodeLength = ps_size;
    auto& bl = pd.BlendState.RenderTarget[0];
    bl.BlendEnable = FALSE;
    bl.SrcBlend = D3D12_BLEND_ONE; bl.DestBlend = D3D12_BLEND_ZERO; bl.BlendOp = D3D12_BLEND_OP_ADD;
    bl.SrcBlendAlpha = D3D12_BLEND_ZERO; bl.DestBlendAlpha = D3D12_BLEND_ONE;
    bl.BlendOpAlpha = D3D12_BLEND_OP_ADD;
    bl.RenderTargetWriteMask = D3D12_COLOR_WRITE_ENABLE_RED | D3D12_COLOR_WRITE_ENABLE_GREEN |
                               D3D12_COLOR_WRITE_ENABLE_BLUE;
    pd.RasterizerState.FillMode = D3D12_FILL_MODE_SOLID;
    pd.RasterizerState.CullMode = D3D12_CULL_MODE_NONE;
    pd.RasterizerState.DepthClipEnable = TRUE;
    pd.SampleMask = UINT_MAX;
    pd.PrimitiveTopologyType = D3D12_PRIMITIVE_TOPOLOGY_TYPE_TRIANGLE;
    pd.NumRenderTargets = 1;
    pd.RTVFormats[0] = fmt;
    pd.SampleDesc.Count = 1;
    ComPtr<ID3D12PipelineState> pso;
    if (FAILED(g_st.dev->CreateGraphicsPipelineState(&pd, IID_PPV_ARGS(&pso)))) { return nullptr; }
    g_st.pso = pso;
    g_st.pso_fmt = fmt;
    return g_st.pso.Get();
}

}  // namespace

void marker_set_log(MarkerLogFn fn) { set_ext_log(fn); }

bool marker_init(void* device) {
    if (g_st.init_tried) { return g_st.ok; }
    g_st.init_tried = true;
    g_st.dev = static_cast<ID3D12Device*>(device);
    if (g_st.dev == nullptr) { return false; }
    g_st.ok = build_pipeline();
    if (!g_st.ok) { marker_log("marker: pipeline init failed (stamp disabled)", g_st.told_fail); }
    return g_st.ok;
}

bool marker_ready() { return g_st.ok; }

bool marker_stamp(void* cmd_raw, void* target_raw, uint32_t dxgi_format,
                  uint32_t target_state, const xm::XmFrameShared& frame,
                  uint32_t out_w, uint32_t out_h) {
    (void)dxgi_format;
    if (!g_st.ok || cmd_raw == nullptr || target_raw == nullptr) { return false; }
    auto* cl = static_cast<ID3D12GraphicsCommandList*>(cmd_raw);
    auto* target = static_cast<ID3D12Resource*>(target_raw);
    const DXGI_FORMAT fmt = target->GetDesc().Format;
    if (!marker_rtv_supported(fmt)) {
        marker_log("marker: colour format unsupported -> stamp skipped", g_st.told_fmt);
        return false;
    }
    size_t vs_size = 0, ps_size = 0;
    void* vs_data = nullptr;
    void* ps_data = nullptr;
    if (!cso_load("xm_marker_vs", &vs_data, &vs_size) ||
        !cso_load("xm_marker_ps", &ps_data, &ps_size) ||
        vs_data == nullptr || ps_data == nullptr) {
        if (vs_data != nullptr) { cso_free(vs_data); }
        if (ps_data != nullptr) { cso_free(ps_data); }
        marker_log("marker: cso missing -> stamp skipped", g_st.told_fail);
        g_st.ok = false;
        return false;
    }
    ID3D12PipelineState* pso = pso_for(fmt, vs_data, vs_size, ps_data, ps_size);
    cso_free(vs_data);
    cso_free(ps_data);
    if (pso == nullptr) {
        marker_log("marker: marker PSO create failed (fmt)", g_st.told_fail);
        return false;
    }

    const uint32_t seq12 = static_cast<uint32_t>(frame.frame_id & 0xFFFu);
    const uint32_t ms12  = static_cast<uint32_t>(frame.qpc_ms & 0xFFFu);
    const uint32_t code  = snow::code32(seq12, ms12);

    const auto declared = static_cast<D3D12_RESOURCE_STATES>(target_state);
    D3D12_RESOURCE_BARRIER b{};
    b.Type = D3D12_RESOURCE_BARRIER_TYPE_TRANSITION;
    b.Transition.pResource = target;
    b.Transition.Subresource = D3D12_RESOURCE_BARRIER_ALL_SUBRESOURCES;
    // ★★ 2026-12-14：**同状态 transition 是非法 barrier**（D3D12 要求 StateBefore !=
    //   StateAfter）。真机上 declared 常见 PRESENT（要转）；复现台 harness 的 backbuffer
    //   已经是 RENDER_TARGET ⇒ 以前做 RENDER_TARGET→RENDER_TARGET，跑几帧后
    //   DEVICE REMOVED 0x887A0001（INVALID_CALL）。同状态时直接跳过 barrier。
    const bool need_bar = (declared != D3D12_RESOURCE_STATE_RENDER_TARGET);
    if (need_bar) {
        b.Transition.StateBefore = declared;
        b.Transition.StateAfter  = D3D12_RESOURCE_STATE_RENDER_TARGET;
        cl->ResourceBarrier(1, &b);
    }

    const UINT rtt_inc = g_st.dev->GetDescriptorHandleIncrementSize(
        D3D12_DESCRIPTOR_HEAP_TYPE_RTV);
    D3D12_CPU_DESCRIPTOR_HANDLE rtv = g_st.rtv_heap->GetCPUDescriptorHandleForHeapStart();
    rtv.ptr += static_cast<SIZE_T>(frame.frame_id & 3u) * rtt_inc;   // 4 环：避免覆盖在飞帧的描述符
    g_st.dev->CreateRenderTargetView(target, nullptr, rtv);
    cl->OMSetRenderTargets(1, &rtv, FALSE, nullptr);
    cl->SetGraphicsRootSignature(g_st.rs.Get());
    const uint32_t mc[8] = { code, out_w, out_h, snow::kMarkerSide, snow::kMarkerCells, 0u, 0u, 0u };
    cl->SetGraphicsRoot32BitConstants(0, 8, mc, 0);
    cl->SetPipelineState(pso);
    cl->IASetPrimitiveTopology(D3D_PRIMITIVE_TOPOLOGY_TRIANGLELIST);
    // ★ 2026-12-14：只光栅化四个 6x6 角块（PS 用绝对 SV_Position，viewport 原点透明）——
    //   lock_frame v32 同款：像素覆盖从 8.3M 降到 144，少一轮全屏 PS 开销。
    for (uint32_t ci = 0u; ci < snow::kMarkerCorners; ++ci) {
        uint32_t x = 0u, y = 0u;
        snow::marker_corner(ci, out_w, out_h, &x, &y);
        D3D12_VIEWPORT vp{};
        vp.TopLeftX = static_cast<float>(x);
        vp.TopLeftY = static_cast<float>(y);
        vp.Width  = static_cast<float>(snow::kMarkerSide);
        vp.Height = static_cast<float>(snow::kMarkerSide);
        vp.MaxDepth = 1.0f;
        cl->RSSetViewports(1, &vp);
        const D3D12_RECT rc{ static_cast<LONG>(x), static_cast<LONG>(y),
                             static_cast<LONG>(x + snow::kMarkerSide),
                             static_cast<LONG>(y + snow::kMarkerSide) };
        cl->RSSetScissorRects(1, &rc);
        cl->DrawInstanced(3, 1, 0, 0);
    }

    if (need_bar) {
        b.Transition.StateBefore = D3D12_RESOURCE_STATE_RENDER_TARGET;
        b.Transition.StateAfter  = declared;
        cl->ResourceBarrier(1, &b);
    }
    return true;
}

void marker_shutdown() {
    g_st.pso.Reset();
    g_st.rs.Reset();
    g_st.rtv_heap.Reset();
    g_st.dev = nullptr;
    g_st.ok = false;
    g_st.init_tried = false;
    g_st.pso_fmt = DXGI_FORMAT_UNKNOWN;
}

}  // namespace mgpu::fg
#endif  // _WIN32
