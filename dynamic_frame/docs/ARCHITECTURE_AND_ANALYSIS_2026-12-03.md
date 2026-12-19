# 双卡 MFG 系统：完整算法描述与现状分析

版本基线：`dynamic_frame 0.1.181`（2026-12-03）
适用拓扑：渲染卡（NVIDIA RTX 3080 Ti，游戏所在）+ 显示卡（AMD RX 6750 GRE，XeSS-FG + 呈现）
本文目的：把**控制 / 传输 / FG / 呈现**四条链路完整写清，并给出一次基于真机数据的分析。

---

## 0. 设计目标与不变量

| # | 不变量 | 违反后的症状 |
|---|---|---|
| **I1** | 能力测量 `w` 只在**无反压**时态采集 | 菜单/瞬态值进决策（0.1.134 的 x2 凹陷） |
| **I2** | 输入速率只由**反压上限**决定，任何其它因素不得成为限速者 | 双吸引子（0.159 之前 k=2 锁 71 fps） |
| **I3** | 档位 `k` 只依赖 `w`（`C`、vblank 是常数） | 死区/量化/回差从执行器漏进决策 |
| **I4** | 决策只在**事件**（1X→FG、渲染尺寸变化）发生 | 稳态来回换档（0.1.135 的 60x2↔40x3） |
| **I5** | 换档 = 一次整体重置（≈手工流程"关/开 consumer"） | 旧 plan 残留（0.1.150 前 batch 占 2.7 vb） |
| **I6** | **反压只做上限**：两帧至少间隔 `k·(1/C)`，不规定输出本身的间隔 | 强制网格导致 33 ms 空洞/追赶（0.175–0.178） |
| **I7** | 生产者与消费者之间只有**三个常量/状态**（`k`、`refresh_hz`、`state`），没有测量反馈 | 面板/呈现反拖渲染卡（0.1.162 的 16.89 网格） |
| **I8** | 呈现侧"有多少交多少"，欠供交给 VRR，不补重复帧 | 硬撑 120 导致重复帧 + 卡顿（0.166） |

---

## 1. 系统拓扑

```text
┌──────────────────── 渲染卡（3080 Ti） ────────────────────┐
│  Cyberpunk2077.exe                                        │
│    ├─ dxgi.dll / nvngx_dlssg.dll  = fakerFG.dll（垫片）    │
│    │     · 回答 DLSS-G 可用、代理 swapchain、tag MV/depth  │
│    └─ xess_mfg_producer.dll（生产者）                      │
│          · 三时间戳采集（begin/endw/present）               │
│          · 发布到共享环（colour + MV + depth + 元数据）      │
│          · **反压**：credit（唯一的速率机制）                │
│          · 读取消费者发布的 pace.state / k / refresh_hz      │
└──────────────────────────┬───────────────────────────────┘
                           │ 共享内存环（16 槽）+ 控制页（DfSync）
┌──────────────────────────┴───────────────────────────────┐
│  dynamic_frame.exe（消费者，显示卡）                        │
│    WGC 抓取游戏窗口（colour）→ 共享环配对（MV/depth）        │
│    XeSS-FG proxy swapchain → 插值 → Present                 │
│    时态机 / 决策 / 呈现节拍 / 全部仪表                        │
└──────────────────────────────────────────────────────────┘
```

模块清单（`dynamic_frame/modules/*.inc`，按 TU 顺序拼入）：

```text
010_platform 平台/日志        012_metrics 仪表       013_render_side 渲染侧
020_state_overlay 全局状态     025_input_quirks 输入修正 030_devices_capture_fg 设备/WGC/FG
040_cadence 节拍/规则/诊断     050_shaders 着色器       060_frame_io 帧 IO/jbuf
070_osd 叠加                  080_warp_upsample        085_ui_unblend
090_stream_auto 流自适应       100_convert_warp 颜色转换 110_pair_dump
115_marker 配对协议            118_tag_dump             120_dump_of
130_input_cache               140_frame 单帧主流程      150_probe_mfg MFG 解锁
160_main 主循环 + 控制核
producer/producer.cpp（生产者，~6300 行）· faker_fg/*（垫片与 proxy）
```

---

## 2. 三个时态（消费者独占所有权）

```text
             ┌───────── 事件：1X→FG 边沿 / 渲染尺寸变化 ─────────┐
             ▼                                                  │
  1X ──(want_1x 消失 ≥100 ms)──► MEASURE ──(游戏帧率稳定/8 s 超时)──► RUN
   ▲                                │                                 │
   └──────────── want_1x = 1 ───────┴──────────── want_1x = 1 ────────┘
```

