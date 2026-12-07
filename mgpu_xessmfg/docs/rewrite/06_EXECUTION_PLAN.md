# 06 完整落地规划（Execution Plan）

> 本文把 `00–05` 的设计与 `10–22` 的块方案变成**可执行的工作分解**：
> 每个任务有 ID、改动文件、依赖、验收、回退与状态。所有任务只在 `mgpu_xessmfg/`
> 内落地；旧仓只作行为规范与 Track A 对照。

## 6.0 完成定义（DoD）

一个任务“完成”必须同时满足：

1. **代码**：自有实现、无旧仓源码复制、无新增“第二控制器/第二协议”；许可明确。
2. **离线**：`ctest` 全绿；新纯逻辑有单测（Linux 可跑）。
3. **Windows**：`scripts/build_windows.bat`（或 `cl` 兜底）编链通过；新导出/DLL
   能被加载（`PROBE OK` 或日志 banner）。
4. **可观测**：日志/指标能证明本任务生效（字段名写进块 19 schema）。
5. **可回退**：开关关闭即回旧路径（Track A 二进制或上一提交），不需要改部署。
6. **文档回填**：对应块文档“当前状态”与本文件状态更新。

## 6.1 当前事实基线（2026-12，必须先承认）

| 项 | 状态 | 证据 |
|---|---|---|
| Linux 纯核单测 | ✅ 34/34 | `ctest`（含 `test_fg_contract` / `test_xm_session` / `mgpu_probe`） |
| 控制纯函数 | ✅ 限帧/门控/决策/FSM/呈现/指标 | `include/mgpu/core|present|metrics` |
| 传输纯逻辑 | ✅ 环/队列/抽干/配对/容量规划 | `transport/*.h`, `test_stream_plan` |
| 码流/颜色/UI 参考 | ✅ v2.2/颜色/UI patch/OF | `test_fg_reference` 60 项 |
| Windows 编链 | 🟡 组件可编，主程序骨架 | `build_windows*.bat`（历史） |
| **协议统一** | ✅ P1 完成：xm v1 + DfSync（flavor=magic^version 校验）、16 槽选槽/会话/ACK、限帧器在 producer、consumer 只留 `XmConsumer`；假数据 1000 帧冒烟通过（`mgpu_probe`） | 12.6/12.7 |
| **旧源码副本** | ✅ P0-4：`producer/faker_fg/` 已删除（25 个副本），只剩 `third_party/mgpu_contract` 两个 ABI 头 | 07.6 |
| **控制接线** | ❌ `consumer_main` 的 `w` 用 present interval；无 cap/`shift_gen`/want_1x | 18.11 |
| **数据面接线** | ❌ 码流/UI patch 未接 producer/consumer；颜色桥未验证 | 13/14/16 |
| 真机 | ❌ 未验收 Track B | — |

> 结论：**现在不是“差两个 main”，而是“差协议、控制、数据面三段接线”**。
> 下面的顺序按“先让同一帧可见，再让控制正确，再做画质/外壳”排列。

## 6.2 目标架构（Track B 终态）

```text
游戏进程
  fakerFG.dll（薄垫片）
    ├─ DXGI/NGX/SL 代理（块 10）
    ├─ DLSS-G harvest → MgpuFgApi 记录（块 11）
    └─ LoadLibrary("xess_mfg_producer.dll")
          └─ xess_mfg_producer.dll（块 12/13/18）
               ├─ xm v1 共享槽（16）+ marker 盖章
               ├─ MV/depth/UI patch 拷贝 + 跨卡 fence
               ├─ DfSync pace 读取 + ProducerPacer 限帧
               └─ GPU 时间戳 → cap.work_p50

显示进程
  mgpu_consumer.exe
    ├─ WgcCapture（BGRA8）→ ColourBridge → R10（块 14）
    ├─ XmConsumer（配对/本地拷贝，块 12/13）
    ├─ HUDless/UI patch 重建（块 16）
    ├─ WorkSampler + ConsumerControl + ConsumerPipeline（块 18）
    ├─ XessFgBackend + Presenter（块 17）
    └─ MetricSink/Writer/Telemetry（块 19）
```

## 6.3 工作分解（WBS）

> 工时是**净开发时间**（不含等真机/等游戏），单位为“人日”；状态：⏳/🟡/✅。

### P0 冻结与护栏（1d，🟡 P0-2/3/4/5 ✅；P0-1 待首次提交）

