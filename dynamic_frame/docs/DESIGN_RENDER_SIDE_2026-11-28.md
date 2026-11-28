# 渲染卡侧数据：把闭环从"自观测"打开（2026-11-28 设计）

> 起因：决策算法里**没有任何渲染卡侧的真实数据**。所有"渲染侧速率"都是从
> *被我们自己节流之后的间隔* 推出来的（`g_game_in_ema`、`game_median_ms`、以及
> 每 8 s 一次、350 ms 的 `--df-probe`）。这是一个**闭环观察自己**的结构：
> 我们把游戏压到 `C/k`，再拿压出来的间隔当"游戏的速率"。

---

## 1. 现在有什么、缺什么

| 量 | 来源 | 问题 |
|---|---|---|
| `I_game_ms` = `g_game_in_ema` | 消费者**接受过**的输入帧间隔 | 被 credit 塑形；1 ms 量化（25/27 ms → 40/37 fps） |
| `game_median_ms()` | 同上，16 样本中位数 | 同上，且是"我们允许的节奏" |
| `probe_f_free` | 每 8 s 放开 credit 350 ms 实测 | 1/23 的占空比；**放开本身会制造 gap**（11-28 实测 17 gaps/1k） |
| `--producer-luid` | 渲染卡 LUID（已有 `g_producer_luid`） | **只用来选卡，没用来取数据** |
| `DedicatedVideoMemory` | 适配器描述（静态） | 只是容量，不是用量 |
| `GetDeviceRemovedReason` | XeFG 后端（报错用） | 只在失败时读 |

**没有**：GPU 利用率、显存用量/预算、每帧 GPU 成本、引擎占用（3D/Copy）、TDR 计数。

## 2. 用户举的例子，写成公式

设渲染卡每**输入帧**的 GPU 成本为 `c_in`（ms），我们把它钉在 `f_t = C/k`。

```text
GPU 利用率        L = f_t × c_in              （0..1，时间占比）
每帧成本          c_in = L / f_t
渲染卡容量        f_cap = 1 / c_in = f_t / L
```

例子：`L = 60%`、`f_t = 60 fps` → `c_in = 10 ms` → `f_cap = 100 fps`。

**这条式子的关键性质**：`f_t` 是我们自己设的（精确已知），`L` 与我们的节流无关，
所以 `f_cap` 可以在**credit 全程不放开**的情况下连续得到。

### 2.1 用它替换 probe 的收益

| | probe（现在） | `f_t / L`（提议） |
|---|---|---|
| 占空比 | 350 ms / 8 s ≈ 4% | 连续 |
| 采样间隔 | 8 s（期间场景可能已变） | ~1 s |
| 扰动 | 放开 credit → 出版跳号 → gap/reset | 无 |
| 依赖 | `pending`/`pinned` 满足条件才会触发 | 无 |

**probe 可以退化成"校准"**（每 30 s 用一次，验证 `f_t/L` 没漂），不再是唯一真值。

## 3. 具体采集什么（都在**消费者**进程里做，不动注入的 producer）

> **状态（2026-11-28 04:15 第二轮）：已实现并部署**（`df_test\dynamic_frame.exe` = `02fabc2b…`）。
> 落点：新模块 `modules/013_render_side.inc`，在 `140_frame.inc` 的每批次采样块调
> `rs_tick()`、在窗口落盘前调 `dm_emit_render_side()`。**没有动任何控制律。**
>
> **第一轮（03:45 的 `6d388135…`）真机暴露的三个问题，本轮已修**：
>
> | 症状 | 原因 | 修法 |
> |---|---|---|
> | `R12_rs_samples = 0`，日志无 `PDH ... opened` | `g_game_pid == 0` 时**永久 latch** 了 `g_rs_tried`；且失败路径不打日志 | pid 为 0 时不 latch；`PdhOpenQuery`/`Add` 每条失败都打 `0x%08lX`；英文名失败再退回本地化名 |
> | `R3_vram_used_mb = 0`（budget 却正常） | `QueryVideoMemoryInfo` 报的是**本进程**用量 —— 消费者在渲染卡上不分配 | 显存改用 PDH `GPU Process Memory(*)\Local Usage`（按 pid）；DXGI 只取 Budget |
> | 可能漏掉 3D 队列 | 部分驱动把 3D 叫 `engtype_High Priority 3D` | 两种引擎名都匹配 |
>
> 独立探针（`C:\temp\rsprobe\rs2.cpp`，同一套 PDH 调用）已验证：三个计数器都能加、
> `3D=0.4%`、`Copy=0.0%`、`VRAM local=820 MB / nonlocal=184 MB`（拿 dwm 的 pid 当替身）。
>
> **第三轮（04:07 的 `02fabc2b…`）仍然是 `R12_rs_samples=0`，但这次日志里既没有
> `PDH opened` 也没有 `add ... failed`** —— 只剩一条静默返回：`g_game_pid == 0`。
> 查代码发现：`g_game_pid` **只有 `--pid N` 会写**，走 `--game Cyberpunk2077.exe`
> 的路径从来没回填过它（`find_game_window()` 内部算出了 pid 却没保存）。
> 这就是两轮 R 组全空的真正根因。修法（`160_main.inc` 拿到窗口后）：
>
> ```cpp
> if (g_game_pid == 0) {
>     DWORD wpid = 0;
>     GetWindowThreadProcessId(game_wnd, &wpid);
>     if (wpid != 0) { g_game_pid = wpid; logf_("[lock] game pid %lu (adopted ...)"); }
> }
> ```
>
> 新二进制 `9884b59f…`。下次日志里应看到 `game pid <n> (adopted from the window...)`
> 紧随其后就是 `render side: PDH opened (pid=<n>, pid+luid; vram=on)`。
>
> 启动日志应出现：`render side: PDH opened (pid=…, pid+luid; vram=on)`（或 add 失败的状态码）、
> `render side: budget from '<卡名>' (--producer-luid)`、`render side: NVML attached`。
> 验收：`windows.jsonl` 里 `R12_rs_samples > 0`，且 `R1_gpu_3d_p25` 与任务管理器一致。

### 3.1 消费卡与进程自身（2026-11-28 04:50 追加）

`P_throttle_ms` 的定义是"等**消费卡** GPU 做完上一帧"。`df_16` 的故障（t=362 s 一次
`P_throttle=111 ms`、`P_present=932 ms`）全部落在这一侧，而 R 组此前只测渲染卡，所以补上：

| 字段 | 含义 | 来源 |
|---|---|---|
| `R20_cons_3d_p50/p95/max` | **我们进程**在消费卡上的 3D 引擎占用 | PDH `GPU Engine`，过滤 `pid_<我们的>` + 消费卡 LUID |
| `R21_cons_copy_max` | 我们进程的 Copy 引擎占用 | 同上 |
| `R22_cons_vram_used_mb` | 我们进程在消费卡上的显存 | PDH `GPU Process Memory(*)\Local Usage` |
| `R23_cons_vram_budget_mb` | 消费卡的预算 | `IDXGIAdapter3::QueryVideoMemoryInfo` |
| `R24_cons_vram_nonlocal_mb` | 回落到系统内存的部分（**换页**） | `GPU Process Memory(*)\Non Local Usage` |
| `R25_cons_samples` | 采样数 | 计数 |
| `R26_ws_mb` / `R27_private_mb` | 我们进程的 working set / 私有 commit | `K32GetProcessMemoryInfo` |
| `R28_handles` / `R29_gdi` / `R30_user` | 句柄数 / GDI / USER 对象 | `GetProcessHandleCount` / `GetGuiResources` |

