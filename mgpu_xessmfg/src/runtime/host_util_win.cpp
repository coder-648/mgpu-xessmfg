// ============================================================================
//  mgpu_xessmfg / runtime / host_util_win.cpp
//
//  时基、env、窗口过程、输入转发、速率解析、DWM 合成周期。
//  **不碰任何 D3D 资源**：这一层可以在没有设备的情况下单测/复用（例如探针）。
// ============================================================================
#include "mgpu/runtime/host_ctx.h"

namespace mgpu::host {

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

// ---- v4 V1：纳秒时基 + 精确等到绝对时刻（与 pace_until 同形，便于 vblank 网格用）----
int64_t qpc_ns_now() {
    static LARGE_INTEGER fq{};
    if (fq.QuadPart == 0) { (void)QueryPerformanceFrequency(&fq); }
    LARGE_INTEGER c{};
    (void)QueryPerformanceCounter(&c);
    if (fq.QuadPart <= 0) { return 0; }
    return static_cast<int64_t>(
        static_cast<double>(c.QuadPart) * 1e9 / static_cast<double>(fq.QuadPart));
}

void pace_until_ns(int64_t target_ns) {
    for (;;) {
        const int64_t d = target_ns - qpc_ns_now();
        if (d <= 0) { return; }
        if (d > 1500000) {                       // >1.5ms：粗睡到 1ms 前
            std::this_thread::sleep_for(std::chrono::microseconds((d - 1000000) / 1000));
        } else if (d > 150000) {                 // 150µs..1.5ms：让出时间片
            std::this_thread::yield();
        } else {                                  // 最后 150µs 自旋（≤0.1ms 误差）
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

}  // namespace mgpu::host
