# dynamic_frame v2 设计（lock_frame 基建 + 单卡 FG 控制律）

> 状态：**设计（2026-11-27）**。本文取代
> [`DYNAMIC_FRAME_DESIGN.md`](DYNAMIC_FRAME_DESIGN.md) 的“基线选 consumer v22 / 颜色入槽”方案，
> 也取代 [`COLOUR_TRANSPORT_V22.md`](COLOUR_TRANSPORT_V22.md) 中“WGC 必须删除”的结论。
>
> 代码基线：**`lock_frame` 1.3.3 / 共享协议 v34**（`fakerFG` + `xess_mfg_producer` +
> `lock_frame.exe` + UI mode 4）。不重做数据面；只新增消费端的**控制与调度层**。
>
> 一句话：**把单卡 FG 的 present 队列/回压/固定 k 语义搬到双卡 consumer，
> 用 lock_frame 已证明的采集、传输、配对、颜色与 UI 合成作为底座。**
>
> 外部参考审阅：**DLSS-G 输入契约 / 一次真实帧的 count 次调用 / bypass 降级 /
> discontinuity 标记 / 测速定义** 见 [`ANR_FG_REFERENCE.md`](ANR_FG_REFERENCE.md)；
> 本文 §3/§6 的控制律不受其影响（ANR 不含 pacer）。

---

## 0. 结论先行

1. **传输不重做。** 当前 `lock_frame` 的 WGC 颜色 + producer MV/depth + marker 配对，
   实测匹配率 **99.8%**；渲染卡额外开销（不含 FG 管线启动的必需成本）**约 5%**。
   旧结论“WGC + MV 跨卡异步配对必然 reset、必须改 color-in-slot”**废弃**。
2. **dynamic_frame 是独立工作空间 + 独立代码。** 新建 `dynamic_frame/`，拥有自己的
   consumer / producer / fakerFG / UI / build / release / 协议命名；**不与 lock_frame
   共享模块、二进制或共享内存命名**。lock_frame 只作为“已验证基建”的参考快照。
   第一版新增的控制/调度层：
   - 有界 **ready-frame 队列**（深度 1–2）；
   - **vblank presenter**（固定输出节拍、coast/drop 有界）；
   - **秒级 `k` 控制器**（C-target：`k=ceil(C/f)` + 滞回 + 切换成本学习）；
   - **游戏进程内的输入回压（v1 必需）**：producer 在 Present 侧按 consumer 的
     消费信用等待，复刻单卡 FG 的队列回压（见 §9）。
3. **不逐帧换 k。** 每次 `SetNumInterpolatedFrames` 在这份 pacer 上约等于丢 1 张输出；
   k 只在 0.5–1 s 的 epoch 边界变化，带驻留/滞回。只有实测 switch loss ≈ 0 才允许
   carry+hold 的逐帧方案。
4. **输出目标是面板上限 R，但倍率只是上限。** v1 用 producer 回压把输入压到
   `C/k`，输出恒为 C；30–50 的 k：
   - 30–40 → k=4，压到 30（4x；`quality-cap 3` 时 3f=90–117）；
   - 40–60 → k=3，压到 40（3x；120）；
   - 60–120 → k=2，压到 60（2x；120）。
   代价是 4x 画质/输入被限速；`quality-cap 3` 是显式取舍，不是“全 120 且零代价”。
5. **单卡 FG 的平滑来自四件事：** present 队列吸收抖动、Present 回压限制输入、
   固定 k 不换档、显示端固定 vblank。双卡 consumer 目前四点都缺，所以
   dynamic_frame 补队列/presenter 和 producer Present 回压（v1 必需），k 用慢控制。

---

## 1. 变更说明：哪些旧结论作废

| 旧文档/结论 | 处理 | 新口径 |
|---|---|---|
| `DYNAMIC_FRAME_DESIGN.md` §2：基线选 `src/xess_mfg_consumer`（v22 颜色入槽），不用 lock_frame | **作废** | 基线改为 **lock_frame 1.3.3 的已验证基建**；WGC 颜色 + producer MV/depth + marker 配对 |
| 旧 `--df` 模式 / 共享 lock_frame modules | **作废** | **新建 `dynamic_frame/` 工作空间**；复制基建后独立演进；不链接、不共享模块/二进制 |
| producer 回压列为 P4 可选 | **修改** | **v1 必做**：Present 侧按 consumer 消费信用等待（§9） |
| `COLOUR_TRANSPORT_V22.md` §1：WGC 到达不稳定、必然 reset、必须删除 WGC | **作废** | 当前实测 **99.8% 配对**；WGC 路径保留。核心目标改为**降低渲染卡开销**，不是删除 WGC |
| 旧 dynamic_frame：固定倍率是产品不变量 | **修改** | “目标输出 + k 上限”；k 是慢控制变量，默认 epoch |
| 旧 dynamic_frame：`slot_ms = m*1000/C`、槽驱动、同槽只留最新 | **保留思想** | 作为 presenter 的“输出槽”保留；但队列里放的是**已完成输入**，不是 WGC 捕获帧 |
| `--out-clock` 直接缓存 WGC 捕获帧 | **不采用** | 缓存会破坏 prefetch；presenter 只消费**已拷贝/已配对**的 ready frame |
| 逐帧 Bresenham / fill | **不默认** | switch loss ≈1 张输出；只在 `NoteSwitchLoss ≈ 0` 时作为 A/B |
| MFG + VRR | **不采用** | 两个闭环互相追；VRR 只在 FG 关闭/1X 时可用 |

> 旧 `DYNAMIC_FRAME_DESIGN.md` 里仍然有效的部分：输出硬上限由“槽数量”保证、
> 同槽只留最新、迟到相位浮动、空槽不推进、`frameRenderTime` 必须与批次跨度一致。
> 这些被吸收进本文 §6/§7，但**不再要求颜色入槽**。

---

## 2. lock_frame 已经证明的基建（dynamic_frame 直接复用）

### 2.1 组件与职责

| 组件 | 已证明的能力 | dynamic_frame 是否改 |
|---|---|---|
| `fakerFG.dll` | DLSSG 输入车道、`MgpuFgFrame` 采集、marker、Present 钩子、UI tag / HUDless | 默认不改；§9 的 Present 回压复用该路径 |
| `xess_mfg_producer.dll` | MV/depth codec、跨卡槽、fence/ACK、StreamPercent、UI patch mode 4、consumer 判活 | 默认不改；只增加可选控制字段（§9） |
| `lock_frame.exe` | WGC 颜色、marker 精确配对、颜色拷贝/转换、输入解码、upsample、UI unblend、XeFG tag、OSD/报告 | **fork 到 `dynamic_frame/` 后独立修改** |
| `lock_frame_ui.exe` | 安装、配置、启动、诊断 | fork 为 `dynamic_frame_ui.exe`，独立配置/日志/安装流程 |

### 2.2 当前实测基线（作为设计输入）

| 项 | 数值 | 出处 |
|---|---|---|
| 配对率 | **99.8%**（用户实测；发布包日志常见 `pair: exact=40 no_slot=0`） | 用户提供 / `RELEASE_NOTES_1.3.3.md` §5 |
| 渲染卡额外开销 | **约 5%**（不含 FG 管线启动的必需成本） | 用户提供 |
| MV / depth 码流 | MV **100% 比特精确**；depth **150% + 消费端联合重建** | `RELEASE_NOTES_1.3.3.md` §4 |
| 传输槽 | `TransportSlots=16`（4..32），4K 映射约 1.0 GB | `RELEASE_NOTES_1.3.3.md` §2.2 |
| UI 合成 | mode 4 patch，`UiStats=60`、`UiSynthThreshold=2`、hard edge、LUT 92%/帧 | `RELEASE_NOTES_1.3.3.md` §2.5 |
| UI 渲染卡开销 | patch-only 约 **2.5pp**（旧 mode 5 约 3pp） | `RELEASE_NOTES_1.3.0.md` |
| 4K/40/3x 基线 | `pair exact=40 no_slot=0`、`xN=3.00`、`out 120/120`、`wait=0`、`slow/timeouts=0` | `RELEASE_NOTES_1.3.3.md` §5 |
| 已知边界 | 4x 画质/边缘模糊带；`no_safe_slot` 需 24/32；WGC 到达抖动；队列深度 1；无回压 | `RELEASE_NOTES_1.3.3.md` §7 |

