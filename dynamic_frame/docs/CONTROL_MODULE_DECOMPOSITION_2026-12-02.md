# 控制模块拆解与缺陷审计（0.1.133）

> 目的：0.1.99 → 0.1.133 把"6 套估计器"收敛成"1 个测量 + 1 个闭式 + 1 个众数"之后，
> 控制器里**多了新机制**（SHIFT / 每档 w 表 / 否决表 / 面板网格 / 槽位容量），
> 需要一次整体拆解：谁在量什么、谁在改什么、哪些路径没有被覆盖、哪些东西已经没人读。
>
> 方法：静态阅读 `modules/040_cadence.inc`、`modules/140_frame.inc`、`modules/160_main.inc`、
> `producer/producer.cpp`、`producer/mgpu_shared.h`，并跑离线套件（`tests/df_cap/run.sh`
> = 85 项全绿）。所有行号以当前工作区（未提交的 v0.1.133 树）为准。

---

## 0. 结论摘要

| # | 级别 | 问题 | 位置 |
|---|---|---|---|
| D1 | **高** | 验收信号是**输入率**（`f_del`），不是输出。执行器没生效 / 面板比标称慢时，验收结构上无法失败 | 160:2490, 2610-2624 |
| D2 | **高** | `f_del` 没有 `cap_at_ok` 门：换档后 ≤3 s 内仍可能读到**旧档**交付率，`out=k_new·f_old` → 假回退（0.1.126 的原路复发） | 160:2114, 2490 |
| D3 | **高** | 选档式 `c = work_p50` 只覆盖 GPU 工作；CPU/限帧绑定场景 `w` 偏小 → k 偏小 → 欠供 → 验证失败 → 60 s 否决 → **每 60 s 抖一次** | 160:2523, 2567 |
| D4 | 中 | 验收/退出用墙钟 2.5 s 判"窗口同质"，而生产者窗口是 **64 帧**（1–6 s 随帧率变）→ 同质不变量没有真正成立 | 160:2465, 2607 |
| D5 | 中 | `regime` 哈希 `render_h << 30` 溢出（只剩 2 bit）；`regime` 变化只清 FIFO，**不清 w 表 / 否决表 / SHIFT**（与设计文档不一致） | 160:2448-2456 |
| D6 | 中 | `--df-probe` 在真机脚本里是**开着**的：每 15–20 s 一次 500 ms 无节流窗口，换档时还有 120 ms micro-probe，直接与"SHIFT 等窗口同质"冲突 | 160:2590-2595, 2858 |
| D7 | 中 | 决策核已不在 040：`df_exact_pick / df_cap_gear_pick / df_gear_round` 是**死代码**，但 `tests/df_cap/check_gear.py` 75 项仍在校验它 → 离线套件对真实决策核**零覆盖** | 040:2069-2151；check_gear.py |
| D8 | 中 | 一个 ≥200 ms 的 hitch 会让 `pace_idle=1` → 静默取消 SHIFT/两段式（无日志） | 040:1694；160:2476-2486 |
| D9 | 低 | `measured_batch` 的合法性门写成 µs 阈值却比较 QPC ticks → **恒为 0**，`K_pace_meas_us` 永远是 0，"网格 vs 实际呈现"的自检不存在 | 160:2354-2365 |
| D10 | 低 | `s_shift` 退出条件 `>=2500 || >=4000`：第二项不可达，超时日志永不打印 | 160:2465-2472 |
| D11 | 低 | `in_flight_max`（Little）用**上一拍**的 k 计算（pace 块在决策之前） | 160:2318 vs 2418 |
| D12 | 低 | 众数平票**偏向小 k**；FIFO(32) 在 500 ms/票下意味着**8.5 s** 才能翻转众数 | 160:2542-2552 |
| D13 | 低 | 死守卫/死开关：`g_df_seal2_until_ms` 从不置位、`g_df_k_pin*` 不参与决策、`--df-beat-max` / `--df-quality-min` / `--df-k-round` 解析后无人读 | 040:1959-1961, 2177；160:916, 944-961 |
| D14 | 低 | 启动日志/注释与实现不符（"k = round(C/free_rate) with asymmetric hysteresis"、"SLOT CREDIT"、"见 040 df_exact_pick"） | 160:1097, 1115；160:2047；mgpu_shared.h:764 |

---

## 1. 结构拆解

### 1.1 五个时间尺度

```text
时间尺度            执行体                          频率        权威输入
────────────────────────────────────────────────────────────────────────────
每帧（8–50 ms）     生产者 Present credit          每帧        面板网格 (phase + n·k·vb) + 槽位上限
                    · 网格等待（速率）              wait       pace.qpc_period / qpc_phase / k / k_target
                    · 槽位上限（容量）              slots      pace.in_flight_max
                    消费者 presenter               每 vblank  到达驱动（VRR slot=0）+ 地板复用
────────────────────────────────────────────────────────────────────────────
500 ms              决策 tick（df_control_tick）    2 Hz        cap.work_p50 / cap.k_measured / cap_settled
                    · 采样 → k_opt → FIFO 众数
                    · 发布 k / pace / slots
────────────────────────────────────────────────────────────────────────────
1.5–2.5 s           SHIFT 过渡 / 降档验收          事件        同上（要求窗口同质）
5–20 s              探针窗口（--df-probe）          事件        无（只为了填自由样本环）
60 s                每档 w 表 TTL / 否决表冷却      —           —
────────────────────────────────────────────────────────────────────────────
```

