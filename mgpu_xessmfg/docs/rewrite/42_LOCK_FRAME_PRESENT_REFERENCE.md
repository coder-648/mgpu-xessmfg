# 42 · 以 lock_frame 为基线：present 路径逐项对照（4K 40×3 = 25ms 已达标）

> 2026-12-11。本文回答一个问题：**同样 4K + MV/Depth + 生产端 UI 差分传输，
> lock_frame 在 40×3（25ms/批）稳定，我们在 30×4（33.3ms/批）却 38.7–39.4ms？**
>
> 结论：**不是我们优化得不够，而是我们把"库内 k 帧泵"拆到了应用层。**
> lock_frame 每批只有 **1 次 `Present`**；我们的 `own presenter` 每批 **k 次 copy + k 次 `Present`**，
> 于是每批多付 `(k−1)×Present 固定开销 + k×4K copy`。
> 与 41 的算术完全一致：`4×1.15 + 4×0.3 ≈ 5.8ms = δ`。

---

## 1. lock_frame 的实测配方（可直接复现）

```bat
lock_frame.exe --game Cyberpunk2077.exe --mode 3x --interp 2 ^
  --streams=mv,depth --overlay-layered --wgc-minint 0 ^
  --pool 4 --latency 1 --unlock-mfg --mfg-model=keep2x --fg-rt-mode auto
```

| 参数 | 值 | 代码位置 | 作用 |
|---|---|---|---|
| `--latency 1` | `SetMaximumFrameLatency(1)` | `modules/040_cadence.inc:1340-1347` | 链上只排 **1** 帧（默认 3 → Present 阻塞 31–47ms，循环被压到 ~24fps） |
| `--buffers`（未传） | **2** | `modules/020_state_overlay.inc:305` | 2 张后缓冲 + maxlat 1 ⇒ Present 必须等上一帧被消费 |
| Present 调用 | **`Present(0, flags)`** | `modules/140_frame.inc:1890` | sync 0；注释写明"`Present(1,0)` 在这里阻塞 ~31ms，把整个循环压到 31fps" |
| 每批 Present 次数 | **1** | 同上（`run_frame_ex` 一次） | k−1 张插值帧由 **XeFG 内部泵**出去，`framesPresented` 读出来是 3/4 |
| 帧首等待 | `gpu_throttle()` | `modules/070_osd.inc:317-333` | 等**上一帧**的提交 fence（深度 1），把"等待"变成吸收器 |
| CPU 网格 | **没有** | — | 无 pacer、无自旋、无 `GetFrameStatistics` 定相 |

他们自己把这件事写成了判据（`modules/140_frame.inc:1956-1961`）：
> "With N+1 frames per real frame on a vblank-paced display the batch cannot honestly cost
> much less than the input interval; when it does, Present is returning without waiting."

即：**一批必须"花掉"一个输入间隔** —— 用阻塞换相位，而不是用自旋凑相位。

---

## 2. 消费端逐项对照

| 项 | **lock_frame**（40×3 达标） | **我们 v4h / own**（30×4，38.7–39.4ms） | 差在哪 |
|---|---|---|---|
| 每批 Present 次数 | **1** | **k = 4** | δ 的主项 |
| Present 参数 | `Present(0,0)` | `Present(1,0)`（`own_presenter_win.cpp:810`） | 等待归属 |
| 链深 | 2 | 8（脚本 12） | 深链 ⇒ Present 不等 ⇒ 只能靠软件凑相位 |
| maxlat | 1 | 6（`MGPU_OWN_MAXLAT`） | 同上 |
| 每帧固定开销 | 1 次 Present + 1 次 tag（~1.2–1.5ms） | k 次 Present + k 次 4K copy（~5.8ms） | **5.8 vs 1.4** |
| 节拍来源 | 帧首 `gpu_throttle()` + Present 阻塞 | 每帧自旋到 `nextVb − 0.6ms` | 等待在**帧首** vs **帧尾** |
| k 帧上屏 | 库内部泵 | 我们逐帧 copy→当前后缓冲→Present | 结构差异 |
| MV/Depth 搬运 | COPY 队列 + **prefetch 下一帧**（在本帧 Present 阻塞期间跑） | 解码后 up2 在 `q_prep`；sink→realTex 在 `h.queue` + CPU 等一次 | 我们少一层 prefetch（41 的 M4 可补） |
| 采集 | WGC 独立线程（回调） | WGC 独立线程（回调）| 相同 |
| 主循环线程 | **单线程**（无 PF worker） | 双线程（capture+prepare 在 worker） | 我们多一个 `take()` 串行点 |
| 过载判据 | `gpu + present > interval` ⇒ `slow_frames` | 无（只有事后 p95） | 建议照搬 |

