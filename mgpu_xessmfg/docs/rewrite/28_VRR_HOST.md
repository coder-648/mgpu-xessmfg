# 28 · VRR 宿主（VRR Host）：先做"能 VRR 的窗口程序"，再往里装管线

> 前置：`27_CONSUMER_V3.md`（v3 单线程 + 自持交换链 + 已跑通 40fps→120Hz）、
> `25_CONSUMER_SCHEDULE.md`（调度理论与 VRR 硬条件）、`present_budget.h`（D 的整形器）。
>
> 本文不改动 27 已验证的配方，而是把其中"窗口 + 交换链 + 呈现节奏 + 判定"抽成**独立宿主**
> （host），采集与 FG 作为 stage 注入。目标：**先证明窗口层能 VRR，再谈管线**。
> 事实基础：设备侧 VRR 已确认开启且正常（本轮确认），因此 VRR 从"待验证外部前提"
> 升级为**设计公理**。

---

## 28.0 结论先行

1. **固定刷新 + k=3 只有一条可行线**：`输出 = k/D`，要等于 120Hz 只能 `D ≈ 25.00ms`
   （输入 40fps）。偏离这条线，误差会以"每 N 帧多等一个 vblank"的形式变成可见顿挫。
2. **VRR 是唯一能吸收任意波动的机制**。限帧只钉住上限，压不住重场景的瞬时超时。
3. **VRR 不是呈现路径里的一个开关，而是"谁拥有时钟"的变更**：面板跟随输出。
   因此 `k` 决策、`D` 预算、遥测口径、失败回退的**契约**全部变化 → 必须在宿主层做。
4. **落地顺序**：P0 纯宿主（合成测试图，无抓取无 XeFG）→ P1 1X 直通 → P2 FG 固定 k
   → P3 VRR 自适应 k/D → P4 无 VRR 回退。每阶段都能独立真机验收、独立归因。

---

## 28.1 当前事实（本轮基线）

```text
[v3] k=3 acq=41 pub=41 ps=41 drop=0 stall=0 ring=0
     D=25.00  rt=25.00  med=25.00        ← 连续窗口精确 25.00ms
     frames=3 res=0 en=1                 ← XeFG 插帧正常
     prep=6.0ms (pcv 0.5 + pmv 2.1 + pdp 1.9)
     present=5~10ms  pmax≈19ms  bb=203  jmp=5
生产者 work_p50=23.2ms (≈43fps)  ← 降尺寸传输（MV/Depth 67%）
```

| 项 | 值 | 含义 |
|---|---|---|
| `D` | 25.00 ms | 告诉 XeFG 的批铺开时长 |
| `k` | 3 | 每批输出 3 帧（interp=2） |
| `out` | 120.0 Hz | `k/D`，与面板整数对齐 |
| `drop/stall/ring/jmp` | 0/0/0/5 | 链路健康 |
| 设备 VRR | **已开启且正常** | 本轮确认；不再作为待查项 |

**这套已经是最优吗？** 只在"D=25.00ms 这条线"上最优。它把 40fps 钉死成了**唯一解**。

---

## 28.2 为什么"整数比"是固定刷新独有的约束

固定刷新下面板只有一个 vblank 周期 `T = 1000/C`（120Hz → 8.333ms），输出必须是 `k/(n·T)`。
于是 `out = k/D` 与网格的误差 `e = k·T/D - n` 会线性累积，**每 `1/|e|` 帧就多等一个 vblank**：

| 游戏输入 | `D` | `k/D` | 与 120Hz 网格 | 滑移周期（k=3, T=8.333） |
|---|---|---|---|---|
| 40 fps | 25.00 ms | 120.0 Hz | 整数比 ✅ | 永不 |
| 38 fps | 26.32 ms | 114.0 Hz | ❌ | 每 **20** 帧多 1 vblank |
| 35 fps | 28.57 ms | 105.0 Hz | ❌ | 每 **8** 帧多 1 vblank |
| 32 fps | 31.25 ms | 96.0 Hz | ❌ | 每 **5** 帧多 1 vblank |
| 30 fps | 33.33 ms | 90.0 Hz | ❌ | 每 **4** 帧多 1 vblank |

主观看感：**平时很顺，一进重场景（爆炸/体积雾/穿城/加载）就一顿一顿**。

> 这正是"限帧 40"解决不了的问题：限帧只能把**上限**钉在 40fps。重场景单帧 29ms 是引擎行为，
> 外部限帧器无法消除。一次 29ms 就足够让这一批从 120Hz 滑到 103Hz。

**VRR 下这张表整个消失**：面板在帧到达时翻转，`D=26.32ms` 时面板就是 114Hz，
不存在"整数比"，量化误差归零，不需要丢帧/改 k/网格器。

---

## 28.3 VRR 的硬条件与失效清单（合并 25.6 + 27.5.2 + 本轮实测）

VRR（FreeSync / G-Sync Compatible）要求**独立翻转 / MPO**，以下任一都会让它失效：

| 因素 | 后果 | 处置（host 默认） |
|---|---|---|
| `WS_EX_LAYERED` 顶层叠加窗 | 只能走 DWM 合成，拿不到独立翻转 | 不用 layered（OSD 默认关；调试才开且标注"VRR 不保证"） |
| 任何持续更新的 topmost overlay（RTSS 等） | DWM 每次更新都重组 → 整屏离开独立翻转 | 测试时关闭其它 overlay；host 在检测到"疑似 overlay"时打一条证据行 |
| 窗口非全屏 / 有边框 / 非 flip 模型 | 走合成路径 | 无边框 `WS_POPUP` 覆盖整块显示器 + `FLIP_DISCARD` |
| `DXGI_SWAP_EFFECT_DISCARD`（老 blt 模型） | 无独立翻转 | `FLIP_DISCARD`（27 已用） |
| `BufferCount < k+1` | 合成器合并批内帧 | `B ≥ k+1`（k=3 用 4）；A/B 记录 2/3/4 |
| 交换链 **不带** `ALLOW_TEARING` flag | 运行期想切 tearing 只能重建链（重建=丢 VRR 状态） | **创建时就带 flag**，Present 时按模式传/不传（见 28.6） |
| 独占全屏（在 XeFG 代理链上切） | `Present → 0x887A0001`，全黑 | 禁止；只在"我们自己的链、`fg.init` 之前"允许（仅探针用） |
| 抢前台（`SetForegroundWindow` 强抢） | 游戏失活 → 输入半失效、Win+Alt 无效 | 不抢焦点；优先依赖 Win11 窗口化优化（见 28.14） |
| 面板低于 `C_min`（如 48Hz） | LFC 倍帧（重复帧）→ 观感变差 | `k` 必须满足 `k/D ≥ C_min`（见 28.8） |
| 双卡（渲染卡≠显示卡） | **不影响 VRR**（VRR 只关心显示卡那条链） | 无需处理；别再用 `WaitForVBlank` 反推归属 |

---

## 28.4 为什么必须先做"窗口程序"，而不是给 v3 加开关

现在的耦合链是：

```text
找游戏窗口 → 建隐藏窗 → 建自持链(阶梯) → fg.init → WGC 抓色 → xm 环配对
            → prep(convert/copy/upscale/decode) → tag → Present → ack
```

任何一层坏，症状都长得一样（黑屏 / 卡顿 / present 阻塞），**无法归因**。历史已经吃过两次：

| 事件 | 错误归因 | 真实原因 |
|---|---|---|
| `WaitForVBlank` 立即返回（0.08~0.43ms） | "跨适配器，vblank 不可测" | 窗口化下它测的是 **DWM 合成节奏**，本来就不是面板 |
| 74 那轮画面全黑 + OSD 恒 119Hz | "VRR 不可用" | 抢前台失败 → 游戏失活；**与 VRR 无关** |

`vrr_probe_win.cpp`（300 行）已经证明了"独立探针"的价值，但它**不承载管线**，只是临时工具。
正确做法：把它升级为**带契约的宿主**——窗口、链、呈现节奏、判定、遥测都在里面，
采集与 FG 通过 stage 接口注入。这样：

- host 在没有游戏、没有 XeFG 时也能自证"窗口层能否 VRR"（P0）；
- 出问题时先问"host 自测过吗"，把归因范围砍掉一半；
- stage 可以换（XeFG / DLSS-G / 自研 / 直通），host 不动；
- 将来无 VRR 回退、固定刷新网格只影响 host 的一个策略对象，不污染管线。

---

## 28.5 设计总览

