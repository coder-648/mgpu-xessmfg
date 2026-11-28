# v3 控制器第二轮缺陷审计（2026-11-28 晚，对标 FSR3 / OptiScaler）

> 第一轮（`DESIGN_CONTROL_DEFECTS_2026-11-28.md`，D1–D10）审的是**模型缺什么**，
> 其中 5 条已经在 v3 落地（四态状态机 / 裁决回滚 / 准入合成 / 精确节拍 / D9·D10）。
> 这一轮审的是**落地之后新出现的东西**：新机制自己的缺陷、新机制之间的相互作用、
> 以及"我们以为借来了、其实没借对"的部分。
>
> 参考实现都在本仓库里，行号可查：
> - `third_party/FidelityFX-SDK-2.4.0/Kits/FidelityFX/framegeneration/fsr3/dx12/`
> - `third_party/OptiScaler-master/OptiScaler/framegen/xefg/XeFG_DynamicCount.h`
> - **我们自己的逐行移植版**：`dynamic_frame/include/xefg_dynamic_count.h`（853 行，GPL-3.0）
>
> 编号用 **A1–A13**（Audit），与第一轮的 D 编号不重叠。每条都写"现场怎么看得出来"——
> 第六轮的数据回来时，这些行号能直接对上日志。
>
> ## 落地状态（2026-11-28 16:48，v3.1）
>
> **A3.1 + A3.2 已实现、已重建、已部署**（第六轮开跑前落地，理由见文末"与第六轮的关系"）：
>
> ```text
> df_test\dynamic_frame.exe        7f1ebc90 2858d07e c0e18cc1 cd9c96a2
> bin\x64\xess_mfg_producer.dll    be9f4648 737d45b8 d3790aa1 4c29b6b0
> 旧版（对照）                     8df43c3b… / 00806f66…
> 备份                             bin\x64\df_test\backup_20261128_164844\
> ```
>
> 具体改动：`160_main.inc`（S2 去掉 `have_probe`、阈值 0.15/0.10、`we_are_the_limiter`
> 收敛为 `g_df_state == 2`）、`producer.cpp`（`bp_wait_us_ema` 包住整个 credit 调用、
> 只统计 backpressure 位打开的帧）。其余 **A1/A2/A4–A13 仍未改**，本文件其余部分保持
> "缺陷是什么"的原样，作为下一轮的待办。

## 缺陷一览（按用户可感知程度排序）

| # | 缺陷 | 严重度 | 一句话 |
|---|---|---|---|
| **A1** | 裁决判的是"输入能不能到"，而失败模式是"输出有没有变好" | **高** | 换档后 hold 从 3vb 掉成 2/4vb 交替，裁决一个字都不会说 |
| **A2** | 裁决窗口被 dwell 吞掉 | **高** | 设计是"1.5 s 后连续观察"，实际是"3–4 s 后取一个瞬时值" |
| **A3** | "谁在限流"有三套判据，且深度门的等待不进 waitShare | **高** | T2/T3（深度 2/3）下共享页 waitShare 读 ~0 → 状态机谎报 S1 free；`C1_wait_us_avg` 与 `K_bp_wait_us` 会分叉 |
| **A4** | 回滚要等"下一次有测量"才生效 | 中 | S0/无限流时回滚被无限期挂起，之后随机覆盖一个正确的决策 |
| **A5** | 失败记忆是全局单槽，且换限帧不清空 | 中 | T7 里 30 档失败的记忆会拦住 60 档，最长 60 s |
| **A6** | tick 相位自累加，不锚到上一次真实 Present | 中 | 精确等待修了粒度，没修相位漂移；每 N 帧一次整槽跳变 |
| **A7** | k 没有死区/带宽，稳定性全靠"探针没过期" | 中（已修 v3.4） | 40 fps 限帧正是 `120/40=3.000` 的悬崖，probe 抖 0.5% → k 在 15 s 内 3→4→3 |
| **A8** | 探针是单点 350 ms 样本，无一致性检查 | 中 | 一次着色器编译 → f_cap=5.7 → 错 45 s |
| **A9** | "每多一张赚 30%"没落地，而 G1 已经在手 | 中 | `g_gpu_ours_ms` 采了，控制器 0 次读取 |
| **A10** | 两套 k 控制器可同时在线 | 低 | `--dyn-mfg` + `--df-presenter` 都写 interp，无互斥 |
| **A11** | D9 挂在 metrics 窗口上 | 低 | 不开 `--df-metrics` 就永不重读刷新率 |
| **A12** | `unmeasurable` 只打一次，OSD 没显示 | 低 | 第二次进入不可测静默；D10 的"让 OSD 显示"没做 |
| **A13** | 默认配置下（无 `--df-probe`）闭式决策实际冻结 k | 低（文档级） | 功能存在但默认不可用，日志只有 `f_cap=0.00 (none)` |
| **A14** | 裁决把"回滚"又立成假设 → S3 / 1x 下永久 ping-pong | **高** | T6 每 3 s 在 3↔4 之间跳 8 次；T4 每 4 s 把 FG 开关一次 |
| **A15** | `gpu_p95` 在"速率未知"时冒充 `f_cap` | **高** | 每组启动都被 139–147 fps 的渲染卡容量带偏到 k=1/2，3.4 s 后才回滚 |
| **A16** | `cur` 不反映"FG 已关" → 每 3 s 一次假的 `2->1` 换档 | 中 | R1 的 60 s 里 20 次 `k_switch 2->1`、`K_k_switches=20`（实际只该有 1） |