**一句话**：lock_frame 的"每帧固定开销"只有 1 次 Present；
我们的 own presenter 是 k 次 Present + k 次 copy，**开销随 k 线性增长**，而预算不变。

---

## 3. 生产端逐项对照

| 项 | **lock_frame** | **我们 v4h** | 结论 |
|---|---|---|---|
| 游戏 present 线程上做什么 | `q->Signal(frame_fence)` + 提交给 copy 队列后立刻返回 | 同样（`xm_producer_win.cpp:2111-2113`） | ✅ 同构 |
| 拷贝在哪 | 第二条 DIRECT/COPY 队列等 `frame_fence` 后跑 | `g_copyq`(DIRECT) + `g_dma_q`(COPY) | ✅ 我们更细 |
| 一帧在飞 | 是（`g_copy_done` 50ms 上限） | 是（同样 50ms） | ✅ 同构（两者都有 50ms 尾部风险） |
| UI | 生产端合成/差分（`downsample_ui` + `synth_ui_full` + `fr_encode_ui_*_(sparse)`），码流槽 | H 车道（down+PQ+encode）在 present 之后 | ✅ 同思路（我们是"消费者合成 H'"） |
| 实测批间隔 | 25ms（40fps）稳定 | `acc_p50 = 33311–33340µs` | ✅ 我们生产端**已达标**，且余量比 lock_frame 大 8ms |
| 向消费者交付 | 元数据先写、`fwd` fence 最后 signal | 同样（`:2367-2394`） | ✅ |

⇒ **生产端已经和 lock_frame 等价**（甚至更宽裕）。差距 100% 在消费端的 present 结构上。

---

## 4. 预算账：为什么 25ms 能过、33.3ms 过不了

```
lock_frame 40x3：批预算 25.0ms
  每批 1 次 Present（含库内 3 帧泵）      ≈ 1.2ms   （4.8%）
  生产端 63MB PCIe 拷贝 → 已 prefetch 到上一帧的 Present 阻塞里（0 关键路径）
  convert draw / tag                      ≈ 0.3ms
  ───────────────────────────────────────
  余量 ≈ 23ms  ⇒ 抖动随便吃，仍然 25ms 收口

我们 own 30x4：批预算 33.33ms
  4 次 Present × 1.15ms                   = 4.6ms   （13.8%）
  4 次 4K copy × 0.3ms                    = 1.2ms   （3.6%）
  ───────────────────────────────────────
  额外 = 5.8ms ⇒ 33.33 + 5.8 = 39.1ms  ← 实测 38.7–39.4
```

**只要每批仍要 k 次 Present，30×4 就不可能回到 33.33ms** —— 除非让这 k 次 Present
互相重叠到"等待"里（= 深度 1 + sync 0），或干脆只 Present 一次（= 回库内泵）。

---

## 5. 可直接照搬的六条（L1–L6）与我们的落点

