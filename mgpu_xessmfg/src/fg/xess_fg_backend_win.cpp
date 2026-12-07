// ============================================================================
//  mgpu_xessmfg / src / fg / xess_fg_backend_win.cpp   （Windows 专用，自有实现）
// ============================================================================
#include "mgpu/fg/xess_fg_backend.h"
#ifdef _WIN32

#include <windows.h>
#include <cstdio>
#include <cstdlib>
#include <cwchar>
#include <cstdint>
#include <wrl/client.h>               // ComPtr（P29 waitable 取 proxy 的 IDXGISwapChain2）
#include <xess_fg/xefg_swapchain.h>
#include <xess_fg/xefg_swapchain_d3d12.h>
#include <xell/xell.h>
#include <xell/xell_d3d12.h>
#include "mgpu/fg/xefg_unlock_win.h"   // MFG(>2x) 字节补丁（原版 xefg_unlock.h 的移植）
#include "mgpu/fg/xefg_pacing.h"       // P29：批内节奏接管（present/sched/timestamp thunk）

namespace mgpu::fg {
namespace {

using Microsoft::WRL::ComPtr;

using FnCreate  = xefg_swapchain_result_t(*)(ID3D12Device*, xefg_swapchain_handle_t*);
using FnSetLat  = xefg_swapchain_result_t(*)(xefg_swapchain_handle_t, void*);
using FnInit    = xefg_swapchain_result_t(*)(xefg_swapchain_handle_t, ID3D12CommandQueue*,
                                             const xefg_swapchain_d3d12_init_params_t*);
using FnInitDesc = xefg_swapchain_result_t(*)(xefg_swapchain_handle_t, HWND,
                                              const DXGI_SWAP_CHAIN_DESC1*,
                                              const DXGI_SWAP_CHAIN_FULLSCREEN_DESC*,
                                              ID3D12CommandQueue*, IDXGIFactory2*,
                                              const xefg_swapchain_d3d12_init_params_t*);
using FnGetSwap = xefg_swapchain_result_t(*)(xefg_swapchain_handle_t, REFIID, void**);
using FnTag     = xefg_swapchain_result_t(*)(xefg_swapchain_handle_t, uint32_t,
                                             const xefg_swapchain_frame_constant_data_t*);
using FnTagRes  = xefg_swapchain_result_t(*)(xefg_swapchain_handle_t, ID3D12CommandList*,
                                             uint32_t, const xefg_swapchain_d3d12_resource_data_t*);
using FnSetId   = xefg_swapchain_result_t(*)(xefg_swapchain_handle_t, uint32_t);
using FnSetInt  = xefg_swapchain_result_t(*)(xefg_swapchain_handle_t, uint32_t);
using FnEnable  = xefg_swapchain_result_t(*)(xefg_swapchain_handle_t, uint32_t);
using FnStatus  = xefg_swapchain_result_t(*)(xefg_swapchain_handle_t, xefg_swapchain_present_status_t*);
using FnDestroy = xefg_swapchain_result_t(*)(xefg_swapchain_handle_t);
using FnSetLog  = xefg_swapchain_result_t(*)(xefg_swapchain_handle_t,
                                             xefg_swapchain_logging_level_t,
                                             xefg_swapchain_app_log_callback_t, void*);

inline bool okr(xefg_swapchain_result_t r) { return r == XEFG_SWAPCHAIN_RESULT_SUCCESS; }
template <class T> T load(HMODULE m, const char* n) {
    return reinterpret_cast<T>(GetProcAddress(m, n));
}

// XeLL 延迟降低：XeFG 若未在 init 前挂上 XeLL 上下文，会以 -15
// (LATENCY_REDUCTION_UNSUPPORTED) 拒绝初始化（验证版 backend_xefg.cpp 同做法）。
HMODULE               g_xell_dll = nullptr;
xell_context_handle_t g_xell = nullptr;

bool attach_xell(ID3D12Device* device) {
    if (g_xell != nullptr) { return true; }
    if (g_xell_dll == nullptr) {
        wchar_t dir[MAX_PATH]{};
        GetModuleFileNameW(nullptr, dir, MAX_PATH);
        wchar_t* slash = wcsrchr(dir, L'\\');
        if (slash != nullptr) { slash[1] = L'\0'; }
        wchar_t path[MAX_PATH]{};
        lstrcpyW(path, dir);
        lstrcatW(path, L"libxell.dll");
        g_xell_dll = LoadLibraryExW(path, nullptr, LOAD_WITH_ALTERED_SEARCH_PATH);
        if (g_xell_dll == nullptr) { g_xell_dll = LoadLibraryW(L"libxell.dll"); }
        if (g_xell_dll == nullptr) {
            std::printf("xell: libxell.dll not loadable err=%lu -> XeFG will refuse init (-15)\n",
                        GetLastError());
            std::fflush(stdout);
            return false;
        }
    }
    auto create = reinterpret_cast<decltype(&xellD3D12CreateContext)>(
        reinterpret_cast<void*>(GetProcAddress(g_xell_dll, "xellD3D12CreateContext")));
    auto sleep_mode = reinterpret_cast<decltype(&xellSetSleepMode)>(
        reinterpret_cast<void*>(GetProcAddress(g_xell_dll, "xellSetSleepMode")));
    if (create == nullptr) {
        std::printf("xell: xellD3D12CreateContext missing\n");
        std::fflush(stdout);
        return false;
    }
    const xell_result_t cr = create(device, &g_xell);
    std::printf("xell: D3D12CreateContext -> %d\n", static_cast<int>(cr));
    std::fflush(stdout);
    if (cr != XELL_RESULT_SUCCESS || g_xell == nullptr) { g_xell = nullptr; return false; }
    if (sleep_mode != nullptr) {
        xell_sleep_params_t sp{};
        sp.minimumIntervalUs = 0;
        sp.bLowLatencyMode = 1;
        sp.bLowLatencyBoost = 0;
        (void)sleep_mode(g_xell, &sp);
    }
    return true;
}

}  // namespace

struct XessFgBackend::Impl {
    HMODULE dll = nullptr;
    FnCreate  create  = nullptr;
    FnSetLat  setlat  = nullptr;
    FnInit    init    = nullptr;
    FnInitDesc initdesc = nullptr;
    FnGetSwap getswap = nullptr;
    FnTag     tag     = nullptr;
    FnTagRes  tagres  = nullptr;
    FnSetId   setid   = nullptr;
    FnSetInt  setint  = nullptr;
    FnEnable  enable  = nullptr;
    FnStatus  status  = nullptr;
    FnDestroy destroy = nullptr;
    FnSetLog  setlog  = nullptr;
    xefg_swapchain_handle_t h = nullptr;
    IDXGISwapChain* proxy = nullptr;
    HANDLE frameWaitable = nullptr;   // FRAME_LATENCY_WAITABLE_OBJECT（DPL meter 门控）
    unsigned unlocked_interp = 0;   // >0 = MFG 解锁成功，用它作为 maxInterpolatedFrames
};

XessFgBackend::XessFgBackend() : impl_(std::make_unique<Impl>()) {}
XessFgBackend::~XessFgBackend() { shutdown(); }

void XessFgBackend::shutdown() {
    if (!impl_) return;
    // 先关插值：避免 destroy 时库内工作线程还在用命令队列。
    if (impl_->h && impl_->enable) { (void)impl_->enable(impl_->h, 0u); }
    // ★ P29：在 destroy **之前**还原节奏 thunk（present 线程已停 → workers_stopped=true）。
    //   顺序：enable(0) -> release pacing -> 放代理链 -> destroy。
    xefg_pacing::release(true);
    // ★ 必须在 destroy **之前**放掉代理链引用：GetSwapChainPtr 给调用方的是 AddRef 过的，
    //   库在 xefgSwapChainDestroy 里检查引用计数，残留会打
    //   "CRITICAL Integration issue: Swap Chain reference counter is not 0"。
    if (impl_->proxy) { impl_->proxy->Release(); impl_->proxy = nullptr; }
    // 关闭 frame-latency waitable（GetFrameLatencyWaitableObject 的句柄须由调用方关闭）
    if (impl_->frameWaitable != nullptr) {
        xefg_pacing::set_frame_waitable(nullptr);   // 先摘掉，避免 Detour 用到已关句柄
        CloseHandle(impl_->frameWaitable);
        impl_->frameWaitable = nullptr;
    }
    if (impl_->h && impl_->destroy) { (void)impl_->destroy(impl_->h); }
    impl_->h = nullptr;
    // ★ 不 FreeLibrary(libxess_fg)：进程退出时在 DllMain detach 里会访问越界
    //   （WER: "libxess_fg.dll_unloaded" 0xc0000005 @ +0x220894）。进程马上结束，
    //   保持库加载态最安全；init() 只在启动时调用一次，不会重复泄漏。
    impl_->dll = nullptr;
    impl_->create = nullptr; impl_->setlat = nullptr; impl_->init = nullptr;
    impl_->getswap = nullptr; impl_->tag = nullptr; impl_->tagres = nullptr; impl_->setid = nullptr;
    impl_->setint = nullptr; impl_->enable = nullptr; impl_->status = nullptr;
    impl_->destroy = nullptr;
}

bool XessFgBackend::init(const XessFgInitDesc& d) {
    if (!impl_ || !d.device || !d.command_queue) {
        std::printf("fg: init guard failed (impl=%p device=%p queue=%p)\n",
                    (void*)impl_.get(), (void*)d.device, (void*)d.command_queue);
        std::fflush(stdout);
        return false;
    }
    const bool desc_route = (d.swapchain_desc != nullptr && d.hwnd != nullptr && d.factory != nullptr);
    if (!desc_route && d.application_swapchain == nullptr) {
        std::printf("fg: init guard failed (no swapchain desc and no application_swapchain)\n");
        std::fflush(stdout);
        return false;
    }
    shutdown();

    impl_->dll = LoadLibraryA("libxess_fg.dll");
    if (!impl_->dll) { std::printf("fg: LoadLibrary(libxess_fg) failed err=%lu\n", GetLastError()); std::fflush(stdout); return false; }

    impl_->create  = load<FnCreate>(impl_->dll,  "xefgSwapChainD3D12CreateContext");
    impl_->setlat  = load<FnSetLat>(impl_->dll,  "xefgSwapChainSetLatencyReduction");
    impl_->init    = load<FnInit>(impl_->dll,    "xefgSwapChainD3D12InitFromSwapChain");
    impl_->initdesc = load<FnInitDesc>(impl_->dll, "xefgSwapChainD3D12InitFromSwapChainDesc");
    impl_->getswap = load<FnGetSwap>(impl_->dll, "xefgSwapChainD3D12GetSwapChainPtr");
    impl_->tag     = load<FnTag>(impl_->dll,     "xefgSwapChainTagFrameConstants");
    impl_->tagres  = load<FnTagRes>(impl_->dll,  "xefgSwapChainD3D12TagFrameResource");
    impl_->setid   = load<FnSetId>(impl_->dll,   "xefgSwapChainSetPresentId");
    impl_->setint  = load<FnSetInt>(impl_->dll,  "xefgSwapChainSetNumInterpolatedFrames");
    impl_->enable  = load<FnEnable>(impl_->dll,  "xefgSwapChainSetEnabled");
    impl_->status  = load<FnStatus>(impl_->dll,  "xefgSwapChainGetLastPresentStatus");
    impl_->destroy = load<FnDestroy>(impl_->dll, "xefgSwapChainDestroy");
    impl_->setlog  = load<FnSetLog>(impl_->dll,  "xefgSwapChainSetLoggingCallback");
    if (!impl_->create || !impl_->init || !impl_->getswap || !impl_->destroy) {
        std::printf("fg: missing exports create=%p init=%p getswap=%p destroy=%p\n",
                    (void*)impl_->create, (void*)impl_->init, (void*)impl_->getswap, (void*)impl_->destroy);
        std::fflush(stdout);
        shutdown();
        return false;
    }

    // ---- MFG(>2x) 解锁（等价原版 --unlock-mfg） ----------------------------
    // stock libxess_fg 在非 Intel 适配器上把 maxInterpolatedFrames 夹成 1（2x）；
    // 按补丁表改写已加载 DLL 的几处 one-byte 检查后，create/init 才会接受 >1。
    {
        const char* envg = std::getenv("MGPU_UNLOCK_MFG");
        const bool want_unlock = (envg == nullptr) || (std::atoi(envg) != 0);   // 默认开
        unsigned want = 3u;   // up to 4x（kmax-1）
        if (const char* e = std::getenv("MGPU_MFG_INTERP")) {
            const int v = std::atoi(e);
            if (v >= 2 && v <= 5) { want = static_cast<unsigned>(v); }
        }
        HMODULE ll = GetModuleHandleW(L"libxell.dll");
        if (ll == nullptr) { ll = LoadLibraryA("libxell.dll"); }
        if (want_unlock && ll != nullptr) {
            std::string uerr;
            if (xefg_unlock::apply(impl_->dll, ll, want, &uerr, true)) {
                impl_->unlocked_interp = want;
                std::printf("[xefg] unlock MFG: interp=%u (up to %ux) ok\n", want, want + 1u);
            } else {
                std::printf("[xefg] unlock MFG failed: %s (stay 2x)\n", uerr.c_str());
            }
            std::fflush(stdout);
        } else {
            std::printf("[xefg] unlock MFG skipped (disabled or libxell missing)\n");
            std::fflush(stdout);
        }
    }

    const xefg_swapchain_result_t rc = impl_->create(d.device, &impl_->h);
    if (!okr(rc) || !impl_->h) {
        std::printf("fg: create context failed result=%d h=%p\n", (int)rc, (void*)impl_->h);
        std::fflush(stdout);
        shutdown();
        return false;
    }
    // XeLL 延迟降低必须在 init 之前挂上，否则 XeFG 以 -15 拒绝。
    void* xell = d.xell_context;
    if (xell == nullptr && attach_xell(d.device)) { xell = reinterpret_cast<void*>(g_xell); }
    if (impl_->setlat != nullptr && xell != nullptr) {
        const xefg_swapchain_result_t rl = impl_->setlat(impl_->h, xell);
        std::printf("xefg: SetLatencyReduction -> %d\n", static_cast<int>(rl));
        std::fflush(stdout);
    } else {
        std::printf("xefg: no xell context / no SetLatencyReduction (init may fail -15)\n");
        std::fflush(stdout);
    }

    xefg_swapchain_d3d12_init_params_t p{};
    p.pTempBufferHeap       = nullptr; p.bufferHeapOffset  = 0;
    p.pTempTextureHeap      = nullptr; p.textureHeapOffset = 0;
    p.pPipelineLibrary      = nullptr;
    // UI 模式：老内核默认 AUTO（`ip.uiMode = XEFG_SWAPCHAIN_UI_MODE_AUTO`）；不打 colour 时
    // AUTO 会解析成 NONE（"interpolates its own back buffer"）。
    // MGPU_XEFG_UI_MODE=1 可强制 NONE。
    {
        const char* um = std::getenv("MGPU_XEFG_UI_MODE");
        const int mode = (um != nullptr) ? std::atoi(um) : 0;
        p.uiMode = static_cast<xefg_swapchain_ui_mode_t>(
            (mode >= 0 && mode <= 5) ? mode : 0);
        std::printf("fg: uiMode=%d\n", static_cast<int>(p.uiMode));
        std::fflush(stdout);
    }

    xefg_swapchain_result_t ri = XEFG_SWAPCHAIN_RESULT_ERROR_UNKNOWN;
    if (d.swapchain_desc != nullptr && d.hwnd != nullptr && d.factory != nullptr &&
        impl_->initdesc != nullptr) {
        // 验证版唯一支持的路线：XeFG 按 desc 自建交换链（pApplicationSwapChain 必须 NULL）。
        p.pApplicationSwapChain = nullptr;
        p.maxInterpolatedFrames = impl_->unlocked_interp ? impl_->unlocked_interp : 1u;
        if (!impl_->unlocked_interp && d.max_interpolated >= 2u && d.max_interpolated <= 5u) {
            p.maxInterpolatedFrames = d.max_interpolated;   // 未解锁时会被库夹回 1（安全）
        }
        p.initFlags = d.depth_inverted ? XEFG_SWAPCHAIN_INIT_FLAG_INVERTED_DEPTH
                                       : XEFG_SWAPCHAIN_INIT_FLAG_NONE;
        // 回到曾经跑通（res=0 / frames=2）的 0/0：真机上 1/1 反而 Present 立刻
        // 0x887A0005 DEVICE_REMOVED，先在 0/0 上把链路跑通再回来看这条。
        p.creationNodeMask = 0;
        p.visibleNodeMask  = 0;
        ri = impl_->initdesc(impl_->h, d.hwnd, d.swapchain_desc, d.fullscreen_desc,
                             d.command_queue, d.factory, &p);
        // 某些库版本只接受 1 / USE_MAX_SUPPORTED；显式数字可能返回 -4(INVALID_ARGUMENT)。
        // 失败时回退到 1（2x），保证 consumer 一定能起来；[pres] frames 会告诉我们上限。
        if (ri == XEFG_SWAPCHAIN_RESULT_ERROR_INVALID_ARGUMENT &&
            p.maxInterpolatedFrames != 1u) {
            std::printf("fg: maxInterpolatedFrames=%u rejected -> retry with 1\n",
                        p.maxInterpolatedFrames);
            std::fflush(stdout);
            p.maxInterpolatedFrames = 1u;
            ri = impl_->initdesc(impl_->h, d.hwnd, d.swapchain_desc, d.fullscreen_desc,
                                 d.command_queue, d.factory, &p);
        }
        std::printf("fg: InitFromSwapChainDesc result=%d\n", static_cast<int>(ri));
        std::fflush(stdout);
    } else {
        p.pApplicationSwapChain = d.application_swapchain;
        p.maxInterpolatedFrames = XEFG_SWAPCHAIN_USE_MAX_SUPPORTED_INTERPOLATED_FRAMES;
        const uint32_t nm = d.node_mask ? d.node_mask : 1u;
        p.creationNodeMask = nm;
        p.visibleNodeMask  = nm;
        ri = impl_->init(impl_->h, d.command_queue, &p);
        std::printf("fg: InitFromSwapChain result=%d\n", static_cast<int>(ri));
        std::fflush(stdout);
    }
    if (!okr(ri)) { std::printf("fg: init swapchain failed result=%d\n", (int)ri); std::fflush(stdout); shutdown(); return false; }
    // 回到曾经跑通的取法（__uuidof(IDXGISwapChain)）；IDXGISwapChain4 的取法
    // 在真机上会导致 Present 0x887A0005，先不改。
    const xefg_swapchain_result_t rw = impl_->getswap(impl_->h, __uuidof(IDXGISwapChain),
                            reinterpret_cast<void**>(&impl_->proxy));
    if (!okr(rw) || !impl_->proxy) {
        std::printf("fg: getswap failed result=%d\n", (int)rw);
        std::fflush(stdout);
        shutdown();
        return false;
    }
    // P29 DPL meter：从 proxy 链取 FRAME_LATENCY_WAITABLE_OBJECT（链创建时须带该 flag）。
    //   取不到（链没带 flag）就 frameWaitable=null，present 不做门控，行为回退到原样。
    {
        ComPtr<IDXGISwapChain2> sc2;
        if (SUCCEEDED(impl_->proxy->QueryInterface(IID_PPV_ARGS(&sc2))) && sc2 != nullptr) {
            // B1：waitable-present 模式下 MaxFrameLatency 须 ≥ k（否则批内 k 帧令牌不够 → 超时/欠供）。
            //   默认 1 = 现状不变（QPC 网格模式靠 MeterPace，不依赖此值）；B1 测试用 MGPU_FG_MAXLAT=3。
            uint32_t maxlat = 1u;
            if (const char* ml = std::getenv("MGPU_FG_MAXLAT")) {
                const int v = std::atoi(ml);
                if (v >= 1 && v <= 8) { maxlat = static_cast<uint32_t>(v); }
            }
            if (SUCCEEDED(sc2->SetMaximumFrameLatency(maxlat))) {
                impl_->frameWaitable = sc2->GetFrameLatencyWaitableObject();
            }
            std::printf("fg: frame-latency waitable=%p (SetMaximumFrameLatency(%u))\n",
                        static_cast<void*>(impl_->frameWaitable), maxlat);
        }
        std::fflush(stdout);
        // 把句柄交给 pacing：帧级 meter 在 Detour 里对每张输出帧等它（正确做法 vs 批级）。
        xefg_pacing::set_frame_waitable(reinterpret_cast<void*>(impl_->frameWaitable));
    }
    return true;
}

IDXGISwapChain* XessFgBackend::proxy_swapchain() const {
    return impl_ ? impl_->proxy : nullptr;
}

// 诊断：把 XeFG 自己的日志转发到 stdout。只在 init 成功、拿到 handle 之后才有效。
//   用途：定位 -4 INVALID_ARGUMENT / -14 INCORRECT_INPUT_RESOURCES 这类"库内部说不行"的错误。
static void xefg_log_cb(const char* message, xefg_swapchain_logging_level_t level, void*) {
    const char* n = "?";
    switch (level) {
    case XEFG_SWAPCHAIN_LOGGING_LEVEL_DEBUG:   n = "dbg"; break;
    case XEFG_SWAPCHAIN_LOGGING_LEVEL_INFO:    n = "inf"; break;
    case XEFG_SWAPCHAIN_LOGGING_LEVEL_WARNING: n = "wrn"; break;
    case XEFG_SWAPCHAIN_LOGGING_LEVEL_ERROR:   n = "err"; break;
    default: break;
    }
    std::printf("[xefg/%s] %s\n", n, (message != nullptr) ? message : "");
    std::fflush(stdout);
}

bool XessFgBackend::enable_log(uint32_t level) {
    if (!impl_ || impl_->h == nullptr || impl_->setlog == nullptr) { return false; }
    const auto lv = static_cast<xefg_swapchain_logging_level_t>(level);
    const xefg_swapchain_result_t r = impl_->setlog(impl_->h, lv, &xefg_log_cb, nullptr);
    std::printf("fg: SetLoggingCallback(level=%u) result=%d\n", level, static_cast<int>(r));
    std::fflush(stdout);
    return okr(r);
}

bool XessFgBackend::tag_constants(uint32_t present_id, const void* intel_consts) {
    return impl_ && impl_->tag && okr(impl_->tag(
        impl_->h, present_id, static_cast<const xefg_swapchain_frame_constant_data_t*>(intel_consts)));
}

bool XessFgBackend::tag_resource(ID3D12CommandList* command_list, uint32_t present_id,
                                 const void* intel_res_data) {
    return impl_ && impl_->tagres && okr(impl_->tagres(
        impl_->h, command_list, present_id,
        static_cast<const xefg_swapchain_d3d12_resource_data_t*>(intel_res_data)));
}

bool XessFgBackend::set_enabled(bool on) {
    return impl_ && impl_->enable && okr(impl_->enable(impl_->h, on ? 1u : 0u));
}

bool XessFgBackend::set_interp(uint32_t interpolated_frames) {
    return impl_ && impl_->setint && okr(impl_->setint(impl_->h, interpolated_frames));
}

bool XessFgBackend::set_present_id(uint64_t present_id) {
    return impl_ && impl_->setid && okr(impl_->setid(impl_->h, static_cast<uint32_t>(present_id)));
}

bool XessFgBackend::present(uint32_t sync_interval) {
    if (!impl_ || !impl_->proxy) return false;
    // ★ P29 DPL meter：waitable 门控——每帧先等"显示端又空出一个提交额度"再 Present，
    //   把批内 k 帧按真实显示周期摊开（VRR 下 waitable 随面板可变刷新信号化，天然跟随）。
    //   取不到 waitable（链没带 flag）就跳过，行为回退到原样（A/B 安全）。
    if (impl_->frameWaitable != nullptr && !xefg_pacing::frame_meter_live()) {
        (void)WaitForSingleObject(impl_->frameWaitable, 200u);
    }
    // §26.20：**只有 swapchain 真的带 ALLOW_TEARING 时才传该 flag**（否则 DXGI 直接
    // 返回 E_INVALIDARG / 退化），与 lock_frame 1.3.3 的 Present(0, 0) 对齐。
    // 之前无条件传 flag 会让我们的输出允许"同一 vblank 内连提两帧"→ 合成器合并 →
    // 原版真机量化过的"持续性卡顿"（v0.1.176）。
    const UINT flags = (sync_interval == 0u && allow_tearing_)
                           ? DXGI_PRESENT_ALLOW_TEARING : 0u;
    const HRESULT hr = impl_->proxy->Present(sync_interval, flags);
    static int told = 0;
    if (FAILED(hr) && told < 5) {
        ++told;
        std::printf("[fg] proxy Present failed hr=0x%08lX\n", static_cast<unsigned long>(hr));
        std::fflush(stdout);
    }
    return SUCCEEDED(hr);
}

FgPresentStatus XessFgBackend::last_status() {
    FgPresentStatus s{};
    if (impl_ && impl_->status) {
        xefg_swapchain_present_status_t st{};
        if (okr(impl_->status(impl_->h, &st))) {
            s.frames_presented = st.framesPresented;
            s.result           = static_cast<int32_t>(st.frameGenResult);
            s.enabled          = st.isFrameGenEnabled;
        }
    }
    return s;
}

// ------------------------------------------------------------------ P29 ----
bool XessFgBackend::enable_pacing(bool observe_only, uint32_t interpolated) {
    if (!impl_ || !impl_->dll) { pacing_err_ = "backend not initialized"; return false; }
    void* create_entry = reinterpret_cast<void*>(
        GetProcAddress(impl_->dll, "xefgSwapChainD3D12CreateContext"));
    if (create_entry == nullptr) { pacing_err_ = "create entry not found"; return false; }
    xefg_pacing::Mode m = xefg_pacing::Mode::Off;
    const char* err = "";
    const bool ok = xefg_pacing::acquire(impl_->dll, create_entry, interpolated, observe_only, &m, &err);
    pacing_err_ = err;
    std::printf("[fg] enable_pacing(observe=%d interp=%u) -> ok=%d mode=%u err=%s\n",
                observe_only ? 1 : 0, interpolated, ok ? 1 : 0, static_cast<unsigned>(m), err);
    std::fflush(stdout);
    return ok;
}

void XessFgBackend::pacing_set_source_period_ns(int64_t ns) { xefg_pacing::set_source_period_ns(ns); }
void XessFgBackend::pacing_set_enabled(bool on) { xefg_pacing::set_enabled(on); }
void XessFgBackend::pacing_set_deadline_fix(bool on) { xefg_pacing::set_deadline_fix(on); }
void XessFgBackend::pacing_set_sched(bool on) { xefg_pacing::set_sched(on); }
void XessFgBackend::pacing_set_meter(bool on) { xefg_pacing::set_meter(on); }
void XessFgBackend::pacing_set_frame_meter(bool on) { xefg_pacing::set_frame_meter(on); }
void XessFgBackend::pacing_set_flip_anchor(uint64_t count, int64_t qpc_ns, int64_t period_ns) {
    xefg_pacing::set_flip_anchor(count, qpc_ns, period_ns);
}
void XessFgBackend::pacing_set_meter_accumulate(bool on) {
    xefg_pacing::set_meter_accumulate(on);
}
bool XessFgBackend::pacing_installed() const { return xefg_pacing::installed(); }
uint32_t XessFgBackend::pacing_mode() const { return static_cast<uint32_t>(xefg_pacing::mode()); }
void XessFgBackend::pacing_release(bool workers_stopped) { xefg_pacing::release(workers_stopped); }

XessFgBackend::PacingView XessFgBackend::pacing_stats(double vblank_ms) {
    xefg_pacing::BatchStats s = xefg_pacing::stats(vblank_ms);
    PacingView v;
    v.outputs = s.outputs;
    v.scheduler_calls = s.scheduler_calls;
    v.extra_wait_ns = s.extra_wait_ns;
    v.interval_samples = s.interval_samples;
    v.p50_ms = s.interval_p50_ms;
    v.p95_ms = s.interval_p95_ms;
    v.p99_ms = s.interval_p99_ms;
    v.min_ms = s.interval_min_ms;
    v.max_ms = s.interval_max_ms;
    v.dup_lt_half_vb = s.dup_lt_half_vb;
    v.gap_ge_1p5_vb = s.gap_ge_1p5_vb;
    return v;
}


}  // namespace mgpu::fg
#endif  // _WIN32