**关键点**：真正决定"用户看到什么"的两个环（网格 / presenter）是**硬实时**的，
而唯一"思考"的环是 **2 Hz** 的。所有 0.1.126–0.1.133 的抖动都可以归到
"2 Hz 的决策读到了比它自己还慢的量"。

### 1.2 数据流（谁写谁读）

```text
生产者（游戏线程）──────────────────────────────────────────────────────────────
  ECL 观察者 → kind=1 begin（本帧第一条 ECL 前）
  Present 入口 → kind=2 endw（任何等待之前）
  等待之后   → kind=3 present
  ⇒ work = endw-begin（纯渲染，对 credit 免疫）  ← 决策的唯一电平输入
     wait = present-endw（我们的等待，µs 级）
     outside = period-work-wait（CPU 渲染 + flip）
  环：win_work[64]（无条件）、win_free[64]（wait<0.5ms）、win_busy/period[64]（按 k 同质，k 变清空）
  发布：DfSync::cap（gen 最后写，2 Hz）
──────────────────────────────────────────────────────────────────────────────
消费者（presenter 线程）
  读 cap：gen → 字段 → gen
  · w_med   = cap.work_p50（work_n≥8）
  · f_del   = cap_lo ? cap_lo : cap_free          ← 验收/自愈用
  · 同质标记 = cap.k_measured == k && cap_settled
  写 pace（2 Hz）：qpc_period / qpc_phase / in_flight_max / gen
  写 k（每拍）：g_df_sync->k、g_ctl->df_k、pace.k_target、pace.shift_gen
──────────────────────────────────────────────────────────────────────────────
生产者读 pace：gen 双读 → k → 网格重锚（pgen/shift_gen 变化 / 落后 2 拍）
```

### 1.3 当前被决策消费的量（0.1.133 实况）

| 量 | 来源 | 精度 | 被谁用 | 结论 |
|---|---|---|---|---|
| `work_p50` | producer 三时间戳 | **精确**（µs，credit 免疫） | 选档 `w ≤ k·vb/out_min`、每档 w 表 | **唯一电平**，保留 |
| `k_measured` / `settled_ms` | producer 的 k 同质环 | 精确 | SHIFT 退出、w 表准入、`cap_at_ok` | 保留（但对"游戏填不满"的档恒为 0） |
| `cap_lo`（交付率） | producer period_p50（throttled 环） | 精确 | `f_del` → 验收 / `game-slow` / `actuator-miss` | **语义混淆**（交付率被当成"能力"用），见 D1/D2 |
| `cap_free`（自由率） | producer free 环 | 精确但可能陈旧 | `f_del` 回退 | 只在"游戏填不满"时存在 |
| `wait_frac_pct` | producer | 精确 | `ours_bound` / 探针门 | 网格接管后几乎恒高 → `game-slow` 近乎死代码 |
| `work_mean/p95` | producer | 精确 | 仅 metrics | 决策未用（应进"突发"判据，见 §4.3） |
| `busy_p50` | producer | 精确 | 仅 `headroom_big`（探针触发） | 探针槽位化后可删 |
| `pace.qpc_period/phase` | DWM | 精确（±5% 采纳） | 网格 | 保留 |
| `pace.in_flight_max` | 消费者 Little | 派生 | 槽位上限 | 保留（但用旧 k，见 D11） |
| `measured_batch` | 消费者 | **恒 0** | 无人读 | 删除或修好（D9） |
| `s_cap_k / s_cap_k_ms` | 消费者 | — | **无人读**（注释自认"历史遗留"） | 删除 |
| `s_free_hz / s_free_ms` | 消费者 | — | **无人读** | 删除 |
| `g_df_distinct_hz` | 消费者 | 精确（批次计数 × k） | **无人读**（仅 metrics） | 应该成为验收量（D1） |
| `g_dm_last_out_vb`（DXGI 显示间距） | 消费者 swapchain | 精确 | 仅 metrics（M1–M9） | 应该成为输出侧验收（D1） |


---

## 2. 缺陷详解

### D1（高）验收量是输入率，不是输出

```cpp
// 160:2490
const double f_del = (cap_lo > 1.0) ? cap_lo : ((cap_free > 1.0) ? cap_free : 0.0);
// 160:2612
const double out_hz = static_cast<double>(s_verify_k) * f_del;   // 假定 k 张真的出了
if (out_hz >= g_df_out_min * c_hz) { /* verified */ }
```

`f_del` 是**输入**交付率，乘 `s_verify_k` 等于假定"执行器已经按 k 出帧"。
而执行器恰恰是全程最可疑的一环：`SetNumInterpolatedFrames` 有一次 12 791 µs
的实测代价（0.1.127 日志 445 行），也可能被 `kmax` 夹、被 1X 拒绝、被厂商静默忽略。

于是验收有两个结构性盲点：

1. **执行器没生效 ⇒ 验收仍通过**。因为网格已经把输入压到 `C/k_new`，
   `k_new · C/k_new = C ≥ 0.85C` 恒成立。
2. **面板比标称慢**（VRR 实际 100 Hz 而 DWM 报 120）⇒ 输入被面板压住，
   `f_del` 偏小，`out` 偏小 → 归因为"这一档喂不满" → 回退 + 否决，而真因是 C。

正确的做法是把验收移到**输出侧**，而这两个量**已经在进程里**、每批都在更新：