### 2.3 数据流（保持 lock_frame 现状）

```text
游戏（渲染卡）
  fakerFG（DLSSG lane / marker / UI tag / Present 钩子）
  producer（MV+depth codec、UI patch、槽位、fence/ACK）
        │ 共享环（16 槽）
        ▼
consumer（插帧卡）
  WGC 颜色 → marker 配对 → 本地拷贝/解码 → upsample → UI unblend
        → XeFG tag/present → 显示
```

dynamic_frame **不改变**这条数据面；只在 consumer 的“本地拷贝/解码完成”之后，
增加一个 ready-frame 队列与 presenter（§7）。

### 2.4 分层定位：lock_frame 的贡献 vs dynamic_frame 的新增

| 层 | lock_frame 已证明 | dynamic_frame |
|---|---|---|
| 数据获取 | fakerFG DLSSG lane、marker、相机/jitter/MV/depth/UI tag | 复用，不改 |
| 传输 | producer codec、16 槽、fence/ACK、`StreamPercent` | 复用，不改 |
| 配对 | 四角 marker + `seq12/ms12` 精确匹配（99.8%） | 复用；瞬时 miss 用 coast 替代 1X |
| 颜色 | WGC 捕获 + 本地拷贝/转换（渲染卡零成本） | 复用，不改 |
| UI 合成 | producer mode 4 patch + consumer LUT/unblend | 复用，不改 |
| 调度 | WGC 到达驱动、深度 1、`--pace` 可选 | **ready 队列 + vblank presenter** |
| 控制 | 固定 2x/3x/4x + `--fg-rt-mode auto` + slot gate | **C-target `k=ceil(C/f)` + quality-cap/no-bp + switch loss** |
| 输入节拍 | 游戏侧锁帧建议；`--lock` 可选兜底 | 目标输出反推输入；producer Present 队列信用回压（v1） |

一句话：**lock_frame 交付了“除控制算法外的全部基建”；dynamic_frame 只补控制与调度。**
这里的“复用”指 **fork 后保持行为**，不是链接/共享 lock_frame 代码。

---

## 3. 单卡 FG 控制律提炼

单卡 FG（DLSS-G / XeFG）能做到“30–50 输入仍平滑”，不是因为它把输入变成了稳定 40，
而是因为：

| 机制 | 单卡 | 双卡 consumer 现状 | dynamic_frame 对策 |
|---|---|---|---|
| **present 队列** | 2–3 帧队列吸收渲染抖动；显示端每 vblank 取一张 | WGC 到达 → 拷贝 → Present，捕获直接驱动显示 | 新增 ready-frame 队列 + vblank presenter |
| **Present 回压** | 队列满时阻塞游戏 Present，把 50 fps 压回 40 | 不能阻塞游戏；只能丢/慢 | **producer/fakerFG Present 队列信用（v1）** |
| **固定 k** | epoch 内不变，避免换档损失 | 固定 3x + `rt auto`；无慢控制 | k 以 epoch 变化，带滞留；默认不逐帧 |
| **显示时钟** | 面板固定 vblank，渲染是 slave | 捕获是 master，显示是 slave | presenter 以 vblank 为 master |
| **Reflex/XeLL** | 对齐提交相位，压低队列振荡 | consumer 只能管自己的提交 | 复用 XeLL 标记；可选 producer 侧对齐 |
| **VRR** | MFG 时关闭 | 未启用 | 保持关闭 |

**要抄的：** 队列、presenter、epoch k、回压、固定显示节拍。  
**不要抄的：** 逐帧 k 切换、out-clock 缓存 WGC 捕获帧、MFG + VRR、无界队列。

---

## 4. 目标、非目标与不变式

### 4.1 目标

1. 输入在 30–50 fps（以及自由渲染 50–70）波动时，输出**尽量贴住** `C = min(R, --df-cap)`；
2. 感知平滑：长保持率 `q` 低、无连续长 hold、无内容跳变；
3. 延迟有界：队列深度可配，默认不劣于 lock_frame + 1 帧；
4. 画质可接受：默认 `k ≤ 3`，4x 只在短时跌落或用户显式允许；
5. 渲染卡开销不高于当前 5% 基线（不含 FG 启动必需成本）；
6. 配对率维持 ≥99.5%，UI 合成不退化。

### 4.2 非目标

- 不重做颜色传输（不要求 color-in-slot）；
- 不追求 `xN` 恒为整数；`xN` 只作诊断；
- 不做逐帧动态倍率（除非 switch loss 实测≈0）；
- 不在 MFG 开启时使用 VRR；
- 不改变 producer 的 MV/depth codec 与 UI patch 数据面（除非单独 A/B）。

### 4.3 不变式

| 编号 | 内容 | 由什么保证 |
|---|---|---|
| **DF-INV-1** | 任意窗口 `presented ≤ C·Δt + 1` | presenter 每槽最多交一批；超出槽的输入在拷贝前丢 |
| **DF-INV-2** | 输出间距是整数 vblank；`C=R` 时目标 1 vb/张 | `frameRenderTime = k·m·V`（paced）或 `max(k·m·V,T_est)`（unpaced） |
| **DF-INV-3** | 队列深度 ≤ Q（默认 2），延迟不随运行时长增长 | ready-frame 队列有界；超深丢最旧并 ACK |
| **DF-INV-4** | 无新输入时最多 coast N 次，不 reset history | presenter 的 coast 计数；`g_reuse_frame` 路径 |
| **DF-INV-5** | 丢帧在拷贝/解码前发生，并立即 ACK | slot gate + `colour_seq` 水位 |
| **DF-INV-6** | k 只在排空后的 batch 边界变化，默认 ±1 | epoch + 驻留 + `NoteSwitchLoss` |
| **DF-INV-7** | 配对率 ≥99.5%；瞬时 miss 用上一组有效 MV/depth coast，不 1X | `g_pair_degraded` + 连续失败阈值 |
| **DF-INV-8** | UI/颜色路径与 lock_frame 一致；不新增渲染卡全屏 pass | 复用 mode 4 patch / WGC 颜色 |

> `q = |slots − k·m| / (k·m)` 只作诊断与策略代价，不直接控制丢帧；
> 控制丢帧的是“槽数量/输入目标”，不是 q 的瞬时估计。

---

## 5. 架构

### 5.1 独立工作空间与线程/队列

```text
dynamic_frame/（独立源码树、独立构建、独立发布）
  游戏进程（渲染卡）
    render → dynamic_frame 的 fakerFG/producer → dynamic_frame 共享环
                                   │  （独立 mapping 名 + 独立协议 magic）
                                   │
───────────────────────────────────┼────────────────────────────────
  dynamic_frame.exe（插帧卡）
    capture thread (WGC)
        → marker pair → slot gate → 本地 color/MV/depth 拷贝/解码
        → ready-frame queue（新，深度 Q=1/2）
                                   │
    presenter thread（新）         ▼
        每 vblank tick：
          pick OLDEST ready frame（FIFO，保持内容顺序）
          → epoch 控制器(k) → XeFG tag/present
          → 无帧：coast（复用上一组，不 reset）≤ N
          → 积压 > Q：丢最旧 + ACK
                                   │
    UI thread / OSD / 统计（沿用 lock_frame 的结构，独立实现）

  回压：consumer 写 df_presented_seq/df_copied_seq/df_queue_target/df_heartbeat
        producer 在 Present 侧按“未呈现队列满”等待（§9）
```

