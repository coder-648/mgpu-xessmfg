# 回压链路 / 三态 / cap_max_hz 审计（2026-12-13）

三个问题逐条给结论，全部有代码位置。

## 1. `kDfCreditPresented` 与回压链路（含 FSR 棘轮）

### 1.1 现在实际有几条"回压通道"

| # | 通道 | 位置 | 节拍来源 |
|---|---|---|---|
| ① | **面板网格**（主节拍） | 消费者 `Present(sync=1)`；`39_CONSUMER_V4_V0 §13`："产出 100% 来自面板" | 面板/vblank |
| ② | **credit 门**（生产者发布前） | `include/mgpu/runtime/credit_gate.h`；生产者 `xm_producer_win.cpp:505-615` | `df_presented_seq`（消费端 ack） |
| ③ | **限帧器 tick** | `producer_limiter.h`：`fg_tick = k/refresh`、`cap_tick = k/cap`，`in_tick = max(两者)` | `df_lim_k` / `cap_max_hz` |
| ④ | **棘轮 / k 搜索** | `cap_aimd.h`、`k_band_vsync.h`、`fsr_gear`、`plan_k_step` | 窗口级测量 |

- ② 的判据：`lag = (next_seq−base) − (consumed−base) ≥ limit` 才等，
  `limit = clamp(1+ceil(link/(k·vblank)), 2, 6)`；等 `kDfAckEvent` **≤50 ms**，超时丢帧并计 `credit_stall`；
  两道看门狗：消费端静默 >200 ms 或连续 3 次超时 → 立刻 free-run（`credit_gate.h:41-56`）。
- `kDfCreditPresented` 就是 ② 的**能力位**：消费者在 `state == Run` 时置位（`host_pacing_win.cpp:98/214/344/599`），
  Measure/1X/退出时清 0（`host_pacing_win.cpp:98`、`consumer_main_win.cpp:2565`）。生产者据此决定"要不要上闸"。

### 1.2 能不能精简 —— 能，三处

| 精简项 | 理由 | 改动 |
|---|---|---|
| **credit 的深度上限 6 → 3** | v4 是 1 帧交接，6 批 = 200 ms 领先量，与"低延迟"目标冲突；`link/(k·vblank)` 在 120 Hz/k=4 下约 2 | `kCreditInflightMax = 3`（或 `min(3, k+1)`） |
| **删掉 gear 的 k 写回** | 下探已禁（`MGPU_K_BAND_ALLOW_DOWN=0`），上探已由 `plan_k_step` + `df_lim_k` 确定性完成；两处都能改 k 只会互相打架 | 只保留 `plan_k_step` 一个决策点 |
| **进 Measure 时 `credit.reset()`** | 上一态的超时计数/基线会把新窗口判废（w 采样被污染） | `host_pacing_win.cpp` Measure 入口 |

② 本身**不建议删**：它是"消费端卡住时不让生产者无限领先"的唯一保险（面板节拍管不了这个）。

## 2. 三态（Run / Measure / 1X）与 `df_lim_k`

| 态 | 消费者做什么 | 生产者做什么（只读 `pace.state`） |
|---|---|---|
| **Run(0)** | k 生效、credit **开**、按 `df_lim_k` 限帧、允许升 k（下探禁） | 按 `pace.k`/`refresh_hz` 出节拍；`in_tick = max(fg_tick, cap_tick)` |
| **Measure(1)** | k=1、credit **关**、只采样 w；`set_interp` 不动 | 同 Run 的节拍公式，但 k=1 ⇒ `tick = 1e6/refresh` |
| **1X(2)** | `set_enabled(false)`（interp 保持）、credit 关、`df_lim_k=1`；1X→FG 边沿 reanchor | 同上（k=1，输入不再被限） |

### 2.1 发现的两个纠正点

1. **`df_lim_k` 在 Measure/1X 也被写**：`host_pacing_win.cpp:245`
   ```cpp
   const mgpu::fg::KStepOut ks = mgpu::fg::plan_k_step(pin);
   if (h.sync != nullptr) { h.sync->df_lim_k = ks.next_k; }   // ← 在 state==Run 判断**之外**
   if (co.state == FgState::Run && ks.apply_now && ...) { set_interp(...) }
   ```
   ⇒ MEASURE 期间 k=1、本该"无删失"地测 w，但生产端已被预限到 `next_k` ⇒ **w 被低估**，planner 反而更不敢升 k（自锁）。
   **修**：`df_lim_k` 只在 `state == Run` 写；进 Measure/1X 时显式写 `1`。
2. **Measure 入口没清 credit**：建议同时 `g_credit.reset()`、`df_credit_stall = 0`，并把 `df_credit_flags` 清 0（现状已清，但计数没清）。

## 3. `cap_max_hz` 是不是 VRR 残余

**部分是，但不是纯残余**：

- v4 里它 = **输出上限（FPS 限制）**：`host_init_win.cpp:1137` `h.sess_cap_hz = (cap_out >= 20) ? cap_out : 0`；
  `session.h:167` `cap = prof.cap_hz ? prof.cap_hz : pace.cap_max_hz`，`cap_tick = k·1e6/cap`，
  `in_tick = max(fg_tick, cap_tick)` ⇒ **只有设了限帧才生效**（0 = 关）。
- **真正被 v4 丢掉的是 VRR 处理**（flip meter / vrr 判定 / 动态刷新），不是这个 cap；
  `session_registry.h:115/123` 仍把 `profile_.cap_hz` 写进共享页，`host_init_win.cpp:1146` `sp.cap_hz = sess_cap_hz`。

### 3.1 要纠正的两点

1. **语义/注释**：`pace_view.h:20` 仍写"面板恒 VRR"，应改成"输出 FPS 上限（0=关）"；
2. **别把面板刷新率当 cap**：v4 的输出节拍由 `Present(sync=1)` 给，若握手又把 `refresh_hz` 当 `cap_out` 写进
   `cap_max_hz`，就是**双门控**（`in_tick = max(k/refresh, k/refresh)` 恒等于面板节拍，看起来无害，
   但一旦面板变频就会和 Present 打架）。规则：**只有用户设了 FPS 限制才写 cap，否则写 0**。

## 4. 本轮建议的落地顺序（都很小）

1. `df_lim_k` 只在 Run 写（Measure/1X 写 1）——**最优先**，它直接决定升 k 能不能收敛；
2. Measure 入口 `credit.reset()` + 清 stall；
3. `kCreditInflightMax` 6 → 3；
4. 删 gear 的 k 写回（只留 `plan_k_step`）；
5. `cap_max_hz` 注释/语义纠正 + 确认握手在"无限制"时写 0。

## 5. 稳态能力上限：限帧器的观测盲区（2026-12-13 晚）

### 5.1 问题（为什么"降 k"在闭环里没有触发源）

棘轮的误差信号是 `k·in/C`，而 `in` 是**限帧器之后**的速率（`cap_frames` 差分 /
`cap.period_p50`）。限帧器一旦生效，`in ≡ C/k` ⇒ `ratio ≡ 1.000`：

| 当前 k | 限帧器 | in | k·in | ratio | 判定 |
|---|---|---|---|---|---|
| 4 | 压到 30 | 30.0 | 120 | 1.000 | 带内 |
| 3 | 不压（表 40 > 38.5） | 38.5 | 115.5 | 0.963 | **也带内** |

⇒ (a) **渲染卡的真实上限是黑盒**；(b) 两个 k 都是稳态（双吸引子），降档既无判据
（`k_band_vsync.h:207` 的 `down_thr=1.10` 被 `in≤C/k` 永久封死，`MGPU_K_BAND_ALLOW_DOWN`
实际上是死旋钮），也无方向。

### 5.2 好消息：协议里已经有"对节流免疫"的量

生产者把时间戳拆成三段（`work_sampler.h` / `mgpu_shared.h:796-811`）：

```
begin --work--> endw --wait(我们插的闸门)--> present
outside = period − work − wait          （恒等式 work+wait+outside == period）
```

节流只增加 `wait`，**不增加 `work`**。于是：

```
nat_lo = 1e6 / (period − wait)   ← 帧外时间不可压缩（保守）
nat_hi = 1e6 / work_p50          ← 帧外时间可压缩（乐观）
```

两者都与闸门无关 ⇒ 稳态下可测。`cap.hi_hz_x100` 早就是 `1e8/work_p50`（"真上界"），
只是 planner 一直读的是 `lo`（= 交付率）。

### 5.3 落地的纯核：`include/mgpu/runtime/k_capacity.h`

```
k_need_max = ceil(C / nat_lo)     能降 ⇔ k-1 ≥ k_need_max   （少一档也够 C）
k_need_min = ceil(C / nat_hi)     该升 ⇔ k   < k_need_min   （乐观也不够）
out_max    = min(C, k_max·nat_lo) out_max < 0.92C ⇒ Infeasible（能力边界）
```

- `KCapGovernor`：窗口 3 × 100 ms + dwell 2 s，`allow_down` 默认 **true**
  （与 `k_band_vsync` 的 `false` 相反 —— 因为这里的信号不再被闸门污染）；
- 首帧 `Start` 直接落 `k_need_max`（保证命中 C），之后靠降档收敛；
- 单测 `tests/test_k_capacity.cpp`（7 组 / 219 checks，`ctest` 通过）覆盖：
  稳态保持、变轻降档且**降到 3 后不再降到 2**、变重升档、`out_max=100` 的边界、
  样本不足不动、`allow_down=0`。

### 5.4 本轮接线（只观测，不改行为）

- `WorkSampler::outside_p50()`；`publish_cap()` 终于写 `cap.outside_p50_us`
  （字段一直在协议里，此前恒 0，恒等式自检因此失效）；
- `host_window_win.cpp` 1 Hz：`[host] cap: nat_lo=.. nat_hi=.. svc=.. k_need=.. out_max=..`
  （`MGPU_CAP_LOG=0` 关）。**先影子跑**，用真机数字校准 `nat` 与手感，再接 `k`。

### 5.5 顺带发现的 bug（未改，待定）

`host_window_win.cpp:296-323` 的 k budget 守卫：`decl = in_hz·k > 0.95C ⇒ k--`。
`in_hz` 是**限帧后**的捕获率 ⇒ 限帧器正常工作时 `decl ≡ C > 0.95C` **恒真**，
在"固定档 + 限帧器 + 非 sw lane"上会每 2 秒降一档直到 `k_min` 卡住（与 k=2/80 Hz
的现象吻合）。正确判据是"输入超过它的天花板"：`in_hz > (C/k)·1.05` ⇔ `decl > 1.05C`
（`decl == C` 是目标态，不是违规）。

## 6. 真机 A/B（2026-12-12 23:24 / 23:27，Cyberpunk 2077 4K + DLSS-FG，6750 GRE）

两轮参数完全相同（`96x` 全套 env、`fr_codec=d`、`PRESENT_OWNER=ours`、`OWN_PRESENT_SYNC=0`、
`MAXLAT=3`、`CREDIT=1`），**只改 `MGPU_HOST_FG_K` / `MGPU_PRESENT_OWNER_K`**。每轮 45–60 s。

| k | in (fps) | out_decl | flip | rpp | present p50 / p95 | batch 周期 | 备注 |
|---|---|---|---|---|---|---|---|
| **4** | 30.0（被钉住） | **119.8–120.9** | 119.7–120.1 | **0.99–1.01** | 4.2–5.2 / 7.5–13.7 ms | 33.3 ms（30/s） | 丢约 25% 输入帧 |
| 3 | 30.0→38.4（自由） | 91.9–115.2 | 119.5–120.6 | 1.03–**1.23** | 1.9–3.5 / 4.6–16.1 ms | 26.1–30.7 ms（33–38/s） | 面板重复帧 |

**结论：本场景 k=4 是对的**（120 Hz + rpp 1.00）。k=3 输入更多（38 vs 30）、present 更便宜，
但 `out_decl` 只有 115（尾部 92），面板靠重复帧凑 120（rpp 1.23）。

### 6.1 瓶颈不在"游戏"，在**消费端每批成本**

生产端同时刻 1 Hz（`xm:`）：

```
k=4: acc_p50=24.8ms (提交 40/s) engage=0 limcalls=0 tick=33333 gateoff=40 have=15/16 skip(pending=1)
k=3: acc_p50=24.3ms (提交 41/s) engage=0 limcalls=0 tick=25000 gateoff=41 have=15/16 skip(pending=1)
```

**限帧器全程没有 engage（`limcalls=0`）**：40→30 的压缩是**环 / 深度-1 交接 + `skip(pending)`**
做的。消费端一批要 33.3 ms(k=4) / 26.1 ms(k=3)，而游戏提交 40/s ⇒ 环满、丢帧。
所以"渲染卡最大输出帧" = `k / exec_batch`，且 `exec_batch` 随 k 增长：

```
k=4: 4/33.3ms = 120 Hz      k=3: 3/26.1ms = 115 Hz      ⇒ 本场景 k=4 最大
```

### 6.2 `[host] cap:` 实测：**只在与闸门无关（wait≈0）时才可信**

| 轮 | wait_p50 | nat_lo | out_max | 真实性 |
|---|---|---|---|---|
| k=3（闸门开） | 0.2–0.5 ms | 41.8 → 37.4 → 33.1 | 120 → 112 → **99.4** | ✅ 与实测 `out_decl`=103.7/104.7 吻合 |
| k=4（闸门压住） | 16–20 ms | 59.6 → 75.2 | 120 | ❌ 虚高：`work` 随帧被拉长而**缩小**（28→13 ms） |

⇒ 两条实测得出的**有效性规则**（比"work 不变"的假设更硬）：

1. **`wait_p50 ≲ 1 ms` 才允许用 `work/period` 推能力**；被压住时 `work` 不是不变量，样本作废；
2. **`skip(pending) > 0` 或 `have ≈ slots` 同样作废** —— 那是"我们自己在丢帧"，说明 k 偏大
   （本场景 k=4 正是如此：能力够，但消费端吃不下）。

反向判据也因此更简单：**"既不压也不丢"且 `out_decl < 0.92C` ⇒ 必须升 k；"在压或在丢" ⇒ k 可能偏大
（可降一档试探）**。k_capacity.h 的 `nat` 路径应降级为诊断，决策改走这两条。


### 6.3 v2 决策核 + 影子采集（2026-12-12 23:43，k=4，60 s）

`k_capacity.h` 改成 v2（状态机 `Free/HeldAtC/Starved/Invalid`，只用 `wait` 与真实交付率；
`nat` 降为诊断），`host_window_win.cpp` 每秒打一行影子结论（不改 k）。实测 **57 窗口**：

```
49 × HeldAtC Hold     ← 目标态：wait=19~20ms、out=0.99~1.004 ⇒ 不动
 5 × Free  (Start/Hold) ← 起动 5 s：wait=0.3ms、in=29.4、k_need=4、nat=40.1
 3 × Starved Hold(INFEASIBLE) ← in 掉到 26.5~27.4 ⇒ out=0.884~0.913 ⇒ k_max 也补不满
```

- **零次误换档**（没有 Up/Down）——v2 与人工 A/B 结论一致：本场景 k=4 就是上限；
- `Starved` 那 3 窗正是"能力边界"：游戏掉到 27fps 时 4×27=108 < 110.4，k 已顶到 4，
  正确行为是**报 INFEASIBLE 而不是乱升 k**；
- 稳态性能（同轮）：`out_decl=120.3`、`flip=120.0~122.2`、`rpp=0.99`、
  `present p50 5.9~7.6 ms` / `p95 9.4~13.0 ms`、`sess=ConnectedRun healthy=1`。

留待下一步：`[pair]` 的 `cum` 只有 12.9%（`rate` 96.9~100%、`dup=6~8`、`misses=1`），
`PAIR_LOW` 仍在报——疑似配对统计被前段 dup 稀释，或 k≠4 那轮的 marker 崩（§6.3 上一轮
`rate=0.26%`、`misses` 上万）是同一处的两个表现。

## 7. 配对率（`[pair]`）三条根因（2026-12-13 定位）

真机三组数据把问题分成了三层，前两层是**统计口径 bug**，第三层才是配对本身：

| # | 现象 | 根因 | 修法 |
|---|---|---|---|
| 1 | 一秒内 `misses=27397` / `13438` | `host_pipeline_win.cpp:160` 在**忙轮询**里每个迭代 `++n_pair_miss`（~36 µs/次），实际只错 ~30 帧 | `pair_rate.h::MissGate`：同一颜色（`cap_fid`，无 marker 时用 `cap_qpc_ms`）**最多记一次** |
| 2 | `rate=100%` 但 `cum=1.88%` 永久 `PAIR_LOW` | `cum` 是会话累计且不复位 ⇒ 一秒异常永久污染 | `PairRate` 滚动 60 窗；`PAIR_LOW` 判 `r60`，`cum` 只作参考 |
| 3 | 一整秒**真的**配不上（`rate=0.26%`） | 待下一轮确认：`no_seq12`（marker 序号对不上）/ `ms_win`（>120 ms） / `consumed` / `ambiguous` | 新增 `[pair] miss#N why=… fid=… slot=… d_ms=… pub=… last_seq=…` 一次性诊断（前 40 次） |

配套观察：同一轮 `fakerFG.log` 有

```
dxgi: present took 110ms (gap 13187ms) hr=0x887A0005 slow_n=24 max=2984ms
```

`0x887A0005 = DXGI_ERROR_DEVICE_REMOVED`（A 卡 TDR，单次 present 2.98 s）。
这类挂起会让"颜色时间戳 vs 槽时间戳"瞬间超出 120 ms 配对窗 ⇒ 第 3 层里 30 帧全 miss；
配合第 1 条的计数口径，就变成"一秒 2.7 万 miss、cum 永久 1.88%"。

落地：`include/mgpu/runtime/pair_rate.h` + `tests/test_pair_rate.cpp`（25 checks，
含真机回放用例）、`host_pipeline_win.cpp`（MissGate + 诊断）、`host_window_win.cpp`（r60）。


### 7.1 修完之后的真机验证（k=4，60 s）

```
[pair] marker: hits=31 misses=0 stale=0 ny=0 dup=4 rate=100.00% r60=99.87%   ← 无 PAIR_LOW
```

- 全程 `misses` 合计 **3**（旧口径同一时段是 27397/13438），且 3 次都有诊断：
  `why=no_seq12 fid=3986/3941/4085 pub=0`；
- `r60` 从 99.66% 回到 **99.87%**（≥99.80）⇒ `PAIR_LOW` 只在开头 17 s 出现，之后自愈；
- 新增 `stale`（陈旧交付，`cap_fid` 比环里最老还老）与 `ny`（生产者还没发）两类，
  都不进配对率分母。

### 7.2 两次 TDR 的现场（与配对逻辑无关，但会污染统计）

```
23:33  present took 1000ms ×2 → 110ms (gap 13187ms) hr=0x887A0005 max=2984ms
23:54  present took 1000ms/1016ms → 3593ms (gap 2782ms) hr=0x887A0005 max=3593ms
```