```text
mgpu_vrr_host (P0/P1)            mgpu_consumer_v3 (P2+，收敛后)
┌──────────────────────────┐     ┌──────────────────────────────────────┐
│ VrrWindow                │     │ host 内核（同上）                     │
│  · 覆盖显示器的 WS_POPUP  │     │  └─ Pipeline                          │
│  · 样式/置顶维持、DPI     │     │      CaptureStage (WGC + xm 配对)     │
│  · 前台策略(默认不抢)     │     │        → XefgStage (prep/tag/present) │
├──────────────────────────┤     │        → host.present(sync, flags)     │
│ VrrSwapChain             │     └──────────────────────────────────────┘
│  · 自建 FLIP_DISCARD      │
│  · 阶梯回退 + ALLOW_TEARING│   时基：
│  · BufferCount 策略       │     · 输入：producer 发布（W_i，唯一可信）
├──────────────────────────┤     · 声明：host 的 D（= 这批 k 帧占多久）
│ VrrPolicy（纯逻辑/可单测）│     · 显示：面板刷新（VRR 下 = k/D）
│  · 模式选择 V1/V2         │
│  · VRR 判定状态机         │   线程：
│  · k / D 规则（VRR band） │     · main：泵消息 + 1s 遥测 + 样式维持
│  · 无 VRR 回退（固定网格）│     · present：唯一提交者（单写者）
├──────────────────────────┤     · stage 内部准备线程可选，但不得 Present
│ PresentClock（唯一提交点）│
│ Telemetry（1s 聚合+JSONL）│
└──────────────────────────┘
```

**关键不变量（host 契约）**

1. 只有 `PresentClock` 能触碰后缓冲与 `Present`；stage 不得自己 Present。
2. stage 不得 `sleep` 到某个网格；节奏由 host 的 `D` 与输入到达决定（25.2 硬约束 4/5）。
3. 任何速率估计只能来自 producer 的发布计数，**不得**读自己的 present/acquire 间隔（自激）。
4. 链在创建时即带 `ALLOW_TEARING`；present 模式可运行期切换而不重建链。
5. 遥测里**禁止**把 `WaitForVBlank` 当刷新率（保留字段但输出 0 并标注不可测）。

---

## 28.6 呈现模式：两个候选 + 选择规则

| 模式 | 调用 | 语义 | 风险 |
|---|---|---|---|
| **V1**（默认） | `Present(1, 0)` | 驱动把 vblank 延长到帧到达；VRR 就绪时立即返回 | 无 VRR 时按 vblank 阻塞 → 需要自动回退（27.5.3 已实现） |
| **V2** | `Present(0, DXGI_PRESENT_ALLOW_TEARING)` | 立即翻转，不等 vblank（Magpie 的做法） | 无 VRR 时**会撕**；必须链带 flag |

规则：

1. **链创建时带 `DXGI_SWAP_CHAIN_FLAG_ALLOW_TEARING`**（`CheckFeatureSupport` 通过才带）。
   27.5.3 的教训：链没带 flag 却传 tearing flag → `E_INVALIDARG` / 全黑。
2. `present(sync, flags)` 由模式决定：V1 → `(1, 0)`；V2 → `(0, ALLOW_TEARING)`。
   这样 V1↔V2 切换**不需要重建链**（重建会丢 VRR 状态、丢 XeFG 内部资源）。
3. 判定见 28.7；回退优先级：`V1 → V2 → 固定刷新整数网格（关 FG 或分数批）`。
4. **`SetMaximumFrameLatency(1)` 不作为默认**。它是历史失败路径之一（正反馈崩塌）；
   v3 目前默认开（`MGPU_V3_LATENCY=1`），host 默认 **关**，作为独立 A/B（`MGPU_HOST_LATENCY=1`）。
5. `BufferCount` 默认 **3**（k=2 时 3、k=3 时 4；A/B 记录 2/3/4 对 present p99 的影响）。
6. 不用 composition 交换链（XeFG `InitFromSwapChain` 实测 -18）；不用独占全屏（68/76 全黑）。

---

## 28.7 VRR 判定：四级证据 + 唯一外部真值

| 级 | 证据 | 可信度 | 说明 |
|---|---|---|---|
| L0 | **显示器 OSD 实时刷新率** | 唯一外部真值 | 打开 host 时 OSD 应从 120 跳到跟随值（如 111/114） |
| **L1'** | **`GetFrameStatistics` 的 `SyncRefreshCount` 差分** | **强（本轮实测可用）** | `flip_hz` = 面板真实扫描率；`rpp = sync_delta/present_delta`。面板跟随 ⇒ `rpp≈1.00`；固定刷新 ⇒ `rpp≈present/C_max`（本机 90/120=0.75） |
| L1 | `Present(1,0)` 耗时分布 | 弱代理 | 只适合 `BufferCount=2`；`buf=3` 时队列没满就立即返回，与 VRR 无关（本轮实测 1.0ms 但 VRR 关闭时同样快） |
| L2 | `DwmGetCompositionTimingInfo().qpcRefreshPeriod` | **不可用作判据** | 本轮实测：输出 90Hz 时它仍报 8.33ms（120Hz）。只能当"DWM 是否在合成"的旁证 |
| — | `IDXGIOutput::WaitForVBlank` | **禁止** | 窗口化下测 DWM 合成节奏；本机立即返回 0.08~0.43ms |

判定状态机（纯逻辑，可离线单测）：

```text
Unknown ──(启动, 首 2s 采样)──► Probing
Probing ──(fast 连续 3 窗)──────────────────► Active
Probing ──(slow 连续 3 窗)──────────────────► NoVrr ──► 回退策略
Active  ──(slow 连续 2 窗)──────────────────► NoVrr（自动回退）
NoVrr   ──(人工复位 / 换链 / 面板 OSD 恢复)──► Probing

fast / slow 的来源：
  · 强：FLIP_VRR (rpp∈[0.90,1.10]) / FLIP_FIXED (rpp≤0.90)，**仅当请求率 < 0.95·C_max**
    （120 请求 / 120 面板时 rpp 恒为 1，没有信息量）
  · 弱：present p50 < 3ms / > 6ms
  · 两者矛盾时 **以翻转证据为准**
```

阈值建议（初值，真机标定）：`P_active = 3.0ms`、`P_fixed = 6.0ms`（沿用 27.5.3 的 2s 去抖）。
日志必须每秒输出一行可判读的证据：

```text
[host] rate=90 vrr=active mode=V1 out_decl=90.0 out_meas=90.0 flip=90.0Hz rpp=1.00
       present=1.05/1.67/1.67ms comp=8.33ms(proxy) buf=3 band=[2,2] k=1 FLIP_VRR
```

---

## 28.8 VRR 下的节奏与 k/D（核心规则变更）

### 28.8.1 新约束：`C_min ≤ k/D ≤ C_max`

`C_max` = 面板最大刷新（120），`C_min` = VRR 下沿（常见 48，**DXGI 不暴露**，
用 `MGPU_VRR_MIN_HZ` 配置 + OSD 确认）。k=3 在 `[48, 120]` 下的覆盖：

| k | D 区间（= k/C） | 覆盖的输入帧率 | 备注 |
|---|---|---|---|
| 2 | 16.7 – 41.7 ms | 24 – 60 fps | 覆盖广但输出间隔大 |
| **3** | **25.0 – 62.5 ms** | **16 – 40 fps** | 与当前 40fps 线一致，重场景全在带内 |
| 4 | 33.3 – 83.3 ms | 12 – 30 fps | 延迟不可接受为主 |

> 这张表就是"VRR 必须"的第二个理由：同一个 k=3，固定刷新只覆盖 40fps 一个点，
> VRR 覆盖 16–40fps 整段。

### 28.8.2 策略：固定 k 主导 + 边界换档

- VRR 已经把"比例"问题拿走，剩下的只有**保持 D 平滑**与**别掉出带**。
- 换档 = 一次整体 reset（清批链/重锚限帧器/XeFG 重编译）→ 有可见代价。
  因此只在 `D` 越出 `[k/C_max, k/C_min]` 且**带迟滞 + ≥3s 冷却**时换档。
- **不需要** cadence / 分数批 / 绝对网格 —— 它们解决"`n·T` 与 `D` 不整除"，
  VRR 下分母可变，全部作废（保留为无 VRR 回退路径，默认关）。

---

### 28.8.3 D 整形：VRR 版 PresentBudget

