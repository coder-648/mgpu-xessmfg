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
#include "mgpu/shim/proxy_swapchain.h"
#include "mgpu/shim/sl_xefg_bridge.h"   // 2026-12-25: producer-side XeFG feed snapshot   // IPresentHook
#include "mgpu/fg/xess_fg_backend.h"     // A 方案：XeFG 建链并交给标题
#include "mgpu/runtime/fg_api.h"
#include "mgpu/runtime/fg_governor.h"
#include "mgpu/runtime/producer_loader.h"   // ★ v7: present_marker（Present 前盖 marker）
#include "mgpu/runtime/gpu_frame_probe.h"      // ★ V21：GPU 帧忙时探针（仅观测，env MGPU_GPU_PROBE=1）
#include "mgpu/runtime/trace_sink.h"          // ★ Step 0/1：present_done 事件（present_trace.csv，独立于 producer 的 events）
#include "mgpu/runtime/qpc_us_win.h"          // QPC 微秒（与 marker / lim_trace 同一时钟）
#include "mgpu/shim/shim_ini_win.h"           // ini 的 MGPU_PRESENT_TRACE 也要生效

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
using PFN_ResizeBuffers = HRESULT(STDMETHODCALLTYPE*)(IDXGISwapChain*, UINT, UINT, UINT,
                                                     DXGI_FORMAT, UINT);
using PFN_ResizeTarget  = HRESULT(STDMETHODCALLTYPE*)(IDXGISwapChain*, const DXGI_MODE_DESC*);
using PFN_SetFullscreen = HRESULT(STDMETHODCALLTYPE*)(IDXGISwapChain*, BOOL, IDXGIOutput*);
using PFN_GetFullscreen = HRESULT(STDMETHODCALLTYPE*)(IDXGISwapChain*, BOOL*, IDXGIOutput**);

PFN_CreateSwapChain        g_orig_create = nullptr;
PFN_CreateSwapChainForHwnd g_orig_cs4h  = nullptr;

// 0 基槽位（见文件头算术）
constexpr int kVtCreateSwapChain        = 10;
constexpr int kVtCreateSwapChainForHwnd = 15;
constexpr int kVtPresent                = 8;
constexpr int kVtSetFullscreenState     = 10;
constexpr int kVtGetFullscreenState     = 11;
constexpr int kVtResizeBuffers          = 13;
constexpr int kVtResizeTarget           = 14;
constexpr int kVtGetFullscreenDesc      = 19;
constexpr int kVtSetColorSpace1          = 38;   // IDXGISwapChain3::SetColorSpace1 (HDR10 switch)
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
    // 2026-12-25 (Wuchang ResizeBuffers INVALID_CALL diagnosis): log-only pass-through
    PFN_ResizeBuffers resize_buffers = nullptr;
    PFN_ResizeTarget  resize_target  = nullptr;
    PFN_SetFullscreen set_fullscreen = nullptr;
    PFN_GetFullscreen get_fullscreen = nullptr;
    HRESULT(STDMETHODCALLTYPE* get_fs_desc)(IDXGISwapChain*, DXGI_SWAP_CHAIN_FULLSCREEN_DESC*) = nullptr;
    HRESULT(STDMETHODCALLTYPE* set_cs1)(IDXGISwapChain3*, DXGI_COLOR_SPACE_TYPE) = nullptr;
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
static uint32_t g_chain_pid = 0u;   // own chain: SetPresentId each present (OptiScaler Dispatch shape)
static int g_xefg_feed_pause = 0;    // OptiScaler UpdateTarget(): skip N presents after a change
// MGPU_XEFG_ACTIVE=1: experimental -- keep XeFG really ACTIVE (SetEnabled(true), 2x) while
//   the game FG is on (OptiScaler default shape) instead of the 1X feed; used to prove
//   whether 1X (enabled=false) is what breaks the library ResizeBuffers.
static bool xefg_active_mode() {
    static int v = -1;
    if (v < 0) { (void)mgpu::shimini::buffer(); v = mgpu::shimini::cfg_flag("MGPU_XEFG_ACTIVE", 0); }
    return v != 0;
}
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
        if (e != nullptr && e[0] != '\0') {
            v = (e[0] == '1') ? 1 : 0;
        } else {
            (void)mgpu::shimini::buffer();
            v = mgpu::shimini::cfg_flag("MGPU_OWN_CHAIN", 0);
        }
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

// ★ Step 0/1（docs/rewrite/70）：真实 Present 调用本身的耗时（entry→return）。
//   写到独立的 present_trace.csv（env MGPU_PRESENT_TRACE；默认关，on() 为 false 时零开销）。
//   ★ 不再写 events_producer.csv：该文件由 xess_mfg_producer.dll 写，两个 DLL 各有一份
//     静态 TraceSink，同开一个 "wb" 文件会互相截断（Step 0 基线里出现过 0.6MB 空洞）。
// ★ 2026-12-22 WGC 验证 2：在 Present 返回后顺带取该 swapchain 的 GetFrameStatistics
//   （PresentCount/SyncQPCTime/SyncRefreshCount），用来把 PresentEnd→WGC capture 的 35ms
//   拆成「DXGI flip 延迟」+「flip→DWM/WGC capture」。只读、不改变行为。
void trace_present_done(uint64_t t_before_us, uint64_t t_after_us, HRESULT hr,
                        IDXGISwapChain* sc, UINT sync = 0u, UINT flags = 0u) {
    static const bool ini_ready = []() {
        (void)mgpu::shimini::buffer();
        return true;
    }();
    (void)ini_ready;
    mgpu::trace::TraceSink& tr = mgpu::trace::prod_present_trace();
    if (!tr.on()) { return; }
    int64_t fs_sync_us = 0; uint32_t fs_present = 0u, fs_refresh = 0u; long fs_hr = 0;
    if (sc != nullptr) {
        DXGI_FRAME_STATISTICS fs{};
        const HRESULT hf = sc->GetFrameStatistics(&fs);
        fs_hr = static_cast<long>(hf);
        if (SUCCEEDED(hf) && fs.SyncQPCTime.QuadPart != 0) {
            LARGE_INTEGER fq{};
            QueryPerformanceFrequency(&fq);
            if (fq.QuadPart > 0) {
                fs_sync_us = static_cast<int64_t>(
                    static_cast<double>(fs.SyncQPCTime.QuadPart) * 1e6 /
                    static_cast<double>(fq.QuadPart));
            }
            fs_present = fs.PresentCount;
            fs_refresh = fs.SyncRefreshCount;
        }
    }
    tr.Row("%llu,present_done,before_us=%llu after_us=%llu dur_us=%llu hr=0x%08lX "
           "fs_hr=0x%08lX fs_present=%u fs_refresh=%u fs_sync_us=%lld sync=%u flags=0x%X sc=%p",
           static_cast<unsigned long long>(t_after_us),
           static_cast<unsigned long long>(t_before_us),
           static_cast<unsigned long long>(t_after_us),
           static_cast<unsigned long long>(t_after_us >= t_before_us
                                           ? (t_after_us - t_before_us) : 0ull),
           static_cast<unsigned long>(hr),
           static_cast<unsigned long>(fs_hr), fs_present, fs_refresh,
           static_cast<long long>(fs_sync_us),
           static_cast<unsigned>(sync), static_cast<unsigned>(flags),
           static_cast<void*>(sc));
}