| # | lock_frame 做法 | 出处 | 我们的落点 | 回退 |
|---|---|---|---|---|
| **L1** | `SetMaximumFrameLatency(1)` + `buffers=2` + `Present(0,0)` ⇒ **面板深度 1 自节流** | 040:1340-1347 / 020:305 / 140:1890 | 库路径：`MGPU_HOST_LATENCY=1` + `MGPU_HOST_BUFFERS=2` + `MGPU_VRR_PRESENT=3`；own 路径：`MGPU_OWN_MAXLAT=1` + **新增 `MGPU_OWN_PRESENT_SYNC=0`** | 各自 env |
| **L2** | 帧首 `gpu_throttle()`（等上一帧 fence，深度 1）；**等待 = 吸收器** | 070:317-333 | own presenter 已有 8 深环（`slotFv[r]`）；lock_frame 形态下改成**深度 1**（`MGPU_OWN_RING=1`），并把"每帧自旋"整段关掉（已随 `PRESENT_SYNC=0` 关闭） | `MGPU_OWN_RING=8` |
| **L3** | 每批**只 Present 一次**，k 帧由库内泵 | 140:1890 | `MGPU_PRESENT_OWNER=0`（库路径）作为对照臂 | `=ours` |
| **L4** | MV/Depth 拷贝走 **COPY 队列**，与 convert draw 重叠；direct 队列 `Wait(copy fence)` 后 Present | 130:220-240 / 374-381 | 我们解码/up2 已在 `q_prep`(COMPUTE)；可把 `sink→realTex`/`hudless` 的 copy 挪到一条 COPY 队列（41 的 M6） | `MGPU_OWN_COPY_Q=0` |
| **L5** | **prefetch 下一帧**的 MV/Depth（在本帧 Present 阻塞期间跑），8 深 COPY 环 | 130:403-431 / 250-268 | `host_pipeline` 的 `prefetch_on`（已有，当前只在纹理槽路径）；码流路径要按"下一槽 decode+up2"提交到 `q_prep` | `MGPU_PREFETCH=0` |
| **L6** | 生产端：`Signal(game queue)` → copy 队列 `Wait` → `Execute` → `Signal(copy_done)`+`Signal(fwd)`；**游戏 present 永不被拷贝延误** | producer.cpp:229-231 / 4960-4980 | 我们已同构（`xm_producer_win.cpp:2111-2113`、`:2389-2394`） | — |

> L1/L2/L3 是"让 Present 自己产生那个阻塞"；L4/L5 是"把 GPU 搬运藏进那个阻塞里"。
> **只做 L1–L3 就能把每批 5.8ms 的额外开销压到 ~1.4ms。**

---

## 6. 零代码 A/B 矩阵（下一轮真机先跑这四组，各 60s）

| 轮 | 游戏侧 | 消费侧 | 期望 |
|---|---|---|---|
| **R1**（lock_frame 形态，库路径） | 03n（credit=0/headroom=0） | `MGPU_PRESENT_OWNER=0` `MGPU_HOST_BUFFERS=2` `MGPU_HOST_LATENCY=1` `MGPU_VRR_PRESENT=3` `MGPU_PACER=0` `MGPU_FRAME_METER=0` `MGPU_FLIP_QUEUE=0` `MGPU_HOST_FG_K=4` | `period ≈ 33.3`、`out ≈ 30`、`rpp ≈ 1.0`、`present p50 ≈ 8.3`（单次 Present 含阻塞）|
| **R2**（lock_frame 形态，own） | 同上 | `MGPU_PRESENT_OWNER=ours` `MGPU_PRESENT_OWNER_K=4` `MGPU_OWN_MAXLAT=1` **`MGPU_OWN_PRESENT_SYNC=0`** | 同上；差别只在"k 帧由谁上屏" |
| **R3**（当前 v4h，对照） | 同上 | `PRESENT_OWNER=ours` `OWN_MAXLAT=6`（默认） | 复现 38.7–39.4 |
| **R4**（链深扫描） | — | R1 基础上 `BUFFERS=3 / 4 / 8` | 找出"多深就不再自节流"的拐点 |

`MGPU_OWN_PRESENT_SYNC` 是本轮新增的一行开关（`own_presenter_win.cpp`，默认 1 = 现行为）：
`0` ⇒ `Present(0,0)`，**并且整段跳过每帧软件定相**（lock_frame 没有那个自旋）。

---

## 7. 判据（任一形态达标都算收口）

| 指标 | 目标 | 说明 |
|---|---|---|
| `[host] loop: period` | 33.3 ± 0.3ms（25ms 场景 25.0 ± 0.3） | 唯一权威 |
| `out_decl` / `out_meas` | ≥ 29.5（30×4） | `out_meas` 掉 = 内容侧饿 |
| `rpp` p50 / p95 | 1.00 / ≤ 1.05 | >1.05 说明仍在丢 vblank |
| `flip` min | ≥ 119 | 面板本身 |
| `present p50` | **~8.3ms 是正常的**（深度 1 形态） | 不要用 33ms 当判据 |
| `[own] pacer: skips` | lock_frame 形态下**不再增长**（整段被跳过） | 若还在涨说明 sync 没生效 |

---

## 8. 与 41 的 M 清单的关系