> **A14 / A15 已在 v3.2 验证通过**（2026-11-28 18:09 collect）：
> R2（25 限帧）`k_revert` 归零、`K_k_switches=1`、k 稳定 4；
> R1（1x）`K_fg_off=1` 全程、`not adjudicated (force-1x)`；
> R3 启动打 `no rate yet (S2 capped-us) - holding k=3`（不再被 gpu_p95 带到 k=2）。
> **v3.9（`47ea08bc…` + dll `840d8368…`，版本串 0.1.8）—— A17 + A18：**
>
> | 项 | 改法 |
> |---|---|
> | A17a | producer 的 credit 令牌累积从 `GetTickCount64()`（1 ms 量化）改成 QPC —— 它是速率权威，量化会渗进呈现间隔 |
> | A17b | `df_wait_until_ms` 最后 1 ms 从 `SwitchToThread` 改成 QPC 忙等（FSR3 做法；代价 ~4% 一个核） |
> | A17d | `frames.jsonl` 新增 `late_ms = t_present − next_tick`；windows 新增 `G2_tick_late_ms` |
> | A18a | 消费卡忙时改成 **sum(3D+HP3D+Copy)** 并做 EMA（`g_rs_cons_busy`）——这是**含 XeFG** 的"每输出帧 GPU 时间"的数据源 |
> | A18b | **升档的事前闸门**：`busy × (k+1)/k > 0.95` 就不升（A9 缺的"事前"那一半）；`df state:` 增加 `gpu=NN% g2=X.XXms` |
> | A18c | windows.jsonl 新增 `G2_cons_busy / G2_cons_busy_max / G2_ms_per_out` |
>
> **A4 / A8 / A9 / A10 / A11 / A12 / A13 已在 v3.8（`3b48854a…`，0.1.7）一次性收尾：**
>
> | 项 | 改法 |
> |---|---|
> | A4 | 回滚从 `if (f_cap>1)` 里搬出来**立即生效**（`df revert applied: k=a -> b`），并置 1 s dwell |
> | A8 | 探针三关：`dpub≥8`、窗口 300–500 ms、与上次差 >15% 时不采信（等 3 s 重测，连续两次一致才接受）|
> | A9 | `df state:` 里增加 `g1=%.2fms`（我们自己的 GPU 时间，供离线归因）|
> | A10 | `--dyn-mfg` 在场时 `df C-target` 整体让路（`df C-target: disabled (--dyn-mfg owns k)`）|
> | A11 | 30 s 重读显示模式搬出 metrics 块；变化时 `g_df_probe_invalidate` 作废旧校准 |
> | A12 | `unmeasurable` 每个 episode 都能再报（离开 S0 复位）；**OSD 状态仍未加** |
> | A13 | `df state: no rate yet … (probe pending / disabled - add --df-probe)` 已可见 |
>
> **A16 是 R1 暴露的**，已在 v3.3（`3b48854a…`，版本串 0.1.7）修掉。


> **第六轮实测（2026-11-28 17:47 collect）追加了 A14 / A15，且已在 v3.2 修掉**
> （`df_test\dynamic_frame.exe 3b48854a…`）。A14 的证据是事件时间线，A15 的证据是
> 每组的 `df solve: f_cap=1xx fps (gpu_p95) -> k=1/2`。两条见文末。


---

## A1 裁决的判据量错了对象（最严重）✅ 已落地（v3.5）

> **v3.5 定稿**：判据换成 `out_hz = present_delta / vblank_delta × R`（DXGI frame statistics，
> 就是 M10 那两个数），并改成**非对称**（OptiScaler 的语义）：
>
> ```text
> err = max(0, R − out_hz)
> 升档 k+1：err_before ≤ 2%R  或  (out_after − out_before) ≥ 30%·err_before
> 降档 k−1：err_after ≤ max(2%R, 93%·err_before)
> ```
>
> 为什么升档要单独一条：对称的"靠近 7%"对升档太松 —— 96→100 只补 4 fps（缺口 24 的 17%）
> 也会被判兑现，而那正是"多插一张白烧 GPU"的典型。`tests/df_judge` 20 项把这个边界钉住。
> 另外只有**出自速率决策**的变化才裁决：画质阶梯 L1/L2、beat、A11 都是约束（故意让 C<R），
> 用"靠不靠近 R"去判它们会自相矛盾。

**代码**（`160_main.inc:1817-1838`）：

```cpp
const bool ok = (probe_fresh && probe_f_free > 1.0)
                    ? (probe_f_free >= 0.97 * want)      // want = c_hz / k   ← 输入目标
                    : (f_est      >= 0.95 * want);
```

判的是"游戏能不能喂到**新 k 的输入目标**"。但换档真正的失败模式是**输出变差**：
k 多一张 → 渲染卡每 tick 要出 k 张 → GPU 排不下 → hold 在 3/4 vb 之间交替，
或者 k 少一张 → 我们在压游戏，但 XeFG 的 k 张分摊不到 k 个 vblank。这两种失败
**都不会改变游戏能跑多快**，所以这条判据一个字都测不到。

更糟的是它多半**恒真**（同义反复）：

| 决策来源 | 裁决用的数 | 结果 |
|---|---|---|
| `f_cap = probe_f_free` | 同一个 `probe_f_free` | `ceil(R/f) = k` ⇒ `f ≥ R/k` ⇒ 恒真 |
| `f_cap = gpu_p95` | probe | `k = ceil(R/gpu) ⇒ R/k ≤ gpu < probe` ⇒ 恒真 |
| `f_cap = median` | `f_est`（同一个中位数） | 同上，恒真 |

也就是说：**在探针新鲜的稳态里，裁决永远不会失败**。它会失败的唯一路径是
"决策时用旧探针，裁决前恰好又来了一次新探针，且新值低 3%" —— 那是随机噪声，
不是我们要防的失败。

**对标**：

- OptiScaler 的判据是**输出落的带**（`include/xefg_dynamic_count.h:60-64` 的规则注释）：
  "A step down is undone when they fall under the new count's band (7% more short ends it early)"，
  而 `Free()` 里所有判断都建立在 `presented` 上（`presented < target * HoldShare(count)`，
  见 `:375-403`）。它从来不看"游戏能跑多快"，因为它是进程内代理，**presented 就是它的真值**。
- FSR3 更直接：`presentQpcDelta` 由**输出**的 present 间隔算出
  （`FrameInterpolationSwapchainDX12.cpp:822-888`），控制量就是输出的节拍。

**修法**（三件事一起做才成立）：

1. 判据换成输出：`presented`（`presented_seq` 增量 / 窗口内 hold 均值）；
   > 现成的量已经有了，见 [`SMOOTHNESS_METRIC_2026-11-28.md`](SMOOTHNESS_METRIC_2026-11-28.md)：
   > `frames.jsonl` 的 `sync_refresh` 之差 vs `k·m` 给出 `slip/s`、`hitch/s`、`phase_p99`。
   > 裁决应当读的就是这三个数，不需要新采集点。
2. 换档后先等"旧 k 的帧飞完"再开窗（见 A2）；
3. 判定用**带**而不是点：`k` 增加后要求 `presented ≥ 0.93·target` 且 hold 的
   众数仍在 `k` 个 vblank 上；否则回滚。0.93 对应 OptiScaler 的 7%。

**现场判据**：T7 里如果仍然一条 `df judge: … did not earn it` 都没有，而
`M5_hold3` 在某个窗口掉到 90% 以下 —— 那就是 A1：失败发生了，但裁决没看见。

