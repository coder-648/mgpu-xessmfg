# 18 控制算法（Control）

## 18.1 职责与边界

决定：**输入速率上限**（限帧器）、**每输入帧出几张**（k）、**当前处于哪个时态**
（RUN/MEASURE/1X）、以及这些量如何发布给对方。

边界：不直接 Present、不直接拷贝、不读 GPU 计时器（只读已发布的 `w`）。
控制核必须是**纯函数/纯类**，能在 Linux 上单测。

## 18.2 控制面数据流（唯一合法方向）

验证版事实：`040_cadence.inc` 提供 FSM/决策/常量，`160_main.inc` 提供三态步进与
DECIDE 调用，`producer.cpp` 提供限帧器与测量；下面各节给出对应行号。

```text
生产者（渲染卡）                                    消费者（显示卡）
─────────────────                                 ─────────────────
每帧 begin/endw/pres  → work=endw-begin
64 帧环 → p50/p95/mean  ──写 cap.work_p50──────────► 读 cap（valid/gen 双读）
                                                      │
pace.state/k/refresh_hz/shift_gen ◄──写 pace──────────┤ 三态机 + DECIDE（仅事件）
                                                      │
限帧器：allow(now≥next)/commit(next+=tick)             │
  ↑ tick=k/refresh（本地常数）                          │
  ↑ 豁免：presented==0 / state≠RUN / 心跳>200ms        │
                                                      │
presented_seq/qpc ◄──────────────写 presented─────────┤ 呈现后 ACK（只用于环回收）
```

- **唯一凭据**：`w = work_p50`（每输入帧 GPU 忙时，对 credit 免疫）。
- **唯一执行器**：限帧器（不做网格/相位/队列深度）。
- **唯一时态**：三态机（消费者拥有，生产者只读）。

## 18.3 三态机（`fsm_step`，`include/mgpu/core/fsm.h`）

```text
1X ──(want_1x 消失 ≥100ms；距上次决策≥3s)──► MEASURE ──(稳定/8s 超时)──► RUN
 ▲                     │(距上次决策<3s)                                  │
 └──── want_1x ────────┴────────────── want_1x ─────────────────────────┘
```

- 输入：`want_1x`（游戏 DLSS-G 门控 + 配对/FG 可用性）、`size_event`
  （渲染尺寸变化）、`measure_stable`（3 样本极差/中位<5%）、`measure_timeout`。
- 输出：`state/enter_measure/decide_now/changed`。
- 规则细节（2026-12 修订，均有单测锁定）：
  - `want_1x` **立即**进 1X（k 冻结），并标记 `onex_gated`；
  - **门控 1X 内忽略 `size_event`**（不许被重建打断）；启动时的非门控 OneX
    的首拍 `size_event` 仍立即进 MEASURE（否则启动多等 100 ms）；
  - **MEASURE 内再次 `size_event`**：`measure_since` 重锚、`enter_measure=true`
    （上层清 ready/采样环，I1），状态不变（`changed=false`）；
  - 退出 1X 100 ms 去抖；3 s 内再次进入 FG **不重测**（直接 RUN 保持 k）；
    “是否决策过”用显式 `decided_once`，不用 `last_decide_ms==0` 哨兵（首拍可在 now=0）；
  - 时钟回退（`now < since`）按“未到期/未超时”处理，绝不因无符号下溢误判；
  - MEASURE 中 k=1、无反压；生产者只在此窗口被采信（进入时 `shift_gen+1`）。
  - **MEASURE 的呈现侧 = 1X**：consumer `SetEnabled(false)`、不打 tag/presentId、
    只把 WGC 真实帧上屏；测量完成进入 RUN 后才 `SetEnabled(true)` 并开始限帧。
  - `measure_stable` 用**真中位**（排序后中位，不是 `(lo+hi)/2`）。

验证版对应：`160_main.inc:2440-2540`；`kMeasureStableSamples=3` 对应 0.1.153
（4 个样本变 3 个，省 0.5 s 启动）。

## 18.4 决策（`k_from_w`，`include/mgpu/core/decide.h`）

```text
k = clamp( ceil(out_min * C * w_ms / 1000), kmin, kmax )
```

- `out_min`：0.85（VRR 吸收欠供）或 1.00（贴满）。
- `C`：面板**最大**刷新率（枚举所有模式取最大；不用 DWM 当前值）。
- `kmin=2`（XeFG 不支持 0 帧；1X 是独立时态），`kmax=4`（MFG 上限）或 6（解锁）。
- 唯一实现：`decide.h`；验证版 `040_cadence.inc:2166-2178`。
- **禁止**任何第二凭据：试降、欠供升档、滞回带、每档 w 表、饱和判定、intent、
  free_period（`04` R6）。

## 18.5 限帧器（`RateLimiter` + `PublishGate`）

```text
allow(now)  ⇔ next==0 || now >= next
commit(now) : next += tick; if (next < now) next = now
tick = k * (1e6 / refresh_hz)  µs
```

- `set_tick`：**值变化才重锚**；`reseed()` 只由换档/尺寸等真实事件显式调用。
- Gate：`engage = pace_valid && state==RUN && ack_live`；
  `ack_live = ack_valid && (now >= last_ack) && (now-last_ack < timeout)`。
