# 双卡 MFG 补帧系统 —— 完整设计（0.1.194 基线，2026-12-03）

> 本文是**当前实现的设计快照**，供新对话直接接续。
> 历史演进与分析见 `ARCHITECTURE_AND_ANALYSIS_2026-12-03.md`（§0–§11），
> 每版的症状/根因/修法见 `CHANGELOG.md`。

---

## 0. 硬件与角色

```text
渲染卡：NVIDIA RTX 3080 Ti —— 跑游戏
显示卡：AMD RX 6750 GRE   —— 跑 XeSS-FG（插值）+ Present，接 120 Hz VRR 面板

进程：
  Cyberpunk2077.exe
    ├─ dxgi.dll / nvngx_dlssg.dll  = fakerFG.dll（垫片：回答 DLSS-G、代理 swapchain、写 MV/depth）
    └─ xess_mfg_producer.dll        = 生产者（三时间戳采集、发布共享环、**唯一的限帧器**）
  dynamic_frame.exe                 = 消费者（WGC 抓取、配对、XeFG、呈现、**唯一的决策者**）

  colour：**恒由消费者侧 WGC 抓取**。共享环只有 MV/depth + 元数据，**不含 colour**
          （4K 全帧跨卡拷贝成本不可接受；fakerFG v31 起 producer 永不发布 colour 流）。
```

---

## 1. 设计原则（8 条不变量，新代码必须满足）

| # | 不变量 | 违反的典型症状 |
|---|---|---|
| **I1** | `w` 的**采用**只发生在 MEASURE 事件窗口（生产者全程采样，进入 MEASURE 时按 `shift_gen` 清环，DECIDE 只读清环后的样本） | 菜单帧进决策 → 档位跳变 |
| **I2** | 输入速率只由**限帧器上限**（`now ≥ s_next`）决定；任何以"队列/ack 为空"为由的 early-return 都视为缺陷 | 超供（0.166：14.1 ms 输入）、限速被旁路 |
| **I3** | `k` 只依赖 `w`（`C`、vblank 是常数） | 死区/量化/回差从执行器漏进决策 |
| **I4** | 决策只在**事件**（1X→FG 边沿 / 渲染尺寸变化）发生 | 稳态来回换档 |
| **I5** | 换档 = 一次整体重置（清批间距环 + 网格世代 +1 + 强制重写 interp） | 旧 plan 残留（batch 占 2.7 vb） |
| **I6** | 限帧器只做**上限**（两帧至少间隔 `k·(1/C)`），不规定输出间隔 | 强制网格 → 33 ms 空洞/追赶 |
| **I7** | 两侧只交换常量/世代（`k` / `refresh_hz` / `state` / `gen` / `k_target` / `shift_gen` / `qpc_period` / `qpc_phase`），没有任何测量反馈 | 面板/呈现反拖渲染卡（网格漂到 16.89） |
| **I8** | 呈现"有多少交多少"，欠供交给 VRR，**不补重复帧** | 硬撑 120 → 重复帧 + 卡顿 |

---

## 2. 时态（消费者独占所有权，生产者只读）

```text
            ┌──────── 事件：1X→FG 边沿（去抖 100 ms）/ 渲染尺寸变化 ────────┐
            ▼                                                              │
  1X ──(want_1x 消失 ≥100 ms)──► MEASURE ──(游戏帧率稳定 / 8 s 超时)──► RUN
   ▲                                │                                    │
   └────────── want_1x = 1 ─────────┴────────── want_1x = 1 ─────────────┘
```

| 态 | 生产者 | 消费者 |
|---|---|---|
| **1X** | 不限速、不采集 | 直通上屏、`k` 冻结 |
| **MEASURE** | 不限速；**`w` 只在此窗口被采用**（进入时 bump `shift_gen` 清空采样环） | 等游戏帧间隔稳定（3 拍 / 1.5 s 极差 <5%），然后 DECIDE 一次 |
| **RUN** | **限速生效**（上限 C/k） | 上屏；不再决策 |

规则细节：