---

## A2 裁决窗口被 dwell 吞掉 ✅ 已落地（v3.5）

> **v3.5 定稿**：裁决整块搬成 `df_judge_tick()`，调用点在 `warm_ticks` / `dwell` **之前** ——
> dwell 只挡新决策，不挡裁决。窗口 = 换档时刻到 `start + 1500 ms` 的那个 tick（≥1.2 s），
> 期间累积 DXGI 计数；数据不可用（统计冻结 —— R1 里见过 5 s）时**延长一次、再不裁决**，
> 绝不凭坏数据回滚。

**代码**：

```cpp
if (now_ms < dwell_until) { return; }        // 160_main.inc:1715  ← 在裁决块之前
...
if (s_pending.active && now_ms - s_pending.start_ms >= 1500) {   // :1817  ← 在它之后
```

换档时 `dwell_until = now_ms + 3000`（`:2151`）。决策 tick 是 1 s，所以：

```text
t=0     换档，登记 s_pending，dwell 到 t+3000
t+1s    决策 tick → 被 dwell 挡掉        ← 裁决也在这里面，根本没执行
t+2s    同上
t+3s    第一个能跑到的 tick → 裁决：now-start=3000 ≥ 1500 ✓
```

**实际裁决延迟是 3–4 s，且只取一个 tick 的 `f_est`/`probe` 瞬时值。**

**对标**：OptiScaler 写得很清楚（`:59-60`、`:488-489`）：

```text
"Each change is judged on the frames after the 3 still in flight for the old count,
 for 1.5 s."                                  // 连续 1.5 s 的窗口，不是瞬时采样
kHoldUpMs = 300.0;  kHoldDownMs = 1000.0;     // 驻留是 0.3 / 1.0 s，非对称
```

它的窗口是**测量窗**（持续累积 1.5 s 的 presented），而我们的"1.5 s"只是个
**下限**，真正的行为取决于 dwell 和 tick 相位。

**修法**：把裁决从 `df_control_tick` 里拆出来，做成一个独立的观测器：

```text
换档时   judge.start = now + inflight_frames * frame_ms   (inflight ≈ 3)
          judge.acc_presented = acc_hold = 0
每 tick  if (now in [start, start+1500]) 累积 presented 增量与 hold 直方图
到期     用累积值判定（A1 的带判据），然后清状态
dwell    只挡"新决策"，不挡裁决
```

顺便把 dwell 改成非对称：上调 k（多插一张）驻留 1 s，下调 k 驻留 0.3 s ——
OptiScaler 的 0.3/1 就是这个方向（它的 up 是"更快试探"，down 是"更慢放弃"，
因为它不能按住游戏）。

**现场判据**：`events.jsonl` 里 `df judge` 与它对应的 `k_switch` 的时间差。
如果全部 ≥3 s，A2 成立。

---

## A3 "谁在限流"有三套判据，且深度门的等待不计入 waitShare ✅ 已落地

> **v3.1 改动**：S2 去掉了 `have_probe &&`；阈值统一成 **0.15（进）/ 0.10（出）**；
> `we_are_the_limiter` 变成 `return g_df_state == 2;`（单一权威）。
> 生产者侧 `bp_wait_us_ema` 改为包住整个 `df_present_credit_wait()`，并且只统计
> backpressure 位打开的帧（probe 窗口的 0 等待不进 EMA）。
> 下面保留原始分析，作为"为什么要这么改"的依据。

这是本轮**新机制互相踩**的那一条，会直接污染 T2/T3 的数据。

### A3.1 三套判据

| 位置 | 判据 | 阈值 |
|---|---|---|
| 状态机 S2（`160_main.inc:1858`） | `have_probe && wait_share > …` | 进 0.30 / 出 0.10 |
| `we_are_the_limiter`（`:1840-1846`） | probe 比速率 → `wait_share` → `pinned>=3` | 0.15（无双阈值） |
| 状态机 S3（`:1862-1864`） | `!have_probe && wait_share < 0.15 && f_est < 0.95·target` | 0.15 |

同一个问题三个答案，而且 **S2 额外要求 `have_probe`** —— 可是 waitShare 被引进来的
理由恰恰是"不依赖 probe"。结果：没有 probe 时，我们明明在限流，状态机却说
`S1 free`（`:1873` 打的那行 `df mode:` 会直接骗人）。

### A3.2 深度门的等待不进 waitShare（真 bug，且有两个口径可以对照）

生产端有**两处**统计等待，口径不同：

**(a) 共享页 `bp_wait_us_ema`（消费者读它算 waitShare）** —— 只覆盖令牌分支
（`producer.cpp:5250-5266`）：

```cpp
const uint64_t q1 = df_qpc_ticks();
const double spent_ms = ...(q1 - q0)...;
g_df_sync->bp_wait_us_ema = (old - old/10 + spent_us/10);
```

而 `q0` 是在**两段式等待**之前取的（`:5199-5201`），也就是在这**之后**：

```cpp
{   // 阶段 A 的深度硬边界  producer.cpp:5148-5166
    if (kd > 0 && pending >= kd) {
        ++g_df_wait_calls;
        while (... && GetTickCount64() < t_end2) { WaitForSingleObject(ev2, 4); }
        if (pending >= kd) { return; }        // ← 直接 return，spent_ms 从未计算
    }
}
```

**(b) `C1_wait_us_avg`（producer_metrics.jsonl）** —— 包住整个 credit 调用
（`producer.cpp:5620-5630`）：

```cpp
const uint64_t dm_w0 = df_qpc_ticks();
df_present_credit_wait(c);              // 深度门 + 令牌桶都在里面
g_dm_wait_us += df_qpc_us(df_qpc_ticks(), dm_w0);
```

所以 **`C1_wait_us_avg` 是对的，`bp_wait_us_ema` 漏了深度门**。
消费者这边：

```cpp
const double wait_share = df_sync_ok()
        ? (g_df_sync->bp_wait_us_ema * 1e-6 * f_now) : -1.0;   // :1801-1803
```

于是 T2（`--df-kernel-depth 2`）里：pending 恒被门钉在 ≤2 → 令牌很少不足 →
`bp_wait_us_ema ≈ 0` → `wait_share ≈ 0` →