| 态 | 生产者 | 消费者 | 决策 |
|---|---|---|---|
| **1X** | 不限速、不采集 | 直通上屏、k 冻结 | 禁止 |
| **MEASURE** | 不限速、**只在此态采集 w** | 等游戏帧间隔稳定（4 拍极差 <5%） | 一次 |
| **RUN** | **反压生效**（上限 C/k） | 上屏 + 只做呈现 | 禁止 |

代码：`160_main.inc` 的 `s_phase ∈ {kRun, kMeasure, kState1x}`；发布到 `pace.state`。
**门控（`g_df_1x_mode`）只是输入信号**，不直接决定相位；退出 1X 有 100 ms 去抖与 **3 s 最小重测间隔**（`g_df_last_decide_ms`），因此"开菜单/背包"不会触发重新测量。

---

## 3. 决策（唯一的凭据：`w`）

```text
w = endw − begin            渲染卡每输入帧占用 GPU 的时长（ms）
k = clamp( ceil(out_min · C · w / 1000), 2, kmax )        out_min = 0.85
```

- 由 `df_k_from_w()`（`040_cadence.inc`）实现，是**唯一的决策式子**；
- `w` 来自生产者 MEASURE 态的 `work_p50`（`df_gts_*` 三时间戳环，64 帧、跨 fid 拒绝）；
- 事件驱动：一次事件只决策一次，之后 HOLD 到下一个事件（`I4`）；
- 换档：`apply_k()` = 清批间距环 + 网格世代 +1；决策时刻写 `g_df_last_decide_ms`。

历史被删掉的"第二凭据"（都因与 `w` 打架而删除）：试降、输出欠供升档、滞回 `out_min_dn`、每档 `s_w_by_k[]`、饱和判定、`intent_hz`。


---

## 4. 反压（生产者侧，唯一速率机制）

### 4.1 语义（`I6`/`I7`）

```text
允许发布  ⇔  now ≥ s_next
发布之后  ⇔  s_next = now + tick          tick = k · (1 / refresh_hz)
```

- **纯限速器**（容量 1 的令牌桶）：游戏比 C/k 快 → 限到恰好 `tick`；游戏慢 → **一帧不等**；
- 没有绝对网格、没有相位、没有累积、没有重锚（0.179 起；0.174 之前的 `s_due += tick` 与 0.175 的 `max(due+tick,now)` 均已删除）；
- **不等消费者 ack**（0.180 删除 `WaitForSingleObject(ack)`），ack 只用于环回收；
- 豁免：`pace.state ≠ RUN`（1X / MEASURE / 未知）→ 完全不限速（否则配对起不来，0.167/0.169 的教训）。

### 4.2 常量从哪来（`I7`）

```text
pace.refresh_hz = 面板**最大**刷新率（枚举所有显示模式取最大 → 吸附标准档位；--df-refresh 可覆盖）
tick            = QPC_freq / refresh_hz × k      ← 生产者**本地**计算，不读 DWM、不读 VRR
```

`(state, k, period, phase)` 由消费者随 `pace.gen` 一次性发布，生产者**同一次 gen 双读**，避免"新 state + 旧 k"。

### 4.3 等待原因可查（0.181）

```text
df pace: grid=1 tick=16666 us per=8333 us k=2 slots=14 due_off=..us wait[grid=X slot=Y]
                                                                  ↑被限速帧数   ↑容量/环
```

实测 Y = 0（容量从不触发），X/present ≈ 59%（游戏比 60 fps 快）。

---

## 5. 传输（渲染卡 → 显示卡）

### 5.1 三时间戳与能力测量

```text
begin : 首条 ECL 之前       endw : Present 入口（任何等待之前）      pres : Present 时刻
w      = endw − begin       ／ 每帧 GPU 工作，与 credit 无关
```

装配槽 64 + 每槽记 `begin/endw/pres` 的 fid，三者同帧才成样本（0.140）；1X 不采集（0.141）。

### 5.2 共享环与配对

- 16 槽环，每槽：colour（FP16 scRGB）+ MV + depth + 元数据（`frame_id/pub_seq/frame_qpc_ms`…）；
- 消费者 WGC 抓 colour，用 marker payload 的 seq 在环里找同帧 MV/depth（`lock_pair_colour`），结果 `exact / no_slot / ambiguous / unreadable`；
- 连续 `pair-run=2` 才允许进 RUN；`pair-drop=30` 为配对窗口；
- 未验证帧走 **Dispatch early-out**（只出基础帧，不重建 XeFG 状态）。

