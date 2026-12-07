// ============================================================================
//  mgpu_xessmfg / src / runtime / producer_dll_win.cpp   （Windows 专用，自有实现）
//
//  游戏侧 fakerFG.dll（同时作 dxgi.dll / nvngx_dlssg.dll 别名）：
//   · 转发 DXGI 工厂创建到系统真实 dxgi.dll（供游戏正常建 swapchain）。
//   · NVSDK_NGX_* 导出来自 dlssg_provider_win.cpp（同 DLL 内）。
//   · 环/限帧/marker 的注入（把游戏 swapchain 换成 ProxySwapChain、Present 钩子里跑
//     ProducerLimiter）是最后的集成步：需在真机上按 DXGI 工厂/Present 钩子完成。
//
//  ⚠ 仅 _WIN32。当前为“可编译导出骨架”：DXGI 转发 + NVSDK 导出就绪，注入钩子待接。
// ============================================================================
#ifdef _WIN32
#ifndef NOMINMAX
#define NOMINMAX
#endif
#include <windows.h>
#include <cstdint>

namespace {
HMODULE real_dxgi() {
    static HMODULE m = LoadLibraryW(L"C:\\Windows\\System32\\dxgi.dll");
    return m;
}
template <class F> F proc(const char* n) { HMODULE m = real_dxgi(); return m ? reinterpret_cast<F>(GetProcAddress(m, n)) : nullptr; }
}  // namespace

extern "C" void mgpu_dxgi_hook_install(void);   // dxgi_hook_win.cpp
extern "C" void mgpu_shim_install_hooks_once(void);   // __cdecl；ngx_exports_win.cpp

extern "C" {

__declspec(dllexport) HRESULT WINAPI CreateDXGIFactory(REFIID riid, void** ppFactory) {
    using F = HRESULT(WINAPI*)(REFIID, void**);
    auto f = proc<F>("CreateDXGIFactory");
    const HRESULT hr = f ? f(riid, ppFactory) : E_FAIL;
    if (SUCCEEDED(hr)) { mgpu_dxgi_hook_install(); mgpu_shim_install_hooks_once(); }
    return hr;
}
__declspec(dllexport) HRESULT WINAPI CreateDXGIFactory1(REFIID riid, void** ppFactory) {
    using F = HRESULT(WINAPI*)(REFIID, void**);
    auto f = proc<F>("CreateDXGIFactory1");
    const HRESULT hr = f ? f(riid, ppFactory) : E_FAIL;
    if (SUCCEEDED(hr)) { mgpu_dxgi_hook_install(); mgpu_shim_install_hooks_once(); }
    return hr;
}
__declspec(dllexport) HRESULT WINAPI CreateDXGIFactory2(UINT flags, REFIID riid, void** ppFactory) {
    using F = HRESULT(WINAPI*)(UINT, REFIID, void**);
    auto f = proc<F>("CreateDXGIFactory2");
    const HRESULT hr = f ? f(flags, riid, ppFactory) : E_FAIL;
    if (SUCCEEDED(hr)) { mgpu_dxgi_hook_install(); mgpu_shim_install_hooks_once(); }
    return hr;
}

}  // extern "C"

BOOL WINAPI DllMain(HINSTANCE, DWORD, LPVOID) { return TRUE; }
#endif  // _WIN32
