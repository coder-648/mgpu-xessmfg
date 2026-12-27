# 65. 双卡补帧链路特性、动态自适应操作成本/反应时间与遥测埋点审计

> 2026-12-21。停止实验前的一次设计自查（承接 [63](63_DUALGPU_ADAPTIVE_STATE_AND_NEXT.md)、
> [64](64_DUALGPU_ADAPTIVE_DESIGN_AND_EXPERIMENTS.md)）。本文只做审计与补齐度量口径，
> 不改控制策略；目的：确认设计是否**完整覆盖双卡补帧链路特性**、是否**明确统计每个操作的成本与
> 反应时间**、以及**埋点是否足以分析**。

## 1. 结论摘要

1. **链路特性覆盖：不全面。** 已考虑：k 的两侧控制分割、批原子/在飞批、k 是离散保险倍数、
   消费卡 exec 预算、XeFG/限帧器/相位三个破坏源、显示目标的 VRR 余量。
   **未充分考虑**：① 输入限帧器单边性（只能压不能提）与"降 k 需要能力预测"的强约束；
   ② 观测的时钟/采样与决策时钟（控制面是 **20 Hz / 50 ms 节拍**，采样 `iv_in.last()` 是**抽样**）；
   ③ 控制动作的**生效点**不在决策时刻（consumer 在下一批 Execute、producer 在下一 Present + 旧 sleep 剩余）；
   ④ 捕获/配对路径与"每批固定开销"（WGC 60fps dup、4K harness 22ms/帧上限）是独立的容量地板；
   ⑤ 场景/生命周期（启动、布局、菜单/1X、场景切换）与"切换过渡期"必须从度量窗里剔除；
   ⑥ "无感"验收缺显示翻转级指标（目前只有 1 Hz 的 `out_meas/flip/rpp` 窗均值）。
2. **操作成本与反应时间：过去只有零散数字（exec、dmax、63 的延迟）。** 本文补齐 O1–O14 的成本/生效延迟表，
   并明确区分"实测 / 代码事实 / 未知（需埋点）"。第一次把常数换成时间预算（§3.3）：
   当前一次"降探针失败"的可见代价 ≈ 1–2 s（hold 0.8 s + check 1.2 s + 过渡 ~1 s，20 Hz 量化）；
   控制面量化下限 50 ms，但链路真正响应受 过渡/在飞批/旧 sleep 支配。
3. **埋点不够。** 现有遥测能回答"稳态/1 s 窗均值"，不能回答"切换瞬态的批级时间线、谁在限制、
   显示是否无缝"。缺 P0 埋点：统一 QPC 时间戳的事件日志、consumer 每批 trace、producer 限帧器每帧 trace、
   显示翻转级时间戳、`execMs` 接线与每批 exec 时序、`host_metrics.jsonl` 落盘路径统一。§5.2 给出优先级清单，
   建议**先做 Phase-0 埋点（只观察）再继续任何控制改动/实验**。

## 2. 双卡补帧链路特性清单（含"设计是否考虑"评级）

