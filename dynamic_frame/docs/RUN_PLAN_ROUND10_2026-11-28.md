# 第十轮：完整验收（18 项，每项一个独立脚本，约 50 分钟）

> **结果已出：[`ROUND10_RESULTS_2026-11-29.md`](ROUND10_RESULTS_2026-11-29.md)**（18 组跑完，
> 除 10 分钟长跑；面板 120 Hz，R6/E3/E4 因游戏上限用 90 跑）。本文保留为**计划与判据原文**，
> 与结果冲突处（F2 测不到波动、E3/E4 未达边界、判据 3 只适用于不锁帧）以结果文档 §5 为准。

> 环境：`E:\SteamLibrary\steamapps\common\Cyberpunk 2077\bin\x64\`
> 脚本目录：`...\bin\x64\df_test\`（本仓库的 `dynamic_frame\scripts\cp2077_df_test\` 部署到这里）
> 二进制：`df_test\dynamic_frame.exe` = **0.1.9（v3.10）** `740ec6c3…`、
> `bin\x64\xess_mfg_producer.dll` = **0.1.8** `840d8368…`
>
> 每一组都是**独立可双击**的 `df_XX_*.bat`，自带 `df__env` 预检、日志落盘与
> `df_99` 回收；也可以只跑其中一组。`df_54_suite_r10.bat` 是同样的顺序一键跑完。

## 0. 开始之前（3 分钟）

```bat
rem 1. 游戏内：DLSS 超分 ON、DLSS 帧生成 ON、无边框全屏、已读档
rem 2. 确保没有旧消费者
df_kill.bat
rem 3. 预检（必须 preflight OK）
df_00_preflight.bat
```

**部署这次新增的脚本**（`df_44`–`df_54`）：

```text
只想加脚本：把 dynamic_frame\scripts\cp2077_df_test\df_4[4-9]*.bat、
            df_5[0-4]*.bat 复制到 E:\...\bin\x64\df_test\
想连二进制一起：bash dynamic_frame/scripts/cp2077_df_test/deploy_cp2077.sh
            （它会覆盖 df_test\dynamic_frame.exe —— 本轮要求**同一份** 0.1.9，
              覆盖前后请用 md5 确认仍是 740ec6c3 51e36638 4bac9437 27c0c5b7）
