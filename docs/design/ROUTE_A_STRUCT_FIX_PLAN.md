# 路线 A 结构修复规划：关键路径 / 容量预算 / 闭环

日期：2026-12-08　状态：**已定方案，待落地**
基线：`ROUTE_A_MFG_NATIVE_COMPAT_PLAN.md`（M0–M5 已落地并真机验证）+ 4 轮真机 96c 日志
真机：RX 6750 GRE 12GB + 4K/HDR10（`3840x2160 R10G10B10A2 + PQ`），Cyberpunk 2077

> **一句话**：问题不在"谁做 pacing"，而在 **pacing 的深度目标被喂回了我们的循环周期**。
> 宿主的关键路径必须与显示节奏**解耦** —— 我们自研 flip meter 本来就是这么做的，
> M2 接上游 flip queue 时把这个性质弄丢了（把 `present` 从"只 handoff"变成了"要等链"）。

---

## 0. 结论速览

| | 内容 |
|---|---|
**根因（4 个结构缺陷）** | D1 链预算与深度目标量纲不对齐；D2 在飞上限 < 自己要求的深度；D3 关键路径 = `prep + present` 串行；D4 VRR 判据用 `present_p50` 当"面板跟随证据"，门控后失效 |
**正反馈公式** | `T = prep + max(0, D − allowance)`，`D ≈ T` ⟹ 增益 ≥1 时塌陷到低吞吐 |
**为什么 k=2 活、k=4 死** | `present_p50 ≈ (k−1)×vblank`：k=2 时 B≈2.6ms（增益<1）；k=4 时 B≈24.3ms（增益>1） |
**落地项** | S0 观测先行 → S1 容量对齐（**当天可验**）→ S2 prep 提前一批（真结构）→ S3 判据与 k 预算 → S4 解耦兜底 |
**集成形态 α/β** | α=完整上游（靠 S1+S2 给它空间）；β=混合（`SetFlipQueue(false)` + 自研 gate，上游只当大脑/仪表）。**S1 的结果决定走哪条**（见 §2.7） |
**立即验证** | `MGPU_NATIVE_BUFFERS=16`（一条 env，检验 D1/D2） |

---

## 1. 现象与真机数据（4 轮 96c，上游已接管、buffers=8）

| 轮 | in | k | pres | cap | acq | flip | out_decl | `present_p50` | `production_p50` | `target` | `coupled_full` | `deep` | vper | 现象 |
|---|---|---|---|---|---|---|---|---|---|---|---|---|---|---|
A | 57.9 | 2 | 58 | 58 | 58 | **115.8** | 115.8 | **2.58ms** | 13.7 | 16~27 | 89% | 0 | 8626us(116Hz) | ✅ 平稳 |
B | 33~37 | 3 | 31~33 | 36~39 | 31~33 | 95~100 | 98~111 | **13.7ms** | 50.0 | 55~62 | ~100% | 0 | 9.9~11.0ms | ⚠️ 开始滑 |
C | 27~30 | 4 | **20** | **30** | **20** | **86.5** | 115 | **24.3ms** | **68.7** | **76** | **100%** | **5** | 11122us(90Hz) | ❌ 塌陷 + 闪 |

### 1.1 三条把一切串起来的实测关系

**(1) 没有"输出短交"，是"输入被我们顶下去"**

```
轮 C：pres=20, outputs=4  →  20×4 = 80  ≈  flip 86.5      ✅ 输出=我们 handoff 的量
      acq=20  <  cap=30                                    ← producer 的 credit 在等我们消费
      out_decl = in×k = 28.8×4 = 115                        ← 分子用的是**抓帧率**，不是 acq
```
> `out_decl` 拿 `in`（抓帧率）算，所以显示成"短交 28%"。**那个读数是假的**，
> 真值是"我们每秒只走得动 20 个循环"。

**(2) `present_p50 ≈ (k−1) × vblank`**

| k | 实测 `present_p50` | (k−1)×8.3ms |
|---|---|---|
2 | 2.58 ms | 8.3（相位恰好对齐，好于模型） |
3 | 13.7 ms | 16.6 |
4 | **24.3 ms** | **24.9** ✅ |

