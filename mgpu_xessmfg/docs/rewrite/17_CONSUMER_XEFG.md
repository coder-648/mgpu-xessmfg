# 17 消费端 XeFG + 呈现（Consumer XeFG & Present）

## 17.1 职责与边界

在显示卡上：初始化 XeFG（自己创建 swapchain）、每帧 tag 常量/资源、SetPresentId、
Present、读取结果码；以及呈现节的节拍/跳过策略。

边界：不决定 k/时态（18）；不处理颜色/UI 的像素算法（14/16）。

## 17.2 验证版事实

### 17.2.1 初始化（必须 Desc 路线）

- 该 `libxess_fg` 版本 `InitFromSwapChain` 不可用（-4/-17），必须
  `xefgSwapChainD3D12InitFromSwapChainDesc`（XeFG 自建链）；
- 必须挂 XeLL（否则 -15）。
- `maxInterpolatedFrames` 传**实际上限**（无则 1），不是“哨兵值”；验证版
  `backend_xefg.cpp:1195-1207` 传 `g_max_interp ? g_max_interp : 1`。早期文档写的
  “哨兵”未在代码中出现，重写以代码为准。`creationNodeMask=0`（同处 `:1207`）。
- 初始化后 `GetSwapChainPtr` 得到代理链；标题 Present 到该链，**XeFG 负责显示**。
- 因此“游戏不生成但画面仍是真实的”：库 Present 的是真实帧（`backend_xefg.cpp:1-18`）。

### 17.2.2 每帧顺序（消费者）

```text
WGC 颜色 → 配对 → 本地 MV/depth（解码/上采样）
 → tag 常量（projection/view/jitter/MV scale/reset/frame time）
 → tag 资源（MV/depth/HUDless；backbuffer 不 tag）
 → SetPresentId(id)
 → xefg Present(sync)
 → GetLastPresentStatus → framesPresented / frameGenResult
```

- `140_frame.inc:1810-2130`：常量与资源 tag；`SetPresentId` 在 tag 之后；
  `GetLastPresentStatus` 每批读一次（`K_fgr_*`）。
- 状态声明：资源到达时用 `COMMON`；`validity` 不是一律 UNTIL：
  **标题资源 `ONLY_NOW`**（本帧内读），**我们自己的副本 `UNTIL_NEXT_PRESENT`**
  （`backend_xefg.cpp:191-211`）；backbuffer 是 XeFG 自有链，不 tag（`:15-18`）。
- 结果码：`XEFG_SWAPCHAIN_RESULT_*` → 可读名；`WARNING_TOO_FEW_FRAMES`（3）常见于
  `frameRenderTime` 为 0/输入不足；`RESOURCE_SIZES_MISMATCH`（6）= MV/depth 不同尺寸。
- `SetNumInterpolatedFrames`：可能换模型/编译 shader（文档警告）；换档时调用，
  每档一次约 16 ms（真机），之后稳态 <2 ms（`160_main.inc:3104-3160` 的预热/放弃逻辑）。
- XeLL：每帧 `xellAddMarkerData(start/end)` + `xellSleep`（`140_frame.inc:770-782`），
  是库内延迟降低的一部分；成本约 0.03 ms，但它的 sleep 可能在重负载下变大，
  必须单独计时（`P_xell`）。

### 17.2.3 1X / 门控状态机（dynamic 的关键）

`df_fg_fsm`（`040_cadence.inc:1900-1933`，调用点 `160_main.inc:3029`）四态：

| 态 | 条件 | 下游 |
|---|---|---|
| OFF | 无 publication / 游戏 DLSS-G off / 强制 1X | 1X：WGC 颜色直通 + Present；XeFG SetEnabled(0)、不 tag、不预取 |
| ARMED | 有 publication，但连续 verified pair < N | 1X + 只做配对检测 |
| RUN | 连续 verified pair ≥ N | XeFG enabled，正常 FG |
| FAULT | SetEnabled/Present 失败（粘性，可配置重试） | 强制 1X |

- 进入/退出都清 ready/配对/锚点/批间距；进 RUN 首次补 `fg_apply_interp`，
  之后按控制器 `k_want` 恢复（避免 1X 期间决策丢失）。
- `gate_off` 去抖 300 ms；`starved` 阈值 `max(250 ms, 3×k×vblank)`。

