# 37 · v4 consumer：不依赖 VRR 的实现（结论与方案）

> 2026-12-10。前置：R0–R2 抽象重构已完成并真机验证（35 §4.2.1）、R3 presenter 线程已落地
> （默认关，35 §4.2.2）、输入链已切到 DLSSG/tag lane（1X 呈现 + 相机/jitter/mvScale 正确）。
> 本文只做**决策与设计**，不含代码改动。

---

## 0. 结论

| 问题 | 结论 |
|---|---|
| 继续依赖 VRR？ | **不**。AMD FreeSync 在正常使用（桌面/切窗/视频）下副作用明显；游戏场景开 VRR 仍非推荐做法，只有"降空闲功耗"这一诉求的用户才会开 |
| 现有 consumer 能直接去掉 VRR 吗？ | **不能**，它有多处**结构性**依赖（见 §1），不是换个 env 就行 |
| v4 要不要重写？ | **要**，但**不是从零**：R0–R2 已经把"采集/准备/呈现/观测"拆成了与呈现模式无关的形状，v4 = **换掉 pacing 与 present 两段**，其余基本复用 |
| 预期收益 | ①不再有 VRR 的刷新率调制（闪烁来源之一消失）②行为对"面板是否支持 VRR"完全无关，可发布给普通用户 ③呈现节拍对 vsync 锁相，抖动上限由 vblank 决定（更可预测） |
| 预期代价 | 没有 VRR 兜底 ⇒ **输出必须钉住面板刷新率**，任何节拍误差都会变成丢/补一个 vblank（可见顿挫）。所以 v4 的 pacing 必须比 96e 更"硬" |

---

## 1. 现有 v3/96e consumer 里**与 VRR 绑定**的部分

| # | 位置 | 现在做什么 | 为什么是 VRR 特有 |
|---|---|---|---|
| 1 | `MGPU_VRR_PRESENT=3` | `Present(0, ALLOW_TEARING)` | 靠 VRR/tearing 吸收"不在 vblank 上"的 present |
| 2 | `k_gear_sw` 的 `hz` | `H = C·(1 − C/3600)`（120Hz→116） | 专门为了**停在面板上限以下 3.3%**（VRR 的 "at refresh" 死区） |
| 3 | `stage_pacing` 的 `pacing_set_flip_anchor` | 每批把网格锚到 `SyncRefreshCount`（面板翻转计数） | VRR 下网格要跟着**面板实际刷新的时刻**走 |
| 4 | `flip_meter` sw lane | FSR3 cadence 自算网格 | 同上：为 VRR 提供"软 vsync" |
| 5 | `VrrPolicy` | 判定 `flip_vrr / lfc / fixed`、切 present 模式 | 纯 VRR 遥测与状态机 |
| 6 | 35 §36 的"零余量"问题 | 批周期 ≡ 网格周期 | VRR 下 out≈面板且要逐 vblank 命中 |
| 7 | `fd` 静默期/`lfc_risk` | 低帧补偿判断 | 只有 VRR 才有 LFC |

**结论**：1–5 都是"贴着面板翻转走"的机制。非 VRR（固定 120Hz + vsync）时，节拍源从"面板实际翻转"变成"**名义 vblank 时钟**"，这些机制要么删除，要么换成 vblank 锁相。

---

## 2. v4 的目标形态

```
游戏(1X, DLSSG/tag 输入) ──► xm 环(MV/depth/ui-patch) ──┐
        │                                              ▼
        └─► WGC(颜色) ──────────────► [stage_capture]  （R0 已拆好，R3 可放 worker）
                                          │ PrepSlot（深度 1）
                                          ▼
                                    [stage_prepare]：convert / upsample / hudless-recon(patch) / ui
                                          │
                                          ▼
                                    [stage_present]：sink→bb + tag(mode 4) + Present
                                          ▲
                        [stage_pacing]：**vblank 锁相节拍器**（唯一 pacer）
```

- **节拍源 = 名义刷新（C=120）+ vblank 锁相**，不再读 `SyncRefreshCount` 当锚点（只用来做遥测/漂移矫正）。
- **输出 = C/k × k = C**：`k` 保证 `k·in` 落在 `[C·0.92, C]`，presenter 每个 vblank 正好一个 present。
- **present 模式**：默认 `sync=1`（FLIP_DISCARD，tear-free）；可选 `tearing`（`sync=0 + ALLOW_TEARING`，给追求最低延迟的用户）。
- **不再有"余量"概念**：`H` 就是面板 `C`（不是 116）。

---

## 3. 方案（分四步，每步可独立验收）

### V0 · 摘除 VRR 依赖（不重写，先让 96e 跑在非 VRR 上）

| 动作 | 落点 |
|---|---|
| `H = C`（去掉 `C(1−C/3600)` 与 `FLOOR_PCT` 的 100% 语义） | `k_gear_sw` 的 `hz` 初始化 / `FsrGearConfig` |
| present 改 `sync=1`（`MGPU_VRR_PRESENT=1`） | `stage_present` 的 `present_sync/present_flags` |
| 关掉 `pacing_set_flip_anchor`（网格改名义时钟） | `stage_pacing` |
| `VrrPolicy` 退化为"固定 FLIP"（保留接口，不再驱动模式切换） | `stage_window` |
| 真实机验收：`flip_hz ≈ 120`、`rpp ≈ 1.0`、`out_decl ≈ 120`、无 vrr=active | — |

> V0 的意义：**先证明"没有 VRR 也能跑"**，同时把 §36 的"零余量"问题暴露成纯 vsync 问题（更容易定位）。