| ID | 链路特性（事实/证据） | 对动态自适应的含义 | 现状 |
|---|---|---|---|
| D1 | **双 GPU 角色与控制分割**：渲染卡跑游戏（producer 限帧器在游戏 Present 钩子）；消费卡跑 XeFG 插值+own presenter 呈现（`host_pacer_win.cpp` 网格 `k/C`） | 输入率只有一个执行器（渲染卡）且只降不升；k 只在消费卡；两侧动作必须配对排序 | 已考虑 |
| D2 | **输入限帧器单边性**：`ProducerLimiter` 只能把输入钉到 `C'/k`，不能提速 | 降 k 前必须确认 `F_game ≥ C'/(k−1)`；否则换档即欠供掉顶；升 k 永远"安全"（只是浪费） | 部分（探针是盲试） |
| D3 | **批原子与在飞批**：1 次 host Present = k 帧 = k 个 vblank；换档只在批边界；生效 ≥ (q+1) 批 | 逐帧换挡不可达；决策/校验必须以"批"计量并跳过在飞批 | 已考虑（文档），实现未按批 |
| D4 | **三个相位域**：producer 真帧格、consumer 批网格 `k/C`、显示 vblank 格 `1/C`（整数倍关系） | 相位可精确保持（格子+步长），不需要重新锁相；换 k 不应失锁 | 部分（`VblankPll::set_period_ns` 清锁） |
| D5 | **消费卡容量与每批固定开销**：exec(k) 随分辨率/k 变化（1080p：k2≈6–7ms、k3≈12.7ms；4K：k4≈28–32ms、k5≈27–36ms、k6≈36ms）；present≈批周期（阻塞等显示）；WGC 60fps 配对上限 ~47 批/s（stream 恢复 60/s） | 可行性域受 `exec(k)+overhead ≤ k/C` 约束；k=4 在 4K 余量仅 1–5ms；捕获路径是独立地板 | 部分（`execMs` 未接） |
| D6 | **生产端/游戏能力上限**：4K PBZ/harness 每帧 ~22ms（≤44fps），1080p nodata `work_p50≈1.4ms`（可 60fps） | `out=min(k·min(F_game, F_producer), C')`；生产端上限会被误认为"消费卡/ k 不行" | 遗漏（误判已发生，64 §8.8 修正） |
| D7 | **观测偏差**：`in` 是消费端**取到**的速率（受消费端吞吐/配对影响）；`psup` 才是生产发布率；`out_meas`(ΔPresentCount/1s) 对短掉顶不敏感；`iv_in` 是每批输入间隔，但 KSelector 20Hz 只取 `last()`；`out_decl=in×k` 在过渡窗混合 | 判"谁限制"必须同时看 `psup/in/out_decl/out_meas/flip/rpp/wait/work`；"限帧器在压"与"游戏恰好在 C/k"不可由 `in` 区分 | 部分（错误已见 64 §8.3） |
| D8 | **跨进程/跨时钟域**：producer 与 consumer 同用 QPC 微秒（可统一时间轴），但日志各自为政、`k sel` 无时间戳；`host_metrics.jsonl` 默认写 CWD 相对路径 | 没有统一时间轴就无法测"决策→生效→上屏"的批级延迟 | 遗漏 |
| D9 | **XeFG 状态与边界**：`set_interp` 是字段级（`own_presenter_set_k` 只改 `p->k`+printf），真正生效在**下一批 Execute 前**；count 1↔2 历史上有 re-init（现 `MGPU_XEFG_LIVE_NO_REINIT` 抑制，需逐 run 验证 `[own] unlock`）；`pacing_set_fixed_interval_ns`/scene-cut/history | k 切换的应用延迟至少 1 批；k=2↔3 边界需特殊保护；present 里可能等待显示网格 | 部分 |
| D10 | **生命周期与外部扰动**：MEASURE→RUN（启动 0.8 s 稳定期）、布局重建、菜单/1X（`want_1x`）、场景复杂度突变、抖动、WGC dup | 启动/过渡期观测必须冻结；生命周期事件要有明确 k 策略（冻结/重置）与事件标记 | 部分 |
| D11 | **显示目标与 VRR**：`C' = C(1−C/3600)`（120→116）、VRR 下沿 48、`rpp`/`flip`、`present` 同步模式、LFC | "贴顶"= 输出贴 C' 且每 vblank 一帧；验收必须看翻转间隔分布而不是 1 s 均值 | 部分（缺翻转级埋点） |

## 3. 动态自适应操作清单：成本与反应时间

### 3.1 控制回路的真实时钟（代码事实）

