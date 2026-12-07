# 29 · XeFG 批内节奏接管（Present-thunk Pacing Takeover）

> 状态：**方案（待实施）**。本文只定方案与验收口径，不改代码。
> 定位：补上 `26_CONSUMER_V2` / `27_CONSUMER_V3` 里一直缺席的一层——**burst（一批 n 帧）
> 内部、中间生成帧的逐帧上屏时序**。我们此前把这一层整体托付给 XeFG 内部 pacer，
> 只通过 `frameRenderTime` 一个标量"喂预算"，这正是 x3/x4 批次挤压、帧节奏治不好的根因。
>
> 参照实现：Coldwood1026/OptiScaler `XeFGPacing.h`（固定 commit `70676c5…`，GPL-3.0），
> 本仓库已 vendored 其加固移植版：`third_party/Magpie-experimental/src/Magpie.Core/`
> 下 `XeSSFGPacing.h` / `XeSSFGCompatibility.h` / `XeSSFGPatchTransaction.h` /
> `XeSSFGTiming.h` / `PresentationIntervals.h`，以及设计文档
> `docs/experimental/design/20260914-xessfg-startup-pacing-investigation.md`。
>
> **结构**：结论 → 问题本质 → 二进制可行性证据 → 参考实现映射 →
> 我们现有节奏缺陷清单（对照） → 接入方案（机制） → 适配/扩展点 → 验收/A-B → 风险回退 →
> 里程碑 → **§11 双卡专章（分析）** → **§12 落地实施计划（双卡版 v2，取代 §5/§9 单卡假设）**。
> 先读 §11 理解双卡边界，再按 §12 执行。

---

## 0. 结论摘要

1. **DLSS4 的真实做法**是 flip metering：把"生成帧→上屏"的逐帧节奏交给驱动侧计量器。它不开源，我们拿不到。
2. **XeFG 的等价物存在但默认没被调用**：libxess_fg 内部有一个调度器函数（`SchedFn`），
   但默认只对"真实输入帧 / burst 的最后一帧"生效，**burst 中间的生成帧走的是紧凑 present
   循环、没有逐帧交给该调度器** → x3/x4 时多张中间帧挤在很短的时间窗里提交，合成器只能显示
   其中一部分 = "批次挤压"。
3. OptiScaler/Magpie 的"最小侵入式节奏接管"**已被验证能修好这个**：hook present thunk，
   只拦 burst 循环内的中间帧 present，把中间帧**重新交给提供方自己的 `SchedFn`**
   （复用 present 已携带的 burst/frame 参数重建调度调用），并用 `TsDetour` 修掉 SDK
   deadline 的"迟到即追加"正反馈，provider 无可用调度器时用 QPC `PaceFrame` 兜底。
4. **能直接应用**：我们发货的 `libxess_fg.dll`（`ec5e0c65…`，22,957,432 字节）与该补丁锁定的
   版本**逐字节一致**（PE 头、三处 thunk 入口、四处 native 序言全部吻合，见 §2），
   硬编码 RVA/结构体偏移全部成立，是 drop-in。我们已具备同族的 MFG 解锁补丁
   （`xefg_unlock_win.h`），**只需补 3 个节奏 hook + 3 个 native 指针 + 3 个结构体偏移**。
5. 应用时必须改造一处：`TsDetour`/`PaceFrame` 需要的"输入源周期 `sourcePeriodNs`"，
   接**生产者游戏时钟的输入间隔中位**（`InputIntervalRing::median()`），比参照实现用 WGC
   捕获间隔更干净（§5.4），这是双卡语境下我们相对 OptiScaler/Magpie 的一个优势点。

---

## 1. 问题本质：我们遗漏的是"批内逐帧节奏"

现有实现（事实，非推测）：

- `src/fg/xess_fg_backend_win.cpp::present()`（349–365 行）每个真实帧**只调一次**
  `proxy->Present(sync,flags)`；burst 里那些中间帧是 libxess_fg **内部自己循环提交**的，
  我们在外部看不到、接不住、也没有时序控制点。
- `src/runtime/consumer_v3_win.cpp::thread_present()`（884 起）同样是
  `set_present_id(thisPid)` → `fg.present(...)` **一次/真帧**；`last_status().frames_presented`
  只是事后读回统计，不参与时序。
- 我们唯一能影响批内节奏的是 `frameRenderTime`（`include/mgpu/runtime/present_budget.h` +
  `consumer_v3_win.cpp:1368-1373`）：给 XeFG pacer 一个"这批 n 帧要摊多久"的**标量预算**。

`docs/rewrite/05_OVERALL_DESIGN.md:73` 与 `26_CONSUMER_V2.md` §26.20 今天仍写着：
`"XeFG 库内 pacer 不可控，只能压输入抖动"` / `"XeFG pacer 唯一应该拥有批内节奏，输入就是 frameRenderTime"`。

**这两句话就是遗漏本身。** `frameRenderTime` 是粗粒度预算提示，不能保证 burst 内每张中间帧
真的被逐帧排到独立时隙——默认运行路径里它们挨在一起提交。x3/x4 中间帧更多，挤压更严重
（`26_CONSUMER_V2.md:840`、`dynamic_frame/modules/040_cadence.inc:653` 都记录了
"4 帧被告知 25ms → 3 个 vblank 内塞进去"）。

**要点**：我们不是缺"更好的 frameRenderTime"，是缺"**把中间帧重新交回提供方自己的调度器**"
这一动作。这正是 OptiScaler 的机制。

---

## 2. 二进制可行性证据（已核验，只读，未执行补丁）

对 `mgpu_xessmfg/third_party/xess/bin/libxess_fg.dll` 做 PE 解析 + RVA→文件偏移 + 原始字节比较：

| 项目 | 我们的 DLL | 补丁期望值 | 结果 |
|---|---|---|---|
| 文件大小 | 22,957,432 | `KnownFile()` == 22957432 | ✅ |
| SHA-256 | `ec5e0c65e075570c6ede72618bb666d0be0c2e10b2ea9762c0fe8cb8e375ab27` | allowlist 同值 | ✅ |
| PE TimeDateStamp | `0x69CB0F4D` | `_Install()` == 0x69CB0F4D | ✅ |
| PE SizeOfImage | `0x015ED000` | == 0x015ED000 | ✅ |
| Machine / Magic | `0x8664` / `0x020B` | AMD64 / HDR64 | ✅ |
| PresentThunk @RVA `0x25C0` | `E9 6B D1 21 00 CC…` | `PresentThunkExpected` | ✅ |
| SchedThunk @RVA `0x3100` | `E9 2B BD 21 00 CC…` | `SchedThunkExpected` | ✅ |
| TimestampThunk @RVA `0x3430` | `E9 FB 16 22 00 CC…` | `TimestampThunkExpected` | ✅ |
| NativePresent @RVA `0x21F730` | `4C 89 4C 24 20 55 53 56 57 41 54 41 55 41 56 41` | nativeExpected[0] | ✅ |
| SchedFn @RVA `0x21EE30` | `48 89 5C 24 08 48 89 6C 24 18 48 89 74 24 20 57` | nativeExpected[1] | ✅ |
| TimestampFn @RVA `0x224B30` | `48 89 5C 24 08 48 89 7C 24 10 41 56 48 83 EC 20` | nativeExpected[2] | ✅ |
| RingSnapshotFn @RVA `0x224CF0` | `48 89 5C 24 08 48 89 6C 24 18 56 57 41 54 41 56` | nativeExpected[3] | ✅ |

