# 43 · 双卡补帧链路全流程审计（2026-12-11 深夜）

> 目的：按"游戏渲染→游戏呈现（期间传输）/ 补帧处理→补帧呈现（期间异步）"的**实际顺序**
> 逐段对着源码走一遍，把每一段的职责、依赖、失败模式写清楚，并列出本轮真机抓到的
> 全部错误。
>
> 一句话结论：**链路的时序骨架是对的，但"颜色从 WGC 来"这一条决定了消费端的准备永远
> 是 JIT（刚好赶上）**，于是"零延迟"和"零丢批"不可兼得；本轮修掉的是 12 个实现错误，
> 剩下的是这个结构取舍。

---

## 1. 游戏侧：渲染 → 呈现（期间做传输）

### 1.1 交换链

| 环节 | 代码 | 说明 |
|---|---|---|
| 建链 | `dxgi_hook_win.cpp:270-316` | `MGPU_OWN_CHAIN=1` ⇒ 游戏的 `CreateSwapChainForHwnd` 返回 **XeFG 的 proxy 链**，`set_interp(1)+set_enabled(false)`（库只呈现真实帧） |
| 游戏 Present | `dxgi_hook_win.cpp:195-231` | detour：`on_before_present()` → 转发原始 Present（`MGPU_UNCAPPED_PRESENT=1` 时改 sync=0+tearing）；新增诊断 `dxgi: present took/gap` |
| 限帧落点 | `producer_runtime_win.cpp:168-182` → `producer_loader().present()` | 即 `xess_mfg_producer!api_present`，**在游戏 Present 入口**，这就是"渲染卡按 k 限帧"的唯一执行点 |

### 1.2 传输的写入（`on_record`，`xm_producer_win.cpp:1441-1850`）

DLSS-G 的 `Evaluate` 被我们的 provider 截获，填出 `MgpuFgFrame`（backbuffer / hudless /
mv / depth / cmd_list / states / camera / flags），然后 `on_record(f)`：

| 步骤 | 位置 | 线程/队列 | 说明 |
|---|---|---|---|
| ① marker | marker 段 | 游戏 list | `MGPU_MARKER=1` 时在 backbuffer 角上写 `frame_id+qpc_ms`（消费端用它做**身份配对**） |
| ② H 车道 | `:2234-2259` | 记录在 `g_copyq` | HUDless 降采样+PQ → 稀疏码流（present 之后跑，帧内 0 pass） |
| ③ MV/Depth 编码 | `:2202-2232` | `g_copyq` | typed 无损码流（本地编码 + 一次 bulk copy） |
| ④ 元数据 | `:1699-1760` | CPU | `g_meta`：`frame_key / qpc_us / qpc_ms(=Evaluate 时刻) / frame_time_ms / flags / camera` |
| ⑤ patch（旧路径） | `:2261-2289` | `g_copyq` | `MGPU_H_MODE=0` 才走；默认走 ② |

> **契约**：`on_record` 只**记录**，不提交、不等待；游戏线程此后继续渲染/呈现。

### 1.3 发布（`api_present`，`xm_producer_win.cpp:1926-2517`）

| 步骤 | 位置 | 关键点 |
|---|---|---|
| ① credit 观测 | `:1970` | 不等待；喂 `link`（= 端到端延迟，见 §4.2） |
| ② 限帧 | `:2033-2043` | **唯一速率权威**；`engage` 见 §4.1 |
| ③ credit 闸门 | `:2056` | 领先量超出时等（≤50ms），超时丢帧 |
| ④ 选槽 | `:2066-2076` | `g_rec_slot`（记录阶段已 claim）或 `pick_slot` |
| ⑤ 记录/提交 | `:2095-2348` | **DIRECT 队列 `g_copyq`**：编码/缩放/H 车道 + 拷到 staging；`Signal(copy_done)` |
| ⑥ DMA | `:2311-2342` | staging → 跨卡槽用 **COPY 队列 `g_dma_q`**（33MB 级拷贝不能放 3D 引擎） |
| ⑦ 元数据先写 | `:2367-2386` | `frames[slot] = g_meta`；最后写 `frames_published = seq` |
| ⑧ slot fence 最后 Signal | `:2389-2394` | 顺序不可换：消费端看到 fence 完成时元数据必须已在 |

---


---

## 2. 传输的"读"契约（消费端凭什么安全）

| 资源 | 谁写 / 何时 | 消费端如何确认 |
|---|---|---|
| `streams[].{width,height,format,codec,slots}` | `ensure_slots_impl` | 会话/世代（`poll_reinit`） |
| `frames[slot]` 元数据 | §1.3-⑦（CPU） | 先读 `published`（fence 值）再读其它字段 |
| 槽内容（MV/Depth/H） | §1.3-⑤⑥（GPU） | `ring.fence(slot)` ⇒ `h.queue->Wait(...)`（GPU 侧） |
| 槽可复用（回压） | `ack_publication` | 生产端 `pick_slot` 只复用已 ack 的槽 |


## 3. 消费侧：补帧处理 → 补帧呈现

### 3.1 采集与配对（`host_pipeline_win.cpp` stage_capture）

| 步骤 | 说明 | 本轮修正 |
|---|---|---|
| ① 节拍 | 必须以"新 publication"为节拍，不能以"有新颜色"为节拍 | WGC 按面板速率（120Hz）**重复交付同一帧颜色**；按颜色计数会把同一 publication 消费 k 次 ⇒ 每批 Present k 次 ⇒ 往 120Hz 灌 ~460 帧/s（实测 `dup=2.5×10⁷`） |
| ② 配对 | `dt = colour_ms - pub_ms`，要求 `-2 ≤ dt ≤ 250`，取 **dt 最小者**（照 lock_frame `110_pair_dump.inc:24`） | 原来用 `acquire_next`（FIFO/追最新），颜色与 MV 稳定差 1–2 帧 ⇒ 错位/重影 |
| ③ 重复丢弃 | 同一 publication 的重复颜色 ⇒ Skip（= lock_frame 的 `lp.duplicate`） | 否则一帧被消费多次 |
| ④ 1X 恢复 | 配对成功也必须清 `mv_starve1x` | 原来只在 `acquire_next` 成功分支清 ⇒ 启动饿一下就**永久 1X**（"没有补帧、帧率=原生"，库 present 返回 -4） |

### 3.2 异步处理（worker，`q_prep` = COMPUTE 队列）

| 步骤 | 位置 | 队列 | 备注 |
|---|---|---|---|
| colour 抓取 | `drain_game` | D3D11 拷贝 | 最多取 4 帧、只留最新 |
| convert | `colour_bridge_win.h::convert` | `q_prep` | 1 dispatch（8×8），双 sink A/B |
| decode MV+Depth | `xm_consumer::copy_to_local` | `q_prep` | typed 直写 `mv_local_[p]`（Hillis-Steele 8 步），**结束状态 COMMON** |
| up2 | 仅 `ssw != W` 时 | `q_prep` | 100% 传输时跳过（C-1） |
| sink→realTex | `stage_record_own(do_exec=false)` | **COPY 队列** | 纯拷贝（L4）；`Wait(prep_fence)` + `Wait(上一批 B)` |
| 交接 | `pf_q.fill` | — | 深度可配（`MGPU_PF_DEPTH`）；深度 2 需 `wait_room()` **先等位置再动手** |

### 3.3 呈现（presenter 主线程）

| 步骤 | 说明 | 本轮修正 |
|---|---|---|
| ① 等 copy | `h.queue->Wait(copy_fence)` | GPU 侧，不阻塞 CPU |
| ② **Execute** | `stage_record_own(do_exec=true)` → `own_presenter_execute` | **必须在 presenter**：XeFG 的 Execute 是有 history 的状态机，与 4 次 Present 必须串行（39 §16）。原来在 worker ⇒ history 跑到屏幕前面 ⇒ 重影/闪烁/撕裂 |
| ③ k 次 copy+Present | `own_presenter_present` | 每帧：`GetCurrentBackBufferIndex` → copy → `Present(1,0)` |
| ④ ack / credit | `ack_advance(sl.mv_seq)` | 见 §4.3 单调性修正 |

---

## 4. 棘轮收敛 → 定 k → 限帧 → 稳态

### 4.1 `engage` 的条件（`producer_limiter.h:87-108`）

```
fg_engage  = limiter_should_engage(pace.valid && state∈{Run,Measure} && ack_fresh)
cap_engage = cap_on && pace.valid && ack_fresh
engage     = fg_engage || cap_engage
ack_fresh  = ack_valid_ && (now - last_ack < 200ms)
ack 刷新    = presented_seq 变化
```

> **本轮错误 1**：consumer 写 `presented_seq` 用的是 `sl.fg_pid`，而它**只在库路径**赋值；
> own 路径恒 0 ⇒ `ack_valid_=false` ⇒ **限帧器从不 engage**（真机 `limcalls=32 / engoff=32`）
> ⇒ 游戏自由跑到 44fps，`in` 永远回不到 30。修：own 模式写单调计数（`present_seq_n`）。

### 4.2 credit 的窗口（`xm_producer_win.cpp:400-425`）

```
link     = df_presented_qpc - frames[consumed].qpc_us   ← 端到端延迟，不是往返
inflight = f(link)（auto 时 4~5）
if (head - consumed > inflight) 等 ack（≤50ms，超时丢帧）
```

> `link` 含"配对滞后 + 消费端流水线"，`inflight` 天然偏大；限帧器恢复后它应退成
> "很少触发"的安全网（实测 `waits=0~1 wait_avg=0`）。

### 4.3 ack 的单调性（`host_common_win.cpp::ack_advance`）

> **本轮错误 5**：配对会让 `mv_seq` 非单调，而这里有 `if (seq <= df_presented_seq) return;`
> ⇒ **ack 完全停摆** ⇒ 生产端判 consumer 已死（`credit: dead=1`、`lead` 涨到 404）
> ⇒ credit 关闭 + 相位退化成 Standalone ⇒ 游戏自由跑。修：心跳每次刷新，水位只前进不后退。

### 4.4 定 k 与稳态

| 机制 | 位置 | 现状 |
|---|---|---|
| 棘轮（1X → MEASURE → RUN） | `fsm.h` / `consumer_control.h` | `MGPU_HOST_FG_K>0` 时跳过（固定档） |
| k 决策 | `k_band_vsync.h`（`k·in ∈ [0.92C, C]`，只上探） | `PRESENT_OWNER=ours` 时 kmin=kmax=4 锁死 |
| 限帧 tick | `producer_limiter.h`：`tick = k·1e6/C`（headroom=0） | 实测 `acc_p50=33329~33347µs` ✅ |
| credit 兜底 | `credit_gate.h` | 稳态 `waits≈0` |

---

## 5. 本轮真机抓到的错误清单（按发现顺序）

| # | 错误 | 代码位置 | 症状 | 状态 |
|---|---|---|---|---|
| 1 | `presented_seq` 恒 0 ⇒ 限帧器不 engage | `host_present_win.cpp` stage_present | `in` 33–44，永远回不到 30 | ✅ 修（单调计数） |
| 2 | 按"新颜色"当节拍 ⇒ 同一 publication 被消费 k 次 | `host_pipeline_win.cpp` stage_capture | 抖动+重影+闪烁+掉帧（灌 460 帧/s） | ✅ 修（等新 publication） |
| 3 | `acquire_next`（FIFO）使颜色与 MV 差 1–2 帧 | 同上 | 重影/错位/迟滞 | ✅ 修（按 lock_frame 规则配对） |
| 4 | 配对成功不清 `mv_starve1x` | 同上 | 永久 1X：无补帧、帧率=原生、库 `-4` | ✅ 修 |
| 5 | ack 要求 `seq` 单调，配对后回溯 | `host_common_win.cpp::ack_advance` | `credit dead=1`、`lead` 无界增长、限帧器关闭 | ✅ 修 |
| 6 | 库路径 tag 用从未写过的 `up2` | `host_present_win.cpp` stage_record_submit | 库 `-4` ⇒ **完全不插帧** | ✅ 修（100% 时 tag local） |
| 7 | `uiComposition` 无条件=1 且不给真 hudless | `own_presenter_win.cpp` | "两张大小不同的画面叠加" | ✅ 修 + `MGPU_OWN_UI_MODE=1` |
| 8 | `Execute` 在 worker，与 Present 并发 | `stage_record_own(do_exec)` | 重影/闪烁/撕裂（库 history 超前） | ✅ 修（搬到 presenter） |
| 9 | `up2[4]` 初始化被关在 `if (prefetch_on)` 里 | `host_init_win.cpp` | 关预取时 up2 全空 ⇒ 丢帧/闪烁 | ✅ 修（无条件初始化） |
| 10 | `realTex` 声明 4 格、创建仍 2 格 | `own_presenter_win.cpp` | `Execute` 拿到 `cur=nullptr` ⇒ `-4` ⇒ **剧烈闪烁** | ✅ 修 |
| 11 | 本地 MV/Depth 的状态 from 写成 COPY_SOURCE | `own_presenter_win.cpp` | 库看到非法状态（同类 `-4`） | ✅ 修（COMMON，且用完还原 COMMON） |
| 12 | 深度 2 下 `up2`/`realTex` 被"下一批 prep"覆盖 | 多处 | 错位+撕裂 | ✅ 修（4 格环 + `wait_room`） |

