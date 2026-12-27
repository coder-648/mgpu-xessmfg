# 66. 双卡链路动态自适应帧上限（k / 输入 cap）算法设计

> 2026-12-21。综合 [63](63_DUALGPU_ADAPTIVE_STATE_AND_NEXT.md)（反应链/延迟）、
> [64](64_DUALGPU_ADAPTIVE_DESIGN_AND_EXPERIMENTS.md)（目标函数/实验/Phase-1/2 结论）、
> [65](65_CHAIN_FEATURES_OPERATION_COST_TELEMETRY_AUDIT.md)（链路特性/成本/埋点）与
> 已落地的 P0 埋点（§5.2：每批 trace/事件/每批 exec/限帧器 trace）给出的算法方案。
> 本文是"接下来要实现的算法"的设计基线，不是实验结果。

## 1. 目标与硬约束（先把优先级钉死）

**硬约束（不可违反）**
- H1 **无缝**：每个 vblank 恰好一帧（无重复/跳格/长间隔），换档过渡不可见；
- H2 **贴顶**：稳态输出有效刷新率贴近 `C' = C(1−C/3600)`（120→116），仅在游戏本身撑不住时
  允许 VRR 跟随（且不得因我们误切换而掉）；
- H3 **可行**：消费卡 `exec(k)+每批固定开销 ≤ k/C'`（含余量），捕获/配对路径能跟上 `C'/k` 批/s；
- H4 **可解释/可回退**：任何换档都可从事件日志还原（request→effective→display），失败可撤销。

**优化目标（软）**
- 在 H1–H4 下，**最小化 k**（= 最高原始帧率、最低延迟、最少插值/伪影）。
- **切换代价最小化**：宁可暂时保守（k 大一点），不要用"可能可见的探针"去换 1 档收益。

**控制对象**
```
渲染卡（producer）: 输入上限 r_in = C' / k （唯一单向执行器：限帧器只能减速）
消费卡（consumer）: 插值倍数 k（批边界生效；批 = k 帧 = k vblank）
显示目标:           C'（固定；由面板 vblank 网格与 VRR 余量决定）
稳态输出 = min(k · F_game, C')；可行域还受消费卡容量与捕获路径约束
```

## 2. 观测与能力估计（两个独立估计器，禁止自指）

> 原则：**限帧器在压时的输入率 `C'/k` 不含游戏能力信息**（64 §8.3/8.6 的根因）。
> 所有"能降 k"的判断必须来自限帧器之外的证据；没有证据就不降。

### 2.1 供给能力估计（渲染卡/游戏）：`F_sup` 与尾部 `F_tail`

- **主证据（P1，最终采用）**：shim 渲染侧分点（Present 入口 / 限帧 sleep 结束 / Present 返回 +
  GPU fence 完成），得到**不受我们 wait 影响**的真帧周期 `T_game`；
  `F_sup = 1/median(T_game)`，`F_tail = 1/P90(T_game)`（约 1–2 s 窗，hitch 用 >2.5×中位剔除）。
- **过渡证据（P0 现有可用，用于先跑通）**：
  - 限帧器**未压**（`wait_req≈0` 且 limit 不 hold）时：`f_in` 就是游戏率 → 直接入窗；
  - 限帧器**在压**（`wait_act>0`）时：`1/work_us` 是游戏侧能力的**下界**（work 为上一帧发布结束→
    本次 Present 入口；对真实游戏是"帧耗时+队列空转"，包含自身 idle，至少不会高估）；
    只允许用它做"是否还有余量"的弱证据，不单独据此降 k；
  - 限帧器把输入钉住的**持续时间/被压比例**：`hold_ratio = Σwait_act / Σtick`，只作为"有余量"的
    必要非充分条件（仍不能区分"游戏恰好在该速率"，所以必须配 `F_tail` 估计）。
- **窗口**：`W_sup`（默认 1.5–2 s，约 45–120 批）滚动；输出 `F_sup_p50`、`F_tail_p10/P05`；
  突变/场景切换重置窗口。**不用 EMA 单值**（EMA 会在切换后滞后 + 混叠，64 §8.6）。

### 2.2 消费卡容量估计：`K_cons` 与 `exec(k)` 表

- 用 P0 每批 `exec_ms`（GPU timestamp 环，`exec_seq` 对齐批）+ 每批固定开销
  `ovh = batch_period − exec − 批内等待`（prep/submit/copy/present 固定成本，从 trace 分解取）；
- 每个 k 维护小表（k=2..6）：`exec_p50(k)`、`exec_p90(k)`、`ovh_p50`（滑窗，换 k 后重新累积）；
- 容量可行条件（带余量 γ≈0.15）：
  `exec_p90(k) + ovh_p90 ≤ (1−γ) · (k / C')` 且捕获路径可持续 `≥ C'/(k·(1−γ))` 批/s；
- 结果：`K_cons ⊆ {2..kmax}`；若某 k 不满足则**禁止作为换档目标**（不是"探针失败"）。
- 已知事实（复现台 1080p：k2≈6–7 ms，k3≈12.7 ms；4K：k4≈28–32 ms 贴 33.3 ms 预算）；
  真机需靠 P0 trace 重测并落到本表；`k=2↔3` 边界若存在 XeFG 额外成本，单独记入 `exec_boundary`。

### 2.3 显示/交付估计：`out_eff` + 连续性

- 每批 `GetFrameStatistics` 差分（P0 `fs_sync_us/fs_refresh/fs_present/vper_batch_us`）+
  （P1）翻转级间隔；定义：
  - `out_eff` = ΔPresentCount/Δt（注意窗口要跨批滑动，不用 1 s 均值判短掉顶）；
  - `gap_cnt / repeat_cnt`（vblank 空拍/重复帧，P1 逐 flip 后可精确）；
  - `starve/drainfail/pairmiss/credit` 增量（P0 已入 trace）。
- 掉顶判定要在**稳态窗**内做（过渡期样本丢弃，见 §5.3）。

### 2.4 过渡状态标记（所有估计器的共同前置）

- 事件 `k_apply_effective` / `lim_tick_change` / `layout_reset` 打时间戳；
- 从该时刻起进入 `in_transition`，直到**满足全部**：
  1) 已经过 `q+1` 个在飞批（q 由 trace: apply→display_first 的批差实测）；
  2) 输入间隔在新目标 ±5% 内连续 N_in 批（N_in=3–5）；
  3) 消费卡批周期稳定（±5%）连续 N_c 批；
- 过渡期内：**不喂**估计器、**不做**换档决策、**不**做校验平均。

## 3. 可行域与选档公式

在每次决策点（每 `M` 批触发，或事件触发）：
```
K_game  = { k ∈ [2,kmax] : k · F_tail ≥ C' · (1 + ε_sup) }     # 供给带余量（ε_sup≈0.05–0.10）
K_cons  = { k : exec_p90(k)+ovh_p90 ≤ (1−γ) k/C' 且 捕获批率足够 }
K_feas  = K_game ∩ K_cons
k* = min(K_feas)  若 K_feas 非空；否则保守取：
     若 K_game 空（游戏太慢）：k = max(K_cons)（让 VRR 跟随，不抖动）
     若 K_cons 空（消费卡不够）：保持当前 k 并告警（优先降分辨率/帧率策略，非本算法职责）
```
- `F_tail` 是**尾部**（P90 interval）而非均值：它编码"抖动保险"。这直接对应
  "k 选得越小 → 余量越小 → 越接近可见掉顶"。
- 抖动场景（HARNESS_HZ_JITTER=0.12）下 `F_tail≈35 < C'/3`，公式自动选 k=4（64 §8.4 C 组的正确结论），
  不再用中位数反复探 3。
- **滞回**：降档候选要求 `k−1 ∈ K_feas` 且其供给余量 ≥ `ε_down`（比 `ε_sup` 更大，例如 12–15%）；
  升档在 `k ∉ K_game` 立即触发（掉顶是硬伤，升档容忍多一点的插值开销）。

## 4. 状态机（批计数，时间只是超时兜底）

```
INIT ──(采样足够: ≥N_init 批且 exec/输入表有效)──► STEADY(k)
STEADY(k)
  ├─ 掉顶/欠供 (out_eff < C'(1−tol) 或 starve/display gap 或 k·F_tail < C'(1−ε_up)) 持续 T_up 批
  │     └─► UP_TRANSITION(k→k+1)   （k+1 ∈ K_cons，否则跳到可用档）
  ├─ 能力证据满足降档 (k−1 ∈ K_feas 且余量≥ε_down) 持续 T_dwell 批，且当前 out_eff 贴顶
  │     └─► DOWN_TRANSITION(k→k−1)
  └─ 生命周期/过渡事件 ─► LIFECYCLE_FREEZE
TRANSITION(k_old→k_new)
  ─► 等到 in_transition 清零（q+1 批 + 输入/批周期稳定）
  ─► VERIFY 窗口 M_v 批（只做观测，不决策）：
       成功: out_eff ≥ C'(1−tol_v) 且 无 starve/gap 增量 ─► STEADY(k_new)
       失败（仅降档可能）: 立即回到 k_old（RAISE 动作，通常不可见）并记录
             标记 DOWN_BLOCKED(k_new)，直到证据变化（F_tail 提升 >δ 或场景/布局事件）
             才允许再次尝试（不是纯时间退避）
LIFECYCLE_FREEZE: 启动/布局变更/菜单1X/场景cut：k 冻结（1X 策略独立），
  退出后重新走 INIT 的采样稳定条件（不再用固定 800ms）
FALLBACK: 消费卡容量不满足/捕获路径降级（WGC/stream）/连续失败 → 保持安全 k 并高优先级日志
```
- **批计数参数**（初值，从 P0 trace 标定）：`M=8 批`（决策节拍 ≈ 0.27 s@30 批/s）、
  `T_up=3–5 批`、`T_dwell=1–2 s 等效批数`、`M_v=12–24 批`、`N_in=N_c=3–5 批`、`N_init≥16 批 + 2 个窗口`。
- **可见代价承诺**：稳态下 0 次盲探；降档失败只在 MV/exec 边界未知时发生，且失败窗口不进入
  "out_eff 判据"；任何失败都会以事件记录并冻结该目标直到证据变化。

## 5. 执行序列（双侧原子切换；相位与顺序）

### 5.1 两个执行器与顺序
- **k↑（安全升档，抗欠供）**：先让消费端在下一批边界用 k_new（`own_presenter_set_k`，
  `host_present_win.cpp:738` 本来就在 Execute 前下发），同一控制事件立刻写 `df_lim_k/pace.k = k_new`
  （输入目标变慢）。consumer k 先于/同拍于输入变慢 → 不会出现"k 没升但输入已慢"造成的欠供空档；
  短暂的超供由显示 pacing/在飞批吸收（要求 q 小、ring 不丢帧；用 P0 trace 验证 `starve/drainfail=0`）。
- **k↓（收益档，需证据）**：先写输入目标 `df_lim_k=k_new`（放宽限帧器）并保证 `set_tick` 立即释放
  （见 §5.3），等输入实际到新目标 ±5%（连续 N_in 批；若超时未见 → 说明能力估计不可信，撤销）；
  然后在下一批边界切 consumer k。**绝不在输入尚未跟上时先降 consumer k**（否则欠供空档可见）。
- 两者都使用同一个控制事件时间戳（`k_apply_request` 记录 from/to/order），配合 P0 的
  `k_apply_effective`（Execute 生效批）与 `k_display_first`（首个新 k 上屏批）验证。

### 5.2 相位：pacer 改为"vblank 格 + 步长 k"
- `VblankPll` 锁的是面板 vblank 格（周期 `1/C'` 或实测 vblank），批网格只是把步长设为 `k`；
  k 改变时只改 `stride`（`next = 当前相位 + k_new/C'`），**不 `locked_=false`**，相位连续。
- 面板实际 vblank 由 `GetFrameStatistics` 慢速跟随（VRR 下 C'≈116）；换档时相位误差不应超过 1 个 vblank。

### 5.3 限帧器：两处必改（E1 证据）
1. `RateLimiter::set_tick` 变值清 `next_`（`resets++`）→ 收紧时漏放一帧/放宽时突发；
   改为**保留相位重挂**：新 `next_` 落在"旧网格相位 + new_tick 的下一格"，或从 `now` 起按新
   tick 对齐但保证 `next_ ≥ now` 不突发；`resets` 仅在真实重规划时发生。
2. `wait_until_us` 一次性阻塞（每次创建/关闭高精度 timer + 末段 1ms 忙等）且不可被新 tick 打断；
   改为**可中断/切片等待**（例如 ≤1 ms 切片，或同时等待一个 tick-change event；最后 100–200 µs
   忙等即可），并复用 timer 句柄。这样 k↓ 放宽时不必等完旧 tick。

### 5.4 k=2↔3 / 1X / 其他边界
- k=2↔3（XeFG count 1↔2）先用 P0 trace 测：若 `exec_boundary`/`k_apply_effective→display_first`
  有额外成本或 re-init，则在 K_cons 中把该边界标为特殊成本；必要时 `minCount=2` 保守起步，
  或预创建两条输出路径。
- 1X（k=1）作为独立状态/策略（菜单/加载/显式 realOnly），不作为自动档常规档位，除非后续验证
  1X 的容量/相位的全部不变量。

## 6. 生命周期与场景规则（全部由事件驱动，不走固定 ms）

| 事件 | 处理 |
|---|---|
| 启动 | 不复用旧 k；等 `N_init` 批 + 输入/exec 表稳定；初始 k 取 `max(K_cons)` 与 `ceil(C'/F_tail)` 的交集附近（偏保守），随后按证据快速降；不用固定 0.8 s |
| 布局/分辨率变更（`layout_reset`/ring reinit） | 冻结 k；清 `F_sup` 窗与 exec 表（分辨率变了）；重建后重新 INIT |
| 菜单/1X（`want_1x`/`fg_enabled=0`） | 冻结/转入 1X 策略；回游戏后 INIT；不把菜单/加载期的 `F` 混入窗口 |
| 场景切换/XeFG history cut | 允许 k 不变；场景稳定后再计窗口；若首次输出掉顶按 UP 处理 |
| 捕获路径降级（WGC/stream 切换、`pairmiss`） | 重新标定 `ovh`/捕获批率；临时冻结降档 |
| 抖动/hitch | `>2.5×`中位的间隔剔除出 `F_sup` 窗但作为"风险标记"降低降档积极性 |

## 7. 参数与在线标定（先测后用；P0 trace 就是为此）

每条参数都能由 P0 trace 直接算出，不再拍脑袋：
- `q`：`k_apply_effective` batch_seq → `k_display_first` frame_id 的批差（P0 验证应为 1–2 批）；
- `T_transition(k_old→k_new)`：`lim_tick_change`/`apply_effective` → `in` 落回 ±5% 且 `out_eff` 回稳的批数
  （复现台 1 Hz 窗口曾看到 ~1 s，P0 可精确到批）；
