# 第七轮：v3.8 完整测试（新基线，2026-11-28）

> 一键脚本：`df_41_suite_r7.bat`（约 **18 分钟**，8 组，组间提示改限帧，结束自动 `df_99`）
> 判据全部落在**日志里能看见的行**上；帧级平滑度用 `df_smooth.py`。
>
> **为什么是"新基线"**：从第六轮的数据到现在，控制器改了 7 个版本 ——
> v3.2（A3.1/A3.2）→ v3.3（A16）→ v3.4（A7 死区）→ v3.5（A1+A2 裁决换输出侧）→
> v3.6（A6 tick 锚定）→ v3.7（A5 按档位失败记忆）→ v3.8（A4/A8/A9–A13）。
> 所以**不要**拿这一轮的绝对数字和第六轮比，只比本轮内部的组间差值。

## 0. 本轮二进制

```text
df_test\dynamic_frame.exe        47ea08bc be8adc1e a2ce2233 86c1a749   版本串 0.1.8
bin\x64\xess_mfg_producer.dll    840d8368 14eeec43 49997218 63055e65
```

`run.json` 里的 `consumer` 字段应当是 `"0.1.8"` —— 每组跑完先确认这个，再看别的。

## 1. 前置（每轮相同）

```text
游戏内：DLSS 超分 ON + 帧生成 ON，无边框全屏，已读档
先跑 df_00_preflight.bat（它会检查文件/ini/别名/是否已有 consumer 在跑）
T1-T3 必须**同一地点**：三组连着跑，中间不要动
同一时间只能有一个 consumer（df_kill.bat 停旧的）
```

## 2. 八组（一键脚本的顺序）

| # | 组 | 脚本 | 限帧 | 时长 | 你要做的 | 这一组回答什么 |
|---|---|---|---|---|---|---|
| 1 | **T1** | `df_33_best_config` | 50 | 120 s | 双击，**别动** | 新基线；A6 是否真的消掉了 4/2 交替 |
| 2 | **T2** | `df_36_depth2` | 50 | 120 s | **同一地点** | depth 2 的双赢是否还在（延迟 −42 ms + 更平滑）|
| 3 | **T3** | `df_37_depth3` | 50 | 120 s | **同一地点** | depth 3 是否仍不如 2 |
| 4 | **T6** | `df_34_ceiling` | 25 | 120 s | 双击 | 诚实上限 + S3 下裁决是否彻底安静 |
| 5 | **T4** | `df_35_1x_test` | 90 | 60 s | 双击（**画面会顿，正常**） | 1x 通路 + FG 不再反复开关 |
| 6 | **T7** | `df_38_judge` | 60→30→60 | 200 s | **~60 s 改 30，~130 s 改回 60** | 两次合法台阶必须"兑现"，且换限帧后旧失败记忆被清空 |
| 7 | **B1** | `df_39_step_60to40` | 60→40 | 150 s | **~60 s 改 40** | 死区**保持**：k 停在 3，日志出现 `k=3 closed=4` |
| 8 | **B2** | `df_40_step_60to35` | 60→35 | 150 s | **~60 s 改 35** | 死区**放行**：k 到 4 且不回落 |

T1/T2/T3/T7 带 `--metrics-frames`（帧级 trace），其余不带。

## 3. 收盘

```bat
df_99_collect.bat
```

然后在仓库里（WSL/Linux）：

```bash
C="<collect 目录>"
python3 dynamic_frame/scripts/df_smooth.py      "$C"
python3 dynamic_frame/scripts/analyze_windows.py "$C"
```

`df_smooth` 只对 T1/T2/T3/T7 有输出（其余组没有 `frames.jsonl`）。退出码：
`0` = 全部 PASS/WARN、`1` = 有 FAIL、`3` = 有 INVALID（数据问题，重跑该组）。

## 4. 每组的 PASS 长什么样

### T1（基线，depth 0）

```text
df state: no rate yet (S2 capped-us) - holding k=3, waiting for a probe (f_cap=0, probe pending)
df state: f_cap=..(probe) k=3 closed=3 f=40.00 … wait=0.5.. g1=0.xms        ← A15/A9/A3.2
df mode:  S2 capped-us                                                      ← A3.1
K_pending 浮动 4–6 ; M5_hold3 应当 ≥97%（第六轮是 81.5%）
df_smooth: slip ≤0.5/s（第六轮 7.4/s）、相位 p99 ≤0.25 vb、stale ≤5%
```

