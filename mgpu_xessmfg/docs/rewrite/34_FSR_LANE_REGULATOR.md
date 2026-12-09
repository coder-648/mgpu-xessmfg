# 34 · FSR-lane 独立调节路径（固定 H + 派生 cap + 窗口级 k）

> 2026-12-09。基线：工作区（`flip_meter_sw_win.cpp` / `k_gear_sw.h` / `vrr_host_win.cpp`）。
> 定位：**只给 `flip_meter_lane()==1`（software = AMD FSR3 cadence）划一条专线**；
> 其它 lane（os / legacy / driver / upstream sdk_pacing）行为不变。
> 相关：`ROUTE_A_FLIPMETER_ALGO.md` §12（绝对 T）§15（动态 k）§16（cap AIMD）。

---

## 1. 三条不变量（全部设计从它们推出来）

| # | 不变量 | 违反后的现象（实测） |
|---|---|---|
| **I1** | `H` 是**独立常数**（`sess_cap_hz` → `DfSync.cap_max_hz`，默认 116），不从输入/输出反推 | 输出速率决定设定点 ⇒ 双稳态 |
| **I2** | `cap = H/k` 是唯一限帧器；`T = 1e9/H` **固定**，不经 `mean/k` 反馈 | credit 环把系统锁进慢态（30×3） |
| **I3** | `k` 是唯一移动量，只在窗口级变；换档 = 呈现侧 `reanchor` | 逐对帧换 k 在飞 12–22 ms |

## 2. 为什么 T 必须固定（"30×3 棘轮"的机理）

`flip_meter_cadence.h` 原来是：

```
T = mean₁₀(到达间隔)/k − 0.1σ − 0.1ms
```

而 `mean` 的输入是 `pacing_set_buffer_batch(tnow)` 里 host **自己的**主循环时刻；
`MGPU_CREDIT` 默认开（`vrr_host_win.cpp:1648`）+ `ack_advance(h, h.mv_seq)` 每输入帧一次
（`:2834`）⇒ 形成一个闭合环：

```
我们的输出速率 → 我们的循环速率 → ack → 游戏输入速率 → mean → T → 我们的输出速率
```

**`T = mean/k` 让 T 在这个环里引用自己**，于是"40×3"和"30×3"都是自洽不动点，
且没有回复力——一次偶发长帧就能把系统推进慢态并锁住（表现为"跑一会儿就 30×3"）。

把 `T` 钉成 `1/H`（`SetFixedInterval`）后：

```
输入被 cap 钉在 H/k  ⇒  mean = k/H  ⇒  T = 1/H  ⇒  out ≡ H
```

`T` 不再是一环 ⇒ 输入偶发下陷只表现为**短暂欠供**（out < H 一拍），不会移动设定点。

## 3. 参数与来源

| 符号 | 定义 | 来源 |
|---|---|---|
| `H` | 输出目标 Hz | `sess_cap_hz`（`vrr_host_win.cpp:1630`，`C·(1−C/3600)` 或 `MGPU_MAX_OUT_HZ`）→ `SessionRegistry` 写 `DfSync.cap_max_hz` |
| `k` | 倍率 2..`k_max` | `FsrGear`（`include/mgpu/runtime/k_gear_sw.h`） |
| `k_max` | 库容量 | `MGPU_FSR_KMAX`，默认 `MGPU_MFG_INTERP+1`（默认 4） |
| `cap` | 输入率上限 = `H/k` | 生产端 `cap_tick = 1e6·lim_k/cap_max_hz`（`producer_limiter.h:76-80`） |
| `T` | 输出节拍 = `1e9/H` ns | `flip_meter_sw::set_fixed_interval_ns()` |
| `in_med` | 输入中位率 | `h.iv_in.median()` |
| `pinned` | `in ≥ cap·0.98`（进入）/ `< cap·0.95`（退出），连续 3 窗 | `FsrGear` |