**泄漏检查**：`analyze_windows.py` 末尾新增 `== 泄漏检查 ==` 段（首 1/3 vs 末 1/3 中位数），
覆盖两张卡的显存、nonlocal、RSS/commit/句柄、环 slot age、pending。

`df_16`（04:33，400 s）的结论：**渲染卡 VRAM 6456→6392（平）、nonlocal 784（平）、
slot age 15（平）、pending 2→3** —— 渲染卡侧**没有泄漏迹象**。消费卡与进程自身当时没测，
这两个现在补上了。

代码抽查：热路径里唯一每批创建的内核对象是 `wait_slot()` 的 `CreateEventW`，
它在同函数内 `CloseHandle`，**不是泄漏**（代价是每批 ~1–2 µs）。

| 组 | 字段 | API | 成本 |
|---|---|---|---|
| **R1** | `R1_gpu_3d_pct`（本游戏 pid × 渲染卡 LUID 的 3D 引擎利用率） | PDH：`\GPU Engine(pid_<pid>_luid_<hi>_<lo>_phys_<n>_eng_<m>_engtype_3D)\Utilization Percentage` | 4 次 `PdhCollectQueryData`/s，~10 µs |
| **R2** | `R2_vram_used_mb` / `R3_vram_budget_mb` | `IDXGIAdapter3::QueryVideoMemoryInfo(MemorySegmentGroup::Local)` | ~1 µs |
| **R4** | `R4_nonlocal_used_mb`（回落到内存的部分 = 正在换页） | 同上，`NonLocal` | 同上 |
| **R5** | `R5_c_in_ms` = `L / f_t` | 派生 | 0 |
| **R6** | `R6_f_cap` = `f_t / L` | 派生（`L < 0.05` 时不报） | 0 |
| **R7** | `R7_devremoved`（0 = 正常） | `ID3D12Device::GetDeviceRemovedReason`（消费者自己的设备已够用；渲染卡的由 XeFG 报） | 0 |
| **R8** | `R8_busy_engines`（"3D"/"Copy"/"VideoDecode" 里谁最忙） | PDH 枚举该 pid 的 engine 实例 | 初始化一次 |

已有条件：`g_game_pid`（`010_platform.inc:150`）、`g_producer_luid`（`020_state_overlay.inc:348`）
都已经在消费者里，PDH 实例名可以直接拼出来。

## 4. 必须写在文档里的三个限制（否则会误用）

1. **CPU 受限时 `f_t/L` 会高估容量**。游戏被 CPU 卡住时 GPU 不忙，`L` 低而 `f_t` 也低，
   相除得到"容量很大"的假象。
   **判别**：credit 空闲（`pending ≤ 1`，`C8_pace_waits` 不涨）且 `L < 70%` → 不是 GPU 受限，
   `f_cap` 记为"≥ f_t"而不是"= f_t/L"。（当前 `K_pending` 与 `C8_pace_waits` 已能判。）
2. **线性假设**：`c_in` 对"同一分辨率/画质"近似常数；换场景/换设置会变。
   用 1 s 中位数，并对 `f_cap` 做 8 s 滑动中位数（和 probe 的节奏对齐）。
3. **PDH 的语义**：Task Manager 的"GPU 60%"是**最忙引擎**在该采样窗口内的时间占比，
   不是"算力利用率"，也不含显存带宽。它够用来做 `L`，但不要当成"性能余量百分比"；
   真正的余量判断要 `L` 与 **P1 的 Present 时长**一起看。

## 5. 拿到数据后，每个算法能改什么

| 算法 | 现在 | 有了 R 组之后 |
|---|---|---|
| **P3 `k` 选择** | `k = ceil(C / probe_free)`，probe 每 8 s | `k = ceil(C / f_cap)`，连续；probe 只做校准；**probe 窗口可以取消 → 消掉它制造的 gap** |
| **P2 credit vs 丢弃** | 不知道真实余量，只能按"pending 深度" | 余量比 `f_cap / (C/k)` 直接可算：>1.25 用 credit，<1.10 用丢弃 |
| **P1 长跑崩溃** | 只能事后看 `pair_miss` | `R2/R3` 接近预算 + `L > 95%` + `P_present` 异常 → **提前降 k 或暂停插帧**，不等 Present 阻塞 2 s |
| **"上限帧数" C（G1）** | 硬编码 = 面板刷新率 | `C_max = min(panel, 1000 / c_out)`，且 `C ≤ k × f_cap` → **C 变成可计算的量** |
| **成本模型（双卡）** | 只有消费卡 `P_total` | 两侧都有：`c_in`（渲染）与 `c_out`（消费）→ 可做 Pareto，回答"这张卡该给多少负载" |
| **验收/归因** | 只能说"这个场景只能 X fps" | 能说"渲染卡在 96%、消费卡 45%，所以 C 只能 120 而 k 必须 2" |

### 5.1 用它回看已有数据（离线可算的部分）

`df_18`（无限帧）里 `f_t = 39.7 fps`（被 credit 钉住），probe 给 `free ≈ 41.5`。
若按 `f_cap = f_t/L` 反推，当时 `L ≈ 39.7/41.5 = 95.7%` —— 也就是**渲染卡已经接近满载**，
"余量利用率 96%"那个结论其实等价于"L=96%"。有了 R 组就是直接测出来，而不是靠 probe 除法。

## 6. 落地顺序（每步都可独立验证）

| 步 | 内容 | 判据 | 风险 |
|---|---|---|---|
| **1** | **只测不用**：加 R 组，与 `probe_free` 同窗口打印，控制器仍用 probe | `‖f_cap − probe_free‖ / probe_free < 10%` 且 `L` 与肉眼 GPU 占用一致 | 低（零控制影响） |
| 2 | probe 降级为校准（30 s 一次），`k` 改用 `f_cap` 的 8 s 中位数 | `K_k_switches = 0`，且 probe 取消后 `P4_gap_per1k` 进一步下降 | 中（要处理 CPU 受限判据） |
| 3 | P1 预判：`R2/R3 > 0.9` 或 `L > 0.95` 时降 k / 暂停插帧 | 10 min 长跑不再出现 `P_present > 3×tick` | 中 |
| 4 | `C` 可变（G1）：用 `c_out` 与 `f_cap` 算 `C_max` | 目标模式下 `C` 能稳定在 120，成本高的场景自动降到 100/80 | 高（改变输出率，需要单独验证） |

**第 1 步不改任何控制律**，只增加观测；它同时是对"`f_t/L` 模型"的验证 —— 如果和 probe
对不上，说明线性假设或 CPU 受限在其中起作用，先解决模型再谈控制。

---

## 7. 与现有指标的对齐（本节是"先写完模型"的重点）

现有指标定义在 `docs/design/FG_OUTPUT_METRICS.md`。渲染侧数据进去之后，**三个现有指标
的含义会变**，另有两条新增。

### 7.1 M15（速率三方一致性）→ 四方

现在：

```text
M15: intent(TargetFrameRate) / f_est(16 样本中位数) / probe_free
判据: 回压稳态下 f_est ≈ C/k；probe 是唯一自由速率
```

问题：`f_est` 与 `probe_free` 都是"速率"，量纲相同但**语义不同**（前者是我们塑形的，
后者是放开的），所以"三方一致"其实一直不一致，判据只能写成 `f_est ≈ C/k`（自证）。

接 R 组后：

| 估计 | 语义 | 是否受我们影响 |
|---|---|---|
| `intent` | 游戏声明的目标帧率 | 否 |
| `f_est` = 1000/median | 我们**允许**的节奏 | **是（credit）** |
| `probe_free` | 放开 credit 350 ms 的实测 | 否（但会扰动） |
| **`f_cap` = f_t / L** | 由 GPU 利用率反推的**容量** | 否 |

