# 14 颜色处理链路（Colour）

## 14.1 职责与边界

把**显示卡上抓到的游戏窗口颜色**变成 XeFG 能接受的颜色输入，并保证：
SDR/HDR 正确、与 HUDless/UI 同一色彩空间、marker 区域被修复、UI patch 可对齐。

边界：不做跨卡颜色传输（成本必须项）；不做 HUDless 重建（16）。

## 14.2 验证版事实

- 颜色来源：**WGC 抓游戏窗口**（`030_devices_capture_fg.inc:296-455`）；
  capture pool 请求 `R16G16B16A16_FLOAT`（scRGB）：
  `statics->CreateFreeThreaded(..., DirectXPixelFormat_R16G16B16A16Float, ...)`
  （`030:363`）。`--capture-monitor` 可抓显示器（避免窗口/链高度差一行）。
- 两条消费者路径：
  1. **XeFG presenter（发布路径）**：WGC FP16 → D3D11 FP16 sink（NT handle）→
     D3D12 本地视图 → 直接 tag，**不做逐像素转换**；SDR/HDR 都由库按 scRGB 处理。
  2. **warp/fallback**：`run_frame_warp` 用 convert pass 把 WGC 帧写到
     `R10G10B10A2_UNORM` 目标；`conv_constants` 的 `cc[1]=g_colour_mode`
     选择 0=HDR10+2020 / 1=HDR10 / 2=SDR / 3=已是 PQ（不再编码）（`100:40-51`）。
- sink：`060_frame_io.inc:20-64`
  - `colour_sink_format()`：遗留 `--fg-colour shared` 时为 `R10G10B10A2_UNORM`；
    发布路径该 flag 恒 false，实际始终是 `R16G16B16A16_FLOAT`（WGC scRGB）；
  - D3D11 texture 带 `SHARED_NTHANDLE | SHARED_KEYEDMUTEX`（D3D11 要求成对），
    D3D12 侧 `OpenSharedHandle`；keyed mutex 只由 D3D11 侧取/放，D3D12 用 fence 排序。
- 转换：`100_convert_warp.inc` + `050_shaders.inc` 的 convert pass；
  输入 BGRA8/scRGB → 目标格式；HDR10 走 PQ，SDR 走 sRGB→线性。
- 修复：颜色帧四角 marker 必须在本帧 convert 里用内侧邻居补掉
  （`115_marker.inc:656-672` 的 `lock_marker_repair_allowed`；1X 里盲填，否则白点）。
- 历史：v22 曾把 colour 放 stream0 跨卡；v31 退役，**colour 恒走 WGC**
  （`mgpu_shared.h:98-119`）。`--fg-colour shared` 仍被解析，但 producer 从 v31 起
  `g_want_colour_session=false`、stream 0 不布局（`producer.cpp:322-323, 4188-4191`），
  所以它是**遗留 A/B/死路径**，发布版只有 WGC。

### 14.2.1 重写版事实（mgpu_xessmfg）

- `src/transport/wgc_capture_win.cpp:47,94`：WGC pool 用 **B8G8R8A8_UNORM**（不是 FP16）。
- `include/mgpu/fg/colour_bridge_win.h`：D3D11 BGRA8 共享纹理（NT handle + keyed mutex）
  → D3D12 SRV → compute pass → `R10G10B10A2_UNORM` sink；SDR 写 sRGB 编码，HDR 写 PQ。
- `consumer_main_win.cpp` 把 `colour.sink` 作为 HUDless/backbuffer 的颜色源。
- 因此**重写版发布路径 = WGC BGRA8 → R10**；FP16 scRGB 路径只保留在验证版/参考实现。

### 14.2.2 两条路径的差异（必须知道）

| 项 | 验证版 | 重写版 |
|---|---|---|
| WGC pool 格式 | `R16G16B16A16_FLOAT` (scRGB) | `B8G8R8A8_UNORM` |
| XeFG 颜色输入 | FP16（presenter）/ R10（warp） | `R10G10B10A2_UNORM` |
| 转换 | presenter 直拷；warp 有 convert | 始终一个 compute pass（BGRA8→R10） |
| 风险 | HDR 由库处理 | SDR 走 sRGB 编码 + 10bit 量化；HDR 走 PQ |

> 两个版本都能成立，但**不能混用格式假设**：WGC 是 BGRA8 时按 FP16 直拷会黑屏/花屏；
> WGC 是 FP16 时按 BGRA8 转换会读错。重写的唯一路径是 BGRA8→R10（见 14.5）。

