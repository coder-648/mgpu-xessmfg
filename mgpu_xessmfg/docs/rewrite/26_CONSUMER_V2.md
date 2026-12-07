# 26 · Consumer v2：双卡“单卡等价”设计与落地

> 本文是 **新会话执行入口**：读完这一篇即可开始写 `mgpu_consumer_v2.exe`。
> v1（`mgpu_consumer.exe`）保持现状，**本方案不得修改 v1 的行为**。

---

## 26.0 为什么需要 v2（v1 实测结论）

| 事实 | 数据 |
|---|---|
| XeFG 的 Present 是“提交 + 等自身 workload” | `present≈3.9~5.1ms`，`pmax` 20~23ms（偶发 203/259ms） |
| v1 是单线程轮询 | 1ms 轮询 + 同步 Present，Present 阻塞时采集一起停 |
| 因此会漏 publication | `acq=ps=47~52` 而 `pub=60~62`；`[stall] pub+3~5` 8 次/轮 |
| 40x3 已达标 | k=3：`ps=40`、`D=25.0`、out=120 |
| 60x2 差 ~10 批 | D 已是真实 16.7，缺口全在“取/交”耦合 |

结论：**单卡的稳定来自交换链背压 + 缓冲环 + 异步 pacing**，不是“动态调整渲染负载”。
v2 就是把这三件事在双卡上复刻。

---

## 26.1 目标与三条不变量

1. **背压**：生产者领先量 `seq - consumed_seq < in_flight_max`（=单卡 BufferCount 语义）。
2. **缓冲环**：消费者内部 `prepared ring` 深度 2；迟一拍不丢帧。
3. **异步呈现**：Present 只影响呈现线程；采集线程永不被 `fg.present()` 阻塞。

验收门槛（全部可从日志算）：

```
60x2：ps=60±1、acq=pub±1、[stall] pub+≥3 = 0、present p99<10ms
40x3：ps=40±1、dt p95<27ms
菜单：ps 跟随 WGC、credit_stall=0
```

---

## 26.2 架构

```
游戏进程 producer
  Render → Tag → Publish(seq)
          ↑ credit：df_presented_seq（已有字段）+ df_presented_event（已有）
          └ PaceLimiter（已有，速率）

共享内存（现有 xm ring + DfSync，不改协议）
  frames[slot]{qpc_us, frame_key, mv/depth/ui, fence}
  df_presented_seq  ← 消费端写：已“呈现或丢弃”的最大 seq

消费进程 v2
  Thread A（capture/prepare，可被 GPU 阻塞）
  Thread B（present/pacing，独占 XeFG，可阻塞）
  prepared ring（N=2, SPSC）
  资源池：mv/dep ×2、upscale ×2、sink ×2（ColourBridge 已双 sink）
```

---

## 26.3 线程职责表

| 资源/API | 只允许 | 说明 |
|---|---|---|
| WGC / D3D11 拷贝 | A | 全排空，不丢帧 |
| colour.convert | A | 双 sink 交替；完成 fence 交给 B |
| prep 队列（copy/upscale） | A | Wait(producer fence) → copy → upscale → Signal |
| `acquire_next()`（FIFO） | A | 不允许“取最新” |
| ack + `df_presented_seq` | A | **必须等 prep fence 完成**再 ack |
| XeFG 全部 API | **仅 B** | tag/present/enable/interp/status |
| 主队列提交 + 后缓冲拷贝 | B | 只在 B 线程 |
| 窗口/OSD | B | v2 首版可不带 OSD |
| prepared ring | A 写 / B 读 | SPSC + event |

---

## 26.4 数据结构

```cpp
struct Prepared {
    uint64_t seq;          // publication key（= frame_key）
    uint32_t slot;         // xm 槽（仅诊断）
    uint64_t qpc_us;       // 真实时间戳（D 来源，禁止用 present 间隔）
    uint32_t pool;         // 资源池索引 0/1
    uint32_t up_idx;       // upscale 实例 0/1（尺寸一致时为 0xFFFFFFFF）
    ID3D12Resource* sink;  // 本次 convert 写出的 sink（A 持有引用）
    uint64_t prep_val;     // prep 队列 fence
    uint64_t col_val;      // colour convert fence
    bool     valid;
};

struct V2Ring {                     // SPSC，深度 2
    Prepared buf[2];
    std::atomic<uint32_t> head{0}, tail{0};   // head=写, tail=读
    HANDLE ev = nullptr;            // auto-reset，B 等它
};
```

资源池（A 写 / B 读，fence 保护）：

| 池 | 数量 | 大小 | 生命周期 |
|---|---|---|---|
| `mv_pool[2]` | 2 | 渲染分辨率 RG16F | A copy → B Present 完成 |
| `dep_pool[2]` | 2 | 渲染分辨率 R32F | 同上 |
| `upscale[2]` | 2（现有类） | 输出分辨率 | A upscale → B Present 完成 |
| `sink[2]` | 2（已实现） | 输出 R10 | A convert → B 后缓冲拷贝完成 |

---

## 26.5 跨进程协议（零改动）

| 字段 | 谁写 | 用途 |
|---|---|---|
| `DfSync.pace.{k,hz,period,shift_gen}` | 消费端（已有） | 生产者速率 |
| `XmConsumer.ack(seq)` → `XmControl.consumed[slot]` | A 线程 | 释放槽（token 语义，已有） |
| `DfSync.df_presented_seq` | **A 线程**（新增写入点，追加字段） | credit 的 consumed_seq（**呈现或丢弃**的最大 pub_seq） |
| `DfSync.df_presented_qpc` | **A 线程**（追加字段） | 推进那一拍的 QPC **微秒**（link 延迟估计） |
| `DfSync.df_credit_flags` | **A 线程**（置 `kDfCreditPresented`） | 能力位：生产端见到它才启用 credit |
| `DfSync.df_credit_{stall,inflight,wait_us}` | 生产端（诊断） | `[v2]`/自检读取 |
| `DfSync.df_presented_event` = `kDfAckEvent` | A 线程 `SetEvent` | 唤醒生产者的 credit 等待（**已有**命名事件，v1 consumer 早已 `CreateEventW`） |

> **落地修正（P1 实测）**：`DfSync` 里原本**没有** `df_presented_seq`（那是另一份
> `SharedControl` 的字段，xm 链路不用）；`DfSync.presented_seq` 存的是 **present id**
> （`pid-1`），语义不同，不能拿来当 credit。所以 P1 在 `DfSync` **尾部追加**了
> `df_presented_seq / df_presented_qpc / df_credit_flags` + 三个生产者诊断字段：
> 既有偏移与 `kDfSyncVersion` 全部不变（追加式 ABI），老二进制照常工作。

**credit 规则（producer 侧，`MGPU_CREDIT=1` 才启用，v1 默认关闭）**：

```
in_flight_max = clamp(1 + ceil(link_ms / (k * vblank_ms)), 2, 6)
link_ms = ewma(pub_qpc → 呈现/丢弃完成)                      // 初始 35ms → k=2:4, k=3:3
                                                             // MGPU_INFLIGHT=n 可钉死

publish(seq):                       // mode 2 在 on_record 的「写槽之前」，其余在 Present 里
    if (消费端没置 kDfCreditPresented) return;               // 老 consumer：free-run
    if (lag = (seq - base_seq) - (consumed - base_consumed) < in_flight_max) return;
    while (lag >= in_flight_max):
        WaitForSingleObject(kDfAckEvent, 50ms)               // 超时 → 丢帧继续，credit_stall++
```

**为什么要 `base_seq/base_consumed` 基线**：`seq` 是**进程级单调**，消费端刚挂上时
`df_presented_seq` 还是 0/旧值，直接用 `seq - consumed >= n` 会在挂接瞬间算出巨大的
领先量，然后每帧都 50ms 超时（表现就是“每帧丢一次”= 死锁）。基线在第一次判定时静默
锚定，会话/re-layout 时 `reset()` 重锚 —— 这就是 §26.14-4 的正确解法。

**设计错误防护**

- `df_presented_seq` = **呈现或丢弃**的最大 seq（单调），不能只写“呈现”。
- 只在 **prep fence 完成之后**推进（生产者会立刻覆盖该槽）。
- 会话/re-layout（anchor generation 变化）必须清零 `df_presented_seq` 与 credit 状态。
- 1X/菜单期间仍要推进 credit，否则生产者卡死。
- 生产者只在**消费端置了能力位之后**才开闸门：任意新旧组合都不会死锁。