**结论**：硬编码 RVAs、thunk 入口字节、native 序言、结构体偏移
（`BurstGateOffset=0xC0`、`BurstLimiterField=0x28`、`ctx+0x340/0x341`、`RingOffset=0x168`、
`RingMeasuredOffset=0x1B8`）对我们这块 DLL **全部成立**，无需重新逆向/重定位。
（旁证：`20260914-xessfg-mfg-compatibility-plan.md` §3 记录同一哈希/PE/size 在其真机上
"U1～U5 + Present/Scheduler/Deadline 三处 16 字节全部匹配"。）

> 纪律：只读匹配不能替代"运行时模块归属 + 页属性 + 执行入口"三重校验。落实现必带 §5.2 的
> 预检；任一不符即拒绝启用兼容节奏路径，**不做猜测性补丁**。


---

## 3. 参考实现映射（OptiScaler / Magpie → 机制）

| 机制 | 参考位置 | 作用 |
|---|---|---|
| Present thunk hook（`0x25C0`） | `XeSSFGPacing.h::Detour` | 只用 `_ReturnAddress()` 比对 `PacedCallerRva=0x2202ED` / `LastFrameCallerRva=0x220467`，**只拦 burst 循环内的中间 present 与最后一帧**，其它调用原样透传 |
| 从 present 参数反推 index/count | `TryPace()`（285–329） | `burst = arg5-0x38`，`count = *(burst+8)`，`index = (arg6-frames)/8`；不新增参数、复用 present 已携带的 burst/frame |
| 交回提供方自己的调度器 | `ScheduleFrame()` → `g_schedNative`（`SchedFnRva=0x21EE30`） | 先用 `g_ringSnapshot`（`0x224CF0`）拍 `timing`，再 `g_schedNative(ctx, burst, gate, timing, index)`；这就是"复用 present 参数重建调度调用" |
| 可用性判定 | `SchedulerUsable(ctx)`：`ctx[0x340]==0 && ctx[0x341]!=0` | limiter 关 & scheduler 开时才走 native 调度 |
| Deadline 修正 | `TsDetour`（`TimestampThunkRva=0x3430`） | 整个 burst 在 SDK 时间域用**固定锚点+固定步长**重算每帧 deadline；修掉"迟到即追加完整间隔"的正反馈慢启动；过期时隙交给 native/Present，最多 3 帧可追赶、不跨 burst 拖欠 |
| QPC 兜底 | `PaceFrame()` | provider 无可用 scheduler 时按 QPC 给中间帧最小间距，同样有界追赶 |
| 被动观测 | `outputProfiler` + `PresentationIntervals.h` | 512 条有界记录，仅统计成功且连续的输出提交间隔（p50/p95/p99），不改 native 行为 |
| 事务安装/回滚 | `XeSSFGPatchTransaction.h` + `XeSSFGCompatibility.h::Lease` | 预检全部位置→写→回读校验→失败整体回滚；`Release(workersStopped && activeCallbacks==0)` 才撤销；销毁失败即 poison |

关键正确性点（来自 `20260914-xessfg-startup-pacing-investigation.md`）：
- §4.2：SDK 内部"迟到就追加完整输出间隔"会与受背压污染的周期估计形成**正反馈慢启动**；
- §7.1：正式修复改为**有界追赶 + 固定锚点**，不把过期当 `now+I`、不跨 burst 携带时间债务；
- §7.2：bootstrap 用较短样本、3 个以上用滚动中位；`sourcePeriodNs` 优先取**独立于呈现的源周期**。

---

## 4. 我们现有节奏实现的缺陷清单（对照参照实现）

> 每条给"我们现状（文件/行号）→ 参照做法 → 影响"。这些是 §5 方案的直接动因。

**D-P1 批内逐帧节奏完全缺失**（核心）。
现状：`xess_fg_backend_win.cpp::present()` 一次/真帧；`thread_present` 只做外层网格。
参照：`ScheduleFrame`→`SchedFn` 把中间帧逐帧交给 provider 调度器。
影响：x3/x4 中间帧挤压 = 用户观察到的根因。

**D-P2 输入周期估计没有"防自激"的严格估计器**。
现状：`PresentBudget`（`present_budget.h`）16 样本中位 + 死区 + 非对称斜坡；`consumer_v3`
用 `in_ring.mean()` 做 `ema_in_ms`、单次相邻 `d_ms` 直接进 `gap_ms`。
参照：`XeSSFGTiming` 用 9 样本滚动中位、bootstrap 取短值、**扣除上一轮同步 Present 内额外
pacing 等待**再估周期，并对"会话/代次/时间倒退/暂停/漏帧"分别重置。
影响：单慢样本或背压稀疏样本会污染预算 → 预算抖动 → 与网格不自洽 → 卡顿。

**D-P3 完全没有 deadline 修正（TsDetour 的职责）**。
现状：我们不触碰 SDK 内部 deadline 计算。
参照：`TsDetour` 用固定步长+固定锚点重写 burst 内 deadline，掐断正反馈。
影响：冷启动/扰动后可能"几秒~几十秒才升到目标帧率"（正是参照文档查到的慢启动），
我们可能误判为"预热"。

**D-P4 多节奏器打架（我们自己文档已承认）**。
现状：`27_CONSUMER_V3.md:14` 记 "B 网格 + XeFG pacer + credit → 反复打架"；
`thread_present` 用 `next_due` 网格 sleep（`wait_g - 0.5*gap_ms`）又同时设 `frameRenderTime`。
参照：**只接管批内间距，不叠加第二套基础限速**；保留官方调度器的等待，避免同帧重复等待。
影响：语义重叠 = 重复等待 / 相互抵消。

