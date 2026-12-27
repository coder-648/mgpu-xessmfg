# 64. 双卡链路动态自适应 —— 目标函数、无感条件与复现台实验设计

> 2026-12-21。承接 [63](63_DUALGPU_ADAPTIVE_STATE_AND_NEXT.md) §3（未决问题）与 §4（议程）。
> 本文定义"双卡链路动态自适应"的目标函数、可行性域、无感切换的充分条件与破坏源、
> 观测体系、状态机草案，以及复现台实验矩阵（E1–E5）。**复现台实验结果见 §8**。
>
> 平台：复现台（`run_pbz_replay_win.py`）= `fr_harness.exe`（可编程输入帧率 `HARNESS_HZ` /
> `HARNESS_HZ_SCRIPT` / `HARNESS_HZ_JITTER` / `HARNESS_HZ_SEED` 的"假游戏"，渲染卡 NV 3080Ti）
> + `mgpu_vrr_host.exe`（消费卡 AMD 6750GRE，own presenter + XeFG，auto k = `MGPU_HOST_FG_K=0`）
> + PBZ 原始数据集 `E:\mgpu_dataset\pbz_slraw_20261221_052643`（`--raw-sl 0`）。

## 1. 设计主张（结论先行）

1. **k 是"离散保险倍数"，不是速率旋钮。** 稳态 `out = min(k·F_game, C')`；k 的最小可行值由
   游戏能力的**尾部**决定：`k* = ceil(C' / F_game_tail)`，不是瞬时 `F_game`。
   逐帧按瞬时 `F_game` 选 k 会把系统永远放在"余量=0"的边界：下一次抖动即掉顶、再被选回来 → 周期性换档。
2. **"逐帧换挡"在现有 XeFG 批语义下不可达。** 输出原子是"一次 host Present = 一批 k 帧 = k 个 vblank"，
   k 在一批内恒定 ⇒ 最小换档粒度 = **1 批 = k 个 vblank**（k=4@120 → 33.3 ms），
   生效延迟 ≥ **(q+1) 批**（q = 在飞批数）。目标形态应是**快速反应时区**（1–2 批量级），
   帧间波动由**连续量**（输入限帧器周期/相位、小缓冲/在飞深度）吸收，而不是换 k。
3. **"切换无感"可以严格成立（工程问题，不是物理限制）。** 1/C、k/C、(k±1)/C 都是同一 vblank 周期的
   整数倍 ⇒ 换档点落在 vblank 格上时相位可**精确保持**；批内第 i 帧的显示时刻
   `t0 + i·(k/C)/k = t0 + i/C` 与 k 无关。只要：(a) 换档点在批边界且对齐 vblank 格；
   (b) 相位连续（pacer 锁"vblank 格 + 步长 k"，而不是锁周期 k/C）；
   (c) 过渡批不 starve、XeFG 不 re-init，切换在数学上不可见。
4. **当前实现的三个破坏源**（代码证据见 §4）会让切换瞬间变可见：
   `RateLimiter::set_tick` 变值清 `next_`、生产者 sleep 一次性阻塞、`VblankPll::set_period_ns`
   直接失锁重找相位；另有 XeFG `count 1↔2`（k=2↔3）re-init 与升降顺序问题。
5. **观测缺一个"不可见的渲染侧能力信号"。** 限帧器在压时输入节拍被钉在 C/k、**不含游戏能力信息**；
   目前只能靠"降探针"试，探针失败 = 用户可见的 1–1.2 s 掉顶（成功率再高也有可见代价）。
   需要渲染卡侧非侵入信号（shim 在 Present hook 分点/GPU fence），把盲探变成"先验证再单步切"。

## 2. 目标函数与可行性域

```
目标：在任意时刻，屏幕以接近 C 的刷新率连续输出（每 vblank 一帧、无重复/无跳格/无长间隔），
     且所用 k 最小（= 最高原始帧率 + 最低延迟 + 最少插值/消费卡开销）。

稳态关系：out = min(k · F_game, C')，  C' = C·(1 − C/3600)（120Hz → 116fps，VRR 目标余量）
可行域：  k ∈ [ceil(C' / F_game_tail), k_max]   （k_max=6，minCount=1 暂不接 1X）
```

两个失效方向（对应两种量）：

| 侧 | 条件 | 结果 | 唯一手段 |
|---|---|---|---|
| 欠供（game-bound） | `k·F_game < C'` | out = k·F_game < C'，面板 VRR 降刷新（仍连续，但掉顶） | **升 k**（或等游戏恢复）；限帧器无法提速 |
| 超供（limiter-bound） | `k·F_game > C'` | 限帧器把输入钉在 `C'/k`，out≈C'；**有余量** | 可**降 k**（探针），换来更高原始帧/更低延迟 |