- `stage_pacing()` 每批循环都调用（`host_run_win.cpp:348`），但自动档所有控制逻辑（FSM tick、
  KSelector `Update`、legacy planner/guard/probe、pace publish）都在 `if (tn - h.ctl_ms >= 50.0)` 内
  （`host_pacing_win.cpp:137-140` 起，至 ~755 结束）→ **控制面 20 Hz（50 ms 量化）**；固定档分支是 100 ms。
- `KSelector` 的窗口常数按 50 ms 节拍折算：启动稳定期 800 ms = 16 tick；升 hold 600 ms = 12 tick；
  降 hold 800 ms = 16 tick；校验窗 1.2 s = 24 tick；`kSkipTicks=3` = **150 ms**（仅 3 个 tick）。
- 采样：`sm.frameMs = h.iv_in.last()`（`host_pacing_win.cpp:499-502`）—— `iv_in` 每批 push 一次
  （`host_present_win.cpp:1182`），但每 50 ms 只取**最后一条**：
  - 60 fps 输入（16.7 ms/批）时每 3 帧才被采 1 帧 → **漏采样/混叠**，hitch 在采样间隙里不可见；
  - KSelector 内部 EMA `α=0.1`，按 20 Hz 采样 ⇒ 时间常数 ≈ 0.5 s（不是 10 个输入帧）；
  - `out = (count+1)·in` 用的是这个 EMA 反推值；`out_meas` 是 1 s 窗，只用于日志；`sm.execMs=0`（未接）。
- `stage_window()` 的 1 s 窗（`host_window_win.cpp:39`）在循环内按"距上次 ≥1000ms"触发，不保证整秒对齐；
  `perf_consumer.csv` 每 10 个窗口（约 10 s）。

### 3.2 操作成本表（O1–O14）

> 成本列：**实测** = 2026-12-21 复现台数据；**代码事实** = 源码确定；**未知** = 必须先埋点再测。