```

三处场地，尽量**一次站位跑完同一场地里的所有组**，减少走动带来的场景差异：

| 场地 | 站在哪 | 用于 | 帧率要求 |
|---|---|---|---|
| **A 基地** | 读档后的固定点（能稳定 50 帧的城市路口） | R1–R6、D1–D3、E2 | 50 限帧下稳定 |
| **B 路线** | 开车路线：0–60 s 开车 / 60–120 s 战斗 / 120–180 s 开车 | F1、F2、Q1、Q2 | 见各组 |
| **C 轻负载** | 室内/走廊，能跑 >126 fps | E4 | 自由帧率 |

`E1`（10 分钟）和 `E3`（120 限帧）可以在任意场地。

## 1. 这一轮要关掉的开放项

| 开放项（HANDOFF §9.8） | 用哪几组关 |
|---|---|
| 1. 出厂默认值全关，只有测试脚本吃得到收益 | **D1**（候选默认值），通过后改代码默认值 |
| 2. 画质维度 0 数据，`--df-quality-min` 从未运行 | **Q1 / Q2**（L1/L2 首次真机），`df_36` 作对照 |
| 3. 观测带宽 30 s 单点 | **F1 / F2**（8 s 周期）+ `df_wave.py` |
| 4. 剩余 1.19 slip/s 归因 | **E2**（`--df-vblank` 的收益/代价） |
| 5. 未验证：beat_max / f_q / T4@120 / 10 min / allow_1x | **B1 / Q1,Q2 / E3 / E1 / E4** |
| 深度曲线未在 v3.10 重比 | **R1–R3** |

## 2. 测试矩阵（18 项）

### R 组：回归基线（场地 A，12 分钟）

| # | 脚本 | 限帧 | 时长 | 唯一变量 | 回答什么 |
|---|---|---|---|---|---|
| R1 | `df_33_best_config.bat` | 50 | 120 s | 深度 0（基线） | v3.10 下无深度约束的基线 |
| R2 | `df_36_depth2.bat` | 50 | 120 s | `--df-kernel-depth 2` | **已接受配置**，后面所有组的对照 |
| R3 | `df_37_depth3.bat` | 50 | 120 s | 深度 3 | 三点曲线：延迟 vs 平滑 |
| R4 | `df_38_judge.bat` | 60→30→60 | 200 s | 两步台阶 | 裁决沉默、S2 正确 |
| R5 | `df_34_ceiling.bat` | 25 | 120 s | 重场景 | 诚实上限（k=4 仍 100 Hz） |
| R6 | `df_35_1x_test.bat` | 120 | 60 s | `--df-force-1x` | 1x 通路机械验证 |

### F 组：波动帧率（场地 B，6 分钟）

| # | 脚本 | 限帧 | 时长 | 唯一变量 | 回答什么 |
|---|---|---|---|---|---|
| F1 | `df_42_f1_free_wave.bat` | 不锁 | 180 s | probe 8 s | 探针能不能看到真实波动 |
| F2 | `df_43_f2_capped_wave.bat` | 50 | 180 s | probe 8 s | 波动 + 我们在限流（S2） |

### Q 组：画质阶梯（场地 B，6 分钟）

| # | 脚本 | 限帧 | 时长 | 唯一变量 | 回答什么 |
|---|---|---|---|---|---|
| Q1 | `df_44_quality55.bat` | 50 | 180 s | `--df-quality-min 55` | L1/L2 会不会触发；**L2 在 1x 非法时会把 k 压到 2** |
| Q2 | `df_45_quality55_1x.bat` | 50 | 180 s | 再加 `--df-allow-1x` | L2 真的关 FG 时的观感与 toggle 次数 |
| — | `df_36_depth2.bat`（= R2） | 50 | 120 s | 无 | Q1/Q2 的对照 |

### D 组：交付默认值（场地 A，6 分钟）

| # | 脚本 | 限帧 | 时长 | 唯一变量 | 回答什么 |
|---|---|---|---|---|---|
| D1 | `df_46_defaults_on.bat` | 50 | 120 s | probe 30 s→8 s | 候选默认值是否等于 T2（≈ 纯默认值改动） |
| D2 | `df_47_budget70.bat` | 50 | 120 s | `--df-latency-budget-ms 70` | 预算反解出 kd=2（等价手拍深度 2） |
| D3 | `df_48_budget50.bat` | 50 | 120 s | 预算 50 | kd=1 的延迟收益与平滑代价 |

### B 组：k 的裁定策略（场地 A，2.5 分钟）

| # | 脚本 | 限帧 | 时长 | 唯一变量 | 回答什么 |
|---|---|---|---|---|---|
| B1 | `df_49_beat10.bat` | **55** | 150 s | `--df-beat-max 10` | 55 档下"不节流"的代价正好 10，policy 必须接受 |

### E 组：边界与长跑（16 分钟）

| # | 脚本 | 限帧 | 时长 | 唯一变量 | 回答什么 |
|---|---|---|---|---|---|
| E1 | `df_50_longrun10.bat` | 50 | **600 s** | — | 10 分钟：槽位/内存/probe 漂移 |
| E2 | `df_51_vblank.bat` | 50 | 120 s | `--df-vblank` | 相位锁到 DWM 的 slip 收益与延迟代价 |
| E3 | `df_52_input120.bat` | **120** | 120 s | `--df-allow-1x` | 输入=面板时必须**不**关 FG（D10 负向验证） |
| E4 | `df_53_free_allow1x.bat` | 不锁（场地 C） | 120 s | `--df-allow-1x` | 游戏快过面板时 1x 真的进入且不抖 |


## 3. 判据总表（每组一行；细节在脚本头注释里）

参照列 = R2（`df_36`，v3.10 上已接受的那组）：**slip 1.19 /s、hold3 99.3%、alt 0.34、
pending 2.03、T3_p50 40.0 ms、late 0.000、tick 24.997、switches 0**。

| # | 主判据（在哪看） | PASS | 失败长什么样 |
|---|---|---|---|
| R1 | `M5_hold*` + `P_present_ms`（windows） | 单桶 ≥95%，slip ≤2/s | 两桶各半 = 深度 0 的积压被节拍吃掉了 |
| R2 | 与参照逐项一致 | 全部在参照 ±10% 内 | 变了说明基线漂了，先别改算法 |
| R3 | `T3_p50` / slip | slip ≤ R2，`T3_p50` ≥ R2 | 两点都比 R2 差 → 深度 3 没有存在理由 |
| R4 | `df mode:` / `df judge:` | 两次 `df solve`，**0** 次 did-not-earn | 出现 `k_revert` = 台阶被误判 |
| R5 | `df cap:` 行 | 出现 unreachable，k 保持 4、`F_xn=4.00` | k 越过 4 或 credit 把游戏压到 25 以下 |
| R6 | `df 1x:` 行 | `SetEnabled -> SUCCESS (0)`、`F_xn=1.00`、tick 8.333 | 没走 1x（通路没接上） |
| F1/F2 | `df_wave.py` | switches ≤0.2/s、slip ≤3/s、probe max/min **>1.3** | max/min <1.15 = 场景没波动（本组无效） |
| Q1 | `df ladder:` + `K_fg_off` + k | 有 ladder 行；**k 不应因 L2 莫名掉到 2**；`K_fg_off=0` | ladder 行说 L2 而 k 变 2 → §4.1 的缺口被证实 |
| Q2 | `df ladder:` + `K_fg_off` + `df 1x:` 计数 | `K_fg_off` 随场景切换；`df 1x:` 行 **≤2 次/分钟** | 每几秒一次 toggle = 运动阈值上抖 |
| D1 | 与 R2 对比 + `bp_timeout` | 全部在 R2 ±10% 内，`bp_timeout=0`，`free=` 行 ≥13 | probe 自身制造 gap（slip 升、timeout 涨） |
| D2 | `df state: … kd=` | **kd=2**，其余同 R2 | kd=1 → f_cap 走了 median 分支（先看 src） |
| D3 | `kd=1` + `T3_p50` + hold3 | `kd=1`、`T3_p50` 比 D2 低、`bp_timeout=0` | hold3 掉 >3 pp 或 timeout 涨 → kd=1 太紧 |
| B1 | `df k policy:` + `df beat:` + hold | k=2，`df beat: … <= 10`，hold2+hold3 混合，`I_game≈18 ms` | k 仍 3 且 `df beat: … > 10` → 探针读到的不是 55 |
| E1 | 首末 60 s 对比（windows） | `K_pending ≤2` 全程、`T2_slot_age_max` 平、hold3 ≥98% 两端、`I_dup_ratio<0.5` | 任一项随时间漂 = 长跑问题；RSS +1 MB/s = 泄漏 |
| E2 | slip vs R2 + `T3_p50` | slip 下降且 `T3_p50` 涨幅 ≤8.3 ms 时可接受 | slip 没降 → 放弃该开关；p50 涨 >8.3 → 记代价 |
| E3 | `K_fg_off` + `df 1x:` 计数 | `K_fg_off=0` 全程、**0** 条 `df 1x:` | 出现 toggle = 1.05R 入口线写错 |
| E4 | `K_fg_off` + `df 1x:` 计数 | 1x 段 `K_fg_off=1`、`F_xn=1.00`、toggle 1–2 次 | 每几秒 toggle = 1.05/0.95 滞回太窄 |

## 4. 两组"已知风险"要提前写明

### 4.1 Q1 可能是**设计缺口**，不是参数问题

`--df-quality-min` 的 L2 分支直接写 `k_new = 1`（关 FG），而 k=1 只有在
`--df-allow-1x` 下才合法；不合法时后面有一步 `if (k < 2 && !allow_1x) k = 2;`
把它**夹回 2**。于是"关掉插值"的意图在 Q1（没有 allow_1x）里会变成
"用 2 倍插值喂 30 fps 的内容"—— 既不是 L1 也不是 L2，画面更差。

判定方式：Q1 日志里出现 `df ladder: L2` 且随后 `-> k=2`，就是这条缺口。
修法（不在本轮，先有数据）：`g_df_quality_min > 0 && !g_df_allow_1x` 时整条阶梯跳过，
并打一行 `df ladder: skipped (1x not allowed)`。

### 4.2 D1 通过 ≠ 默认值已经改了

D1 只证明"这组参数是免费的"。要让**不带参数**启动就有这些行为，还得改代码默认值
（`g_df_probe`、`g_df_probe_period_ms=8000`、`g_df_queue=1`、`g_df_kernel_depth=2`），
并在 `df_00_preflight` 里打印出来。这是**一处代码改动**，改完要用 R1–R3 重跑一遍当回归。


## 5. 运行顺序与时长

按"同一场地连着跑"排序，换场地只有两次（A → B → C）。每组之间脚本自己 `pause`，
**改完限帧、画面稳定 2–3 秒再按任意键**。

| 段 | 组 | 场地 | 分钟 | 累计 |
|---|---|---|---|---|
| 1 | R1 → R2 → R3 | A | 6 | 6 |
| 2 | R4 → R5 → R6 | A | 6.5 | 12.5 |
| 3 | D1 → D2 → D3 | A | 6 | 18.5 |
| 4 | B1 | A | 2.5 | 21 |
| 5 | F1 → F2（同一路线，先不锁、再锁 50） | B | 6 | 27 |
| 6 | Q1 → Q2（同一条路线，加 f_q） | B | 6 | 33 |
| 7 | E2 → E3 → E4（E4 在场地 C） | A/C | 6 | 39 |
| 8 | E1（10 分钟长跑，可单独隔天跑） | 任意 | 10 | 49 |

加上预检和换场地，总计 **≈55 分钟**。只做"关开放项"的话，第 1–6 段（33 分钟）就够，
E 组可以另找时间。

## 6. 一键套件

```bat
rem 全部 18 组（约 50 分钟），每组前会提示该把限帧设成多少
df_54_suite_r10.bat

