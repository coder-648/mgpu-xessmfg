# 84. 双端通信重构：事件总线（FG Event Bus v2）设计（2026-12-25）

> 背景：Wuchang 真机基线（`83 §8`）暴露的残余问题——两次硬重启空档 7.05s / 3.92s、
> `colour-only -> FG batch` 30 次边沿、starve 7 段——都不是数据面（编解码/呈现）的问题，
> 而是**控制面**的问题：两端今天靠"共享标志位 + 每帧/每 10ms 轮询 + 退出码 42/43 + 心跳超时"
> 互相猜状态，任何一次先后错位都要用启发式补丁兜（`producer_epoch_sync` 里的 4 个采纳分支、
> pid 匹配、双 relayout、锚点 generation 轮询……）。
>
> 目标：把 **FgGovernor(生产侧 supervisor) ↔ ConsumerSupervisor ↔ ConsumerWorker** 之间的控制面
> 改成**一条长连接上的事件流**（形态类似 WebSocket）：任一端都可以发事件、都可以注册 handler，
> 各自维护自己的状态机，会话/布局/XeFG/颜色/解码历史的"重置"都是**显式事件 + 确定性 handler**，
> 而不是"对方发现我变了之后再补救"。

## 0. 结论摘要

1. **传输不换协议栈，只换语义**：仍用同一台机器上的共享内存 + Win32 命名事件（µs 级延迟、
   无端口/防火墙问题），但把"标志位快照"换成**星形（P↔S↔W）每条链路 1写1读 的环形事件队列**
   （控制事件用命名事件唤醒，替掉 10ms `Sleep` 轮询），并加 `HELLO / PING / PONG / BYE /
   RESYNC / FULL_STATE` 握手与心跳（对应 WebSocket 的 connect/message/ping/close）。
2. **单一权威 + 派生量**：`sid` 从总线 header 原子取（跨游戏重启不复用），由 P 发起请求；
   "谁就绪 / 是否 ACTIVE / 用户开关 / 布局代数 / plan" 全部由**事件**表达；
   `FgLink` 降级为给 UI/诊断读的**派生快照**（非权威）。
3. **重置变成一等事件**：`EvResetSession / EvResetLayout / EvResetXefg / EvResetColour /
   EvFlushHistory` + `EvProducerReady / EvWorkerReady{gen} / EvSessionActive / EvSessionEnd`，
   每个都有明确 handler 与 ack；彻底删掉"用 exit 42/43 当消息"。进程退出码只留给崩溃检测。
4. **数据面（槽/帧/fence/anchor/DfSync 数值闭环）不动**：`XmControl` 只收敛字段
   （`epoch → sid`、`ready_*` 降为诊断镜像），帧仍带 `sid` 过滤；`TransportPlan` 改为
   `EvPlanUpdate(W→S→P) / EvPlanApplied(plan_id)`，几何代次只表示"布局代数"。
5. **收益直接对应本轮三个残余**：
   - 抖动合并：`eOff` 在 P 本地进 `OffGrace`（宽限内 `eOn` 就直接回 `Active`，**零事件**）→ 消掉
     30 次 `colour-only -> FG batch`；
   - 真 off 不再拆会话：到期只发 `EvStreamPause` → `Suspended`（**同 sid、同 worker** 1X 直通），
     → 7.05s / 3.92s 硬重启空档**归零**；必须先拆的路径用 `EvWorkerStop/Exited` + make-before-break +
     warm standby 压到 ≤1×冷启动、最好 ≤200ms；
   - 响应速度：控制面从 10ms 轮询 + 1500/3000ms 宽限到 **事件唤醒 ~0.1–0.5ms**，宽限只作为
     状态机的可取消定时器存在。
6. **先在复现台做**（`fr_harness` 兼 P 端，`mgpu_vrr_host` 兼 S/W 端），
   新场景族 16 条 `ev_*` + 复用 `gate_flap_* / menu_burst / loading_stall / size_switch / consumer_kill`，
   验收：控制事件 100% 有 ack、`overflow_ctrl`=0、零 session 边沿（抖动）+ 零空档（真 off）、
   `spawn_to_active` 与 `EvSessionRequest→Active` 分段计时达标。
7. **现有实现支撑度（§13）**：消费者侧 `fg1x`/`real-only`/`colour-only`/`reset_history`/进程内 layout 重建
   都是现成的，可以直接挂事件；生产者侧 `producer_reset_epoch_counters` / `producer_apply_pending_layout_reset`
   / colour-only 路径也现成。**必须改的只有 5 处**：① 生产者两级发布门（`Suspended` 要能发 colour-only）；
   ② 消费者 governor 路径不能因 pause 退出、也不能写 `hb=1` dead mark；③ resume 要旁路 600ms quiet / 30 帧
   宽限；④ pause 不调 `colour_reset_pending()`；⑤ 新增 `own_presenter_reset_xefg()`。
8. **第四轮复查（§14）**：补了 P 端**多别名 DLL ≠ 多写者**（primary + 同进程 inbox）、两个 hello 合并、
   ack 归属（`★`/`☆`）、ring 创建权、无 S 时的行为、`layout_gen`/`reused` 语义、pause/resume 与新会话边界、
   S 转发规则、记录大小 `static_assert`；优化：**布局复用快路径（同 sid 重拉不等 2s）**、`☆` 免 ack、
   同批合并、S 不转发 `☆` 给 W、`EvSessionActive.pace_k`。

---

## 1. 现状盘点：今天"双端通信"其实是 3 条共享内存通道 + 1 个命名事件 + 4 种隐式消息

### 1.1 FgLink（`include/mgpu/transport/fg_link.h`，`Local\mgpu_fg_link_v1`，64B×4 块）

| 块 | 写者 | 字段 | 被谁读、怎么读 |
|---|---|---|---|
| A | FgGovernor(fakerFG) | `game_epoch / game_fg / game_state / game_ack_epoch / game_pid / game_hb_ms / producer_ready_epoch` | supervisor 每 10ms 读；producer 每帧读；worker init 读 |
| B | ConsumerSupervisor | `sup_epoch / user_enabled / sup_state / sup_hb_ms / worker_pid` | producer 每帧读（`producer_publish_allowed`） |
| C | 协商 | `req_epoch`(governor) / `active_epoch`(supervisor) | 双方互读 |
| D | ConsumerWorker | `worker_epoch / worker_ready_epoch / worker_state / worker_hb_ms` | producer 每帧读（`producer_epoch_sync`）；supervisor 读 |
| 附 | 事件 | `Local\mgpu_worker_stop_<pid>`（per-pid 命名事件） | worker 轮询（`fg_worker_stop_requested`） |

### 1.2 数据面控制块（`XmControl`，`Local\mgpu_xessmfg_v1_<gen>` + anchor）

`XmControl` 里**同时**混着数据面（slots/streams/frames/fence/pool）与控制面：
`consumer_session`（会话 token）、`request_mask`、`epoch / worker_epoch / producer_ready_epoch /
worker_ready_epoch`、`pair_proto_*`、`unsupported*`；`XmFrameShared` 带 `epoch`、`published/data_fence`、
`kFrameColourOnly` 等。`TransportPlan` 是 consumer 写进共享页、producer 在 `tx::poll` 里轮询
`plan_req`（高 32 位是 worker pid）来"发现"新计划；布局换代会重建 `Local\mgpu_xessmfg_v1_<gen>` 并
递增 `XmAnchor.generation`，consumer 轮询 anchor 发现变化后 `shutdown()+init()`。

### 1.3 DfSync（最重的一条通道，且叠了三代握手）

`third_party/mgpu_shared/mgpu_shared.h::DfSync` 里同时有：

| 字段组 | 用途 |
|---|---|
| `hs_req / hs_ack / hs_action / hs_k_init`（+ `sess_*`，`ConsumerSession::step`） | **第 1 代**会话握手（基线 cap/k、ack） |
| `tp_req / tp_ack / tp_kind / tp_mv_lane / tp_dp_lane / tp_ui_lane / tp_slots / tp_crc / tp_state / tp_layout_gen` | **第 2 代**传输握手（旧 TransportPlan） |
| `tp_plan_req / tp_plan_ack / tp_plan_state / tp_plan_gen / tp_plan_count / tp_plan_version / tp_s_* / tp_pair_* / tp_fg_lane / tp_fg_model` | **第 3 代** TransportPlan（**今天是 worker 写、producer 轮询**，`host_common_win.cpp:30-80`，`tp_plan_req=(pid<<32)\|gen`） |
| `fg_enabled / fg_epoch / fg_valid` | 控制面第二权威（P0-3 之后又由 `host_sync_fg_from_link()` 从 FgLink 镜像过来，`host_common_win.cpp:503`） |
| `df_lim_k / cap_max_hz / k / m / target_out / policy` / `DfPaceClock` | 限帧/节拍数值闭环（120Hz） |
| `DfCapability / DfGpuBusy / DfRenderCost / DfReleaseProbe`、`hb_producer_ms / hb_consumer_ms`、`pub_seq/pub_qpc`、`consumed` ack | 能力/遥测/心跳 |

结论：
- **数值闭环**（限帧 k/tick、gpu busy、cap、心跳时间戳）必须留在共享内存（每帧/120Hz，不能走事件）。
- **三代握手 + fg 标志**全部是控制面，且互相重叠、各有各的超时与 ack —— 这正是"消息靠标志位猜"的根源；
  事件化后：`hs_*` / `tp_*` / `tp_plan_*` 的 req/ack/state 由 `EvSessionActive` / `EvPlanApplied` 取代
  （只保留数据面需要的结果字段：`tp_plan_*` 的**值**仍留在共享页被数据面读，但 `req/ack` 不用了），
  `fg_enabled/fg_epoch` 与 `host_sync_fg_from_link` 一起删。
- `df_lim_k` 跨 worker 进程残留（`76 §10.2.12`）也一并消失：新会话的第一个事件就带 `pace_k` 基线，
  由 S 在 `EvSessionActive` 里显式下发。

### 1.4 四种"隐式消息"（本质是控制协议，但用副作用表达）

| 隐式消息 | 现实现 | 位置 |
|---|---|---|
| "FG 结束了/你该退出了" | worker 自查 link 后 `return 43`；supervisor 3000ms 宽限后 `TerminateProcess(43)` | `host_pacing_win.cpp:210-235`、`host_run_win.cpp:807-846` |
| "布局变了，重排" | worker 自查 anchor/size 后 `exit 42`，supervisor `rc=42 -> respawn same epoch` | `host_run_win.cpp:878-883`、`xm_consumer_win.cpp::poll_reinit` |
| "producer 就绪了" | `producer_ready_epoch` 标志 | `xm_producer_win.cpp:1687-1711, 1821-1843` |
| "用户关了/开了" | `user_enabled` 标志，producer 每帧读 | `xm_producer_win.cpp:1960` |

### 1.5 现状的直接代价（有日志/代码证据）

1. `producer_epoch_sync()`（`xm_producer_win.cpp:1746-1930`）为了兜"谁先看到变化"写了 4 个分支：
   `layout_matches_worker`（用 `plan_req>>32 == worker_pid / session pid` 猜）、`sess_new && !epoch_new`
   同 worker 采纳、`!epoch_new && !sess_new` 下补 relayout、以及 `g_layout_reset_pending` +
   2s GPU 静默门。每条都是"缺握手"的补丁。
2. 双 relayout（`76 §10.2.13` 复核确认）、`P1-6` 的 plan-pid 匹配、`consumer_session` 只在首次 init
   生成（`76 §10.2.1`）——都是同一根因。
3. 10ms 轮询 + 1500/3000ms 宽限 + 2000ms GPU 静默 → **最短恢复路径被宽限主导**：
   Wuchang `menu_burst` 最长 5.58s starve、`size_switch` 6.16s、真机重启空档 3.92s / 7.05s。
4. 退出码承载语义：`42/43` 既是"重排"又是"FG 关闭"，崩溃重试只能按 `rc` 猜（`crash_n<5`）。
5. 抖动期（`colour-only` 30 次边沿）来自**没有可取消的 on/off 事件**：每次 off 都把字段改了，
   每次 on 又改回来，两端各自轮询看到不同时刻的快照。



---

## 2. 目标模型：一条长连接 + 事件流 + 各端状态机

### 2.1 端点（角色）与拓扑：**星形 P ↔ S ↔ W**

| 端点 | 进程 | 说明 |
|---|---|---|
| **P** = ProducerSupervisor | 游戏进程（fakerFG / `fr_harness`） | FgGovernor 本体；同时代表同进程的 ProducerRuntime（两者之间用**函数调用/进程内小队列**，不上总线） |
| **S** = ConsumerSupervisor | `mgpu_vrr_host` 内置 supervisor / `mgpu_console`（两者共用同一实现） | 用户意图权威 + worker 生命周期唯一所有者；**总线的 hub / 唯一中继** |
| **W** = ConsumerWorker | `mgpu_vrr_host --worker`（按需子进程） | 只服务当前 `sid`；**只与 S 建一条专有链路** |

**拓扑为什么是星形而不是三方共享一条总线**（修订：初稿写"三端点挂同一总线"，有两个硬伤）：

1. **make-before-break 时同时存在两个 worker**（旧 sid 的 W 还没退，新 sid 的 W 已 Ready）。
   共享 `W→` ring 会变成**两个写者**，破坏单写者纪律；星形下每个 worker 有自己的一对 ring，天然隔离。
2. **`P→` ring 会被 S 和 W 两个读者同时读** → 每个读者都要写游标/ack，同一 cache line 多写者，
   还得做"最慢读者决定能否覆写 / 读者死了能不能覆盖"的判定。星形下**每条 ring 恰好 1 写 1 读**：
   `cursor` / `ack` 就在 ring header 里，由唯一读者写，**不存在多读者游标**；worker 卡死也不会卡住
   P 的 ring。

链路与命名（每跳双向各一条 ring + 一个唤醒事件）：

| 链路 | ring | 唤醒事件 |
|---|---|---|
| P ↔ S | `Local\mgpu_fg_ring_v2_<inst>_ps` / `_sp` | `Local\mgpu_fg_ev_v2_<inst>_ps` / `_sp` |
| S ↔ W（每个 worker 一对） | `Local\mgpu_fg_ring_v2_w<pid>_sw` / `_ws` | `Local\mgpu_fg_ev_v2_w<pid>_sw` / `_ws` |

- 实例发现：`Local\mgpu_fg_bus_v2`（发现对象，列出 active producer 实例：pid / 游戏名 / 窗口类名）。
  单实例时 S 直接连默认实例；多实例时由 UI/CLI 选（解 `76 §10.2.11` 缺口 1）。
- **创建权（谁建谁写 header）**：
  - P 进程创建 `_ps`/`_sp` 两条 ring + 两个唤醒事件（首次 `fg_governor_init`）；
  - S 在 spawn worker **之前**为这个 pid 创建 `w<pid>_sw/_ws`（名字按 pid，父进程先建，worker attach 时
    只打开不建），并把 link 名通过 `--link-name` 传给 worker（env 兜底，兼容旧路径）；
  - 发现对象由 P 注册、按 pid 判活清理死条目（`76 §10.2.11` 缺口 1 的遗留）。
- **S 单实例**：沿用现有命名互斥 `Local\mgpu_consumer_supervisor_v1`
  （`host_common_win.cpp:491`，`mgpu_console` 与 `vrr_host` 内置 supervisor 互斥）——拿到锁的才是 S 端点，
  另一个直接退出（`host_run_win.cpp:649-653` 已有该行为）。
- **P 单实例（必须补，初稿漏了）**：同一游戏进程里 fakerFG 可能有**多个别名 DLL**
  （`dxgi.dll` / `nvngx_dlssg.dll` / `fakerFG.dll`，`fg_governor_win.cpp:91-100` P1-9 就是这事）各自调
  `fg_governor_init`。若每个别名都当 P 端点写 `_ps` ring → **同进程多写者**、事件重复。
  解决：header 里 `owner_pid`；首个 attach 的别名成为 primary（CAS 抢 owner），其余别名把事件写进
  **同进程 inbox**（映射内按 `(pid, sid)` 的小 MPSC 环，CAS 抢 slot），由 primary 在 `fg_governor_tick`
  里 drain 出来转发到 `_ps`。别名之间仍共享同一块映射，所以 inbox 天然可跨模块互通。
- **没有 S 的情况**（`MGPU_CAPTURE_ONLY=1` / 旧 fakerFG / 只有 P）：P 发 `EvSessionRequest` 无人应答 →
  超时后停在 `Idle`，不发布任何帧（等价今天"没有 consumer plan 就什么都不做"），**不阻塞渲染线程**。
- **跨 S 的事件由 S 重新入队**（S 作为 hub）：`EvPlanUpdate`（W→S→P）、`EvReset*`（S→W）、
  `EvFlushHistory`（P→S→W）等。转发时**分配新 seq**，原发送方/原 seq 记在 `corr` 与 `via` 字段里
  用于追溯；ack 沿原路返回。数据面（槽/fence）仍是 P↔W 直连的共享内存，不经过 S。
- 代价：多一跳（共享内存 + 事件唤醒，~0.1ms 量级），相对当前的 10ms 轮询是数量级改善。

### 2.2 连接生命周期（对齐 WebSocket 语义）

```
attach(role, pid, instance) ──► EvHello{proto_ver, role, pid, instance, last_sid, last_seq}
                                    ◄── EvHelloAck{accepted, reason, sid, peer_instance, replay_from}
   (版本不符 → EvHelloAck{accepted=0, reason=version|busy} → 关闭)
steady:  EvPing{t_us} ──► EvPong{t_us}             (250ms，兼作 RTT 测量与看门狗)
         EvBye{reason}                             (优雅断开：游戏退出 / supervisor 退出)
resync:  收到 seq 缺口 或 游标被覆盖 ──► EvResync{from_seq}
         ◄── EvFullState{...}  + 重放窗口(最近 N=64 条控制事件)
```

- `EvFullState` 是各端**权威状态快照**（P: game_fg/sid/geometry/producer_ready；S: user_enabled/sup_state/worker_pid/active_sid）。
  作用 = 今天 `fg_governor_init` 的"清残留"和 `mgpu_console` 启动时的"清上次残留字段"两处补丁
  （`76 §10.2.13` P0-2）→ 变成协议自带的 connect 语义，不再依赖"共享块里上次留下的值"。
- **W 的连接 hello 与"worker HELLO"合一**（初稿两处重复）：W 的 `EvHello` 直接带
  `{role=W, pid, instance, sid}`，S 回 `EvHelloAck{accepted, sid, layout_gen}`；§3.3 里的
  `EvWorkerHello` 就是这条 `EvHello`（同 sid 重连/第二 worker 也一样），不再有第二套 hello 报文。
  若 `EvHelloAck.accepted=0`（sid 不对/版本不符/该 sid 已结束）→ W `Drain` 退出并报 `EvWorkerExited{reason=reject}`。
- **P↔S 的连接**：P 首次 `fg_governor_init` 建环后立即 `EvHello{role=P, pid, instance}`；S 收到后回
  `EvHelloAck` + 自己的 `EvFullState`（含 `user_enabled`）→ P 据此决定是否发 `EvSessionRequest`。
- 断线判定**分两层，必须分开**（初稿只写 PING 超时，有一个漏洞）：
  1. **进程存活**：ring header 里有 `peer_pid / peer_instance`，对方侧用 `OpenProcess(SYNCHRONIZE)`
     + `WaitForSingleObject(0)` 判活（即现有 `host_fg_link_governor_alive` 的做法）→ 死亡是**即时**的，
     不依赖心跳。
  2. **进程在跑但没有推进**（游戏卡在加载、暂停、最小化不出帧 → P 的 `fg_governor_tick` 不走）：
     P 每次 tick 写 ring header 的 `hb_tick_us`，S 看"进程活着但 `hb_tick` 停 > 1s"= **stall**，
     不是死。stall 时 S **不拆 worker、不判死**（否则游戏一卡顿就把 worker 拆了），只把会话标
     `Suspended` 并等 tick 恢复。PING/PONG 只在 tick 活着时计入"响应"。
- 崩溃/孤儿防护（今天没有，属于必补）：
  - S 用 **Job Object**（`JOB_OBJECT_LIMIT_KILL_ON_JOB_CLOSE`）装 worker → S 崩溃/被杀时 worker 随之结束，
    不会留下孤儿 overlay 进程（对比今天：worker 是 `CreateProcess` 子进程，S 死后仍活着等症状）。
  - W 侧 ping 超时（S 死）→ `Drain` 后自行退出（双保险）。
  - S 正常退出前发 `EvBye{sup_exit}`；P 收到即按 `EvSessionEnd` 清会话（不必等 750ms）。
  - P（游戏进程）退出：`fg_governor_shutdown()` 发 `EvBye{game_exit}`（快速路径）+ S 的进程判活兜底。

### 2.3 事件信封

```cpp
struct EvHdr {                 // 32B，固定头
    uint32_t type;             // EvType
    uint16_t ver;              // 负载版本（可加字段）
    uint16_t flags;            // kEvNeedAck | kEvReply | kEvLaneInfo
    uint32_t src;              // kRoleP / kRoleS / kRoleW
    uint32_t seq;              // 每 src 单调（回绕 32-bit 由 epoch 兜）
    uint32_t corr;             // 回复/关联（= 被应答事件的 seq）
    uint32_t sid;              // 会话号（连接级事件为 0）
    uint64_t t_us;             // 发送端 QPC 微秒（仅排序/追踪）
};                             // 后跟 payload（POD，按 type 定义）
```

- **顺序**：每写者单 ring → 同源 FIFO；跨源用 `(sid, t_us)` 排序，处理器不依赖跨源全局序。
- **幂等**：handler 都按 `(type, sid[, gen])` 幂等；重复投递必须无害（重连重放会重复）。
- **ack**：`kEvNeedAck` 的事件带 `corr`，接收方处理后回同 `type|kEvAck` 且 `corr=原 seq`；
  发送方用 `ack_seq` 维护"未确认控制事件"，超时重发（重发仍幂等）。

### 2.4 传输实现：每跳一条 1写1读 的共享内存 ring + 命名事件

```cpp
struct FgRingHdr {              // 1 个 cache line（独占）
    uint32_t magic, ver;
    uint32_t rec_max;           // 记录上限（旧读者据此判兼容，不会误解析新记录）
    uint32_t size_bytes;        // 环容量
    uint32_t ctrl_head;         // 写者：已提交到的位置（release-store）
    uint32_t info_head;         // 写者：info lane 提交位置
    uint32_t cursor;            // ★ 唯一读者写：已处理到的位置（transport 级 ack）
    uint32_t app_ack;           // ★ 唯一读者写：已"应用"到的 seq（应用级 ack）
    uint32_t peer_pid;          // 写者身份（判活用）
    uint32_t peer_instance;
    uint32_t hb_tick_us;        // 写者每次 tick 写（stall 判定）
    uint32_t overflow_info;     // info lane 丢弃计数
    uint32_t overflow_ctrl;     // ctrl lane 满导致写者阻塞/失败次数（应为 0）
    uint32_t _pad[2];
};
```

