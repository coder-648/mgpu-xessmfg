# OptiScaler 的 FSR/XeFG MFG 实现：能借什么、不能借什么（2026-11-28）

> 源码：`third_party/OptiScaler-master/OptiScaler/`
> - `framegen/xefg/XeFG_DynamicCount.h`（819 行，动态 k 控制器）
> - `framegen/xefg/XeFG_DynamicCap.h`（259 行，"目标即上限"模式）
> - `misc/FrameLimit.{h,cpp}`（FPS 限制器 + 等待原语）
> - `framegen/ffx/FSRFG_Dx12.cpp`、`framegen/dlssg/`（其它 FG 输出的同一套骨架）
> - `third_party/MFG-Unlocker-main/source/native/xess/xefg_dynamic_count.h`（同一控制器的
>   standalone 移植版，注释更完整，本机可读）

## 1. 它有一整套"动态 k"控制器（我们没有）

`XeFG_DynamicCount.h` 的头注释把规则写得很全，摘要：

```text
每帧决策（不是每秒）：count = 让 presented rate 最接近 target 的那一档
带宽（±0.8 于 n+0.5）  上阶梯驻留 0.3 s，下阶梯 1 s
每次换档在"旧 count 的 3 帧还在飞"之后判 1.5 s，没变好就撤销
每个生成的帧必须赚到"自由时它带来的速率"的 30%（帧的成本 = GPU 时间）
失败记忆：退避 3 s→60 s；"游戏没有变轻"（同 count 下 presented 没有多 8%）就一直封着
它学习每生成一帧的成本，并在"目标达不到"时把当前速率记作目标 20 s
```

输入（`Sample`）：`presented fps`、`target fps`、`refresh`、`limit fps`、真实帧时间、
**waitShare**（游戏有多少时间花在"等我们"）、`maxCount/minCount/rounding`。

## 2. 为什么它需要动态 k，而我们不需要

它的注释第一句就是原因：**目标只是目标，能压住 presented rate 的只有 FPS 限制或 V-Sync**。
OptiScaler 是游戏进程里的代理，**不能长时间按住游戏的 Present**（那是别人的帧），所以它只能
"每帧挑一个 k 去逼近目标"。

我们能按住（credit 把输入钉到 `C/k`），所以我们的静态 k + 限速**更简单也更稳**：
它自己文档里"有 cap 时"的规则就是 `count = target / real_rate − 1`，和我们的
`k = ceil(R/f_cap)` 是同一件事，只是我们不需要那 800 行状态机。

## 3. 能借的四条（按价值）

### 3.1 `waitShare` = "谁在限流"的免费判据（**最值得马上用**）

```text
waitShare = (我们让游戏等的时间) / (游戏的帧间隔)
  ≈ 0     → 游戏自己是瓶颈（它的限帧/CPU/GPU）
  高      → 是我们在压它
```

OptiScaler 用它区分 `Capped` / `unseen`，我们**已经在发布这个数但从来没读过**：

```cpp
// producer.cpp:5234
const uint32_t old = g_df_sync->bp_wait_us_ema;
g_df_sync->bp_wait_us_ema = (old == 0) ? spent_us : (old*7 + spent_us)/8;   // 共享页里
// consumer 侧 modules/*.inc：一次都没有读它
```

**用本机数据验证**（`collect_20261128_075047/producer_metrics.jsonl`）：

| 组 | pubs/s | `C1_wait_us_avg` | **waitShare** | 真实情况 |
|---|---|---|---|---|
| A `df_33`（k=3，限帧 50） | 40.6 | 12.1 ms | **0.49** | 我们在限流（50→40）✓ |
| B `df_30` 台阶中段 | 36.9 | 11.7 ms | **0.44** | 同上 ✓ |
| C `df_34`（k=4，限帧 25） | — | 2.2 ms | **0.10** | 游戏自己是瓶颈，我们没压它 ✓ |

⇒ 这个信号**不需要 probe、不需要 30 s 校准**，就能回答 `we_are_the_limiter()`。
我们现在的实现是"有 probe 就比速率、没 probe 就退回 `pinned>=3`"，而 `pinned` 那条正是 T6
卡在 2x 的根因（pending 恒在目标深度 ≠ 我们在限流）。**换成 waitShare 可以整条删掉。**

### 3.2 `FrameLimit::combined_sleep`：比我们的 `Sleep(1)` 更准的等待原语

```cpp
CreateWaitableTimerExW(NULL, NULL, CREATE_WAITABLE_TIMER_HIGH_RESOLUTION, …)  // 高精度定时器
if (ns <= 2ms) busywait_sleep(ns);
else           timer_sleep((ns - 2ms)/100);
if (剩余 > 0)  busywait_sleep(剩余);        // 补掉 timer 的过冲
```

我们的 tick 是 `if (还有 >2 ms) Sleep(1)` 的循环（1 ms 粒度 + 自旋）。它这套是
**高分辨率定时器 + 最后 2 ms 自旋 + 残差补偿**，抖动小得多。对"必须在 vblank 前提交"这件事
直接相关。

### 3.3 "每多一张必须赚到 30% 的速率"（我们缺的成本闸门）

```text
一个生成的帧要证明自己值：它带来的 presented rate 增益 ≥ 自由时理论增益的 30%
（帧的成本 = GPU 时间，他们会从历史换档里学这个成本）
```

这正是我们 A11 想表达但做不到的事（我们只有 CPU 侧的 `c_own_ms`，接近失效）。
**要落地必须先有 V3（每帧 GPU 时间）**；有它之后这条规则可以直接照抄，而且比我们的
`cost_limited` 可靠。

### 3.4 失败记忆 + 指数退避 + "judge after N frames in flight"

我们没有。第五轮数据显示 `K_k_switches = 1`，所以**现在不需要**；但如果将来把 k 放得更激进
（比如引入 beat-first 自适应），它就是防止 2↔3 反复的参考实现。

## 4. 试过但**不成立**的一条（记录以免重复踩）

它文档里还有一句诱人的话：反推游戏自由速率时，"把在 OptiScaler 里等掉的时间加回去"。
我们试算了：

```text
df_33：I_game 24.63 ms，C1_wait 12.05 ms  →  1000/(24.63−12.05) = 79.5 fps
同组 probe 实测 free = 50.2 fps                        ← 差 1.6×
```

原因：我们的 wait 是 **token bucket 的批量等待**（少数帧等很久，平均下来 12 ms/帧），而且游戏
的 GPU 工作在等待期间仍在跑 —— 所以"减掉等待"不等于"自由间隔"。**这条在我们的管线里不成立**，
`f_cpu` 仍然只能靠校准（或将来 V5 的 intent 检测）。

## 5. 结论

| 借 | 不借 |
|---|---|
| ✅ `waitShare` 替掉 `we_are_the_limiter()`（probe-free，数据已验证） | ❌ 动态 k 的 800 行状态机（我们能限速，不需要追目标） |
| ✅ `combined_sleep` 的等待原语（高精度定时器 + 残差补偿） | ❌ "减掉自己睡的时间"式 f_cpu 反推（本机差 1.6×） |
| ✅ "每多一张赚 30%"的成本闸门（等 V3 的 GPU 时间） | ❌ 它的 `XeFG_DynamicCap` 模式（我们的 libxess_fg 1.3.1 头文件里没有 dynamic API） |
| ✅ 失败记忆/退避（将来放宽 k 时用） | |