**(3) `production_p50` 跟着循环周期走，目标深度再跟着它走**

```
轮 A: 1/pres = 17.2ms  →  production_p50 13.7  →  target 16~27  <  链 68ms  ✅
轮 C: 1/pres = 50.0ms  →  production_p50 68.7  →  target 76     >  链 68ms  ❌
```

---

## 2. 四个结构缺陷

### D1（容量）：链预算与深度目标量纲不对齐

- 上游的深度目标以**毫秒**为单位：`target = production_p90 + 2ms`，**随我们的循环周期缩放**
- 我们的链预算是**槽 × vblank** 的固定值：8 × 8.5ms = **68ms**
- 当 `target > 68ms` 时目标**不可达** → `coupled_full = 100%` → 永久饱和 → 每次 handoff 都被反压

```
轮 C：target 76ms > 链 68ms   → coupled_full = 507/507
轮 A：target ≤ 27ms < 链 68ms → coupled_full = 89%（不饱和）
```

### D2（在飞预算）：上游给的在飞上限小于它自己要的深度

```
[mfg] flip_queue_owner  "buffers":8, "max_latency":3   ← 注册时
flip_queue_stats        "max_latency":5                ← k=4 时 = outputs+1
                        "target_ms":76, "latency_ms":70.8
```

- 在飞上限 = `outputs + 1` = 5 槽（42.5ms）
- 它自己要的深度 = 76ms（**≈9 槽**）
- **5 < 9 → 结构上不可能满足** → 必然阻塞

对照 **我们自研路径**：`[fg] flip queue: chain latency base=1 capacity=7` 并**按批抬到 7**
（= `buffers−1`，不是 `outputs+1`）。所以自研那条路的在飞预算更大、阻塞更少。

### D3（关键路径）：`GPU 完成等待` 与 `显示 slot 等待` 串行 —— **2026-12-08 S0 实测修正**

**S0 实测（k=4，`[host] loop` 每秒窗口）：**

```
period=51.25ms  prep=0.22  submit=0.09  present=25.67  other=25.28
```

**这推翻了本节原来的推断**（原文写 "prep 15~26ms 是 vblank 的 2~3 倍，且与 present 串行"）：

| 段 | 实测 | 含义 |
|---|---|---|
`prep` | **0.22 ms** | 颜色转换 / MV-Depth upscale 的 **CPU 提交几乎不耗时**（都在 `q_prep` 上异步） |
`submit` | **0.09 ms** | tag / 列表关闭 / `Wait` 入队 —— 也可忽略 |
`present` | **25.67 ms** | `fg.present()` 被链/gate 反压（D1/D2 的结果） |
`other` | **25.28 ms** | **取帧 + 循环顶部「单 allocator 等上一批 GPU 完成」**（`WaitForSingleObject(h.ev,100)`）+ pacer |

**真正的结构问题在于 `present` 与 `other` 是串行的：**

```
loop = present(25.7ms) + other(25.3ms) = 51ms   ⟹ 19.5 批/秒
若两者重叠 → max(25.7, 25.3) ≈ 26ms            ⟹ 38 批/秒 ≈ 输入率（37fps）✅
```

也就是说：**GPU 侧的处理（XeFG 生成整批 + prep）与显示侧的 slot 等待本来可以并行，但被
"单 allocator 必须先等上一批 GPU 完成"这条约束串起来了。**

> 原 D3 结论作废的部分：「prep 是一个 vblank 的 2~3 倍」❌（实测 0.22ms）。
> 保留下来的部分：「关键路径上存在与显示节奏**串行**的等待」✅，但那个等待是 **GPU 完成**，不是 CPU。

反推每迭代的分解（`1/pres = prep + present_block`）：

| 轮 | `1/pres` | `present_p50` | 推出 `prep` |
|---|---|---|---|
A | 17.2 ms | 2.58 | **≈14.6 ms** |
C | 50.0 ms | 24.3 | **≈25.7 ms** |

`prep`（颜色转换 + MV/Depth upscale 提交 + tag）是 **15~26ms**，而一个 vblank 只有 **8.3ms**，
即 **prep 是一个 vblank 的 2~3 倍**，而且它和 `present` 在同一个线程、同一次迭代里串行。