| ID | 任务 | 改动 | 验收 |
|---|---|---|---|
| P0-1 | 🟡 **待提交**：Track A 二进制/ini 版本已记录在 `docs/rewrite/03`；**本树尚未纳入 git**（`mgpu_xessmfg/` 未跟踪），首次提交后才有回退基线 | 文档 | 可随时回退 |
| P0-2 | ✅ **禁止清单门禁**：`scripts/check_forbidden.sh`（getenv 值判断/第二控制器/协议 ready/运行时 D3DCompile） | 脚本/评审 | CI 或人工检查通过 |
| P0-3 | ✅ **发布门禁**：`ctest`（34 套，含 `mgpu_probe` 假数据冒烟）；`scripts/build_windows.bat` 末尾强制 ctest+probe | `scripts/` | 失败即阻止打包 |
| P0-4 | ✅ **已完成**：25 个旧仓副本已删；ABI 头在 `third_party/mgpu_contract/`；`scripts/check_old_copies.sh` 守门 | `producer/faker_fg/`、`third_party/mgpu_contract/` | `bash scripts/check_old_copies.sh` → `[OK]`；依赖改 include 路径 |
| P0-5 | ✅ **许可清单**：`third_party/NOTICE.md`（外部库/ vendored 契约/可用性）；历史 `xefg_dynamic_count/xefg_unlock` 不在本树 | `NOTICE`/文档 | 发布树无许可不明文件 |

**Gate G0**：基线可回退、门禁可运行、文档自检通过；`producer/faker_fg` 不再有与旧仓
相同的 `.cpp/.h/.hlsl`（diff 检查为 0）。
> 现状：清副本 ✅、diff 门禁 ✅、禁止清单门禁 ✅、许可清单 ✅、ctest+probe 门禁 ✅；
> **P0-1 只差一次首次提交**（`mgpu_xessmfg/` 当前未跟踪）。

### P1 协议统一（4–5d，✅ P1-1…P1-7 全部完成；Windows 编链待验证，最高优先）

| ID | 任务 | 改动文件 | 依赖 | 验收 |
|---|---|---|---|---|
| P1-1 | ✅ **已完成**：按 12.6 选 A（xm v1 + DfSync）；`MGPU_LEGACY_MVRING` 编译开关保留旧 `ProducerRuntimeWin`/`MvDepthRing`，G1 通过后删除 | `CMakeLists.txt`, `src/runtime/producer_runtime_win.cpp`, `src/shim/producer_sink_win.cpp` | — | 默认路径只有 xm；`-DMGPU_LEGACY_MVRING=ON` 可回旧路径 |
| P1-2 | ✅ **已完成**：fakerFG 导出 `MgpuFgGetApi`（v4）并加载 `xess_mfg_producer.dll`，`MgpuProducerGetApi` + `api_start(fg_api)`；present 经 `IPresentHook` 通知 producer；marker PSO 由 producer 自建（P2-2） | `src/runtime/fg_api_win.cpp`, `src/runtime/producer_loader_win.cpp`, `src/shim/dlssg_provider_win.cpp` | P1-1 | 日志 `producer api vX loaded`；`test_fg_contract` 锁 ABI |
| P1-3 | ✅ **已完成**：producer 打开/创建并校验 DfSync（`flavor=magic^version`）；`ProducerPacer` 接 present（engage 才等）；精确等待 = 高分辨率 timer + 末段忙等（无 `Sleep(1ms)`）；16 槽 `XmControl` + `pick_slot`；`frame_id/qpc_ms` 与 marker code 同源；日志 `xm: slots=16 head=… acc_p50/acc_p90/tick/engage` | `src/transport/xm_producer_win.cpp` | P1-2 | `slots=16`，`head` 增长，`acc_p50≈tick`（离线由 probe/单测锁定，真机待 P8） |
| P1-4 | ✅ **已完成**：consumer 只保留 `XmConsumer`（CMake 不再链 MvRing/DF）；`DfSync.flavor` 统一 `magic^version` 并校验；发布静态 pace（P4-2 接管动态）；`kmin=2`；present 后 `ack(seq)` | `src/runtime/consumer_main_win.cpp`、`src/transport/xm_consumer_win.cpp`、`CMakeLists.txt` | P1-3 | 无 `no_slot` 洪泛；ack 只用 token |
| P1-5 | ✅ **已完成**：假数据 1000 帧冒烟（`mgpu_probe` 内置 xm v1 模拟：生产快于消费 + 3 次 consumer 重启） | `tools/probe/probe.cpp` | P1-4 | `produced=1000 skipped=0 reads=500 acks=500 resets=3`、`PROBE OK` |
| P1-6 | ✅ **已完成**：`mgpu_win_shim` 链进 fakerFG；`mgpu_win_ngxfront`（ngx_front + sl_arch + `mgpu_minhook`）新增；`xess_mfg_producer_win.cpp` 删除（xm 唯一入口） | `CMakeLists.txt` | P1-2 | 产物包含 SL/NGX 前置；无重复入口（待 Windows 编链验证） |
| P1-7 | ✅ **已完成**：`consumer_session` 变化清 ACK/水位/帧记录；`consumed[]` 只按 `published` 回收；槽复用 = 从未发布 / 已 ACK / 绕环一圈 | `include/mgpu/transport/xm_session.h`、`xm_producer`、`xm_consumer`、`consumer_main` | P1-4 | 重启 consumer 不“永远跳过发布”；`concurrent ack` 只做 token |

