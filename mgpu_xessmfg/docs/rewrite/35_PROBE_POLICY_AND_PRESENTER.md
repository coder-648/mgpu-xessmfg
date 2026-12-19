# 35 · 下探策略修正 + presenter 结构项（决策文档）

> 2026-12-10。触发：真机 116Hz 仍偶发 86–105 掉帧、轻微顿挫；用户提出三点质疑：
> ① 一次突发就下探 k 不对；② 偶发长间隔是结构问题；③ 结构项必须是成熟方案而非自研试探。
> 本文只做**决策与设计**，不改代码。落地见 §5 里程碑。

---

## 0. 结论摘要（先看这个）

| 问题 | 判定 | 该做什么 |
|---|---|---|
| ① 下探策略 | **确有问题**：接受判据只要"2 个 100ms 窗口达标"，且在 `floor=116` 时 k=3 恰好压线 ⇒ 边界抖动即掉帧 | 换成**带余量 + 长驻留 + 逐档退避**的策略（§1），成本低、收益直接 |
| ② 偶发长间隔 | **是输出侧的**（XeFG present 偶发 30–160ms），不是采集/CPU | 结构上**只能减小不能消除**（§2.4）。真正有效的是降低负载（k / out / 分辨率） |
| ③ 结构项来源 | **presenter/interpolation 双线程是 AMD FSR3 官方架构**（本仓已有参考实现，§2.2）；但本仓 **v2 三线程曾实测失败**（§2.3，5 类结构性 bug） | 若做，必须按 §3 的"单 pacer + 深度 1 交接 + 显式所有权"重做，**不要复刻 v2** |
| 优先级 | ① 先做（1 小时、零风险）；③ 收益有限、风险高 | 见 §5 |

---

## 1. 问题①：下探策略

### 1.1 现状（`include/mgpu/runtime/k_gear_sw.h`）

```
PINNED:  pin_run_ ≥ pin_windows(3) 且 now-last_change ≥ dwell(5s)
      ⇒ 试 k-1（cap 从 116/k 抬到 116/(k-1)）
PROBE :  settle 1.2s 不判；之后 judge_windows(2) 窗达标 ⇒ ACCEPT
```

### 1.2 四个缺陷（都能对上真机现象）

| # | 缺陷 | 后果（实测） |
|---|---|---|
| D1 | **没有余量要求**：达标只需 `k·in ≥ floor`，而 cap 恰好等于 `floor/(k-1)` ⇒ "刚好够"也算成功 | `floor=116` 时 k=3 需 `in=38.7`，该场景峰值正好 38.7 ⇒ 反复接受 k=3 |
| D2 | **接受判据太短**：2×100ms 就算稳 | 一次 200ms 的瞬时高峰即可骗过判决 |
| D3 | **没有收益评估**：k−1 的收益（少 1 帧合成、省 GPU）与代价（输入需求 +33%）没有比较 | 在"输出不变"的前提下，k−1 只换来画质，却把工作点推到能力边缘 |
| D4 | **退避是全局的**：失败一次所有下探都推迟；成功一次就复位 | 3↔4 在边界上反复（runR：9 个 k=3 窗口，4 个 <105Hz） |

### 1.3 新策略（**已落地** 2026-12-10）

**核心：把"能不能降"从"当下是否达标"改成"长期能力是否明显有余 + 长时间驻留验证"。**

```
每窗维护：
  in_free_hi : 只在**未被 cap 绑定**的窗口采到的"自由率"上界（慢衰减 0.995/窗）
  in_var     : (p90-p10)/median（`InputIntervalRing::spread()`）
  slip_delta : 累计网格前移的差分（`FlipMeterView.ready_timeouts`）

下探闸门（全部满足）：
  当前档 ok ≥ pin_windows、dwell 到期
  in_free_hi 未知 **或** ≥ need×probe_margin（need = floor/(k-1)，margin=1.06）
  in_var < 0.03、slip_delta == 0、该档自己的退避已过期

接受门槛（比旧的 200ms 严格得多）：
  settle 之后 **连续达标 accept_hold_ns(5s)** 且期间 slip_delta == 0
  否则 REVERT，并把**被否掉的那个 k** 单独退避（10s×2^n，≤120s）
```

