# 全系统指标清单：还缺哪些数据、怎么采、怎么用

> 目的：把**整个链路**（游戏 → 渲染卡 → 传输 → 消费卡 → FG → 显示）里值得量化、
> 但目前**只在某一行日志里出现过一次或者根本没采**的信号整理成一份可执行的清单，
> 让后续的统计和算法迭代有统一口径，而不是每换一个问题就加一个计数器。
>
> 与 [`FG_OUTPUT_METRICS.md`](FG_OUTPUT_METRICS.md) 的关系：那份文档只覆盖**输出侧**
> （L0–L4、M1–M22）。本文是全系统，输出侧只引用不重复。
>
> 采集点（`→` 是数据流，`[n]` 是本文的编号组）：

```text
[E] 环境/配置 ──────────────────────────────────────────────┐
                                                          │
游戏进程                                                    │
  渲染 + Evaluate ──[I] 输入语义/节奏──► fakerFG ──[C] 主卡开销──┐
                                              producer ──[T] 传输──┤
                                                                  ▼
                                                          消费进程
   WGC/colour ──[P] 采集与解码 ──[F] FG 调用 ──[D] 显示 ──[K] 控制
        │              │                              │
        └──[Q] 离线内容质量（dump/回放）───────────────┘
[X] 事件流（贯穿所有层：hitch / timeout / reset / gap / occlusion / session）
```

---

## 0. 原则与结论先行

1. **采集一次，派生多次**：把**原始序列**和**运行清单**存下来，任何聚合（p50/p99、
   直方图、比率）都能离线重算。现在的问题是相反的：每个结论都被算成一个数写进日志，
   原序列丢了，所以"这次比上次顺吗"永远说不清。
2. **EMA 只给控制用，不用于分析**。控制面需要平滑，分析需要分布。日志里
   `g_copy_wait_ema` 这种值不能当结论，必须同时留 p50/p95/p99 和 n。
3. **每个量必须带三件事**：单位、口径（**S** 提交 / **D** 显示 / **I** 输入 / **P** 提供方自报 /
   **C** 主卡成本 / **T** 传输）、分母（每秒、每帧、每 1000 张输出）。
4. **最大的三个空白**（按价值排序）：
   - **主卡侧我们自己造成的额外时间只测到一个 `copywait`**，没有逐流字节数、没有 codec
     编解码耗时 → "6% 预算"无法按流拆账，也就无法决定砍哪条流；
   - **消费侧每帧成本只有总和**，`work` 里混着 MV 解码、upsample、UI unblend、patch —
     **无法判断 16–25 ms 里到底是谁**，而这是 `60/2x` 的唯一硬障碍；
   - **没有 GPU 时钟/功耗/PCIe 链路** → 同配置两次跑出不同成本时无法解释，
     算法迭代会追着测量噪声跑。
5. 另外，`--dump` / `--tag-dump` / `--ui-dump` 已经把离线内容质量所需的数据抓到了，
   **缺的只是把它们变成指标**（EPE / FG gain / 时序单调性）。

---

## 1. 编号与状态约定

| 组 | 范围 | 归属进程 |
|---|---|---|
| `E` | 环境、版本、配置、硬件 | 两侧 |
| `I` | 输入语义与节奏（游戏给的） | 游戏 |
| `C` | 渲染卡开销（我们加的） | 游戏 |
| `T` | 传输（槽、fence、字节、codec） | 两侧 |
| `P` | 消费侧采集/解码/合成 | 消费 |
| `F` | FG 调用契约 | 消费 |
| `D` | 显示（M1–M4、M9 见输出文档） | 消费 |
| `K` | 控制面（M15–M19 见输出文档） | 消费 |
| `X` | 事件 | 两侧 |
| `Q` | 离线内容质量 | 离线 |

状态：**✅** 已有可用聚合 · **🟡** 只在文本日志里/不完整 · **❌** 完全没有。

---

## 2. E — 环境与配置（没有这层，任何两次运行都不可比）

| # | 信号 | 来源 | 状态 | 用途 |
|---|---|---|---|---|
| E1 | 版本 / 协议 / git hash / 工具链 | `manifest.json`（发布时）；运行时应打印一行 | 🟡 只有发布包有 | 结果归属 |
| E2 | 两侧完整生效配置（ini + 命令行） | consumer `GetCommandLineW`、producer `fakerFG.ini` | 🟡 分散在启动日志 | 复盘/AB 对齐 |
| E3 | 消费 GPU 名/vendor/device/VRAM | `030_devices_capture_fg.inc:138` | ✅ | 环境分组 |
| E4 | **驱动版本** | DXGI `CheckInterfaceSupport` / NVAPI | ❌ | 性能/兼容归因 |
| E5 | 面板标称刷新率 vs **实测周期** | DWM `qpcRefreshPeriod`（`g_refresh_hz`） | ✅ 标称；🟡 实测未比 | V 的正确性 |
| E6 | Windows build / DWM 合成开关 / HDR / 位深 / 色彩空间 | DXGI output desc + DWM | ❌ | 画质/延迟归因 |
| E7 | **GPU 时钟、功耗、温度、占用** | NVAPI / D3DKMT | ❌ | 成本可复现（同配置 2× 差异的常见原因） |
| E8 | **PCIe 链路速率/宽度** | D3DKMT / NVAPI | ❌ | 传输预算上限 |
| E9 | CPU 型号/核数/亲和性 | `GetNativeSystemInfo` | ❌ | CPU 侧抖动归因 |
| E10 | 游戏 exe 名/版本、DLSS/XeFG/XeLL DLL 版本 | 进程 + 模块 | 🟡 部分（`libxess_fg version`） | 兼容矩阵 |
| E11 | 分辨率/渲染比例/上采样器/UI 模式 | 两侧配置 | 🟡 | 分组 |

