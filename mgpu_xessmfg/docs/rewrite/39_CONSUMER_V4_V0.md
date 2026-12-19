# 39 · v4 落地（第 ② 轮）：main 拆分 + V0

> 2026-12-10。承接 37（v4 决策）与 38（交接）。本轮把 38 §3 建议的顺序执行掉：
> **① 先拆 main 的初始化**（纯搬家，零行为变化）→ **② 再做 V0**（摘掉 VRR 结构性依赖）。
> 全部改动都在一个文件（`src/runtime/vrr_host_win.cpp`），未动 CMake、未动任何头文件契约。

---

## 1. ① 拆 main 的初始化（纯搬家）

| 项 | 前 | 后 |
|---|---|---|
| `main()` | 1246 行（16 个小节全内联） | **135 行**（参数 → 8 个 `host_init_*` → 循环骨架 → 收尾） |
| 新增 | — | 8 个初始化函数 + `host_shutdown` + 2 个小结构 |

```text
int host_init_params (HostInitParams& p)                 // env → 参数（无 D3D）
int host_init_window (HostCtx&, HostInitParams&, HostSetup&)   // 显示器 + 隐藏窗
int host_init_device (...)                                // DXGI + D3D12 队列/fence + D3D11
int host_init_chain  (...)                                // 交换链/颜色/XeFG 接管/pacing 归属/k 初值
int host_init_targets(...)                                // RTV + 亮条 + 首帧转换
int host_init_inputs (...)                                // 合成 MV/Depth + xm 环 + HUDless
int host_init_session(...)                                // DfSync 握手基线 + 成员表 + credit
int host_init_overlay(...)                                // TOPMOST / 输入所有者 / z 序 / 几何
int host_init_capture(...)                                // 游戏窗口 + WGC + 颜色桥
void host_shutdown       (...)                            // 收尾（释放顺序与原来一致）
```

**纪律**：段内局部量零重命名；失败返回码保持原值（`host_init_*` 返回 `int`，
`main` 直接 `return rc`）；调用顺序与原文逐条一致
（params → window → device → chain → targets → inputs → session → overlay → capture → policy → loop → shutdown）。

只有两类"跨段量"被搬进结构：

- `HostInitParams`：`vcfg / force_off / secs / game_secs / rates / nrates / host_osd /
  latency1 / want_fg / no_bar / trace_on / want_game / env_present / game_exe(_buf) / jf`
  ＋ v4 三个开关（§2）。
- `HostSetup`：`MONITORINFO mi`、`mw/mh`、`factory/pick/out`、`scd`（`DXGI_SWAP_CHAIN_DESC1`）、
  `ct_mode/click_through/layered_ct`。

**校验方式**：把每个新函数的函数体做**反向改名**后与原文对应行区间逐行 diff ——
除"被搬进结构体的 5 处声明（`mi/factory/pick/out/scd`）、`(void)p/s`（防 /W4 C4100）、
V0 改动本身"外**逐行一致**；另外按函数比对 `; { } ( )` 计数，差值全部可由
"函数签名 / `return 0;` / `(void)` 行 / 被搬走的声明"解释；全文件 `{ } ( ) [ ]` 净计数为 0。

> 尚未分文件（38 §3 的 ③）：`host_init_*` 还在同一 TU 的匿名命名空间里。
> 这样 ③ 只剩"整段搬到 `host_init_win.cpp` + 结构搬进 `host_ctx.h`"，不必再改逻辑。

---

## 2. ② V0：摘掉 VRR 的结构性依赖（37 §3 表）

| # | 动作 | 落点 | 回退开关（默认） |
|---|---|---|---|
| 1 | **`H = C`**：不再停在 `C·(1−C/3600)`（120→116） | `host_init_session` 的 `rs_cap`；`stage_pacing` 里两处 `gc.hz` 兜底（`116.0` → 面板 Hz） | `MGPU_V4_H_EQ_C=1`（开；`0` 回 116） |
| 2 | **present `sync=1`**（FLIP_DISCARD，tear-free） | `host_init_params` 的 `env_present` 默认 1；`stage_present` 沿用 `present_sync(use)` | `MGPU_VRR_PRESENT` 未设=1；`auto`/`0`=策略；`2`=tearing；`3`=immediate |
| 3 | **关掉每批重锚**（网格跟名义 vblank） | `stage_present`：`if (h.flip_anchor) pacing_set_flip_anchor(...)` | `MGPU_FLIP_ANCHOR`（默认 0；`1` 恢复） |
| 4 | **`VrrPolicy` 退化为固定 FLIP**（接口/遥测保留） | `stage_window`：`want = h.vrr_drive ? r.mode : Vsync`；`main`：`h.mode` 同规则 | `MGPU_VRR_POLICY_DRIVE`（默认 0；`1` 恢复驱动） |

两个开关通过 `HostCtx` 的 `flip_anchor` / `vrr_drive` 两个字段落到 `stage_*`
（`HostCtx` 只加两行，语义注释在字段上）。

---

## 2.1 V1：名义 vblank 锁相 pacer（`include/mgpu/runtime/vblank_pll.h`）

纯核（Linux 单测 43 项）+ 薄 Win32 胶水（`pacer_wait/advance/observe`，在 `vrr_host_win.cpp`）。

| 项 | 说明 |
|---|---|
| 节拍源 | `QPC + 1/C` 名义周期；相位只来自 `GetFrameStatistics().SyncQPCTime`（低频分量） |
| 网格周期 | **`k/C`** —— 一次 host `Present` = 一个 k 帧的批，屏幕按连续 k 个 vblank 显示 |
| 推进 | 每个成功的 present 推进一格；**迟到 = 跳格，绝不补帧**（补帧会丢一帧） |
| 相位 | 一阶 PLL（gain 1/64 ≈ 0.53s @120Hz），单次矫正 ≤0.25ms（坏样本拽不走相位） |
| waitable | `IDXGISwapChain2::GetFrameLatencyWaitableObject()` **只做批级门**（有可渲染后缓冲），相位仍靠 QPC 网格 |
| 观测不到翻转 | 连续 10 次拿不到 `SyncQPCTime` ⇒ 退到"自由跑网格"（锚 NOW−period，立刻提交第一帧） |
| 遥测 | 每秒行/JSONL 新增 `v4late=<滑格数>`、`pll=<locked>`、`corr=<ns>` |

env：`MGPU_PACER`（默认 1；`0` = 96e 行为）、`MGPU_PACER_WAITABLE`（默认 1）。

## 2.2 V2：vsync 带 k 环（`include/mgpu/runtime/k_band_vsync.h`）

纯核（Linux 单测 64 项）。判据只有一条：**`k·in ∈ [0.92C, C]`**。