- `exec(k)`/`ovh`：`pacing_trace` 的 `exec_ms`、`batch_period_ms`、`prep/submit/present_ms` 分位；
- 噪声 `σ_k`：稳态 `out_eff`/`vper` 的分布，用于 `tol_v`；
- `k=2↔3` 边界成本：按 k 对切分的 `exec_ms` 分布对比；
- `F_sup/F_tail` 估计误差：用固定 k + 已知 `HARNESS_HZ`/`HARNESS_HZ_RAND` 的复现台做 ground truth。

## 8. 验收指标与实现顺序

**验收（均来自 P0 trace + 新增翻转级）**
- 稳态：`out_eff ≥ C'·0.99`（或 game-bound 时 `=k·F`）、`k == k*表`、换档事件数≈0、`starve/drainfail/pairmiss=0`；
- 过渡：换档前后 `vper_batch_us`/flip 间隔无 >1 vblank 的空拍/重复；失败探针**可见帧=0**（不盲探）；
- 反应：负载阶跃 → `k_apply_request` → `k_apply_effective` → `k_display_first` 的批数满足预算
  （目标：检测 ≤1 个窗口、生效 ≤1 批、显示 ≤q+1 批）；
- 收敛：从启动/场景变化到 k* 的稳定时间；抖动负载下 k 不抖（churn=0）。

**实现顺序**
1. **先不改控制**：用 P0 埋点跑一组基线（固定 k × 输入脚本/随机），把 §7 参数与 `exec(k)` 表填出来；
   实现 `k*` 离线对照器，验证"若按本公式选档，是否每次选对"。
2. 修三处基础设施：`VblankPll` 格子+步长；`RateLimiter` 保留相位 + `wait_until_us` 可中断；
   `df_lim_k/pace` 同拍发布（保证双侧原子事件）。
3. 落 §4 状态机（先只做 `UP` + 稳态，不做 `DOWN`），用 trace 验证升档不可见；
   再加 `DOWN`（证据门槛 + VERIFY + 不可见回退）与 `LIFECYCLE_FREEZE`。
4. 接 P1 能力信号（shim 分点）替换弱证据 `work`；接翻转级显示真值做最终"无感"验收。
5. 最后才启用自动档默认开关，保留 `MGPU_K_SELECTOR=0` 旧路径回退。

## 9. 与现状代码的落点（最小改动清单）

| 需要改 | 位置 | 说明 |
|---|---|---|
| KSelector → 本设计的状态机/估计器（批计数） | 新头 `runtime/k_ceiling.h` 纯核 + `host_pacing_win.cpp` 接线 | KSelector 保留作对照/回退 |
| 每批喂样本（batch-based，不再 20Hz 取 `last()`） | `stage_present` → 样本环 → 控制副本 | `MGPU_PACING_TRACE` 已提供字段 |
| `exec_ms` + `ovh` 表 | 已 P0 接 `Sample.execMs`，再补 `ovh`/分位表 | `own_presenter_exec_ms` 可复用 |
| `VblankPll` 格子+步长 | `include/mgpu/runtime/vblank_pll.h` | 保相位换 k |
| `RateLimiter` 相位/可中断 sleep | `rate_limiter.h`、`xm_prod_util_win.cpp` | 降档释放旧 tick |
| 双侧原子事件/顺序 | `host_pacing_win.cpp`（写 df_lim/pace 同一 tick） | trace 验证 |
| 翻转级显示真值 | `own_presenter_win.cpp` / host trace | P1 |

## 10. 一句话概括

**把 k 当成"带保险的离散档位"，用两个独立的能力估计器（渲染供给尾部 `F_tail`、消费卡容量
`exec(k)+ovh`）求可行档集合，选最小可行 k；所有窗口/反应按批计数并从过渡期剔除；降档必须有
证据、升档可快速；切换在批边界原子执行、相位用 vblank 格+步长保持；任何失败都不可见且冻结到
"证据变化"。** 这样才有希望做到"始终保持最高刷新率且用户对换挡无感"。

## 10. 一句话概括

**把 k 当成"带保险的离散档位"，用两个独立的能力估计器（渲染供给尾部 `F_tail`、消费卡容量
`exec(k)+ovh`）求可行档集合，选最小可行 k；所有窗口/反应按批计数并从过渡期剔除；降档必须有
证据、升档可快速；切换在批边界原子执行、相位用 vblank 格+步长保持；任何失败都不可见且冻结到
"证据变化"。** 这样才有希望做到"始终保持最高刷新率且用户对换挡无感"。

## 11. 验证记录（逐步实验）

### V1（2026-12-21）：P0 trace 下的固定 k 能力表 + 输入阶跃/随机 + 换档过渡
日志：`E:\mgpu_trackb_test\logs\pbz_replay\exp66_V1_*`（1080p nodata + stream，trace 全开；
分析脚本 `tools/perf/win/analyze_trace_v1.py`）。

1. **消费卡 exec(k) 表（1080p nodata + stream，固定 k、hz=60）**
   | k | exec p50/p90 (ms) | prep+submit p90 | 预算 k/120 (ms) | 余量（1−cost/budget） | out_eff（稳态） |
   |---|---|---|---|---|---|
   | 2 | 6.91 / 7.44 | 1.04 | 16.67 | 49% | 120.1 |
   | 3 | 12.78 / 13.01 | 1.39 | 25.00 | 42% | 119.9 |
   | 4 | 17.71 / 18.21 | 1.24 | 33.33 | 42% | 120.0 |
   | 5 | 22.67 / 23.23 | 1.58 | 41.67 | 40% | 119.9 |
   | 6 | 27.63 / 28.08 | 1.50 | 50.00 | 41% | 120.0 |
   → 1080p 下 `exec(k) ≈ 1.9 + 4.95·(k−1) ms`，`K_cons = {2..6}`（全部可行，余量 40–50%）；
   `vper` 999p = 8335µs、`starve/drainfail/pairmiss = 0` → **容量模型/K_cons 条件与实测一致**。
   4K 的 exec 表见 V2（`exp66_V2_4k_*`）。
2. **换档过渡（从已有 P0 运行 `exp64_T_trace01/02` 解析）**
   - 有效换档（4→3 frame71；3→2 frame154）：`k_apply_request → k_apply_effective` 在**同一批**内
     （≤1 批，q≈0；单线程复现台无额外在飞批）；输入 settle 4–6 批（±8% tick 连续 3 批）；
     过渡期 `fs_present/fs_refresh` 增量始终 = k、`vper` max=8334µs（无掉 vblank）；
     **显示/批级看"无感"成立**；→ 设计中的过渡稳定窗取 `N_in=5–8 批`（不是 3），`VERIFY M_v ≥ 12–24 批`。
   - 失败探针撤销（2→3 frame211）：约 3 批出现 `dP≠k`、`dR` 尖峰 4–5、窗口内 `out_eff≈65–99`
     → 量化了"盲探失败"的可见代价；验证"**无证据不降档、失败冻结"**为硬要求。
3. **输入阶跃固定 k=2（`30:3000,60:3000`）**
   - 输入切换时输出按 `k·F` 跟随（30fps 段 out≈60；60fps 段 out≈120），**批周期/显示网格保持**
     （consumer pacer 吸收输入到达抖动：`batch_period p90=17.0ms`，而 producer 到达 `p90=25ms`
     由限帧 wait 与在飞缓冲吸收）；单批 `out_eff=fsP/Δt` 在小 dt 下量化噪声大（45–90），
     → **`out_eff` 必须用 ≥0.5s（≥8–16 批）滑窗**，不能逐批判定。
4. **随机剧烈输入（`HARNESS_HZ_RAND=20:60:500`）**
   - k=2：in p50=24.8（均值≈40fps）、4s 窗 `F_tail≈21–30`；输出随输入（out≈2·F）。
   - k=4：限帧器钉住 30 → 输入 30fps、输出 120、`exec` 仍≈17.1–17.8ms；**游戏更高能力被限帧器遮蔽**
     （验证 §2.1 的"限帧器在压时不能据 in 估能力"）。
   - **测量误差发现**：`in_iv_ms` 来自生产者 **record 时间戳（限帧前）**，即使交付节拍稳定也会出现
     ±10ms 抖动（k=2 hz=60：in p50=16.7 / p90=20.1 → 若直接算 `F_tail≈49–50`，把真实 60 低估）；
     且限帧器 hold 时 in 只表示限速网格。→ **F 估计不得直接使用 `in_iv_ms` 尾部**；
     应使用（a）渲染侧 shim 分点/真帧周期，或（b）consumer 接收 QPC/发布完成时间（P1 增加 `publish_end_us`），
     并在估计器中扣除/标定测量噪声；`in_iv` 仅作辅助。
5. **对设计参数的修正**
   - `N_in`：3–5 → **5–8 批**；`M_v` 保持 12–24 批；`out_eff` 用滑窗（≥0.5s）。
   - `K_cons` 条件里 `ovh` 用 `prep+submit` 即可（1080p p90≈1.0–1.6ms，可忽略但保留）；
     `exec_p90` 比 p50 增约 0.5–0.6ms，γ=15% 足够。
   - 剧烈随机输入（500ms 级跳变）下，若坚持"硬无缝"，`F_tail` 窗长应 ≥1.5–2s → k 会被最坏段拉高
     （k≈5–6）；若要更低 k，需要更快的场景/能力预测（P1）而不是缩短窗牺牲余量——这是设计里
     "硬约束优先"的直接体现。

### V2（2026-12-21）：4K PBZ 数据集下的 exec(k) 表（P0 每批环形查询）
日志：`E:\mgpu_trackb_test\logs\pbz_replay\exp66_V2_4k_*`（4K dataset，默认 WGC，固定 k，hz=15 让
输入为 game-bound 以便每批 exec 可测；另 V2b `exp66_V2b_4k_*` 是 hz=60 满速供给）。

| k | exec p50/p90 (ms) | prep+submit p90 | 预算 k/120 (ms) | 余量 | 输入 | 输出 |
|---|---|---|---|---|---|---|
| 2 | 7.24 / 9.31 | 1.24 | 16.67 | 37% | 15.0 | 30.0 |
| 3 | 14.53 / 17.64 | 1.16 | 25.00 | 25% | 15.0 | 45.0 |
| 4 | 21.12 / 24.94 | 1.24 | 33.33 | 21% | 15.0 | 60.1 |
| 5 | 27.22 / 27.80 | 1.24 | 41.67 | 30% | 15.0 | 74.6 |
| 6 | 33.51 / 34.19 | 1.32 | 50.00 | 29% | 15.0 | 90.1 |

- 4K 下（低输出 15fps 输入时）`exec(k)` ≈ 7 + 6.7·(k−1) ms（每批）。
- **V2b（hz=60，满输出 120fps）**：`exp66_V2b_4k_k4/k5/k6`：
  | k | exec p50/p90/max (ms) | prep+sub p90 | 预算 k/120 | 余量（γ 口径） | out_eff |
  |---|---|---|---|---|---|
  | 4 | 26.10 / **31.88** / 33.78 | 1.21 | 33.33 | **≈1%** | 119.9 |
  | 5 | 27.43 / 32.84 / 38.34 | 1.31 | 41.67 | 18% | 120.0 |
  | 6 | 38.29 / 39.19 / 39.97 | 1.22 | 50.00 | 19% | 120.0 |
  → **关键修正①**：`exec(k)` 不是分辨率常量，还随输出/批率（GPU 时钟/并发）变化：
  4K k4 从 15fps 输入的 p90=24.9ms 升到满速的 **31.9ms**（预算 33.3ms，余量仅 ~1%）。
  → **关键修正②**：`K_cons` 必须用**目标输出率（满速）**下的 exec 样本；若只有 game-bound 低负载样本，
  要用保守系数（或禁止用于下降判定）。按 γ=15%，4K 满速 `K_cons={5,6}`（k4 被排除）；
  1080p 满速 `K_cons={2..6}`（余量 40–50%）。这直接验证了"消费卡容量必须独立建模并进可行性域"。
- 说明：V2 的 k=2/3 在 4K 满速不可测（4K 生产端 ~44fps 上限，k3 需 40 批/s 已贴边），
  1080p 的 k=2/3 满速数据见 V1。

### V3（2026-12-21）：§5.2/§5.3 基础设施三项改造 + E1/E3 验证
代码改动（本轮唯一控制/基础设施改动，均补了纯核单测）：
- `include/mgpu/runtime/vblank_pll.h`：新增 `set_grid_stride(grid_ns, stride)`（vblank 格 + k 步长）；
  只改 stride 保持 `locked_/next_ns_` 不变，只有网格变化才重锁；`host_pacer_win.cpp` 改用它。
  单测 `test_vblank_pll` 新增 ⑧：stride 1→4→2 期间 `locked_/next_ns_` 不变、advance 步长正确、grid 变化重锁；
  全部 **54/0**。
- `include/mgpu/core/rate_limiter.h`：`set_tick` 改为保留相位重挂
  `next_new = (next_old − old_tick) + new_tick`（不再 `next_=0`）；单测 `test_core` 更新并新增相位用例（**61/0**，
  `test_k_planner` 115/0）。
- `xm_prod_util_win.cpp` + `xm_producer_win.cpp`：`wait_until_us_slice`（线程级复用高精度定时器、末段
  400µs 忙等）；限帧等待改为 1 ms 切片，期间若 `df_lim_k / pace.k / k_target` 变化立即重算
  （收紧延长/放宽尽早释放）。
- `tools/perf/win/cons_base.bat`：`MGPU_PACER` 改为 `if not defined`（便于 E3 用 `MGPU_PACER=1` 覆盖）。

结果（`exp66_V3_*`，1080p nodata + stream，trace 全开；日志 `exp66_V3_auto40/auto295/auto295b/pacer1`）：
1. **E1 相位保持**：`events_producer.csv` 的 `lim_tick_change` 出现
   `next_after = next_before − old_tick + new_tick`（例：25k→16.67k: next_after = next_before − 8333；
   8.33k→25k: next_after = next_before − 8333 + 25000），不再是 `next_after=0`；
   收紧后 `allow(n+1)` 仍为假（单测/日志一致）→ 漏放/突发根因消除。
2. **E1 等待精度/可中断**：改造后 `wait_act − wait_req` 分布：初版（200µs 忙等）p50=133µs/p90=355µs；
   调到 400µs 忙等后为 **p50≈0 / p90=90µs / max=242µs**（旧实现 p90=0 但每次 wait 创建/销毁定时器 +
   1ms 忙等）。可中断路径代码已接（1ms 切片 + 变化重算），单测/日志确认 tick 变化时的 next 重挂正确。
3. **E3 pacer 相位**：`exp66_V3_pacer1`（`MGPU_PACER=1`）：`pll` 自第 3 批起恒为 1（旧实现每次换 k
   `set_period_ns` 会清锁）；有效换档 f71(4→3)、f120(3→4) 前后 `pll=1` 不掉、`late≈0`、
   `vper=8333–8334µs`（无滑格）→ **vblank 格+步长模型在真机路径上验证通过**。