### 5.3 队列与容量

```text
producer → ring(16) → [ack] → consumer ready(queue) → presenter
queue = 1（VRR 跳过模式：不预取，欠供立刻表现为 skip）
slots = ring_slots − 2（安全边界，只在环将满时阻止发布）
```

### 5.4 传输侧开销（实测 k=2）

```text
P_capture 3.1 ms   P_present 3.3 ms   P_xell 0.03 ms   P_total 6.1 ms（预算 16.67）
T3 pub→present p50 ≈ 79 ms（含 credit 等待与环内排队）

---

## 6. FG 集成（XeSS-FG）

### 6.1 角色

```text
fakerFG.dll（渲染卡进程内，dxgi/nvngx_dlssg 别名）
  · 让游戏相信 DLSS-G 可用；代理 swapchain；把 MV/depth 写进共享环
  · --unlock-mfg：内存补丁把 maxInterpolatedFrames 放开到 4x（keep2x 或 ported 模型）
dynamic_frame.exe（显示卡）
  · xefgSwapChainD3D12InitFromSwapChain(应用 swapchain) → proxy swapchain
  · TagFrameConstants / SetPresentId / SetNumInterpolatedFrames(k−1)
  · SetLatencyReduction(xell) + xellSleep（延迟优化；实测 0.03 ms，可忽略）
```

### 6.2 关键事实（官方开发者指南 `third_party/xess/doc`）

```text
L71 : XeSS-FG 支持所有 VSYNC 与刷新模式（含 VRR）
L151: 非 Intel GPU 上，**呈现 pacing 由库自己的高优先级后台线程**提交到内部高优先级队列
L887: frameRenderTime = **输入帧间隔**（ms），库用它来 sanity-check pacing；可为 0
```

因此"批次内部 k 帧的间距"在进程内不可见 —— 这决定了我们只能控制**每批的提交时刻**，无法控制批内排布。

### 6.3 已实现的开关与实测

| 开关 | 作用 | 实测 |
|---|---|---|
| `--interp N` / `SetNumInterpolatedFrames` | 每批出 N+1 帧 | 生效（out = k/批周期） |
| `--mfg-model keep2x \| port` | 2x 模型复用 / 真实 MFG 模型 | keep2x 在 k=3 上节奏乱；port 待验证 |
| `--fg-rt-mode auto\|quant\|raw\|median` / `--fg-rt 0` | 喂给库的输入帧间隔 | `0` 会让库大面积 `TOO_FEW_FRAMES`（输出塌到 52–63），必须喂真实值 |
| `--fg-debug-tag-interp` | 给插值帧打角标 | 目视判定用 |
| `--fg-scene` | 场景变化阈值（默认库 0.7） | 未采用（会牺牲真场景切换的插值） |

### 6.4 库自报的诊断（0.177 起采集）

```text
K_fgr_0 (SUCCESS) 占多数；K_fgr_3 (TOO_FEW_FRAMES) 在 rt=0 时会爆量
```

---

## 7. 呈现（显示卡）

```text
事件（1X→FG / 尺寸变化）→ MEASURE → DECIDE(k) → apply_k() → RUN
RUN：每个 tick 取一帧 → XeFG 出 k 帧 → Present(sync=1 on VRR)
     没有新帧 → **跳过**（不补重复帧），交给 VRR