- 门控（`g_df_1x_mode`）只是**输入信号**；退出 1X 需 100 ms 去抖；
- **3 s 最小重测间隔**（`g_df_last_decide_ms`）：菜单抖动不会触发重新测量；
- 渲染尺寸变化不受 3 s 限制（真实场景重建）。

代码：`160_main.inc` 状态机块；`s_phase ∈ {kRun, kMeasure, kState1x}`；
发布到 `pace.state`（`0=RUN 1=MEASURE 2=1X`）。

---

## 3. 决策（唯一凭据：`w`）

```text
w   = endw − begin                       渲染卡每输入帧占用 GPU 的时长（ms）
k   = clamp( ceil(out_min · C · w / 1000), 2, kmax )        out_min = 0.85
```

- 唯一实现：`040_cadence.inc :: df_k_from_w()`；
- `w` 来源：生产者的 `work_p50`。生产者**全程采样**（RUN 期样本只进诊断），
  但**进入 MEASURE 时 bump `shift_gen` 清空 64 帧三时间戳环**（跨 fid 拒绝），
  因此 DECIDE 读到的样本 100% 来自本次 MEASURE 窗口；
- 已删除的"第二凭据"（都曾与 `w` 打架）：试降、输出欠供升档、滞回 `out_min_dn`、
  每档实测表 `s_w_by_k[]`、饱和判定、`intent_hz`、`free_period`。

---

## 4. 限帧（生产者侧，唯一的速率机制）—— OptiScaler `eepy` 限帧器

> **速率机制是"限帧器"，不是"反压"**：不按队列深度/ack 发牌，只按
> "两帧至少间隔 `tick`"这一条时间上限。队列/ack 反压会被 ack 快慢（=呈现耗时）
> 反向决定输入节奏，形成自确认回路（0.159 的教训）；限帧器没有这个回路，更稳定。

### 4.1 语义

```text
允许发布  ⇔  now ≥ s_next
发布之后  ⇔  s_next += tick;  若 s_next < now 则 s_next = now     （绝对累加 + 重同步）
tick      = k · (1 / refresh_hz)                                  （本地常数）
```

- **纯限帧器**：游戏快 → 限到恰好 `tick`；游戏慢 → 一帧不等；
- **两条路径共用同一条推进规则**：等待路径与"零等待快路径"都做 `s_next += tick`，
  迟到才把相位推到现在。这是限帧器唯一的语义（累加、误差不漂移），不是两个实现；
- **不用网格相位、不等 ack**（ack 只用于环回收）；
- **豁免条件**（满足任一即完全放行、不等待）：
  1. `presented() == 0`（启动头几帧）；
  2. `pace.state ≠ RUN`（1X / MEASURE / 未知）；
  3. `presented()` 超过 **200 ms** 没前进（消费者心跳丢失 —— 防止限帧器把生产者锁死）；
  4. 启动前 60 次发布（`g_publish_calls < 60`，等消费者建立水位）；
  5. 消费者心跳超过 **500 ms** 缺失（打开共享页前的早退保护）。

### 4.2 等待实现（移植 OptiScaler `ll_util.h::eepy`）

```cpp
// 距目标 > 2 ms → 高分辨率 waitable timer（CREATE_WAITABLE_TIMER_HIGH_RESOLUTION）
// 末段 2 ms → 忙等（YieldProcessor），再补残差
df_wait_until_qpc(s_next);
```

等价于 OptiScaler 的 `FpsLimiter::limit()`：`next += interval` + `eepy()`。
x2（原生 88 fps 被限到 60）**全程依赖这份精度**。

### 4.3 常量来源（I7）

```text
pace.refresh_hz = 面板**最大**刷新率
                  （枚举所有显示模式取最大 → 吸附标准档位；--df-refresh 可覆盖）
tick            = QPC_freq / refresh_hz × k      ← 生产者本地算，不读 DWM、不读 VRR
```

`(state, k, period, phase)` 由消费者随 `pace.gen` **一次性发布**，生产者同一次 gen 双读。

### 4.4 等待原因可查

```text
df pace: grid=1 tick=16666 us per=8333 us k=2 slots=14 due_off=..us wait[grid=X slot=Y]
```


---