> E7 是**最容易被忽视但最值钱**的一条：同一台机器、同一配置，GPU 从 1.9 GHz 掉到
> 1.5 GHz，消费侧每帧成本会涨 25%，于是 `k` 的选择、"60 档拿不到 2x"的结论全都变。

---

## 3. I — 输入语义与节奏（游戏实际给了什么）

| # | 信号 | 来源 | 状态 | 用途 |
|---|---|---|---|---|
| I1 | 每 Evaluate 间隔（CP2077 ≈3.3 次/真实帧） | `MgpuFgFrame.seq` 时间戳 | 🟡 未统计 | 识别"一帧多次 Evaluate"，避免把它当帧间隔 |
| I2 | 每真实帧的发布间隔 `frame_time_ms` | producer EMA | ✅ | 控制面 T |
| I3 | 声明语义：`MultiFrameCount/Max`、`Reset`、`TargetFrameRate`、资源掩码、InvertX/Y、`MvecInvalidValue` | 本次 A2/A4/A9/A10 已接 | ✅ 读取；🟡 未入统计 | 语义正确性 |
| I4 | 每帧哪些流真的存在（`g_copied_mask`） | producer | ✅ | "MV 缺失"类问题 |
| I5 | **游戏声明的 reset / scene cut 次数** | `fg_flags & Reset` | 🟡 只有取用，无计数 | 把残影归因到"游戏切场景"还是"我们跳帧" |
| I6 | 输入抖动分布（每帧间隔） | `g_game_ring[16]` | ✅ 中位数；🟡 无原始序列 | 判断 `T` 是否可信 |
| I7 | 游戏侧限帧器目标（Reflex/RTSS/引擎） | 不可直接读；`TargetFrameRate` 是代理 | 🟡 | 区分"游戏慢"与"我们压" |
| I8 | **内容变化强度**（场景是否在动） | 无 | ❌ | 静止画面下的 judder 不该计入；也用于场景切换检测 |

> I8 可以用消费侧已有的 128×72 下采样（`--dump` 里就有能力）算一个 0..1 的"运动量"，
> 成本几乎为 0，却能把"节奏问题"和"内容问题"分开。

---

## 4. C — 渲染卡开销（我们必须守住 6%）

| # | 信号 | 来源 | 状态 | 用途 |
|---|---|---|---|---|
| C1 | 我们导致的游戏队列等待 | `g_copy_wait_ema/max`（`producer.cpp`） | ✅ | 主卡额外时间**唯一**的现有度量 |
| C2 | **逐流字节数**（MV/depth/colour/UI/HUDless，编码前后） | 尺寸×格式可算；未记 | ❌ | 6% 拆账、决定砍哪条流 |
| C3 | **codec 编码 GPU 耗时** | `fr_encode` dispatch 前后时间戳 | ❌ | 判断"编码 vs 拷贝"谁更贵 |
| C4 | 每帧 producer CPU 时间（记录+提交） | 可测，未分项 | ❌ | 主卡 CPU 抖动 |
| C5 | 环占用 / `no_safe_slot` / publish skip | `g_publish_skips`（`:2566`） | 🟡 只计数 | 回压/环深是否够 |
| C6 | record dropped / replaced / seqdedup | 5 s 报告（`:3901`） | ✅ | 输入是否被我们自己丢 |
| C7 | 拷贝队列 / DMA 队列使用与失败 | `:2303`、`:2337` | 🟡 仅启动日志 | 传输路径健康 |
| C8 | **渲染卡 GPU 总占用变化**（开/关 FG） | 需外部（PresentMon/GPU-Z）或 D3DKMT | ❌ | 验收 6% 的唯一硬证据 |

> C1 与 C2 的关系：`copywait` 是**结果**，字节数是**原因**。只有两者都有，才能回答
> "为什么这次 copywait 从 1.2 ms 涨到 3.4 ms"。

---

## 5. T — 传输（槽位、fence、codec）

