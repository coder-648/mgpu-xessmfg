# 下一段对话从这里开始（2026-11-29 收尾）

> 一句话：**pframe 的伤害已消除、估计器链路已验收；"画质阶梯 L2"的两处缺陷已在源码 0.1.18
> 修好（L2 无 1x 时整条跳过 + 运动 dwell），待 `df_68_suite_r15` 真机验收；剩下的是台阶响应
> （S1）与切档时序（T1）。**

## 0. 当前状态（唯一权威）

```text
consumer  0.1.17   e7f5130ce25374c75603c757490892b1   （已部署到 df_test\）
producer  0.1.8    a7896dde6143b60e875d4fed29466880   （已部署到 bin\x64\）
回滚备份  df_test\backup_20261129_065925_v0117\       （上一版 consumer）
脚本      df_test 里 71 个（R14）；仓库 72 个（新增 df_68_suite_r15.bat 待部署）
新增文档  40 个（本目录），入口见 §5
-------------------------------------------------------------------------------
源码      0.1.18：§3① 的两处 L2 缺陷**已修**（未构建/未部署；df_test 里仍是 0.1.17）
```

## 1. 这一轮做了什么（按层）

| 层 | 内容 |
|---|---|
| **估计器** | 输入速率改**时间戳跨度**（`(n−1)/span`）；探针改**端点差分**（`dpub/(t_last−t_first)`，QPC µs）；逐帧自由速率 pframe **默认关闭**（真机高估 2×，已加单样本硬闸门） |
| **度量** | `frames.jsonl` 时间戳与 windows/events **同源**（以前差 12,000,000）；`K_interp_call_us`；`K_f_free_frame_hz`；`K_intent_est_hz`（S3 实测限帧）；`events.jsonl` 新增 `kind=probe`；`trace.jsonl`（`--df-trace`，逐发布 `t_ms/pub_ms/wait_us/k/pending`） |
| **bug** | `V4` 运动能量被 012 清零 → 控制器改读独立快照 `g_df_mv_hist`（画质 L2 第一次能触发） |
| **工具** | `df_rate_check.py`（估计器健康，PASS/FAIL）、`df_switch.py`（切档代价 + `--pair` 差分）、`df_wave.py`；沙盒 `tests/df_sandbox/sim.py`（策略）+ **`timeline.py`**（时序链：管线深度/credit/FG 换档成本/相位）+ `replay_gate.py`（G1/G2 闸门） |
| **脚本** | R9–R14 共 ~26 个新脚本 + 4 个套件（`df_54/62/63/67`）；`--df-trace`、`--df-force-k-cycle`（dev） |
| **测试** | `df_scripts` 948、`df_ladder` 37、`df_sandbox` 19、`df_switch` 11、`df_rate` 10、`df_wave` 21 —— 全 0 失败 |

## 2. 四个关键数字（第十四轮 collect_20261129_213036）

| 指标 | 值 | 意义 |
|---|---|---|
| `SetNumInterpolatedFrames` | **p50 2–9 µs**（一次 18.4 ms） | 切档的代价**不在调用**，在节拍落定 |
| trace 的 `wait` | **14.4 ms / 24.75 ms 间隔（56%）** | 我们的等待占一半以上；`Δpub−wait` 给 1.9× 假速率 → pframe 失败根源 |
| 切档代价 | **+2.88 alt/窗，约 0.5 s（14 批）恢复** | `df_66` 40 次强制切档；模型 `degrade=14` 标定后 G1/G2a 通过 |
| 交付基线 `df_36` | **0 换档、hold3 99.0%、alt 0.56、37 ms** | 目前最好的一次 |

## 3. 下一步（按优先级，**代码位置已定位**）

### ① 画质 L2 两处缺陷（最优先，约 30 行）