| 候选 | 位置 | 语义 | 代价 |
|---|---|---|---|
| `g_dm_last_out_vb` | 012:556 / 140:2221 | 相邻两次 Present 的 `SyncQPCTime` 间距 ÷ vblank = **显示**上的批间距 | 已有（`GetFrameStatistics`，每 Present 一次） |
| `g_df_distinct_hz` | 160:2182-2188 | `dn/dt × k`（批次计数 × 实际 k） | 已有 |

推荐：

```text
out_hz_measured = k / 显示批间距(ms) × 1000
验收: out_hz_measured ≥ out_min · C   且   连续 N 批都成立
```

这条改动把"验收"从"我自己的节流有没有生效"变成"面板上真的看到了多少张"，
才能抓住 0.1.126 那类"k 改成了 3、实际还在 x4"的问题。

### D2（高）`f_del` 没有同质门

```cpp
const bool cap_at_ok = (cap_k_meas != 0u && g_df_k_want != 0u && cap_k_meas == g_df_k_want);
...
const double f_del = (cap_lo > 1.0) ? cap_lo : ...;      // ← 不看 cap_at_ok
```

`cap_at_ok` 已经算好了，但只用在 `headroom_big`（探针触发）上。验收与
`actuator-miss` / `game-slow` 三条分支都用**未加门**的 `f_del`。

失败链（与 0.1.126 完全同构，只是触发概率更低）：

```text
t=0     k: 4 -> 3 提交（begin_shift）
t=0..   生产者还没看到新 k → throttled 环还是 k=4 的样本 → cap.gen 不变
        cap_lo 仍是 k=4 时的交付率（= C/4）
t=2.5s  验收兜底触发（cap_k_meas(4) != 3，于是走 `now - s_verify_ms >= 2500`）
        out = 3 × C/4 = 90 < 102  →  down-revert 3 -> 4     ← 假回退
        同时 s_blk[3] = 60 s，s_blk_w[3] = w_med
```

16 个 throttled 样本 @30 fps = 0.53 s，加上 500 ms 发布节拍通常够用；
但 `have_at` 在"游戏填不满这一档"时**永远不成立**（没有等待就没有 throttled 样本），
此时 `cap` 会**保留上一档的 `lo`（>0）**，只在 `age>=3000` 之后才整体清零。

修法（一行）：

```cpp
const double f_del = cap_at_ok ? ((cap_lo > 1.0) ? cap_lo : cap_free) : 0.0;
```

并把 2.5 s 兜底改成"窗口已同质"判据（D4）。

### D3（高）`w` 只覆盖 GPU 工作，CPU/限帧绑定场景选档偏小

```text
k_opt = min{ k' : w_med ≤ k' · vblank / out_min }
```

它隐含 `输入间隔 ≡ w`，即"GPU 是唯一瓶颈"。而 `w = endw − begin` 量的是
**游戏队列上这一帧的 GPU 工作量**。当 CPU（draw call / 驱动）或 flip 成为瓶颈时：

```text
例（CPU/限帧绑定）:  work = 8 ms, outside = 17 ms  →  自由运行输入 40 Hz（period 25 ms）
判据:  w=8 ≤ k'·8.333/0.85  ⇒  k_opt = 2
实测:  2 × 40 = 80 fps < 0.85 × 120 = 102  →  降档验证失败  →  回退 k=3
       s_blk[2] = 60 s  ⇒  60 s 后再试一次  ⇒  又失败 …
```

也就是说：**`w` 的盲区目前由"验证失败 + 60 s 否决"兜着**，代价是每 60 s
一次 2.5 s 的抖动窗口和一次 `SetNumInterpolatedFrames`。这正是用户能感觉到的"偶发顿一下"。

修法（推荐，见 §4.1）：把"每帧成本"定义成**间隔**而不是工作量，取两个都精确、
都对 credit 免疫的量的上界：

```text
c = max(work_p50, 1e6 / cap_free)        // 都用 µs；cap_free 只在 free_age < 2 s 时参与
k_opt = min{ k' : c ≤ k' · vblank / out_min }
```

- GPU 绑定时 `1e6/cap_free` 很小（或不存在），退化成今天的规则；
- CPU/限帧绑定时 `cap_free` 就是真实输入率，一次选对，**不再需要降档验证/回退/否决表**；
- 结构上不可能出现 R54 的"cap < 交付"病态，因为 `1e6/cap_free` 是直接观测到的间隔。

前提是"free 样本新鲜"（`cap_free_age_ms < 2000`）——菜单里的 200+ fps 样本
必须被排除，这条今天已经在 producer 侧（断 500 ms 清环）部分做到。

### D4（中）"窗口同质"用墙钟判，而不是窗口本身

```cpp
// 160:2461  SHIFT 退出
const bool settled = (cap_k_meas == k) && (cap_settled >= 1500u);
if ((applied && settled) || (now_ms - s_shift_ms >= 2500ull) || (now_ms - s_shift_ms >= 4000ull))
// 160:2604  验收
(((cap_k_meas == s_verify_k) && (cap_settled >= 1500u)) || (now_ms - s_verify_ms >= 2500ull))
```

生产者的 `win_work` / `win_busy` 是 **64 帧**环：

| 输入帧率 | 环覆盖时长 |
|---|---|
| 60 fps | 1.07 s |
| 40 fps | 1.60 s |
| 30 fps | 2.13 s |
| 20 fps | 3.20 s |
| 10 fps | 6.40 s |

`2.5 s` 在 20 fps 以下**不足以刷新 64 帧**，p50 里仍混着旧档的 `w`。
SHIFT 于是在"看起来同质"时其实只有 60–70% 的样本是新的。