---

## 26.6 Thread A 状态机

```
loop:
  1. drain WGC（全排空）；colour.update；colour_dirty=true, colour_arrived=true
  2. if colour_dirty:
        sink = colour.convert_next()        // 双 sink 交替
        Signal(colour_fence[sink_idx], v)   // 交给 B
        colour_dirty=false
  3. if pend 空:  seq = acquire_next()      // FIFO：key == last+1
  4. 取池：pool = free_pool()               // 无空闲：等 B 完成（10ms 超时→丢最老）
  5. prep 提交（compute 队列）：
        Wait(producer fence(slot))
        copy ring.mv(slot) → mv_pool[pool]
        copy ring.depth(slot) → dep_pool[pool]
        if size != out: upscale(up_idx=交替) 写 upscale[up_idx]
        Signal(prep_fence, ++prep_seq)
  6. push Prepared{seq,pool,up_idx,sink,prep_val,col_val,qpc_us} 到 ring
        若 ring 满：丢弃最老（consumed_seq = max(consumed, 老.seq)）
  7. ack：等待 prep_fence 完成（CPU ≤5ms，超时记 timeout 但仍 ack）
        ring.ack(seq)
        df_presented_seq = max(df_presented_seq, seq)
        SetEvent(df_presented_event)
```

**禁止项**：A 中不得调用任何 XeFG API；不得用“最新 publication”代替 FIFO；
不得在 prep 提交后立刻 ack。

---

## 26.7 Thread B 状态机

```
loop:
  wait(frame_ready | tick)，tick = k * 1e6 / refresh_hz
  if ring 非空:
        p = pop_oldest()
        if (prep_fence[p] 未完成) 等 ≤5ms（超时：consumed_seq=p.seq，丢帧，continue）
        if (colour_fence[p] 未完成) 等 ≤5ms
        thisPid = pid++
        tag_res(colour=p.sink, mv=p.mv_out, dep=p.dep_out)
        tag_constants(pid, meta)      // metadata 补齐（mv_scale/jitter/proj）
        set_present_id(pid)
        backbuffer 拷贝（p.sink → backbuf）
        fg.present(sync=0)            // 允许阻塞；阻塞只影响本线程
        release pool/upscale/sink
        df_presented_seq = max(df_presented_seq, p.seq)   // 呈现也推进 credit
  else:
        tick 到且无帧：连续 1 次 reuse 上一批；否则记 underrun 并保持 1X 输出
  维护：present 起点锚定面板网格（grid += k*vblank，落后只重锚），pid 单调
```

**禁止项**：不得用“present 间隔”算 D；丢帧不得自增 pid；reuse 不得连续 >1 次。

---

## 26.8 1X / 菜单 / 加载 / 断线

| 场景 | A | B | credit |
|---|---|---|---|
| FG 正常 | 全流程 | tag+Present | 正常推进 |
| 菜单（fg_enabled=0） | 只做 colour，不 prep MV/depth | 只 Present 颜色 | **仍推进** |
| 加载（pub 停） | 空闲休眠 | 保持最后画面 | 自然停止推进 |
| 库故障/设备移除 | 退出 | 退出 | 生产者 50ms 超时后 free-run |
| 消费端崩溃 | — | — | 生产者超时 free-run（必须有） |
| anchor generation 变化 | 暂停并清环 | 排空并重建 pid/资源 | 清零 df_presented_seq |

---

## 26.9 超时矩阵（每个等待都必须有动作）

| 等待点 | 超时 | 动作 |
|---|---|---|
| producer credit | 50ms | 丢帧，`credit_stall++`，继续 |
| A 取池 | 10ms | 丢最老 prepared，ack 并推进 consumed |
| A ack 前等 prep fence | 5ms | 记 `prep_timeout++`，仍 ack |
| B 等 prep fence | 5ms | 丢该帧（consumed=seq），继续 |
| B 等 colour fence | 5ms | 用上一 sink；不可用则 1X |
| B Present | 库决定 | >200ms 记 fault，切 1X，不重试 |

---

## 26.10 指标与验收（v2 必须打印）

每秒一行（`[v2]`）：

```
[v2] acq=60 pub=60 ps=60 ring=1 pool=2/2 present=3.2ms p99=8.1ms pid=4521 D=16.7 credit=0.4ms stall=0
```

| 字段 | 含义 | 目标 |
|---|---|---|
| `acq` | A 每秒成功 acquire 的 publication | = pub |
| `pub` | producer 每秒发布数 | — |
| `ps` | B 每秒 Present 次数 | 60 / 40 |
| `ring` | prepared ring 当前深度（1s 均值） | 1~2 |
| `pool` | 空闲池数量 | ≥1 |
| `present` / `p99` | Present 耗时均值/p99 | <10ms |
| `D` | frameRenderTime（真实 publication 间隔） | 16.7 / 25.0 |
| `credit` | A 推进 credit 的耗时（含 fence 等待） | <1ms |
| `stall` | 本秒超时计数（credit/prep/colour） | 0（加载窗口除外） |

**验收不变式（debug build 断言 + 运行时计数）**

| ID | 不变式 |
|---|---|
| INV-1 | `presented ∪ dropped = published`，无缝无重 |
| INV-2 | 生产者写槽前，该槽旧 seq 已 consumed |
| INV-3 | pid 每次 Present 严格 +1 |
| INV-4 | B 引用的池资源在被释放前不被 A 重写 |
| INV-5 | 稳态 `acq == pub`（1s 窗口） |
| INV-6 | dt p95：60x2<18ms、40x3<27ms |
| INV-7 | `credit_wait` p99 <10ms |
| INV-8 | `ring depth ≤ 2` 且 drops 与 consumed 一致 |

---

## 26.11 任务分解（新会话按顺序执行）

### P1 · producer credit（不改 v1 默认行为）—— ✅ 已落地

文件：`src/transport/xm_producer_win.cpp`（+ 纯逻辑 `include/mgpu/runtime/credit_gate.h`、
单测 `tests/test_credit_gate.cpp`、消费端写入点 `src/runtime/consumer_main_win.cpp`）

- [x] 新增 `MGPU_CREDIT`（默认 0）与 `in_flight_max`（env `MGPU_INFLIGHT` 可覆盖，0=自动）
- [x] 在**发布前**（写 frames / 写槽之前）执行 credit 等待：
      `while ((seq-base) - (consumed-base) >= n) WaitForSingleObject(kDfAckEvent, 50)`
      · mode 2（CMD_OPEN）闸门在 `on_record` 的 `pick_slot` **之前**（拷贝就是写槽）；
      · mode 0/1 闸门在 `api_present` 的 `pick_slot` 之前。
- [x] 超时计数 `credit_stall`（+ `credit_waits/wait_us`）→ `DfSync.df_credit_*` +
      producer JSONL（`credit_stall/credit_waits/credit_inflight/credit_wait_us`）+ 每秒
      `credit: live=… inflight=… link=…us stall=…` 日志行
- [x] 发布后仍按 PaceLimiter 推进（速率职责不变）
- [x] 消费端（v1）只在 `MGPU_CREDIT=1` 时写 `df_presented_seq/df_presented_qpc` +
      `SetEvent(kDfAckEvent)`；默认路径一个字节都不写

验收：P1 的真验收不是 `acq==pub`（见下面的实测结论），而是：
**窗口生效 `lead = head - consumed <= in_flight_max + 1` + `credit_stall ≈ 0` +
consumer `[stall] pub+>=3` 从 8 次/轮降到 ~0**。
脚本：`03b_run_game_credit.bat` → `23_run_credit.bat` → `24_credit_report.bat`（自动判定）

