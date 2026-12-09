# 33 角色 / 会话 / 动作表：双卡补帧的"连接生命周期"框架

> 定位：把 30/32 里散落的「握手 / cap / 限帧 / k / 采集 / FG on-off」收敛成**可描述的框架**
> —— 角色、生命周期状态机、动作表、租约/心跳、以及多卡多任务的扩展位。
> 相关：`30_DUALGPU_FLIP_METERING.md`（§30.9–30.14 真机结论）、`32_HANDOFF_VRR_METERING.md`（P29 交接）。
> 代码：`include/mgpu/runtime/session.h`（纯核）、`tests/test_session.cpp`（离线校验）。

## 0. 一句话

双卡补帧不是一个"补帧开关"，而是一次**有生命周期的连接**：一边是**能独立运行的生产者(节点)**，
一边是**只能连接运行的消费者(端点)**；连接由**握手**建立、由**租约/心跳**维持、由**动作表**把
"状态"翻译成"执行器动作"。1X/MEASURE/RUN 不是生命周期，而是连接运行期内的**模式**。

## 1. 为什么"握手"还不够

当前实现里，连接相关的东西是**散落的 if**，各写各的：

| 关注点 | 现状位置 | 问题 |
|---|---|---|
| 连上先落实基线 | `src/runtime/vrr_host_win.cpp:1342`（consumer 写 cap/hs_*）+ `src/transport/xm_producer_win.cpp:1236`（producer 回 ack） | 只有"一次性"入口，没有"断开/重连"的状态 |
| 何时限帧 | `include/mgpu/runtime/producer_limiter.h:44` `on_frame` 里 `fg_engage || cap_engage` | engage 条件与"连接是否还活着"耦合在心跳时长里，隐式 |
| 输出上限 cap | `on_frame` 里 `cap_tick = 1e6·k/cap_max_hz` | cap 是"会话常量"这件事没有显式表达 |
| 模式 1X/MEASURE/RUN | `src/fsm.cpp` `fsm_step` + `include/mgpu/runtime/consumer_control.h` | **模式**和**连接**混在一层，看不出"断开后应回自由跑" |

握手 = 连接**建立**的那一拍。但只要有"建立"，就必然有**维持**与**断开**。所以需要更完整的模型。

## 2. 两个平面 + 三条正交的轴

**控制面（会话/连接）**：谁在线、会话令牌是什么、能力(任务类型)是什么、租约是否新鲜。
≈ 每秒一次的慢通道，**不在每帧热路径**：per-frame 侧只读无锁单调快照（`pace.gen` 双读）。

**数据面（帧流）**：环槽、fence、credit、MV/depth/colour 载荷。回答"每帧搬什么字节"。

把"状态"拆成**三条互不耦合的轴**，这是整套框架的关键：

1. **自治轴（autonomy）**：一个角色能否**没有对端也运行**。
   - 生产者：**能**（Standalone 自由跑）—— 它拥有自己 GPU 的时钟。
   - 消费者：**不能**（只有连接运行）—— 它必须先有生产者可消费。
2. **权威轴（authority）**：谁决定输出目标（cap / k / 模式）。
   - **消费者**是权威：只有它能看见面板(VRR)，输出节拍、k、cap 都由它定。
   - **生产者**在连接时服从，**Standalone 时忽略**任何来自消费者的 pace。
3. **模式轴（mode）**：`1X / MEASURE / RUN` —— **只在连接运行内部**有效的执行态。

> 表面矛盾"生产者既是主、又要听消费者的"在这里消解：**自治在生产者（节点级），权威在消费者
> （控制面级）**，是两个不同的轴，同时成立。用户最初的直觉（生产者=主节点）对"自治"成立；
> 对"输出目标权威"则相反，因为只有面板端看得见 VRR。

## 3. 角色与容错映射（对照 k8s，但指出不同点）

| 概念 | 本项目 | k8s 类比 | 不同点（重要） |
|---|---|---|---|
| 自治节点 | 生产者 `xess_mfg_producer.dll`（渲染卡） | Node/kubelet + static pod | 无对端时按**缓存基线/自由跑**继续工作；绝不因"失联"停摆 |
| 控制面 | 消费者 `mgpu_vrr_host.exe`（显示卡） | master/scheduler/desired-state | 它**依赖**节点才能做事；节点全没=不可用(Searching) |
| 期望状态 | `cap / k / mode / fg / capture` | spec | 更新是**每秒**、无锁快照，不进每帧热路径 |
| 节点租约 | `hb_consumer_ms` / `hb_producer_ms` | Lease | 过期即判离线；生产者过期后**解除限帧**（安全默认） |
| 能力/标签 | `ProducerInfo.input_api/flags`（任务类型） | labels / feature gates | 见 §7 多任务扩展 |
| 成员关系 | 一个 Session（token + profile） | 一次调度绑定 | 单面板单消费者；可扩展为聚合多 worker（§7） |

**设计红线**：控制面只做"描述"，数据面**本地反应**。任何 per-frame 读都不得阻塞、不得依赖控制面
是否"及时"。这正是 `DfSync` 现在 `gen` 双读 + 单调计数器的做法。

## 4. 生命周期状态机（与模式正交）

### 4.1 生产者（自治角色）—— 有"独立运行态"

```
        transport 未就绪
   ┌──────────────────────► Boot
   │                          │ 就绪 且 无消费者
   │                          ▼
   │ 消费者 lease 过期        Standalone  ◄───────────┐
   │ + 过 grace（解除限帧）   │ 见到消费者(fresh)      │ detached
   │                          ▼                        │
   │                       Attached ── ack && pace valid ──► ConnectedRun
   │                                                          │
   └────────────── 消费者 fresh 一直保持 ◄────────────────────┘
```