| # | 操作 / 位置 | 执行者/域 | 成本 | 生效延迟（到"用户可见"） | 风险/备注 |
|---|---|---|---|---|---|
| O1 | 输入帧间隔采集：`iv_in.push` / 20 Hz 读 `last()` | consumer 呈现线程 | 代码事实：单条 push；读为 O(1) | 观测滞后：50 ms 抽样 + EMA τ≈0.5 s | **抽样混叠/漏 hitch**（D7） |
| O2 | KSelector 判定 `Update()` | consumer 20 Hz | 纯计算 <µs；但节拍 50 ms | 决策最早在下一个 50 ms tick | 时间常数是 tick 的整数倍；改窗口先改节拍/计量单位 |
| O3 | `h.fg.set_interp / set_enabled` | consumer | 代码事实：字段级；`own_presenter_set_k` 只改 `p->k`（+printf），返回 clamp 标志 | **下一批 Execute 前**由 `host_present_win.cpp:738` 下发；Display 上屏再加在飞批 | count 变化可能触发 XeFG 路径变化（1↔2 历史 re-init，现被 `MGPU_XEFG_LIVE_NO_REINIT` 抑制） |
| O4 | `ctl.set_fixed(nk)` + `ctl.publish` + `df_lim_k=nk` | consumer 20 Hz tick 内 | 共享内存写，µs 级 | producer 在**下一 Present** 读到；若 tick 边界差 ⇒ ≤50 ms + 1 游戏帧 | 只在 `h.k_auto` + `!fg1x` + RUN 行；其他分支可能覆盖 `df_lim_k` |
| O5 | `pacer_set_k → VblankPll::set_period_ns` | consumer 呈现线程（每次 Present 调 `pacer_set_k`） | 代码事实：`locked_=false; next_=0` | 失锁→重新 `observe` 才恢复；PLL τ≈0.5 s@120Hz（64 格） | base env `MGPU_PACER=0` 未启用 → **相位连续性未测**；应改"格子+步长" |
| O6 | 生产者重算 tick：`ProducerLimiter::on_frame` | producer（游戏 Present 内） | 代码事实：`tick=max(fg_tick,cap_tick)`；`set_tick` 变更即 `next_=0`、`resets_++` | 当帧即时；但若 `next_=0` ⇒ 当帧不等待（收紧漏放一帧/放宽突发） | E1 实测：每次 k 改变 `resets +1`；`dmax_us` 1.25–1.55× tick |
| O7 | 生产者等待 `wait_until_us` | producer Present 钩子（阻塞游戏线程） | **代码事实**：每次 wait `CreateWaitableTimerExW` + `WaitForSingleObject` + `CloseHandle`，末段 ≤1 ms **忙等**（CPU 100%）；单次上限 50 ms | 一次性阻塞、**不可被新 tick 打断**：新 tick 要等旧 sleep 睡完（≤旧 tick+1 帧） | 实测 k3@1080p `wait_p50≈23.6 ms`；`dmax_us` 尖峰；需改可中断/切片等待（并缓存定时器句柄） |
| O8 | 生产者发布/commit（`after_present(end_us)`） | producer | 含在 `acc_p50`/`work_p50`；`anti_burst` 默认开（commit 跳格保相位） | `end_us` 作为下一帧 `begin`；`present_seq` 递增供 consumer 判活 | `work` = 上一帧发布结束→本次 Present 入口（不含本次 wait）；可被 harness 自身节奏/睡眠污染 |
| O9 | consumer k 生效 & 过渡（`own set_k`） | consumer | 实测 1080p 切 k 后输入/输出在 **1 个 1 s 窗**内回到新稳态（分辨率上限 1 s） | 决策→生效 ≥1 批；→显示再加在飞批 | 过渡期 `in/out` 混合是 Phase-1 探针全失败的直接原因；精确批数**未知**（需 trace） |
| O10 | XeFG Execute（消费卡 GPU） | consumer | 实测：1080p k2=6.1–7.3 ms、k3≈12.7 ms；4K k4=28–32 ms、k5=27–36 ms、k6=36 ms（每批） | 预算 = `k/C`（16.7/25/33.3/41.7/50 ms） | **4K k=4 余量仅 1–5 ms**（边界）；`execMs` 已于 P0 接入（见 §5.2） |
| O11 | 批呈现 / 显示 | consumer + 面板 | 实测 `present` 墙钟≈批周期（阻塞等显示：k2@1080p 15.8 ms/16.7；k3 23.4 ms/25） | k 帧按 vblank 连续显示；VRR 跟随 | 缺翻转级时间戳；`flip/rpp/vper` 仅 1 Hz 窗均值 |
| O12 | 探针失败/撤销/退避 | consumer 20 Hz | 实测：一次失败探针使 `out_decl` 在 1 s 窗掉到 80–109；退避 3→6→12→60 s；Phase-1/8 探针保留率 ≈0 | 探针可见时长 ≥ hold 0.8 s + check 1.2 s（≈2 s 量级） | 每次失败 = 用户可见掉顶；20 Hz 量化下 check 只 24 tick |
| O13 | 捕获/配对/credit/ring | producer↔consumer | 实测：4K 默认 WGC `pair2` 100%（≤44fps 输入）；1080p 60fps WGC `dup 10–12/s`、`pair2 74–77%`，`dr≈8 ms`；stream 100% | WGC 有 ~1 帧/配对延迟与 dup；stream+FIFO 可 60 批/s | 捕获路径是独立容量地板（D5）；60fps 实验必须用 stream 或验证 WGC 配对 |
| O14 | 日志/遥测输出 | 各线程 | `printf` 每条 ms 级、`k sel` 在控制 tick 内（偶发）；`perf` 1 Hz / 10 s；无每批日志 | — | 无时间戳、无批级事件、JSONL 路径默认 CWD；`flush` 时机不明确 |

### 3.3 端到端反应时间预算（把常数换成时间）