> 注意：我们**本来就有**"把工作移出关键路径"的设计 —— `prefetch` 双池 + 双 upscale，
> 注释写的就是"上一帧 Present 的空窗里把下一槽拷进 pool"（v3 §27.10）。
> 但颜色转换与 upscale 的**提交**仍在当前迭代、在 `Present` 之前，所以这条性质只落到了一半。

### D4（判据）：VRR 状态机把 `present_p50` 当"面板跟随证据"

`include/mgpu/runtime/vrr_host.h`：

```cpp
bool fast = (present_p50_ms < cfg_.present_active_ms);   // 3.0ms
bool slow = (present_p50_ms > cfg_.present_fixed_ms);    // 6.0ms
r.flip_vrr = equal && !pinned;   // equal: |flip − out_decl| ≤ 10%
```

这套判据诞生于"**没有人 gate Present**"的年代：那时 `present_p50 < 3ms` ⇔ 面板在跟。
但 flip queue 一接管，`present_p50` 就变成"gate 让我们等多久"，**必然 >3ms**。

结果两条证据同时失效：

| 判据 | 轮 A(k=2) | 轮 C(k=4) |
|---|---|---|
弱证据 | 2.58ms < 3 → fast | 24.3ms > 6 → **slow** |
强证据 | flip 115.8 == out_decl → **equal** | 86.5 vs 115（分母错） → **不 equal** |
结论 | `active` ✅ | `novrr` ❌（而 `vper=11.1ms` 证明**面板其实在跟随**） |

> D4 的后果不只是"报表难看"：`novrr` 会触发 `mode → Immediate`，
> 而 96c 用 `MGPU_VRR_PRESENT=3` 强压 immediate 才没出现模式抖动；**换成 96 就会来回切 → 闪**。

### 2.5 正反馈数学（为什么"越慢越慢"）

```
T          = prep + B                      循环周期
B          ≈ max(0, D − allowance) × vblank    Present 被链反压
D          = production_p90 + 2ms ≈ T          上游按我们的周期算深度
⟹ T = prep + max(0, T − allowance)
```

- **稳定条件**：`prep + allowance_error ≤ 链预算` 且 `allowance_slots ≥ D_slots`
- **不稳定**（增益 ≥1）：`present_p50 ≈ (k−1)×vblank` 进入 `T`，`T` 又抬高 `D`，`D` 抬高 `B`
- **k 越大越糟**：`B ≈ (k−1)×vblank` 强行把 `T` 抬到 `≥ k×vblank`，正好等于"填满刷新"的那个点，
  于是 `1/in` 只剩 `(k−1)` 槽的余量，而 `prep` 却要吃掉 2~3 个槽

**这就是"FG 输入到达太慢"的真正机制**：不是 producer 慢，是宿主循环被自己的 `present` 拖住，
credit 闭环把 producer 一起拖慢。

---

### 2.6 历史证据：自研 gate + 我们自己的异步结构 = 观感巨幅提升

`logs/repro_flipq.log`（路线 A 之前，自研 flip queue，`buffers=4 / capacity=3`）：

```
[fg] flip queue live (buffers=4, first-output ungated)
[fg] flip queue: chain latency base=1 capacity=3 (idlelatency.1)
[host] P29 mode=2 in=33.2 out_decl=99.5 out=102 dup=66 gap=34 ip=1.28/32.48/33.81 ...
[host] flip queue: live=1 out=1919 batch=640 refuse=0 ready_to=0 late=179 deep=0 wd=0
```

**看两件事**：

1. `out=102~105` 贴住 `in×k`，`refuse=0/wd=0/ready_to=0` → **gate 机制本身是对的**
2. `ip p50 = 1.28ms`、`dup=66 gap=34` → 这些是 **CPU 侧提交间隔**，不是上屏间隔。
   在"gate 在 GPU 队列上、CPU 连排几张"的形态下，**CPU 侧 dup/gap 完全失真**

所以当时的现象是：**报表难看，观感大幅提升** —— 眼睛是对的，指标测错了对象。
（这也是为什么现在必须用**显示侧**指标：上游 `flip_queue_stats` / pacediag，而不是我们的 CPU 侧 dup/gap。）

