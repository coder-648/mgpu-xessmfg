# 软件 flip meter 的算法结构与 β 实现的差距分析

> 2026-12-08。背景：目标形态是 **固定 k + 波动输入 + VRR → 平滑输出**，并且
> **不依赖厂商驱动级 flip metering**（等价于 DLSS4 flip meter 的纯软件实现）。
> 本文不讨论"补哪个 bug"，只讨论**算法结构**：正确的结构长什么样、当前 β 结构缺什么、
> 因此为什么必然出现顿挫 / 闪烁 / 掉帧。

---

## 1. 先把这个问题的数学说清楚（结论决定了算法形状）

输入侧：真实帧以 `r_in(t)` 到达，均值 `R`，抖动 `±σ`；每批 k 张输出在真帧 GPU 完成后
**成串（burst）** 到达，批内间隔 ~0–1 ms，批间隔 ≈ `1/r_in`。

输出侧：面板每次刷新只能"拿"一张已 flip 的帧。要让**屏上相邻帧的间距尽可能均匀**，
就必须让第 n 张输出的呈现时刻满足

```
s_n = s_0 + n · T          （T 恒定）
```

**关键推论（这是整个设计的基石）**：

```
长期必须成立   T = 1 / (k · R)          R = 输入的长期均值，**不是瞬时值**
短期抖动       ∫(1/T − k·r_in(t)) dt  = 缓冲深度 D(t)，必须被钳在 [D_min, D_max]
```

也就是说：**输出周期 T 必须是"输入率的长期均值 / k 的倒数"，是一个常数；
输入的短时抖动只能改变缓冲深度（相位），绝不允许改变 T。**

> 一旦让 `T = 1/(k·r_in(t))`（瞬时），则 `D(t) ≡ 0`，**输入抖动 1:1 直通到屏幕**，
> 且面板的 VRR 变频会以同样的频率来回摆动。顿挫和闪烁是同一个错误的两个表现。

这条推论同时解释了为什么"固定 k + 波动输入"是可以平滑的：
`D(t)` 的峰峰值只要小于链能容纳的帧数（我们 8 buffer），就没问题。
8 帧 ≈ 2.5 个批 ≈ 能吸收 ±80 ms 的累积偏差 —— 余量非常足。

---

## 2. 正确算法的六条不变式

| # | 不变式 | 说明 |
|---|---|---|
| **I1** | **全局单调槽位**：每张输出帧获得唯一槽位号 `n`，呈现于 `s_n = s_0 + n·T` | 不是"距上一帧至少 T"，而是**绝对时刻表**。晚到的帧不改变时间表，只消耗深度 |
| **I2** | **T 恒定且量化**：`T` 由输入率**长期均值**得出；固定刷新时量化到 `q/refresh`，VRR 时只在 ±1 个 vblank 量子、带滞回地调整，且变化率 ≤0.5%/s | T 是控制量，不得被单批样本污染 |
| **I3** | **相位伺服**：用 `s_0` 把缓冲深度 `D` 拉到目标 `D*`，步长有界（每批 ≤2% T）；`|D−D*| ≥ 1 帧时用"跳槽 / 持槽"处理，而不是改 T | 深度才是吸收抖动的地方 |
| **I4** | **一次一个 vblank**：每个 vblank 最多一张 flip；入队时刻 = `s_n − ε`，ε 自适应（0.2–1 ms）；**队列深度 1~2** | 入队时刻必须等价于 flip 时刻，否则"排程"没有意义 |
| **I5** | **逐槽记账**：每槽记录 `presented / dropped / duplicated / starved`，且**槽位号与帧身份一一对应** | 没有逐槽账本，掉帧/重排无法被发现，也无法被修 |
| **I6** | **反馈解耦**：绝不从"被我们自己扰动过的间隔"里学习；优先用证据（游戏在 Present 里等了多久 / 我们 sleep 了多久），推断只作兜底 | 否则 interval→gate→present 阻塞→loop period→interval 构成正反馈 |

I1–I3 决定"时机算得对不对"，I4–I5 决定"时机能不能被执行并被验证"，I6 决定"算出来的东西会不会被自己带跑"。


---

## 3. 当前 β 实现 vs 六条不变式

### I1：❌ 根本没有时间表

```cpp
// flip_buffer_clock.h:347-351
const int64_t spacing = first && firstReady_
    ? (std::max)(int64_t(kFirstGap * double(effective_)), floor_)
    : effective_;