## 5. 传输（渲染卡 → 显示卡）

### 5.1 三时间戳

```text
begin : 首条 ECL 之前      endw : Present 入口（任何等待之前）      pres : Present 时刻
w = endw − begin           （每帧 GPU 工作，与 credit 无关）
装配：64 槽环 + 每槽记 begin/endw/pres 的 framebuffer id，三者同帧才成样本
```

### 5.2 共享环与配对

```text
colour：**恒走消费者侧 WGC 抓取，不进共享环**（成本必须项：4K 全帧跨卡拷贝不可接受）
环：只有 MV + depth + 元数据(frame_id/pub_seq/frame_qpc_ms)
    结构上限 kMaxSlots=32；实际摆放数由 fakerFG.ini 的 TransportSlots 决定
    （默认 16，只影响 MV/depth，不影响 colour——colour 根本不在环里）
消费者：WGC 抓 colour → 用 marker payload 的 seq 在环里找同帧 MV/depth（lock_pair_colour）
        结果 exact / no_slot / ambiguous / unreadable
门控：连续 pair-run=2 才允许进 RUN；pair-drop=30 是配对窗口
未验证帧：Dispatch early-out（只出基础帧，不重建 XeFG 状态）
```

### 5.3 队列与"绝不反压上游"

```text
producer → shared ring(MV/depth) → [ack] → consumer ready(queue) → presenter(WGC 呈现)
queue 默认 2（代码 g_df_queue=2）；主脚本 df_97_vrrfill 用 --df-queue 3
      （_nobp 用 1、_tag 用 2）—— queue 是脚本参数，不是代码默认
取帧循环：**永远取到 WGC 池为空**；队列满时丢**最旧**的、留最新的
         （绝不停手 —— 停手会让 WGC 池满，反过来卡住游戏自己的 Present）
slots = ring_slots − 2（容量安全边界，只在环将满时阻止发布；实测从不触发）
```

> 这条是 0.188 修的：之前"队列满就停止取帧"导致 WGC 池堵死 → 游戏被冻 →
> 开菜单/关菜单长卡 + 鼠标延迟数秒（`content_ms` 曾达 13 s）。

### 5.4 传输侧实测开销（k=2）

```text
P_capture 3.1 ms   P_present 3.3 ms   P_xell 0.03 ms   P_total 6.1 ms（预算 16.67）
content_ms p50 ≈ 45–63 ms（含环内排队与 credit 等待）
```

---

## 6. FG 集成（XeSS-FG 1.3）

### 6.1 角色与调用顺序

```text
消费者：xefgSwapChainD3D12InitFromSwapChain(应用 swapchain) → proxy swapchain
        每批：TagFrameConstants(present_id, cd) → SetPresentId(present_id)
              → Present(sync=1 on VRR)
        库：在同一个 Present 调用里提交插值着色器，然后**自己再发 k−1 次 present**
            （非 Intel GPU 上由库自己的高优先级线程提交，进程内不可见）
        每批后：GetLastPresentStatus → framesPresented / frameGenResult（K_fgr_*）
```

### 6.2 关键开关与当前取值

| 开关 | 当前 | 说明 |
|---|---|---|
| `--interp N` | 初始化 3（4x），运行时 `SetNumInterpolatedFrames(k−1)` | 文档 L502：该调用**可能切模型 + 编译着色器** |
| `--mfg-model` | **port**（真实 MFG 模型，model 15→16） | keep2x 在 interp=2 时节奏更差 |
| `--fg-rt-mode` | **raw**（喂实测输入间隔） | 文档 L887：`frameRenderTime` = 输入帧间隔；喂 0 会大面积 `TOO_FEW_FRAMES` |
| `resetHistory` | **只由游戏自己的 `kInputFlagResetHistory` 置位** | 文档 L890：那是给场景切换用的；我们不再把"漏打 tag"当场景切换（0.186 修） |
| XeLL | 必需（文档 L218：没有它 proxy swapchain 无法初始化） | `P_xell ≈ 0.03 ms` |

### 6.3 已知边界（不可控）