```
T_观测  = 50ms 抽样量化 + EMA τ≈0.5s（或 out_meas 1s / producer cap 1s）
T_决策  = hold 0.6–0.8s 或 check 1.2s（20Hz tick 整数倍）；boot 0.8s
T_应用c = ≤1 批（k/C）到下一批 Execute；再到显示再加 (q+1) 批
T_应用p = ≤50ms 控制节拍 + 1 个游戏帧 + 旧 sleep 剩余（≤旧 tick）
T_在飞  = (q+1) 批（q 未埋点；观测过渡约 1 s 级 → 至少数批）
T_收敛  = 实测 1 个 1 s 窗量级（1 Hz 上限；真值未知）
=> 一次失败降探针的用户可见时长 ≈ 0.8s + 1.2s + 过渡 ≈ 2s 量级（实测每窗掉 80–109）
=> 负载阶跃 → k 变化：实测 1–2 s（1 Hz 窗）；且多数 Probe 因校验窗污染不保留
```

### 3.4 尚未测的成本/延迟（必须埋点后才能回答）

- O6/O7：`set_tick→下一帧实际间隔` 的批级阶跃响应；`wait_until_us` 单次调用开销（含定时器创建/关闭/忙等）；
  收紧时漏放概率、放宽时突发量。
- O3/O9：`k_sel 决策 → 下一批 Execute 生效 → 首个新 k 批上屏` 的批数/毫秒；XeFG `set_interp` 在 count 变化时
  是否重建/额外执行成本；`k=2↔3` 边界实际行为。
- O5：`pacer_set_k` 后失锁帧数、相位误差、`pacer_late` 增量（需 `MGPU_PACER=1` 或 own presenter pacer）。
- O11：翻转间隔分布（p50/p99/max、是否有重复帧/跳格/长间隔）；换档瞬间相邻 vblank 间隔。
- O13：WGC/stream/transport 端到端延迟分布与 dup 原因；credit/in-flight 实际深度 q。
- 生产端能力信号：`work` 受游戏自身节拍睡眠污染（harness 单线程），需 shim 分点（Present 入口/禁止等待结束/
  返回 + GPU fence）才能得到"不受限帧器影响"的能力估计。

## 4. 设计层面的遗漏与风险清单（按严重度）

1. **控制节拍与显示节拍不同源**：20 Hz 控制 tick 相对 vblank/批网格有 0–50 ms 随机相位；所有时间常数/校验窗
   都是"50 ms 的整数倍"。→ 改成"以批为单位"（每 N 批/事件触发），或至少记录 tick 相位并把窗口改为批计数。
2. **切换过渡未从观测里剔除**：校验窗 `kSkipTicks=3`（150 ms）远小于实测过渡（~1 s）→ 必然读到混合值误判。
3. **观测自指**：`in≈C/k` 同时代表"限帧器在压"与"游戏恰好在 C/k"；必须引入独立能力证据
   （限帧器 wait 占比/裁剪量、渲染侧 work 或 shim 能力信号、或消费卡 exec 模型）。
4. **两侧执行器顺序/非对称性**：k↓ 必须"先能力确认再切 k"（限帧器不能提速）；k↑ 应"先切消费端再放慢输入"；
   目前只有 legacy 升向做了预限帧，KSelector 路径两个方向同时写 `nk`。
5. **失败代价未进入策略**：已有时间退避，但未把"可见掉顶代价"作为约束；单步下降+失败探针会在非单调可行性
   （每批固定开销/批率上限）下卡在高 k（Phase-1 hz60 卡 k=5）。
6. **场景/生命周期没有状态化的冻结/重置规则**：启动（0.8 s 太短，观测被过渡污染导致 up 过头）、布局重置、
   菜单/1X、场景复杂度突变（`want_1x`/scene-cut/自身 MV 缺失）都要与换档状态机明确交互。