if (released_ && effective_ > 0 && last_ + spacing > ready) release = last_ + spacing;
```

这是 `s_n = max(arrival_n, s_{n−1} + T)` —— **相对钳制**，不是绝对时刻表。

* 任何一次晚到都会把 `last_` 向前推，**时间表被永久顶偏**，深度再也回不到目标；
* 早到的帧最多只能提前 `1 − 0.9 = 0.1` 个间隔（`kFirstGap`），即**最大吸收能力 ≈ 0.9 ms**；
* 真机：`held = 0.915 ms`、`late = 33%` —— 与"吸收能力 0.9 ms、其余直通"完全吻合。

**这一条就是"连续不停的小顿挫"的结构性来源。**

### I2：❌ T 是瞬时量的低通副本

```cpp
// flip_buffer_clock.h:415-420
interval_ = interval_ + kRateGain * (sample - interval_);   // kRateGain = 1/8
if (interval_ < minIv) interval_ = minIv;                   // minIv = floor_ = 本批预算/k
```

* `sample = delta / outputs`，`delta` = **批首 handover 间隔**（单样本，含全部输入抖动）；
* EMA 记忆只有 8 批（≈0.25 s）→ `T` 跟踪的是**瞬时输入率**；
* `floor_` 来自 `xefg_pacing_win.cpp:859` = `本批预算 / k`，**它本身也随输入 fps 变**；
* 真机对照（一一吻合，可自证）：

| 窗口 | `in` (fps) | `1000/in/k` | 实测 `interval` |
|---|---|---|---|
| 1 | 32.9 | 10.1 ms | 9.4 ~ 11.0 ms |
| 2 | 38.3 | 8.7 ms | 8.9 ms |
| 3 | 30.6 | 10.9 ms | 11.4 ms |

⇒ `T` 在 8.9 ~ 12.5 ms 之间来回（**±17%**），面板 VRR 只能跟着来回变频。
这就是**闪烁**（VRR 变频 → 面板响应/背光随之变化）与**顿挫**（间距不均匀）的同一根源。

### I3：❌ 相位伺服被显式禁用

```cpp
// flip_buffer_clock.h:331-332
effective_ = firstReady_ ? int64_t(interval_) : int64_t(interval_ * (1.0 - correction_));
//                          ^^^^^^^^^^^^^^^^^^^^ 我们的选择：correction_ 算出来但**不施加**
```

`target_` = 14.106 ms（恒定）存在，`latency_`/`correction_` 也算了，但**从不作用到时间表**。
所以"目标缓冲深度"从来不是被控制量，只是统计量。
⇒ 深度 D 完全由"谁早到"决定：早到 → Present 被驱动吸收，晚到 → 抖动直通。

### I4：⚠️ 闸门本身有效，但**批首不被 hold**、精度靠固定 `lead`

**修正（2026-12-08，读完上游后）**：我曾判断"7 深队列让闸门空转"，这是错的。
我们的闸门是**挂在与 XeFG copy 同一条 SDK presentation queue 上的 GPU fence Wait**
（`ResolveQueue` 读 `presenter+0x10` / `implementation+8 → chain+0x28`，与上游 `kChainQueue=0x28` 同源；
真机日志 0 次 "differs from host queue" 警告）⇒ **队列再深，flip 也必须等 gate 被 signal**。
所以深队列的真实危害不是"闸门无效"，而是：
① DXGI present 队列满时会**静默丢弃最旧帧**（掉帧，且我们看不见）；
② 端到端延迟最多 7 帧。

真正的问题在别处：

```
[fg] flip queue: chain latency base=7 capacity=7     ← xess_fg_backend_win.cpp:411（上游 idlelatency.1 同款）
```

* **批首不被 hold**：`release = max(ready, last_ + 0.9·T)`（`h:347-351`），
  而批首的 `ready` 就是交付时刻 ⇒ 批锚点直接落在交付上。
  于是屏上相邻批之间的那个间隙 = `(h_{i+1} − h_i) − (k−1)·T`，
  它把**全部输入抖动**吃在自己身上（实测 `h` 抖动 ±2~4 ms ⇒ 该间隙 5~13 ms，31 次/秒）——
  **这就是"每批一次顿挫"的精确机制**，与队列深度无关。
* `lead` 固定 500 µs（`flip_queue_win.cpp:52`），而实测 pass = 21–34 µs，
  且 F3 路径不再喂 `SetPassLatency`（`flip_queue_win.cpp:359`）⇒ 槽位系统性早 0.5 ms 量级、且不收敛。

### I5：❌ 没有槽位账本

* `outputs = batches × k` 恰好相等 ⇒ 只能证明"每批 3 张都挂上了闸门"，**不能证明屏上显示了什么**；
* `flipD / pDx / out_decl` 三个计数互相对不上（例：`out_decl=96.9 flipD=103 pDx=96`）；
* DXGI 队列满时**丢弃最旧的 Present**，我们没有任何计数器能看见它 ⇒ "掉帧"在日志里不可见；
* 批内序号 `index` 语义不统一：generated 帧是 **0 基**（`flip_batch.h:82`），
  real 帧是 `expected_`（**1 基**，`flip_batch.h:65`），而 F3 用 `fs + index·T`（`flip_queue_win.cpp:711`）
  ⇒ 一旦"批首从 index 1 开始"（`flip_batch.h:73-78` 明确允许），整批槽位 +1 个 T。

### I6：❌ 反馈环增益极高，且证据通道被关掉

`interval → 槽位 → Present 阻塞 → loop period → delta → interval`，`kRateGain=1/8`、环延迟 ~2 批
⇒ 一阶正反馈，实测就是那个 8.9↔12.5 ms 的振荡。上游两条出路我们都没用：

1. **证据路径**（`compensated`：宿主测到"游戏在 Present 里等了多久"）——F3 传的是 `gameWaitNs = -1`；
2. **慢增益 + 跟随容忍**（`kCoupledDecay = 1/32`、`kFollowTolerance = 2%`）——被 1/8 的快速学习覆盖。

加上 F3 用 `Plan(now, now, …)`（`flip_queue_win.cpp:696`），`submit == ready`
⇒ `ready − submit ≡ 0` ⇒ 生产延迟样本永远是 0 ⇒ `target_ ≡ 0.5·k·interval = 14.106 ms`（日志恒定值，可自证）
⇒ "按真实生产延迟定深度"这条能力**完全没启用**。

---

## 4. 症状 → 不变式 的归因

| 症状 | 主因 | 次因 |
|---|---|---|
| **连续小顿挫** | I1 无绝对时间表（吸收能力 0.9 ms，其余直通） | I2 瞬时 T、I3 无相位伺服、I4 深队列导致批内 burst |
| **闪烁** | I2：T 每批变 ±17% ⇒ 面板变频 | I4 burst ⇒ VRR 在 116↔40Hz 摆动；real/generated 双线程按**到达**而非**槽位**排序 |
| **掉帧** | I4 深队列 → DXGI 丢最旧；`late` 输出被压缩成连发，驱动合并 | I5 无逐槽账本，掉帧不可见；index 语义混用造成整批错位 |

---

## 5. 目标结构（三层，替换现有 `flip_buffer_clock` 的用法）

```
┌─ 时间线层（新，唯一权威）──────────────────────────────────────┐
│  slot n  ← 每张输出帧单调递增（由批次解析给出，靠帧身份而非推断） │
│  s_n = s_0 + n·T          （绝对时刻表，只增不改历史）            │
│  T    = 1/(k · R)，R = 输入率 1–4 s 窗口的 p50（不是 EMA/单批）  │
│  T 量化：固定刷新 → q/refresh；VRR → ±1 vblank 量子 + 滞回        │
└──────────────────────────────────────────────────────────────┘
        │  D = s_n − arrival_n（缓冲深度，毫秒/帧）
┌─ 伺服层 ─────────────────────────────────────────────────────┐
│  相位：s_0 += clamp(α·(D − D*), ±2%·T)          每批一次        │
│  越界：D ≥ D_max → 跳槽（丢 1 槽）；D ≤ D_min → 持槽 1 次        │
│  改 T：仅当 |D − D*| 持续 > 0.5 批 且 N 批 → 改 1 个量子        │
│  证据优先：gameWait/sleep 实测 > 推断                             │
└──────────────────────────────────────────────────────────────┘
        │