修法：让生产者发布**窗口跨度**（`work_win_span_ms` = 环内首尾 `present` 之差），
消费者要求 `span ≥ 1.1 × 环容量`；或者用 `cap_work_n` 的增长 + `k_measured` 不变来判，
而不是墙钟。

### D10（低）`s_shift` 退出的死分支（D4 的附带项）

```cpp
if ((applied && settled) || (now_ms - s_shift_ms >= 2500ull) ||
    (now_ms - s_shift_ms >= 4000ull)) {          // ← 永不可达
    if (!settled) { logf_("[lock] df shift: timeout after %llu ms ..."); }
```

`>= 4000` 被 `>= 2500` 完全覆盖，所以 `df shift: timeout after 4000 ms` 这条日志
**永远不会打印**（现在打的是 2500 ms 那条，带 `settled=0`，信息够用）。
删掉第二项即可；如果要保留"4 s 硬超时"的语义，就应该把第一项改成
"同质窗口已刷新"而不是墙钟（见 D4）。

### D5（中）`regime` 哈希溢出 + 清理不完整

```cpp
// 160:2448
const uint32_t regime =
    ((g_df_1x_mode ? 1u : 0u) << 0) |
    ((g_df_intent_hz & 0x3FFFu) << 1) |
    ((static_cast<uint32_t>(g_ctl->producer.render_w) & 0x7FFFu) << 15) |
    ((static_cast<uint32_t>(g_ctl->producer.render_h) & 0x7FFFu) << 30);   // ← 30+15 = 45 bit
if (regime != s_regime) { s_regime = regime; s_fifo_n = 0; s_fifo_i = 0; s_mode_n = 0; s_verify_k = 0u; }
```

两个问题：

1. `render_h` 移到 bit 30..44，`uint32_t` 只剩 bit 30..31 存活（= 高度低 2 bit）。
   1080(0x438) / 1440(0x5A0) / 2160(0x870) 的低 2 bit 都是 0 → **高度完全不参与哈希**。
   只改高度不改宽度的场景（超宽裁切 / 窗口化）不会清任何状态。
2. 设计文档写的是"`regime` 变化 → FIFO 与**每档表**清空"，代码只清
   `s_fifo / s_mode_n / s_verify_k`。`s_w_by_k`、`s_blk`、`s_shift` 全部存活 ——
   分辨率切换后 60 s 内仍在用旧分辨率下测到的 `w` 选档。

修法：用两段 u64 或直接比较 `(1x, intent, w, h)` 四元组；变化时清全部
（含 `s_shift = 0`、`s_blk` 全零、`s_probe_ms = 0`）。另外"画质档位 / upscaler 变化"
应该纳入 regime（它比分辨率更常变），或用 §4.2 的 w 一致性自检代替。

### D6（中）探针在真机脚本里是开着的，且与 SHIFT 打架

`df_96_cap.bat` / `df_97_vrrfill.bat` 都带 `--df-probe --df-probe-period-ms 15000`，
于是每 15–20 s 有一次 500 ms 的"完全放开 credit"。另外：

```cpp
auto kick_micro_probe = [&]() { if (!g_df_probe) { return; } probe_until = now_ms + 120ull; set_bp(false); };
// 调用点：升档 stage2 成功、自愈
```

换档刚提交就有 120 ms 的自由跑窗口——而 SHIFT 的整个理由就是
"换档后先别动、等窗口同质再判"。这 120 ms 会：

- 让 `free` 环在换档瞬间混入自由样本 → `f_del` 走 `cap_free` 分支 → 验收基准换了；
- 让网格在这 120 ms 内被 producer 重新锚定，换档瞬间多一次相位跳。

**探针在 0.1.128 之后已经没有任何消费者了**：选档只用 `w`（credit 免疫），
自由样本唯一的作用是 `f_del` 兜底，而 `f_del` 按 D1/D2 本来就要换掉。
建议整套删除（见 §3.2）。

### D7（中）决策核已不在 040，但测试还在校验 040

```text
040_cadence.inc:2069  df_gear_round
040_cadence.inc:2113  df_exact_pick
040_cadence.inc:2134  df_cap_gear_pick        ← 全部无调用点
160_main.inc:2411-2695                         ← 真正的决策（内联手写）
```

`grep` 结果：这三个函数在 `modules/`、`producer/`、`faker_fg/` 里**没有任何调用**，
只有注释还在引用它们（160:2047、140:3057、mgpu_shared.h:764）。

而 `tests/df_cap/check_gear.py` 用**真编译 + Python 复述**校了 75 项
（16 个电平 + 15 个精确核用例 + 9 个收敛场景 + 边界迟滞），全部针对 040 的
"cap + 非对称迟滞"规则 —— 一个**已经被替换掉的规则**。

⇒ **离线套件对 0.1.133 的真实决策核零覆盖**。这比"死代码"更危险：
它给出的是"决策有 75 项保护"的错觉。

修法：
1. 把真实决策核从 160 抽成纯函数 `df_k_pick(w_med, w_by_k[], blk_w[], now_ms, out_min,
   c_hz, k_prev, kmin, kmax)` 放 040；
2. 删掉 `df_exact_pick / df_cap_gear_pick / df_gear_round`；
3. `check_gear.py` 改成校新核，补三类用例：CPU 绑定（D3）、平票、`kmax` 夹取。

### D8（中）一次 ≥200 ms 的 hitch 会静默取消 SHIFT / 两段式

