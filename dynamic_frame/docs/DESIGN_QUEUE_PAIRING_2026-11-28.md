# 队列 / 配对 / 控制律的三个结构性问题（2026-11-28 真机复盘）

> 起因：第三轮八组数据里 `df_16` 后半崩溃、`df_18` 全程迟滞。用户判断
> "P1 是队列追及问题之前没有彻底解决"。本文从代码找结构原因，不做阈值补丁。
>
> 证据链：`logs\collect_20261128_025614\16_long_10min_*_producer.log`（2.1 MB）、
> `metrics\20261128-024154\windows.jsonl`、`metrics\20261128-023020\windows.jsonl`。

---

## 1. P1（长跑崩溃）：管线里**没有"租约"**，只有两个会各自超时的水位

### 1.1 现象

```text
t=446.9s  Present() 单批 1340 ms   pair_miss 219/1k   reset 188/1k
t=523.0s  Present() 单批 1991 ms   pair_miss 311/1k   reset 257/1k   pending=139
          F_xn=2.5（应 4）  P4_gap_per1k=166..202
```

### 1.2 代码里现有的两道闸门

| # | 闸门 | 真值来源 | 拦截条件 | **逃生口** |
|---|---|---|---|---|
| G1 | 发布水位 `producer.cpp:4514-4550` | `ack = c->colour_seq`（消费者**已配对**的 colour） | `f->seq > ack + (ring-2)`，ring=32 → 限 30 | `ahead > ring_slots()` 时判为 **stale ACK**，照样发布 |
| G2 | Present credit `producer.cpp:5038-5075` | `presented_seq`（消费者**已上屏**的 seq） | `pending > target`（默认 2） | 等待有 **deadline**（`publish_ms_ema*2`，夹在 16–100 ms），到点放行 |

两道闸门**用的是两个不同的进度量**（`colour_seq` vs `presented_seq`），
而且**两个都有超时/启发式逃生口**。

### 1.3 崩溃时的日志（决定性证据）

```text
colour watermark skip seq=2076 ack=2045 (ahead=31, limit 30)   ← G1 正确拦截
colour watermark skip seq=2077 ack=2045 (ahead=32, limit 30)   ← G1 正确拦截
stale colour ACK   seq=2078 ack=2045 (ahead=33 > ring 32) - ACK ignored, publishing
stale colour ACK   seq=2079 ack=2045 (ahead=34 > ring 32) - ACK ignored, publishing
```

同一份日志里：`stale colour ACK` **215 次**、`colour watermark skip` **113 次**、
`ring full - reclaimed SAFE slot` **39 次**。

### 1.4 结构缺陷

> **`ahead > ring` 无法区分"消费者卡住了"和"消费者重启过"。**

- 这个逃生口当初是为"消费者重启后 `colour_seq` 远高于新 producer 的 frame id"加的
  （代码注释原话）。那个场景里 `ack` 属于**上一个会话**。
- 但"消费者被封在 `Present()` 里 2 秒"时，`ahead` 也会超过 ring —— 于是闸门在
  **它最该工作的时刻自我关闭**，producer 继续发布，环被覆盖，消费者手里那帧的
  发布被踩掉 → `find_exact` 找不到（`mgpu_pair_core.h`：12 位 seq + ms12 校验）
  → `pair_miss` → A1「跳帧→reset」→ 历史被反复清空 → `F_xn` 从 4 掉到 2.5
  → 输出个位数、画面错位。

**根因一句话**：管线没有"这帧我正在用，谁也不许覆盖"的**租约**；只有两个
"到点就放行"的闸门。只要消费者停一下，两个闸门都会过期。

### 1.5 修法（设计层，不是阈值）

