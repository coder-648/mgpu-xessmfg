# R16 落地规划：把「能力」改成「可达速率」

> 一句话：R15 修好了画质 L2；R16 修的是**同一个根因的另一半**——`f_cap` 是「能力上界」，
> 而决策需要的是 `f_avail = min(能力, 限帧)`。由此产生的 2↔3 反复换档有确定的构造法，
> 也有确定的三处小改。

## 0. 为什么要做（证据链）

| 观察 | 依据 |
|---|---|
| 余量很大却仍换档 | k 的稳定带很宽（k=3: f∈[38.8,58.8)），落在带中间时 0 换档（`df_36` 实测 0/99.0%/0.56/37 ms） |
| 换档只可能来自「估计跑出带外」 | 死区 `0.97R/k` / `0.98R/(k−1)`；其余约束（画质 L1/L2、1x、beat、GPU 闸门、A11、裁决）各有日志 |
| 估计确实会跑出带外 | 探针量化 **2.86 Hz**，而 2↔3 的边界带只有 **0.6 Hz**；`Δpub−wait` 上偏 **1.9×**（`wait` 占帧周期 56%） |
| 外部限帧不可见 | `I_intent_hz` 在 CP2077 恒 0；S3 的实测值是 `K_intent_est_hz`，**但决策没消费它** |

三处具体缺口（都在 `modules/160_main.inc`）：

1. **`f_cap` 没有「限帧」项**（f_cap 选择块）：只对 `gpu_p95` 取 min，外部限帧只能通过
   `median` 间接进入。
2. **probe 新鲜即「纯函数」**（决策前注释原文：*while a probe is fresh k is a pure function of it*）：
   S3 已经测到 50，一个新鲜的 60 仍然赢。
3. **A5 失败闸门方向错**：它判「当前输出是否**没**变好」，而这里的失败是
   **欠供**（输出偏低）；回到 k=3 后输出更好 → 闸门放行 → 3 s 后又试 k=2。

## 0.5 落地状态（0.1.19，2026-11-29）

**已实现 P0–P4**（consumer 0.1.18 → **0.1.19**）：

| 层 | 落点 | 内容 |
|---|---|---|
| 纯函数 | `040_cadence.inc`（`struct DfCapPick` 之后） | `df_pick_f_cap()` / `df_band_pick()` / `df_band_apply()` / `df_cap_src_name()` —— 不引用全局，可离线编译 |
| 状态 | `040_cadence.inc`（`g_df_f_cap_src` 之后） | `g_df_cap_hold`、`g_df_epoch`、`g_df_capped_ticks`、`g_df_f_avail_hz/_ms`、`g_df_trial_result`、`g_df_f_lo/_hi`、`g_df_band_would`、`g_df_cap_band` |
| 决策 | `160_main.inc` | f_cap 选择改调纯函数；可达证据 3 拍 + 粘性 `f_avail`；区间死区（off/shadow/on）；epoch 检测与状态清零（含 L2） |
| 裁决 | `160_main.inc` `df_judge_tick` | 失败分 `overshoot` / `underfill`；欠供时 `f_avail = out/to_k`、写入 `K_f_avail_hz`，并按"证据变化"封档（只信比封档更新的探针） |
| 归因 | `160_main.inc` 换档处 | `dm_event_k_switch()`：`f_cap/src/state/f_est/wait/bound_by`；`kind=trial`、`kind=cap_band`、`kind=epoch` |
| 指标 | `012_metrics.inc` | `K_f_avail_hz`、`K_trial_result`、`K_capped`、`K_f_lo_hz`、`K_f_hi_hz`、`K_band_would`、`K_epoch` |
| 开关 | `160_main.inc` 参数解析 | `--df-cap-hold=0`（默认开）、`--df-cap-band=shadow|on`（默认 off）；启动日志打印两者 |

**与规划的四处偏差（落地时发现必须改）**

1. **P0 不用 `state==3`**：状态机的 S3 定义要求 `!have_probe`，而"新鲜 probe + 外部限帧"
   恰好会被判成 S1 —— 正是要修的场景。改为**独立的可达证据**：
   `wait_share < 0.15 && f_est < 0.95 × (R/cur)`，连续 3 拍。
2. **`f_avail` 必须"粘性"**：钳制生效后 k 会变、游戏重新开始等我们，当拍条件立刻消失
   （否则 3 s 一次把 k 推回去）。所以钳制成立时把实测率记入 `g_df_f_avail_hz`（120 s），
   决策链后续都用它；且**只有比它更新的探针**（`probe_free_ms > f_avail_ms`）才能推翻它
   —— 否则"限帧前测的 60"会把刚记下的 50 立刻抹掉。
3. **P3 不做"抬目标看平台"**：`--df-kernel-depth 2` 会在 100 ms 内截断平台。改为从
   **失败的升档试验**取 `f_avail = out_after / to_k`（深度门之内仍然成立）。
4. **纯函数放在 040**：`160_main.inc` 整体被 `#include` 进 `main()`，在函数体内定义函数
   是非法 C++（局部函数）。040 在 namespace 作用域，且先于 160 被包含。

**离线已验**：`tests/df_cap` 156 项全绿（T0 结构 17 + T1 真代码编译 46 + T2 时间轴 27
+ T2b 波形/量化/污染 28 + T2c 物理闭环 12 + T2d 压力 5 + T2e 跨模型/随机 3
+ T2f P0–P3 9 + T3 契约 9）。T1 把 040 的纯函数原文抽出来编译，并把 12 + 8 个
用例与 `sim.py` 逐例对照；T2 覆盖 stale probe、粘性 `f_avail`、欠供封档、epoch、
影子/启用区间与换档率；**T2b 直接复用 `tests/df_sandbox/sim.py` 的 `SCENARIOS`**
（`wave_slow` / `wave_edge` / `step_up`），验证真实波动下失败不积累、重试有界。
详见 [`TEST_PLAN_R16_2026-11-29.md`](TEST_PLAN_R16_2026-11-29.md)。

**R17（0.1.20）：真实波形矩阵找出的第二个缺陷 —— 稳态欠供**

- **症状**（`tests/df_sandbox` 的波形矩阵，探针 30 s）：能力从 62 掉到 58 之后，
  `k=2` 停在 `out≈116`（约 4 fps 重复帧）长达整场——**25% 的时间**。原因是裁决只在
  换档后 1.5 s 看一次输出，之后没有任何机制重新检查。
- **修法**：`160` 里每拍检查 `out_hz_now < 0.98R` 连续 **2 拍**、且 `waitShare<0.15`、
  非 beat/1x、**消费卡忙时 <95% 且单帧成本 <1 vblank**（否则输出掉是我们自己的问题）
  → 把实测输入率记成 `f_avail`（P0 的钳制接管，k→k+1）。
  矩阵：`base62@30 s` 欠供 25%→3.3%、`base60@30 s` 20%→1.0%；代价是边界波
  （`wave_edge@8 s`）换档 6.4→9.2 次/分钟（每次 0.5 s 节拍代价）。
  3 拍确认被否掉：它刚好错过 2.95 s 的波谷（`base60@30 s` 的 20% 降不下来）。
