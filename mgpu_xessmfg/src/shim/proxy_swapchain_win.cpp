// ============================================================================
//  mgpu_xessmfg / src / shim / proxy_swapchain_win.cpp   （Windows 专用，自有实现）
// ============================================================================
#include "mgpu/shim/proxy_swapchain.h"
#ifdef _WIN32

namespace mgpu::fg {

ProxySwapChain::ProxySwapChain(IDXGISwapChain* inner, IPresentHook* hook)
    : inner_(inner), hook_(hook) {}

ProxySwapChain::~ProxySwapChain() = default;

template <class I>
HRESULT ProxySwapChain::get_inner(Microsoft::WRL::ComPtr<I>& c) {
    if (c) return S_OK;
    if (!inner_) return E_FAIL;
    return inner_->QueryInterface(IID_PPV_ARGS(c.GetAddressOf()));
}

HRESULT ProxySwapChain::QueryInterface(REFIID riid, void** ppv) {
    if (!ppv) return E_POINTER;
    *ppv = nullptr;
    if (riid == __uuidof(IUnknown) ||
        riid == __uuidof(IDXGISwapChain) ||
        riid == __uuidof(IDXGISwapChain1) ||
        riid == __uuidof(IDXGISwapChain2) ||
        riid == __uuidof(IDXGISwapChain3) ||
        riid == __uuidof(IDXGISwapChain4)) {
        AddRef();
        *ppv = static_cast<IDXGISwapChain4*>(this);
        return S_OK;
    }
    if (inner_) return inner_->QueryInterface(riid, ppv);
    return E_NOINTERFACE;
}

ULONG ProxySwapChain::AddRef() { return ++ref_; }
ULONG ProxySwapChain::Release() {
    const ULONG r = --ref_;
    if (r == 0) delete this;
    return r;
}

// ---- IDXGISwapChain ----
HRESULT ProxySwapChain::SetPrivateData(REFGUID g, UINT n, const void* p) {
    return inner_ ? inner_->SetPrivateData(g, n, p) : E_FAIL;
}
HRESULT ProxySwapChain::SetPrivateDataInterface(REFGUID g, const IUnknown* u) {
    return inner_ ? inner_->SetPrivateDataInterface(g, u) : E_FAIL;
}
HRESULT ProxySwapChain::GetPrivateData(REFGUID g, UINT* n, void* p) {
    return inner_ ? inner_->GetPrivateData(g, n, p) : E_FAIL;
}
HRESULT ProxySwapChain::GetParent(REFIID riid, void** ppv) {
    return inner_ ? inner_->GetParent(riid, ppv) : E_FAIL;
}
HRESULT ProxySwapChain::GetDevice(REFIID riid, void** ppv) {
    return inner_ ? inner_->GetDevice(riid, ppv) : E_FAIL;
}
HRESULT ProxySwapChain::Present(UINT sync, UINT flags) {
    if (hook_) hook_->on_before_present(sync, flags);
    return inner_ ? inner_->Present(sync, flags) : E_FAIL;
}
HRESULT ProxySwapChain::GetBuffer(UINT i, REFIID riid, void** ppv) {
    return inner_ ? inner_->GetBuffer(i, riid, ppv) : E_FAIL;
}
HRESULT ProxySwapChain::SetFullscreenState(BOOL fs, IDXGIOutput* o) {
    return inner_ ? inner_->SetFullscreenState(fs, o) : E_FAIL;
}
HRESULT ProxySwapChain::GetFullscreenState(BOOL* fs, IDXGIOutput** o) {
    return inner_ ? inner_->GetFullscreenState(fs, o) : E_FAIL;
}
HRESULT ProxySwapChain::GetDesc(DXGI_SWAP_CHAIN_DESC* d) {
    return inner_ ? inner_->GetDesc(d) : E_FAIL;
}
HRESULT ProxySwapChain::ResizeBuffers(UINT n, UINT w, UINT h, DXGI_FORMAT f, UINT fl) {
    return inner_ ? inner_->ResizeBuffers(n, w, h, f, fl) : E_FAIL;
}
HRESULT ProxySwapChain::ResizeTarget(const DXGI_MODE_DESC* m) {
    return inner_ ? inner_->ResizeTarget(m) : E_FAIL;
}
HRESULT ProxySwapChain::GetContainingOutput(IDXGIOutput** o) {
    return inner_ ? inner_->GetContainingOutput(o) : E_FAIL;
}
HRESULT ProxySwapChain::GetFrameStatistics(DXGI_FRAME_STATISTICS* s) {
    return inner_ ? inner_->GetFrameStatistics(s) : E_FAIL;
}
HRESULT ProxySwapChain::GetLastPresentCount(UINT* c) {
    return inner_ ? inner_->GetLastPresentCount(c) : E_FAIL;
}

// ---- IDXGISwapChain1 ----
HRESULT ProxySwapChain::GetDesc1(DXGI_SWAP_CHAIN_DESC1* d) {
    HRESULT hr = get_inner(inner1_); if (FAILED(hr)) return hr;
    return inner1_->GetDesc1(d);
}
HRESULT ProxySwapChain::GetFullscreenDesc(DXGI_SWAP_CHAIN_FULLSCREEN_DESC* d) {
    HRESULT hr = get_inner(inner1_); if (FAILED(hr)) return hr;
    return inner1_->GetFullscreenDesc(d);
}
HRESULT ProxySwapChain::GetHwnd(HWND* w) {
    HRESULT hr = get_inner(inner1_); if (FAILED(hr)) return hr;
    return inner1_->GetHwnd(w);
}
HRESULT ProxySwapChain::GetCoreWindow(REFIID riid, void** ppv) {
    HRESULT hr = get_inner(inner1_); if (FAILED(hr)) return hr;
    return inner1_->GetCoreWindow(riid, ppv);
}
HRESULT ProxySwapChain::Present1(UINT sync, UINT flags, const DXGI_PRESENT_PARAMETERS* p) {
    if (hook_) hook_->on_before_present(sync, flags);
    HRESULT hr = get_inner(inner1_); if (FAILED(hr)) return hr;
    return inner1_->Present1(sync, flags, p);
}
BOOL ProxySwapChain::IsTemporaryMonoSupported() {
    if (FAILED(get_inner(inner1_))) return FALSE;
    return inner1_->IsTemporaryMonoSupported();
}
HRESULT ProxySwapChain::GetRestrictToOutput(IDXGIOutput** o) {
    HRESULT hr = get_inner(inner1_); if (FAILED(hr)) return hr;
    return inner1_->GetRestrictToOutput(o);
}
HRESULT ProxySwapChain::SetBackgroundColor(const DXGI_RGBA* c) {
    HRESULT hr = get_inner(inner1_); if (FAILED(hr)) return hr;
    return inner1_->SetBackgroundColor(c);
}
HRESULT ProxySwapChain::GetBackgroundColor(DXGI_RGBA* c) {
    HRESULT hr = get_inner(inner1_); if (FAILED(hr)) return hr;
    return inner1_->GetBackgroundColor(c);
}
HRESULT ProxySwapChain::SetRotation(DXGI_MODE_ROTATION r) {
    HRESULT hr = get_inner(inner1_); if (FAILED(hr)) return hr;
    return inner1_->SetRotation(r);
}
HRESULT ProxySwapChain::GetRotation(DXGI_MODE_ROTATION* r) {
    HRESULT hr = get_inner(inner1_); if (FAILED(hr)) return hr;
    return inner1_->GetRotation(r);
}

// ---- IDXGISwapChain2 ----
HRESULT ProxySwapChain::SetSourceSize(UINT w, UINT h) {
    HRESULT hr = get_inner(inner2_); if (FAILED(hr)) return hr;
    return inner2_->SetSourceSize(w, h);
}
HRESULT ProxySwapChain::GetSourceSize(UINT* w, UINT* h) {
    HRESULT hr = get_inner(inner2_); if (FAILED(hr)) return hr;
    return inner2_->GetSourceSize(w, h);
}
HRESULT ProxySwapChain::SetMaximumFrameLatency(UINT n) {
    HRESULT hr = get_inner(inner2_); if (FAILED(hr)) return hr;
    return inner2_->SetMaximumFrameLatency(n);
}
HRESULT ProxySwapChain::GetMaximumFrameLatency(UINT* n) {
    HRESULT hr = get_inner(inner2_); if (FAILED(hr)) return hr;
    return inner2_->GetMaximumFrameLatency(n);
}
HANDLE ProxySwapChain::GetFrameLatencyWaitableObject() {
    if (FAILED(get_inner(inner2_))) return nullptr;
    return inner2_->GetFrameLatencyWaitableObject();
}
HRESULT ProxySwapChain::SetMatrixTransform(const DXGI_MATRIX_3X2_F* m) {
    HRESULT hr = get_inner(inner2_); if (FAILED(hr)) return hr;
    return inner2_->SetMatrixTransform(m);
}
HRESULT ProxySwapChain::GetMatrixTransform(DXGI_MATRIX_3X2_F* m) {
    HRESULT hr = get_inner(inner2_); if (FAILED(hr)) return hr;
    return inner2_->GetMatrixTransform(m);
}

// ---- IDXGISwapChain3 ----
UINT ProxySwapChain::GetCurrentBackBufferIndex() {
    if (FAILED(get_inner(inner3_))) return 0u;
    return inner3_->GetCurrentBackBufferIndex();
}
HRESULT ProxySwapChain::CheckColorSpaceSupport(DXGI_COLOR_SPACE_TYPE t, UINT* s) {
    HRESULT hr = get_inner(inner3_); if (FAILED(hr)) return hr;
    return inner3_->CheckColorSpaceSupport(t, s);
}
HRESULT ProxySwapChain::SetColorSpace1(DXGI_COLOR_SPACE_TYPE t) {
    HRESULT hr = get_inner(inner3_); if (FAILED(hr)) return hr;
    return inner3_->SetColorSpace1(t);
}
HRESULT ProxySwapChain::ResizeBuffers1(UINT n, UINT w, UINT h, DXGI_FORMAT f, UINT fl,
                                       const UINT* mask, IUnknown* const* queues) {
    HRESULT hr = get_inner(inner3_); if (FAILED(hr)) return hr;
    return inner3_->ResizeBuffers1(n, w, h, f, fl, mask, queues);
}

// ---- IDXGISwapChain4 ----
HRESULT ProxySwapChain::SetHDRMetaData(DXGI_HDR_METADATA_TYPE t, UINT n, void* p) {
    HRESULT hr = get_inner(inner4_); if (FAILED(hr)) return hr;
    return inner4_->SetHDRMetaData(t, n, p);
}

}  // namespace mgpu::fg
#endif  // _WIN32
