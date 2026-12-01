# 最终形态（0.1.43）—— 为什么长这样

> 这份文档只回答一个问题：**为什么最后是这几条规则**。每一条都对应一次真机翻车。
> 规则清单在 §2；因果链在 §3；还没做的在 §4。

## 1. 一句话

固定刷新面板上，"均匀 120 Hz" 是硬约束；在这个约束下**选最小的 k**（最大基础帧率），
而 k 的选择只由三个**互不重叠**的量决定：

```text
gpu_cap（PDH 3D 忙时，外部真值）  -> 卡能不能   （本机 130-155 fps，从来不是瓶颈）
ceiling  / own（探针自由速率）      -> 游戏愿不愿 （本机 60，贴着它就抖）
content = k x 输入（自己的计数）    -> 交付好不好 （唯一用于改 k 的精确量）
```

呈现节拍由**我们自己的时钟**（`df_pace_period`）决定，XeFG 只负责产帧。

## 2. 当前生效的规则（0.1.43）

| 层 | 规则 | 代码 |
|---|---|---|
| 反压 | `credit = 1.02 x C/k`（**高于**目标，让游戏自己的限帧器赢得竞速） | `g_df_headroom=1.02` |
| 深度门 | `k <= 2` 时关闭（领先量由 token burst=1 兜住） | 160 `kernel_depth_eff` |
| 帧预算 | `frameRenderTime = k x vblank`（**无条件**，绝不从测量里算） | 140 `rt_abs` |
| 呈现周期 | fixed：`k*vblank`；idle（>200 ms 无输入）：×2；VRR：`1000/(k*输入)` 夹窗口 | 040 `df_pace_period` |
| 升 k | `content < 0.90 x C_eff` 连续 **2 拍** | `df_aimd_pick` |
| 降 k | **只用精确量**：`content >= 0.97 x 面板` 连续 **15 s** -> 试 `k-1`；1 s 后 `content < 0.90 C_eff` -> 封 **300 s**（GPU 派生量已退出判据） | 160 |
| ~~降 k（旧）~~ | `content >= 0.97 x 面板` **且** `cap_gpu >= 0.97 x 面板/(k-1)`（cap_gpu = 1000/(总 GPU 忙时 − 我们)，PDH 真值；无真值时改为**允许降档 + 1 s 验证封档**＝试错） | 同上 |
| 换档 | 3 s dwell；降档后 1 s 内 content 仍 <0.90 -> 封该档 60 s | 160 |
| 锁保护 | 本拍漏了 vblank（late > 1.5 vb）-> 不降档 | 160 |
| own | **只作诊断**（`own_diag_hz` 进日志），不参与任何判断 —— 它是删失量（150 fps / 89 fps 两次翻车） | 160 |
| GPU 真值 | 生产者每帧在**游戏的 D3D12 队列**上落 timestamp（EndQuery+Resolve）→ `gpu_frame_span_us` → `K_gpu_frame_ms` / `K_gpu_frame_hz`（相邻完成之差＝GPU 侧帧周期，无窗口平均；探针窗口里就是无删失能力） | producer.cpp / 140 |
| 自检 | `K_vb_miss` / `K_vb_late_us` / `K_pace_period_ms` / `K_pace_idle` / `K_gpu_cap_hz` | 140 |

## 3. 因果链（每条规则是踩着哪次翻车上来的）

| 轮次 | 现象 | 当时的错误结论 | 真正的根因 | 留下的规则 |
|---|---|---|---|---|
| R14 | hold3 15.7%、45 次/180 s | "概率 q 的阶梯有问题" | L2 在 `f_cap << R` 时仍关 FG（k=1 被夹回 2） | L2 要求 `f_cap >= 0.98R` |
| R16/R20 | 限帧 50 后 k 仍回 2 | "探针过期就好" | 没有"可达速率"概念 | `f_avail` 钳制（后被 ceiling 取代） |
| R22–R25 | 60 限帧下 k=2 站不住 | "门槛差 0.2 Hz" | 探针端点法低估 1.7%（释放延迟 1 vblank） | 中位间隔探针 |
| R26 | 30x2 跑 37 s 无人发现 | "out_hz 就是输出" | **out_hz 是 presents，不是内容**（重复帧也计入） | `content = k x 输入` |
| R27 | 24/35 fps 被当成能力 | "游戏变重了" | `I_game` 里 72% 是**我们的等待** | 引入 `own = f/(1-waitShare)` |
| R28 | “24 fps” 段 pacer 越修越慢 | "扣掉等待就好" | `rt` 从被塑形的间隔算 → **闭环不动点** | `rt = k x vblank`（绝对） |
| R29/R31 | k=2 掉到 30 且 57 s 不回来 | "半速病态，封印它" | 深度门在 pending=2 时扣住 Present | `kd=0 @ k<=2` |
| R30 | 12 次换档/118 s | "AIMD 用 content 选 k" | 目标 60 = 游戏限帧 60，零余量；抖动被当成"内容不够" | content 迟滞 0.90 / 0.97 |
| R32–R34 | 60x2 时好时坏 | "余量给 3%" | `P > k*vblank`（17.2 > 16.67）**必然错过** | `headroom >= 1.00` |
| R35–R39 | 2↔3 每 10–20 s 翻 | "门槛再调一点" | `need` 拿 `own=58.9` 跨 `59.35` 的门槛，只差 0.45 fps | 用 content 迟滞，不用 need |
| R41 | 60x2 稳定、菜单 30 Hz | —— | —— | 自有呈现时钟（fixed/vrr/idle） |

## 4. 还没做（按优先级）

1. **VRR 的 credit 目标**：现在 VRR 只是呈现侧解耦，credit 仍按 120 发；应改成
   `min(面板上限, k x 目标)`，否则 VRR 只是"刷新率跟随"，反压还是固定网格。
2. **idle 的 1x 直通**：菜单现在是"周期 ×2 + 全 repeat"（实测 30 Hz、rep=40）。
   更好的做法是真正的 1x（`SetEnabled(0)`，游戏自己的帧直出），代价是恢复时一帧。
3. **1x ↔ 插帧的无缝切换**：需要重设 XeFG 上下文；与 2 是同一件事。
4. **探针周期**：ceiling 很少变，8 s 一次的 350 ms 扰动可以降到 20–30 s。

## 5. 验收基线（0.1.41/0.1.43 实测）

```text
172 窗：k=2 占 168（97.7%）、k=3 只有启动 4 个
df aimd: 只有 1 行（启动 3->2）
content 118-120；period p50 = 16.67 ms；idle 2 窗（菜单）period 33.33
content < 0.97R：3 窗（启动 1.8 s、切档 4.5 s、32.5 s 的 96.3% 单点）
```

## 6. R53（0.1.56）：控制模块指标审计的落地

审计结论见对话记录。这一轮**只改测量口径**，不改任何决策规则的结构；
每一条都在源码里留了 `v0.1.56（R53）` 标记。

### 6.1 用整数计数取代 EMA 估计（A1/A4/A8/E3）

| 量 | 旧 | 新 |
|---|---|---|
| `rep` | `g_df_rep_frac` 0.98 EMA（±7%，且时间常数是"拍"不是秒） | `dr/(dn+dr)`，presenter 每拍整数 +1 |
| `content_eff` | `k·f_est·(1−EMA)`（三个窗口相乘） | `dn × k_meas × 1000/dt`（实测 distinct） |
| `k_meas` | `cur = XeFG interp+1` | `Δpresents/(dn+dr)`（实测每批张数） |
| `out_hz` / judge | Present 次数 | `df_distinct()`：× (1 − rep_exact) |
| `G2_ms_per_out` | `cons_busy / out_hz(presents)` | 分母已是 distinct |

**顺带修掉 0.1.53 的二次扣减**：`content = k·f_est` 里的 `f_est` 已是**新输入**速率，
每个新输入必然产出 k 张不同画面，所以 `distinct ≡ k·f_est`。再乘 `(1−rep)` 把重复扣了两
遍（真机 81 的 74.7 s：60 被读成 56.1）。新口径在 rep>0 时会比 0.1.55 高 6-16%，
这是**修正**，不是放松。

新字段：`K_rep_exact_pct`、`K_distinct_hz`、`K_k_meas`、`K_k_credit`、
`K_gpu_ours_per_out_ms`、`K_tick_gap_ms`。

### 6.2 删失/归因（A3/A5/A6/B3/B4）

- `wait_share` 的分母从 WGC arrival（**整 vblank 量化**，±7%）换成 `f_est`（±0.34%）。
  `--input-ms` 覆盖时仍尊重覆盖值。
- 删除死代码 `only_ms`/`cap_gpu`（`(void)cap_gpu;`）：它等于"游戏 3D + XeFG 插值"，
  不是能力。140 里改名为 `K_ours_plus_interp_ms`（旧键保留兼容）。
- `gpu_saturated` 不再用整进程 `game_busy ≥ 93%`（含我们的拷贝 → 自锁），
  改成"别人的每输出成本 > 0.95 vblank"。
- 成本归因（`cost_ok`/`capped_attr_ok`/A11）改用真 GPU 时间 `g_gpu_ours_ms/k`，
  不再用含 Present 阻塞等待的 CPU 口径。

### 6.3 口径一致（A7/F2）

`g_rs_c_in_p95_ms` 从 **max(单实例)** 改成 **sum(3D+HP3D)**，与运行时 `K_game_gpu_ms`
一致（max 口径曾给出 1.99× 的容量高估）。没有证据时**清零**，不再沿用上一窗的旧值。
`R1_*` 仍是 max，仅作"单实例占用"诊断。新增 `R6_c_in_sum_p95_ms`。

### 6.4 新指标（E1/E2/E4/E7/E8）