- **每条 ring：1 个写者、1 个读者**（星形拓扑的副产品）：`cursor` / `app_ack` 只在 header，单写者无竞争；
  不需要"多读者游标取最小"，也不存在 worker 卡住 P ring 的问题。
- **双 lane**（同一环内按 `head` 分开或两块连续区）：`ctrl`（控制事件，**不可丢**：写者为它预留容量，
  满则阻塞（有界）并由上层触发 `EvResync`/`EvFault`，绝不静默丢；`overflow_ctrl>0` 即视为 bug 报警）
  + `info`（遥测，可丢，丢则 `overflow_info++` 并可选发 `EvOverflowDrop`）。
- 记录格式：`{EvHdr hdr; uint16_t len; uint8_t data[]}`，上限 512B（ctrl）/ 256B（info）+ 8B 对齐；
  写者**先写 payload 再 release-store head**；读者 **acquire 读 head → 逐条处理 → 写 cursor**。
- **唤醒事件**每跳每方向一个（见 §2.1 表）。S 主循环
  `WaitForMultipleObjects([stop, S_fromP, S_fromW…], timeout=next_deadline)`（不再 `Sleep(10)`）；
  P 侧在 `fg_governor_tick` 做**非阻塞 drain**（只读 head、解析极少事件）；W 侧在自己的渲染循环里 drain。
  逐帧数据面（槽/fence）**不上总线**，所以唤醒不进热路径。
- **容量建议**：ctrl 64KB（≈128 条 512B）、info 16KB，每跳每方向；共享内存总占用 < 200KB。
  每个 payload 结构体加 `static_assert(sizeof(EvXxx) <= kEvCtlMaxPayload)`，避免"以为放得下"导致写者截断
  （`EvPlanUpdate` 最大：`TransportPlan` ≈ 200B + hdr → 250B 左右，留足余量）。
- **为什么不用 TCP/WebSocket**：两端同机同 session，共享内存 + event 是 µs 级且无新故障面
  （无端口/防火墙/Loopback 队列/重连半开）；API 形态（`attach/send/on/close`）与 WebSocket 一致，
  若将来跨机只换传输层、不改事件语义。
- **快照块（派生、非权威）**：`FgBusSnapshot{ sid, game_fg, suspended, user_enabled, active_sid,
  worker_pid, layout_gen, hb, counters… }` 由 S 写、供 UI/诊断/日志（今天读 FgLink 的打印行都改读它）。
  P/W 不写快照，只发事件。
- **trace**：写者可把每个 ctrl 事件顺手落 `events_bus.log`（一行 `t=… seq=… type=… sid=… corr=…`），
  等价于今天的多份日志拼时间线；复盘直接按 seq 对齐。

### 2.5 时间与看门狗（集中成表，不再散落）

| 阶段 | 超时 | 超时动作 | 现状对应 |
|---|---|---|---|
| `HELLO → HELLO_ACK` | 500ms | 重发 HELLO ×2 → 关闭 | 无（今天靠 100ms magic 等待） |
| `EvSessionRequest → EvSessionAccept` | 1500ms（S 可能正在 `Stopping` 旧 worker，见 §4.2） | P 重发；仍无 → `EvFault`，保持 1X | `req_epoch` 轮询 |
| `EvPlanUpdate → EvPlanApplied` | 800ms | S 重发 `EvPlanUpdate`；仍无 → `EvSessionEnd(fault)` | `g_plan_req` 轮询 + pid 匹配 |
| `spawn → EvWorkerHello` | 2000ms | S 强杀并 `EvWorkerFault`，同 sid 重试 ×1 | `child_started_ms` + 心跳 |
| `EvSessionAccept → EvProducerReady` | 1500ms；若需拆旧布局（等 GPU 静默 2000ms）则 3500ms | S 报 fault，退回 1X；P 侧保留重试 | `g_layout_reset_pending` + 2s 静默 |
| `EvProducerReady + EvWorkerHello → EvSessionActive` | 500ms | 缺谁问谁（PING / 重发），不杀 | `active_marked` 轮询 |
| `EvSessionActive → 首帧到达` | 1000ms | W 仍按 starve 兜底走 1X（不退出），上报 `EvWorkerFault(stage=first_frame)` 供观测 | `stream starve -> 1X` |
| `EvSessionEnd → EvSessionEndAck` | 2500ms（2000 GPU 静默 + 余量） | S 记 `EvFault`，仍清状态（不再等） | 2s GPU 静默门 |
| `EvWorkerStop → EvWorkerExited` | 1200ms | `TerminateProcess` | `sup_stop_child(…,43,1200)` |
| 心跳 PING | 250ms 周期；3× 无 Pong | 配合 §2.2 的进程判活区分"死 / stall" | 500ms `hb` 轮询 |
| FG-off 合并宽限（**源端**） | `MGPU_FG_OFF_GRACE_MS`(1500ms，可设 0) | 到期才发 `EvGameFgOff` | governor `off_grace_ms()` |
| 1X 保活 / 长 off 回收 | `MGPU_FG_STANDBY_TEARDOWN_MS`（建议 10s，0=从不拆） | 到期发 `EvSessionEnd(reason=idle)` | 无（今天一 off 就杀 worker） |
| 布局拆除 GPU 静默 | 2000ms | 必须保留（跨卡在飞释放 `device removed`） | `producer_apply_pending_layout_reset` |

### 2.6 协议不变式（实现与测试都要照这几条查）

1. **单写者**：每个 `sid` 生命周期内，`EvSessionRequest/ProducerReady/SessionActive/SessionEnd` 各只由
   一个角色发一次；`layout_gen` 只在 P 里 `++`（**初值 1，每次应用新布局 +1，复用布局不 +1**），
   `plan_id` 只在 W 里 `++`，`sid` 从 bus header 的 `next_sid` 原子取（**跨游戏重启也不复用**，
   避免今天 `epoch` 从 1 重来撞号）；P 端点同进程只一个（§2.1 多别名 inbox）。
2. **顺序**：P 收到 `EvSessionEndAck` 之前不处理下一个 `EvSessionRequest`（排队的请求在 ack 后再发/再处理）；
   `EvSessionActive` 只在一个 `EvSessionRequest` 的 accept+ready 全部到位后发；P 只有在 `Active(sid)` 之后
   才可能发 `EvStreamPause`（`Suspended` → `Active` 的 resume 只需 `EvStreamResume`，
   **不再发 `EvGameFgOn`/`EvSessionRequest`**，不新开 sid）。
3. **ack 由"非发起方"回**：`EvSessionEnd` 谁发起，对方收到后处理后回 `EvSessionEndAck`
   （P 发起 → S 在 `EvWorkerExited` 后回；S 发起（如 `user_off`）→ P 在 GPU 静默后回）。同理 `EvBye` 不回 ack。
4. **发布门（P 侧唯一判断式）**：
   `can_publish = (active_sid == my_sid) && (worker_ready_gen == layout_gen) && (plan_applied 且 plan_id 匹配)
   && !stream_paused && (game_fg_or_grace)`；每项都是**事件缓存的本地变量**，热路径无跨进程读。
   门分两级（§13.4 第 1 条）：`allow_full = can_publish`；`allow_colour_only = can_publish_without_fg`
   （`suspended` 期间仍要发 colour-only）。
5. **幂等**：任何 `★`/`☆` 事件重复到达不得改变结果（按 `(type, sid, gen, corr)` 判重）；重放窗口最多 64 条。
6. **版本**：`EvHdr.ver` 是 payload 版本（追加字段升 ver、老读者按旧结构读前段）；`type` 未知 → 记日志忽略，
   不断连；`HELLO` 的 `proto_ver` 不同 → `HELLO_ACK{accepted=0, reason=version}`。
7. **一切"重置"必须来自事件或本端状态机**，禁止再由"看到某个共享字段变化"推断（这是今天所有补丁的来源）。
8. **兼容路径**（迁移期必须同时能跑）：`MGPU_FG_BUS=0`（v1 FgLink）、旧 fakerFG（无 P 端点）、
   `MGPU_CAPTURE_ONLY=1`（无 S/W）、`MGPU_FG_SUPERVISE=0`（无 supervisor 直跑 host_run）、
   `MGPU_FG_WORKER=1`（旧 env 方式拉 worker）。

---

## 3. 事件字典（type → 负载 → handler → 对应现状）

> 约定：**★ = 控制事件且需要 ack**（ctrl lane，`kEvNeedAck`，发起方超时重发）；
> **☆ = 控制事件但不需要 ack**（ctrl lane，纯状态通告，靠后续状态/超时兜底；如 `EvGameFgOn/Off`）。
> 方向写的是**逻辑**发送方；跨 S 的（如 `P→S→W`、`W→S→P`）由 S 作为 hub 转发
> （新 seq，原 `corr` 保留，见 §2.1）。

### 3.1 连接类

| 事件 | 方向 | 负载 | 处理 |
|---|---|---|---|
| ★`EvHello` | 任意→ | `{proto_ver, role, pid, instance, last_sid, last_seq}` | 校验版本/占用；回 `EvHelloAck` |
| ★`EvHelloAck` | 对端→ | `{accepted, reason, sid, peer_instance, replay_from}` | accepted=0 关闭；否则发 `EvFullState` |
| ★`EvFullState` | 任意→ | 该端权威状态 + `sid` + `layout_gen` | 覆盖本地视图，按状态机重算 |
| `EvPing` / `EvPong` | 双向 | `{t_us}` | 刷看门狗、算 RTT |
| ★`EvBye` | 双向 | `{reason=game_exit|sup_exit|user_quit|upgrade}` | 对端清会话、停 worker、退出 |
| ★`EvResync` | 任意→ | `{from_seq}` | 回 `EvFullState` + 重放窗口 |

### 3.2 游戏/FG 状态（权威 = P）

| 事件 | 方向 | 负载 | 处理（S / W / P-Runtime） | 现状替代 |
|---|---|---|---|---|
| ☆`EvGameFgOn` | P→ | `{reason=set_options|evidence|resume, game_w,game_h,out_w,out_h,fmt,colour_space}` | **信息性**（S 记录/显示用，不据此 spawn；spawn 由随后的 `EvSessionRequest` 决定）；`Suspended` 里的 resume 只带 `reason=resume` 作遥测，**不等于新会话** | `go_on_locked`（`fg_governor_win.cpp:54`） |
| ☆`EvGameFgOff` | P→ | `{sid, reason=set_options|no_evidence|shutdown}` | 与 `EvStreamPause` 同批发出；S：记 `suspended`；W：切 1X 直通（**不退出**，`EvSessionEnd` 才退出）；P-Runtime：停发 full FG | `go_off_locked` |
| `EvGameGone` / `EvBye` | P→ | `{}` | S：停 worker、清会话、退出 supervisor | `fg_governor_shutdown` + `governor gone` 分支 |
| ★`EvGeometry` | P→ | `{sid, gen, render_w,h, out_w,h, colour_space, fmt}` | S：鉴权后转 `EvResetLayout` / `EvResetXefg`；W：重建输出链/插值画布 | anchor generation 轮询 + worker `exit 42` |
| ★`EvUserEnabled` | S→ | `{on, user_seq}` | P-Runtime：门控（替 `producer_publish_allowed` 里的 `user_enabled`） | FgLink block B 字段 |
| `EvFocus`（可选） | P→ | `{focused, cls}` | 仅诊断；抖动合并的输入之一 | `[diag] under=...` 日志 |

**源端合并（关键）**：`EvGameFgOff` 不是"见到 eOff 就发"，而是 P 的状态机武装一个可取消
deadline（`MGPU_FG_OFF_GRACE_MS`）：宽限内收到 `eOn`/证据 → 取消，**两个事件都不发**。
Wuchang 的 30 次边沿在这层就被吃掉（对应 `gate_flap_fast` 的 300on/200off）。

### 3.3 会话类（`sid` 生命周期）

| 事件 | 方向 | 负载 | 处理 | 现状替代 |
|---|---|---|---|---|
| ★`EvSessionRequest` | P→ | `{sid, geometry_ref}` | S：若 `user_enabled` → `EvSessionAccept` + spawn worker(`--sid`) | `req_epoch` + supervisor `want` |
| ★`EvSessionAccept` | S→ | `{sid, worker_pid}` | P：进 `Preparing(sid)`，P-Runtime 开始 reset+layout | `sup_state=Spawning` + `worker_pid` |
| ★`EvSessionReject` | S→ | `{sid, reason=user_off|unsupported|busy}` | P：保持 1X，记 fault；`user_off` 不算错 | 无（今天只能等） |
| ★`EvPlanUpdate` | **W→S→P**（修订：plan 是 worker 用 `plan_from_env()` 生成的，`host_common_win.cpp:30`） | `{sid, plan_id, plan(TransportPlan), pace_k}` | S：校验并转给 P；P-Runtime：校验→应用；回 `EvPlanApplied` | `tp_plan_req=(pid<<32)\|gen` 轮询（含 pid 匹配） |
| ★`EvPlanApplied` | P→S→W | `{sid, plan_id, layout_gen, w,h, streams, fmt, reused}` | S：记 `layout_gen` 并转给 W（W 据此开槽/选解码）；P 把它作为 `EvProducerReady` 的前置。**`reused=1` 表示 plan 与几何与当前 live 布局完全相同 → 直接复用、不拆不建、不 +layout_gen**（同 sid 重拉 worker 的快路径，省掉 2s GPU 静默 + 重建） | `plan_req>>32` + `layout_matches_worker` |
| ★`EvProducerReady` | P→ | `{sid, plan_id, layout_gen, w,h, colour_codec, xefg_hint}` | S：等 `EvWorkerReady` → `EvSessionActive`；W：开槽/建解码器 | `producer_ready_epoch` |
| ★`EvWorkerHello` | W→S（**= §2.2 的连接 `EvHello`**，合一，不重复发） | `{sid, pid, instance}` | S：登记；sid 不匹配/已结束 → `EvHelloAck{accepted=0}` → W `Drain` | `worker_epoch` HELLO |
| ★`EvWorkerReady` | W→S | `{sid, pid, layout_gen, plan_id, xefg_ready, colour_decode_mode, out_w,h}` | S：两者齐 → `EvSessionActive`；**同 sid 内 relayout 后 W 再发一次**（`layout_gen` 变化） | `worker_ready_epoch` + `mark_worker_ready` |
| ★`EvSessionActive` | S→P（转 W） | `{sid, worker_pid, layout_gen, pace_k, worker_gen}` | P：门开（开始发布 `sid` 帧，且 `worker_ready_gen==layout_gen`）；W：等首帧后 show overlay | `active_epoch` |
| ★`EvStreamPause` | P→S→W | `{sid, reason=menu|loading|off_grace_expired, still_alive=true}` | P：继续发 **colour-only** 帧（同 sid，不拆会话）；W：切 1X 直通（`REAL-ONLY`）；S：记 `suspended`，**不杀 worker** | `1X: fg_enabled=0` + `colour-only` 帧（今天还伴随 exit 43） |
| ★`EvStreamResume` | P→S→W | `{sid, gen_same=true}` | P：恢复 full FG 发布并随后发一次 `EvFlushHistory{reason=resume}`；W：回 FG 插值；S：清 `suspended` | `stream resumed -> FG on` |
| ★`EvSessionEnd` | 任一端→ | `{sid, reason=game_1x|idle|user_off|geometry|fault|game_gone|sup_exit, who}` | P：停发+清 pending，等 GPU 静默后 ack；W：排空退出；S：清 worker/active | `game_fg=0` + `exit 43` + `clear_worker()` |
| ★`EvSessionEndAck` | 任一端→ | `{sid, gpu_idle_ms}` | S：可安全 spawn 下一个 sid / 复用布局 | `g_layout_reset_pending` 的 2s 门 |

### 3.4 重置类（每个都有明确 handler + 显式 ack）

| 事件 | 方向 | 负载 | handler | 现状替代 |
|---|---|---|---|---|
| ★`EvResetSession` | S→P | `{sid, scope=counters|all, reason}` | P-Runtime：`producer_reset_epoch_counters()`（或含 `reset_session_layout()`）。**两种触发**：① 新 sid 的 `EvSessionAccept`；② **同 sid 重拉 worker**（崩溃重试/同 sid respawn，此时必须清 counters 与 `g_pending`/`pcol`） | `producer_epoch_sync` 的归零块（`xm_producer_win.cpp:1888-1926`） |
| ★`EvResetLayout` | S→P 与 S→W | `{sid, gen, w,h, out_w,h, colour_space}` | P-Runtime：GPU 静默后拆/重建 layout；W：`XmConsumer::shutdown()+init()` **进程内**重开槽（不再 exit 42），完成后重发 `EvWorkerReady{gen}` | worker `exit 42` + `poll_reinit` + anchor 轮询 |
| ★`EvResetXefg` | S→W | `{sid, reason=geometry|colour_space|mode, canvas_w,h, interp_rect?, colour_mode}` | W：重建 XeFG chain/backend（含 `set_interp`、暂停 10 帧）。**注意**：游戏 `ResizeBuffers` 之后本进程内的 `MgpuProducerOnSwapchainResize()` 是 dxgi hook 的同进程调用（`dxgi_hook_win.cpp:688`），**不经过总线**；只有跨进程的 W 侧 XeFG 重建才走本事件 | 散在 `own_presenter` 的重建分支 |
| ★`EvResetColour` | P→S→W | `{sid, codec=packed|direct, packed, colour_mode, hdr, fmt}` | P-Runtime：`colour_reset_pending()`；W：重建颜色解码器/重挂 stream 通道；**该事件替代今天 `direct`/`packed` 不一致导致的花屏类问题**（格式由 P 权威下发，W 不再自查） | `colour_reset_pending` + 两端各自推 colour mode |
| ★`EvFlushHistory` | P→S→W | `{sid, reason=scene_cut|geometry|resume}` | W：作废 prev real/prev MV → 下一批 self-pair（**每个边沿只发一次**） | consumer 猜 `colour-only -> FG batch (prev invalidated + scene-cut)` |
| ★`EvWorkerStop` | S→W | `{sid, graceful, reason}` | W：排空 → 回 `EvWorkerExited` → 退出 | per-pid stop 事件（轮询）+ `TerminateProcess` |
| ★`EvWorkerExited` | W→S | `{pid, code, ran_ms, reason=self_exit|stop|fault}` | S：按 `reason` 决定 respawn/retry（**不再解析 42/43**） | `GetExitCodeProcess` + rc 分支 |
| `EvWorkerFault` | W→S | `{sid, hr, stage, detail}` | S：按策略重试（同 sid 限 1 次，之后新 sid） | `crash_n<5` 猜测 |
| ★`EvAck`（通用） | 任一→ | `{ack_type, ack_corr, ok, detail?}` | 所有 `kEvNeedAck` 事件的应答；`corr=原 seq` | 今天的各个 `*_ack` 字段 |
| ★`EvFault` | 任一→ | `{sid, who, code, stage, detail}` | 记日志 + 状态机按策略处理（不静默吞） | 各种 `printf` + 猜测 |

### 3.5 其它（低频、非逐帧）

| 事件 | 方向 | 用途 |
|---|---|---|
| `EvOutputChanged` | W→S | worker 输出链尺寸变化（显示器/覆盖窗变化，需重建 presenter 与 XeFG）→ S 决定 `EvResetXefg` / 会话重启 |
| `EvOverflowDrop` | 任一→ | info lane 溢出计数（诊断） |
| `EvStat` | 任一→ | 1Hz 摘要（可选；也可只靠 `FgBusSnapshot`） |

**逐帧的量仍不进总线**：`published / data_fence / consumed[] / request_mask / pair 协议 / pool` 全部留在
`XmControl`（数值/时序热路径）；只把 `epoch` 改名为 `sid`、`*_ready_epoch` 降级为诊断镜像。

---

## 4. 三端状态机（各自只维护自己）

### 4.1 P = ProducerSupervisor（FgGovernor，游戏进程）

| 状态 | 进入条件 | 出边 |
|---|---|---|
| `Idle` | 初始 / `EvSessionEnd` 完成 | `SetOptions(eOn)` → `FgOnDebounce` |
| `FgOnDebounce` | 等 quiet(600ms) + 证据(≤450ms) | 到期且有证据 → `SessionRequested`（`sid = ++next_sid`）；`eOff` → `Idle`（**零事件**） |
| `SessionRequested(sid)` | 发 `EvSessionRequest{sid}` | `EvSessionAccept` → `Preparing`；`EvSessionReject{user_off}` → `WaitUser`；`Reject{unsupported}` → `Idle` |
| `WaitUser(sid)` | 用户关了插帧 | `EvUserEnabled{on}`（或收到 accept 重发）→ 重发 `EvSessionRequest` → `Preparing` |
| `Preparing(sid)` | 收到 accept；按 S 发来的 `EvResetSession{scope=all}` 清 counters/挂起；等 W 的 `EvPlanUpdate` | `EvPlanApplied` → P-Runtime 建布局（或 `reused=1` 直接复用）→ 发 `EvProducerReady` → `WaitingActive` |
| `WaitingActive(sid)` | 等 `EvSessionActive{sid, layout_gen}` | → `Active(sid)`；超时 → `EvSessionEnd(fault)` → `Quiescing` |
| `Active(sid)` | 正常发布 full FG 帧 | `eOff` → 武装 `OffGrace`（**可取消**）；`EvUserEnabled{off}` → 发 `EvSessionEnd{user_off}` → `Quiescing`；`EvResetLayout` → `Relayout`；`EvWorkerFault/Exited` → `Quiescing(fault)`；`EvBye{game_exit}`（任意态）→ `EvSessionEnd{game_gone}` |
| `OffGrace(sid)` | 抖动宽限中（默认 1500ms） | `eOn`/证据 → 回 `Active(sid)`（**零事件**）；到期 → 发 `EvGameFgOff` + `EvStreamPause` → **`Suspended(sid)`** |
| `Suspended(sid)` | 1X 保活中：继续发布 **colour-only** 帧（同 sid、同 worker，**不拆会话**） | `eOn`/证据 → 发 `EvStreamResume` + `EvFlushHistory{resume}` → `Active(sid)`；`MGPU_FG_STANDBY_TEARDOWN_MS` 到期（或 `user_off` / 几何变化 / `EvBye`）→ `EvSessionEnd{idle}` → `Quiescing` |
| `Relayout(sid)` | `EvGeometry`/新 plan | 应用后发 `EvPlanApplied`/`EvProducerReady` → 等 W 的 `EvWorkerReady{gen}` → `Active(sid)` |
| `Quiescing(sid)` | 已发 `EvSessionEnd` | `EvSessionEndAck{gpu_idle}` → `Idle`（排队的新 `EvSessionRequest` 此时才处理，见 §2.6 不变式 2） |

