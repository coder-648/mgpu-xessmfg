// ============================================================================
//  mgpu_xessmfg / shell / overlay_input.h
//
//  **叠加窗口 / OSD / 输入穿透的纯策略**（块 24；平台无关，可在 Linux 单测）。
//
//  这里只回答“应该怎么做”，不调用任何 Win32：
//    · 叠加窗口的 ex-style（点击穿透 / relay / layered / hidden）；
//    · WM_NCHITTEST / WM_MOUSEACTIVATE 的回答；
//    · relay 模式下哪些鼠标消息转发、mousemove 节流、lParam 是不是屏幕坐标；
//    · 周期维护（样式自愈 / z 序 / 焦点 / 游戏窗口消失）；
//    · 叠加窗口跟随游戏客户区；
//    · OSD 的锚点（DPI）与“内容/位置没变就不重画”（避免 DWM 每 400ms 重组）。
//
//  设计依据：`dynamic_frame/modules/020_state_overlay.inc`（make_borderless /
//  overlay_proc / assert_topmost / keep_game_focus）与 `070_osd.inc`（节流绘制、
//  左上角 + 8dp）。Win32 层只执行本文件给出的决定。
// ============================================================================
#pragma once
#include <cstdint>
#include <string>

namespace mgpu::fg {

// ---- WS_EX_* / 窗口消息/返回值数值（与 winuser.h 一致；只用数值保持可移植） ----
inline constexpr uint32_t kExTopmost     = 0x00000008u;
inline constexpr uint32_t kExTransparent = 0x00000020u;
inline constexpr uint32_t kExToolWindow  = 0x00000080u;
inline constexpr uint32_t kExLayered     = 0x00080000u;
inline constexpr uint32_t kExNoActivate  = 0x08000000u;
inline constexpr uint32_t kWsPopup       = 0x80000000u;

inline constexpr uint32_t kWmMouseActivate = 0x0021u;
inline constexpr uint32_t kWmNcHitTest     = 0x0084u;
inline constexpr uint32_t kWmMouseMove     = 0x0200u;
inline constexpr uint32_t kWmLButtonDown   = 0x0201u;
inline constexpr uint32_t kWmLButtonUp     = 0x0202u;
inline constexpr uint32_t kWmLButtonDbl    = 0x0203u;
inline constexpr uint32_t kWmRButtonDown   = 0x0204u;
inline constexpr uint32_t kWmRButtonUp     = 0x0205u;
inline constexpr uint32_t kWmRButtonDbl    = 0x0206u;
inline constexpr uint32_t kWmMButtonDown   = 0x0207u;
inline constexpr uint32_t kWmMButtonUp     = 0x0208u;
inline constexpr uint32_t kWmMButtonDbl    = 0x0209u;
inline constexpr uint32_t kWmMouseWheel    = 0x020Au;
inline constexpr uint32_t kWmXButtonDown   = 0x020Bu;
inline constexpr uint32_t kWmXButtonUp     = 0x020Cu;
inline constexpr uint32_t kWmXButtonDbl    = 0x020Du;
inline constexpr uint32_t kWmMouseHWheel   = 0x020Eu;

inline constexpr int32_t  kHtTransparent   = -1;   // HTTRANSPARENT
inline constexpr int32_t  kMaNoActivate    = 3;    // MA_NOACTIVATE

// ---- 周期常数（旧仓实测值） ----
inline constexpr uint32_t kOverlayMaintMs  = 400u;  // 维护节拍（z 序/样式/焦点）
inline constexpr uint32_t kOsdRefreshMs    = 400u;  // OSD 采样节拍
inline constexpr uint32_t kFocusReturnMs   = 500u;  // 焦点回送节流
inline constexpr uint32_t kRelayMoveMinMs  = 8u;    // relay mousemove 最小间隔
inline constexpr int32_t  kOsdMarginDip    = 8;     // OSD 距客户区左上角（dp）

// ============================================================================
// 1) 叠加窗口样式
// ============================================================================
enum class OverlayMode { Passthrough, Relay, Hidden };

struct OverlayPlanInput {
    bool relay_input = false;  // MGPU_RELAY_INPUT：窗口自己收鼠标再转发
    bool layered     = false;  // MGPU_OVERLAY_LAYERED：A/B（与 VRR 互斥）
    bool hidden      = false;  // MGPU_OVERLAY_HIDDEN：保留交换链但不上屏
};

struct OverlayPlan {
    OverlayMode mode          = OverlayMode::Passthrough;
    uint32_t    ex_style      = 0;         // 目标 GWL_EXSTYLE（只含我们管理的位）
    uint32_t    style         = kWsPopup;  // 目标 GWL_STYLE
    bool        click_through = true;
    bool        show_window   = true;
    bool        apply_layered_alpha = false;
};

inline OverlayPlan plan_overlay(const OverlayPlanInput& in) {
    OverlayPlan p;
    p.ex_style = kExTopmost | kExNoActivate | kExToolWindow;
    if (in.hidden) {
        p.mode          = OverlayMode::Hidden;
        p.click_through = false;   // 不可见窗口无需命中测试语义
        p.show_window   = false;
        return p;
    }
    if (in.relay_input) {
        p.mode          = OverlayMode::Relay;
        p.click_through = false;   // 自己收鼠标（转发给游戏）
    } else {
        p.mode          = OverlayMode::Passthrough;
        p.click_through = true;
        p.ex_style |= kExTransparent;
    }
    if (in.layered) {
        p.ex_style |= kExLayered;
        p.apply_layered_alpha = true;   // alpha=255（完全不透明，只为样式）
    }
    return p;
}

// 只比较我们管理的位；TOOLWINDOW 在创建时已设，这里一并校验。
inline bool overlay_style_ok(uint32_t actual_ex, const OverlayPlan& plan) {
    constexpr uint32_t kManaged =
        kExTopmost | kExTransparent | kExLayered | kExNoActivate | kExToolWindow;
    return (actual_ex & kManaged) == (plan.ex_style & kManaged);
}

// ============================================================================
// 2) 命中测试 / 鼠标激活
// ============================================================================
enum class HitAction { Default, Transparent, NoActivate };

inline HitAction overlay_hit_action(uint32_t msg) {
    if (msg == kWmNcHitTest) { return HitAction::Transparent; }
    if (msg == kWmMouseActivate) { return HitAction::NoActivate; }
    return HitAction::Default;
}

inline int32_t hit_action_result(HitAction a) {
    switch (a) {
        case HitAction::Transparent: return kHtTransparent;
        case HitAction::NoActivate:  return kMaNoActivate;
        default:                     return 0;   // 调用方继续 DefWindowProc
    }
}

// ============================================================================
// 3) relay 转发
// ============================================================================
// lParam 已是屏幕坐标的消息：只有滚轮（含水平滚轮）。其它鼠标消息是客户区坐标。
inline bool relay_lparam_is_screen(uint32_t msg) {
    return msg == kWmMouseWheel || msg == kWmMouseHWheel;
}

inline bool relay_handles(uint32_t msg) {
    switch (msg) {
        case kWmMouseMove:
        case kWmLButtonDown: case kWmLButtonUp: case kWmLButtonDbl:
        case kWmRButtonDown: case kWmRButtonUp: case kWmRButtonDbl:
        case kWmMButtonDown: case kWmMButtonUp: case kWmMButtonDbl:
        case kWmMouseWheel:  case kWmMouseHWheel:
        case kWmXButtonDown: case kWmXButtonUp: case kWmXButtonDbl:
            return true;
        default:
            return false;
    }
}

enum class RelayAction { NotHandled, ForwardClient, ForwardScreen, Throttled };

struct RelayInput {
    bool     relay_input      = false;
    uint32_t msg              = 0;
    uint64_t now_ms           = 0;
    uint64_t last_move_ms     = 0;
    bool     has_last_move    = false;
    uint32_t move_throttle_ms = kRelayMoveMinMs;
};

struct RelayDecision {
    RelayAction action           = RelayAction::NotHandled;
    bool        update_last_move = false;
};

inline RelayDecision plan_relay(const RelayInput& in) {
    RelayDecision d;
    if (!in.relay_input || !relay_handles(in.msg)) { return d; }
    if (in.msg == kWmMouseMove) {
        // 游戏自己也拿 raw input：转发过密只会制造重复/排队。
        if (in.has_last_move && in.now_ms >= in.last_move_ms &&
            (in.now_ms - in.last_move_ms) < in.move_throttle_ms) {
            d.action = RelayAction::Throttled;
            return d;
        }
        d.update_last_move = true;
    }
    d.action = relay_lparam_is_screen(in.msg) ? RelayAction::ForwardScreen
                                              : RelayAction::ForwardClient;
    return d;
}

// ============================================================================
// 4) 周期维护（样式自愈 / z 序 / 焦点 / 游戏窗口消失）
// ============================================================================
struct OverlayMaintInput {
    bool     game_alive         = true;
    bool     foreground_is_game = false;
    bool     foreground_is_ours = false;   // 我们进程的任一窗口（overlay/OSD）
    bool     style_ok           = true;
    bool     z_order_ok         = true;    // overlay 紧贴在 OSD 之下
    bool     hidden             = false;   // MGPU_OVERLAY_HIDDEN：不显示/不抢 z 序
    uint64_t now_ms             = 0;
    uint64_t last_ms            = 0;
    bool     has_last           = false;
    uint32_t interval_ms        = kOverlayMaintMs;
};

struct OverlayMaintOutput {
    bool run            = false;   // 本拍真的执行了维护
    bool exit_game_gone = false;   // 游戏窗口消失 -> 调用方退出
    bool fix_style      = false;
    bool fix_z_order    = false;
    bool return_focus   = false;
};

inline OverlayMaintOutput plan_overlay_maint(const OverlayMaintInput& in) {
    OverlayMaintOutput o;
    if (!in.game_alive) {
        o.run            = true;
        o.exit_game_gone = true;
        return o;
    }
    if (in.has_last && in.now_ms >= in.last_ms &&
        (in.now_ms - in.last_ms) < in.interval_ms) {
        return o;
    }
    o.run = true;
    if (!in.hidden) {
        o.fix_style   = !in.style_ok;
        o.fix_z_order = !in.z_order_ok;
    }
    // 只有“我们自己”的窗口在前台才回送焦点；第三方程序（Alt+Tab）不动。
    o.return_focus = !in.foreground_is_game && in.foreground_is_ours;
    return o;
}

// ============================================================================
// 5) 叠加窗口跟随游戏客户区
// ============================================================================
struct RectI {
    int32_t x = 0, y = 0, w = 0, h = 0;
    bool operator==(const RectI& o) const {
        return x == o.x && y == o.y && w == o.w && h == o.h;
    }
    bool operator!=(const RectI& o) const { return !(*this == o); }
};

struct OverlayTrackInput {
    bool  game_known = false;
    RectI game_client;   // 游戏客户区（物理像素，屏幕坐标）
    RectI current;       // 叠加窗口当前矩形
};

struct OverlayTrackOutput {
    bool  reposition = false;
    RectI target;
};

inline OverlayTrackOutput plan_overlay_track(const OverlayTrackInput& in) {
    OverlayTrackOutput o;
    o.target = in.current;
    // 最小化时客户区会变成 0x0 / 极小：保持原位，绝不把窗口缩没（会打断翻转）。
    if (!in.game_known || in.game_client.w < 320 || in.game_client.h < 240) { return o; }
    if (in.game_client != in.current) {
        o.reposition = true;
        o.target     = in.game_client;
    }
    return o;
}

// ============================================================================
// 6) OSD 锚点 / 重画节流
// ============================================================================
enum class OsdCorner { TopLeft, BottomLeft };

struct OsdAnchorInput {
    bool     game_known  = false;
    int32_t  game_x      = 0;   // 游戏客户区原点（屏幕像素）
    int32_t  game_y      = 0;
    uint32_t game_w      = 0;
    uint32_t game_h      = 0;
    int32_t  dpi         = 96;
    int32_t  overlay_x   = 0;   // 无游戏窗口时的回退
    int32_t  overlay_y   = 0;
    uint32_t overlay_w   = 0;
    uint32_t overlay_h   = 0;
    uint32_t osd_w       = 0;   // BottomLeft 需要；TopLeft 可传 0
    uint32_t osd_h       = 0;
    OsdCorner corner     = OsdCorner::TopLeft;
    int32_t  margin_dip  = kOsdMarginDip;
};

struct OsdAnchor {
    int32_t x = 0;
    int32_t y = 0;
};

inline int32_t mul_div_i32(int32_t v, int32_t num, int32_t den) {
    if (den <= 0) { return v; }
    const int64_t n = static_cast<int64_t>(v) * num;
    return static_cast<int32_t>(n >= 0 ? (n + den / 2) / den : (n - den / 2) / den);
}

inline OsdAnchor osd_anchor(const OsdAnchorInput& in) {
    const int32_t bx = in.game_known ? in.game_x : in.overlay_x;
    const int32_t by = in.game_known ? in.game_y : in.overlay_y;
    const uint32_t bh = in.game_known ? in.game_h : in.overlay_h;
    const int32_t m = mul_div_i32(in.margin_dip, in.dpi > 0 ? in.dpi : 96, 96);
    OsdAnchor a;
    a.x = bx + m;
    if (in.corner == OsdCorner::BottomLeft) {
        a.y = by + static_cast<int32_t>(bh) - m - static_cast<int32_t>(in.osd_h);
        if (a.y < by + m) { a.y = by + m; }
    } else {
        a.y = by + m;
    }
    if (a.x < bx) { a.x = bx; }
    return a;
}

struct OsdRedrawInput {
    std::wstring line;
    int32_t      x   = 0;
    int32_t      y   = 0;
    int32_t      dpi = 96;
};

struct OsdRedrawState {
    std::wstring line;
    int32_t      x     = 0;
    int32_t      y     = 0;
    int32_t      dpi   = 0;
    bool         valid = false;
};

// 文本/位置/DPI 都没变就不要 blit：分层窗口每重画一次都会让 DWM 重组，
// 会把叠加窗口踢出独立翻转（旧仓 070_osd.inc 的实测）。
inline bool osd_needs_redraw(const OsdRedrawInput& in, const OsdRedrawState& st) {
    if (!st.valid) { return true; }
    return st.x != in.x || st.y != in.y || st.dpi != in.dpi || st.line != in.line;
}

inline void osd_commit(const OsdRedrawInput& in, OsdRedrawState& st) {
    st.line  = in.line;
    st.x     = in.x;
    st.y     = in.y;
    st.dpi   = in.dpi;
    st.valid = true;
}

}  // namespace mgpu::fg