4. **换档显示连续性（pacer1/auto295b）**：有效换档 `q=0`（决策→生效同批），输入 settle 2–4 批，
   `vper` 始终 8333–8340µs；仍存在的 `glitch_rows=1–3` 是**按批 fs 增量采样对齐噪声**
   （每个 Present 采样时刻与批边界错位 ±1 帧），非真实掉帧——需用翻转级时间戳或 8+ 批窗口累积判定。
5. **未变项（预期）**：KSelector 仍会做盲探（3→2 等）并在失败时撤销，`k=2@hz40` 探测段输出≈80
   （游戏 40fps×2），undo 后恢复 120 —— 这正是 V4 要用新状态机替换的部分。

### V4（2026-12-21）：CeilingSelector 纯核落地 + host 接线 + 行为验证
实现：
- **纯核 `include/mgpu/runtime/k_ceiling.h`**：`CeilingSelector(Config/Input/State)`。
  · 供给尾部 `F_tail=1/P90(capFrameMs)`（时间窗 1.5s）；容量表按 k 分 P90（只记满速样本，
  `out ≥ target*0.95`；低档未访问时用当前更大档 p90 作保守上界）；`Feasible(k)` 按
  `k·F_tail ≥ target` 且容量过关；降档额外 `(k−1)·F_tail ≥ target·(1+0.10)` + 容量实测 + 当前贴顶 +
  dwell 1.2s；升档 `starved`/out 欠供（<92% target）/`k·F_tail` 欠供连续 4 批。
  · 状态机批计数：INIT(400ms/16 批) → STEADY → TRANSITION(skip 6 批=q+settle) → VERIFY(16 批，
  out≥target·0.94) → 降档失败 UNDO 回旧 k + `DOWN_BLOCKED`（直到 `F_tail` 提升≥8% 或布局/场景事件）；
  `layoutReset` 清供给+容量表；`frozen`（菜单/1X/color-only）清供给并停决策。
  · 单测 `tests/test_k_ceiling.cpp`：INIT/UP 链不抖/降档成功/校验失败撤销+证据解锁/容量阻塞/starved 升档/
  生命周期/只记满速 exec —— **33 passed / 0 failed**。
- **host 接线（默认关，`MGPU_K_CEILING=1` 开启；保留 `MGPU_K_SELECTOR=0` 旧路径回退）**：
  `host_present_win.cpp` 每批（present 后）构造 Input 调 `Update`：`out_fps` 用 0.6s 滑窗
  `ΔPresentCount/Δt`；`capFrameMs` 用 producer 发布的 `cap.period_p50`（仅当 `wait_p50<1ms` 即
  限帧器未压），或实验注入 `MGPU_K_CEIL_CAP_FPS`；`execMs` 用 P0 环形 query；`ovh=prep+submit`；
  `starved` 取 starve/drainfail/pairmiss 增量；`layoutReset` 取 layout_epoch 变化；`frozen` 取
  fg1x/!fg_on/colour_only。请求变化时写 `fg.set_interp/set_enabled` + `ctl.set_fixed` + `df_lim_k`，
  事件 `k_ceil_request/k_ceil_state`（QPC µs）。`host_pacing_win.cpp`：`MGPU_K_CEILING=1` 时
  关闭旧 KSelector/legacy planner 与 `measure->k` 落位（避免启动期把 k 写乱），保留 1X 的 `df_lim_k=1`。
  另修 `trace_sink`：`Tick()` 让低频事件按 1s 落盘（避免进程被 kill 时丢尾行）；out 滑窗在
  Transition/Undo/k 变更时清零（修掉 undo 后用旧 k 低输出误触发 UP 的问题）。

行为验证（`exp66_V4_*`，1080p nodata+stream，trace 全开；`*b` 为去掉启动 measure 落位后的重跑）：
| 场景 | 期望（设计） | 观察 |
|---|---|---|
| `up20`（hz20，auto） | k*=6；从 start4 逐档 UP 到6，无盲探/无周期回退 | `4→5→6`，每档 skip6+verify16 后 accept；稳 k6/out120；`F_tail=20.1`（cap 注入/未压样本≈真实 20）；之后 0 次换档 |
| `jit40`（hz40 ±12%） | 尾部不足 → k=4；不抖动 | 全程 k=4（init 后 0 次 k 变更），out120，vper 8333–8335；对比旧 KSelector 每 ~10s 盲探 4→3 失败 |
| `down60`（hz40 + 注入 cap=60） | 4→3：dwell+容量证明后降；verify 通过；不会再降（2×60 不满足 10% 余量） | `4→3`（约 1.2s dwell），effective frame162，~0.55s 后 accept；steady k3/out120；无后续换档 |
| `down45`（hz29.5 + 注入 cap=45） | 4→3 试探（3×45≥127.6），实际 out 掉到 88.5 → verify 失败 → 撤销回4并 BLOCKED(3) | 4→3 → verify out91 → undo 3→4（`blocked=3`）→ 保持4，无重试；修正 out 滑窗后未出现假 UP |
| `rand`（`HARNESS_HZ_RAND=20:60:500`） | 剧烈波动下欠供即升档、无盲探 | 4→5（out 跌破阈值后），之后保持 k5；无 down（cap_ms=0 → 无供给证据，保守不降） |

**交叉核对（§3 公式 vs V1/V2 实测）**：目标116、F 取尾部：hz60/40/29.5/24/20 → k_game=2/3/4/5/6；
jitter12% hz40 (`F_tail≈35.7`) → k=4；4K 满速由 V2b `K_cons={5,6}`（γ=15%）→ 即使在 60fps 下
`K_feas` 最小也只到5（容量优先于原帧率，符合硬约束优先级）。
**待调项**：0.6s out 滑窗对 500ms 级剧烈波动会平滑掉短暂欠供（rand 中 F=20 段 k5 输出 100 可能一段
时间不被判定欠供）；后续可用“窗口内最小值/短窗+starved”补快检，或不依赖 out 而依赖能力尾部预测。

### V5（2026-12-21）：短窗快检 + P1 翻转级显示 trace + 全链路联动验证
实现/修正：
- `k_ceiling.h`：新增 `Input.outFpsShort` + `Config.under_fast_batches=2` —— 短窗（~0.18s）/starved
  连续 2 批判欠供即升档，解决 V4 rand 中 0.6s 长窗平滑掉短暂掉速的问题；单测新增 T9（长窗 120、
  短窗 95 → 2 批判定升档）→ **36 passed / 0 failed**。
- host：`host_present_win.cpp` 从同一 fs 采样环再算 `outFpsShort`(0.18s 窗) 传入；
  `host_pacing_win.cpp` 关闭 `measure->k` 落位（V4 启动期 4→3→4/4→6→4 的抖动消除）；
  **`host_window_win.cpp` 关闭旧的 `MGPU_K_BUDGET` over-supply 降档守卫**（V5 rand 实测：新状态机
  升到 k5 后，旧守卫在换档瞬态 `in=27.3×5=136>126` 把 k 又降回 4 → 两个控制器打架；ceiling 开启时
  由新状态机独占 k）。
- P1 翻转级显示 trace：`trace_sink.h` 新增 `flip_trace()`（`MGPU_FLIP_TRACE=1` →
  `flip_trace.csv`：`t_present_us,present_seq,batch_fv,frame_in_batch,k,is_real,hr,fs_sync_us,fs_refresh,fs_present`）；
  `own_presenter_win.cpp` 每次 Present（批内每一帧）记录一行 + `Tick()` 1s 落盘。

结果（`exp66_V5_*`，1080p nodata+stream，全部 trace 含 flip）：
1. **`V5_rand`**（20:60:500, auto, ceiling）：4→5 后保持在5（旧 over-supply 守卫不再把 k 抢回4）；
   无 down（cap_ms=0，无供给证据时保守不降）；相比 V4 同场景不再出现 `k_apply_effective 5→4` 回跳。
2. **`V5_down60`**（hz40 + cap60）：4→3 降档（~1.2s dwell+容量证明）→ verify（16 批）accept；
   `flip_trace` 统计：1328 次 Present，present 间隔 p50=8.33ms / p99=9.51ms / max=12.63ms
   （仅 1 次 >12.5ms），批内帧序列 `frame_in_batch=0..k-1` 完整（1 个启动边界例外）→ **翻转级连续性成立**。
3. **`V5_cycle`**（脚本 60:3000,20:1500，注入 cap60）：随负载在 **k5↔k6** 间跟踪（20fps 段欠供
   UP 5→6；回 60 后 dwell 降 6→5），多次循环；k 变化 0 次“失败探针撤销”；`flip_trace` 2224 次 Present，
   间隔 p50=8.38ms，>12.5ms 的 46 次对应 20fps 欠供段（game-bound 帧间隔变长，非切换故障），
   批内帧序列 0 异常 → 状态机在剧烈脚本负载下按预期工作。
4. **`V5_rand` flip 统计**：1807 Present，间隔 p50=8.34ms / p99=9.39ms / max=29.04ms（随机低帧段）。

**下一轮**：接渲染侧能力信号（P1 shim 分点/真帧周期）替换 producer cap/注入；用 `MGPU_FLIP_TRACE`
做“换档前后 ±0.3s 无 vblank 空拍/重复”的自动验收断言；并评估 4K 满速场景（`K_cons={5,6}`）与 1X。

### V6（2026-12-21）：能力源模式 A/B（cap_mode）+ 4K 场景 + flip 自动验收工具
实现：
- host 新增 `MGPU_K_CEIL_CAP_MODE=auto(默认)|period|work|nowait`：
  auto 仅当 producer `wait_p50<1ms` 用 `period_p50`；`work`=用 `work_p50`（渲染侧帧耗时代理）；
  `nowait`=用 `period_p50−wait = work+outside`（去闸门周期）；`period`=始终交付周期。
- 新增验收工具 `tools/perf/win/analyze_flip_trace.py`：解析 `flip_trace.csv` +
  `events_consumer.csv`，报告 Present 间隔 p50/p99/max、>12.5ms（1.5 vblank）计数、
  批内 `frame_in_batch=0..k-1` 完整性（忽略进程被杀时的 EOF 半批）、换档事件 ±0.3s 窗口指标。

结果：
1. **`V6_work`（hz40 + cap_mode=work）**：`cap_ms≈1.5ms`（`F_tail≈640fps`）→ 连续降档 4→3→2；
   原因是 **bench harness 的自身 hz 睡眠在限帧器延迟后被跳过**（`work` 只剩 harness 原始 loop 耗时），
   且在 k=2 tick16.7 下 harness 反而跑到 60fps（out120）使 verify 误通过；随后窗口变化又触发 2→3。
   `flip_trace` 无坏批（badseq=0），但出现 max 26.9ms 间隔。
   → **结论：`work/nowait` 在 bench 不可作默认能力源**（doc §2.1 的 harness 伪影被实测证实）；
   auto 模式保持保守（限帧器压住时无样本不降档），真机需 P1 shim 分点 + verify/undo 兜底。
2. **`V6_4k_up20`（4K dataset，hz20，auto）**：`4→5→6`，`F_tail=20.5→20.3`≈真实20fps；
   `exec`：k4 24.9ms、k5 32.3ms、k6 43.2ms（4K 满速预算内）；最终 k6/out120。
   flip：badseq=0，p50=8.37ms；>12.5ms 的 46 次全部在 k4/k5 欠供段（4×20=80、5×20=100，
   game-bound 本来就填不满 vblank）——验收需结合 out<target 解读。
3. **`V6_4k_full`（4K dataset，hz60，auto，满输出）**：从 k4 启动后因瞬态 out 106.7 升到 k5 并稳定
   （out120.5、`F_tail≈48`）；flip 统计：k4 阶段 p99=11.2ms、max=40.8ms（10 次超阈）、切换到 k5 后
   稳定（k4 满速 exec p90≈32ms 贴 33.3ms 预算的边界被实测复现）→ 与 `K_cons`（4K 满速 γ=15% 时
   `{5,6}`）一致：**容量余量不足的 k4 会出现偶发滑格，升 k5 后消失**。
4. **`flip_trace` 批完整性**：V5/V6 全部 run 的 `badseq=0`（修正了 EOF 半批误报）；有效换档窗
   `V5_down60` max=12.63ms（1 次），`V5_cycle` / `V6_4k_up20` 的超阈集中在 game-bound 段；
   自动验收脚本已入库，后续可加“仅统计 out≥target·0.97 的稳态段”过滤规则。

### V7（2026-12-21）：能力源 `work` 复验（WORK_FRAC）+ 菜单生命周期 + flip 自动 PASS/FAIL
实现/修正：
- **harness 能力源实验法**：V6_work 伪影的根因是 harness 的 hz 由"present 后 Sleep 到绝对时刻"实现；
  被限帧器延迟后睡眠被跳过 ⇒ `work_p50≈1.5ms`（非真实帧耗时）。尝试过改 late 重锚（阈值 200ms→2ms、
  补睡一个 per），实测会引入 per+render 的节拍偏差（hz40 实际变成 ~36.8fps），已回退；
  **正确做法：用 `HARNESS_WORK_FRAC=0.9`（在 present 前 pad 到 0.9×(1000/hz)）把 harness 变成
  "固定帧耗时游戏"**，此时无论限帧器是否在压，`work_p50≈0.9·per` 真实反映能力。
- `k_ceiling.h`：默认 `eps_down` 0.10→**0.03**（`F_tail` 已是 P90 尾部，额外 10% 会过度保守——
  V7b_work_hz60 在真实 60fps 时被卡在 k=3）；新增单测 T10（默认余量下 60fps 可降到 kmin=2）→ **38/0**。
- `analyze_flip_trace.py` 增加 PASS/FAIL：阈值 1.6·vblank（13.33ms），并用 pacing `out_est≥108`
  过滤 game-bound 段，另报换档 ±0.3s 窗口内的贴顶超阈数（`switch_top_bad`）。

结果：
1. **`V7f_work_hz40`（hz40，WORK_FRAC=0.9，cap_mode=work）**：`cap_ms≈23.1ms`→`F_tail=43.3`；
   **4→3 降档成功并保持 k3（k*=ceil(116/40)=3）**，out=120.1；不再出现 V6_work 的错误降到 k2。
2. **`V7f_work_hz60`（hz60，WORK_FRAC=0.9，work）**：`F_tail=65.9`；**4→3→2 连续降档**，
   最终 k=2/out120.1（**达到理论最小 k=2**）；证明"准确能力源 + 证据门控降档 → 最小可行 k"链路成立。