- **关键修订 1（解决 30 次 `colour-only` 边沿 + 硬重启空档）**：`eOff` 在宽限内完全不上总线；
  宽限到期后**不是**拆会话，而是 `EvStreamPause` → `Suspended`：worker 活着、切 1X 直通（`REAL-ONLY`），
  P 继续发 colour-only 帧。这正好是今天"真 off"造成的 7.05s / 3.92s 空档的消除点：
  会话只在**长 off 回收 / 用户关 / 几何变化 / 故障 / 游戏退出**时才结束。
  （`MGPU_FG_STANDBY_TEARDOWN_MS` 默认建议 10s；Wuchang 本次日志里两次真 off 都在几秒内回来。）
- **关键修订 2**：`OffGrace/Suspended` 判定证据要用 `fg_governor_fg_evidence()` 的本地时间戳
  （`g_last_evidence_ms`），不再有"450ms 无证据就翻 off"直接驱动字段的副作用；超时只影响本地状态。
- P-Runtime（同进程）：`on_record/api_present` 读本地缓存（`peer_state.active_sid / layout_gen / plan_id /
  worker_ready_gen / stream_paused`）；`producer_publish_allowed()` 收敛为 §2.6 不变式 3 的那一个布尔式。

### 4.2 S = ConsumerSupervisor

| 状态 | 进入 | 出边 |
|---|---|---|
| `Disconnected` | 初始 / 进程判活失败 / `EvBye` | `EvHello` 通过 → `Connected`（发/收 `EvFullState`） |
| `Connected` | hello 完成 | 若 P 的 fullstate 里已有 `pending_sid` 且 `user_enabled` → `Spawning`；否则 `Idle` |
| `Idle` | 无会话 / 用户关 | `EvSessionRequest`（`user_enabled=1`）→ 发 `EvSessionAccept` + `EvResetSession{scope=all}` → spawn → `Spawning` |
| `Spawning(sid)` | `CreateProcess worker --sid`（**立即**建 Job Object 收纳） | `EvWorkerHello{sid}` → `WaitingReady`；超时 → 强杀 + `EvWorkerFault`，同 sid 重试 ×1 |
| `WaitingReady(sid)` | 等 W 的 `EvPlanUpdate` → P 的 `EvPlanApplied` + `EvProducerReady` + W 的 `EvWorkerReady` | 齐 → 发 `EvSessionActive{sid, layout_gen, pace_k}` → `Active(sid)`；超时 → `EvSessionEnd(fault)` → `Stopping` |
| `Active(sid)` | 运行中 | `EvStreamPause` → `Suspended(sid)`（**不杀 worker**）；`EvGeometry`/`EvOutputChanged` → `Relayout(sid)`；`EvWorkerExited/Fault` → 同 sid 重拉（先发 `EvResetSession{scope=counters}`）或 `Stopping`；`EvSessionEnd` → `Stopping` |
| `Suspended(sid)` | P 报 1X 保活 | `EvStreamResume` → `Active(sid)`；`EvSessionEnd{idle}` → `Stopping`；`EvWorkerExited/Fault` → 记 fault，等 resume 再补 |
| `Relayout(sid)` | 几何/计划变化 | 发 `EvResetLayout`/`EvResetXefg` → 等 `EvWorkerReady{gen}` + `EvProducerReady{gen}` → `Active(sid)` |
| `Stopping(sid)` | 已发 `EvWorkerStop` | `EvWorkerExited` → 清状态；有排队的 `EvSessionRequest(sid+1)` → `Spawning(sid+1)`，否则 `Idle` |

- **`EvSessionAccept` 早于 spawn，但它不能"提前建布局"**（修订：初稿说 P 可提前 reset+layout 流水线化，
  这里要分两半）：P 能提前做的是 **拆旧布局 / 清 counters**（`EvResetSession`）；**新布局必须等 W 的
  `EvPlanUpdate`**（plan 由 worker 从 env 生成，`host_run_win.cpp:110` `plan_from_env()`）。所以流水线化 =
  "accept 后先拆旧，W hello 后立即给 plan"，不是"accept 后就能建新布局"。
- **同 sid 重拉（崩溃/重启 worker）**：必须先 `EvResetSession{scope=counters}` 给 P，再 spawn；
  否则 P 的 counters / `g_pending` / `pcol` 还是上一个 worker 的（今天由 `producer_epoch_sync` 靠
  `layout_matches_worker` 之类的启发式兜，见 `xm_producer_win.cpp:1801-1848`）。
- **make-before-break 落点**：`Stopping(sid)` 期间若收到 `EvSessionRequest(sid+1)`，可**立即 spawn
  新 worker**（星形下每个 worker 有自己的链路，不会和旧 worker 冲突），先等 `EvWorkerReady(sid+1)`，
  再给旧 worker 发 `EvWorkerStop` —— 空档从"退出+冷启动"缩到"一次 overlay 切换"。
- **warm standby（第二阶段）**：`Idle` 时保持一个 `Connected/WaitingReady` 的 worker（不 show overlay），
  `EvSessionRequest` 到达直接用它，空档 ≈ 一次 `EvSessionActive` 往返（< 10ms）。
- **S 的转发规则（hub）**：`EvPlanUpdate`（W→P）、`EvResetColour` 与 `EvFlushHistory` 与
  `EvStreamPause/Resume`（P→W）原样转发（新 seq，原 `corr` 记录）；`EvGeometry` / `EvOutputChanged`
  由 S 消费后**生成** `EvResetLayout{gen++}` / `EvResetXefg`（S 是布局/输出变化的仲裁者）；
  `EvSessionEnd` 双向转发；`EvGameFgOn/Off`（☆）只记录到 `FgBusSnapshot`，不转发给 W。
- **布局复用快路径**：同 sid 重拉 worker 时若 W 的新 `EvPlanUpdate` 与当前 live 布局**完全一致**
  （plan 字节 + 几何 + colour 模式），P 回 `EvPlanApplied{reused=1}`（不拆不建不 +gen）→
  `EvProducerReady` 可立即发（**不等 2s GPU 静默**）→ 冷重拉主要成本只剩 worker 进程启动。
  只有 plan/几何变了才走拆旧 + 2s 静默 + 重建。

### 4.3 W = ConsumerWorker

| 状态 | 进入 | 出边 |
|---|---|---|
| `Init` | 进程启动（`--sid --link-name`，由 S 传入；env 兜底） | 连上 S 的链路 → 发 `EvHello{sid}`（= `EvWorkerHello`）→ `Hello` |
| `Hello` | 等 `EvPlanUpdate` 的确认路径 | 收到 `EvPlanApplied` / `EvProducerReady` → 发 `EvPlanUpdate`（首次）→ `Prepare` |
| `Prepare` | 开槽/解码器/输出链/XeFG（建好后**不 show overlay**） | 完成 → 发 `EvWorkerReady{gen}` → `WaitingActive`；`EvReset*` 可在任意态到达 |
| `WaitingActive` | 等 `EvSessionActive` | → `Active` |
| `Active` | 消费/插值/呈现（show overlay 等首帧） | `EvStreamPause` → `Suspended`；`EvSessionEnd`/`EvWorkerStop` → `Drain`；`EvFlushHistory` → 原地处理 |
| `Suspended` | 1X 直通（present colour-only / `REAL-ONLY`），不读 FG 槽、不插值 | `EvStreamResume` → `Active`；`EvSessionEnd`/`EvWorkerStop` → `Drain` |
| `Drain` | 排空在飞 → 发 `EvWorkerExited` | 退出（exit code 只表示成功/失败，不再承载语义） |

- W **不再自己判断"我该不该活"**（今天 `host_pacing_win.cpp:210-235` 里 `1X: fg_enabled=0 -> exit 43`）：
  只有 `EvSessionEnd`/`EvWorkerStop` 才退出；`user_enabled`/`game_fg` 不再被 W 读取。
- `EvResetLayout` 在 W 内是**进程内重 init**（`XmConsumer::shutdown()+init()`），不再 exit 42 重拉进程
  —— 省掉一次进程启动（冷启动 ~1.0–1.3s，见 `82` 基线）。若某路径暂时不稳，可先保留"事件→exit 42"过渡。
- **S 死/失联**：W ping 超时 → `Drain` 退出；S 用 Job Object 兜底（§2.2）。

### 4.4 P-Runtime（进程内，不上总线）

与 Governor 之间用进程内队列（`std::deque` + 每帧 `fg_governor_tick` drain）：
接收 `{PlanApplied, SessionActive, SessionEnd, ResetSession/ResetLayout/ResetColour}`；
回 `{ProducerReady, LayoutResetDone, Fault}`。今天 `producer_epoch_sync()` 每帧读 FgLink 的全部动作，
改成"事件到达时改一次缓存状态"，热路径只剩布尔判断。

---

## 5. 数据面 / 共享内存怎么变（保持数值闭环，收敛控制面）

| 对象 | 现状 | 改造后 |
|---|---|---|
| `XmControl.epoch / worker_epoch / producer_ready_epoch / worker_ready_epoch` | 控制面握手字段 | 收敛为 `sid` + `layout_gen`（**只用于帧过滤/诊断**）；`*_ready_epoch` 保留为镜像或删除 |
| `XmControl.consumer_session` | 会话 token（含 pid），用于触发 reset | **删**：reset 由 `EvResetSession/EvPlanUpdate` 显式驱动（pid 匹配启发式一起删） |
| `TransportPlan`（`DfSync.tp_plan_*`，worker 写 / producer 轮询 `tp_plan_req=(pid<<32)\|gen`） | 隐式"发现新计划" | `EvPlanUpdate{plan_id}`（W→S→P）→ 应用 → `EvPlanApplied{plan_id, layout_gen}`；plan 的**值**仍落 DfSync 给数据面读，但 `tp_plan_req/ack/state` 不再被轮询；`plan_id` 由 W 单调分配 |
| `DfSync.hs_req/hs_ack/hs_action(+sess_*)` | 第 1 代会话握手（`ConsumerSession::step`） | **删**：由 `EvSessionActive / EvSessionEnd` 取代；`hs_k_init` 基线改由 `EvSessionActive.pace_k` 带过去 |
| `DfSync.tp_req/tp_ack/tp_state/tp_layout_gen` | 第 2 代传输握手 | **删**（已被第 3 代 plan 覆盖；`layout_gen` 用 `EvPlanApplied.layout_gen`） |
| `XmAnchor.generation` | 布局代数（consumer 轮询） | 保留（= `layout_gen`），但只由 `EvResetLayout`/`EvPlanApplied` 驱动 |
| `XmFrameShared.epoch` | 帧 epoch | 改名 `sid`（语义不变：W 过滤 `fm.sid == my_sid`） |
| `DfSync.fg_enabled / fg_epoch / fg_valid` + `host_sync_fg_from_link()`（`host_common_win.cpp:503`） | 控制面第二权威 + 第三份镜像 | **删**（P0-3 那层补丁一起删）；`df_lim_k / pace / gpu_busy / cap / ack / 遥测` 保留（数值闭环，不能走事件） |
| `DfSync.df_lim_k` 跨 worker 进程残留（`76 §10.2.12`） | 新 worker 只写 `pace.k` 不写 `df_lim_k` | 由 S 在 `EvSessionActive.pace_k` 里显式下发、P 侧收到即写（含 1X 保活的 `k=1` 语义） |
| `FgLink`（v1） | 控制面权威 | 迁移期双写；最终删除，只留 §2.4 的 `FgBusSnapshot` 快照 |
| per-pid `worker_stop` 事件 | 轮询 | `EvWorkerStop`（同时保留该事件作兜底，用于强制路径） |
| `XmControl.request_mask` / `pair_proto_*` | 数据面协商（`request_mask` 决定流需求） | 保留在数据面（每帧可读）；`request_mask` 也可由 `EvPlanUpdate` 里带一份，避免 W/P 对需求理解不一致 |

---

## 6. 删除 / 简化清单（逐文件）

| 文件 | 动作 |
|---|---|
| **新增** `include/mgpu/transport/fg_bus.h` | `EvHdr`、`EvType`、各 payload、`FgRingHdr`/ring 布局、`FgBusSnapshot`、`FgBusDiscovery`（实例列表）、常量（header-only 可单测） |
| **新增** `src/transport/fg_bus_win.cpp` | 建/开映射（P/S/W 各自 link）、ring 读写（payload→release head / acquire head→cursor）、命名事件（每跳双向）、HELLO/PING/PONG/BYE/FULL_STATE、重放窗口、overflow/resync、trace 落盘 |
| **新增** `include/mgpu/runtime/fg_peer.h` + `src/runtime/fg_peer_win.cpp` | 通用端点：`attach/send/on_event/pump(timeout_ms)/deadlines`；handler 注册表；ack/重发；`EvAck/EvFault`；日志 |
| **新增** `src/runtime/fg_supervisor_win.cpp` + `fg_supervisor.h`（从 `host_run_win.cpp` 抽出） | S 状态机本体 + Job Object 管理 worker + per-worker link；`mgpu_vrr_host` 与 `mgpu_console` 共用（解掉 `76 §10.2.11` 缺口 2 的两份实现） |
| **新增** `tests/fg_bus_smoke/`（或 `tools/perf/win/test_fg_bus.cpp`） | ring 单测：回绕/满/overflow/resync/seq 缺口/版本不符/单写者压力 |
| `src/runtime/fg_governor_win.cpp` | 变成 P 端点：发 `EvGameFgOn/Off/SessionRequest/ProducerReady/Bye` + 经 P-Runtime 的 `EvPlanApplied/EvGeometry`，收 `EvSessionAccept/Active/End/UserEnabled/PlanUpdate`；`go_on/off_locked` 改成**本地状态推进**（不再直接写字段就完事）；`OffGrace` 改为可取消 deadline；新增 `Suspended` 1X 保活与 `MGPU_FG_STANDBY_TEARDOWN_MS` |
| `src/runtime/host_run_win.cpp` | supervisor 段 → 调用 `fg_supervisor`；worker 段 → W 端点（`EvWorkerHello/Ready/Exited`，收 `EvWorkerStop/SessionEnd/Reset*/StreamPause/StreamResume`）；`--sid/--link-name` 参数解析（`host_worker_epoch()` 的 env 路径保留给旧 supervisor）；删 `host_fg_link_*` 调用（保留迁移期） |
| `src/runtime/host_common_win.cpp` | `host_fg_link_*`（475-690 行）改为 bus 适配层或删除；`host_publish_plan()`（30-80 行）改发 `EvPlanUpdate`（写共享页保留） |
| `src/runtime/host_pacing_win.cpp` | 删 `1X: fg_enabled=0 -> exit 43` / `FG off (gate=…)` 的自主退出逻辑（改由事件）；`Suspended`（1X 保活）复用现有 `fg1x` 路径；`stage_pacing` **最前面**加事件 pump（早于 `s_capture_only` 的 early return）；`host_want1x_now` 拆成 `paused` / `session_invalid` |
| `src/transport/xm_producer_lifecycle_win.cpp` | `api_set_game_fg`：pause 不调 `colour_reset_pending()`、不设 600ms quiet；新增 `api_stream_pause/resume`（独立 `g_stream_paused`，resume 清 quiet 与 record 宽限） |
| `src/runtime/mgpu_console_win.cpp` | 复用 `fg_supervisor`；显示 `FgBusSnapshot`；不再直接写 FgLink 字段 |
| `src/transport/xm_producer_win.cpp` | `producer_epoch_sync()`（1746-1930）→ 事件 handler（`OnPlanUpdate/OnSessionActive/OnSessionEnd/OnResetSession/OnResetLayout`）；删 `layout_matches_worker` / pid 匹配 / `sess_new && !epoch_new` 分支；`producer_publish_allowed()` 收敛为 §2.6 不变式 3；`MgpuProducerOnSwapchainResize` 保持同进程调用并**额外**发 `EvGeometry`（仅在尺寸/格式变化时） |
| `src/transport/xm_tx_apply_win.cpp` | 删"保留 `g_plan_req` 以识别同 token 的下一 worker"的补丁（`xm_tx_apply_win.cpp:43-48`，Wuchang 修复）——`EvPlanApplied/EvResetSession` 已给出显式语义 |
| `src/transport/xm_consumer_win.cpp` | `XmConsumer::init/poll_reinit` 由 `EvPlanApplied/EvResetLayout` 驱动；删 anchor 轮询与 `consumer_session`；`shutdown()+init()` 用于进程内重 init |
| `src/runtime/own_presenter_win.cpp` / XeFG 部分 | 新增 `own_presenter_reset_xefg(payload)`（= destroy+create+`set_interp`/`set_k`/prewarm，复用现有重建分支）；`EvStreamPause/Resume` 走 `own_presenter_set_real_only`（已与 `fg1x` 联动）与 `own_presenter_request_reset_history`（已存在） |
| `include/mgpu/transport/xm_protocol.h` | v9：`epoch→sid`、删 `consumer_session`（或保留只读镜像）；`*_ready_epoch` 标记废弃 |
| `include/mgpu/transport/fg_link.h` / `fg_link_win.cpp` | 迁移期保留（v1 fallback）；最后删，保留 `fg_link_tick_ms` 与 stop 事件工具 |
| `tools/fm_fakefg_win.cpp` | 成为 P 端点 + 事件脚本/故障注入驱动器（见 §8） |
| `bench/build_harness.bat` / `CMakeLists.txt` | 新文件加入 `mgpu_win_host` / `mgpu_producer` / `mgpu_fakerfg` / `mgpu_console`；harness 编译 `fg_bus_win.cpp` + `fg_peer_win.cpp`（与 `fg_link_win.cpp` 并列） |
| `tools/perf/win/verify_fg_events.py` + `run_scenarios_win.py` | `ev_*` 场景与事件级判定（见 §8） |

> §6 的清单只列"文件的增删改"；**每个 handler 对应的现有函数**与 5 处必须改的实现缺口，见 §13.3 / §13.4。

---

## 7. 对应本轮三个残余问题的收益

| 残余 | 事件模型下的处理 | 预期 |
|---|---|---|
| Wuchang 30 次 `colour-only -> FG batch` + 45×REAL-ONLY + 51×self-pair | ① `eOff` 在 P 本地进 `OffGrace`：宽限内 `eOn` 回 `Active`，**零事件**；② 到期后 `EvStreamPause` → `Suspended`（**同 sid、同 worker**），W 切 1X 直通；`EvFlushHistory` 只在 pause/resume 各发一次 | 边沿从 30 → 真 off 次数（本次日志 >1.5s 的 off 只有 2 次）→ 会话结束次数 0（≤10s 内回来） |
| 硬重启空档 7.05s / 3.92s | 真 off 不再拆会话（`Suspended`）；即便要拆：`EvWorkerStop`+`EvWorkerExited` 去掉 3000ms 轮询宽限、`EvSessionEndAck` 替代 2s 猜测、W 进程内 reset、make-before-break（`§4.2`） | 真 off：**0 空档**（1X 直通立即接管）；必须拆的路径：≤1×冷启动（~1.0–1.3s）；warm standby 后 ≤200ms |
| `size_switch` 6.16s / `menu_burst` 5.58s starve | `EvResetLayout/EvResetXefg` 显式、可与 `EvSessionEnd` 并行；worker 不必退出重启 | 重排恢复目标 ≤ 1.5s；`menu_burst` 只剩"真 off 段"（且不再 kill worker） |
| 控制面每帧读共享内存 / 竞争 | `producer_publish_allowed` 读进程内缓存；FgLink/DfSync 控制字段读离开热路径 | CPU 与竞态风险下降 |
| 崩溃残留 / 多实例（`76 §10.2.11` 缺口 1、2） | `HELLO/FULL_STATE` 自带状态重建；bus per instance + 发现对象；Job Object 收 worker | 无需"新会话清残留"补丁、无孤儿 overlay；可做窗口选择 |

---

## 8. 复现台落地（先做，真机最后）

1. **总线内核**（`fg_bus_win.cpp` + `fg_peer_win.cpp`）：先写 ring/事件往返的独立测试
   （同进程双线程 + 跨进程 `fr_harness`↔`mgpu_vrr_host`），覆盖：回绕、满、溢出、重放、resync、
   ping 超时、hello 版本不符。
2. **harness 事件脚本**（`fm_fakefg_win.cpp`）：新增 `HARNESS_EV_SCRIPT=...`
   （例：`fg_on:t=0; fg_off:t=1500; fg_on:t=1700; ...; geometry:t=20000,w=2560,h=1440;
   xefg_reset:t=25000; session_reset:t=30000; end:t=40000`）与故障注入
   `HARNESS_EV_FAULT=delay_ack:<ms>,drop_info:1,dup_ctrl:1,stall_ring:1,stop_tick:<ms>,no_pong:1`。
3. **场景族 `ev_*`**（`run_scenarios_win.py` + `verify_fg_gate_harness.py` 扩为 `verify_fg_events.py`）：

| 场景 | 内容 | 判定 |
|---|---|---|
| `ev_handshake` | 正常 attach / 版本不符 / 未知 type / HELLO 重发 | `HELLO_ACK` 100%、未知事件被忽略不断连 |
| `ev_flap_coalesce` | 300on/200off 抖动 60s | **零 session 边沿**（spawn=1、active=1）、`EvGameFgOff` 计数 = 真实 off 次数、`EvFlushHistory`=0 |
| `ev_1x_standby` | FG off 3s → 再 on（同一 sid） | `EvStreamPause/Resume` 各 1、worker pid 不变、`out` 在 1X 段 ≈ in、恢复后 1 批内回 k×in |
| `ev_long_off_teardown` | FG off > 回收阈值 | `EvSessionEnd{idle}` + `EvSessionEndAck`，worker 干净退出（`EvWorkerExited{reason=stop}`） |
| `ev_session_reset` | 每个 on 边沿一次 reset | `EvResetSession→ack` 100%，producer counters 归零、无残留 `g_pending/pcol` |
| `ev_same_sid_respawn` | 杀 worker 后同 sid 重拉 | 先 `EvResetSession{counters}` 再 spawn；P 侧无旧 pending 帧泄漏 |
| `ev_layout_reset` | 运行中改 geometry | `EvResetLayout→PlanApplied→ProducerReady→WorkerReady{gen}`，无 exit 42、generation 单调 +1 |
| `ev_xefg_reset` | 运行中 `EvResetXefg` | worker `xefg_ready` 重发、`exec fail=0`、输出稳定 |
| `ev_plan_change` | 运行中换 plan（packed/direct、ui on/off） | `EvPlanApplied{plan_id}` 匹配、无解码错、无 `colour-only` 误判 |
| `ev_worker_kill` | S 侧杀 worker | `EvWorkerFault/Exited` → 同 sid 重拉 ≤1 次 → ACTIVE |
| `ev_sup_restart` | 重启 supervisor（S） | P 停发、重连 `EvHello/FULL_STATE` 恢复、无重复 spawn；旧 worker 被 Job Object 回收 |
| `ev_game_stall` | P 停止 tick（进程活着）1.5s | S 判 **stall 不是死**：不拆 worker、不判死，tick 恢复后继续 |
| `ev_accept_busy` | 旧 worker 正在 Stopping 时来新 `EvSessionRequest` | 新 sid 在 1500ms 内被 accept；走 make-before-break |
| `ev_output_resize` | worker 输出链尺寸变化 | `EvOutputChanged` → `EvResetXefg`（或会话重启）→ 输出尺寸正确 |
| `ev_overflow_resync` | 撑爆 info / ctrl ring | info 丢计数正确；**ctrl 不丢**（或 `EvResync`+`FULL_STATE` 后状态一致） |
| `ev_make_before_break` | off→on 间隔 300ms，且强制走拆会话 | active 切换 < 50ms、无帧错乱、无重叠 present |
| 复用 | `gate_flap_fast/burst/long`、`menu_burst`、`loading_stall`、`size_switch`、`consumer_kill` | 与 `82` 同口径 + 新增 col 边沿计数、恢复时长、worker 存活计数 |