void probe_bb_refs(IDXGISwapChain* self, const char* tag);
// 2026-12-25 (lock_frame backend_xefg.cpp shape): drive the in-process XeFG backend every
//   present with the SL tag lane's last frame (MV / depth / HUDless + camera constants)
//   while generation stays OFF (1X): the library walks its complete FG state machine on the
//   game's own chain without spending render-GPU time on interpolated frames.
extern "C" int mgpu_sl_xefg_fg_on(void);
void feed_xefg_chain(IDXGISwapChain* self) {
    // 2026-12-25 (OptiScaler XeFG_Dx12::Dispatch: `if (!IsActive() || IsPaused()) return false;`):
    //   only tag / SetPresentId while the game wants FG; on transitions pause 10 presents
    //   (OptiScaler UpdateTarget() = pause 10 frames).
    static int s_was_on = 0;
    const int on = mgpu_sl_xefg_fg_on();
    if (!on) {
        if (s_was_on != 0) { (void)g_chain.set_enabled(false); g_xefg_feed_pause = 10; }
        s_was_on = 0;
        return;
    }
    if (s_was_on == 0) {
        s_was_on = 1;
        g_xefg_feed_pause = 0;
        // OptiScaler Activate() + Dynamic-MFG 1X: SetEnabled(true) then generation off
        // (SetEnabled(false)) so the library records an activation, output stays 1X.
        (void)g_chain.set_interp(1u);
        (void)g_chain.set_enabled(true);
        if (!xefg_active_mode()) { (void)g_chain.set_enabled(false); }
    }
    if (g_xefg_feed_pause > 0) {
        --g_xefg_feed_pause;
        if (g_xefg_feed_pause == 0 && xefg_active_mode()) { (void)g_chain.set_enabled(true); }
        return;
    }
    ++g_chain_pid;
    bool tagged = false;
    MgpuSlXefgTag st{};
    if (mgpu_sl_xefg_tag(&st)) {
        mgpu::fg::XefgFrameTag t{};
        t.mv = st.mv; t.mv_w = st.mv_w; t.mv_h = st.mv_h;
        t.dp = st.dp; t.dp_w = st.dp_w; t.dp_h = st.dp_h;
        t.hud = st.hud; t.hud_w = st.hud_w; t.hud_h = st.hud_h;
        // 2026-12-25 (XeFG lib: "Back buffers have outstanding references"): Wuchang's
        //   HUDless IS the swap-chain backbuffer -- tagging it makes XeFG AddRef the
        //   backbuffer, and then its own ResizeBuffers (Win+Tab) returns E_PENDING.
        //   Never tag a resource that is one of the chain's back buffers.
        if (t.hud != nullptr && self != nullptr) {
            Microsoft::WRL::ComPtr<IDXGISwapChain3> s3;
            if (SUCCEEDED(self->QueryInterface(IID_PPV_ARGS(&s3))) && s3) {
                DXGI_SWAP_CHAIN_DESC1 d{};
                const UINT nb = (SUCCEEDED(s3->GetDesc1(&d)) && d.BufferCount > 0u && d.BufferCount <= 8u)
                                    ? d.BufferCount : 3u;
                for (UINT i = 0; i < nb; ++i) {
                    Microsoft::WRL::ComPtr<ID3D12Resource> bb;
                    if (SUCCEEDED(self->GetBuffer(i, IID_PPV_ARGS(&bb))) && bb &&
                        static_cast<void*>(bb.Get()) == t.hud) {
                        t.hud = nullptr;
                        static bool told_hb = false;
                        if (!told_hb) {
                            told_hb = true;
                            mgpu::fg::fg_log("dxgi: xefg feed: hudless == backbuffer -> not tagged");
                        }
                        break;
                    }
                }
            }
        }
        static uint32_t s_bw = 0u, s_bh = 0u;
        if (s_bw == 0u && self != nullptr) {
            Microsoft::WRL::ComPtr<IDXGISwapChain1> s1;
            if (SUCCEEDED(self->QueryInterface(IID_PPV_ARGS(&s1))) && s1) {
                DXGI_SWAP_CHAIN_DESC1 d{};
                if (SUCCEEDED(s1->GetDesc1(&d))) { s_bw = d.Width; s_bh = d.Height; }
            }
        }
        t.bb_w = (s_bw != 0u) ? s_bw : st.col_w;
        t.bb_h = (s_bh != 0u) ? s_bh : st.col_h;
        t.jitter_x = st.jitter_x; t.jitter_y = st.jitter_y;
        t.mv_scale_x = st.mv_scale_x; t.mv_scale_y = st.mv_scale_y;
        t.near_plane = st.near_plane; t.far_plane = st.far_plane;
        t.fov_y = st.fov_y; t.aspect = st.aspect;
        static uint64_t s_last_us = 0ull;
        const uint64_t now_us = mgpu::qpc::us_now();
        t.frame_render_ms = (s_last_us != 0ull && now_us > s_last_us)
                                 ? static_cast<float>(static_cast<double>(now_us - s_last_us) / 1000.0)
                                 : 16.7f;
        s_last_us = now_us;
        t.depth_inverted = (st.depth_inverted != 0);
        t.reset_history = (st.reset_history != 0);
        std::memcpy(t.view, st.view, sizeof(t.view));
        t.has_view = (st.has_view != 0);
        tagged = g_chain.tag_frame(t, g_chain_pid);
        (void)t.bb_w; (void)t.bb_h;
    }
    const bool idok = g_chain.set_present_id(g_chain_pid);
    // OptiScaler Dispatch(): backbuffer rect tag comes right AFTER SetPresentId.
    {
        static uint32_t s_bw2 = 0u, s_bh2 = 0u;
        if (s_bw2 == 0u && self != nullptr) {
            Microsoft::WRL::ComPtr<IDXGISwapChain1> s1;
            if (SUCCEEDED(self->QueryInterface(IID_PPV_ARGS(&s1))) && s1) {
                DXGI_SWAP_CHAIN_DESC1 d{};
                if (SUCCEEDED(s1->GetDesc1(&d))) { s_bw2 = d.Width; s_bh2 = d.Height; }
            }
        }
        if (s_bw2 >= 8u && s_bh2 >= 8u) { (void)g_chain.tag_backbuffer_rect(s_bw2, s_bh2, g_chain_pid); }
    }
    static uint64_t s_feed_log_ms = 0ull;
    const uint64_t nowms = GetTickCount64();
    if (nowms - s_feed_log_ms >= 2000ull) {
        s_feed_log_ms = nowms;
        const mgpu::fg::FgPresentStatus fst = g_chain.last_status();
        char fb[192];
        std::snprintf(fb, sizeof(fb),
                      "dxgi: xefg feed id=%u tagged=%d setid=%d last(fp=%u en=%u res=%d)",
                      g_chain_pid, tagged ? 1 : 0, idok ? 1 : 0,
                      fst.frames_presented, fst.enabled, fst.result);
        mgpu::fg::fg_log(fb);
    }
}

