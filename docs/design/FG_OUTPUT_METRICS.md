# FG 输出质量度量：现状审计与需要补充的量化指标

> 目标重申：FG 的最终目的不是"倍率数字"，而是**在插帧的同时让输出帧均匀地落在显示器上**。
> 所以"算法正确"不是一个标量，而是四层：
>
> | 层 | 问题 | 现在的答案 |
> |---|---|---|
> | **L0 显示真相** | 帧到底什么时候上屏？ | 只有 3 个窗口聚合计数 |
> | **L1 输出节奏** | 间距分布均匀吗？ | **没有分布，只有一个派生均值** |
> | **L2 内容正确性** | 生成帧在时间/运动上对吗？ | 只有离线肉眼 + 配对率 |
> | **L3 控制健康** | 控制律有没有被自己的反馈骗？ | 部分有（credit/probe），无一致性校验 |
>
> 对照实现：`dynamic_frame/modules/140_frame.inc`（逐帧 + 每窗报告）、
> `modules/160_main.inc`（presenter/控制器）、`include/mgpu_shared.h`（DfSync 三条链路）、
> 以及本次新增的 `include/mgpu_output_stats.h`（指标数学，`tests/dynamic_frame_stats` 38 checks）。

---

## 0. 结论先行

1. **90% 的现有指标是"提交侧聚合量"**：每窗口一个数，看过就没了。没有一条**逐批次、
   显示侧**的记录。而 `GetFrameStatistics` 已经证明可用（`out2:` 那一行），
   却只被用来算 3 个总数。
2. **缺的三个东西**：① 每次 Present 采样的**显示间距序列**；② 由它算出的**分布型指标**
   （q_meas / CV / 整数间距分布 / 交替 / 游程 / 预算守恒）；③ 可落盘的 **trace**，
   否则任何"这次比上次顺"都无法证明。
3. **一个概念性缺口**：`q = 0` **不等于平滑**。交替 `1,2,1,2` vblank 的 q 也是 0
   （每个间距都是整数），但肉眼明显顿挫。`mgpu_output_stats.h` 已经用
   `Alternatives()`/`HoldCount()`/`LongestRun()` 把这件事变成可断言的事实。
4. **一条 MFG 硬边界**：一次 `Present` 产生 k 张输出，DXGI 只认**一次** Present。
   所以**批次内部**的间距在进程内不可见（那是 XeFG 的内部 pacer）。我们的可控点在
   **批次边界**，指标必须定义在批次粒度；否则会去追一个测不到的数。
5. **现有两个指标缺陷要先修**：窗口时长用 `GetTickCount64()`（~15.6 ms 量化），
   让 `presents vs vblanks` 和窗口 fps 带 1–2% 量化噪声；`out:` 的 `expected` 用固定
   `report_every`，而窗口会被 HITCH 拉长。

---

## 1. 可观测性边界（先定清，否则指标会撒谎）

| 想知道的 | 进程内能拿到吗 | 用什么 |
|---|---|---|
| 我们何时调用 Present | ✅ | `qpc_ms()`（已有） |
| 这次 Present 出了几张 | ✅ 但**是提供方自报** | `xefgSwapChainGetLastPresentStatus().framesPresented`（`140_frame.inc:2049`） |
| 累计提交了几次 | ✅ | `GetLastPresentCount`（`:2507`） |
| **帧所在的 vblank 序号** | ✅（合成层） | `GetFrameStatistics().SyncRefreshCount`（`:2526`） |
| **帧上屏的 QPC 时刻** | ✅（合成层） | `GetFrameStatistics().SyncQPCTime` |
| 每次 Present 消耗几个刷新 | ✅ | `PresentRefreshCount` 差（`:2529`） |
| 批次内部第 j 张在第几个 vblank | ❌ | 只能离线（采集卡 / PresentMon ETW） |
| 游戏自己渲染到 Present 的耗时 | ❌ | `frame_qpc_ms` 只是 Evaluate 时刻 |
| 被别的 overlay 抢走的 Present | 间接 | `VBLANK MISSED` + `fgwin/hittest` |