7. **验收指标缺显示真值**：`C'`/`out` 不足以判"无感"；需要翻转级连续性与重复/跳格计数。
8. **日志路径/可复现性**：`host_metrics.jsonl` 默认 `host_metrics.jsonl`（CWD）而非 `MGPU_LOG_DIR`；
   `k sel` 无时间戳；producer/consumer 时间轴未统一（都可用 QPC，但未落盘）。

## 5. 遥测埋点审计

### 5.1 现有遥测能回答什么

| 来源 | 字段 | 粒度 | 能回答 | 限制 |
|---|---|---|---|---|
| `[host] rate=`（`host_window_win.cpp:245`） | in/psup/out_decl/out_meas/flip/rpp/present p50/p99/max/k/ivp50/ivmax/vper/pll/corr/band | 1 s 窗（不齐秒） | 稳态均值、粗过渡 | 不能定位换档批；`out_meas` 对短掉顶不敏感 |
| `[host] loop:` | 批分解 prep/submit/present/other(idle/work/aw/gs/dr)/批率 | 1 s 窗 | 谁在阻塞、阶段均值 | 只均值，无每批分布/队列 |
| `[perf] 10s` / `perf_consumer.csv` / `perf_producer.csv` / `perf_stage.csv` | batch/out/decl/k/in、starve/drainfail/pairmiss、GPU 段均值 | 10 s（stage 1 s） | 长期稳定性/丢失计数 | 太粗；不关换档 |
| `host_metrics.jsonl`（`MGPU_HOST_JSONL`） | 每秒 JSON（vrr/out/p50/p99/pmax/over_supply/lfc/v4late/pll/corr…） | 1 s | 归档回放 | **默认写 CWD**；字段不含批级/事件 |
| `[host] k sel:` | from→to/reason/presented/target/backoff | 事件（无时间戳） | 换档序列 | 无时间戳、无输入向量、无生效确认 |
| `[own] set_k` / `[own] live` / `[own] gpu: exec` | k/interp/cap_k、exec ms | 事件/约 1 s | k 应用路径、exec 数量级 | exec 非每批序列；无 set_k→Execute 时间差 |
| producer `xm:`（`xess_mfg_producer_metrics.jsonl`/日志） | tick/engage/dlk/cap/k/resets/dlkchg/dmax_us/frames/limcalls/work_p50/wait_p50/acc_p50 | 1 s | 限帧器行为/重置/尖峰 | 均值，不能复现每帧 wait/allow/next |
| `[pair2]` / `[perf]` starve/drainfail | 配对/饥饿/丢失 | 1 s / 10 s | 链路完整性 | 无 drop 帧号/时间 |
| `[diag3]` / `[gpu] prep/pres` | MV/depth 指针/像素判据、GPU 分段 | 约 1 s 采样 | 伪影归因 | 采样稀疏 |

### 5.2 缺口与优先级（建议先做 Phase-0，只观察不改行为）

**P0（没有这些就无法做控制算法/验收实验）**
1. **统一事件日志（QPC µs 时间轴，producer+consumer 同一时钟）**：`k_sel_decision`（输入向量：now, k,
   iv_raw, iv_ema, out_est, exec_ms?, flags）、`k_apply_request`（to）、`k_apply_effective`（首个以新 k 执行的批）、
   `k_display_first`（首个新 k 族上屏）、`probe_start/undo`、`lim_tick_change(old→new,df_lim_k)`、
   `pace_publish(gen)`、`layout_reset/session_phase`、`startup_warmup_end`。每条一行 JSON/CSV，环境开关默认关。
2. **consumer 每批 trace（`MGPU_PACING_TRACE=<path>`）**：t_qpc_us、batch_seq、k_req、k_applied、in_iv_raw_ms、
   iv_ema_ms、out_est、batch_period_ms、prep_ms、submit_ms、exec_ms（GPU query 每批）、present_begin/end、
   flip_sync_qpc_us、flip_count_delta、refresh_count_delta、starve/drainfail/credit_wait 增量、skip/late、
   pll_locked、buf/slot/queue_depth。内存 ring 写入，1 Hz 或退出时落盘（避免逐批 I/O/printf）。