---

## 6. 剩余的结构性取舍（不是 bug）

**颜色来自 WGC，而 WGC 永远比 MV 晚到 10–70ms** ⇒ 消费端对"下一批"的准备必然 JIT：

| 选择 | 结果 |
|---|---|
| `MGPU_PF_DEPTH=1` | `take≈11–17ms` 刚好赶上 ⇒ 任何抖动丢**整批** ⇒ 顿挫 |
| `MGPU_PF_DEPTH=2` | 不丢批、`rpp 1.00`，但多存一批 ⇒ **+33ms 延迟** |

要同时拿掉两者只有两条路：

1. **颜色也走链路**（不用 WGC）：生产者把 backbuffer 一起编/拷过去，颜色与 MV 同时到达
   ⇒ prep 不再 JIT ⇒ 深度 1 也不丢批、无额外延迟。代价：+33MB/帧（与 MV+Depth 同量级），
   颜色必须无损（R10 码流）。
2. **把批内工作量压到 ≪ JIT 余量**：协议 v5（变长 tile + TileLen）把 MV/Depth 解码从
   66MB 降到压缩后的量；实测 `dec+up2=5~10ms` 是 JIT 余量的大头。

延迟的另一半来自**链深**：own 模式 `bufs=8 + maxlat=6`（最多 6 帧排队 ≈ 50ms）。
lock_frame 用 `buffers=2 + maxlat=1` 正是为了压这个；我们因为"每批 k 次 Present"
才不敢用（实测 `maxlat=1` 会把 4 次 Present 全变硬阻塞：`take` 7.7ms、`out_meas` 18.5）。

---

## 7. 决定性取证（2026-12-12）：MV 是零 ⇒ 插值帧 = 真实帧

一次性读回（`MGPU_OWN_DIAG=1`，第 120 批，批末读 1 个像素）：

```
[diag] real=CBD330D3 out=CBD330D3 | mv[0..3]=00000000 00000000 00000000 00000000 | lastMv=00000000
```

| 观察 | 含义 |
|---|---|
| `out == real`（**逐位相同**） | XeFG 的"插值帧"就是真实帧的拷贝 |
| `mv[0..3]` 全 0 | 四个 parity 的 `mv_local_` **都是零**（D3D12 纹理零初始化 ⇒ 很可能从未被写） |

⇒ **所有"重影/错位/闪烁/重复 3 次"的根因是同一个：喂给 XeFG 的运动矢量为零。**
零 MV 时任何插值都退化成恒等（复制当前帧），于是：
- 视觉上 = 一帧重复 k 次（内容仍是 30fps，尽管面板刷了 120 次）；
- 我们前面所有呈现层的工作（串行化、4 格缓冲、maxlat、定相）都是在追一个**数据**缺陷。

### 7.1 数据链路上 MV 可能丢的三个点

| 点 | 位置 | 判据 |
|---|---|---|
| ① 生产者未编码/未拷进槽 | `xm_producer_win.cpp:2202-2232`（`encode_to_slot_staged`）+ DMA `:2311-2342` | 槽里（跨卡 buffer）前 4 字节为 0 |
| ② 消费者解码没写 | `xm_consumer_win.cpp::copy_to_local` → `decode_to_local` | 槽非 0 但 `mv_local_` 仍为 0（dispatch 的 W/H 为 0 或 PSO 未选中也会"成功但无写"） |
| ③ 喂错资源 | `host_present_win.cpp` 的 C-1/C-2 分支 | `mv_local_` 非 0 但 `Execute` 收到别的纹理 |

已排除：`mv_on=true`（`MV/Depth from xm ring: … 3840x2160`）、无 `UNSUPPORTED`、无
`codec: no typed decode`、`Execute` 返回 0、无 `MV/Depth copy+upscale failed`。

**下一步（唯一）**：在消费者侧读回**生产者的槽**前 4 字节（`ring.slot_mv(slot)`，码流模式下是
buffer），与 `mv_local_` 一起打印 —— 一次就能区分 ① 和 ②。

---

## 8. 诊断第二轮：`mv=0` 的两点修正（2026-12-12）

| 观察 | 修正后的含义 |
|---|---|
| 生产者整份日志里 `UNSUPPORTED: source format is not 32-bit/pixel (wide depth …)` **只出现 1 次，且不在最近 3MB** | 那是**历史会话**的残留；当前会话是 `slots: ok canonical=1 codec=1 slots=16 degraded=0`，canonical 传输**可用** |
| `[diag] real=EB8AAA5B out=EB8AAA5A`（相差 1 LSB） | `Execute` **不是纯拷贝**：插值确实在做，只是运动很弱 |
| 单点采样取在**屏幕正中** | 向前行驶时光流场的**焦点在正中**，那里的 MV 本来就 ≈0 ⇒ 单点读数不能作为"MV 全零"的证据 |
| 生产者槽前 16 字节 = 0 | 那是**左上角 tile**；若该区域是暗部/天空，MV 与像素都可以是 0 ⇒ 同样不能定论 |

⇒ 结论修正：**还没有证据表明 MV 全局为零**。要判定必须看统计量（64×64 块的非零个数与最大幅值），
而不是单点。

已就位的新诊断：`[diag] mv block 64x64 @ (W/4,H/4): nonzero=N/4096 maxabs=M`
（离中心取块，避开光流焦点）。判据：

| 统计 | 结论 |
|---|---|
| `nonzero` 几百~几千、`maxabs` 大（half 位模式，几千~几万） | MV 正常 ⇒ 之前的"重复帧"观感来自**呈现节奏**，不是数据 |
| `nonzero≈0` 且 `maxabs≈0` | MV 真的没有 ⇒ 回到"生产者编码 / 消费者解码"二选一（下一步读 `g_stage[0]`） |

---

## 12. 2026-12-12 收官：FG 输入链"一比一对齐 lock_frame"后的四个真根因

本节是**已确认**结论（都有真机读数），不是推测。

### 12.1 生产端诊断全部走了 stdout（在游戏进程里等于丢弃）
游戏没有控制台：`std::printf` 全部丢失，只有 `dbg()` 会写 `MGPU_LOG_DIR` 的日志。
⇒ 之前"没有 `[codec]` 行 ⇒ 没在编码"的推论**全部无效**。已把 `[trace] mv blk` /
`codec encode_staged` / `stage enc` / `diag src` 一律改成 `dbg()`。

### 12.2 陈旧二进制（本轮最贵的一课）
游戏目录 `bin/x64/xess_mfg_producer.dll` 长期是**旧构建**（fakerFG 从游戏目录加载），
而 `bin/build` 已是新构建 ⇒ "改了代码现象不变"。
已加**部署守卫**：`90_launch_game_L4L5.bat` 用 `fc /b` 逐字节比对 `bin` 与游戏目录，
不一致就自动部署并打印（`[deploy] xxx differs -> copying`）。

### 12.3 本地解码目标必须是**每槽一份**（lock_frame `g_mv_local[slot]`）
原来用"奇偶 4 格环"`mv_local_[p&3]` + L5 预取写另一格 ⇒ "解到哪一格"与"tag 哪一格"
会随批次漂移。已改为 `mv_local_[kMaxSlots]` / `depth_local_[kMaxSlots]`，
`mv_local_at(slot)` 的入参就是**槽号**；`PrepSlot` 增加 `prev_slot`（previous MV/Depth）。

### 12.4 槽缓冲的状态契约是 **COPY_DEST**，不是 COMMON
生产者把码流槽留成拷贝目标；消费者解码前必须 `COPY_DEST → NON_PIXEL_SHADER_RESOURCE`，
解码后**还回 COPY_DEST**（lock_frame `060_frame_io.inc:1002`）。原实现声明 `COMMON`
是假屏障。修复后 **Depth 立刻从 0 变成 4096/4096 非零**。

### 12.5 ★ MV 永远为 0 的真凶：编码器共用一对描述符
`codec_win.h` 只有一个 descriptor heap、SRV/UAV 固定第 0/1 号槽。MV 与 Depth 的
dispatch 记录在**同一张命令列表**上，第二次写描述符覆盖第一次 ⇒ 执行时两次都读到
depth、都写进 depth 的 stage ⇒ **MV 的 stage 从未被写 ⇒ 槽全 0**。
（`lock_frame/modules/060_frame_io.inc:1118` 的注释正是这个坑：separate heap...）
修复：`set_index(fmt)` 为每个格式族分配独立的一对描述符（MV/Depth/UI 各一对）。
真机结果：`[diag3] cur.mv 4096/4096 maxabs=40746`，`cur.dp/prev.mv/prev.dp` 同时非零。

### 12.6 仍未解决：raw `Execute` 路径把第 3 张插值帧写成了第 2 张的复制
k=4 / interp=3，块读回（64×64）：

```
real-out0 = 4075/4096   （不同 ⇒ 库确实在插值）
out0-out1 = 4073/4096   （不同 ⇒ 前两张正常）
out1-out2 =    0/4096   （★ 完全相同 ⇒ 第 3 张是复制）
```

⇒ 每批 4 帧 = [i1, i2, i2, real]，屏上就是**踏步**。
（k=3 的对照实验：`[own] live: k=2 interp=1` —— unlock/Init 只接受 1 或 3，2 被拒。）

下一步（按 lock_frame 一比一）：**FG 输出改走 XeFG 自己的 swapchain Present**
（`g_api.Present`），由库把插值帧直接写进交换链后缓冲并自己 Present，
不再"自建 outputs 纹理 + k 次手动 Present"。这是 lock_frame 唯一还没抄过来的环节。

---

## 13. 2026-12-12 真 MFG（>2x）：mfg-unlocker 的解锁契约（已照做并生效）

来源：`third_party/MFG-Unlocker-main/source/native/xess/xess_mod.cpp:605-636`（`PreparePort`）。

真多帧不是"多调几次模型"，而是**换模型**：

1. `ShaderPort(fg, self, root, vendor)` —— 按适配器 vendor 替换 shader
   （我们真机：`programs:54`、`replacements:5`、保留 2 个 Intel 原版 unet）。
2. `ModelPort(fg, /*portable=*/true, /*reconstructionTexture=*/true)` —— 把 **Intel 的 MFG 模型
   model 15 重标为 model 16**（我们真机 167 处元数据改动），使 XeFG 的 MFG 路径能选到
   真正的多帧模型。注释原文：*"XeFG's 2x model renders the outer outputs at the wrong
   timesteps (smeared)"* —— 即只用 2x 模型时，第 1 张之后都是错的。
3. `AcquireUnlock(fg, ll, keep2x=false)` —— 解锁帧数且**不保留** `fg_keep_2x_model`。
4. 仅 NVIDIA 有第 4 步 `InstallTensorCores`（把 int8 卷积换成 CUDA kernel）；AMD 走 DXIL 端口。
5. 必须**在任何 XeFG context 创建之前**完成，否则 `context_predates_model_publication`。

已从 `lock_frame/xefg_mfg/` 1:1 移植（含 `runtime_layout` + `runtime_payload` + 数据包
`xefg_programs/`：`programs.tsv` + 54 个 `.dxil` + `shaders/`），并接入
`own_presenter` 的两条创建路径（selftest 与真实 create）：

```
[xefg-mfg] shader_port_applied "programs":54,"replacements":5
[xefg-mfg] model_port_applied "donor_model":15,"target_model":16,...,"edits":167
[own] xefg-mfg: ported MFG model 15 -> 16 installed
[own] init accepted: maxInterpolatedFrames=3 (requested 3)
```

**禁止事项（真机教训）**：不要"每张插值帧各调一次 Execute"。两次调用之间没有中间态
光流/重建结果 ⇒ 剧烈**黑闪**。多帧必须由库在**一次**调用里整批生成。

**仍未解决**：单次整批调用（`firstOutput=0/outputCount=0`，与 `ExecuteRange` 的
`wholeBatch` 形态一致）+ ported model 生效，块读回仍是 `output[1] == output[2]`
（4096/4096 字节级相同）。下一步判据：在同一机器上用 **lock_frame 的 4x** 做同样读回——
若它也重复，则受限于本机 `libxess_fg 1.3.1.78` + ported model；若它不重复，差异只剩
**呈现层**（lock_frame 用 XeFG 自己的 swapchain `Present`，我们手写 k 次 Present）。

