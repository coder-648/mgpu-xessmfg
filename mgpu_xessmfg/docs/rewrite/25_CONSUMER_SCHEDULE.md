# 25 消费卡 XeFG 执行 + VRR 上屏：整体调度理论

> **v2 设计（线程 + 环 + 池 + producer credit）见 `26_CONSUMER_V2.md`。**
> 本篇是 v1 的调度原则（D 的真实来源、gate、starve、VRR）；v2 沿用同样原则，
> 但把“采集/准备”和“Present”拆到两个线程，并加入交换链等价的 credit。

> 本文不是“再修一两个参数”，而是把消费端当成一个**批调度系统**重新建模：
> 输入（producer 发布）→ 准备（颜色/MV/Depth/tag）→ XeFG Present（k 帧/次）
> → DXGI 交换链 → DWM/MPO → 面板（VRR 或固定刷新）→ 控制（FSM/限帧）。
> 目标：在“波动输入 + 固定倍率 k + VRR”下同时满足**计数、节奏、延迟**。

## 25.1 实体、时钟与容量

| 实体 | 时钟/容量 | 作用 |
|---|---|---|
| 游戏渲染/呈现 | 输入周期 `W_i`（抖动） | 决定 producer 发布时刻 `a_i` |
| producer 发布 | `frames_published` 计数 | 输入速率的**唯一可信来源**（不受消费者影响） |
| consumer 准备 | 每批一次（ms 级） | 颜色转换、MV/Depth copy/上采样、tag 录制 |
| XeFG Present | 一次 = `k = interp+1` 帧 | 库按 `frameRenderTime` 把 k 帧铺到交换链 |
| 交换链 | `BufferCount = B ≥ k+1` | flip 队列；不足会合并/丢帧 |
| DWM/面板 | `C_max`（如 240/120），VRR `[C_min, C_max]` | 实际 flip 与扫描输出 |
| 控制 | 250ms 节拍 | 三态、k 决策、pace 发布（只读 w） |

两个**不同的时间量**必须分开：

- `W_i`：第 i 个输入覆盖的真实时间（producer 发布间隔）；
- `D_i`：我们**告诉 XeFG** 的 `frameRenderTime`（这一批 k 帧应铺开的时长）。

理想：`D_i = W_i`，则输出帧间隔 `D_i/k ≈ W_i/k`，面板刷新率 `k/W_i`，
输出率 `k/W_i = k·f_in`，且 VRR 在 `[C_min, C_max]` 内可完全吸收 `W_i` 的抖动。

## 25.2 硬约束（任何实现都必须满足）

1. **不超供/不重叠到最小网格**：`s_i ≥ s_{i-1} + k / C_max`。
   上一批的 `D` 只是“告诉库铺多久”的提示，**不作为硬门**：
   输入抖动 ±0.5ms 时，用 `last_D` 做门会把整批推迟到下一个输入（50ms 空洞）；
   少量重叠（≤1 个抖动）交给 XeFG pacer，同时用 `flip_hz/(present×frames)` 监控合并。
2. **不超供**：`k / D_i ≤ C_max` ⇒ `D_i ≥ k / C_max`。这同时是生产者限帧的上限。
3. **不补重复**（VRR）：没有新输入就跳过这一拍，面板保持上一帧；
   `reuse_fill` 只能是显式 A/B。
4. **估计无自反馈**：任何用于排程的速率估计，**只能来自 producer 的发布时钟**。
   用“自己的 present/acquire 间隔”做目标会正反馈自锁
   （原版 v0.1.63 的 23 fps、我们两次 26/s、10/s 的教训）。
5. **Present 是唯一触碰交换链后缓冲的地方**；准备阶段不得占用后缓冲。
6. **MEASURE/1X 与 RUN 的呈现形态分离**：前两者等价于 1X（无 tag、无插帧、无 k）。

## 25.3 三种候选节奏（为什么前两种都不行）

| 方案 | 规则 | 失败模式 |
|---|---|---|
| A 固定网格 | `s_i = s_0 + i·k·vb_nominal` | 输入欠供时相位钉死：到点无帧 → 跳过/补重复；输入快于网格 → 空等。计数对、观感顿 |
| B 到达驱动 | `s_i = a_i + prep`，sync=1 | 输入抖动直接进呈现；晚 1 个 vblank 就被同步 Present 吞掉整批（120→100→91） |
| C 自适应批链（本文） | `s_i = max(a_i + prep, s_{i-1} + D_{i-1})`，`D_i = clamp(EMA_input, k/C_max, k/C_min)` | 需要可靠的输入估计与队列；见 25.4 |

方案 C 的本质：**网格由“上一批声明的真实时长”滚动生成**，而不是标称常数；
VRR 负责把 `D_i/k` 的间隔变成实际刷新率。

## 25.4 自适应批链（核心算法）

### 25.4.1 状态