```cpp
// 040:1694
static double g_df_pace_idle_ms = 200.0;
// 160:2981
const bool idle = (silent_ms > g_df_pace_idle_ms);
// 160:2476
const bool run_mode = (!g_df_1x_mode && g_df_fg_state == kDfFgRun) && (g_df_pace_idle == 0) && !g_df_fg_off;
if (!run_mode && (s_verify_k != 0u || s_stage == 1u || s_shift != 0u)) {
    s_verify_k = 0u; s_stage = 0u; s_shift = 0u; s_mode_n = 0;   // 静默
    if (df_sync_ok()) { g_df_sync->pace.k_target = 0u; }
}
```

一次 shader 编译 / 流送卡顿（常见 200–600 ms）就会：

- 取消正在进行的**验收**（k 已改但没验完 → 事实上"未验证就接受"）；
- 取消**两段式升档**（`k_target` 被清 → producer 网格回到 k，插值仍 k，无日志）；
- 清 `s_shift` 但**不清 `s_fifo`**（`reset_votes` 没调）→ 状态不自洽。

修法：区分"瞬态卡顿"与"真的没数据"（`silent_ms > 1500` 或连续 3 拍无新发布），
且取消动作要留一行日志（现在这类事件在 field 数据里完全不可见）。

### D9（低）`measured_batch` 恒为 0

```cpp
// 160:2354
const double pres = static_cast<double>(g_df_sync->presented_qpc);
if (pres > 0.0 && s_pres_last > 0.0 && pres > s_pres_last) {
    const double d = pres - s_pres_last;
    if (d > 1000.0 && d < 100000.0) { s_meas_acc += d; ++s_meas_n; }   // ← QPC ticks
}
```

`presented_qpc` 由 `df_note_presented_seq` 在**每次 Present** 写（140:341），
但这里每 500 ms 才采一次，`d ≈ 500 ms`；10 MHz 下是 5.0e6 ticks，
被 `d < 100000` 挡掉（阈值是按 µs 写的）。⇒ `meas` 恒 0，
`pace.measured_batch` 与 `K_pace_meas_us` 恒 0，**"网格 vs 实际呈现"没有交叉校验**。

而这恰恰是 D1 需要的东西（真实批间距）。修法：在 Present 路径维护
`prev_presented_qpc` 直接算 δ 的中位、2 Hz 发布；或删字段（若改用 DXGI 显示间距）。

### D11（低）`in_flight_max` 用上一拍的 k

pace 发布块在 2318-2392，决策块在 2418-2695，`in_flight_max` 用的是**本拍开始时**的 k：

```text
k: 4 -> 2 时 slots 仍按 k=4 的 33.3 ms 批周期算（1+ceil(39.5/33.3) = 3），
而新批周期是 16.7 ms，按 Little 需要 1+ceil(39.5/16.7) = 4。
```

目前 `3/39.5 ms = 76 Hz` 仍快于 60 Hz，所以还没被观察到限制 —— 但这是纯顺序问题，
把 slots 的算式挪到 k 定稿之后即可（或直接用 `k_want`）。

### D12（低）众数平票偏向小 k，且 FIFO(32) 的翻转时间是 8.5 s

```cpp
UINT mode_k = k; UINT mode_n = 0;
for (UINT v = 2u; v <= kkmax && v <= 8u; ++v) {
    if (cnt[v] > mode_n) { mode_n = cnt[v]; mode_k = v; }
}
```

- 平票（16/16）取**较小 v**（`mode_n` 从 0 起、比较用严格 `>`）→ 真边界长期停在
  "输出刚好 85%" 的那一侧；
- 32 票 × 500 ms：众数翻转需要 17 票 ≈ **8.5 s**。

`w` 的精度是 1%（已实测 0.2–1%），`k_opt` 本身就足够稳 —— FIFO(32) 实际上是一个
**8.5 s 粘滞滤波器**，挡住的不只是抖动，还有整段响应。建议容量 8（±2 s）、
显式写明平票规则，或对下行用 `min`、对上行用"连续 2 拍相同"两种语义分开。

### D13（低）死守卫与死开关

| 符号 | 状态 |
|---|---|
| `g_df_seal2_until_ms` | 只被读（160:2698），**从不置位** → 半速封印实际不存在 |
| `g_df_k_pin` / `g_df_k_pin_holds` / `g_df_k_pin_band` | 只写/只上报，不参与判断（`--df-k-pin` 已是 no-op） |
| `g_df_k_round`（`--df-k-round`） | 解析后无人读（160:916） |
| `--df-beat-max` / `--df-quality-min` | 解析到局部变量后丢弃（160:944-961） |
| `s_cap_k` / `s_cap_k_ms` | "历史遗留"，只写不读 |
| `s_free_hz` / `s_free_ms` | 只写不读（0.1.101 的"恢复后 10 s"路径已随 0.1.114 删除） |
| `cap_hi` / `cap_bind` / `cap_free_age` / `cap_work_mean_ms` / `cap_work_p95_ms` | 160 内赋值后未使用（metrics 直接读共享页） |

### D14（低）启动日志与实现不符

| 日志 | 实际 |
|---|---|
| `"df k: exact core - k = round(C / free_rate) with asymmetric hysteresis (up 0.50 / down 0.65)"`（160:1115） | 现在是 `k = min{k' : w ≤ k'·vb/out_min}` + FIFO 众数 |
| `"df pacing: SLOT CREDIT - rate = C/k emerges from the consumer's present"`（160:1097） | 现在是**面板网格**为主时钟，槽位只做容量 |
| `"决策的实际输入：见 040 df_exact_pick"`（140:3057） | 040 那个函数已死 |
| `mgpu_shared.h:764` `"决策只读 free_*（见 040 df_exact_pick）"` | 同上 |