**两条必须写进文档的推论：**

- 所有"显示侧"指标都是**批次锚点**的间距。`m=1` 时批次 = k 张，所以期望间距就是 k 个 vblank。
- 批次内部的均匀性只能靠**间接约束**验证：`framesPresented == 请求张数`

---

## 2. 现有指标盘点

口径标记：**S**=提交侧（我们调用的时刻），**D**=显示侧（合成器），**P**=提供方自报，**I**=输入侧。

| 指标 | 位置 | 口径 | 能回答 | 不能回答 |
|---|---|---|---|---|
| `show=` | `:2125-2136`, `:2519` | S（PresentCount/win） | 每秒交了几批 | 交上去的是否都上屏 |
| `presented/xN/xNmiss` | `:2049-2057`, `:2207` | P | 提供方说它出了几张 | 真的上屏了吗 |
| `out: presents/expected/vblanks` | `:2497-2521` | S+理论 | 提交数 vs 应有数 | 间距分布；`expected` 用固定窗口帧数 |
| `out2: count+ / presentRefresh+ / syncRefresh+` | `:2523-2543` | **D** | 本窗上屏了几次刷新、有没有整帧丢刷新 | 每批次的间距；只有 3 个总数 |
| `cadence: ... %.2f vblank/frame` + `NOT-EXACT` | `:2280-2297` | I（T/V/mul） | **推算**的每帧间距 | 实测间距；交替完全看不到 |
| `in(vb)` / `game(vb)` / `arr(vb)` | `:2229-2234`, `:2466`, `:2413` | I | 输入/到达间距分布 | 输出间距 |
| `df credit:` pending/bp_timeout/k/sw/gap/gaprst | `:2181-2190` | 控制面 | 队列是否被回压钉住 | 输出是否均匀 |
| `df sync:` pub_age / gpu->wait / present->ack | `:2192-2205` | 链路 | 三段 µs 级时延 | 端到端上屏时延 |
| `breakdown: ... load=% slow=%` | `:2571-2585` | S | 成本与预算占用 | 成本是否导致欠发 |
| `HITCH` | `:2112-2123` | S | Present 调用间距异常 | 显示侧跳变 |
| `proc:` | `:2549-2570` | S | CPU 占用 | — |
| `pair:` | `115_marker.inc` | I | 配对命中率/lag | 生成质量 |

**问题清单（按影响排序）：**

1. **没有输出间距分布**。整个程序没有任何地方统计"批次间距"的直方图，
   只有 `out(vb)` 这种由 `T` 推算出来的标量。
2. **`win`/`secs` 用 `GetTickCount64()`**（`:2141-2147`）。15.6 ms 量化直接进
   `vblanks = win * refresh` 和窗口 fps；`out:` 的守恒判断因此有 ~1.5% 噪声。
3. **`expected = report_every * (k+1)`**（`:2511`）假设窗口恰好是 `report_every` 帧；
   HITCH 之后窗口会更长，这个比较会假报 `OUTPUT FRAMES MISSING`。
4. **`vblank/frame` 是派生量**：`out_ms / vb`。交替 1,2 时它显示 1.5 并标 `NOT-EXACT`，
   但看不出交替频率、也看不出最长连续多久不齐。
5. **`xN` 与 `framesPresented` 是自报**，`out:` 是提交计数；三者都不是"上屏"。
6. **没有账本**：coast / 1X / pair miss / slot drop / gap / reset 分散在不同字段，
   没有统一的"每 1000 张输出里失败了多少张、为什么"。
7. **没有 k 轨迹**：`sw=` 只是切换次数，看不到 `k` 在时间上是怎么变的（振荡？极限环？）。
8. **没有"预测 q vs 实测 q"的闭环校验**：控制律用 `T` 算出 `q=0`，但没人验证
   输出真的均匀了 —— 这是算法正确性最直接的测试，现在缺一半。