固定刷新版 `PresentBudget` 的 2% 死区是为了"把 39~40fps 钉在 plan"，在 VRR 下**有害**
（它把振荡保留成刷新率跳变）。VRR 版改为**慢跟随 + 双向限速**：

```text
D_goal = max(k / C_max, p50(W 近 16 样本))     // 不超供；跟随输入
死区：|D_goal - D| < 0.4ms → 不动
上升：D += min(D_goal - D, +0.30ms/批)          // 比固定版慢（约 1 秒走 1ms）
下降：D -= min(D - D_goal, -0.50ms/批)          // 收缩可略快（不会过量请求）
夹紧：D ∈ [k/C_max, k/C_min]
```

理由：VRR 下 `D` 直接就是面板刷新率，"每批变 1~3ms"= 刷新率跳 4~12Hz，眼睛能看见；
慢跟随把抖动摊到几十批，观感是"平滑的速度变化"而不是"忽快忽慢"。

### 28.8.4 k 决策的输入变了

`k_decide()` 目前吃 `w`（每输入帧 GPU 工作量）与面板标称 `C`。VRR 下：

```text
k_band = [ round(D·C_min/1000), round(D·C_max/1000) ]    // 物理可行档位
k_goal = clamp(k_band.lo, kmin, kmax)  ~  尽量小的 k（延迟优先）
当前 k 在 k_band 内 → 保持（迟滞来自区间本身，同 decide.h 的做法）
```

### 28.8.5 延迟核算

```text
L ≈ W（输入覆盖时间） + prep（本机 6ms） + D（本批铺开）
40fps / k=3 / D=25ms → ≈ 25 + 6 + 25 = 56ms（不含 WGC 1~2 帧滞后）
```

VRR 不减少这个量；它只是消除"滑移"。任何"用更大 k 换平滑"的选择都是在买延迟。

---

## 28.9 stage 契约（接口 + 纪律）

```cpp
// 一帧“已就绪、可立刻呈现”的输入（颜色与 MV/Depth 绑定，禁止两条队列追及）
struct FrameLease {
    uint64_t seq; uint32_t slot; uint64_t qpc_us;   // 输入唯一标识与真实时间戳
    ID3D12Fence* fence; uint64_t fence_val;         // 跨进程/跨队列完成值
    ID3D12Resource *mv, *depth, *ui;                // 可为 null（1X / 无 UI patch）
    uint32_t W, H;
};

struct IFrameSource {                 // 采集/配对（目前 = WgcCapture + XmConsumer）
    bool acquire(FrameLease& out);    // 非阻塞；false = 暂无输入（VRR 下不补重复）
    void release(uint64_t seq);       // 单调 ack（ack_advance）
    double w_ms() const;              // 输入间隔中位（只来自 producer 时钟）
};

struct IFgStage {                     // FG 执行（目前 = XessFgBackend + prep/tag）
    bool  begin(uint32_t pid, const FrameLease& f);   // 录制 prep/tag，不得 Present
    bool  commit(uint32_t pid, uint32_t sync, uint32_t flags);  // 仅 host 调用
    uint32_t k() const; void set_k(uint32_t k); void set_enabled(bool on);
    bool  healthy() const;            // FAULT -> 粘性 1X
};

struct IPresentSink {                 // host 暴露给 stage 的只读视图
    uint32_t sync()  const;           // V1=1 / V2=0
    uint32_t flags() const;           // V2=ALLOW_TEARING / 否则 0
    double   D_ms()  const;           // 本批声明的铺开时长
    double   now_ms() const;
};
```

纪律（违反一条就等于把 v2 的坑重新踩一遍）：

| 事项 | 允许者 | 说明 |
|---|---|---|
| `Present` / 后缓冲写入 | 仅 `PresentClock` | 后缓冲是 host 的独占资源 |
| `sleep` 到网格 / 自建节拍 | 无 | 节奏由 `D` + 输入到达决定（25.2-4） |
| 查询 DWM / `WaitForVBlank` | 仅 host Telemetry | 且不得作为 VRR 判据 |
| 建链 / 切全屏 / 改 present 模式 | 仅 host | stage 无链句柄 |
| 改 `k` | 仅 host（VrrPolicy） | stage 只执行 `set_k` |
| 速率估计来源 | 仅 producer 发布计数 | 自激是历史上最贵的 bug |

---

## 28.10 遥测：VRR 段专属指标

| 指标 | 定义 | 目标 / 判读 |
|---|---|---|
| `vrr_state` | unknown/probing/active/novrr | active 稳定 10 分钟不跳 |
| `mode` | V1 / V2 / FIXED | 与 OSD 一致 |
| `out_decl` | `k/D` | 声明的输出率（host 口径） |
| `out_meas` | `1/p50(present 间隔)` | 与 `out_decl` 差 <2% 才算 host 真的在按 D 走 |
| `D_seq.p50/p99` | 声明时长分布 | p99−p50 < 2ms（否则刷新率抖动可见） |
| `present p50/p99/max` | 提交耗时 | active 下 p50 < 3ms |
| `over_supply` | `D/k < 1000/C_max` | 必须为 0（否则 present 排队、延迟涨） |
| `lfc_risk` | `D/k > 1000/C_min` | 必须为 0（否则面板倍帧） |
| `comp_period` | DWM `qpcRefreshPeriod`（标 proxy） | 只做辅助证据 |
| `osd_note` | 人工填的 OSD 读数（可选 env） | 与 `out_decl` 对照 |

**兼容策略**：JSONL 只**追加**字段，不改 27 的既有 key（`ps/acq/pub/D/smt/...`），
这样 27 的分析脚本与历史基线仍然可比。

---

## 28.11 实施计划（P0–P5，每阶段独立可验收）

| 阶段 | 内容 | 改动 | 验收判据 |
|---|---|---|---|
| **P0** | 纯宿主：窗口 + 自建链 + 模式 + 判定 + 遥测，画合成测试图（渐变 + 移动方块 + 时间码），无抓取无 XeFG | 新增 `include/mgpu/runtime/vrr_host.h`（纯逻辑）、`src/runtime/vrr_host_win.cpp`、CMake target `mgpu_vrr_host`、harness `81_vrr_host.bat.in`、`tests/test_vrr_host.cpp` | 扫 48/60/90/111/120：OSD 跟随、`present p50<1ms`、`vrr=active`；连跑 10 分钟不黑屏不退出 |
| **P1** | 1X 直通：把 v3 的找窗 + WGC + 后缓冲拷贝抽成 `CaptureStage`，host 以 `k=1` 呈现游戏原画面（不 tag、不 FG） | 新增 `stage_capture_win.cpp`（从 `consumer_v3_win.cpp:1926-2024`/`thread_present` 抽取）；harness `82_vrr_host_passthrough.bat.in` | 画面与游戏一致、`present<3ms`、OSD 跟随、`out_meas≈游戏帧率` |
| **P2** | FG 固定 k：`XefgStage`（复用 prep/tag/直挂/预取段），k 由 env 固定 3 | 新增 `stage_xefg_win.cpp`（搬 `record_frame` / tag 段）；`MGPU_K` 保留 | `ps≈40`、`out 114~120`、`drop=0 stall=0`、`bb≠0` |
| **P3** | VRR 自适应：`VrrPolicy` 接管 `D` 与 `k`（28.8） | `vrr_host.h` 增加 `D` 整形与 k_band；host 每批下发 `D` | 重场景 `D` 25→29~33ms 时 `out` 连续落到 90~110（无 jmp、无 drop），OSD 跟随；轻场景回到 120 |
| **P4** | 无 VRR 回退：`MGPU_VRR_FORCE_OFF=1`（或面板关 Adaptive-Sync）时走固定刷新整数网格 + 关 FG/分数批 | 复用 `batch_scheduler.h` + `re_time`/`cadence_on`（默认仍关） | 2s 内检测到 novrr 并回退，不崩不黑；日志给出证据行；恢复后能回 active |
| **P5** | 收敛：`consumer_v3` 变成 host 的组合（保留旧二进制一个版本作对照），删除重复的窗口/链/回退代码 | `consumer_v3_win.cpp` 只留 main 组装 + stage 装配 | 新旧二进制同脚本 A/B，指标不退化；代码行数下降 |

**P0 是关键**：它是唯一"没有游戏、没有 XeFG、没有双卡"也能跑的验收点。
只有它能干净地回答"这套窗口/链/present 模式到底能不能 VRR"。

### 28.11.1 P0 已落地（本轮）

