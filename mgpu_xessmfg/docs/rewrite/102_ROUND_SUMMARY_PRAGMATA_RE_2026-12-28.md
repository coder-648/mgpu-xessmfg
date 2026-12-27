# 102 — 本轮总结：PRAGMATA（RE Engine）live + 自动 k 改「gpu_busy 唯一依赖」+ 消费端两处自旋修复（2026-12-28）

> 配套文档：`101_PRAGMATA_RE_ENGINE_LIVE_2026-12-27.md`（§1–§17 全过程数据与推导）。
> 本文只做**本轮收口**：结论、最终配置、基线、部署、回归注意点。

## 1. 最终结论（当前状态）

| 项 | 结果 |
|---|---|
| PRAGMATA live | 跑通（双卡：3080 Ti 渲染 + 6750 GRE 消费）；k=3 稳定、GPU 高负载 |
| 自动 k 判据 | **只由 gpu_busy 决定**：`want = ceil(target_fps / F_tail)`；`verify` 环节取消 |
| gpu_busy 来源 | 旧探针（ExecuteCommandLists timestamp），`IP_MIN=4`、`BOUND=0.35`（RE 每帧 5~7 次提交）|
| 输出 | k=3 时 1s `out_meas` p50 **119.9**、mean 116.5；偶发跌到 115~118（见 §5）|
| 消费端 worker | `capture 0.8ms / prepare 0.4ms`（原 5.4 / 9~16ms），循环 672~915 次/s |
| UI 合成 | 双卡链路**定论放弃**（`MGPU_UI_OFF=1`、`OWN_UI_MODE=1`，路径 A 保留 opt-in）|

## 2. 自动 k 最终形态（`k_ceiling.h` + `host_present_win.cpp`）

```
F_tail = 1000 / (probe_gpu_busy_smoothed × safety + prodCost)      // 游戏可持续输入率
want   = clamp( ceil(target_fps / F_tail), kmin, kmax )            // 唯一判据
want > curK → 立刻升档 (trigger=gpuup)
want < curK → dwell_down_ms(600ms) 后降档 (trigger=gpudown)
supplyValid=false → 不动
```
配套（默认值不影响其它游戏，仅 PRAGMATA launcher 打开）：

| env | PRAGMATA | 默认 | 作用 |
|---|---|---|---|
| `MGPU_K_CEIL_GPU_ONLY` | 1 | 0 | 上面这条“只看 gpu_busy”的分支 |
| `MGPU_K_CEIL_VERIFY` | **off** | 未设 | off=跳过 verify（仍用“名义输出”）；exec=exec 口径 verify；未设=旧口径 |
| `MGPU_K_CEIL_GPU_SRC` | probe | auto | auto=探针有样本用探针、否则 DXGK |
| `MGPU_K_CEIL_GPU_IP_MIN` | 4 | 8 | 探针 intercepts 门槛（RE 5~7）|
| `MGPU_K_CEIL_GPU_BOUND` | 0.35 | 0.50 | busy/wall 门（限帧 wall=tick 时 18/40=0.45）|
| `MGPU_K_CEIL_UNDER_SLOW_MS` | 1500 | 0 | 名义输出需连续出带 ≥1.5s 才算欠供（躲降 k 后爬升瞬态）|
| `MGPU_PF_DEPTH` / `_MAX` | 3 / 3 | 2 / (≤4) | 预取深度（批到达前移）|

其它共享修复（进基线，所有游戏都生效，行为上只影响“异常路径”）：
- `shared_fence_queue_wait()`：先 CPU 有界等 50ms，仍未到则不排 GPU wait（防 attach 时槽 fence 重建导致
  整条队列卡死 = 白屏）；
- `try_colour_prefetch()`：col_fence 自旋 100ms → **0.5ms**，未空出就跳过本批预取；
- `prefetch_next()`：**只对 data_fence 已完成的 publication 预取**（不再进 `shared_fence_queue_wait` 的 CPU 等）；
- `k_ceiling`：k 变更清 out 滑窗（混档窗导致假欠供）；accept 只清“本次降到的这一档”的退避
  （别的档降成功不再清掉 k=3 的失败记录）。

## 3. 本轮排查/撤销记录（避免重复走）

