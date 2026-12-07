# 30 · 双卡 Flip Metering（DPL-Pacer：显示相位锁定的输出节拍器）

> 定位：在 `29_XEFG_PACING_TAKEOVER`（把 OptiScaler 的 present/scheduler/timestamp 接管搬进来）
> 之后，针对**双卡**环境重新设计的 flip metering。29 的 `g_schedNative` 交回在双卡 proxy 链上
> 实测有害（每次阻塞 ~2.4 vblank、一窗 570ms、造 gap），本文提出替代：**不借 provider 调度器，
> 用显示卡自己的真实翻转（GetFrameStatistics）当计量基准，在 present thunk 里逐帧把输出钉到 vblank。**

## 30.1 问题本质：双卡把节奏拆成"速率"和"相位"两件事

输出帧率 = 输入帧率 × k，**不可能比输入多**：

- **速率(rate)**：每秒出多少帧。由**输入侧**决定（producer limiter 把游戏钉到 C/k → 输出≈C）。
- **相位(phase)**：一批 k 帧分别落在**哪几个 vblank**、彼此是否均匀间隔。

29 之前的做法：只用 `frame_render_ms` 预算 + 输入节奏，让 XeFG 内部 pacer"顺带"排相位 → **间接、不可控**，
残留 dup(两帧挤一格)/gap(跳格)。**DPL-Pacer = 直接拥有 phase**：逐张决定每个输出落哪个 vblank。

> 关键事实：`outputProfiler` 量的 `ip` 是**提交(present thunk)间隔**，不是翻转间隔；FLIP 链
> BufferCount≈3 会吸收"提交挤"(dup)，偶尔溢出就丢一帧(gap)。`GetFrameStatistics` 的 flip/rpp 才是真实翻转。
> **目标 = 把提交也钉到 vblank，使 提交:翻转 1:1、队深≈1。**

## 30.2 计量基准：显示卡真实翻转（不是 render 卡时钟/窗口 WaitForVBlank）

`IDXGISwapChain::GetFrameStatistics` 给 `SyncRefreshCount`(翻转计数) + `SyncQPCTime`(该次翻转的 QPC)。
由此得 vblank 周期 `period_qpc` 与相位。每批（一个输入）读一次刷新锚点；批内 k 帧用连续槽位推进：
```
qpc(R) = SyncQPCTime + (R - SyncRefreshCount) * period_qpc      // R = 目标翻转槽
```

## 30.3 核心机制（DPL-Pacer）

在 present thunk 的 `Detour` 里，对**每张输出帧**（中间帧+真实帧）执行 `MeterPace(now)`：

```
period = flipPeriodNs; if(period<=0) 跳过（退化为不接管）
if (g_meterNext <= 0) {                        // 首次/重锚：对齐到 now 之后的下一个 vblank
    base = flipQpcNs>0 ? flipQpcNs : now;
    g_meterNext = base + ((now-base)/period + 1)*period;
}
target = g_meterNext;
if (now + kMeterMarginNs < target) WaitUntil(target - kMeterMarginNs);  // 等到"恰在 vblank 前"
// 调 native present（Present(1,0) 会把它落到 target 这个 vblank）
g_meterNext = target + period;                 // 下一个输出 → 下一个 vblank
if (g_meterNext <= now) g_meterNext = now + period;   // 有界追赶：落后就重锚，不 burst/不欠债
```

- **提交:翻转 1:1**：每个输出占一个 vblank → 消除 dup；
- **欠供(输入<C/k)**：输出稀疏 → 每张 snap 到"下一个 vblank"，中间自然留空（VRR 跟随降频），不压缩；
- **超供**：输入侧 limiter 消除；偶发多出帧则丢弃（不塞同 vblank）；
- **有界追赶**：`now >= target` 时不等待、present 后把 `g_meterNext` 从 now 重锚，绝不 burst、不跨批欠债；
- **reset**：`EnterContext` 的重置(会话/换倍率)清 `g_meterNext`，下一批重新对齐。