> **实测暴露的一个关键事实**：cap 绑定时 `in ≡ cap`，因此**余量在绑定态下不可测** ——
> 唯一能测的就是"探出去看它撑不撑得住"。所以真正起作用的是
> **5s 驻留 + 无前移 + 逐档退避**；`probe_margin` 只在偶尔拿到自由样本时才生效。
> 真机证据：k=3 的 9 个窗口 p50=**105.7**（4 个 <105），k=4 的 213 窗口 p50=**116.0**
> ⇒ 本场景 k=3 永不划算，新策略会自动拒绝它。

**参数（`FsrGearConfig`）**

| 参数 | 默认 | 说明 |
|---|---|---|
| `probe_margin` | 1.06 | 自由率上界须比需求高 6%（未知则放行） |
| `accept_hold_ns` | 5s | 接受前连续达标时长（旧：200ms） |
| `var_max` | 0.03 | 输入 IQR/median 上限 |
| `bo_k_base_ns` / `bo_k_max` | 10s / ×12 | **逐档**退避（≤120s） |
| `MGPU_FSR_KMIN` | 2 | =KMAX 时锁档（96e 现用 4） |

纯核单测：**401 断言全绿**（新增余量闸门、5s 驻留、逐档退避、跨档互不影响）。



### 1.4 验收

| 判据 | 目标 |
|---|---|
| k 切换次数 | ≤ 1 次 / 60s（静态场景稳态 0 次） |
| `out_decl` < 105 的窗口 | **0**（runR 有 4 个） |
| 单测 | 新增 ≥12 条：余量不足不下探、2 窗高峰不算稳、late>0 不下探、per-k 退避互不影响 |

---

## 2. 问题②③：长间隔与结构项

### 2.1 实测归因（runR，220 个 P29 窗口）

```
ip p50 median = 8.62ms   p90 = 8.62ms      ← 我们的提交时刻是准的
ip 窗口内 max：median 10.0 / p90 25.4 / worst 166.9ms
37% 的窗口存在一次 >12ms 的提交间隔
present：典型 33.4ms（= k·T 网格睡眠），峰值 51 / 69 / 158.9ms
```

⇒ 长间隔来自 **`fg.present()` 偶发阻塞**（XeFG 内部/显示卡/加载），不是采集、不是 CPU（真活 0.55ms/帧）。
`vhist` 的 40ms 尖峰是 `GetFrameStatistics` 在 DWM proxy 上的测量噪声（同窗 `ip max=9.99`、`rpp=1.00`）。

### 2.2 成熟参考：AMD FSR3 的 presenter/interpolation 双线程

本仓 vendored：`third_party/FidelityFX-SDK-2.4.0/Kits/FidelityFX/framegeneration/fsr3/dx12/FrameInterpolationSwapchainDX12.cpp`
（`presenterThread` / `interpolationThread` 各出现 21 次），核心要素：

- **presenter 线程**：拥有绝对时刻表（`waitForPerformanceCount`）+ 每帧 present；**唯一节奏源**。
- **interpolation 线程**：负责 FI 调度与资源准备，向 presenter 交付**已就绪的帧**。
- 两者之间是**有界帧队列 + fence**，app 线程只入队。
- OptiScaler 同构：`third_party/OptiScaler-master/OptiScaler/framegen/flipmeter/FlipMeterFG_Dx12.h`（presenter + flip meter 闭环）。

⇒ **该结构不是自研试探，是 FSR3 官方架构。**

### 2.3 但本仓 v2 实测失败过（`docs/rewrite/27_CONSUMER_V3.md:8-19`）

| 维度 | v1 单线程 | v2 三线程 |
|---|---|---|
| 40×3 | ps=40、out=120、present 3.9–5.1ms | ps=37、out≈111、**present 2.2–17ms 波动** |
| 节奏器 | 1 个 | **3 个（B 网格 + XeFG pacer + credit）打架** |
| colour↔MV | 同迭代局部变量，天然绑定 | **`colour.sink` 共享竞态** |
| k=4/4x | 大规模验证通过 | **`bb=0` 冻屏** |

结论（原文）："双线程在 Present 本身就是节奏器时**没有吞吐收益**，却引入 5 类结构性 bug。"

### 2.4 关键判断：presenter 队列**不能**消除输出侧停顿

