// ============================================================================
//  mgpu_xessmfg / src / transport / wgc_capture_win.cpp   （Windows 专用，自有实现）
// ============================================================================
#include "mgpu/proto/marker_snowflake.h"   // ★ 时空码几何/CRC（一比一对照 lock_frame）
#include <cmath>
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

// ---------------------------------------------------------------------------
// 2026-12-12 \u65f6\u7a7a\u7801\u89e3\u7801\uff08\u4e00\u6bd4\u4e00\u5bf9\u7167 lock_frame 115_marker.inc\uff09
//   \u6bcf\u89d2 6x6 \u5757\u30013x3 \u4e2a 2x2px \u5355\u5143\u683c\uff088 \u6570\u636e\u4f4d + 1 \u53c2\u8003\u683c\uff09\uff0cmin/max \u9608\u503c\u3001XOR 0x5A\u3001\u62fc 32 \u4f4d\u7801\u540e\u6821\u9a8c CRC-8\u3002
//   \u6293\u5e27\u683c\u5f0f\u662f R16G16B16A16_FLOAT \u21d2 8 \u5b57\u8282/\u50cf\u7d20\uff0c\u4eae\u5ea6\u53d6 max(r,g,b)\u3002
// ---------------------------------------------------------------------------
static inline float marker_half_to_f32(uint16_t h) {
    const uint32_t sg = (h >> 15) & 1u;
    const uint32_t e  = (h >> 10) & 0x1Fu;
    const uint32_t mm = h & 0x3FFu;
    float v = 0.0f;
    if (e == 0u) { v = (static_cast<float>(mm) / 1024.0f) * 6.103515625e-5f; }
    else if (e == 31u) { v = 65504.0f; }
    else { v = (1.0f + static_cast<float>(mm) / 1024.0f) * std::pow(2.0f, static_cast<float>(e) - 15.0f); }
    return (sg != 0u) ? -v : v;
}

static bool decode_marker_block(const uint8_t* base, size_t pitch, size_t bpp,
                                uint32_t side, uint32_t cells, uint8_t* out_byte) {
    float luma[mgpu::fg::snow::kMarkerSide][mgpu::fg::snow::kMarkerSide];
    float mn = 1.0e9f, mx = -1.0e9f;
    for (uint32_t y = 0; y < side; ++y) {
        const uint8_t* row = base + static_cast<size_t>(y) * pitch;
        for (uint32_t x = 0; x < side; ++x) {
            const uint8_t* px = row + x * bpp;
            float l = 0.0f;
            if (bpp >= 8u) {
                const float r = marker_half_to_f32(*reinterpret_cast<const uint16_t*>(px));
                const float g = marker_half_to_f32(*reinterpret_cast<const uint16_t*>(px + 2));
                const float b = marker_half_to_f32(*reinterpret_cast<const uint16_t*>(px + 4));
                l = (r > g) ? ((r > b) ? r : b) : ((g > b) ? g : b);
            } else {
                l = static_cast<float>(px[0] > px[1] ? (px[0] > px[2] ? px[0] : px[2])
                                                     : (px[1] > px[2] ? px[1] : px[2])) / 255.0f;
            }
            luma[y][x] = l;
            if (l < mn) { mn = l; }
            if (l > mx) { mx = l; }
        }
    }
    if (mx - mn < 0.02f) { return false; }
    const float thr = 0.5f * (mn + mx);
    uint32_t byte = 0u;
    int ref = -1;
    for (uint32_t cy = 0; cy < cells; ++cy) {
        for (uint32_t cx = 0; cx < cells; ++cx) {
            int ones = 0;
            for (uint32_t dy = 0; dy < 2u; ++dy) {
                for (uint32_t dx = 0; dx < 2u; ++dx) {
                    if (luma[cy * 2u + dy][cx * 2u + dx] > thr) { ++ones; }
                }
            }
            const int v = (ones >= 2) ? 1 : 0;
            const uint32_t idx = cy * cells + cx;
            if (idx < 8u) { byte |= static_cast<uint32_t>(v) << idx; }
            else { ref = v; }
        }
    }
    const int expect_ref = (byte == 0xFFu) ? 0 : 1;
    if (ref >= 0 && ref != expect_ref) { byte ^= 0xFFu; }
    *out_byte = static_cast<uint8_t>(byte ^ 0x5Au);
    return true;
}