- **开关/指标**：`--df-underfill-guard=0` 关闭；`K_underfill`；epoch 清零。
- **反例（不采用）**：证据驻留（同一 `f_cap` 连续 3 拍才换档）把 2 s 探针的
  12 次/分钟压到 0，但把纠正性换档也挡住了：`base52 amp8 @8 s` 欠供 2%→**34%**
  （最长 16 s）。结论：**监测输出**比**给证据加时间滞回**更安全。

**R18（0.1.21）：把模型推到更真实 —— 量化 / 污染 / 复合波形 / 限帧变化**

用 `df_sandbox` 的波形 + 350 ms 探针量化（2.86 Hz 步长）+ 偶发污染（每 3 次 +20%）
+ 复合场景（波形 + 台阶）+ 游戏中改限帧，重扫了一遍：

- **量化不制造 churn**：`60±2 @8 s` 从 9.2 降到 **3.2** 次/分钟——量化把波形压到
  60 / 57.14 两档，而 57.14 落在死区外侧，反而更稳。所以不为此改规则。
- **单次污染探针能解除欠供封档**（S20：7 次尝试/180 s，每次 1.5 s 的 100 fps）。
  修法：解除封档与推翻 `f_avail` 都要求**连续两次**探针高于阈值
  （`probe_prev_free`）。S20 → **2 次**；代价是 S6（限帧解除）多等 8 s。
- **探针取最近 3 次中位数**：换档更少、欠供略降，但升档要多等 1–2 个探针周期
  （8 s 探针 = 16 s；30 s 探针 = 60 s）。不设为默认，只在模型里留 `probe_avg`
  旋钮，等真机数据决定。
- **用户在游戏中改限帧**（S19）与**波形 + 台阶的复合场景**（S18）由稳态欠供监测
  接住：8 s 内回 k=3、4 次换档收敛。

**R19（测试基础设施）：两套模型合并（P0）+ 物理场景（P1–P3）**

`tests/df_cap/physical.py` 把 R16–R18 的 `Controller` 放进 `df_sandbox.Sim` 的物理闭环：
产帧 / 深度门 / token bucket / 固定 tick / vblank / 350 ms 探针窗口（accept ±15%、
endpoint）。每拍把**实测**的 `f_est / waitShare / out_hz` 交给控制器，裁决用窗口内的
`out_hz`（没有数据时延长一次、4 s 后中止，与 C++ 同）。

- **合并立刻抓到一个桥接 bug**：桥只传最新一个探针 → "连续两次"永远不成立 →
  `f_avail` 被 30 永久钳住，`step_up` 回不到 k=2。补上探针历史后，`step_up` 4 次换档
  收敛到 k=2（2→3→4→3→2）。
- **物理结论与理想模型有差异**：`wave_edge@8s` 物理上 1.5 次/分钟（理想 9.2）、
  `wave_slow` 1 次换档 / 2.5% 欠供 / 18 gaps。理想模型高估了 churn、看不到探针 gap。
  这验证了"合并"的必要性，也说明之前的换档率判据应从物理模型取数。
- **切档代价有单位**（0.5 s/次，S23）；迟到决策（S24）、无输出数据（S25）、
  kmax 天花板（S22）、随机游走/热漂移/多压力（S26–S28）都有行为测试。
- 顺带补上的 C++ 修正：欠供归因排除**探针窗口及之后 1 s**（`probe_disturbed`），
  因为那段输出是我们故意释放 backpressure 扰动出来的。

**R20（0.1.22）：模拟环境的 P0–P3 + 一个真 bug**

- **P0 切档代价进物理层**：切档后 500 ms 的批次被打散（hold = k±1）。
  `wave_slow`：`first_clean=501 ms`、20 批、slip 0.51→0.66 /s；换档率与节拍损失终于同尺度。
- **P1 消费卡成本进物理层**：每批 k 张花 `a + b·k` ms，超过 `k·V` 就拉长 tick（输出自然掉）；
  控制器补齐 **A18b / A11** 的同构（用实测 `own_cost_ms` / `consumer_busy`）。
- **P2 探针追赶突发**：物理层自然出现 66.1（62 的 +6.6%），accept ±15% 收住；最终仍 k=3。
- **P3 真机回放**：新增 `tests/df_cap/replay.py`（反事实：把记录的 `f_cap` 当证据喂给新控制器），
  S34 用合成 `windows.jsonl` 验证；真实数据：`python3 tests/df_cap/replay.py <collect_dir>`。
- **S31 抓到一个真 bug**：消费卡跟不上时，**capped 证据**会把"消费者瓶颈"记成"游戏能力不足"
  （`f_avail` 被写成 55.6，进而把 k 往错误方向推）。C++ 的 `capped_now` 已加
  `capped_attr_ok`（消费卡 <95% 且单帧成本 <1 vblank），模型同构。
- **已知限制**：若当前 k 本身就撑不住（固定成本 > tick），A11 只"阻止变化"，没有"升 k 减负"
  的纠正路径；A18b 的线性缩放（`busy·k_new/kb`）在固定成本主导时会挡住修复。留作 R21 候选。

**R21（0.1.23）：T4 第一轮抓到的两个真 bug**

`collect_20261130_011521`（0.1.22）：69 改限帧后 0 换档、70 三组 0 换档、36/44 正常；
71-off（旧路径）4 次、71-on 0 次（但 B 组限帧从第一拍就是 50，A/B 不可比）；72 场景
没到 60，无效。**两个真 bug**：

1. **L2 在 `f_cap << R` 时仍然关 FG**（df_45：`f_cap=54.4`、1x、`M5_hold1=40/窗`
   ≈55% 重复帧）。固定刷新面板上 1x 并不等于 `C=f_cap`。修法：L2 进入要求
   `f_cap >= 0.98R`，否则打 `df ladder: L2 blocked` 并留在 k（L1）。
2. **k=1 时探针被禁用**（`probe_allowed = cur >= 2`）→ 进了 1x 就再也测不到速率
   （45 全程只有 2 条 probe，都在 4 s）。修法：`cur >= 1`，且 1x 下 probe_gate 放行。

离线回归：`df_ladder` 增加 `f_cap=54 → 不进 L2`，`df_cap` 增加两条源码断言；
`df_ladder 41`、`df_cap 159`、`df_scripts 1010` 全绿。已构建并部署 0.1.23。

**R22（0.1.24）：60 fps 限帧下 k=2 钉不住（探针噪声跨门槛）**

T4 第二次 `df_71_off`（0.1.23，限帧 60）：probe 在 **57.3–59.3** 之间抖，而 k=2 的门槛是
`0.98R/2 = 58.8` —— **门槛正好落在测量均值上**，`df state` 里 `59.02→k=2`、`58.77→k=3`、
`58.94→k=2`…… 用户看到的就是"60×2 一直稳不下来"。

根因：350 ms 探针的噪声约 **±1 Hz（1.7%）**，而 0.97/0.98 的迟滞带只有 **1.2 Hz**。

修法（0.1.24）：

1. **决策值 = min(最新探针, 最近 3 次被接受探针的中位数)**。升档保守（不被单次高值带走），
   降档快（最新值低时立刻生效）；单次污染也被抑制（S20 从"1 次尝试"变为 0）。