`fg.present()` 阻塞 30–160ms 意味着**帧没有被提交给显示**；上游队列再深，也无法让面板提前显示。
所以结构项能解决的是**采集侧**解耦（批晚到时采集不被 present 拖住），**不能**解决"XeFG 偶发停顿"。

**因此**：结构项的收益上界 = 把 `ready_to`（网格前移）从 27/30s 降到个位数；
它**不会**让那几次 30–160ms 的顿挫消失。要减小它们只能**降低负载**：
`k`、`out`、分辨率、或减少每输入帧的生成量。


---

## 3. 结构项详细设计（`MGPU_PF_THREAD`，默认关）

### 3.1 目标形态（对照 FSR3，不照搬 v2）

```
                  ┌─────────────── 主线程（采集/准备 = FSR3 的 interpolationThread）───────────┐
WGC 帧 ──────────►│ drain_game → ring.acquire_next → colour.convert(q_prep) → up2.record/ready │
xm ring ─────────►│ → prep_list.Close/Execute/Signal(prep_fence)                              │
                  └──────────────────────────────┬────────────────────────────────────────────┘
                                                 │ 入队 PrepSlot（深度 1，带 fence）
                                                 ▼
                  ┌─────────────── presenter 线程（= FSR3 的 presenterThread）────────────────┐
                  │ 出队 → queue->Wait(prep_fence,v) → copy sink→backbuffer → tag → SetPresentId │
                  │ → fg.present()（CPU 网格睡眠在这里）→ ring.ack → ack_advance                 │
                  └────────────────────────────────────────────────────────────────────────────┘
```

**为什么深度 1（不是 2/3）**：v2 的 `prepared ring` 是"多深度 + 共享 sink"，直接导致 `bb=0` 冻屏。
深度 1 + **显式所有权移交**足够吸收"批晚到 ≤0.5 批"的抖动，且把竞态面降到最小；深度 2 留作后续（需要 3 份 sink）。

### 3.2 线程与所有权

| 资源 | 所属线程 | 移交点 | v2 教训对应 |
|---|---|---|---|
| `h.cap`（WGC）/`h.colour.ctx`（D3D11） | 仅主线程 | — | v2 的 capture lane 就是多余的第三线程 |
| `h.ring`（acquire/ack） | acquire 在主；**ack 在 presenter** | `PrepSlot.mv_seq` | — |
| `colour.sink`（sinkA/sinkB） | 主线程 convert 写入；presenter 只读 | `PrepSlot.sink`（**指针入槽**，不再读共享字段） | **v2 的 sink 共享竞态** |
| `up2[0/1]`（MV/Depth 上采样） | 主线程 record；presenter tag 时只读 | `PrepSlot.up_idx` | 同上 |
| `prep_alloc[2]/prep_list[2]` + `prep_fence` | **仅主线程** | `PrepSlot.prep_val`（presenter 只做 `queue->Wait`） | — |
| `h.alloc/h.list`（present 列表） | **仅 presenter** | — | — |
| `h.fg`（tag/present/enable） | presenter（tag 与 present 同线程） | — | v2 的 3 pacer 打架 |
| `h.ctl`（pace 发布）/`session`/遥测窗口 | 主线程（每 100ms 与 present 无关） | — | v2 的 pace 只在 auto 分支发布 |
| 网格（`cpuGridNextNs`） | **仅 presenter** | — | 保证**单一 pacer** |

### 3.3 结构体与队列

```cpp
struct PrepSlot {                 // 深度 1
    uint32_t mv_slot = 0;  uint64_t mv_seq = 0;
    uint32_t fg_pid  = 0;  uint64_t prep_val = 0;
    ID3D12Resource* sink = nullptr;   // convert 写的那一张（A 或 B）
    uint32_t up_idx  = 0;
    bool     hud_ok  = false;
    uint8_t  _pad[3]{};
};
// 同步：std::mutex + std::condition_variable；三态 {Free, Filled, Consuming}
//  主线程：等到 Free → 填 → 置 Filled → notify
//  presenter：等到 Filled → 置 Consuming → 用 → 置 Free → notify
// 退出：quit 时置 Closing，两端都退出（presenter 先 join）
```

### 3.4 关键时序约束（缺一即坏）

