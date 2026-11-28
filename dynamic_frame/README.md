# dynamic_frame

**独立工作空间**：与 `lock_frame` 平级，拥有自己的 consumer / producer / fakerFG / UI /
build / release / 协议命名。**不 include、不链接、不共享 lock_frame 的代码或二进制。**

> 状态：**C4 已落地（2026-11-27），Windows/MSVC 2022 全量编译通过**：C0–C3 + C-target
> 控制器；capture 侧先配对、Q=2 post-pair ready queue、固定 presenter、producer Present
> 信用等待（事件唤醒）；独立 `DfSync` 同步页（协议 **v2**）+ 三条链路 µs 级遥测。
> 当前仍是 post-publish wait（C3.1 收紧）与 post-pair（C2.2）；实机 40/50/30/35/45/60 已跑两轮。

## 当前目录

```text
dynamic_frame/
  build.sh build.bat release.sh
  version.h                 # 0.1.0
  dynamic_frame.cpp/.rc
  modules/ producer/ faker_fg/ ui/ include/ shaders/ scripts/ xefg_mfg/ third_party/
  fakerFG.ini fakerFG.full.ini
  docs/IMPLEMENTATION_V1.md
```

## 文档

| 文档 | 内容 |
|---|---|
| [`docs/IMPLEMENTATION_V1.md`](docs/IMPLEMENTATION_V1.md) | **v1 落地文档**：工作空间、协议、producer 回压、consumer 控制器/presenter、算法审计、文件级改动、测试与验收 |
| [`docs/HANDOFF_2026-11-28.md`](docs/HANDOFF_2026-11-28.md) | **当前交接（最新）**：量化数据总表、9 个开放问题、实验清单、新对话开场 prompt |
| [`docs/DATA_REREAD_2026-11-28.md`](docs/DATA_REREAD_2026-11-28.md) | **已有数据的再分析（不跑游戏）**：T 该从哪来、Q4 结案、30 档 ±1vb 是相位滑动、M19 判据已改为比 hold 分布 |
| [`docs/RUN_PLAN_2026-11-28.md`](docs/RUN_PLAN_2026-11-28.md) | **第三轮跑测计划**：7 组 25 min、每组判据、无效数据判据、回收与分析分工 |
| [`docs/ROUND3_RESULTS_2026-11-28.md`](docs/ROUND3_RESULTS_2026-11-28.md) | **第三轮结果**：8 组总表、目标模式能力（free 41.5/60.6 fps）、k 震荡根因（D1/D2/D3）与修法、各组发现 |
| [`docs/DESIGN_QUEUE_PAIRING_2026-11-28.md`](docs/DESIGN_QUEUE_PAIRING_2026-11-28.md) | **三个结构性问题（算法层）**：管线没有租约（P1 崩溃根因）、credit 用错了控制量（P2 迟滞）、速率真值不唯一（P3 震荡） |
| [`docs/DESIGN_RENDER_SIDE_2026-11-28.md`](docs/DESIGN_RENDER_SIDE_2026-11-28.md) | **渲染卡侧数据（设计）**：`f_cap = f_t / L` 的容量模型、PDH `GPU Engine` + `QueryVideoMemoryInfo` 采集清单、三个限制、四步落地 |
| [`docs/DESIGN_CLEAN_SLATE_2026-11-28.md`](docs/DESIGN_CLEAN_SLATE_2026-11-28.md) | **决策层清装设计**：10 条旧包袱逐条处置、`(C,k,T_tick)` 格点整数规划、用真机数字验算（`df_18`→k=4、`df_13`→C=96）、11 条新视野 |
| [`docs/DF_SOLVER_REPLAY_2026-11-28.md`](docs/DF_SOLVER_REPLAY_2026-11-28.md) | **清装求解器 + 历史回放（§5 第 0 步已完成）**：三锚点复算、10 组回放（给 `f_cpu` 时 10/10 一致；不给时 8/10 选错 ⇒ probe 只能降级不能删）、两处文档矛盾的裁定 |
| [`docs/DESIGN_OBJECTIVE_2026-11-28.md`](docs/DESIGN_OBJECTIVE_2026-11-28.md) | **目标函数：满帧是手段还是目标**：五个愿望化简成 2 个自由度、用 06:06/06:17 两组数据把"内容率 vs 节奏"的账算出来（749 alt/1k vs 32）、延迟大头是 `pending` 4–5 帧、单卡 FG 的三张账与它的隐藏依赖（VRR）、E0–E3 四个零代码实验 |
| [`docs/DESIGN_CHAIN_AUDIT_2026-11-28.md`](docs/DESIGN_CHAIN_AUDIT_2026-11-28.md) | **双卡 FG 链路数据审计**：12 个环节逐条核对"应该用什么 vs 实际用什么"（颜色/深度/相机/配对/present_id/rect 已确认正确），**重点疑点：4K 的 MV 配 1080p 的 scale 可能把运动压掉一半**（`--up-target render` 的 A/B），jitter 与 `JITTERED_MV` 的配对，深度 720p 的来源；**第二部分：控制面 C1–C8 + XeFG 内部 pacing 环** |
| [`docs/FSR3FG_PACING_REFERENCE_2026-11-28.md`](docs/FSR3FG_PACING_REFERENCE_2026-11-28.md) | **FSR3 FG 单卡 pacer 源码参考**：五个机制（独立 presenter 线程 / 逐输出 deadline / 10 样本滚动平均 / sleep+自旋 / 2 槽前瞻）+ 它文档里记录的失效模式（和我们 T6 同源）+ 能借的三件事（深度硬边界 / frameRenderTime / pacing 可视化） |
| [`docs/DESIGN_CONTROL_DEFECTS_2026-11-28.md`](docs/DESIGN_CONTROL_DEFECTS_2026-11-28.md) | **控制算法的 10 条设计缺陷**（不是 bug）：画质不在目标函数里的 D1 最严重、f_cpu 只有单点估计的 D2、延迟没有预算的 D3、成本闸门缺判据的 D4、两个控制器共用一个执行器的 D5 等；每条给症状/证据/补法，并附"已经不是缺陷"的清单 |
| [`docs/DESIGN_CONTROL_V3_2026-11-28.md`](docs/DESIGN_CONTROL_V3_2026-11-28.md) | **v3 控制算法（已落地）**：闭式决策 `k=ceil(R/f_cap)`、四态 S0–S3 + 非对称滞回、换档裁决/回滚/退避、准入合成、精确节拍 `df_wait_until_ms`、D9 刷新率重读、D10 1x 滞回；含本轮二进制的哈希 |
| [`docs/AUDIT_CONTROL_V3_2026-11-28.md`](docs/AUDIT_CONTROL_V3_2026-11-28.md) | **v3 落地后的第二轮缺陷审计（A1–A13）**：裁决量错了对象（判输入能否到达 vs 输出有没有变好）、裁决窗口被 dwell 吞掉、三套"谁在限流"判据 + 深度门等待不进 waitShare（会污染 T2/T3）、回滚延后生效、失败记忆不随限帧清空、tick 相位自累加；每条给对标实现对行号、修法、以及"第六轮现场怎么看得出来" |
| [`docs/RUN_PLAN_ROUND6_2026-11-28.md`](docs/RUN_PLAN_ROUND6_2026-11-28.md) | **第六轮测试计划（6 组 13 分钟）**：阶段 A 深度约束 T1/T2/T3 三点曲线、B1 的 1x 通路、闭式决策台阶、诚实上限；每组都写明用哪个新字段判、三种结果各自的下一步 |
| [`docs/RUN_PLAN_ROUND7_2026-11-28.md`](docs/RUN_PLAN_ROUND7_2026-11-28.md) | **第七轮：v3.8 完整测试（8 组 18 分钟，一键 `df_41_suite_r7.bat`）**：新基线（v3.2→v3.8 改了 7 版，不与第六轮绝对数比）＋每组的 PASS 长什么样＋没通过先查哪里；重点是 T1 的 `df_smooth` slip/s（A6 的验收）与 B1/B2（死区两侧） |
| [`docs/ROUND7_RESULTS_2026-11-28.md`](docs/ROUND7_RESULTS_2026-11-28.md) | **第七轮结果（v3.8 新基线，8 组）**：17 条审计 16 条真机确认；A6 让 T1/T3 的 slip 降 3–4 倍但让 T2 变差（生产者 credit 的 1 ms 量化把 tick 带偏 +0.3 ms）；平滑度排名变成 depth 3 > depth 0 > depth 2，延迟仍是 depth 2 最低；下一步 A17a/b/c |
| [`docs/RUN_PLAN_ROUND8_2026-11-28.md`](docs/RUN_PLAN_ROUND8_2026-11-28.md) | **第八轮（验证 v3.9，3 组 6 分钟）**：只跑 T1/T2/T3（同一地点、50 限帧），验 A17a/b/d + A18b —— `late_ms` 中位归零、T2 的 tick 回到 25.0、T2 的 slip ≤0.5、`gpu=/g2=` 出现且不误拦；另有三条回归（`bp_timeout=0`、`C1≈K_bp`、换档数不变）与"没通过怎么读"表 |
| [`docs/PLAN_ALGORITHM_ITERATION_2026-11-28.md`](docs/PLAN_ALGORITHM_ITERATION_2026-11-28.md) | **算法迭代计划（A–E 五阶段）**：队列深度硬边界 / 补 `1x` 与输入率下限两个工作点 / 提交精度与 LATL / V3 成本闸门 / beat_max；每条都有依据、改法、验收与成本，另附"明确不做"清单 |
| [`docs/OPTISCALER_MFG_REFERENCE_2026-11-28.md`](docs/OPTISCALER_MFG_REFERENCE_2026-11-28.md) | **OptiScaler 的 MFG 实现参考**：它的动态 k 控制器（819 行状态机的规则摘要）+ 为什么我们不需要它（我们能限速、它不能）+ 能借的四条（`waitShare` 判据 / `combined_sleep` / 每张赚 30% / 失败退避）+ 一条试过不成立的换算 |
| [`docs/RUN_PLAN_ROUND5_2026-11-28.md`](docs/RUN_PLAN_ROUND5_2026-11-28.md) | **第五轮测试计划（8 组 22 分钟）**：T1 基线 / T2 beat A/B / T3 MV 网格 / T4 相位锁 / T5 队列延迟 / T6 2x 冻结修复 / T7 MV 离线定量 / T8 jitter 声明；每组的唯一变量、数据判据、无效判据、以及它解锁哪个决策 |
| [`docs/HANDOFF_2026-11-27.md`](docs/HANDOFF_2026-11-27.md) | 上一版交接（C0–C4 落地过程） |
| [`scripts/cp2077_df_test/README_DF_TEST.md`](scripts/cp2077_df_test/README_DF_TEST.md) | **CP2077 真机测试包**：部署脚本、`df_*.bat`、每组判据与排障 |
| [`scripts/analyze_windows.py`](scripts/analyze_windows.py) | **离线分析器**（不部署）：按 `k` 分组、剔除换档窗、用 `T/V` 预测 hold 分布并与 `M5_hold*` 对照（Q1/Q5/Q7）；自检在 `tests/windows_analyze` |
| [`scripts/df_solver.py`](scripts/df_solver.py) | **清装决策层求解器**（不部署）：`solve` 把 `(c_in, f_cpu, c_out)` 变成 `(C, k, f_render, L_r, L_c)`；`replay` 对 `metrics/<stamp>/` 回放"按新模型会选哪个 k"；自检在 `tests/df_solver` |
| [`../docs/design/DYNAMIC_FRAME_V2.md`](../docs/design/DYNAMIC_FRAME_V2.md) | 设计背景与取舍（30–50 fps、120 Hz、C-target/quality-cap/no-bp、单卡 FG 控制律） |
| [`../docs/design/ANR_FG_REFERENCE.md`](../docs/design/ANR_FG_REFERENCE.md) | **外部参考审阅**：ANR 的 DLSS-G 契约/时序/降级/测速，以及 §14 的架构适配性复核（P0 只有跳帧→reset 原样保留） |
| [`../docs/design/FG_OUTPUT_METRICS.md`](../docs/design/FG_OUTPUT_METRICS.md) | **输出质量度量**：现状审计、可观测性边界、M1–M22 指标定义、决策映射、落地顺序（数学见 `include/mgpu_output_stats.h`） |
| [`../docs/design/SYSTEM_METRICS_INVENTORY.md`](../docs/design/SYSTEM_METRICS_INVENTORY.md) | **全系统指标清单**：E/I/C/T/P/F/X/Q 九组信号、数据 schema（run/frames/windows/events）、成本预算、落地顺序 |
| [`../docs/design/DF_CONTROLLER_FIXES_2026-11-28.md`](../docs/design/DF_CONTROLLER_FIXES_2026-11-28.md) | **控制器修正**：探针守卫量纲、换档驻留、探针抑制升 k、探针窗口缩短（含 11-28 实测依据） |

