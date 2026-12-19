# MFG-Unlocker 的 "flip queue" 方案分析（含 RX 6750 GRE 上的可行性）

日期：2026-12-08　基线：提交 `9a437289`（固定 k + 帧级 meter + VRR，`96 = inst + Follow`）
源码：`third_party/MFG-Unlocker-main/`（V1.7.1 源码树）
关键文件：

- `source/native/xess/sdk_pacing.cpp`（4156 行，全部时序实现）
- `source/native/xess/sdk_pacing_meter.h`（`JitterBufferClock` / `GatePassLead` / `WaitMargin` / `ChainCapacity`）
- `source/native/xess/sdk_pacing.h`（对外契约，注释即设计文档）
- `tests/xemfg_standalone/flip_queue_tests.cpp`（648 行，离线 Python 模型对拍）
- `docs/xemfg.md` §Pacing，`CHANGELOG.md` V1.7.0 / V1.7.1

---

## 1. TL;DR（先说能用的部分）

1. **它不依赖任何驱动扩展**。AMD 上 `IAmdExtFlipMeter` 只在 RX 9000 + Adrenalin 26.10.1 才有，
   **RX 7000/6000 一律没有**（`docs/xemfg.md`: "Radeon RX 7000 and older have no driver flip
   meter and use the flip queue alone"）。6750 GRE 走的就是 **纯 flip queue** —— 这与我们此前
   "RX 6000 上 `IAmdExtFlipMeter` 恒 `E_NOINTERFACE`" 的实测完全一致，而且**不需要**它。
2. **flip queue 挂在 XeFG 自己的 present 上**（`libxess_fg` 内部），不是"只适用于他们自己 Present
   的路径"。我们之前 `MFG.md` 的那条判断（"我们这条由 XeFG 接管 Present" 所以不适用）是错的，
   已在 `MFG.md` 更正。**同一个 `libxess_fg` 3.0.2**（22957432 字节、SHA `ec5e0c65…75ab27`），
   所以他们的 RVA / 结构偏移**对我们这份 DLL 直接成立**（见 §2）。
3. **核心差别不是"用什么时钟"，而是"等待放在哪"**：
   - 我们（`MeterPace`）：在 present thunk 里 **CPU 睡到 QPC 网格槽**，再调 native Present。
     present 线程被阻塞 ⇒ XeFG 的 presenter 只能逐帧串行出，CPU 唤醒抖动/抢占**全部**进入 flip。
   - 他们（flip queue）：在 native Present **之前**往 SDK 的 presentation queue 上塞
     `Signal(ready, v)` + `Wait(gate, v)`；由一个独立 **TIME_CRITICAL meter 线程**在
     slot−lead 时刻 `Signal(gate, v)`。present 线程一路把整批提交排空、**不睡**；flip 时刻由
     **GPU 队列顺序**决定（release = later(就绪, 槽位)），CPU 抖动只影响"闸门开多早"，被
     `pass` 延迟与 `lead` 吸收。
   - 这段注释就是他们的原话：DLSS-G"submits a whole batch early into a flip queue about one
     batch deep and lets the driver time every flip, so its display passes only about half of the
     game's batch jitter on. **CPU pacing that releases each output just in time … passes every
     bit of production and copy jitter to the screen**"。
     这正是我们 `inst + Follow` 卡在 gap≈10 的理论上限。
4. **能搬的三件东西**（按性价比）：
   - **A. 抖动缓冲时钟**（`JitterBufferClock`，纯逻辑、可单测、无平台依赖）；
   - **B. GPU 侧闸门**（把 `MeterPace` 的 CPU 睡换成 fence 闸门 + meter 线程）——大改，但
     是"落正确 vblank"的唯一真实近似，且**在 6750 GRE 上可行**（不需要 AntiLag2）；
   - **C. 细节对齐**：`WaitMargin` 学习唤醒迟到、gate pass lead 自适应、V-Sync floor 用
     `QueryDisplayConfig`、抬高 native chain 到 8 buffers。
5. **必须先有的前提（B 的前提）**：把 XeFG 的 native swapchain 抬到 **8 buffers / max latency 7**
   （`NativeBuffersScope`）。否则"容量 < 批内帧数"→ 每批必然在 Present 里阻塞 → 自锁
   （这就是他们 `SmallChain` 规则存在的原因）。我们现在是 waitable + `SetMaximumFrameLatency(1)`
   （`MGPU_FG_MAXLAT` 默认 1、B1 测试 3），**本质上是给自己设了 3 帧天花板**。

---

## 2. 它 hook 在哪 / 怎么认出"第几帧"（偏移与我们完全一致）

`kNativePresent=0x21f730`、`kPace=0x21ee30`；三处返回地址：