1. **用存活信号替代幅度启发式**。G2 已经有正确做法（`producer.cpp:5048-5049`）：
   `df_session` 匹配 + `df_heartbeat_qpc_ms` 500 ms 内 → 才认这条 credit。
   把同一判据用到 G1：
   ```cpp
   // 发布水位：消费者活着 → 硬拦；只有"会话不匹配 / 心跳过期"才放行
   const bool consumer_alive = (c->df_session != 0 && c->df_session == c->consumer_session
                                && c->df_heartbeat_qpc_ms != 0
                                && GetTickCount64() < c->df_heartbeat_qpc_ms + 500);
   if (consumer_alive && f->seq > ack + limit) { ++g_wm_blocks; return; }   // 不发布
   if (!consumer_alive && ahead > ring_slots()) { /* 原来的重启逃生口 */ }
   ```
   **关键区别**：现在"卡住"和"重启"由会话/心跳区分，而不是由 `ahead` 大小猜。
2. **统一真值**：`colour_seq`（已配对）和 `presented_seq`（已上屏）是两个量。
   G1 用前者、G2 用后者，于是出现"G2 认为没积压（43% 等待）、G2 的消费者侧
   `pending=139`"的分裂。建议 G2 也以 `colour_seq` 为准（或至少把两者都记进
   `P4_` 账本，让分裂可见）。
3. **新增两个计数器**（否则下次还是只能从日志猜）：
   `P4_wm_block_per1k`（水位硬拦次数）、`P4_stale_ack_per1k`（逃生口触发次数）。
   判据：长跑里 `stale_ack` 必须为 0。

### 1.6 残余风险

硬拦之后，如果消费者**真的**永远不 ACK（例如崩溃但进程还在、心跳还在发），
producer 会被永久阻塞 → 游戏卡死。所以第 1 条必须配"心跳由消费者在**自己的主循环**
里更新"，并且生产者侧再加一条**比心跳更长的兜底**（例如 3 s 无 ACK 且 heartbeat
也在 3 s 前 → 判定异常，强制 reset 会话而不是继续发布）。

---

## 2. P2（迟滞）：credit 是"控制器"，但它应该只是"防溢出阀"

### 2.1 数据

| 组 | 渲染 fps | credit 目标 | Present 阻塞 | 占帧时间 |
|---|---|---|---|---|
| `df_12` 无 presenter | 40.0 | — | 0 | **0%** |
| `df_13` | 24.3 | 40 | 244 µs | 1% |
| `df_16` | 30.0 | 30 | 7.3 ms | 22% |
| `df_09` | 60.0 | 60 | 4.4 ms | 26% |
| `df_18` k=3 | 39.7 | 40 | **12.5 ms** | **49%** |

### 2.2 结构缺陷

credit 的判据是"**绝对队列深度** `pending > target(2)` → 等到 `pending ≤ 2`"。
当渲染速率≈目标时，队列就在 1–2 之间抖，于是**几乎每帧都等一次**。
它把"速率差 3.6%"翻译成了"49% 的帧时间在等待"。

**这不是调 target 能解决的**（target=1 会 coast，target=3 会让单帧延迟更大）。
根子是：**credit 用"队列深度"当控制量，而真正要控的是"producer 不该超前的量"。**

### 2.3 修法（**机制已存在，只需让 credit 让位**）

`140_frame.inc:255` 的 `slot_gate_drop()` 就是"按余量丢帧"：

```cpp
const double q = target / f_in;            // 目标 / 实测；q<1 表示超供
if (q > 0.98) { g_slot_credit = 1.0; return false; }   // 2% 以内不丢（死区）
g_slot_credit += q;                        // 漏桶：把丢帧摊开，避免成串
return (g_slot_credit < 1.0);              // 该丢就丢这一帧
```

在 `df_18` 的场景里（free 41.5 / 目标 40）：若 credit 不介入，`q = 40/41.5 = 0.964 < 0.98`
→ **正好落在这套机制的工作区**，丢 3.6%、输出仍是 120 Hz。

所以 P2 不需要新算法，只需要**让 credit 不再兼任"控制器"**：

```text
credit 的 target 从 2 提到 ring-2（=30）：只有真要覆盖了才拦
slot_gate_drop 保持默认开启（它负责把 3.6% 的余量摊掉）
```

- 代价从"49% 的帧时间"变成"3.6% 的丢帧"（`I_arr_drops` 可测）。
- 这也是 P1 的根因消失的地方：**只有环真要满时才拦，而且拦的方式是 producer 根本
  不发布**（而不是发布了再覆盖）。