HRESULT STDMETHODCALLTYPE detour_present(IDXGISwapChain* self, UINT sync, UINT flags) {
    if (self == nullptr) { return E_POINTER; }
    if (should_drop_present()) { return S_OK; }
    // ★ 2026-12-23（76）：FgGovernor 每 Present tick（心跳/超时/状态推进）
    mgpu::fg::fg_governor_tick();
    mgpu::gpuprobe::on_present();   // ★ V21：帧边界（在任何等待之前）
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
    const uint64_t q0 = mgpu::qpc::us_now();
    if (g_chain_ok) { feed_xefg_chain(self); }
    if (ScPatch* p = sc_patch_for(*reinterpret_cast<void***>(self))) {
        if (p->present != nullptr) { hr2 = p->present(self, s2, f2); }
    }
    trace_present_done(q0, mgpu::qpc::us_now(), hr2, self, s2, f2);
    {
        static ULONGLONG last_n = 0ull;
        static long last_sum = -999;
        const ULONGLONG n = GetTickCount64();
        if (n - last_n >= 1000ull) {
            last_n = n;
            Microsoft::WRL::ComPtr<IDXGISwapChain1> s1;
            if (SUCCEEDED(self->QueryInterface(IID_PPV_ARGS(&s1))) && s1) {
                DXGI_SWAP_CHAIN_DESC1 d{};
                if (SUCCEEDED(s1->GetDesc1(&d))) {
                    long sum = 0; const UINT nb = (d.BufferCount > 0u && d.BufferCount <= 8u) ? d.BufferCount : 3u;
                    for (UINT i = 0; i < nb; ++i) {
                        Microsoft::WRL::ComPtr<ID3D12Resource> bb;
                        if (SUCCEEDED(self->GetBuffer(i, IID_PPV_ARGS(&bb))) && bb) {
                            const ULONG after = bb->AddRef(); bb->Release();
                            sum += static_cast<long>(after) - 2;
                        }
                    }
                    if (sum != last_sum) { last_sum = sum; probe_bb_refs(self, " (1s)"); }
                }
            }
        }
    }
    if (FAILED(hr2)) {
        HRESULT drr = S_OK;
        if (ScPatch* p = sc_patch_for(*reinterpret_cast<void***>(self))) {
            (void)p;
        }
        Microsoft::WRL::ComPtr<ID3D12CommandQueue> q;
        if (SUCCEEDED(self->GetDevice(IID_PPV_ARGS(&q))) && q) {
            Microsoft::WRL::ComPtr<ID3D12Device> d12;
            if (SUCCEEDED(q->GetDevice(IID_PPV_ARGS(&d12))) && d12) {
                drr = d12->GetDeviceRemovedReason();
            }
        }
        char pb[224];
        std::snprintf(pb, sizeof(pb), "dxgi: Present hr=0x%08lX sync=%u flags=0x%X dev_removed=0x%08lX",
                      static_cast<unsigned long>(hr2), s2, f2, static_cast<unsigned long>(drr));
        mgpu::fg::fg_log(pb);
    }
    // ★ 2026-12-22：真实 Present 返回后再通知 producer（stream 颜色后置异步传输；
    //   在游戏线程随后进入限帧等待/下一帧准备期间由 GPU 异步完成颜色拷贝/编码）。
    mgpu::fg::producer_loader().post_present(self);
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
    mgpu::fg::fg_governor_tick();
    mgpu::gpuprobe::on_present();   // ★ V21：帧边界（在任何等待之前）
    // ★ 2026-12-19：Present1 同样先 present_marker（stream 颜色 present 钩子），再 api_present。
    mgpu::fg::producer_loader().present_marker(self);
    if (auto* hook = reinterpret_cast<mgpu::fg::IPresentHook*>(MGPU_ProducerHook())) {
        hook->on_before_present(sync, flags);
    }
    UINT s2 = sync;
    UINT f2 = flags;
    if (uncapped_present()) { s2 = 0u; f2 |= DXGI_PRESENT_ALLOW_TEARING; maybe_log_uncapped(); }
    if (ScPatch* p = sc_patch_for(*reinterpret_cast<void***>(self))) {
        const uint64_t q0 = mgpu::qpc::us_now();
        HRESULT hr2 = E_FAIL;
        if (g_chain_ok) { feed_xefg_chain(self); }
        if (p->present1 != nullptr) { hr2 = p->present1(self, s2, f2, params); }
        else if (p->present != nullptr) { hr2 = p->present(self, s2, f2); }   // 退化
        trace_present_done(q0, mgpu::qpc::us_now(), hr2, self, s2, f2);
        if (FAILED(hr2)) {
            char pb[160];
            std::snprintf(pb, sizeof(pb), "dxgi: Present1 hr=0x%08lX sync=%u flags=0x%X",
                          static_cast<unsigned long>(hr2), s2, f2);
            mgpu::fg::fg_log(pb);
        }
        mgpu::fg::producer_loader().post_present(self);
        return hr2;
    }
    return E_FAIL;
}

// ---- 2026-12-25（Win+Tab / alt-tab 稳健化）：可选「强制无边框」-----------------------
//   MGPU_FORCE_BORDERLESS=1 时吞掉 IDXGISwapChain::SetFullscreenState(TRUE)（并把窗口改成
//   无边框覆盖显示器），GetFullscreenState 假装仍为 TRUE。独占全屏是 Win+Tab 触发
//   SetFullscreenState(0)+ResizeBuffers(INVALID_CALL) / device removed 的根源；无边框窗口下
//   同样的 Win+Tab 实测正常（fs=0 时 ResizeBuffers hr=0）。
// 2026-12-25 (lock_frame OwnSwapchain + OptiScaler FG_Hooks shape): create the game's main
//   swap chain OURSELVES with a borderless desc (drop ALLOW_MODE_SWITCH, Windowed=TRUE,
//   Scaling=STRETCH) and hand it back; fullscreen is emulated. This keeps DXGI out of the
//   exclusive-fullscreen / mode-switch state that makes Win+Tab's ResizeBuffers fail.
bool borderless_chain_enabled() {
    static int v = -1;
    if (v < 0) { (void)mgpu::shimini::buffer(); v = mgpu::shimini::cfg_flag("MGPU_BORDERLESS_CHAIN", 0); }
    return v != 0;
}
bool g_own_borderless = false;   // set when we created the chain borderless (fullscreen emulated)
bool force_borderless() {
    static int v = -1;
    if (v < 0) { (void)mgpu::shimini::buffer(); v = mgpu::shimini::cfg_flag("MGPU_FORCE_BORDERLESS", 0); }
    return v != 0 || g_own_borderless;
}
bool g_fake_fs = false;

// 2026-12-25 (OptiScaler FG_Hooks.cpp hkResizeBuffers / WaitForFGQueuesIdle): the game and the
//   FG swapchain share the game command queue; before ResizeBuffers the queue must be drained
//   (signal + wait on a fence) so no in-flight GPU work still references the chain back
//   buffers (XeFG otherwise answers E_PENDING / "Back buffers have outstanding references").
Microsoft::WRL::ComPtr<ID3D12CommandQueue> g_game_q;
Microsoft::WRL::ComPtr<ID3D12Fence>        g_game_q_fence;
uint64_t                                   g_game_q_val = 0ull;
HANDLE                                     g_game_q_ev  = nullptr;
void remember_game_queue(IUnknown* dev) {
    if (dev == nullptr || g_game_q.Get() != nullptr) { return; }
    Microsoft::WRL::ComPtr<ID3D12CommandQueue> q;
    if (SUCCEEDED(dev->QueryInterface(IID_PPV_ARGS(&q))) && q) {
        g_game_q = q;
        Microsoft::WRL::ComPtr<ID3D12Device> d12;
        if (SUCCEEDED(q->GetDevice(IID_PPV_ARGS(&d12))) && d12) {
            (void)d12->CreateFence(0, D3D12_FENCE_FLAG_NONE, IID_PPV_ARGS(&g_game_q_fence));
            if (g_game_q_fence != nullptr) { g_game_q_ev = CreateEventW(nullptr, FALSE, FALSE, nullptr); }
        }
    }
}
void wait_game_queue_idle(uint32_t timeout_ms) {
    if (g_game_q.Get() == nullptr || g_game_q_fence.Get() == nullptr || g_game_q_ev == nullptr) { return; }
    const uint64_t v = ++g_game_q_val;
    if (SUCCEEDED(g_game_q->Signal(g_game_q_fence.Get(), v))) {
        if (g_game_q_fence->GetCompletedValue() < v) {
            (void)g_game_q_fence->SetEventOnCompletion(v, g_game_q_ev);
            (void)WaitForSingleObject(g_game_q_ev, timeout_ms);
        }
    }
}

void log_device_adapter(IUnknown* dev) {
    static bool told = false;
    if (told || dev == nullptr) { return; }
    Microsoft::WRL::ComPtr<ID3D12Device> d12;
    if (FAILED(dev->QueryInterface(IID_PPV_ARGS(&d12))) || !d12) {
        // CreateSwapChain* 传进来的是命令队列
        Microsoft::WRL::ComPtr<ID3D12CommandQueue> q;
        if (SUCCEEDED(dev->QueryInterface(IID_PPV_ARGS(&q))) && q) {
            if (FAILED(q->GetDevice(IID_PPV_ARGS(&d12))) || !d12) { return; }
        } else { return; }
    }
    Microsoft::WRL::ComPtr<IDXGIDevice> dxdev;
    if (FAILED(d12.As(&dxdev)) || !dxdev) { return; }
    Microsoft::WRL::ComPtr<IDXGIAdapter> ad;
    if (FAILED(dxdev->GetAdapter(&ad)) || !ad) { return; }
    DXGI_ADAPTER_DESC adesc{};
    if (FAILED(ad->GetDesc(&adesc))) { return; }
    told = true;
    char name[128] = {0};
    WideCharToMultiByte(CP_ACP, 0, adesc.Description, -1, name, sizeof(name), nullptr, nullptr);
    char b[224];
    std::snprintf(b, sizeof(b), "dxgi: present device adapter: %s (vendor=0x%04X device=0x%04X vram=%lluMB)",
                  name, static_cast<unsigned>(adesc.VendorId), static_cast<unsigned>(adesc.DeviceId),
                  static_cast<unsigned long long>(adesc.DedicatedVideoMemory >> 20));
    mgpu::fg::fg_log(b);
}