---

## 14. 2026-12-12 可用态（R27）：平滑 + 稳定 + 无黑闪

### 14.1 黑闪的真因：**假 HUDless**
`own_presenter_execute` 里原来的条件
`p->hudTex[rs] != nullptr && (hudCur != nullptr || p->uiForce)`：
`MGPU_OWN_UI_FORCE=1` 时即使本批 H 车道没产出（`hudCur == nullptr`），也把
`hudTex[rs]`（上一批/未初始化）当作 **HUDless** 交给库合成 ⇒ 那些批**整屏黑**
（真机：周期性剧烈黑闪）。
修复：**只有 `hudCur != nullptr`（本批真的重建出 H）才给 hudless 并开 `uiComposition`**，
与参考实现 `d3d12_provider.cpp:796`（`uiComposition = slot.hasHudless ? 1 : 0`）一致。

### 14.2 黑帧保护
`Execute` 返回非 0 的批次不要呈现未写入的 `outs`（那就是黑帧）：该批全部呈现真帧
（丢一次插值，但不黑）。真机：首批 `Execute FAILED -4`（MV 尚未就绪）只在启动时出现一次。

### 14.3 "踏步"的真因（已修）
不是模型问题，而是**相机常量与指针**：
- view/projection 之前是**全零矩阵**（生产者不发相机矩阵）⇒ 改成**单位 view + 真实投影**
  （对齐 `d3d12_provider.cpp:657-666` / `standalone_policy.h:276`）；
- `motionVectorScale` 改成 `NgxDlssgMotionScale = mvec * target/motion`；
- `ExecuteParams` 与 `outputs` 指针数组原来是局部变量，函数返回即悬空 ⇒ 改为
  `OwnPresenter` **成员**（参考实现 `f.exec` / `f.execOutputs` 就是成员）。

### 14.4 配方
`96x_r27_good.bat`（=R22 形态：`uiMode=0 / maxlat=2 / PACE=0 / depth1 / prefetch1 / credit1`）。
真机：`in≈30  pres≈30  pDx≈120  flip≈120Hz`，肉眼平滑稳定，无黑闪。
ported MFG model 默认关闭（`MGPU_MFG_PORT=1` 可 A/B）；开启后在本机仍出现整屏黑，
说明该 port 与 `libxess_fg 1.3.1.78` + RX6750（AMD）的组合尚不成立。

---

## 15. 2026-12-12 4x 判定（客观测量）：**当前是 2x，不是 4x**

### 15.1 判定方法（可信的读回）
`[diag3] 4X-CHECK` 在**画面中心**取 64×64 块，把 `real / out0 / out1 / out2 / prevreal`
用**互不重叠**的偏移各拷一份（旧版存在 `real(0..16383)` 与 `cur.mv(8192)` 重叠的 bug），
然后算平均绝对差（R10G10B10A2 拆 10/10/10）与"差>8 的像素数"，最后给出
`4X-VERDICT: TRUE-4X | NOT-4X`（三帧两两都要明显不同才算真 4x）。

真机结果（多轮一致）：

```
mad real-out0 = 270~493 (4096/4096)   ← 插值帧 ≠ 真帧（说明确实在插值）
mad out0-out1 =   0.0   (0)           ← out0 == out1 **完全相同**
mad out1-out2 =   0.0   (0)           ← out1 == out2 **完全相同**
4X-VERDICT: NOT-4X
```

⇒ 库**只生成一张**插值图，然后复制进所有 outputs。屏幕上 120 次显示里只有 60 张唯一画面
（所以"平滑"但**不是 4x**）。

### 15.2 已逐一排除的原因（都有真机读数）
| 试验 | 结果 |
|---|---|
| `Init(maxInterpolatedFrames = 3)`（=请求值） | `NOT-4X` |
| `Init(maxInterpolatedFrames = 5)`（=容量，对齐参考 `kMaxGenerated`） | `init accepted=5`，仍 `NOT-4X` |
| `ExecuteParams.interpolatedFrames = 3` + 3 张 outputs | 仍 1 张 |
| `firstOutput/outputCount`：`0/0`（整批）与 `i/1`（逐帧） | 都 `NOT-4X`；逐帧多次调用还会**剧烈黑闪**（两次调用间无中间态光流） |
| `ModelPort(15→16) + ShaderPort(54 程序, 351×8 重建) + keep2x=false` | port 全部生效（`shader_supplied` 覆盖 351*），仍 `NOT-4X` |
| 解锁容量 `AcquireUnlock(n=5)` | 仍 `NOT-4X` |
| 内部 live count setter（RVA `0x21B860`，返回 0；init 一次 / 每批一次） | 仍 `NOT-4X` |
| XeLL `xellSetGeneratedFramesCount(ctx, fid, 3)`（含 `xellD3D12SetAppQueue`） | 首次返回 0 之后 **-4**（XeLL 帧循环未驱动） |
| `xefgSwapChainSetNumInterpolatedFrames(ctx, 3)` | **-1000**（抛异常：它要的是 swapchain 句柄，不是 context） |

### 15.3 结论
"每批生成几张"这个开关**只存在于 XeFG 的 swapchain API 路径**上
（`xefgSwapChainSetNumInterpolatedFrames` + `xefgSwapChainSetLatencyReduction(xell_ctx)`
+ XeLL 的 `xellSetGeneratedFramesCount`），而我们的自持呈现走的是 **context API**
（`xefgCreateContext/Init/Execute` + 自己 k 次 Present）——这条路上库**恒为 1 张**。

⇒ 想要**真 4x**，必须把 FG 输出切到库的 swapchain 呈现（lock_frame 的路径，
`g_api.Present`），代价是 Present 由库接管（历史实测批延迟 ~36-42ms，帧率约 96-100）。
若继续自持呈现，物理上限就是 **2x**；此时 `k=4` 只是把 2 张唯一画面重复 4 次，
更合理的设置是 `k=2`（30→60 唯一帧）。

---

## 16. 2026-12-12 真 4x 的可行方案（OptiScaler / MFG-Unlocker 的做法）

### 16.1 参考实现的确切调用序列（`OptiScaler/OptiScaler/framegen/xefg/XeFG_Dx12.cpp`）
```cpp
 93:  xefgSwapChainD3D12CreateContext(device, &_swapChainContext);      // swapchain 句柄
116:  xefgSwapChainSetLatencyReduction(_swapChainContext, xellContext); // 绑 XeLL
356:  params.maxInterpolatedFrames = intTarget;                          // Init 用目标值
390:  xefgSwapChainD3D12InitFromSwapChainDesc(_swapChainContext, hwnd, &scDesc, ...);
768:  xefgSwapChainSetNumInterpolatedFrames(_swapChainContext, targetCount);  // ★ 真·张数
932:  xefgSwapChainSetPresentId(_swapChainContext, frameId);
```
⇒ **N>1 只能通过 swapchain 句柄设置**；context 句柄（我们自持呈现用的）没有这个入口，
`xefgSwapChainSetNumInterpolatedFrames(context, n)` 直接抛异常（实测 -1000）。

### 16.2 我们项目里**早就实现了这条路径**
- `XessFgBackend::set_interp(n)` → `xefgSwapChainSetNumInterpolatedFrames(swapchain, n)`
  （`src/fg/xess_fg_backend_win.cpp:520`）
- 调用点：`src/runtime/host_init_win.cpp:697`，`n = fg_k - 1`
- 即"库呈现"路径（`MGPU_PRESENT_OWNER=0`）本身就具备真多帧能力。

### 16.3 实测（`96x_r29_lib.bat` = PRESENT_OWNER=0 + k=4）
```
log: interp=3 / k=4 auto / fg: InitFromSwapChainDesc ok
真机: in=30.3  pres=24  pDx=94  flip=120.4Hz   ⇒ pDx/pres ≈ 3.9 ≈ k=4
      present = 45.32/57.60/57.60 ms   rpp=1.45   band=[2,4]
```
⇒ **库确实每批生成 4 帧并 Present**（真 4x 的能力已验证），
剩下的唯一问题是节奏：库的 Present 每次要 **1.45 个刷新周期**（rpp=1.45）⇒
每批 45ms ⇒ 22~24 批/秒 ≈ 90fps，而不是 120。

### 16.4 结论
- **有解决方案**：`MGPU_PRESENT_OWNER=0` + `k=4` + `set_interp(3)`（已实现、已跑通）。
- 与"自持呈现 120Hz"的取舍：自持呈现上限 2x；库呈现能真 4x，但当前只有 ~90fps，
  瓶颈是库 Present 的 rpp（1.45）——需要按 41/42 文档的 VRR/tearing/队列深度配方再调。
- 下一步建议：在库呈现路径上做 `rpp→1.0` 的调音（`ALLOW_TEARING`、`MGPU_FG_MAXLAT`、
  固定 k=4（现在 `band=[2,4]` 会自动降到 3，日志里出现过 `interp=2`）。

---

## 17. 2026-12-12 自持呈现的致命阻塞：`Execute` 恒 `-4`（ok=0）

### 17.1 真机证据（分类计数，每 120 批一行）
```
[own] exec stats: batches=840 ok=0 fail=840 (A_noPrev=1 B_sameMv=839) sameMv=840 havePrev=1
[own] exec ptrs: mv=…66BA60 prevMv=…66BA60 depth=…66D070 prevDepth=…66D070
                 real=…65F3D0 prevReal=…661FF0 rs=0 prevRs=3
```
⇒ **Execute 一次都没成功**；喂给 XeFG 的 **MV/Depth 资源每批都是同一张**
（`previous.motionVectors == current.motionVectors`），而颜色是真两帧 ⇒ **混搭对** ⇒
`-4 (ERROR_INVALID_ARGUMENT)`。之前所有 `4X-VERDICT: NOT-4X` 都是**失败批的旧 outs**，
不可信；"平滑"观感来自"4×重复真帧"。

### 17.2 参考实现的输入模型（必须一比一照抄）
`d3d12_provider.cpp:76-91` / `585-629` / `785`：
- **两个 Slot**，每个 Slot 持有**自己的** backbuffer / depth / motion / hudless **副本**
  （`EnsureSlotInputs` → `ChooseCopy`，输入用 `CopyResource` 拷进 Slot 的纹理）；
- `previous = prior slot`（另一个 Slot），因此 `previous.*` 与 `current.*` **必然不同资源**；
- 只有 `reset` / 输入种类变化 / 首帧时才 `previous = slot`（整帧 self-pair）。

我们的差距：`host_present_win.cpp:160-189` 取 `h.ring.mv_local_at(sl.mv_slot)` 与
`sl.prev_slot` 的同名本地纹理，实测**两张指针相同**（`sameMv=840/840`），说明
"每槽一份的本地解码目标"并未真正按槽轮换（或 `sl.mv_slot`/`prev_slot` 没有推进）。

### 17.3 下一步（按优先级，全部可本地验证）
1. 在 `stage_prepare`/`stage_record_own` 打一行：`mv_slot / prev_slot / mv_local_[0..3] 指针`，
   确认槽位是否真的在推进、本地纹理是否每槽独立；
2. 若槽位没推进 → 修 `PrepSlot.mv_slot` / `prev_slot` 的赋值（`h.prev_mv_slot`）；
3. 若本地纹理不独立 → 按参考实现改为 **2 Slot × 各自副本**（或 4 槽环），并保证
   `previous != current`；
4. 以 `[own] exec stats` 的 **ok>0** 作为唯一验收条件，然后再看 `4X-VERDICT`。

### 17.4 ★ 已定位到最底层：**消费者根本没在推进槽位**
诊断输出（`host_present_win.cpp` 的 `[own] slots:` 行）：
```
nsl=16  mv_slot=0  prev_slot=0  up_idx=3
qpc[0..3]  = 0 0 0 0            ← 所有槽的 frame_qpc_ms 都是 0
published  = 0                  ← 消费者看到的 frames_published 一直是 0
pair_last_seq = 0               ← 时间配对一次都没命中
cap_qpc_ms = 67745187           ← 颜色时间戳有效（WGC）
```
⇒ `h.ring.slots()=16`（映射是通的、本地纹理 [0..3] 也确实是 4 张不同纹理），
但**帧元数据全是 0**：
- `frame_qpc_ms(s)==0` ⇒ `stage_prepare` 的时间配对循环永远找不到候选；
- `published()==0` ⇒ `acquire_next` 拿不到新槽 ⇒ `mv_slot` 恒为 0；
⇒ 每批都重新 tag **同一张 slot 0 的旧 MV/Depth**，而颜色来自 WGC 一直在变
⇒ 「颜色两帧 + MV 同一张」⇒ `Execute = -4` 永久。
生产端确实写了 `g_c->frames_published = g_seq`（`xm_producer_win.cpp:2568`），
所以是**消费者眼中的控制块与生产者写的不是同一份（generation 过期 / 未重新打开）**，
或 `frames[].qpc_ms` 未被生产端填（`f->frame_qpc_ms` 为 0）。