**Gate G1**：同一帧能被 consumer 取到并配对；`published/pub_seq/consumed` 一致；
`DfSync` flavor/version 校验生效。
> 现状（2026-12-04）：P1-1…P1-7 ✅。离线已证明：xm v1 环 1000 帧（`skipped=0`、
> ack 只做 token、会话重启清水位）、flavor/version 校验规则（`test_fg_contract`）、
> 限帧器 + 精确等待语义（`test_core` / `mgpu_probe`）。
> **真机双进程 `pair exact` / `acc_p50≈tick` 留到 P8 S0**（本机无法跑 Windows）。


### P2 数据面：producer（4–5d，🟡 P2-1/3/5/6/7/8/9 ✅；P2-2 GPU 盖章默认关；P2-4 选 B）

| ID | 任务 | 改动 | 验收 |
|---|---|---|---|
| P2-1 | ✅ **present-staged 拷贝**：独立 DIRECT 队列 + frame fence（标题队列 Signal→拷贝队列 Wait）+ 跨卡槽 fence；队列由 DXGI `CreateSwapChainFor*(pDevice)` 捕获，拿不到就拒发。**CMD_OPEN 直接记录分支留 P3 备选**（需评估标题 list 生命周期） | `xm_producer_win.cpp` | 4K MV/depth 拷贝正确；无驱动崩溃（待真机） |
| P2-2 | 🟡 **marker**：`marker_code.h`（格式量程：BGRA8/RGBA8 32-bit、R10 30-bit 配对码）+ `xm_marker_win.cpp`（4×4 copy→stamp→copy-back，UAV 4×4 中间纹理）。`MGPU_MARKER=0` 默认关；consumer 侧读回仍属 P3-6 | `marker_code.h`, `xm_marker_win.cpp`, `xm_producer` | code/格式往返已单测；真机 id 匹配待 P8 |
| P2-3 | ✅ **UI patch**：支撑域合成保留；`MGPU_UI_PATCH`（默认 1）与 layout 的 UI 短环双闸门；空 patch 不占槽 | `xm_producer_win.cpp` | patch 只在 mask 内；关闭时零占用 |
| P2-4 | ✅ **决策 B（码流默认关）**：`MGPU_CODEC=0` 为发布默认，槽走纹理路径（`stream_plan` 容量）；GPU 位流改 v2.2 推迟到 P8 后的性能项。理由/回退见 `13_COPY_CODEC` | `xm_producer`, `codec_win.h` | 默认 `codec=0`；`MGPU_CODEC=1` 才走字节槽 |
| P2-5 | ✅ **三时间戳→cap**：`frame_times.h`（begin=记录到达 / endw=Present 入口等待前 / pres=发布后）+ `WorkSampler` 64 帧环 + 每秒 `publish_cap`；日志 `cap: work_p50/…/n` | `xm_producer`, `frame_times.h`, `cap.h` | `cap.work_p50` 每秒更新（离线由 `test_p2_pure` 锁语义） |
| P2-6 | ✅ **精确等待**：高分辨率 timer + 末段忙等（P1-3 已落）；`acc_p50/p90` 每秒日志 | `xm_producer` | `acc_p90−p50` 由真机 S2 验收（离线语义已锁） |
| P2-7 | ✅ **FG 门控**：`sl_proxy` 在 `slGetFeatureFunction("slDLSSGSetOptions")` 包 thunk → `mgpu_producer_set_game_fg` → `DfSync.fg_enabled/fg_epoch/fg_valid`；发布时置 1 | `sl_proxy_win.cpp`, `producer_loader_win.cpp`, `xm_producer` | 关 FG 时 consumer 立刻 1X（待真机） |
| P2-8 | 🟡 **相机**：`open_camera()` 打开 `Local\mgpu_cam_v1`，每帧 `fill_camera_frame`（view*projection、vfov、near/far、jitter/mv_scale、flags）。`input_quirks` 默认 log 属 P7-2 | `camera_fill.h`, `xm_producer` | `cam_valid=1`（离线矩阵/数值已单测） |
| P2-9 | ✅ **16 槽布局**：`xm_layout.h` 用 `stream_plan` 生成 offset/slot/slots（64K 对齐、UI 短环、`needs_rebuild`），producer 按它建 mapping；物理槽取 `max(plan, 驱动分配)` 防重叠 | `xm_layout.h`, `xm_producer` | 容量与 plan 一致；无越界（单测覆盖） |

