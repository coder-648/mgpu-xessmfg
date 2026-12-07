// ============================================================================
//  mgpu_xessmfg / tests / test_overlay_input.cpp
//
//  块 24：叠加窗口 / OSD / 输入穿透的纯策略单测。
//  覆盖旧仓真机踩过的坑：
//    · 点击穿透 = WS_EX_TRANSPARENT + NOACTIVATE + TOPMOST + TOOLWINDOW；
//    · relay 模式要摘掉 TRANSPARENT，mousemove 8ms 节流，滚轮 lParam 已是屏幕坐标；
//    · 样式会被别的东西改坏 -> 维护拍要能自愈；z 序要稳定（overlay 紧贴 OSD 之下）；
//    · 焦点只从“我们自己的窗口”还给游戏，第三方前台（Alt+Tab）不动；
//    · 游戏窗口消失 -> 退出；最小化（0x0）不得把 overlay 缩没；
//    · OSD 文本/位置/DPI 没变不重画（避免 DWM 重组打断翻转）。
// ============================================================================
#include <cstdio>

#include "mgpu/shell/overlay_input.h"

using namespace mgpu::fg;

static int g_fail = 0, g_pass = 0;
#define CHECK(cond) do { if (cond) { ++g_pass; } else { ++g_fail; \
    std::printf("FAIL %s:%d  %s\n", __FILE__, __LINE__, #cond); } } while (0)
#define CHECK_EQ(a, b) do { auto _a = (a); auto _b = (b); if (_a == _b) { ++g_pass; } else { \
    ++g_fail; std::printf("FAIL %s:%d  %s != %s\n", __FILE__, __LINE__, #a, #b); } } while (0)

namespace {

void test_style_passthrough() {
    OverlayPlan p = plan_overlay(OverlayPlanInput{});
    CHECK(p.mode == OverlayMode::Passthrough);
    CHECK(p.click_through);
    CHECK(p.show_window);
    CHECK_EQ(p.ex_style & kExTopmost, kExTopmost);
    CHECK_EQ(p.ex_style & kExNoActivate, kExNoActivate);
    CHECK_EQ(p.ex_style & kExToolWindow, kExToolWindow);
    CHECK_EQ(p.ex_style & kExTransparent, kExTransparent);
    CHECK_EQ(p.ex_style & kExLayered, 0u);
    CHECK(!p.apply_layered_alpha);
    CHECK_EQ(p.style, kWsPopup);
    CHECK(overlay_style_ok(p.ex_style, p));
}

void test_style_relay() {
    OverlayPlanInput in; in.relay_input = true;
    OverlayPlan p = plan_overlay(in);
    CHECK(p.mode == OverlayMode::Relay);
    CHECK(!p.click_through);
    CHECK_EQ(p.ex_style & kExTransparent, 0u);   // relay 要自己收鼠标
    CHECK(overlay_style_ok(p.ex_style, p));
    // 丢了 TOPMOST 或多了 TRANSPARENT 都要被判成“需要修”
    CHECK(!overlay_style_ok(p.ex_style & ~kExTopmost, p));
    CHECK(!overlay_style_ok(p.ex_style | kExTransparent, p));
}

void test_style_layered() {
    OverlayPlanInput in; in.layered = true;
    OverlayPlan p = plan_overlay(in);
    CHECK_EQ(p.ex_style & kExLayered, kExLayered);
    CHECK(p.apply_layered_alpha);
    CHECK(overlay_style_ok(p.ex_style, p));
    CHECK(!overlay_style_ok(p.ex_style & ~kExLayered, p));
}

void test_style_hidden() {
    OverlayPlanInput in; in.hidden = true; in.relay_input = true;
    OverlayPlan p = plan_overlay(in);
    CHECK(p.mode == OverlayMode::Hidden);
    CHECK(!p.show_window);
    CHECK(!p.click_through);
    CHECK_EQ(p.ex_style & kExTransparent, 0u);   // 不可见窗口不做命中测试
}

void test_hit_test() {
    CHECK(overlay_hit_action(kWmNcHitTest) == HitAction::Transparent);
    CHECK(overlay_hit_action(kWmMouseActivate) == HitAction::NoActivate);
    CHECK(overlay_hit_action(kWmLButtonDown) == HitAction::Default);
    CHECK_EQ(hit_action_result(HitAction::Transparent), kHtTransparent);
    CHECK_EQ(hit_action_result(HitAction::NoActivate), kMaNoActivate);
    CHECK_EQ(hit_action_result(HitAction::Default), 0);
}

void test_relay() {
    CHECK(!relay_lparam_is_screen(kWmLButtonDown));
    CHECK(!relay_lparam_is_screen(kWmMouseMove));
    CHECK(relay_lparam_is_screen(kWmMouseWheel));
    CHECK(relay_lparam_is_screen(kWmMouseHWheel));
    CHECK(!relay_handles(kWmMouseActivate));

    RelayInput in;
    in.relay_input = true;
    in.msg = kWmLButtonDown;
    RelayDecision d = plan_relay(in);
    CHECK(d.action == RelayAction::ForwardClient);

    in.msg = kWmMouseWheel;
    d = plan_relay(in);
    CHECK(d.action == RelayAction::ForwardScreen);   // 已屏幕坐标，不能再 ClientToScreen

    // mousemove 8ms 节流
    in.msg = kWmMouseMove;
    in.now_ms = 1000;
    in.has_last_move = true;
    in.last_move_ms = 996;
    d = plan_relay(in);
    CHECK(d.action == RelayAction::Throttled);
    CHECK(!d.update_last_move);
    in.last_move_ms = 990;
    d = plan_relay(in);
    CHECK(d.action == RelayAction::ForwardClient);
    CHECK(d.update_last_move);

    // relay 关闭时一律不处理
    in.relay_input = false;
    in.msg = kWmLButtonDown;
    CHECK(plan_relay(in).action == RelayAction::NotHandled);
}

void test_maint() {
    OverlayMaintInput in;
    in.has_last = false;
    OverlayMaintOutput o = plan_overlay_maint(in);
    CHECK(o.run);

    // 节流：未到 400ms 不跑
    in.has_last = true; in.last_ms = 1000; in.now_ms = 1200;
    CHECK(!plan_overlay_maint(in).run);
    in.now_ms = 1400;
    CHECK(plan_overlay_maint(in).run);

    // 样式/z 序被改坏 -> 都要修
    in.style_ok = false; in.z_order_ok = false;
    o = plan_overlay_maint(in);
    CHECK(o.fix_style && o.fix_z_order);

    // 焦点只从“我们自己的窗口”回送
    in.foreground_is_game = false; in.foreground_is_ours = true;
    CHECK(plan_overlay_maint(in).return_focus);
    in.foreground_is_ours = false;   // 第三方（Alt+Tab）
    CHECK(!plan_overlay_maint(in).return_focus);

    // 游戏窗口消失 -> 退出
    in.game_alive = false; in.now_ms = 1;
    o = plan_overlay_maint(in);
    CHECK(o.exit_game_gone);

    // hidden：不修样式/z 序
    in.game_alive = true; in.hidden = true; in.style_ok = false; in.z_order_ok = false;
    o = plan_overlay_maint(in);
    CHECK(o.run && !o.fix_style && !o.fix_z_order);
}

void test_track() {
    OverlayTrackInput in;
    in.current = RectI{0, 0, 3840, 2160};
    CHECK(!plan_overlay_track(in).reposition);    // 没游戏窗口 -> 保持

    in.game_known = true;
    in.game_client = RectI{0, 0, 3840, 2160};
    CHECK(!plan_overlay_track(in).reposition);    // 一样 -> 不动

    in.game_client = RectI{1920, 0, 3840, 2160};
    OverlayTrackOutput o = plan_overlay_track(in);
    CHECK(o.reposition);
    CHECK_EQ(o.target.x, 1920);

    in.game_client = RectI{0, 0, 0, 0};           // 最小化
    CHECK(!plan_overlay_track(in).reposition);
    in.game_client = RectI{0, 0, 100, 100};       // 极小
    CHECK(!plan_overlay_track(in).reposition);
}

void test_osd_anchor() {
    OsdAnchorInput in;
    in.game_known = true; in.game_x = 100; in.game_y = 50;
    in.game_w = 3840; in.game_h = 2160;
    in.dpi = 96;
    OsdAnchor a = osd_anchor(in);
    CHECK_EQ(a.x, 108);   // 100 + 8dp @96dpi
    CHECK_EQ(a.y, 58);

    in.dpi = 120;         // 8dp -> 10px
    a = osd_anchor(in);
    CHECK_EQ(a.x, 110);
    CHECK_EQ(a.y, 60);

    // 无游戏窗口 -> 回退到叠加窗口原点
    in.game_known = false; in.overlay_x = 1920; in.overlay_y = 0; in.dpi = 96;
    a = osd_anchor(in);
    CHECK_EQ(a.x, 1928);
    CHECK_EQ(a.y, 8);

    // 左下角：需要 OSD 高度；不得越过上边距
    in.game_known = true; in.game_x = 0; in.game_y = 0; in.game_h = 100;
    in.dpi = 96; in.osd_h = 40; in.corner = OsdCorner::BottomLeft;
    a = osd_anchor(in);
    CHECK_EQ(a.y, 100 - 8 - 40);
    in.osd_h = 400;       // 比客户区还高
    a = osd_anchor(in);
    CHECK_EQ(a.y, 8);

    CHECK_EQ(mul_div_i32(8, 144, 96), 12);
    CHECK_EQ(mul_div_i32(8, 96, 96), 8);
}

void test_osd_redraw() {
    OsdRedrawInput in;
    in.line = L"MGPU k=2";
    in.x = 10; in.y = 20; in.dpi = 120;
    OsdRedrawState st;
    CHECK(osd_needs_redraw(in, st));        // 首次必画
    osd_commit(in, st);
    CHECK(!osd_needs_redraw(in, st));       // 无变化 -> 不重画
    in.line = L"MGPU k=3";
    CHECK(osd_needs_redraw(in, st));
    in.line = L"MGPU k=2";
    in.x = 11;
    CHECK(osd_needs_redraw(in, st));
    in.x = 10; in.dpi = 96;
    CHECK(osd_needs_redraw(in, st));
}

}  // namespace

int main() {
    test_style_passthrough();
    test_style_relay();
    test_style_layered();
    test_style_hidden();
    test_hit_test();
    test_relay();
    test_maint();
    test_track();
    test_osd_anchor();
    test_osd_redraw();
    std::printf("test_overlay_input: %d passed, %d failed\n", g_pass, g_fail);
    return g_fail == 0 ? 0 : 1;
}