- 低于下沿 → 升 k；高于上沿 → 降 k；带内不动。`k` 初值 `ceil(C/in)`（V1 的结论）。
- **T 恒为 1/C**（`pacing_set_fixed_interval_ns`），换档只动 `cap = C/k` —— 这是与 34 的 gear 的最大区别。
- 滞回（Schmitt）：Up 之后要 `ratio > hi+hyst` 才降；Down 之后要 `ratio < lo−hyst` 才升。
- 闸门：`windows=3` 个 100ms 窗口 + `dwell=2s` + 温度门（outputs/batches）+ 饱和（顶到 k_min/k_max 时不动）。
- 与 presenter 解耦：**不要求 `flip_meter_lane()==1`**（37 §4 要删的那套"贴面板翻转"的 presenter 与 k 决策无关）。
- 遥测：`band: k=… act=… why=… ratio=… band=… cap=… in=…`；每秒行新增 `band_k=`。

env：`MGPU_K_BAND_VSYNC`（默认 1；`0` = 回退 `k_gear_sw`）。k 的可动范围仍由
`MGPU_FSR_KMIN/KMAX`、`MGPU_MFG_INTERP` 决定（同一套 env 语义）。

## 2.3 V3：present/worker 拆线程默认开

`MGPU_PF_THREAD` 默认 **1**（R3 的 presenter/worker 拆分）。非 VRR 下它的收益从
"减抖动"变成"capture 阻塞不再拖累 vblank"：present 侧永远按网格准时提交。
`=0` 回退五段同线程。


**为什么 V0 会同时改变 k 的选择**：`H` 一旦等于面板 `C`，`k_gear` 的
`cap = H/k` 与 `floor = 0.85·C` 都抬高了 3.3%，`k=3 · in=40` 正好落在 `C=120` 上
（原来只能靠 `k=4 · in=29`）。所以 V0 的首轮日志要看 `fsr: k=` 是否从 4 掉到 3，
以及 `out_decl` 是否 ≈120。

---

## 3. 启动日志（判断 v4 是否生效）

```text
[host] v4: H=C=1 flip_anchor=0 vrr_drive=0 (env 可回退，见 37 §3)
[host] v4 engine: pacer=1 waitable=1 k_band=1 C=120Hz period=8333us k=[2,4]
[host] policy: state=unknown mode=V1 (drive=0)
[host] pacer: on=1 waitable=0000... C=120Hz period=8333us
[host] handshake pending: cap=120 refresh=120 H=C=1 (loop-driven)
[host] pacer: no frame statistics -> free-running grid (33.33ms/batch, k=4)   ← 仅在拿不到翻转时
[host] band: k=4 act=1 why=0 ratio=0.967 band=1 cap=30.0 in=29.0 up=0.920 down=1.000
[host] PF thread ON: worker=capture+prepare, presenter=main (depth-1)
```

每秒一行（新增 3 个字段，在行尾）：

```text
... healthy=1 v4late=0 pll=1 corr=533ns band_k=4
```

| 字段 | 含义 | 期望 |
|---|---|---|
| `v4late` | 累计**滑格**数（1 格 = k 个 vblank） | 单调、30s 内增量 ≤ 1 |
| `pll` | 是否锁上相位 | 1 |
| `corr` | 上一次相位矫正量 | \|corr\| < 0.25ms |
| `band_k` | vsync 带环当前的 k | 与 `k=` 一致 |

---

## 4. 真机验收（统一判据见 40 §4）

```bat
96f_v4_vsync.bat                     :: v4（sync=1 + pacer + band + PF thread）
```

| 指标 | 目标 | 说明 |
|---|---|---|
| `flip_hz` | 119.5–120.5（p50），p5 ≥ 118 | 固定刷新，无调制 |
| `rpp` | 1.00（p95 ≤ 1.02） | 一次 present 一次刷新 |
| `out_decl` | 120 ± 1 | `H = C` |
| `present` p50 | ≤ 9 ms | 不再有"睡到网格"的 33ms |
| `v4late` 增量 | ≤ 1 / 30s | V1 的**核心判据**（丢 vblank 次数） |
| `mode` | 恒 `V1` | `vrr=` 只当遥测 |
| `band_k` | 稳定（不来回跳） | V2：滞回生效 |

> 若 `v4late` 高而 `present p50` 也高 ⇒ 节拍被 Present 本身拖住（vsync 阻塞），
> 应转 `MGPU_VRR_PRESENT=2`（tearing 档）或用 V3 的 PF thread 再压 capture 侧。

---

## 5. 回退矩阵（全部无需回滚二进制）

| 想要的状态 | env |
|---|---|
| 96e 原行为（VRR 形态） | `MGPU_V4_H_EQ_C=0` + `MGPU_VRR_PRESENT=auto` + `MGPU_FLIP_ANCHOR=1` + `MGPU_VRR_POLICY_DRIVE=1` |
| V0 但保留策略驱动（只改 sync/H） | `MGPU_VRR_POLICY_DRIVE=1` |
| V0 但 tearing（低延迟档） | `MGPU_VRR_PRESENT=2` |
| 关 pacer（96e 的"提交完立刻下一轮"） | `MGPU_PACER=0` |
| 不用 waitable（只按 QPC 网格睡） | `MGPU_PACER_WAITABLE=0` |
| k 回到 34 的 gear（收获率/下探/退避） | `MGPU_K_BAND_VSYNC=0` |
| present/worker 回五段同线程 | `MGPU_PF_THREAD=0` |

---

## 6. 状态与下一步

| 步 | 状态 |
|---|---|
| ① 拆 main 初始化 | ✅（纯搬家，逐行等价已校验） |
| V0 摘除 VRR 依赖（H=C / sync=1 / 关 anchor / 策略不驱动） | ✅ 代码落地，待真机量数据 |
| V1 名义 vblank 锁相 pacer | ✅ 纯核 43 项单测 + 胶水就位，待真机看 `v4late` |
| V2 vsync 带 k 环 | ✅ 纯核 64 项单测 + 胶水就位，待真机看 `band_k` / `out_decl` |
| V3 `MGPU_PF_THREAD` 默认开 | ✅ |
| 离线回归 | ✅ `ctest` 56/56（新增 2 个套件，共 107 项断言） |
| ③ 分文件 + v4 入口 | ✅ `vrr_host_win.cpp` 4470 → 12 个文件（见 40 §9）：`host_util/common/pacer/pacing/pipeline/present/window/init/run` + `host_ctx.h`；`mgpu_consumer_v4.exe`（v4 默认形态）与 `mgpu_vrr_host.exe`（legacy 基线）共用 `mgpu_win_host` |

剩下的（都排在真机数据之后）：