| 尝试 | 结果 |
|---|---|
| 降档靠 verify + slip（ΔRefresh−k）| flip 计数受 FrameStatistics 采样影响（2077/Wuchang 正常轮也只有 114.6~115.3 “flips/s” 而 out 116~120）→ 反复 UNDO；已改 gpu_busy 唯一依赖 + 取消 verify |
| `MGPU_LIM_PHASE=1`（V31b 绝对边界 + lead）| 在 PRAGMATA 数值下 `nstep=2~3` → `nat_d=0.27s/1.5s` 超长等待 → **画面错乱**，已回滚 |
| `MGPU_LIM_WAIT_PHASE=present`（限帧挪到 Present）| 游戏自跑 90fps、我们 wait 40ms/批 → `in` 掉到 14/s、`stream starve` → **掉帧**，已回滚 |
| `MGPU_OWN_WAITABLE_PRESENT0=1` / `MGPU_OWN_PACE=1` / `LEAD_US` | 上屏 flip 虽有改善（106→112/s）但引入不连贯；**按用户要求呈现侧一律回滚**（保持 `Present(1,0)`+waitable+maxlat=4）|
| `MGPU_K_CEIL_UNDER_FRAC=0.03`、`SLIP_HOLD=2` | 参数补丁，已删除（回默认）|
| UI 合成（uiMode=2）| 双卡上成本>收益，定论放弃（opt-in 保留）|

## 4. 新基线（已部署，逐项 md5 核对一致）

| 文件 | md5 |
|---|---|
| `fakerFG.dll`（= `dxgi.dll` = `nvngx_dlssg.dll`）| `4833ebc162737ba11faacf3f4ed3a872` |
| `xess_mfg_producer.dll` | `e56059b65b7e835f2b54efd032f38306` |
| `mgpu_vrr_host.exe` | `4d03b326108907476924c731561a38f0` |
| `fr_codec.hlsl` | `6e5ce38f1674b4e34eec1c431e7ada8c` |
| `shaders\fr_*.cso` | 54 个（含 `fr_encode8/fr_decode8`）|