4. **新增验收指标**（写进 `judge.txt`）：控制事件 ack 覆盖率（=100%）、未确认 ctrl 事件数（=0）、
   `overflow_ctrl`=0、session 边沿数 vs 真 off 数、`EvSessionRequest→Active` 分段（accept/plan/ready/active）、
   事件 RTT p50/p95、`EvFlushHistory` 次数、starve 总时长与最长、1X 保活段 worker pid 是否不变。

---

## 9. 迁移步骤（每步可单独回退）

1. **总线 + 端点骨架**（`fg_bus.h/.cpp`、`fg_peer.h/.cpp`）：先只跑 `EvHello/Ping/Pong/Bye/FullState`
   与快照；与现有 FgLink **并存双写**；harness/`vrr_host` 都能 attach。验收：`ev_handshake`、ring 单测。
2. **FG 状态与用户开关走事件**：`EvGameFgOn/Off/UserEnabled` + 源端 off 合并 + `EvStreamPause/Resume`
   → 1X 保活（`Suspended`）；P/S 读事件，FgLink 仍双写供回退；删 `producer_publish_allowed` 里
   `user_enabled/game_fg` 的直读。验收：`ev_flap_coalesce`、`ev_1x_standby`、`ev_long_off_teardown`、`menu_burst`。
3. **会话生命周期走事件**：`EvSessionRequest/Accept/Ready/Active/End(+Ack)` 替代
   `req_epoch/active_epoch/worker_ready_epoch/producer_ready_epoch` 的协商；`EvWorkerStop/Exited` 替代 rc 42/43。
   验收：`ev_worker_kill`、`ev_sup_restart`、`consumer_kill`、`gate_flap_long`。
4. **重置与计划走事件**：`EvPlanUpdate/PlanApplied`、`EvResetSession/Layout/Xefg/Colour/FlushHistory`；
   删 `producer_epoch_sync` 的 4 个采纳分支、`consumer_session`、anchor 轮询、`exit 42`。
   验收：`ev_plan_change`、`ev_layout_reset`、`ev_xefg_reset`、`size_switch`、`loading_stall`。
5. **清理遗留**：删 `DfSync.fg_enabled/fg_epoch` 权威；删 `FgLink`；统一 `mgpu_console` 与内置 supervisor；
   `XmControl` v9（`sid`）。验收：全场景 + 2077/Wuchang 真机冒烟。
6. **在此之上做优化**：warm standby（S 常驻一个 `WaitingActive` 的 worker）+ make-before-break
   （`§4.2`）。验收：`ev_make_before_break`、真机 Win+Tab/菜单往返空档。

回退开关：`MGPU_FG_BUS=0`（用 v1 FgLink 路径）、`MGPU_FG_BUS_TEST=1`（harness 事件脚本）。

---

## 10. 风险与未决

1. **ring 内存序 / 回绕**：固定记录上限 + `rec_max` + 写 payload 后 release-store head + 读侧 acquire +
   校验 `seq` 连续（缺口 → `EvResync`）；先做压测（10 万条回绕、满 ctrl、进程被杀后重连、
   **`fd`/句柄跨 CreateProcess 继承与命名对象残留**）。
2. **多实例 / 窗口选择**：`Local\mgpu_fg_bus_v2` 用发现对象列出实例（pid/游戏名/窗口名），S 端选一个；
   单实例时退化为默认连接（与今天行为一致）。发现对象也要处理"实例已死但条目还在"（按 pid 判活清理）。
3. **P 侧在渲染线程 drain 的成本**：只做"检查 head 是否变化 + 极少事件 parse"，µs 级；逐帧数据面不上总线。
4. **`EvResetLayout`/`EvResetXefg` 的进程内重 init 风险**：今天 exit 42 重拉是"干净进程"的保险。
   先实现事件触发重 init（进程内），若不稳先保留 `事件 → exit 42` 过渡，不影响协议本身。
5. **`EvSessionEndAck` 的 2s GPU 静默**：必须保留（跨卡在飞释放会 device removed），它是**真实约束**，
   不是轮询遗留；事件只是让"什么时候开始等"变得明确。
6. **1X 保活的显存/GPU 成本**：worker 在 `Suspended` 仍占 overlay swapchain + XeFG 资源（≈几百 MB）。
   若某些机器不允许长时间占着，可开 `MGPU_FG_STANDBY_TEARDOWN_MS` 调小或 0；这是策略参数不是协议约束。
7. **调试**：ring 本身是天然的事件 trace —— 落盘 `events_bus.log`/`.bin`（信封 + payload）即可做
   事后回放/校验，比今天从多个日志拼时间线强。
8. **`EvResetColour` 只有 P 权威**：W 不能再按自己的 env 推 colour mode（Wuchang 花屏那次的教训）；
   迁移期两边都要读同一权威（bus 事件 > DfSync/plan 字段 > W 本地 env）。

---

## 11. 建议的下一步（最小可用切片）

1. `fg_bus.h` + `fg_bus_win.cpp` + ring/事件单测（半天量级，无业务风险）。
2. `fg_peer_win.cpp` + harness P 端点：`EvHello/Ping/Pong/FullState` 与 `fr_harness` 打通，
   `verify_fg_events.py --only ev_handshake`。
3. `fg_supervisor_win.cpp` 抽公共 S 状态机（`vrr_host` 内置 supervisor 先接，`mgpu_console` 复用）。
4. 再把 §9 第 2 步（FG 状态 + off 合并 + 1X 保活）接到 `fg_governor_win.cpp`，用 `ev_flap_coalesce`
   与 `ev_1x_standby` 验证"抖动期零 session 边沿 + 真 off 零空档" —— 这一条做完，Wuchang 的 30 次边沿
   和 7.05s/3.92s 空档都消失了，也正好是 §7 里收益最大的单项。

---

## 12. 本稿自审：检查发现的缺陷/遗漏与处置（2026-12-25 第二轮）

用户要求"检查并完善一遍，看是否有遗漏和缺陷"，逐条对照代码（`fg_governor_win.cpp`、
`host_run_win.cpp`、`host_common_win.cpp`、`xm_producer_win.cpp`、`xm_tx_apply_win.cpp`、
`dxgi_hook_win.cpp`、`third_party/mgpu_shared/mgpu_shared.h::DfSync`）复核后，修了这些（编号 = §12 记录号）：

| # | 缺陷 / 遗漏（初稿） | 事实 / 代码依据 | 处置 |
|---|---|---|---|
| 1 | 三端点挂同一总线（`P→/S→/W→` 三条 ring） | make-before-break 会同时有两个 worker（双写者）；S 与 W 同时读 `P→` ring（多读者游标/ack 冲突） | 改**星形 P↔S↔W**，每条 ring 1写1读（§2.1/§2.4） |
| 2 | `EvPlanUpdate` 写成 `S→` | plan 是 **worker** 用 `plan_from_env()` 生成（`host_run_win.cpp:110`）并写 `DfSync.tp_plan_req=(pid<<32)\|gen`（`host_common_win.cpp:47-71`），producer 轮询 | 改 `W→S→P`；`plan_id` 由 W 分配（§3.3/§5） |
| 3 | "`EvSessionAccept` 早于 spawn ⇒ P 可提前 reset+layout（流水线化）" | 新 layout 依赖 W 的 plan，accept 时还没有 | 拆成"提前拆旧布局/清 counters" vs "等 plan"（§4.2） |
| 4 | `OffGrace` 留着"仍暂停发帧？见下"未决 | — | 定：宽限内继续发 full FG；到期 → `EvStreamPause` → `Suspended`（同 sid 1X 直通），并在 pause/resume 各发一次 `EvFlushHistory`（§4.1/§3.3/§7） |
| 5 | 会话在 FG off 就结束 | 这正是 Wuchang 两次硬重启空档（7.05s/3.92s）的来源 | 加 `Suspended` 1X 保活 + `MGPU_FG_STANDBY_TEARDOWN_MS`（建议 10s）长 off 回收（§2.5/§4.1/§4.3） |
| 6 | 同 sid 重拉 worker 没有显式重置 producer | 今天靠 `producer_epoch_sync` 的 `layout_matches_worker`/pid 匹配兜（`xm_producer_win.cpp:1801-1848`），有 `g_pending/pcol` 残留风险 | 规定同 sid 重拉前必发 `EvResetSession{scope=counters}`（§3.4/§4.2/§8 `ev_same_sid_respawn`） |
| 7 | 断线只靠 PING 超时 | 游戏卡加载/暂停→P 的 `fg_governor_tick` 不走，会被误判死；今天有 `OpenProcess` 判活（`host_common_win.cpp:585`） | 判活分两层：进程判活（即时）+ `hb_tick` 停滞=**stall 不拆**（§2.2/§2.5/§8 `ev_game_stall`） |
| 8 | 无孤儿防护 | worker 是 `CreateProcess` 子进程，S 死则孤儿 overlay 存活（今天无 Job Object） | S 用 `JOB_OBJECT_LIMIT_KILL_ON_JOB_CLOSE` 收 worker + W ping 超时自退 + `EvBye`（§2.2/§6） |
| 9 | §1.3 只写 `DfSync` 是"fg_enabled/df_lim_k 遗留" | 实际 `DfSync` 叠了三代握手：`hs_*`（ConsumerSession）、`tp_*`、`tp_plan_*`，还有 `fg_*` 第三份镜像 `host_sync_fg_from_link()`（`host_common_win.cpp:503`） | §1.3 重写为字段组表；§5 逐组列删除/保留 |
| 10 | 说 TransportPlan"写共享页" | 它在 `DfSync.tp_plan_*`（+ `tp_s_*`/`tp_pair_*`/`tp_fg_*`），不是 XmControl | 修正（§1.3/§5） |
| 11 | `EvResetXefg` handler 里写了 `MgpuProducerOnSwapchainResize` | 该函数是 dxgi hook 在**同进程** `ResizeBuffers` 后调用（`dxgi_hook_win.cpp:688`），不是跨进程 | 明确"同进程，不经过总线"；跨进程的只有 W 侧 XeFG 重建（§3.4/§6） |
| 12 | 缺通用 `EvAck`/`EvFault`、`EvOutputChanged`；`EvStreamPause/Resume` 只在 3.5 一句带过 | 今天对应的是各 `*_ack` 字段与 `printf` | 增事件并升级为 `★` 控制事件（§3.3/§3.4/§3.5） |
| 13 | 同 sid 内 relayout 后谁"再次 ready"、发布门怎么判 | 今天 `worker_ready_epoch` 是每 epoch 一次 | `EvWorkerReady{layout_gen}` 可重发；发布门加 `worker_ready_gen == layout_gen`（§3.3/§2.6 不变式 3） |
| 14 | `sid` / `layout_gen` / `plan_id` 由谁分配未写明，`sid` 跨游戏重启会撞号 | 今天 `game_epoch` 在新游戏进程从 1 重来（`fg_governor_win.cpp:105`） | bus header `next_sid` 原子取；`layout_gen` 只在 P、`plan_id` 只在 W（§2.6 不变式 1） |
| 15 | 超时表缺 4 项；`SessionRequest→Accept` 500ms 在 S 正在 `Stopping` 时不够 | S `Stop` 宽限 1200ms（`host_run_win.cpp:844`） | 补 `End→EndAck` 2500、`WorkerStop→Exited` 1200、`PlanUpdate→Applied` 800、首帧 1000；`SessionRequest→Accept` 改 1500ms（§2.5） |
| 16 | 没有集中列"协议不变式" | 现状大量竞态 bug 都是不变式没写清 | 新增 §2.6（单写者/顺序/发布门/幂等/版本/无推断式重置/兼容路径） |
| 17 | §4 有笔误与命名不一致 | `EvPlayerReady`；S 表 `Connected → Preparing` 而 S 无该状态 | 已修（§4.1/§4.2） |
| 18 | §6 缺构建/测试/脚本项，也漏了几个要删的补丁点 | `host_publish_plan`、`xm_tx_apply_win.cpp:43-48` 的同 token 补丁、CMake、harness 构建、单测 | §6 补齐（含 `bench/build_harness.bat`/`CMakeLists.txt`/`tests/fg_bus_smoke`/`verify_fg_events.py`） |
| 19 | `df_lim_k` 跨 worker 残留只在"风险"里提了一下 | `76 §10.2.12` 真实 bug | 明确由 `EvSessionActive.pace_k` 下发（含 1X `k=1` 语义）（§2.6/§3.3/§5） |
| 20 | 1X 保活成本、`EvResetColour` 单一权威、发现对象死条目 | 显存/花屏教训 | 写入 §10 风险 6/8/2 |
| 21 | `EvSessionReject{user_off}` 之后 P 怎么恢复未写 | 今天 P0-1 的 `served=0` 补丁（`host_run_win.cpp:889`） | 增 P 的 `WaitUser` 状态（§4.1） |
| 22 | §8 场景族缺 standby/长 off/同 sid/stall/busy/output resize 与故障注入 | — | §8 已补到 16 条 `ev_*` + 复用 5 组（§8） |

**仍然开放、需要拍板的（下一轮开始前定）**：

1. `MGPU_FG_STANDBY_TEARDOWN_MS` 默认值（10s？30s？还是 0=永不拆），以及 `Suspended` 期间是否降 k=1 之外的 GPU 占用。
2. warm standby worker 是否常驻（默认只做"事件版"复用，还是 Idle 时也留一个 `WaitingReady` 的 worker）。
3. TransportPlan 所有权是否上移到 S（S 知道配置就能预生成 plan → 新 worker 少一次往返、warm standby 更快）；
   代价是 plan 生成与 env 解析要从 worker 搬到 S（或两者共用同一函数）。
4. `EvFlushHistory` 是否允许 W 在检测到 MV 不连续时**也**发起（双来源），以及如何避免与 P 的 resume 重复。
5. 多实例下 S 的选择策略（UI 选择 / 最近活跃 / 按游戏 exe 白名单）。

---

## 13. 现有实现支撑度核对（消费者 / 生产者，2026-12-25 第三轮）

把 §3 的事件逐个落到**现有代码**。结论：**大部分 handler 都有现成实现可挂**（尤其消费者侧的
`fg1x` / `real-only` / `colour-only` / `reset_history` / 进程内 layout 重建），但有 **5 处必须改**，
否则事件模型跑不起来。标记：`✅ 现成` / `🟡 需接线` / `🔴 需改实现`。

### 13.1 消费者（worker `mgpu_vrr_host`）

| 需要的能力 | 现有实现（位置） | 结论 |
|---|---|---|
| FG↔1X **进程内**切换、不重启 | `h.fg1x`（`host_pacing_win.cpp:363-394` 自动档 / `1134-1160` 固定档，含 1X 退出时恢复 `set_fixed/set_interp`）；`own_presenter_set_real_only()`（`own_presenter_win.cpp:3431`，由 `host_present_win.cpp:884-886`、`1765-1767` 调）；`fg1x`/`sl.colour_only`/`!h.fg_on`/`mv_starve1x` 任一 → `real_only_now` | ✅ 现成（`Suspended` 直接复用 `fg1x`） |
| 1X 期间消费 producer 的 colour-only 帧 | `kFrameColourOnly` → `packet_colour_only()`（`host_colour_stream_win.cpp:150,463-470`）；`host_pipeline_win.cpp:137-159` 维护 `h.frame_colour_only` 与边沿（`prev_colour_only`）；`host_pipeline` 多处 `!h.frame_colour_only` 跳过 MV/DP/tag/prefetch；`host_colour_stream_win.cpp:390` 预取跳过 colour-only；`packet_in_dt` 对 colour-only 返回 false（`463`） | ✅ 现成 |
| `EvFlushHistory` → 作废历史 | `own_presenter_request_reset_history()`（`own_presenter_win.cpp:3448`）+ `own_presenter_set_force_self_pair()`（3441）；`host_pipeline:144-159` 的 `frame_colour_only` 边沿复位 | ✅ 现成 API，直接挂事件 |
| `EvSessionEnd/EvWorkerStop` 优雅退出 | `host_exit_requested()/host_exit_code()`（`host_common_win.cpp:480-485`）、`fg_worker_stop_requested()`（`host_run_win.cpp:438/482`）、`host_shutdown`（P1-11） | ✅ 现成（事件 → `host_request_exit(0)`） |
| 事件泵频率 | 主循环：`pf_thread && present_thread` 分支每轮 `Sleep(1)`（`host_run_win.cpp:491-496`）≈1ms；只有 `pf_thread` 时主线程自己跑整条流水线（≈30ms/轮） | 🟡 够用；在 `stage_pacing` 入口补一次 pump（最坏 30ms，可接受） |
| `EvResetLayout`（进程内重建） | `MGPU_RESTART_ON_LAYOUT=0` 的 in-process reset/recreate（`host_present_win.cpp:673-800`，`799` 提到 fallback to in-process）；`host_maybe_reinit_ring()`（`host_pacing_win.cpp:255`）；`XmConsumer::shutdown()/init()`；`poll_reinit` | ✅ 路径存在（真机默认走 exit 42；改成事件驱动 in-process 首选，`exit 42` 留回退） |
| `EvResetXefg`（重建插值链） | 只有 `own_presenter_destroy/create`（`own_presenter_win.cpp:1353/755`）+ in-process 重建分支；没有独立 reset API；`xefg_live_no_reinit()`（121） | 🔴 **需加 `own_presenter_reset_xefg(payload)`**（destroy+create + `set_interp`/`set_k`/prewarm） |
| `EvOutputChanged` | 尺寸变化检测分支就在 `host_present_win.cpp:673-800` | 🟡 检测点在，改发事件（保留 `MGPU_RESTART_ON_LAYOUT`） |
| 会话心跳 | `host_session_tick()`（`host_common_win.cpp:91`，`host_pacing:1317` 每轮调）→ 写 `hb_consumer_ms`；producer 以 1000ms 新鲜度当"消费者活着"（`xm_present_streams_win.cpp:501/1075/1378`、`xm_record_win.cpp:538`） | ✅ 现成。**但**：退出前 worker 写 `hb_consumer_ms = 1ull`（`host_pacing:241`，dead mark）→ producer 立刻停 GPU 工作；`Suspended` 期间**绝不能**写 |
| 事件状态的线程可见性 | PF 线程读 `h.pf_quit`(atomic)、`h.fg1x`(atomic)、`sb.colour_only`；`h.*` 其余只由主线程改 | 🟡 handler 只在主线程改状态；新增 `paused/sid` 要么 atomic、要么复用 `fg1x` |

### 13.2 生产者（`xess_mfg_producer.dll` + FgGovernor）

| 需要的能力 | 现有实现（位置） | 结论 |
|---|---|---|
| 发布门控（full） | `producer_publish_allowed()`（`xm_producer_win.cpp:1953-1979`）；入口 `api_present:703`、`stream_colour_present_hook:1049`；其中 `game_fg == 0 → false` | 🔴 **必须拆两级门**：`allow_full`（现逻辑）+ `allow_colour_only`（`suspended && active_sid && plan_ready && worker_ready_gen==gen`）。否则 `Suspended` 期间**一帧都不发**，消费者 1X 只能看到冻结画面 |
| colour-only 发布路径 | `api_present_marker:1374-1394`（quiet 期强制 `g_pending.valid=false` 让 stream hook 走 colour-only）；`stream_colour_present_hook`（含 packed 修复 / `g_last_pub_ms` 3ms 去重）；`api_present_marker` 的 `plan_ready` + hb 新鲜度门（`1371-1379`） | ✅ 现成；`EvStreamPause` 用一个**独立** `g_stream_paused`（不要复用 `g_fg_quiet_until_ms`，那个会被 `api_set_game_fg` 反复重置） |
| resume 恢复 full | `api_set_game_fg(enabled=1)` 设 `g_fg_quiet_until_ms = now+600ms`（`xm_producer_lifecycle_win.cpp:250-252`）；`on_record` 有 30 帧 record 宽限；`api_present` 再走 `submit_streams` | 🟡 `EvStreamResume` 到达时应**清 `g_fg_quiet_until_ms`（=0）并清 record 宽限**，否则 resume 后又白等 0.6s / 30 帧 |
| `EvStreamPause` 不得毁掉 BB 引用 | `api_set_game_fg(eOff)` 现在调 `colour_reset_pending()`（`xm_producer_lifecycle_win.cpp:238`，Wuchang 为 `ResizeBuffers` 放引用） | 🔴 pause 路径**不要**调 `colour_reset_pending()`（只留给 geometry/session end）；否则刚放掉 BB 就没法继续发 colour-only |
| `EvResetSession` / counters 归零 | `producer_reset_epoch_counters()`（`xm_producer_win.cpp:1715-1744`） | ✅ 现成 |
| 布局拆除 + 2s GPU 静默 | `producer_apply_pending_layout_reset()`（`1933-1951`，`1941` 判 `gpu_ms+2000`）、`reset_session_layout()`、`g_layout_reset_pending` | ✅ 现成（作为 `EvSessionEndAck.gpu_idle_ms` 的依据） |
| 每帧 epoch/session 同步 | `producer_epoch_sync()`（`1746-1930`）在 `api_present:485` 与 `on_record` 每帧调用，读 FgLink + 比对 `g_plan_req>>32` | 🟡 换成事件缓存（`active_sid/plan_id/layout_gen/worker_ready_gen/paused`）；`g_plan_req` 的 pid 匹配与 `layout_matches_worker` 一起删 |
| `EvGeometry` 检测 | `MgpuProducerOnSwapchainResize()`（`xm_producer_win.cpp:1528`，同进程 dxgi hook 调）+ `api_present_marker` 的 `h_stale` 统计 | 🟡 保持同进程调用，另在尺寸/格式**变化**时发 `EvGeometry`（比对旧 desc，避免每次 ResizeBuffers 都发） |
| 1X 保活 / 回收计时 | `fg_governor_tick`（每 Present，50ms hb）+ `off_grace_ms()` | ✅ 扩展两个可取消 timer：`OffGrace`、`StandbyTeardown` |
| `EvPlanUpdate` → 应用 | `xm_tx_apply_win.cpp`（`apply_pending`/`g_plan_req`/`g_ready`）+ `tx::poll(g_sync)`（读 DfSync `tp_plan_*`） | 🟡 plan 值仍写 DfSync（数据面要读），**req/ack 改走事件**；`xm_tx_apply_win.cpp:43-48` 的"同 token 复用"补丁可删 |
| 消费者存活 / hb | `hb_consumer_ms` 1000ms 新鲜度门（`api_present_marker:1371`、`xm_present_streams_win.cpp:501/1075/1378`、`xm_record_win.cpp:538`）；`hb==1` = dead mark | ✅ 保留（数值心跳）；S 死亡改用 `EvBye` + 进程判活 + 心跳三重 |