| 缺陷 | 证据 | 位置 | 修法 |
|---|---|---|---|
| L2 设 `k=1`，`--df-allow-1x` 未开时被 `k<2 → 2` 夹回 | Q1：`hold3` 98%→**15.7%**、alt 14.8 | L2 分支 `160_main.inc:2286-2305`；clamp 在 **2450** | `f_q>0 && !allow_1x` 时**整条阶梯跳过**并打 `df ladder: skipped (1x not allowed)` |
| L2 无迟滞（只看上一窗 >2% 快速运动） | Q2：180 s **45 次** toggle（判据 ≤2/分钟） | 同上（L2 直接 `k_new = 1`） | 加 dwell：运动持续 ≥1 s 才进 L2；进/出各锁 3 s（复用现有 dwell 机制，注意它在梯队的**之后**） |

**① 已落地（0.1.18，`160_main.inc` 约束 ⑤，约 90 行含注释）**

| 缺陷 | 现在的行为 | 日志（各一次/成对） |
|---|---|---|
| ① `k=1` 被夹回 2 | `f<f_q` 且 `!allow_1x` 时**整条阶梯跳过**，`k_new` 保持速率决策的结果 | `df ladder: skipped (1x not allowed) - f=40.0 < f_q=55.0, motion X% fast, but k=1 would be clamped back to 2; keeping k=3` |
| ② 无迟滞 | 进入要连续 ≥1 s 快速运动**且**距上次变化 ≥3 s；退出要连续 ≥3 s 非快速；进/出各锁 3 s（最短来回 ~7 s） | `df ladder: L2 … (X% fast for >=1 s)` / `df ladder: L2 exit - motion stayed low for 3 s, back to k=3 (re-entry locked 3 s)` |

实现要点：状态是 `160_main.inc` 约束 ⑤ 里的四个 static（`s_l2_active` / `s_l2_lock_until` /
`s_l2_fast_since` / `s_l2_slow_since`），**不**复用 `dwell_until`（那个在决策拍最前面，
约束 ⑤ 在它之后才执行）；`f>=f_q` 的拍会把状态清零并交还速率决策（静默期保留）。
`k<2 && !allow_1x -> 2` 保留为最后一道防御，不再承担 L2 的语义。
离线回归：`bash tests/df_ladder/run.sh`（37 项：源码断言 + 与 C++ 同构的状态机仿真
（Q2 的三种抖动形状、进入/退出成对、f_q 边界抖动）+ **真代码编译**：把约束 ⑤ 原文
抽出来用 g++ 编译运行，验证 1 s 进入 / 3 s 退出 / 1x 非法时全程 k=3）。

**验收**（构建并部署 0.1.18 后）：双击 **`df_68_suite_r15.bat`**（约 10 min，三组一键）——
`df_44_quality55` → 恰好一行 `skipped (1x not allowed)`、`K_fg_off=0`、`F_xn=3.00`、
`K_k_switches` 不增；`df_45_quality55_1x` → `df 1x:` ≤2 次/分钟、`L2`/`L2 exit` 成对；
`df_36_depth2` → 仍 0 换档、hold3 ≥98%。脚本自带版本护栏（日志里必须是 0.1.18），
`DF_SKIP_Q2=1` 可只跑 Q1+R1。想复跑 R14 基线仍用 `df_67`（它要求 0.1.17）。

### ② S1：`I_game` 驱动的即时下行（约 20 行）

连续 3 拍 `I_game_ms > 1.2×目标` → 立刻单步升 k（不等探针）。依据：R12 台阶 19–21 s，
而 `I_game` 是 40 Hz 的量。验收：`df_38` 台阶到位时间 ≤3 s。

### ③ T1：切档时序（静默 → vblank 边界提交 → 摆动批次 → 锁定）

依据：本轮 +2.88 alt/窗、0.5 s 恢复；`timeline.py --mode choreographed` 显示第一批可从 4 vb
压到正好 k、`first_clean` 2→1。验收：`df_66` 的 `switch cost` 与 `first_clean`。

