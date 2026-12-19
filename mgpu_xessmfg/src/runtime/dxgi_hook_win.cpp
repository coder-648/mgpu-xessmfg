// ============================================================================
//  mgpu_xessmfg / src / runtime / dxgi_hook_win.cpp   （Windows，自有实现）
//
//  **与 lock_frame / dynamic_frame 一致的做法**（P8 黑屏复盘）：
//   · 只 patch DXGI 工厂的 vtable 槽 10 / 15（CreateSwapChain / ForHwnd）；
//   · 创建成功后**不包装、不换对象**，直接 patch **真实交换链对象**的 vtable：
//       slot 8  = IDXGISwapChain::Present
//       slot 22 = IDXGISwapChain1::Present1
//     每个 detour 只做“通知”再转发原实现 —— 标题看到的仍是它自己的对象
//     （无 proxy、无 facade、身份不变）。这是旧内核验证过的形态；
//     此前的 COM 包装会让某些调用落到错误槽位 -> 黑屏/崩溃。
//
//  槽位算术（0 基）：IUnknown 0-2 · IDXGIObject 3-6 · IDXGIDeviceSubObject 7 ·
//    Present 8 · GetBuffer 9 · SetFullscreenState 10 · GetFullscreenState 11 ·
//    GetDesc 12 · ResizeBuffers 13 · ResizeTarget 14 · GetContainingOutput 15 ·
//    GetFrameStatistics 16 · GetLastPresentCount 17 · IDXGISwapChain1:
//    GetDesc1 18 · GetFullscreenDesc 19 · GetHwnd 20 · GetCoreWindow 21 · Present1 22.
// ============================================================================
#ifdef _WIN32
#ifndef NOMINMAX
#define NOMINMAX
#endif
#include <windows.h>
#include <dxgi1_6.h>
#include <cstdint>
#include <cstdlib>
#include <cstdio>

#include <wrl/client.h>
#include "mgpu/shim/proxy_swapchain.h"   // IPresentHook
#include "mgpu/fg/xess_fg_backend.h"     // A 方案：XeFG 建链并交给标题
#include "mgpu/runtime/fg_api.h"
#include "mgpu/runtime/producer_loader.h"   // ★ v7: present_marker（Present 前盖 marker）

extern "C" void* MGPU_ProducerHook();
// producer_loader（同 DLL）：把 CreateSwapChainFor* 的 pDevice（= 标题的
// ID3D12CommandQueue）交给 producer，用于 frame fence 与限帧落点。
extern "C" void mgpu_capture_present_queue(void* queue);