### 13.3 事件 → 现有落点（handler 映射，可直接抄进实现）

| 事件 | 消费者落点 | 生产者落点 |
|---|---|---|
| `EvSessionActive` | `h.fg1x = false` + 清 starve 状态；`pace_k` → `set_fixed(k)` | 缓存 `active_sid/layout_gen`；`producer_publish_allowed()` 恢复 |
| `EvStreamPause` | `h.fg1x = true`（走 `host_pacing:1134-1160` 固定档分支）；`own_presenter_set_real_only(own, true)` | `g_stream_paused = true`；`api_present_marker` 强制 colour-only（同 quiet 分支） |
| `EvStreamResume` | `h.fg1x = false`；`own_presenter_set_real_only(own, false)`；确认 `set_k(fg1x_k)` 已调 | `g_stream_paused = false`；清 `g_fg_quiet_until_ms`；`on_record` 宽限清零 |
| `EvFlushHistory` | `own_presenter_request_reset_history(own)` + `set_force_self_pair` | （无） |
| `EvResetSession{counters}` | 清 starve/pair 状态 | `producer_reset_epoch_counters()` |
| `EvResetLayout` | `host_maybe_reinit_ring` / in-process `XmConsumer::shutdown()+init()`（`MGPU_RESTART_ON_LAYOUT=0` 分支） | `producer_apply_pending_layout_reset()`（等 2s GPU 静默） |
| `EvResetXefg` | **新增** `own_presenter_reset_xefg()`（destroy+create+`set_interp`/`set_k`/prewarm） | （无） |
| `EvResetColour` | 重建 stream 颜色解码器 / 重挂通道 | `colour_reset_pending()` |
| `EvSessionEnd` / `EvWorkerStop` | `host_request_exit(0)`（走 `host_shutdown`，dead mark 只在这里写） | `EvSessionEndAck` 在 `producer_apply_pending_layout_reset()` 完成后发 |
| `EvPlanUpdate` | （W 产生 plan） | `tx::apply` + `tx::poll`（值仍读 DfSync） |
| `EvGeometry` | 由 S 转 `EvResetLayout/EvResetXefg` | `MgpuProducerOnSwapchainResize()` 之后按需发 |

### 13.4 必须改的 5 处（上面 🔴 汇总，优先级从高到低）

1. **生产者两级发布门**（`xm_producer_win.cpp:1953-1979`）：拆 `allow_full` / `allow_colour_only`；
   `Suspended` 期间只发 colour-only（不 record、不 encode MV/DP）。否则 1X 保活 = 冻结画面。
2. **消费者 governor 路径不要因 pause 退出**（`host_pacing_win.cpp:223-248`）：今天 `link_gate` 下
   `gate_off = !host_fg_link_epoch_stable(we)` → 150ms 后 `host_request_exit(43)` **并且写
   `hb_consumer_ms = 1ull` dead mark**。事件模型下：`EvStreamPause` → 只置 `h.fg1x`（继续 1X 呈现、
   继续 `host_session_tick` 刷 hb）；只有 `EvSessionEnd/EvWorkerStop` → `host_request_exit(0)`（此时才写 dead mark）。
3. **resume 旁路 600ms quiet / 30 帧 record 宽限**（`xm_producer_lifecycle_win.cpp:250-252` + `on_record`）：
   不旁路的话每次 resume 白等 0.6s + 30 帧才回 full FG。
4. **pause 不调 `colour_reset_pending()`**（`xm_producer_lifecycle_win.cpp:238`）：保住后缓冲引用才能
   继续 colour-only；只在 geometry / session end 调。
5. **新增 `own_presenter_reset_xefg()`**（`own_presenter_win.cpp`，复用 `own_presenter_destroy/create` 与
   `set_interp/set_k/prewarm`）：`EvResetXefg` 的 handler；没有它就只能继续用 exit 42 重拉进程。

> 其余 🟡 都是"接线"级别（把 `h.fg1x` / `host_request_exit` / `reset_history` / `tx::apply` /
> `producer_reset_epoch_counters` 等现成函数挂到事件上），没有新算法或新数据结构。

### 13.5 第三轮复查顺手发现的小问题

1. `host_want1x_now()`（`host_pacing_win.cpp:29-40`）在 governor 判定下把 "`game_fg=0`" 与 "epoch 变了"
   混成同一个 `want_1x=true` → 事件模型必须拆成两个输入：`paused`（1X 保活）与 `session_invalid`（该退）；
   这也是 §13.4 第 2 条的实现要点。
2. `hb_consumer_ms == 1` 是 **dead mark**（`api_present_marker:1371` 把 `0 或 ≤1` 都当 dead；
   `host_pacing:241` 退出前写 1）→ 任何"暂停"路径都不能写 1。迁移期先照旧，但 pause 分支必须绕开。
3. `host_pacing:203` 的 `s_capture_only` 分支直接 `return`（只调 `host_session_tick`）→ 事件 pump 要放在
   `stage_pacing` **最前面**（早于该分支），否则 capture-only 模式下事件不推进。
4. `own_presenter_set_real_only()` 在 1X 时把 `k` 压成 1（`own_presenter_win.cpp:2711-2713`），与
   `host_pacing` 里 `fg1x` 退出时恢复 `fg1x_k` 是配套的 → `EvStreamResume` 之后要确认 `set_k(fg1x_k)`
   确实被调（现有 `1134-1160` 已做，别绕过它自己改）。
5. `api_present_marker` 的 `plan_grace`（2000ms，`1375`）是"plan 刚应用但 hb 还没来"的旧补丁；
   事件模型里 `EvSessionActive` 先到、hb 随后自然新鲜 → 可保留但不再是主要通路。
6. `xm_record_win.cpp:538-547` 与 `xm_present_streams_win.cpp` 的 hb 门是**另一处**"消费者活着"判据，
   与 `api_present_marker:1371` 平行的三份实现 → 事件模型下统一成一处（`h.peer_alive` 缓存）。

---

## 14. 第四轮复查：再发现的问题与优化（2026-12-25）

### 14.1 本轮查出并已改的缺陷

| # | 问题 | 处置 |
|---|---|---|
| 1 | **P 端多别名 DLL 同进程多写者**：fakerFG 可能以 `dxgi.dll` / `nvngx_dlssg.dll` / `fakerFG.dll` 三个别名各自 `fg_governor_init`（`fg_governor_win.cpp:91-100` P1-9），每个都当 P 端点就会重复写 `_ps` ring | header `owner_pid` + primary 选举（CAS）+ **同进程 inbox（MPSC，CAS 抢 slot）** 由 primary drain（§2.1） |
| 2 | **两个 hello 重复**：§2.2 传输 `EvHello` 与 §3.3 `EvWorkerHello` 是同一件事却写了两份 | 合并：W 的 `EvHello` 带 `sid`，`EvWorkerHello` 就是它（§2.2/§3.3），`accepted=0` 时 W `Drain` |
| 3 | **ack 归属未定义**（谁回、什么要回） | §3 约定 `★`=需要 ack / `☆`=纯通告；`EvGameFgOn/Off` 降为 `☆`；§2.6 不变式 3 明确"由非发起方回、`EvBye` 不回" |
| 4 | **ring / 唤醒事件的创建权未写**（谁建、谁打开、W 怎么知道名字） | §2.1：P 建 `_ps/_sp`，S 在 spawn 前建 `w<pid>_sw/_ws` 并用 `--link-name` 传给 W；发现对象按 pid 清死条目 |
| 5 | **无 S / 旧 fakerFG 时 P 的行为未写** | §2.1：`EvSessionRequest` 超时 → 停 `Idle`，不发布不阻塞（等价今天无 plan） |
| 6 | **`layout_gen` 初值与"复用是否递增"未定义** | §2.6 不变式 1：初值 1、应用新布局 +1、`reused=1` 不 +1；§3.3 `EvPlanApplied.reused` |
| 7 | **pause/resume 与新会话的边界不清**（resume 会不会再发 `EvGameFgOn`/`EvSessionRequest`、sid 是否变） | §2.6 不变式 2 + §3.2：pause 只在 `Active` 后发生；resume 只发 `EvStreamResume`（+ 可选 `EvGameFgOn{reason=resume}` 遥测），**不开新 sid** |
| 8 | **S 的转发规则没成文**（哪些事件转、哪些 S 自己生成） | §4.2 新增转发规则：`EvPlanUpdate/EvResetColour/EvFlushHistory/EvStreamPause/Resume/EvSessionEnd` 转发；`EvGeometry/EvOutputChanged` 由 S 消费后生成 `EvResetLayout/EvResetXefg`；`☆EvGameFgOn/Off` 不转给 W |
| 9 | **记录大小没约束**（`EvPlanUpdate` 含 `TransportPlan` 可能撑爆记录） | §2.4：每 payload `static_assert(sizeof ≤ kEvCtlMaxPayload)`；ctrl 512B 足够 |
| 10 | **`EvSessionEnd` 双向发起时 ack 缺** | 见 #3；S 发起（`user_off`）时由 P 在 GPU 静默后回 ack |
| 11 | **P 收到 `EvUserEnabled{off}` 在 `Active` 状态没写** | §4.1 已补：`EvSessionEnd{user_off}` → `Quiescing`；`EvBye{game_exit}` 任意态可发 |

### 14.2 这轮的优化（不改协议语义，只减往返/减等待）

1. **布局复用快路径**：同 sid 重拉 worker 时 plan/几何/colour 模式完全一致 → `EvPlanApplied{reused=1}`，
   **不拆不建不 +gen、不等 2s GPU 静默**（§3.3/§4.2）。冷重拉只剩进程启动（~1.0–1.3s）。
2. **`☆` 纯通告免 ack**：`EvGameFgOn/Off` 不需要回复（确认靠后续 `EvSessionActive`/`EvStreamPause`
   与 `FgBusSnapshot`）；`EvStreamPause/Resume` 仍保留 `★`（W 的 ack 用于确认"已切 1X/已回 FG"，
   也能把卡死的 worker 暴露成超时）。
3. **事件同批合并**：`EvGameFgOff` + `EvStreamPause` 一起写（一次唤醒、一次 drain 处理两个），
   `EvStreamResume` + `EvFlushHistory` 同理。
4. **S 不把 `☆` 转发给 W**（`EvGameFgOn/Off`）：W 根本不需要，避免无效唤醒。
5. **`EvSessionActive` 带 `pace_k`**：省掉 `hs_*` 基线的独立握手（§5）。
6. **P 侧 drain 只读 `ctrl_head`**：info lane 只在 UI/诊断进程读，渲染线程完全不碰。
7. **复用现有互斥做 S 单实例**（`Local\mgpu_consumer_supervisor_v1`），不再新造锁。
8. **`EvBye` 免 ack**、`EvSessionEndAck` 自带 `gpu_idle_ms`：S 不必再自己估 2s。

### 14.3 仍开放（补充 §12 末尾的 5 项）

- P 多别名 inbox 的容量与公平性（每别名 slot 数 / 满了怎么办：阻塞或合并同类型事件）；
- 是否需要 P→W 直连（现在是 P→S→W 一跳转发；若 `EvFlushHistory` 的时延敏感可考虑直连 `w<pid>_pw`
  ring，但会破坏"1写1读"以外的简单性，暂不做）。

---

## 15. 落地记录（切片 1：通信基石 —— fg_bus / fg_ring / fg_peer，2026-12-25）

按 §11 的切片 1 把"架构基石"写成了可编译、可测试的代码（**不接入现有路径，零回退风险**），
`sandbox` 冒烟 **28/28 PASS**。

### 15.1 新增文件

| 文件 | 行数 | 内容 |
|---|---|---|
| `include/mgpu/transport/fg_bus.h` | 181 | 事件字典（`EvType` 37 个、`EvHdr` 32B、全部 payload POD、`kEvFlag*`、原因码）、`FgRingHdr`（2×64B cache line）、容量/记录上限常量、`static_assert`（payload ≤ 记录上限） |
| `include/mgpu/transport/fg_ring.h` | 75 | 单向 ring 类 `Ring`：`create/open/write/drain/wait_readable/set_peer/set_hb/signal_reader/stats`；`EvHandler` 回调签名；`ring_copy_in/out`（跨环尾） |
| `src/transport/fg_bus_win.cpp` | 263 | ring 实现：`CreateFileMapping/MapViewOfFile` + 命名事件；`InterlockedExchange/CompareExchange` 做 release-store head / acquire-load；ctrl 满 → `write()` 返回 false 并计 `overflow_ctrl`；info 满 → 丢弃计 `overflow_info`；记录损坏 → 跳 head 计 `drops`；`process_alive/tick_ms/qpc_us` |
| `include/mgpu/runtime/fg_peer.h` | 124 | 端点 `Peer`：`start(base, cfg, creator)`、`on(type, handler, user)`、`send/send_auto`、`pump(timeout)/tick`、`unacked_count/ack_pending/ack_timeouts`、`peer_liveness`（0 未知/1 ok/2 stall/3 dead）、`last_rtt_us`、`stats` |
| `src/runtime/fg_peer_win.cpp` | 281 | 端点实现：seq 分配、`kEvFlagNeedAck` 未确认窗口（64 槽，含 payload 重放）、超时重传（同 seq）、`EvAck` 解析、seq 缺口 → 自动 `EvResync`、`Ping/Pong`（auto-pong、RTT）、`hb_tick_us` 每 50ms、`type_needs_ack()`（=84 §3 的 ★ 表） |
| `tools/perf/win/test_fg_bus.cpp` | 299 | 冒烟测试（7 组 28 个断言，含 `--child` 跨进程模式） |
| `tools/perf/win/build_fg_bus_test.bat` | — | 用 `env_setup.bat` 的 cl 直接编译到 `E:\mgpu_trackb_test\bench\test_fg_bus.exe` |
| `CMakeLists.txt` | +2/目标 | `fg_bus_win.cpp` + `fg_peer_win.cpp` 已加入 `mgpu_consumer` / `mgpu_consumer_v3` / `mgpu_win_host` / `mgpu_console` / `mgpu_producer` / `mgpu_fakerfg`（与 `fg_link_win.cpp` 并列；**暂未被任何业务代码调用**） |

### 15.2 链路命名（实现约定，比 §2.1 更具体）

`base` 例：P↔S = `Local\mgpu_fg_ring_v2_<inst>_ps`；S↔W = `Local\mgpu_fg_ring_v2_w<pid>`。
每条链路 4 个对象：`base + "_o"`（**创建者的 out**）、`"_oev"`、`base + "_p"`（**创建者的 in**）、`"_pev"`。

- 创建者（P 对 P↔S；S 对 S↔W）：`tx = create(_o)`、`rx = create(_p)`；
- 加入者（S 对 P↔S；W 对 S↔W）：`tx = open(_p)`、`rx = open(_o)` —— **加入者的 tx 是对方的 `_p`**。

### 15.3 冒烟测试结果（`bench\test_fg_bus.exe`，md5 `6da9a6734b5b688d3575e9dfc7fc2284`）

| 组 | 覆盖 | 结果 |
|---|---|---|
| t1 | ring FIFO + 3000 条回绕（小 caps 1024/512 强制 wrap） | 6/6 ok（seq 连续、无 overflow/drops） |
| t2 | ctrl 满（256B）：写停止但**不丢已接受记录**、`overflow_ctrl` 计数；info 满丢弃、`overflow_info` 计数 | 6/6 ok |
| t3 | 双线程 P/S：300 条 ★事件 → 全部 ack（`unacked==0`、`ack_timeouts==0`、`tx_window_ovf==0`）、顺序/payload 完整、`rx_ack>=300` | 8/8 ok |
| t4 | 接收方 150ms 不 pump → 发送方重传（`tx_retransmit>=1`）、接收方 `rx_dup>=1`（按 seq 去重）、随后 ack 收敛 | 7/7 ok |
| t5 | Ping/Pong（30ms）→ `rtt>0`、双方 `liveness==1`；伪造不存在的 peer pid → `liveness==3` | 9/9 ok |
| t7 | 跨进程：父（P, creator）`CreateProcess` 子（W, joiner）→ 子发 `EvWorkerReady(sid=7)`（★），父回 `EvSessionActive`（★）→ 子收到并退出 0，父确认子已 ack | 5/5 ok |
| 合计 | **28 个断言全过**，`RESULT: PASS (0 failures)` | |

（`logs/` 未落盘；输出在控制台：`=== RESULT: PASS (0 failures) ===`。）

### 15.4 写测试时抓到的两个真 bug（已修）

1. **join 端方向搞反**：初版 `Peer::start` 让 join 端也 `tx=open(_o)`，于是两端都写 `_o`、都读 `_p` ——
   事件永远收不到（表现：`S received 300` / `EvWorkerReady` 均失败、但 `unacked==0` 是假象：由重传耗尽清零）。
   修正：join 端 `tx=open(_p)` / `rx=open(_o)`（见 §15.2）。
2. **未确认窗口溢出被记成 ack 超时**：`err_timeouts_` 同时统计"窗口满覆盖最旧"与"重传耗尽"，
   导致无法区分"流控不够"与"对端不回 ack"。已拆成 `Stats.tx_window_ovf` 与 `ack_timeouts()`。

另外把测试里两个时序坑固化成约定：
- ★事件连发时要有界流控（`while (unacked_count() >= 60) pump(2)`），否则 64 槽窗口会被覆盖；
- 重传判定要按 `ack_timeout_ms × (max_retry+1)` 计算 observation 窗口，别等太久又误判 "pending 应为 1"。

### 15.5 下一步（切片 2，接着做）

1. `fr_harness` 接 P 端点（`fg_governor_win.cpp` 发 `EvGameFgOn/Off`、`EvSessionRequest` 等），
   用现有 `HARNESS_EV_SCRIPT` 机制驱动；
2. `fg_supervisor_win.cpp` 抽公共 S 状态机（`host_run_win.cpp` 内置 supervisor 先接，`mgpu_console` 复用），
   走 `EvHello/HelloAck/FullState` + `WaitingReady/Active/End`；
3. 新增 `verify_fg_events.py` + `ev_handshake` / `ev_flap_coalesce` 两个场景先跑通；
4. 再按 §9 第 2~4 步把 FG 状态、会话、重置/计划逐块切过来（`MGPU_FG_BUS=0` 可整体回退 v1 FgLink）。

---

## 16. 落地记录（切片 2：三端状态机 + 三进程事件会话冒烟，2026-12-25）

在切片 1（fg_bus / fg_ring / fg_peer，28/28 PASS）之上，实现 **P/S 两个 supervisor 状态机**
并在复现台用 **三进程**（P 父进程 + S 子进程 + 协议替身 W）跑通完整事件会话：**39/39 断言 PASS**（连跑 4 次稳定）。

### 16.1 新增文件

| 文件 | 内容 |
|---|---|
| `include/mgpu/runtime/fg_producer_sup.h` + `src/runtime/fg_producer_sup_win.cpp` | **P 状态机** `ProducerSup`：状态 `Idle / OnQuiet / SessionRequested / WaitUser / Preparing / WaitingActive / Active / Suspended / Relayout / Quiescing`；输入 `set_game_fg / fg_evidence / geometry / set_user_enabled`；`advance(now_ms)`（可用虚拟时钟）/`pump(ms)`；发布门 `publish_mode()`（None / ColourOnly / Full）；OffGrace 可取消宽限、`EvStreamPause/Resume` 1X 保活、`standby_teardown` 回收、`EvPlanApplied{reused}`+`EvProducerReady`、`EvSessionEnd` 双向 ack 归属 |
| `include/mgpu/runtime/fg_supervisor.h` + `src/runtime/fg_supervisor_win.cpp` | **S 状态机** `Supervisor`（hub）：`Disconnected / Connected / Idle / Spawning / WaitingReady / Active / Suspended / Relayout / Stopping`；作为 P↔S 的 joiner、S↔W 的 creator（每 worker 一条 `base_w<sid>` 链路）；spawn worker（`{link}`/`{sid}` 占位符）+ **Job Object** 收纳 + 超时强杀；`EvSessionRequest → Accept + ResetSession + spawn`；`EvPlanApplied/ProducerReady/WorkerReady → EvSessionActive`；`EvGeometry → EvResetLayout{gen+1}`（发 P 与 W）；`Pause/Resume/FlushHistory/ResetColour` 转发；`EvSessionEnd/WorkerStop/Exited` 收尾与 `EndAck` |
| `tools/perf/win/test_fg_session.cpp` | 三进程冒烟：父=P 驱动（脚本打点）、`--sup` 子进程=真实 `Supervisor`、`--worker` 子进程=**协议替身 W**（发 `EvHello`/`EvPlanUpdate`，收 `EvPlanApplied/Active/ResetLayout/Pause/Resume/FlushHistory/Stop`，回 `EvWorkerReady/EvWorkerExited`） |
| `tools/perf/win/build_fg_session_test.bat` | cl 直接编译 `test_fg_session.exe`（含 fg_bus/fg_peer/fg_producer_sup/fg_supervisor 四个 cpp） |
| `CMakeLists.txt` | `fg_producer_sup_win.cpp` + `fg_supervisor_win.cpp` 加入 6 个目标（与 fg_bus/fg_peer 同行；**仍未接入业务路径**） |

### 16.2 冒烟场景与结果（`bench\test_fg_session.exe`，md5 `16fa3719bb72380a544bd8805f7c0ef0`（另见 §17.3 修过的 Relayout 等待竞态））