```

- 节拍 = 标称 `k·vblank`（0.162 起 VRR 也用网格），但**只作为"何时尝试提交"**；
- `SyncInterval=1`（VRR）：每个 Present 等自己的 vblank，保证一批 k 帧各占 1 个 vblank；
- `--df-vblank`（DwmFlush 相位对齐）实测打平且 +8.3 ms 延迟，已从脚本移除。

---

## 8. 仪表（判据）

| 指标 | 含义 | 正常值（k=2） |
|---|---|---|
| `K_pace_period_ms` | 反压上限周期 | 16.67 |
| `I_game_ms` / `K_cap_period_ms` | 实际接受间隔 | 16.6–16.8 |
| `K_df_batch_ms` / `K_df_out_hz` | 账面批周期 / 输出率 | 16.7 / ~119 |
| `M1_mean_vb` | 锚点帧真实显示间距（vb） | **2.0–2.3**（差额见 §10） |
| `M10_presentcount_delta / M1_batches` | 每批真正上屏帧数 | ≈ k |
| `K_vrr_skips` | 欠供跳过次数 | 0–5/窗 |
| `K_cap_wait_pct` / `wait[grid,slot]` | 被限速的帧比例与原因 | 见 §9 |
| `P_total_ms` / `P_present_ms` / `P_capture_ms` | 消费者每批开销 | 6.1 / 3.3 / 3.1 |
| `K_fgr_*` | 库的插值结果码 | 以 0 为主 |

---

## 9. 现状分析（基于 2026-12-03 的真机数据）

### 9.1 已经收敛的部分（有数据）

| 命题 | 证据 |
|---|---|
| 决策正确 | `w=13.2 → k=2`、`w=22.2 → k=3`；`I_game` 16.6/24.7 与 `tick` 一致 |
| 反压只做上限 | `K_cap_period ≤ pace_period`；`wait[slot]=0`；ack 等待已删除 |
| 无第二个限速者 | `slot gate` 的 `I_slot_drops=0`；`kernel_depth` 惰性；`gpu_wait` 未启用 |
| 时态隔离 | 1X 不采集（`skip1x` 增长）、MEASURE 只 2 次/轮（3 s 去抖）、`K_1x_mv=K_1x_pair=0` |
| 传输健康 | `pair exact=40/40`，`lag 5–6`，`P_total 6.1 ms`（预算 16.67） |
| 呈现不补帧 | `coast/hold ≈ 0`，`K_vrr_skips` 与欠供一致 |

### 9.2 关键发现：渲染卡"异常空闲"= k 的定义，不是额外反压

```text
k=2：dfwait/present = 59% 的帧被限，dfms 平均 5.76 ms
     → 反推游戏原生间隔 ≈ 16.67 − 5.76×0.59 ≈ 13.3 ms ≈ **75 fps**
     → 输入被限到 60 fps，GPU 必然空 ~20%（100×60/75）
```

结论：空闲是"用渲染换插值"的直接代价，**不是缺陷**；要消除它只能提高画质或降 k（k=1 → 75 fps 无插值）。

### 9.3 唯一未收敛项：`M1_mean_vb` 仍偏高

```text
k=2：M1 2.22–2.30（应 2.00–2.01）    k=3：3.14–3.18（应 3.00–3.01）
并且在 sync 0/1、grid/limiter、auto/quant/raw、queue 1/2、keep2x/port 下全部不变
```

已排除：反压、容量、ack、MV/配对、skip、`frameRenderTime`、`--df-vblank`、`xellSleep`。
剩下的解释只有一条（且与官方文档一致）：**批内 k 帧由 XeFG 的内部 pacing 线程排布**，我们无法指定"整数 vblank"。

### 9.4 风险与待办

| # | 项 | 影响 | 建议 |
|---|---|---|---|
| 1 | 库内 pacing 不可控 | `M1` 偏高 ~0.2 vb，轻微顿感 | A/B `--mfg-model=port` 的**节奏**；或评估 `third_party/ffx` 的 FSR3-FG（pacing 可控） |
| 2 | `keep2x` 在 k=3 的节奏明显劣于 k=2 | DLAA 段（多为 k=3）观感差 | 若 port 画质可接受则改默认；否则限制 `--df-k-max 2` |
| 3 | `--unlock-mfg` 是内存补丁 | 合规/稳定性风险 | 已在 `docs/ops/LEGAL.md` 记录，保持"研究用途" |
| 4 | `T3 pub→present ≈ 79 ms` | 端到端延迟偏高 | 与 credit 等待、环深度相关；若要降延迟可减小环深 |
| 5 | `M3_emitted_miss` 非 0 | 库偶尔少出一帧 | 由 `K_fgr_*` 判定原因后处理 |

### 9.5 不建议再动的部分

- 决策式（`df_k_from_w`）与"事件驱动 + 3 s 去抖"——数据支持，且删掉了 9 类第二凭据；
- 反压语义（纯上限 / 本地常数 / state 豁免）——`wait[slot]=0` 证明无额外限速；
- 传输三时间戳与配对——`triples 100%`、`pair exact 40/40`。

---

## 10. 版本演进（关键取舍，一表看完）

| 版本 | 改动 | 结果 |
|---|---|---|
| 0.148 | 三态机 + MEASURE 采集 `w` | 决策有了干净输入 |
| 0.159 | 删除 Little 定律 `in_flight_max` | 双吸引子消失 |
| 0.160 | A 类清理（−9 项），k 只由 w | 代码与设计对齐 |
| 0.164 | 网格钉标称（拒 DWM 漂移） | 输入回到 60.0 |
| 0.170 | 生产者按 `pace.state` 豁免 | 1X 期间不再饿死配对 |
| 0.171 | 生产者本地算 tick（`refresh_hz`+k） | 彻底脱离 DWM/VRR |
| 0.173 | `(state,k)` 原子发布 + 删 SHIFT + 三态隔离 | 换档瞬间无错配 |
| 0.175/0.178 | 网格当作上限 / 回退为要求 | 二者都不是正解 |
| 0.179 | **纯限速器** | 反压语义定稿 |
| 0.180/0.181 | 删除 ack 等待 + 等待原因计数 | 确认无隐性限速 |

---

## 11. XeSS-FG 机理精读（官方 1.3 开发者指南）与 VRR 结合分析

本节全部结论都标注了文档行号（`third_party/xess/doc/xess_fg_developer_guide_english.md`）。

### 11.1 执行时机与数据流

```text
应用 Present(proxy swapchain)
   → 库在**同一个 Present 调用里**提交插值着色器（L1016）
   → 库自己再发 k−1 次 present（文档 L61："issues several present calls for every
     application-rendered frame with smooth presentation pacing"）