- `Standalone`：**绝不 engage 限帧**（这是 `test_runtime`/`test_integration` 的 1X 自由跑契约）。
- `Attached`：已写基线但未 ack，只按 **cap + 初始 k** 限（`in_tick = 1e6·k_init/cap`）。
- `ConnectedRun`：按消费者 `pace(state,k)` + 会话 `cap` 服务；`in_tick = max(fg_tick, cap_tick)`。
- `→ Standalone` 发生在"消费者 lease 过期**并**过 `kDetachGraceMs`(3s)"，输出 `detached=true`，
  调用方**必须**据此解除限帧、停发布（否则就是"幽灵限帧"）。

**切换纪律（长连接语义，`ProducerSession` 内建）**——"稳定后才切下一步"，不是条件一到就跳：
- **逐级**：上升一次只走一步 `Standalone→Attached→ConnectedRun`（不跳级）；下降 `→Standalone/Boot` 随时安全。
- **消抖 settle**：目标条件必须**持续**满足 `attach_settle`(150ms) / `connect_settle`(50ms) / `detach_grace`(3s)
  才提交——心跳抖动/瞬时闪断不会把相位拉离当前态（`pending` 会被条件回退自然取消）。
- **最小保持 hold**：每次相位提交后至少保持 `kPhaseHoldMs`(100ms) 才允许下一次切换，避免连跳。
- 输出新增 `settling`（正在过渡、动作未落稳）。把双卡握手当**长连接**：消费者掉线 → 过 grace 回
  `Standalone`（解除限帧+停拷贝）→ 持续心跳+回 ack，等下一次消费者连接后按上述纪律**逐级重连**。
- **过渡可观测**：两侧日志打印 `settling <A> -> <B>`（开始切换）与 `<A> -> <B>`（提交）；
  相位名由纯核 `to_string(ProducerPhase/ConsumerPhase/Mode)` 提供（可离线单测），真机可直接对照相位时间轴。
- **进 telemetry（生产者 `g_tel` JSONL）**：每秒行新增 `sess_phase / sess_settling / sess_engage`；相位**提交边沿**
  写入事件环 `kEvSessStandalone/Attached/Connected/Detach`（detach=Warn）。离线可直接画相位时间轴
  （`sess_phase` 采样 + `ev` 精确边沿），验证"逐级/消抖/hold/断连 detached"是否按预期发生。

### 4.2 消费者（只能连接运行）

```
  无生产者/magic 非法             见到生产者(fresh)
  ┌──────────► Searching ─────────────────► Handshaking
  │               ▲                          │ 写 cap/k_init/action + hs_req++；等 ack（≤400ms 重发）
  │               │ 生产者 lease 过期        ▼ ack
  └───────────────┴──────────────────── ConnectedRun ── 跑模式 FSM(1X/MEASURE/RUN)
```

- 消费者**没有**"独立运行态"：`Searching` 时不做任何输出决策。
- `Handshaking` 就是握手块（`vrr_host_win.cpp` 的 `host_session_tick`）的正式化：超时重发基线，而不是死等。
- **与生产者同一套切换纪律**（逐级 `Searching→Handshaking→ConnectedRun` + `settle` + `hold`）：
  生产者需稳定在线 `producer_settle`(150ms) 才进 Handshaking；`ack` 稳定 `connect_settle`(50ms) 才进 ConnectedRun；
  生产者失联过 `detach_grace`(3s) 才回 Searching。心跳抖动不会让消费者在 `Searching↔Handshaking` 反复横跳。

### 4.3 与 `1X/MEASURE/RUN` 的关系

`fsm.cpp` 的三态机是 **`ConsumerPhase::ConnectedRun` 内部的模式机**，不是生命周期。
即：连接断了，模式机不"跳 1X"，而是整条会话回到 `Searching`；重连完成后再从 1X/MEASURE 起。
这样"启动期掉 VRR ~14s"这类问题就被归位到**模式/动作**层，而不是躲在"连接"里。

## 5. 动作表：状态 → 执行器

所有"执行器"收进一个 `Actuation`（`session.h`），一次状态转移**产出一份完整意图**，两侧运行时只消费它：

```
out_cap_hz  in_tick_us  k  fg_on  capture_on  publish_on  backpressure  limiter_engage
```

| 生命周期 | 模式 | cap | in_tick | k | FG | 采集 | 发布 | 反压 | 限帧 |
|---|---|---|---|---|---|---|---|---|---|
| Standalone / Boot | — | 关 | 0 | 1 | 游戏自定 | 否 | 否 | 否 | **否** |
| Attached | (基线) | cap | `1e6·k_init/cap` | k_init | action==0 | 否 | 是 | 否 | 是(仅 cap) |
| ConnectedRun | OneX | cap | `max(fg,cap)` | k(=1) | **否** | 否 | 是 | 否 | 是(仅 cap) |
| ConnectedRun | MEASURE | cap | `max(fg,cap)` | k(=1) | 是 | 是 | 是 | 否 | 是 |
| ConnectedRun | RUN | cap | `max(fg,cap)` | k_target | 是 | 否 | 是 | 是 | 是 |
| Searching(消费) | — | — | — | — | 否 | 否 | — | — | — |
| Handshaking(消费) | (基线) | cap | `cap` 基线 | k_init | action==0 | 否 | 是 | 否 | 是(仅 cap) |

**三条不变量（写成断言，别散落在 if）**：
- `Standalone.limiter_engage == false`（自由跑）。
- `cap` 是**会话常量**：模式切换只改 `k/fg/capture/backpressure`，从不改 `cap`。
- **进 FG(`RUN`) 前 `k` 恒为 1**：基线/`Attached`/`1X`/`MEASURE` 一律 `k=1`，只有 `RUN` 才发 `k_target`。
  否则"基线谎报 k=2/MEASURE"会让生产端把输入限到 `C·rs/2` 而 FG 未生成 → 输出塌一半（旧缺陷）。
