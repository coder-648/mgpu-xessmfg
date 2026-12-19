# 路线 B：把 FG 层交给 OptiScaler + MFG-Unlocker 插件（完整规划）

日期：2026-12-08　状态：**已被路线 A 取代，仅作备选留存**
> **决策更新（2026-12-08）**：主线改为 **路线 A**（保留我们的宿主/三态/传输，把呈现层改成与
> MFG-Unlocker 同构，让其 `sdk_pacing` 原样编入）——见
> [`ROUTE_A_MFG_NATIVE_COMPAT_PLAN.md`](./ROUTE_A_MFG_NATIVE_COMPAT_PLAN.md)。
> 本文保留，是因为若路线 A 的 desc 路线/native hook 在某台机器上不成立，仍可走"外部托管 OptiScaler"。
基线：提交 `9a437289` 之后 + flip queue 自研移植（`flip_queue_win.cpp` 等，作为回退保留）
上游：`third_party/MFG-Unlocker-main` = **V1.7.3**；`third_party/OptiScaler-master` = 参考实现 + `plugin_sdk/`

---

## 0. 为什么选 B（以及它的代价，先讲清）

**动机**：
1. **兼容性**：flip queue / `NativeBuffersScope` / `latency_pacing` / `dispoll` / AMD meter / NVIDIA metering
   是一个**整体**（native Present+Pace 双 hook + 栈帧协议 + owner 生命周期 + 抬链容量）。
   我们只搬算法、接在自己的 thunk hook 上，就得自己重建批身份（今天真机已经踩到：thunk 只有一个
   返回地址 0x220A57、批首那张解析不出 burst、链 >4 buffers 直接 DEVICE_REMOVED）。
2. **可追上游**：B 之后我们是"配置 + 少量注入代码"，上游发版只需替换
   `OptiScaler.dll` / `MFGUnlocker.dll`，回归脚本跑一遍即可；不需要重新移植 4000 行时序代码。

**代价（必须接受或对冲）**：
- **XeFG 出帧的进程/GPU 变了**：OptiScaler 的 `FGOutput=xefg` 在**它被注入的进程**里跑 XeFG，
  即默认落在**渲染卡（3080 Ti）**。这会丢掉本项目"渲染 3080 Ti + 插帧 6750 GRE"的双卡价值。
- 对冲方案 = 里程碑 **P2**：把 OptiScaler 注入到**我们自己的 consumer 进程**，让 consumer 扮演
  "支持 DLSS-G 的游戏"（我们已经有 `fakerFG` 的 NGX/Streamline 注入面可复用），XeFG 仍在 AMD 上跑。
  这条路要先把 P1（游戏内）跑通、把配置基线固化成模板，再做 P2。

---

## 1. 目标 / 非目标

**目标**
1. 用**上游原版**的 OptiScaler + MFG-Unlocker 插件承载 FG 与呈现节奏；我们的代码不再实现 pacing。
2. 产出可复现的**配置基线**（OptiScaler.ini / RTXMFG-Universal.json / env）与**一键回归脚本**。
3. 建立**追上游流程**：换 DLL → 跑 3 个脚本 → 看 6 个指标 → 通过/回滚。
4. （P2）保留双卡：XeFG 仍然跑在显示卡（RX 6750 GRE）。

**非目标**
- 不再维护自研 pacing（`flip_queue_win.cpp` / `MeterPace` / `flip_buffer_clock`）为**主线**；
  它们降级为**回退**（`MGPU_FLIP_QUEUE=0` 时仍可用），并保留单测。
- 不改上游代码（只配置 + 必要的注入/转发代码）。

---

## 2. 关键事实（已核实，避免下个对话重查）