> ⚠ `rs`（`LimiterConfig::auto_headroom`）默认 1.0，所以 **H 的载体是 `cap_max_hz`**，
> 不是 `fg_tick` 里的 `rs`。

## 4. 三态映射（结构保留，语义替换）

| 态 | 通用含义 | FSR 专线含义 |
|---|---|---|
| OneX | 无 FG / 菜单 / 未连接 | 不变（`set_pace_free()`，FG off） |
| Measure | 采 `work_p50` → `k_decide` | **COMMISSION**：只等 `cadence` 采满 10 个到达样本 → `k0 = ceil(H/in0)`；**不调 `k_decide`** |
| Run | 发布 k + 限帧 | **REGULATE**：`Pinned`（T 固定）/ `Floor`（T 自适应） |

FSM 仍由 `ConsumerControl::tick()` 驱动（保持 `gen/shift_gen` 发布与 1X 行为），
只是 lane 1 上 **`k` 的来源**从 `k_decide` 换成 `FsrGear`，`plan_k_step` 那段不跑。

## 5. 控制律与状态机

> **2026-12-10 目标修正（真机后）**：不再是"钉满 116"，而是
> **收获率下限 `floor_hz = 0.85·面板`（默认 102）+ 优先低 k**。
> `k = ceil(floor_hz / in)` —— 能满足下限的**最小倍率**（原生帧最多、伪影最少、GPU 最省）；
> `cap = hz/k` 只负责防超供，不再要求把面板填满。实测 `k=3, in≈35, out≈107, harv 89%`。

```
COMMISSION  自由输入，采满 10 个到达样本 → k0 = clamp(ceil(floor/in0), 2, k_max)

REGULATE    每窗（100ms）：
    out = k·in ; cap = hz/k（防超供） ; set_fixed(k) ; df_lim_k = k ; publish
    Pinned（默认）: SetFixedInterval(1e9/hz)
    Floor（地板） : SetFixedInterval(0)          ← 回落 cadence 的 mean/k

    达标 ok   : out ≥ floor_hz
    掉出      : out <  floor_hz × 0.98（2% 迟滞；**短暂抖动不算**）

    PINNED  --(ok 稳定 ≥ dwell 5s)-->  PROBE_DOWN (k-1, cap=hz/(k-1))
    PROBE     settle 1.2s（不判）+ 之后 2 窗判决
                 ok 保持            -> ACCEPT（留在 k-1，退避复位）
                 掉出 2 窗 / 超时   -> REVERT（k+1, cap=hz/k）+ COOLDOWN
                 ★ 早退：settle 内连续 4 窗 in 停滞(±2%) 且不达标 ⇒ 立即回滚
    PINNED/COOLDOWN  --(掉出 × 3 窗 && k<k_max)-->  UP_SHIFT (k+1)
                     ★ 欠供回补也算"低档没扛住" ⇒ 同样计入指数退避（否则 3↔4 打摆）
                     ★ 但**退避只限制下探，不限制回补**（否则会停在 76~87%）
    PINNED  --(k==k_max 且掉出 × 3 窗)-->  FLOOR
    FLOOR   --(ok × 3 窗)-->  PINNED
```


**关键点：**

1. **"上探能力" = 下探 `k`**（`k-1` 且 `cap↑`）。`out = k·in` 下抬高 cap 必然超供
   （§16.1 实测 +17~40%、15% 时间劣化）；成对动作保持 `out ≡ H`，成功路径完全不可见，
   失败路径只是 2 窗欠供。
2. **settle 期不判**：下探要求输入从 `H/k` 升到 `H/(k−1)`（+33%），必须等它到位，
   否则会把"还没升上来"误判成"升不上去"（`test_settle_does_not_revert` 专测这条）。
3. **温度门**：`outputs < 300` 或 `cadence 样本 < 10` 时不做任何换档决策。
4. **FLOOR 是地板**：`in < H/k_max` 时固定 T 会让每帧都迟到，此时回落到 `mean/k`
   （`out = k·in`，间距仍均匀，交给 VRR），恢复到 `0.97H` 再回 Pinned。