| 产物 | 内容 | 状态 |
|---|---|---|
| `include/mgpu/runtime/vrr_host.h` | `VrrState`/`PresentMode`、`VrrPolicy`（判定 + 模式）、`vrr_k_band`/`vrr_clamp_D`/`over_supply`/`lfc_risk`、`VrrBudget`（慢跟随 + 死区）、翻转证据（`flip_vrr`/`flip_fixed`） | ✅ 纯逻辑，**105 断言** |
| `tests/test_vrr_host.cpp` | 判定快/慢/中间态/降级/粘性、强制 off/tearing、tearing flag 门槛、VRR 带边界、D 慢跟随与死区 | ✅ **96 断言全绿**（ctest 36/36） |
| `src/runtime/vrr_host_win.cpp` | 窗口（覆盖显示器 / 不抢前台 / 点击穿透）+ 自建 `FLIP_DISCARD`（创建即带 `ALLOW_TEARING`）+ 无 shader 测试图（清屏 + 亮条，按 present 计数移动）+ 每秒遥测 + JSONL + 可选 OSD + 速率扫描 | ✅ **Windows x64 已构建**（Release，38 KB） |
| CMake `mgpu_vrr_host` | `d3d12 dxgi dwmapi user32 gdi32 winmm`；不依赖 `mgpu_shaders`（P0 无 shader）；`MGPU_BUILD_VRR_HOST=OFF` 可单独摘掉 | ✅ |
| `scripts/testharness/templates/81_vrr_host.bat.in` | 扫 60/90/111/120，写 `logs\vrr_host.log`，提示"盯 OSD" | ✅ |
| `scripts/testharness/templates/82_vrr_host_ab.bat.in` | A/B：forced V1 / forced V2 / 强制无 VRR（各 6s，写 `logs\vrr_host_ab_*.log`） | ✅ |

**构建证据（`E:\mgpu_trackb_test`，VS2022 17.14 / x64 / Release）**

```text
mgpu_vrr_host.vcxproj        -> build\Release\mgpu_vrr_host.exe
mgpu_vrr_host_tests.vcxproj  -> build\tests\Release\mgpu_vrr_host_tests.exe
36/42 Test #36: mgpu_vrr_host_tests ... Passed   0.04 sec
100% tests passed, 0 tests failed out of 42
error C / LNK: 0     warning C: 0
```

### 28.11.2 首次真机运行（P0）：结论 + 修的两个 bug

**结论：窗口层能 VRR。** 冒烟（请求 90Hz，3 秒，D3D12 调试层开启）实测：

```text
[host] rate=90 vrr=probing mode=V1 out_decl=90.0 out_meas=90.0
       flip=90.0Hz rpp=1.00 present=1.05/1.67/1.67ms comp=8.33ms(proxy)
       ... FLIP_VRR
[host] done frames=262   exit=0
```

- 请求 90Hz → 面板真实扫描 **90.0Hz**，`rpp=1.00`（每 present 恰好一次刷新）⇒ 面板跟随 ⇒ **VRR 生效**。
- `comp=8.33ms(proxy)` 恒等于 120Hz ⇒ DWM 的 `qpcRefreshPeriod` **不反映 VRR**（§28.7 L2 的结论被实测确认）。
- `GetFrameStatistics` 在**窗口化 flip 链**下可用 ⇒ P0 不再只依赖肉眼看 OSD。

**Bug 1（致命）：`CopyTextureRegion` 的 dst 子资源索引写成了后缓冲下标。**

```cpp
dst.SubresourceIndex = idx;   // ❌ 每个后缓冲是独立资源，只有 subresource 0
dst.SubresourceIndex = 0;     // ✅
```

`idx=1,2` 时变成"单子资源纹理的第 2 个子资源"= 非法，AMD 驱动直接丢设备：
`Present -> 0x887A0005 (DXGI_ERROR_DEVICE_REMOVED)`，且**系统日志里没有 TDR**
（不是 GPU 挂死，是非法命令）。修好后调试层零消息、194/262 帧跑完退出码 0。

**Bug 2（测量失真）：节拍器用"睡醒时刻"重锚，把 `sleep_for` 的超时永久累加。**

请求 120Hz 只跑出 104Hz（`out_meas=104.0`），会让 OSD 判读失真。改为
**绝对时基 + 精确睡**（粗睡到 −1ms → `yield` → 最后 150µs `YieldProcessor` 自旋），
落后超过一整拍才重锚：

```text
修前: out_decl=120.0 out_meas=104.0
修后: out_decl=90.0 out_meas=89.9 / out_decl=120.0 out_meas=120.0
```

**顺带加固**（都在同一轮里）：

- Present 失败若为 `DEVICE_REMOVED/HUNG/RESET` → **立即中止**并打印
  `GetDeviceRemovedReason()`；`Reset/Close/Execute` 之后也检查一次（不再刷 60 次）。
- `MGPU_HOST_DEBUG_LAYER=1` → 启用 D3D12 调试层，失败时把 `ID3D12InfoQueue`
  的消息打到 stdout（这次就是靠它排除"还有别的违规"）。
- `MGPU_HOST_NO_BAR=1` → 跳过亮条拷贝（判断"拷贝路径是否有问题"）。
- 81/82 的日志改为**纯文本重定向**（原先用 PowerShell `Tee-Object`，写出 UTF-16，
  grep/回传都困难）。
- 宽字符 `swprintf` 里窄名字要用 `%S`（MSVC C4477 告警，OSD 文本才会正确）。

### 28.11.3 P0 验收通过（真机，4 档扫描，三方一致）

`81_vrr_host.bat`（60/90/111/120 × 6s）实测，**显示器 OSD、RTSS、本机 `GetFrameStatistics`
三者一致**：

| 请求 | `out_meas` | `flip`（面板真实扫描） | `rpp` | present p50/p99 | 状态 |
|---|---|---|---|---|---|
| 60 Hz | 60.1 | **60.0 Hz** | 1.00 | 0.68 / 0.82 ms | `active` + `FLIP_VRR` |
| 90 Hz | 89.7 | **90.0 Hz** | 1.00 | 0.62 / 0.91 ms | `active` + `FLIP_VRR` |
| 111 Hz | 111.0 | **111.0 Hz** | 1.00 | 0.61 / 0.83 ms | `active` + `FLIP_VRR` |
| 120 Hz | 120.0 | **120.0 Hz** | 1.00 | 0.62 / 0.84 ms | `active`（120/120 无区分力） |

```text
[host] rate=90 vrr=active mode=V1 out_decl=90.0 out_meas=89.7 flip=90.0Hz rpp=1.00
       present=0.62/0.91/0.91ms comp=8.33ms(proxy) buf=3 band=[2,2] k=1 FLIP_VRR
[host] done frames=2288            (24s, skipped=0, exit=0)
```

**结论（P0 目标达成）**

1. **窗口层支持 VRR**：`V1 = Present(1,0)` + 覆盖显示器的无边框 `FLIP_DISCARD` 链（`buf=3`、
   建链即带 `ALLOW_TEARING`）+ **不抢前台**，面板精确跟随 60/90/111/120。
2. **不需要抢前台、不需要独占全屏、不需要 tearing** 就能让 VRR 生效（27 里那套
   `MGPU_V3_FOREGROUND`/抢焦点可以退役，把输入风险一起删掉）。
3. **`GetFrameStatistics` 是可靠的进程内判据**（`rpp≈1.00` ⇔ 面板跟随），
   `DWM qpcRefreshPeriod` 恒定 8.33ms ⇒ **不可用**（已从设计里删掉）。
4. Present 全程不阻塞（p99 < 1ms）⇒ `BufferCount=3` 下"Present 耗时"也不能当判据
   （队列没满就立即返回），必须看翻转计数。
5. 首秒是建链/窗口稳定期（`pacer: behind 43ms`、`flip=0`），判定从第 2 秒起；
   每段 6 秒足够（≥4 个有效窗口）。

**P0 交付清单**：`mgpu_vrr_host.exe`（P0 宿主）+ `mgpu_vrr_host_tests`（105 断言）+
`81_vrr_host.bat`（扫描）/ `82_vrr_host_ab.bat`（A/B）+ 本文档。

### 28.11.4 P1 已实现（host + WGC 直通，待真机）

宿主新增一条**帧来源**，其它一切（窗口/链/判定/遥测/Present 模式）完全复用 P0：