部署位置（本轮已全部更新）：
- PRAGMATA：`E:\PRAGMATA\` + `E:\PRAGMATA\_storage_\`（双份）
- CP2077：`E:\SteamLibrary\steamapps\common\Cyberpunk 2077\bin\x64`
- Wuchang：`D:\SteamLibrary\steamapps\common\Wuchang Fallen Feathers\Project_Plague\Binaries\Win64`
- PBZ：`F:\steam\steamapps\common\PBZ\platform\steam`
- Khazan：`F:\The First Berserker Khazan\BBQ\Binaries\Win64`

## 5. 已知残余（未修，属呈现侧，按约定不动）

k=3 时约 1/7 的 1s 窗跌到 115~118：
- `present` 偶发 `35~43ms`（应为 25ms）↔ `[own] pacer … waitable max=31.49ms`（队列反压）；
- 输入率抖动：`in` p10 39.5 / p50 40.0 / p90 40.7（游戏 25ms 节拍 ±1%）；
- 可选（需动呈现参数）：`MGPU_OWN_MAXLAT` 4 → 6。

## 6. 回归测试注意点（2077 / Wuchang / PBZ / Khazan）

这些游戏的脚本**没有**设置本轮新增的 PRAGMATA 专有 env（`GPU_ONLY / VERIFY / UNDER_SLOW_MS / …`），
所以判据仍是旧行为（`verify_by_exec=false`、`verify_skip=false`、`gpu_busy_only=false`、`GPU_SRC=auto`= 先探针）。
真正会影响到它们的**共享改动**只有 4 条（都在异常/边界路径）：

1. `shared_fence_queue_wait()` 的 CPU 50ms 有界等待（attach/白屏防护，正常路径 fence 已完成 → 无感）；
2. `try_colour_prefetch()` 的 col_fence 自旋 100ms → 0.5ms（未空出即跳过本批预取 → 可能少命中一次预取，
   由主循环 decode 兜底，画面无差别、CPU 更低）；
3. `prefetch_next()` 只对 `data_fence` 已完成的 publication 预取（同上，少一次“提前解”的机会）；
4. `k_ceiling`：k 变更清 out 滑窗 + accept 只清本档退避（理论上只减少假 UNDO/降档抖动）。

建议回归时看：`pair2/marker 100%`、`exec stats fail=0`、`out_meas`（应仍 118~120）、`k` 是否仍按旧逻辑升降
（`k_ceil_request` 的 `trigger=` 仍是 `down/under/slipfast/slip/warmjump`，不应出现 `gpuup/gpudown`）。

## 7. 回归：UE5（Wuchang/PBZ）consumer 卡死 → 槽共享 fence 句柄陈旧

### 现象
- Wuchang / PBZ 进入插值画面后 **consumer 卡死**（游戏本身正常）；2077 / Khazan 正常。
- Wuchang 现场（`logs\instwuchang_live\cons\worker_26912_0_1.log`）：
  `in=0.0 psup=38~50`（生产端在发布）、只成功解过 1 帧、`[wf] n=1225 … (skip)`、
  `[wd] main loop stuck 1500ms stage=pacing`；PBZ 同型。
- **关键区别**：失败轮有 12 条
  `[fence-wait] SKIP GPU wait: value=2/4/6 not reached (completed=1, cpu_wait=50ms)`，
  而健康轮（12-27 Wuchang、12-28 PBZ 复测）都是 **0 条**。
- 后加的 `[xm-acc]` 诊断（`XmConsumer::acquire` 1Hz）在 PBZ 复测轮显示 `epoch_bad=0 nokey=… fwait=…`
  → **不是 epoch 过滤**，而是槽 fence 完成判定永远 false。

### 根因
producer 在 adopt / re-layout 时会**重建槽共享 fence**（`adopt recreated slot fences`）。消费者手里 `fwd_[s]` 是旧句柄：
- `shared_fence_queue_wait()` 被上次「白屏修复」改成 CPU 等 50ms 后 **跳过 GPU wait**（出现 `[fence-wait] SKIP`）；
- 但 `XmConsumer::acquire()` 的 `shared_fence_completed(fwd_[s], fr.published)` 永远 false → **一帧都拿不到**
  → `in=0`、worker 空转、主循环卡在 pacing。

### 修复（`src/transport/xm_consumer_win.cpp`）
`XmConsumer::acquire()`：当「有候选帧但全部卡在 fence」（`fwait>0` 且本次没取到帧）且距上次刷新 ≥500ms 时，
调用 `refresh_fences()`（重新 `DuplicateHandle + OpenSharedHandle` 从 producer 取新句柄），并打
`[xm-acc] stuck on slot fence (fwait=N) -> refresh_fences ok|failed`；下一次 acquire 即恢复。
另保留 1Hz 的 `[xm-acc] 1s: calls= epoch_bad= nokey= fwait= | epoch_= seen_epoch= max_key= last_=` 诊断。
- 基線：`mgpu_vrr_host.exe = a2f5764d683360e37786f80ea4b00d4b`（仅 host 变更）。

## 8. 四游戏回归数据 + Wuchang k 偏高的一次回归修复

### 本轮四游戏（各 1 轮，1s 窗口统计）
| 游戏 | 窗口 | k 分布 | out p50 / mean | pair2 | exec |
|---|---|---|---|---|---|
| 2077 | 206 | {4:150, 3:48, 5:3, 6:3, 2:2} | 120.0 / 108.5 | 100% | 5880/5880 |
| Wuchang | 161 | {4:67, 6:39, 3:26, 5:26, 2:3} | 120.0 / 117.5 | 100% | 4440/4440 |
| PBZ | 90 | {3:55, 4:32, 5:2, 2:1} | 120.0 / 117.2 | 100% | 3120/3120 |
| Khazan | 22 | {3:19, 4:2, 2:1} | 120.0 / 106.1 | 100% | 720/720 |
- 修复后 Wuchang/PBZ 的 consumer 卡死不再复现（`[xm-acc] refresh_fences` 未再需要或已自愈）。

### Wuchang k 偏高（k=6 占 24%，旧轮 3%）的根因
- 事件：`4→3 down` 后 verify 失败（out 95.7 / 107.3 / 98.7）→ `undo` 回 4；随后 `slipfast`/`under`
  （out 110~114）→ 顶到 5 → 6。
- 对照 `loop`：新构建 k=3 时 `prep=4.8~5.1ms`（旧构建 0.23~0.36ms），`period 25.0~25.2ms` 贴边 → out 掉。
- 原因：上一轮为 PRAGMATA 把 `prefetch_next()` 改成「只对 data_fence 已就绪的 publication 预取」→
  **UE5 预取命中率归零** → 主循环自己 decode（5ms）→ k=3 掉帧 → verify 挂 → k 冲到 5/6。
- 修复：该限制改为 env 开关 `MGPU_COLOUR_PREFETCH_NOTREADY`（**默认 1 = 旧行为**：未就绪也预取、
  在 q_col 上 GPU wait 顺序化）；PRAGMATA 的 launcher 设 `=0`（只预取已就绪，避免 CPU 等 data_fence）。
- 基线：`mgpu_vrr_host.exe = 755012b46718a84e85ae1da5f99055e9`。

## 9. 统一配置（所有游戏同一套 prefetch 行为）；白屏单独归类

### 做法
- **去掉 per-game 的预取开关**：`prefetch_next()` 恢复旧行为（未就绪的 publication 也预取，靠 q_col 的 GPU wait 顺序化）——
  UE5（Wuchang/PBZ）依赖它；PRAGMATA 也不再需要特例。
- **PRAGMATA worker 卡顿的根源改在公共函数里**：`shared_fence_queue_wait()` 的 **CPU 等待默认 50ms → 0**
  （= 直接排 GPU wait，不阻塞 worker）。需要时可 `MGPU_FENCE_QWAIT_CPU_MS=50` 恢复保护。
- **`try_colour_prefetch()` 的 col_fence 自旋还原 100ms**（0.5ms 会让 UE5 的 `pf made=0`，预取全丢）。
- PRAGMATA 的 k 选择 env（`GPU_ONLY=1 / VERIFY=off / UNDER_SLOW_MS=1500 / GPU_SRC=probe / IP_MIN=4 / BOUND=0.35 / PF_DEPTH=3`）
  保留 —— 那是本轮收敛出的自动 k 最优配置；其它游戏不设这些键，行为不变。

### 白屏（stale 槽共享 fence）单独归类
- 现象/根因（12-27 PRAGMATA）：producer adopt/relayout 重建槽共享 fence，消费者手里旧句柄 +
  槽元数据里的旧 `published/data_fence` → `queue->Wait(旧值)` 永不完成 → 整条队列卡死（白屏）。
- 现在的手段：
  1. `XmConsumer::acquire()` 检测「有候选但全卡在 fence」→ `refresh_fences()` 重 dup 句柄（本轮新增，见 §7）；
  2. `shared_fence_queue_wait()` 的 CPU 保护默认关（0），需要时用 `MGPU_FENCE_QWAIT_CPU_MS` 打开；
  3. UE5 回归出现的「acquire 一帧都拿不到（in=0）」也属这一类（12 条 `[fence-wait] SKIP`）。
- 后续若要彻底解决：做「producer fence 句柄变化检测」（比较 `ctl.fence_forward[s]` 与本地缓存）→ 变化即
  `refresh_fences()` 并跳过旧值 GPU wait。

### 基线
- `mgpu_vrr_host.exe = 8d1b52eefb65fbb811cf2b0a951d68aa`（`bin\`）；`mgpu_k_ceiling_tests` 146/0。
- 请复测：PRAGMATA（worker 是否仍快、k=3 稳、out 120）、Wuchang（k 回到 ~4 为主、`pf made>0`）、
  PBZ/2077/Khazan（应完全不变）。

### 9.1 修正：`shared_fence_queue_wait` 的 cpu_ms=0 分支必须真的排 `q->Wait`
- 9 节那次把 `MGPU_FENCE_QWAIT_CPU_MS` 默认改 0，但函数体是「CPU 等 → 等不到就 SKIP 且**不排** GPU wait」，
  于是 cpu_ms=0 时 **完全不等待** → 消费端读到 producer 还没写完的槽 → **Wuchang 插值画面彩色乱码 + 画面/操作不同步**。
- 修正：cpu_ms==0（默认）→ 直接 `q->Wait(f, value)`（旧语义，GPU 侧等待，不阻塞 worker）；
  cpu_ms>0（显式开启的保护模式，白屏/stale fence 用）→ 保留「CPU 有界等，超时则不排」的行为。
- 基线：`mgpu_vrr_host.exe = b3df6a4ffb7820594b8ddba2daf423bd`。

### 9.2 复测通过（统一配置）
| 游戏 | k 分布（1s 窗）| out p50 / mean | worker |
|---|---|---|---|
| Wuchang | {4:57, 3:22, 5:18, 2:2, 6:2}（回到健康分布，上一轮异常是 {4:42,6:24,5:16,3:16}）| 119.9 / 116.3 | `prepare 0.1~0.4ms`（预取命中回来）|
| PRAGMATA | {3:55, 4:8, 2:2} | 118.2 / 102.5（mean 被启动/退出窗拖低）| `capture 0.8 / prepare 0.1ms`、1194 次/s |
- 最终基线：`mgpu_vrr_host.exe = b3df6a4ffb7820594b8ddba2daf423bd`（`bin\`）；
  `fakerFG.dll = 4833ebc1…`、`xess_mfg_producer.dll = e56059b6…`、`fr_codec.hlsl = 6e5ce38f…`（未变）。
- 结论：**一套配置/代码路径适用于 2077 / Wuchang / PBZ / Khazan / PRAGMATA**（差异只剩 PRAGMATA launcher 里的 k 选择 env）。

## 10. 本轮收口：五游戏 k/延迟对比 + 最终基线

### 10.1 k 稳定性 / 延迟（各取最近一轮，1 s 窗）
| 游戏 | 时长 | k 分布 | set_k（/min）| out p50/p10 | 换档构成 | real_at_present p50/p90 | wgc_cap p50 |
|---|---|---|---|---|---|---|---|
| 2077 | 206 s | {4:150,3:48,5:3,6:3,2:2} | 29（8.4）| 120.0/115.2 | down13 under6 slipfast4 slip2 undo2 | 74 / 93 ms | 25.2 |
| Wuchang | 101 s | {4:57,3:22,5:18,6:2,2:2} | 28（16.6）| 119.9/112.1 | down13 slipfast7 warmjump4 undo2 under1 | 58 / 94 ms | 13.6 |
| PBZ | 90 s | {3:55,4:32,5:2,2:1} | 14（9.3）| 120.0/116.7 | down6 under3 slipfast2 slip1 | 62 / 85 ms | 18.2 |
| Khazan | 22 s | {3:19,4:2,2:1} | 4（10.9）| 120.0/96.7(含启动) | down1 under1 warmjump1 | 57 / 82 ms | 17.4 |
| PRAGMATA | 65 s | {3:55,4:8,2:2} | **7（6.5）** | 118.6/63.8(含启动) | gpuup4 gpudown2，**undo 0** | **55 / 64 ms** | 19.8 |
- `[own] take` p50 ≈ 0（所有游戏）→ worker 交接不是瓶颈；`waitable` avg 0.6~6.3ms、max 14~39ms（交换链反压）。
- 延迟随 tick 走：k=3（25ms）→ 55~62ms；k=4（33.3ms）→ 58~74ms。PRAGMATA 的 p90 最低。
- k 最稳 = PRAGMATA（gpu_busy 单向）；最抖 = Wuchang（沿用旧 slip/verify 体系，旧轮 13.3 次/分，本轮 16.6）。

### 10.2 最终基线（全游戏统一，逐项 md5 核对）
| 文件 | md5 |
|---|---|
| `fakerFG.dll`（= `dxgi.dll` = `nvngx_dlssg.dll`）| `4833ebc162737ba11faacf3f4ed3a872` |
| `xess_mfg_producer.dll` | `e56059b65b7e835f2b54efd032f38306` |
| `mgpu_vrr_host.exe` | `b3df6a4ffb7820594b8ddba2daf423bd` |
| `fr_codec.hlsl` | `6e5ce38f1674b4e34eec1c431e7ada8c`；`shaders\fr_*.cso` 54 个 |
部署：CP2077 / Wuchang / PBZ / Khazan / PRAGMATA（根 + `_storage_`）全部 = 上表（已核对）。

### 10.3 本轮对共享代码的最终改动（相对 12-27 基线）
1. `shared_fence_queue_wait()`：默认 `cpu_ms=0` → 直接 `q->Wait`（旧语义）；`MGPU_FENCE_QWAIT_CPU_MS=50` 恢复保护模式；
2. `try_colour_prefetch()`：col_fence 自旋 100ms（还原；0.5ms 会让 UE5 `pf made=0`）；
3. `prefetch_next()`：不按就绪/未就绪分游戏（统一旧行为）；
4. `XmConsumer::acquire()`：槽 fence 卡住 → `refresh_fences()`（+ 1Hz `[xm-acc]` 诊断）；
5. `k_ceiling`：换档清 out 滑窗；accept 只清本档退避；新增 PRAGMATA 专用 env（默认不影响其它游戏）。

### 10.4 下一话题
`103_NEXT_FSR_FSR_DUALGPU_OPTISCALER_2026-12-28.md`：FSR 输入 → FSR 输出的双卡链路（核心参考 OptiScaler），
目标让 **A 卡当渲染卡**。