| 41 项 | 在 lock_frame 视角下的结论 |
|---|---|
| **M1**（`OWN_MAXLAT=1`） | ✅ 就是 L1 的一半，**必须做** |
| M2（单调网格 + 批首观测） | ⚠️ 只在"保留自旋"那条路上才需要；L1+L2 落地后整段删掉 |
| M3（lead 自适应） | ⚠️ 同上，随自旋一起作废 |
| **M4**（convert/H 直写 parity） | ✅ 仍值得做（= L4/L5 的消费端版本，删掉每批 2×33MB copy） |
| M5（`Execute` 换队列） | ⏸ 稳态不需要，留作 k/分辨率上探 |
| M6（每帧 copy 走 COPY 队列） | ✅ 就是 L4 |
| M7（遥测出 presenter） | ✅ 保留（lock_frame 的 log 也全在 `logf_`，但不进关键路径） |

---

## 9. 风险与未验证点（诚实清单）

1. **`buffers=2` 是否被 XeFG 接受**：`host_ctx.h:394` 记过 "small_chain 直接拒"。
   若 R1 起不来，退 `BUFFERS=3/4`（R4 就是干这个的）。
2. **`Present(0,0)` 与 HDR / `FLIP_DISCARD`**：lock_frame 在 CP2077 HDR 下就是这么跑，
   风险低；但必须保持 `MGPU_HOST_TEARING_FLAG=0`（链不带 `ALLOW_TEARING`）。
3. **own 路径 k 帧上屏仍要 k 次 copy**：R2 若能到 33.3ms，说明"深度 1 让 k 次 Present 互相吸收"
   成立；若仍偏大，只剩 L3（回库路径）一条路。
4. **遥测口径必须改**：深度 1 形态下 `present p50 ≈ 8.3ms`、`[host] loop: present=` 变成"含阻塞"，
   必须用 `period` 与 `out` 判定，否则会误判成"变慢了"。
5. **R1 与 R3 的 `present` 不可直接比**：一个是"1 次含阻塞"，一个是"4 次不含阻塞"。

---

## 10. 落地状态（2026-12-11，本轮已写进代码）

### 10.1 L4：scratch 拷贝搬到 COPY 队列 + 删掉 worker 的 CPU 等待

| 项 | 内容 |
|---|---|
| 新对象 | `HostCtx::q_copy`（COPY 队列）+ `copy_fence` + 4 深 alloc/list 环（`host_init_win.cpp`） |
| 记录点 | `stage_record_own` 的 A 段：`q_copy` 上 `Wait(上一批 B 的 fence)` → `Wait(prep_fence)` → 2×`CopyTextureRegion` → `Signal(copy_fence)` |
| 排序点 | B 段（`h.queue`）开头 `Wait(copy_fence)`（GPU 侧，**不再有 CPU 等待**） |
| sink 保护 | `stage_prepare` 开头 `q_prep->Wait(copy_fence)`（上一批的拷贝没落地就不覆盖 sink） |
| 状态 | 两张 scratch 全程 **COMMON**，不记录 barrier（`own_presenter_set_common_scratch`），靠 fence 与队列隔离——与 lock_frame 对跨队列共享纹理同一套纪律 |
| 新入口 | `own_presenter_copy_real_cq` / `own_presenter_copy_hudless_cq`（只记 `CopyTextureRegion`） |
| 回退 | `MGPU_OWN_COPY_Q=0` → 旧的 direct 队列 + barrier + CPU 等待 |
| 日志 | `[host] COPY queue ready (scratch copies on the DMA engine)`、`[host] own presenter live: … copy_q=1` |

**收益**：worker 每批不再阻塞（41 §2 的 W6 同步点消失）；3D 队列不再为 2×33MB 让路。

### 10.2 L5：码流路径的"下一槽"预取（decode+up2 在 present 窗口里跑）

| 项 | 内容 |
|---|---|
| 本地 MV/Depth | `XmConsumer` 改成**双缓冲**（`mv_local_[2]/depth_local_[2]`），`copy_to_local(slot, cl, parity)` 按奇偶写 |
| 预取记录点 | `stage_prepare` 末尾（本批 prep 提交之后）：`copy_to_local(nslot, cl, npar)` + `up2[npar].record(...)` → `q_prep` 提交 |
| 目标格 | `npar = h.pf_up & 1`（= **下一批**的 `up_idx`），与本批 Execute 读的那一格不同 |
| 命中 | 下一批 `hit_up2` ⇒ 整段 decode/up2 跳过（`mv_ok = true`） |
| 保护 | 只在生产者**已发布**（fence 已完成）时预取；槽猜错则作废（清 `pf_valid/pf_up2`）并回退到帧内解码 |
| 回退 | `MGPU_HOST_PREFETCH=0` |
| 日志 | `[host] L5 prefetch: codec path, slot N -> up2[p] (decoded during the present window)` |

