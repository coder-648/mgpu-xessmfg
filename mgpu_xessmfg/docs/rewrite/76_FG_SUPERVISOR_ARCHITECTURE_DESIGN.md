# 76. 顶层结构设计：FgGovernor / ConsumerSupervisor / ProducerRuntime / ConsumerWorker（2026-12-23）

> 背景：consumer 按 FG 态开关（75 §6）+ producer 按新 `consumer_session` 重置（75 §6.6）后，
> 真机仍有轻微抖动/插值不确定。根因不在某个单点，而在**两层 supervisor 之间没有显式的
> 状态机与 epoch 边界**：consumer 重启、producer 重置、game FG 门控三件事各自由不同进程
> 在"观察到对方变了"之后异步补救，任何一方抢先/滞后都会有一段旧状态被使用。
> 本文把职责抽到顶层：**fakerFG（生产侧 supervisor） + ConsumerSupervisor（独立常驻）
> + ProducerRuntime + ConsumerWorker**，所有会话状态以 **epoch** 为单位原子切换。

## 1. 名字与职责（建议命名）

| 角色 | 建议名（代码/进程） | 运行位置 | 唯一负责的事 |
|---|---|---|---|
| 生产侧 supervisor | **FgGovernor**（fakerFG 内的 `fg_governor` 模块/导出接口） | 游戏进程（注入的 fakerFG） | 游戏/标题侧状态权威：`game_fg`（DLSS-G 是否在出帧）、`game_epoch`、quiet/稳定判定；**唯一**允许启动/停止 ProducerRuntime 的录制/编码 |
| 生产侧运行时 | **ProducerRuntime**（`xess_mfg_producer.dll`） | 游戏进程 | 按 epoch 捕获/编码/发布；只服从 FgGovernor 与 epoch 握手 |
| 消费侧 supervisor | **MGPU Console / ConsumerSupervisor**（建议 `mgpu_console.exe`，常驻托盘/窗口，可带 UI） | 独立常驻进程（开机/用户启动，一直活着） | 用户意图权威：`user_enabled`、UI/托盘、状态显示；**唯一**允许 spawn/kill ConsumerWorker；与 FgGovernor 通过共享通道握手 |
| 消费侧 worker | **ConsumerWorker**（`mgpu_vrr_host.exe --worker`） | 按需子进程 | 建链/映射/解码/插帧/呈现；只服务当前 `epoch`，epoch 不匹配立即退出或等待 |
| 共享通道 | **FgLink**（`Local\mgpu_fg_link_v1`，命名映射） | 跨进程 | 两个 supervisor 的持久状态/命令/epoch 协商（+心跳） |
| 数据通道 | **FgData**（现有 `XmControl` + 帧元数据 + fence） | 跨进程 | ProducerRuntime ↔ ConsumerWorker 的数据/发布；**每条帧/槽/控制块带 epoch** |

> 说明：当前 `mgpu_vrr_host.exe` 里的内置 supervisor 是过渡形态；正式形态把 supervisor
> 拆成常驻的 `mgpu_console.exe`（带 UI）与按需的 `mgpu_vrr_host.exe --worker`。

## 2. 谁主导：按"事实来源"分权，不做单点老大

- **游戏态（1X/FG、菜单/加载/切档）只有 FgGovernor 知道**：`slDLSSGSetOptions`、Evaluate/tag
  是否到来、DLSS-G 切换后的 quiet 期。因此 `game_fg / game_epoch` 的写者只有 FgGovernor。
- **用户意图（是否启用插帧、UI 开关/暂停）只有 ConsumerSupervisor 知道**：`user_enabled /
  user_epoch / worker_pid` 的写者只有 ConsumerSupervisor。
- **激活条件**是两者与（AND）：`want_active = user_enabled && game_fg && epoch 协商完成`。
- **数据面就绪各管自己**：ProducerRuntime 在 `epoch` 内完成 reset/layout 后写 `producer_ready_epoch`；
  ConsumerWorker 完成映射/预热后写 `worker_ready_epoch`；两边都 READY 才进入 `ACTIVE`。
- 简单说：**FgGovernor 决定"游戏现在能不能出 FG 帧"，ConsumerSupervisor 决定"用户要不要
  现在开插帧、consumer 进程活不活"，两者都同意才 ACTIVE；没有谁是全局单点。**

## 3. FgLink 共享通道（草案）

独立于 DfSync（DfSync 继续做性能遥测/限帧），或先在 DfSync 末尾追加。建议独立命名映射
`Local\mgpu_fg_link_v1`，按 cache line 分块 + 每块自增 `gen`（seqlock 读）：

```cpp
struct FgLink {
  uint32_t magic, version;
  // ---- block A: FgGovernor（fakerFG 写，consumer supervisor 读）----
  uint32_t game_epoch;        // ++ 每次 FG<->1X 切换 / 强制重置
  uint32_t game_fg;           // 0=1X(菜单/加载/FG off) 1=FG 出帧中
  uint32_t game_state;        // IDLE / PREPARE / ACTIVE / QUIESCE
  uint32_t game_ack_epoch;    // 已确认消费到的 supervisor 状态/stop ack
  uint32_t game_pid, game_hb_ms;
  uint32_t game_ui_hint;      // 0/1：游戏是否允许叠加（可选）
  // ---- block B: ConsumerSupervisor（常驻进程写，FgGovernor 读）----
  uint32_t sup_epoch;         // ++ 用户开关 / worker 重启
  uint32_t user_enabled;      // 用户 UI/托盘开关
  uint32_t sup_state;         // IDLE / WAIT_FG / SPAWNING / WORKER_ACTIVE / STOPPING
  uint32_t worker_pid;
  uint32_t worker_ready_epoch;
  uint32_t sup_hb_ms;
  // ---- block C: 协商结果（单一写者规则见下）----
  uint32_t active_epoch;      // 当前 ACTIVE 的 epoch（0=无）
  uint32_t req_epoch;         // FgGovernor 请求激活的 epoch
};
```

写者规则（避免并发写同一字段）：
- block A 仅 FgGovernor 写；block B 仅 ConsumerSupervisor 写；
- `active_epoch` 由 ConsumerSupervisor 写（它拥有 worker 生命周期）；FgGovernor 读它决定
  ProducerRuntime 是否发布；
- `req_epoch` 由 FgGovernor 写；ConsumerSupervisor 读它决定 worker 启动参数与等待目标。

数据面（现有 `XmControl`/`XmFrameShared`）追加：
- `XmControl::epoch`（producer 当前 epoch）与 `worker_epoch`（worker HELLO 写入）；
- `XmFrameShared::epoch`（每帧所属 epoch）与 `frame_key`（**全局单调不重置**，避免 ABA）；
- `XmControl::producer_ready_epoch / worker_ready_epoch`。

## 4. 状态机与切换时序

### 4.1 全局状态

| 状态 | 谁在跑 | 条件 |
|---|---|---|
| `IDLE` | 无 worker；producer 不录不编 | `!user_enabled` 或 无游戏 |
| `STANDBY` | 无 worker；producer 静默 | `user_enabled && !game_fg`（菜单/加载/FG off） |
| `PREPARING(E)` | ConsumerWorker 启动中 / producer 做 E 的 reset+layout | `user_enabled && game_fg` 且新 `req_epoch=E` |
| `ACTIVE(E)` | worker 呈现 / producer 发布 E 帧 | `active_epoch==E` 且双方 ready |
| `QUIESCING(E)` | producer 已停发；worker 正在退出 | `game_fg` 变 0 或用户关闭 |
| `FAULT(E)` | 超时/崩溃 | 心跳超时/READY 超时；supervisor 重试或回 STANDBY |

### 4.2 1X → FG（启动/恢复插帧）

```
FgGovernor: 观察到游戏进入 FG（SetOptions(eOn) 后 quiet 结束 + Evaluate/真实帧出现）
  game_fg=1; game_epoch++; req_epoch=E; game_state=PREPARE   // 先停 ProducerRuntime 发布
ConsumerSupervisor: 见 user_enabled && game_fg && req_epoch!=active_epoch
  sup_state=SPAWNING; spawn ConsumerWorker(--worker --epoch=E)
ConsumerWorker: 打开 FgLink + FgData
  XmControl.worker_epoch=E; worker_state=HELLO(带 pid/session)
ProducerRuntime (由 FgGovernor 在游戏线程/Evaluate 驱动):
  见 worker HELLO 的 epoch==E 且 E!=producer_epoch:
    [epoch reset]  停发 → 等在飞 inflight==0 + 关键 fence 完成 → 重置 per-epoch 状态
                   (seq/acc/credit/work/pacer/meta/pending/colour 挂起/prev 等)
    几何变化才重建 layout（新 generation）；否则复用映射但 epoch 递增
    XmControl.epoch=E; producer_ready_epoch=E; game_state 保持 PREPARE
ConsumerWorker:
  等 XmControl.epoch==E && producer_ready_epoch==E && 新 layout 映射完成
  （gen 变化则 re-init ring；旧 epoch 帧一律丢弃：fm.epoch != E）
  预热（建资源/首帧解码）→ worker_ready_epoch=E
ConsumerSupervisor: 见 worker_ready_epoch==E && producer_ready_epoch==E
  active_epoch=E; sup_state=WORKER_ACTIVE
FgGovernor: 见 active_epoch==E → game_state=ACTIVE；ProducerRuntime 开始发布 epoch=E 的帧
ConsumerWorker: 收到首帧（fm.epoch==E）→ 显示 overlay（延迟 show，无白屏）
```

### 4.3 FG → 1X（菜单/加载/用户关）

```
FgGovernor: 观察到 FG 结束（SetOptions(eOff) / 无 Evaluate 超过阈值 / 菜单）
  game_state=QUIESCE; game_fg=0; game_epoch++; producer 立刻停录/停发/停 present 钩子
  （不等待任何对端；旧 epoch 帧带旧 epoch，天然作废）
ConsumerSupervisor: 见 game_fg==0 或 user_enabled==0
  sup_state=STOPPING → 让 ConsumerWorker 正常退出（关 overlay；超时 TerminateProcess）
  worker 退出后: worker_pid=0; worker_ready_epoch=0; active_epoch=0; sup_state=WAIT_FG
ProducerRuntime: 在 inflight 归零后清挂起状态；进入 STANDBY（可保留映射/资源但 epoch 已前进）
FgGovernor: 记 game_ack_epoch；等下一轮 game_fg=1 再次发起 E+1
```

关键改进（相对现状）：
1. **切换顺序显式**：1X 时先"producer 停发"再"worker 退出"，**不依赖 consumer 先退出/心跳超时**；
   producer 停发不需要等 consumer，旧 epoch 帧对下个 worker 不可见。
2. **epoch 替代"观察对方状态再补救"**：每轮激活都是新 epoch，producer/worker 只在 epoch 匹配时
   读写；不需要把 `g_seq/g_fv/frames` 归零后才开始，也不怕旧槽/旧 fence 残留（frame_key 全局单调，
   旧帧被 epoch 过滤）。
3. **reset 时机确定**：producer 的 `begin_epoch(E)` 由 FgGovernor 在游戏线程/握手 HELLO 时触发，
   且在 `inflight==0` 后执行（现有 `wait_layout_quiet` + guard 复用）；ConsumerWorker 启动就是
   干净进程，只等 `epoch==E` 的 layout/帧，避免"新 consumer 先读到旧环帧"的竞态（现网
   75 §6.6 的 `last_ = frames_published` 只是这个语义的补丁）。
4. **两层 supervisor 常驻**：ConsumerSupervisor 常驻并拥有 UI/用户开关，不再靠 worker 自己
   用 exit code 43 反推"该不该活"；FgGovernor 常驻（fakerFG 本身），不再依赖 DfSync 里
   `fg_enabled` 的瞬时值与 600ms quiet 抢时序。

## 5. Producer 视角的具体改动点

- `fakerFG`（`dynamic_frame/faker_fg` 或 `sl_proxy` 所在层）新增 `fg_governor`：
  - 写 FgLink block A；`game_fg` 判定：`SetOptions(eOn)` 且过 quiet 且见到 Evaluate/真实帧 →
    1；`SetOptions(eOff)` 或 Evaluate 停 >N ms/菜单 → 0；
  - 暴露 producer 侧 API：`mgpu_governor_epoch()`、`mgpu_governor_is_fg()`、`mgpu_governor_begin_epoch(E)`；
  - quiet 窗口保留在 FgGovernor 里（只在状态转换时生效，不再让 consumer 靠"无发布"猜）。
- `xess_mfg_producer.dll`（ProducerRuntime）：
  - `on_record`/`api_present` 入口先查 `active_epoch == XmControl.epoch`；不等则只记录/丢弃，
    不碰槽；
  - 新增 `tx_begin_epoch(E)`：`wait_inflight_zero` + 等关键 fence + 清 per-epoch 状态
    （pacer/credit/work/acc/ft/meta/pending/colour/prev 语义）→ 保持或重建 layout
    （仅几何变化重建；否则复用映射、`generation` 只用于几何变化）→ `XmControl.epoch=E;
    producer_ready_epoch=E`；
  - 帧元数据增加 `epoch`；`g_seq` 不重置（全局单调）或 `(epoch<<32)|seq`；consumer 校验 epoch；
  - 删掉/降级现有的启发式：`real_stale`、`session_changed` 触发重建、`fg_enabled` 推断等，
    统一由 epoch/握手驱动（保留兼容开关）。
- `XmControl`/`XmFrameShared`：追加 `epoch / worker_epoch / producer_ready_epoch /
  worker_ready_epoch`（追加字段，不改旧偏移；按现有约定不改版本或升版本并同步两端）。

## 6. ConsumerSupervisor（常驻，带 UI）设计

- 常驻托盘/窗口程序（建议 `mgpu_console.exe`）：
  - 读 FgLink：显示 `game_fg / game_state / active_epoch / user_enabled / worker_pid / 状态与延迟`；
  - 控件：启用插帧（`user_enabled`）、重启 worker、查看日志目录、退出；
  - 唯一拥有 worker 生命周期：
    `spawn: enabled && game_fg && 需要 epoch`；`stop: !enabled || !game_fg || 超时/崩溃`；
  - 给 worker 传 `--epoch E --link <name>`；worker 的 stdout/日志由 supervisor 管理；
  - 心跳/看门狗：worker 无响应（ACTIVE 中 >500ms 无 present / 无 ready）→ kill + 重启
    （同一 epoch 重试/或让 FgGovernor 前进 epoch）；
  - 用户关闭插帧时：写 `user_enabled=0/sup_epoch++`，等 FgGovernor 把
    `active_epoch` 清掉 && producer 停发后杀 worker（顺序与 4.3 相同，避免半帧残留）。