| # | 信号 | 来源 | 状态 | 用途 |
|---|---|---|---|---|
| T1 | 三条链路时延（pub_age / gpu→wait / present→ack） | `DfSync.link[]` | ✅ p50/p99/max | 已落地 |
| T2 | 槽位年龄 / 复用距离 | `frames[].pub_seq` 与 consumed | 🟡 可算未记 | 环深是否够（`no_safe_slot`） |
| T3 | codec 压缩率（编码字节 / 原始字节） | 无 | ❌ | 带宽账；`LOSSLESS_TRANSPORT` 的验收 |
| T4 | codec 解码耗时（消费卡） | 无 | ❌ | 消费侧 16–25 ms 归因 |
| T5 | **bit-exact 验证通过率**（MV 100%、depth 重建误差） | `fr_codec` 可做，未常态化 | 🟡 | 画质回归 |
| T6 | 共享内存实际占用 / 槽数 | `mapping_size` | ✅ | 部署校验 |
| T7 | fence 建立/等待次数与失败 | 部分 | 🟡 | 跨卡同步健康 |
| T8 | 传输是否被 consumer 的 ACK 卡住 | `bp_timeout/s`、`pending` | ✅ | 回压语义 |

---

## 6. P — 消费侧采集、解码、合成

| # | 信号 | 来源 | 状态 | 用途 |
|---|---|---|---|---|
| P1 | capture / work / present / throttle / wait / copywait / colour / inputs / cq / of / xell / fg / age | `breakdown:`（`:2571`） | ✅ | 现状主力 |
| P2 | **逐 pass 拆账**：MV 解码、depth 解码、prepare/upsample、UI unblend、UI patch、tag | 都在 `work` 里，未分 | ❌ | **`60/2x` 的唯一硬障碍就是这里** |
| P3 | ready 队列深度分布 | `g_df_ready_depth` | 🟡 只有瞬时值 | 平滑度/延迟取舍 |
| P4 | coast / 1X / pair miss / slot drop / gap / reset 计数 | 分散 | 🟡 | 失败账本（M12） |
| P5 | 进程 CPU%（全部线程） | `proc:` | ✅ | CPU 侧抖动 |
| P6 | 输入被我们自己丢：到达丢弃 / paced 路径被更新的帧顶替 | `g_arr_drops`、`g_pace_skips` | 🟡 计数在，未入窗/未按原因分 | 区分"游戏没给"和"我们丢了" |
| P7 | 纹理池/描述符/显存占用 | 无 | ❌ | 长跑泄漏 |
| P8 | `--dump` / `--tag-dump` / `--ui-dump` 产物 | 已有 | ✅ | 离线质量 |

> P2 是这份清单里**最该先做**的一条：现在 `work` 是一个 5–10 ms 的黑盒，
> 而"把 consumer 每帧压到 ≤16.7 ms"只能靠知道这 10 ms 里谁占大头。

---

## 7. F — FG 调用契约

| # | 信号 | 来源 | 状态 | 用途 |
|---|---|---|---|---|
| F1 | 请求 k / 实际 `framesPresented` / `xNmiss` | `:2049-2057` | ✅ | 欠发检测 |
| F2 | tag 失败次数与原因 | `fg_tag_result()` | 🟡 只打印前 8 条 | 失败账本 |
| F3 | `SetNumInterpolatedFrames` 拒绝/延迟 | `g_cad_fail` | 🟡 | 换档成本 |
| F4 | XeLL sleep 时长 / marker 数 | `g_ms_xell` | ✅ sleep；🟡 marker | 延迟归因 |
| F5 | **每次换档的实际输出张数损失**（switch loss） | 无 | ❌ | 决定能否逐帧切 k（`NoteSwitchLoss` 的实测输入） |
| F6 | present id 单调性 / 重复 | `g_present_id` | 🟡 | XeLL 契约 |

---

## 8. D / K / X / Q

- **D（显示）** 与 **K（控制）** 见 [`FG_OUTPUT_METRICS.md`](FG_OUTPUT_METRICS.md) §3，
  本次不重复；那边缺的是接线，不是设计。
- **X 事件流**（建议统一成一个 `events.jsonl`，现在散落在各处的 logf）：
  | 事件 | 现状 |
  |---|---|
  | HITCH（提交间距异常） | 🟡 上限 60 条 |
  | credit timeout / bp 超时 | ✅ 计数 |
  | 跳帧（`pub_gap`）/ reset | ✅ 本次新增 |
  | pair miss / degraded / hard reset | 🟡 分散 |
  | 遮挡/失去前景（`fgwin`、`hittest`） | 🟡 每窗值 |
  | 会话切换 / consumer 重启 | 🟡 |
  | 适配器丢失 / device removed | 🟡 |
  | 分辨率/格式变化（重建） | 🟡 |
  | ini/命令行变更 | ❌ |
- **Q 离线内容质量**：`--dump` 已有 colour/MV/depth；缺
  **EPE / FG gain / 时序单调性** 三个指标（见输出文档 §6）。

---

## 9. 数据 schema（一次运行 = 一个目录）

