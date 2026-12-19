# 41 · 呈现路径操作审计（30×4 / 两侧 ≤ 33.33ms）

> 2026-12-11。前置数据来自 `logs/HANDOFF_20261211_B_v4h.md`：
> producer `acc_p50 = 33311–33340 µs`（≈30.000fps 网格，**已达标**），
> consumer `present p50 = 38.7–39.4 ms`、`out = 24.8–25.7 /s`（**超标**）。
>
> 本文只做**操作级审计 + 串并行判定 + 改动清单**，不动代码。判据统一为：
> **一侧的"呈现路径"批周期 ≤ 33.33ms**（= 4 × 8.333ms vblank），且 `rpp → 1.00`。

---

## 1. 先把差额算清楚（这决定了后面查什么）

```
目标批周期  = k / C          = 4 / 120Hz = 33.333 ms
实测批周期  = present p50    = 38.7 ~ 39.4 ms
差额 δ      = 5.37 ~ 6.07 ms / 批
每输出帧 δf = δ / k          = 1.34 ~ 1.52 ms / 帧
```

`out = 24.8–25.7 /s` ⇒ 4×out = **99–103 帧/s** ⇒ `rpp ≈ 120/101 ≈ 1.19`。
即：**面板每秒有 ~17–21 个 vblank 拿不到新帧**，与 δf ≈ 1.4ms/帧 完全自洽
（每帧晚 1.4ms，4 帧就吃掉 5.6ms）。

### 1.1 两个"已知常数"直接对上号

| 常数 | 值 | 来源 |
|---|---|---|
| 我们自己的链上 `Present(sync=1)` | **1.1–1.2 ms** | `own_presenter_win.h:14`（探针实测） |
| 4K R10G10B10A2 一次全屏 copy | ~0.2–0.35 ms | 33.2 MB ×2（读+写）/ 6750GRE ≈ 384GB/s |

```
4 × 1.15ms (Present) + 4 × 0.3ms (copy) = 4.6 + 1.2 = 5.8 ms   ← 落在 δ = 5.37~6.07ms 内
```

**结论 1：δ 的量级与"每帧一次的固定开销 × k"吻合，与我们的 GPU pass 无关。**
`[gpu] prep conv/dec+up2/hud` 报的是 `q_prep`（COMPUTE 队列）上的时间，
它们**本来就不在 present 路径上**；三者之和只要 < 33.3ms 就不可能解释 δ。

**结论 2：这是"串行"问题，不是"并行度不够"问题** —— k 个输出帧的
`copy + 定相等待 + Present` 被**串行地**排在 4 个 vblank 之间，而每一段的固定成本
都**加在** vblank 之上（而不是被 vblank 等待吸收）。

---

## 2. 消费端逐操作清单（谁在 present 路径上）

线程/队列划分（`host_ctx.h:8-24`、`host_run_win.cpp:180-217`）：
presenter = 主线程（`stage_present` → `own_presenter_present`，`h.queue` = DIRECT）；
worker = `worker_loop`（`stage_capture` + `stage_prepare`，GPU 在 `h.q_prep` = COMPUTE）。