**Gate G2**：`acq_ok≈cap`、`pair exact>99%`、`cap.work_n≥8`、MV/depth 尺寸一致、
`cam_valid=1`（若游戏提供相机）；`MGPU_CODEC=0` 默认。
> 现状（2026-12-04）：P2 代码落地 + `test_p2_pure`（82 checks）。**G2 的数值验收需要真机**
> （`acq_ok`/`pair exact`/`cap.work_n`/`cam_valid`），按用户指令推迟到“全部落地后实测”。

### P3 数据面：consumer（4–5d，✅ P3-1…P3-7 代码落地；画质数值待真机）

| ID | 任务 | 改动 | 验收 |
|---|---|---|---|
| P3-1 | ✅ **构建期 CSO**：`shader_cso.h` + `src/fg/shader_cso_win.cpp`（优先 `shaders/*.cso`；仅 `MGPU_DEV_D3DCOMPILE=1` 才回退编译）；HLSL 移到 `shaders/colour_convert.hlsl`；CMake `mgpu_shaders` 用 dxc/fxc 构建。WGC 抽干循环 + SDR/HDR（Mode 0/1）保留 | `wgc_capture_win.cpp`, `colour_bridge_win.h`, `consumer_main` | 画面不黑/不花；均值与源一致 ±2% |
| P3-2 | ✅ **唯一接口**：consumer 只用 `XmConsumer::wait_ready` + `copy_to_local`；跨卡资源不再直接 tag | `xm_consumer_win.cpp` | 不直接 tag 跨卡资源；状态正确 |
| P3-3 | ✅ **HUDless/UI**：`hudless_reconstruct` 走 CSO；xm stream2 (`ring.ui`) 映射统一；`MGPU_UI_PATCH=0` 时不重建 | `hudless_reconstruct_win.h`, shaders | `unblend` 往返 <1/255 |
| P3-4 | 🟡 **tag/present**：顺序/常量/Present/结果码沿用；新增日志与失败计数；真机 `M10/M1≈k` 待 S3 | `consumer_main`, `xess_fg_backend_win.cpp` | `M10/M1≈k`；`K_fgr_3≈0` |
| P3-5 | ✅ **1X 路径**：`fg_valid && fg_enabled==0` -> `want_1x`，跳过 tag、`set_enabled(false)`、仍 `ack` 释放槽 | `consumer_main`, `consumer_pipeline` | 菜单进出不冻结/不白点 |
| P3-6 | ✅ **marker 修复**：WGC 读整块 4×4 + `marker_read.h` 多数票（≥4 票才可信，16-votes 记为修复数）；全坏 -> 配对失败 -> 1X | `colour_bridge`, `consumer_main` | 四角无白点；修复不改内容均值 |
| P3-7 | ✅ **设备移除/FAULT**：每帧检查 `GetDeviceRemovedReason()`，非 S_OK 立刻退出；tag 失败本帧置 1X（不喂坏数据） | `consumer_main`, `xess_fg_backend` | 崩溃/移除不产出垃圾数据 |

**Gate G3**：默认参数下画面正确；`K_drop_oldest=0`；`K_skip_empty` 只在欠供时 >0。
> 现状（2026-12-04）：P3 代码落地 + `test_p3_pure`。画面/数值（颜色均值±2%、unblend<1/255、`M10/M1≈k`）**需真机**。