2. **离开 k−1 的门槛 0.97 → 0.96**（迟滞带 2.4 Hz）。进入仍然是 0.98（≤2% 欠供）。
   代价：k=2 可以停到 57.6（4% 欠供）；更低的真实能力由稳态欠供监测拉回
   （S15 改成 55：2→3 在 1 s 内）。

离线回归：新增 S35（59±1 → k=2、≤2 次换档；55±1 → k=3）；`df_band` 的 C 组
`f=58` 期望改为 k=2，D 组把 58 从"起点无关"里移出（它现在在迟滞带内）。
`df_cap 162`、`df_band 35` 全绿。已构建/部署 0.1.24。

**R24（0.1.26）：门槛带正好卡在实测均值上**

T4 第三次 `df_71_off`（0.1.25，限帧 60）的完整轨迹：

```
4.4s  probe 59.00 -> k=2
6.4s  judge: k=3->2 earned (out 117.5)
9.7s  probe 57.32 -> solve 2->3     (离开门槛 0.96*120/2 = 57.6，只差 0.28)
之后  probe 58.69 / 58.61 / 59.01 / 58.47 ...  (进入门槛 0.98*120/2 = 58.8，永远差 0.1-0.3)
```

实测均值 **58.6–58.9**，而迟滞带是 **[57.6, 58.8]** —— 带的右边界正好压在均值上：
一次 57.3 把 k=2 踢出去，58.6 又进不来。

修法（0.1.26）：整条带下移为 **0.95/0.97（k=2 的带 = [57.0, 58.2]）**。
57.3 不再踢出（>57.0），58.6 进得来（>58.2）；真 55 仍然 <57 → k=3。
代价：k=2 最低可到 57.0（114，5% 欠供），由稳态欠供监测兜底。

另外：69/71 的探针周期 5 s → **8 s**（"40×3 突然跳到 45"就是 350 ms 探针窗口，
减半频率）；0.1.25 的自适应退避在探测值稳定时会把周期继续拉到 30 s。

**未验**：Windows/MSVC 构建（本机只有 Linux）；真机行为（T4）。

## 1. 目标 / 非目标

**目标**

1. `f_cap` 永不低于「实测可达速率」（S3 钳制）。
2. 每次换档可归因（事件里带 `f_cap/src/state/f_est/waitShare`）。
3. producer 重启 / 重连后，决策状态零残留（epoch 消费）。
4. 升档前有「跟不跟」的实测（短时抬高目标看平台）。
5. 边界决策用**区间**而不是点估计（先影子，再启用）。

**非目标**：pframe 复活；PDH 当真值；hook 游戏 CVar/限帧函数；本轮做 VRR。

## 2. 改动清单（按依赖排序）

### P0 — 可达速率钳制 + 状态分叉（0.5 天，最优先）

**改什么**

```cpp
// (1) 选择链里给 probe 加状态前提：S3 = 别人在限，能力值不可用
} else if (probe_fresh && probe_f_free > 1.0 && g_df_state != 3) {
    f_cap = probe_f_free;
    f_src = "probe";
}

// (2) 选择链之后、gpu_p95 之前：S3 连续 3 拍 -> 实测值就是可达上界
static uint32_t s_capped_ticks = 0;
if (g_df_state == 3 && wait_share >= 0.0 && wait_share < 0.10 &&
    f_est > 1.0) { ++s_capped_ticks; }
else { s_capped_ticks = 0; }
if (s_capped_ticks >= 3 && f_cap > f_est * 1.02) {   // 2% 余量，避免追噪声
    f_cap = f_est;
    f_src = "capped";          // g_df_f_cap_src 增 5 = capped
}
```

**为什么 3 拍**：状态机已有 0.15/0.10 的非对称滞回，但 `f_cap` 一旦被拉低会影响 k，
必须比状态机更稳；3 拍 = 3 s，与 dwell 同量级。

**验收**：构造「先不限帧 10 s（probing 读到 ~60）→ 限帧 50 → 继续 120 s」，
期望 `f_cap=50 (capped)`、**0 换档**、`F_xn=3.00`。

### P1 — 归因 + 失败记忆方向（0.5 天）

**改什么**

1. `dm_event("k_switch", ...)` 追加字段：`f_cap`、`f_cap_src`、`state`、`f_est`、
   `waitShare`、`bound_by`（`capability|quality|beat|gpu_busy|a11|judge_revert|kcycle`）。
2. `DfStep` 增加 `reason`：`overshoot`（输出崩）/ `underfill`（输出没到目标）。
   欠供型失败 → 在 **`f_cap` 或 `f_cap_src` 变化前**不再尝试该档（现在只看时间）。
3. `df state` 行补 `f_cap_src` 的中文/短名（`capped`）与 `band=[lo,hi]`（P4 影子先给空）。

**验收**：任意一次换档，单看 `events.jsonl` 就能回答「谁让它变的」；
`df_69` 的日志里 `capped` 只出现一次（状态稳定后不重复打）。

### P2 — epoch / prepare（1 天）

**现状**：`DfSync.generation`、`producer_start_qpc`、`producer_pid` 已有；
`SharedControl.consumer_session` 握手 + producer 侧 `reset_consumer_session()` 已有。
**缺口**：消费端控制器**不看** `generation`，重连后 `dwell / probe TTL / trial 记忆 / last_k` 残留。

**改什么**

```cpp
// df_control_tick 顶部（statics 声明之后）
static uint32_t s_seen_gen = 0;
static uint64_t s_seen_pstart = 0;
if (df_sync_ok()) {
    const uint32_t gen = g_df_sync->generation;
    const uint64_t ps  = g_df_sync->producer_start_qpc;
    if (s_seen_gen != gen || s_seen_pstart != ps) {
        s_seen_gen = gen; s_seen_pstart = ps;
        probe_until = probe_last = probe_free_ms = 0; probe_f_free = 0.0;
        dwell_until = 0; last_k = 0; warm_ticks = 0; pinned = 0;
        s_pending.active = false;
        for (int i = 0; i < 8; ++i) { s_steps[i] = DfStep{0.0, 0, 3000, 0}; }
        // L2 状态（R15）同样清零：s_l2_active / s_l2_lock_until / s_l2_*_since
        logf_("[lock] df epoch: producer pid=%u gen=%u restart - decision state reset\n", ...);
    }
}
```

另外把 `pub_ring` 的读游标（trace/012 侧）在同一事件上重置，避免把上一会话的
ring 条目当成新样本。

**为什么它值**：这不只是「干净起点」，它把三类历史 bug 一次性堵住——旧槽 seq、
旧 dwell/probe TTL、旧失败记忆。**"检测限帧"不依赖它**（限帧会中途变化），
它保证的是「检测的基线是对的」。

### P3 — 失败的升档试验就是一次能力测量（0.5 天，与 P1 合并）

**先否掉一个方案**：曾考虑「k 不变、把 credit 目标抬 2% / 抬到候选值 400 ms，看平台」。
在交付基线 `--df-kernel-depth 2` 下不成立——目标一抬高，未 present 的发布立刻撞深度门
（2 帧 / 20 fps = 100 ms），测到的是深度门的平台，不是限帧的平台。除非同时抬 depth，
但那又改变了被测对象。