```
last_start      s_{i-1}       上一批 Present 起点
last_D          D_{i-1}       上一批声明的铺开时长
ema_input       输入间隔估计（producer 计数差分，250ms，EMA 0.8/0.2）
queue           ready 批（slot/seq/arrival/W/常量），depth Q ≥ 2
```

### 25.4.2 每次决策（present thread）

```
gate_i = last_start + k_i / C_max                    // 最小网格（不超供）
ready_i = queue.head_ready_time                     // 批已准备好（fence 完成）
s_i    = max(gate_i, ready_i, now)                  // 最早可 Present 时刻
if (now < s_i)             wait(s_i)               // 高分辨率等待
if (queue empty)           skip_tick(); continue   // VRR：面板保持上一帧
publish_batch:
    D_i = clamp(estimate_W(queue.head), k_i/C_max, k_i/C_min)
    tag_constants(frameRenderTime = D_i)
    xefg.set_interp(k_i - 1); xefg.set_present_id(pid++)
    tag_resources...
    xefg.present(sync = 1)                          // k 帧各占一个 vblank
    last_start = s_i; last_D = D_i
```

`estimate_W(batch)` 取该批输入相对上一批输入的**原始间隔**，
并用 `ema_input` 做上/下夹（防异常样本把一批拉到 100ms）：
`W_est = clamp(raw_W, 0.5·ema, 1.5·ema)`。
注意：`D_i` 允许逐批变化（VRR 吸收），但**排程的 gate 只用上一批 D**，
不会因为“预测下一帧”把相位拖走。

### 25.4.3 稳定性证明（要点）

- `s_i` 只依赖 `s_{i-1}, D_{i-1}` 与输入到达 `a_i`，不依赖我们自己的 present 间隔；
- `D_i` 依赖 producer 输入估计，与我们的输出率无关；
- 因此不存在“越慢越慢”的不动点；稳态下 `s_i - s_{i-1} = max(W_i, k/C_max)`；
- 输出率 `= k / (s_i - s_{i-1}) ≤ min(C_max, k·f_in)`：
  **VRR 段精确跟随输入，超供段被 C_max 截断**；欠供段 `D_i=W_i`，面板刷新 `k/W_i`。

### 25.4.5 抖动容忍（为什么 gate 只看 k/C_max）

设输入抖动 `ε`（±0.5ms）。若 gate 用 `last_D`（上一批的预测），一旦
`last_D > next_interval`，这一帧就会错过 gate，只能等下一个输入 → 整批 50ms 空洞。
所以 gate 只保证 `k/C_max`（物理上限），让 `s_i` 跟随真实到达；
`D_i` 仍按输入估计（让库把帧铺匀）。允许 ≤ε 的重叠，用
`merge_est = flip_hz/(present×frames)` 监控是否真的发生合并；
若合并明显，再考虑把 gate 改成 `last_D − ε` 的保守门（A/B）。

### 25.4.4 边界

| 情形 | 行为 |
|---|---|
| 输入突然变快（burst） | gate 挡住，按 `k/C_max` 排队，不 burst、不 >C_max |
| 输入突然变慢（欠供） | `s_i` 由到达决定；`D_i` 用上一批估计 → 面板拉伸；不补重复 |
| 单次超长空洞（加载/卡顿） | `D_i` 被夹在 `1.5·ema`，不会把下一批推迟 100ms（我们上一轮 10/s 的根因） |
| fence 晚到 | 允许等待 ≤1 个 vblank；超过就跳过本拍（VRR）并记 `K_starve` |
| k 改变 | 队列按新 k 重建；`last_D` 立即改成新 k 的标称下限，避免跨 k 批 |

## 25.5 消费端结构：四个平面（把“准备”和“呈现”拆开）

```
[Capture 平面]  WGC 抽干（永不阻塞、满则丢最旧） → 带时间戳的颜色队列
[Prepare 平面]  producer 槽就绪 → 颜色转换到 R10 中间面、MV/Depth copy(+上采样)、
                tag 录制到“批对象”（不含后缓冲）
[Present 平面]  自适应批链（25.4）：只做 CopyResource(中间面→后缓冲) + tag + Present
[Control 平面]  250ms 节拍：FSM/k/pace；只读 producer cap，不参与呈现排程
```

规则：
1. **Prepare 在批入队前完成**，Present 临界区只有几百 µs；
2. 批对象 = `{slot, seq, arrival_us, W_raw_us, constants, hudless/UI 引用}`；
   交换链后缓冲只由 Present 平面访问；
3. Control 的 k 变化是**事件**：清队列 → 用新 k 重建批链（I5）；
4. 1X/MEASURE 使用同一个 Present 平面但 `k=1, 不 tag`，与 RUN 只差“批内容”。

## 25.6 VRR 上屏的硬性前提（不满足则一切节奏优化无效）

VRR（FreeSync/G-Sync Compatible）要求**独立翻转/MPO**，以下任一都会让它失效：