## 6. 换档协议（同一输入帧边界内，顺序不能反）

```cpp
// 1) 先发"新的输入预算"（否则下探会被误判失败）
h.sync->df_lim_k = k_new;
h.ctl.set_fixed(k_new);      h.ctl.publish(*h.sync);
// 2) 再改生成侧
h.fg.set_interp(k_new - 1);  h.fg.set_enabled(k_new > 1);
// 3) 重置呈现侧
h.fg.pacing_set_fixed_interval_ns(fixed_t ? 1e9/H : 0);
h.fg.pacing_reanchor();      // sw: cadence.Reset + anchor/interval 清零（保留 fallback）
```

`reanchor` 在 sw 线里是**置标志 + meter 线程执行**（`flip_meter_sw_win.cpp`
`reanchorRequested`），避免与 meter 线程并发读写 `cadence`；`Reset()` 保留
`fallbackPeriodNs` 与固定 T，所以重锚期间（~10 批）仍有 pacing。

## 7. 代码落点

| # | 文件 | 内容 |
|---|---|---|
| 1 | `include/mgpu/runtime/k_gear_sw.h` | 🆕 纯核 `FsrGear`：COMMISSION/PINNED/PROBE_DOWN/REVERT/COOLDOWN/FLOOR + 滞回 + 退避 + 温度门 |
| 2 | `tests/test_k_gear_sw.cpp` | 🆕 12 组 / 237 断言（ctest #47） |
| 3 | `src/fg/flip_meter_sw_win.{h,cpp}` | ✏️ `reanchor()`、`set_fixed_interval_ns()`、`reanchorRequested` |
| 4 | `include/mgpu/fg/flip_meter.h` + `src/fg/flip_meter_win.cpp` | ✏️ 转发 `reanchor` 到 sw；新增 `set_fixed_interval_ns` |
| 5 | `include/mgpu/fg/xefg_pacing.h` + `src/fg/xefg_pacing_win.cpp` | ✏️ `flip_meter_set_fixed_interval()` |
| 6 | `include/mgpu/fg/xess_fg_backend.h` + `src/fg/xess_fg_backend_win.cpp` | ✏️ `pacing_meter()` / `pacing_reanchor()` / `pacing_set_fixed_interval_ns()` |
| 7 | `src/runtime/vrr_host_win.cpp` | ✏️ 自动档分支里的 FSR 专线（`h.fsr_path`）：gear 步进 + 成对发布 + 日志；`plan_k_step` 在 lane 1 上不跑；喂样条件从 `buf_clock\|\|flip_queue` 解耦为 `flip_meter_lane()!=0` |
| 8 | `scripts/testharness/templates/96e_vrr_host_fsr.bat.in` | 🆕 一键 A/B 入口 |

## 8. ENV

| ENV | 默认 | 说明 |
|---|---|---|
| `MGPU_FLIP_QUEUE` | — | **必须 1**（进入 Detour 的 gate 分支） |
| `MGPU_XEFG_PACING` | — | **必须 self**（否则上游 `sdk_pacing` 接管） |
| `MGPU_FLIP_METER` | — | `sw`（或 `auto`，AMD 探测不到驱动级时回落 sw） |
| `MGPU_HOST_CHAIN` / `MGPU_HOST_BUFFERS` | desc / 12 | **硬前提**：gate 压 k 帧需要 `≥ 2k+4`（k=4 → 12）。8 也能跑，但 `present` p50 从 10.8 涨到 15.8ms |
| `MGPU_MAX_OUT_HZ` | `C·(1−C/3600)` | `hz`：输出**上限**（防超供），cap = hz/k |
| `MGPU_FSR_FLOOR_PCT` | 85 | ★ 收获率下限（% 面板）：`out = k·in ≥ 面板×它` 即达标；k 取能满足它的**最小值** |
| `MGPU_FSR_REGULATE` | 1 | 专线总开关（0 = 回旧行为） |
| `MGPU_FSR_KMAX` | `MGPU_MFG_INTERP+1` | 库容量上限 |
| `MGPU_FSR_KMIN` | 2 | ★ **锁死档位**（=KMAX 时永不换档/永不下探）。本场景 k=3 卡在 `38.7` 边界，下探后一抖就掉到 86–105Hz → 设 4 |
| `MGPU_FSR_DWELL_MS` | 5000 | 换档最小间隔 |
| `MGPU_FSR_SETTLE_MS` | 1200 | 下探 settle |