| 用途 | 他们的常量 | RVA | 我们当前 |
|---|---|---|---|
| 批首输出（NVIDIA meter 用，也是开批的地方） | `kFirstReturn` | `0x220db2` | **未用** |
| 批内中间帧 | `kExtraReturn` | `0x2202ed` | `PacedCallerRva` ✅ |
| 真帧（批尾） | `kRealReturn` | `0x220467` | `LastFrameCallerRva` ✅ |

对象布局（同一 DLL，`ContextParts` / `Live` 每批校验一遍，失败即放弃该 owner）：

```text
ctx (magic 0x47466558 'XeFG')
  +0x08 -> implementation
            +0x08 (kImplementationChain) -> chain
                                            +0x28 (kChainQueue)     -> presentation queue
                                            +0x30 (kChainNative)    -> native swapchain
                                            +0x120(kChainPresenter) -> presenter
presenter +0x10 -> queue（与 chain+0x28 必须相等）
presenter +0x18 -> native swapchain
presenter +0x64  = intel flag（必须 0）
presenter +0x340/hardware、+0x341/software（software pacing 可用性）
```

`ResolveFlipQueue` 还做了一遍**公共契约校验**：`PinInterface(queue, 2)` → `Unwrap` →
`PinInterface(queue, 18)` → `queue->GetDevice` 与 ctx 的 device 同一 identity →
`GetDesc().Type == DIRECT`。这套"偏移 + 契约双证"的做法值得照抄。

批内帧计数来自批首调用者的**栈帧**（`kSummaryFromReturn=0x48`、`kBundleFromReturn=0xf8`），
读 `bundle`（含 resources 指针、count、sync、flags、frame、`DXGI_PRESENT_PARAMETERS*`）并校验
`count ∈ [2, kGeneratedCapacity]`、`resourceSlot` 落在 resources 数组内、`bundle.sync/flags/frame`
与本次调用一致。**不猜**：任何一项不符就整批交回 SDK 自己的 pacing。


---

## 3. 时序机制（这才是重点）

### 3.1 三个 fence + 一个线程

```text
presenting thread (game / XeFG worker)          meter thread (TIME_CRITICAL)
----------------------------------------        ------------------------------------------
copy 已 queue（在 native Present 之前）
queue.Signal(ready, v)                          loop:
queue.Wait(gate, v)   <-- GPU 在此停下            pop Item(v, first, outputs, submitNs…)
native Present 返回（不阻塞在 CPU）                slot = clock.Slot(first)
                                                 lead = GateLead(...)          // 500us → 实测中位
                                                 wait ready 或 deadline=slot-lead
                                                 GateSignal(gate, v)   // GPU 越过闸门 → flip
                                                 clock.Plan(ready, submit, first, outputs, …)
```

- 三个 fence：`gate`（放行）、`ready`（本次 copy 完成）、`pass`（采样用，测"闸门到真正越过"
  的延迟）。`pass` 的采样由 CPU 忙等 `PollGatePass` 完成，**只测不控**。
- 关键性质：`release = max(ready, slot)`。提前 signal 无害（copy 没好就等 copy），晚 signal 才会
  拖后 flip。所以 CPU 只需要"不晚"，不需要"精确"——**上界由 GPU 队列顺序保护**。
  这与我们"CPU 必须精确睡到槽位"是根本不同的鲁棒性结构。
- **watchdog**：`issued > signaled` 且 400 ms 无进展 → 从 presenting 线程 `ReleaseQueue()`
  并把 `failed=true` 停掉 gating（`flip_queue_watchdog`）。**必须有**，因为闸门是真的会卡住
  Present 的。

### 3.2 闸门提前量（lead）

| 场景 | lead |
|---|---|
| 未 metered（**AMD/Intel，即 6750 GRE**） | `GatePassLead` 实测中位，钳 `[50µs, 2ms]`；不足 32 样本时用 `kQueueSignalLead = 500µs` |
| NVIDIA driver metering，批首 | `kQueueSignalLead = 500µs` |
| NVIDIA driver metering，批内 | `flipLeadNs`（默认 2.5 ms，驱动自己按 batch time 排） |
| V-Sync 生效且 interval ≤ 刷新周期 | `lead = max(lead, floorNs/2)`：让 flip 等在**显示器的** V-Sync 上，而不是等在我们的闸门上（注释给了 fixture 数据：4X@30fps、120Hz，release 严格 8.333 ms 间隔，displayed gap 6.3–10.4 ms 成对每 12 帧一次） |

`WaitMargin`（`sdk_pacing_meter.h`）：高精度 waitable timer 睡到 target−margin，只自旋 margin；
margin = 唤醒迟到均值 + 2×平均偏差，钳 `[100µs, 1.5ms]`，增益 1/16。
—— 我们现在是**固定 1 ms**（`MeterPace` 里 `marginNs = 1000000`），这是可以直接换掉的低风险改进。