关键点：

- **独立进程/二进制/共享内存命名**：不与 lock_frame 互相 attach；配置、日志、profile 也独立；
- **capture thread 与 presenter thread 分离**：WGC 抖动不再直接决定 Present 时刻；
- ready-frame 队列里放的是**已配对、已拷贝/解码**的帧，不是 WGC 捕获帧；
- presenter 的 tick 优先用 **DXGI waitable object / DwmFlush 锚定 vblank**，QPC 只做超时；
- UI patch 在 ready frame 上完成（或 presenter 侧复用上一帧 patch），保持 mode 4；
- `gpu_throttle` 仍等待上一批退休；presenter 的 tick 不被 capture 阻塞。

> 实现顺序：M2 可以**先在同一线程用定时等待实现 presenter**（capture 仍同步执行），
> 避免一次性引入 D3D12 多线程状态；M3 再把 capture/present 真正拆线程。
> 这与 lock_frame 的单翻译单元结构兼容，回退也简单。

### 5.2 队列策略

| 队列/信用 | 深度 | 超深处理 | 说明 |
|---|---|---|---|
| WGC frame pool | 4（现有） | 排空取最新 | 不把它当延迟队列 |
| ready-frame queue | **Q=1（低延迟）/ 2（平滑）** | 丢最旧 + ACK | dynamic_frame 的唯一弹性来源 |
| publication ring | 16（现有） | `no safe slot` 时丢/等 ACK | 生产端信用窗口 |
| **in-flight publications** | **`df_queue_target`=1–2** | producer Present 等待 | 单卡 FG 式回压；由 `df_presented_seq` 计量 |

默认建议：

- `--df-latency low`：Q=1，presenter 与 lock_frame 延迟同级；
- `--df-latency smooth`：Q=2，最多多等 1 个输入间隔（25–33 ms），换更少的 hold；
- 不允许 Q>2（会显著增加延迟，且不能解决持续欠供）。

### 5.3 与 lock_frame 的差异

| 维度 | lock_frame | dynamic_frame |
|---|---|---|
| 主循环 | WGC 到达驱动，深度 1 | **presenter vblank 驱动 + ready 队列** |
| 倍率 | 固定 2x/3x/4x | **C-target 选 k（4/3/2）**，k 是慢变量 |
| 输入目标 | 游戏侧锁帧（建议值） | 目标输出反推输入；producer Present 队列信用回压（v1） |
| 欠供 | sag（3×f） | 优先 coast/降 k/降 C，按策略 |
| 超供 | slot gate 丢到 40 | presenter 槽 + 输入目标；丢在拷贝前 |
| 观测 | xN/out/pair | **q / hold run / switch / content age** 为主 |

---

## 6. 控制算法

### 6.1 记号

```text
R = 面板刷新（120 Hz）
V = 1000 / R（8.333 ms）
C = min(R, --df-cap)              // 目标输出，默认 R
T = 稳健输入间隔（producer frame_qpc_ms 的 p50，必要时 p20）
slots = T / V
k = 每个真实输入帧的输出张数（2..J）
m = 每张输出的间距（vblank），目标 C=R 时 m=1
J_eff = min(J_dll, J_user, floor((T - o) / c))
         J_dll = maxSupportedInterpolations + 1
         o = 每批固定开销；c = 单张输出在插帧卡上的成本
q = |slots - k*m| / (k*m)
输出 ≈ C = R / m；输入目标 ≈ C / k = R / (k*m)
```

### 6.2 k 的选择（C-target）

```text
f_est = 1000 / T_est                  // p50 of producer frame_qpc_ms
k_want = ceil(C / f_est)              // 能到 C 的最小 k
k = clamp(k_want, 2, J_eff)
input_target = C / k

if input_target <= f_est * 1.02:      // 能到 C
    producer 回压到 input_target；输出 = C
else:                                  // cap-limited（J*f < C）
    不回压；输出 = k * f_est；日志/OSD 明确
```

- v1 取 `m=1`（目标 `C=R`）；`m>1`/降 C 的 q 优化留 v1.1。
- k 只在 epoch（0.5–1 s）或连续 2 个窗口跨档时变化；40/60 边界留 ±2–5% 死区。
- 30–40→k=4/target30；40–60→k=3/target40；60–120→k=2/target60。
- 4x 是 30–40 的画质代价；`quality-cap 3` 时 30–39 输出 3f（90–117）。

> 这就是单卡 FG 的形态：**k 决定目标输入率，Present 回压把游戏压到该速率，
> 输出恒为 C**；不是“3×原始输入再靠面板丢”。
>
> 跨 40/60 档时 input_target 会跳（30↔40、40↔60），输出仍 C；这是整数 k 的代价，
> 用滞回避免抖动，不能消除一次内容速度跳。要内容速度连续只能用 no-bp fallback。

### 6.3 策略（v1 默认：C-target）

| 策略 | 是否回压 | k | 输出 | 用途 |
|---|---|---|---|---|
| **C-target（默认）** | **是** | `ceil(C/f_est)` | **C** | 30–120 fps；4x 用于 <40 |
| **quality-cap 3** | 是（≥40）/否（<40） | `≤3` | 40+→C；<40→3f | 不要 4x |
| **no-bp fallback** | 否 | `floor(C/f_est)` | k·f（≤C） | 回压不可用/实验 |

**C-target 的规则：**

```text
k_want = ceil(C / f_est)
k = clamp(k_want, 2, J_eff)
input_target = C / k
if input_target <= f_est * 1.02:  → 回压到 input_target，输出 C
else:                             → cap-limited，不回压，输出 k·f_est
```

- 30–40 fps：k=4，input_target=30，回压到 30，输出 120（**4x**）；
- 40–60 fps：k=3，input_target=40，回压到 40，输出 120（3x）；
- 60–120 fps：k=2，input_target=60，回压到 60，输出 120（2x）；
- 25–30（J=4）：k=4，target=30 但 f<30 → cap-limited，输出 4f；
- <40（J=3，禁 4x）：k=3，target=40 但 f<40 → cap-limited，输出 3f。

> 这不是“3×原始输入再丢帧”，而是单卡 FG 的队列语义：**k 决定目标输入率，
> Present 回压把游戏压到该速率，输出恒为 C**。4x 是 <40 fps 的画质代价。

### 6.4 30–50 fps 的三种口径（R=120）

| 输入 | C-target（默认） | quality-cap 3 | no-bp fallback |
|---|---|---|---|
| 30 | 4x，压到 30 → **120** | 3x → 90（cap） | 4x → 120 |
| 32 | 4x，压到 30 → **120** | 3x → 96（cap） | 3x → 96 |
| 35 | 4x，压到 30 → **120** | 3x → **105**（cap） | 3x → 105 |
| 40 | 3x，压到 40 → **120** | 3x → 120 | 3x → 120 |
| 45 | 3x，压到 40 → **120** | 3x → 120 | 2x → 90 |
| 50 | 3x，压到 40 → **120** | 3x → 120 | 2x → 100 |
| 60 | 2x，压到 60 → **120** | 2x → 120 | 2x → 120 |

> C-target 在 30–50 全部输出 120；代价是 30–40 用 4x、且输入被压到 30/40。
> quality-cap 3 在 30–39 只能 3f（90–117），这是“不要 4x”的明确取舍。
> no-bp fallback 是回压关闭/旧 producer 时的旧行为，只作 A/B。
> **C-target 只在 `df_caps.bit0=1` 且心跳有效时启用**；否则自动 no-bp。

### 6.5 自由渲染 50–70

- `k=2` 时 `input_target = 60`；输入 50–70：
  - 50–60：输出 100–120，不丢；
  - 60–70：输出 120–140，必须丢到 60（slot gate），或 `k=3` 丢到 40；