共同点：**都发生在 consumer 退出之后**，且崩溃前游戏已退化到 `pub=1~2/s`：

```
xm: ... have=15/16 dmax_us=1017807 frames=1 limcalls=1
xm: ... have=15/16 dmax_us=2767723 frames=1 gateoff=1
metrics: frames=1 pub=0 skip(pending=1 ...)
```

即"环满 15/16 + 没人消费 + `skip(pending)`"这个稳态下 present 要 1~3.6 s，随后设备被移除。
OS 事件日志查不到 4101/4102（可能未记录），但 DXGI `0x887A0005` 是硬证据。

### 7.3 崩溃/卡死的定位（2026-12-13 再进一步）

崩溃那一秒的**全部等待计数都是 0**：

```
metrics: frames=1 pub=0 skip(pending=1 ...) wait(slot_sum=0 slot_max=0 dma_sum=0) lim(calls=1 waits=0)
xm:      have=15/16 dmax_us=1017807 frames=1 limcalls=1 engoff=1
```

⇒ **不是我们在 CPU 侧把游戏卡住**（credit/limiter/slot 一次都没等），而是
`dxgi: present took 1000ms` —— 游戏进程里的 **Present 本身**在等 GPU，随后 `0x887A0005`
（设备被移除）。所以问题是**游戏进程内我们提交的 GPU 工作挂住**，不是握手锁。

二分矩阵（每次只看 fakerFG 的 `present took` 与 producer 的 `dmax_us`）：

| 轮 | 开关 | 想排除的东西 |
|---|---|---|
| A | `MGPU_FR_CODEC=0` | fr_codec encode（本轮新移植） |
| B | `MGPU_RECORD_COPY=0` | 每帧的 GPU 拷贝 |
| C | `MGPU_OWN_CHAIN=0`（1X 直通） | XeFG 接管链 |
| D | `MGPU_MARKER=0` | marker 盖章 pass |

另外：**启动卡死**与**退出后崩溃**是同一个窗口（交接）的两种表现 ——
`[host] cap` 第一窗 `in=1.6 out=0.055`（≈ 1.6 fps）就是同一现象。



## 8. MEASURE 辅助棘轮（用户新定义，2026-12-13 落地）

**语义**：MEASURE 期间 `df_lim_k=1`（§2.1）⇒ 生产者不设闸 ⇒ `cap.period_p50_us`
反推出来的就是**真实输入率 nat**（不是被压过的 C/k）。据此一次算出 k 并直接落位：

```
k = clamp(ceil(C / nat), k_min, k_max)
```

于是进场不再走 "1X →（1.2 s 的 w 稳定窗）→ DECIDE → 逐档爬"，只要 ~6 个"门开"样本
（50 ms 一拍 ⇒ **约 300 ms**）就进 RUN，日志打：

```
[host] measure->k: k=4 (in_free=30.4 Hz wait=0.3ms n=64)
```

判据（`k_capacity.h::k_from_measure`，拒绝一切不可信样本）：

| 拒绝条件 | why | 原因 |
|---|---|---|
| `samples < 6` | `few` | 样本不够 |
| `in_free < 8 Hz` | `low_in` | 还在加载/菜单，别定 k |
| `wait_p50 > 1.5 ms` | `gated` | gate 没放开 ⇒ 不是自由样本 |

落位后交给 v2 三态（`Free/HeldAtC/Starved`）微调；`Free` 的 `k_need` 与
`k_from_measure` 同源，所以不会来回抖。

⚠ 只在**自动档**（不设 `MGPU_HOST_FG_K`）生效——固定档没有 MEASURE 阶段。

消费端消失（ack 断 >1 s）时，生产端应：① 彻底放开 gate/limiter（不进等待）；② **跳过 `fr_encode`**。
当前现象（环满 + 每秒 1 帧 + `skip(pending)`）说明这条路径没有被完全放开 —— 这是下一次二分
（`MGPU_FR_CODEC=0`）要验证的首要假设。


## 9. 为什么"MEASURE 辅助棘轮"退化过（2026-12-13 复盘）

结论：**不是丢了代码，是把"能力"这个信号的来源整体换掉了**，换成了一个实测证明
不变的量（`work`）。按时间线：

| 阶段 | 能力信号 | 收敛速度 | 依据 |
|---|---|---|---|
| **0.1.116** | 双层：`free`（credit 没等，`wait<0.5 ms`，带 `free_age_ms`）= **无塑形的能力**；`throttled` 只在同一 credit-k 内聚合（`k_measured/settled_ms`） | 一次 | `CHANGELOG:2160-2164`、`mgpu_shared.h` 注释 |
| **~0.1.12x** | 加 **换档后 3 帧微探针（~120 ms）** + 两段式升档 + regime 标签 | **~120 ms** | `CHANGELOG:1833-1837` |
| **v0.1.137** | **"自由速率整体退出"**：删 `free_hz_x100/free_n/free_age_ms`、生产端 `win_free[64]`、探针全套（`--df-probe*`、`probe_until/last/interval`、`kick_micro_probe`）、两段式/试降/验收/否决表 ⇒ **决策只读 `work_p50`** | 600 ms + 逐档 | `CHANGELOG:1124-1127, 1331-1337` |
| **rewrite** | 继承"只读 work"；`MGPU_XESSMFG_PLAN.md:298` 还把 **E4「自由速率/自由样本环」标成"不要复活"** | `kMeasureMinMs=600` + 3 样本稳 → `k_decide(w)` | `04_RESIDUE_LEDGER.md` R8 |

### 9.1 删除当时是"对的"，但前提今天已经失效

删掉它的两条理由，都成立过：

1. **探针扰动网格**：每 15–20 s 放开 500 ms credit，换取一个自由样本 —— 代价可见；
2. **两个凭据打架**：`free` 与 `w` 同时进决策，边界上来回切。

而"只读 work"的前提是 **`work` 与 throttling 无关**（`mgpu_shared.h:791` 原话："对 credit 免疫"）。
今天两次真机直接否掉了这个前提：

```
同一场景、同样画质：work_p50 = 13.4 ms（consumer 在跑） vs 25.0 ms（consumer 退出）  ⇒ 1.9×
```

`work` 会被我们自己的交接/节流拉伸 ⇒ **唯一剩下的信号恰恰不能测量能力**。
于是 planner 只能 `k_decide(w)` + `plan_k_step` 逐档爬，启动收敛从 120 ms 退到 600 ms~数秒。

### 9.2 退化的精确形态（三层，逐层可验证）

| 层 | 表现 | 证据 |
|---|---|---|
| **信号层** | 能力来源从 `free` 换成 `work` | 上表 v0.1.137 |
| **时序层** | 微探针被删 ⇒ 只能等 `kMeasureMinMs(600)` + `measure_stable(w_s,3)` | `contract.h:36`、`host_pacing_win.cpp` |
| **接线层** | 51 §2.1 把 `df_lim_k` 改成"非 RUN 写 1" ⇒ **MEASURE 期间生产端真的自由了**，free 窗口被无意中重建，但**没有任何人读它** | `host_pacing_win.cpp` 仍走 `k_decide(w)` |

⇒ 所以不是"没有数据"，是**数据在、口径换了**：`cap.period_p50` 在 MEASURE 里就是 nat，
消费者那条路却还钉在 `work` 上。

### 9.3 这次复活的边界（为什么不会再犯老毛病）

| 老机制 | 是否复活 | 原因 |
|---|---|---|
| free 样本（`wait≈0` ⇒ 就是能力） | **只限定在两个"本来就免费"的窗口**：MEASURE（`df_lim_k=1`）与 v2 的 `Free` 态 | 不需要新探针、不扰动网格 |
| 周期探针（放开 500 ms credit） | ❌ 不要 | 代价可见；v2 `Free` 已覆盖 |
| 换档后 3 帧微探针 | ❌ 不需要 | 换档后 gate 立刻闭合 ⇒ v2 进 `HeldAtC`，控制律不再依赖样本 |
| 两个凭据（free vs w） | ❌ 不并存 | `k_from_measure` 与 v2 `Free` 的 `k_need` **同一个公式** `ceil(C/in)`，同源不打架 |
| `k_measured/settled_ms` 推断 | ❌ 不用 | 用显式三态时态替代（R8 的结论仍成立） |

新增量：`k_from_measure` 的三道闸门（`few` / `low_in` / `gated`）保证"菜单/加载里不落位"，
这正好补上老 free 环最容易踩的坑（`regime` 标签当年也是为这个）。


### 7.4 TDR 的机制与第一道闸门（2026-12-13，AMD 报"驱动应用程序超时"）

AMD 的错误报告（驱动程序超时）+ DXGI `0x887A0005` ⇒ **TDR**：我们提交的 GPU 工作
>2 s 未完成。排除法得到两条硬事实：

| 检查 | 结果 | 含义 |
|---|---|---|
| `fr_codec.hlsl` 里 `while` / `[loop]` | **0 个** | 不是 shader 活锁（否则就是死循环） |
| 崩溃那一秒 CPU 侧等待 | `wait(slot_sum=0) lim(waits=0)` | 不是我们用 CPU 把游戏挡住 |
| 出现位置 | 三次全在 **consumer 启动/退出** 窗口 | 交接（无背压）是触发条件 |

⇒ 最可能：**`fr_codec` 的 scratch 是单份**（`e_hist/e_mask/e_out`），而"无背压"时可以有
**多个批 / 多条 command list 同时 encode**；跨 command list 没有 UAV 屏障 ⇒ AMD 队列挂起 ⇒ 驱动超时。
（同一处昨天还修过一次"假屏障 ⇒ 驱动丢掉拷贝"，说明这个区域的状态/同步本来就脆。）

**第一道闸门（已落地）**：没有 consumer 就不跑 codec —— 语义上也不需要（没人读那些槽）。

```cpp
const bool consumer_alive = (g_sync->hb_consumer_ms != 0ull) &&
                            (now_hb < g_sync->hb_consumer_ms + 1000ull);
if (mv_codec_stream && g_bisect != 2 && consumer_alive) { ...encode... }
if (dp_codec_stream && consumer_alive) { ...encode... }
// 每秒一行：[fr] skip: no consumer (hb stale) -> codec idle
```

验证判据（下一轮）：跑完 `96z` 后**不立刻杀 consumer**、也不重启游戏，静置 60–90 s，
看 `0x887A0005` 计数是否还是 3、`present took` 是否不再出现。
若仍 TDR ⇒ 用 `03zz_run_game_nocodec.bat`（`MGPU_FR_CODEC=0`）做二分，把 codec 整体排除。


### 7.5 会话契约审计：独立运行态还漏了一件事（2026-12-13，TDR 的漏点）

契约（`session.h:10`）：**Standalone = 自由跑，"几乎只保留游戏原生运行"**。逐项核对：

| 环节 | 独立态应做 | 代码里实际 | 结论 |
|---|---|---|---|
| 会话相位 | 心跳过期 + `detach_grace_ms` ⇒ Standalone，日志 `sess: X -> Standalone (detached; limiter/copy off)` | `read_consumer_lease` + `ProducerSession::step`（`session.h:211/236`） | ✅ 有 |
| 限帧器 | 不进 | `xm_producer_win.cpp:2511` `&& g_psess_engage` | ✅ 有 |
| 双队列拷贝 / 记录拷贝 | 停 | `2224`、`2595` 都 `&& g_psess_engage` | ✅ 有 |
| **marker 盖章** | 停（没有消费者就没人配对） | `2209` **原来没有 gate** | ❌ **漏** → 已修 |
| codec encode | 停 | 原来没有 gate | ❌ **漏** → 已修（`consumer_alive`，§7.4） |

被漏掉的这一条恰恰最危险：`marker_stamp` 对**游戏自己的后缓冲**做

```
COMMON --barrier--> UNORDERED_ACCESS  (全屏 4×4 marker pass)  --barrier--> COMMON
```

而后缓冲那一刻的真实状态常常不是 COMMON（`PRESENT` / `RENDER_TARGET` / `COPY_DEST`）。
release 构建没有 D3D12 validation ⇒ 假屏障被驱动"吞掉"或造成状态错配 ⇒ AMD 上
队列挂起、Present 阻塞到 1–3.6 s ⇒ **驱动判定超时（TDR）**。
它在 Standalone 里**每帧都跑**，所以"关掉 consumer 之后更容易崩"。

修法（一条 `&& g_psess_engage`）：

```cpp
if (g_psess_engage && bb != nullptr && f->cmd_list != nullptr &&
    (f->flags & MGPU_FG_FRAME_CMD_OPEN)) {  ... marker_stamp ...  }
```

连带好处：连接态才盖章 ⇒ marker 只服务于真实存在的消费者，配对率更干净。


### 7.6 TDR/崩溃的**真根因**：codec 目标槽缺状态转换（2026-12-13）

与沙盒逐行对比即见差异（这是"沙盒 bit-exact、游戏内一上来就死"的原因）：

| 位置 | 对目标纹理做的事 |
|---|---|
| 沙盒 `tools/fr_codec_bench_win.cpp:531` | `Bar(dst, → D3D12_RESOURCE_STATE_UNORDERED_ACCESS)` **+ UAV barrier** |
| 游戏内 `include/mgpu/fg/fr_codec_win.h:245-248` | **只有 UAV barrier**（`TYPE_UAV`），**没有状态转换** |
| 槽缓冲的创建状态 `xm_producer_win.cpp:1208` | `D3D12_RESOURCE_STATE_COMMON` |

⇒ 第一次 `Dispatch` 就在 **COMMON** 状态下做 UAV 写。release 构建没有 D3D12 validation，
AMD 上直接 **device removed**：游戏进程无声退出（无 WER / 无 Application Error），
生产端日志停在 `[fr] encode depth 1267x712 tiles=3560` 后 16 ms：

```
[32359171] [fr] fr_codec init -> ok
[32359171] [fr] encode depth 1267x712 tiles=3560
[32359187] sess: settling Attached -> Standalone     ← 游戏已死
```

**修法**（MV/DP 两处，encode 前后各一条）：

```cpp
auto fr_slot_bar      = [&](ID3D12Resource* r){ bar(r, COMMON, UNORDERED_ACCESS); };
auto fr_slot_bar_back = [&](ID3D12Resource* r){ bar(r, UNORDERED_ACCESS, COMMON); };
```

### 7.7 槽状态修完之后仍崩：**源格式用错了值**（2026-12-13）

`bar(slot, COMMON↔UAV)` 修完后仍死在**同一点**（`[fr] encode depth` → 16 ms 后进程消失），
但这次能确定崩溃发生在**dispatch 之后**（CPU 侧 `fr_encode` 返回 **true**、还会打印
`[fr] encode depth 1267x712`）⇒ 是 **GPU 侧描述符/访问非法**，不是 CPU。

差异点：**codec 拿到的源格式是我们假设的**，不是纹理真实格式：

```cpp
const DXGI_FORMAT dp_f = rsp_ok ? DXGI_FORMAT_R32_FLOAT : g_pending.df;
g_codec.supports_encode(dp_f);      // ← 用假设值做能力判断
```

- 沙盒里 depth 是**我们自己建的 `D32_FLOAT`** ⇒ `R32_FLOAT` SRV 合法，永远踩不到；
- 游戏深度常见 **`D32_FLOAT_S8X24`** ⇒ **不允许**被当成 `R32_FLOAT` 的 SRV 读 ⇒
  描述符非法 ⇒ AMD 设备移除（进程无声退出，无 WER/Application Error，正是实测现象）。

修法（**用 `GetDesc().Format` 判断，不合法就回退拷贝路径**）：

```cpp
const DXGI_FORMAT dp_real = dp_src->GetDesc().Format;
const bool dp_fmt_ok = (dp_real == DXGI_FORMAT_R32_FLOAT ||
                        dp_real == DXGI_FORMAT_D32_FLOAT);
if (!codec_ready || !dp_fmt_ok || !g_codec.supports_encode(dp_f)) declare_unsupported(...);
// 同时打一行：codec depth src fmt=<假设> real=<真实> usable=<0/1>
```

MV 同理（只接受 `R16G16_FLOAT`）。这样**即使格式不支持，也只是回退**，不会挂设备；
那行日志会直接告诉我们游戏深度到底是什么格式。

gate 解决"什么时候不该做"，这条解决"做的时候状态对不对"。
遗留：若走了 fallback（`encode_to_slot_staged` 拷贝路径），槽会停在 `COPY_DEST`，
下一帧的 `COMMON→UAV` 就不成立；真机验证通过后应改成按槽记录状态。


### 7.8 Aftermath 定案：**SRV 用了错的格式 + 缺 DEPTH_READ**（2026-12-13）

两条都在 `fr_codec_win.h` 的 `encode()` 里，且**沙盒永远踩不到**（沙盒的深度源就叫 R32_FLOAT、
且没有 DSV flag）：

| # | 问题 | 后果 |
|---|---|---|
| **1（主因）** | `v.Format = isDepth ? DXGI_FORMAT_R32_FLOAT : ...` —— 拿 **R32_FLOAT** 给 **`D32_FLOAT`（非 typeless）** 资源建 SRV。D3D12 只允许 `R32_TYPELESS` 资源被 view 成 R32_FLOAT | 非法描述符 ⇒ 首次使用即 **device hung** |
| 2 | 源转到**纯 `NON_PIXEL_SHADER_RESOURCE`** | DSV 资源当 SRV 读必须含 `DEPTH_READ`，否则非法 |

修法：

```cpp
// ① SRV 用资源的真实格式（typeless 才做映射）
const DXGI_FORMAT src_fmt = srcTex->GetDesc().Format;
v.Format = (src_fmt == DXGI_FORMAT_R32_TYPELESS) ? DXGI_FORMAT_R32_FLOAT
         : (src_fmt == DXGI_FORMAT_R16G16_TYPELESS) ? DXGI_FORMAT_R16G16_FLOAT
         : (src_fmt != DXGI_FORMAT_UNKNOWN) ? src_fmt
         : (isDepth ? DXGI_FORMAT_D32_FLOAT : DXGI_FORMAT_R16G16_FLOAT);
// ② DSV 资源 SRV 状态带 DEPTH_READ（进出都用同一个变量）
```


REDEngine 报 `Gpu Crash`，Aftermath/DRED 附件（`attch/gpucrash-*.log`）给了决定性信息：

```
Device Removed Reason: 0x887a0001          ← DXGI_ERROR_DEVICE_HUNG（挂，不是移除）
DRED: PageFaultVA: 000000000000000000      ← 无页错误 ⇒ 不是越界写
DRED: Failed to get D3D12_DRED_AUTO_BREADCRUMBS_OUTPUT (0x887a0004)
Breadcrumbs: ... 全部是游戏自己的 list，且都 Finished   ← 不是游戏 pass 挂的
```

同时我们自己的诊断行排除了格式：

```
codec depth src fmt=41 real=41 usable=1     ← 41 = D32_FLOAT，格式完全合法
[fr] encode depth 1267x712 tiles=3560       ← CPU 侧成功
metrics: cpu(rec_avg=1369884 ...)           ← 同帧 CPU 在记录路径上等了 1.37 s
```