3. **`V7_menu`（`HARNESS_MENU=1`，hz40）**：进入菜单即 `state=freeze reason=lifecycle`（`fg1x`），
   k 冻结在4、不再换档；`1X order` 每批 40/s 正常、`exec=-1`（无插值）；`flip` 检查 PASS
   （间隔 p50=23.8ms 对应 40fps 1X 真帧，符合预期）。
4. **flip 自动验收**：`V5_down60`/`V7_menu`/`V7b_work_hz60`/`V7c_work_hz40` 均 **PASS**；
   `V7f_*` 在严格阈值下 FAIL：各有 1–2 个孤立间隔 14.2/15.6ms（**不在 k 换档窗口**，最近事件均为
   启动/稳态；`switch_top_bad` 仅 hz60 启动首批 1 次），批序列 `badseq=0`；属偶发 OS/调度 jitter 或
   阈值偏紧（1.6×vblank）——后续可把自动验收阈值调到 1.75×vblank 或按 p99 判据，同时保留
   `switch±0.3s` 窗口为 0 的硬断言（真正的换档窗口在本轮仍全部干净）。

### V8（2026-12-21）：验收口径升级 —— `fs_sync_us` 真实翻转间隔 + PASS/WARN/FAIL
修正 `analyze_flip_trace.py`：
- 主指标改为 **`fs_sync_us` 递增差分**（DXGI 观测到的真实 vblank 边沿；Present 调用间隔会被提交抖动
  误导）。差分 16.67ms = 漏/重复一个 vblank（3 帧输出时 p50=8.33ms、p99=8.34ms 为正常）。
- 换档窗口只统计 `k_ceil_request / k_apply_effective / k_display_first`（不含 accept/state）。
- 判定：`FAIL` = badseq>0 或换档窗口内有贴顶 flip gap；`WARN` = 稳态贴顶段有偶发 flip gap；
  `PASS` = 无以上。阈值 1.6×vblank（13.33ms），用 pacing `out_est≥108` 过滤 game-bound 段。

验证结果（全部为 1080p nodata+stream；`V7g/V7h` 为无换档基线）：
| run | 配置 | flip_iv p50/p99/max | 贴顶 gaps | 换档窗 gaps | 判定 |
|---|---|---|---|---|---|
| `V7g_fixed_k3` | 固定 k3，hz60，14s | 8.33 / 8.34 / 8.34 | 0 | 0 | **PASS** |
| `V7h_ceil_hz60_cap30` | ceiling 开、cap30 不换档，12s | 8.33 / 8.34 / 8.34 | 0 | 0 | **PASS** |
| `V7h_ceil_hz40_cap35` | ceiling 开、cap35 不换档，12s | 8.33 / 8.34 / 16.67 | 1（启动首批） | 1（启动 k2→4） | FAIL（启动过渡） |
| `V5_down60` | 4→3 降档 | 8.33 / 8.34 / 16.67 | 3 | **0** | WARN |
| `V7f_work_hz40` | 4→3 降档（work） | 8.33 / 8.34 / 16.67 | 1 | **0** | WARN |
| `V7f_work_hz60` | 4→3→2 降档（work） | 8.33 / 8.34 / 16.67 | 2 | **0** | WARN |
| `V7_menu` | 菜单 1X | 25.0 / 41.67 / 41.67 | 0 | 0 | **PASS** |

发现：
1. **稳态/启动过渡**：固定 k 与 ceiling-不换档多数 **0 漏 vblank**；启动期第一次 k 应用（V7h_40）
   可出现 1 次 16.67ms 漏格；稳态偶尔 0–3 次/12–14s（约 0.1–0.2%），V7f/V5 中均**不在换档窗口**，
   更像 OS/DWM/提交偶发抖动（或 own presenter 逐帧定相偶发），需更长基线/逐 flip 对齐进一步定位。
2. **换档窗口**：本轮所有有效降档（4→3、3→2）窗口内 flip gap = **0**（`switch_gap=0`）→
   “换档本身无感”在翻转级得到验证（启动期首帧除外）。
3. 自动验收口径已成型：`badseq=0` + `switch_gap=0` 为硬门槛，稳态偶发 gap 先以 WARN 统计基线，
   后续优化（own presenter 定相/OS 抖动）后再收紧到 PASS=0。

### V8b（2026-12-21）：消除启动首帧换档 gap + 稳态 gap 基线（30s）
实现：`host_init_win.cpp` 在 `MGPU_K_CEILING=1` 时让 own presenter 以 **k=4**（=CeilingSelector
`start_k`）直接创建，避免自动档"先 k2 建、第一帧再 2→4"在启动首批造成 1 次 16.67ms 漏 vblank
（V7h_40 / V8_ceil_cap30_30 的 startup switch_gap=1 根因）。

结果：
- `V8b_cap30_hz60`（20s，不换档）/`V8b_cap35_hz40`（20s，不换档）：
  **init 不再产生 k 变更事件、`switch_gap=0`**（启动 gap 消除）；
  稳态 flip：p50=8.33ms、p99=8.34ms，偶发 gaps 2–3 次/20s（16.67–25.00ms，≈0.1%）；
- 对照 `V8_fixed_k3_30`（固定 k3、30s，无 ceiling）：1 次/30s（16.67ms）——
  **稳态偶发漏 vblank 是基线现象（与 ceiling/换档无关）**，固定 k 也存在；量级 ~0.03–0.15% flips，
  更像 own presenter 逐帧定相/提交或 OS/DWM 抖动，列为独立优化项（不属于换档逻辑）。









### V9（2026-12-21）：显示真值口径修正（计数器守恒）+ 长基线 + 4K 启动暖机

**1) 修正 V8 判据（采样混叠不是漏帧）**
`Present(1,0)` 在**本帧翻转前**就返回，逐 Present 读 `GetFrameStatistics` 的 `fs_sync_us` 会重复/跳变，
把正常的 2 次翻转读成一次 16.67ms gap（`V8b_cap30_hz60` 的那次 gap 实测 ΔSyncRefreshCount=+2、
ΔPresentCount=+2 —— 2 次翻转/2 新帧，**没有丢帧**）。
`analyze_flip_trace.py` 改为 **计数器守恒口径**：
- 滑窗 0.5s：`lost = ΣΔSyncRefreshCount − ΣΔPresentCount`（贴顶时应为 0）；
- 窗口内 `out_est` 最小值 ≥108 才计入（排除 game-bound / 1X 段）；
- 跳过首次 `fs>0` 之后 0.5s 的启动期（own presenter 首批固有的一次翻转错位）；
- 换档窗口（`k_ceil_request/k_apply_effective/k_display_first` ±0.3s，启动后事件）内：
  `lost≥1` 或 `t_present` 间隔 >13.33ms 即 FAIL；窗口外 submit stall 仅 WARN；
- 判定：FAIL = badseq / 贴顶 lost / 换档窗 stall；WARN = 窗口外 submit stall；PASS = 无。

**2) 历史数据按新口径重跑**：
- PASS（无换档基线 + 有效降档）：`V7g_fixed_k3`、`V8_fixed_k3_30`、`V8_ceil_cap30_30`、
  `V8b_cap30_hz60`、`V8b_cap35_hz40`、`V5_down60`、`V7_menu`、`V7b/V7c/V7e_work_*`、`V7h_*`；
- WARN：`V7f_work_hz40/hz60`（submit stall 0–2 次、显示 0 丢失）；
- FAIL：`V5_cycle`、`V5_rand`、`V6_4k_*`、`V6_work`、`V7_work_hz40`、`V7e_work_hz60`
  （含 game-bound 段或 4K 暖机容量不足，均需按上下文解释；`V7_work_*`/`V6_work` 是
  work-mode 伪影已在 V7 修正）。

**3) 长基线（1080p nodata+stream，V9）**
| run | 配置 | dPresent/dRefresh | lost_win | submit_stall | 判定 |
|---|---|---|---|---|---|
| `V9_fixed_k3_60` | 固定 k3，hz60，53.3s | 6395 / 6395 = 1.0000 | 0 | 0（max 13.14ms） | **PASS** |
| `V9_fixed_k2_60` | 固定 k2（最小 k），hz60，53.3s | 6396 / 6395 = 1.0002 | 0 | 1（15.75ms，未丢帧） | WARN |

→ **结论**：最优环境下贴顶稳态"漏 vblank"为 **0**（53s×2，k=2 与 k=3）；
V8 报告的"0.1–0.3% 偶发 gap"全部是采样混叠误报；偶发 submit stall（0–1 次/53s）
被翻转队列吸收，不影响显示。luan

**4) 4K 满速 + stream（`V9_4k_full_stream`，12s，auto）**：K 4→5→6（out 107→112→120）
| 时段 | k | exec p50 / max (ms) | 预算 k/120 | ΔRefresh / ΔPresent | 丢失 |
|---|---|---|---|---|---|
| 0–1s | 4→5 | 32.8 / 42.5 | 33.3 / 41.7 | — / 106 | — |
| 1–2s | 5 | 44.1 / 46.0 | 41.7 | 118 / 105 | 13 |
| 2–3s | 5→6 | 51.5 / 54.3 | 41.7 / 50.0 | 117 / 107 | 10 |
| 3–5s | 6 | 50.8→50.3 / 68.8 | 50.0 | 124→121 / 114→115 | 10, 6 |
| 5–6s | 6 | 47.3 / 51.4 | 50.0 | 115 / 114 | 1 |
| 6–10s | 6 | **39.0–39.7 / 40.7** | 50.0 | **120 / 120 每秒** | **0** |

→ **新发现**：4K 满速 `exec(k)` 有 **启动暖机高平台**（+5–10ms，约 5s）：
- 暖机期间 k4 exec=32.8≈预算 33.3、k5=44.1>预算 41.7、k6=50.8>预算 50.0 ⇒ 批迟到、
  0–5s 共丢 **49 个 vblank（≈5%）**，submit_stall 39 次；
- 暖机后 exec 降到 39.0–39.7，k6 余量 21%，**120/120 零丢失**；
→ 设计影响：① 容量表 `K_cons` 必须只用**暖机后**样本（或加 warmup 门控，暖机期不判可行性）；
  ② 启动策略应从 **k_max（或足以贴顶的 k）启动**，暖机后再按证据降档，避免"从 k4 逐档爬"
  在暖机期持续欠供+丢帧（0–5s 的 5% 丢失即此因）。