| 事实 | 出处 |
|---|---|
| MFG-Unlocker 是 **OptiScaler 插件**（`MFGUnlocker.asi` 放 `OptiScaler\plugins`，`LoadAsiPlugins=true`） | `third_party/MFG-Unlocker-main/docs/optiscaler.md` |
| 插件通过 **`plugin_sdk/optiscaler_plugin.h`**（纯 C，`OptiPluginInit` + `RegisterProvider`）注册为 FG provider | `third_party/OptiScaler-master/plugin_sdk/` |
| `FGOutput=xefg` 需要 `libxess_fg.dll` + `libxell.dll`；`FGInput` 可为 `dlssg/nvngxfg/fsrfg/upscaler/fsrfg30/xefg` | `OptiScaler.ini [FrameGen]` |
| `[XeFG] InterpolationCount`(1=2X/2=3X/3=4X)、`DynamicMFG`、`FramerateTargetDMFG`、`FTInput`(0=Input/1=Present 间隔/2=只能 XeFG) | `OptiScaler.ini [XeFG]` |
| MFG-Unlocker 的 pacing 只在**它自己 hook 的 native Present/Pace** 上工作（`MH_CreateHook` 0x21F730/0x21EE30） | `source/native/xess/sdk_pacing.cpp:3480` |
| 我们的 consumer 目前走 **handover 路线**（`pApplicationSwapChain`，`swapchain_desc=nullptr`），链 >4 buffers 会 DEVICE_REMOVED | `vrr_host_win.cpp:1066`；2026-12-08 实测 |
| 我们今天部署的游戏侧是 **fakerFG.dll** 伪装 `dxgi.dll`/`nvngx_dlssg.dll` | `templates/02_deploy.bat.in` |

---

## 3. 两种落地形态（先 P1 后 P2）

### P1（B1）游戏内 OptiScaler —— "上游全套 + 单卡出帧"

```
Cyberpunk2077.exe
  └ dxgi.dll            = OptiScaler.dll（或上游 nightly 的 dxgi proxy）
    OptiScaler.ini      FGInput=upscaler   FGOutput=xefg   [XeFG] InterpolationCount=2
    OptiScaler\plugins\MFGUnlocker.asi     （LoadAsiPlugins=true）
    libxess_fg.dll / libxell.dll            （XeFG 运行时，3.0.2）
```
- XeFG 跑在 **3080 Ti**（游戏进程）；flip queue / native buffers / latency pacing 全部是上游原样。
- 我们的 `mgpu_vrr_host` / `mgpu_consumer` **不参与**，`xess_mfg_producer.dll` 也不需要。
- **验收**：OptiScaler 日志出现 `flip_queue_config enabled=true`、`native_buffers`、`flip_queue_latency`；
  游戏内 3X 输出 ≈ 116 fps 且体感平滑；CP2077 不崩。

### P2（B2）consumer 内托管 OptiScaler —— "上游全套 + 双卡"

```
mgpu_consumer.exe（我们，AMD 6750 GRE）
  ├ 采集：WGC 取游戏窗口颜色 + xm 环取 MV/Depth（现状不变）
  ├ dxgi.dll（旁置）= OptiScaler + MFGUnlocker.asi   ← 与 P1 同一套 DLL/ini
  ├ 我们扮演"支持 DLSS-G 的游戏"：
  │    · 调用 Streamline（sl.dlss_g）或 NVNGX DLSS-G 接口，把 colour/MV/depth 交出去
  │    · 复用 fakerFG 的注入面：ngx_exports_win.cpp / sl_proxy_win.cpp / dlssg_provider_win.cpp
  └ OptiScaler 用它自己的 XeFG 输出 + MFGUnlocker pacing，在 **AMD** 上出帧并 Present
```
- 我们保留的只有 **transport（WGC + MV/Depth 跨卡环）** 与"伪 NGX/Streamline 外观"。
- 难点：OptiScaler 的 FG 输入必须有"看起来像游戏"的调用方（DLSS SR 或 DLSS-G/Streamline）；
  我们的 consumer 现在直接调 XeFG API，OptiScaler 看不到，所以必须先做 S2 spike（见 §5）。

### 选型结论
- **P1 必做**（1–2 天），它是"上游语义在本机成立"的证明，也是配置基线的来源。
- **P2 才是产品目标**（2–3 周），保留双卡；若 P2 的 spike 判定不可行，则退回 P1 + 双卡只做"显示/覆盖层"。

---

## 4. 组件归属矩阵（B 之后）

| 职责 | 现状（自研） | P1（游戏内） | P2（consumer 内） |
|---|---|---|---|
| 交换链创建 / 呈现 | `mgpu_vrr_host`（handover 路线） | **OptiScaler** | **OptiScaler** |
| 帧生成（XeFG） | 我们调 `libxess_fg` | **OptiScaler + MFGUnlocker** | 同左（进程是我们的） |
| 呈现节奏 / flip queue | `flip_queue_win.cpp`（自研移植） | **MFGUnlocker `sdk_pacing`** | 同左 |
| 抬 native buffers | 无（>4 掉设备） | **`NativeBuffersScope`** | 同左 |
| 低延迟 pacing（XeLL/Reflex sleep 点） | 无 | **`latency_pacing`**（OptiScaler 路由有 XeLL） | 需要我们在 consumer 里提供 sleep 点 |
| 颜色采集 | WGC | 游戏自己 | **我们（不变）** |
| MV/Depth | xm 环（跨卡） | 游戏自己 | **我们（不变）** |
| HUDless / UI | 我们处理 | OptiScaler | OptiScaler（我们只提供 colour） |
| VRR / 帧上限 | 我们的 producer limiter + host cap | OptiScaler `FramerateLimit` / `DynamicMFG` | 同左；我们的 cap 仍可留作外层 |
| HDR | 我们（R10G10B10A2 + PQ） | OptiScaler `[XeFG] Hdr10Flag` | 我们出 HDR 纹理给 OptiScaler |