```text
M15（新）: 四个估计的一致性
判据 ①: |f_cap − probe_free| / probe_free < 0.10      ← 模型验证（第 1 步就看这条）
判据 ②: f_est ≈ C/k（credit 在限帧）或 f_est ≈ f_cap（credit 空闲）
判据 ③: intent > 0 时，若 intent < C/k 则记 intent_bound（游戏自己要更低的帧率）
```

判据 ① 就是"`L` 是否可信"的验收：probe 是唯一与节流无关的实测，`f_cap` 必须和它吻合。

### 7.2 M19（预测节奏 vs 实测节奏）→ 因果化

现在（2026-11-28 已改过一次）：

```text
T_out = win_s / 批次数          ← presenter 模式下这就是 tick，s ≡ k 恒等
s = m · T_out / V               → 预测 hold 直方图 {⌊s⌋:1−frac, ⌈s⌉:frac}
判据: 主导桶一致 + 最大桶偏差 ≤5 pp → PASS；主导桶一致但比例偏 → JITTER
```

**它的根本弱点**：`T_out` 是被观测出来的，所以 `s ≡ k` 是恒等式 —— 模型只能判"外溢"，
判不了"能不能撑住"。

有了 `c_in` 之后，M19 可以**从容量出发预测**，而不是从观测反推：

```text
目标批间距（vb）        s_tgt = m · (1000/C) · k / V = m · k      （= k·m，恒等）
渲染卡每批所需时间(ms)  c_batch = m · c_in
可持续判据              L = c_batch / (m · 1000/(C/k)) = c_in · (C/k) / 1000
                        L ≤ 1                            → 能撑住，s_pred = s_tgt
                        L > 1                            → 撑不住，s_pred = m · c_in / V
```

**于是 M19 变成一条因果预测 + 一次"该做什么"的判定：**

| 情形 | `s_pred` | 含义 | 该做什么 |
|---|---|---|---|
| `c_in ≤ 1000/(C/k)`（L≤1） | `s_pred = k·m` | 渲染卡撑得住目标输入率 | 维持 k；实测若偏离 → JITTER（相位/抖动） |
| `c_in > 1000/(C/k)`（L>1） | `s_pred = m·c_in/V` | **撑不住**，间距会被渲染卡拉长 | **要么升 k（降低输入需求），要么降 C（G1）**；此时 `s_pred ≠ k` 是**预期行为**，不是故障 |

这条把三种过去混在一起的现象**分开了**：

1. `s_pred = k·m` 且实测一致 → 真实稳态；
2. `s_pred = k·m` 但实测外溢 → 抖动/相位（Q3），模型没错；
3. `s_pred > k·m` → **渲染卡容量不足**，这是过去被误判成"JITTER 或 FAIL"的一类，
   现在有明确归因，并且直接给出动作（升 k 或降 C）。

> 换句话说：**M19 从"我预测的和我测到的一样吗"变成"这张卡能不能撑住我要的节奏"。**
> 前者的答案在 presenter 模式下永远是"一样"（恒等）；后者才是决策需要的。

### 7.3 M18（成本利用率）→ 双侧对称

现在只有消费侧：

```text
M18: g_ms_total / (k·V) < 85%       ← 消费卡，用来禁止升 k
```

补上渲染侧的同构量：

```text
M18r: L = c_in · (C/k) / 1000 < 85%   ← 渲染卡，用来禁止**升输入率**
```

两者合起来才是"平衡双卡"的可判定形式：

```text
给 C，找最大的 C 使：  L_render(C,k) ≤ 0.85  ∧  L_consumer(C,k) ≤ 0.85  ∧  C ≤ panel
```

### 7.4 新增两条

| # | 指标 | 公式 / 来源 | 判据 |
|---|---|---|---|
| **M23** | 渲染卡容量与单帧成本 | `c_in = L / f_t`（1 s 中位）、`f_cap = f_t / L` | `|f_cap − probe_free|/probe_free < 0.10`；`c_in` 在固定场景下 ±5% |
| **M24** | 双侧负载平衡 | `L_render`（3D 引擎）、`L_consumer` = `P_total/(k·V)` | 两者都 ≤0.85；差 >0.3 说明一侧被浪费 |

M24 就是用户那句"尽可能平衡双卡的能力"的量化定义。

### 7.5 第一次真实测量（2026-11-28 04:12，`df_09`，k=3 / 输入 40 fps）

R 组终于通了（`game pid 20332 (adopted from the window)` → `PDH opened (pid=20332, pid+luid; vram=on)`）：

| 字段 | 值 | 含义 |
|---|---|---|
| `R1_gpu_3d_p25` | **0.345**（p50 0.350） | 3D 引擎占用 35% |
| `R2_gpu_copy_max` | 0.109–0.151 | **Copy 引擎 11–15% = 我们跨卡拷贝在渲染卡上的开销** |
| `R3_vram_used_mb` / `R4` | 6392 / 11316 | 游戏显存 6.4 GB / 预算 11.3 GB |
| `R5_vram_nonlocal_mb` | **789 MB（全程恒定）** | 有 0.8 GB 落在系统内存里（不是增长型，但要盯） |
| `R6_c_in_ms` | 8.63 | 每输入帧 GPU 成本 |
| `R7_f_cap_hz` | **115.9** | 由 L 反推的容量 |
| `R9/R10` | 68 °C / 254 W | 渲染卡状态 |

### 7.6 立刻暴露的问题：`f_cap` 与 probe **差 1.99×**

```text
由 L 反推：c_in = 8.63 ms  →  f_cap = 115.9 Hz
probe 实测：c_in = 17.15 ms →  f_cap = 58.3 Hz      （差 1.99×，几乎正好 2）
```

这个 2 倍不是噪声。两个候选解释，能用一条数据判定：

| 假设 | 预测 | 判据字段 |
|---|---|---|
| **A. 3D 工作分散在 `engtype_3D` 与 `engtype_High Priority 3D` 两个实例，max 少算一半** | `L_sum ≈ 2 × L_max ≈ 0.69`，`f_cap_sum ≈ 58`（与 probe 吻合） | `R13_gpu_3d_sum_p25` |
| **B. 这个场景在 58 fps 处是 CPU/引擎受限，GPU 只有 35% 忙** | `L_sum ≈ L_max ≈ 0.35`，且 probe 窗口内 L 也只有 ~0.35–0.5 | `R14_probe_Lmax_p50` |

**为什么必须分清**：若信 A 算出的 115.9，求解器会选 **k=2**（需要 60 ≤ 115.9 成立）；
而 probe 说只有 58.3 —— k=2 会欠供。若 B 成立，则"`f_t/L` 只在 GPU 受限时可用"，
必须退回用 probe 的实测速率。

为此新增（`fe741e34`）：

- `R13_gpu_3d_sum_p25/p50`、`R13_c_in_sum_ms`、`R13_f_cap_sum_hz` —— sum 口径
- `R14_probe_Lmax_p50/p95`、`R14_probe_Lsum_p50/p95`、`R15_probe_samples` —— **只在
  `--df-probe` 放开 credit 的那 350 ms 内**采的 L（控制器通过 `g_df_probe_until_ms` 告知）
- `R11_cpu_bound` 的判据需要修正：它现在是 `L<0.70 且 pending≤1`，而 credit 正常工作时
  `pending` 恒为 2 → 永远报 0。**正确的判据是 R14：probe 窗口内 L 明显 <1 才算 CPU 受限。**