// ★ 2026-12-14：marker 解码统计（验证生产端盖章↔消费端读回真的配对）
static void marker_stat_note(bool ok) {
    static uint64_t s_ok = 0ull, s_fail = 0ull;
    if (ok) { ++s_ok; } else { ++s_fail; }
    if (((s_ok + s_fail) % 300ull) == 0ull) {
        std::printf("[wgc] marker decode: ok=%llu fail=%llu\n",
                    static_cast<unsigned long long>(s_ok),
                    static_cast<unsigned long long>(s_fail));
        std::fflush(stdout);
    }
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
    // ★ 2026-12-12 `MGPU_WGC_LAG1=1`：把最新帧**留到下一轮**再处理（那时它已被合成器
    //   释放），marker 的 Map(READ) 就不再等一整帧；seq 仍然来自**同一帧自己**的 marker，
    //   配对精度不变，只是整体延后一帧。
    WGC::Direct3D11CaptureFrame pend{ nullptr };
    ComPtr<ID3D11Texture2D> pend_tex;
    // ★★ 2026-12-13（**drain_game 14~19ms 的修复**）：借用模式下把 WGC 的帧留到下次
    //   next() 才 Close，使 `FrameArrival.native` 可以直接指向它（省掉一次 4K CopyResource）。
    //   CopyResource 走 D3D11 immediate context，会对 WGC 正在写的帧隐式等 GPU（实测 11.6ms）。
    WGC::Direct3D11CaptureFrame live{ nullptr };   // winrt 对象（与 pend 同型）
    ComPtr<ID3D11Texture2D> live_tex;
    // ★★ 2026-12-13（**marker Map 阻塞 10ms 的修复**）：延迟一帧读 marker。
    //   D3D11 单 immediate context：Map(READ) 会等**所有已提交 GPU 命令**
    //   （上一帧 present copy + FG 插值），实测占 drain_game 的 ~10ms。
    //   真机同样走 WGC + marker，所以这是真瓶颈。做法：
    //     帧 N 到达时只**提交** N 的 marker 拷贝（lpatch→lstage），不 Map；
    //     同时 Map 帧 N-1 的 lstage（早已完成，不阻塞）并输出「N-1 的 tex + N-1 的 marker」
    //     ⇒ 每帧仍读一次 marker（配对精度不变），整体延迟 1 帧。
    //   `MGPU_WGC_LAGMARK=1` 开启（默认关，A/B 用）。
    Microsoft::WRL::ComPtr<ID3D11Texture2D> lpatch[2];
    Microsoft::WRL::ComPtr<ID3D11Texture2D> lstage[2];
    uint32_t lm_i = 0;                 // 本帧写哪个槽
    uint32_t lm_prev_i = 0;            // 上一帧写在哪个槽
    bool     lm_prev_tex_valid = false;
    WGC::Direct3D11CaptureFrame lm_prev{ nullptr };
    Microsoft::WRL::ComPtr<ID3D11Texture2D> lm_prev_tex;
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
        if (!got) {
            // ★ 2026-12-13：**必须接住 winrt 异常** —— 以前这里直接抛到 main 里变成
            //   std::terminate ⇒ 进程以 0xC0000409（__fastfail）静默死掉。
            //   任何"抓不了"的窗口（非顶层/排除捕获/跨会话）都应该只是 init 失败。
            try {
                impl_->item = item_for_window(hwnd);
            } catch (const winrt::hresult_error& e) {
                std::printf("[wgc] CreateForWindow failed hr=0x%08lX hwnd=%p\n",
                            static_cast<unsigned long>(e.code().value),
                            static_cast<void*>(hwnd));
                std::fflush(stdout);
                return false;
            } catch (...) {
                std::printf("[wgc] CreateForWindow threw (unknown) hwnd=%p\n",
                            static_cast<void*>(hwnd));
                std::fflush(stdout);
                return false;
            }
            if (!impl_->item) { return false; }
        }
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

    impl_->pool = nullptr;
    impl_->session = nullptr;
    try {
        impl_->pool = WGC::Direct3D11CaptureFramePool::CreateFreeThreaded(
            // 与老消费者一致用 **FP16 scRGB**（线性光，1.0 = 80 nits）：
            //   · BGRA8 是编码后的 SDR，HDR 桌面上 WGC 会做一次 tone-map，颜色会发灰；
            //   · FP16 拿到的就是线性值，SDR/HDR 两种链都由 colour_convert 的 Mode 决定。
            directDevice, WDX::DirectXPixelFormat::R16G16B16A16Float,
            static_cast<int32_t>(buffers), size);
        impl_->session = impl_->pool.CreateCaptureSession(impl_->item);
    } catch (const winrt::hresult_error& e) {
        std::printf("[wgc] frame pool/session failed hr=0x%08lX\n",
                    static_cast<unsigned long>(e.code().value));
        std::fflush(stdout);
        return false;
    } catch (...) {
        std::printf("[wgc] frame pool/session threw (unknown)\n");
        std::fflush(stdout);
        return false;
    }
    if (!impl_->pool || !impl_->session) { return false; }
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

    // marker patch（GPU）+ 读回 staging —— ★ 四角：patch/staging 做成 4×16（4 个 4×4 块）
    D3D11_TEXTURE2D_DESC mp{};
    mp.Width = mgpu::fg::snow::kMarkerSide; mp.Height = mgpu::fg::snow::kMarkerSide * 4u;
    mp.MipLevels = 1; mp.ArraySize = 1; mp.Format = impl_->fmt; mp.SampleDesc.Count = 1;
    mp.Usage = D3D11_USAGE_DEFAULT; mp.BindFlags = 0;
    if (FAILED(device->CreateTexture2D(&mp, nullptr, impl_->patch.GetAddressOf()))) return false;
    mp.Usage = D3D11_USAGE_STAGING; mp.BindFlags = 0; mp.CPUAccessFlags = D3D11_CPU_ACCESS_READ;
    if (FAILED(device->CreateTexture2D(&mp, nullptr, impl_->staging.GetAddressOf()))) return false;
    // lagmark 用的双缓冲（同样的 desc）
    {
        D3D11_TEXTURE2D_DESC lmp{};
        lmp.Width = mgpu::fg::snow::kMarkerSide;
        lmp.Height = mgpu::fg::snow::kMarkerSide * 4u;
        lmp.MipLevels = 1; lmp.ArraySize = 1; lmp.Format = impl_->fmt;
        lmp.SampleDesc.Count = 1; lmp.Usage = D3D11_USAGE_DEFAULT; lmp.BindFlags = 0;
        for (int i = 0; i < 2; ++i) {
            if (FAILED(device->CreateTexture2D(&lmp, nullptr, impl_->lpatch[i].GetAddressOf()))) return false;
        }
        lmp.Usage = D3D11_USAGE_STAGING; lmp.BindFlags = 0; lmp.CPUAccessFlags = D3D11_CPU_ACCESS_READ;
        for (int i = 0; i < 2; ++i) {
            if (FAILED(device->CreateTexture2D(&lmp, nullptr, impl_->lstage[i].GetAddressOf()))) return false;
        }
    }

    impl_->ring_i = 0;
    impl_->inited = true;
    return true;
}