要点：
- 限帧器余量 `s = 1 − C'/(k·F_game)` 是"抖动保险"：F_game 帧间波动只要不超过 s 就被限帧器相位吸收，
  屏幕仍每 vblank 一帧。k 选得越小，s 越小 → 越接近可见掉顶。k 的正确取值是 **F_game 的低分位**
  （P95/P99 或 hiccup 余量），而不是均值/瞬时值。
- 超过不必要的大 k 是纯浪费：延迟随 k 增大（63：k3 48/65ms、k4 48/65ms、k5 56/77ms marker→capture→Present）、
  消费卡 exec/k 占用上升、插值帧更多。
- 因此自适应 = **慢变量：k（追场景/负载等级，秒级、带驻留与退避）+ 快变量：连续量（限帧器相位 + 缓冲深度）**。

## 3. 批原子与换档下界（"逐帧换挡"为什么不可达）

- 一次 host Present 提交一个 k 帧批（XeFG 一次交出 k 帧；`host_pacer_win.cpp` 的网格 `k/C`；
  `BatchScheduler` 的 `min_gap = k/C_max`）。k 在一批内是常量 ⇒ **换档只能发生在批边界**：
  最小换档间隔 = 1 批 = `k/C` 秒。
- 决策到生效要等已进入 flip 队列的在飞批（q）显示完 ⇒ **生效延迟 ≥ (q+1) 批**。
  例：k=4@120、q=1 → 最坏 2 批 = 66.7 ms；k=2@120 → 2 批 = 33.3 ms。
- 结论：把"响应时间"以帧计（≤1 帧）来要求换档没有意义；自然的设计粒度是**批**，
  "快速反应时区"目标 = 1–2 批（30–70 ms）内完成换档且过渡批不可见。
  1 帧级瞬态（游戏 hiccup）应由连续量吸收（余量/缓冲），不能靠换 k。

## 4. 无感切换的充分条件与破坏源

无感三条件（显示侧真值）：
1. **换档点落在 vblank 格上**（批起点对齐 vblank 边界）；
2. **相位连续**：新旧周期都是 vblank 周期的整数倍，网格相位不变即可（无需重新锁相）；
3. **过渡批不 starve / 不 re-init**：新 k 的第一批输入按时到位、XeFG 不重建 context。

当前实现与这三条的冲突点（代码位置为本次核对）：

| # | 破坏源 | 代码证据 | 表现 |
|---|---|---|---|
| 1 | `RateLimiter::set_tick` 变值即 `next_=0` | `include/mgpu/core/rate_limiter.h:24-28`（`resets_++`） | 收紧时下一拍 allow 恒真（漏放一帧）、放宽时立即放行（突发）；producer 日志 `resets/dlkchg/dmax_us` 可观测 |
| 2 | 生产者 sleep 一次性阻塞 | `src/transport/xm_producer_win.cpp:441-456`（`wait_until_us(st.wait_until_us)`） | 新 tick 要等旧 sleep 睡完才生效（~wait+1 帧）；升/降向都不对称 |
| 3 | `VblankPll::set_period_ns` 直接 `locked_=false` | `include/mgpu/runtime/vblank_pll.h:43-49` | 每次换 k 后网格失锁、重找相位（本可保相位：只需改步长） |
| 4 | XeFG `count 1↔2` 可能 re-init | 63 §3.2；当前管线有 `MGPU_XEFG_LIVE_NO_REINIT=1` 抑制日志（需逐 run 核对 `[own] unlock: ...` 行） | k=2↔3 边界要单独验证（re-init 时长/是否丢帧） |
| 5 | 升降顺序 / 预限帧 | `src/runtime/host_pacing_win.cpp:471` 注释（只写了升向"先预限输入再升 k"） | 升 k：输入目标变慢（C/k→C/(k+1)），先切消费端再放慢输入；降 k：输入目标变快（C/k→C/(k−1)），**必须先确认游戏能到**，否则换档后掉顶再撤销 |
| 6 | 切换瞬间"能力测量"被污染 | 见 §8 预实验：k 降后 1s 窗里 `in` 混着旧 k 的 30fps，`out=(k)·in` 误判 → 误撤销 | 校验窗/EMA 必须跳过在飞批，按批计数而非毫秒 |

## 5. 观测清单与能力估计缺口

现有观测（复现台可解析，**无需改码**）：

| 量 | 来源 | 粒度 | 用途 |
|---|---|---|---|
| `rate=... in/out_decl/out_meas/flip/rpp/present p50/p99/max/ivp50/ivmax/vper/pll/corr` | consumer `harness_consumer.log` | 1 s 窗 | 输出/输入/显示节奏/相位 |
| `k sel: a -> b (up/probe/undo; presented ... backoff ...)` | consumer 日志（夹杂在 1s 窗之间） | 事件（1 s 定位） | 换档时刻/原因 |
| `[perf] 10s ... starve/drainfail/acq/pairmiss`、`perf_consumer.csv` | consumer | 10 s | 饥饿/失配计数 |
| `xm: ... tick= engage= dlk= cap= k= resets= dlkchg= dmax_us= ...` | producer `xess_mfg_producer.log` | 1 s | 限帧器 tick/engage/重置/最大间隔（E1） |
| `[host] pacer: k -> period=...`、`[own] pacer: skips waits` | consumer | 事件/1 s | 网格周期与滑动 |