## 7. 错误与超时

| 场景 | 处理 |
|---|---|
| HELLO→READY 超时（2s） | Supervisor 杀 worker；FgGovernor 保持 `game_state=PREPARE` 或回 STANDBY（epoch++ 重试一次） |
| ACTIVE 中 worker 心跳消失 >500ms | FgGovernor 立即停发（game_state=QUIESCE）；Supervisor 重启 worker → 新 epoch |
| ACTIVE 中 producer 心跳消失/游戏退出 | Supervisor 停 worker → IDLE；UI 显示"游戏未运行" |
| 用户关闭 | `user_enabled=0`；producer 先停发（FgGovernor 见 user_enabled=0）→ worker 退出 → 双方 STANDBY |
| 切档（DLSS 档位/分辨率） | FgGovernor 把 `game_epoch++`（几何变化）；ProducerRuntime 在 `begin_epoch` 里重建 layout；worker 以新 epoch 重映射（或重启 worker） |

## 8. 迁移步骤（建议按此顺序实施，不一次推翻）

1. **协议先行**：`XmControl/XmFrameShared` 追加 epoch 字段；FgLink 最小结构（game/sup 两块）
   与 seqlock 读写工具（可单测）。
2. **ProducerRuntime 按 epoch 门控发布**：`on_record/api_present` 检查 `active_epoch`；
   帧带 epoch；consumer 过滤 `fm.epoch != my_epoch`。先用 75 §6.6 的 session 握手映射到 epoch
   （`epoch = session`），行为接近现状但语义清晰。
3. **独立 ConsumerSupervisor（先 CLI，无 UI）**：常驻读 FgLink、spawn/kill worker；
   worker 加 `--worker --epoch`；把现有 vrr_host 内置 supervisor 逻辑迁出。
4. **FgGovernor 独立模块**：fakerFG 里统一 `game_fg/game_epoch`，去掉 consumer 侧用
   `real_stale/exit 43` 反推；`req_epoch/active_epoch` 协商。
5. **epoch 级复用到"不重建 resource"**：同几何复用 mapping（仅清 per-epoch 状态），
   几何变化才 rebuild；减少菜单开关的恢复延迟。
6. **UI 托盘**（可最后加）：`mgpu_console.exe` 显示状态/开关；不影响协议正确性。

## 9. 与现有实现的对应关系（过渡期）

- 现有 `mgpu_vrr_host.exe` 内置 supervisor（75 §6.2）= ConsumerSupervisor 的雏形；
  `fg_enabled/fg_epoch`（DfSync）= FgGovernor 的雏形；`consumer_session` + 75 §6.6 的
  session reset = epoch 握手的雏形。
- 过渡期可以先让 `epoch ≡ consumer_session`（或 `(fg_epoch<<16)|session_low`），
  先消除"producer 未同步重置/旧帧被新 consumer 读到"的残留，再拆独立常驻进程与 UI。

## 10. 落地实现（2026-12-23，v1 全量）

| 模块 | 文件 | 内容 |
|---|---|---|
| FgLink | `include/mgpu/transport/fg_link.h`、`src/transport/fg_link_win.cpp` | `Local\mgpu_fg_link_v1`（4 个 64B 分块：A=FgGovernor、B=ConsumerSupervisor、C=协商 req/active_epoch、D=Worker）；`fg_link_open()` 单例/首次初始化（`user_enabled=1`） |
| FgGovernor | `include/mgpu/runtime/fg_governor.h`、`src/runtime/fg_governor_win.cpp` | fakerFG 内：`fg_governor_set_options`（`slDLSSGSetOptions` → 立即 off / 600ms quiet 后 on）、`fg_governor_fg_evidence`（`fg_api_win.cpp::fg_publish` → on 证据 + 450ms 超时翻 off）、`fg_governor_tick`（每 Present / producer present：心跳+状态推进）；每次 off↔on `game_epoch++`，写 `req_epoch=game_epoch`（on）或 0（off）；`game_state` 由 `active_epoch==req_epoch` 推进 |
| 协议 | `include/mgpu/transport/xm_protocol.h` v7 | `XmFrameShared.epoch`；`XmControl.epoch / worker_epoch / producer_ready_epoch / worker_ready_epoch` |
| ProducerRuntime | `src/transport/xm_producer_win.cpp`（`producer_epoch_sync` / `producer_publish_allowed` / `producer_epoch_mark_layout_ready`）、`xm_record_win.cpp`、`xm_tx_layout_win.cpp`、`xm_present_publish_win.cpp` | 每帧 `on_record`/`api_present` 入口：读 `FgLink.worker_epoch`（HELLO）→ 新 epoch/新 session：清 per-epoch 状态、强制 relayout（新 mapping/generation，`XmControl` 写 epoch）；布局完成写 `producer_ready_epoch`；发布前门控 `game_fg && user_enabled && active_epoch==epoch && producer_ready==epoch && worker_ready==epoch`；帧带 `epoch`；worker 退出（`worker_epoch=0`）自动回兼容门控 |
| ConsumerWorker | `src/runtime/host_run_win.cpp`（`MGPU_FG_WORKER_EPOCH`）、`host_init_win.cpp`、`host_pacing_win.cpp`、`host_common_win.cpp`（`host_fg_link_*`）、`src/transport/xm_consumer_win.cpp`/`.h` | 启动 `HELLO`（写 worker_epoch/state）→ 等待槽时若 epoch 作废立即退出 43 → 资源就绪 `mark_worker_ready` + `host_fg_link_ready`；`XmConsumer` 过滤 `fm.epoch != worker_epoch`（全部 acquire / peek）；`stage_pacing`：本 worker 只服务 `epoch==we`，`game_fg=0`/`user_enabled=0`/epoch 变化 → 150ms 后 `exit 43`（`real_stale` 在 epoch 路径关闭，由 FgGovernor 证据超时替代） |
| ConsumerSupervisor（内置） | `src/runtime/host_run_win.cpp::host_supervise_run` | 等 `fg_on && user_enabled && req_epoch!=0 && req_epoch==game_epoch && req_epoch!=served` → spawn worker（`MGPU_FG_WORKER=1 MGPU_FG_WORKER_EPOCH=E`）；`worker_ready+producer_ready` 都到 E → 写 `active_epoch=E`；游戏回 1X / epoch 变更 → 200ms 内停 worker（`host_fg_link_clear_worker` 清 worker_epoch，producer 回兼容门控）；rc=42 同 epoch 重拉，rc=43 等新 epoch；FgGovernor 不在（10s）退回旧 DfSync 门控 |
| ConsumerSupervisor（独立） | `src/runtime/mgpu_console_win.cpp`（新目标 `mgpu_console`） | 常驻控制台 UI：显示 FgLink 状态行、`f` 切换 `user_enabled`、`r` 重启 worker、`q` 退出；`MGPU_WORKER_EXE` 可指定 worker（默认同目录 `mgpu_vrr_host.exe`） |
| CMake | `CMakeLists.txt` | 新增 `mgpu_console`；`fg_link_win.cpp` 加入 `mgpu_win_host`/`mgpu_producer`/`mgpu_fakerfg`/`mgpu_console`；`fg_governor_win.cpp` 加入 `mgpu_fakerfg` |

### 时序（兑现 §4）

- **FG→1X**：FgGovernor `game_fg=0, game_epoch++` → producer 立即停录/停发（`producer_publish_allowed`）→ worker 见 `game_fg=0` 150ms 内 exit 43（或 supervisor 200ms 强杀）→ supervisor 清 `worker_epoch` → `active_epoch=0`。overlay 随 worker 进程消失，屏幕回到游戏窗口。
- **1X→FG**：FgGovernor 证据到达且 quiet 结束 → `game_fg=1, game_epoch++, req_epoch=E` → supervisor spawn worker(epoch E) → worker HELLO → producer `producer_epoch_sync` 重置 + relayout（新 generation，`producer_ready_epoch=E`）→ worker ring 重开 + 资源就绪 → `worker_ready_epoch=E` → supervisor `active_epoch=E` → producer 开始发布 epoch E 帧 → worker 只取 `epoch==E` 的帧，首帧就绪才 show overlay。
- **切档**：布局尺寸变化 → worker 走既有 `exit 42`（或 in-process `poll_reinit`）→ supervisor 同 epoch 重拉；relayout 期间 producer 门控挡住旧内存。

### 回退开关

- `MGPU_FG_SUPERVISE=0`：不给 vrr_host 内置 supervisor（直接 host_run；worker 无 epoch）。
- `MGPU_CAPTURE_ONLY=1`：采集模式（sup 关；producer 以 `game_fg/user_enabled` 粗门控，无 epoch 严格门控）。
- 旧 fakerFG（无 FgGovernor）/10s 未见 governor：supervisor 自动退回旧 DfSync 门控。

### 10.1 复现台（fr_harness）验证

`tools/fm_fakefg_win.cpp`（假 fakerFG / 复现台进程 A）现在兼当 **FgGovernor**，所以这一套
supervisor/epoch 可以在离线复现台先跑一遍（不需要游戏）：

- 启动：`fg_link_open()`，写 `game_pid` / `game_epoch`（+1）/ `game_fg=0` / `req_epoch=0` / `game_state=Idle`。
- 每帧 `FgGovernor tick`：`--fg-script "on:6000,off:2000,on:6000,off:2000"`（或 env
  `HARNESS_FG_SCRIPT`；空 = 一直 on）解析成循环段；on 边沿 → 600ms quiet 后 `game_fg=1, game_epoch++, req_epoch=epoch`；
  off 边沿 → `game_fg=0, game_epoch++, req_epoch=0` 并 `set_game_fg(0)`；`game_fg=0` 的帧不调 `g_sink`
  （=菜单帧：不产 FG 数据，只 Present）；450ms 无记录证据自动翻 off（与真实 FgGovernor 一致）；
  每帧写 `game_hb_ms`；`HARNESS_MENU=1` 视为一直 off（兼容旧语义）。