┌─ 执行层（现成，改三处）────────────────────────────────────┐
│  SetMaximumFrameLatency = 1~2（Present 必须被面板挡住）          │
│  入队 = s_n − ε，ε 用 GatePassLead/WaitMargin 的自适应中位       │
│  逐槽记账：presented / dropped(qfull) / dup / starved / reorder  │
└──────────────────────────────────────────────────────────────┘
```

验收判据（用新的 `vhist`）：

```
spread = max(vblank)/p50(vblank)  ≤ 1.2      ← 屏上连续，无整帧空档
p50(vblank) ≈ T（±2%）                        ← 面板真的锁在我们的 T 上
dropped == 0 且 duplicated == 0               ← 不丢不重
depth p10..p90 落在 [D*−k/2, D*+k/2]          ← 深度在被控范围内
```

---

## 6. 最小验证路径（先证实诊断，再改架构）

| 实验 | 环境 | 能证明什么 |
|---|---|---|
| **E1 冻结 T** | 新增 `MGPU_FQ_FIX_INTERVAL_NS=9000000`（跳过 `Learn`） | `vhist.spread` 若从 ≥2 掉到 ~1.1 ⇒ 证实"T 抖动是一切主因" |
| **E2 浅队列** | `MGPU_FQ_LATENCY=2`（已实现） | `present` 变成"被面板挡住"、`spread` 下降 ⇒ 证实 I4 |
| **E3 相位伺服** | `SetFirstAtReadiness(false)`（加灰度） | `held` 从 0.9 ms 升到 ~0.5·T 且 `spread` 再降 ⇒ 证实 I1/I3 |

三者互相独立，都是 30 s 级测量；E1 只改一行（`Learn` 里 `if (fixedInterval_) return;`）。

---

## 7. 一句话总结


---

## 8. 移植审计：我们 vs 上游（读完 `MFG-Unlocker-main` 后）

上游的结构是 **软件前端（`JitterBufferClock` + GPU fence gate）+ 驱动后端（NVAPI `FLIP_CONFIG_V2` / AMD `IAmdExtFlipMeter`）**。
**RX 6750 GRE 属 RX 6000 分支，没有 `AmdExtFlipMeter`**（`sdk_pacing.cpp:53-55`）⇒ 我们只可能跑
"无驱动后端"的形态。下表按"症状影响"排序。

| # | 项 | 上游 | 我们 | 影响 |
|---|---|---|---|---|
| **B1** | **`floor` 语义** | `floor = item.vsync ? refreshNs : 0`（`cpp:1386`）—— 只在 V-Sync 时给，防"比刷新率更快" | `floor = 本批预算/k`，**无条件**（`xefg_pacing_win.cpp:855-864`） | **T 被钉在游戏瞬时率上**（I2 违反）；且 `floor_>0` 让 `floorRunaway` 检测永久失效（`h:300`） |
| **B2** | **批首缓冲** | `SetFirstAtReadiness(true)` 同样是 true（`cpp:1800`），**但配套有驱动 hold** | 同样 true（`flip_queue_win.cpp:465`），**没有驱动 hold** | 批锚点=交付时刻 ⇒ 批间间隙吸收全部抖动 = **顿挫** |
| **B3** | **`coupled` 判据** | 三条同时成立：present 阻塞>1ms（`kQueueBlockedNs`）**且** 仍有≥2 个 gate 在等（`kQueueCoupledPending`）**且** 下批首在 1ms 内到闸门（`kQueueBacklogNs`）（`cpp:441-448`） | 只有第一条（`flip_queue_win.cpp:757`） | coupled/deep/kept 规则被误触发 ⇒ **率被无端衰减/振荡** |
| **B4** | **证据通道** | `pacerfix.2`：把"游戏在 Present 里等了多久 + 我们的 sleep"喂 `Plan(gameWaitNs)`；有证据时**不跑推断**（`Compensated()`） | 恒传 −1（`flip_queue_win.cpp:726`） | 只剩推断，且推断条件残缺（B3）⇒ 实测 8.9↔12.5 ms 振荡 |
| **B5** | **pass 延迟** | unmetered 时 `SetPassLatency(slot<=0 && !metered && …)` 一直喂；`UnmeteredLead` 用实测中位做 gate 提前量（`cpp:1065-1072`） | F3 路径**不再喂**（`flip_queue_win.cpp:359`）；`lead` 常驻 500 µs | 槽位系统性偏 0.5 ms 且不收敛 |
| **B6** | **批内槽位** | 由驱动分发（metered 时只 gate 批首） | `fs + index·iv`，`index` 语义 0 基/1 基混用（`flip_batch.h:65,82`） | 批首非 0 起时整批错 1 个 T |
| **B7** | **`unmetered_` 跨 Reset** | `Reset()` 显式保留 `unmetered`、`pass`、`baseline`、`firstReady` 等（`meter.h:105-119`） | 我们的 `Reset()` **没有保留 `unmetered_`**（`flip_buffer_clock.h:120-138`），而 `SetUnmetered(true)` 只在 install 调一次（`flip_queue_win.cpp:485`） | **第一次 Reset 之后 `unmetered_` 永久变回 false** ⇒ `held` 规则死掉、语义在运行中悄悄改变 |
| **B8** | **`floorRunaway`** | `interval_ > 0 && interval_ <= kMinimumInterval*1.01 && delta > 1.5·kMin·outputs`（`meter.h:276`） | 我们额外加了 `floor_ <= 0 &&`（F1 时期改的） | 只要给了 floor，**跑飞检测永久失效**；修 B1 后应同时恢复原式 |
| **B9** | **锚点是否自愈** | `Plan()` **每张输出调一次**，`last_` 用上一次的**实际** release ⇒ 批首迟到后，下一张从新锚点算（头部注释："a first output that misses its slot flips at readiness and **the clock continues from there** (no catch-up burst)"） | **F3 整批预先规划**：批首定 `fs`，批内固定 `fs + index·T`（`flip_queue_win.cpp:742`） | 批首迟到 δ 时，第一/第二帧间距被压成 `T − δ`（δ 可达数 ms）⇒ **约 1/3 的批出现"压缩对"**，与 `late = 32%` 精确对应；上游这里是自愈的，我们把它固化成了永久错位 |
| **C1** | **反向约束游戏** | `pacerfix.2 PublishSchedule`：把下一批锚点发布给宿主低延迟 sleep（`scheduleNextBatchNs/spanNs`），让**游戏按我们的节奏交付** | 无 | 时钟只能被动吸收；`interval→gate→present→period→interval` 正反馈**无阻尼** |
| **C2** | **显示节奏探针** | `dispoll.1`：`displayGaps`/`displaySkipped`（`cpp:3004-3032`），**只诊断不控制** | 无（本轮已加 `vhist` 等价物） | 掉帧/间距异常不可见 |
| **C3** | **批时长限幅** | `kQueueMinimumBatchNs`、`kFlipGrowthDivisor`、`MeteredBatch` | N/A（无驱动） | — |
| **D1** | **执行后端** | NVIDIA/AMD 驱动 hold 每张 flip | **不存在**（RX 6000 无 `AmdExtFlipMeter`） | 必须自己补执行半 |

### 审计结论（4 个真问题，按影响排序）

1. **B1 + B2：抖动直通**（顿挫主因）。`floor` 被改成"跟随游戏率"，批首又不被 hold ⇒ 屏上间距 = 交付间距。
2. **B3 + B4：伺服不可靠**（T 抖动 → 闪烁）。残缺的 `coupled` 判据 + 无 `gameWait` 证据 ⇒ 推断规则乱触发。
3. **C1：缓冲无源**。不反向约束游戏，缓冲只能靠"运气"建立；且正反馈没有阻尼器。
4. **D1 带来的深队列**（掉帧/延迟）。`maxlat=7` 不是"闸门失效"，而是 DXGI 满队列丢最旧帧 + 7 帧延迟。

### 最小修复顺序（每步都可独立测量）

```
Step 1  floor 只在 vsync 时给（恢复上游语义）        ← 一行改动，直接看 interval 是否不再跟随 in
Step 2  SetFirstAtReadiness(false) 灰度              ← 批首开始被 hold，看 held 是否 ≈ 0.5T
Step 3  coupled 补齐三条件 + 接 gameWait 证据         ← 看 T 振荡是否消失
Step 4  MGPU_FQ_LATENCY=2 + vhist 看掉帧/间距         ← 看 spread / dropped
Step 5  （真正达标）PublishSchedule 反向约束 + 常数 T  + 相位伺服
```

> 我们目前实现的是**"限速器"** —— `s_n = max(arrival_n, s_{n−1}+T)`，且 `T` 跟瞬时输入率；
> 目标是**"播放调度器"** —— `s_n = s_0 + n·T`，`T` 由长期均值给出、抖动存进深度。
> 两者的差别不是精度，而是**"抖动存在哪里"**：前者存在屏幕上，后者存在缓冲里。
> 所以顿挫/闪烁不是补丁能消除的，必须把**时间线层**和**伺服层**补上。


---

## 9. AMD FSR3 官方实现（`FidelityFX-SDK-2.4.0`，纯软件，无驱动 metering）

参考实现：`Kits/FidelityFX/framegeneration/fsr3/dx12/FrameInterpolationSwapchainDX12.cpp`
（2641 行，含 `presenterThread` / `interpolationThread` / `waitForPerformanceCount`）。
**这是官方给出的"纯软件 flip meter"，且确实不依赖 NVAPI / AmdExtFlipMeter。** 用户判断正确。

### 9.1 它的调度核心：绝对时刻表 + 自愈锚点 + CPU 睡到目标

```cpp
// presenterThread()  —— 专用高优先级线程，一次一张，串行
uint64_t targetQpc = presenter->previousPresentQpc + frameInfo.presentQpcDelta;
waitForPerformanceCount(targetQpc, qpcFrequency, timerCaps.wPeriodMin, presenter->hybridSpinTime);
int64_t currentPresentQPC;  QueryPerformanceCounter(&currentPresentQPC);
presenter->previousPresentQpc = currentPresentQPC;      // ★ 锚点 = **实际** present 时刻
presentToSwapChain(presenter, &entry, (FrameType)frameType);   // Present(0,0)
```

三件事同时成立：**① 绝对目标时刻（QPC）；② 锚点是上一张的实际 present（迟到不传染）；③ CPU 精确睡到目标再 Present。**
我们三条全缺：锚点是"计划槽位"、批内固定 `fs+i·T`、执行交给 GPU fence gate。

### 9.2 T 的算法（`interpolationThread`）

```cpp
SimpleMovingAverage<10, double> frameTime;          // 批间隔的 10 样本滑动平均
frameTime.update(deltaQpc);
int64_t qpcSafetyMargin = int64_t(qpcFrequency * presenter->safetyMarginInSec);   // 默认 0.1 ms
const int64_t conservativeAvg = int64_t(frameTime.getAverage() * 0.5 - frameTime.getVariance() * presenter->varianceFactor);
const int64_t deltaToUse = conservativeAvg > qpcSafetyMargin ? (conservativeAvg - qpcSafetyMargin) : 0;
entry.frames[Interpolated_1].presentQpcDelta = deltaToUse;   // 批内两帧共用同一个 T
entry.frames[Real].presentQpcDelta           = deltaToUse;
```

```
T = mean₁₀(批间隔) / k  −  varianceFactor·variance(批间隔)  −  safetyMargin(0.1 ms)
    ↑ 慢速均值            ↑ 抖动越大，排得越早（主动吸收）      ↑ 保守余量