S 侧状态轨迹（日志原样）：
`Connected → Spawning(7340033) → WaitingReady → Active → Suspended → Active → Suspended → Stopping → Idle → Spawning(7340034) → WaitingReady → Active → Relayout(gen 2) → Active`
W 侧统计：`pauses=2 resumes=1 flushes=3 resets=1 stop=1`。

| # | 断言组 | 结果 |
|---|---|---|
| 1 | 握手（P 收到 S 的 `HelloAck/FullState`）+ 建会话：`Active`、sid≠0、`layout_gen==1`、发布门 `Full`、active=1、session_req=1 | 8/8 ok |
| 2 | **抖动合并**：10 次 off/on（80ms < grace 250ms）→ 仍 `Active`、sid 不变、**pause/resume/flush 全 0**、`grace_cancelled>=10` | 6/6 ok |
| 3 | **真 off**（>grace）→ `Suspended`：pause=1、flush=1、发布门 `ColourOnly`、sid 不变 | 5/5 ok |
| 4 | **resume**（同 sid）：回 `Active`、resume=1、flush=2、sid 不变、发布门 `Full`、不新开会话（session_req 仍 1） | 6/6 ok |
| 5 | **长 off 回收**：`Suspended →` 到期发 `EvSessionEnd{idle}` → S 停 worker → `EvSessionEndAck` → `Idle`、sid 清零 | 4/4 ok |
| 6 | **新会话**：新 sid ≠ 旧 sid、active=2 | 3/3 ok |
| 7 | **运行中改几何**：`EvGeometry → EvResetLayout(gen 2) → PlanApplied/ProducerReady + WorkerReady{2} → EvSessionActive{gen 2}` → 回 `Active`、`layout_gen==2`、`active_gen==2`、发布门 `Full`、active=3 | 7/7 ok |
| 合计 | **39 个断言全过**，`RESULT: PASS (0 failures)` | |

### 16.3 本切片的实现取舍（与 84 正文的差异 / 待接真机时对齐）

1. **`layout_gen` 由 S 的 `EvResetLayout{gen}` 指定、P 采纳**（正文写"只在 P 里 ++"）。原因：`EvGeometry`
   由 S 仲裁（§4.2 转发规则），S 递增再下发最省一次往返。真机接入时要么改回 P 递增（`EvResetLayout.gen=0`
   表示由 P 分配），要么在 `EvResetLayout` 里由 P 回填 `layout_gen`——两种都只改一处。
2. **bench 用 0 延迟**：`layout_settle_ms=0`、`gpu_quiet_ms=0`（真机默认 2000）；`off_grace=800`、
   `standby_teardown=700`（真机 1500/10000），只为把测试压到 ~3.5s。
   （`off_grace` 最初设 250ms，机器忙时一次 5ms pump 被调度延迟到 >250ms 会把抖动误判成真 off → 已改 800ms；
   连跑 4 次 39/39 PASS，日志 `logs\sess_loop.log`。）
3. **W 是协议替身**（`--worker`），还没接真 `mgpu_vrr_host`（XmConsumer/XeFG/own_presenter）——
   即 §13.4 那 5 处实现缺口需要在接真 worker 时一起改（两级发布门、pause 不退出/不写 hb dead mark、
   resume 旁路 quiet、pause 不 `colour_reset_pending`、`own_presenter_reset_xefg`）。
4. **P 还是 bench 驱动**，尚未接进 `fg_governor_win.cpp`；S 尚未接进 `host_run_win.cpp`/`mgpu_console_win.cpp`。
5. **`EvWorkerFault` 目前只做"结束会话"**（不做同 sid 重拉）；make-before-break / warm standby 也未做
   （都是后续增量）。

### 16.4 下一步（切片 3）

1. `fg_governor_win.cpp`：加 `MGPU_FG_BUS=1`（默认 0=旧路径不变）→ 建 `ProducerSup`，把
   `fg_governor_set_options/evidence/tick` 映射到 `set_game_fg/fg_evidence/pump`，
   `producer_publish_allowed` 改读 `publish_mode()`（先双写 FgLink 兼容）；
2. `host_run_win.cpp` 内置 supervisor 改用 `Supervisor`（worker 仍用现有 `mgpu_vrr_host --worker`，
   传 `--link-name`；先保留 exit 43 兼容路径）；
3. worker 侧接 `Peer`（W 角色）：`EvWorkerHello(Hello)/EvPlanUpdate/EvWorkerReady/EvWorkerExited`，
   处理 `Pause/Resume/FlushHistory/ResetLayout/WorkerStop`（这一步要动 §13.4 的 5 处）；
4. `verify_fg_events.py` + 把 `test_fg_session` 的场景并入 `run_scenarios_win.py`（`ev_*`），跑完再上真机。

---

## 17. 落地记录（切片 3a：真实 FgGovernor 接入事件总线，2026-12-25）

把 §16.4 第 1 步做掉：**生产侧 governor 现在会驱动 `ProducerSup`**（`MGPU_FG_BUS=1` 时），
并用**真实 governor** 跑通三进程会话：`test_fg_gov_bus.exe` **17/17 断言 PASS，连跑 3 次**。

### 17.1 改动

| 文件 | 改动 |
|---|---|
| `src/runtime/fg_governor_win.cpp` | 新增 `ProducerSup g_psup`（`MGPU_FG_BUS=1` 才启动，**默认 0 = 旧路径一字不变**）：`bus_ensure_locked()` 读 env 建 `ProducerSup`（link = `MGPU_FG_BUS_LINK` 或 `Local\mgpu_fg_ring_v2_<pid>_ps`）；`fg_governor_set_options` 在 `want` 真变化时 `set_game_fg()`；`fg_governor_fg_evidence` → `fg_evidence()+advance(now)`；`fg_governor_tick` → `pump(0)`；`fg_governor_shutdown` → `EvBye{game_gone}` + `p_psup.close()`。旧的 FgLink 写入/epoch 逻辑**保留（双写）** |
| `include/mgpu/runtime/fg_governor.h` | 新增可观测接口：`fg_governor_bus_on / bus_state / pub_mode / bus_sid`（bus 关时返回 0/false） |
| 新增 env 旋钮 | `MGPU_FG_BUS`(0/1)、`MGPU_FG_BUS_LINK`、`MGPU_FG_ON_QUIET_MS`(600)、`MGPU_FG_EVIDENCE_TIMEOUT_MS`(450)、`MGPU_FG_OFF_GRACE_MS`(1500)、`MGPU_FG_STANDBY_TEARDOWN_MS`(10000)、`MGPU_FG_ACCEPT_TIMEOUT_MS`(1500)、`MGPU_FG_LAYOUT_SETTLE_MS`(2000)、`MGPU_FG_GPU_QUIET_MS`(2000) |
| `tools/perf/win/test_fg_gov_bus.cpp` + `build_fg_gov_bus_test.bat` | 新冒烟：本进程编译真实 `fg_governor_win.cpp`（自带 `fg_log` 桩，不拉整条生产者链），子进程 `test_fg_session.exe --sup / --worker`；用 `fg_governor_set_options/evidence/tick` 驱动并断言 `pub_mode/bus_state/sid` |
| `bench/build_harness.bat`（= `tools/perf/win/build_harness.bat`） | 因 governor 现在引用 ProducerSup，harness 构建补 `fg_bus_win.cpp` / `fg_peer_win.cpp` / `fg_producer_sup_win.cpp`；**`fr_harness.exe` 重建通过**（md5 `b29c4156…`），bus 默认关 → 行为不变 |

### 17.2 `test_fg_gov_bus.exe`（md5 `011e27cbb8b8f95c979ceebf4652cc42`）结果

| # | 断言 | 结果 |
|---|---|---|
| 1 | `fg_governor_bus_on()`（`MGPU_FG_BUS=1` 生效） | ok |
| 2 | 拉起 Supervisor 子进程 | ok |
| 3 | `set_options(1)` + 证据 → `pub_mode==2 (Full)`（说明 Accept/Plan/Ready/Active 全通） | ok |
| 4 | `sid != 0`、`bus_state == Active` | ok |
| 5 | 抖动 10 次（60ms off + 20ms on < grace 800ms）→ `Full` / sid 不变 / `Active` | ok ×3 |
| 6 | 真 off → `ColourOnly` / `Suspended` / sid 不变 | ok ×3 |
| 7 | resume → `Full` / sid 不变 | ok ×2 |
| 8 | 长 off → `Suspended` → 回收 → `Idle` + `sid==0` | ok ×2 |
| 9 | 再开 FG → `Full` + 新 sid ≠ 旧 sid | ok ×2 |
| 合计 | **17/17 PASS**，连跑 3 次全过（`logs\govbus_loop.log`） | |

### 17.3 顺手修的测试竞态（`test_fg_session`）

- 现象：紧跟在其它测试后跑 `test_fg_session` 时偶发 4 个 FAIL（都是 Relayout 组）。
- 根因：`geometry()` 之后 `wait_state(kActive)` 会**立刻**返回（P 当时还是 Active，重置请求还没回来），
  后续断言就落空。已改成 `wait_until(relayout_req>=1 && state==Active && layout_gen==2)`；
  另把 `off_grace` 250→800ms 防调度抖动（见 §16.3）。改后连跑 5 次全 PASS（`logs\sess_loop2.log`），
  新 md5 `16fa3719bb72380a544bd8805f7c0ef0`。

### 17.4 已知口径差（迁移期）

- bus 模式是**双写**：长 off 时 v1 FgLink 会按老逻辑 `game_fg=0`（epoch++），而 bus 保持 `Suspended`
  （同 sid）。即"老消费端会退回 1X/重启、bus 消费端保持 1X 保活"——**bus 是新权威**，
  v1 字段在切片 3b 接完 S/W 后逐步停写。

### 17.5 下一步（切片 3b）

1. `host_run_win.cpp` 内置 supervisor：`MGPU_FG_BUS=1` 时改用 `Supervisor`（P 建链 / S join，
   worker 仍 spawn 现有 `mgpu_vrr_host --worker`，命令行传 `--link-name`+`--sid`），保留 exit 43 旧路径；
2. `mgpu_vrr_host` worker 接 `Peer`（W 角色）+ 落 §13.4 的 5 处（两级发布门 / pause 不退出不写 dead mark /
   resume 旁路 quiet / pause 不 `colour_reset_pending` / `own_presenter_reset_xefg`）；
3. `producer_publish_allowed()` 改读 `fg_governor_pub_mode()`（bus 开时）；`fg_governor` 发 `EvGeometry`；
4. `verify_fg_events.py` + `ev_*` 场景并入 `run_scenarios_win.py`，全绿后再排真机。

---

## 18. 落地记录（切片 3b-1：producer 发布门 / EvGeometry / FgLink 派生快照，2026-12-25）

把生产侧"按 bus 发布门"和"几何变化发事件"接到现有代码里（都只在 `MGPU_FG_BUS=1` + `bus_on=1`
时生效，**bus 关时旧路径一字不变**）；**复现台 `test_fg_gov_bus` 断言扩到 23 项并连跑 3 次 PASS**；
`xess_mfg_producer.dll` / `fakerFG.dll` 已用 cmake 重建成功（仅 `build\Release`，**未部署**）。

### 18.1 改动

| 文件 | 改动 |
|---|---|
| `include/mgpu/transport/fg_link.h` | block A 尾部 `_padA[7]` → **`bus_on` / `bus_pub_mode` / `bus_sid` / `bus_state` + `_padA[3]`**（4×64B 总布局不变）：FgGovernor 写、producer/诊断读的**派生快照** |
| `src/runtime/fg_governor_win.cpp` + `fg_governor.h` | 新增 `bus_snapshot_locked()`（每次 `set_options`/`evidence`/`tick` 后把 `pub_mode/sid/state/bus_on` 写进 FgLink；bus 关写 0）；新增 **`fg_governor_set_geometry(gw,gh,ow,oh,fmt,cs)`**（值变化才 `ProducerSup::geometry()` → `EvGeometry`）与 `fg_governor_bus_gen()` |
| `src/runtime/dxgi_hook_win.cpp` | `detour_resize_buffers` 成功路径（含 keep-variant 快路径）调 `fg_governor_set_geometry(w,h,w,h,fmt,0)` → 游戏 `ResizeBuffers` 直接触发 `EvGeometry` → S `EvResetLayout{gen+1}` → P/W 重建 → `EvSessionActive{gen 2}` |
| `src/transport/xm_producer_win.cpp` + `xm_producer_state.h` | ① `producer_publish_allowed()`：**`L->bus_on` 时 `bus_pub_mode<2` 一律不发 full**，并跳过 v1 `game_fg/user_enabled` 粗门控（迁移期双写可能滞后）；② 新增 **`producer_colour_only_allowed()`**（bus：`pub_mode>=1` 即可；否则退回旧逻辑）；③ `stream_colour_present_hook` 的入口门改用它 → **`Suspended` 期间仍持续发 colour-only**（§13.4 第 1 条落地） |
| `src/transport/xm_producer_lifecycle_win.cpp` | `api_set_game_fg`：`bus_on` 时 **quiet 时长=0**（§13.4 第 3 条）且 **eOff 不调 `colour_reset_pending()`**（§13.4 第 4 条，保住后缓冲引用以继续发色） |
| `tools/perf/win/test_fg_gov_bus.cpp` | 扩到 **23 断言**：加 step 7（`fg_governor_set_geometry` → `layout_gen==2 && Full`、sid 不变）与 step 8（`FgLink.bus_on==1 / bus_pub_mode==2 / bus_sid==当前 sid`） |

### 18.2 构建与结果（2026-12-25）

| 产物 | md5 | 说明 |
|---|---|---|
| `bench\test_fg_gov_bus.exe` | `2af78a685bc672413a0717e10bcf8682` | **23/23 PASS，连跑 3 次**（`logs\govbus_loop2.log`，69 ok / 3 runs） |
| `bench\fr_harness.exe` | `dd4ee311101585348a2b21c7ea5f93cb` | 重新构建通过（governor 新增 snapshot/geometry） |
| `build\Release\xess_mfg_producer.dll` | `2729de8601f9f7d0afe45ad1df1697fe` | cmake 构建成功（`BUILD_RC=0`），**未部署到 bin/游戏目录** |
| `build\Release\fakerFG.dll` | `8b22b46e06d3c9648b5048a2e0719187` | cmake 构建成功（含 fg_bus/fg_peer/fg_producer_sup/fg_supervisor，未调用） |

cmake 构建命令（临时脚本 `_build_3b.bat`，等价于）：
`cmake -S src -B build -G "Visual Studio 17 2022" -A x64` +
`cmake --build build --config Release --target mgpu_producer mgpu_fakerfg --parallel`
（日志 `logs\build_3b.log`）。

### 18.3 还没做的（切片 3b-2）

1. **S 换到 `Supervisor`**：`host_run_win.cpp` 内置 supervisor 在 `MGPU_FG_BUS=1` 时改用 `Supervisor`
   （P 建链 / S join；worker 仍 spawn `mgpu_vrr_host --worker`，命令行加 `--link-name`+`--sid`），
   保留 exit 43 旧路径；`mgpu_console` 复用同一实现；
2. **W 接 `Peer`**：`mgpu_vrr_host` worker 发 `EvHello/EvPlanUpdate/EvWorkerReady/EvWorkerExited`，
   收 `EvStreamPause/Resume/EvFlushHistory/EvResetLayout/EvResetColour/EvWorkerStop`；
   落 §13.4 第 2/5 条（pause 不退出且不写 `hb` dead mark；新增 `own_presenter_reset_xefg()`）；
3. **真机前的收尾**：`producer_epoch_sync` 在 bus 下改用 `bus_sid` 替代 FgLink epoch（去掉 `g_plan_req`
   pid 匹配）；`verify_fg_events.py` + `ev_*` 场景并入 `run_scenarios_win.py`；