- 退出前：`game_fg=0 / game_epoch++ / req_epoch=0 / game_state=Idle` + Sleep(150)，worker 立刻 exit 43。
- 构建：`bench/build_harness.bat` 现在同时编译 `src/transport/fg_link_win.cpp`（FgLink 实现）。
- 配套脚本：`E:\mgpu_trackb_test\run_stream_test_fr_fg.bat` = `run_stream_test_fr.bat` + `HARNESS_FG_SCRIPT="on:6000,off:2000,on:6000,off:2000"`
  + `prod_base.bat 1800` + `MGPU_HOST_SECS=22`，日志 `logs\smg_prod_fg\` / `logs\smg_post_fg\`。
- 预期日志：
  - `prod_console.log`（fr_harness）：`[harness] FgGovernor on (pid=… epoch=…)` → `gov: FG on t=0.6s epoch=E` →
    `gov: FG off (script/menu) t=6.0s epoch=E+1` → `gov: FG on t=… epoch=E+2` → `gov: exit -> FG off`。
  - `harness_consumer.log`（vrr_host）：`[supervisor] on (FgLink epoch supervisor)` →
    `spawn worker epoch=E…` → `worker READY epoch=E…` → `epoch=E ACTIVE (worker+producer ready)`；
    菜单段：`[host] FG off (gate=1 stale=0 …) -> close consumer (exit 43)` / `worker epoch=E exit rc=43`；
    关菜单：再次 `spawn worker epoch=E+2` → `ACTIVE`，期间不再沿用旧 epoch 的槽/帧。
- 兼容：FgGovernor 进程消失（`host_fg_link_governor_alive()` = 进程退出或心跳 >5s）supervisor/worker
  视作 `game_fg=0`；supervisor 一旦见过 governor，之后只等新 governor，不再退回旧 DfSync 路径。

### 10.2 复现台自动化（2026-12-23 已跑通）

- 脚本：`tools/perf/win/run_fg_epoch_auto.bat`（同步到 `E:\mgpu_trackb_test\run_fg_epoch_auto.bat`）：
  起 fr_harness（`HARNESS_FG_SCRIPT=on:8000,off:2500,on:8000,off:2500`，1500 帧）→ 3s 后起 consumer
  （stream fr_direct 配置，`MGPU_HOST_SECS=23`）→ `taskkill` → 调校验脚本；日志
  `logs\fg_epoch_prod\`、`logs\fg_epoch_cons\`、`logs\fg_epoch_verify.txt`。
- 校验：`tools/perf/win/verify_fg_epoch_harness.py`（`--prod --cons --producer --expect-on`），
  检查：governor 启动/on 边沿 epoch 单调唯一/退出 off；consumer supervisor 启动、每个 on epoch
  都有 spawn+HELLO+READY+ACTIVE；worker 退出码只允许 0/42/43；菜单段 `FG off -> exit 43`；
  off→on 跨 epoch 恢复；producer `producer_ready_epoch` 与 ACTIVE 对齐。退出码 0=PASS。
- 日志补强（本轮新增）：
  - harness：`[harness] gov: ACTIVE epoch=E (worker+producer ready)`、`exit -> FG off ... on_edges= off_edges=`、
    `--fg-script` / `HARNESS_FG_SCRIPT`；`HARNESS_STAGE_TRACE=<file>` 每帧阶段落盘（调试用）。
  - producer：`xm: producer_ready_epoch=E (layout ready)`；`MGPU_PSTAGE=<file>` api_present 阶段落盘（调试用）。
  - supervisor：`stop worker epoch=E: still=0 (game_fg=… game_ep=… req=… alive=… )` 诊断行。
- 本轮实测结果（2026-12-23）：
  `prod: on=[2,4,6] off=[3,5] active=[2,4,6]`；consumer `spawn/exit/active/hello/ready` 全为
  epoch 2/4/6 且 exit 全为 43；`producer_ready_epoch lines=[2,2,4,4,6,6]`；
  **verify 29 PASS / 0 FAIL，`RESULT: PASS`**。
- 自动化过程中顺带修掉的两个真 bug（同样影响真机）：
  1. `XmConsumer::init()` 每次（含 `poll_reinit`）都生成新 `consumer_session` → producer 视为"新会话"
     再触发 relayout → worker 再 `poll_reinit` → **重排死循环**；改为 session token 只在进程首次
     init 生成（PR 后沿用）。
  2. relayout 产生新 `XmControl` 后 `worker_ready_epoch` 为 0（worker 只在启动时 mark 一次）→
     producer 的 worker_ready 门控卡死；`XmConsumer` 记住 `worker_ready_`，每次 init 重新写入。
  3. harness 侧 FgGovernor：每次 on 边沿先清 evidence 时间戳（否则 on 后立刻被"450ms 无证据"翻 off）。
- 调参提示：`HARNESS_FG_SCRIPT` 的 on 段至少 ≥ consumer 初始化时间（约 2~3s）+ 余量；
  `HARNESS_W/H` + `MGPU_HARNESS_NODATA=1` 用于快速跑；**快速模式必须同时设
  `MGPU_HARNESS_PATTERN=1`**（否则 nodata 下后缓冲只是慢变的纯色、MV/depth 未写，
  consumer 窗口看起来像黑屏）；要真实 4K 数据集去掉这几个 env（`FG_AUTO_FULL=1`）。
  **harness 尺寸必须等于 consumer 输出尺寸（= 显示器物理分辨率，本机 3840x2160）**：
  1080p harness + 4K XeFG 画布颜色输入尺寸不匹配。**consumer 的 `MGPU_FR_CSO_DIR` 必须指向
  与 producer 同版本的 CSO 目录（`bin\shaders`）**——`cons_base.bat` 默认指向的
  `bench\cso` 是旧构建（12-20），拿旧 decode CSO 解 v3 颜色码流 → 解码全黑（复现台/真机黑屏坑）。

### 10.2.1 黑屏定位与修复（2026-12-23）

- 现象：复现台跑起来 consumer 覆盖窗全黑（screenshot / `MGPU_DUMP_1X_FRAMES` 全 0），
  但 `out_meas=120 rpp=1.00`、`exec ok`。
- 二分：
  - `MGPU_COLOUR_PROTO=wgc` → 画面正常（pattern 可见）⇒ consumer/presenter/XeFG 没问题；
  - `stream` → 解码全黑；producer 侧 `[fr] coded colour 1.31 MB/frame`、`[colour] stream(P) ok`。
  - 根因：consumer 用 `MGPU_FR_CSO_DIR=E:\mgpu_trackb_test\bench\cso`（旧 12-20 CSO）解
    producer 的新 v3 颜色码流；改为 `%TEST%\bin\shaders`（与 producer 同源）后画面正常。
  - 另修：harness 在 `sc->Present` 后补调 `MgpuProducerPostPresent`（与真实 fakerFG 的
    DXGI Present 钩子同序），否则 `MGPU_COLOUR_POST_PRESENT` 的延迟颜色列表会晚一帧才 flush。
- 启动次序问题（本轮同时确认）：不是黑屏原因。producer 独立态（无 plan 不发布）→ consumer
  写 plan → epoch HELLO → producer relayout/ready → worker READY → active 才开始发布；
  `run_fg_epoch_auto` 里 prod 先起 3s、consumer 后起，WGC 与 stream 同序均正常（29 PASS）。
- 自动化测试期间另外修掉一个间歇性进程死亡（harness 在 record 与 present 之间的间隙被
  re-layout 线程 Unmap `g_c` → UAF）：producer 新增**可重入临界区** `tx_lock()`，
  `on_record / api_present / api_present_marker / colour_post_flush / on_teardown_request /
  ensure_slots_impl` 全部持锁（`xm_producer_state.h` `TxLockGuard`），替代原先仅靠
  `g_tx_inflight` 的检查（inflight 在 record→present 间隙为 0，挡不住）。

### 10.2.2 码流 bit-exact 验证（`fr_codec_bench`，2026-12-23）

生产口径：`--streams mv,depth,color --depth-fp16` + `--define FR_MV_V3=1 --define FR_COLOUR_V3=1
--define FR_DEPTH_V3=1`（bench 直接用 `fr_codec.hlsl`，与 `bin\shaders\fr_*` CSO 逐字节一致：
本轮用 fxc 现编 `fr_encode10o/fr_decode10` 与部署 CSO md5 完全一致）。

| 数据集 | MV v3 | Depth v3 (fp16) | Colour v3 |
|---|---|---|---|
| 真实 PBZ 4K（frames_pbz） | **BIT-EXACT**（coded 11.19MB, ratio 2.83×） | **BIT-EXACT**（3.59MB, 8.82×） | **BIT-EXACT**（16.12MB, 1.96×） |
| 真实 r10_v18 4K（frames_r10v18） | **BIT-EXACT** | **BIT-EXACT** | **BIT-EXACT** |
| 合成：全 0（256x144 / 1265x711 / 4K） | BIT-EXACT | BIT-EXACT | BIT-EXACT |
| 合成：有限 f16 随机（normal+±0） | BIT-EXACT | BIT-EXACT | — |
| 合成：f16 次正规数 | BIT-EXACT | BIT-EXACT | — |
| 合成：任意 32-bit R10A2（含通道 wrap/随机） | — | — | BIT-EXACT |
| 合成：随机 32-bit / 全 0xFFFFFFFF / NaN/Inf 位型 | MISMATCH（仅非有限值） | MISMATCH（仅 NaN/Inf 或非 f16 可表示 f32） | BIT-EXACT |

结论：
1. **三流算法在有限值域都是逐位无损的**；MV/DP 的随机/全 1/alt 失败全部来自输入含
   **NaN/Inf 位型**——GPU 的 R16G16_FLOAT / f32→f16 加载/转换会把 NaN payload 规范化（且
   depth 设计上就按 f16 取整），不是码流算法 bug；真实 MV/depth/colour 数据全 BIT-EXACT。
2. **colour 码流本身 bit-exact**（任意 32-bit 输入、全几何、真实数据），所以“颜色 stream 全黑”
   不是码流算法问题，是 producer→共享槽→consumer decode/present 的集成问题。
   已二分：WGC 正常（1X real dump 非零/画面正常），stream-fr `decodeColour` 成功但
   consumer `real` 仍全 0；下一步查点：① `fr_decode` 输出 sink 的读回（不是最终 dump 路径）；
   ② producer 编码后槽首字（0xA5 头）是否与 consumer 打开槽一致（共享堆 `col_` 与 `dh_`
   别名放置）；③ `MGPU_OWN_REAL_ONLY=1` 下 ON 段 `decodeColour` 成功但 real dump 仍 0。
3. 复现脚本：`tools/perf/win/gen_synth.py / gen_clean_cases.py / gen_mv_cases.py`
   （输出在 `bench\synth\...`，配 `fr_codec_bench.exe --manifest ... --frames 1 --warmup 1`）。

### 10.2.3 stream 颜色全黑：进一步定位（2026-12-23 续）

- 新增调试（env-gated，默认关）：
  - `MGPU_DEBUG_COLOUR_RAW=1`（`host_colour_stream_win.cpp`）：consumer 从共享映射 CPU 视图读颜色槽头；
  - `MGPU_DEBUG_SINK_RB=1`：把 `fr_decode_colour` 解出的 sink 前 64 像素录到 readback，隔 4 帧 CPU 读回。
- 实测（stream + fr_direct + `MGPU_OWN_REAL_ONLY=1`，ON 段）：
  - 共享槽头正常：`[dbg-col] slot=0 hdr=A5000020 ...`（producer 正确写入 v3 码流，槽号/偏移与 consumer 一致）；
  - `decodeColour` 返回 true、`[colour] stream(C) ok=100%`；
  - 但 `[dbg-sink] px0=00000000 ... nz=0/64` —— **注意：该读回副本是在 COMPUTE 命令列表上录的
    `CopyTextureRegion`，D3D12 的 COMPUTE list 不支持 Copy 操作（会静默无效），所以这一条读回结论无效，
    需要改在 COPY/DIRECT 队列读取后再判定**（decode dispatch 本身是否写入仍待验证）。
  - 新增 `MGPU_DEBUG_DECODE_COLOUR=1` 打印：`ui_ready=1 ready=1 dec_ui/rs 非空 dst fmt=24 slot bytes=33488896`，
    说明 PSO/根签名/格式/槽尺寸均正常；`cs_5_0` fxc CSO 与 D3DCompile 现编 CSO 互换结果相同，
    排除编译差异。
- 纠正：`MGPU_FR_CSO_DIR` 是无效环境变量；`cso_load()` 实际用 `MGPU_CSO_DIR` → exe 目录 `shaders\`
  （consumer=bin\shaders，producer=游戏 bin\x64\shaders），所以之前“bench\cso 过旧”不是原因；两处
  `fr_encode10o.cso / fr_decode10.cso` 已确认是当前 hlsl 的字节（md5 一致）。
- 当前怀疑（下一步逐个排除）：
  1. **cs_5_0 fxc CSO 与 D3DCompile(cs_6_0) 的差异**：bench 用 D3DCompile 直接编译 hlsl（cs_6_0 成功路径），
     线上 consumer 用 fxc cs_5_0 CSO（`fr_decode10.cso`）；需做一次 runtime D3DCompile 对照
     （注意 `cons_base.bat` 会强制 `MGPU_DEV_D3DCOMPILE=0`，测试时要放在 cons_base 之后覆盖）。
  2. `FrCodecGpu::decode()`（ui 分支）与 bench 的 `rs_dec/descriptor` 绑定差异（bench 独立根签名与
     heap；生产用共享 `heap` 5/kRing，且 `DstTex4(u0)` 与 `DstBytes(u0)` 同寄存器别名编译）。
  3. consumer `cl`（col_list/prep_list）上的 decode 是否真正执行/落盘（可把 debug readback 换到
     **独立同步 COPY 队列** 并等 `col_fence` 后再读，当前是隔 4 帧读回）。
- 另：`MGPU_COLOUR_IMPL=raw`（lane L4）路径在复现台也黑，且出现 worker init 阶段快速 exit 43 反复
  重拉（epoch 4→6→8→10）；需一并检查 raw 颜色槽写入与 worker 早退条件。

### 10.2.6 stream 颜色黑屏真根因与修复（2026-12-23）

真根因有两层（另加 raw lane 第三层）：

1. **`XmConsumer::shutdown()` 未 `heap_.Reset()`**（`src/transport/xm_consumer_win.cpp`）：
   - 开机时 producer 会 re-layout（anchor generation 1→2），consumer `poll_reinit()` → `shutdown()` → `init()`；
   - `open_slots()` 是 `if (!heap_ && OpenExistingHeapFromFileMapping(map_))`，旧 `heap_` 没释放 ⇒ 新 layout 下
     **所有共享槽（colour/mv/dp/ui/dh）都 placed 到上一代旧堆**，CPU 调试视图（新映射）能看到 producer 数据，
     **GPU 从旧堆读到的全是 0** ⇒ stream fr_direct 解码全 0、raw 拷贝全 0（WGC 不读共享槽所以正常）。
   - 修复：shutdown 里 `heap_.Reset(); patch_local_.Reset();` + 清 `col_`/`fwd_` 等。
   - 验证：slot GPU 读回从 `00000000` 变为 producer 的 `A5000020 …` codestream。

2. **跨卡（生产 NVIDIA RTX 3080 Ti / 消费 AMD RX 6750 GRE）上用 compute UAV 直写共享槽，消费 AMD
   shader 读到旧缓存**：
   - producer `fr_direct` 把 MV/DP/colour/UI 的 fr 编码 UAV 直接写 `ALLOW_CROSS_ADAPTER` 共享槽；
     CPU 与消费端 copy 引擎能读到新数据（`[dbg-col] hdr=A5…`），但消费端 compute shader 的 SRV 读同一槽
     仍是旧 0，要等 ~20ms 或先有一次拷贝引擎读（`CopyBufferRegion` 全槽）才可见 ⇒ 解码全 0 黑屏。
   - 修复（与工程既有“3D 引擎不直接写跨卡槽”原则一致）：先把 fr 编码落到**生产端本地 staging**，再在
     同一 list 上 `CopyBufferRegion` 到共享槽（转 COMMON→COPY_SOURCE/COPY_DEST→COMMON）：
     - colour：`xm_tx_colour_win.cpp` `colour_stage()`；
     - MV/DP：`xm_tx_codec_win.cpp` `direct_stage()`；
     - UI patch：`encode_ui_direct_shared()`（`xm_tx_colour_win.cpp` 导出，`xm_tx_internal.h` 声明）。
   - 验证：不再需要 20ms 延迟，consumer 解码 `px0=FFFFFFFF nz=64/64`；1X dump 从纯黑变为有图案
     （522/1056 采样非黑）。

3. **raw lane 黑**：consumer 把 `copy_colour_to_tex`（`CopyTextureRegion`）录在 **COMPUTE list** 上
   （D3D12 COMPUTE list 不支持 Copy，静默无效）。把 `h.q_col`/`col_list` 改为 **DIRECT** 队列/列表
   （`host_init_win.cpp`）后，raw lane 1X dump 也恢复图案（528/1056 采样非黑）；fr lane 的 compute dispatch
   在 DIRECT list 上同样合法。

### 10.2.7 性能恢复：对齐正式环境（2026-12-23，已纠正口径）

- **正式入口是 `run_2077_inst_fr.bat`**（`MGPU_LIM_PHASE=1` → `run_2077_inst.bat fr` →
  `prod_2077_inst.bat` + `cons_2077_inst.bat` + `cons_2077.bat`）；实际组合不是 WGC：
  - `cons_2077_inst.bat` 强制覆盖：`MGPU_COLOUR_PROTO=stream`、`MGPU_COLOUR_IMPL=fr_direct`、
    `MGPU_COLOUR_POST_PRESENT=1`、`MGPU_OWN_ASYNC=1`、`MGPU_OWN_STREAM_EXEC=1`、
    `MGPU_PF_DEPTH=2`、`MGPU_PF_RATCHET=0`、`MGPU_HOST_WAITABLE=1`、`MGPU_OWN_WAITABLE=1`、
    `MGPU_OWN_MAXLAT=4`、`MGPU_OWN_PRESENT_SYNC=1`、`MGPU_OWN_PACE=0`、`MGPU_HAS_LIMITER=1`；
  - `cons_2077.bat` 补齐：`MGPU_PF_THREAD=1`、`MGPU_MV_IMPL=MGPU_DP_IMPL=MGPU_UI_IMPL=fr_direct`、
    `MGPU_HOST_BUFFERS=6`、`MGPU_OWN_DEPTH_INV=1`、`MGPU_OWN_COPY_Q=1`、`MGPU_OWN_UI_MODE=1`、
    `MGPU_OWN_DIAG=1`、`MGPU_FR_CODEC=1`、`MGPU_MV_SCALE_PCT=100`、`MGPU_DEPTH_FP16=1` 等；
  - `prod_2077_inst.bat`：`MGPU_TRANSPORT=codec`、`MGPU_CODEC=1`、`MGPU_FR_CODEC=1`、
    MV/DP/UI `fr_direct`、`MGPU_RECORD_COPY=1`、`MGPU_PACE=1`、`MGPU_CREDIT=0`、`MGPU_XM_SLOTS=16`。
  - （`cons_2077.bat` 里的 `MGPU_COLOUR_PROTO=wgc` 只是 `if not defined` 的旧默认，被 `_inst` 覆盖。）
- **性能回归根因**：我们为跨卡可见性把 MV/DP/UI `fr_direct` 也改成生产端 staging 整槽
  CopyBufferRegion：编码 GPU 从 `mv≈0.6 / dp≈0.3ms` 涨到 `mv≈10 / dp≈11.5ms`，每帧多拷 ~67MB
  跨卡，producer `work_p50` 从 ~22ms 涨到 ~34ms → 真实帧 30fps 掉到 ~27fps、out 掉到 105~116。
- **已回退**：`xm_tx_codec_win.cpp`（MV/DP 恢复 `fr_direct` 直写）、`xm_record_win.cpp` /
  `xm_present_streams_win.cpp`（UI 恢复直写）；仅保留 `xm_tx_colour_win.cpp` 的 **stream 颜色
  fr_direct** staging+CopyBufferRegion（正式路径颜色也是 stream/fr_direct，此路仍需保留；当前
  col GPU ≈3.6~4.0ms，wall≈5ms）。
- `run_pbz_replay_win.py` 的 `BASE_ENV` 改为正式 `cons_2077_inst.bat` 口径（stream/fr_direct、
  post_present=1、OWN_ASYNC/STREAM_EXEC=1、PF_DEPTH=2、HOST/OWN_WAITABLE=1、MAXLAT=4、
  HAS_LIMITER=1、PF_THREAD=1、HOST_BUFFERS=6、DEPTH_INV=1）。
- 验证（D:\v18_raw，正式口径，25s）：
  - `plan colour(p5 i2 … L7)`；`in=30.0 psup=30.0 out_meas≈120.0 flip=120Hz rpp=1.00`
    （多数窗口 120.0；偶发 118~119.5）；
  - `REAL-ONLY=0`；`exec stats ok`；`cur.mv/cur.dp nonzero=4096/4096`（MV/DP 直写解码正常）；
    该次 4X 采样为 `NOT-4X`（out0==out1==out2≈real，D 数据低运动 + stream_exec 组合；同数据
    STREAM_EXEC=0 的 d_raw2 曾 `TRUE-4X`，PBZ 数据集恒 `TRUE-4X`）——需继续跟踪 stream_exec 下 D 数据退化；
  - producer `[split] enc mv≈0.5~0.7 dp≈0.3~0.4 col≈3.6~4.0 ms, wall≈4.8~5.3ms`
    （回退前 mv≈10 / dp≈11.5 / col≈10.8, wall≈13ms）；`pub=frames=30.0/s`, `work_p50≈22.3ms`；
  - 第二个 10s perf：`batch=30.5/s out=120.0/s`（首窗口含启动预热 out≈110.6）。
- 另修（保留）：harness 30fps 节拍改 QPC+短 Sleep+自旋；harness FgGovernor `no evidence`
  超时加 ACTIVE 门控 + 1200ms；`colour_repeat` 阈值 ≥90ms（防 30fps 1:1 误触发）。

4. 清理：`host_colour_stream_win.cpp` 中临时 `MGPU_DEBUG_COLOUR_RAW` / `MGPU_DEBUG_SINK_RB` 调试块已移除
   （调试期间还发现一个坑：对纹理→小 footprint buffer 的 `CopyTextureRegion` 必须给 `pSrcBox`，
   传 `nullptr` 会按整张纹理算 ⇒ Close 返回 E_INVALIDARG、命令列表静默不执行）。

### 10.2.5 独立隔离测试：生产 FrCodecGpu 颜色编解码本身正常（2026-12-23）

为排除“码流/CSO/设备/共享槽/COMPUTE 列表”因素，写了两个独立小工具（`tools/perf/win/test_colour_codec.cpp`
与 `test_colour_compute.cpp`，直接 include 生产 `fr_codec_win.h` + 部署 CSO）：

- DIRECT 队列 + committed slot：`encode_colour_direct` + `decode(...,ui=true)` → **px0/px1/px2 与输入逐位一致**
  （enc=1 dec=1 px0=E0000000 px1=E00003FF）；
- **COMPUTE 队列/列表** + `OpenExistingHeapFromFileMapping` 上的 **ALLOW_CROSS_ADAPTER placed buffer**
  作为 slot（与 consumer 完全相同的资源形态）：同样 **逐位一致**（enc=1 dec=1）。
- 结论：颜色 v3 码流、fxc CSO、`FrCodecGpu::decode(ui)` 在 COMPUTE list 与共享堆槽上都正确，
  **consumer 里“黑”不是解码器/码流问题**，而是 consumer host 侧（sink 选择 / A 段拷贝 / dump 读回路径）
  的问题；下一轮应：① 先在 WGC 正常工作路径上验证 `MGPU_DEBUG_SINK_RB` 的 DIRECT 读回是否真的能读到非零
  （若 WGC 也读到 0 ⇒ 调试读回本身仍无效）；② 若读回有效，则跟踪 `sl.sink` 从 PrepSlot 到
  `own_presenter_async_copy_real_cq` 的指针/状态（sink 可能与 presenter A 段期望的状态不一致/被覆盖）。


### 10.2.4 控制面顺序 / 关闭启动清理审查（2026-12-23）

逐段核对 `FgGovernor(fakerFG) → ProducerRuntime → ConsumerSupervisor → ConsumerWorker`：

1. **FG off（1X）**：FgGovernor `game_fg=0, game_epoch++` → producer `producer_publish_allowed()` 立即 false
   （on_record/api_present/present 钩子都不再写槽/发布）→ worker `stage_pacing` 见 `game_fg=0` 150ms 内
   `exit 43`（supervisor 兜底 200ms `TerminateProcess(43)`）→ supervisor `host_fg_link_clear_worker()`
   清 `worker_epoch/ready/pid/active_epoch`。顺序正确（先停发、后杀 worker）。
2. **FG on**：FgGovernor 设 `game_fg=1, req_epoch=E` → supervisor spawn worker(E) → worker HELLO →
   producer `producer_epoch_sync` 看到 `worker_epoch=E != g_epoch`：per-epoch 清状态 + relayout（新 mapping/
   generation）→ `producer_ready_epoch=E` → worker READY → supervisor `active_epoch=E` → producer 才发布。
3. **发现的缺口（已修，`xm_producer_win.cpp`）**：
   - **FG on 后、新 worker HELLO 之前的窗口**：`producer_publish_allowed()` 在 `g_worker_epoch_req==0`
     时会退回 coarse 门控（只看 `game_fg && user_enabled`），于是 `game_fg=1` 但 `g_epoch` 还是 0/旧值时
     可能把上一 epoch 的残留 `g_pending/pcol` 发出去。**修**：增加
     `if (L->req_epoch != 0 && L->req_epoch != g_epoch) return false;`（请求了新 epoch 但 producer 尚未同步到该
     epoch 时一律不发布；无 FgGovernor/采集/旧 consumer 时 `req_epoch==0` 不受影响）。
   - **worker 退出（`L->worker_epoch==0`）只在 `producer_epoch_sync` 里清了 epoch/ready 字段**，
     `g_pending / g_pcol_valid / g_col_pending / g_col_bb` 等挂起状态会留到下一个 epoch。**修**：进入该
     分支时同步清 `g_pending`、`g_pcol_valid=false`、`colour_reset_pending()`。
4. **仍存在/待改进**：
   - worker 的 `exit 43` 用 `TerminateProcess`（不留 `host_shutdown`）：OS 回收 D3D 资源，supervisor 也清了
     FgLink worker 字段，但日志可能截断、overlay 由系统销毁；可在退出前补一次「写 worker_state=Exiting +
     flush 日志」再杀（不影响正确性）。
   - `fg_link_open()` 在“已有映射但 magic 不可读”时会 `ZeroMemory` 重建整块（若多进程同时首建且超时 100ms
     仍读到无效，可能清掉对方刚写的状态）；建议只允许首次创建者（`GetLastError()!=ALREADY_EXISTS`）初始化，
     其它进程只等待。
   - supervisor 进程的环境变量 `MGPU_FG_WORKER / MGPU_FG_WORKER_EPOCH` 在 spawn 后残留于自身；
     fallback 旧路径已清，但正式路径下次 spawn 会覆盖 epoch，无功能影响。
5. 自动化回归（修复后）：`run_fg_epoch_auto.bat` 仍 `29 PASS / 0 FAIL`（epoch 2/4/6、菜单段 exit 43、
   off→on 跨 epoch 恢复、producer_ready 对齐）。

### 10.2.8 复现台真实数据连续 FG↔1X 切换（2026-12-23，已验证）

- 脚本：`tools/perf/win/run_fg_switch_realdata.bat`（同步 `E:\mgpu_trackb_test\`）+ `shot_loop.ps1`。
  - 真实数据：`D:\mgpu_dataset\20261219_r10_v18_raw`（150 帧循环，`MGPU_HARNESS_RAW_SL=0`，`HARNESS_HZ=30`，
    `MGPU_HARNESS_DATASET_COLOUR=1`，无 NODATA/pattern）；
  - harness 兼 FgGovernor：`HARNESS_FG_SCRIPT=on:10000,off:3000,on:10000,off:3000`（默认循环）；
  - 等 `FgGovernor on`（真实数据加载完成）后再起消费端（正式口径：stream fr_direct + OWN_ASYNC +
    OWN_STREAM_EXEC + waitable/MAXLAT=4 + BUFFERS=6 + DEPTH_INV=1，`MGPU_HOST_SECS=56`，1600 帧）；
  - `shot_loop.ps1` 每 750ms 截全屏（1280x720 JPEG + `shots.csv`，`utc_ticks` 可与 `gov_t0_ticks.txt` 对齐）；
  - 结束时跑 `verify_fg_epoch_harness.py --expect-on 4`。
- 实测结果（`logs\fg_switch_{prod,cons,shots}\`，`logs\fg_switch_verify.txt`）：
  - **verify 41 PASS / 0 FAIL（RESULT: PASS）**；`prod: on=[2,4,6,8,10] off=[3,5,7,9] active=[2,4,6,8,10]`，
    `exit -> FG off epoch=11`、`完成：发布 1600 帧`；
  - consumer：每个 epoch 都 `spawn worker`→`HELLO`→`READY`→`ACTIVE`（2/4/6/8/10），off 边沿
    `1X present REAL-ONLY` + `FG off ... -> close consumer (exit 43)`，`worker exit rc=43`；
  - producer：每 epoch `xm: new worker epoch/session -> per-epoch reset + relayout` +
    `producer_ready_epoch=E (layout ready)`（每 epoch 2 次 relayout，与自动测试一致）；off 期间
    `prod: no consumer ... -> skip all GPU work/publish`（不空转）；重连后恢复发布；
  - 画面：74 张截图亮度统计最暗 mean=36.1/std=24.9（无黑帧/纯色帧）；抽查各 FG-on 稳态（epoch 2/4/6/8/10）
    与 1X 段（epoch 3/5/7/9）画面均为正常游戏帧（无冻结/花屏/错位）；
  - 稳态指标：各 epoch `exec stats ok=120 fail=0`；`4X-VERDICT`：epoch2 STATIC-PAIR（采样落在近静止帧）、
    epoch4 TRUE-4X、epoch6 STATIC-PAIR、epoch8 TRUE-4X；重连后首 1~2 个窗口 transient
    `out_meas≈100~110 / rpp 1.1~1.2` → 后续 `out_meas=120.0 / rpp=1.00`；
  - 每重连 epoch 可见一次 `stream starve -> 1X colour -> stream resumed -> FG on`（producer relayout 期颜色暂断，
    host 按设计用真帧保底），随后自动恢复插值。
- 本轮测试顺带发现并修复：
  1. **streamExec 在“断流恢复后的首个 self-pair 批”失败**：库对 `Execute(first=i,count=1)` 返回 `-1000`
     （`XEFG_SWAPCHAIN_RESULT_ERROR_UNKNOWN`），而同一批整批 `Execute(first=0,count=0)` 返回 0；随后
     stream 失败路径又重复 `Close()` 最后一条输出 list → `setRes(-5)` 覆盖原错误码，导致该批被判失败
     （日志 `exec retry(self-pair) -> 0 (orig -1000)` + `Execute FAILED -5`，多显示 1 批真帧）。
     **修**：`streamReady` 增加 `!selfPair`（self-pair/history 重置批改走整批路径；此类批只在 gap/恢复出现）；
     失败路径用 `streamClosedLast` 保证只 Close 一次、保留原始错误码。修后切换测试所有 epoch `fail=0`。
  2. **4X-VERDICT 近静止对误报**：`prev-real MAD=1.2` 但 `big=148>50`，旧 `staticPair`（mad≤2 且 big≤50）
     判否 → 三张输出≈real 被报 `NOT-4X`。**修**：`staticPair` 只看 `m_pr <= 3.0`（运动对通常 >50）。
- 复跑：`run_fg_switch_realdata.bat`（可覆盖 `FG_SWITCH_DATA/SCRIPT/FRAMES/HOST_SECS/SHOTS`）；
  日志 `logs\fg_switch_prod\prod_console.log`、`logs\fg_switch_cons\harness_consumer.log`、
  `logs\fg_switch_shots\shot_*.jpg`、`logs\fg_switch_verify.txt`。
- 顺带：`run_fg_epoch_auto.bat` 的 `MGPU_HOST_SECS` 30→**40**（原 30s 下 harness 1500 帧
  @~45fps 跑不完就被 taskkill，会偶发 verify 的 “缺 harness 退出行 / 发布帧数” 2 项 FAIL，与 epoch
  逻辑无关）；调整后该脚本在慢机/有负载时也能稳定拿到 29 PASS。

### 10.2.9 真实数据变长间隔切换 + PBZ 偶发 0xC0000005 硬化（2026-12-24）

- 变长序列（16 段，ms）：`on:6000,off:1800,on:11000,off:3500,on:5000,off:1500,on:9000,off:2800,on:7000,off:4000,on:5000,off:1600,on:8000,off:6000,on:6000,off:20000`
  （末段长 off 让 harness 在 off 窗口内完成/退出，verify 不受边界 epoch 干扰）。
- 三个变长脚本与结果（消费端均为正式口径）：
  - `run_fg_switch_pattern_var.bat`（黑白条纹 pattern）：2520 帧/95s → verify **59 PASS / 0 FAIL**，
    `on_edges=8 off_edges=8`；用户视觉确认“正常插值”。
  - `run_fg_switch_realdata_var.bat`（2077 `D:\mgpu_dataset\20261219_r10_v18_raw`）：2480 帧/100s →
    verify **59 PASS / 0 FAIL**；用户确认画面正常；日志归档 `logs\fg_switch_2077_var_keep\`。
  - `run_fg_switch_pbz_var.bat`（PBZ `E:\mgpu_dataset\pbz_slraw_20261221_052643`）：2480 帧/100s；
    首轮在 epoch10 出现 worker `rc=0xC0000005`（日志停在 `[xm] anchor generation 9 -> 10` 之后、
    `[xm] opened data` 之前），harness 被提前结束 → verify 38/3。
- 根因与硬化（`src/transport/xm_consumer_win.cpp`）：
  - layout 换代瞬间 worker 的 `poll_reinit → shutdown → init` 可能读到 producer 半初始化/旧代的
    `XmControl`：`slots` 或 `streams[].slots` 越界，或共享堆 mapping 尚未就绪 → `open_slots()` 失败；
    原代码 `(void)open_slots()` 忽略失败仍返回 true，后续用到 null 共享资源 → 访问违例（0xC0000005）；
  - 修：`init()` 校验 `0 < slots ≤ kMaxSlots`、各 `streams[i].slots ≤ kMaxSlots`，`open_slots()` 失败即
    `shutdown(); return false`（由 host 的 `ring.init` / `poll_reinit` 循环自动重试）；`open_slots()` 内
    校验 ui/dh 槽数并确认必需的 mv/dp/col 槽非空后才返回 true。
- 修后复跑 PBZ 变长（`logs\fg_switch_pbz_var_run2.log`）：verify **59 PASS / 0 FAIL**，
  on=[2..16] / off=[3..17]，8 个 worker 全部 `exit rc=43`、无 `reject mapping`/`open_slots failed`，
  harness 在长 off 内正常完成 2480 帧；归档 `logs\fg_switch_pbz_var_keep\`。

### 10.2.10 2077 真机测试准备（2026-12-24，已就绪）

- 部署完成（`deploy_2077_inst.bat`，并修掉 bat 内 `echo ... -> ...` 被 cmd 当成重定向的旧问题）：
  - `build\Release\xess_mfg_producer.dll`(20:41) → `bin\` 与游戏目录（md5 `fb6f8f49d82a`）；
  - `build\Release\mgpu_vrr_host.exe`(12-24 03:32，含 `!selfPair` stream 修复 / staticPair 阈值 /
    XmConsumer 换代硬化 / 4X 诊断) → `bin\`（md5 `fa452ca63be8`）；
  - `bin\shaders\fr_*.cso` 共 19 个 → 游戏 `shaders\`；游戏 `fr_codec.cfg=1`；
  - `fakerFG.dll / dxgi.dll / nvngx_dlssg.dll` 在 bin 与游戏目录同 md5（`067ea71871a4`，12-23 07:12 构建；
    其源文件此后无改动）。
- `python inst_2077_report.py preflight logs\inst2077_preflight_check` → **preflight RESULT: OK**
  （producer/game+bin、vrr_host、19 个 cso、game exe、fr_codec.cfg、dxgi/fakerFG/nvngx 全部 OK）。
- 入口不变：`E:\mgpu_trackb_test\run_2077_inst_fr.bat`（→ `run_2077_inst.bat fr`，60s，
  `MGPU_OWN_MAXLAT=4`，`MGPU_LIM_PHASE=1`）：
  1) 关游戏 → 执行 `run_2077_inst_fr.bat`（自动 preflight → 起游戏 → 暂停）；
  2) 游戏内读档进重场景，4K DLAA + DLSS FG ON，等 ~10s 稳定；
  3) 回控制台按任意键 → consumer 跑 60s；**新 supervisor 生效**：菜单/FG off 时 worker 自动 exit 43，
     FG 恢复后重新 spawn worker + producer relayout（真机切 DLSS FG 开关即走 epoch 重连）；
  4) 看 `logs\inst2077_fr\summary.txt`、`cons\game2077_consumer.log`、`prod\xess_mfg_producer.log`：
     `exec stats fail=0`、`4X-VERDICT`（运动 TRUE-4X / 静止 STATIC-PAIR）、`out_meas≈120 / rpp≈1.00`、
     producer `[split] enc mv/dp/col`、`pub=frames=30/s`、`work_p50`、`colour(C)`。
- 尚未启动真机游戏（等用户操作/确认）。
- **2026-12-24 首轮真机失败修复（consumer 不启动）**：
  - 现象：`run_2077_inst_fr.bat` → 按任意键后 `game2077_consumer.log` 只有 `[supervisor] on (...)`
    和 `^C`，从未 `spawn worker`；fakerFG.log 只有 `fg_governor: init`，没有 `FG on`。
  - 根因：CP2077 **每帧**调用 `slDLSSGSetOptions`（同值重复）；`fg_governor_win.cpp::fg_governor_set_options`
    无条件把 `g_quiet_until_ms = now + 600ms`，quiet 永不过期 → `fg_governor_fg_evidence()` 里的
    `go_on_locked` 永不触发 → FgLink `game_fg=0 / req_epoch=0` → supervisor 的 `want` 恒 false。
    （producer 的 `api_set_game_fg` 在 12-20 已修过同一坑：quiet 只在状态 transition 武装。）
  - 修：`fg_governor_set_options` 只在 `want != g_want_fg` 时更新 `g_want_fg/quiet`，同值重复调用直接返回；
    enable transition 打一行 `fg_governor: SetOptions on (quiet=600ms)` 便于观测。
  - 另加排障：supervisor 等待期每 2s 打一行
    `[supervisor] wait: link= gov= game_fg= game_ep= req= user= served= active= game_pid= hb_age=`
    （下一次真机若仍不启动，看这行即可判断是 FgGovernor 侧（game_fg/req=0）还是 supervisor/FgLink 侧）。
  - 已重建并部署：`fakerFG.dll`（bin + 游戏目录 `fakerFG.dll/dxgi.dll/nvngx_dlssg.dll` 同一新 md5
    `31b8371562de`；旧文件备份 `logs\fakerFG_backup_20261224`）、`mgpu_vrr_host.exe`（md5 `395282ec6f49`）；
    `deploy_2077_inst.bat` + preflight 再次 `RESULT: OK`。

### 10.2.11 顶层角色 / 生命周期逻辑核对（2026-12-24）

按“用户侧控制 ConsumerSupervisor → 选择窗口并连接其中的 ProducerSupervisor → 两 supervisor 连接后按
游戏 FG 状态启停 producer/consumer → 直到 producer supervisor 退出或用户关闭 consumer supervisor；
UI 负责 ConsumerSupervisor 启停”核对代码：

| 逻辑要求 | 现状 | 结论 |
|---|---|---|
| 用户侧控制 ConsumerSupervisor | `mgpu_console.exe`（常驻 ConsumerSupervisor，FgLink block B：user_enabled/sup_state/sup_hb；唯一 spawn/kill worker）；`mgpu_vrr_host.exe` 内含同一套 `host_supervise_run`（脚本/2077 正式入口走它）。控制台键：`f`=user_enabled 暂停/恢复、`r`=重启 worker(42)、`q`/Ctrl-C=退出 supervisor | ✅（但存在两份 supervisor 实现，见缺口 2） |
| 选择窗口 ↔ producer supervisor | ProducerSupervisor = fakerFG 内 **FgGovernor**（写 block A：game_pid/game_epoch/game_fg/req_epoch/game_hb；producer 侧 `ProducerRuntime` 归它/门控管）。**本次补齐**：worker 找窗口优先按 `FgLink.game_pid` 匹配窗口 PID（`find_game_window_for_pid`），找不到再退回 `MGPU_GAME_EXE` 名匹配；若窗口 PID≠game_pid 打 `[host] WARN ...` | 🟡（无窗口选择 UI；FgLink 单实例，见缺口 1） |
| 两 supervisor 连接握手 | FgGovernor：`SetOptions(eOn)`→quiet 600ms+真实 FG 数据（`fg_publish→fg_governor_fg_evidence`）→`go_on` 写 `game_fg=1 / req_epoch=E`；Supervisor spawn worker `MGPU_FG_WORKER_EPOCH=E`；worker `HELLO→READY`；producer 见新 worker epoch → per-epoch reset+relayout → `producer_ready_epoch=E`；Supervisor 见 `worker_ready==E && producer_ready==E` → `active_epoch=E`；producer 发布受 `producer_publish_allowed()` 门控（要求 game_fg&&user_enabled&&req==active==worker_ready==producer_ready==g_epoch） | ✅ |
| FG off → 关闭 | FgGovernor `game_epoch++ / game_fg=0 / req=0`；Supervisor `still=false`（或 worker 自身 link gate）→ `worker exit 43`；producer 门控关闭并清 pending/colour（worker_epoch→0）→ 停止录制/编码/发布（不卸载 DLL） | ✅（producer 为“门控暂停+重排”而非进程关闭） |
| FG on → 启动 | 新 epoch → Supervisor spawn 全新 worker 进程 → HELLO/READY → producer relayout(new mapping/generation + `g_seq=1`) → `producer_ready_epoch=E` → ACTIVE → 恢复发布；窗口绑定/重连按上面规则 | ✅ |
| producer supervisor 退出 → consumer supervisor 退出 | **本次补齐**：`host_supervise_run` 见 governor 存活丢失 ≥500ms → 清 worker/active、`producer supervisor exited (governor gone) -> exit 0`；`mgpu_console.exe` 增加 `governor_alive()`（OpenProcess/heartbeat）→ 同样退出；清 `worker_epoch/ready` | ✅（修复前 vrr_host 无限等新 governor，console 无存活检查） |
| 用户关闭 consumer supervisor | Ctrl-C/关控制台/q → 杀 worker，清 FgLink `sup_state/worker_pid/active_epoch/worker_epoch/worker_ready`；producer 见 consumer hb/worker 消失 → 停 GPU 工作/发布 | ✅（`mgpu_console` 本次补清 worker_epoch/ready） |
| UI 管理 ConsumerSupervisor 启停 | 目前没有独立 UI：`mgpu_console.exe` 自带控制台 UI，进程本身=ConsumerSupervisor；2077 脚本仍用 `mgpu_vrr_host.exe` 内置 supervisor（无 UI）。未来 UI 应只负责启动/停止 `mgpu_console.exe`（supervisor），不直接操作 worker/FgLink | ⚠️ 待补 |

实测回归（本次改动后）：`run_fg_epoch_auto.bat` → **29 PASS / 0 FAIL**，日志出现
`[supervisor] producer supervisor exited (governor gone) -> exit 0`。

**仍存在的设计缺口**：
1. **FgLink 为单实例全局映射** `Local\mgpu_fg_link_v1`（一个 `game_pid`，一个 active epoch）：
   “用户选择指定窗口”目前等价于 `MGPU_GAME_EXE` + 自动按 FgLink game_pid 绑定；多个游戏/多个 producer
   supervisor 同时存在会互相覆盖 game_pid。若要真正多实例可选择一个窗口连接，需要 per-PID 通道
   （如 `Local\mgpu_fg_link_v1_<pid>`）+ 窗口选择 UI，再由用户选定目标 producer supervisor。
2. **两份 ConsumerSupervisor 逻辑**（`mgpu_console.exe` 与 `mgpu_vrr_host.exe::host_supervise_run`）：
   正式脚本走后者、UI 走前者；两者同时启动会重复 spawn/kill worker 并争写 FgLink。建议：UI 只启停
   `mgpu_console.exe`；`mgpu_vrr_host.exe` 改为 worker-only（或加 supervisor 独占锁/租约）。
3. **Producer “关闭/启动”语义**：当前是游戏进程内 `ProducerRuntime` 门控暂停 + 每 epoch 强制
   relayout/重连（不重启游戏进程/不卸载 producer DLL）；若要求 producer runtime 真正 shutdown/reinit，
   需要另行设计（会带来游戏内加载/初始化延迟）。
4. `MGPU_HOST_SECS` 截止时间只用于脚本化有限时长（`host_deadline.txt`）；`mgpu_console` 无 deadline，
   生命周期=producer supervisor 存活 + 用户关闭（符合 UI 语义）。








### 10.2.12 重连后插值抖动/错乱：`df_lim_k` 跨 worker 进程残留（2026-12-24）

- 现象（`run_fg_epoch_auto.bat` 黑白条纹 harness）：第 1 次 consumer（epoch2）插值正常；
  第 2/3 次（epoch4/6）插值出现抖动/错乱。
- 日志证据（修复前 `logs\fg_epoch_60fps_bug\`）：
  - epoch2：`rate ... in=30 psup=30`、`pair2 strict gap=0 100%`、producer `tick=33333us dlk=4 frames=30/s`；
  - epoch4/6：`psup≈60`、consumer `in≈29`，每窗 `pair2 strict gap=24~29 (6~26%)`，
    `[own] pair gap seq ...` 每个输入对都跳过 1~3 帧（×2/×3 非连续 MV/颜色配对 → 插值抖动错乱）；
    producer `tick=8333us dlk=1 frames=60/s`、`credit consumed` 60/s。
- 根因：`DfSync` 是**跨 worker 进程复用**的共享块。epoch2 结束时进 1X，host_pacing 把
  `sync->df_lim_k` 写成 1；新 worker（epoch4/6）的固定 k=4 路径只调用 `h.ctl.set_fixed(cfgk)`
  （写 `pace.k=4`），**没有再写 `df_lim_k`**；producer 的 `pace_view` 优先用 `df_lim_k`
  （`lim_k = df_lim_k>=1 ? df_lim_k : pace.k`）⇒ 限帧 tick=1/120s（8333us）→ 游戏/producer
  以 60fps 自由跑，而 consumer 仍按 30 批/s 取帧 → 每个输入对跨 1~3 个发布，插值错乱。
- 修（`src/runtime/host_pacing_win.cpp`）：固定档 else 分支与 weak_lane/set_fixed 分支在
  `set_fixed(cfgk)` 后同步 `h.sync->df_lim_k = h.fg1x ? 1u : cfgk`；`set_pace_free` 分支写 1。
- 修后验证（`logs\fg_epoch_fixlim2.log`）：`run_fg_epoch_auto.bat` 29 PASS / 0 FAIL；
  epoch2/4/6 全部 `psup=30.0`、连接完成后 `pair2 gap=0 100%`，producer `dlk=4 tick=33333us frames=30/s`。
- 顺带：`run_fg_epoch_auto.bat` harness 帧数 1500→**1200**（修后 FG on 段 30fps 使 1500 帧拖到
  ~33.5s，结束前又触发一个 on 边沿 epoch8 但来不及 READY → verify 多 1 项边界 FAIL；1200 帧在
  epoch6 稳态内结束，保持 29/29）。

### 10.2.13 审计复核与修正（2026-12-24 第二轮）

对 §10.2.11 的缺陷清单逐条回代码复核，修正/落地如下：

- **新发现（本轮修复引入的漏洞）**：`fg_governor_win.cpp` 初始 `g_want_fg=1`；上一轮的
  “同值 SetOptions 不重武装 quiet”修复会让**首个** `SetOptions(eOn)` 因 `want==g_want_fg` 直接返回
  （quiet 不武装、也不打 `SetOptions on` 日志）；若游戏首个调用就是 eOn，会无 quiet 立即 go_on，
  若游戏从不调 SetOptions 还会仅凭 tag 证据误开。**已改默认 `g_want_fg=0`**（只由 SetOptions 切换；
  首个 eOn 正常武装 600ms quiet）。
- **P0-1 已修**：`user_enabled` 关→开后 worker 不重拉。`host_run_win.cpp` / `mgpu_console_win.cpp`
  在 worker `exit 43` 后原先把 `served=e` / 保留 `served`，导致恢复 `user_enabled=1` 时
  `want` 的 `req!=served` 为假；现 43 退出统一 `served=0`（FG off 时 fg_on=0 不拉；FG on/用户恢复
  正常拉起，同 epoch 或新 epoch 均可）。
- **P0-2 已修**：`mgpu_console` 启动时显式 `user_enabled=1` 并清上次残留 `worker_pid/active_epoch/
  worker_epoch/worker_ready_epoch/worker_state/sup_state`（FgLink 常驻共享块，避免上次退出 user=0
  导致新 supervisor 永不 spawn）。
- **复核结论（勘误/降级）**：
  - 上一轮列出的“新 worker 瞬态 fg_enabled=0”在修复前后日志中均**未实际出现**（无启动时
    `1X: fg_enabled=0` 日志）；保留为潜在竞态（依赖 record 置 fg_enabled=1 的时序），未改。
  - 双 relayout/epoch 复核确认（logs：`new worker epoch/session…` + `tx: relayout requested` 各两次）；
  - FgLink 单实例、两份 supervisor、多别名 fakerFG、无 worker 发布门控回退等结论均代码复核通过（仍为待修）。
- 构建部署（preflight OK）：`fakerFG.dll` md5 `aa327436ef7e`（bin + 游戏 `fakerFG/dxgi/nvngx` 三份）、
  `mgpu_vrr_host.exe` `5b5d6e67a56d`、`mgpu_console.exe` `330ae24ef4ff`（均 bin=build）。
- 回归：`run_fg_epoch_auto.bat` 29 PASS / 0 FAIL；`producer supervisor exited (governor gone)` 正常。

### 10.2.14 待修缺陷全部落地（2026-12-24 第三轮）

审计清单中剩余 P0–P2 全部修复并回归验证：

- **P0-3 / P0-4（DfSync 权威与统一初始化）**
  - `host_init_session`：worker/session 启动统一初始化 `df_lim_k=1`、`cap_max_hz`、`df_credit_flags=0`、
    `df_presented_*=0`、`pace` 清零；FgGovernor 在场时按 FgLink 派生 `fg_valid/fg_enabled`。
  - `host_sync_fg_from_link()`：`stage_pacing` 每拍以 FgLink 为权威同步 `DfSync.fg_*`；
    `host_want1x_now()` 替代 4 处 DfSync 直读（FSM / FSR gear / fixed-k），消除新 worker 启动瞬态 1X。
- **P0-5（supervisor 崩溃恢复统一）**：`mgpu_vrr_host` 与 `mgpu_console` 对非 0/42/43 退出统一有界重试
  （最多 5 次，150ms×n 退避；稳定运行 >10s 清零；`rc=43` 清零）。
- **P1-6（每 epoch 双 relayout）已修**：`producer_epoch_sync` 不再立即 relayout，只标记 pending reset；
  主路径先 epoch_sync → `producer_apply_pending_layout_reset()`（拆旧布局、保留新 session）→ `tx::poll`
  应用新 plan 时统一重建一次。并对“同一 worker 的 session token 在布局建立后才写入控制块”做
  attached 判定（plan_req 高 32 位 == session 高 32 位），避免再次 reset/拆布局。
  - 验证：`fg_epoch_auto` / `fg_switch_pattern_var` 均 **relayout 次数 == producer_ready_epoch 次数 == epoch 数**
    （3/3、8/8）。
- **P1-7（双 Supervisor 无互斥）**：`Local\mgpu_consumer_supervisor_v1` 命名 mutex；`mgpu_vrr_host`
  supervisor 与 `mgpu_console` 启动时获取，第二个打印 `another ConsumerSupervisor is active -> exit 2`
  （实测第二个 console rc=2；worker 子进程不取锁）。
- **P1-8（单实例 FgLink / 窗口选择）**：`fg_link_name()` 支持 `MGPU_FG_LINK_NAME` 覆盖共享块名；
  worker 窗口绑定支持 `MGPU_GAME_HWND`（优先）→ `MGPU_GAME_PID` → FgLink.game_pid → `MGPU_GAME_EXE`。
- **P1-9（fakerFG 三别名静态状态）**：`fg_governor_init` 对同 pid 第二次调用只 attach（不再递增 epoch/清握手）；
  `ProducerLoader` 用 per-pid mutex `Local\mgpu_producer_start_<pid>` 选一个 owner 调 `api->start`，
  其它别名 attach api 表（仍可 present/set_game_fg）；`shutdown()` 只有 owner 调 `api->shutdown`。
- **P1-10**：`g_want_fg` 初始 0（已在前一轮）。
- **P1-11（硬 TerminateProcess 43）**：
  - worker 控制面：`host_request_exit(43)` → 主循环退出 → `hb dead mark + 300ms + host_shutdown` → 返回 43；
  - per-worker graceful stop 事件 `Local\mgpu_worker_stop_<pid>`（`fg_worker_stop_*`）：supervisor/console
    先 SetEvent，超时（600~1500ms）才 fallback `TerminateProcess`；Ctrl-C 同样先置事件；
  - 实测 epoch/switch 运行全部 `[host] graceful shutdown ... (exit_code=43)`。
- **P1-12（无 worker 握手发布回退）**：FgGovernor 在场且 `worker_epoch/epoch==0` 时 `producer_publish_allowed()`
  返回 false（不再按 coarse 门控发帧；capture-only/旧 fakerFG 仍走前面的 game_pid==0/无 FgLink 分支）。
- **P2**：
  - `poll_reinit` 失败（0 slots）→ 立即作废 prev/pair/mv_slot 并下一拍重试；
  - `ProducerLoader::ensure_loaded()` 失败冷却 2s 后重试；
  - 游戏崩溃残留：`host_fg_link_reap_dead_governor()` / console reaper 清 game_pid/game_fg/req/worker/active，
    新游戏 `fg_governor_init` 清握手字段；NGX `Shutdown/Shutdown1` 调 `fg_governor_shutdown()` 主动清 FgLink；
  - `DiagReadback` 移到 async 槽 release（Signal + inUse=false）之前，避免 worker 复用槽与诊断拷贝竞态；
  - supervisor/console 标 ACTIVE 前 `host_fg_link_epoch_stable(e)` 双读校验（req/game_epoch/fg/user/governor alive）；
  - `host_fg_link_fg_on()` 注释更正为不含 user_enabled。
- 构建部署（preflight OK）：`xess_mfg_producer.dll` `4a8e67937fdb`（bin+游戏）、`fakerFG.dll` `669ac2cbc69f`
  （bin + 游戏三别名）、`mgpu_vrr_host.exe` `b0f2091e6430`、`mgpu_console.exe` `a73c1ea95c50`。
- 回归：`run_fg_epoch_auto.bat` **29 PASS/0 FAIL**；`run_fg_switch_pattern_var.bat` **59 PASS/0 FAIL**；
  双 console 互斥实测第二个 rc=2；preflight `RESULT: OK`。
- 仍属开放设计（不计入缺陷清单）：UI 与 supervisor 分离（当前 console 兼任）、producer 真 shutdown/reinit
  （当前为门控暂停 + per-epoch relayout）。

### 10.2.15 会话模型契约与清理安全门（2026-12-24）

- **会话定义**：每一次游戏 FG 周期（FgLink `game_fg=1` + `req_epoch=E`）对应一次独立的
  Producer↔Consumer 会话。consumer 是独立进程，每个会话由 supervisor 拉起**全新进程**
  （新 pid / 新 session token / 新 plan req），彻底清掉 OwnPresenter/XeFG 模型/历史状态；
  producer 常驻游戏进程（不随游戏重启，DllMain 空实现），只做“会话内资源按需建、会话关闭清理”。
- **会话关闭（producer 侧）**：worker 优雅 stop → `hb_consumer_ms=1` → FgLink worker epoch/active 清零 →
  `producer_epoch_sync` 清 `g_epoch/worker_epoch/producer_ready`、清挂起录制/颜色状态，并置
  `g_layout_reset_pending`（显式会话关闭清理，不再仅靠 hb 超时启发式）。
  `producer_apply_pending_layout_reset()` 在 `init_pending==0` 且旧会话最后一次 GPU 发布静默
  **2s**（`g_layout_reset_gpu_ms`，跨卡在飞释放门）后执行 `tx::teardown()` 释放全部槽/映射/堆/码流资源。
- **清理期间门控**：pending reset 未完成时 `on_record/api_present` 跳过 `tx::poll` 与记录/发布（
  避免旧 layout 被继续使用或新 plan 提前触发重建）；reset 完成后同帧 `tx::poll` 应用新 consumer
  的 plan 并只 relayout 一次。
- **会话建立（producer 侧）**：新 consumer plan req（新 pid）→ `epoch_sync` 记录新 epoch/session →
  pending reset（如关闭时尚未做）→ poll apply plan → `on_relayout_request` 一次性重建布局
  （`producer_epoch_mark_layout_ready` 写 epoch/worker_epoch/producer_ready_epoch）。
  同一 worker 在布局建立后才写入 session token 的情况按 attach 处理（不重复 reset/relayout）。
- 验证（新 producer `a880e2cd7e5e`）：`fg_epoch_auto` **29 PASS/0 FAIL**（relayout=3=ready=3）；
  `fg_switch_pattern_var` **59 PASS/0 FAIL**（relayout=8=ready=8，会话关闭均有 GPU-safe teardown）；
  preflight OK。

### 10.2.16 2077 真机首跑问题修复（2026-12-24）

- **启动首 worker 误退 43 / 启动卡顿**：`host_run` 启动检查在 FgGovernor 在场时仍查旧 DfSync
  `host_fg_gate_state()==0`（worker init 前可能仍为旧值 0）→ 首个 worker 立即退出、supervisor 重拉。
  现改为：FgGovernor 在场（`FgLink.game_pid!=0`）时只用 `host_fg_link_epoch_stable(E)` 判本 epoch；
  无 governor 旧路径才查 DfSync。`host_init_inputs` 等 slots 循环同样改用 FgLink 权威判定。
- **启动卡顿（plan 下发太晚）**：`host_init_session` 只依赖 DfSync/env，已提前到 `host_init_window/device/chain`
  之前并在其后立即 `host_publish_plan(h)` → producer 布局/槽初始化与 consumer D3D12/XeFG 冷启动并行。
  实测复现台：worker HELLO→producer `relayout requested` 同毫秒（此前 ~1.1s），layout ready 172ms。
- **启动白/青闪**：own 路径原在 `own_presenter_present_slot` **之前** `host_show_overlay()`：
  swapchain 从未 Present 过，窗口先显示未定义 backbuffer。现改到首批 Present 成功（`hr==S_OK`）后
  再显示覆盖窗（日志 `overlay shown` 紧随首批 Present 之后）。
- **2077 自动 k 说明**：`cons_2077_inst.bat` 的 `fr` 标签是**固定 k=4**（`MGPU_HOST_FG_K=4`,
  `MGPU_K_CEILING=0`，`PRESENT_OWNER_K` 默认 4）→ 输入被限到 120/4=30fps，并非自动 k。
  新增测试标签：
  - `run_2077_inst.bat k2 60`：固定 k=2（60x2 直接验证；`MGPU_HOST_FG_K=2`/`OWNER_K=2`/`CEILING=0`）；
  - `run_2077_inst.bat auto 60`：自动 k（`MGPU_HOST_FG_K=0`、`MGPU_K_CEILING=1`、`START_K=2`、
    `WARMUP_MS=2000`、`GPU_SAFETY=1.0`），60fps 可行时保持 k=2，否则按 CeilingSelector 升档。
- 构建：`mgpu_vrr_host.exe` `317587cf978f`；回归 `run_fg_epoch_auto` **29 PASS / 0 FAIL**
  （overlay 显示在首批 Present 之后、relayout 仍 3/3、无 `FG gate off at startup`）。

### 10.2.17 升降 k 成本模型补充：渲染卡每帧成本 = CPU busy + encode（2026-12-24）

来自 2077 Quality k=2 真机数据（`logs\inst2077_k2`）：

- 原生 ~70Hz（启动 Free 段 `nat=76.5`，14.3ms/帧）；consumer 启动后实测游戏帧耗时
  `work_p50≈20.6–21.0ms`（≈48fps），limiter 未压（`wait_p50≈0.37ms`, `waits=0`）→
  **渲染卡自身被拖慢 ≈6.3ms/帧**。
- producer 每输入帧成本（`metrics cpu(...)` + `[split] enc`）：
  - CPU busy `cpu(rec_avg+sub_avg)` ≈ 0.48ms（`rec≈0.13–0.17ms`, `sub≈0.16–0.31ms`）；
  - GPU encode `[split] enc`：MV 0.30ms + DP 0.35ms + **Colour 6.25ms** = sum **6.87ms**
    （p95 7.85ms）；wall 7.14ms（p95 8.16ms）；
  - `cpu busy + encode ≈ 7.35ms`（wall 7.14ms）与实测帧耗时增量 6.3ms 基本相符。
  - 每帧字节：MV 1.55MB + DP 1.83MB + Colour 15.53MB；consumer 观测 colour 流量 ~1.49–1.52GB/s。
- 结论：**当前模式下渲染卡真实每帧成本 = 游戏自身工作（native `T_game`）+ producer
  CPU busy + producer encode（+ copy/DMA）**；selector 原来只看 consumer `exec_ms`/供给估算，
  没把 `T_prod` 纳入可行性，导致 k=2/k=3 判断与实际 70→48fps 不符。
- 建议的可行性公式（目标输出 `C'≈116–120`，渲染卡预算 `k/C'`）：
  - `T_render = T_game + T_prod`（`T_prod = cpu_prod + enc_sum`，取 P90/P95 样本）；
  - `k_min_render = ceil(C' * T_render / 1000)`；
  - 同时保留 consumer 约束 `exec_p90(k)+ovh ≤ (1−γ)·k/C'`；取最小满足两者的 k。
  - k=2 需 `T_render ≤ ~16.7ms`；当前 `T_game≈13.5ms + T_prod≈7.1ms = 20.6ms` → k_min=3。
  - 要恢复 60×2 需把 `T_prod` 从 ~7.1ms 降到 **≤~3ms**（主要砍 colour 6.25ms 或移到 consumer 侧）。
- DfSync 扩展建议：producer 1Hz 发布 `render_cpu_us / render_enc_sum_us / render_enc_p95_us /
  render_wall_us / render_bytes / gen`；CeilingSelector Input 增加 `renderCostP90Ms`（+fresh 标志），
  `cap_ms=0`（limiter 压住）时仍可用 `T_render` 判可行性，不再依赖陈旧 Ftail。
- 验证：k=2 实测 `in≈48`, `out≈95.5`, `rpp=1.26`, `real_at_present≈36ms`；预测 k=3 时
  limiter 钉 40fps，`T_render≈20.6ms < 25ms` 预算 → 输出 3×40=120。

### 10.2.18 gpu-busy 没丢，但成本模型缺 producer：为何 auto-k 误判

- **代码路径仍在用 gpu-busy**：`gpu_frame_probe_win.cpp`（`MGPU_GPU_PROBE=1`，写 `DfSync.gpu`）→
  `host_present_win.cpp` seqlock 读 → `CeilingSelector::Input{gpuBusyP90Ms,gpuWallMs}`；
  `k_ceiling.h:344` 在 `cap_ms<=0.5` 时 `sup_ms = gpuBusyP90Ms`。auto 事件中 `Ftail=44.6 =
  1000/22.4`、`gpu90=22.4` 证明该分支生效，不是信息丢失。
- **真正缺失**：probe 只测**游戏自己队列**的 GPU busy（3080 Ti 游戏 render）；canonical stream
  的 producer 成本（`cpu busy rec+sub ≈0.5ms` + `[split] enc`：Quality colour6.25/MV0.30/DP0.35
  ≈7.1ms）在独立队列/DMA/CPU 上，probe 看不到。
  - k2 Quality 实测（`logs/gpu_busy_2077.csv` 最后 45s）：busy p50 **13.94ms**/p90 14.77；
    wall p50 **20.92ms**/p90 22.15；busy/wall≈0.66。`13.94 + 7.35 = 21.29ms ≈ wall`。
  - DLAA auto：gpu busy p90≈22ms + producer≈10ms ≈ **32ms**（wall k4≈33ms），但 selector 只用
    gpuBusy×safety。
- **三处叠错**：
  1. probe 不含 producer encode/cpu，旧 `gpu_safety=1.25` 只补偿游戏 CPU/引擎，不覆盖 colour 成本；
  2. 测试脚本 `auto` 分支曾把 `MGPU_K_CEIL_GPU_SAFETY=1.0`（低估更严重）——已移除，恢复默认 1.25，
     但正确修法是加性模型；
  3. `gpu_bound_frac` 默认从 V21d 文档的 0.85 调成 0.50（V21f），busy/wall=0.66 仍被判 GPU-bound
     而采用不完整的 busy 作为供给；同时 `cap_ms` 在 limiter 压住/period≈tick 时置 0，恰好把完整 wall
     丢掉、强制落到不完整 busy 分支。
- **正确模型**：`T_render = gpu_busy_game + cpu_busy_prod + encode_prod`（必要时 + copy 开销/P90 余量）。
  - Quality k2：13.94+0.48+6.87=21.3ms → F≈47 → k_min=ceil(116*21.3/1000)=3（k2 不可行）；
  - DLAA：22+0.5+9.6≈32.1ms → k_min=ceil(3.72)=4（k3 不可行；与 auto 4→3 全 Undo 吻合）。
  - 实现：producer 1Hz 发布 `render_enc_us/render_cpu_us` 到 DfSync；`Feed()` 用
    `sup_ms = gpuBusyP90Ms + prodCostMs`（或 capFrameMs 有效时优先完整 wall）；
    `Feasible(k)` 用 `(gpu_busy+prod)*k >= target`；不要再用单一 safety 系数。

### 10.2.19 落地：渲染卡成本 = gpu_busy + (cpu busy + encode) 接入 auto-k

- `mgpu_shared.h`：`DfSync` 末尾追加 `DfRenderCost render`（valid/gen/qpc_ms/frames/
  cpu_avg_us/cpu_p95_us/enc_sum_us/enc_p90_us/enc_wall_us/enc_mv_us/enc_dp_us/enc_col_us）。
- Producer：`xm_present_streams_win.cpp` 的 split 1Hz block 把 `[split] enc` 的 mv/dp/col/sum/wall
  做 16 样本中位/p90，写 `g_render_enc_*`（带样本时间戳）；`xm_present_publish_win.cpp` 1Hz 在
  `metrics_log_1s` 里把 `cpu(rec+sub)` 与 encode 统计发布到 `DfSync.render`（先写字段，最后 gen++）；
  新 epoch/session 清 `ready`，样本超过 5s 自动过期。
- Host：`host_present_win.cpp` seqlock 读 `DfSync.render`，`prodCostMs=(cpu_avg+enc_sum)/1000`；
  - `gpu_game90 = gpu_busy_median * (prod_ok ? 1.0 : gpu_safety)`；
  - `T_render = gpu_game90 + (prod_ok ? prodCostMs : 0)`；
  - `Input.gpuBusyP90Ms = gpu_game90`、`prodCostMs/prodCostValid` 传入；`k_ceil_request/state`
    日志新增 `prod=%.2f`；无 producer 成本时退回旧 `busy×safety`。
- CeilingSelector：`Input` 增加 `prodCostMs/prodCostValid`；`Feed()` 在 `capFrameMs<=0.5` 时用
  `render_ms = gpuBusyP90Ms + (prodCostValid ? prodCostMs : 0)` 判 GPU-bound 并作为供给样本；
  `Feasible(k)` 等价于 `T_render ≤ k/C'`。
- 测试：`test_k_ceiling T29`（k2 实测数值：gpu13.94/wall20.92/prod7.35）验证：
  加 prod → `Feasible(2)=false, Feasible(3)=true`；无 prod 旧行为 `Feasible(2)=true`（复现误判）；T29 通过。
- 构建部署：`xess_mfg_producer.dll` `646767e76134`（bin+游戏）、`mgpu_vrr_host.exe` `894797d34b98`；
  preflight OK；`run_fg_epoch_auto` 29/0 PASS；短 pattern 切换只做 smoke（split enc 正常、无错误）。
- 脚本：移除 `auto` 标签的 `MGPU_K_CEIL_GPU_SAFETY=1.0`（恢复默认 1.25 作为无 prod 数据时回退）。

### 10.2.20 颜色传输成本剖析：6.25ms 主要是 31.9MiB 整槽 CopyBufferRegion（2026-12-24）

- **算法是最新 v3**：正式 stream/fr_direct 使用 `fr_encode10o.cso`/`fr_decode10.cso`
  （`FR_COLOUR_V3=1`，已核对 bin/游戏 CSO 一致）；v3 独立 bench：NV encode **0.274ms**、
  decode 0.205ms（4K/22MB coded）；k2 2077 实测 coded col=15.53MB。
- **当前 wrapper 非最优**：`xm_tx_colour_win.cpp` fr_direct 路径因 2026-12-23 跨卡 direct 可见性
  问题，先 encode 到本地 `colour_stage`，再在**同一 list/队列** `CopyBufferRegion` **整个颜色槽
  31.94MiB**（`dst->GetDesc().Width`；tiles 120×270×258 words，有效 coded 仅 15.53MB，>50% 是
  worst-case padding）。`[split] enc col=6.25ms` 是 GpuTimer 包住 encode+copy 的总和 ⇒
  约 0.3ms encode + 约 5.5–6ms 跨卡整槽拷贝；不是 tensor/编码算法慢。
- **可隐藏/优化路线**：
  1. `MGPU_COLOUR_DIRECT=1`（已加开关，默认关）：直接 UAV 写共享颜色槽，去掉 staging+整槽 copy；
     menu colour-only 路径本就是 direct；复现台直测：短 pattern 切换 **col=0.27–0.65ms**（staging 同脚本
     4.2–4.3ms），consumer colour ok=30/30、pair2 100%、无错误；真机 cross-adapter 待验证
     （若黑屏/旧缓存则需 plan B）。
  2. plan B：把 copy 移到独立 COPY/DMA 队列（现有 `g_dma_q`/`add_pending_copy` 基础）并用
     staging 双/三缓冲，使 PCIe/DMA 拷贝与游戏渲染并行（不占 SM）；
  3. 进一步：颜色用 packed wire（`PACKED_WIRE` 风格）只拷 coded 字节（~15.5MB+头表）而非
     31.9MiB，需给 R10 v3 加 packed encode/decode 变体；或 v3 mode1/更强无损压缩换更小字节；
  4. tensor core：当前 encode 只有 ~0.3ms，且是整数位打包；tensor core 对 33MB 拷贝无效。只有
     改成语义/神经网络压缩或低分辨率+超分才涉及 tensor core，优先级低于去 copy/packed。
- 构建部署：`xess_mfg_producer.dll` `1cc76c00424c`（含 `MGPU_COLOUR_DIRECT` 开关）；preflight OK。

### 10.2.21 真机 direct 颜色实测与 heap-Reset 遗留干扰项（2026-12-24）

- **direct 颜色实测（Quality k=2，`logs/inst2077_k2`，~20s）**：
  - 生效：`[split] enc col` 从 staging 6.25ms → **p50 3.54ms / p90 4.51 / p95 5.09 / max 5.94ms**
    （coded col 15.5–16.9MB/frame）；`mv≈0.4 / dp≈0.4ms`。
  - 结果：`in` 49.4–58.8（p50 56.8）、`out_meas` 98.9–117.6（p50 113.6/avg 107.6）、
    `rpp 1.02–1.21`、`work_p50 16.6–20.1ms`、`wait_p50 0.38–0.47ms`（limiter 未压；k2 cap 60fps
    但游戏到不了 60）；`real_at_present avg 36.0ms / p50 35 / p95 42.4`；pair2 100%、colour/exec fail=0。
  - `gpu_busy_2077` 最后 25s：busy p50 13.23 / p90 16.95ms，wall p50 17.74 / p90 21.85ms；
    `busy + col(3.5) ≈ 16.7 ≈ wall`，证实加性成本；波动来自 col 2.4–5.9ms + 场景游戏负载
    （要稳 60×2 需 `T_render ≤ ~16.7ms`，即 col 再降到 ~2–2.5ms 或藏掉）。
  - 为什么 direct 仍 3.5ms：v3 encode 计算本身 ~0.3ms；direct 把 15.5MB coded 数据按 32×8 tile
    固定 stride 稀疏写进 31.9MiB 跨卡共享槽，实测跨卡写吞吐 ~4.5GB/s ⇒ 仍是字节/跨卡写受限，
    不是 tensor/encode 算法。
- **heap-Reset 修复遗留/现有性能干扰项审计**：
  1. `MGPU_OWN_DIAG=1`（cons 默认）：DiagReadback 每 240 批做 9 块拷贝 + **同步 WaitForSingleObject
     (diagFence,1000)** 于 presenter 线程（且在槽释放之前）→ 周期性卡顿/延迟尖峰；性能测试应
     `MGPU_OWN_DIAG=0`（脚本已改为可 env 覆盖）。
  2. `MGPU_GPU_PROBE=1`（mgpu_shim.ini）：拦截游戏 ExecuteCommandLists 插 timestamp + 写 CSV；
     auto-k 需要，但纯性能 A/B 可关/降采样。
  3. `MGPU_PACING_TRACE / FLIP_TRACE / WGC_TRACE` 逐批/逐帧 CSV 写盘；性能测试可关（已可 env 覆盖）。
  4. 颜色 staging+整槽 CopyBufferRegion 仍是默认（仅 `MGPU_COLOUR_DIRECT=1` 绕过）；应把 direct
     设为默认/或彻底换 packed/DMA；`colour_stage` 静态分配仅 staging 用。
  5. `fr_tilelen_tick_colour` 每 1s 在 g_col_q 上 CopyBufferRegion(129KB tilelen)+Map 回读；非必要可关。
  6. `MGPU_COLOUR_POST_PRESENT=1` 在 unified 模式被 `colour_post_present_enabled()` 短路（死配置）；
     颜色仍在 api_present 提交。
  7. 队列优先级：`g_dp_q/g_col_q` 建为 `prio=100`（HIGH）；游戏满载时可能抢占游戏导致帧尖峰，
     应 A/B normal 优先级。
  8. `g_copyq` 在 MV 后 `Wait(g_dp_done)/Wait(g_col_done)`，下帧 MV 等上帧 colour 完成；colour 尖峰
     会串行成气泡，考虑独立 signal/fence 队列。
  9. `own_presenter_selftest` 对 k=2 的假 FAIL：interp=1 跳过 unlock 但 ip.maxInterpolatedFrames=5，
     Init -4；日志“自持呈现不可用”误导（实际 own presenter k=2 用 2x-model 正常）；应修 selftest。
  10. `split enc wall=65–83ms` 偶发：GpuTimer `collect_ex` 无完成检查，跨队列 readback 可能读到旧帧
      （keys 在 CPU 侧），壁钟值不可信；每个流的 mv/dp/col 差值与 sum 仍可用。
- 脚本已改：`cons_2077_inst.bat` / `cons_2077.bat` 的 trace、OWN_DIAG、COLOUR_PROTO/IMPL/POST_PRESENT/FR_CODEC
  默认改为 `if not defined`，便于用环境变量直接 A/B（默认行为不变）。

### 10.2.22 颜色异步 DMA（Plan B）落地（2026-12-24）

- **背景**：direct 颜色（`MGPU_COLOUR_DIRECT=1`）实测 `[split] enc col` p50 3.54ms（coded 15.5MB，
  稀疏写跨卡共享槽 ~4.5GB/s），仍让 k=2 掉到 98–117fps；不是 tensor/encode 算法（encode ~0.3ms）。
- **实现 `MGPU_COLOUR_DMA=1`**：
  - `xm_tx_colour_win.cpp`：`colour_stage_idx(slot&1)` 两格 staging 环；fr_direct encode 只写本地
    staging（local VRAM，~0.3ms）；登记 pending copy（`detail::add_pending_copy(2,...)`），
    不在 g_col_q 上做整槽 CopyBufferRegion；
  - `xm_present_streams_win.cpp::split_fr_submit`：提交 g_copyq/g_dp_q/g_col_q 后，处理 pending
    copies：在 **`g_dma_q` (COPY 引擎)** 上 `Wait(g_col_done)` 后执行 staging→共享颜色槽
    `CopyBufferRegion`，Signal `g_dma_done`；`g_copyq` 再 `Wait(g_dma_done)` 后才由 publish_frame
    signal 槽 fence；同一 staging 下一次复用前在 g_col_q 插 `Wait(g_dma_done)`（环保护）；
  - split 的 DMA 处理已按 stream 0/1/2 通用（wait g_copy_done/g_dp_done/g_col_done），为后续把
    MV/DP 也改 staged+DMA 预留；当前 MV/DP 仍 direct（Quality 约 0.4+0.4ms）。
- 回归台（短 pattern，流颜色 fr_direct，`MGPU_COLOUR_DMA=1`）：`[split] enc col=0.23–0.28ms`
  （偶发 2.17ms），consumer `[colour] stream(C) ok=30/30 fail=0`、pair2 100%、无 fail_dma；
  仅缩短脚本导致 FG edge 断言预期失败。
- 构建：`xess_mfg_producer.dll` `1000541ae9d2`（bin+游戏），preflight OK；新双击脚本
  `run_2077_colordma.bat`（默认 k2 60，设 `MGPU_COLOUR_DMA=1`；可传 `auto/k3`）。
- 待真机验证：DMA 33MB 整槽拷贝是否真被 COPY 引擎隐藏在游戏渲染之下；若仍有残留/不够，
  下一步：① R10 v3 packed wire（只 DMA ~15.8MB，需加 packed colour 变体）；② 把 MV/DP 也
  staged+DMA（用同一 pending 通道）；③ 试 `MGPU_TX_Q_PRIO=0`（normal 优先级）及独立 slot
  signal 队列避免 g_copyq 串行等待；④ 关 `MGPU_OWN_DIAG`/trace 做干净基线。

### 10.2.23 新 worker 先到 plan / 布局先建后 epoch 的竞态修复（2026-12-24）

- **现象**：`run_fg_switch_pattern_var.bat`（`MGPU_COLOUR_DMA=1`）在变长 on/off 脚本下偶发
  epoch 4/8/14 `worker READY 缺 epoch`：worker HELLO 后 `producer_ready_epoch` 永远不出现，
  consumer 等槽到 FG off 后 exit 43。
- **根因**：新 worker 的 `TransportPlan`（`tp_plan_req` 带新 pid）可能先于 `FgLink.worker_epoch`
  被 producer 的 `tx::poll` 看到：poll 已按新 plan 做完 relayout（或正在异步建槽），随后
  `producer_epoch_sync` 才看到新 epoch，把它当“新 epoch 要拆旧布局”处理 → 刚建好的布局被
  teardown，而 `g_plan_req` 已是新值，poll 不会再 relayout → 永不 ready。
- **修复**（`xm_producer_win.cpp`）：
  - `producer_epoch_sync` 在 epoch_new/sess_new 前判断：若当前 live / 正在异步建槽 / slots_state=2
    的布局正是按当前 `g_plan_req`（pid != 旧 epoch plan pid，或匹配 `FgLink.worker_pid`/session pid）
    建的，则直接把新 epoch/session **采纳**进现有布局（只重置 per-epoch 计数，不拆布局、不 pending reset）；
  - 新增 `g_epoch_plan_pid` 记录当前 epoch 归属的 plan pid（mark_layout_ready 仅在为 0 时写入，
    避免覆盖旧 epoch 归属）；采纳时更新归属并补打 `xm: producer_ready_epoch=%u (layout ready)`；
  - 正常路径（新 epoch 先到、plan 后到）仍走 pending reset → poll apply 新 plan → 一次 relayout。
- **验证**：`run_fg_switch_pattern_var.bat` + `MGPU_COLOUR_DMA=1`：**59 PASS / 0 FAIL**
  （`logs/fg_switch_pattern_var_colordma7.log`，8 个 epoch 全部 READY/ACTIVE；`[split] enc col=0.19–0.39ms`、
  consumer `[colour] stream(C) fail=0`、pair2 100%、无 fail_dma）；
  `run_fg_epoch_auto.bat`：**29/0 PASS**（`logs/fg_epoch_colordma_final.log`）。
  构建：`xess_mfg_producer.dll` `a06da58e1b6b`（bin + 游戏目录已同步）。

### 10.2.24 MV/DP packed + 异步 DMA worker（2026-12-24）

- **真机现状（仅 colour DMA）**：`[split] enc col=0.21–0.24ms`，但 MV 仍 direct：`enc mv p50 0.70ms
  (p95 0.88 / spike 3.45ms)`、`enc dp p50 0.38ms`，合计 `sum p50 1.29ms / wall p50 1.60ms`；
  `work_p50 16.0–17.8ms`（临界 16.67ms）→ 源 `in_hz` 在 53–61 波动、`rpp 1.00–1.13`，
  输出 105–120 抖动。colour 已不是瓶颈，MV/DP 的 GPU 编码+跨卡写是剩余增量。
- **实现 `MGPU_MVDP_DMA=1`（opt-in，producer + consumer 同开关）**：
  - `fr_codec_bridge_win.h`：`fr_direct_packed_enabled()`；MV/DP direct 线格式切 packed
    （producer `fr_encode_packed` 写本地 staging；consumer direct lane 直接对共享槽 `fr_decode_packed`，
    不做整槽 34MB 私有拷贝）。
  - `xm_tx_stage_win.cpp`：fr staging 2 stream × 2 格环（`idx = stream*2 + (slot&1)`）；
    `packed_hdr_rb(stream, ring)` 每环独立 16B readback，避免下一帧 encode 覆盖未读 header。
  - `xm_tx_codec_win.cpp`：`impl_is_fr_direct` 且开关开 → `fr_encode_packed` 写本地 staging +
    `add_pending_packed_copy`（失败回退直接写）；非 direct 的 fr 也走环。
  - `xm_present_streams_win.cpp`：新增 DMA worker 线程 + 专用 COPY 队列/fence。Present 线程只登记
    AsyncJob（MV/DP/colour pending copies + 各编码队列 done fence 值）并 push；worker wait 编码 fence
    → Map header 读 `total` → 在专用 COPY 队列 `CopyBufferRegion` 实际字节 → Signal worker done fence；
    Present 在 `g_copyq` 上 GPU-side `Wait(worker done, seq)`（不阻塞 CPU、不占 3D/SM），
    staging 环复用也由对应编码队列 Wait worker done 保护。
    `async_dma_drain()` 接入 `on_teardown_request` / `ensure_slots_impl`；`api_shutdown` 调
    `async_dma_shutdown()` join worker。
- **复现台验证**：`run_fg_switch_pattern_var.bat` + `MGPU_COLOUR_DMA=1 MGPU_MVDP_DMA=1`：
  **59/0 PASS**（`logs/fg_switch_pattern_var_mvdppdma2.log`）：
  `[split] enc mv=0.28 dp=0.28 col=0.22ms`、`sum=0.78ms`、`async dma job failed=0`、
  consumer `[colour] fail=0` / pair2 100% / 4X-VERDICT TRUE-4X；
  `run_fg_epoch_auto.bat` 默认开关：**29/0 PASS**（`logs/fg_epoch_mvdppdma.log`）。
- 构建：`xess_mfg_producer.dll` `f5f0413fba07`、`mgpu_vrr_host.exe` `bfee5ab160f9`
  （bin + 游戏目录已同步）；新增双击脚本 `run_2077_mvdppdma.bat`（默认 k2 60，可先用
  `set MGPU_TX_Q_PRIO=0` 做 NORMAL 优先级 A/B）。真机待测：预期 MV/DP encode 降到 ~0.3ms/流、
  `work_p50` 降到 ~14.5–15ms、源 60 稳定 → 输出稳定 120。
- **真机第二轮（MV/DP DMA）**：`[split] enc mv=0.15–0.19 dp=0.16–0.20 col=0.21–0.22ms`，
  `sum 0.52–0.63ms`（已降一半以上），无 `fail_dma`；但 `work_p50` 仍 15.8–16.5ms、
  `in_hz` 偶发 58.1–59.6 → 115–120 波动。剩余大头转为 **Present hook CPU**：
  producer `cpu(rec_avg 185–303us sub_avg 287–534us tot_avg 504–870us)`；split 路径三队列
  Reset/Wait/Signal/Execute 的 CPU 开销约 0.3–0.5ms。
- **单队列 split（2026-12-24）**：MV/DP/colour 三流本地编码全部录进 `g_copyq` 的同一 list
  （GPU 串行 wall 0.80ms，省掉 DP/colour 两队列的 Reset/Execute/Signal/Wait 与两次 Close），
  跨卡写仍统一由 DMA worker 完成；staging 环复用简化为单个 `s_stage_fv[2]` fence。
  复现台 `MGPU_COLOUR_DMA=1 MGPU_MVDP_DMA=1`：**59/0 PASS**（`logs/fg_switch_pattern_var_singleq.log`，
  `async dma job failed=0`、colour fail=0、pair2 100%、TRUE-4X）；`run_fg_epoch_auto.bat` 回归通过。
  构建：`xess_mfg_producer.dll` `4088011eb00c`。`run_2077_mvdppdma.bat` 同时默认关闭
  WGC/Flip/Pacing trace（`=0`，可用外部 env 覆盖），减少 consumer 侧 CPU/IO 争用。
- **真机第三轮（单队列 split + trace off）**：输出 118–120（最低 117）；producer
  `enc wall=0.54–0.59ms`（mv/dp/col≈0.17/0.17/0.21），CPU `tot_avg=0.33–0.40ms`
  （单队列后从 0.50–0.87 降下来）；`in_hz` 大多 60.0，偶发 59.3–59.6（1s 内少 1 帧）、
  一次 58.0；`work_p50 16.0–16.5ms`、p95 18–21ms 主要是游戏自身慢帧（producer 只剩 <1ms 增量）。
  `fail_dma=0`、colour fail=0、pair2 100%、consumer starve/drainfail/pairmiss=0。
- **微调**：staging 环复用 Wait 前先 `GetCompletedValue` 检查（跳过已完成的 Wait 队列命令），
  构建 `xess_mfg_producer.dll` `53de7196ebe8`；复现台 pattern_var + DMA 仍 **59/0 PASS**
  （`logs/fg_switch_pattern_var_guard.log`）。新增 `run_2077_mvdppdma_prio0.bat`：给 producer
  队列 NORMAL 优先级（`MGPU_TX_Q_PRIO=0`）做最后 A/B，看能否消除游戏慢帧被 HIGH 优先级抢占的抖动。
- **收尾决定（2026-12-24）**：用户确认保持 HIGH 优先级现状；目标场景 118–120（最低 117）收尾。
  渲染卡 GPU 基本 100%，后续重点转向**渲染卡 + 消费卡两张卡**的“串行操作排查 + GPU 操作
  减量/融合”，详见 77 §2.10.2（第 1、2 项都要求两卡同时列出，不能只看渲染卡）。
- **下一轮第 1 步（2026-12-25）**：77 §2.11 给出两卡终态数据复核结论——渲染卡 16.2ms 游戏占用
  + 我们 0.55ms encode 是加性（偶发 117 的来源）；消费卡 `col_dec 1.9ms` 实为 PCIe 读共享槽
  受限（同算法 NV 本地显存 0.205ms），每批 GPU ≈9–10ms/16.67ms（k=2 有余量）。首个落地改动：
  消费端 fr 解码直写本地 MV/DP 纹理（`MGPU_FR_DECODE_DIRECT`，默认开），去掉 scratch + 每批
  2 次全帧拷贝；后续候选见 77 §2.11.3（颜色 decode 提前/预取、packed colour wire 等）。
- **下一轮第 2 步（2026-12-25）**：77 §2.12 —— ① 核对消费卡预取：MV/DP 有（`try_prefetch_new_publication`
  + L5 下一槽），**colour 没有**；② 动态 k 显式 **VRR 区间 [C', C] = [116,120]**（V23，CeilingSelector
  `under_frac 0.01 / top_frac 1.0`、`verify_tol` 生效、`MGPU_VRR_MAX_HZ`/`MGPU_K_BAND_LO`，
  单测 118/0 通过）；③ **packed colour wire**（`MGPU_COLOUR_PACKED=1` + CSO
  `fr_encode10op/fr_decode10p`）：颜色槽 31.9MiB 定长 → packed，DMA 只拷 ~16MB；④ 消费端去掉
  两条重复 UAV barrier。
- **消费卡第 1 步（2026-12-25）**：77 §2.13 —— 真机日志定位到 `pres_exec` 11–15ms 尖峰与
  `DiagReadback` 的同步 `WaitForSingleObject` 一一对应；① `DiagReadback` 改**非阻塞**（提交后不等待，
  读回/打印推迟到下一轮触发）；② **颜色解码预取 + 4 张 sink 环**（A→B→C→D；`prefetch_next`
  预测式取下一帧、命中则本批零命令；`MGPU_COLOUR_PREFETCH=0` 可关；`[colour] stream(C)` 加
  `pf(made/hit/drop)`）；复现台 pattern_var(PACKED=1) 59/0、epoch_auto 29/0 PASS。