**正确做法**：试验沿用现有裁决（应用 `k-1`，1.5 s），失败时**输出本身就是答案**：

```text
若 to_k = k-1 试验失败（underfill：out_after 明显低于 R）
    f_avail = out_after / to_k          // 因为 out = k·f
    例：试验 k=2，out=100 fps -> f_avail = 50 fps（正是限帧值）
    写入 K_f_avail_hz / P4 的 f_lo；封该档直到证据变化（P1）
若成功（out_after ≈ R）
    不产生上限；清掉该档的 f_avail 记忆，正常兑现
```

为什么这条最划算：**不需要新探针、不额外扰动**（这次试验本来就要做），
而且测的是「在候选 k 下真实达到的输入率」，比任何自由速率估计都更贴近决策需要。
它同时解释了为什么 R14 的 `df_38` 会在 19–21 s 后自己停下：裁决失败 → 回滚，
只是当时没有把这个数字留下来。

日志：`df trial: k 3 -> 2 failed, out=100.0 -> f_avail=50.0 (limiter), sealed until evidence changes`
事件：`kind=trial`；指标 `K_f_avail_hz`、`K_trial_result`（0 失败 / 1 兑现 / 2 中止）。

### P4 — 能力区间 + 鲁棒带（影子 1 天，启用 0.5 天）

```text
f_lo = max(S3 实测, 失败试验的 f_avail(=out/to_k), 最近一次"w>0 且 published=target"的 target)
f_hi = max(probe, f_lo)
换档（"升"=k-1）只有当 f_lo ≥ 边界；换档（"降"=k+1）只有当 f_hi < 边界
区间跨边界 -> 保持，事件写 bound_by=uncertain
```

第一轮只**记录**（`--df-cap-band=shadow`）：事件里写 `would=up|down|hold`、
`band=[f_lo,f_hi]`，不改变 k。用一轮真机数据核对「would」与「实际该不该换」，
再切 `on`。

## 3. 协议 / 数据结构 / 指标 / 开关

| 项 | 变更 | 兼容性 |
|---|---|---|
| `DfSync` | **不加字段、不加 caps**（`generation` / `producer_start_qpc` 已有；trial 完全在消费端） | 无需升协议/版本字段 |
| `events.jsonl` | `k_switch` 增 `f_cap/src/state/f_est/wait/bound_by`；新增 `kind=trial`、`kind=cap_band` | 追加字段，离线分析器忽略未知键 |
| `windows.jsonl` | `K_f_avail_hz`、`K_capped`（0/1）、`K_trial_result` | 追加 |
| 命令行 | `--df-cap-hold=0|1`（默认 **1**，P0）、`--df-cap-band=off|shadow|on`（默认 off） | 新 flag，`df_scripts` 会扫源码；P3 不需要新 flag（复用裁决） |
| 版本 | consumer 0.1.18 → **0.1.19**（R16）→ **0.1.20**（R17 稳态欠供） | `df_68` 是 R15 的验收存档，护栏**保持 0.1.18**（在 0.1.19 上跑只会告警，照 `df_67` 先例）；R16 用新的 `df_69/70/71` |

## 4. 测试计划

> **落地后已细化成独立文档**：[`TEST_PLAN_R16_2026-11-29.md`](TEST_PLAN_R16_2026-11-29.md)
> （T0–T4、场景表、通过标准、工时）。本节只保留设计意图。

### 4.1 新套件 `tests/df_cap`（目标 ~66 项）

`f_cap` 选择已抽成纯函数（落在 `040_cadence.inc`，**不是** 160 —— 160 整体被 include
进 `main()`，函数体内不能定义函数），测试直接编译真代码（照 `df_ladder`）：

```cpp
struct DfCapPick { double f; int src; };
static inline DfCapPick df_pick_f_cap(int state, double pframe_f, bool probe_fresh,
                                      double probe_f, bool have_median, bool we_limit,
                                      double f_est, uint32_t capped_ticks, bool cap_hold,
                                      double f_avail, double gpu_cap);
```

| 组 | 场景 | 断言 |
|---|---|---|
| A 源码 | S3 钳制、probe 状态前提、trial 字段、事件字段 | 结构存在（防注释/代码脱节） |
| B 钳制 | probe=60、f_est=50、state=S3×3 拍 | `f=50 (capped)`；k=3 |
| C 分叉 | probe=60、state=S2 | 仍用 probe（我们限流时能力才是输入） |
| D 边界 | f_est=55 / 58.8 / 59 | 55→k=3、59→k=2、58.8 恰好不越过（`0.98R` 口径） |
| E 试验 | k=3→2 试验，输出 100 | `f_avail=50`（=out/to_k）、k 回 3、该档被封 |
| F 试验 | k=3→2 试验，输出 118 | 兑现：清该档记忆、`K_trial_result=1`、不产生上限 |
| G 区间 | [50,56] / [49,61] / [59,62] | hold / hold（跨界） / 允许 k=2 |
| H 纪元 | generation 变化 | 所有状态清零、首帧不算换档 |

### 4.2 既有回归

`df_scripts`、`df_ladder`、`df_sandbox`、`df_switch`、`df_rate`、`df_wave`、
`df_band`、`df_judge`、`df_steps`、`df_solver`、`df_smooth` 全绿；
`df_rate_check.py` 增加一条：`K_capped=1` 时 `f_cap ≤ published×1.02`。

### 4.3 真机（新增三组脚本）

| 脚本 | 场景 | 判据 |
|---|---|---|
| `df_69_stale_probe.bat` | 先不限帧 10 s → 设 50 → 120 s（与 `df_36` 同点位） | 0 换档、`f_cap=50 (capped)`、`hold3 ≥98%` |
| `df_74/75/76_limiter{50,55,59}.bat` | 三个单场景脚本，各 120 s（同一路线） | 50/55 → 0 换档；59 → ≤1 次且必须兑现 |
| `df_79_caphold_off.bat` / `df_80_caphold_on.bat` | 各 180 s，60 → 20 s 改 50（制造 stale probe），legacy 路径 | 无钳制：试验 k=2 失败 → `K_f_avail_hz≈50`、封档、≤2 次；有钳制：0 换档 |

回归：`df_36`（0 / 99.0% / 0.56 / 37 ms）、`df_44`（1 行 skipped）、`df_45`（≤2 次/分钟）、
`df_68`（三组一键）。真机总时长约 10 + 8 + 8 + 10 = 36 min。

## 5. 里程碑

| 里程碑 | 内容 | 工时 | 出口 |
|---|---|---|---|
| **M1** | P0 + P1 + P3 + `tests/df_cap` A–F | 2 天 | 离线全绿；`df_69`/`df_71` 能判定「是否还在切换 + `f_avail` 对不对」 |
| **M2** | P2（epoch）+ H 组测试 | 1 天 | 重启 producer 后 0 误判、无旧槽污染 |
| **M3** | P4 影子跑一轮 → 启用 + G 组 | 1.5 天 | 影子 `would` 与人工判断一致率 ≥95% |

合计约 **4.5 人日 + 2 轮真机（~40 min）**。M1 单独就能解决用户报的「余量大仍换档」。

## 6. 风险与回滚

