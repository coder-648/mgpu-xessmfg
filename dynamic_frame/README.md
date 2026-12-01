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
| [`docs/NEXT_SESSION_2026-11-29.md`](docs/NEXT_SESSION_2026-11-29.md) | **下一段对话从这里开始**：部署现状（df_test 仍是 0.1.17 `e7f5130c…`）、这一轮做了什么、四个关键数字、**按优先级排序的三步（画质 L2 两处缺陷 → `I_game` 下行 → 切档时序）及精确代码位置**、已知限制、阅读顺序、提交建议。**§3① 已在源码 0.1.18 落地**（L2：1x 非法时整条跳过 + 运动 dwell，离线回归 `tests/df_ladder`），待构建后真机验收 |
| [`docs/PLAN_R16_CAPABILITY_2026-11-29.md`](docs/PLAN_R16_CAPABILITY_2026-11-29.md) | **R16 落地规划**：把 `f_cap` 从「能力上界」改成「可达速率」——P0 S3 钳制（消除「余量大仍换档」）、P1 换档归因与欠供封档、P2 epoch/prepare、P3 阶跃升档试验、P4 能力区间 + 鲁棒带；含 `tests/df_cap` 设计与 `df_69/70/71` 判据、5.5 人日里程碑、风险与回滚 |
| [`docs/FINAL_FORM_2026-11-30.md`](docs/FINAL_FORM_2026-11-30.md) | **最终形态（0.1.43 → 0.1.66）**：当前生效的规则 + **每条规则对应哪次真机翻车**（R14→R63 的因果链）；§14 是 VRR 达标数据，§15 是 R63 默认基线落地 |
| [`docs/BASELINE_R63_2026-11-30.md`](docs/BASELINE_R63_2026-11-30.md) | **R63 基线**：默认值矩阵（VRR + k-pin + auto 窗口）、退出口、`df_89` 验收、现存问题与优化顺序 |
| [`docs/ALGO_REVIEW_R64_2026-12-01.md`](docs/ALGO_REVIEW_R64_2026-12-01.md) | **R64 算法回顾**：88/89 稳态数据、探针调度/TTL/k-pin 迟滞/idle 门的问题与 0.1.67 改动、真机验收计划与 backlog |
| [`docs/HANDOFF_2026-12-01_R73.md`](docs/HANDOFF_2026-12-01_R73.md) | **R73 交接（新对话从此开始）**：0.1.75 当前状态、R63–R72 时间线、FG gate/1X 链路、已知风险，以及“双卡 FG 链路遵循 fakerFG 输入门控启停”的显式状态机设计任务 |
| [`docs/TEST_PLAN_R64_2026-12-01.md`](docs/TEST_PLAN_R64_2026-12-01.md) | **R64 测试规划**：S0–S5 六个互不重叠的场景、独立脚本（df_89–df_94）、逐组判据、作废条件与分析命令 |
| [`docs/RUN_PLAN_T4_2026-11-29.md`](docs/RUN_PLAN_T4_2026-11-29.md) | **T4 真机验收计划（0.1.22）**：5 组（stale probe / 限帧 50·55·59 / cap-hold A/B / 限帧掉落 / 回归）、每组数字判据、必看新字段（`K_underfill`/`K_f_avail_hz`/`K_capped`/`bound_by`）、数据卫生、分析命令、失败分诊树、55 min 时间表、报告模板 |
| [`docs/TEST_PLAN_R16_2026-11-29.md`](docs/TEST_PLAN_R16_2026-11-29.md) | **R16 测试规划**：T0 静态结构、T1 纯函数真编译（12 + 8 例）、T2 状态机仿真（S1–S11：stale probe / 封档 / epoch / 影子区间）、T3 事件与指标契约、T4 三组真机（`df_69/70/71`）+ 回归；含通过标准与 2.5 天工时 |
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
| [`docs/RUN_PLAN_ROUND9_2026-11-28.md`](docs/RUN_PLAN_ROUND9_2026-11-28.md) | **第九轮：波动帧率（F 组 2 组 8 分钟，脚本已建未跑）**：`df_42`（不锁）+ `df_43`（50 限帧），探针周期 8 s 是唯一变量；判据表（换档 ≤0.2/s、slip ≤3/s、探针 max/min >1.3）、死区 0.6 fps 滞回的算术、两个预期失败模式（探针撞 hitch / 死区边界穿越）与各自的处置方案 |
| [`docs/RUN_PLAN_ROUND10_2026-11-28.md`](docs/RUN_PLAN_ROUND10_2026-11-28.md) | **第十轮：完整验收（18 项 / 每项一个独立脚本 / 约 50 分钟，一键 `df_54_suite_r10.bat`）**：R 回归（v3.10 深度曲线/台阶/上限/1x）→ D 出厂默认值与延迟预算（`df_46`–`df_48`）→ B beat-first 的精确边界（55 档 10 repeats）→ F 波动（`df_42/43`）→ Q 画质阶梯首次真机（`df_44/45`，含 L2 被夹回 2 的设计缺口）→ E 长跑/vblank/120 输入的 1x 负向验证/自由帧率 1x；三个场地、判据总表、分析命令、收盘六表 |
| [`docs/ROUND10_RESULTS_2026-11-29.md`](docs/ROUND10_RESULTS_2026-11-29.md) | **第十轮结果（18 组，17 组有效）**：深度曲线 40.0/63.9/120.5 ms；**画质 L2 结构上不可达**（`g_dm_mv_hist` 在控制器读之前被 `dm_emit_derived` 清零，含行号与修法）；beat 在 55 上被探针 ±4% 推着 2↔3 翻 9 次；`kd=1` 把管线饿死（延迟 39.8→74.6 ms）；`--df-vblank` 花 49 ms 买不到 slip；每次探针 ≈ 6.5 次 alt；重复性 ±2/s；R11 三项改动与重跑清单 |
| [`docs/SANDBOX_SIM_2026-11-29.md`](docs/SANDBOX_SIM_2026-11-29.md) | **动态场景归因 + 控制回路沙盒（已实现）**：四类缺陷按贡献排序（内容率量化 = 设计；探针 2.86 Hz 量化 vs 0.6 Hz 死区 = 实现；8 s 采样错过峰值 = 实现；beat 无迟滞 = 设计+实现）；`tests/df_sandbox/` 16 条断言、8 个场景、`--measure perfect\|real` 分离测量与设计；明确列出沙盒答不了的（kd、slip 绝对值、伪影）与抽 `df_control_core.h` 的治本路径 |
| [`docs/DATA_RATE_2026-11-29.md`](docs/DATA_RATE_2026-11-29.md) | **采集频率 vs 决策频率**：逐项列出每个控制输入的更新率（pending/waitShare 每帧、c_in/GPU busy 250 ms、**f_cap 1 点/8 s**）与分辨率（探针 2.86 Hz vs 死区 0.60 Hz、输入间隔 1 ms）；沙盒实测"只换估计器"：beat56 13→0 次、内容 49.3→**56.0**，探针散布 5%→0.3%；提出**逐帧自由速率重建** `f≈1/(Δt_pub−wait)`（`pub_qpc` 已是 µs、`wait_us` 每次 Present 已有）与 CUSUM 变化检测；给 6 步落地顺序与每步验收 |
| [`docs/RUN_PLAN_ROUND11_2026-11-29.md`](docs/RUN_PLAN_ROUND11_2026-11-29.md) | **第十一轮：估计器验收（9 组 27 分钟，一键 `df_62_suite_r11.bat`）**：四对"只差估计器"的 A/B（55 fps 最坏情况 `df_56`/`df_57`、交付配置 `df_36`/`df_55`、台阶 `df_38`/`df_58`、波动 `df_43`/`df_59`）+ kd=0 门控 `df_60`；判据表（`K_f_cap_src=4` 占比、`K_f_free_frame_hz`、探针相邻差 <1 Hz）、无效判据、三种结果分支（含"pframe 过冲就关掉它"的回退） |
| [`docs/ROUND11_RESULTS_2026-11-29.md`](docs/ROUND11_RESULTS_2026-11-29.md) | **第十一轮结果（E1–E4/E7–E9，台阶未跑）**：探针端点差分 ✅（不再有 2.86 Hz 格子）；**pframe 高估约 2×**（src=4 窗口 84–100% 都 >1.2×探针，p50 95–104 vs 50），把 k 推到 2，换档 0→6~22；已默认关闭并加"单样本 1.25× 硬闸门 + 三次即整会话关闭"；kd=0 门控 ✅ |
| [`docs/DECISION_PROCESS_2026-11-29.md`](docs/DECISION_PROCESS_2026-11-29.md) | **独立决策中控（df_brain）设计**：能解决可观测/可热更/采样与决策解耦/隔离，**不能**解决反事实观测、3 档执行器、换档代价；共享页单写者 + cache line 隔离 + 探针必须由消费者执行；`DfCmd` seqlock 契约；三步（影子→接管→高频）与每次失败的三个契约要求（多源并排、推导量先 shadow、常量外置）。**当前状态：待定**（先验证修复，再决定是否上） |
| [`docs/RUN_PLAN_ROUND12_2026-11-29.md`](docs/RUN_PLAN_ROUND12_2026-11-29.md) | **第十二轮：验证 pframe 修复（7 组 22 分钟，一键 `df_63_suite_r12.bat`）**：V1/V2（55 固定，期望换档 22→0）、V3/V4（50 交付配置，6→0–2）、V5（`--df-pframe` 门控，越界 ≤3）、V6/V7（台阶，补上一轮缺的两组）；判据一条命令 `df_rate_check.py`，并附"上一轮数据跑出来的 FAIL 三行"作对照 |
| [`docs/PER_FRAME_CONTROL_2026-11-29.md`](docs/PER_FRAME_CONTROL_2026-11-29.md) | **每帧决策的边界与设计**：每帧**算**可以、每帧**改倍率**不行（XeSS-FG 明说昂贵）；三层频率（L0 每帧跟踪 / L1 每帧算但 100–250 ms 采纳 / L2 受 dwell+成本闸门）；`J(k)` 成本模型（画质/节奏/延迟/换档成本），用 V6 数据算出"为 1.7% 节奏丢 33% 内容率"；S1（`I_game` 驱动下行 + 门槛 0.96）→ S2（CUSUM/预测）→ 必要时影子中控 |
| [`docs/SWITCH_TRANSITION_2026-11-29.md`](docs/SWITCH_TRANSITION_2026-11-29.md) | **切档过渡：为什么现在能看见，怎么做到无感**。实测一次切档 = **2–4 个窗口 hold 被打散到 1/2/3/4 桶、alt 1.7–2.3×**；三个非瞬变量（供给/补帧处理/tick 相位）现在同拍改掉；五段时序 P0 决定→**P1 静默（pending≤1，超时 300 ms 放弃）**→P2 在 vblank 边界提交→P3 摆动批次不入裁决→P4 锁定；**输入目标斜坡**（60→54→48→43→40）；不稳定判据（IQR<6%、CUSUM）+ `E[J(k)]`（`w_u>w_r`，30–40 快摆选 k=4）；switch journal 学 `switch_cost` |
| [`docs/SCENARIO_MODEL_2026-11-29.md`](docs/SCENARIO_MODEL_2026-11-29.md) | **真实场景建模（已实现 `tests/df_sandbox/timeline.py`）**：只建"时序链 + 状态机"（Game 管线深度导致 wait/render 重叠 = pframe 2× 的根因、credit、FG 换倍率 `call_us`/`degrade`/相位重锚、面板量化），不建画面与 XeFG 内部 pacer；`--mode immediate|choreographed` 直接对比切档时序：immediate 第一批跨 **4** 个 vblank、`first_clean=2`；choreographed 正好 **3**、`first_clean=1`；输出与真机同构，`df_switch.py` 可直接读 |
| [`docs/RUN_PLAN_ROUND13_2026-11-29.md`](docs/RUN_PLAN_ROUND13_2026-11-29.md) | **第十三轮：在动态场景里成对量切档代价（`df_65`/`df_66`，约 12 分钟）**：同一动态场景跑两遍（B 只多一个 dev 开关 `--df-force-k-cycle`），用 `df_switch.py --pair` 做差分 `alt_B − mean(alt_A | 同 k、同 I_game 桶)`，第一次把"切档代价"与"场景变化"分开；`df_64` 降为可选的"纯净仪器"；判据表 + 三种结果分支（代价≈0 就把 T1 降级、优先做每帧决策） |
| [`docs/DATA_PLAN_2026-11-29.md`](docs/DATA_PLAN_2026-11-29.md) | **数据采集规划（2026-11-29）**：14 个数据面的现状/缺口/补法/优先级（**逐发布 trace、探针窗口事件、intent 实测、V4 修复）**；8 个采集批次（P0–P7，约 48 min，10 分钟版 = P1+P2）；数据卫生清单；采完的固定分析顺序 |
| [`docs/ROUND14_RESULTS_2026-11-29.md`](docs/ROUND14_RESULTS_2026-11-29.md) | **第十四轮结果**：`SetNumInterpolatedFrames` **p50 2–9 µs**（切档贵在节拍不在调用）；trace 量出 **56% 的帧周期在等我们**、`Δpub−wait` 给出 1.9× 的假自由速率（pframe 失败的定量根源）；`df_66` 40 次强制切档 → **+2.88 alt/窗、约 0.5 s 恢复（degrade=14 标定，G1/G2a 通过）**；**画质阶梯两处缺陷**：L2 被夹回 k=2（hold3 98%→16%）、L2 无迟滞（15 次/分钟 toggle）；`df_36` 0 换档 / hold3 99.0% |
| [`docs/ROUND12_RESULTS_2026-11-29.md`](docs/ROUND12_RESULTS_2026-11-29.md) | **第十二轮结果：修复成立**。V1–V4 全 PASS（55/50 的换档 **22→0 / 6→0**，hold3 93.5–98.7%，延迟 40 ms，`src=4` 与 `K_f_free_frame_hz` 全 0）；V5 门控日志出现但越界 5 窗（0.1.12 已修计数）；**V6/V7（手动三段时序）揭示台阶瓶颈不在估计器**：下行 19–21 s 要等探针，上行被 58.8 的死区边界卡住（真实 58.7–59.0，内容 60 vs 40） |
| [`docs/PLAN_ALGORITHM_ITERATION_2026-11-28.md`](docs/PLAN_ALGORITHM_ITERATION_2026-11-28.md) | **算法迭代计划（A–E 五阶段）**：队列深度硬边界 / 补 `1x` 与输入率下限两个工作点 / 提交精度与 LATL / V3 成本闸门 / beat_max；每条都有依据、改法、验收与成本，另附"明确不做"清单 |
| [`docs/OPTISCALER_MFG_REFERENCE_2026-11-28.md`](docs/OPTISCALER_MFG_REFERENCE_2026-11-28.md) | **OptiScaler 的 MFG 实现参考**：它的动态 k 控制器（819 行状态机的规则摘要）+ 为什么我们不需要它（我们能限速、它不能）+ 能借的四条（`waitShare` 判据 / `combined_sleep` / 每张赚 30% / 失败退避）+ 一条试过不成立的换算 |
| [`docs/RUN_PLAN_ROUND5_2026-11-28.md`](docs/RUN_PLAN_ROUND5_2026-11-28.md) | **第五轮测试计划（8 组 22 分钟）**：T1 基线 / T2 beat A/B / T3 MV 网格 / T4 相位锁 / T5 队列延迟 / T6 2x 冻结修复 / T7 MV 离线定量 / T8 jitter 声明；每组的唯一变量、数据判据、无效判据、以及它解锁哪个决策 |
| [`docs/HANDOFF_2026-11-27.md`](docs/HANDOFF_2026-11-27.md) | 上一版交接（C0–C4 落地过程） |
| [`scripts/cp2077_df_test/README_DF_TEST.md`](scripts/cp2077_df_test/README_DF_TEST.md) | **CP2077 真机测试包**：部署脚本、`df_*.bat`、每组判据与排障 |
| [`scripts/analyze_windows.py`](scripts/analyze_windows.py) | **离线分析器**（不部署）：按 `k` 分组、剔除换档窗、用 `T/V` 预测 hold 分布并与 `M5_hold*` 对照（Q1/Q5/Q7）；自检在 `tests/windows_analyze` |
| [`scripts/df_solver.py`](scripts/df_solver.py) | **清装决策层求解器**（不部署）：`solve` 把 `(c_in, f_cpu, c_out)` 变成 `(C, k, f_render, L_r, L_c)`；`replay` 对 `metrics/<stamp>/` 回放"按新模型会选哪个 k"；自检在 `tests/df_solver` |
| [`scripts/df_wave.py`](scripts/df_wave.py) | **波动组判据汇总**（不部署）：`K_probe_free_hz` 去重样本的散布（max/min）、`K_k_switches` 次/秒与方向反转、`events.jsonl` 的 `f_cap` 抖动/来源、按 k 的帧级 slip（复用 `df_smooth.py`）；给 F1/F2 的 PASS/WARN/FAIL |
| [`scripts/df_rate_check.py`](scripts/df_rate_check.py) | **估计器修复判定**（不部署）：`K_f_cap_src=4` 的占比与 `f_frame/probe` 比值、探针"格子"（相邻差）、换档/秒；默认组出现 pframe 或越界即 FAIL，`--expect-pframe` 给实验组用；自检在 `tests/df_rate` |
| [`scripts/df_switch.py`](scripts/df_switch.py) | **切档代价**（不部署）：按 `k_switch` 切 ±1.5 s，给出 alt 前→后、hold 五桶、`pending`、之后 6 批的 `out_vb` 与 `first_clean`、`K_interp_call_us` 汇总；旧版 frames.jsonl（时间戳不同源）自动跳过逐批部分；自检在 `tests/df_switch` |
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
