# 第九轮：波动帧率下的控制（F 组，2 组，约 8 分钟）

> **脚本已建好，未执行。** `df_42_f1_free_wave.bat`（F1）与 `df_43_f2_capped_wave.bat`（F2），
> 判据见本文 §3，一键汇总见 §6 的 `df_wave.py`。
> 上一轮（第八轮）的结论是 v3.10 的 tick 已经归零（`late_ms` 0.000 / tick 24.997），本轮的
> 变量**只有帧率本身在动**。

## 0. 本轮二进制

```text
df_test\dynamic_frame.exe        740ec6c3 51e36638 4bac9437 27c0c5b7   0.1.9（v3.10）
bin\x64\xess_mfg_producer.dll    840d8368 14eeec43 49997218 63055e65   0.1.8（QPC credit）
```

`run.json` 的 `consumer` 必须是 `"0.1.9"`；`run.json` 的 `args` 里应能看到
`--df-probe-period-ms 8000` 与 `--df-kernel-depth 2`（这两个是本轮的**全部**变量）。

## 1. 为什么这一轮不一样

到目前为止**所有通过的数据都来自平帧率**：T2 = 50 限帧 + depth 2，k 稳在 3，
hold 3vb 99.3%。而控制器对"游戏能跑多快"的全部认知，是**每 30 s 一次、单点 350 ms** 的
探针（`--df-probe-period-ms` 默认 30000）。帧率在 45↔60 之间摆动时，两次探针之间的
变化它**看不见** —— 预期行为是：k 稳定不动，slip 上升。

更麻烦的是死区的位置。闭式决策的两条线（`160_main.inc` 的 `kb*f_cap < 0.97*R` /
`(kb-1)*f_cap >= 0.98*R`）在 R=120 时是：

| 当前 k | 什么时候升 / 降 | 具体频率 |
|---|---|---|
| 2 | 升到 3：`2·f < 0.97×120` | **f < 58.2** |
| 3 | 降到 2：`2·f ≥ 0.98×120` | **f ≥ 58.8** |

所以 2↔3 的**滞回带宽只有 0.6 fps（60 fps 的 1%）**，而它正好落在 45–60 摆动带的上沿。
单点 350 ms 探针在这个场景里的散布远大于 1%（第八轮的 `K_probe_free_hz` 就是 48–51），
**结构上必然反复穿越**。本轮就是去量它到底会不会穿越、穿几次。

## 2. 两组

| # | 脚本 | 游戏限帧 | 消费者参数（相对 T2 的唯一改动） | 目的 |
|---|---|---|---|---|
| **F1** | `df_42_f1_free_wave.bat` | **不锁（unlimited）** | probe 周期 30 s → **8 s** | 探针能不能看到真实波动；`probe` 的散布有多大 |
| **F2** | `df_43_f2_capped_wave.bat` | **50** | probe 周期 30 s → **8 s** | 波动 + 我们本来就在限流（S2 为主）的组合 |

两组其余参数完全相同（`--df-queue 1 --df-kernel-depth 2 --up-target render --df-presenter
--df-probe --metrics-frames`，180 s）。**只改一个旋钮**，任何差异都归因于观测带宽或限帧本身。

### 2.1 场景时序（两组必须一致）

| 时间 | 做什么 | 为什么要它 |
|---|---|---|
| 0–60 s | 城市里**开车**（中速穿行，别撞车） | 中负载、帧率中段 |
| 60–120 s | **战斗 / 人多**（开枪、爆炸、人群） | 重负载，帧率掉到低段 |
| 120–180 s | 回到**开车**（同一条路线反向） | 帧率回升，制造第二个边沿 |

> 站在**同一个存档点**、走**同一条路线**，两组连着跑；中间不要改画质、不要切分辨率。
> 帧率不同是因为限帧和负载，不是因为走了不同的路 —— 否则两组的 `K_probe_free_hz`
> 不可比，§3 的核心判据就失效。


## 3. 判据（每条写清"在哪看 / 参照是多少 / 期望多少"）

参照 = 第八轮 T2（`collect_20261128_204801`，50 限帧 + depth 2 + probe 30 s）：
slip **1.19 /s**、perfect 97.0%、`K_k_switches` 0、`M5_hold3` 99.3%、`M8_alt` 0.34、
`K_pending` 2.03、`bp_timeout` 0。