**5) 验收口径定稿（`tools/perf/win/analyze_flip_trace.py` v2）**：
硬门槛 = `badseq=0` + 近贴顶窗 `lost=0` + 换档±0.3s `submit_stall=0`；WARN = 窗口外 submit stall；
启动 0.5s 豁免。已同步到 `E:\mgpu_trackb_test\bench\perf\` 与 `src\tools\perf\win\`。

**6) 下一步**：(a) 4K 启动策略（k_max 起步 + 暖机后降档）；(b) `K_cons` 暖机样本剔除；
(c) 真机 P1 渲染侧能力信号接入（替换 bench 注入）。
### V10（2026-12-21）：暖机门控 + 暖机跳档（4K 启动策略）

实现（`include/mgpu/runtime/k_ceiling.h`，env `MGPU_K_CEIL_WARMUP_MS` 可覆盖，默认 5000ms）：
1. **暖机期不记容量样本**：`Feed()` 里 `InWarmup(now)` 时跳过 `cons_` 记录（V9 4K 暖机 exec 50.8
   会把 k6 误标为不可行）；`layoutReset`/离开 Freeze 重新开始暖机计时（own presenter 重建后需重新暖机）。
2. **暖机跳档**：STEADY 且暖机内，`starved || out < target*(1−0.05)` 连续 2 批（`warmup_jump_batches`）
   → 直接 `BeginChange(kmax)`（跳过中间档），之后走正常 TRANSITION/VERIFY；暖机结束后恢复逐档 +1 逻辑。
3. 单测：`mkcfg()`/T10 设 `warmup_ms=0` 保持原行为；新增 **T11**（暖机不记 exec 样本、暖机后开始记）、
   **T12**（暖机欠供 2 批 → 4→6 直接跳）、**T13**（暖机后不跳、恢复 +1）→ **49 passed / 0 failed**。

结果（1080p nodata+stream / 4K dataset+stream，trace 全开）：
| run | 配置 | k 轨迹 | 判定 | 说明 |
|---|---|---|---|---|
| `V10_4k_full_stream` | 4K，hz60，auto，12s | **4→6 @frame18（~0.4s）** | FAIL(暖机) | lost=42（V9=53）；1–4s 丢 8/7/7/5（exec 51.1→49.5 > 50 预算），5s 后 0 丢 |
| `V10_1080_up20` | 1080p，hz20，auto，10s | **4→6 @frame18（~0.4s）** | FAIL(启动)/PASS(稳态) | 0.4s 后 120/120；总 lost 22 = 启动 k4 段（4×20=80） |
| `V10_1080_work_hz60` | 1080p，hz60，WORK_FRAC=0.9，cap_mode=work，18s | 暖机后 4→3(~5.5s)→2(~7.5s) | **PASS** | dPres 1924/1925；换档窗 stall/lost=0 |
| `V10_1080_cap60` | 1080p，hz60，CAP_FPS=60，16s | 暖机后 4→3→2 | **PASS** | ratio 1.0017；exec 18.5→12.6→7.8 |

结论/边界：
- 暖机跳档把 4K 满速**到 k6 的时间从 ~2.2s 降到 ~0.4s**，总丢失 53→42；削掉了 k5 阶段的继续欠供。
- 4K 满速**残留丢失（0–5s，约 27 个 vblank）是 GPU exec 暖机本身超预算**（k6 exec 51.1→49.5 > 50ms 预算），
  算法无法消除 k6 之上的档：需在首帧前**预留暖机（dummy execute 预热 GPU，不展示）**或接受启动期短暂欠供。
- 暖机门控不阻塞正常降档：5s 后 `work`/`cap60` 场景仍按证据 4→3→2 且 PASS（零丢失、换档窗干净）。

下一步：(a) 启动前 GPU 预热（masked warmup：先跑若干批 XeFG execute 不 present，再出首帧）验证消除 4K 启动丢失；
(b) 真机 P1 渲染侧能力信号（shim 分点）接入；(c) 启动/暖机参数在真机 PBZ 上复测。

### V11（2026-12-21）：masked warmup（启动前 GPU 预热，只 Execute 不 Present）

实现（`src/runtime/host_present_win.cpp`，env `MGPU_K_CEIL_PREWARM_MS=<ms>`，默认 0=关）：
- `stage_present` 在 `stage_record_own` 之后插入预热分支：own 模式下从首批开始，前 `PREWARM_MS`
  内每批照常交付/Execute（GPU 满负荷），**不 Present**（swapchain 停在启动帧），提前 return；
  同时照常 `ring.ack + ack_advance + sync->presented_qpc`（避免 producer 判消费者失联 / credit 停滞）。
- 预热结束打印 `[own] prewarm done after X s, N batches executed -> start presenting`，之后正常走
  Present + CeilingSelector（selector 自身暖机计时从首次 Update 开始，可与 `MGPU_K_CEIL_WARMUP_MS` 配合）。
- `run_pbz_replay_win.py` PURGE 增加 `MGPU_K_CEIL_PREWARM_MS`。

结果（trace 全开）：
| run | 配置 | 预热 | 行为 | 判定 |
|---|---|---|---|---|
| `V11_prewarm_4k` | 4K dataset+stream，hz60，auto，15s | 5.0s / 148 批（~30 批/s=GPU 饱和） | 预热后 **exec(k4) 29.4–32.1ms**（暖机前 33→50ms），输出一直 120；**selector 0 次换档、不再跳 k6**；预热后 8s 只丢 **4 个 vblank**（V10=42 / V9=53） | FAIL(残留4) |
| `V11_prewarm_1080_cap60` | 1080p nodata+stream，hz60，CAP60，selector warmup=1s，15s | 3.0s / 144 批 | 预热后 4→3(frame76)→2(frame155) 证据门控降档，dPres 1323/dRefr 1320 | **PASS** |

结论：
1. **masked warmup 命中根因**：4K 满速启动毛刺就是 GPU 未暖机（exec 高平台）。预热 5s 后 k4 的 exec
   从 33–50ms 降到 ~30ms，输出直接 120，无需跳到 k6；启动期 vblank 丢失 53→4（降 92%）。
2. **残留 4 个丢失**（4–5s 各 1/3 个，exec max 33.5 略超 k4 预算 33.33）：k4 余量仅 ~10%，
   而 selector 只在 out 掉/starved 时才升档、**没有“容量余量不足就主动升档”规则** ⇒ 单批过预算
   会偶发丢 1 个 vblank。
3. 预热不破坏正常降档：1080 cap60 场景预热后按证据 4→3→2 且 PASS（0 丢、换档窗干净）。

下一步：(a) selector 增加 **容量余量主动升档**（暖机后 ConsP90(curK)+ovh > (1−γ)·k/C 即升档，
有上限保护，避免 k4@4K 这种 10% 余量档长期运行）；(b) 真机接入 P1 渲染侧能力信号；(c) 真机 PBZ 复测预热时长。

### V12（2026-12-21）：容量余量主动升档 + prewarm 与 selector 暖机联动

实现：
1. `k_ceiling.h`：Config 增加 `proactive_capacity_up`（默认 true）；STEADY 且非暖机、当前档有足够样本时，
   若 `ConsP90(curK) > (1−γ)·k/C_target` 连续 `up_trigger_batches` 批 → 主动升到下一可行档
   （不依赖 out 先掉）。暖机跳档/降档/撤销逻辑不变；`Reset/BeginChange` 清 `consTightRun_`。
2. `host_present_win.cpp`：`MGPU_K_CEIL_CAP_UP=0` 可关；若 `MGPU_K_CEIL_PREWARM_MS>0`（GPU 已预热），
   selector 自身暖机门控**默认缩短到 1s**（`MGPU_K_CEIL_WARMUP_MS` 仍可覆盖）。
3. 单测：T14（余量不足 → 主动升 4→5）、T15（余量足 → 不升）；T5 改用 exec=28（仍验证容量阻止降档）
   → **53 passed / 0 failed**。`run_pbz_replay_win.py` PURGE 增加 `MGPU_K_CEIL_CAP_UP`。

结果（trace 全开）：
| run | 配置 | 行为 | 数据 |
|---|---|---|---|
| `V12_4k_prewarm` | 4K stream，hz60，PREWARM=5s，selector warmup=2s，18s | 预热后 4→5（frame70，exec=32.17 超阈值 29.31，out 仍 120）；k5 稳态 exec p50 32.9（预算 41.7，余量 21%） | 11s 丢 7（3 在 sec1 k4 期）；5s 后 0 丢 |
| `V12b_4k_prewarm` | 同上但 selector warmup 默认（prewarm→1s） | 4→5（frame40，~0.8s）；k5 exec p50 30.7–32.6 但 p90 超 35.4 → **5→6**（frame127，exec 39.57）；k6 稳态 exec 39.1–39.7 | dPres 1310/dRefr 1316（6 丢，全在 0–3s）；**switch_lost=4（4→5 窗口）** |
| `V12_1080_cap60` | 1080p，CAP60，PREWARM=3s，15s | 4→3(frame75)→2(frame305) 证据降档；无主动升档 | dPres 1321/dRefr 1318；WARN=2 次窗口外 submit stall（显示 0 丢） |

结论：
1. 主动容量升档工作正常：4K k4（余量 ~10%）被识别为余量不足并升至 k5（余量 21%）；
   若 k5 的 p90 仍超 (1−γ) 预算，会继续升到 k6（V12b）——选择由**实测 exec p90** 决定，而非硬编码。
2. 长痛（持续偶发丢 vblank）被消除：5s 后 0 丢；但 **k↑ 切换本身在 4K 紧余量档会丢 4 个 vblank**
   （`switch_lost=4`，4→5 窗口）：k4 批节奏 33ms 而首个 k5 批 exec ≈40ms → 过渡批迟到。
   → 需要 up-transition 节奏修复（先在旧 k 预放慢/先让 limiter 收紧到位，或切换时丢弃 1 个在飞批）。
3. 预热 + 主动升档 + 暖机联动后，总丢失：V9 53 → V10 42 → V11 4/8s → V12b 6/11s（且 5s 后为 0）。

下一步：(a) **k↑ 过渡节奏修复**（4K 紧余量档切换不丢 vblank）；(b) 真机接入 P1 渲染侧能力信号；
(c) 真机 PBZ 复测预热时长与主动升档阈值（γ=0.15 是否合适）。

### V13（2026-12-21）：余量阈值降级为兜底 + 丢帧证据（slip）驱动主动升档

背景：V12 的 γ=15% 余量主动升档在 4K 满速把 k5（余量 8%、实测 0 丢帧）也判成"不足"推到 k6
（原始帧率 24→20fps），违背"高原始帧低 k"。按用户决策：**丢帧问题交给 FG 性能优化**，
selector 不应凭固定余量猜着升档。

实现：
1. `gamma_cons` 默认 **15% → 5%**（只做"明显过载"兜底；`MGPU_K_CEIL_GAMMA` 可覆盖）。
2. `proactive_mode`（默认 1=evidence；`MGPU_K_CEIL_PROACTIVE=off|evidence|margin`，兼容 `CAP_UP=0`）：
   - **slip 证据**：host 每批算 `slip = ΔSyncRefreshCount − k_applied`（**带符号**；批边界 ±1 采样
     噪声在窗口内抵消），selector 在贴顶（out ≥ 0.95·target）时 3s 窗口内求和；
     仅当 `Σslip ≥ 2` **且** `Σslip ≥ 3% × 窗口批数 × k`（丢失比例）→ 主动升档。
   - **余量兜底**：`ConsP90 > (1−γ)·k/C` 连续 `up_trigger_batches` 批（γ=5% 只拦明显过载）。
3. 单测：T16（k5 余量 8%、无 slip → 停 k5）、T17（slip 4 次 → 升 k5）、T18（game-bound 不记 slip）、
   T19（±1 噪声抵消不误升）→ **62 passed / 0 failed**。

结果（4K dataset+stream，hz60，PREWARM=5s，18s，trace 全开）：
| run | 行为 | 判定 |
|---|---|---|
| `V13_4k_prewarm`（旧 slip=正值计数） | 4→5(frame41) → **5→6(frame120)**（slip 噪声误触发） | lost 0；仍升到 6 |
| `V13b_4k_prewarm`（slip 带符号求和，阈值 2） | 4→5(frame42) → 5→6(frame83)（k5 偶发 1 slip 触发） | lost 7，switch_lost=3 |
| **`V13c_4k_prewarm`（带符号 + 3% 比例阈值）** | **4→5（frame41）后停 k5**（原始帧率 24fps，不再升 k6）；k5 稳态 exec p50 ~32–33 | **dPres=1317/dRefr=1317=1.0000，0 丢 vblank**；仅 WARN=1 次窗口外 submit stall(18ms) |
| `V13b_1080_cap60` | 4→3→2 证据降档（同前） | dPres 1322/dRefr 1319；0 lost；WARN=4 次窗口外 stall |

结论：`slip` 比例判据既能在 4K k4（12.5% 丢失率）及时升档，又不会因 k5 偶发单次 slip 推到 k6；
4K 满速最终停在 **k5（原始 24fps）+ 0 丢 vblank + 换档窗无 stall**，"高原始帧低 k"与"无缝"同时满足。
默认 γ=5% 在 1080p 更不会触发（余量 33–43%）。

下一步：(a) `slip` 证据接入 k_ceil_state 日志（真机标定丢帧比例阈值 3%）；(b) 真机 P1 渲染侧能力信号；
(c) 真机 PBZ 复测 PREWARM/γ/slip 阈值。

### V14（2026-12-21）：slip 证据埋点进 `k_ceil_*` 事件日志（真机标定用）

- `k_ceiling.h` 增加 getter：`SlipAccum()` / `SlipWinN()` / `ProactiveMode()` / `GammaCons()`。
- `host_present_win.cpp`：`k_ceil_request` / `k_ceil_state` 事件追加
  `slip=<Σ> winN=<窗口批数> mode=<0|1|2> gamma=<f>`；
- 冒烟 `exp66_V14_smoke_cap60`（1080p，CAP60，PREWARM=3s，12s）：
  4→3→2 证据降档、`PASS`（dPres 839/dRefr 836，lost_win=0，stall=0），事件行形如
  `k_ceil_request,from=4 to=3 ... exec=17.35 slip=0 winN=0 mode=1 gamma=0.05`。
- 目的：真机上可直接看 slip 累积/窗口批数来标定 `slip_lost_frac=3%` 与 `slip_window_ms=3000`。

### V15（2026-12-21）：回归矩阵 + 两处修正（验校等 out settle、γ 5%→3%）

回归（1080p nodata+stream / 4K stream，trace 全开，8 组串行）暴露的问题与修正：
1. **降档校验读到未 settle 的 out**（`V15_down60` 3→2 被误判 accept → 2→3 up → 振荡）：
   k 变更后 out 窗口重建期仍含旧档翻转（0.6s 窗只积了 <0.2s 样本）→ 误读 120。
   修：Input 增加 `outSettled`（host：0.6s 长窗样本跨度 ≥0.4s 才 true）；selector 在
   Transition/Verify 遇到 `!outSettled` **暂停校验计数**（不判好坏）。单测 T20（未 settle 不 accept、
   settle 后 out=80 → undo+blocked）。
2. **γ=5% 仍在 4K k5 边界误升 k6**（V15_4k_prewarm 5→6：p90+ovh≈41.1 vs 阈值 40.94）：
   γ 默认再降到 **3%**（阈值 41.8）——余量只兜底明显过载，丢帧交给 slip 证据 + FG 优化。
3. 单测：**67 passed / 0 failed**。

回归结果（修正后 `V15b`）：
| run | 期望 | 结果 |
|---|---|---|
| `V15b_work60` | 暖机后 4→3→2 | **PASS**：4→3→2，18s `dPres=dRefr=2164` ratio 1.0000，stall=0 |
| `V15_jit40` | 供给尾部不足→k5 不抖 | **PASS**：4→5 后稳（out120，0 丢） |
| `V15_rand`（20:60:500） | 不盲探降档 | **PASS**：ratio 1.0000，0 丢，无换档 |
| `V15_up20` | 暖机跳档 4→6 | 4→6 @frame18 ✓；FAIL 仅因启动 k4 段 game-bound（80fps） |
| `V15_down45`（hz29.5+CAP45） | 降 k3 校验失败→撤销+blocked | ✓ 3→4 undo, blocked=3，不再重试 |
| `V15b_down60`（hz40+CAP60） | 4→3 accept；3→2 应失败撤销 | 4→3 ✓；3→2 仍偶发 accept→up→振荡——**bench 伪影**：k2 下 pacing 出现 `in_iv 16.7ms / batch 16.6ms`（harness 输入跑成 60fps，out 读 120），不是真实 40fps 游戏 |
| `V15_menu` | 菜单 freeze | ✓ `state=freeze reason=lifecycle`（工具 FAIL=1X present 比 0.35 属预期） |
| `V15/V15b_4k_prewarm` | 4→5、停 k5、0 丢 | 本轮 bench 噪声大：V15 4→5→6（γ5%），V15b **4→6 且丢 51**（预热后 out 仍 99、exec 51 → 说明 5s prewarm 在本轮负载下不够 / 系统抖动）；V13c 曾 0 丢 @k5 |

结论：outSettled 修正是必需的（防止 k↓ 校验被旧档翻转骗过）；γ=3% 降低误升；
4K 启动/预热对系统负载敏感（同配置 V13c 0 丢 vs V15b 51 丢）→ 真机需实测并考虑更长/自适应 prewarm。

下一步：(a) 真机 P1 能力信号接入 + PBZ 复测；(b) prewarm 结束判据改为"exec 连续 N 批进入稳态"而非固定时长；
(c) down60 类场景在 bench 用 WORK_FRAC 固定帧耗时（避免 harness 睡眠伪影）再验一次。

### V16（2026-12-21）：自适应 prewarm（exec 稳态判据）+ 校验容差收紧 + 暖机跳档估算

实现：
1. **prewarm 结束判据改为 exec 稳态**（`host_present_win.cpp` + `own_presenter_win.cpp`）：
   - 新增 `own_presenter_prewarm_tick()`：prewarm 期（不 Present）用独立 allocator/list 解析已 armed 的
     exec timestamp query 并读回（否则 `gqe` 只在 present 的首帧 copy list 里 resolve → 预热期永远没样本，
     实测 `exec_n=0` 只能跑满 max 时长）。
   - 判据：至少 `PREWARM_MIN_MS`（默认 1500ms）且最近 `PREWARM_STEADY_N`（默认 6）个新 exec 样本
     `(max−min) ≤ 15%·p50` → reason=steady；否则到 `PREWARM_MS`（max）→ reason=max。
     新 env：`MGPU_K_CEIL_PREWARM_MIN_MS` / `MGPU_K_CEIL_PREWARM_STEADY_N`（PURGE 已加）。
2. **`verify_tol` 6%→3%**：V16c down60 中 k2 实际只有 ~108（94%）却按 6% 容差被判"校验通过"→ 又 up →
   振荡；收紧到 3%（good 需 ≥ target·0.97=112.5）。
3. **暖机跳档目标按欠供比例估算**：`nk = clamp(ceil(curK·target/out), curK+1, kmax)`（不再一律 kmax）；
   单测 T12 相应调整（out=85 → 估算 k6）→ **67 passed / 0 failed**。

结果：
| run | 结果 |
|---|---|
| `V16b_prewarm_4k`（首版） | prewarm `exec_n=0` → 只能跑满 9s（暴露 resolve 问题，已修） |
| `V16c_prewarm_1080_cap60` | prewarm **3.42s (steady, exec_n=10)**；4→3→2；**PASS** dPres=1324/dRefr=1324，0 丢，stall=0 |
| `V16d_prewarm_1080_cap60` | prewarm **3.45s (steady)**；4→3→2；**PASS** dPres 1323/dRefr 1322 |
| `V16d_down60_wf`（WORK_FRAC=0.9） | 4→3 accept；3→2 校验 out=108.3 < 112.5 **失败→undo→blocked=2**，不再振荡（9 丢全在 k2 校验窗，属预期） |
| `V16d_4k_prewarm`（PREWARM_MS=9000 自适应） | prewarm **7.27s (steady, exec_n=13)**；4→5(exec 32.5 兜底) → 5→6(exec 38.9)；11s 丢 6（switch_lost=1），比 V15b 的 51 好但仍偶发 |

结论：prewarm 自适应判据可用（1080 约 3.4s、4K 约 7.3s 进入稳态）；verify_tol=3% 修掉了"94% 输出被
判降档成功"的振荡；暖机跳档改为按欠供比例估算，避免一律跳到 kmax。4K 仍偶发升到 k6 且有少量丢帧
（bench 系统负载敏感），需在真机复测并继续标定 slip/margin 阈值。

下一步：(a) 真机 PBZ 上用新埋点（slip/exec/outSettled/prewarm 日志）标定各阈值；(b) 4K k5/k6
升档判据再核（γ=3% 下仍触发的一次是哪条路径，可在 k_ceil_request 加 reason detail）；(c) 收尾回归。

### V17（2026-12-21）：`k_ceil_request` 增加 trigger 触发来源（slip / margin / warmjump / under / down）

实现：
- `k_ceiling.h`：`TriggerName()`（`warmjump`/`slip`/`margin`/`under`/`down`），在四处 `BeginChange` 前写入；
  `Reset`/`BeginChange` 复位。
- `host_present_win.cpp`：`k_ceil_request` 事件追加 `trigger=%s`（紧跟 reason）。
- 单测：T12 校验 `warmjump`、T14 校验 `margin`、T17 校验 `slip` → **70 passed / 0 failed**。

验证（`V17_4k_prewarm`，4K stream，hz60，PREWARM_MS=9000 自适应，20s）：
- prewarm **6.20s (steady, exec_n=11)**；首条换档
  `k_ceil_request from=4 to=5 ... reason=up trigger=warmjump out=110.3 exec=33.83` → **估到 k5 而非 k6**；
  此后全程 k5（n=5 后不再升档），exec p50 **33.3–34.3ms**（预算 43.1，余量 ~21%）；
- 逐秒：sec1 丢 3（换档过渡）、sec2–11 **0 丢**、sec12 尾 2（stop 阶段）；`switch_lost=0`。
- 结论：trigger 埋点可用；暖机跳档估算到 k5，4K 停 k5 时 10s 零丢失。

下一步：(a) 真机 PBZ 上用 trigger/slip/exec 日志标定阈值；(b) 真机 P1 能力信号；(c) 收尾回归与文档汇总。

### V18（2026-12-21）：真机 PBZ 首轮结果与修正（供给用 work_p50 / 容量只记 exec / 线性上界）

真机首轮（`logs\gamepbz_ceil_baseline_*` / `gamepbz_ceil_default_*`，120s/180s，未进菜单）：
- **default**：prewarm 3.44s(steady, exec_n=6)；`4→5(trigger=margin, frame41)` → `5→6(trigger=margin, frame90)` →
  **之后 3456 批全在 k=6**（原始帧率仅 20fps）；`Ftail` 在 k5 之后为 0；无任何 down。
- 指标：k4 exec p50 22.8 / submit p90 34.2；k5 exec 28.7；k6 exec 33.2 / submit p50 4.9 p90 13.8；
  out=120 恒定，bp=33/41.7/50ms；`[host] cap: HeldAtC ... wait=28.9ms work=12.7ms`（**游戏 native≈79fps**）。
- 根因（三条）：
  1. **供给信号缺失**：`CAP_MODE=auto` 只在 wait<1ms 用 period；限帧器压住后 cap=0 ⇒ `F_tail=0` ⇒ 永不满足降档供给门控（卡 k6）。
     实际上 producer `cap.work_p50=12.7ms`（P2-5 限帧免疫）就在 DfSync 里可用。
  2. **容量表被 CPU 抖动污染**：原 `exec+ovh(prep+submit)` 计入容量，真机 submit p90 34–40ms（与 GPU 无关）
     ⇒ k4 一开始就 `exec+ovh p90=56ms > 33.4ms` 触发 margin 升档；k5 也 `42.1 > 41.8`。
  3. **常量容量上界过保守**：`ConsProven(k<curK)` 用 `exec(curK)` 作上界；真机 exec ∝ k
     （k2 10.4 / k3 14.9 / k4 23.1 / k5 30.6 / k6 33.2），k4 后永远下不去。
- 修正（V18）：
  - `CAP_MODE=auto`：wait≥1ms 时改用 `work_p50`（>0.5ms）——真机 native 能力信号；
  - 容量表只记 GPU `execMs`（`ovh` 不再入表；CPU 抖动交给 slip/out 证据）；
  - `ConsProven` 未访问更低档用**线性上界** `exec(curK)·k/curK`。
- 验证：离线用真机数字回放（`work=12.7`、exec 表、k6 起步）→ **6→5→4→3→2（≈9.5s）稳定 k2**；
  新增单测 **T21**（真机数字回放应降到 k2）→ **73 passed / 0 failed**。已重建部署 `bin\mgpu_vrr_host.exe`。
- 预期真机 `default`：先落到 k2（原始 60fps，唯一剩余约束是 kmin=2），margin 不再误触发。
### V19（2026-12-21）：真机第二轮（振荡）分析与修正 —— outSettled 门控 + 失败冷却

真机第二轮（`logs\gamepbz_ceil_default_周一022612_233158`，3.5min，未进菜单）观察：
- **k 变化 46 次**（5↔4 共 18 次、4↔3 共 12 次、3↔4/undo、3↔2 等），典型链：
  `4→3(down) → verify out≈87~106 失败 → undo/blocked=3 → 立刻 under 升 4→5 → 再 down 4→3 …`。
- 按 k 统计（pacing trace）：k4 稳定 out=120（exec p50 24.5）、k3 out p50 **106**（exec 15.1，submit p50 26.6）、
  k2 out **80**（submit p50 25.9）；即该场景**实际可持续档是 k4**（游戏≈40fps，k3 需要正好 40fps 处于边缘）。
- 供给信号 `work_p50` 在真机不可靠：UE5 异步呈现队列使 `work` 在限帧器压住时偏小且随 k/等待抖动
  （cap_ms 9.7–22ms → Ftail 45–100 乱跳；k4 时显示 ~90–100fps，实际游戏只有 ~40fps）→ 不断尝试降到 k3。
- 两个放大器：① 撤销后 out 窗口未 settle（仍含 k3 失败期的低 out）→ 立刻触发 `under` 升档；
  ② `blockedK_` 靠 Ftail 提升解锁，Ftail 噪声让它 1–2s 就解锁 → 再次下探 → 振荡。

修正（V19）：
1. **Steady 门控 `outSettled`**：out 窗口没 settle（刚换档/撤销后重建期）时不判任何触发
   （under/slip/margin/down 全部暂停），避免撤销后被旧档低 out 误导升档。
2. **降档失败冷却 `block_retry_ms`（默认 300000ms=5min；0=仅 layout/scene 解锁；env `MGPU_K_CEIL_RETRY_MS`）**：
   不再按 Ftail 提升解锁（真机供给信号不可靠）。
3. 单测新增 T22（撤销后 unsettled 不 under 升档）；T4 改用冷却解锁 → **78 passed / 0 failed**。

预期真机 default（V19）：启动后最多一次 k4→3 试探失败 → undo + blocked=3（5min 内不再下探）→ 稳定 k4（原始 30fps, out120）。
遗留问题：真机原生帧率测量不可靠（work/period 都被限帧器/异步队列影响），要真正选到 k3 需要
"可信供给信号"（例如短释放窗口测量 / 或接受 5min 一次试探）；k3 是否能稳 120 也需真机再验（out106 说明只有~88%）。
### V20（2026-12-21）：GPU 帧忙时探针小工具验证（`mgpu_gpu_busy_probe`）

目标：验证"在 `ID3D12CommandQueue::ExecuteCommandLists` 前后插入 timestamp-only command list"
能否**逐帧准确**测 GPU 忙时（且不受外部限帧影响）。
- 新工具：`tools/gpu_busy_probe_win.cpp`（CMake target `mgpu_gpu_busy_probe`，产物 `build\Release\mgpu_gpu_busy_probe.exe`）。
  - vtable patch `ID3D12CommandQueue::ExecuteCommandLists`（slot 10，与 shim 将采用的方式一致）；
  - 每次拦截：同队列先提交一条只做 `EndQuery(TIMESTAMP)` 的极小列表 → 原提交 → 再一条 EndQuery；
  - 对照真值：workload command list 内自带 start/end timestamp；
  - 参数：`--frames/--clears/--alt a,b/--sleep-ms/--w/--h`（`--sleep-ms` 模拟外部限帧）。
- 结果（本机，timestamp freq=100MHz）：
  | 场景 | inlist(真值) | hook 测得 | 差 | wall |
  |---|---|---|---|---|
  | clears=400（冷 10.9→稳态 2.44ms） | 2.44ms | 2.47ms | +28~197µs | 2.5ms |
  | clears=200 + sleep 33ms | 5.52ms | 5.59ms | +70~80µs（偶发 +0.5~0.6） | 45ms |
  | alt 1000/50 + sleep 33ms | 25.1 / 1.4ms | 25.1 / 1.5ms | +50~70µs（偶发 +0.8ms） | 45ms |
  | clears=0（空负载） | 0 | 0.07~0.7ms | 探针底噪 | — |
- 结论：**逐帧准确**（典型误差几十~200µs；空/极小负载底噪约 0.1~0.8ms）；**不受外部限帧影响**
  （wall 33–47ms、测到的是 GPU 忙时 5.5/25/1.4ms）；逐帧交替负载也能逐帧跟踪。
- 下一步：把该探针接进游戏进程（`fakerFG/dxgi_hook_win.cpp` 已拿到 ID3D12CommandQueue），
  真机 PBZ 用"低画质档 + 游戏内限帧 30"场景验证：预期 GPU busy ≈ 实际渲染耗时（≪33ms 帧间隔）；
  数据写入 DfSync cap 新字段供 selector 使用。
### V21（2026-12-21/22）：GPU 帧忙时探针接入 fakerFG（真机观测，`MGPU_GPU_PROBE=1`）

- 新增 `include/mgpu/runtime/gpu_frame_probe.h` + `src/runtime/gpu_frame_probe_win.cpp`（编进 `fakerFG.dll`）：
  - `on_queue(dev)`：在 `dxgi_hook_win.cpp` 的 4 处 `mgpu_capture_present_queue(dev)` 后调用；拿到游戏
    `ID3D12CommandQueue` → vtable patch slot10（`ExecuteCommandLists`）、建 query heap(1024)/readback/fence；
  - `on_present()`：在 `detour_present/detour_present1` 入口（限帧器等待之前）调 → 帧边界聚合 + 非阻塞读回；
  - 每次拦截提交：ts-only list(before) → 原提交 → ts-only list(after)（同队列 FIFO）；一窗攒满/索引将尽时
    提交 `ResolveQueryData`，下一个 Present 确认 fence 后读回；输出 CSV：
    `t_ms,frame,busy_ms,wall_ms,intercepts`（`MGPU_GPU_PROBE_CSV`，默认 cwd\gpu_busy.csv）；
  - 仅 `MGPU_GPU_PROBE=1` 启用；通过 `mgpu_shim.ini` 注入游戏进程（调用 `shimini::buffer()` 先加载 ini）。
- 部署：`fakerFG.dll` 更新到 bin 与 PBZ 目录（dxgi/nvngx/fakerFG 三份；旧文件备份 `.mgpu_pbz_bak_v21`）；
  `mgpu_shim.ini` 追加 `MGPU_GPU_PROBE=1`、`MGPU_GPU_PROBE_CSV=E:\mgpu_trackb_test\logs\gpu_busy_pbz.csv`。
- 真机验证场景（待用户跑）：PBZ 低画质档 + 游戏内限帧 30 → 预期 `wall_ms≈33.3`、`busy_ms≈GPU 实际渲染耗时`（≪33）；
  去掉游戏内限帧/或改 60 → `wall_ms` 变化而 `busy_ms` 不随之变化 ⇒ 证明测的是 GPU 忙时而非帧间隔。

### V21b（2026-12-22）：GPU 探针真机首跑崩溃（device removed 0x887A0005）修复

- 首跑（DLSS 超级性能，>55fps）：探针已写入 3307 帧后崩溃；`fakerFG.log` 末尾
  `dxgi: present took 0ms (gap 5484ms) hr=0x887A0005` = `DXGI_ERROR_DEVICE_REMOVED`。
- 崩溃前数据（`gpu_busy_pbz_v21a_crash.csv`）：busy p50=16.24ms / p90=19.29，wall p50=16.51ms，
  `intercepts` 平均 **16.7 次/帧**（UE5 每帧 15~30 次 ExecuteCommandLists）。
- 根因（探针自身）：旧版 4 槽 ts allocator 环形，`WaitFenceSmall` 只等 2ms 就继续 `Reset()`
  → **在飞的 allocator 被重置**（D3D12 违规）⇒ device removed；且无锁，多线程提交竞争。
- 修复（V21b，`gpu_frame_probe_win.cpp` 重写）：
  1. 8 槽 ts 资源；**只用 fence 已完成的槽**，没有空闲槽就本帧放弃插桩（绝不等/不重置在飞对象）；
  2. `SRWLOCK` 保护全部状态（HookExec / on_present / Resolve 异步读回）；
  3. 每帧只插 **2 条** ts list：首个渲染提交前（start）+ Present 入口（end，限帧等待前）——
     额外提交从 ~33 条/帧 降到 2 条/帧；resolve 用持久 allocator/list。
  4. busy = end − start（GPU 做满时≈GPU 忙时；CPU-bound 提交分散时含提交间隙，属上界，先观测）。
- 已重新部署 fakerFG.dll（3 份）到 PBZ 目录；首跑 CSV 另存为 `gpu_busy_pbz_v21a_crash.csv`。

### V21c（2026-12-22）：真机第二轮稳定（13344 帧）+ 探针口径修正（end=最后一笔提交，不含帧尾限帧等待）

- `gpu_busy_pbz.csv`（V21b，约 243s，**无崩溃**，13344 帧）：
  - 未限帧段（帧 1–10919）：wall p50 **14.78ms**（≈68fps），busy p50 **14.60ms** ⇒ 该画质/DLSS 超级性能下**GPU-bound**；
  - 游戏内限帧 30 段（帧 10920–13344）：wall p50 **33.29ms**，busy p50 **33.29ms** —— V21b 的 end ts 插在
    Present 入口（限帧等待之后/游戏 sleep 之后），把"游戏内 30fps 限帧的等待"也算进了 busy（探针口径问题，不是 GPU 忙时涨了）。
- 修正（V21c，重新编译部署）：start 仍是本帧首个 ExecuteCommandLists 之前；**end 改为每次提交后的
  ts 并覆盖为最后一笔**（最后提交的 GPU 完成时刻），不再在 Present 入口补 end → 帧尾的限帧/睡眠不计入；
  槽位 24、仍无阻塞/线程安全。
- 待真机复测：预期限帧 30 段 `wall≈33.3ms` 而 `busy` 回落到真实 GPU 渲染耗时（与未限帧段同量级或更低）。

### V21c/V21d（2026-12-22）：限帧 30 场景下探针口径：makespan → 逐提交成对求和

- V21c（start=首个提交前, end=每次提交后覆盖最后）：
  - 未限帧段：busy p50 **15.74ms** / wall p50 **16.30ms**（GPU-bound，≈68fps 一致）；
  - 限帧 30 段：busy p50 **33.23ms** ≈ wall 33.27ms —— 仍≈整帧；发现限帧段每帧 **~29–31 笔提交**
    （未限帧仅 ~7–9 笔）：提交被分散到整帧（游戏内限帧把提交节奏拉开/中间有间隙），makespan 跨过了间隙。
- V21d（修正口径）：**每笔提交成对 (before, after) 两个 timestamp**，帧 busy = Σ(after_i − before_i)
  （各提交自身 GPU 执行时间之和，**不含提交间隙/限帧等待**）；槽位 64、仍无阻塞；kQ=1024 一窗可容纳 ~500 对。
- 部署 V21d；待真机验证：限帧 30 段预期 `wall≈33.3ms` 而 `busy 明显小于 33ms`（真实 GPU 渲染耗时）。

### V21d 真机结果（2026-12-22，`gpu_busy_pbz.csv`，2683 帧 / ~65s，无崩溃）

- 行：`t_ms,frame,busy_ms,wall_ms,intercepts`；`busy = Σ(after_i − before_i)`（逐提交 GPU 时间之和）。
- 阶段 1（进游戏前，wall p50 16.5ms ≈60fps）：busy p50 **3.35ms** / p90 6.02（intercepts p50 6）⇒ GPU 只忙 20%，**非 GPU-bound**。
- 阶段 2（游戏内限帧 30，wall p50 **33.33ms**）：busy p50 **11.81ms** / p90 13.38（intercepts p50 30）
  ⇒ **探针正确把限帧等待排除**（33.33 vs 11.81，GPU 只占帧 35%）。
- 两阶段 busy 不同（3.35→11.81）主要因为场景不同（进游戏后更重；UE5 也可能随帧预算调整画质），
  要严格 A/B 需**同一场景内**切换限帧。
- 结论：GPU 帧忙时探针在真机可用；PBZ 该画质下 GPU 有大量余量（~12ms/33ms），帧率上限来自 CPU/引擎
  或显式限帧 ⇒ 对 selector：GPU busy 用于判 GPU-bound 与容量上界，CPU-bound 的原生帧率仍要靠短释放窗口。

### V21d 同场景严格对照结果（2026-12-22，`gpu_busy_pbz.csv`，17022 帧）

按 wall_ms 自动分段（同画面/同设置，操作：不限帧→限帧30→不限帧）：
| 段 | 帧数 | wall p50 | busy p50 / p90 | intercepts p50 |
|---|---|---|---|---|
| 游戏画面 uncapped #1（4487:11758） | 7271 | **16.21ms** | **12.48 / 12.95** | 29 |
| 游戏画面 capped 30（11758:14071） | 2313 | **33.38ms** | **11.42 / 11.76** | 30 |
| 游戏画面 uncapped #2（14071:17022） | 2951 | **15.55ms** | **12.33 / 12.91** | 29 |
- **限帧 30 时 wall 翻倍（16.2→33.4ms），busy 基本不变（12.5→11.4ms）**；放开后回到 12.3/15.6ms。
- 结论：GPU 帧忙时探针在真机严格对照下成立：**测的是 GPU 渲染耗时，不是帧间隔/限帧等待**；
  PBZ 该场景 GPU 忙时 ~11.4–12.5ms（uncapped 60fps 时 GPU 占用 ~77%，近似 GPU-bound）。
- 另：intercepts≈6 的低 busy 段（~3ms）对应非游戏画面/加载阶段（与 gameplay 的 29–30 笔/帧提交不同）。
- 下一步：把 `gpu_busy_p50/p90` 写入 DfSync cap 字段（+ trace），selector：
  GPU-bound 时 `F≈1/busy_p90` 作供给证据，CPU-bound 时配合短释放窗口；miss 预算容忍偶发缺帧。

### V21e（2026-12-22）：GPU busy 探针 → DfSync + 短释放窗口 + miss 预算

1. **DfSync 追加两块**（末尾，偏移不变；`sizeof DfSync` 1920→2048≤4096）：
   - `DfGpuBusy gpu`：valid/gen/qpc_ms/frames/busy_p50_us/busy_p90_us/wall_p50_us/intercepts_p50；
     `gpu_frame_probe_win.cpp` 在 128 帧统计环上每 1Hz 发布（写入后 `InterlockedIncrement(gen)`）；
   - `DfReleaseProbe probe`：req/ack/native_p50_us/n/gen/qpc_ms。
2. **host（`host_present_win.cpp`）**：
   - 读 `DfSync.gpu`（seqlock）→ `Input.gpuBusyP90Ms/gpuWallMs`；
   - 每 12s（ceiling auto、K>kmin、非 frozen）`probe.req++`；读到新 `probe.gen`（n≥3）→ `cap_ms=native_p50_ms`（覆盖 work 噪声，20s 内有效）+ `Input.supplyFresh=true`；
   - `k_ceil_request/k_ceil_state` 日志追加 `gpu90=.. /.. probe=..`。
3. **selector（`k_ceiling.h`）**：
   - GPU-bound 分支：无 producer 供给时若 `gpuBusyP90Ms ≥ 0.85·gpuWallMs` → 用 `busy_p90` 作供给样本（F≈1/busy）；
   - `supplyFresh` + F_tail 提升 ≥8% 才解 DOWN_BLOCKED（避免每次 probe 重试失败档）；
   - **miss 预算**：verify good 改为 `!starved && verifyMiss ≤ max(1, ceil(1.5%·verifyN·k))`（slip 缺帧计数）；
     单测 T23/T24（GPU-bound 供给降 k2 / 非 GPU-bound 不供给）→ **83 passed / 0 failed**。
4. **producer（`xm_producer_win.cpp`）**：看到 `probe.req` 变化 → 放开限帧 12 帧，测 Present 入口间隔（丢弃前 2 个）中位 → 写 `probe.native_p50_us` + ack + gen。
5. 已 rebuild/deploy：`mgpu_vrr_host.exe`、`fakerFG.dll`(3 份)、`xess_mfg_producer.dll`（旧文件备份 `.mgpu_pbz_bak_v21e`）。

真机预期：`default` 稳态后每 12s 一次 0.3s 释放窗口 → `probe≈16~17ms`（F≈60）→ 4→3 校验通过（miss≤1.5%），
若 2×60 能贴顶则到 k2，否则 k2 校验失败 → undo + blocked=2（只在 probe 显示供给显著提升或 5min 后才重试）。

### V21f（2026-12-22）：DLAA 真机复测 → 短释放窗口弃用；GPU busy 作供给

关键背景补充：本轮 180s 是在 **DLAA** 档位（游戏原生 35~40Hz），并非之前探针测试的 DLSS 超级性能档。
更正此前"UE5 随帧预算伸缩"的推断：
- DLAA（4K 内部分辨率）：probe 单独实测过超性能档 uncapped 16.2ms/busy 12.4ms（≈60fps，GPU 77%）；
  带 consumer DLAA：wall 32ms（k4 tick 30fps）/ GPU busy **27.5ms**（≈36fps，GPU 86%）——是 **GPU-bound**，
  原生 35–40fps 与 busy 一致；`k* = ceil(116/36) = 4`，k3（需 40fps）不可行、k2 更不行 ⇒ **k4 是正确稳态**。
- 但 V21e 短释放窗口在真机不可用：
  1) 仅放开 producer 限帧没用——消费端仍按 120/k 批/s 消费，ring/credit 反压把 producer 卡在 ~C/k，
     所以 probe 测到 26~36ms（≈消费节奏）而不是原生 16~28ms；
  2) 窗口期间 out 掉落触发 `under` 升档 → 与 probe 的 F≈33 互相拉扯 → **171s 内 20 次换档振荡**
     （k6 45% / k5 39% / k4 16%），flip 少 236 帧（1.2%）、submit_stall 31（max 223ms）→ 用户体感周期性掉帧抖动。
- 决策（V21f 已实现/部署）：
  1) **短释放窗口默认关闭**（`MGPU_K_CEIL_PROBE=1` 才开）；
  2) cap auto 恢复为"仅限帧器未压时用 period"（真机实测压住时 work≈tick 不可作供给）；
  3) **GPU busy 作供给**：`gpu_bound_frac` 0.85→**0.50**（DLAA 0.86 ✓ / 超性能 0.77 ✓ / 加载 0.2 ✗），
     即 GPU 占比高时 `F_tail = 1000/busy_p90`（DLAA→36fps→k4；超性能→80fps→k2/k3 由 verify 兜底）；
  4) 新增 `MGPU_K_CEILING_START_K`（2..6）供人工标定/固定起点；
  5) 单测 83/0；host 重新构建部署（`bin\mgpu_vrr_host.exe`）。
- 预期（DLAA default，无 probe）：启动后在 k4 稳态（GPU busy 27.5ms 供给 → k*=4），不再有 5/6 振荡与周期抖动；
  超性能档若 GPU busy 12.4ms（F≈80）→ 可降 k2/k3，由 miss 预算 verify 兜底。

### V21g（2026-12-22）：场景“低→高→低”回低负载不降档的根因与修复

真机 run `gamepbz_ceil_default_周二022612_005924`（用户主动关闭脚本，数据完整）：
- k 分段：k4 5.8s → 试 k3 0.9s（verify 失败 → undo + **blocked=3**）→ k4 45.5s → 负载升高 4→5(2.4s) → 4→5→6(2.8s)
  → 6→5 down 后 **一直 k5（2256 框/≈95s）直到结束**。
- 事件（7 次）：高负载期 `5→4 down` 的 verify 因 out=100.4/漏帧失败 → undo 回 5 且 **blocked=4**；
  之后负载回低（GPU busy 35→12ms，F_tail 28→80）却**不解锁** —— V21e 把 blocked 解锁条件改成
  "时间冷却 5min 或 supplyFresh（短释放窗口）"，而 probe 已默认关闭 → 5min 内永不降档。
- 修复（V21g，`k_ceiling.h`）：blocked 解锁改为 **F_tail 相对 blockedFtail_ 提升 ≥ unblock_gain(8%) 即解锁**
  （不再要求 supplyFresh）；GPU busy 是 1Hz 稳定量，不会重现早期 work 噪声抖动。单测新增 T25 → **85/0**。
- 另：`gpu_frame_probe_win.cpp` CSV 改为每次游戏启动清空（原来 append 跨轮累积）。
- 已重建部署 `bin\mgpu_vrr_host.exe` 与 `fakerFG.dll`（3 份）。预期：低→高→低 时高负载升 k，回低负载 F_tail 上升 → 解锁 → 逐档降回。

### V21h（2026-12-22）：V21g 真机数据（k 随负载正确方向变化，但仍 25 次换档）+ 噪声/安全系数修正

run `gamepbz_ceil_default_周二022612_011015`（173s，DLAA）：
- k 确实按负载方向走：低负载 k4（多段 20~22s 稳态）、高负载升 k5/k6；blocked 能按 F_tail 恢复解锁（k3 被重试 3 次）；
- 但仍有 **25 次请求/173s**：
  1) **k3 三次全部 verify 失败**（out 85~90）：GPU busy=24ms→按 1/busy 得 F≈41.7，但 k3 段实际 `in≈26~33ms`
     → 真实帧 ~31~32ms（32fps）——GPU busy 不含 CPU/引擎开销，**高估 25%**；
  2) **4↔5 振荡**：busy p50 25.8 / p90 28.7 但 1Hz 样本在 22~30ms 波动 → F=1000/busy_p90 在 33~45 跳，
     eps_down=3% 太紧 → 4→5(under/slip) 与 5→4(down) 反复；
  3) flip：dPres 20579/dRefr 20749（少 0.8%）、switch_lost=8、submit_stall 41(max30ms) —— 来自失败 k3 试探与换档瞬态。
- 修正（V21h）：
  1) host 对 `DfSync.gpu` 的 1Hz 样本取**最近 8 个中位**（去噪），并用 `busy_p50 × 1.25`（安全系数补 CPU/引擎）作供给：
     DLAA 25.8→32.3ms→F≈31→k*=4（不再试 k3）；超性能 12.4→15.5→F≈64→k2/k3 可试；
  2) `eps_down` 3%→**8%**；`unblock_gain` 8%→**15%**（防 F 噪声解锁重试失败档）；
  3) 新增 `settle_batches=8`：进入 STEADY 后 8 批静默（不判 under/slip/margin/down），消除换档瞬态 dips 引发 4→5；
  4) 单测 85/0；重建部署 `bin\mgpu_vrr_host.exe`。

### V21i（2026-12-22）：run 012623（V21h 首跑）分析：verify 假失败 + blocked 阈值过高

- 该场景帧率波动大（DLAA 45Hz ↔ 39Hz，GPU busy 16 ~ 28ms）：
  - 3 次请求（3.6s 内）：`4→5 up(slip) gpu90=29.4/33.3 Ftail=34 out=113` → `5→4 down out=121.5` →
    **`4→5 undo` 时 out=120.0**（明显不是真缺帧）→ 之后 k=5 持续 1925 批（≈80s）无降档；
  - 根因 1：verify 缺帧预算只累加**正** slip（`verifyMiss += max(0,slip)`），批边界 ±1 采样噪声
    被单向累成“缺帧” → out=120 也被判失败 → undo + blocked=4；
  - 根因 2：unblock_gain 15% 太大——blocked 时 Ftail=34，解锁需 F≥39.1；后段场景 busy 21~28ms
    （F_est 29~39）**始终差一点**，所以回到低负载也一直 k5。
- 修正（V21i）：
  1) verify 缺帧预算改为**带符号净和**（`verifyMiss_ += in.slipVblanks`，与稳态 slip 窗口口径一致）→ 消除假失败；
  2) `unblock_gain` 15%→**10%**（平滑后 F 噪声小；允许 45↔39Hz 这种 ~15% 波动解锁）；
  3) 单测 85/0；重建部署 `bin\mgpu_vrr_host.exe`。

### V21j（2026-12-22）：run 013345（V21i）分析：降档已无感；剩余顿挫=升档（欠供+切换 gap）

run `gamepbz_ceil_default_周二022612_013345`（~94s，DLAA）：
- 7 次请求，**0 次 undo**：`4→5 under`、`5→6 slip`、`6→5 down`、`5→4 down`、`4→5 under`、`5→4 down`、`4→5 under`
  → 降档生效（与 RTSS 观察一致）。
- 缺帧归因（共 **44 帧/94s**，此前 run 是 170 帧）：
  - 升档切换窗（4 次 up，150 批≈6.6s）：**28 帧**（~7 帧/次）
  - 升档前 1s（欠供已发生）：6 帧
  - 稳态（4431 批≈135s）：**5 帧**（0.04/s）
  - 降档切换窗（146 批）：5 帧（≈0）
- 一次 4→5 升档逐批时间线：out 稳定 120 → 提前 0.29s 117.6 → 0.14s 113 → **-0.089s 首批缺帧(dR=7,dP=5=丢2)**
  → -0.046s 丢1 → 0.00s 触发(out=106.3) → 切换首拍 +0.096s（k=5, dR=9,dP=5=丢4）→ 之后 k5 稳 119.6。
  ⇒ 每次升档 ≈ **4 帧真实欠供（触发前）+ 4 帧切换 gap**。
- 你的判断成立：**升档时欠供已经发生**（那 4 帧真实欠供无法避免，除非预测/保持更高 k）；但其中
  "检测滞后 0.25s" 和 "切换首拍 4 帧 gap" 是工程可优化的。
- V21j 改动（已部署）：**slip 快速升档** `slipfast` —— 稳态中单批 slip≥2 或连续 2 批 slip>0 立即升档
  （不等 out 跌破 92% 窗口）。按上述时间线可在 -0.089s 就触发，提前 ~0.09s / 少丢 2–3 帧。
- 待查：升档首拍 `dR=9,dP=5` 的 gap 根因（producer tick 33.3→41.7 变长 + WGC 配对/在飞批）。单测 89/0。

### V21k（2026-12-22）：查“升档首拍 gap” → 实为欠供本身；加估算跨档升 k

用 flip 计数器窗口法复核 run 013345 的 4→5 升档（t0=27061234800）：
| 窗口 | 缺帧 | 说明 |
|---|---|---|
| 触发前 0.5s（k4） | 4 | 游戏突然从 ~30fps 掉到 **22~23fps**（in_iv 43~52ms）：4×23=92 不够 → 真实欠供 |
| 切换后 0~0.2s（k5） | 4 | k5×23=115 仍 <120 → 继续欠供 |
| 再后 0.2~0.6s（k5） | 3 | 同上，直到场景回升 |
- 之前从 pacing 每批 `ΔRefresh/ΔPresent` 读到的“首拍 dR=9 dP=5（丢4）”是 **GetFrameStatistics 采样混叠**（Present 返回早于翻转）；
  flip 级 t_present 显示帧间隔连续（6~12ms），**没有单独的“切换 gap”**。
- 结论：升档窗口的缺帧 = 欠供本身（场景瞬降），不是切换造成；能优化的只有**缩短在低 k 的停留时间**：
  1) V21j `slipfast`：首批 slip≥2/连续 2 批 slip>0 立即升档（比 out<92% 早 ~90ms，本例少丢 ~2 帧）；
  2) V21k：升档目标按 out 估算 `nk=ceil(curK*target/out)`（严重欠供直接跨档；例如 out=80@k4 → k6），
     避免 +1 后仍不够、等 verify 16 批继续丢帧；单测 89/0；已部署 `bin\mgpu_vrr_host.exe`。

### V21l（2026-12-22）：菜单（1X/FREEZE）后 k 降不下去的根因与修复

run `gamepbz_ceil_default_周二022612_021613`（172s）：
- 菜单前：高负载段 `5→4 down` 校验失败（游戏掉到 ~20fps，k5×20=100<120 → miss 超预算）→ undo 回 6、
  **blocked=5**（blockedFtail=38.0）；
- 打开/关闭菜单：进入 `state=freeze reason=lifecycle`；**FREEZE 只 ClearSupply，没有清 blocked** → blocked=5 残留；
  且解锁条件 `F_tail ≥ 38×1.10=41.8` 在菜单后场景（gpu90 28~33 → F 30~35）永远达不到；
  5min 冷却也没到 → **k=6 一直保持 100.4s（pacing seg14）**，与体感一致。
- 另：日志里菜单后 `1X/FG on` 反复切换、`under=XamlExplorerHostIslandWindow fg_is_game=0`
  → 游戏窗口短时失焦，UE5 反复关/开 FG（1X 时 selector 按设计 FREEZE 保 k）。
- 修复（V21l）：
  1) 进入 FREEZE 时一并清 `blockedK_/blockedFtail_/blockedAtMs_`（旧场景的降档失败证据已失效）；
  2) `block_retry_ms` 300s→**60s**（平滑后供给可信，60s 重试失败档成本可接受，避免长期卡高 k）；
  3) 单测新增 T27（FREEZE 清 blocked、回游戏后可再降）→ **93 passed / 0 failed**；
  4) 重建部署 `bin\mgpu_vrr_host.exe`。

### V21m（2026-12-22）：实验版：默认关闭 DOWN_BLOCKED + 升档更激进

用户要求：去掉 blocked 机制让降档及时；升档更激进；真机观察抖动。
- 默认参数调整（`k_ceiling.h`）：
  - `down_block = false`：降档校验失败 → undo 回旧 k，但**不设 blocked**；条件满足即可立即再试
    （env `MGPU_K_CEIL_DOWN_BLOCK=1` 可恢复旧封锁行为）；
  - `slip_fast_trigger = 1`：单批 `slip≥1` 即触发 `slipfast` 升档（原来 ≥2 或连续 2 批）；
  - `under_frac 8%→5%`（out<110.2 即欠供）；`up_trigger_batches 4→2`（连续 2 批）；
  - `settle_batches 8→4`、`dwell_down_ms 1200→600`（降档更及时）。
- 单测：新增 T28（no-block 失败后可立即重试）；T8 显式用旧 under_frac=0.08 保留语义；
  mkcfg 设 `down_block=true, slip_fast_trigger=2` 让旧测试保持原语义 → **96 passed / 0 failed**。
- 已部署 `bin\mgpu_vrr_host.exe`。风险：无 blocked 时若供给估计偏高会反复出现“降档失败→撤销→再降”的抖动；
  升档激进也可能在 slip 噪声下频繁升档——本轮真机重点观察这两类抖动。

### V21n（2026-12-22）：V21m（激进版）真机数据：噪声乒乓 + eps_down 过严 → 修正

run `gamepbz_ceil_default_周二022612_023050`：**108 次请求 / ~2min**，几乎全是 `5→6 slipfast` 与 `6→5 down` 乒乓；
且低负载时也降不到 k4。根因：
1. **slipfast 误触发**：真机逐批 `ΔRefresh−k` 噪声分布（6685 批）：0:5821、**+1:394(5.9%)**、−1:307、+2:33…
   `slip_fast_trigger=1` 让 5.9% 的 +1 噪声直接升档（事件里 out=121.6 也触发）→ 5↔6 乒乓；
2. **eps_down=8% 挡住 k4**：DLAA 低负载 F_tail≈31 → `4×31=124 < 116×1.08=125.3` → 5→4 永远不满足；
3. 用户口径：升降都要激进，接受“1s 瞬时顿挫换高原始帧低 k”。
- 修正（V21n）：
  1. `eps_down` 8%→**3%**（降档允许到 3% 余量；失败由 verify 撤销兜底）；
  2. `slipfast` 加噪声门：还需 `outFpsShort<99%·target` 或 `starved` 或单批 `slip≥3`（不再被 ±1 噪声触发）；
  3. **去掉 blocked，改为失败退避**：no-block 模式下失败记 `retryK/retryFtail/retryAt`，
     退避 `15s→30s→60s…`（上限 300s），**F_tail 提升 ≥5% 或 FREEZE/layout 立即清零**；
     `MGPU_K_CEIL_DOWN_BLOCK=1` 仍可恢复旧阻塞模式；
  4. 保持激进：`under_frac 5%`、`up_trigger_batches 2`、`settle 4`、`dwell 600ms`；
  5. 单测 96/0（T28 用退避重试；T26 slip=3 触发）；重建部署 `bin\mgpu_vrr_host.exe`。

### V21o（2026-12-22）：三个真机问题（抢前台 / 掉帧归因 / 白屏 10s）

1. **游戏独立运行被抢前台**：本仓只有 `focus_pbz.ps1`（run_pbz_ceiling/longrun/dump 里 start 的 powershell，每 0.5s
   `SetForegroundWindow(PBZ)`）会在无 consumer 时也持续抢前台——脚本被手工杀 wrapper 后仍存活到 `-Total` 结束
   （最长 1800s）。fakerFG/probe/host 本身无 SetForegroundWindow。修：`focus_pbz.ps1` 在启动 5s 后若
   `mgpu_vrr_host` 不在运行则自行退出（consumer 退出后最多 5s 停止），已同步部署。
2. **掉帧归因（run 024447，V21n，~9min）**：76 次请求（down transition 38 / up transition 28 / undo 10）；
   - 28 次 up：**每次前置 0.3s 已有 1~4 帧缺失**，切换后 0.4s 再丢 1~5 帧；稳态 0.18 帧/s；
   - up 事件 `gpu90` 28~34ms 偏低、重负载/降档段 30~36ms 偏高 → 与用户 RTSS 观察一致：
     **掉帧=游戏 CPU/引擎侧瞬降（GPU 占用反而降）→ 欠供已发生→slipfast/under 升 k**；GPU 占用升高是重负载
     场景（k 在较低档、out 仍 120，无掉帧）。10 次 undo（降档试探失败）也贡献一部分缺帧。
3. **白屏近 10s**：日志 `prewarm done after 9.04s (reason=max), 306 batches, exec_n=15` —— masked prewarm
   的稳态判据（6 样本 max−min ≤15%·p50）在 DLAA exec 30~50ms 波动下永不满足 → 总是跑满 `PREWARM_MS=9000`。
   修：`run_pbz_ceiling.bat` 默认 `MGPU_K_CEIL_PREWARM_MS=0`（不预热、尽快出首帧）；若手动开启，稳态带宽
   15%→30% 可提前结束。已重建部署 `bin\mgpu_vrr_host.exe` + 脚本同步。

### V22（2026-12-22）：稳定上线 —— 默认开启 + ini 配置（替代 env）

- **默认开启**：`host_pacing_win.cpp / host_present_win.cpp / host_init_win.cpp` 的 `MGPU_K_CEILING` 判断改为
  `默认 ON`（仅 `MGPU_K_CEILING=0` 时回退旧 KSelector/planner）。当前参数即最终口径：
  区间控制（用户确认接受其波动幅度）：`eps_down=3%`, `under_frac=5%`, `up_trigger_batches=2`, `settle=4`,
  `dwell=600ms`, `verify_miss=1.5%`, `slipfast(trigger=2 + outShort<99% 或 starved 或 slip≥3)`,
  no-block 失败退避 `15s→30s→…(max300s)`、F_tail+5% 或 FREEZE/layout 立即清零，
  GPU busy 供给 = 8×1Hz `busy_p50` 中位 ×1.25（`busy≥0.5·wall` 才用），`gamma_cons=3%`。
- **ini 优先于默认、env 优先于 ini**：
  - `mgpu_vrr_host`（consumer）启动时调用 `shimini::buffer()`，读取 **exe 同目录 `mgpu_shim.ini`**
    （`bin\mgpu_shim.ini`）→ 写入进程 env（早于任何静态 getenv）→ 现有 env 逻辑生效；
    已创建 `bin\mgpu_shim.ini`（`MGPU_K_CEILING=1` + 可选项注释）。
  - 游戏进程（fakerFG/producer）已支持游戏目录 `mgpu_shim.ini`（PBZ 已有；2077 新建）：
    2077 `bin\x64\mgpu_shim.ini` = prod_2077.bat 的 transport 配置 + `MGPU_GPU_PROBE=1` +
    `MGPU_GPU_PROBE_CSV=E:\mgpu_trackb_test\logs\gpu_busy_2077.csv`。
- **2077 部署**：最新 `fakerFG.dll`（dxgi/nvngx_dlssg/fakerFG 三份）与 `xess_mfg_producer.dll` 已覆盖到
  `Cyberpunk 2077\bin\x64`（旧文件备份 `.mgpu_bak_v22`）；`bin\mgpu_vrr_host.exe`（03:24 构建）。
- 2077 回归：`prod_2077.bat`（或 Steam 直接启动，ini 会带全部 MGPU_*）→ 载入重场景 DLSS FG ON → `cons_2077.bat`；
  观测 `logs\game2077\events_consumer.csv`（k_ceil_request/state）与 `logs\gpu_busy_2077.csv`；
  回退：`MGPU_K_CEILING=0`（env 或 bin\mgpu_shim.ini）。

### V22b（2026-12-22）：2077 首轮回归：降 k 滞后 → GPU busy 平滑加“下降快速跟随”

2077 run（`logs/game2077`，~400s，4K DLAA，DLSS FG ON；本轮 trace 未开，仅 perf_consumer + gpu_busy_2077）：
- `gpu_busy_2077.csv` 段：重场景 busy50≈41.8ms/wall≈41（F_est≈19→k 升到 6）；常规 4K DLAA busy≈22~24ms/wall≈33
  （F_est≈34~36 → k*=4，k3 需 F≥39.8 不可行）；加载/菜单 busy 1~5ms。
- `perf_consumer.csv`（最后一段）：k4 → heavy 段 k6(t≈50s) → k5(t≈60) → k4(t≈70)，之后 k4↔k5 偶尔来回。
- **降 k 慢的原因**：(1) GPU busy 供给取 8×1Hz 中位 → 重场景变轻后 F_tail 抬头要 ~8s；(2) 逐档下降每档
  dwell 0.6s + skip6 + verify16（k5 约 1.5s/档）→ 6→5→4 串行 ~3s+；(3) 常驻 k4↔k5 边界滞留。
- 修复（V22b，已部署 `bin\mgpu_vrr_host.exe`）：GPU busy 平滑加**下降方向快速跟随**——
  最新 1Hz 样本 < 0.75×8 样本中位时改用最近 2 样本均值（重→轻 ~1–2s 反映，重方向仍抑制尖峰）。
- 另：`bin\mgpu_shim.ini` 加 `MGPU_EVENT_TRACE=1`（下次 2077 回归自动写 events_consumer.csv，便于精确分析换档/缺帧）。
