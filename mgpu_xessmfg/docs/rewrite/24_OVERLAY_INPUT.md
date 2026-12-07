# 24 叠加窗口 / OSD / 输入穿透（Overlay & Input）

## 24.1 职责与边界

把消费端的画面显示成一个**不抢输入、不抢焦点、不进任务栏**的无边框置顶层，
并在它上面用独立分层窗口显示单行 OSD。

边界：不参与数据面（颜色/HUDless/配对/限帧），不改 tag/Present 时序。
本块的决定全部是**纯策略**（`include/mgpu/shell/overlay_input.h`），
Win32 只负责执行：创建窗口、写 ex-style、`SetWindowPos`、`PostMessage`、GDI 绘制。
违反 I10（诊断只读）：OSD 关闭/重画节流不得改变呈现节奏。

## 24.2 验证版事实（`dynamic_frame/modules/020_state_overlay.inc` / `070_osd.inc`）

| 事实 | 位置 |
|---|---|
| 窗口先**隐藏 + 非 topmost + 客户区精确**创建，交换链建好后才 `make_borderless()` | `020_state_overlay.inc:1109`（create_bridge_window）、`:1213`（make_borderless） |
| 点击穿透 = `WS_EX_TRANSPARENT`；永不激活 = `WS_EX_NOACTIVATE`；`WM_NCHITTEST→HTTRANSPARENT`、`WM_MOUSEACTIVATE→MA_NOACTIVATE` | `020_state_overlay.inc:1047`（overlay_proc）、`:1213` |
| relay 模式**摘掉** `TRANSPARENT` 自己收鼠标，转发给游戏；mousemove 8 ms 节流 | `020_state_overlay.inc:1065` |
| 滚轮 lParam 已是屏幕坐标，其它鼠标消息是客户区坐标（只有前者能直接 ScreenToClient） | `020_state_overlay.inc:1073-1095` |
| 周期维护（400 ms）：样式自愈、z 序（overlay 紧贴 OSD 之下，避免 2.5 Hz 闪烁）、焦点回送、游戏窗口消失退出 | `070_osd.inc:185`（assert_topmost）、`020_state_overlay.inc:1279`（keep_game_focus） |
| 焦点回送必须 `AttachThreadInput` 才能跨线程 `SetForegroundWindow` | `020_state_overlay.inc:1159`（focus_game） |
| 退出 Alt+Tab/任务视图/Aero Peek：创建时 `WS_EX_TOOLWINDOW` + `DWMWA_EXCLUDED_FROM_PEEK`/`DISALLOW_PEEK`（**不要**设 owner：旧仓实测设 owner 后鼠标失效） | `020_state_overlay.inc:1188` |
| `--overlay-layered`：`WS_EX_LAYERED + alpha 255` 的 A/B；**与 VRR 互斥**（只能走 DWM 合成） | `020_state_overlay.inc:141` |
| OSD 是独立分层窗口（`UpdateLayeredWindow`），不在交换链上（否则打断独立翻转） | `070_osd.inc:46`、`osd_panel.h` |
| OSD 放游戏客户区**左上角** + 8 dp；文本/位置/DPI 没变就**不重画**（否则 DWM 每 400 ms 重组） | `070_osd.inc:56-180` |
| “点击被叠加窗口吃掉”要有一条一眼可判的日志 | `020_state_overlay.inc:1099` 附近 |

## 24.3 失败模式

| # | 现象 | 原因 | 处置 |
|---|---|---|---|
| O1 | 鼠标/菜单无响应，攻击正常 | 焦点被我们的窗口抢走（游戏认为非活动） | 维护拍回送焦点（只回送“我们自己的前台”） |
| O2 | 点击被吃掉 | `WS_EX_TRANSPARENT` 丢失 / 未设 | 样式自愈：每 400 ms 比对并重写 |
| O3 | 部分标题点击仍然无效 | 独立进程的窗口不吃 `TRANSPARENT` | `MGPU_RELAY_INPUT=1` 自己转发（已修 XBUTTON 坐标系） |
| O4 | OSD 慢闪 2.5 Hz | overlay 每次 `HWND_TOPMOST` 把 OSD 顶掉 | z 序固定为 `overlay → OSD` 且按需修 |
| O5 | 画面卡顿 / 输入掉帧 | OSD 每 400 ms 无条件重画 → DWM 重组、叠加层退出独立翻转 | 文本+位置+DPI 不变不画 |
| O6 | 叠加层跑到别的显示器 | 只按创建时的一次布局 | 维护拍跟随游戏客户区（最小化 0×0 不缩窗口） |
| O7 | 游戏退出后进程常驻 | 没有检测游戏窗口存活 | 维护拍 `IsWindow` 失败即退出 |
| O8 | relay 后滚轮位置错 | 对滚轮 lParam 多做了一次 `ClientToScreen` | 只有客户区坐标才转换（策略表） |
| O9 | `layered` 打开后 VRR 变频失效 | `WS_EX_LAYERED` 与 VRR 互斥 | 默认关；文档/日志显式提示 |