---

## 3. 需要补充的指标（M1–M22）

每个指标给出：口径 / 公式 / 数据源 / 成本 / 判据。成本一律按"每 Present 一次"计。

### L0 显示真相（批次粒度）

| # | 指标 | 公式 / 来源 | 成本 | 判据 |
|---|---|---|---|---|
| **M1** | 批次显示间距（刷新数） | `Δ SyncRefreshCount`，每 Present 一次 | 1 次 `GetFrameStatistics`（~2–5 µs） | 期望 = `k*m` |
| **M2** | 批次显示间距（时间） | `Δ SyncQPCTime`，`vb = Δ/1000*refresh` | 同上 | 与 M1 的 `Δ*V` 差 <0.2 vblank |
| **M3** | 本批实发张数 | `framesPresented` vs `请求 k` | 已有 | 相等；不等记 `EmittedMiss` |
| **M4** | 刷新预算守恒 | `Σ SyncRefreshCount 增量` vs `窗口 vblank 数` | 已有 + QPC 窗口 | 相等（±1）；>0 重复显示，<0 空刷新 |

### L1 输出节奏（这才是"均匀"）

| # | 指标 | 公式 | 判据 |
|---|---|---|---|
| **M5** | 整数间距分布 | `HoldCount(v)` for v=1..8 | 固定倍率时应全部落在 `k*m` 一个桶 |
| **M6** | 实测长保持率 `q_meas` | `Σ\|s−round(s)\| / Σs` | ≈0；**它只证明"没有非整数间距"，不证明均匀**（整数交替 `1,2,1,2` 也是 0）；均匀度看 M5，与预测的对照见 M19 |
| **M7** | 变异系数 `CV` | `std(s)/mean(s)` | <2%；>5% 说明节奏坏了 |
| **M8** | 交替率 / 最长游程 | `Alternatives()/窗口秒`、`LongestRun()` | 交替率<0.5/s；游程 ≥ 窗口批次数−2 |
| **M9** | 短批次 / 丢刷新 | `RoundInt(s) < k*m` 的个数、`out2` 的 `VBLANK MISSED` | 0 |
| **M10** | 振荡周期 | 间距序列过中位数后的过零间隔（自相关近似） | 无稳定周期（否则是极限环） |

### L2 内容正确性

| # | 指标 | 公式 / 来源 | 判据 |
|---|---|---|---|
| **M11** | 内容年龄（发布→上屏） | `SyncQPCTime − frame_qpc_ms`，p50/p99 | 不随时长增长；p99 ≤ 2×批间距 |
| **M12** | 失败账本 | 每 1000 张输出：coast / 1X / pair miss / slot drop / gap / reset | 各有上限（见 §8） |
| **M13** | t 误差（离线） | 生成帧 vs 用 `t` 反投影的端点，EPE | 低于线性混合基线 |
| **M14** | FG gain（离线） | `1 − EPE(fg)/EPE(blend)` | >0（否则插帧没有信息增益） |

### L3 控制健康

| # | 指标 | 公式 / 来源 | 判据 |
|---|---|---|---|
| **M15** | 速率三方一致性 | `intent`(TargetFrameRate) / `f_est`(median) / `probe_free` | 回压稳态下 `f_est≈C/k`；`probe` 是唯一自由速率 |
| **M16** | k 轨迹 / 驻留 | 每窗口 k 序列、`switch/s`、`dwell` 分布 | 稳态 switch/s=0；驻留 ≥ 3 s |
| **M17** | 队列深度分布 | `pending` 直方图 + `bp_timeout/s` | 回压稳态 pending≈target、timeout=0 |
| **M18** | 成本利用率 | `g_ms_total / (k·V)` | <85%（A11 用它禁升 k） |
| **M19** | **预测节奏 vs 实测节奏** | ① `T_out = win_s/批次数`（**决定实测间距的那个量**）；② `s = m·T_out/V`；③ 预测 hold 直方图 `{⌊s⌋: 1−frac, ⌈s⌉: frac}`；④ 与 `M5_hold*` 逐桶比。同时打印 `T_in = I_game_ms` 作交叉诊断 | ① **主导桶必须一致**，否则 `FAIL`（`T`/`m`/`k` 口径错，或批次节奏脱离 tick）；② 主导桶一致时，最大桶偏差 ≤5 pp → `PASS`，否则 `JITTER`（相位/抖动，不是模型错）。**presenter 模式下 `T_out ≡ k·V`，`s ≡ k` 恒等 → 该模式下只能判 PASS/JITTER，"±1vb 外溢"必须当成 Q3 单独跟踪** |