```text
MGPU_HOST_SOURCE=game  ⇒  find_game_window(exe) → WgcCapture(D3D11) → ColourBridge
                          → sink(R10G10B10A2) → CopyTextureResource 到后缓冲 → Present(1,0)
                          （**抓一帧才 present 一帧**：没有新帧就跳过，面板保持上一帧）
MGPU_HOST_SOURCE=test  ⇒  P0 的合成测试图（默认，不受影响）
```

实现要点：

| 项 | 做法 | 原因 |
|---|---|---|
| 抓取 | `WgcCapture::init(game_hwnd, d11, 4)` + 循环 `next()` **全排空只留最新** | 与 v3 的 `drain_wgc` 同形；不为了追帧而排队 |
| 颜色 | `ColourBridge`（WGC BGRA8/FP16 → R10G10B10A2 计算 pass） | XeFG/链都只吃 R10G10B10A2；P2 直接复用同一张 sink |
| 输入率 | `in_hz = 抓到帧数/秒`，`D = 1000/in_hz`（k=1） | VRR 下"声明"就是输入间隔，不再假装固定网格 |
| 呈现 | `Present(1,0)`，**没有新帧就不提交** | VRR 语义：欠供时面板保持，不补重复帧 |
| 稳态判据 | `in ≈ out_meas ≈ flip` 且 `rpp≈1.00` | 画面/面板/声明三者一致才是真的"跟随" |
| 失败保护 | 设备移除立即报 `GetDeviceRemovedReason()`；`Close/Reset` 也检查 | 与 P0 同一套（P0 的 bug 就在这里被抓到） |

构建：`mgpu_vrr_host` 增加 `src/transport/wgc_capture_win.cpp` + `src/fg/shader_cso_win.cpp`，
链 `d3d11 d3d12 d3dcompiler dxgi windowsapp runtimeobject psapi`，依赖 `mgpu_shaders`
（`bin\shaders\colour_convert.cso`；缺 CSO 时用 `MGPU_DEV_D3DCOMPILE=1` 运行期编译）。

真机脚本 **`83_vrr_host_p1.bat`**（前置：游戏已读档、**不要**同时开 04 consumer）：

```text
判据：
  · 画面 = 游戏原画（全屏覆盖；鼠标/键盘仍作用于游戏——本窗口点击穿透、不抢焦点）
  · 日志 in ≈ out_meas，present p50/p99 < 3ms
  · OSD/RTSS = 面板真实扫描率，看 rpp 三种形态：
      rpp≈1.00  FLIP_VRR    面板 1:1 跟随（最理想）
      rpp≈2.0   FLIP_LFC + LFC_RISK   游戏帧率低于 VRR 下沿 → 面板把每帧重复两次
      rpp≥2.8   FLIP_FIXED  面板没跟随（VRR 没生效）
反例：
  · 一直 "no frames from WGC yet" → 游戏是独占全屏，改无边框窗口
  · 画面偏灰/发暗 → 游戏开了 HDR，设 MGPU_HDR=1
  · 黑屏但日志在涨 → 用 MGPU_HOST_DEBUG_LAYER=1 看 D3D12 消息
```

### 28.11.5 P1 验收：通了，并实测到 LFC（这条数据决定 P2 的必要性）

真机（CP2077，4K 无边框，游戏自身 ~37fps）：

```text
[host] capture ready (sink 3840x2160 R10G10B10A2, k=1 passthrough)
[host] rate=0 vrr=active mode=V1 in=37.7 out_decl=37.7 out_meas=37.2
       flip=76.3Hz rpp=2.03 present=0.81/1.09/1.09ms ... FLIP_LFC LFC_RISK
[host] done frames=272          (10s, skipped=0, exit=0)
```

- **抓取→颜色→呈现链路成立**：`in≈out_meas`、present p99 ≤ 2.3ms、无设备异常、干净退出。
- **面板在扫 76Hz 而我们在 37.7Hz**（`rpp=2.03`）：37.7Hz 低于 VRR 下沿（~48Hz），
  驱动做 **LFC 复帧**——每帧显示两次。`FLIP_LFC` 与 `LFC_RISK`（`D/k < 1/C_min`）
  两个独立信号同时报警，互相印证。
- **结论：k=1 直通只在 ≥C_min（~48fps）时是"每帧都新"的**；低于它就必然复帧，
  观感等于"卡半速"。这正是 §28.8.1 的 `k/D ≥ C_min` 约束第一次被真机证实，
  也直接把 **P2（k≥2 的 FG）从"优化项"变成"低于 48fps 场景的唯一解"**。
- 顺带修的两个 P1 专属 bug：
  1. `while (cap.next())` 排空**永不返回**（游戏持续出帧，消费一帧补一帧）→ 永远走不到
     Present（现象：日志只有 `[colour] copy`、`_p1.jsonl` 0 字节）。改成**限次排空**（≤池深 4）。
  2. `83_vrr_host_p1.bat` 用"游戏未运行"当**硬门**，导致日志一行都没有就退出 →
     改为：日志从第一行就建、游戏检查降级为警告（host 自己会等窗口 30s，超时退出码 6）。

**第二次实测（游戏 ~44fps）与判据修正**

```text
[host] rate=0 vrr=active mode=V1 in=44.7 out_decl=44.7 out_meas=43.5
       flip=76.5Hz rpp=1.71 present=0.84/1.35/1.35ms ... FLIP_LFC LFC_RISK
```

`rpp=1.71`（不是 2.0）说明 LFC 是**部分复帧**（44fps 略低于下沿，只有一部分帧被重复）。
原判据用 `rpp ∈ [1.8, 2.2]` 会漏判 → 改为**绝对判据**（更不含糊）：

| 观测 | 判定 |
|---|---|
| `flip ≈ out_decl`（±10%） | `FLIP_VRR`（面板 1:1 跟随） |
| `flip ≈ C_max`（±5%） | `FLIP_FIXED`（面板钉在最大刷新） |
| `flip > out_decl×1.15` 且没钉在 C_max | `FLIP_LFC`（低于下沿，倍数 1.3~2.x 都算） |
| 没有 `flip_hz` 时 | 退回 `rpp` 比值（兼容路径） |

**`83_vrr_host_p1.bat` 的两个 cmd 坑（"双击一闪而过"的真因）**

1. `if (...)` 块内的 `echo` 文本里带未转义 `(` `)` → **整个脚本语法失败**
   （`'- was unexpected at this time.`）。→ 改成纯 ASCII + 全部用 `goto` 标签，块内无括号。
2. `echo ...=%VAR%>>"file"`（`%VAR%` 紧贴 `>>`）会让 cmd **吞掉整行**（实测
   `echo one=%A%>> out` 什么都不写）。→ 统一改成 `(echo ...) >> "file"`，并**不再从批处理回显环境**
   （host 自己会打印 source/secs/sink）。

### 28.11.6 生产端稳定性（长跑 45→37fps 后崩溃）的根因与修复

**现象**（用户长跑单游戏）：同一场景开局 45fps → 几分钟后 37fps → 再往后游戏退出。
**前提更正**：游戏用的是 **DLAA（固定 100% 渲染，没有任何动态项）**，
所以"2560x1440"不是渲染分辨率在变。

**证据**（`logs\xess_mfg_producer.log`）

```text
rec w=3840 h=2160 mvf=34 df=39 dev=...                                  ← 正常记录（DLAA=4K）
record: render size changed 2560x1440 -> 3840x2160 (fmt 34->34) ...      ← 25 次来回跳
[xm] slots=16 ... acc_p50=23755us   ← 开局 ~42fps
[xm] slots=16 ... acc_p50=33333us   ← 后期 30fps
```

**真正的根因：两个不同尺寸的 MV 在交替进同一个槽。**

- 3840x2160 = DLAA 主链路的 MV（和我们的 colour 同尺寸，**这才是 FG 要的**）。
- 2560x1440 = 4K × 0.6667 = **DLSS-Quality 比例**，来自同一帧里**另一个 NGX 特征**
  （CP2077 的 DLSS Ray Reconstruction / 光追降噪那条链路）——它的 MV/Depth 在渲染分辨率上。
- `ensure_slots_impl()` 以"首帧尺寸"为准，一旦看到不同尺寸就**整套重建 16 槽 ≈ 1 GB
  mapping + 堆 + 共享句柄**（mapping 名带 `_g<gen>`）。一局里 `slots: ok` 出现 **175 次**。
