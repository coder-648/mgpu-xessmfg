# 第十二轮：验证 pframe 修复（7 组，约 22 分钟）

> **结果已出：[`ROUND12_RESULTS_2026-11-29.md`](ROUND12_RESULTS_2026-11-29.md)**
> （V1–V4 全绿、V5 门控触发但延迟 2 窗、V6/V7 因游戏窗口消失数据不完整）。
> 本文保留为计划与判据原文。

> **这不是算法改动轮**：0.1.11 之后只做了一件事——把逐帧自由速率（pframe）**默认关掉**
> 并加硬闸门。本轮就是验证"那个问题是否真的没了"。
> 二进制：consumer `32fba75e…`（`pframe=off` 默认）+ producer `a7896dde…`
> 一键：`df_63_suite_r12.bat`（`DF_SKIP_STEPS=1` 跳过 V6/V7，约 16 分钟）

## 0. 要验证什么（上一轮的具体失败）

第十一轮（`collect_20261129_052645`）的失败签名：

| 组 | src=4 窗口 | 其中 `f_frame > 1.2×probe` | `f_frame` p50 | 探针 | 换档 |
|---|---|---|---|---|---|
| E1（55） | 90 | 76（84%） | 95.6 | 54.3 | **22** |
| E3（50） | 24 | 24（100%） | 97.3 | 49.8 | **6** |
| E8（wave） | 70 | 67（96%） | 92.8 | 49.6 | **17** |

修复后这三组应当：**`src` 里没有 4、`K_f_free_frame_hz` 全 0、换档回到 0–2**。

## 1. 七组（全部是现成脚本，没有新增测量组）

| # | 脚本 | 限帧 | 时长 | 角色 | 期望（相对上一轮） |
|---|---|---|---|---|---|
| **V1** | `df_56_est55.bat` | **55** | 180 s | 修复后的最坏情况 | 换档 **22 → 0**；无 src=4 |
| **V2** | `df_57_est55_legacy.bat` | **55** | 180 s | 对照（完整旧口径） | 与 V1 的 k 轨迹**一致**（差别只剩输入估计器） |
| **V3** | `df_36_depth2.bat` | 50 | 120 s | 交付配置 | 换档 **6 → 0–2**；hold3 ≥95% |
| **V4** | `df_55_median_est.bat` | 50 | 120 s | 对照 | 与 V3 一致 |
| **V5** | `df_61_pframe_on.bat` | 50 | 120 s | **门控实验组** | 越界样本 **≤3**，日志出现 `distrusting it for this session`，之后不再有 src=4 |
| **V6** | `df_38_judge.bat` | 60→30→60 | 200 s | 台阶（新口径，上一轮**没跑**） | 两次 `df solve`、0 次误判；记录到位时间 |
| **V7** | `df_58_step_legacy.bat` | 60→30→60 | 200 s | 台阶对照 | 同上，用于算"估计器带来的差" |

V6/V7 是第十一轮缺的两组；其余 5 组的脚本、参数、站位都与上一轮完全相同，所以**可以直接对比**。

## 2. 判据（一条命令）

```bash
C="<本次 collect 目录>"          # df_99 收出来的那个
python3 dynamic_frame/scripts/df_rate_check.py "$C" --since 20261129-<本轮的起始小时>
```

它对每个 run 输出一行并给 PASS/FAIL，规则写死在工具里：

| 规则 | 含义 |
|---|---|
| `pframe_windows > 0`（默认组） | FAIL：默认配置仍在用 pframe |
| `violations > 0`（默认组） | FAIL：`f_frame` 偏离 probe 超过 1.25× |
| `violations ≤ 3`（`--expect-pframe`） | V5 独用：允许闸门生效前的少量样本 |
| `switch_per_s > 0.5` | FAIL：在追噪声（0.2–0.5 只给提示） |
| `probe_step_hz ≥ 2.0` | 提示：探针还在旧口径的 2.86 Hz 格子上（端点差分没生效） |

同一个工具在**上一轮的数据**上跑出来是（可直接复现这次的判定）：

```text
20261129-050445  FAIL  src={0:4,1:111,4:90} ratio p50 1.76 viol 76  sw 22
20261129-051130  FAIL  src={0:4,1:99,4:24}  ratio p50 1.95 viol 24  sw  6
20261129-051821  FAIL  src={0:4,1:127,4:70} ratio p50 1.90 viol 66  sw 17
20261129-050806  PASS  pframe=0  sw 0
...
```

V5 用 `--expect-pframe` 单独跑：

```bash
python3 dynamic_frame/scripts/df_rate_check.py "$C/metrics/<V5 的 stamp>" --expect-pframe
```

## 3. 现场顺序与时长

| 段 | 组 | 限帧 | 分钟 |
|---|---|---|---|
| 1 | V1 → V2 | 55 | 6 |
| 2 | V3 → V4 → V5 | 50 | 6 |
| 3 | V6 → V7（各在 ~60 s / ~130 s 改限帧） | 60 | 7 |

加暂停 ≈ **22 分钟**。所有组都在 90 fps 以下。

## 4. 通过 / 不通过

| 结果 | 含义 | 下一步 |
|---|---|---|
| V1–V4 全 PASS 且 V1 换档 ≤2 | pframe 的伤害已消除，默认配置回到上一版的干净行为 | 可以补 V6/V7 的台阶结论，然后才谈"改默认值" |
| V1/V3 仍出现 `src=4` | 默认没关掉（装错 exe 或参数残留） | 查 `df rate est: … pframe=off` 那一行与 exe md5 `32fba75e…` |
| V5 的越界样本 >3 或没有 `distrusting` 日志 | 硬闸门没生效 | 看日志有没有 `df rate: frame-wise`；必要时把闸门从 1.25 收到 1.15 |
| V1 与 V2 的 k 轨迹差很多 | 输入速率跨度估计在 55 fps 上有偏差 | 用 `K_f_cap_hz` 与探针对比；必要时退回 `--df-rate-est median` |
| V6/V7 的到位时间无明显差别 | 估计器改动对台阶没有可测收益 | 如实记录；把"台阶更快"从本轮目标里去掉 |

## 5. 与分析工具的分工

```text
df_rate_check.py   这轮的核心：pframe / 探针格子 / 换档 三条规则，直接给 PASS/FAIL
df_wave.py         F/Q 类场景的探针散布、换档反转、按 k 的 slip
analyze_windows.py hold 分布（按 k 分组、换档窗单列）
df_smooth.py       帧级 slip（按 k 分段）
```

四个工具都在 `dynamic_frame/scripts/`，都只读 metrics，不部署到 `df_test`。
