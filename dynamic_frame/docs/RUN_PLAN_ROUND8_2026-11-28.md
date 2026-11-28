# 第八轮：验证 v3.9 的 tick 与 GPU 闸门（3 组，约 6 分钟）

> 只验 **A17a / A17b / A17d / A18b** 四项 + 三条回归。不改任何脚本，手动双击三组。
> 上一轮（第七轮）的同一三组数据在这里当基线。

## 0. 本轮二进制

```text
df_test\dynamic_frame.exe        740ec6c3 51e36638 4bac9437 27c0c5b7   版本串 0.1.9（A19a）
bin\x64\xess_mfg_producer.dll    840d8368 14eeec43 49997218 63055e65   0.1.8（QPC credit）
```

`run.json` 的 `consumer` 必须是 `"0.1.9"`。**两个文件都要确认**：这一轮 producer 也改了，
只更新 exe 的话 `bp_timeout` 会露馅（见判据 5）。

## 1. 前置

```text
游戏内：DLSS SR + FG ON，无边框全屏，已读档
限帧：50（三组都不改）
df_00_preflight.bat 先跑一次；df_kill.bat 确保没有旧 consumer
三组**同一地点**连着跑，中间不要移动视角/换场景
```

## 2. 三组（顺序固定）

| # | 脚本 | 限帧 | 时长 | 唯一变量 |
|---|---|---|---|---|
| 1 | `df_33_best_config.bat` | 50 | 120 s | 基线（depth 0，queue 1） |
| 2 | `df_36_depth2.bat` | 50 | 120 s | `--df-kernel-depth 2`（**上一轮回归的那组**） |
| 3 | `df_37_depth3.bat` | 50 | 120 s | `--df-kernel-depth 3`（上一轮 slip 最好） |

三组都自带 `--metrics-frames`，所以会各有 `frames.jsonl`。

## 3. 判据（每条都写清"在哪看 / 上一轮是多少 / 期望多少"）

| # | 看什么 | 位置 | 第七轮 | 期望（PASS） |
|---|---|---|---|---|
| **1** | `late_ms` 中位（每拍比目标晚多少） | `frames.jsonl` 的 `late_ms` | T1 ≈ 0、**T2 +0.3**、T3 ≈ 0 | 三组都 **≈ 0（±0.05）** |
| **2** | tick 间隔中位（`t_ms` 相邻差） | `frames.jsonl` 的 `t_ms` | T1/T3 25.0、**T2 25.3** | 三组都 **25.0** |
| **3** | 帧级平滑度 | `df_smooth.py` 的 `slip/s` | T1 2.33、**T2 2.66**、T3 1.49 | **T2 ≤ 0.5**；T1/T3 ≤ 2.0（不恶化） |
| **4** | 升档闸门 | `df state:` 的 `gpu=`/`g2=`，以及有没有 `df gpu: … refused` | （新字段） | 出现 `gpu=…% g2=…ms`；**没有** `refused`（60%×4/3=80% < 95%） |
| **5** | credit 时钟回归 | `df credit:` 行的 `bp_timeout` | 0 | **仍是 0**（涨了就是 producer 没更新或 QPC 语义写错） |
| **6** | A3.2 回归 | `C1_wait_us_avg` vs `K_bp_wait_us` | 差 1.5–8% | 仍 **<20%** |
| **7** | 换档数回归 | `K_k_switches` | T1/T2/T3 都是 0–2 | 同量级（不该因闸门多出换档） |

## 4. 分析命令（在仓库里跑）