**D-P5 网格与预算一致性脆弱**。
现状：`consumer_v3:1166-1172` `n=floor(vbs+0.15)` 夹 `[k,k+1]`、`gap_ms=max(n·vblank, d_ms)`，
`d_ms` 用单次差而非中位。
参照：`unit` 用独立/归因周期（滚动中位）；每批固定步长，新批重锚。
影响：波动输入下 `gap_ms` 抖动直接写进 `frameRenderTime`，批间相位漂 → 观感卡。

**D-P6 无"批内过期时隙有界追赶"语义**。
现状：`consumer_v3:1409-1413` 只在**外层网格**做"落后超一格就重锚到 now+gap"。
参照：批内过期交 native/Present 消费，最多 3 帧可追、不跨 burst 拖欠。
影响：外层能重锚，批内无对应机制 → 批内要么被 pacer 排好、要么挤压，没有中间态。

**D-P7 中间帧没有 QPC 兜底**。
现状：无。
参照：`PaceFrame` 在无可用 scheduler 时给中间帧最小间距。
影响：provider 某些版本/状态（`SchedulerUsable` 不成立）时无兜底，只能吃挤压。

**D-P8 Present 呈现语义与节奏耦合、诊断改写易混入常态**。
现状：`c.pres_sync` / `vrr_host.h` 的 V1/V2/Immediate 与网格 sleep 混在一条路径
（我们自己 E6 已记"诊断性 Present 改写混入常态"）。
参照：hook 回调**不改** native present 的 sync/flags，只在批内重排。
影响：诊断/常态边界模糊，容易引入非预期呈现语义变化。

**D-P9 缺"批内提交间隔"的可观测性（这也是问题难解的一半原因）**。
现状：只有 `present_us_sum/max`、`smt.on_present(now_us)`（**真实 Present** 间隔）。
参照：`outputProfiler` 在 present thunk 里被动记录**每个输出**的提交间隔（有界 512 + 分位）。
影响：拿不到中间帧提交间隔 → 无法量化"批内是否均匀"，改也改不明。

**D-P10 `sourcePeriodNs` 语义缺失**。
现状：无此概念。
参照：`TsDetour`/`PaceFrame` 的步长优先取 `sourcePeriodNs`（独立于呈现的源周期），
SDK ring 中位仅作回退。
影响：不接则 deadline 修正退化为用 SDK 受背压污染的估计，回到正反馈。
**我们恰好有更好的源**：生产者游戏时钟 qpc 输入间隔（`InputIntervalRing`）——见 §5.4。


---

## 5. 接入方案设计

### 5.1 模块划分（自有重写，不复制参照源码）

新增（Windows 专用，全部落在 `src/fg/` + `include/mgpu/fg/`，遵循 P0-4 "不复制旧仓/第三方源码"）：

| 文件 | 职责 | 来源性质 |
|---|---|---|
| `include/mgpu/fg/xefg_pacing_win.h` | 节奏核心：`Detour`/`ScheduleFrame`/`PaceFrame`/`TsDetour`/`SchedulerUsable`、per-thread 时序状态、`outputProfiler`（有界间隔记录） | 按 `XeSSFGPacing.h` **逻辑等价重写**（GPL-3.0 声明） |
| `include/mgpu/fg/xefg_patch_win.h` | 事务式补丁：`Patch`/`Preflight`/`Write`/`InstallPatches`/`RestorePatches`（含页属性、指令缓存、失败回滚+校验） | 按 `XeSSFGPatchTransaction.h` + `XeSSFGCompatibility.h::ImageBackend` 重写 |
| `src/fg/xefg_pacing_install_win.cpp` | 身份校验（哈希/PE/size + 四处 native 序言）+ `Acquire/Release` 生命周期 + `sourcePeriodNs` 注入点 | 综合 `XeSSFGCompatibility.h::Lease/_Install` |

复用我们已有的解锁：`include/mgpu/fg/xefg_unlock_win.h`（站点 `0x1A45C2 / 0x1A517D /
0x20973B / 0x1A5DE4 / 0x21B86B` + `libxell 0x00D1C9`）与 `XessFgBackend::set_interp()`
（`SetNumInterpolatedFrames`）。**解锁与节奏是两件事**，方案只新增节奏三 hook，不引入
Magpie 自己的解锁补丁。

### 5.2 生命周期（挂 `XessFgBackend`）

1. `InitFromSwapChainDesc` 成功、拿到 handle 后、warming/present 前：
   `xefg_pacing::acquire(libxess_fg_module, multiplier)`：
   - 校验哈希 + PE + `SizeOfImage` + 四处 native 序言（§2）；
   - 仅在"非 Intel 原生 & multiplier∈{3,4}"时安装 3 个 thunk（`Present/Sched/Timestamp`）；
   - 2×/Intel 原生路径只装 **Present（被动观测）**、不开节奏补丁（对齐参照 `Lease`：原生 2x 不改行为）。
2. `SchedulerUsable` 判定走 native 调度还是兜底；provider 版本不匹配即拒绝，回退到"仅解锁+预算"。
3. `DestroyContext` **之前**：`release(workersStopped && activeCallbacks==0)` 再回滚；销毁失败 poison。
4. 同一进程内切倍率（3×↔4×↔2×）按"停提交→排空 GPU→释放链→销毁上下文→恢复→重建"序列，参照 §6.2。

### 5.3 hook 接线（与我们现有 present 顺序对齐）

我们现有顺序（`consumer_v3:1303-1383`）：`tag_res(MV/DEPTH/HUDLESS)`→`tag_constants`→
`set_present_id`→`Present`。接管**不改这一顺序**，只：
- Present 走的是 `xefgSwapChainD3D12GetSwapChainPtr().Present()`，命中被 hook 的内部 present thunk → `Detour` 用 `_ReturnAddress()` 判定是否为 burst 循环内中间帧；
- 命中且 `SchedulerUsable` → `ScheduleFrame` 交回 `SchedFn`；
- 未命中 / 最后一帧 → 保持原有语义（`ProviderPacesLastFrame` 判据避免重复等待）；
- 无可用 scheduler → `PaceFrame`（QPC 兜底，有界追赶）。

**D-P8 的落实**：hook 内**绝不**改 `sync_interval/flags`，我们的 `present()` 保持现状即可。


### 5.4 `sourcePeriodNs` 接线（双卡优势点）

参照用 WGC 捕获间隔（受背压污染，文档 §4.1 明确要规避）。我们改为：

```cpp
// 每个 burst 前刷新（consumer thread_present 里，p.qpc_us 已知）
sourcePeriodNs.store(static_cast<int64_t>(in_ring.median() * 1e6));  // ns，游戏时钟输入中位
```