1. **③ 分文件** ✅ 已完成（40 §9）——后续新代码按"控制面/呈现面/输入面/遥测面"落位即可。
2. **删 flip meter**（37 §4）：`MGPU_K_BAND_VSYNC=1` 后 k 决策已不依赖它；先跑 A/B
   `MGPU_FLIP_METER=0` 证明呈现不受影响，再拆 `src/fg/flip_meter_*`。
3. **fakerFG 的 XeFG 拆除**（38 §3-5，可选）。

测试与验收的统一口径见 [`40_CONSUMER_V4_TEST_PLAN.md`](40_CONSUMER_V4_TEST_PLAN.md)。

---

## 7. 真机结果（第一轮，2026-12-10 晚）

环境：CP2077 城区驾驶，4K，HDR，面板 **VRR 关**、120Hz；每轮 60s（PF/采集稳态）。
脚本：`96e`(S0) / `96f`(S1) / `97`(S1b) / `ab_s2..s4`（临时 A/B，只是 96f 改一行 env）。

| 轮 | 配置 | flip p50 | flip **min** | rpp p50 | **present p50** | present p95 | k | v4late/s |
|---|---|---|---|---|---|---|---|---|
| S0 | 96e 基线（pacer/band off，H=116，sync=3） | 120.0 | 119.3 | 1.03 | **32.7 ms** | 33.9 | 4 | — |
| **S1** | **v4 全量** | 120.0 | 119.6 | 1.03 | **9.8 ms** | 24.9 | 4 | **1.07** |
| S1b | v4 入口（零 v4 env） | 119.9 | 118.2 | 1.03 | 12.7 ms | 26.7 | 4 | 1.35 |
| S2 | v4 但 `MGPU_PACER=0` | 120.0 | **109.4** | 1.03 | 16.1 ms | 34.2 | 4 | —（无 pacer） |
| S3 | v4 但 k 用 gear | 120.0 | 119.3 | 1.03 | 13.3 ms | 25.3 | 4 | 0.98 |
| S4 | v4 但 `MGPU_PF_THREAD=0` | 120.0 | 119.3 | 1.03 | 13.5 ms | 23.1 | 4 | 1.10 |

### 结论

1. **V1 的收益是真的**：`present p50` 32.7 → **9.8 ms**（−70%）。pacer 把"等到 vblank"从 Present 内部搬到了 Present 之前，
   所以 Present 本身不再被 vsync 阻塞；`flip/rpp` 与基线**完全一致**（120Hz 无调制）。
2. **S2 给了反证**：关掉 pacer 后 `flip` 的 **min 掉到 109.4Hz**（唯一一轮出现整秒掉速），`present p95` 34.2ms。
   说明 pacer 不是"看起来好"，它确实在保护节拍。
3. **`v4late` ≈ 欠供的必然量，不是 pacer 误差**：本场景 `k·in = 4×29 = 116 < C=120`，
   理论跳格 = `(1−116/120)×29 ≈ 0.91 /s`，实测 0.98–1.35 /s（同一量级）。
   要让跳格归零只能让 **输入** 顶到 `C/k = 30fps`（36 的结论），不是节拍器能修的。
4. **V2 在稳态不改变结果**（S3：band 与 gear 都落 k=4 / T=1/C）。它的价值在边界（无下探/退避抖动），
   本场景没触发 —— 需要换到一个 `in` 会漂的场景才能验出差异。
5. **V3 的收益在本轮不显著**（S4 1.10/s vs S1 1.07/s）：4K/29fps 下 capture 不是瓶颈。
   但它是**必须能跑**的回退路径 —— 见下面第 7 条的修复。

### 本轮真机抓出来的 4 个真 bug（都已修 + 重新构建验证）

| # | 现象 | 根因 | 修法 |
|---|---|---|---|
| 1 | 拆分后编译失败：`decode_codec_slot`/`tag_res` 找不到 | 多行签名的定义 → 头文件自动生成的声明漏了它们 | 手工补两条声明 |
| 2 | 编译错 `ct_mode` 未声明 | 第①轮改名时 overlay 段的 printf 实参漏改 | `s.ct_mode` |
| 3 | S1b `rpp=1.51~1.64` | pacer 在"已错过 ≥1 格"时仍等一整格（批周期 > 网格周期） | `wait_ns >= period` 时**不等**，立刻提交 |
| 4 | S4 `frames=0`：`colour sink missing -> abort` | MV 先到、颜色还没出第一帧 ⇒ 槽里 sink 为空（瞬态）被当致命错误 | 改成丢批重试（300 批才 abort） |

另：`97_v4_consumer.bat` 必须设 `MGPU_HOST_FG_K=4`（不是 v4 开关，是链路必需——不加会走 auto 分支，实测 rpp 1.3~1.6）。

---

## 8. 回压链路的定位（2026-12-10 第二轮：credit 实验）

### 8.1 credit 就是双卡的回压腿，而且它工作

`MGPU_CREDIT=1`（`include/mgpu/runtime/credit_gate.h`，26 §26.5）的语义是
**「生产者领先量 < in_flight_max，否则在发布前等 `kDfAckEvent`」**——即单卡 `BufferCount`
背压的跨进程等价物。它**不依赖会话相位**（只看 `MGPU_CREDIT` + `df_credit_flags` +
200ms ack 新鲜度），所以不会像 pace 限帧器那样被 `ConnectedRun→Standalone` 的 flap 关掉。

实测（`03b_run_game_credit.bat` + `ab_s6.bat`，60s）：

| 侧 | 指标 | credit=0（S1） | **credit=1（S6）** |
|---|---|---|---|
| producer | `frames/s` | 38~42（自由跑） | **29（被压住）** |
| producer | `credit:` | `live=0`（未 armed） | **`live=1 lead=2 inflight=2`** |
| consumer | `in` | 29.0 | 29.0 |
| consumer | `v4late` | 1.07 /s | 1.46 /s |

**结论**：你记的机制是对的，`MGPU_CREDIT=1` 把面板侧棘轮传导到了游戏进程
（`head` 与 `consumed` 只差 2）。它是 v4 应当使用的回压腿，不是 DfSync 限帧器。

### 8.2 但限帧器此时也 engage，3.3% 余量成了新的钳制点

credit 一开，会话不再 flap，**pace 限帧器也进入 engage**（`engage=1 limcalls=29`），
于是 tick 由它决定：

```
fgt  = 4e6 / (120 × (1 − 120/3600)) = 34483us   ← 余量还在
capt = 4e6 / 120                    = 33333us   ← 正确目标
tick = max(fgt, capt)               = 34483us ⇒ in = 29.0
```