---

## 5. Spike（每个不超过半天，先做再排期）

### S1：P1 是否能一键跑通（必做，0.5 天）
1. `06_restore.bat` 还原游戏目录（清掉 fakerFG 的 dxgi/nvngx 伪装）。
2. OptiScaler（≥ nightly-20261122，或 dashdogy 的 build）：`OptiScaler.dll` → 改名 `dxgi.dll` 放游戏目录；
   带 `OptiScaler.ini`；`OptiScaler\plugins\MFGUnlocker.asi`（V1.7.3 的 `MFGUnlocker.dll` 改名）；
   `libxess_fg.dll`/`libxell.dll`（3.0.2）放游戏目录。
3. `OptiScaler.ini`：`[Plugins] LoadAsiPlugins=true`；`[FrameGen] FGInput=upscaler, FGOutput=xefg`；
   `[XeFG] InterpolationCount=2`（3X）。
4. 起游戏 → 开 DLSS SR → 看 `OptiScaler.log` / `RTXMFG-*.log`：
   `flip_queue_config`、`native_buffers`、`flip_queue_latency`、`amd_flip_meter`。

**Pass**：3X 生效（输出≈116fps）、flip queue 打开、无崩溃。
**Fail 处理**：`FGInput=upscaler` 不被接受 → 改 `FGInput=dlssg`（游戏先开 DLSS FG 再被替换）。