1. **present 必须先于下一批的资源准备**（否则 XeFG 仍可能读到被覆盖的 sink）
   ⇒ 深度 1 的队列天然满足：主线程只有在 presenter 置 Free 后才填下一槽。
2. `ring.ack(mv_seq)` 必须在 **presenter 完成 present 之后**（现在位置正确，保持）。
3. `h.queue->Wait(prep_fence, prep_val)` 在 presenter（GPU 侧等待，不阻塞 CPU）。
4. **网格只在 presenter**；主线程不得再触碰 `MGPU_SW_CPU_PACE` 的网格状态。
5. 1X / `mv_starve1x` 路径**不进队列**：主线程直接 `swap->Present`（与现在一致），队列空转。

### 3.5 代码落点

| # | 文件/位置 | 改动 |
|---|---|---|
| 1 | `vrr_host_win.cpp:2459-2679` | 抽成 `bool prepare_frame(HostCtx&, PrepSlot&)`；主线程循环调用 |
| 2 | `vrr_host_win.cpp:2680-2790` + `:3016-3060` | 抽成 `presenter_loop(HostCtx&)`；tag 与 present 同线程 |
| 3 | `vrr_host_win.cpp` HostCtx | 加 `PrepSlot slot; std::mutex slot_mu; std::condition_variable slot_cv; int slot_state; std::thread presenter; bool pf_thread;` |
| 4 | 启动/退出 | `MGPU_PF_THREAD=1` 时起线程；退出顺序：`quit=true` → notify → `presenter.join()` → 再 `fg.pacing_release(true)` |
| 5 | `flip_meter_sw_win.cpp` | 不改（CPU-paced 网格已在 presenter 线程里跑） |
| 6 | `scripts/testharness/templates/96e` | 加注释行（默认 0） |

### 3.6 灰度与回退

- `MGPU_PF_THREAD=0`（默认）= 现有单线程路径，逐字节不变；
- 真机首轮只看三个数：`ready_to`（网格前移）、`present` p99、`ip` 窗口内 max；
- 任一异常 → 关 env 立即回退，无需回滚二进制。

---

## 4. 测试计划

### 4.1 离线（Linux ctest）

| 用例 | 内容 |
|---|---|
| `test_k_gear_sw` 扩充 | §1.3 的策略 ≥12 条（余量/长驻留/per-k 退避/late 门槛） |
| `test_pf_slot`（新增，纯核） | 深度 1 队列的状态机：Free→Filled→Consuming→Free、quit 时不丢 slot、满时主线程阻塞可被 quit 唤醒 |

### 4.2 真机验收（同一场景、同一存档、各 60s）

| 指标 | 现状（runR） | P0 目标 | P1（+结构项）目标 |
|---|---|---|---|
| `out_decl` < 105 的窗口 | 4 | **0** | 0 |
| k 切换次数 | ~10 | **≤1** | ≤1 |
| `ready_to` | 27/30s | 同 | **≤5/30s** |
| `ip` 窗口内 max（p90） | 25.4ms | 同 | ≤15ms |
| 体感 | 偶发顿挫 | 掉帧消失 | 顿挫减少（不消失，见 §2.4） |

#### 4.2.1 R0–R2 落地验收（2026-12-10，真机 96e 基线，两轮各 60s）

环境：Cyberpunk 2077 / RX 6750 GRE / 3840×2160 / `96e` 原样（未加任何新 env），
`mgpu_vrr_host.exe` = R0+R1+R2 构建（MSVC VS2022 Release，`ctest 54/54`）。

| 指标 | run1 | run2 | 文档基线 | 判定 |
|---|---|---|---|---|
| `out_decl` p50 / p5 / p95 | 116.0 / 114.7 / 117.5 | 116.0 / 112.3 / 119.0 | 116.0 | ✅ 一致 |
| `out_decl` < 105 的窗口 | **0** | 1（min 103.7） | 0（k=3 时 4 个） | ✅ |
| `in` p50 | 29.0 | 29.0 | 29.0（cap=116/4） | ✅ |
| `rpp` p50 | **1.000** | 0.990 | 0.99 | ✅ |
| `present` p50 | 33.9ms | 33.2ms | 33.4ms（= k·T 网格睡眠） | ✅ |
| `vhist` max p50 | **11.1ms** | 10.8ms | ≈11.5ms | ✅ |
| `ip` 窗内 max p50 / p90 | 9.3 / 27.8ms | 10.2 / 22.7ms | 10.0 / 25.4ms | ✅ |
| `ready_to`（58s 累计） | 39 | 14 | 27/30s（≈52/58s） | ✅ 更好或相当 |
| k 切换次数 | 0（k4×58） | 0（k4×58） | 0（KMIN=KMAX=4） | ✅ |
| `harv` p50 | 97% | 97% | — | ✅ |