⇒ 剩余唯一差异：**源是 `ALLOW_DEPTH_STENCIL` 的 D32 纹理**，而 `fr_codec::encode`
把它转到**纯 `NON_PIXEL_SHADER_RESOURCE`**。DSV 资源被当作 SRV 读时状态必须**包含
`DEPTH_READ`**，否则是非法状态；AMD 上表现为 device hung（不报错）。
沙盒里 depth 是普通纹理（无 DSV flag）⇒ 永不触发。

修法（`fr_codec_win.h`）：

```cpp
D3D12_RESOURCE_STATES srv_state = D3D12_RESOURCE_STATE_NON_PIXEL_SHADER_RESOURCE;
if (srcTex->GetDesc().Flags & D3D12_RESOURCE_FLAG_ALLOW_DEPTH_STENCIL) {
    srv_state |= D3D12_RESOURCE_STATE_DEPTH_READ;      // 恢复时也用 srv_state
}
```

**同时默认关闭**：`03zz_run_game_frcodec.bat` 现在 `MGPU_FR_CODEC=0`（安全），
要试 codec 用 `03zz_run_game_frcodec_on.bat`（`=d`）。
在沙盒补一个"DSV 深度纹理"用例（D32_FLOAT + ALLOW_DEPTH_STENCIL）才算真验收。


### 7.9 本地复现工具 + 真根因（**staging 必须每 in-flight 槽一份**）

**工具**：`tools/fr_codec_gpu_test_win.cpp` → `bench/fr_codec_gpu_test.exe`（`bench/build_gputest.bat` 编译）。
它**直接 `#include "mgpu/fg/fr_codec_win.h"`**（出货那份代码，不是 bench 的平行实现），喂
`E:\mgpu_dataset\...` 的真实 4K dump，跑 encode→decode→逐字节比对。实测：

```
[fr] encode -> ok / fence ok / decode -> ok
[fr] verify: 不一致像素=0 (0.0000%) maxdiff=0 -> PASS (bit-exact)
```

⇒ **codec 代码本身在真机上是正确且 bit-exact 的**；游戏内 hang 是环境/时序问题。

**顺带纠正一个错误假设**：生产端**早已**用"自己的 list + 自己的 DIRECT 队列"
（`g_list[cs]` → `g_copyq`），并不是记录进游戏的 command list ⇒ 不需要"搬到独立队列"。

**真根因**（对比旧 codec 一眼可见）：旧 codec 的暂存是 **每槽一份**
`codec.encode(cl, g_dev, src, g_stage[stage_idx], ...)`；而 `FrCodecGpu` 只有**一份**
`stage`。生产端有 `kCopyRing(4)` 条 list 在飞、每帧 2 次 encode（MV+DP），
⇒ **两个 in-flight 帧会同时用 UAV 写同一块 staging** ⇒ AMD 上 device hung（0x887A0001，
DRED 无页错误）。工具只提交一次，永远撞不到 —— 这就是"工具 PASS / 游戏挂"的分界。

**修法**：`stage[8]`（4 in-flight × MV/DP），按 `ring % 8` 取，`ensure_stage(idx, bytes)` 逐份扩容。


### 7.10 fr_codec 移植的最终状态与剩余一步（2026-12-13 收口）

**已证明**：
- `bench/fr_codec_gpu_test.exe`（**直接 include 出货 header**）+ 真实 4K dump：
  `encode → decode → 不一致像素 0（bit-exact）`；
- 游戏内：生产端 `[fr] encode` 与消费端 `[fr] decode` **都能连跑多帧**
  （不再是首帧即死）⇒ 链路（encode → COPY 引擎 → 共享槽 → decode）**已经通**。

**已修（每条都有实测依据）**：
1. 槽状态：dispatch 前显式 `COMMON→UNORDERED_ACCESS`（lock_frame 规则）；
2. 私有 staging（不直接 UAV 写跨卡内存）；
3. **跨卡写必须走 COPY 引擎**：`fr_encode(final_copy=false)` 只写 `g_stage[stream]`，
   由既有 `PendingCopy` 在 `g_dma_q`(COPY) 上拷进槽；
4. SRV/UAV 用**资源真实格式**（D32/R32 typeless 规则）+ 深度格式护栏；
5. `kRing` 描述符环 4→16、`stage` 8→16（in-flight ≥2×）；
6. 生产端闸门：上次 DMA 拷贝未 retire 就不进 codec。

**剩余一步（已知、明确）**：**码流并行**。症状是"先卡 40 再突变 220 Hz"——
多条码流同时在飞（两侧 presenter 都可能领先），而 codec 的 GPU 侧状态（
`FrCodecGpu` 的 PSO/描述符槽/共享槽 fence 关系）只能容忍"每条流串行"。
修法（二选一，都小）：
- **A**：两侧各加 1-deep 闸门（`上一帧 codec 提交未完成 ⇒ 本帧回退旧 codec/1X`）；
- **B**：把 codec 的提交独立成"单深度作业队列"（提交即等本作业 fence，
  代价 ~1 ms/帧，吞吐足够 30 批/秒）。

先跑 **MV-only**（`03zz_run_game_frcodec_mv.bat`，只有一条码流）可验证这条判断：
若 MV-only 稳定 ⇒ 并行就是唯一剩下的问题，A/B 任一即可收口。


### 7.11 最后一次真机（混格式已排除）+ 结论（2026-12-13）

修掉"回退旧 codec ⇒ 槽里混格式"之后，症状**完全一样**，但新日志给出了更硬的指向：

```
fail(enc=2)                          ← 只跳了 2 帧
cpu(rec_avg=991915 sub_avg=1766)     ← **记录阶段阻塞 992 ms**
消费端 [fr] decode 只做到 1 次
0x887A0001 (hung)
```

关键读法：`rec_avg` 是 `list->Reset()` + 记录的时间。**`Reset()` 会等该分配器上一条 list
执行完** —— 也就是说 **992 ms 是"等 GPU"，不是"我们在算"**。结合"卡死几秒 → 220 Hz 突发 →
再卡 → TDR"，可以确定：**GPU 侧在 codec 工作时被卡住数秒**，我们的记录只是被动等待。

至此**已排除**（都有真机/工具证据）：CPU、越界、格式、DSV、SRV/UAV 视图、槽状态、跨卡写引擎、
描述符环深度、staging 深度、DMA-retire 闸门、两种码流混槽。

**唯一还没被隔离的变量**：codec 的 GPU 工作与**生产端其它 GPU 工作（拷贝环 `g_copyq` /
DMA `g_dma_q` / 环槽 fence）共享同一批资源与队列**。工具里 codec 是独占设备与队列的。

**下一步（一次性消掉所有并发变量，约 120 行）**：给 codec 一个**专用单深度作业**：
- 专用 allocator + list + 专用 DIRECT 队列 + 专用 fence；
- 专用 staging（不与他人共享 `g_stage`）；
- 提交后**等本作业 fence（≤1 ms）**再继续（30 批/秒绰绰有余）。

在这之前，`03zz_run_game_frcodec.bat` 默认 **`MGPU_FR_CODEC=0`**（系统可用）；
实验用 `03zz_run_game_frcodec_on.bat`（d）/ `_mv.bat`（m）。


### 7.12 与 lock_frame 逐项对齐后：漏掉的**可写共享资源 TileLen**（2026-12-13）

按"lock_frame 稳定运行"的实现在做**可写资源审计**时发现最后一个共享点：

```hlsl
// lock_frame/shaders/fr_codec.hlsl:337 —— encode 路径无条件写
TileLen[tile] = min(approx, SlotWords * 4u - 4u);
```

`TileLen` 是 `RWStructuredBuffer<uint> u1`，**被 encode shader 写**；而我们只有一份 `tilelen`
⇒ 每帧 MV+DP 两次 encode **并发写同一块**（跨 command list 无屏障）⇒ AMD 挂队列。
lock_frame 是每 stage 一份（`g_stage[stage_idx]` + 对应 `tl`）。

**修法**：`tilelen[16]`（与 `stage` 同索引 `rg % 16`）。

**对齐后的完整可写资源清单**（全部按 in-flight 槽隔离）：

| 资源 | 归属 | 隔离方式 |
|---|---|---|
| 描述符（t0/u0/u1） | codec | `rg % kRing`（16） |
| 编码输出 staging | codec | `stage[16]` |
| TileLen | codec | `tilelen[16]` |
| 槽（跨卡共享） | 生产端 | 每槽一份 + **COPY 引擎**写 |
| 解码目标 local | 消费端 | 每槽一份（`par = slot`，16） |
| 槽词数 | 两侧 | 258（shader 只做 4 字节访问，与 lock_frame 的 264 等价） |

### 7.13 本地工具把所有维度都跑通了（2026-12-13 收口）

`bench/fr_codec_gpu_test.exe`（直接 include 出货 header）现在的矩阵：

| 用例 | 结果 |
|---|---|
| `--iters 1`（单次 encode+decode） | **bit-exact PASS** |
| `--iters 300`（重复解码 300 轮） | **bit-exact PASS**（⇒ decode **幂等**，之前"不幂等"的判断是我工具流程的 bug，已撤回） |
| `--iters 300 --two-streams`（depth+MV 交替，模拟每帧两次解码） | **bit-exact PASS，不挂** |
| `--shared --iters 1/300`（**跨适配器共享槽**：共享 heap + placed + `ALLOW_CROSS_ADAPTER|ALLOW_UAV`，码流由 **COPY 队列**写入） | **bit-exact PASS，不挂** |
| 槽哈希 | 始终 `SLOT UNCHANGED`（decode 不改写源槽） |

⇒ codec 在"独立设备 + 私有/共享资源 + 单/双流 + 多轮"这些维度上**全部干净**。

**因此游戏内崩溃只剩一个变量：与 XeFG 库共存**（同一 device、同一批队列、库自己的
纹理/根签名/描述符堆，以及我们 inline 在它 list 上的 decode）。

**最后一步（明确）**：把消费端 decode 挪到**独立 list + 队列 + fence**（present 前等该 fence）。
这一步做完，codec 与库之间只剩"槽 + 本地纹理"的数据交接，不再共享任何 GPU 状态。

### 7.14 DRED/Aftermath 面包屑对"我们自己的 list"无效（2026-12-13）

试过三种标记方式，崩溃日志里都**看不到我们的命令**：

| 方式 | 结果 |
|---|---|
| `dred_marker()` = `ID3D12GraphicsCommandList2::SetMarker` | 不出现 |
| list 的 `SetName(L"[fr] decode list" / L"[fr] slotcopy list")` | 不出现 |
| Aftermath breadcrumbs 的既有格式（`[ptr Default] TXAA_Blurs`） | 只覆盖**游戏自己**的 list/队列 |

⇒ REDEngine 的 Aftermath 只跟踪它初始化时见过的 list/队列；我们新建的 copy/decode
队列不在其中。**这条路（靠崩溃日志点名）走不通。**

### 7.15 最后一个未覆盖的维度：**并发 GPU 负载**

工具里 codec 永远"独占"显卡；游戏里它要**与游戏+库的重负载并发**。剩下能做的
本地验证就这一项：给工具加 `--load`（**独立队列上跑一圈持续 compute 负载**，
与 decode 并发），跑 `--load --shared --iters 300`：

- 复现 ⇒ 立刻有本地 repro（并发下挂），可按"降优先级/串行化/错开队列"逐项试；
- 不复现 ⇒ 说明问题在"与 XeFG 库共存"，那就只能回到"decode 完全串行于库的提交"
  （present 前 CPU 等库的 fence 完成，再解下一批）。

### 7.16 串行/预取也不是原因（2026-12-13，最后一次真机）

按"lock_frame 完全串行"做对照（`_kc_run_serial.bat`：`PF_THREAD=0 / PF_DEPTH=0 / HOST_PREFETCH=0`）：

```
[fr] decode = 2 次 → 0x887A0001（TDR 计数 6→7）
submit = 1.08 ms（健康）  period = 442 ms（末尾 GPU 卡住）
```

⇒ 预取/插帧并发**不是**原因；线程、list、队列、状态、内存、共享槽、串行性都已排除。

**已排除总量：21 项**。codec 在工具里（单/双流、300 轮、跨卡共享槽、COPY 引擎写）全部 bit-exact。
游戏内生产端 encode 可用、消费端 decode 必挂——且**两个进程用的是同一份 header、同一个
`D3DCompile`、同一张卡**，唯一区别是消费端把码流解到**纹理（UAV）**、生产端写到**缓冲（UAV）**。

**下一步唯一还有意义的路**：搭一个"**无游戏的消费端复现台**"——用合成生产者（直接往共享环写
fr 码流）驱动 `mgpu_vrr_host.exe` 的完整管线（含 XeFG），把崩溃搬进可反复跑的环境。
在那之前，**建议保持 `MGPU_FR_CODEC=0`**。

### 7.17 复现台（无游戏）落地：本地已复现"3 帧即掉线"（2026-12-13 深夜）

按 7.16 的结论搭了复现台，**不需要游戏**：

| 部分 | 文件 | 作用 |
|---|---|---|
| 进程 A | `tools/fm_fakefg_win.cpp` → `bench/fr_harness.exe` | 假 fakerFG：只实现 `MgpuFgApi` 的 `subscribe`（其余返回桩），按帧给生产者一条**打开着的 list** + 合成纹理（colour/backbuffer 3840×2160、MV/depth 1920×1080），close+submit 后调 `present(queue)`。共享页/跨卡堆/槽/fence/编码/发布全由**出货 DLL**自己完成 |
| 构建 | `bench/build_harness.bat` | `cl /I include /I third_party\mgpu_contract ...`，产出 `fr_harness.exe` |
| 运行 A | `bench/_fr_harness_run.bat [frames]` | 带 03zz 同款 env（`TRANSPORT=codec CODEC=1 FR_CODEC=d XM_SLOTS=16 CREDIT=1`），`--hz 60` 实时节流 |
| 运行 B | `bench/98_harness_consumer.bat` | 真实 `mgpu_vrr_host.exe`，env 照抄 `96z→96x_r27→96x_v4_l4l5`，只把 `HOST_SOURCE` 换成 `test` |

**已验证（证据）**：

```
[harness] producer api v6 size=72
[fakefg] subscribe sink=00007FF800FC1170            ← 生产者订阅成功
[harness] sent 1800  t=30.0s                        ← 节流实时发布正常
```

消费端一侧也已接上共享环：

```
[host] MV/Depth from xm ring: slots=16 stream=1267x712 -> upscale 3840x2160
```

生产者侧出现了**和游戏内完全一致的签名**：

```
sess: Standalone -> Attached
sess: Attached -> ConnectedRun
[fr] fr_codec init -> ok
[fr] encode depth 1267x712 tiles=3560      ← 只编码了 3 帧
[fr] skip: no consumer (hb stale) -> codec idle
sess: settling ConnectedRun -> Standalone
metrics: frames=1 pub=0 skip(pending=1 …)  ← 之后永久不再发布
```

⇒ **"2–3 帧就死"在本地复现了**，但这一轮的死因是**握手/心跳往返**，不是 GPU：
消费端合成源一帧都不产（`frames=0`）⇒ 它不写心跳 ⇒ 生产者的 `consumer_alive` 门关 ⇒
`sess` 掉回 Standalone ⇒ `g_pending.valid=false` ⇒ `skip(pending=1)` 永久。

**已定位的复现台缺口（下一轮唯一要做的事）**：消费端的"真 MV"路径**完全以 WGC 颜色帧为节拍**
（`host_pipeline_win.cpp:150` 起：`h.cap_fid != 0` 才找槽、`h.cap_qpc_ms` 才配时间、
`have_content` 才置位；`h.game_mode` 才 `drain_game`）。`MGPU_HOST_SOURCE=test` 下
`cap_fid==0` ⇒ `mv_ok=false` ⇒ `stage_present` 永远 Skip ⇒ `frames=0`。
所以复现台必须让消费端跑 **game 模式**：给 `fr_harness.exe` 加
① 一个**可见**的 3840×2160 窗口 + 自己持有 swapchain 逐帧 Present（供 WGC 抓），
② 启动时把 `MGPU_GAME_EXE=fr_harness.exe` 传给消费端（`find_game_window` 按 exe 名找）。

这样消费端走的就是**游戏内 1:1 的路径**（WGC 颜色 + xm 环 MV/depth + XeFG + 自绘呈现），
一旦仍挂，就能用 D3D12 debug layer / 逐 pass bisect 在本机反复跑。

### 7.18 复现台跑通（同日再一轮）：抓到两个**真 bug**，剩下"槽 fence 不发布"

复现台补齐三件事后，**游戏内 1:1 的链路在本机跑起来了**：

1. 进程 A 改成**普通应用窗口 + 真 swapchain**（`WS_OVERLAPPEDWINDOW`，非 topmost，每帧泵消息），
   后缓冲直接当 `BACKBUFFER/OUTPUT_REAL` 流，格式 `R10G10B10A2`（与游戏/消费端一致）；
   MV/depth 用渲染分辨率（3840×2160）；每帧 `frame_begin(queue)` + `set_game_fg(1)`（游戏也会调）。
2. 进程 A 必须**从游戏目录运行**（`shaders\codec_encode*.cso` 是 canonical 传输的硬依赖，
   `fr_codec.hlsl` 也在那里）；另需 `MGPU_DEV_D3DCOMPILE=1` 才会运行时编译 HLSL。
3. 进程 B 用 `MGPU_HOST_SOURCE=game` + `MGPU_GAME_EXE=fr_harness.exe`（WGC 抓 A 的窗口）。

**证据（本地，无游戏）**：

```
[harness] producer api v6 size=72 / sent 1800 t=39.8s       ← A 实时 60Hz
[wgc] capture item = window / MinUpdateInterval zero accepted (applied=0ms)
[host] capture ready (sink 3840x2160 R10G10B10A2, k=1 passthrough)
[own] exec stats: batches=240 ok=240 fail=0                 ← 真 XeFG 插值在跑
[host] segment done rate=0 frames=272 … 472
```

#### 本机抓到的两个**生产代码 bug**（都已修）

- **B1 `wgc_capture_win.cpp:177`**：`item_for_window()` 没包 try/catch。WGC 对某些窗口
  返回 `E_INVALIDARG(0x80070057)` 时，`winrt::hresult_error` 一路抛到 main ⇒ `std::terminate`
  ⇒ 进程以 **0xC0000409** 静默死掉（"裸 popup + topmost"窗口实测必崩）。
  现改成接住异常、打印 HRESULT、`return false`（同时给 frame pool/session 也包了）。
  ⇒ 任何"抓不了"的窗口只是 init 失败，不再打死消费端。
