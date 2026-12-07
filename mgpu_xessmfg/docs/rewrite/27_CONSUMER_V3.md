# 27 · Consumer v3：单线程 + 自持交换链 + VRR 窗口

> 前置结论：**v2（A/B/C 三线程 + XeFG 代建交换链）彻底废弃**。本文件是 v3 的实现契约。
> 依据：`26_CONSUMER_V2.md` §26.20~§26.28 的全部实测数据 + `lock_frame 1.3.3` 的定稿配方。

---

## 27.1 为什么废弃 v2（数据）

| 维度 | v1 单线程（已验证） | v2 三线程（实测） |
|---|---|---|
| 40×3（25ms 批） | ps=40、D=25.0、out=120、present 3.9~5.1ms | ps=37、out≈111、present **2.2~17ms 波动** |
| 池/环 | 池即用即还 | `ring 0~2`、`pool=0/4` |
| 节奏器 | 1 个（Present 阻塞即节奏） | 3 个（B 网格 + XeFG pacer + credit）→ 反复打架 |
| colour↔MV/depth | 同一次迭代局部变量，天然绑定 | 共享 `colour.sink` 竞态（§26.28 才修） |
| k=4 / 4x MFG | 30×4 大规模验证通过 | **bb=0 冻屏** |
| 交换链所有权 | 自己创建 | **XeFG 代建**（切全屏即 `INVALID_CALL`） |

**结论**：双线程在"Present 本身就是节奏器"的前提下**没有任何吞吐收益**，却引入 5 类结构性 bug。

## 27.2 v3 总体架构（单线程）

```
main()
 ├─ 建窗口（WS_POPUP 覆盖显示器）+ 设备/队列
 ├─ **自建交换链** → InitFromSwapChain 交给 XeFG（所有权转移）
 └─ while (!quit) {
       ① 泵消息 / 维持叠窗置顶 / 每秒指标(smt + JSONL)
       ② 抽干 WGC：colour.update()（只入桥，不拷贝）
       ③ 三态 tick（每 100ms）：1X / MEASURE / FG  → 发布 pace + credit flags
       ④ acquire_next（严格 FIFO）→ 等 producer 槽 fence
       ⑤ 一个 command list 做完：convert → MV/depth copy/upscale → tag_res
          → sink→backbuffer copy → tag_constants → set_present_id → backbuffer rect
       ⑥ frameRenderTime = PresentBudget(max(k·vblank, 游戏时钟中位))
       ⑦ Present(0, 0)      ← **阻塞即节奏**（= lock_frame），无 tearing
       ⑧ 立即还池 + 单调 ack（ack_advance）
    }
```

**核心不变式（v1/lock_frame 的形态，结构上不可能出错）**
1. 单队列、单循环 → 颜色/MV/depth 在同一次迭代内绑定；
2. Present 阻塞 = 唯一节奏器 → 不引入任何软件网格；
3. 池即用即还 → 无池竞争；
4. `frameRenderTime` 与"这一批实际覆盖的时间"严格一致。

## 27.3 FG 态处理：**直接复用 lock_frame 1.3.3**

| 环节 | lock_frame 的做法（照搬） | v3 的落点 |
|---|---|---|
| 每批张数 | **固定**（`--interp N`），不改 n | `k` 由 MEASURE 决定后固定 |
| `frameRenderTime` | `rt_auto_feed_ms()`：`max(m·vblank, 游戏时钟中位)` + 2% 死区 + 放宽 +0.5ms/批 | `PresentBudget`（已实现、已单测） |
| 输入速率来源 | **游戏时钟**（`frames[].frame_qpc_ms`），不用我们自己的到达时刻 | `p.qpc_us` 差 → 16 样本中位 |
| 呈现 | `Present(0, 0)`、`SetMaximumFrameLatency(1)`、无 tearing | 同 |
| 节奏 | 无网格；`gpu_throttle()` 等上一帧 GPU 完成 + `xellSleep()` | 等 producer fence + Present 阻塞 |
| 单帧尖峰 | `rt spike`：本批 `round(gap/vb)·vb` | 可选（§26.20 已记录） |
| 窗口 | 无边框覆盖显示器 | 见 §27.5（VRR） |

**明确不做**（都试过且证明有害）：软件呈现网格、分数批 cadence、`ALLOW_TEARING`、B 线程、prepared ring。

## 27.4 三态机（沿用 v2 的 `ConsumerControl`，但发布点在单线程里）

| 态 | FG | k / credit | 说明 |
|---|---|---|---|
| **1X** | `set_enabled(false)` | k=1、credit **关** | 原样放行；生产端 limiter 不 engage |
| **MEASURE** | `set_enabled(false)`（1X 通路 + 采样） | k=1、credit 关 | 采 `w = cap.work_p50`；`measure_stable` = 3 样本 + **最短 1.2s**；`k_decide(w, cap区间)` 一次定档 |
| **FG** | `set_enabled(true)` | k=定档、credit **开**（只防溢出） | 生产端 PaceLimiter 按 `k·vblank` 限帧；消费者固定倍率补帧 |

**必须遵守的两条**（v2 踩过的坑）：
1. `pace` 与 `df_credit_flags` **必须在 auto 与固定档两种模式下都发布**（v2 只在 `k_auto` 里发 → `engage=0 / dead=1 / lead=53 / 环回绕 / 冻屏`）。
2. ack 必须**单调**（`ack_advance`），否则环回绕后 ack 冻结 → credit 看门狗放行 → 正反馈。