```

调参默认值（`ffx_framegeneration_api_types.h:65-72`）：
`safetyMarginInMs = 0.1`、`varianceFactor = 0.1`、`allowHybridSpin = false`（默认**自旋**，宁可费电也要精确）、`hybridSpinTime = 2`。

### 9.3 与我们的逐项对照

| 维度 | FSR3（官方纯软件） | 我们 |
|---|---|---|
| 调度单位 | **帧**，不分批：`s_n = 实际 present_{n−1} + T` | **批**：批首定锚，批内 `fs + i·T` |
| 锚点 | **实际 present 时刻** ⇒ 迟到不压缩后续（自愈） | 计划槽位 ⇒ 迟到固化成"压缩对"（B9） |
| T 估计 | `SMA10(批间隔)/k − 0.1·var − 0.1ms` | 单样本 `delta/k`，EMA 1/8，被 `floor=period/k` 钉死（B1） |
| 抖动处理 | **减方差项**（主动提前） | 无 |
| 执行方式 | **专用 presenter 线程 CPU 睡到目标再 Present** | GPU fence gate（只保证"不早于"） |
| 队列/深度 | 自建 frame-latency **信号量**（`waitableObjectSemaphoreHandle`，可调） | DXGI `maxlat=7`（满队列丢最旧） |
| 精确等待 | `timeBeginPeriod(1)` → sleep 到 `target − spin` → **QPC 自旋** | `CreateWaitableTimerEx(HIGH_RES)` → 自旋（等价，✓） |
| 驱动 metering | 不需要 | 不需要，但继承了"批"结构 ⇒ 才需要 |

### 9.4 四条可迁移的结论

1. **不做"批"的调度**，是它不需要驱动 metering 的根本原因。批边界一旦成为调度单位，
   批内分发就只能交给驱动；一旦按"帧"排，抖动只影响"这张来得多早"，不影响上屏时刻。
2. **锚点必须是实际 present 时刻**（不是计划槽位），这样迟到自动止血（我们的 M2 直接消失）。
3. **T 要减方差**：`T = mean − var·f`。抖动越大越提前，于是 vblank 永远赶得上，屏上间距恒定。
   —— 有了它，`floor` 这种"下限钳制"就不再需要（我们 B1 的 floor 是把 T 钉在游戏率上，方向反了）。
4. **执行必须由 CPU 精确睡到目标时刻**。VRR 下 `present 时刻 = flip 时刻`；
   GPU gate 只能控制"不早于"，控制不了"晚多少"。

> 一句话：FSR3 把"时间"变成**绝对量**并**独占一个线程执行它**；
> 我们把"时间"变成**相对量**并**交给 GPU 队列执行**。
> 前者软件可控，后者必须依赖驱动 —— 这就是 β 在 RX 6750 GRE 上不可能平滑的根因。

---

## 10. 模块化落地（2026-12-08）：软件级 / 驱动级 彻底解耦

### 10.1 文件职责（互不耦合）

| 模块 | 文件 | 依赖谁 | 说明 |
|---|---|---|---|
| **中立接口** | `include/mgpu/fg/flip_meter.h` | 无 | 只有 `Lane`/`Stats`/`InstallDesc` 与若干入口声明，**不含任何一侧实现** |
| **选择器** | `src/fg/flip_meter_win.cpp` | 两侧的头（只为转发） | 唯一知道"选谁"的地方：解析 `MGPU_FLIP_METER`、探测驱动级、按 lane 转发 |
| **软件级** | `src/fg/flip_meter_sw_win.{h,cpp}` | 只用 `flip_meter.h` + 纯核 | **AMD FSR3 方案**：绝对时刻表 + 自愈锚点 + 精确睡眠；不碰 fence/queue/驱动 |
| **软件级率估计** | `include/mgpu/runtime/flip_meter_cadence.h` | 无（纯核） | `T = mean₁₀/k − varianceFactor·stddev − safety`；Linux 单测 `tests/test_flip_meter_cadence.cpp` |
| **驱动级前端** | `src/fg/flip_queue_win.cpp` | 只用 `flip_queue.h` | MFG-Unlocker 方案（时钟 + GPU fence gate），保持原样不动 |
| **驱动级后端** | `src/fg/mfg_pacing_host_win.cpp` + 上游 `sdk_pacing` | 上游树 | NVAPI `FLIP_CONFIG_V2` / `IAmdExtFlipMeter` 的**真实实施**；我们只报告，不实施 |

两条线**不共享任何状态/静态量**，也不互相调用；唯一的交汇点是 `flip_meter_win.cpp` 里的 `switch (lane)`。

### 10.2 开关

| `MGPU_FLIP_METER` | 行为 |
|---|---|
| **未设置** | `LegacyQueue` —— 完全保持历史行为（`MGPU_FLIP_QUEUE=1` 走 `flip_queue_win.cpp`），**零回归** |
| `auto` | 探测驱动级：可用 → `Driver`（上层启用上游 pacing）；不可用 → **`Software`（自动回退纯软件）** |
| `sw` | 强制软件级（FSR3） |
| `drv` | 强制驱动级（unlocker 前端；真正 metering 仍由上游实施） |
| `off` | 都不装 |

开启了 `MGPU_FLIP_METER`（非 `off`）就等价于"要 flip meter"，**不必再设** `MGPU_FLIP_QUEUE=1`
（`vrr_host_win.cpp` 里已做该等价）。

软件级专属旋钮（对应 FSR3 的 `FfxApiSwapchainFramePacingTuning`）：

| env | 默认 | 对应 FSR3 字段 |
|---|---|---|
| `MGPU_SW_VARIANCE` | `0.1` | `varianceFactor` |
| `MGPU_SW_SAFETY_NS` | `100000`（0.1 ms） | `safetyMarginInMs = 0.1` |
| `MGPU_SW_FIX_INTERVAL_NS` | 0（不冻结） | 无（我们的 E1/常数 T 形态） |

### 10.3 驱动级探测（`driver_available()`）

只做便宜、无副作用的判定（不建 D3D 设备）：
* `MGPU_FLIP_METER_DRIVER=1` → 强制可用（调试）
* NVIDIA + `nvapi64.dll!nvapi_QueryInterface` 可加载 → 可用
* AMD → 默认**不可用**（RX 6000 分支有 `AmdExtD3DCreateInterface` 入口但没有
  `IAmdExtFlipMeter`，该判断只能在建 D3D 设备后做；精确探测在 `amd_flip_meter_win.cpp`）
* 其它 → 不可用

### 10.4 当前状态

```
构建      : RC=0（mgpu_vrr_host / mgpu_consumer / mgpu_consumer_v3 全部通过）
单测      : mgpu_flip_meter_cadence_tests  pass=20 fail=0
env 接线  : MGPU_FLIP_METER=sw（且 MGPU_FLIP_QUEUE 未设）→ [host] pacing env: flip_queue=1 ✓
待验证    : 真机（需游戏在场景）——看 [fg] flip meter: AUTO -> ... / SW presenter live / sw pace: T=...
```

### 10.5 真机验收结果（2026-12-08）

**第一版失败**：把"睡到目标时刻"放在 `before_present()`（= XeFG presenter 线程 / 宿主主循环）里
⇒ 等待时间直接变成 `present` 时间 = **回压**（实测 loop `present=16.39ms`）。

**FSR3 的做法**（`FrameInterpolationSwapchainDX12.cpp:912-955`）：
```cpp
presenter->waitableObjectSemaphoreHandle = CreateSemaphore(0, latency, bufferCount, nullptr);  // 令牌桶
while (!shutdown) SignalObjectAndWait(semaphore, frameDoneEvent, INFINITE, false);
//                  ↑归还令牌            ↑等"又有一帧真的呈现了"
// 反压 = 令牌桶容量（maxFrameLatency）；pacing 的等待在独立 presenterThread(HIGHEST) 里 → 不进 app 路径
```

**修正**：软件级执行层改为**自建 meter 线程 + GPU fence gate**（算法层不变）：
```
presenting 线程：queue->Wait(gate, n)   ← GPU 侧等待，不占 CPU，立即 return
meter 线程    ：按 target 时刻 gate->Signal(n)
```

**真机（同场景 k=3）**
```
[fg] flip meter SW: FSR3 cadence + GPU gate (k=2, lead=500us, var=0.10 safety=0.100ms)
[host] loop: present=3.84 / 4.20 / 4.49ms   other=29.5~30.2   out_in=87.0 == out_acq=87.0
[host] flip queue: out=6657 interval=11.223ms late=0 held=1.194ms
[host] vhist p50=9850us spread=1.13 / 1.26 / 1.74
```

| | 旧 SW（CPU sleep） | **新 SW（GPU gate）** | legacy |
|---|---|---|---|
| loop `present` | 16.39 ms | **3.84–4.49 ms** | 6.08–7.84 ms |
| `out_in` == `out_acq` | 87.1 ✓ | 87.0 ✓ | 85.7 ✓ |
| `interval` | 9.7 ms（k 仍取 2，错） | **11.22 ms ✓** | 9.7 ms |
| `late` / `held` | 0 / — | **0 / 1.19 ms** | 0 / 0.02 ms |
| `vhist` spread | 1.19–1.91 | 1.13–1.74 | 1.15–1.32 |
| `rpp` | 1.17 | 1.17 | 1.17 |

**结论**：
1. 回压消除（`present` 降到三套里最低），`interval` 正确、`late=0`、`held≈1.2ms`（闸门真在工作）。
2. `rpp=1.17` 三套完全相同 ⇒ 仍来自"输出率 87Hz < 面板实际下限 ≈100Hz"，**与 meter 无关**。
3. 观察到的规律（聚合全部日志）：`rpp` 随输出率单调改善，只有 ≈120Hz（面板原生）时到 ~1.0。




---

## 11. 第三条 lane：OptiScaler 方案（2026-12-08）

搬运自 `third_party/OptiScaler-master/OptiScaler/framegen/flipmeter/`（ConstantRatePlan.h +
FlipMeterFollow.h + FlipMeterSwapChain.cpp 的 pacing 语义），**与 FSR3 / 驱动级同级、互不耦合**。

| 层 | 文件 | 说明 |
|---|---|---|
| 纯核 | `include/mgpu/runtime/flip_os_plan.h` | `PlanConstantRate`（相位累加绝对网格）+ `FlipOsFollow`（闭环 offset/shift） |
| 模块 | `src/fg/flip_meter_os_win.{h,cpp}` | 自建 meter 线程 + GPU fence gate；`present_end` 里用 `GetFrameStatistics`/`GetLastPresentCount` 喂 follow |
| 选择器 | `src/fg/flip_meter_win.cpp` | `MGPU_FLIP_METER=os` / `optiscaler` |
| 单测 | `tests/test_flip_os_plan.cpp` | 29 用例（相位连续性、抖动不改网格、follow 中位与 shift、兜底链） |

与 OptiScaler 原实现的差异（我们拿不到交换链所有权）：组的计划时刻是**内容时刻**，
呈现时刻 = `内容 + k·T`（一批流水延迟）；迟到记 `lateDebt` 并按 `period/32` 泄回（等价其 latency drain）。

**真机（k=3，同场景）**
```
[fg] flip meter: os -> optiscaler
[fg] flip meter OS: OptiScaler plan+follow (k=2, follow=0.75, maxShift=3.0ms)
[host] flip queue: out=2469 batch=787 interval=9.600ms late=0
[host] loop:  present=2.23 / 2.55ms   out_in=102.0 == out_acq=102.0
[host] rate:  in=35.1 out_decl=105.3 out_meas=35.0 flip=109.2Hz rpp=1.06 present=1.39/3.62
```

| lane | loop `present` | `rpp` | `interval` | `late` |
|---|---|---|---|---|
| legacy(unlocker) | 6.08–7.84 ms | 1.17 | 9.7 ms | 0 |
| software(fsr3) | 3.84–4.49 ms | 1.17 | 11.2 ms | 0 |
| **optiscaler** | **1.39–2.57 ms** | **1.04–1.10** | **9.6 ms** | 0 |

⇒ 三套里 **present 最低、rpp 最好**。`vhist spread` 1.37–1.93（hitch 样本抬高 max），
但 `rpp` 从 1.17 降到 1.04–1.10 说明**重复刷新明显减少**。

---

## 12. 控制器 lane 化 + 绝对 T 实验（2026-12-08）

### 12.1 为什么必须改

真机 `run_fmos.log`：`in` 从 34.9 抖到 38.2 时命中过供守卫，`k 3→2`，**之后永远回不去**
（`out` 恒为 `2×in`）。根因是我们自己的两处"仿 FSR3 控制器"在弱反压 lane 里**同样生效**：

```
[host] k budget: in=38.2 x k=3 = 115 > 114 (95% of refresh) -> clamping k
[host] k budget: k -> 2 (over-supply guard)          ← 只有降，没有升
```

### 12.2 改动（3 处）

| # | 位置 | 改动 |
|---|---|---|
1 | `xefg_pacing.h/.cpp` | 新增 `flip_meter_lane()`（0=off 1=fsr3 2=optiscaler 3=driver 4=legacy），让 host 能做 lane 感知 |
2 | `vrr_host_win.cpp` k budget | **FSR3 lane 直接不跑**（过供由 L1 栅栏吸收）；弱反压 lane 保留但加**滞回回升**（`in×k < 80%` 连续 20 窗 ⇒ 升一档，上限 = `MGPU_HOST_FG_K`） |
3 | `vrr_host_win.cpp` pace publish | **弱反压 lane 不发布上限**（`MGPU_HOST_PACE` 可强制覆盖）。发布 cap 会让 producer 限帧器把游戏钉成 `out/k` —— 这正是 FSR3 式反压的副作用，弱反压 lane 里必须去掉 |

### 12.3 待跑的决定性实验

```
MGPU_FLIP_METER=os
MGPU_OS_PERIOD_NS=8333333     # 绝对 120Hz 网格（= OptiScaler 的 SetTargetFps）
MGPU_K_BUDGET=0               # 隔离变量：先让 k 完全自由
```
判据：`interval` 恒 = 8.33ms（不再漂 9.9~16.4）、`rpp → ~1.0`、`present` 稳定 2ms 量级、k 不锁死。

> 这是判定 **B 路线（弱反压 + 绝对 T + 闭环）** 是否成立的唯一实验：
> 若成立，则"输入自由 + 抖动进深度 + 输出恒定"可以同时拿到，双卡与自研 k 决策才有意义。

---

## 13. S1：慢速率政策 + 绝对 T（2026-12-08）

### 13.1 实验判定（先做的那一步）

`MGPU_FLIP_METER=os` + `MGPU_OS_PERIOD_NS=8333333`（绝对 120Hz）+ `MGPU_K_BUDGET=0`：

```
[fg] flip meter OS: ... period=8.333ms
[host] flip queue: interval=8.333ms      (恒定，不再漂 9.9~16.4)
[host] loop: present=1.56ms  out_in=113.9 == out_acq=113.9  k=3
[host] rate: in=38.0 out=113.9 flip=115.8Hz rpp=1.01 present=1.35/3.61
```

⇒ **绝对 T 的机制成立**（`rpp 1.01`、`present 1.35ms`，三套里最好）。
同时 `k budget` 日志 0 条、k 全程 3（不再锁死）。

### 13.2 但硬编码 120Hz 是错的

同一轮里逐窗扫 `in`：

| in | out=3·in | 面板 flip | rpp |
|---|---|---|---|
26.7 | 80 | 93 | **1.24**（饥饿：网格要 120，供给只有 80） |
31–34 | 93–101 | 106–111 | 1.06–1.13 |
**38** | **114** | **115** | **1.01**（供给≈需求） |
42 | 126 | 107 | 1.08（超供） |

规律：`rpp ≈ flip/out`，只有 `out ≈ 面板率` 时 rpp→1。且 `out = min(k·in, 1/T)`。

### 13.3 S1 改动（`flip_meter_os_win.cpp`）

```
① 批间隔慢均值 inMeanNs（EMA 1/32）—— 只用来估供给，不直接当 T
② 速率政策（!periodFixed 时）：
     want = clamp(inMean/k, 1/VRR_max, 1/VRR_min)
     只在 500ms 节拍、越过 3% 死区时改，每次步长 ≤5%