**下一步（唯一正确方向）**：
1. 两边各打一行 `XmControl* / generation / frames_published` 做对照；
2. 修消费者在 generation 变化时的重新打开（`poll_reinit`），并确认
   `frames[slot].qpc_ms` 由生产端填充（若 `f->frame_qpc_ms==0` 则改用 `qpc_us_now()` 兜底）；
3. 验收：`published()` 单调增长 + `mv_slot` 轮换 ⇒ `[own] exec stats` 的 **ok>0**。

### 17.5 ★★ 已定位并修复的**总根因**：UI 流被当成"必须"，关掉它让整个传输停摆
诊断链（真机）：
```
rec dbg: marker_on=1 dev=… list=… cmdopen=1 slots_state=-1     ← 传输被判不支持
record: transport disabled - UNSUPPORTED no hudless patch stream
```
`xm_producer_win.cpp:957-968` 在 canonical 模式**硬性要求 patch(UI) 流**；我们按用户要求
`MGPU_UI_PATCH=0` 关掉 UI 通路后，生产者直接 `declare_unsupported` ⇒ **`frames[slot]`
元数据、MV/Depth 拷贝、marker 全部停止** ⇒ 消费者看到全 0 元数据 ⇒ 配不上 ⇒ `Execute` 恒 `-4`。

修复：
- 生产者：`if (g_ui_patch && (!ui_on || ui_slots == 0u))` 才判不支持（UI 流改为**可选**）；
- 消费者：`check_canonical` 不再自行要求 UI 槽（由生产者的 `unsupported` 权威判定）；
- 测试同步：`test_xm_protocol` 改为"无 UI 流也合法"。
真机结果：`slots_state=2`、`UNSUPPORTED=0`、`marker dbg: on=1 ready=1 cmdopen=1`。

### 17.6 时空码（marker）配对：机制已按 lock_frame 对齐，仍差 float16 盖章
已对齐的细节：
| 细节 | 状态 |
|---|---|
| payload = **seq12 + ms12**（4096ms 回绕） | ✅ 改为 12 位毫秒，测试同步（56/56 通过） |
| 匹配 = `frame_id&0xFFF == seq12` 且 ms12 环差 ≤120ms，取 published 最大，歧义放弃 | ✅ 直接引入 `src/mgpu_pair_core.h` → `mgpu_pair::find_exact` |
| 盖章 = **四角**冗余 | ✅ producer 四角；consumer 读四角、任一有效即采用 |
| 重复判定 | ✅ 按 published 单调 |
| **后缓冲格式** | ❌ 真机是 **`R16G16B16A16_FLOAT`(DXGI 10)**，现有 marker 只支持 BGRA8/RGBA8/R10，且 shader 是 `RWTexture2D<uint>`（32bit/像素），float16 需要 64bit/像素 |

**剩余工作（唯一）**：为 `R16G16B16A16_FLOAT` 加盖章路径
1. 新 shader `RWTexture2D<float4>`，写 `float4(c0,c1,c2,c3)/255.0`（float16 能精确表示 0..255 整数）；
2. 4 字节码拆成 4 个通道值写入；解码侧按 `round(v*255)` 复原；
3. 消费者 WGC 抓到的 float16 帧是 **8 字节/像素**，`marker_from_rgba` 需按格式分派；
4. `marker_log` 改走 `dbg()`（`printf` 在游戏进程里不可见，失败原因看不见）。

---

## 18. 2026-12-12 收官：时空码已工作，配对 100%

### 18.1 已完成（真机验证）
| 项 | 结果 |
|---|---|
| 盖章 | **`sum: stamped=3598 skip_fmt=0 skip_other=0`** —— 每帧都盖，四角各一个 6×6 块 |
| 实现方式 | **一次全屏图形 pass**（VS 全屏三角 + PS 用 SV_Position 放置四角并 discard 其余），RTV 直接建在后缓冲上 ⇒ **格式无关**（R16G16B16A16_FLOAT 也能画）。CSO：`shaders/xm_marker_vs.cso` / `xm_marker_ps.cso`（fxc 编好，启动器自动同步到游戏目录） |
| 配对 | **`[pair] marker: hits=30 misses=0 dup=2`** ⇒ 命中率 **100%**（> 99.8% 要求） |
| 元数据 | `qpc[0..3] = 884140 884171 883671 883703`（真时间戳）、`mv_slot` 轮转 |
| 混搭对 | `sameMv ≈ 0` —— previous MV 已正确 ≠ current |

关键修复链（本轮）：
1. **UI 流可选**：`MGPU_UI_PATCH=0` 曾让生产者判 `UNSUPPORTED`（`slots_state=-1`）⇒ 元数据/MV/marker 全停；
2. producer 的 `frames[].qpc_ms` 在游戏不给 `frame_qpc_ms` 时回退 `GetTickCount64()`；
3. marker：payload **seq12+ms12**、**CRC-8**、**四角 6×6**、一次全屏 draw；`cso_load` 名不带 `.cso`；
4. 消费者解码：`R16G16B16A16_FLOAT`(8B/px) + 6×6 块 min/max 阈值 + XOR 0x5A + CRC 校验；
5. 配对引入参考的 `mgpu_pair::find_exact`（seq12 精确 + ms12 环差 ≤120ms + published 最大 + 歧义放弃）。

### 18.2 仍未解决：`Execute` 恒 `-4`
失败参数已全部正确（`prev≠cur`、`prevMv≠cur`、尺寸一致、`uiComp=0`、`uiMode=1`），
而**自检里的 Execute 是成功的**（`selftest OK ... exec=0(0.52ms) interp=3`）。
自检与批内的差异只剩：
| 项 | 自检（成功） | 批内（-4） |
|---|---|---|
| MV 资源 | `R16G16B16A16_FLOAT` | `R16G16_FLOAT` |
| Depth 资源 | **`D32_FLOAT`** | `R32_FLOAT` |
| 状态 | 常驻 `stIn`(SR) | 已改为常驻 SR（仍 -4） |

⇒ 下一步直接验证"格式"假设：把批内 MV 解码目标换成 **RGBA16F**、depth 换成 **D32_FLOAT**
（或在 Execute 前做一次 R16G16F→RGBA16F / R32F→D32F 拷贝），若 Execute 转为 0，则根因确认。










## 19. 2026-12-12 结案：`Execute` 是**另一个 API 家族**，OptiScaler 里根本没有它

问："OptiScaler 里有答案吗？" —— **有，答案是"别用 Execute"**。

### 19.1 逐行核对 OptiScaler（`framegen/xefg/XeFG_Dx12.cpp`）

它对 `libxess_fg.dll` 的**全部**入口（`grep XeFGProxy::`，去重）：

```
D3D12CreateContext / D3D12GetSwapChainPtr / D3D12InitFromSwapChainDesc /
D3D12TagFrameResource / SetEnabled / SetNumInterpolatedFrames /
SetPresentId / SetUiCompositionState / TagFrameConstants /
SetLatencyReduction / SetLoggingCallback / EnableDebugFeature /
GetProperties / Destroy
```

- **全文没有 `Execute`**（`grep -rn Execute` 只命中 `ExecuteCommandLists`，即 D3D 自己的调用）。
- 每帧契约是：`TagFrameConstants` → `SetPresentId` → `D3D12TagFrameResource(BACKBUFFER)`
  → 交给库的代理链 **`Present()`**，插帧由库在 Present 内部完成。
- `SetEnabled(handle, true)` 在 init 之后就要调（`XeFG_Dx12.cpp:410/543/597`），
  切链/重建后要**重新**置 true。
- 裸上下文（没走 swapchain init）**只有一种用途**：`GetProperties` 读
  `maxSupportedInterpolations`（`QueryMaxInterpolationCount()`，第 39-73 行），读完立刻
  `Destroy`。SDK 头 `xefg_swapchain.h:339` 原文：*"When called before the proxy swap
  chain initialization, this function will only report `maxSupportedInterpolations`"*。

### 19.2 由此得到两个家族（这是本项目的关键认知）

| 家族 | 入口前缀 | 本项目用法 | 真机结果 |
|---|---|---|---|
| **swapchain 家族** | `xefgSwapChain*`（`D3D12CreateContext` / `InitFromSwapChainDesc` / `SetPresentId` / `TagFrameConstants` / `TagFrameResource` / `Present`） | `src/fg/xess_fg_backend_win.cpp`（`initdesc`/`tag`/`tagres`/`setid`/`enable`/`setint` 全部已解析） | **能用**：`pDx/pres≈3.9` |
| **context 家族** | 我们 profile 的 `createContext`/`init`/`execute`/`destroy`（RVA+witness 表） | `src/runtime/own_presenter_win.cpp` | `Init=0` 但 `Execute` **恒 -4** |

**两个家族的句柄不可混用**（实测）：拿 context 家族的句柄去调
`xefgSwapChainGetProperties` ⇒ 库的 validator **直接抛 C++ 异常**（我们的 SEH 兜成
`rc=-1000`，`has_fn=1` 证明导出解析成功、是库自己拒的）。这也反证了 `Execute`
所在的家族是**另一套、且没有任何参考实现**的接口 —— 继续在它上面试参数是死路。

### 19.3 本轮顺带修掉的真 bug

`own_presenter_create` 的 `InitParams` **漏了 node mask**：

```
[own] ip(selftest): ... node=1/1   → Execute = 0
[own] ip(real):     ... node=0/0   → Execute = -4     （visibleNodeMask=0 = 无可见节点）
```

已在真实创建路径补上 `ip.flags=0; ip.creationNodeMask=1; ip.visibleNodeMask=1`
（参数现已与自检、与参考实现 `d3d12_provider.cpp:543` 完全一致；打印可见
`ip(real) node=1/1`）。**但它不是 `-4` 的唯一原因** —— 补上后仍 `-4`，因为根因是 19.2
的家族不匹配。

### 19.4 结论与路线（**已被 §20 推翻，保留作为过程记录**）

> ★ 本节结论是**错的**，别照它做。§20 证明了 MFG-Unlocker **确实**在用 `Execute`
> （`d3d12_provider.cpp:675`），`-4` 的根因是 `p->lastExec` 在 `interpolatedFrames`
> 赋值**之前**被拷贝（值为 0）。修好后 `ok=840/fail=0`，配上 ported model 得到
> `4X-VERDICT: TRUE-4X`。
3. 该路径上要补的三件事（都已具备入口）：
   - `maxInterpolatedFrames = XEFG_SWAPCHAIN_USE_MAX_SUPPORTED_INTERPOLATED_FRAMES`
     （"用库的最大值"，解锁后即 4）—— `xess_fg_backend_win.cpp:368` 已有；
   - init 后 `SetEnabled(1)`，重建后重设 —— `impl_->enable` 已解析（第 517 行）；
   - 运行期 `SetNumInterpolatedFrames` 固定 k=4 —— `impl_->setint` 已解析（第 197 行）。
4. 下一步的全部工作在**上游供给**：`ALLOW_TEARING`、`MGPU_FG_MAXLAT`、固定 k=4，
   把 `rpp` 从 1.45 抬到 ≈1.0。

### 19.5 新增基础设施（可复用）

`mgpu::fg::xefg_internal` 增加 `Properties` + `Api::GetProperties`（按导出名
`xefgSwapChainGetProperties` 解析，`pack(8)`：`maxSupportedInterpolations` @ +0x20）。
注意：**只对 swapchain 家族的句柄有效**；对 context 家族句柄会抛异常（见 19.2）。
将来若要验证"解锁是否把上限抬到 4"，应在 swapchain 家族里 `D3D12CreateContext`
之后、`InitFromSwapChainDesc` 之前调用它。



## 20. 2026-12-12 **结案：`Execute` 恒 -4 的真正根因找到了，且已产出 TRUE-4X**

### 20.1 逐行读 MFG-Unlocker 的 XeFG 代码（它**确实**在用 `Execute`）

上一节说"OptiScaler 不用 Execute"是对的，但 **MFG-Unlocker 用**——就在
`source/native/xess/d3d12_provider.cpp:675`（扮演游戏的 DLSSG provider）和
`vulkan/vk_provider.cpp:524`。这条正是本项目自持呈现的同构路线，
`xefg_internal.{h,cpp}` 就是从它移植的。它的 Init（`d3d12_provider.cpp:537-545`）：

```cpp
init.width/height/format;
init.flags = inverted ? 1 : 0;
init.maxInterpolatedFrames = kMaxGenerated;
init.creationNodeMask = init.visibleNodeMask = 1;
init.uiMode = 0;        // AUTO：按"实际提供的资源"解析（无 hudless ⇒ NONE）
d.api.Init(context, init);
```