| 字段 | 含义 |
|---|---|
| `K_f_cap_opp_hz` / `K_f_cap_opp_n` | **机会式能力采样**：`waitShare<5%` 且无积压时 f_est 的 8 样本中位（零扰动，比探针新鲜） |
| `K_probe_bind` | 探针窗内 `K_gpu_frame_ms` vs `1000/f_free`：1 = GPU 绑定、2 = CPU 绑定 |
| `K_gpu_3d_over_pct` | `sum(3D+HP3D) > 100%` 的采样占比（超饱和） |
| `K_tick_gap_ms` | 实际拍间隔（所有"每拍"阈值隐含 1000 ms） |
| `K_probe_age_s` | 探针样本年龄（以前只有隐式 TTL） |

**先只上报，不进决策**，等一轮真机数据确认后再切。

### 6.5 效率（D2/D3/C5/C6）

- PDH：消费卡复用 `rs_pdh_sample` 已格式化的数组（省一次 574 实例格式化）；
  显存挪到 1 s 慢路径。
- `game_median_ms()` 的 16 元素排序只在回退路径做（默认路径以前白算）。
- 生产者 `K_gpu_frame_ms` 报最近 8 个间隔的**中位**；下限从 3 ms 放宽到 1 ms
  （轻场景 >333 fps 的样本不再被丢弃）。

### 6.6 评估后**明确不做**的两项

| 项 | 原因 |
|---|---|
| PDH 直绑实例名（原 D1） | 省的是 0.1% CPU；分辨率提升对 1 s 控制窗无意义；却引入实例名漂移风险。改为上面"复用一次格式化"（等效省 50%） |
| 生产者写 `bp_wait_frac`（原 E5） | A3 之后 `wait_share = wait_us × f_est` 的残余误差 < 1%；改共享结构要动协议版本 + 前后端同时重部署，收益不匹配风险 |

### 6.7 验证

```text
df_cap 160 + compile 73 · df_scripts 1060 · df_band 35 · df_steps 16
df_ladder 18 · df_judge 22 · df_sandbox 19 · df_switch 11
df_rate 10 · df_wave 21          合计 1445 checks, 0 failures
```

新增断言：`df_judge` 的 distinct 修正（2 条）、`df_cap` 的 GPU 成本口径（1 条）；
`df_cap` 的"单帧成本门"断言改成新标识符 `df_cost_per_out`。

## 7. R54（0.1.57）：真机 81 的第一轮数据把三件事证伪

数据：`81_heavy_static_20261130_201932`（0.1.56，117 窗，双卡：渲染 RTX 3080 Ti /
消费 RX 6750 GRE）。**k 全程为 3，`K_k_switches = 0`，`df aimd` 无任何动作。**

### 7.1 `g_frames` 数的是 **Present 调用**，不是帧

`K_k_meas`（Δpresents/Δ拍）**恒为 1.00**。一次 Present 已经在 XeFG 内部出完 k 张，
所以 `dn×k_meas` = **输入**速率：

```text
I_game=25.5ms  k·f=117.5   K_distinct_hz=39-40   ← 掉了 3 倍
→ content 恒 40 < 0.97·122.4 → short_ticks 一路涨到 47，full 恒 0
```

正确关系：**distinct = k·f_est**（`f_est` 只统计新输入，每个新输入必出 k 张不同画面）。
0.1.53 的 `×(1−rep)` 是对它的**二次扣减**，一并去掉。`rep` 改为**只上报**，并只用于
judge 里 presents→distinct 的修正（那边 presents 确实包含重复）。

### 7.2 "机会式能力采样"（E1）在这套系统里**不可能成立**

117 窗里 `K_f_cap_opp_n` 恒 0。原因：credit 一旦在节流，`pending` 就稳定在目标深度
（实测 2-4），`K_bp_wait_us` 恒 12-31 ms（I_game 25 ms，share 0.4-0.6）。
**不存在"我们没在限流"的时刻 → 不存在零扰动的无删失样本。**
这条同时解释了 `df_free_rate_frame_hz = 1/(Δt−wait)` 为什么给出 91 fps 而探针实测 45：
`wait` 不是可加的空闲时间，扣掉它就是纯高估。E1 已删除。

### 7.3 `probe_bind` 的旧判据是假信号

`gpu_frame_span / (1000/f_free)` 在"GPU 空闲等 CPU"与"GPU 满载"两种情况下**都 ≈ 1**
（实测恒为 1）。改判据：**探针窗内的 GPU 占用**（≥90% GPU 绑定 / <70% CPU 绑定）。

### 7.4 重新诊断：23 fps 不是 k=4 造成的

```text
t≈93s 起： I_game 42-43 ms（23 fps）· K_game_gpu_pct 48-55% · R13(3D+HP3D) 0.49-0.60
           gpu_frame_ms 46-48 · rep 40-42% · K_bp_wait 30 ms
```

**渲染卡只有 50% 忙 → 游戏是 CPU/引擎受限**，与 k 无关（这轮 k 一直是 3）。
输出 = k·f = 3×23 = **69 fps**，而消费卡（AMD）恒 74-77% 忙 → k=4 需要 +33% 插值 →
≈100%，`consumer_busy` 正确地挡住了升档。
**这一段的正确结论是：这套硬件在这个场景的上限 ≈69 fps，不在控制器。**
0.1.54 时期"k=4 把输入压到 23"的归因因此不成立。

### 7.5 仍然成立的部分

- `K_rep_exact_pct` 与 `K_rep_frac`（EMA）逐窗吻合（0/2.5/5/15/20/40/42.5），
  整数计数可用。
- `R6_c_in_p95_ms`（sum 口径）21-24 ms ≈ `K_game_gpu_ms`（18-24）：两路终于同一个量。
- `K_tick_gap_ms`：1000 正常；359 是**探针后那一拍**（`next_ms = now_ms + 350`），非异常。
- `K_probe_free_hz` 38-45，与 `R14_probe_Lmax_p50 = 0.93-0.96` 一致：自由跑时卡是满的。

## 8. R55（0.1.58）：非 VRR 面板的分数平均 —— `--df-beat`

### 8.1 不平滑的真正来源（0.1.57 实测定位）

一次 `Present` 出 k 张，所以每批必须占**整数**个 vblank。k=3、120 Hz、输入 39.2 fps：

```text
批 = 3 vblank = 25.0 ms，输入 = 25.5 ms  ->  每 50 批缺 0.5 ms，攒够 25 ms 就空一拍
空一拍 = run_frame(nullptr) 用同一输入重跑插值 = k 张**完全相同**的帧
       -> 屏幕静止 25 ms，然后从相位 1.0 继续
实测：K_pace_represents 1-8/s，一次就是 k 张 -> 每秒 3-24 张重复帧
```

冻结时长 = k × vblank：x3 是 25 ms、x4 是 33 ms、x2 是 17 ms。冻结占比在每档的
低端都能到 12-17%（x2@50、x3@35、x4@25 都是）。

### 8.2 机制

让**每批张数**跟着输入的 vblank 数走（Bresenham，`df_beat_pick` 在 040，纯函数）：

```
平均张数 = T_in / vblank = 3.06  ->  3,3,3,3,4,3,3,3,3,4,...（4 之间间隔 16-17 批）
Σ张数 × vblank == Σ输入间隔  ->  平均输出 = 面板刷新率，且零重复帧
```

- tick 周期 = 本批张数 × vblank（不是 k × vblank）；
- 控制器的 k 变成**下限**（`g_df_beat_kmin`），AIMD 的 content 用 kmin 算
  （否则 `k×f_est` 会跟着 3/4 交替抖 ±33%）；
- `--df-beat` 开启时不再让 c-target 抢 `SetNumInterpolatedFrames`；
- 与 `--interp-cadence` / `--interp-auto` / `--dyn-mfg` 互斥（它们也在改张数）。

代价：4 张的批相位是 1/4 间距（其余 1/3）—— **1/12 的速度抖动**，
对比整批冻结 25 ms。

### 8.3 三个场景的可行性（受 XeFG 最多 4x 限制）

| 场景 | 需要的 n = T_in/vblank | 可行 | 说明 |
|---|---|---|---|
| x2 @ 50–60 | 2.00–2.40 | ✅ n∈{2,3} | 最容易，60 fps 时恒 n=2 |
| x3 @ 35–40 | 3.00–3.43 | ✅ n∈{3,4} | 本轮场景；4 每 16-17 批来一次 |
| x4 @ 25–30 | 4.00–4.80 | ⚠️ 只在 ≥27.6 fps（n≤4） | 25 fps 需要 5x，库不支持 -> **物理天花板 100 fps**；要 120 只能重复帧或 VRR |

### 8.4 判决数：`K_interp_switch_us_max`

厂商文档说 `SetNumInterpolatedFrames` "may be expensive"（换模型 + 可能编译 shader）。
`fg_set_interp` 早就量了**调用本身**的耗时（启动时 2 µs）。真正的问题是**逐批换**贵不贵：
- < 1 ms -> beat 可用（每 0.4 s 换一次）；
- > 5 ms -> beat 不可用，非 VRR 只剩"接受 k 帧冻结"或"降输入换整数档"。

这个数由 `df_86_beat_fixed.bat` 直接给出。

### 8.5 新增指标

| 字段 | 含义 |
|---|---|
| `K_beat` / `K_beat_n` / `K_beat_kmin` / `K_beat_acc` | beat 状态（acc = Bresenham 余额） |
| `K_beat_switches` | 累计切换次数（120 s 内约 7 次） |
| `K_interp_switch_us_max` | 逐批切换的最坏耗时 <- **判决数** |
| `K_hold_batches` / `K_hold_frames` / `K_frozen_ms` | 空拍次数 / 重复帧数 / 冻结毫秒 <- **平滑度排名** |