③ latencyNs 恒 = k·T（随政策微调，绝不残留旧值）
④ MGPU_OS_PERIOD_NS 仍可钉死绝对 T（periodFixed ⇒ 政策完全不跑，= SetTargetFps）
```

⇒ 于是 `T` **在两次政策更新之间是绝对的**（网格稳定），长期则跟随供给（不饥饿也不超供）。
这正是"输入自由 + 抖动进深度 + 输出恒定"的控制器形态，也让 **k / 限帧重新成为速率设定点**。

### 13.4 待测

```
MGPU_FLIP_METER=os   MGPU_K_BUDGET=0      (不设 MGPU_OS_PERIOD_NS，让政策自己找 T)
```
判据：`interval` 大部分时间恒定、只在 `in` 均值漂 >3% 时小步调整；全域 `rpp ≤ 1.05`；`present ≤ 2ms`；`k` 稳定。

---

## 14. S3 + S4：落后即前移 / 条件限帧（2026-12-08，真机验证）

### 14.1 S3 两个 bug（都已修）

| bug | 现象 | 修法 |
|---|---|---|
`lateDebt` 记债慢还 | pacer 落后后永久滞欠 ⇒ GPU 闸门持续顶住 app（`present` 14~16ms、`acq<in`） | 落后即**整条网格前移**（`nextTick/planTicks += slip`），与上游/FSR3 的"错过槽位就从那里继续"一致 |
`GetFrameStatistics` 每帧调 | 它**阻塞**到下一次显示统计 ⇒ 给 present 加 ~1.5 帧 | 节流到 ~50ms 一次；`GetLastPresentCount` 仍每帧（便宜） |

修后供给带内（`in≈33–35`）：`present=1.34–1.74ms`、`rpp=1.04–1.09`、`out_in==out_acq`。

### 14.2 S4 条件限帧（已实现）

```
弱反压 lane（os / legacy / driver）：
  k·in > VRR_max·0.97  → 发布 cap（set_fixed(k)，生产端按 refresh/k 限帧）
  否则                  → set_pace_free()（发布 k=1 = 生产者自由）
  滞回：进 ON >97%，退 OFF <93% 且保持 ≥1s（无滞回时实测每 50ms 抖一次）