每帧（`d3d12_provider.cpp:788-796`）——**关键在赋值顺序**：

```cpp
DescribeFrame(f, previous, f.exec.previous);
DescribeFrame(f, slot,     f.exec.current);
for (i < count) f.execOutputs[i] = f.outputs[i].Get();
f.exec.outputs        = f.execOutputs.data();
f.exec.outputBases    = f.execBases.data();     // ★ 永远非 null
f.exec.interpolatedFrames = uint8_t(count);
f.exec.uiComposition  = slot.hasHudless ? 1u : 0u;
// …… 所有字段填完，最后才
d.api.Execute(f.context, list, f.exec);
```

### 20.2 根因（一行 bug，耽误了两天）

`own_presenter_win.cpp` 里原本是：

```cpp
ep.outputs = p->lastOuts;
p->lastExec = ep;                        // ← 在这里拷走
p->lastExec.outputs     = p->lastOuts;
p->lastExec.outputBases = p->bases.data();
ep.outputBases        = p->bases.data();
ep.interpolatedFrames = static_cast<uint8_t>(interp);   // ← 赋值太晚
```

`ExecuteParams ep{}` 是零初始化的，`p->lastExec = ep` 那一刻
**`interpolatedFrames == 0`**，而带 `interpolatedFrames = 0` 调 `Execute` 就是
`ERROR_INVALID_ARGUMENT (-4)`。真正传给库的是 `p->lastExec`，所以：

- 批路径：`p->lastExec.interpolatedFrames == 0` ⇒ **恒 -4**（`ok=0/fail=840`）
- 自检 / real-ctx 探针：先填完再调 ⇒ **恒 0**

这解释了此前"排除了所有假设"的困惑：格式、UAV 标志、资源状态、配对、独立 list、
XeLL 上下文、live count、node mask **全部无关**。修法：**先把 `ep` 填满，最后才
`p->lastExec = ep;`**（对齐参考实现"填完再交给库"）。

修后真机：**`[own] exec stats: batches=720 ok=720 fail=0`**。

### 20.3 顺带学到：`outputBases` 不能留 null

我给真实 context 加的"一次性探针"最初只填了 `outputs`，
**`outputBases` 留 null ⇒ 也返回 -4**。补上 `bases.data()`（与参考实现一致）后立刻 `0`。
⇒ **`outputBases == nullptr` 本身就是 INVALID_ARGUMENT 的充分条件**，是很好的自检基线。

### 20.4 >2x 还需要 ported multi-frame model（第二个必要条件）

`Execute` 成功后仍是 `4X-VERDICT: NOT-4X`（`out0 == out1 == out2`，字节级相同）——
因为 **libxess_fg 原生模型只做 2x**。MFG-Unlocker 文档（`docs/xemfg.md:90`）原文：
*"every GPU runs MFG Unlocker's port of Intel's multi frame model by default …
`XeFGModel = default` selects XeFG's own 2x model instead"*。

打开端口（`MGPU_MFG_PORT=1`，payload 在 `bin/xefg_programs`）后真机：

```
[xefg-mfg] model_port_install "donor_model":15,"target_model":16,"vendor":4098
[own] xefg-mfg: ported MFG model 15 -> 16 installed
[diag3] 4X-CHECK@center: mad real-out0=6.5(1292) out0-out1=1.9(260) out1-out2=2.9(463) out2-real=3.8(556)
[diag3] 4X-VERDICT: TRUE-4X (out0!=out1:1 out1!=out2:1 out0!=real:1)
```

**⇒ 自持呈现路线真正产出 3 张互不相同的插值帧（k=4）。**
早前"ported model 引起剧烈黑闪"的结论应当推翻：那时 `Execute` 100% 失败，
输出纹理根本没被写过，当然满屏黑/闪。

### 20.5 当前状态（r27_good + MFG_PORT）

```
[own] exec stats: batches=720 ok=720 fail=0
[diag3] 4X-VERDICT: TRUE-4X
[host] rate=0 vrr=novrr mode=V1 in=29.7 out_decl=119.0 flip=120.8Hz rpp=1.40
       present=10.41/34.35/34.35ms comp=8.33ms buf=8 band=[2,4] k=4 FLIP_FIXED
```

剩下的只是**节奏/供给**问题（`present` 峰值 34ms、`rpp≈1.4`、`band=[2,4]` 说明
闸门在 k 之间来回），不再是 XeFG 能力问题。

### 20.5.1 判定方法的坑（重要）

`[diag3] 4X-CHECK` 原来是**一次性**快照，如果那一瞬间画面静止，`out0/out1/out2`
**本来就应该几乎相同**，会误判 `NOT-4X`。已改成**每 600 批复查一次**（`DiagReadback`），
并用递增的 fence 值（原来恒为 1，第二次起会读到旧数据）。同一台机器同一份代码：

```
（运动中）mad real-out0=25.2(3338) out0-out1=14.3(2460) out1-out2=15.4(2684) out2-real=16.2(2598)
          → 4X-VERDICT: TRUE-4X
（静止/黑屏）所有 mad 全 0（连 prev-real 也是 0）→ NOT-4X（无效样本）
```

⇒ **判定 4x 必须在有运动的画面上取样**；`prev-real` 也是 0 时说明这一帧根本不可用。

### 20.6 复现配方（当前 GOOD）

`96x_r27_good.bat`：`uiMode=1`、`MGPU_MARKER=1`、`MGPU_UI_PATCH=0`、
`MGPU_OWN_MAXLAT=2`、`MGPU_OWN_PACE=0`、`MGPU_PF_DEPTH=1`、`MGPU_HOST_PREFETCH=1`、
`MGPU_CREDIT=1`、`MGPU_OWN_DIAG=1`、`MGPU_OWN_EXEC_SEP_LIST=1`、

## 21. 2026-12-12 性能：真 4x 走的是**哪个模型**，以及实测代价

### 21.1 模型（MFG-Unlocker 的权威说明）

`source/native/xess/host_unlock.h:40-41`：

> `keep2xModel=false` leaves **`fg_keep_2x_model`** out, so **XeFG remaps its 2x
> model to the MFG model for more than one generated frame** (the game route
> publishes the **ported model 16** for it).

`host_port_policy.h:16-19` 里同样写明：这种解锁"leaves out the 2x-model site,
so XeFG asks for the **ported model 16** above one generated frame"。

⇒ 两条路线，二选一：

| 路线 | 补丁 | XeFG 实际跑的网 | 结果 |
|---|---|---|---|
| `keep2x = true` | **保留** `fg_keep_2x_model` | Intel 原生 **2x 模型**（所有 count 都用它） | 便宜，但多张输出**重复**（NOT-4X） |
| `keep2x = false` | 去掉该站点 + `model_port` 装 model 15→16 | **MFG（multi-frame）模型** | 一次前向产出多张不同帧（TRUE-4X） |

我们：`xefg_unlock::apply(..., keep2x = !ported)`。`MGPU_MFG_PORT=1` 时
`ported=true` ⇒ `keep2x=false` ⇒ **走 MFG 模型 16**（`xefg-mfg: ported MFG model 15 -> 16 installed`）。
NVIDIA 上 MFG-Unlocker 还会把这个模型搬到 tensor core（`docs/xemfg.md:144-147`），
AMD/双卡没有这条路。

### 21.2 实测代价（自持呈现，补帧卡上，GPU timestamp）

新增 `[own] gpu: exec=..ms`（`D3D12_QUERY_HEAP_TYPE_TIMESTAMP` 包住 `Execute`，
学 MFG-Unlocker `ngx_provider` 的 `TimingRecord`/`GpuTiming`）。真机 3840×2160：

| 配置 | XeFG GPU | 批周期 | 批/秒 | 输出 |
|---|---|---|---|---|
| **k=4**（tearing, maxlat=3） | **26.4ms** | 41.7ms | 24.0 | `out_acq≈96` |
| **k=3**（同上） | **19.2 / 22.7 / 24.7ms** | 33.2ms | 30.1 | `out_acq≈90`（**idle 23ms**，输入受限） |

结论：

1. **用户的判断成立**：4x 的瓶颈是**补帧卡上的 XeFG 本身**，占批周期的 **63%**
   （26.4 / 41.7ms）。k=4 要 120Hz 得 30 批/秒（33.3ms/批），而
   `26.4 + 其余 ~15ms = 41.7ms` ⇒ 必然只有 24 批/秒 ≈ 96fps。
2. **代价不是 k 的线性函数**：k=3→4 只从 ~22ms 涨到 26.4ms（MFG 模型一次前向出多张）。
   ⇒ "每输出帧的成本" 随 k 上升而下降，**k=4 反而是最划算的**；降 k 并不能省多少。
3. `aw=0.00` ⇒ 分配器不需要等 GPU 两批前 ⇒ 队列没有更深地堆；
   `present` p50 4.8(k=3)→7.4~8.3ms(k=4)，`dr`（WGC drain）0.3→2~8ms。

### 21.3 优化点（按预期收益排序，均带落点）

1. **降 XeFG 的工作分辨率（唯一的大杠杆）**：`Init(width,height)` 目前 = 后缓冲 4K。
   MFG 模型的成本≈像素数（26.4ms @4K ⇒ ~6.6ms @1080p）。我们自持呈现本来就
   **把 outputs 拷贝进后缓冲**，所以可以在 1080p/1440p `Init` + 生成，再用一个
   **bilinear blit** 升到 4K 上屏（一次全屏 pass ≈0.3ms）。质量≈"1080p 内容 + 4x 流畅"，
   但要接受插值精度的下降。`ExecuteParams.outputWidth/outputHeight` 是 float 字段，
   说明库本身有"内部尺寸 ≠ 输出尺寸"的概念，值得做 A/B。
2. **砍非 XeFG 的 15ms**（41.7 − 26.4），其中：
   - `dr`（WGC `drain_game`）峰值 **8ms** —— 纯 CPU 侧收帧，跟 XeFG 无关，最容易砍；
   - `present` 4 次/批，p50 7.4–8.3ms（tearing 已降到 5.2–6.4）；
   - k 张输出的 `CopyResource`（4K RGBA16F ×4 ≈ 265MB/批）。
3. **`MGPU_MFG_REPLACE_ALL=1` A/B**：现在保留 2 个 Intel unet
   （`unet_aa016078`, `unet_efbe3788`）。若这两个是 2x 模型的层，全替换可能改变
   `exec` 时间（也可能更贵）—— 一次 A/B 就有数。
4. **`MGPU_OWN_EXEC_SEP_LIST=1` → 0（已实测，收益确定）**：Execute 原来走**独立命令
   列表 + 额外一次 `ExecuteCommandLists`**。真机 A/B（k=4, tearing, maxlat=3）：

   | SEP_LIST | 批周期 | 批/秒 | 输出 | present p50 |
   |---|---|---|---|---|
   | 1 | 41.7ms | 24.0 | 96 | 7.4–8.3ms |
   | **0** | **36.2–37.1ms** | **27.0–27.6** | **108–109** | **5.2–5.6ms** |

   ⇒ 合并回主列表，每批省 ~5ms、多 ~12 输出帧/秒。`96x_r27_good.bat` 已改为 0。
5. **不要指望的**：`XEFG_SWAPCHAIN_INIT_FLAG_HIGH_RES_MV` 在 SDK 头里明确写着
   *"Deprecated. Setting this flag has no effect."*（`xefg_swapchain.h:91`）——
   别再为它花时间。深度侧我们已经是 `R32_FLOAT`（不是 `D32_FLOAT`），
   已经避开了 `ReadableDepthFormat` 注释里说的 "AMD HTILE 被带进每次读取" 的坑。
6. **若只要"好看且占用低"**：MFG-Unlocker 自己的答案是
   `xefg_dynamic_count.h` / `xefg_dynamic_cap.h` —— **按代价动态选 count**
   （每个生成帧必须"赚到"它增加速率的 30%，`kWorth=0.3`），而不是硬顶 k=4。
   我们对应的旋钮是 `band=[2,4]` + `MGPU_HOST_FG_K` 留空走自动。


### 21.4 `dr`（WGC drain）优化：做了什么、为什么吞吐没变

**做了什么**（已落盘，`src/transport/wgc_capture_win.cpp`）：

1. 新增 `WgcCapture::next_latest()`：**抽干帧池但只拷最新一帧**。
   原 `drain_game` 一轮最多调 4 次 `next()`，每次都把整张 4K `CopyResource`
   进环纹理（33MB × 4/轮）。现在旧帧只 `Close()`（WGC 必须回收），
   只有最后一帧进环 ⇒ **4K 拷贝 4 → 1**。
2. `drain_game()` 改为一次 `next_latest()` 调用（`max_frames` 参数保留但不再决定次数）。
3. `emit()` 里 4K `CopyResource` 挪到 marker 读取**之后**（D3D11 只有一个 immediate
   context，`Map(READ)` 会等之前所有已提交命令）。
