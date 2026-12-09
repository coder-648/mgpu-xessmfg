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
//    MGPU_HOST_CHAIN=desc|handover  // 交换链路线：desc=默认（XeFG 按 desc 自建 native 链），
//                                   //   handover=自建链后移交（今天的路线，保留作回退）
//    MGPU_HOST_BUFFERS=3            // BufferCount 2..8（desc 路线 2..16，默认 8）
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
#include "mgpu/runtime/k_gear_sw.h"         // 34：FSR-lane 倍率调节器（固定 H + cap=H/k）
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
#include "mgpu/runtime/cap_aimd.h"    // cap AIMD（MGPU_CAP_AIMD）
#include "mgpu/fg/xefg_pacing.h"            // lane 感知（flip_meter_lane）
#include "mgpu/fg/mfg_pacing_host.h"       // 路线 A/M2：上游 sdk_pacing 门面（遥测/世代）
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
    // DXGI 交换链的 BufferCount 上限（路线 A/M1：desc 路线要能开到 8/16）。
    static constexpr uint32_t kMaxChainBuffers = 16u;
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
    ComPtr<ID3D12Resource>            backbuf[kMaxChainBuffers];
    ComPtr<ID3D12Resource>            bar;      // UPLOAD 纹理（竖直亮条）
    D3D12_PLACED_SUBRESOURCE_FOOTPRINT bar_fp{};
    // 全部 COMMON（D3D12_RESOURCE_STATE_COMMON == 0，值初始化即为它）。
    D3D12_RESOURCE_STATES             state[kMaxChainBuffers]{};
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
    // ---- 块 34：FSR-lane 专线（docs/rewrite/34_FSR_LANE_REGULATOR.md）------
    //   H 固定（sess_cap_hz）→ cap = H/k 派生 → k 由 k_gear_sw 做窗口级搜索；
    //   T 固定 = 1/H（cap 绑定时），断掉"输出速率 ↔ 输入速率"的 credit 反馈环。
    mgpu::runtime::FsrGear fsr_gear{};
    bool     fsr_configured = false;     // 首次进入时按 H/kmax 配一次
    bool     fsr_path       = false;     // 本拍是否走 FSR 专线（lane==1 && env 开）
    bool     fsr_auto_ok    = false;     // ★ 自动档不跑专线（那里没有 MV/Depth acquire）
    double   fsr_log_ms     = 0.0;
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
    bool buf_clock    = false;                    // 抖动缓冲时钟（MGPU_METER_GRID=buf，见 flip_buffer_clock.h）
    bool flip_queue   = false;                    // flip queue（MGPU_FLIP_QUEUE=1，GPU 侧闸门，见 flip_queue.h）
    bool upstream_pacing = false;                 // 路线 A/M2：上游 sdk_pacing 已接管（Install+Register）
    bool cap_from_vsync  = false;                 // 路线 A/M4：用实测刷新校准 cap（MGPU_CAP_FROM_VSYNC=1）
    bool cap_from_vsync_done = false;             // 只校准一次（且只在 RUN 之前）
    bool latency_proven  = false;                 // MGPU_LATENCY_PROVEN=1：把我们的 sleep 点声明为 proven
    // 路线 A / S0：关键路径分段累计（每秒窗口汇总后清零）
    double   loop_prev_p0 = 0.0;
    double   loop_sum_period = 0.0, loop_sum_prep = 0.0, loop_sum_submit = 0.0, loop_sum_present = 0.0;
    // ★ 2026-12-10：把 other 拆成"等下一帧的空转(idle)"与"真活(work)"。
    //   实测 other≈14~17ms，若绝大部分是 Sleep(1) 轮询 → 消费者不是 CPU 瓶颈，
    //   抖动来自"批到达时刻"本身（输入抖动 × k 放大），优化方向就完全不同。
    double   loop_sum_idle = 0.0;
    uint32_t loop_idle_n = 0u;
    // ★ 2026-12-10：再把 other 拆三段，定位限速方
    double   loop_sum_alloc = 0.0;   // 等 allocator 可复用（= 等两批前的 GPU 完成）
    double   loop_sum_stats = 0.0;   // GetFrameStatistics（DWM proxy 上可能很慢）
    double   loop_sum_drain = 0.0;   // WGC drain_game

    uint32_t loop_n = 0;
    // ★ 路线 A / S2：**双缓冲 allocator/list** —— 只等"两批之前"那次提交，
    //   把"等上一批 GPU 完成"（真机 S0 实测 `other`≈23~27ms）从关键路径上拿掉。
    //   `MGPU_PREP_AHEAD=0` 回退到单缓冲（旧的串行行为）。
    ComPtr<ID3D12CommandAllocator>    alloc2;
    ComPtr<ID3D12GraphicsCommandList> list2;
    uint64_t  fval_slot[2] = {0ull, 0ull};   // 每个槽位最近一次提交的 fence 值
    uint32_t  alloc_slot  = 0u;
    bool      prep_ahead  = true;
    uint32_t  k_over_n    = 0u;   // S3：连续 over-supply 窗口数（k 预算守卫）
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
        // ★ 路线 A / S2：第二套 allocator/list（失败则自动回退单缓冲）
        h.prep_ahead = mgpu::env_flag_value(std::getenv("MGPU_PREP_AHEAD"), true);
        if (h.prep_ahead) {
            if (FAILED(h.dev->CreateCommandAllocator(D3D12_COMMAND_LIST_TYPE_DIRECT,
                                                     IID_PPV_ARGS(&h.alloc2))) ||
                FAILED(h.dev->CreateCommandList(0, D3D12_COMMAND_LIST_TYPE_DIRECT,
                                                h.alloc2.Get(), nullptr, IID_PPV_ARGS(&h.list2)))) {
                std::printf("[host] S2: second command slot failed -> single-allocator fallback\n");
                h.alloc2.Reset(); h.list2.Reset();
                h.prep_ahead = false;
            } else {
                (void)h.list2->Close();   // 与主 list 一致：创建后先关，等 Reset
                std::printf("[host] S2: double-buffered command slots ON (MGPU_PREP_AHEAD=0 to disable)\n");
            }
            std::fflush(stdout);
        }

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
    // ---- 路线 A / M1：交换链路线 MGPU_HOST_CHAIN=desc|handover ------------------
    //   desc（默认）= **不自建链**：把 hwnd/factory/desc 交给 XeFG，
    //                pApplicationSwapChain=NULL，由 XeFG 按我们的 DXGI_SWAP_CHAIN_DESC1
    //                自建 native 链（上游 sdk_pacing 的 flip queue 就是按这条路设计的）。
    //   证据（2026-12-08 真机）：handover 路线下自建链 >4 buffers 直接 DEVICE_REMOVED
    //                （5/6/8 全挂，4 可用）→ flip queue 容量只有 3，5X/6X 整批被
    //                small_chain 拒。desc 路线才能把 native 链抬到 8（M2 的验收前提）。
    //   handover = 今天的路线（自建链 + 移交），保留作回退。
    const char* chain_env = std::getenv("MGPU_HOST_CHAIN");
    const bool chain_desc = !(chain_env != nullptr && (chain_env[0] == 'h' || chain_env[0] == 'H'));
    const bool desc_chain = want_fg && chain_desc;   // 只有 FG 模式才把建链交给 XeFG
    const int bufs_hi = desc_chain ? 16 : 8;         // desc 路线放到 DXGI 上限 16
    h.bufs = static_cast<uint32_t>(
        std::clamp(env_int("MGPU_HOST_BUFFERS", desc_chain ? 8 : 3), 2, bufs_hi));
    std::printf("[host] chain route=%s bufs=%u (range 2..%d)\n",
                desc_chain ? "desc" : "handover", h.bufs, bufs_hi);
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
    if (desc_chain) {
        // desc 路线：链由 XeFG 建（下面的 InitFromSwapChainDesc），这里只报 desc 摘要。
        std::printf("[host] chain desc (XeFG builds it) bufs=%u %ux%u fmt=R10G10B10A2 "
                    "effect=%d flags=0x%X tearing=%d\n",
                    scd.BufferCount, scd.Width, scd.Height, static_cast<int>(scd.SwapEffect),
                    scd.Flags, h.tearing_ok ? 1 : 0);
    } else {
        const HRESULT hsc = factory->CreateSwapChainForHwnd(h.queue.Get(), h.win, &scd,
                                                            nullptr, nullptr, &h.swap);
        std::printf("[host] CreateSwapChainForHwnd hr=0x%08lX bufs=%u fmt=R10G10B10A2 tearing=%d\n",
                    static_cast<unsigned long>(hsc), h.bufs, h.tearing_ok ? 1 : 0);
        if (FAILED(hsc)) { return 4; }
        h.swap.As(&h.swap3);
    }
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

    // ---- 路线 A / M2：pacing env 必须在 fg.init() **之前**解析 -------------------
    //   上游 `sdk_pacing::Install` 用 fg78 profile 的 witness 字节匹配已加载镜像，
    //   而 witness#0 覆盖 0x1A5DE0..0x1A5DF2，正好包含我们 MFG 解锁补丁改写的
    //   0x1A5DE4 → **hook 必须在 unlock 之前装**。init() 内部按这个标志决定。
    const char* pm_env = std::getenv("MGPU_XEFG_PACING");
    bool pacing_self = false;
    if (pm_env != nullptr) {
        // ★ `self` = 显式要求"自研 takeover + 自研 gate" → pacing_mode 必须是 2，
        //   否则下面 `if (h.pacing_mode > 0 && ...)` 整块被跳过 → **一个 pacing 都不生效**
        //   （真机 2026-12-08 复现：`MGPU_XEFG_PACING=self` 打出 `-> off`、enable_pacing 一次没调）。
        if (std::strcmp(pm_env, "self") == 0) { pacing_self = true; h.pacing_mode = 2; }
        else if (std::strcmp(pm_env, "takeover") == 0) { h.pacing_mode = 2; }
        else if (std::strcmp(pm_env, "observe") == 0) { h.pacing_mode = 1; }
        else { h.pacing_mode = std::atoi(pm_env) != 0 ? 2 : 0; }
    }
    {
        const char* fq_env = std::getenv("MGPU_FLIP_QUEUE");
        h.flip_queue = (fq_env != nullptr) &&
                       (fq_env[0] == '1' || fq_env[0] == 't' || fq_env[0] == 'T');
        // ★ flip meter 分模块（2026-12-08）：显式给了 `MGPU_FLIP_METER=auto|sw|os|drv` 就等价于
        //   "要 flip meter"，不必再单独设 `MGPU_FLIP_QUEUE=1`（两者任一均可开启）。
        //   注意 `os`（OptiScaler lane）与 `off` 都以 'o' 开头，必须按整串判定。
        if (!h.flip_queue) {
            const char* fm = std::getenv("MGPU_FLIP_METER");
            if (fm != nullptr && fm[0] != '\0' && fm[0] != '0') {
                const bool off = (fm[0] == 'o' || fm[0] == 'O') &&
                                 (fm[1] == '\0' || fm[1] == 'f' || fm[1] == 'F');
                if (!off) h.flip_queue = true;
            }
        }
    }
    if (want_fg) { h.fg.pacing_want_upstream(h.flip_queue && !pacing_self); }
    // 低延迟 pacing 的"证明过的睡眠点"：上游只在最近 1 秒内见过 SleepBeforeInput(**true**)
    //   之后才敢把"每帧都有的那部分 hold"搬到睡眠点（否则 take 恒为 0，held 白留着 —— 真机
    //   2026-12-08 复现：held≈10.6ms、take=0、ineffective 递增）。
    //   我们的睡眠点语义上确实是"读取 producer（=输入）之前"的宿主等待点，所以这里允许
    //   用 MGPU_LATENCY_PROVEN=1 显式声明为 proven，做 A/B。
    h.latency_proven = mgpu::env_flag_value(std::getenv("MGPU_LATENCY_PROVEN"), false);
    std::printf("[host] latency proven=%d (MGPU_LATENCY_PROVEN)\n", h.latency_proven ? 1 : 0);
    std::printf("[host] pacing env: MGPU_XEFG_PACING=%s flip_queue=%d -> %s\n",
                (pm_env != nullptr) ? pm_env : "(unset)", h.flip_queue ? 1 : 0,
                (h.flip_queue && !pacing_self)
                    ? "upstream sdk_pacing"
                    : ((h.pacing_mode > 0) ? "self (thunk takeover)" : "off"));

    // 路线 A / S1：宿主**可能用到**的最大 k（= 最多几张输出/批）→ 决定 native 链后缓冲数。
    //   与下面 `k_env` 的初始化同源（同一个 env、同一套 auto 判定）。
    //   buffers = clamp(2k+4, 8, 16)：链要能容纳"两批在飞"，否则上游的深度目标（毫秒量纲）
    //   会超过链预算（槽位量纲）→ 永久饱和 → present 被反压（真机 D1/D2）。
    const int  k_env_early  = env_int("MGPU_HOST_FG_K", -1);
    const bool k_auto_early = (k_env_early < 0 || k_env_early == 0);
    const int  k_max_chain  = k_auto_early ? 4 : std::max(2, k_env_early);
    std::printf("[host] chain k-max=%d (%s) -> native buffers %u..16\n",
                k_max_chain, k_auto_early ? "auto" : "fixed",
                static_cast<unsigned>(std::min(16, std::max(8, 2 * k_max_chain + 4))));

    // ---- P2 / 路线 A：把链交给 XeFG ---------------------------------------------
    //   两条路线的区别只在"谁 CreateSwapChainForHwnd"：
    //     · desc     ：我们只给 hwnd/factory/desc，XeFG 自建 native 链（pApplicationSwapChain=NULL）
    //     · handover ：我们先建 h.swap，再连同引用一起交出去（今天的路线）
    //   之后一律用**代理链**：GetBuffer / GetCurrentBackBufferIndex / Present 全走它。
    //   颜色空间也改到代理链上设（v3 同序：先 init 再 SetColorSpace1）。
    if (want_fg) {
        if (h.swap != nullptr) {
            DXGI_SWAP_CHAIN_DESC1 d1{};
            if (SUCCEEDED(h.swap->GetDesc1(&d1))) {
                std::printf("[host] chain desc: %ux%u fmt=%d bufs=%u effect=%d flags=0x%X"
                            " scaling=%d alpha=%d\n",
                            d1.Width, d1.Height, static_cast<int>(d1.Format), d1.BufferCount,
                            static_cast<int>(d1.SwapEffect), d1.Flags,
                            static_cast<int>(d1.Scaling), static_cast<int>(d1.AlphaMode));
            }
        } else {
            std::printf("[host] chain desc: not created by us (desc route, %ux%u bufs=%u)\n",
                        scd.Width, scd.Height, scd.BufferCount);
        }
        // 基线字段（retry 复用的不变部分）
        mgpu::fg::XessFgInitDesc base{};
        base.device = h.dev.Get();
        base.command_queue = h.queue.Get();
        base.max_interpolated = 0xFFFFFFFFu;        // USE_MAX_SUPPORTED
        base.depth_inverted = mgpu::env_flag_value(std::getenv("MGPU_DEPTH_INVERTED"), false);
        // 路线 A / S1：抬 native 链深的前提是"**有** flip queue"，而不是"用上游的 flip queue"。
        //   自研 gate 同样受 native 缓冲数限制（capacity = buffers-1，3 buffers 时 k≥3 直接被
        //   small_chain 拒）→ β（自研 gate）也必须走这条。只有 96/96b（完全没有 flip queue）
        //   保持原样：preferred_outputs=0 → 不建 scope、maxlat=1。
        base.preferred_outputs = h.flip_queue ? static_cast<uint32_t>(k_max_chain) : 0u;
        std::printf("[host] fg init: depth_inverted=%d max_interp=USE_MAX\n", (int)base.depth_inverted);
        // ★ P29：移交并 init。若链带 FRAME_LATENCY_WAITABLE_OBJECT 被 XeFG 拒（极少见：
        //   tearing 曾 -17，但 waitable 是良性 flag），自动去掉该 flag 重建链、重试一次；
        //   backend init 失败会 shutdown 并重新 LoadLibrary，故 re-init 干净。
        bool fg_inited = false;
        bool tried_waitable = (scd.Flags & DXGI_SWAP_CHAIN_FLAG_FRAME_LATENCY_WAITABLE_OBJECT) != 0;
        for (int attempt = 0; attempt < 2 && !fg_inited; ++attempt) {
            if (attempt == 1) {
                // 去掉 waitable flag 重试（延用 latency=1 仍有 meter，只是没有显式 waitable 门控）
                std::printf("[host] fg: retry WITHOUT waitable flag\n");
                scd.Flags &= ~DXGI_SWAP_CHAIN_FLAG_FRAME_LATENCY_WAITABLE_OBJECT;
                if (desc_chain) {
                    // desc 路线：链还没建，改 desc 再 init 一次即可（backend 失败已 shutdown）
                } else {
                    h.swap.Reset();
                    h.swap3.Reset();
                    if (FAILED(factory->CreateSwapChainForHwnd(h.queue.Get(), h.win, &scd,
                                                               nullptr, nullptr, &h.swap))) {
                        std::printf("[host] fg: recreate chain (no waitable) failed\n");
                        break;
                    }
                }
            }
            mgpu::fg::XessFgInitDesc fd = base;
            if (desc_chain) {
                // ★ 路线 A：XeFG 按 desc 自建 native 链。pApplicationSwapChain 必须 NULL。
                fd.application_swapchain = nullptr;
                fd.hwnd            = h.win;
                fd.factory         = factory.Get();
                fd.swapchain_desc  = &scd;
                fd.fullscreen_desc = nullptr;   // 与 handover 路线一致：无全屏 desc
                h.real_swap        = nullptr;   // 链不在我们手里（flip meter 探测回落到 proxy）
                std::printf("[host] fg: desc route — XeFG builds native chain (bufs=%u, attempt %d)\n",
                            scd.BufferCount, attempt);
            } else {
                fd.swapchain_desc = nullptr;    // ← 走 InitFromSwapChain（移交），不是 desc
                ComPtr<IDXGISwapChain4> sc4;
                h.swap3.Reset();                // 交出去之前别留第二份引用（v3 只有一份）
                h.real_swap = h.swap.Get();     // 裸指针记真实链(不加引用,不破坏 XeFG 独占)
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
        // ★ 路线 A / M1：native 链的**实际** buffers 才是容量事实来源 —— XeFG 可能改数量，
        //   也可能因为库/驱动策略忽略我们的 desc。RTV 堆、flip queue capacity、抖动缓冲时钟
        //   全都以它为准（M2 的 `flip_queue_config` 容量就直接来自这里）。
        {
            DXGI_SWAP_CHAIN_DESC1 pd{};
            if (h.swap != nullptr && SUCCEEDED(h.swap->GetDesc1(&pd)) && pd.BufferCount >= 2u) {
                if (pd.BufferCount != h.bufs) {
                    std::printf("[host] chain bufs: requested=%u -> proxy=%u\n",
                                h.bufs, pd.BufferCount);
                }
                h.bufs = pd.BufferCount;
                std::printf("[host] chain %s bufs=%u (capacity=%u)\n",
                            desc_chain ? "desc" : "handover", h.bufs, h.bufs - 1u);
            } else {
                std::printf("[host] chain desc: GetDesc1(proxy) failed, keep bufs=%u\n", h.bufs);
            }
            std::fflush(stdout);
        }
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
        // ---- 路线 A / M2：pacing 归属（env 已在 fg.init() 之前解析，见上）------------
        //   MGPU_FLIP_QUEUE=1        → **上游** sdk_pacing：Install(native Present/Pace) +
        //                              Register(owner=我们的 handle) + SetFlipQueue(true)
        //   MGPU_XEFG_PACING=self    → 强制自研 thunk 补丁（回退，= M1 前的 96c）
        //   MGPU_XEFG_PACING=observe|takeover|1|2 → 自研路径（96/96b 的历史语义不变）
        //   两个都不设                → 不接管（只走 XeFG 自己的 pacing）
        // 速率分工不变：k 由三态 FSM、输入速率由 producer limiter；上游只摊批内。
        // 注意：h.pacing_mode / h.flip_queue / pacing_self 都已在上面的 hoist 段设好，
        //       这里**不要**再解析一遍（否则会覆盖 init 前用的值）。
        const bool want_upstream = h.flip_queue && !pacing_self;
        if (want_upstream && want_game) {
            const bool diag = mgpu::env_flag_value(std::getenv("MGPU_PACING_DIAG"), false);
            h.upstream_pacing = h.fg.enable_pacing_upstream(/*flip_queue=*/true, diag);
            if (h.upstream_pacing) {
                std::printf("[host] upstream pacing: live (flip queue on, gen=%llu, buffers=%u)\n",
                            static_cast<unsigned long long>(h.fg.pacing_generation()), h.bufs);
                // 路线 A / M4：cap 用实测刷新还是名义值（默认只观测，不改变行为）。
                h.cap_from_vsync = mgpu::env_flag_value(std::getenv("MGPU_CAP_FROM_VSYNC"), false);
                std::printf("[host] cap source: %s (nominal=%.1fHz)\n",
                            h.cap_from_vsync ? "measured vsync (opt-in)" : "nominal",
                            vcfg.c_max_hz);
            } else {
                std::printf("[host] upstream pacing: FAILED (%s) -> self fallback\n",
                            h.fg.upstream_pacing_error());
                if (h.pacing_mode == 0) { h.pacing_mode = 2; }   // 退回自研 takeover
            }
            std::fflush(stdout);
        }
        if (h.pacing_mode > 0 && want_game && !h.upstream_pacing) {
            // flip queue（自研回退版）：需要 takeover（present hook 生效才谈得上挂闸门）。
            if (h.flip_queue) {
                h.pacing_mode = 2;
                std::printf("[host] flip queue: requested on self path (takeover forced)\n");
            }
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
            //   buf 模式也走这里（帧级 meter 是入口），只是每帧的 release 改由抖动缓冲时钟给。
            const char* grid_env = std::getenv("MGPU_METER_GRID");
            const bool want_buf = (grid_env != nullptr) && (grid_env[0] == 'b' || grid_env[0] == 'B');
            const bool frame_meter = mgpu::env_flag_value(std::getenv("MGPU_FRAME_METER"), false) || want_buf;
            h.frame_meter = frame_meter;
            h.fg.pacing_set_frame_meter(frame_meter);
            h.buf_clock = want_buf;
            if (want_buf) {
                // 抖动缓冲时钟：buffered=0（默认，flip queue 形态）/ MGPU_BUF_BUFFERED=1（允许缓冲）
                const bool buffered = mgpu::env_flag_value(std::getenv("MGPU_BUF_BUFFERED"), false);
                const uint32_t nb = (h.bufs > 1u) ? h.bufs : 3u;
                h.fg.pacing_set_buffer_clock(true, nb, buffered);
                std::printf("[host] buf clock: on (buffers=%u buffered=%d, MGPU_METER_GRID=buf)\n",
                            nb, buffered ? 1 : 0);
            }
            std::printf("[host] P29 sched=%d ts=%d meter=%d frame_meter=%d buf_clock=%d\n",
                        (sched && !meter) ? 1 : 0, ts_fix ? 1 : 0, meter ? 1 : 0,
                        frame_meter ? 1 : 0, h.buf_clock ? 1 : 0);
            h.pacing_live = h.fg.enable_pacing(!want_takeover, 2u);
            if (h.pacing_live) {
                std::printf("[host] P29: pacing live mode=%u takeover=%d\n",
                            h.fg.pacing_mode(), want_takeover ? 1 : 0);
                if (h.flip_queue) {
                    // GPU 侧闸门：容量 = native 链 back buffers（8 才装得下 5X/6X 整批）。
                    h.fg.pacing_set_flip_queue(true, h.bufs);
                    std::printf("[host] flip queue: enabled (buffers=%u, maxlat=%s)\n",
                                h.bufs, (h.bufs > 1u) ? "buffers-1" : "1");
                }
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
                    // ★ 块 34（docs/rewrite/34_FSR_LANE_REGULATOR.md）：FSR 专线。
                    //   H 固定（= sess_cap_hz / cap_max_hz）→ cap = H/k 派生 → k 在此搜索；
                    //   cap 绑定时 T 固定 = 1/H（断掉"输出速率↔输入速率"的 credit 反馈环）。
                    //   其它 lane 完全不受影响（只在 lane==1 且 MGPU_FSR_REGULATE=1 时置位）。
                    h.fsr_path = false;
                    // ★ 自动档**没有** MV/Depth 采集（acquire_next 只在固定档分支里），
                    //   所以 FSR 专线只挂固定档（MGPU_HOST_FG_K=n）；自动档这里保持旧 plan_k_step。
                    if (h.fsr_auto_ok &&
                        mgpu::env_flag_value(std::getenv("MGPU_FSR_REGULATE"), true) &&
                        mgpu::fg::xefg_pacing::flip_meter_lane() == 1) {
                        h.fsr_path = true;
                        if (!h.fsr_configured) {
                            mgpu::runtime::FsrGearConfig gc{};
                            gc.hz = (h.sess_cap_hz >= 20u)
                                        ? static_cast<double>(h.sess_cap_hz) : 116.0;
                            uint32_t kx = 4u;   // 默认 unlock 到 4x（MGPU_MFG_INTERP=3）
                            if (const char* e = std::getenv("MGPU_MFG_INTERP")) {
                                const int v = std::atoi(e);
                                if (v >= 2 && v <= 5) { kx = static_cast<uint32_t>(v) + 1u; }
                            }
                            if (const char* e = std::getenv("MGPU_FSR_KMAX")) {
                                const int v = std::atoi(e);
                                if (v >= 2 && v <= 6) { kx = static_cast<uint32_t>(v); }
                            }
                            if (const char* e = std::getenv("MGPU_FSR_DWELL_MS")) {
                                const int v = std::atoi(e);
                                if (v >= 200 && v <= 60000) {
                                    gc.dwell_ns = static_cast<int64_t>(v) * 1000000LL;
                                }
                            }
                            if (const char* e = std::getenv("MGPU_FSR_SETTLE_MS")) {
                                const int v = std::atoi(e);
                                if (v >= 0 && v <= 5000) {
                                    gc.settle_ns = static_cast<int64_t>(v) * 1000000LL;
                                }
                            }
                            gc.k_max = kx;
                            h.fsr_gear.SetConfig(gc);
                            h.fsr_gear.Reset();
                            h.fsr_configured = true;
                            std::printf("[host] fsr lane: H=%.0f Hz k_max=%u dwell=%.0fms "
                                        "settle=%.0fms\n", gc.hz, gc.k_max,
                                        static_cast<double>(gc.dwell_ns) / 1e6,
                                        static_cast<double>(gc.settle_ns) / 1e6);
                            std::fflush(stdout);
                        }
                        // 本窗输入：优先生产者时钟（h.iv_in）；自动档没喂时回落到宿主环（iv）。
                        //   ★ 真机教训（96e 首跑）：只有固定档分支才 push h.iv_in ⇒ auto 档里它恒为 0，
                        //     COMMISSION 永远等不到样本（mode=0 / in=0.0 / k 不生效）。
                        const double ivm_prod = h.iv_in.median();
                        const double ivm = (ivm_prod > 0.5) ? ivm_prod : iv.median();
                        const auto pm = h.fg.pacing_meter();
                        mgpu::runtime::FsrGear::Input gi;
                        gi.now_ns   = static_cast<int64_t>(qpc_us()) * 1000;
                        gi.in_hz    = (ivm > 0.5) ? (1000.0 / ivm) : 0.0;
                        gi.outputs  = pm.outputs;
                        gi.batches  = static_cast<uint32_t>(pm.batches);
                        // ★ 与 FSM 解耦：gear 只在"游戏侧 FG 确实在跑"时才调节。
                        //   不用 co.state==Run 当条件 —— 那条要等 MEASURE 的 work_p50 稳定，
                        //   而 FSR 专线的 COMMISSION 不需要它（实测会永远等不到、k 不生效）。
                        const bool want1x_now = (h.sync != nullptr &&
                                                 h.sync->fg_valid == mgpu::kDfFgFlagValid &&
                                                 h.sync->fg_enabled == 0u);
                        gi.want_run = !want1x_now;
                        const auto go = h.fsr_gear.Step(gi);
                        // ★ 只有"真的在调节"（非 COMMISSION）才把 k 发给生产者。
                        //   否则会拿一个 FG 还没生效的 k 去限输入 —— 真机：k=4 已发给 producer、
                        //   但 enabled=0 ⇒ 输入被钉 29、1X 跑 29fps（rpp 2.45）。
                        const bool reg = gi.want_run &&
                                         (go.mode != mgpu::runtime::FsrGear::Mode::Commission);
                        const double tnl = now_ms();
                        if (reg) {
                            kk = go.k;
                            if (go.reset) {
                                h.fg_k = static_cast<int>(go.k);
                                (void)h.fg.set_interp(go.k > 1u ? (go.k - 1u) : 0u);
                                (void)h.fg.set_enabled(go.k > 1u);
                                if (h.sync != nullptr) { h.sync->df_lim_k = go.k; }
                                const int64_t Tns = static_cast<int64_t>(
                                    std::llround(1e9 / h.fsr_gear.hz()));
                                h.fg.pacing_set_fixed_interval_ns(go.fixed_t ? Tns : 0);
                                h.fg.pacing_reanchor();
                            }
                            h.fg_target_k = static_cast<int>(go.k);
                            // 唯一速率设定点：set_fixed(k) + cap_max_hz=H（会话常量）
                            h.ctl.set_fixed(go.k);
                        } else {
                            // COMMISSION / 非 RUN：生产者自由（k=1），不要用未生效的 k 去限输入
                            if (h.sync != nullptr) { h.sync->df_lim_k = 1u; }
                            h.ctl.set_pace_free();
                        }
                        if (h.pace_pub && h.sync != nullptr) { h.ctl.publish(*h.sync); }
                        if (h.credit_on && h.sync != nullptr) {
                            h.sync->df_credit_flags = mgpu::kDfCreditPresented;
                        }
                        if (go.reset || tnl - h.fsr_log_ms >= 1000.0) {
                            h.fsr_log_ms = tnl;
                            std::printf("[host] fsr: mode=%u act=%u k=%u cap=%.1f in=%.1f "
                                        "pin=%d out=%.0f T=%s bo=%ux%s\n",
                                        static_cast<unsigned>(go.mode),
                                        static_cast<unsigned>(go.action),
                                        go.k, go.cap_hz, gi.in_hz, go.pinned ? 1 : 0,
                                        gi.in_hz * static_cast<double>(go.k),
                                        go.fixed_t ? "fixed" : "auto", go.backoff_x,
                                        reg ? "" : " (free)");
                            std::fflush(stdout);
                        }
                    }

                    // 33：参数化升 k —— 先把输入预限到 cap/next_k（df_lim_k），输入到位后再升 FG 的 k。
                    //   ★ FSR 专线（块 34）由 k_gear_sw 接管时不跑这条，避免两个控制器打架。
                    if (!h.fsr_path)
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
                    // ★ 块 34（docs/rewrite/34_FSR_LANE_REGULATOR.md）：FSR 专线在本分支生效
                    //   （固定档才有 MV/Depth acquire + present）。
                    //   H 固定（cap_max_hz）→ cap = H/k 派生 → k 由 gear 做窗口级搜索；
                    //   cap 绑定时 T 固定 = 1/H，断掉"输出速率↔输入速率"的 credit 反馈环。
                    {
                        static const bool s_fsr_reg = mgpu::env_flag_value(
                            std::getenv("MGPU_FSR_REGULATE"), true);
                        if (s_fsr_reg && mgpu::fg::xefg_pacing::flip_meter_lane() == 1) {
                            // 收获率的分母 = 面板上限（不是 cap=116）
                            const double panel_hz = (vcfg.c_max_hz > 1.0) ? vcfg.c_max_hz : 120.0;
                            if (!h.fsr_configured) {
                                mgpu::runtime::FsrGearConfig gc{};
                                gc.hz = (h.sess_cap_hz >= 20u)
                                            ? static_cast<double>(h.sess_cap_hz) : 116.0;
                                // ★ 收获率下限：默认 85% 面板（MGPU_FSR_FLOOR_PCT 可调）。
                                //   k 取"能满足下限的最小值" ⇒ 优先低 k / 高原生帧；
                                //   cap = hz/k 只负责防超供，不再要求把面板填满。
                                double fp = 0.85;
                                if (const char* e = std::getenv("MGPU_FSR_FLOOR_PCT")) {
                                    const double v = std::atof(e);
                                    if (v >= 50.0 && v <= 100.0) { fp = v / 100.0; }
                                }
                                gc.floor_hz = panel_hz * fp;
                                uint32_t kx = 4u;
                                if (const char* e = std::getenv("MGPU_MFG_INTERP")) {
                                    const int v = std::atoi(e);
                                    if (v >= 2 && v <= 5) { kx = static_cast<uint32_t>(v) + 1u; }
                                }
                                if (const char* e = std::getenv("MGPU_FSR_KMAX")) {
                                    const int v = std::atoi(e);
                                    if (v >= 2 && v <= 6) { kx = static_cast<uint32_t>(v); }
                                }
                                // ★ KMIN=N 锁死档位（=N 时完全不换档）：本场景 k=3 恰好卡在
                                //   in=38.7 的边界，下探后场景一抖就掉到 86~105Hz；锁 4 可消除。
                                uint32_t kn = 2u;
                                if (const char* e = std::getenv("MGPU_FSR_KMIN")) {
                                    const int v = std::atoi(e);
                                    if (v >= 2 && v <= 6) { kn = static_cast<uint32_t>(v); }
                                }
                                if (const char* e = std::getenv("MGPU_FSR_DWELL_MS")) {
                                    const int v = std::atoi(e);
                                    if (v >= 200 && v <= 60000) {
                                        gc.dwell_ns = static_cast<int64_t>(v) * 1000000LL;
                                    }
                                }
                                if (const char* e = std::getenv("MGPU_FSR_SETTLE_MS")) {
                                    const int v = std::atoi(e);
                                    if (v >= 0 && v <= 5000) {
                                        gc.settle_ns = static_cast<int64_t>(v) * 1000000LL;
                                    }
                                }
                                gc.k_max = kx;
                                gc.k_min = (kn <= kx) ? kn : kx;
                                h.fsr_gear.SetConfig(gc);
                                h.fsr_gear.Reset();
                                h.fsr_configured = true;
                                std::printf("[host] fsr lane: H=%.0f Hz floor=%.0f (%.0f%% panel) "
                                            "k_max=%u dwell=%.0fms settle=%.0fms\n",
                                            gc.hz, h.fsr_gear.config().floor_hz,
                                            (panel_hz > 1.0)
                                                ? (100.0 * h.fsr_gear.config().floor_hz / panel_hz)
                                                : 0.0,
                                            gc.k_max,
                                            static_cast<double>(gc.dwell_ns) / 1e6,
                                            static_cast<double>(gc.settle_ns) / 1e6);
                                std::fflush(stdout);
                            }
                            const double ivp = h.iv_in.median();
                            const double ivm = (ivp > 0.5) ? ivp : iv.median();
                            const auto pm = h.fg.pacing_meter();
                            mgpu::runtime::FsrGear::Input gi;
                            gi.now_ns   = static_cast<int64_t>(qpc_us()) * 1000;
                            gi.in_hz    = (ivm > 0.5) ? (1000.0 / ivm) : 0.0;
                            gi.outputs  = pm.outputs;
                            gi.batches  = static_cast<uint32_t>(pm.batches);
                            // ★ 下探策略输入（docs/rewrite/35 §1.3）：输入抖动 + 累计网格前移
                            gi.in_var   = h.iv_in.spread();
                            gi.slips    = pm.ready_timeouts;   // cpu_pace 下 = cpuSlips
                            gi.want_run = !want1x;
                            const auto go = h.fsr_gear.Step(gi);
                            const bool reg = (!want1x) &&
                                (go.mode != mgpu::runtime::FsrGear::Mode::Commission);
                            const double tnl = now_ms();
                            if (reg) {
                                if (go.reset) {
                                    h.fg_k = static_cast<int>(go.k);
                                    (void)h.fg.set_interp(go.k > 1u ? (go.k - 1u) : 0u);
                                    (void)h.fg.set_enabled(go.k > 1u);
                                    if (h.sync != nullptr) { h.sync->df_lim_k = go.k; }
                                    const int64_t Tns = static_cast<int64_t>(
                                        std::llround(1e9 / h.fsr_gear.hz()));
                                    h.fg.pacing_set_fixed_interval_ns(go.fixed_t ? Tns : 0);
                                    h.fg.pacing_reanchor();
                                    h.fg1x = false;
                                }
                                h.fg_target_k = static_cast<int>(go.k);
                            }
                            if (go.reset || tnl - h.fsr_log_ms >= 1000.0) {
                                h.fsr_log_ms = tnl;
                                std::printf("[host] fsr: mode=%u act=%u k=%u cap=%.1f in=%.1f "
                                            "pin=%d out=%.0f harv=%.0f%% T=%s bo=%ux%s\n",
                                            static_cast<unsigned>(go.mode),
                                            static_cast<unsigned>(go.action),
                                            go.k, go.cap_hz, gi.in_hz, go.pinned ? 1 : 0,
                                            gi.in_hz * static_cast<double>(go.k),
                                            (panel_hz > 1.0)
                                                ? (100.0 * gi.in_hz * static_cast<double>(go.k) / panel_hz)
                                                : 0.0,
                                            go.fixed_t ? "fixed" : "auto", go.backoff_x,
                                            reg ? "" : " (free)");
                                std::fflush(stdout);
                            }
                        }
                    }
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
                    uint64_t per = (vcfg.c_max_hz > 0.0 && fq.QuadPart > 0)
                        ? static_cast<uint64_t>(fq.QuadPart / static_cast<uint64_t>(vcfg.c_max_hz)) : 0ull;
                    // ★ cap AIMD（MGPU_CAP_AIMD=1）：小步探针跟踪场景能力（见 §16）。
                    //   只在弱反压 lane + 固定档位下生效；默认关，不影响已验证配置。
                    static mgpu::runtime::CapAimd s_capAimd{};
                    static bool s_capAimdInit = false;
                    static double s_capLastHz = 0.0;
                    static const bool s_capAimdOn =
                        mgpu::env_flag_value(std::getenv("MGPU_CAP_AIMD"), false);
                    const int fm_lane2 = mgpu::fg::xefg_pacing::flip_meter_lane();
                    const bool weak_lane2 = (fm_lane2 == 2 || fm_lane2 == 3 || fm_lane2 == 4);
                    if (s_capAimdOn && weak_lane2 && !h.k_auto && h.fg_k >= 2 &&
                        vcfg.c_max_hz > 1.0 && fq.QuadPart > 0) {
                        static const double s_capEta = [] {
                            const char* e = std::getenv("MGPU_CAP_ETA");
                            const double v = (e != nullptr) ? std::atof(e) : 0.0;
                            return (v > 0.50 && v <= 1.0) ? v : 0.94;
                        }();
                        if (!s_capAimdInit) {
                            s_capAimd.SetCap(vcfg.c_max_hz * s_capEta / static_cast<double>(h.fg_k));
                            s_capAimdInit = true;
                            s_capLastHz = s_capAimd.Cap();
                        }
                        const int64_t nowNsA = static_cast<int64_t>(
                            static_cast<double>(qp.QuadPart) * 1e9 / static_cast<double>(fq.QuadPart));
                        const double iv_ms_now = h.iv_in.median();
                        const double in_hz_now = (iv_ms_now > 0.5) ? (1000.0 / iv_ms_now) : 0.0;
                        const auto ao = s_capAimd.OnWindow(nowNsA, in_hz_now);
                        if (ao.shrank || ao.grew ||
                            (ao.cap_hz != s_capLastHz && !ao.probing)) {
                            std::printf("[host] cap aimd: %.1f Hz%s%s (in=%.1f L=%.1f U=%.1f pin=%d)\n",
                                        ao.cap_hz, ao.probing ? " [probe]" : "",
                                        ao.shrank ? " backoff" : (ao.grew ? " grow" : ""),
                                        in_hz_now, ao.lo_hz, ao.hi_hz, ao.pinned ? 1 : 0);
                            std::fflush(stdout);
                        }
                        s_capLastHz = ao.cap_hz;
                        // ★ A：k 选档。`pinned=false` 连续 3 窗 ⇒ cap 根本没绑定 = 能力不足 ⇒ 升档。
                        //   成对动作：cap 同步改成 C·η/k_new ⇒ **out 不变**；并重锚网格。
                        static int s_unpinnedRun = 0;
                        static double s_gearMs = 0.0;
                        if (!ao.pinned) ++s_unpinnedRun; else s_unpinnedRun = 0;
                        if (s_unpinnedRun >= 3 && h.fg_k < 4 &&
                            now_ms() - s_gearMs > 2000.0 && in_hz_now > 10.0) {
                            ++h.fg_k;
                            s_gearMs = now_ms();
                            s_unpinnedRun = 0;
                            (void)h.fg.set_interp(h.fg_k > 1 ? static_cast<uint32_t>(h.fg_k - 1) : 0u);
                            (void)h.fg.set_enabled(h.fg_k > 1);
                            s_capAimd.SetCap(vcfg.c_max_hz * s_capEta / static_cast<double>(h.fg_k));
                            mgpu::fg::xefg_pacing::flip_meter_reanchor();
                            std::printf("[host] k gear: %d (under-supply: cap not binding) -> cap %.1f Hz\n",
                                        h.fg_k, s_capAimd.Cap());
                            std::fflush(stdout);
                        }
                        const double capNow = s_capAimd.Cap();
                        if (capNow > 1.0) {
                            per = static_cast<uint64_t>(static_cast<double>(fq.QuadPart) /
                                                        (capNow * static_cast<double>(h.fg_k)));
                        }
                    }
                    h.ctl.set_clock(per, static_cast<uint64_t>(qp.QuadPart));
                    // ★ S4（2026-12-08）：**条件限帧**。
                    //   弱反压 lane（os / legacy / driver）要的是"输入自由"，仅在**物理上呈现不了**时
                    //   （k·in > VRR_max）才把上限发布下去；其余时间发布 `k=1`（= 生产者自由）。
                    //   强反压 lane（fsr3）保持原样（它自己会用栅栏把游戏拉慢）。
                    static const bool pace_forced = std::getenv("MGPU_HOST_PACE") != nullptr;
                    const int fm_lane = mgpu::fg::xefg_pacing::flip_meter_lane();
                    const bool weak_lane = (fm_lane == 2 || fm_lane == 3 || fm_lane == 4);
                    bool over = false;
                    if (weak_lane && !pace_forced) {
                        const double dv_ms = h.iv_in.median();
                        const double cap_hz = (vcfg.c_max_hz > 1.0) ? vcfg.c_max_hz : 120.0;
                        const uint32_t kk2 = (h.fg_k > 0) ? static_cast<uint32_t>(h.fg_k) : 1u;
                        // 滞回 + 最短驻留：进入 ON 需 >97%，退出需 <93% 且已保持 ≥1s
                        //   （真机实测：无滞回时 in 骑在阈值上 ⇒ cap 每 50ms 抖一次，反而顶住 present）
                        static bool s_capOn = false;
                        static double s_capSince = 0.0;
                        const double tn2 = now_ms();
                        const double demand = (dv_ms > 0.5) ? double(kk2) * 1000.0 / dv_ms : 0.0;
                        if (demand > 1.0) {
                            if (!s_capOn && demand > cap_hz * 0.97) {
                                s_capOn = true; s_capSince = tn2;
                            } else if (s_capOn && demand < cap_hz * 0.93 &&
                                       tn2 - s_capSince > 1000.0) {
                                s_capOn = false; s_capSince = tn2;
                            }
                        }
                        over = s_capOn;
                        if (h.pace_pub && h.sync != nullptr) {
                            static bool over_logged = false;
                            if (over != over_logged) {
                                over_logged = over;
                                std::printf("[host] pace cap: %s (in=%.1f x k=%u = %.0f vs %.0f Hz)\n",
                                            over ? "ON (over-supply)" : "OFF (input free)",
                                            dv_ms > 0.5 ? 1000.0 / dv_ms : 0.0, kk2,
                                            dv_ms > 0.5 ? double(kk2) * 1000.0 / dv_ms : 0.0, cap_hz);
                                std::fflush(stdout);
                            }
                        }
                        if (over) h.ctl.set_fixed(cfgk); else h.ctl.set_pace_free();
                    } else {
                        h.ctl.set_fixed(cfgk);
                    }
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
                            { const double ti = now_ms(); Sleep(1);
                              h.loop_sum_idle += (now_ms() - ti); ++h.loop_idle_n; }
                            continue;    // 阈值前短暂空转（约 60ms）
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
                const double tdrain = now_ms();
                const bool got_col = drain_game(h);
                h.loop_sum_drain += (now_ms() - tdrain);
                if (!got_col) { ++h.n_drain_fail; }
                if (got_col) { have_content = true; }
                if (!have_content) {
                    ++h.idle_ticks;
                    if (!h.mv_on && h.cap_frames == 0ull && (h.idle_ticks % 3000ull) == 1ull) {
                        std::printf("[host] no frames from WGC yet - if the game is exclusive"
                                    " fullscreen, switch it to borderless/windowed\n");
                    }
                    { const double ti = now_ms(); Sleep(1);
                      h.loop_sum_idle += (now_ms() - ti); ++h.loop_idle_n; }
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

            // ★ 路线 A / S2：**双缓冲命令槽** —— 只等"两批之前"那次提交。
            //   原来单 allocator 必须等"上一批 GPU 跑完"才能 Reset（S0 实测 other≈23~27ms，
            //   与 present 串行 → 51ms/批）。双槽后这一等通常已经是完成态。
            //   交换 ComPtr 之后，下面所有 h.alloc / h.list 的使用自动落到新槽位。
            if (h.prep_ahead && h.alloc2 != nullptr && h.list2 != nullptr) {
                h.alloc_slot ^= 1u;
                h.alloc.Swap(h.alloc2);
                h.list.Swap(h.list2);
                const uint64_t need = h.fval_slot[h.alloc_slot];
                if (need != 0ull && h.ev != nullptr && h.fence->GetCompletedValue() < need) {
                    const double ta = now_ms();
                    h.fence->SetEventOnCompletion(need, h.ev);
                    (void)WaitForSingleObject(h.ev, 100);
                    h.loop_sum_alloc += (now_ms() - ta);
                }
            } else if (h.fval > 0ull && h.ev != nullptr && h.fence->GetCompletedValue() < h.fval) {
                // 单槽回退（MGPU_PREP_AHEAD=0）：保持旧行为
                h.fence->SetEventOnCompletion(h.fval, h.ev);
                (void)WaitForSingleObject(h.ev, 100);
            }
            // ★ 路线 A / M3：把**上一真帧**的低延迟 sleep 放到这里（producer 等待点之后、
            //   提交之前）。上游把"真帧 Present 里那部分每次都会有的 hold"搬到游戏读取输入
            //   之前的 sleep 点，这样面板上的呈现时刻不变、而输入延迟变小。
            //   proven=false：这是宿主自有的回退点（不是游戏自己的 XeLL/Reflex sleep），
            //   上游明确支持；没有上游接管时这次调用是空操作。
            if (h.upstream_pacing) { mgpu::fg::mfg_pacing_host::sleep_before_input(h.latency_proven); }
            // 路线 A / S0：关键路径分段计时（本迭代的 prep CPU 提交 / 提交+tag / Present）
            const double t_prep0 = now_ms();
            double t_prep1 = t_prep0;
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
                t_prep1 = now_ms();   // S0：prep 的 CPU 提交到此结束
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
            // S2：记下这个槽位最近一次的 fence 值（下一轮换到该槽时只等它）
            h.fval_slot[h.alloc_slot] = h.fval;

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

            // DPL-Pacer / 帧级 meter / buf / flip queue：每输入批喂显示卡真实翻转相位 + 交付时刻。
            if (h.pacing_live && (h.pacing_meter || h.frame_meter || h.flip_queue) && h.swap != nullptr) {
                DXGI_FRAME_STATISTICS fs{};
                const double tstat = now_ms();
                const HRESULT gs_hr0 = h.swap->GetFrameStatistics(&fs);
                h.loop_sum_stats += (now_ms() - tstat);
                if (SUCCEEDED(gs_hr0) && fs.SyncQPCTime.QuadPart != 0) {
                    LARGE_INTEGER fq{};
                    QueryPerformanceFrequency(&fq);
                    const int64_t qpcNs = (fq.QuadPart > 0)
                        ? static_cast<int64_t>(static_cast<double>(fs.SyncQPCTime.QuadPart) * 1e9 /
                                               static_cast<double>(fq.QuadPart)) : 0;
                    // ★ 屏上节奏分布（2026-12-08）：vper 只是**平均**，会掩盖 burst ——
                    //   "3 帧挤在 116Hz、然后一个 25ms 长空档" 的平均值仍然是 8.6ms，但人眼
                    //   看到的是每批一次顿挫 + VRR 变频闪烁。这里按**真实刷新间隔**做分布统计：
                    //   p50 = 常态刷新间隔，max/p50 = 1.0~1.2 说明连续；≥2 说明有整帧空档。
                    {
                        static int64_t vhLastQpc = 0;
                        static uint32_t vhLastRefresh = 0;
                        static uint32_t vhRing[256]{};
                        static uint32_t vhN = 0, vhI = 0;
                        const uint32_t rc = fs.SyncRefreshCount;
                        if (vhLastQpc > 0 && rc > vhLastRefresh) {
                            const int64_t per = (qpcNs - vhLastQpc) / int64_t(rc - vhLastRefresh);
                            if (per > 100000 && per < 1000000000) {
                                vhRing[vhI % 256u] = static_cast<uint32_t>(per / 1000);
                                vhI = (vhI + 1u) % 256u;
                                if (vhN < 256u) { ++vhN; }
                                if (vhN >= 256u && (vhI % 256u) == 0u) {
                                    uint32_t tmp[256];
                                    for (uint32_t i = 0; i < vhN; ++i) { tmp[i] = vhRing[i]; }
                                    for (uint32_t i = 1; i < vhN; ++i) {   // 插入排序(256)
                                        const uint32_t v = tmp[i]; uint32_t j = i;
                                        while (j > 0u && tmp[j - 1u] > v) { tmp[j] = tmp[j - 1u]; --j; }
                                        tmp[j] = v;
                                    }
                                    const uint32_t p10 = tmp[vhN / 10u];
                                    const uint32_t p50 = tmp[vhN / 2u];
                                    const uint32_t p90 = tmp[(vhN * 9u) / 10u];
                                    const uint32_t mx  = tmp[vhN - 1u];
                                    std::printf("[host] vhist p10=%uus p50=%uus p90=%uus max=%uus "
                                                "spread=%.2f (n=%u)\n",
                                                p10, p50, p90, mx,
                                                p50 ? double(mx) / double(p50) : 0.0, vhN);
                                    std::fflush(stdout);
                                }
                            }
                        }
                        vhLastQpc = qpcNs;
                        vhLastRefresh = rc;
                    }
                    // §5.1：meter 网格周期 = **真实批间隔 / k**（短 EMA 直通），而非 1Hz 更新的
                    //   period_p50 中位。波动负载下中位滞后/偏快 → 拍频 → 隔几帧漏拍(2×vblank)+dup
                    //   的"稳态仍卡"；用真实间隔即可消除，稳态下真实≈中位、平滑保留。
                    //   开关 MGPU_METER_GRID: trend(低频趋势+相位累加) | inst(纯真实直通) | out(period_p50) | max(名义) | buf(抖动缓冲时钟)
                    static const char meter_grid_mode = [] {
                        const char* e = std::getenv("MGPU_METER_GRID");
                        if (e == nullptr) { return 't'; }          // 默认 trend
                        if (e[0] == 'm' || e[0] == 'M') { return 'm'; }
                        if (e[0] == 'o' || e[0] == 'O') { return 'o'; }
                        if (e[0] == 'i' || e[0] == 'I') { return 'i'; }
                        if (e[0] == 'b' || e[0] == 'B') { return 'b'; }   // 抖动缓冲时钟（网格周期不再使用）
                        return 't';
                    }();
                    const double cap_hz_sel  = (h.sess_cap_hz >= 20u) ? static_cast<double>(h.sess_cap_hz)
                                             : (vcfg.c_max_hz > 20.0 ? vcfg.c_max_hz : 120.0);
                    const double rmin_hz_sel = (vcfg.c_min_hz > 20.0 ? vcfg.c_min_hz : 48.0);
                    const uint32_t k_sel = static_cast<uint32_t>(h.fg_k < 1 ? 1 : h.fg_k);
                    // ★ buf/flip queue 模式：每输入批喂"交付时刻 + k"（批首要消费它）。
                    //   k<2（1X/菜单/欠供直通）也要喂：时钟/outputs=1 时直接放行，不会按旧 k 压帧。
                    // ★ 块 34：喂样条件不再只跟 buf_clock/flip_queue —— 任何 flip meter lane
                    //   都需要"每输入批一次"的到达时刻（sw 线的率估计、os 线的网格都靠它）。
                    if (h.buf_clock || h.flip_queue ||
                        mgpu::fg::xefg_pacing::flip_meter_lane() != 0) {
                        h.fg.pacing_set_buffer_batch(static_cast<int64_t>(std::llround(tnow * 1e6)), k_sel);
                    }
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
            // 路线 A / S0：本迭代的关键路径分解（period 用两次 Present 入口之差，等价循环周期）
            h.loop_sum_prep   += (t_prep1 - t_prep0);
            h.loop_sum_submit += (p0 - t_prep1);
            if (h.loop_prev_p0 > 0.0) { h.loop_sum_period += (p0 - h.loop_prev_p0); }
            h.loop_prev_p0 = p0;
            if (trace_on) {
                std::printf("[trace] f=%llu present enter sync=%u flags=0x%X fg=%d\n",
                            static_cast<unsigned long long>(h.frame), present_sync(use),
                            present_flags(use, h.tearing_ok), h.fg_on ? 1 : 0);
            }
            if (h.fg_on) {
                // tag 已在 list 关闭前打完；这里只给 present_id 然后 Present 代理链。
                h.fg.set_present_id(fg_pid_this);
                // ★ 路线 A / M3：把**真帧**的 Present 包起来 —— 上游据此拿到
                //   "游戏线程在这个 Present 里等了多久"（wall - CPU）作为该批 flip queue
                //   的 hold 证据，也是低延迟 sleep 的基准。End 必须在 Present 返回后、
                //   下一个 sleep 点之前。
                void* up_handle = h.upstream_pacing ? h.fg.xefg_handle() : nullptr;
                if (up_handle != nullptr) { mgpu::fg::mfg_pacing_host::begin_game_present(up_handle); }
                hr = h.fg.present(present_sync(use)) ? S_OK : E_FAIL;
                if (up_handle != nullptr) { mgpu::fg::mfg_pacing_host::end_game_present(); }
            } else {
                hr = h.swap->Present(present_sync(use), present_flags(use, h.tearing_ok));
            }
            const double dt = now_ms() - p0;
            h.loop_sum_present += dt;
            ++h.loop_n;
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
                // ★ D4：实际交付率（acq×k）+ 是否有 GPU 侧门控 —— 判据整改的两个输入
                s.out_acq_hz = ((win_dt > 0.0)
                                    ? (static_cast<double>(acq_delta) * 1000.0 / win_dt) : 0.0)
                               * static_cast<double>(std::max(1, h.fg_k));
                s.gated      = h.upstream_pacing || (h.pacing_live && h.flip_queue);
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
                // ---- 路线 A / S0：关键路径分解（每秒窗口） ---------------------------
                //   period = 两次 Present 入口之差 ≈ 循环周期 = 1/pres
                //   prep   = prep 的 CPU 提交（含 prep 分配器自旋等待）
                //   submit = 提交后到 Present 之前（tag / 列表 / Wait 入队）
                //   present= fg.present() 的墙钟（**显示反压全部落在这里**）
                //   other  = period − prep − submit − present（取帧 / producer fence 等）
                if (h.loop_n > 0u) {
                    const double n = static_cast<double>(h.loop_n);
                    const double iter_ms = h.loop_sum_period / n;
                    const double prep = h.loop_sum_prep / n;
                    const double submit = h.loop_sum_submit / n;
                    const double pr = h.loop_sum_present / n;
                    const double other = iter_ms - prep - submit - pr;
                    const double idle = h.loop_sum_idle / n;      // 等下一帧的空转（Sleep(1) 轮询）
                    const double work = (other > idle) ? (other - idle) : 0.0;   // 真活
                    const double aw = h.loop_sum_alloc / n;       // allocator 复用等待（等 GPU 两批前）
                    const double gs = h.loop_sum_stats / n;       // GetFrameStatistics
                    const double dr = h.loop_sum_drain / n;       // WGC drain_game
                    const double acq_hz = (win_dt > 0.0)
                        ? (static_cast<double>(acq_delta) * 1000.0 / win_dt) : 0.0;
                    const double kk = static_cast<double>((h.fg_k > 0) ? h.fg_k : 1);
                    std::printf("[host] loop: n=%u period=%.2fms prep=%.2f submit=%.2f "
                                "present=%.2f other=%.2f(idle=%.2f work=%.2f aw=%.2f gs=%.2f dr=%.2f)"
                                " (sum=%.2f) -> %.1f/s | k=%.0f out_in=%.1f out_acq=%.1f\n",
                                h.loop_n, iter_ms, prep, submit, pr, other, idle, work, aw, gs, dr,
                                prep + submit + pr + other,
                                (iter_ms > 0.0) ? (1000.0 / iter_ms) : 0.0,
                                kk, in_hz * kk, acq_hz * kk);
                    std::fflush(stdout);
                }
                h.loop_sum_period = h.loop_sum_prep = h.loop_sum_submit = h.loop_sum_present = 0.0;
                h.loop_sum_idle = 0.0; h.loop_idle_n = 0u;
                h.loop_sum_alloc = h.loop_sum_stats = h.loop_sum_drain = 0.0;
                h.loop_n = 0u;
                // ---- 路线 A / S3：k 预算守卫（防 over-supply）-------------------------
                //   `in × k > refresh` 时，闸门只能靠"长等待"周转 → present 暴涨、
                //   输入被 credit 顶下去（真机 26s 实测：k=4@37fps → present 22ms、acq 28<38）。
                //   固定档（MGPU_HOST_FG_K=n）直接降一档；auto 档只报，不夺 FSM 的权。
                //   `MGPU_K_BUDGET=0` 关掉。
                // ★ 2026-12-08 修订：过供守卫改成 **lane 感知 + 可回升（滞回）**。
                //   旧版只有"降"没有"升" ⇒ in 从 34.9 抖到 38 就 3→2，之后永远回不去
                //   （真机 run_fmos：`k budget: k -> 2` 之后 out 恒为 2×in，k 锁死）。
                //   现在：
                //     · FSR3 lane（L1 强反压）—— 过供由呈现栅栏自己吸掉，守卫直接不跑；
                //     · 弱反压 lane（os / legacy / driver）—— 保留守卫，但加"回落即回升"的滞回。
                if (mgpu::env_flag_value(std::getenv("MGPU_K_BUDGET"), true) &&
                    in_hz > 1.0 && vcfg.c_max_hz > 1.0 &&
                    mgpu::fg::xefg_pacing::flip_meter_lane() != 1 /* 1 = software(fsr3) */) {
                    static uint32_t s_kRestoreN = 0;
                    const int k_cap = [] {
                        const char* e = std::getenv("MGPU_HOST_FG_K");
                        const int v = (e != nullptr) ? std::atoi(e) : 0;
                        return (v >= 2) ? v : 4;      // 未显式配置时最多回到 4
                    }();
                    const double decl = in_hz * static_cast<double>(h.fg_k);
                    // ① 降档：连续 2 窗超过 95% 刷新
                    if (h.fg_k > 2 && decl > vcfg.c_max_hz * 0.95) {
                        ++h.k_over_n;
                        s_kRestoreN = 0u;
                        if (h.k_over_n == 1) {
                            std::printf("[host] k budget: in=%.1f x k=%d = %.0f > %.0f (95%% of refresh)"
                                        " -> %s\n", in_hz, h.fg_k, decl, vcfg.c_max_hz * 0.95,
                                        h.k_auto ? "warn only (auto)" : "clamping k");
                            std::fflush(stdout);
                        }
                        if (!h.k_auto && h.k_over_n >= 2) {
                            --h.fg_k;
                            h.k_over_n = 0u;
                            (void)h.fg.set_interp(h.fg_k > 1 ? static_cast<uint32_t>(h.fg_k - 1) : 0u);
                            (void)h.fg.set_enabled(h.fg_k > 1);
                            std::printf("[host] k budget: k -> %d (over-supply guard)\n", h.fg_k);
                            std::fflush(stdout);
                        }
                    } else {
                        h.k_over_n = 0u;
                        // ② 回升：连续 1s（约 20 窗）低于 80% 刷新 ⇒ 回一档，直到配置上限
                        if (!h.k_auto && h.fg_k < k_cap && decl < vcfg.c_max_hz * 0.80) {
                            if (++s_kRestoreN >= 20u) {
                                s_kRestoreN = 0u;
                                ++h.fg_k;
                                (void)h.fg.set_interp(h.fg_k > 1 ? static_cast<uint32_t>(h.fg_k - 1) : 0u);
                                (void)h.fg.set_enabled(h.fg_k > 1);
                                std::printf("[host] k budget: k -> %d (restore, in=%.1f x k = %.0f < %.0f)\n",
                                            h.fg_k, in_hz, in_hz * h.fg_k, vcfg.c_max_hz * 0.80);
                                std::fflush(stdout);
                            }
                        } else {
                            s_kRestoreN = 0u;
                        }
                    }
                }
                // ★ FSR3 lane 的 k 选档（2026-12-08）
                //   原理：FSR3 的栅栏把输入压到 in_conv ⇒ out = k·in_conv，k 是唯一能"用满面板"的自由度。
                //        k* = floor(C·0.97 / in_conv)，其中 in_conv = out/k = (1e9/interval_ns)/k。
                //   三个护栏：① 升档只在 out < C·0.90（确有面板余量）时；② 驻留 ≥2s；③ 每次 ±1 档。
                if (!h.k_auto && mgpu::env_flag_value(std::getenv("MGPU_K_GEAR"), true) &&
                    mgpu::fg::xefg_pacing::flip_meter_lane() == 1 && vcfg.c_max_hz > 1.0 && h.fg_k >= 2) {
                    static double s_gearMs = 0.0;
                    const auto fqs = h.fg.pacing_flip_queue();
                    const double Tsec = static_cast<double>(fqs.interval_ns) / 1e9;
                    const double out_now = (Tsec > 1e-6) ? (1.0 / Tsec) : 0.0;
                    const double in_conv = (out_now > 1.0) ? out_now / static_cast<double>(h.fg_k) : 0.0;
                    // 热身门：早前 300 张输出里 interval 可能是兜底值（真机实测：t≈0 就用假
                    // in_conv=43.9Hz 把 k 从 3 降到 2，之后整条管线崩掉）。热身期内只刷基准时刻。
                    if (fqs.outputs < 300ull) {
                        s_gearMs = now_ms();
                    } else if (in_conv > 15.0 && in_conv < 200.0) {
                        const double cap = vcfg.c_max_hz;
                        double want = std::floor((cap * 0.97) / in_conv);
                        if (want < 2.0) want = 2.0;
                        if (want > 4.0) want = 4.0;
                        const uint32_t kw = static_cast<uint32_t>(want);
                        const bool have_headroom = (out_now < cap * 0.90);      // 护栏①
                        const bool dwell_ok = (now_ms() - s_gearMs > 2000.0);   // 护栏②
                        // ★ 只升不降：超供时 fsr3 的栅栏会自己把输入压到 C/k，降 k 只会
                        //   白扔掉一半面板（真机实测：k 3→2 后 out 从 124 掉到 71、rpp 1.15）。
                        //   降档交给已有的 k-budget 守卫（它只对"栅栏压不住"的持续超供生效）。
                        const bool lower = false;
                        const bool raise = (kw > static_cast<uint32_t>(h.fg_k)) && have_headroom;
                        if (dwell_ok && (lower || raise)) {
                            h.fg_k = static_cast<int>(kw);
                            s_gearMs = now_ms();
                            (void)h.fg.set_interp(h.fg_k > 1 ? static_cast<uint32_t>(h.fg_k - 1) : 0u);
                            (void)h.fg.set_enabled(h.fg_k > 1);
                            std::printf("[host] k gear: %d (in_conv=%.1f Hz -> out=%.0f vs C=%.0f, %s)\n",
                                        h.fg_k, in_conv, in_conv * static_cast<double>(h.fg_k), cap,
                                        raise ? "raise" : "lower");
                            std::fflush(stdout);
                        }
                    }
                }
                dur.reset();
                iv.reset();
                n_pres = 0u;
                n_fail = 0u;
                // 路线 A / M2：上游 pacing 的窗口读数。OutputPresents() 是累计值（XeFG native
                //   Present 次数，真帧+生成帧），vsync 是上游实测的面板刷新（M4 要用它替换名义 120）。
                if (h.upstream_pacing) {
                    static uint64_t up_prev = 0ull;
                    const uint64_t up_now = mgpu::fg::mfg_pacing_host::output_presents();
                    const int64_t  vsync  = mgpu::fg::mfg_pacing_host::vsync_refresh_ns();
                    std::printf("[host] upstream pacing: out=%llu (+%llu/s) vsync=%.3fms gen=%llu\n",
                                static_cast<unsigned long long>(up_now),
                                static_cast<unsigned long long>(up_now - up_prev),
                                static_cast<double>(vsync) / 1e6,
                                static_cast<unsigned long long>(h.fg.pacing_generation()));
                    std::fflush(stdout);
                    up_prev = up_now;
                    // 低延迟 pacing（M3）：mode 0 auto / 1 on / 2 off；
                    //   held=真帧 Present 里那部分 hold 的均值，slack=可搬走的余量，
                    //   slept=这次搬到 sleep 点的时间（takes 表示真的搬了）。
                    const auto lp = mgpu::fg::mfg_pacing_host::read_latency_pacing();
                    std::printf("[host] latency pacing: mode=%u frame=%llu win=%llu take=%llu"
                                " missed=%llu backoff=%llu ineffective=%llu"
                                " held=%.3fms slack=%.3fms slept=%.3fms age=%lldms\n",
                                lp.mode,
                                static_cast<unsigned long long>(lp.frames),
                                static_cast<unsigned long long>(lp.window_frames),
                                static_cast<unsigned long long>(lp.takes),
                                static_cast<unsigned long long>(lp.missed),
                                static_cast<unsigned long long>(lp.backoffs),
                                static_cast<unsigned long long>(lp.ineffective),
                                lp.held_ms, lp.slack_ms, lp.slept_ms,
                                static_cast<long long>(lp.age_ms));
                    std::fflush(stdout);
                    // ---- M4：实测刷新 vs 名义刷新（默认只观测）----------------------------
                    //   名义 120Hz 与实际面板节拍（例如 116Hz）的偏差，就是我们启动时
                    //   "120→116 漂移"的来源。这里每秒报一次偏差；只有显式
                    //   MGPU_CAP_FROM_VSYNC=1 且还在 RUN 之前（k_auto 的 1X/measure 段）
                    //   才把 cap 真正换成实测值，且只换一次。
                    const double nom_ms  = (vcfg.c_max_hz > 0.0) ? (1000.0 / vcfg.c_max_hz) : 0.0;
                    // 上游 `VsyncRefreshNs()` **只在"flip queue 的批以 V-Sync 呈现"时**才有值；
                    // 我们是 mode=immediate（Present(0,0)，96c 的 MGPU_VRR_PRESENT=3）→ 它恒为 0，
                    // 结果整段 pacing diag 都不打印（真机 2026-12-08 复现：行数 = 0）。
                    // 拿不到时用我们自己量到的 flip 率兜底 —— 同一个物理量，来源不同。
                    double meas_ms = (vsync > 0) ? (static_cast<double>(vsync) / 1e6) : 0.0;
                    const char* meas_src = (meas_ms > 0.0) ? "sdk_pacing" : "-";
                    if (meas_ms <= 0.0 && flip_hz > 1.0) {
                        meas_ms  = 1000.0 / flip_hz;
                        meas_src = "flip_hz";
                    }
                    if (meas_ms > 0.0 && nom_ms > 0.0) {
                        const double drift = (meas_ms - nom_ms) / nom_ms * 100.0;
                        std::printf("[host] pacing diag: vsync=%.3fms nominal=%.3fms drift=%+.2f%%"
                                    " cap_source=%s meas_src=%s\n",
                                    meas_ms, nom_ms, drift,
                                    h.cap_from_vsync ? "measured" : "nominal", meas_src);
                        std::fflush(stdout);
                        if (h.cap_from_vsync && !h.cap_from_vsync_done && h.k_auto && h.fg_k <= 1 &&
                            meas_ms > 4.0 && meas_ms < 42.0) {
                            const double hz = 1000.0 / meas_ms;
                            std::printf("[host] cap: nominal=%.1fHz -> measured=%.1fHz "
                                        "(%+.2f%%, MGPU_CAP_FROM_VSYNC=1)\n",
                                        vcfg.c_max_hz, hz, drift);
                            vcfg.c_max_hz = hz;
                            if (h.k_auto) {
                                mgpu::fg::ConsumerConfig cc{};
                                cc.c_hz       = vcfg.c_max_hz;
                                cc.refresh_hz = static_cast<uint32_t>(std::lround(vcfg.c_max_hz));
                                cc.kmin = 2u;
                                cc.kmax = 4u;
                                h.ctl = mgpu::fg::ConsumerControl(cc);
                            }
                            h.cap_from_vsync_done = true;
                            std::fflush(stdout);
                        }
                    }
                }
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
                    // buf 模式：时钟自身的状态（判 A/B 用；interval 的变化率才是"匀速"的直接指标）
                    if (h.buf_clock) {
                        std::printf("[host] buf clock: interval=%.3fms target=%.3fms corr=%dppm"
                                    " wait=%.3fms late=%llu deep=%llu\n",
                                    static_cast<double>(h.fg.pacing_buffer_interval_ns()) / 1e6,
                                    static_cast<double>(h.fg.pacing_buffer_target_ns()) / 1e6,
                                    h.fg.pacing_buffer_correction_ppm(),
                                    static_cast<double>(h.fg.pacing_buffer_wait_ns()) / 1e6,
                                    static_cast<unsigned long long>(h.fg.pacing_buffer_late_firsts()),
                                    static_cast<unsigned long long>(h.fg.pacing_buffer_deep()));
                        std::fflush(stdout);
                    }
                    // flip queue：闸门/时钟自身的状态（累计值；判 A/B 用 interval 的变化率与 refuse/watchdog）
                    //   路线 A / M2：上游接管时不打印这几行（自研闸门没装，全是 0 会误导）——
                    //   上游自己的状态看 [mfg] flip_queue / flip_queue_latency 行。
                    if (h.flip_queue && h.pacing_live) {
                        const auto fq = h.fg.pacing_flip_queue();
                        std::printf("[host] flip queue: live=%d out=%llu batch=%llu refuse=%llu "
                                    "ready_to=%llu late=%llu deep=%llu wd=%llu interval=%.3fms "
                                    "target=%.3fms lead=%.0fus pass=%.0fus margin=%.0fus held=%.3fms\n",
                                    fq.live ? 1 : 0,
                                    static_cast<unsigned long long>(fq.outputs),
                                    static_cast<unsigned long long>(fq.batches),
                                    static_cast<unsigned long long>(fq.refused),
                                    static_cast<unsigned long long>(fq.ready_timeouts),
                                    static_cast<unsigned long long>(fq.late_firsts),
                                    static_cast<unsigned long long>(fq.deep),
                                    static_cast<unsigned long long>(fq.watchdog),
                                    static_cast<double>(fq.interval_ns) / 1e6,
                                    static_cast<double>(fq.target_ns) / 1e6,
                                    static_cast<double>(fq.lead_ns) / 1e3,
                                    static_cast<double>(fq.pass_p50_ns) / 1e3,
                                    static_cast<double>(fq.margin_ns) / 1e3,
                                    static_cast<double>(fq.last_wait_ns) / 1e6);
                        std::fflush(stdout);
                    }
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
    for (uint32_t i = 0; i < HostCtx::kMaxChainBuffers; ++i) { h.backbuf[i].Reset(); }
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
