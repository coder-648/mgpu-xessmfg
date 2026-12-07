// ============================================================================
//  mgpu_xessmfg / runtime / vrr_host_win.cpp
//
//  **P0：VRR 宿主**（28_VRR_HOST §28.5 / §28.11）。只做一件事：
//      "我按 R Hz 呈现时，面板真的跟着 R 走吗？"
//  不含抓取、不含 XeFG、不含双卡 —— 这样"窗口层能否 VRR"可以独立归因。
//
//  组成（对应文档的分层）：
//    · VrrWindow    —— 覆盖整块显示器的无边框窗（默认**不抢前台**）
//    · VrrSwapChain —— 自建 FLIP_DISCARD；创建时即带 ALLOW_TEARING（运行期免重建）
//    · VrrPolicy    —— 判定状态机 / 呈现模式（include/mgpu/runtime/vrr_host.h，已单测）
//    · PresentClock —— 唯一的提交者；本文件里就是主循环的 present 段
//    · Telemetry    —— 每秒窗口：present p50/p99/max、out_decl/out_meas、DWM proxy
//
//  画面：**不使用任何 shader**（P0 不依赖 mgpu_shaders / dxc）：
//    清屏 + 从 UPLOAD 纹理 CopyTextureRegion 出一条竖直亮条（按 present 计数移动）。
//    亮条的作用：per-present 位移，漏一次 present 就能看见跳步。
//
//  env:
//    MGPU_VRR_RATES=60,90,111,120   MGPU_VRR_SECS=5        // 速率扫描（P0 主用途）
//    MGPU_VRR_MIN_HZ=48             MGPU_VRR_MAX_HZ=120
//    MGPU_VRR_PRESENT=auto|1|2      // 1=强制 Present(1,0)；2=强制 V2；auto=按判定
//    MGPU_VRR_FORCE_OFF=0           // 1 = 强制"无 VRR"路径（回退演练）
//    MGPU_HOST_BUFFERS=3            // BufferCount 2..4
//    MGPU_HOST_LATENCY=0            // 1 = SetMaximumFrameLatency(1)（默认关，历史失败路径）
//    MGPU_HOST_OSD=0                // 1 = 分层 OSD（会破坏独立翻转，仅调试）
//    MGPU_HOST_JSONL=host_metrics.jsonl
//
//  out:
//    [host] rate=111 vrr=active mode=V1 out_decl=111.0 out_meas=110.9
//           present=0.42/1.10/2.30ms comp=9.02ms(proxy) buf=3 band=[2,3] k=1
// ============================================================================
#ifdef _WIN32
#ifndef NOMINMAX
#define NOMINMAX
#endif
#include <windows.h>
#include <d3d12.h>
#include <d3d12sdklayers.h>   // MGPU_HOST_DEBUG_LAYER=1：调试层 + D3D12 消息
#include <dwmapi.h>
#include <dxgi1_6.h>
#include <wrl/client.h>

#include <algorithm>
#include <cmath>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <ctime>
#include <cwchar>
#include <thread>
#include <vector>

#include <intrin.h>        // YieldProcessor（节拍器最后一段自旋）
#include <timeapi.h>       // timeBeginPeriod（与 v3/探针一致；需链接 winmm）

#include "mgpu/core/env_flag.h"
#include "mgpu/runtime/present_budget.h"   // InputIntervalRing（复用，已被单测覆盖）
#include "mgpu/runtime/vrr_host.h"
#include "mgpu/runtime/consumer_control.h"  // 三态机（1X/MEASURE/RUN）
#include "mgpu/runtime/session.h"           // 33：会话生命周期/动作表（观测 + 心跳）
#include "mgpu/runtime/session_registry.h"  // 33 §7：多 worker 成员表（单 worker 影子验证）
#include "mgpu/runtime/k_planner.h"         // 33：参数化升 k 规划器（预限帧→到位再升 k）
#include "mgpu/runtime/cap.h"               // DfSync.cap -> w（决策输入）
#include "mgpu/runtime/producer_runtime.h"  // publish_pace（固定刷新回退时才用）
#include "mgpu/runtime/pacing_governor.h"   // P29：双卡安全治理器（takeover 暂停/恢复）
#include "mgpu/core/fsm.h"                  // measure_stable
#include "mgpu_shared.h"                    // DfSync
#include "mgpu/fg/osd_panel_win.h"         // 可选 OSD（默认关）
#include "mgpu/transport/wgc_capture.h"    // P1：抓游戏窗口（WGC）
#include "mgpu/transport/xm_consumer.h"    // P2b：真 MV/Depth（xm 环）
#include "mgpu/fg/mv_upscale_win.h"        // P2b：槽(67%) -> 输出尺寸 联合上采样
#include "mgpu/fg/codec_win.h"              // UI 支撑域码流解码（v3 §27.9）
#include "mgpu/fg/xefg_constants.h"        // 帧常量（相机/抖动/MV 缩放）——与 v3 同源
#include "mgpu/fg/hudless_reconstruct_win.h" // HUDless/UI 支撑域（v3 §27.8 mode 4）
#include "mgpu/fg/colour_bridge_win.h"     // P1：WGC(BGRA8) -> R10G10B10A2 sink（计算 pass）
#include "mgpu/fg/xess_fg_backend.h"       // P2：XeFG（链所有权转移 + 代理链 Present）
#include "mgpu/fg/amd_flip_meter.h"        // AMD 驱动级 flip meter（探测用）
#include "mgpu/fg/antilag2_meter.h"        // AMD Anti-Lag 2.0（驱动级 present 对齐）
#include <xess_fg/xefg_swapchain.h>        // P2：tag 结构（与 v3 同一头）
#include <xess_fg/xefg_swapchain_d3d12.h>  // P2：xefg_swapchain_d3d12_resource_data_t

using Microsoft::WRL::ComPtr;
using namespace mgpu::runtime;

namespace {

// ---------------------------------------------------------------- 小工具 ----
double now_ms() {
    static LARGE_INTEGER f{};
    if (f.QuadPart == 0) { QueryPerformanceFrequency(&f); }
    LARGE_INTEGER c{}; QueryPerformanceCounter(&c);
    return 1000.0 * static_cast<double>(c.QuadPart) / static_cast<double>(f.QuadPart);
}

// 与生产端同一个时钟（QPC us）：DfSync.df_presented_qpc 是**跨进程心跳**，
//   生产端 credit_live() 会拿它和本地 now_us() 比 200ms 判死，所以必须同源。
uint64_t qpc_us() {
    static LARGE_INTEGER fq{};
    if (fq.QuadPart == 0) { (void)QueryPerformanceFrequency(&fq); }
    LARGE_INTEGER c{};
    (void)QueryPerformanceCounter(&c);
    if (fq.QuadPart == 0) { return 0ull; }
    return static_cast<uint64_t>((c.QuadPart * 1000000) / fq.QuadPart);
}

int env_int(const char* n, int d) {
    const char* v = std::getenv(n);
    if (v == nullptr || v[0] == '\0') { return d; }
    return std::atoi(v);
}

// 精确睡到 target_ms：粗睡到 (target-1ms) -> yield 一小段 -> 最后 ~150µs 自旋。
//   为什么必须这样：timeBeginPeriod(1) 下 sleep_for 会超时 0.5~1.3ms；只要节拍器
//   用"睡醒后的当前时刻"当新锚点，这点超时就会永久累加（实测请求 120Hz 只跑出
//   104Hz，OSD 判读因此失真）。这里把误差压到 <100µs。
void pace_until(double target_ms) {
    for (;;) {
        const double d = target_ms - now_ms();
        if (d <= 0.0) { return; }
        if (d > 1.5) {
            std::this_thread::sleep_for(
                std::chrono::microseconds(static_cast<int>((d - 1.0) * 1000.0)));
        } else if (d > 0.15) {
            std::this_thread::yield();
        } else {
            YieldProcessor();
        }
    }
}

// ---------------------------------------------------------------- 输入转发层 ----
// 设计（按实测定位）：**不动 VRR 窗口、不动游戏窗口**，只把落在 VRR 窗口上的输入
// 事件原样转发给游戏窗口。
//   · VRR 窗口：普通 topmost 弹窗（可点击/可激活），它就是"输入所有者"；
//   · 游戏窗口：完全不动 —— 不激活、不 SetForegroundWindow、不改样式、不改 z 序；
//   · 转发：坐标从 VRR 客户区线性映射到游戏客户区，用 PostMessage 投递。
//   为什么不让游戏变前台：游戏一旦成为前台会进 fullscreen-optimized，DWM 直接翻转，
//   覆盖层就贴不上去（这就是"跳到游戏原生窗口"的成因），而且 fg out/GPU 占用会异常。
namespace fwd {
HWND  target = nullptr;      // 游戏窗口
int   src_w = 0, src_h = 0;  // VRR 窗口客户区
int   dst_w = 0, dst_h = 0;  // 游戏客户区
bool  on = false;
bool  passthrough = false;   // 穿透模式（不转发，游戏前台）
bool  hit_transparent = false;  // CLICK_THROUGH=2：非分层 + HTTRANSPARENT
long  count = 0;             // 已转发事件数（诊断用）
}  // namespace fwd

// 把 VRR 客户区坐标映射成游戏客户区坐标（按尺寸线性缩放，整数运算）。
inline void fwd_client_point(LPARAM lp, int& gx, int& gy) {
    const int x = static_cast<int>(static_cast<short>(LOWORD(lp)));
    const int y = static_cast<int>(static_cast<short>(HIWORD(lp)));
    gx = (fwd::src_w > 0) ? (x * fwd::dst_w / fwd::src_w) : x;
    gy = (fwd::src_h > 0) ? (y * fwd::dst_h / fwd::src_h) : y;
}

// 转发一条消息；lp 是 **客户区** 坐标（鼠标类）。
inline void fwd_post_mouse(UINT msg, WPARAM wp, LPARAM lp) {
    int gx = 0, gy = 0;
    fwd_client_point(lp, gx, gy);
    ++fwd::count;
    (void)PostMessageW(fwd::target, msg, wp, MAKELPARAM(gx, gy));
}

LRESULT CALLBACK WndProc(HWND hw, UINT msg, WPARAM wp, LPARAM lp) {
    if (msg == WM_DESTROY) { PostQuitMessage(0); return 0; }
    // ★ Magpie 的"自维护置顶"：任何对覆盖窗的 z 序改动都强制回 HWND_TOPMOST（除显式 HWND_TOP），
    //   这是让覆盖层始终压住游戏窗口的关键（ScalingWindow.cpp:1308-1311）。
    if (msg == WM_WINDOWPOSCHANGING) {
        auto* pos = reinterpret_cast<WINDOWPOS*>(lp);
        if (pos != nullptr && pos->hwndInsertAfter != HWND_TOP) {
            pos->hwndInsertAfter = HWND_TOPMOST;
        }
        if (pos != nullptr) { pos->flags |= SWP_NOACTIVATE; }
    }
    if (msg == WM_SETCURSOR) {
        SetCursor(LoadCursorW(nullptr, MAKEINTRESOURCEW(32512)));
        return TRUE;
    }
    // CLICK_THROUGH=2：**非分层**的点击穿透。layered 会破坏 independent flip/VRR，
    //   所以优先用 HTTRANSPARENT（跨进程命中测试会继续落到下面的窗口）。
    if (fwd::hit_transparent) {
        if (msg == WM_NCHITTEST) { return HTTRANSPARENT; }
        if (msg == WM_MOUSEACTIVATE) { return MA_NOACTIVATE; }
    }
    // ★ 点击覆盖层：立刻把**游戏根窗口**拉回前台，避免焦点落到任务栏/shell(XamlExplorer...)
    //   导致游戏失焦暂停（菜单卡死）。这是 Magpie 在 WM_LBUTTONDOWN 里 SetFocus(源) 的思路。
    if (fwd::target != nullptr &&
        (msg == WM_LBUTTONDOWN || msg == WM_RBUTTONDOWN ||
         msg == WM_MBUTTONDOWN || msg == WM_XBUTTONDOWN)) {
        HWND groot = GetAncestor(fwd::target, GA_ROOT);
        if (groot != nullptr) { (void)SetForegroundWindow(groot); }
    }
    // ---- 输入转发：鼠标/键盘 -> 游戏窗口（VRR 窗口是输入所有者）----
    if (fwd::on && fwd::target != nullptr) {
        switch (msg) {
        case WM_MOUSEMOVE:
        case WM_LBUTTONDOWN: case WM_LBUTTONUP:
        case WM_RBUTTONDOWN: case WM_RBUTTONUP:
        case WM_MBUTTONDOWN: case WM_MBUTTONUP:
        case WM_LBUTTONDBLCLK: case WM_RBUTTONDBLCLK:
        case WM_XBUTTONDOWN: case WM_XBUTTONUP:
            fwd_post_mouse(msg, wp, lp);
            return 0;
        case WM_MOUSEWHEEL:
        case WM_MOUSEHWHEEL: {
            POINT sp{};
            sp.x = static_cast<LONG>(static_cast<short>(LOWORD(lp)));
            sp.y = static_cast<LONG>(static_cast<short>(HIWORD(lp)));
            (void)ScreenToClient(hw, &sp);
            const LPARAM cl = MAKELPARAM(static_cast<int>(sp.x), static_cast<int>(sp.y));
            fwd_post_mouse(msg, wp, cl);
            return 0;
        }
        case WM_KEYDOWN: case WM_KEYUP:
        case WM_SYSKEYDOWN: case WM_SYSKEYUP:
        case WM_CHAR: case WM_SYSCHAR:
            ++fwd::count;
            (void)PostMessageW(fwd::target, msg, wp, lp);
            return 0;
        default:
            break;
        }
    }
    if (msg == WM_ERASEBKGND) { return 1; }              // 不要让 GDI 参与
    return DefWindowProcW(hw, msg, wp, lp);
}

// 分层 OSD（仅 MGPU_HOST_OSD=1）：独立窗口，永远**不要**在 VRR 验收里开。
HWND create_osd_window() {
    static bool registered = false;
    if (!registered) {
        WNDCLASSW wc{};
        wc.lpfnWndProc = WndProc;
        wc.hInstance = GetModuleHandleW(nullptr);
        wc.lpszClassName = L"mgpu_vrr_host_osd";
        wc.hCursor = LoadCursorW(nullptr, MAKEINTRESOURCEW(32512));
        RegisterClassW(&wc);
        registered = true;
    }
    return CreateWindowExW(WS_EX_LAYERED | WS_EX_TOPMOST | WS_EX_TRANSPARENT |
                               WS_EX_NOACTIVATE | WS_EX_TOOLWINDOW,
                           L"mgpu_vrr_host_osd", L"mgpu vrr host osd", WS_POPUP,
                           0, 0, 8, 8, nullptr, nullptr, GetModuleHandleW(nullptr), nullptr);
}

// 速率列表：MGPU_VRR_RATES="60,90,111,120"
int parse_rates(int (&rates)[12]) {
    int n = 0;
    const char* r = std::getenv("MGPU_VRR_RATES");
    if (r == nullptr || r[0] == '\0') {
        rates[n++] = 60;  rates[n++] = 90;
        rates[n++] = 111; rates[n++] = 120;
        return n;
    }
    char buf[256]{};
    std::snprintf(buf, sizeof(buf), "%s", r);
    for (char* p = buf; p != nullptr && n < 12;) {
        char* q = p;
        while (*q != '\0' && *q != ',' && *q != ' ') { ++q; }
        const bool end = (*q == '\0');
        *q = '\0';
        const int v = std::atoi(p);
        if (v >= 20 && v <= 480) { rates[n++] = v; }
        p = end ? nullptr : (q + 1);
    }
    if (n == 0) { rates[n++] = 111; }
    return n;
}

// DWM 合成周期（**旁证，不是判据**）。失败/不可测返回 0。
//   注意：这里用 QueryPerformanceFrequency（而不是 DWM_TIMING_INFO.qpcFrequency），
//   避免依赖某个 SDK 版本才有的结构体字段；两者在 QPC 上是同一个频率。
double dwm_comp_period_ms() {
    DWM_TIMING_INFO ti{};
    ti.cbSize = sizeof(ti);
    if (FAILED(DwmGetCompositionTimingInfo(nullptr, &ti))) { return 0.0; }
    if (ti.qpcRefreshPeriod == 0u) { return 0.0; }
    LARGE_INTEGER qf{};
    if (!QueryPerformanceFrequency(&qf) || qf.QuadPart <= 0) { return 0.0; }
    const double ms = 1000.0 * static_cast<double>(ti.qpcRefreshPeriod) /
                      static_cast<double>(qf.QuadPart);
    return (ms > 0.1 && ms < 200.0) ? ms : 0.0;
}

// 一秒窗口的 present 耗时统计（只需要 p50/p99/max）
class DurationRing {
public:
    static constexpr uint32_t kN = 512u;
    void reset() { n_ = 0u; i_ = 0u; }
    void push(double ms) {
        v_[i_] = ms;
        i_ = (i_ + 1u) % kN;
        if (n_ < kN) { ++n_; }
    }
    uint32_t count() const { return n_; }
    void percentile(double& p50, double& p99, double& mx) const {
        p50 = p99 = mx = 0.0;
        if (n_ == 0u) { return; }
        std::vector<double> t(v_, v_ + n_);
        std::sort(t.begin(), t.end());
        p50 = t[n_ / 2u];
        const uint32_t i99 = std::min(n_ - 1u, static_cast<uint32_t>(0.99 * n_));
        p99 = t[i99];
        mx  = t[n_ - 1u];
    }
private:
    double   v_[kN]{};
    uint32_t n_ = 0u;
    uint32_t i_ = 0u;
};

struct HostCtx {
    ComPtr<ID3D12Device>              dev;
    ComPtr<ID3D12CommandQueue>        queue;
    ComPtr<ID3D12CommandAllocator>    alloc;
    ComPtr<ID3D12GraphicsCommandList> list;
    ComPtr<ID3D12Fence>               fence;
    uint64_t                          fval = 0;
    HANDLE                            ev = nullptr;
    ComPtr<ID3D12DescriptorHeap>      rtv_heap;
    uint32_t                          rtv_size = 0;
    ComPtr<IDXGISwapChain1>           swap;
    ComPtr<IDXGISwapChain3>           swap3;
    IDXGISwapChain*                   real_swap = nullptr;   // 真实链**裸指针**(不加引用,勿破坏 XeFG 独占;flip meter 探测用)
    bool                              antilag_active = false; // AntiLag2 建成功(驱动 present 对齐)
    bool                              antilag_set_init = false; // 是否已设过 enabled/maxfps(避免每帧 SetState)
    ComPtr<ID3D12Resource>            backbuf[4];
    ComPtr<ID3D12Resource>            bar;      // UPLOAD 纹理（竖直亮条）
    D3D12_PLACED_SUBRESOURCE_FOOTPRINT bar_fp{};
    D3D12_RESOURCE_STATES             state[4] = {
        D3D12_RESOURCE_STATE_COMMON, D3D12_RESOURCE_STATE_COMMON,
        D3D12_RESOURCE_STATE_COMMON, D3D12_RESOURCE_STATE_COMMON };
    uint32_t    bufs = 3;
    uint32_t    bar_w = 16;
    bool        tearing_ok = false;
    PresentMode mode = PresentMode::Vsync;
    HWND        win = nullptr;
    HWND        osd = nullptr;
    uint32_t    W = 0, H = 0;
    uint64_t    frame = 0;

    // ---- P1：抓取直通（MGPU_HOST_SOURCE=game）----
    //   与 P0 的区别只在"帧从哪来"：P0 自己画测试图，P1 抓游戏窗口再 1:1 呈现。
    bool        game_mode = false;
    HWND        game = nullptr;
    ComPtr<ID3D11Device>         d11;
    ComPtr<ID3D11DeviceContext>  d11ctx;
    mgpu::fg::WgcCapture         cap;
    mgpu::fg::ColourBridge       colour;
    uint64_t    cap_frames = 0;    // 累计抓到的帧数（输入率分母）
    uint64_t    n_acq = 0;         // 33 诊断：acquire_next 成功次数（对比 n_pres 判是否 present 旧帧）
    uint64_t    idle_ticks = 0;    // 没有新帧的轮次（VRR 下不 present）

