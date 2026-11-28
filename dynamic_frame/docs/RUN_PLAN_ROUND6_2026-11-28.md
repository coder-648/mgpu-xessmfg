# 第六轮测试计划：阶段 A/B1 验收 + 新采集点的基线（2026-11-28）

> 7 组（T1–T7），每组一个脚本，**逐个双击**。约 **16 分钟**跑完 + 5 分钟离线分析
> （只跑 T1–T6 是 13 分钟；T7 是 v3 裁决/回滚唯一的现场验收点，不建议省）。
> 这一轮的判据全部来自**新采集点**（T3 / G1 / V4 / F6 / M10 / 决策轨迹），所以比前几轮
> 更少依赖"从日志里猜"。

## 0.0 本轮用的二进制（v3 控制算法，2026-11-28 晚）

```text
df_test\dynamic_frame.exe        3b48854a 3d79779d 2c5ad2e5 acd4f1d8   (v3.4)
bin\x64\xess_mfg_producer.dll    be9f4648 737d45b8 d3790aa1 4c29b6b0   (v3.1)
```

> v3.4（第六轮实测后）：**A14**（回滚不裁决 / S3 不裁决 / force-1x 不裁决）+
> **A15**（`gpu_p95` 只夹不造）已落地，版本串 `0.1.7`（`run.json.consumer` 可区分）。
> 上一版是 `7f1ebc90…`。

比第五轮多了：四态状态机、变更裁决/回滚/退避、深度在场时桶突发收紧到 1 帧、
精确节拍 `df_wait_until_ms`、30 s 刷新率重读、1x 非对称阈值。**日志里要能看到**
`df mode:`（状态切换）、`df judge:`（裁决/回滚）、`df state:`（15 s 一条）。

> v3.1（第二轮审计 A3.1/A3.2 已落地）：S2 不再依赖 `--df-probe`，阈值统一 0.15/0.10；
> `bp_wait_us_ema` 现在含深度门的等待。**T2/T3 的 `df mode:` 这次应当出现
> `S2 capped-us`**（上一版会一直报 `S1 free`，那是假象）；同时
> `C1_wait_us_avg` 与 `K_bp_wait_us` 应当一致，若仍差一个数量级，说明部署没更新。

> ⚠ 修了一个 1x 的夹取 bug：以前 `if (k < 2) k = 2;` 会把 k=1 直接夹掉，
> 使 `--df-allow-1x` / `--df-force-1x` 的整条通路在控制器层就失效。
> 现在只在没有 `--df-allow-1x` 时才夹。**T4 是这条修复的验收点。**

> 📋 本轮同时验证第二轮控制审计（[`AUDIT_CONTROL_V3_2026-11-28.md`](AUDIT_CONTROL_V3_2026-11-28.md)）：
> A3（深度门的等待不进 waitShare）看 T2 同一窗口的 `C1_wait_us_avg`（含门）vs `K_bp_wait_us`（漏门）：
> 两者分叉 + `df mode:` 全程 S1，就是 A3 的铁证；
> A2/A1（裁决时机与判据）看 T7 的 `k_switch` → `df judge` 时间差与 `M5_hold3`；
> A5（失败记忆不随限帧清空）看 T7 第二段台阶。跑完先做这四组交叉，再决定改哪一条。

## 0. 前置（每轮相同）

```text
游戏内：DLSS 超分 ON + 帧生成 ON，无边框全屏，已读档
限帧：按每组的表；改完等 2-3 秒再双击
T1-T3 是同一场景的三种深度：连着跑、地点不要动（差值才有意义）
同一时间只能有一个 consumer（df_kill.bat 停旧的）
```

## 1. 顺序与判据