uint32_t WgcCapture::width() const { return impl_ ? impl_->width : 0u; }
uint32_t WgcCapture::height() const { return impl_ ? impl_->height : 0u; }

namespace {
// WGC 帧 -> ID3D11Texture2D（不接管生命周期：调用方负责 frame.Close()）
ComPtr<ID3D11Texture2D> wgc_surface_tex(
    const WGC::Direct3D11CaptureFrame& frame) {
    ComPtr<ID3D11Texture2D> tex;
    if (!frame) return tex;
    Microsoft::WRL::ComPtr<::Windows::Graphics::DirectX::Direct3D11::IDirect3DDxgiInterfaceAccess> access;
    if (FAILED(winrt::get_unknown(frame.Surface())->QueryInterface(IID_PPV_ARGS(&access)))) {
        return tex;
    }
    (void)access->GetInterface(IID_PPV_ARGS(&tex));
    return tex;
}
}  // namespace

bool WgcCapture::next(FrameArrival& out) {
    if (!impl_ || !impl_->inited) return false;
    auto frame = impl_->pool.TryGetNextFrame();
    if (!frame) return false;
    ComPtr<ID3D11Texture2D> tex = wgc_surface_tex(frame);
    if (!tex) { frame.Close(); return false; }
    const bool ok = emit(tex.Get(), out);
    frame.Close();
    return ok;
}