29.0 × 4 = **116 < 120** ⇒ 面板每秒仍有 4 个 vblank 必须重复一帧 ⇒ 每秒一次顿挫
（v4late 1.46/s，与 `(1−116/120)×29 ≈ 0.97` 同量级，多出来的部分是 credit 的 50ms 超时
造成的偶发大跳：`stall=3 wait_last=50545us`，`rpp` max 1.17）。

### 8.3 收尾动作

`03f_run_game_v4.bat` = **credit=1 + `MGPU_PACE_HEADROOM=0`**（去掉 3.3% 余量）：

```
tick = 4e6/120 = 33333us ⇒ in = 30.000
out  = 4 × 30 = 120 = C ⇒ 网格与批速率完全重合
期望：v4late 增量 = 0，rpp = 1.00，flip p50 = 120.0（p5 ≥ 119.8）
```

附带发现（待处理）：`kCreditWaitTimeoutUs = 50ms` 的超时会造成整批被推过格边界
（`rpp max 1.17`）。若 03f 之后仍有偶发顿挫，把它降到 10~12ms（`credit_gate.h`），
让"等不到就当场放行"，而不是等满 50ms。

---

## 9. 收敛结果（2026-12-10 第三轮）：纯回压形态 = 绝对网格

### 9.1 六轮对照（同一场景，各 60s）

| 轮 | 配置 | `in` | flip p50 / **min** | present p50 / p95 | rpp p50 / p95 | k |
|---|---|---|---|---|---|---|
| S0 | 96e 基线 | 29.0 | 120.0 / 119.3 | 32.7 / 33.9 | 1.03 / 1.07 | 4 |
| S1 | v4 全量（credit=0） | 29.0 | 120.0 / 119.6 | 9.8 / 24.9 | 1.03 / 1.09 | 4 |
| S6 | +credit=1 | 29.0 | 120.0 / 119.2 | 15.5 / 24.7 | 1.03 / 1.16 | 4 |
| S7 | +headroom=0（**双 pacer**） | 30.0 | 120.0 / 119.5 | 22.2 / 32.1 | 1.03 / 1.25 | 3,4 |
| S8 | 关批内 meter（只剩 V1 网格） | 30.0 | 120.0 / 118.0 | 14.3 / 32.3 | 1.02 / 1.14 | 3,4 |
| **S9** | **关 V1 网格 + 关批内 meter** | **30.0** | **120.0 / 119.5** | **33.10 / 33.47** | **1.01 / 1.10** | **4（稳定）** |

### 9.2 结论

1. **`Present(sync=1)` 自己就是绝对网格**。当供给被 credit 钉在 `C/k`（30.000）时，
   后缓冲按 vblank 排空 ⇒ Present 每 33.3ms 返回一次，实测 `present p50=33.10 / p95=33.47ms`
   （±0.5%），`flip min=119.5`。**V1 的批级网格在这之后是冗余的**（S8 vs S9：
   present p95 32.3→33.47 更紧、rpp p95 1.14→1.10），而且它和 Present 的阻塞是两套相位源。
2. **回压腿（credit）+ 去掉 3.3% 余量（headroom=0）是达成 30.000 的两个必要条件**，缺一不可：
   credit 把"跑太快"压住（38~42 → 30），headroom=0 把"目标"从 29 改成 30。
3. 剩下的 `rpp` 高位（p95 1.10、`out_decl` min 109）来自 **输入侧偶发掉速**
   （`in` min 27.3），不是呈现侧：present 分布始终 33.1±0.4ms。要彻底消除得查游戏那一秒的 hitch。
4. `k` 环必须容忍"ratio 恰好 1.000"：有回压时**超供会自纠**（链满 → Present 阻塞 → in 自己降），
   所以降档死区放到 **5%**（`k_band_vsync.h::down_margin`），否则 k 会在 4↔3 抖动
   （实测 `out_decl` 掉到 93.9、rpp p95 1.25）。已加单测 `test_down_deadband_at_target`。

### 9.3 最优配方（本轮实测）

```bat
:: 游戏侧（必须重启游戏）
03f_run_game_v4.bat      -> MGPU_CREDIT=1  MGPU_PACE_HEADROOM=0
:: 消费侧
ab_s8.bat / 96g         -> MGPU_PACER=0  MGPU_FRAME_METER=0  MGPU_SW_CPU_PACE=0
                            （其余同 96f：sync=1 / H=C / k_band / PF thread / buffers 12）
```

> V1 的 pacer 不再是 v4 的默认节拍源，而是**无回压时的回退**（消费者不在/1X/截图）。

---

## 10. 收口：第三套 pacer = flip queue（2026-12-10 第四轮）

### 10.1 症状与根因

同样的 `96g` 配置，两次运行 present 差 5~24ms（33.10 → 38.40 / p95 57.22）。根因是
**flip queue 的 GPU 闸门**：它在 present thunk 里按自己的时钟放帧，而那个时钟的相位源
`pacing_set_flip_anchor` 被 V0 关掉了 ⇒ 它按**自由时钟**卡帧，等待直接计入 Present。

### 10.2 两个真 bug（已修）

| bug | 现象 | 修法 |
|---|---|---|
| `sink == nullptr` 的 Skip 发生在 `alloc->Reset()` **之后** | list 被打开却没 Close/提交 ⇒ 下一帧 `Reset` 返回 `E_FAIL(0x80004005)` ⇒ `frames=0` 整段终止（`ab_s9` 首帧就死） | 判定**前移**到 Reset 之前 |
| `Reset` 失败即终止 segment | GPU 尚未跑完属瞬态 | 等一次 fence（200ms）后重试一次，仍失败才 Quit |

### 10.3 结果（`ab_s9` = 96g + `MGPU_FLIP_QUEUE=0`，70s：同一场景、机器干净）

| 指标 | flip queue ON | **flip queue OFF** |
|---|---|---|
| `present` p50 / p95 | 38.40 / 57.22 ms | **33.08 / 33.23 ms** |
| `present` max | 57+ ms | 35.0 ms |
| `rpp` p50 / p95 | 1.17 / — | **1.01 / 1.04** |
| `flip` p50 / min | — | 120.0 / **119.3** |
| `in` p50 | — | 30.0 |
| `k` | — | 4（稳定） |

`present p50/p95 = 33.08/33.23ms` = 4 vblank 的 **±0.7%**，即"每批严格 4 个 vblank"。

### 10.4 由此确定的 v4 最终形态

```
供给   credit 回压（MGPU_CREDIT=1）+ 目标就是 C/k（MGPU_PACE_HEADROOM=0）
网格   Present(sync=1) 自己  ← 不再需要任何软件 pacer
链     12 buffers，无 GPU 闸门（MGPU_FLIP_QUEUE=0）、无批内 meter
k      vsync 带环（T 恒 1/C，降档死区 5%）
线程   capture+prepare 在 worker，present 在主线程
```