- 生产者流程：
  1. `plan(now, pace, presented)` → `{engage, wait, wait_until}`；
  2. `wait` → **验证版**用高精度 timer + 末段忙等；**重写当前**
     `producer_runtime_win.cpp` 只用 `Sleep((d+999)/1000)`（1 ms 粒度），
     达不到 `acc_p90−p50≤0.1 ms`；P1/P4 必须替换为精确等待；
  3. 发布成功 → `commit(now)`（只有 engage 时推进）；
  4. 没有 pace / 不在 RUN → 不等待（1X/MEASURE 豁免）。
- 验证版对应：`producer.cpp:5145-5596`；两个关键修正见 `04` R1/R2。

## 18.6 换档（一次整体重置，I5）

`ConsumerControl` 在 DECIDE 后 k 变化时：

1. `shift_gen+1`（生产者下一次 plan 重锚限帧器）；
2. 清空批间距环 / ready 队列 / presenter 锚点；
3. `presented_seq = pub_seq`（作废 MEASURE 期在飞帧）；
4. `SetEnabled(false/true)` + 强制重写 interp（k-1）；
5. 只做一次（事件之间不换档）。

验证版对应：`160_main.inc:2727-2771`。

## 18.7 必须删除的残留机制（与 `04` 对应）

| 机制 | 为什么删 | 替代 |
|---|---|---|
| probe / 自由速率 | 周期性放开反压制造 gap；`1/(Δt−wait)` 高估 | 全程采 `w`，MEASURE 清环 |
| AIMD / k-pin / beat / 每档 w 表 | 多控制器互相补偿，稳态振 | 单一 `w` |
| SHIFT / 两段式 / 试降 | 旧 plan 残留、换档凹陷 | 一次整体 reset |
| `kernel_depth` / in_flight_max | 呈现时长反向决定输入 | 环容量安全边界 |
| `pace.gen` 周期重锚 | 每 0.5 s 放开限速 | 只有 tick 真变 |
| `inflight==0` 豁免 | 越快越豁免 | Gate 只看时态/心跳 |
| 1X 仍 credit | 菜单被压、无自由样本 | 1X/MEASURE 一律豁免 |
| `--dyn-mfg`（OptiScaler 控制器） | 与 `df_k_from_w` 并存的第二 k 控制器 | 删除/实验分支；启动日志 `k owner=df` |
| `--interp-auto` / `--interp-cadence` | 逐帧改变 N，绕过事件决策 | 删除 |
| `--df-beat` | 逐批改变张数（非 VRR 专用） | 不进入发布路径 |
| `090_stream_auto` | 改 StreamPercent 的第二慢控制器 | 仅 A/B，默认关，不影响 k/pace |

> **k 所有权必须唯一**：发布版只允许 `df_k_from_w` 决定 k。任何第二控制器要么
> 编译期不存在，要么启动期互斥并在日志打印 `k owner=df` / `owner=legacy`。

## 18.8 控制参数单一来源（`contract.h`）

| 常量 | 值 | 用途 |
|---|---|---|
| `kKMin` / `kKMaxDefault` | 2 / 6 | 档位边界（产品可锁 4） |
| `kOutMinDefault` | 0.85 | VRR 吸收欠供 |
| `kExit1xDebounceMs` | 100 | 出 1X 去抖 |
| `kRemeasureGapMs` | 3000 | 最小重测间隔 |
| `kMeasureTimeoutMs` | 8000 | MEASURE 超时 |
| `kMeasureStableSamples` | 3 | 稳定判据样本数 |
| `kMeasureStableRangePct` | 0.05 | 极差/中位 |
| `kAckTimeoutMs` | 200 | 心跳安全阀 |

任何参数改动必须同时改本表 + 单测 + 日志回显。

## 18.9 控制核的验收指标（唯一口径）

| 指标 | 含义 | 目标 |
|---|---|---|
| `acc_p50 / acc_p90`（producer 日志） | 相邻两次发布的 CPU 间隔 | p50 ≈ tick；p90−p50 ≤ 0.1 ms |
| `K_cap_period_ms` | GPU present 节奏 ≈ I_game | **不能**当限帧精度 |
| `K_df_batch_ms` / `K_df_out_hz` | 我们的批周期/输出率 | 16.67 / 120（k=2） |
| `K_k_switches` | 换档次数 | 只在事件处 +1 |
| `K_1x_mv` / `K_1x_pair` | 逐帧 1X 原因 | ≈0 |
| `K_drop_oldest` | 队列满丢最旧 | 0 |
| `K_skip_empty` | 欠供跳过 | 欠供时 >0（正常） |
| `K_reuse_hold` | 重复帧 | 0（除非 reuse_fill） |

## 18.10 测试矩阵（现有 + 待补）