// ---- 2026-12-25（Wuchang ResizeBuffers assert 诊断）：只打印、不改行为 ----------------
void log_sc_state(const char* tag, IDXGISwapChain* sc) {
    if (sc == nullptr) { return; }
    UINT w = 0u, h = 0u, cnt = 0u, flags = 0u, fmt = 0u, eff = 0u, scal = 0u, alpha = 0u;
    Microsoft::WRL::ComPtr<IDXGISwapChain1> s1;
    if (SUCCEEDED(sc->QueryInterface(IID_PPV_ARGS(&s1))) && s1) {
        DXGI_SWAP_CHAIN_DESC1 d{};
        if (SUCCEEDED(s1->GetDesc1(&d))) {
            w = d.Width; h = d.Height; cnt = d.BufferCount; flags = d.Flags;
            fmt = static_cast<UINT>(d.Format); eff = static_cast<UINT>(d.SwapEffect);
            scal = static_cast<UINT>(d.Scaling); alpha = static_cast<UINT>(d.AlphaMode);
        }
    }
    BOOL fson = FALSE;
    (void)sc->GetFullscreenState(&fson, nullptr);
    char b[256];
    std::snprintf(b, sizeof(b),
                  "dxgi: %s sc=%p %ux%u fmt=%u count=%u effect=%u flags=0x%X scaling=%u alpha=%u fs=%d",
                  tag, static_cast<void*>(sc), w, h, fmt, cnt, eff, flags, scal, alpha,
                  fson ? 1 : 0);
    mgpu::fg::fg_log(b);
}

// 2026-12-25: read the extra refcount of each backbuffer (0 = baseline, i.e. nothing outside
// the swapchain / present queue holds it). Used on resize and (change-only) every 64 presents.
void probe_bb_refs(IDXGISwapChain* self, const char* tag) {
    if (self == nullptr) { return; }
    Microsoft::WRL::ComPtr<IDXGISwapChain1> s1;
    if (FAILED(self->QueryInterface(IID_PPV_ARGS(&s1))) || !s1) { return; }
    DXGI_SWAP_CHAIN_DESC1 d{};
    if (FAILED(s1->GetDesc1(&d))) { return; }
    char rb[256]; int used = 0;
    UINT cur = 99u;
    { Microsoft::WRL::ComPtr<IDXGISwapChain3> s3;
      if (SUCCEEDED(self->QueryInterface(IID_PPV_ARGS(&s3))) && s3) { cur = s3->GetCurrentBackBufferIndex(); } }
    used += std::snprintf(rb + used, sizeof(rb) - used, "dxgi: backbuffer refs%s (cur=%u):", tag, cur);
    const UINT n = (d.BufferCount > 0u && d.BufferCount <= 8u) ? d.BufferCount : 3u;
    for (UINT i = 0; i < n && used < static_cast<int>(sizeof(rb)) - 24; ++i) {
        Microsoft::WRL::ComPtr<ID3D12Resource> bb;
        long ext = -1;
        if (SUCCEEDED(self->GetBuffer(i, IID_PPV_ARGS(&bb))) && bb) {
            const ULONG after = bb->AddRef();
            bb->Release();
            ext = static_cast<long>(after) - 2;
        }
        used += std::snprintf(rb + used, sizeof(rb) - used, " [%u]=%ld", i, ext);
    }
    mgpu::fg::fg_log(rb);
}

// 2026-12-25 (lock_frame fg_swapchain_hooks.cpp keep_flags()): pass the chain's OWN flags to the
//   real ResizeBuffers (borderless emulation also drops ALLOW_MODE_SWITCH). UE/Wuchang sends
//   0x802; keeping the chain's own flags is what the vanilla chain always saw.
UINT keep_flags_for_resize(IDXGISwapChain* self, UINT wanted) {
    DXGI_SWAP_CHAIN_DESC desc{};
    if (self == nullptr || FAILED(self->GetDesc(&desc))) { return wanted; }
    UINT f = wanted;
    if (force_borderless()) { f &= ~static_cast<UINT>(DXGI_SWAP_CHAIN_FLAG_ALLOW_MODE_SWITCH); }
    if (desc.Flags != f) {
        static bool told = false;
        if (!told) {
            told = true;
            char lb[192];
            std::snprintf(lb, sizeof(lb),
                          "dxgi: ResizeBuffers keep_flags 0x%X -> 0x%X (chain's own flags)",
                          static_cast<unsigned>(f), static_cast<unsigned>(desc.Flags));
            mgpu::fg::fg_log(lb);
        }
        f = desc.Flags;
    }
    return f;
}

// 2026-12-25: after a successful resize tell the producer to reset swapchain-bound state and
//   pause publishing for 10 presents (lock_frame xefg_after_resize / xefg_pause(10) shape).
void notify_producer_resize() {
    static void (*fn)(void) = nullptr;
    if (fn == nullptr) {
        HMODULE pm = GetModuleHandleA("xess_mfg_producer.dll");
        if (pm == nullptr) { pm = GetModuleHandleW(L"xess_mfg_producer.dll"); }
        if (pm != nullptr) {
            fn = reinterpret_cast<void (*)(void)>(
                reinterpret_cast<void*>(GetProcAddress(pm, "MgpuProducerOnSwapchainResize")));
        }
    }
    if (fn != nullptr) { fn(); }
}

