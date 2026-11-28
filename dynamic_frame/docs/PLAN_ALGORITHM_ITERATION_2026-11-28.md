# 算法优化迭代计划（综合 FSR SDK 2.4.0 + OptiScaler 之后，2026-11-28）

> 前置：数据面已冻结（审计 12 项里 11 正确，第 12 项被真机证伪）；
> 决策面已收敛成闭式 `k = ceil(R / min(f_cpu, 1000/c_in_p95))`；
> 当前部署 `dynamic_frame.exe = 77b9eb4b…`，第五轮三组验收全过。
> 本文只列**还没做**的事，每条都标：依据（哪份文档/哪段数据）、改法、验收、成本。

## 0. 这次补读发现的三条官方结论（直接改规则）

### ① AMD 明确说"低于半个刷新率的输入会 micro-stuttering"

`Kits/FidelityFX/docs/techniques/frame-interpolation-swap-chain.md`（VSync enabled 段）：

```text
- Ideally the application runs at slightly above half the monitor's refresh rate … VSync will
  result in optimal pacing with every frame getting displayed for one refresh period.
- If VSync is enabled and the application runs at less than half the monitor refresh rate this
  will result in some frames getting displayed for 2 refreshes … micro-stuttering.
```

⇒ 固定 2x 的 FI 在 `f < R/2` 时**做不到**每刷新一张。我们的 `k>2` 正是把这个限制**用插更多帧**绕过去的
（`k·f = R` 仍然成立），代价是插帧比例更高 → 伪影。**所以 k>2 不是"更平滑"的白拿，它买的是
"输入率可以更低"，付的是画质。** 这条应当在文档和 UI 里说清，而不是默认 k=4。

### ② 窗口模式下 AMD 建议把帧率压到 **R/2**，并警告"生成帧可能背靠背显示"

同文档（Windowed mode 段）：

```text
In windowed mode the OS is responsible for composition … not all frames generated will get
 displayed, so it is possible multiple generated frames will get displayed back to back.
 … it is recommended to cap the frame rate to half the monitor refresh rate.
```

⇒ **我们就是窗口模式（无边框 + WGC + 我们的 flip 链）**，这条正是针对我们的形态。
"背靠背显示"就是我们 `hold` 分布里那些 ±1 vb 的来源之一 —— 它不只是我们 tick 的抖动，
还有 DWM 合成的作用。**这解释了为什么 T4（vblank 锚定）没有改善**：DWM 合成的节拍不由
`DwmFlush` 的返回时刻决定。

### ③ XeLL 自带 FPS 上限（`minimumIntervalUs`），我们把它设成了 0

```cpp
// xell.h:86-99
typedef struct _xell_sleep_params_t {
    uint32_t minimumIntervalUs;   // "If != 0 it will enable fps capping to that value."
    uint32_t bLowLatencyMode : 1;
    …
} xell_sleep_params_t;
```

我们在 `040_cadence.inc:1001` 传的是 `minimumIntervalUs = 0`（等于关掉上限），而
`140_frame.inc:715` **每帧都在调 `xellSleep(g_xell, fid)`**（`P_xell` 实测 0.02–1.4 ms，说明它
几乎没在睡）。

⇒ 把 `minimumIntervalUs` 设成 `1e6/f_target` 就等于让 **XeLL 帮我们做帧率上限**（厂商实现、
高优先级、精度比我们的 `Sleep(1)` 好）。这是一条**一行改动**的 A/B。
（注意：它限的是消费者循环，不是游戏进程；游戏仍由 credit 约束。）

---

## 1. 迭代计划（按"延迟 → 画质 → 精度 → 成本"排）

### 阶段 A：队列深度的硬边界（最大延迟项，先做）

**问题**：`pending` 4–6 帧 ≈ 100–150 ms，是延迟的最大单项（T1 估算 174 ms；`--df-queue 1` 只
减了 ready 队列那一批）。FSR3 用"2 个 pacing 槽 + Present 等上一帧"把 app 领先量**钉死在 1 帧**
（`FrameInterpolationSwapchainDX12.cpp:2041` `nextPresentWaitValue`），文档原文：

> "To minimize input latency, the present call … will wait for the previous frame's
>  interpolation and UI composition to be finished."

**改法**：producer 的 credit 从"按速率发牌"改成"**按深度发牌 + 速率上限**"：