> **P1 实测（2026-12-05，CP2077 3840x2160 HDR，k=2，RX6750GRE+3080Ti）**
>
> | 指标 | 无 credit（baseline） | `MGPU_CREDIT=1` |
> |---|---|---|
> | producer `lead`（head−consumed） | 无界（≈ pub 累计） | **2~4（= in_flight_max）** |
> | producer `credit_stall` | — | 2（整轮） |
> | consumer `[stall] pub+>=3` | 8 次/轮（24 次事件） | **2 / 1** |
> | `acq` vs `pub` | 35.4 vs 43.6 | 45.9 vs 60.7 |
> | `ps` | 41.3 | 45.9 |
>
> 结论：**闸门按设计工作**（lead 被钉在窗口内、突发间隔从 8 次降到 ~0），但
> `acq` 仍比 `pub` 少 **11~17/s** —— 这一项 P1 **不可能修好**，原因在 v1 的取帧方式：
>
> * v1 用 `acquire_any()` 取**最新** publication（§26.14-2 明令禁止）；窗口允许生产者领先
>   2~4 帧，所以每次跳过的中间 key 就被“吞掉”；
> * 被吞掉的 key 又被 `df_presented_seq` 一跳越过（ack 的是“我取到的那个 key”），
>   **credit 完全看不见这些丢失** → INV-1（无缝无重）在 v1 上不成立。
> * 另外 v1 单线程 `present≈7.9ms`（`pmax 27.8ms`）压住了采集，`loop=13~15ms`，
>   这是 `ps≈46` 而不是 60 的直接原因。
>
> 所以 `acq==pub` 要在 **P2 的 `acquire_next()`（严格 key==last+1 FIFO）+ 线程 A/B
> 分离** 之后才可能达成；P1 的产物是“背压基础设施 + 可观测性 + 两个真 bug 的修复”。
>
> P1 期间修掉的两个 bug（都是这次实测才暴露的）：
> 1. **mode 2 的无数据帧绕过闸门**：consumer 退出后 `head` 仍以 ~50/s 前进、
>    `consumed` 冻结，`lead` 从 52 一路涨到 192+。现在 `api_present` 对“本帧没在
>    on_record 过闸”的所有路径也过闸（`g_credit_gated_seq`）。
> 2. **无数据帧虚增 head**：`published_val == 0` 的帧（title 没给 CMD_OPEN / mv 为空）
>    credit live 时不再发布（`meta_skip` 计数），否则 `acq≈pub` 永远不成立。
3. **`jmp` 可观测 + `MGPU_ACQUIRE_FIFO`**：`XmConsumer` 新增 FIFO 取帧开关
   （= §26.12 的 `acquire_next()` 预览），默认关（v1 行为）；打开后 `[rate] jmp=`
   应归零，`acq` 与 `pub` 才可能相等。这一项原本属于 P2，提前做成 env 开关是为了
   用一次真机 A/B 证明“差距全部来自取最新”。

离线验收：`ctest -R mgpu_credit_gate_tests`（90 断言：公式/clamp/env/基线/重锚/统计/看门狗）

> **T0~T3 真机结果（2026-12-05，四个场景各 60s，脚本 `29..32`）**
>
> | 场景 | pub | acq | gap | jmp | ps | present | lead | stall |
> |---|---|---|---|---|---|---|---|---|
> | T0 无 credit · newest | 60.6 | 48.4 | 12.2 | 12.2 | 48.4 | — | 无界 | 4 次大间隔 |
> | T1 credit · newest | 60.7 | 49.2 | 11.5 | 11.2 | 49.2 | 5.0ms | **2~4** | `[stall]>=3` = 0 |
> | T2 credit · **fifo** | 60.9 | 49.2 | 11.7 | 11.1 | 49.2 | **13.9ms** | 3 | 1 |
> | T3 40x3 · fifo | 18.7 | 14.8 | 3.9 | 4.3 | 25.3 | 0.01ms(1X) | 8→死锁 | 448 |
>
> 结论（都写进 §26.9 的超时矩阵了）：
> 1. **T1 证明窗口生效**（lead 2~4、`[stall] pub+>=3` 8→0），但 gap 依旧 11.5/s。
> 2. **T2 证明"FIFO 不是 v1 的解法"**：取最旧喂给 XeFG → `present` 5.0→13.9ms、loop 20.7ms
>    > 输入 16.7ms → 结构性追不上，`link` 283ms。**v1 别再开 `MGPU_ACQUIRE_FIFO`**；
>    这正是 v2 要拆 A/B 线程的理由。
> 3. **T3 复跑（P1.1 修复后）通过**：`pub 39.7 / acq 39.6 / gap 0.1 / jmp 0 / stall 0 /
>    lead<=inflight / ps 39.6`、看门狗只工作 3s（换挡期）。→ **40x3 + FIFO 已达标**。
>    FIFO 之所以在 k=3 可行而在 k=2 不可行：输入周期 25ms 时 `present 13.9ms` 还剩余量；
>    16.7ms 时就没了。所以 **60x2 必须 P2 的双线程**。
> 4. **T3 首跑复现了 §26.14-4 的死锁**：换挡 → `gen=2` 重连 → 消费端 1X、`acq_ok=0` 不 ack →
>    `df_presented_seq` 冻结 → 生产端每帧等 50~100ms → 游戏 **12 Hz**，且退出 consumer 后
>    仍不恢复。已修（见 §26.17 P1.1）。

判据（真机一次跑完就能看出对错）：

| 位置 | 期望 | 说明 |
|---|---|---|
| producer log `credit: live=1` | 两侧都开了 | `live=0` = 消费端没开或没连上，闸门自动 free-run |
| producer log `inflight=` | k=2 稳态 2~4 | `MGPU_INFLIGHT` 可钉死做对照 |
| producer log `lead=` | **≤ inflight+1 且不随时间增长** | ★ P1 的核心验收（窗口生效） |
| producer log `stall=` | 整轮 ≤4（加载/编译期例外） | 50ms 超时次数 |
| producer log `meta_skip=` | 稳态不增长 | 无数据帧被抑制的次数（§ 上面的 bug 2） |
| consumer `[stall] pub+>=3` | ≤2 次（基线 8 次/轮） | 突发间隔 |
| consumer `[rate] acq=/pub=` | 差 11~17/s 是 **v1 的已知上限** | 需要 P2 `acquire_next()`，不是 credit 失败 |

> **v1 的 credit 水位口径（重要，别按这个去评判 v2 的对错）**：v1 是单线程循环，
> `df_presented_seq` 在 `ring.ack(seq)` 之后推进 —— 那是“本帧已通过 wait_ready（槽 fence）
> 且已做 present/skip 决策”的时刻，所以是**取用**口径而不是严格**呈现**口径。
> v1 的 pend 队列（`MGPU_PEND_DEPTH`，默认 1）会把有效在飞量再抬 1~N 帧。
> v2（§26.6/§26.7）必须严格在 prep fence 之后、按“呈现或丢弃”推进，不得照抄这里。


### P2 · v2 骨架（采集/准备线程 + 环 + 池）

新增：`src/runtime/consumer_v2_win.cpp`、CMake target `mgpu_consumer_v2`（WIN32）

- [ ] 窗口/交换链/colour/XeFG 初始化：从 v1 复制**最小集**
      （`create_window`/`show_overlay`/`XessFgInitDesc`/`ColourBridge`/`WgcCapture`）
- [ ] 资源池：`mv_pool[2]/dep_pool[2]`（尺寸取 `ring` stream 的 render 尺寸）
- [ ] prep 队列（compute）+ `prep_fence`
- [ ] `Prepared`/`V2Ring`（深度 2）+ auto-reset event
- [ ] Thread A（§26.6）
- [ ] `XmConsumer::acquire_next()`（FIFO，v1 不使用）

### P3 · v2 呈现线程

- [ ] Thread B（§26.7）：tag_res/tag_constants/set_present_id/backbuffer 拷贝/Present
- [ ] pid 单调、面板网格锚定（present 起点 + k*vblank）
- [ ] reuse（最多 1 次）/underrun 计数
- [ ] 1X 路径（`colour_arrived`）

### P4 · 打磨与观测

- [ ] `[v2]` 每秒指标、INV-1..8 断言
- [ ] anchor generation 变化重连（清环、清 pid、清 df_presented_seq）
- [ ] 设备移除/fault → 1X
- [ ] 测试脚本 `30_run_consumer_v2.bat`、`31_v2_ab_report.bat`

---

## 26.12 代码骨架（新会话可直接照此写）

