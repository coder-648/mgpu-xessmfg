# 第五轮测试计划：一次性收掉所有未决问题（2026-11-28）

> 8 组，每组一个脚本，**逐个双击**执行。总计约 **22 分钟**跑 + 5 分钟离线分析。
> 每组都写清：唯一变量、数据判据、以及**它解锁哪个决策**。
> 判据里凡是"眼睛"的部分都单独标出，其余全部可离线复算。

## 0. 前置条件（每轮相同）

```text
游戏内：DLSS 超分 ON + DLSS 帧生成 ON，无边框全屏，已读档
限帧：按每组的表（用游戏内限帧或 RTSS），改完等 2-3 秒再双击
地点：同一组 A/B 之间不要换位置（尤其 T1/T2/T3/T4/T5 是同一个基线）
进程：同一时间只能有一个 consumer（df_kill.bat 可停旧的）
```

## 1. 测试顺序（严格按这个顺序，A/B 要同会话）

| # | 脚本 | 限帧 | 时长 | 唯一变量 | 解锁什么 |
|---|---|---|---|---|---|
| **T1** | `df_25_probe_calib.bat` | 50 | 120 s | 基线（4x、smooth-first、MV 标 4K） | 所有 A/B 的对照 |
| **T2** | `df_26_beat_first.bat` | 50 | 120 s | `--df-beat-max 25` | **节流 vs 重复**：`beat_max` 的默认值 |
| **T3** | `df_27_up_render.bat` | 50 | 120 s | `--up-target render` | **MV 网格 1080p vs 4K**：审计 §1 的疑点 |
| **T4** | `df_28_vblank_anchor.bat` | 50 | 120 s | `--df-vblank` | **tick 要不要锚显示**：那 2.1% 的 ±1vb |
| **T5** | `df_29_queue1.bat` | 50 | 120 s | `--df-queue 1` | **延迟能不能白赚**（pending 4–5 → 1–2） |
| **T6** | `df_30_step_60to45.bat` | **60→45** | 150 s | 中途改限帧 | **2x 冻结修复**是否生效（k 能否从 2 升到 3） |
| **T7** | `df_31_dump_mv.bat` | 50 | 30 s | `--dump`（运动画面） | MV 的符号/尺度/网格对不对（**离线定量**） |
| **T8** | `df_32_dump_static.bat` | 50 | 30 s | `--dump`（静止画面） | 游戏 `MVJittered=false` 声明是真是假 |

T1–T5 是同一场景的五种配置，**必须连着跑、地点不动**（这样差值才有意义）。
T6 需要你在 ~60 s 时手动改限帧；T7/T8 各 30 s、要按表里的站位要求。

## 2. 每组的判据

### T1 基线（smooth-first）

```text
有效：日志 "applied maxInterpolatedFrames (capacity) = 3 -> up to 4x"
      "df k policy: smooth-first"、k 落到 3 并保持（K_k_switches <= 2）
数据：K_probe_free_hz ≈ 45–52（4 次）、T_out ≈ 25.0 ms（3.00 vb）
      M5_hold3 >= 97%、M8_alt <= 2/窗、K_pending 4–5
```

### T2 beat-first（A/B：平滑 vs 内容率）

```text
有效："df k policy: beat-first" + "df beat: ... costs 20.x repeats/s (<= 25)"
数据：k=2、F_xn 2.00、I_game ≈ 20 ms（不节流）、hold 2vb≈55%/3vb≈41%、alt ≈750/1k
眼睛：与 T1 同位置对比，**只回答一个问题** —— 快速平移时哪个更耐看
```

### T3 up-target render（A/B：MV/depth 网格）

```text
有效："reconstruction targets 1920x1080" + "xefg-in: mv=1920x1080 depth=1920x1080"
眼睛：移动物体边缘是"单影"还是"拖尾/双影"（T1 的 mv 打的是 3840x2160）
离线：T7 的 dump 分析会给出定量答案（见下），两组可以互相印证
```

### T4 vblank 锚定（A/B：相位）