缺口（需改码，Phase-2）：
- **每批时间戳 trace**（`MGPU_PACING_TRACE`：t_ms、k、iv_ms、out_est、batch/present 时长、skip/starve 增量、flip 时刻）
  —— 用来精确测 T_react（批数）与过渡批连续性；
- **渲染侧能力信号**（shim 在 Present hook 分点：进入/限帧 sleep 结束/Present 返回 + GPU fence 完成）
  —— 区分"游戏自身周期"与"我们的 wait"，使降档前可预测（消除可见探针）；
- 消费卡 `execMs` 接线（`k_sustain`，当前 `sm.execMs=0`）。

## 6. 状态机 v3 草案（参数待 E1–E4 数据）

保留 v2 骨架（稳/升/降探针/撤销退避/冻结），改动方向：
- **窗口按批计**：跳过 `q+1` 在飞批，再观测 `N` 批（N=3..6），替代 600/800 ms hold、1.2 s check；
- **升降时序分离**：升 k 先切消费端再放慢输入；降 k = 渲染侧能力预测通过 → 单步切；
- **`k=2↔3` 保护**（re-init 边界）；
- **冻结/1X**：`minCount=0` 与 `own realOnly` 同状态机；`k_sustain = execMs/k ≤ 1/C · frac` 作为升 k 上限。

## 7. 复现台实验设计

### 7.1 平台与可控变量

- **输入源（自变量）**：`fr_harness` 的合成输入帧率 = 双卡中的 `F_game`，可脚本化：
  `HARNESS_HZ=<f>`（恒定）、`HARNESS_HZ_SCRIPT="hz:ms,hz:ms,..."`（循环分段）、
  `HARNESS_HZ_RAND="lo:hi:seg_ms"`（随机剧烈波动，见 §8.8）、
  `HARNESS_HZ_JITTER=<pct>` + `HARNESS_HZ_SEED`（确定性抖动）。
  生产端负载/分辨率：`MGPU_HARNESS_NODATA=1` + `HARNESS_W/H`（→ `--w/--h`，需 `prod_base.bat` 透传）。
- **控制变量（固定不变）**：数据集 `pbz_slraw_20261221_052643`、`--raw-sl 0`、consumer 配置
  （`run_pbz_replay_win.py` 的 BASE_ENV/PURGE）、`MGPU_HAS_LIMITER=1`、`MGPU_K_SELECTOR` 默认开、
  同一台机器/同一次会话串行运行（禁止并发，避免 GPU 共享干扰）。
- **有效性过滤**（任一不满足则该 run 作废重跑）：`pair2 strict 100%`、`drainfail=0`、`sess ConnectedRun`、
  无 `DEPTH/MV fail`、`exec ok/fail` 全成功、启动期（前 ~6 s）不计入稳态指标。
- **重复**：稳态类实验每点 1 次（每次 20–30 s 稳态样本充足）；关键 A/B 点 2 次看一致性。

### 7.2 指标定义

| 指标 | 定义 | 来源 |
|---|---|---|
| `k*`（理论最小） | `ceil(116 / F)`：F=60→2、40→3、29.5→4、24→5、20→6 | 计算 |
| `k_end` | 稳态末端 k（最后 10 s 不变） | 日志 k / `perf` |
| `k_dev` | `k_end − k*`（0=最优；>0=偏保守） | 计算 |
| `churn` | 稳态段（启动 8 s 后）`k sel` 事件数（振荡指标） | 日志 |
| `out_meas` | ΔPresentCount/Δt（RTSS 口径） | `rate=` |
| `out_decl` | `in_hz × k`（名义） | `rate=` |
| `drop` | `out_meas < 110` 的 1 s 窗占比（掉顶率，C'=116，±5% 容差） | `rate=` |
| `p99/max` | 每秒 present 时长 p99/max（批间隔连续性代理） | `rate=` |
| `vper` / `rpp` | 真实 vblank 周期 / 每次 Present 的刷新数 | `rate=` |
| π 限帧器 | `tick_us`、`engage`、`resets`、`dlkchg`、`dmax_us` | producer `xm:` |
| `ivp50/ivmax` | 输入帧间隔中位/最大 | `rate=` |
| `T_react` | 负载阶跃时刻 → 首个对应 `k sel` 事件（Phase-1 为 1 s 网格精度，Phase-2 精确到批） | 脚本+日志对齐 |
| `T_settle` | 阶跃时刻 → 输出/输入恢复到新稳态（连续 2 窗满足） | `rate=` |

### 7.3 E1 生产者限帧器阶跃响应（P0：用现有 producer 1 s 遥测）