    // ---- P2：XeFG（把自建链交给它，渲染/呈现都走代理链）----
    bool                     fg_on = false;
    int                      fg_k  = 1;
    mgpu::fg::XessFgBackend   fg;
    uint64_t                 fg_pid = 0;   // present_id（每回真 Present +1）
    // P2b-step1：合成 MV/Depth（零运动 + 远深度），只用来验证 k>=2 的 tag/插值链路。
    //   真 MV/Depth 要接 xm 环（P2b-step2）。
    bool                     fake_mv = false;
    ComPtr<ID3D12Resource>   mv_tex;
    ComPtr<ID3D12Resource>   dep_tex;
    ComPtr<ID3D12DescriptorHeap> uav_heap;
    // ---- 双队列（v3 形态）：prep 在 COMPUTE 队列，present 在 DIRECT 队列 ----
    //   为什么必须分开：MV/Depth 拷贝 + 联合上采样 + 颜色 convert 加起来 ~7ms，
    //   如果和 tag/Present 在同一条 list 上，Present 的耗时就被它们撑大（实测 14~17ms），
    //   之后所有"present 是否阻塞"的结论都不干净。
    ComPtr<ID3D12CommandQueue>        q_prep;
    ComPtr<ID3D12Fence>               prep_fence;
    uint64_t                          prep_val = 0;
    ComPtr<ID3D12CommandAllocator>    prep_alloc[2];
    ComPtr<ID3D12GraphicsCommandList> prep_list[2];
    uint32_t                          prep_idx = 0;
    bool                     mv_on = false;
    mgpu::fg::XmConsumer     ring;
    mgpu::fg::MvDepthUpscale up;
    uint32_t                 ssw = 0, ssh = 0;   // stream（槽）尺寸
    uint32_t                 mv_slot = 0;
    uint64_t                 mv_seq = 0;
    uint64_t                 mv_ack_hi = 0;
    uint64_t                 reinit_ms = 0;      // poll_reinit 节拍（生产者重排版检测）
    // ---- HUDless/UI 支撑域（v3 §27.8：UI 不参与插值）----
    mgpu::fg::HudlessReconstruct hud;
    bool                     tag_hudless = false;
    // ---- prefetch（v3 §27.10/§27.14）：上一帧 Present 的空窗里把**下一槽**拷进 pool ----
    //   两台 pool + 两台 upscale 交替：prefetch 写的和 XeFG 正在读的不是同一份。
    bool                     prefetch_on = false;
    ComPtr<ID3D12Resource>   mv_pool[2], dep_pool[2];
    bool                     pool_busy[2] = { false, false };
    mgpu::fg::MvDepthUpscale up2[2];
    bool                     pf_valid = false;
    uint32_t                 pf_slot = 0, pf_pool = 0;
    uint32_t                 flip = 0;
    // 三态决策用的**输入间隔**：来自生产者时钟（frame_qpc_us 差分），不随遥测窗口重置
    mgpu::runtime::InputIntervalRing iv_in;
    double                   last_in_us = 0.0;
    double                   meter_batch_us = 0.0;  // §5.1：真实批间隔（纯真实，不做统计/EMA；喂帧级 meter 网格）
    double                   meter_trend_us = 0.0;  // trend：真实批间隔的低频趋势(低通 α≈0.4，跟趋势滤抖动)
    // Follow（MGPU_FOLLOW=1）：测"实际显示时刻 − 我们目标"的中位残差，对重锚基做去偏(像 OptiScaler FlipMeterFollow)。
    int64_t                  mf_last_base_ns = 0;   // 上批喂给 meter 的基(SyncQPCTime)
    int64_t                  mf_last_period_ns = 0; // 上批的周期
    double                   mf_res[9]{};           // 残差环(中位用)
    uint32_t                 mf_res_n = 0;
    uint32_t                 mf_res_i = 0;
    uint64_t                 k_change_ms = 0;
    // 颜色模式：0=直通 1=HDR10 PQ 2=SDR sRGB（v3 同义；初始化时按输出 HDR 自动）
    uint32_t                 colour_mode_force = 2u;
    // 带夹紧（opt-in）：默认关，对齐 v3 的 k_decide + frame_render_ms 封顶行为
    bool                     k_band_clamp = false;
    bool                     focus_game = false;
    uint64_t                 focus_ms = 0;
    bool                     input_diag = false;
    uint64_t                 diag_ms = 0;
    uint32_t                 game_pid = 0;
    uint64_t                 last_pres_ms = 0;   // 最近一次成功 Present 的时刻
    uint64_t                 n_drain_fail = 0;   // WGC 没新颜色帧
    uint64_t                 n_ring_starve = 0;  // xm 环没新槽（MV/Depth）
    uint64_t                 n_mv_fail = 0;      // 槽在但 MV 拷贝失败
    // ---- credit（与 v3/v1 同一协议：DfSync.df_presented_seq + kDfAckEvent）----
    bool                     credit_on = false;
    HANDLE                   ev_ack = nullptr;
    // UI 支撑域是码流时的解码目标（v3 §27.9）
    ComPtr<ID3D12Resource>   ui_local;
    // ---- 三态控制（1X / MEASURE / RUN）：k 由 producer 的 w 决定 ----
    //   MGPU_HOST_FG_K>0 = 固定档（跳过三态，用于 84/85 这类定向实验）
    //   MGPU_HOST_FG_K 未设/0 = 自动：1X -> MEASURE(≥1.2s, 采 w) -> RUN(k=k_decide(w))
    //   ★ 不发布 pace：VRR 下 producer 必须自由跑（D 跟随它）；pace 只在固定刷新回退时用。
    bool     k_auto  = true;
    bool     fsm_1x  = false;
    bool     fg1x    = false;   // 固定档下因 fg_enabled==0(菜单)临时关 FG 的状态位
    bool     fg_prelimit = false; // ★ 预限帧门：先把输入限到目标(FG仍关/1X)，settle 后再开 FG
    uint64_t prelimit_ms = 0;      // 进入预限帧的时刻（超时兜底）
    int      fg_target_k = 1;      // 预限帧期间的目标档（fg_k 此时=1，settle 后 fg_k=目标）
    bool     mv_starve1x = false; // 生产者停发(MV 环饿)时的"颜色直通"状态(菜单/加载)
    uint32_t mv_starve_run = 0;   // 连续 acquire 失败计数(达到阈值才切 1X，避免瞬时抖动)
    bool     pace_pub = false;
    mgpu::fg::ConsumerControl ctl{};
    mgpu::fg::ConsumerSession csess{};   // 33：会话生命周期（Searching/Handshaking/ConnectedRun）
    uint64_t sess_ms = 0;                // 会话心跳/handshake 节流（ms）
    uint32_t sess_cap_hz = 0;            // 33：会话输出上限（握手基线；setup 算好）
    uint32_t sess_refresh_hz = 120;      // 33：会话标称刷新率
    bool     sess_ready = false;         // 33：已 ConnectedRun（允许启动模式 FSM）
    mgpu::fg::SessionRegistry sreg;      // 33 §7：单 worker 成员表（影子跑通，sweep 只读）
    uint32_t sess_member = 1u;           // sreg 里该渲染 worker 的成员 id
    uint64_t sreg_mm_ms  = 0;            // 影子/真值不一致的限速日志
    mgpu::DfSync* sync = nullptr;
    uint64_t ctl_ms = 0;
    uint64_t meas_start_ms = 0;
    double   w_s[4]{};
    uint32_t w_n = 0;
    // ---- P29：XeFG 批内节奏接管（docs/rewrite/29）。VRR 宿主用 d_ms(批预算) 作 sourcePeriodNs。 ----
    int pacing_mode = 0;                          // MGPU_XEFG_PACING: 0=off 1=observe 2=takeover
    bool pacing_live = false;
    bool pacing_meter = false;                    // DPL-Pacer（MGPU_XEFG_PACING_METER=1）
    bool frame_meter  = false;                    // 帧级 meter（MGPU_FRAME_METER=1，QPC vblank 对齐）
    mgpu::runtime::PacingGovernor pacer_gov{};
    uint64_t p29_drain_prev = 0;                  // 上窗口 n_drain_fail（判 WGC 是否被饿）
    uint64_t p29_starve_prev = 0;                 // 上窗口 n_ring_starve（判 MV 环是否被饿）
    std::FILE* p29csv = nullptr;                  // P29 结构化 CSV（每窗口一行，离线分析）
};

// 33：会话驱动（每 100ms）：心跳 + 握手基线 + 连接状态机。
//   · **无论 phase 都先写 hb_consumer_ms**（GetTickCount64）——否则启动期生产者判消费端"不在"，
//     双方互等（消费者等生产者 fresh、生产者等消费者 hb）。
//   · ConsumerSession::step：Searching→Handshaking 时 send_baseline 落基线(cap/k_init/action/pace)+hs_req++；
//     ack 到达→ConnectedRun，置 sess_ready 才允许启动模式 FSM；生产者失联→回 Searching 并清 ready。
//   · 超时重发由 ConsumerSession 内部（kHandshakeTimeoutMs）处理，这里只负责"落基线"落盘动作。
void host_session_tick(HostCtx& h) {
    if (h.sync == nullptr) { return; }
    const uint64_t sms = static_cast<uint64_t>(GetTickCount64());
    if (h.sess_ms != 0ull && sms - h.sess_ms < 100ull) { return; }
    h.sess_ms = sms;

    const uint32_t id = h.sess_member;
    const mgpu::fg::ConsumerPhase prev = h.sreg.phase(id);

    // 过渡可观测：settling(开始切换) —— 成员表内部 pending 变化时打一次。
    {
        static int s_prev_pending = -1;
        const int cp = static_cast<int>(h.sreg.pending(id));
        if (h.sreg.settling(id) && cp != s_prev_pending) {
            std::printf("[host] session: settling %s -> %s\n",
                        mgpu::fg::to_string(h.sreg.phase(id)), mgpu::fg::to_string(h.sreg.pending(id)));
        }
        s_prev_pending = cp;
    }

    // ★ 转正：SessionRegistry 成为真实驱动 —— 写 hb_consumer/cap/基线 pace/hs_req 到该 worker 通道。
    //   （退役了原来的单条 h.csess 直接驱动；成员表内部用逐级+settle+hold 的 ConsumerSession。）
    h.sreg.sweep(sms, /*publish=*/true);

    const mgpu::fg::ConsumerPhase cur = h.sreg.phase(id);
    h.sess_ready = h.sreg.connected(id);
    if (cur != prev) {
        if (cur == mgpu::fg::ConsumerPhase::Handshaking) {
            std::printf("[host] handshake: baseline k=1 cap=%u req=%u (registry-driven)\n",
                        h.sess_cap_hz, h.sync->hs_req);
        }
        std::printf("[host] session: %s -> %s%s\n",
                    mgpu::fg::to_string(prev), mgpu::fg::to_string(cur),
                    (cur == mgpu::fg::ConsumerPhase::ConnectedRun) ? " (ready; FSM start)" : "");
    }
}

// 提交一次并等 GPU（P0 只在建链后 / 退出前用）。
bool submit_and_wait(HostCtx& h) {
    h.list->Close();
    ID3D12CommandList* ls[1] = { h.list.Get() };
    h.queue->ExecuteCommandLists(1, ls);
    ++h.fval;
    if (FAILED(h.queue->Signal(h.fence.Get(), h.fval))) { return false; }
    if (h.ev == nullptr) { return false; }
    if (h.fence->GetCompletedValue() < h.fval) {
        h.fence->SetEventOnCompletion(h.fval, h.ev);
        return WaitForSingleObject(h.ev, 2000) == WAIT_OBJECT_0;
    }
    return true;
}

// ------------------------------------------------------- P1：抓取直通 ----
// 找游戏窗口（按进程 exe 名匹配；与 consumer_v3 的 find_game_window 同形）
bool exe_matches(DWORD pid, const wchar_t* exe) {
    HANDLE hp = OpenProcess(PROCESS_QUERY_LIMITED_INFORMATION, FALSE, pid);
    if (hp == nullptr) { return false; }
    wchar_t path[MAX_PATH]{};
    DWORD cap = MAX_PATH;
    const BOOL ok = QueryFullProcessImageNameW(hp, 0, path, &cap);
    CloseHandle(hp);
    if (!ok) { return false; }
    const wchar_t* base = wcsrchr(path, L'\\');
    return _wcsicmp(base ? base + 1 : path, exe) == 0;
}

struct FindCtx { const wchar_t* exe; HWND found; };
BOOL CALLBACK enum_game_cb(HWND hw, LPARAM lp) {
    auto* c = reinterpret_cast<FindCtx*>(lp);
    DWORD pid = 0;
    GetWindowThreadProcessId(hw, &pid);
    if (pid != 0u && IsWindowVisible(hw) && exe_matches(pid, c->exe)) {
        RECT r{};
        GetClientRect(hw, &r);
        if ((r.right - r.left) >= 320 && (r.bottom - r.top) >= 240) {
            c->found = hw;
            return FALSE;
        }
    }
    return TRUE;
}
HWND find_game_window(const wchar_t* exe) {
    FindCtx c{ exe, nullptr };
    EnumWindows(enum_game_cb, reinterpret_cast<LPARAM>(&c));
    return c.found;
}

// XeFG 要的 backbuffer tag（与 v3 逐行同形）。**必须**每帧打，否则 Present 返回
//   -14 INCORRECT_INPUT_RESOURCES（"Missing resource of type XEFG_RES_BACK_BUFFER"）。
bool tag_backbuffer_rect(mgpu::fg::XessFgBackend& fg, uint32_t pid, uint32_t w, uint32_t h) {
    xefg_swapchain_d3d12_resource_data_t d{};
    d.type         = XEFG_SWAPCHAIN_RES_BACKBUFFER;
    d.validity     = XEFG_SWAPCHAIN_RV_UNTIL_NEXT_PRESENT;
    d.resourceBase = xefg_swapchain_2d_t{ 0, 0 };
    d.resourceSize = xefg_swapchain_2d_t{ w, h };
    d.pResource    = nullptr;     // backbuffer 由库自己按 present_id 找，不传资源
    return fg.tag_resource(reinterpret_cast<ID3D12CommandList*>(1), pid, &d);
}

// XeFG 的 MV/Depth tag（resource 非空版）。必须传**真实的 command list**，
//   且资源在 tag 时处于 COMMON（incomingState 与 v3 一致）。
bool tag_res(mgpu::fg::XessFgBackend& fg, ID3D12CommandList* list, uint32_t pid,
             ID3D12Resource* res, xefg_swapchain_resource_type_t type) {
    if (res == nullptr) { return false; }
    const D3D12_RESOURCE_DESC desc = res->GetDesc();
    xefg_swapchain_d3d12_resource_data_t d{};
    d.type          = type;
    d.validity      = XEFG_SWAPCHAIN_RV_UNTIL_NEXT_PRESENT;
    d.resourceBase  = xefg_swapchain_2d_t{ 0, 0 };
    d.resourceSize  = xefg_swapchain_2d_t{ static_cast<uint32_t>(desc.Width),
                                          static_cast<uint32_t>(desc.Height) };
    d.pResource     = res;
    d.incomingState = D3D12_RESOURCE_STATE_COMMON;
    return fg.tag_resource(list, pid, &d);
}

// 抽干 WGC，把**最新**一帧拷进颜色桥。
//   ★ 必须**限次**（max_frames）：WGC 的池是生产者/消费者共用的，游戏持续出帧时
//     `while (next())` 可以永远不返回 -> 永远走不到 Present（实测就是只 copy 不呈现）。
//   每次最多取 max_frames（= 池深），拿不到就退出，剩下的下一轮再取。
//   返回 true = 本轮到过帧；false = 没有新帧（VRR 语义：不 present，面板保持上一帧）。
bool drain_game(HostCtx& h, uint32_t max_frames = 4u) {
    bool any = false;
    mgpu::fg::FrameArrival fa{};
    for (uint32_t n = 0; n < max_frames; ++n) {
        if (!h.cap.next(fa)) { break; }
        if (fa.native == nullptr) { continue; }
        if (!h.colour.update(static_cast<ID3D11Texture2D*>(fa.native))) { continue; }
        any = true;
        ++h.cap_frames;
    }
    return any;
}

void barrier_to(HostCtx& h, uint32_t idx, D3D12_RESOURCE_STATES after) {
    if (h.state[idx] == after) { return; }
    D3D12_RESOURCE_BARRIER b{};
    b.Type = D3D12_RESOURCE_BARRIER_TYPE_TRANSITION;
    b.Transition.pResource = h.backbuf[idx].Get();
    b.Transition.Subresource = D3D12_RESOURCE_BARRIER_ALL_SUBRESOURCES;
    b.Transition.StateBefore = h.state[idx];
    b.Transition.StateAfter = after;
    h.list->ResourceBarrier(1, &b);
    h.state[idx] = after;
}

// ---------------------------------------------------------------- 诊断 ----
// UI 支撑域码流解码（v3 `decode_codec_slot` 的 typed 路径，一比一）：
//   buffer(SRV) --cs decode--> dst(UAV/R10)。dst 自己就能当 UAV，省一次 CopyTextureRegion。
//   没有 typed 变体时返回 false（调用方会退回"不 tag HUDless"，绝不喂错数据）。
bool decode_codec_slot(HostCtx& h, ID3D12GraphicsCommandList* cl, ID3D12Resource* buf,
                       ID3D12Resource* dst, uint32_t dw, uint32_t dh) {
    if (cl == nullptr || buf == nullptr || dst == nullptr) { return false; }
    static mgpu::fg::LosslessCodecGpu codec;
    if (!codec.init(h.dev.Get())) { return false; }
    const DXGI_FORMAT f = dst->GetDesc().Format;
    if (!codec.supports_typed(f)) {
        static bool told = false;
        if (!told) {
            told = true;
            std::printf("[host] codec: no typed path for fmt %d -> hudless patch off\n",
                        static_cast<int>(f));
        }
        return false;
    }
    auto bar = [&](ID3D12Resource* r, D3D12_RESOURCE_STATES a, D3D12_RESOURCE_STATES b) {
        if (r == nullptr || a == b) { return; }
        D3D12_RESOURCE_BARRIER t{};
        t.Type = D3D12_RESOURCE_BARRIER_TYPE_TRANSITION;
        t.Transition.pResource = r;
        t.Transition.Subresource = D3D12_RESOURCE_BARRIER_ALL_SUBRESOURCES;
        t.Transition.StateBefore = a;
        t.Transition.StateAfter  = b;
        cl->ResourceBarrier(1, &t);
    };
    bar(buf, D3D12_RESOURCE_STATE_COMMON, D3D12_RESOURCE_STATE_NON_PIXEL_SHADER_RESOURCE);
    bar(dst, D3D12_RESOURCE_STATE_COMMON, D3D12_RESOURCE_STATE_UNORDERED_ACCESS);
    codec.decode(cl, h.dev.Get(), buf, dst, dw, dh, f);
    {
        D3D12_RESOURCE_BARRIER u{};
        u.Type = D3D12_RESOURCE_BARRIER_TYPE_UAV;
        u.UAV.pResource = dst;
        cl->ResourceBarrier(1, &u);
    }
    bar(dst, D3D12_RESOURCE_STATE_UNORDERED_ACCESS, D3D12_RESOURCE_STATE_COMMON);
    bar(buf, D3D12_RESOURCE_STATE_NON_PIXEL_SHADER_RESOURCE, D3D12_RESOURCE_STATE_COMMON);
    return true;
}

//   并 SetEvent(kDfAckEvent)。用"见过的最大 seq"，避免环回绕后 ack 冻结。
void ack_advance(HostCtx& h, uint64_t seq) {
    if (!h.credit_on || h.sync == nullptr || seq == 0ull) { return; }
    if (seq <= h.sync->df_presented_seq) { return; }
    // ★ 必须有这一行：生产端 credit_live() 要求 df_presented_qpc 非 0 且 <200ms 内推进，
    //   缺了它 credit 永远 live=0 -> 生产者 free-run -> 46fps 超供（实测 in=46/out_decl=138）。
    h.sync->df_presented_qpc = qpc_us();
    h.sync->df_presented_seq = seq;
    if (h.ev_ack != nullptr) { SetEvent(h.ev_ack); }
}
// 设备移除原因（0x887A0005 之后必须看它：HUNG / RESET / REMOVED ...）
const char* device_removed_reason_name(HRESULT hr) {
    switch (static_cast<unsigned long>(hr)) {
    case 0x887A0001ul: return "INVALID_CALL";
    case 0x887A0002ul: return "NOT_CURRENTLY_AVAILABLE";
    case 0x887A0004ul: return "UNSUPPORTED";
    case 0x887A0005ul: return "DEVICE_REMOVED";
    case 0x887A0006ul: return "DEVICE_HUNG";
    case 0x887A0007ul: return "DEVICE_RESET";
    case 0x887A0020ul: return "DRIVER_INTERNAL_ERROR";
    default:           return "?";
    }
}

void print_removed_reason(HostCtx& h, const char* where) {
    if (h.dev == nullptr) { return; }
    const HRESULT rr = h.dev->GetDeviceRemovedReason();
    std::printf("[host] device removed reason @%s: hr=0x%08lX (%s)\n", where,
                static_cast<unsigned long>(rr), device_removed_reason_name(rr));
}

// 调试层：MGPU_HOST_DEBUG_LAYER=1 时启用，并在失败时把 D3D12 消息打到 stdout。
//   （需要 Windows 的 "图形工具" 可选功能；没有时 EnableDebugLayer 会失败，不影响运行）
void enable_debug_layer() {
    ComPtr<ID3D12Debug> dbg;
    if (SUCCEEDED(D3D12GetDebugInterface(IID_PPV_ARGS(&dbg))) && dbg != nullptr) {
        dbg->EnableDebugLayer();
        std::printf("[host] D3D12 debug layer ENABLED\n");
    } else {
        std::printf("[host] D3D12 debug layer unavailable (install 'Graphics Tools')\n");
    }
}

void dump_d3d12_messages(ID3D12Device* dev, const char* why) {
    if (dev == nullptr) { return; }
    ComPtr<ID3D12InfoQueue> iq;
    if (FAILED(dev->QueryInterface(IID_PPV_ARGS(&iq))) || iq == nullptr) { return; }
    const UINT64 n = iq->GetNumStoredMessages();
    std::printf("[host] --- D3D12 messages: %llu (after %s) ---\n",
                static_cast<unsigned long long>(n), why);
    for (UINT64 i = 0; i < n; ++i) {
        SIZE_T len = 0;
        if (FAILED(iq->GetMessage(i, nullptr, &len)) || len == 0) { continue; }
        std::vector<char> buf(len);
        auto* msg = reinterpret_cast<D3D12_MESSAGE*>(buf.data());
        if (FAILED(iq->GetMessage(i, msg, &len))) { continue; }
        std::printf("[d3d12] id=%d sev=%d: %s\n", static_cast<int>(msg->ID),
                    static_cast<int>(msg->Severity),
                    (msg->pDescription != nullptr) ? msg->pDescription : "?");
    }
    iq->ClearStoredMessages();
}

}  // namespace