```cpp
// xm_consumer.h 追加（v1 不使用，行为不变）
bool acquire_next(uint32_t& slot, uint64_t& seq, uint32_t& fid);  // 只取 key == last_+1

// consumer_v2_win.cpp
struct V2Ctx {
    // 设备/队列
    ComPtr<ID3D12Device> dev;
    ComPtr<ID3D12CommandQueue> q_pres;   // B：XeFG 主队列
    ComPtr<ID3D12CommandQueue> q_prep;   // A：copy/upscale
    ComPtr<ID3D12Fence> prep_fence, col_fence;
    // 组件
    XmConsumer ring; ColourBridge colour; XessFgBackend fg; MvDepthUpscale up[2];
    // 池
    ComPtr<ID3D12Resource> mv_pool[2], dep_pool[2];
    bool pool_busy[2];
    // ring
    V2Ring ringq;
    std::atomic<uint64_t> consumed{0};
};

void thread_capture(V2Ctx&);// §26.6
void thread_present(V2Ctx&);// §26.7
int main() { init_all(); std::thread a(thread_capture,std::ref(c)); std::thread b(...); ... }
```

---

## 26.13 测试剧本

| 脚本 | 内容 |
|---|---|
| `30_run_consumer_v2.bat` | 运行 v2（日志 `logs\v2_out.log`），env 全部显式设置 |
| `31_v2_ab_report.bat` | 解析 `[v2]` 行，输出 acq/pub/ps/ring/present p99/credit/stall 与 dt 分布 |

跑法：`03_run_game` → `30`（60x2 → 40x3 → 60x2）→ `31`；与 v1 的 `10` 对比。

---

## 26.14 设计错误清单（历史教训，逐条禁止）

1. 用 present 间隔算 D（负反馈，锁死 48~53 批）。
2. 取最新 publication 代替 FIFO（漏帧、D 失真）。
3. prep 提交后立即 ack（生产端覆盖 → 重影）。
4. 菜单/1X 停止 ack（生产端 credit 死锁）。
5. A 线程调用 XeFG API（线程不安全 + 阻塞反噬采集）。
6. 无条件 reuse（连续重复对，观感更差）。
7. 降 slots 不加 credit（已实测重影）。
8. BufferCount>4（XeFG device removed）。
9. 让 B 等 A 的“未来”fence（需按帧 fence，不能按队列）。

---

## 26.15 与 v1 的隔离与回滚

| 项 | v1 | v2 |
|---|---|---|
| 二进制 | `mgpu_consumer.exe` | `mgpu_consumer_v2.exe` |
| 源文件 | `src/runtime/consumer_main_win.cpp` | `src/runtime/consumer_v2_win.cpp` |
| producer credit | `MGPU_CREDIT` 默认 0（不生效） | 运行 v2 时显式 `MGPU_CREDIT=1` |
| 回滚 | 不部署 v2 即回到现状 | `MGPU_V2=0` 或直接不运行 30 脚本 |

---

## 26.16 新会话启动清单

1. 读本文件 + `25_CONSUMER_SCHEDULE.md` + `02_INVARIANTS.md`
2. 按 §26.11 的 P1 → P4 顺序实现，每步提交可单独回滚（**P1 已完成**，见 §26.17；从 P2 开始）
3. 每步用 §26.10 的指标验收；不达标先修设计，不加参数
4. 全部通过后，在 `23_TESTHARNESS.md` 追加一节记录 v2 实测数据


---

## 26.17 P1 落地记录（2026-12-05）

| 项 | 内容 |
|---|---|
| 新增 | `include/mgpu/runtime/credit_gate.h`（纯逻辑闸门，header-only） |
| 新增 | `tests/test_credit_gate.cpp`（82 断言，`ctest -R mgpu_credit_gate_tests`） |
| 新增 | `scripts/testharness/templates/23_run_credit.bat.in`（P1 验收脚本；harness 再跑一次 `gen_trackb_harness.sh` 生成 `.bat`） |
| 修改 | `src/transport/xm_producer_win.cpp`（闸门接线：`on_record` 写槽前 / `api_present` 选槽前 + 诊断 + 每秒 `credit:` 行） |
| 修改 | `src/runtime/consumer_main_win.cpp`（`MGPU_CREDIT=1` 时发布 `df_presented_seq/qpc` + `SetEvent(kDfAckEvent)`） |
| 修改 | `third_party/mgpu_shared/mgpu_shared.h`（`DfSync` 尾部追加 credit 字段 + `kDfCreditPresented`） |
| 修改 | `include/mgpu/metrics/telemetry.h`（`credit_*` 计数器 + JSONL 四个键 + `kEvCreditStall`） |
| 修改 | `docs/rewrite/07_COMPONENT_INDEX.md`（组件行 + consumer v2 状态） |
| 实测 | 2026-12-05 真机（CP2077 4K HDR k=2）：`lead` 2~4、`stall` 2、`[stall] pub+>=3` 8->1；`acq 45.9 / pub 60.7`（FIFO 差需 P2） |
| 修复 | ① mode 2 无数据帧绕过闸门（`g_credit_gated_seq`）② 无数据帧虚增 head（`meta_skip`） |
| P1.1 修复 | ③ **看门狗 1**：`df_presented_qpc` 静默 >200ms → 生产端 free-run（消费端崩溃/退出不再钉住游戏） |
| | ④ **看门狗 2**：连续 3 次超时 → 先 free-run，等消费端有进展再上闸（永不自锁） |
| | ⑤ 等待步长 50ms → 5ms（单次等待封顶 ~50ms，不再出现 100ms） |
| | ⑥ 消费端 1X/菜单/无帧时仍**推进 credit 水位到 producer head**（`have==false` 分支） |
| | ⑦ 消费端正常退出时清 `df_credit_flags` 并唤醒生产者（立即 free-run） |
| 已知限制 | ⑧ **consumer 一死，画面就停在最后的呈现节奏**：`MGPU_OWN_CHAIN=1` 时游戏交换链是我们的，
| | 只有 consumer 里的 `fg.present()` 会驱动 flip；生产者侧已经释放（实测 `engage=0`、
| | `acc_p50` 16.67→13.7ms），但显示不会自己恢复 —— **必须重启游戏**。
| | 修法（P2 候选）：producer 检测“无 presenter >500ms”后把链交还/直通 Present。 |

默认行为（`MGPU_CREDIT` 未设）：`xm_producer` 不读不写任何 credit 字段；v1 consumer 不写
`df_presented_seq`。除新增的 JSONL 键外，**二进制行为/日志格式与 P1 之前一致**，可随时回退：
去掉 `MGPU_CREDIT=1` 即回到 v1 的 free-run（等价于没有 credit）。

P1 之后仍待解决（P2~P4）：**单线程 Present 阻塞采集**这个根因 P1 只缓解、不消除 ——
`present≈4~5ms` 且偶发 200ms+ 时 `ps/acq` 依然会被拖住，真正的解是 §26.6/§26.7 的双线程。

---

## 26.18 P2 进度（2026-12-05）

### 已完成（step 1/3）：可离线验证的地基

| 项 | 文件 | 验收 |
|---|---|---|
| `Prepared`（颜色+MV **绑定**，根治双队列追及）+ SPSC 深度 2 环 | `include/mgpu/runtime/prepared_ring.h` | `mgpu_p2_infra_tests`（41 断言） |
| `xm::pick_next_key()`：newest / FIFO + 跳跃量 | `include/mgpu/transport/acquire_policy.h` | 同上 |
| `XmConsumer::acquire_next()`（严格 key 递增；跳跃量进 `jumped()`） | `src/transport/xm_consumer_win.cpp` | Windows 41/41 ctest |

设计上两处相对原文的修正（都写死在注释里）：

1. **环满时丢“新”帧而不是“最老”**（§26.6-6 原文）：丢最老要求写者推进读指针 =
   两个消费者，SPSC 就不成立（B 可能正在读被腾出的槽）。丢新帧对 credit 的效果等价
   （被丢的 seq 立刻推进 consumed），代价只是 B 多呈现一拍旧数据（深度 2 ≤33ms）。
2. **`acquire_next()` 不复用 `acquire_any(fifo)`**：v2 用独立接口 + 纯策略函数，
   便于在 Linux 单测里直接构造 16 槽场景验证“跳跃量”，也避免 v1 的行为被牵动。

### 已完成（step 2/3）：consumer_v2_win.cpp（双线程）

新增 `src/runtime/consumer_v2_win.cpp`（约 780 行）+ CMake target `mgpu_consumer_v2`；
Windows 构建 **0 error / 41 ctest 全过**，产物 `bin\mgpu_consumer_v2.exe`。