### 7.8 判据已闭合（2026-11-28 04:19，第二次带 sum/probe 字段的 15 s 跑）

```text
R1_gpu_3d_p25       = 0.3428
R13_gpu_3d_sum_p25  = 0.3428      ← 与 max 完全相同 ⇒ 只有 1 个 3D 实例，假设 A 证伪
R14_probe_Lmax_p50  = 0.5073      ← probe 放开 credit 的那 350 ms 里，GPU 只有 51% 忙
probe free          = 58.45 fps
I_game_ms           = 25.03 ms（40 fps，被 credit 钉住）
```

**结论（假设 B 成立）**：

| 量 | 40 fps 时 | 58.45 fps（probe 自由跑）时 |
|---|---|---|
| `c_in`（每帧 GPU 成本） | 8.57 ms | 8.67 ms（**稳定**） |
| GPU 占用 `L` | 34.3% | **50.7%** |
| 若 GPU 是唯一瓶颈，可到 | 116 Hz | 116 Hz |
| 实际能到 | — | **58.45 Hz** |

**所以这个场景是 CPU/引擎受限**：GPU 还有一半空闲，游戏却上不去。因此

```text
f_cap = min( 1/c_in , f_cpu )        ← 1/c_in = 116 Hz（GPU 容量）
                                      f_cpu  = probe 实测（58.45 Hz）
```

`R14_probe_Lmax_p50 < 0.9` 就是"CPU 受限"的判据（`R11_cpu_bound` 原来用
`pending ≤ 1` 是错的 —— credit 正常工作时 `pending` 恒为 2，永远报 0）。

**对控制的影响**：这个场景 C=120 下 k=3（需要 40）成立、k=2（需要 60 > 58.45）不成立
—— 与控制器实际选择一致。若当初信了 `f_t/L` 的 116 Hz 去选 k=2，就会欠供。


### 7.12 顺带得到的一个新数字

`R2_gpu_copy_max = 0.11`：跨卡拷贝在**渲染卡**的 Copy 引擎上占 11%。3D 是 35%，
所以拷贝占"我们自己给渲染卡增加的开销"约 1/3。这是第一次能量化这个数（此前只有字节/秒）。

### 7.13 T1 二次复现（2026-11-28 04:50）：**host 内存泄漏**

带消费卡与进程内存字段（R20–R30）后，泄漏检查直接定位：

| 量 | 首 1/3 | 末 1/3 | max | 判定 |
|---|---|---|---|---|
| 渲染卡 VRAM | 6353 | 6448 | 6510 | 平 |
| 渲染卡 nonlocal | 790 | 790 | 792 | 平 |
| 消费卡 VRAM | 1510 | 1446 | 1511 | 平 |
| 消费卡 nonlocal | 476 | 476 | 481 | 平 |
| **我们 RSS** | 269.5 | **599.0** | 686 | **+330 MB** |
| **我们 commit** | 1314.5 | **1651.0** | 1741 | **+336 MB** |
| 句柄数 | 1060 | 1025 | 1061 | 平 |

```text
稳定段 ≈ 1.56 MB/s ≈ 52 KB/批（k=4，30 批/秒）；启动段 3.3 MB/s
故障起点：t≤191s thr 0.5–1.1 ms（RSS≈490 MB）→ t=203s thr 7.8 → t≥215s thr 17.4（RSS 523→671）
```

**结论**：
1. **两张卡的显存都不漏**，句柄也不漏 —— 排除"GPU 资源/句柄泄漏"。
2. **host 内存（RSS/commit）线性增长 500 MB / 300 s**，这是独立于故障的真 bug
   （10 分钟会话会吃掉 ~1 GB）。
3. **故障起点与 RSS≈500 MB / commit≈1.5 GB 落在同一时刻**，因果尚未证实，但
   "泄漏抬高驱动提交开销 → 同样的 3D 占用下排队延迟从 0.5 ms 涨到 17 ms"是自洽的。

**下一步二分（每项 60 s，泄露率由 `analyze_windows.py` 的泄漏检查直接读）：**

| 假设 | 判别实验 | 预期 |
|---|---|---|
| **A. PDH 采样泄漏**（`PdhGetFormattedCounterArrayW` 4 次/秒 × 574 实例） | **`set DF_EXTRA=--rs-pdh-ms 5000`**（20× 更少调用；开关已加进 013/160，`b2d738a0…`） | 泄漏率从 1.4 MB/s 降到 ~0.07 MB/s；故障点推迟或消失 |
| B. per-batch（每 Present 分配） | `df_09`（k=2，60 批/秒）跑 60 s | 泄漏率翻倍（≈104 KB/批） |
| C. UI unblend / depth 路径 | `DF_EXTRA=--no-ui-unblend` / `--no-depth` 各 60 s | 其中一路归零 |

代码抽查已排除：热路径里唯一每批创建的内核对象（`wait_slot()` 的 `CreateEventW`）
在同函数内 `CloseHandle`；`060_frame_io.inc` 的 8 处 `CreateCommittedResource`
全在 `ensure_*`（创建一次）里；`push_back`/`resize` 在帧路径中为零。


`R2_gpu_copy_max = 0.11`：跨卡拷贝在**渲染卡**的 Copy 引擎上占 11%。3D 是 35%，
所以拷贝占"我们自己给渲染卡增加的开销"约 1/3。这是第一次能量化这个数（此前只有字节/秒）。


---

---

### 7.14 C 组结果（2026-11-28 05:12）：泄漏是**每输出帧**

| 组 | k | 批/秒 | 输出帧/秒 | RSS 增速 | 每批 | 每输出帧 |
|---|---|---|---|---|---|---|
| A `df_20` | 4 | 30 | 120 | 1.51 MB/s | 50.4 KB | **12.6 KB** |
| C `df_22` | 2 | **60.5** | 122 | **1.53 MB/s** | **25.9 KB** | **12.8 KB** |

批数翻倍、每批分配量正好减半 ⇒ **总速率只与输出帧数成正比：≈12.7 KB/帧 × 120 帧/秒 = 1.52 MB/s**。

**已被排除的**：
- PDH 采样（A/B 组，1.51 vs 1.51）
- 我们的 Present 路径（它按批跑，k=4 与 k=2 频次差 2×，泄漏量不变）
- 两张卡的显存、句柄数（全程平）

**剩下的两个候选都在进程内、且都按输出帧计**：
1. `libxess_fg.dll` 1.3.1（每帧插值的内部分配）—— 三份副本 md5 相同 `e5da7e91`，没有可换的版本
2. **AMD UMD 32.0.21045.29003 的每次 flip**（我们用的是 `Present(0, …)`，即不等垂直同步）

二者在我们的设计里恒有 `XeFG 帧数 = k × flip 数`，所以靠改 k/改模式**无法区分**。

**切最后一刀的尝试（失败，记录在案）**：临时改名 `df_test\libxess_fg.dll` 想让 XeFG 不加载、
presenter 出 1X —— **不可行**：`xefg_dyn::Load` 失败时消费者直接 `return 11` 退出
（`160_main.inc:1099`，除非 `--fg-probe`），没有 XeFG 就没有 proxy swapchain，也就没有 presenter。
同样，`--fg warp` 也只是替换插值器、仍走 XeFG 的 swapchain，flip 与帧数依旧同比例。

**因此结论是：在当前设计下无法用运行配置区分 XeFG 内部与 UMD 每次 flip**，
要分离必须做一次代码实验（`SetNumInterpolatedFrames(0)` + presenter 每 vb 出 1X）。
两者的共同点是：**都是第三方代码**（`libxess_fg.dll` 1.3.1 或 AMD UMD 32.0.21045.29003），
我们能改的只有"怎么用"，不是"它内部怎么分配"。