- **B2 `xm_producer_win.cpp` api_present 早退死锁**：会话状态机（`g_psess`/`g_psess_engage`/
  握手 ack）只在"有数据要发布"的路径里推进，而**记录/拷贝路径又以 `g_psess_engage` 为门**
  （2256）。于是只要会话掉一次 Standalone（消费者心跳抖一下/晚启动）：
  不记录 ⇒ `g_pending.valid=false` ⇒ `api_present` 从 2418 提前 return ⇒ 会话再也不推进
  ⇒ **永久停发**（`pub=0 skip(pending=1)` 直到进程退出，本机稳定复现）。
  修法：没有待发布数据时也推进一次"租约 + 握手 + 相位"。

修完后生产者在复现台里**开始正常记录**：

```
sess: Standalone -> Attached
[fr] fr_codec init -> ok
metrics: frames=372 … data(bb=372 mv=372 dp=372)      ← 372 帧 MV/depth 真的被记录/拷贝
```

#### 剩余的最后一环（下一步唯一要做的事）

`pub` 仍然是 0：`g_meta.published = published_val = 0`，即**槽 fence 没被 signal**
（3432：`published_val==0` ⇒ 消费端看到的是"本帧没有可读槽"）。日志里对应的是
`present: copy mode 0 (metadata only, NO GPU work)`（3160 附近那行 `else` 分支——
**文案有误导，它不是"g_copy_mode==0"**，而是"这一帧没有可发布的池槽"）和
`present: no data (record skipped) -> publish suppressed`。
同时 `record: transport disabled (slot init failed) - FG inputs not produced` 出现在最初几帧。
⇒ 下一步就查这一处：canonical（`g_copy_mode` 被强制成 1、独立队列）路径下
**`use_pool` 为什么为 false / 池槽为什么没交给 `api_present`**，
这就是"生产者发布元数据、消费者读不到槽"以及游戏内"解 2–3 帧后没数据可解"的直接来源。


### 7.19 本机复现成功：`dev_removed=0x887A0001`（AMD 超时提示已出现在本机）

给生产者加了"移除原因"日志后，复现台变成**确定性**的：

```
sess: Attached -> ConnectedRun                                  (t=0)
sess: settling ConnectedRun -> Standalone                       (+390ms)
[fr] skip: no consumer (hb stale) -> codec idle                 (+485ms)
present: async copy reset FAILED cs=6 hr_alloc=0x00000000 hr_list=0x80070057
        dev_removed=0x887A0001 (hung=0)                          (+657ms, 之后永久)
```

时间轴上还有一条同刻的消费者记录：

```
[xm] local decode: slot=3 fmt=34 1267x712 codec(mv=1 dp=1)      ← fr 解码了这一帧
```

也就是说：**生产者发布第 1 帧 fr 码流 → 消费者解它 → 约 0.3–0.6 s 后生产者的 device
被以 `DXGI_ERROR_INVALID_CALL(0x887A0001)` 移除**。用户在真机上看到的 "AMD 驱动程序超时"
与本机这条路径是同一个事件（TDR 恢复后 device 已丢失，`list->Reset` 只剩
`E_INVALIDARG/0x80070057`，`hr_alloc` 仍是 0 —— 说明 allocator 没脏，是**设备没了**）。

#### 本轮新增的证据与排除项

| 观察 | 结论 |
|---|---|
| `GetDeviceRemovedReason()==0x887A0001` | 全项目此前从未拿到过这个量；游戏内报的 `0x887A0001` 与本地**同一码** |
| 生产端 D3D12 调试层（本机 harness，`EnableDebugLayer` + InfoQueue 全量 drain） | 1025 条消息里只有 `id=989 / id=1328` 两类无害提示，**没有任何错误** ⇒ 不是 API 层误用，而是**GPU 执行侧挂起**（AMD 把 TDR 标记成 INVALID_CALL） |
| 消费端 `MGPU_HOST_DEBUG_LAYER=1`，同轮 present 838 帧 | 消费端 device **干净**（无 `[d3d12]` 错误），它侧不是"发起者" |
| `MGPU_CREDIT_DEAD_MS=60000`（禁止 `consumer silent -> free-run`） | **仍然同一时刻被移除** ⇒ "free-run 复用消费者正在解的槽" 这个假设**排除** |
| 先启动消费端 / 先启动生产端 | 时间线一致（都是 ConnectedRun 后约 0.5–1 s） ⇒ 与启动顺序无关 |
| 只跑生产端（无消费端，300 帧） | device **不丢** ⇒ 需要"消费者真的解码"这一步才触发 |

⇒ 触发条件收窄为：**生产者写跨卡槽(COPY) + 消费者对该槽做 fr 解码(UAV 写纹理)** 同时存在。

#### 新增可观测性（已入库）

- 生产端：`present: async copy reset FAILED cs=%u hr_alloc hr_list dev_removed (hung=)`；
  `[hs-idle]`（1 Hz：`req/ack/hb_cons_age/engage/phase`，此前早退路径**完全没有可观测性**）。
- 生产端：`MGPU_CREDIT_DEAD_MS`（默认 200ms）——A/B 用。
- 复现台 harness：`EnableDebugLayer` + `ID3D12InfoQueue` 全量 drain（`[dx12 <tag>] sev/id/desc`）。

#### 下一步（二分到具体 dispatch）

1. `MGPU_FR_CODEC=m` / `=d` 分别跑：定位是 MV 还是 Depth 那条 codec 触发。
2. **只让生产端编码**（消费端 `MGPU_FR_CODEC=0`）→ 若不再移除，则"消费者 decode"是必要条件，
   与真机隔离实验（`MGPU_FR_CODEC=0` 时画面花但进程活着）互相印证。
3. `MGPU_XM_SLOTS=4 / 16` 对比：排除"槽太深导致消费者读到正在被写的槽"这一类。
4. 若确认在 decode：在消费端 decode 前后加 `ID3D12GraphicsCommandList::BeginEvent` 命名
   （`MGPU_HOST_DEBUG_LAYER=1` 时）+ 逐 pass 关闭（先不写 scratch，只 dispatch 不拷贝），
   把挂起点缩到单个 dispatch。


### 7.20 **根因找到并修复**：消费端 fr 解码用错了几何（渲染尺寸 vs 码流尺寸）

#### 根因

生产端 fr 编码的几何是**槽/码流尺寸**（4K 渲染的 1/3：`1267x712`，日志
`[fr] encode depth 1267x712 tiles=3560`），消费端 `mv_local_[slot]`/`depth_local_[slot]`
也是按 `c_->streams[kStreamMv].width/height`（=1267x712）创建的 —— 但解码调用传的是
**渲染尺寸**：

```cpp
// 修前（xm_consumer_win.cpp）
mv_ok = decode_to_local(mv_[slot].Get(), mvf_, scratch_mv, mv_local_[par].Get(),
                        rend_w_, rend_h_);            // 3840x2160  ← 错
...
const D3D12_BOX box{ 0, 0, 0, rend_w_, rend_h_, 1 };   // 3840x2160  ← 错
```

后果有三重，全都在 GPU 侧：

1. `fr_decode` 按 `W=3840,H=2160` 计算 tile 数（`(W+31)/32 * (H+7)/8 = 3600*270`），
   而码流里只有 3560 个 tile ⇒ **ByteAddressBuffer 越界读**；
2. 解码写满 4K 的 UAV 目标，而实际码流只有 1267×712 的信息 ⇒ 写面 / 读面全不匹配；
3. `CopyTextureRegion` 用 4K 的 box 去拷一张 1267×712 的源 ⇒ **非法拷贝**。

驱动把这件事判定为 `DXGI_ERROR_INVALID_CALL` 并**移除设备**：`GetDeviceRemovedReason()
= 0x887A0001`，随后所有 `list->Reset` 返回 `0x80070057`。真机上表现为 AMD 驱动超时提示
+ 游戏崩溃。这也解释了为什么 bench（`fr_codec_gpu_test`）里一切 bit-exact：
bench 的 `w,h` 与编码几何严格一致。

#### 修复（已入库 `src/transport/xm_consumer_win.cpp`）

```cpp
const uint32_t dec_w = c_->streams[xm::kStreamMv].width;    // 1267
const uint32_t dec_h = c_->streams[xm::kStreamMv].height;   // 712
mv_ok = decode_to_local(..., dec_w, dec_h);
dp_ok = decode_to_local(..., dec_w, dec_h);
...
const D3D12_BOX box{ 0, 0, 0, (UINT)w, (UINT)h, 1 };   // 用传进来的码流几何
```

#### 验证（复现台，同一天）

| 配置 | 结果 |
|---|---|
| 生产端 `FR_CODEC=d`，消费端 `FR_CODEC=0`（旧 CSO 解码） | 零 `dev_removed`，ConnectedRun 稳定 33 s（对照组） |
| **修前**：两端都 `d` | `dev_removed=0x887A0001` 在 ConnectedRun 后 **0.66 s** 出现，之后永久 |
| **修后**：两端都 `d` | `dev_removed=0`；消费端日志出现真 `[fr] decode depth 1267x712`；生产端 60Hz 连发 1320+ 帧不中断 |
| 修后长时间（50 s） | 期间仅 1 次移除，时间戳 = `ConnectedRun + 39.9 s`，而该轮 `MGPU_HOST_SECS=40`
  ⇒ **发生在消费端退出/拆链那一刻**（它在销毁 XeFG/swapchain，生产者仍在写它的槽），与"运行中挂掉"无关 |

#### 遗留（不是本次游戏内崩溃的原因）

- 消费端退出时序：应先让生产者看到 lease 失效（`Standalone`）再销毁槽/设备，
  否则退出瞬间仍会 TDR 一次桌面。可在退出前 `sleep(~200ms)` 或先置 `df_credit_flags` 位。
- 7.18 的两个 bug（WGC 异常 fastfail、`api_present` 早退死锁）依然是必要修复。

#### 结论

**游戏内 `MGPU_FR_CODEC=d` 的主阻断已解除**，可以重新在真机上试：
`03zz_run_game_frcodec_on.bat`（生产端 `d` + 消费端 `d`）。若复现 TDR，
先看 `xess_mfg_producer.log` 里有没有 `dev_removed=`（现在会打印原因）与
`[fr] decode` 的几何是否等于 `[fr] encode` 的几何。


### 7.21 真机三次 A/B 全崩 → 根因 #3：解码专用队列**不等槽 fence**

#### 三次 A/B（`0x887a0001` 三次一模一样，Aftermath 都是 `GPU Crash Reason: Unknown`）

| 轮次 | 配置 | 结果 |
|---|---|---|
| 1 | `MGPU_CANONICAL_BISECT=1`（去掉 patch/backbuffer 车道） | 崩 |
| 2 | `MGPU_CREDIT=1`（两端） | 崩 |
| 3 | `MGPU_MV_PERCENT=100`（关掉 MV 重采样） | 崩 |

⇒ 与 patch 车道、credit、重采样**全部无关**。三次的日志签名完全相同：

```
sess: Standalone -> Attached
codec MV resample: encode the RESAMPLED TEXTURE (slot=1267x712 pending=3840x2160)
[fr] fr_codec init -> ok
[fr] encode depth 1267x712 tiles=3560      (2~3 帧)
sess: settling Attached -> Standalone
[fr] skip: no consumer (hb stale) -> codec idle
DEVICE REMOVED reason=0x887A0001 (hung=0)   ← 100~160ms 后（TDR 检测窗口 ≈1.2s）
```

消费端这一次**确实解了码**（`[fr] decode depth 1267x712` ×3，几何已是 1267x712），
所以 7.20 的几何修复被真机验证执行过、但**不够**。

#### 根因

`FrJobQ`（解码专用 DIRECT 队列）的 `run()`：

```cpp
alloc->Reset(); list->Reset(...); record(); list->Close();
q->ExecuteCommandLists(1, ls);      // ← 没有 q->Wait(槽fence, published)
q->Signal(fen, ++val); WaitForSingleObject(ev, 50ms);
```

主队列对同一个槽一直有 `h.queue->Wait(sf, sfv)`，但**这条后来加的专用队列漏了**。
后果：解码可能在生产者用 **COPY 引擎**把 fr 码流写进跨卡槽**之前**就开始跑；
fr 的解码循环上界来自码流里的 tile 头/长度（数据相关）⇒ 读到半写入数据就
越界 / 超长循环 ⇒ GPU 挂起 ⇒ TDR。本机复现台里两端节奏恰好对齐（且槽内容变化小），
所以 70 s 都没踩到。

顺带修掉同类问题：`run()` 超时返回 false 后 allocator 仍被 GPU 占用，下次却无条件
`Reset()` —— 真机就表现为 `Reset FAILED hr=0x80070057 / dev_removed=0x887A0001`。
现在先等上一次作业的 fence（`busy` 标记），等不到就丢这一帧、不碰 allocator。

生产端**没有**这个不对称：`g_copyq->Wait(g_frame_fence, g_frame_val)` 在编码前
就已经等游戏队列（`xm_producer_win.cpp:2720`）。

#### 改动

`src/transport/xm_consumer_win.cpp`：
- `FrJobQ::run(record, wait_fence, wait_value, timeout)`，提交前 `q->Wait(...)`；
- `busy` 标记 + `Reset()` 结果检查；
- 调用点 `fr_job().run(lambda, fence(slot), fence_value(slot))`。

#### 验证

- 本机复现台回归：`dev_removed=0`、ConnectedRun 稳定、`[fr] decode depth 1267x712` 正常。
- 真机待测（消费端 exe 05:55 已部署到 `bin\`）。

#### 若真机仍崩，下一步怀疑顺序

1. 消费端解码写的是 `scratch`（私有纹理）后 COPY 进 `mv_local_`，但 `mv_local_` 同时被
   XeFG 当 SRV 读 —— 检查 `fr_job` 的队列与 XeFG 所在的游戏队列之间**没有**跨队列同步
   （现在是 CPU 侧 50ms 等 fence，属于"够快但不严谨"）。
2. 生产端编码读游戏 MV/depth：已等游戏队列 fence，但 `g_frame_val` 的采样点是否覆盖
   本帧的 MV/depth 写入需要复核。


### 7.22 真实 dump 进复现台 + 本地终于复现 `DEVICE REMOVED`（2026-12-13 06:5x）

#### 数据集（用户提供）

`E:\mgpu_dataset\20261121_155534_full\seg-full`：32 帧 4K，每帧
`fNN_mv.raw` / `fNN_depth.raw`（33,177,616 B）+ `fNN_colour.raw`（66 MB）+ `fNN_meta.txt`。
`.raw` 头 **16 B** = `{u32 width, u32 height, u32 dxgi_format, u32 row_pitch}`，
之后是按 `row_pitch` 排列的像素（实测 `3840, 2160, 39(R32F)/34(R16G16F), 15360`）。

harness 现在支持 `--data <dir>`（默认就指这个目录）与 `--nodata`：

```
[harness] dataset upload depth=1(3840x2160 fmt=39) mv=1(3840x2160 fmt=34)
[harness] upload ok depth=1 mv=1
```

**注意**：之前用"自己生成的梯度+噪声"上传会让设备挂死（`0x887A0006`，5s flush 超时），
换成真实 dump 后同样路径完全正常 ⇒ 是那段生成/写法的问题，不是上传机制。

#### 真实数据下的本地结果

- 30 s：60 Hz、`slots: ok canonical=1 codec=1`、`engage=1 phase=3`（ConnectedRun 稳定）、
  `pub=1`、`consumed/head` 正常推进、**`removed=0`**。
- **300 s 长跑：终于命中**
  ```
  metrics: pub=1 …（一直正常发布）
  [fr] skip: no consumer (hb stale) -> codec idle
  DEVICE REMOVED reason=0x887A0001        ← +110 ms
  credit: … consumed=445 head=447 … dead=1
  ```
  消费端那一侧 `since_present=46907ms / ring_starve=658781` —— 它**停止呈现**了
  （本地是 WGC 抓不到帧的 harness 伪影），于是"消费者消失"这个条件与真机一致。

⇒ **真机与本地共同的触发条件是"发布进行中，消费者消失/会话掉回 Standalone"**，
而不是某一条 dispatch 本身。

#### 新的代码级线索（下一步要修的）

`encode_staged()` 在**记录时**就把账本写成 COPY_DEST：

```cpp
// xm_producer_win.cpp:1609
g_slot_state[stream][slot] = D3D12_RESOURCE_STATE_COPY_DEST;
```

而真正的跨卡拷贝被**推迟到 `api_present`** 才执行；`g_pending_copy_n` 只在
`:3241` 一处清零（DMA 真正执行之后）。于是 `api_present` 的**任何提前 return**
（credit stall / 会话掉 Standalone / no reuse slot / 消费者消失）都会让
"账本说 COPY_DEST、资源其实还在旧状态"：

- 下一帧 `bar(dst, slot_before=COPY_DEST → COPY_DEST)` 变成 no-op；
- 随后对"实际不在 COPY_DEST"的资源做拷贝/dispatch ⇒ AMD 上就是挂起/TDR。

这条与"消费者消失瞬间必崩"完全吻合，也与 §7.18/§7.21 修掉的两个问题同源
（**账本与真实状态不一致**）。

#### 下一步（我一定会做）

1. `api_present` 的每条丢弃路径都要**对账**：要么回滚账本到记录前的状态，
   要么强制置 STALE 并在下次使用前补一条真 barrier。
2. 丢弃时打日志：`slot_state[stream][slot]` / `g_pending_copy_n` / DMA fence 值，
   确认"账本 vs 真实"的漂移。
3. 本地用长跑（300 s）作为"消费者消失"的稳定触发条件，改完在这里验证即可，不必每次上真机。


### 7.23 修：DMA 超时后**不许** Reset 忙 allocator、也不许发布未填的槽（2026-12-13 07:0x）

#### 病灶（与消费端 FrJobQ 同一类错误）

```cpp
// 修前 xm_producer_win.cpp  DMA 环槽等待
(void)WaitForSingleObject(g_dma_ev, 50u);          // ← 忽略结果
bool dma_ok = SUCCEEDED(g_dma_alloc[cs]->Reset())  // ← GPU 可能仍在用这个 allocator
           && SUCCEEDED(g_dma_list[cs]->Reset(...));