| 风险 | 缓解 |
|---|---|
| S3 误判把 `f_cap` 拉低 → 一直用低 k（内容率下降但输出仍 120） | 3 拍确认 + 只有 `waitShare<0.10`；`--df-cap-hold=0` 一键关闭；事件可离线核对 |
| 想用自由速率/平台估计能力，但 `kernel_depth` 让平台不可读 | 已放弃该方案（P3）：只用「试验失败时的 `out/to_k`」这个在深度门之内仍然成立的量 |
| 判「可行」但裁决失败 → 反复 | P1 的欠供型封档（证据变化才解锁）+ 10 s 冷却 |
| epoch 重置误触发（producer 每秒 bump generation？） | 只在 `generation` 或 `producer_start_qpc` **变化**时触发；两者都是启动写一次 |
| 区间模式下「永不换档」 | 影子一轮先核对；`--df-cap-band=off` 可退 |

## 7. 验收判据（汇总）

```text
P0  df_69      0 换档 / 180 s、F_xn=3.00、hold3 ≥98%、K_capped=1
P1  任意换档   事件含 bound_by；df_45 的 L2 进出成对且 ≤2 次/分钟
P2  重启 producer 后首秒无 k_switch、无 S0 长驻
P3  df_71      `K_f_avail_hz` = 50±1（限帧 50）；首次失败后 60 s 内无重试；`K_trial_result` 有记录
P4  影子       would 与人工判断一致率 ≥95%，且不产生 k 变化
回归 df_36 / df_44 / df_45 / df_68 全部维持 R15 的水平
```

## 8. 明确不做（本轮）

- 不复活 pframe（`Δpub−wait` 上偏 1.9×，公式没重写前不启用）。
- 不做「k 不变、抬目标看平台」的试验：`--df-kernel-depth 2` 下平台被深度门截断，
  测到的不是游戏能力（P3 改用「失败试验的 out/to_k」，不受深度门影响）。
- 不用 PDH GPU busy 当判据（1.99× 偏差），只做「是否满载」的粗分类。
- 不 hook 游戏 CVar / 限帧函数（不可移植）。
- 不做 VRR 分支（`--vrr` 留在 solver 备查）；本机 VRR 不可用。
- 不做 GPU timestamp（P5，单独立项）；它是唯一真值，但 P0–P4 不依赖它。

## 9. R25（0.1.27）：k=2 = vsync 边界，掉半速后无人回收

**现场**（`71_off_20261130_014413`，0.1.26，限帧 60，探针 8 s）：

```text
 4.4s  probe 58.86 -> k=2（正常，out 119.9）
 9.3s  I_game 19.7 -> 23.2 -> 29.7 -> 33.2 ms  ← 探针窗口（9.4 s 放开 350 ms）
11.3s  之后 I_game 恒 33.2 ms = 严格 2×16.7 -> 30 fps，out 60（= 50% 面板）
46.9s  probe 56.81 掉出离开门槛 -> k=3，out 回到 120
```

两个事实：

1. **`k=2` 的目标 60 fps 就是面板刷新率，也就是游戏自己的 vsync 锁**。任何扰动
   （换档后的排空、探针放开 350 ms）都可能让它错过一个 vblank，而 vsync 半速一旦
   站住就自稳（30 整除 60）。这次是**探针自己把它打进去的**。
2. **掉进 30 fps 后 37 s 无人发现**：`K_underfill` 全程 0。原因是 R17 的欠供门要求
   `wait_share < 0.15`，而半速下游戏每帧都在等 credit（实测 0.66–0.72）→ 被判成
   "我们在限流"，输出只有 50% 却被当成我们的设计。

修法三条（`0.1.27`）：

| 项 | 内容 |
|---|---|
| 欠供门 | 增加 `starving`：`f_est < 0.85 × (R/cur)` 也算欠供 —— 我们请求 60 只拿到 30，无论谁在等谁都不合格 |
| 半速判据 | `cur==2` 且输入 < `0.70 × 目标`（或裁决里 `out < 0.70R`）→ 那就是 vsync 半速**病态**，不是能力：`f_avail = 0.93×60 = 55.8`（速率决策落到 k=3），并**封印 k<=2 180 s** |
| 探针 | `k=2` 不再探针（放开 350 ms 正是把它打进半速的手）；k=2 的"还能不能稳 60"由输出侧监测回答（2 拍、零扰动）。退避容差 1%→3%、上限 30→60 s，压掉 40×3 的 "40→45→40" |

为什么不能把 30 当能力：`ceil(120/30) = 4`，也就是把游戏永久钉在 30 fps 内容 + 4×插帧上；
而它在 k=3（目标 40）下本来能跑 40。

**给用户的结论**：想让 60×2 真正稳（`out = 120`），游戏自己的限帧要**高于** 60
（65–72 或不限），这样我们的 credit 才是唯一的节拍源、游戏有 ~8% 余量；
限帧正好 60 时它和面板 vsync 撞在一起，半速是这条路线的固有风险，控制器现在会
在 2 s 内退回 40×3 并封 3 分钟，不再"60×2 撑 37 s"。


## 10. R26（0.1.28）：探针口径、带宽 8-10%、内容速率

**现场**（`71_off_20261130_015957`，0.1.27，限帧 60，8 s 探针，178 个窗口）：

```text
 4.4s  probe 58.89 -> k=2，judge earned (out 117.5)
 7.3s  I_game 24.4 -> 30.2 -> 33.2 ms，之后 30 fps 持续
        K_underfill 全程 0；window M10: presented 80 / refresh 80 -> out_hz=120
        M5_hold2=40/窗（每个输出占 2 个 vblank）
93s / 120s 又回到 60 fps 一段（场景变轻），k 一直是 2
```

三个发现：

1. **`out_hz_now` 是 presents，不是内容**。k=2 且输入 30 fps 时 presenter 照样每秒
   present 120 张（同一张重复两次），DXGI 的 `PresentCount/SyncRefreshCount` 恒等 ——
   所以 R17 的 `out < 0.98R` 在 k=2 永远不成立。这就是 30x2 能跑 37 s 的原因。
   → 判据换成**内容速率 `k × f_est`**（每秒多少张*不同*画面），阈值 0.90R。
2. **探针系统性低估 1.7%**。`free=58.89 over 374964 us (22 pubs)`：22 个间隔在
   59.9 fps 上应是 367 ms，多出的 8 ms 是"释放 → 首次发布"的空档（正好 1 vblank）。
   端点法把这段摊到整个跨度上 → 58.89；而真实节奏是 `I_game = 16.68 ms`。
   → 用生产者的 per-pub 环形缓冲算**中位间隔**：59.9（S39 复现）。零额外扰动。
3. **±2% 的带宽比测量噪声还窄**。用户实测：任何限帧器都给不出稳定的 60，58.5-59.5
   是常态。→ 带宽 0.95/0.97 → **0.90/0.93**（8-10%），欠供门槛 0.92 → 0.90，
   降档裁决 0.96R → **0.90R**。代价是 k=2 可以停在 ~55（输出 110/120，8% 重复帧）。