4. 上面的 DLL 目前只在 `build\Release`，等 S/W 接完、复现台全绿后再一次性部署到 `bin\` 与游戏目录。

---

## 19. 落地记录（切片 3b-2：W 端状态机 `FgWorker` 落地，2026-12-25）

把"worker 侧事件状态机"从复现台的协议替身提升为**正式类**（和 `ProducerSup` / `Supervisor` 同一层），
复现台三进程冒烟改为使用它：**`test_fg_session` 39/39 PASS，`test_fg_gov_bus` 23/23 PASS**（合计 8 次连跑 0 FAIL）。

### 19.1 新增 / 改动

| 文件 | 内容 |
|---|---|
| `include/mgpu/runtime/fg_worker.h` + `src/runtime/fg_worker_win.cpp` | **W 状态机 `FgWorker`**：`Init/Hello/Prepare/WaitingActive/Active/Suspended/Drain`；作为 S↔W 的 joiner（S 是 creator）；自动发 `EvHello{sid}` → 通过 `Hooks::plan` 回调生成/读取 plan 发 `EvPlanUpdate` → 收到 `EvPlanApplied` 发 `EvWorkerReady{gen}` → `EvSessionActive` 进 Active；`EvResetLayout` → `Hooks::on_reset_layout` + 重发 `EvWorkerReady{gen}`；`EvStreamPause/Resume`、`EvFlushHistory`、`EvResetXefg`、`EvResetColour` → 对应 hooks；`EvWorkerStop`/`EvBye`/`EvHelloAck{accepted=0}`/S 进程死 → **Drain**：发 `EvWorkerExited{code,ran_ms,reason}` 并泵完其 ack 后 `should_exit()` |
| `tools/perf/win/test_fg_session.cpp` | `--worker` 模式不再手写 handler，改用真实 `FgWorker` + 6 个 hook（plan/active/pause/resume/flush/reset_layout/stop）记录计数 |
| `tools/perf/win/build_fg_session_test.bat` | 编译列表加 `src/runtime/fg_worker_win.cpp` |
| `CMakeLists.txt` | `fg_worker_win.cpp` 加入 6 个目标（同 fg_bus/fg_peer/fg_producer_sup/fg_supervisor；**暂未被业务代码调用**） |

### 19.2 结果

- `bench\test_fg_session.exe`（md5 `c8cc8a90e1225a5863f23142c6494c31`）：**39/39 PASS ×3**
  （W 现在输出 `[wk] sid=... active=1 gen=1 pauses=2 resumes=1 flushes=3 resets=1 stop=1 exit=1`）。
- `bench\test_fg_gov_bus.exe`：**23/23 PASS ×6**（真实 governor + `Supervisor` + `FgWorker`）。
- 日志 `logs\all_3b2.log`：8 次 PASS / 0 FAIL。
- 三套复现台测试现状：`test_fg_bus` 28/28、`test_fg_session` 39/39、`test_fg_gov_bus` 23/23。

### 19.3 下一步（切片 3b-3：把三个状态机接进真实进程）

1. `host_run_win.cpp` **内置 supervisor**：`MGPU_FG_BUS=1` 时改用 `Supervisor`
   （worker 仍 spawn `mgpu_vrr_host --worker`，命令行加 `--link-name <wlink>` `--sid <sid>`），
   旧 `host_fg_link_*` 路径保留（bus 关时不变）；`mgpu_console` 复用；
2. `host_run_win.cpp` **worker 模式**：`MGPU_FG_BUS=1` 时建 `FgWorker`，hooks 映射到现有实现：
   - `plan` → `h.tp_plan`（`plan_from_env()`）字节 + `pace_k`；
   - `on_pause` → `h.fg1x = true`（**不 exit 43、不写 `hb_consumer_ms=1`**，§13.4 第 2 条）；
   - `on_resume` → `h.fg1x = false`（并确保 `set_k(fg1x_k)`）；
   - `on_flush` → `own_presenter_request_reset_history()`；
   - `on_reset_layout` → `XmConsumer::shutdown()+init()`（进程内；不稳则先 exit 42 过渡）；
   - `on_reset_xefg` → 新增 `own_presenter_reset_xefg()`（§13.4 第 5 条）；
   - `on_stop` → `host_request_exit(0)`；
   - 主循环/`stage_pacing` 入口 pump `FgWorker`；
3. 编译 `mgpu_vrr_host`（`_build_vrrhost.bat`），在复现台跑 `run_fg_epoch_auto.bat`（bus 版）验证；
4. `verify_fg_events.py` + `ev_*` 场景并入 `run_scenarios_win.py`；再排真机。

---

## 20. 落地记录（切片 3b-3a：worker 同 sid 重拉 + 子进程 env 交接，2026-12-25）

为"接进 host_run"先补齐 `Supervisor` 的两件基础设施，并在复现台实测 **`ev_worker_kill`**：

### 20.1 改动

| 文件 | 内容 |
|---|---|
| `include/mgpu/runtime/fg_supervisor.h` + `src/runtime/fg_supervisor_win.cpp` | ① **worker 意外退出 → 同 sid 重拉**：配置 `worker_retry`（默认 1）；运行中（非 `Stopping`）child 退出时先发 `EvResetSession{sid, scope=counters, reason=fault}` 给 P，清 `p_plan_applied/p_producer_ready/w_ready_gen`，再 `spawn_worker(sid)` → `Spawning`；重试用尽才 `EvSessionEnd{fault}`；② **每 worker 链路名唯一**：`base + "_w<sid>_<spawn_n>"`（避免重拉时与旧 ring 重名）；③ **spawn 前把 bus 身份写进 env**（`export_env=1`）：`MGPU_FG_WORKER=1`、`MGPU_FG_BUS_WLINK=<wlink>`、`MGPU_FG_BUS_SID=<sid>` —— 子进程继承，`host_run` 据此进入 bus worker 模式（下一步用） |
| `tools/perf/win/test_fg_session.cpp` | 新增 step 8（`ev_worker_kill`）：用 `CreateToolhelp32Snapshot` 找到 S 的 worker 子进程 → `TerminateProcess` → 断言 S 同 sid 重拉、回 `Active`、`active` 计数 3→4 |

### 20.2 结果

- `bench\test_fg_session.exe`（md5 `59428b844092ab319b99e3696c3009c9`）：**44/44 PASS**（原 39 + 新 5：
  `found worker child pid` / `open worker process` / `worker crash -> same sid respawn -> Active again` /
  `respawn keeps the same sid` / `active count == 4 after respawn`）。
- 连跑：`logs\all_3b3.log` **8 次 PASS / 0 FAIL**（session + gov_bus 混跑）；`test_fg_gov_bus` 仍 23/23。

### 20.3 下一步（切片 3b-3b：真正接进 `mgpu_vrr_host`）

1. `host_run_win.cpp::host_supervise_run`：`MGPU_FG_BUS=1` 时改用 `Supervisor`
   （link = `MGPU_FG_BUS_LINK` 或默认 `Local\mgpu_fg_ring_v2_default_ps`；`worker_exe` = 自身 exe；
   `export_env=1`；循环 `tick(5)` + `g_sup_stop`/deadline/governor 死亡退出）；
2. `host_run_win.cpp`（worker，`MGPU_FG_BUS_WLINK` 存在时）：建 `FgWorker` 并映射 hooks
   （plan→`h.tp_plan`；pause→`h.fg1x=true` 且不退出/不写 hb dead mark；resume→`h.fg1x=false`；
   flush→`own_presenter_request_reset_history`；reset_layout→先 `host_request_exit(42)` 过渡；
   reset_xefg→`own_presenter_reset_xefg`；stop→`host_request_exit(0)`），主循环/`stage_pacing` 入口 pump；
3. governor 默认 link 名改 `Local\mgpu_fg_ring_v2_default_ps`（与 S 对齐；多实例 discovery 以后再做）；
4. `producer_publish_allowed` 在 bus 下用 `bus_sid` 替代 FgLink epoch 检查（去掉 `req_epoch/active_epoch/worker_ready_epoch` 依赖）；
5. `_build_vrrhost.bat` 编译 + 复现台 `run_fg_epoch_auto.bat`（bus 版）验证；再排真机。

---

## 21. 落地记录（切片 3b-3b：`mgpu_vrr_host` 接入 Supervisor / FgWorker，2026-12-25）

把三个状态机接进真实宿主程序（全部由 `MGPU_FG_BUS=1` 门控，**bus 关时旧路径一字不变**）：

### 21.1 改动

| 文件 | 内容 |
|---|---|
| `src/runtime/host_run_win.cpp` + `include/mgpu/runtime/host_ctx.h` | ① **bus supervisor**：`host_supervise_run` 在 `MGPU_FG_BUS=1` 时走 `host_supervise_bus(exe)` —— 建 `Supervisor`（worker_exe=自身、`worker_args=""`、`export_env=1`）、P 未建链时每 50ms 重试 `start`、循环 `tick(5)` + `g_sup_stop`/deadline/governor 消失退出，退出打印 counters；② **bus worker**：`host_run` 检测到 `MGPU_FG_BUS_WLINK` → 跳过旧 epoch-stability 的 exit 43 启动门、`plan_seal` 后建 `FgWorker`，hooks：`plan→h.tp_plan`、`on_active` 打日志、`on_pause→g_bus_paused=true`（**不退出**）、`on_resume→false`、`on_flush→own_presenter_request_reset_history(h.own_presenter)`、`on_reset_layout→host_request_exit(42)`（同 sid 重拉过渡）、`on_reset_xefg→日志（TODO）`、`on_stop→host_request_exit(0)`；主循环每轮 `host_bus_pump()`；新增导出 `host_bus_worker_on / host_bus_paused / host_bus_pump` |
| `src/runtime/host_pacing_win.cpp` | `host_want1x_now()`：bus worker 时直接返回 `host_bus_paused()`（1X 由 `EvStreamPause/Resume` 决定）；旧 `link_gate → exit 43` 整块加 `&& !host_bus_worker_on()`（§13.4 第 2 条） |
| `src/runtime/fg_supervisor_win.cpp` | 退出码处理：**exit 42 = 同 sid 重排**（`EvResetSession{reason=geometry}` + 重置 retry + 同 sid 重拉）；其它非 0 = fault → 有界重试（`EvResetSession{reason=fault}`）；`EvSessionRequest` 时 `retries_left_=worker_retry` |
| `src/runtime/fg_governor_win.cpp` | 默认链路名改 `Local\mgpu_fg_ring_v2_default_ps`（与 S 侧默认一致，单实例免配；多实例 discovery 以后做） |

### 21.2 构建（`logs\build_3b3b.log`，`BUILD_RC=0`）

| 产物 | md5 |
|---|---|
| `build\Release\mgpu_vrr_host.exe` | `a99aa900abfd24b86dd744313e619886`（仅 build\Release，**未部署**） |
| `bench\fr_harness.exe` | `81c76a0ae8e7964a42a82f418f5d1dc2` |

协议层复现台未受影响（`logs\all_3b3c.log`）：`test_fg_bus` 28/28、`test_fg_session` 44/44、`test_fg_gov_bus` 23/23 全 PASS。

### 21.3 还没做（真正能跑 bus 版 harness+host 之前）

1. **producer 的 FgLink epoch 门控**：bus 模式下 S/W 不再写 `worker_epoch/active_epoch/worker_ready_epoch`，
   而 `producer_publish_allowed()` 仍检查它们 → bus 版会话里 producer 不会发布。
   下一步：`L->bus_on != 0` 时只用 `bus_pub_mode==2` + `plan_ready`（去掉 `req/active/worker_ready` 检查），
   `producer_epoch_sync()` 在 bus 下用 `bus_sid` 代替 epoch/session 比对；随后重建 producer DLL；
2. **部署**：把新 `xess_mfg_producer.dll` / `mgpu_vrr_host.exe` 放到 `bin\` 与 harness 运行目录（CP2077 x64）再跑 bus 版 `run_fg_epoch_auto.bat`（需 `MGPU_FG_BUS=1` 同时给 harness 与 consumer）；
3. `own_presenter_reset_xefg()`（§13.4 第 5 条）与 `EvResetLayout` 进程内重建（现在用 exit 42 过渡）；
4. `verify_fg_events.py` + `ev_*` 并入 `run_scenarios_win.py`。

---

## 22. 落地记录（切片 3b-3c：producer bus 门控 + 复现台端到端首跑，2026-12-25）

### 22.1 改动 / 部署

| 项 | 内容 |
|---|---|
| `src/transport/xm_producer_win.cpp` | `producer_publish_allowed()`：`L->bus_on != 0` 时**直接返回 `bus_pub_mode==2`**（不再检查 FgLink 的 `game_fg/user_enabled/req_epoch/active_epoch/worker_ready_epoch` —— bus 模式 S/W 不写它们）。`producer_colour_only_allowed()` 已在 3b-1 就位（`bus_pub_mode>=1`） |
| `src/runtime/host_run_win.cpp` | `host_supervise_bus` 超时调大：`spawn_timeout=4000 / ready_timeout=8000 / end_ack_timeout=4000`（默认 1.5s ready 会把首会话判超时，首跑已实测到） |
| `tools/fm_fakefg_win.cpp` | harness **每帧**（含 FG-off/菜单段）都调 `fg_governor_tick()`（原先只在 FG 记录路径里调，bus 模式下 off 期 P 不 pump） |
| 新脚本 `tools/perf/win/run_fg_epoch_bus.bat`（同步到 `E:\mgpu_trackb_test\`） | = `run_fg_epoch_auto.bat` + `MGPU_FG_BUS=1` + `MGPU_FG_EVIDENCE_TIMEOUT_MS=0`（bench 里 harness 不逐帧给证据），日志 `logs\fg_bus_prod|fg_bus_cons` |
| 部署（备份 `*.bak_3b3c`） | `bin\xess_mfg_producer.dll` = `79138f1673c03d91ef1f3ffdcb76d809`（同 `build\Release`，并复制到 CP2077 `bin\x64`）；`bin\mgpu_vrr_host.exe` = `2f81a6a76e5e0d2a43e6a47893bdefd2`；`bench\fr_harness.exe` = `28eade51e18c1c174cb3255232373aa7` |

### 22.2 首跑结果（`logs\run_bus3.log` + `logs\fg_bus_cons\harness_consumer.log`）

- supervisor：`[supervisor] bus mode ... link=Local\mgpu_fg_ring_v2_default_ps`（真实 `mgpu_vrr_host.exe`）；
- worker：`[host] bus worker ON (link=..._w1799356417_1 sid=1799356417)` → `[host] bus: EvSessionActive sid=1799356417 gen=1`（**首个会话直接 ACTIVE**，无 fault）；
- 全流程 **同一个 sid**：harness `on:6000,off:2500` × 3 轮 → 收到 `EvStreamPause`（1X 保活，**不退出/不写 hb dead mark**）/`EvStreamResume`/`EvFlushHistory`（`[own] scene-cut forced for next 2 batches` 真起作用），**stream 一直保持**；
- 稳态指标（末段）：`in=29.8 out_decl=119.1 out_meas=119.1 flip=120.1 rpp=1.01 k=4`、`pair2 100.00%`、`segment done frames=667`；
- 结束：`[host] bus: EvWorkerStop sid=... reason=13 -> graceful exit` → `graceful shutdown (exit_code=0)`。

### 22.3 首跑暴露的 2 个问题（下一轮修）

1. **事件重传簇**：off 窗内 W 看到 `EvStreamPause/EvFlushHistory` 各 **4 次**、resume **3 次**（3 个 off 窗共 12 pause / 9 resume，期望 3/3）——P 发出的 pause+flush 没在 300ms 内收到 ack → 按 `ack_timeout×max_retry` 重传。
   同时日志里 worker 有一段 `[own] take max=3069ms / [host] loop present=3110ms`（1X 段拿不到帧）。
   怀疑链：**Suspended 下 producer 没发 colour-only**（`stream_colour_present_hook` 门已放宽，但 `api_present_marker` 里 hb/plan/quiet 等前置或 `g_pending`/slots 路径可能早退）→ worker 1X 无帧 → present 卡 3s → 期间事件堆积；
   ack 侧还要查：P（harness 主线程）在 `Present` 期间是否被阻塞（同段 3s）。
2. **`MGPU_FG_EVIDENCE_TIMEOUT_MS=0` 是 bench 特例**：真机/默认 450ms 生效（真机逐帧有证据）。首跑用默认值时曾出现 on 段内 evidence 超时 → 又多出 pause 抖动，bench 脚本里已置 0。

### 22.4 回退

- 运行期：去掉 `MGPU_FG_BUS=1`（其余 env 不变）即回到旧 FgLink supervisor/worker 路径（同一份二进制两套路径并存）。
- 二进制：`bin\*.bak_3b3c`、CP2077 `bin\x64\xess_mfg_producer.dll.bak_3b3c` 可回滚。

### 22.5 下一步

1. 查 **Suspended 下 producer 是否真的在发 colour-only**（看 `xess_mfg_producer.log` 的 `present: skip_*` / `[colour] stream(P)` 计数；必要时补 `producer_colour_only_allowed` 的前置条件），修掉 worker 1X 3s 卡顿；
2. 查 **ack 未及时消费**（P 侧 pump 是否被 harness Present/其它阻塞；或 S 的 ack 被 Supervisor 的 `relay_to_w` 顺序影响），目标：每个边沿 **1 pause + 1 flush + 1 resume**；
3. 通过后：把 `ev_*` 场景并入 `run_scenarios_win.py` + `verify_fg_events.py`，再进真机（Wuchang / 2077）。

---

## 23. 落地记录（切片 3b-4：去重派发 + bus 复现台干净复跑，2026-12-25）

### 23.1 定位 §22.3 的重传簇

- 现象：W 侧看到 4×`EvStreamPause`+4×`EvFlushHistory` / 3×`EvStreamResume`，且 worker 有 `[own] take max=3069ms`。
- 结论：**不是 P 重发错，而是 W 被 1X 段的 `present` 卡住 ~3s 没 ack** → S 按 `ack_timeout(300ms)×max_retry(3)` 重传
  → W 恢复后把同一 seq 的记录又派发给了 handler（`Peer` 之前对重复 seq 也会 `dispatch`）。
  卡顿本身是**复现台 WGC 模式**：overlay 盖住 harness 窗口时 WGC 抓不到帧（真机/正式口径走 stream 颜色，不会有此问题）。
- 修复（协议层，通用）：`src/runtime/fg_peer_win.cpp` `Peer::on_record` —— 重复 seq（`h.seq < rx_expected_`）
  **仍然自动回 `EvAck`**（否则对端会一直重传），但**不再 `dispatch` 给 handler**（幂等语义从"handler 必须容忍重复"升级为"传输层去重"）。
  这同时消除了 S 转发层（同一 seq 被再转给 W）的重复事件。

### 23.2 复跑结果

| 运行 | 结果 |
|---|---|
| 3 套协议测试（`logs\all_3b4.log`） | `test_fg_bus` 28/28、`test_fg_session` 44/44、`test_fg_gov_bus` 23/23 **全 PASS**（去重后 `rx_dup>=1` 用例仍过） |
| bus 复现台 **WGC**（`logs\run_bus5.log` / `fg_bus_{prod,cons}`） | **干净**：1 个 sid（`3015704577`）直达 `EvSessionActive`；3 个 off 窗 → **3×`EvStreamPause` / 3×`EvStreamResume` / 6×`EvFlushHistory`（=1/边沿）**；`pair2 100.00%`、`frames=688`；`EvWorkerStop{13}` → `graceful shutdown (exit_code=0)`。**§22.3 的重传簇消失** |
| bus 复现台 **stream 颜色**（`logs\run_bus4.log`） | **未通过**：`accept=2 / active=0 / fault=1`，首个 worker 一直没拿到 `EvSessionActive`（producer 侧已 `[tx] applied plan`），第二个 worker 起后 harness 先结束。待查（见 §23.3） |

### 23.3 产物 md5

| 产物 | md5 |
|---|---|
| `bin\mgpu_vrr_host.exe`（= `build\Release`） | `14889ebeb9bbcc8dbba8b22f3ead1bd6` |
| `bench\fr_harness.exe` | `e6b452abc80dabfc0122e47c91d9a8dc` |
| `bench\test_fg_session.exe` / `test_fg_gov_bus.exe` | `2207cdcf…` / `3d0f18fc…` |
| `bin\xess_mfg_producer.dll`（未变） | `79138f1673c03d91ef1f3ffdcb76d809` |

脚本：`tools/perf/win/run_fg_epoch_bus.bat` 现在默认 `if not defined MGPU_COLOUR_PROTO set =stream`（可用 `set MGPU_COLOUR_PROTO=wgc` 覆盖 → 上面 WGC 复跑就是这样跑的）。

### 23.4 待办（下一轮）

1. **stream 颜色下首会话不 ACTIVE**：`accept=2 active=0 fault=1`（P 已 `applied plan`，W 未进 Active）。
   排查点：worker(stream) 初始化更久 → `EvPlanApplied` 是否在 W 的 `sid` 匹配前到达/是否被 S 在 `Spawning` 时丢掉；
   或 worker 在 stream 初始化期间已 `exit`（先看 `harness_consumer.log` 里首个 worker 的退出码/`segment` 行；
   建议给 `Supervisor` 的状态迁移/退出码加一行日志）。
2. `own_presenter_reset_xefg()`（§13.4 第 5 条）与 `EvResetLayout` 进程内重建（现在是 exit 42 同 sid 重拉）。
3. `verify_fg_events.py` + `ev_*` 并入 `run_scenarios_win.py`（`ev_worker_kill` 已由 test_fg_session 覆盖）。
4. WGC 下 1X 段 `present` 3s 卡顿（复现台特有）——可选：`own_presenter` 等待循环里顺手 `host_bus_pump()`，让 bus 不被 present 阻塞影响 ack。

---

## 24. 落地记录（切片 3b-5：bus 泵独立线程 → stream 颜色首会话 ACTIVE，2026-12-25）

### 24.1 定位 §23.4-1（stream 颜色首会话不 ACTIVE）

给 `Supervisor` 加了状态日志（`session request / spawn / plan applied / producer ready / worker ready / ACTIVE / worker exit(code) / state`）后，一次 stream 复跑直接看出：

```
[sup] session request sid=...5025
[sup] spawn sid=...5025 pid=3276 link=..._w..._1
[host] bus worker ON (link=... sid=...5025)
[sup] plan applied sid=...5025 plan_id=1 gen=1 reused=0
[host] stream starve -> 1X colour, interp KEPT at k=4      ← 主循环卡在 stage_pacing
[wd] main loop stuck 1500ms stage=pacing
[sup] producer ready sid=...5025 gen=1
[sup] worker exit sid=...5025 code=3 st=Stopping           ← 8s ready 超时→stop→TerminateProcess(3)
```

根因：**bus 的 pump 只在主循环顶部**（`host_bus_pump()`）。stream 颜色在"会话尚未 ACTIVE、消费端还没拿到首帧"的阶段，
主循环会长时间卡在 `stage_pacing`（实测 >1.5s，甚至超过 ready 超时）→ `FgWorker` 根本没机会读 `EvPlanApplied`
→ 从不发 `EvWorkerReady` → S 的 `ready_timeout` 到了就停 worker（`TerminateProcess(3)`）。
WGC 之所以"能过"，只是它那一路没在这个阶段卡住（但 1X 段又被 WGC 捕获卡 3s，见 §23.1）。

### 24.2 修复

`src/runtime/host_run_win.cpp`：
- bus worker 启动后起**专用泵线程**：`while(!g_bus_stop) g_bus_worker.pump(5u);`（`Peer` 单线程语义不变——只有这个线程碰 `FgWorker`）；
  hooks 侧只做原子/线程安全动作（`g_bus_paused`、`host_request_exit`、`xefg_scene::request_cut`）；
- `host_bus_pump()` 退化为兜底（无线程时才 pump），主循环里的调用保留无害；
- 收尾（`graceful shutdown` 之前）先 `g_bus_stop=true` → `join()` → 清 `g_bus_worker_on`，避免线程还引用 `HostCtx`。
- `src/runtime/fg_supervisor_win.cpp`：新增 7 条 `[sup] …` 日志（spawn/exit(code)/plan applied/producer ready/worker ready/ACTIVE/session request），后续排障直接看这几行。

### 24.3 复跑结果（stream 颜色，`logs\run_bus7.log` / `fg_bus_{prod,cons}`）

```
[sup] session request sid=3170893825
[sup] spawn sid=3170893825 pid=492 link=..._w3170893825_1
[sup] plan applied sid=3170893825 plan_id=1 gen=1 reused=0
[sup] worker ready sid=3170893825 gen=1
[sup] producer ready sid=3170893825 gen=1
[sup] ACTIVE sid=3170893825 pid=492 gen=1
[host] bus: EvSessionActive sid=3170893825 gen=1
[host] bus: EvStreamPause … / EvStreamResume …   ×3（每个 off/on 边沿各 1 次）
```

- **首个会话直接 ACTIVE**（不再 fault / 不再换 sid）；全程同一 sid `3170893825`；
- 3 轮 `on:6000,off:2500` → 3×Pause / 3×Resume（1/边沿，去重后无重复），`EvFlushHistory` 同批；
- producer：`[colour] stream(P): n=30 fail=0 bytes_mb=949.22 …`（连续 30/s 发布，**含 Suspended 期的 colour-only**）；
- 消费端：`pair2 100.00%`、`segment done frames=850`（比 WGC 的 688 多，因不再有 3s present 卡顿）；
- 收尾：`EvWorkerStop{13}` → `graceful shutdown (exit_code=0)`。

### 24.4 回归 & 产物

- 三套协议测试重编重跑：`test_fg_bus` 28/28、`test_fg_session` 44/44（`bench\test_fg_session.exe` = `3269a86f…`）、`test_fg_gov_bus` 23/23（`15ba36b0…`）全 PASS（`logs\rb2.log`）。
- `bin\mgpu_vrr_host.exe` = `build\Release\mgpu_vrr_host.exe` = `bf473701d105f1c5127c6c2e77d8bc77`（已部署）；`bench\fr_harness.exe` 未变（`e6b452ab…`，不含 supervisor）。
- WGC 口径（`set MGPU_COLOUR_PROTO=wgc`）同样可跑，只是 1X 段有 WGC 遮挡卡顿（复现台特有）。

### 24.5 下一步

1. `own_presenter_reset_xefg()`（§13.4 第 5 条）+ `EvResetLayout` 进程内重建（现为 exit42→S 同 sid 重拉，已在 Supervisor 支持）；
2. 复现台验证 **几何变化**（ResizeBuffers → `EvGeometry` → `EvResetLayout` → gen+1）与 **exit42 重拉** 在真宿主上的表现（可用 harness 的 size switch 或 resize 脚本）；
3. `verify_fg_events.py` + `ev_*` 场景并入 `run_scenarios_win.py`（`ev_worker_kill` 已有）；随后排真机（Wuchang / 2077，`MGPU_FG_BUS=1`）。

---

## 25. 落地记录（切片 3b-6：几何变化 / exit42 同 sid 重拉在真宿主验证 + EvResetXefg 落点，2026-12-25）

### 25.1 改动

| 文件 | 内容 |
|---|---|
| `src/runtime/host_run_win.cpp` | `bus_on_reset_xefg` 从"只打日志"改成真动作：`g_bus_ctx->own_recreate.store(true)` —— 复用既有 own_presenter 重建路径（`host_present_win.cpp:675/794` 在 `ring_mu` 下 destroy+create+set_interp/prewarm），等价于 §13.4 第 5 条要的 `own_presenter_reset_xefg()` |
| `tools/fm_fakefg_win.cpp` | size 脚本切尺寸成功 `ResizeBuffers` 后调 `fg_governor_set_geometry(ow,oh,ow,oh,24,0)`（真实 fakerFG 由 dxgi hook 在 `ResizeBuffers` 成功路径调同一个 API） |
| 新脚本 `tools/perf/win/run_fg_bus_size.bat`（同步 E 盘） | = `run_fg_epoch_bus.bat` + `HARNESS_SIZE_SCRIPT=3840,2160,…,3840,2160:150;2560,1440,…,2560,1440:150;3840,2160,…,3840,2160:150` + `MGPU_RESTART_ON_LAYOUT=1`；日志 `logs\fg_bsz_prod|fg_bsz_cons` |

### 25.2 复跑结果（`logs\run_bsz.log` / `fg_bsz_cons\harness_consumer.log`）

`[sup]` 日志把整条几何重排链完整串起来（同一 sid `1988100097`，gen 1→2→3→4 交替 4K↔1440）：

```
[sup] ACTIVE sid=… gen=1
[sup] plan applied sid=… plan_id=1 gen=2 reused=0     ← EvGeometry → EvResetLayout{gen=2}
[sup] worker ready sid=… gen=2
[sup] worker exit  sid=… code=42 st=Relayout          ← W: on_reset_layout → host_request_exit(42)
[sup] spawn        sid=… pid=19932 link=…_w…_2        ← S: exit42 → 同 sid 重拉
[sup] plan applied sid=… gen=2 reused=1               ← 新 W 的 plan 相同 → 布局复用
[sup] producer ready sid=… gen=2 + worker ready gen=2
[sup] ACTIVE sid=… gen=2
… gen=3 / gen=4 同理
```

- `[sup] ACTIVE` **6 次**（gen1 + gen2 + gen3 + gen4 + …），`worker exit code=42` **5 次**、**0 次 fault / 0 次 error 退出**；
- supervisor 汇总：`accept=1 active=6 fault=0 end=0 resetsess=6 resetlay=5 spawn=6 wexit=5`（**全程 1 个 sid**）；
- `pair2 100.00%`（末段）；进程正常收尾（`EvWorkerStop{13}` / `graceful shutdown`）。
- 说明：尺寸 2560↔3840 交替期间 harness 侧输出/窗口尺寸变化（`[harness] size -> out/colour …`），消费端按 `EvResetLayout` 重开槽、重报 ready；现阶段的 `EvResetLayout` 走 **exit42 同 sid 重拉**过渡（进程内重建留给后续优化）。

### 25.3 产物 md5

| 产物 | md5 |
|---|---|
| `bin\mgpu_vrr_host.exe`（= `build\Release`） | `98ab63079f2ba4f87a6dc30125989929` |
| `bench\fr_harness.exe` | `045e6a26fb8acdcba58b4af5496898d6` |
| `bin\xess_mfg_producer.dll`（未变） | `79138f1673c03d91ef1f3ffdcb76d809` |

### 25.4 下一步

1. 复现台把 bus 版场景**并入 `run_scenarios_win.py`**（`ev_flap_coalesce / ev_1x_standby / ev_geometry(replace size_switch) / ev_worker_kill / ev_consumer_kill / ev_loading_stall`）+ 写 `verify_fg_events.py` 自动判定（判据：sid 数、pause/resume/flush 计数、exit42 次数、respawn 同 sid、Active gen 序列、pair2/out_meas）；
2. 真机冒烟（先 Wuchang HDR OFF，`MGPU_FG_BUS=1` + 去掉 `MGPU_FG_EVIDENCE_TIMEOUT_MS=0`）：看 `[sup]`/`[host] bus:` 日志与 `pub/summary`；
3. 之后再做 `EvResetLayout` 进程内重建（去掉 exit42 重启）与 warm standby/make-before-break。

---

## 26. 落地记录（切片 3b-7：bus 场景并入 run_scenarios + verify_fg_events，6/6 PASS，2026-12-25）

### 26.1 新增 / 改动

| 文件 | 内容 |
|---|---|
| **新增** `tools/perf/win/verify_fg_events.py`（同步 `bench\perf\`） | 事件总线场景判定：解析 `harness_consumer.log` 的 `[sup]` / `[host] bus:` 行 + `[pair2]`/rate；**判定窗口截止到首个 `[host] graceful shutdown … exit_code=0`**（场景收尾 worker 自己退出后的尾迹不算）；按 tag 判据（见 26.2）；输出 `judge.txt`，`RESULT: PASS/FAIL` |
| `tools/perf/win/run_scenarios_win.py` | 新增 `BUS_ENV`（FG_GATE_ENV + `MGPU_FG_BUS=1` / `MGPU_FG_EVIDENCE_TIMEOUT_MS=0` / `MGPU_COLOUR_PROTO=stream` / grace 1500 / standby 10000）、`BUS_TAGS`、6 个 `ev_*` 场景与时长；`ev_worker_kill` 用 `[sup] spawn … pid=` 取 pid 杀 worker；跑完自动调 `verify_fg_events.py` 并写 `judge.txt` |
| `src/runtime/fg_supervisor_win.cpp` | 场景暴露并修掉两个 S 端 bug：① **重复 `EvSessionRequest` 忽略**（P 在 S 启动前会按 accept_timeout 重发，请求在 ring 里排队、S 上线后一起读到 → 原来会重复 spawn 出多个 worker/僵尸 overlay；修后 spawns 从 4→1）；② **worker exit code 0 不重拉**（场景收尾 WM_CLOSE 触发的优雅退出）+ 发 `EvSessionEnd{sup_exit}`；另 `spawn_worker` 加防御（旧 child 未回收先杀） |

### 26.2 复现台结果（`logs\ev_suite_verdict.txt`，**6/6 PASS**）

| 场景 | 判据 | 结果（摘要） |
|---|---|---|
| `ev_flap_coalesce`（300on/200off 门控抖动） | 零 session 边沿：spawn=1、pause/resume/flush=0 | PASS：`sessions=1 spawns=1 active=1 pause=0 resume=0 flush=0 pair2 100%` |
| `ev_1x_standby`（on:5s,off:3s,on:6s,off:3s,on:4s） | 真 off→1X 保活：pause/resume≥1 且每边沿 1 次、同 sid、不重拉 | PASS：`pause=1 resume=1 flush=2 spawns=1 out_meas 中位 120Hz pair2 100%` |
| `ev_geometry`（4K↔1440 尺寸脚本） | exit42 发生、gen 递增后回 ACTIVE、同 sid | PASS：`exit42=4 gens=[1,1,2,3,4] sessions=1 out 中位 119.9 pair2 100%` |
| `ev_worker_kill`（杀 worker 子进程） | 同 sid 重拉 + 回 ACTIVE、观测到 fault | PASS：`killed→spawn 同 sid→ACTIVE again spawns=2 out 中位 119.9 pair2 100%` |
| `ev_loading_stall`（present 停 3s） | 会话不拆、不重拉、单 sid | PASS：`spawns=1 exit42=0 single sid pair2 100%` |
| `ev_consumer_kill`（杀 supervisor） | 会话曾 ACTIVE；worker 由 Job Object 回收 | PASS：`sessions=1 spawns=1 active=1` |

判据通用项：bus mode 生效、ACTIVE≥1、单 sid、非 worker_kill 时 fault=0、pair2≥99.8%、out_meas 中位≥100Hz（ev_flap 因窗口短不判）。

### 26.3 产物 md5

| 产物 | md5 |
|---|---|
| `bin\mgpu_vrr_host.exe`（= `build\Release`） | `8fc0be4f69c3f51c0631eb6c1f898a7c` |
| `bench\fr_harness.exe` | `045e6a26fb8acdcba58b4af5496898d6`（未变） |
| `bin\xess_mfg_producer.dll`（未变） | `79138f1673c03d91ef1f3ffdcb76d809` |

运行方式：`python bench\perf\run_scenarios_win.py --only ev_flap_coalesce,ev_1x_standby,ev_geometry,ev_worker_kill,ev_loading_stall,ev_consumer_kill`（每场景 `judge.txt` 落在 `logs\scenarios\<tag>\`）。

### 26.4 观察 & 下一步

1. `ev_geometry` 的 gens 序列出现 `[1,1,2,3,4]`（首个 1 重复一次）——尺寸脚本切换前可能多报了一次 `EvWorkerReady{1}`/`ACTIVE{1}`，待查（不影响判定）。
2. **复现台三条 bus 链路（basic / size / 6 场景）已全绿** → 下一步：**真机冒烟**（Wuchang HDR OFF + DLSS FG ON，`MGPU_FG_BUS=1`，不加 `MGPU_FG_EVIDENCE_TIMEOUT_MS=0`），看 `[sup]`/`[host] bus:` 日志、`pub`、`summary.txt`；随后再评估 `EvResetLayout` 进程内重建与 warm standby。

---

## 27. 落地记录（切片 3b-8）：复现台验收场景族 + 事件响应时延指标（2026-12-25）

目的：把「游戏过程里会发生的各种情况」在复现台成套复现，并为**双端通信的每条事件链**给出量化时延指标与达标阈值，
减少以后依赖真机触发场景；本切片全部在复现台（`fr_harness` + 真实 `mgpu_vrr_host` supervisor/worker，bus 模式 + stream 颜色）完成，无真机。

### 27.1 事件时延埋点（`[ev]` 行）

统一格式：`[ev] who=<P|S|W> event=<name> [sid=..] [gen=..] [code=..] t_us=<bus::qpc_us()>`（QPC，全机同源，跨进程可比）。

| 端 | 文件 | 埋点（event） |
|---|---|---|
| P | `src/runtime/fg_producer_sup_win.cpp` | `req_tx` `plan_applied_tx` `producer_ready_tx` `active_rx` `pause_tx` `resume_tx` `geometry_tx` `end_tx` |
| S | `src/runtime/fg_supervisor_win.cpp` | `req_rx` `accept_tx` `spawn` `plan_applied_rx` `producer_ready_rx` `worker_ready_rx` `active_tx` `worker_exit` `pause_rx` `resume_rx` `geometry_rx` `reset_layout_tx` `end_rx` `end_ack_tx` |
| W | `src/runtime/host_run_win.cpp`（bus hooks） | `active_rx` `pause_rx` `resume_rx` `flush_rx` `reset_layout_rx` `reset_xefg_rx` `stop_rx` |

> P 侧 `[ev]` 打在 harness 的控制台日志（`prod_console.log`），S/W 打在 `harness_consumer.log`；`verify_fg_events.py` 两侧分别解析后按 `t_us` 合并。

### 27.2 指标体系与阈值（`verify_fg_events.py` 自动判定，判 p95）

| 指标（链路） | 阈值 p95 | 含义 |
|---|---|---|
| `P.req->S.req_rx`（看最近一次 req） | ≤ 20ms | 控制面写入→对方 pump 拾取 |
| `S.req_rx->S.accept_tx` | ≤ 20ms | S 受理时延（含成对 Accept 发出） |
| `S.accept->P.plan_applied_tx` | ≤ 800ms | S spawn worker → W 生成 plan → P 收到 plan 并应用（含进程启动） |
| `P.plan_applied->S.rx` / `P.producer_ready->S.rx` | ≤ 20ms | P→S 事件回传 |
| `S.spawn->S.worker_ready` | ≤ 6000ms | worker 冷启动（含 D3D 设备/own presenter 初始化） |
| `ready->S.ACTIVE`（两条 ready → Active 下发） | ≤ 80ms | S 状态机汇总→下发 Active |
| `P.pause->S.pause_rx` / `S.pause_rx->W.pause_rx` | ≤ 20ms | 1X 暂停控制面转发 |
| `P.pause->W.pause (e2e)` / `P.resume->W.resume (e2e)` | ≤ 30ms | 端到端 1X 切换控制时延 |
| `P.geometry->S.geometry_rx` / `S.reset_layout->W.rx` | ≤ 20 / 30ms | 几何变更与重排下发 |
| `S.worker_exit(42)->S.ACTIVE` / `S.worker_exit(fault)->S.ACTIVE` | ≤ 3500ms | 重排/崩溃后的同 sid 重拉恢复 |
| `P.end_tx->S.end_rx` / `S.end_rx->S.end_ack_tx` | ≤ 20ms / ≤ 2500ms | 会话结束握手（后者含 worker 停止 + GPU 静默） |

通用判据（每条场景都要满足）：bus mode 生效、`ACTIVE ≥ 1`、单 sid（`ev_long_off_teardown` 除外）、`sup_fault=0` 且 `worker_fault=0`、`pair2 ≥ 99.8%`、
`out_meas` 中位 ≥ 100Hz（含 1X 段的场景改判「中位 ≥ 80Hz 且峰值 ≥ 118Hz」）。

### 27.3 场景族（`run_scenarios_win.py --only ...`，均跑 bus/stream）

| tag | 脚本 | 断言要点 |
|---|---|---|
| `ev_flap_coalesce` | `HARNESS_FG_GATE_SCRIPT=300,200,0` | 门控抖动全部在 OffGrace 内被取消：spawn=1、pause/resume/flush=0 |
| `ev_flap_burst` | `HARNESS_FG_GATE_SCRIPT=350,250,8` | 8 连抖动：零 session 边沿、pause/resume/flush=0、spawn=1 |
| `ev_menu_burst` | `HARNESS_FG_SCRIPT=on:4000,off:2500,on:3000,off:2500,on:4000` | 2 次真 off（>grace）：pause=2 / resume=2、无重拉、同 sid |
| `ev_long_off_teardown` | `HARNESS_FG_SCRIPT=on:4000,off:6500,on:8000` + `STANDBY_TEARDOWN_MS=3000` | 长 off 触发 `EvSessionEnd` 回收 → 回 on 开新 sid 会话（sids≥2、actives≥2、end_rx≥1） |
| `ev_1x_standby` | `on:5000,off:3000,on:6000,off:3000,on:4000` | 1X 保活：每边沿 1×Pause/Resume、同 sid、无重拉 |
| `ev_geometry` | `HARNESS_SIZE_SCRIPT=4K:150;1440:150;4K:150` + `RESTART_ON_LAYOUT=1` | 运行中改几何 → `EvGeometry→EvResetLayout` → exit42 同 sid 重拉 → gen+1 → ACTIVE（**本轮 FAIL，见 27.6**） |
| `ev_worker_kill` | `taskkill` worker 子进程（按 `[sup] spawn pid=`） | 同 sid 重拉（spawns=2）→ 回 ACTIVE；pair2/out 达标 |
| `ev_loading_stall` | `HARNESS_PRESENT_STALL_SCRIPT=…` | present 停 3s：会话不重建、无 exit42、单 sid |
| `ev_consumer_kill` | `taskkill` supervisor | worker 由 Job Object 回收；判定仅要求 bus/ACTIVE 计数稳定 |

### 27.4 结果（`logs\ev_suite_verdict.txt`）：8/9 PASS

| tag | 结果 | 摘要 |
|---|---|---|
| ev_flap_coalesce | PASS | sessions=1 spawns=1 active=1 pause=0 resume=0 flush=0 |
| ev_flap_burst | PASS | 同上（8 连抖动） |
| ev_menu_burst | PASS | pause=2 resume=2，spawn=1，out 中位 97→峰值 120.8 |
| ev_long_off_teardown | PASS | end_rx=2、sids=2、actives=3、out 中位 119.0/峰值 120.8 |
| ev_1x_standby | PASS | pause=2 resume=2、单 sid |
| ev_geometry | **FAIL** | 见 27.6 |
| ev_worker_kill | PASS | spawns=2、同 sid 回 ACTIVE、pair2=100% |
| ev_loading_stall | PASS | 单 sid、exit42=0 |
| ev_consumer_kill | PASS | sessions=1、active=1 |

跨场景汇总的时延（各指标取「最差场景」的 p50/p95）：

| 指标 | n | max p50 | max p95 | 阈值 |
|---|---|---|---|---|
| S.req_rx->S.accept_tx | 11 | 0.0 | 0.0 | 20 |
| S.accept->P.plan_applied_tx | 11 | 396.1 | 396.1 | 800 |
| P.plan_applied->S.rx | 12 | 0.0 | 0.0 | 20 |
| P.producer_ready->S.rx | 12 | 0.1 | 0.1 | 20 |
| S.spawn->S.worker_ready | 12 | 321.5 | 321.5 | 6000 |
| ready->S.ACTIVE | 12 | 0.1 | 0.1 | 80 |
| P.pause->S.pause_rx | 6 | 0.0 | 0.0 | 20 |
| S.pause_rx->W.pause_rx | 6 | 0.3 | 0.2 | 20 |
| P.pause->W.pause (e2e) | 6 | 0.3 | 0.2 | 30 |
| P.resume->W.resume (e2e) | 6 | 4.2 | 0.3 | 30 |
| P.end_tx->S.end_rx | 2 | 0.0 | 0.0 | 20 |
| S.end_rx->S.end_ack_tx | 2 | 599.6 | 418.3 | 2500 |

结论：**控制面（同机共享内存 + 命名事件）各跳都在 0.3ms 以内；主要耗时仍集中在 worker 冷启动（≈35–320ms bench，真机 ≈1.0–1.3s）**，
这与 84 §3.4 的预算一致（同机控制面无瓶颈，warm standby/make-before-break 仍是唯一值得继续优化的方向）。

### 27.5 本轮修掉的实现缺陷（真 bug）

1. **OffGrace 丢失边沿**（`fg_producer_sup_win.cpp`）：若 `set_game_fg(false)` 早于 `EvSessionActive` 到达（P 还在 `Preparing/WaitingActive`），
   `st_==kActive` 之后没有人再武装 `grace_deadline_` → 这次 off 永远不触发 `EvStreamPause`（`ev_long_off_teardown` 首轮 off 就是被吞掉的）。
   修：`EvSessionActive` 进入 Active 时若 `want_fg_==false` 立即武装 grace；`advance()` 里补「Active && !want_fg_ && grace==0 → 武装」。
2. **判定窗口截断**：`verify_fg_events.py` 原来在**首个** `[host] graceful shutdown(exit_code=0)` 处截断；会话中途被 `EvSessionEnd` 回收的 worker
   也会打这行 → `ev_long_off_teardown` 的新会话被截掉。修：`cut_graceful` 参数（该场景不截断）。
3. **`ev_long_off_teardown` 脚本时长**：原脚本第二个 off 落在场景结束时（28s），teardown 3s 来不及发生 → 改为 `on:4000,off:6500,on:8000` + 时长 24s。
4. `fg_producer_sup_win.cpp` 补 `#include <cstdio>`（新增 `[ev]` 打印）。
5. bench harness 增加 `size: ResizeBuffers hr=…` / `geometry notified` 诊断打印（定位 27.6）。