> **为什么 M19 不是 `|q_pred − q_meas| < 0.05`**（2026-11-28 用真机数据改的）：
> `q_meas` 的公式只累计"偏离整数"的部分，而 MFG 的批次间距来自整数刷新计数，
> 所以它对任何整数 hold 模式**结构性为 0**。三档实测 `q_meas` 全是 0，均匀度却
> 差三个档次（98% 单值 / 85% / 预测 57%）。于是旧判据实际等价于 `q_pred < 0.05`：
>
> - 35 fps / k=4：`q_pred = 0.125` vs `q_meas = 0` → 判 **FAIL**，而 pacer 完全正确；
> - 60 fps / k=2：`q_pred = 0.014` vs `0` → 判 PASS，但这只说明"输入够快"。
>
> 结论：M19 必须比 **hold 分布**（M5），`q_meas` 降级为"非整数间距计数"
> （>0.001 = 锚点/统计异常）。实现：`dynamic_frame/scripts/analyze_windows.py`；
> 推导：`dynamic_frame/docs/DATA_REREAD_2026-11-28.md` §5。
>
> `T` 的口径也要注意：60 档用 `I_arrival_ms` 的 EMA 得 16.91 ms（59.14 fps），
> 而实测批间距对应 16.822 ms（59.45 fps），`hold3` 预测会从 1.86% 虚高到 2.92%。

### L4 延迟（端到端，能测到的那一段）

| # | 指标 | 公式 |
|---|---|---|
| **M20** | 输入采样→上屏 | `SyncQPCTime − frame_qpc_ms`（= 游戏 Present 内 → 上屏） |
| **M21** | 发布→上屏 | `SyncQPCTime − pub_qpc` |
| **M22** | 队列延迟 | `ready 深度 × 批间距`（用于和 M21 拆账） |

> **M19 的因果化版本、以及 M23（渲染卡容量 `c_in`/`f_cap`）、M24（双侧负载平衡）
> 见 [`dynamic_frame/docs/DESIGN_RENDER_SIDE_2026-11-28.md`](../../dynamic_frame/docs/DESIGN_RENDER_SIDE_2026-11-28.md) §7。
> 那三条**尚未实现**（需要 PDH `GPU Engine` + `QueryVideoMemoryInfo` 采集）；
> 实现之前，上表的 M19 仍然只回答"实测有没有偏离恒等预测"。**

> `mgpu_output_stats.h` 已经把 M5–M9、M3/M4 的数学实现并测试过
> （`tests/dynamic_frame_stats`：38 checks，含"q=0 但交替"的断言）。
>
> **状态（2026-11-27）：P1 + P2 已接线** —— 每 Present 采一次 `GetFrameStatistics`，
> 窗口结束时写进 `<exe>\metrics\<stamp>\windows.jsonl`（字段 `M1_*` … `M9_*`、`P2_*`、`P4_*`）。
> 落地记录见 [`SYSTEM_METRICS_INVENTORY.md`](SYSTEM_METRICS_INVENTORY.md) §16。

---

## 4. 三个新 instrumentation 原语

### P1 每次 Present 采一个显示样本（L0）

