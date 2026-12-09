// ============================================================================
//  mgpu_xessmfg / src / transport / wgc_capture_win.cpp   （Windows 专用，自有实现）
// ============================================================================
#include "mgpu/transport/wgc_capture.h"
#include "mgpu/fg/marker_read.h"
#ifdef _WIN32

#include <windows.h>
#include <d3d11.h>
#include <dxgi1_2.h>
#include <wrl/client.h>
#include <vector>
#include <memory>
#include <chrono>
#include <cstdio>
#include <cstdlib>
#include <winrt/base.h>
#include <winrt/Windows.Foundation.h>
#include <winrt/Windows.Graphics.Capture.h>
#include <winrt/Windows.Graphics.DirectX.h>
#include <winrt/Windows.Graphics.DirectX.Direct3D11.h>
#include <windows.graphics.capture.interop.h>
#include <windows.graphics.directx.direct3d11.interop.h>
#include "mgpu/proto/marker.h"

namespace mgpu::fg {

namespace {
using Microsoft::WRL::ComPtr;
namespace WGC = winrt::Windows::Graphics::Capture;
namespace WDX = winrt::Windows::Graphics::DirectX;
namespace WD3D = winrt::Windows::Graphics::DirectX::Direct3D11;

WGC::GraphicsCaptureItem item_for_window(HWND hwnd) {
    auto interop = winrt::get_activation_factory<WGC::GraphicsCaptureItem,
                                                 IGraphicsCaptureItemInterop>();
    WGC::GraphicsCaptureItem item{ nullptr };
    winrt::check_hresult(interop->CreateForWindow(
        hwnd, winrt::guid_of<WGC::GraphicsCaptureItem>(), winrt::put_abi(item)));
    return item;
}

WGC::GraphicsCaptureItem item_for_monitor(HWND hwnd) {
    auto interop = winrt::get_activation_factory<WGC::GraphicsCaptureItem,
                                                 IGraphicsCaptureItemInterop>();
    WGC::GraphicsCaptureItem item{ nullptr };
    const HMONITOR mon = MonitorFromWindow(hwnd, MONITOR_DEFAULTTOPRIMARY);
    winrt::check_hresult(interop->CreateForMonitor(
        mon, winrt::guid_of<WGC::GraphicsCaptureItem>(), winrt::put_abi(item)));
    return item;
}
}  // namespace

struct WgcCapture::Impl {
    ComPtr<ID3D11Device>        device;
    ComPtr<ID3D11DeviceContext> ctx;
    WGC::GraphicsCaptureItem    item{ nullptr };
    WGC::Direct3D11CaptureFramePool pool{ nullptr };
    WGC::GraphicsCaptureSession session{ nullptr };
    uint32_t width = 0, height = 0;
    DXGI_FORMAT fmt = DXGI_FORMAT_R16G16B16A16_FLOAT;   // 与 FP16 scRGB 的 frame pool 一致
    std::vector<ComPtr<ID3D11Texture2D>> ring;
    uint32_t ring_i = 0;
    ComPtr<ID3D11Texture2D> patch;     // GPU 4x4 区域
    ComPtr<ID3D11Texture2D> staging;   // CPU 读回
    bool inited = false;
};

WgcCapture::WgcCapture() : impl_(std::make_unique<Impl>()) {}
WgcCapture::~WgcCapture() { shutdown(); }

void WgcCapture::shutdown() {
    if (!impl_) return;
    try {
        if (impl_->session) { impl_->session.Close(); impl_->session = nullptr; }
        if (impl_->pool)    { impl_->pool.Close();    impl_->pool = nullptr; }
    } catch (...) {}
    impl_->ring.clear();
    impl_->patch.Reset();
    impl_->staging.Reset();
    impl_->ctx.Reset();
    impl_->device.Reset();
    impl_->inited = false;
}

bool WgcCapture::init(HWND hwnd, ID3D11Device* device, uint32_t buffers) {
    if (hwnd == nullptr || device == nullptr) return false;
    try { winrt::init_apartment(winrt::apartment_type::multi_threaded); } catch (...) {}
    if (buffers == 0u) buffers = 4u;

    impl_->device = device;
    device->GetImmediateContext(&impl_->ctx);
    if (!impl_->ctx) return false;

    // 捕获对象：窗口（默认）或显示器（MGPU_CAPTURE_MONITOR=1）。
    // 显示器捕获不受“窗口被 overlay 完全遮挡 → DWM 不做合成 → WGC 降频”的影响；
    // 代价是拿到的是合成后的桌面，可能出现重复帧（画质/插值输入变差）。
    {
        const char* ms = std::getenv("MGPU_CAPTURE_MONITOR");
        const bool cap_mon = (ms != nullptr && ms[0] == '1');
        bool got = false;
        if (cap_mon) {
            try { impl_->item = item_for_monitor(hwnd); got = impl_->item != nullptr; }
            catch (...) { got = false; }
        }
        if (!got) { impl_->item = item_for_window(hwnd); }
        std::printf("[wgc] capture item = %s\n", (got ? "monitor" : "window"));
        std::fflush(stdout);
    }
    const auto size = impl_->item.Size();
    impl_->width  = static_cast<uint32_t>(size.Width);
    impl_->height = static_cast<uint32_t>(size.Height);
    if (impl_->width == 0u || impl_->height == 0u) return false;

    // ID3D11Device -> WinRT IDirect3DDevice
    ComPtr<IDXGIDevice> dxgi;
    if (FAILED(device->QueryInterface(IID_PPV_ARGS(&dxgi)))) return false;
    winrt::com_ptr<::IInspectable> inspectable;
    if (FAILED(CreateDirect3D11DeviceFromDXGIDevice(dxgi.Get(), inspectable.put()))) return false;
    const auto directDevice = inspectable.as<WD3D::IDirect3DDevice>();

    impl_->pool = WGC::Direct3D11CaptureFramePool::CreateFreeThreaded(
        // 与老消费者一致用 **FP16 scRGB**（线性光，1.0 = 80 nits）：
        //   · BGRA8 是编码后的 SDR，HDR 桌面上 WGC 会做一次 tone-map，颜色会发灰；
        //   · FP16 拿到的就是线性值，SDR/HDR 两种链都由 colour_convert 的 Mode 决定。
        directDevice, WDX::DirectXPixelFormat::R16G16B16A16Float,
        static_cast<int32_t>(buffers), size);
    impl_->session = impl_->pool.CreateCaptureSession(impl_->item);
    impl_->session.IsCursorCaptureEnabled(false);
    // Win11 22H2+：边框与“附带其它窗口”都不要（会进入颜色，且增加工作量）。
    try { impl_->session.IsBorderRequired(false); } catch (...) {}
    try { impl_->session.IncludeSecondaryWindows(false); } catch (...) {}
    // ★ WGC 的投递节流：MinUpdateInterval 默认是“一个合成间隔”（~16.6ms → ≤60fps，
    //   合成器忙时更低），这是“WGC 抓到 45fps 而游戏 74fps”的根因。
    //   设 0 取消节流；个别 OS 只接受 1ms 回退，读回实际值确认。
    {
        bool ok = false;
        try {
            impl_->session.MinUpdateInterval(std::chrono::milliseconds(0));
            ok = true;
        } catch (...) { ok = false; }
        long long applied_ms = -1;
        try {
            applied_ms = std::chrono::duration_cast<std::chrono::milliseconds>(
                             impl_->session.MinUpdateInterval()).count();
        } catch (...) {}
        std::printf("[wgc] MinUpdateInterval zero %s (applied=%lldms)\n",
                    ok ? "accepted" : "REJECTED", applied_ms);
        std::fflush(stdout);
    }
    impl_->session.StartCapture();

    // 颜色环纹理
    D3D11_TEXTURE2D_DESC td{};
    td.Width = impl_->width; td.Height = impl_->height; td.MipLevels = 1; td.ArraySize = 1;
    td.Format = impl_->fmt; td.SampleDesc.Count = 1;
    td.Usage = D3D11_USAGE_DEFAULT; td.BindFlags = D3D11_BIND_SHADER_RESOURCE;
    impl_->ring.resize(buffers);
    for (auto& t : impl_->ring) {
        if (FAILED(device->CreateTexture2D(&td, nullptr, t.GetAddressOf()))) return false;
    }

    // marker patch（GPU）+ 读回 staging
    D3D11_TEXTURE2D_DESC mp{};
    mp.Width = kMarkerRect.w; mp.Height = kMarkerRect.h;
    mp.MipLevels = 1; mp.ArraySize = 1; mp.Format = impl_->fmt; mp.SampleDesc.Count = 1;
    mp.Usage = D3D11_USAGE_DEFAULT; mp.BindFlags = 0;
    if (FAILED(device->CreateTexture2D(&mp, nullptr, impl_->patch.GetAddressOf()))) return false;
    mp.Usage = D3D11_USAGE_STAGING; mp.BindFlags = 0; mp.CPUAccessFlags = D3D11_CPU_ACCESS_READ;
    if (FAILED(device->CreateTexture2D(&mp, nullptr, impl_->staging.GetAddressOf()))) return false;

    impl_->ring_i = 0;
    impl_->inited = true;
    return true;
}

uint32_t WgcCapture::width() const { return impl_ ? impl_->width : 0u; }
uint32_t WgcCapture::height() const { return impl_ ? impl_->height : 0u; }

bool WgcCapture::next(FrameArrival& out) {
    if (!impl_ || !impl_->inited) return false;
    auto frame = impl_->pool.TryGetNextFrame();
    if (!frame) return false;

    const auto surface = frame.Surface();
    Microsoft::WRL::ComPtr<::Windows::Graphics::DirectX::Direct3D11::IDirect3DDxgiInterfaceAccess> access;
    if (FAILED(winrt::get_unknown(surface)->QueryInterface(IID_PPV_ARGS(&access)))) {
        frame.Close();
        return false;
    }
    ComPtr<ID3D11Texture2D> tex;
    if (FAILED(access->GetInterface(IID_PPV_ARGS(&tex)))) { frame.Close(); return false; }

    auto& dst = impl_->ring[impl_->ring_i];
    impl_->ctx->CopyResource(dst.Get(), tex.Get());

    // ★ 2026-12-10（平滑度关键）：读 marker 要做 patch->staging 再 **Map(READ)**，
    //   而 Map 会让 CPU 等到前面那个 4K CopyResource 全部完成 —— 真机实测 5~10ms/帧，
    //   整个消费循环的预算就是被它吃掉的（loop: other 的 dr）。
    //   marker 只是诊断（无 marker 时本来就退回"抓取时刻"配对），因此**默认关**：
    //     MGPU_MARKER_READ=0/未设  → 不读（零 stall）
    //     MGPU_MARKER_READ=1      → 每帧读（老的诊断行为）
    //     MGPU_MARKER_READ=N      → 每 N 帧读一次（采样诊断）
    static const int s_marker_every = []() {
        const char* e = std::getenv("MGPU_MARKER_READ");
        if (e == nullptr || e[0] == '\0') { return 0; }
        const int v = std::atoi(e);
        return (v > 0) ? v : 0;
    }();
    static uint32_t s_marker_n = 0u;
    const bool want_marker = (s_marker_every > 0) &&
                             ((s_marker_n++ % static_cast<uint32_t>(s_marker_every)) == 0u);
    MarkerReadResult mr{};
    if (want_marker) {
    // 读 marker：源左上 4x4 -> patch -> staging -> map 首像素 4 字节
    const D3D11_BOX box{ kMarkerRect.x, kMarkerRect.y, 0,
                         kMarkerRect.x + kMarkerRect.w, kMarkerRect.y + kMarkerRect.h, 1 };
    impl_->ctx->CopySubresourceRegion(impl_->patch.Get(), 0, 0, 0, 0, tex.Get(), 0, &box);
    impl_->ctx->CopyResource(impl_->staging.Get(), impl_->patch.Get());

    // P3-6：读整块 4x4 并多数票（个别像素可能被驱动/量化破坏）。
    D3D11_MAPPED_SUBRESOURCE m{};
    if (SUCCEEDED(impl_->ctx->Map(impl_->staging.Get(), 0, D3D11_MAP_READ, 0, &m))) {
        uint32_t codes[16]{};
        for (uint32_t y = 0; y < kMarkerRect.h; ++y) {
            const uint8_t* row = static_cast<const uint8_t*>(m.pData) +
                                 static_cast<size_t>(y) * m.RowPitch;
            for (uint32_t x = 0; x < kMarkerRect.w; ++x) {
                const uint8_t* p = row + x * 4u;
                codes[y * kMarkerRect.w + x] =
                    marker_from_rgba(MarkerRGBA8{ p[0], p[1], p[2], p[3] });
            }
        }
        mr = marker_read_block(codes);
        impl_->ctx->Unmap(impl_->staging.Get(), 0);
        if (mr.ok) {
            // 伪 marker：纯色/平铺画面会让 16 个像素给出同一个 code（例如 0xFF000000），
            // 多数票照样通过。用“票数要满 + 时间戳要在抓取窗口内”把它剔掉。
            const uint32_t now_ms = static_cast<uint32_t>(GetTickCount64() & kMarkerMsMask);
            if (mr.votes < 15u || marker_ms_diff(mr.qpc_ms, now_ms) > 40u) {
                mr.ok = false;
            }
        }
    }
    }   // end if (want_marker)

    D3D11_TEXTURE2D_DESC td{};
    tex->GetDesc(&td);
    frame.Close();

    if (mr.ok) {
        out.frame_id = mr.frame_id;
        out.qpc_ms   = mr.qpc_ms;
        out.flags    = 0u;
    } else {
        // 没有颜色 marker（默认）：用**抓取时刻**当配对键，消费端按时间窗口配对。
        out.frame_id = 0u;
        out.qpc_ms   = static_cast<uint64_t>(GetTickCount64());
        out.flags    = 1u;   // bit0 = no-marker
    }
    out.width    = td.Width;
    out.height   = td.Height;
    out.native   = dst.Get();     // 借用，下一次覆盖前有效

    impl_->ring_i = (impl_->ring_i + 1u) % static_cast<uint32_t>(impl_->ring.size());
    return true;
}

}  // namespace mgpu::fg
#endif  // _WIN32
