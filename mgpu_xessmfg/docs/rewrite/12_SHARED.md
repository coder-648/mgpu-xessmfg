# 12 共享内存与槽（Shared）

## 12.1 职责与边界

一条**单向**数据通道：渲染卡写 MV/depth（可选 UI patch），显示卡读；以及一条极小的
反向控制页（pace/ack）。不负责数据含义（13–16）、不负责速率（18）。

## 12.2 验证版事实

> `third_party/mgpu_shared/mgpu_shared.h` 是验证版协议头的 **vendored 副本**（与旧仓同 md5），
> 只用于 Track A 兼容与离线测试；它**不算自有代码**。Track B 使用自有 `xm_protocol.h`。

### 12.2.1 两页共享内存

| 页 | 名字 | 内容 | 写者 |
|---|---|---|---|
| 大页 | `Local\mgpu_df_mailbox_v1` | `SharedControl`：streams[5] + fences[32] + frames[32] + 请求/水位 | 双方（字段级单写） |
| 热页 | `Local\mgpu_df_sync_v1` | `DfSync`：pub/present 计数、link 直方图、cap、pace | 双方（cacheline 隔离） |

- 大页 offset 0 是 `SharedControl`，纹理从 `kDataStart = align64k(sizeof(SharedControl))`
  开始（`mgpu_shared.h:658-667`）。历史上 `kDataStart` 小于结构体导致槽覆盖控制块，
  所以有 `static_assert`。
- 热页 4 KB，字段按 cacheline 分组并有 `offsetof` 断言
  （`mgpu_shared.h:942-946`）。

### 12.2.2 布局（producer `layout_streams`）

- 5 条流：0 colour（**v31 起不发布**）、1 MV、2 depth、3 UI、4 HUDless/patch。
- 每条流：`width/height`（内容）、`slot_w/slot_h`（放置容量）、`offset/slot_size`、
  `slots`、`codec`、`seq`（seqlock）。
- `slots`：MV/depth 用 `TransportSlots`（代码默认 16，上限 32）；
  UI 用 `UiSlots`（**代码默认 8，发布模板 `UiSlots=2`**）；HUDless 用 `HudlessSlots`
  （代码/模板默认 8）（`producer.cpp:1078-1083`, `fakerFG.ini:91`）。
- 容量：`slot_size = align64k(GetResourceAllocationInfo)` 或码流
  `fr_slot_bytes(w,h)`（`producer.cpp:1050-1067`）。
- 4K 估算：MV R16G16 = 4 B/px、depth R32 = 4 B/px；
  16 槽 ≈ `2 × 3840×2160×4 × 16 ≈ 1.06 GB`；这是 **mapping 预留**，不是每帧流量。

### 12.2.3 放置与句柄

- producer：`OpenExistingHeapFromFileMapping` → `CreatePlacedResource`
  （`ALLOW_CROSS_ADAPTER`；texture 分支无 UAV）。工作线程创建（`producer.cpp:2606`
  `start_shared_init`），不在 Present 线程。
- consumer：同样打开 heap，按 `streams[i].offset/slot_w/slot_h` 放只读视图；
  fence 句柄按 producer pid `DuplicateHandle`（`060_frame_io.inc` / `df_consumer_win.cpp`）。
- 跨卡 fence flags：`SHARED | SHARED_CROSS_ADAPTER`。

### 12.2.4 发布与 ACK

- 发布：`published = ++g_fwd_value[slot]`；`pub_seq` 全局单调；先写元数据，
  最后 release 写 `published`/`pub_seq`（`producer.cpp:5598` 起）。
- 消费：按 `pub_seq` 排序，`published` 作为 ACK token（回写 `consumed[k]` /
  `df_presented_seq`），**不是**全局水位（P6）。
- 槽复用：`slot_free()` 判据（`producer.cpp:2658-2674`）：
  `!credit_on` → free；`published==0` → free；否则
  `colour_seq` 水位（`frame_id < colour_seq` 必可复用）或
  `consumed[slot] >= published`。
- 若没有任何 ACK 槽，`claim_slot()` 仍会回收**安全的最旧槽**：
  `frame_id==0` 或 `frame_id+2 <= colour_seq`（`producer.cpp:2695-2725`）；
  其余跳过并计数。不是简单“无 ACK 就丢帧”。
- `frames[].ready` 实际恒 0（P1）：**不要读它**。

- 会话重置：consumer 打开映射后写 `consumer_session`；producer 发现变化就清
  `colour_seq/consumed[]/frames[]/frame_published`（`mgpu_shared.h:624-630`）。
  不做这一步，上个会话的 ACK 可能比新 producer 领先几千帧，导致“永远跳过发布”。