HRESULT STDMETHODCALLTYPE detour_resize_buffers(IDXGISwapChain* self, UINT count, UINT w, UINT h,
                                                DXGI_FORMAT fmt, UINT flags) {
    ScPatch* p = (self != nullptr) ? sc_patch_for(*reinterpret_cast<void***>(self)) : nullptr;
    char b[256];
    std::snprintf(b, sizeof(b), "dxgi: ResizeBuffers(self=%p count=%u %ux%u fmt=%u flags=0x%X)",
                  static_cast<void*>(self), count, w, h, static_cast<unsigned>(fmt), flags);
    mgpu::fg::fg_log(b);
    log_sc_state("resize before", self);
    wait_game_queue_idle(50u);   // OptiScaler hkResizeBuffers: drain game/FG queue first
    // 2026-12-25 (OptiScaler FG_Hooks hkResizeBuffers: fg->UpdateTarget(); fg->Deactivate()):
    //   flush the library frame state before resizing (Activate -> Deactivate cycle).
    if (g_chain_ok) {
        if (xefg_active_mode()) {
            (void)g_chain.set_enabled(false);   // OptiScaler Deactivate()
        } else {
            (void)g_chain.set_enabled(true);
            (void)g_chain.set_enabled(false);
        }
    }
    // 2026-12-25: 先让 producer 放掉它对后缓冲的引用（已录制/已提交命令列表里的 stream 颜色拷贝
    //   会持有 swapchain 后缓冲 -> ResizeBuffers INVALID_CALL）。
    {
        static void (*drop_fn)(void) = nullptr;
        static int told_missing = 0;
        if (drop_fn == nullptr) {
            HMODULE pm = GetModuleHandleA("xess_mfg_producer.dll");
            if (pm == nullptr) { pm = GetModuleHandleW(L"xess_mfg_producer.dll"); }
            if (pm != nullptr) {
                drop_fn = reinterpret_cast<void (*)(void)>(
                    reinterpret_cast<void*>(GetProcAddress(pm, "MgpuProducerDropSwapchainRefs")));
            }
            if (drop_fn == nullptr && told_missing < 2) {
                ++told_missing;
                mgpu::fg::fg_log("dxgi: drop-fn not available yet (producer not loaded?) - refs not dropped");
            }
        }
        if (drop_fn != nullptr) { drop_fn(); }
    }
    // 2026-12-25 (Win+Tab 诊断): 数一下 3 个后缓冲的"额外引用"（SwapChain 自身 1 + 本次 GetBuffer 1，
    //   多出来的就是别人还握着的引用 -> ResizeBuffers 会 INVALID_CALL）。只读取，读后立即释放。
    {
        Microsoft::WRL::ComPtr<IDXGISwapChain1> s1;
        if (SUCCEEDED(self->QueryInterface(IID_PPV_ARGS(&s1))) && s1) {
            DXGI_SWAP_CHAIN_DESC1 d{};
            if (SUCCEEDED(s1->GetDesc1(&d))) {
                char rb[256]; int used = 0;
                used += std::snprintf(rb + used, sizeof(rb) - used, "dxgi: backbuffer refs:");
                const UINT n = (d.BufferCount > 0u && d.BufferCount <= 8u) ? d.BufferCount : 3u;
                for (UINT i = 0; i < n && used < static_cast<int>(sizeof(rb)) - 24; ++i) {
                    Microsoft::WRL::ComPtr<ID3D12Resource> bb;
                    long ext = -1;
                    if (SUCCEEDED(self->GetBuffer(i, IID_PPV_ARGS(&bb))) && bb) {
                        const ULONG after = bb->AddRef();
                        bb->Release();
                        ext = static_cast<long>(after) - 2;   // minus our GetBuffer ref and the swapchain's own
                    }
                    used += std::snprintf(rb + used, sizeof(rb) - used, " [%u]=%ld", i, ext);
                }
                mgpu::fg::fg_log(rb);
            }
        }
    }
    const UINT uflags = keep_flags_for_resize(self, flags);
    HRESULT hr = E_FAIL;
    if (p != nullptr && p->resize_buffers != nullptr) {
        hr = p->resize_buffers(self, count, w, h, fmt, uflags);
        if (FAILED(hr)) {
            // 2026-12-25（Wuchang Win+Tab）：Win+Tab 时 DWM 重新接管翻转表面，游戏
            //   SetFullscreenState(FALSE) 成功后立刻 ResizeBuffers，真 DXGI 在模式切换
            //   /任务视图合成期间返回 DXGI_ERROR_INVALID_CALL（UE 直接 assert 崩）。
            //   实测：伪造成功会让后续 Present 报 0x887A0001 -> device removed，所以必须让
            //   真的 ResizeBuffers 成功：短睡重试直到成功（最多 30s，任务视图开着期间游戏在后台无妨）。
            HWND rhwnd = nullptr;
            {
                Microsoft::WRL::ComPtr<IDXGISwapChain1> s1;
                if (SUCCEEDED(self->QueryInterface(IID_PPV_ARGS(&s1))) && s1) {
                    (void)s1->GetHwnd(&rhwnd);
                }
            }
            // 诊断：cloaked（Win+Tab/虚拟桌面会把窗口 cloaked）+ 真实全屏态 + 「保持现有缓冲」变体
            {
                BOOL real_fs = FALSE; BOOL cloaked = FALSE;
                if (p->get_fullscreen != nullptr) { (void)p->get_fullscreen(self, &real_fs, nullptr); }
                if (rhwnd != nullptr) {
                    typedef HRESULT(WINAPI* PFN_DGWA)(HWND, DWORD, PVOID, DWORD);
                    HMODULE dm = GetModuleHandleW(L"dwmapi.dll");
                    if (dm == nullptr) { dm = LoadLibraryW(L"dwmapi.dll"); }
                    if (dm != nullptr) {
                        auto fn = reinterpret_cast<PFN_DGWA>(
                            reinterpret_cast<void*>(GetProcAddress(dm, "DwmGetWindowAttribute")));
                        if (fn != nullptr) {
                            BOOL ck = FALSE;
                            if (SUCCEEDED(fn(rhwnd, 14u /*DWMWA_CLOAKED*/, &ck, sizeof(ck)))) { cloaked = ck; }
                        }
                    }
                }
                const HRESULT hr_keep = p->resize_buffers(self, 0u, 0u, 0u, DXGI_FORMAT_UNKNOWN, uflags);
                std::snprintf(b, sizeof(b),
                              "dxgi: ResizeBuffers INVALID_CALL diag: real_fs=%d cloaked=%d keep_variant_hr=0x%08lX",
                              real_fs ? 1 : 0, cloaked ? 1 : 0, static_cast<unsigned long>(hr_keep));
                mgpu::fg::fg_log(b);
                if (hr_keep == S_OK) {
                    // 官方「保持现有缓冲」变体成功 -> 链本身就满足这次请求（参数已相同）-> 当成功
                    std::snprintf(b, sizeof(b),
                                  "dxgi: ResizeBuffers: keep-variant OK -> request satisfied (no-op)");
                    mgpu::fg::fg_log(b);
                    hr = S_OK;
                    std::snprintf(b, sizeof(b), "dxgi: ResizeBuffers -> hr=0x%08lX",
                                  static_cast<unsigned long>(hr));
                    mgpu::fg::fg_log(b);
                    log_sc_state("resize after", self);
                    notify_producer_resize();
                    mgpu::fg::fg_governor_set_geometry(w, h, w, h, static_cast<uint32_t>(fmt), 0u);
                    return hr;
                }
            }
            const ULONGLONG t0 = GetTickCount64();
            int tries = 0;
            bool restored = false;
            while ((GetTickCount64() - t0) < 2500ull) {
                Sleep(5);
                ++tries;
                if (rhwnd != nullptr && !restored && IsIconic(rhwnd)) {
                    restored = true;
                    ShowWindow(rhwnd, SW_RESTORE);
                    std::snprintf(b, sizeof(b), "dxgi: ResizeBuffers: window was iconic -> SW_RESTORE");
                    mgpu::fg::fg_log(b);
                }
                wait_game_queue_idle(20u);
                if (g_chain_ok) { (void)g_chain.set_enabled(false); }
                hr = p->resize_buffers(self, count, w, h, fmt, uflags);
                // 2026-12-25: XeFG chain (own chain) answers E_PENDING (0x8000000A) while its
                // present is in flight -> retry on ANY failure, not only INVALID_CALL.
                if (hr == S_OK) { break; }
            }
            {
                RECT wr{}; RECT cr{};
                if (rhwnd != nullptr) { GetWindowRect(rhwnd, &wr); GetClientRect(rhwnd, &cr); }
                std::snprintf(b, sizeof(b),
                              "dxgi: ResizeBuffers retry: tries=%d elapsed=%llums -> hr=0x%08lX "
                              "hwnd=%p iconic=%d visible=%d win=%ldx%ld client=%ldx%ld",
                              tries, static_cast<unsigned long long>(GetTickCount64() - t0),
                              static_cast<unsigned long>(hr), static_cast<void*>(rhwnd),
                              (rhwnd != nullptr && IsIconic(rhwnd)) ? 1 : 0,
                              (rhwnd != nullptr && IsWindowVisible(rhwnd)) ? 1 : 0,
                              wr.right - wr.left, wr.bottom - wr.top,
                              cr.right - cr.left, cr.bottom - cr.top);
                mgpu::fg::fg_log(b);
            }
            if (hr == DXGI_ERROR_INVALID_CALL) {
                // 最后兜底：请求与当前链一致（尺寸/格式/缓冲数相同，flags 仅 ALLOW_TEARING 可不同）
                // 时按 no-op 成功返回，让游戏继续（避免 30s 冻结后 assert）。若之后 Present 失败，
                // 日志会显示 hr 并进 device removed —— 用来确认链是否真的还能 Present。
                UINT cw = 0u, ch = 0u, ccnt = 0u, cflags = 0u, cfmt = 0u;
                Microsoft::WRL::ComPtr<IDXGISwapChain1> s1;
                if (SUCCEEDED(self->QueryInterface(IID_PPV_ARGS(&s1))) && s1) {
                    DXGI_SWAP_CHAIN_DESC1 d{};
                    if (SUCCEEDED(s1->GetDesc1(&d))) {
                        cw = d.Width; ch = d.Height; ccnt = d.BufferCount; cflags = d.Flags;
                        cfmt = static_cast<UINT>(d.Format);
                    }
                }
                const bool count_ok = (count == 0u) || (ccnt == 0u) || (count == ccnt);
                const bool size_ok  = ((w == 0u || w == cw) && (h == 0u || h == ch));
                const bool fmt_ok   = (cfmt == 0u) || (static_cast<UINT>(fmt) == cfmt);
                const UINT tear = static_cast<UINT>(DXGI_SWAP_CHAIN_FLAG_ALLOW_TEARING);
                const bool flags_ok = ((cflags & ~tear) == (flags & ~tear));
                if (count_ok && size_ok && fmt_ok && flags_ok) {
                    HRESULT drr = S_OK;
                    {
                        Microsoft::WRL::ComPtr<ID3D12Device> dv;
                        if (SUCCEEDED(self->GetDevice(IID_PPV_ARGS(&dv))) && dv) {
                            dv->GetDeviceRemovedReason();
                            drr = dv->GetDeviceRemovedReason();
                        }
                    }
                    std::snprintf(b, sizeof(b),
                                  "dxgi: ResizeBuffers give-up: request == current chain (%ux%u fmt=%u "
                                  "count=%u flags=0x%X) dev_removed=0x%08lX -> no-op success",
                                  cw, ch, cfmt, ccnt, cflags, static_cast<unsigned long>(drr));
                    mgpu::fg::fg_log(b);
                    hr = S_OK;
                }
            }
        }
    }
    if (hr == S_OK) {
        if (g_chain_ok) { (void)g_chain.set_enabled(false); (void)g_chain.set_interp(1u); g_xefg_feed_pause = 10; }
        notify_producer_resize();
        mgpu::fg::fg_governor_set_geometry(w, h, w, h, static_cast<uint32_t>(fmt), 0u);
    }
    std::snprintf(b, sizeof(b), "dxgi: ResizeBuffers -> hr=0x%08lX",
                  static_cast<unsigned long>(hr));
    mgpu::fg::fg_log(b);
    log_sc_state("resize after", self);
    return hr;
}