4. `96x_v4_l4l5.bat` 的 `MGPU_MARKER_READ=1` 改成 `if not defined ...`（否则外层无法覆盖）。

**实测（3840×2160，k=4）**

| 配置 | `dr` | 批周期 | 输出 |
|---|---|---|---|
| 原（4×`next()`，每轮 4 张 4K 拷贝） | 0.3~9ms（峰值 30ms） | 36–42ms | 96–108 |
| 现（`next_latest`，1 张拷贝） | **0.3~0.5ms**（marker 关）/ 21–28ms（marker 开） | 36–37ms | 108 |
| marker 开 + `MGPU_WGC_LAG1=1`（延后一帧） | 22–31ms（**没改善**） | 36–38ms | 104–112 |

**结论（重要，别走回头路）**

1. `dr` 里剩下的 21–28ms **不是拷贝**（单独量 `CopyResource` = 0.01ms），而是
   **`Map(READ)` 强制 flush 后等游戏 GPU 跑完一帧**（游戏 GPU 每帧 ~33ms）。
   把帧延后一轮（`MGPU_WGC_LAG1=1`，从**已合成完成**的帧读 marker）也没用 ⇒
   只要在 CPU 上读回像素，就必然要等那台 GPU 一次。
2. **`MGPU_MARKER_READ` 不能关**：关掉后配对退回"抓取时刻"，实测
   `[pair]` 仍报 hits 但要靠时间窗，**会出现颜色↔MV 错位/撕裂**（用户实测结论）。
   精度必须保留。
3. **吞吐为什么没变**：`exec`（XeFG GPU）= 26.4ms/批，批周期本来就被 GPU 卡在
   ~36ms；`dr` 的等待与 GPU 时间**重叠**，所以砍掉它并不增加帧率
   （实测 marker 关/开两种配置批周期都是 36–37ms）。
   ⇒ 只有当 XeFG 的 GPU 时间降下来（比如 §21.3 ②的降分辨率）之后，
   `dr` 才会变成真瓶颈；那时的正解是**两段式延后**：
   N 轮只排"4 角 patch → staging"的拷贝，N+1 轮再 `Map`（那时已完成，零停顿），
   把 seq 附到**同一帧**的环纹理上 —— 精度不变、延后一帧、CPU 不阻塞。
   现在不做，因为会被 GPU 时间完全掩盖。


## 22. 2026-12-12 负结果：库自持链 + MFG 模型 ⇒ 边缘伪影/闪烁/拖影（**已回退**）

按 §21 的分析把链交给库（`MGPU_PRESENT_OWNER=0`，desc 路线，k=4，`MGPU_MFG_PORT=1`）
做真机验证。库链本身启动正常：

```
[host] chain route=desc bufs=12 (range 2..16)
fg: frame-latency waitable=… (SetMaximumFrameLatency(11))
[host] fg ready (k=4), proxy=…                     ← 代理链句柄就绪
[fg] enable_pacing(observe=0 interp=2) -> ok=1 mode=2
[host] P29: pacing live mode=2 takeover=1          ← 库接管 pacing（lock_frame 形态）
```

**但画面出现与 lock_frame 早期测试相同的症状**：物体边缘伪影、闪烁、拖影。
⇒ 在"**MFG 模型 16 + 双卡输入（MV/DP 来自传输解码）+ 4K**"这个组合下，
库自持链不可用；**用户决定回退到自持呈现**。

处理：`96x_r27_good.bat` 去掉 `MGPU_PRESENT_OWNER=0`（回退到默认 `ours`），
`MGPU_HOST_BUFS`/`MGPU_OWN_MAXLAT` 复位为 12/3，其余（k=4、`MGPU_MFG_PORT=1`、
`MGPU_MARKER_READ=1`、`MGPU_OWN_EXEC_SEP_LIST=0`、`MGPU_OWN_UI_MODE=1`）不变。

回退后真机基线（确认无损）：

```
[host] own presenter live: k=4 bufs=8 3840x2160 copy_q=1
[own] exec stats: batches=1320 ok=1320 fail=0
[pair] marker: hits=29 misses=0 dup=0
[diag3] 4X-CHECK@center: mad real-out0=16.9(2961) out0-out1=9.8(1493) out1-out2=10.5(1643) out2-real=10.7(1660)
[diag3] 4X-VERDICT: TRUE-4X
[host] rate=… in=28.9 out_decl=115.4 flip=120.4Hz rpp=1.04 present=2.53/6.44/6.44ms k=4
```

### 22.1 结论（性能路线的定案）

1. **库自持链这条路关闭**（负结果），自持呈现是唯一可用形态。
2. lock_frame 的 40×3 配方（`run_3x.bat`）里对性能有决定性作用的是
   **`--streams=mv,depth`（不传颜色，颜色走本机 WGC）** 和
   **`--mfg-model=keep2x`（用便宜的 2x 网）**；我们对齐其一即可，
   但**模型仍按用户要求保持 `MGPU_MFG_PORT=1`（MFG 模型 16）**。
3. 因此性能只能在**自持呈现内部**削减，"other ≈ 9.6ms → ≤5ms" 的目标由以下几项组合：
   - 删 `sink → realTex` 全屏拷贝（sink 直接当 `current.backbuffer`）；
   - k 次提交合并为 1 次（用可预测的 backbuffer index）；
   - MV/Depth 半分辨率解码（引导数据，无损观感前提下降 4×）；
   - depth 用 `R16_UNORM`（`ReadableDepthFormat` 明确接受）；
   - 队列深度按 k+1 给（消掉每批一次 vblank 阻塞）。
4. k 档位：`exec` 对 k 次线性 ⇒ **k 越大预算越宽**（k=4: 余 6.9ms；k=5: 余 ~11ms），
   在 120Hz 目标下 `24×5` 比 `40×3` 更现实（后者要求 other ≤3ms）。


## 23. 2026-12-12 MV/Depth 粗粒度档位（fine/middle/coarse）—— 双端同省

用户实测：**把 MV/Depth 传得更小，`Execute` 的 GPU 成本显著下降**。这与 XeSS 在
SM86 上给出的三档 MV 精度一致（`fine` / `middle` / `coarse`，并建议 4K 以上用
`coarse`）。于是改成"生产端按分辨率自动选档 + 消费端不再放大"。

### 23.1 生产端：档位表（`src/transport/xm_producer_win.cpp`）

```
fine   = 100%     （全分辨率）
middle =  66%
coarse =  33%
```

自动选档（`MGPU_MV_SCALE_PCT=25..100` 可强制覆盖）：

| 输出长边 | 档位 |
|---|---|
| ≥ 3840（4K 及以上） | **coarse 33%** |
| ≤ 2560（2K 及以下） | **middle 66%** |
| 中间 | 50% |

日志：`slots: mv/depth content = 33% of render (coarse, auto, 3840x2160)`
（真机已确认 4K 走 coarse）。

变化要点：**原来这个比例只在 `MGPU_TRANSPORT=resample` 下才读取，codec 路径恒 100%**；
现在两条传输路径都按档位表走，`colour` 流不受影响（仍全分辨率）。

### 23.2 消费端：默认**不再上采样**（`src/runtime/host_pipeline_win.cpp`）

`MvDepthUpscale`（up2）原本是"把渲染分辨率的 MV/DP 放大到输出分辨率"，
因为旧注释认为 *XeFG 要求 MV/Depth/backbuffer 的 resourceSize 相同*。
实测（以及 lock_frame 的 `tag_one(type,res,w,h)` 用法）证明 **XeFG 接受更小的
MV/Depth** ⇒ 放大既浪费又抵消了降档收益。

```cpp
// 默认 want_up = false：直接把原生尺寸的 MV/DP 交给 XeFG
// MGPU_MV_UPSCALE=1 恢复旧的"放大回输出尺寸"行为（A/B 用）
const bool need_up = want_up && (h.ssw != h.W || h.ssh != h.H);
```

### 23.3 预期收益

- 渲染卡：MV/DP 的拷贝/编码量按 `pct²` 下降（4K coarse ⇒ 约 1/9）；
- 补帧卡：解码量同比例下降 + **模型采样规模下降**（用户实测 `exec` 明显下降）；
- 观感：coarse 档在 4K 下的插值精度损失需人工确认（这是本轮唯一需要看画面的点）。

### 23.4 真机结果（3840×2160，k=4，同机同场景 A/B）

producer 日志确认：`slots: mv/depth content = 33% of render (coarse, auto, 3840x2160)`

| 指标 | fine 100%（基线） | **coarse 33%** | 变化 |
|---|---|---|---|
| `[own] gpu: exec` | **29.42ms** | **21.8 / 21.9 / 22.0ms** | **−7.5ms（−25%）** |
| `exec stats ok/fail` | 840 / 0 | **1560 / 0** | 仍 0 失败 |
| `[pair] marker` | 100% | **hits=30~31, misses=0** | 精确配对完好 |
| `[diag3] 4X-VERDICT` | TRUE-4X | **TRUE-4X（×3）** mad 65.7/42.6/57.9/51.8 | 三帧互不相同 |
| `rpp` | 1.36 | **0.99 ~ 1.01**（最好时） | 供给恰好 1.0 |
| `out_decl` / `flip` | 99.4 / 119.5Hz | **119~120.4 / 119.4~120.4Hz** | 120Hz 闭合 |
| `present p50` | 8.73ms | **5.77 ~ 5.93ms** | 降 3ms |

⇒ **把 MV/Depth 降到 coarse 33%，`Execute` 直接省 7.5ms/批**，
原先"other 要塞进 5ms"的窘境不存在了：现在 `22ms(exec) + ~10ms(other) ≈ 32ms < 33.3ms`，
而且真机出现过 `rpp=0.99`（**30×4 = 120Hz 恰好闭合**）。

**唯一待人工确认**：coarse 档在 4K 下的边缘伪影/拖影（这是本轮唯一需要看画面的项）。

### 23.6 观感结论（coarse 33%，4K）

用户目视：**出现一定的边缘伪影，但整体还好**（可接受）。
⇒ coarse 33% 作为 4K 默认档成立：省 7.5ms/批换来轻微边缘伪影，且 `rpp=1.0`（120Hz 闭合）。

若后续想把画质再往上调，低成本路径（改 env + 重启游戏即可）：

| 手段 | 预期 | 代价 |
|---|---|---|
| `MGPU_MV_SCALE_PCT=50` | 边缘伪影明显减轻（介于 middle/coarse） | `exec` 约回到 24–26ms，仍在 ~32ms 门槛内（需实测确认） |

> ⚠ **不能"MV 与 Depth 分开设档"**。Intel XeSS-FG 开发者指南
> （`xess_fg_developer_guide_english.md:795-801`）的硬约束：
> - **motion vectors and depth have the same `resourceSize`**
> - HUD-less, UI, and back buffer have the same `resourceSize`
>
> 同处还明确："Motion vectors can be **low-res (default and recommended)**"、
> "**Using high-res motion vectors can greatly reduce performance** …
>  XeSS-FG **internally upsamples** motion vectors to the target grid and uses
>  the depth texture to dilate them"。
> ⇒ ① MV 与 Depth 必须同比例（我们的实现共用 `w_s/h_s`，正确）；
>    ② 它们不必等于后缓冲（低分辨率 MV 才是推荐做法）；
>    ③ 消费者侧的 up2 放大本来就是多余的，默认关闭是对的。

判定原则（沿用本轮数据）：`exec ≈ 22ms`（coarse）是 33.3ms 预算里的 2/3，
**只要 `exec + other ≤ 32ms` 就有 1ms 以上余量**；`other` 目前 ~10ms，
所以 `exec` 上调不要超过 ~27ms。

**`MGPU_MFG_PORT=1`（新增，4x 必需）**。

## 24. 2026-12-12 `97_scenario.bat` —— 场景矩阵测试脚本（独立，不碰现有配方）

目的：换 MV/DP 档位必须**重启游戏**（档位在建环时读一次），手工 A/B 很烦。
新增两个文件（都在 `E:\mgpu_trackb_test\`）：

| 文件 | 作用 |
|---|---|
| `97_scenario.bat` | 编排：杀进程 → 设环境 → `03_run_game.bat` → 等 → `96x_r27_good.bat`（限时）→ 汇总 |
| `_scenario_report.ps1` | 从一份 host 日志抽一行指标 + 追加 CSV |

用法：

```bat
97_scenario.bat coarse            :: 4K 默认 MV/DP=33%, k=4
97_scenario.bat fine              :: 对照 100%
97_scenario.bat middle            :: 66%
97_scenario.bat half              :: 50%
97_scenario.bat auto              :: 不设, 走 producer 档位表
97_scenario.bat 40                :: 任意百分比
97_scenario.bat coarse 5 60 90    :: k=5 / 采样 60s / 等游戏 90s
97_scenario.bat report            :: 只解析最新 v4_*.log（不动游戏）
set SCEN_DRY=1 & 97_scenario.bat fine 5   :: 只打印解析结果
```

输出一行（同时追加 `logs\scenarios.csv`）：

```
[scen] tag=sc_coarse_k4 mv=33% k=4 | exec=20.67 ms | in=30.1 decl=120.2 meas=29.9
       flip=120.2 rpp=0.99 | present p50=5.77 p99=10.08 | ok=1440 fail=0 |
       pair=30/0 | TRUE-4X(3)