int main() {
    // ★ 必须在任何窗口/坐标 API 之前声明 DPI 感知：4K + 缩放下，未声明感知的进程
    //   会拿到"虚拟化"坐标 —— 全屏窗口尺寸、GetCursorPos、WindowFromPoint 全部对不上，
    //   表现为"点画面没反应、命中测试落到别的窗口"。用动态取符号，兼容旧 SDK。
    {
        using SetDpiCtxFn = BOOL (WINAPI*)(DPI_AWARENESS_CONTEXT);
        HMODULE u32 = GetModuleHandleW(L"user32.dll");
        if (u32 != nullptr) {
            auto fn = reinterpret_cast<SetDpiCtxFn>(
                reinterpret_cast<void*>(GetProcAddress(u32, "SetProcessDpiAwarenessContext")));
            if (fn != nullptr) { (void)fn(DPI_AWARENESS_CONTEXT_PER_MONITOR_AWARE_V2); }
        }
    }
    (void)setvbuf(stdout, nullptr, _IONBF, 0);

    // ------------------------------------------------------------ 参数 ----
    VrrConfig vcfg;
    vcfg.c_max_hz = static_cast<double>(env_int("MGPU_VRR_MAX_HZ", 120));
    vcfg.c_min_hz = static_cast<double>(env_int("MGPU_VRR_MIN_HZ", 48));
    vcfg.kmin = 2u;
    vcfg.kmax = 4u;
    const bool force_off = mgpu::env_flag_value(std::getenv("MGPU_VRR_FORCE_OFF"), false);
    const int  secs      = std::max(1, env_int("MGPU_VRR_SECS", 5));
    const bool host_osd  = mgpu::env_flag_value(std::getenv("MGPU_HOST_OSD"), false);
    const bool latency1  = mgpu::env_flag_value(std::getenv("MGPU_HOST_LATENCY"), false);
    // P2：把链交给 XeFG（自建链路线）。k 暂时固定 1（先验集成面）。
    const bool want_fg   = mgpu::env_flag_value(std::getenv("MGPU_HOST_FG"), false);
    const int  env_present = env_int("MGPU_VRR_PRESENT", 0);   // 0=auto 1=V1 2=V2
    const bool dbg_layer = mgpu::env_flag_value(std::getenv("MGPU_HOST_DEBUG_LAYER"), false);
    const bool no_bar    = mgpu::env_flag_value(std::getenv("MGPU_HOST_NO_BAR"), false);
    const bool trace_on  = mgpu::env_flag_value(std::getenv("MGPU_HOST_TRACE"), false);
    if (dbg_layer) { enable_debug_layer(); }

    // P1：帧来源。test = P0 的合成测试图（默认）；game = 抓游戏窗口 1:1 直通。
    const char* src_env = std::getenv("MGPU_HOST_SOURCE");
    const bool want_game = (src_env != nullptr) && src_env[0] != '\0' &&
                           (mgpu::env_flag_equals(src_env, "game") ||
                            mgpu::env_flag_equals(src_env, "passthrough"));
    wchar_t game_exe_buf[128]{};
    const wchar_t* game_exe = L"Cyberpunk2077.exe";
    if (const char* ge = std::getenv("MGPU_GAME_EXE"); ge != nullptr && ge[0] != '\0') {
        size_t i = 0;
        for (; ge[i] != '\0' && i + 1u < 128u; ++i) {
            game_exe_buf[i] = static_cast<wchar_t>(static_cast<unsigned char>(ge[i]));
        }
        game_exe_buf[i] = L'\0';
        game_exe = game_exe_buf;
    }
    const int game_secs = std::max(3, env_int("MGPU_HOST_SECS", 30));
    int rates[12]{};
    const int nrates = parse_rates(rates);

    std::FILE* jf = nullptr;
    {
        const char* jv = std::getenv("MGPU_HOST_JSONL");
        const char* path = "host_metrics.jsonl";
        bool on = true;
        if (jv != nullptr) {
            if (!mgpu::env_flag_value(jv, true)) { on = false; }
            else if (std::strcmp(jv, "1") != 0) { path = jv; }
        }
        if (on) { jf = std::fopen(path, "a"); }
        if (jf != nullptr) { std::printf("[host] jsonl -> %s\n", path); }
    }

    std::printf("[host] P0 vrr host: vrr=[%.0f,%.0f] rates=", vcfg.c_min_hz, vcfg.c_max_hz);
    for (int i = 0; i < nrates; ++i) { std::printf("%d ", rates[i]); }
    std::printf("secs=%d force_off=%d present=%s latency1=%d osd=%d\n", secs,
                force_off ? 1 : 0,
                (env_present == 1) ? "V1" : ((env_present == 2) ? "V2" : "auto"),
                latency1 ? 1 : 0, host_osd ? 1 : 0);

    (void)timeBeginPeriod(1);
    SetProcessDpiAwarenessContext(DPI_AWARENESS_CONTEXT_PER_MONITOR_AWARE_V2);

    // -------------------------------------------------------- 窗口/显示器 ----
    MONITORINFO mi{};
    mi.cbSize = sizeof(mi);
    if (!GetMonitorInfoW(MonitorFromPoint(POINT{ 0, 0 }, MONITOR_DEFAULTTOPRIMARY), &mi)) {
        std::printf("[host] GetMonitorInfo failed\n");
        return 1;
    }
    const int mw = mi.rcMonitor.right - mi.rcMonitor.left;
    const int mh = mi.rcMonitor.bottom - mi.rcMonitor.top;

    WNDCLASSW wc{};
    wc.lpfnWndProc = WndProc;
    wc.hInstance = GetModuleHandleW(nullptr);
    wc.lpszClassName = L"mgpu_vrr_host";
    wc.hCursor = LoadCursorW(nullptr, MAKEINTRESOURCEW(32512));
    RegisterClassW(&wc);

    HostCtx h;
    h.W = static_cast<uint32_t>(mw);
    h.H = static_cast<uint32_t>(mh);
    // 先建**隐藏**窗口：CreateSwapChainForHwnd 拒绝已映射/TOPMOST 的窗口（27 的教训）。
    //   ★ P2 例外：XeFG 的 InitFromSwapChain 在这个窗口形态上返回 -17
    //   (ERROR_HRESULT_FAILURE)。v3 用的是"普通带框窗口 + ToolWindow，事后改成全屏
    //   popup"，这里在 FG 模式下照抄它（MGPU_HOST_WIN_STYLE=normal|popup 可覆盖）。
    const char* ws_env = std::getenv("MGPU_HOST_WIN_STYLE");
    const bool normal_win = (ws_env != nullptr && mgpu::env_flag_equals(ws_env, "normal")) ||
                            (ws_env == nullptr && want_fg);
    if (normal_win) {
        RECT wr{ 0, 0, static_cast<LONG>(h.W), static_cast<LONG>(h.H) };
        AdjustWindowRect(&wr, WS_OVERLAPPEDWINDOW, FALSE);
        h.win = CreateWindowExW(WS_EX_TOOLWINDOW, L"mgpu_vrr_host", L"mgpu vrr host",
                                WS_OVERLAPPEDWINDOW, mi.rcMonitor.left, mi.rcMonitor.top,
                                wr.right - wr.left, wr.bottom - wr.top,
                                nullptr, nullptr, wc.hInstance, nullptr);
        if (h.win != nullptr) {
            RECT cr{};
            GetClientRect(h.win, &cr);
            const LONG dw = static_cast<LONG>(h.W) - (cr.right - cr.left);
            const LONG dh = static_cast<LONG>(h.H) - (cr.bottom - cr.top);
            if (dw != 0 || dh != 0) {
                SetWindowPos(h.win, nullptr, 0, 0, (wr.right - wr.left) + dw,
                             (wr.bottom - wr.top) + dh, SWP_NOZORDER | SWP_NOMOVE);
            }
        }
    } else {
        h.win = CreateWindowExW(0, L"mgpu_vrr_host", L"mgpu vrr host", WS_POPUP,
                                mi.rcMonitor.left, mi.rcMonitor.top, mw, mh,
                                nullptr, nullptr, wc.hInstance, nullptr);
    }
    if (h.win == nullptr) {
        std::printf("[host] CreateWindow failed %lu\n", GetLastError());
        return 1;
    }
    std::printf("[host] window %dx%d at (%ld,%ld)\n", mw, mh,
                static_cast<long>(mi.rcMonitor.left), static_cast<long>(mi.rcMonitor.top));

    // -------------------------------------------------------- 设备/队列 ----
    ComPtr<IDXGIFactory4> factory;
    if (FAILED(CreateDXGIFactory2(0, IID_PPV_ARGS(&factory)))) {
        std::printf("[host] CreateDXGIFactory2 failed\n");
        return 3;
    }
    ComPtr<IDXGIAdapter1> pick;
    ComPtr<IDXGIOutput>   out;
    for (UINT i = 0;; ++i) {
        ComPtr<IDXGIAdapter1> a;
        if (factory->EnumAdapters1(i, &a) == DXGI_ERROR_NOT_FOUND) { break; }
        ComPtr<IDXGIOutput> o;
        if (SUCCEEDED(a->EnumOutputs(0, &o)) && o != nullptr) {
            DXGI_OUTPUT_DESC od{};
            if (SUCCEEDED(o->GetDesc(&od)) && od.AttachedToDesktop) {
                pick = a; out = o; break;
            }
        }
    }
    if (!pick) {
        std::printf("[host] no display adapter\n");
        return 2;
    }
    {
        DXGI_ADAPTER_DESC1 ad{};
        pick->GetDesc1(&ad);
        DXGI_OUTPUT_DESC od{};
        if (out != nullptr) { out->GetDesc(&od); }
        std::printf("[host] adapter vendor=0x%04X device=0x%04X luid=%08lX:%08lX '%ls'\n",
                    ad.VendorId, ad.DeviceId,
                    static_cast<unsigned long>(ad.AdapterLuid.HighPart),
                    static_cast<unsigned long>(ad.AdapterLuid.LowPart), ad.Description);
        std::printf("[host] monitor '%ls' attached=%d\n", od.DeviceName,
                    od.AttachedToDesktop ? 1 : 0);
    }
    if (FAILED(D3D12CreateDevice(pick.Get(), D3D_FEATURE_LEVEL_12_0, IID_PPV_ARGS(&h.dev)))) {
        std::printf("[host] D3D12CreateDevice failed\n");
        return 3;
    }
    {
        D3D12_COMMAND_QUEUE_DESC qd{};
        qd.Type = D3D12_COMMAND_LIST_TYPE_DIRECT;
        qd.Priority = D3D12_COMMAND_QUEUE_PRIORITY_HIGH;   // 与 v3 的呈现队列一致
        if (FAILED(h.dev->CreateCommandQueue(&qd, IID_PPV_ARGS(&h.queue)))) {
            std::printf("[host] CreateCommandQueue failed\n");
            return 3;
        }
        if (FAILED(h.dev->CreateCommandAllocator(D3D12_COMMAND_LIST_TYPE_DIRECT,
                                                 IID_PPV_ARGS(&h.alloc))) ||
            FAILED(h.dev->CreateCommandList(0, D3D12_COMMAND_LIST_TYPE_DIRECT,
                                            h.alloc.Get(), nullptr, IID_PPV_ARGS(&h.list))) ||
            FAILED(h.dev->CreateFence(0, D3D12_FENCE_FLAG_NONE, IID_PPV_ARGS(&h.fence)))) {
            std::printf("[host] command infra failed\n");
            return 5;
        }
        h.ev = CreateEventW(nullptr, FALSE, FALSE, nullptr);

        // ---- 双队列：prep（COMPUTE，干拷贝/convert/上采样）+ present（DIRECT）----
        D3D12_COMMAND_QUEUE_DESC qp{};
        qp.Type = D3D12_COMMAND_LIST_TYPE_COMPUTE;
        qp.Priority = D3D12_COMMAND_QUEUE_PRIORITY_HIGH;
        if (FAILED(h.dev->CreateCommandQueue(&qp, IID_PPV_ARGS(&h.q_prep))) ||
            FAILED(h.dev->CreateFence(0, D3D12_FENCE_FLAG_NONE, IID_PPV_ARGS(&h.prep_fence)))) {
            std::printf("[host] prep queue/fence failed\n");
            return 5;
        }
        for (int i = 0; i < 2; ++i) {
            if (FAILED(h.dev->CreateCommandAllocator(D3D12_COMMAND_LIST_TYPE_COMPUTE,
                                                    IID_PPV_ARGS(&h.prep_alloc[i]))) ||
                FAILED(h.dev->CreateCommandList(0, D3D12_COMMAND_LIST_TYPE_COMPUTE,
                                                h.prep_alloc[i].Get(), nullptr,
                                                IID_PPV_ARGS(&h.prep_list[i])))) {
                std::printf("[host] prep list %d failed\n", i);
                return 5;
            }
            (void)h.prep_list[i]->Close();
        }
    }
    // D3D11（WGC 抓取 + 颜色桥）——v3 在**建链之前**就有它，这里也提前建好（FG 模式下
    // XeFG 的初始化依赖同一台机器上已存在的 D3D11 设备，实测缺它会 -17）。
    {
        const UINT flags11 = D3D11_CREATE_DEVICE_BGRA_SUPPORT;
        if (FAILED(D3D11CreateDevice(pick.Get(), D3D_DRIVER_TYPE_UNKNOWN, nullptr, flags11,
                                     nullptr, 0, D3D11_SDK_VERSION, &h.d11, nullptr,
                                     &h.d11ctx))) {
            std::printf("[host] D3D11CreateDevice failed\n");
            return 3;
        }
    }
    // lock_frame 的 --latency 1：必须在**建链之前**设（v3 同序；MGPU_HOST_LATENCY=0 可关）
    if (latency1) {
        ComPtr<IDXGIDevice1> dxgi_dev;
        if (SUCCEEDED(h.dev.As(&dxgi_dev)) && dxgi_dev != nullptr &&
            SUCCEEDED(dxgi_dev->SetMaximumFrameLatency(1u))) {
            std::printf("[host] SetMaximumFrameLatency(1)  (A/B only; default off)\n");
        }
    }

    // ---------------------------------------------------------- 交换链 ----
    h.bufs = static_cast<uint32_t>(std::clamp(env_int("MGPU_HOST_BUFFERS", 3), 2, 4));
    {
        ComPtr<IDXGIFactory5> f5;
        if (SUCCEEDED(factory.As(&f5)) && f5 != nullptr) {
            BOOL ok = FALSE;
            if (SUCCEEDED(f5->CheckFeatureSupport(DXGI_FEATURE_PRESENT_ALLOW_TEARING, &ok,
                                                  sizeof(ok)))) {
                h.tearing_ok = (ok != FALSE);
            }
        }
    }
    DXGI_SWAP_CHAIN_DESC1 scd{};
    scd.Width  = h.W;
    scd.Height = h.H;
    scd.Format = DXGI_FORMAT_R10G10B10A2_UNORM;   // 与 XeFG 链同格式（P2 可直接复用）
    scd.SampleDesc.Count = 1;
    scd.BufferUsage = DXGI_USAGE_RENDER_TARGET_OUTPUT;
    scd.BufferCount = h.bufs;
    scd.SwapEffect  = DXGI_SWAP_EFFECT_FLIP_DISCARD;
    scd.AlphaMode   = DXGI_ALPHA_MODE_IGNORE;
    scd.Scaling     = DXGI_SCALING_STRETCH;   // 显式给（0=未指定，某些库内部建代理链会挑）
    // §28.6：flag 必须在**创建时**带上，否则运行期想切 V2 只能重建链（丢 VRR 状态）。
    //   ★ P2 例外：XeFG 的 InitFromSwapChain 不接受带 ALLOW_TEARING 的链（实测 -17
    //   ERROR_HRESULT_FAILURE）。所以 FG 模式下默认不带它（V1 用 Present(1,0) 也不需要）。
    bool chain_tearing = h.tearing_ok;
    if (want_fg) { chain_tearing = false; }
    if (mgpu::env_flag_value(std::getenv("MGPU_HOST_TEARING_FLAG"), chain_tearing)) {
        scd.Flags |= DXGI_SWAP_CHAIN_FLAG_ALLOW_TEARING;
        chain_tearing = true;
    } else {
        chain_tearing = false;
    }
    std::printf("[host] chain ALLOW_TEARING flag = %d (adapter supports = %d)\n",
                chain_tearing ? 1 : 0, h.tearing_ok ? 1 : 0);
    // ★ P29 DPL meter：MGPU_HOST_WAITABLE=1 时给自建链带 FRAME_LATENCY_WAITABLE_OBJECT，
    //   backend 从 proxy 取 waitable 做每帧门控（批内 k 帧按真实显示周期摊开，VRR 跟随）。
    //   链没带 flag 时 GetFrameLatencyWaitableObject 返回 null → 门控自动关闭（A/B 安全）。
    if (mgpu::env_flag_value(std::getenv("MGPU_HOST_WAITABLE"), false)) {
        scd.Flags |= DXGI_SWAP_CHAIN_FLAG_FRAME_LATENCY_WAITABLE_OBJECT;
        std::printf("[host] chain FRAME_LATENCY_WAITABLE_OBJECT flag = 1 (P29 meter)\n");
    }
    h.tearing_ok = chain_tearing;   // 之后 Present 传 flag 必须与链一致（v3 的教训）
    const HRESULT hsc = factory->CreateSwapChainForHwnd(h.queue.Get(), h.win, &scd,
                                                        nullptr, nullptr, &h.swap);
    std::printf("[host] CreateSwapChainForHwnd hr=0x%08lX bufs=%u fmt=R10G10B10A2 tearing=%d\n",
                static_cast<unsigned long>(hsc), h.bufs, h.tearing_ok ? 1 : 0);
    if (FAILED(hsc)) { return 4; }
    h.swap.As(&h.swap3);
    // ---- 颜色模式（v3 §27 同源）：按输出 HDR 自动，MGPU_V2_COLOUR_MODE=0/1/2 覆盖 ----
    {
        bool hdr = false;
        ComPtr<IDXGIOutput6> o6;
        if (out != nullptr && SUCCEEDED(out.As(&o6)) && o6 != nullptr) {
            DXGI_OUTPUT_DESC1 od1{};
            if (SUCCEEDED(o6->GetDesc1(&od1))) {
                hdr = (od1.ColorSpace == DXGI_COLOR_SPACE_RGB_FULL_G2084_NONE_P2020);
            }
        }
        h.colour_mode_force = hdr ? 1u : 2u;
        if (const char* e = std::getenv("MGPU_V2_COLOUR_MODE");
            e != nullptr && e[0] >= '0' && e[0] <= '2') {
            h.colour_mode_force = static_cast<uint32_t>(e[0] - '0');
        }
        h.colour.set_mode(h.colour_mode_force);
        std::printf("[host] colour mode=%u (%s)\n", h.colour_mode_force,
                    (h.colour_mode_force == 1u) ? "HDR10 PQ"
                    : ((h.colour_mode_force == 2u) ? "SDR sRGB" : "passthrough"));
    }

    // ---- P2：把链交给 XeFG（自建链路线：只给 application_swapchain，不给 desc）----
    //   之后一律用**代理链**：GetBuffer / GetCurrentBackBufferIndex / Present 全走它。
    //   颜色空间也改到代理链上设（v3 同序：先 init 再 SetColorSpace1）。
    if (want_fg) {
        {
            DXGI_SWAP_CHAIN_DESC1 d1{};
            if (SUCCEEDED(h.swap->GetDesc1(&d1))) {
                std::printf("[host] chain desc: %ux%u fmt=%d bufs=%u effect=%d flags=0x%X"
                            " scaling=%d alpha=%d\n",
                            d1.Width, d1.Height, static_cast<int>(d1.Format), d1.BufferCount,
                            static_cast<int>(d1.SwapEffect), d1.Flags,
                            static_cast<int>(d1.Scaling), static_cast<int>(d1.AlphaMode));
            }
        }
        // 基线字段（retry 复用的不变部分）
        mgpu::fg::XessFgInitDesc base{};
        base.device = h.dev.Get();
        base.command_queue = h.queue.Get();
        base.max_interpolated = 0xFFFFFFFFu;        // USE_MAX_SUPPORTED
        base.depth_inverted = mgpu::env_flag_value(std::getenv("MGPU_DEPTH_INVERTED"), false);
        std::printf("[host] fg init: depth_inverted=%d max_interp=USE_MAX\n", (int)base.depth_inverted);
        // ★ P29：移交并 init。若链带 FRAME_LATENCY_WAITABLE_OBJECT 被 XeFG 拒（极少见：
        //   tearing 曾 -17，但 waitable 是良性 flag），自动去掉该 flag 重建链、重试一次；
        //   backend init 失败会 shutdown 并重新 LoadLibrary，故 re-init 干净。
        bool fg_inited = false;
        bool tried_waitable = (scd.Flags & DXGI_SWAP_CHAIN_FLAG_FRAME_LATENCY_WAITABLE_OBJECT) != 0;
        for (int attempt = 0; attempt < 2 && !fg_inited; ++attempt) {
            if (attempt == 1) {
                // 去掉 waitable flag 重建链（延用 latency=1 仍有 meter，只是没有显式 waitable 门控）
                std::printf("[host] fg: retry WITHOUT waitable flag\n");
                scd.Flags &= ~DXGI_SWAP_CHAIN_FLAG_FRAME_LATENCY_WAITABLE_OBJECT;
                h.swap.Reset();
                h.swap3.Reset();
                if (FAILED(factory->CreateSwapChainForHwnd(h.queue.Get(), h.win, &scd,
                                                           nullptr, nullptr, &h.swap))) {
                    std::printf("[host] fg: recreate chain (no waitable) failed\n");
                    break;
                }
            }
            mgpu::fg::XessFgInitDesc fd = base;
            fd.swapchain_desc = nullptr;            // ← 走 InitFromSwapChain（移交），不是 desc
            {
                ComPtr<IDXGISwapChain4> sc4;
                h.swap3.Reset();                    // 交出去之前别留第二份引用（v3 只有一份）
                h.real_swap = h.swap.Get();          // 裸指针记真实链(不加引用,不破坏 XeFG 独占)
                if (SUCCEEDED(h.swap.As(&sc4)) && sc4 != nullptr) {
                    h.swap.Reset();
                    fd.application_swapchain = sc4.Detach();
                    std::printf("[host] fg: hand over IDXGISwapChain4 ok (attempt %d)\n", attempt);
                } else {
                    fd.application_swapchain = h.swap.Detach();
                    std::printf("[host] fg: WARN hand over IDXGISwapChain1 (attempt %d)\n", attempt);
                }
            }
            fg_inited = h.fg.init(fd);
            if (!fg_inited) {
                std::printf("[host] fg.init failed (attempt %d, waitable_chain=%d)\n",
                            attempt, (int)tried_waitable);
            }
        }
        if (!fg_inited) {
            std::printf("[host] fg.init failed after retries (cannot continue)\n");
            return 7;
        }
        h.fg.set_allow_tearing(h.tearing_ok);
        IDXGISwapChain* proxy = h.fg.proxy_swapchain();
        if (proxy == nullptr) {
            std::printf("[host] fg: no proxy swapchain\n");
            h.fg.shutdown();
            return 7;
        }
        ComPtr<IDXGISwapChain1> p1;
        if (FAILED(proxy->QueryInterface(IID_PPV_ARGS(&p1))) || p1 == nullptr) {
            std::printf("[host] fg: proxy QI failed\n");
            h.fg.shutdown();
            return 7;
        }
        h.swap = p1;
        h.swap3.Reset();
        h.swap.As(&h.swap3);
        // ★ XeFG 的 Present **强制要求 MV/Depth tag**（库日志："Missing resource of type
        //   XEFG_RES_MOTION_VECTOR"，返回 -4），所以"使能 FG + k=1"这条路不存在。
        //   k=1 时必须 set_enabled(false)：库只替我们持有代理链并 Present（v3 的 1X 同形）。
        // 三态：MGPU_HOST_FG_K>0 = 固定档（跳过 FSM）；未设/0 = 自动（1X->MEASURE->RUN）
        const int k_env = env_int("MGPU_HOST_FG_K", -1);
        h.k_auto = (k_env < 0 || k_env == 0);
        h.k_band_clamp = mgpu::env_flag_value(std::getenv("MGPU_HOST_K_BAND"), false);
        h.fg_k = h.k_auto ? 1 : std::max(2, k_env);
        h.fg_target_k = h.fg_k;
        (void)h.fg.set_interp(h.fg_k > 1 ? (h.fg_k - 1u) : 0u);
        (void)h.fg.set_enabled(h.fg_k > 1);
        // ★ FG 模式默认发布 pace（v3 同形）：生产端的 credit 闸门要靠 pace.k / refresh
        //   才能算出合适的 in_flight（实测不发布时 inflight=6 过松，发布后能稳定限速）。
        //   MGPU_HOST_PACE=0 可关掉做 A/B。
        h.pace_pub = mgpu::env_flag_value(std::getenv("MGPU_HOST_PACE"), true);
        if (h.k_auto) {
            mgpu::fg::ConsumerConfig cc{};
            cc.c_hz       = vcfg.c_max_hz;
            cc.refresh_hz = static_cast<uint32_t>(vcfg.c_max_hz);
            cc.kmin = 2u;
            cc.kmax = 4u;   // VRR 带内可选档（37fps x2..4）
            h.ctl = mgpu::fg::ConsumerControl(cc);
        }
        h.fg_on = true;
        std::printf("[host] fg: k=%d auto=%d pace_pub=%d\n", h.fg_k, h.k_auto ? 1 : 0,
                    h.pace_pub ? 1 : 0);
        std::printf("[host] fg: k=%d enabled=%d (k>=2 需要 MV/Depth tag，P2b)\n",
                    h.fg_k, (h.fg_k > 1) ? 1 : 0);
        if (mgpu::env_flag_value(std::getenv("MGPU_HOST_FG_LOG"), true)) {
            (void)h.fg.enable_log(1u);               // info：把库的判断依据打出来
        }
        std::printf("[host] fg ready (k=%d), proxy=%p\n", h.fg_k, static_cast<void*>(proxy));
        // P29：批内节奏接管（observe/takeover）。VRR 宿主 sourcePeriodNs 用 d_ms（批预算），非固定 tick。
        if (const char* pm = std::getenv("MGPU_XEFG_PACING")) {
            if (std::strcmp(pm, "takeover") == 0) { h.pacing_mode = 2; }
            else if (std::strcmp(pm, "observe") == 0) { h.pacing_mode = 1; }
            else { h.pacing_mode = std::atoi(pm) != 0 ? 2 : 0; }
        }
        if (h.pacing_mode > 0 && want_game) {
            const bool want_takeover = (h.pacing_mode >= 2);
            // 默认 schedule-only（只装 Present+Sched，把批内交回 provider 调度器）；
            // MGPU_XEFG_PACING_TS=1 才额外 hook timestamp 改写 deadline（与 frame_render_ms 双控，谨慎）。
            const bool ts_fix = mgpu::env_flag_value(std::getenv("MGPU_XEFG_PACING_TS"), false);
            const bool sched  = mgpu::env_flag_value(std::getenv("MGPU_XEFG_PACING_SCHED"), true);
            const bool meter  = mgpu::env_flag_value(std::getenv("MGPU_XEFG_PACING_METER"), false);
            h.pacing_meter = meter;
            h.fg.pacing_set_deadline_fix(ts_fix);
            h.fg.pacing_set_sched(sched && !meter);
            h.fg.pacing_set_meter(meter);
            // ★ 帧级 meter（正确做法）：Detour 每张输出帧对齐 QPC/flip vblank 网格，独立于 governor。
            const bool frame_meter = mgpu::env_flag_value(std::getenv("MGPU_FRAME_METER"), false);
            h.frame_meter = frame_meter;
            h.fg.pacing_set_frame_meter(frame_meter);
            std::printf("[host] P29 sched=%d ts=%d meter=%d frame_meter=%d\n",
                        (sched && !meter) ? 1 : 0, ts_fix ? 1 : 0, meter ? 1 : 0, frame_meter ? 1 : 0);
            h.pacing_live = h.fg.enable_pacing(!want_takeover, 2u);
            if (h.pacing_live) {
                std::printf("[host] P29: pacing live mode=%u takeover=%d\n",
                            h.fg.pacing_mode(), want_takeover ? 1 : 0);
                std::fflush(stdout);
            }
        }
    }
    if (h.swap3 != nullptr) {
        const DXGI_COLOR_SPACE_TYPE cs = (h.colour_mode_force == 1u)
            ? DXGI_COLOR_SPACE_RGB_FULL_G2084_NONE_P2020
            : DXGI_COLOR_SPACE_RGB_FULL_G22_NONE_P709;
        if (SUCCEEDED(h.swap3->SetColorSpace1(cs))) {
            std::printf("[host] swapchain colour space = %s\n",
                        (h.colour_mode_force == 1u) ? "RGB_FULL_G2084_NONE_P2020 (HDR10)"
                                                    : "RGB_FULL_G22_NONE_P709 (SDR)");
        } else {
            std::printf("[host] SetColorSpace1 FAILED\n");
        }
    }

    // ------------------------------------------------- RTV / 后缓冲 ----
    {
        D3D12_DESCRIPTOR_HEAP_DESC hd{};
        hd.Type = D3D12_DESCRIPTOR_HEAP_TYPE_RTV;
        hd.NumDescriptors = h.bufs;
        if (FAILED(h.dev->CreateDescriptorHeap(&hd, IID_PPV_ARGS(&h.rtv_heap)))) {
            std::printf("[host] CreateDescriptorHeap(RTV) failed\n");
            return 5;
        }
        h.rtv_size = h.dev->GetDescriptorHandleIncrementSize(D3D12_DESCRIPTOR_HEAP_TYPE_RTV);
        D3D12_CPU_DESCRIPTOR_HANDLE cpu = h.rtv_heap->GetCPUDescriptorHandleForHeapStart();
        for (uint32_t i = 0; i < h.bufs; ++i) {
            if (FAILED(h.swap->GetBuffer(i, IID_PPV_ARGS(&h.backbuf[i])))) {
                std::printf("[host] GetBuffer(%u) failed\n", i);
                return 4;
            }
            D3D12_RENDER_TARGET_VIEW_DESC rd{};
            rd.Format = scd.Format;
            rd.ViewDimension = D3D12_RTV_DIMENSION_TEXTURE2D;
            h.dev->CreateRenderTargetView(h.backbuf[i].Get(), &rd, cpu);
            cpu.ptr += h.rtv_size;
        }
    }

    // 竖直亮条：UPLOAD 纹理（每帧一次 CopyTextureRegion，不需要 shader）
    {
        D3D12_RESOURCE_DESC td{};
        td.Dimension = D3D12_RESOURCE_DIMENSION_TEXTURE2D;
        td.Width  = h.bar_w;
        td.Height = h.H;
        td.DepthOrArraySize = 1;
        td.MipLevels = 1;
        td.Format = scd.Format;
        td.SampleDesc.Count = 1;
        td.Layout = D3D12_TEXTURE_LAYOUT_UNKNOWN;
        td.Flags  = D3D12_RESOURCE_FLAG_NONE;
        UINT   rows = 0;
        UINT64 row_bytes = 0, total = 0;
        h.dev->GetCopyableFootprints(&td, 0, 1, 0, &h.bar_fp, &rows, &row_bytes, &total);
        D3D12_RESOURCE_DESC bd{};
        bd.Dimension = D3D12_RESOURCE_DIMENSION_BUFFER;
        bd.Width = total;
        bd.Height = 1;
        bd.DepthOrArraySize = 1;
        bd.MipLevels = 1;
        bd.Format = DXGI_FORMAT_UNKNOWN;
        bd.SampleDesc.Count = 1;
        bd.Layout = D3D12_TEXTURE_LAYOUT_ROW_MAJOR;
        D3D12_HEAP_PROPERTIES hp{};
        hp.Type = D3D12_HEAP_TYPE_UPLOAD;
        if (FAILED(h.dev->CreateCommittedResource(&hp, D3D12_HEAP_FLAG_NONE, &bd,
                                                  D3D12_RESOURCE_STATE_GENERIC_READ, nullptr,
                                                  IID_PPV_ARGS(&h.bar)))) {
            std::printf("[host] create bar upload failed\n");
            return 5;
        }
        void* p = nullptr;
        if (SUCCEEDED(h.bar->Map(0, nullptr, &p)) && p != nullptr) {
            const uint32_t white = 0xFFFFFFFFu;   // R10G10B10A2_UNORM 全 1
            for (UINT y = 0; y < rows; ++y) {
                auto* dst = reinterpret_cast<uint32_t*>(
                    static_cast<uint8_t*>(p) +
                    static_cast<size_t>(y) * h.bar_fp.Footprint.RowPitch);
                for (UINT64 x = 0; x < row_bytes / 4u; ++x) { dst[x] = white; }
            }
            h.bar->Unmap(0, nullptr);
        } else {
            std::printf("[host] bar upload Map failed\n");
            return 5;
        }
    }
    // 后缓冲进 PRESENT（FLIP 模型硬性要求；27 的探针踩过 B 段 presents=0）
    {
        h.alloc->Reset();
        h.list->Reset(h.alloc.Get(), nullptr);
        for (uint32_t i = 0; i < h.bufs; ++i) {
            barrier_to(h, i, D3D12_RESOURCE_STATE_PRESENT);
        }
        if (!submit_and_wait(h)) {
            std::printf("[host] initial transition failed\n");
            return 5;
        }
    }

    // ---- P2b-step1：合成 MV/Depth（零运动 / 远深度）----
    //   目的：在没有 xm 环的情况下验证 "k>=2 的 tag + 插值 + 输出率" 这条链路。
    //   真 MV/Depth（P2b-step2）要接 XmConsumer + MvDepthUpscale。
    if (want_fg && (h.k_auto || h.fg_k > 1)) {
        h.fake_mv = mgpu::env_flag_value(std::getenv("MGPU_HOST_FAKE_MV"), true);
        if (h.fake_mv) {
            auto make_plane = [&](DXGI_FORMAT f, ComPtr<ID3D12Resource>& out) -> bool {
                D3D12_RESOURCE_DESC rd{};
                rd.Dimension = D3D12_RESOURCE_DIMENSION_TEXTURE2D;
                rd.Width = h.W; rd.Height = h.H;
                rd.DepthOrArraySize = 1; rd.MipLevels = 1;
                rd.Format = f; rd.SampleDesc.Count = 1;
                rd.Flags = D3D12_RESOURCE_FLAG_ALLOW_UNORDERED_ACCESS;
                D3D12_HEAP_PROPERTIES hp{}; hp.Type = D3D12_HEAP_TYPE_DEFAULT;
                hp.CreationNodeMask = 1; hp.VisibleNodeMask = 1;
                return SUCCEEDED(h.dev->CreateCommittedResource(&hp, D3D12_HEAP_FLAG_NONE, &rd,
                           D3D12_RESOURCE_STATE_COMMON, nullptr, IID_PPV_ARGS(&out)));
            };
            if (!make_plane(DXGI_FORMAT_R16G16_FLOAT, h.mv_tex) ||
                !make_plane(DXGI_FORMAT_R32_FLOAT, h.dep_tex)) {
                std::printf("[host] fake MV/Depth create failed\n");
                return 8;
            }
            D3D12_DESCRIPTOR_HEAP_DESC hd{};
            hd.Type = D3D12_DESCRIPTOR_HEAP_TYPE_CBV_SRV_UAV;
            hd.NumDescriptors = 2;
            hd.Flags = D3D12_DESCRIPTOR_HEAP_FLAG_SHADER_VISIBLE;
            if (FAILED(h.dev->CreateDescriptorHeap(&hd, IID_PPV_ARGS(&h.uav_heap)))) {
                std::printf("[host] UAV heap create failed\n");
                return 8;
            }
            const UINT inc = h.dev->GetDescriptorHandleIncrementSize(
                D3D12_DESCRIPTOR_HEAP_TYPE_CBV_SRV_UAV);
            D3D12_CPU_DESCRIPTOR_HANDLE cpu = h.uav_heap->GetCPUDescriptorHandleForHeapStart();
            D3D12_UNORDERED_ACCESS_VIEW_DESC uv{};
            uv.ViewDimension = D3D12_UAV_DIMENSION_TEXTURE2D;
            uv.Format = DXGI_FORMAT_R16G16_FLOAT;
            h.dev->CreateUnorderedAccessView(h.mv_tex.Get(), nullptr, &uv, cpu);
            D3D12_CPU_DESCRIPTOR_HANDLE cpu2 = cpu; cpu2.ptr += inc;
            uv.Format = DXGI_FORMAT_R32_FLOAT;
            h.dev->CreateUnorderedAccessView(h.dep_tex.Get(), nullptr, &uv, cpu2);

            (void)h.alloc->Reset();
            (void)h.list->Reset(h.alloc.Get(), nullptr);
            ID3D12DescriptorHeap* heaps[1] = { h.uav_heap.Get() };
            h.list->SetDescriptorHeaps(1, heaps);
            D3D12_GPU_DESCRIPTOR_HANDLE gpu = h.uav_heap->GetGPUDescriptorHandleForHeapStart();
            const FLOAT zero4[4] = { 0.0f, 0.0f, 0.0f, 0.0f };
            h.list->ClearUnorderedAccessViewFloat(gpu, cpu, h.mv_tex.Get(), zero4, 0, nullptr);
            D3D12_GPU_DESCRIPTOR_HANDLE gpu2 = gpu; gpu2.ptr += inc;
            const FLOAT far4[4] = { 1.0f, 0.0f, 0.0f, 0.0f };
            h.list->ClearUnorderedAccessViewFloat(gpu2, cpu2, h.dep_tex.Get(), far4, 0, nullptr);
            {
                D3D12_RESOURCE_BARRIER b{};
                b.Type = D3D12_RESOURCE_BARRIER_TYPE_TRANSITION;
                b.Transition.Subresource = D3D12_RESOURCE_BARRIER_ALL_SUBRESOURCES;
                b.Transition.pResource = h.mv_tex.Get();
                b.Transition.StateBefore = D3D12_RESOURCE_STATE_UNORDERED_ACCESS;
                b.Transition.StateAfter  = D3D12_RESOURCE_STATE_COMMON;
                h.list->ResourceBarrier(1, &b);
                b.Transition.pResource = h.dep_tex.Get();
                h.list->ResourceBarrier(1, &b);
            }
            if (!submit_and_wait(h)) {
                std::printf("[host] fake MV/Depth clear failed\n");
                return 8;
            }
            std::printf("[host] fake MV/Depth ready (%ux%u: zero motion, far depth)\n", h.W, h.H);
        }
    }
    // ---- P2b-step2：真 MV/Depth（等 xm producer，然后 槽 -> 本地 -> 联合上采样）----
    if (want_fg && (h.k_auto || h.fg_k > 1) &&
        mgpu::env_flag_value(std::getenv("MGPU_HOST_FG_MV"), false)) {
        for (int i = 0; i < 600 && h.ring.slots() == 0u; ++i) {   // 最多 ~30s
            (void)h.ring.init(h.dev.Get());
            if (h.ring.slots() == 0u) { Sleep(50); }
        }
        if (h.ring.slots() == 0u) {
            std::printf("[host] xm producer not ready (start 03_run_game first)\n");
            return 9;
        }
        h.ssw = h.ring.stream_width(mgpu::fg::xm::kStreamMv);
        h.ssh = h.ring.stream_height(mgpu::fg::xm::kStreamMv);
        if (h.ssw == 0u || h.ssh == 0u) {
            std::printf("[host] xm stream has no MV geometry\n");
            return 9;
        }
        if (!h.up.init(h.dev.Get(), h.W, h.H)) {
            std::printf("[host] MvDepthUpscale init failed\n");
            return 9;
        }
        h.mv_on = true;
        h.fake_mv = false;   // 真 MV 优先，不再用合成平面
        std::printf("[host] MV/Depth from xm ring: slots=%u stream=%ux%u -> upscale %ux%u\n",
                    h.ring.slots(), h.ssw, h.ssh, h.W, h.H);
        // ---- v3 §27.10/§27.14：两台 pool（槽尺寸）+ 两台 upscale，供 prefetch 交替 ----
        h.prefetch_on = mgpu::env_flag_value(std::getenv("MGPU_HOST_PREFETCH"), true);
        if (h.prefetch_on) {
            for (int i = 0; i < 2; ++i) {
                D3D12_RESOURCE_DESC rd{};
                rd.Dimension = D3D12_RESOURCE_DIMENSION_TEXTURE2D;
                rd.Width = h.ssw; rd.Height = h.ssh;
                rd.DepthOrArraySize = 1; rd.MipLevels = 1;
                rd.SampleDesc.Count = 1;
                rd.Format = DXGI_FORMAT_R16G16_FLOAT;
                D3D12_HEAP_PROPERTIES hp{};
                hp.Type = D3D12_HEAP_TYPE_DEFAULT;
                hp.CreationNodeMask = 1; hp.VisibleNodeMask = 1;
                if (FAILED(h.dev->CreateCommittedResource(&hp, D3D12_HEAP_FLAG_NONE, &rd,
                        D3D12_RESOURCE_STATE_COMMON, nullptr, IID_PPV_ARGS(&h.mv_pool[i])))) {
                    h.prefetch_on = false; break;
                }
                rd.Format = DXGI_FORMAT_R32_FLOAT;
                if (FAILED(h.dev->CreateCommittedResource(&hp, D3D12_HEAP_FLAG_NONE, &rd,
                        D3D12_RESOURCE_STATE_COMMON, nullptr, IID_PPV_ARGS(&h.dep_pool[i])))) {
                    h.prefetch_on = false; break;
                }
                if (!h.up2[i].init(h.dev.Get(), h.W, h.H)) { h.prefetch_on = false; break; }
                h.pool_busy[i] = false;
            }
            std::printf("[host] prefetch pools %s (2 x %ux%u slot-size)\n",
                        h.prefetch_on ? "on" : "off", h.ssw, h.ssh);
        }
        // ---- HUDless/UI 支撑域（v3 §27.8：UI 走 mode 4，不参与插值）----
        h.tag_hudless = mgpu::env_flag_value(std::getenv("MGPU_TAG_HUDLESS"), true);
        if (h.tag_hudless && !h.hud.init(h.dev.Get(), h.W, h.H)) {
            std::printf("[host] hudless init failed -> tag off\n");
            h.tag_hudless = false;
        }
        if (h.tag_hudless) { std::printf("[host] hudless reconstruct ready (tag HUDLESS_COLOR)\n"); }
    }
    // ---- DfSync：三态机的 w 来源（producer 每秒把 work_p50 写进 cap）----
    if (want_game) {
        HANDLE sm = OpenFileMappingW(FILE_MAP_ALL_ACCESS, FALSE, mgpu::kDfSyncName);
        if (sm == nullptr) {
            sm = CreateFileMappingW(INVALID_HANDLE_VALUE, nullptr, PAGE_READWRITE, 0,
                                    mgpu::kDfSyncBytes, mgpu::kDfSyncName);
        }
        if (sm != nullptr) {
            void* v = MapViewOfFile(sm, FILE_MAP_ALL_ACCESS, 0, 0, mgpu::kDfSyncBytes);
            if (v != nullptr) {
                auto* s = static_cast<mgpu::DfSync*>(v);
                const uint32_t want = mgpu::kDfSyncMagic ^ mgpu::kDfSyncVersion;
                if (s->magic == mgpu::kDfSyncMagic && s->version == mgpu::kDfSyncVersion &&
                    s->flavor == want) {
                    h.sync = s;
                    s->consumer_pid = GetCurrentProcessId();
                    // ★ 33 握手（loop-driven）：这里只**算好基线参数**存进 HostCtx（cap 用 vcfg+overhead），
                    //   真正"落基线 + 发 hs_req + 等/重发 ack + ready_to_run 启动 FSM"由主循环
                    //   host_session_tick() 用 ConsumerSession 非阻塞驱动（不再是启动时阻塞 400ms）。
                    {
                        const double rs_cap = (vcfg.c_max_hz > 1.0) ? (1.0 - vcfg.c_max_hz / 3600.0) : 1.0;
                        uint32_t cap_out = static_cast<uint32_t>(std::lround(vcfg.c_max_hz * rs_cap));
                        if (const char* e = std::getenv("MGPU_MAX_OUT_HZ")) {
                            const int vv = std::atoi(e);
                            if (vv >= 20 && vv <= 1000) { cap_out = static_cast<uint32_t>(vv); }
                        }
                        h.sess_cap_hz     = (cap_out >= 20u) ? cap_out : 0u;
                        h.sess_refresh_hz = static_cast<uint32_t>(std::lround(vcfg.c_max_hz));
                        std::printf("[host] handshake pending: cap=%u refresh=%u (loop-driven)\n",
                                    h.sess_cap_hz, h.sess_refresh_hz);
                    }
                    // 33 §7：单 worker 经 SessionRegistry **影子**跑通（sweep 只读，不写通道）——
                    //   用成员表独立复算"该 worker 是否 ConnectedRun"，与 host_session_tick 实时握手对比。
                    {
                        mgpu::fg::SessionProfile sp{};
                        sp.cap_hz = h.sess_cap_hz; sp.refresh_hz = h.sess_refresh_hz;
                        h.sreg.set_profile(sp);
                        h.sreg.set_required(mgpu::fg::kTaskFgInterp);
                        h.sreg.add(h.sess_member, mgpu::fg::Role::Producer, mgpu::fg::kTaskAll);
                        h.sreg.bind(h.sess_member, h.sync);
                    }
                    // credit（v3 同协议）：声明"我会推进 presented" + 建命名 ack 事件
                    // 默认开：宿主这边只是"声明我会推进 presented"（能力位 + 心跳），
                    //   真正闸门在生产端（MGPU_CREDIT=1）。MGPU_CREDIT=0 可关掉做 A/B。
                    h.credit_on = mgpu::env_flag_value(std::getenv("MGPU_CREDIT"), true);
                    if (h.credit_on) {
                        h.ev_ack = CreateEventW(nullptr, FALSE, FALSE, mgpu::kDfAckEvent);
                        s->df_credit_flags = mgpu::kDfCreditPresented;
                        s->df_presented_qpc = qpc_us();
                        std::printf("[host] credit: capability on (ack event + presented heartbeat)\n");
                    }
                }
            }
        }
        std::printf("[host] DfSync %s (cap.work_p50 -> w for the 3-state machine)\n",
                    (h.sync != nullptr) ? "ok" : "unavailable");
    }

    // -------------------------------------- 显示窗口（建链之后才可 TOPMOST）----
    SetWindowLongPtrW(h.win, GWL_STYLE, WS_POPUP);
    // ★ 必须带 WS_EX_LAYERED：非分层窗口的 WS_EX_TRANSPARENT 不保证点击穿透，
    //   而且覆盖层要参与合成（否则 SetLayeredWindowAttributes 无效/整窗不显示）。
    // ★ 点击穿透不能拿 independent flip 换：WS_EX_LAYERED 会把合成交给 DWM（OSD 已警告），
    //   实测 present p50 5.4 -> 21.6ms、flip 开始抖。默认不加 LAYERED，只留
    //   WS_EX_TRANSPARENT + WM_NCHITTEST=HTTRANSPARENT；要分层穿透用 MGPU_HOST_CLICK_THROUGH=1。
    // 0 = 普通窗口（输入转发模式，VRR 最好）
    // 1 = layered 穿透（能穿透，但 layered 会破坏 independent flip/VRR -> 卡顿）
    // 2 = 非分层 + HTTRANSPARENT 穿透（首选：既能穿透又保住 VRR）
    const int ct_mode = env_int("MGPU_HOST_CLICK_THROUGH", 0);
    const bool click_through = (ct_mode != 0);
    const bool layered_ct = (ct_mode == 1);
    fwd::hit_transparent = (ct_mode == 2);
    SetWindowLongPtrW(h.win, GWL_EXSTYLE,
                      layered_ct
                          ? (WS_EX_TOOLWINDOW | WS_EX_TOPMOST | WS_EX_TRANSPARENT |
                             WS_EX_NOACTIVATE | WS_EX_LAYERED)
                          : (click_through
                                 ? (WS_EX_TOOLWINDOW | WS_EX_TOPMOST | WS_EX_TRANSPARENT |
                                    WS_EX_NOACTIVATE)
                                 : (WS_EX_TOOLWINDOW | WS_EX_TOPMOST | WS_EX_NOACTIVATE)));
    if (layered_ct) { SetLayeredWindowAttributes(h.win, 0, 255, LWA_ALPHA); }
    std::printf("[host] input: vrr window is the input owner (forward layer -> game); "
                "passthrough=%s\n",
                (ct_mode == 1) ? "layered" : ((ct_mode == 2) ? "httransparent" : "off"));
    std::printf("[host] overlay exstyle=0x%08lX (LAYERED=0x80000 TRANSPARENT=0x20 NOACTIVATE=0x8000000)\n",
                static_cast<unsigned long>(GetWindowLongPtrW(h.win, GWL_EXSTYLE)));
    SetWindowPos(h.win, HWND_TOPMOST, mi.rcMonitor.left, mi.rcMonitor.top, mw, mh,
                 SWP_FRAMECHANGED | SWP_NOACTIVATE | SWP_SHOWWINDOW);
    ShowWindow(h.win, click_through ? SW_SHOWNOACTIVATE : SW_SHOW);
    UpdateWindow(h.win);
    // AMD 驱动级 flip meter **探测**（MGPU_AMD_FLIPMETER=1）：在窗口已 show 成全屏覆盖之后，
    //   于真实 swapchain 上试建 IAmdExtFlipMeter（flip metering 需"覆盖整屏/独立翻转"，隐藏窗口上建不了）。
    if (mgpu::env_flag_value(std::getenv("MGPU_AMD_FLIPMETER"), false)) {
        mgpu::fg::AmdFlipMeter probe;
        IDXGISwapChain* probeSwap = (h.real_swap != nullptr) ? h.real_swap : h.swap.Get();
        if (probe.create(h.dev.Get(), probeSwap)) {
            probe.configure(1u);
            std::printf("[host] AMD flip-meter probe(fullscreen): OK caps=0x%X maxGen=%u setconfig_status=%u hr=0x%08lX [%s]\n",
                        probe.caps_modes(), probe.max_gen(), probe.last_status(),
                        static_cast<unsigned long>(probe.last_hr), probe.module_info());
        } else {
            std::printf("[host] AMD flip-meter probe(fullscreen): unavailable (%s) hr=0x%08lX [%s]\n",
                        probe.last_error(), static_cast<unsigned long>(probe.last_hr), probe.module_info());
        }
        std::fflush(stdout);
        probe.shutdown();
    }
    // AMD Anti-Lag 2.0 **探测**（MGPU_AMD_ANTILAG=1）：建上下文，看驱动是否给 IAmdExtAntiLagApi（拿不到会 E_NOINTERFACE）。
    if (mgpu::env_flag_value(std::getenv("MGPU_AMD_ANTILAG"), false)) {
        long hr = 0;
        const bool ok = mgpu::fg::antilag2_init(h.dev.Get(), &hr);
        h.antilag_active = ok;
        std::printf("[host] AntiLag2 probe: %s init_hr=0x%08lX (active=%d)\n", ok ? "OK" : "unavailable",
                    static_cast<unsigned long>(hr), ok ? 1 : 0);
        std::fflush(stdout);
    }


    {
        RECT wr{};
        (void)GetWindowRect(h.win, &wr);
        POINT ctr{};
        ctr.x = (wr.left + wr.right) / 2;
        ctr.y = (wr.top + wr.bottom) / 2;
        const HWND uw = WindowFromPoint(ctr);
        char ucls[64] = {0};
        if (uw != nullptr) { (void)GetClassNameA(uw, ucls, 63); }
        std::printf("[host] geom monitor=(%ld,%ld)-(%ld,%ld) our=(%ld,%ld)-(%ld,%ld) "
                    "center_hit=%s dpi_aware=1\n",
                    static_cast<long>(mi.rcMonitor.left), static_cast<long>(mi.rcMonitor.top),
                    static_cast<long>(mi.rcMonitor.right), static_cast<long>(mi.rcMonitor.bottom),
                    static_cast<long>(wr.left), static_cast<long>(wr.top),
                    static_cast<long>(wr.right), static_cast<long>(wr.bottom), ucls);
    }
    if (host_osd) {
        h.osd = create_osd_window();
        std::printf("[host] OSD on -- NOTE: a layered overlay can break independent flip/VRR\n");
    }

    // ------------------------------------------------- P1：游戏窗口 + 抓取 ----
    if (want_game) {
        std::printf("[host] source=game (exe=%ls): waiting for the window ...\n", game_exe);
        for (int i = 0; i < 60 && h.game == nullptr; ++i) {   // 最多 ~30s
            h.game = find_game_window(game_exe);
            if (h.game == nullptr) { Sleep(500); }
        }
        if (h.game == nullptr) {
            std::printf("[host] game window not found: %ls (start the game first)\n", game_exe);
            return 6;
        }
        RECT gr{};
        GetClientRect(h.game, &gr);
        std::printf("[host] game window %p client %ldx%ld\n", static_cast<void*>(h.game),
                    static_cast<long>(gr.right - gr.left), static_cast<long>(gr.bottom - gr.top));
        h.input_diag = mgpu::env_flag_value(std::getenv("MGPU_HOST_INPUT_DIAG"), true);
        {
            DWORD gpid = 0u;
            (void)GetWindowThreadProcessId(h.game, &gpid);
            h.game_pid = gpid;
            std::printf("[host] input diag %s (game pid=%lu)\n",
                        h.input_diag ? "on" : "off", static_cast<unsigned long>(h.game_pid));
        }
        // ---- 穿透模式：把游戏设为**前台** ----
        //   Raw Input/DirectInput 只认前台窗口；而"前台"无法用 z 序操作伪造（实测
        //   SetWindowPos(HWND_TOP) 对非前台进程窗口无效，命中仍落在最大化的编辑器上）。
        //   这里只用 AttachThreadInput + SetForegroundWindow，**不注入 Alt**、
        //   **不 BringWindowToTop**，然后把覆盖层重新压回 topmost。
        if (click_through) {
            HWND fg0 = GetForegroundWindow();
            const DWORD ftid = (fg0 != nullptr) ? GetWindowThreadProcessId(fg0, nullptr) : 0;
            const DWORD mtid = GetCurrentThreadId();
            if (ftid != 0 && ftid != mtid) { (void)AttachThreadInput(ftid, mtid, TRUE); }
            (void)SetForegroundWindow(h.game);
            if (ftid != 0 && ftid != mtid) { (void)AttachThreadInput(ftid, mtid, FALSE); }
            std::printf("[host] input(passthrough): foreground -> game ok=%d\n",
                        (GetForegroundWindow() == h.game) ? 1 : 0);
        }

        // ---- z 序：把游戏抬到"我们之下、其它窗口之上" ----
        //   实测：游戏被浏览器/桌面压住时，穿透点击会落到浏览器上（center_hit=Chrome_*），
        //   游戏当然没反应。这里**只改 z 序**：SWP_NOACTIVATE 不动激活状态、
        //   不改样式、不动焦点，因此不会触发 fullscreen-optimized；随后把覆盖层
        //   重新按回 topmost，保证画面仍是我们的插值输出。
        SetWindowPos(h.game, HWND_TOP, 0, 0, 0, 0,
                     SWP_NOMOVE | SWP_NOSIZE | SWP_NOACTIVATE | SWP_NOOWNERZORDER);
        SetWindowPos(h.win, HWND_TOPMOST, 0, 0, 0, 0,
                     SWP_NOMOVE | SWP_NOSIZE | SWP_NOACTIVATE);
        {
            POINT c{};
            c.x = (mi.rcMonitor.left + mi.rcMonitor.right) / 2;
            c.y = (mi.rcMonitor.top + mi.rcMonitor.bottom) / 2;
            const HWND u = WindowFromPoint(c);
            char uc[64] = {0};
            if (u != nullptr) { (void)GetClassNameA(u, uc, 63); }
            DWORD up = 0u;
            if (u != nullptr) { (void)GetWindowThreadProcessId(u, &up); }
            std::printf("[host] z-order: game raised -> center_hit=%s (our_pid=%lu hit_pid=%lu"
                        " game_pid=%lu)\n",
                        uc, static_cast<unsigned long>(GetCurrentProcessId()),
                        static_cast<unsigned long>(up),
                        static_cast<unsigned long>(h.game_pid));
        }

        // ---- 前台（Magpie 模型）：覆盖层 NOACTIVATE 永不抢焦点；把**游戏根窗口**设为前台，
        //   游戏作为前台窗口原生接收键盘 + raw 鼠标。不做 HTTRANSPARENT / 不靠 PostMessage 转发。
        {
            HWND root = GetAncestor(h.game, GA_ROOT);
            if (root == nullptr) { root = h.game; }
            (void)SetForegroundWindow(root);
            // 前台化游戏可能把它抬到覆盖层之上——立刻把覆盖层重压回 topmost。
            SetWindowPos(h.win, HWND_TOPMOST, 0, 0, 0, 0,
                         SWP_NOMOVE | SWP_NOSIZE | SWP_NOACTIVATE);
            std::printf("[host] input(magpie): game root foreground ok=%d root=%p\n",
                        (GetForegroundWindow() == root) ? 1 : 0, static_cast<void*>(root));
        }

        // ---- 输入转发层（可选兜底）：游戏窗口只作为目标，绝不激活/改样式 ----
        fwd::on     = mgpu::env_flag_value(std::getenv("MGPU_HOST_INPUT_FORWARD"), true);
        fwd::passthrough = click_through;
        fwd::target = h.game;
        fwd::src_w  = static_cast<int>(mw);
        fwd::src_h  = static_cast<int>(mh);
        fwd::dst_w  = static_cast<int>(gr.right - gr.left);
        fwd::dst_h  = static_cast<int>(gr.bottom - gr.top);
        std::printf("[host] input: forward layer %s vrr=%dx%d -> game=%dx%d (game untouched)\n",
                    fwd::on ? "ON" : "off", fwd::src_w, fwd::src_h, fwd::dst_w, fwd::dst_h);
        // ---- 输入穿透：覆盖层只负责显示，键鼠全部落到游戏窗口 ----
        //   覆盖层：WS_EX_LAYERED|TRANSPARENT + WM_NCHITTEST=HTTRANSPARENT + NOACTIVATE
        //   但"不抢焦点"不等于"焦点在游戏上"：启动后焦点可能还停在桌面/别的窗口，
        //   所以这里显式把游戏推到前台，并在主循环里修回"被覆盖层抢走"的情况。
        // ★ 不做任何 SetForegroundWindow/BringWindowToTop/keybd_event：实测这会
        //   （a）画面跳回游戏自己的窗口，（b）游戏被激活后 WGC 交付节奏变化 -> fg out
        //   从稳定 120Hz 变抖（present 21ms / out_meas 23~43）。VRR 覆盖层永远 NOACTIVATE。
        const UINT flags11 = D3D11_CREATE_DEVICE_BGRA_SUPPORT;
        if (h.d11 == nullptr &&
            FAILED(D3D11CreateDevice(pick.Get(), D3D_DRIVER_TYPE_UNKNOWN, nullptr, flags11,
                                     nullptr, 0, D3D11_SDK_VERSION, &h.d11, nullptr,
                                     &h.d11ctx))) {
            std::printf("[host] D3D11CreateDevice failed\n");
            return 3;
        }
        if (!h.cap.init(h.game, h.d11.Get(), 4u)) {
            std::printf("[host] WgcCapture::init failed\n");
            return 6;
        }
        // sink 尺寸 = 我们的后缓冲（转换 pass 会把源缩放到这个尺寸）
        if (!h.colour.init(h.dev.Get(), h.d11.Get(), h.W, h.H)) {
            std::printf("[host] ColourBridge::init failed\n");
            return 6;
        }
        // ★ init() 内部会用 MGPU_HDR 覆盖 mode —— 必须在 init **之后**再设一次，
        //   否则 HDR 输出下 sink 仍是 SDR sRGB（实测：链是 G2084，sink 打 "SDR sRGB"）。
        h.colour.set_mode(h.colour_mode_force);
        std::printf("[host] colour bridge mode=%u (%s)\n", h.colour_mode_force,
                    (h.colour_mode_force == 1u) ? "HDR10 PQ"
                    : ((h.colour_mode_force == 2u) ? "SDR sRGB" : "passthrough"));
        h.game_mode = true;
        std::printf("[host] capture ready (sink %ux%u R10G10B10A2, k=1 passthrough)\n",
                    h.W, h.H);
    }

    // ------------------------------------------------------------ 策略 ----
    VrrPolicy policy(vcfg);
    policy.set_force_off(force_off);
    std::printf("[host] policy: state=%s mode=%s\n", vrr_state_name(policy.state()),
                present_mode_name(policy.effective_mode()));
    std::printf("[host] >>> WATCH THE MONITOR OSD <<< it must follow each requested rate.\n"
                "[host]     OSD fixed at %.0fHz => no VRR; the host will report vrr=novrr"
                " and switch to mode=immediate.\n",
                vcfg.c_max_hz);

    // ------------------------------------------------------------ 主循环 ----
    //  P0 的"节奏器"就是：按请求速率 sleep 到点 -> 提交 -> Present。
    //  不追帧、不补帧（与 v3 的"来不及就不等"一致）；Present 的阻塞本身就是证据。
    h.mode = policy.effective_mode();
    bool quit = false;
    const int nseg = h.game_mode ? 1 : nrates;
    for (int ri = 0; ri < nseg && !quit; ++ri) {
        const double rate     = h.game_mode ? 0.0 : static_cast<double>(rates[ri]);
        const double period   = h.game_mode ? 0.0 : (1000.0 / rate);
        const int    seg_secs = h.game_mode ? game_secs : secs;
        DurationRing dur;
        InputIntervalRing iv;
        uint32_t n_pres = 0, n_fail = 0;
        uint32_t fail_streak = 0;
        double last_present = 0.0;
        double next = now_ms();
        // 真实翻转计数（GetFrameStatistics）的差分基准（每个 rate 段重置）
        DXGI_FRAME_STATISTICS fs_prev{};
        bool have_fs = false;
        uint64_t cap_prev = h.cap_frames;
        uint64_t acq_prev = h.n_acq;
        uint32_t fg_pres_prev = 0u;   // fst.frames_presented 上窗基准（算 FG 库实际上屏增量）
        double last_win = now_ms();
        const double t_end = now_ms() + 1000.0 * static_cast<double>(seg_secs);
        if (h.game_mode) {
            std::printf("[host] ---- segment source=game secs=%d (present on capture, k=1) ----\n",
                        seg_secs);
        } else {
            std::printf("[host] ---- segment rate=%.0fHz period=%.2fms secs=%d ----\n",
                        rate, period, seg_secs);
        }
        while (!quit && now_ms() < t_end) {
            MSG m{};
            while (PeekMessageW(&m, nullptr, 0, 0, PM_REMOVE)) {
                if (m.message == WM_QUIT) { quit = true; }
                TranslateMessage(&m); DispatchMessageW(&m);
            }
            if (quit) { break; }

            // §27.12 生产者重排版（anchor 代次变化 = 菜单/分辨率切换）后必须重开映射，
            //   并按新的槽尺寸重建"上采样"。不做这一步，映射会过期 -> 之后每一帧都读脏。
            if (h.game_mode && h.mv_on) {
                const double tr = now_ms();
                if (tr - static_cast<double>(h.reinit_ms) >= 500.0) {
                    h.reinit_ms = static_cast<uint64_t>(tr);
                    if (h.ring.poll_reinit(h.dev.Get())) {
                        uint32_t nw = h.ring.stream_width(mgpu::fg::xm::kStreamMv);
                        uint32_t nh = h.ring.stream_height(mgpu::fg::xm::kStreamMv);
                        if (nw == 0u || nh == 0u) { nw = h.ssw; nh = h.ssh; }
                        std::printf("[host] ring re-init (producer re-layout): %ux%u -> %ux%u\n",
                                    h.ssw, h.ssh, nw, nh);
                        if (nw != h.ssw || nh != h.ssh) {
                            h.ssw = nw; h.ssh = nh;
                            // 源尺寸变了 -> 上采样实例重建（旧的是按旧源尺寸建的 SRV）
                            h.up = mgpu::fg::MvDepthUpscale{};
                            if (!h.up.init(h.dev.Get(), h.W, h.H)) {
                                std::printf("[host] upscale re-init failed\n");
                            }
                        }
                    }
                }
            }
            // ---- 三态机（每 50ms）：1X -> MEASURE(≥600ms 采 w) -> RUN(k=k_decide(w)) ----
            if (h.game_mode && h.sess_ready && h.k_auto) {
                const double tn = now_ms();
                if (tn - static_cast<double>(h.ctl_ms) >= 50.0) {
                    h.ctl_ms = static_cast<uint64_t>(tn);
                    double w = 0.0;
                    if (h.sync != nullptr) {
                        w = mgpu::fg::cap_w_ms(mgpu::fg::cap_view(*h.sync));
                    }
                    if (w > 0.2) { h.w_s[h.w_n & 3u] = w; ++h.w_n; }
                    const uint32_t ns = (h.w_n < 4u) ? h.w_n : 4u;
                    mgpu::fg::ConsumerTickInput ci;
                    ci.now_ms  = static_cast<uint64_t>(tn);
                    ci.want_1x = (h.sync != nullptr &&
                                  h.sync->fg_valid == mgpu::kDfFgFlagValid &&
                                  h.sync->fg_enabled == 0u);
                    // w 取中位（对齐 v3：抑制单样本抖动）
                    double w_med = 0.0;
                    if (ns > 0u) {
                        double tw[4] = { h.w_s[0], h.w_s[1], h.w_s[2], h.w_s[3] };
                        std::sort(tw, tw + ns);
                        w_med = (ns & 1u) ? tw[ns / 2u]
                                          : (0.5 * (tw[ns / 2u - 1u] + tw[ns / 2u]));
                    }
                    ci.w_ms    = w_med;
                    // 33：MEASURE 至少 kMeasureMinMs(1.2s) 再判稳 → 首窗保持 k=1 直通(输出≤cap，无 FG 超供)。
                    const bool measure_min_ok = (h.meas_start_ms != 0ull) &&
                        (tn - static_cast<double>(h.meas_start_ms) >=
                         static_cast<double>(mgpu::fg::kMeasureMinMs));
                    // 33 ARM（安全版）：数据就绪前不进 RUN —— 生产端已产出真实输入间隔(period_p50)才允许定 k/开 FG，
                    //   避免"pace=Run 但输入率未知"的窗口。输入是否到位由 k_planner 在升 k 时再判。
                    const bool data_ready = (h.sync != nullptr) && (h.sync->cap.period_p50_us > 0u);
                    ci.measure_stable  = measure_min_ok && data_ready && (ns >= 3u) &&
                                         mgpu::fg::measure_stable(h.w_s, ns);
                    ci.measure_timeout = (h.meas_start_ms != 0ull) &&
                                         (tn - static_cast<double>(h.meas_start_ms) > 8000.0);
                    const mgpu::fg::ConsumerTickOutput co = h.ctl.tick(ci);
                    if (co.enter_measure) { h.meas_start_ms = static_cast<uint64_t>(tn); h.w_n = 0u; }
                    if (co.state == mgpu::fg::FgState::Run) { h.meas_start_ms = 0ull; }
                    // 面板网格时钟 + **每拍**发布 pace（对齐 v3）：生产端限帧器据此把游戏钉到 k/C
                    // —— 这是唯一节流手段；VRR 只负责随后吸收 FG 输出帧的抖动（不做额外反压）。
                    {
                        LARGE_INTEGER fq{}, qp{};
                        QueryPerformanceFrequency(&fq); QueryPerformanceCounter(&qp);
                        const uint64_t per = (vcfg.c_max_hz > 0.0 && fq.QuadPart > 0)
                            ? static_cast<uint64_t>(fq.QuadPart / static_cast<uint64_t>(vcfg.c_max_hz))
                            : 0ull;
                        h.ctl.set_clock(per, static_cast<uint64_t>(qp.QuadPart));
                    }
                    if (h.pace_pub && h.sync != nullptr) { h.ctl.publish(*h.sync); }
                    if (h.credit_on && h.sync != nullptr) {
                        h.sync->df_credit_flags = (co.state == mgpu::fg::FgState::Run)
                                                      ? mgpu::kDfCreditPresented : 0u;
                    }
                    uint32_t kk = (co.state == mgpu::fg::FgState::Run) ? co.k : 1u;
                    // ★ VRR 带夹紧（P3 的核心）：k 必须让 k/D 落在 [C_min, C_max]。
                    //   k_decide(w) 的判据是 out_min*C*w（固定刷新时代的"配比"），
                    //   在 42fps 会给出 k=3 => 126Hz > 120 超供（实测会被反压到 40fps）。
                    //   这里用输入间隔 D 把 k 夹进带内：37fps -> [2,2]，30fps -> [2,4]...
                    // ★ 默认**不夹**（= v3 行为）：k_decide(w) 直接生效，超供由
                    //   frame_render_ms=max(D,k*1000/120) 把 k 帧摊进 120Hz 上限，
                    //   再由反压把游戏收敛到 40fps（实测 flip=120.0 rpp=1.00）。
                    //   MGPU_HOST_K_BAND=1 才启用带夹紧（保守模式，避免任何超供）。
                    if (kk > 1u && h.k_band_clamp) {
                        const double dv = h.iv_in.median();
                        if (dv > 0.5) {
                            uint32_t blo = 0, bhi = 0;
                            vrr_k_band(dv, vcfg, blo, bhi);
                            if (kk < blo) { kk = blo; }
                            if (kk > bhi) { kk = bhi; }
                        }
                    }
                    h.fg_target_k = static_cast<int>(kk);
                    // 33：参数化升 k —— 先把输入预限到 cap/next_k（df_lim_k），输入到位后再升 FG 的 k。
                    {
                        mgpu::fg::KStepIn pin;
                        pin.fin_hz   = (h.sync != nullptr && h.sync->cap.period_p50_us > 0u)
                                       ? (1.0e6 / static_cast<double>(h.sync->cap.period_p50_us)) : 0.0;
                        pin.k_cur    = static_cast<uint32_t>(h.fg_k < 1 ? 1 : h.fg_k);
                        pin.k_target = kk;
                        pin.cap_hz   = static_cast<double>((h.sess_cap_hz >= 20u) ? h.sess_cap_hz
                                                                                 : static_cast<uint32_t>(vcfg.c_max_hz));
                        pin.rmin_hz  = vcfg.c_min_hz;
                        pin.rmax_hz  = vcfg.c_max_hz;
                        pin.rate_tol = 0.08;
                        const mgpu::fg::KStepOut ks = mgpu::fg::plan_k_step(pin);
                        if (h.sync != nullptr) { h.sync->df_lim_k = ks.next_k; }   // 预限帧目标
                        if (ks.apply_now && ks.next_k != static_cast<uint32_t>(h.fg_k)) {
                            const char* sn = (co.state == mgpu::fg::FgState::Run) ? "RUN"
                                           : ((co.state == mgpu::fg::FgState::Measure) ? "MEASURE" : "1X");
                            std::printf("[host] ctl %s -> k=%u (plan %d->%u fin=%.1f lim_k=%u%s)\n",
                                        sn, ks.next_k, h.fg_k, ks.next_k, pin.fin_hz, ks.next_k,
                                        ks.infeasible ? " INFEASIBLE" : "");
                            h.fg_k = static_cast<int>(ks.next_k);
                            (void)h.fg.set_interp(ks.next_k > 1u ? (ks.next_k - 1u) : 0u);
                            (void)h.fg.set_enabled(ks.next_k > 1u);
                        }
                    }
                }
            } else if (h.game_mode && h.sess_ready) {
                // 固定档（MGPU_HOST_FG_K>0）：每 100ms 发布 pace/credit，让生产端限帧器把
                //   游戏钉到 k/C（v3 §26.27 教训：固定档不发 = 生产端不被限帧 = 冻结风险）。
                //   菜单/DLSS-G 关(fg_enabled==0)时临时关 FG（1X 直通画面），避免卡死。
                const double tn = now_ms();
                if (tn - static_cast<double>(h.ctl_ms) >= 100.0) {
                    h.ctl_ms = static_cast<uint64_t>(tn);
                    const bool want1x = (h.sync != nullptr &&
                                         h.sync->fg_valid == mgpu::kDfFgFlagValid &&
                                         h.sync->fg_enabled == 0u);
                    const uint32_t cfgk = (h.fg_k > 1) ? static_cast<uint32_t>(h.fg_k) : 1u;
                    if (want1x && !h.fg1x) {
                        (void)h.fg.set_enabled(false); (void)h.fg.set_interp(0); h.fg1x = true;
                        std::printf("[host] 1X: fg_enabled=0 -> FG off (menu/loading), present colour only\n");
                    } else if (!want1x && h.fg1x) {
                        (void)h.fg.set_enabled(true);
                        (void)h.fg.set_interp(cfgk > 1 ? (cfgk - 1u) : 0u); h.fg1x = false;
                        std::printf("[host] FG on: fg_enabled=%u -> k=%u\n",
                                    (h.sync != nullptr) ? h.sync->fg_enabled : 0u, cfgk);
                    }
                    LARGE_INTEGER fq{}, qp{};
                    QueryPerformanceFrequency(&fq); QueryPerformanceCounter(&qp);
                    const uint64_t per = (vcfg.c_max_hz > 0.0 && fq.QuadPart > 0)
                        ? static_cast<uint64_t>(fq.QuadPart / static_cast<uint64_t>(vcfg.c_max_hz)) : 0ull;
                    h.ctl.set_clock(per, static_cast<uint64_t>(qp.QuadPart));
                    h.ctl.set_fixed(cfgk);
                    if (h.pace_pub && h.sync != nullptr) { h.ctl.publish(*h.sync); }
                    if (h.credit_on && h.sync != nullptr) { h.sync->df_credit_flags = mgpu::kDfCreditPresented; }
                }
            }
            // 33：会话心跳 + phase 观测（每 100ms 自节流；握手阶段后续单独接管）。
            host_session_tick(h);
            // 输入诊断：光标命中测试 + 前台归属。用来判定"点不进游戏"到底是
            //   （a）我们的覆盖层吃掉了命中（under=我们），还是
            //   （b）命中已经到游戏但游戏没被激活（fg≠game）。
            if (h.input_diag && h.game != nullptr) {
                const double tdiag = now_ms();
                if (tdiag - static_cast<double>(h.diag_ms) > 1000.0) {
                    h.diag_ms = static_cast<uint64_t>(tdiag);
                    // 前台改为"点击覆盖层时拉回"(见 WndProc)；这里只维持覆盖层置顶。
                    // 前台化游戏可能把它抬到覆盖层之上——之后**无条件**把覆盖层重压回 topmost。
                    //   （这是 Magpie 的"自维护置顶"配合；SWP_NOACTIVATE 不影响游戏焦点。）
                    SetWindowPos(h.win, HWND_TOPMOST, 0, 0, 0, 0,
                                 SWP_NOMOVE | SWP_NOSIZE | SWP_NOACTIVATE);
                    POINT cp{};
                    (void)GetCursorPos(&cp);
                    const HWND under = WindowFromPoint(cp);
                    DWORD pid_u = 0u;
                    if (under != nullptr) { (void)GetWindowThreadProcessId(under, &pid_u); }
                    char cls[64] = {0};
                    if (under != nullptr) { (void)GetClassNameA(under, cls, 63); }
                    const HWND fg = GetForegroundWindow();
                    DWORD pid_f = 0u;
                    if (fg != nullptr) { (void)GetWindowThreadProcessId(fg, &pid_f); }
                    const DWORD mypid = GetCurrentProcessId();
                    const char* who = (pid_u == mypid) ? "OVERLAY"
                                    : ((pid_u == h.game_pid) ? "GAME" : "other");
                    const double since_pres = (h.last_pres_ms != 0ull)
                        ? (tdiag - static_cast<double>(h.last_pres_ms)) : -1.0;
                    if (since_pres > 700.0 || since_pres < 0.0) {
                        const uint64_t pub = h.ring.published();
                        std::printf("[stall] since_present=%.0fms drain_fail=%llu "
                                    "ring_starve=%llu mv_fail=%llu ring_pub=%llu\n",
                                    since_pres, static_cast<unsigned long long>(h.n_drain_fail),
                                    static_cast<unsigned long long>(h.n_ring_starve),
                                    static_cast<unsigned long long>(h.n_mv_fail),
                                    static_cast<unsigned long long>(pub));
                    }
                    std::printf("[diag] fwd=%ld cursor=(%ld,%ld) under=%s cls=%s | fg_is_game=%d "
                                "fg_is_overlay=%d\n",
                                fwd::count, static_cast<long>(cp.x), static_cast<long>(cp.y),
                                who, cls,
                                (pid_f == h.game_pid) ? 1 : 0,
                                (pid_f == mypid) ? 1 : 0);
                }
            }
            // P1：游戏窗口没了就退出（与 v3 同形）
            if (h.game != nullptr && IsWindow(h.game) == FALSE) {
                // 菜单/加载/窗口重建 -> 句柄瞬时失效：重找窗口容忍，别直接退出。
                static int gone_ticks = 0;
                HWND ng = find_game_window(game_exe);
                if (ng != nullptr) {
                    std::printf("[host] game window re-adopt -> %p\n", static_cast<void*>(ng));
                    h.game = ng;
                    DWORD gpid = 0u; (void)GetWindowThreadProcessId(ng, &gpid); h.game_pid = gpid;
                    fwd::target = ng;
                    if (h.game_mode) { (void)h.cap.init(ng, h.d11.Get(), 4u); }
                    gone_ticks = 0;
                } else if (++gone_ticks < 320) {
                    Sleep(16); continue;            // 最多等 ~5s
                } else {
                    std::printf("[host] game window gone -> exit\n");
                    quit = true; break;
                }
            }
            // P2b：真 MV 要按 FIFO 从 xm 环取下一帧。
            //   ★ 1X/菜单（fg1x）时生产者停发 MV/Depth —— 跳过环路、直接呈现颜色。
            //   ★★ 生产者停发但 fg_enabled 仍=1（CP2077 菜单实测）时：**不能 continue 冻结**，
            //      累计失败到阈值就切"颜色直通"(mv_starve1x)，把 WGC 的实时画面(菜单)呈现出来，
            //      生产者恢复后自动回 FG。
            // 33-A：present 只按"有新内容"节流（新 MV 或新颜色），不再无脑每 loop 重复陈旧颜色。
            //   否则 k=1 / mv_starve1x 直通时 present 循环每个 iteration 都 present（按 CPU 循环速率
            //   ~100+/s 重复同一张颜色）→ 起飞阶段 over-present（面板顶 116/120），切 MV 后又骤降出 80 谷。
            bool have_content = false;
            if (h.mv_on && h.fg_k > 1 && !h.fg1x) {
                uint32_t fid_mv = 0;
                if (!h.ring.acquire_next(h.mv_slot, h.mv_seq, fid_mv)) {
                    ++h.n_ring_starve;
                    ack_advance(h, h.ring.published());
                    ++h.idle_ticks;
                    if (!h.mv_starve1x) {
                        if (++h.mv_starve_run >= 60u) {
                            h.mv_starve1x = true;
                            (void)h.fg.set_enabled(false);
                            (void)h.fg.set_interp(0u);
                            std::printf("[host] ring starve -> 1X present colour (menu/loading)\n");
                        } else {
                            Sleep(1); continue;    // 阈值前短暂空转（约 60ms）
                        }
                    }
                    // mv_starve1x：fall through 呈现颜色（present(sync) 自带节流）
                } else {
                    h.mv_starve_run = 0;
                    ++h.n_acq;   // 诊断：成功取到一帧（新输入）
                    have_content = true;   // 有新 MV → 本 iteration 可以 present
                    if (h.mv_starve1x) {
                        h.mv_starve1x = false;
                        (void)h.fg.set_enabled(true);
                        (void)h.fg.set_interp(h.fg_k > 1u ? static_cast<uint32_t>(h.fg_k - 1) : 0u);
                        std::printf("[host] ring resumed -> FG on\n");
                    }
                }
                if (!h.mv_starve1x) {
                // 输入间隔：用**生产者时钟**（frame_qpc_us 差分）喂决策环
                {
                    const double t_us = static_cast<double>(h.ring.frame_qpc_us(h.mv_slot));
                    if (t_us > 0.0) {
                        if (h.last_in_us > 0.0 && t_us > h.last_in_us) {
                            const double dt_ms = (t_us - h.last_in_us) / 1000.0;
                            (void)h.iv_in.push(dt_ms);
                            // §5.1：**纯真实批间隔**（不做统计/EMA）——网格 = 这一批的真实时长 / k。
                            //   实测：内容 33~37fps 时中位/EMA 会滞后偏快 -> 拍频；真实值直通可消除。
                            //   2~120ms 之外视为 seek/hitch 异常，丢弃（保持上一个真实值）。
                            if (dt_ms >= 2.0 && dt_ms <= 120.0) {
                                h.meter_batch_us = dt_ms * 1000.0;
                                // trend：低频趋势(一阶低通 α=0.18) —— 跟输入速率慢趋势、滤掉逐帧抖动。
                                h.meter_trend_us = (h.meter_trend_us <= 0.0)
                                    ? h.meter_batch_us
                                    : (h.meter_trend_us + 0.40 * (h.meter_batch_us - h.meter_trend_us));
                            }
                        }
                        h.last_in_us = t_us;
                    }
                }
                // producer 还没写完这个槽时不能读：GPU 侧排队等它的 fence
                ID3D12Fence* sf = h.ring.fence(h.mv_slot);
                const uint64_t sfv = h.ring.fence_value(h.mv_slot);
                if (sf != nullptr && sfv != 0ull) { h.queue->Wait(sf, sfv); }
                }   // end if (!h.mv_starve1x)
            }
            if (h.game_mode) {
                // ★ present 节奏由"是否有新内容"驱动：新 MV(acquire 成功) 或 新颜色(got_col)。
                //   k=1 / 菜单直通：只有新颜色才 present（按颜色到达率=游戏原生帧率，不再按 CPU 循环
                //   速率重复陈旧颜色 → 消 over-present）；FG：acquire 成功即有新 MV → present。
                const bool got_col = drain_game(h);
                if (!got_col) { ++h.n_drain_fail; }
                if (got_col) { have_content = true; }
                if (!have_content) {
                    ++h.idle_ticks;
                    if (!h.mv_on && h.cap_frames == 0ull && (h.idle_ticks % 3000ull) == 1ull) {
                        std::printf("[host] no frames from WGC yet - if the game is exclusive"
                                    " fullscreen, switch it to borderless/windowed\n");
                    }
                    Sleep(1);
                    continue;
                }
                if (trace_on) {
                    std::printf("[trace] f=%llu drained cap=%llu idle=%llu\n",
                                static_cast<unsigned long long>(h.frame),
                                static_cast<unsigned long long>(h.cap_frames),
                                static_cast<unsigned long long>(h.idle_ticks));
                }
            } else {
                // 绝对时基：next 只按 period 前进，**不**用"睡醒时刻"重锚（否则超时会累加）。
                pace_until(next);
                const double t = now_ms();
                if (t - next > period) {
                    // 落后超过一整拍（系统抢占/驱动抖动）：重锚一次，避免补帧 burst
                    std::printf("[host] pacer: behind %.2fms -> re-anchor\n", t - next);
                    next = t;
                }
                next += period;
            }

            // 单 allocator 的安全前提：等上一批 GPU 完成（命令极小，等待可忽略）
            if (h.fval > 0ull && h.ev != nullptr && h.fence->GetCompletedValue() < h.fval) {
                h.fence->SetEventOnCompletion(h.fval, h.ev);
                (void)WaitForSingleObject(h.ev, 100);
            }
            const uint32_t idx = (h.swap3 != nullptr) ? h.swap3->GetCurrentBackBufferIndex() : 0u;
            if (idx >= h.bufs) {
                std::printf("[host] bad backbuffer index %u\n", idx);
                quit = true; break;
            }
            // ===== ① prep（COMPUTE 队列）：颜色 convert + MV/Depth 拷贝/上采样 =====
            //   搬到 prep 队列后，Present 那条 list 只剩 sink->后缓冲 + tag + Present，
            //   present 耗时不再被 ~7ms 的准备撑大（否则后续所有"是否阻塞"的结论都不干净）。
            bool mv_ok = true;
            if (h.game_mode || (h.mv_on && h.fg_k > 1)) {
                // 复用 prep allocator 前，确保两条前的 list 已跑完（双缓冲）
                if (h.prep_val >= 2ull && h.prep_fence != nullptr &&
                    h.prep_fence->GetCompletedValue() < h.prep_val - 1ull) {
                    const double t0 = now_ms();
                    while (h.prep_fence->GetCompletedValue() < h.prep_val - 1ull &&
                           (now_ms() - t0) < 100.0) { Sleep(0); }
                }
                const uint32_t pi = h.prep_idx & 1u;
                h.prep_idx = (h.prep_idx + 1u) & 1u;
                (void)h.prep_alloc[pi]->Reset();
                (void)h.prep_list[pi]->Reset(h.prep_alloc[pi].Get(), nullptr);
                if (h.game_mode) {
                    h.colour.convert(h.prep_list[pi].Get(), h.q_prep.Get());
                }
                if (h.mv_on && h.fg_k > 1 && !h.fg1x && !h.mv_starve1x) {
                    // v3 §27.10：prefetch 命中就直接用 pool（拷贝已在上帧空窗里做完），
                    //   否则走 copy_to_local（槽 -> 本地副本）。两者都再联合上采样到输出尺寸。
                    ID3D12Resource* mvsrc = nullptr;
                    ID3D12Resource* dpsrc = nullptr;
                    if (h.prefetch_on && h.pf_valid && h.pf_slot == h.mv_slot) {
                        mvsrc = h.mv_pool[h.pf_pool].Get();
                        dpsrc = h.dep_pool[h.pf_pool].Get();
                        h.pf_valid = false;                    // 只消费一次
                    } else {
                        mv_ok = h.ring.copy_to_local(h.mv_slot, h.prep_list[pi].Get());
                        if (mv_ok) {
                            mvsrc = h.ring.mv_local();
                            dpsrc = h.ring.depth_local();
                        }
                    }
                    if (mv_ok && mvsrc != nullptr && dpsrc != nullptr) {
                        h.up2[h.flip & 1u].record(h.prep_list[pi].Get(), mvsrc, h.ssw, h.ssh,
                                                  dpsrc, h.ssw, h.ssh);
                        mv_ok = h.up2[h.flip & 1u].ready();
                    } else {
                        mv_ok = false;
                    }
                    if (!mv_ok) {
                ++h.n_mv_fail;
                        static int mvn = 0;
                        if (mvn < 5) { ++mvn; std::printf("[host] MV/Depth copy+upscale failed -> skip frame\n"); }
                    }
                }
                // HUDless 重建（v3 §27.8）：**在 prep 队列**上做（v3 的 A 侧），
                //   present 那条 list 只留 sink->后缓冲 + tag + Present。
                if (h.tag_hudless && h.mv_on && h.fg_k > 1 && !h.fg1x && !h.mv_starve1x && h.hud.out != nullptr &&
                    h.ring.ui_valid(h.mv_slot) && h.colour.sink != nullptr) {
                    ID3D12Resource* patch = h.ring.ui(h.mv_slot);
                    if (patch != nullptr && h.ring.stream_codec(mgpu::fg::xm::kStreamUi)) {
                        if (!h.ui_local) {
                            D3D12_RESOURCE_DESC ud{};
                            ud.Dimension = D3D12_RESOURCE_DIMENSION_TEXTURE2D;
                            ud.Width = h.W; ud.Height = h.H;
                            ud.DepthOrArraySize = 1; ud.MipLevels = 1;
                            ud.Format = DXGI_FORMAT_R10G10B10A2_UNORM;
                            ud.SampleDesc.Count = 1;
                            ud.Layout = D3D12_TEXTURE_LAYOUT_UNKNOWN;
                            D3D12_HEAP_PROPERTIES hp{};
                            hp.Type = D3D12_HEAP_TYPE_DEFAULT;
                            hp.CreationNodeMask = 1; hp.VisibleNodeMask = 1;
                            (void)h.dev->CreateCommittedResource(
                                &hp, D3D12_HEAP_FLAG_NONE, &ud, D3D12_RESOURCE_STATE_COMMON,
                                nullptr, IID_PPV_ARGS(&h.ui_local));
                        }
                        if (h.ui_local != nullptr &&
                            decode_codec_slot(h, h.prep_list[pi].Get(), patch,
                                              h.ui_local.Get(), h.W, h.H)) {
                            patch = h.ui_local.Get();
                        } else {
                            patch = nullptr;
                        }
                    }
                    if (patch != nullptr) {
                        h.hud.record(h.prep_list[pi].Get(), h.dev.Get(),
                                     h.colour.sink.Get(), patch);
                    }
                }
                (void)h.prep_list[pi]->Close();
                ID3D12CommandList* pl[1] = { h.prep_list[pi].Get() };
                h.q_prep->ExecuteCommandLists(1, pl);
                ++h.prep_val;
                (void)h.q_prep->Signal(h.prep_fence.Get(), h.prep_val);
            }
            if (!mv_ok) {
                // 缺 MV 的帧不能给 XeFG（-4）：ack 掉、不提交，下一轮再来
                h.ring.ack(h.mv_seq);
                ++h.frame;
                continue;
            }
            const HRESULT ha = h.alloc->Reset();
            const HRESULT hl = h.list->Reset(h.alloc.Get(), nullptr);
            if (FAILED(ha) || FAILED(hl)) {
                std::printf("[host] alloc/list reset failed hr=0x%08lX/0x%08lX\n",
                            static_cast<unsigned long>(ha), static_cast<unsigned long>(hl));
                print_removed_reason(h, "reset");
                dump_d3d12_messages(h.dev.Get(), "reset");
                quit = true; break;
            }
            // 本帧的 XeFG present_id（tag 与 present 必须用同一个）
            uint32_t fg_pid_this = 0;
            // prep 的产物（sink / up.mv() / up.dep()）必须就绪：在 present 队列上排一次
            //   GPU 侧 wait（不阻塞 CPU）。放在这里对 game / test 两条路都成立。
            if (h.prep_val != 0ull && h.prep_fence != nullptr) {
                h.queue->Wait(h.prep_fence.Get(), h.prep_val);
            }
            if (h.game_mode) {
                // ---- P1：颜色桥（WGC -> sink），再把 sink 拷进后缓冲 ----
                // 颜色 convert 已在 prep 队列上做完（见上），这里只把 sink 拷进后缓冲。
                ID3D12Resource* sink = h.colour.sink.Get();
                if (sink == nullptr) {
                    std::printf("[host] colour sink missing -> abort\n");
                    quit = true; break;
                }
                auto bar_res = [&](ID3D12Resource* r, D3D12_RESOURCE_STATES a,
                                   D3D12_RESOURCE_STATES b) {
                    if (r == nullptr || a == b) { return; }
                    D3D12_RESOURCE_BARRIER t2{};
                    t2.Type = D3D12_RESOURCE_BARRIER_TYPE_TRANSITION;
                    t2.Transition.pResource = r;
                    t2.Transition.Subresource = D3D12_RESOURCE_BARRIER_ALL_SUBRESOURCES;
                    t2.Transition.StateBefore = a;
                    t2.Transition.StateAfter = b;
                    h.list->ResourceBarrier(1, &t2);
                };
                bar_res(sink, D3D12_RESOURCE_STATE_COMMON, D3D12_RESOURCE_STATE_COPY_SOURCE);
                barrier_to(h, idx, D3D12_RESOURCE_STATE_COPY_DEST);
                D3D12_TEXTURE_COPY_LOCATION sc{};
                sc.pResource = sink;
                sc.Type = D3D12_TEXTURE_COPY_TYPE_SUBRESOURCE_INDEX;
                sc.SubresourceIndex = 0;
                D3D12_TEXTURE_COPY_LOCATION dc{};
                dc.pResource = h.backbuf[idx].Get();
                dc.Type = D3D12_TEXTURE_COPY_TYPE_SUBRESOURCE_INDEX;
                dc.SubresourceIndex = 0;
                const D3D12_BOX box{ 0, 0, 0, h.W, h.H, 1 };
                h.list->CopyTextureRegion(&dc, 0, 0, 0, &sc, &box);
                bar_res(sink, D3D12_RESOURCE_STATE_COPY_SOURCE, D3D12_RESOURCE_STATE_COMMON);
                // HUDless 重建（v3 §27.8）：present(sink) + UI 支撑域 patch -> hud.out，
                //   随后 tag 成 HUDLESS_COLOR，XeFG 走 mode 4（UI 不参与插值）。
                if (false) {   // HUDless 已移到 prep 队列（v3 的 A 侧），这里只剩 tag
                    ID3D12Resource* patch = h.ring.ui(h.mv_slot);
                    // §27.9：UI 支撑域是码流时，先解码到本地 R10 纹理再交给重建
                    if (patch != nullptr && h.ring.stream_codec(mgpu::fg::xm::kStreamUi)) {
                        if (!h.ui_local) {
                            D3D12_RESOURCE_DESC ud{};
                            ud.Dimension = D3D12_RESOURCE_DIMENSION_TEXTURE2D;
                            ud.Width = h.W; ud.Height = h.H;
                            ud.DepthOrArraySize = 1; ud.MipLevels = 1;
                            ud.Format = DXGI_FORMAT_R10G10B10A2_UNORM;
                            ud.SampleDesc.Count = 1;
                            ud.Layout = D3D12_TEXTURE_LAYOUT_UNKNOWN;
                            D3D12_HEAP_PROPERTIES hp{};
                            hp.Type = D3D12_HEAP_TYPE_DEFAULT;
                            hp.CreationNodeMask = 1; hp.VisibleNodeMask = 1;
                            (void)h.dev->CreateCommittedResource(
                                &hp, D3D12_HEAP_FLAG_NONE, &ud, D3D12_RESOURCE_STATE_COMMON,
                                nullptr, IID_PPV_ARGS(&h.ui_local));
                        }
                        if (h.ui_local != nullptr &&
                            decode_codec_slot(h, h.list.Get(), patch, h.ui_local.Get(),
                                              h.W, h.H)) {
                            patch = h.ui_local.Get();
                        } else {
                            patch = nullptr;   // 解码不了就不 tag（宁可不糊也不喂错）
                        }
                    }
                    if (patch != nullptr) {
                        h.hud.record(h.list.Get(), h.dev.Get(), sink, patch);
                    }
                }
            } else {
                barrier_to(h, idx, D3D12_RESOURCE_STATE_RENDER_TARGET);
                // 背景每"半秒"换一次亮度：肉眼可确认画面确实在更新，又不干扰亮条判读
                const float bg = ((h.frame / 60ull) & 1ull) ? 0.020f : 0.032f;
                const float clear[4] = { bg, bg * 0.8f, bg * 1.6f, 1.0f };
                D3D12_CPU_DESCRIPTOR_HANDLE rtv =
                    h.rtv_heap->GetCPUDescriptorHandleForHeapStart();
                rtv.ptr += static_cast<SIZE_T>(idx) * h.rtv_size;
                h.list->ClearRenderTargetView(rtv, clear, 0, nullptr);
                if (!no_bar) {
                    barrier_to(h, idx, D3D12_RESOURCE_STATE_COPY_DEST);
                    // 亮条 x = present 计数 × 16px：**每次 Present 都移动**，漏一次就看见跳步
                    const uint32_t span = (h.W > h.bar_w) ? (h.W - h.bar_w) : 1u;
                    const uint32_t bx = static_cast<uint32_t>((h.frame * 16ull) % span);
                    D3D12_TEXTURE_COPY_LOCATION dst{};
                    dst.pResource = h.backbuf[idx].Get();
                    dst.Type = D3D12_TEXTURE_COPY_TYPE_SUBRESOURCE_INDEX;
                    // ★ 每个后缓冲是**独立资源**（单 subresource），所以这里恒为 0。
                    //   写成 idx 会让 idx=1,2 时变成"1 个子资源的纹理的第 2 个子资源"= 非法，
                    //   驱动侧直接丢设备（实测 Present -> 0x887A0005 DEVICE_REMOVED）。
                    dst.SubresourceIndex = 0;
                    D3D12_TEXTURE_COPY_LOCATION src{};
                    src.pResource = h.bar.Get();
                    src.Type = D3D12_TEXTURE_COPY_TYPE_PLACED_FOOTPRINT;
                    src.PlacedFootprint = h.bar_fp;
                    D3D12_BOX box{ 0, 0, 0, h.bar_w, h.H, 1 };
                    h.list->CopyTextureRegion(&dst, bx, 0, 0, &src, &box);
                }
            }
            // ---- P2b：MV/Depth 已在 prep 队列上做完（槽 -> 本地 -> 上采样）----
            //   这里不需要再动 h.list：tag 会在下面用 up.mv()/up.dep()。
            (void)0;
            barrier_to(h, idx, D3D12_RESOURCE_STATE_PRESENT);
            // ---- P2：XeFG 的 tag 必须在 list **还开着**时打（MV/Depth 要带真实 list）----
            if (h.fg_on) {
                fg_pid_this = static_cast<uint32_t>(++h.fg_pid);
                (void)tag_backbuffer_rect(h.fg, fg_pid_this, h.W, h.H);
                if (h.fg_k > 1 && h.mv_on && !h.fg1x && !h.mv_starve1x) {
                    // 真 MV/Depth：上采样到输出尺寸后 tag（XeFG 要求与 colour 同尺寸）
                    (void)tag_res(h.fg, h.list.Get(), fg_pid_this, h.up2[h.flip & 1u].mv(),
                                  XEFG_SWAPCHAIN_RES_MOTION_VECTOR);
                    (void)tag_res(h.fg, h.list.Get(), fg_pid_this, h.up2[h.flip & 1u].dep(),
                                  XEFG_SWAPCHAIN_RES_DEPTH);
                    // HUDless：UI 不参与插值（v3 §27.8 mode 4）
                    if (h.tag_hudless && h.hud.out != nullptr && h.ring.ui_valid(h.mv_slot)) {
                        (void)tag_res(h.fg, h.list.Get(), fg_pid_this, h.hud.out.Get(),
                                      XEFG_SWAPCHAIN_RES_HUDLESS_COLOR);
                    }
                } else if (h.fg_k > 1 && h.fake_mv && !h.fg1x && !h.mv_starve1x) {
                    (void)tag_res(h.fg, h.list.Get(), fg_pid_this, h.mv_tex.Get(),
                                  XEFG_SWAPCHAIN_RES_MOTION_VECTOR);
                    (void)tag_res(h.fg, h.list.Get(), fg_pid_this, h.dep_tex.Get(),
                                  XEFG_SWAPCHAIN_RES_DEPTH);
                }
                // 帧常量（**与 v3 §27 逐行同源**，1:1）：
                //   相机 view/projection/jitter/mv_scale 来自 ring.camera(slot)，
                //   为 0 的字段用 frame_meta 补；XefgFrameConstants 与 xefg 结构同布局，
                //   所以可以直接把 &kconsts 交给 tag_constants（v3 就是这么做的）。
                //   ★ 之前这里填的是单位矩阵 + mv_scale=1 + jitter=0 —— 那是假数据，
                //     XeFG 会按错误的运动/抖动做插值（拖影/边缘抖动）。
                mgpu::fg::XefgFrameConstants kconsts{};
                {
                    mgpu::fg::XefgConstConfig xcfg{};          // 与 v3 一致：全默认（不转置、符号 1）
                    const mgpu::fg::CameraFrame cam = h.ring.camera(h.mv_slot);
                    kconsts = mgpu::fg::make_xefg_constants(cam, xcfg);
                    mgpu::fg::xm::XmFrameShared fm{};
                    if (h.ring.frame_meta(h.mv_slot, &fm)) {
                        if (kconsts.mv_scale_x == 0.0f) { kconsts.mv_scale_x = fm.mv_scale_x; }
                        if (kconsts.mv_scale_y == 0.0f) { kconsts.mv_scale_y = fm.mv_scale_y; }
                        if (kconsts.jitter_x == 0.0f) { kconsts.jitter_x = fm.jitter_x; }
                        if (kconsts.jitter_y == 0.0f) { kconsts.jitter_y = fm.jitter_y; }
                    }
                    double d_ms = (period > 0.5) ? period : 16.7;
                    if (h.game_mode) {
                        const double ivm = iv.median();
                        if (ivm > 0.05) { d_ms = ivm; }
                    }
                    // v3 同源：渲染时长至少 k 个 120Hz 间隔（否则 XeFG 的 pacer 会把
                    //   k 帧压进比面板更快的时间里 → 40fps x k=3 时反向拖慢输入）。
                    const uint32_t kk = (h.fg_k > 1u) ? h.fg_k : 1u;
                    const double kmin_ms = static_cast<double>(kk) * 1000.0 / 120.0;
                    if (d_ms < kmin_ms) { d_ms = kmin_ms; }
                    kconsts.frame_render_ms = static_cast<float>(d_ms);
                    // P29（VRR 版）：sourcePeriodNs = 本批 k 帧要摊的时长 d_ms（= 已喂的 frameRenderTime），
                    //   每个生成帧步长 = d_ms/k。与预算同源 → 不会自激（§11.3 的 VRR 形态）。
                    if (h.pacing_live) {
                        h.fg.pacing_set_source_period_ns(
                            static_cast<int64_t>(std::llround(d_ms * 1e6)));
                    }
                }
                (void)h.fg.tag_constants(fg_pid_this, &kconsts);
            }
            const HRESULT hcl = h.list->Close();
            if (FAILED(hcl)) {
                std::printf("[host] command list Close failed hr=0x%08lX\n",
                            static_cast<unsigned long>(hcl));
                print_removed_reason(h, "close");
                dump_d3d12_messages(h.dev.Get(), "close");
                quit = true; break;
            }
            ID3D12CommandList* ls[1] = { h.list.Get() };
            h.queue->ExecuteCommandLists(1, ls);
            ++h.fval;
            (void)h.queue->Signal(h.fence.Get(), h.fval);

            // 设备一旦移除，后面的 Present 只会连return同一错误：第一次就报清楚并退出。
            {
                const HRESULT rr = h.dev->GetDeviceRemovedReason();
                if (FAILED(rr)) {
                    std::printf("[host] device removed right after ExecuteCommandLists\n");
                    print_removed_reason(h, "execute");
                    dump_d3d12_messages(h.dev.Get(), "execute");
                    quit = true; break;
                }
            }

            const double tnow = now_ms();
            if (last_present > 0.0) { (void)iv.push(tnow - last_present); }
            last_present = tnow;

            // DPL-Pacer / 帧级 meter：每输入批喂显示卡真实翻转相位（GetFrameStatistics）给 MeterPace。
            if (h.pacing_live && (h.pacing_meter || h.frame_meter) && h.swap != nullptr) {
                DXGI_FRAME_STATISTICS fs{};
                if (SUCCEEDED(h.swap->GetFrameStatistics(&fs)) && fs.SyncQPCTime.QuadPart != 0) {
                    LARGE_INTEGER fq{};
                    QueryPerformanceFrequency(&fq);
                    const int64_t qpcNs = (fq.QuadPart > 0)
                        ? static_cast<int64_t>(static_cast<double>(fs.SyncQPCTime.QuadPart) * 1e9 /
                                               static_cast<double>(fq.QuadPart)) : 0;
                    // §5.1：meter 网格周期 = **真实批间隔 / k**（短 EMA 直通），而非 1Hz 更新的
                    //   period_p50 中位。波动负载下中位滞后/偏快 → 拍频 → 隔几帧漏拍(2×vblank)+dup
                    //   的"稳态仍卡"；用真实间隔即可消除，稳态下真实≈中位、平滑保留。
                    //   开关 MGPU_METER_GRID: trend(低频趋势+相位累加) | inst(纯真实直通) | out(period_p50) | max(名义)
                    static const char meter_grid_mode = [] {
                        const char* e = std::getenv("MGPU_METER_GRID");
                        if (e == nullptr) { return 't'; }          // 默认 trend
                        if (e[0] == 'm' || e[0] == 'M') { return 'm'; }
                        if (e[0] == 'o' || e[0] == 'O') { return 'o'; }
                        if (e[0] == 'i' || e[0] == 'I') { return 'i'; }
                        return 't';
                    }();
                    const double cap_hz_sel  = (h.sess_cap_hz >= 20u) ? static_cast<double>(h.sess_cap_hz)
                                             : (vcfg.c_max_hz > 20.0 ? vcfg.c_max_hz : 120.0);
                    const double rmin_hz_sel = (vcfg.c_min_hz > 20.0 ? vcfg.c_min_hz : 48.0);
                    const uint32_t k_sel = static_cast<uint32_t>(h.fg_k < 1 ? 1 : h.fg_k);
                    int64_t periodNs = (vcfg.c_max_hz > 0.0)
                        ? static_cast<int64_t>(std::llround(1e9 / vcfg.c_max_hz)) : 0;
                    if (meter_grid_mode == 't' && h.meter_trend_us > 1.0 && k_sel >= 2u) {
                        // trend：低频趋势批间隔 /k（跟趋势、滤抖动）+ MeterPace 相位累加(去重锚)
                        periodNs = mgpu::fg::meter_period_ns_from_interval(
                            h.meter_trend_us, k_sel, cap_hz_sel, rmin_hz_sel, periodNs);
                    } else if (meter_grid_mode == 'i' && h.meter_batch_us > 1.0 && k_sel >= 2u) {
                        // 纯真实批间隔直通（仅 FG，k≥2）
                        periodNs = mgpu::fg::meter_period_ns_from_interval(
                            h.meter_batch_us, k_sel, cap_hz_sel, rmin_hz_sel, periodNs);
                    } else if (meter_grid_mode != 'm' && h.sync != nullptr) {
                        // out：period_p50 中位目标（旧行为）
                        const double out_hz = mgpu::fg::meter_out_hz(
                            cap_hz_sel, static_cast<double>(h.sync->cap.period_p50_us), k_sel);
                        if (out_hz > 20.0) {
                            int64_t p = static_cast<int64_t>(std::llround(1e9 / out_hz));
                            const int64_t p_fast = static_cast<int64_t>(std::llround(1e9 / cap_hz_sel));
                            const int64_t p_slow = static_cast<int64_t>(std::llround(1e9 / (cap_hz_sel * 0.80)));
                            if (p < p_fast) { p = p_fast; }
                            if (p > p_slow) { p = p_slow; }
                            periodNs = p;
                        }
                    }
                    // B. Follow（MGPU_FOLLOW=1）：把"重锚基"从瞬时 SyncQPCTime 改成去偏后的值
                    //   （减去"实际显示时刻 − 上一批目标"的中位残差），像 OptiScaler FlipMeterFollow 消系统滞后/抖动。
                    int64_t fedBase = qpcNs;
                    static const bool use_follow = [] {
                        const char* e = std::getenv("MGPU_FOLLOW");
                        return (e != nullptr) && (e[0] == '1');
                    }();
                    if (use_follow && periodNs > 0) {
                        if (h.mf_last_base_ns > 0 && h.mf_last_period_ns > 0) {
                            const double predicted = static_cast<double>(h.mf_last_base_ns) +
                                                     static_cast<double>(h.mf_last_period_ns);
                            const double res = static_cast<double>(qpcNs) - predicted;
                            if (res > -3.0 * static_cast<double>(periodNs) && res < 3.0 * static_cast<double>(periodNs)) {
                                h.mf_res[h.mf_res_i] = res;
                                h.mf_res_i = (h.mf_res_i + 1u) % 9u;
                                if (h.mf_res_n < 9u) { ++h.mf_res_n; }
                            }
                        }
                        if (h.mf_res_n >= 3u) {
                            double tmp[9];
                            for (uint32_t i = 0; i < h.mf_res_n; ++i) { tmp[i] = h.mf_res[i]; }
                            for (uint32_t i = 1; i < h.mf_res_n; ++i) {   // 插入排序(≤9)
                                const double v = tmp[i]; int j = static_cast<int>(i) - 1;
                                while (j >= 0 && tmp[j] > v) { tmp[j + 1] = tmp[j]; --j; }
                                tmp[j + 1] = v;
                            }
                            const double med = tmp[h.mf_res_n / 2u];
                            fedBase = qpcNs - static_cast<int64_t>(std::llround(med));
                        }
                        h.mf_last_base_ns = fedBase;
                        h.mf_last_period_ns = periodNs;
                    }
                    h.fg.pacing_set_flip_anchor(fs.SyncRefreshCount, fedBase, periodNs);
                }
            }

            // 模式：auto 用策略判定；env 1/2 强制（用于 A/B）
            PresentMode use = h.mode;
            if (env_present == 1) { use = PresentMode::Vsync; }
            else if (env_present == 2) { use = PresentMode::Tearing; }
            else if (env_present == 3) { use = PresentMode::Immediate; }   // sync=0 Present(0,0)
            HRESULT hr = E_FAIL;
            const double p0 = now_ms();
            if (trace_on) {
                std::printf("[trace] f=%llu present enter sync=%u flags=0x%X fg=%d\n",
                            static_cast<unsigned long long>(h.frame), present_sync(use),
                            present_flags(use, h.tearing_ok), h.fg_on ? 1 : 0);
            }
            if (h.fg_on) {
                // tag 已在 list 关闭前打完；这里只给 present_id 然后 Present 代理链。
                h.fg.set_present_id(fg_pid_this);
                hr = h.fg.present(present_sync(use)) ? S_OK : E_FAIL;
            } else {
                hr = h.swap->Present(present_sync(use), present_flags(use, h.tearing_ok));
            }
            const double dt = now_ms() - p0;
            if (trace_on) {
                std::printf("[trace] f=%llu present hr=0x%08lX dt=%.2fms\n",
                            static_cast<unsigned long long>(h.frame),
                            static_cast<unsigned long>(hr), dt);
            }
            if (SUCCEEDED(hr)) {
                dur.push(dt);
                ++n_pres;
                fail_streak = 0u;
                // P2b：这一帧真的上了屏 -> 把 xm 槽还回去（单调 ack，producer 复用）
                if (h.mv_on) { h.ring.ack(h.mv_seq); }
                ack_advance(h, h.mv_seq);      // credit：单调推进 df_presented_seq
                h.last_pres_ms = static_cast<uint64_t>(now_ms());
                // v3 同步：把 present 心跳写回 DfSync（producer 的限帧器/看门狗用它判断
                //   消费者是否还活着；不发布 pace 时它只是心跳，但 1:1 要写）。
                if (h.sync != nullptr) {
                    LARGE_INTEGER qp{};
                    QueryPerformanceCounter(&qp);
                    h.sync->presented_qpc = static_cast<uint64_t>(qp.QuadPart);
                    h.sync->presented_seq = static_cast<uint64_t>(fg_pid_this);
                }
                ++h.flip;
                // ★ v3 §27.10：Present 成功后立刻把**下一槽**拷进另一台 pool ——
                //   它在 prep 队列的空窗里跑完，下一帧的 prep 就不再占关键路径。
                if (h.mv_on && h.prefetch_on && h.fg_k > 1 && !h.pf_valid &&
                    !h.ring.stream_codec(mgpu::fg::xm::kStreamMv) &&
                    !h.ring.stream_codec(mgpu::fg::xm::kStreamDepth)) {
                    const uint32_t ns = h.ring.slots();
                    if (ns > 0u) {
                        const uint32_t nslot = (h.mv_slot + 1u) % ns;
                        ID3D12Fence* pfs = h.ring.fence(nslot);
                        const uint64_t pfv = h.ring.fence_value(nslot);
                        if (pfs != nullptr && pfv != 0ull && pfs->GetCompletedValue() >= pfv) {
                            const uint32_t pfp = (h.pf_pool == 0u) ? 1u : 0u;
                            const uint32_t pi2 = h.prep_idx & 1u;
                            if (SUCCEEDED(h.prep_alloc[pi2]->Reset()) &&
                                SUCCEEDED(h.prep_list[pi2]->Reset(h.prep_alloc[pi2].Get(), nullptr))) {
                                ID3D12GraphicsCommandList* cl2 = h.prep_list[pi2].Get();
                                auto bar2 = [&](ID3D12Resource* r, D3D12_RESOURCE_STATES a,
                                                D3D12_RESOURCE_STATES b2) {
                                    if (r == nullptr || a == b2) { return; }
                                    D3D12_RESOURCE_BARRIER t2{};
                                    t2.Type = D3D12_RESOURCE_BARRIER_TYPE_TRANSITION;
                                    t2.Transition.pResource = r;
                                    t2.Transition.Subresource =
                                        D3D12_RESOURCE_BARRIER_ALL_SUBRESOURCES;
                                    t2.Transition.StateBefore = a;
                                    t2.Transition.StateAfter  = b2;
                                    cl2->ResourceBarrier(1, &t2);
                                };
                                auto cp2 = [&](ID3D12Resource* src, ID3D12Resource* dst) {
                                    if (src == nullptr || dst == nullptr) { return; }
                                    D3D12_TEXTURE_COPY_LOCATION s2{};
                                    s2.pResource = src;
                                    s2.Type = D3D12_TEXTURE_COPY_TYPE_SUBRESOURCE_INDEX;
                                    s2.SubresourceIndex = 0;
                                    D3D12_TEXTURE_COPY_LOCATION d2{};
                                    d2.pResource = dst;
                                    d2.Type = D3D12_TEXTURE_COPY_TYPE_SUBRESOURCE_INDEX;
                                    d2.SubresourceIndex = 0;
                                    const D3D12_BOX box{ 0, 0, 0, h.ssw, h.ssh, 1 };
                                    cl2->CopyTextureRegion(&d2, 0, 0, 0, &s2, &box);
                                };
                                ID3D12Resource* mvs = h.ring.mv(nslot);
                                ID3D12Resource* dps = h.ring.depth(nslot);
                                bool ok = (mvs != nullptr && dps != nullptr);
                                if (ok) {
                                    bar2(mvs, D3D12_RESOURCE_STATE_COMMON,
                                         D3D12_RESOURCE_STATE_COPY_SOURCE);
                                    bar2(dps, D3D12_RESOURCE_STATE_COMMON,
                                         D3D12_RESOURCE_STATE_COPY_SOURCE);
                                    bar2(h.mv_pool[pfp].Get(), D3D12_RESOURCE_STATE_COMMON,
                                         D3D12_RESOURCE_STATE_COPY_DEST);
                                    bar2(h.dep_pool[pfp].Get(), D3D12_RESOURCE_STATE_COMMON,
                                         D3D12_RESOURCE_STATE_COPY_DEST);
                                    cp2(mvs, h.mv_pool[pfp].Get());
                                    cp2(dps, h.dep_pool[pfp].Get());
                                    bar2(h.mv_pool[pfp].Get(), D3D12_RESOURCE_STATE_COPY_DEST,
                                         D3D12_RESOURCE_STATE_COMMON);
                                    bar2(h.dep_pool[pfp].Get(), D3D12_RESOURCE_STATE_COPY_DEST,
                                         D3D12_RESOURCE_STATE_COMMON);
                                    bar2(mvs, D3D12_RESOURCE_STATE_COPY_SOURCE,
                                         D3D12_RESOURCE_STATE_COMMON);
                                    bar2(dps, D3D12_RESOURCE_STATE_COPY_SOURCE,
                                         D3D12_RESOURCE_STATE_COMMON);
                                }
                                (void)cl2->Close();
                                if (ok) {
                                    ID3D12CommandList* ls2[1] = { cl2 };
                                    h.q_prep->ExecuteCommandLists(1, ls2);
                                    ++h.prep_val;
                                    (void)h.q_prep->Signal(h.prep_fence.Get(), h.prep_val);
                                    h.pf_valid = true;
                                    h.pf_slot  = nslot;
                                    h.pf_pool  = pfp;
                                }
                            }
                        }
                    }
                }
                if (h.frame == 0ull) {
                    std::printf("[host] first present ok (mode=%s sync=%u flags=0x%X)\n",
                                present_mode_name(use), present_sync(use),
                                present_flags(use, h.tearing_ok));
                }
            } else {
                ++n_fail;
                ++fail_streak;
                if (hr == DXGI_ERROR_DEVICE_REMOVED || hr == DXGI_ERROR_DEVICE_HUNG ||
                    hr == DXGI_ERROR_DEVICE_RESET) {
                    std::printf("[host] Present hr=0x%08lX -> abort immediately\n",
                                static_cast<unsigned long>(hr));
                    print_removed_reason(h, "present");
                    dump_d3d12_messages(h.dev.Get(), "present");
                    quit = true;
                    break;
                }
                if (fail_streak == 1u) {
                    std::printf("[host] Present(hr=0x%08lX) failed: mode=%s sync=%u flags=0x%X\n",
                                static_cast<unsigned long>(hr), present_mode_name(use),
                                present_sync(use), present_flags(use, h.tearing_ok));
                }
                if (fail_streak >= 8u) {
                    std::printf("[host] Present failed %u times in a row -> abort\n", fail_streak);
                    print_removed_reason(h, "present-streak");
                    dump_d3d12_messages(h.dev.Get(), "present-streak");
                    quit = true;
                    break;
                }
            }
            ++h.frame;

            // ------------------------------------------------ 每秒遥测 ----
            const double tn = now_ms();
            if (tn - last_win >= 1000.0) {
                const double win_dt = tn - last_win;
                last_win = tn;
                double p50 = 0.0, p99 = 0.0, mx = 0.0;
                dur.percentile(p50, p99, mx);
                const double ivmed = iv.median();
                const double out_meas = (ivmed > 0.05) ? (1000.0 / ivmed) : 0.0;
                // 输入率：P1 = 抓到的帧（游戏自身帧率）；P0 = 我们请求的速率
                const uint32_t cap_delta = static_cast<uint32_t>(h.cap_frames - cap_prev);
                const double in_hz = h.game_mode
                    ? (static_cast<double>(cap_delta) * 1000.0 /
                       std::max(1.0, win_dt))
                    : rate;
                cap_prev = h.cap_frames;
                const uint32_t acq_delta = static_cast<uint32_t>(h.n_acq - acq_prev);
                acq_prev = h.n_acq;
                // FG 打开时，输出率 = k × 输入率（XeFG 每批插 k-1 帧）
                double out_decl_hz = (in_hz > 1.0) ? in_hz : rate;
                if (h.fg_on && h.fg_k > 1) { out_decl_hz *= static_cast<double>(h.fg_k); }

                // ★ 真实翻转（SyncRefreshCount 差分）：VRR 的最强进程内证据。
                //   面板跟随 -> 每次 present 恰好一次刷新（rpp ≈ 1.0）；
                //   固定刷新 -> 面板按 C_max 扫（我们 90/s、面板 120/s -> rpp ≈ 0.75）。
                double flip_hz = 0.0, rpp = 0.0, flip_us = 0.0;
                uint32_t flip_delta = 0u, pres_dxgi = 0u;
                {
                    DXGI_FRAME_STATISTICS fs{};
                    if (SUCCEEDED(h.swap->GetFrameStatistics(&fs))) {
                        if (have_fs && win_dt > 1.0 &&
                            fs.SyncRefreshCount >= fs_prev.SyncRefreshCount &&
                            fs.PresentCount >= fs_prev.PresentCount) {
                            const uint32_t ds = fs.SyncRefreshCount - fs_prev.SyncRefreshCount;
                            const uint32_t dp = fs.PresentCount - fs_prev.PresentCount;
                            flip_delta = ds; pres_dxgi = dp;
                            flip_hz = static_cast<double>(ds) * 1000.0 / win_dt;
                            if (dp > 0u) { rpp = static_cast<double>(ds) / static_cast<double>(dp); }
                            // ★ 真实 vblank 周期 = ΔQPC / ΔSyncRefreshCount（µs）。
                            //   稳态若 ~8600µs(116Hz) 稳定 => 面板确实 116，flip 的 ±3 只是"每窗整数帧数"
                            //   的测量假象；若 vper 在 8333~8600 间跳 => 面板真在 116↔120 抖。
                            if (ds > 0u) {
                                LARGE_INTEGER fq{}; QueryPerformanceFrequency(&fq);
                                const double dq = static_cast<double>(
                                    fs.SyncQPCTime.QuadPart - fs_prev.SyncQPCTime.QuadPart);
                                if (fq.QuadPart > 0 && dq > 0.0) {
                                    flip_us = (dq / static_cast<double>(fq.QuadPart)) * 1e6 /
                                              static_cast<double>(ds);
                                }
                            }
                        }
                        fs_prev = fs;
                        have_fs = true;
                    }
                }

                VrrWindowSample s;
                s.present_p50_ms = p50;
                s.present_p99_ms = p99;
                s.present_max_ms = mx;
                s.out_decl_hz    = out_decl_hz;
                s.out_meas_hz    = out_meas;
                s.comp_period_ms = dwm_comp_period_ms();
                s.flip_hz             = flip_hz;
                s.refresh_per_present = rpp;
                // D = 这批 k 帧占的**时长** = 输入间隔（不是 out_decl：那已经乘过 k 了）。
                //   over_supply/lfc 用的是 D/k，填错会让正常配置误报 OVER_SUPPLY。
                s.D_ms           = (in_hz > 1.0) ? (1000.0 / in_hz) : 0.0;
                s.k              = static_cast<uint32_t>(std::max(1, h.fg_k));  // P2：k 来自 FG
                s.presents       = n_pres;
                s.skipped        = n_fail;
                const VrrWindowResult r = policy.on_window(s);
                const mgpu::fg::FgPresentStatus fst = h.fg.last_status();
                const uint32_t fgpres = (fst.frames_presented >= fg_pres_prev)
                                            ? (fst.frames_presented - fg_pres_prev) : fst.frames_presented;
                fg_pres_prev = fst.frames_presented;

                PresentMode want = r.mode;
                // ★ 政策在 out_decl 顶到面板上限时会切 Immediate（P0 的旧规则）。
                //   FG+VRR 场景（v3 同形）应当保持 FLIP_VRR：实测 40x3=120 时切 Immediate
                //   会让 present 从 15ms 涨到 23ms、丢 FLIP_VRR 标记。故默认不自动切，
                //   需要时用 MGPU_VRR_PRESENT=2 显式指定。
                if (want == PresentMode::Immediate && h.mode != PresentMode::Immediate &&
                    env_present != 2 && env_present != 3) {
                    want = h.mode;
                }
                if (env_present == 1) { want = PresentMode::Vsync; }
                else if (env_present == 2) { want = PresentMode::Tearing; }
                else if (env_present == 3) { want = PresentMode::Immediate; }   // sync=0 Present(0,0)
                if (want != h.mode) {
                    std::printf("[host] mode %s -> %s (state=%s)\n",
                                present_mode_name(h.mode), present_mode_name(want),
                                vrr_state_name(r.state));
                    h.mode = want;
                } else if (r.changed) {
                    std::printf("[host] vrr state -> %s (mode=%s)\n", vrr_state_name(r.state),
                                present_mode_name(h.mode));
                }
                std::printf("[host] rate=%.0f vrr=%s mode=%s in=%.1f out_decl=%.1f out_meas=%.1f"
                            " flip=%.1fHz rpp=%.2f present=%.2f/%.2f/%.2fms"
                            " comp=%.2fms(proxy) buf=%u band=[%u,%u] k=%d%s%s%s%s%s"
                            " ivp50=%.2f ivmax=%.2f fg=%d/%u/%u/%d"
                            " cap=%u acq=%u pres=%u fgpres=%u flipD=%u pDx=%u vper=%.0fus meter=%d sess=%s conn=%u healthy=%u\n",
                            rate, vrr_state_name(r.state), present_mode_name(h.mode), in_hz,
                            out_decl_hz, out_meas, flip_hz, rpp, p50, p99, mx,
                            s.comp_period_ms, h.bufs, r.k_band_lo, r.k_band_hi, h.fg_k,
                            r.flip_vrr ? " FLIP_VRR" : "",
                            r.flip_lfc ? " FLIP_LFC" : "",
                            r.flip_fixed ? " FLIP_FIXED" : "",
                            r.over_supply ? " OVER_SUPPLY" : "",
                            r.lfc_risk ? " LFC_RISK" : "",
                            iv.median(), iv.mean(),
                            h.fg_on ? 1 : 0, fst.frames_presented,
                            static_cast<unsigned>(fst.enabled),
                            static_cast<int>(fst.result),
                            cap_delta, acq_delta, n_pres, fgpres, flip_delta, pres_dxgi,
                            flip_us, h.pacing_live ? 1 : 0,
                            mgpu::fg::to_string(h.sreg.phase(h.sess_member)),
                            h.sreg.connected(h.sess_member) ? 1u : 0u,
                            h.sreg.healthy() ? 1u : 0u);
                if (jf != nullptr) {
                    std::fprintf(jf,
                                 R"({"epoch":%lld,"ts":%.0f,"rate":%.0f,"vrr":"%s","mode":"%s",)"
                                 R"("in_hz":%.1f,"out_decl":%.1f,"out_meas":%.1f,)"
                                 R"("flip_hz":%.1f,"rpp":%.3f,)"
                                 R"("p50":%.2f,"p99":%.2f,)"
                                 R"("pmax":%.2f,"comp_ms":%.2f,"buf":%u,"band_lo":%u,)"
                                 R"("band_hi":%u,"presents":%u,"skipped":%u,)"
                                 R"("flip_vrr":%d,"flip_lfc":%d,"flip_fixed":%d,)"
                                 R"("over_supply":%d,"lfc_risk":%d,"force_off":%d,)"
                                 R"("src":"%s","frame":%llu})" "\n",
                                 static_cast<long long>(std::time(nullptr)), tn, rate,
                                 vrr_state_name(r.state), present_mode_name(h.mode),
                                 in_hz, out_decl_hz, out_meas, flip_hz, rpp, p50, p99, mx,
                                 s.comp_period_ms, h.bufs,
                                 r.k_band_lo, r.k_band_hi, n_pres, n_fail,
                                 r.flip_vrr ? 1 : 0, r.flip_lfc ? 1 : 0, r.flip_fixed ? 1 : 0,
                                 r.over_supply ? 1 : 0, r.lfc_risk ? 1 : 0,
                                 r.force_off ? 1 : 0,
                                 h.game_mode ? "game" : "test",
                                 static_cast<unsigned long long>(h.frame));
                    std::fflush(jf);
                }
                if (h.osd != nullptr) {
                    wchar_t line[192]{};
                    // 注意：宽格式里 %s 要 wchar_t*，我们只有窄名字 -> 用 MSVC 的 %S。
                    swprintf(line, 192,
                             L"vrr host %S %S  in=%.1fHz out=%.1fHz  present=%.2fms  [%s]",
                             present_mode_name(h.mode), vrr_state_name(r.state),
                             in_hz, out_decl_hz, p50,
                             r.comp_follow ? L"comp follows (proxy)" : L"comp fixed (proxy)");
                    mgpu::fg::osd_panel_render(h.osd, line, static_cast<int>(wcslen(line)),
                                               8, 8, static_cast<int>(GetDpiForWindow(h.win)));
                }
                dur.reset();
                iv.reset();
                n_pres = 0u;
                n_fail = 0u;
                // P29（§12.6）：批内节奏统计 + 双卡安全治理器（每秒一拍）。
                if (h.pacing_live) {
                    const double vb = (vcfg.c_max_hz > 0.0) ? (1000.0 / vcfg.c_max_hz) : 8.333;
                    mgpu::runtime::PacingGovernor::Inputs gin{};
                    // 治理器只用消费端"停滞"信号（ack 心跳过旧）；drain/extra 在基线就偏大，不能当判据。
                    if (h.sync != nullptr && h.sync->df_presented_qpc != 0ull) {
                        const uint64_t nowq = qpc_us();
                        gin.ack_age_ms = (nowq > h.sync->df_presented_qpc)
                            ? static_cast<uint32_t>((nowq - h.sync->df_presented_qpc) / 1000ull) : 0u;
                    }
                    // over-supply 门控：out_decl > 刷新率时**不开** takeover（此 regime 接管只会更差）。
                    // in_band 仅作诊断显示；是否接管用设计自己的信号：RUN + k>=3（此时生产端限帧器
                    //   已把游戏钉到 k/C，天然 in-band；不再用会误判的 WGC in_hz 做门控）。
                    const bool in_band   = (in_hz > 0.5) && (out_decl_hz <= vcfg.c_max_hz * 1.02);
                    const bool requested = (h.pacing_mode >= 2) &&
                                           (h.ctl.state() == mgpu::fg::FgState::Run) &&
                                           (h.fg_k >= 3);
                    const auto pst = h.fg.pacing_stats(vb);
                    gin.extra_wait_ns = pst.extra_wait_ns;
                    const bool allow = h.pacer_gov.update(gin, requested);
                    h.fg.pacing_set_enabled(allow);
                    const uint64_t dd = h.n_drain_fail - h.p29_drain_prev; h.p29_drain_prev = h.n_drain_fail;
                    const uint64_t sd = h.n_ring_starve - h.p29_starve_prev; h.p29_starve_prev = h.n_ring_starve;
                    std::printf("[host] P29 mode=%u in=%.1f out_decl=%.1f inband=%d out=%llu sched=%llu"
                                " ip=%.2f/%.2f/%.2f min=%.2f max=%.2f dup=%u gap=%u extra=%.1fms ack=%ums allow=%d\n",
                                h.fg.pacing_mode(), in_hz, out_decl_hz, in_band ? 1 : 0,
                                static_cast<unsigned long long>(pst.outputs),
                                static_cast<unsigned long long>(pst.scheduler_calls),
                                pst.p50_ms, pst.p95_ms, pst.p99_ms, pst.min_ms, pst.max_ms,
                                pst.dup_lt_half_vb, pst.gap_ge_1p5_vb, pst.extra_wait_ns / 1e6,
                                gin.ack_age_ms, allow ? 1 : 0);
                    std::fflush(stdout);
                    // 结构化 CSV（每窗口一行，供离线分析节奏形状 = 强卡顿(周期 gap) vs 弱卡顿(频繁 dup)）
                    if (h.p29csv == nullptr) {
                        const char* jp = std::getenv("MGPU_HOST_JSONL");
                        char path[MAX_PATH]{};
                        if (jp != nullptr && jp[0] != '\0') {
                            std::snprintf(path, sizeof(path), "%s", jp);
                            char* dot = std::strrchr(path, '.');
                            if (dot != nullptr) { std::strcpy(dot, "_p29.csv"); }
                            else { std::strncat(path, "_p29.csv", sizeof(path) - std::strlen(path) - 1); }
                        } else { std::snprintf(path, sizeof(path), "p29.csv"); }
                        h.p29csv = std::fopen(path, "w");
                        if (h.p29csv != nullptr) {
                            std::fprintf(h.p29csv, "ts,mode,in_hz,out_decl,inband,out,sched,ip50,ip95,ip99,ipmin,ipmax,dup,gap,extra_ms,ack_ms,allow,drain,starve\n");
                            std::printf("[host] P29 csv -> %s\n", path);
                        }
                    }
                    if (h.p29csv != nullptr) {
                        std::fprintf(h.p29csv,
                            "%.0f,%u,%.1f,%.1f,%d,%llu,%llu,%.3f,%.3f,%.3f,%.3f,%.3f,%u,%u,%.2f,%u,%d,%llu,%llu\n",
                            tn, h.fg.pacing_mode(), in_hz, out_decl_hz, in_band ? 1 : 0,
                            static_cast<unsigned long long>(pst.outputs),
                            static_cast<unsigned long long>(pst.scheduler_calls),
                            pst.p50_ms, pst.p95_ms, pst.p99_ms, pst.min_ms, pst.max_ms,
                            pst.dup_lt_half_vb, pst.gap_ge_1p5_vb, pst.extra_wait_ns / 1e6,
                            gin.ack_age_ms, allow ? 1 : 0,
                            static_cast<unsigned long long>(dd), static_cast<unsigned long long>(sd));
                        std::fflush(h.p29csv);
                    }
                }
            }
        }
        std::printf("[host] segment done rate=%.0f frames=%llu\n", rate,
                    static_cast<unsigned long long>(h.frame));
    }

    // ------------------------------------------------------------ 收尾 ----
    if (h.osd != nullptr) { DestroyWindow(h.osd); h.osd = nullptr; }
    if (h.ev != nullptr) { CloseHandle(h.ev); h.ev = nullptr; }
    if (jf != nullptr) { std::fclose(jf); jf = nullptr; }
    if (h.p29csv != nullptr) { std::fclose(h.p29csv); h.p29csv = nullptr; }
    // XeFG 持有我们的链，且会检查引用计数：**必须先放掉我们自己的代理链/后缓冲引用**，
    //   再 shutdown（否则库打出 "CRITICAL Integration issue: Swap Chain reference counter
    //   is not 0 after xefgSwapChainDestroy"）。
    for (uint32_t i = 0; i < 4; ++i) { h.backbuf[i].Reset(); }
    h.swap3.Reset();
    h.swap.Reset();
    if (h.fg_on) {
        (void)h.fg.set_enabled(false);
        h.fg.shutdown();
        h.fg_on = false;
    }
    h.bar.Reset();
    h.bar_fp = D3D12_PLACED_SUBRESOURCE_FOOTPRINT{};
    DestroyWindow(h.win);
    std::printf("[host] done frames=%llu\n", static_cast<unsigned long long>(h.frame));
    return 0;
}
#endif  // _WIN32