- **假设**：k 改变 → `tick` 立即按新 k 重算，但 `resets/dlkchg` 增加；`dmax_us` 出现一次 ~旧 tick 或漏放；
  输入需要 1–2 个输入周期才落到新目标（`ivp50` 台阶）。
- **设计**：固定输入率足够高（`HARNESS_HZ=60`），auto k（k* = 2）；从初始 k=4 的降探针序列
  （4→3→2 若成功）逐秒读 `in_hz/ivp50` 与 producer `tick/engage/resets/dlkgchg/dmax_us`；
  对照固定 k=2/3/4 的同输入（稳态 tick 与 iv）。
- **判据**：降档后 `ivp50` 应在 ≤2 个输入周期内到 `新 k/C`（±5%）；`dmax_us ≤ 1.5×旧 tick`；
  无 `resets` 场景（同 k 重复下发）不应增加。

### 7.4 E2 消费端换档与显示连续性（P0 可测部分 + Phase-2 trace）

- **假设**：换档批在 `rate=` 的 `present p99/max` / `vper` / `rpp` 上留下可辨瞬态；
  若 pacer 失锁，`pll` 掉 0 或 `vper` 抖动。
- **设计**：固定输入（各自略高于/低于阈值）分别测 `k*` 与 `k*−1` 固定档（A' 矩阵）；
  auto 档在恒流与阶跃下观察换档事件周围 1–2 s 的 `p99/max present`、`vper`、`flip/rpp`、`starve` 增量。
- **判据（待 Phase-2 精确化）**：无 `starve` 增量、`rpp≈0.98–1.02`、`vper` 不出现 `>1.5×` 跳变、
  `pll` 不出现失锁帧（`pll` 字段由 1=锁定）。

### 7.5 E3 pacer 保相位（Phase-2，需改造 `VblankPll`：格子+步长）

- A/B：现实现（`set_period_ns` 清锁）vs 改造（保持 vblank 格相位、只换 stride）。
- 指标：换 k 后直到 `pll=1` 的 1 s 窗数、`corr_ns` 收敛路径、`pacer_late` 增量、`vper` 最大偏差。
- 判据：改造后换 k 不掉锁、`pacer_late` 增量 0。

### 7.6 E4 端到端反应环（Phase-2 精确，Phase-1 粗测）

- 输入 `HARNESS_HZ_SCRIPT` 阶跃（如 60↔24、40↔29.5），auto k；测 `T_react`（1 s 网格）、`T_settle`、
  以及一轮内 `k` 的超调/撤销次数。
- 分解：观测（1 批）→ 决策（hold/check 批数）→ 应用（在飞批 q+1）；验证 (q+1) 批下界。

### 7.7 E5 无感验收矩阵（最终）

- `HARNESS_HZ` ∈ {20,24,29.5,40,60}（auto k）+ 阶跃/抖动场景；PASS = 全部有效性过滤通过
  且 `drop ≤ 1%`、无 `resets` 相关突发、换档事件数符合路径预期。
- 真机 PBZ 只做确认，不在本轮范围。

### 7.8 本轮（Phase-1）执行矩阵（无改码）

| run | 输入 | k | 目的 |
|---|---|---|---|
| `A_hz20/24/295/40/60` | 恒定 20/24/29.5/40/60 | auto(0) | 收敛到 k*？有无误撤销/振荡 |
| `A2_*`（实际为固定 k=4） | 恒定 20/24/29.5/40/60 | 固定 4 | ⚠ 见 §8.1：`cons_base.bat` 的 `MGPU_PRESENT_OWNER_K=4` 覆盖了 `--fg-k`，实为 k=4 对照 |
| `F_*`（补充） | 60/40/29.5/24/20 | 固定 k*（及 60/60-1 邻域） | 真正的固定档能力边界；需同时 `--extra MGPU_PRESENT_OWNER_K=<k>` |
| `B1_script_60_24` | `60:6000,24:6000` 循环 36 s | auto | 大幅阶跃升降档反应 |
| `B2_script_40_295` | `40:6000,29.5:6000` 循环 36 s | auto | 相邻档位（k=3↔4）边界 |
| `B2_legacy` | 同 B2 | auto + `MGPU_K_SELECTOR=0` | 旧路径对照 |
| `C_hz40_j12` | 恒定 40 + jitter 0.12 | auto | 抖动下误探针/振荡 |

> 固定档候选：hz60→k2；hz40→k3 与 k2；hz29.5→k4 与 k3；hz24→k5 与 k4；hz20→k6 与 k5。

## 8. 实验结果（2026-12-21，复现台）