### 8.6 验证

```text
df_beat 32（含把 040 里的 df_beat_pick 原文抽出来编译，与 Python 复述逐例对照）
df_cap 161 + compile 73 · df_scripts 1068 · df_band 35 · df_steps 16
df_ladder 18 · df_judge 22 · df_sandbox 19 · df_switch 11 · df_rate 10 · df_wave 21
```

钉住的性质：均值收敛（3.061 vblank/批 ×100 批 = 306 张）、只有 floor/ceil 两个值、
4 张的间隔均匀（16-17）、夹紧不欠账（4x 上限时不会攒出 5）、余额永在 [0,1)、
非法输入（t_in=0/负/1500、vblank=0）一律退回 kmin。

## 9. R56（0.1.59）：df_86 真机结果 —— 30x4 场景其实已经是完美的

数据：`86_beat_fixed_20261130_211022`（0.1.58，37 窗）。双卡 RTX 3080 Ti / RX 6750 GRE。

### 9.1 输出是满的（用**计数**证明，不是推导值）

| 字段 | 值 | 性质 |
|---|---|---|
| `K_hold_frames` / `K_frozen_ms` | **0 / 0**（37 窗） | 计数：没有一个批次被复用 |
| `K_rep_exact_pct` | 0.0（1 窗 1.1） | 计数 |
| `K_vb_miss` | 2（累计 38 s） | 计数 |
| `K_pending` | 2–5 | 队列在吸收输入抖动 |
| `K_distinct_hz` | 120（派生值，k×f） | 仅供参考 |

**"30x4 偶尔 28x4" 是输入侧**：`I_game` 33.3 ms（30 fps）在 k=3 和 k=4 下**完全相同**
—— 游戏自己是 30 fps 的上限，不是 credit 在限它。probe 的 43 fps 是 350 ms **突发**能力，
持续只有 30。4×30 = 120，所以这一档本来就是满的；28 fps 的瞬时下跌被 ready 队列
（pending 2–5）吸收，`K_hold_frames` 全程 0 -> 输出没有掉过。

### 9.2 抓到两个 bug（0.1.59 已修）

1. **kmin 棘轮**：kmin 取的是 `g_fg_interp_actual`（beat 自己会改写它），于是
   `n = clamp(T_in/vblank, kmin, kmax)` 里 kmin 永远等于上一次的 n -> **只会升不会降**。
   证据：第 8 窗 `I_game=27.8 ms`（36 fps，T/vblank = 3.33）时 `K_beat_n` 仍然是 4。
   修：kmin 取**控制器决定的** `g_ctl->df_k`。
2. **`df_k` 与 n 脱钩**：控制器 8 次 `k=4 -> 3` 只改了 `df_k`（credit 目标 40），
   批次仍是 4 张（beat 跳过了 c-target 的 `fg_set_interp`），于是 content 读 120、
   trial 永远不失败、每 4 s 再试一次。修了 (1) 之后 `cur = kmin = df_k`，
   k=3 时 content 会读 3×30=90 -> trial 1 s 后失败 -> 封 300 s。

### 9.3 切换代价：16.4 ms 是**每档一次**，不是每次

```
SetNumInterpolatedFrames(2) after SetEnabled: SUCCESS took      5 us
SetNumInterpolatedFrames(3) df beat       took 16368 us
```

厂商说的"可能换模型 / 编译 shader"符合"第一次切到某个张数"。所以 0.1.59 加了
**一次性预热**：开 beat 时把 1..max 每个档都切一遍（并记录每档的一次性代价），
之后 `K_interp_switch_us_max` 才是**稳态**代价。这个数决定 beat 能不能逐批用：
- 稳态 < 200 us -> 每批切换无感，x3@35-40 的分数平均成立；
- 稳态仍 > 5 ms -> 只能让 n 保持整数（`k = round(R/f)`），退回"pin 到 30 fps"。

### 9.4 结构上限（不可绕过）

4x 是库上限（3 个插值帧）。输入 28 fps 时 4x = **112**，要 120 需要 5x。
所以在 x4 档，低于 30 fps 的输入只能靠队列吸收瞬时值；持续低于 30 就是 112。

## 10. R57（0.1.59b）：beat 与 k 必须**单向隔离**

### 10.1 为什么隔离是必须的

两者抢**同一个执行器** `SetNumInterpolatedFrames`：

| 控制器 | 目标 | 应该用的信号 | 执行器 |
|---|---|---|---|
| k | 输入速率（渲染卡跑满、不掐游戏） | `f_cap`（探针，无删失，与 k/beat 都无关） | **credit 目标 C/k** |
| beat | 把面板补满 | `T_in`（实测输入间隔，与 k 无关） | **每批张数 n** |

只要允许互相看，就会打结。真机 86 上三种打结全出现了：

1. `kmin` 读 `g_fg_interp_actual`（beat 自己的输出）→ 棘轮，n 只升不降；
2. `content` 用 beat 的输出（`n̄ × f_est`）→ k 的误差信号恒等于面板刷新率 → k 失去信息；
3. c-target 写 interp（k 的执行器）同时 beat 也写 → k 的指令被 beat 覆盖，`df_k` 与实际批次脱钩。

### 10.2 现在的结构

```
        f_cap (probe)                     T_in (game clock span)
             |                                     |
             v                                     v
   k = round(C/f_cap)  --(单向: 只作 n 的下限)-->  n = Bresenham(T_in/vblank)
             |                                     |
             v                                     v
      credit target C/k                    SetNumInterpolatedFrames(n-1)
```

- beat 开启时 **AIMD 与 legacy 两条 k 回路都不执行**（`if (g_df_supervisor == 1 && !g_df_beat)` /
  `else if (f_cap > 1.0 && !g_df_beat)`）；k 只由 `round(C/f_cap)` 钉住。
- c-target 在 beat 下**不再写 interp**；interp 完全归 beat。
- `n̄ = Σn/批数` 只作为 `K_beat_n_avg` **上报**，绝不回流到 k。

### 10.3 round 还是 floor（留给下一轮决定）

`k = round(C/f_cap)` 让 `n̄` 尽量接近整数 -> beat 切换最少（在切换代价未知时的安全选择）。
若稳态切换确认便宜（< 200 µs），应改成 `floor(C/f_cap)`：
它让 credit 目标尽量高 -> 输入不被掐到 40 以下 -> 渲染卡吃满（f_cap=43 时 k=2，n̄≈2.8）。

## 11. R58（0.1.60 df_87_kpin 实测）：非 VRR 的最终形态

数据：`87_kpin_20261130_215143`（0.1.60，116 个有效窗，满 2 分钟）。

### 11.1 目标达成

| 指标 | 本轮（k-pin） | df_86（beat→禁用→AIMD） |
|---|---|---|
| `K_k_credit` | **3 × 113 窗，k_switches = 0** | 4 × 24 窗 |
| `I_game_ms` | 22.9–29.9，中位 **25.9 ms = 38.6 fps** | 33.4 ms = 30 fps |
| `K_game_gpu_pct` | 中位 **84.9 %**（68.7–90.5） | 中位 60.3 % |
| `K_hold_frames` | 44/116 窗为 0，中位 3，p90 13，max 18 | 0（但 `K_frozen_ms` 有 267 ms 的单窗） |
| `K_frozen_ms` | 中位 25 ms/s（= 1 次空拍） | — |
| `K_interp_switch_us_max` | **0**（完全不切张数） | 17676 |
| `K_vb_miss` | 1（累计） | 2 |
| `K_pending` | 2（+0/1） | 2–5 |

**渲染卡从 66% 提到 85%**，游戏不再被我们掐到 30 fps，k 全程不漂移。

### 11.2 输出 = min(120, 3·f)，空缺就是物理空缺

```
f >= 40 fps（44 窗）       -> 120，零空拍
f  36-39 fps（~50 窗）     -> 108-120，每秒 3-9 帧重复（= 1-3 次空拍）
f  34-35 fps（~20 窗）     -> ~102-108，每秒 12-18 帧重复
```

空拍与输入间隔**一一对应**（`I_game <= 25.5 ms` 的窗 `K_hold_frames` 恒 0；
`28-30 ms` 的窗 12-18）。这正是"每批 3 帧、输入 3.0-3.6 vblank"的必然结果，
也是非 VRR 的物理上限：**要 120 就需要第 4 帧，而改张数要 17.7 ms。**

### 11.3 顺手修掉的指标回归（0.1.61）

`K_rep_exact_pct` / `K_distinct_hz` 原来在 AIMD 块里计算，k-pin / beat 把 AIMD 短路后
它们恒为 -1 / 0（本轮全部 116 窗都是 -1，分析时看不到重复帧）。已把
`ddn/dr/rep` 与 distinct 的计算搬到**每拍都执行**的位置（`cur` 之后）。
`K_hold_frames` / `K_frozen_ms` 不受影响（它们在 140 的 `pace_rep` 上算）。

## 12. R59（0.1.62）：VRR 路线打通（`--df-pace=vrr`）

### 12.1 之前 `--df-pace=vrr` 从来没被验证过，而且公式是错的

```cpp
df_pace_period(mode==1):  p = 1000/(k * f_in)      // k=3,f=37.5 -> 8.9 ms
```

一个 tick = 一次 `run_frame` = **一整批 k 张**，所以 8.9 ms 的 tick 会 3 倍超供。
改成：

```cpp
p = 1000 / f_in;                                   // 一批 = 一个输入间隔
// VRR 窗口按**单帧**刷新周期定义 -> 夹取时要乘 k
p ∈ [k*vmin, k*vmax]
```