**从那次胜利里能抽出三条不变式**（正确集成形态必须全部保住）：

| 不变式 | 含义 | 完整套用上游时被谁破坏 |
|---|---|---|
**I1** | 关键路径只做 handoff（`present` 不承担显示时序） | **D3/D1**：深度 → 链占用 → `present` 反压 |
**I2** | 上屏顺序由 GPU 队列决定（CPU 不为显示睡） | 保住了（上游也是 GPU gate） |
**I3** | 用**显示侧**指标判定 | 我们还在看 CPU 侧 `dup/gap`（D4 的同类错误） |

> 结论校正：**不是"flip queue 不好"，而是"完整套用把 I1 弄丢了"。**
> 正确集成 = 保住 I1/I2/I3，同时尽量多拿上游的能力。

---

### 2.7 正确的集成形态：α / β 两条，和决策点

上游能提供的能力，可以按"是否碰我们的关键路径"切开：

| 能力 | 碰关键路径？ | 说明 |
|---|---|---|
`Install` + 三站点 + 批识别（`index/outputs/presented`） | ❌ 只读 | **这是自研 gate 最弱的一环**（我们靠 burst+index 猜） |
`Register(owner)` → presenter/native chain/队列解析 | ❌ 只读 | 自研路径只能从 proxy 反推 |
`SetPacingDiagnostics` / `flip_queue_stats` / `OutputPresents` / `VsyncRefreshNs` | ❌ 只读 | 唯一的**显示侧**真值来源 |
`SetFlipQueue(true)` 的**深度控制器** | ✅ **会** | 深度 → 链占用 → `present` 反压（D1/D2/D3） |
`SetLatencyPacing` 的 sleep 搬迁 | ⚠️ 间接 | `take>0` 时会把 `present` 的等待搬到我们的 sleep 点 |

于是只有两条自洽的集成形态：

**α（完整上游）**：全部保留，但必须**给它足够的空间与及时的生产**
```
S1 容量（buffers≥2k+4、max_latency=buffers-1） + S2 prep 提前一批
→ 深度目标塌回 (1/in + 2ms) → present 不再被反压 → I1 自动恢复
```
优点：100% 可追上游；缺点：依赖 S1+S2 都做对。

**β（混合：上游当大脑与仪表，我们当手）**

⚠ **2026-12-08 修正**：β 的正确实现**不是** `SetFlipQueue(false)` —— 因为 `Install` 本身就会
装 native Present + native Pace 两个 hook（含 `deadline_hook`），而我们自研 gate 走的是
**thunk(0x25C0) takeover**，两套 hook 并存正是计划里明令禁止的"双门控"。

所以 β 只有两种自洽写法：

| 写法 | 做法 | 取舍 |
|---|---|---|
**β-now（立即可验，无需改代码）** | `MGPU_XEFG_PACING=self` → `pacing_want_upstream=false` → **完全不 Install / 不 Register**，只用我们自研 thunk takeover + 自研 gate | 立刻拿回 I1；**失去上游三站点批识别与 pacediag** |
**β-lite（要写代码）** | 上游 `Install` 但**永不 Register**（无 owner 时其 hook 只是 pass-through），我们的 thunk takeover 仍负责执行 | 保留上游的静态分析与日志，但仍无批识别（批识别需要 owner） |

```
β-now:  MGPU_XEFG_PACING=self  (+ MGPU_FLIP_QUEUE=1)
        → 自研 flip_queue_win.cpp + flip_buffer_clock 执行上屏节奏
        → 上游完全不介入（不装 hook，无双门控）
```

**预期收益（用 S0 实测算）**
```
现在（α）：loop = present(25.7) + other(25.3) = 51.0ms → 19.5 批/s → out 78/s
β-now：   loop ≈ 3.0 + 25.3            = 28.3ms → 35.3 批/s → out 106~140/s
```
**β 只解掉 `present` 那 25.7ms；`other` 那 25.3ms（单 allocator 等上一批 GPU）仍然在**
→ 所以 **β 与 S2 是配套的，不是二选一**；两者都做才回到 `≈1/in`。