执行：`bash /tmp/run_exp64_phase1.sh` + `/tmp/run_exp64_fixed.sh`（串行；单 run 15–34 s），
日志 `E:\mgpu_trackb_test\logs\pbz_replay\exp64_*\`（本文所有数字由 `analyze_pacing_replay.py` 从
`harness_consumer.log` / `xess_mfg_producer.log` 解析；脚本入库 `tools/perf/win/analyze_pacing_replay.py`，
用法 `python analyze_pacing_replay.py E:\mgpu_trackb_test\logs\pbz_replay exp64_`）。

### 8.1 执行清单与有效性

- 自动档 5 点（`A_hz20/24/295/40/60`，各 30 s 稳态）、固定档 7 点（`F_*`，12 s）、
  脚本阶跃 2 组（`B1_s60_24`、`B2_s40_295`，34 s）、旧路径对照（`B2_legacy`，`MGPU_K_SELECTOR=0`）、
  抖动 1 组（`C_hz40_j12`，`HARNESS_HZ_JITTER=0.12`）。
- **有效性**：全部 `pair2 strict` 100%，除 `A_hz40` 与 `B2_s40_295` 降到 97%（各 1 次 `gap=1`，
  出现在换档/过渡窗）；`starve=0`、`drainfail=0`、`exec fail=0`。
- **偏差更正（重要）**：原计划 `A2_*` 用 `--fg-k <k>` 做固定档对照，但 `cons_base.bat` 固定了
  `MGPU_PRESENT_OWNER_K=4`，own presenter 实际被锁 k=4（`own presenter live: k=4 (init, fixed)`），
  所以 `A2_*` 实为"固定 k=4"的 5 点对照；真正固定档由 `F_*`（同时覆盖 `MGPU_PRESENT_OWNER_K`）给出。
- **E3 未测**：base env `MGPU_PACER=0`，`vpll` 不工作（`rate=` 里 `pll=0` 是配置而非缺陷）；
  pacer 保相位 A/B 需 `MGPU_PACER=1` 或 own presenter pacer，留 Phase-2。
- **分辨率限制**：`k sel` 行无时间戳，只能按相邻 `rate=`（1 s 窗）定位（±1 窗）；E1/E4 的
  "批级"反应时间需要 Phase-2 每批 trace。

### 8.2 固定档能力边界（F_* + A2 k=4 对照；4K PBZ 复现台）

`C'=116`，`k*_game = ceil(116/F)`；每批预算 = k/C（ms）：

| 输入 F | k | out_meas | 输入 in | exec（消费卡，ms/批） | 输出判定 | 说明 |
|---|---|---|---|---|---|---|
| 60 | 2 | 86.6（默认 env） | 43.3 | 9.6 | ⚠ 生产端上限 | **不是 k=2 不可行**：4K 生产端每帧 ~22ms（≈44fps）；换 1080p/nodata + stream 后 out=**120.0**（见 §8.8） |
| 60 | 3 | 120.1 | 40.0 | ~15 | ✅ | 真实 k_min=3（默认 4K env 下） |
| 60 | 4 (A2) | 120.0 | 30.0 | 32.3 | ✅ | 限帧器钉 30fps |
| 40 | 3 | 120.0 | 40.0 | 15.2 | ✅ | k*=3 可行 |
| 40 | 4 (A2) | 119.8 | 29.9 | 32.3 | ✅ | — |
| 29.5 | 4 | 118.0 | 29.5 | 28.4 | ✅ | k*=4 可行 |
| 29.5 | 3 | 88.5 | 29.5 | ~20 | ❌ 欠供（预期） | 3×29.5=88.5<116；这正是"降过头"的掉顶形态 |
| 24 | 5 | 120.0 | 24.0 | 26.9 | ✅ | k*=5 可行 |
| 24 | 4 (A2) | 96.4 | 24.0 | 32.3 | ❌ 欠供（预期） | — |
| 20 | 6 | 120.0 | 20.0 | 36.4 | ✅ | k*=6 可行 |
| 20 | 4 (A2) | 80.0 | 20.0 | 32.3 | ❌ 欠供（预期） | k=5 计算值 100<116，未单跑 |

**结论**（已按 §8.8 修正）：可行性域 = 游戏供给约束 `k ≥ ceil(C'/F_game)` **且** 消费卡容量约束
`exec(k) + overhead ≤ k/C`（本台 4K 实测：k=4 exec≈28–32ms 对 33.3ms 预算余量仅 1–5ms）。
上表 `60/k=2 = 86.6` 是 **4K+PBZ 数据集配置下生产端（harness）自身每帧 ~22ms（≈44fps 上限）** 造成的，
不是 k=2 的消费卡上限；§8.8 换 1080p/nodata + stream 颜色后 k=2@60 实测 **out=120.0 / exec≈6ms/批**。
`KSelector` 的 `execMs`（`k_sustain`）未接线（`sm.execMs=0`）→ 消费卡容量约束现在只能通过"探针失败"间接发现。

### 8.3 自动档稳态（A_*）：探针保留率 ≈ 0