## 30.4 两种落地，均"接管呈现层"，都不用 `g_schedNative`

| 模式 | 手段 | 说明 |
|---|---|---|
| **P（Pacer，本文主推）** | present thunk 里 `WaitUntil(qpc(R)-margin)` 再 native present | 纯 QPC，对准显示真实 vblank，可控可测 |
| **T（Deadline）** | timestamp thunk 改 SDK deadline 到 `qpc(R)`/sourcePeriodNs | 让 provider 在槽位吐出；与 `frame_render_ms` 双控需谨慎 |
| ~~S（g_schedNative）~~ | 交回 provider 调度器 | **实测双卡有害，弃用** |

默认 P。呈现用 `Present(1,0)`：先 `WaitUntil(target-margin)` 几乎贴到 vblank，再 Present(1,0) 落到该 vblank，
避免"整段阻塞+重复等待"。

## 30.5 与现有代码的接线

- `include/mgpu/fg/xefg_pacing.h` + `src/fg/xefg_pacing_win.cpp`：
  - `set_meter(bool)`：开 DPL-Pacer（在 `Detour` 内对每个输出 `MeterPace`）。
  - `set_flip_anchor(uint64 count, int64 qpcNs, int64 periodNs)`：每批喂显示翻转相位。
  - 保留 `set_sched` / `set_deadline_fix`（S/T 模式），`set_source_period_ns` 作 T 的 nominal。
- `src/runtime/vrr_host_win.cpp`：每输入批 `GetFrameStatistics` → `pacing_set_flip_anchor`；
  `MGPU_XEFG_PACING=meter` 时开 P；呈现 `MGPU_VRR_PRESENT=1`(V1)。
- `xess_fg_backend_win.cpp`：`pacing_set_meter` / `pacing_set_flip_anchor` 透传。
- producer：限帧器保持 C/k（已实现，输入表为供料上界）。

## 30.6 度量与验收（四轴）

- **批内输出侧**：`outputProfiler` 的 dup(<0.5vb)/gap(≥1.5vb) 应趋 0；ipmax≈1 vblank。
- **翻转侧**：`flip≈C`、`rpp≈1.0`、队深≈1。
- **输入/反馈侧**：`in≈C/k`、in_band、无 OVER_SUPPLY；meter 的等待计入 extra，应≈预期(≤k·vblank/批)，不爆炸。
- **视觉**：无"批次挤压"的节奏性顿挫。
- 对照矩阵：`88 observe` vs `90 meter`（同场景、in-band ~40fps、k=3）。

## 30.7 里程碑
- M1 落地 DPL-Pacer（P 模式）+ flip-anchor 接线 + 90 脚本 → 编译部署。
- M2 统一真机 A/B（88 vs 90）+ 四轴判读。
- M3（若 P 有效）调 margin/period 自适应 + VRR 欠供矩阵；T 模式对照。
- M4（若 P 无效）回退 observe，转"调 present 帧时延/队列 + 降 k"稳妥路线。

## 30.8 风险
- `WaitUntil` 忙等在 present 线程（末段 YieldProcessor）；有界，但高刷下 CPU 占用需观察。
- `GetFrameStatistics` 在 DWM proxy 路径可能不可用/相位抖 → 回退 nominal period=1e9/refresh。
- 双卡跨卡延迟由输入表(环深/credit/limiter)吸收；pacer 只对准显示 vblank，不改变输入。

## 30.9 实施记录（2026-12）：改用 Magpie 原样 `FRAME_LATENCY_WAITABLE_OBJECT`
真机 A/B 结论：`ScheduleFrame`（sched）在双卡 proxy 链上有害（extra +570ms/s、dup/gap 翻倍、
flip 掉到 103）。DPL-QPC（P 模式）是"猜相位"。最终采用 **Magpie 的真正输出节拍原语**：