```cpp
// run_frame(): Present() 返回之后
DXGI_FRAME_STATISTICS fs{};
if (SUCCEEDED(g_swapchain->GetFrameStatistics(&fs))) {
    if (s_prev_sync != 0 && fs.SyncQPCTime.QuadPart > s_prev_sync_qpc) {
        const double d_ms = (fs.SyncQPCTime.QuadPart - s_prev_sync_qpc) / qpc_freq * 1000.0;
        g_out.Add({ d_ms / refresh_ms(),                                   // 连续量
                    int(fs.SyncRefreshCount - s_prev_sync_refresh) });     // 整数刷新
    }
    s_prev_sync_qpc = fs.SyncQPCTime.QuadPart;
    s_prev_sync_refresh = fs.SyncRefreshCount;
}
g_out.NoteEmitted(ps.framesPresented, g_fg_interp_actual + 1);
```

成本：每 Present 一次 `GetFrameStatistics`（实测这条路径已在跑，见 `out2:`）。
**不需要新线程、不需要等待、不动数据面。**

### P2 窗口累加器（L1）

就是 `mgpu_output_stats.h` 的 `OutputCadence`：`Reset()` → 每 Present `Add()` →
报告窗口打印 → `Reset()`。窗口打印建议放在现有 `frame % report_every` 块里，
紧跟 `out2:`（同一个窗口口径，避免两个窗口数字对不上）。

### P3 trace（离线分析）

`--df-trace <path>`（默认关）：每批次一行 JSONL：

```json
{"t":123456.789,"present_id":812,"pub_seq":640,"slot":7,"k":3,"m":1,
 "emitted":3,"coast":0,"onex":0,"gap":0,"content_ms":19.4,
 "sync_qpc_ms":123450.1,"sync_refresh":1512,"present_refresh":1510,
 "out_vb":3.0,"q_meas":0.0,"phase":0.37}
```

有了它，"这次比上次顺"才能被证明；任何指标都可以离线重算，不必每次加日志再跑一遍。

---

## 5. 决策映射（"辅助决策"的核心）

这张表是这套指标真正的用途：**看到什么模式 → 得出什么结论 → 动哪个旋钮**。

| 观测模式 | 结论 | 动作 |
|---|---|---|
| `q_meas` 高、`CV` 低、`HoldCount` 集中在一个非整数附近的整数 | 常量 `k` 与 `T` 不整除，只能靠长保持吸收 | 改 `k`，或把输入锁到整数格（`C/(k·m)`），或提高 `m` |
| `q_meas≈0` 但 `Alternatives/秒` 高 | Bresenham 式逐帧切 `k` | 只有实测 switch loss≈0 才允许；否则退回常量 k（`DYNAMIC_CADENCE §12.3`） |
| `EmittedMiss>0` | 提供方拒了这次倍率（模型上限/旧 XeLL） | 降 `k` / `--df-quality-cap`；看 `xNmiss` |
| `BudgetError>0`（refresh 多） | 同一刷新被重复显示（duplicate） | presenter tick 太快 / coast 太多 |
| `BudgetError<0`（refresh 少） | 有空刷新（gap） | tick 太慢 / 掉帧 / 被别的 overlay 抢 Present |
| `M15` 中 `f_est` 明显低于 `probe_free` | 回压把 `f_est` 塑形了（已知的 P1） | 只信 probe 与 `intent`；不要用 `frame_time_ms` 调 k |
| `M18 > 85%` | 单张输出成本逼近一个 vblank | 禁止升 k（A11 已在做）；考虑降 `C` 或降码率 |
| `M19` 判 **FAIL** | 预测 hold 分布与实测对不上 | 先核对 `T` 的口径（必须 `win_s/批次数`）与 `m`/`k`，再怀疑控制律 |
| `M19` 判 **JITTER** | `s` 是整数格但实测有 ±1vb 外溢 | 模型没错；查输入抖动 / presenter 相位（Q3） |
| `M6`（`q_meas`）> 0.001 | 出现非整数间距 = 锚点或统计异常 | 查 `SyncRefreshCount` 是否退化、是否发生了重锚；这不是"不均匀"的指标 |
| `M12` 中 coast 占比高 | 输入欠供或 ready 队列太浅 | 查 `pending`/`gap`；Q=1→2 |
| `M12` 中 reset 占比高 | 频繁 scene cut 或频繁跳帧 | 查 `gaprst`；若 gap 不多则是游戏自己 reset |