| 用例 | 断言 | 位置 |
|---|---|---|
| 同值 set_tick 不重锚 | 连续 plan 的 next 保留 | `test_core.cpp` |
| 迟到 commit 不 burst | `next=now` | `test_core.cpp` |
| 同帧 ack 算活 | engage=true | `test_core.cpp` |
| ack 超时豁免 | engage=false | `test_core.cpp` |
| gen 变化不重置 | next 不变 | `test_core.cpp` |
| 档位公式边界 | ceil/clamp/非法输入 | `test_core.cpp` |
| 三态事件序列 | 1X↔MEASURE↔RUN | `test_core.cpp` |
| **本次新增**：三态修复回归 | 启动 now=0 去抖；1X 内尺寸事件抑制；MEASURE 重开；时钟回退；决策一次；真中位；8 s 超时 | `test_core.cpp`（`test_fsm_regressions`） |
| 测量→cap→决策闭环 | w 变化 → k 变化 | `test_cap_loop.cpp` |
| 离线端到端（70→60.2/s、k×out≈120） | 环/队列/呈现闭合 | `test_integration.cpp` |
| **本次新增**：v2.2 码流 | 逐位往返 + 稀疏 | `test_fg_reference.cpp` 扩展 |
| **本次新增**：UI 支撑域 | mask/patch/occupancy | `test_fg_reference.cpp` 扩展 |
| **本次新增**：容量规划 | MV==depth/64K/预算 | `test_stream_plan.cpp` |

## 18.11 当前状态与下一步

- 纯核/门控/限帧/三态/决策已实现并单测锁定。
- **2026-12 三态修复**：`size_event` 在“门控 1X”内被抑制、在 MEASURE 内重开测量；
  `quiet/measure` 用显式 active 位（不再用 0 哨兵）；时钟回退不再误判；稳定判据改
  真中位。回归用例见 `tests/test_core.cpp::test_fsm_regressions`。
- `ConsumerControl` 与 `ProducerLimiter` 已接真实 `DfSync` 离线跑通（同帧 ack、gen 不重置、
  换档重锚、三态去抖）。
- **P1-4 已处理（2026-12-04）**：`consumer_main` 只保留 `XmConsumer`；`DfSync.flavor` 统一
  为 `magic^version` 并校验；present 后 `ack(seq)`；发布**静态 pace**（`k=pace_k` /
  `refresh=pace_hz`）；`kmin=2`。
- **P4 已完成（2026-12-04）**：
  - `w = cap_w_ms(cap_view(sync))`（只读 producer 的 `cap.work_p50`）；
  - `measure_stable` = `MeasureWindow`（3 样本极差/中位 <5%）；`measure_timeout` = 8 s；
  - `want_1x`（`fg_enabled==0` 或 tag 失败）与 `size_event` 进入 FSM；
  - `ConsumerControl::publish` 写 `(state,k,qpc_period,qpc_phase,shift_gen,gen)`；
    换档 `shift_gen+1`，producer 见变化清 `WorkSampler`；
  - `ConsumerPipeline::control_tick` 在 `enter_measure||k_changed` 清 ready+锚点（I1/I5）；
  - 每 2 s 打印 `[ctrl] state/k/w/tick/shift_gen/cap_n` 五元组前置字段。
- 限帧等待（P1-3 已处理）：`xm_producer_win.cpp` = 高分辨率 timer + 末段忙等（无 `Sleep(1ms)`）；
  `Sleep(1ms)` 只残留在 legacy `producer_runtime_win.cpp`（`MGPU_LEGACY_MVRING=1`，G1 后删除）。

## 18.12 失败模式（控制面）

| 现象 | 检测 | 动作 |
|---|---|---|
| 卡在 MEASURE | `measure_since` 超 8 s / `cap.work_n<8` | 超时 → RUN（保持 k），日志 `gave up`；不无限等 |
| 卡在 1X | `want_1x` 持续 / 无 publication | 门控来源（游戏 FG off / 配对失败）分层定位；控制核只消费输入 |
| FAULT 永久 | `state==FAULT` 且无 retry | 显式 `--df-fault-retry=ms` + 冷却；默认 sticky，避免反复白屏 |
| k 与 interp 不一致 | `g_fg_interp_actual+1 != k_act` | 每 10 s 日志；换档路径强制重写 interp |
| 限帧器不生效 | `acc_p50 < tick` / `df bp running=0` | 查 Gate 三条件（pace/state/ack）；不是改 tick |
| 限帧器锁死 | 发布停止 / 心跳 >200 ms | 豁免（设计内），并恢复 ack 事件；不得无限等待 |
| 决策读到旧 w | `shift_gen` 未变但 MEASURE 已进入 | 进入 MEASURE 必须 `shift_gen+1` + 清环（I1） |
| 换档后旧批上屏 | `batch_ms` 异常 / `out_hz` 跳变 | 换档整体 reset（I5）：推 presented、清 ready、清锚点 |
| 时钟异常（回退） | `now < last_ack` / 负间隔 | Gate 判活（宁可不误判为死）；拒绝异常样本 |
| 双控制器同时写 k | 启动日志 / 代码审查 | I9：只允许 `k owner=df`；第二控制器互斥/不存在 |

> 控制面的失败处理原则：**不改写一级机制**。任何“为了绕过失败而放松限速/改 k”的
> 补丁都属于 `04` 的残留模式，必须先改输入/边界层。