HRESULT STDMETHODCALLTYPE detour_resize_target(IDXGISwapChain* self, const DXGI_MODE_DESC* mode) {
    ScPatch* p = (self != nullptr) ? sc_patch_for(*reinterpret_cast<void***>(self)) : nullptr;
    HRESULT hr = E_FAIL;
    if (p != nullptr && p->resize_target != nullptr) { hr = p->resize_target(self, mode); }
    char b[192];
    std::snprintf(b, sizeof(b), "dxgi: ResizeTarget(%ux%u rr=%u fmt=%u) -> hr=0x%08lX",
                  (mode != nullptr) ? mode->Width : 0u, (mode != nullptr) ? mode->Height : 0u,
                  (mode != nullptr) ? mode->RefreshRate.Numerator : 0u,
                  (mode != nullptr) ? static_cast<unsigned>(mode->Format) : 0u,
                  static_cast<unsigned long>(hr));
    mgpu::fg::fg_log(b);
    return hr;
}

HRESULT STDMETHODCALLTYPE detour_get_fullscreen_state(IDXGISwapChain* self, BOOL* fs, IDXGIOutput** out) {
    if (force_borderless()) {
        if (fs != nullptr) { *fs = g_fake_fs ? TRUE : FALSE; }
        if (out != nullptr) { *out = nullptr; }
        return S_OK;
    }
    ScPatch* p = (self != nullptr) ? sc_patch_for(*reinterpret_cast<void***>(self)) : nullptr;
    if (p != nullptr && p->get_fullscreen != nullptr) { return p->get_fullscreen(self, fs, out); }
    return E_FAIL;
}

HRESULT STDMETHODCALLTYPE detour_set_color_space1(IDXGISwapChain3* self, DXGI_COLOR_SPACE_TYPE cs) {
    // 2026-12-25: Wuchang toggling HDR (and Win+Tab) changes the chain colour space (HDR10 PQ
    //   <-> SDR) right next to ResizeBuffers -- log it so the crash can be pinned on the
    //   colour-space transition.
    ScPatch* p = (self != nullptr) ? sc_patch_for(*reinterpret_cast<void***>(self)) : nullptr;
    HRESULT hr = (p != nullptr && p->set_cs1 != nullptr) ? p->set_cs1(self, cs) : E_FAIL;
    char cb[160];
    std::snprintf(cb, sizeof(cb), "dxgi: SetColorSpace1(%u) -> hr=0x%08lX",
                  static_cast<unsigned>(cs), static_cast<unsigned long>(hr));
    mgpu::fg::fg_log(cb);
    return hr;
}

HRESULT STDMETHODCALLTYPE detour_get_fullscreen_desc(IDXGISwapChain* self,
                                                  DXGI_SWAP_CHAIN_FULLSCREEN_DESC* d) {
    ScPatch* p = (self != nullptr) ? sc_patch_for(*reinterpret_cast<void***>(self)) : nullptr;
    HRESULT hr = (p != nullptr && p->get_fs_desc != nullptr) ? p->get_fs_desc(self, d) : E_FAIL;
    if (SUCCEEDED(hr) && d != nullptr && force_borderless() && g_fake_fs) {
        d->Windowed = FALSE;   // game asked fullscreen; we are borderless underneath
    }
    return hr;
}

HRESULT STDMETHODCALLTYPE detour_set_fullscreen_state(IDXGISwapChain* self, BOOL fs, IDXGIOutput* out) {
    if (force_borderless()) {
        char b[192];
        if (fs) {
            g_fake_fs = true;
            HWND hwnd = nullptr;
            Microsoft::WRL::ComPtr<IDXGISwapChain1> s1;
            if (self != nullptr && SUCCEEDED(self->QueryInterface(IID_PPV_ARGS(&s1))) && s1) {
                (void)s1->GetHwnd(&hwnd);
            }
            if (hwnd != nullptr) {
                HMONITOR mon = MonitorFromWindow(hwnd, MONITOR_DEFAULTTONEAREST);
                MONITORINFO mi{}; mi.cbSize = sizeof(mi);
                RECT rc{};
                if (mon != nullptr && GetMonitorInfoW(mon, &mi)) { rc = mi.rcMonitor; }
                else { rc.left = 0; rc.top = 0; rc.right = GetSystemMetrics(SM_CXSCREEN); rc.bottom = GetSystemMetrics(SM_CYSCREEN); }
                const LONG_PTR st = GetWindowLongPtrW(hwnd, GWL_STYLE);
                SetWindowLongPtrW(hwnd, GWL_STYLE, (st & ~(WS_CAPTION | WS_THICKFRAME | WS_MINIMIZEBOX | WS_MAXIMIZEBOX | WS_SYSMENU)) | WS_POPUP | WS_VISIBLE);
                SetWindowPos(hwnd, HWND_TOP, rc.left, rc.top, rc.right - rc.left, rc.bottom - rc.top,
                             SWP_FRAMECHANGED | SWP_SHOWWINDOW | SWP_NOACTIVATE);
                std::snprintf(b, sizeof(b), "dxgi: SetFullscreenState(1) swallowed -> borderless %ux%u at %ld,%ld",
                              (unsigned)(rc.right - rc.left), (unsigned)(rc.bottom - rc.top), rc.left, rc.top);
            } else {
                std::snprintf(b, sizeof(b), "dxgi: SetFullscreenState(1) swallowed (no hwnd)");
            }
        } else {
            g_fake_fs = false;
            std::snprintf(b, sizeof(b), "dxgi: SetFullscreenState(0) swallowed (force borderless)");
        }
        mgpu::fg::fg_log(b);
        return S_OK;
    }
    ScPatch* p = (self != nullptr) ? sc_patch_for(*reinterpret_cast<void***>(self)) : nullptr;
    HRESULT hr = E_FAIL;
    if (p != nullptr && p->set_fullscreen != nullptr) { hr = p->set_fullscreen(self, fs, out); }
    char b[192];
    std::snprintf(b, sizeof(b), "dxgi: SetFullscreenState(%d) -> hr=0x%08lX",
                  fs ? 1 : 0, static_cast<unsigned long>(hr));
    mgpu::fg::fg_log(b);
    return hr;
}

// 只 patch 真实交换链对象的 vtable；不替换对象本身。
bool hook_swapchain(IDXGISwapChain* sc) {
    if (sc == nullptr) { return false; }
    // ★ 2026-12-27（PRAGMATA 调试开关）：MGPU_DXGI_NO_SC_HOOK=1 跳过交换链 vtable 钩子
    //   （保留工厂钩子/队列捕获；用于二分"vtable 钩子 vs 其他导致的 Present E_FAIL"）。
    static const bool s_no_sc_hook = [] {
        (void)mgpu::shimini::buffer();
        return mgpu::shimini::cfg_flag("MGPU_DXGI_NO_SC_HOOK", 0) != 0;
    }();
    if (s_no_sc_hook) {
        static bool told = false;
        if (!told) { told = true; mgpu::fg::fg_log("dxgi: swapchain vtable hook SKIPPED (MGPU_DXGI_NO_SC_HOOK=1)"); }
        return true;
    }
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
    // 2026-12-25: log-only pass-through hooks for the resize/fullscreen calls
    void* saved0 = nullptr;
    if (patch_slot(vt, kVtResizeBuffers, reinterpret_cast<void*>(&detour_resize_buffers), &saved0)) {
        p.resize_buffers = reinterpret_cast<PFN_ResizeBuffers>(saved0);
    }
    if (patch_slot(vt, kVtResizeTarget, reinterpret_cast<void*>(&detour_resize_target), &saved0)) {
        p.resize_target = reinterpret_cast<PFN_ResizeTarget>(saved0);
    }
    if (patch_slot(vt, kVtSetFullscreenState, reinterpret_cast<void*>(&detour_set_fullscreen_state), &saved0)) {
        p.set_fullscreen = reinterpret_cast<PFN_SetFullscreen>(saved0);
    }
    if (patch_slot(vt, kVtGetFullscreenState, reinterpret_cast<void*>(&detour_get_fullscreen_state), &saved0)) {
        p.get_fullscreen = reinterpret_cast<PFN_GetFullscreen>(saved0);
    }
    if (patch_slot(vt, kVtGetFullscreenDesc, reinterpret_cast<void*>(&detour_get_fullscreen_desc), &saved0)) {
        p.get_fs_desc = reinterpret_cast<HRESULT(STDMETHODCALLTYPE*)(IDXGISwapChain*, DXGI_SWAP_CHAIN_FULLSCREEN_DESC*)>(saved0);
    }
    if (patch_slot(vt, kVtSetColorSpace1, reinterpret_cast<void*>(&detour_set_color_space1), &saved0)) {
        p.set_cs1 = reinterpret_cast<HRESULT(STDMETHODCALLTYPE*)(IDXGISwapChain3*, DXGI_COLOR_SPACE_TYPE)>(saved0);
    }
    ++g_sc_n;

    char b[160];
    std::snprintf(b, sizeof(b),
                  "dxgi: swapchain vtable hooked (Present=%d Present1=%d resize=%d rt=%d fs=%d, no proxy)",
                  p.present != nullptr ? 1 : 0, p.present1 != nullptr ? 1 : 0,
                  p.resize_buffers != nullptr ? 1 : 0, p.resize_target != nullptr ? 1 : 0,
                  p.set_fullscreen != nullptr ? 1 : 0);
    mgpu::fg::fg_log(b);
    log_sc_state("swapchain created", sc);
    return true;
}