```text
允许发布 ⟺ pending ≤ Q_kernel（新参数，默认 2）  且  速率 ≤ C/k（保留现有 token bucket 作上限）
```

**文件**：`producer.cpp:5112-5140`（`g_pub_seq - presented()` 已有，只需把判据改成深度优先）。
**开关**：`--df-kernel-depth N`（0 = 关闭，保持现行为）。
**验收**：`df_33` 跑一组 `DF_EXTRA="--df-kernel-depth 2"`：`K_pending` 4–6 → ≤2，`hold3` 不降、
`alt` 不升、`df_bp_timeout` 不涨；主观延迟明显下降（对应 T1 的"延迟巨大"）。
**风险**：抖动吸收变少（输入抖动会直接变成 under-supply）。所以要和阶段 B 的"1x/降 k"配套。
**成本**：改 20 行 + 1 组跑。

### 阶段 B：补两个缺失的工作点（1x 与输入率下限）

**B1 — `k=1`（关掉 FG）**：现在 `k_min = 2` 是硬编码，所以当 `f_cpu ≥ R` 时（例如轻场景 130 fps
@120 Hz）我们会 `ceil(120/130)=1 → 夹到 2`，**把游戏从 130 压到 60 再插 60 张假帧**。
AMD 文档也明说这种情况下该关 FG：

> "If the application could run significantly faster than half the monitor refresh rate, AMD FSR
>  Frame Generation will slow down the application to half refresh rate … disabling … can result
>  in less input latency."

（OptiScaler 的动态 count 同样允许 `minCount = 0` → 1X。）

改法：`f_cap ≥ R` 时选 **1x**：`xefgSwapChainSetEnabled(fg, 0)` + 直通 Present（我们已有
`--no-fg` 的路径，只是要在运行时可切）。
**验收**：`df_35_highfps.bat`（限帧 120 或关限帧）→ 日志 `df solve: f_cap=… ≥ R -> 1x`、
`F_xn=1.00`、`presented≈120`、不再把游戏压到 60。
**成本**：改 switch 逻辑 + 1 组跑；**收益**：轻场景不再无故插帧、延迟更低、GPU 更省。

**B2 — 输入率下限（画质）**：AMD 文档说 FSR-SRFG 3.1.6 设计输入 ≥60，3.1.7 在 ≥30 能跑但
"frame-pacing may not be optimal"。我们是 **30–40 fps 输入**（k=3/4），正好在它警告的区间 ——
**这可能才是边缘伪影的真正来源（不是"模型不行"）**。

改法：给 k 加一条**画质下限** `f_render ≥ f_quality_min`（默认 40，可调）；若算出的 k 会让
`f_render < f_quality_min`，则宁可接受 `C < R`（beat）或 1x，也不硬插。
**验收**：在 50 限帧场景里对比 `--df-quality-min 40`（k=3/40fps）与不加（同 k）；真正能分辨的是
**k=4 的 30 fps 场景**（`df_34`）看边缘。
**成本**：一个参数 + 两组跑；**这是唯一能验证"伪影=输入率"的实验**（比换 MV 网格更可能命中）。

### 阶段 C：提交精度与 LATL（低成本，两个开关各一组）

**C1 — `combined_sleep`**：OptiScaler 的 `misc/FrameLimit.cpp` 用高精度可等待定时器
（`CREATE_WAITABLE_TIMER_HIGH_RESOLUTION`）+ 最后 2 ms 自旋 + **残差补偿**；我们是
`if (还有 >2 ms) Sleep(1)`。改成一个 `wait_until_qpc()` 工具并按 FSR3 的方式实现
（它文档明说"designed to use a busy wait loop … to achieve the best possible timing"）。
开关：`--df-tick-timer`（默认关 = 现行为）。
**验收**：`df_33` × 两组，比 `T_out` 的方差与 `hold3`；预期方差下降，`hold3` 不降。

**C2 — `xellSleep` 的 `minimumIntervalUs`**：设成 `1e6/f_target`，让 XeLL 做帧率上限。
开关：`--df-xell-cap`（默认关）。**验收**：`T_out` 抖动、`P_xell` 是否变成有意义的毫秒数、
`hold3`/`alt`。

**C3 — 先等 GPU 再 Present（LATL）**：FSR3 文档："It also waits for GPU work to finish to avoid
long GPU-side waits after the CPU-side presentation call." 我们有 `--df-gpu-wait`，但它等的是
producer fence（跨卡），不是"我们自己的插值"。可以加一条"Present 前等 frame fence"（我们已有
`g_frame_fence` 的 Signal，只需在 Present 前 `SetEventOnCompletion`）。
**验收**：`P_present` 是否下降（现在 6–9 ms，一部分是 XeFG 内部等待）。