- **独立运行态(`Standalone`)关闭重操作**：限帧关（自由跑）**且 GPU 拷贝关**（`g_psess_engage`
  门控 `on_record` 的 mode2 记录拷贝 + `api_present` 的 mode1 双队列拷贝/重采样）；仅保留轻量
  元数据/心跳/`hs_ack`，以便消费者晚到/重连时仍能发现并握手。详见生产端 `g_psess_engage`。

## 6. 租约 / 心跳 / 会话令牌

连接"活着"由**心跳 + 会话令牌**共同判定，全部复用现有协议字段（`mgpu_shared.h`）：

| 用途 | 字段 | 写者 | 判据 |
|---|---|---|---|
| 消费者心跳 | `hb_consumer_ms`（或 `df_heartbeat_qpc_ms`） | consumer | 生产者读：`now-hb ≤ kPeerLeaseMs(500)` 判 fresh |
| 生产者心跳 | `hb_producer_ms`（无则退 `pub_seq`） | producer | 消费者读：同上 |
| 会话令牌 | `consumer_session` / `generation` / `df_session` | consumer/重建时 | 变化 = 新对端 → 作废旧 ACK/水位 |

时间常数（`include/mgpu/core/contract.h`）：`kPeerLeaseMs=500`、`kDetachGraceMs=3000`、
`kHandshakeTimeoutMs=400`。判活逻辑 = `read_consumer_lease / read_producer_lease`（纯函数，离线可测）。

## 7. 多卡多任务扩展（把"两个进程"推广成"一个会话 + N 个 worker"）

现在的拓扑是"1 生产者 + 1 消费者"。用户要的下一层是：**按任务类型接入更多显卡并行**。
用同一套抽象扩展，不必推倒重来：

- **Worker（工作节点）= 任一拥有 GPU 能力、持有租约的参与者**。生产者/消费者是 Worker 的两种**特化**。
- **TaskType（任务类型）**：`FG-interpolate` / `spatial-upscale` / `colour-convert` / `ui-synth`…
  一个 worker 广播它能做哪些（复用 `ProducerInfo.input_api/flags` 的思路，扩成 capability bitmap）。
- **Session（会话）**：`{ token, leader=consumer, members[worker], task_binding[], profile }`。
  消费者是**唯一 leader**（拥有面板时钟，天然是调度器），不需要选主。
- **数据面**：每个 worker 一条类 `DfSync` 的数据通道（槽/credit/心跳），互不阻塞；leader 把目标
  （cap/k/各任务参数）作为**期望状态**发布，各 worker 在自己 `ConnectedRun` 里本地反应。

关键点：**扩展解耦在"成员表"上，而不在数据面里**。加一张卡 = 会话里加一个 member + 一条数据通道；
控制面动作表对每个成员生成一份 `Actuation`；失联某成员只让**该成员**回 `Standalone`/重连，
不撕裂整条会话。这才是"更多 GPU 并行处理更多任务"能成立的结构。

**已落地（纯核 + 数据面绑定）**：`include/mgpu/runtime/session_registry.h`
- `TaskType` 能力位（`kTaskFgInterp/SpatialUp/ColourConvert/UiSynth`）；`SessionRegistry` 提供
  `add/remove/find/step/phase/connected`。
- **数据面绑定**：`SessionMember` 持有一条 **leader 侧的 `ConsumerSession`**（观测该 worker 的存活/握手/
  连接）+ 可选 `mgpu::DfSync* ch`（与真实双卡同一结构的数据通道）。用 `ConsumerSession` 而非
  `ProducerSession`，才能在 worker 掉线时让 leader 视图正确回 `Searching`。
- `sweep(now)`：leader 统一 tick —— 对每个已绑定成员**写** `hb_consumer_ms`/`cap_max_hz`，`send_baseline`
  时写基线 `pace`+`hs_req++`；**读** `hb_producer_ms`/`hs_ack`；推进该成员 `ConsumerSession`；然后 `rebind()`。
- `rebind()`：把 `required` 里每个任务位绑到"第一个 **ConnectedRun** 且声明该能力"的成员（`bound`）。
- `healthy()`：`required` 每个任务位都被某个 **`ConnectedRun`** 成员覆盖 —— leader 可运行判据。
- `actuation(id)`：connected → 按 `ConnectedRun` 生成该成员期望 `Actuation`（否则 Standalone）。
- 单测 `tests/test_session_registry.cpp`（35 断言）：成员增删、多 worker 覆盖、**经 `DfSync` 通道把 worker
  拉起/掉线(过 3s grace)/重连**、失联单成员不撕裂会话、动作表来自 profile。
- 仍是**单 leader**（消费者）；真正多 leader/多面板不在此骨架范围。

**真机影子接线（`vrr_host_win.cpp`，先验证不回归）**：
- `HostCtx` 持一个 `SessionRegistry`，把现有渲染 worker 作为成员(1)绑定到 `h.sync`，每拍
  `sweep(now, publish=false)` **只读**观测（不写通道），用成员表独立复算"该 worker 是否 ConnectedRun"。
- 与现有 `host_session_tick` 的 `ConsumerSession` 结论对比；不一致时打 `[host] session-shadow mismatch`（限速）。
- `[host] rate=` 每窗口行新增 `sess=<相位> conn=<0/1> healthy=<0/1>`（相位时间轴 + 会话健康）。
- 真机确认影子与实时一致后，即可把**真实驱动**切到 `registry.sweep(publish=true)`，并把**第二个 worker**
  （如独立上采样卡）`bind` 进成员表——这就是真正多卡多任务的入口。