```text
runs/<stamp>-<game>-<mode>/
  run.json          # E 组 + 预期值 + 结论标签，一次写入
  windows.jsonl     # 每统计窗口一行（现有所有聚合，QPC 窗口）
  frames.jsonl      # 每批次一行（输出文档的 trace，P3）
  events.jsonl      # 稀疏事件（X 组），带 severity
  dump/             # 可选：--dump / --tag-dump / --ui-dump 产物
  logs/             # 两侧原始日志（保留，便于回溯非结构化细节）
```

### 9.1 `run.json`（最小必填）

```json
{"schema":"df-run-1",
 "t_start":"2026-11-27T22:40:00+08:00","duration_s":120,
 "mode":"c-target","args":["--mode 3x","--df-presenter","--df-queue 2"],
 "env":{"gpu_render":"RTX 3080 Ti","gpu_consumer":"RX 6750 GRE",
        "driver":"...","panel_hz":120.002,"measured_hz":119.998,
        "win":"22631.4460","hdr":true,"bits":10,"pcie":"4.0 x8",
        "core_clocks":{"render_mhz":[1905,1905],"consumer_mhz":[2400,2400]},
        "cpu":"i9-11900KF","cores":8},
 "config":{"stream_percent":150,"transport_slots":16,"ui_mode":4,"queue":2,
           "quality_cap":0,"gpu_wait":false,"vblank_anchor":false},
 "versions":{"consumer":"0.1.0","producer":"v34","faker":"...","xefg":"1.3.1",
             "protocol":"v35","git":"df7f2cc0"},
 "expect":{"k":[3,4],"C":120,"input_target":[40,30]},
 "verdict":null}
```

**关键点**：`expect` 是**运行前**写下的期望（算法意图），`verdict` 是**运行后**填的
结论。没有 `expect`，统计就只能看"数值大小"，无法判断"对错"。

### 9.2 `windows.jsonl`

一行 = 现有 `breakdown:` + `out:` + `out2:` + `df credit:` + `df sync:` + 新增
`out3:`（输出文档 M1–M9）+ 新增 `cost:`（C2/C3/P2）。字段名直接用指标编号做前缀，
例如 `"M6_q_meas":0.0,"C2_mv_bytes":14745600,"P2_unblend_ms":1.8`。
**窗口时长必须用 QPC**（现在 `GetTickCount64` 有 15.6 ms 量化）。

**R 组（渲染卡侧，2026-11-28 03:45 起）** —— 见
[`dynamic_frame/docs/DESIGN_RENDER_SIDE_2026-11-28.md`](../../dynamic_frame/docs/DESIGN_RENDER_SIDE_2026-11-28.md)：

| 字段 | 含义 | 来源 |
|---|---|---|
| `R1_gpu_3d_p25/p50/max` | 游戏 pid × 渲染卡 LUID 的 3D 引擎利用率（0..1） | PDH `\GPU Engine(*)\Utilization Percentage` |
| `R2_gpu_copy_max` | Copy 引擎利用率（我们跨卡拷贝的开销） | 同上 |
| `R3/R4/R5_vram_*_mb` | 显存已用 / 预算 / 回落到内存 | `IDXGIAdapter3::QueryVideoMemoryInfo` |
| `R6_c_in_ms` / `R7_f_cap_hz` | 每输入帧 GPU 成本 / 渲染卡容量（用 p25，只会低估） | 派生 |
| `T3_pub_to_present_p50_us` / `_p95_us` | **捕获 → Present** 的延迟：消费端 Present 时刻 − 该帧 producer 的 `frames[].frame_qpc_ms`。这是"我们能控的那半段"，阶段 A（深度约束）的直接判据（`K_pending` 只能说队列多深，T3 说玩家等了多久） | 消费端 |
| `G1_ours_gpu_ms` / `G1_ours_gpu_max` | **我们的 DIRECT 列表的 GPU 时间**（timestamp query 包住 convert + MV/depth 重建 + 拷贝 + tag；XeFG 自己的插值量不到）。这是 A11 / "每张必须赚 30%" 缺的那个量——此前 `c_out` 只有 CPU 0.13 ms | 消费端（013 的 query heap） |
| `F6_status_<code>` | XeFG `GetLastPresentStatus` 的结果码直方图（ok / old_driver / too_few_frames / id_mismatch / missing_status / size_mismatch / other） | 消费端 |
| `F6_frames_presented` | 本窗 `framesPresented` 之和（= XeFG 说它实际出了几张）；与 `M1_batches × k` 比即可发现"静默吞帧" | 消费端 |
| `M10_presentcount_delta` / `M10_refreshcount_delta` | DXGI `GetFrameStatistics` 的 `PresentCount` / `SyncRefreshCount` 增量。交叉验证"DXGI 实际看到几次 present"与"多少次刷新" | 消费端 |
| `V4_mv_b0..b7` / `V4_mv_samples` / `V4_mv_mag` | **运动能量直方图**：`|mv|` 的 UV 幅度分 8 桶（0.001/0.0035/0.0075/0.015/0.03/0.06/0.115/0.25），窗口内累计；`V4_mv_mag` 是桶中心加权均值 | 消费端（upsample_joint 同一次 dispatch 里累加，CPU 读差值） |
| `T3_p2p_n` | 本窗的 T3 样本数（0 = 没有可用帧时间戳） | 消费端 |
| `K_f_cap_hz` / `K_f_cap_src` | 控制器当窗用的 `f_cap` 与它的来源（0 none / 1 probe / 2 median / 3 gpu_p95）。把"决策"和"实测 hold"放进同一条时间轴，不用再从日志里猜 | 控制器 |
| `K_fg_off` | 1 = 走 1x（`SetEnabled(0)`，关掉帧生成） | 控制器 |
| `K_kernel_depth` | 阶段 A 的深度硬边界（0 = 关） | 控制器 |
| `K_bp_wait_us` | 生产者侧的 `bp_wait_us_ema`：这一窗里"我们让游戏等"的平均时间。`waitShare = K_bp_wait_us/1000 / T_ms`，>0.15 表示我们在限流（OptiScaler 的判据；实测 0.44–0.49 = 节流中，0.10 = 游戏自己是瓶颈） | 生产者 → 共享页 |
| `R6_c_in_p95_ms` / `R7_f_cap_p05_hz` | 同上但用 **p95**（最坏 5% 的帧）—— 决策约束 ② 用的就是这一对（`L_r = c_in_p95 · f_render / 1000 ≤ 1`，2026-11-28 A 组 1a） | 派生 |
| `R1_gpu_3d_p95` | 3D 占用的 p95，用来核对上面那对的分子 | 派生 |
| `R8_clock_mhz` / `R9_temp_c` / `R10_power_w` | 渲染卡时钟/温度/功耗 | NVML（`LoadLibrary("nvml.dll")`，取不到就不写） |
| `R11_cpu_bound` | 1 = GPU 不忙且 credit 没在压 → 帧率不是 GPU 决定的 | 派生 |
| `R12_rs_samples` | 本窗 L 采样数（**0 = PDH 不可用**，其余 R 字段缺失） | 计数 |