| run | 输入 | k* | k_end | 偏差 | 探针/撤销（计数） | 掉顶窗（out_decl<110） | 最低 out_decl | 观测 |
|---|---|---|---|---|---|---|---|---|
| A_hz20 | 20 | 6 | 6 | 0 | 3 / 3 | 2/21 | 101.8 | 每 8–14 s 一次失败探针（6→5） |
| A_hz24 | 24 | 5 | 5 | 0 | 3 / 3 | 2/21 | 97.6 | 同上（5→4） |
| A_hz295 | 29.5 | 4 | **5** | **+1** | 2 / 2 | 1/21 | 104.5 | 启动 3→4→5 过头后卡在 5 |
| A_hz40 | 40 | 3 | 3 | 0（振荡） | 4 / 3 | 4/21 | 80.3 | 仅 1 次 4→3 保留；3→2 探针致 out→80–97 |
| A_hz60 | 60 | 3 | **5** | **+2** | 2 / 2 | 1/21 | 105.0 | 启动 4→5 过头后无法降回（5→4 探针失败） |

运行轨迹（`k_path`）与事件定位见各 run 日志（§8.1 脚本直接打印）。

### 8.4 阶跃与抖动

- **B1（`60:6000,24:6000` 循环，34 s）**：全程停在 **k=5 / in=24 / out≈120**；3 次 5→4 探针全部失败。
  即使 60fps 段（限帧器把输入钉 24）也没有升/降——选择器只看到 `in=24,out=120`（自指证据"贴顶"），
  既不能识别"游戏有 60fps 能力"，也无法通过 5→4 探针。**k 高于最优 2–3 档、原帧率被人为压到 24fps**。
- **B2（`40:6000,29.5:6000` 循环）**：`k_end=4`，4 次 4→3 探针全部失败，每次失败输出 1 s 级掉到
  `out_decl≈89–94`；40fps 段（本应 k=3/out=120/in=40）被钉回 k=4/out=118/in=29.5 → 丢失 25% 原生帧。
- **B2_legacy（`MGPU_K_SELECTOR=0`）**：旧路径只做 1 次 `k probe 4 -> 3 FAILED (out=116.8) -> revert 4 (next 30s)`
  （探针期间实际 out≈117–118 已达标，但阈值/过渡混合使其判失败），之后 30 s 不再探；churn 少于 v2，
  但同样无法利用 40fps 段。
- **C（hz40 + jitter 0.12）**：k_end=4（**合理**：k=3 时低尾 35.2fps < 38.67，无余量），
  但仍 3 次探针 4→3（2 次撤销、1 次截断未撤），探针窗 `out_decl≈113`（轻微掉顶）。

### 8.5 生产者限帧器响应（E1 粗测）

- `tick` 按新 k **立即重算**：日志里 `dlk` 与 `tick` 同步变化（3→25000、4→33333、5→41667、6→50000 µs，
  `fgt=capt=tick`，`hz=120`），不滞后。
- **每次 k 改变恰好 +1 次 `resets`**（`A_hz20` resets 0→8 对应 8 次 `df_lim_k` 变化；`A_hz24`→6–7；
  `A_hz295`→8；`A_hz40`→10），`dlkchg` 与之一致：确认破坏源 #1 在每次换档都触发（`next_=0`）。
- `dmax_us` 尖峰：`A_hz20` 61–63 ms（tick 50 → 1.25×）；`A_hz24` 50–56 ms（tick 41.7 → 1.3×）；
  `A_hz40` 30–39 ms（tick 25 → 1.55×）；`B2` 44–47 ms（tick 33.3 → 1.4×）→ 支持"换档瞬间漏放/突发"。
- 输入落到新周期需要约 **1 个 1 s 窗**（含消费端过渡），1 Hz 遥测无法区分"≤2 个输入周期"判据 → Phase-2 trace。

### 8.6 结论（对设计的直接修正，按优先级）

1. **探针校验窗必被过渡污染**：k 降后 1 s 级内的 `in`/`out` 仍是旧 k 在飞批的混合（日志直接可见
   `ivp50` 39→33→42ms 的过渡），`kSkipTicks=3` + 1.2 s 窗必然读到低值 → **探针保留率 ≈ 0**（9 次探针仅 1 次保留）。
   修正：切换后进入"过渡冻结"，等到 `in/out` 连续 N 批稳定（或至少跳过 q+1 批 + 1 个完整输入周期）再开始校验；
   校验用**批计数**而非毫秒，且把过渡窗的样本**丢弃**而不是参与均值。
2. **`inAtTarget` 自指**：`in≈C/k` 无法区分"限帧器在压"与"游戏恰好在这个速率"（本实验 20/24/29.5/40 四点
   正好在 C'/k 阈值附近，全部触发周期性探针）。修正：用限帧器证据（`wait_p50`/trim 比例/被压计数）或
   渲染侧能力信号判"有多余"；否则只在能力估计显著 > C/k 时才探。