### 7.14.1 现实处置（按成本排序）

| 方案 | 内容 | 代价 |
|---|---|---|
| **A. 会话限长** | 单次 `--run-sec` 不超过 ~240 s（阈值约 500 MB ÷ 1.52 MB/s ≈ 5.5 min，留一半余量） | 无；但长会话测不到 |
| **B. 定期重启 consumer** | 包装脚本每 ~4 min 让 consumer 退出并重启（FG 历史会重置一次，画面抖一下） | 一次 hitch |
| C. 上报厂商 | 给 Intel（libxess_fg）与 AMD（UMD）各一份定量报告：`12.7 KB / 输出帧 @120 fps → +1.52 MB/s`，`Present(0,0)`、`--latency 1`、4K、k∈{2,4} 均复现 | 无（但要等） |
| D. 代码实验分离 | **已实现：`--df-no-interp`**（XeFG 在载但 `SetNumInterpolatedFrames(0)`，presenter 每 vblank 出 1X → flips 120/s、生成帧 0）。脚本 `df_23_leak_nointerp.bat` | 泄漏归零 = XeFG 每帧；仍是 1.5 MB/s = 每次 flip（AMD UMD） |

**顺带解释故障起点为什么漂移**（100 / 203 / 447 s）：泄漏速率是常数，但"500 MB 阈值"
取决于该场景本身已占多少 host 内存（纹理/流式加载），所以到达时间不同。


### 7.16 D 组失败 + 由此排除的两个假设（2026-11-28 05:21）

```text
[lock] --df-no-interp: SetNumInterpolatedFrames(0) -> ERR_INVALID_ARGUMENT (-4)
[lock] C2.1 presenter: fixed tick 8.333 ms (1x, 1.00 vblanks)
metrics: k=[4]  F_xn=4.00  batches 30.7/s  outputs 122.7/s  RSS +175 MB/115 s = 1.53 MB/s
```

**这组无效**：libxess_fg **2x 是下限**（拒绝 0 插值），插值仍是 4x；tick 虽然改成 8.333 ms，
但 ready 队列空时 presenter 是"跳过"而不是 flip，所以 flips 仍是 30/s —— 与 `df_20` 等价，
泄漏率相同是必然的。

**但把 k=4 与 k=2 并列，可以排除两个候选**（关键是三个不同的计数，它们的比值随 k 变化）：

| 计数 | k=4 | k=2 | 若按此计，k=2 的泄漏应为 | 实测 |
|---|---|---|---|---|
| Present 调用（flip） | 30/s | 60/s | **2.00×** | 1.01× ✗ |
| 插值生成帧（k−1 per flip） | 90/s | 60/s | **0.67×** | 1.01× ✗ |
| 交给 swapchain 的图像 | **120/s** | **120/s** | 1.00× | 1.01× ✓ |

⇒ **泄漏按"每张交给 swapchain 的图像"计（12.7 KB）**，不是按 Present 调用、也不是按插值帧。
剩下两条都在这条"每张图"的路径上：

1. **XeFG 每次 emit**（把 k 张图交给 proxy swapchain）
2. **AMD UMD 每次把一张图交给合成器**

而这两者在该 DLL 下无法再分离（2x 是 API 下限，flips 与图像数恒成正比）。

### 7.16.1 由此得到一条可用的推论：**唯一能压低泄漏率的旋钮是输出帧率 C**

```text
leak = 12.7 KB × C           C=120 → 1.52 MB/s ；C=60 → 0.76 MB/s
```

**降低 k 完全无效**（k=4 与 k=2 的泄漏率相同）。所以长会话要么降输出率（与 120 Hz 的目标
冲突），要么按 §7.14.1 的 A/B/C 处置（限长 / 定期重启 / 上报）。


### 7.17 A/B 结果：PDH 不是泄漏源

```text
A  df_20  250 ms 采样：  RSS 196→369 MB / 114 s = 1.51 MB/s = 50.4 KB/批   thr max 2.3 ms
B  df_21 5000 ms 采样：  RSS 197→371 MB / 116 s = 1.51 MB/s = 50.1 KB/批   thr max 1.0 ms
日志确认：A = "PDH opened (…, every 250 ms)"，B = "every 5000 ms"
```

两组**完全一致**，而 PDH 调用次数相差 20 倍 ⇒ 与 `PdhGetFormattedCounterArrayW` 无关。

**泄漏率的两种等价写法**（k=4：30 批/秒 = 120 输出帧/秒）：

```text
50.4 KB × 30 批/s  = 1.51 MB/s   ← 每批
12.6 KB × 120 帧/s = 1.51 MB/s   ← 每输出帧
```

k=4 下无法区分这两者，所以有了 `df_22_leak_k2`（限帧 60 + `--df-quality-cap 2`）：
k=2 时批数翻倍而输出帧数不变 —— 泄漏率翻倍即"每批"，不变即"每输出帧"。

另外注意：A 的 `P_throttle` 中位数 2.27 ms、B 只有 0.95 ms。两组负载相同，差别只有
PDH 采样频率，所以**PDH 的数组格式化在 Present 线程上确实有约 1.3 ms 的影响**
（虽然不泄漏）—— `--rs-pdh-ms` 因此也可以当作常规的降开销选项。

两组 120 s 都只到 RSS≈370 MB，`P_throttle` 保持 ≤2.3 ms，**故障没有复现** ——
与"RSS 过 ~500 MB 才跳变"的观察一致。


### 7.18 谁的责任：现有数据**不能点名**，但有一条 120 秒的判据

**能确定的**（§7.14 + §7.17）：

```text
泄漏 = 12.7 KB × (每秒交给 swapchain 的图像数)
     = 每输出帧，与 k 无关（k=4 与 k=2 都是 1.5 MB/s）
     = 与 PDH 采样频率无关（1/20 的调用量，泄漏率一模一样）
两张卡的 VRAM / non-local / 句柄数全部平
我们自己的每批代码不分配（所有 D3D12 对象都在 init 路径里创建；
wait_slot 的 CreateEventW 同函数 CloseHandle）
```

**不能确定的**：这个"图像 → `IDXGISwapChain::Present`"的边界由两侧代码共享 ——
libxess_fg 每次 emit（把 k 张交给 swapchain）和 AMD UMD 每次把一张图交给合成器。
在 2x 下限（§7.16）下，`flips ∝ 图像数` 恒成立，**任何 (k, 插值数) 组合都分不开这两侧**。

所以必须换一个**变量**：把 Intel 从路径上整个拿走。

| 组 | 脚本 | 限帧 | 批/s | **图/s** | 泄漏 |
|---|---|---|---|---|---|
| A | `df_20` | 30 | 30 | **120** | 1.51 MB/s |
| C | `df_22` | 60 | 60 | **120** | 1.53 MB/s |
| **E** | **`df_24`**（`--no-fg`） | **60** | **60** | **60** | **？** |

`--no-fg` 关掉整个 XeSS-FG pass（`140_frame.inc:263` 直接 return），
libxess_fg 不再碰到任何一张图；批数仍是 60/s，只有**图数减半**。

> **更正（2026-11-28 05:45，见 §7.19）**：上一段的最后这句不成立 —— `--no-fg` 只跳过
> `SetEnabled(1)`（插值），DLL 仍加载、`InitFromSwapChainDesc` 仍执行、每次 Present 仍走
> `xefgSwapChainPresent`。E 组实测 0.774 MB/s（= 13.2 KB/图），它只第三次复现了
> "每张图"，**没有**把 Intel 摘出去。真正分开两家的是 `tests/swapchain_leak/`，
> 结果见 §7.19。