### 9.3 `frames.jsonl`（每批次）

见输出文档 §4 P3。额外补三列：`mv_bytes`、`work_ms_split`（P2 的分项）、`clock_mhz`。

### 9.4 `events.jsonl`

```json
{"t":12.34,"kind":"hitch","sev":"warn","gap_ms":41.7,"why":"present","k":3,"slot":7}
{"t":48.10,"kind":"gap","sev":"info","skipped":1,"pub_seq":640}
{"t":61.02,"kind":"k_switch","sev":"info","from":3,"to":4,"reason":"cost|c-target"}
```

### 9.5 命名/单位/空值

- 单位后缀：`_ms`、`_us`、`_vb`、`_bytes`、`_pct`、`_hz`。
- 口径前缀：`M*` 输出、`C*` 主卡成本、`T*` 传输、`P*` 管线、`I*` 输入、`F*` FG、`K*` 控制。
- **空值就是 `null`，不要用 0 冒充**（0 是一个合法测量值，缺失不是）。

---

## 10. 从原始序列到决策指标（派生表）

| 派生指标 | 由哪些原始量算 | 服务哪个决策 |
|---|---|---|
| 主卡额外开销 % | `C1 copywait` + `C3 codec ms` + `C4 cpu` / 游戏帧时间 | 砍哪条流 / 是否开 codec |
| 每流带宽 GB/s | `C2 bytes` × 输入 fps | 是否降 `StreamPercent` / 换格式 |
| 消费侧成本构成 | `P2` 各 pass / 帧 | 能否 `60/2x`；先优化哪个 pass |
| 成本利用率 | `P1 total` / (`k`·V) | 禁升 k（A11） |
| 失败账本 / 1000 输出 | `P4` 各类 / 输出张数 | 平滑度归因 |
| 端到端延迟 | `D SyncQPCTime − I frame_qpc` | 手感验收 |
| 队列延迟占比 | `T1` + `K pending` | 队列深度取舍 |
| FG 效率前沿 | `Q FG gain` vs `P 成本` | 什么时候关 FG 更好 |
| 可复现性 | `E7 clocks` + `E4 driver` | 解释两次跑的差异 |

---

## 11. 成本预算（采集本身不能变成问题）

| 位置 | 红线 | 做法 |
|---|---|---|
| 主卡（游戏进程） | **不增加 GPU 工作**，CPU <0.1 ms/帧 | 只读计数器/时间戳；**禁止 readback**；`GpuClock` 1 Hz |
| 消费卡 | <1 ms/帧 CPU，<0.5% GPU | 时间戳 + 每窗聚合；trace 用 buffered 写 |
| 磁盘 | <10 MB/s | `frames.jsonl` ≈ 每帧 300 B × 60 = 18 KB/s；dump 才大 |
| 日志 | 不改现有上限 | 事件流稀疏；`HITCH` 已限 60 条 |

> **一条硬规矩**：任何在主卡上需要 `Map()` 或 fence wait 的采集都不做 ——
> `TRANSFER_V2 §11`（Dumb Producer）和 6% 预算已经把这个选项排除了。