- `in_ring`（`InputIntervalRing`）本就来自**生产者游戏时钟 qpc**，不受我们 Present 阻塞自激影响；
- 这正是 `26_CONSUMER_V2.md` 自己总结的"只有生产者 qpc 差才看得见台阶"；
- 保留 `XeSSFGTiming` 式的会话/代次/暂停重置语义，套在我们的 `ring.generation()` /
  `measure` 事件上。

### 5.5 与现有 grid / budget / pacer 的职责去重（关键）

按参照原则"**只接管批内间距，不再叠加第二套基础限速**"，重新划清分工：

| 层 | 谁负责 | 我们怎么改 |
|---|---|---|
| 外层真实帧节拍（多久调一次 Present） | 我们的 `next_due` 网格 / `PresentBudget` | **保留**，改为**只做"上限对齐"**（不早于 `n·vblank`），不再试图管批内 |
| 批内中间帧节拍 | **新接管层 `SchedFn`/`PaceFrame`** | 新增；本方案补的能力 |
| SDK deadline | `TsDetour` | 新增；掐正反馈慢启动 |
| 低延迟/基础限制 | XeLL（已挂） | 不动，避免重复限速 |
| `frameRenderTime` | `PresentBudget::feed()` | 保留为"这批摊多久"的**跨批预算提示**，不再假装它管批内 |

即：`frameRenderTime` 与网格仍管**批间**，接管层管**批内**，两者不再语义重叠（消除 D-P1/D-P4）。

### 5.6 开关与安全降级

- `MGPU_XEFG_PACING=off|observe|takeover`（默认 `observe`）：
  - `off`：不装任何 hook；
  - `observe`：只装 Present 被动观测（拿批内提交间隔，不改行为，用于 A/B 基线）；
  - `takeover`：装三 hook。
- 任一身份/字节预检失败 → 自动降级 `observe` 或 `off`，日志回显实际生效值与原因，绝不静默。

---

## 6. 需要适配 / 扩展的点

1. **范围 x3/x4**：参照 `PaceFrame`(`multiplier<=2 return`)、`TryPace`(`count∉[2,3] return`) 限 3×/4×。
   我们若要 5×/6×需放宽 `count` 上限并重测；首期对齐 x3/x4（用户目标），5×/6× 单列里程碑。
2. **双卡无关性**：补丁作用在**消费端进程**的 libxess_fg，与渲染/显示卡无关；我们走
   `InitFromSwapChainDesc + GetSwapChainPtr().Present()` 正命中被 hook 的 present thunk。
3. **VRR（`28_VRR_HOST`）**：接管层只重排批内、不改 sync/flags，与 V1/V2/Immediate 选择正交；
   但 VRR 下 deadline 的"追赶"要更保守——`28_VRR_HOST.md` §670 已记"XeFG pacer 可能把 D
   量化到 vblank"，接管后我们用独立 `sourcePeriodNs`，需对照 `out_meas vs out_decl` 复核。
4. **Vsync 阻塞与追赶冲突**：`consumer_main` 若用 `Present(1,0)`，中间帧 present 阻塞会让
   `PaceFrame` 的 QPC 目标失效——接管层需在 `sync!=0` 时让位给驱动（参照本就不覆盖 Vsync 语义）。
5. **RTSS/外部限帧**：参照 §6/§11 记录 RTSS 多帧下的注入崩溃是**独立问题**，不在本方案内，
   但接管后中间帧提交变多，需回归 RTSS 组合（见 §7 验收）。


---

## 7. 验收 / A-B（判据必须是"显示/提交间隔"，不是 framesPresented）

1. **三组对照**（参照 §7 次序）：
   - A `off`：现有（仅解锁 + budget）；
   - B `observe`：解锁 + 只观测（拿批内提交间隔基线）；
   - C `takeover`：解锁 + 三 hook。
   三组都用相同输入（30/45/60fps 稳定 + 波动、35~40fps 边界、4K）。
2. **核心量化指标**（直接进 `tools/metrics` 分析器，扩 `output_stats`）：
   - **批内提交间隔** p50/p95/p99（来自 `outputProfiler`）→ C 应显著收敛、无"双峰挤一格"；
   - 批间 `spacing`、`CV`、`run_max`；`out_meas vs out_decl` 偏差 < 2%；
   - 冷启动"首帧→达到目标帧率"的样本数（验证 D-P3 慢启动被掐断）；
   - `extraWaitNs`（自身等待）与 `schedulerCalls/outputCalls` 比值（确认接管真的在跑，且没重复等待）。
3. **慢启动回归**：4× 冷启动，前 120/240 次提交时间（参照实测 4× 从 ~10s 修到 ~3s）。
4. **显示事件旁证**：ETW/PresentMon 可用则核对真实显示间隔/丢帧/重复帧；不可得时**明确保留缺口**，
   不以 `framesPresented` 冒充"均匀上屏"。
5. **稳定性**：3×↔4×↔2× 同进程反复切换、暂停/恢复/尺寸变化、SDR/HDR、VRR 开关、RTSS 开关。

---

## 8. 风险与回退

| 风险 | 处置 |
|---|---|
| 商业 DLL 内存改写 | 与现有 `xefg_unlock_win.h` 同类；仅改进程内存、磁盘 DLL 不动；保留"个人研究/可能违反 EULA"口径 |
| 许可证 GPL-3.0 | 根 `NOTICE` 已是 GPL-3.0；接入需补 `XESSFG-COMPATIBILITY-NOTICE` 式出处/改动声明 |
| 版本漂移 | 身份三重校验失败即拒绝；不猜测补丁；`observe/off` 兜底 |
| 生命周期/线程 | `activeCallbacks` 计数 + `Release(workersStopped)`；hook 内不抛异常、不做格式化日志 |
| 双卡/VRR 新暴露 | 首期 `observe` 先拿基线数据，`takeover` 灰度；VRR 单独回归 |
| 回退 | `MGPU_XEFG_PACING=off` 一键回到当前实现；补丁事务本身可整体回滚 |

---

## 9. 里程碑（**单卡版基线，已被 §12.9 双卡版取代**，保留作演进记录）

> ⚠ 本节按单卡假设排期（尤其 P29-3 把 `sourcePeriodNs` 接"观测间隔"、未含 WGC lane 前提）。
> **实际执行以 §12.9 的 P29-G0..G6 双卡版为准。**