3. **消费卡容量与生产端能力都要进可行性域**：4K 下 k=4 exec 32ms 贴 33.3ms 预算（余量 1–5ms）；
   k=2@60 本身可行（§8.8：exec≈6ms/批，out=120.0），默认 env 的 86.6 是**生产端每帧 22ms 上限** +
   WGC 60fps 捕获 dup 的结果。接 `execMs` → `k_sustain`（exec 预算）；并把"游戏/生产端实际可达输入率"
   与"限帧器钉住的目标率"分开（不要把生产端上限误判成消费卡容量）。
4. **单步下降 + 失败探针的代价**：每次失败 = 1 s 级 `out_decl` 掉到 80–107（hz40 最低 80）；
   在 B1/B2 中把最优 k 锁高 1–2 档（原帧率 24 vs 60、29.5 vs 40）。修正：失败退避保留，但加
   "同类失败后冻结探针直到能力证据变化"；并允许一次跨多档的能力搜索（或由 exec/能力模型直接给可行 k 集）。
5. **`out_meas` 对短掉顶不敏感**：过渡窗内旧 k 帧仍在屏上，`out_meas` 可保持 118–120，而 `out_decl=in×k`
   已掉到 89–105。验收指标必须同时用 `out_decl` / `present p99,max` / `flip/rpp` / `vper`（本次以
   `out_decl<110` 作为掉顶窗口径，确认了这条）。
6. **抖动场景需要"余量"判据**：C 组 k=4 正确但仍在探 4→3；探针判据应要求 `in` 的**低分位**也 ≥ C/(k−1)
   （如 P5 而不是中位/瞬时），否则抖动下会周期性轻微掉顶。

### 8.7 Phase-2（依 §8.6 的最小改造与复测）

- 埋点：`k sel` 加相对时间戳；每批 trace CSV（`MGPU_PACING_TRACE`：t_ms,k,iv_in,out_est,batch_ms,
  present_ms,skip/late/starve 增量,exec）；
- 代码：`RateLimiter::set_tick` 保留/重挂 `next_` + 可中断 sleep；`VblankPll` 改"格子+步长"；
  `sm.execMs` 接线（exec 预算）；KSelector 校验窗改批计数 + 过渡冻结 + 能力证据门槛；
- 复测：固定档对照扩展到 k* 邻域（含 60/3、60/4 过渡）、B1/B2 脚本阶跃、坏点注入（在复现台用
  `HARNESS_WORK_MS`/`HARNESS_HZ_JITTER` 造 exec/输入边界），A/B 旧路径。

### 8.8 补测（2026-12-21 晚）：k=2@60 复验 + 动态输入/剧烈波动

**动机**：§8.2 的 `60×k2 = 86.6` 与既往“60×2 可出 120Hz”的经验矛盾；同时需要复现台支持 20~60fps
剧烈波动的输入。补测拆开了两个瓶颈并新增随机波动输入模式。

**复现台动态输入支持现状**（`tools/fm_fakefg_win.cpp`）：
- 已有：`HARNESS_HZ_SCRIPT="hz:ms,..."`（循环分段，毫秒级）；`HARNESS_HZ_JITTER=pct`（逐帧 ±%，确定性种子
  `HARNESS_HZ_SEED`，可与 script 叠加）。
- **新增**：`HARNESS_HZ_RAND="lo:hi:seg_ms"`（每 seg_ms 在 [lo,hi] 均匀随机取新目标率，确定性种子；与 script 互斥、
  script 优先；每次跳变打印 `[harness] hz -> X (rand t=..s)`）。
- **新增**：`prod_base.bat` 透传 `HARNESS_W/H`（→ `fr_harness --w/--h`）与 `HARNESS_EXTRA_ARGS`；
  `run_pbz_replay_win.py` PURGE 增加 `HARNESS_HZ_RAND / HARNESS_W / HARNESS_H / HARNESS_EXTRA_ARGS`。
- 已重建 `E:\mgpu_trackb_test\bench\fr_harness.exe`（含 `--hz-rand`）；随机模式验证：18.5 s 内 37 次跳变
  （≈500ms/次，20.6→58.9→…），输出随输入变化（§8.8 表）。

**补测结果**（`exp64_H_*`，均 1080p + `MGPU_HARNESS_NODATA=1` 除非注明）：