k=3、面板 120 Hz、f=37.5 -> p = 26.7 ms，p/k = 8.9 ms = 112 Hz ✓ 落在窗口内。
`--df-vrr-min=120 --df-vrr-max=48` 才是 120 Hz FreeSync 屏的正确取值
（默认 240/48 是给 240 Hz 屏的）。

### 12.2 Present 同步间隔

非 VRR 一直用 `Present(0, flags)`（不阻塞，我们自己定时）。VRR 要交给扫描输出：

```cpp
static UINT g_df_present_sync() {
    return (g_df_pace_mode == 1 && !g_tearing) ? 1u : 0u;   // ALLOW_TEARING 只能配 0
}
```

三处 Present 全部改走它；启动日志加 `Present sync=%u` 便于离线确认走了哪条路。

### 12.3 硬件要求（跑之前必须确认，否则和 df_87 没区别）

1. 显示器 OSD：FreeSync / Adaptive-Sync = ON；
2. AMD Adrenalin → 显示 → AMD FreeSync = ON（对该显示器）；
3. Windows → 显示 → 显卡 → 可变刷新率 = ON；
4. 显示器当前输入 = **AMD（补帧卡）那一路**，NVIDIA 那一路在 Windows 里禁用；
5. 亲眼确认：显示器 OSD 的刷新率在 48–120 之间**跟着变**。

### 12.4 判据（`df_88_vrr.bat`）

| 字段 | 期望 | df_87（fixed） |
|---|---|---|
| `K_pace_mode` | 1 | 0 |
| `K_pace_period_ms` | ≈25–29 且**浮动** | 恒 25.000 |
| **`K_hold_frames`** | **→ 0** | 中位 3（1 次空拍/s） |
| `K_rep_exact_pct` | → 0 | 2.5% |
| `K_vb_miss` | ≤1 | 1 |
| `K_k_credit` | 3 | 3 |
| `I_game_ms` | 25–28.6（35–40 fps） | 同左 |

## 13. R60（0.1.63）：VRR 第一轮 —— 机制对了，节拍把自己锁死了

### 13.1 真机 88（0.1.62）结果

成功的一半：
```
K_pace_mode=1 · Present sync=1 · K_k_credit=3 (k_switches=0)
K_hold_frames = 0 · K_frozen_ms = 0 · K_rep_exact_pct = 0    <- 31/31 窗
```
**零重复帧、零冻结** —— 之前任何版本都没做到过。VRR 的 Present 路径是对的。

失败的一半：输入**自锁**在 23 fps。
```
I_game 43.8 ms (22.8 fps) · K_pace_period_ms 43.7 (跟着输入) · K_distinct 69 (=3x23)
K_game_gpu_pct 47% · K_pending 3-7  <- 生产方想跑更快，被我们的消费率卡住
```

### 13.2 根因：`p = 1000/f_in` 是正反馈

credit 是"每 **Present** 释放一个"，所以**消费率本身就是 credit 释放率**：

```
输入抖一下 -> f_in 变小 -> 我的 tick 变慢 -> 我消费更慢 -> credit 释放更慢 -> f_in 更慢 ...
```
任何一次抖动都会被锁存。固定刷新模式没有这个问题，因为 tick 被 `k*vblank` 硬钉在 25 ms。

### 13.3 修法：arrival-driven + 不重复上屏

```cpp
slot = (vrr) ? 0.0 : g_df_pace_period_ms;      // 有新批次就立刻 Present
// 没有新批次：vrr 下直接跳过（++g_df_vrr_skips; Sleep(1); continue;），
// 面板自己保持上一帧 —— 不再凑一张重复帧填网格
```

上限由 `Present(1,0)` + 面板刷新率兜住（不会超过 120）。新增指标 `K_vrr_skips`。

### 13.4 下一轮判据（df_88 重跑）

| 字段 | 期望 |
|---|---|
| `K_hold_frames` / `K_rep_exact_pct` | 0 / 0（保持） |
| `K_vrr_skips` | >0（说明确实在"等批次"而不是补帧） |
| `I_game_ms` | 25-28.6（35-40 fps，锁死解除） |
| `K_distinct_hz` | 105-120 |
| `K_pending` | 2-3（不再堆到 7） |

## 14. R62（0.1.64 实测）：VRR 路线**达标**，这是非 VRR 达不到的形态

数据：`88_vrr_20261130_233728`（0.1.64，114 个有效窗，满 2 分钟）。

### 14.1 判据全中

| 字段 | 结果 | 判据 |
|---|---|---|
| `K_hold_frames` / `K_frozen_ms` / `K_rep_exact_pct` | **0 / 0 / 0**（114/114 窗） | 零重复帧、零冻结 |
| `I_game_ms` | 23.7–30.8，中位 **25.45 = 39.3 fps** | 游戏自由跑在 35–40 |
| `K_distinct_hz` | 中位 **117**（= 3 × 39.3） | 105–120 |
| `K_game_gpu_pct` | 中位 **88.2%**（71–92） | 渲染卡跑满 |
| `K_vb_miss` | **0** | VRR 下不统计 |
| `K_pending` | 2（2–4） | 队列浅 |
| `K_k_credit` / `k_switches` | 3 / 0 | k-pin 稳定 |
| `K_pace_period_ms` / `I_game_ms` | **1.002** | 节拍确实等于输入间隔 |
| `K_vrr_skips` | 180–341 /秒（累计口径） | 每个 Present 前空转 ≈7.8 次，CPU 可忽略 |

### 14.2 与固定刷新（df_87）的对比

| | df_87（fixed） | df_88（VRR） |
|---|---|---|
| 输出 | 中位 117，但每秒 1 次 25 ms 冻结；输入跌到 34–35 fps 时掉到 ~102 | **117，零冻结**；输入跌落时平滑跟随 3·f |
| 冻结时间占比 | **2.5%** | **0%** |
| 渲染卡 | 84.9% | 88.2% |
| `K_hold_frames` | 中位 3/秒 | **0** |

结论：**VRR 严格优于固定刷新**（同样的 k=3、同样的输入上限，但没有重复帧、没有冻结、渲染卡还更高）。

### 14.3 为什么固定刷新做不到

固定刷新下每批必须占整数个 vblank，输入 3.0–3.43 vblank/批 只能用"3,3,3,4…"去凑；
改张数要 17.7 ms（在飞帧排干），所以只能凑"整批重复"。VRR 把"面板什么时候刷新"
交给面板自己，于是 k·f 可以连续变化，不需要任何填充。

### 14.4 指标口径修正（0.1.65）

`K_vrr_skips` 原是累计值（17k→34k），改成**本窗增量**（180–341/秒），才能看出
"每个 Present 之前空转了几次"。

## 15. R63（0.1.66）：实测形态成为**默认值**（基线落地）

### 15.1 为什么必须改默认

0.1.64 已经证明 VRR + k-pin 是最终形态（§14），但它要 4 个显式参数：

```bat
--df-k-pin --df-pace=vrr --df-vrr-min=120 --df-vrr-max=48
```

只要漏一个，就退回 fixed / AIMD / 240 Hz 窗口——"部署完就能用"是假的，而且
`--df-vrr-min` 的默认 240 Hz 对 120 Hz 屏是错的。R63 把默认值本身改成基线：

| 开关 | 0.1.65 | 0.1.66 |
|---|---|---|
| pacing | fixed | **vrr** |
| k 策略 | AIMD/legacy | **k-pin = round(C/f_cap)** |
| VRR 下沿 | 240 Hz | **auto = 当前面板刷新率** |
| VRR 上沿 | 48 Hz | 48 Hz |

### 15.2 退出口与兼容

- `--df-pace=fixed`：回到固定刷新，并把 k 交回控制器（= 0.1.65 默认口径）。
  82 个 presenter 脚本已全部显式补上它，旧数据可继续对比。
- `--df-k-pin=0` / `--df-no-k-pin`：VRR 下单独 A/B k 策略。
- 显式 `--df-supervisor=legacy|aimd`（且未写 k-pin）：k-pin 自动关闭，
  df_77/78 等控制器实验语义不变。
- **默认 VRR 只在 `--df-presenter` 下生效**；普通路径仍 `Present(0)`。
  （`g_df_present_sync()` 是共用函数，这一条是必须的。）
- `--df-beat` 与 VRR 互斥：beat 会把 pace 自动按回 fixed。
- `--df-k-max=N`：k 的硬上限（P2）；`--df-k-max=3` 保证低输入时也不退回 30x4。

### 15.3 验收

新增 `df_89_baseline.bat`（不传任何 pacing/k 参数）与 `df_88_vrr.bat`（显式参数）
逐列对比：`K_pace_mode=1`、`K_k_pin=1`、`K_k_max=0`、`K_vrr_min_hz=120`、
`K_vrr_max_hz=48`、`K_vrr_min_ms_effective=8.333`，以及 `K_hold_frames=0`、
`K_rep_exact_pct=0`、`K_credit=3`、`k_switches=0`。任一列不同 = 默认值没落地。

### 15.4 已知风险

非 VRR 屏没有自动检测（DXGI 不暴露 Adaptive-Sync），默认值会退化为"只在输入到达
时翻页"。用 `--df-pace=fixed`（或 UI ini 的 `df_pace_fixed=1`）退回。完整问题清单
与优化顺序见 [`BASELINE_R63_2026-11-30.md`](BASELINE_R63_2026-11-30.md) §6–§7。


## 16. R64（0.1.67）：稳态之后的算法优化——探针调度与 k-pin 迟滞

0.1.66 的 88/89 证明稳态已达标（117 distinct / 0 hold / 0 rep / k=3 / gpu 89%）。
剩余问题不是“画不出来”，而是**周期性扰动与边界鲁棒性**：