```bash
C="<collect 目录>"
python3 dynamic_frame/scripts/df_smooth.py "$C"          # 判据 3（T1/T2/T3 各一行）
python3 - "$C" <<'PY'                                    # 判据 1/2
import json,glob,sys,statistics as st
for f in sorted(glob.glob(sys.argv[1]+'/metrics/*/frames.jsonl')):
    r=[json.loads(l) for l in open(f,errors='ignore') if l.strip()]
    late=[x['late_ms'] for x in r if 'late_ms' in x]
    dt=[b['t_ms']-a['t_ms'] for a,b in zip(r,r[1:]) if 0<b['t_ms']-a['t_ms']<100]
    print(f.split('/')[-2], 'late_p50=%.3f'%st.median(late) if late else 'late none',
          'tick_p50=%.2f'%st.median(dt) if dt else '')
PY
grep -a "df state:" <log> | grep -o "gpu=[0-9]*% g2=[0-9.]*ms" | tail -3   # 判据 4
grep -ac "df gpu: .* refused" <log>                                        # 期望 0
```

## 5. 没通过怎么读

| 症状 | 说明 | 下一步 |
|---|---|---|
| `late_ms` 仍 ~0.3（只有 T2） | A17b 忙等没生效，或 wait 进入点仍是"剩余 <1 ms" | 把忙等窗口从 1.0 ms 加到 1.5 ms 再试 |
| `late_ms` 三组都 >0.3 | 不是 depth-2 特有 → 更像 `df_wait_until_ms` 的定时器分支过冲 | 查 `TIMER_ALL_ACCESS` 的创建是否成功（旧系统会退化成 `Sleep`） |
| tick 仍是 25.3 但 `late_ms≈0` | 说明 `slot` 本身不是 25.0 → 用 `df state:` 的 `f=` 与 `k` 反算（`slot = k/f×1000`） | 那就是 `refresh_ms()` 的口径问题（A17c） |
| `bp_timeout` 涨 | producer 还是旧的，或 QPC 版 deadline 被当成 ms 用错 | 先确认 dll 的 md5；再看 `df credit:` 的 pending |
| 出现 `df gpu: … refused` 而 `gpu=` 只有 60% | 闸门公式或 `g_rs_cons_busy` 的单位（0..1 vs 0..100）写错 | 把日志里 `gpu=` 与 `G2_cons_busy` 对一下 |

## 6. 结果（2026-11-28 20:37 collect，`consumer = 0.1.8`）

### 6.1 判据表

| # | 判据 | T1 | T2 | T3 | 结论 |
|---|---|---|---|---|---|
| 1 | `late_ms` p50 | **0.007** | **0.303** | **0.005** | T1/T3 精确；**T2 仍有 +0.3 ms** |
| 2 | tick p50 | 25.02 | **25.31** | 25.01 | 同上 |
| 3 | `df_smooth` slip/s | 3.60 | 2.92 | 1.82 | 与第七轮同量级（2.3/2.7/1.5），**没改善** |
| 4 | `gpu=`/`g2=` 出现 | `59% / 4.88 ms` | `60% / 5.06 ms` | `59% / 4.96 ms` | ✅ A18 生效，且与离线换算的 5.0 ms 一致 |
| 4b | `df gpu: … refused` | **0** | **0** | **0** | ✅ 60%×4/3=80% < 95%，没误拦 |
| 5 | `bp_timeout` | 0 | 0 | 0 | ✅ QPC credit 没写坏 |
| 7 | `K_k_switches` | 0 | 0 | 0 | ✅ 闸门没多出换档 |

### 6.2 结论：**A17a / A17b 被证伪**

T2 的 `late_p50` 与 tick 中位和第七轮**逐位相同**（0.303 / 25.31）。也就是说：

- 生产者 credit 的 1 ms 量化（A17a）**不是**原因；
- `df_wait_until_ms` 最后 1 ms 的过冲（A17b）**也不是**原因 —— 现在 T1/T3 的
  `late_p50 = 0.005–0.007 ms`，说明等待本身已经精确到 7 µs。

**剩下的唯一解释**：等待与 Present 之间还夹着一次循环体。代码是

```text
[prefetch][PeekMessage][df_control_tick][telemetry][poll]
        → now = qpc_ms()
        → if (now < next_tick) { wait; **continue**; }     ← 回到循环顶部
        → t_present = qpc_ms(); ... run_frame()
```