namespace {

using PFN_CreateSwapChain =
    HRESULT(STDMETHODCALLTYPE*)(IDXGIFactory*, IUnknown*, DXGI_SWAP_CHAIN_DESC*, IDXGISwapChain**);
using PFN_CreateSwapChainForHwnd =
    HRESULT(STDMETHODCALLTYPE*)(IDXGIFactory2*, IUnknown*, HWND, const DXGI_SWAP_CHAIN_DESC1*,
                                const DXGI_SWAP_CHAIN_FULLSCREEN_DESC*, IDXGIOutput*,
                                IDXGISwapChain1**);
using PFN_Present  = HRESULT(STDMETHODCALLTYPE*)(IDXGISwapChain*, UINT, UINT);
using PFN_Present1 = HRESULT(STDMETHODCALLTYPE*)(IDXGISwapChain*, UINT, UINT,
                                                 const DXGI_PRESENT_PARAMETERS*);

PFN_CreateSwapChain        g_orig_create = nullptr;
PFN_CreateSwapChainForHwnd g_orig_cs4h  = nullptr;

// 0 基槽位（见文件头算术）
constexpr int kVtCreateSwapChain        = 10;
constexpr int kVtCreateSwapChainForHwnd = 15;
constexpr int kVtPresent                = 8;
constexpr int kVtPresent1               = 22;

bool patch_slot(void** vt, int idx, void* repl, void** saved) {
    if (vt == nullptr || vt[idx] == nullptr) { return false; }
    DWORD old = 0;
    if (VirtualProtect(&vt[idx], sizeof(void*), PAGE_READWRITE, &old) == FALSE) { return false; }
    if (saved != nullptr) { *saved = vt[idx]; }
    vt[idx] = repl;
    VirtualProtect(&vt[idx], sizeof(void*), old, &old);
    return true;
}

// 每个“交换链类”一条（vtable 共享；同一类只 patch 一次）。
struct ScPatch {
    void**       vt = nullptr;
    PFN_Present  present = nullptr;
    PFN_Present1 present1 = nullptr;
};
constexpr int kMaxSc = 4;
ScPatch g_sc[kMaxSc]{};
int     g_sc_n = 0;

ScPatch* sc_patch_for(void** vt) {
    for (int i = 0; i < g_sc_n; ++i) { if (g_sc[i].vt == vt) { return &g_sc[i]; } }
    return nullptr;
}

// ---- A 方案（旧内核对齐）：标题的链换成 XeFG 建的那条 -----------------------
mgpu::fg::XessFgBackend g_chain;
bool    g_chain_ok     = false;
bool    g_chain_failed = false;   // 只尝试一次，失败就永久回退到标题自己的链
HWND    g_chain_hwnd   = nullptr;
// ★ libxess 的 D3D12InitFromSwapChainDesc 内部会**再调一次 CreateSwapChainForHwnd**
//   （旧内核注释：nested `count=3` CreateSwapChainForHwnd inside InitFromSwapChain）。
//   若不挡住，这次嵌套创建会重新进入我们的 detour -> 递归 init -> 栈溢出崩溃。
//   旧内核用 `g_took_over` 状态达到同样效果；这里用线程局部重入标记。
thread_local bool t_in_xefg_init = false;

// A 方案默认**关**：libxess 在游戏进程里建链会崩（待逐点定位）。
// `MGPU_OWN_CHAIN=1` 才启用。
bool own_chain_enabled() {
    static int v = -1;
    if (v < 0) {
        const char* e = std::getenv("MGPU_OWN_CHAIN");
        v = (e != nullptr && e[0] == '1') ? 1 : 0;
    }
    return v == 1;
}

bool is_flip_effect(DXGI_SWAP_EFFECT e) {
    return e == DXGI_SWAP_EFFECT_FLIP_DISCARD || e == DXGI_SWAP_EFFECT_FLIP_SEQUENTIAL;
}

// 只接管“主窗口、尺寸正常、flip 模型、D3D12 队列”的链；overlay/小链一律放过。
bool wants_own_chain(IDXGIFactory2* self, IUnknown* dev, HWND hwnd,
                     const DXGI_SWAP_CHAIN_DESC1* desc) {
    if (self == nullptr || dev == nullptr || hwnd == nullptr || desc == nullptr) { return false; }
    if (!is_flip_effect(desc->SwapEffect)) { return false; }
    UINT w = desc->Width, h = desc->Height;
    if (w == 0u || h == 0u) {
        RECT rc{};
        if (GetClientRect(hwnd, &rc)) {
            if (w == 0u) { w = static_cast<UINT>(rc.right - rc.left); }
            if (h == 0u) { h = static_cast<UINT>(rc.bottom - rc.top); }
        }
    }
    if (w < 320u || h < 240u) { return false; }
    Microsoft::WRL::ComPtr<ID3D12CommandQueue> q;
    if (FAILED(dev->QueryInterface(IID_PPV_ARGS(&q))) || !q) { return false; }
    return true;
}

// `MGPU_UNCAPPED_PRESENT=1`：转发 Present 时把 sync 改成 0（并允许 tearing），
// 不再让 vsync/库的 1X 呈现把标题钉在 C/2 —— 输入速率上限交回我们的 RateLimiter（I2/I6）。
bool uncapped_present() {
    static int v = -1;
    if (v < 0) {
        const char* e = std::getenv("MGPU_UNCAPPED_PRESENT");
        v = (e != nullptr && e[0] == '1') ? 1 : 0;
    }
    return v == 1;
}

void maybe_log_uncapped() {
    static bool told = false;
    if (told) { return; }
    told = true;
    mgpu::fg::fg_log("dxgi: uncapped present (sync=0, allow tearing) - limiter owns the rate");
}

// I11（B 方案）：同一个输入帧只放行一次 Present —— 游戏在 FG 模式下会为每个输入帧
// present 两次（真实帧 + 插值帧）；插值帧的内容也是真实帧（keep-alive 拷贝），
// 再放行一次就变成 2x 重复帧。这里对“同一 seq 的第二个 present”直接返回 S_OK（不转发）。
uint64_t g_last_shown_seq = 0ull;
uint64_t g_last_shown_ms  = 0ull;
uint64_t g_dropped_seq    = 0ull;   // 已经为该 seq 丢过一次（每帧最多丢 1 次）

// 安全阀：`MGPU_PRESENT_DEDUPE=0` 完全关闭去重（回到“全放行”的旧行为）。
bool dedupe_enabled() {
    static int v = -1;
    if (v < 0) {
        const char* e = std::getenv("MGPU_PRESENT_DEDUPE");
        // 默认 **关**：丢 Present 会干扰标题自己的流程（切 DLSS 档位时闪退）。
        // 只有显式 `MGPU_PRESENT_DEDUPE=1` 才开启（实验）。
        v = (e != nullptr && e[0] == '1') ? 1 : 0;
    }
    return v == 1;
}

bool should_drop_present() {
    if (!dedupe_enabled()) { return false; }
    const uint64_t seq = mgpu::fg::fg_latest_seq();
    const uint64_t now = GetTickCount64();
    // 只在“同一输入帧 + 刚放行过（<=8ms）+ 该帧还没丢过”时丢：
    // 菜单/加载阶段没有新记录（seq 不变且间隔变大）-> 一律放行，绝不饿死呈现。
    if (seq != 0ull && seq == g_last_shown_seq && g_dropped_seq != seq &&
        (now - g_last_shown_ms) <= 8ull) {
        g_dropped_seq = seq;
        static bool told = false;
        if (!told) { told = true; mgpu::fg::fg_log("dxgi: duplicate present dropped (1X presentation)"); }
        return true;
    }
    if (seq != g_last_shown_seq) { g_last_shown_seq = seq; g_dropped_seq = 0ull; }
    g_last_shown_ms = now;
    return false;
}

// ★ 2026-12-11 诊断：Present 到底卡在哪一段。
//   consumer 一停，游戏会冻结几秒。两种可能必须分开：
//     (a) 卡在**库/链的 Present 里面**  ⇒ `present took Nms`
//     (b) 卡在**Present 之前**（渲染/FG Evaluate）⇒ 下一次 Present 的 `gap` 很大
//   两者处置完全不同，所以只在慢的时候打一行（1s 限频）。
uint64_t g_present_enter_ms = 0;   // 上一次进入 Present 的时刻
uint64_t g_slow_log_ms      = 0;
uint64_t g_slow_present_n   = 0;
uint64_t g_max_present_ms   = 0;

HRESULT STDMETHODCALLTYPE detour_present(IDXGISwapChain* self, UINT sync, UINT flags) {
    if (self == nullptr) { return E_POINTER; }
    if (should_drop_present()) { return S_OK; }
    // ★ 2026-12-19（顺序）：先 present_marker —— stream 协议下它是**颜色 present 钩子**：
    //   · FG-on：要在 api_present 之前看到 g_pending.valid（决定本帧走 record 发布而非
    //     colour-only），且其拷贝在游戏队列上先于 api_present 的 frame fence signal；
    //   · 菜单/FG-off（无 record）：由它直接发 colour-only publication（不经过 api_present）。
    //   WGC 模式：marker 盖章仍发生在真实 Present 之前（同队列，api_present 不碰后缓冲）。
    mgpu::fg::producer_loader().present_marker(self);
    if (auto* hook = reinterpret_cast<mgpu::fg::IPresentHook*>(MGPU_ProducerHook())) {
        hook->on_before_present(sync, flags);
    }
    UINT s2 = sync;
    UINT f2 = flags;
    if (uncapped_present()) { s2 = 0u; f2 |= DXGI_PRESENT_ALLOW_TEARING; maybe_log_uncapped(); }
    const uint64_t t0 = GetTickCount64();
    const uint64_t gap = (g_present_enter_ms != 0u && t0 > g_present_enter_ms)
                             ? (t0 - g_present_enter_ms) : 0ull;
    g_present_enter_ms = t0;
    HRESULT hr2 = E_FAIL;
    if (ScPatch* p = sc_patch_for(*reinterpret_cast<void***>(self))) {
        if (p->present != nullptr) { hr2 = p->present(self, s2, f2); }
    }
    // 慢 Present / 大间隔：一行，1s 限频
    const uint64_t dt = GetTickCount64() - t0;
    if (dt > g_max_present_ms) { g_max_present_ms = dt; }
    if (dt >= 20ull || gap >= 100ull) {
        ++g_slow_present_n;
        if (t0 - g_slow_log_ms >= 1000ull) {
            g_slow_log_ms = t0;
            char b[224];
            std::snprintf(b, sizeof(b),
                          "dxgi: present took %llums (gap %llums) hr=0x%08lX slow_n=%llu max=%llums",
                          static_cast<unsigned long long>(dt),
                          static_cast<unsigned long long>(gap),
                          static_cast<unsigned long>(hr2),
                          static_cast<unsigned long long>(g_slow_present_n),
                          static_cast<unsigned long long>(g_max_present_ms));
            mgpu::fg::fg_log(b);
        }
    }
    return hr2;
}

HRESULT STDMETHODCALLTYPE detour_present1(IDXGISwapChain* self, UINT sync, UINT flags,
                                          const DXGI_PRESENT_PARAMETERS* params) {
    if (self == nullptr) { return E_POINTER; }
    if (should_drop_present()) { return S_OK; }
    // ★ 2026-12-19：Present1 同样先 present_marker（stream 颜色 present 钩子），再 api_present。
    mgpu::fg::producer_loader().present_marker(self);
    if (auto* hook = reinterpret_cast<mgpu::fg::IPresentHook*>(MGPU_ProducerHook())) {
        hook->on_before_present(sync, flags);
    }
    UINT s2 = sync;
    UINT f2 = flags;
    if (uncapped_present()) { s2 = 0u; f2 |= DXGI_PRESENT_ALLOW_TEARING; maybe_log_uncapped(); }
    if (ScPatch* p = sc_patch_for(*reinterpret_cast<void***>(self))) {
        if (p->present1 != nullptr) { return p->present1(self, s2, f2, params); }
        if (p->present != nullptr) { return p->present(self, s2, f2); }   // 退化
    }
    return E_FAIL;
}

// 只 patch 真实交换链对象的 vtable；不替换对象本身。
bool hook_swapchain(IDXGISwapChain* sc) {
    if (sc == nullptr) { return false; }
    void** vt = *reinterpret_cast<void***>(sc);
    if (vt == nullptr) { return false; }
    if (sc_patch_for(vt) != nullptr) { return true; }
    if (g_sc_n >= kMaxSc) { return false; }

    void* saved_present = nullptr;
    void* saved_present1 = nullptr;
    if (!patch_slot(vt, kVtPresent, reinterpret_cast<void*>(&detour_present), &saved_present)) {
        return false;
    }
    (void)patch_slot(vt, kVtPresent1, reinterpret_cast<void*>(&detour_present1), &saved_present1);

    ScPatch& p = g_sc[g_sc_n];
    p.vt = vt;
    p.present = reinterpret_cast<PFN_Present>(saved_present);
    p.present1 = reinterpret_cast<PFN_Present1>(saved_present1);
    ++g_sc_n;

    char b[160];
    std::snprintf(b, sizeof(b),
                  "dxgi: swapchain vtable hooked (Present=%d Present1=%d, no proxy)",
                  p.present != nullptr ? 1 : 0, p.present1 != nullptr ? 1 : 0);
    mgpu::fg::fg_log(b);
    return true;
}

HRESULT STDMETHODCALLTYPE detour_create_swapchain(IDXGIFactory* self, IUnknown* dev,
                                                  DXGI_SWAP_CHAIN_DESC* desc,
                                                  IDXGISwapChain** out) {
    if (g_orig_create == nullptr) { return E_FAIL; }
    const HRESULT hr = g_orig_create(self, dev, desc, out);
    if (SUCCEEDED(hr)) {
        mgpu_capture_present_queue(dev);
        if (out != nullptr && *out != nullptr) { (void)hook_swapchain(*out); }
    }
    return hr;
}

HRESULT STDMETHODCALLTYPE detour_cs4h(IDXGIFactory2* self, IUnknown* dev, HWND hwnd,
                                      const DXGI_SWAP_CHAIN_DESC1* desc,
                                      const DXGI_SWAP_CHAIN_FULLSCREEN_DESC* fs,
                                      IDXGIOutput* restrict_out, IDXGISwapChain1** out) {
    if (g_orig_cs4h == nullptr) { return E_FAIL; }

    // ---- A 方案：返回 XeFG 建的链（1X、真实帧）；同窗口二次建链复用 ----
    if (t_in_xefg_init) {
        // XeFG 自己的嵌套建链：原样直通真 DXGI，绝不再接管。
        return g_orig_cs4h(self, dev, hwnd, desc, fs, restrict_out, out);
    }

    if (own_chain_enabled() && !g_chain_failed && out != nullptr &&
        wants_own_chain(self, dev, hwnd, desc)) {
        if (g_chain_ok && hwnd == g_chain_hwnd) {
            IDXGISwapChain* mine = g_chain.proxy_swapchain();
            if (mine != nullptr) {
                Microsoft::WRL::ComPtr<IDXGISwapChain1> s1;
                if (SUCCEEDED(mine->QueryInterface(IID_PPV_ARGS(&s1))) && s1) {
                    *out = s1.Detach();
                    mgpu_capture_present_queue(dev);
                    static bool told = false;
                    if (!told) { told = true; mgpu::fg::fg_log("dxgi: same window -> reuse XeFG chain"); }
                    return S_OK;
                }
            }
        } else if (!g_chain_ok) {
            Microsoft::WRL::ComPtr<ID3D12CommandQueue> q;
            if (SUCCEEDED(dev->QueryInterface(IID_PPV_ARGS(&q))) && q) {
                Microsoft::WRL::ComPtr<ID3D12Device> d12;
                if (SUCCEEDED(q->GetDevice(IID_PPV_ARGS(&d12))) && d12) {
                    mgpu::fg::XessFgInitDesc d{};
                    d.device = d12.Get();
                    d.command_queue = q.Get();
                    d.hwnd = hwnd;
                    d.factory = self;
                    d.swapchain_desc = desc;
                    d.fullscreen_desc = fs;
                    d.max_interpolated = 1;
                    d.depth_inverted = true;
                    {
                        char b[256];
                        std::snprintf(b, sizeof(b),
                            "dxgi: xefg init attempt hwnd=%p %ux%u fmt=%u effect=%u count=%u flags=0x%X",
                            (void*)hwnd, desc->Width, desc->Height, (unsigned)desc->Format,
                            (unsigned)desc->SwapEffect, desc->BufferCount, desc->Flags);
                        mgpu::fg::fg_log(b);
                    }
                    t_in_xefg_init = true;
                    const bool init_ok = g_chain.init(d);
                    t_in_xefg_init = false;
                    if (init_ok) {
                        (void)g_chain.set_interp(1u);
                        (void)g_chain.set_enabled(false);   // 1X：库只呈现真实帧
                        IDXGISwapChain* mine = g_chain.proxy_swapchain();
                        Microsoft::WRL::ComPtr<IDXGISwapChain1> s1;
                        if (mine != nullptr && SUCCEEDED(mine->QueryInterface(IID_PPV_ARGS(&s1))) && s1) {
                            *out = s1.Detach();
                            g_chain_ok = true;
                            g_chain_hwnd = hwnd;
                            mgpu_capture_present_queue(dev);
                            (void)hook_swapchain(mine);
                            mgpu::fg::fg_log("dxgi: own chain via XeFG (1X real frames)");
                            return S_OK;
                        }
                        g_chain.shutdown();
                    }
                    mgpu::fg::fg_log("dxgi: xefg init returned false");
                }
            }
            g_chain_failed = true;   // 建链失败：永久回退到标题自己的链
            mgpu::fg::fg_log("dxgi: XeFG chain init failed - falling back to title chain");
        }
    }
    const HRESULT hr = g_orig_cs4h(self, dev, hwnd, desc, fs, restrict_out, out);
    if (SUCCEEDED(hr)) {
        mgpu_capture_present_queue(dev);
        if (out != nullptr && *out != nullptr) { (void)hook_swapchain(*out); }
    }
    return hr;
}

}  // namespace