- `k=3` 时 `input_target = 40`；50–70 要丢 20–43%，内容步进大；
- 50–60：k=3，input_target=40，回压到 40，输出 120；
- 60–120：k=2，input_target=60，回压到 60，输出 120；
- >120：k=2，target=60，压到 60；若要 1:1 直通，另开 `--no-fg`。
- 如果用户要“始终 120”，则 `k=3` + 输入锁 40 或 `--df-pace-input`（§9）。

### 6.6 `frameRenderTime`

| 模式 | 取值 | 说明 |
|---|---|---|
| paced（presenter 槽驱动） | `k·m·V` | 一批正好占 `k·m` 个 vblank；输出间距 `m·V` |
| unpaced（输入驱动/fallback） | `max(k·m·V, T_est)` | 按真实间隔摊开；k 固定时即 lock_frame v30 的 `max(plan, median)` |
| cap-limited | `T_est` | **不要**用 `k·V` 反压输入（I4） |

> 规则：**frameRenderTime 描述的是这一批要覆盖的时间跨度**。
> 不要用“下一帧的间隔”去喂当前批；输入测速用 producer 的 `frame_qpc_ms`，
> 不用我们自己的 Present 阻塞时间。

### 6.7 切换成本学习

```text
每次 SetNumInterpolatedFrames 后，观察本批实际输出张数：
  expected = k；actual = GetLastPresentStatus().framesPresented
  loss = expected - actual（窗口内累计，除以切换次数）
  if loss > 0.5: minDwell += 8; 禁用 carry；退回 epoch
  if loss < 0.1: 允许 carry/hold（仍默认 epoch）
```

这与 `src/cadence_core.h` 的 `NoteSwitchLoss` / `learnedDwell` 同构。
dynamic_frame 直接复用该纯头文件的策略（even/optimal + switch loss），
只补 `m` 的显式决策与 lock_frame 的接线。

---

## 7. 调度

### 7.1 presenter tick

```cpp
// 伪代码：presenter 线程
for (;;) {
    const double now = qpc_ms();
    if (now < next_tick - 0.5) { wait_high_res(next_tick); continue; }

    // 1) 取 oldest ready（FIFO，保持内容顺序）；先处理积压
    while (ready_q.size() > Q) { drop_oldest_and_ack(); }
    Ready* r = ready_q.take_oldest_before(now + 0.5);

    // 2) 没有新帧：coast
    if (!r) {
        if (have_last && ++coast_run <= kMaxCoast) {
            reuse_last_inputs();       // color/MV/depth/UI 复用，不 reset history
            present_batch(last_inputs, epoch_k);   // present id 仍递增
        } else {
            ++underfill;               // 长时间无输入：不推进 tick
            wait_for_publication_or_timeout(next_tick + epoch_k * epoch_m * V);
            continue;
        }
    } else {
        coast_run = 0;
        present_batch(r, epoch_k);
    }

    // 3) 相位浮动：迟到不追债；空槽不跳槽
    next_tick = std::max(now, next_tick) + epoch_k * epoch_m * V;
    if (next_tick < now) { next_tick = now + V; }   // 大迟到重锚
}
```

要点：

- `take_oldest_before` 只取“已就绪且时间不晚于 tick”的 **最旧** 帧；晚到的留给下一个 tick；
  **不要取最新**，否则积压时会跳内容、`df_presented_seq` 乱序；
- 队列积压 > Q：丢最旧并 ACK（`colour_seq` 水位），不把延迟做大；
- `coast_run` 上限默认 2；连续超过则进入 `Stalled`，不刷 Present；
- `present_batch` 内部仍走 `run_frame` 的 tag/present/UI 路径，保证 XeLL 标记/`present_id` 单调；
- `gpu_throttle` 在 `present_batch` 内等上一批退休；presenter tick 不等 capture。

### 7.2 相位与槽

- `C=R` 时 `slot = k·V`；`C<R` 时 `slot = k·m·V`；
- ready queue 是 **FIFO**，按 `pub_seq` 单调；presenter 取最旧，积压先丢最旧；
- **k 改变后** `next_tick = now + new_slot`，不沿用旧相位；
- 迟到用 `max(now, next_tick) + slot`（浮动），不把债务累积成 burst；
- 空槽（无 ready）**不推进** `next_tick`，避免“跳槽 = 丢 k 张”；
- 大迟到（>2×slot）强制重锚，并清 `coast_run`；
- 队列深度 Q=2 时，`next_tick` 仍按 vblank 网格，不按 capture 到达。

### 7.3 与 capture thread 的同步

- capture thread：WGC → 配对 → slot gate → 拷贝/解码 → 放入 ready 队列；
- ready 项带 `frame_id/pub_seq`、`game_qpc_ms`、本地 color/MV/depth 资源与 fence；
- presenter 只在 fence 完成后 tag；`ack_previous_slot` 在 Present 后执行；
- 不允许 capture 直接 Present；也不允许 presenter 等待 WGC 捕获。

### 7.4 配对失败的降级

- 瞬时 `pair miss/no_slot`：用上一组有效 `color/MV/depth` 做 coast（`g_pair_degraded`），
  不立即 1X、不 reset history；
- 连续失败超过 N（默认 8 帧）或 producer 停止发布 >800 ms：进入 `Stalled`，
  按 lock_frame 的 1X 保活路径；
- 恢复后重新起锚，不改变 epoch k（除非输入中位数跨档）。

---

## 8. 数据、传输与 UI（复用 lock_frame）

### 8.1 颜色

- **继续 WGC 颜色**（消费卡抓取，渲染卡零成本）；
- 不为 dynamic_frame 引入 color-in-slot；旧结论已废弃（§1）；
- 颜色拷贝/转换、HDR10、upsample 路径不变。

### 8.2 MV / depth

- 复用 producer 的 codec：MV 100% 比特精确、depth 150% + 消费端联合重建；
- 复用 16 槽、fence/ACK、`StreamPercent`；
- `no_safe_slot` 稳态出现时，按 lock_frame README 调 `TransportSlots=24/32`；
- 配对率目标 ≥99.5%；低于阈值时先查传输/槽位，不先改控制器。

### 8.3 UI

- 复用 mode 4：producer patch + consumer LUT/unblend；
- `UiStats=60`、`UiSynthThreshold=2`、hard edge、LUT 92%/帧；
- coast 时复用上一帧 UI patch（不重新 synth）；
- 不新增渲染卡全屏 pass；总开销维持约 5% 基线。

### 8.4 渲染卡开销预算

| 项 | 现状 | 约束 |
|---|---|---|
| MV/depth codec + 跨卡拷贝 | 约 5% 总量（用户实测，不含 FG 启动必需成本） | 不超过基线；`StreamPercent` 可调 |
| UI patch synth | 约 2.5pp | 不新增 pass；`UiStats` 已降频 |
| FG 管线启动 | 必需成本 | 不计入 5% |
| 控制器/队列 | 消费卡 CPU/GPU | 不增加渲染卡负担 |

> 任何新增渲染卡成本必须先给 A/B 与预算，否则会反过来降低输入稳定性，
> 与 dynamic_frame 的目标相悖。

---

## 9. Producer 端 Present 回压（v1 必需）

### 9.1 目标：复刻单卡 FG 的“队列满 → 阻塞 Present”

单卡 FG 的平滑核心之一是：present 队列满时阻塞游戏 Present，输入自然被压到
显示端能消费的速率。双卡 consumer 不能直接阻塞游戏，但 **producer/fakerFG 就在
游戏进程的 Present 路径里**，可以按 consumer 的消费信用做同样的事。

**v1 必须实现**；否则 dynamic_frame 只剩“丢帧/慢放”，单卡 FG 的算法特性不完整。

### 9.2 协议字段与两个水位（关键）