1. 状态机判 `S1 free`（因为 S2 要 >0.30）—— **日志与事实相反**；
2. `we_are_the_limiter`：`if (wait_share > 0.0) return wait_share > 0.15;`
   —— 只要有一个亚毫秒的令牌等待，`wait_share` 就是 0.02 而不是 0.0，
   于是走 `> 0.15` 分支返回 **false** → `f_cap = f_est`（被自己塑形的中位数）
   → 3↔4 震荡的旧病复发。这条 fallback 的开关居然是**浮点 `> 0.0`**。

**对标**：OptiScaler 只有一个 `WaitShare()`（`:463` 的 getter，定义见 `Sample.waitMs / frameMs`；
所有规则读它：`:204`、`:396`、`:428`、`:430-440`），
不管是自由还是受限，所有规则读同一个数。它的等待是"游戏在 present 路径里等掉的时间"，
**包含它自己的限速器**——这正是我们漏掉的部分。

**修法**：把 `bp_wait_us_ema` 的计时改成和 `C1_wait_us_avg` 同一个范围 ——
在 `MgpuProducerPresent` 里 `df_present_credit_wait()` 前后各取一次 QPC，
或者干脆把 `g_dm_wait_us` 的增量除以 `g_dm_waits` 写进共享页（已经算好了，只是没发布）。
后者更省：`g_df_sync->bp_wait_us_ema` 本来就是 EMA，用同一窗口的均值替换即可。

另外两条（可以一起做）：

2. `we_are_the_limiter` 删掉三分支，直接 `return g_df_state == 2;`（单一权威 = 状态机）；
3. S2 的 `have_probe &&` 去掉 —— 它让滞回只在开了 `--df-probe` 时才存在。

**现场判据（这次是铁证）**：T2 同一窗口的两个数：

```text
producer_metrics.jsonl : C1_wait_us_avg   ← 含深度门（正确口径）
windows.jsonl          : K_bp_wait_us     ← 共享页（漏深度门）

正常（深度关） 两者应接近（差 <20%）
A3.2 成立       C1_wait_us_avg 远大于 K_bp_wait_us（例如 8–12 ms vs 0.2 ms）
且此时 df mode: 全程 S1 free —— 两条同时出现，A3 无疑
```

---

## A4 回滚要等"下一次有测量"才生效 ✅ 已落地（v3.8）

**代码**（`160_main.inc:2048-2062`）：

```cpp
if (f_cap > 1.0) {                       // ← 整个决策体都在这个门里
    k_new = ceil(c_hz / f_cap);
    ...
    if (s_revert_to != 0) {              // 回滚优先
        k_new = s_revert_to;
        s_revert_to = 0;
    } else if (s_fail_until != 0 && ...) { k_new = cur; }
    ...
    k = k_new;
}
```

`s_revert_to` 是在裁决块（:1832）里设的，但**只有 `f_cap > 1.0` 时才会被消费**。
而 `f_cap == 0` 恰好是三种常见状态：S0（无测量）、`we_are_the_limiter` 成立且无 probe、
probe 过期且被自己限流。于是：

```text
t=0    换档 2→3，1.5 s 后（实际 3 s）判失败，s_revert_to=2
t=3s   f_cap=0（无限流判据成立）→ 决策体整段跳过 → 回滚没执行
t=3s…  一直跳过
t=57s  某次 f_cap>1 → k_new 被强制写成 2，把当时算出来的（可能是对的）k=4 覆盖掉
```

回滚变成了一个**延迟的、无主的地雷**：它既不及时，也不属于它当初的那个上下文。

**对标**：OptiScaler 的回滚是即时的 `Change(count-1, …)`，带 `Reason::Undo`
（`xefg_dynamic_count.h:340-355` 的 `Capped` 分支与 `:59-64` 的 judge），
它不排队 —— 因为 count 是每帧生效的，下一帧就变。

**修法**：回滚在裁决处直接写 `k`（并 `dwell_until = now + 1000`），不经过 `f_cap` 门；
如果当前 tick 不能立即应用（比如 `--df-no-interp`），至少打 `revert_deferred` 事件，
不要静默挂起。

**现场判据**：`events.jsonl` 里 `k_revert` 之后 3 s 内没有对应的 `k_switch`。

---

## A5 失败记忆是全局单槽，且换限帧不清空 ✅ 已落地（v3.7）

> **v3.7 定稿（OptiScaler 的结构，换成我们的输出口径）**：
>
> ```cpp
> struct DfStep { double out_at_fail; ULONGLONG until; UINT backoff_ms; };
> static DfStep s_steps[8];        // 按 to_k 索引
> ```
>
> - 失败只封**目标那一档**（`s_steps[to_k]`），不再封"任何换档"；
> - 封禁的前提是**输出没变好**：`out_now < out_at_fail × 1.08`（旧版拿 `f_cap` 比，正是 A1 的口径问题）；
> - 每一档的退避各自翻倍（3 s → 60 s），兑现即清该档；
> - `g_df_intent_hz`（游戏限帧/VSync）一变，**所有档**的等待与记忆清零 —— 旧目标下的失败
>   对新目标没有意义（OptiScaler: "a new target or rounding clears the waits"）。
>
> `tests/df_steps` 15 项钉住三条性质：只封目标档、封禁用输出比较、新目标清空。

**代码**（`160_main.inc:1811-1815`）：

```cpp
static UINT      s_revert_to = 0;
static double    s_fail_load = 0.0;      // 失败时的 f_cap
static ULONGLONG s_fail_until = 0;
static UINT      s_backoff_ms = 3000;
```

一套变量服务所有档位。所以：

- 在 k=4 上失败 → `s_fail_until` 封住**任何** `k_new != cur`，包括毫不相关的 k=3；
- 玩家把游戏内限帧从 30 改成 60（全新目标）→ 失败记忆与退避**照样生效**，
  最长 60 s 不重试。T7 就是 60→30→60，第二段台阶正好踩这条。

**对标**：OptiScaler 是**每步一份**状态（`:57-69`）：

```text
"Each step down keeps its own wait and the presented rate it failed at:
 after a failure the wait doubles (quadruples after falling more than 15% short),
 up to 60 s, and the step stays blocked while the game is no lighter
 (presents at most 8% more at that count)."
"a new target or rounding clears the waits."        ← 我们完全没有这一条
```

注意它的"8% 更多"是**在同一个 count 上**比较 presented，我们是拿 `f_cap`（输入侧）
比较——又是 A1 的同源错误。

**修法**：

```cpp
struct Step { UINT to_k; double fail_fps; ULONGLONG until; UINT backoff; };
static Step s_steps[8];                 // 按 to_k 索引
// 目标变化（g_df_intent_hz != last_intent）时：全部清空，保留 probe
```