## 27.5 窗口与 VRR（v3 新增，关键设计）

> **后续演进**：本篇的窗口/交换链/VRR 判定/呈现节奏将在 `28_VRR_HOST.md` 中被抽成
> 独立"宿主"（host），采集与 FG 作为 stage 注入。27 的配方不变，只是搬进 host。

### 27.5.1 为什么必须"自持交换链"

`lock_frame/modules/040_cadence.inc:1188-1297` 的阶梯：
1. 先试 `InitFromSwapChainDesc`（XeFG 代建）；**`--den>1`/缩放时跳过**（库不保留 `DXGI_SCALING_STRETCH`）；
2. 失败则**自己建**：`CreateSwapChainForHwnd` 依次试 4 组 `format × effect`
   （`10bit FLIP_DISCARD` → `10bit FLIP_SEQ` → `8bit` → `FP16`），
   窗口先用我们的 popup，再退到 `STATIC + TOPMOST|TRANSPARENT|NOACTIVATE|TOOLWINDOW`；
3. 再失败则 `CreateSwapChainForComposition` + **DirectComposition**（这条天生为直翻/MPO 设计）；
4. 最后 `xefgSwapChainD3D12InitFromSwapChain(h, queue, &ip)`，**`pApplicationSwapChain` 用 `Detach()` 转移所有权**。

> v2 走的是第 1 条且**没有回退**，所以：BufferCount 写死 4、flags 不可控、切全屏就 `INVALID_CALL`（68 全黑）。

### 27.5.2 VRR 的四个条件（v3 全部满足）

| 条件 | v3 做法 |
|---|---|
| 提交方式 | `Present(1, 0)`（VRR 必需；与 tearing 互斥）。`Present(0,0)` 仅作无 VRR 的回退 |
| 直翻/MPO | **去掉第二个 layered 窗口**：OSD 直接画进后缓冲（quad pass），不再建 `WS_EX_LAYERED` 窗 |
| 窗口 | `WS_POPUP` + `WS_EX_TOPMOST|WS_EX_TRANSPARENT|WS_EX_NOACTIVATE`，**覆盖整块显示器**（`MonitorFromWindow`+`GetMonitorInfo`）；`WS_EX_TRANSPARENT` 让输入穿透，不必自己转发 |
| 交换链 | **自建**：`BufferCount=2`（lock_frame 默认）、`FLIP_DISCARD`、`ALPHA_MODE_IGNORE`、`SetMaximumFrameLatency(1)` |

### 27.5.3 VRR 判定与自动回退（可测）

```
启动时：尝试 Present(1,0)
每 1s 统计 present 平均耗时：
  < 3ms  → VRR 已接管（面板跟着输出速率走）→ 保持
  > 6ms 且连续 2s → 判定无 VRR → 自动切 Present(0, 0)（非阻塞优先）+ 日志
启动日志必须打印：窗口矩形 / 交换链来源(hwnd|composition|desc) / present 模式
```

> 61/68 的教训：没有这条自动回退，`sync=1` 在无 VRR 的机器上会把 B/主循环饿死 → 黑屏。

## 27.6 复用清单（v1/v2 实验出来的优化点）

| 保留 | 出处 | 理由 |
|---|---|---|
| 三态机 + `k_decide`（cap 区间迟滞） | v2 §26.19 | 35~40fps → k=3 已验证 |
| `PresentBudget`（rt=max(k·vb, 中位)） | v2 §26.20 = lock_frame | 预算不许撒谎 |
| 游戏时钟 16 样本中位 | v2 §26.23 | 避免自激 |
| `ack_advance` 单调 ack | v2 §26.27 | 防 credit 冻结 |
| fixed-k 也发布 pace/credit | v2 §26.27 | 否则 `engage=0/dead=1` |
| `SmoothStats` + JSONL | v2 §26.19 | 量化平滑度 |
| `MGPU_V2_*` 诊断环境变量思路 | v2 | A/B 可测 |
| **丢弃**：A/B/C 线程、prepared ring、`re_time` 网格、cadence、tearing、`pres_alloc` 单份、sink 共享读取 | — | 全部证明有害或多余 |

## 27.7 验收判据

| 项 | 目标 |
|---|---|
| 1X 态 | 画面与游戏一致，`present<3ms` |
| MEASURE | ≤1.5s 完成，日志 `ctl state=1 → 0 k=N`，`w` 为 GPU 忙时中位 |
| FG 态 40×3 | `ps≈40`、`out=120`、`present 3~5ms`、`lead≤6`、`drop=0`、`smt cv<0.08` |
| FG 态 30×4 | 同上，`ps≈30`、`out=120`、`bb≠0`（4x 若仍失败，判为 4K 上 MFG 上限） |
| VRR | 启动日志给出 `present` 均值趋势；VRR 生效时 `present<3ms` 且无自动回退 |

## 27.8 实施顺序

1. `consumer_v3_win.cpp`（单线程骨架，从 v1 取循环 + 从 v2 取已验组件）；
2. 自建交换链 + 阶梯回退（§27.5.1）；
3. OSD 画进后缓冲（去掉第二个窗口）；
4. VRR 探测 + 自动回退（§27.5.3）；
5. CMake target `mgpu_consumer_v3` + harness `70_v3_base` / `71_v3_fixed` / `72_v3_report`；
6. v2 target 从构建里移除（源码保留一个版本作参考）。