| # | 脚本 | 限帧 | 时长 | 唯一变量 | 数据判据（都在 windows.jsonl / events.jsonl） | 决定什么 |
|---|---|---|---|---|---|---|
| **T1** | `df_33_best_config.bat` | 50 | 120 s | 基线（深度 0，queue 1，1080p 对） | **新字段齐全**：`T3_p2p_n>0`、`G1_ours_gpu_ms>0`、`F6_status_ok>0`、`M10_*` 非零、`V4_mv_samples>0`、`events.jsonl` 有 `kind=decision`；k=3、hold3 ≥97%、alt ≤50/1k、`K_pending` 4–6；**`frames.jsonl` 存在且 `df_smooth` = PASS**（slip ≤0.5/s、相位 p99 ≤0.25 vb、stale ≤5%） | 新采集点是否可信；后续所有对照的基准 |
| **T2** | `df_36_depth2.bat` | 50 | 120 s | `--df-kernel-depth 2` | `K_pending` → **≤2**；**`T3_p50` 明显低于 T1**（这是阶段 A 的真实判据）；hold3 ≥97%、alt ≤50/1k、`bp_timeout` 平；**`df_smooth` 的 slip/s 不高于 T1**（深度不能换走平滑） | 延迟能不能这样拿回来 |
| **T3** | `df_37_depth3.bat` | 50 | 120 s | `--df-kernel-depth 3` | `K_pending` ≈3、`T3_p50` 落在 T1/T2 之间；`df_smooth` 的 slip/s 落在 T1/T2 之间 | 三点连成"延迟 vs 平滑"的交换曲线 |
| **T4** | `df_35_1x_test.bat` | **120** | 60 s | `--df-force-1x` | `df 1x: frame generation OFF (SetEnabled -> SUCCESS (0))`；`F_xn=1.00`；tick **8.333 ms（1.00 vb）**；`K_fg_off=1` | k=1 通路是否可用（阶段 B1 的机器面） |
| **T5** | `df_30_step_60to45.bat` | **60→45** | 150 s | 中途改限帧 | 改动后 ≤1 个校准周期内 `df solve: … -> k=3`；**决策轨迹**里能看到 `3->2` 与 `2->3` 的时刻；`K_bp_wait_us` 在 k=2 时应接近 0 | 闭式决策 + waitShare 判据是否可靠 |
| **T6** | `df_34_ceiling.bat` | **25** | 120 s | 重场景 | `df cap: 120 Hz is unreachable here … x k=4 = 100.0 Hz`；`F_xn=4.00`；`V4_mv_mag` 与 T1 的对比（同一地点时它应接近） | 诚实上限 + 30 fps 输入的参考点 |

| **T7** | `df_38_judge.bat` | **60→30→60** | 200 s | 两次台阶（v3 裁决） | 两次 `df solve` 都在；**没有** `df judge: … did not earn it`；`df mode:` 在限帧期间 = `S2 capped-us`；**`frames.jsonl` 里的换档窗 slip 单独看**（稳态应当 ≤0.5/s，换档窗会到 3/s——那是 A2/A6 的量） | 裁决/回滚在正常变更上必须沉默 |

**T1 / T2 / T3 / T7 带 `--metrics-frames`**（其余组不带）：T1–T3 是同一场景的三点，
帧级数据让"深度换延迟"和"深度换平滑"可以同时判；T7 给换档窗。
文件都不大（120 s ≈ 4.8k 行、200 s ≈ 8k 行），但**别删**，收盘要一起打包。

**T4 的画面会顿**（4K@120 超出渲染卡，`L_r≈1.08`）——它只验证通路，不看观感。

## 2. 每组的离线分析命令

```bat
python dynamic_frame\scripts\analyze_windows.py "<df_test>\metrics\<stamp>"
python dynamic_frame\scripts\df_smooth.py     "<df_test>\metrics\<stamp>"
```

`df_smooth.py` 只看 T1 / T7 的 `frames.jsonl`（其余组没有）。它回答"每一批有没有
正好占 k·m 个刷新"，判据见 [`SMOOTHNESS_METRIC_2026-11-28.md`](SMOOTHNESS_METRIC_2026-11-28.md)：

```text
PASS      slip ≤0.5/s  hitch ≤0.1/s  相位 p99 ≤0.25 vb      （现有稳态 0.18/s、0.005 vb）
FAIL      超过 WARN（2.0 / 0.5 / 0.50）
INVALID   stale >5%：显示侧计数器冻结，先修数据，**不要**当成画面问题
```

> ⚠ **INVALID 不是 FAIL**。实测 `sync_qpc_ms` 会冻结（`df_14` 里 4.9 s 同值），
> 冻结段的 Δref=0 会被读成"两批挤一个刷新"。看到 INVALID 就重跑该组，
> 别去改控制器。

它现在会多打三段（只有新数据才有）：

```text
== present status（XeFG 有没有静默吞掉插值帧）与 DXGI 计数 ==
== latency & control（T3 = 捕获→呈现，我们能控的那半段）==
== decision trace（events.jsonl，每秒一条）==
```

**T2 的关键一行**是 `latency & control` 段里的 `T3_p50_ms`：与 T1 比，它应当成比例下降。
如果 `K_pending` 降了而 `T3_p50` 没降，说明积压不在我们以为的那一段（例如生产者 token bucket
的等待里），这个结论以前拿不到。

## 3. 三种可能的结果与下一步