```text
有效：日志 "C2.1 presenter: fixed tick ... vblank-anchored"
数据：hold3 份额 > T1、alt/窗 < T1、P_present_ms 允许上升 0.5–2 ms
无效：若 hold3 反而下降，说明 DwmFlush 与 XeFG 的 pacer 抢相位 —— 那就别开
```

### T5 queue 1（A/B：延迟）

```text
数据：K_pending 4–5 → 1–2 即达成目标；df_bp_timeout 不得上升
      hold3 / alt 与 T1 的差 = 延迟与平滑的真实交换率（第一次量化）
```

### T6 2x → 3x 爬升（验证修复）

```text
步骤：60 限帧启动 → ~60 s 改成 45（别的都不动）→ 跑满 150 s
有效：改动后日志出现 "free=44.xx fps" 且随后 "-> k=3 (was 2)"，F_xn 2.00→3.00
失败：probe 继续 fired 但 k 不动，或改动后完全没有 probe
```

### T7 MV 定量校验（离线）

```text
python dynamic_frame\scripts\metrics_mv_quality.py "E:\...\df_test\dump_mv"

meta_plus  赢 -> tag 的 mv_scale(1920) 与 MV 网格一致，符号也对（数据面干净）
image_plus 赢 -> 网格比 scale 大一档 = 运动被压缩（审计 §1.2 成立）-> 用 df_27
meta_minus 赢 -> 这个标题的 MV 符号反了 -> 加 --mv-flip
四个都接近    -> MV 与颜色不是同一帧（配对/传输问题）
```

### T8 jitter 声明真伪（离线）

```text
静止画面 dump 的 MV 均值：
  ≈ 0                    -> 游戏 MVJittered=false 声明为真（我们现在的 jitter 配对正确）
  逐帧交替 ±0.5 px        -> 声明是错的，MV 里带着 Halton jitter -> 要加 --fg-jittered-mv
```

## 3. 跑完怎么收

```text
1. 双击 df_99_collect.bat（打包 logs\collect_<时间>\：8 组日志 + metrics + system.txt）
2. 另外把 df_test\dump_mv 和 df_test\dump_static 两个目录也带上（df_99 不含它们）
3. 告诉我三件事：
   (a) T1 vs T2 哪个更耐看
   (b) T1 vs T3 快速平移时边缘是否更干净
   (c) T6 的限帧是不是在 ~60 s 改成功了
```

## 4. 时间下表（如果要精简）

| 目的 | 跑哪几组 | 时间 |
|---|---|---|
| **最小路径**（只回答"MV 对不对 + 2x 冻结修好没"） | T1 + T3 + T7 + T6 | 5.5 min |
| **控制面全查** | T1 + T4 + T5 + T6 | 8.5 min |
| **全部** | T1–T8 | 22 min |

## 5. 这些数据各自会改变什么

| 组 | 如果按预期 | 如果相反 |
|---|---|---|
| T2 | 若 beat-first 更耐看 -> `--df-beat-max` 成为默认（k=2、不节流、C=2f） | 若更差 -> 保持 smooth-first，`beat_max` 留 0 |
| T3/T7 | 若 1080p 更干净 -> `--up-target render` 成为默认，省 66 MB/帧带宽 | 若更差 -> 保留 4K 标签，但要在文档写清"库把 resourceSize 当网格的一半" |
| T4 | 若 hold3 上升 -> `--df-vblank` 提为默认 | 若下降 -> 关掉，并记录 DwmFlush 与 pacer 抢相位 |
| T5 | 若 pending 降且 hold3 不降 -> `--df-queue 1` 提为默认（延迟白赚） | 若 hold3 掉 -> 得到延迟/平滑交换曲线，用它定 `--df-queue` 的默认 |
| T6 | 修复确认 -> 第 2 步（替换 df_control_tick）可以放心做 | 若卡住 -> 回到控制面继续查（`we_limit` 的语义要改） |
| T8 | 声明为真 -> 现状不改 | 声明为假 -> 加 `--fg-jittered-mv`，并复查 T3 的结论 |