| # | 内容 | 验收 |
|---|---|---|
| P29-1 | `xefg_patch_win.h` + `xefg_pacing_install_win.cpp`：身份校验 + 事务安装/回滚（`observe` 模式，只装 Present） | 单进程反复安装-恢复；拿到批内提交间隔基线 |
| P29-2 | `xefg_pacing_win.h` 核心：`Detour/TryPace/ScheduleFrame/PaceFrame/TsDetour` + `outputProfiler`（逻辑等价重写） | 3×/4× `takeover` 下 `schedulerCalls>0`、批内 p99 收敛 |
| P29-3 | ~~`sourcePeriodNs` 接 `InputIntervalRing`~~ → **改见 §12.3：锚 `tick`** | — |
| P29-4 | 与 grid/budget 去重（§5.5），三组 A/B + 指标落 `tools/metrics` | A/B 报告：C 相对 A 批内 p95/p99 明显下降、无回退 |
| P29-5 | 5×/6× 扩展评估（放宽 `count` 上限 + 重测） | 单列，x3/x4 稳定后再做 |
| P29-6 | 稳定性矩阵（切倍率/HDR/VRR/RTSS）+ 文档 & 部署 | 可灰度开关上线，off 一键回退 |

---

## 10. 与既有文档的关系

- 本方案**补充** `26_CONSUMER_V2` §26.20 / `27_CONSUMER_V3`：此前 `frameRenderTime` 被当作
  批内节奏的唯一手段；今后它只负责**批间预算**，批内交给 §5 接管层（消解 D-P1/D-P4）。
- `28_VRR_HOST` 的 V1/V2/Immediate 选择与之正交；接管不改 sync/flags（消解 D-P8）。
- `19_METRICS` 增补"批内提交间隔"数据源（`outputProfiler`，消解 D-P9）。
- 源周期估计向 `XeSSFGTiming` 对齐（消解 D-P2），并因双卡改用生产者游戏时钟（优于 D-P10）。


---

## 11. 双卡专章（本文重点：双卡语境下的重估）

> §1–§10 主要以"单卡参照实现"为背景。我们**不是单卡**：游戏渲染在渲染卡（NVIDIA），
> XeFG/Present 在显示卡（AMD）的**独立进程**。这既不影响补丁落点，却**彻底改写**了
> 反馈环拓扑与"输入节奏质量"的归属。下面是双卡语境下必须重估的点。

### 11.1 补丁落点：双卡下依然成立，且更像参照环境

- 真正驱动**显示器**的 XeFG 跑在**消费端进程（显示卡）**：`GetSwapChainPtr().Present()`
  → 消费端 libxess_fg 的 present thunk。节奏 hook 装在这里，位置不变。
- 我们的消费端就是一个"**外部捕获 → 自持交换链 → XeFG → 呈自己的窗口**"的进程
  （`27_CONSUMER_V3.md` §27.2；`consumer_v3_win.cpp:1929` 自建链、`:2031` WS_POPUP）。
  这与 Magpie 的形态**同构**——所以补丁的目标环境（外捕+XeFG 自持链）与我们一致，不是牵强套用。
- 结论：**双卡不改变"要不要/能不能"装批内节奏接管**；改变的只是"副作用往哪走"。

### 11.2 双卡独有的反馈拓扑：节流走 credit/环，不走 Present 阻塞

单卡（Magpie/OptiScaler）：Present/GPU 与游戏渲染**共用同进程同队列**，present 里加
等待会**直接**拖慢游戏 → "捕获间隔"与"Present 间隔"耦合 → §4.2 慢启动正反馈成立。

双卡（我们）：消费端 present 的等待**不拖慢游戏**（不同进程/队列/GPU）。游戏的唯一节流是
`ProducerLimiter`（`producer_limiter.h`，`tick = k/refresh`）+ `CreditGate`
（`credit_gate.h`，`in_flight_max ∈ [2,6]` 基于 `DfSync.df_presented_seq` 反压）。

⇒ 双卡里**慢启动/正反馈若存在，走的是另一条链**：

```text
消费端 pacing 变慢
   → 环收敛变慢（consumed 推进慢）
   → CreditGate 在 in_flight_max 处节流 producer（发布前等 ack）
   → producer 发布间隔变大（frames[].frame_qpc 差分变大）
   → 若 sourcePeriodNs 取"观测差分" → 变大
   → TsDetour/PaceFrame 步长变大 → 消费端更慢   ← 闭合，正反馈
```

**这是双卡专属风险，且与单卡的慢启动机制不同。** 缓解见 §11.3。

### 11.3 `sourcePeriodNs` 在双卡的锚点选择（关键修正）

§5.4 说接"生产者游戏时钟输入中位"。双卡更精确的锚点是**限帧器目标 tick**：

- `sourcePeriodNs` 的语义是"**一个真实输入帧代表的源周期**"。XeFG 把它除以 `(count+1)`
  得到"每个生成帧的步长"。我们想要"每生成帧 = 1 vblank"，即
  `sourcePeriodNs / (k) = vblank ⇒ sourcePeriodNs = k·vblank = tick`。
- `tick = k/refresh` 由**已发布的 pace（k、refresh）**直接推导，**不经过** credit/环这条
  反馈通道 → 天然免疫 §11.2 的正反馈。
- 因此双卡首选：

```cpp
// 每个 burst 前，用限帧器目标而不是"观测差分"
const int64_t tickNs = (int64_t)llround(1e9 * (double)pace.k / (double)refresh_hz);
sourcePeriodNs.store(tickNs);                       // 首选：免疫 credit 反馈
// 回退（无 pace / 1X / 观测更接近真实且无积压时）：InputIntervalRing 中位
```

- `InputIntervalRing`（`p.qpc_us` 差分）**也能用**，但它是**credit 下游**的观测量——
  只在"环未积压（backlog==0）且 credit 未 stall"时才采信，否则回退到 tick。
- 这就是双卡相对参照实现的一个**结构性优势**：我们有"游戏节流的唯一权威目标 tick"
  这个干净锚点，而 Magpie 只能从被 WGC/背压污染的捕获间隔里估。

### 11.4 双卡专属缺陷清单（D-G，叠加在 §4 的 D-P 之上）

**D-G1 反馈改走 credit/环**：见 §11.2。缓解：`sourcePeriodNs` 锚 `tick`（§11.3）；
takeover 第 7.2 类"慢启动"回归要在**双卡**上重测（不能照搬单卡数据）。

**D-G2 输入节奏质量不归 takeover 管**：`acc_p50≈tick`（producer 限帧精度）、
`copy_wait_p50/p95`（跨卡拷贝）、**WGC `MinUpdateInterval`（约合成率，~60fps 封顶）**
（`wgc_capture_win.cpp:133-147`）都是**输入侧**。takeover 只修"批内输出间距"，修不了
输入抖动。⇒ 验收必须**分两轴**：输入侧（限帧/拷贝/WGC）与批内输出侧（takeover）。