**已转正（registry 成为真实驱动）**：`host_session_tick` 不再直接驱动单条 `h.csess`，而是
`h.sreg.sweep(now, publish=true)` 写 `hb_consumer/cap/基线 pace(1X,k=1)/hs_req` 到该 worker 通道，
`sess_ready = sreg.connected(id)` 门控模式 FSM。相位/`settling` 日志改由 `sreg.phase/pending` 出。
真机影子阶段已证 `mismatch=0`，故转正为等价行为（成员表内部即同一套逐级+settle+hold 的 `ConsumerSession`）。

**首窗超供处理**：启用一直定义未用的 `kMeasureMinMs`(1.2s)——MEASURE 至少撑 1.2s 再判稳，
在此之前保持 `1X, k=1`（仅 cap 限、输出 ≤cap、FG 未开），从而**首个窗口不再出现 k 跳变导致的超供**。

**升 k 不再瞬时超供（参数化预限帧，已落地）**：`k×输入` 才是输出；k 跳变时若输入还是自然率，
`k_target×Fin` 会瞬时 >cap/面板。解法：
- `include/mgpu/runtime/k_planner.h` 纯核 `plan_k_step(Fin, k_cur, k_target, cap, rmin, rmax, tol)`
  —— 全部参数化（面板不同/输入不同自动换路径，无硬编码）。规则：①`k_target·Fin ≤ cap` 直接设；
  ②否则**单跳上限 `k_cur·cap/rmin`**（保证预限瞬时输出 `cap·k_cur/next_k ≥ rmin` 不掉 floor），
  先把输入预限到 `cap/next_k`，等生产端 `period_p50` 到位再升 k；③窄 VRR 标 `infeasible`。
- `DfSync.df_lim_k`（限帧器专用 k，与 FG 的 k 解耦）→ `PaceView.lim_k` → `ProducerLimiter` 用它算
  `fg_tick/cap_tick`；消费者用 `plan_k_step` 写 `df_lim_k`+`cap.period_p50_us` 判到位再升 FG 的 k。
- 生产端/消费者两侧 MSVC 编译通过，`ctest` **47/47**（含 `mgpu_k_planner_tests`）。

**稳态不再冲高（抗突发，已落地）**：`RateLimiter` 新增 `anti_burst`（默认关保留既有精确节拍；`ProducerLimiter` 默认开）——
游戏卡顿/抖动后**不补发**（迟到 `next=now+tick` 而非 `now`），交付率永不快于目标，消除"卡顿后连发"导致的速率冲高
（实测生产端 median 到位但瞬时冲 ~40fps → 输出偶到 120）。`test_k_planner` 增 anti_burst 用例。

**ARM（安全版，已落地）**：`MEASURE→RUN` 增加"**数据就绪**"门——生产端已产出真实 `period_p50` 才允许定 k/开 FG
（避免"pace=Run 但输入率未知"窗口）；输入是否到位再由 `k_planner` 在升 k 时判。*未*采用"推迟建窗/亮窗"（双卡下大概率
黑屏）或"RUN 中 passthrough 预限"（踩历史 -4）。

**启动"长时间 120→116"根因 = 帧级 meter 网格用了名义最大刷新（已修）**：
真机定位——生产端连上 ~2s 就把输入限到 38.67（`acc=tick=25862`，内容恒 116），但消费者 `flip=120` 持续 ~16s。
根在 `MeterPace` 网格周期由 host 用 `1e9/c_max_hz`(120,名义最大)喂入 → 内容 116 被按 120 网格铺成 120，靠 flip 反馈
慢慢收敛（`32 §5.1` 未解项）。修：新增纯核 `meter_out_hz(cap, period_p50, k)` = `min(cap, k×真实输入率)`，
host 用它算 meter 网格周期（clamp 到 cap、欠供时跟实际内容），不再用名义 `c_max_hz`。`test_k_planner` 增用例。

## 8. 实现架构（纯核 + 两侧 reconcile + 分阶段迁移）

沿用本仓"纯核可离线测、Windows 只做薄接线"的纪律：

```
include/mgpu/runtime/session.h        ← 纯核（本轮回填）
  · 枚举  Role / ProducerPhase / ConsumerPhase / Mode
  · Actuation（动作表结构） + SessionProfile（会话基线）
  · producer_actuation() / consumer_baseline_actuation()  ← 状态→动作
  · ProducerSession / ConsumerSession::step()  ← 生命周期状态机（纯函数）
  · read_consumer_lease / read_producer_lease  ← 租约判活
include/mgpu/core/contract.h          ← 追加 kPeerLeaseMs/kDetachGraceMs/kHandshakeTimeoutMs
tests/test_session.cpp                ← 离线校验（58 断言，已绿）
```

运行时只做两件薄事（不改数据面结构）：
- **生产者**（`xm_producer_win.cpp` 的 `present_*` 帧路径）：`ProducerSession::step(读租约+hs_ack+pace)`
  → 得到 `ProducerPhase` + `Actuation`；`limiter_engage` 决定是否调用现有 `ProducerLimiter`，
  `in_tick_us`/`cap`/`k` 传入现有路径；`detached` → 解除限帧（`g_pace_on=false`）。
- **消费者**（`vrr_host_win.cpp` 握手块）：`ConsumerSession::step(读生产者租约+ack)`
  → `send_baseline` 时写 `cap_max_hz/hs_*/预发 pace`（就是现有代码），`ready_to_run` 才启动模式 FSM。