`MGPU_PACER` / `MGPU_FRAME_METER` / `MGPU_FLIP_QUEUE` 三个开关全部为 0 —— v4 只有**一条**时钟：面板。

### 10.5 剩余（输入侧，非呈现侧）

`flipD − pDx` 在 70 秒里仍有 38 秒 > 0（+1…+25），对应 `in` 掉到 28.4、`out_meas` min 27.6。
呈现侧此时仍稳在 33.08±0.2ms ⇒ **掉帧全部来自供给那几秒的 hitch**。下一步：
`credit_gate.h::kCreditWaitTimeoutUs` 50ms → 10~12ms（等不到就当场放行，别让整批被推过格）。

---

## 11. 生产端性能干扰审计（无消费者基线）

### 11.1 触发的问题

单开游戏（不启动消费者）时**渲染卡占用上不到稳定 99%**，而产出帧率也不稳。
矛盾点：有消费者时 `work_p50=14.0ms`（+19.3ms 等待=33.3ms），无消费者自由跑时
`work_p50=29.9ms`（≈33fps）—— 同一份工作不可能既是 14ms 又是 30ms，说明**无消费者时另有东西在压帧**。

### 11.2 代码级清单（都在游戏进程里，无消费者时照样执行）

| # | 项 | 位置 | 每帧代价 | 无消费者时 |
|---|---|---|---|---|
| 1 | `MGPU_RECORD_COPY=2`：在**游戏自己的 command list** 上记录 MV/depth/colour 拷贝 | `xm_producer_win.cpp:1073/1334` | 每帧若干全分辨率拷贝（4K≈33MB/张） | ❌ 纯浪费 |
| 2 | `MGPU_UI_PATCH=1`：HUDless 重建 pass | producer | 每帧一个 CS pass | ❌ 纯浪费 |
| 3 | `MGPU_OWN_CHAIN=1`：XeFG 接管游戏交换链 + 自身 pacing | 库内部 | 每帧 present + 可能等待 | ⚠️ FG 必需，但自己会压帧 |
| 4 | `MGPU_ADVERTISE_FG=1`：游戏真的开 DLSS-G | 库内部 | 整条 FG 链 | ✅ 目标 |
| 5 | tag lane：`slSetTag/slSetConstants` 每帧编组 | `sl_proxy_win.cpp` | CPU，小 | ⚠️ 小 |
| 6 | `MGPU_PACE=1`：每帧写共享内存 pace | producer | 小 | ⚠️ 小 |
| 7 | 遥测：`fwrite+fflush` 每秒一次；`dbg` 仅事件/每秒 | `:1614 / :258` | 每秒 | ✅ 可接受 |
| 8 | `WriteOutputInterp` keep-alive `CopyResource` | `dlssg_provider_win.cpp:125` | 全分辨率拷贝 | ✅ 默认 0，不生效 |

### 11.3 隔离阶梯（都不启动消费者，用 RTSS 记 fps / GPU util / frame time）

| 步 | 脚本 | 配置 | 隔离出 |
|---|---|---|---|
| A | **手动改名** `dxgi.dll`/`nvngx_dlssg.dll`/`fakerFG.dll` | 纯游戏 | 真实基线 |
| B | `03g_run_game_min.bat` | `FG=0 COPY=0 UI=0 PACE=0` | 注入/hook 本身 |
| C | `03h_run_game_rec.bat` | B + `COPY=2` | 记录拷贝 |
| D | `03i_run_game_ui.bat` | C + `UI=1` | UI patch |
| E | `03f_run_game_v4.bat` | D + `ADVERTISE_FG=1` | 整条 FG 链 |

> ⚠️ **不要用 `06_restore.bat` 做 A**：它的 `backup/game/dxgi.dll` 是 359424 字节（= 我们自己的旧
> fakerFG），不是游戏原生文件。A 步必须手动把三个 DLL 改名。

> `03_run_game.bat` 已把 `MGPU_PACE` / `MGPU_UI_PATCH` / `MGPU_ADVERTISE_FG` 改成
> `if not defined`（默认值不变），否则探针脚本的 env 会被它覆盖。

### 11.4 实测（RTSS，无消费者，同一场景 60s）

| 步 | fps | GPU util | 帧时间 ms | 相对 A |
|---|---|---|---|---|
| A 纯游戏 | 39 | 99% | 27.3 | — |
| B 注入但不干活 | 38 | 99% | 27.3 | **0.0 ms** |
| C +记录拷贝 | 37 | 98% | 28.0 | +0.7 ms |
| D +UI patch | 37 | 98% | 28.0 | +0.7 ms |
| E 全链（03f） | 37 | 98% | 28.0 | +0.7 ms |

**结论**

1. **注入本身零成本**（B 与 A 的帧时间完全相同 27.3ms）；整条管线合计 **+0.7ms（2.5%）**。
   ⇒ 生产端**没有性能干扰项**，之前"占用上不去 99%"的观察不是它们造成的。
2. 游戏自身在这个设置下就是 **GPU 99% / 39fps / 27.3ms** —— 它自己就在极限上。
3. ⚠️ **C/D/E 的拷贝实际上没有执行**：`g_copy_mode == 2 && g_psess_engage`（`xm_producer_win.cpp:1073`）
   要求会话已连接；Standalone 下拷贝被跳过。所以那 0.7ms **不是拷贝成本**，要量拷贝必须**连着消费者**，
   用 producer 日志的 `work_p50/p95`（而不是 RTSS）。

### 11.5 "14ms vs 27.3ms" 的谜团解开

| 状态 | 帧时间 | 解释 |
|---|---|---|
| 无消费者（自由跑 39fps） | 27.3 ms | **GPU 满载**，帧被排满 |
| 有消费者 + credit 限到 30fps | work 14.0ms + wait 19.3ms | GPU 有 33ms 预算 ⇒ 每帧只需 14ms，**余量 19ms** |

⇒ 游戏**能轻松跑 30fps**（只需 14ms）。所以限帧稳态下 `in` 仍偶发掉到 28.4，**不是 GPU 负载**，
而是 credit 的 50ms 等待/线程调度造成的供给中断（见 §10.5）。

---

## 12. 理论收敛：每侧只保留一个 pacing（2026-12-10 结论）

### 12.1 唯一权威原则

一个批的"时刻"只能有**一个**权威；"速率"也只能有**一个**权威。两个机制作用在同一个执行器上时，
它们只能**串行**，各自的延迟相加 —— 在 33ms 的批预算 + 33ms 的 ack 时延下，任何多余的 ms 都会变成漏格。

