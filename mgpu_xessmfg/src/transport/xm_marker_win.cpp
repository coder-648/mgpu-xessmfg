// ============================================================================
//  mgpu_xessmfg / src / transport / xm_marker_win.cpp   （Windows，P2-2）
//
//  marker 盖章：**只动左上 4×4**。
//   ① copy 4x4（颜色 -> 我们自己的 UAV 纹理，同格式）
//   ② compute 写入 marker 通道值（marker_code.h 的 pack 结果 / 格式最大值）
//   ③ copy 4x4（我们的纹理 -> 颜色）
//  颜色资源整体状态按记录声明值切换并恢复，不改变其它像素。
//
//  失败即降级：格式不支持 / 资源创建失败 -> 返回 false（每帧只记一次日志）。
// ============================================================================
#ifdef _WIN32
#ifndef NOMINMAX
#define NOMINMAX
#endif
#include <windows.h>
#include <d3d12.h>
#include <d3dcompiler.h>
#include <wrl/client.h>
#include <cstdio>
#include <cstring>

#include "mgpu/fg/marker_code.h"
#include "mgpu/fg/shader_cso.h"
#include "mgpu/transport/xm_marker.h"

using Microsoft::WRL::ComPtr;

namespace mgpu::fg {
namespace {

constexpr uint32_t kMarkerSize = 4u;

struct State {
    ID3D12Device*                    dev = nullptr;
    ComPtr<ID3D12RootSignature>      rs;
    ComPtr<ID3D12PipelineState>      pso;
    ComPtr<ID3D12DescriptorHeap>     heap;      // 1 个 UAV
    ComPtr<ID3D12Resource>           scratch;   // 4x4，UAV 可写
    DXGI_FORMAT                      scratch_fmt = DXGI_FORMAT_UNKNOWN;
    bool                             init_tried = false;
    bool                             ok = false;
    bool                             told_fmt = false;
    bool                             told_fail = false;
};

State g_st{};

void marker_log(const char* line, bool& once) {
    if (once) { return; }
    once = true;
    static HANDLE h = INVALID_HANDLE_VALUE;
    if (h == INVALID_HANDLE_VALUE) {
        char dir_a[MAX_PATH]{};
        if (GetEnvironmentVariableA("MGPU_LOG_DIR", dir_a, MAX_PATH) > 0 && dir_a[0] != '\0') {
            char full[MAX_PATH * 2]{};
            std::snprintf(full, sizeof(full), "%s%s%s", dir_a,
                          (dir_a[strlen(dir_a) - 1] == '\\' || dir_a[strlen(dir_a) - 1] == '/') ? "" : "\\",
                          "xess_mfg_producer.log");
            wchar_t wf[MAX_PATH]{};
            MultiByteToWideChar(CP_UTF8, 0, full, -1, wf, MAX_PATH);
            h = CreateFileW(wf, FILE_APPEND_DATA, FILE_SHARE_READ | FILE_SHARE_WRITE,
                            nullptr, OPEN_ALWAYS, FILE_ATTRIBUTE_NORMAL, nullptr);
            if (h != INVALID_HANDLE_VALUE) { return; }
        }
        wchar_t p[MAX_PATH]{};
        if (GetModuleFileNameW(nullptr, p, MAX_PATH) != 0) {
            wchar_t* sl = wcsrchr(p, L'\\');
            if (sl != nullptr) {
                lstrcpyW(sl + 1, L"xess_mfg_producer.log");
                h = CreateFileW(p, FILE_APPEND_DATA, FILE_SHARE_READ | FILE_SHARE_WRITE,
                                nullptr, OPEN_ALWAYS, FILE_ATTRIBUTE_NORMAL, nullptr);
            }
        }
    }
    if (h != INVALID_HANDLE_VALUE && h != nullptr) {
        DWORD w = 0;
        WriteFile(h, line, static_cast<DWORD>(strlen(line)), &w, nullptr);
        WriteFile(h, "\r\n", 2, &w, nullptr);
    }
}

bool ensure_scratch(DXGI_FORMAT fmt) {
    if (g_st.scratch && g_st.scratch_fmt == fmt) { return true; }
    g_st.scratch.Reset();
    D3D12_RESOURCE_DESC rd{};
    rd.Dimension = D3D12_RESOURCE_DIMENSION_TEXTURE2D;
    rd.Width = kMarkerSize; rd.Height = kMarkerSize;
    rd.DepthOrArraySize = 1; rd.MipLevels = 1;
    rd.Format = fmt; rd.SampleDesc.Count = 1;
    rd.Layout = D3D12_TEXTURE_LAYOUT_UNKNOWN;
    rd.Flags = D3D12_RESOURCE_FLAG_ALLOW_UNORDERED_ACCESS;
    D3D12_HEAP_PROPERTIES hp{}; hp.Type = D3D12_HEAP_TYPE_DEFAULT;
    hp.CreationNodeMask = 1; hp.VisibleNodeMask = 1;
    if (FAILED(g_st.dev->CreateCommittedResource(&hp, D3D12_HEAP_FLAG_NONE, &rd,
            D3D12_RESOURCE_STATE_COMMON, nullptr, IID_PPV_ARGS(&g_st.scratch)))) {
        return false;
    }
    g_st.scratch_fmt = fmt;

    if (g_st.heap == nullptr) {
        D3D12_DESCRIPTOR_HEAP_DESC hd{};
        hd.Type = D3D12_DESCRIPTOR_HEAP_TYPE_CBV_SRV_UAV;
        hd.NumDescriptors = 1;
        hd.Flags = D3D12_DESCRIPTOR_HEAP_FLAG_SHADER_VISIBLE;
        if (FAILED(g_st.dev->CreateDescriptorHeap(&hd, IID_PPV_ARGS(&g_st.heap)))) { return false; }
    }
    D3D12_UNORDERED_ACCESS_VIEW_DESC uv{};
    uv.Format = fmt;
    uv.ViewDimension = D3D12_UAV_DIMENSION_TEXTURE2D;
    g_st.dev->CreateUnorderedAccessView(g_st.scratch.Get(), nullptr, &uv,
                                        g_st.heap->GetCPUDescriptorHandleForHeapStart());
    return true;
}

bool build_pipeline() {
    D3D12_DESCRIPTOR_RANGE range{};
    range.RangeType = D3D12_DESCRIPTOR_RANGE_TYPE_UAV;
    range.NumDescriptors = 1;
    range.BaseShaderRegister = 0;

    D3D12_ROOT_PARAMETER params[2]{};
    params[0].ParameterType = D3D12_ROOT_PARAMETER_TYPE_32BIT_CONSTANTS;
    params[0].Constants.Num32BitValues = 11;      // r,g,b,a,ox,oy,size,mr,mg,mb,ma
    params[0].Constants.ShaderRegister = 0;
    params[1].ParameterType = D3D12_ROOT_PARAMETER_TYPE_DESCRIPTOR_TABLE;
    params[1].DescriptorTable.NumDescriptorRanges = 1;
    params[1].DescriptorTable.pDescriptorRanges = &range;

    D3D12_ROOT_SIGNATURE_DESC rsd{};
    rsd.NumParameters = 2;
    rsd.pParameters = params;
    ComPtr<ID3DBlob> sig, err;
    if (FAILED(D3D12SerializeRootSignature(&rsd, D3D_ROOT_SIGNATURE_VERSION_1, &sig, &err))) {
        return false;
    }
    if (FAILED(g_st.dev->CreateRootSignature(0, sig->GetBufferPointer(), sig->GetBufferSize(),
                                             IID_PPV_ARGS(&g_st.rs)))) {
        return false;
    }
    // P2-2：构建期 CSO（shaders/xm_marker.cso）；发布不 D3DCompile。
    void* raw = nullptr;
    const char* how = nullptr;
    if (!pso_from_cso_or_dev(g_st.dev, g_st.rs.Get(), "xm_marker",
                             "shaders/xm_marker.hlsl", "main", &raw, &how)) {
        return false;
    }
    g_st.pso.Attach(static_cast<ID3D12PipelineState*>(raw));
    printf("[marker] pso=%s\n", (how != nullptr) ? how : "?");
    return true;
}

}  // namespace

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
    if (!g_st.ok || cmd_raw == nullptr || target_raw == nullptr) { return false; }
    const MarkerFormat mf = marker_format_from_dxgi(dxgi_format);
    if (!marker_format_supported(mf)) {
        marker_log("marker: colour format unsupported -> stamp skipped", g_st.told_fmt);
        return false;
    }
    const MarkerRect rect = marker_rect(out_w, out_h, kMarkerSize);
    if (rect.w == 0u || rect.h == 0u) { return false; }
    if (!ensure_scratch(static_cast<DXGI_FORMAT>(dxgi_format))) {
        marker_log("marker: scratch alloc failed (stamp disabled)", g_st.told_fail);
        g_st.ok = false;
        return false;
    }