优点：I1 立刻成立（`present` 回到 2~3ms）；**还补上了自研 gate 的短板**（批首不再靠猜）。
缺点：上屏节奏的执行器是我们自己的代码；上游升级时要同步的接口更多一点。

**决策点（数据驱动，一次实验定性）**
```
先做 S1（1 天，可回退）
  → k=4 下 coupled_full < 20% 且 present_p50 < 4ms ？
      是 → 走 α（再做 S2 收尾）
      否 → 走 β（立刻拿到 I1，然后再决定要不要长期回到 α）
```
两者**不互斥**：β 可以当"止血 + 基线"，α 作为目标形态逐步逼近。

---

## 3. 目标结构：关键路径只做 handoff

```
                  ┌──────── 关键路径（CPU，目标 ≤ 1 vblank = 8.3ms）────────┐
[producer] → [capture] → [取帧 + 提交 prep(N)] → [Wait(prep_fence N)] → [tag + Present(N)] → 返回
                                │                                              │
                                ↓ 异步（GPU 队列）                              ↓
                  prep(N+1) 的 CPU 提交 ←── 在 present(N) 等待期间完成 ─────────┘
                                ↓
                        [XeFG 批] → [gate / meter]（GPU 侧排队，CPU 不等）→ [面板]
```

**关键性质（也是验收的本质）**

1. `present()` 的耗时与"显示节奏"**无关**（只等链空槽，不等 slot 相位）
2. 每迭代 CPU 时间**不随 k 线性增长**（prep 提前一批后，k 只影响 GPU 侧槽位分配）
3. 深度目标 `D` 稳定在 `1/in + 2ms` 量级，**不再随 T 自我放大**

**关键路径预算表**

| 段 | 现在（轮 C） | 目标 |
|---|---|---|
取帧 + 提交 prep(N) | ~25.7 ms | **≤ 4 ms**（只排命令） |
`Wait(prep_fence)` | 含在上面 | **≤ 2 ms**（上一批已算完） |
`tag + Present` | 24.3 ms（被链反压） | **≤ 2 ms**（链有余量 + 在飞上限够） |
合计 `T` | 50 ms（20Hz） | **≤ 1/in + 2ms**（29fps → ≤ 36ms） |

---

## 4. 落地方案（S0 → S4，每步可单独回退）

### S0 观测先行（0.5 天，**必须先做**）— ✅ 已落地（2026-12-08）

**做了什么**（实际实现与最初设计的偏差已标注）

1. 主循环四段 QPC 计时，每秒汇总一行：
   ```
   [host] loop: n=.. period=..ms prep=.. submit=.. present=.. other=.. (sum=..) -> ../s | k=.. out_in=.. out_acq=..
   ```
   - `period` = 相邻两次 Present 入口之差（≈ 循环周期 = 1/pres，**不需要 loop-top 时间戳**）
   - `prep` = prep 的 CPU 提交（含 prep 分配器自旋等待）
   - `submit` = prep 提交后到 Present 之前（tag / 列表 / `Wait` 入队）
   - `present` = `fg.present()` 的墙钟（**显示反压全部落在这里**）
   - `other` = `period − 其余三者`（取帧 / producer fence / 遥测）
2. **`out_acq`**：`out_acq = acq × k`（`acq` = 实际取帧率）× 与 `out_in = in × k` 并列打印 ——
   直接把"假短交"消灭（轮 C 的 `out_decl=115` vs 实际 `out_acq=80` 一眼可见）。
3. ~~`[host] handoff: inflight≈..`~~ **未做**：`inflight` 没有可观测来源（上游不暴露），
   改由 S1 的 `[mfg] chain budget` 提供"链预算 / 在飞上限"这两个一等量。

**为什么**：原来 `prep` 只能反推（15~26ms 是两个数相减），必须直接量；否则 S2 的收益无法验证。
**验收**：`sum ≈ period`（误差 <5%）；k=2/3/4 各跑一次能看出 prep 是"CPU 提交重"还是"等 fence"。
**回退**：纯日志。

---

### S1 容量对齐（1 天，**当天可验证 D1/D2**）— ✅ 已落地（2026-12-08）

**做了什么**