### P4 控制收口（3–4d，✅ P4-1…P4-5 代码落地；数值待真机）

| ID | 任务 | 改动 | 验收 |
|---|---|---|---|
| P4-1 | ✅ **cap→w**：consumer `w = cap_w_ms(cap_view(sync))`（不再用 present interval）；`MeasureWindow`（3 样本极差/中位<5%）；`kmin=2`；producer 见 `shift_gen` 变化即 `g_work.reset()`（I1 清环） | `runtime/cap.h`, `work_sampler.h`, `consumer_main` | `w` 与 cap 同步；无旧样本 |
| P4-2 | ✅ **DECIDE 发布**：进入 MEASURE 发布 k=1；DECIDE 一次；`k` 真变时 `shift_gen+1`；`publish()` 写 `(state,k,qpc_period,qpc_phase,shift_gen,gen)`，`gen` 最后写 | `consumer_control.h` | gen 只在变化时 +1；策略可离线复现 |
| P4-3 | ✅ **换档整体 reset**：`ConsumerPipeline::control_tick` 在 `enter_measure||k_changed` 时清 ready+锚点；consumer 强制 `set_interp(k-1)` | `consumer_pipeline`, `presenter`, `consumer_main` | `K_k_switches` 只在事件；无旧批 |
| P4-4 | ✅ **豁免**：`PublishGate` 只在 `state==RUN && pace 有效 && 心跳<200ms` engage；1X/MEASURE 不等待；consumer 每 vblank 写 `presented_seq/qpc` | `producer_limiter.h`, `consumer_control` | 菜单不压帧；`df bp` 无假豁免 |
| P4-5 | ✅ **k owner=df**：启动日志 `[owner] k owner=df`；全树无 `--dyn-mfg`/`--interp-*`/`--df-beat`/`090`（grep 0 命中） | 参数/模块 | 启动日志唯一 owner |

**Gate G4**：`acc_p50≈tick`、`K_df_out_hz≈C`、`K_1x_*≈0`；x2 88→60 不抖；x3 低负载不卡。
> 现状（2026-12-04）：P4 代码落地 + `test_p4_pure`（FSM/决策/shift_gen/pace 字段）。
> 抖动与输出率**需真机**（S2）。


### P5 指标与验收工具（2–3d，✅ P5-1…P5-5 代码落地）

| ID | 任务 | 改动 | 验收 |
|---|---|---|---|
| P5-1 | ✅ **统一 schema**：`Counters` 增加 `acc_p90_us/out_hz/drop_oldest/skip_empty/reuse_hold/pair_exact|noslot|dup|ambig`；JSONL 一行自洽（`test_p5_pure` 锁键名） | `metrics/telemetry.h`, `consumer_main`, `xm_producer` | 一行 JSONL 自洽；字段有单位 |
| P5-2 | ✅ **事件环 + 崩溃安全 flush**：`EventRing::write_lines(FILE*,session)` 逐行写并 `fflush`；consumer/producer 各写 `*_events.jsonl`，每 1 s（consumer 每 60 帧）落盘并清环 | `metrics/telemetry.h` | 崩溃后能看到最后事件 |
| P5-3 | ✅ **acc_p50/p90**：producer 侧 `AccStats` -> `xess_mfg_producer_metrics.jsonl`（head/acc/tick/k/cap）每秒一行 | `xm_producer` | p50≈tick；p90−p50≤0.1 ms |
| P5-4 | ✅ **analyze.py**：新增 `acc p50/p90`、`out_hz`、丢弃细分、pair 细分、`acc p90-p50<=100us` 判据（合成 JSONL 已跑通） | `tools/metrics/analyze.py` | 一条命令出 p50/p95/换档/丢帧 |
| P5-5 | ✅ **output_stats**：`metrics/output_stats.h`（spacing p50/p95、q_meas、CV、k_switches、run_max）；consumer 每次呈现喂一次 | `metrics/output_stats.h` | 纯函数测试 |

**Gate G5**：报告能直接回答“限帧准不准、谁丢帧、谁没 tag”。
> 现状（2026-12-04）：schema/事件/acc/分析器/output_stats 已落地；`analyze.py` 用合成 JSONL 验证，
> 真机 JSONL 待 P8。

### P6 外壳 / 部署（3–4d，✅ P6-1…P6-5 代码落地；Win32 执行层待 Windows 验证）