- **原语**：交换链带 `DXGI_SWAP_CHAIN_FLAG_FRAME_LATENCY_WAITABLE_OBJECT` +
  `SetMaximumFrameLatency(1)` + 每帧 `WaitForSingleObject(waitable)` → `Present(0, 0)`。
  waitable 在"显示端又空出一个提交额度（上一帧被消费）"时信号化；VRR 下消费发生在面板
  **可变**时刻 → 天然跟随 VRR，不是锁死固定 vblank（区别于 V1 `Present(1,0)`）。
  这样把批内 k 帧按真实显示周期**摊开**，消除 D3D 3 深队列溢出丢帧。
- **为什么保留 VRR**：本项目 VRR consumer 窗口整条链验证过 VRR；waitable 与 VRR 正交且
  协同（等的是显示消费，不是固定 vblank）。Magpie 的"跨适配器关 VRR"是其自身场景，不适用。
- **实现**：
  - `vrr_host_win.cpp`：`MGPU_HOST_WAITABLE=1` 给自建链 `scd.Flags |= FRAME_LATENCY_WAITABLE_OBJECT`；
    呈现用 `MGPU_VRR_PRESENT=3`（sync=0 / `Present(0,0)`）。
  - `xess_fg_backend_win.cpp`：`getswap` 拿 proxy 后 QI `IDXGISwapChain2` →
    `SetMaximumFrameLatency(1)` → `GetFrameLatencyWaitableObject()` 存 `frameWaitable`；
    `present()` 先 `WaitForSingleObject(frameWaitable, 200ms)` 再 `Present`；
    `shutdown()` 关句柄。链没带 flag → waitable=null → 门控自动关（A/B 安全，不影响 88/89/91）。
  - 内部生成节奏仍走 `xefg_pacing` 的 `TsDetour` + `sourcePeriodNs`（`MGPU_XEFG_PACING_TS=1`）。
- **脚本**：新增 `92_vrr_host_p29_waitable.bat`（waitable+Present(0,0)，observe）与
  `93_vrr_host_p29_waitable_ts.bat`（+TsDetour）。对照矩阵：`91`(sync=1 假 meter) →
  `92`(真 meter) → `93`(+TS) → 可选 `90`(DPL-QPC)。
- **验收红线**：dup→0、gap→0、ipmax≈1 vblank、flip≈C、rpp≈1.0、extra 有界(≤k·vblank/批)、inband=1。

## 30.10 修正（2026-12）：批级 → 帧级 meter（真机 A/B 后）
真机数据（91/92/93）：92 的 waitable **确实生效**（链 `flags=0x40`、handle 非空、latency=1、
`mode→immediate`），但 dup/gap 只小幅改善、over-supply 仍偶发（7→2 行）。根因：`ip/dup/gap`
口径 = Detour 记录的**每张输出帧 native Present 提交间隔**；而 92 的 waitable 门控在**宿主每批
一次**的 `proxy->Present` 上，只能摊开"批"、管不到**批内 k 帧**。93 的 TsDetour takeover 再证有害
（extra +~670 ms/s、dup/gap ×1.7）。**结论：正确做法是帧级 meter，而非批级。**

- 帧级 meter：把 waitable 施加在 `xefg_pacing::Detour` 里、**每张输出帧**提交前
  `WaitForSingleObject(waitable)`。批内 k 帧被逐帧摊到真实显示周期（VRR 跟随）；输出超过显示
  率的帧被天然钳住 → **over-supply 自消**。独立于 governor/takeover（`frame_meter_live()`）。
- 接线：后端取到 waitable 后 `xefg_pacing::set_frame_waitable(handle)`；`note`：`present()` 在
  帧级 meter 生效时**跳过**批级 wait；`shutdown()` 先 `set_frame_waitable(nullptr)` 再关句柄。
- 开关：`MGPU_HOST_WAITABLE=1`（链带 flag）+ `MGPU_VRR_PRESENT=3`（Present(0,0)）+
  `MGPU_XEFG_PACING=observe`（装 Present thunk）+ `MGPU_FRAME_METER=1`。脚本 `94_..._frame_meter.bat`。