**现场判据**：T7 第一段台阶（60→30）如果出现过一次 `k_revert`，看第二段（30→60）
的 `df solve` 是否被延迟 >5 s；被延迟就是 A5。

---

## A6 tick 相位是自累加的，不锚到上一次真实 Present ✅ 已落地（v3.6）

> **v3.6 定稿（FSR3 的做法）**：删掉 `g_df_next_tick += slot`，改成每次 Present 之后
> `g_df_next_tick = qpc_ms() + slot`。效果：
>
> | | 旧（自由累加） | 新（锚到上次 Present） |
> |---|---|---|
> | 一次迟到 8 ms | 下一拍只隔 17 ms（追赶）→ 显示侧 4 vb + 2 vb | 下一拍仍隔 25 ms → 稳定 3 vb |
> | k 变化 | 相位跳一次，要等"晚一整槽"才自愈 | 下一拍就按新 slot 重锚 |
> | 现场量 | `df_33` 117 s 里 885 次成对错位（每 133 ms 一次） | 验收指标：`df_smooth` 的 slip/s 应在 0.1 量级 |
>
> 两种分支（新帧 / reuse 上一帧）都走 `run_frame`，所以锚点总在"刚 Present 完"。
> 队列空且从未 Present 过时退化为 `now + slot`（不原地转）。

**代码**（`160_main.inc:2349-2357`）：

```cpp
if (now < g_df_next_tick) { df_wait_until_ms(g_df_next_tick); ... continue; }
if (now - g_df_next_tick > slot) { g_df_next_tick = now; }
g_df_next_tick += slot;
```

`g_df_next_tick` 是**理论网格**，只在迟到超过一整槽时才被 `now` 纠正。
`df_wait_until_ms` 的最后 2.5 ms 是 `SwitchToThread()`（不是忙等），
每次过冲 0.2–1 ms 都留在网格里，逐帧累积；累积到一槽时发生一次**整槽跳变**。
这正是 `hold` 分布里那 2.1% 的候选来源之一——第五轮把它归给"XeFG pacer"，
但相位漂移在我们这一侧就已经产生了。

**对标**：FSR3 每帧重锚（`FrameInterpolationSwapchainDX12.cpp:783`）：

```cpp
uint64_t targetQpc = previousPresentQpc + frameInfo.presentQpcDelta;
```

`previousPresentQpc` 在**真正 present 之后**更新，所以过冲不会累积；
`presentQpcDelta` 变化时（速率切换）相位自动跟着走。

**修法**：

```cpp
// 每帧 Present 成功后： g_df_last_present = qpc_ms();
// 下一 tick 目标：
g_df_next_tick = g_df_last_present + slot;
if (g_df_next_tick < now - slot) { g_df_next_tick = now; }   // 大 hitch 才重置
```

`slot` 变化（k 或刷新率变）时立刻用上式重锚，避免切换瞬间的一次长/短间隔。

**现场判据**：`K_present_interval_*` 的直方图若在 25.0 ms 两侧出现**周期性**
±0.5 ms 漂移后突然回跳，就是 A6。也可以在 OSD 上加一条 `target−actual` 曲线
（FSR3 有 `_DebugPacing`，我们只有 OSD 基础设施，还没画）。

---

## A7 k 没有死区/带宽，稳定性全靠"探针没过期" ✅ 已落地（v3.4）

**代码**：`k_new = ceil(c_hz / f_cap)`（`:1941`），无死区、无双阈值。
唯一的时间阻尼是 `dwell_until = now + 3000`（对称）。于是稳定性实际取决于
`probe_fresh`（`:1777-1778`，`period + 15 s`，默认 45 s）：probe 新鲜 → `f_cap` 是常量
→ k 不动；probe 一过期，`f_cap` 要么是 0（不动）要么是被塑形的中位数（乱动）。

这不是"控制器稳定"，这是"观测停更所以不动"。

**对标**：OptiScaler 把迟滞做在**档位空间**而不是时间上（`:12-16`、`:36-40`）：

```text
count 只在"目标/实测"距离当前档中心 (n+0.5) 达到 0.8 时才变；
to nearest, 2X holds from 71% of the target, 6X from 88%.
上阶梯驻留 0.3 s，下阶梯 1 s。
```

它对"2X 该保持到 71% 目标"是**算出来的**，不依赖任何新鲜度。

**修法（v3.4 已落地）**：在 `k` 上做死区（与 OptiScaler 的档位迟滞同构，但用我们自己的量纲）：

```text
k -> k+1   当 k * f_cap < c_hz * 0.97   // 当前档连 97% 都撑不满
k -> k-1   当 (k-1) * f_cap >= c_hz * 0.98   // 少一档仍能填满 ≥98%
否则       保持
```

> **三个版本的取值，以及为什么最后是 0.97/0.98**
>
> | 版本 | 上调 | 下调 | 问题 |
> |---|---|---|---|
> | 初版 | 0.92 | 1.02 | 1.02 太严：`(4-1)*39.84 = 119.5 < 122.4` → 上了 k=4 就回不来，白烧 39 张/秒 |
> | 第二版 | 0.92 | 0.995 | 0.92 太松：2↔3 边界留下 `[55.2, 59.7]` fps 的"两态都稳"窗口，58 fps 会停在 k=2（116/120 = 96.7% 填充，4 repeats/s）|
> | **定稿** | **0.97** | **0.98** | 每个边界的模糊带 ~1%，落在"填充差 ≤2%、肉眼看不出来"的位置 |
>
> 定稿值是被 `tests/df_band` 抓出来的：那组测试要求"固定点与起点无关"（任意起点
> 收敛到同一个 k），0.92/0.995 在 58 fps 上做不到，0.97/0.98 可以。
>
> 现场证据（第六轮 R3）：限帧 40 fps 正好是 `120/40 = 3.000` 的悬崖，probe 在
> **40.02 与 39.84 之间抖 0.5%**，k 在 15 s 内 3→4→3 翻了一次。定稿阈值下两端都收敛到
> **k=3**（`3×39.84 = 119.5 ≥ 0.98R = 117.6` 才允许下来，`3×40.02 = 120.1 ≥ 0.97R` 才允许上去）。

**为什么这对阈值不会来回振**（同一 `f` 下，`tests/df_band` 已用 11 个 f 值 × 3 个起点验证）：