| ID | 任务 | 改动 | 验收 |
|---|---|---|---|
| P6-1 | ✅ **ini_map**：`shell/ini_map.h` 单一来源（键/默认/范围/Enum/模板/回显）；安全默认 OSD/Dump=0、DumpFrames=0、`Quirks=log`、codec=0、Slots=16 | `include/mgpu/shell/ini_map.h` | 生成/解析往返一致 |
| P6-2 | ✅ **deploy_plan**：安装=备份→拷贝→写 ini→写 manifest；还原=逆序恢复+删 ini/manifest；游戏运行中拒绝；纯规划不碰文件系统 | `deploy_plan.h`, Win32 执行 | 安装→还原文件 hash 一致 |
| P6-3 | ✅ **launch_plan**：Windows CRT 引号规则（空串/空格/引号/结尾反斜杠）、cwd/env 校验、stdout 后台读标记 | `launch_plan.h` | 引号/空格/工作目录正确 |
| P6-4 | ✅ **CLI（先落）**：`tools/shell/mgpu_cli.cpp`（`ini|deploy|launch|quirks`，只规划/回显，不执行、不启动游戏）；Win32/绘制层后置 | `ui/`（迁移） | 换 profile 不改 ini；统计 1 s 刷新 |
| P6-5 | ✅ **manifest**：版本/flavor/文件 hash+size 校验（`manifest_matches`），不匹配拒绝启动；`manifest_text` 人工可读 | `deploy_plan`, `producer` | 新旧 DLL 混用被拦截 |

**Gate G6**：新用户从解压到启动 ≤ 5 分钟；还原无残留。
> 现状（2026-12-04）：三个纯逻辑 + CLI 落地并有单测；Win32 执行层（`deploy_*.ps1`）与 UI 绘制后置，
> 真机安装/还原属 S5。

### P7 辅助 / 诊断收口（2–3d，✅ P7-1…P7-4 代码落地）

| ID | 任务 | 改动 | 验收 |
|---|---|---|---|
| P7-1 | ✅ **诊断包**：`scripts/collect_diagnostics.sh`（日志/ini/metrics/events/设备信息；路径脱敏 `<home>/<user>`；默认 20MB 上限、超限按行截断并记录；只读，不执行内容） | `scripts/`, `shell` | 一键收集；不含隐私路径 |
| P7-2 | ✅ **quirks 默认 log**：`shell/input_quirks.h`（off/log/apply；未知 exe 不修正；逐项回显）；`ini Quirks=log` | `shell/input_quirks.h` | CLI 优先；未知 exe 不修正 |
| P7-3 | ✅ **OSD/dump 默认关**：`ini_map` 默认 `OSD=0/Dump=0/DumpFrames=0`；仅在显式开启且有帧数上限时 dump（实现侧无 OSD/dump 代码 -> 视为关） | `070/118/120` 迁移 | 开关前后 `K_*` 不变 |
| P7-4 | ✅ **无第二控制器**：全树 grep `xefg_dynamic_count|stream_auto|dyn_mfg|df_beat` = 0 命中；k owner 唯一（P4-5 日志） | 代码/构建 | 发布树不存在 |

**Gate G7**：默认参数与 Track A 指标对齐；诊断可复盘且不改行为。
> 现状（2026-12-04）：诊断包/quirks/安全默认/无第二控制器 均落地；“不改行为”由 I10 + 单测锁定。

### P8 真机验收与切换（5–6d，🔬 入口已就绪）

> **测试目录（2026-12-04 生成）**：`E:\mgpu_trackb_test`（`docs/rewrite/23_TESTHARNESS.md`）。
> 顺序：`01_build.bat` → `02_deploy.bat` → `03_run_game.bat` → `04_run_consumer.bat` →
> `05_analyze.bat` → `07_collect.bat`；还原 = `06_restore.bat`。
> 生成/更新：`bash scripts/testharness/gen_trackb_harness.sh`。
> **Windows 编链已完成**（2026-12-04）：MSVC + fxc，`ctest` 34/34、`PROBE OK`、fakerFG 导出与
> 依赖加载均验证；测试目录已部署（`backup\game` 可回退）。
> **仍未做**：S0–S5 本身（需要启动游戏 + 运行 consumer）。

