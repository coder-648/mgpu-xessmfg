# 56 · 2026-12-15 本轮总结 + CP2077 真机实验方案

> 本文件把 2026-12-14/15 这一轮的代码、数据与结论汇总，并给出 CP2077（4K DLAA、100% MV/Depth/UI、
> 重场景、自动档）的真机验证步骤。详细分段记录仍在 `55_PERF_MATRIX_PLAN.md` §8.4–8.13。

## 1. 本轮改动总览（按功能）

| 项 | 状态 | 说明 / 关键提交 |
|---|---|---|
| A. DepthFp16 | **默认开**（`MGPU_DEPTH_FP16=0` 关） | depth 按 f16 精度编码，coded 13.6→8.54 MB（3.71×），CSO `fr_encode32f16/fr_encodep32f16`；`d0c50fa2` |
| B. UI 支撑域 sparse | **默认路径** | 生产端 P/H 差分 → `synth_patch`（alpha=支撑）→ fr R10 + `UI_ALPHA_SPARSE`（空 tile 4B 头）直写共享槽；消费端解 patch + LUT + `hud.record` 重建 HUDless。CSO `fr_encode10/fr_decode10`；`c0f849ac` |
| 修 patch present 竞态 | 已修 | `record_patch_on_title_list` 优先在游戏 open list 录制；仅在消费者心跳有效时启用；消除 `device removed 0x887A002B`；`c0f849ac` |
| C. TILE_DELTA | **已放弃并回滚** | 真实帧整 tile 相同命中率 MV≈0%/DP≈0.7%，不划算；`c0f849ac` |
| H 车道（half-res HUDless） | **完整移除** | 删除 `g_h_mode/H_DIV/H_FUSED`、`hudless_down/snap_down/compose`、`h_geom_hook`、`update_h/compose`、`sl_proxy` h_fused；UI 默认协议改 `kSpCodec`；`afcdc9b9` |
| X1 UI 重建融合 | **默认开** | `hudless_final` 单 pass（Present+Patch+LUT→hud.out），LUT 重建 2→4 帧；`hud` 0.87–1.18→0.67–0.69ms；`6ccf5168` |
| X1b UI 解码融合 | **默认开** | `fr_decode10_final`（UIFMT_R10+FINAL_COMPOSE）从槽 raw 直接解+LUT+重建写 hud.out；非重建帧省一条 `ui_local` 33MB 写读；`80e4c346` |
| 双 drain 修复 | **已修（关键）** | 重复守卫 drain 后第二次 drain 会 3×Sleep(1) 且 drainfail 每帧+1：`dr 5.4→0.8–1.1ms`、`drainfail 598→0`、out 118.9→**120.0**；`47277fe2` |
| X2 WGC→R10 D3D11 直转 | opt-in，默认关 | `MGPU_COLOUR_D11=1`：D3D11 RTV/PS 写共享 R10 → D3D12 CopyResource；可用无移除，但 conv 0.2↔2.8ms 尖峰仍在、无帧率收益；`f614669c` |
| X3 PF_THREAD | 默认关 | 真实测（bat 内设置）：out 116.4/118.1、take≈6.3ms、无收益；`f614669c` |
| X4 Frame Bundle | **协议已具备** | `frames[slot]` 元数据 + 每槽单 fence（`fence_forward[slot]`/`published`），MV/DP/UI 共槽发布；无需重构；`2d098261` |
| X5 k=3 余量 | 测试通过 | 强制 k=3：out 117.24、`pres_exec 15.4–16ms`、period 25.2ms、GPU 余量 ~5–6ms；`78a58e4d` |
| X6 UI 帧内合成搬移 | **不搬** | 实测 `[ui-rec] synth+encode record cpu=54–59us/frame`，搬到 off-frame 需 66MB 快照拷+状态环，ROI 极低；`c40176cc` |

其它回归：H 车道移除后 `03_fr_100`（packed 非直写）out ~101；`09_fr_direct_100` out ~114；`10_fr_direct_patch` 为本轮主配置。

## 2. 复现台最终实测（4K / 100% MV+Depth / UI sparse）