---

## 12. 不采集 / 要小心

| 项 | 原因 |
|---|---|
| 原始纹理默认落盘 | 26–130 MB/帧；只在 `--dump N` 显式开启 |
| 每帧全量 JSON（含所有字段）长期开 | 体积可控但无必要；默认只写 `windows.jsonl` |
| 玩家输入/窗口标题等内容 | 与算法无关，且涉及隐私 |
| 跨适配器 fence 的 `GetCompletedValue()` 轮询 | 已实测会把游戏拖到 60 ms（`HANDOFF §9.6`） |
| 用 `GetTickCount64` 做窗口/间隔 | 15.6 ms 量化；一律 QPC |
| EMA 当统计量 | 只给控制用；分析要原始序列 |

---

## 13. 落地顺序

| 批 | 内容 | 依赖 | 成本 |
|---|---|---|---|
| **0**（先做，纯日志） | `run.json` + `events.jsonl` + 把 `win`/`secs` 换 QPC + 生效配置一次性 dump | 无 | 半天 |
| **1** | **P2 消费侧逐 pass 拆账**（P2 是 `60/2x` 的关键） | 无 | 1 天 |
| **2** | C2 逐流字节 + C3 codec 耗时 + C4 producer CPU；P4 失败账本 | 无 | 1 天 |
| **3** | 输出侧 P1/P2（`out3:`）—— 见 `FG_OUTPUT_METRICS §7` | 批 0 | 半天 |
| **4** | `frames.jsonl` trace + 离线 Q（EPE/FG gain） | 批 0/3 | 1–2 天 |
| **5** | E7 GPU 时钟/功耗、E8 PCIe 链路 | NVAPI/D3DKMT | 1 天 |

---

## 14. 一次完整采集之后能回答的问题（验收）

- 4K/40/3x 的 `q_meas`、`Alternatives`、`BudgetError` 各是多少？（今天答不了）
- 消费侧 16–25 ms 里，MV 解码 / upsample / UI unblend / UI patch 各占多少？（今天答不了）
- 主卡那 6% 里，MV / depth / colour / UI / codec 各占多少字节、多少 ms？（今天答不了）
- 50 fps 被回压到 40 时，**是游戏的帧时间涨了还是我们的 copywait 涨了**？
- 60 档拿不到 2x，是"单张输出成本 > 8.33 ms"还是"k 被选错"？（前者有 M18，后者有 M19）
- 这次画质比上次差，是 MV 语义（Invert/MvecInvalidValue）还是 UI patch？
- 同一配置两次跑出 20% 差异，是时钟/驱动/温度吗？

---

## 15. 一句话

> 我们缺的不是"再多几个计数器"，而是**三层原材料**：运行清单（E）、
> 原始时间序列（`frames`/`windows`）、失败事件流（X）。
> 有了这三层，上面所有指标都能离线重算；没有它们，每加一个结论就要再跑一次实验。
> 最优先的两笔：**消费侧逐 pass 拆账（P2）** 和 **主卡逐流字节（C2）** ——
> 它们分别对应"60/2x 的硬障碍"和"6% 预算的黑盒"。

---

## 16. 落地记录（2026-11-27）

消费侧新增模块 **`modules/012_metrics.inc`**（采集底座，紧跟 `010_platform` 包含），
producer 侧内联 C 组采集。四个目标 `build.sh all` 全部 exit 0，无新增 C4189/C4101。

### 16.1 默认开启、零配置