**封印联动**：seal 每次再犯翻倍（180 → 360 → 600 s 封顶）；探针 ≥ 1.08×60 = 64.8
时**立刻解封**（用户把限帧抬到 65-72 就属于这种，不该干等 10 分钟）。

离线：`df_cap` 184 项（新增 S39 探针口径、S40 解封、S37 改为 presents 补满口径），
`df_band 35`、`df_steps 16`、`df_ladder 41`、`df_scripts 1010` 全绿。
## 11. R27（0.1.29）：R26 之后的真机数据 —— 大掉档没有被兑现

**现场**（`71_off_20261130_021955`，0.1.28，124 窗，限帧 60）：

```text
 0-21s   k=2，I_game 16.7 ms，content 120      ← 60x2 真的稳住了（探针 median 59.25-60.0）
21.4s   I_game 19.9 -> 28.25 ms（游戏自己变重，35 fps）
22.8s   k=3（und=1、f_avail=52.8）             ← 反应对，但 f_avail 记的是
                                                  "半速" 52.8 而不是实测 35
52-59s  I_game 41.6 ms（24 fps），k=3 -> content 72/120（60%）
        K_underfill=1 连续 7 个窗 —— 监测**在响**，但 k 一动不动
60s     场景恢复 40 fps -> k=3，content 120
```

三个原因：

1. **`--df-cap-hold=0`（本组是 A 组）把 `f_avail` 也一起关掉了**。欠供证据记下来了
   （`K_f_avail_hz=24`），但 `df_pick_f_cap` 的钳制受 `cap_hold` 控制 → `f_cap` 仍是
   过期的探针 60.9 → 死区只想要 k-1。
2. 那个 k-1 又被**半速封印**挡住（封印是对的，但方向用错了：这里需要 k+1=4）。
3. **半速判别太宽**：`f_est < 0.70*target`（<42）把 35 fps 也当成"vsync 半速"，
   于是 22.8 s 记下 `f_avail=52.8`（错的上界）而不是 35。

修法（0.1.29）：

| 项 | 内容 |
|---|---|
| 欠供证据 | **无条件生效**：`underfill_ticks>=2` 且 `f_avail < f_cap*1.02` → `f_cap=f_avail`（`src=underfill`）。`cap-hold` 的语义回到"旧 probe 能不能粘住 k"，不是"无视输出侧事实" |
| 半速判别 | 收紧到 **target/2 ±15%**（k=2 时 25.5-34.5 fps）。35 fps 走普通分支 → `f_avail=35` → k=4 |
| 提示文案 | `hint: cap the game above 60 fps`（以前错印成面板 120） |

24 fps 的天花板：`kmax=4`，30 输入才够 120；24 fps 只能 96/120（80%），这是物理上限，
控制器的责任是**别停在 72**。
## 12. R28（0.1.30）：读到的"24 fps"是我们自己扣出来的 —— 闭环锁

**现场**（`71_off_20261130_021955`，0.1.28）。把 `I_game` 与 `bp_wait` 并排看：

| 时间段 | I_game | bp_wait（我们的等待） | 扣掉之后 |
|---|---|---|---|
| 0–21 s | 16.7 ms | 6.6 ms（40%） | 10.1 ms ≈ 99 fps |
| 21.4 s | 28.25 ms | 21.2 ms（**75%**） | **7.0 ms ≈ 140 fps** |
| 52–59 s | 41.6 ms | 30.1 ms（**72%**） | **11.5 ms ≈ 87 fps** |

也就是说：**GPU 余量一直很足，游戏从来没掉到 35/24 fps** —— 那个数字是
`pub_interval`，里面 72% 是我们自己的 credit/深度门。用户的两条判断（余量充足、
我们的测量被自己的等待污染）都对。

### 锁是怎么闭合的（日志里有完整证据）

```text
52-59 s: cadence: rt=45.0ms input=45.0ms = 5.40 vblanks
         -> interp=2 (avg 3.00x, 66.7 fps out = 1.80 vblank/frame NOT-EXACT)
```

1. `frameRenderTime` 被喂进**被污染的** `game_median_ms()=45 ms`；
2. XeFG 把 3 张输出摊到 45 ms（15 ms/张 = 1.8 vblank）→ 输出只有 66.7 fps；
3. 输出少 → `presented_seq` 走得慢 → **深度门**（kd=2）把生产者扣住 → 发布间隔
   仍然是 45 ms → 回到第 1 步。**自持**，并且稳定在 24 fps / 72 输出。

同理，早期 0.1.27/0.1.28 的"30x2"（I_game 33.2 ms、wait 21.7 ms）也是这个锁，
不是 vsync 半速 —— 扣掉等待是 11.5 ms（87 fps）。所以 0.1.27 的 half-rate 特判
（把 30 折成 52.8、封印 k≤2）建立在一个**错误的观测**上，已删除。

### 修法（0.1.30）

| 项 | 内容 |
|---|---|
| `frameRenderTime` 等待修正 | `rt = median × (1 − waitShare)`（wait>0.30 时生效，最多扣 75%）。45 → 12.6 ms → XeFG 每张 4.2 ms（夹到 1 vblank）→ 输出回到 120 → 门放开 → 输入回到 40。锁断在第 2 步 |
| 欠供归因 | 只看**游戏自己**：`free = f_est/(1−waitShare)`，必须 `free < 0.90×target` 才算"游戏喂不动"。我们扣着它时不动 k |
| `df lock:` 诊断 | `content < 0.9R` 且 `free ≥ 1.2×target` → 打一次事件（`pacer_lock`），明确"不是游戏的错" |
| 删除 half-rate 特判 | 真 30 fps 的游戏就直接 k=4（4×30=120），不再折成 52.8/k=3 |

**验证**：`df_cap` 146 项（S37 真 30 fps → k=4；S43 锁 → 不改 k、只报 `pacer_lock`），
`df_band 35`、`df_steps 16`、`df_ladder 41`、`df_scripts 1010` 全绿；已构建部署 0.1.30。

**下一轮看什么**：出现 `df rt: frameRenderTime 45.0 -> 12.6 ms (wait 72% is ours)` 就说明
锁被在线解开了；`df lock:` 应该只在 1 s 内出现一次；`30x2 / 24x2` 那种平台不应再出现。
## 13. 影子模式验证（AIMD vs 现在的决策）

工具：`tests/df_cap/shadow.py`（只读历史 `windows.jsonl`，不碰 exe）。
每个窗口取与 k 无关的量 `own = 1000/(I_game_ms − bp_wait_ms)`，然后用同一植物模型
比较三种策略（`recorded` / `aimd` / `oracle`）：

- **A 组**：假设 pacer 健康（credit 目标总能达成）→ 回答"k 策略本身好不好"；
- **B 组**：用日志里**真实达成**的输入率 → 回答"如果 pacer 还锁着，k 能做多少补救"。

三份真机数据的 `own`：**p50 = 95–99 fps**（p10 85–89）。也就是说这台机器上游戏自己的
节奏有 60–150% 余量 —— **k 的档位几乎从不是瓶颈**。

### 结果