现场判读完全靠这些行，过期描述会把下一次审计带偏。


---

## 3. 残留项清理清单

### 3.1 一定会删的（无争议）

| 项 | 位置 | 规模 |
|---|---|---|
| `df_exact_pick` / `df_cap_gear_pick` / `df_gear_round` + 前向声明 | 040:2069-2151 | ~80 行 |
| `s_cap_k` / `s_cap_k_ms`（写 6 处、读 0 处） | 160:2436-2437, 2616-2628 | ~10 行 |
| `s_free_hz` / `s_free_ms` | 160:2120-2123 | ~5 行 |
| `g_df_seal2_until_ms` + 夹取 | 040:2177, 160:2698 | ~3 行 |
| `g_df_k_pin*` + `--df-k-pin*` + `K_k_pin*` 指标 | 040:1738/1959-1961, 160:982/992-1005, 140:2944/2991-3003 | ~25 行 |
| `--df-k-round` / `--df-beat-max` / `--df-quality-min` | 160:916, 944-946, 959-961 | ~8 行 |
| `measured_batch`（协议字段 + 发布 + 指标）或修好它 | mgpu_shared.h:915, 160:2354-2365/2383, 140:3089 | ~15 行 |
| 过期日志/注释（D14 四处） | — | ~6 行 |

### 3.2 探针全套（建议删，需一次真机 A/B 确认）

```text
probe_until / probe_last / probe_interval_ms / intent_changed / headroom_big /
s_busy_ref / s_busy_ref_ms / s_busy_ref_k / probe_allowed / cap_needs_probe /
probe_due / kick_micro_probe / s_probe_ms / --df-probe / --df-probe-period-ms /
K_probe_starts / K_probe_interval_ms / g_df_probe_until_ms
≈ 130 行 + 每 15–20 s 一次 500 ms 无节流窗口 + 换档瞬间 120 ms micro-probe
```

删掉后需要保留的能力：**"场景变轻"的发现**。今天它是双保险：
`w` 下降（credit 免疫，选档直接跟随）+ 探针（自由样本）。前一条已经覆盖
`k_opt` 的计算，所以删探针只影响 `f_del` 的兜底 —— 而 `f_del` 本来就该换成
输出侧（D1）。建议顺序：先做 D1/D2，再删探针。

### 3.3 建议合并/化简的机制（不是 bug，是复杂度）

| 机制 | 现状 | 简化方向 |
|---|---|---|
| 两段式升档（`s_stage` + `pace.k_target`） | stage1 抬目标、stage2 用 `f_del ≥ 0.98·T_new` 确认 | 该确认在"游戏能填满"时**恒真**（由我们自己的网格保证），只在 free 路径有意义。采用 §4.1 后升档不需要预演，两段式可整体删除 |
| 降档验收 + 回退 + `s_blk` 60 s 否决 | ~70 行 + 3 个数组 | §4.1 之后"选档即验收"，只保留**诊断性**的 `out_hz` 日志 |
| 8 个正交布尔（`1x_mode / fg_state / gate_off / gate_starved / fg_off / fault / pace_idle / shift`） | 每拍重新组合成 `run_mode` | 收敛成一个 `DfPhase { OFF, ARMED, RUN, SHIFT, 1X, FAULT }`；`gate_starved` 是 presenter 的属性，不属于决策状态 |
| `regime` 位域 | 已溢出（D5） | 改 `uint64_t`，或直接比四元组 |


---

## 4. 设计层：还有哪些空间

### 4.1 把"每帧成本"定义正确（一条规则替代三套机制）

```text
今天:  c(k') = w_p50(k')                        （GPU 工作量，隐含 GPU 唯一瓶颈）
建议:  c(k') = max(w_p50(k'), t_in_free)         t_in_free = 1e6 / cap_free（free_age < 2 s）
```

性质（可以直接写成不变量）：

| # | 性质 | 为什么重要 |
|---|---|---|
| I1 | `t_in_free` 是**直接观测到的间隔**，不是 `period − wait` 那种删失量 | 不会重演 R54/R44 的"高估 2×" |
| I2 | `c ≥ w`，新规则**永远不会比今天更激进**（不会把 k 选小） | 单调、可回退 |
| I3 | GPU 绑定时 `cap_free` 不存在或接近 `1/w` → 规则退化成 0.1.133 | 与已验证的行为一致 |
| I4 | CPU/限帧绑定时 `c = t_in_free` → k 一次选对 | 删掉验证/回退/否决这条 chain |

**顺带能删的**：`s_verify_k`、`s_blk*`、`s_stage`、`ours_bound`、`game-slow` /
`actuator-miss` 两条分支（它们都在补 `c` 的定义缺口），约 −200 行。

**风险点**：`cap_free` 的陈旧（菜单 200+ fps）必须被 `free_age` 挡住，否则 `c` 被
拉大 → k 被拉高 → 过度节流。建议要求 `free_age_ms < 2000` **且** `cap_free < 1.5 × C`
（>1.5C 的观测按 0.1.110 的结论本来也"不可行动"）。

### 4.2 每档 w 表需要一致性自检

