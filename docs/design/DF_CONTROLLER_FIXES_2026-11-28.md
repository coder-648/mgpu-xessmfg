# 控制器修正（2026-11-28）：从 60 fps 组的数据里定位的四个问题

> 数据：`collect_20261128_002212`（七个独立 run）。稳态结论不变（`q_meas` 全程 0.00000，
> 98–99% 的批次恰好占 `k·V`），问题全部集中在 **60 档的 k 选择**和 **`--df-probe` 的副作用**上。

## 0. 上一轮数据给出的三个事实

| 事实 | 证据 |
|---|---|
| 游戏在 60 限帧下能跑到 **58–60 fps** | `df probe: window closed, free=58.52 / 59.42 / 60.02 fps` |
| 探针算出 `k=2`，却被成本守卫拒绝 | `free rate suggests k=2 but cost 22.0 ms > 60% of the 16.7 ms tick - staying at 4` |
| 探针刚测到 59 fps，下一秒普通决策仍升 k | `df probe: free=59.42` 紧跟 `df C-target: f=37.04 median=27.00 -> k=4 (was 3)` |

第三条是已知 P1（回压塑形 `f_est`），第一/二条是**探针守卫的量纲错误**：
`g_ms_total` 是"当前 k 的整批成本"，却拿去比"新 k 的单批预算"，差了一个 `cur` 倍。

## 1. 四处修正

### F1 探针的降 k 守卫改成按单张成本

```cpp
// 之前：cost = g_ms_total（k=4 的整批 22.0 ms） vs 0.60 × tick(k=2) = 10 ms  -> 拒绝
// 现在：c_out = g_ms_total / cur（22.0/4 = 5.5 ms），need = c_out*k_free + present
if (c_out > 0.03 && need > 0.95 * tick_ms) { 拒绝 } else { 接受 }
```

日志（新增）：

```
df probe: free rate suggests k=2 and the batch fits (12.4 ms <= 95% of 16.7 ms) - accepting
df probe: free rate suggests k=2, but one output costs 9.10 ms -> batch 22.3 ms > 95% of the 16.7 ms tick - staying at 3
```

### F2 换档后驻留 3 s

上一轮 `switches: [(16.0,'3->2'), (17.0,'2->3')]`——降到 2 之后输入还没来得及从 39 爬到 60，
1 s 后的下一次决策用的仍是旧的 16 样本中位数，立刻弹回 3。

```cpp
if (k != cur) { dwell_until = now_ms + 3000; }
...
if (now_ms < dwell_until) { return; }   // 在 warm 门之后、决策之前
```

### F3 探针刚测过自由速率时，禁止升 k

```cpp
const bool probe_recent = (probe_free_ms != 0 && now_ms - probe_free_ms < 8000);
const bool throttled = probe_recent && (probe_f_free * cur > c_hz * 1.05);
if (cur < kmax && !cost_limited && !throttled && out_now < c_hz*0.95) { k = cur + 1; }
```

理由：`free×cur > C` 说明这个 k 下输入已经过剩，**"输入看起来慢"是我们自己的回压**；
此时升 k 只会把目标输入率再压低（P1 的 25% 输入换 4% 输出）。日志：

```
df C-target: probe measured 58.5 fps free at k=3 (146% of C) - refusing to raise k, the input is throttled by us
```

### F4 探针窗口 600 ms → 350 ms

600 ms 里游戏比消费端多跑 ~12 帧，正好越过 producer 的 colour watermark（环 16，上限 14）
→ 发布被跳 → 探针组出现 `gap=15.7/1k`、`HITCH=18`（其余组只有 1–2 条）。
350 ms 把越界量压到 ~7 帧，代价是每窗口样本从 ~36 个降到 ~21 个（`dpub>=2` 仍然满足）。

## 2. 预期行为变化

| 场景 | 之前 | 之后 |
|---|---|---|
| 60 限帧 + `--df-probe` | 探针报 k=2 但被拒；或 3↔2 每秒来回 | k=2 被接受并驻留 3 s，输入应升到 ~58–60 |
| 60 限帧（无探针） | `median=27ms` → 升到 k=4 | 探针一旦测过，8 s 内不再因"输入慢"升 k |
| 探针窗口本身 | `gap` 15.7/1k、HITCH 18 | 目标 `gap` ≈0、HITCH ≤ 非探针组 |