### 阶段 D：成本闸门（等 V3）

OptiScaler 的规则：**"每个生成的帧必须赚到自由时它带来的速率的 30%"**，且它**学习**每帧成本。
我们 A11 现在是 `c_own_ms`（只有 CPU），接近失效。落地需要 V3：用 timestamp query 包住
convert / 重建 / XeFG dispatch，得到每帧 GPU 时间。
**验收**：`c_out_gpu` 与 `c_out_cpu` 的比值；A11 在 30 fps 输入场景是否真的开始拦。

### 阶段 E：`beat_max` 与运动自适应（产品取舍，等你的眼睛）

第五轮结论：23 repeats/s 判"卡"、0–2 是"白拿"。缺的是 5–10 这一档的观感。
**做法**：跑 `df_26` 配 `--df-beat-max 10`，再看一次；若能接受就把默认从 0 改成 10。
再往后接 V4（MV 幅度直方图）让阈值随运动能量变化（静止 20/s 看不出、快速平移 5 就明显）。

---

## 2. 顺序与依赖

```text
A（深度硬边界）  ──┬─→ C1/C2（精度）──→ C3（LATL）
                  └─→ B1（1x）──→ B2（画质下限）──→ D（V3 成本闸门）
E 随时可做（只需一次跑 + 你的判断）
```

- **A 与 B1 必须一起看**：深度压到 ≤2 之后，输入抖动会更容易造成 under-supply，而 B1/B2 正好提供
  "降级到 1x 或降 k"的出口。
- **C1/C2 都是单开关 A/B**，可以和 A 并行跑（不同组）。
- **D 依赖 V3**，是唯一需要改 batch 的项。

## 3. 每阶段的验收脚本（都已存在或一次加）

| 阶段 | 脚本 | 判据 |
|---|---|---|
| A | `df_33` + `DF_EXTRA=--df-kernel-depth 2` | `K_pending` ≤2、`hold3` ≥97%、`alt` ≤50/1k、`bp_timeout` 平 |
| B1 | `df_35_highfps`（新，限帧 120/关限帧） | `df solve: … >= R -> 1x`、`F_xn=1.00`、游戏不被压到 60 |
| B2 | `df_34`（30 fps 输入）× `--df-quality-min` | 边缘伪影是否减轻（你的眼睛） |
| C1/C2 | `df_33` + `--df-tick-timer` / `--df-xell-cap` | `T_out` 方差、`hold3`、`P_xell` |
| C3 | `df_33` + `--df-gpu-wait-frame` | `P_present` 下降、`hold3` 不降 |
| D | `df_33` + V3 采集 | `c_out_gpu` vs `c_out_cpu` |
| E | `df_26` + `--df-beat-max 10` | 你的观感 |

## 4. 明确**不**做（避免回头再讨论）

| 不做 | 理由（来源） |
|---|---|
| 动态 k 状态机（OptiScaler 那 800 行） | 我们能限速；它不能。它的"有 cap 时"规则就是我们的公式 |
| 逐输出 deadline 均分 | 我们一次 Present 出 k 张，间距在 XeFG 内部；除非改成自己插值（`--fg warp` + FSR3 式 pacer） |
| VRR 相关的一切 | 本机不可用（用户确认） |
| 用 `waitForPresents()` 当 credit | 它等自己 swapchain 的 fence；我们的 credit 要跨进程 |
| "减掉自己睡的时间"反推 f_cpu | 实测差 1.6×（79.5 vs 50.2），token bucket 的批量等待不可这样换算 |

---

# 5. 本轮已落地（阶段 A + B1 的机器面，2026-11-28）

## 5.1 阶段 A：深度硬边界

| 位置 | 改动 |
|---|---|
| `include/mgpu_shared.h` + `producer/mgpu_shared.h` | `DfSync` 的 `_pad3` 里取出一个 `uint32_t kernel_depth`（**偏移不变，旧生产端会忽略它**，无需升版本号） |
| `producer.cpp:5140` | 深度门：`kernel_depth>0 且 pending>=N` → Present 等 `presented_seq` 前进（≤32 ms），不再排到前面；**与 token bucket 取更严** |
| `160_main.inc` | `--df-kernel-depth N`（1..8）解析 + 写进共享页 + `df state` 打 `kd=N` |