> 与 2026-11-28 选的解释 A 的关系：A（"用 credit 限帧、不用外部限帧器"）仍然成立，
> 只是 credit 从"每帧都管"改成"只在要溢出时管"；限帧职责由 `slot_gate_drop`
> 接管 —— 它本来就在做这件事，只是一直被 credit 抢先做了。
>
> **可用 `--no-slot-gate` 做 A/B**：如果丢掉 credit 后画面变差，说明漏桶的相位需要调
> （`q > 0.98` 的死区、`g_slot_credit` 上限 2.0）。

---

## 3. P3（k 震荡）：两个速率估计器打架

### 3.1 事实

`df_18`：`probe free = 39.9–44.4`，`k_free = ceil(120/41.5) = 3`；
但控制器在 7/8 的决策拍上用**被 credit 塑形过的中位数**（25/27 ms → 40/37 fps），
`37.04×3 = 111.1 < 114`（`C×0.95`）→ 升 k → 下一拍探针又拉回 3。**15 次 / 180 s**。

### 3.2 结构缺陷

同一个量（输入速率）有两个估计器，语义不同却混用：

| 估计器 | 语义 | 被谁污染 |
|---|---|---|
| `game_median_ms()` | 消费者**接受过的**帧间隔 | 被 credit 塑形；1 ms 量化（±7.5%） |
| `probe_f_free` | 放开 credit 后的**真实**发布速率 | 只在 350 ms 窗口内有效 |

控制器把两者当作可互换的"f"，于是"我们自己的回压"被当成"游戏慢"。

### 3.3 修法（设计层：**单一真值 + 纯函数决策**）

```text
f_truth = probe_f_free（最近一次探针，8 s 内有效）
         ；无探针时才退回 median（并在日志标记 estimated）

k = clamp(ceil(C / f_truth), 2, kmax)          ← 纯算术，无死区
再叠加两条硬约束：
  A11 成本：c_out * k + present ≤ 0.95 × tick(k)
  驻留：k 变化后 3 s 内不再改
滞回只加在 f_truth 上（例如 f 变化 >8% 才重算），不要加在 k 上。
```

这样 `f_truth` 抖 1% 不会改 k；`f_truth` 真变了 k 会**一次到位**（而不是 3↔4 来回）。

---

## 4. 三件事的共同点

| 问题 | 现状 | 本质 |
|---|---|---|
| P1 | 两个水位 + 幅度启发式 + 双超时 | **没有租约**，"谁在用这帧"不可表达 |
| P2 | credit 用队列深度当控制量 | **控制量选错**，把速率差放大成延迟 |
| P3 | 两个速率估计器混用 | **真值不唯一**，把自己的动作当成外部输入 |

三者都是"**同一个物理量有两份表示，且没有权威**"：队列进度（colour_seq / presented_seq）、
速率（median / probe）、帧归属（frame_id / 覆盖规则）。工程上收敛成一条：
**每一类状态只留一个权威来源，其余都是派生量，并且派生量不得参与控制。**

---

## 5. 实施状态（**2026-11-28 03:17 已全部落地并部署**）

| 步 | 状态 | 改动位置 | 验证判据 |
|---|---|---|---|
| **1（P1）** | ✅ 已实现 | `producer.cpp` 水位段：`df_session`+`df_heartbeat_qpc_ms`（500 ms）+ 3 s 宽限；日志改成 `watermark HOLD`；新增 `C6_wm_blocks` / `C7_stale_acks` | 长跑 10 min `C7_stale_acks = 0`（旧版 215 次）、`pair_miss < 10/1k` |
| **2（P2）** | ✅ 已实现 | `producer.cpp` credit：深度阈值 → **速率令牌桶**（按 `C/k` 累积，允许 1 帧突发，上限 2 token）；首次日志变成 `Present credit active (rate-paced: …)`；新增 `C8_pace_waits` | `df_18`：`C1_wait_us_avg` 从 13268 µs 降到 **<1 ms**，输出仍 ≥119 Hz |
| **3（P3）** | ✅ 已实现 | `160_main.inc` 控制器：探针 8 s 内直接用 `k=clamp(ceil(C/free))`（含 A11 成本守卫）；中位数分支仅兜底，死区 `0.95→0.90`；反回压守卫 `1.05→0.98` | `df_18` / `df_09`：`K_k_switches = 0`（旧版 15 / 4） |
| 4 | 未做 | 把 `colour_seq` 与 `presented_seq` 的差记进账本 | 下一轮 |