- **批内 k 帧的排布由库的 pacing 线程决定**，SDK 无接口指定"整数 vblank"；
- `GetFrameStatistics` / `GetLastPresentCount` 被**转发给原生 swapchain**，且包含插值帧
  → 我们量的"锚点间距"（`M1_mean_vb`）会被采样混叠污染，**不可作为帧间距的判据**；
  可信的是 `M10_presentcount_delta / M1_batches`（每批真正上屏帧数，应 ≈ k）。

---

## 7. 呈现（显示卡）

```text
RUN：有帧 → 立即提交（0.183 起不再等网格）；无帧 → 跳过（交给 VRR）
     下限：距上次提交 ≥ 0.6 × vblank（防止同一 vblank 双提交）
VRR：Present(SyncInterval=1)（每个 Present 等自己的 vblank）
fixed（--df-pace=fixed）：仍按 tick 网格提交
```

---

## 8. 仪表（判据一览，`windows.jsonl`）

| 指标 | 含义 | 正常值（k=2 / k=3） |
|---|---|---|
| `K_pace_period_ms` | 限帧器上限周期 = tick | 16.67 / 25.00 |
| `K_cap_period_ms` | **GPU present 节奏 ≈ I_game**（不是限帧器接受间隔！限帧精度看 producer 日志 `acc_p50`） | 可低于 tick（游戏渲染完在等 credit） |
| `I_game_ms` | **游戏自己的渲染时钟**（不是接受间隔！） | 可低于 tick（游戏渲染完在等 credit） |
| `K_df_batch_ms` / `K_df_out_hz` | 我们的批周期 / 输出率 | 16.67 / 120 |
| **`K_drop_oldest`** | 队列满丢最旧（我们丢的帧） | **0** |
| **`K_skip_empty`** | 该拍没帧 → 跳过（欠供） | 欠供时 >0（正常） |
| **`K_reuse_hold`** | 用上一批补齐（重复帧） | **0** |
| **`K_drop_dup`** | WGC 重复帧被丢 | 0 |
| `K_vrr_skips` | 跳过总次数 | ≈ `K_skip_empty` |
| `M10_presentcount_delta / M1_batches` | 每批真正上屏帧数 | **≈ k** |
| `K_fgr_0/3` | 库的插值结果码（0=成功 3=帧数不足） | 3 应接近 0 |
| `K_1x_mv` / `K_1x_pair` | 逐帧 1X 早退原因（MV / 配对） | 0 |
| `content_ms` | 上屏内容有多旧 | p50 ≈ 45–60 ms，p90 < 200 ms |
| `P_total_ms` | 消费者每批开销 | 6.1（预算 16.67） |

---

## 9. 运行与验证

```text
部署：E:\...\Cyberpunk 2077\bin\x64\ + df_test\
脚本（df_test\）：
  df_00_preflight.bat        部署自检
  df_97_vrrfill.bat          主用：DLAA→Quality→DLAA，各 40 s，--df-queue 3
  df_97_vrrfill_nobp.bat     关闭反压（--df-no-bp）
  df_97_vrrfill_gate.bat     关闭反压 + 消费者侧 slot gate 抽帧
  df_97_vrrfill_tag.bat      插值帧打角标（目视）
  df_97_fill120.bat          贴满模式（out_min=1.00）A/B
  df_98_verify.bat           结果自检
离线套件：tests/df_cap(111) df_beat(191) df_scripts(1212) df_rate/smooth/wave/sandbox/solver/switch
```

当前版本：`dynamic_frame 0.1.194`（源码；producer 二进制待重建）。0.1.193 = producer 移植 OptiScaler `eepy` 精确等待。

---

## 10. 未收敛项与下一步（新对话从这里接）

### 10.1 已确认"非缺陷"的现象

| 现象 | 解释 |
|---|---|
| 渲染卡"显著空闲" | k 的定义：输入被限到 C/k，而卡能跑更高 → 必然空闲（要消除只能提高画质或降 k） |
| `I_game_ms` 低于 tick | 那是**游戏渲染时钟**；它渲染完就在 credit 里等 |
| `M1_mean_vb` 偏高（2.2/3.15） | `GetFrameStatistics` 被转发且含插值帧 → 采样混叠，**不可信** |