**分阶段迁移（不破坏现有构建/真机）**：
1. 纯核 + 单测（本轮，零风险，已通过）。
2. 生产者侧接 `ProducerSession`：**先只读**（用它的 phase 打日志/断言，不改变实际限帧），跑真机对比日志。
3. 消费者侧接 `ConsumerSession`：把现有握手块换成 `send_baseline`/`ready_to_run` 两分支。
4. 两侧都稳定后，把散落的 engage 条件收敛成"读 `Actuation` 位"，旧 if 删除。

## 9. 与现有字段/代码的映射（改哪、怎么兼容）

| 框架概念 | 现有载体 | 兼容性 |
|---|---|---|
| `SessionProfile.cap_hz` | `DfSync.cap_max_hz`（`mgpu_shared.h:969`） | 已存在，追加字段语义不变 |
| `SessionProfile.k_init/action` | `hs_k_init/hs_action`（`:976-979`） | 已存在 |
| 连接建立/确认 | `hs_req/hs_ack`（`:976-977`） | 已存在；`Handshaking` 正式化它 |
| 模式 | `pace.state(0/1/2) + pace.k`（`DfPaceClock`） | 值不变；`to_mode` 直接映射 |
| 心跳 | `hb_consumer_ms` / `hb_producer_ms`（`:846-852`） | 已存在 |
| 会话令牌 | `consumer_session/generation/df_session`（`SharedControl`/`DfSync`） | 已存在 |
| 限帧执行器 | `ProducerLimiter::on_frame`（`producer_limiter.h:44`） | 用 `Actuation.in_tick_us/limiter_engage` 驱动，行为等价 |

**协议零破坏**：本框架不改 `DfSync` 成员布局、不升 `kDfSyncVersion`；所有状态都由**已有字段**表达。

## 10. 验收

**离线（本轮，已通过）** —— `tests/test_session.cpp`（`ctest -R session`）：
- tick 与 `ProducerLimiter` 一致：`fg_tick(3,120,auto) == cap_tick(3,116) == 25862µs`；
- `Standalone` 恒 `limiter_engage=false`（自由跑契约）；
- 生产者 Boot→Standalone→Attached→ConnectedRun→(失联过 grace)Standalone+detached；
- 消费者 Searching→Handshaking(发基线/超时重发)→ConnectedRun→(失联)Searching；
- 动作表：RUN=fg+反压、MEASURE=fg+采集、OneX=仅 cap；租约 fresh/过期/回退 `pub_seq`。
- `tests/test_session_registry.cpp`（35 断言）：多 worker 覆盖、经 `DfSync` 通道拉起/掉线/重连、
  单成员失联不撕裂会话、动作表来自 profile。
- `tests/test_session_e2e.cpp`（**统一端到端**，16 断言）：生产者 + 消费者 + `SessionRegistry` 共用同一条
  `mgpu::DfSync` 跑完整生命周期——连接 →（消费者掉线）生产者过 grace `Standalone(detached, engage off)` →
  （新消费者连接）双向重连(重发握手) →（生产者掉线）消费者过 grace `Searching`；全程 registry 影子一致。
- **统一测试**：Linux `ctest` 40/40；Windows MSVC `_build_once.bat`+`ctest` 46/46（含上述三套会话测试）。

**真机门禁（继承 32 §6）**：
- 接 `ProducerSession` 后，`03e+96` 日志里 `[sess] phase=... detached=...` 与旧 `handshake:` 行应一致；
- 断开消费者 → 3s 内生产者日志出现 `detached` 且 `engage=0`（不再幽灵限帧）；
- 重连后不残留旧 ACK（`consumer_session` 变化即重置）。

## 11. 当前状态 / 下一步

- **已落地（本轮）**：
  - 纯核 `session.h`（枚举/动作表/状态机/租约）+ 常量 + 离线单测（58 断言全绿）。
  - **生产者运行时接线**（`src/transport/xm_producer_win.cpp`）：每帧 `ProducerSession::step`
    读 `read_consumer_lease`（`hb_consumer_ms`）+ `hs_acked` + `pace_valid` → 产出 phase；
    **限帧 engage 由 phase 决定**（`Attached/ConnectedRun` 才 engage，`Standalone/断连过 grace` 解除），
    `after_present` 同步写 `hb_producer_ms`。日志 `sess: -> ...` / `Standalone (detached; limiter off)`。
  - **消费者运行时接线**（`src/runtime/vrr_host_win.cpp`）：`host_session_tick()` 每 100ms 写
    `hb_consumer_ms` + `ConsumerSession::step` 观测 phase（`[host] session: ...`）。**只观测+心跳，
    不改现有握手/运行行为**。
  - 两侧均经 Windows MSVC 编译通过（`mgpu_producer` / `mgpu_vrr_host` 均 Build 成功，无新警告），
    `ctest` **44/44 通过**（含 `mgpu_session_tests`）。产物已 copy 到 `bin/`。
- **握手阶段已落地（本轮）**：`ConsumerSession` 从"观测"升级为**驱动**——
  `vrr_host_win.cpp` 里那段启动时**阻塞 400ms** 的一次性握手块被删除；改为 setup 只算好
  `cap/refresh` 存进 `HostCtx`，主循环 `host_session_tick()`（每 100ms）用 `ConsumerSession`
  非阻塞驱动：
    - 先**无条件写 `hb_consumer_ms`**（避免"消费者等生产者 fresh / 生产者等消费者心跳"的启动互等）；
    - `Searching→Handshaking` 时 `send_baseline` 落基线（`cap_max_hz/hs_k_init/hs_action/预发 pace`）+`hs_req++`；
    - `ack 到达→ConnectedRun` 置 `sess_ready`，**模式 FSM（`h.game_mode && h.sess_ready`）才启动**；
      生产者失联→回 `Searching` 清 `ready`；
    - 超时重发由 `ConsumerSession`（`kHandshakeTimeoutMs`）内部完成。
  生产者侧 `Attached→ConnectedRun` 由该 `hs_ack` + `pace.valid` 精确对齐（`xm_producer_win.cpp`）。
  两侧 MSVC 编译通过（无新错误/警告），`ctest` **44/44**。
  - **修正（重要）**：基线**不再设 `k=2`/`MEASURE`**。`hs_k_init=1`、`pace.state=1X`、`pace.k=1`
    —— **进 FG(`RUN`) 前 k 恒为 1**。旧实现基线谎报 `k=2` 会让生产端把输入限到 `C·rs/2`，
    而此刻 FG 并未生成 → 1X 输出塌到一半（也污染 credit `set_rate(pace.k)`）。