### 3.3 容量：8 buffers 是能用的前提

- `ChainCapacity(buffers, baseLatency) = buffers > baseLatency+1 ? buffers-1 : baseLatency`
  （XeFG 自己 3 buffers / latency 3）。
- `NativeBuffersScope`：在 provider 那一次 `CreateSwapChainForHwnd` 期间**临时换掉 factory 的
  vtable 指针**，让 XeFG 的 native chain 建出 8 buffers（OptiScaler 上游菜单修好后可 16）；
  XeFG 的 proxy 仍对游戏报原始 count，每帧按 index 去 native buffer 取（`0x21D3C0`）。
- `SmallChain(metered, capacity, generated)`：**capacity < 生成帧数 ⇒ 不 gate**，整批交回 SDK
  pacing（`flip_queue_small_chain`）。否则 5X/6X 在 3 buffers 上每批必阻塞 → 每个阻塞都被误判成
  coupled → 时钟以 3%/批衰减 → 越跑越快 → 批首迟到自己把 rate 学坏。
- **落到我们身上**：`MGPU_FG_MAXLAT=1` + waitable 会把"批内 k 帧"直接卡死在 Present 里，
  与 gate 组合后必然退化。要走 B 路线，必须先抬链深。

---

## 4. 时钟算法：它其实是个**媒体抖动缓冲**

`JitterBufferClock`（`sdk_pacing_meter.h`，400 行，纯头文件、无平台依赖）三段式：

### 4.1 率（rate）= 游戏"交付批"的节奏，不是我们的 flip 节奏

```text
interval = EMA(handover_delta / outputs), kRateGain = 1/8
hitch: delta > 1.5 × 当前批时长 → 孤立(前 8 批无长帧)才丢弃；连续 3 次则 clamp 到 2× 并重学
重启: interval<=0 时取"头两次 handover 的较小值"（一次卡顿不是节奏）
floor: 1 ms（等价 1000 输出/秒）；连续 60 批贴在 floor 且 handover > 1.5×floor ⇒ 判定跑飞、rate 重启
```

### 4.2 相位（phase）= 每个批首相对上一 flip 加一个 interval，然后**最多 ±4%** 往目标拉

```text
latency = slot - submit            // 本批"交付→首个 flip"的实际缓冲深度
error   = clamp((latency - target) / batch, -1, +1)
correct = clamp(0.05 × error, -0.04, +0.04)
effective = interval × (1 - correct)
```

含义：**游戏来得早/晚，改变的是缓冲深度，而不是显示间距**。这是我们 `inst`（period = 本批
真实间隔/k，每帧都必须落格）与它最大的差别 —— 我们把 jitter 直接送上了屏。

### 4.3 目标（target）= 生产延迟 p90 + 2 ms，夹在 [0.5 批, 上限]

```text
base   = 0.5 × (interval × outputs)          // kQueueBufferFraction
cap    = (buffers - outputs - 2) × interval  // 或 1.5 批（buffers 未知时）
target ↑ 到 production(p90) + 2 ms（当它逼近时），否则每批放松 (target-need)/8、至少 100 µs
production 只采样"非 coupled 且 ready 晚于 gateSignal+1.5 ms"的批（否则是在测我们自己的闸门）
```

### 4.4 批首策略：`SetFirstAtReadiness(true)` + `kFirstGap = 0.9`

批首**不缓冲**：ready 即 flip，但至少距上一 flip `0.9 × interval`。选 0.9 而不是 0.5 的理由
（注释）：早到的批首被压在槽位附近，自由跑的游戏 jitter 以 ~0.33 的斜率传到屏上，而不是 0.9。

### 4.5 反自锁（lock-in）—— 我们的 `inst` 正在踩的坑

时钟比游戏快时游戏会被顶住、按我们的 flip 节奏交付，而 rate 会把这个节奏学下来。他们的四种处置：

| 证据 | 处置 |
|---|---|
| **coupled**：上一批的 gated Present 在 native Present 里阻塞过，且本批 handover 在自身上下文 ±2% 内、批首仍然 on-time | `interval -= interval/32`，不低于 `learned/4` 或 1 ms |
| **deep**：`full`（阻塞超过一整批闸门）或缓冲高于目标 ≥2.5% 连续 3 批 | 同上衰减，但要求"上一真帧被我们 hold ≥250 µs"（否则是 GPU/游戏队列慢，`DeepRefused`） |
| **kept**（未 metered + coupled + gate-bound + handover 更慢） | **不学也不 decay**（decay 会把时钟拖到 floor，让迟到的批内帧决定节奏） |
| **compensated**（pacerfix.2，最强）：宿主测到游戏在 Present 里**实际等了多久**（`gameWaitNs`），以及我们造成的低延迟 sleep（`sleptNs`） | 学 `delta - wait`（wait 最多减半），基线用"我们没 hold 的批"学 1/16 EMA（`kBaselineGain`） |