默认 0 = 关闭，行为与之前完全一致。

## 5.2 阶段 B1：k=1（关掉帧生成）

| 位置 | 改动 |
|---|---|
| `df_solver.py` | `k_grid(..., allow_1x)`；`Decision.fg_off`；`k=1` 只在 `f_cap ≥ R` 且 `L_r ≤ 1` 时可行 |
| `160_main.inc` | `k_new==1` 时：`SetEnabled(g_fg, 0)` + `g_df_fg_off=true`；presenter tick 变成 **1 个 vblank** |
| 开关 | `--df-allow-1x`（默认关）+ `--df-force-1x`（调试，强制验证通路） |
| 测试 | `tests/df_solver` F4 五项：默认仍 k=2 / allow_1x → k=1 / f=100 仍 k=2 / c_in=9 时 1x 不可行退回 k=2 |

## 5.3 部署

```text
df_test\dynamic_frame.exe        5195af18 9fbc402d b4e394cb 58dac955
game dir\xess_mfg_producer.dll   6d74feef 93d33ea9 f1307066 e3dadd29   ← 生产端也重建了（深度门）
df_test\df_35_1x_test.bat        1778 B   （B1 机械验证）
df_test\df_36_depth2.bat         1791 B   （A 验收）
```

## 5.4 要跑的两组

```text
df_36_depth2.bat   限帧 50，120 s   → 验收 A：K_pending 4–6 → ≤2，hold3 ≥97%，alt ≤50/1k
df_35_1x_test.bat  限帧 120，60 s   → 验收 B1 通路：df 1x: FG OFF、F_xn=1.00、tick 8.333 ms
```

## 5.5 还没做（按计划顺序）

| 项 | 依赖 |
|---|---|
| B2 输入率下限（`--df-quality-min 40`） | 无（一次跑） |
| C1 `combined_sleep` / C2 `xellSleep(minimumIntervalUs)` | 无（各一开关） |
| C3 Present 前等自己的 fence（LATL） | 无 |
| D 成本闸门（每张必须赚 30%） | **V3 的 GPU 时间** |
| E `beat_max=10` + V4 运动自适应 | 你的眼睛 |

---

# 6. 本轮补的采集点（为什么补、补了能回答什么）

补之前，很多结论只能从日志文本里猜；补之后**每次运行都自带可离线复算的量**。

| 新字段 | 定义 | 能回答什么 |
|---|---|---|
| **`T3_pub_to_present_p50/p95_us`** | 消费端 Present 时刻 − 该帧 `frames[].frame_qpc_ms` | **"我们能控的那半段延迟"**。阶段 A 之前只能用 `pending` 代理，现在直接量。它还能把"深度约束"的收益换算成毫秒（`df_36` vs `df_33`） |
| `T3_p2p_n` | 本窗样本数 | 0 = 没有可用时间戳（提示 producer 没给 frame_qpc） |
| `K_bp_wait_us` | 生产者 `bp_wait_us_ema`（已在共享页，以前没人读） | `waitShare = bp_wait / T_ms` → **不靠 probe 判断"谁在限流"**（实测 0.44–0.49 vs 0.10） |
| `K_f_cap_hz` / `K_f_cap_src` | 控制器当窗的 `f_cap` 与来源 | 把决策与实测 hold **画在同一时间轴**；能自动量"收敛时间/是否震荡"，不用解析日志 |
| `K_fg_off` | 1 = 1x（FG 关） | 验证阶段 B1 的切换是否真发生 |
| `K_kernel_depth` | 阶段 A 的深度 | 确认这一组到底跑在哪个模式下（A/B 的有效性判据） |

`analyze_windows.py` 同步新增一节：

```text
== latency & control（T3 = 捕获→呈现，我们能控的那半段）==
  k  T3_p50_ms  T3_p95_ms  bp_wait_ms  waitShare  f_cap_hz  kernel_d  fg
  3      42.0      48.0        12.0       0.47      50.2         2  on
```

旧数据不受影响（字段缺失时整节不打印，`tests/windows_analyze` 44 项仍全绿）。

## 6.1 还可以补、但需要更多改动的（按价值排）