`s_w_by_k[k']` 现在只有 60 s TTL。但 `w` 会随**画质档位 / upscaler / 分辨率**变化，
而 `regime` 只捕获了分辨率（还有 D5 的溢出）。廉价自检：

```text
若 |w_med − s_w_by_k[k]| > 10% × s_w_by_k[k]   且 k 未变
⇒  表失效（场景/设置变了），清空并立即重测
```

用**同一个 k 上的两次测量**互相校验，不依赖任何外部信号，能自动兜住
"用户改了 DLSS 档位但 `regime` 没变"。

### 4.3 缺一条"换档成本"经济判据

实测：`SetNumInterpolatedFrames` 首次切到某档 **12 791 µs**；稳态切换要求 < 2 ms
（`--df-beat` 的放弃阈值就是 2 ms）。

现在换档只看"稳态输出差多少"，完全不看**代价**。一个自然的判据：

```text
收益 = (1/f_new − 1/f_old) × 期望驻留批次       // ms 省下的显示时间
代价 = interp_switch_cost[k_new] + out_min 边界附近的抖动风险
换档 ⇔ 收益 > 3 × 代价
```

`interp_switch_cost[]` 已经在测（`g_df_interp_call_us`），只是没进决策。
副作用：把"为了 1–3% 输出在两档之间来回"从根上掐掉，比"10 s ≤3 次"更本质。

### 4.4 SHIFT 的语义可以更省

SHIFT 现在冻结**全部**决策 1.5–2.5 s。但 `w` 是 credit 免疫的，它对 k 的依赖
（多插一张的 GPU 成本，单卡 1–2 ms 量级）已经记在 `s_w_by_k[]` 里。
如果这个依赖是已知的，换档后**根本不需要停判**，只需要把"本档 w"换成"目标档 w"。

⇒ 可选方案：SHIFT 只冻结 `f_del` 相关的判断（验收 / 自愈），`w` 侧的选档继续跑，
用 `s_w_by_k[]` 作先验、用 `w_med` 的低频漂移校正。换档响应 2.5 s → ≤0.5 s，
抖动防线从"时间冻结"变成"w 表 + 经济判据"。

### 4.5 `out_min` 的两种模式应该有不同的滞回

- `out_min = 0.85`（VRR）：可行域是一段区间，取最小值 `min{k'}` 本身带 15% 余量，
  边界不会抖（`w` 精度 1% vs 15% 余量）；
- `out_min = 1.00`（`--df-fill-panel`）：**没有余量**。此时 `w ≤ k·vb` 是零容差边界，
  `w` 的 1% 噪声会直接变成换档。要么给 fill 模式加 `1/1.02` 的余量（`k·vb·0.98`），
  要么明确它是实验口径、不参与默认路径。

---

## 5. 性能与开销

| 位置 | 开销 | 评价 |
|---|---|---|
| 决策 tick（2 Hz） | 一个 64 元素 `cnt` 统计 + 几次除法 | 可忽略 |
| producer `gts_pct`（2 Hz × 4 个 64 元素排序） | ~µs 级，但在**游戏线程**上 | 可降到 1 Hz 或改固定直方图；收益极小 |
| producer credit 等待 | `YieldProcessor`(<120 µs) + `WaitForSingleObject(ack, 4)` | 唤醒粒度 = 我们自己的 Present，正确 |
| `pace` 每 500 ms 重锚 | `pgen` 每拍 +1 ⇒ `s_due` 每 500 ms 重算 | 相位锁定时幂等；但 `qpc_phase` 抖几百 µs 时**每 500 ms 引入一次几百 µs 网格抖**。可只在 `|Δphase| > 200 µs` 时重锚 |
| presenter 线程 | `dm_event_*` / `logf_` 同步写盘 + `rs_tick()` | 仍是唯一在实时线程上做 I/O 的地方（HANDOFF TODO #2） |
| PDH | 已移除（0.1.132） | ✅ 574 实例 × 250 ms 的最大单点收益 |

**没有被利用的算法空间**（不是 CPU 占用）：

1. `work_p95` / `work_mean` 已发布但无人用。突发性（`p95/p50`）正是"这一档会不会掉帧"
   的直接证据；现在只有 p50，`out_min` 的 15% 余量同时承担"均值余量"和"突发余量"。
   更干净：`p95` 判"会不会掉帧"，`p50` 判"平均利用率"。
2. `outside`（CPU+flip）发布后**没有任何消费者** —— 它是 D3 盲区的直接证据。
   一旦 `c` 引入它，CPU 绑定误判立刻消失（不需要 free 样本也行）。
3. `cap.jitter_us`（period p90−p50）同理：现成的"这一档稳不稳"。

---

## 6. 建议的落地顺序（按收益/风险比）

| 步 | 内容 | 收益 | 风险 |
|---|---|---|---|
| 1 | D9 / D10 / D13 / D14（修或删 `measured_batch`、删死分支与死开关、改过期日志） | 数据可信 + 少 ~100 行 | 零 |
| 2 | D5（regime 改 u64 + 清全家） | 分辨率切换后不再用旧 w | 零 |
| 3 | D2（`f_del` 加 `cap_at_ok` 门） | 掐掉 0.1.126 的复发路径 | 低（只会更少动作） |
| 4 | D1（验收换输出侧：DXGI 显示间距） | 验收第一次真正看输出 | 中（需真机确认 1X 下 `GetFrameStatistics` 仍有效） |
| 5 | §4.1（`c = max(w, t_in_free)`）+ 删验证/回退/否决/两段式 | **−200 行，删掉每 60 s 抖一次** | 中（需一轮 CPU 绑定 / 限帧真机验证） |
| 6 | §3.2 删探针 | 去掉最后一个周期性扰动 | 低（D1/D2 之后无消费者） |
| 7 | D7（`check_gear.py` 改写，校真实核） | 离线套件第一次覆盖真实决策 | 零 |
| 8 | §4.3 换档经济判据 + §4.4 SHIFT 瘦身 | 换档响应 2.5 s → 0.5 s | 中（需要 `interp_switch_cost[]` 实测表） |

