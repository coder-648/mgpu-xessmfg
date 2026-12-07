# 16 UI 合成 / HUDless 重建（UI & HUDless）

## 16.1 职责与边界

让插值帧的 HUD 清晰、不重影，同时让 XeFG 拿到“没有 UI 的场景”作为插值输入。
颜色/HUDless **不整帧跨卡**：只传 UI 支撑域的干净场景 patch。

边界：不做颜色空间转换（14）、不决定 tag（17）。

## 16.2 验证版事实

### 16.2.1 三条路线（由 `ui_source` 决定）

| 值 | 含义 | 消费端处理 |
|---|---|---|
| `kUiSourceOff=0` | 无 UI | 不重建，present 直接作为 HUDless |
| `kUiSourceGame=1` | 标题自己的 UI 纹理（RGB+alpha） | mode 4：`unblend_ui` 反混合出 HUDless，插值后把 UI 合回 |
| `kUiSourceHudless=2` | 渲染卡降采样的 HUDless | 消费端先 `synth_ui = present - hudless`，再 unblend |
| `kUiSourceSynth=3` | 渲染卡全分辨率合成 UI | 当作 Game 处理（只 unblend） |
| `kUiSourcePatch=4` | 已退役（v34 改为 stream4 patch） | — |

（`mgpu_shared.h:214-245`；`085_ui_unblend.inc` 的 `ui_source_now()` 在 `020`。）

> **重写版映射**（`xm_protocol.h`）：stream 0=MV、1=depth、2=UI/patch、3=HUDless。
> `xm_producer` 的支撑域合成写 stream 2（R10，alpha=1），consumer 用 stream 2 当 patch；
> 没有验证版的 stream3/4 之分。改协议时必须同步 16/13/12 的映射表。

### 16.2.2 支撑域 patch（v34，当前设计）

- 渲染卡算 `mask = |P(backbuffer) − H(HUDless)| > 阈值`；只把 mask 内的 H 编成
  `R10G10B10A2`（alpha=1 标记“有 patch”），写 stream 4。
- `kHudlessFlagPatchPayload = 1<<0`；`kHudlessFlagDisplayReferred = 1<<1`
  （源已是显示参考，消费端跳过 LUT/局部色调）。
- 消费端：`H' = patch.a>0.5 ? patch.rgb : present(WGC)`，作为 XeFG 的 HUDLESS。
- stream 3 仍是标题 UI 平面；两条路线共享重建后的 `H'`。

### 16.2.3 数学（`085_ui_unblend.inc`）

```text
present = base*(1-a) + ui*a          （直通 alpha 合成）
base    = (present - ui*a) / (1-a)   （unblend；a→1 时无 base）
插值后： out = base_interp*(1-a) + ui*a   （UI 不参与时间插值）
```

- alpha 用真实 UI alpha（`kUiFlagUsedAlpha`）；premultiplied 由 `kUiFlagPremultiplied`
  标记；线性空间减法由 `kUiFlagLinear` 标记。
- 全不透明（a≈1）像素没有 base：用 occupancy + 邻域填充（`fill_unsupported`）。
- 稀疏：UI codec 的 tile header 直接当 occupancy mask，空 tile 不做 PQ 运算
  （`ui_occ.hlsl`）。
- 合成 gate：`kUiSynthesisGateOpen=true`（1.3.0 起 patch+mode4 是**支持**的默认），
  但发布模板 `fakerFG.ini` 里 `UiStream=0`/`UiSource=Off`，即**默认不启用 UI 流**；
  启用需显式打开（见 20.3）。
- producer 也可做全分辨率 UI synth（`synth_ui_dispatch`，`producer.cpp:3468+`）；
  消费端用 `kUiFlagDerived` 区分 mode 5/mode 4。

### 16.2.4 相关 shader / 数据