1. `buffers = clamp(2k+4, 8, 16)`，k 来自宿主新增的 `XessFgInitDesc::preferred_outputs`
   （= `MGPU_HOST_FG_K` 或 auto 的 kmax=4）。k=2→8、k=3→10、k=4→12。
   **只在"会走上游 flip queue"时生效**（`flip_queue && !pacing_self`）——
   96/96b 这类没有 flip queue 的路径**链深与 maxlat 完全不变**。
2. 后端 `max_latency` 初值 `1` → **`chain_bufs-1`**（`MGPU_FG_MAXLAT` 区间放宽到 `1..16`）；
   当 scope 关掉时 `chain_bufs=0` → 仍是旧的 `maxlat=1`。
3. 新增 `[mfg] chain budget: buffers=.. vblank=..ms(..Hz nominal) budget=..ms maxlat=..`
   （+ `target depth must be <= budget/2`），另有一行 `[host] chain k-max=..`。

**为什么**：D1/D2 是纯配比问题，不改循环就能验证。
**验收**（k=4 @ in≈29）
- `coupled_full` 100% → **< 20%**；`present_p50` 24.3ms → **< 4ms**
- `acq ≈ cap`（不再被顶）；`flip ≈ out_acq`
- `deep ≤ 1`、`deep_refused = 0`
**回退**：`MGPU_NATIVE_BUFFERS=0`（关 scope）或 `MGPU_FG_MAXLAT=1`（回到旧 maxlat）

---

### S2 解耦「GPU 完成」与「显示 slot」（2~3 天，**真正的结构修复**）— ⚠ 按 S0 实测重写

**S0 实测给出的真相**（见 D3）：`prep`=0.22ms、`submit`=0.09ms 都可忽略；
真正的 51ms = **`present`(25.7ms，gate 反压) + `other`(25.3ms，单 allocator 等上一批 GPU)** 串行。

**所以 S2 的目标不是"加速 prep"，而是让这两段重叠：**

```
现在：  [等上一批 GPU 完成 25.3ms] → prep(0.2) → [present: 等 slot 25.7ms] → 下一轮
目标：  [present: 等 slot 25.7ms] 期间，GPU 同时在算下一批；
        等到下一轮时 GPU 已完成 → 只需 prep(0.2) + present
        ⟹ loop = max(GPU 25.3, slot 25.7) ≈ 26ms  ⟹ 38 批/秒（≈ 输入率）
```

**要做的事（按风险从小到大）**

1. **allocator 多缓冲化**（核心）：现在 `h.alloc` 是单缓冲，循环顶部必须
   `WaitForSingleObject(h.ev, 100)` 等上一批 GPU 跑完才能 `Reset()`。
   改成 `alloc[2..3]` + 每批 fence（`h.fval` 按索引），循环顶部只等 **N-2** 那一批，
   于是"等 GPU"这一段从关键路径上消失。
2. **prep 先于 present 提交**：把 `q_prep` 的 `ExecuteCommandLists + Signal` 移到
   `fg.present(N)` **之前**（目前已经在 present 之前，需确认前移到"上一轮 present 之后"）。
   这样 gate 等待期间 GPU 有活干。
3. **`tag` 保持在关键路径**（只依赖资源句柄，不等 GPU）。
4. **1X（FG 关）路径保持不变**（1:1 时不需要流水）。

> 原 S2 写的"把 prep 的 CPU 提交提前一批"**优先级下降**（实测 CPU 只有 0.2ms），
> 但"批 N+2 复用槽位前先等 `prep_done[N]`"这条门控规则仍然需要（多缓冲 allocator 的配套）。

**为什么**：D3 —— 串行的两段各 ~25ms，重叠即回 26ms；不重叠的话无论 k 怎么调，
`loop` 都被固定在 `GPU + slot`，输入必然被顶。

**验收**
- `[host] loop`：`present + other` 不再相加 —— 期望 `period ≈ max(present, other)`
- k=3 @ in=37：`acq ≈ cap`、`flip ≈ out_acq`、`present_p50 < 4ms`
- `production_p90` 不再随 k 增长；`late_firsts < 20%`
**回退**：`MGPU_PREP_AHEAD=0`（回到单 allocator 串行）