最后一条是他们"不再靠推断"的关键：**有证据就不用推断规则**。
我们没有这条，`inst` 模式下 `meter_batch_us` 是"我们顶住游戏时的间隔"，天生带自锁风险。

---

## 5. 与我们现状逐项对照

| 维度 | 我们（`96` = inst + Follow） | MFG-Unlocker flip queue |
|---|---|---|
| 等待位置 | present thunk 内 **CPU 睡**（WaitUntil 到槽位−1 ms） | **GPU 队列 fence 闸门**，present 线程不睡 |
| 时刻精度来源 | QPC 唤醒 + 固定 1 ms margin | GPU 队列顺序 + 实测 lead(50µs–2ms) + WaitMargin |
| 节奏来源 | 每批 `SyncQPCTime` 重锚 + 中位残差去偏（Follow） | 独立时钟：率(EMA/8) + 相位(±4%) + 目标缓冲(0.5 批→prod p90+2ms) |
| jitter 去处 | **直接上屏**（每帧必须落格） | 进缓冲深度；缓冲上限由链深决定 |
| 自锁防护 | 无（只有 Follow 去偏） | coupled / deep / kept / compensated + baseline |
| 链深 | waitable + maxlat 1（B1 测试 3） | native chain 抬到 8 buffers / latency 7；容量不足则不 gate |
| V-Sync | Present 模式选 Vsync/Tearing/Immediate | floor = `QueryDisplayConfig` 刷新周期；lead 抬到 floor/2 |
| 观测 | `batch stats`、dup/gap 计数、meter calls/waits | displayed gap（`GetFrameStatistics`/present id 轮询）、per-output trace ring、CSV pacing diag |
| 驱动依赖 | 无（AMD meter/AntiLag2 均失败） | **无**（RX 6000 上就是这一条路线） |

**结论**：我们缺的不是"更好的 vblank 预测"，而是 ①**等待的物理位置**（CPU→GPU）和 ②**缓冲区**
（把 jitter 存下来而不是丢给显示器）。这两点恰好解释了"平滑度 ≈ 输出率的稳定度"这个经验：
他们的 effective interval 变化率被 ±4% 硬钳住，而我们的网格周期跟着真实间隔抖。

---

## 5.5 上游 V1.7.2 / V1.7.3 的 XeMFG 变更（2026-12-08 核对）

我们把 `third_party/MFG-Unlocker-main` 换成了 **V1.7.3**，逐文件核对了与呈现/Pacing 有关的部分：

| 变更 | 影响我们吗 |
|---|---|
| **`idlelatency.1`（V1.7.3）** | **是，已跟进**（见下） |
| 时钟常量（`kRateGain/kPhaseGain/kMaximumCorrection/kCoupledDecay/kHeld*/kFloorRun/kQueueBufferFraction/kQueueSignalLead` …） | **一个都没变**（`sdk_pacing_meter.h` 只改了换行），我们的 `flip_buffer_clock.h` 仍然逐值一致 |
| 闸门机制（`Signal(ready)+Wait(gate)`、`GateLead`、`GatePassLead`、`WaitMargin`、`SmallChain`、看门狗 400 ms、`PollGatePass`） | **没变** |
| RVA / 结构偏移（`kNativePresent 0x21f730`、`kFirst/Extra/RealReturn`、`chain+0x28/0x30/0x120`） | **没变**（还是同一份 3.0.2 DLL） |
| `GatedPresentMode`（`sync ≤ 1` 且除 TEARING 外无 flag） | **没变** |
| V1.7.2：XeMFG standalone 改为"替换游戏的 FG 而不是接管交换链"、`xemfgStreamline`、pipeline 复用 | 否（那是他们的 standalone 宿主，我们用 OptiScaler 同款 desc/application-swapchain 路线） |
| V1.7.3：standalone follow 模式帧数没传下去（#204/#207/#211）、RTX Hair、Vulkan 等 | 否（与本仓无关） |

### `idlelatency.1`：延迟不再"启动就抬"

**问题**（他们的原话注释）：`maxLatency` 在队列启动时就被设成 `buffers-1`（10 buffers 的链上是 9），
于是**即使没在出帧**，游戏自己的帧也能堆到 9 个 —— Starfield 装了插件、关掉 FG 后菜单就卡。

**他们的修法**：

1. 启动时只设 `maxLatency = ChainCapacity(buffers, baseLatency)`，**`latency` 保持链自己的值**；
2. 一个**被 gate 的批**开始时（`AdjustNativeLatency`）才抬到 `maxLatency`；
3. 一个**不被 gate 的批**（`small_chain` 拒绝等）也抬到 `maxLatency`（"ungated" 路径）；
4. **连续 `kIdlePresents = 16` 个"不属于任何批次"的 Present**（= 帧生成关着/菜单）⇒ 降回 `baseLatency`；
5. 链拒绝抬高时记 `latencyRefused`，之后不再问。