- 布局变化：`generation` 只表示内容尺寸变化；流槽在固定容量内移动，不重建 mapping
  （`mgpu_shared.h:52-57`）。消费者按 `streams[].seq` seqlock 读尺寸。

### 12.2.5 消费者本地环

- WGC 颜色晚于 MV；消费者把每次 publication 的本地拷贝入 `pub_q`
  （`060_frame_io.inc:400-460`），WGC 帧按顺序弹出，槽号由 `pub_seq % slots` 决定。
- 同槽新发布会丢弃尚未消费的旧条目（`g_fifo_drops`），这是唯一的“溢出”。

### 12.2.6 消费者本地缓存 / ack / 预取（易被误认为“诊断”）

`modules/130_input_cache.inc`（603 行）实际包含：

- `ack_window_except/ack_previous_slot/ack_older_than`：按窗口推进 ACK；
- `pub_q` 之外的本地输入退役队列（`kRetirePresents=16`）与 `service_shared_layout`；
- 独立拷贝队列（8 个 allocator/list + fence）与 `--prefetch-inputs` 预取；
- `--input-copy-queue` 开关。

这些是**传输/生命周期**的一部分，不是缓存优化：ack 决定 producer 能否复用槽，
预取决定 colour 到达时要不要现场等 fence。重写时归入 12/13 的显式对象，
不能散落在“dump/缓存”模块里（见 04 S7）。

`090_stream_auto` 则通过 `requested_percent_mv/depth` 改写流几何（v15+）；
它只应作为 A/B 工具，默认关，且**不得**与 k/pace 互相补偿（见 22.3）。

## 12.3 失败模式

| 编号 | 现象 | 原因 | 处置 |
|---|---|---|---|
| P1 | 永远拿不到帧 | `ready` 恒 0 | 只用 `published`+fence |
| P2 | 随机槽数据被当控制字段 | `kDataStart` 太小 | `static_assert` + 派生常量 |
| P3 | 显存爆炸 / 启动慢 | 32 槽 × 4K × 多流 | SlotPlan 按内容算容量，UI/patch 用短环 |
| P6 | 漏排/重复 ACK | per-slot fence 当水位 | `pub_seq` 排序，`published` 做 token |
| — | 环形回绕后旧条目覆盖新槽 | 消费者本地环满 | 满丢最旧并计数（`K_drop_oldest`） |
| — | 分辨率/画质变化后读错尺寸 | `width/height` 与 `slot_w/h` 混用 | 内容只在容量内移动；seqlock 读 |

## 12.4 重写方案

接口：

```text
include/mgpu/transport/frame_ring.h   纯逻辑环（发布/配对/ack/安全槽）—— 已有
include/mgpu/transport/mv_ring.h      MV/depth 共享环 POD + Windows publisher/consumer
include/mgpu/transport/xm_protocol.h  v1 自有协议（精简、固定）
include/mgpu/transport/xm_session.h   **新增**：会话重置/ACK token/槽复用（纯逻辑）
include/mgpu/transport/xm_layout.h    **新增**：16 槽 offset/容量（由 stream_plan 派生）
include/mgpu/transport/xm_marker.h    **新增**：颜色帧 marker 盖章（Windows 实现）
include/mgpu/transport/stream_plan.h  **新增**：容量/几何规划（纯函数）
src/frame_ring.cpp                    环实现（已有）
```

`stream_plan.h` 解决“容量算错”这一类问题（本次落地）：

```cpp
struct StreamRequest { bool enabled; uint32_t base_w, base_h, percent, bpp, slots;
                       bool codec, align8; };
struct StreamPlanEntry { uint32_t content_w, content_h, slot_w, slot_h, slots, bpp;
                         bool codec; uint64_t slot_bytes, total_bytes; };
struct RingPlan { std::array<StreamPlanEntry, 4> streams; uint64_t total_bytes;
                  bool ok, needs_rebuild; const char* error; };
RingPlan plan_ring(uint32_t render_w, uint32_t render_h, const RingRequest&);
uint64_t plan_codec_slot_bytes(w,h);      // 与 lossless_codec 的 264 字/tile 一致
```

自有协议 v1（`include/mgpu/transport/xm_protocol.h`）的字段：

| 结构 | 关键字段 | 语义 |
|---|---|---|
| `XmControl` | `magic/version/flavor/slots/stream_count/generation/mapping_size` | 会话头；版本/flavor 不匹配拒绝 |
| `XmStreamShared` | `width/height/format/offset/slot_size/slot_w/slot_h/slots/codec` | 内容尺寸 vs 放置容量；codec=1 为字节槽 |
| `XmFrameShared` | `frame_id/qpc_ms/frame_key/jitter/mv_scale/near/far/vfov/view_to_clip/flags/published` | 配对与常量；**无 `ready` 字段** |
| `fence_forward[]` | 每槽跨卡 fence 值 | producer 进程内有效；consumer dup |
| `consumed[]` | 每槽 ACK（= published） | 只用于槽回收 |
| `consumer_session` | consumer 启动写 | 变化触发 producer 清水位 |
| `request_mask` | 请求 MV/Depth/Meta | 生产端只做需要的流 |