    auto* cl = static_cast<ID3D12GraphicsCommandList*>(cmd_raw);
    auto* target = static_cast<ID3D12Resource*>(target_raw);
    const auto declared = static_cast<D3D12_RESOURCE_STATES>(target_state);

    auto barrier = [&](ID3D12Resource* r, D3D12_RESOURCE_STATES a, D3D12_RESOURCE_STATES b) {
        if (r == nullptr || a == b) { return; }
        D3D12_RESOURCE_BARRIER t{};
        t.Type = D3D12_RESOURCE_BARRIER_TYPE_TRANSITION;
        t.Transition.pResource = r;
        t.Transition.Subresource = D3D12_RESOURCE_BARRIER_ALL_SUBRESOURCES;
        t.Transition.StateBefore = a; t.Transition.StateAfter = b;
        cl->ResourceBarrier(1, &t);
    };
    auto copy_region = [&](ID3D12Resource* src, ID3D12Resource* dst) {
        D3D12_TEXTURE_COPY_LOCATION sc{};
        sc.pResource = src; sc.Type = D3D12_TEXTURE_COPY_TYPE_SUBRESOURCE_INDEX; sc.SubresourceIndex = 0;
        D3D12_TEXTURE_COPY_LOCATION dc{};
        dc.pResource = dst; dc.Type = D3D12_TEXTURE_COPY_TYPE_SUBRESOURCE_INDEX; dc.SubresourceIndex = 0;
        const D3D12_BOX box{ 0, 0, 0, rect.w, rect.h, 1 };
        cl->CopyTextureRegion(&dc, 0, 0, 0, &sc, &box);
    };