```text
consumer -> producer:
  df_session            // 本 consumer 的会话令牌（含 pid 低 32 位）
  df_backpressure        // 1 = 允许回压；0 = 关闭
  df_queue_target        // 允许“未呈现”的 publication 数（默认 1–2）
  df_target_out          // C（目标输出 Hz）
  df_k, df_m             // 当前 epoch 的 k/m（诊断 + 输入目标）
  df_input_target        // C / k（诊断）
  df_copied_seq          // 已拷贝/解码完成的全局 pub_seq（槽安全，诊断）
  df_presented_seq       // 已 Present 或已丢弃的全局 pub_seq（回压信用）
  df_heartbeat_qpc_ms    // consumer 存活心跳
```

**为什么必须有两个水位：**

- `df_copied_seq`：consumer 已经把 color/MV/depth 拷进本地，producer 的共享槽
  可以安全复用（实际槽复用仍走现有 `consumed[]`/`colour_seq`）。它**不能**作为回压信用：
  consumer 可以快速拷贝并堆在 ready 队列里，按拷贝 ACK 回压会让 producer 跑得比
  显示端快，回压失效。
- `df_presented_seq`：consumer 已经把这一 publication 的 batch **Present 出去**，
  或者明确丢弃（不会再呈现）。**producer 的信用用这个水位**：
  `pending = (pub_seq + 1) − df_presented_seq`（发布下一帧前），只有
  `pending ≤ df_queue_target` 才允许发布。

- 推进规则：
  - 拷贝/解码完成 → `df_copied_seq = pub_seq`（诊断；槽 ACK 仍走 `consumed[]`）；
  - Present 返回 / ready 队列丢最旧 / slot gate 丢帧 → `df_presented_seq = pub_seq`；
  - 两者都单调推进；丢帧必须同时推进两个水位；
  - coast 不推进（没有新 publication）；
  - 退出/崩溃由心跳超时处理。

- `df_queue_target` 建议 **= Q_ready**：
  - Q_ready=1（低延迟）→ target=1；
  - Q_ready=2（平滑）→ target=2。
  发布在等待之后，所以不会多一帧在飞；ready queue 容量与 target 相同。

### 9.3 producer 侧算法（在 `MgpuProducerPresent` 内）

**顺序：prepare_copy（资源生命周期）→ 等信用（回压）→ publish_metadata（在真实 Present 之前）。**
真实 Present 被阻塞，所以当前帧的 WGC 颜色不可能先于元数据到达；配对时序安全。

```cpp
if (!df_is_new_source_frame(queue)) { publish_frame(queue); return; } // 重复 Present
if (!df_backpressure_ok()) { publish_frame(queue); return; }

// 1) 立刻占安全槽并排入当前帧的拷贝（资源生命周期）
const int slot = claim_safe_slot_nonblocking();
if (slot < 0) { ++df_slot_drop; skip_this_frame(); return; }
prepare_copy(slot);                 // enqueue MV/depth/UI/colour copy; async

// 2) 等信用：发布后的未呈现数 <= queue_target；超时仍发布（拷贝已做）
const uint64_t next_pub = pub_seq + 1;
const uint64_t deadline = now + df_max_wait_ms();
while ((next_pub - df_presented_seq) > df_queue_target) {
    if (!df_backpressure_ok()) break;                 // session/心跳在等待中失效
    if (now >= deadline) { ++df_bp_timeout; break; }   // 软超时
    wait_event(df_ack_event, min(2ms, deadline - now));
}

// 3) 发布元数据 + fence；随后返回真实 Present
publish_metadata(slot);
```

关键约束：

1. **prepare_copy 先于等待**：ONLY_NOW 资源必须尽快入队；等待期间 Present 线程阻塞，
   但不要依赖“资源一定还活着”的假设。
2. **publish_metadata 在等待之后、真实 Present 之前**：当前帧颜色还没产生，配对安全；
   等待只影响当前帧的 Present 时刻，不改变 metadata→color 的顺序。
3. **只在 Present 线程等待**，不持有 producer 内部锁；等待用事件，不用自旋。
4. **每帧等待有上限**（建议 `max(2×目标输入间隔, 16ms)`）；超时仍发布（拷贝已做），
   计数并考虑临时关闭回压；不能无限阻塞游戏。
5. **loading / 菜单 / 首 N 帧不等待**；`pub_seq` 没有推进时直接返回。
6. **游戏自己的限帧器/Reflex/XeLL 优先**：回压只是队列守卫，不写
   `minimumIntervalUs`，不做固定 sleep；如果游戏已经限速，队列不会满，回压自然不触发。
7. **单一 owner**：不要同时启用 `--lock`/外部限帧器与 producer 回压的“双保险”；
   回压是队列信用，不是第二个限帧器。
8. **超时降级**：连续 `bp_timeout` ≥3 次，临时关闭回压 1 s 并打日志；consumer
   恢复后重新启用（心跳 + `df_backpressure` 重新置 1）。

> **实现顺序（v1）**：先 copy/signal 当前 publication，再在 Present 返回前等
> `df_presented_seq` 信用（post-publish wait）。当前帧已对 consumer 可见，不碰
> ONLY_NOW 资源；代价是瞬时多 1 帧在飞。把等待移到 publish 前
> （prepare_copy → wait → publish_metadata）是 C3.1 的收紧项。

### 9.4 consumer 侧配合

- presenter 每 Present 完一批 → `df_presented_seq = 该批 pub_seq`，signal `df_ack_event`；
- ready 队列丢最旧 / slot gate 丢帧 → 同样推进 `df_presented_seq` 并 signal；
- 拷贝/解码完成 → 只推进 `df_copied_seq`（槽 ACK 仍走现有 `consumed[]`）；
- coast 不推进 `df_presented_seq`；
- 队列深度 Q_ready 与 `df_queue_target` 一致；
- 退出/崩溃后 producer 靠心跳过期自动关闭回压（3 s 宽限，类似 lock_frame 的判活）。

### 9.5 为什么不用“固定输入 fps 限速”

固定 `desired_input_fps` 是一个**第二个限帧器**，会与游戏/Reflex 冲突，也无法反映
consumer 当前 GPU 是否真的消费得动。队列信用回压：

- 只在本批/队列真的满时等待；
- 自动跟随 `k`、`C`、consumer GPU 成本；
- 与单卡 FG 的 present 队列语义一致；
- 测速/延迟更容易解释：`bp_wait` 只应出现在队列满时。

`df_input_target` 仅作诊断/期望值，不作为 producer 的硬限速。

### 9.6 观测

```text
bp: pending min/mean/max  wait p50/p95  timeout/s  enabled  target_q
in: xx.x fps   out: xx.x fps   queue: min/mean/max
```

验收：40 fps 锁定 + 3x 时 `bp_wait≈0`（队列不满）；50 fps 自由渲染 + 3x 时
`bp_wait` 出现、输入被压到 ~40、输出 120、无 slot gate 大量丢帧；
consumer 被杀后 3 s 内 `bp` 自动关闭，游戏恢复。

---

## 10. 观测与验收

### 10.1 必进日志/OSD

```text
df: mode=c-target|quality-cap|no-bp  C=120  k=3  m=1  input_target=40.0
df: in=36.2 fps (27.6 ms)  slots=3.31  q=0.094  switch/s=0.0
df: out: presents=...  vblanks=...  hold_1=...  hold_2=...  hold_3+=...
df: queue: depth min/mean/max  coast/s  drop/s  age p50/p95
df: bp: pending min/mean/max  wait p50/p95  timeout/s  enabled  target_q
df: pair: exact/no_slot/...   ui: patch/fresh   overhead: ...
```

### 10.2 验收