**先跑什么**：第 1–3 步都是纯删/纯门，不需要 A/B；跑一次 `df_96_cap` + `df_97_vrrfill`
确认 `K_k_switches` / `down-revert` 计数不变即可。第 5 步需要一个新的场景脚本
（CPU 绑定 / 限帧 45）—— 这是目前**唯一没有被真机覆盖**的场景，也正是
"每 60 s 抖一次"的来源。

---

## 7. 与既有文档的关系

| 文档 | 关系 |
|---|---|
| `DECISION_CORE_AUDIT_2026-12-02.md` §1–§7 | 本文 §1.3 是它的 0.1.133 版输入审计；§4.1 是它 §2 "减少 k 的方向不可观测"的**新解**：用 `t_in_free` 让该方向重新可观测，从而删掉探针 |
| `CAPABILITY_INTERVAL_2026-12-02.md` | 它的 `lo = 交付率` 在本文里拆成两种用途：未节流时作**间隔上界**（§4.1），节流时**不可用**（D2） |
| `DESIGN_FG_GATE_FSM_2026-12-02.md` | §3.3 的 phase 枚举与它同源；`gate_starved` 是 presenter 属性，不属于 FSM 状态 |
| `HANDOFF_2026-12-01_R73.md` §27 | 待办 #1（`pace.valid` 跨会话）本文未重复；#3（1X warmup 的 pair-drop）属配对协议，不在控制核内 |

---

## 8. 本轮的落地（v0.1.134）

上面的 D1–D14 **全部已修**，改动落在 `040 / 160 / 140 + mgpu_shared.h + 测试`，
没有动协议字段（`measured_batch` 语义修好但布局不变，所以老 producer 仍然兼容）。

| 项 | 落地形态 |
|---|---|
| D1 | 验收 = `applied && out_hz >= out_min*C`，`out_hz = k / 批间距`；批间距来自 16 点中位的 Present 序列，>4 拍丢弃；无样本时不判（保持 k） |
| D2 | `rate_ok = cap_at_ok`，验收/`actuator-miss`/`game-slow` 三条路径都过它 |
| D3 | `c = max(work_p50, free_period)`（free：`age<2 s` 且 `<1.5C`），选档/否决/降档试探统一用 `df_k_feasible` |
| D4/D10 | `ring_span_ms = 64 × 实际输入间隔`；SHIFT 退出 = "同质 或 4 s 硬超时"，退出原因如实打印 |
| D5 | `regime` 改 u64（w 15 位 + h 16 位），变化时清 FIFO/w 表/否决表/SHIFT/批间距 |
| D6 | 删 `kick_micro_probe`；`probe_allowed` 增加 `g_df_shift == 0` |
| D7 | 规则搬回 040（`df_k_budget_ms/df_k_feasible/df_k_from_c/df_k_mode`），`check_gear.py` 91 项校验它们 |
| D8 | 取消条件改为 `silent > 1500 ms`，并打 `df k: cancelled (...)` |
| D9 | `measured_batch` / `K_pace_meas_us` 有值了（批间距中位） |
| D11 | `in_flight_max` 挪到 actuator 之后（用 `k_act`） |
| D12 | `df_k_mode`（平票保持现任）+ FIFO 8 |
| D13 | `g_df_seal2_until_ms` / `g_df_k_pin*` / `g_df_k_round` / 空开关全部删除，`--df-k-pin*` 只提示退役 |
| D14 | 三处过期日志/注释改成当前口径 |

**落地过程中又发现一处**（D15）：两段式升档第 2 步的门槛 `f_del ≥ 0.98·C/k_new` 没有跟
0.1.130 的 `out_min` 对齐 —— 它仍然要求"把新目标喂满"。一个 36 fps 的游戏在 k=3
（目标 40、输出 3×36 = 108 = 90%）按 `out_min=0.85` 本该接受，却过不了 39.2 这道门，
于是 `want=+1 → stage1 → abort → 2 s 后再来` 变成死循环（每次换档周期 2 s，日志每 2 s
一条 `up aborted`）。现在改成 `f_del ≥ out_min·C/k_new`，与选档判据完全一致。

**明确没做**（需要真机一轮才敢动，且不影响正确性）：

1. **删掉探针全套**（−130 行）：`c` 已经能在"游戏填不满"时自动拿到 free 样本，
   探针只剩"主动造一次自由窗口"的作用；先留作校准，等 §4.x 的真机 A/B 再删。
2. **删掉降档验收 + 回退 + 60 s 否决**：D1/D2/D3 之后它已经很少年触发，
   但"验收失败能回退"是一层真实的保险（执行器/面板都可能骗人），留着更稳。
3. **换档经济判据**（§4.3）与 **SHIFT 瘦身**（§4.4）：都需要先有一张
   `interp_switch_cost[k]` 的实测表。
4. **单枚举 phase**（§3.3）：纯结构整理，`gate_starved` 与 FSM 的边界要先在文档里定死。