**D-G3 WGC 颜色节流与 MV/depth 环解耦 → 配对风险**：颜色走 WGC（≤合成率、池可能
"丢中间留最新"，参照 §4.1），MV/depth 走环（不受 WGC 限）。takeover 的等待若让消费端
变慢，WGC 池会积压丢帧而环仍齐 → **marker 12-bit 配对失配 → 本帧退 1X → 抖**。
⇒ 硬约束：**pacing 等待期间必须持续 drain WGC**（当前 `thread_present` 只在 loop 顶部
`drain_wgc`，mid-loop 的 `sleep_for` 期间不 drain —— 需把等待改成分片、片间 drain；或
让 WGC 走独立 lane 线程持续排空，见 `lane_c`，`consumer_v3_win.cpp:334/719`）。

**D-G4 `Present(0,0)` 即时呈现 = 批内挤压的前提**：`pres_sync` 默认 0（`consumer_v3:1961`），
即时/tearing 下中间帧**没有 vblank 自然间距**，libxess_fg 会尽快吐出 → 挤压。若改
`sync=1`，provider 每个中间 present 阻塞在 vblank，天然间距，但延迟 k·vblank 且**阻塞消费
线程**。⇒ takeover 必须**按 `pres_sync` 门控**：
- `sync==0`（即时/tearing/VRR 目标态）：**需要对批内接管**，否则挤压；
- `sync!=0`（vsync）：让驱动/provider 排，takeover 的 `PaceFrame` 应让位（避免双重等待）。

**D-G5 延迟预算与 credit 深度冲突**：双卡已有多级流水（WGC 滞后 + 环深度 `in_flight_max`
+ 解码 + pacing wait）。takeover 等待发生在**帧已入环之后**，会增加"渲染→显示"延迟；
与 `in_flight_max`（2..6）耦合。⇒ 需给契约：**pacing 命中时环应处于未满稳态**
（backlog==0），否则先不 pace（`re_time` 里已有 `!backlog` 判据），避免在"环涨满"
时再叠加等待 → 延迟爆 + D-G1 反馈。

**D-G6 跨进程时钟**：`frames[].frame_qpc_ms` 由 producer 写、consumer 读；QPC 全系统统一，
可直接比较；但**只看差分**（`InputIntervalRing` 已是差分），不要用绝对值（跨进程传播延迟）。

**D-G7 单线程下 pacing 等待会冻结整条消费循环**：`27_CONSUMER_V3.md` 的单线程契约里，
在 present 路径加长 sleep 会同时停掉 **WGC drain / 叠加窗置顶 / 消息泵 / 指标**。
⇒ 等待必须"**分片 + 可打断**"，片间维持 drain/置顶，不能整段阻塞。

### 11.5 双卡下 "Present 阻塞即节奏" 需要修正的认知

`27.2`/`lock_frame` 说"Present 阻塞即节奏"——这依赖 `SetMaximumFrameLatency(1)` 让
Present 在显示卡 GPU 呈现队列满时**阻塞**（实测 present 3.9~5.1ms）。这在双卡仍然成立，
**但它只给到"真实帧"粒度**：它让"多久调一次 Present"有背压，**完全管不到 libxess_fg 一次
Present 内部那 k-1 张中间帧的间距**。所以：
- 真实帧节拍：`SetMaximumFrameLatency(1)` + present 延迟（已有）当节奏；
- **批内节拍：空挡 → 正是 takeover 补的**。
这也解释了为什么 §1 的遗漏在双卡里更致命：`Present(0,0)` 直呈本就没有 vblank 兜底间距。

### 11.6 落地调整（对 §5 的增补）

1. `sourcePeriodNs` 取值改为**优先 `tick=k/refresh`**，`InputIntervalRing` 仅在
   `backlog==0 && credit.stalls==0` 时作回退（§11.3）。
2. pacing hook **仅在 `pres_sync==0` 且 `multiplier∈{3,4}` 时装**（§D-G4）；
   `sync!=0` 时只保留 `observe`。
3. pacing 等待**分片化**，片间 `drain_wgc` + 叠窗置顶巡检（§D-G3/D-G7）；
   或复用 `lane_c` WGC 线程持续排空，主线程等待不阻塞颜色供给。
4. 与 credit 联调：pacing 生效时监控 `ring backlog`、`credit.stalls`；若上升则动态
   **降低 in_flight_max 或暂停 takeover**（防 D-G1/D-G5）。
5. 验收**分两轴**（§11.7），不把输入侧抖动误记为"批内没修好"。

### 11.7 双卡验收轴拆分（避免误判）

| 轴 | 指标 | 归属 | 期望 |
|---|---|---|---|
| 输入侧 | `acc_p50≈tick`、`copy_wait_p50/p95`、WGC `captured_hz` | producer/WGC | 输入抖动小且不因 takeover 变差 |
| 批内输出侧 | `outputProfiler` 批内提交间隔 p50/p95/p99 | **takeover** | C 组显著收敛、无双峰挤一格 |
| 批间/端到端 | `out_meas vs out_decl`、`spacing CV`、`run_max` | grid+budget+takeover | 偏差 <2%，游程短 |
| 反馈安全 | `ring backlog`、`credit.stalls`、`extraWaitNs` | 联调 | takeover 开启后不升 |

> 判据红线：**只有"批内输出侧"变好且"输入侧/反馈安全"不变差**，才算 takeover 在双卡
> 上"应用成功"。只看 `df_out_hz` 或 `framesPresented` 会被 D-G2 误导。

### 11.8 一句话结论

双卡**不改变**"要不要装批内节奏接管"（落点仍是消费端 XeFG present thunk，且更像 Magpie 环境），
但**改变了它的安全边界**：`sourcePeriodNs` 必须锚到限帧器 `tick`（而非 credit 下游观测）、
hook 要按 `pres_sync` 门控、等待要分片且不饿死 WGC、并与 `in_flight_max` 联合调参。
双卡里"批内挤压"和"输入抖动"是**两件独立的事**，takeover 只负责前者，验收必须分轴。


---

## 12. 落地实施计划（双卡版，v2 —— 取代 §5/§9 的单卡假设）

> 定位：§1–§10 是"机制 + 单卡背景"的方案；§11 是双卡分析。**本节是可执行的落地方案**，
> 与 §11 的分析结论一一对应。凡与 §5/§9 冲突处，**以本节为准**（§5 保留为机制参考）。
> 前提事实（已核实于当前 `consumer_v3_win.cpp`）：消费端present是**单线程**——
> `thread_present`（`:2263` 启动）在同一个循环里做 `drain_wgc`(`:1060`) + `capture_once` +
> `present`(`:1383`)；独立 WGC lane `thread_capture_lane`(`:721`) **存在但未启动**。
> 这直接决定了双卡的硬边界 B3。

### 12.1 三条硬边界（双卡铁律，不可违反）