```

实现要点（踩过的坑）：
- `96x_r27_good.bat:11` 原为无条件 `set MGPU_RUN_TAG=r27_good`，已改成
  `if not defined`，否则每个场景的日志都会覆盖同一份。
- `03_run_game.bat` 尾部有 `pause`，用 `call ... <nul` 跳过；它内部是 `start`
  游戏，不会阻塞。
- `96x_v4_l4l5.bat:30` 是 `if not defined MGPU_HOST_SECS set 86400`，所以脚本
  传 `MGPU_HOST_SECS=<采样秒>` 就能让 host 自己退出、脚本继续跑下一个场景。
- `.bat` 必须**纯 ASCII + CRLF**：UTF-8 中文注释会被 cmd 按 ANSI 解码，出现
  `'cenario.bat' is not recognized` 这类鬼错（已实测复现并改掉）。`.ps1` 加 BOM。
- 启动后 `03_run_game.bat` 会写 `logs\env_dump.txt`（含 `SCALE=`），脚本会回显
  它，用来证明游戏进程**真的**拿到了这个档位。

## 25. 2026-12-12 OptiScaler 的 “DLSSG → XeFG” MV/Depth 处理：源码结论

问题：我们复用 DLSS-G 管线拿到的是**高分辨率（dilated）** MV/Depth，直接喂 XeFG
开销大；OptiScaler 在同一条链路里到底用的是低分辨率数据，还是对高分辨率数据做了加工？

**答案：两个都不是**（逐行证据见 `docs/findings/OPTISCALER_XEFG_MV_DEPTH_SIZING.md`）：

1. **原样透传**：`Streamline_Inputs.cpp:409-417`（extent 取 tag/desc）
   → `XeFG_Dx12.cpp:218-225`（`resourceSize` = 纹理真实尺寸）
   → `:1622` `D3D12TagFrameResource`。全仓库**没有** MV/depth 的缩放 shader
   （`shaders/` 只有 `camera_motion/`、`depth_scale/`）。
2. **dilated 只做闸门**：`XeFG_Dx12.cpp:593-595` 与 `menu_common.cpp:5763-5786`
   —— `IsLowResMV()|nativeAA|ForceFGRenderSizeMVs|IgnoreInitChecks` 不成立就
   **把 FG 关掉**（“Requires disabling dilated motion vectors”），不转换。
   `HIGH_RES_MV` 只是把游戏声明透传给库（`Streamline_Inputs.cpp:106-125`）。
3. **`mv_scale` 恒为 `mvecScale × 已 tag 的 MV 宽度`**（`Streamline_Inputs.cpp:243-250`）
   —— 换纹理尺寸时它自动跟着走。这是整条链路唯一“随网格变”的量。
4. 两处“加工”都不改分辨率：`camera_motion` 补速度（输出 = 被 tag 的 MV 尺寸，
   `XeFG_Inputs_Dx12.cpp:267-274`）、`depth_scale` 只做 `depth/DepthScale` 的值域归一。

对我们（本仓库）的结论：

- 我们“生产端按 `MGPU_MV_SCALE_PCT` 联合缩小 + `up2` 默认不放大 + 不置 `HIGH_RES_MV`”
  与官方“低分辨率推荐、库内部 upsample+dilate”一致，**方向正确，保留**；
- **唯一待确认**：缩小 MV 网格后 `mv_scale` 是否要同比缩小。现状是透传游戏的
  `mv_scale`（`host_present_win.cpp:612-613`）。若库按 `resourceSize` 自归一（更像，
  因为 coarse 33% 的真机观感只有轻微边缘伪影），则无需改动；否则 coarse 会有
  ~3× 的过度位移。验证方法见 findings 文档 §7.1（`MGPU_OWN_DIAG=1` 的
  `[diag3] consts: mv_scale=` + `97_scenario.bat coarse` A/B）；
- **不要做**：自建 MV dilation、置 `HIGH_RES_MV`、为 MV/depth 尺寸不一致补重采样。

**旁证**（`third_party/dlssg_for_sm86-main` 自己的 XeFG runner 文档，详见 findings §9）：
它对 MV/Depth 只有“同矩形”一条硬约束（`docs/ARCHITECTURE.md:563`：MV 与深度矩形不同 =
`xefg_kernel_fatal`，**不要求等于后缓冲**），尺寸不一致就是致命错误、不缩放也不改跑别的引擎；
它降开销用的是自建 runner 的内部光流档位 `[XeSSFG] FlowResolution`（`docs/INSTALL.md:165`，
Coarse/Middle/Fine + `CoarseAt4K`，4K 省 0.45–0.52 ms/生成帧），**不是**缩 MV 纹理。
而公开的 `xefg_swapchain.h` 里没有这个旋钮 ⇒ 我们用真 `libxess_fg.dll` 时，
唯一可控的仍是自己喂进去的 MV/depth 分辨率（即 §23 的 fine/middle/coarse）。

## 26. 2026-12-12 参考实现里的**模型级**性能优化：OptiScaler 没有，MFG-Unlocker 有

逐份核对 `third_party/OptiScaler-master/`（master 快照）与 `third_party/MFG-Unlocker-main/`
（V1.7.3）后的结论（细节：`docs/findings/XESSMFG_MODEL_PERF_REFERENCE.md`）：

- **OptiScaler 侧没有模型级优化**。它的 14 个 XeFG 键（`Config.h:742-756`）全是调度 / 呈现 /
  输入语义；`FG_Flags::Async` 只在 FFX 路线生效，`framegen/xefg/` 里没有任何 `Async` 用法。
- **MFG-Unlocker 侧有，而且是唯一公开的**：
  1. **int8 卷积层跑张量核心**（V1.6.0 起）：每个被识别的层 Dispatch 换成等价 CUDA 内核，
     在**同一条 D3D12 命令列表**上用 `NvAPI_D3D12_LaunchCubinShader` 发射（无 CUDA context /
     二队列 / fence）；按 **DXIL SHA-256** 认层，层表 **17 条**（libxess_fg 3.0.2 的 11 U-Net +
     2 flow，加 4 个 RTXMFG 自己的 flow）；输出与 Intel program **逐字节相同**；
     `XeFGTensorCores=off`、`XeFGTensorCoresMask`（17 位，默认 `1ffff`）。
     **公开文档没有 ms 数字**（只有非 TC 路径的 “约 7% faster than V1.5.0”）。
  2. **会话内保留 XeFG 的 compute pipeline**（重开 FG 不再重建）。
  3. **深度/MV 格式变化时保留 context** 而不是重建（原文：“pile up VRAM and stutter”）。
  4. **不按 XeFG 的 GPU latency 扣住每帧**，按 XeFG 自己的节奏出帧（降延迟）。
- **我们的位置**：`lock_frame/xefg_mfg/NOTICE.md` 表明我们 vendor 的是 V1.7.1 的
  `ShaderPort` + `ModelPort`（54 个 DXIL program + model 15→16 重标），**没有** vendor
  `source/native/xess/cuda/` ⇒ 我们跑的是 **DXIL 端口**，等于它的“张量核心关闭”回退路径。
- 结论：`exec` 若再成为瓶颈，唯一已知的下一步是**张量化 17 层**（成本高、收益无公开数字）；
  当前该做的只是“别多做”——保留 pipeline/context、别在换档时重建库上下文、pacer 不要等
  XeFG 的 latency。

## 27. 2026-12-12 边缘伪影的真因：**把 dilate 过的 MV 平均着缩小**（附 A/B 开关）

用户现象：4K 下把 MV/Depth 缩到 coarse(33%)，插值画面出现**边缘伪影**（平坦区没问题）。

逐行核对后，根因是三条叠加，不是“分辨率低”本身：

1. **MV 做了加权平均**（`shaders/mv_depth_upscale.hlsl:41-56`，旧版）
   `w = 双线性 × 1/(1+DepthK·|Δd|)`，而 `DepthK` 是硬编码的 **200**
   （`include/mgpu/fg/mv_upscale_win.h:178` 的常量数组）。反向 Z 下物体边缘的
   `|Δd|` 常是 0.001–0.005 ⇒ 权重 ≈ 0.5–0.8，**几乎等权** ⇒ 边缘得到
   “半前景半背景”的速度 —— 这个速度在真实世界里不存在。
2. **固定 2×2 tap 处理 3× 缩小**：只看到 4/9 个源 texel ⇒ 边缘逐帧抖（temporal crawl）。
3. **XeFG 的低分辨率路径假定输入 MV 未 dilate**（指南 832-835：它自己 upsample 并用
   depth dilate）。我们喂的是“已 dilate 又平均过”的 MV，它再 dilate 一次 ⇒ 边缘双影/拉丝
   被放大。这也解释了为什么只有边缘出问题。

### 27.1 本次改动（默认行为不变，一个 env 开关 A/B）

| 文件 | 改动 |
|---|---|
| `shaders/mv_depth_upscale.hlsl` | cbuffer 加 `Mode`；新增 **Mode 1**：在**完整 source footprint**（按缩小比例取 stride，每轴 ≤4 tap）内，取「深度最接近参考深度 `d0`」的那一个 texel，**MV 与 Depth 都直接搬它，不做任何平均**。Mode 0 = 原样保留（逐行同源）。 |
| `include/mgpu/fg/mv_upscale_win.h` | 根签名常量 7 → 8（`+Mode`），`mv_pick_mode()` 读 `MGPU_MV_PICK=1`（静态缓存，默认 0）。 |
| `src/shim/sl_proxy_win.cpp`（`slSetConstants`） | 一次性打印 Streamline 自己声明的 `dilated / jittered / depthInv / camMotion`（`sl_consts.h:233,235`）。我们此前**一个都没读**，“MV 是不是膨胀过”一直靠猜。 |

语义要点：Mode 1 的“选而不混”等价于**在低分辨率网格上重新 dilate 一次**
（取“与 d0 同一表面”的 texel），既满足 XeFG 对低分辨率 MV 的假定，又不产生混合速度。

### 27.2 怎么跑（同一份二进制，只改 env）

```bat
:: A 档（现行）：不设
97_scenario.bat coarse

:: B 档（前景取）：producer 与 host 都受同一 env 影响
set MGPU_MV_PICK=1
97_scenario.bat coarse
```

判据（用 `logs\scenarios.csv` + 目视）：

| 指标 | 期望 |
|---|---|
| `exec` / `rpp` / `flip` | **基本不变**（只改采样方式，不改采样量）——若明显变化说明踩到了别的路径 |
| 日志新增行 | `sl: constants flags dilated=… jittered=…` ← 第一次就能确认游戏给的是不是膨胀 MV |
| 目视 | 慢速平移时物体**边缘沿运动方向的拉丝/双影**应明显减轻；平坦区不变 |

⚠ 若日志里 `dilated=-1`（游戏未声明），Mode 1 仍然值得试 —— 它就是“当作 dilated 处理”的假设。

### 27.3 如果 Mode 1 还不够（下一步，按成本排）

1. **`mv_scale` 与网格对齐**（仍待定论，`sl_proxy_win.cpp:172-173` 用的是**原 4K MV 尺寸**，
   而 tag 出去的纹理是 33%）：A/B 一档 `mv_scale × pct/100`。若运动量本来就偏大，
   边缘会更“跑过头”，与 Mode 1 叠加时尤其要看。
2. **低分辨率网格上再 dilate 一次**（3×3、depth 判前后景、只在前景点扩散）：把 Mode 1
   的“取”升级成“取 + 补”，代价一个 ~853×480 的 compute pass（≈0.05 ms）。
3. **换 MV 源到 SR（upscaler）车道**：那是 **render 分辨率 + 未 dilate** 的 MV（OptiScaler
   的默认路径，见 `docs/findings/OPTISCALER_XEFG_MV_DEPTH_SIZING.md` §5）。我们的
   `dlssg_provider_win.cpp:254-273` 已有 `mv_from_sr` 分支，但被“render != output 就不用”
   挡掉了（为了躲历史那次 16 槽重建风暴）。正解是让 SR 车道只供 **MV/depth 流**、
   按 render 尺寸建槽，不参与 colour 槽尺寸 —— 这样既有“未膨胀”的源，又不会重建风暴。
4. **档位折中**：`MGPU_MV_SCALE_PCT=50` + Mode 1，观感接近 fine，`exec` 约 24–26 ms。

## 28. 2026-12-12 生产端数据路径审计：ui-patch / mv / depth / meta / mark

完整清单、lock_frame 对照、缺数据降级表见 **`44_PRODUCER_DATA_PATH.md`**。结论三条：

1. **默认（canonical 码流 + copy mode 1 + H 车道）下，MV / depth / H(patch) / 元数据
   全部已在关键路径之外**：present 里 `game_q->Signal(frame_fence)` →
   `g_copyq->Wait(frame_fence)`，我们的 list 在游戏这一帧的 GPU 工作**之后**才跑
   （`xm_producer_win.cpp:2307-2310`）；码流模式还强制 `copy_mode = 1`（`:2856-2864`）。
   **唯一帧内的是 marker**（`marker_stamp`，`:1967`，默认关）——与“关键路径只剩 mark”一致。
2. 本轮修掉生产端三个确凿 bug：
   ① 兜底 HUDless：裸指针 / 猜 `COPY_SOURCE` / 写死 R10 / 200 ms 太宽
   → `AddRef` + 沿用声明状态 + 真实格式 + 收紧到 50 ms 同几何（新增 `h_stale=` 计数）；
   ② `streams[Ui].slot_w/h` 在 `g_h_w/g_h_h` 计算**之前**发布（首次为 0）⇒ 消费端
   `place()` 按渲染尺寸放置 H 纹理、H' 取错区域；
   ③ raw H 槽按**渲染尺寸**分配 ⇒ 4K + DLSS 性能档装不下，改为按内容几何分配。
3. 仍待决策：**support 覆盖率闸门**（lock_frame 要求 >35% 不 tag HUDLESS，我们还没有 ——
   全屏菜单会让 `H'` 整帧变软）。marker 经核对**保持现状**：它在 Evaluate 上盖（DLSS-G 里
   那是帧尾），实现是"四角各 6×6 块、一次全屏图形 pass、其余 discard"，成本 ≈µs，
   不必移到 present。