| # | 看什么 | 在哪 | F 组期望（PASS） | 警报线（FAIL） |
|---|---|---|---|---|
| **1** | 换档率 | `windows.jsonl` 的 `K_k_switches` 首末差 / 时长 | **≤ 0.2 次/秒**（180 s ≤ 36 次） | **> 0.5 次/秒** = 在追波动 |
| **2** | 帧级 slip | `frames.jsonl` → `df_wave.py`（复用 `df_smooth.py` 口径） | **≤ 3.0 /s**（波动场景放宽，参照 1.19） | **> 6.0 /s** = 节拍被波动打散 |
| **3** | 探针散布 | `windows.jsonl` 的 `K_probe_free_hz`（连续同值去重） | **max/min > 1.30** = 这一场确实在波动（**输入条件**） | **< 1.15 = 场景没波动，本组无效**，换场景重跑 |
| **4** | `f_cap` 的抖动 | `events.jsonl` 的 `kind=decision` 行的 `f_cap` | 在 45–60 之间跳是**预期**；方向反转 **≤ 0.1 次/秒** | **> 0.3 次/秒** = 探针周期还不够，别急着改死区 |
| **5** | 换档方向反转 | `df_wave.py` 的 `reversals`（2→3→2→3） | **≤ 2**（两次台阶 = 两个边沿，正常） | 与判据 1 一起看：> 6 就是 ping-pong |
| **6** | 深度与回压回归 | `K_pending`、`df_bp_timeout`、`F3_refused` | `K_pending` ≤ 2；`bp_timeout` **0**；`refused` 0 | `bp_timeout` 涨 = 探针把生产端推过了颜色水位（周期太短） |
| **7** | 裁决回归 | 日志 `df judge: … did not earn it` / 事件 `k_revert` | **0**（两组都不该有换档→回滚） | ≥1 就对照 §5.1，这是"探针撞 hitch"的签名 |
| **8** | hold 分布 | `windows.jsonl` 的 `M5_hold*`（`analyze_windows.py`） | 每个 k 段**单桶 ≥95%** | 同一 k 段两桶各半 = 节拍面又被相位滑了 |

判据 1/2 是**结论**，判据 3/4 是**解释**：如果 1/2 没过而 3 显示 FLAT，那这一组白跑
（场景没波动），先别动算法；如果 3 是 WAVE 而 4 的反转很高，问题在采样带宽（D2），
不在死区宽度。

## 4. 无效数据（先判这个，再判 §3）

```text
x  日志里没有 "df probe: calibration every 8000 ms"   -> 周期没生效（脚本没传对/被 DF_EXTRA 覆盖）
x  没有 "applied maxInterpolatedFrames (capacity) = 3 -> up to 4x"
  或 "df cap: provider max=4x"                       -> k 被夹在 2，死区的高档位根本没跑
x  出现 "df C-target: disabled (--dyn-mfg owns k)"    -> 有另一个控制器在管 k
x  I_dup_ratio > 0.5 / 日志 "colour capture is duplicating" -> 窗口被遮挡，数据不可用
x  没有 "df probe: window closed, free=" 行            -> probe 从未闭合，判据 3/4 无从谈起
x  run.json 的 consumer != 0.1.9                      -> 二进制不是本轮这一版
```

## 5. 两个预期会暴露的失败模式（先写好，省得现场猜）

### 5.1 探针撞上 hitch → `f_cap` 读到 5.7 → k 冲到 kmax → 1.5 s 后回滚

**机制**（`160_main.inc` 的 A8 三关）：探针只要求 `dpub ≥ 8`、窗口 300–500 ms，
**第一次采样无条件接受**；之后只有"与上次相差 ≤15%"或"连续两次彼此相符"才接受。
所以一次着色器编译/加载卡顿如果正好横跨两次探针，第二次会被当成"新常态"采信。

**签名**（必须成对出现，否则不是这个模式）：

```text
df probe: window closed, free=5.7x fps ...
df C-target: f=5.7x fps ... -> k=4 (was 3 ...)
df judge: k=4 -> 3 did not earn it        <- 1.5 s 后
events.jsonl: {"kind":"k_revert","why":"did_not_earn", ...}
```

**处置（按顺序）**：