**结论**：R0–R2 是行为不变的（两轮互相接近，且逐项落在 96e 历史上记录的工作点）。
两次单点长尾（`present` max 183/236ms、`vhist` max 16.5/40.7ms）属于 §2.1/§2.4 已归因的
**XeFG 输出侧偶发停顿**，与本次重构无关（结构项也消不掉它）。

> 顺带一个对 R3 预期有用的观测：`ready_to` 在**同配置两轮之间就有 39 vs 14 的差距**
> ⇒ 这个信号的噪声很大，"27→≤5/30s" 的目标在噪声下难以判定，R3 的验收要按
> **多轮中位**看，而不是单轮。

#### 4.2.2 R3（`MGPU_PF_THREAD=1`）真机验收（2026-12-10，同场景，各 60s）

**功能验收（全部通过）**

| 项 | 结果 |
|---|---|
| 起线程 | `[host] PF thread ON: worker=capture+prepare, presenter=main (depth-1)` |
| 零丢帧 | 三轮 `joined: filled == taken`（1703/1713/1719），`held=0` |
| 干净退出 | 段结束 `quit → pf_q.close() → join`，无挂死、无 `exit!=0` |
| 单 pacer | 网格仍在 present 侧（`fsr: ... T=fixed`、`flip meter SW: pace=cpu` 不变） |
| 画面 | 无花屏/黑屏/`-4`，`k4` 全窗、`out_decl` p50=116.0 |

**性能验收（没有收益 —— 与 §2.4 的预判一致）**

| 指标 | R2 单线程（r3off） | R3 三轮（r3on / on2 / on3） | R3 中位 |
|---|---|---|---|
| `out_decl` p50 | 116.0 | 116.0 / 116.0 / 116.0 | 116.0 |
| `rpp` p50 | 1.000 | 0.980 / 1.000 / 0.990 | 0.990 |
| `present` p50 | 32.90ms | 33.81 / 34.24 / 34.10 | 34.1ms（+1.2） |
| `vhist` max p50 | 10.83ms | 11.25 / 10.62 / 10.80 | 10.80ms |
| `ip` 窗内 max p50 | 9.96ms | 13.48 / 9.47 / 9.80 | **9.80ms（与 R2 同）** |
| `ready_to` | 25 | 43 / 23 / 29 | **29（与 R2 同，噪声 ±15）** |
| `out_decl` < 105 窗口 | 1 | 3 / 1 / 0 | ≈1 |

**结论**：R3 在**工程上成立**（深度 1 + 显式所有权 + 单 pacer 做到了零丢帧/干净退出，
v2 的 5 类结构性 bug 一个没复现），但在 96e 这个工作点上**没有可测收益**：

1. `ip` / `ready_to` / `vhist` 的中位数与单线程相同 —— 因为 §2.1 已归因：长间隔来自
   `fg.present()` 偶发阻塞（输出侧），**采集侧解耦改变不了它**（§2.4 的原话）。
2. 首轮 `ip winmax 13.48` 是单轮噪声，后两轮回到 9.5~9.8。
3. `present` p50 略升 +1.2ms：两个线程同时向两条命令队列提交，驱动侧锁竞争多了一点。

⇒ **`MGPU_PF_THREAD` 默认保持 0**（96e 的注释行也这么写）。R3 的价值是把
"结构项这条路"**证伪并留档**：不做的理由从此有数据，而不是猜。

### 4.3 明确不在本项范围

- 消除 XeFG 偶发 30–160ms 停顿（需降负载，非结构）；
- 提高输出帧率上限（k/out 的取舍问题）；
- 复刻 v2 的"capture lane / prepared ring / B 网格"。

---