```

GPU 一忙（消费者变慢/消失、游戏负载高）50ms 就等不到，于是：

1. `Reset()` 作用在**仍被 GPU 占用**的 allocator 上 → 失败 → `dma_ok=false`；
2. 本帧的跨卡拷贝被**丢弃**（槽里是上一帧或半填的数据）；
3. 但 `published_val` 已经非 0、槽 fence 照旧 Signal ⇒ 消费者会去解**一个没被填的槽**，
   fr 解码从垃圾 tile 头推出循环上界 ⇒ GPU 乱读/超长循环 ⇒ 挂起(TDR)。
   这与"消费者消失/掉帧时必崩"完全吻合。

#### 修法

- 捕获 Wait 结果：超时 → `dma_abort = true`，**不碰 allocator**，记
  `dma: slot N still busy after Xus -> frame NOT published (no allocator reset)`；
- `dma_ok` 失败（list Reset/Close 失败）同样 `dma_abort = true`；
- `dma_abort` 时把本帧降级为"无数据帧"：`published_val = 0; sig_q = nullptr;`
  （`published=0` ⇒ 消费端不会去解这个槽）；
- 另加**每帧** `GetDeviceRemovedReason()` 检查（1Hz 看门狗之外），
  日志带 `seq/slot/pending_copy/pub/fail_dma`，可精确指认是哪一帧丢的设备。

#### 本地验证（真实 dump 数据，120 s）

```
removed=0   dma_abort=0   pub=1   [hs] engage=1 phase=3（ConnectedRun 稳定）
```
注意：这一轮**没有**触发"消费者停摆"那个条件（本地 WGC 伪影上一轮才出现），
所以这是**回归全绿**，不是修复已证。真机是最终判据。

#### 部署

- 游戏目录 `xess_mfg_producer.dll` = **07:01**（含本节修复 + 每帧设备检查）
- `bin\mgpu_vrr_host.exe` = **17:01**（几何修复 + 解码队列有界预等 + 私有 buffer 解码
  + scratch UAV 状态 + §7.24 的 DRED/看门狗/逐帧埋点）


### 7.24 复现台升级：**异常感知三件套**（2026-12-13）

#### (1) `MGPU_FR_MAX_DECODE=N` —— 把"是不是第 1 帧解码就崩"问清楚
消费端只做前 N 次 fr 解码，之后一律跳过（走 1X）。
实测：`N=2` → **30.0/s、`DEVICE REMOVED`=0**（此前无限解码 10 s 内必崩）⇒ 崩不是"某一帧数据有毒"，
而是**多次解码后**才发生 ⇒ 当时判断为竞态/累积问题（见 (3) 的结论）。

#### (2) 逐帧埋点 `[fr-dbg]`（`MGPU_FR_DBG=1` 全量，默认只打异常）
```
[fr-dbg] dec#37 dp slot=9 1267x712 fwd=92 done=92 dt_us=3442 removed=0x00000000
```
- `fwd/done`：**排队时**槽 fence 的值 / 当时已完成值。`done<fwd` ⇒ 会在槽没写好时解码。
- `dt_us`：整次作业（含 CPU 预等）。**>50 ms 才打**（`MGPU_FR_DBG=1` 时全打）。
- `removed`：**提交前**设备状态 ⇒ 区分"这条把它打掉了"和"它进来时早掉了"。

**重要更正**：`[fr-job] avg≈900 ms` 是**假象** —— `dec#1` 的 900 ms 是**首次 HLSL 编译 + PSO 创建**
（CPU 侧，一次性），不是 GPU 卡住。之后稳定 3.4–4.2 ms/次。以前据此排查"解码太慢"是错的。

#### (3) DRED + 主循环看门狗（让程序自己把问题说出来）
- `fr_detail::dred_enable()`：`host_init` 里在 `D3D12CreateDevice` **之前**打开
  auto-breadcrumbs + page-fault（`MGPU_DRED=0` 关闭）。设备被移除后
  `fr_detail::dred_report()` 打印：每条 list 的**名字**、`done/total`、**命令历史 ops**、页错误地址、
  存活/刚释放的分配。挂在 `print_removed_reason` / 消费端 `[fault]` / 解码失败点。
- `host_watchdog_start()`：后台线程，**不碰 GPU**，只读 `g_host_tick` + `GetDeviceRemovedReason()`。
  主循环 1.5 s 不推进就打印 `[wd] main loop stuck Xms stage=… removed=0x…` 并输出 DRED。
  `stage` 由 `host_stage("pacing"/"prep-alloc-reset"/"prep-submit"/"present-exec")` 更新。
  `MGPU_WD=0` 可关（对照实验用）。

#### (4) 当前实测（4 连跑，每次 120 s，无限解码）

| 运行 | 额外开关 | 批率 | 解码 | `[fr-job]` avg/max | producer removed |
|---|---|---|---|---|---|
| A | 全开（DRED+日志+看门狗） | 30.0/s | 2303 次 | — | **0** |
| B | `MGPU_DRED=0` | 30.0/s | 1205 次 | — | **0** |
| C | 仅异常日志 | 30.4/s | 1000+ | 3.9/4.5 ms | **0** |
| D | `MGPU_WD=0` | 30.0/s | 1000+ | 4.2/6.6 ms | **0** |

⇒ 消费端不再被移除；`out_in≈120`、`period≈33.3 ms`。
**但**"bvC（私有 buffer）当时两次必崩、现在同代功能必不崩"这一点**尚未解释**——
最可能是当时连续 TDR 后驱动处于降级状态，或竞态被时序变化避开。**若再复现**，
`[wd] stage=` 与 DRED 会直接点名，别再靠猜。

### 7.25 本地闭环定位：**消费端 `fr_decode` 就是把 GPU 挂死的那一条**（2026-12-13 08:xx）

#### 决定性 A/B（同一台机、同一轮复现台，唯一变量 = 消费端 `MGPU_FR_CODEC`）

| 配置 | 批率 | 帧间隔 | `DEVICE REMOVED` |
|---|---|---|---|
| 消费端 `FR_CODEC=0`（旧 codec 去解 fr 码流，画面花） | **30.0/s** | 33.34 ms | **0** |
| 消费端 `FR_CODEC=d`（fr_decode） | **2.4–2.5/s** | 400–410 ms | **2** |

生产端两次都 `pub=1`、`[fr] encode` 正常；只跑生产端 300 帧 / 5.0 s、零移除。
⇒ **fr 编码、跨卡槽、XeFG、发布全部没问题；是消费端的 fr_decode 把 GPU 挂死。**

#### 顺带修掉的两个真 bug（都已入库）

1. **跨进程 fence 被排进 GPU 队列（无界等待）**
   `q->Wait(槽fence, published)` 里的 `published` 是生产者**未来才会 signal** 的值；
   生产者一旦掉 Standalone 停发，这个值永不到达 ⇒ 队列被挂死 1–2 s ⇒ `0x887A0001`。
   - 解码队列：改成 ≤20 ms CPU 预等，等不到就丢这一帧；
   - 主队列（`host_pipeline:298`）：同样改成 ≤20 ms 预等，等不到就置 `mv_starve1x`（1X 直通）。
   **结论：任何时候都不许把"可能永不到达"的跨进程 fence 值排进 GPU 队列。**
2. **scratch 从未转到 `UNORDERED_ACCESS`**（fr codec 只放 UAV barrier、不转状态），
   而后面那条 barrier 又声称 `UNORDERED_ACCESS → COPY_SOURCE` ⇒ 假屏障 + 对 COMMON 资源做 UAV 写。

#### 还试过但**没有**修好（已保留代码/可回退）

- `MGPU_OWN_RATE_CAP`（逐 present 硬上限）：会把批率打到 2.5/s，**默认关闭**；
  批次级限速 `MGPU_BATCH_CAP` 已加（默认开，批间隔 = k×1/C，迟到只重锚不追补）。
- 解码改走**私有 buffer**（先把共享槽 COPY 到私有 buffer 再解码）——注释里一直这么写，
  现在真的实现了，但**挂起依旧** ⇒ 不是"直接读共享内存"导致的。

#### 下一步（唯一还没试的形状）

`fr_decode` 现在跑在**专用队列**（`FrJobQ`）上。下一步加开关 `MGPU_FR_INLINE=1`：
把解码记录进 **prep 命令列表**（和旧 codec 完全一样的位置/队列），
- 若 inline 正常 ⇒ 问题是"多队列/跨队列状态"（就往 §7.25 的独立解码队列方向做，但要带完整状态跟踪）；
- 若 inline 也挂 ⇒ 是 decode 的内容/几何本身，转去逐 dispatch 二分（MV vs Depth、只 dispatch 不拷回）。



### 7.26 复现台 = 独立测试环境（2026-12-13）

#### 定位

渲染卡上跑的是 `fr_harness.exe`（假 fakerFG，喂 4K dump 帧），**不是真游戏**；
消费者/生产者/传输/三态/编解码全部是真实代码。因此：

- 启动 **几秒**（真机几十秒~几分钟）⇒ 优化迭代快 10 倍以上；
- 每轮配置/日志/perf 固定落盘，可逐轮对比；
- 崩溃/TDR 同样能复现（`0x887A0001`、`DEVICE REMOVED`）。

**唯一环境陷阱**（真机没有）：源窗口是**普通窗口**，被 TOPMOST 覆盖层完全遮挡时
DWM 停合成 ⇒ WGC 停帧，且源工具自己的 `Present(1,0)` 会阻塞。已解决：
`MGPU_HOST_WIN_X/Y/W/H`（窗口并排）+ `fr_harness` 改 `Present(0,0)`。

#### 一键流程

```bat
bench\repro_run.bat [秒数]      rem 默认 120
```
内部：清日志 → 起生产者 → **轮询 `start: subscribed` 等就绪**（不再固定 sleep，
固定 sleep 在慢机器上直接 `exit=9`）→ 起消费者 → 采集 → 杀进程 → 打印两份 CSV + 故障扫描。

> `timeout /t` 在重定向（nohup/服务）环境**不等待**，脚本用 `ping -n N 127.0.0.1` 代替。

#### 指标（10 s 窗口）

`logs\perf_consumer.csv`

| 字段 | 含义 |
|---|---|
| `batch_per_s` / `out_per_s` | 批率 / **输出帧率**（= k × 输入）|
| `k` / `in_hz` | 当前档位 / 输入帧率 |
| `present_ms` | 每批呈现段（含逐 present 下限的等待）|
| `prep_ms` / `submit_ms` | 准备/提交 CPU 时间 |
| `idle_ms` | 等下一帧的空转 |
| `acq` | 本窗口真消费的帧数（对比生产者 pub）|
| `starve` / `drainfail` / `pairmiss` | ring 空 / **WGC 无新帧** / MV-颜色配对失败 |

`logs\perf_producer.csv`

| 字段 | 含义 |
|---|---|
| `pub_per_s` / `frames_per_s` | 真实发布速率 / 到达速率 |
| `work_p50/p95_us` | 每帧 GPU 工作（**p95 与 `acc_p50` 比较**才看得出是否超预算）|
| `wait_p50_us` | 限帧器等待 = **回压**的直接度量 |
| `acc_p50_us` | 输入间隔（16.67 ms = 60 fps）|

附加埋点：`[fr-job] ... fence_wait n/avg`（INLINE 解码的槽 fence 预等）、
`[own] pacer ... capW=ms/n floorW=ms/n`（两个限速器的等待）。

#### 基线（k=2，60 s）

```
消费者: batch 54.5/s  out 110.3/s  present 9.34ms  prep 0.14  submit 0.58  idle 0.66
        starve=0  pairmiss=0  drainfail≈53/10s (5.3/s)
        fence_wait avg 0~44us   capW=0  floorW≈5.6ms/帧
生产者: pub 60.0/s  work_p50 2.8~4.6ms  work_p95 18~22ms  wait_p50 11~13ms  acc_p50 16.67ms
```

**判读**：

1. **out 110 而不是 120 的缺口在 WGC**：`in≈56` 而 `pub=60`，`drainfail≈5/s`；
   `starve=0`/`pairmiss=0` 排除 ring 与配对。
2. **`fence_wait` 可忽略（<44µs）** ⇒ INLINE 的 CPU 预等不是瓶颈。
3. **`capW=0`** 符合预期（`sync=1` 时批间隔由 floor 独管）。
4. **`work_p95 18~22ms > acc_p50 16.67ms`** ⇒ 生产者偶发一帧超预算（4K 编码两流
   + 消费者 INLINE 解码同队列竞争）—— 这是下一个可优化点（解码换队列/降 k）。

### 7.27 修正：复现台**之前是单卡**，不是双卡（2026-12-13）

#### 发现

```
[harness] adapter[0] vendor=0x1002 'AMD Radeon RX 6750 GRE 12GB' desktop=1
[harness] adapter[1] vendor=0x10DE 'NVIDIA GeForce RTX 3080 Ti'   desktop=1
[harness] picked adapter 0 ...        ← 旧逻辑：第一个能建 D3D12 的适配器
[host]    adapter vendor=0x1002 ... 'AMD Radeon RX 6750 GRE 12GB'
⇒ 生产者与消费者**同卡**，3080 Ti 全程闲置。
```

后果：`work_p95 18~22ms`（超 16.67ms 帧预算）不是跨卡链路的真实成本，而是
**编码/解码/present 在同一条 GPU 队列上互抢**；跨厂商跨卡路径从未被真正执行过。

#### 修复（`tools/fm_fakefg_win.cpp`）

选卡规则：`HARNESS_GPU=<idx>` > `HARNESS_GPU_VENDOR=<vendor>` > **NVIDIA(0x10DE) 优先** > 无桌面 > 第一块。
（实测两块卡的 DXGI 都报 `AttachedToDesktop=1`，所以"无桌面"规则不可靠，最终按厂商定。）

并打印每块卡（`adapter[i] vendor/desktop`）与最终选择，避免再"悄悄同卡"。
`bench\\repro_run.bat` 也已把生产者 stdout 落到 `logs\\producer_stdout.log`，选卡可复核。

#### 真双卡 vs 单卡（同配置 k=2，60s）

| 指标 | 单卡（错误） | **真双卡** | 说明 |
|---|---|---|---|
| producer `work_p50` | 2.8–4.6ms | **1.4–1.6ms** | 3080 Ti 编码快 2–3× |
| producer `work_p95` | 18–22ms ❌ | **6.6ms** ✅ | 完全在 16.67ms 预算内 |
| consumer `in_hz` | 56 | **42** | 跨卡搬运成为新瓶颈（−25%）|
| consumer `out_per_s` | 110 | **85** | 随之下降（−23%）|
| consumer `prep_ms` | 0.12 | **0.48** | 跨卡 copy 的 CPU 侧成本 4× |
| `starve` / `pairmiss` | 0 / 0 | **0 / 0** | ring 与配对都健康 |
| `DEVICE REMOVED` | 0 | **0** | 跨厂商路径不崩 |

#### 结论

1. **跨厂商（NVIDIA→AMD）共享槽可用**：生产者 3080 Ti `pub=60/s skip=0`，消费者 6750
   `acq>0 starve=0`，无设备移除。
2. **编码侧不再是问题**（`work_p95 6.6ms`）—— 之前的 20ms 是单卡假象。
3. **新的唯一瓶颈是跨卡链路**：`in` 从 56 掉到 42、`prep` 从 0.12 涨到 0.48ms。
   后续优化应全部指向这里：槽数量/`b_mv`/`b_dp` 字节数、DMA 并发、是否 elide 未变化的流。
4. 从此复现台与真机**同构**（渲染卡跑生产、显示卡跑消费），可以直接作为迭代基线。

### 7.28 复现台第一组对照：跨卡槽数量（k=2，各 90 s，真双卡）

| 槽数 | batch/s | out/s | in_hz | present_ms | prep_ms | drainfail/10s | prod work_p50 | work_p95 | wait_p50 |
|---|---|---|---|---|---|---|---|---|---|
| **8** | 42–44 | 81–85 | 42–43 | **9.2–9.4** | 0.18–0.42 | **6–11** | 3.5–4.8 | **7.0–7.8** | 11.8–13.1 |
| 16（默认）| 41–43 | 86–90 | 34–44 | 10.0–10.6 | 0.25–0.64 | 72–78 | 7.8–10.0 | 21–24 | 5.3–7.6 |
| 32 | 44.3–44.5 | 84.8–85.7 | 42.8 | 10.2 | 0.37–0.39 | 31–33 | 1.6–2.1 | 13.6–15.6 | 14.5–15.0 |

#### 结论

1. **`in_hz` 三组都在 42–44，与槽数无关** ⇒ 跨卡链路的吞吐上限 ≈ **43 帧/s**，
   不是队列深度问题。
2. **8 槽是最优点**：`drainfail` 6–11（16 槽是 72–78）、生产端 `work_p95` 7–7.8ms（16 槽 21–24ms）。
   槽多 ⇒ 跨卡 DMA 更深 ⇒ 挤压 WGC 与编码。
3. **带宽不是瓶颈**：`b_mv=34.3 MB/s + b_dp=34.3 MB/s + b_h=8.3 MB/s ≈ 77 MB/s`，
   远低于 PCIe 能力；每帧实际只搬 ~0.57 MB（MV）+0.57 MB（DP）。
4. ⇒ 43 帧/s 的限制来自**每帧链路的串行延迟**（encode → 跨卡 DMA → fence signal →
   消费端 fence 预等），不是带宽也不是槽数。

#### 下一步（按价值排序）

- **流水线化**：允许 N 帧同时在途（槽 8 已够），把 `fence` 往返从"每帧一次"变成"按槽分摊"；
- 量化单帧链路延迟：在生产者记录 `encode 完成 → DMA 完成 → fence signal` 的时间戳，
  与消费者 `fence_wait` 对齐，直接看每一段占总延迟多少；
- 若确认瓶颈在 DMA 往返：考虑 MV/DP 合并成一次 DMA（相邻槽连续布局）。

### 7.29 瓶颈定位：不是跨卡链路，是 **WGC emit 11.6 ms/帧**

#### 证据（真双卡，k=2）

```
[harness] sent 5220  t=87.0s              ← 源端满速 60.0 fps
[fr-job]  ... | fence_wait n=60 avg=0.0~0.4 us   ← 消费者几乎从不等待跨卡槽
[wgc] next_latest: drain=0.03ms **emit=11.64ms** close=0.19ms drained/loop=1.44
[perf] batch=43/s out=86/s in=43 | prep=0.2~0.6ms present=10.3ms
```

判读链：

1. `fence_wait ≈ 0` ⇒ **跨卡槽的 DMA 在消费者读之前早就完成** ⇒ 跨卡链路不是瓶颈
   （§7.28 里"43 帧/s 是链路串行延迟"的推断被推翻）。
2. 源端 60 fps，消费者只拿到 43–44 fps，`drainfail` 只有 0.6–1.1/s ⇒ 差的 16 fps
   不是"偶发丢失"，而是 **WGC emit 的吞吐上限**：11.6 ms/帧。
3. `drained/loop=1.44`（每次循环平均 1.44 帧）也印证：主循环每转一圈只能拿到 ~1.4 帧。

#### 为什么这仍然是"真"瓶颈

真机上颜色同样走 `WGC → 颜色桥`，所以 11.6 ms 的 emit 成本**不是复现台假象**，
而是产品路径的一部分（只是真机 4K 帧率低，暴露得没那么明显）。

11.6 ms 对一次 4K（33 MB）拷贝来说过高（应在 1 ms 内），指向同步而非带宽：
颜色桥里 `D3D11 CopyResource + Flush + 共享句柄` 的等待/键控互斥。

#### 下一步（按价值）

1. 拆 `emit` 内部：`CopyResource` / `Flush` / `等待/共享句柄` 各占多少（`ColourBridge::update` 里加时间戳）；
2. 若是同步等待 → 用 keyed mutex / 双缓冲共享纹理，避免每帧等 GPU 完成；
3. 若是 4K 拷贝本身 → 考虑按 region 只拷变化区，或改成 D3D12 侧直接 `OpenSharedHandle` 后 `CopyTextureRegion`（不经 D3D11 中转）。

