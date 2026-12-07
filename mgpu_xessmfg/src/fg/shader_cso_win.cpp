// ============================================================================
//  mgpu_xessmfg / src / fg / shader_cso_win.cpp   （Windows，P3-1/P3-3）
//
//  CSO 加载 + PSO 创建。**发布路径没有 D3DCompile**。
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
#include <cstdlib>
#include <cstring>
#include <cwchar>

#include "mgpu/fg/shader_cso.h"

namespace mgpu::fg {
namespace {

bool read_file(const char* path, void** out, size_t* out_size) {
    if (path == nullptr || out == nullptr || out_size == nullptr) { return false; }
    std::FILE* f = std::fopen(path, "rb");
    if (f == nullptr) { return false; }
    std::fseek(f, 0, SEEK_END);
    const long n = std::ftell(f);
    std::fseek(f, 0, SEEK_SET);
    if (n <= 0) { std::fclose(f); return false; }
    void* buf = std::malloc(static_cast<size_t>(n));
    if (buf == nullptr) { std::fclose(f); return false; }
    const size_t got = std::fread(buf, 1, static_cast<size_t>(n), f);
    std::fclose(f);
    if (got != static_cast<size_t>(n)) { std::free(buf); return false; }
    *out = buf;
    *out_size = got;
    return true;
}

bool exe_dir(wchar_t* out, size_t cap) {
    if (out == nullptr || cap == 0) { return false; }
    wchar_t p[MAX_PATH]{};
    if (GetModuleFileNameW(nullptr, p, MAX_PATH) == 0) { return false; }
    wchar_t* slash = wcsrchr(p, L'\\');
    if (slash == nullptr) { return false; }
    slash[1] = L'\0';
    wcsncpy_s(out, cap, p, _TRUNCATE);
    return true;
}

}  // namespace

bool cso_load(const char* name, void** out_data, size_t* out_size) {
    if (name == nullptr || out_data == nullptr || out_size == nullptr) { return false; }
    char path[1024];

    // 1) MGPU_CSO_DIR（部署/调试显式指定）
    if (const char* dir = std::getenv("MGPU_CSO_DIR")) {
        std::snprintf(path, sizeof(path), "%s\\%s.cso", dir, name);
        if (read_file(path, out_data, out_size)) { return true; }
        std::snprintf(path, sizeof(path), "%s/%s.cso", dir, name);
        if (read_file(path, out_data, out_size)) { return true; }
    }
    // 2) exe 目录/shaders
    wchar_t wdir[MAX_PATH]{};
    if (exe_dir(wdir, MAX_PATH)) {
        char dir[MAX_PATH * 3]{};
        WideCharToMultiByte(CP_UTF8, 0, wdir, -1, dir, sizeof(dir), nullptr, nullptr);
        std::snprintf(path, sizeof(path), "%sshaders\\%s.cso", dir, name);
        if (read_file(path, out_data, out_size)) { return true; }
        std::snprintf(path, sizeof(path), "%sshaders/%s.cso", dir, name);
        if (read_file(path, out_data, out_size)) { return true; }
    }
    // 3) 当前目录/shaders
    std::snprintf(path, sizeof(path), "shaders\\%s.cso", name);
    if (read_file(path, out_data, out_size)) { return true; }
    std::snprintf(path, sizeof(path), "shaders/%s.cso", name);
    return read_file(path, out_data, out_size);
}

void cso_free(void* data) { std::free(data); }

bool pso_from_cso_or_dev(void* device, void* root_signature, const char* name,
                         const char* source_path, const char* entry,
                         void** out_pso, const char** out_how) {
    if (device == nullptr || root_signature == nullptr || name == nullptr ||
        out_pso == nullptr) {
        return false;
    }
    auto* dev = static_cast<ID3D12Device*>(device);
    *out_pso = nullptr;

    // ① 构建期 CSO（发布路径）
    void* data = nullptr;
    size_t size = 0;
    if (cso_load(name, &data, &size)) {
        D3D12_COMPUTE_PIPELINE_STATE_DESC pd{};
        pd.pRootSignature = static_cast<ID3D12RootSignature*>(root_signature);
        pd.CS = { data, size };
        const HRESULT hr = dev->CreateComputePipelineState(&pd, IID_PPV_ARGS(
            reinterpret_cast<ID3D12PipelineState**>(out_pso)));
        cso_free(data);
        if (SUCCEEDED(hr)) {
            if (out_how != nullptr) { *out_how = "cso"; }
            return true;
        }
        std::printf("[cso] %s.cso rejected by driver (hr=%08lx)\n", name,
                    static_cast<unsigned long>(hr));
    }

    // ② 开发回退（必须显式开启；发布不设）
    (void)entry;
    const char* dev_flag = std::getenv("MGPU_DEV_D3DCOMPILE");
    const bool dev_on = (dev_flag != nullptr) &&
                        (dev_flag[0] != '0') && (dev_flag[0] != '\0');
    if (!dev_on || source_path == nullptr) {
        std::printf("[cso] %s.cso missing and dev compile off -> effect disabled\n", name);
        return false;
    }
    void* src = nullptr;
    size_t src_size = 0;
    if (!read_file(source_path, &src, &src_size)) {
        std::printf("[cso] dev source missing: %s\n", source_path);
        return false;
    }
    Microsoft::WRL::ComPtr<ID3DBlob> cs, err;
    const HRESULT hr = D3DCompile(src, src_size, source_path, nullptr, nullptr,
                                  "main", "cs_5_0", 0, 0, &cs, &err);
    cso_free(src);
    if (FAILED(hr) || !cs) {
        if (err) {
            std::printf("[cso] dev compile failed (%s): %s\n", source_path,
                        static_cast<const char*>(err->GetBufferPointer()));
        }
        return false;
    }
    D3D12_COMPUTE_PIPELINE_STATE_DESC pd{};
    pd.pRootSignature = static_cast<ID3D12RootSignature*>(root_signature);
    pd.CS = { cs->GetBufferPointer(), cs->GetBufferSize() };
    if (FAILED(dev->CreateComputePipelineState(
            &pd, IID_PPV_ARGS(reinterpret_cast<ID3D12PipelineState**>(out_pso))))) {
        return false;
    }
    if (out_how != nullptr) { *out_how = "dev"; }
    std::printf("[cso] %s: DEV D3DCompile path (not for release)\n", name);
    return true;
}

void pso_release(void* pso) {
    if (pso != nullptr) { static_cast<ID3D12PipelineState*>(pso)->Release(); }
}

}  // namespace mgpu::fg
#endif  // _WIN32