rem 跳过 10 分钟长跑（约 40 分钟）
set DF_SKIP_LONG=1
df_54_suite_r10.bat

rem 只打印计划，不启动任何进程
set DF_DRYRUN=1
df_54_suite_r10.bat
```

套件结束会调用 `df_99_collect.bat` 把日志与 `metrics/<stamp>/` 收进同一个目录。

## 7. 分析命令（在仓库里跑）

```bash
C="<collect 目录>"

# F / Q / D 组：一次给出「探针散布 / 换档率 / f_cap 抖动 / 按 k 的 slip」
python3 dynamic_frame/scripts/df_wave.py "$C"

# hold 分布（按 k 分组、换档窗单列）——R、D、E 组都要看
python3 dynamic_frame/scripts/analyze_windows.py "$C/metrics/46_defaults_on"
python3 dynamic_frame/scripts/analyze_windows.py "$C/metrics/50_longrun10"

# 帧级 slip（R1/R2/R3/E2 之间互比）
python3 dynamic_frame/scripts/df_smooth.py "$C"

# 画质阶梯：到底谁触发了
grep -a "df ladder:" <log>
grep -a "df latency policy:" <log>      # f_q 有没有真的传进去

# 1x 通路 / 1x 误切
grep -ac "df 1x:" <log>                 # E3 期望 0；E4/Q2 期望 1-2
grep -a  "df 1x:" <log>