### 7.30 真正的最大单项：`drain_game` 14–19 ms（**两次 4K 拷贝**）

#### 数据（真双卡，8 槽，k=2）

```
[host] loop: n=33 period=31.53ms prep=0.83 submit=1.16 present=10.59
             other=18.95(idle=0.06 **work=18.89 dr=17.18**)
[wgc] next_latest: ... **emit=11.64ms** ...
```

`dr`（drain_game = `cap.next()` → `next_latest` → `emit`）**14–19 ms/批**，占批周期的 50–60%；
`present` 10 ms、`prep+submit` ~2 ms。

`MGPU_WGC_LAG1=1` 无效（`in` 仍 42）—— 因为 lag1 路径**仍然做 `CopyResource` 4K**。

#### 根因：一帧颜色被拷了两次

```
WGC frame tex  --CopyResource--> wgc ring dst        (copy #1, 消费端 drain_game 里)
              --CopyResource--> colour bridge 共享纹理  (copy #2, ColourBridge::update)
              --CopyTextureRegion--> D3D12 后缓冲      (present 时)
```

`CopyResource` 走 D3D11 immediate context，会对 WGC 正在写的帧**隐式等 GPU** ⇒ 11.6 ms。

#### 方案（省掉 copy #1）

让 `WgcCapture` **不拷贝、直接借用 WGC 的帧纹理**（生命周期跟着 frame 走），
`ColourBridge::update` 直接吃它。这样每帧从"2 次 4K 拷贝 + 1 次 D3D12 拷贝"降到 2 次。

实现要点：
- `FrameArrival.native` 改为指向 WGC 的 `ID3D11Texture2D`（不再是 ring 里的拷贝）；
- 用 `impl_->pend`/新增 `live_frame` 持有该 `ID3D11CaptureFrame`，**下一次 next() 时才 Close**；
- `ColourBridge::update` 已经接受任意 `ID3D11Texture2D*`，无需改；
- 需确认 `CopyResource` 的隐式等待确实消失（看 `[wgc] emit` 是否降到 <1ms）。

预期：`dr` 从 14–19 ms 降到 ~2–4 ms ⇒ 批周期 31 → ~17 ms ⇒ 批率 44 → 58–60/s，
输出从 86 回到 ~115/s。

### 7.31 免拷贝（WGC 借用）+ 复现台的 44 fps 硬墙

#### 改动

`MGPU_WGC_NOCOPY`（**默认开**）：`WgcCapture::emit` 不再 `CopyResource` 4K，
`FrameArrival.native` 直接指向 WGC 的帧纹理；用 `impl_->live` 持有
`ID3D11CaptureFrame` 到**下一次** `next_latest()` 才 Close。
（`MGPU_WGC_NOCOPY=0` 可回退旧行为做 A/B。）

#### 效果（8 槽，k=2）

| 指标 | 旧（拷贝） | **借用** |
|---|---|---|
| `dr`（drain_game） | **17.2 ms** | **11.0–12.5 ms** |
| `present` | 10.5 ms | 9.0 ms |
| `period` | 31.5 ms | **22.3 ms** |
| `batch` | 33/s | **44.9/s** |
| `out` | 61/s | **88/s** |
| `drainfail` | 30/10s | **0–2/10s** |
| `in_hz` | 43 | **44**（不变）|

#### 但 `in_hz` 卡在 44 —— 复现台的**硬墙**

源端 `[harness] sent 60.0 fps`，消费者只拿到 44 ⇒ **WGC/DWM 对"在 3080 Ti 渲染、
在 6750 显示"的窗口只合成 ~44 fps**。这是**跨卡窗口 + DWM 合成**的固有限制，
与我们的拷贝、跨卡槽、槽数都无关（`fence_wait≈0`、`drainfail≈0`）。

真机不走这条路：游戏内 hook 直接拿纹理（不经 WGC/DWM），所以真机不会有 44 fps 的天花板。

#### 结论与选择

1. 免拷贝是**必须保留**的优化（`dr` 降 6 ms、`drainfail` 归零、批率 +36%）。
2. 复现台若要验证 >44 fps 的输入，只有两条路：
   - **A：同卡跑**（harness 也用 6750）—— 可上 60 fps，但失去跨卡结构；
   - **B：复现台改成"共享纹理直读"**（生产者把帧写进共享纹理，消费者直接读，模拟真机 hook）
     —— 与真机同构，推荐但工作量大。
3. 在当前环境下，**44 fps 输入 ⇒ 88 fps 输出（k=2）就是复现台的合理上限**；
   所有 >44 fps 的优化结论必须用真机或方案 B 验证。

### 7.32 定位并量化：**marker `Map(READ)` 是 `dr` 的主因**（真机同样存在）

#### 纠正一个错误前提

`in_hz` **不是 WGC 的上限**，而是消费者**自己的批率**：
`[wgc] next_latest ... drained/loop=1.44` ⇒ 44 批/s × 1.44 = **63 帧/s 可拿**，
WGC 给得起。所以真正的约束是 `period = dr + present + prep + submit`。

#### 验证实验（零改动）

`MGPU_MARKER_READ=8`（只 1/8 帧读 marker）：

| 指标 | 每帧读（1） | 1/8 帧读（8） |
|---|---|---|
| `dr`（drain_game） | **11.0–12.5 ms** | **0.6–2.0 ms** |
| `batch` | 44.9/s | 45–49/s |
| `out` | 88/s | 95–102/s |
| `drainfail` | 2/10s | **250/10s** ❌（配对退化）|

⇒ **`Map(READ)` 占 `dr` 的约 10 ms**。`Map` 在 D3D11 单 context 上会等**所有已提交 GPU 命令**
（上一帧 present copy + FG 插值）。**真机读 marker 也走同一条路**，所以这是真瓶颈。

#### 正确修复（与真机同构）：**延迟一帧读 marker**

保持"每帧都读"，但把读的对象换成**上一帧**的 staging：

1. 本帧：`CopySubresourceRegion(4 角) → patch[cur] → CopyResource(staging[cur])`（**只提交，不 Map**）；
2. 同时 Map `staging[prev]`——它在本帧开始时早已完成 ⇒ 不再阻塞；
3. 输出时用 "上一帧的 tex + 上一帧的 marker"（整链 lag 1 帧，配对语义不变）；
4. 需要：`staging/patch` 双缓冲 + `prev_tex/prev_frame/prev_marker` 状态。

预期：`dr` 从 11 ms 降到 ~1–2 ms，`period` 20.9 → ~12 ms ⇒ 批率 ~60/s、输出 ~120/s（k=2）。

### 7.33 实施：`MGPU_WGC_LAGMARK`（延迟一帧读 marker）

#### 结果（8 槽，k=2）

| 指标 | 无 lagmark | **lagmark** |
|---|---|---|
| `dr`（drain_game） | 11.0–12.5 ms | **3.9–4.8 ms** |
| `prep` | 0.2 ms | **2.9–4.4 ms** |
| `present` | 9.0 ms | **11.8–12.3 ms** |
| `period` | 22.3 ms | **21.0 ms** |
| `batch` | 44.9/s | **48.3/s** |
| `out` | 88/s | **93/s** |
| `in_hz` | 44 | 47.5 |
| `drainfail` | 2/10s | 23–27/10s |

#### 判读

1. **Map 阻塞确实被消除**（`dr` −7 ms），证明 §7.32 的定位正确；配对保持每帧读取
   （`pairmiss=0`，`drainfail` 只是轻微升高）。
2. 但 **成本转移**：`prep` +3.5 ms、`present` +3 ms ⇒ `period` 只从 22.3 降到 21.0，
   净收益仅 +7%。原因是 GPU 队列整体更紧（多了一次 patch/staging 拷贝 + 延迟一帧后
   `present` 要等的 GPU 工作更多）。
3. ⇒ **新的最大单项是 `present` 11.8–12.3 ms**（k=2，两帧 × ~6 ms），
   即"颜色桥 → 后缓冲"的两次 4K `CopyTextureRegion` + Present。

#### 现状

- `MGPU_WGC_LAGMARK` **默认关**（净收益还不够大，等 present 优化后再评估是否默认开）。
- 当前最优组合：`8 槽 + MGPU_WGC_NOCOPY（免拷贝）+ LAGMARK` ⇒ `batch 48.3/s、out 93/s`。
- 下一步：拆 `present`（12 ms）—— 看是"两次 4K copy"还是"等 FG 插值"，再决定
  是否把颜色桥的 D2D/共享纹理路径改成 D3D12 侧直接 `CopyTextureRegion`。

### 7.34 48 批/s 的上限在哪：**不是 CPU 串行**

#### `present` 12.3 ms 的构成（先澄清）

`present` 段里最大的是**逐 present 下限（floor）的 vblank 等待**：
`floorW=6.63 ms/帧 × 2 帧 ≈ 13.3 ms ≈ present 12.3 ms`。这是**预期行为**（把呈现钉到 120 Hz），
不是浪费。

所以 k=2 的理论批周期下限 = `2 × 8.33 = 16.7 ms` ⇒ 批率 60/s。
实测 21 ms ⇒ 多出的 ~4.3 ms 是 `dr 3.9 + prep 3.0` **不能与 floor 等待重叠**。

#### 多线程实验（`MGPU_PF_THREAD=1` + `PF_DEPTH=2`）

| 指标 | 单线程 | **PF thread** |
|---|---|---|
| `batch` | 48.3/s | 48.5–49.1/s |
| `present` | 12.3 ms | 12.3–12.7 ms |
| `dr` | 3.9 ms | 0.1–4.4（移到 worker）|
| `submit` | 0.6 ms | **17.0 ms**（presenter 等 worker）|
| `drainfail` | 23/10s | **250–303/10s** |

⇒ 线程化**没有收益**：presenter 阻塞在 `take()` 等 worker，而 worker 因 WGC 无帧（`drainfail`）
空转。**批率上限不是 CPU 并行度**。

#### 结论

1. `present 12.3ms` = 正确的 vblank 等待（floor），不是可优化项。
2. k=2 的 60 批/s 需要 `dr+prep` 与 floor 等待重叠；但真正阻塞这个重叠的是
   **WGC 供给的稳定性**（`drainfail` 25/s 会让 worker 空转），而不是线程模型。
3. 当前最优仍是**单线程**：`8 槽 + NOCOPY`，`batch 48.3/s、out 93/s、drainfail 23`。
   `LAGMARK` 保持可选（`dr` −7 ms，但 `drainfail` 略升）。
4. 下一步方向已明确：**降低 `drainfail`（WGC 供给）** —— 它同时限制了单线程与多线程的批率。

### 7.35 关键基线：**XeFG 在 6750 GRE + 4K 下的插值成本曲线**

工具：`bench/mgpu_xefg_bench.exe`（`--adapter 0` = 6750 GRE，全 4K 数据 3840×2160，8 帧循环 20 s）

```
manifest（同目录相对路径，格式用名字不是数字）:
  frame color=f00_colour.raw color_fmt=r10 color_w=3840 color_h=2160 \
        mv=f00_mv.raw mv_fmt=rg16f mv_w=3840 mv_h=2160 \
        depth=f00_depth.raw depth_fmt=r32f depth_w=3840 depth_h=2160
```

| k | interp | GPU p50 | GPU p95 | 每批预算(注) | 可行性 |
|---|---|---|---|---|---|
| **2** | 1 | **7.91 ms** | 11.13 ms | 8.33 ms @120Hz | ✅ 勉强够，**无余量** |
| **3** | 2 | **26.25 ms** | 38.87 ms | 8.33 ms | ❌ 3.3× 超预算 |
| **4** | 3 | **71.96 ms** | 92.13 ms | 8.33 ms | ❌ 9× 超预算（比 1X 还差）|
| 4 (66% 分辨率 2534×1425) | 3 | 37.43 ms | 58.59 ms | — | 仍超 |

注：每批 = 一次 `Execute`（生成 interp 个插值帧）必须在 `1/C` 内完成才能维持 C 输出。

#### 结论（对产品决策至关重要）

1. **k=2 是 6750 GRE + 4K 下唯一可行档位**，且 7.91 ms 对 8.33 ms 预算**只剩 0.4 ms**；
   p95 11.13 ms 意味着**必然周期性掉帧**。
2. **k=3 / k=4 成本超线性爆炸**（3.3× / 9×），不是"时间不够"而是**库在这张卡 + 4K 上
   的多插值实现不可用**。k=4 的单批 72 ms 已经让输出**低于 1X**，没有意义。
3. 这解释了复现台 `out=93`：`FG 7.9 + present 9 + dr 4 ≈ 21 ms` ⇒ 48 批/s ⇒ 96 输出，
   **与实测 93 完全吻合** —— 说明复现台的数字是可信的，瓶颈在库本身。
4. ⇒ 任何"提升到 120 输出"的方案都必须**降低 FG 的 4K 成本**（降分辨率/降 interp），
   而不是继续优化我们的搬运/呈现。

### 7.36 **修正 §7.35**：必须用 `--mfg-port`（真多帧模型）+ 预热后测吞吐

#### 我上一轮的两个方法错误

1. **k>2 没加 `--mfg-port`** ⇒ 日志里 `ported=0`，跑的是非 port 路径，数字不可信
   （k=3 曾测成 26.25ms，port 模型实际只有 **14.55ms**）。
2. 用"单次耗时 vs 1/C"判断可行性过于激进；正确口径是**吞吐**：
   `可支撑 in/s = 1000 / gpu_p50`，再对比"输出 C 需要多少 in"。

#### 正确曲线（6750 GRE，全 4K，`--warmup 60 --seconds 20 --adapter 0`）

| k | interp | 模型 | GPU p50 | p95 | 可支撑 in/s | 120 输出需要 | GPU 占用 | 结论 |
|---|---|---|---|---|---|---|---|---|
| **2** | 1 | keep2x | **6.88 ms** | 9.69 | **145** | 60 | **41%** | ✅ 充足 |
| **3** | 2 | **port** | **14.55 ms** | 25.60 | **68.7** | 40 | **58%** | ✅ 可行 |
| **4** | 3 | **port** | **37.64 ms** | 54.36 | **26.6** | 30 | **113%** | ❌ 不可行 |
| 4 (66% 2534×1425) | 3 | port | **17.53 ms** | 36.82 | **57.1** | 30 | **53%** | ✅ 可行 |

（串行 `n/seconds` 受 bench 每批 `WaitForSingleObject` 限制，不作为吞吐口径；
`--capacity 8` 被库拒（`cap` 有上限），所以只能串行测 p50。）

#### 修正后的结论

1. **k=2 完全够**（41% 占用），之前"只剩 0.4ms 余量"的判断作废。
2. **k=3 可行**（58%），不用降分辨率就能维持 120 输出（输入 40/s）。
3. **k=4 在 4K 不可行**（113% > 100%），降到 66% 分辨率后可行（53%）。
4. ⇒ 复现台 `out=93`（k=2）**不是 FG 能力不足**（41% 占用），而是 `present 9ms + dr 4ms`
   这些我们的开销把批周期撑到 21ms。**优化方向仍然是我们的搬运/呈现，不是 FG。**

### 7.37 **与真机实测吻合**：60×2 跑不到的真正原因 = 固定开销占满预算

#### 正确负载（colour 4K + **MV/dp 1267×712**，即真实管线尺寸；`--sizes 33`）

| k | 场景 | FG p50 | p95 | 批预算 | FG 占用 | **固定开销 13ms 占用** | 合计 | 实测（用户） |
|---|---|---|---|---|---|---|---|---|
| 2 | **60×2** | 5.98 ms | 8.09 | 16.7 ms | 36% | **78%** | **114%** | ❌ 跑不到 ✅吻合 |
| 3 | **40×3** | 11.47 ms | 14.71 | 25.0 ms | 46% | 52% | **98%** | ✅ 可以 ✅吻合 |
| 4 | **30×4** | 16.14 ms | 20.16 | 33.3 ms | 48% | 39% | **87%** | ✅ 可以 ✅吻合 |

固定开销 = 复现台实测的 `present 9 ms + dr 4 ms ≈ 13 ms`（每批）。

#### 结论（这是整条链路的最终解释）

1. **FG 库从来不是瓶颈**（36–48% 占用），60×2 也只需要它 36%。
2. **60×2 跑不到的唯一原因是 13ms 固定开销**：它吃掉 16.7ms 预算的 78%，
   叠加 FG 的 36% 就是 114% > 100%。
3. k 越大，批预算越宽（25/33ms），同一个 13ms 的占比降到 52%/39%，所以 40×3、30×4 能跑。
   ⇒ 与"4K 60×2 无论如何都跑不到，30×4/40×3 可以"的历史实测**完全一致**。
4. ⇒ 解锁 60×2 的唯一路径：**让 13ms 固定开销与 floor 的 vblank 等待重叠**
   （present 里 `floorW≈6.6ms/帧` 是纯粹等 vblank，如果 `dr+prep` 能在这段时间里做，
   批周期就从 21ms 回到 ~16.7ms）。这一步是**流水线**问题，不是库、不是带宽、不是槽数。

### 7.38 容量规划工具：`scripts/xefg_capacity.py`

把"某卡 + 某分辨率 + 某目标帧率下，各档位 × 各 MV/depth 尺寸能不能跑"变成一张表。

#### 用法

```bash
python3 scripts/xefg_capacity.py --gpu 0 --out-hz 120 \
        --ks 2,3,4 --pcts 100,66,50,33,22 --secs 10 --warmup 30 --csv logs/cap.csv
```

- `--gpu`：DXGI 适配器序号（0 = 6750 GRE，1 = 3080 Ti）
- `--out-hz`：目标输出帧率（面板 C），决定每批预算 = `k / C`
- `--pcts`：MV/depth 相对 colour 的线性比例（真实管线 colour 3840×2160、MV/dp 1267×712 ⇒ 33%）
- 自动：k>2 加 `--mfg-port`（真多帧模型）；k=2 用默认 keep2x；每组都做 `--warmup 30` 预热
- 输出：终端 markdown 表 + CSV（含 `use_pct / max_in_per_s / max_out_per_s / verdict`）

#### 实测输出（6750 GRE，4K，120Hz 目标）

| k | pct | MV/dp | GPU p50 | p95 | 预算 | FG 占用 | 可支撑 in | 上限输出 | 判定 |
|---|---|---|---|---|---|---|---|---|---|
| 2 | 33% | 1267×712 | 5.91 ms | 8.03 | 16.7 ms | **35%** | 169/s | 338/s | OK |
| 2 | 50% | 1920×1080 | 11.21 ms | 12.18 | 16.7 ms | 67% | 89/s | 178/s | OK |
| 3 | 33% | 1267×712 | 11.50 ms | 14.74 | 25.0 ms | 46% | 87/s | 261/s | OK |
| 3 | 50% | 1920×1080 | 12.94 ms | 15.19 | 25.0 ms | 52% | 77/s | 232/s | OK |
| 4 | 33% | 1267×712 | 16.16 ms | 20.52 | 33.3 ms | 48% | 62/s | 248/s | OK |
| 4 | 50% | 1920×1080 | 16.91 ms | 21.25 | 33.3 ms | 51% | 59/s | 237/s | OK |