**验收**
- `[host] loop`：`prep_cpu ≤ 4ms`、`present ≤ 2ms`、`total ≈ 1/in`
- k=4 @ in=29：`acq ≈ cap ≈ 29`、`flip ≈ 116`、`present_p50 < 3ms`
- `production_p90` 不再随 k 增长；`late_firsts < 20%`
**回退**：`MGPU_PREP_AHEAD=0`（切回今天的串行路径）

---

### S3 判据与 k 预算（1 天）

**做什么**

1. **改 VRR 判据（D4）** —— `present_p50` 不再当"面板跟随"的证据：
   - 强证据优先：`flip ≈ acq×k`（±8%）→ `flip_vrr`；`pinned = |flip−cmax| ≤ 2%` → `flip_fixed`
   - 弱证据（`present_p50` 3ms/6ms）**只在没有门控时**使用（`!upstream_live || !gate_pass`）
   - 门控期间 `present_p50` 降级为纯遥测
2. **`out_decl` 用 `acq`**（S0 已改，这里把它接进判据）
3. **k 的预算约束**（`k_planner.h`）—— 允许升到 k 当且仅当：
   ```
   (a) acq × k ≤ refresh × 0.92        // 留 8% 槽位余量
   (b) buffers ≥ 2k + 4                // 链容纳两批
   (c) prep_cpu(实测) ≤ 1/acq × 0.5    // prep 最多占半个周期
   ```
   不满足 → 保持当前 k，日志 `[host] k hold=.. reason=budget(a|b|c)`
4. **吞吐守卫**：连续 3 窗 `acq < cap×0.95` → 降一档 k 并记原因（**防塌陷**）

**为什么**：没有 (3)/(4)，即使 S2 修好，FSM 仍会在 `in` 下滑时把 k 顶到不可行档位，再塌一次。
这一步是"让系统不会自己走进坑"。

**验收**：`vrr=active ≥ 70%` 窗口；`novrr` 只在 `flip` 真钉在 cmax 时出现；
输入 58→29 滑动时 k 单调不跳档；`k hold` 行能解释每次"该升没升"。
**回退**：`MGPU_K_BUDGET=0` + `MGPU_VRR_STRICT=0`

---

### S4 解耦兜底（= §2.7 的 **β**，1~2 天；也可作为"止血基线"提前做）

**S4-a 上游当大脑与仪表，我们当手**（= β）
```
SetFlipQueue(false)                          ← 不给上游深度控制器
+ 自研 flip_queue_win.cpp + flip_buffer_clock  ← 已证明 I1/I2 成立（观感巨幅提升那次）
+ 上游 Install/Register/SetPacingDiagnostics 仍开 ← 三站点批识别 + 显示侧统计
```
保留 `Install`（三站点/批识别/诊断）与 `SetPacingDiagnostics`，把"真帧何时上屏"交回我们
已知可用的异步 gate —— 即"**用上游的观测 + 我们的调度**"。
**额外收益**：补上自研 gate 的最大短板（批首不再靠 burst+index 猜）。

**S4-b 独立提交线程**
主循环把"已 prep 完的帧"推进单跳 ring，提交线程负责 `tag + Present`；
主循环周期与 Present 彻底解耦（代价：一次线程同步 + 1 帧延迟）。

**为什么放最后**：S1/S2 已能断开正反馈；S4 是"上游 gate 结构本身不适合我们的宿主"时的退出通道，
代价是放弃一部分"与上游同构"的好处。

---

## 5. 指标体系（扩展 6 指标）

| # | 指标 | 目标 | 对应缺陷 |
|---|---|---|---|
1 | `flip ≈ acq×k`（±5%） | 真交付 = 声明 | D1/D4 |
2 | `present_p50` | **< 3 ms** | D3 |
3 | `pres ≈ acq ≈ cap` | 无吞吐塌陷 | D3/D1 |
4 | `coupled_full` | **< 20%** | D1/D2 |
5 | `deep / deep_refused` | ≤1 / 0 | D1 |
6 | `vper` 稳定 ±3%，`vrr=active ≥ 70%` | 面板跟随 | D4 |
7 | `late_firsts` | < 20% | 相位 |
8 | 0 掉设备 / 0 崩溃 / 肉眼无闪 | 硬红线 | — |