| 场景 | 判据 | 失败处理 |
|---|---|---|
| S0 冒烟 | `slots>0`、`head` 增长、`pair exact>0`、无崩溃 | 回 P1/P2 |
| S1 数据面 | `acq_ok≈cap`、`K_drop_oldest=0`、`content_ms p90<200` | 查 WGC/槽/拷贝 |
| S2 控制 | `acc_p50≈tick`、`out_hz≈C`、`K_1x_*≈0` | 查 Gate/限帧/决策 |
| S3 画质 | 无黑屏/白点/重影；HUD 清晰；SDR/HDR 正确 | 回 P3/14/16 |
| S4 长跑 | 30 min 无设备移除/无内存增长；菜单进出无冻结 | 查泄漏/FAULT/心跳 |
| S5 切换 | 卸载新组件即回 Track A；配置可还原 | 回 P6 |

**Gate G8**：S0–S5 全过；把默认切到 Track B；旧仓只留参考标签。

## 6.4 依赖图与关键路径

```text
P0 ─► P1 ─► P2 ─┐
        │       ├─► P3 ─► P4 ─► P5 ─► P8
        └───────┘        │
P6 ──（可与 P3/P4 并行）──┘
P7 ──（可与 P5 并行）─────┘
```

关键路径：**P1（协议统一）→ P2（producer 数据面）→ P3（consumer 数据面）→ P4（控制）
→ P8（真机）**。P6/P7 可并行，但不得早于 P4 改变默认配置。

### 6.4.1 任务依赖与可并行项

| 任务 | 前置 | 可并行 | 阻塞谁 |
|---|---|---|---|
| P0-4 清副本 | — | P0-1/2/3 | P1-2（ABI include）、P1-6 |
| P1-1 选 A | P0-4 | — | P1-2/P1-3/P1-4 |
| P1-2 加载 producer | P1-1, P0-4 | P1-6 | P1-3 |
| P1-3 producer 基础 | P1-2 | P2-8/P2-9 | P1-4/P2-1 |
| P1-4 consumer 基础 | P1-3 | P3-1 | P1-5/P3-2 |
| P1-5 假数据冒烟 | P1-4 | P1-6/P1-7 | G1 |
| P2-1 拷贝/fence | P2-9 | P2-2/P2-5 | P3-2 |
| P2-2 marker | P1-3 | P2-3/P2-4 | P3-6 |
| P2-3 UI patch | P2-2 | P2-4 | P3-3 |
| P2-4 码流 A/B | P2-1 | P2-6 | G2 |
| P2-5 时间戳/cap | P2-1 | P2-8 | P4-1 |
| P2-6 精确等待 | P2-1 | P2-8 | G2 |
| P2-7 FG 门控 | P1-2 | P2-8 | P3-5 |
| P2-8 相机/quirks | P1-6 | P2-9 | P3-4 |
| P2-9 槽/容量 | P1-3 | P2-8 | P2-1 |
| P3-1 颜色/CSO | P1-4 | P3-2 | P3-6 |
| P3-2 本地拷贝/配对 | P2-1, P1-4 | P3-4 | P3-3 |
| P3-3 HUDless/UI | P3-2, P2-3 | P3-4 | G3 |
| P3-4 XeFG/present | P3-2, P2-8 | P3-6/P3-7 | G3 |
| P3-5 1X 门控 | P3-4, P2-7 | P3-6 | G3 |
| P3-6 marker 修复 | P3-1, P2-2 | P3-5 | G3 |
| P3-7 设备移除/FAULT | P3-4 | P3-5 | G3 |
| P4-1 cap→w | P2-5 | P5-1 | P4-2 |
| P4-2 控制发布 | P4-1 | P5-3 | P4-3 |
| P4-3 换档 reset | P4-2 | P5 | G4 |
| P5 指标 | P2-5/P4 | P6/P7 | G5 |
| P6 外壳 | P4 | P5/P7 | G6 |
| P7 辅助 | P5 | P6 | G7 |
| P8 真机 | G0–G7 | — | 收口 |

> 任何任务不得跨 Gate 提前改默认配置；P6/P7 的开关默认关闭，直到 G8。

## 6.5 测试矩阵（按阶段）

| 阶段 | 离线 | Windows | 真机 |
|---|---|---|---|
| P0 | 文档自检/门禁脚本 + 旧副本 diff 检查 | — | — |
| P1 | 协议 POD 布局/契约测试 | 双进程假数据 | 不接游戏 |
| P2 | 槽/码流/容量/相机/quirks 单测 | producer DLL 加载/发布 | 游戏开 DLSS-G |
| P3 | 配对/呈现/颜色参考 + marker 修复 | consumer 画面/设备移除 | S0/S1 |
| P4 | 控制闭环/回放 | `df bp` 日志 | S2 |
| P5 | schema/分析器 | JSONL 产出 | 报告 |
| P6 | deploy/ini/launch 单测 | 安装/还原 | 换 profile |
| P7 | output_stats/quirks | OSD/dump | 诊断不改指标 |
| P8 | — | 全量 | S0–S5 |