## v1 范围（必须全部具备）

1. **独立工作空间/构建/发布/协议**：不与 lock_frame 混用；独立 mapping 名 + magic + `Flavor`。
2. **producer 端 Present 回压**：按 consumer 的 `df_presented_seq` 信用等待，复刻单卡 FG
   的 present 队列；无 consumer/超时自动解压。
3. **consumer ready-frame 队列 + vblank presenter**：显示节拍固定，coast/drop 有界。
4. **C-target 控制器**：`k=ceil(C/f)`，固定 k 在 epoch 内；producer 把输入压到 `C/k`；不逐帧换档。
5. **复用已证明的数据面**：WGC 颜色、marker 配对、MV/depth codec、UI mode 4、XeFG/XeLL。
6. **观测**：`q`/hold run/switch/presents-vblanks/content age/`bp_wait`/pair/overhead。
7. **低延迟范围**：v1 用 swapchain waitable 锚 vblank + 保留 XeLL 标记；
   **不引入 Reflex/Anti-Lag**（Reflex 是游戏侧、Anti-Lag2 看不到 consumer 生成帧）；
   `SetReflexSync(k)` 留作 P2。

## 计划目录（实现时创建）

```text
dynamic_frame/
  build.sh build.bat release.sh
  version.h
  modules/        # 从 lock_frame fork，独立演进
  producer/       # 独立 fork；Present 回压
  faker_fg/       # 独立 fork；DLSSG 车道/marker/UI
  ui/             # dynamic_frame_ui.exe
  include/shaders/scripts/tests/docs/
```