> ⚠ 专线只在**自动档**（不设 `MGPU_HOST_FG_K`）下生效——固定档走的是另一条分支。

## 9. 日志与判读

```
[host] fsr lane: H=116 Hz floor=102 (85% panel) k_max=4 dwell=5000ms settle=1200ms
[host] fsr: mode=0 act=0 k=4 cap=29.0 in=33.4 pin=0 out=133 harv=111% T=auto bo=1x (free)
[host] fsr: mode=1 act=1 k=4 cap=29.0 in=29.0 pin=1 out=116 harv=97% T=fixed bo=1x   <- StartRun
[host] fsr: mode=2 act=2 k=3 cap=38.7 in=29.0 pin=1 out=87 harv=72% T=fixed bo=1x    <- 下探（settle 中）
[host] fsr: mode=1 act=0 k=3 cap=38.7 in=38.0 pin=1 out=114 harv=95% T=fixed bo=1x   <- ACCEPT: 低 k 也达标
[host] fsr: mode=1 act=0 k=3 cap=38.7 in=35.2 pin=1 out=106 harv=88% T=fixed bo=1x   <- 抖动不掉档
[host] fsr: mode=1 act=5 k=4 cap=29.0 in=32.1 pin=0 out=96 harv=80% T=fixed bo=2x    <- 掉出 85% → UpShift
[host] fsr: mode=5 act=6 k=4 cap=29.0 in=24.1 pin=0 out=96 harv=80% T=auto bo=1x     <- EnterFloor
```

`harv` = `100·k·in / 面板`（收获率）。判读：稳态应 ≥85%，且 k 尽量小（3 优于 4）。

## 10. 测试与落地顺序

**离线（Linux，已绿）**
```bash
cmake -S . -B build-kgear -DCMAKE_BUILD_TYPE=Release
cmake --build build-kgear --target mgpu_k_gear_sw_tests -j
(cd build-kgear && ctest -R k_gear_sw --output-on-failure)   # 237 checks
```

**真机（按顺序，每步都能回退）**

| 阶段 | 做什么 | 判据 | 回退 |
|---|---|---|---|
| P0 | 96e 起游戏，**只看** `fsr lane:` 首行与 `fsr:` 窗口行 | 30–40 抖动场景 **不出现 30×3**；`pin=1` 占比高 | 关 `MGPU_FSR_REGULATE` |
| P1 | 观察下探：`act=2` → `act=3`（成功）或 `act=4`（失败） | 失败时 `bo` 变 2x/4x，`out` 掉幅 ≤3% 并在 300ms 内恢复 | 同上 |
| P2 | 菜单/加载进出 | `mode` 回 0（Commission），回来重新 `StartRun` | 同上 |
| P3 | 地板（20 fps 场景） | `mode=5` + `T=auto`，间距均匀、无逐帧迟到尖峰 | 同上 |
| P4 | 默认化 | 一周无回归后把 `MGPU_FSR_REGULATE` 从"默认 1 但需显式 lane"改为模板默认 | 保留开关一版 |

## 11. 已知陷阱


## 12. 视觉平滑度（闪烁）——2026-12-10 真机

**症状**：画面有闪烁/顿挫。**根因不是 T 不稳**（T 早已钉死 = 1/hz = 8.621ms），
而是 **"固定 T" 与 "浮动的供给" 不匹配**：