前提：必须在 Present **之前**调用 xefgSwapChainSetPresentId（L1020-1024），
      否则"可见伪影或跳过插值"。
```

由此可确定：**批内 k 帧的提交完全由库负责**，应用只能决定"何时开始这一批"（= 我们的 tick），这与我们 `frames.jsonl` 里"批内间距不可见"的结论一致。

### 11.2 谁能决定速率：`SetNumInterpolatedFrames` 的代价

```text
L444-470  最大插值数在**初始化时**固定，运行时可用 SetNumInterpolatedFrames(1..max) 调整
L500      "**By default, XeSS-FG will produce the maximum configured number of interpolated frames**"
L502-506  "This call may be expensive (**XeSS-FG may switch to a different model and trigger
           shader compilation**), so we recommend using it only as a response to a user
           changing the graphics settings."
```

我们的实现是"初始化取 max（4x），运行时 `SetNumInterpolatedFrames(k−1)`"。**每次换档（k=2↔3）都可能触发模型切换 + 着色器编译** —— 这解释了：
- 换档后短时间内 `K_fgr_3`(TOO_FEW_FRAMES) 的突增；
- k=3 段（interp=2）节奏明显劣于 k=2 段（interp=1，就是原生 2x 模型）。

### 11.3 波动输入：库怎么处理

| 机制 | 文档依据 | 含义 |
|---|---|---|
| **批内排布** | L61、L151（非 Intel GPU 上由库的**高优先级后台线程**提交 present） | 库会把一批 k 帧摊在它认为合适的 vblank 上 |
| **pacing 的输入信号** | L887-889（`frameRenderTime` = 输入帧间隔，非 Intel 上"can use"它 sanity-check，且**将来废弃**） | 它对输入波动的"理解"只来自这个值和它自己观测到的 present 间隔 |
| **场景突变** | L890-895（`resetHistory`：场景切换/瞬移时由**应用**置位，跳过当前帧插值） | 库**不负责**检测切镜；不置位就会跨切镜插值（伪影/疑似跳帧） |
| **插值失败** | L1032-1046（`GetLastPresentStatus.frameGenResult`） | 库会明示原因码（我们 0.177 起采集 `K_fgr_*`） |

**结论**：库对"波动输入"的平滑能力是**有条件的** —— 前提是应用给出的 present 节奏稳定，且 `frameRenderTime` 反映真实输入间隔。它不会把一个抖动的提交节奏变成均匀输出；它只保证"每批 k 帧按自己的 plan 摊开"。

### 11.4 与 VRR 的结合：谁跟谁

```text
L71-72  XeSS-FG 支持所有 VSYNC 与刷新模式（含 VRR）
L151    非 Intel GPU：库用自己的高优先级队列提交 present
```

于是链条是：

```text
我们的 tick（提交时刻）
   → 库的 pacer（批内摊帧 + 提交）
      → 扫描输出（vblank）
         → VRR 面板跟随"实际扫描的节奏"