### 10.2 仍然存在的观感问题

```text
x3 高负载：顺（credit 不触发，输入间隔来自 GPU）
x3 低负载 / x2：卡（credit 全程生效，输入间隔来自我们的限帧器）
```

0.191–0.193 已把限帧器做成 RTSS/OptiScaler 级精度（绝对累加 + 高分辨率 timer + 末段忙等），
下一轮要判断的是：**是不是 WGC 交付抖动**让库看到不均匀的输入间隔。

### 10.3 决策性的三个数（下一步就看这三个）

```text
① producer 日志 `acc_p50 / acc_p90`（CPU 真实发布间隔）—— 限帧精度（目标 ≈ tick）
   注：`K_cap_period_ms` 是 GPU present 节奏 ≈ I_game，**不代表限帧器**，不要再用它判限帧
② I_arrival_ms     p50 / p90      —— WGC 交付抖动（历史 I_jitter_min ≈ 8.28 ms = 1 vb）
③ K_df_out_hz                     —— 是否稳定 120
```

判读：

| 观测 | 结论 | 下一步 |
|---|---|---|
| ① 精确、② 抖动 ≈1 vb | 抖动在**传输**（WGC 合成节拍量化） | colour 是成本必须项、**恒走 WGC、不能直读环**；只能调 `--wgc-minint` / `--pool` / `--df-queue` 压抖动，或接受，或换后端 |
| ①② 都精确、③ < 120 | 我们仍有丢帧 | 看 `K_drop_oldest`；必要时 queue 3→4 |
| ①②③ 都正常但仍有卡顿 | 库内 pacer | 只剩两条路：接受，或换 FG 后端（`third_party/ffx` 的 FSR3-FG，pacing 可控） |

### 10.4 建议的下一步实现（按优先级）

> **前置事实**：colour **恒走 WGC**（成本必须项）。共享环里**没有** colour，
> "消费者直读环 colour"不是可选项——它要在渲染卡上新增整条全帧传输，成本不可接受。
> 所以"去 WGC"不在路线图内；能动的只有 WGC 的**交付抖动**与库内 pacing。

1. **先确认限帧器精度**：`K_cap_period_ms` 的 p50 ≈ `tick`、p90−p50 ≤ 0.1 ms
   （0.1.193/194 的 eepy 限帧器 + 绝对累加；等待路径与快路径必须是同一条推进规则）。
   若仍有系统性偏大，先查这里，不要动 WGC。
2. **WGC 交付抖动调参（不改架构）**：`--wgc-minint` / `--pool` / `--df-queue` 三者做 A/B，
   目标是 `I_arrival_ms` 的 p90−p50 尽量小；抖动本质是合成节拍量化，只能压不能消。
3. **目视归因**：用 `--fg-debug-tag-interp` 区分是基础帧还是插值帧不齐。
4. **换 FG 后端**：若以上都收敛不了，评估 FSR3-FG（`third_party/ffx`，pacing 可控）作为
   XeSS 之外的后端——这是唯一能绕开库内 pacer 的路。

### 10.5 提醒（给下一个对话的自己）

```text
· 先看数据再改代码：这一路 9 次"机制反噬上游"（0.166/0.167/0.169/0.175/0.184/0.186/0.187/0.188/0.189）
  全部是"辅助机制把基础管线卡住"，而不是算法错。
· 任何"队列/ack 为空就放行"的 early-return 都要当成缺陷（I2 的推论）。
· 任何新的丢/跳过路径都必须有独立计数器（0.190 已补齐 4 个）。
· `M1_mean_vb` 不要用来判断帧间距（转发统计 + 采样混叠）。
· **colour 恒走 WGC（成本必须项），环里没有 colour**：不存在"直读环 colour"这种改法。
· 速率机制是**限帧器**（OptiScaler eepy，绝对累加），不是队列/ack 反压；两处推进规则必须一致。
```

`X` = 被限速的帧数（应 ≈ 游戏原生速率 / (C/k) − 1 的份额），`Y` = 容量/环（实测恒 0）。