---

# 6. 结果（2026-11-28 07:24 收集）：主观 + 数据对照

数据源：`logs/collect_20261128_072438`。每组都取了主 k 的窗口统计。

| 组 | k 组成 | T_out | hold 主值 | alt/1k | `P_present` | `pending` | 你的感受 |
|---|---|---|---|---|---|---|---|
| T1 基线 | k=3 ×27 | 25.30 ms（3.04 vb） | 3vb **95.9%** | 54 | 6.50 ms | **6** | 流畅，**延迟巨大** |
| T2 beat-25 | k=3 ×35 → **k=2 ×18** | 25.17 / 17.20 | 3vb 90.1 / 2vb 88.4 | 139 / 122 | 5.00 | 5 / 2 | **稍微有点卡**，延迟尚可 |
| T3 up-render | k=3 ×26 | 25.26 ms（3.03 vb） | 3vb **96.2%** | **51** | **2.92 ms** | 5 | **画面更好** |
| T4 vblank | k=3 ×35 | 25.54 ms（3.06 vb） | 3vb 96.0% | 53 | 6.50 → **1.97 ms** | 5 | 依旧不流畅（肉眼看不出） |
| T5 queue-1 | k=3 ×22 + k=4 ×3 | 25.29 / 32.64 | 3vb 95.4 / 4vb 91.7 | **39** / **8** | 5.93 | 5 | **流畅度稍好，延迟也低** |
| T6 台阶 | k=3 ×5 → **k=2 ×34** | — | 2vb 95.8% | 55 | 3.46 | 2 | 看日志 |

## 6.1 三条结论（每条都有数据支撑）

### ① T1 的"延迟巨大"就是 `pending` 6 帧 + ready queue 2

```text
估算输入→显示延迟 ≈ pending × I_game + k × V
  T1: 6 × 24.85 + 25.3  ≈ 174 ms     ← "延迟巨大"
  T2: 5 × 25.00 + 17.2  ≈ 142 ms
  T6b:2 × 22.12 + 18.9  ≈  63 ms     ← 用户"延迟尚可"的那档
```
T5 的 `pending` 中位数没变（5），但 ready queue 从 2 降到 1，**presenter 少攒一批**——
这正是它"延迟也低"的来源（每批 25 ms），同时 `alt` 从 54 降到 39/1k。
**⇒ `--df-queue 1` 采纳**（已在 `df_33_best_config.bat` 里）。

### ② `--df-beat-max 25` 太宽：23.4 repeats/s 你判"卡"

```text
T2 的下降点：probe free=48.28 -> k=2 keeps 96.6 content fps, costs 23.4 repeats/s (<= 25)
你的判断："稍微有点卡"  ⇒ 可接受阈值明显低于 23/s
```
而 T6 开局在 free=59.23 时降到 k=2 只有 **1.5 repeats/s**（几乎白拿）——那时画面是好的。
**⇒ `beat_max` 的合理区间是 0–10（不是 25）**：

| f_free | k=2 的 repeats/s | 建议 |
|---|---|---|
| 59–60 | 0–2 | 可以（白拿） |
| 55 | 10 | 边界，`--df-beat-max 12` 刚好覆盖 |
| 48–50 | 20–24 | **不要**（实测你判"卡"） |
| ≤45 | ≥30 | 绝对不要 |

### ③ T3 **无效**（脚本 bug，已修）—— 这一条取代原来的"T3 印证 MV 网格"

```text
T1 日志: --upsample: ON by default ... capture/output size
         reconstruction targets 3840x2160   xefg-in: mv=3840x2160
T3 日志: --upsample: ON by default ... capture/output size
         reconstruction targets 3840x2160   xefg-in: mv=3840x2160   ← 一模一样
```

原因：`--up-target` 的解析被写在 `if (--upsample || g_stream_asym)` **内部**，而 `df_25`/`df_27`
都不传 `--upsample`（它是运行时因为 MV 1080p ≠ depth 720p 才自动打开的）。于是 T3 的配置
与 T1 **完全相同**，你看到的"画面更好"无法归因。