强反压 lane（fsr3）：保持原样（它自己用栅栏拉慢游戏）
```

真机：
```
[host] pace cap: OFF (input free)  (in=36.9 x k=3 = 111 vs 120 Hz)
[host] pace cap: ON  (over-supply) (in=38.9 x k=3 = 117 vs 120 Hz)   ← 只在物理呈现不了时
[host] rate: in=37.3 out=112.0 flip=114.0Hz rpp=1.02 present=6.06/15.27
```

### 14.3 T 政策阻尼

`inMean` EMA 1/32 → **1/64**；更新节拍 500ms → **1s**；死区 3% → **5%**（真机实测 3% 时
`T policy` 在 8.75↔9.65ms 之间 ±0.3ms 振荡，5% 后 27s 内只调整 4 次）。

### 14.4 仍存在的一个问题（下一步）

`present` 在 **1.4ms ↔ 8ms** 之间双峰。已排除：深度（`MGPU_OS_LATENCY_NS` 19ms 无改善）、
`GetFrameStatistics`（节流到 50ms 无改善）。最可能是 **XeFG 自己的 frame-latency waitable
在 native Present 里等待**：我们的 GPU 闸门推迟了 retire，于是它的等待被拉长。
方向：**提前放行闸门**（`target − lead`，`lead` ≥ 队列延迟）或对"早到的帧"不挂闸门，
让闸门永不出现在关键路径上。

### 14.5 更正：闸门**不在**关键路径上（2026-12-08，已用实验否证）

§14.4 的假设（XnFG 的 frame-latency waitable 被闸门拉长）**是错的**。诊断实验：
`MGPU_OS_NOGATE=1`（完全不挂闸门，立即 Signal，纯直通）

```
[host] loop: present=2.45 / 6.17 / 8.84ms        ← 不挂闸门仍然这个量级
[host] rate: out=119.8 flip=115.8Hz rpp=1.00 present=2.56/4.12
累计窗口: out≈90~105 时 present≈10.7~14.2ms
```

⇒ `present` 与**闸门无关**，它是 XeFG native Present 的固有成本，**随负载（out/面板率）变化**。
之前看到的 "1.34ms vs 8ms 双峰" 是拿**不同场景/不同 out** 的窗口直接对比造成的假象。

**结论：present 不是一个可调杠杆，不必再优化。**

### 14.6 当前 os lane 的最终形态（已验证）

```
T        : 绝对（政策给出，1s 节拍 / 5% 死区 / ≤5% 步长；MGPU_OS_PERIOD_NS 可钉死）
执行     : GPU fence gate（meter 线程按 target 放行，presenting 线程不阻塞）
落后处理 : 整条网格前移（不记债）
相位     : FlipOsFollow（GetFrameStatistics 50ms 采样）
反压     : 弱 —— 仅在 k·in > VRR_max·97% 时发布 cap（滞回 97/93 + ≥1s 驻留），否则 k=1 = 自由
```

真机：`rpp = 1.00~1.04`、`out = k·in`、`out_acq == out_in`、输入自由、k 不再被锁死。

---

## 15. FSR3 路线的动态 k 选档（2026-12-08）

### 15.1 数学依据

FSR3 把输入压到下确界 `in_conv`，于是 `out = k·in_conv`，**k 是唯一剩下的能"用满面板"的自由度**：

```
k* = clamp( floor(C·0.97 / in_conv), 2, 4 ),   in_conv = out/k = (1e9/interval_ns)/k
```

本场景 `in_conv≈29` ⇒ `k*=4` ⇒ `out=116`（饱和）；我们原来的 `k=3` ⇒ `out=87` ⇒ **白扔 33Hz**（就是 `rpp≈1.17` 的来源）。

### 15.2 实现（`vrr_host_win.cpp`，`MGPU_K_GEAR` 默认开，仅 fsr3 lane）

```
护栏①  只升不降：超供时 fsr3 的栅栏会自己把输入压到 C/k；降 k 只会白扔一半面板
        （真机实测：k 3→2 后 out 124→71、rpp 1.15）