**这是本轮最重要的一个数**：`df_smooth` 的 `slip/s`。它从 7.4 掉到 0.1–0.5 就说明
A6（tick 锚定）真的生效了；如果没掉，先查 A6 那个锚点是否取在 Present **之前**。

### T2 / T3（深度曲线）

```text
T2: K_pending ≤2 ; pub→present p50 明显低于 T1 ; slip/s ≤ T1 ; C1_wait_us_avg ≈ K_bp_wait_us
T3: K_pending ≈3 ; 延迟介于 T1/T2 之间 ; slip/s 应当高于 T2（第六轮就是这个结论）
```

### T6（25 fps，诚实上限 + S3）

```text
df mode: S3 capped-outside
df cap: 120 Hz is unreachable here - f_cap=25.xx fps (median/probe) x k=4 = 100.0 Hz
k_revert 事件数 = 0            ← A14；第六轮是每 3 s 一次、共 8 次
K_k_switches = 0               ← A16（首帧不再计入）
```

### T4（1x，锁 90）

```text
df solve: … -> k=1 ; df 1x: frame generation OFF (SetEnabled -> SUCCESS)    只出现一次
df judge: k=a -> b not adjudicated (force-1x)                               ← A14
K_fg_off=1 全程（windows.jsonl）; K_k_switches = 1（只有 3→1 那一次）      ← A16
```

### T7（60→30→60）

```text
两次 df solve 都在（> k=4，再回 k=2/3）；
每次换档后有一条 df judge: … earned it (out .. fps, err .. -> ..)           ← A1/A2
换限帧那一刻：df judge: intent changed (.. Hz) - clearing all step memories  ← A5
没有 did not earn it、没有 k_revert
```

### B1（60→40，死区保持）

```text
df state: f_cap=39.xx .. k=3 closed=4 …      ← 闭式解要 4，死区保持 3
K_k_switches = 0（改限帧后没有任何换档）
```

> 注意：如果 probe 恰好读到 40.00，闭式解自己就是 3（`closed=3`），死区没被用到 ——
> 那就不是 FAIL，只是没测到。想要必然触发，把限帧设成 **39**。

### B2（60→35，死区放行）

```text
df solve: f_cap=3x.xx fps (… ) -> k=4 (was 3)
df state: k=4 closed=4 …                     ← 之后维持 4
df judge: k=3 -> 4 earned it (out … fps, err … -> …)
K_k_switches = 2（启动那次已不计）或 1 → 取决于起点
```

## 5. 如果没通过，先看哪里

| 症状 | 先查 | 结论方向 |
|---|---|---|
| T1 的 `slip/s` 没降 | `df_smooth` 的 `batch/s` 是否仍 ~40 | 若 batch/s 变成一半 → A6 锚点取错（在 Present 之后） |
| 整场 `k` 没动过 | `df state: no rate yet … (probe pending/disabled)` | A13：没开 `--df-probe`，或 probe 一直没通过 A8 的三关 |
| 出现 `not adjudicated (no output data)` | `M10_presentcount_delta` 是否在 windows.jsonl 里 | DXGI 统计不可用 → 回滚失效（不误伤，但要知道）|
| `k_revert` 成串出现 | 每条后面的 `out … fps` | 若 `out` 没变 → 裁决判失败是对的（输出真没变好）；若 `out` 明显变好 → 判据阈值要被重新看 |
| `probe: … suspicious, retrying in 3 s` 频繁 | 场景里是否有卡顿/切场景 | A8 在工作；连续两次一致才采信 |
| `df probe: invalidated` 出现在中场 | 是否切了分辨率/全屏模式 | A11 在工作（作废旧校准），属正常 |

## 6. 时间

| 组 | 秒 |
|---|---|
| T1 / T2 / T3 | 120 × 3 |
| T6 | 120 |
| T4 | 60 |
| T7 | 200 |
| B1 / B2 | 150 × 2 |
| **合计** | **1040 s ≈ 17.5 min**（+ 组间改限帧与 `pause` ≈ 2 min）|

只跑核心（T1/T2/T3 + B1）约 8 分钟，能回答"新基线是否成立 + 死区是否保持"。

## 7. 收盘要回我的四件事

```text
(a) 每组 run.json 的 consumer 是不是 "0.1.8"
(b) T4 有没有 "df 1x: frame generation OFF (SetEnabled -> SUCCESS)"，且只出现一次
(c) T7 的两次台阶有没有出现 earned it；有没有 intent changed 那一行
(d) df_smooth 对 T1/T2/T3/T7 的判定（PASS/WARN/FAIL/INVALID 各是哪组）
```