- 真机 88/89：`K_probe_free_hz` 中位 39–40（±8%），`K_f_cap_hz` 中位 39.1；
- 但 120 s 仍有 **14 次探针**（4.1% 占空比）→ 每组 **50 条 `Present credit timeout`**；
- 自适应退避要求“连续两次 ≤3%”，低于探针噪声，**实际没有生效**；
- `probe_ttl` 用基准 8 s 而不是实际间隔，退避后 f_cap 会过期；
- k-pin 的 `round(C/f_cap)` 没有迟滞，边界（f_cap≈34.3）会 3↔4 翻档。

0.1.67 的改动：

1. **边界感知的探针退避**：want 离整数边界 <0.20 → 8 s；否则 8→16→20 s。
   稳态探针从 ~14 次降到 ~6 次；重景恢复由 underfill 的输出证据兜底。
2. **TTL 跟实际间隔**（+15 s），退避后 f_cap 不再过期。
3. **k-pin 迟滞（默认关）+ dwell**：`df_k_pin_pick` 默认 band=0（纯 round，不牺牲输出）；
   `--df-k-pin-band=0.15` 是边界 A/B。换档后 3 s 不动。
4. **idle 不探针**（菜单/加载不污染 f_cap）。
5. 新指标：`K_probe_starts` / `K_probe_interval_ms` / `K_k_pin_holds` /
   `K_k_pin_band` / `K_f_cap_age_ms`。

验收：df_89 的 hold/rep/distinct/k/gpu 不变；`K_probe_starts` 合计约 6、
`K_probe_interval_ms` 到 20000、`credit timeout` 约降一半；边界场景下
`K_k_pin_holds>0` 且 `k_switches` 少于纯 round。完整数据与 backlog 见
[`ALGO_REVIEW_R64_2026-12-01.md`](ALGO_REVIEW_R64_2026-12-01.md)。


## 17. R65（0.1.68）：consumer 侧 FG 门控（菜单/加载不再冻帧）

fakerFG 在游戏关闭 DLSS-G（菜单/设置/加载）时会停止发布；consumer 现在把
“producer 停止发布 > idle_ms”当作 FG gate off：

- 不再丢弃重复帧，走已有的未配对 **1X** 路径，把 WGC 真实颜色（含菜单 UI）上屏；
- 跳过 pair-miss 的 hold / re-anchor / 8 帧惩罚；
- gate 恢复时清空 ready、重置 pacing/配对，避免恢复后的旧/新交替；
- 新增 `K_fg_gate` / `K_gate_enters` / `K_gate_frames`。

这条把“菜单卡住”从“产品缺口”变成“gate off 下的 1X 播放”；同一机制也覆盖加载、
暂停、display reset 等所有 producer 停发场景。验证脚本：`df_94_idle_menu.bat`。


## 18. R66（0.1.69）：gate off 的 VRR 地板（OLED 加载黑闪）

现象：CPU 100% 的加载阶段，1X 透传的真实帧率低于面板 VRR 下限（48 Hz）且剧烈波动；
OLED 在低刷新/波动下会出现明显亮度闪烁。

0.1.69：gate off（菜单/加载）时，如果 16.7 ms 内没有新帧，就把上一帧按 **>=60 Hz**
重复上屏，让面板稳定在 60 Hz；用 `df_wait_until_ms` 精确等待，避免 Sleep(8) 把 60 Hz
量化成 40–60。正常 FG 游戏不受影响。

- `--df-vrr-floor=<hz>`（默认 60；0 = 关）；
- 新指标 `K_floor_frames` / `K_vrr_floor_hz`；
- 预期：加载阶段 `K_floor_frames` 明显 >0、面板不再掉到 48 Hz 以下；菜单/正常游戏不变。


## 19. R67（0.1.70）：P2 加载安全模式（CPU>90% -> 1X + 60 Hz）

加载时 CPU 100%、帧率低于 VRR 下限并剧烈波动，OLED 会亮度闪烁。0.1.70 增加：

- `--df-loading-60`：系统 CPU > 90%（EMA）持续 500 ms -> 进入 loading safe；
  CPU < 75% 持续 1 s -> 退出；`--df-loading-cpu=` 可改阈值。
- loading safe 期间：`g_df_1x_mode`，跳过配对/FG tag，WGC 真实颜色按 **固定 60 Hz**
  上屏（slot=16.7 ms；空批用上一帧补），并持续 ACK producer 的 credit，避免退出时
  卡死。
- 正常游戏（重景 <70%）不触发；gate off（菜单）仍走 arrival-driven 1X。
- 新指标：`K_sys_cpu_pct`、`K_loading_safe`、`K_1x_mode`、`K_loading_enters`、
  `K_safe_frames`。

验收：加载阶段 `K_loading_safe=1`、`K_safe_frames>0`、`K_distinct≈60`，加载黑闪应
明显减少；退出加载后 `K_1x_mode=0`、正常 FG 恢复。


## 20. R68（0.1.71）：1X 模式彻底关掉 XeFG（避免 BACKBUFFER/DEPTH 分配失败）

02:55 的现场日志：`xefg error: Failed to allocate memory for a copy of BACKBUFFER/DEPTH`，
Present ~1 s，producer `frame_published` 冻结，`R3_vram_used=10.3 GB / budget=2.3 GB`。
1X 模式此前只是“不打 tag”，XeFG 仍 enabled，Present 时仍尝试分配拷贝。

0.1.71：进入 `g_df_1x_mode` 时 `SetEnabled(0)`，退出时 `SetEnabled(1)`；1X 期间不再让
XeFG 分配 BACKBUFFER/DEPTH 拷贝。

注意：渲染卡 VRAM 10.3/2.3 GB 是游戏 4K RT 的正常高占用；如果原生 21 fps 在
**关掉 consumer** 后依旧，属于游戏/VRAM/设置问题（降低纹理/RT 或重启释放）。


## 21. R69（0.1.72）：1X 链路全门控审计

目标：`g_df_1x_mode`（gate off / loading safe）时，后续链路全部停，而不是只跳过 tag。

| 环节 | 1X 时行为 |
|---|---|
| XeFG 库 | 进入 1X `SetEnabled(0)`；退出 `SetEnabled(1)` 并强制恢复当前 interp |
| `fg_set_interp` | 1X 时直接 return（避免 SetNumInterpolatedFrames 重新初始化/分配） |
| dyn-mfg / quality 的 `SetEnabled` | 1X 时跳过 |
| producer 预取 | `prefetch_publications()` / `prefetch_next_inputs()` 跳过 |
| 跨卡请求 | `consumer_request=0`、`request_mask=0`（producer 不再拷 MV/depth/colour） |
| 配对/重复 | 跳过 `lock_pair_colour`，重复帧不丢 |
| 输入拷贝/upsample/UI unblend | 由 `pair_ok=false` 跳过；`pf_hit` upsample 额外加 `!g_df_1x_mode` |
| tag/present id | `g_mv_gate_off=true`，无 tag；真实颜色 1X 上屏 |
| credit/ACK | 1X 期间每 100 ms ACK 全窗口 + `df_presented_seq=frame_published`，避免 producer 卡死 |
| 节拍 | gate off：slot=0 arrival-driven；loading safe：slot=16.7 ms 固定 60 Hz；空批用上一帧补 |

离线断言已覆盖以上关键点。


## 22. R70（0.1.73）：首个 publication 前直接 1X

03:08 的 0.1.72 日志：加载/启动时 XeFG 在 enabled 状态下先 Present 了一次，
`Failed to allocate memory for a copy of BACKBUFFER/DEPTH`，随后 1 s HITCH；
`XeFG disabled (1X mode)` 虽然执行了，但设备/VRAM 已进入退化状态，Present 仍 ~1 s。

0.1.73：**在收到首个 producer publication 之前，idle=true（直接 1X）**，XeFG 从第一帧起
就是 disabled，不会再尝试分配 BACKBUFFER/DEPTH。有发布后再回到配对。

注意：已发生设备退化时 SetEnabled(0) 不能恢复；必须重启游戏/consumer（必要时重启）释放
VRAM。0.1.73 只能防止从干净状态启动时再次触发。


## 23. R71（0.1.74）：init 先 SetEnabled(0)，首次 publication 后才启用 XeFG

03:13（0.1.73，标准 120 s）仍有 8 条 `xefg error: Failed to allocate ... BACKBUFFER/DEPTH`
发生在 `XeFG disabled (1X mode)` 之前，随后 73 次 1 s HITCH（`pres=1000.3 ms`）。
这次 `R3_vram_used 6.2–8.2 GB / budget 11.3 GB`，不是显存耗尽，而是 **XeFG 在 init
阶段就 SetEnabled(1)**、还没拿到 producer 数据就尝试分配拷贝。

0.1.74：init 改为 `SetEnabled(0)`，`g_df_fg_enabled=false`；`g_df_1x_mode` 初始 true。
收到首个 publication 后 1X 退出，才 `SetEnabled(1)` + 强制恢复 interp。没有发布就一直是
1X，不再让 XeFG 在启动/加载时分配。


## 24. R72（0.1.75）：1X 退出条件 = verified pair（不是首个 publication）

03:19（0.1.74）日志：init `SetEnabled(0)` 成功，但**首个 publication 就退出 1X 并启用 XeFG**；
此时 `pair diag hits=0`、`frame_published=1252` 冻结，XeFG 仍分配失败（8 条错误 + 16 次
1 s HITCH），然后才 gate off。

0.1.75：1X 期间仍然做 marker 配对检测，只有 `lp.verified`（精确配对，且不在 gate off）
才置 `g_df_pair_ready`；`g_df_1x_mode = gate off || loading safe || !pair_ready`。进入 1X
时重置 pair_ready。新指标 `K_pair_ready` / `K_xefg_enabled`。


## 25. R73（0.1.76）：FG 链路显式状态机（OFF / ARMED / RUN / SUSPEND / FAULT）