**收益**：下一批的 `dec+up2`（4K 下 5–14ms，handoff 的实测区间）不再占用 prep 关键路径；
`[own] take:` 与 `[host] loop: prep=` 应明显下降。

### 10.3 真机验证顺序（先 env，再判断）

1. `MGPU_OWN_MAXLAT=1`（+ 可选 `MGPU_OWN_PRESENT_SYNC=0`）—— 42 §6 的 R1/R2；
2. 看 `[host] COPY queue ready` 与 `[host] L5 prefetch:` 是否各出现一次；
3. 判据：`[gpu] prep` 的 `dec+up2` **下降**（预取把它挪进 present 窗口）、
   `[host] loop: prep=` 下降、`[own] take:` ≈ 0、`period` 不因 L4/L5 变差；
4. 若出现重影/回放：先 `MGPU_OWN_COPY_Q=0`（L4 回退）再 `MGPU_HOST_PREFETCH=0`（L5 回退），
   两次 A/B 就能定位到是"状态协议"还是"预取猜错槽"。

> ⚠️ 本轮改动**未在 Windows 上编译验证**（工作环境是 Linux）。已做：括号/花括号净计数 0、
> 所有新增符号与调用点逐一核对。首次 `01_build.bat` 若有编译错误，优先看这 5 个文件的
> 新增段：`own_presenter_win.{h,cpp}`、`host_ctx.h`、`host_present_win.cpp`、
> `host_pipeline_win.cpp`、`host_init_win.cpp`、`xm_consumer.{h,cpp}`。

---

## 11. 真机结果（2026-12-11，L4+L5 落地后，4K CP2077）

| 轮 | credit | own 形态 | `in` p50 | `loop period` | `present` p50 | `out_meas` | `rpp` p50 |
|---|---|---|---|---|---|---|---|
| R3 | 0（自由跑） | maxlat=6 + `Present(1)` | 35.4 | **33.34 ms** | 33.27 | 29.6 | 1.04 |
| **R4** | **1（钉住）** | maxlat=6 + `Present(1)` | 33.9（min 27.8） | **33.33 ms** | **33.21**（min 32.98） | 29.9 | 1.03 |
| R2b | 1 | **maxlat=1 + `Present(0)`** | 32.8 | **35.3–37.8** ❌ | 28.5（双峰） | 18.5 ❌ | 1.09 |

**结论 1（δ 已消）**：handoff 的 38.7–39.4 ms 在同一 pinned 形态下变成 **33.21/33.33 ms**（−5.5ms）。
L4/L5 的生效证据：`[gpu] prep … dec+up2=0.00`（预取命中）、`[own] take: avg=0.00ms`
（worker 无同步点）、`[own] pacer: ringWait avg=0.35ms`。

**结论 2（负结果）**：lock_frame 的"深度 1"（`maxlat=1` + `Present(0)`）**不可移植**到
"每批 k 次 Present"：4 次 Present 全部变硬阻塞 ⇒ 提交环顶住（`ringWait 5.78ms`）、
worker 交不出槽（`take 7.7ms`）、`out_meas 18.5`。own 模式必须 maxlat=6 + `Present(1)` + 相位网格。

**结论 3（卡顿归因）**：剩余卡顿不是呈现路径，而是**供给抖动**：`in` 在 27.8–38.7 之间摆，
`out_decl = in×4` 跟着 111–155 摆；`in=27.8` 时 out=111<120 ⇒ 面板只能重复帧。
坏秒 `period=35.99ms / rpp max 1.26 / flip min 98.2`。下一步：固定 `MGPU_INFLIGHT`、
colour 预取（双 sink 已具备）、k 锁 4 + cap 钉 30.0。

## 12. `MGPU_OWN_CHAIN` 的契约错误（consumer 不得影响游戏）

`dxgi_hook_win.cpp:270-316`：`OWN_CHAIN=1` 让游戏的 `CreateSwapChainForHwnd` 返回
**XeFG 的 proxy 链**（`set_interp(1)` + `set_enabled(false)`），游戏的 Present 因此依赖库的
呈现器；库的 flip 只在 consumer 的 present 序列里推进 ⇒ **consumer 一停，游戏画面停**
（实测：冻结 ~4s 后自恢复；在恢复期重新 attach 会撞崩游戏）。

