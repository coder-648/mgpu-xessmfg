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
#include <cmath>
#include <wrl/client.h>               // ComPtr（P29 waitable 取 proxy 的 IDXGISwapChain2）
#include <xess_fg/xefg_swapchain.h>
#include <xess_fg/xefg_swapchain_d3d12.h>
#include <xell/xell.h>
#include <xell/xell_d3d12.h>
#include "mgpu/fg/xefg_unlock_win.h"   // MFG(>2x) 字节补丁（原版 xefg_unlock.h 的移植）
#include "mgpu/fg/xefg_pacing.h"       // P29：批内节奏接管（present/sched/timestamp thunk）
#include "mgpu/fg/flip_meter.h"        // k 调节器视图：outputs/batches/interval（块 34）
#include "mgpu/fg/mfg_pacing_host.h"   // 路线 A / M2：上游 sdk_pacing 门面（无上游树时全空操作）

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
    ID3D12Device* dev = nullptr;      // 非持有：只在 init..shutdown 之间有效（上游 Register 用）
    uint64_t generation = 1ull;       // 路线 A：owner 世代号（k 变化 / 重连时 ++）
    bool upstream_live = false;       // 上游 sdk_pacing 已 Register（shutdown 要 Unregister）
    uint32_t chain_bufs = 8u;         // 路线 A / S1：native 链实际要到的后缓冲数（maxlat 与预算都用它）
    HANDLE frameWaitable = nullptr;   // FRAME_LATENCY_WAITABLE_OBJECT（DPL meter 门控）
    unsigned unlocked_interp = 0;   // >0 = MFG 解锁成功，用它作为 maxInterpolatedFrames
};

XessFgBackend::XessFgBackend() : impl_(std::make_unique<Impl>()) {}
XessFgBackend::~XessFgBackend() { shutdown(); }