### S2：P2 的"consumer 扮演 DLSS-G 游戏"是否可行（1–2 天）
1. 把 `OptiScaler.dll`(dxgi) + ini + `MFGUnlocker.asi` 放到 `bin\`（consumer 目录）。
2. 跑现有 `mgpu_vrr_host`（自带链 + XeFG）与 `mgpu_consumer_v3`，看 OptiScaler 是否 attach、
   它报告的 `FGInput` 是什么（预期 `nofg`，因为我们没调 NGX/Streamline）。
3. 最小实验：在 consumer 里**只**调用 Streamline 的 `sl::dlssgSetOptions/sl::dlssgGetState`
   （或复用 `fakerFG` 的 `dlssg_provider_win.cpp` 伪 NGX），看 OptiScaler 是否进入 `dlssg` 输入。

**Pass**：OptiScaler 在 consumer 进程里 attach 且 `FGInput != nofg`。
**Fail**：确认必须走"fakerFG 的 NGX 面搬到 consumer"这条大改（估 2–3 周），或退回 P1。

---

## 6. 分阶段任务（可直接当 TODO）

### P0 准备（0.5 天）
- [ ] `02_deploy.bat` 增加路线开关（`self` = 现状 / `opti` = P1）：两套部署互斥，`06_restore` 都能还原。
- [ ] 新增 `11_route_b_deploy.bat`：拷 OptiScaler(dxgi)+ini+plugins+`libxess_fg/libxell`，写基线 ini。
- [ ] 新增 `12_route_b_check.bat`：抓 OptiScaler/MFGUnlocker 日志关键行 + 输出 PASS/CHECK（仿 `99_check_flipq.bat`）。

### P1 游戏内打通（1–2 天）
- [ ] S1 通过；ini 固化为模板 `templates/OptiScaler.route-b.ini.in`（每个键写清为什么）。
- [ ] 记录基线：`flip_queue_config/native_buffers/flip_queue_latency/amd_flip_meter` 行 + 输出 fps/dup-gap。
- [ ] 与现状对照：`96c`（我们 flip queue）vs P1（上游），同场景同存档，各 60s。
- [ ] 结论写进 `docs/findings/ROUTE_B_P1_RESULTS.md`（含"自研 flip queue 是否保留作回退"）。

### P2 consumer 托管（2–3 周，取决于 S2）
- [ ] 在 consumer 里实现"伪 DLSS-G 调用面"（优先复用 `fakerFG` 的 `ngx_exports_win.cpp` /
      `sl_proxy_win.cpp` / `dlssg_provider_win.cpp`），把 colour/MV/depth 作为 DLSS-G 输入交出去。
- [ ] consumer 不再直接初始化 `libxess_fg`（交 OptiScaler）；`vrr_host` 的 FG 分支停用。
- [ ] HDR/颜色：consumer 输出 R10G10B10A2 PQ 给 OptiScaler（`[XeFG] Hdr10Flag` 决定谁处理）。
- [ ] 低延迟：在 consumer 帧循环里提供 sleep 点（OptiScaler `latency_pacing` 需要 game-thread 睡眠点）。
- [ ] VRR：外层保留我们的 cap（116）避免 oversupply；OptiScaler `FramerateLimit` 只作内层。

### P3 收尾（1 周）
- [ ] 退役：`MeterPace`/`flip_buffer_clock`/`flip_queue_win` 降级为 env 回退（默认关），文档标注"回退用"。
- [ ] 更新 `NOTICE`（OptiScaler 是 GPL-3.0：分发需连带源码/许可；自用则记录来源）。
- [ ] `00_README` 新增"路线 B"章节 + 一键脚本索引。

---

## 7. 验收指标（每次回归都看这 6 条）

| 指标 | 从哪看 | 期望 |
|---|---|---|
| 输出帧率 | OptiScaler OSD / `[host] rate=` | ≈116（3X，面板 120） |
| 呈现间隔抖动 | OptiScaler OSD frame time；或 `pacing_diag` CSV | p99/p50 < 1.15 |
| flip queue 生效 | `RTXMFG` 日志 `flip_queue_config enabled=true` | 必须 |
| native buffers | `native_buffers` 行 | ≥8（P1）/ 视 P2 链而定 |
| 延迟 | `flip_queue_latency` / 菜单 latency 读数 | 1X/菜单不抬；有批时抬到 capacity |
| 崩溃/掉设备 | 日志 | 0 |

---

## 8. 追上游更新的固定流程

1. 替换 `OptiScaler.dll`（同名）+ `MFGUnlocker.dll`→`.asi`；保留我们的 ini 模板（diff 上游新键 → 人工决定）。
2. 跑 `11_route_b_deploy.bat` → `03e_run_game_auto.bat` → 60s → `12_route_b_check.bat`。
3. 6 条指标任一不过 → `06_restore.bat` + 回退上一对 DLL（`backup\optiscaler\<version>\`）。
4. 记录到 `docs/findings/ROUTE_B_UPSTREAM.md`（版本、日期、diff、结论）。

---

## 9. 风险登记

| 风险 | 影响 | 缓解 |
|---|---|---|
| **双卡价值丢失**（P1） | XeFG 在 3080 Ti | P2；P1 只作兼容性基线与回退 |
| OptiScaler 是 GPL-3.0 | 分发合规 | 自用不分发；分发则整包源码 + 许可（本仓已 GPL-3.0） |
| OptiScaler 需要"游戏"上下文 | P2 可能不可行 | S2 先判定；不行退回 P1 或路线 A（自研 pacing + desc 路线） |
| 失去 pacing 控制权 | VRR 行为受上游限制 | 外层保留 cap（116）+ 只把 OptiScaler 当内层 |
| HDR/色彩 | 花屏/发灰 | P1 用 `[XeFG] Hdr10Flag`；P2 明确 PQ 纹理交接 |
| 版本漂移 | 插件 API 变化 | `optiscaler_plugin.h` 只追加字段（官方承诺），只读 `size`/`OPTI_API_HAS` |

---

## 10. 下一个对话的启动方式（可直接粘贴）

> 继续路线 B（OptiScaler + MFG-Unlocker 插件）。先按 `docs/design/ROUTE_B_OPTISCALER_MFGUNLOCKER_PLAN.md`
> 的 **S1** 把游戏内 P1 跑通：`06_restore` → 部署 OptiScaler(dxgi)+`MFGUnlocker.asi`+`libxess_fg/libxell`
> → ini（`FGInput=upscaler, FGOutput=xefg, InterpolationCount=2, LoadAsiPlugins=true`）→ 起游戏进场景
> → 抓 `flip_queue_config/native_buffers/flip_queue_latency` 三行 + 输出 fps，判定 PASS/FAIL 并写进
> `docs/findings/ROUTE_B_P1_RESULTS.md`。需要脚本就按 P0 两个模板（`11_route_b_deploy` / `12_route_b_check`）。