extern "C" void mgpu_dxgi_hook_install(void) {
    static bool installed = false;
    if (installed) { return; }
    installed = true;

    HMODULE real = LoadLibraryW(L"C:\\Windows\\System32\\dxgi.dll");
    if (real == nullptr) { return; }
    using F = HRESULT(WINAPI*)(REFIID, void**);
    auto c1 = reinterpret_cast<F>(GetProcAddress(real, "CreateDXGIFactory1"));
    if (c1 == nullptr) { return; }

    IDXGIFactory1* fac = nullptr;
    if (FAILED(c1(__uuidof(IDXGIFactory1), reinterpret_cast<void**>(&fac))) || fac == nullptr) {
        return;
    }
    void** vt = *reinterpret_cast<void***>(fac);

    void* saved = nullptr;
    if (patch_slot(vt, kVtCreateSwapChainForHwnd,
                   reinterpret_cast<void*>(&detour_cs4h), &saved)) {
        g_orig_cs4h = reinterpret_cast<PFN_CreateSwapChainForHwnd>(saved);
    }
    if (patch_slot(vt, kVtCreateSwapChain,
                   reinterpret_cast<void*>(&detour_create_swapchain), &saved)) {
        g_orig_create = reinterpret_cast<PFN_CreateSwapChain>(saved);
    }
    mgpu::fg::fg_log("dxgi: factory vtable hooked (slots 10/15)");
    fac->Release();
}
#endif  // _WIN32