| 数据 | 组 | recorded | aimd | oracle |
|---|---|---|---|---|
| `021958`（123 窗） | A | 120.0 / 2 次换档 | 120.0 / **1** | 120.0 |
| | B | 111.4 / 19.5% 欠供 | 115.8 / 14.6%（15 次） | 117.3 / 11.4% |
| `015959`（177 窗） | A | 120.0 / 1 | 120.0 / 1 | 120.0 |
| | B | **81.9 / 71.2%** | **118.4 / 6.2%**（7 次） | 120.0 / 0% |
| `014415`（87 窗） | A | 120.0 / 3 | 120.0 / **1** | 120.0 |
| | B | 82.8 / 69% | 135.1→夹 120 / 14.9%（7 次） | 120 / 0% |

（"欠供"= content < 0.90R 的窗口占比。）

### 结论

1. **pacer 健康时（A 组）k 策略几乎无关紧要**：三种策略都 120.0，赢在**换档次数**
   （AIMD 1 次 vs 记录 1–3 次）。这印证了：过去所有的循环都不是"k 选错了"。
2. **pacer 锁住时（B 组）k=4 是正确的急救**：`015959` 从 81.9/71% 抬到 118.4/6.2%。
   但代价是 7 次换档（≈3 分钟），说明它是在**用 k 补偿 pacer 的故障**。
3. **参数扫描**（`--sweep`，三份数据合计）：`low=0.97 / margin=1.03 / confirm=1` 内容最好
   （mean 116.9、欠供 10.6%）；`confirm=2` 换档从 29 降到 21，但欠供升到 15.2%。
   `margin` 在本数据上无影响（`own` 始终远高于目标）。

### 建议

- **AIMD 作为"监督者"上线**（`low=0.97R`、`margin=1.03`、`confirm=1`、3 s dwell、降档
  失败封 60 s），**取代** `f_cap` 四来源估计链；
- 但保留 0.1.30 的 `pacer_lock` 快速路径：`content < 0.9R && own ≥ 1.2×目标` 时先动
  `frameRenderTime`，只有锁持续 >2 s 才让 AIMD 升 k（否则它会把 k 当止痛药）；
- 验收：真机 0.1.30 数据上，A 组的 1 次换档/3 分钟 是目标（现在记录是 1–3 次/2 分钟）。
## 14. R29（0.1.31）：AIMD 监督者上线（替换"能力 → k"的换算）

影子模式（§13）的结论是：`own` 中位数 95–99 fps、面板只要 40–60，**档位几乎从不是瓶颈**；
真正的失效是 pacer 锁。所以把"能力估计 → k"整段换成一个只数两个 EXACT 量的闭环：

```text
content = f_est × cur                每秒多少张**不同**画面（不是 presents）
own     = f_est / (1 − waitShare)    游戏自己的节奏（我们的等待已经扣掉）

每拍（1 s），3 s dwell：
  content < 0.97R          -> k = max(k+1, ceil(R/own))，clamp [2, kmax]
  own >= R/(k-1) × 1.03    -> k − 1（少插帧）
  其余                      -> 不动
降档后 1 s 内 content 仍 < 0.97R -> 封 k−1 60 s（学到"这条边界过不去"）
```

### 与旧路径的关系

| 项 | 旧（legacy） | 新（aimd，默认） |
|---|---|---|
| k 的来源 | `f_cap`（probe/median/pframe/gpu_p95/capped）→ `df_band_pick` 死区 | `df_aimd_pick(content, own)` |
| 换档归因 | `capability` | `bound_by = aimd_up / aimd_down` |
| trial / judge | 登记一次假设、1.5 s 后按输出裁决 | **不登记**（AIMD 自己的"1 s 后看 content"就是反馈） |
| 回滚 | 可用 | `--df-supervisor=legacy` 一键回滚 |

保留：A18b（消费卡忙 >95% 挡升档）、A11（单帧超 vblank）、kmax、1x 迟滞、L2 画质阶梯、
beat-first、ceiling 报告 —— 它们都是**硬约束**，与 k 的来源无关。

### pacer 锁的优先顺序（重要）

`content < 0.9R 且 waitShare > 0.30 且 own ≥ 1.2×目标` → 判为锁：**先不动 k**，
让 140 的 `frameRenderTime × (1 − waitShare)` 修（锁持续 ≥3 拍才允许 AIMD 升 k）。
理由：§13 的 B 组显示，用 k 补锁能让内容从 81.9 回到 118.4，但要 7 次换档；
锁本身一修好，这 7 次换档就是纯噪音。

### 验证

`df_cap` 214 项（新增 8 个 AIMD 用例：C++ 原文编译 + `sim.aimd_pick` 逐例对照；
4 条结构断言：开关/默认值/dwell+封档/锁优先），`df_band 35`、`df_steps 16`、
`df_ladder 41`、`df_scripts 1010` 全绿；已构建部署 **0.1.31**。

### 验收（真机）

- 启动日志出现 `df supervisor: aimd (...)`；
- 换档事件里 `bound_by` 只有 `aimd_up` / `aimd_down`（不再出现 `capability`）；
- `df aimd:` 行给出 content/own/target 的三元组，可离线复核；
- 目标：**换档 ≤1 次 / 3 分钟**，`content ≥ 0.97R` 的时间 ≥ 95%；
- 若怀疑新路径有问题：`--df-supervisor=legacy` 立即回到旧行为（同一份 exe）。
## 15. R31（0.1.32）：df_36 实测 —— rt 修正从未生效，AIMD 用错了信号

**现场**（`36_depth2_20261130_040132`，0.1.31，118 s，限帧 60）：

```text
 4.6s  3->2 (own 122)                          正确
 5-7s  k=2 content 118->112                   目标 60 = 游戏限帧，零余量
 8-12s k=3 content 94->71                     **锁**（pub 41.8ms，72% 是我们的等待，own 85）
13.5s 3->4 content 114->119                   AIMD 用 k 救锁
17-26s k=3 content 118-120                    稳定 10 s
27-34s 4->3->锁 再次
35-92s **k=4 连续 57 s（30 fps 基础）**        k=3 被 "failed" 封了 60 s
93-118s 3->2->锁->3
```

12 次换档 / 118 s，content 最差 61。

### 三个根因

1. **`df rt:` 一次都没出现**（`grep -c` = 0）：0.1.30 的 rt 修正被 `g_fg_rt_producer &&`
   挡住，而 df_36 不传 `--fg-rt-producer` → **锁的解药从未上过场**；`df lock:` 报了 4 次
   （wait 66-72%），每次只是"报告"。
2. **AIMD 用 `content` 决定 k**：k=2 时目标 60 正好等于游戏自己的限帧，零余量 → content
   落到 112-114（95%）→ 判"内容不够" → 升 k，丢掉 60 fps 基础内容（2<->3 churn 的来源）。
3. **锁被误判成"这个 k 不行"**：k=3 遇锁（content 72、own 90）→ 判 failed → 封 60 s →
   被迫在 k=4（30 fps 基础）待 57 s。

### 修法（0.1.32）

| 项 | 内容 |
|---|---|
| rt 修正 | 去掉 `g_fg_rt_producer` 门：**任何来源**的 rt 只要 waitShare > 0.30 就按 `rt*(1-waitShare)` 喂给 XeFG |
| k 的判据 | `df_aimd_pick` 只吃 **own**：`need = ceil(0.97R/own)`；`need>k` 升到 need、`need<k` 降一档、相等不动。content 只用于锁检测 |
| 锁 | 持续 3 拍 → 允许升一档（最后一招），并把**离开的那一档封 60 s**（否则 own 立刻拉回，3 s 一轮；影子模式实测 27 次/107 窗） |