护栏②  升档只在 out < C·0.90（确有面板余量）时
护栏③  驻留 ≥2s，每次 ±1 档
护栏④  热身门：fqs.outputs < 300 时只刷基准时刻（真机：t≈0 用假 in_conv=43.9Hz 把 k 3→2，管线崩）
```

已验证：`in≈35` 时 `k*=3`（与现值相同 ⇒ 不动作，`rpp` 1.05、`present` 1.4ms）。

### 15.3 阻塞项（**未解决**）

在 fsr3(sw) lane 上做 `k=2` 起步的升档验证时，发现 **sw lane 的 meter 线程会早停**：

```
[host] flip queue: live=1 out=49 batch=10 refuse=0 ... wd=0 interval=11.587ms
                   ↑ 连续 61 个窗口冻在 49    ↑ 看门狗**没**触发
```

排查记录（已排除）：
- `failed.store(true)` 两处（看门狗 / Wait 失败）→ 已改成"只记数"
- 看门狗 `ReleaseAll()` 的 `exited` 锁存 → 已改成放行后重新武装（非锁存）
- 结果仍冻在 39~49，且 `wd=0` ⇒ 线程是**卡在某次等待里**，不是被停用

⇒ **sw lane 存在一个未定位的等待死锁**；os lane 同类问题早已用"网格前移 + 非锁存"修掉，
   sw lane 还没移植这套纪律。

### 15.4 结论 / 下一步

1. **k 选档的数学与实现都成立**（护栏齐备），但它依赖 flip meter 的 `interval_ns` 健康；
   sw lane 一冻，`in_conv` 就失效 ⇒ 升档路径无法在该 lane 上验证。
2. 二选一：
   - **(a)** 把 os lane 的"滑移+非锁存"纪律移植到 sw lane，再验证升档；
   - **(b)** 放弃 sw lane，把"FSR3 语义"（栅栏式反压 + 固定 k）直接在 os lane 上做成一个模式开关。
3. 无论哪条，**os lane 目前是唯一被证明稳定的实现**（out 单调增长、rpp 1.00–1.04、无死锁）。

---

## 16. cap 的 AIMD 能力跟踪（2026-12-08，模块已单测通过）

### 16.1 为什么不能用"周期性全量放开采样"

放开 0.5s / 每 10s（占空比 5%），本场景 `in_free` 35–42、`C=120`、`k=4`：

| 期间 | out=k·in | 超供 | 实测后果 |
|---|---|---|---|
放开中 | 140 | +17% | `present`→20ms 量级 |
放开峰值 | 168 | +40% | `present` 24–40ms、DXGI 静默丢帧 |
放开后 | 113 | 0 | 队列需 1–2s 排空 |

⇒ **≈15% 的时间在超供丢帧**（正是我们要消除的现象）。**不可接受。**

### 16.2 根因：k 的粒度太粗（33%），能力跟踪应放在 cap（连续量）上

```
cap = C·η/k,  k ∈ {3,4}  ⇒  cap ∈ {37.6, 28.2}  ⇒  步长 33%
```

### 16.3 方案：cap 的 AIMD 小步探针（`include/mgpu/runtime/cap_aimd.h`）

```
只在 cap **正在绑定**（in ≥ cap·0.98，说明确有余量）时才探
探针 = cap×1.05，持续 0.5s，周期 10s      ⇒ 最坏丢 ~3 帧 = 0.25% 占空比
跟上（in ≥ probe·0.98）   ⇒ 保留（累进爬升）
跟不上                     ⇒ 回退 ×0.97，并把该实测记为能力下界 L
不绑定（in < cap·0.98）    ⇒ cap **完全不动**，只报 pinned=false（交给 k 决策处理欠供）
```

对 FSR3 棘轮的补全：**非对称**——`L` 快跟（未绑定即采），`cap` 只在有证据时慢升。

### 16.4 单测（`tests/test_cap_aimd.cpp`，**76/76 通过**）

| 用例 | 验证的行为 |
|---|---|
① `probe_grows_when_pinned` | 有余量时每 10s +5%，累积 2 次以上，且不越过能力 |
② `probe_backs_off_when_not_following` | cap 卡在能力边缘时探针落空 ⇒ 回退 |
②b `no_probe_when_no_headroom` | 能力远低于 cap ⇒ **不探**、cap 不动、全程报欠供、L 收敛 |
③ `cap_stable_when_not_binding` | 不绑定时 cap **一次都不动**（稳定期零扰动） |
④ `clamp` | 20–200Hz 钳制 |
⑤ `probe_takes_effect_immediately` | 探针窗口内 cap 立刻抬（探针本身就是采样） |
⑥ `no_immediate_retry` | 失败后 10s 内不重试 |

全套相关单测：cap_aimd 76 / flip_os_plan 29 / cadence 20 / buffer_clock 88 / flip_batch 35 /
 paging_governor 56 / credit_gate 90 —— **全绿**。

### 16.5 下一步（接线）

```
每统计窗口：  auto o = capAimd.OnWindow(now_ns, in_hz);
              if (o.cap_hz != last) publish(cap = 1e9/o.cap_hz, k, state=Run)
              if (!o.pinned) → 欠供信号，交给 k 决策（k+1，若 k<k_max）
              if (o.grew/shrank) → 记录 Δcap / Δpresent 供事后核对