0.1.68–0.1.75 把“producer 停发 → 1X”做成了**每拍重算的布尔表达式**，它没有边沿：
flush / 重置配对 / `SetEnabled` / 恢复 interp 只能散落在调用点，漏一处就出现
“先启用再发现没有输入”的窗口（03:19 的 8 条 BACKBUFFER/DEPTH 分配失败）；
同时 1X 里仍在做 marker 配对，且 Present 卡 1 s 只写日志。

0.1.76 把它改成**一个显式状态机**（纯函数 `df_fg_fsm`，`tests/df_beat` 离线对照）：

```text
OFF      producer 没有 publication（菜单/启动/游戏关 DLSS-G）或强制 1X
ARMED    有 publication，但还没有连续 N=2 个 verified pair（保持 1X，只配对）
RUN      verified pair 达成，XeFG enabled，正常 FG
SUSPEND  loading safe（CPU 高压）：1X + 固定 60 Hz
FAULT    XeFG 启用 / Present 超时：强制 1X，默认 sticky
```

转移优先级：`FAULT > force_off > SUSPEND(loading) > 无发布(OFF) > RUN/ARMED`。

- 每拍只步进一次；只有 `changed` 的那一拍才 flush ready / 重置配对 / `SetEnabled` /
  恢复 interp / 写状态日志 —— 这就是以前缺的“边沿”。
- **OFF/SUSPEND 完全跳过 marker 配对**（`g_df_pair_work=0`），菜单/加载不再解码 marker；
  1X 通道只剩“捕获 → 真实颜色上屏 → Present → credit/ACK + 地板节拍”。
- **FAULT 是新的显式故障态**：`SetEnabled(1)` 失败或 RUN 中一次 Present ≥ 250 ms
  （`--df-fault-present-ms=`）即进入，`K_pace_60=1`、`K_pair_work=0`，默认不重试；
  `--df-fault-retry[=ms]` 才允许“冷却 + 新 verified pair”回到 ARMED。
- 1X 里连复用帧也不打 tag（`pair_ok = g_reuse_frame` 的漏洞）。
- `--df-force-1x` / 控制器 k=1 统一成 `force_off → OFF`，不再是平行分支。
- 新指标：`K_fg_state`(0..4) / `K_pair_work` / `K_pace_60` / `K_fault_enters`。

设计全文与验收清单：`docs/DESIGN_FG_GATE_FSM_2026-12-02.md`。


## 26. R74（0.1.77）：门控真源 = 游戏侧 fg_enabled；1X 不锁 60 Hz；四角时空码盲填

- **显式门控**：`slDLSSGSetOptions(mode=eOff)` → fakerFG `xefg_capture_disable()` →
  producer api v5 `set_game_fg(0)` → `DfSync::fg_enabled=0` + `fg_valid='FFGN'`；
  producer 每次**发布**时置 1。consumer 用
  `gate_off = fg_valid ? (!fg_enabled || 停发>500 ms) : 停发>200 ms`
  —— OFF 边沿从 200 ms 变成**立即**；`fg_valid` 是 magic，老 producer 从不写它，
  混装组合自动退回 0.1.76 的停发推断（`K_fg_flag_valid=0`）。
  `kSharedVersion` / `kDfSyncVersion` 不变（字段追加在 `DfSync` 末尾，偏移不变）。
- **SUSPEND 不再锁固定 60 Hz**：CPU 高压时直接 1X（arrival-driven + `--df-vrr-floor`
  地板），固定 16.7 ms 节拍实测会引入别的抖动。`--df-loading-60` 只作为触发开关。
- **1X 的四角时空码**：convert pass 本来就一直跑（scRGB→PQ 的 HDR 编码也在里面），
  缺的只是“最近解出过 marker”这个条件 —— 1X 不再解码 marker 之后必须绕过它，
  否则真实颜色上屏时四角出现白点。1X 现在**盲填**（位置固定 8x8，无 marker 时
  只是抄邻块，不可见）。
- 指标：新增 `K_fg_flag_valid` / `K_fg_flag` / `K_fg_flag_epoch`，删除 `K_pace_60`。
- 离线：**1679 项全绿**（df_beat 151，M 段覆盖 fg_enabled 全链路 + marker 盲填）。


## 27. R75（0.1.78）：取消 CPU 高压（loading safe）检测

“CPU > 90%”不是“渲染卡该停 FG”的判据：那是**消费卡**用系统 CPU 去猜另一个进程/另一张卡
的状态，再去反控渲染卡的 FG 门控。加载场景本来就会让 fakerFG 关掉 DLSS-G（→ producer
停发 / `fg_enabled=0` → OFF），所以这条兜底只在 1X 链路不完整（冻帧、四角白点、Present
1 s）时才显得必要。

0.1.78 删除：

- `df_sample_sys_cpu()` / `g_df_sys_cpu_pct` / `g_df_loading_safe` 等全部采样与状态；
- `--df-loading-60` / `--df-loading-cpu=` 的行为（仍识别，只打一行 `retired (0.1.78)`）；
- `SUSPEND` 状态（状态机回到 **OFF / ARMED / RUN / FAULT**，`K_fg_state` 的 FAULT 由 4 变 3）；
- 指标 `K_sys_cpu_pct` / `K_loading_safe` / `K_loading_enters` / `K_safe_frames`。

加载/菜单的判据回到唯一正确的来源：渲染卡的 FG 门控（显式 `fg_enabled`，老 producer 则
是“停发 > 200 ms”）。1X 的节拍仍是 arrival-driven + `--df-vrr-floor` 地板。


## 28. R76（0.1.79）：1X 时 OSD / 指标显示真实数据

1X 里 `g_fg_interp_actual` 是上一次 RUN 的值（3/4），原来被直接拿来显示/上报。0.1.79 校正：

- **OSD**：倍率固定 `x1`；状态直接写 `1X OFF` / `1X ARMED` / `1X FAULT`（RUN 才是 `FG`）；
  跨卡预算（`in xxMB x.xG`）在 1X 不显示（没有拷贝，stream_bytes 是旧值）；
  `mvN %`/pair health 换成 `pair <verified>/<need>`（1X 不配对，mvN 会冻结）；
  `in fps` / `game ms` 由 **WGC arrival** 喂（`note_game_input`），不再停在 RUN 的旧值。
- **metrics**：`k` 在 1X 报 1；`K_hold_frames` / `K_frozen_ms` 按 1 张/拍算。
- **日志**：HITCH 的 `expect`、`out:` 的 `expected`、`game clock: target` 都按 1 张/拍算；
  present-cap 提示只在 RUN 出现。

输出 fps 本来就用 swap-chain 的 presents/秒，1X 下天然正确（每张真实帧 1 次 Present）。
离线：**1684 项全绿**（df_beat 156，新增 N 段）。


## 29. R77（0.1.80）：capture lane 不再“强制无边框”（VRR 黑屏闪烁）

嫌疑来源：`faker_fg/proxy_dxgi.cpp` 的 `CreateSwapChainForHwnd` 里，标题请求 FSE 时**无条件**
把链改写成 `Windowed=TRUE` + 去掉 `ALLOW_MODE_SWITCH` + `Scaling=STRETCH`（OptiScaler 的
FGXeFGForceBorderless 抄来的默认处理）。而 `ForceBorderless` 本身默认关，所以标题随后仍会
`SetFullscreenState(TRUE)` —— **两次模式切换**，VRR 下就是黑屏闪烁。双卡 capture lane 里
fakerFG 不生成任何帧，这段处理没有任何收益。

0.1.80：

- 新增 `xefg_generates_in_process()`（只看配置：`FgOutput==XeFG && FgInput!=0`）；
- `force_borderless()` 在 capture lane 默认 false（profile 里的 Dead Space/Metro 不再生效），
  ini 显式 `ForceBorderless=1` 仍是逃生口；
- `CreateSwapChainForHwnd` 只在“真的生成帧 / 显式 ForceBorderless”时改写；否则 FSE 请求
  **直接透传**（日志 `title asked exclusive fullscreen - keeping its own chain`）；
- `keep_flags`（去掉 ALLOW_MODE_SWITCH）随之只在模拟开启时生效。

边界不变：真 FSE 下消费卡 overlay 无法合成，**FG 仍要求无边框窗口**。本改动的意义是消除
“半转换状态”（建链 windowed → 又切回 FSE），不是让 FSE 支持 FG。
离线：**1688 项全绿**（df_beat 160，新增 O 段）。


## 30. R79（0.1.81）：4K MV/depth 重建把 AMD 卡打挂 + 设备丢失立即终止

0.1.80 第一轮真机（df_95）只产出 15 s 有效数据，之后整段是死的：`local input copy
FAILED hr=0x887A0005`（DXGI_ERROR_DEVICE_REMOVED）→ XeFG 分配失败 → 每次 Present ~1 s，
却仍跑满 120 s。0.1.75 的日志（03:19）里有同样的 DEVICE_REMOVED，所以**不是 0.1.80 引入**。

0.1.81 两个修复：

- **`--up-target render` 真正生效**：`frames[].render_w` 在本链路是 DLSSG 的*输出*尺寸
  （producer: `f.render_w = f.output_w`），所以旧代码永远按 3840x2160 重建。现在用
  MV/depth 的**流尺寸**（2560x1440 = 超分输入分辨率）：pass 直接跳过、tag 用低分辨率对。
  强制 4K 重建用 `--up-target output`（脚本 df_95c 专门复现）。
- **DEVICE_REMOVED/RESET/DRIVER_INTERNAL = 立即终止**：`df_note_device_lost()` 打
  `consumer DEVICE LOST at <where>: hr=... reason=...`，`run_frame_ex` 下一帧 `hard_exit`。
  metrics 增加 `K_device_lost` / `K_device_lost_hr`。不再产生“看起来像黑屏闪烁”的垃圾数据。