- 真机门禁传承 `32 §6`：接好后跑 `03e+96`，确认 `sess:`/`[host] session` 与旧 `handshake:` 一致、
  断开 → 3s 内 producer `detached` 且 `engage=0`、重连不残留旧 ACK。
- 与 `32` 的主线不冲突：`32 §5.1` 的"启动 ~14s 收敛"属**模式/动作**问题（cap 是否压到 ≤116），
  本框架把它的动作入口说清楚了（ConnectedRun=cap 会话常量 + 模式切 k），但**不负责**具体 cap 数值调参。

## 落地记录：**稳定版（长跑基线）** —— flip metering 收敛 + 起飞加速
> 本版为长跑验证基线。核心结论：输入被限帧器**完美钳到 25862µs(±6µs)**（`tick=25862 frames=39
> engoff=0`），面板在 **~116Hz VRR**（`vper≈8600µs`，非 120）。以下四项改动合入后稳态 `ip50=8.62ms`
> 死平、多数窗 `dup=0 gap=0`（此前 `gap=33、max=103ms`）。

1. **通用 seek 最新（回放积压全场景消除）** — `src/transport/xm_consumer_win.cpp`
   `XmConsumer::acquire_next`：只要 `last_` 落后环内最新发布 `lmax` 超过 `kSeekLag(2)` 就**直接 seek 到
   最新一帧**。覆盖连接首取、**1X/MEASURE→FG 切换**（acquire 被 `fg_k>1` 门控暂停而发布连续）、
   菜单→游戏、卡顿恢复——绝不从旧发布 FIFO 回放（否则回放期多 present→顶 120）。`jumped_` 记跳过量。

2. **present 按"有新内容"节流（消起飞 over-present / 80 谷）** — `src/runtime/vrr_host_win.cpp`
   主呈现循环改为 `have_content`（新 MV `acquire` 成功 **或** 新颜色 `got_col`）才 present；`k=1`/`mv_starve1x`
   直通时按**颜色到达率**（=游戏原生帧率）而非 CPU 循环速率重复陈旧帧。起飞 `pres≈acq`（不再 93/108≫acq），
   颜色流与 MV 流同节奏 → "105/120→80 谷→116" 塌陷消失，变单调升到 116。

3. **帧级 meter 网格对齐真实输出目标（更平滑）** — `src/runtime/vrr_host_win.cpp` + `k_planner.h::meter_out_hz`
   `pacing_set_flip_anchor` 的网格周期由旧的 `1e9/c_max(120)` 改为
   `meter_out_hz(cap, 真实 period_p50, k)=min(cap, k×真实输入)=116` → 周期 8620µs，让 meter 把批内 k 帧
   摊在**真实 116 节拍**上。夹在 `[1e9/c_max, 1e9/(c_max·0.80)]`（绝不比 120 快）。**回退开关 `MGPU_METER_GRID=max`**。
   （帧级 meter 为 **FG 批次 flip metering 必需**，等价 DLSS4；不可关。）

4. **起飞加速（保持逐级+预限帧逻辑）** — `contract.h` / `vrr_host_win.cpp`
   `kMeasureMinMs 1200→600`（ns≥3 已有 ~300ms 样本）；三态机 tick `100→50ms`。k 阶梯决策/发布更跟手，
   约提前一个窗口进稳定（k=3 落在 w2、w4 即 flip≈116）。

- **诊断**：`vrr_host` rate 行新增 `vper=<µs>`（真实 vblank = ΔQPC/ΔSyncRefreshCount，判定面板真在 116 还是抖到 120）
  与 `meter=<0/1>`；`xefg_pacing` 新增 `meter_calls()/meter_waits()/meter_period_ns()` getter。
- **测试**：Linux `ctest` 40/40、Windows `ctest` **47/47**（`test_k_planner` 含 `meter_out_hz` 用例）。
- **已知非系统现象**：偶发"120→90"为**游戏自身卡顿**（实测一次 242ms gap，输入 38.6→32.9，输出正确跟随
  3×33≈100 再回升）；残留个别单帧 `dup/gap` 来自输入帧时间偶发 2×，中位仍 8.62ms 平。
- **长跑入口**：`03e_run_game_auto.bat → 96_vrr_host_p29_auto.bat → 98_check_session.bat`。

## 追加（长跑后 §5.1 收敛）：帧级 meter 网格改用**真实批间隔直通**
> 长跑暴露：负载波动场景下，网格用 1Hz 更新的 `period_p50` 中位（统计值）会**滞后/偏快** →
> 与真实内容拍频 → 隔几帧漏一拍(≈2×vblank)+补帧(dup) 的"稳态 115 仍卡"。数据：`in≈39` 平滑(gap≈2)、
> `in=33–37` 剧烈抖(gap≈12–15)；56/692 窗 flip 稳 114–116 却 gap≥5，`ip50=8.62` 但 `ip95≈17ms`。