| 策略 | 输出 | q / hold | 延迟 | 备注 |
|---|---|---|---|---|
| **C-target（默认）** | **≈C（120）**，30–50 全部 | 回压后 q≈0；无连续 >2 次 hold | ≤ lock_frame + 1 帧 | 30–40 用 4x；输入被压到 30/40 |
| **quality-cap 3** | ≥40→120；<40→3f（90–117） | <40 cap-limited，允许均匀 hold | 同上 | 不要 4x |
| **no-bp fallback** | k·f（84–120） | q 按旧表 | 同上 | A/B，不作为默认 |

通用：

- 配对率 ≥99.5%；`HITCH` 不高于 lock_frame 基线；
- `presents/vblanks` 与策略目标一致（C-target ≈1；quality-cap <1 时如实报告）；
- 内容年龄 p95 不随运行时长增长；
- `slow` 不高于基线；`coast` 只在输入迟到时出现；
- 回压：40 锁定 `bp_wait≈0`；50 自由渲染 `bp_wait` 出现且输入≈40；
  consumer 退出/心跳过期 3 s 内 `bp` 自动关闭，游戏恢复。

---

## 11. 里程碑

| 阶段 | 内容 | 验收 | 风险/回退 |
|---|---|---|---|
| **M0** | 新建 `dynamic_frame/` 工作空间：fork 基建、独立构建/发布/共享内存命名/magic；加 q/hold/age/bp 观测；扩充离线仿真 | 基线可跑；lock_frame 组件不会被误 attach；30–50 pattern 可复现 | 纯基建/观测，不改行为 |
| **M1** | ready-frame queue + vblank presenter（Q=1），paced `frameRenderTime=k·V`；**先不加 producer 回压**；固定 3x | 40 锁定 `out 120/120`；50 自由渲染仍输出 120，但 consumer 丢 ~20% 输入（ready/slot 丢）；HITCH/age 可测 | Q=1 + 输入驱动回退 |
| **M2** | **producer Present 回压**（`df_presented_seq`/`df_copied_seq`/`df_queue_target`/ACK 事件）+ presenter 固定 3x | 50 自由渲染输入被压到 ~40、输出 120；40 锁定 bp≈0；杀 consumer 3 s 内解压 | `--df-backpressure off` 回 slot gate |
| **M3** | epoch C-target（`k=ceil(C/f)`）+ 宽滞回 + producer 回压；30–50 覆盖 | 35→120（4x/压到30）、45/50→120（3x/压到40）；quality-cap 35→105；无连续 hold | 退回 no-bp 固定 k |
| **M4** | quality-cap/4x 画质上限、per-game profile、no-bp fallback A/B | 30–39 的 4x 是否可接受；不需要 4x 时输出如实 | 默认 C-target |
| **M5** | UI/打包/诊断/长跑回归 | 与 lock_frame 同级的发布流程；pair≥99.5%、overhead≤5% | 保留 lock_frame 入口 |

> M1 只改 producer 的 Present 等待 + consumer 的信用字段，不改 k/调度；
> M2 才引入 presenter。不要一开始同时改三件事。

---

## 12. 实验矩阵

每组 2 分钟同场景；报告必须含 §10 的字段。

| # | 改动 | 对照 | 通过标准 |
|---|---|---|---|
| **E1** | lock_frame 固定 3x + 游戏锁 40 | 基线 | `pair exact`、`out 120/120`、q≈0 |
| **E2** | dynamic C-target：input 30–50 不锁帧 + 回压 | E1 | 30–50 输出≈120；35 用 4x/压到30；bp_wait 只在高输入出现 |
| **E3** | quality-cap 3：禁 4x | E2 | 30–39 输出 3f（90–117），40+→120；无 4x |
| **E4** | no-bp fallback：关回压 | E2 | 输出 k·f（84–120）；作为对照 |
| **E5** | M2：Q=1 vs Q=2；输入驱动 vs presenter | M1 | HITCH/coast/延迟的取舍；Q2 延迟 +≤1 帧 |
| **E6** | M3：4x 质量上限开/关（30–35） | 3x | 4x 是否值得 15% 输出；边缘/重影主观 |
| **E7** | M2：producer 回压开/关（50–70） | no-bp | C-target 压到 40/60、输出 120；no-bp 丢输入 |
| **E8** | 长跑 30 min：配对率/开销/显存/UI | E1 | pair≥99.5%、overhead≤5%、无泄漏 |

---

## 13. 风险、回退与不采纳

### 13.1 风险

| 风险 | 影响 | 对策 |
|---|---|---|
| k 切换成本 >0.5 张 | 跨档瞬间输出少一张 | `NoteSwitchLoss` 加驻留；epoch 内不换 |
| 4x 画质（MV 复用/边缘） | 30–35 的 120 观感差 | 默认 k≤3；4x 仅短时/用户开启 |
| ready 队列 Q=2 增加延迟 | 操作手感 | 默认 Q=1；`--df-latency smooth` 才 Q=2 |
| presenter tick 抖动 | 输出间隔不齐 | **DXGI waitable/DwmFlush 锚定 vblank**；QPC 只做超时；tick p99 监控 |
| WGC 捕获抖动/配对 miss | coast/1X | 瞬时 coast 不 reset；连续失败才 1X |
| producer 开销上升 | 输入更容易掉 | 5% 预算；新增 pass 必须 A/B |
| UI patch 过期 | 插值帧 HUD 残影 | coast 复用上一 patch；pair 失败走 1X |
| **回压死锁/冻结** | 游戏 Present 被卡住 | prepare_copy 后等信用，再 publish_metadata；事件等待；心跳/超时上限；consumer 死 3 s 解压 |
| **回压与游戏限帧冲突** | 双重限帧/延迟 | 队列守卫不是固定限速；单一 owner；游戏 Reflex/XeLL 优先 |
| **协议混用** | lock_frame producer + dynamic consumer | 独立 mapping 名 + magic + `Flavor` 校验；不匹配直接拒绝 |

### 13.2 回退

- 运行时：`--df-backpressure off` 回 slot gate；`--df-fixed 3x` 回固定倍率；
- 编译/部署：dynamic_frame 是独立工作空间/二进制；回退到上一版 dynamic_frame 或卸载；
- 发布：dynamic_frame 单独包，不改变 lock_frame 1.3.3。

### 13.3 不采纳

| 候选 | 原因 |
|---|---|
| color-in-slot / 删除 WGC | 旧结论已废弃；当前 99.8% 配对、5% 开销达标 |
| 逐帧 Bresenham 无 hold | 15–32 次/s 切换，实测输出降到 90–93 Hz |
| out-clock 缓存 WGC 捕获帧 | 破坏 prefetch；M6 已实测更差 |
| MFG + VRR | 双闭环互相追 |
| 无界队列/深队列 | 延迟无限增长，不解决持续欠供 |
| 把 xN=3.00 当验收 | 120 输出可含 14% 重复；要看 q/hold |

---

## 14. 代码落点（独立 `dynamic_frame/` 工作空间）

> **硬规则：`dynamic_frame/` 不 include、不链接、不引用 `lock_frame/` 的任何文件。**
> 基建以 lock_frame 1.3.3 为参考快照复制一份，之后独立演进；两边可以各自修 bug，
> 但不共享模块/二进制/配置。