```
预期：`out` 收敛到 `C·η±2%`，探针窗口 `present` 尖峰 ≤2×p50，超供窗口占比 ≤1%。

### 16.6 接线（已完成，等真机验证）

`vrr_host_win.cpp` 的固定档发布点（`MGPU_CAP_AIMD=1` 灰度，默认关）：

```cpp
uint64_t per = fq / c_max_hz;                       // 原值（= 面板周期）
if (capAimdOn && weak_lane && !k_auto && fg_k>=2) {
    const auto ao = s_capAimd.OnWindow(now_ns, in_hz_now);   // in_hz_now = 1000/iv_median
    日志："[host] cap aimd: <cap> Hz[ [probe]] [ backoff| grow] (in= L= U= pin=)"
    per = fq / (ao.cap_hz * fg_k);                  // ★ 用 AIMD 的 cap 覆盖发布周期
}
h.ctl.set_clock(per, qpc);  ...  publish(cap, k, state=Run)
```

即 `cap_hz = 1/(per × k)`，producer 侧据此把游戏限到 `cap_hz`。

**验证状态**：
```
构建      RC=0；bin == build（md5 efb3eafe…）
二进制    strings 命中 "cap aimd" / "MGPU_CAP_AIMD" ✓
冒烟      带 MGPU_CAP_AIMD=1 启动到 flip queue ready，无崩溃 ✓
单测      cap_aimd 76/76 ✓
待真机    需要游戏在场景：看 [host] cap aimd 序列 + out 是否收敛到 C·η
```

### 16.7 真机结果（2026-12-08，`MGPU_CAP_AIMD=1`，72 窗口）

```
cap aimd 只触发 2 次（都是 probe 失败 → 纯回退 37.6，无衰减）✓
窗口=72  rpp_avg=1.056  present_avg=11.36ms  out_avg=103.8  (rpp≤1.03 占 43%)
典型窗口: in=38.8 out=116.4 flip=116.4 rpp=1.01 present=10.60
          in=36.0 out=108.1 flip=115.9 rpp=1.01 present=11.72
```

**对比（同场景，k=3）**：`rpp` 从 fsr3/legacy 的 **1.17 → 1.056**（43% 窗口 ≤1.03）。

**但 `out_avg=103.8` 只是目标的 92%**，原因清楚：`in_avg=34.6 < cap=37.6`
⇒ cap 根本没绑定 ⇒ 欠供 ⇒ 此时正确动作是 **k=4 + cap 降到 28.2**（out=4×28.2=112.8）。
这正是还没接线的 **k 选档**，`cap_aimd` 已经把它需要的信号（`pinned=false`）报出来了。

### 16.8 修掉的两个真机 bug（本轮）

| bug | 现象 | 修法 |
|---|---|---|
探针失败额外 −3% | cap 每窗螺旋下滑 `36.5→35.4→34.3…`，`out` 被自己压死 | **只回退到探针前，不衰减** |
探针重试太频繁 | 每 10s 都探、每次几乎必失败 | 失败 ⇒ 间隔**指数退避**（×2，≤64s），成功复位 |

新增单测 `test_repeated_failure_no_decay`（200s 连续失败，cap 不得下降）⇒ cap_aimd **79/79**。