| 供给 vs 网格 | 后果 |
|---|---|
| `k·in < hz`（场景抖低） | 网格快于供给 → 槽位空出来 → 间隔 `8.6 / 17.2ms` 交替 → 顿挫 + VRR 频率跳变 |
| `k·in > hz` | 网格慢于供给 → 迟到累积 → 滑格 |
| `k·in = hz` | 唯一良态：`k·8.621ms` = 批间隔，完全均匀 |

### 12.1 两条修法（已实现的一条）

- **A（已实现）**：`fixed_t` 只在 `out ≥ 0.98·hz` 时成立；一旦掉出就**让 T 跟随供给**
  （`T = mean/k`，配 `MGPU_SW_VARIANCE=0` 防止 σ 项反向超速）。间距在低率下也连续。
- **B（行为层，免代码）**：把下限抬到 100%（`MGPU_FSR_FLOOR_PCT=100`）→ `out ≡ hz`
  → 面板频率恒定 → VRR 闪烁最小；代价是 k 更多切换、插值更多。

> "稳定 T"本身不是目标：**T 与供给一致**才是。要么把供给钉住（cap 永远绑定），
> 要么让 T 跟随供给；两者混用就是闪烁。

### 12.2 `maxlat` 是第二大来源（本次最大收益）

`[mfg] chain budget: buffers=8 … maxlat=7` 而链实际是 12：`2k = 8 > 7`
⇒ 每两批就有一次 **Present 撞满队列**，`present` p99 23.2ms。

sw/os 用的是 fence gate（没有按 buffers 建的数组，那个崩溃只属于 legacy 自研 gate），
所以可以安全用 `proxy_bufs-1`。实测（同场景 40s）：

| 配置 | present p50/p99 | vhist p90/p50（spread） | vhist max | 真 flip |
|---|---|---|---|---|
| maxlat=7（默认） | 3.4 / **23.2ms** | 1.65–1.88 | 15.2–16.8ms | 111 Hz |
| maxlat=11（fence lane） | 3.4 / **9.2ms** | **1.32–1.44** | 11.6–12.8ms | 113 Hz |

代码：`xess_fg_backend_win.cpp` 里按 lane 自适应；也可 `MGPU_FG_MAXLAT=11` 显式钉。

### 12.4 2026-12-10 二轮：T 钉死 + 绝对网格（已落地）

| 改动 | 结果 |
|---|---|
| `fixed_t` 只在 Floor 自适应（Pinned 恒固定） | `interval` **39/39 窗 = 8.621ms**（之前 8.19–10.09 漂） |
| sw lane：`anchor+实际` → **绝对网格 + 相位累加**（落后 >1.5T 只整条前移、不记债） | `rpp 0.99`（历史最好）、vhist spread 1.31–1.49；`ready_to=` 现在 = 网格前移次数（38/40s ≈ 0.8%） |
| 定标 A：`FLOOR_PCT=100` | `out ≡ 116`、k 固定 4、不再 3↔4 切换 |
| `BUFFERS=16 + MAXLAT=15` | **回归**：present p99 43ms、前移 18 次；已回退 **12/11**（p99 9ms） |

### 12.5 掉帧（115→80/90）的真因：**循环预算已饱和**

```
[host] loop: period=33.4..36.2ms  prep=0.2  submit=0.1  present=16..20ms  other=14..17ms
                                          ↑ 闸门流控（正常）   ↑ WGC 抓帧 + 4K colour copy + MV/Depth 解码/上采样
```

`out=116, k=4` ⇒ 每输入帧预算 = `4×8.621 = 34.5ms`。
`present(16–20) + other(14–17) = 33.4–36.2ms` —— **刚好贴死**。所以只要 `other` 偶发上涨
（菜单/GC/系统 hitch），循环就欠供 → `out` 掉到 80/90。