**我们的落地**（`src/fg/flip_queue_win.cpp`）：

- `install()` 收 `swapchain`（backend 给 `impl_->proxy`），QI 到 `IDXGISwapChain2`，
  `GetMaximumFrameLatency()` 读出 `baseLatency`，`capacityLatency = chain_capacity(buffers, base)`；
  **不抬**（当前值是 `base`）。
- `before_present()`：`decision.first`（批首/真有批在出）→ `ApplyLatency(capacity, "batch")`；
  被拒绝的批 → `ApplyLatency(capacity, "ungated")`。
- `note_present()`（`Detour` 里"不是批内输出"的每次 Present 都调）→ 连续 16 次降到 `base`（`"idle"`）。
- `backend init` 里 `SetMaximumFrameLatency` 恢复成 **1**（不再为 flip queue 预抬到 3）。
- 每次变化打一行 `[fg] flip queue latency: 1 -> 7 (base=1 capacity=7, batch)`（前 16 次）。

这条改动直接消除"装插件、FG 关着时输入延迟变差"，在我们这条"1X → MEASURE → RUN"的
host 上尤其重要（游戏菜单/加载会长时间停在 1X）。

## 6. 在我们这份代码里落地的三条路线
### A. 只搬时钟（推荐先做；纯核 + 单测，零平台风险）—— **已落地（2026-12-08）**

**已实现（完整接线，2026-12-08）**：

| 产物 | 说明 |
|---|---|
| `mgpu_xessmfg/include/mgpu/runtime/flip_buffer_clock.h` | `FlipBufferClock`（率/相位/目标缓冲 + coupled/deep/kept/compensated 四层反自锁）+ `GatePassLead`、`WaitMargin`、`chain_capacity()`、`small_chain()`；与上游 `JitterBufferClock` 方法同名同语义，纯 C++17、无平台依赖 |
| `mgpu_xessmfg/src/fg/xefg_pacing_win.cpp` | **buf 模式的落点**：`MeterPace()` 顶部转 `BufferClockPace()`（时钟给 release、`PreciseWaiter` 精确等）；新增 `set_buffer_clock/set_buffer_batch/buffer_clock_*`；网格模式的等待也从 `Sleep(0)` 自旋换成高精度 timer（目标时刻不变） |
| `mgpu_xessmfg/include/mgpu/fg/xefg_pacing.h`、`xess_fg_backend.h`、`src/fg/xess_fg_backend_win.cpp` | 对外 API + 后端转发（`pacing_set_buffer_*`、`pacing_buffer_*` 诊断） |
| `mgpu_xessmfg/src/runtime/vrr_host_win.cpp` | 开关解析（`MGPU_METER_GRID=buf`、`MGPU_BUF_BUFFERED`）、初始化、**每批喂 `(submit, k)`**、每窗打印 `[host] buf clock: interval=… target=… corr=…ppm wait=… late=… deep=…` |
| `mgpu_xessmfg/scripts/testharness/templates/96b_vrr_host_buf.bat.in` | A/B 模板（与 96 同参，只把 `inst+Follow` 换成 `buf`），由 `gen_trackb_harness.sh` 自动生成 `96b_vrr_host_buf.bat` |
| `mgpu_xessmfg/tests/test_flip_buffer_clock.cpp` | 与上游 `flip_queue_tests.cpp` 对应的 11 组用例 + 1 组 host 接线仿真，**88 项断言全绿** |

**接线细节（三处必须知道的防护）**：

1. **批首识别**：`set_buffer_batch()` 每批推进一个 epoch，`BufferClockPace()` 里"epoch 变了 ⇒ 这一张是批首"
   （带 `submit` 与 `k`；其余张 `submit=0`）。等价于上游用批首 caller `0x220db2` 判定，但不需要新 hook。
2. **k<2 必须喂**：1X／菜单／欠供直通时 host 也喂 `outputs=1`，时钟直接放行 —— 否则会按上一次的 k 压帧。
3. **host 停喂 100 ms**（切场景/退出）视为失效，时钟不再接管；上下文销毁时 `release()` 里 `buffer_clock_reset()`。

**验证**：`flip_buffer_clock.h` + 单测在 Linux 全绿；`xefg_pacing_win.cpp` 用最小 Windows 桩
（`/tmp/winstub`：windows.h/bcrypt.h/intrin.h）在 Linux 上做过 `-std=c++17 -Wall -Wextra -fsyntax-only`
**零错误**；`xess_fg_backend_win.cpp` / `vrr_host_win.cpp` 含 D3D12/WGC，需 Windows 侧构建。