- **崩溃来源**：重建在**工作线程**做（`UnmapViewOfFile(g_c)` + `g_slot[i] = Slot{}` 释放
  所有 ComPtr/句柄），而 publish 路径**没有检查 `g_slots_state`** → present 线程在重建窗口里
  继续 `pick_slot()` 并往刚释放的槽里拷 ⇒ use-after-free ⇒ `DEVICE_REMOVED` / 游戏退出。
  佐证：`%LOCALAPPDATA%\CrashDumps\Cyberpunk2077-*.dxdmp`（DXGI 设备移除转储）。

**已修（本轮，producer）**

1. **变小 = 别的特征，直接忽略**：`rw<=g_slw && rh<=g_slh && fmt 相同` 时只计数并返回
   （`record: ignore 2560x1440 (slots at 3840x2160) - other NGX feature, n=N`），
   **绝不重建**；同时**不清 `g_pending`**（同一帧可能已经收到过 4K 那份，清了会整帧丢掉）。
2. **只有"变大"才重建**：真换了输出分辨率才走 `record: render size GROW ...` 并重建。
3. **publish 重建窗口硬门**：`g_slots_state != 2` 一律跳过发布（原来只在 record 入口挡）。
4. **重建可见化**：原来 `static bool told_size` 只打一次（175 次重建在日志里"隐身"）。

**遗留（下一步）**：过滤放在 producer 只是"止血"。正解是在 **fakerFG/源头**就只 tag
**主颜色那条链路**的 MV/Depth（按 feature/context 过滤，而不是按尺寸猜）；
并且 `g_pending` 是"跨帧残留"的，理想做法是带上 frame/seq 做年龄检查。

### 28.11.7 P2a 通过：XeFG 接管自建链，VRR 在代理链上照常生效

`MGPU_HOST_FG=1` 把**我们自建的链**（`FLIP_DISCARD`、`R10G10B10A2`、`bufs=2`、无 tearing flag）
交给 XeFG，之后渲染/取后缓冲/Present 全部走它的**代理链**。合成测试图实测（111Hz，6s）：

```text
[host] fg: hand over IDXGISwapChain4 ok
fg: InitFromSwapChain result=0
[host] fg: k=1 enabled=0 (k>=2 需要 MV/Depth tag，P2b)
[host] rate=111 vrr=active mode=V1 in=111.0 out_decl=111.0 out_meas=110.9
       flip=111.0Hz rpp=1.00 present=0.86/1.28/1.35ms ... FLIP_VRR fg=1/1/0/0
exit=0
```

`fg=1/1/0/0` = fg_on / frames_presented / enabled / result（0 = 无错误）。

**踩到的三个 XeFG 硬约束（全部有库的原文为证）**

| 现象 | 库给的原因 | 结论 |
|---|---|---|
| `InitFromSwapChain result=-17` (ERROR_HRESULT_FAILURE) | DLL 断言 `pApplicationSwapChain must be at least IDXGISwapChain4` | 交接前必须 **QI 到 `IDXGISwapChain4`** 再 `Detach`（v3 传的是 SwapChain1 指针，靠库自己 QI；显式 QI 更稳） |
| `Present result=-4` (INVALID_ARGUMENT) | `XeFG: Missing resource of type XEFG_RES_MOTION_VECTOR` | **即使 `interp=0`，Present 也强制要求 MV/Depth tag** ⇒ "FG 使能 + k=1"这条路不存在 |
| 退出时 `CRITICAL: Swap Chain reference counter is not 0` | 库在 `xefgSwapChainDestroy` 里检查引用计数 | `GetSwapChainPtr` 返回的是 **AddRef 过的**，必须在 destroy **之前** `Release`；我们的后缓冲/`h.swap` 也要先放 |

顺带加了 **XeFG 日志回调**（`XessFgBackend::enable_log()`，`MGPU_HOST_FG_LOG=1` 默认开），
它把 `[xefg/err] ...` 直接打到 stdout —— 上面两条 -17/-4 的根因就是靠它一次性定位的。
`MGPU_HOST_FG_LOG=0` 可关。

**P2a 的边界（为什么还不能 k≥2）**：XeFG 的插值必须有 **MV + Depth** 两个 tag，
而宿主目前还没有 xm 环（MV/Depth 只存在于 producer 侧）。所以：

- **k=1 + `set_enabled(false)`**：库只替我们持有代理链并 Present → 已通过（本节）；
- **k≥2 + `set_enabled(true)`**：必须先接 `XmConsumer` 拿到 MV/Depth（P2b），
  否则 Present 必然 `-4 Missing resource of type XEFG_RES_MOTION_VECTOR`。

脚本：`84_vrr_host_fg.bat`（测试图 + XeFG 代理链，扫 60/90/111/120，不需要游戏）。

**P0 的三条判据**（真机，缺一不可）：

1. 每个请求速率下，显示器 OSD 变成同一个值（不是恒定 120）；
2. `present p50 < 1~3ms`（`V1` 模式下 Present 立即返回）；
3. 每秒日志 `vrr=active` 且 `out_meas ≈ out_decl`（差 <2%）。

若 OSD 恒定 120：先查显示器 Adaptive-Sync / 驱动 FreeSync / 其它 overlay（RTSS、录屏、HDR 校准），
再看 `mode=` 是否被策略切成了 `immediate`（那是"判定为无 VRR"后的**结果**，不是原因）。

**已实现的细节决策**（与 27 的差异，都是踩过的坑）：

- **不抢前台**：P0 只用 `WS_EX_TOPMOST|TRANSPARENT|NOACTIVATE`。若 P0 证明非前台也能 VRR，
  则 `MGPU_V3_FOREGROUND` 这一整套（含输入风险）可从 v3 删除。
- **链带 flag、Present 带不带 flag 分离**：`ALLOW_TEARING` 只在建链时决定一次，
  运行期切 V1/V2 不重建链（重建会丢 VRR 状态/XeFG 资源）。
- **`SetMaximumFrameLatency(1)` 默认关**（`MGPU_HOST_LATENCY=1` 才开），作为独立 A/B。
- **`WaitForVBlank` 不参与判定**；DWM 周期只打 `comp=…(proxy)`，且容差收紧到 3%
  （10% 时 114Hz 与 120Hz 无法区分，代理恒真、失去意义——单测里固定了这条）。
- **亮条按 present 计数移动**：漏一次 present 就能看见跳步，比"纯色渐变"更能暴露问题。

---

## 28.12 与现有代码的映射（最小改动清单）

| 现有位置 | 现状 | host 里对应 | 动作 |
|---|---|---|---|
| `src/runtime/vrr_probe_win.cpp`（300 行） | 独立探针：窗口 + 链 + 速率扫描 + 独占全屏 | `VrrWindow` + `VrrSwapChain` + P0 测试图 | **升级**为 `mgpu_vrr_host`（保留 `--probe` 子模式，不删） |
| `consumer_v3_win.cpp:1926-2024` | 自建链阶梯（hwnd 3 组 → composition → desc） | `VrrSwapChain::create()` | 抽取 + 加 `ALLOW_TEARING` 常带 |
| `consumer_v3_win.cpp:2110-2214` | 窗口样式/覆盖显示器/前台/OSD | `VrrWindow` | 抽取；前台策略降级为可选 |
| `consumer_v3_win.cpp:1383` | `fg.present(pres_sync)` | `PresentClock::submit()` | 改为 `present(sync, flags)` 由模式给出 |
| `consumer_v3_win.cpp:2474-2487` | `auto_fallback`（>6ms 连续 2s → sync=0） | `VrrPolicy::on_present_stat()` | 保留逻辑，扩展为状态机 + 三级证据 |
| `consumer_v3_win.cpp:2380-2405` | `WaitForVBlank` 探针（输出 `dwmvb`） | Telemetry（字段改为 `comp_period(proxy)`） | 保留采集，**禁止**当判据 |
| `include/mgpu/runtime/present_budget.h` | 固定刷新版 D 整形（2% 死区 + 0.5ms 斜坡） | `VrrBudget`（28.8.3） | **不改**，并列新增；用模式选择 |
| `include/mgpu/runtime/batch_scheduler.h` | 固定刷新批调度（gate=k/C_max） | 无 VRR 回退路径 | 保留，默认不启用 |
| `include/mgpu/core/decide.h` | `k_decide`（w + cap 区间迟滞） | k_band（28.8.4） | 保留，新增 `k_from_band()` |
| `include/mgpu/core/contract.h` | `kKMin/kKMaxDefault/kOutMinDefault` | 增加 `kCminHzDefault=48` | 追加常量 |
| `scripts/testharness/templates/80_vrr_probe.bat.in` | A/B/C 三段探针 | `81_vrr_host.bat.in` 取代 | 保留旧脚本作历史对照 |