| T2 的结果 | 含义 | 下一步 |
|---|---|---|
| `pending≤2` 且 `T3_p50` 降 ≥30% 且 hold3 不降 | 阶段 A 成立 | 把 `--df-kernel-depth 2` 写进默认；继续 C（精度）/ B2（画质下限） |
| `pending≤2` 但 hold3 掉 / alt 升 | 深度换平滑，交换率不利 | 用 T3 的曲线定深度（2 还是 3），并把 B1（1x）作为抖动的出口 |
| `pending` 不降 | 生产者没读到共享页的 `kernel_depth`（协议/部署问题） | 先查 `df: kernel depth N active` 那行在不在日志里 |

## 4. 收盘

```text
1. df_99_collect.bat（8 组日志 + metrics + system.txt；T1/T7 的 frames.jsonl 一起打进去）
2. 在 WSL/仓库里跑两个离线工具：
     python3 dynamic_frame/scripts/df_smooth.py     "<collect 目录>"
     python3 dynamic_frame/scripts/analyze_windows.py "<collect 目录>"
   df_smooth 的退出码：0 = PASS/WARN，1 = 有 FAIL，3 = 有 INVALID（数据问题，重跑）
3. 回我四件事：
   (a) T4 的 "df 1x: frame generation OFF" 有没有出现
   (b) T5 的限帧是不是在 ~60 s 改成功
   (c) 主观上 T1/T2/T3 的流畅度差别（能不能分辨）
   (d) T1/T7 的 df_smooth 判定（PASS / FAIL / INVALID 各是哪组）
```

## 6. v3.2 重跑（只跑 3 组，约 6 分钟）

第六轮实测发现两条新缺陷 **A14 / A15**（见 [`AUDIT_CONTROL_V3_2026-11-28.md`](AUDIT_CONTROL_V3_2026-11-28.md)），
v3.4 已修并部署（`3b48854a…`）。**只有下面三组受影响**，T1/T2/T3 的稳态结论不变
（A15 只动启动前 30 s，A14 只动 S3/1x）。

| 顺序 | 脚本 | 限帧 | 时长 | 你要做的 | PASS 判据 |
|---|---|---|---|---|---|
| **R1** | `df_35_1x_test.bat` | **90**（和上一轮一致即可） | 60 s | 双击 | `df 1x: frame generation OFF (SetEnabled -> SUCCESS)` 只出现**一次**；`K_fg_off=1` 全程；日志里有 `df judge: k=… -> … not adjudicated (force-1x)`，**没有** `k_revert` |
| **R2** | `df_34_ceiling.bat` | **25** | 120 s | 双击 | `k_revert` **归零**；k 稳定在 4；出现 `not adjudicated (S3 capped-outside)`；`df cap: … x k=4 = 100.0 Hz` |
| **R3** | `df_39_step_60to40.bat` | **60→40** | 150 s | **~60 s 时把限帧改成 40** | 启动后前 30 s `df state: f_cap=0.00 (none)` 且**没有** k_switch（A15）；改限帧后 ≤15 s 出现 `df solve: … -> k=4`；**没有** `k_revert` |

R3 是新脚本（`df_39_step_60to40.bat`）：45 那一级要求 k=3，而第六轮跑到改限帧时已经是 3，
所以原来的 T5 是空操作；40 才真正跨到 k=4。

收盘同样走 `df_99_collect.bat`，然后 `df_smooth`（R3 没有 `--metrics-frames`，看 T1/T7 的即可）。

## 8. v3.4 的 A7 验收（两次短跑，约 4 分钟）

A7（k 死区 0.97/0.98）改的是**边界行为**，只有把限帧压在边界上才能看见：

| 顺序 | 脚本 | 限帧 | 时长 | 期望 |
|---|---|---|---|---|
| **S1** | `df_39_step_60to40.bat` | **60→40** | 150 s | 40 是 `120/40 = 3.000` 的悬崖。**改完 k 必须一直停在 3**（上一轮是 3→4→3 翻了一次）。`df state:` 里会出现 `k=3 closed=4` 这样的行 —— 那就是死区挡掉的那一档 |
| **S2** | `df_40_step_60to35.bat` | **60→35** | 150 s | 35 真的需要 k=4（`3×35 = 105 < 0.97R = 116.4`，只有面板 87.5%）。改完 ≤1 个 probe 周期出现 `df solve … -> k=4`，之后不回落 |

判据里最关键的一条：**`K_k_switches` 在 S1 里必须是 0**（只有启动那一次不算）。
如果是 1 或更多，说明死区没生效或者阈值又被改回去了。

## 9. 时间下界（只跑一部分时）

| 目的 | 跑哪几组 | 时间 |
|---|---|---|
| 只验阶段 A | T1 + T2 | 4 min |
| 延迟曲线 | T1 + T2 + T3 | 6 min |
| 全部 | T1–T6 | 13 min |
| 全部 + 裁决验收 | T1–T7 | 16 min |