上游离线模型的 mirror 数字（6.666666 ms 稳态、15 ms 补偿、5.011/5.569 ms 自锁对照、
1.491463 ms + 846.666 µs 基线、0 次 floor 重启、gate-ahead 132/300 移动）**逐项对上**。

**还没有的（真机再定）**：`MGPU_BUF_BUFFERED=1`（允许缓冲）尚未在真机对比；
`gameWaitNs` 证据链要等我们有自己的 `BeginGamePresent/EndGamePresent` 等价物；
V-Sync floor 仍没有 `QueryDisplayConfig`（VRR 路线下 floor=0，不影响）。

### B. 半驱动化：把 CPU 睡换成 GPU 闸门（真正解决"落 vblank"）

**已落地（2026-12-08）：这是当前的主线方案。**

| 产物 | 说明 |
|---|---|
| `mgpu_xessmfg/src/fg/flip_queue_win.cpp`（新，约 520 行） | 闸门本体：`Signal(ready,v)` + `Wait(gate,v)` 排在 XeFG 的 presentation queue 上；独立 TIME_CRITICAL **meter 线程**用高精度 timer + `WaitMargin` 在 `slot − lead` 开闸；`GatePassLead` 采样"闸门→真越过"的延迟；400 ms 看门狗；`ReleaseAll` 收尾 |
| `mgpu_xessmfg/include/mgpu/fg/flip_queue.h`（新） | install/uninstall/before_present/after_present/set_batch_submit/set_capacity/stats |
| `mgpu_xessmfg/include/mgpu/runtime/flip_batch.h`（新，纯核） | 批次身份判定（`FlipBatchTracker`）：只有认得出"同一批的第 2..k 张"才挂闸门；容量不够整批→拒绝（`small_chain`） |
| `mgpu_xessmfg/src/fg/xefg_pacing_win.cpp` | `Detour` 顶部新增 flip queue 分支（解析 burst 的插帧数/序号 + bundle 的 sync/flags，懒安装，失败自动回退 meter）；`release()` 里 `uninstall()` |
| `xess_fg_backend_win.cpp` | init 成功后 `set_flip_queue_owner(device, queue)`；flip queue 模式下 `SetMaximumFrameLatency(3)`（整批要能排进链） |
| `vrr_host_win.cpp` | `MGPU_FLIP_QUEUE=1` → 强制 takeover、`MGPU_HOST_BUFFERS` 上限放开到 8、每批喂 `(submit,k)`、每窗打印 `[host] flip queue: …` |
| `scripts/testharness/templates/96c_vrr_host_flipq.bat.in`（新） | 真机模板：`MGPU_FLIP_QUEUE=1`、`MGPU_HOST_BUFFERS=8`、`takeover` |
| `tests/test_flip_batch.cpp`（新） | 29 项断言：4X/3X 正常批、容量不足拒绝、2X 拒绝、序号断裂/模式不符/真帧先到、活体改 k |

**与上游的三处差异**（都写进了文件头）：

1. 只有**一个 owner**（宿主唯一的 XeFG 上下文），没有 owner 列表；
2. **批首用 burst 的插帧数 + 批内序号识别**，不 hook `0x220db2`、不读栈帧
   —— 代价是"批首那张（index 0）不 gate"。它本来就该"就绪即放"，与时钟的
   `FirstAtReadiness` 语义一致，所以显示结果等价；2X（没有中间帧）因此不 gate。
3. 不接 NVIDIA driver flip metering（我们这条是 AMD）；有 metered 时按"全帧 gate"处理。

**队列解析**：`ctx('XeFG')+8 → implementation+8 → chain`，`chain+0x28 = queue`，
`chain+0x120 = presenter`，`presenter+0x10` 必须等于 `chain+0x28`（双证），并校验
`GetDesc().Type == DIRECT`；SEH 包住所有裸指针读取。若 SDK 队列 ≠ 宿主建 fence 时给的队列，
会打印一行提示（说明闸门管的是 XeFG 的 flip，宿主自己的 copy 在另一条队列上）。

**必须知道的运行前提**：

- `MGPU_HOST_BUFFERS=8`（3 buffers 装不下 4X 整批，`small_chain` 会整批拒绝，属预期行为）；
- `MGPU_XEFG_PACING=takeover`（闸门改的是 present 路径，必须在 takeover 模式下）；
- 我们的 overlay / convert 命令**不要**与 XeFG 共用这条队列（否则也会被闸门挡住）；
- **不要**同时开 AntiLag2。

### C. 细节对齐（随时可做的小改，和 A/B 都不冲突）