## 3.5 下一轮（R16/R17/R18）：能力 → 可达速率 —— **已落地，0.1.21**

R16 的规划与落地状态见
**[`PLAN_R16_CAPABILITY_2026-11-29.md`](PLAN_R16_CAPABILITY_2026-11-29.md)**（§0.5 是逐文件清单
与四处落地偏差）。测试规划见 **[`TEST_PLAN_R16_2026-11-29.md`](TEST_PLAN_R16_2026-11-29.md)**：
T0 静态、T1 纯函数真编译、T2 状态机仿真、T3 契约、T4 三组真机（`df_69/70/71`）。

已实现：P0 可达速率钳制（粘性 `f_avail`，120 s）、P1 换档归因 + 欠供型封档、
P2 epoch 消费（`DfSync.generation`）、P3 从失败试验取 `f_avail=out/to_k`、
P4 能力区间（默认 off，可 `shadow`/`on`）。

R17（0.1.20）从真波形矩阵里修掉第二个问题：**稳态欠供**（能力掉到网格以下后
`out≈116` 可持续 25% 的时间）。修法是连续 2 拍 `out<0.98R`（且非 beat/1x、
消费卡不忙、单帧成本 <1 vblank）→ 记为可达证据；开关 `--df-underfill-guard=0`，
指标 `K_underfill`。矩阵：25%→3.3%（base62@30 s）、20%→1.0%（base60@30 s）。
"证据驻留"方案被证伪（欠供 2%→34%），不采用；3 拍确认也被否（错过 2.95 s 波谷）。

R18（0.1.21）把模型推到更真实：探针量化（2.86 Hz 步长）不制造 churn（反而更稳）；
但**单次污染探针能解除欠供封档**（7 次尝试/180 s）→ 解封与推翻 `f_avail` 改为要求
**连续两次**探针（S20 → 2 次，S6 多等 8 s）。探针中位数（3 样本）换档更少但升档更慢，
只留模型旋钮，不进默认。

R19（测试基础设施）：把 R16–R18 的控制器放进 `df_sandbox` 的物理闭环
（`tests/df_cap/physical.py`：credit/深度门/vblank/350 ms 探针窗口）。合并当场抓到
"桥只传最新探针 → 连续两次永远不成立 → f_avail 被 30 永久钳住"的 bug；修好后
`step_up` 正确收敛到 k=2，切档代价有了 0.5 s/次的单位。物理层的换档率（wave_edge
1.5 次/分）与理想模型（9.2）不同，说明之前的换档率判据应从物理模型取数。

R20（0.1.22）：物理模型补上切档打散（first_clean 501 ms）、消费卡成本（A18b/A11 同构）、
探针追赶突发（66.1 vs 62，accept 收住）和真机回放（`tests/df_cap/replay.py`）。
S31 抓到一个真 bug：消费卡跟不上时 capped 证据会误归因给游戏 → C++ 加 `capped_attr_ok`。

**T4 真机验收计划与脚本已就绪**：[`RUN_PLAN_T4_2026-11-29.md`](RUN_PLAN_T4_2026-11-29.md) ——
5 组（`df_69` stale probe / `df_74/75/76` 限帧 50·55·59（单场景） / `df_77/78` 监督者 A/B /
`df_72` 限帧掉落 / 回归）+ 数字判据 + 失败分诊 + 报告模板。4 个脚本已生成并通过
`df_scripts` 1010 项结构检查（版本护栏 0.1.22）。下一步：构建 0.1.22 并按 §4 顺序执行。

R21（0.1.23）：T4 第一轮（`collect_20261130_011521`）抓到两个真 bug —— L2 在
`f_cap=54 << 120` 时仍关 FG（变成 120 Hz 里 55% 重复帧）、k=1 时探针被禁用（进了 1x
就出不来）。已修（L2 要求 `f_cap >= 0.98R`；`probe_allowed = cur >= 1`）、已构建部署
0.1.23；需重跑 71（A/B 都先 60→50）、72（场景必须能到 60）、45（应看到 L2 blocked）。