| 块 | 实现要点 |
|---|---|
| A（thread_capture） | drain WGC（全排空、只留最新颜色）→ acquire_next()（严格 FIFO）→ 取池（10ms 超时丢帧）→ 等 producer 槽 fence（20ms）→ colour convert + copy mv/dep + 可选 upscale **一个 list 一个 fence** → push → prep fence 后 ack；没有可取帧时**仍推进 credit**（1X/菜单不死锁） |
| B（thread_present） | pop → 等 prep fence（5ms 超时丢帧+释放池）→ k*vblank 网格节奏 → 取 proxy 链后缓冲 → tag_res(MV/DEPTH) → tag_constants → set_present_id → BACKBUFFER → sink 拷进后缓冲 → present(0) → 释放池 → 推进 credit |
| 指标 | `[v2] acq= pub= ps= ring= pool= present= pmax= prep= pid= D= credit= stall= push= drop= ackto= jmp=` |

首版刻意**没有**（等 60x2 达标再加）：OSD / 输入穿透 / HUDless tag / JSONL / block-25 批调度 /
设备移除恢复。Present 允许阻塞且只影响 B —— 这正是 v2 与 v1 的根本区别。

### 待做（step 3/3）：脚本与 A/B

`34_run_consumer_v2.bat`（已加）+ `35_v2_report.bat`（已加，解析 [v2] 行给 PASS/WARN）；
还差 `36_v1_v2_ab.bat`（v1 [rate] vs v2 [v2] 的 ps/present/stall 并排对比）。

### 原计划（保留供对照）：分块设计

逐块对齐 §26.6/§26.7（实现时按此顺序落地）：

| 块 | 内容 | 依赖（从 v1 复制的最小集） |
|---|---|---|
| init | 窗口（隐藏）/ 显示适配器 / d12+d11 / 队列 / XeFG desc 路线 / ColourBridge / upscale×2 / WGC / ring | v1 `create_window`、适配器枚举、`scd`、`XessFgInitDesc` |
| 池 | `mv_pool[2]`/`dep_pool[2]`（渲染分辨率）+ 空闲位图；`sink` 用 ColourBridge 双 sink | `make_local` 同款 |
| 线程 A | drain WGC → `colour.convert`（交替 sink）→ `acquire_next()` → 取池 → copy(等 producer fence) → upscale → Signal(prep_fence) → push → **prep fence 后 ack + 推进 credit（1X/菜单也推进）** | v1 `prep_inputs` 的队列形态 |
| 线程 B | pop → 等 prep/colour fence（5ms 超时丢帧）→ `tag_res`/`tag_constants`/`set_present_id` → 后缓冲拷贝 → `fg.present(0)` → 释放池 → 推进 credit | v1 tag 段（2000~2160） |
| 指标 | `[v2] acq= pub= ps= ring= pool= present= p99= pid= D= credit= stall=`；INV-1..8 计数 | §26.10 |

### step 3/3：脚本与验收（当前状态）

| 脚本 | 状态 |
|---|---|
| `34_run_consumer_v2.bat` | ✅ 已加（跑 `mgpu_consumer_v2.exe`，日志 `logs\c_v2_out.log`，arg1=k） |
| `35_v2_report.bat` + `v2_report.ps1` | ✅ 已加（解析 `[v2]` 行 + producer `credit:` 行 → acq/pub/ps/ring/pool/present/pmax/prep/D/drop/ackto/jmp + PASS/WARN） |
| `36_v1_v2_ab.bat` | ⬜ 待做（v1 `[rate]` vs v2 `[v2]` 并排） |

验收门槛（§26.1）：60x2 `ps=60±1`、`acq=pub±1`、`[stall] pub+>=3 = 0`、`present p99<10ms`。

### P3：异步策略全面落地（2026-12-05，v2 内实现）

| # | 策略 | 改动 | 预期指标 |
|---|---|---|---|
| P3-1 | upscale **直读 ring 槽** | 需要上采样时不再走 mv/dep→池的两次 1440p 拷贝（省 6 个 barrier）；`pool=kNoPool` 不占池 | `prep 6.2 → 3~4ms` |
| P3-2 | **双 prep list + 延迟 ack** | A 提交后不再 CPU 等自己的 fence；ack 推迟到下一轮开头确认（仍满足 §26.14-3） | A 吞吐↑、`push→60` |
| P3-3 | **抓取 lane（线程 C）** | WGC + D3D11 拷贝 + Flush 独立线程，`colour_mu` 与 A 的 convert 互斥 | A 不再吃 D3D11 抖动 |
| P3-4 | **Present 前只留 tag 提交** | 4K sink→后缓冲拷贝改为异步提交（在节拍等待之前），Present 时刻队列几乎为空 | `present → 5~8ms` |
| P3-5 | 控制面精修 | 落后一整拍只追半拍（不再重锚到当前）；D 用 producer 逐帧 `qpc_us` | `outj` 抖动↓ |

纪律（两次事故的总结）：**每个异步交接 = fence + timeout + counter + fallback**；
回收/归还必须在独立路径（不能挂在成功分支后面）。

### P3 实测结论（2026-12-05，4K/k=3 首次全项达标）

```
[v2] render 2560x1440 -> output 3840x2160, k=3 hz=120
acq=40 pub=40 ps=40  ring=0 pool=4/4  present=1.8ms(pmax 3.7)  D=25.00
jmp=6  drop=0  ackto≈0  stall=0        -> out = 40x3 = 120 Hz
```

| §26.1 门槛 | 结果 |
|---|---|
| `ps=40±1`（k=3） | **40** ✅ |
| `acq=pub±1` | 40/40 ✅ |
| `[stall] pub+>=3 = 0` | 0 ✅ |
| `present p99 < 10ms` | pmax 3.7ms ✅ |

三个决定性修复（都在本轮真机数据里被证实）：
1. **`max_interpolated = USE_MAX_SUPPORTED`**：写成 `k-1` 时 k=3 的 present 崩到 300ms（黑屏 15Hz）。
2. **写 `DfSync.presented_seq/presented_qpc`**（PaceLimiter 的心跳/ack）：不写 → `engage=0` → 生产者自由跑 66~68/s。
3. **v2 必须发布 pace**（`publish_pace`）：不发布 → k/us 节拍完全错配。

以及一条反直觉但可复现的事实：**`fg.present()` 的成本随插值深度变化**
（k=2 → 21ms；k=3 → 1.8ms）。因此 4K 的 120Hz 输出应走 40x3，60x2 在 4K 上被
present 卡在 out≈94。详见 `23_TESTHARNESS.md §23.10` 的能力表。

### P3 收尾：**叠窗 Z 序 / 窗口样式**（2026-12-05，画面“看起来是原生帧”的根因）

症状：`frames=3 / out=120 / present≈2ms / OSD 数字全对`，但**快速转视角时画面与原生一模一样**，
RTSS 也只报原始帧率（37）。

根因（与 v1 逐条对比后才看出来）：

| 项 | v1 | v2（缺陷版） | 后果 |
|---|---|---|---|
| 窗口样式 | `plan.style = WS_POPUP`（创建后 `SetWindowLongPtrW(GWL_STYLE, WS_POPUP)`） | `WS_OVERLAPPEDWINDOW`（带标题栏/边框） | 客户区被内缩，交换链区域对不上 |
| Z 序维护 | `maintain_overlay()` 每 `kOverlayMaintMs` **重新 `SetWindowPos(HWND_TOPMOST)`** + 按游戏客户区重锚 | 无 | CP2077 无边框全屏会自己抢 topmost → 叠窗被压到**下面**，屏上是游戏自己的画面；OSD 因独立 topmost 仍在上面，所以“数字对、画面不对” |

修复：`WS_POPUP` + **每秒**重设 `WS_EX_TOPMOST|TOOLWINDOW|NOACTIVATE|TRANSPARENT` 并 `SetWindowPos(HWND_TOPMOST)`，
同时把 OSD 重新置顶。修复后画面立刻正确。

> 教训（写进 §26.14 的同类问题）：**“OSD 正确”不能证明“画面正确”** —— OSD 是独立分层窗口，
> 叠窗被盖住时 OSD 依然正常显示。判断“画面到底是谁的”必须看叠窗的 Z 序/样式。

## §26.19 平滑度量化 + 指标落盘 + A 线程延迟 ack（本轮）

### 26.19.1 为什么不用“平均帧率”

平均 60fps 也可以是 “30 + 90” 交替，肉眼明显顿挫。对观感负责的是**呈现间隔的尾部**：