```

**VRR 跟的是库的输出，不是我们的 tick，更不是渲染卡。** 因此：

- 渲染卡侧只要"不超过 C/k"，就一定不会拖累 VRR（这一点 0.179/0.180 已经做到，`wait[slot]=0`）；
- 面板最终刷新率 = 库摊出来的输出速率；如果我们每批提交稳定、批内摊得均匀，VRR 就稳定；
- **不存在"VRR 反压渲染卡"的路径**（I7），唯一的耦合已经在 §4 断掉。

### 11.5 一处**重要更正**：`M1_mean_vb` 不可当作"真实帧间距"

```text
L1157-1175  Implementation Details:
  GetFrameStatistics / GetLastPresentCount 被**直接转发给原生 swapchain**，
  "will report statistics that include both application-rendered and generated frames"，
  GetLastPresentCount 每次 Present 可能 +2/+3/+4。
```

也就是说：

- 我们每批（每调用一次 Present）采一次 `GetFrameStatistics.SyncQPCTime`，拿到的是"**最后一次被扫描的帧**（可能是上一批的插值帧）"的时间；
- 库的提交是**异步**的，采样点与"这一批的锚点"并不对齐 → 相邻两次采样差会时不时变成 3 vb；
- 因此 `M1_mean_vb = 2.22 / 3.15` **很可能主要是采样混叠（aliasing），而不是画面真的多出 0.2 vb**。

正确的量化方式（文档 L1040-1046 建议）是用 `framesPresented` 计数：

```text
每批上屏帧数 = M10_presentcount_delta / M1_batches      ← 实测 1.97 / 2.90（≈ k）✔
```

结论：**"帧数"是可信的（≈k），"间距"不可信**（受转发统计 + 异步提交污染）。要判断是否真的顿挫，应改为：

1. 固定采样频率（例如 10 Hz）采样 `GetLastPresentCount`，用**每秒上屏帧数**的方差衡量；
2. 或直接用 `--fg-debug-tag-interp` 目视（插值帧角标）。

### 11.6 VRR 下的提交方式：文档示例用 **tearing(0)**，我们用 **sync=1**

```text
L253/L754/L1027  所有示例都是  Present(0, DXGI_PRESENT_ALLOW_TEARING)
```

文档给 VRR 的推荐是 **SyncInterval 0 + ALLOW_TEARING**（立即翻转，由库负责摊帧），而我们在 VRR 下用的是 `SyncInterval=1`（0.176 起）。两者都可以工作，但含义不同：

| 方式 | 语义 | 风险 |
|---|---|---|
| `1`（当前） | 每个 Present 等自己的 vblank | 应用与库**竞争** vblank，批内排布可能被打断 |
| `0` + tearing（文档推荐） | 立即提交，由库的 pacer 独占排布 | 若库摊得不均，会出现 tearing/忽长忽短（需要 VRR 吸收） |

这解释了为什么"sync 0 / sync 1 我们两种都试过、`M1` 都不变"——因为 `M1` 本身在混叠，而不是两种方式真的等价。

### 11.7 XeLL 是强制项（不是可选优化）

```text
L218-232  "XeSS-FG proxy swap chain will fail to initialize without XeLL context.
           Frame generation will be disabled if XeLL is not initialized and enabled."
           "Latency reduction solutions other than XeLL are not supported."
L248      应用必须给 XeLL marker 和 XeSS-FG present id 用**同一个 frame id**
```

我们已经在做（`xellAddMarkerData` + `xellSleep`，同一 `present_id`），且实测 `P_xell = 0.03 ms`。

### 11.8 由本节得出的行动项

| # | 行动 | 依据 |
|---|---|---|
| **A1** | **修掉 `M1` 的度量口径**：用 `GetLastPresentCount` 按固定频率采样，报"每秒上屏帧数的方差"；不再用每批 `SyncQPCTime` 差 | L1157-1175 |
| **A2** | 换档时避免频繁 `SetNumInterpolatedFrames`：把 interp 固定为 max，用**其它手段**调输出率？不可行 → 改为**只在必要时切换**，并接受切换瞬间的一次编译 | L500-506 |
| **A3** | 在场景切换/传送时置 `resetHistory`（我们目前没显式置位） | L890-895 |
| **A4** | A/B 文档推荐的 `Present(0, ALLOW_TEARING)`（VRR + 立即翻转），配合 A1 的新口径判断 | L253/L754/L1027 |
| **A5** | 把 `K_fgr_3` 与"换档时刻"做时间对齐，验证 A2 的假设 | §11.2 |


```