```text
记 U(k) = (k*f < 0.97R)          上调条件
   D(k) = ((k-1)*f >= 0.98R)     下调条件

刚上调到 k（从 k-1）：上调前 (k-1)*f < 0.97R < 0.98R ⇒ D(k) 为假，不会立刻回退
刚下调到 k（从 k+1）：下调前 k*f >= 0.98R > 0.97R     ⇒ U(k) 为假，不会立刻弹回
```

阈值之间那 1 个百分点（0.97 ↔ 0.98）就是"必须变化足够大才动"的空白。`f` 本身变了才会动，
这正是我们要的：**由观测变化驱动，不由噪声驱动**。

决策 tick 是 1 s，所以 OptiScaler 式的 0.3 s / 1 s 驻留在这里自然满足（1 s ≥ 0.3 s）；
换档后的 3 s dwell 仍然照旧。

`--df-quality-min` 与 beat 分支保留在带宽之外（它们是约束，不是试探）；它们算出更小的
`k` 时不需要带宽，因为那是单向的。

**现场判据**：`K_k_switches` / 180 s。第四轮见过 15，第五轮 1。带宽上线后应稳定在 0–2，
而且**每一次 `k_switch` 都应能对应一次 `df probe` 或一次限帧改变**。

---

## A8 探针是单点 350 ms 样本，无一致性检查，却负责 30–45 s 的决策 ✅ 已落地（v3.8）

**代码**（`160_main.inc:1703-1709`）：

```cpp
const uint64_t dpub = ...(pub_seq - probe_pub0)...;
const uint32_t dt_us = df_qpc_us_since(probe_qpc0);
if (dpub >= 2 && dt_us > 0) {                    // ← 唯一的有效性检查
    probe_f_free = dpub * 1e6 / dt_us;
    probe_free_ms = now_ms;                       // ← 有效期 45 s
}
```

- `dpub >= 2`：350 ms 里只要 2 帧就算数。2 帧/350 ms = 5.7 fps，会被当作真实能力；
- 窗口里若正好有卡顿（着色器编译、读盘、场景切换）→ 那一次的 5.7 fps 会被
  当作 `f_cap` **用 45 s**；
- 没有方差、没有重测、没有"这次的 probe 和上次差太多就作废"。

**对标**：

- FSR3 用 `SimpleMovingAverage<10>`，并且**间隔 >0.1 s 就整体 reset**
  （`FrameInterpolationSwapchainDX12.cpp:822`、`:870-874`）——它明确把 hitch 当噪声剔除；
- OptiScaler 不采样"自由速率"，它**学习每生成一张的成本**（`_genSamples/_offSamples`），
  用多帧 presented 的差，而不是一次窗口。

**修法**：三行就能挡住 90% 的坏样本：

```text
1) 要求 dpub >= 8（350 ms @ 25 fps 应有 ~9 帧）
2) 要求 dt_us ∈ [300000, 500000]（窗口真的被守住了）
3) 与上一次 probe 相差 >15% 时，5 s 后重测一次；两次不一致就丢弃这次、保留旧值
```

**现场判据**：`[lock] df probe: window closed, free=… over …us (… pubs)` 那行的 pubs。
T1–T6 的 probe 行里如果出现 pubs < 8，A8 成立；如果某组的 `free=` 与相邻组差 2 倍，
也先怀疑这条。

---

## A9 "每多一张必须赚 30%" 没落地，而 G1 已经采到了 ✅ 已落地（v3.8）

**代码**：`g_gpu_ours_ms` 在 `013_render_side.inc:615` 声明、`:687` 更新（timestamp query，
EMA）；`grep -c g_gpu_ours_ms dynamic_frame/modules/160_main.inc` = **0**。
控制器里 A11 用的还是 `c_own_ms`（CPU 工作 ≈0.4 ms），所以那个门几乎是恒开的：

```cpp
const double c_own_ms = g_ms_work + g_ms_colour + g_ms_inputs + g_ms_fg + g_ms_xell;  // :1786
const double c_out = own_cost_per_output(k_new);                                       // :2022
if (c_out > 0.05 && c_out > refresh_ms()) { k_new = cur; }                             // :2023
```

0.4 ms/张 vs 25 ms 一槽 —— 它永远不触发。第一轮 D4 记的就是这件事，v3 没有解决。

**对标**：OptiScaler 的 `kWorth = 0.3`（`xefg_dynamic_count.h:340-355`）：

```text
if (mean < _checkBefore * (1.0 + share * kWorth)) {
    LearnCap(_checkBefore, nowMs);      // 学到"目标达不到"
    BlockUp(nowMs);                     // 封住上调
    return Change(count - 1, ...);      // 立刻退回去
}
Learn(count, mean);                     // 否则学习这一档的成本
```

它判的是**收益比**：多一张带来的 presented 增益是否 ≥ 自由时增益的 30%。
这个判据不依赖知道 GPU 时间是多少，只要能量 presented 增量。

**修法**（比"等 V3"更省）：不用 `g_gpu_ours_ms` 做除数，用它做**上报**；
判据用 presented：

```text
Δpresented(k→k+1) / 理论增益 = presented(k+1) - presented(k)  /  (c_hz / k - c_hz / (k+1))
若 < 0.3 → 上调不成立，BlockUp 60 s，并 retire 到原 k
```

`g_gpu_ours_ms` 同时进 `events.jsonl`（`dm_event_decision` 已有位置），
用来解释"为什么只赚到 12%"。

**现场判据**：T1（k=3，50 限帧，120 Hz）里 `G1_ours_gpu_ms` 如果是 1–2 ms 量级，
那"多一张"的成本主要不在我们这一侧，A9 的收益判据就只能靠 presented 增量 —— 数据会告诉我们。

---

## A10 两套 k 控制器可以同时在线 ✅ 已落地（v3.8）

**代码**：

- `df_control_tick()` 在 `160_main.inc:2277` 无条件调用（只挡 `g_df_no_interp`）；
- `fg_dyn_mfg_frame()` 在 `140_frame.inc:666` 按真实帧调用（`--dyn-mfg`）；
- 两者都写 interp（`fg_set_interp` / `fg_dyn_mfg_apply`），C4 还把 `df_k` 写进共享页
  给生产者限速（`:2127`）；
- `--dyn-mfg` 与 `--df-presenter` 之间**没有互斥检查**；只有 `--mode` 会顺手清掉
  `g_dyn_mfg`（`:526`），所以参数顺序会改变语义。

也就是说：`--dyn-mfg --df-presenter`（不带 `--mode`）会让 **OptiScaler 的控制器决定
插几张、我们的 C4 决定生产者跑多快**，两者用不同的 k，credit 速率与生成张数不匹配。