| 编号 | 铁律 | 依据 |
|---|---|---|
| **B1 时钟锚点** | `sourcePeriodNs` **必须** = 限帧器目标 `tick = round(1e9·k/refresh)`（ns）；`InputIntervalRing` 观测差分**只能**在 `backlog==0 && ack_age<阈值` 时作回退，绝不无条件用 | §11.2/§11.3（切 credit 反馈） |
| **B2 呈现门控** | takeover 仅当 **`pres_sync==0`（即时/tearing）且 `multiplier∈{3,4}`** 时安装；`pres_sync!=0` 或 2× 只装 `observe`（Passive Present） | §D-G4（sync=1 由驱动/provider 排，避免双重等待） |
| **B3 WGC 独立** | takeover 启用时，WGC 颜色抓取**必须**跑在独立 lane 线程持续 `drain`，**present 线程的 pacing 等待不得阻塞 WGC**；否则 WGC 池丢帧、marker 配对失配 → 退 1X → 抖 | §D-G3/§D-G7 + 单线程事实（`:1060`/`:1383` 同线程） |

### 12.2 文件与模块（新增 / 改动）

**新增（自有重写，GPL-3.0 声明，不复制第三方源码）**
- `include/mgpu/fg/xefg_patch_win.h` — 事务式补丁（`Patch/Preflight/Write/Install/Restore`）。
- `include/mgpu/fg/xefg_pacing_win.h` — 节奏核心（`Detour/ScheduleFrame/PaceFrame/TsDetour/
  SchedulerUsable`、`outputProfiler` 有界间隔环）。
- `src/fg/xefg_pacing_install_win.cpp` — 身份校验（hash/PE/size + 四处 native 序言）+
  `Acquire/Release` + `sourcePeriodNs` 注入。
- `include/mgpu/runtime/pacing_governor.h` — **纯逻辑、可 Linux 单测**的双卡安全治理器
  （输入 backlog / ack_age / extraWait 速率；输出 `{allow_takeover, reason}`）。

**改动**
- `src/fg/xess_fg_backend_win.cpp` / `.h`：`enable_pacing(mode, multiplier, pres_sync)`
  接线 + `set_source_period_ns(int64_t)`；`present()` 语义不变（不改 sync/flags）。
- `src/runtime/consumer_v3_win.cpp`：
  1. **启动 WGC lane**：把 `c.cap.next`→`colour.update` 从 `drain_wgc`(present 线程) 迁到
     `thread_capture_lane`（B3 前提）；present 线程只读已就绪颜色。
  2. `thread_present` 每 burst 前：`sourcePeriodNs.store(tickNs)`、`frameRenderTime=gap_ms`
     （批间预算，保持现状）；按 B2 计算并在时态/k 变化时 `enable_pacing(...)`。
  3. `pres_sync` 或 `k` 变化事件里做一次 governor tick。

### 12.3 时钟与数据接线（双卡数据表）

| 量 | 产生者 | 消费者 | 双卡接线 |
|---|---|---|---|
| `tick=k/refresh` | 消费端 `ConsumerControl`（已发布 pace） | `sourcePeriodNs` | 每 burst 前本地算，最干净（B1） |
| `frameRenderTime=gap_ms` | `PresentBudget` | XeFG（真实帧预算） | 保持现状，管**批间** |
| `InputIntervalRing`（producer qpc 差） | 消费端 `in_ring` | governor/回退 | 仅 `backlog==0` 采信（B1） |
| ring backlog（`published-consumed`） | 消费端环 | governor | 双卡反馈的**早期信号** |
| ack_age（`now - presented_qpc`） | 消费端 | governor | 停滞 → 暂停 takeover |
| `outputProfiler` 批内间隔 | present thunk | 指标/验收 | 唯一"批内均匀度"真值 |


### 12.4 生命周期与线程（双卡）

1. **安装时机**：`InitFromSwapChainDesc` 成功、拿到 handle 后、warming/present 前；
   仅当 B2 门控通过才装 3 hook，否则退回 `observe`（只装 Present）。
   - 前提：WGC lane 已在运行（B3）；present 线程为 XeFG 的**唯一** API 写者。
2. **释放时机**：`DestroyContext` **之前**；`workersStopped` = **present 线程已退出其 present
   循环并 join**（`tb.join()`）+ XeFG SDK worker 无在途回调（`activeCallbacks==0`）；
   否则 poison，本进程不再重建。
3. **切倍率 3×↔4×↔2×**：停 present 循环 → 排空 GPU（等 `pres_fence`）→ 释放代理链引用 →
   `DestroyContext` → 恢复 thunk → 重建 → 重新按 B2 决定是否装。全程不得在有回调时写 thunk。
4. **WGC lane 独立**是**可单独先行**的改善（即使不装 takeover）：把 `drain_wgc` 从 present
   线程迁到 `thread_capture_lane`，本身就消除"present 阻塞饿死 WGC"这一类双卡抖动。

### 12.5 门控矩阵（B2 落地表）

| pres_sync | multiplier | 状态 | 安装内容 | 说明 |
|---|---|---|---|---|
| 0（即时/tearing） | 2 | Run | `observe` | 单插帧，不改节奏 |
| 0 | 3 / 4 | Run | **`takeover`** | 三 hook + sourcePeriodNs=tick |
| 1（vsync） | 2/3/4 | 任意 | `observe` | 驱动/provider 按 vblank 排，避免双重等待 |
| 任意 | 3/4 | MEASURE/1X | `observe` | 不进 RUN 不做批内接管 |
| 任意 | 任意 | 预检失败 | `off` | 身份/字节不符即降级并日志回显 |

### 12.6 运行时安全治理器 `pacing_governor`（双卡）

纯逻辑，挂在 present 线程 100ms tick 上；输出 `allow_takeover`：

- **输入（消费端可观测）**：`backlog = published-consumed`、`ack_age_ms`、
  `extraWaitMs/批`、WGC `captured_hz` 相对源是否掉档。
- **规则（带迟滞）**：
  - `backlog >= 上阈` 连续 N 拍 或 `ack_age_ms > 200` → **暂停 takeover**（回 `observe`），
    记 `governor_pause`；
  - 稳定后 `backlog <= 下阈` 连续 M 拍 → 恢复；
  - `extraWait > tick` 持续 → 记录（说明 provider 在重复等待，回调 B2/参数）。
- **不做的事**：governor **不去改 producer 的 `in_flight_max`**（那需要新协议字段，v1 不做）——
  只做"消费者侧暂停/恢复 takeover"，最小侵入、可立即回退。producer credit 深度调优留 P29-G6。

### 12.7 等待形态与耗时