**二进制**（`dynamic_frame/build/`，已 `deploy_cp2077.sh` 部署到 E:）：

```text
df_test\dynamic_frame.exe     37500e7a a1077dd6 2e486841 f77c1905   （旧 7b9331c7…）
xess_mfg_producer.dll         2ceeb814 96d5988c d4fff8e9 7db080bc   （旧 8463c080…）
fakerFG.dll                   27b08e7f …（未重编译，与已部署一致）
脚本                          23 个（未改动，仅重新拷入 CRLF）
备份                          df_test\backup_20261128_031710\
```

### 5.1 重跑时的三个"新数字"要盯

| 新字段 / 新日志 | 出现位置 | 期望 |
|---|---|---|
| `C6_wm_blocks` | `Cyberpunk2077_metrics.jsonl`（producer） | 消费者卡顿时**增长**（旧版这里会变成 0 并伴随 `stale ACK`） |
| `C7_stale_acks` | 同上 | **0**（旧版 10 min 里 215） |
| `C8_pace_waits` | 同上 | 约等于"超供帧数"（`df_18` 场景 ≈ 输入帧的 3.6%） |
| `watermark HOLD … consumer alive` | producer 日志 | 只在真正积压时出现 |
| `Present credit active (rate-paced: 40.00 Hz = C/k …)` | producer 日志（每个会话一次） | 速率被正确取成 `C/k` |

### 5.2 已知的行为变化（不是 bug）

- `--df-queue N` **不再影响 producer 的节流**（那是命令行的"低延迟档"）。它仍然决定
  consumer 的 ready 队列深度与 `K_queue_target`；producer 的节奏现在由 `C/k` 决定。
- credit 超时（`df_bp_timeout`）的语义变成"令牌等不到"，不再是"队列等不到"。
- 启动阶段（`df_k` 还没写）credit 退回**按深度**节流，几秒后自动切到速率模式。

## 6. 回归与二次修复（2026-11-28 03:20 的 `df_09`）

### 6.1 症状

```text
run.json 里 --df-presenter 在          presenter: fixed tick 25.000 ms  已起
df cap: provider max=4x ... kmax=4x    控制器跑过一次
但：df credit: ... k=0                  ← 每窗都是 0
    整轮没有一条 "df C-target:"         ← 一次都没决策
    K_k_switches = 0
    F_xn = 1.0 ~ 1.35（应 3.0）         ← 几乎不插帧
    out: presents=40 expected=120       ← 输出 ~40 fps
    gaprst 一路涨到 594                 ← 每帧都被标成 reset
```

### 6.2 根因：**我自己引入的循环依赖**

```text
credit 要 `df_k` 才能算速率          ← df_k 由控制器写
控制器在 `pending > queue+2` 时 return  ← pending 正是 credit 该管住的量
```

只跑 `df_09` 就必然触发：启动时 pending 一涨到 10，控制器永不决策 →
`df_k` 恒 0 → credit 直接 `return`（我写的"控制器还没选"分支）→ **生产者完全不受控** →
P1 的硬水位把 60 fps 输入里多出的 1/3 帧逐个判为 gap → 每个 publication 带 reset →
XeFG 在 reset 帧上不插帧 → `F_xn=1.0`、输出 40 fps。

**这也说明 P1 的硬拦只有在"生产者已经被节流"时才安全** —— 否则它会把"速率不匹配"
翻译成"每一帧都丢"，比旧版的静默覆盖更糟。

### 6.3 修复（两处）

| 位置 | 改动 |
|---|---|
| `160_main.inc` 控制器的积压闸门 | `pending > queue+2` → **`queue+12`**（只在异常积压时推迟决策）；并加一行诊断 `df C-target: no decision yet (pending=…)`，让"控制器从未决策"一眼可见 |
| `producer.cpp` credit 的启动分支 | `df_k` 未就绪时**退回按深度节流**（`queue_target`，上限 4，最多自旋 32 ms），而不是直接 `return` |