void XessFgBackend::shutdown() {
    if (!impl_) return;
    // 先关插值：避免 destroy 时库内工作线程还在用命令队列。
    if (impl_->h && impl_->enable) { (void)impl_->enable(impl_->h, 0u); }
    // ★ 路线 A / M2：上游 owner 必须在 destroy **之前**解绑（上游注释的顺序：
    //   Unregister -> destroy；它会在 Unregister 里 join 自己的 presenter 线程）。
    if (impl_->upstream_live && impl_->h != nullptr) {
        mfg_pacing_host::unregister(impl_->h, impl_->generation);
        impl_->upstream_live = false;
    }
    // ★ P29：在 destroy **之前**还原节奏 thunk（present 线程已停 → workers_stopped=true）。
    //   顺序：enable(0) -> Unregister(上游) -> release pacing(self) -> 放代理链 -> destroy。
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
    if (impl_->h && impl_->destroy) {
        // ★ 2026-12-25（85 §4 / SDK §Shutdown）：destroy 在还有 proxy chain 引用 / 在飞 tag 时返回负值，
        //   不能静默吞掉（否则下一次 create 可能在旧 context 仍活着的库里踩 UAF）。
        const int32_t dr = impl_->destroy(impl_->h);
        if (dr < 0) {
            std::printf("fg: xefgSwapChainDestroy failed rc=%d (context leaked / lifetime uncertain)\n",
                        static_cast<int>(dr));
            std::fflush(stdout);
        }
    }
    impl_->h = nullptr;
    impl_->dev = nullptr;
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
    // 路线 A / M2：上游 Register 需要 device；非持有指针，shutdown 清掉。
    impl_->dev = d.device;
    impl_->generation = 1ull;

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
    // 路线 A / M1：宿主给了 desc 就必须走 InitFromSwapChainDesc（pApplicationSwapChain=NULL）。
    //   若这个导出不存在（很旧的 libxess_fg），回退到 handover 分支只会拿到空指针而失败 ——
    //   这里直接说清楚原因，别让 `fg: InitFromSwapChain result=-4` 变成谜。
    if (d.swapchain_desc != nullptr && d.hwnd != nullptr && d.factory != nullptr &&
        impl_->initdesc == nullptr) {
        std::printf("fg: desc route requested but xefgSwapChainD3D12InitFromSwapChainDesc missing "
                    "(libxess_fg too old) -> set MGPU_HOST_CHAIN=handover\n");
        std::fflush(stdout);
        shutdown();
        return false;
    }

    // ---- 路线 A / M2：上游 hook 必须在这里装 —— 在下面的 MFG 解锁字节补丁**之前** ----
    //   上游 `sdk_pacing::Install` 用 fg78 profile 的 witness 字节去匹配**已加载镜像**，
    //   而 witness#0 覆盖 0x1A5DE0..0x1A5DF2，正好包含我们 unlock 改写的 0x1A5DE4
    //   （fg_keep_2x_model: je +9 -> jmp +6）。先解锁再 Install 必然失配，
    //   真机报 `fg_layout_not_supported`（2026-12-08 已复现并定因）。
    //   Install 是幂等的；后面的 enable_pacing_upstream() 只会走到 Register。
    if (want_upstream_ && mfg_pacing_host::available()) {
        std::string perr;
        if (!mfg_pacing_host::install(impl_->dll, perr)) {
            std::printf("[mfg] early Install FAILED (%s) -> upstream pacing unavailable this run\n",
                        perr.c_str());
            std::fflush(stdout);
            upstream_err_ = perr;
        } else {
            std::printf("[mfg] early Install ok (before the MFG unlock patch)\n");
            std::fflush(stdout);
        }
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
        // ★ 路线 A / M1b（2026-12-08 真机证据）：XeFG 的 proxy `GetDesc1` 报的是**我们请求的**
        //   count（日志 `chain desc bufs=8`），它内部真正的 native 链只有 **3** 个
        //   （上游 flip queue 读到 `buffers=3, max_latency=3`）。
        //   flip queue 容量 = buffers-1，所以 5X/6X 整批被 small_chain 拒、批首大量迟到。
        //   上游的 NativeBuffersScope 正好解决这件事：在**这一次** InitFromSwapChainDesc 里
        //   把 provider 的 CreateSwapChainForHwnd 改道成 `buffers` 个后缓冲（返回后自动恢复）。
        // ★ 路线 A / S1：buffers 不再写死 8 ——
        //   上游的深度目标 = `production_p90 + 2ms`（毫秒量纲），而链预算是 `buffers × vblank`。
        //   要让"目标可达/在飞够用"，链必须能容纳**两批**：`buffers ≥ 2k + 4`。
        //   k 由宿主通过 `d.preferred_outputs` 告知（0 = 未知，按 8 处理）。
        //   env：MGPU_NATIVE_BUFFERS 显式覆盖（2..16；0/1 = 关掉 scope）。
        uint32_t native_bufs = 8u;
        bool     scope_on = false;
        if (d.preferred_outputs >= 2u) {
            // ★ 2026-12-08 真机：`buffers > 8` 会让"自研 gate + 上游 gate"双双 0xC0000005
            //   （cdb 栈：detour → libxess_fg native present → d3d11 AV）。12 已复现，
            //   8 一直稳定 → **先硬顶在 8**，等把 >8 的崩溃查清再放开。
            const uint32_t want = 2u * d.preferred_outputs + 4u;
            native_bufs = (want < 8u) ? 8u : ((want > 8u) ? 8u : want);
            scope_on = true;
        }
        if (const char* nb_env = std::getenv("MGPU_NATIVE_BUFFERS")) {
            const int v = std::atoi(nb_env);
            if (v >= 2 && v <= 16) { native_bufs = static_cast<uint32_t>(v); scope_on = true; }
            else { scope_on = false; }   // 0/1 = 显式关掉（链保持 XeFG 自己的数）
        }
        // scope 关掉时 chain_bufs=0 → maxlat 回到旧的 1（不改变 96/96b 这类没有 flip queue 的路径）
        impl_->chain_bufs = scope_on ? native_bufs : 0u;
        mgpu::fg::mfg_pacing_host::NativeBuffersScope nb_scope(
            scope_on ? d.factory : nullptr, impl_->dll, native_bufs);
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
        std::printf("[mfg] native_buffers: requested=%u applied=%d via=%s reason=%s\n",
                    native_bufs, nb_scope.active() ? 1 : 0, nb_scope.via(), nb_scope.reason());
        std::fflush(stdout);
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
            //   历史：flip queue 模式这里只取 1（链的 maximum frame latency 交给 flip queue 按批抬、
            //   闲时降）。★ 路线 A / S1 改成 `chain_bufs-1`：
            //   上游的深度目标（≈ production_p90+2ms）会超过 `outputs+1`，在飞上限不够时
            //   每一次 handoff 都被链反压（真机：present_p50 24.3ms、coupled_full 100%）。
            //   要"在飞上限 ≥ 深度目标"，就得先把初始值抬到链容量。
            //   代价：1X（FG 关）时更容易堆帧 —— 上游 `RestoreIdleLatency` 16 个非批 Present 后会降，
            //   需要回旧行为时用 `MGPU_FG_MAXLAT=1`。
            // ★ 路线 A / S1 修正（2026-12-08 真机崩溃）：`maxlat` 必须 ≤ **proxy 链**的 buffers-1。
            //   这里 QueryInterface 拿到的是 **proxy** 链（我们 handoff 的对象），它的 GetDesc1
            //   报的是 desc 的 count（MGPU_HOST_BUFFERS，通常 8），而 NativeBuffersScope 抬的是
            //   **native** 链（12）。若把 maxlat 设成 12-1=11，自研 gate 会
            //   `chain_capacity(buffers=8, base=11)=11` → 数组按 8 建、索引到 11 →
            //   **0xC0000005 ACCESS_VIOLATION**（真机 20:54 复现）。
            const uint32_t proxy_bufs = (d.swapchain_desc != nullptr && d.swapchain_desc->BufferCount >= 2u)
                ? d.swapchain_desc->BufferCount
                : ((impl_->chain_bufs >= 2u) ? impl_->chain_bufs : 8u);
            uint32_t maxlat = 1u;
            if (impl_->chain_bufs >= 2u) {
                // 注意：本 TU 含 <windows.h> 且没有 NOMINMAX → 不能用 std::min（会被 min 宏吃掉）
                maxlat = (impl_->chain_bufs < proxy_bufs ? impl_->chain_bufs : proxy_bufs) - 1u;
            } else {
                maxlat = (proxy_bufs >= 2u) ? (proxy_bufs - 1u) : 1u;
            }
            // ★ 2026-12-10（平滑度）：上面的 `min(chain_bufs, proxy_bufs)-1` 是为了躲开
            //   **自研 legacy flip queue** 的 `chain_capacity(buffers,base)` 数组越界
            //   （见上面的崩溃注释）。sw/os 两条 lane 用的是 fence gate、没有按 buffers 建的数组，
            //   可以安全用到 proxy 链的上限 —— 而 `2k=8 > maxlat=7` 正是 present p99
            //   23ms（队列满阻塞）的来源；提到 proxy_bufs-1 后 p99 → 9ms。
            {
                const char* fm = std::getenv("MGPU_FLIP_METER");
                const bool fence_lane = (fm != nullptr) &&
                    (fm[0] == 's' || fm[0] == 'S' || fm[0] == 'o' || fm[0] == 'O');
                if (fence_lane && proxy_bufs >= 2u) {
                    const uint32_t hi = proxy_bufs - 1u;
                    if (maxlat < hi) { maxlat = hi; }
                }
            }
            // S1 的目的（在飞上限 ≥ 深度目标）只在 proxy 能容纳的范围内才有意义 —— 因此不再
            // 强抬到 native 的 count；这条由 `[mfg] chain budget` 行如实反映。
            if (maxlat < 1u) { maxlat = 1u; }
            if (maxlat > 16u) { maxlat = 16u; }
            if (const char* ml = std::getenv("MGPU_FG_MAXLAT")) {
                const int v = std::atoi(ml);
                if (v >= 1 && v <= 16) { maxlat = static_cast<uint32_t>(v); }
            }
            if (SUCCEEDED(sc2->SetMaximumFrameLatency(maxlat))) {
                impl_->frameWaitable = sc2->GetFrameLatencyWaitableObject();
            }
            // 路线 A / S1：把"链预算"变成可读的一等量。
            //   budget = buffers × vblank，是能容纳的**显示时间总量**；
            //   上游的深度目标必须 ≤ budget/2（要容纳两批），否则必然永久饱和。
            {
                double max_hz = 120.0;
                if (const char* mh = std::getenv("MGPU_VRR_MAX_HZ")) {
                    const double v = std::atof(mh);
                    if (v > 20.0 && v < 500.0) { max_hz = v; }
                }
                const double vblank_ms = 1000.0 / max_hz;
                if (impl_->chain_bufs >= 2u) {
                    const double budget_ms = vblank_ms * static_cast<double>(impl_->chain_bufs);
                    std::printf("[mfg] chain budget: buffers=%u vblank=%.3fms(%.0fHz nominal) "
                                "budget=%.1fms maxlat=%u (target depth must be <= %.1fms)\n",
                                impl_->chain_bufs, vblank_ms, max_hz, budget_ms, maxlat,
                                budget_ms / 2.0);
                } else {
                    std::printf("[mfg] chain budget: NativeBuffersScope OFF (XeFG's own count), "
                                "maxlat=%u\n", maxlat);
                }
            }
            std::printf("fg: frame-latency waitable=%p (SetMaximumFrameLatency(%u))\n",
                        static_cast<void*>(impl_->frameWaitable), maxlat);
        }
        std::fflush(stdout);
        // 把句柄交给 pacing：帧级 meter 在 Detour 里对每张输出帧等它（正确做法 vs 批级）。
        xefg_pacing::set_frame_waitable(reinterpret_cast<void*>(impl_->frameWaitable));
        // flip queue 需要宿主的 device/queue（建 fence）与 proxy 链（按批次抬/降 frame latency）；
        // ctx 在第一次 Present 时才有。impl_->proxy 是裸 IDXGISwapChain*（不是 ComPtr）。
        xefg_pacing::set_flip_queue_owner(d.device, d.command_queue,
                                          reinterpret_cast<void*>(impl_->proxy));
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
    // 2026-12-25: the game has no console -- also append the library's own messages to a file
    //   next to the exe so the XeFG diagnostics survive (mgpu_xefg_lib.log).
    static FILE* lf = nullptr;
    static bool tried = false;
    if (!tried) {
        tried = true;
        wchar_t path[MAX_PATH]{};
        if (GetModuleFileNameW(nullptr, path, MAX_PATH) != 0) {
            wchar_t* slash = wcsrchr(path, 0x5C);
            if (slash != nullptr) { *(slash + 1) = 0; }
            lstrcatW(path, L"mgpu_xefg_lib.log");
            lf = _wfsopen(path, L"w", _SH_DENYNO);
        }
    }
    if (lf != nullptr) {
        std::fprintf(lf, "[xefg/%s] %s\n", n, (message != nullptr) ? message : "");
        std::fflush(lf);
    }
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

bool XessFgBackend::tag_frame(const XefgFrameTag& t, uint32_t frame_id) {
    if (!impl_ || impl_->h == nullptr || frame_id == 0u) { return false; }
    bool any = false;
    auto tagres = [&](xefg_swapchain_resource_type_t ty, void* res, unsigned w, unsigned h) {
        if (impl_->tagres == nullptr || res == nullptr || w < 8u || h < 8u) { return; }
        xefg_swapchain_d3d12_resource_data_t d{};
        d.type          = ty;
        d.validity      = XEFG_SWAPCHAIN_RV_UNTIL_NEXT_PRESENT;
        d.resourceBase  = { 0u, 0u };
        d.resourceSize  = { w, h };
        d.pResource     = static_cast<ID3D12Resource*>(res);
        d.incomingState = D3D12_RESOURCE_STATE_COMMON;
        (void)impl_->tagres(impl_->h, reinterpret_cast<ID3D12CommandList*>(1), frame_id, &d);
        any = true;
    };
    tagres(XEFG_SWAPCHAIN_RES_MOTION_VECTOR, t.mv, t.mv_w, t.mv_h);
    tagres(XEFG_SWAPCHAIN_RES_DEPTH,         t.dp, t.dp_w, t.dp_h);
    tagres(XEFG_SWAPCHAIN_RES_HUDLESS_COLOR, t.hud, t.hud_w, t.hud_h);
    // 2026-12-25: the BACKBUFFER rect tag is NOT sent: with generation off (1X) the library
    //   appears to keep a reference to the tagged back buffer (its ResizeBuffers then reports
    //   "Back buffers have outstanding references"). MV / depth / HUDless + constants +
    //   SetPresentId are enough to keep the 1X state machine advancing.
    (void)t.bb_w; (void)t.bb_h;
if (impl_->tag != nullptr) {
        xefg_swapchain_frame_constant_data_t cd{};
        if (t.has_view) { std::memcpy(cd.viewMatrix, t.view, sizeof(cd.viewMatrix)); }
        else { cd.viewMatrix[0] = cd.viewMatrix[5] = cd.viewMatrix[10] = cd.viewMatrix[15] = 1.0f; }
        float zn = t.near_plane, zf = t.far_plane;
        if (t.depth_inverted) { const float tmp = zn; zn = zf; zf = tmp; }
        const float fov = (t.fov_y > 0.05f && t.fov_y < 2.5f) ? t.fov_y : 1.0471976f;
        const float asp = (t.aspect > 0.1f && t.aspect < 10.0f) ? t.aspect : 1.777778f;
        const float fl = 1.0f / std::tan(fov * 0.5f);
        cd.projectionMatrix[0] = fl / asp;
        cd.projectionMatrix[5] = fl;
        cd.projectionMatrix[10] = 1.0f;
        cd.projectionMatrix[11] = 1.0f;
        cd.projectionMatrix[14] = -((zn > 0.0f && std::isfinite(zn)) ? zn : 0.1f);
        cd.jitterOffsetX = t.jitter_x;
        cd.jitterOffsetY = t.jitter_y;
        cd.motionVectorScaleX = t.mv_scale_x;
        cd.motionVectorScaleY = t.mv_scale_y;
        cd.resetHistory = t.reset_history ? 1u : 0u;
        cd.frameRenderTime = (t.frame_render_ms > 0.1f && t.frame_render_ms < 200.0f) ? t.frame_render_ms : 16.7f;
        (void)impl_->tag(impl_->h, frame_id, &cd);
    }
    return any;
}

bool XessFgBackend::tag_backbuffer_rect(uint32_t w, uint32_t h, uint32_t frame_id) {
    if (!impl_ || impl_->h == nullptr || impl_->tagres == nullptr || frame_id == 0u ||
        w < 8u || h < 8u) { return false; }
    // OptiScaler Dispatch(): BACKBUFFER rect tag right AFTER SetPresentId (no pResource: the
    //   interpolation rectangle inside the library's own back buffer).
    xefg_swapchain_d3d12_resource_data_t b{};
    b.type          = XEFG_SWAPCHAIN_RES_BACKBUFFER;
    b.validity      = XEFG_SWAPCHAIN_RV_UNTIL_NEXT_PRESENT;
    b.resourceBase  = { 0u, 0u };
    b.resourceSize  = { w, h };
    b.pResource     = nullptr;
    return okr(impl_->tagres(impl_->h, reinterpret_cast<ID3D12CommandList*>(1), frame_id, &b));
}

bool XessFgBackend::set_enabled(bool on) {
    return impl_ && impl_->enable && okr(impl_->enable(impl_->h, on ? 1u : 0u));
}

bool XessFgBackend::set_interp(uint32_t interpolated_frames) {
    const bool ok = impl_ && impl_->setint && okr(impl_->setint(impl_->h, interpolated_frames));
    // 路线 A / M2：k（=插帧数）变化 = 上游 owner 的一个新世代 → 重开 flip queue 时钟。
    //   init 阶段本函数会被调用一次（那时还没 Register，upstream_live=false，不会空转）。
    if (ok && impl_ != nullptr && impl_->upstream_live) { pacing_bump_generation(); }
    return ok;
}

bool XessFgBackend::set_present_id(uint64_t present_id) {
    return impl_ && impl_->setid && okr(impl_->setid(impl_->h, static_cast<uint32_t>(present_id)));
}

bool XessFgBackend::present(uint32_t sync_interval) {
    if (!impl_ || !impl_->proxy) return false;
    // ★ P29 DPL meter：waitable 门控——每帧先等"显示端又空出一个提交额度"再 Present，
    //   把批内 k 帧按真实显示周期摊开（VRR 下 waitable 随面板可变刷新信号化，天然跟随）。
    //   取不到 waitable（链没带 flag）就跳过，行为回退到原样（A/B 安全）。
    //   ★ 路线 A / M2：上游 sdk_pacing 接管时**必须**关掉这道闸 —— 上游的 flip queue 自己
    //     在 presentation queue 上排 gate，两个门控叠在一起就是"双门控"（计划 §5 明令禁止）。
    // ★★ 2026-12-13（对照 lock_frame）：它的 Present(0) 前**不等任何 waitable**，
    //   靠 `frameRenderTime`（pinned to m vblanks）让 XeFG 自己 pacing，实测 total 4-8ms。
    //   我们这里等 waitable ⇒ 每帧 ~8.3ms（k=2 两帧 16.7ms）⇒ present 25ms。
    //   `MGPU_PRESENT_NOWAIT=1` 关闭这道门控（与 floor / 库 pacing 二选一，别叠加）。
    static const bool s_nowait = [] {
        const char* e = std::getenv("MGPU_PRESENT_NOWAIT");
        return (e != nullptr) && (e[0] == '1');
    }();
    if (impl_->frameWaitable != nullptr && !impl_->upstream_live &&
        !xefg_pacing::frame_meter_live() && !s_nowait) {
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

// -------------------------------------------------------- 路线 A / M2 ----
void* XessFgBackend::xefg_handle() const {
    return impl_ ? static_cast<void*>(impl_->h) : nullptr;
}

uint64_t XessFgBackend::pacing_generation() const { return impl_ ? impl_->generation : 0ull; }

bool XessFgBackend::upstream_pacing_live() const { return impl_ && impl_->upstream_live; }

// 上游 sdk_pacing：Install(native Present/Pace hook) -> Register(owner=我们的 handle)。
//   ⚠ 这一步之后批内呈现就由上游决定（我们的 FSM 只决定 k 与输入速率）。
bool XessFgBackend::enable_pacing_upstream(bool flip_queue, bool diagnostics) {
    upstream_err_.clear();
    if (!impl_ || impl_->h == nullptr || impl_->dll == nullptr || impl_->dev == nullptr) {
        upstream_err_ = "backend not initialized (need handle/dll/device)";
        std::printf("[mfg] upstream pacing: %s\n", upstream_err_.c_str());
        std::fflush(stdout);
        return false;
    }
    if (!mfg_pacing_host::available()) {
        upstream_err_ = "upstream pacing not linked (built without MGPU_MFG_PACING)";
        std::printf("[mfg] upstream pacing: %s\n", upstream_err_.c_str());
        std::fflush(stdout);
        return false;
    }
    std::string err;
    if (!mfg_pacing_host::install(impl_->dll, err)) {
        upstream_err_ = err.empty() ? "Install failed" : err;
        std::printf("[mfg] upstream pacing: Install failed (%s)\n", upstream_err_.c_str());
        std::fflush(stdout);
        return false;
    }
    // 开关必须在 Register 之前设（上游文档：对"注册时生效"的项要求如此）。
    mfg_pacing_host::set_flip_queue(flip_queue);
    mfg_pacing_host::set_diagnostics(diagnostics);
    // 低延迟 pacing（latency_pacing.h）：0 auto / 1 on / 2 off，MGPU_LATENCY_PACING 覆盖。
    uint32_t lp_mode = 0u;
    if (const char* e = std::getenv("MGPU_LATENCY_PACING")) {
        if (e[0] >= '0' && e[0] <= '2') { lp_mode = static_cast<uint32_t>(e[0] - '0'); }
    }
    mfg_pacing_host::set_latency_pacing(lp_mode);
    if (!mfg_pacing_host::register_owner(impl_->h, impl_->generation, impl_->dev, err)) {
        upstream_err_ = err.empty() ? "Register failed" : err;
        std::printf("[mfg] upstream pacing: Register failed (%s)\n", upstream_err_.c_str());
        std::fflush(stdout);
        return false;
    }
    impl_->upstream_live = true;
    std::printf("[mfg] upstream pacing live: flip_queue=%d diag=%d gen=%llu handle=%p\n",
                flip_queue ? 1 : 0, diagnostics ? 1 : 0,
                static_cast<unsigned long long>(impl_->generation),
                static_cast<void*>(impl_->h));
    std::fflush(stdout);
    return true;
}

// k 变化 / 重连：世代 ++ 并让上游把 flip queue 的时钟重开（不 Unregister）。
void XessFgBackend::pacing_bump_generation() {
    if (!impl_) { return; }
    ++impl_->generation;
    if (impl_->upstream_live && impl_->h != nullptr) {
        mfg_pacing_host::reset(impl_->h, impl_->generation);
    }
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
void XessFgBackend::pacing_set_buffer_clock(bool on, uint32_t buffers, bool buffered) {
    xefg_pacing::set_buffer_clock(on, buffers, buffered);
}
void XessFgBackend::pacing_set_buffer_batch(int64_t submit_ns, uint32_t outputs) {
    xefg_pacing::set_buffer_batch(submit_ns, outputs);
}
int64_t XessFgBackend::pacing_buffer_interval_ns() const {
    return xefg_pacing::buffer_clock_interval_ns();
}
int32_t XessFgBackend::pacing_buffer_correction_ppm() const {
    return xefg_pacing::buffer_clock_correction_ppm();
}
int64_t XessFgBackend::pacing_buffer_wait_ns() const {
    return xefg_pacing::buffer_clock_last_wait_ns();
}
int64_t XessFgBackend::pacing_buffer_target_ns() const {
    return xefg_pacing::buffer_clock_target_ns();
}
uint64_t XessFgBackend::pacing_buffer_late_firsts() const {
    return xefg_pacing::buffer_clock_late_firsts();
}
uint64_t XessFgBackend::pacing_buffer_deep() const {
    return xefg_pacing::buffer_clock_deep();
}
void XessFgBackend::pacing_set_flip_queue(bool on, uint32_t buffers) {
    xefg_pacing::set_flip_queue(on, buffers);
}
XessFgBackend::FlipQueueView XessFgBackend::pacing_flip_queue() const {
    const auto s = xefg_pacing::flip_queue_stats();
    FlipQueueView v;
    v.live = s.live;
    v.outputs = s.outputs; v.batches = s.batches; v.refused = s.refused;
    v.ready_timeouts = s.ready_timeouts; v.late_firsts = s.late_firsts;
    v.deep = s.deep; v.late_outputs = s.late_outputs; v.watchdog = s.watchdog;
    v.pass_samples = s.pass_samples;
    v.interval_ns = s.interval_ns; v.target_ns = s.target_ns; v.latency_ns = s.latency_ns;
    v.lead_ns = s.lead_ns; v.pass_p50_ns = s.pass_p50_ns;
    v.margin_ns = s.margin_ns; v.last_wait_ns = s.last_wait_ns;
    return v;
}
bool XessFgBackend::pacing_installed() const { return xefg_pacing::installed(); }
uint32_t XessFgBackend::pacing_mode() const { return static_cast<uint32_t>(xefg_pacing::mode()); }
void XessFgBackend::pacing_release(bool workers_stopped) { xefg_pacing::release(workers_stopped); }

// ★ flip meter 中立视图：k 调节器（k_gear_sw）用 outputs/batches 做温度门与 COMMISSION 就绪判定。
XessFgBackend::FlipMeterView XessFgBackend::pacing_meter() const {
    const auto s = mgpu::fg::flip_meter::stats();
    FlipMeterView v;
    v.live = s.live;
    v.lane = xefg_pacing::flip_meter_lane();
    v.outputs = s.outputs;
    v.batches = s.batches;
    v.interval_ns = s.interval_ns;
    v.last_wait_ns = s.last_wait_ns;
    v.ready_timeouts = s.ready_timeouts;
    return v;
}
void XessFgBackend::pacing_reanchor() { xefg_pacing::flip_meter_reanchor(); }
void XessFgBackend::pacing_set_fixed_interval_ns(int64_t ns) {
    xefg_pacing::flip_meter_set_fixed_interval(ns);
}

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