5. **真实批间隔直通** — `src/runtime/vrr_host_win.cpp` + `k_planner.h::meter_period_ns_from_interval`
   网格周期 = **真实批间隔(相邻输入帧 `frame_qpc` 差分，纯真实、不做 EMA/统计) / k**，夹 `[1e9/c_max, 1e9/rmin]`
   （不比 120 快、不低于 rmin）。稳态下真实≈中位（平滑保留）；波动下真实网格 = 每批真实时长 → 消除拍频、
   dup/gap 应回落到 ~0–3。仅 FG(k≥2) 生效（1X 不受影响）。
   - 依据：OptiScaler 把 flip metering 交原生 `xefgSwapChainPresent`(真 swapchain flip 队列)；Magpie 用
     `FrameLatencyGate`(DXGI frame-latency waitable) + 高精度 waitable timer 贴真实。两者都不做统计预测。
   - **开关 `MGPU_METER_GRID`**：`inst`(默认,真实直通) | `out`(旧:period_p50 中位目标) | `max`(名义最大刷新)。
   - 单测：`test_k_planner` 增 `test_meter_period`（稳态/慢内容/超 cap/k=1/无效 5 组）。

## 更优架构落地：帧级 flip metering（移植 OptiScaler framegen/flipmeter 算法）
> 结论：手动"周期网格"调参已到天花板(median/EMA/raw/B1/trend 实测最好只到 gap~8)。更新的 OptiScaler 给正解：
> **`ConstantRatePlan`(固定输出周期+相位累加+变帧数) + `FlipMeterFollow`(显示偏移中位跟随)**。

- **纯核** `include/mgpu/runtime/flip_meter.h`（A卡/N卡通用,已单测 `test_flip_meter` 17 组）：
  - `PlanConstantRate`：输出按恒定 period 铺，`phase` 跨变长输入间隔累加 → 输出恒定率(平滑),抖动被"每间隔帧数"吸收。
  - `MeterFollow`：用 frame-statistics 显示时刻算 `(显示-目标)` 中位,做组间平移(正确重锚,不拍频/不漂移)。
- **host 接入(`MGPU_PRESENT_RATE=const`,默认关)** `src/runtime/vrr_host_win.cpp`：
  每输入帧 `count=clamp(PlanConstantRate(phase,真实间隔ns,目标周期ns),2,4)` → `set_interp(count-1)` + `df_lim_k=count`;
  meter 用**固定目标周期**;FSM 仅在 const 未 bootstrap 前把 k 抬进 FG。
- **测试**：`03e → 96c_vrr_host_const.bat → 98`(日志 `logs/vrr_host_const.log`)。回退:不设 env 即走原 EMA(96)。
- **Step 2 待接线**：`MeterFollow` 组间平移尚未应用到 host present(当前仍每批重锚+固定周期)。下一步叠加 offset shift。
- 48/48(Windows ctest 含 `mgpu_flip_meter_tests`)。

## AMD 硬件级 flip-meter 落地（A 卡）+ 硬件自检选策略
- **封装** `include/mgpu/fg/amd_flip_meter.h` + `src/fg/amd_flip_meter_win.cpp`：
  `AmdExtD3DCreateInterface`(amdxc64) → factory → `IAmdExtFlipMeter`(per swapchain) → `GetCaps/SetConfig/Present`。
  Adaptive 优先（驱动 pace 生成帧）；`create/configure/present/set_off/shutdown`。
- **host 接入** `vrr_host_win.cpp`：
  - DXGI VendorId 自检 → `gpu_vendor`(NV/AMD/Intel) + 打印 `display GPU=... -> flip-meter 策略:...`。
  - A 卡且 `MGPU_AMD_FLIPMETER=1`：建 meter + `configure(k-1)` + Present 前喂 `AmdFlipMeterPresentInfo`。
    **默认不建/不配**（SetConfig 会改驱动 pacing,避免影响现有路径）；失败仅日志不崩溃。
- **测试入口**：`96d_vrr_host_amd_fm.bat`(=`const` 定率 + `MGPU_AMD_FLIPMETER=1`，日志 `logs/vrr_host_amd_fm.log`)。
- **待真机细调**：AMD `Present` 目前按批；完全 per-output-frame 需按首批日志再定。Step2 `MeterFollow` 组间平移仍待接到 present。

## 最终收敛结论（本轮长跑探索后定稿）
> 大前提不变：**固定 k + 波动(欠供)输入 + VRR**，只靠**帧级 meter + VRR** 求平滑；不改 k、不钉输入。

- **代码基线**：已回退到"落地 OptiScaler 之前"的干净基座（固定/FSM k + MeterPace 帧级 meter + VRR）。
- **锁定 app 侧最优 = `inst + Follow`（auto k）**，写进 `96` 模板：
  `MGPU_METER_GRID=inst`（周期 = 本批真实间隔/k，钳 116..rmin）+ `MGPU_FOLLOW=1`（重锚用中位偏移去偏，消 `SyncQPCTime` 滞后/抖动）。备选 `trend`（率更稳、体感更匀速）一行 env 可切。
- **关键认知**：平滑度 ≈ 输出"率"的稳定度（匀速），不是 gap 计数；"落正确 vblank"本质是**显示驱动/flip 队列**的活，app 侧只能近似。
- **驱动级探索结论（均探明，默认关闭、env 门控）**：
  - `IAmdExtFlipMeter`（AMD 驱动 flip metering，OptiScaler FlipMeterSwapChain 用的）：在**A卡覆盖层 + 双卡 host** 上恒 `E_NOINTERFACE`（已排除 waitable/模块/隐藏窗口/全屏/真实链等因素）→ **不可用**。
  - `AntiLag 2`（`IAmdExtAntiLagApi`）：**可 init 成功**，但与我们"按批 present"的 app meter **叠加冲突**（gap 变差、flip 冲 >120）；要真用它需"呈现重做（关 app meter + per-output-frame 帧类型 + 去 waitable 门）"，现架构难干净接。
  - 二者都需"逐输出帧交驱动"，与当前**按批 present（k 帧由 XeFG 内部出）**的架构不契合。
