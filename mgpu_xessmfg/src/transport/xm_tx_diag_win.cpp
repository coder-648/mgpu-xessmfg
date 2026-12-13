// ============================================================================
//  mgpu_xessmfg / transport / xm_tx_diag_win.cpp
//  基础设施模块：日志 + 源纹理诊断采样（见 xm_tx_diag.h）。
// ============================================================================
#ifdef _WIN32
#ifndef NOMINMAX
#define NOMINMAX
#endif
#include "xm_tx_diag.h"

#include <windows.h>
#include <d3d12.h>
#include <wrl/client.h>
#include <cstdio>
#include <cstring>

namespace xm_tx {

void dbg(const char* s) {
    static HANDLE h = INVALID_HANDLE_VALUE; static bool tried = false;
    if (h == INVALID_HANDLE_VALUE && !tried) {
        tried = true;
        char dir_a[MAX_PATH]{};
        if (GetEnvironmentVariableA("MGPU_LOG_DIR", dir_a, MAX_PATH) > 0 && dir_a[0] != '\0') {
            char full[MAX_PATH * 2]{};
            std::snprintf(full, sizeof(full), "%s%s%s", dir_a,
                          (dir_a[strlen(dir_a) - 1] == '\\' || dir_a[strlen(dir_a) - 1] == '/')
                              ? "" : "\\", "xess_mfg_producer.log");
            wchar_t wfull[MAX_PATH]{};
            MultiByteToWideChar(CP_UTF8, 0, full, -1, wfull, MAX_PATH);
            h = CreateFileW(wfull, FILE_APPEND_DATA, FILE_SHARE_READ | FILE_SHARE_WRITE,
                            nullptr, OPEN_ALWAYS, FILE_ATTRIBUTE_NORMAL, nullptr);
            if (h != INVALID_HANDLE_VALUE) { return; }
        }
        wchar_t p[MAX_PATH]{};
        if (GetModuleFileNameW(nullptr, p, MAX_PATH) != 0) {
            wchar_t* sl = wcsrchr(p, L'\\');
            if (sl != nullptr) {
                lstrcpyW(sl + 1, L"xm_producer.log");
                h = CreateFileW(p, FILE_APPEND_DATA, FILE_SHARE_READ | FILE_SHARE_WRITE,
                                nullptr, OPEN_ALWAYS, FILE_ATTRIBUTE_NORMAL, nullptr);
            }
        }
    }
    if (h != INVALID_HANDLE_VALUE && h != nullptr) {
        // ★ 45 §5.1：加 `[ms]` 前缀（uptime 毫秒），日志终于能做时序分析（几乎零成本）。
        char line[1024];
        const int n = std::snprintf(line, sizeof(line), "[%llu] %s",
                                   static_cast<unsigned long long>(GetTickCount64()),
                                   (s != nullptr) ? s : "");
        if (n > 0) {
            const DWORD len = static_cast<DWORD>((n < static_cast<int>(sizeof(line)))
                                                     ? n : static_cast<int>(sizeof(line)) - 1);
            DWORD w = 0;
            WriteFile(h, line, len, &w, nullptr);
            WriteFile(h, "\r\n", 2, &w, nullptr);
        }
    }
}

// ★ 2026-12-12 诊断：读回**源纹理**的一块（64x64），判断"游戏有没有写 MV"。
//   用拷贝队列（COPY 类型 list）+ READBACK 缓冲，一次性、阻塞 ≤200ms，只在第 150 帧后跑。
void diag_src_block(ID3D12Device* dev, ID3D12CommandQueue* cq, ID3D12Resource* tex,
                           uint32_t w, uint32_t h, const char* tag) {
    if (dev == nullptr || cq == nullptr || tex == nullptr || w < 64u || h < 64u) { return; }
    const DXGI_FORMAT fmt = tex->GetDesc().Format;
    Microsoft::WRL::ComPtr<ID3D12Resource> rb;
    Microsoft::WRL::ComPtr<ID3D12CommandAllocator> al;
    Microsoft::WRL::ComPtr<ID3D12GraphicsCommandList> cl;
    Microsoft::WRL::ComPtr<ID3D12Fence> fe;
    D3D12_RESOURCE_DESC rd{};
    rd.Dimension = D3D12_RESOURCE_DIMENSION_BUFFER;
    rd.Width = 256ull * 64ull;
    rd.Height = 1; rd.DepthOrArraySize = 1; rd.MipLevels = 1;
    rd.Format = DXGI_FORMAT_UNKNOWN; rd.SampleDesc.Count = 1;
    rd.Layout = D3D12_TEXTURE_LAYOUT_ROW_MAJOR;
    D3D12_HEAP_PROPERTIES hp{};
    hp.Type = D3D12_HEAP_TYPE_READBACK;
    if (FAILED(dev->CreateCommittedResource(&hp, D3D12_HEAP_FLAG_NONE, &rd,
            D3D12_RESOURCE_STATE_COPY_DEST, nullptr, IID_PPV_ARGS(&rb)))) { return; }
    D3D12_HEAP_PROPERTIES qhp{};
    qhp.Type = D3D12_HEAP_TYPE_DEFAULT;
    if (FAILED(dev->CreateCommandAllocator(D3D12_COMMAND_LIST_TYPE_COPY, IID_PPV_ARGS(&al))) ||
        FAILED(dev->CreateCommandList(0, D3D12_COMMAND_LIST_TYPE_COPY, al.Get(), nullptr,
                                      IID_PPV_ARGS(&cl))) ||
        FAILED(dev->CreateFence(0, D3D12_FENCE_FLAG_NONE, IID_PPV_ARGS(&fe)))) { return; }
    D3D12_TEXTURE_COPY_LOCATION sc{};
    sc.pResource = tex; sc.Type = D3D12_TEXTURE_COPY_TYPE_SUBRESOURCE_INDEX; sc.SubresourceIndex = 0;
    D3D12_TEXTURE_COPY_LOCATION dc{};
    dc.pResource = rb.Get(); dc.Type = D3D12_TEXTURE_COPY_TYPE_PLACED_FOOTPRINT;
    dc.PlacedFootprint.Offset = 0;
    dc.PlacedFootprint.Footprint.Format = fmt;
    dc.PlacedFootprint.Footprint.Width = 64;
    dc.PlacedFootprint.Footprint.Height = 64;
    dc.PlacedFootprint.Footprint.Depth = 1;
    dc.PlacedFootprint.Footprint.RowPitch = 256;
    const UINT bx = w / 4u, by = h / 4u;
    const D3D12_BOX box{ bx, by, 0, bx + 64u, by + 64u, 1 };
    cl->CopyTextureRegion(&dc, 0, 0, 0, &sc, &box);
    if (FAILED(cl->Close())) { return; }
    ID3D12CommandList* ls[1] = { cl.Get() };
    cq->ExecuteCommandLists(1, ls);
    if (FAILED(cq->Signal(fe.Get(), 1))) { return; }
    if (fe->GetCompletedValue() < 1) {
        HANDLE ev = CreateEventW(nullptr, FALSE, FALSE, nullptr);
        if (ev != nullptr) {
            (void)fe->SetEventOnCompletion(1, ev);
            (void)WaitForSingleObject(ev, 200);
            CloseHandle(ev);
        }
    }
    void* mp = nullptr;
    if (SUCCEEDED(rb->Map(0, nullptr, &mp)) && mp != nullptr) {
        const uint32_t* u = static_cast<const uint32_t*>(mp);
        uint32_t nz = 0u, mx = 0u;
        for (uint32_t i = 0u; i < 64u * 64u; ++i) {
            const uint32_t v = u[i];
            if (v != 0u) { ++nz; }
            const int32_t hi = static_cast<int32_t>(v >> 16);
            const uint32_t a = static_cast<uint32_t>(hi < 0 ? -hi : hi);
            if (a > mx) { mx = a; }
        }
        char b[192];
        std::snprintf(b, sizeof(b), "diag src %s: fmt=%u %ux%u block nonzero=%u/4096 maxabs=%u",
                      tag, static_cast<unsigned>(fmt), w, h, nz, mx);
        dbg(b);
        rb->Unmap(0, nullptr);
    }
}

}  // namespace xm_tx
#endif  // _WIN32