| 指标 | 含义 | 判据 |
|---|---|---|
| `p50` | 中位呈现间隔 | 应 ≈ `1000/(hz·k)` |
| `p99` | 尾部间隔 | **最能反映“顿一下”** |
| `jit` / `cv` | 间隔标准差 / 变异系数 | `cv ≤ 0.05` 为平滑 |
| `hit` | 间隔 > `target×1.5` 的次数 | `≤ 1/秒` 为平滑 |
| `score` | `p99/p50` | `≤1.15` 平滑，`>1.5` 明显顿挫 |

实现：`include/mgpu/runtime/smooth_stats.h`（纯 C++，Linux 单测 `test_smooth_stats`）。
在线打印（每秒一行，独立于主指标行，老解析器不受影响）：

```
[v2] smt n=37 p50=25.02 p99=26.31 max=33.10 jit=0.86 cv=0.034 hit=0 sc=1.05 tgt=25.00
```

> 采样口径：**只有 `fg.present()` 成功才计入**（`skip` 不计，否则统计被污染）。
> 中位数对偶数样本取中间两个的均值 —— 否则 8/25 交替会被误算成 25。

### 26.19.2 JSONL 指标

默认开；`MGPU_V2_JSONL=0` 关闭，`MGPU_V2_JSONL=<path>` 指定文件
（harness 里设为 `logs\<名称>_metrics.jsonl`，一行一秒，追加写）：

```json
{"epoch":1765...,"ts":24000,"k":3,"st":0,"acq":37,"pub":37,"ps":37,"pres_avg":1.9,
 "pres_max":3.5,"prep_avg":120,"prep_max":2400,"ring":0,"jmp":0,"drop":0,"skip":0,
 "idle":456,"prepto":0,"stall":0,"D":25.4,"smt_n":37,"p50":25.02,"p99":26.31,
 "smax":33.1,"jit":0.86,"cv":0.034,"hit":0,"sc":1.05,"credit":1}
```

报表 `v2_report.ps1` 新增 “smoothness” 段并纳入最终 `[PASS]` 判据
（`sc ≤ 1.15 且 cv ≤ 0.05 且 hit/秒 ≤ 1`）。

### 26.19.3 A 线程 prep 等待：**试过延迟、已撤销**（数据驱动）

`prep=9513us` 是 A 每帧等自己 prep fence 的阻塞（27ms 预算的 35%），看着像纯浪费，
于是曾改成「本帧不等、把 ack 推到下一轮」。**实测证明是净亏**：

| 窗口 | p99 | jit | cv | sc |
|---|---|---|---|---|
| `skip=0`（47:11s / 49:23s） | 33~35ms | 2.3~3.1 | 0.08~0.12 | 1.22~1.29 |
| `skip>0`（47:6s / 49:35s） | **52~67ms** | 6.3~9.9 | 0.23~0.31 | 1.95~2.37 |

原因：A 循环里没有别的事可做，等待只是从 A **转嫁给 B**（B 等 12ms 超时 → `pres_skip`
跳一帧 → 下一个间隔变成 2×）。而 A 侧 `prep` 仍是 8~9ms，两头都没省。

结论：**保留「本帧等到 GPU 完成再入环」**。B 拿到的帧永远已就绪 → `skip=0`，
这是 p99 干净的前提。真要降这段等待，得减少 prep list 的 GPU 工作量
（4K 颜色转换 + upscale），而不是改等待的位置。

### 26.19.5 retiming：**实现过，默认关闭**（数据证明净亏）

诊断发现 `next_due` **从未推进**（只在首帧被赋 `t`，之后 `wait_g` 恒为负）
→ 实际是"输入到就 present"，网格形同虚设。

于是实现了一版自适应网格（目标 = `max(k*vblank, EMA输入间隔)`，夹在 `[base, base*1.3]`，
半格弹性 + 落后重锚 + `backlog` 不等待）。**实测结论：在"环深 2 + 池 4"下是净亏。**

| 47（固定 k=3） | 好窗口 | 坏窗口 | 坏窗口的 `drop` | 好窗口的 `drop` |
|---|---|---|---|---|
| 无 retiming（21:22 跑） | 11s | **6s** | — | — |
| 有 retiming（21:37 跑） | 12s | **27s** | **3.52** | 0.50 |

机制：B 一旦在网格上 hold，池就**延迟释放** → A 拿不到池 → `drop` → 被丢的帧让下一个间隔
变成 2× → 顿挫。retiming 的缓冲必须由"环深度 + 池数量"提供，而不是靠扣住当前帧。

所以现在：`MGPU_V2_RETIME=1` 才开（默认关）。要用它必须同时做另一个实验：
**环深 3~4 + 池 6~8**（多 ~2 帧延迟、~130MB 显存），否则一定复现 drop。

> 另一半（`EMA` 采样输入间隔、网格推进"只有真 Present 才占格"、落后重锚）都保留了 ——
> 它们本身是对的，只是"hold"这个动作在当前缓冲预算下不能做。

### 26.19.6 队列优先级：GPU 饱和下的确定性（本轮真正的收益）

`gpu_busy_p50 = 26.4ms / acc_p50 = 26.5ms` → **GPU 99.6% 满载**。
默认优先级的 prep（copy/convert 9.5ms）会被游戏的图形工作排到后面，完成时刻不可预测：

```
49: 坏窗口 skip=3.18（B 等 prep fence >12ms）/ 好窗口 skip=0.04
    prepto 也同时升高 -> A 侧 20ms 等待也会超时
```

改法：`q_pres`(DIRECT) 与 `q_prep`(COMPUTE) 都用 `D3D12_COMMAND_QUEUE_PRIORITY_HIGH`
（`MGPU_V2_QPRIO=0` 回退）。语义上是让我们的 9.5ms prep 有确定的完成时间，
代价是游戏的帧时间会略增（但 `w` 由生产者实测，k 决策会自动跟上）。

### 26.19.7 retiming 之外的三项（保留，均生效）

| 项 | 问题 | 改法 |
|---|---|---|
| **cap 区间迟滞无效** | 生产者 `publish_cap` 只填 `work_p50`，`period_p50=0` → `lo_hz=0` → `k_cap_band()` 判无效 | `publish_cap(ws, sync, period_p50_us)`，顺手算 `lo=1e8/period`、`hi=1e8/work`（Hz×100）。本场景 `lo=37.7Hz, hi=37.9Hz` → 区间 `[3,3]`，k 锁死在 3 |
| **启动期尖峰** | 游戏启动期着色器编译/加载（`D=56.8ms`、`p99=270ms`），MEASURE 只 0.3s 就决策 | `kMeasureMinMs=1200`：MEASURE 至少 1.2s 才允许判稳 |
| **单样本污染 k** | `tin.w_ms` 用最新一个样本，一次尖峰就把 k 顶高一档 | 决策输入改为**最近 4 个样本的中位** |

### 26.19.7 关于 4K 颜色转换（不能砍，但要知道代价）

`colour.convert`（4K 全屏 pass）是**业务必需**的：WGC 抓到什么就必须处理什么，
用户 HDR/SDR 设置各异，无法假设格式。但量化数据必须记住：

```
gpu_busy_p50 = 26.4ms / acc_p50 = 26.5ms  ->  GPU 99.6% 满载
我们的 prep = 8~9.5ms GPU 工作 / 26.5ms    ->  约 35% 的 GPU 时间被消费者占用
```

所以在 GPU-bound 场景下，**prep 的 GPU 工作量直接等于游戏的帧时间损失**：
优化方向只能是"少算/少拷"（例如颜色 pass 与 upscale/convert 合并成一个 pass、
或复用抓取侧已有的 D3D11 拷贝结果），而不是"移到别的队列"（同一块 GPU 上没地方躲）。


### 26.19.8 指标口径修正：`hit` 的参照间隔

第一版把 `1e3/(hz·k)`（=2.78ms，**输出**帧间隔）当作 target，但 `fg.present()`
是**每输入帧**调一次（≈27ms），于是 `hit` 恒等于 `n`（假数据）。
现在 `hit` 以**窗口内 p50 自参照**（`ref=p50`，间隔 > `1.5×ref` 才算顿挫），
`score=p99/p50` 仍是主判据；日志里 `tgt=` 改为 `ref=`。


## §26.20 波动输入 → 平滑输出（移植 lock_frame 1.3.3 `rt_auto_feed_ms`）

### 26.20.1 问题的本质：不是 k，而是"告诉 pacer 的预算"