## 29. 2026-12-12 生产端结构/性能优化审计（下一步清单）

完整分析（含流量估算、改法、风险）见 **`45_PRODUCER_PERF_AUDIT.md`**。按收益/风险排序：

| 优先级 | 项 | 收益 | 状态（2026-12-12 已落地） |
|---|---|---|---|
| **P1** | 单实例 `g_alloc/g_list`、`g_dma_alloc/g_dma_list` → **per-slot**（`kCopyRing=8`） | Present 里 **3 处 ≤50 ms 有界阻塞 → 0**（`:2442` 环槽记账、DMA 同槽） | ✅ 已改，无开关（结构性等价） |
| **P2** | HUDless snapshot 与 `hudless_down` **融合**（`hudless_snap_down.hlsl` + `capture_down` + 直接进槽） | 帧内写 33.2→8.3 MB；present 侧省一次 4K 读 + 1 dispatch | ✅ 已改，**`MGPU_H_FUSED=1` 打开**（默认 0，待真机 A/B） |
| **P4** | 快照环 4 → **6** + `idx % kRing` | 正确性/余量 | ✅ 已改 |
| **P3** | resample 与 codec encode 融合（编码器 `SW/SH` + box 2×2） | −15 MB/帧 + 1–2 dispatch | ✅ 已改，**`MGPU_FUSE_ENC=1` 打开**（默认 0，需画质 A/B） |
| 小项 | `dbg()` 加时间戳、rsp init 每 2 s 重试、legacy 路径打 `[debug-on-frame]` | — | ✅ 已改 |

> 细节与验证步骤见 `45_PRODUCER_PERF_AUDIT.md` §7。**本机（Linux）无法编译 Windows 目标**，
> 这批改动是"已落地、待编译+真机验证"；两个新开关都能一键回到旧路径。

## 30. 2026-12-12 生产端指标（为测试准备）

生产端每 **1 Hz** 打一行 `metrics:`（固定 45 个 `key=value`，键名唯一），覆盖
**帧/发布/丢弃原因、数据可用性、路径命中（resample / fuseenc / hdown / hfused / hcodec）、
失败（unsup/enc/rsp_init/dma/fmt）、Present 等待（slot/dma 的 sum+max）、
CPU 时长（record / submit / 整帧 avg+max）、槽字节**。

- 格式与字段含义：`46_PRODUCER_METRICS.md` §1–§2；
- 达标线（写死）：`(pub+credit)/frames ≥ 0.98`、`slot_max ≤ 200 µs`、`dma_max ≤ 500 µs`、
  `tot_max ≤ 3000 µs`、`hstale_drop ≤ 2`、`fail* = 0`；
- 解析与判定脚本：`mgpu_xessmfg/scripts/parse_producer_metrics.py`（`--csv` / `--check`）；
- 测试矩阵 A–F 与"数据达标后的落地形态"：`46_PRODUCER_METRICS.md` §4–§5。

## 31. 2026-12-12 消费端审计（HUDless/MFG tag · 三态卡顿 · 回压 · k 上探）

详见 **`47_CONSUMER_AUDIT.md`**。要点：

1. **HUDless/MFG tag 是对的**：H 车道在 prep 重建（`lut.update_h` + `compose`），
   每批 tag **一次** `RES_HUDLESS_COLOR`；MFG 用 `ep.current/previous.hudless` 双份 +
   `uiComposition` 仅在本批真有 H 时打开；不 tag `RES_UI` ⇒ AUTO 选 mode 4。
2. **三态菜单卡顿/卡死根因 = 1X 里改 interp**（`host_pacing_win.cpp:462/248` 两处）：
   `SetNumInterpolatedFrames` 触发 XeFG 重建 ⇒ 每次开关菜单冻 4–6 s，与 Present 竞态即卡死。
   **已修**：1X 只 `set_enabled(false)`、interp 保持；退出按需恢复；自动档 apply 加 `state==Run` 守卫；
   新增 `n_1x_interp_restore` 计数（应为 0）。
3. **回压**：限帧器（`g_pacer`，阻塞在游戏 Present）才是真回压；credit 只是 ack 流量闸、可关。
   新增 producer `metrics` 的 `lim(calls/engage/waits/wait_sum/wait_max/lk)` 直接判定：
   `lim_wait_max ≥ 8000 µs` + `rpp≈1` ⇒ 真回压；`lim_waits≈0` + `rpp<0.95` ⇒ 只是丢输入。
4. **k 上探必然要求降输入**（cap = C/k）⇒ **生产端限帧不可省**；且上探受
   `exec ≤ k·8.33 ms·0.96` 约束 —— 与"是否用 middle MV 尺寸"是同一个预算问题。
5. 消费端优化清单（P0 support 闸门、P1 LUT 降频、P2 PSO 合一…）见 47 §6。

## 32. 2026-12-12 XeFG 模型消耗沙盒（`mgpu_xefg_bench`）

为了把 §48 的三个混杂因素（模型本身 / 同卡并发 / 区间空转）拆开，新增一个**不接游戏、
不接 WGC、不跨卡**的离线沙盒，直接量内部 `Execute` 的 GPU 时长：

| 文件 | 作用 |
|---|---|
| `tools/xefg_bench_win.cpp` | 回放 dump（manifest 逐帧 colour/MV/depth/hudless）→ tag+Execute → **GPU timestamp** 计时；扫描 `--sizes`（100/66/50/33/25）、`--k 2..6`、`--no-hudless`、`--noise-copies N`（模拟并发抢占）；输出 CSV |
| `scripts/make_xefg_manifest.py` | 把 `E:\mgpu_dataset` 这类 dump 目录扫成 `frames.txt`（自动识别命名/继承尺寸/可覆盖格式） |
| `docs/rewrite/49_XEFG_BENCH.md` | 设计、用法、矩阵、判据、局限 |

判据要点：
- bench 的 `exec` 与消费者 `[own] gpu: exec` **同口径**（都是 present 队列上两个 timestamp 的墙钟区间）；
- `bench_p50(k=4, 33%)` 若 ≈22 ms 与真机一致 ⇒ 口径可信；
- `exec(noise=4) − exec(noise=0)` ≈ 我们的 prep 对模型的抢占代价（§48 的直接量化）；
- `exec(k+1)/exec(k)` 用来判断 k 上探是否接近线性（决定 47 §5 的预算式余量）。

**已实测（2026-12-12，AMD 6750 GRE，CP2077 4K dump，详见 49 §8）**：

| 结论 | 数字 |
|---|---|
| stock 2x 模型、k=2：**MV/DP 尺寸几乎不影响 exec** | 100%/66%/50%/33%/25% → 22.4 / 22.0 / 22.9 / 23.1 / 20.4 ms |
| k=4（unlock + keep2x）：每多一张插值 ≈+10–13 ms，且**小 MV 反而更慢** | 100% → 32–39 ms；33% → 45–49 ms（低分辨率 MV 走内部 upsample+dilate） |
| **并发不抬高 exec**（§48 假设不成立） | 4× 4K CopyResource：22.4 → 21.5 ms；双实例并发时窗口反而缩到 ≈9–10 ms |
| 与生产端 `exec=21.8 ms @ k=4/coarse` 同值但**方向相反** | 生产端跑的是 `MGPU_MFG_PORT=1` 的 **port model 15**，bench 是 stock 2x ×3 ⇒ **bench 需补 port 路线才能对齐** |
| **port 路线已补（`--mfg-port`），但斜率没变** | 33% 下 k=2/3/4 = 23.4 / 33.3 / 43.5 ms（严格 +10 ms/帧）⇒ 单实例是**低时钟**态；`SetNumInterpolatedFrames` 在内部 handle 上恒 -1000，靠 `Init(capacity=5)`+`ExecuteParams` 生效 |
| **生产端日志证明"真 MFG"已生效** | `logs/v4_r27_good.log`：`model_port_applied donor_model=15 target_model=16 edits=167 mfg_weights_preserved=true`、`shader_port_applied programs=54 replacements=5`、`exec=26.06ms (k=4)`、`exec stats 5400/5400 ok` |
| **沙盒已重建并自验：port 模型确实在跑** | `4X-VERDICT: DISTINCT` + `ORDER: TEMPORAL-OK`（out0 最像 previous、out2 最像 current）；与生产端 `shader_native_lookup` 28 个键**完全一致**；k=4/100% 沙盒 26.6–31.5 ms vs 生产端 **26.06 ms** ⇒ 同一量级 |
| **AMD 专项核对（无专属设置）** | `docs/findings/XEFG_ON_AMD.md`：MFG-Unlocker 把 AMD 列为**正式支持**（`compatibility.md:18`）；张量核心仅 RTX 20–50（`xemfg.md:133-140`）；**RX 7000 及更老没有驱动 flip meter**。OptiScaler 14 个 XeFG 旋钮无一与厂商相关 |
| **`fr_codec` 沙盒 + 四轮优化尝试** | bit-exact；4K：MV 2.55–2.69×、depth 2.52×，coded 24.95 MB/帧（raw 66.4，**−62%**），链路 2.0→0.75 GB/s；slot 264→**258** 已采纳（内存 −2.3%）。热态 p50：AMD encode 0.65–1.21 / decode 0.52–0.92（时钟波动大），3080 Ti 0.34/0.32。优化尝试：wave scan 不可用（无 dxil.dll）、3-barrier 扫描 −9% 被否、mode0 免扫描待重构 ⇒ **kernel 已接近最优，下一步应移植进 producer** |
| **`fr_codec` 移植 + 配对率 + C2 落地** | `include/mgpu/fg/fr_codec_win.h`（`FrCodecGpu`，未接线）。消费端：时空码配对率 `rate=`/`cum=`/`PAIR_LOW`（≥99.8%）。HUDless：**LUT 降频**（默认 `update_h` 每 2 帧，`MGPU_LUT_EVERY=1..8`），compose 每帧照跑；1X 跳过 HUDless 原本已生效 |
| **回压/三态/cap 审计（51）** | ① credit 门是"消费端卡住"的唯一保险，可精简处：`kCreditInflightMax` 6→3、删 gear 的 k 写回、Measure 入口 `credit.reset()`；② **`df_lim_k` 在 Measure/1X 也被写**（`host_pacing_win.cpp:245` 在 `state==Run` 判断之外）⇒ MEASURE 的 w 被预限帧低估、升 k 自锁，应只在 Run 写、其余写 1；③ `cap_max_hz` 不是纯 VRR 残余，是"输出 FPS 上限（0=关）"，禁止把刷新率当 cap 写（会与 `Present(sync=1)` 双门控） |
| 两个测量坑（已修） | 上传缓冲必须活到 fence（否则 TDR 0x887A0005）；预热不足会被 GPU 低时钟放大 2×（默认已改 warmup 15/frames 24） |