## 3. 怎么验证（只需重跑两组）

```bat
rem 限帧 60
df_09_60_c4_probe.bat        rem 120 s
```

看三行：

```
df probe: window closed, free=5x.xx fps ...
df probe: free rate suggests k=2 and the batch fits (...) - accepting
df C-target: ... -> k=2 (was 3 ...)
```

并在 `windows.jsonl` 里确认：`k` 稳定在 2、`q_meas` 仍为 0、`P_total_ms` < 16.7、
`P4_gap_per1k` 回到 ~0、`K_k_switches` 不再每秒增长。

若 `k=2` 被接受但 `P_total_ms` 长期 > 16.7（`load` > 90%），说明消费卡在 2x 下确实装不下——
那才是"60/2x 不可达"的真正证据，而不是控制律的锅。

---

## 4. 第二轮数据后追加的三处修正

### 4.1 F4 是空操作（已修）

探针窗口写的是 350 ms，日志却始终是 `over 999285 us`：**决策 tick 是 1 s**，
`probe_until` 只控制"在 tick 之间不要提前关闭"，所以 350 与 600 完全等效，
producer 仍然会跑满 1 s（约 12 帧）越过 colour watermark。

```cpp
probe_until = now_ms + 350;
next_ms     = now_ms + 350;   // 让下一次 tick 正好落在窗口结束处
```

### 4.2 指标 bug A：`--df-presenter` 下 HITCH 阈值取错

`140_frame.inc` 的 HITCH 判据：
`expect = (g_pace_ms > 0) ? g_pace_ms : g_arrival_ms_ema`。
DF presenter 用 `g_df_next_tick`，**从不设置 `g_pace_ms`**，于是回落到 WGC 到达间隔；
一旦 DWM 在重复合成（帧率翻倍），`arrival` 减半，每个正常的 `k·V` 间隔都被判成 HITCH
（2026-11-28 一次无效运行里 37 条假 HITCH）。

```cpp
const double expect = (g_pace_ms > 0.0) ? g_pace_ms
                    : (g_df_presenter && g_fg_interp_actual >= 1)
                          ? (g_fg_interp_actual + 1) * refresh_ms()
                          : g_arrival_ms_ema;
```

### 4.3 指标 bug B：颜色捕获全重复时没有告警

`003231` 组日志里唯一线索是 `pair: exact=0 ... dup=80 (total=0)`——每窗 80 帧全是重复帧，
说明 WGC 拿到的画面没有更新（窗口被遮挡 / DWM 重复合成 / overlay 失去顶层）。
该次运行的所有 coast/hitch 数字都是假象。

现在 `windows.jsonl` 新增 `I_dup_ratio`，并在 `dup/(dup+total) > 0.5` 且样本 ≥20 时打一次：

```
WARNING: colour capture is duplicating (N of M frames): the game window is occluded,
         DWM is re-compositing duplicates, or the overlay lost topmost. Run NOT usable.
```

## 5. 第二轮（60 档）的验收结果

`20261128-003259`（60 限帧）：

```
df probe: window closed, free=60.04 fps over 999285 us (60 pubs)
df probe: free rate suggests k=2 and the batch fits (2.8 ms <= 95% of 16.7 ms) - accepting
df C-target: ... -> k=2 (was 3, input_target=60.00); applied=2x max=4x
```

k=2 的 39 个窗口（1560 批次）：

| 指标 | 值 |
|---|---|
| 输入 | 16.82 ms（59.4 fps） |
| 整数间距 | 1513 @2vb（97.0%），38 @3vb，9 @1vb |
| `q_meas` | p50/max = 0.00000 |
| `alt` | 29 / 1560（1.9%） |
| `budget_err` / `miss` / `gap` / `hitch` | +1 / 0 / **0.0 per1k** / **0** |
| 消费卡 | `total=2.86 ms`，`load=25%`（预算 16.7 ms） |

即：**60 fps 输入、120 fps 输出、间距 97% 恰好 2 个 vblank、零缺口**，消费卡余量 5.8×。