### 12.2 所有权矩阵（v4 目标形态）

| 侧 | 机制 | 结论 | 理由 |
|---|---|---|---|
| 生产者 | **CreditGate**（领先量 ≤2） | ✅ **保留（唯一速率权威）** | 跨进程、ack 来自真实 present、与面板同源 |
| 生产者 | `ProducerLimiter`（DfSync pace → sleep） | ❌ **删除/降级为 watchdog** | 与 credit 是同一执行器的两种实现；双开会双压 |
| 生产者 | `MGPU_PACE_HEADROOM`（3.3%） | ❌ 删除 | 纯 VRR 残留；目标是 C/k 不是 C−3.3% |
| 生产者 | XeFG 库自身 pacing | ⚠️ 保留但**必须同源** | 03 写死 `MGPU_K=2`，实际 k=4 → 现在**不同源** |
| 消费者 | **`Present(sync=1)` 链排空** | ✅ **保留（唯一时刻权威）** | 排空速率 = 面板 vblank |
| 消费者 | V1 pacer（`MGPU_PACER`） | ❌ 默认关，代码留作无回压回退 | 已有实测：供给钉住后它冗余且有害 |
| 消费者 | **sw flip meter（`MGPU_FLIP_METER=sw`）** | ❌ **删除** | 装 8ms 线程 + 每帧 SetEvent + 门控 = 第三套相位 |
| 消费者 | flip_queue legacy lane | ❌ 删除 | 第四套；关掉后 present p50 38.4→33.08ms |
| 消费者 | frame meter / SW_CPU_PACE | ❌ 删除 | 只服务 sw lane |
| 消费者 | `xefg_pacing` sched/timestamp 接管 | ❌ 关闭（`sched=0` 已是） | 只保留 observe/stats |
| 消费者 | 每秒遥测 | ⚠️ 保留但**搬出 presenter 线程** | 见 12.4 |

### 12.3 预算账（为什么 ms 级操作致命、但不是本次掉帧的主因）

```
一批 = 33.33ms（4 vblank）
  游戏渲染工作（限帧后实测）      14.0ms
  我们的拷贝 + UI patch          ≤0.7ms
  ────────────────────────────────────
  剩余 = 等 vblank 的余量         ≈18ms
```

**但实测的掉帧不是"几 ms"级**：`in` 掉到 28.4 意味着某一批的间隔到了 **60~66ms**（两倍）。
这指向**一次 50ms 级别的停顿**，而不是每秒 I/O 的几 ms。最匹配的是：

> `credit_gate.h::kCreditWaitTimeoutUs = 50000` —— 等不到 ack 就死等 50ms 才放行。
> 50ms ≈ 1.5 批 ⇒ 那一秒少供 1~2 批 ⇒ 4~8 个 vblank 重复。

所以优先级：**P0 = credit 超时 50→12ms**（消除 50ms 级停顿）；P1 = 去掉 ms 级 I/O（保住 18ms 余量）。

### 12.4 热路径上的 ms 级操作清单（必须移出/异步）

| 侧 | 操作 | 位置 | 建议 |
|---|---|---|---|
| 消费者 | `DwmGetCompositionTimingInfo`（同步查 DWM） | `host_window_win.cpp`（每秒） | 每 5s 或移到别的线程 |
| 消费者 | `fprintf(jf)` + **`fflush(jf)`（落盘）** | `:167 / :192` | 后台线程 + 批量 flush |
| 消费者 | 长 `printf`（stdout 未缓冲） | `:139` | 合并/降频 |
| 消费者 | p29 csv `fprintf`+`fflush` | `:491+` | 同上 |
| 消费者 | OSD `SetWindowText` | window | 默认关 |
| 生产者 | `CreditGate` 等待 | `xm_producer_win.cpp:378` | **12ms 上限**（P0） |
| 生产者 | `ProducerLimiter` 精确等待 + 末段忙等 | `:166` | 删/降级（与 credit 重复） |
| 生产者 | `MGPU_RECORD_COPY=2` 在**游戏 command list** 上记录拷贝 | `:1073/1334` | ConnectedRun 也走 `g_copy_mode==1`（独立 copy 队列） |
| 生产者 | `MGPU_UI_PATCH=1` 每帧 CS pass | producer | 只在消费者连着时开 |
| 生产者 | `dbg()` 写文件 | `:258` | 确认非每帧；必要时异步 |

---

## 13. 结构性结论：消费者棘轮只限制"采纳"，回压应开环（2026-12-10）

### 13.1 机制澄清（代码 + 实测）

| 环节 | 行为 |
|---|---|
| 颜色 WGC | `drain_game()` 每轮最多取 4 帧、**只留最新**，其余丢弃 |
| MV/Depth xm 环 | `acquire_next()` 取**最新槽**，旧槽直接跳过 |
| 呈现 | 每迭代 present 一次，时刻由 `Present(sync=1)` 决定 |

实测（credit=0）：producer `frames=38~42/s`，消费者 `acq/out_meas=29~30/s` ——
**多出的 10 帧/秒是被消费者丢弃的，生产者完全没有被拖慢**。

⇒ 消费者棘轮限制的是**它采纳多少输入帧**，不是生产者的产出。输出节拍 100% 来自面板（`Present(sync=1)`）。

### 13.2 因此 credit 是"把开环变闭环"

它把生产者拽到消费者的采纳率，而窗口 `limit()` 又由**实测 link 推导**（自激）：
- `inflight=auto` → `wait_avg=23ms/帧`、`stall=3`；
- `inflight=6` → `wait_avg=0.4ms`（修好等待）但**延迟 200ms**。

### 13.3 v4 的目标形态（一侧一个权威，生产者开环）

```
生产端：limiter(tick = k*1e6/C = 33333us，**相位保持、整格跳过**)  ← 唯一速率权威
消费端：Present(sync=1)                                          ← 唯一时刻权威（面板）
k     ：vsync 带环（读 in；开环后 in ≡ C/k，自洽、无反馈环）
credit：降级为遥测（或作为安全阀，稳态永不触发）
```

两次「时钟频差」的残余效应：生产者与面板是两个独立 30.000Hz，会缓慢错相 ⇒
消费者偶尔多取/少取**一个输入帧**（内容层面的一次重复/丢弃），**面板节拍不受影响**。

### 13.4 必须先修的一处（已修）

`rate_limiter.h::commit()` 迟到时原为 `next = now + tick`（**丢相位**），
改成"前进到第一个晚于 now 的网格槽"（`next += (behind/tick + 1)*tick`），
相位 (mod tick) 保持。单测 `test_anti_burst` 已更新并新增相位保持断言（44 项通过）。

### 13.5 验证脚本