⇒ 游戏侧必须是 `MGPU_OWN_CHAIN=0`（游戏持有真链、原生 Present，consumer 只做覆盖窗），
并配 `MGPU_UNCAPPED_PRESENT=0`（真链没有 `ALLOW_TEARING` flag，传 flag 会 INVALID_CALL）。
这是**零代码**修正，`90_launch_game_L4L5.bat` 已改。

> 影响面：Track B 从不需要游戏侧接管链（插值在 consumer 自己的 XeFG 上下文里做），
> OWN_CHAIN=1 只是历史遗留（沿用 26/29 的 "plan A"）。

### 11.1 `in` 回不到 30 的真因（2026-12-11，已修）

真机证据（同一秒）：

```
xm:  acc_p50=31850 us  tick=33333 us  engage=0  limcalls=32  engoff=32  gateoff=0
cap: work_p50=25744 us  wait_p50=4269 us
credit: live=1 inflight=4 link=89187us consumed=11723 head=11727 wait_avg=18328us lead=4
```

- `gateoff=0` ⇒ 会话相位**是** engage；`limcalls=32 / engoff=32` ⇒ 限帧分支每帧都被调用，
  但 `ProducerLimiter::engage` 每帧都是 false。
- `ProducerLimiter::on_frame` 的 engage 需要 `ack_fresh`，而 ack 来自
  `DfSync::presented_seq`；consumer 写它的那行用的是 `sl.fg_pid`，而
  **`sl.fg_pid` 只在库路径 `stage_record_submit()` 里赋值** —— `PRESENT_OWNER=ours`
  走 `stage_record_own()`，所以它恒为 0 ⇒ 生产者永远看不到 ack ⇒ 限帧器旁路
  ⇒ 游戏自由跑到 44fps。
- 只剩 credit 在管：它的窗口由 `link` 推出，而 `link` 是**端到端延迟**（含 4 帧 lead，
  89–114ms），于是 `inflight=4~5`、`wait_avg=18ms`、`wait_last=50.7ms`（撞 50ms 超时）
  ⇒ `acc_p50≈31.8ms` / `in≈33.9` / 抖动大。**这就是"卡顿"的直接来源，不是呈现层。**

修法（1 行，`host_present_win.cpp`）：`presented_seq = sl.mv_seq`（own 模式），
与 credit 的 `df_presented_seq` 同源、单调。修好后应看到 `engage=1`、
`acc_p50=33333us`、`in=30.0`、`out_decl=120`；credit 退回安全网（lead≤2，稳态不触发）。

> 遗留：`credit.note_link_us()` 收到的其实是端到端延迟而不是链路 RTT，用它推 `inflight`
> 天然偏大（4~5）。限帧器恢复后这一项应变成"很少触发"；若仍触发，下一步把
> `MGPU_INFLIGHT` 固定为 2~3。

### 11.2 `take` 空隙与深度 2（2026-12-11 真机，含两个已定位的实现缺陷）

供给被钉成 30.000 后，presenter 一批只要 22–28ms，剩下全在 `[own] take` 里等 worker
（实测 11ms，后来 17ms）——**深度 1 的"刚好赶上"没有余量**。为此把交接做成可配深度
（`MGPU_PF_DEPTH`，`prep_slot.h` 改成可配深度的环 + `wait_room()`），深度 2 = 提前一批。

**深度 2 的收益（实测）**：`take` 11→2ms、`acq` 27→30、`rpp` 1.07→1.01、`out_meas` 29.9。

**但深度 2 暴露了两个必须同时修的东西**（都已定位，其中一个已修）：

1. 【已修】**hudless 无条件合成** —— `own_presenter_execute` 之前无条件 `uiComposition=1`
   并传 `hudTex[rs]`；H 车道没产出时（`hud=0.00`）那格是未初始化/过期纹理 ⇒ 库把它当
   HUDless 合成 ⇒ 真机症状"**两张大小不同的画面叠加**"。修法：只有本批真重建出 H
   （`hudCur != nullptr`）才提供 hudless 并开合成；Track B 的 HUD 本来就在 WGC 颜色里。
   顺带 `copy_hudless` 在 `hudSrc==nullptr` 时不再白拷 33MB（depth 1 下 `take` 17→更小、rpp 1.07→1.01 也有它一份）。