# 延迟预算 / beat / 上限 / 裁决
grep -a "df state:" <log> | tail -5 | grep -o "kd=[0-9]"
grep -a "df beat:" <log>
grep -a "df cap:" <log>
grep -ac "df judge: .* did not earn it" <log>     # 期望 0

# 探针实际跑了几次（D1 期望 >=13，F 组期望 ~22）
grep -ac "df probe: window closed" <log>
```

## 8. 收盘要回我的六张表

```text
(a) R1/R2/R3：slip/s、hold 分布、T3_p50            -> 深度曲线在 v3.10 上是否重排
(b) F1/F2/Q1/Q2：df_wave 的四行（probe/k/f_cap/slip）+ "df ladder:" 原始行
(c) D1/D2/D3：是否等于 R2、kd 实际值、T3_p50 与 hold3
(d) B1：k、hold2/hold3、alt/1k、I_game_ms，以及"眼睛选哪个"
(e) E1：首末 60 s 的 pending/slot_age/hold3 + Task Manager 的 private bytes
(f) E2/E3/E4：slip 与 p50（E2）、"df 1x:" 计数（E3 期望 0、E4 期望 1-2）、K_fg_off
```

## 9. 通过之后做什么（都不在本轮）

| 结论 | 动作 |
|---|---|
| D1 ≈ R2 且 R1–R3 无回归 | 改**代码默认值**（probe on / 8 s / queue 1 / depth 2），再用 R1–R3 回归一次 |
| Q2 观感更好且 toggle ≤2/min | `--df-quality-min` 进默认（先定 f_q：50 档下 45 还是 55） |
| Q1 证实 4.1 的缺口 | 不改参数，改代码：`f_q>0 && !allow_1x` 时跳过阶梯并打日志 |
| E2 slip 明显下降而 p50 只涨 ≤8.3 ms | `--df-vblank` 进默认；否则留在脚本里做手动开关 |
| E1 出现斜率 | 先查泄漏（`tests/swapchain_leak/` 的方法），不发版 |
| B1 眼睛选 beat-first | 把 `beat_max` 做成 UI 档位，而不是常数 |

> 本轮**不改二进制、不改算法**：所有组都是同一份 `0.1.9（v3.10）`，否则组间不可比。