| 侧 | 脚本 | 配置 |
|---|---|---|
| 游戏 | `03n_run_game_nocredit.bat` | `CREDIT=0` + `HEADROOM=0` |
| 消费 | `ab_nc8.bat` / `ab_nc6.bat` | 96g 形态 + `buffers=8` / `6` |

判据：`in min ≥ 29.8`、`flip min ≥ 119.5`、`flipD−pDx ≈ 0`、`present p50≈33.3`、延迟 ≈1 批。

---

## 14. 关键路径定案：presenter 的活只有 0.13~1.4ms，抖动在库的 Present 里

### 14.1 loop 分解（真机，`[host] loop:` 行）

| 秒 | period | prep(worker) | present | 输出 |
|---|---|---|---|---|
| 好的秒 | 33.29 ms | **0.13 ms** | 16.5 ms | 30.0/s ✓ |
| 坏的秒 | 39.05 ms | 0.46 ms | **37.23 ms** | 25.6/s ✗ |

⇒ **presenter 上剩下的工作（tag/copy/submit）只有 0.1~1.4ms，而 `present` 自己会在 33~38.5ms 之间抖 5ms。**

**因此"把 tag/copy/submit 搬到 worker"这个重构不做** —— 它最多省 0.1~1.4ms，救不了 5ms 的抖动。
（原计划见 §12/§13 的讨论，已按此数据否决。）

### 14.2 已排除的 present 解释

| 假设 | 实验 | 结果 |
|---|---|---|
| 我们给了固定 T（1/C）让库睡满整批 | `MGPU_PACER=0` 时不再调 `pacing_set_fixed_interval_ns` | present 仍 33.09ms ✗ |
| 是我们的 thunk 在等 | `MGPU_XEFG_PACING=0`（完全不装） | present **43.12ms**（更糟）✗ |
| 是 vsync 阻塞 | `PRESENT=2` + `ALLOW_TEARING` | present 仍 33.12ms ✗ |

⇒ 阻塞与抖动都在 **libxess_fg 的 proxy present 内部**（它在等"这一批被消费"，且等待时长有 ±5ms 方差）。

### 14.3 待试（新会话按顺序）

1. `MGPU_XEFG_PACING_SCHED=0`（脚本 `ab_s0.bat` 已就绪）—— 不把中间帧交给 provider 自己的调度器，present 方差可能收敛。
2. `MGPU_OWN_CHAIN=0`（游戏侧）—— 换一种链归属。
3. 若都无效：结论 = 库的 present 是黑盒，要么**绕过库的 present**（自己 Present 代理链），要么接受"每秒 1~2 次重复帧"（`rpp p50=1.02~1.03`、`flip 119.3~120.7`）。

### 14.4 本轮已确认落地的东西（与 present 无关，全部有效）

| 项 | 数据 |
|---|---|
| 供给侧开环（credit off + 相位保持 limiter） | `acc_p90=33346µs`、`dmax=33374µs`、`tick=33333` |
| credit 退成遥测 | `live=0`，`wait_avg` 23ms → **0** |
| k 下探默认禁止 | `allow_down=false`（`MGPU_K_BAND_ALLOW_DOWN=1` 才开） |
| 1X→FG 边沿重置棘轮 | 日志 `band: 1X->FG edge -> reanchor (k=4)` |
| 遥测离开关键路径 | DWM 5s、jsonl/p29 不每窗 flush |
| 修复的 bug | band 与实际 k 不同步（曾 k=3/out=90）、sink-null Skip 在 Reset 之后（E_FAIL）、`commit()` 丢相位 |

---

## 15. 突破：把"记录+提交"搬到 worker（2026-12-10）

### 15.1 为什么之前怎么调都不行

`[host] loop:` 分解显示：presenter 上的记录/提交只占 **~1ms**，但这条链是
**按 vblank 量化**的 —— Present 的返回时刻要么 4 格(33.33ms)、要么 5 格(41.67ms)。
所以那 1ms 不是「1ms」，而是**「跨不跨边界」**：跨了就整整多等一个 vblank。
⇒ 任何留在 presenter 循环里的工作都会以 8.33ms 为单位付代价。

### 15.2 改动

| 项 | 内容 |
|---|---|
| `stage_record_submit()` | 新增：alloc/list 交换+等待、sink 拷贝、tag（backbuffer/MV/Depth/HUDless）、`tag_constants`、`Close`、`ExecuteCommandLists`、`Signal`、设备移除检查 |
| 执行位置 | **worker**（`stage_prepare` 填槽前调用）。它跑在上一批 Present 阻塞的那 33ms 里 |
| presenter | 只剩 `fg.set_present_id` + `fg.present` + `ack/credit` + `bb_last` 发布 |
| 后缓冲索引 | worker 不能用 `GetCurrentBackBufferIndex()`（上一批还没 present）⇒ 用 `(上一批已呈现索引 + 1) % bufs`（深度 1 交接保证确定）；`HostCtx::bb_last/bb_have` 原子发布 |
| 单线程回退 | `MGPU_PF_THREAD=0` 时 `sl.submitted=false` ⇒ `stage_present` 现场调用同一个函数，行为不变 |

### 15.3 结果（63 秒，同一场景）

| 指标 | 重构前（96g） | **重构后** |
|---|---|---|
| `period` | 33.3 / **39.1**（坏秒） | **33.33 恒定** |
| `present` p50 / p95 | 33.15 / **35.7** | **33.14 / 33.32** |
| `out_meas` p50 / min | 29.9 / **24.7** | **30.0 / 29.0** |
| `flip` p50 / min | 120.0 / **109.2** | 120.0 / **119.4** |
| `rpp` p50 / p95 | 1.03 / **1.16** | **1.00 / 1.06** |
| `flipD−pDx=0` 的秒 | 15/80（19%） | **45/63（71%）** |
| `prep`（presenter 侧） | 0.13 ms | **0.06 ms** |

`in 30.0 / out 120.0 / flip 120.0 / rpp 1.00 / present 33.14±0.1` —— 即**每批严格 4 个 vblank**。

### 15.4 结论

**关键路径上不能再有任何"每批都做"的工作** —— 不是因为它慢，而是因为这条链把时间量化成 vblank。
把记录/提交下沉到 worker 是唯一能同时拿到「低延迟 + 绝对网格」的做法（也解释了 V1 软件网格
为什么感觉延迟大：它是**故意等待**，而这里是从**结构上提前**把活干完）。

---

## 16. 「记录+提交搬到 worker」：时序成功、内容失败（已回滚）

### 16.1 做了什么

把 `alloc/list` 交换+等待、sink 拷贝、tag、`tag_constants`、`Close`、`ExecuteCommandLists`
全部下沉到 `stage_record_submit()`，由 **worker** 在填槽前调用；presenter 只剩
`set_present_id` + `present` + `ack`。