## 6.6 风险与回退（与实现绑定）

| 风险 | 触发点 | 回退 | 责任块 |
|---|---|---|---|
| 协议统一后 producer 崩溃 | P1-3 | 回 `MvDepthRing` 适配器（P1-1 保留兼容层） | producer |
| marker 读错 | P2-2 | 切四角块+CRC8（proto 不变） | seam |
| 码流花屏 | P2-4 | `codec=0` 纹理路径 | transport |
| 颜色黑屏 | P3-1 | 校验 WGC 格式；回 FP16 路径（验证版） | colour |
| 控制抖动 | P4-2 | 用 99 的三数判读；不改一级机制 | control |
| 新 UI 不可用 | P6-4 | 先用 CLI 脚本，绘制层后置 | shell |
| 真机驱动差异 | P8 | 保留 Track A；`--no-upsample`/`k_max=3` | integration |

## 6.7 立即执行的 7 件事（按顺序）

1. ✅ **P0-4（已做）**：删除 `producer/faker_fg` 的 25 个旧仓副本；把两个 ABI 头移到
   `third_party/mgpu_contract`，改 include 路径（`scripts/check_old_copies.sh` 守门）。
2. ✅ **P1-1/P1-2（已做）**：按 12.6 选 A；`src/runtime/producer_loader_win.cpp` 里
   `LoadLibrary("xess_mfg_producer.dll")` + `MgpuProducerGetApi` + `api_start`；
   `src/runtime/fg_api_win.cpp` 提供 `MgpuFgGetApi`；marker PSO 由 producer 自建；
   `ProducerRuntimeWin` 标 legacy（`MGPU_LEGACY_MVRING`）。
3. ✅ **P1-6（已做）**：CMake 接线：`mgpu_win_shim` 链进 fakerFG；
   `mgpu_win_ngxfront`（`ngx_front` / `sl_arch` + `mgpu_minhook`）；producer 入口唯一（xm）。
4. ✅ **P1-3/P1-7（已做）**：`xm_producer` 接 `DfSync` + `ProducerPacer` + 精确等待 + 16 槽 +
   `consumer_session`/ack 水位；输出 `slots=16/head/acc_p50`。
5. ✅ **P1-4/P1-5（已做）**：`consumer_main` 只保留 `XmConsumer`；`DfSync.flavor` 统一；
   假数据 1000 帧冒烟（`mgpu_probe` 内置 xm 模拟）。
6. **P2-4**：决定码流 A/B（GPU 改 v2.2 或 CPU 降级）；之前默认 `MGPU_CODEC=0`。
7. **P3-1/P4-1**：颜色 BGRA8→R10（构建期 CSO）；producer 三时间戳→`cap`；
   consumer `cap_view`→`WorkSampler`，MEASURE 清环后 DECIDE。

## 6.8 里程碑与验收总表

| 里程碑 | 内容 | 完成标志 | 预计 |
|---|---|---|---|
| G0 | 冻结/门禁 | 基线可回退、ctest+probe 门禁 | 1d |
| G1 | 协议统一 | 双进程假数据 1000 帧不丢 | 4–5d |
| G2 | producer 数据面 | `acq_ok≈cap`、`pair>99%`、`cap` 有效 | 4–5d |
| G3 | consumer 数据面 | 画面正确、`K_drop_oldest=0` | 4–5d |
| G4 | 控制收口 | `acc_p50≈tick`、`out_hz≈C`、`K_1x_*≈0` | 3–4d |
| G5 | 指标 | 报告可复盘 | 2–3d |
| G6 | 外壳/部署 | 安装→还原可逆、5 分钟上手 | 3–4d |
| G7 | 辅助/诊断 | 默认安全、诊断只读 | 2–3d |
| G8 | 真机 | S0–S5 全过、默认切换 | 5–6d |

> 净开发约 **28–34 人日**；真机等待/调参另计。若只求“首亮”，可先做
> P1-1/P1-3/P1-4/P2-1/P3-1/P3-4（约 8–10d），但控制/画质仍不达标。