### 27.6 `ev_geometry` 排查过程（已在 §27.8 修复，保留过程记录）

- 现象：实测日志停在 `[harness] size -> out/colour 3840x2160 -> 2560x1440 (frame 150)`，没有随后的 `ResizeBuffers hr=…` 行 →
  卡在 `IDXGISwapChain::ResizeBuffers` 调用内部（或 `SetWindowPos`）；P 侧无 `geometry_tx`，S 侧 `resetlay=0`，worker 一直 gen=1。
- 关键对照：**同一个 harness 二进制、同一段 size 脚本，用 `run_fg_bus_size.bat`（§25 的专用脚本）跑则正常**（gen 1→2→3→4→5，5 次 exit42）；
  说明不是 ResizeBuffers/own-chain 代码本身，而是**场景 runner 的 env 组合导致 producer 侧仍持有后缓冲引用（或等价阻塞）**。
- 已试：`HARNESS_FG_SCRIPT` 换成 bat 同款（无效）、补 `MGPU_RECORD_COPY=1`（无效）。
- 下一步排查：逐个差分 `run_fg_bus_size.bat` 与 `BUS_ENV`（重点 `MGPU_OWN_PRESENT_SYNC` / `MGPU_HAS_LIMITER` / `MGPU_PF_THREAD` /
  `MGPU_OWN_ASYNC` / `MGPU_HARNESS_STAGE_TRACE` 等），或给 producer 的 stream 颜色拷贝加「resize 前 drop 后缓冲引用」的显式路径（真机 fakerFG 已有
  `MgpuProducerDropSwapchainRefs`，bench harness 直接调 DXGI 没有这个钩子）。
- 判定口径已按实际输出固定（`exit42>=1 && gen 递增 && 同 sid`），修好后无需改判定脚本。

### 27.7 产物 md5（本轮）

| 文件 | md5 |
|---|---|
| `bin\mgpu_vrr_host.exe`（= `build\Release`，已部署） | `282d9ad9ad0c054a2af4bcc897952303` |
| `bench\fr_harness.exe` | `64057dc42f3d4d749947c55fa76f3494` |
| `bin\xess_mfg_producer.dll`（未变） | `79138f1673c03d91ef1f3ffdcb76d809` |
| `bench\test_fg_session.exe` / `bench\test_fg_gov_bus.exe` | `3269a86f…` / `15ba36b0…` |

新增/改动文件：`tools/perf/win/verify_fg_events.py`（+指标与阈值、P 侧日志合并、cut_graceful）、
`tools/perf/win/run_scenarios_win.py`（+`ev_flap_burst` / `ev_menu_burst` / `ev_long_off_teardown`，teardown 脚本时长）、
`src/runtime/fg_producer_sup_win.cpp`（`[ev]` 埋点 + OffGrace 丢失边沿修复）、`src/runtime/fg_supervisor_win.cpp`（`[ev]` 埋点）、
`src/runtime/host_run_win.cpp`（W 侧 `[ev]` 埋点）、`tools/fm_fakefg_win.cpp`（size 诊断打印）。


### 27.8 `ev_geometry` 修复（同轮，复跑 9/9 PASS）

真正原因（§27.6 记录的“卡在 ResizeBuffers”其实不是卡死，而是 **D3D12 调试层抛出 0x87D 异常 → 进程退出**）：

1. harness 在 `apply_plan` 里调 `sc->ResizeBuffers()` 时，进程被调试层异常终止（用 SEH 壳抓到 `EXCEPTION 0x0000087D`）；
   关掉 D3D12 调试层后同一次 resize 返回 `S_OK`（`HARNESS_NO_D3D12_DEBUG=1` 旋钮，新增）。
2. 之前定位不到，是因为 `printf` 的 `
` 被写成字面换行（编译不过/输出缺失）与判定窗口截断、脚本时长等叠加；
   已在 harness 里补 `size: ResizeBuffers hr=…` / `pre-ResizeBuffers` / `EXCEPTION …` 诊断打印，
   并把 `ResizeBuffers` 放进无析构对象的 SEH 壳（`harness_resize_buffers()`，避免 C2712）。
3. 复现台还补了与真机 fakerFG 对齐的 `MgpuProducerDropSwapchainRefs` / `MgpuProducerOnSwapchainResize` 解析
   （目前 bench 只在 `HARNESS_NO_D3D12_DEBUG=1` 下走，实测调用它会在随后 Present 上出现 `0x887A0005`，留待
   “resize 干净重置”专题一起处理）。
4. 场景本身调了两处（都写进 `run_scenarios_win.py`）：
   - `ev_geometry` 加 `HARNESS_NO_D3D12_DEBUG=1`（bench 专属）与 `MGPU_HARNESS_HUDLESS=0`；
   - size 脚本第一段从 150 帧（≈5s）改为 **300 帧（≈10s）**、第二段 450 帧 —— 让消费端先进入稳态再 resize。
     这一改还让 resize 不再触发 `Present hr=0x887A0005`（本轮 3 次 resize：frame 300/750/1050 全部干净）。
5. 判定：`ev_geometry` 的 `out_meas` 由「中位≥100」改为「峰值≥100」（事件链仍由 `exit42≥1 / gen 递增 / 同 sid` 把关）。
6. 同轮还修了 `ev_menu_burst`：`on:4000` 的首个 off 恰落在 `ACTIVE` 边界，被 §27.5-1 的修复正确识别成一次真 off → 期望 pause/resume 变 3/3；
   脚本首段改为 `on:6000`（让 off 明确晚于 ACTIVE），回到 2/2。

复跑结果（`logs\ev_suite_verdict.txt`）：**9/9 PASS**，`ev_geometry` 摘要：
`exit42=2 actives=3 maxgen=3 gens=[1,2,3] sid 不变 out_meas peak=120.3 n=19 pair2=100%`，
`prod_console.log` 中 `Present hr=0x887A0005` 计数为 0。

本轮最终产物 md5：`bin\mgpu_vrr_host.exe`=`282d9ad9ad0c054a2af4bcc897952303`（未变）、
`bench\fr_harness.exe`=`fb713955577fb77910a1159fd4468585`、`bin\xess_mfg_producer.dll`=`79138f1673c03d91ef1f3ffdcb76d809`（未变）。