    // ① 颜色 -> scratch
    barrier(target, declared, D3D12_RESOURCE_STATE_COPY_SOURCE);
    barrier(g_st.scratch.Get(), D3D12_RESOURCE_STATE_COMMON, D3D12_RESOURCE_STATE_COPY_DEST);
    copy_region(target, g_st.scratch.Get());
    barrier(g_st.scratch.Get(), D3D12_RESOURCE_STATE_COPY_DEST,
            D3D12_RESOURCE_STATE_UNORDERED_ACCESS);

    // ② compute 写 marker（通道值按目标格式打包）
    const uint32_t code = marker_encode(MarkerId{
        frame.frame_id, static_cast<uint32_t>(frame.qpc_ms & kMarkerMsMask) });
    const MarkerChannels ch = marker_pack(mf, code);
    const uint32_t mr = (mf == MarkerFormat::R10G10B10A2) ? 1023u : 255u;
    const uint32_t ma = (mf == MarkerFormat::R10G10B10A2) ? 3u : 255u;
    const uint32_t c[11] = { ch.r, ch.g, ch.b, ch.a, rect.x, rect.y, rect.w, mr, mr, mr, ma };
    ID3D12DescriptorHeap* heaps[1] = { g_st.heap.Get() };
    cl->SetDescriptorHeaps(1, heaps);
    cl->SetComputeRootSignature(g_st.rs.Get());
    cl->SetPipelineState(g_st.pso.Get());
    cl->SetComputeRoot32BitConstants(0, 11, c, 0);
    cl->SetComputeRootDescriptorTable(1, g_st.heap->GetGPUDescriptorHandleForHeapStart());
    cl->Dispatch(1, 1, 1);
    {
        D3D12_RESOURCE_BARRIER u{};
        u.Type = D3D12_RESOURCE_BARRIER_TYPE_UAV;
        u.UAV.pResource = g_st.scratch.Get();
        cl->ResourceBarrier(1, &u);
    }

    // ③ scratch -> 颜色，并恢复声明状态（不改其它像素）
    barrier(g_st.scratch.Get(), D3D12_RESOURCE_STATE_UNORDERED_ACCESS,
            D3D12_RESOURCE_STATE_COPY_SOURCE);
    barrier(target, D3D12_RESOURCE_STATE_COPY_SOURCE, D3D12_RESOURCE_STATE_COPY_DEST);
    copy_region(g_st.scratch.Get(), target);
    barrier(target, D3D12_RESOURCE_STATE_COPY_DEST, declared);
    barrier(g_st.scratch.Get(), D3D12_RESOURCE_STATE_COPY_SOURCE, D3D12_RESOURCE_STATE_COMMON);
    return true;
}

void marker_shutdown() {
    g_st.pso.Reset();
    g_st.rs.Reset();
    g_st.heap.Reset();
    g_st.scratch.Reset();
    g_st.dev = nullptr;
    g_st.ok = false;
    g_st.init_tried = false;
    g_st.scratch_fmt = DXGI_FORMAT_UNKNOWN;
}

}  // namespace mgpu::fg
#endif  // _WIN32