新脚本：`df_95b_lowvram.bat`（`--no-upsample --df-k-max=3`）、
`df_95c_up4k.bat`（`--up-target output`，复现 4K 重建 → 设备被移除）。
`df_98_verify.bat` 把 `consumer DEVICE LOST` 判 FAIL，并且 `df-gate:` 改从
**producer** 日志里读（fakerFG 只负责转发）。
离线：**1688 项全绿**。


## 31. R80（0.1.82）：黑屏闪烁 = overlay 拿不到 independent flip（窗口/DWM 合成）

0.1.81 的低负载跑通了（`df_98` 全 PASS、162 窗口、`K_fg_state` 0/1/2、无 DEVICE LOST），
剩下的唯一大问题是黑屏闪烁。机制：只有“整块屏上唯一的可见全屏窗口用的是 flip 链”时
DWM 才给 independent flip，面板刷新率才跟着我们的 Present 走。0.1.80 的配置同时破坏了
三件事（都在我们自己这边）：

1. **`--overlay-layered`**（`df__env.bat` 的默认 CAPTURE 里就带着）→ `WS_EX_LAYERED`
   + `SetLayeredWindowAttributes`：分层窗口永远只能被合成。
2. **OSD 是第二个 topmost 可见窗口**（压在 overlay 之上）→ 两个可见窗口 → 必须合成。
3. **空闲时 `ShowWindow(SW_HIDE/SW_SHOW)`**（无发布 >250 ms）→ 每次都是 DWM 可见集合
   变化；120 s 实测 3 次，正好对应菜单/加载。外加每 400 ms 把游戏窗口挪到 overlay 下面
   （又一次 DWM 顺序变化，还会把游戏抬进 topmost band）。

0.1.82：

- `--overlay-layered` 默认关、从 CAPTURE 默认里删除，开了会打印“这就是黑闪机制”；
- VRR 下默认不建 OSD 窗口（`--osd` 显式打开，`df_96` 用它做视觉验收）；
- 默认不再隐藏/显示 overlay（`--overlay-hide-on-idle` 为 A/B）；
- z-order 不再搬动游戏窗口，只在被挡住时抬起 overlay（2 s 限流、1X 里不做）；
- **生产端 capture lane 不再替换标题的 swap chain**（`xefg_capture_attach`：原样建游戏
  自己的链，只把 Present/Resize 钩子挂上去；新链先 `fg_reset_swapchain_hook()`）。
  这同时修掉“关光追后 FG 不再启动”：以前标题重建链后我们就停在旧链上，Present 钩子
  不再触发，producer 停止发布。`OwnSwapchain=2` 保留旧的“替换成库链”路径做 A/B。

`df_98` 新增检查：`WS_EX_LAYERED`/`overlay hidden` 判 FAIL，
`capture lane - the title keeps its own swap chain` 判 OK（旧路径判 FAIL）。
离线：**1691 项全绿**（df_beat 167，新增 P 段）。


## 32. R81（0.1.83）：白点/黑闪的两个真因：`--mode` 配置 + 游戏窗口跑到 overlay 上面

04:56 的 `df_95` 日志给出决定性证据：

```text
mode: fixed 4x (output = input x4; lock input = panel Hz / 4)
game clock: in 77.6 fps target 30.0 fps OVER -> kept=35 dropped=53 (60.2%)
out: presents=43  expected=160  vblanks=139  <== OUTPUT FRAMES MISSING
```

1. **脚本配置错**：`df_95` 继承了 `df_94` 的 `--mode 4x`（固定 4x + 输入锁 30 fps）。
   用户关光追后游戏 78 fps → 60% 的帧被我们自己丢掉，每批仍让 XeFG 出 4 张 →
   一条忽快忽慢的流 → VRR 黑闪。0.1.83 起 `df_95` 用真正的基线
   `--df-pace=vrr --df-k-pin`（不带 `--mode`），k 由 k-pin 决定；新增 `df_95_fixed`
   （`--df-pace=fixed`）做 A/B。`tests/df_scripts` 的“第一个参数必须是 --mode”规则
   也放宽为“--mode 或显式 VRR/fixed 基线”。
2. **四角白点 = 游戏自己的窗口在上面**：我们的画面里 repair 一直是 ON
   （`convert marker repair constant = 1`）。0.1.82 去掉“把游戏压到 overlay 下面”后，
   一旦游戏窗口跑到上面，用户看到的就是带 marker 的原始帧；两个不同帧率的可见窗口
   交替也就是闪。0.1.83 恢复该顺序（2 s 限流）+ 每 5 s 打印真实邻居
   `z-order: overlay=… prev=… next=… game=… topmost=…`。
3. 诊断白点最快的一步：`marker_disable.on` 放在游戏 exe 旁边（fakerFG 的 marker 总开关），
   白点消失 ⇒ 是我们的 marker（说明看到的不是我们的画面）；否则来自游戏。

`df_98` 现在也报 `marker repair: ON`、`skipping the 4K rebuild`、z-order 是否被修正。
离线：**1702 项全绿**（df_beat 169 · df_scripts 1180）。


## 33. R82（0.1.84）：运行期已经不闪；剩下的闪是“退出后控制台在前台”

05:08 的 `df_95`（0.1.83）：开始界面 → 加载 → 进游戏 → 菜单 → 切 DLSS 档位，**全程无黑闪**。
日志证明 overlay 拿到 independent flip（`z-order: next=<game>`、`marker repair: ON`、
后半段 `presents=80 expected=80`）。

用户观察的另一半——**consumer 退出后不关 cmd 窗口就继续闪，关掉终端就恢复**——机制是：
控制台是可见窗口，盖在游戏的 borderless 全屏窗口上 → DWM 必须合成 → 面板离开
independent flip → 黑闪。这是“前台是谁”的问题，不是我们的出帧。

0.1.84：

- `hard_exit` 里新增 `restore_game_foreground()`（`SetForegroundWindow` +
  `BringWindowToTop`，带日志），退出前把游戏窗口抬回前台；
- `df__run.bat` 在 `pause` 前 `AppActivate` 游戏进程；
- 脚本统一 `--interp 3 --interp-start 1`：`--unlock-mfg` 不带 `--mode` 时默认 4x，
  开头 30 s 会丢 60% 的帧（`kept=35 dropped=52`）并在纠正时吃一次 25 ms 的
  `SetNumInterpolatedFrames`。

离线：**1706 项全绿**（df_beat 173）。


## 34. R83（0.1.85）：任何窗口压在游戏/overlay 上都会黑闪（与出帧无关）

用户实测：**只跑游戏、不启动 consumer**，随便放一个窗口在游戏上也会疯狂黑闪。机制：
Windows 在 HDR + VRR 下，唯一可见的全屏窗口被另一个可见窗口盖住 → DWM 必须合成 →
面板离开 independent flip；HDR 色彩空间在“直接扫描 / 合成”之间来回切 → 每次切换一次黑闪。
0.1.84 的“终端在前台”是同一机制的特例。

- 我们这半边干净：`df_present_credit_wait()` 在 `hb==0 || now>hb+500` 直接 return
  （无 consumer 心跳不回压），所以“只跑游戏”不会被 producer 拖慢。
- 0.1.85 增加归因日志（每 2 s、变化时才打）：
  `overlay is the topmost visible window on the monitor (independent flip possible)` /
  `WARNING: N visible window(s) above the overlay: <hwnd>(<class>) ... - DWM must compose`。
  `df_98` 把出现 WARNING 判 FAIL。

归因实验：把 `dxgi.dll / fakerFG.dll / nvngx_dlssg.dll` 改名 `.off`，只跑游戏 + 一个窗口
压在上面 —— 仍闪即 Windows HDR/VRR；不闪则回到 fakerFG 侧。再分别关 HDR / 关 VRR 判断是
色彩空间切换还是 LFC。
离线：**1709 项全绿**（df_beat 176）。


## 35. R84（0.1.86）：DLL 全关 + 真 nvngx → 不闪；把两条嫌疑拆成可判定

用户把三个 DLL 全 `.off`、恢复真 `nvngx_dlssg` 后：启动游戏 + 任意窗口压在游戏上**不再闪**。
⇒ 闪烁与“我们的 DLL 在游戏进程里”相关，不是纯 Windows 行为。

0.1.86：

1. **没有 consumer 时 Present 钩子纯透传**：`xefg_before_present()` 先查
   `consumer_present_event()`，没有就 return（不 publish、不写 GTS 时间戳、不画 marker），
   日志 `no consumer attached - Present hook is a pure pass-through`。
   → “只跑游戏”= 原生 DXGI；它若仍闪，就与我们的 Present 钩子无关。
2. **假 FG 的 A/B 变成一行配置**：`nvngx_dlssg_real.dll` 已保存（7.5 MB 真插件），
   `nvngx_dlssg.ini` 的 `FgBackendOurs=0` 让我们的 proxy 纯转发。

| 组 | dxgi/fakerFG | nvngx_dlssg | FgBackendOurs | 说明 |
|---|---|---|---|---|
| A | 关 | 真插件 | — | 基线（已验证不闪） |
| B | 我们 | proxy + real | 1 | 现状 |
| C | 我们 | proxy + real | **0** | 我们的 Present 钩子 + 真 FG |
| D | 关 | proxy | 1 | 假 FG、无我们的 dxgi 钩子 |

判读：C 闪 / D 不闪 ⇒ Present 钩子；C 不闪 / D 闪 ⇒ 假 FG 车道。


## 36. R85（0.1.87）：进不了 FG 的真实原因 + 黑闪的触发条件已定位

05:29 的会话（我们的 0.1.86 确实在跑：`producer ... api v5`、`capture lane - the title
keeps its own swap chain`）：