3. **producer 限帧器每帧 trace（`MGPU_LIM_TRACE=<path>`）**：t_us、frame_seq、df_lim_k、pace_k、tick_us、
   next_us、allow、wait_until_us、wait_actual_us、resets_delta、work_us（begin→endw）、publish_end_us、
   游戏 present 入口时间。用于测 `set_tick` 阶跃、漏放/突发、旧 sleep 拖尾。
4. **显示真值（翻转级）**：在 own presenter 每次 `Present` 或按批读取 `GetFrameStatistics` 的
   `SyncQPCTime/SyncRefreshCount/PresentCount`，输出每个上屏帧/批的翻转间隔（或直接记录间隔直方图与
   max/p99、重复帧计数）；验收"无感"必须用它。
5. **`execMs` 接线 + 每批 exec**：把每批 GPU query（Execute 起止）写入 trace 并进 `KSelector::Sample.execMs`
   （`k_sustain`）；同时修正 `[own] gpu: exec` 只给单点读数的现状。
6. **落盘路径统一**：`host_metrics.jsonl` 默认放 `MGPU_LOG_DIR`；producer/consumer/run_meta 同目录；
   记录二进制版本/commit/环境变量快照（run_meta 已有部分）。

**P0 实现与开启方式（2026-12-21 已落，默认全关）**

| env | 文件（`MGPU_LOG_DIR` 下，或 env 值给绝对/相对路径） | 内容 |
|---|---|---|
| `MGPU_PACING_TRACE=1` | `pacing_trace.csv` | consumer 每批 trace：`t_us,batch_seq,frame_id,k_req,k_applied,in_iv_ms,iv_ema_ms,out_est,batch_period_ms,prep_ms,submit_ms,exec_ms(exec_seq),present_ms,present_begin_us,present_end_us,fs_sync_us,fs_refresh,fs_present,vper_batch_us,starve,drainfail,pairmiss,acq,credit_stall,skip,late,pll,df_lim_k,k_target,bufs,ring_avail,hr,flags` |
| `MGPU_EVENT_TRACE=1` | `events_consumer.csv` | `t_us,kind,detail`：`k_sel_active` / `k_sel_decision`（每 50 ms，含 raw/ema/exec_ms/reason）/`k_apply_request`/`k_apply_effective`（首个以新 k 执行前）/`k_display_first`（首个新 k 批成功 Present）/`k_sel_restart`/`layout_reset` |
| `MGPU_LIM_TRACE=1` | `lim_trace.csv` | producer 每帧限帧器 trace：`t_enter_us,t_after_us,frame_seq,df_lim_k,pace_k,tick_us,next_before_us,next_after_us,wait_req_us,wait_act_us,resets,work_us,engage` |
| （随 `MGPU_LIM_TRACE` 自动或 `MGPU_PROD_EVENTS=1`） | `events_producer.csv` | `lim_tick_change` / `lim_dlk_change` / `lim_pace_change`（含 old/new/resets/next） |
| 默认（无需 env） | `host_metrics.jsonl` | 已改为默认落 `MGPU_LOG_DIR/host_metrics.jsonl`（`MGPU_HOST_JSONL` 仍可覆盖路径/关闭） |

实现要点：`include/mgpu/runtime/trace_sink.h`（内存缓冲 128 行 / 1 Hz 落盘，mutex，零逐批 printf）；
consumer 每批 trace 在 `stage_present` 末尾统一采样（含每批一次 `GetFrameStatistics` 差分 → `fs_sync_us/fs_refresh/fs_present/vper_batch_us`）；
`exec_ms` 来自 `own_presenter_win.cpp` 新增的 **16 槽环形 timestamp query**（`own_presenter_execute` 写执行前后时间戳，
present 首帧 copy list `ResolveQueryData`，后续 present 用 `p->fence` 完成判定后 Map 读回、无额外等待；样本比当前批滞后约 1–3 批，`exec_seq` 给出所属批号），
并已接入 `KSelector::Sample.execMs`（`k_sustain`；事件日志里可见 `exec_ms`）。
验证：`exp64_T_trace01/trace02`（1080p nodata + stream）四类文件行数/列数校验通过，`k_apply_request/effective/display_first` 链路可见。