2. 【未修】**颜色与 MV 的一拍错配** —— 深度 2 让 `prep(N+1)` 在 `present(N)` 期间跑，
   而 WGC 的**颜色比 MV/depth 晚到约 1 拍**（WGC 自身 10–70ms）⇒ 用"上一帧颜色 + 这一帧 MV"
   插值 ⇒ 真机症状"**缓慢平移时重影**"（撕裂已随 hudless 修复消失）。
   两条出路：
   - 把 **MV 也滞后一拍**配颜色（`--depth-lag`），需要 **3–4 份 up2/local**（`docs/rewrite/35 §3.1` 的"深度 2 需要 3 份"就在这里）；
   - 或用 **marker 显式配对**（`MGPU_MARKER=1` → `FrameArrival.frame_id` vs `frames[slot].frame_id`，不一致就丢批）。
3. 另一个已避开的坑：**L5 预取在深度 2 下会写 `up2[(N+2)&1] == up2[N&1]`**，
   而那是 `Execute(N)` 正在读的 MV（`q_prep` 与 `h.queue` 无排序）⇒ 也会造成重影。
   现在深度 2 的脚本都带 `MGPU_HOST_PREFETCH=0`（`96x_r6_d2_nopf.bat`）。

**当前定档**：`96x_r5_depth1.bat`（深度 1，画面正确）。实测 `rpp` p50 **1.01**（mean 1.04、
32/47 秒 ≤1.02）、`flip` 120.0、`in` 30.0、`take` 17ms。深度 2 的平滑度更好但要先解决上述 2。

### 11.3 2026-12-11 深夜：两条呈现路线的实测对照（关键结论）

| 呈现方式 | `present` p50 | 批/秒 | `rpp` | 插帧 | 画面 |
|---|---|---|---|---|---|
| **own**（我们 k 次 copy→Present） | **31.8 ms** | **30** | **1.00** | ✔（我们自己的 Execute） | **重影+闪烁+撕裂+掉帧** |
| **library**（每批 1 次 Present，库泵 k 帧） | 33–42 ms | 24–27 | 1.13–1.28 | ✔（`fg=1/4`） | 关 FG 时干净（当时 tag 有 bug） |

⇒ **own 的"时间"对、"内容"错；library 的"内容"对、"时间"错。**

本轮已修并确认的东西（不因路线选择而回退）：

1. **`presented_seq` 恒 0**（own 路径）⇒ 生产者限帧器从不 engage ⇒ 游戏自由跑。
   已用单调计数修好：`xm: acc_p50=33329~33347µs, engage=1, engoff=0`。
2. **颜色 ↔ MV 配对**：照 lock_frame 的规则（`110_pair_dump.inc:24`）——取"最新且时间戳
   不晚于颜色（-2ms 容差、≤250ms）"的 publication。实测 `[pair] hits=29~30 misses=0`。
3. **节拍必须是"等新 publication"**：WGC 按面板速率**重复交付同一帧颜色**，按"有新颜色"
   当节拍会把同一 publication 消费 k 次 ⇒ 每批 Present k 次 ⇒ 往 120Hz 灌 ~460 帧/s
   ⇒ 抖动+重影+闪烁+掉帧（真机 dup=2.5×10⁷ 复现）。
4. **`ring starve → 1X` 永久卡死**：配对成功路径原来不清 `mv_starve1x`，启动饿一下就
   永远 1X（屏上"没有补帧、帧率=原生"，库 present 返回 -4）。
5. **库路径 tag 用错资源**：`SCALE=100` 时不上采样、解码直写 `mv_local_`，但
   `stage_record_submit` 仍 tag 从未写过的 `up2` ⇒ 库 `-4` ⇒ **完全不插帧**。
   已按 own 路径的 "C-1 直通" 判据改成 tag local。修好后 `fg=1/4`（真插 4 帧）。
6. **假 HUDless 合成**：`uiComposition` 之前无条件=1，H 车道没产出时交的是未初始化纹理
   ⇒ "两张大小不同的画面叠加"。现在只有本批真重建出 H 才开合成。

未解决：库的 `Present` 内部阻塞 33–42ms（39 §14 的黑盒）；`MGPU_XEFG_PACING_SCHED=0`
已试，无改善。own 路径的内容问题（重影/闪烁/撕裂）指向 `Execute` 的
`previous/current` 与后缓冲轮转语义，尚未定位。