```text
sl: SetOptions mode=0 frames=1 ...      <- 游戏报告 DLSS-G off（mode=0 = eOff）
sl: present fallback publish #1 render=2227x1253 ...   <- 菜单/加载画面
producer: no consumer present - transport idle, no mapping/heap created
```

1. **`df_95` 进不了 FG** = 游戏当时没有“要”FG：菜单里“帧生成=开”只是设置，CP2077 只有在
   **读档进游戏之后**才 `SetOptions(mode=1)`。没有 DLSS-G record → producer 不创建共享邮箱
   （transport 是第一条 record 才建的）→ consumer 等 10 s 超时。
2. **黑闪的触发条件**（三次实测合起来）：

| FG 状态 | 游戏侧插件 | 叠加窗口 | 黑闪 |
|---|---|---|---|
| off（mode=0） | 我们（DLL 全在） | 有 | 不闪（05:29） |
| on（mode=1） | 我们的假 FG | 有 | 闪 |
| on（mode=1） | 真 nvngx_dlssg | 有 | 不闪（A/B） |

⇒ 触发器是“游戏以为 FG 开着”时的呈现路径：假插件不接管 Present，游戏用自己那套
（很可能 `sync=0`）Present；DWM 一合成就是黑闪。

0.1.87 补证据：`hk_present/hk_present1` 记录 `(sync, flags)`（前 8 组去重），
`xefg: Present(sync=0, flags=0x0) no-vsync-wait`。若 in-game + FG-on 的日志确认 sync=0，
下一步就是“窗口被合成时把 Present 钳到 sync=1”（FG-on 的 ForceVsync 回退）。
离线：**1712 项全绿**（df_beat 179）。


## 37. R86（0.1.88）：根因确认 —— CP2077 用 `Present(sync=0, ALLOW_TEARING)`

05:36 会话（不启动 consumer + 加窗口 → 闪；不关游戏启动 consumer → 进 FG、正常）在**闪的
那一刻**留下了答案：

```text
[05:37:02] xefg: capture lane - the title keeps its own swap chain ...
[05:37:02] sl: SetOptions mode=0 frames=1 ...
[05:37:02] xefg: Present(sync=0, flags=0x200) ALLOW_TEARING no-vsync-wait
```

撕裂式、不等待 vblank 的 Present 只在真全屏/独立 flip 下成立；DWM 一合成就会丢帧/撕裂 =
黑闪。真 nvngx 不闪是因为它接管 Present 并规整它。

0.1.88：`make_present_composite_safe()` —— 在游戏链的 Present 钩子里把
`ALLOW_TEARING` 撕掉、`sync` 改成 1（`DXGI_PRESENT_TEST` 不动；`OverrideVsync=1` 优先）。
默认开，`fakerFG.ini` 的 `ForceVsync=0` 可关（A/B）。只影响游戏自己的链，我们的 overlay
（XeFG 链）呈现不变。日志（一次）：
`xefg: Present(sync=0, flags=0x200) -> sync=1, flags=0x0 (composite-safe: ...)`。
离线：**1714 项全绿**（df_beat 181）。

## 38. R87（0.1.89/0.1.90）：闪不是 Present 参数 —— 是"这张卡没有 FG 后端"

0.1.88 的规整**确实生效**（05:46 日志 `-> sync=1, flags=0x0`），但闪没停。随后用户给出
两条决定性信息：

```text
1. 游戏里一开 FG，V-Sync 选项直接变灰  （= CP2077 的 FG 呈现模式强制关同步）
2. dxgi.dll + fakerFG.dll 全 .off，只留我们的 nvngx_dlssg.dll，
   无 consumer、叠加任意窗口 -> 照样闪
```

第 2 条把责任从我们的钩子彻底摘清：**一个钩子都没装，只"游戏相信自己有 FG"就足够闪**。
用户是 3080 Ti，本身不支持 DLSS-G，菜单能开完全是我们 cheat 的结果。因果链：

```text
cheat 让游戏相信 FG 可用
  -> 游戏进入 FG 呈现模式（V-Sync 被强制关掉，菜单项变灰）
  -> 这张卡没有真正的 DLSS-G 后端接管那次呈现
  -> DWM 一合成（任何窗口压在游戏上）就丢帧/黑闪
反过来：consumer 在跑 -> 我们的 overlay 是唯一全屏 flip 窗口 -> 不闪
```

所以修法不是改 Present 参数，而是**不要在没有桥接时承诺 FG**（0.1.90），
**并让伪装更深**（0.1.91 的模型，见下）：

- `provider_answers()`：`FgAvailableAlways=0` 时要求 `bridge_live()` ——
  `OpenEventW(L"Local\mgpu_df_consumer_present_v1")`，1 s 缓存；
- `FgBackendOurs=0` 真接上了（纯转发给真 DLSS-G，A/B 用）；
- consumer 新增 `--wait-window=<sec>`，`df__run.bat` 传 `--wait-window=240`。

**0.1.91 更正（重要）**：`FgAvailableAlways` 默认改回 **1** —— 用户的正常顺序就是"先开游戏、
后开桥接"，伪装不该有前置条件。0.1.91 走的是"**DLSS-G 的 x1 自动挡**"模型：

```text
游戏侧：永远回答 FG 可用（拿到正确输入）+ 不真正生成帧（游戏照常呈现自己的原生帧）
        ^ 但它必须和"没开 FG"完全一样地呈现 —— 目前还做不到（会闪）
消费侧：契约 = A(游戏 SetOptions 声明 FG on) ∧ B(消费端就绪)
        A∧B -> 传输 + 插值 + overlay 呈现；否则 -> x1 直通
任意启动顺序、任意时刻启停；消费端随时把 k 从 1 升到 N
```

为此加了**呈现链路 trace**（`FgTrace=1`）：链 desc / Present 的 (sync,flags) 分布 / 帧率 /
帧间隔 / `ResizeTarget` / `SetFullscreenState` / `SetMaximumFrameLatency`，把"FG 开"与
"FG 关"两次运行 diff 出真正不同的那一步。顺手修了两个洞：`ResizeBuffers1` 原来挂槽 **39**
（越界，永不触发）→ **36**；新增槽 31 `SetMaximumFrameLatency` 观察。

0.1.89 的取证（这次未用上）：`Present`/`Present1`/`ResizeBuffers`/`ResizeBuffers1` 的失败
HRESULT 各记一次（`DXGI_STATUS_OCCLUDED` / `DXGI_ERROR_INVALID_CALL`），`keep_flags`
允许 `ALLOW_TEARING` 位变化（其余位仍钉住）。

## 39. R89（0.1.92）：日志风暴 —— 720 次/秒的 fflush 在游戏线程上

A/B 日志（FG 关 / FG 开）里 `paused for 10 frames` 出现 **82,702 行 / 2 分钟**（≈720/s），
而 `logf()` = `fprintf + fflush`（每行一次 WriteFile）。根因：capture lane 里我们不生成帧，
但 `xefg_tag_at_evaluate()`（DLSS-SR Evaluate）和 `present_dispatch()`（Present）仍去调
XeFG，`tag_inputs()` / `SetPresentId` 必然失败，每次失败都 `xefg_pause(10)` + 一行日志。

修法：`present_dispatch()` 在 `fg_output != XeFG` 时直接返回；upscaler lane 只在
`provider_owns_output()` 时 tag；`xefg_pause(frames, why)` 带原因 + 日志 1/600 抽样。

这解释了"overlay 盖上就不闪"（闪的是游戏自己的窗口，被挡住了）以及"D 组照样闪"
（`nvngx_dlssg.dll` 与 dxgi/fakerFG 是同一个二进制，同一批代码路径）。

A/B 的硬数据：`buffers=3`（FG 关）vs `buffers=2`（FG 开）、`SetMaximumFrameLatency(2)`
只在 FG 开时出现、两轮都是 `Present sync=0 flags=0x200`（被我们规整成 sync=1/flags=0）。
另外 `ResizeBuffers1` 的槽位从越界的 39 改成 **36**，新增槽 31 观察。

离线：**1740 项全绿**（df_beat 197）。

## 40. 破案（2026-12-01）：黑闪 = 12 bpc 输出色深，与插件无关

用户把显示输出色深设为 **12 bit** 时，加载和游戏中都"疯狂黑闪"；**改回 10 bit / 8 bit 立刻恢复**。
机制：4K@120Hz + 12 bpc 顶到 DP1.4/HDMI 带宽上限（DSC 边界），链路周期性重训 = 周期性黑屏。
它发生在 DXGI/DWM **之下**，所以插件日志里不可能看到异常 —— 也解释了为什么
"FG 开/关都闪""叠加任意窗口就闪""DLL 全 `.off` 也闪"这几组对照全都"闪"：那是巧合。

排查顺序（README 第一条）：① 输出色深 10/8 bpc；② 4K120 的 DSC 链路是否稳定；③ 关 VRR 对照。

R85–R92 期间真正修掉的 bug（都与闪无关，但都独立成立）：

| 版本 | 问题 | 后果 |
|---|---|---|
| 0.1.89 | `ResizeBuffers1` 挂在越界槽 39 | D3D12 的重建链一次都没拦到 |
| 0.1.92 | capture lane 仍调 XeFG tag/SetPresentId | 720 次/秒 `xefg_pause` 落盘（`fflush`） |
| 0.1.95 | capture lane 仍接管呈现 | 违背"DLSSG 输入 + capture 输出"的目标形态 |

仍开放：`present N/s` 与 RTSS 读数不一致（160–237 vs ≤100）；0.1.97 已分开计数
（`P=`/`P1=`/`same=`），只影响日志准确性。

离线：**1744 项全绿**（df_beat 204）。