// ★ 2026-12-12：抽干帧池但**只拷最新一帧**（拷贝 4 → 1）。旧帧必须 Close（否则
//   WGC 池不再给新帧），但**不拷贝** —— `loop: dr` 的 8~9ms 就是那几张 4K 拷贝。
bool WgcCapture::next_latest(FrameArrival& out) {
    if (!impl_ || !impl_->inited) return false;
    // 上一轮借用的帧到这次才释放（borrow 模式：native 直接指向 WGC 纹理）
    static const bool borrow = [] {
        const char* e = std::getenv("MGPU_WGC_NOCOPY");
        return (e == nullptr) || (e[0] != '0');   // 默认借用（省一次 4K 拷贝）
    }();
    if (impl_->live) { impl_->live.Close(); impl_->live_tex = nullptr; }
    // ★ lagmark：延迟一帧读 marker（见 impl 里的说明）。
    static const bool lagmark = [] {
        const char* e = std::getenv("MGPU_WGC_LAGMARK");
        return (e != nullptr) && (e[0] == '1');
    }();
    // ★★ 2026-12-13（**关键**）：`MGPU_WGC_NOFAST=1` 时**不抽干**（每批只取 1 帧），
    //   但仍然走 lagmark 的**延迟 marker**（Map 不阻塞）。
    //   注意：之前 NOFAST 直接走 `cap.next()`（旧 emit，含同步 Map）⇒ dr 3.2→22.5ms，
    //   那不是"抽干"的错，而是"同步 Map"的错。两者必须组合。
    static const bool nofast = [] {
        const char* e = std::getenv("MGPU_WGC_NOFAST");
        return e != nullptr && e[0] == '1';
    }();
    if (lagmark) {
        // 1) 取帧：默认抽干取最新；NOFAST 时只取 1 帧（不丢中间帧）
        WGC::Direct3D11CaptureFrame cur{ nullptr };
        ComPtr<ID3D11Texture2D> curTex;
        for (;;) {
            auto f = impl_->pool.TryGetNextFrame();
            if (!f) { break; }
            ComPtr<ID3D11Texture2D> t = wgc_surface_tex(f);
            if (!t) { f.Close(); continue; }
            if (cur) { cur.Close(); }
            cur = f; curTex = t;
            if (nofast) { break; }
        }
        if (!cur || !curTex) { return false; }
        // 2) 只**提交**本帧的 marker 拷贝（不 Map）
        D3D11_TEXTURE2D_DESC ctd{};
        curTex->GetDesc(&ctd);
        const UINT mw = mgpu::fg::snow::kMarkerSide;
        const UINT mh = mgpu::fg::snow::kMarkerSide;
        if (impl_->lpatch[impl_->lm_i] != nullptr) {
            for (int ci = 0; ci < 4; ++ci) {
                uint32_t cx = 0u, cy = 0u;
                mgpu::fg::snow::marker_corner(static_cast<uint32_t>(ci), ctd.Width, ctd.Height,
                                              &cx, &cy);
                const D3D11_BOX box{ cx, cy, 0, cx + mw, cy + mh, 1 };
                impl_->ctx->CopySubresourceRegion(impl_->lpatch[impl_->lm_i].Get(), 0, 0,
                                                  static_cast<UINT>(ci) * mh, 0,
                                                  curTex.Get(), 0, &box);
            }
            impl_->ctx->CopyResource(impl_->lstage[impl_->lm_i].Get(),
                                     impl_->lpatch[impl_->lm_i].Get());
        }
        // 3) 读**上一帧**的 marker（已提交一帧，早完成 ⇒ 不阻塞），输出上一帧的 tex
        bool ok = false;
        if (impl_->lm_prev_tex_valid && impl_->lm_prev_tex != nullptr) {
            out.frame_id = 0u;
            out.qpc_ms   = static_cast<uint64_t>(GetTickCount64());
            out.flags    = 1u;
            D3D11_MAPPED_SUBRESOURCE m{};
            bool dec_ok = false;
            if (impl_->lstage[impl_->lm_prev_i] != nullptr &&
                SUCCEEDED(impl_->ctx->Map(impl_->lstage[impl_->lm_prev_i].Get(), 0,
                                          D3D11_MAP_READ, 0, &m))) {
                const size_t bpp = (impl_->fmt == DXGI_FORMAT_R16G16B16A16_FLOAT) ? 8u : 4u;
                uint8_t bytes[4]{};
                int good = 0;
                for (int ci = 0; ci < 4; ++ci) {
                    const uint8_t* base = static_cast<const uint8_t*>(m.pData) +
                                          static_cast<size_t>(ci * mh) * m.RowPitch;
                    uint8_t b2 = 0u;
                    if (decode_marker_block(base, m.RowPitch, bpp, mw,
                                            mgpu::fg::snow::kMarkerCells, &b2)) {
                        bytes[ci] = b2;
                        ++good;
                    }
                }
                impl_->ctx->Unmap(impl_->lstage[impl_->lm_prev_i].Get(), 0);
                if (good >= 1) {
                    const uint32_t code = static_cast<uint32_t>(bytes[0]) |
                                          (static_cast<uint32_t>(bytes[1]) << 8) |
                                          (static_cast<uint32_t>(bytes[2]) << 16) |
                                          (static_cast<uint32_t>(bytes[3]) << 24);
                    if (mgpu::fg::snow::code_valid(code)) {
                        out.frame_id = mgpu::fg::snow::seq_from_payload(code);
                        out.qpc_ms   = mgpu::fg::snow::ms_from_payload(code);
                        out.flags    = 0u;
                        dec_ok = true;
                    }
                }
            }
            marker_stat_note(dec_ok);
            D3D11_TEXTURE2D_DESC ptd{};
            impl_->lm_prev_tex->GetDesc(&ptd);
            out.width  = ptd.Width;
            out.height = ptd.Height;
            out.native = impl_->lm_prev_tex.Get();   // 借用（由 lm_prev 持有到下次）
            ok = true;
        }
        // 4) prev = cur；释放更早的
        if (impl_->lm_prev_tex_valid) { impl_->lm_prev.Close(); impl_->lm_prev_tex = nullptr; }
        impl_->lm_prev = cur; impl_->lm_prev_tex = curTex;
        impl_->lm_prev_tex_valid = true;
        impl_->lm_prev_i = impl_->lm_i;
        impl_->lm_i ^= 1u;
        return ok;
    }
    // ★ `MGPU_WGC_LAG1=1`：只处理**上一轮留下**的那一帧（已合成完成 ⇒ marker 的
    //   Map(READ)/4K 拷贝都不再等一帧），seq 仍是该帧自己的 marker ⇒ 配对精度不变。
    static const bool lag1 = [] {
        const char* e = std::getenv("MGPU_WGC_LAG1");
        return (e != nullptr) && (e[0] == '1');
    }();
    if (lag1) {
        uint32_t piled = 0u;
        while (piled < 64u) {
            auto frame = impl_->pool.TryGetNextFrame();
            if (!frame) { break; }
            ++piled;
            ComPtr<ID3D11Texture2D> tex = wgc_surface_tex(frame);
            if (!tex) { frame.Close(); continue; }
            if (impl_->pend) { impl_->pend.Close(); }
            impl_->pend = frame;
            impl_->pend_tex = tex;
        }
        if (!impl_->pend || !impl_->pend_tex) { return false; }
        WGC::Direct3D11CaptureFrame use = impl_->pend;
        ComPtr<ID3D11Texture2D> useTex = impl_->pend_tex;
        impl_->pend = nullptr;
        impl_->pend_tex = nullptr;
        const bool ok = emit(useTex.Get(), out);
        use.Close();
        return ok;
    }
    WGC::Direct3D11CaptureFrame held{ nullptr };
    ComPtr<ID3D11Texture2D> heldTex;
    // ★ 诊断用时钟（抽帧段也要计时）
    LARGE_INTEGER fq{}, q0{}, q1{};
    QueryPerformanceFrequency(&fq);
    auto ms0 = [&]() {
        LARGE_INTEGER t{};
        QueryPerformanceCounter(&t);
        return static_cast<double>(t.QuadPart) * 1000.0 / static_cast<double>(fq.QuadPart);
    };
    const double t_loop0 = ms0();
    uint32_t drained = 0u;
    while (drained < 64u) {
        auto frame = impl_->pool.TryGetNextFrame();
        if (!frame) { break; }
        ++drained;
        ComPtr<ID3D11Texture2D> tex = wgc_surface_tex(frame);
        if (!tex) { frame.Close(); continue; }
        if (held) { held.Close(); }      // 更旧的一帧：丢弃，不拷贝
        held = frame;
        heldTex = tex;
    }
    if (!held || !heldTex) { return false; }
    // ★ 诊断：分段计时（抽帧 / 一次拷贝 / Close），每 60 次打一行
    const double t_drain1 = ms0();
    const double t_emit0 = t_drain1;
    const bool ok = emit(heldTex.Get(), out);
    const double t_emit1 = ms0();
    {
        static const bool borrow = [] {
            const char* e = std::getenv("MGPU_WGC_NOCOPY");
            return (e == nullptr) || (e[0] != '0');
        }();
        if (ok && borrow) { impl_->live = held; impl_->live_tex = heldTex; }  // 交出所有权
        else { held.Close(); }
    }
    const double t_close = ms0();
    (void)q0; (void)q1; (void)q1;
    {
        static double s_emit = 0.0, s_close = 0.0;
        static uint64_t s_n = 0u, s_drained = 0u, s_maxdrain = 0u;
        static double s_drain = 0.0;
        s_drain += (t_drain1 - t_loop0);
        s_emit += (t_emit1 - t_emit0);
        s_close += (t_close - t_emit1);
        s_drained += drained;
        if (drained > s_maxdrain) { s_maxdrain = drained; }
        if ((++s_n % 600u) == 0u) {
            std::printf("[wgc] next_latest: drain=%.2fms emit=%.2fms close=%.2fms drained/loop=%.2f max=%llu (n=%llu)\n",
                        s_drain / 600.0, s_emit / 600.0, s_close / 600.0,
                        static_cast<double>(s_drained) / 600.0,
                        static_cast<unsigned long long>(s_maxdrain),
                        static_cast<unsigned long long>(s_n));
            std::fflush(stdout);
            s_drain = s_emit = s_close = 0.0; s_drained = 0u; s_maxdrain = 0u;
        }
    }
    return ok;
}

