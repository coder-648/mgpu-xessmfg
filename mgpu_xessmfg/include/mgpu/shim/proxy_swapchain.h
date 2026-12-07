// ============================================================================
//  mgpu_xessmfg / shim / proxy_swapchain.h   （Windows 专用，自有实现）
//
//  IDXGISwapChain4 代理：完整转发到真实 swapchain；Present/Present1 在转发前触发
//  生产者钩子（IPresentHook::on_before_present）。游戏拿到的是本代理，因此所有版本的
//  Present 都被拦截（不会因 QI 到高版本而绕过）。
//
//  ⚠ 仅 _WIN32；需 dxgi1_6.h。真实 swapchain 由调用方注入（inner）。
// ============================================================================
#pragma once
#ifdef _WIN32
#include <windows.h>
#include <dxgi1_6.h>
#include <wrl/client.h>
#include <atomic>

namespace mgpu::fg {

class IPresentHook {
public:
    virtual ~IPresentHook() = default;
    // 每次 Present 转发前调用（生产者在此做 credit 等待 / 时间戳标记）。
    virtual void on_before_present(UINT sync_interval, UINT flags) = 0;
};

class ProxySwapChain : public IDXGISwapChain4 {
public:
    explicit ProxySwapChain(IDXGISwapChain* inner, IPresentHook* hook);
    ~ProxySwapChain();

    // IUnknown
    HRESULT STDMETHODCALLTYPE QueryInterface(REFIID riid, void** ppv) override;
    ULONG   STDMETHODCALLTYPE AddRef() override;
    ULONG   STDMETHODCALLTYPE Release() override;

    // IDXGISwapChain
    HRESULT STDMETHODCALLTYPE SetPrivateData(REFGUID, UINT, const void*) override;
    HRESULT STDMETHODCALLTYPE SetPrivateDataInterface(REFGUID, const IUnknown*) override;
    HRESULT STDMETHODCALLTYPE GetPrivateData(REFGUID, UINT*, void*) override;
    HRESULT STDMETHODCALLTYPE GetParent(REFIID, void**) override;
    HRESULT STDMETHODCALLTYPE GetDevice(REFIID, void**) override;
    HRESULT STDMETHODCALLTYPE Present(UINT, UINT) override;
    HRESULT STDMETHODCALLTYPE GetBuffer(UINT, REFIID, void**) override;
    HRESULT STDMETHODCALLTYPE SetFullscreenState(BOOL, IDXGIOutput*) override;
    HRESULT STDMETHODCALLTYPE GetFullscreenState(BOOL*, IDXGIOutput**) override;
    HRESULT STDMETHODCALLTYPE GetDesc(DXGI_SWAP_CHAIN_DESC*) override;
    HRESULT STDMETHODCALLTYPE ResizeBuffers(UINT, UINT, UINT, DXGI_FORMAT, UINT) override;
    HRESULT STDMETHODCALLTYPE ResizeTarget(const DXGI_MODE_DESC*) override;
    HRESULT STDMETHODCALLTYPE GetContainingOutput(IDXGIOutput**) override;
    HRESULT STDMETHODCALLTYPE GetFrameStatistics(DXGI_FRAME_STATISTICS*) override;
    HRESULT STDMETHODCALLTYPE GetLastPresentCount(UINT*) override;

    // IDXGISwapChain1
    HRESULT STDMETHODCALLTYPE GetDesc1(DXGI_SWAP_CHAIN_DESC1*) override;
    HRESULT STDMETHODCALLTYPE GetFullscreenDesc(DXGI_SWAP_CHAIN_FULLSCREEN_DESC*) override;
    HRESULT STDMETHODCALLTYPE GetHwnd(HWND*) override;
    HRESULT STDMETHODCALLTYPE GetCoreWindow(REFIID, void**) override;
    HRESULT STDMETHODCALLTYPE Present1(UINT, UINT, const DXGI_PRESENT_PARAMETERS*) override;
    BOOL    STDMETHODCALLTYPE IsTemporaryMonoSupported() override;
    HRESULT STDMETHODCALLTYPE GetRestrictToOutput(IDXGIOutput**) override;
    HRESULT STDMETHODCALLTYPE SetBackgroundColor(const DXGI_RGBA*) override;
    HRESULT STDMETHODCALLTYPE GetBackgroundColor(DXGI_RGBA*) override;
    HRESULT STDMETHODCALLTYPE SetRotation(DXGI_MODE_ROTATION) override;
    HRESULT STDMETHODCALLTYPE GetRotation(DXGI_MODE_ROTATION*) override;

    // IDXGISwapChain2
    HRESULT STDMETHODCALLTYPE SetSourceSize(UINT, UINT) override;
    HRESULT STDMETHODCALLTYPE GetSourceSize(UINT*, UINT*) override;
    HRESULT STDMETHODCALLTYPE SetMaximumFrameLatency(UINT) override;
    HRESULT STDMETHODCALLTYPE GetMaximumFrameLatency(UINT*) override;
    HANDLE  STDMETHODCALLTYPE GetFrameLatencyWaitableObject() override;
    HRESULT STDMETHODCALLTYPE SetMatrixTransform(const DXGI_MATRIX_3X2_F*) override;
    HRESULT STDMETHODCALLTYPE GetMatrixTransform(DXGI_MATRIX_3X2_F*) override;

    // IDXGISwapChain3
    UINT    STDMETHODCALLTYPE GetCurrentBackBufferIndex() override;
    HRESULT STDMETHODCALLTYPE CheckColorSpaceSupport(DXGI_COLOR_SPACE_TYPE, UINT*) override;
    HRESULT STDMETHODCALLTYPE SetColorSpace1(DXGI_COLOR_SPACE_TYPE) override;
    HRESULT STDMETHODCALLTYPE ResizeBuffers1(UINT, UINT, UINT, DXGI_FORMAT, UINT,
                                             const UINT*, IUnknown* const*) override;

    // IDXGISwapChain4
    HRESULT STDMETHODCALLTYPE SetHDRMetaData(DXGI_HDR_METADATA_TYPE, UINT, void*) override;

private:
    template <class I> HRESULT get_inner(Microsoft::WRL::ComPtr<I>& c);

    std::atomic<ULONG> ref_{ 1 };
    Microsoft::WRL::ComPtr<IDXGISwapChain>  inner_;
    Microsoft::WRL::ComPtr<IDXGISwapChain1> inner1_;
    Microsoft::WRL::ComPtr<IDXGISwapChain2> inner2_;
    Microsoft::WRL::ComPtr<IDXGISwapChain3> inner3_;
    Microsoft::WRL::ComPtr<IDXGISwapChain4> inner4_;
    IPresentHook* hook_ = nullptr;
};

}  // namespace mgpu::fg
#endif  // _WIN32