### 16.2 时序：完美

| 指标 | 重构前 | 重构后 |
|---|---|---|
| `loop period` | 33.3 / 39.1（坏秒） | **33.33 恒定** |
| presenter `prep` | 0.13 ms | **0.06 ms** |
| `present` p50 / p95 | 33.15 / 35.7 | **33.14 / 33.32** |
| `out_meas` min | 24.7 | **29.0** |
| `rpp` p50 / p95 | 1.03 / 1.16 | **1.00 / 1.06** |
| `flip` min | 109.2 | **119.4** |

### 16.3 内容：坏了（真机复现两次）

| 索引策略 | 画面 |
|---|---|
| `(上一批 + 1) % bufs` | "连续递进里夹着回放旧段" |
| `(上一批 + k) % bufs`（事前预测 + 事后校正） | **更糟：错乱 + 疯狂闪烁** |

**根因**：库在自己的 `Present` 内部会**轮转 k 个后缓冲**（k=4）。worker 在这段
Present 阻塞期间往"它以为的下一批"缓冲里写，就会**撞上库正在显示/正在轮转的缓冲**。
预测 `+1`/`+k` 都不安全 —— 只要写缓冲的动作与库的 Present 并发，就必然会有窗口冲突。

⇒ 结论：**后缓冲的写入必须与库的 Present 严格串行**（同一线程、Present 之前），
这条不因"省 1ms"而改变。已回滚到 §15 之前的行为（记录在 presenter），画面恢复。

### 16.4 因此 v4 的最终取舍

| 目标 | 结果 |
|---|---|
| 内容正确（无错帧） | ✅ 记录在 presenter（与库串行） |
| 绝对网格 | 受限于"presenter 每批多 1ms" ⇒ `rpp 1.02~1.03`、`present p95 35~37` |
| 两者都要 | **需要自己拥有呈现** —— 但 libxess_fg 的 API 没有"只插帧不呈现"（§14.1），做不到 |

所以 v4 定格在：**供给精确（`acc_p90=33346µs`）+ 无 credit + k 固定 + 记录在 presenter**，
`out 29.9 / flip 120.0（min 119.3）/ rpp p50 1.03`。
要再往前，只能换 FG 后端（自己实现插值）或等库开放输出纹理。

---

## 17. v4 定版（2026-12-10 收口）

### 17.1 最终形态（一句话）

```
速率权威 = 生产端 limiter，tick = k*1e6/C（相位保持、整格跳过）—— 开环，无 credit
时刻权威 = 消费者 Present(sync=1)（面板 vblank）
k       = vsync 带环，**只上探不下探**，T=1/C
记录/提交 = presenter 内（与库的 Present 严格串行）
批内铺帧 = sw flip meter（GPU-gate 模式，无额外时钟）
```

### 17.2 默认值（不设任何 env 时就是这个）

| env | 默认 | 说明 |
|---|---|---|
| `MGPU_V4_H_EQ_C` | 1 | H = C（不留 3.3% 余量） |
| `MGPU_VRR_PRESENT` | 1 | sync=1（FLIP_DISCARD） |
| `MGPU_FLIP_ANCHOR` | 0 | 不逐批锚到面板翻转 |
| `MGPU_VRR_POLICY_DRIVE` | 0 | VrrPolicy 只做遥测 |
| **`MGPU_PACER`** | **0** | V1 软件网格退成 opt-in（它只增延迟） |
| `MGPU_FRAME_METER` / `MGPU_SW_CPU_PACE` | 0 | 不用逐帧时钟 |
| `MGPU_FLIP_QUEUE` | 0 | 无 GPU 侧闸门 |
| `MGPU_K_BAND_VSYNC` | 1 | k 环（带宽 [0.92C, C]，降档死区 5%） |
| `MGPU_K_BAND_ALLOW_DOWN` | **0** | **禁止下探**（下探=主动松棘轮=引入抖动） |
| `MGPU_PF_THREAD` | 1 | capture+prepare 在 worker |
| `MGPU_CREDIT` | 0 | credit 退成遥测（Game 侧由 03n 设 0） |
| `MGPU_PACE_HEADROOM` | 0（游戏侧 03n 设） | 不做 3.3% 余量 |

**游戏侧**：`03n_run_game_nocredit.bat`　**消费侧**：`96g_v4_final.bat`（= 上表默认值 + `FLIP_METER=sw`）

### 17.3 实测指标（同场景 60s）

| 指标 | 值 |
|---|---|
| 生产端发布间隔 | `acc_p50=33333µs / p90=33346µs / max=33374µs` |
| `in` | 30.0（min 29.1） |
| `out_decl` / `out_meas` | 120.0 / 30.0（min 29.0） |
| `flip` | 120.0（min 119.3~119.4） |
| `rpp` | p50 **1.02~1.03**、p95 1.12~1.16 |
| `present` | p50 33.1ms、p95 35~37ms |
| 每秒重复 vblank | `flipD−pDx=0` 的秒约 20~70%（随秒波动） |

### 17.4 已知天花板（不是调参能解决的）

1. **`rpp` 无法到 1.00**：库的 proxy Present 恒阻塞 ≈1 批且约 10% 的秒多等 1 个 vblank；
   而记录/提交必须与它串行（§16）。⇒ 每秒必然有 1~4 个重复帧。
2. **要突破只有两条路**：换 FG 后端（自己插值+拥有链与呈现），或等库开放"输出纹理"接口
   （当前 `xefg_swapchain_resource_type_t` 没有，§14.1）。
3. `V1` 软件网格、`credit`、`flip queue`、`frame meter` 都已被证明是**负收益或冗余**，
   代码保留为 opt-in / 遥测，默认全关。

### 17.5 这一轮修掉的 5 个真 bug（都已进主路径）

| # | bug | 后果 |
|---|---|---|
| 1 | band 内部 k 与实际下发不同步 | 静默卡在 k=3（out=90、rpp 1.33、每秒重复 30 帧） |
| 2 | `sink==nullptr` 的 Skip 在 `alloc->Reset()` 之后 | list 未关闭 ⇒ 下帧 Reset E_FAIL ⇒ `frames=0` |
| 3 | `RateLimiter::commit()` 迟到丢相位 | 网格相位漂移（生产者/面板缓慢错开） |
| 4 | credit 窗口由实测 link 推导 | 自激：`wait_avg=23ms`、`inflight=6` 时延迟 200ms |
| 5 | `presenter` 上残留 1ms 记录工作 | vblank 量化下 = 每 ~1s 丢一批（已确认不可搬走，见 §16） |