## C2 presenter（prototype）

```bash
dynamic_frame.exe --mode 3x --interp 2 --fg-rt-mode auto --df-presenter ...
```

`--df-presenter` 使用 C2.1 的 post-pair ready queue（Q=2）：capture 侧先做 marker
配对，presenter 在固定 `(k+1)*vblank` tick 取最旧一项，`run_frame` 跳过重复配对；
真实 Present 后推进 `df_presented_seq`。**post-copy**（拷贝/解码后入队）的拆分是后续
C2.2；producer 回压在 C3。

## C4 C-target（A/B）

```bash
dynamic_frame.exe --mode 4x --interp 3 --interp-start 2 --unlock-mfg \
  --df-presenter --fg-rt-mode auto ...
```

`--interp 3` 把 DLL 容量解锁到 4x，`--interp-start 2` 从 3x 起步；
`df_control_tick` 每秒按 `k=ceil(C/f)` 在 2/3/4x 间选择（40/60 边界 3% 滞回），
presenter tick 和 producer 信用目标随 k 更新。

## 规则

- 同一游戏目录只能安装一套（`fakerFG.dll` / `xess_mfg_producer.dll` 名字固定）；
  `dynamic_frame_ui.exe` 负责检测/备份/`Flavor` 校验。
- 配置、日志、profile 全部 `dynamic_frame_*` 前缀；不读写 `lock_frame_ui.ini`。
- 构建脚本只引用 `dynamic_frame/` 与 `third_party/`；禁止 `../lock_frame`。