| 因素 | 影响 | 处置 |
|---|---|---|
| `WS_EX_LAYERED` 叠加窗口 | 只能走 DWM 合成，拿不到独立翻转 | 默认不用 layered（我们已默认关） |
| **顶层分层 OSD 窗口** | DWM 每个 OSD 更新都会重组；持续存在可能让整屏离开独立翻转 | OSD 改为画进交换链（或 VRR 时关闭 OSD）；至少 `MGPU_NO_OSD=1` 复核 |
| 窗口非全屏/有边框/非 flip 模型 | 走合成路径 | 无边框 `WS_POPUP` + `FLIP_DISCARD`（已满足） |
| 其他 topmost 工具窗（RTSS/overlay） | 遮挡/合成 | 测试时关闭其它 overlay |
| 交换链 BufferCount 太小 | 合成器合并批内帧 | `B ≥ k+1`（3x 用 4） |

**判定方法**：`GetFrameStatistics` 的 `SyncRefreshCount` 差分（真实 flip 速率）
与 `present × framesPresented` 对比。二者长期一致 → 批内帧都上屏；
真实 flip 明显低 → 有合并（或 VRR 没起来，`[perf] vb` 会钉在 1/C_max）。

固定刷新（VRR 不可用）时回到整数网格：`k` 必须满足 `k·f_in ≈ n·C`；
不整除时用**分数批**（3,3,3,4,…，Σ张数=Σvblank，原版 `--df-beat`）消相位差。

## 25.7 与三态控制的关系

| 状态 | present 形态 | 限帧 | k | tag |
|---|---|---|---|---|
| RUN | 批链，`k=framesPresented` | 生产者按 `tick=k/C` | 决策 k | 打 |
| MEASURE | 与 1X 相同（每输入一帧） | 生产者豁免 | 发布 1 | 不打 |
| 1X | 与 MEASURE 相同 | 豁免 | 1 | 不打 |

- k 只由 `w`（producer 帧间隔）决定；RUN 内不换档；
- 进入 MEASURE 必须 `shift_gen+1` 清采样环（已在 control 修）；
- 换档 = 一次整体 reset：清批队列、重置 `last_start/last_D`、`SetInterp(k-1)`。

## 25.8 指标（唯一口径）

| 指标 | 定义 | 目标 |
|---|---|---|
| `in_hz` | producer `frames_published` 差分 | 等于游戏输入 |
| `present_hz` | 我们 Present 的调用频率 | `= in_hz`（RUN） |
| `flip_hz` | `SyncRefreshCount` 差分（= RTSS） | `= in_hz × k`（RUN） |
| `batch_ms` | 相邻 Present 起点差 | `≈ W_i`，`outj=p95−p50 < 2ms` |
| `starve` | gate 到点但队列空 | 欠供时允许；持续为 0 异常 |
| `merge_est` | `flip_hz / (present_hz × framesPresented)` | ≥0.98 |
| `D_i` | 发给 XeFG 的 frameRenderTime | `≈ W_i`（夹在 VRR 范围） |

## 25.9 失败模式 → 检测 → 处置

| 现象 | 检测 | 处置 |
|---|---|---|
| 计数对但顿 | `outj` 大 / `batch_ms` 抖动 | 检查 gate 是否用了自身输出间隔（自反馈） |
| RTSS < OSD | `flip_hz < present×frames` | 加 BufferCount、禁止批重叠、检查 VRR/合成 |
| 输出低一档 | `present_hz < in_hz` | 队列空在 gate 处：`acquire_any`+`wait_ready`，等待 ≤1 vblank |
| 自锁在固定低频 | 速率估计来自自身 present/acquire | 只允许 producer 计数差分 |
| 1X 仍高频 flip | `flip_hz` 远大于 `present_hz` | 1X present 路径/VRR 失效；单独诊断 |
| XeFG FAULT | present 耗时 > 阈值 | 粘性 1X，不自动重试 |

## 25.10 落地阶段（建议顺序）

1. **P-S1 纯逻辑调度器**（已完成）：`include/mgpu/runtime/batch_scheduler.h`
   + `tests/test_batch_scheduler.cpp`（354 断言，ctest 39 套全绿）。
2. **P-S2a 接线**（已完成）：consumer 的 `next_present/gap` 逻辑全部替换为
   `BatchScheduler::step`（gate=k/Cmax、D=输入估计、starve 跳过），
   `frameRenderTime` 直接用调度器给出的 D；`[perf]` 增加 `D` 与 `merge`。
3. **P-S2b 平面拆分**（待做）：prepare 入队与 present 出队分离，
   Present 临界区只保留 CopyResource+tag+Present。
4. **P-S3 VRR 前提核查**：OSD 是否画进交换链 / 关闭；`flip_hz` 与
   `present×frames` 的比值常态化输出；B ≥ k+1（已 4）。
5. **P-S4 固定刷新回退**：分数批（beat）作为 VRR 不可用时的 A/B。
6. **P-S5 测试矩阵上真机**：S0 数值、慢速平移观感、RTSS 对齐、
   40x3/60x2 切换、档位切换后自动重排。