// 2026-12-25 (lock_frame OwnSwapchain=1 + OptiScaler shape): libxess (XeFG) creates the swap
//   chain itself and we hand it to the game (1X real frames, generation off). XeFG refuses
//   exclusive fullscreen -> build a borderless desc (Windowed=TRUE, drop ALLOW_MODE_SWITCH,
//   Scaling=STRETCH) and emulate fullscreen on top (proxy_dxgi.cpp:400-419).
bool own_chain_try(IDXGIFactory2* f2, IUnknown* dev, HWND hwnd, const DXGI_SWAP_CHAIN_DESC1* desc,
                   const DXGI_SWAP_CHAIN_FULLSCREEN_DESC* fs, IDXGISwapChain** out) {
    if (g_chain_ok && hwnd == g_chain_hwnd) {
        IDXGISwapChain* mine = g_chain.proxy_swapchain();
        if (mine != nullptr) {
            Microsoft::WRL::ComPtr<IDXGISwapChain1> s1;
            if (SUCCEEDED(mine->QueryInterface(IID_PPV_ARGS(&s1))) && s1) {
                *out = s1.Detach();
                mgpu_capture_present_queue(dev);
                mgpu::gpuprobe::on_queue(dev);
                static bool told = false;
                if (!told) { told = true; mgpu::fg::fg_log("dxgi: same window -> reuse XeFG chain"); }
                return true;
            }
        }
        return false;
    }
    if (g_chain_ok) { return false; }
    DXGI_SWAP_CHAIN_DESC1 bdesc{};
    DXGI_SWAP_CHAIN_FULLSCREEN_DESC bfs{};
    const DXGI_SWAP_CHAIN_DESC1* ud = desc;
    const DXGI_SWAP_CHAIN_FULLSCREEN_DESC* uf = fs;
    const bool title_fs = (fs != nullptr && !fs->Windowed);
    if (desc != nullptr) {
        bdesc = *desc;
        bdesc.Flags &= ~static_cast<UINT>(DXGI_SWAP_CHAIN_FLAG_ALLOW_MODE_SWITCH);
        if (bdesc.Scaling != DXGI_SCALING_NONE) { bdesc.Scaling = DXGI_SCALING_STRETCH; }
        ud = &bdesc;
    }
    if (title_fs) { bfs = *fs; bfs.Windowed = TRUE; uf = &bfs; }
    if (!g_own_borderless) {
        g_own_borderless = true;
        if (title_fs) { g_fake_fs = true; }
    }
    Microsoft::WRL::ComPtr<ID3D12CommandQueue> q;
    if (SUCCEEDED(dev->QueryInterface(IID_PPV_ARGS(&q))) && q) {
        Microsoft::WRL::ComPtr<ID3D12Device> d12;
        if (SUCCEEDED(q->GetDevice(IID_PPV_ARGS(&d12))) && d12) {
            mgpu::fg::XessFgInitDesc d{};
            d.device = d12.Get();
            d.command_queue = q.Get();
            d.hwnd = hwnd;
            d.factory = f2;
            d.swapchain_desc = ud;
            d.fullscreen_desc = uf;
            d.max_interpolated = 1;
            d.depth_inverted = true;
            {
                char b[256];
                std::snprintf(b, sizeof(b),
                    "dxgi: xefg own-chain init hwnd=%p %ux%u fmt=%u effect=%u count=%u flags=0x%X fs_req=%d",
                    (void*)hwnd, desc->Width, desc->Height, (unsigned)desc->Format,
                    (unsigned)desc->SwapEffect, desc->BufferCount, desc->Flags, title_fs ? 1 : 0);
                mgpu::fg::fg_log(b);
            }
            t_in_xefg_init = true;
            const bool init_ok = g_chain.init(d);
            t_in_xefg_init = false;
            if (init_ok) {
                (void)g_chain.set_interp(1u);
                (void)g_chain.set_enabled(false);   // 1X: the library only presents real frames
                (void)g_chain.enable_log(1);        // library messages -> mgpu_xefg_lib.log
                IDXGISwapChain* mine = g_chain.proxy_swapchain();
                Microsoft::WRL::ComPtr<IDXGISwapChain1> s1;
                if (mine != nullptr && SUCCEEDED(mine->QueryInterface(IID_PPV_ARGS(&s1))) && s1) {
                    *out = s1.Detach();
                    g_chain_ok = true;
                    g_chain_hwnd = hwnd;
                    mgpu_capture_present_queue(dev);
                    mgpu::gpuprobe::on_queue(dev);
                    (void)hook_swapchain(mine);
                    mgpu::fg::fg_log("dxgi: own chain via XeFG (1X real frames, handed to game)");
                    return true;
                }
                g_chain.shutdown();
            }
            mgpu::fg::fg_log("dxgi: xefg init returned false");
        }
    }
    g_chain_failed = true;   // 只尝试一次，失败永久回退到标题自己的链
    mgpu::fg::fg_log("dxgi: XeFG chain init failed - falling back to title chain");
    return false;
}