| shader | 用途 |
|---|---|
| `shaders/unblend_ui.hlsl` | mode 4：present/UI → HUDless base |
| `shaders/synth_ui.hlsl` | HUDless 源时先 synth UI（present − hudless） |
| `shaders/ui_occ.hlsl` | 由码流 tile header 生成 occupancy，跳过空 tile |
| `shaders/patch_local.hlsl` / `patch_gain.hlsl` | 支撑域局部色调/亮度对齐 |
| `shaders/patch_calib.hlsl` | 支撑域标定/校准参数 |
| `shaders/patch_lut3d.hlsl` / `patch_lut3d_fill.hlsl` / `patch_lut3d_decay.hlsl` | 3D LUT 校准/填充/衰减（显示参考） |
| `shaders/patch_local_fill.hlsl` | 支撑域空洞填充 |
| `faker_fg/shaders/render_ui.hlsl` / `render_ui_pm.hlsl` | 渲染卡 UI synth（premultiplied 变体） |
| `faker_fg/shaders/hud_copy.hlsl` / `hudless_compare.hlsl` | HUD copy / HUDless 差异（生产侧） |
| `faker_fg/shaders/hudless_to_pq.hlsl` | HUDless → PQ（显示参考） |
| `producer/shaders/synth_ui_full.hlsl` | 全分辨率 UI synth（v31） |

这些 pass 的**数学**由 `ui_unblend.h`/`ui_patch.h` 的 CPU 参考锁定；GPU 端只做同构实现。

## 16.3 失败模式

| 现象 | 原因 | 处置 |
|---|---|---|
| HUD 重影/糊 | UI 被当作场景参与插值 | 插值后 overlay UI（不从插值结果里带 UI） |
| HUD 边缘发黑 | alpha/预乘/线性空间不一致 | 标记 flags + 端到端误差 <1/255 |
| 全不透明区域闪 | 无 base 信息 | occupancy + 邻域填充 |
| patch 带宽大 | 整帧传 HUDless | 只传支撑域；空 tile mode 3 |
| 支撑域错位 | patch 与 present 尺寸/坐标系不同 | 同尺寸、同显示参考标记 |
| 菜单残影 | UI source 切换未清 ring | 换路线 = 一次重置（I5） |

## 16.4 重写方案

- 纯数学：`include/mgpu/fg/ui_unblend.h`（已有）：
  `ui_supported/unblend_ui/overlay_ui/fill_unsupported`。
- **本次新增** `include/mgpu/fg/ui_patch.h`：支撑域规则与稀疏 occupancy：
  - `patch_mask_pixel(present, hudless, threshold)` → 是否需要 patch；
  - `patch_encode(present, hudless, ...)` → 每个像素 `R10G10B10A2`（a=1/0）；
  - `hudless_compose(present, patch)` → `H'`；
  - `occupancy_from_tile_headers(TileLen/headers)` → 32×8 tile 的 mask，
    空 tile（mode 3）标记为“无 UI”，供 unblend 跳过。
- 平台层：`include/mgpu/fg/hudless_reconstruct_win.h`（接口已有）+
  `ui_unblend`/`synth_ui`/`ui_occ` 三个 CSO（构建嵌入）。
- 规则：
  1. patch 与 present **同尺寸、同色彩空间**；不一致直接放弃 patch 走 1X。
  2. 全不透明像素必须标记 invalid，由邻域/上帧填充，不得把 present 当 base。
  3. 空 tile 不参与计算（occupancy 来自码流 header，不额外扫全图）。
  4. UI 只走“插值后 overlay”，绝不把 UI 混进 MV/depth 或 H 的重建输入。

## 16.5 验收

- 离线：`unblend→overlay` 往返误差 < 1/255；全不透明返回无 base；
  邻域填充只填 invalid；patch 的 a 位与 mask 一一对应；
  sparse tile 的 occupancy 与 mode 3 完全一致。
- 真机：开 HUD 前后 `ui_pixels%` 与 `unblend_error` 达标；
  `K_drop_dup=0`；patch 字节 < 整帧 HUDless 的 10%（典型 UI 面积）。

## 16.6 当前状态

- `ui_unblend.h` + 单测已有；`HudlessReconstruct` 已接 consumer（patch→H'），
  但 HLSL 是运行时 `D3DCompile`，且 rewrite 的 patch 走 **xm stream 2（UI）**，
  不是验证版的 stream4；P3-3 要统一映射并改 CSO。
- unblend/synth/occ 的完整 GPU 路径（mode 4/5、occupancy）仍待接。

> **P3-3（2026-12-04）**：HUDless 重建走构建期 CSO；UI patch 走 xm **stream 2**
> （`XmConsumer::ui(slot)`）；`MGPU_UI_PATCH=0` 时不重建、不占 UI 短环。