bool WgcCapture::emit(ID3D11Texture2D* src, FrameArrival& out) {
    ID3D11Texture2D* const tex = src;
    if (tex == nullptr) { return false; }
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
    // \u2605\u2605 2026-12-12\uff1a\u56db\u89d2\u5404\u4e00\u4e2a **6x6** \u5757\uff08\u4e00\u6bd4\u4e00\u5bf9\u7167 lock_frame\uff09\uff0c\u8bfb\u56de\u540e\u9010\u5757\u89e3\u7801\u3001\u62fc 32 \u4f4d\u7801\u3001\u6821\u9a8c CRC-8\u3002
    D3D11_TEXTURE2D_DESC ctd{};
    tex->GetDesc(&ctd);
    const UINT mw = mgpu::fg::snow::kMarkerSide;
    const UINT mh = mgpu::fg::snow::kMarkerSide;
    for (int ci = 0; ci < 4; ++ci) {
        uint32_t cx = 0u, cy = 0u;
        mgpu::fg::snow::marker_corner(static_cast<uint32_t>(ci), ctd.Width, ctd.Height, &cx, &cy);
        const D3D11_BOX box{ cx, cy, 0, cx + mw, cy + mh, 1 };
        impl_->ctx->CopySubresourceRegion(impl_->patch.Get(), 0, 0,
                                          static_cast<UINT>(ci) * mh, 0, tex, 0, &box);
    }
    impl_->ctx->CopyResource(impl_->staging.Get(), impl_->patch.Get());

    D3D11_MAPPED_SUBRESOURCE m{};
    if (SUCCEEDED(impl_->ctx->Map(impl_->staging.Get(), 0, D3D11_MAP_READ, 0, &m))) {
        const size_t bpp = (impl_->fmt == DXGI_FORMAT_R16G16B16A16_FLOAT) ? 8u : 4u;
        uint8_t bytes[4]{};
        int good = 0;
        for (int ci = 0; ci < 4; ++ci) {
            const uint8_t* base = static_cast<const uint8_t*>(m.pData) +
                                  static_cast<size_t>(ci * mh) * m.RowPitch;
            uint8_t b2 = 0u;
            if (decode_marker_block(base, m.RowPitch, bpp, mw,
                                    mgpu::fg::snow::kMarkerCells, &b2)) {
                bytes[ci] = b2;
                ++good;
            }
        }
        impl_->ctx->Unmap(impl_->staging.Get(), 0);
        if (good >= 1) {
            const uint32_t code = static_cast<uint32_t>(bytes[0]) |
                                  (static_cast<uint32_t>(bytes[1]) << 8) |
                                  (static_cast<uint32_t>(bytes[2]) << 16) |
                                  (static_cast<uint32_t>(bytes[3]) << 24);
            if (mgpu::fg::snow::code_valid(code)) {
                mr.ok = true;
                mr.frame_id = mgpu::fg::snow::seq_from_payload(code);
                mr.qpc_ms = mgpu::fg::snow::ms_from_payload(code);
                mr.votes = static_cast<uint32_t>(good);
            }
        }
    }
    }   // end if (want_marker)

    // ★★ 2026-12-12 性能：4K CopyResource **必须放在 marker 读取之后**。
    //   D3D11 只有一个 immediate context，`Map(READ)` 会等**之前所有已提交的命令**；
    //   序号反了就是“Map 等那张 33MB 拷贝”（真机 emit=28ms）。
    //   改成：先读 marker（几 KB patch），再排 4K 拷贝（GPU 异步，CPU 不等）。
    static const bool borrow = [] {
        const char* e = std::getenv("MGPU_WGC_NOCOPY");
        return (e == nullptr) || (e[0] != '0');
    }();
    ID3D11Texture2D* native = nullptr;
    if (!borrow) {
        auto& dst = impl_->ring[impl_->ring_i];
        impl_->ctx->CopyResource(dst.Get(), tex);
        native = dst.Get();
        impl_->ring_i = (impl_->ring_i + 1u) % static_cast<uint32_t>(impl_->ring.size());
    } else {
        native = tex;      // ★ 直接借用 WGC 纹理（由 next_latest 的 live 持有到下次）
    }

    D3D11_TEXTURE2D_DESC td{};
    tex->GetDesc(&td);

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
    marker_stat_note(mr.ok);
    out.width    = td.Width;
    out.height   = td.Height;
    out.native   = native;        // borrow：WGC 纹理；否则 ring 拷贝目标
    return true;
}

}  // namespace mgpu::fg
#endif  // _WIN32