> **2026-12-10 实测修正（见 39 §9/§15/§17）**：V1 的软件网格**默认关闭**。
> 供给被钉在 `C/k`（credit 关 + 相位保持 limiter）之后，网格由 `Present(sync=1)` 提供；
> V1 只增加延迟（最多 +33ms）、不改善稳定性。保留为 opt-in（`MGPU_PACER=1`）。

### V1 · 硬 vsync 节拍器（v4 pacing）

- 时钟：`QPC` + `C` 名义周期；用 `IDXGISwapChain2::GetFrameLatencyWaitableObject()`（waitable）做**真正的 vblank 门**（96e 已建 waitable，只是没用它节拍）。
- 每个 vblank 一个 present；**迟到则记 `late` 并滑一格，绝不补帧**（补帧=双 present 同一 vblank=丢一帧）。
- 首帧对齐：`GetFrameStatistics().SyncQPCTime` 取一次相位，之后只做**慢速漂移矫正**（PLL，时间常数 ~5s），不再逐批重锚。
- 输出：`periodNs = 1e9/C` 固定；`k` 由 `in` 决定（`k = ceil(C/in)`，夹在 `[k_min, k_max]`）。

### V2 · k/限帧环（非 VRR 版）

- 目标从"收获率 ≥ floor"改成"**k·in 落在 [0.92C, C]**"：低于 0.92C 就升 k，高于 C 就降 k（滞回 5%）。
- 生产者限帧：`cap = C/k`（与现在同形，但 C 是真实刷新）。
- 去掉 LFC/`lfc_risk`/`fix_off` 这些 VRR 概念。

### V3 · 收编 R3（可选但推荐）

- 非 VRR 下"呈现必须锁 vblank"，**capture 阻塞会直接造成丢 vblank** ⇒ R3 的 presenter/worker 拆分在这里才真正有收益（capture 在 worker，present 侧永不因采集而迟到）。
- `MGPU_PF_THREAD` 仍是开关，v4 里建议**默认开**（因为收益机制不同了：不再是"减少抖动"，而是"防止 capture 拖累 vblank"）。

---

## 4. 保留 / 改造 / 删除 清单

| 组件 | 处理 |
|---|---|
| `stage_capture/prepare/present/window` 五段骨架 | **保留**（R0 的成果） |
| `PrepSlot` + `Depth1Handoff` | **保留**（与呈现模式无关） |
| colour / MV / depth / HUDless(mode 4) / ui-patch 链路 | **保留** |
| DLSSG tag 输入 lane（strip + fake player + 8 钩子） | **保留** |
| `k_gear_sw` | **改造**：H=C、判据换成 vsync 带、删 LFC |
| `flip_meter`（sw/os/driver lane） | **删除**（非 VRR 用 waitable/vblank 即可） |
| `VrrPolicy` / `MGPU_*VRR*` | **删除**（或退化成常量 FLIP） |
| `pacing_set_flip_anchor` | **替换**成 V1 的慢速 PLL |
| `flip_queue`（GPU 闸门） | **可选保留**：非 VRR 下它变成"防撕裂/防超供"的辅助，默认关 |
| `credit` / 生产者限帧 | **保留** |

---

## 5. 验收判据（非 VRR 场景，同场景 60s ×3）

| 指标 | 目标 | 说明 |
|---|---|---|
| `flip_hz` | **119.5–120.5**（p50），p5 ≥ 118 | 固定刷新，无调制 |
| `rpp` | **1.00**（p95 ≤ 1.02） | 一次 present 一次刷新 |
| `out_decl` | 120 ± 1 | `H = C` |
| `present` p50 | ≤ 9ms | 不再有"睡到网格"的 33ms |
| **丢 vblank 次数** | **≤ 1 / 30s** | 新指标：`late` 计数（取代 `ready_to`） |
| 体感 | 无撕裂、无亮度调制 | VRR 闪烁在结构上消失 |

---

## 6. 风险与未知

1. **没有 VRR 兜底**：节拍误差直接变成丢/补 vblank。若 96e 的 4–5% displaced 在 vsync 下变成"丢 vblank"，说明**输入侧 k·in 必须严格落在带内**，不能靠 VRR 吸收。
2. **vsync 增加延迟**：`sync=1` 本身就是"present 阻塞到 vblank"，配合 `k=4` 的批预算，端到端延迟比 96e 高约 1 个 vblank。若用户追求低延迟，走 `tearing` 档。
3. **驱动/合成器**：窗口化 FLIP + vsync 在 DWM 下仍是"合成器节奏"，不是硬 vblank；真正硬锁需要在全屏优化/独占下才准。V0 验收要先量出"窗口化 vsync 的真实抖动"。
4. **XeFG 自己的 pacer**：`pacing_set_fixed_interval_ns(1e9/C)` 必须与 V1 的 vblank 同源，否则两个 pacer 打架（v2 的老坑）。

---

## 7. 建议顺序（最小风险）

```
V0（1 天）→ 先让 96e 跑 sync=1 + H=C，量出"窗口化 vsync 的真实抖动"
   │        若丢 vblank ≤1/30s → 直接进 V2 收尾，v4 只是"删 VRR 概念"
   │        若丢 vblank 很高   → 必须做 V1（waitable vblank 门）+ V3（presenter 线程）
   ▼
V1（1–2 天）vblank 锁相 pacer（waitable + 慢速 PLL）
   ▼
V2（0.5 天）k/限帧环改 vsync 带
   ▼
V3（已有代码）MGPU_PF_THREAD 默认开
```

**一句话**：v4 不是新写一个 consumer，而是**把 96e 的"贴着面板翻转走"换成"贴着名义 vblank 走"**，并删掉为之存在的一整套 VRR 机制（flip meter / VRR policy / LFC / anchor）。R0–R2 的抽象让这件事只剩 `stage_pacing` + `stage_present` 两处改动 —— 这正是先做抽象重构的价值兑现。