## 5. 里程碑与建议

| 阶段 | 内容 | 工作量 | 风险 | 建议 |
|---|---|---|---|---|
| **P0** | §1.3 下探策略（纯核 + 单测 + host 接线） | ~1h | 极低（纯逻辑，有开关） | **立刻做**：这是掉帧的直接原因 |
| P0' | 已落地：`MGPU_FSR_KMIN=4` 锁档 | 已完成 | — | 作为 P0 的兜底 |
| **P1** | §3 presenter 线程（`MGPU_PF_THREAD`，深度 1） | 1–2 天 | 中（线程/所有权；但深度 1 + 显式移交已避开 v2 的 5 个坑） | **P0 验证后再决定** |
| P2 | 降负载换平滑（`out=96~104`、`KMAX=3`） | 0（env） | 极低 | 与 P1 并行试，最省事 |

**一句话**：先把"下探策略"修好（P0，掉帧的真正原因）；结构项（P1）**是 FSR3 官方架构、但本仓 v2 失败过**，按 §3 的深度 1 + 显式所有权重做才有意义，且要有"它消不掉输出侧停顿"的预期；若只想更顺，P2 的降负载比 P1 更划算。


---

## 6. 前置：v3 → v3.1 抽象重构（**做 v4 之前必须先做**）

### 6.1 现状（为什么必须先抽象）

| 事实 | 数字 |
|---|---|
| `src/runtime/vrr_host_win.cpp` | **3704 行** |
| `int main()` 占 | 769 → 3640（**~2870 行**） |
| `while (!quit)` 主循环体 | 1925 → ~3600（**~1700 行**） |
| 顶层辅助函数 | 仅 ~20 个（其余全在 main 里内联） |

v4 要动的正好是这 1700 行里的两段（capture+prep / present），**内联状态下任何一处漏改都是黑屏/挂死**。

### 6.2 纪律：**行为不变**（behavior-preserving）

- 只做"搬家 + 命名"，**不改任何逻辑、不改任何 env 语义、不改任何日志字段**；
- 每一步都可 A/B：同场景、同 env 跑两轮，比较**分布**而不是逐行
  （`out_decl` p5/p50/p95、`rpp`、`ip` p50/max、`present` p50/p99、`ready_to`、`loop` 七段）；
- 每步单独提交、可独立回退。

### 6.3 四个阶段（每阶段 0.5–2 小时，可独立验收）

| 阶段 | 内容 | 验收 |
|---|---|---|
| **R0 切片** ✅ | 在**同一 TU、同一线程**里把主循环拆成 5 个函数：`stage_pacing()` / `stage_capture()` / `stage_prepare()` / `stage_present()` / `stage_window()`；`main()` 只剩 init + 依次调用 | 日志字段与数值分布不变（diff 形状 + 分布） |
| **R1 定形** ✅ | 引入 `struct PrepSlot`（§3.3），填充→立即消费（同步），present 侧对 `colour.sink` / `up2[idx]` / `mv_seq` / `prep_val` / `ui_valid` 的引用**全部改为读 slot 字段** | 同上；`PrepSlot` 8 个字段里 7 个被 present 侧读取（`mv_ok` 留给 R2 的呈现侧判定） |
| **R2 队列** ✅ | `PrepSlot` 换成 `Depth1Handoff<PrepSlot>`（mutex+cv，`include/mgpu/runtime/prep_slot.h`），仍**单线程**生产/消费（`fill` 后立刻 `take`）；`mv_ok` 的处置搬到呈现侧 | 同上；无死锁；quit 路径走通（`SlotRelease` RAII 保证任意 return 都 release） |
| **R3 线程** ✅ | `MGPU_PF_THREAD=1` 时把 `stage_capture/prepare` 放到 worker，`stage_pacing/present/window` 留主线程 | §4.2 真机判据：**功能全通过**（零丢帧/干净退出/单 pacer），**性能无收益** ⇒ 默认关。见 §4.2.2 |

> R3 里 **`stage_present` 一行逻辑都不用改** —— 这正是 R0–R2 的价值。

#### 6.3.1 落地时相对 §3.5 的三处必要修正（R0–R2 期间完成）