每次运行自动建 `<dynamic_frame.exe 目录>\metrics\<stamp>\`：

| 文件 | 内容 | 成本 |
|---|---|---|
| `run.json` | E 组：版本、协议、GPU 名、刷新率、生效配置（render/out 尺寸、k/kmax/quality-cap/queue/vblank/gpu-wait/probe/backpressure）、`expect`（运行前意图） | 一次写 |
| `windows.jsonl` | 每统计窗口一行：I/P/F/K 组 + **L1 输出节奏**（M1/M2/M5–M9、M3/M4）+ **P2 逐 pass 成本** + **P4 失败账本** + F5 switch loss | 每 ~40 帧一行 |
| `events.jsonl` | `k_switch` / `gap` / `reset` / `tag_fail` / `hitch` | 稀疏 |

可选 `--metrics-frames`：再加 `frames.jsonl`（每批次一行，含 `content_ms`/`sync_qpc_ms`/
`sync_refresh`/`phase`/`out_vb`）。`--no-metrics` 全关。

producer 侧：`xess_mfg_producer_metrics.jsonl`（与 `<modexe>_mfg_producer.log` 同目录），
约 5 s 一行：C2 逐流未压缩字节 MB/s + C4 每帧 CPU（avg/max）+ C1 信用等待次数。

### 16.2 这一轮真正补上的"原来拿不到"的数

| 编号 | 现在能拿到 | 实现 |
|---|---|---|
| **M1/M2** | 每个 Present 的显示间距（SyncRefreshCount / SyncQPCTime） | `140_frame.inc` 里每 Present 一次 `GetFrameStatistics` → `dm_note_present_sample` |
| **M3/M4** | 实发张数 vs 请求、刷新预算守恒 | 同上 + `OutputCadence` |
| **M5–M9** | 整数间距分布、q_meas、CV、交替、最长游程、短批次 | `mgpu_output_stats.h`（38 checks） |
| **P2** | MV 解码 / depth 解码 / prepare / UI unblend / UI patch / tag 各自耗时 | 六处 QPC 包裹，`dm_cost_add` |
| **P4** | coast / 1X / pair miss / degraded / slot drop / gap / reset，每 1000 输出 | 七处 `dm_ledger_add` |
| **F5** | 换档/欠发的实际张数损失 | `OutputCadence::EmittedMiss` |
| **C2** | colour / MV / depth / UI 各自的未压缩字节 MB/s | producer `dm_note_publish_bytes` |
| **C4** | 每帧 producer CPU（游戏 Present 线程上的总量） | producer `MgpuProducerPresent` 外层 QPC |
| **E1/E2** | 运行清单（版本 + 生效配置 + expect） | `dm_run_json` |
| **X** | 事件流（换档/跳帧/reset/tag 失败/HITCH） | `dm_event` |

顺带修掉的指标缺陷：**窗口时长改用 QPC**（`report_window_s()`，`060_frame_io.inc`），
`vblanks = win × refresh` 与 `show=` 不再有 15.6 ms 量化误差。

### 16.3 本轮明确未做（需要外部 API 或离线工具）

| 编号 | 原因 |
|---|---|
| E4 驱动版本 | 需要在 030 里保留 `IDXGIAdapter` 对象再 `CheckInterfaceSupport`；改动面小但不在本轮范围 |
| E7 GPU 时钟/功耗、E8 PCIe 链路 | 需要 NVAPI / D3DKMT，且要在游戏进程内安全采样 |
| C3 codec 编码 GPU ms、T3 压缩率 | 需要在 encode dispatch 前后插 GPU timestamp query（会影响 batch） |
| C8 渲染卡总 GPU 占用 | 只能外部（PresentMon / GPU-Z）或 D3DKMT |
| I8 内容变化强度 | 需要一次 readback（违反主卡零处理）→ 只能在离线 dump 上做 |
| Q EPE / FG gain | 需要 Python 后处理脚本，输入是 `--dump` 产物（下一批） |

> 结论：**今天起，一次默认运行就会留下 run/windows/events 三份可离线复算的数据**，
> 加上 producer 的 C2/C4；剩下的是"需要硬件或离线工具"的少数几项，已逐条标注原因。

---

## 17. 第二轮落地（2026-11-27，补齐剩余数值项）

### 17.1 本轮新增

| 编号 | 现在能拿到 | 实现 |
|---|---|---|
| **E4** | 消费卡 UMD 驱动版本 `a.b.c.d` | `030_devices_capture_fg.inc` 里 `IDXGIAdapter::CheckInterfaceSupport`（启动一次），进 `run.json` 的 `env.driver` |
| **E6** | 色彩模式（0 HDR10+2020 / 1 HDR10 / 2 SDR） | `run.json` 的 `env.colour_mode` |
| **E9** | CPU 型号（cpuid 品牌串）+ 逻辑核数 | `run.json` 的 `env.cpu` / `env.cores`（不引入 advapi32） |
| **P3** | ready 队列深度**分布**（`P3_q0..q7`） | `dm_note_queue_depth()`，在 presenter 更新 `g_df_ready_depth` 处采样 |
| **T2** | 环内最旧→最新发布的距离 `T2_slot_age_max` | 窗口里扫 `frames[].pub_seq` |
| **F3** | `SetNumInterpolatedFrames` 被拒次数 `F3_refused` | 窗口快照 `g_cad_fail`（原来只在 cadence 分支打印） |
| **I5** | 游戏自己声明的 reset 与"我们跳帧导致的 reset"分开 | 账本新增 `P4_reset_game_per1k`（`P4_reset_per1k` 仍是合计） |
| **C3** | codec 编码的 **CPU** 成本（µs/次） | producer 在 encode `Dispatch` 前后 QPC → `C3_encode_cpu_us_avg` |
| **I1** | 每秒 Evaluate 次数（CP2077 ≈3.3×真实帧） | producer 复用 `g_record_in` 的窗口增量 → `I1_evals_per_s` |
| **Q** | MV 质量离线指标（符号/尺度/重投影误差） | 新脚本 `scripts/metrics_mv_quality.py` |

### 17.2 离线 MV 质量脚本

```bash
python3 dynamic_frame/scripts/metrics_mv_quality.py <dump_dir>          # 数值分析（需 numpy）
python3 dynamic_frame/scripts/metrics_mv_quality.py <dump_dir> --check  # 只校验解析层（无需 numpy）
```

对每对相邻帧做**重投影一致性**：`delta_px = mv(p) × mv_scale`（来自 `fNN_meta.txt`），
用 `colour[i]` 反投影到 `colour[i+1]`，比较亮度差。脚本会同时评估四种假设
（符号 ±、尺度 `meta`/单位），**最小误差的那个就是真实约定**：

- 正确约定误差明显更低 → 输入 MV 健康；
- `unit_plus` 胜出而 `meta_*` 都差 → `mv_scale` 用错了；
- `plus` 胜出而当前代码按 `minus` 用 → 符号反了（正好对应 A3 的 `InvertXAxis/Y`）；
- 四种都接近 → MV 与颜色不是同一帧（配对/传输问题），不是符号或尺度问题。

`--check` 只用 `struct` 读 header/meta，本机（无 numpy）已验证：
```
frame  colour                 mv                 meta
0      64x64 fmt 10           missing            missing
1      64x64 fmt 10           64x64 fmt 34       mv_scale=1.00000000,1.00000000
check ok: headers readable, 2 frames
```

数值通道需要 `numpy`。本机 `python3` 没有，但 **conda base 有**（`$HOME/miniconda3/bin/python`，
numpy 2.0.1）——`tests/metrics_mv_quality/run.sh` 会自动找带 numpy 的解释器；
找不到时只跑 `--check` 并打印 `SKIP numeric`。

### 17.2.1 自检结果（合成 dump，三种情况必须分开）

```bash
bash tests/metrics_mv_quality/run.sh
python: /home/cainiao/miniconda3/bin/python
mv_ok          winner=meta_plus    err=0.00000 (want meta_plus)
mv_scale_bad   winner=unit_plus    err=0.00000 (want unit_plus)
mv_sign_flip   winner=meta_minus   err=0.00000 (want meta_minus)
3 case(s), 0 failure(s)
```

三个用例分别构造为：
- `mv_ok`：UV 存储 + `mv_scale=64` + 右移 2px → `meta_plus` 误差 0；
- `mv_scale_bad`：数据已经是像素（mv=2）但 meta 谎报 `scale=64` → 只有 `unit_plus` 有 0 误差
  （`meta_*` 会算成 128px，误差 0.0305）；
- `mv_sign_flip`：mv 存了反号 → `meta_minus` 有 0 误差（`meta_plus` 0.0617）。

这就是这个脚本在实机上的三种用途：**确认约定正确 / 发现 mv_scale 错了 / 发现符号反了**；
如果四种假设误差都接近，则结论是"MV 与颜色不是同一帧"，与符号、尺度无关。

### 17.3 仍然是"只能外部测"的项（结论不变）

| 编号 | 为什么 |
|---|---|
| E7 GPU 时钟/功耗/温度 | NVAPI（N 卡）/ ADL（A 卡）各自一套结构体；本轮没引入，避免为了一个数把厂商 SDK 拖进 DLL |
| E8 PCIe 链路速率/宽度 | D3DKMT 未文档化结构，风险高于收益 |
| C8 渲染卡总 GPU 占用 | **2026-11-28 修正：可以测**。PDH 的 `\GPU Engine(pid_<pid>_luid_<hi>_<lo>_phys_<n>_eng_<m>_engtype_3D)\Utilization Percentage`（任务管理器用的就是这一组）在进程内可读，给的是"进程 × 引擎"的占用 —— 对本项目比"整卡"更有用（我们只关心游戏自己）。见 [`DESIGN_RENDER_SIDE_2026-11-28.md`](../../dynamic_frame/docs/DESIGN_RENDER_SIDE_2026-11-28.md) §3 |
| 显存用量/预算（原不在表内） | 也**可以测**：`IDXGIAdapter3::QueryVideoMemoryInfo(Local/NonLocal)`，微秒级。它是 P1（长跑 Present 阻塞 2 s）最直接的嫌疑指标 |
| T3 codec 压缩率 / C3 的 **GPU** 耗时 | 需要在 encode dispatch 前后插 timestamp query 并回读（会改变 batch 与主卡行为） |
| T5 bit-exact 通过率 | 需要一次回读比对，属离线 gate |
| I8 内容变化强度 | 需要回读画面（违反主卡零处理）；只能在 dump 上算 |
| Q 的 FG gain / EPE | 需要**生成帧**，进程内不可见；只能采集卡或 PresentMon，或用 `nr-record` 那类离线回放体系 |

> 结论：**进程内可测的数值指标已经全部接线**。剩下 8 项全部是"需要厂商 API / 回读 /
> 外部工具"的，已逐条写明原因，不再有"能测但没测"的空档。
>
> **2026-11-28 追加**：上面这条结论对 C8 与"显存用量"不成立 —— 两者都能在进程内测，
> 只是一直没接。它们正是"渲染卡侧闭环"缺的那一块，见
> [`DESIGN_RENDER_SIDE_2026-11-28.md`](../../dynamic_frame/docs/DESIGN_RENDER_SIDE_2026-11-28.md)。

> 采集频率 1 Hz 足够，成本 ~0。