协议边界：v1 是 **Track B** 的自有协议，与旧 `SharedControl` 不混用；它不含 colour 流，
UI/HUDless 槽在 v1 中保留但默认不启用（与 16 的路线一致）。

规则：

1. `slot_w/h` 只能 ≥ 内容；**XeFG 的 tag 尺寸（MV/depth 输入）必须一致**。
   传输内容尺寸可以不同（例如 MV 100% / depth 150%），但此时消费端必须重建到同一
   grid；`stream_plan` 用 `needs_rebuild` 显式标出，禁止重建时直接失败。
2. UI/HUDless 用独立短环（UI 代码默认 8 / 模板 2；HUDless 8），不占 MV/depth 深度。
3. 总容量 = Σ `align64k(slot_size) × slots`；超出预算返回错误而不是截断。
4. `pub_seq` 是唯一排序键；`published` 只做 ACK token。
5. 不提供 `ready` 字段；新协议里没有它。
6. **游戏内 FG 只作输入源**（I11，B 方案）：FG 输出写**真实帧**（保证背缓冲有效），
   但每输入帧只放行**一次** Present —— 同一输入帧的第二个 present（插值帧）丢弃；
   颜色**只**由消费端 WGC 从屏幕取原始帧。若两个 present 都放行，游戏就是 2x 重复帧（错误）。

## 12.5 验收

- 离线：`tests/test_transport.cpp`（环/配对/安全槽）、`test_xm_protocol.cpp`；
  `test_stream_plan.cpp`（容量/对齐/MV==depth/预算）；
  **`test_xm_session.cpp`（会话重置/ACK token/槽复用/绕环复用）**；
  **`mgpu_probe`（xm v1 1000 帧假数据：skipped=0、ack=reads、3 次会话重启）**。
- 真机：`slots>0`、`head` 单调增长、`ring_drop=0`、
  `K_drop_oldest=0`、`content_ms p90 < 200`。


## 12.6 Track B 传输选择（**已定：方案 A**，P1-1/P1-2/P1-6 已落地）

当前工程里同时存在两套“生产者/消费者”数据面，但**没有接在一起**：

| 组件 | 实际协议/名字 | 现状 |
|---|---|---|
| `fakerFG` 内 `ProducerRuntimeWin` | `MvDepthRing`（默认名 `mgpu_mvring`）+ `DfSync` | 有 marker/limiter/sink，但只发 MV/depth |
| `src/transport/xm_producer_win.cpp`（`xess_mfg_producer.dll`） | `xm::kName`（`Local\\mgpu_xessmfg_v1`） | 16 槽/UI patch 骨架；**P1-2 已被 fakerFG 加载**，限帧/marker 待 P1-3/P2 |
| `consumer_main_win.cpp` | `XmConsumer` → `xm::kName` | 等的是 xm 协议，和上面的 MV 环不匹配 |
| `MvDepthRingConsumer` | 按名打开 `mgpu_mvring` | 已实现，但 main 没用它；当前 8 槽（目标 16 由 xm 协议承担） |
| `DfSync.flavor` | consumer 写 `magic`；producer 写 `magic^version` | ✅ 已统一为 `magic^version` 并在 P1-3 校验（12.6 决策 4） |
| `MGPU_ProducerBootstrap` | 只导出，**没有任何调用者**（marker CSO 也没传）；A 方案不用它（属 MvDepthRing legacy） | 旧环/sink 不会初始化 |

**决策（已执行：方案 A）**：保留“独立生产者 DLL”架构，统一到 **xm v1 + DfSync**：

1. `fakerFG` 只做注入/记录/DLSSG 回答，把 `MgpuFgApi` 记录交给
   `xess_mfg_producer.dll`（`LoadLibrary` + `MgpuProducerGetApi` + `api_start`）；
   marker CSO 由新导出传入或由 producer 自建 PSO。
2. `xess_mfg_producer.dll` 负责：槽布局/放置、marker 盖章、MV/depth/UI patch 拷贝、
   跨卡 fence、`DfSync` pace 读取 + `ProducerPacer` 限帧。
3. consumer 只保留 `XmConsumer` + `ConsumerRuntime`；`ProducerRuntimeWin`/`MvDepthRing`
   先用编译开关隔离，G1 通过后删除（或仅作旧协议适配器）。