**判定**：S1 只改善 4/5；S2 才能改善 2/3/7；S3 才能改善 6；1 依赖 S0。

---

## 6. 风险矩阵

| 风险 | 概率 | 缓解 |
|---|---|---|
16 buffers 又 `DEVICE_REMOVED`（handover 时代 5/6 就掉） | 中 | desc 路线 8 已验证；10/12/16 逐级试，`MGPU_NATIVE_BUFFERS` 单独回退 |
`NativeBuffersScope` 在 >8 时 `via=wrapper/dxgi_hooked` 失败 | 低 | 日志有 `via=/reason=`；失败自动回 8 |
S2 双缓冲资源竞争（prep 槽被两批共用） | 中 | `prep_done[2]` fence 严格门控；先只提前"颜色转换"，再提前"upscale"；`MGPU_PREP_AHEAD=0` |
S2 让 1X 路径退化 | 中 | 1X 保持原路径，只对 `k≥2` 走流水 |
k 预算过保守 → 低输入率填不满刷新 | 中 | 0.92 系数可调；先看 `k hold` 原因分布 |
新判据误报 active | 低 | 强证据要求连续 3 窗；`MGPU_VRR_STRICT=0` 回退 |

---

## 7. 与既有文档的关系

- 路线 A 本体（M0–M5）：`ROUTE_A_MFG_NATIVE_COMPAT_PLAN.md` —— **不改**，其结论仍成立
  （desc 链 / native hook / owner handle / 8 buffers / 低延迟接线）。
- 真机记录：`docs/findings/ROUTE_A_UPSTREAM.md` —— 追加"结构修复（S0–S4）"一节。
- 自研 flip meter 的结构（异步 gate + buffer clock）：`docs/findings/FLIP_QUEUE_MFG_UNLOCKER.md`
  —— **本次的判据基准**：好结构必须让关键路径与显示节奏解耦。
- VRR 判据整改点：`include/mgpu/runtime/vrr_host.h`（D4）。

---

## 8. 下一个对话开场（可直接粘贴）

> 按 `docs/design/ROUTE_A_STRUCT_FIX_PLAN.md` 落地 **S0（观测先行）+ S1（容量对齐）**：
> 1. `vrr_host_win.cpp` 加 `[host] loop` 五段计时 + `[host] handoff`，`out_decl` 改用 `acq`；
> 2. `MGPU_NATIVE_BUFFERS` 按 k 自适应 `clamp(2k+4, 8, 16)`，后端 `max_latency` 初值改 `buffers-1`，
>    打印 `[mfg] chain budget`；
> 3. 重建 → 部署 → 跑 `96c`（k 自动）与 `96c + MGPU_HOST_FG_K=4`，把 `[host] loop` 与
>    `coupled_full / present_p50 / acq / cap` 记进 `docs/findings/ROUTE_A_UPSTREAM.md`。
> 验收：k=4 下 `coupled_full < 20%`、`present_p50 < 4ms`、`acq ≈ cap`。
> S1 通过后立刻做 **S2（prep 提前一批）**。
>
> **若 S1 不达标（`coupled_full` 仍 ~100% 或 `present_p50` 仍 >10ms）**：
> 立刻切 **β（§2.7 / S4-a）** —— `SetFlipQueue(false)` + 自研 gate/clock，上游保留
> `Install/Register/SetPacingDiagnostics` 只做观测；把 `present_p50` 拉回 2~3ms 作为止血基线，
> 再回头评估是否继续冲 α。
>
> 全程用**显示侧**指标判定（`flip_queue_stats` / pacediag / `vper`），不要再看 CPU 侧 `dup/gap`
> —— 那次"观感巨幅提升但报表变差"就是被 CPU 侧间隔误导的（§2.6 / 不变式 I3）。

---

## 9. 一句话总结

> **M0–M5 证明了"我们能让上游跑起来"；这份规划要解决的是"我们的宿主配不配得上它"。**
> 判据只有一条：**关键路径与显示节奏必须解耦** —— 这也是我们自研 flip meter 当初就守住的线。