---

## 6. 离线验证（内容正确性只能离线）

进程内能测"节奏"，测不了"这张插出来的画对不对"。离线用现有
`--dump` / `pair_dump` / `scripts/capture_dataset.ps1` 的产物，补两条指标：

1. **t 误差（M13）**：把终点 A 用 `t·MV` 反投影到目标时刻，与生成帧比较 EPE/SSIM。
2. **FG gain（M14）**：同一个 `t` 上，比较 `EPE(fg)` 与 `EPE(0.5(A+B))`（线性混合基线）。
   `gain > 0` 才说明"插帧确实带来了信息"；`gain ≈ 0` 说明只是叠影。
3. **时序单调性**：生成帧序列的 warp 残差不应周期性回到 0（那是重复帧），
   也不应出现残差突跳（那是 `t` 错位）。

这三条不需要额外硬件，只需要一次 dump + 一个 Python 脚本。

---

## 7. 落地顺序与成本

| 批次 | 内容 | 成本 | 收益 |
|---|---|---|---|
| **1** | P1 + P2 → `out3:` 行（M1–M9、M3/M4）；把 `win`/`secs` 换成 QPC | 半天；~120 行；1 次 `GetFrameStatistics`/Present | 第一次能**测**输出均匀性，而不只是推算 |
| **2** | M11/M12（内容年龄 + 失败账本）；M15（intent/f_est/probe 三方）；M18/M19 | 1 天；纯聚合 | 能把"节奏坏了"归因到"欠发/重复/回压/成本" |
| **3** | P3 trace + 离线 M13/M14 | 1–2 天 | A/B 可复现，内容质量有数字 |

**批 1 就能回答今天回答不了的问题**：4K/40/3x 的 `q_meas` 到底是多少、
`Alternatives` 是不是 0、`BudgetError` 是否守恒。

---

## 8. 验收矩阵（实机）

| 场景 | `q_meas` | `Alternatives/s` | `BudgetError` | `EmittedMiss` | `M15` |
|---|---|---|---|---|---|
| 40 锁定 + 3x（整除 120/40=3） | ≈0 | 0 | 0 | 0 | `f_est≈40` |
| 50 自由 + 回压到 40 + 3x | ≈0 | 0 | 0 | 0 | `f_est≈40`（被塑形，正常） |
| 30 + 4x | ≈0 | 0 | 0 | 0 | `f_est≈30` |
| 60 + 2x（若 consumer 吃得下） | ≈0 | 0 | 0 | 0 | `f_est≈60` |
| 35 + 4x（3.43 vblank，整数格无解） | 0.1–0.15 | 0（常量 k 时） | 0 | 0 | — |
| 逐帧切 k（Bresenham，实验） | ≈0 | **高** | 0 | **>0** | — |
| 跳帧一次 | 尖峰 | 0 | ≠0 一窗 | 0 | — |
| consumer 过载 | 高 | 高 | <0 | >0 | `f_est≈C/k` |

判据：**前四行必须 `q_meas≈0 ∧ alt=0 ∧ budget=0`**；这是"算法正确"的最小充分集。

---

## 9. 一句话

> 我们现在能证明"我们交了 k 张×N 次"，但证明不了"它们均匀地上屏了"。
> 补的不是更多计数器，而是三个原语：**每次 Present 采一个显示样本**、
> **用它算分布（q_meas/CV/交替/游程/预算守恒）**、**把序列落盘**。
> 数学已经实现并测试（38 checks），接线只需半天。

  （否则少发）+ 本窗 `SyncRefreshCount` 总数 == 窗口 vblank 数（否则多占/空着）。