**修法**：`df_control_tick` 开头 `if (g_dyn_mfg) { return; }`（或让 `--df-presenter`
与 `--dyn-mfg` 在解析时互斥并打警告）。一行的事，但省一次"数据解释不了"的排查。

**现场判据**：日志里同时出现 `dyn-mfg: … -> …` 与 `df solve: … -> k=`。

---

## A11 D9 挂在 metrics 窗口上 ✅ 已落地（v3.8）

**代码**：`140_frame.inc:2752-2775` 的 30 s 重读刷新率，整段在
`if (g_dm_windows) { … }`（`:2658`）里面。没开 metrics → **永不重读**。

第一轮 D9 的意图是"换显示模式后公式不至于全错"，属于**安全机制**，
却依赖一个诊断开关。T1–T7 的脚本都带 metrics，所以测试里看不出问题，
真实用户（不带 `--df-metrics`）永远拿不到。

**修法**：搬到主循环的 30 s 定时（或 `WM_DISPLAYCHANGE` 处理里），
与 metrics 解耦；重读时同时做三件事：改 `g_refresh_hz`、清 `probe_free_ms`
（旧 probe 是按旧 R 测的）、`g_df_next_tick = 0`（强制重锚，见 A6）。

**现场判据**：`--df-metrics` 关掉后改显示模式，看有没有 `display mode changed`。

---

## A12 `unmeasurable` 只打一次，OSD 没显示 ◐ 部分落地（v3.8：事件已修；OSD 未加）

**代码**（`160_main.inc:1879-1888`）：

```cpp
if (g_df_state == 0 && g_df_s0_ms != 0 && now_ms - g_df_s0_ms > 5000) {
    static bool told_unmeas = false;
    if (!told_unmeas) { told_unmeas = true; ... dm_event("unmeasurable", ...); }
}
```

`told_unmeas` 是函数级 static，**永远不复位**。第二次进入不可测没有任何事件
（`dm_event` 也不打），OSD 里也没有这条（D10 写的是"让 OSD 显示"，只做了事件）。
一轮 10 分钟的跑里，如果中途掉进 S0 两次，第二次完全静默。

**修法**：状态机切换到非 0 时复位 `told_unmeas`；OSD 加一个 `--df-osd-state`
（S0 时闪 `MEASURING…`）—— `070_osd.inc` 已有绘制路径，成本很低。

---

## A13 默认配置下闭式决策实际冻结 k（文档级） ✅ 已落地（v3.8）

`g_df_probe` 默认 **false**（`040_cadence.inc:1595`）。于是：

```text
probe 关 → probe_fresh 恒 false → S2 永不进入
f_cap：probe 无；中位数分支要求 !we_are_the_limiter(cur)
      credit 生效时 waitShare 高 → we_are_the_limiter 真 → f_cap = 0
f_cap = 0 → 决策体整段跳过 → k 永远不动
```

"不可测就保持 k"是**设计上正确的**（第一轮就是这么定的），但后果是：
**"闭式决策"是一个需要 `--df-probe` 才存在的功能**。用户不开它，看到的行为是
"控制器不工作"，日志里只有 `df state: f_cap=0.00 (none) k=3 …`。

**修法**（不是改代码，是改口径）：在 `README_DF_TEST` / `HANDOFF` 与
`--help` 里明确写"`--df-presenter` 需要配 `--df-probe`，否则 k 冻结"，
并让 `df state:` 在 `f_cap=0` 且 S1 时打一句 `(no measurement - k held; add --df-probe)`。

---

## A14 裁决把"回滚"又立成假设（第六轮实测，已修）

**证据**（T6，`df_34`，25 限帧，S3）：

```text
 t=  4.0  S3 capped-outside   k_switch 3->4     ← 正确：25×4 = 100 Hz，填满不了也诚实
 t=  7.4  k_revert did_not_earn (target 30)     ← 判"游戏喂不到 30" → 回滚到 3
 t=  7.4            k_switch 4->3
 t= 10.4  k_revert did_not_earn (target 40)     ← 回滚本身被当成新假设 → 又判"喂不到 40"
 t= 10.4            k_switch 3->4
 t= 13.4 / 16.4 / 19.4 / 22.4 / 25.4 …          每 3 s 一次，共 8 次
```

T4（`--df-force-1x`，锁 90 Hz）同源：`3 →(fg off) 2 →(fg on) 3 → …` 每 4 s 一轮，
`SetEnabled(0/1)` 被反复调用 —— 这正是 D10 当初要避免的"每次切 FG 都重置历史"。

**机理**：`s_pending` 在**任何** `k != cur` 时登记，包括回滚；而 S3 的目标 `R/k` 按定义
就高于游戏能给的速率，所以"喂不到"必然成立。回滚 → 再接一次必然失败的假设 → 回滚…… 

**修法（v3.2）**：

1. 回滚不登记、不裁决（`k_is_revert`）；
2. `g_df_state == 3`（S3）不裁决；
3. `--df-force-1x` 不裁决；
4. 三处都打一行 `df judge: k=a -> b not adjudicated (reason)`，离线可查。

**验收（重跑 T6/T4）**：`k_revert` 归零；T6 的 k 稳定在 4；T4 的 `K_fg_off=1` 全程为 1。

## A15 `gpu_p95` 在"速率未知"时冒充 `f_cap`（第六轮实测，已修）

**证据**：五个组启动后第一句都是

```text
df solve: f_cap=138.98 fps (gpu_p95) -> k=1 (was 3)   ← T4
df solve: f_cap=131.77 fps (gpu_p95) -> k=2 (was 3)   ← T5
df solve: f_cap=147.04 fps (gpu_p95) -> k=2 (was 3)   ← T7
```

**机理**：`f_cap` 的三条来源里，启动时 probe 还没有（`probe_f_free=0`），中位数又被
`we_are_the_limiter`（S2）否掉，于是代码里 `if (f_cap <= 0.0 || gpu_cap < f_cap)` 的
前半句让 `gpu_p95` **兜底**。但 `gpu_p95 = 1000/c_in_p95` 是"渲染卡每秒能收多少**输入**
帧"（实测 6.8–7.6 ms/帧 → 132–147 fps），与"游戏能产多少帧"是两个量。于是 k 被算成
1/2（低于正确值），面板欠供 100 fps，3.4 s 后靠裁决回滚才纠正。