R22（0.1.24）：T4 第二次 df_71（限帧 60）发现 probe 在 57.3–59.3 抖、k=2 门槛 58.8
正好在均值上 → 2↔3 钉不住。修法：决策值 `min(最新, 近3中位)` + 离开门槛 0.97→0.96
（迟滞带 2.4 Hz）。已构建部署 0.1.24；重跑 71 应看到 k=2 稳定。

R24（0.1.26）：T4 第三次 df_71（60 限帧）显示实测 58.6–58.9 正好压在旧迟滞带右边界
（57.6–58.8）上：57.3 踢出 k=2、58.6 进不来。带下移到 0.95/0.97 = [57.0, 58.2]；
69/71 探针 5→8 s。已构建部署 0.1.26。

R25（0.1.27）：T4 第四次 df_71（`71_off_20261130_014413`，60 限帧）暴露**半速塌陷**：
探针 58.86 → k=2 正常 3 s，9.4 s 探针放开 350 ms 把游戏打进 vsync 半速（I_game 恒
33.2 ms = 30 fps，out=60 即 50% 面板），**37 s 无人回收**（K_underfill=0，因为
wait_share=0.66-0.72 被判成"我们在限流"）。修法：欠供门加 `starving`（输入 <85% 目标）、
`cur==2` 且输入 <70% 目标判为半速病态（`f_avail=0.93×60`、封印 k<=2 180 s）、
k=2 不再探针、退避容差 3%/上限 60 s。已构建部署 **0.1.27**（脚本护栏同步）。

R26（0.1.28）：T4 第五次 df_71（`71_off_20261130_015957`）显示 **60x2 ↔ 30x2 往复**，
K_underfill 全程 0。三个根因：① `out_hz_now` 是 **presents**（k=2+30 fps 时 presenter
重复补满，presented/refresh 恒等 120），判据改用**内容速率 k×f_est**（0.90R）；
② 探针端点法把"释放→首次发布"的一个 vblank 摊到整个跨度，系统性低估 1.7%
（58.89 vs 真实 59.9）→ 改用 per-pub 环形的**中位间隔**；③ 带宽 0.95/0.97 比测量噪声
还窄 → **0.90/0.93**（7%/10%），降档裁决 0.90R。封印 180→600 s 递增，探针 ≥64.8
（用户把限帧抬到 70）时立刻解封。已构建部署 **0.1.28**。

R28（0.1.30）：第七次 df_71 把 `I_game` 与 `bp_wait` 并排看，证明"24/35 fps"是**我们自己的
等待**（52-59 s：41.6 ms 里 30.1 ms 是 credit/深度门；扣掉是 11.5 ms ≈ 87 fps）。锁的闭合点
是 `frameRenderTime` 被喂了被污染的 `game_median_ms()`（45 ms -> XeFG 3 张摊 1.8 vblank ->
输出 66.7 -> presented 慢 -> 深度门更久）。0.1.30：`rt×(1−waitShare)`、欠供归因用
`free = f/(1−wait)`、`df lock:` 诊断、删掉建立在错误观测上的 half-rate 特判。已部署。

**R30 真机计划已就绪**：[`RUN_PLAN_R30_2026-11-30.md`](RUN_PLAN_R30_2026-11-30.md)（5 组 / 约 17 min）。
前置已完成：新增 `df_77_sup_legacy.bat` / `df_78_sup_aimd.bat`（legacy vs aimd，各 120 s）与 `--df-aimd-low=<pct>`
（默认 0.97，55 限帧那组要用它对比"要 120 输出"还是"要 55 基础内容"）。