### 17.2.4 呈现（presenter）

- RUN：有帧立即提交（到达驱动）；地板 `0.6×vblank`；无新帧**跳过**
  （`K_skip_empty`，交给 VRR）。
- VRR：`Present(SyncInterval=1)`；tearing 时只能 0（`g_df_present_sync`）。
- fixed：按 `k×vblank` 网格提交；`--df-beat` 用 Bresenham 调每批张数（非 VRR 专用）。
- WGC 取帧：**永远抽干池**；ready 队列满丢最旧（`K_drop_oldest`）；
  duplicate 丢弃（`K_drop_dup`）；1X 时仍 ACK 释放 credit。
- 呈现线程不做 DWM 查询/落盘/百分位（`02_INVARIANTS 2.4`）。

## 17.3 失败模式

| 现象 | 原因 | 处置 |
|---|---|---|
| 白屏/黑屏 | 用 InitFromSwapChain / 未挂 XeLL | Desc + XeLL；结果码集中校验 |
| 每批只出 1 帧 | MV/depth 尺寸不一致 / 输入间隔为 0 | 同 grid；frameRenderTime 用实测间隔 |
| 输出 71 fps | 旧 plan 残留（未重置） | 换档整体 reset（I5） |
| 掉帧/卡顿 | sync=0 同 vblank 双提交 | VRR `sync=1`；0.6 vb 地板 |
| 菜单长卡 | DWM 查询/落盘在热路径 | 移出/降频 |
| FAULT 后永不恢复 | sticky | 显式 `--df-fault-retry=ms` + 冷却 |

## 17.4 重写方案

- 抽象：`include/mgpu/fg/backend.h`（`IFgBackend`：set_enabled/set_interp/
  set_present_id/present/last_status）——presenter 只依赖它。
- Windows：`include/mgpu/fg/xess_fg_backend.h` + `src/fg/xess_fg_backend_win.cpp`
  （动态加载 `libxess_fg.dll`；Desc+XeLL；结果码映射；tag_constants/tag_resource）。
- XeFG 运行时 ABI/布局：`xefg_mfg/runtime_layout.h`、`runtime_payload.h`、
  `runtime_layout.generated.h`、`xefg_mfg_port.h`（外部库结构镜像；
  `NOTICE.md` 记录来源/许可）。这些**不重写**，只做版本校验与字段断言。
- 常量映射：`include/mgpu/fg/xefg_constants.h`（`CameraFrame` → XeFG 常量，
  含转置/抖动符号/scale 的现场开关）。
- 呈现：`include/mgpu/present/{present_policy,presenter}.h` + `presenter` 的
  pre-present 钩子（runtime 在此 tag 常量/SetPresentId）。
- 门控：控制核输出 `onex/xefg_on/tag/prefetch`（`02_INVARIANTS` 的 I4/I8），
  runtime 只在 `changed` 时做一次性 flush/SetEnabled。

## 17.5 验收

- 离线：`test_present.cpp`/`test_presenter.cpp`（地板/跳过/补齐/sync）；
  `test_xefg_constants.cpp`（矩阵/抖动/scale）。
- Windows：`init` 结果码 0、XeLL 已挂、`xefgSwapChainD3D12GetProperties` 成功。
- 真机：`M10_presentcount_delta / M1_batches ≈ k`；`K_fgr_3 ≈ 0`；
  `K_drop_oldest=0`；`K_df_out_hz≈C`；菜单进出无冻结/白点。

## 17.6 当前状态

- `IFgBackend` + Windows 后端 + 常量映射已实现（MSVC 编链过）。
- `consumer_main_win.cpp` 已有配对/队列/呈现骨架；待真机验证 tag 顺序与
  Desc 初始化参数。

> **I11 补充（2026-12-04，B 方案）**：游戏侧不生成插值。provider 采集
> `DLSSG.Backbuffer/MVecs/Depth`，并把**真实帧**写进 `OutputReal/Interpolated`
> （否则游戏呈现未初始化资源 -> 黑屏）；**Present 钩子对同一输入帧只放行一次**，
> 第二个 present 直接丢弃 -> 游戏窗口以 1X 真实帧呈现，WGC 抓到的是原始颜色。
> 插帧与呈现都在本文件描述的消费端完成。