| E 组泄漏 | 结论 | 处置 |
|---|---|---|
| **≈ 0.76 MB/s**（恰好一半） | 每张图、**且不需要 libxess_fg** → **AMD UMD（或我们自己的 Present 路径）** | 降级驱动值得做；若降级无效再查我们的 present |
| **≈ 1.5 MB/s**（与 df_22 相同） | 每批而非每图 → 回到我们自己的每批代码（代码抽查说不会，那就要新的证据） | 用 `DF_EXTRA=--no-depth` / `--no-ui-unblend` 继续二分 |
| **≈ 0** | 泄漏**需要 libxess_fg** → **Intel XeFG**；AMD 侧任何动作都不会有用 | 会话限长 + 报 Intel |

注意 E 组的 `k=1`（无插值），所以 `R6_c_in_ms` / `R7_f_cap_hz` 不会出现，
`M5_hold*` 全落 1vb —— 只看 `R26_ws_mb` / `R27_private_mb` 的斜率。

**还没有证据表明这个泄漏就是卡顿的原因**：目前只有"RSS 过 ~500 MB 与
`P_throttle` 从 0.2 ms 跳到 17 ms 同时发生"这一条相关性，两组短跑（RSS 只到 370 MB）
都没有复现卡顿，这与阈值解释一致，但不足以下因果结论。

---

### 7.19 E 组实测 + 一条更正：**泄漏点是 AMD UMD 的每一次 flip**（2026-11-28 05:31 / 05:45）

#### E 组（`df_24_leak_nofg.bat`，限帧 60，`--no-fg`，120 s）

```text
k=2  批 59.9 /s   出图 59.9 /s   RSS 168 -> 275 MB   斜率 +0.774 MB/s   = 13.2 KB/图
```

用线性回归（不是首/末三分之一的差）重算全部五组，`KB/图` 一列完全相同：

| 组 | 批/s | 图/s | MB/s | KB/批 | **KB/图** |
|---|---|---|---|---|---|
| `df_20` k=4 | 30.2 | 119.8 | +1.545 | 52.3 | **13.2** |
| `df_21` PDH 5 s | 30.2 | 119.8 | +1.546 | 52.4 | **13.2** |
| `df_22` k=2 | 59.4 | 119.8 | +1.549 | 26.7 | **13.2** |
| `df_23` nointerp | 30.0 | 119.9 | +1.548 | 52.9 | **13.2** |
| **`df_24` no-fg** | **59.9** | **59.9** | **+0.774** | 13.2 | **13.2** |

⇒ E 组落在 §7.18 表格的第一行：**每张图、且插值 pass 关掉也照漏**。

#### 更正：`--no-fg` **没有**把 Intel 从 Present 路径上拿走

§7.18 写的"libxess_fg 不再碰到任何一张图"是错的。`--no-fg` 的作用点在
`040_cadence.inc:1369`：proxy swap chain **已经建好、`SetColorSpace1` 也做完之后**才 return，
所以同一份 `24_leak_nofg` 日志里有：

```text
[lock] libxess_fg: ...\libxess_fg.dll            <- DLL 照样加载
[lock] xellD3D12CreateContext: 0                 <- XeLL 上下文照样创建
[lock] InitFromSwapChainDesc: SUCCESS (0)        <- swapchain 由 XeFG 创建
[lock] GetSwapChainPtr: SUCCESS (0) ptr=...      <- 每次 Present 都走它的封装
[lock] --no-fg: proxy swap chain only, frame generation left off
```

`--no-fg` 只跳过了 `SetEnabled(1)`，也就是只关掉了**插值**；每张图仍然穿过
`xefgSwapChainPresent`。所以 E 组排除的是"插值 pass 每帧分配"，
**不能**排除"libxess_fg 的 proxy present 每次分配"。判别力上 E 组只是第三次复现
"每张图"，**不足以据此降级驱动**。

#### 真正的判据：`tests/swapchain_leak/`（进程里没有一行 Intel 代码）

一个只有 `CreateSwapChainForHwnd` + `Present(0,0)` 的独立程序（4K、R10G10B10A2、
FLIP_DISCARD、2 buffers、HDR10、120 flips/s，参数与消费者一致，`build_m0.sh` 可构建）。
同一份 exe、同一台机器、同样 4K/120 flips，只换适配器：

| 适配器 | UMD | flips/s | MB/s | **KB/flip** | 句柄 |
|---|---|---|---|---|---|
| AMD RX 6750 GRE | 32.0.21045.29003 | 120.0 | **+1.565** | **13.4** | 平 |
| AMD，`--rate 60` | 同上 | 60.0 | **+0.768** | **13.2** | 平 |
| AMD，`--sdr`（不设 HDR10） | 同上 | 119.7 | +1.53 | 13.0 | 平 |
| **NVIDIA 3080 Ti** | 32.0.16.1742 | 119.8 | **−0.024** | **−0.2** | 平 |

**结论（本轮唯一确定的新事实）：**

```text
13 KB / 每次 flip 是 AMD UMD 的分配。
  同一份代码、同一个 dxgi.dll（同一个 Windows 构建）、同样的 4K/120/HDR10/FLIP_DISCARD：
  NVIDIA 上为 0，AMD 上 13.2 KB/flip。
  与 libxess_fg、libxell、WGC、跨卡拷贝、我们自己的每批代码全部无关（该进程里没有它们）。
  与分辨率无关（720p 冒烟也是 13.8 KB/flip），与 HDR10 无关，与 flip 率线性。
```

于是消费端可以写死成一条：

```text
leak = 13 KB × (每秒呈现的图像数) = 13 KB × C        C=120 -> 1.6 MB/s ; C=60 -> 0.8 MB/s
```

**处置（按成本）**

| 方案 | 内容 | 现在怎么验 |
|---|---|---|
| **A. 降级 AMD 驱动** | 换到不含该分配的 UMD 版本 | 不用开游戏：`swapchain_leak.exe --sec 60`，60 s 出结论（≥6 KB/flip = 没修好） |
| B. 会话限长 / 定期重启 | C=120 时约 5.5 min 到 500 MB | 不变 |
| C. 报 AMD | 最小复现已在仓库里，附 `--csv`；报告里带上 NVIDIA 对照那一行最有说服力 | — |

**仍然没有证据说明它就是卡顿的原因**（同 §7.18）：阈值相关性只有一条，需要一次
~200 s 的长跑、且 RSS 真的越过 500 MB，才能把因果坐实或否掉。

---

### 7.20 A 组：p95 容量 + 校准式 probe（2026-11-28 05:58 已构建并部署）

`DF_SOLVER_REPLAY_2026-11-28.md` §5 的 1a/1b 两步。两处都只动**采集与节奏**，
不动 k 的选择逻辑（那是第 2 步），所以这一组跑绿之后控制行为应当和 `df_09` 一致。

**1a：`c_in` 补 p95 口径**（`013_render_side.inc`）

```text
R6_c_in_ms       = 1000 · L_p25 / f_t     ← 已有：这张卡"大约"能跑多快
R7_f_cap_hz      = f_t / L_p25
R6_c_in_p95_ms   = 1000 · L_p95 / f_t     ← 新增：最坏 5% 的帧会不会压爆
R7_f_cap_p05_hz  = f_t / L_p95            ← 新增
R1_gpu_3d_p95    = L_p95                  ← 新增（核对分子用）
```