4. `DfSync.flavor` 统一为 `kDfSyncMagic`（或统一为 `magic^version`），并加校验。

备选 B（更快首亮，但不推荐作为终态）：保留 fakerFG 内 ProducerRuntime + MvDepthRing，
把 consumer 改成 `MvDepthRingConsumer`；代价是 xm 的 UI patch/codec 逻辑要重做进
`MvDepthRing`，且 fakerFG 变重。

验收（选择 A 后）：
- `fakerFG` 日志出现 `producer api vX loaded`；`xess_mfg_producer.log` 有槽布局；
- consumer `slots=16`、`head` 增长；`pair exact` 正常；
- `DfSync.flavor` 匹配；producer 限帧日志 `acc_p50≈tick`；
- UI patch 流（如启用）与 `stream_plan` 的容量一致。

> **现状（2026-12-04，P1-1/P1-2/P1-6 完成）**：
> - fakerFG 侧：`MgpuFgGetApi`（v4）已导出；`producer_loader` 在 NGX Init 时
>   `LoadLibrary` + 版本校验 + `api_start(fg_api_table())`，日志 `producer api vX loaded`；
> - 记录来源：provider 在 Evaluate 里填 `MgpuFgFrame`（MV/Depth/Backbuffer/Output + jitter）
>   并经 `fg_publish` 同步投递；
> - 数据面/限帧：全部在 `xess_mfg_producer.dll`（P1-3/P2 待接；producer 目前仍无限帧/marker）；
> - consumer 侧仍保留 `XmConsumer` + 旧环适配器 → **P1-4/P1-7 未收口**，`pair exact` 待验；
> - 回退：`-DMGPU_LEGACY_MVRING=ON` 回到 fakerFG 内 MvRing（G1 后删除）。

## 12.7 当前状态

- `FrameRing`/`ReadyQueue`/`MvRing`/`DF consumer` 已实现并单测（Windows 编链）。
- 本次新增 `stream_plan.h` + 单测：把容量/几何规划从“散落常量”变成纯函数。
- **协议统一（P1 完成）**：
  - fakerFG 半边：`MgpuFgGetApi` + 加载 `xess_mfg_producer.dll` + `api_start`（P1-1/P1-2/P1-6）；
  - producer：DfSync 打开/校验（`flavor=magic^version`）、16 槽 `pick_slot`、`ProducerPacer`
    精确等待、`consumer_session`/`consumed[]`、`acc_p50/p90` 日志（P1-3/P1-7）；
  - consumer：只留 `XmConsumer`、写 session/request_mask、present 后 `ack`、发布静态 pace、
    `kmin=2`（P1-4/P1-7）；
  - 离线：`test_xm_session`（会话/ACK/槽复用/env/acc）+ `mgpu_probe`（1000 帧假数据）全绿。
- **P2（producer 数据面，2026-12-04）**：present-staged 拷贝 + frame fence、16 槽
  `xm_layout`、三时间戳→`cap`、`MGPU_UI_PATCH` 闸门、FG 门控（sl thunk）、相机块填充、
  码流默认关闭（P2-4 选 B）；marker 4×4 盖章已实现但默认关（`MGPU_MARKER`，待 P8 标定）。
- **P3（consumer 数据面，2026-12-04）**：颜色/HUDless/码流/marker 改**构建期 CSO**；
  marker 4×4 多数票读回；1X 门控（`fg_enabled`）；设备移除/FAULT 退出。
- **仍待**：P4（控制收口）。
- **v4 协议（2026-12-11，13 §13.8 canonical）**：
  - `kVersion = 4`；`XmFrameShared` 补齐完整元数据（output / present_id / pub_seq /
    frame_time / 相机三轴 / 前后帧 clip 矩阵）；
  - `XmControl` 新增 `codec_required / unsupported / unsupported_reason / degraded`，
    配套纯逻辑 `xm::check_canonical()` + `unsupported_text()`（`test_xm_protocol` 锁定）；
  - **发布顺序**改为"先写 `frames[slot]`、最后 Signal 槽 fence"（验证版 4725-4727）；
  - 槽几何：MV/depth **100%**、码流字节槽；stream UI 的语义固定为 **hudless patch**，
    几何 = **输出尺寸**（`ui_synth` / `hudless_reconstruct` 都是绝对像素索引）；
  - producer/consumer 任何一侧做不到 = **直接告知不支持**（消费者停在 1X），
    不再静默退回纹理槽/升降采样（降级路径 = `MGPU_TRANSPORT=resample`，默认关）。
- 旧 `ProducerRuntimeWin` / `MvDepthRing` 只在 `MGPU_LEGACY_MVRING=1` 下参与编译。