## 14.3 色彩空间与格式决策

| 场景/路径 | 输入 | 目标格式 | 传递函数 | 备注 |
|---|---|---|---|---|
| 重写版（发布） | WGC BGRA8 | `R10G10B10A2_UNORM` | SDR=sRGB / HDR=PQ | ColourBridge compute pass |
| 验证版 presenter | WGC FP16 scRGB | `R16G16B16A16_FLOAT` | 库按 scRGB | 1:1 CopyResource |
| 验证版 warp/fallback | WGC FP16 scRGB | `R10G10B10A2_UNORM` | `g_colour_mode` 0/1/2 | convert pass |
| legacy `--fg-colour shared` | producer stream0（已不发布） | `R10G10B10A2_UNORM` | 已是 PQ | **死路径**，仅保留解析 |

> `colour_pipeline.h` 的 BGRA8→线性参考正是**重写版**的数学；验证版的 WGC 是 FP16，
> 不要拿 FP16 的假设去读 BGRA8，反之亦然。

规则：

1. **颜色格式只有一个决策点**：重写版固定 `R10G10B10A2`；验证版按 `colour_sink_format`。
2. BGRA8→线性必须用 sRGB 传递函数（不是 gamma 2.2）；HDR 用 PQ（ST2084）。
3. marker 修复在**同一 pass/同一帧**完成，不能等到下帧。
4. UI/HUDless 必须与该帧颜色同空间；patch 用 `kHudlessFlagDisplayReferred`
   标记“已是显示参考”，可跳过 LUT。
5. 不做“消费者直读共享环 colour”（环里没有 colour）。

## 14.4 失败模式

| 现象 | 原因 | 处置 |
|---|---|---|
| 画面发灰/过亮 | sRGB 当线性或反之 | 传递函数单测 + 端到端均值核对 |
| HDR 高光被裁 | HDR 源走了 8-bit 量化 | 重写版必须 PQ→R10；HDR 时 `mode=1` |
| 四角白点/闪烁 | marker 未修复 | 每帧修复；1X 盲填 |
| 颜色与 UI 有缝 | UI patch 与颜色空间不一致 | patch 标记 display-referred / 同空间 |
| 黑帧/花屏 | WGC 格式与 bridge 源格式不一致 | 校验 capture format = bridge 源格式（重写=B8G8R8A8） |
| overlay 被抓进画面 | 未排除捕获 | `WDA_EXCLUDEFROMCAPTURE`（`020:12-22`） |


## 14.5 重写方案

- 纯逻辑：`include/mgpu/fg/colour_pipeline.h`（已有）——
  `srgb_to_linear/linear_to_srgb`、`linear_to_pq/pq_to_linear`、
  `convert_bgra8_to_linear`、`pack_r10g10b10a2`、`pick_transport_format`。
- 平台层：`include/mgpu/fg/colour_bridge_win.h`（已有接口）：
  D3D11 BGRA8 sink（NT handle + keyed mutex）→ D3D12 SRV →
  **compute pass → `R10G10B10A2_UNORM` sink**；WGC 帧与 sink 尺寸/格式必须匹配。
- 规则：颜色 sink 只由**一个**模块创建/写；其它模块只读本地纹理句柄；
  HUDless/backbuffer 都从该 sink 取（或从 patch 重建）。

## 14.6 验收

- 离线：sRGB/PQ 往返误差 < 1e-4；BGRA 红→线性 1.0；R10 量化误差 ≤ 1/1023；
  格式选择表全命中（`test_fg_reference.cpp`）。
- 真机：SDR 下 `wgc_mean` 与 HUDless 均值差 < 2%；HDR 下 PQ 单调；
  四角无白点；`colour_copy` 成本在预算内。

## 14.7 当前状态

- 参考实现与单测已完成；`ColourBridge` 已接 consumer，但 HLSL 是**运行时 `D3DCompile`**，
  不是构建期 CSO；P3-1 要改为嵌入 CSO（去掉 d3dcompiler 依赖）。
- 待补：marker 修复 pass（当前未在重写颜色桥里实现）、WGC 抓取参数 A/B 记录。
- 待补：marker 修复 pass 与 WGC 抓取参数的 A/B 记录（`--wgc-minint/--pool`）。

> **P3-1（2026-12-04）**：颜色 pass 改为**构建期 CSO**（`shaders/colour_convert.cso`，
> `shader_cso.h` 加载）；发布路径不再 `D3DCompile`。SDR/HDR 两路语义不变（14.3）。