44s `10_fr_direct_patch`（X1/X1b + 双 drain 修复后，k=2，源 60Hz，HUDless 合成 UI 块≈12% 支撑）：

| 窗口 | out/s | batch/s | in_hz | drainfail | pairmiss |
|---|---|---|---|---|---|
| 10s | 115.98 | 59.6 | 59.99 | 0 | 0 |
| 20s | 119.99 | 60.3 | 59.98 | 0 | 0 |
| 30s | **120.00** | 60.7 | 60.01 | 0 | 0 |
| 40s | 119.62 | 60.1 | 59.99 | 0 | 0 |

- 末三窗中位 **119.99/s ≈ 60×2 上限 100%**（out_in 119.9）；`period 16.68ms`、`prep 0.11–0.14ms`、`submit 0.73–0.85ms`、`dr 1.1–2.3ms`
- 线上字节（1Hz）：MV **10.66MB**（2.97×）/ Depth **8.54MB**（3.71×）/ UI **0.14MB**（219×，纯色块场景上限值）
- 0 设备移除、no `starve`、`pairmiss=0`、`drainfail=0`

## 3. 当前环境开关（默认值/建议值）

**通用/复现台**：`MGPU_FR_CODEC=1`、`MGPU_MV_IMPL=fr_direct`、`MGPU_DP_IMPL=fr_direct`、`MGPU_UI_PROTO=codec`、
`MGPU_UI_IMPL=fr_direct`、`MGPU_MV_SCALE_PCT=100`、`MGPU_DEPTH_FP16=1`、`MGPU_COLOUR_DIRECT_SRV=1`、
`MGPU_PF_THREAD=0`、`MGPU_COLOUR_D11=0`、`MGPU_LUT_EVERY=4`。
**已删除/不再使用**：`MGPU_H_MODE`、`MGPU_H_DIV`、`MGPU_H_FUSED`、`MGPU_FR_DELTA`。
**按需 A/B（默认关）**：`MGPU_MARKER_READ`（`wgc_capture_win.cpp` 实现，真机 `pairmiss` 排查时与生产端 `MGPU_MARKER=1` 成对开启）。

## 4. CP2077 真机实验方案（4K DLAA / 100% MV+Depth / UI / 重场景 / 自动档）

### 4.1 目标与假设
- 验证内容：在真实游戏重场景下，`fr_direct` 100% MV/Depth + UI 支撑域 sparse + DepthFp16 +
  X1/X1b 融合 UI 重建，配合 WGC 颜色，能否达到 **k 自动档**下的目标输出（源帧率 × k），且画面无 UI 接缝/拖影/花屏、
  无设备移除、无 `pairmiss/drainfail/starve`。
- 真机与复现台差异（重点观察）：
  1) 颜色来自 WGC（真实后处理 + HDR 链）；UI 支撑域来自 SL HUDless 快照（`sl_proxy` 把 HUDless 转 R10 PQ）；
  2) 重场景原生帧率可能只有 ~30fps → k 自动档应选 3~4 才能到 120（参考 53 §3：旧真机 k=4 × ~30 = 120）；
  3) 配对：优先用 `frames[slot].frame_key`/时间戳（本次 `prod_2077` 默认 `MGPU_MARKER=0`、`cons_2077` 默认
     `MGPU_MARKER_READ=0`）；若 `pairmiss` 高，再做 A/B 把两端改成 `MGPU_MARKER=1` / `MGPU_MARKER_READ=1`
     （`MGPU_WGC_LAGMARK=1`）。

### 4.2 部署前检查
1. `01_build.bat`（或 cmake Release 全量）+ `02_deploy.bat`：保证游戏 `bind` 里
   `fakerFG.dll`（同时是 `dxgi.dll`/`nvngx_dlssg.dll` 别名）、`xess_mfg_producer.dll`、
   `shaders\*.cso`（含 `fr_encode10/fr_decode10/fr_decode10_final/fr_encode32f16/hudless_final`）为最新；
   备份在 `E:\mgpu_trackb_testackup\game`（`06_restore.bat` 可回滚）。