- `PaceFrame`/`TsDetour` 的等待**发生在 present thunk 内**，无法从内部 drain WGC →
  这正是 B3 要求 WGC 走独立 lane 的原因。
- `TsDetour` 步长用 `sourcePeriodNs=tick`（B1），固定锚点+固定步长、有界追赶（≤3 帧、
  不跨 burst 拖欠）；`PaceFrame` 同样有界、过期不补 `now+I`。
- 忙等仅在末段（<200µs 用 `YieldProcessor`），其余 `Sleep(0)`；全程无格式化日志
  （统计走 `outputProfiler` 有界记录，异步汇总）。

### 12.8 职责表（双卡最终分工）

| 层 | 负责 | 落点 | 是否改动 |
|---|---|---|---|
| 输入节流 | `ProducerLimiter`(tick) + `CreditGate` | 游戏进程(producer) | 不动 |
| 颜色供给 | WGC | **独立 lane 线程持续 drain** | **改：启动 lane** |
| 真实帧节拍 | Present 延迟 + `SetMaximumFrameLatency(1)` + 网格/预算 | 消费端 present | 基本不动 |
| 批内生成帧间距 | **takeover `SchedFn`/`PaceFrame`** | 消费端 libxess_fg thunk | **新增** |
| SDK deadline | `TsDetour`(`sourcePeriodNs=tick`) | 消费端 thunk | **新增** |
| 批间预算提示 | `frameRenderTime=gap_ms` | 消费端 | 不动 |
| 安全治理 | `pacing_governor` | 消费端 | **新增** |


### 12.9 分阶段落地（P29 双卡版里程碑，取代 §9）

| 阶段 | 内容 | 验收门（双卡，四轴，见 §11.7） |
|---|---|---|
| **P29-G0**（✅ 代码已落地） | **启动 WGC 独立 lane**（`thread_capture_lane`，`MGPU_XEFG_WGC_LANE=1`），present 线程不再 drain | WGC 不再因 present 阻塞丢帧；`pair_exact` 不降；`captured_hz` 达标 |
| **P29-G1**（✅ 代码已落地） | `observe`：装 Present 被动观测（`xefg_pacing_win.cpp`），收集批内提交间隔基线 | 有 `outputProfiler` 数据；backlog 稳态；pairing/credit 不劣化 |
| **P29-G2**（✅ 代码已落地） | `takeover`（B2 门控）：3 hook + `sourcePeriodNs=tick` | 批内 p95/p99 明显收敛；`backlog`/`ack_age` 不升 |
| **P29-G3**（✅ 代码已落地） | `pacing_governor`（`include/mgpu/runtime/pacing_governor.h`，含单测）联调（自动 pause/resume） | backlog 升高时能自动回 `observe`，恢复后回 `takeover` |
| **P29-G4**（待真机） | 双卡慢启动回归（4× 冷启动 120/240 次提交时间） | 对齐参照改善趋势（不照搬单卡数值） |
| **P29-G5**（待真机） | VRR/tearing / 切倍率 3↔4↔2 / RTSS / HDR 稳定性 | 无崩溃；off 一键回退；切倍率不残留行为 |
| **P29-G6**（待后续） | 5×/6× 评估（放宽 `count` 上限）+ producer credit 深度调优（需协议字段） | x3/x4 稳定后再做；单列 |

> **代码实现状态（G0–G3 已全部落地）**：`include/mgpu/fg/xefg_pacing.h` +
> `src/fg/xefg_pacing_win.cpp`（补丁事务 + 三 detour + outputProfiler + 身份校验）、
> `include/mgpu/runtime/pacing_governor.h`（纯逻辑 + `tests/test_pacing_governor.cpp`）、
> backend `enable_pacing/pacing_*`。
> **接线落点：以最新消费端 `src/runtime/vrr_host_win.cpp`（目标 `mgpu_vrr_host`）为主**——
> `MGPU_XEFG_PACING=off|observe|takeover`、init 后 `enable_pacing`、**VRR 版 `sourcePeriodNs = d_ms`
> （= 已喂的 frameRenderTime 批预算，每个生成帧步长 = d_ms/k，与预算同源不自激；不是固定 `k/refresh`）**、
> 每秒 `pacing_stats` + `pacing_governor`（宿主单线程无独立 WGC lane，故把 `n_drain_fail/n_ring_starve`
> 增长折进 overload 触发暂停，替代 lane）。
> **旧实验版 `consumer_v3_win.cpp` 也接了同一套**（其固定网格模型用 `sourcePeriodNs = k/refresh`），
> 但以 vrr_host 为准。
> **Linux 纯逻辑测试全绿（43/43）；Windows 编译 + G4–G6 真机待统一测试。**

> 顺序纪律：**G0 优先**（它是 B3 前提且本身独立改善）；G1 只观测不改行为，先拿到"批内是否
> 真的挤压 + WGC 是否被饿死"的双卡真值，再上 G2。**不得跳 G1 直接 takeover。**

### 12.10 验收门（双卡四轴红线）

沿用 §11.7，落地时作为 CI/真机门禁：
1. **输入侧**：`acc_p50≈tick`、`copy_wait_p50/p95`、WGC `captured_hz` —— takeover 前后**不得变差**。
2. **批内输出侧**：`outputProfiler` p50/p95/p99 —— `takeover` vs `observe` **必须收敛**。
3. **批间/端到端**：`out_meas vs out_decl` 偏差 <2%、`spacing CV` 下降、`run_max` 短。
4. **反馈安全**：`ring backlog`、`ack_age`、`extraWaitMs` —— takeover 开启后**不得上升**。
- **红线**：第 2 轴变好 **且** 1/3/4 轴不变差，才算双卡应用成功；只看 `df_out_hz` /
  `framesPresented` 会被 §D-G2 误导。

### 12.11 回退与开关

- `MGPU_XEFG_PACING=off|observe|takeover`（默认 `observe`）；`takeover` 仍受 B2 门控与
  governor 二次限制。
- `MGPU_XEFG_WGC_LANE=1|0`：WGC 独立 lane（P29-G0）单独可开关，便于 A/B 与回退。
- 补丁事务失败 → 整体回滚 → 自动降级 `observe/off`，日志回显实际生效值与原因。
- governor 触发 `governor_pause` 时，行为等价 `observe`，不等同崩溃，可自动恢复。

### 12.12 一句话

双卡落地的四条主线：**B1 时钟锚 tick**（切反馈）、**B2 按 pres_sync 门控**（避免双重等待）、
**G0 先把 WGC 拆到独立 lane**（不饿死配对）、**G1 先观测再接管**（拿双卡真值）。
四者共同保证 takeover 只动"批内输出间距"，不污染"输入节拍/配对/延迟"。