k 在 MEASURE 阶段就定死了，之后全部是"抖动输入 → 平滑输出"。原版 1.3.3 的真机结论
（`lock_frame/modules/040_cadence.inc:140`）：

```c
//   target = max(m*vblank, median)   // never below the plan: 1 output per vblank
//   a 2% deadband keeps a 39-40 fps working point on the plan
//   feed grows at most 0.5 ms per batch, shrinks immediately
// So a scene that drops from 40 to 36 fps ramps 25.0 -> 27.8 ms over ~6 batches (0.15 s)
// instead of flipping mode: spacing stays <= 1 output per vblank the whole time, and the
// residual is a constant, bounded motion-speed error instead of per-batch jitter.
```

**机制**：`frameRenderTime` 是告诉 XeFG pacer「这批 n 帧摊到多长时间」的唯一数字。
- 预算 < `n*vblank` → pacer 把两帧塞进同一个刷新周期，合成器只显示一帧，
  下一个 vblank 空着 → 眼睛看到"跳"；
- 预算 ≥ `max(n*vblank, 游戏时钟的输入中位)` → 每帧间隔都 ≥ 1 vblank，
  **永不合并、永不空洞**；代价只是一点恒定的运动速度误差（感知为"游戏稍慢"）。

### 26.20.2 我们的三处错配（本轮修复）

| # | 错配 | 修复 |
|---|---|---|
| 1 | `frameRenderTime = last_D_us`（≈输入间隔），但**网格按 `k*vblank`=25.0ms 走** → 告诉 pacer "3 帧摊 26.5ms"，却在 25ms 后就送下一批 → pacer 被迫压缩 → 两帧挤一格 | 预算与网格**用同一个值** `PresentBudget::feed()` |
| 2 | 输入间隔取自**我们自己的**到达/呈现时刻（`last_D_us`）→ Present 阻塞会抬高测量值 = 自激环（原版 `--cad-batch-rt` 注释记录过） | 改取**生产者时钟** `p.qpc_us` 差的 16 样本中位（`InputIntervalRing`） |
| 3 | `Present(0, ALLOW_TEARING)` → 同一 vblank 内连提两帧，合成器只显示一帧（原版 v0.1.176 真机：`sync_qpc` 中位 16.5ms 而非 8.33） | `Present(0, 0)`（`MGPU_V2_TEARING=1` 可恢复）+ `SetMaximumFrameLatency(1)` |

### 26.20.3 实现

`include/mgpu/runtime/present_budget.h`（纯逻辑，Linux 单测）：

```cpp
const double plan   = vb_ms * n;                       // n = k
double target = std::max(med_ms, plan);                // 永不低于 n·vblank
if (target < plan * 1.02) { target = plan; }           // 2% 死区（39~40fps 钉住）
if (target <= feed_) { feed_ = target; }               // 收窄立即
else { feed_ = std::min(target, feed_ + 0.5); }        // 放宽 +0.5ms/批（≈0.15s）
```

接线（B 线程，`consumer_v2_win.cpp`）：

```cpp
// 用生产者时钟采样（不是我们的到达时刻）
if (d) { c.in_ring.push(d / 1000.0); }
const uint32_t nk = max(1u, c.k_live.load());
if (nk != c.rt_last_n) { c.budget.reset(); c.rt_last_n = nk; }   // k 变是台阶，重锚
c.budget.update(nk, vb_ms, c.in_ring.median());
gap_ms = c.budget.feed();          // 网格步进 = 预算（两者必须一致）
...
kconsts.frame_render_ms = (float)c.budget.feed();
```

诊断：主指标行新增 `rt=预算 med=输入中位`，JSONL 同步新增 `rt`/`med`。

### 26.20.4 环境变量

| 变量 | 默认 | 说明 |
|---|---|---|
| `MGPU_V2_TEARING` | 0 | 1 = 恢复 `ALLOW_TEARING`（旧行为，会允许同 vblank 连提两帧） |

### 26.20.5 期望

本场景（37.7fps / 26.5ms，k=3）：`plan=25.0` → `med=26.5 > 25.5` → `feed` 爬升到 **26.5ms**
→ 3 帧摊 26.5ms = **8.83ms/帧 > 1 vblank** → 每帧各占一个 vblank（偶尔空一格），
输出 ≈113Hz（VRR 下正常），**没有两帧挤一格、没有被合成器吃掉的帧**。

| 指标 | 之前 | 期望 |
|---|---|---|
| `p99` | 50~67ms | **≈30~35ms**（= feed + 一个 vblank） |
| `hit`（>1.5×p50） | 12~33/秒 | **0~2/秒** |
| `smt max` | 80~270ms | 明显收敛 |
| `rt` vs `med` | — | `rt ≈ max(25.0, med)`，两者相差 <1ms |


## §26.23 三个节奏控制器在打架 —— 归位（60/61 卡顿的根因）

### 26.23.1 实测证据：预算在撒谎

60/61 稳态（JSONL 中位）：

| | 60 base | 61 vrr |
|---|---|---|
| `med`（游戏时钟真实输入间隔） | **26.7ms** | **27.3ms** |
| `rt`（我们喂给 XeFG 的 frameRenderTime） | **25.0ms** | **25.0ms** |
| `present`（Present 耗时） | 4.5ms（偶发阻塞） | 14.3ms（严重阻塞） |
| `ring` / `stall` / `drop` | 0 / 0 / 0 | 1 / 3 / 2 |
| `hit` / `p99` | 0 / 39.3ms | 2 / 46.3ms |

`rt=25.0 < med=26.7` ⇒ 我们告诉 XeFG「这 3 帧只有 25ms」，而它们实际横跨 27ms
⇒ pacer 只能把 3 帧压进 25ms（8.33ms/帧 = 正好 1 vblank），多出的 2ms 无处安放
⇒ **每批都被压缩一次**，表现为持续卡顿。原版把这条写死过：

> `3 frames told to fill 5 vblanks, so the pacer puts two in one refresh period and leaves the next empty - the eye reads that as a jump.`

### 26.23.2 四个"节奏控制器"，谁该管什么

| 控制器 | 管的是 | 应该的角色 |
|---|---|---|
| credit 背压（`inflight`） | 生产者**领先量** | 只防积压/丢帧；**不管节奏**（60 实测 `stall=0`，证明它不是元凶） |
| 生产者 `PaceLimiter` | 游戏的帧率上限 | 只在"游戏比目标快"时起作用；本场景 27ms > 25ms，天然空转 |
| **XeFG pacer** | 批内 n 帧怎么摊 | 唯一应该拥有"批内节奏"的人，输入就是 `frameRenderTime` |
| **B 线程网格** | 两次 Present 的间隔 | 必须与 `frameRenderTime` **同一个值**，否则就是"预算撒谎" |

问题就出在第四行：我上一轮把预算改成 `n·vblank`（25.0）却把网格关了（到达驱动，27ms），
两者不一致 ⇒ 卡顿。61 更糟是因为 `SYNC=1` 让 Present 阻塞 14ms，B 被钉住 ⇒ `ring` 满、`stall=3`。

### 26.23.3 归位规则（本轮实现）

```cpp
// n：本批实际经过几个 vblank（+0.15 容忍"刚好差一点"），夹在 [k, min(k+1,4)]
int n = floor(d_ms / vb_ms + 0.15);
n = clamp(n, k, min(k + 1, 4));
// 预算 = max(n*vblank, 本批实际间隔)
gap_ms = max(vb_ms * n, d_ms);
frameRender_ms = gap_ms;      // 喂给 XeFG
next_due      += gap_ms;      // 网格步进用同一个数（re_time 默认开）
```

两条约束同时满足：
- `≥ n·vblank` ⇒ pacer **永远不会**把两帧塞进同一格；
- `≥ 实际间隔` ⇒ 预算**永远不撒谎**（不会压缩、不会留空）。
- 网格与预算同源 ⇒ 我们调用 `Present` 的节奏与 pacer 的假设一致。

`backlog`（环里已有排队帧）时不等 —— 防止顶住池；落后超过一格重锚 —— 不追帧、不 burst。

## §26.24 让 VRR 真正生效（B 方案）—— 三个杠杆

### 26.24.1 为什么我们的叠窗吃不到 VRR

VRR（G-Sync Compatible / FreeSync）在 Windows 上要同时满足：