| run | 配置 | in | out_meas | out_decl | exec/批 | pair2 | 结论 |
|---|---|---|---|---|---|---|---|
| `H_hz60_k2_1080` | k=2 固定，hz=60，默认 WGC 颜色 | 60.2 | **93.6** | 120.5 | 6–7ms | 74% | 输入 60/s 已到位；WGC 配对 dup 10–12/s → 只出 47 批/s（`dr≈8ms`） |
| `H_hz60_k2_1080_stream` | 同上 + `MGPU_COLOUR_PROTO=stream`,`MGPU_STREAM_FIFO=1` | 60.0 | **120.0** | 120.0 | **6.1–7.3ms** | **100%** | ✅ **k=2@60 = 120Hz 复验成功**；loop 16.67ms=60 批/s，present≈15.8ms（阻塞等显示） |
| `H_hz60_k2_4knd` | 4K nodata，默认 WGC，k=2，hz=60 | 36.5 | 72.8 | 72.8 | — | 100% | 4K 下即使 nodata，生产端每帧 `work_p50≈22.7ms`（44/s）→ 仍到不了 60fps |
| `H_hz60_k3_1080` | 1080p，k=3 固定，hz=60 | 40.0 | 120.0 | 120.0 | 12.7ms | 100% | 限帧器把输入钉 40fps；`wait_p50≈23.6ms`，生产端 `work_p50≈1.4ms` |
| `H_dyn_s40_60_k2` | 1080p，k=2，`HARNESS_HZ_SCRIPT=40:3000,60:3000` | 40↔60 | 77–102 | 80↔120 | 5.8ms | 77% | 输出随输入在 1 个 1s 窗内跟随（40 段 out≈80，60 段 out_decl≈118–120；out_meas 受 WGC 上限≈94–102） |
| `H_rand_k2` | 1080p，k=2，`HARNESS_HZ_RAND=20:60:500` | 27–55 | 54–102 | 54–109 | — | 92% | 随机剧烈波动可跑；输出=2×F（受 WGC 上限略削） |
| `H_rand_auto` | 1080p，auto k，`HARNESS_HZ_RAND=20:60:500` | 24（被钉） | 119.9 | 120.0 | — | 100% | 选择器升到 k=5 后被钉住 + 周期探针失败（与 §8.3/8.4 同根因：探针校验被过渡污染 + 自指） |

**归因修正（重要）**：
1. **k=2 本身可行**：`60×2→120Hz` 在 1080p/stream 下实测 `out_meas=120.0`，消费卡 exec≈6–7ms/批
   （预算 16.7ms，GPU 余量 ≈10ms），loop 60 批/s、pair2 100%、starve/drainfail=0。
2. 默认 4K + PBZ 数据集复现台的两道"地板"会把 k=2 误判为不可行：
   - **生产端（渲染卡/harness）每帧 ~22ms**（4K 数据集与 4K nodata 均有 `work_p50≈22–23ms` → ≤44fps；
     4K 下 `[harness] sent` ≈42–44/s）→ 60fps 段根本供不上；
   - **WGC 颜色路径在 60fps 输入下配对能力 ~47 批/s**（`pair2` 74–77%，dup 10–12/s，`dr≈8ms` 等新帧）
     → 即使输入 60fps，输出也只有 ~94；换 `MGPU_COLOUR_PROTO=stream` + `MGPU_STREAM_FIFO=1` 后恢复 60 批/s。
3. **"换挡后补帧卡爬升"** 在这套实验里可分解为：40×3（40 批/s，exec≈12.7ms/批）→ 60×2（60 批/s，
   exec≈6ms/批）——**每批 GPU 计算反而下降**，但**批率需 +50%**、每批固定开销（prep/submit/present/捕获配对）
   被放大到 16.7ms 预算里；本台 1080p 的批级爬升（切换瞬间到稳定）在 1s 窗内完成（H_dyn：步进后一个窗内
   out_decl 到 118–120），精确的批/毫秒级爬升速度仍需 Phase-2 的每批 trace（`k sel` 时间戳 + `MGPU_PACING_TRACE`）。
   若真机 60×2 出现"爬升不够快"，候选原因依次是：XeFG `set_k`/count 1↔2 过渡、present 队列在飞批、
   捕获/配对路径（WGC→stream）、以及消费端每批固定 CPU 开销——而不是插值 GPU 算力。

**复现建议（动态高帧率实验环境）**：
```
# 1080p nodata + stream 颜色：可覆盖 20~60fps（含 60fps 段）
--extra MGPU_HARNESS_NODATA=1 --extra HARNESS_W=1920 --extra HARNESS_H=1080 \
--extra MGPU_COLOUR_PROTO=stream --extra MGPU_STREAM_FIFO=1
# 动态输入二选一：
--extra HARNESS_HZ_SCRIPT=40:3000,60:3000      # 确定性阶跃
--extra HARNESS_HZ_RAND=20:60:500              # 剧烈随机波动（确定性种子 HARNESS_HZ_SEED）
```

## 9. 下一步

> 先做 [65](65_CHAIN_FEATURES_OPERATION_COST_TELEMETRY_AUDIT.md) 的审计结论与 P0 埋点（事件时间轴/每批 trace/
> 翻转级显示真值/execMs），再继续控制算法改动或实验；下列第 1 条与 65 §5.2 重叠，以 65 为准。

1. 依 §8 结果修 E2/E4 需要的最小埋点（每批 trace + `k sel` 时间戳）并重跑关键点。
2. E3：`VblankPll` 格子+步长改造 + A/B；E1：`RateLimiter` 保留 `next_` + 可中断 sleep。
3. 渲染侧能力信号（shim 分点）→ KSelector v3 批窗口 + 升降序分离。