---

## 28.13 风险与未决问题

| # | 问题 | 影响 | 处置 |
|---|---|---|---|
| 1 | DXGI **不暴露 VRR 范围**（C_min/C_max） | k 的可行带只能靠配置 | `MGPU_VRR_MIN_HZ` 默认 48；首次接入时用 OSD 读数校准并在日志里记录 |
| 2 | Win11 "窗口化游戏优化" 是否让 borderless 走独立翻转 + 允许 tearing | 决定 V1/V2 谁可用 | P0 实测三档（优化开/关 × V1/V2），把结论写回 28.6 |
| 3 | 前台问题（抢前台破坏输入） | VRR 是否要求前台仍是开放问题 | 默认 **不抢前台**；若 P0 证明非前台也能 VRR，则彻底删掉 `MGPU_V3_FOREGROUND` |
| 4 | XeFG 的 pacer 是否把 `D` 量化到 vblank | VRR 下 D=26.32ms 被量化成 25 或 33.3 → 目的落空 | P2/P3 用 `out_meas` vs `out_decl` 判定；若量化，D 只能取 vblank 的整数倍（那就退回"必须 VRR 但 D 仍受网格"——需重新评估） |
| 5 | `SetMaximumFrameLatency(1)` 与 VRR 的交互 | 可能是 present 5~10ms 的来源 | host 默认关；作为 P0 的一个 A/B |
| 6 | 其它 overlay（RTSS/录屏/HDR 校准）破坏独立翻转 | "有时突然不 VRR" | Telemetry 记录"上一秒是否有窗口压在我们上面"，输出证据行 |
| 7 | WGC 的固有 1~2 帧滞后 | 端到端延迟预算 | VRR 不改善；P1 用时间码实测，写回 28.8.5 |
| 8 | 显示器 OSD 是唯一真值 → 自动化验收困难 | CI 里无法判定 | P0 允许"人工读 OSD + 日志对照"；L1/L2 只做代理告警 |

---

## 28.14 验收清单（真机）

| # | 场景 | 判据 | 观测方式 |
|---|---|---|---|
| 1 | P0 扫描 48/60/90/111/120 | OSD 跟随目标值；`present p50 < 1ms` | OSD + `[host]` 行 |
| 2 | P0 连跑 10 分钟 | `vrr=active` 不跳、无退出、无黑屏 | 日志 |
| 3 | P1 1X 直通 | 画面 = 游戏原画；`present<3ms`；`out_meas ≈ 游戏帧率` | 截图对比 + 日志 |
| 4 | P2 FG k=3 | `ps≈40`、`out 114~120`、`drop=0 stall=0 ring=0`、`bb≠0` | `[v3]`/`[host]` 行 + JSONL |
| 5 | P3 重场景 | `D` 25→29~33ms，`out` 连续落到 90~110，`jmp` 不增长，OSD 跟随 | 逐秒日志曲线 |
| 6 | P4 关 VRR（面板 OSD 关 Adaptive-Sync） | 2s 内 `novrr` + 回退固定网格；不崩不黑；恢复后回 `active` | 日志 + 画面 |
| 7 | 反例：打开 RTSS overlay | host 打出"可能失去独立翻转"的证据行；不误判成管线故障 | 日志 |

---

## 28.15 环境变量（host 新增）

| 变量 | 默认 | 作用 |
|---|---|---|
| `MGPU_HOST_SOURCE` | `test` | `test` = P0 合成测试图；`game`/`passthrough` = P1 抓游戏窗口 1:1 直通 |
| `MGPU_HOST_FG` | 0 | 1 = 把自建链交给 XeFG，渲染/Present 走**代理链**（P2） |
| `MGPU_HOST_FG_K` | 1 | `1` = 只持有链不插值（`set_enabled(false)`）；`>=2` = 打开插值（需要 MV/Depth，P2b） |
| `MGPU_HOST_FG_LOG` | 1 | 1 = 装 XeFG 日志回调，`[xefg/err] ...` 打到 stdout（定位 -4/-14/-17） |
| `MGPU_HOST_TEARING_FLAG` | FG 时 0 | 建链是否带 `ALLOW_TEARING`（Present 传 flag 必须与链一致） |
| `MGPU_HOST_WIN_STYLE` | FG 时 `normal` | `normal` = v3 的带框窗口（建链后再改全屏 popup）；`popup` = 直接 popup |
| `MGPU_GAME_EXE` | `Cyberpunk2077.exe` | 要抓的进程名（按窗口进程匹配） |
| `MGPU_HOST_SECS` | 30 | game 模式的总时长（P0 用 `MGPU_VRR_SECS`/段） |
| `MGPU_HDR` | 0 | 1 = 游戏开 HDR（WGC 给 FP16，颜色桥按 PQ 写） |
| `MGPU_HOST_DEBUG_LAYER` | 0 | 1 = D3D12 调试层 + 失败时打印 `ID3D12InfoQueue` 消息 |
| `MGPU_HOST_NO_BAR` | 0 | 1 = 跳过亮条拷贝（隔离拷贝路径问题） |
| `MGPU_VRR_MIN_HZ` | 48 | VRR 下沿（DXGI 不暴露，需 OSD 校准） |
| `MGPU_VRR_MAX_HZ` | 120 | 面板最大刷新（原 `MGPU_REFRESH_HZ` 保留） |
| `MGPU_VRR_PRESENT` | `1` | `1`=V1 `Present(1,0)`；`2`=V2 `Present(0,ALLOW_TEARING)`；`auto`=按判定切换 |
| `MGPU_VRR_FORCE_OFF` | 0 | 强制走"无 VRR"路径（固定刷新网格），用于 A/B 与回退演练 |
| `MGPU_VRR_RATES` / `MGPU_VRR_SECS` | 60,90,111,120 / 5 | P0 速率扫描（沿用探针语义） |
| `MGPU_HOST_BUFFERS` | 3 | 链 BufferCount（A/B 2/3/4） |
| `MGPU_HOST_LATENCY` | 0 | `SetMaximumFrameLatency(1)`（**默认关**，历史失败路径） |
| `MGPU_HOST_OSD` | 0 | 分层 OSD（默认关；打开即标注"VRR 不保证"） |
| `MGPU_HOST_JSONL` | `host_metrics.jsonl` | 遥测落盘路径（`0` 关闭） |

沿用 27 的 `MGPU_K` / `MGPU_REFRESH_HZ` / `MGPU_TAG_HUDLESS` / `MGPU_MV_SCALE_PCT` 等，
不重命名（脚本兼容优先）。

---

## 28.16 不要重复的失败路径（从 27 + 本轮结论汇总）

| 路径 | 症状 | 结论 |
|---|---|---|
| retiming 绝对网格 / 分数批 cadence | drop 6s→27s，jmp 破百 | 固定刷新专属；VRR 下作废 |
| `ALLOW_TEARING=0` 且 sync=1（无 VRR 机器） | Present 阻塞 → 正反馈崩塌 | 必须自动回退（27.5.3 已做） |
| `SetMaximumFrameLatency(1)` 作为默认 | 延迟/正反馈风险 | host 默认关，只做 A/B |
| 抢前台（`SetForegroundWindow` 强抢） | 输入半失效、Win+Alt 无效 | 不抢焦点 |
| composition 交换链 | XeFG `InitFromSwapChain` = -18 | 禁用 |
| 独占全屏 | 68/76 全黑 | 禁用（探针例外） |
| `WaitForVBlank` 当 VRR 判据 | 窗口化测 DWM 合成；本机立即返回 | 禁用 |
| 共享堆槽直挂 tag | XeFG `-4 INVALID_ARGUMENT` | 禁用（`MGPU_V3_DIRECT_TAG=0`） |
| 共享池直写（缺反向 fence） | 设备移除 | 禁用（`MGPU_V3_POOL_SHARE=0`） |

---

## 附录 A：VRR 判定伪代码（host Telemetry 每秒一次）