- 判读：帧级(94) 期望 over-supply→0、dup/gap→0、ipmax≈1vblank、flip≈C、rpp≈1.0、inband=1；
  对照 92（批级，dup/gap 不归零）。

## 30.11 再修正（2026-12）：帧级 waitable 实测 15fps → 改**时间基准**帧级 meter
真机 94（帧级 waitable）异常：`ip50≈100ms`、`present≈190ms`、`flip=68Hz rpp=4.6 FLIP_LFC`、`out=15`、
`in=19.6`。根因：`FRAME_LATENCY_WAITABLE_OBJECT` 是**计数型**信号（可渲染缓冲数 ≈ latency 深度）；
批内一上来连等 k=3 次，超过令牌数 → **每帧吃满 100ms 超时** → 输出塌到 15fps、输入被反压、显示进 LFC。
→ 结论：**waitable 只能做批级流控（92 用对了），不能做 present 处的逐帧"平滑"**；逐帧平滑必须
用**时间基准**（把每帧延到下一个 vblank 槽）。

- 帧级 meter 改走 **MeterPace（QPC + flip 锚定 vblank 网格）**：`MGPU_FRAME_METER=1` 时 Detour
  逐帧 `MeterPace()`（把本帧延到下一个 `flipBase + n·period - 1ms` 槽再提交）。有界（≤1 vblank），
  不会 100ms 超时；输出超网格被钳住 => over-supply 自消。
- 加**每批重锚**：`SyncQPCTime`(g_flipQpcNs) 每批变化即重算 `g_meterNextQpcNs`，消除"只累加
  period"与真实面板 vblank 的长跑漂移。
- host：flip-anchor 在 `pacing_meter || frame_meter` 时都喂；`MGPU_FRAME_METER` 置 `h.frame_meter`。
- 仍保留 `set_frame_waitable` 仅用于让后端在帧级 meter 时**跳过批级 wait**（避免双控）。
- 判读（94 重测）：over-supply→0、dup/gap 显著下降、ipmax≈1vblank、flip≈C、rpp≈1.0；`extra` 应为
  ~每帧≤1ms 级（非 100ms/670ms 级）。

## 30.14 握手阶段（standard entry）：producer/consumer 连接时先落实基线
把"连上后要做的事"从散落各处收敛成一个**握手阶段**。连接建立（consumer 映射到 DfSync）时：
1. **全程输出上限** `cap_max_hz`（默认 `C·(1−C/3600)`，120→116；`MGPU_MAX_OUT_HZ` 覆盖）；
2. **初始 k** `hs_k_init`（据 fg 门：门开先 k=2，门关 k=1；measure 再改）；
3. **按 k 限帧**：consumer 预发一份 pace(state+k_init)，producer 本帧即把输入限到 `C·rs/k_init`；
4. **据 fg 门定动作** `hs_action`（0=FG、1=1X）；
5. consumer 写 `hs_req++` → **等 producer `hs_ack==hs_req`**（≤400ms）后，才进入常规 measure/run。

协议（DfSync 追加尾部，旧偏移不变）：`hs_req / hs_ack / hs_action / hs_k_init` + `cap_max_hz`。
producer 在每帧"限帧器应用之后"：若 `hs_req` 变化则回 `hs_ack=hs_req`。
**限帧器多判**（`ProducerLimiter::on_frame`）：`effective_tick = max(fg_tick(Run/Measure), cap_tick=1e6·k/cap_max_hz)`，
engage = `fg_engage || cap_engage`（cap 独立于状态、1X/菜单也限）→ **输出全程 ≤ cap < 面板上限 ⇒ 面板全程 VRR**。
日志：consumer `[host] handshake: fg_gate=.. action=.. k_init=.. cap=.. -> ack=.. (..ms)`。