| 条件 | 要求 | 我们（之前） |
|---|---|---|
| 呈现模式 | `Present(1, 0)` —— 提交与 vblank 建立同步，驱动才能拉伸刷新率 | `Present(0, ALLOW_TEARING)` → **驱动层直接禁用 VRR** |
| 合成路径 | DWM 必须走 **independent flip / MPO**（直翻），不能逐帧合成 | OSD 是独立 `WS_EX_LAYERED|TOPMOST` 窗口压在呈现窗上 → **必然合成** |
| 窗口 | 覆盖**整个输出**、上面无其它可见窗口 | 只贴游戏客户区、且是 `WS_EX_TOOLWINDOW` |

61 的实测就是证据：`SYNC=1 + 关 OSD` 仍然 `present=14.3ms`（同步 Present 在等 vblank）
—— 如果 VRR 生效，Present 不会阻塞。

### 26.24.2 本轮加的杠杆（全部用 env 开关，A/B 可测）

| 变量 | 作用 |
|---|---|
| `MGPU_V2_SYNC=1` | `Present(1, 0)`：VRR 必需的提交方式（与 tearing 互斥，会自动关 tearing） |
| `MGPU_V2_WIN_FULL=1` | 窗口铺满**整块显示器**（`MonitorFromWindow` + `GetMonitorInfo`），并**去掉 `WS_EX_TOOLWINDOW`** —— 这是让 DWM 认为是 fullscreen 窗口的关键 |
| `MGPU_NO_OSD=1` | 关掉 layered OSD（它压在上面会毁掉直翻/MPO） |
| `MGPU_V2_EXCL_FS=1` | 在 XeFG 的代理交换链上调 **`SetFullscreenState(TRUE, output)`**：独占全屏，DWM 完全退出合成，VRR 最可靠 |

### 26.24.3 判据（唯一可信的指标是 `present`）

```
present < 3ms  → VRR / 独占全屏已接管（可以定稿走这条路，输出不必凑 120Hz 整数）
present ≈ 8ms+ → 仍是固定刷新在等 vblank（VRR 不可用）
```

### 26.24.4 场景

| 脚本 | 用途 |
|---|---|
| `61_v2_vrr` | `SYNC=1 + WIN_FULL=1 + NO_OSD` —— 直翻路线 |
| `65_v2_sync_osd` | 同 61 但**保留 OSD** —— 隔离 layered OSD 的影响 |
| `68_v2_excl_fs` | `EXCL_FS=1 + SYNC=1 + WIN_FULL=1 + NO_OSD` —— 独占全屏（最后一张牌，看 `SetFullscreenState hr`） |
| `67_v2_k4_30fps` | 兜底：不依赖 VRR，用 30×4 把输入钉到 4 个 vblank（严格 120Hz） |


### 26.23.4 剩下的物理上限（必须知道）

即使预算完全正确，**固定 120Hz 面板 + 111Hz 输出 ⇒ 每秒约 9 个 vblank 会重复一帧**。
这不是 bug，是整数关系决定的：

```
输入 27ms × 3 帧 = 111Hz，而扫描 120Hz → 9 帧/秒无处安放
唯一解：VRR（面板跟着 111Hz），或输入恰好 40fps（120/3）
```

61 用 `SYNC=1 + 关 OSD` 仍然 `present=14.3ms` ⇒ **VRR 没有生效**（生效的话 Present 不会阻塞）。
所以"彻底平滑"的下一步不是调参，而是让 VRR 真正接管（窗口/呈现模式），或者把输入钉到 40fps。


## §26.21 分数批：把 vblank 量化造成的"抽帧"消掉（`--interp-cadence` 移植）

### 26.21.1 上一轮为什么"严重掉帧"

§26.20 把预算改成 `max(k·vblank, med)` 之后，我们的 **present 间隔**已经干净了
（`hit` 从 12~33/秒 掉到 0~2/秒，`p99≈36ms`），但**画面**反而觉得在掉帧。原因是：

```
rt = 27.1ms、k = 3  ->  每帧 9.03ms  >  1 个 vblank (8.33ms)
                     ->  3 帧要占 3.25 个 vblank，而 120Hz 一格只能出一帧
                     ->  每秒约 (9.03/8.33-1)*111 ≈ 9 帧被扫描输出"扣住"
```

按实测 rt 分桶验证（47/49 最后一轮）：

| rt 区间 | `hit`/秒 | 说明 |
|---|---|---|
| 25.0~25.6（= 3·vblank） | **0.0** | 3 帧正好 3 个 vblank → 完美 |
| 26.5~27.5 | 0.6~2.3 | 3 帧摊 3.25 个 vblank → 每 8 帧扣 1 帧 |

脚本按 `(rt/3)/8.333 − 1` 估算：**8.6~9.4 帧/秒被扣住** —— 与"严重掉帧"的现象吻合。
`SmoothStats` 测的是**我们自己的 Present 间隔**，看不见扫描输出这一层，所以指标好看。

> 这也是为什么"有 VRR 就不用管 120Hz"这个前提在这里不成立：我们的叠窗是
> `WS_EX_TOPMOST|TRANSPARENT` 的非全屏窗口，**VRR 不会对它生效**，实际仍是固定 120Hz 扫描。

### 26.21.2 修法：每批张数按相位摆动（n ∈ {k, k+1}）

```cpp
// want = 这段输入间隔值几个 vblank（26.5/8.333 = 3.18）
cad_phase += med / vb_ms;
int n = lround(cad_phase);                       // 3,3,4,3,3,3,4...
const uint32_t cap = min(k + 1, 4);              // XeFG MFG 上限 4x
n = clamp(n, k, cap);
cad_phase -= n;
cad_phase = clamp(cad_phase, -0.5, +0.5);        // 有界：下一批最多走一档
gap_ms = vb_ms * n;                              // 这批恰好占 n 个 vblank
kconsts.frame_render_ms = gap_ms;                // 预算 = n·vblank（=--cad-batch-rt 语义）
fg.set_interp(n - 1);                            // 每批张数真的变
```

关键点：
1. **相位有界（±0.5）** → 张数只能一档一档走，不会跳变；
2. **预算 = `n·vblank`**（不是中位、也不是 `k·vblank`） → 与"这批到底占几格"严格一致；
3. 只在 `RUN` 且 `k ≥ 2` 时启用（MEASURE/1X 仍是 interp=0）；
4. `k` 变化时相位与预算都重锚（k 是台阶，斜坡只用于输入速率变化）。

### 26.21.3 环境变量与诊断

| 变量 | 默认 | 说明 |
|---|---|---|
| `MGPU_V2_CADENCE` | 1 | 0 = 退回固定 k（§26.20 的 budget 路径） |
| `MGPU_V2_TEARING` | 0 | 1 = 恢复 `ALLOW_TEARING` |
| `MGPU_V2_LATENCY` | 1 | 0 = 不设 `SetMaximumFrameLatency` |

指标行新增 `n=`（本批张数）。**判据**：`n` 应该在 `3` 与 `4` 之间摆动
（37.7fps 场景平均 3.18），`hit`≈0，`ps × avg(n) ≈ 120`。

### 26.21.4 与 §26.20 的关系

两者是**互补**的，不是替代：
- §26.20（`PresentBudget`）解决"预算不能小于 n·vblank"（否则 pacer 把两帧塞一格）；
- §26.21（分数批）解决"预算大于 n·vblank 时多出来的那部分格子"（否则每秒扣 9 帧）。
- 关闭 cadence 时只有 §26.20 生效 —— 那正是"指标好看但画面掉帧"的状态。


### 26.20.6 其它修正（游标 / 消息泵 / prepto 改名）

* `ackto=` 实为 **prep fence 等待超时**计数（不是 credit ack 超时），改名 `prepto=`。
* 主循环 `Sleep(1000)` → **10ms 泵消息**（见 §26.18）：窗口被判“无响应”会让系统套上
  “转圈/loading”游标，也可能被 DWM 降级。置顶维持仍保持 **1 次/秒**（`tick 10ms × 100`）。
* `wc.hCursor` + `WM_SETCURSOR` + `WM_NCHITTEST=HTTRANSPARENT`，与 `lock_frame`
  （`070_osd.inc:39`、`mgpu_ui.cpp:7301`）一致。
* `MGPU_V2_EARLY_FG=1`：MEASURE 收到第 2 个样本就 enable XeFG（把 enable 切换藏在进 RUN 前）；
  代价是第 3 个 `w` 样本偏高，**默认关闭**。