| # | 操作 | 位置（文件:行） | 线程/队列 | 在 present 路径? | 成本 | 串/并行 | 能否移出 |
|---|---|---|---|---|---|---|---|
| **P1** | `pf_q.take()`（深度 1 交接） | host_present_win.cpp:471 | presenter/CPU | ✅ | 稳态 0；worker 晚到则数 ms | 串：worker 没交出就不能 Present | 不能删（就是交接）；M4/M7 之后 worker 变快 ⇒ 阻塞概率下降 |
| **P2** | 8 深提交环 fence 等待 | own_presenter_win.cpp:675-694 | presenter/CPU | ✅ | 稳态 0（有诊断 `ringWait avg/max`） | 串（若 Execute 挤爆） | 已是最优形态 |
| **P3** | alloc/list `Reset` + 4×barrier + 4K copy + `Close` | own_presenter_win.cpp:695-717 | presenter/CPU+GPU | ✅ | GPU 0.2–0.35ms，CPU ~20µs | **串**：本帧 copy 必须在本帧 vblank 前完成 | copy 目标只能是"当前后缓冲"（39 §16 已证不能预填）；可**换队列**（M6）|
| **P4** | `ExecuteCommandLists` + `Signal` | own_presenter_win.cpp:723-727 | presenter/CPU | ✅ | ~10µs | 串 | — |
| **P5** | **每帧** `GetFrameStatistics` + 硬重锚 `nextVbNs` + `while(now>nextVb)` + `Sleep` + 自旋 | own_presenter_win.cpp:733-777 | presenter/CPU | ✅ | **0.1–0.5ms + 量化误差** | **串**：等完再 Present | ✅ **主要可移出项**（M1+M2）|
| **P6** | `Present(1,0)` | own_presenter_win.cpp:792 | presenter/CPU+GPU | ✅ | **1.1–1.2ms**（实测） | 串 | 不能删（k 帧必须 k 次 Present）；可让**它自己**等 vblank（M1）|
| **P7** | `ack_advance` / `sync->presented_*` 写回 | host_present_win.cpp:711-721 | presenter/CPU | ✅（每批 1 次） | ~1µs | — | 不需要 |
| **P8** | 每秒遥测（`[host] rate=` / `[own] take:` / `[host] loop:` / jsonl / `fflush`） | host_window_win.cpp:149-251 | presenter/CPU | ✅（每秒 1 次） | 0.2–1ms/**秒** | 偶发串行（随机落在一个 vblank 上） | ✅ 可搬（M7） |
| **W1** | WGC `drain_game`（≤4 帧，只留最新） | host_common_win.cpp:143 | worker/CPU+D3D11 | ❌ | 0.2–1ms | — | 已移出 |
| **W2** | `colour.convert`（sink ← BGRA8） | host_pipeline_win.cpp:216 | worker/`q_prep` | ❌ | 1 dispatch（8×8） | — | 已移出 |
| **W3** | 解码 MV + Depth（Hillis-Steele 8 步） | host_pipeline_win.cpp:229-242 | worker/`q_prep` | ❌ | 2 dispatch，读 66MB | — | 已移出（再减字节＝协议 v5） |
| **W4** | `up2` 联合上采样 | host_pipeline_win.cpp:236-242 | worker/`q_prep` | ❌ | 100% 传输时**已跳过** | — | 已移出 |
| **W5** | H 车道：decode UI + `lut.update_h` + `lut.compose` | host_pipeline_win.cpp:255-350 | worker/`q_prep` | ❌ | 2–3 pass | — | 已移出（handoff 的 A 项尚未闭死入口） |
| **W6** | `sink→realTex` + `hudless→hudTex` copy + CPU 等**这次 copy**（≤100ms 上限，实测 0.3–1.5ms） | host_present_win.cpp:54-76 | worker/`h.queue` | ❌ | 2×4K copy + 一次同步 | 串：给 worker 每批多加一个同步点 | ✅ **可删**（M4） |
| **W7** | XeFG `Execute`（k−1 帧 4K 插值） | host_present_win.cpp:151-164 | worker/`h.queue` | ❌（但**排在 P3 前面**） | GPU 5–8ms，CPU 记录 ~0.8ms | **串：与 P3/P6 共用同一条队列** | ✅ 可挪（M5） |

### 2.1 与 δ 的对账

presenter 上**每帧**必付：`P3 copy 0.2–0.35` + `P5 定相 0~0.5` + `P6 Present 1.1–1.2`
= **1.3–2.0 ms/帧** ⇒ 批 5.2–8.0ms ⇒ present 38.5–41.3ms。
实测 38.7–39.4ms 落在下沿 ⇒ **δ 的"基座"就是 P6 + P3 这两笔每帧固定开销**；
剩下的问题只是它为什么**稳定地**多出一整个 vblank，而不是被 4 个 vblank 吸收
（见 §3 的 H1/H2/H3）。

---

## 3. δ 的三个候选机制（含决定性测量）

> 先纠正两个容易误判的点（我逐行核对过 `stage_record_own` 的 fence 顺序）：
>
> 1. **W6 的 CPU 等待只等 copy，不等 `Execute`**：`++h.fval / Signal` 在 A 段末尾，
>    B 段的 `fval` 是之后才自增的（`host_present_win.cpp:69-74` vs `:165-166`）。
> 所以 worker 每批只多一个 0.3–1.5ms 的同步点，**不是** 5–8ms。
> 2. **稳态下 `Execute` 有一个完整批周期（33ms）可跑**：worker 在 presenter(N−1) 的
> 窗口里就提交了 B(N)，而 gen1 的 copy(N) 要等 presenter(N) 才开始，
> 两者之间隔了整整一批。所以"Execute 压批首"在稳态**不成立**（`ringWait avg≈0` 也印证）。
>
> 因此 δ 只能来自 presenter 每帧自己的那段：**定相 + copy + Present**。

### H1（先验最高）软件定相用 `Sleep(ms)` + `YieldProcessor()`，过冲 ±1–2ms

```cpp
// own_presenter_win.cpp:764-775
const int64_t wt = p->nextVbNs - p->leadNs;              // lead 默认 600µs
if (wt > nowNs + 80000) {
    const int64_t ms = (wt - nowNs) / 1000000 - 1;
    if (ms > 0) { Sleep(static_cast<DWORD>(ms)); }       // ← 粗粒度，只保证"至少"
    for (;;) { ... YieldProcessor(); }                   // ← 自旋，可能被抢占
}
```

- `Sleep(n)` 只保证"≥ n ms"；`timeBeginPeriod(1)` 下典型过冲 1–2ms，机器忙时更大。
  一旦过冲跨过 vblank，这一帧就白掉一格（+8.33ms）。
- 需要的丢格率：`20/s ÷ 100 帧/s ≈ 1/5 帧`。即**每 5 帧有 1 帧被 Sleep 过冲推过 vblank**，
  与"present p95 明显高于 p50"、`rpp 1.19` 完全一致。
- 决定性测量：`[own] pacer: per=… skips=… waits=…`（每 120 帧一行）。
  **H1 成立 ⇔ `per ≈ 8.33ms` 且 `skips/30s` 增量 ≈ 20~60**。

### H2 `perNs` 被估成 ~9.67ms（则网格本身就是 38.7ms）

`38.7ms ÷ 4 = 9.675ms`，与 8.333ms 差 16%，而 `rpp` 恰好也是 1.19 ⇒ 数值上**精确自洽**。
`perNs` 来自 EMA `d = ΔflipNs / ΔSyncRefreshCount`，钳位 `[7.0, 9.5]ms`
（`own_presenter_win.cpp:751-753`）。若某些采样把"2 个刷新"算成"1 个"，
EMA 会被拉高并停在 9.5ms 附近。
- 决定性测量：同一行日志里的 `per=`。**H2 成立 ⇔ `per ≈ 9.5~9.7ms`**（且 `skips≈0`）。

### H3 `lead(0.6ms) < Present 的 CPU 成本(1.1–1.2ms)`

每帧在 `T_vblank − 0.6ms` 开始 Present，而 Present 自己要走 1.15ms ⇒ 提交落在
`T_vblank + 0.55ms`。这种偏移是**自洽**的（下一帧目标仍取到下一个翻转），但它让
**余量恒为负**：任何一次 0.6ms 以上的抖动都会把该帧推到下一个 vblank。
- 决定性测量：`Present` 前后各打一次 QPC（见 §7 的 ring 计时），
  **H3 成立 ⇔ `pace_end → present_return` 的中位数 ≈ 1.15ms 且 `skips` 与抖动相关**。

> 三者不互斥：H1/H3 是同一件事的两端（等待太粗 + 余量为负），H2 是另一种。
> **一次日志就能分开**（`per=` 与 `skips=` 的组合），所以先读日志，不要先改代码。

---

## 3.1 结构上的残留串行点（不是 δ 的主因，但会让优化提前撞墙）

| 串行点 | 现状 | 影响 | 处置 |
|---|---|---|---|
| 4 个 `copy + Present` 交替 | 每帧必须在"目标 vblank 前"完成 copy 提交 | 余量 = `lead − copy 提交` ≈ 0.5ms | M1（让 Present 吸收等待）后消失 |
| `SetMaximumFrameLatency(6)` | `Present` 立即返回，vblank 等待全靠我们 | 等待在关键路径上 | M1 |
| 单 `h.queue` 承载 A copy + Execute + 4×(copy) | 顺序正确、稳态不挤 | 只在 `Execute` 变慢（k 更大/分辨率更高）时暴露 | M5（可选） |
| worker 每批 CPU 等 A 段 copy 完成 | 0.3–1.5ms/批 | 是 depth-1 之外**唯一**多余同步点 | M4（convert 直写就整段消失） |
| presenter 每秒遥测 `fflush` | 0.2–1ms/秒，落点随机 | 每秒 1~2 次 dup 帧的嫌疑 | M7 |

---

## 4. 改动清单（按"先验收益 ÷ 风险"排序）

> 每条都给：落点、改法、回退 env、判据。**M1 与 §7 的计时是零代码/一行改**，先做。

### M1 让面板当钟：`SetMaximumFrameLatency(1|2)`　【零代码 · 先试】

```bat
set MGPU_OWN_MAXLAT=2      :: 默认 6；A/B 试 1 / 2 / 3
```
- 机制：maxlat 变小后 `Present(1,0)` **自己会等 vblank**，那 1.1–1.2ms 开销就落进
  vblank 等待里（原来它是额外加的）；4 次 Present 自然 = 4 个 vblank，
  **软件定相的 Sleep 过冲也不再致命**（H1 被结构性消掉）。
- 期望：`present p50` 会变成 ~8.3ms（**这是正常的**，因为我们现在量的是"每次 Present"），
  真正看的是 `[host] loop: period=` 与 `out / rpp / flip`。
- 判据：`period → 33.3±0.3ms`、`out ≥ 29.5`、`rpp p95 ≤ 1.05`、`flip min ≥ 119`。
- 回退：`MGPU_OWN_MAXLAT=6`。
- 风险：Present 阻塞后，P3 的 copy 必须挤进 8.33ms 窗口（0.3ms，够）；
  若 `ringWait avg` 起来则转 M5。

### M2 单调网格 + 批首观测（去掉每帧硬重锚）　【~20 行 · own_presenter_win.cpp:733-777】

- 现状：每帧 `GetFrameStatistics()` + `nextVbNs = flipNs + perNs`（硬重锚，样本滞后）。
- 改法：`nextVbNs += perNs` 单调推进；`GetFrameStatistics` 只在**批首**取一次，
  相位用慢速一阶修正（`|corr| ≤ 0.2ms`，gain 1/64，同 `vblank_pll.h`）；
  `perNs` 用**两级钳位**（`[8.0, 8.8]ms`，即 ±5% 的真实 1/120）防 H2。
- 回退：`MGPU_OWN_PACE_PERBATCH=0`。
- 判据：`skips` 增量 ≤ 1 / 30s；`per` 稳定在 8.33±0.02ms。

### M3 `lead` 自适应：`lead = max(1.5ms, 实测 Present 成本 × 1.5)`　【~10 行】

- 现状 `MGPU_OWN_LEAD_US=600` 小于 Present 的 1.1–1.2ms（H3）。
- 改法：A/B 先试 `MGPU_OWN_LEAD_US=2500`（纯 env）；稳定后改成按实测自适。
- 注意：lead 只在 **M1=6（Present 不阻塞）** 时才有意义；M1 之后 lead 可以归零。
- 判据：`skips` 显著下降且 `period` 不涨。

### M4 `colour.convert` 直写 `realTex[parity]`，H compose 直写 `hudTex[parity]`　【中改 · handoff 的 C 项】

- 现状：convert → sink；worker 再 copy sink→realTex、hud.out→hudTex（W6）。
- 改法：`ColourBridge::convert_to(cl, dst)`（外部给 UAV 目标，parity 由 `sl.own_real` 决定）；
  `HudlessLut::compose_to(cl, dst)` 同理。
- 收益：删掉每批 2×33MB copy + worker 的唯一多余同步点（W6 整段消失）。
- 回退：`MGPU_OWN_DIRECT_CONVERT=0`。
- 判据：`[own] take: avg/max` 与 W6 消失后 `period` 不变。

### M5 `Execute` 换独立 DIRECT 队列（`q_gen`）　【~25 行 · 可选】

- 现在稳态不挤（§3 注 2），**只有** k 变大 / 分辨率变大 / GPU 负载上来时才需要。
- 改法：`q_gen` 提交 `Execute` + `Signal(gen_fence)`；presenter 的 gen copy 前
  `h.queue->Wait(gen_fence, v)`（GPU 侧，不阻塞 CPU）；real copy 不等。
- 回退：`MGPU_OWN_GEN_Q=0`。判据：`ringWait avg < 0.2ms`。

### M6 每帧 copy 走 COPY 队列　【可选】

- 生产端已证：跨卡 bulk copy 在 DIRECT 队列上会钉住引擎（42 → 33.3ms）。
  消费端每帧 33MB 只有 0.3ms，收益有限；**只在 M1/M4 之后 `ringWait` 仍高时做**。

### M7 遥测搬出 presenter　【小改】

- `host_window_win.cpp:149-251` 的每秒 `printf` + `fflush(stdout)` + jsonl，
  以及 `[own] pacer` 的打印，全部交给 worker/后台线程。
- 收益：presenter 每秒少 0.2–1ms I/O（落点随机 ⇒ 是"每秒 1~2 次 dup 帧"的合理嫌疑）。

---

## 5. 生产端逐操作清单（已达标，只收尾两处尾部风险）

| # | 操作 | 位置 | 线程/队列 | 帧内? | 结论 |
|---|---|---|---|---|---|
| A1 | credit 等待 | xm_producer_win.cpp:2056 | 游戏 present 线程 | ✅ | `MGPU_CREDIT=0` 时 0；`live=0` ✅ |
| A2 | 限帧 `before_present` | :2034 | 同上 | ✅ | **唯一速率权威**，保留 |
| A3 | 等上一轮 copy 队列（`g_copy_done`，50ms 上限） | :2115-2128 | 同上 | ✅ | ⚠️ **尾部风险**：单 allocator ⇒ 改 3 深环 + 12ms 上限 |
| A4 | 等上一轮 DMA（`g_dma_done`，50ms 上限） | :2317-2320 | 同上 | ✅ | ⚠️ 同上 |
| A5 | 记录：编码 MV+Depth（2 dispatch）、H 车道（down+PQ+encode）、DMA 提交 | :2200-2342 | `g_copyq`(DIRECT) + `g_dma_q`(COPY) | ✅（仅记录） | 帧内 **0 pass** ✅（handoff 已达成） |
| A6 | 元数据写 + 槽 fence Signal | :2367-2394 | CPU | ✅ | 顺序正确（先元数据、后 fence）✅ |
| A7 | 遥测 1/s `fflush` | :2466-2473 | CPU | ✅ | 每秒一次，可忽略 |

生产端 `acc_p50 = 33311–33340µs` 已经证明**批周期没有超**。
唯一还没被数据否掉的是 A3/A4 的 50ms 等待（看 `dmax_us` 是否曾接近 50ms）。
审计结论：**生产端不需要"把操作移出呈现路径"**，只需把两个 50ms 上限降到 12ms 并环化。

---

## 6. 建议的执行顺序（每步可单独回退 + 有判据）

| 步 | 动作 | 代码量 | 判据（30×4，60s） |
|---|---|---|---|
| 0 | 读现有日志：`[own] pacer: per/skips/waits/ringWait` + `[host] loop: period/prep/present` + `[own] take:` | 0 | 用 `per=`/`skips=` 区分 H1 / H2 / H3 |
| 1 | **M1**：`MGPU_OWN_MAXLAT=1 / 2 / 3`（A/B/C 各 60s） | 0 | `period ≤ 33.6ms`、`out ≥ 29.5`、`rpp p95 ≤ 1.05` |
| 1b | M3：`MGPU_OWN_LEAD_US=2500`（与 M1=6 组合再跑一次） | 0 | 若 M1 已达标则跳过 |
| 2 | **M2**：单调网格 + 批首观测 + `perNs` 钳位 | ~20 行 | `skips/s ≤ 0.05`、`per=8.33±0.02` |
| 3 | **M7**：遥测出 presenter | ~30 行 | `period p95` 收紧，`rpp` 偶发 dup 消失 |
| 4 | **M4**：convert / compose 直写 parity 纹理 | ~60 行 | W6 消失、`take` 归零、`period` 不变 |
| 5 | M5 / M6（只在 `ringWait` 仍高时） | ~25 行 | `ringWait avg < 0.2ms` |
| 6 | 生产端 A3/A4：12ms + 3 深环 | ~15 行 | `dmax_us < 40000` |

> **M1 有可能一步就把 present 从 38.7 拉回 33.3**（它把"每帧固定开销 + 粗粒度等待"
> 换成"驱动自己等 vblank"）。**先跑 M1，再决定要不要做 M2–M5。**

---

## 7. 先量：给 presenter 每帧加一行分段计时（建议先于任何结构改动）

`own_presenter_present` 的循环体里插入 5 个 QPC 点，按批汇总后 1s 打一行：

```text
[own] frame: copy=0.31 ring=0.00 stats=0.12 pace=6.94 present=1.16 tot=8.53 ms
             (skips=+16/s per=8.333 nextVbErr=+0.55ms)
```

| 字段 | 含义 | 若它大 ⇒ |
|---|---|---|
| `copy` | 记录+提交这一帧的 copy（CPU） | — |
| `ring` | 8 深环等待 | M5 |
| `stats` | `GetFrameStatistics` | M2 |
| `pace` | `wt` 到自旋结束 | H1（`pace` 抖动大） |
| `present` | `Present` 前后墙钟 | H3（≈1.15ms 且 `nextVbErr>0`） |
| `tot` | 相邻两帧入口差 | 应 = 8.333；**>8.333 的部分就是 δf** |
| `nextVbErr` | 实际提交时刻 − 目标 `nextVb` | >0 ⇒ 已过 vblank（H3）|

只要 `tot` 与 `nextVbErr` 两列出来，H1/H2/H3 立刻分开，后面所有改动都不再靠猜。

---

## 8. 与 handoff 里 A/B/C 的关系

| handoff 项 | 与本审计的关系 |
|---|---|
| **A：消费者 H 合成入口没进（`hud=0.00`、无 `[lut] ready`）** | 独立缺陷（内容面）。`hud` 在 `q_prep` 上，**不影响 33.33ms**。建议在 M1 之后做（链路先闭死再谈内容）。 |
| **B：变长 tile + TileLen（协议 v5）** | 减少的是 W3 的 66MB 读（`dec+up2` 的 5–14ms）。它降的是 **GPU 余量**，不改变本文的 δ（δ = Present 次数 × 固定开销）。 |
| **C：convert 直写后缓冲 / H 拷贝走 DMA / prep-ahead** | 本文 **M4 / M6 / M7** 就是它的可执行版本。 |

---

## 9. 一句话结论

**消费端的 38.7–39.4ms 不是我们的 GPU pass 造成的（那些早在 worker/`q_prep` 上），
而是 presenter 每帧那一段"定相 + copy + Present"被串行地加在 4 个 vblank 之上：
4×(1.15ms Present + 0.3ms copy) ≈ 5.8ms ≈ 实测 δ。**
第一刀应该砍"等待的所有权"（M1：让 `Present` 自己等 vblank），而不是继续搬 GPU 工作。