| 路径 | 来源 | v1 改动 |
|---|---|---|
| `dynamic_frame/build.sh` / `build.bat` | 复制 lock_frame 后改 | 产物改名 `dynamic_frame.exe` / `dynamic_frame_ui.exe`；不引用 `../lock_frame` |
| `dynamic_frame/version.h` | 新建 | `dynamic_frame` 版本 + 独立协议版本/magic |
| `dynamic_frame/modules/010_platform.inc` … `160_main.inc` | 复制 lock_frame 后独立 | 保留 WGC/配对/MV/depth/UI/upsample；去掉 lock_frame 专用分支 |
| `dynamic_frame/modules/170_df_control.inc` | **新增** | C-target `k=ceil(C/f)`、quality-cap/no-bp、switch loss、q/hold/age 统计 |
| `dynamic_frame/modules/180_df_present.inc` | **新增** | ready-frame queue、vblank presenter、coast/drop |
| `dynamic_frame/modules/190_df_backpressure.inc` | **新增** | consumer 侧 `df_presented_seq`/`df_copied_seq`/心跳/ACK 事件；presenter 完成后 signal |
| `dynamic_frame/modules/cadence_core.h` | 复制 `src/cadence_core.h` | 独立副本；补 m/策略预设；不再随 src 变化 |
| `dynamic_frame/modules/040_cadence.inc` | 复制后改 | 保留 `rt auto` 作为 fallback；新增 df 控制器调用 |
| `dynamic_frame/modules/140_frame.inc` | 复制后改 | 抽出 `present_batch`；coast/pair 降级；k 来源改为 df 控制器 |
| `dynamic_frame/modules/130_input_cache.inc` / `060_frame_io.inc` | 复制后改 | `df_copied_seq`/`df_presented_seq` 推进、ready queue 的 fence/资源生命周期 |
| `dynamic_frame/modules/085_ui_unblend.inc` | 复制后改 | coast 复用 patch；算法不变 |
| `dynamic_frame/producer/producer.cpp` | 复制后改 | **M1：`MgpuProducerPresent` 先 publish 再按队列信用等待**；超时/判活/回退 |
| `dynamic_frame/producer/mgpu_shared.h` | 复制后改 | 独立 magic/版本；新增 `df_*` 字段、`df_ack_event` 名 |
| `dynamic_frame/faker_fg/*` | 复制后改 | 保持 DLSSG 车道/marker/UI tag；Present 路径接 producer 的回压 |
| `dynamic_frame/ui/*` | 复制后改 | `dynamic_frame_ui.exe`；独立 ini/profile/日志/安装流程 |
| `dynamic_frame/tests/cadence_core/` | 复制后改 | 30–50 随机游走/阶跃/自由渲染；回压/队列仿真 |
| `dynamic_frame/docs/` | 新建 | **`IMPLEMENTATION_V1.md`（落地文档）**、设计/协议/测试/发布 |

### 14.1 工作空间与部署隔离

- 共享内存：独立 mapping 名（例如 `Local\mgpu_df_mailbox_v1`）+ 独立 magic；
  lock_frame producer 与 dynamic_frame consumer 必须**互相拒绝**，日志写明 flavor 不匹配。
- 游戏侧 DLL 文件名仍用 `fakerFG.dll` / `xess_mfg_producer.dll`（hook 需要），
  但由 `dynamic_frame_ui.exe` 安装/备份；**同一游戏目录只能装一套**。
- `fakerFG.ini` 增加 `Flavor=dynamic_frame`；producer/consumer 启动校验。
- 配置/日志/profile 全部用 `dynamic_frame_*` 前缀，不读写 `lock_frame_ui.ini`。
- 发布包独立：`dist/dynamic_frame-<ver>.zip` / `-src.zip`，manifest 记录 flavor。

### 14.2 构建/发布

```bash
./dynamic_frame/build.sh all       # consumer / producer / fakerFG / UI
./dynamic_frame/release.sh         # dist/dynamic_frame-<ver>.zip
```

- 构建脚本只允许引用 `dynamic_frame/` 与仓库 `third_party/`；
- CI/回归脚本用 `dynamic_frame/scripts/`，不调用 `lock_frame/`；
- 版本号独立（建议 `0.1.0` 起步），协议独立（`df-v1`）。

---

## 15. 与 lock_frame / 旧 dynamic_frame 的关系

| 场景 | 用哪个 |
|---|---|
| 游戏能稳定锁 40/60，想最低风险、最低延迟 | **lock_frame**（固定倍率 + `rt auto`） |
| 游戏不锁帧 30–50，想稳定 120 | **dynamic_frame C-target**（k=4/3/2 + producer 回压） |
| 不要 4x、接受 30–39 输出 3f | **dynamic_frame quality-cap 3** |
| 自由渲染 50–70，想稳定 120 | dynamic_frame C-target（k=3/2，压到 40/60） |
| 回压不可用/实验 | dynamic_frame no-bp fallback（输出 k·f） |

**代码关系：** dynamic_frame 是**独立工作空间**。它以 lock_frame 1.3.3 为参考快照
复制基建（WGC 颜色、marker 配对、MV/depth codec、UI mode 4、XeFG/XeLL 封装），
之后**不共享代码/二进制/配置/共享内存**。两边各自修 bug、各自发布。

**不能同时安装：** 游戏目录的 `fakerFG.dll` / `xess_mfg_producer.dll` 只有一套；
`dynamic_frame_ui.exe` 安装时检测/备份，`Flavor` 不匹配的 producer/consumer 直接拒绝。

差异：**调度、控制器、producer 回压**（ready 队列、presenter、C-target k、队列信用）。

---

## 16. 开放问题

1. **Q=2 的延迟收益是否值得？** 需要 30/35/45 三档实测；如果 HITCH 只降一点，
   默认保持 Q=1。
2. **switch loss 在这份 pacer 上是否仍≈1 张？** C-target 只跨档切 k（40/60），
   不需要 carry；loss 只影响跨档瞬间，用 epoch/驻留即可。
3. **4x 在 30–32 的观感** 是否可接受？需要 CP2077/PBZ 的边缘/重影 A/B。
4. **producer 回压与 Reflex/XeLL 的 owner 冲突** 是否可控？v1 用队列信用，不写
   `minimumIntervalUs`；用 40/50/60 三档实测 `bp_wait` 与游戏帧时间。
5. **WGC 捕获抖动在 presenter 下是否完全被吸收**？需要 tick p99、coast/s、queue depth
   三者一起看。
6. **UI patch 在 coast 帧的复用** 是否需要重新 LUT？先用上一帧，观察小 UI 抖动。

---

## 17. 单卡 FG 特性对照、Reflex/Anti-Lag/XeLL 与逻辑单卡原则

### 17.1 哪些单卡 FG 设计我们还没用

| 单卡 FG 特性 | 单卡怎么做 | 我们现状 | 建议 |
|---|---|---|---|
| Present 所有权 / 唯一可见交换链 | FG 在游戏 Present 里，自己出帧 | 游戏窗口 + consumer 各自 swapchain；consumer overlay 覆盖 | 逻辑上按“单卡”处理；物理合并（隐藏游戏窗口）留未来 |
| Present 队列/回压 | 队列满阻塞游戏 Present | 当前无；dynamic_frame v1 加 producer 信用 | **v1 必做** |
| 显示时钟 / vblank presenter | 面板固定 vblank | 当前 WGC 到达驱动；v1 加 presenter | **v1 必做** |
| Frame latency waitable / max latency | 交换链 waitable + `SetMaximumFrameLatency` | `fg_swapchain.h:451/483` 有；consumer `040_cadence.inc:1339` 设 latency=1；未在 presenter 用 waitable | **v1 用 waitable 锚 vblank** |
| Reflex sleep/markers | 游戏/驱动 `SetSleepMode`/`Sleep`/markers | `nvapi_arch.cpp` 只识别 `sl.reflex` 做架构 spoof，无 Reflex hook | P2；见 §17.2 |
| Reflex Sync / `fgMultiplier` | 告诉 Reflex“FG 是几倍” | 未用 | **P2 最高价值**（NVIDIA + 游戏支持 Reflex） |
| Anti-Lag 2 | AMD 游戏侧 `AntiLag2DX12::Update`，用重复 frame id 认 FG 帧 | 未用 | **不推荐**；看不到 consumer 的 FG 帧 |
| XeLL | 标记 + sleep + 低延迟模式 | consumer 已用：`minimumIntervalUs=0`、lowLatency=1、6 个标记、`SetLatencyReduction`；A 卡 sleep 实测 0 | 保留；补 `INPUT_SAMPLE`/frames reports 观测 |
| LatencyFlex | 软件 wait target | 未用 | 不做；presenter/回压已覆盖 |
| PCL/Reflex latency markers | 游戏侧 click→photon | fakerFG 代理 `slPCLSetMarker`（`proxy_streamline.cpp:911`）；Reflex Analyzer 看不到 consumer swapchain | 不做 Analyzer；用内部 end-to-end 时间戳 |
| VRR | MFG 时关闭 | 未用 | 保持关闭 |
| 每帧 `numFramesToGenerate` | 游戏/驱动逐帧请求 | C-target 只在 40/60 跨档改 k | 保持，不逐帧 |
| Strict frame token / `slSetTagForFrame` | 严格 token 配对 | marker 99.8%；`StrictFrameToken` 未全覆盖 | 有配对问题时再做 |
| HUDless / UI / camera / MV / jitter / reset | 全套输入 | 已用 | 不重复 |
| 游戏侧限帧 / `minimumIntervalUs` | Reflex/XeLL/AL2 | 无；v1 用 producer Present 回压 | v1 回压；Reflex 可选 |
| Async compute / FG 队列 | 同卡内异步 | 不适用（独立 FG 卡） | — |
| Flip / tearing / waitable flags | 现代交换链 | 有 tearing/latency/waitable 选项 | presenter 复用 |
| 队列深度 2–3 | present queue | 当前深度 1；v1 ready queue Q=1/2 | v1 |
| 场景切换 reset | 游戏声明 | 已用 | 不重复 |