1. 判据 3 若同时是 WAVE，说明探针本来就抖 → 先做 §5.2 的短窗中位数（一个改动治两个模式）。
2. 否则给探针加"跨档保护"：一次接受的 `f_cap` 最多允许跨 1 档（`|k_new − k| ≤ 1`），
   连续两次相符才放开。这比调 `dpub` 门槛更准，因为 hitch 的特征是**值离谱**而不是**样本少**。

### 5.2 死区在 2↔3 边界被反复穿越 → 每 1–2 s 一次 `k_switch`

**机制**：见 §1 的算术 —— 滞回只有 **0.6 fps**，而 45–60 波动的探针散布是它的几倍。

**签名**：`df_wave.py` 的 `k` 行显示 `switches/s > 0.5`、`reversals` 与换档数同量级，
`transitions` 是 `2->3/3->2/2->3/…`；`K_k_switches` 单调涨而 `K_probe_free_hz` 在
57–60 之间来回。

**处置（二选一，不要同时改）**：

| 方案 | 改动 | 新的 2↔3 边界 | 代价 |
|---|---|---|---|
| **A. 加宽死区** | `0.97 / 0.98` → **`0.95 / 0.99`**（升档更难、降档更难） | 升：`f < 57.0`；降：`f ≥ 59.4` → 滞回 **2.4 fps（4%）** | 55–57 这一段会"欠供"（k 该升不升），滑到下一档才纠正 |
| **B. f_cap 短窗中位数**（第一轮 D2 的"分布"，一直没做） | 探针样本存最近 3 个，`f_cap = median`；单点仍落盘 | 不动死区，靠**去噪**把 0.6 fps 的带用起来 | 反应慢 1–2 个探针周期（16 s），台阶响应变钝 |

上一轮之前所有"0 次 ping-pong"的结论都建立在平帧率上，**A 与 B 都还没有真机数据**；
本轮先用现状（0.97/0.98）测出穿越频率，再决定改哪个 —— 这也是为什么本轮**不改代码**。

## 6. 分析命令（在仓库里跑，先 collect）

```bash
C="<collect 目录>"      # df_99 收出来的那个目录

# 一轮给出判据 1–5 的全部数（每组一段，末尾判定）
python3 dynamic_frame/scripts/df_wave.py "$C"

# 判据 8：按 k 分组的 hold 分布 + 换档窗单列
python3 dynamic_frame/scripts/analyze_windows.py "$C/metrics/42_f1_free_wave"
python3 dynamic_frame/scripts/analyze_windows.py "$C/metrics/43_f2_capped_wave"

# 判据 3 的原始样本（应与 df_wave 的样本逐字相同）
grep -a "df probe: window closed" <log> | sed 's/.*free=//' | cut -d' ' -f1

# 判据 7：裁决与回滚
grep -ac "df judge: .* did not earn it" <log>       # 期望 0
grep -a  "k_revert" "$C/metrics/43_f2_capped_wave/events.jsonl" | head
```

`df_wave.py` 的输出形状（合成数据，仅示意）：

```text
=== 42_f1  (179.0 s, 180 windows, R=120 Hz)
  probe   WAVE    n=22  every 8.1 s   p50=54.40  min=43.20  max=62.30  max/min=1.44  cv=11.7%
  k       PASS    0.06 switches/s (11 in 179.0 s, 10 reversals, 2->3/3->2/...)
          share k=2 56 s, k=3 124 s
  f_cap   p50=53.60  range 43.20..62.30  21 jumps  11 reversals (0.06/s)  src probe 180
  slip    k=2  0.00 /s (perfect 100.0%, hitch 0.00 /s, 5 s)  -> PASS
```

## 7. 收盘要回的四个数

```text
(a) 两组的 probe max/min（判据 3）—— 先证明这一场真的在波动
(b) 两组的 switches/s 与 reversals（判据 1/5）
(c) 两组每个 k 的 slip/s 与 perfect%（判据 2）
(d) decision 的 f_cap 反转/秒（判据 4）+ k_revert 计数（判据 7）
```

拿到 (a)–(d) 之后只剩两个分支：**(b) 小** → 现状可留，把 8 s 周期写进默认；
**(b) 大** → 按 §5.2 在 A / B 里挑一个，下一轮只验那一个改动。