**0.1.43 已达到基线**：`df_36` 172 窗里 k=2 占 168、`df aimd:` 只有启动 1 行、
content 118-120、period p50 16.67 ms、菜单 2 窗 idle（period 33.3）。最终形态与
因果链见 [`FINAL_FORM_2026-11-30.md`](FINAL_FORM_2026-11-30.md)。
**VRR 待统一测试**（`--df-pace=vrr --df-vrr-min/max`），之后按 §4 收尾：VRR credit、
idle 1x 直通、1x 无缝、探针周期 20-30 s。

R29（0.1.31）：影子模式（`tests/df_cap/shadow.py`，3 份真机）证明 `own` 中位数 95-99 fps
（面板只要 40-60），k 几乎从不是瓶颈；pacer 锁才是。于是决策核心换成 **AIMD 监督者**：
`content = f_est*k`、`own = f_est/(1-waitShare)`，每拍 ±1 档（3 s dwell、降档失败封 60 s），
`f_cap` 的四来源估计链不再决定 k。锁刚出现（<3 拍）先不动 k，让 140 的 rt 修正生效。
`--df-supervisor=legacy` 一键回滚。已构建部署 **0.1.31**。

离线测试 **T0–T3 已完成**：`tests/df_cap` **214 项**全绿（`bash tests/df_cap/run.sh`），
其中 T1 抽 040 的真代码编译并与 `sim.py` 逐例对照；T2b 复用 `tests/df_sandbox/sim.py`
的 `wave_slow / wave_edge / step_up` 真波形；T2g（S37/S38）复现 vsync 半速与健康对照。
剩 T4：R25 之后需重跑 `df_71`（看 `bound_by=halfrate`、2 s 内回 k=3、3 min 不回 k=2）。

## 4. 已知限制 / 不要再试

- **pframe 别开**：`--df-pframe` 仍会 2× 高估（真机两轮都复现），除非公式重写。
- **单次 120 s 分辨不了 <2/s 的 slip**：A/B 要 3 次或 ≥300 s。
- **`I_intent_hz` 恒 0** 是"游戏没报"，不要当 bug；用 `K_intent_est_hz`（只在 S3）。
- **XeFG 内部排布 / 画质伪影 / 输入→光子**：进程内无解（PresentMon/眼睛/高速相机）。
- **GPU 每输出帧时间**：只有 1 Hz 代理 `G2_ms_per_out`；真值要 timestamp query（单列工程）。

## 5. 新对话的阅读顺序（按时间成本）

```text
1) 本文（1 分钟）
2) docs/ROUND14_RESULTS_2026-11-29.md        最近一次真机数据与两处画质缺陷
3) docs/SWITCH_TRANSITION_2026-11-29.md     切档时序设计（T1）
4) docs/PER_FRAME_CONTROL_2026-11-29.md     每帧决策的边界（S1/S2）
5) docs/SCENARIO_MODEL_2026-11-29.md        模型与标定（degrade=14）
6) docs/DATA_PLAN_2026-11-29.md             数据面现状（谁已补、谁还缺）
7) docs/HANDOFF_2026-11-28.md §9.9.1–9.9.13 全部历史结论（含被推翻的）
```

## 6. 未提交与提交建议

`git status`：**17 改 + 50 新增**，全部未提交（含二进制构建产物未入库——`build/` 被 .gitignore
覆盖）。建议按主题拆三次提交：

```text
1) feat(dynamic_frame): 0.1.10–0.1.18 估计器/度量/探针 + 画质 L2 两处修复（modules + producer + version）
2) test(dynamic_frame): df_42–df_68 脚本与套件 + tests/df_ladder + README
3) docs(dynamic_frame): R9–R14 计划/结果 + 设计文档 + 索引
```

（`160_main.inc` / `version.h` 现在同时含 R15 的 L2 修复；若要更细，可把 L2 修复单独拆成
第 1.5 次提交，提交信息用 `fix(dynamic_frame): 画质 L2 在 1x 非法时跳过 + 运动 dwell`。）

提交前跑一遍：`for t in df_scripts df_ladder df_sandbox df_switch df_rate df_wave; do bash tests/$t/run.sh; done`