**结论：** 真正还缺、且值得引入的是 **present 队列/回压、vblank presenter、waitable 锚点**；
动态倍率/输入/UI 我们已经覆盖。Reflex/Anti-Lag 属于“低延迟执行者”，不是 FG 算法本体。

### 17.2 Reflex / Anti-Lag 2 / XeLL 在双卡下能不能生效

| 技术 | 运行位置 | 双卡可行性 | FG 感知 | 结论 |
|---|---|---|---|---|
| **Reflex（NVIDIA）** | 游戏进程 / NV 驱动；`SetSleepMode`/`Sleep`/markers | **能**，前提是渲染卡 NVIDIA 且游戏自己启用 Reflex；consumer 不参与 | 默认不知道 consumer 的 FG；需 `SetReflexSync(k)` 告诉它倍率 | **P2 可选**；不要把它当 consumer pacer |
| **Reflex Analyzer** | 游戏自己的交换链 | **不适用**：我们上屏是 consumer 的 swapchain，Analyzer 看不到 | — | 不做；用内部延迟 |
| **Anti-Lag 2（AMD）** | 游戏进程 / AMD 驱动；`AntiLag2DX12::Update` | 渲染卡 AMD 且游戏支持时，游戏侧能跑 | **看不到** consumer 生成的帧（不在游戏 swapchain） | **不推荐**；可能错误 pacing |
| **XeLL（Intel）** | consumer（我们自己的 XeFG） | 已在用；标记有效；A 卡 `xellSleep` 实测 0 | consumer 自己就是 FG 输出，天然知道 k | **保留 + 补观测** |
| **LatencyFlex** | 游戏/注入 | 未用 | — | 不做 |

**Reflex 的关键限制：**

- 它睡在**游戏线程**，能省 GPU/降游戏侧延迟；我们睡在 consumer 提交线程，只能排交付相位。
- 它默认只看到游戏自己的 Present，**看不到跨卡传输 + consumer FG 队列**；
  `SetReflexSync(frameMultiplier=k)` 能让它按“FG 在跑”来 pace，但跨卡延迟仍不在模型里。
- 所以：**Reflex 可以生效，但不是“双卡 FG 的完整低延迟方案”**；它是前端限帧/低延迟，
  后端仍要靠我们的 presenter/回压/延迟预算。
- 如果游戏已启用 Reflex：**单一 owner**——Reflex 负责游戏侧限帧，producer 回压只做队列守卫；
  不要同时用 `minimumIntervalUs` 和固定 Present 限速。

**Anti-Lag 2 的关键限制：**

- OptiScaler 的 AL2 通过 `OUT_OF_BAND_PRESENT_START` 的重复 frame id 识别生成帧；
  我们的生成帧在 consumer 的 swapchain，不在游戏 swapchain，AL2 **看不到**。
- 它可以在 AMD 渲染卡上降低游戏侧延迟，但无法正确 pace 我们的 FG 输出；默认不引入。
- 如果未来 consumer 接管游戏 swapchain（物理单卡化），AL2 才可能重新评估。

**XeLL 的现状：**

- consumer 已 `xellSetSleepMode(minimumIntervalUs=0, bLowLatencyMode=1)`、
  `SetLatencyReduction`、6 个 required marker + `xellSleep`。
- A 卡 `xellSleep` 实测 0（`No sleep algorithm available`）；**标记才是 XeFG 的时钟**，
  不能因为 sleep 为 0 就跳过标记。
- 可补：`XELL_INPUT_SAMPLE`（输入采样点）与 `xellGetFramesReports`（只读），
  把“input→present”变成可观测；不影响 v1 行为。

### 17.3 “物理双卡、逻辑单卡”原则

当前双卡设计本质上是一个**通信层**：producer/fakerFG 是游戏侧前端，consumer 是 FG 后端；
两者合起来应该是**一条逻辑 FG 管线**，而不是两条各自 pacing 的管线。

由此得到四条设计约束：

1. **单一输出时钟**：consumer presenter 是唯一显示节拍；游戏窗口只是输入/捕获源。
2. **单一输入限速 owner**：游戏侧 Reflex/XeLL 或 producer Present 回压，三者只选一个主 owner；
   其余只做队列守卫/兜底。
3. **单一帧身份/时钟**：producer `frame_qpc_ms` 是输入时钟；consumer 的 vblank/present 是输出时钟；
   不要引入 VRR 或第二个 pacer。
4. **延迟按端到端算**：input sample → producer publish → consumer ready → FG → present；
   Reflex Analyzer/游戏侧延迟看不到后半段，只能作参考。

这也是为什么 dynamic_frame 的控制面放在 **producer 回压 + consumer presenter**：
它们正是“把双卡通信伪装成单卡 present 队列”的两个点。未来如果要物理上也单卡化，
可以让 consumer 拥有唯一可见 swapchain、游戏窗口离屏/隐藏；但这会牵动 WGC/游戏兼容，
不作为 v1。

### 17.4 v1 / P2 决策

| 项 | v1 | P2/后续 |
|---|---|---|
| waitable object 锚 vblank | ✅ | — |
| XeLL 标记（已有） | ✅ 保留 | 补 `INPUT_SAMPLE`/frames reports |
| producer Present 回压 | ✅ | — |
| Reflex `SetReflexSync(k)` | ❌ | ✅（NVIDIA + 游戏支持 Reflex） |
| Reflex `SetSleepMode`/sleep | ❌ | 只做“不破坏”；不接管 |
| Anti-Lag 2 | ❌ | 不推荐；除非物理单卡化 |
| Reflex Analyzer | ❌ | 不适用 |
| VRR | ❌ | 保持关闭 |
| Strict frame token | ❌ | 配对率下降时再做 |
| 隐藏游戏窗口/唯一 swapchain | ❌ | 未来架构项 |

## 18. 一句话总结

> **dynamic_frame 是独立工作空间：复制 lock_frame 的已验证基建，自己实现单卡 FG
> 的控制面——ready 队列吸收抖动、presenter 固定显示节拍、C-target 选 k、
> producer Present 队列信用把输入压到 C/k。C-target 在 30–50 输出 120（30–40 用 4x）；
> quality-cap 3 是“不要 4x → 30–39 输出 3f”的显式取舍；no-bp fallback 只作对照。**