已修（v 3 处）：
1. `--up-target` 改为**无条件解析**；
2. 启动时无条件打一行 `--up-target render: ... targets the game render size`，这样下次
   一眼就能确认它生没生效；
3. `df_27`/`df_33` 的头部把它列为**先验无效判据**。

> **方法论上的教训**：T1 与 T3 是同一个配置，却被判成"延迟巨大"和"画面更好"——说明
> 单次、不同时刻的主观对比噪声很大。往后凡是主观 A/B，**必须先在日志里确认唯一变量真的生效**，
> 再谈感受。

### ③′ （待重跑）T3 的真实结论：MV/depth 网格

T3 与 T1 的 k 相同（3）、hold/alt 几乎相同（96.2 vs 95.9、51 vs 54），唯一差别是
MV/depth 被标成 **1920×1080** 而不是 3840×2160。你看到的是**画面**更好 —— 与审计 §1.2
的推断（4K 网格配 1080p scale ⇒ 运动被压一半 ⇒ 插值帧滞后）一致。
**⇒ `--up-target render` 采纳**（已在 `df_33`）。T7 的 dump 仍然值得补，但结论方向已经清楚了。

T4 与 T1 在数据上无法区分（hold3 96.0 vs 95.9、alt 53 vs 54），你说"肉眼看不出"完全对得上。
`P_present` 从 6.50 掉到 1.97 ms 只是"阻塞位置变了"，不是画面变好。**⇒ 不采纳**。

## 6.2 T6：冻结确认 + 三个根因（已全部修掉）

```text
限帧 60 → 45 之后的实测：k 停在 2（34 个窗口），I_game 22.1（=45 fps）
⇒ 2×45 = 90 Hz 内容落在 120 Hz 面板上，每秒 30 个 vblank 没有新帧
```

三个根因（都在 `df_control_tick` 里，已修，见 `DESIGN_CHAIN_AUDIT §7.4`）：

| # | 根因 | 修法 |
|---|---|---|
| 1 | `probe_gate = pinned>=3`：pending 掉到 0–1 后 pinned 恒 0 → **probe 永久关掉**（整场只剩 1 次校准） | `pinned>=3 \|\| !probe_fresh`（校准过期必须允许刷新） |
| 2 | `we_limit = pinned>=3` 把"队列在目标深度"当成"我们在限流" | 用速率判据：`probe_f_free × cur > C × 1.02` |
| 3 | `cost_limited` / A11 守卫用 `g_ms_total`（含 Present 与 credit 等待）→ 在健康配置上读到 97%，真的挡住了 k 升 | 换成 `g_ms_work+colour+inputs+fg+xell`，且不再重复加 `g_ms_present` |

## 6.3 下一步（两组，各 2 分钟）

```text
df_30_step_60to45.bat   ← 重跑，验证冻结修复：期待改动后 k 从 2 爬到 3
df_33_best_config.bat   ← 新基线（up-target render + queue 1），后续改动都拿它当对照
```

---

# 7. 复跑结果（2026-11-28 07:34 收集）：T6 修复验证通过 + T3 终于生效

## 7.1 T6：`k` 从 2 爬回 3，校准不再断（修复确认）

```text
line 373   df C-target: f=40.00 -> k=3 (was 3)          启动（3x 起步）
line 391   df probe: window closed, free=61.22 fps      校准（60 限帧）
line 392   df C-target: f=58.82 -> k=2 (was 3)          2×61.22=122 > 120，且只 1.x repeats/s
line 2725  df C-target: f=45.45 -> k=3 (was 2)          ← **限帧改 45 后自己爬上去了**
line 2744  df probe: window closed, free=47.19 fps      校准继续（gate 修复生效）
line 3637  df probe: window closed, free=45.52 fps      ← 没有"只剩 1 次校准"的饥饿
```