```cpp
struct Window { double present_p50, present_p99, out_decl, out_meas, comp_period; };

void on_window(const Window& w) {
    // L1 证据：Present(1,0) 在 VRR 生效时应远小于一个 vblank
    const bool fast  = (w.present_p50 < 3.0);
    const bool slow  = (w.present_p50 > 6.0);
    // L2 证据（弱）：合成时钟是否跟着我们的输出走
    const bool comp_follow = (w.comp_period > 0.0) &&
                             (std::fabs(1000.0 / w.comp_period - w.out_decl) < 0.10 * w.out_decl);

    switch (st_) {
    case St::Unknown:
        if (++windows_ >= 2) { st_ = St::Probing; windows_ = 0; }
        break;
    case St::Probing:
        if (fast && (++fast_windows_ >= 3)) { st_ = St::Active; fast_windows_ = 0; }
        else if (slow && (++slow_windows_ >= 3)) { st_ = St::NoVrr; slow_windows_ = 0; }
        break;
    case St::Active:
        if (slow) { if (++slow_windows_ >= 2) { st_ = St::NoVrr; slow_windows_ = 0; } }
        else { slow_windows_ = 0; }
        break;
    case St::NoVrr:
        // 只能由外部事件复位（换链 / 人工 / 面板恢复后再探测）
        break;
    }
    // 日志必须同时给出 proxy 与"需要人工看 OSD"的提示；comp_follow 只做旁证。
    log(w, st_, comp_follow);
}
```

## 附录 B：一次 VRR 批的时序（k=3，D=26.3ms）

```text
producer 发布批 i        a_i
  └ host.acquire         a_i + prep(6ms)
      └ xefg.begin       tag: MV/Depth/HUDless + constants + present_id
          └ host.submit  Present(1,0)  → 立即返回（VRR）
              ├ 面板在 1/(3/26.3)=114Hz 的节拍上扫描 3 帧
              └ ack(seq)   → producer 回收槽
下一批 a_{i+1} = a_i + 26.3ms（输入慢时）→ D 慢跟随 26.3 → 面板 114Hz
```

## 附录 C：口径提醒

- `out` 有两种：**声明**（`k/D`，host 说它要多少）与**实测**（`1/present 间隔`）。
  两者长期差 >2% 说明"host 的 D 没有兑现"（pacer 量化/XeFG 合并/链回压），必须查。
- 面板刷新率**只有 OSD 可信**；所有进程内数字都是代理，日志里必须带 `(proxy)`。
- 任何"看起来平滑"的结论都必须同时给出 `out_decl`、`out_meas`、`present p99` 与 OSD 读数。

---

### 28.11.8 P2b 接线（真 MV/Depth，待真机）

```text
[prep 队列 = COMPUTE]                      [present 队列 = DIRECT]
 colour: WGC -> ColourBridge.convert        wait(prep_fence)
 mv/depth: slot -> copy_to_local          -> sink -> backbuffer (CopyTextureRegion)
           -> MvDepthUpscale(4K)          -> tag backbuffer + MV/Depth + constants
   Close -> Execute -> Signal(prep_fence)  -> Close -> Execute -> XeFG present -> ack
```

为什么要分两条队列（v3 形态）：MV/Depth 拷贝 + 联合上采样 + 颜色 convert 合起来 ≈7ms，
和 tag/Present 挤在同一条 list 上时，`present` 的耗时会从 ~1ms 涨到 14~17ms（实测），
之后所有"Present 是否阻塞 / VRR 是否生效"的结论都会被这条假信号污染。

宿主新增（`MGPU_HOST_FG_MV=1` 才启用，`FG_K>=2`）：

| 环节 | 做法 | 说明 |
|---|---|---|
| 取帧 | `ring.acquire_next()` FIFO；拿不到就空转（VRR 不补帧） | 与 v3 同语义 |
| 同步 | `queue->Wait(ring.fence(slot), fence_value(slot))` | GPU 侧排队等 producer 写完 |
| 拷贝 | `ring.copy_to_local(slot, list)` | 已封装 barrier + 码流解码 + 尺寸 |
| 上采样 | `MvDepthUpscale::record(list, mv_local, ssw, ssh, dep_local, ssw, ssh)` | 联合保证 MV/Depth 同尺寸 |
| tag | `tag_res(... up.mv()/up.dep(), MOTION_VECTOR/DEPTH)` | 必须是本地纹理（共享堆槽会被 XeFG -4 拒） |
| 失败 | 拷贝/上采样失败 → `ack` + 丢这一帧（不给 XeFG 缺 MV 的帧） | 否则 -4 |

脚本 `85_vrr_host_fg_mv.bat`：**k=2**（42fps×2=84Hz 在带内；k=3 会 126Hz 超供 → 那是 P3 的事）。

**已知简化（下一步）**

1. **colour 与 MV 是"粗配对"**：colour 来自 WGC（滞后 1~2 帧），MV 来自 xm 环（FIFO），
   没有按 marker/frame_key 对齐 → 快速运动时可能有轻微拖影。v3 用 marker 精确配对。
2. **没有 HUDless/UI patch**：UI 会被插值糊（v3 的 mode 4 支撑域）。
3. **没有 prefetch**：槽→本地是两次拷贝（≈7ms）落在关键路径上，会抬高 Present 前延迟。
4. k 仍由 `MGPU_HOST_FG_K` 固定；自适应 k/D 是 P3。

**v3 消费端细节：一比一搬运清单（本轮全部接完）**

| v3 消费端细节 | 宿主实现 | 状态 |
|---|---|---|
| ring 初始化 / 等 producer | `ring.init(dev)` 轮询 30s | ✅ |
| FIFO 取帧（`pick_next_key` 自愈） | `ring.acquire_next()` | ✅ |
| 生产者槽 fence（GPU 侧等） | `queue->Wait(ring.fence(slot), fence_value(slot))` | ✅ |
| 槽 → 本地副本（含码流解码） | `ring.copy_to_local(slot, list)` | ✅ |
| MV/Depth **联合上采样** | `MvDepthUpscale`，两级(src=槽/pool → dst=输出) | ✅ |
| **双队列** prep(COMPUTE) / present(DIRECT) | `q_prep + prep_fence + 双 list/alloc` | ✅ |
| **poll_reinit**（重排版重开 + 上采样重建） | 每 500ms，`ring.poll_reinit(dev)` | ✅ |
| **prefetch**（Present 后预取下一槽） | 两台 pool 交替 + 两台 upscale，`MGPU_HOST_PREFETCH` | ✅ |
| **HUDless/UI 支撑域（mode 4）** | `HudlessReconstruct` + `tag_res(HUDLESS_COLOR)` | ✅ |
| ack（publication token，Present 后） | `ring.ack(seq)` | ✅ |
| pace / cadence / PresentBudget | **按用户要求排除**（节奏控制） | — |

细节（与 v3 一致）：

- prefetch 只对 **raw 槽**（`stream_codec==0`）做；码流槽回退到 `copy_to_local` 解码，
  避免在空窗里跑码流解码（v3 用同一条件 `!mv_c && !dp_c`）。
- prefetch 命中条件 `pf_valid && pf_slot == 本次 acquire 的 slot`，命中则本帧 prep
  只剩一次上采样 dispatch（4K 拷贝已在上一帧 Present 的空窗里完成）。
- `flip` 每回真 Present +1，上采样实例在 `up2[flip&1]` 间交替 ——
  prefetch 写的 pool 与 XeFG 正在读的 `up2[]` 永远不是同一份。
- HUDless 与 v3 同序：先 `sink -> backbuffer` 拷贝，再 `hud.record(list, dev, sink, ui_patch)`，
  最后 `tag HUDLESS_COLOR`（validity = UNTIL_NEXT_PRESENT）。

**未接（按用户要求排除）**：pace 发布（`MGPU_HOST_PACE=1` 仅留作固定刷新回退实验）、
cadence / 分数批 / PresentBudget 的网格。


| 态 | FG | k | 说明 |
|---|---|---|---|
| 1X | `set_enabled(false)` | 1 | 直通（P1 形态），k=1 时不消费 xm 槽、不打 MV tag |
| MEASURE | off | 1 | ≥1.2s，采 `DfSync.cap.work_p50` → `w`（3 样本 5% 稳定） |
| RUN | `set_enabled(true)` | `k_decide(w)` | 换档才调 `set_interp(k-1)` |

- 决策/迟滞/发布复用已单测的 `ConsumerControl`（`tick`/`publish`）；
- **`pace` 默认不发布**（`MGPU_HOST_PACE=0`）：VRR 下 producer 必须**自由跑**，`D` 才能跟随它；
  一旦发布 `pace`，producer 的限帧器会把游戏钉在 `k/vblank`，VRR 就退化成"固定刷新 + 限帧"。
  `MGPU_HOST_PACE=1` 只留给**固定刷新回退**（P4）实验。
- 脚本 `86_vrr_host_auto.bat`（自动档，30s）：看 `ctl 1X -> MEASURE -> RUN -> k=N`。