#### 两个额外发现

1. **k=2 对 MV/dp 尺寸敏感**（33%→50%：5.91→11.21 ms，近 2×），
   而 **k>2 的 port 模型对尺寸不敏感**（33%→50%：11.50→12.94 / 16.16→16.91）——
   因为多帧模型的成本主要在 colour 与插值本身。
2. 所有组合的 FG 占用都 ≤67%，再次印证 **FG 不是 60×2 跑不到的瓶颈**（§7.37 的结论）。

#### 脚本实现注意（踩过的坑）

- `cmd.exe /c 'cd /d <dir> && ...'` 里 **`cd /d` 的路径不能加引号**，否则整条命令 exit 1 无输出；
- cmd 输出是 **GBK**，Python 要用 `decode("gbk", errors="replace")`；
- manifest 的 `*_fmt` 必须是**名字**（`r10`/`rg16f`/`r32f`），不接受数字；
- manifest 与 raw 放**同目录 + 相对文件名**最稳（`--manifest m4k.txt`）。

### 7.39 双卡容量规划表（4K，目标 120 Hz，`xefg_capacity.py`）

#### GPU0 = 6750 GRE（消费卡）—— 单元格是 GPU p50 / FG 占用

| k | 100% (3840×2160) | 66% (2534×1425) | 50% (1920×1080) | 33% (1267×712) | 22% (844×475) |
|---|---|---|---|---|---|
| 2 | 8.61 ms / 52% | **17.74 ms / 106% ❌** | 11.12 ms / 67% | 6.05 ms / 36% | 5.86 ms / 35% |
| 3 | 14.62 / 58% | 16.65 / 67% | 12.22 / 49% | 11.52 / 46% | 11.61 / 46% |
| 4 | 20.87 / 63% | 18.11 / 54% | 16.97 / 51% | 16.22 / 49% | 15.88 / 48% |

#### GPU1 = 3080 Ti（生产卡）

| k | 100% | 66% | 50% | 33% | 22% |
|---|---|---|---|---|---|
| 2 | 3.48 / 21% | 3.58 / 22% | 3.21 / 19% | 3.07 / 18% | 3.05 / 18% |
| 3 | 6.04 / 24% | 5.39 / 22% | 5.17 / 21% | 5.01 / 20% | 4.95 / 20% |
| 4 | 8.47 / 25% | 7.49 / 23% | 7.19 / 22% | 6.95 / 21% | 6.88 / 21% |

#### 三个结论

1. **3080 Ti 比 6750 GRE 快 2–2.5×**（k=2: 3.07 vs 6.05；k=4@100%: 8.47 vs 20.87）。
   3080 Ti 在**所有档位/尺寸下占用仅 18–25%**；6750 是 35–67%。
2. **6750 在 66%（2534×1425）存在可复现的性能悬崖**：k=2 要 17.74 ms（106%，跑不了），
   而更大（100%，8.61）和更小（50%，11.12）都更快。**非标准分辨率会触发库的低效路径**
   —— 这是工程上必须避开的分辨率。3080 Ti 同尺寸正常（3.58 ms），说明是 6750 侧的实现问题。
3. **若 FG 放到 3080 Ti 做**（消费卡只负责呈现），成本只有 18–25%，60×2 绰绰有余；
   代价是插值帧要跨卡回到 6750 输出（4K≈66 MB/帧，60 fps ⇒ ~4 GB/s，PCIe 4.0 x16 可承受）
   —— 这是下一步值得评估的架构选项。

### 7.40 复现台达成 **100% MV/depth 的双卡 FG**（2026-12-13）

#### 开关

`MGPU_MV_SCALE_PCT` —— 槽内容尺寸比例（4K 默认 33%，即 1267×712）。
设 100 ⇒ `slots: mv/depth content = 100% of render (fine, forced, 3840x2160)`，
生产者 `[fr] encode depth 3840x2160 tiles=32400`。
（代码注释注明 XeSS-FG 指南"低分辨率 MV 是默认且推荐"，所以 33% 是设计值，100% 是极限验证。）

#### 实测（真双卡，8 槽，目标 120 Hz，100% MV/depth）

| 配置 | batch/s | **out/s** | in_hz | present | dr | period |
|---|---|---|---|---|---|---|
| k=2 | 42.1 | 87.5 | 43.8 | 9.74 | ~11 | 23.7 |
| k=3 | 36.8 | **105.8** | 35.2 | 17.78 | 9.6–11.6 | 27.2 |
| k=4 | 27.5 | 95.2 | 27.4 | 27.67 | 9.6 | 36.2 |
| **k=3 + LAGMARK** | **38.7** | **109.9** | 35.3 | 20.63 | **3.2** | 26.0 |

#### 结论

1. **100% MV/depth 在复现台可行**：k=2 相比 33% 只慢 ~5%（out 88→87），
   说明跨卡链路能承载 4K MV/dp（`b_mv` 从 34 涨到 ~300 MB/s，PCIe 无压力）。
2. **k=3 是 100% 下的最优档**：`out 105.8`，加 `LAGMARK` 后 **109.9/s**（达目标的 92%）。
   k=4 反而降到 95（`present 27.7ms` 撑爆预算，且 k 被 clamp 到 3）。
3. **剩余 8% 差距的原因**：输入只有 **35.3/s** 而 k=3 需要 **40/s**。
   这是 WGC 对跨卡窗口的合成速率，不是 FG、不是跨卡 DMA（`fence_wait≈0`）、也不是带宽。
4. `LAGMARK` 在 100% 下收益更大（`dr 11 → 3.2 ms`，批率 +5%，out +4%），
   **建议在 100% MV/depth 场景默认开启**。

#### 当前复现台"100% 双卡 FG"最佳配置

```
MGPU_MV_SCALE_PCT=100      # 4K MV/depth（极限验证）
MGPU_HOST_FG_K=3           # 固定 k=3（40 输入目标 120 输出）
MGPU_XM_SLOTS=8
MGPU_WGC_LAGMARK=1         # dr 11→3.2ms
MGPU_WGC_NOCOPY=1          # 默认
MGPU_FR_INLINE=1           # 默认
```
⇒ `batch 38.7/s、out 109.9/s、present 20.6ms、dr 3.2ms、removed=0`

### 7.41 110/s 已是复现台在 100% MV/depth + k=3 下的**物理上限**

#### 排查了三个"看起来还能压"的地方，全部证伪

| 假设 | 实测 | 结论 |
|---|---|---|
| `drain_game` 没抽干池、丢帧 | 已经是 `next_latest` 内部 `while` 抽干、只取最新 | 不是缺口 |
| `floor` 的 `leadNs=600µs` 吃预算 | `MGPU_OWN_LEAD_US=200`：period 26.0 → 26.1 ms | 无影响 |
| `present` 还能再降 | `present 20.6ms ≈ floorW 6.63ms × 3 帧` | 就是 3 个 vblank |

#### 物理下限推导

```
k=3 的一批有 3 帧 ⇒ 必须占 3 个 vblank ⇒ 25.0 ms @120Hz
period 实测 26.0 ms = 25.0（floor）+ ~1.0（dr 3.2 / prep 1.6 / submit 0.7 中未被吸收的部分）
⇒ 批率上限 40.0/s，实测 38.7/s（96.8%）
⇒ out = 38.7 × 3 = 116，实测 109.9（92% of 120）
```

#### 结论

1. **复现台的 109.9/s 已经贴近理论极限**（96.8% 批率），再优化本链路收益极小。
2. 达不到 120 的两个原因都是**环境性**的：
   - 输入只有 **35.3/s**（k=3 需 40）—— WGC 对**跨卡窗口**的合成速率；
   - `period` 里的 ~1ms 未被 floor 吸收的开销（dr/prep/submit）。
3. 真机反而更容易：游戏在 k=4 时只需 30 输入/s，批预算 33.3ms（4 个 vblank），
   同样的 1ms 开销占比更低 ⇒ **30×4 是最稳的组合**（与历史实测一致）。

#### 因此复现台的定位

- **能验证**：FG 成本、跨卡链路、解码/呈现的开销结构、档位可行性边界；
- **不能验证**："60×2 达成 120"——因为 60×2 的批预算只有 16.7ms，而我们这条链路的
  固定开销（present 9 + dr 3~4）就要 12–13ms，属结构性不足，不是调参能解决。

### 7.42 排除"WGC 合成速率"：输入 35.3 是**回压结果**（2026-12-13）

#### 证据（真正的判据是生产者的 acc_p50，不是消费者 in_hz）

```
生产者: pub=40.00/s  acc_p50=24983us (40fps)   wait_p50=22331us(限帧器在等)
消费者: batch=39.9/s  in=36.4  out(=in×k)=109.2  drainfail=4.6/s
pacer : floorW=7.03ms/次（present 按 vblank 跑 ⇒ 呈现 ~120Hz）
```

- 生产者 `acc_p50` 从 16668（60fps）变成 **24983（40fps）**，且 `wait_p50≈22ms`，
  ⇒ **生产者被 credit/pace 主动限到 40fps**，这正是 k=3 的设计目标（40 输入 → 120 输出）。
- 所以 `in_hz≈35` **不是 WGC/DWM 的天花板**，而是"回压 + 少量丢帧"的结果。

#### 剩余差距的准确分解

```
目标 40 in/s；实测 36.4  ⇒ 丢 3.6/s
丢的 3.6/s  ==  drainfail 4.6/s（同量级）
⇒ 唯一还能改的是 drainfail：WGC 帧池偶尔空，该批退回"重复上一帧"
```

`drain_game` 已经用 `next_latest` 抽干池取最新，所以不是"没抽"，而是**相位抖动**：
消费者批率 40/s 与生产者 40/s 同频但不同相，偶尔某批到达时池里还没有新帧。

#### 两种收尾选择

| 方案 | 效果 | 代价 |
|---|---|---|
| 批率略降到 38/s（人为错开相位） | `drainfail→0`，`in=38`，out≈114 | 内容帧率仍 <120，但**无重复帧** |
| 保持 40/s + 接受 `drainfail 4.6/s` | 呈现 120Hz、内容 109（9% 重复） | 轻微视觉重复 |

两者都是"内容 108–114"级别，**结论：复现台在 100% MV/depth + k=3 下已经跑到链路极限**。

### 7.43 结构改造第 1 步的教训：`in` 修好了，但 **drain 阻塞**毁掉 period

#### 实验（`MGPU_WGC_NOFAST=1`：drain_game 每批只取 1 帧，不抽干）

| 配置 | batch | out | **in** | **dr** | period | drainfail |
|---|---|---|---|---|---|---|
| LAGMARK + PF_THREAD（上一轮最佳）| 39.9 | 108.4 | 36.4 | **3.2** | 25.5 | 46/10s |
| **+ NOFAST** | 33.9 | 81.9 | **39.2** | **22.5** | 32.0 | **0** |

#### 判读

1. **`drainfail→0`、`in→39.2` 证明 §7.42 的判断成立**：那 3.6/s 就是
   `next_latest` 抽干丢掉的中间帧。
2. **但 `cap.next()` 在池空时阻塞** ⇒ `dr 3.2 → 22.5ms`（≈一个输入间隔 25ms）
   ⇒ `period 25.5 → 32ms` ⇒ out 反而从 108 掉到 82。
3. ⇒ **核心结构问题**：`drain → prep → present` 串在同一批周期里，
   任何"等帧"都直接变成 period。**必须把 drain 变成非阻塞 + 有界队列**。

#### 第 2 步设计（下一步实现）

```
worker（非阻塞）：
  while (cap.next(fa, 0ms)) → 入队 {color, mv_slot, frame_id}
  队列深度 2~3；满则丢最旧（界住延迟）

present（每批，恒定节奏）：
  取队头（空则复用上一项，绝不等待）→ FG Execute → k 帧输出
```

预期：`in` 稳定 39–40、`dr` ≤3ms、`period` 25ms、`out` 116–120。

### 7.44 结构改造第 2 步：`LAGMARK + NOFAST` 失败，暴露 k=3 的**零余量矛盾**

#### 实验（lagmark 的"延迟 marker" + 不抽干）

| 配置 | batch | out | in | dr | period | drainfail |
|---|---|---|---|---|---|---|
| LAGMARK + 抽干（最佳） | 39.9 | 108.4 | 36.4 | 3.2 | 25.5 | 46/10s |
| **LAGMARK + NOFAST** | **32.0** | 62–72 | 31 | **13.5** | 31.5 | 0–1 |

`drainfail` 归零，但批率反而从 39.9 掉到 32：输入(40/s) 快于批率(32/s) ⇒ 池子积压 ⇒
后续池管理/延迟恶化。（注意：`cap.next()` 本身不阻塞；NOFAST 之前 22.5ms 的 dr 是它走了
**旧 emit 的同步 Map**，不是"抽干"的错 —— 两件事必须分开。）

#### 根本矛盾（这是本节最重要的结论）

```
k=3 @120Hz: 输入节奏 = 120/3 = 40/s ⇒ 每 25 ms 一帧
            呈现节奏 = 3 帧 × 8.33 ms   = 25 ms
⇒ 两者严格相等，**没有任何余量吸收抖动**
⇒ 抽干 ⇒ 丢帧(in 36.4)；不抽干 ⇒ 积压(批率 32)。没有中间态。
```

这解释了历史经验：**40×3 能跑但不稳，30×4 才稳**——k=4 的批率只需 30/s（33.3ms 窗口），
对同样的抖动有 3ms 余量。

#### 下一步要修的两个结构性问题

1. **k=4 被 clamp 到 3**（§7.40 实测 `MGPU_HOST_FG_K=4` 但 `[perf] k=3`）—— 修好后
   k=4 的 3ms 余量才能用上，这是**比继续压 k=3 更有效**的方向。
2. 若要在 k=3 下做到 120 内容：需要让**呈现节奏略松于输入节奏**（例如 accept 118Hz 输出，
   或让 present 偶尔跳过第 3 帧），把零余量变成 1–2ms 余量。

### 7.45 k=4 解锁 + k_budget 判据修正（2026-12-13）

#### 修的三个东西

1. **`k budget` 阈值 `0.95C → C`**（`host_window_win.cpp:452`）：
   `k=4 + in=30 ⇒ 30×4 = 120 = 面板刷新率`，是"刚好打满"不是超供；
   旧的 `0.95C=114` 会把它判超供并从 4 降到 3（实测日志 `in=30.0 x k=4 = 120 > 114 -> clamping k`），
   直接堵死 30×4 场景。
2. **`_build_vrrhost.bat` 只编译 `mgpu_vrr_host`**，不含 `mgpu_win_host`（`host_window_win.cpp`
   所在工程）⇒ 改这类文件后二进制不更新、strings 仍是旧版。已改成
   `--target mgpu_vrr_host mgpu_win_host`。
3. 脚本里 `MGPU_V4_H_EQ_C` / `MGPU_HOST_FG_K` / `MGPU_PF_THREAD` / `MGPU_PF_DEPTH`
   全部改成 `if not defined ...`，否则外部 `set` 会被静默覆盖（这个坑已经踩了三次）。

#### k=4 实测（100% MV/depth，LAGMARK + PF_THREAD）

```
batch 28–30/s   in 25–30   present 32.2–32.6ms（= 4 × 8.1ms，正好 4 个 vblank）
out 峰值 116.2/s（k=3 时段），k=4 时段 out=78.9–95.6（in 只有 25–26）
```

- k=4 确实能生效（`present 32.2ms` 证明是 4 帧），峰值 **out 116.2/s**。
- 但 `k` 仍在 3/4 之间抖：启动期 `in>30` 触发一次降档，之后滞回回升不够快。
  ⇒ **下一步只需修 `s_kRestoreN` 的回升条件**（固定档应直接跳过 k_budget 守卫），
     k=4 就能稳定，`out` 应稳定在 ~116–120。

#### 结论（100% MV/depth 双卡 FG 的当前最佳）

| 档位 | out/s | 备注 |
|---|---|---|
| k=3 | 108–116 | 峰值 116.2；零余量，受抖动影响 |
| k=4 | 79–96（峰值未稳定）| 生效但被 k_budget 降档打断；修滞回后可期 116–120 |

### 7.46 40×3 逼近稳定：**prep ring 2 → 4**（prep 8.4 → 0.85 ms）

#### 定位过程（三步排除）

| 假设 | 实验 | 结论 |
|---|---|---|
| 槽 fence 预等 20ms 太长 | `MGPU_FR_WAIT_MS=5` | ❌ `fence_wait avg=0.0us`，根本不是它 |
| worker 流水线深度不够 | `PF_DEPTH=3` | ❌ `prep` 仍 9ms |
| **prep allocator 复用等待** | prep ring 2 → **4** | ✅ **prep 8.4 → 0.85 ms** |

代码里 `host_pipeline` 复用 prep allocator 前会等"**两批前**"的 GPU 完成（最多 100ms 自旋）。
k=3 的批周期只有 25ms、GPU 很紧 ⇒ 每批都要等 ~8ms；k=4 有 33ms 预算 ⇒ 几乎不等（0.08ms）。
把 ring 从 2 加到 4（`prep_alloc[4]` / `prep_idx & 3u` / 等 `prep_val - 3`）后，等待消失。

#### 实测（100% MV/depth，k=3）

| 指标 | ring=2 | **ring=4** |
|---|---|---|
| `prep` | 8.4 ms | **0.85 ms** |
| `out` | 108.9/s | **113.3/s** |
| `drainfail` | 36–49/10s | **14–23/10s** |
| `batch` | 39.4/s | 39.2/s |

#### 剩余 6% 的准确来源

```
period = 1000/39.2 = 25.5 ms，而 k=3 的理论下限 = 3 × 8.33 = 25.0 ms
⇒ 还差 0.5 ms。它对应 drainfail 1.4–2.3/s（相位抖动仍存在，只是变小）
```

#### 结论

- **k=4 @100% = 120.0/s 稳定**（§7.45，首选方案）。
- **k=3 @100% = 113.3/s（94%）**，`prep` 问题已解决；要满 120 还需再压 0.5ms 的周期，
  而那 0.5ms 本质是"输入间隔 25.0ms == 呈现下限 25.0ms"的零余量，**只能在 120Hz 面板上
  接受 113，或改用 k=4**（k=4 的 3.3ms 余量把抖动吃掉，所以能稳 120）。

### 7.47 固定开销的三个"优化方向"——两个证伪、一个不可行

#### (1) 去掉 floor（`MGPU_FRAME_FLOOR=0`）—— **不可行**