| 小改 | 状态 | 说明 |
|---|---|---|
| 固定 1 ms margin → `WaitMargin`（学习唤醒迟到，钳 100µs–1.5ms） | **已做（buf 模式）** | `PreciseWaiter` 用高精度 waitable timer 睡到 target−margin、只自旋 margin；buf 模式用学到的 margin，网格模式仍固定 1 ms（**目标时刻与 96 完全一致**，只去掉 `Sleep(0)` 自旋） |
| V-Sync 时把 lead 抬到 `floor/2` | 未做 | 我们走 VRR（cap<refresh，floor=0），这条只在开 V-Sync 时有意义 |
| 网格周期用 `QueryDisplayConfig` 真实刷新（而非名义 120） | 未做 | 与 buf 模式无关（时钟的率来自批交付间隔） |
| displayed gap 直方图 + per-output trace 进遥测 | 部分 | buf 模式已每窗打印 `interval/target/corr/wait/late/deep`；displayed gap 仍靠现有 metrics |

---

## 7. 坑与限制（真机前必须知道）

1. **闸门会挡住同队列后续命令**。我们是双卡 overlay（WGC 解码 + convert + HDR）+ XeFG，
   若共用一条 DIRECT queue，gate 会把我们自己的拷贝一起拖住 → 必须分队列，或严格保证
   "自己的 copy 在 gate 之前"。
2. **waitable + `SetMaximumFrameLatency` 与 gate 会互相干扰**：waitable 令牌数会限制批内
   可提交帧数，gate 又要求整批能排空。B 路线必须同时改这两处，否则退化成"每批必阻塞"。
3. **`NativeBuffersScope` 依赖 provider 的 `CreateSwapChainForHwnd` 走 DXGI 原表**（或已知
   wrapper，如 ReShade 的 proxy）。我们的 overlay 链若是自己建的，就不需要这套 hack，但
   XeFG 的 native 链是它自己建的 → 仍需在它创建时介入。
4. **RVA 与 SHA 绑定**：所有偏移只对 `libxess_fg.dll` 3.0.2（22957432 B、`ec5e0c65…75ab27`）
   成立。换 DLL 必须整表重算 —— 他们用 `context + table == base+RVA` 每批校验，我们应照做。
5. **V-Sync 与 VRR 的语义冲突**：他们 V-Sync 时把 lead 抬到 `floor/2`，本质是"交给显示器"；
   我们 `96` 走的是 cap<refresh 的 VRR 路线（116Hz），**两者不要混**：VRR 下 floor=0，
   lead 走实测中位即可。
6. **`gameWaitNs` 证据链我们暂时拿不到**（那是他们自己的 host/低延迟 sleep 点）。A 路线里
   先用推断规则（coupled/deep/kept）顶着；等我们有了"真帧 Present 的 hold"（
   `BeginGamePresent/EndGamePresent` 等价物）再启用 compensated。
7. **不要指望它解决"欠供下滑"**：抖缓冲只吸收 jitter，不制造帧。欠供段平滑下滑仍是我们
   §3 里那个 α/限 jerk 的 meter 细节问题。

---

## 7. 真机调试记录（2026-12-08，RX 6750 GRE / CP2077）

第一次真机跑 flip queue，暴露了四个**上游文档里没有**的事实（都已修进代码）：

| 现象 | 真相 | 处理 |
|---|---|---|
| `[host] MvDepthUpscale init failed` + `CreateRootSignature hr=0x887A0005` | **链的 buffer 数 > 4 会让 device removed**（实测 5/6/8 都在 `InitFromSwapChain` 之后立刻掉设备；3/4 正常）。不是 MvDepthUpscale 的错 | `MGPU_HOST_BUFFERS=4`（capacity = 3 = 4X 整批的输出数，刚好够）；96c 已固定 4 |
| `[fg] flip queue install failed: queue_layout` | 我们装的是 **present thunk（0x25C0）**，Detour 的第一个参数是 XeFG 的 **presenter**，不是 `CreateContext` 的 handle | 队列改从 **presenter+0x10** 取（mfg 也是这么交叉校验的）；handle→chain 那条留作 fallback |
| 所有 Present 的 `_ReturnAddress()` 都是 **0x220A57** | thunk 只有**一个**调用点，拿不到 mfg 那三个站点（0x220db2/0x2202ed/0x220467） | 批身份改成**站点无关**：`arg7 bit0`=1 生成帧 / =0 真帧；`count = burst[8]`；`index = (arg6-frames)/8` |
| 批首那张（index 0）`arg7=1` 但**解析不出** burst | 第一张生成帧的 frames 指针不可用 | 用**上一批的 `generated`** 开批（`lastGenerated`），后续序号照样校验；k 变了那一批会 layout 失败、下一批自愈 |

修完之后实测（游戏停在菜单/加载，输入 ~33 fps、k=3）：