## 30.12 过供/欠供：生产端限到目标 98%（OptiScaler 同思路）+ 欠供测试
真机 94 证明帧级 meter 成立（ip50 锁 8.333、flip120/rpp1.0、dup/gap 最低），但残留 ip95 尾巴来自
**偶发过供**（输入漂到 41–42fps → out 123–126 > 120 → 网格塞不下 → 强制一次 gap；合成器把多余帧
丢掉）。取舍：**过供=丢帧（可见卡顿）< 欠供=VRR 吸收（平滑）**。

- **生产端留余量**：`ProducerLimiter` 的 tick = `1e6·k/refresh`，加 `rate_scale`：
  `tick = 1e6·k/(refresh·rate_scale)`。`MGPU_PACE_RATE_SCALE=0.98` → tick ×1.0204 → 输入 ~39.2fps
  → 输出 ~117.6 < 120 → 轻欠供、偶发过供消失。落点：`producer_limiter.h`（ProducerPacer 用它限速；
  真机实测 `tick=25000` 大量出现，说明 pacer 确在限速）。env 在**游戏进程**（fakerFG 生产者）读，
  所以要在**启动游戏**时设（`03c_run_game_rate98.bat` / `03d_run_game_rate90.bat`），不是 host 脚本。
- **欠供表现（待实测确认）**：VRR 正常时 → `vrr=active`、`flip≈out≈108~117`、`rpp≈1.0`（面板跟随降频、
  平滑）；若 `vrr=novrr`/卡 120 → 欠供表现为重复帧/轻顿（面板无法降频）。用 `03d`（90%，明显欠供）
  观察这条分界。
- CreditGate 只管队列深度（in_flight），不是速率上限；速率上限就是 pacer 的 tick。

## 30.13 采用 OptiScaler 的 VRR 目标:`C·(1 − C/3600)` 自动轻微欠供
调研 OptiScaler（third_party/OptiScaler-master）的 VRR 限帧：
- **目标帧率**（`XeFG_DynamicMFG.cpp:184`）：`target = floor(refresh − refresh²/3600)`，120Hz→**116**、
  144→138、60→59。注释即"just under the refresh, where a VRR display's frame cap sits"。
- **菜单计算器**（`menu_common.cpp:6814`）：`frameCap = 10000/(1000/refresh+0.3ms)/10` → 120Hz≈115.8，与上式一致。
- **限帧器**（`ll_fps_limiter.cpp`）：`next=now+interval`（落后重锚）+ `eepy` 精确 sleep —— 与我们的 MeterPace 同构。
- **关键 3% 死区**（`XeFG_DynamicCount.h` `atCap`）：呈现率在某个上限 **±3%** 内即判"被 cap（V-Sync/刷新率）、
  VRR 余量看不见"。OptiScaler 的 116 恰好是 120 的 **3.33% 下方**，刚好越过死区→面板真正降频进 VRR。

→ 这解释了我们的失败：**0.98(=117.6，距 120 仅 2%)落在 3% 死区内→面板钉 120、rpp1.01 重复帧**；
**0.90(=108，10%)→ 实测 flip 跟到 108、VRR 生效、平滑**。

**落地**：生产端 `ProducerLimiter` 的 `auto_headroom`（默认开）：目标间隔按 `rs = 1 − refresh/3600` 放大
（`tick = 1e6·k/(refresh·rs)`），即输出持续保持 `C·(1 − C/3600)`（120→116，约 3.3% 轻欠供）。随刷新率自适应。
- `MGPU_PACE_HEADROOM=0` 关 auto（回到精确钉 C/k）。
- `MGPU_PACE_RATE_SCALE=<0.xx>` 显式覆盖（A/B：0.90 做深欠供压力测试；`auto`/空/≥1 回 auto）。
- 脚本：`03e_run_game_auto.bat`（auto，默认）；`03c`(0.98 显式)、`03d`(0.90 显式) 保留做对照。
- 判读：auto 期望 `in≈38.7`、`out_decl≈116`、`flip≈116`、`rpp≈1.0`、`vrr=active`、dup/gap 低。
  （若 116 仍进不去 VRR/仍钉 120，说明本面板 3% 死区更宽，需再压深，如 0.93–0.90。）