HRESULT STDMETHODCALLTYPE detour_create_swapchain(IDXGIFactory* self, IUnknown* dev,
                                                  DXGI_SWAP_CHAIN_DESC* desc,
                                                  IDXGISwapChain** out) {
    if (g_orig_create == nullptr) { return E_FAIL; }
    log_device_adapter(dev);
    remember_game_queue(dev);
    if (desc != nullptr) {
        char b[224];
        std::snprintf(b, sizeof(b),
                      "dxgi: CreateSwapChain %ux%u fmt=%u count=%u effect=%u flags=0x%X hwnd=%p",
                      desc->BufferDesc.Width, desc->BufferDesc.Height,
                      static_cast<unsigned>(desc->BufferDesc.Format), desc->BufferCount,
                      static_cast<unsigned>(desc->SwapEffect), desc->Flags,
                      static_cast<void*>(desc->OutputWindow));
        mgpu::fg::fg_log(b);
    }
    // 2026-12-25: UE5.1 uses the v1 CreateSwapChain -- run the own-chain (XeFG) path here too.
    if (own_chain_enabled() && !g_chain_failed && out != nullptr && desc != nullptr &&
        desc->OutputWindow != nullptr &&
        (desc->SwapEffect == DXGI_SWAP_EFFECT_FLIP_DISCARD ||
         desc->SwapEffect == DXGI_SWAP_EFFECT_FLIP_SEQUENTIAL) &&
        desc->BufferDesc.Width >= 320u && desc->BufferDesc.Height >= 240u) {
        Microsoft::WRL::ComPtr<IDXGIFactory2> f2;
        if (SUCCEEDED(self->QueryInterface(IID_PPV_ARGS(&f2))) && f2) {
            DXGI_SWAP_CHAIN_DESC1 d1{};
            d1.Width = desc->BufferDesc.Width; d1.Height = desc->BufferDesc.Height;
            d1.Format = desc->BufferDesc.Format;
            d1.SampleDesc = desc->SampleDesc;
            d1.BufferUsage = desc->BufferUsage;
            d1.BufferCount = desc->BufferCount;
            d1.Scaling = DXGI_SCALING_STRETCH;
            d1.SwapEffect = desc->SwapEffect;
            d1.AlphaMode = DXGI_ALPHA_MODE_UNSPECIFIED;
            d1.Flags = desc->Flags;
            DXGI_SWAP_CHAIN_FULLSCREEN_DESC f1{};
            f1.RefreshRate = desc->BufferDesc.RefreshRate;
            f1.ScanlineOrdering = desc->BufferDesc.ScanlineOrdering;
            f1.Scaling = desc->BufferDesc.Scaling;
            f1.Windowed = desc->Windowed;
            IDXGISwapChain* oc = nullptr;
            if (own_chain_try(f2.Get(), dev, desc->OutputWindow, &d1, &f1, &oc)) {
                *out = oc;
                return S_OK;
            }
        }
    }
    // 2026-12-25 (borderless chain for the v1 entry too -- UE5.1 calls CreateSwapChain, not
    //   CreateSwapChainForHwnd): create borderless and hand it to the game; emulate fullscreen.
    DXGI_SWAP_CHAIN_DESC bdesc{};
    DXGI_SWAP_CHAIN_DESC* use_desc = desc;
    if (borderless_chain_enabled() && desc != nullptr && desc->OutputWindow != nullptr &&
        (desc->SwapEffect == DXGI_SWAP_EFFECT_FLIP_DISCARD ||
         desc->SwapEffect == DXGI_SWAP_EFFECT_FLIP_SEQUENTIAL) &&
        desc->BufferDesc.Width >= 320u && desc->BufferDesc.Height >= 240u) {
        bdesc = *desc;
        const UINT ms = static_cast<UINT>(DXGI_SWAP_CHAIN_FLAG_ALLOW_MODE_SWITCH);
        bdesc.Flags &= ~ms;
        const bool want_fs = (desc->Windowed == FALSE);
        bdesc.Windowed = TRUE;
        use_desc = &bdesc;
        if (!g_own_borderless) {
            g_own_borderless = true;
            if (want_fs) { g_fake_fs = true; }
            char bb[256];
            std::snprintf(bb, sizeof(bb),
                          "dxgi: borderless chain: creating %ux%u fmt=%u count=%u flags 0x%X->0x%X "
                          "fs_req=%d windowed=1 (handed to game, fullscreen emulated)",
                          desc->BufferDesc.Width, desc->BufferDesc.Height,
                          static_cast<unsigned>(desc->BufferDesc.Format), desc->BufferCount,
                          desc->Flags, bdesc.Flags, want_fs ? 1 : 0);
            mgpu::fg::fg_log(bb);
        }
    }
    const HRESULT hr = g_orig_create(self, dev, use_desc, out);
    if (SUCCEEDED(hr)) {
        mgpu_capture_present_queue(dev);
        mgpu::gpuprobe::on_queue(dev);
        if (out != nullptr && *out != nullptr) { (void)hook_swapchain(*out); }
    }
    return hr;
}

HRESULT STDMETHODCALLTYPE detour_cs4h(IDXGIFactory2* self, IUnknown* dev, HWND hwnd,
                                      const DXGI_SWAP_CHAIN_DESC1* desc,
                                      const DXGI_SWAP_CHAIN_FULLSCREEN_DESC* fs,
                                      IDXGIOutput* restrict_out, IDXGISwapChain1** out) {
    if (g_orig_cs4h == nullptr) { return E_FAIL; }
    log_device_adapter(dev);
    remember_game_queue(dev);

    if (desc != nullptr) {
        char b[256];
        std::snprintf(b, sizeof(b),
                      "dxgi: CreateSwapChainForHwnd %ux%u fmt=%u count=%u effect=%u flags=0x%X "
                      "scaling=%u alpha=%u hwnd=%p",
                      desc->Width, desc->Height, static_cast<unsigned>(desc->Format),
                      desc->BufferCount, static_cast<unsigned>(desc->SwapEffect), desc->Flags,
                      static_cast<unsigned>(desc->Scaling), static_cast<unsigned>(desc->AlphaMode),
                      static_cast<void*>(hwnd));
        mgpu::fg::fg_log(b);
    }

    // ---- A 方案：返回 XeFG 建的链（1X、真实帧）；同窗口二次建链复用 ----
    if (t_in_xefg_init) {
        // XeFG 自己的嵌套建链：原样直通真 DXGI，绝不再接管。
        return g_orig_cs4h(self, dev, hwnd, desc, fs, restrict_out, out);
    }

    if (own_chain_enabled() && !g_chain_failed && out != nullptr &&
        wants_own_chain(self, dev, hwnd, desc)) {
        IDXGISwapChain* oc = nullptr;
        if (own_chain_try(self, dev, hwnd, desc, fs, &oc) && oc != nullptr) {
            Microsoft::WRL::ComPtr<IDXGISwapChain1> s1;
            if (SUCCEEDED(oc->QueryInterface(IID_PPV_ARGS(&s1))) && s1) {
                *out = s1.Detach();
                oc->Release();
                return S_OK;
            }
            oc->Release();
        }
    }
    // 2026-12-25 (borderless chain, lock_frame proxy_dxgi.cpp:400-419 shape): create the chain
    //   ourselves with a borderless desc and hand it to the game; fullscreen is emulated.
    const DXGI_SWAP_CHAIN_DESC1* use_desc = desc;
    const DXGI_SWAP_CHAIN_FULLSCREEN_DESC* use_fs = fs;
    DXGI_SWAP_CHAIN_DESC1 bdesc{};
    DXGI_SWAP_CHAIN_FULLSCREEN_DESC bfs{};
    if (borderless_chain_enabled() && desc != nullptr && wants_own_chain(self, dev, hwnd, desc)) {
        bdesc = *desc;
        const UINT ms = static_cast<UINT>(DXGI_SWAP_CHAIN_FLAG_ALLOW_MODE_SWITCH);
        bdesc.Flags &= ~ms;
        if (bdesc.Scaling != DXGI_SCALING_NONE) { bdesc.Scaling = DXGI_SCALING_STRETCH; }
        use_desc = &bdesc;
        const bool want_fs = (fs != nullptr && !fs->Windowed);
        if (fs != nullptr && !fs->Windowed) { bfs = *fs; bfs.Windowed = TRUE; use_fs = &bfs; }
        if (!g_own_borderless) {
            g_own_borderless = true;
            if (want_fs) { g_fake_fs = true; }
            char bb[256];
            std::snprintf(bb, sizeof(bb),
                          "dxgi: borderless chain: creating %ux%u fmt=%u count=%u flags 0x%X->0x%X "
                          "fs_req=%d windowed=1 (handed to game, fullscreen emulated)",
                          desc->Width, desc->Height, static_cast<unsigned>(desc->Format),
                          desc->BufferCount, desc->Flags, bdesc.Flags, want_fs ? 1 : 0);
            mgpu::fg::fg_log(bb);
        }
    }
    const HRESULT hr = g_orig_cs4h(self, dev, hwnd, use_desc, use_fs, restrict_out, out);
    if (SUCCEEDED(hr)) {
        mgpu_capture_present_queue(dev);
        mgpu::gpuprobe::on_queue(dev);
        if (out != nullptr && *out != nullptr) { (void)hook_swapchain(*out); }
    }
    return hr;
}

}  // namespace

extern "C" void mgpu_dxgi_hook_install(void) {
    static bool installed = false;
    if (installed) { return; }
    installed = true;
    // ★ 2026-12-23（76）：尽早建立 FgGovernor/FgLink（游戏进程侧 supervisor 状态）
    mgpu::fg::fg_governor_init();

    // 2026-12-25 二分开关：MGPU_DXGI_HOOKS=0 完全不装 dxgi 工厂/交换链钩子（只留 SL/NGX 层）
    (void)mgpu::shimini::buffer();
    if (mgpu::shimini::cfg_flag("MGPU_DXGI_HOOKS", 1) == 0) {
        mgpu::fg::fg_log("dxgi: swapchain/factory hooks DISABLED (MGPU_DXGI_HOOKS=0)");
        return;
    }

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