**修法（v3.2）**：`gpu_p95` 只能**夹**已有的 `f_cap`（`if (f_cap > 0.0 && gpu_cap < f_cap)`）。
速率未知时的正确动作是**保持 k**（第一轮 D3/§2 的原话），而不是拿渲染卡容量顶替。

**验收（重跑 T1/T5/T7）**：启动后前 30 s 应出现 `df state: f_cap=0.00 (none) k=3 …`
并且**没有** `k_switch`；第一次 probe 落地后才第一次 `df solve`。

## A16 `cur` 不反映"FG 已关"（R1 实测，已修）

**证据**（R1，`--df-force-1x`，60 s）：

```text
 t= 4.4  k_switch 3->1      ← 真的进入 1x
 t= 7.4  k_switch 2->1      ← 假的：from=2
 t=10.4  k_switch 2->1
 … 每 3 s 一次，60 s 里 20 次
windows: k={3:4, 2:68}  K_fg_off={0:4, 1:68}   ← FG 明明已经是关的
```

**机理**：`cur` 取自 `g_fg_interp_actual + 1`，而 FG 关掉之后 XeFG 的
`g_fg_interp_actual` 仍停在最后一档（1）→ `cur` 恒为 2，决策恒为 k=1 → 每一拍都
"发现"k 变了 → 记一次 `k_switch`、`++g_df_k_switches`、刷新 dwell。
副作用：`K_k_switches` 虚高 20 倍、事件流被污染（离线看 k 轨迹会以为在震荡）、
dwell 被永久刷新（控制器在 1x 里从不重解）。

**修法（v3.3）**：

```cpp
UINT cur = (g_df_no_interp || g_df_fg_off) ? 1u
         : ((g_fg_interp_actual >= 1) ? (g_fg_interp_actual + 1) : 2u);
```

顺带把首帧那一次 `k_switch 3->3`（`last_k == 0` 的应用路径）也算成"不算换档"——
它让每组都白得一个 `K_k_switches=1`。

**验收**：重跑 R1，`K_k_switches` 应为 **1**（只有 3→1 那一次），事件流里不再有 `2->1`。

## 已经确认**不是**缺陷（避免下一轮重复怀疑）
| 项 | 为什么不是 |
|---|---|
| 深度门与 probe 冲突 | `set_bp(false)` 清的是 `df_flags` 的 backpressure 位，producer 在 `:5072-5073` 提前返回，**门也一起被放开** —— probe 仍然测到自由速率 |
| `s_pending` 被连续换档覆盖 | 不会：dwell 3 s > 裁决 1.5 s，裁决总在下次换档前跑完（代价是 A2） |
| `burst_max = 1` 与令牌桶互相抵消 | 已合成（D6 落地），现在深度门是硬边界、桶是速率上限，取更严 |
| PRNG/beat 分支绕过裁决 | 不会：`k_switch` 登记发生在最终 `k` 上（`:2150-2157`），beat 只改 `k_new` |
| `df_wait_until_ms` 在旧系统上失败 | `CreateWaitableTimerExW` 返回 NULL → 走 `Sleep` 分支，无崩溃风险 |
| 1x 被夹回 2 | 已修（`:2077`），T4 是验收点 |

## 不能借的部分（沿用第一轮结论，新增两条）

| 想法 | 为什么不行 |
|---|---|
| 让 OptiScaler 的状态机接管 k | 它的每条规则都建立在"每帧能改 count"上；我们 k 一变就要重设 credit 速率与 `frameRenderTime`，代价高一个量级 |
| 照抄它的 `Sample.waitMs` 语义 | 它的 waitMs 是"游戏在 present 里等掉的时间"，我们是"令牌桶剩多少"；要有等价语义必须先做 A3.2 |
| 用 FSR3 的逐输出 deadline | 一次 Present 出 k 张，批内间距在 XeFG 内部（除非自己插值） |
| **（新）用 presented 直接当唯一输入** | 我们是跨进程限速，presented 的上限被我们自己钉住；必须保留 probe/状态机做"自由速率"观测，否则就是第一轮 D2 |

## 建议的修复顺序（按"一条改动能消掉几条缺陷"排）

```text
1. ✅ A3.2 深度门计入 waitShare          （3 行，先修数据可信度：T2/T3 全靠它）
2. ✅ A3.1 单一 limiter 判据 = 状态机     （删 20 行，S2 去掉 have_probe）
3. A2   裁决独立成观测器 + 非对称 dwell （和 A1 一起做，否则白改）
4. A1   判据换 presented 带（0.93/0.07）
5. A4+A5 回滚即时生效 + 每步失败记忆 + intent 清空
6. A6   tick 锚到 last_present
7. A8   probe 有效性三条件
8. ✅ A7   k 死区（上调 `k·f < 0.97R`，下调 `(k-1)·f ≥ 0.98R`）；`tests/df_band` 27 项
9. A9   presented 收益比（30%），G1 只上报
10. A10/A11/A12/A13  一行级收尾
```

前四条是**互相依赖的一组**（A3 决定"我们在限流吗"，A2 决定"什么时候看"，A1 决定
"看什么"）；分开做会得到"判据正确但时机错"或"时机对但判据错"的半成品。

## 与第六轮的关系（不改变 T1–T7 的计划）

这份审计**不要求**先改代码再跑第六轮 —— 恰恰相反，A3.2 与 A2 的现场判据就在
T2/T7 的数据里：

| 第六轮 | 同时验证的审计项 |
|---|---|
| T2（深度 2） | **A3.2 验收**：`C1_wait_us_avg` 与 `K_bp_wait_us` 应一致（<20%）；**A3.1 验收**：`df mode:` 应出现 `S2 capped-us`，`df state:` 的 `wait=` 明显 >0。两者任一不成立 = 部署没更新 |
| T5（60→45） | A7：`K_k_switches`；A5：限帧改变后 `df solve` 的延迟 |
| T7（60→30→60） | A1/A2：`k_switch` → `df judge` 的时间差；A5：第二段台阶是否被第一段失败记忆拖住 |
| T1（基线） | A8：probe 行的 pubs/窗口长度；A9：`G1_ours_gpu_ms` 量级 |

> T2/T3 同时是 v3.1 的回归组：改动只在"我们是否在限流"的判据上，所以 **k 的轨迹
> 与 T1 的差值应当和上一版一致**（如果 T2 的 k 变了，说明 waitShare 修好之后
> 决策也跟着变了——那要单独解释，不能当成"深度 2 的效果"）。

数据回来先看这四组交叉，再决定第 1–4 条按什么顺序落地。