### 影子验证（同一份 df_36 数据）

| 组 | recorded | 新 aimd |
|---|---|---|
| A（pacer 健康） | 120.0 / **12 次**换档 | 120.0 / **1 次** |
| B（用日志真实输入，锁仍在） | 110.2 / 12 次 / 欠供 21.5% | 111.0 / 7 次 / 20.6% |

结论：**换档从 12 次降到 1 次**（A 组），而 B 组说明"用 k 治锁"最多到这一步——真正的
解药是 rt 修正。若 0.1.32 上 `df rt:` 出现且锁消失，B 组会退化到 A 组。
## 16. R32/R33（0.1.33/0.1.34）：断闭环 + 引入外部真值

### R32（0.1.33）：`rt` 不能从测得的间隔里算

0.1.32 的日志（`36_depth2_20261130_041135`）证明：`rt = interval × (1−waitShare)`
本身会**闭环** —— `interval` 被深度门塑形：

```
输入 24/s -> interval 41.7ms -> ws 0.74 -> rt 10.8ms
-> XeFG 想 4 张塞进 10.8ms（夹到 1 vblank/张）-> 批次变慢
-> presented 24/s -> 深度门更久 -> 回到第一步
```

修法：**绝对预算** `rt = k × vblank`（我们正在限流时）。与任何测量无关 → 不可能闭环；
输入真的慢时，多余 vblank 由 repeat 补（设计行为）。

### R33（0.1.34）：渲染卡忙时（外部真值）

同一份日志里 `own` 出现 **24 fps 的输入算出 150 fps 能力**：`own = f/(1−waitShare)`
在"深度门 + 游戏自身节奏"重叠时会**过度扣除**。`own` 只能当下界。

新增外部真值（PDH，`\\GPU Engine(*)\\Utilization Percentage`，实例按 `pid_<游戏>` +
`luid_<渲染卡>` 过滤，取 3D + High Priority 3D 的**和**）：

```
game_gpu_ms   = busy01 × 1000 / 输入帧率      // 每帧真正占卡多少毫秒
gpu_cap_hz    = 1000 / game_gpu_ms           // 卡能撑的上限帧率
AIMD 能力     = min(own, gpu_cap_hz)          // 两个上界里更保守的那个
```

**为什么它是外部真值**：忙时是硬件计数，我们被扣住时 GPU 是**空闲**的——忙时不会跟着
我们的门变化；它也不是从间隔推算的，和 `I_game_ms` 完全独立。

windows.jsonl 新增 `K_game_gpu_pct` / `K_game_gpu_ms` / `K_gpu_cap_hz`；`df aimd:` 日志
变成 `cap=xx (own yy, gpu zz)`，三元组可直接核对。

已知局限：PDH 是 1 Hz，且"忙时"不包含等待（显存/同步）与 CPU 瓶颈；如果游戏被自身
限帧卡住，忙时会**偏低**（GPU 空闲）——这时只有阶跃试验能给出真实余量。
## 17. R34（0.1.35）：外部真值证明"能力不是瓶颈"，预算必须无条件绝对

`36_depth2_20261130_042514`（0.1.34）第一次拿到**外部真值**：

| 字段 | 值 | 含义 |
|---|---|---|
| `K_game_gpu_pct` | **23–32%** | 3D 引擎只为游戏忙 1/4 时间 |
| `K_game_gpu_ms` | 6.8–8.3 ms/帧 | 每帧真正占卡 7 ms 左右 |
| `K_gpu_cap_hz` | **120–160 fps** | 卡能撑 140 fps |

也就是说：**渲染卡从来不是瓶颈**（用户的判断成立）。而 k=2 时 content 只有 60、
`I_game = 33.3 ms`（正好 2×16.7）、cadence 行写着 `interp=1 ... 1.98 vblank/frame`：
**pacer 每张输出占 2 个 vblank** → presented 30 批/s → 深度门（kd=2）把输入扣到 30/s。

### rt 修正为什么没生效

`df rt:` 被 `waitShare > 0.30` 门住。而在该状态里，等待发生在 **XeFG 的 Present 内部**
（我们 publish 之后），`bp_wait` 读不到 → `waitShare` 变小 → 修正不生效 → rt 回到被
测得的 33 ms → 闭环闭合。

### 修法（0.1.35）

```cpp
rt = k * vblank        // 无条件（k>=2、固定刷新、非 --fg-rt 0）
```

不问任何测量 → 结构上不可能闭环。同时修掉一处误导：cadence 行的 `rt=` 以前打印的是
**未修正的原始值**（`fg_render_time_ms()`），现在打印实际喂给 XeFG 的 `g_fg_rt_fed_ms`，
否则日志里永远看不到修正到底生效没有（这次排查就吃了这个亏）。
## 18. R41（0.1.43）：自有呈现时钟（fixed / VRR / idle 门控）

0.1.41 已经把 60x2 跑干净（175 窗里 171 个 k=2、`df aimd:` 只有启动 1 行、
content 118-120、rep=0）。剩下的架构债是：**呈现节拍仍然间接依赖 XeFG**
（我们喂它 `k*vblank`，由它决定怎么铺）。R41 把节拍拿回来：

```cpp
// 040：纯函数，可离线编译验证（tests/df_cap/check_compile.py 6 个用例）
df_pace_period(mode, k, f_in, refresh_ms, vrr_min, vrr_max, idle)
  fixed（默认）：period = k * vblank
  vrr          ：period = 1000/(k * f_in)，夹到 [vrr_min, vrr_max]（面板跟着我们）
  idle         ：上面任一模式再 x2（菜单/加载/存档）
```

presenter 只做两件事：等到 `next = last_present + period`、出一张（没有新帧就 repeat）。

| 开关 | 默认 | 作用 |
|---|---|---|
| `--df-pace=vrr` | fixed | 面板随内容刷新；credit 仍按固定 120 发（下一步改成 vrr_max） |
| `--df-vrr-min=<hz>` | 240 | 面板 VRR 下限（周期下限） |
| `--df-vrr-max=<hz>` | 48 | 面板 VRR 上限（周期上限） |
| idle 门控 | 200 ms | 超过这么久没有新输入 -> 周期 x2 |

指标：`K_pace_mode` / `K_pace_period_ms` / `K_pace_idle`，配合 R40 的
`K_vb_miss` / `K_vb_late_us` / `K_vb_late_max_us` —— "每拍是否守住"第一次可验收。

**fixed 模式与原实现逐字等价**（`k*vblank`），所以默认零回归；VRR 是新路径，
启用前先跑 fixed 确认没有退化。

### 还没做（明确边界）

1. VRR 下 credit 目标仍是 120 —— 应该改成 `min(panel_max, k*f_target)`；
2. idle 只是降频（×2），没有"完全关掉插帧走直通"（菜单里其实可以 1x）；
3. 1x 与插帧的无缝切换（需要重设 XeFG 上下文，成本一帧）。