2. 确认 `E:\mgpu_trackb_testin\mgpu_vrr_host.exe` 是最新构建；
3. 确认没有残留 `mgpu_vrr_host.exe`/`Cyberpunk2077.exe`；
4. 显示器/系统 HDR 状态固定（与 `MGPU_HDR` 一致；实验记录里写清 HDR 开/关），关闭 RTSS 等第三方 overlay
   （会破坏独立翻转/WGC 节奏）。

### 4.3 启动与操作
1. 运行 `E:\mgpu_trackb_test\prod_2077.bat`（设置生产端 env 并启动游戏）：
   `MGPU_TRANSPORT=codec / CODEC=1 / UI_PATCH=1 / FR_CODEC=1 / MV_IMPL=fr_direct / DP_IMPL=fr_direct /
   UI_PROTO=codec / UI_IMPL=fr_direct / MV_SCALE_PCT=100 / UI_SPARSE=1 / DEPTH_FP16=1 / PACE=1 /
   PACE_HEADROOM=0 / CREDIT=1 / XM_SLOTS=16 / MARKER=0 / DEV_D3DCOMPILE=0`。
2. 游戏设置：**分辨率 3840×2160 全屏/无边框、DLSS DLAA（无超分缩放，保证 100% 原生分辨率）、
   DLSS Frame Generation = ON**（HDR 保持与系统一致）。
3. 载入重场景存档（建议：**夜之城 市中心/公司广场 夜晚或雨天，NPC/车流多、霓虹反射重**），
   等 2~3 秒稳定后开始记录：
   - 段 A：V 站立不动、镜头缓慢平移/旋转 15s（看 UI 接缝/拖影）；
   - 段 B：快速转动视角 + 走动 15s（看运动矢量与动态 UI）；
   - 段 C：回静止/菜单切换 5s（看 1X↔FG 切换是否卡死/重影）。