为什么两套都留：求解器的约束 ② 是 `L_r = c_in · f_render / 1000 ≤ 1`。
用 p25 会低估最坏帧，用"均值 + 0.85"会误杀 98% 的均值负载（§2.5 结论 2）。
**验收线：`R6_c_in_p95_ms / R6_c_in_ms ≤ 1.15`** —— 超过它说明方差大，
`L_max = 1.0` 不成立，得改用分位点 + 显式余量。

**1b：probe 从"每 8 s"降级为"校准 30 s + intent 变化时补一次"**（`040_cadence.inc` / `160_main.inc`）

```text
触发   --df-probe 且 k≥3 且 credit 连续 3 个 tick 钉在目标（与之前相同）
节奏   --df-probe-period-ms（默认 30000，2..300 s），或 I_intent_hz 变化时立刻补一次
有效期 周期 + 15 s（原来是固定 12 s；周期拉长后必须跟着变，否则决策大部分时间
       会落回被 credit 塑形的中位数 —— 那正是 3→4→3 震荡的来源）
日志   "[lock] df probe: calibration every 30000 ms + one extra on intent change"
       "df probe: releasing backpressure for 350 ms (... trigger=calibration|intent-changed, period=30000 ms)"
       "df probe: window closed, free=NN fps over ~350000 us"
```

**为什么不是删除 probe**：回放里没有 `f_cpu` 时历史 8/10 组会选错 k
（`DF_SOLVER_REPLAY` §4.2）。`f_t/L` 只给 GPU 容量，游戏自己能到多少仍只能测。

**为什么这组必须是"50 限帧 + 3x 起步"**：probe 只在**我们是限流者**时才有意义
（k≥3 且 credit 连续 3 个 tick 钉在目标）。3x 的输入目标是 40 fps，50 限帧时游戏能超过它，
于是 credit 钉住、probe 可以放开；而 `ceil(120/50) = 3`，所以 k 会稳定停在 3，
**校准能连续重复**。

```text
60 限帧：ceil(120/60)=2 → 第一次校准就把 k 降到 2，之后 cur>2 不成立，probe 不再打开
        （只能验到"一次"，验不到 30 s 间隔）
30 限帧：游戏自己的限幅就是瓶颈，credit 不 pin → probe 从不打开
        （这正是 df_20/21/22 里 K_probe_free_hz 恒为 0 的原因 —— 字段没坏）
```

**部署与验收**（`df_25_probe_calib.bat`，120 s，**限帧 50**，3x 起步）

| 检查 | 阈值 |
|---|---|
| `R12_rs_samples > 0` 且 `R6_c_in_p95_ms` 每窗都有 | 100% 的窗 |
| `R6_c_in_p95_ms / R6_c_in_ms` | ≤ 1.15 |
| `K_probe_free_hz` | > 0，且等于日志 `free=`（±0.1），期望 45–52 |
| 日志里 probe 间隔 | ≈ 30000 ms（±3 s），期望 3–4 次 |
| `K_k_switches` | ≤ 2（k 应稳定在 3） |

已部署：`df_test\dynamic_frame.exe` md5 `fdd00cdb f17ca39e 46debc95 4f590574`，
`df_test\df_25_probe_calib.bat`（ASCII + CRLF，50 行）。冒烟测试（游戏未启动）打印
`df probe: calibration every 30000 ms`，带 `--df-probe-period-ms 45000` 时打印 45000。

#### 06:06 那一次（`collect_20261128_060915`）：1a 有效，1b 无效，附两个副产品

```text
[lock] --interp-start: applying 4x once (capacity 2x)
[lock] df cap: provider max=2x, --interp=3, --df-quality-cap=0 -> kmax=2x
[lock] df probe: calibration every 30000 ms ...        <- 只有这一条，没有任何 "releasing"
metrics: k=[2] 145 窗 116.6 s   K_probe_free_hz = 0    K_k_switches = 1
```

**1b 无效的原因**：`df_25` 漏了 `--unlock-mfg --mfg-model=keep2x`（所有 3x/4x 组都要带）。
不加解锁时 `libxess_fg` 只报容量 2x，控制器把 k 夹到 2，`cur > 2` 永不成立，probe 永不放开。
**判据要提前**：现在 `df_25` 头部写明"日志必须出现 `applied maxInterpolatedFrames (capacity) = 3`"，
否则这组按无效处理。脚本已修正并重新部署。

**1a 有效**（144/144 个有效窗都有新字段）：

| 量 | 中位 | 结论 |
|---|---|---|
| `R1_gpu_3d_p25 / p95` | 0.438 / 0.445 | p95 只比 p25 高 1.6%（这个场景 GPU 很稳） |
| `R6_c_in_ms` / `R6_c_in_p95_ms` | 7.300 / 7.423 ms | **比值 1.011**（中位），最大 1.534 —— 远小于 1.15 的验收线 |
| `R7_f_cap_hz` / `R7_f_cap_p05_hz` | 137.0 / 134.7 Hz | 1/c_in 远高于 60，所以这个场景的瓶颈从来不是渲染卡 |
| `R12_rs_samples` | 144/144 窗 > 0 | PDH 正常 |

⇒ **`L_max = 1.0` 站得住**，不需要常数余量。

**副产品 1：这一组正好是"2x + 50 限帧"的反面样本**，和模型的判定完全对应：

```text
观测：T_out 20.28 ms (2.43 vblanks)，hold 2vb 55.5% / 3vb 40.8%，alt 749/1k
模型（solve --c-in 7.42 --f-cpu 50 --k-max 2）：
      C=100 Hz, NOT SMOOTH —— "k=2 x f_cpu 50 = 100 Hz < 120，每秒 20 个 vblank 没有新帧"
```

也就是说：**容量被锁在 2x 时，50 限帧在 120 Hz 面板上不可能平滑**，而实测的
2vb/3vb 分裂正是这件事的样子。这不是缺陷，是模型第三次被数据印证（前两次：
`df_18` 的 k=3、`df_13` 的 97 Hz 上限）。

**副产品 2：`c_out` 的口径必须换**（已修进 `df_solver.py`）：

```text
P_total_ms  17.38  =  P_work 0.39 + P_present 8.98 + P_throttle 7.87 + 其它 0.14
P_total/k = 8.69 ms/output  -> L_c = 1.043（会误判"120 Hz 不可达"）
P_work/k  = 0.19 ms/output  -> L_c = 0.023（真实值）
```

`P_total` 含 Present 内的 XeFG 节拍等待和 credit 等待 —— 那些等待**存在的理由就是我们在节流**，
把它们算进"每个输出的成本"等于用结果去证明约束不成立。历史 10 组回放里 `c_out` 也已
改成 `P_work/k`（最大 0.32 ms，`L_c ≤ 0.04`），所以 **A11 目前绝不是约束**；
真正要看的是 V3 的 GPU 口径。

#### 06:17 复跑（`collect_20261128_061740`）：**A 组通过**

```text
[lock] applied maxInterpolatedFrames (capacity) = 3 -> up to 4x; live count 3 (4x)
[lock] df cap: provider max=4x, --interp=3, --df-quality-cap=0 -> kmax=4x
```