- **结论**：现实最优 = **app 侧 inst+follow**（gap 最低那档、内容/时间对得上、无不脱同步）。驱动级落 vblank 若要再进一步，是"呈现重做"级工程（presenter thread / per-frame 控制），留待后续。
- **2026-12-08 补充（第三方案，已分析，未落地）**：MFG-Unlocker V1.7.1 的 **flip queue** 就是"呈现重做"的现成形态，且 **RX 6000/6750 GRE 走的就是它**（不需要任何驱动扩展）：把等待从"present thunk 里 CPU 睡到 QPC 槽"改成"在 SDK 的 presentation queue 上塞 `Signal(ready)+Wait(gate)` + 独立 TIME_CRITICAL meter 线程开闸"，flip 时刻由 GPU 队列顺序决定；节奏用**媒体抖动缓冲时钟**（率 EMA/8、相位 ±4%、目标=生产延迟 p90+2ms、0.5 批底缓冲）+ 反自锁证据。与其 DLL（3.0.2，`ec5e0c65…`，22957432 B）**同一份** ⇒ RVA/偏移直接可用（含我们没用的批首 caller `0x220db2`，队列偏移 `ctx+8→+8→+0x28`）。完整分析 + A/B/C 三条落地路线见 [`docs/findings/FLIP_QUEUE_MFG_UNLOCKER.md`](../../../docs/findings/FLIP_QUEUE_MFG_UNLOCKER.md)。
- **2026-12-08 落地（主线：flip queue）**：MFG-Unlocker 的呈现方案已完整移植 ——
  `src/fg/flip_queue_win.cpp`（`Signal(ready)+Wait(gate)` 排在 XeFG 的 presentation queue 上 +
  TIME_CRITICAL meter 线程开闸 + `GatePassLead`/`WaitMargin` + 400 ms 看门狗）、
  `include/mgpu/fg/flip_queue.h`、纯核批次判定 `include/mgpu/runtime/flip_batch.h`；
  `Detour` 顶部按 `MGPU_FLIP_QUEUE=1` 走闸门（安装失败自动回退 meter），
  host 强制 takeover、`MGPU_HOST_BUFFERS` 上限到 8、每窗打印 `[host] flip queue: …`，
  模板 `96c_vrr_host_flipq.bat.in`。**app 侧 meter 保留为对照**：`96`（inst+Follow）、
  `96b`（buf 时钟）、`96c`（flip queue）一行 env 切换。
  另：纯核 `flip_buffer_clock.h` + `flip_batch.h` 共 13 组 / **117 断言**；Linux `ctest` **49/49**；
  `xefg_pacing_win.cpp` 与 `flip_queue_win.cpp` 都用最小 Windows/D3D12 桩做过
  `-Wall -Wextra -fsyntax-only`（零 error/warning）。
- **2026-12-08 真机首跑（flip queue 已通）**：真机暴露并修掉四件事 ——
  ① 链 buffer **>4 会 device removed（0x887A0005）**，96c 固定 `MGPU_HOST_BUFFERS=4`
  （capacity=3，正好装下 4X 整批）；② 我们 hook 的是 present **thunk**，Detour 首参是
  **presenter**，队列改取 `presenter+0x10`；③ thunk 只有一个调用点（0x220A57），批身份改成
  站点无关（`arg7 bit0` + `burst[8]` + `(arg6-frames)/8`）；④ 批首那张拿不到 burst，
  用上一批的 `generated` 开批。实测：`out/batch≈3`、`refuse=0 wd=0 ready_to=0`、
  `pass=26µs`、`margin≈525µs`、`present p50=2.27ms`、`vrr=active`。
  菜单场景提交间隔抖（14–41ms）导致 `late` 增长属预期，正式判读要在游戏场景内。
- **2026-12-08 跟进上游 V1.7.3（`idlelatency.1`）**：链的
  maximum frame latency 不再在队列启动时抬到 `buffers-1`，而是"有批在出才抬、连续 16 个
  非批 Present 后降回链自己的值"。我们照此实现（`flip_queue::install` 读 base 不抬、
  `before_present` 批首/被拒批抬到 capacity、新增 `note_present()` 闲时降），
  backend 的 `SetMaximumFrameLatency` 恢复为 1。时钟常量/RVA/闸门机制**均未变**，
  移植仍逐值一致。
- **长跑入口**：`03e → 96c → 99`（96c = flip queue；96 = inst+Follow 对照，96b = buf 时钟对照）。
- **2026-12-08 路线决策（最终版，路线 A）**：**保留我们的宿主与双卡全部成果**（三态 1X→MEASURE→RUN、
  WGC+xm 传输、cap/VRR、颜色/HDR），只把**呈现层改成与 MFG-Unlocker 同构**：
  ① desc 建链 + 8 buffers；② MinHook **native Present(0x21F730) + native Pace(0x21EE30)**；
  ③ owner = `CreateContext` 的 handle；④ 上游 `sdk_pacing.cpp` **原样编入**（我们只补 9 个 shim 符号）。
  自研 flip queue / meter 降级为回退（`MGPU_XEFG_PACING=self`），单测保留。
  完整规划（M0–M5 / 验收 / 风险 / 追上游流程）见
  [`docs/design/ROUTE_A_MFG_NATIVE_COMPAT_PLAN.md`](../../../docs/design/ROUTE_A_MFG_NATIVE_COMPAT_PLAN.md)；
  外部托管 OptiScaler（路线 B）仅作备选。
- Windows `ctest` 49/49；Linux 纯核单测（flip_buffer_clock 88 断言 + flip_batch 35 断言）通过。