4. 运行 `E:\mgpu_trackb_test\cons_2077.bat`（`mgpu_vrr_host.exe`，`MGPU_HOST_SOURCE=game`，
   `MGPU_GAME_EXE=Cyberpunk2077.exe`，`HOST_FG=1/MV=1`，`HOST_FG_K=0` 自动档，`PF_THREAD=0`，
   `COLOUR_DIRECT_SRV=1`，`COLOUR_D11=0`，`LUT_EVERY=4`，`PF_DEPTH=1`，`PREFETCH=1`，其余同 cons_base）。
   观察 OSD/画面后记录 ≥60s；关游戏/消费者后收日志（`logs\game2077\`：`game2077_consumer.log`、
   `xess_mfg_producer.log`、`perf_consumer.csv`、`perf_stage.csv`、`env_prod/cons_2077.txt`）。

### 4.4 记录与判据
- 性能：逐秒 `[perf] 10s batch=… out=… k=… in=… present=… prep=… submit=… idle=… acq=… starve=… drainfail=… pairmiss=…`
  与 `[host] loop:`、`[host] rate=… out_decl=…/out_meas=… band=[..] k=…`；目标：`out ≈ k × in` 且 `out_in` 贴近面板/帧率上限，
  `starve=0`、`pairmiss=0`、`drainfail` 持续为 0 或极低，0 设备移除。
- 字节与 lane：`[fr] coded mv/depth/ui … MB/frame`、`[host] plan: mv(..L5) dp(..L5) ui(..L5)` 与 `[rx] streams` 三行一致；
  100% 时 MV ≈ 10–13MB、Depth ≈ 8–10MB（Fp16），UI 按支撑面积（约 0.5–5MB）。
- 稳定性：`[wgc] marker decode`（若开启 marker）、`[host] pub stall/ring starve` 次数、`DEVICE REMOVED` 0 次、
  `[fr-job] fail=0`；CPU/GPU 分段：`enc_mv/dp`（渲染卡 ~1ms 级）、`conv/hud/pres_exec`（显示卡）。
- 画面：重点看 UI 区域：半透明 UI 背后 HUDless 边缘是否接缝、LUT 映射亮度是否一致、
  转视角时 UI 是否拖影/闪烁、菜单进出是否 1X 正常、是否花屏/黑帧。
- 失败决策树：
  - `pairmiss` 持续增长 → 试 `MGPU_MARKER=1`+`MGPU_MARKER_READ=1`（`MGPU_WGC_LAGMARK=1`），或检查 SL 快照/frame_key；
  - UI 不出现 / 无 `coded ui` → 查 HUDless 是否进入 producer（`patch: P+H ready`、`kFrameHasUi`、`MGPU_UI_IMPL=fr_direct`）；
  - `device removed` → 记录 `prod_console.log`/`game2077_consumer.log` + DRED/看门狗行，回退 `MGPU_DEPTH_FP16=0`/`MGPU_UI_IMPL=legacy`/`MGPU_TRANSPORT_MODE` 做二分；
  - k 自动档上不去/过低 → 看 `[host] rate` 的 `in` 与 `out_decl`，参考 53 §3 用 `MGPU_HOST_FG_K=4` 固定档对照；
  - 颜色不匹配/发灰 → 确认 `MGPU_HDR` 与系统一致，`MGPU_COLOUR_DIRECT_SRV=1`；必要时回退 `MGPU_COLOUR_D11=0`（默认已 0）。

### 4.5 A/B 变体（一次只改一项，每项 ≥44s 重场景同段）
| 变体 | 环境改动 | 关注 |
|---|---|---|
| 基线（本轮推荐） | `prod_2077/cons_2077` 默认 | out/k/in、pairmiss、drainfail、画面 |
| DepthFp16 关 | `MGPU_DEPTH_FP16=0`（两端） | depth 字节/encode、画质 |
| X2 颜色 D3D11 直转 | `MGPU_COLOUR_D11=1`（cons） | conv/dr、颜色准确性 |
| LUT 频率 | `MGPU_LUT_EVERY=2/8`（cons 与 host 同步；`MGPU_LUT_EVERY` 同一变量） | hud GPU、UI 亮度跟随 |
| 固定 k 对照 | `MGPU_HOST_FG_K=3/4`（cons，改 auto） | 重场景 out/延迟（参考 53 §3 k=4） |
| UI legacy 回退 | `MGPU_UI_IMPL=legacy`（两端） | 若 fr UI 有异常时二分 |

### 4.6 真机禁区/提醒
- 不要设置已删除的 `MGPU_H_MODE` / `MGPU_H_DIV` / `MGPU_H_FUSED`；UI 流默认就是支撑域 codec。
- 不要把从 WSL 的 `env VAR=...` 传给 Windows 进程（不生效）；一律写进 bat 或 `set` 后再起进程。
- 真机若用 `MGPU_FR_CODEC=d` 只开 depth，界面会走 legacy UI/缺 MV fr；本实验固定 `=1` 并显式 `*_IMPL=fr_direct`。
- 关消费者前让游戏保持在场景内，避免 `pub stall`/credit 误判；`06_restore.bat` 可恢复游戏原文件。

### 4.7 2026-12-15 真机第二跑后的更正（最新口径）
- **模型**：多帧 3x/4x 当前定版 = `MGPU_MFG_PORT=1` 的 **ported MFG model 15→16 + 100% MV/Depth**（画质最好）；
  早期文档“keep2x 更好”的结论已过期（`docs/findings/MFG.md` §7.4 已加更正），不要再关 `MGPU_MFG_PORT`。
- **配对**：`prod_2077` / `cons_2077` 现在默认 `MGPU_MARKER=1` / `MGPU_MARKER_READ=1` / `MGPU_WGC_LAGMARK=1`；
  第一/二跑实际是 `MARKER=0` 的时间戳回退配对（`[wgc] marker decode ok=0`），不能算 marker 精准配对。
- **输出口径**：`[perf] out=` / `out_meas` 已改为实测上屏帧率（ΔPresentCount/Δt），名义值看 `out_decl`/`decl=`。

---

> 后续：2026-12-16 的 1X 纯显示/全程 120Hz、k 换档守卫、v1/v2 配对与复现台结果见 [`57_ROUND_SUMMARY_2026-12-16.md`](57_ROUND_SUMMARY_2026-12-16.md)。