| # | 采集点 | 需要什么 | 能回答 |
|---|---|---|---|
| 1 | **每帧 GPU 时间**（V3）：timestamp query 包住 convert / 重建 / XeFG dispatch | 改 batch | 让 A11 与 OptiScaler 的"每张必须赚 30%"变成真约束；现在 `c_out` 只有 CPU 0.13 ms |
| 2 | **MV 幅度直方图**（V4） | 改 encode（生产者已编码 MV） | `beat_max` 随运动自适应（静止 20 repeats/s 看不出、快速平移 5 就明显） |
| 3 | **决策轨迹入 events.jsonl**（每秒一条：f_cap/src/k/hold/pending/T3） | 一行 dm_event | 换档/收敛的时序分析不用再对齐日志与 windows |
| 4 | **XeFG 的 present 状态直方图**（`GetLastPresentStatus` 全字段，不只 SUCCESS/ERR_OTHER） | 一行 | 判断库是否**静默**吞掉了插值帧 |
| 5 | **DXGI `GetFrameStatistics`**（PresentCount / SyncQPCTime） | 一行 | 交叉验证"实际 flip 数 = C"，以及 Present→显示的时延 |
| 6 | **单帧延迟的外部基准**（LDAT/OCAT） | 硬件 | 真·click-to-photon（我们现在只有 T3 这一半） |

---

# 7. 采集点全部落地（2026-11-28 收尾）

§6.1 的 5 项里，第 6 项（外部 LDAT/OCAT）需要硬件，其余**全部实现**：

| # | 采集点 | 实现位置 | 字段 |
|---|---|---|---|
| 1 | **V3 每帧 GPU 时间** | `013_render_side.inc`：timestamp query（4 帧环 + readback，Delay-2 读回） | `G1_ours_gpu_ms` / `G1_ours_gpu_max` |
| 2 | **V4 MV 幅度直方图** | `upsample_joint.hlsl` 在同一次 dispatch 里 `InterlockedAdd` 到 8 桶（root UAV `u2`，**不清零、CPU 读差值**）；`--no-mv-hist` / `--mv-hist-stride N` | `V4_mv_b0..b7` / `V4_mv_samples` / `V4_mv_mag` |
| 3 | **决策轨迹** | `df_control_tick` 每秒一条 → `events.jsonl` | `kind=decision`：`src/f_cap/k/pending/wait_share/kernel_depth/fg_off` |
| 4 | **XeFG present 状态直方图** | `140_frame` 每帧 `GetLastPresentStatus` → 分类计数 | `F6_status_*` / `F6_frames_presented` |
| 5 | **DXGI 计数交叉验证** | 已有的 `GetFrameStatistics` 增加 PresentCount 增量 | `M10_presentcount_delta` / `M10_refreshcount_delta` |

## 7.1 分析代码（`analyze_windows.py`）

新增两段 + 扩展一段：

```text
== present status（XeFG 有没有静默吞掉插值帧）与 DXGI 计数 ==
  k   ok   bad   frames_presented   DXGI_PresentCount   SyncRefreshCount   flips/batch
  3   40    0     120               40                  120               3.00

== latency & control（T3 = 捕获→呈现，我们能控的那半段）==
  k  T3_p50_ms  T3_p95_ms  bp_wait_ms  waitShare  f_cap_hz  kernel_d  fg   G1_gpu_ms  mv_mag
  3      42.0      48.0        12.0       0.47      50.2         2  on       1.25  0.0320

== decision trace（events.jsonl，每秒一条）==
  120 条，覆盖 119.0 s
  k 变化 2 次：4.7s 3->2 22.2s 2->3
  f_cap 来源：probe:118 median:2
  f_cap 中位 50.2 Hz，pending 中位 2.0，waitShare 中位 0.47
  kernel_depth [2]，fg_off [0]
```

**为什么这三段是新东西**：以前"有没有吞帧"只能看 F_xn 的平均值（6 次的日志行），"延迟"只能靠 pending 估，"控制器在算什么"只有换档时才有痕迹。现在这三件事都是**每次运行自带、可离线复算**的。

## 7.2 测试

`tests/windows_analyze` 新增 K 组 11 项：T3/bp_wait/waitShare/G1/V4 透传、F6/M10 求和、三段文本报告出现、决策轨迹里能看到换档（共 55 项全绿）。

## 7.3 仍需硬件的

真·click-to-photon（LDAT/OCAT）。我们现在的 T3 只覆盖"捕获→Present"，Present→光子那一段只能在驱动/显示器一侧，进程内不可见。