**P1（用于能力估计/定位限制）**
- 渲染侧能力信号：shim 在 Present 入口/sleep 结束/返回 + GPU fence 完成时间戳（与"我们的 wait"分离）；
- credit/在飞深度：每批 in-flight 数、credit wait 时间、ring 槽位占用；own presenter 缓冲/翻转队列深度；
- 捕获路径计时：WGC/stream 取帧等待、配对延迟、dup 原因标记（区分"生产者没发"vs"消费者没取到"）；
- 调度事件：线程切换/CPU 抢占导致的 >1×tick 尖峰（与 `dmax` 对齐）。

**P2（离线模型/回归）**
- 固定档 x 分辨率 x 负载的 `exec(k)` 与 `work` 扫表（建立消费卡容量模型与生产端上限表）；
- XeFG 内部 `set_interp`/count 变化耗时与是否有 re-init（结合 `[own] unlock` 行与 trace）；
- VRR/翻转间隔直方图（真实观感验收）。

### 5.3 当前问题 × 指标是否足够

| 想回答的问题 | 现有遥测 | 缺什么 |
|---|---|---|
| 稳态是否贴顶、k 是否最小 | ✅ 1 s 均值 + k 路径可判 | 无（可继续用） |
| 谁在限制（game / producer / consumer / capture） | ⚠ 需拼 `psup/in/out_decl/present/dr/work` 多源 | 同时间轴 + 每批 exec/work + 能力信号 |
| 换档反应时间（决策→生效→上屏） | ❌ | P0-1/2/3/4 |
| 换档瞬间是否无缝（重复/跳格/长间隔） | ❌（1 s 均值会掩盖） | 翻转级间隔 + 每批 trace |
| 一次探针失败的用户可见代价 | ⚠ 只能看到 1 s 窗 `out_decl` 掉 | 事件时间戳 + 每批 out/display |
| 限帧器是否在压 / 是否有余量 | ⚠ `wait_p50` 1 s 均值；`in≈C/k` 自指 | producer 每帧 wait/allow + 渲染侧能力 |
| k=2↔3 / count 边界是否 re-init、耗时 | ⚠ 只有日志文本 | 事件 + 批级 trace + XeFG 状态事件 |
| 相位是否连续 / pacer 是否失锁 | ⚠ `pll` 字段存在但 base env 未启用 | 启用 pacer + 每批 `pll/next/corr` + 翻转间隔 |

## 6. 下一步建议（顺序）

1. **冻结控制策略改动/停止实验**，先落 §5.2 **P0 埋点**（全部 env 开关默认关，内存 ring→落盘；开销预算
   <1% CPU、零逐批 printf）。同时把 `host_metrics.jsonl` 路径修到 `MGPU_LOG_DIR`。
2. **定义度量协议**：为每个控制动作规定 `request → apply → effective → display` 四个时间戳与期望断言
   （例：`apply_effective_batches ≤ 2`、`transition_vblank_max ≤ 2`、无重复/跳格）。
3. **用短基线验证埋点**（固定 k + auto k 各 1–2 条，1080p/stream 可控环境），把 §3.2 的"未知"补成实测值。
4. 然后再回到算法设计：按批计数的决策窗 + 过渡冻结；独立能力估计器（render 供给 / consumer exec）；
   两侧执行顺序；`k_sustain`；限帧器 `next_` 保留 + 可中断等待；pacer 格子+步长；失败探针代价约束。
5. 最后做"无感"验收：翻转级间隔分布 + 换档事件时间线。