## 24.4 重写方案

```text
include/mgpu/shell/overlay_input.h        纯策略（Linux 可测）
  plan_overlay()            从 (relay, layered, hidden) 得到目标 ex-style / 是否显示
  overlay_style_ok()        只比较我们管理的位（含 TOOLWINDOW）
  overlay_hit_action()      WM_NCHITTEST → HTTRANSPARENT；WM_MOUSEACTIVATE → MA_NOACTIVATE
  plan_relay()              哪些消息转发、ForwardClient/ForwardScreen、mousemove 节流
  plan_overlay_maint()      400ms 维护：样式自愈 / z 序 / 焦点 / 游戏消失
  plan_overlay_track()      跟随游戏客户区（小尺寸视为最小化）
  osd_anchor()              左上角 + 8dp（DPI），支持左下角；无游戏窗口回退到叠加层
  osd_needs_redraw()        文本/位置/DPI 对比（避免 DWM 重组）
src/runtime/consumer_main_win.cpp         只执行上述决定
```

规则：

1. **单点决定**：Win32 层不允许自己拼 `WS_EX_*` 或判断“要不要转发/要不要重画”。
2. `GWL_STYLE` 只在 `show_overlay()` 一次性写；维护拍只改 ex-style（再写 STYLE 会把
   窗口藏起来）。样式写入必须发生在 `CreateSwapChainForHwnd` **之后**。
3. z 序固定：overlay 用 `SetWindowPos(overlay, osd, …)` 插到 OSD 之下；不得每拍
   `HWND_TOPMOST`。
4. 焦点只从“本进程的窗口在前台”回送；第三方前台（Alt+Tab）不动。
5. OSD 必须是独立 `WS_EX_LAYERED|TRANSPARENT|NOACTIVATE|TOOLWINDOW` 窗口，且
   `UpdateLayeredWindow` 的输入位图只在文本/位置变化时生成。
6. relay 坐标系由策略表给出：`WM_MOUSEWHEEL/WM_MOUSEHWHEEL` 已是屏幕坐标；
   其它鼠标消息（含 `WM_XBUTTON*`）是客户区坐标，必须先 `ClientToScreen(overlay)`。
7. 环境开关（默认全关）：`MGPU_RELAY_INPUT`、`MGPU_OVERLAY_LAYERED`、
   `MGPU_OVERLAY_HIDDEN`、`MGPU_OSD_CORNER=bottom`。

## 24.5 验收

- 离线（`tests/test_overlay_input.cpp`，72 断言 + `mgpu_cli overlay` 冒烟）：
  - passthrough/relay/layered/hidden 四套 ex-style 与“是否点击穿透”；
  - 样式丢位/多位能被 `overlay_style_ok` 判出；
  - relay 的 mousemove 8 ms 节流与滚轮坐标语义；
  - 维护拍 400 ms 节流、样式/z 序修复、第三方前台不回送焦点、游戏消失退出；
  - 跟随游戏客户区，0×0/极小不缩窗口；
  - OSD 锚点 DPI 换算（96→8px、120→10px）、左下角裁切、重画节流。
- 真机（S0/S4）：菜单可点、`[input]` 无 WARNING、OSD 不闪、Alt+Tab 后回来焦点回游戏、
  游戏退出 consumer 自动退出；`MGPU_OVERLAY_LAYERED=1` 复测 VRR（预期变频失效）。

## 24.6 当前状态

- 纯策略 + 单测 + CLI 回显已落地（2026-12，本轮）。
- `consumer_main_win.cpp` 已接线：`WndProc` 命中测试/relay、`show_overlay` 计划、
  400 ms 维护（样式自愈/z 序/跟随/焦点/游戏消失）、OSD 锚点与重画节流。
- 尚未做：ITaskbarList::DeleteTab（需要 CoInitialize，当前只靠创建期 TOOLWINDOW +
  DWM peek 属性）；叠加窗口尺寸变化（需要重建交换链）仍要求重启 consumer。