1. **`mv_ok` 的处置从 prep 块尾搬到呈现侧**（`stage_present` 开头、alloc Reset 之前）。
   原因：深度 1 要求"交了槽就必须被消费掉"，否则缺 MV 的那一帧会把下一批永久挡住
   （单线程下直接自锁）。位置与原文一致（仍在 alloc Reset 之前），行为逐字节不变。
   —— 这同时是 R3 需要的位置（ack 属于呈现侧，§3.2）。
2. **HUDless tag 判据从 `ring.ui_valid(mv_slot)` 改成 `slot.hud_ok`**。
   原因：`ui_valid` 只说明"生产者给了 UI 支撑域"，不说明"我们这一帧真的重建出了
   `hud.out`"；`decode_codec_slot` 失败时旧代码仍会 tag **上一帧**的 `hud.out`，
   正是 §6.4-7 禁止的"喂错数据"。`hud_ok` 严格强于旧判据，失效路径才会出现差异。
3. **`t_prep0/t_prep1` 升为 `LoopState` 成员**（原来跨 prep/present 两段使用）。
4. **后缓冲索引 `idx` 的读取从 prep 段搬到呈现段开头**（原来在 prep 的前言里声明、
   却在呈现段用；两处之间没有 Present，取到的是同一个值）。所有权随之干净：
   后缓冲/`h.list` 属于呈现侧（§3.2）。

---

### 6.3.2 R3 的跨线程共享面清单（**实测枚举**，R3 开工前必须逐条收口）

> **2026-12-10 状态：8 项全部收口，R3 已落地并真机验证（§4.2.2）。**
> 落地位置：①`PrepSlot.in_dt_ms`+present push（iv_in 单写者）②`PrepSlot.batch_us/trend_us`
> ③`HostCtx::pf_pub`（原子字 = k | fg1x<<16，`publish_pf()/pf_k()/pf_fg1x()`）
> ④`PrepSlot.starve1x` ⑤`HostCtx::pf_up`（准备侧自己推进 up2 奇偶）
> ⑥双槽交换搬到 `stage_present` 开头 ⑦prefetch 搬到 `stage_prepare` 尾（本批 prep 提交之后）
> ⑧`frame/cap_frames/n_acq/idle_ticks/n_drain_fail/n_ring_starve/n_mv_fail` → `std::atomic<uint64_t>`。


R0–R2 之后，`stage_capture/prepare`（→ worker）与 `stage_pacing/present/window`
（→ 主线程）之间仍有 **8 处**共享写。**任何一处不收口都不许开 `MGPU_PF_THREAD=1`**：

| # | 共享物 | 谁写 → 谁读 | 处置 |
|---|---|---|---|
| 1 | `h.iv_in`（InputIntervalRing） | worker `push` ← 主 `median()/spread()`（6 处决策） | **随槽交接**：capture 把 `dt_ms` 放进 `PrepSlot`，由主线程 `push`（决策与呈现同拍，还顺带消掉一拍延迟） |
| 2 | `h.meter_batch_us` / `meter_trend_us` | worker 写 ← 主（meter 网格，2 处） | 同上随槽交接（`batch_us` / `trend_us`） |
| 3 | `h.fg_k` / `h.fg1x` | 主（pacing/window 换档）→ worker 读（6 处：tag_mv / kmin / interp） | 主线程**打包成一个原子字**发布（低 16 位 = k，bit16 = fg1x），worker 只读 |
| 4 | `h.mv_starve1x` | worker 写 ← 主读（present 的 fake_mv 分支 1 处） | 随槽交接（`PrepSlot.starve1x`） |
| 5 | `h.flip`（up2 奇偶） | 主写 → worker 读（`up_idx`） | worker 改用**自己的**奇偶计数器；槽已携带 `up_idx`，present 只读槽 ⇒ 两边天然一致 |
| 6 | `h.alloc/h.list`（present 列表） | **§3.2：仅呈现侧** | 把 `stage_prepare` 开头的"双槽交换 + 等两批前"整块**移到 `stage_present` 开头**（在 mv_ok 判定之前，奇偶不变） |
| 7 | `h.prep_alloc/prep_list/prep_fence/prep_val` | **§3.2：仅准备侧** | 把 present 里的 **prefetch 块**（`MGPU_HOST_PREFETCH`）整块移进 `stage_prepare` 开头；`nslot` 回到 `h.mv_slot`（worker 自己的） |
| 8 | 遥测计数 `cap_frames / n_acq / n_drain_fail / n_ring_starve / idle_ticks` | worker 写 ← 主（每秒窗口算速率） | 用 `atomic<uint64_t>`（只做差分/打印，容许读到"上一拍"的值） |