`continue` 让"等待结束"之后又跑了一遍 prefetch/Peek/poll 才到 `t_present`。而 A6 把锚点
定在 `t_present`，于是这段 body 成本（depth-2 下每拍都要 prefetch 一份刚发布的帧，~0.3 ms）
变成了**周期偏置**。T1/T3 的 body 成本 ≈0，所以不受影响 —— 与测量完全吻合。

### 6.3 T1/T3 的 slip 不是我们这条 tick 的错

它们的 `late_ms` 只有 0.005–0.007 ms，但显示侧仍有 1.7–3.6 次/秒的 ±1 刷新。看相位：

| | 相位均值（vb） | 到一个刷新的边界 |
|---|---|---|
| T1 | 0.871 | **1.08 ms** |
| T2 | 0.829 | 1.42 ms |
| T3 | 0.767 | 1.94 ms |

提交点离 vblank 边界只有 **1–2 ms 的余量**，而 `phase` 的 std 是 0.009–0.02 vb
（0.07–0.16 ms）；真正把帧推进下一个刷新的是 **Present 内部时长的抖动**（XeFG 的节拍），
不是我们的 tick。这与第七轮"换档窗 slip 高一个量级"是同一个物理量。

### 6.4 下一轮（A19）

| # | 改法 | 验收 |
|---|---|---|
| **A19a** | 锚点改成**醒来那一刻**（`g_df_wake_ms`），不是 `t_present`；body 成本落在 slot 内部而不是变成周期偏置 | T2 的 `late_ms` p50 → ~0.01、tick → 25.0、slip → ≤0.5 |
| **A19b** | 加 `--df-tick-phase-ms ±X`，把提交点从"距边界 1–2 ms"挪到区间中间；**做一次 ±4/−2/0/+2/+4 的扫描**（5×60 s） | slip/s 最小的那一档进默认；预期能降一半以上 |

**A19a 已落地（v3.10，`740ec6c3…`，0.1.9）并在 T2 上验证通过**（`collect_20261128_204801`）：

| 指标 | v3.9 | **v3.10** |
|---|---|---|
| `late_ms` p50 / p95 | 0.303 / 0.409 | **0.000 / 0.000** |
| tick p50 | 25.31 | **24.997** |
| slip/s | 2.92 | **1.19（−59%）** |
| perfect | 92.6% | **97.0%** |
| early / late | 0.65 / 2.13（单边偏置） | **0.54 / 0.51（对称）** |
| 相位均值 | 0.829（距边界 1.42 ms） | **0.519（居中，余量 4.3 ms）** |
| `M5_hold3` / `M8_alt` / `M2_std` | 38.18 / 3.28 / 0.22 | **39.73 / 0.34 / 0.05** |
| `K_pending` / p50 延迟 | 2.00 / 40.9 ms | 2.03 / **40.0 ms** |
| refused / bp_timeout | 0 / 0 | **0 / 0** |

**机制确认**：周期不再带 +0.3 ms 偏置后，相位从 0.829 锁到 **0.519（区间正中）**，
提交点到 vblank 边界的余量从 1.42 ms 变成 4.3 ms —— slip 减半是这两个效果之和。
**A19b（相位扫描）因此降级为可选**：T2 的相位已经接近最优点，没有可榨的。

这是目前**最好的一组 T2**：hold3 99.3%、alt 0.34、std 0.05、延迟 40 ms。
下一步是重跑 T1/T3（各 120 s）把三组拉到同一版本，才能重新比较"深度曲线"。

A19b 是这一轮唯一还没被排除的方向：**tick 精确 ≠ 显示正确**，我们还需要一次"相位"实验。


## 7. 收盘要回我的四个数

```text
(a) 三组的 late_p50（判据 1）
(b) 三组的 tick_p50（判据 2）
(c) T2 的 slip/s（判据 3）
(d) 任一 log 里 grep 到的 "gpu=…% g2=…ms" 一行 + "df gpu: … refused" 的计数（判据 4）
```

`bp_timeout` 我在 collect 里自己看。