修完之后：启动阶段 credit 仍按深度把 pending 压到 ≤2 → 控制器第一拍就能决策 →
`df_k=3` → credit 切到速率令牌桶 → 水位不再触发 → `F_xn` 回到 3。

### 6.4 新二进制

```text
df_test\dynamic_frame.exe   5d535d5d 27d98e34 159d95f0 24d14b72
xess_mfg_producer.dll       7c64b33f 04395a99 839f7234 9bac300f
```

**教训（写进流程）**：凡是"新增一个需要 A 才能算、而 A 又由 B 决定"的依赖，
必须同时给出 A 未就绪时的降级路径，并且把"从未进入稳态"做成一条日志。
这次如果不是 `k=0` 恰好印在每窗的 credit 行里，表面症状只有"输出 40 fps"。


## 7. 03:25 `df_09` 验证结果（修复后第一次真机）

### 7.1 结论：**P1 / P2 通过，稳态完美**

```text
k=2  137 窗 / 5480 批   hold2 = 100.0%（单值）  alt 0.0  coast 0  gap 0   8.42 ms/批  → 120.0 Hz
k=3   21 窗 /  837 批   hold3 = 96.9%           alt 43/1k  gap 6.86/1k   2.58 ms/批  （启动阶段）
分析器：PASS / PASS
```

| 指标 | 修复前（03:20） | 现在（03:25） |
|---|---|---|
| `F_xn` | 1.00 – 1.35 | **2.00 / 3.00 精确** |
| `out: presents/expected` | 40 / 120 | **80 / 80** |
| `C7_stale_acks` | 215 | **0** |
| `C1_wait_us_avg` | 13 268 µs（帧时间 47%） | **0.9 – 2.1 ms（5–12%）** |
| `C8_pace_waits` | — | 1345（速率节流在工作） |
| `C6_wm_blocks` | — | 游戏里 0；**结束/暂停时 199**（消费者仍活着 → 正确硬拦，不再覆盖环） |

生产端日志确认：`df: Present credit active (rate-paced: 40.00 Hz = C/k, tick 25.00 ms, pending=4)`，
收尾时 `watermark HOLD seq=9015 ack=8998 (ahead=17, limit 14, **consumer alive**)` —— 旧版这里是
`stale colour ACK … publishing`。

### 7.2 还剩的一个瞬态缺陷（已再修）

```text
1485: df C-target: f=34.48 median=29.00 -> k=4 (was 3)   ← 用被回压塑形的中位数升档（错）
1486: df probe: releasing backpressure ... (k=3)          ← 探针在这之后才开始
1499: df probe: window closed, free=61.09
1626: df C-target: f=29.41 median=34.00 -> k=2 (was 4)   ← 一步从 4 跳到 2
```

根因：**探针周期 8 s 与"新鲜期 8 s"相等**，决策常落在下次探针前几百毫秒 → 退回中位数分支。
三处收口（已编译部署，`75218fe6…`）：

1. 新鲜期 8 s → **12 s**（一个完整周期 + 余量）；
2. 中位数分支**永远不许升 k**（`pinned >= 3` 表示 credit 正在压队列，`f_est` 是我们自己的形状）；
3. k 变化限制为 **±1/次决策**（DF-INV-6），不再 4 → 2 一步跳。

### 7.3 测量口径的坑（重要）

`CYBERPUNK2077_mfg_producer.log` 是**跨会话追加**的：本次收集到的副本 2.2 MB、含 **75 个
会话横幅**（第一行是 2026-11-23）。所以 `grep -c "stale colour ACK"` 得到 217 条**几乎全是
历史**，与本次无关 —— 本次的权威值是 `C7_stale_acks = 0`。

> **以后分析 producer 侧只看 jsonl 里的 `C*` 计数器**（每进程从 0 开始），日志只用来
> 看"某一行有没有出现过"。或者给 `df__run` 加"记录起始偏移、只拷增量"。