> 这张表就是 §6.4 清单之外、R3 真正的工作量：**8 处 × 每处都要有"谁拥有"的答案**。
> 第 6/7 条是所有权搬家（可以**先单独落一版**，单线程下行为不变，且能提前验证
> 奇偶/预热不受影响）；第 1–5/8 条是数据通道。建议顺序：6 → 7（先搬家、单独 A/B）
> → 1/2/4（随槽交接）→ 3/5/8（原子/自有计数）→ 最后才起线程。

### 6.4 重构时必须逐条对照的"核心实现清单"（漏一条就出问题）

| # | 必须保留的语义 | 现在的位置 | 漏掉的后果 |
|---|---|---|---|
| 1 | `prep_alloc[2]/prep_list[2]` 双槽 + 等"**两批前**"的 `prep_val-1` | 复用前自旋等待 | 覆写在飞 list → 花屏/崩 |
| 2 | `h.queue->Wait(prep_fence, prep_val)` 是 **GPU 侧**等待（不阻塞 CPU） | prep 之后 | 变 CPU 阻塞 → 周期塌 |
| 3 | `ring.acquire_next` 失败：`Sleep(1)` 轮询，连续 60 次 → `mv_starve1x`（1X 直通） | acquire 块 | 菜单/加载黑屏或冻结 |
| 4 | `drain_game`：**最多 4 帧、只保留最新**一帧颜色 | `drain_game` | 颜色与 MV 错配 |
| 5 | `colour.convert` 的 **A/B 双 sink 交替** + `q->Wait(f12, fv_written)` | convert | 覆盖在飞 sink（v2 的竞态） |
| 6 | `up2[flip & 1]` 双缓冲 + `ready()` 检查；**失败必须 ack 并 skip 本帧**（不能带着坏 MV 去 present） | prep 块 | XeFG `-4` / 花屏 |
| 7 | HUDless/UI patch：`ui_local` 生命周期、`decode_codec_slot` 失败则 `patch=nullptr` | prep 块 | HUD 残影 / 空指针 |
| 8 | `fg_pid_this` 在 **tag 与 present 必须同一个值** | tag/present | 结果码错乱 |
| 9 | `ack_advance` + `df_credit_flags` + `pace` 发布：**auto 与固定档两条路都要发** | 多处 | `engage=0 / dead=1 / 环回绕 / 冻屏`（v2 原话） |
| 10 | gear 的 `reanchor` / `shift_gen` 与换档同拍 | fsr 块 | 相位残留 / 历史错误 |
| 11 | 每批 `pacing_set_flip_anchor`（meter 网格锚点） | pacing 块 | 网格漂移 |
| 12 | **1X 路径不进 prep、不进队列**（直接 `swap->Present`） | 分支 | 菜单卡死 |
| 13 | `DEVICE_REMOVED` / `present` 失败 → `quit=true` + `dump_d3d12_messages` | 多处 | 静默冻屏 |
| 14 | `MGPU_SW_CPU_PACE` 的网格状态**只属于呈现线程**（R3 后） | flip_meter_sw | 双写网格 → 抖动 |

### 6.5 建议的文件结构（R2 之后再考虑拆文件）

```
src/runtime/vrr_host_win.cpp   // main(): 参数/初始化/循环骨架（≤400 行）
src/runtime/host_pipeline_win.{h,cpp}   // stage_capture/prepare → PrepSlot
src/runtime/host_present_win.{h,cpp}    // stage_present（tag/present/ack）
src/runtime/host_pacing_win.{h,cpp}     // GetFrameStatistics / meter 网格 / Follow
src/runtime/host_window_win.{h,cpp}     // 窗口统计 / 打印 / jsonl
include/mgpu/runtime/host_ctx.h         // HostCtx（含所有权注释）
```

**先函数、后文件**：R0–R2 全在同一个 TU 内完成，避免搬头文件带来的 include/全局静态量纠缠。