```
[fg] flip queue live (buffers=4, first-output ungated)
[fg] flip queue: chain latency base=1 capacity=3 (idlelatency.1)
[fg] flip queue latency: 1 -> 3 (base=1 capacity=3, batch)
[host] flip queue: live=1 out=2024 batch=675 refuse=0 ready_to=0 late=189 deep=0 wd=0
                   interval=9.288ms target=13.190ms lead=50us pass=26us margin=525us held=8.679ms
[host] rate=0 vrr=active ... out_meas=36.4 flip=108.8Hz present=2.27/4.42/4.42ms
```

- `out/batch ≈ 3`：3X 的 3 张全进闸门；`refuse/wd/ready_to` 全 0。
- `pass=26 µs`：闸门"signal → GPU 真越过"实测 26 µs（和上游注释里的 ~22 µs 一致），所以 `lead` 被钳到下限 50 µs。
- `margin≈525 µs`：定时器唤醒余量已从 1 ms 学到 ~0.5 ms。
- `late=189` / `interval` 反复归零：菜单/加载场景的提交间隔从 14 ms 抖到 41 ms，时钟按设计"迟到就重学"。**要判 flip queue 的好坏必须在游戏场景里跑**（那里输入稳定 ~35–40 fps）。

---

## 8. 结论与建议

- 6750 GRE 上 **flip queue 是可用方案**，且**不需要**驱动 meter / AntiLag2 —— 我们此前
  `IAmdExtFlipMeter` 恒 `E_NOINTERFACE` 的结论没有推翻，只是"那条路本来就不是必需的"。
- 它比我们强的地方是**结构**（GPU 侧闸门 + 缓冲区 + 反自锁证据），不是"更聪明的预测"。
- **落地顺序（已完成）**：A（时钟纯核 + Windows 接线 + `96b`）→ B（flip queue 闸门 + `96c`）。
  现在 `96c` 是主线（`MGPU_FLIP_QUEUE=1`），`96`（inst+Follow）与 `96b`（buf 时钟）
  保留为对照，一行 env 切换。
- **下一步只能是真机 A/B**：`96c` vs `96` vs `96b`，判据是 displayed gap 的 std、
  `[host] flip queue: refuse/wd/ready_to` 是否为 0、以及 `interval` 的变化率。
- **2026-12-08 决策（路线切换，最终版）**：主线改为 **路线 A = 改我们自己的结构去贴合 MFG-Unlocker**
  （desc 建链 + 8 buffers、native Present/Pace 双 hook、owner = `CreateContext` handle、
  上游 `sdk_pacing.cpp` **原样编入**），**保留双卡与三态/传输/VRR 全部成果**；本文的 flip queue
  移植降级为**回退**（`MGPU_XEFG_PACING=self`）。规划见
  [`../design/ROUTE_A_MFG_NATIVE_COMPAT_PLAN.md`](../design/ROUTE_A_MFG_NATIVE_COMPAT_PLAN.md)；
  外部托管 OptiScaler 的路线 B 仅作备选留存。

---

## 9. 证据索引（本仓可直接对照）

| 主题 | 文件:行 |
|---|---|
| flip queue 全部时序 | `third_party/MFG-Unlocker-main/source/native/xess/sdk_pacing.cpp:1789-1970`（QueueThread） |
| Present 侧闸门 | 同上 `:2472-2642`（GateBeforePresent） |
| 闸门提前量 / pass 采样 | 同上 `:1063-1125` |
| 精确等待 / 唤醒 margin | 同上 `:906-1006`；`sdk_pacing_meter.h:469-494`（WaitMargin） |
| 时钟（率/相位/目标/反自锁） | `source/native/xess/sdk_pacing_meter.h:8-408` |
| 容量与小链规则 | 同上 `:454-467`；`sdk_pacing.cpp:2003-2164` |
| native chain 抬 buffers | `source/native/xess/sdk_pacing.h:127-169` |
| 对象布局 / 一致性校验 | `sdk_pacing.cpp:40-47, 573-583, 665-680, 748-776` |
| 批首 caller（0x220db2）与栈帧读取 | 同上 `:696-746` |
| 单测（含离线模型对拍） | `third_party/MFG-Unlocker-main/tests/xemfg_standalone/flip_queue_tests.cpp` |
| 官方说明 | `third_party/MFG-Unlocker-main/docs/xemfg.md:113-126`；`CHANGELOG.md:32-36, 100-105` |
| 我们的现状 | `mgpu_xessmfg/src/fg/xefg_pacing_win.cpp:318-378`（MeterPace/Detour）；`mgpu_xessmfg/src/runtime/vrr_host_win.cpp:2326-2410`（喂锚） |
| 我们已探明的驱动级结论 | `mgpu_xessmfg/docs/rewrite/33_ROLE_SESSION_CONTROL_PLANE.md:400-410` |