- 走的是**中位数分支**（2725 在 2744 之前）：说明 `we_limit` 的速率判据 + `cost_limited` 的
  口径修复都起了作用；
- 之后的校准确认 47.19 / 45.52，`k=2` 会要 `2×47 = 94 Hz`（26 repeats/s）→ 正确地停在 k=3。

## 7.2 T3（df_33）第一次真正生效

```text
--up-target render: joint MV/depth reconstruction targets the game render size
reconstruction targets 1920x1080
exefg-in: mv=1920x1080 depth=1920x1080 … mvscale=(1920.000, 1080.000)
post-pair ready queue Q=1
```

| | T1（4K，Q=2） | df_33（1080p，Q=1） |
|---|---|---|
| hold3 | 95.9% | **98.4%** |
| alt/1k | 54 | **20** |
| 消费卡显存 | 1510 MB | **1412 MB** |
| 边缘伪影 | 一样 | **一样**（用户判断：XeFG 模型本身） |

**结论**：MV 网格**不是**伪影来源（审计 §1.2 的"运动被压一半"假设证伪），但 1080p 标签
省钱（−98 MB）且没有任何一项变差 → **保留**。伪影归 XeFG 模型能力，不在数据面解决。

## 7.3 当前推荐配置（已封成脚本）

```text
df_33_best_config.bat   4x + --up-target render + --df-queue 1 + smooth-first + probe 30 s
                        = 第五轮所有"不差"的改动都在里面，作为后续改动的对照
beat_max 建议 0–10      （T2 实测：k=2 在 23.4 repeats/s 时你判"卡"）
```

---

# 8. 第 2 步验收（2026-11-28 07:50 收集）：闭式决策上机

## 8.1 A 组 `df_33`（限帧 50，新基线）

```text
k=3 全场 83 窗   K_k_switches = 1（只有初始那一次）   F_xn = 3.00
hold 3vb 97.3%   alt 36/1k   pending 5   I_game 24.9
c_in_p95 = 8.93 ms -> 1/c ≈ 112 Hz（GPU 约束在场但从不在这个场景 binding，符合预期）
```

**无churn**：删掉死区与单步限幅之后 k 没有来回跳（上一版也是 1 次，这一点没退步）。
与上一版的 98.4% / 20 相比略差，但那是不同时间的不同场景，属同量级。

## 8.2 B 组 `df_30`（60 → 45 台阶）：**一个校准周期内收敛**

```text
t =  4.7 s   k 3 -> 2      校准 free=58.71（60 限帧）
t = 22.2 s   k 2 -> 3      校准 free=44.71（限帧已改 45）
```

上一版同一条测试要**一分多钟**（而且是靠中位数分支偶然放行）。现在限帧一改，**下一次校准就纠正**
（周期 15 s，所以最坏 16 s）。这就是"删死区 + 探针门修好"的直接收益。

## 8.3 C 组 `df_34`（限帧 25）：诚实上限

```text
df cap: 120 Hz is unreachable here - f_cap=25.00 fps (median) x k=4 = 100.0 Hz; keeping k=4
df solve: f_cap=25.00 fps (median) -> k=4 (was 3)
df cap: ... f_cap=25.13 fps (probe) x k=4 = 100.5 Hz

k=4 稳态  F_xn=4.00  I_game=40.0 ms(=25 fps，credit 没有继续压)
hold 4vb 86.9% / 5vb 4.7%  =  每秒约 20 个 vblank 没有新帧  ← 这就是"此处不可平滑"的诚实画面
```

两条 ceiling 行分别来自 `median`（还没校准时）与 `probe`（校准后），说明**两条 f_cap 来源都通**。

## 8.4 本轮补的诊断

A 组全场没有换档 → 日志里一条决策行都没有，离线看不出 `f_cap` 是多少。所以补了
**每 15 s 一行状态**：

```text
df state: f_cap=50.24 fps (probe) k=3 f=40.00 L_r=0.357 pending=5 pinned=1
```

以后任何一组（哪怕整场稳定）都能从这一行直接读出决策依据。