| 验收项 | 阈值 | 实测 | |
|---|---|---|---|
| `R12_rs_samples > 0` | 全部窗 | 116/116 窗（中位 4 个样本/窗） | ✅ |
| `R6_c_in_p95_ms / R6_c_in_ms` | ≤ 1.15 | 中位 **1.019**，最大 1.391 | ✅ |
| `K_probe_free_hz` | > 0 且 = 日志 `free=`（±0.1） | 50.16 / 50.61 / 49.53 / 48.10，与日志逐字相同 | ✅ |
| probe 间隔 | ≈ 30 s，3–4 次 | **30.0 / 30.1 / 31.1 s**，4 次 | ✅ |
| `K_k_switches` | ≤ 2 | **2**（4→3，加首次写入） | ✅ |
| 输出质量（k=3） | 单一 3vb | `T=25.03 ms`（3.00 vb）、**hold 3vb 97.9%**、`alt 32/1k` | ✅ |

**校准真的改变了决策**（这正是 1b 的目的）：

```text
t≈1 s   df C-target: f=30.30 -> k=4 (was 4)          ← 启动时（--interp-start 3 = 4x）
t≈7.3 s df probe: window closed, free=50.16 fps
t≈7.4 s df C-target: f=29.41 -> k=3 (was 4)          ← 校准说 50 → ceil(120/50)=3
```

之后 k 稳定在 3，`beat_meas = |40 − 40.20| = 0.20 Hz`（无感），`hold 3vb = 97.9%`。
`free` 在 120 s 里从 50.16 漂到 48.10（场景变化），仍远高于 40，所以 k 不需要再动。

**顺带修正一个命名陷阱**：`--interp-start M` 里的 M 是**插值帧数**，实际倍率是 `(M+1)x`。
所以 `--interp-start 3` 是**4x 起步**（这一组就是这样），要 3x 起步应该写 `--interp-start 2`。
脚本注释原来写反了，已改（`df_25` 现在用 `--interp-start 2`，下一次跑会少一次 4→3 换档）。

#### 06:17 暴露的第二个缺陷：A11 的 `c_out` 也是 `g_ms_total`

```text
log  [lock] df probe: free=50.16 fps -> k=3, but one output costs 5.81 ms
     -> batch 24.3 ms > 95% of the 25.0 ms tick - staying at 3
实测 P_total 9.65 ms/批（k=3），P_work 0.386 ms/批 = 0.13 ms/输出
```

`160_main.inc` 的 A11 守卫用的是 `c_out = g_ms_total / cur`（整帧、含 Present 内的等待），
**而且把 `g_ms_present` 又加了一次**：

```text
need = c_out * k_free + g_ms_present        ← Present 被算了两次
```

于是它在一个完全健康的 3x 稳态里报"batch 24.3 ms > 95% of 25.0 ms"，离触发只剩 0.55 ms。
这一组里 `k_free == cur`，所以只是告警；但如果校准说"能到 60"（`k_free=2`），
这个守卫就可能**拒绝降 k**，把 3x 永久钉住 —— 那正是"25% 输入换来 +4% 输出"另一种形式的复发。

**处置**：这是第 2 步（替换 `df_control_tick`）的一部分 —— 求解器的 `L_c` 用 `P_work/k`
（`0.13 ms → L_c=0.015`），守卫也必须用同一口径并且不再重复加 `g_ms_present`。
`P_total` 只能当"这一批总共花了多久"的诊断量，不能当成本。

---

### 8.1 三个量、两条口径

```text
f_t      = C / k                     ← 我们设的，精确（不测）
L_3d     = 游戏 pid 的 3D 引擎在 1 s 窗口内的时间占比
c_in     = L_3d / f_t                （ms/帧）
f_cap    = f_t / L_3d                （Hz）
```

### 8.2 滤波与采样

| 项 | 做法 | 理由 |
|---|---|---|
| PDH 采样 | 每 250 ms `PdhCollectQueryData`，窗口内取 **中位数** | 单次采样有 ±几 % 抖动；中位数抗离群 |
| `c_in` / `f_cap` | 对 8 个窗口（≈2 s）再取中位数 | 与 probe 的节奏（8 s）对齐，比较时口径一致 |
| 启动 | 前 3 s 不报（着色器编译、纹理上传） | 与控制器 `warm_ticks` 一致 |
| 无效 | `L_3d < 0.05` 或 `f_t < 5` → 报 null | 除以接近 0 的数没有意义 |

### 8.3 CPU 受限的判别（这是模型最大的失效模式）

```text
若 credit 空闲（pending ≤ 1 且 C8_pace_waits 在 1 s 内不涨）且 L_3d < 0.70
    → 帧率不是 GPU 决定的：f_cap 记作 "≥ f_t"，不参与 k 的计算
    → 置标志 R9_cpu_bound = 1（同时保留 f_est，用于判断是不是外部限帧器）
```

反例（必须避免）：CPU 受限时 `L` 低 → `f_t/L` 很大 → 控制器误以为还有余量 → 升 k →
输入目标降低 → 输出不变、延迟上升。这正是**旧的"把回压当游戏慢"**的翻版。

### 8.4 我们的开销在渲染卡上的可见部分

`L_3d` 里包含 producer 的 **MV/depth encode dispatch**（跑在渲染卡的 3D 队列上）。所以
`c_in` 是"游戏 + 我们"的真实成本 —— 这本身就是对的（游戏为它付钱），但要能拆开：

- `R8` 里同时报 **Copy 引擎**（跨卡拷贝）与 **3D**；
- 需要拆账时用 `--no-mv-codec` 跑一组 A/B，差值就是 encode 的占比（离线，不影响控制）。

### 8.5 决策表（`L` × credit 状态 → 动作）

| `L_3d` | credit | 含义 | 动作 |
|---|---|---|---|
| <0.70 | 空闲 | GPU 有余量但帧率上不去 | **不升 k**；置 `cpu_bound`/`ext_limited` 标志 |
| <0.70 | 钉住 | 有余量，是我们压着 | 可以**降 k**（提高输入率）：输出不变、延迟下降、`L` 上升 |
| 0.70–0.95 | 钉住 | 健康区 | 保持 |
| >0.95 | 钉住 | 已饱和 | 保持；`k<kmax` 时可**升 k**（降低输入需求） |
| >0.95 | 空闲 | 矛盾（满但没被压） | 不动作，记异常（场景瞬变或采样错） |
| >0.99 且 `R2/R3>0.9` | 任意 | 显存临界 | **降 k 或暂停插帧**（P1 预判） |

这张表把"渲染侧数据怎么参与控制"写死了；第 2 步之后控制律就按它实现。

---

## 9. 两个口径的取值（已按推荐值写死，可推翻）

1. **`L` 取 3D 引擎，不取"最忙引擎"。**
   理由：本项目的负载主体是 3D（游戏渲染 + 我们的 MV/depth encode dispatch）；
   跨卡拷贝走 Copy 引擎，属于**我们的开销**，单列更有诊断价值（`R8` 同时报两者）。
   若将来遇到渲染走 Compute 队列的游戏，再按 `R8` 切换并把选择写进 `run.json`。
2. **k 的决策只用 `f_cap` 的保守侧**（`L` 取下界 → `f_cap` 取下界），配合现有 3 s 驻留。
   理由：`L` 的 ±3% 采样误差在 `f_t/L` 上会放大，而 `k = ceil(C/f)` 是整数决策，
   在边界（`f_cap ≈ C/(k-1)`）上会来回跳。取保守侧保证"宁可多要一张输入、不欠供"，
   与 A11（单张成本上限）的方向一致。

### 9.1 因此实现时应写成

```text
L_lo   = 1 s 窗口内 3D 利用率的 p25（不是中位数）
f_cap  = f_t / max(L_lo, 0.05)          // 保守：容量只会被低估
k      = clamp(ceil(C / f_cap), 2, kmax)
```

p25 而不是中位数是刻意的：我们关心的是"**至少**还有这么多容量"，而不是"平均"。