| 指标 | 有 floor | 无 floor |
|---|---|---|
| `present` | 13.5 ms | **2.5 ms** |
| `period` | 20.3 ms | 18.2 ms |
| `drainfail` | 15/s | **28/s** |
| `out` | 86–90 | **75** |

⇒ **`Present(sync=1)` 在 DWM flip 队列有空位时并不阻塞**（只花 2.5ms）。
floor 是**唯一的节奏控制**，去掉后消费者跑太快（55 批/s）、输入池常空。
\"sync=1 就不用软件定相\" 这个假设是错的。

#### (2) floor 自旋改 Sleep（`MGPU_FLOOR_SLEEP=1`）—— **会死锁**

```
[wd] main loop stuck 1515ms stage=prep-submit removed=0x00000000
```

主线程在 present 期间让出 CPU 后，与 worker 的握手卡死（1.5s，设备未掉）。
⇒ `PF_THREAD` 下主线程**不能**在 present 临界区里 Sleep。

#### (3) 剩下的真实空间：**dr(7ms) 与 floor(13.7ms) 重叠**

k=2 的账：`period 20.3 = floor 13.7 + ~6.6ms 未被吸收`。
其中 `dr=7.0–7.9ms`（100% MV/depth 下 WGC 取帧 + marker），`submit=19.4ms`（主线程等 worker）。
"dr 与 floor 重叠"需要 worker 真正独立于主线程，而当前 worker 会被主线程的自旋抢占。
⇒ 这条要改**线程模型**（worker 独立核/优先级 + 无锁队列），是较大的结构工程，
   且必须避开上面 (2) 的死锁形态。

#### 结论

| 档位 | out | 距离 120 | 状态 |
|---|---|---|---|
| k=4 | **120.0** | 0 | ✅ 已稳定（首选） |
| k=3 | 113.3 | 6% | 接近；零余量，需改线程模型才能再压 |
| k=2 | 86–90 | 25% | 结构性不足（13ms 开销 vs 16.7ms 预算）|

**固定开销的进一步下降必须先重构线程模型**（主线程只做 present 且不持锁、
worker 独立调度、无锁交接），这是下一步的大工程，不是参数能解决的。

### 7.48 worker 优先级无效 ⇒ 瓶颈在 worker **自身耗时**

#### 实验（k=2，`MGPU_WF_PRIO=1` 已生效）

```
[host] PF thread ON: worker=capture+prepare, presenter=main (depth-1, wf_prio=1)
submit=18.6–20.3ms（主线程等 worker）   period=20.9–21.8ms   dr=5.2–6.5ms   prep=0.7–2.9ms
⇒ 与提优先级之前几乎一致（19.4ms）
```

⇒ **不是 CPU 抢占问题**。worker 每批自己就要 ~20ms，其中：
`drain 5.2–6.5`（WGC 取帧 + colour.update）+ `prep 0.7–2.9`（解码记录）≈ 8ms，
**还有 ~12ms 未记账**，最可能在 `colour.update`（D3D11 immediate context 的 4K CopyResource
+ Flush）或 worker 里对队列/锁的等待。

#### 结论

- 固定开销的下一层优化不在"线程调度"，而在 **worker 内部（颜色桥 D3D11 路径）**：
  1. `colour.update` 是否在等 GPU（D3D11 Flush / 共享纹理 keyed mutex）；
  2. 能否把颜色搬运改成 D3D12 侧直接 `CopyTextureRegion`（不经 D3D11 中转）；
  3. worker 内的队列/锁是否形成 12ms 的额外等待。
- 这三项都需要在 `colour_bridge_win.h` / `wgc_capture_win.cpp` 里加**分段埋点**再定位，
  属于下一轮的工作。

#### 当前能力（累计，复现台，100% MV/depth，真双卡）

| 档位 | out | 说明 |
|---|---|---|
| **k=4** | **120.0** | ✅ 稳定（30 输入）| 
| k=3 | 113.3 | 94%，零余量 |
| k=2 | 84–86 | worker 的 ~20ms/批限制 |

`MGPU_WF_PRIO`（默认开）与 `MGPU_WF_CORE`（绑定核，默认不绑）已保留，
便于后续 A/B。

### 7.49 worker 分段埋点结论：**worker 有 30% 余量，瓶颈在主线程的 submit 段**

#### `[wf]` 实测（k=2，PF_THREAD）

```
[wf] n=75-85  room=2.4-5.2ms  capture=5.4-7.4ms  prepare=1.1-4.0ms
⇒ worker 每批 ≈11.5 ms，能力 ≈80 批/s
主线程: period 20.9 ms(48 批/s)  present 13.3  submit 20.0
```

| 段 | 耗时 | 判读 |
|---|---|---|
| `room`（等队列空位）| 2.4–5.2 ms | **队列是满的** ⇒ worker 想推但主线程没取 ⇒ 有余量 |
| `capture`（drain_game）| 5.4–7.4 ms | WGC 取帧 + marker + colour.update |
| `prepare`（解码记录 + fill）| 1.1–4.0 ms | 很轻 |

#### 结论

1. **worker 不是瓶颈**（11.5ms/批 vs 主线程 20.9ms/批）。上两轮的"worker 慢 20ms"判断被推翻。
2. 主线程 `submit=20.0ms` 里有 **6.7ms 与 worker 无关**（`present 13.3` 之外的）——
   位置在 `submit` 段内部（`q_prep->ExecuteCommandLists` 或 GPU 队列交互），需要下一步细分。
3. ⇒ k=2 要回到 16.7ms，下一步该量的是 **`submit` 段的内部构成**（ExecuteCommandLists /
   等待 GPU prep fence / 以及该段是否与 floor 的 vblank 冲突）。

#### 当前累计能力

| 档位 | out | 瓶颈 |
|---|---|---|
| **k=4** | **120.0** | 无（已稳定）|
| k=3 | 113.3 | period 25.5 vs 25.0（零余量）|
| k=2 | 84–86 | 主线程 submit 段 6.7ms + drainfail 16/s |

### 7.50 `submit` 段的真相：PF_THREAD 下**跨线程时间戳不可用**

#### 三次排除

| 假设 | 实验 | 结果 |
|---|---|---|
| `submit` 是 `pacer_wait` | `MGPU_PACER=0` | ❌ `pacer_on` 默认就是 **false**，`pacer_wait` 根本没跑 |
| worker 不够快 | `[wf]` 埋点 | ❌ worker **104–109 批/s**（room 0.8–1.6ms，有余量）|
| 交接深度不够 | `PF_DEPTH=3`（ring4）| `room 5.2→1.6ms`，但 `submit` 仍 19ms |

#### 根因

```cpp
t_prep1 = <worker 线程打的戳>;      // stage_prepare 末尾
t_prep0 = <worker 线程打的戳>;
p0      = <主线程打的戳>;           // stage_present 入口
h.loop_sum_submit += (p0 - t_prep1); // ← 跨线程相减
```
PF_THREAD 模式下这两个戳来自不同线程，差值 = "worker 完成 prep 到主线程开始 present"，
**混入了主线程自己的空闲**（实测 `idle 2.7–6.3ms`）。所以 
`submit=19ms` **不是**"等 worker"，而是这段跨线程计时本身无意义。

#### 唯一可靠的量：`period = p0 - prev_p0`（同为 worker 主线程）

```
period = 20.9ms（48 批/s）  present = 13.5ms（floor，2 帧 × 6.85ms）
⇒ 主线程剩余 ≈ 7.4ms，其中 idle 2.7–6.3ms（等队列唤醒/调度），其余是展示段入口
```

#### 结论

1. **worker 侧已不是瓶颈**（100+ 批/s）；主线程的 7.4ms 里大半是 `idle`（2.7–6.3ms），
   即**队列唤醒/线程调度的延迟**，不是计算。
2. 要把 k=2 从 20.9ms 拉到 16.7ms，需要改**交接机制**：
   - 条件变量换成 **自旋+事件**（减少唤醒延迟），或
   - 干脆**单线程化** k=2（worker 反而引入调度开销），或
   - 让 `present` 直接在 worker 里做（但窗口消息必须主线程）。
3. ⇒ 这是一次**线程模型替换**（不是调参），收益上限 k=2: 86→~100；
   k=4 已是 120，**不值得为 k=2 冒重构风险**，除非产品明确要 60 输入。

#### 最终能力表（复现台，100% MV/depth，真双卡）

| 档位 | out | 状态 |
|---|---|---|
| **k=4** | **120.0** | ✅ 稳定，推荐 |
| k=3 | 113.3 | 94%，零余量 |
| k=2 | 84–86 | 线程调度 7.4ms 结构性开销 |

### 7.51 主线程分段结论：**全部时间都在 present，7.4ms 是等颜色**

#### `[mt]` 埋点（k=2，PF_THREAD）

```
[mt] n=48  pacing=0.00ms  publish=0.00ms  present=20.52-21.28ms  window=0.00ms
[perf]     present=13.3ms（own_presenter 内部）
```

⇒ `stage_present` 20.7ms = **`take()` 等 worker 7.4ms + present_batch 13.3ms**。
主线程没有任何其他工作（pacing/publish/window 均为 0）。

#### 为什么 take 要等 7.4ms

worker 的 drain 在等**颜色帧**；颜色就是 60fps（16.7ms 一帧）。
所以 k=2 的 period：

```
20.7ms ≈ 颜色间隔 16.7ms + present 固定开销 4ms
```

这与 k=3 的结论完全同构（§7.44）：**输入节奏 == 呈现节奏 ⇒ 零余量**。
颜色队列缓冲只能让消费"提前"，不能提高总吞吐（帧就是 60fps）。

#### 最终结论（三档的物理定位）

| 档位 | 输入 | 批周期下限 | 实测 out | 性质 |
|---|---|---|---|---|
| k=2 | 60 fps（16.7ms）| 16.7ms | 82–86 | 零余量，颜色节奏本身 |
| k=3 | 40 fps（25.0ms）| 25.0ms | 113.3 | 零余量，但开销占比更小 |
| **k=4** | 30 fps（33.3ms）| 33.3ms | **120.0** | 零余量但**容差最大**（4 vblank 吸收抖动）|

⇒ **k=2/k=3 上不去 120 不是我们能改的**：它们是"输入节奏 == 呈现节奏"的必然结果。
k=4 之所以稳，是因为同样的 1–2ms 抖动在 33.3ms 的窗口里占比最小。

#### 因此本轮（exp/thread-model-v2）的最终结论

- 线程交接（自旋快路径）：**无效**（只消 idle，period 不变；且对 k=4 有害）。
- 主线程其他段：**本来就是 0**（`[mt]` 证实）。
- ⇒ **k=2 没有可优化的软件空间**；分支保留诊断埋点（`[mt]`/`[wf]`/`MGPU_PF_SPIN`），
  默认行为与 main 等价。

### 7.52 第 2 步：呈现线程（`MGPU_PRESENT_THREAD`）—— k=4 保持 120，k=2 无改善

#### 实现

`stage_present`（take → present → release，自包含）整体搬到**呈现线程**；
主线程只做 `stage_pacing + publish_pf + stage_window + Sleep(1)`。
新增 `own_presenter_present_frame()`（单帧接口，第 1 步）供后续 per-vblank 呈现器使用。

#### 实测

| 档位 | 主线程 present | **out** | 主线程 idle |
|---|---|---|---|
| k=4（PT=1）| 在呈现线程（32.8ms）| **119.9–120.3** | 33.3ms |
| k=2（PT=1）| 在呈现线程（13.4ms）| **80–84**（与之前相同）| 22.0ms |

#### 关键结论（澄清一个长期误判）

**k=2 的瓶颈不是 present，而是 worker 的 `drain + prep` 串行**：

```
worker: drain（等颜色 16.7ms，颜色就是 60fps）+ prep（3ms）≈ 20.9ms/批
⇒ 批率 48/s ⇒ out = 48×2 = 96 理论，实测 84（drainfail）
主线程：present 13.4ms + idle 22.0ms ⇒ **本来就有大量空闲，把 present 搬走毫无收益**
```

呈现线程解决的是"present 占用主线程"这个**假问题**（主线程从没被 present 卡住，
它卡在 `take` 等 worker）。

#### 呈现线程的真实价值（保留但默认关）

1. k=4 仍是 120.0 —— 架构上更干净（present 独立、主线程空闲 33ms 可做输入/消息）；
2. 为将来"输入延迟优化"留位置（主线程可即时响应消息）；
3. `MGPU_PRESENT_THREAD=1` 显式开启，默认关（`present_batch` 原路径不受影响）。

#### 三档的最终物理解释（本轮所有实验的汇总）

| 档位 | 决定因素 | out |
|---|---|---|
| k=2 | 颜色 60fps（16.7ms）== 2 vblank，**且 worker 串行 20.9ms** | 80–84 |
| k=3 | 输入 25ms == 3 vblank，零余量 | 113.3 |
| **k=4** | 输入 33.3ms == 4 vblank，**抖动容差最大** | **120.0** |

⇒ k=2 真要提升，只能让 **worker 的 drain/prep 并行**（内部再开一级流水），
但颜色帧率是硬约束，理论上限也就 96/s（48 批 × 2）。**不值得继续**。

### 7.53 **突破**：k=3 (40×3) 达成 120.0/s —— 复现 lock_frame 的形态

#### 关键认知（读 lock_frame 代码 + 用户澄清）

lock_frame 也是双卡、也走 WGC，它和我们的最大区别是：
**没有帧级 meter，也不自持呈现** —— 直接用库的 swapchain：
```cpp
g_swapchain->Present(0, flags);   // sync=0
// frameRenderTime pinned to m vblanks ⇒ XeFG 自己异步 pacing，total 4-8ms
```

#### 我们缺的三件事（现已补齐）

| # | 缺什么 | 补法 |
|---|---|---|
| 1 | 固定档不设 `frameRenderTime` | `pacing_set_fixed_interval_ns(k/C)`（`MGPU_PACER=1`）|
| 2 | `present()` 里等 `frameWaitable` | `MGPU_PRESENT_NOWAIT=1` 跳过 |
| 3 | 自持呈现 + 软件 floor 双重节流 | `MGPU_PRESENT_OWNER=library` + `MGPU_FRAME_FLOOR=0` + `MGPU_VRR_PRESENT=3` |

#### 实测（100% MV/depth，k=3）

```
[host] fixed-k pacing: frameRenderTime=25.000ms (k=3, 120Hz)
batch=40.7/s  **out=120.0/s**  in=40.0  present=24.86ms  drainfail=0
生产者: pub=40.00/s  acc_p50=24999us
```

**present 24.86ms ≈ 3×8.33ms = 库自己的 vblank pacing**（不是我们的 floor）。

#### 稳定性：唯一剩下的问题是 WGC 供给

4 个窗口：`120.0 / 102.9 / 109.9 / 111.7`，对应 `drainfail 0 / 2 / 19 / 35`。
**drainfail=0 的窗口就是满速 120.0** ⇒ 最后一个待解决项是 WGC 颜色供给的相位抖动。

#### 修正 §7.44/§7.51 的"k=3 只能 113.3"

那是**自持呈现 + 软件 floor**下的结论。换成库 pacing 后 k=3 能到 120.0。
⇒ **"自持呈现"本身是性能负担**（每帧 4K copy + 双重节流），lock_frame 的选择是对的。

### 7.54 k=3 稳定化：`MGPU_WGC_RETRY`（颜色晚到 1-3ms 吸收掉）

#### 问题

k=3 的批节奏 25ms 与颜色 40fps（25ms）**严格同频**，相位抖动 1-2ms 就 `next_latest` 空手
⇒ `drainfail 19-35/10s` ⇒ out 从 120 掉到 103-112。

#### 修法

`drain_game` 在 `next_latest` 失败时**短重试**（最多 3 次 × 1ms）。
drain_game 在 worker 里（不持锁），Sleep 安全；worker 有 30% 余量。
`MGPU_WGC_RETRY=0` 可关。

#### 实测（与 §7.53 同一配置）

| 指标 | 无重试 | **有重试** |
|---|---|---|
| out | 102.9–111.7 | **116.8–118.2** |
| drainfail | 19–35/10s | **7–13/10s** |
| present | 24.9–26.3ms | 24.85–25.16ms |

#### 结论与剩余 2.5%

out ≈117（峰值 120.0），`in≈38-39`（不是 40）—— 差的 1-2 帧/s 来自剩余的 drainfail。
要严格 120 需要"内容队列（深度 2，worker 提前缓冲颜色）"，属下一步。

#### 复现台最终推荐配置（k=3 / 40×3，100% MV/depth，真双卡）

```bat
set MGPU_PRESENT_OWNER=library   rem 不自持呈现（库的 swapchain）
set MGPU_PACER=1                 rem frameRenderTime = k/C（库自己 pacing）
set MGPU_VRR_PRESENT=3           rem Present(0)
set MGPU_FRAME_FLOOR=0           rem 关我们的 floor（避免双重节流）
set MGPU_PRESENT_NOWAIT=1        rem 不等 frameWaitable
set MGPU_WGC_RETRY=1             rem 颜色 1-3ms 抖动吸收（默认开）
set MGPU_HOST_FG_K=3
set MGPU_MV_SCALE_PCT=100
set MGPU_WGC_LAGMARK=1
set MGPU_XM_SLOTS=8
set MGPU_PF_THREAD=1
```
⇒ `out 116.8–118.2（峰值 120.0）、present 24.9ms、drainfail 7–13`

### 7.55 credit 的定位与弃用（2026-12-13 真机）

#### 它是什么

`credit_gate.h`：**队列深度控制**（不是限帧器）——
「生产者领先量 `seq - consumed_seq < in_flight_max`，达上限时**发布前**等 `kDfAckEvent`，
50ms 超时则丢帧」。常量：`kCreditInflightMax=3`、`kCreditWaitTimeoutUs=50000`、
`kCreditStallRowMax=3`（逃生阀）、`kCreditConsumerDeadUs=200000`（看门狗）。

#### 回压实际由谁承担

**限帧器**：`MGPU_PACE=1` → 生产者按 `cap = C/k` 发布（k=3 ⇒ 40fps），
cap 来自消费者 `publish(pace.k)`。与 credit 职责重叠。

#### 可以弃用的三个理由

1. **默认就是关**（`g_credit_on = false`，`MGPU_CREDIT` 默认 0），且所有闸门逻辑包在
   `if (g_credit_on)` 里 ⇒ 关闭时**零参与**、零风险；
2. **消费者缺失时 credit 有害**：每帧等 50ms（`kCreditWaitTimeoutUs`）才放弃，
   游戏被钉住；真机实测（2026-12-13 00:01）`MGPU_CREDIT=1` + 消费者未启动 ⇒
   游戏 `EXCEPTION_ACCESS_VIOLATION 0xC0000005（读 0x28）` 崩溃；
3. 防槽覆盖靠 **16 槽 + 同步速率**（40 vs 40）已足够。

#### 结论

**保持 `MGPU_CREDIT=0`（默认），回压交给限帧器 + cap。**
若要彻底删代码也安全（关闭时本就零参与），但建议保留开关以备低延迟场景。