**杠杆（按性价比）**
1. `MGPU_MAX_OUT_HZ=106` ⇒ 输入预算从 34.5 → 37.7ms，白送 3.2ms 余量；
2. 削 `other`：WGC 抓帧阻塞 / 4K BGRA→R10 拷贝 / MV 上采样（真正的工程活）；
3. 链深别再加：16/15 已被证伪。

### 12.6 2026-12-10 三轮：节拍律（PLL）+ 逐项 A/B 定论

| 改动 | 结果 |
|---|---|
| **PLL**：落后 d（≤1 批）时不跳，后续每拍缩短 `min(d/4, T/8)`；只有 >1 批才整条前移 | `vhist max` **22→11.5ms**、`spread` **2.49→1.30**、`rpp 0.99` |
| CPU-paced 闸门（`MGPU_SW_CPU_PACE=1`） | `idle=0`、`other` 17→0.5ms、饿死消失 |
| `wgc_capture` 的 marker `Map` 默认关 | `dr` **10.3→0.4ms**（每帧一次全同步被移除） |

**已被证伪的配置（勿重试）**

| 配置 | 结果 |
|---|---|
| `BUFFERS=16 + MAXLAT=15` | present p99 43ms、漂更远 |
| `BUFFERS=8 + MAXLAT=7`（含 CPU-paced） | `out_in=154` 超供、滑格 34、out_acq 差 10Hz |
| `CPU_PACE=0`（GPU 闸门 + marker 修复后） | `ready_to=42`、出现 34ms 间隔 → **CPU-paced 更优** |
| PLL 容忍 **2 批** | `ready_to 27→14` 但出现 **47ms 巨洞**（spread 5.5）→ 1 批才对 |

**最终实测（30s，k=4，H=116）**
```
pace=cpu  interval=8.621ms(唯一)  out_in=116.0 == out_acq=116.0
loop: period=34.4  prep=0.15 submit=0.12 present=33.3(网格睡眠) other=0.74(dr=0.40)
vhist: p50 8.65–8.81  p90 9.45–10.2  max 11.5  spread 1.30   ready_to=27/30s
```
残余 27 次/30s = **XeFG 偶发 34ms 停摆**撞上"批到达晚 1 批"。
唯一还能吸收它的结构改动 = **presenter 线程 + ready ring 深度 2**（spec 见会话记录；未落地，避免在无法迭代调试的情况下动主循环线程模型）。



### 12.7 调参建议（按"闪烁 vs 原生帧"取舍）

| 想要 | 配置 |
|---|---|
| 闪烁最小（面板频率恒定） | `MGPU_FSR_FLOOR_PCT=100` + `MGPU_FG_MAXLAT=11` |
| 平衡 | `FLOOR_PCT=90` |
| 原生帧最多（会看到频率摆动） | `FLOOR_PCT=85` |
| 再减 present 压力 / 防掉帧 | `MGPU_MAX_OUT_HZ=106~110` |

| 陷阱 | 现象 | 处理 |
|---|---|---|
| `MGPU_HOST_BUFFERS=8`（k=4） | 链只够 1.x 批 → present p99 23ms、真 flip 104 | 用 12 + `MGPU_FG_MAXLAT=11`（p99 9ms、flip 113） |
| 设了 `MGPU_HOST_FG_K` 之外的自动档 | 自动档**没有** MV/Depth acquire ⇒ 专线不生效（`fsr_auto_ok=false`） | 专线只跑固定档：`MGPU_HOST_FG_K=4` |
| `MGPU_FLIP_METER` 未设 | `select()` 返回 LegacyQueue（不是 sw） | 显式 `sw` 或 `auto` |
| `MGPU_XEFG_PACING` 未设 self | 上游 sdk_pacing 接管，本专线不跑 | 显式 `self` |
| 用 `in·k > 0.95C` 判过供 | `in` 是限帧后的量，自指 | 只用 `pinned` |
| 逐对帧换 k | 在飞 12–22ms + 历史重置 | 只窗口级 |
| 丢/跳过已生成的输出帧 | sw 每个 item 对应一个 fence value，跳过会永久悬挂 | 不做 |

