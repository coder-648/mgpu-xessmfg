# 71 双卡链路延迟深挖本轮总结 + 消费端异步 prep/呈现方案（方案 A 已实现，复现台已验证，2077 待测）

> 2026-12-22。作为下一对话的直接交接文档：先读 §1–§2 的结论与口径，再按 §3 的设计实现。
> 关联：`70_DUALGPU_REFLEX_TAKEOVER_LATENCY_PLAN.md`（Step 0/1 埋点与历史数据，§16 本轮 WGC/GetLatency 记录）、
> `43_FLOW_AUDIT.md` §15/16（自持呈现与库呈现）、`60_OPTISCALER_SL_XEFG_UE5.md` §6（XeLL）、
> `69_DUALGPU_ADAPTIVE_CEILING_ROUND_SUMMARY_AND_LATENCY_HANDOFF.md`。

---

## 1. 本轮结论摘要（2026-12-22）

### 1.1 延迟账本口径（两个口径，必须分开报）

- **口径 A（体感响应）：输入 → 画面首次变化**。第 n 帧的首次可见变化是 batch 的 **gen0**（n−1 与 n 之间的第一张插值帧）。
- **口径 B（完整帧）：输入 → real n 上屏**。比 A 多 `(k−1)·8.33ms`（lat5 实测 gen0 flip → real flip 恒为 **25.00ms @k=4**）。
- 另注意“输入”自身：物理输入 → 下一帧 `SIMULATION_START` 仍有 0~tick 的采样等待（平均半帧）；本轮所有 marker 账本都从 SimStart 起算。

### 1.2 已确认的账本（2077 真机，自持呈现，k=4/120Hz，lat3_a/lat4_a/lat5）

**游戏/渲染卡侧（markers，p50）**

| 段 | 高负载（lat3_a/lat4_a） | 低负载（lat5 第二轮，DLSS 超级性能） |
|---|---|---|
| GPU busy（gpu_busy_2077.csv） | 19.4 ms | 8.5 ms（p90 9.0） |
| SimStart → SimEnd | 3.6–4.6 ms | —（跨帧管线） |
| RenderSubmitStart → End | 6.2–7.6 ms | — |
| PresentStart → PresentEnd | 0.8–1.5 ms | ~1 ms |
| `tag`(Evaluate) 在 SimStart / SimEnd 之后 | 16.6 / 5.2 ms | 36.9 ms（UE5 跨帧管线，见 §1.4） |
| `tag → PresentEnd` | 3.3–4.3 ms | 5.6 ms |
| `PresentEnd → WGC sysrel` | ~35 ms（高负载） | **11.4 ms**（p90 19） |
| `tag → WGC sysrel` | 38.7–39.6 ms | **17.0 ms** |
| `TRIGGER_FLASH → PRESENT_END` | 6.3–16.7 ms | 5.8 ms |

**WGC 对齐（lat5，唯一 swapchain `Present(0, ALLOW_TEARING)`，present 间隔 p50 33.0ms）**
- 高负载：`sysrel` 落在 **下一帧** Present 结束后 ~4ms（`sysrel − 最近 PresentStart` p50 −4.5ms）；
  低负载：`sysrel` 落在 **本帧** Present 结束后 ~11ms（`sysrel − 最近 PresentStart` p50 −12.2ms；(tag, sysrel) 内恰好 1 个 Present 占 825/853）。
- ⇒ 高负载的 35ms = **渲染卡 GPU 尾段（Present 时 GPU 未完成，busy 19.4ms 的剩余部分）+ DWM/WGC ~11–15ms**；
  低负载后 GPU busy 8.5ms，PresentEnd→sysrel 回到 11.4ms（≈复现台基线 12–19ms）。
  **不是 WGC 恒晚一帧、不是渲染卡固定 25ms 跑 FG**。

**消费端（自持呈现，lat5 低负载，cap_fid join）**

| 段 | p50 |
|---|---|
| `sysrel → pickup`（颜色到 worker） | ~0–5 ms |
| `pickup → gen0 PresentStart`（等下一批 120Hz 网格） | **20.8 ms**（p10 8.3 / p90 22.0） |
| `gen0 PresentStart → gen0 flip` | **~29.8 ms**（≈3.5–4 vblank） |
| `pickup → gen0 flip`（=口径 A 消费端部分） | **50.6 ms**（p10 38.2 / p90 51.4） |
| `gen0 flip → real flip` | **25.00 ms**（p10=p50=p90） |
| `pickup → real flip` | 75.6 ms（p10 63.2 / p90 76.4） |
| 另：`gen` 帧 Present→flip p50 30.36；`real` 帧 30.62 ms（同样 ~3.5–4 vblank） | |

**合计（lat5 低负载）：** `SimStart→gen0 flip ≈ 105ms`；`SimStart→real flip ≈ 130ms`；加物理输入采样等待 +0–33ms。
（高负载消费端 `pickup→gen0 flip` 46.6–48.5ms、`pickup→real flip` 71.1–73.5ms，基本同量级。）

### 1.3 其他已确认结论

- **GetLatency 不可用**：双重补帧链路下 2077 的 `NvAPI_D3D_GetLatency` 返回空报告（lat3/lat4：0 行 0 err；代码已加 `init_diag/get_latency_diag` 但默认关闭 `MGPU_REFLEX_GETLAT=0`）。与“开 Lossless Scaling 时 NVIDIA OSD 延迟全 NaN”一致。
- **库呈现 vs 自持呈现**：库呈现（XeFG proxy presenter）在复现台可跑通（XeLL `SetLatencyReduction -> 0`、`InitFromSwapChainDesc -> 0`、desc 链 12 buffers），但画面干净度/节奏不如自持呈现：输出 94–120 波动、rpp 1.12–1.26、批周期偶发 42ms、Starved；原因是没有启用 MFG-Unlocker 的完整 flip queue + 驱动 flip meter，且单线程主循环被 `fg.present()`（约 1 批）阻塞。**默认保持自持呈现**。
- **XeLL 复用分析**：MFG-Unlocker 在自持/接管链路上用唯一 XeLL context（`xellSetSleepMode(lowLatency=1, minimumIntervalUs)` + markers + `xellSleep` 在 Present 后/替代游戏 Reflex Sleep），并通过 `xefgSwapChainSetLatencyReduction` 绑定；XeLL 只做低延迟 sleep/时间线/FPS interval，不做 present gating。我们的自持呈现（内部 Execute API）没有绑 XeLL；`MGPU_OWN_XELL=1` 另建第二 context 会致 Execute -4，默认关。后续若做“消费端 Reflex sleep”，应复用 XeFG 的唯一 context（截获 `xellD3D12CreateContext`）或切回 swapchain API，收益主要在消费端节拍而非 Present→flip。
- **库呈现 XeLL 挂接已完成**（`xess_fg_backend_win.cpp`），无需改动。
- **低负载下 UE5 呈跨帧管线**：`SIM_START(N+1)` 出现在 `PRESENT(N)` 之前，且 `PRESENT` 落在渲染线程；因此 tag 的帧归属必须用 `present_trace` 匹配（tag→下一个 PresentStart），不能按 SIM_START 时间段划分（否则 `tag−SIM_END` 出现负值）。
- **2077 的 Present 形态**：单 swapchain，`Present(0, ALLOW_TEARING)`（sync=0 flags=0x200）；复现台 harness 是 `Present(1,0)/(0,0)` flags=0。
- **lim_trace 低负载 wait_act_us=0**：30fps 实际由游戏内限帧把住（用户设置了内置 30fps 上限）；producer 的 Sleep 网格等待几乎为 0。高负载时保存的 lim 数据仍可作为 A/B 参考。

### 1.4 本轮新增的延迟指标/工具（已落地）

1. `cap_fid` 贯穿：`pacing_trace.csv` / `flip_trace.csv` 末列新增 `cap_fid`（本批颜色的 marker frame_id，可与 `wgc_trace.csv.frame_id` join）；`[lat] real_at_present` 改用 present 前快照 `lat_fid0/lat_qpc_ms0` 修复竞态。
2. `present_trace.csv` 每行新增 `sync=.. flags=.. sc=%p`（确认单 swapchain / Present 参数）。
3. `reflex_hook_win.cpp` 主动 GetLatency 轮询 + 诊断（`MGPU_REFLEX_GETLAT` 默认 **0**，已确认无效，留作 opt-in）。
4. `tools/perf/win/analyze_latency_ledger.py`（同步到 `E:\mgpu_trackb_test\bench\perf\`）：解析 GetLatency（若有）、TRIGGER_FLASH→PRESENT_END、WGC pickup−sysrel、cap_fid join 的 pickup→realPresent。
5. 文档：`70` §16（16.1–16.9）记录全部验证过程与数字。

### 1.5 当前部署/日志状态（2026-12-22 19:27）

- 源码：本地 `mgpu_xessmfg/`（含本轮修改）与构建副本 `E:\mgpu_trackb_test\src\` 已同步。
- 二进制：`bin\mgpu_vrr_host.exe`（19:03，带 cap_fid）、`bin\fakerFG.dll`（19:26，Present sc/sync/flags + GetLatency 默认关）、`bin\xess_mfg_producer.dll`（19:01）；2077 与 PBZ 的 `dxgi/fakerFG/nvngx_dlssg/xess_mfg_producer` 已同步；备份 `*.lat3/.lat4/.lat5`、`mgpu_shim.ini.lat3/.lat4/.lat5`。
- 2077 `mgpu_shim.ini` trace 路径：`logs\lat5\2077\`（`MGPU_REFLEX_LOG/PCL/LIM/PROD_EVENTS/PRESENT_TRACE`）。
- 脚本：`cons_2077_lat3/4/5.bat`；`bench\perf\cons_lib_replay.bat` + `run_lib_replay_win.py`（库呈现回放）；`run_wgcver_harness*.bat`。
- 日志归档：`logs\lat3_a`、`logs\lat4_a`、`logs\lat5`（lat5 消费端文件已被低负载第二轮覆盖；`2077/` 内 producer trace 含高+低两段）。

---

## 2. 已确认的优化方向与目标

按实测拆解，剩余可动的两块（口径 A：输入→gen0 flip）：

1. **消费端等批网格 20.8ms（低负载；高负载 ~14ms）**：颜色+MV/Depth 已就绪却等到下一 120Hz 批网格才开始 prep/Execute/Present。
   → 方案 A：**颜色就绪即异步 prep+Execute，呈现线程只按 120Hz vblank “go” 门控**。预期省 10–20ms（低负载）/ 8–12ms（高负载）。
2. **Present→flip ~30ms（≈3.5–4 vblank）**：own presenter 用 `Present(1,0)` + `SetMaximumFrameLatency(3)` + 软件 floor；链上虽带 `FRAME_LATENCY_WAITABLE_OBJECT` flag 但 own presenter 从未 `WaitForSingleObjectEx`。
   → 方案 B：**真正使用 waitable 门控 + 浅在飞帧**（需先解决跨线程同队列/parity hazard，见 §3.2），预期再省 8–17ms。
3. （可选，后做）**方案 C**：颜色改回 producer stream/raw（仅真实帧 30fps×33MB≈1GB/s），绕开 WGC/DWM ~11ms；需 A/B 验证消费卡可承受。

**目标**：口径 A（SimStart→gen0 flip）从 ~105ms 降到 ~70–85ms；口径 B 相应降 ~20–35ms；保持 120Hz 输出、pair2 100%、无闪烁/鬼影/重复帧。

---

## 3. 方案 A（下一对话实现）：消费端异步 prep/exec + 120Hz go 门控

### 3.1 现状耦合点（代码事实）

- `own_presenter_win.cpp`：
  - host 主循环每批调 `own_presenter_present(own, chain, bbs, bufs, realIdx, allow_tearing)`；
  - A 段（`own_presenter_copy_real`）与 B 段（`own_presenter_execute`）默认都在 host/prepare 阶段或 presenter 内**围绕批边界**执行；
  - **只有一个批在飞**：`outs[2]`（2 parity）+ `realTex[4]`，`kExec[2]`/`lastResultP[2]`/`lastExec` 按 parity；
  - `MGPU_OWN_EXEC_WORKER=1` 已能把 B 段搬到 worker，但 `host_run_win.cpp:224` 强制 `pf depth=1`、关棘轮；`host_pipeline_win.cpp:1179` 在 A 后直接调 `stage_record_own`；深度限制来自 outs 只有 2 个 parity；
  - `own_presenter_win.cpp:2440+` 的 present 循环：software floor（`MGPU_OWN_PACE=0` 时跳过）+ `Present(p->presentSync, 0)`，每帧写 `flip_trace`（已带 `cap_fid`）。
- `host_present_win.cpp`：
  - `stage_present` 调 `own_presenter_set_cap_fid` / `own_presenter_present`；host loop 由 `MGPU_HOST_FG_K` / CeilingSelector 决定 k 与批网格（`h.frame`/pacer）；
  - `pacing_trace` 每批一行（`t_us..present_end_us, fs_*, flags, cap_fid`）。
- `host_pipeline_win.cpp`：`stage_prepare` 做 A 段（`own_presenter_copy_real`/`copy_hudless`）；`pf_q` depth（`MGPU_PF_DEPTH`，默认 1）与 `MGPU_PF_THREAD`。
- `host_ctx.h`：`own_presenter*` 指针、`cap_fid/cap_qpc_ms`、`bufl…`、`pool/fence`、`MGPU_OWN_*` 开关读取（`own_exec_worker_on()` 等）。
- 链/窗口：`host_window_win.cpp` / `host_init_win.cpp` 创建 swapchain（`FRAME_LATENCY_WAITABLE_OBJECT` flag 在 `MGPU_HOST_WAITABLE=1` 时已带；`h.vblank_waitable = h.swap3->GetFrameLatencyWaitableObject()` 在 host_init:930 已取到句柄，但 own presenter 没用它）。
- `consumer_main_win.cpp` 是旧 consumer 路径（v1/v2/v3），`mgpu_vrr_host.exe` 走 host_*.cpp。

### 3.2 必须避免的历史坑（lat2/lat2b 教训，doc70 §15）

- `MAXLAT=1` 省 ~3ms 但出现**闪烁/鬼影**：exec(N+1) 与 present(N) 跨线程提交到**同一条 D3D12 队列**，`outs[2]` 只有 2 parity、`realTex` 拷贝缺显式 fence/barrier；队列余量消失后读到旧内容/状态不一致。→ 新设计必须：
  - **输出环深度 ≥ k+2**（建议 N=6 或 8 个 slot，每 slot 独立资源 + fence；或按粗粒度 batch ring：每批有自己的 outs 槽集合）；
  - **每条输出帧 copy/Present 前等该批的执行 fence**（GPU 侧），**所有跨线程提交都经同一条有序提交线程**或用 fence 严格排序；
  - `realTex/hudTex`（previous/current 真帧）也要按 depth≥2 的环 + fence，不允许 worker 重写 presenter 还在读的槽。
- `MGPU_OWN_EXEC_WORKER` 当前只支持 pf depth 1（parity 2）；新方案要解除该限制时，先扩环再放开。
- 1X/real-only 路径：`own_presenter_present` 里 `real_only_now` 时不做 B 段、不 Signal `h.fence`，host 补 Signal（`host_present_win.cpp:1537-1542`）——拆线程后要保留等价逻辑。
- k 切换（`set_k`）与冷重建/尺寸变化（layout epoch、`own_recreate`）：异步后在飞批可能用旧 k/旧资源；需按批记录 `k`（现有 `kExec[parity]` 思路扩展为每批），切换时 drain/或等旧批完成。
- 顺序：**批内 gen0..gen(k−1) → real 最后**（时间顺序）；`flip_trace` 的 `frame_in_batch/is_real/cap_fid` 必须保持，便于 `analyze_flip_trace.py` 与 `pickup→gen0 flip` 统计。
- `MGPU_OWN_UI_MODE=1`（NONE）默认；HUDless 关闭时 `own_presenter_wants_hudless()` 应为 false；不要误开 UI patch。

### 3.3 目标结构（建议命名 `MGPU_OWN_ASYNC=1`，默认关，A/B）

```text
[host/worker 线程]                       [render/exec 线程]                    [present 线程]
WGC pickup + MV/DP pair ready ──push──▶  BatchJob{cap_fid, seq, k, slots}
                                          ├─ A: copy/convert colour→realSlot
                                          ├─ B: XeFG Execute → outs[batch]（k−1张）
                                          └─ fence 完成 → readyQueue
                                                                               120Hz vblank 网格:
                                                                               等 waitable（可选，Phase B）
                                                                               pop ready batch；无则等 fence
                                                                               frame0..k−1: copy→backbuf + Present
                                                                               写 flip_trace/pacing_trace
```

要点：

1. **触发条件**：`wgc pickup + ring.pair 成功`（与现 host loop 的“pickup/配对”一致）后立即入 `BatchJob`，**不再等批网格相位**（不需要 33ms tick 对齐才开始 exec）。`MGPU_OWN_ASYNC` 模式的 host loop 仍负责 k 决策/超时/统计，但 prep/exec 触发改为事件驱动。
2. **资源环**：`OwnBatchRing`：N=4–6 个批槽；每槽含 `real` 真帧、`hud`、`outs[k−1]`、`fence`；槽生命周期 = 分配 → A/B 完成（fence）→ present 全部帧完成（fence/ack）→ 归还。A/B 期间 previous 真帧可指向上一槽的 real（保持时间序）。
3. **提交/同步**：exec 线程与 present 线程**不要并发向同一 queue 提交**；推荐全部提交走同一个 `D3D12CommandQueue` 但按需 `Wait(fence)` 排序；或 exec 用单独 queue（COPY/COMPUTE/DIRECT）并用 fence 让 present queue Wait。最稳妥：exec/present 共用一条 DIRECT queue，但由 present 线程统一 Execute（worker 只准备参数/命令列表）→ 与现状一致无跨线程 hazard；若要并行，必须每槽 fence + queue Wait。
4. **present 门控**：present 线程按 120Hz vblank（先用现有软件 grid/`Present(1,0)` 阻塞，Phase B 换 waitable）逐帧取 ready 批的 `gen0..real`；若批未 ready 等其 fence（记录 starve）。保持批内 8.333ms 间距与 `real` 最后。
5. **相位**：异步后批起点不再固定为 tick 相位——按“ready 后的下一个 120Hz 槽”开始；需确认与显示 vblank 的锚定（`flip_trace` `pres_iv`/`fs_refresh` 检查）。若出现相位漂移，保留 `MGPU_OWN_PACE=1` 软件 vblank 网格锚点。
6. **默认与 A/B**：`MGPU_OWN_ASYNC=1` 才启用；默认保持现路径，先复现台矩阵（harness：`colour_wgc_ds_marker_loop` / 30fps+120Hz、低负载 & 重负载），再 2077 `cons_2077_lat5.bat` + `analyze_flip_trace.py` + `analyze_latency_ledger.py`。

### 3.4 具体改动清单（建议）

| 文件 | 改动 |
|---|---|
| `include/mgpu/runtime/host_ctx.h` | 新增 `own_async_on()`（env `MGPU_OWN_ASYNC`）、`OwnBatchRing` 状态字段（或独立头 `include/mgpu/runtime/own_batch_ring.h` 纯结构，便于单测） |
| `src/runtime/own_presenter_win.cpp/.h` | 批槽环/多资源分配（outs/realTex 按槽）；`own_presenter_submit_batch(...)` 异步入口（record A+B + Signal fence）；`own_presenter_present_ready_batch(...)` present 侧逐帧 copy+Present（按槽 fence 等待）；`kExec` 改为按批；`flip_trace` 增加 `batch_ready_us`/`present_gate_wait_us`（可选） |
| `src/runtime/host_pipeline_win.cpp` | `stage_prepare` 在 own_async 下把 A/B 提交进环（可保留 worker 线程），不再用 `pf_q` depth 1 限制；配对成功即触发 |
| `src/runtime/host_present_win.cpp` | `stage_present` 在 own_async 下改为“取已 ready 批→present”；`pacing_trace` 字段：`ready_us`, `present_gate_us`, `pickup→gen0`（可从 cap_fid join 离线算，不必加列）；host loop 统计维持 pair2/starve/drainfail |
| `src/runtime/host_run_win.cpp` | own_async 下不再强制 pf depth=1/关棘轮（或仅 warning） |
| `include/mgpu/runtime/trace_sink.h` | 如新增列，更新 `host_pacing_trace`/`flip_trace` 表头 |
| `tools/perf/win/analyze_latency_ledger.py` | 增加 `pickup→gen0 PresentStart/flip`、`gen0→real` 输出（本轮已用手算，可合入脚本） |

**建议新增观测列**（可选）：`flip_trace.cs_ready_us`（批 ready 时刻）、`pacing_trace.ready2present_ms`、`pacing_trace.gate_wait_ms`；这样能直接验证是否消除 20.8ms 等待。

### 3.5 验收判据（建议）

复现台（harness 30Hz、WGC、k=4、低/重负载各一轮）：
1. `pair2 strict ≥99.8%`、`starve/drainfail/pairmiss=0`、out≈120、rpp≈1.00；
2. `analyze_flip_trace`：dPres/dRefr ratio ≥0.995（不劣化，理想 ≥0.999），无 `frame_in_batch` 违例；
3. `pickup→gen0 PresentStart` 从 ~20.8ms 降到 ≤5ms（低负载）；`pickup→gen0 flip` 50.6→≤35ms；
4. 画面人工确认无闪烁/鬼影/重复帧（重点 MAXLAT/环深度）；`flip_trace` 每批 0..k−1 连续、real 最后；
5. 2077：同场景 A/B `real_at_present`、`pickup→gen0`、`analyze_flip_trace`；`TRIGGER_FLASH→PRESENT_END` 不劣化。

---

## 4. 方案 B（随后）：Present 侧真正用 waitable / 浅在飞帧

- 目前 `h.vblank_waitable` 已从 `IDXGISwapChain2::GetFrameLatencyWaitableObject()` 拿到，但 own presenter 从未等待；`MGPU_OWN_MAXLAT=3` + `Present(1,0)` 导致每帧 Present→flip ~30ms（p10 28/p90 30.7）。
- 步骤：
  1. 在 own presenter 每帧 copy→backbuffer 前 `WaitForSingleObjectEx(waitable, ...)`；试 `SetMaximumFrameLatency(2→1)` + `Present(0,0)` 或 tearing（chain 已有 waitable flag；注意 cons_2077 的 chain 是否允许 tearing）。
  2. 与方案 A 的槽环/fence 配合（先把跨线程/同队列 hazard 消掉），否则会重现 lat2b 闪烁。
  3. 指标：`present→flip` p50 从 ~30ms 降到 1–2 vblank（8–17ms）；`pres_iv` 无 16.7ms gap；画面无闪烁。失败回退 `MGPU_OWN_MAXLAT=3`、`Present(1,0)`。

---

## 5. 方案 C（可选，最后）：stream/raw 颜色 A/B

- 动机：绕开 WGC/DWM ~11ms（低负载）/ 高负载 GPU 尾之后仍早送；渲染卡在限帧等待时 GPU 空闲（低负载 8.5/33ms busy）可做跨卡传输。
- 现成开关：`MGPU_COLOUR_PROTO=stream` + `MGPU_COLOUR_IMPL=raw`（见 `run_scenarios_win.py` 的 `colour_ds_raw_loop`）；只传真实帧 30fps（33MB/帧 ≈1GB/s），不是 120Hz×k。
- 需测：消费卡（AMD RX 6750 GRE，exec ~20ms）是否能承受额外 4K 拷贝/带宽；`pickup→gen0 PresentStart` 是否再降；画面无异常。
- 若 A 已把等待压到 ≤5ms，C 的边际收益变小（主要剩 GPU 尾后的 ~11ms），放最后再评估。

---

## 6. 已知约束/注意事项（实现时勿踩）

- `MGPU_OWN_EXEC_WORKER` 默认关、当前只在 pf depth=1/2 parity 下安全；改环前不要直接打开。
- `MGPU_OWN_MAXLAT=1`（lat2b）会闪烁/鬼影：跨线程同队列+2 parity+无 fence 所致；方案 B 必须先在方案 A 的环/fence 基础上做。
- `MGPU_OWN_XELL=1` 默认关（第二 XeLL context 会 Execute -4）；`MGPU_REFLEX_GETLAT` 默认关（双重补帧下 GetLatency 空报告）。
- `MGPU_LIM_WAIT_PHASE=reflex` 保持默认（Step 1 收益）；`MGPU_K_CEIL_GPU_SAFETY` 默认 1.25；`MGPU_K_CEIL_PROBE`/`MGPU_OWN_MAXLAT=1` 仅实验。
- 低负载下 30fps 由游戏内限帧把住，`lim_trace.wait_act_us=0`；不要误以为 producer 在等。
- tag 帧归属：低负载 UE5 跨帧管线，必须用 `present_trace` 的下一个 Present 匹配（不要按 SIM_START 分段）。
- WGC 颜色来源：高负载 `PresentEnd→sysrel` 含 GPU 尾段（gpu_busy 19.4ms）；用低负载基线（11.4ms）判断 WGC 本身是否异常。
- 消费端窗口在 2077 是 4K TOPMOST 全屏覆盖；harness 是右侧 1800x1000（`cons_base.bat`）。改呈现路径后注意 WGC 遮挡不敏感（已测过）。
- 构建/部署：本地 `mgpu_xessmfg/` → 同步改动文件到 `E:\mgpu_trackb_test\src\` → `_build_vrrhost.bat`（输出 `build\Release\mgpu_vrr_host.exe`，需手动 copy 到 `bin\`，备份 `.latN`）→ `_build_shim.bat`（fakerFG/producer，自动 copy bin+2077；PBZ 需手动 copy）→ 改 2077/PBZ `mgpu_shim.ini`（或 env）；重启游戏。现有备份后缀：`.step0/.step1/.step1b/.step1c/.lat1/.lat2/.lat3/.wgcverN`。

---

## 7. 下一对话 kickoff（直接复制第一条消息）

> 读 `mgpu_xessmfg/docs/rewrite/71_DUALGPU_LATENCY_ROUND_SUMMARY_AND_ASYNC_PRESENT_PLAN.md` §3，开始实现**方案 A（`MGPU_OWN_ASYNC=1` 消费端异步 prep/exec + 120Hz go 门控呈现）**：先做资源环/多槽 fence 与异步提交，再把 present 改为 ready 批门控；默认关，保持现路径可回退；在 harness 30Hz（低/重负载）与 2077 上按 §3.5 验收（pair2/starve/flips ratio/pickup→gen0 PresentStart/flip、画面无闪烁鬼影）。完成后更新 `71` 文档与 `70` §16 记录数据。

---

## 8. 方案 A 落地记录（2026-12-22 实现，默认关）

### 8.1 开关与默认

- `MGPU_OWN_ASYNC=1` 启用（默认 **0 = 现路径**，可回退）；`MGPU_OWN_ASYNC_SLOTS=3..6`（默认 **4**）。
- 前提：`MGPU_PRESENT_OWNER=ours` + `MGPU_OWN_COPY_Q=1`（默认）；COPY 队列不可用时 `host_init_chain`
  在 create 前把 `MGPU_OWN_ASYNC` 置 0 回退 legacy（防止 async 环已建而 legacy 用空 `outs[2]` 越界）。
- **不改交接深度**：`MGPU_PF_DEPTH` 保持原语义；async 下**默认关棘轮**（`MGPU_PF_RATCHET=1` 才开，见 §9.1）。
- async 下跳过 prewarm（`MGPU_K_CEIL_PREWARM_MS`）；不兼容 `MGPU_OWN_EXEC_WORKER`（走 async 分支）。
- layout 变化：默认 `MGPU_RESTART_ON_LAYOUT` 仍退出码 42；关闭时 async 只做 history reset（不销毁 presenter）。

### 8.2 代码改动（本地 `mgpu_xessmfg/`，已同步 `E:\mgpu_trackb_test\src\`）

| 文件 | 改动 |
|---|---|
| `include/mgpu/runtime/own_presenter_win.h` | 新增 async API：`async_on/slots/acquire/copy_*_cq/copy_*/reset_slot_lists/execute/set_copy_fv/set_fid/mark_1x/cancel/submit/present_slot` |
| `src/runtime/own_presenter_win.cpp` | ① create：`MGPU_OWN_ASYNC=1` 建 `aSlots`（每槽 real/hud/outs+DIRECT alloc/list；legacy outs[2]/realTex[4]/hudTex[4] 不再分配）。② `own_presenter_execute` → `own_execute_impl(slotMode)`（槽位资源/结果 vs legacy parity）。③ 槽管理：`acquire`（等 releaseFv 完成）/`submit`（fvMu 内 ExecuteCommandLists+`++fv`+Signal p->fence，写 execFv/readyUs）/`cancel`/`mark_1x`。④ `own_presenter_present` → `own_present_batch(slotMode)`：async 首帧 `queue->Wait(execFv)`、批末 fvMu 内 Signal releaseFv 并清 inUse；`flip_trace` 追加 `t_pcall_us`（Present 调用前）与 `cs_ready_us`（槽 submit 时刻）。⑤ `wait_idle` 覆盖槽 fence。 |
| `src/runtime/host_present_win.cpp` | ① `stage_record_own` 的 B 段拆出 `own_record_b(lc, sl, slotMode, slot)`（legacy 原样；async 在 worker 用槽位 list/资源，1X 也提交 fence 点并 mark_1x）。② 新增 `stage_record_own_async`：acquire → A（COPY 队列 sink/hud→槽位，等 prep_val）→ B → `sl.own_slot/own_real/submitted`；失败 `sl.own_drop`。③ `stage_present`：`own_drop` → ack+skip；`sl.own_slot>=0` 走 `present_slot`（presenter 不再 Execute）；async 跳过 prewarm。 |
| `src/runtime/host_pipeline_win.cpp` | `stage_prepare` own 块：`own_async_ready(h)` → `stage_record_own_async`；否则 legacy（A → 可选 EXEC_WORKER）。 |
| `src/runtime/host_run_win.cpp` | async 默认关棘轮、不改 `MGPU_PF_DEPTH`；打印交接深度/棘轮。 |
| `src/runtime/host_init_win.cpp` | create 前 COPY 队列检查 → 不可用则 `MGPU_OWN_ASYNC=0`。 |
| `include/mgpu/runtime/host_ctx.h` | `PrepSlot.own_slot/own_drop`；`own_async_on()/own_async_ready(h)`；`stage_record_own_async` 声明。 |
| `include/mgpu/runtime/trace_sink.h` | `flip_trace` 表头追加 `t_pcall_us,cs_ready_us`（旧列不变）。 |
| `tools/perf/win/analyze_latency_ledger.py`（已同步 `bench\perf\`） | 新增 pickup→gen0 PresentStart(t_pcall_us)/flip、gen0→real、pickup→batch ready(cs_ready_us)、ready→gen0 PresentStart。 |

### 8.3 同步纪律（消掉 lat2b 闪烁/鬼影）

- 槽复用前 `acquire` 必须等 `releaseFv` 完成（GPU 已读完旧内容）；4 槽环覆盖 depth≤3。
- worker B 提交与 presenter 每帧 copy 共用同一条 DIRECT queue/同一 `p->fence`：`{ExecuteCommandLists + ++fv + Signal}` 全在 `OwnPresenter::fvMu` 内（fence 值顺序 = 提交顺序）。
- async 首帧 copy 前 `queue->Wait(execFv)`（GPU 侧）；批末（k 帧 Present 调用完）才 Signal `releaseFv` 并放回槽。

### 8.4 复现台脚本/部署

- 新增 `E:\mgpu_trackb_test\run_harness_one.bat`（env 可参数化短跑）、`run_async_harness_smoke.bat`、`run_ab3.bat` / `run_ab3b.bat`、`cons_2077_lat6.bat`（async 真机：logs\lat6 + WGC/FLIP/PACING trace + `MGPU_OWN_ASYNC=1` + `MGPU_PF_DEPTH=1`）。
- 二进制：`bin\mgpu_vrr_host.exe`（20:11 构建，含 async）；旧版备份 `bin\mgpu_vrr_host.exe.lat5b`。

---

## 9. 复现台 A/B 结果（2026-12-22，fr_harness 30Hz + 120Hz，PF_THREAD=1，12s）

脚本 `run_harness_one.bat`（`MGPU_FLIP_TRACE/PACING_TRACE/WGC_TRACE=1`、`HARNESS_HZ=30`、`MGPU_HARNESS_NODATA=1`，k=4）；
指标来自 `analyze_flip_trace.py` + cap_fid join（wgc pickup / flip_trace gen0）。

### 9.1 ★关键发现：交接深度/棘轮是**正交旋钮**，深队列直接换延迟

| 配置 | 目录 | analyze_flip_trace | pickup→gen0 PresentStart p50 | pickup→gen0 flip p50 | sysrel→gen0 flip p50 | sysrel→real flip p50 |
|---|---|---|---|---|---|---|
| legacy，depth1，棘轮关 | `logs\h_legacy_d1_nr` | PASS ratio 0.9985 badseq 0 | **3.2ms** | 3.8ms | −2.9ms（基线偏移） | 22.1ms |
| async，depth1，棘轮关 | `logs\h_async_d1_nr` | PASS ratio 0.9954 badseq 0 | **2.8ms** | 3.5ms | −3.2ms | 21.8ms |
| async，depth1，棘轮关（默认开关） | `logs\h_async_default` | PASS ratio 0.9924（启动期 2 次 gap，稳态无） | 6.7ms | 7.3ms | 3.4ms | 28.5ms |
| async，depth2，棘轮开/关 | `logs\h_async_d2`、`logs\async_harness_smoke` | PASS ratio 0.9985 / 1.0000 | 25–31ms / 61.7ms | 26ms / 62ms | +19~27ms / +55ms | 44.6–52.8ms / 80.6ms |

- **depth1 + 棘轮关**：async 与 legacy 延迟同量级（2.8 vs 3.2ms），pair2 100%、starve/drainfail/pairmiss=0、稳态 120Hz 无违例；
  async 观测到 `pickup→batch ready p50 0.64ms`、`ready→gen0 PresentStart p50 6.04ms (p10 0.65)`（后者 = floor 1/C 网格等待）。
- **depth≥2 / 棘轮自动升档**：worker 确实更早 pickup+Execute（pickup→ready 仍 0.7ms），但 FIFO 交接 + 生产端 credit 余量
  让显示相位整体**晚约 1 个输入周期**（实测 pickup→gen0 +16~60ms、sysrel→gen0 +22~55ms）。⇒ 与"省 10–20ms"的预期相反；
  **async 默认不应加深交接**，已在 `host_run` 默认关棘轮、保持 `MGPU_PF_DEPTH`。
- 尚未验证的假设：2077 低负载的 `pickup→gen0 ~20.8ms` 中 `pickup` 是 `MGPU_WGC_LANE=1` 的 lane 到达（早于 worker drain），
  口径与 harness（无 lane 时 pickup≈worker drain）不同；比较前先看 `analyze_latency_ledger.py` 输出的 `pickup-sysrel`。
- 画面：复现台只验证 trace/节奏（120Hz 连续、批内 0..k-1 连续、real 最后、badseq=0）；**未做人工画面确认**，需在 2077 确认无闪烁鬼影。

### 9.2 2077 真机（待执行）

- 同场景先跑 `cons_2077_lat5.bat`（legacy）再跑 `cons_2077_lat6.bat`（async），对比：
  `python bench\perf\analyze_flip_trace.py logs lat5 lat6`、`python bench\perf\analyze_latency_ledger.py logs\lat5` / `logs\lat6`；
  重点：`pickup→gen0 PresentStart/flip`、`real_at_present`、`TRIGGER_FLASH→PRESENT_END`、画面。
- 深度 A/B：`set MGPU_PF_DEPTH=2`（预期更差，仅确认机制）。

### 9.3 2077 真机首跑（lat5b vs lat6，20:43/20:44）：发现并修复 async「重复帧」

- 现象：lat5b（legacy）插帧正常；lat6（async）画面是**重复帧**（没有真正插值）。
- 数据定位（`logs\lat6\game2077_consumer.log`）：`Execute ok=1200 fail=0`、`flip_trace` 仍 k=4/0..3（gen 帧在呈），
  但 `[own] exec ptrs:` 每批都是 `real=..AA20 prevReal=..AA20 rs=0 prevRs=0` —— **previous real == current real**；
  lat5b 是 `real=..A170 prevReal=..B780 rs=0 prevRs=3`（轮转）。
- 根因：`own_presenter_async_acquire()` 每批从槽 0 线性扫描；depth1 下上一槽 releaseFv 很快完成 ⇒ 永远拿到 slot 0。
  于是 XeFG 的 previous/current 指向同一张 realTex（等价整帧 self-pair）⇒ 生成帧=真帧拷贝 ⇒ 重复帧。
- 修复（`own_presenter_win.cpp`）：acquire 改为**轮转游标** `asyncNextSlot`，并跳过 `asyncLastExec`（最近一次 submit 的槽）
  （由 `own_presenter_async_submit` 更新）；上一批 real 槽不可能被下一批当 current 覆盖。
  复现台复测：`exec ptrs: rs=0 prevRs=3`（与 legacy 同形），120Hz/pair2 100% 不变。
- 待办：2077 重跑 `cons_2077_lat6.bat`（lat5b 基线已存档 `logs\lat5b`），对比 lat5b vs lat6 的 ledger/flip 指标与画面。

### 9.4 2077 真机复测（修复后：lat5b legacy vs lat6 async，20:43–20:51）

- 画面：用户确认 lat5b 正常插帧；lat6 修复后**正常插值**（`exec ptrs: rs=0 prevRs=3` 与 legacy 同形）。
- 健康度：lat6 `out_meas=119.8–120.0 / flip=120Hz / rpp=1.00`，`starve/drainfail/pairmiss=0`，
  marker 100%；`pair2 strict` 两轮都偶发 gap=1（96–100%，真机输入抖动所致，两边相同）。
- `analyze_flip_trace`：两轮都因真机 k 切换/抖动未过严格 PASS，但 lat6 不劣于 lat5b：
  lat5b ratio 0.9927 lost_win_max=6 / lat6 ratio **0.9945** lost_win_max=**4**（均 badseq=0）。
- cap_fid join（全段）：`pickup→gen0 PresentStart` lat5b 6.75 vs lat6 **6.56ms**；`pickup→gen0 flip` 7.65 vs 7.79；
  `pickup→real flip` 32.44 vs **32.34**；`gen0→real` 24.39 两边相同。
  k=4 稳态窗口：`pickup→real` 32.50 vs 32.41（−0.09ms）；`sysrel→real` 40.03 vs 41.93（差来自 WGC pickup-sysrel 6.34 vs 7.40ms，非消费端路径）。
- async 新增观测：`pickup→batch ready` p50 0.73ms；`ready→gen0 PresentStart` p50 5.83ms (p90 6.25) ——
  说明剩余 ~6ms 是 **floor 的 1/C 网格等待**，不是 prep/Execute 等待；depth1 下方案 A 已无压缩空间（加深交接=加延迟，见 §9.1）。
- 结论：方案 A 在 depth1/ratchet-off 下与 legacy **性能持平、不劣化**，但**未带来额外延迟收益**（2077 低负载 pickup→gen0 本来就只有 ~6.6ms，不是 20.8ms 量级）；
  下一个收益点仍是 `Present→flip`（gen0→real 24.4ms / real Present→flip ~30ms）与 WGC/DWM ~11ms ⇒ 方案 B / C。
- 注：lat5b 的 producer-side trace（logs\lat57）在两次运行间被覆盖，lat5b7 里实际是第一次坏 lat6 的 producer 数据，
  TRIGGER_FLASH 对比暂不可用；lat67 是正确数据（20:50–20:51）。
- 教训：复现台当时只核对了 flip_trace 结构（k/帧序/120Hz），没做**内容级**校验（生成帧≠真帧），所以重复帧没被发现；
  后续应把 async 的 DiagReadback（或像素差分）也接上，作为自动验收项。

- 消费卡开销（pacing_trace.exec_ms = XeFG Execute GPU 时间）：另见 §9.5。

### 9.5 消费卡开销对比（lat5b vs lat6）

同一轮 `pacing_trace.csv.exec_ms`（每批 XeFG Execute GPU 时间）：

| 项 | lat5b | lat6 | 差 |
|---|---|---|---|
| k=4 exec p50 | 24.42ms | **24.18ms** | −0.24 |
| k=4 exec p90 | 27.02ms | **25.28ms** | −1.74 |
| k=4 exec p99 | 29.69ms | 28.97ms | −0.72 |
| k=4 >26ms 占比 | 14.1% | **6.7%** | 约减半 |
| k=4 >28ms 占比 | 5.8% | **3.1%** | 约减半 |
| present_ms(k=4) p50/p90 | 31.80 / 32.01 | 31.61 / 31.98 | ≈持平 |

- 结论：async 下消费卡 GPU 开销**略低、尾延迟更明显下降**（k=4 p90 −1.7ms、>26ms 尾减半）。
  可能原因：① 4 槽输出/真帧轮转（vs legacy 2-parity `outs[2]`）⇒ 同一输出纹理复用间隔更长，减少与在飞 copy 的资源竞争/序列化；
  ② Execute 记录+提交搬到 worker（自己的槽位 list，提前于 presenter 的 copy/Present 网格），队列更平顺。
- 注：k=3 两轮 exec 差更大（17.6 vs 14.4）但来自不同场景/时段（lat5b 早期 40fps 段），不作结论；k=5 仅 lat6 偶发 64 批。

---

## 10. 下一步

1. 2077 低/高负载 lat5 vs lat6 实测（§9.2）；若 pickup→gen0 仍大，先确认 pickup 口径（lane 到达 vs worker drain），再决定是否转方案 B/C。
2. 画面人工确认（async 重点：闪烁/鬼影/重复帧）。
3. 方案 B（`Present→flip` ~30ms → 1–2 vblank）。

---

## 11. 方案 B 落地（waitable 门控 + 浅在飞帧，2026-12-22 晚）

### 11.1 实现（默认关，A/B）

- `own_presenter_win.cpp` 新增（均需 `MGPU_OWN_WAITABLE=1` 且链带 `FRAME_LATENCY_WAITABLE_OBJECT`，即 `MGPU_HOST_WAITABLE=1`）：
  - create：`GetFrameLatencyWaitableObject()` 存 handle，`MGPU_OWN_WAITABLE`/`MGPU_OWN_WAITABLE_TIMEOUT_MS`(默认100)/`MGPU_OWN_WAITABLE_PRESENT0`；destroy CloseHandle。
  - 每帧取后缓冲前 `WaitForSingleObjectEx(waitable, timeout)`；统计写入 `[own] pacer ... | waitable n=.. avg=.. max=.. to=..`。
  - `MGPU_OWN_WAITABLE_PRESENT0=1`（或直接 `MGPU_OWN_PRESENT_SYNC=0`）：`Present(0,0)`；此时 floor(1/C) 仍生效（`floor_on && (presentSync!=0 || waitableGate)`）；batch-cap 在 waitable 模式下不启用。
  - 可选 `MGPU_OWN_PACE=1` 时 Present(0,0)+waitable 也走软件 vblank 网格（默认 cons 为 0；实测网格+Present0 会丢格，不推荐）。
- 复现台矩阵（真实数据集 v18_raw，30Hz→120Hz，k=4，async）：

| 配置 | out/flip | rpp | in-flight 帧数 | wait avg | 备注 |
|---|---|---|---|---|---|
| 基线 async，MAXLAT=3，Present(1,0) | 120.0 / 120 | 1.00 | **4–5** | — | Present→flip ≈ 33–38ms |
| waitable，MAXLAT=3，Present(1,0) | 117.0 / 120 | 1.02 | 3 | 7.4ms | GPU Execute 堵在浅队列里，略掉速 |
| waitable，MAXLAT=2/1，Present(1,0) | 91 / 73 | 1.32/1.63 | 2 / 1 | 9.4/11.9ms | **严重掉速**（同队列 Execute 24ms 挡住 copy） |
| **waitable，MAXLAT=5，Present(0,0)** | **120.0 / 120** | **1.00** | **2** | 0.07ms | 推荐；Present→flip 估 ≈13–20ms（省 ~14–25ms） |
| waitable，MAXLAT=4，Present(0,0) | 120.0 / 120 | 1.00 | 2 | 0.36ms | 同量级，偶发更多掉格 |
| waitable，MAXLAT=4/5，Present(0,0)+PACE=1（软件网格） | 115/118 | 1.06/1.00 | 2 | 0.2/0.01ms | 网格与 sync0 冲突，丢格更多（不推荐） |
| legacy + waitable MAXLAT=5 + Present(0,0) | 116.8 / 119.7 | 1.02 | 2 | 0.04ms | 也可用，略差于 async |

- in-flight 帧数口径：`flip_trace` 里 `i+1 − fs_present` 的稳态众数（= Present 已提交但 DWM 尚未翻转的帧数）；Present→flip ≈ 该值 × 8.33ms（+相位修正）。
- 关键结论：**只靠 waitable+小 MAXLAT 会掉速**（GPU Execute 24ms 与呈现 copy 同队列，浅队列吸收不了）；
  真正有效的是 **Present(0,0) + waitable 安全门 + floor 1/C 网格**：队列自限深到 2 帧、仍保持 120Hz / rpp 1.00。
- 剩余小问题：Present(0,0) 下偶发丢 vblank（analyze_flip_trace ratio ~0.98–0.99，与基线噪声同量级但略高）；
  2077 真机需确认画面无抖动/撕裂/重复，并用 `fs_present` 口径复测 in-flight。

### 11.2 2077 真机脚本

- `cons_2077_lat7.bat`：async + `MGPU_OWN_WAITABLE=1` + `MAXLAT=5` + `PRESENT_SYNC=0` + `MGPU_OWN_PACE=0`，logs\lat7，60s。
- `cons_2077_lat7b.bat`：同 lat7 但 `MAXLAT=4`。

### 11.3 2077 真机第一轮（lat7/lat7b，21:14/21:15）——脚本陷阱：实际跑的是 Present(1,0)+waitable

- 现象：lat7 画面正常；lat7b 画面不连贯 + 轻微闪烁。
- 根因（脚本）：`cons_2077.bat` 里 `set "MGPU_OWN_PRESENT_SYNC=1"` 是**无条件**覆盖，把 lat7/lat7b 设的 0 改回 1；
  而 `waitablePresent0` 只由 `MGPU_OWN_WAITABLE_PRESENT0=1` 设置（两脚本都没设）⇒ 实际 Present(1,0)。日志 `waitable gate ... present0=0` 已证实。
- 数据（→旧日志存档 `lat7_p1_m5` / `lat7b_p1_m4`）：
  - `lat7_p1_m5`：out 120 / rpp 1.00，flip ratio 0.9949（目前最好），在飞帧数仍 4（与 lat6 相同）⇒ 没降 flip 延迟（est ~32ms）；
    waitable avg 1.9ms、floor late 43。
  - `lat7b_p1_m4`：out 掉 115–116（rpp 1.03–1.04），waitable avg 3.0ms/max 15ms、floor late 115–130、submit_stall 14、
    pres_iv max 32.8ms、ratio 0.9908；在飞帧数 4 → **画面不连贯/闪烁**来自偶发 waitable 阻塞错过 vblank（m4+Present1 太紧）。
- 修复：脚本加 `MGPU_OWN_WAITABLE_PRESENT0=1`（强制 Present(0,0)）；同时把 `cons_2077.bat` 的 `MGPU_OWN_PRESENT_SYNC` 改条件化。
  待重新跑 lat7/lat7b（预期在飞帧数 2、Present→flip ~13–20ms）。

### 11.4 2077 第二轮（Present0 生效）：画面卡顿不平滑 → 根因是 batch 内 lag 尖峰；方案 B v2（独立 exec 队列）

- 现象：lat7/lat7b（Present(0,0)+waitable+floor，m5/m4）画面都不平滑，lat7 比 lat7b 更严重（旧日志存档 `lat7_p0_m5` / `lat7b_p0_m4`）。
- 数据：
  - `analyze_flip_trace`：lat7 ratio 0.9964（lost 2）/ lat7b 0.9934（lost 3），但**按 frame_in_batch 平均 in-flight（`i+1−fs_present`）**：
    lat6 基线 = 4.02 / 4.04 / 4.04 / 4.07（四帧均匀）；
    lat7 = **2.08 / 2.03 / 2.95 / 3.32**；lat7b = **1.94 / 2.01 / 2.86 / 2.91** —— 每批后两帧多压 1 帧，下一批又回落 ⇒ 批内帧间隔不匀 ⇒ 视觉卡顿/不连续。
  - `pacer`：waitable avg 0.04/0.30ms（几乎不等），floorW 6.7/6.5ms（Present0 纯靠软件 floor 定速，未锁 vblank 相位）。
  - 原因：Present(0,0) 无 vsync 对齐，帧由软件 8.33ms 网格提交；GPU Execute(24ms)/copy 同队列 + 不在 vblank 相位上，导致批尾帧偶发延后 1 vblank。
  - m4 比 m5 视觉稍好（等待分布略不同），但两者都不平滑。
- **方案 B v2：独立 Execute 队列 `qExec`**（`own_presenter_win.cpp` / `host_present_win.cpp`）：
  - async create 时建第二个 DIRECT 队列 `qExec` + `execFence`；`async_submit` 把槽位 list 提交到 `qExec` 并 Signal `execFence`；
    presenter 首帧 `p->queue->Wait(execFence, execFv)`；host B 段的 copy/prep Wait 也排到 `qExec`（`own_presenter_async_exec_queue(own)`）。
  - 目的：浅 Present 队列不再被 24ms Execute 堵住；继续用 **Present(1,0)**（靠 vsync 对齐，保持平滑）+ waitable + 小 MAXLAT。
- 复现台（wm6/wm7，真实数据集，12s，async+qExec）：

| 配置 | out/rpp | in-flight(且各 fib 均匀?) | waitable avg | analyze ratio | 备注 |
|---|---|---|---|---|---|
| 对照 d1 m3 无 waitable | 120.0/1.00 | 4（4.2/4.2/4.2/4.2） | — | 0.9916 | 基线 |
| d1 m2 Present1 | 89.0/1.35 | 2 | 9.4ms | 0.7435 | 仍掉速（d1 时 Execute 完成前 gen0 只能等） |
| d1 m3 Present1 | 110.2/1.09 | 3 | 7.2ms | 0.8916 | 掉速 |
| **d2 m2 Present1** | **120.0/1.00** | **2（2.0/2.0/2.0/2.0）** | 6.8ms | **0.9954** | ✅ 建议候选（复现两次：q4/q8） |
| d2 m3 Present1 | 118.5/1.01 | 3（均匀） | — | 0.9916 | 稍掉速 |
| d2 m4 Present1 | 120.0/1.00 | 4（无收益） | — | **0.9962** | 最平滑但 flip 不降 |
| d3 m2 Present1 | 120.1/1.00 | 2（均匀） | — | 0.9894 | 更深缓冲，ratio 略差 |

  - d2 m2 Present1：Estimated Present→flip = 15.8ms（对照基线 33.8ms，−18ms）；
    在飞帧数 `2` 且四帧均匀（不再有批内 lag 尖峰）；`pres_iv p50 8.36 max 16.9ms`；ratio 0.9954（对照 0.9916）。
    代价：depth2 交接会让 pickup→gen0 PresentStart（harness drain 口径）从 6.1→33ms，但那是 pickup 记录点提前（worker 不再被 wait_room 卡）造成；
    以 sysrel 物理口径估算显示延迟：对照 19.78+33.8=53.6ms → q8 约 29.6+15.8=45.4ms（**−8ms**）。真机需用 WGC lane pickup 复核。
  - 下一步：2077 跑 `cons_2077_lat8.bat`（async + qExec + waitable + MAXLAT=2 + Present1 + PF_DEPTH=2 + ratchet off）。

### 11.5 2077 真机第三轮（lat8：qExec + waitable MAXLAT=2 + Present(1,0) + PF_DEPTH=2）

- 画面：用户确认 **连续正常**（不再有 lat7 的卡顿/不连贯）。
- 健康度：out 119.6–120.0 / rpp 1.00、marker 100%、starve/drainfail/pairmiss=0；`analyze_flip_trace` ratio **0.9966**（lat6 0.9945，lat5b 0.9927），lost_win_max=4、submit_stall=10、pres_iv max 26.6ms（lat6 30.7）。
- flip 深度（`i+1−fs_present`）：lat6 = 4.02/4.04/4.04/4.07（均匀 4 帧）；**lat8 = 2.00/2.00/2.00/2.00（均匀 2 帧）** ⇒ Present→flip 估算 30.4→**13.7ms（−16.7ms，2 vblank）**。
- 但**总输入→显示延迟反而变差**（cap_fid join，ms）：

| 段 | lat6（async 基线，depth1） | lat8（qExec+waitable m2+depth2） | 差 |
|---|---|---|---|
| pickup-sysrel | 9.42 | 4.41 | −5.0（WGC 采样相位） |
| pickup→gen0 PresentStart | 6.63 | 40.11 | **+33.5（= 多缓存 1 批）** |
| sysrel→gen0 PresentStart | 17.54 | 45.75 | +28.2 |
| est. Present→flip | 30.4 | 13.7 | −16.7 |
| **est. pickup→gen0 flip** | **37.0** | **53.8** | **+16.8** |
| **est. sysrel→gen0 flip** | **47.9** | **59.5** | **+11.6** |

- 结论：方案 B（waitable+浅 flip 队列）工程上成立（flip 深度 4→2、画面平滑），但它需要 worker 提前一批准备/Execute（PF_DEPTH=2）⇒
  **多缓存 1 个输入批（~33ms）**，抵消 flip 省下的 16.7ms 后仍净增 ~12–17ms 输入延迟。
  这是“输入周期(33.3ms) == 每批显示时长(33.3ms)”下的结构性权衡：单批 Execute(24ms) 与展示重叠必须靠多一级缓冲。
- 另做了「提前归还 PrepSlot（`MGPU_OWN_EARLY_RELEASE=1`，默认关）」实验：同样等价于多缓存一批（pickup→gen0 +~33ms），
  且控制组 pickup→gen0 6→40ms，**不采用**；已改为 env 开关默认关。
- 建议：
  - 若以**输入延迟**为准：日常继续用 **lat6 配置**（async + depth1 + 无 waitable，最快 ~37ms pickup→gen0 flip）；
  - 若以**画面/低 flip 延迟**为准且能接受 +12–17ms 输入延迟：可用 lat8 配置（当前已测试平滑）；
  - 想同时拿到两者，需要减少 Execute 的 24ms 关键路径成本（降 k/降 MV·DP 成本/更强消费卡）或走方案 C（stream/raw 颜色去掉 WGC ~9ms）。

---

## 12. 流式 Execute（按输出拆命令列表/fence，`MGPU_OWN_STREAM_EXEC=1`，2026-12-22）

### 12.1 想法与前提验证

- 目标：XeFG 一次取多个插值帧时，内部也是逐张产出；希望“出第 1 张就上屏第 1 张”，不要把整批 Execute 的 24ms 尾全部挡在 gen0 前。
- 关键验证（复现台）：`MGPU_PER_FRAME_EXEC=1`（每张插值帧各调一次 `Execute(first=i, outputCount=1)`）在本机 libxess_fg 1.3.1.78 **现在可用**：
  `exec stats: batches=240 ok=240 fail=0`、`4X-VERDICT: TRUE-4X`（out0/out1/out2 两两不同，非复制）。旧注释“返回 -4”已过时（后续修复 hudless/常量后已通）。

### 12.2 实现（`MGPU_OWN_STREAM_EXEC=1`，需 async + qExec）

- `own_presenter_win.cpp`：
  - 每槽新增 `oAlloc/oList[capInterp]`（每输出一条 DIRECT 命令列表）、`outFv[capInterp]`（每输出一个 execFence 值）、`streamN`；
  - `own_execute_impl` 流式路径：L0 = 宿主 bList（带全部 pre-barriers），`Execute(first=i,count=1)` 逐张记录到 `L0 / oList[1..]`；
    **post-barriers 记到最后一个输出列表**（保证输入资源状态在全部 Execute 完成后才还原）；结果失败则回退非流式；
  - `own_presenter_async_submit_stream()`：逐条提交 L0..L(n-1) 到 `qExec`，每条各自 `Signal(execFence)`，填 `slot.outFv[i]`；
  - `own_present_batch`：流式时取消整批 `Wait(execFv)`，改为**每帧 copy 前只等 `outFv[i]`**（gen0 等 L0 完成即可，real 帧等最后一个）。
- `host_present_win.cpp`：slot 提交时若 `stream_ready` 走 `async_submit_stream`。
- 开关默认关；`MGPU_OWN_STREAM_EXEC=1` + `MGPU_OWN_ASYNC=1` + 独立 `qExec` 才生效。

### 12.3 复现台结果（真实数据集，12s）

| 配置 | out/rpp | 在飞帧数 | est. Present→flip | pickup→gen0 PresentStart | analyze ratio |
|---|---|---|---|---|---|
| 对照 async d1 m3 无 waitable | 120.0/1.00 | 5 | 37.8ms | 6.5ms | 0.9901 |
| **stream + waitable m4 + Present1 + d1** | **120.0/1.00** | **3** | **21.5ms** | **7.2ms** | 0.9908 |
| stream + waitable m3 + Present1 + d1 | 118.6/1.02 | 3 | 21.7ms | 7.0ms | 0.9908 |
| stream + waitable m2 + Present1 + d1 | 113.1/1.06 | 2 | 16.1ms | 7.0ms | 0.9407 |

- 关键：**pickup→gen0 PresentStart 不变（~7ms，没有多缓存批）**，而 Present→flip 由 ~38ms 降到 ~21.5ms（≈2 vblank，−16ms）⇒ 口径 A 总延迟直接省 ~16ms；
  画面平滑（out 120/rpp 1.00，submit_stall/pres_iv 与对照一致）。
- m4 是甜点（m3 略掉速到 118.6，m2 掉到 113）；m4 下 inf=3（比基线 5 少 2 帧）。
- 2077 验证脚本：`cons_2077_lat9.bat`（stream + m4 + Present1 + d1 + qExec，logs\lat9）、`lat9b`（m3）。

### 12.4 2077 真机验证（lat9 = stream+m4，lat9b = stream+m3，21:56/21:57）

- 画面：用户确认 lat9/lat9b **画面插值均正常**。
- 健康度：out 119.7–120.0 / rpp 1.00（lat9 末窗 k=5 略波动）、marker 100%、starve/drainfail/pairmiss=0；
  `exec stats ok=600/1200 fail=0`。`analyze_flip_trace`：lat9 ratio 0.9962（22s）、**lat9b ratio 0.9977**（40s，目前最好）。
- flip 深度（`i+1−fs_present`，四帧均匀）：lat6=4；**lat9=3（3.03×4）、lat9b=3（3.00×4）** ⇒ est. Present→flip 30.4→**20.3 / 21.9ms（−8.5~10ms）**。
- 延迟账本（cap_fid join，ms p50）：

| 段 | lat6（async d1） | lat8（d2+waitable m2） | **lat9（stream m4）** | **lat9b（stream m3）** |
|---|---|---|---|---|
| pickup→gen0 PresentStart | 6.56 | 39.76 | **6.73** | **6.76** |
| pickup→gen0 Present return | 7.79 | 41.01 | 7.39 | 7.39 |
| pickup→real Present return | 32.34 | 65.68 | 32.50 | 32.53 |
| gen0→real | 24.39 | 24.54 | 25.11 | 25.13 |
| est. Present→flip | 30.4 | 13.7 | **20.3** | **21.9** |
| **est. pickup→gen0 flip** | **37.0** | 53.5 | **27.0** | **28.7** |
| sysrel→gen0 PresentStart | 13.00 | 44.60 | 4.71 | 3.13 |
| sysrel→real Present return | 38.77 | 70.20 | 30.48 | 28.93 |

- 结论：流式 Execute **没有增加缓存批**（pickup→gen0 PresentStart 仍 ~6.7ms，depth1），把 Present→flip 降 ~8.5–10ms、
  **总口径 A 延迟比 lat6 少 ~8–10ms**（27.0–28.7 vs 37.0ms），同时比 lat8 好 ~25ms（lat8 多缓存了一批）。
  lat9/lat9b 是当前最优组合：`MGPU_OWN_ASYNC=1 + MGPU_OWN_STREAM_EXEC=1 + MGPU_OWN_WAITABLE=1 + MAXLAT=3/4 + PRESENT_SYNC=1 + PF_DEPTH=1 + PF_RATCHET=0`。
- 后续可试：stream + MAXLAT=2（harness 掉到 113fps，真机可再验证是否能守住 120）；或继续降单张推理成本。

---

## 13. 消费端 XeLL 接入调研与首版原型（`MGPU_OWN_XELL_PACE=1`，默认关）

- 定位：MFG-Unlocker 的 latency pacing / XeLL 只对应**消费卡插值游戏**这一侧；双卡链路 producer 侧不套用。
- 已做（`own_presenter_win.cpp`）：
  - `MGPU_OWN_XELL_PACE=1`：在消费 device 上建**唯一 XeLL context**（`xellD3D12CreateContext`），`xellSetSleepMode(minUs=0, lowLatency=1)`；
    不调用 `xellD3D12SetAppQueue`（避开旧 `MGPU_OWN_XELL=1` 的 Execute -4）；可选 `MGPU_OWN_XELL_MIN_US`。
  - 批边界喂 markers（0..5 一次发齐）+ 批末 `xellSleep(id+1)`，统计 `xell n=.. avg=..ms` 写入 `[own] pacer` 日志。
  - 复现台（真实数据集，stream+m4+depth1）：`XeLL pace ON (sleepModeRc=0)`、`exec ok=240/240 fail=0`、out=120.0/rpp=1.00、estFlip≈22-24ms（对照 21.7ms）；
    **`xellSleep` avg≈0.02ms**（markers 同时刻发出，XeLL 判不出时间线 ⇒ 目前只是“接通不破坏”，还没产生实际节拍收益）。
- 两个可吸收方向：
  1. **XeLL（消费端）**：改成分时 markers（worker 取批 SIMULATION_START、Execute 前后 RENDERSUBMIT、首末 Present 的 PRESENT_START/END、
     frame_id 按批单调），让 `xellSleep` 真正计算 sleep；目标是替代/补充 floor 软件等待或做批级低延迟节拍。
  2. **专用 timer 线程 + GPU fence gate**（MFG `sdk_pacing` 思路）：替换消费端 presenter 的 software floor 自旋（当前 floorW≈5–7ms/帧），
     `queue->Wait(gateFence, value)` + Present，显示节拍不靠 presenter CPU sleep/spin。
  - IAT 绑定（`host_xell_binding`）：保证 `libxess_fg` 的 `libxell.dll` 查找命中同一 module；注意 context API 无 `SetLatencyReduction`，
    libxess_fg 只在 swapchain 路径调用 `xellSetGeneratedFramesCount/xellAddMarkerData`，所以自持 Execute 路径下 XeLL 目前只能作为**我们自己的**节拍层。

### 13.1 分时 markers + XeLL sleep 实测（2026-12-22 晚）

- 已改为**分时 markers**：worker `stage_prepare` 开头 `own_presenter_xell_begin_batch`（++frame_id + SIMULATION_START），
  prep 完成发 SIMULATION_END（1），`own_record_b` 前后发 RENDERSUBMIT_START/END（2/3）；presenter 批首发 PRESENT_START（4）、
  批末发 PRESENT_END（5）+ `xellSleep(id+1)`；frame_id 经 `PrepSlot.xell_id`/`AsyncSlot.xellId` 传递。
- 复现台结果（stream+m4+depth1，真实数据集）：
  - `XeLL pace ON (sleepModeRc=0)`、`exec ok=240/240 fail=0`、out=120.0/rpp=1.00、无回归；
  - 分时 markers 下 **`xellSleep` avg 仍 ≈0.02ms**（与同刻发 markers 相同）；
  - `MGPU_OWN_XELL_APPQ=1`（单 context + `xellD3D12SetAppQueue`）也不报 -4，sleep 仍 ≈0.02ms；
  - `MGPU_OWN_XELL_MIN_US=33333`（30fps 上限）时 `xellSleep` avg 升到 **0.60ms**（只睡不足一个 cap 的余量），out/rpp 不变。
- 结论：XeLL 的 `xellSleep` 在消费端主要响应 `minimumIntervalUs`（FPS 上限）；`bLowLatencyMode=1` 并不会让它在
  我们的“自有 device/自有 presenter、无 swapchain latency reduction 绑定”的用法里产生有效 CPU sleep 节拍；
  XeLL 的低延迟收益依赖库 swapchain 路径的 `xefgSwapChainSetLatencyReduction`，而我们的内部 Execute 自持路径没有该接口。
  ⇒ 消费端 XeLL 目前只能作为可选保留（opt-in），节拍收益要转向 **专用高精度 timer 线程 + GPU fence gate** 替换 floor 自旋。

### 13.2 gate/floor 复现台 A/B（2026-12-22 晚，stream+m4+depth1 waitable+Present(1,0)）

发现：**DXGI frame-latency waitable + Present(1,0) 本身就是 vblank 对齐的节拍门** —— 关掉软件 floor 后，
`waitable` 的 `WaitForSingleObjectEx` 平均阻塞 ~6.0–6.4ms/帧（有 floor 时仅 ~0.02–0.21ms，节拍由 floor 自旋完成）。
不需要另写高精度 timer 线程 + 自建 fence gate。

3 轮独立 harness A/B（12s，真实数据集，同刻对比）：

| 轮 | 配置 | flips/dPres/dRefr | ratio | submit_stall(max) | pres_iv max | pickup→gen0 flip p50 | pickup→realPresent p50 |
|---|---|---|---|---|---|---|---|
| 1 | floor=0 | 1309/1300/1311 | 0.9916 | 11 (19.27) | 80.59 | 6.76 | 31.92 |
| 1 | floor=1 | 1293/1288/1311 | 0.9825 | 4 (16.39) | 32.56 | 7.58 | 32.08 |
| 2 | floor=0(auto) | 1267/1259/1312 | 0.9596 | 38 (26.73) | 167.97 | 3.69 | 28.92 |
| 2 | floor=1 | 1288/1283/1312 | 0.9779 | 3 (15.10) | 137.49 | 7.39 | 32.39 |
| 3 | floor=0 | 1314/1308/1315 | 0.9947 | 16 (33.77) | 33.77 | 7.08 | 32.09 |
| 3 | floor=1 | 1308/1303/1314 | 0.9916 | 3 (14.49) | 27.04 | 6.72 | 31.82 |

- 两轮 out=120.0 / rpp=1.00 / exec ok=240/240 fail=0，无丢帧/重复帧（badseq=0），退出码 0。
- nofloor 平均 ratio 略好（两轮明显好，一轮离群 0.9596），延迟中位数互有胜负，但 **submit_stall 显著更多**（11~38 vs 3~4）
  且偶发 `pres_iv` 尖峰更大（33.8–168ms vs 14.5–32.6ms）；floor 的 8.33ms 自旋在 PresentStart 前形成稳定锚点。
- 结论：**默认保持软件 floor ON**（lat9b 已验证）；新增 `MGPU_FRAME_FLOOR=0`（强制关，靠 waitable/Present 节拍、省 presenter CPU）、
  `=auto`（仅 waitable+Present(1,0) 自动关）供 2077 真机 A/B；`MGPU_FLOOR_SLEEP=1` 仍保留给“floor 但少占 CPU”的对照。
- 下一位：在 2077 实机（lat9 场景）做 `floor=1` vs `floor=0` vs `floor=auto` 真机 A/B（需游戏运行并进重场景）；
  若 floor=0 的 submit_stall 在真机可接受，再评估把 floor 自旋换成 `MGPU_FLOOR_SLEEP=1` 或等待 DXGI waitable 的“无自旋”默认。

### 13.3 排查实验：游戏原生 30fps 限帧 + 去掉我们自己的等待（待真机执行）

**动机**：lat9 低负载下 `lim_trace wait_act_us≈0`（游戏内已设 30fps 上限），但消费端还有
floor 自旋（lat9 日志 `floorW 5.86ms/80`、`waitable n=96 avg=0.45ms`）与 own 异步/prep 链路。
让**游戏内限帧器单独负责 30Hz**、关闭生产端 `MGPU_PACE=0`，再看整体/分段延迟，可判断延迟里有多少是
我们自己的节拍等待。

**新脚本（`E:\mgpu_trackb_test`）**

| 脚本 | 游戏启动/环境 | 消费端等待设置 | 目的 |
|---|---|---|---|
| `prod_2077_npace.bat` | `MGPU_PACE=0`（关闭生产端 Present 限帧器）+ 游戏内 FPS 上限手动设 30 | — | 游戏原生 30Hz 唯一节拍源 |
| `cons_2077_lat10.bat` (NP-A) | 同上 | floor=1、OWN_WAITABLE=1、HOST_WAITABLE=1、Present(1,0)、HAS_LIMITER=0、FSR_REGULATE=0 | 去掉生产端限帧后、保留消费端等待的基线 |
| `cons_2077_lat11.bat` (NP-B) | 同上 | floor=0、OWN_WAITABLE=0、HOST_WAITABLE=0、Present(1,0)，其余同 lat10 | 去掉我们的 floor 自旋 + waitable 门控（只剩 Present 自身节拍） |
| `cons_2077_lat12.bat` (NP-C) | 同上 | 在 NP-B 基础上 Present(0,0) | 仅诊断：完全无节拍等待的下界（可能撕裂/超供） |
| 对照 `cons_2077_lat9.bat` | `prod_2077.bat`（PACE=1）+ 游戏内 30 | 现状 | 与 NP-A 对比看 PACE=0 是否有差 |

- `cons_2077.bat` 已把 `MGPU_HOST_WAITABLE / MGPU_FSR_REGULATE / MGPU_HAS_LIMITER` 改为 `if not defined`，
  `cons_2077_lat10/11/12.bat` 可在调用前覆盖；`MGPU_WGC_EXP_TIMING=1` 已加到三个脚本。
- `tools/perf/win/analyze_latency_ledger.py` 新增：`sysrel→gen0 flip`、`sysrel→real flip`、
  `gen0 PresentStart→flip`（`t_pcall_us→t_present_us`），便于直接看“游戏帧显示→消费端上屏”整段。
- 观察点：host `rate=0 ... in=/out=/rpp/present=`；`[own] pacer` 的 `floorW/waitable`；
  `[wgc-exp] host-acq`（WGC 捕获等待）；`analyze_latency_ledger.py logs\lat10/11/12` 的
  `pickup-sysrel / pickup→gen0 PresentStart / pickup→gen0 flip / sysrel→gen0 flip / sysrel→real flip`；
  `analyze_flip_trace.py logs lat9 lat10 lat11` 的 ratio / submit_stall / pres_iv。
- 注意：游戏内限帧 30 + DLSS FG ON 时，先看 `in=` 是 30 还是 15/60（取决于限帧器统计口径）；
  若 `in` 变化，比较时按输入帧周期归一，不能直接跨 in 对绝对值。

### 13.4 原生 30fps 排查首轮结果（lat9–lat12，2026-12-22 22:41–22:48）

| 目录 | 配置 | flips/dRefr | ratio | pres_iv p50/p90/max | submit_stall | pickup-sysrel p50 | pickup→gen0 PresentStart | pickup→gen0 flip | gen0 PresentStart→flip | sysrel→gen0 flip |
|---|---|---|---|---|---|---|---|---|---|---|
| lat9 | PACE=1, floor+waitable | 3606/3608 | 0.9983 | 8.26/9.08/18.51 | 2 | 4.75 | 6.80 | 7.47 | 0.67 | 12.20 |
| lat10 | NP-A PACE=0, floor+waitable | 4574/4573 | 0.9991 | 8.26/9.09/30.80 | 1 | 23.45 | 6.79 | 7.44 | 0.65 | 31.03 |
| lat11 | NP-B PACE=0, 无 floor/waitable, Present1 | 4087/4096 | 0.9968 | 8.30/8.60/27.64 | 15 | 1.86 | 0.83 | 7.43 | 6.57 | 8.65 |
| lat12 | NP-C PACE=0, 无 floor/waitable, Present0 | 3007/3001 | 1.0007 | **1.38/35.73**/39.30 | 626 | 4.03 | 32.78 | 33.78 | 0.87 | 37.46 |

- **lat12 规律卡顿根因**：`Present(0,0)` + 无 floor/waitable 没有任何逐帧节拍；`batch-cap` 只限制批间隔（`perNs*k`，`capW≈24.5ms/批`）。每批 k=5 帧在 ~1.4ms 内全区 Present，然后等下一个批周期 ~36ms：`pres_iv p10=0.54ms / p50=1.38ms / p90=35.73ms`（<2ms 1682 个、>15ms 665 个），`gen0→real flip p50=5.65ms`（正常 k=5 应为 ~33ms）。计数器 `dPres/dRefr=1.0007` 看似完美，实际是 burst→stall 周期卡顿。
- **k 自动被抬到 5（lat10/11/12 均发生）**：`events_consumer.csv`：lat10 `4→5 trigger=slip out=118.6`；lat11 `4→5 trigger=under out=114.7`；lat12 `4→5 trigger=under out=118.3`（Ftail 41–44ms，gpu90≈23/33.3）。源是 30Hz 时 k=4 正好 120；抬到 k=5 后 C/k=24 批/s < 输入 30Hz，消费端开始跳输入帧（`in` 从 30→24/23，`cap: k_need=5`，lat11 `out=115.2 rpp=1.04 FLIP_FIXED`、switch_lost=5）。lat12 在 k 抬到 5 后卡顿加剧/固定。
- **lat10 vs lat11（均 PACE=0）**：
  - 逐帧等待并未消失，只是在 lat10 由 floor/waitable 付（`pickup→PresentStart 6.79ms + 0.65ms`），在 lat11 由 Present(1,0) 付（`0.83ms + 6.57ms`）；`pickup→gen0 flip` 都是 **7.4ms**。
  - 差异在 **pickup 相位**：lat10 `pickup-sysrel` 几乎恒定 **23.4ms**（p10 6.8/p50 23.4/p90 23.9）= 消费者固定 30Hz 网格与游戏 30Hz 相位锁在 +23ms；lat11 跟着 WGC 到达走，p50 **1.9ms**（p90 17.9 抖动大）。代价：lat11 flip 稳定性下降（ratio 0.9968、lost_win_max 6、submit_stall 15、switch_lost 5）。
  - lat9（PACE=1 + floor/waitable）`pickup-sysrel 4.75ms`、`sysrel→gen0 flip 12.2ms`、ratio 0.9983：生产端 pacer 的相位对齐能同时保住低相位延迟与平滑（lim_trace 该段 `wait_act≈0`，p90 0，max 33ms，仅 45/852 次非零）。
- **后续干净 A/B（固定 k=4，`MGPU_HOST_FG_K=4` + `MGPU_K_CEILING=0`）**：`cons_2077_lat13.bat`（PACE=0，只 waitable）、`lat14`（PACE=0，无 floor/waitable，Present1）、`lat15`（PACE=0，floor+waitable，对照 lat10）、`lat16`（同 lat14 但 Present0，验证 burst 在固定 k=4 下仍存在）。所有脚本需配 `prod_2077_npace.bat` + 游戏内 30fps。

### 13.4.1 只看 k=4 批次（剔除 k=5 尾巴；2026-12-22 复核）

`flip_trace.csv` 按行 `k==4` 过滤，再按 `cap_fid` join `wgc_trace.csv`；`fs_refresh/fs_present` 只取 k=4 段首尾有效计数。

| 目录 | k4 span / flips | dPres/dRefr (k4) | pres_iv p50/p90/p99/max | >13.3ms / <2ms | pickup-sysrel p50/p90 | pickup→gen0 PresentStart p50 | PresentStart→flip p50 | pickup→gen0 flip p50 | sysrel→gen0 flip p50/p90 | gen0→real flip p50 |
|---|---|---|---|---|---|---|---|---|---|---|
| lat9 (PACE=1, floor+wait) | 29.3s / 3516 | 0.9986 | 8.26/9.08/9.88/14.06 | 3 / 0 | 4.75 / 21.37 | 6.80 | 0.67 | 7.47 | 12.19 / 28.81 | 24.99 |
| lat10 (PACE=0, floor+wait) | 38.1s / 4573 | 0.9991 | 8.26/9.09/9.85/15.70 | 2 / 0 | **23.45 / 23.91** | 6.79 | 0.65 | 7.44 | 31.03 / 31.20 | 24.98 |
| lat11 (PACE=0, 无 floor/wait, Present1) | 33.3s / 3992 | 0.9985 | 8.30/8.59/9.11/27.64 | 5 / 2 | **1.67 / 17.84** | 0.83 | 6.58 | 7.43 | **8.63 / 25.24** | 25.03 |
| lat12 (PACE=0, Present0) | 5.4s / 652 | 1.0015 | 7.64/19.97/28.36/29.29 | **196 / 264** | -2.53 / 7.88 | 6.89 | 0.74 | 7.68 | 8.04 / 16.45 | 16.54 |

- lat11 的整轮 ratio 0.9968 / lost_win_max=6 / switch_lost=5 / submit_stall=15 主要是 **k=5 尾部**（约最后 1s，`in 30→23`、`FLIP_FIXED`）；去掉 k=5 后 k=4 段 ratio **0.9985**、p90 8.59ms，与 lat9/lat10 同级甚至更好，只是有 5 次 >13.3ms（max 27.64ms）。
- lat12 的 burst 在 k=4 段就已存在（264 个 <2ms、196 个 >13.3ms / 5.4s，`gen0→real flip` 16.5ms 而非 25ms），不是 k=5 才出现；k=5 只是把 burst 拉长到 5 帧/36ms。
- 相位：lat10 `pickup-sysrel` 几乎恒定 23.45ms（p10 6.8/p50 23.4/p90 23.9）⇒ 固定 30Hz 网格与游戏 30Hz 锁在 +23ms；lat11 跟随 WGC 到达，中位 1.67ms（p90 17.84 抖动），`sysrel→gen0 flip` 8.63ms 为目前最好中位数；lat9（PACE=1）相位对齐到 4.75ms，`sysrel→gen0 flip` 12.19ms。
- 所有 k=4 配置的 `pickup→gen0 flip` 都 ≈7.4ms（lat12 7.68）：等待位置不同（lat10/lat9 在 PresentStart 前 ~6.8ms；lat11 在 Present(1,0) 里 6.6ms），总“拿到帧→首次可见变化”不变。

### 13.5 stream 颜色后置（Present 后 + 限帧等待异步执行，2026-12-22）

**实现（默认关：`MGPU_COLOUR_POST_PRESENT=1` + 计划 colour=stream 才启用）**

- `dxgi_hook_win.cpp`：真实 `Present/Present1` 返回后调用 `producer_loader().post_present(self)`。
- `producer_loader_win.cpp`：可选导出 `MgpuProducerPostPresent`（不升 ABI v7；老 producer 无符号→空操作）。
- `xm_producer_win.cpp`：
  - `stream_colour_present_hook` 在 Present 前仍录制颜色命令列表（后缓冲引用/barrier 合法），但 post 模式下**不立即执行**，挂起为 `pkt_pending`；
  - `colour_post_pending_set/flush`：post 模式记录颜色列表 + 目标槽 fence + 发布值；`MgpuProducerPostPresent` 在 Present 后执行 `ExecuteCommandLists(col_list)` → 释放 pmr 槽 → `Signal(slot_fence, published_val)`（同队列顺序）；
  - 非 packet(raw stream) 路径在 post 模式会先在呈现队列 `Wait(MVDP 完成 fence)`，再执行颜色列表并 signal 槽 fence；
  - `api_present` / `api_present_marker` 入口兜底 `colour_post_flush()`，老 fakerFG 没调 post hook 时自动同步完成，不丢帧。
- `xm_present_streams_win.cpp`：post 模式不再把颜色列表和 MV/DP 一起 `Execute`（packet 与 raw 均支持）；`publish_frame` 照常在 Present 前写元数据，但 `sig_q/sig_f=null` **不 signal 槽 fence**；consumer `acquire` 以槽 fence 完成为门槛，因此颜色拷贝在 Present 后的限帧等待期间完成，消费者此时才真正取到该帧。
- 时序：`present_marker`（录颜色 list，不执行）→ `api_present`（MV/DP 编码/提交 + 元数据发布，颜色/槽 fence 延迟）→ 真实 Present → `post_present`（Execute 颜色 list，GPU 异步）→ 游戏线程进入限帧等待（reflex sleep / 自身限帧）期间完成颜色传输。

**复现台验证（12s，stream raw + 真实数据集，own async + stream exec + waitable m4）**

- `out_meas=120.0 rpp=1.00`、`exec ok=240/240 fail=0`、`exit=0`；
- producer 日志：`colour: post-present armed` → 同帧 `colour: post-present executed after Present (colour list + slot fence)`（前 3 帧点火验证）；
- `[colour] stream(P)` n=30/s fail=0 cpu≈31µs；consumer `[colour] stream(C)` `ok=30/30 fail=0`；age_ms≈50（该口径含 Evaluate→Present 的帧龄，非本次转发延迟）。

**2077 A/B 脚本（`E:\\mgpu_trackb_test`）**：
- `prod_2077_stream.bat`（`MGPU_COLOUR_POST_PRESENT=1`）vs `prod_2077_stream_sync.bat`（旧同步 stream）；游戏内 30fps；
- 消费端 `cons_2077_stream.bat`（`MGPU_COLOUR_PROTO=stream`, 固定 k=4, `MGPU_K_CEILING=0`, own async+stream exec, waitable m4, floor on）→ `logs\stream1`；
- 观察：host `rate=0`（out/rpp/in）、`[colour] stream(P)/(C)` 的 age_ms/fail、`analyze_flip_trace.py logs stream1`、WGC 对照 lat9/15 的 `sysrel→gen0 flip`（stream 颜色没有 WGC sysrel/pickup 语义，改看 `[lat]`/`pickup` 与 flip_trace）。

### 13.6 stream 后置首轮 2077 实机（stream1，2026-12-22 23:20）诊断

现象：插值正常、无失败，但帧率不稳达不到 120。日志证据：

- 前 ~10s 正常：`rate=0 ... in=30.0 out_meas=120.0 rpp=1.00`（`stream(C)` ok=30/30）。
- 约 10s 后源速率下降：`in` 30→27→25.6~29.4，`out_decl=k*in=102~118`，`rpp=1.03~1.17`、`FLIP_FIXED`、`flip=120Hz` 但 `pDx/out_meas<120`；
  `analyze_flip_trace`：flips=5455/49s（≈111fps）、ratio 0.9247、lost_win_max=7、pres_iv p50 8.29 / max 24.11ms。
- **不是插值/等待失败**：`exec stats batches=1320 ok=1320 fail=0`、`[pair2] strict 100%`、`stream(C) copy ok/fail=0`、
  `post-present armed=3/executed=3`、无 DEVICE REMOVED；`[own] pacer` floor/waitable 正常。
- **根因在生产者/游戏侧帧率下降**：
  - 生产者 `[colour] stream(P)` n/s 也从 30 掉到 25~28（与 consumer `in` 一致）；
  - 生产者 `present_trace` 近期 present 间隔 p10/p50/p90 = **21.1/34.5/39.2ms**（不再稳 33.3）；
  - `[host] take avg=9.2ms`（worker 在等新 publication），而 consumer `present=26.3ms` 变短（不是消费端卡）；
  - `gpu_busy_2077.csv` 末尾 busy≈24ms/wall 32~35ms，说明渲染卡并不空闲；再加 raw stream 每帧 31MB 后缓冲→跨卡槽拷贝（且旧 post flush 先 `Wait(MVDP)` 再执行颜色，和 MV/DP 编码串行）把 game 帧推过 33.3ms ⇒ 游戏 30fps 限帧掉到 25~28fps；
    k=4 固定 ⇒ 输出 = 4×in = 102~118 <120，DWM 120Hz 持帧（rpp>1）表现为帧率不稳。
- 消费端额外开销：`perf_stage`：`C/conv 2.7~3.6ms`（WGC lat9 0.4ms，即 stream 颜色跨卡读），`C/dec_up2 3.0~3.6ms`（WGC lat9 0.3µs；packet 路径此前没走 `try_prefetch_new_publication`）。

**本轮修复/验证（已重建部署 shim + vrrhost）**：
1. `colour_post_flush` 顺序改为 `Execute(colour) → Signal(pmr) → Wait(MVDP done) → Signal(slot fence)`：颜色拷贝与 MV/DP 编码可在渲染卡并发，不再串行。
2. `stage_capture_packet` 成功/等待 Skip 分支调用 `try_prefetch_new_publication`（与 WGC 对齐；复现台 raw post 仍 120/rpp1.00，dec_up2 实测仍 ~3.5ms，packet publication 与颜色同 fence 窗口小，此项收益有限）。
3. 复现台验证：raw post 12s：out=120.0 rpp=1.00 exit=0；fr_direct post（`len=7` packet）：out=120.0 rpp=1.00 exit=0、`[fr] coded colour` 输出（harness 合成画面 ratio 偏乐观，真机待测）。
4. 新脚本 `cons_2077_stream_fr.bat`（`MGPU_COLOUR_IMPL=fr_direct`，日志 `logs\stream1_fr`）；raw 仍用 `cons_2077_stream.bat`（日志 `logs\stream1`）。

下一步真机 A/B：同一场景用 `prod_2077_stream.bat` 启动，先跑 `cons_2077_stream.bat`（新并行顺序 raw）再看 `in=30/out=120/rpp=1.00` 是否恢复、生产者 `stream(P)` 是否稳 30；再跑 `cons_2077_stream_fr.bat`（fr 减少跨卡字节/渲染卡拷贝开销）。若 raw/fr 仍压掉游戏 30fps，下一步把颜色拷贝从游戏 DIRECT 队列挪到渲染卡独立 COPY 队列（或降低颜色帧率/分辨率）以避开游戏 3D 引擎。

### 13.7 stream fr 实机延迟数据（2026-12-22 23:31，`logs\stream1` 实为 fr 轮；脚本日志目录 bug 已修，副本 `logs\stream1_fr`）

> 注：`cons_2077_stream_fr.bat` 之前误用了 `logs\stream1`，把 raw 轮日志覆盖了；已改为 `logs\stream1_fr`。当前 `stream1` 里 `plan ... colour(p5 i2 ... sl16 L7)`、producer `[fr] coded colour 23.3MB/frame (raw 31.64, 1.35x)`，确认是 fr 轮。

- 输出稳定性：`out_est p50 119.6 p90 120.8`、`rpp=1.00`（17/25 个 rate 行 out>=119，尾段偶发 116~118/in=29.1~29.4）；`analyze_flip_trace`：flips=2989/25s、ratio 0.9947、lost_win_max=3、submit_stall=5(max19.27)、pres_iv p50 8.22 max19.27。
  raw 轮（旧日志）：in 25.6~29.4、out 102~118、rpp 1.03~1.17、ratio 0.9247 —— fr 压缩后渲染卡 transfer 31.6→23.3MB/frame，游戏回到 30fps 附近，输出接近 120。
- **延迟（同口径：marker/evaluate qpc_ms → capture / real Present return）**：

| 指标 | WGC lat9（旧基线） | stream fr（本轮 stream1） | 差 |
|---|---|---|---|
| `wgc_cap`（marker→颜色到消费端）中位/范围 | **53.1ms** / 44–57.5 | **37.5ms** / 27.6–49.5（in=30 好相位 28–31） | **≈−15.6ms**（好相位 ≈−22~25ms） |
| `real_at_present`（marker→real Present return）中位/范围 | **85.7ms** / 84.7–90.0 | **70.3ms** / 55.2–82.9（in=30 好相位 59–62） | **≈−15.4ms**（好相位 ≈−24~30ms） |
| 消费端 capture→real present（=上两行之差） | 32.6ms | 32.8ms | 基本相同（消费端路径没变） |
| 输出/帧率 | out 120.0（26/29 秒≥119） | out p50 119.6；17/25 秒≥119，尾段偶发 116–118 | fr 略抖，但远好于 raw |

- fr 轮内部相位：in=30 且 out≈120 的段 `wgc_cap` 27.6–36.3 / `real_at_present` 55.2–69.0；in 掉到 29.1–29.4 的段升到 `wgc_cap` 45.8–49.5 / `real_at_present` 79.2–82.9（input 掉一点，批率下降 → 延迟立刻升高）。
- 消费端其它：`[own] take` p50≈1.1ms（多数段 1–7ms）；`stream(C) age_ms` p50 37.5（与 wgc_cap 同源）；`perf_stage` fr 轮 `C/conv≈2.4–3.3ms`（仍是跨卡颜色/解码成本）+ `pres_exec≈8.3–9.6ms`；`exec ok=720/720 fail=0`、pair2 strict 100%、`stream(C) copy ok=30/30`、无 DEVICE REMOVED。
- 结论：**stream 的主要延迟收益来自颜色早到**（capture 53→~29-37ms），消费端后段不变；fr 压缩使游戏维持 30fps/输出接近 120 且延迟中位比 WGC 低 ~15ms（好相位 ~25ms）。raw 虽然抓帧延迟相近，但渲染卡 transfer 过大把游戏压到 25–28fps，输出 102–118，不可用。

### 13.8 stream 传输性能优化（2026-12-22 夜间，待下一轮真机复测）

1. **fr/raw 的 post-present 颜色与 MV/DP 并行**（`xm_present_streams_win.cpp`）：
   - 之前 `defer_col && pkt_mode` 把 MV/DP 列表也放到游戏呈现队列 `game_q` 执行，和随后 post-present 的颜色列表同队列串行；fr 轮渲染卡上的颜色 encode（5% 级开销）实际与 MV/DP encode 串行。
   - 现在 `defer_col` 时（packet/fr 与 raw 一样）MV/DP 列表回自己的 copy 队列 `g_copyq` 执行；post 颜色列表在 `game_q` 执行，二者可在渲染卡并发；`colour_post_flush` 先 Execute(colour)，再 GPU `Wait(g_copy_done/g_dma_done)`，最后才 Signal 槽 fence，consumer 仍只在两者都完成时看到帧。
   - 复现台 fr post（`len=7`）12s：out=120.0 / rpp=1.00 / exit=0 / `stream(P) n=30 fail=0`，无异常。
2. **packet/stream 的 MV/DP 预取补齐**：`stage_capture_packet` 成功+Skip 分支调用 `try_prefetch_new_publication`；fr 实机尾段已见 `prep dec+up2=0.00ms`（此前 raw 轮恒 3.0–3.6ms）。
3. **脚本日志隔离**：`cons_2077_stream.bat`→`logs\stream1`（raw），`cons_2077_stream_fr.bat`→`logs\stream1_fr`（fr；之前 bug 已修，并把本轮 fr 日志复制到 `logs\stream1_fr` 存档）。
4. 已知 fr 轮延迟（详见 §13.7，`logs\stream1_fr`）：`wgc_cap` 中位 37.5ms（好相位 28–31，WGC lat9 53.1），`real_at_present` 中位 70.3ms（好相位 55–62，WGC 85.7）⇒ stream 收益主要来自颜色早到 ~15–25ms；`fr` 23.3MB/frame (1.35x) 是稳输出的前提。

### 13.9 fr 并行 v1 回归与 v2 修复（2026-12-22 23:42 慢轮 / 23:44 修复）

- 23:42 慢轮（`logs\stream1_fr`）：`in=24.7~25.8`、`out_meas=99~103`、`rpp=1.16~1.22`、`FLIP_FIXED`、`ratio=0.8533`；
  consumer `[own] take avg=12.5~15.0ms`（worker 在等 producer publication）；producer `stream(P) n=25~26`、
  `present_trace` 间隔 p10/p50/p90=20.9/35.4/42.1ms；`lim_trace` wait≈0；`gpu_busy` busy≈23.5ms / wall 36~39ms。
- 根因：23:38 的“fr 并行 v1”把 packet/fr 的 MV/DP 列表从 game_q 挪到 g_copyq，并在 game_q 上（post colour 之后）
  插 `Wait(g_copy_done)` 来保证槽 fence 顺序；该 Wait 位于游戏下一帧渲染命令之前（post hook 返回前入队）⇒
  游戏队列被跨队列 Wait 卡住，游戏帧时间 33→35~42ms，输出掉到 100 左右。
- **v2 修复**：packet/fr 的 MV/DP 回到 Present 前在 game_q 执行（与 23:31 快轮一致），post-present 颜色列表改在独立
  队列 `g_copyq` 执行（`g_copyq->Wait(g_copy_done)` 后 `Signal(slot fence)`）；游戏队列不再有 Wait/颜色工作，
  颜色 encode 与游戏下一帧渲染在两条 DIRECT 队列并发。raw 保持原样（MVDP 在 g_copyq，颜色在 game_q）。
- 复现台 fr post 12s 复测：`out=120.0 / rpp=1.00 / exit=0`、`stream(P) n=30 fail=0`。
- 23:31 快轮 fr 日志已另存 `logs\stream1_fr_2331`（延迟数据见 §13.7）；下次真机用 `prod_2077_stream.bat` + `cons_2077_stream_fr.bat` 复测 `in=30/out=120/rpp=1.00` 与 `[lat] wgc_cap/real_at_present`。

### 13.10 stream 颜色统一到 MV/DP 机制（2026-12-22 夜间，默认 ON）

- 23:49 fr 慢轮（`logs\stream1_fr`）：`in=26.6~28.2`、`out_meas=106~113`、`rpp=1.06~1.13`、`FLIP_FIXED`；
  `[own] take=5.3~11.7ms`；producer `stream(P) n=26~28`、`coded colour ~24MB`。说明 v2 把 post 颜色放到
  `g_copyq` 后仍不如 MV/DP 同机制稳（专用 pmr 列表 + post-present 钩子 + 额外跨队列/后缓冲访问路径）。
- **改为统一机制**（`MGPU_COLOUR_UNIFIED` 默认 ON；`=0` 回退旧 post 路径）：
  1. `stream_colour_present_hook`（FG-on）：只 `GetBuffer(bi)` 捕获当前 swapchain 后缓冲指针（ComPtr）、宽高/格式，
     选好 slot 并置 `g_pcol_slot/seq/valid`；**不再录 g_pmr 列表、不再执行、不再走 post-present/FramePacket 颜色分支**。
  2. `submit_streams`（api_present → 与 MV/DP/UI 同一 `g_list[cs]`，同 `g_copyq` DIRECT 队列）：在关闭列表前调
     `colour_tx_record()` 把颜色编码/拷贝直接录进同一列表：
     - fr_direct：`fr_encode_colour_direct(list, …, bb, PRESENT, slotCol)`（同 MV/DP fr_direct 一样直接写共享槽）；
     - raw：`add_pending_copy(2, …)` staging+DMA（同 MV/DP raw 的 g_dma_q / `g_copy_done` 机制）；
     - 与 MV/DP/UI 共用 `g_frame_fence`→`g_copy_done`→publish→槽 fence；失败则本帧不发布。
  3. 不再有 `colour_post_flush` 的专用 pmr ring/额外槽 fence/`Wait(g_copy_done)` 插在游戏队列或另队列；
     颜色与 MV/DP 完全同生命周期、同槽、同 fence、同发布。
- 复现台验证：fr unified 12s `out=120.0 / rpp=1.00 / exit=0`、`stream(P) n=30 fail=0`（cpu≈19µs、len=7）；
  raw unified 12s 同样 `out=120.0 / rpp=1.00 / exit=0`（len=4）。
- 下次真机：`prod_2077_stream.bat` + `cons_2077_stream_fr.bat` → `logs\stream1_fr`；看 `in=30/out=120/rpp=1.00`、
  `[lat] wgc_cap/real_at_present`、`[own] take`≈1ms、producer `stream(P) n=30`、`[fr] coded colour`。

### 13.11 统一机制 fr 实机结果（2026-12-22 23:57，`logs\stream1_fr`）

- 稳定性（`analyze_flip_trace`）：flips=5896 / 49.1s、dPres/dRefr=5890/5896=**0.9990**、lost_win_max=2、
  submit_stall=2(max15.72)、switch_stall=0、pres_iv p50 8.32 / max 18.02（优于 WGC lat9 0.9983/2/14.50/18.51，
  明显优于旧 post fr 0.9947/lost3/submit5/19.27）。rate 行 47/49 out>=119（`perf_consumer` t=20/30/40 均 in=30.00/out=120.00）；
  `exec ok=1440/1440 fail=0`；`[own] take` median 0.92ms；producer `stream(P) n=30 fail=0`、`len=7`、`[fr] coded colour ~23-24MB`。
- 延迟（同口径 marker→capture / real Present return）：

| 口径 | WGC lat9 | 旧 post fr（`stream1_fr_2331`） | 统一 fr（`stream1_fr`） |
|---|---|---|---|
| `wgc_cap` 中位/范围 | 53.1 / 44.3–57.5 | 37.5 / 27.6–49.5 | **42.3 / 36.9–46.9** |
| `real_at_present` 中位/范围 | 85.7 / 84.7–90.0 | 70.3 / 55.2–82.9 | **75.6 / 71.3–86.8** |
| capture→real present | 32.6 | 32.8 | 33.3 |
| rate 行 out>=119 | 26/29 | 17/25 | **47/49** |
| flip ratio | 0.9983 | 0.9947 | **0.9990** |

- 结论：统一机制（颜色与 MV/DP 同 g_list/g_copyq/fence/publish）以约 +5ms 中位延迟（对比旧 post fr：42.3 vs 37.5 capture；
  75.6 vs 70.3 real）换来稳定 120Hz（0.9990、47/49、take 0.9ms）。对比 WGC 仍省 **约 10–11ms 中位**
  （好段 capture 36.9 / real 71.3 vs WGC 53/85.7）；消费端 `[gpu] prep conv≈2.15ms`（fr colour decode）+ `dec+up2≈2.4–3.2ms` + `pres_exec≈8.3ms`。
- 后续若要把这 5ms 再拿回来，方向是让颜色编码与 MV/DP 并行但**不阻塞游戏队列**（此前 v2 在 game_q 插 Wait 导致 25fps）；
  当前统一版作为稳定默认。

### 13.12 当前双卡链路输入延迟台账（统一机制 fr，`stream1_fr` 23:57 轮）

数据：`logs\stream1_fr\flip_trace.csv` × `logs\lat5\2077\reflex_markers.csv`（同 QPC 时域；marker frame_id = cap_fid + 6905，1473 batch 全匹配；
游戏帧 1582 帧窗口，帧周期 33.32ms，`PresentEnd→下帧 SimulationStart` 间隔 p50 13.26ms）。

| 段 | p50 | p90 | 占 SimStart→real Present |
|---|---|---|---|
| SimulationStart→SimulationEnd | 11.80ms | 13.75ms | 20.2% |
| SimEnd→RenderSubmitStart | 0.10ms | 0.20ms | 0.2% |
| RenderSubmitStart→RenderSubmitEnd | 7.89ms | 9.80ms | 13.5% |
| **SimulationStart→PresentEnd（游戏帧）** | **19.87ms** | **23.14ms** | **34.1%** |
| PresentStart→PresentEnd | 0.90ms | 1.10ms | 1.5% |
| **PresentEnd→consumer cs_ready（B 提交）** | **6.01ms** | **8.13ms** | **10.3%** |
| cs_ready→gen0 PresentStart（等 120Hz 网格） | 6.79ms | 6.89ms | 11.6% |
| gen0 PresentStart→gen0 Present return | 0.90ms | 1.17ms | 1.5% |
| gen0→real Present return（k=4 序列） | 24.77ms | 25.00ms | 42.5% |
| cs_ready→real Present return | 32.45ms | 32.59ms | — |

**合计**：
- **SimulationStart→gen0 Present return（首次可见变化）**：**p50 33.57ms / p90 34.00ms**
  (= 游戏帧 19.87 + handoff/消费端 pipeline 6.01 + 网格等待 6.79 + gen0 Present 0.90)
- **SimulationStart→real Present return（完整真实帧）**：**p50 58.33ms / p90 58.70ms**
- PresentEnd→gen0 present p50 13.60ms / →real present p50 38.41ms；游戏 Present 帧间隔 p50 33.22ms。
- 口径说明：终点是消费端 `Present(1,0)` 返回（上屏提交完成），不含面板实际 flip/扫描（`t_present - fs_sync_us` p50 3.8ms，实际显示再加 ≤~1 vblank）；
  起点是游戏 `SimulationStart`，不含物理输入采样等待（PresentEnd→下帧 SimStart 间隔 p50 13.3ms，若按均匀到达平均还要 +~6.7ms）。
- 结论：双卡链路在输入起点之后的延迟主导项是：(1) 游戏自身 SimStart→PresentEnd 19.9ms；(2) k=4 gen0→real 25ms（若看首次可见变化则不计）；
  (3) 消费端等 120Hz 网格 6.8ms；(4) PresentEnd→cs_ready 跨卡+消费 prep/exec 6.0ms。
  stream fr 把颜色取回压缩到 handoff 6ms 内；相比 WGC 路径约省 10ms（WGC 额外 `wgc_cap` 53.1 vs 42.3）。

#### 13.12.1 修正：含实际 flip（Present 队列深度 4）的输入→画面变化

`flip_trace.fs_present = present_seq - 4`（waitable MAXLAT=4 在飞 4 帧）；第 k 帧实际 flip 时间 = `fs_sync_us` of seq k+4。
按此修正后的台账（统一 fr）：

| 口径 | p50 | p90 |
|---|---|---|
| SimulationStart→gen0 Present return | 33.57ms | 34.00ms |
| gen0 Present return→gen0 **实际 flip** | **29.27ms** | 29.46ms |
| SimulationStart→gen0 **实际 flip（首次可见变化）** | **62.85ms** | 63.13ms |
| SimulationStart→real Present return | 58.33ms | 58.70ms |
| SimulationStart→real **实际 flip（完整真实帧）** | **87.85ms** | 88.13ms |
| PresentEnd→gen0 实际 flip | 42.88ms | 44.99ms |

- 即首次可见变化 = 游戏帧 19.9 + 跨卡/消费端 6.0 + 等 120Hz 网格 6.8 + gen0 Present 0.9 + **Present 队列/flip 29.3ms** = 62.9ms。
- 物理输入到画面变化再加输入采样等待：帧周期 33.3ms，均匀到达平均 +16.7ms（0–33.3ms）⇒ 平均约 **80ms**（输入恰逢 SimStart 时 ~63ms；不含显示器像素响应/外设链路）。
- flip 队列深度 4 是当前最大可压缩项（~29ms）；降低 `MGPU_OWN_MAXLAT` 可换延迟，但需复测 120Hz 稳定性。

### 13.13 下一轮并行化优先级（基于统一 fr 的 62.9ms 台账）

当前 gen0 实际 flip 62.85ms 分解：游戏 19.87 + 跨卡/消费端 6.01 + 等 120Hz 网格 6.79 + gen0 Present 0.90 + **flip 队列 29.27**。

关键点：`cs_ready→gen0 PresentStart` 6.79ms 是“上一批 real PresentStart 后 8.33ms 的下一 vblank”的固有间距；
`cs_ready` 在上一批 real Present 返回后约 0.6ms 到达，已有 ~6.8ms grid slack。因此继续把 handoff（6.0ms）并行化**不会直接降低中位 gen0 flip**，
收益主要是余量/防滑格，以及支持降低 flip 队列深度。

优先级：
1. **降 flip 队列深度（最大直接收益）**：当前 MAXLAT=4 → flip 队列 ~29.3ms；`cons_2077_stream_fr_m3.bat`(MAXLAT=3)/`_m2.bat`(MAXLAT=2) 已建，
   预期 m3 省 ~8ms、m2 省 ~16ms（需验 120Hz 稳定；早期 WGC 下 m2 掉 89–113fps，m3/4 较好，统一 fr 需重测）。
2. **消费端 prep 内并行**：`C/conv`（fr 颜色解码 ~2.15ms）与 `C/dec_up2`（MV/DP 解码 ~2.4–3.2ms）现在同一 `q_prep` 串行；
   拆两个 COMPUTE 队列/两个 fence，Execute 等两者 → 省 ~2–2.5ms GPU 尾，增加余量/抗抖动（当前 grid wait 吸收一部分，
   主要收益是给 m3/m2 留余量、避免滑格）。
3. **生产端 encode 内并行**：统一列表里 fr 颜色 encode 与 MV/DP encode 在 `g_copyq` 同列表串行；可拆第二条 DIRECT 队列
   （颜色/ MVDP 分开，槽 fence 在颜色队列 Wait MVDP fence 后 signal；**绝不在 game_q 插 Wait**）→ 期望 handoff −1~2ms 余量。
   注意 fr_codec 全局 descriptor ring/scratch 跨队列并发安全与 backbuffer 状态。
4. **部分就绪流式（partial fence）**：生产端颜色与 MV/DP 分别 signal，消费端谁先完成先解码（颜色 decode 与 MVDP decode 本就要并行）；
   可把 PresentEnd→cs_ready 从 6ms 再压缩，但需要协议/共享槽双 fence 改动，复杂度高。
5. **消费端预取与 depth-1 解锁解耦**：当前 worker `wait_room()` 等 presenter 取走批后才 capture/prepare；
   可只把下一 publication 的 decode 预取到本地/spill（不提前填 PrepSlot，避免 early_release 的 +33ms），让 decode 与当前批呈现重叠。
6. 不可并行/基本固定：游戏 SimStart→PresentEnd 19.9ms；k=4 gen0→real 24.8ms（若口径为首次变化则不计）；
   grid 6.8ms（已是最早下一 vblank）；flip 队列 29.3ms 只能用更低 MAXLAT（#1）。

### 13.14 并行拆分落地（2026-12-23 00:24，默认 ON）

**Phase 1 生产端：MV / DP / colour 独立传输队列**（`MGPU_SPLIT_STREAMS=0` 可回退统一单列表）
- `xm_producer_state_win` + `xm_tx_layout_win`：新增 DP/colour 各一条 DIRECT 队列 + per-slot allocator/list 环（`g_dp_q/g_col_q`, `kCopyRing`）+ 完成 fence（`g_dp_done/g_col_done`）。MV(+UI) 仍用 `g_copyq/g_list/g_copy_done`。
- 适用条件（否则自动回退统一单列表）：plan MV/DP=fr_direct、colour=stream+fr、UI slots=0、无 resample（`slot w/h == render w/h`）。
- `split_fr_submit`：三流都等 `g_frame_fence` 后在各自队列并发录制/提交（MV=g_copyq，DP=g_dp_q，colour=g_col_q）；`g_copyq` 在 MV list 后 GPU-side `Wait(g_dp_done)`/`Wait(g_col_done)` 再交 `publish_frame` signal 槽 fence；**game_q 不插 Wait**。
- 共享 `FrCodecGpu` descriptor 环 kRing=16：CPU 录制顺序 mutex 递增、GPU 并发使用不同 ring 槽；三流 × ≤4 在飞 <16，保持安全。

**Phase 2 消费端：颜色 decode 独立 q_col**（`MGPU_SPLIT_DECODE=0` 可回退）
- `HostCtx` 新增 `q_col` COMPUTE + `col_fence/col_val/col_alloc[4]/col_list[4]`；host_init 与 q_prep 同步创建（失败回退）。
- `stage_prepare`（stream 颜色）：颜色 `colour_source->prepare` + `convert` 录到 `col_list[ci]`，在 `q_col` 提交并 signal `col_fence`；MV/DP decode 仍在 `q_prep`；`q_prep` 在 Signal `prep_fence` 前 GPU-side `Wait(col_fence, col_val)`（join），呈现侧仍只等 `prep_fence`，PrepSlot/sink 所有权不变。

**复现台验证**（fr unified + 双拆分，12s）：`split decode ON`、`present: split streams ON`、
`out=120.0 / rpp=1.00 / exit=0`、`stream(C) ok=30/30 fail=0`、`stream(P) n=30 fail=0`、pair2 strict 100%、无 DEVICE REMOVED。
下一步：2077 真机 `cons_2077_stream_fr.bat`（及 m3/m2）验证 handoff/延迟与稳定性；`MGPU_SPLIT_STREAMS=0`/`MGPU_SPLIT_DECODE=0` 可逐项 A/B 回退。

### 13.15 fr / fr_m3 / fr_m2 真机数据分析（2026-12-23 00:30-00:33，双拆分 ON + K=4 固定）

三份 60s 日志（`logs/stream1_fr`、`stream1_fr_m3`、`stream1_fr_m2`）结论：**116/117Hz 回落是输入节拍 < 30fps 被固定 k=4 线性放大，不是显示卡过载掉 vblank**。
- 所有 run 都满足 `out_meas ≡ 4 × in_hz`（out/(4·in) = 1.000，min ≥ 0.998）；平均 in = 29.65 / 29.84 / 29.17 → 平均 out = 118.59 / 119.38 / 116.66，rpp 升到 1.01 / 1.005 / 1.029。
- 输入抖动来自上游：生产者 `present_trace` 游戏 Present 间隔 p50≈33.4ms、p90≈36.4-36.8ms、p99≈41-42ms（>34ms 约 35%）；`lim_trace` tick=33333us、pace_k=4、anti_burst 固定网格，实际 enter 间隔 p90≈35.3-35.8ms，迟到整格跳过 → 平均输入 29.2-29.8fps。消费者侧 `late/credit_stall/skip/pairmiss/starve=0`，`badseq=0`，`pres_exec` p50≈8.35ms，不是掉帧来源。
- 三者对比：fr（MAXLAT4）ratio 0.9888 / ≥119 42/57 / 大间隔 69 / waitable 0.81ms(max14.0)；fr_m3（MAXLAT3）ratio 0.9941 / ≥119 47/57 / 大间隔 43 / waitable 4.4ms(max12.8)，本样本略好主要因输入均值高 0.19fps，但其 Present 等待余量更小；fr_m2（MAXLAT2）ratio 0.9714 / ≥119 25/57 / 大间隔 183(11.6%) / waitable 6.28ms(max21.3 > 16.7ms) / submit_stall 157(max23.2) —— maxlat2 使 Present(1,0) 等 flip credit 抖动放大并卡住 depth1 prep/采集，输入均值降到 29.17，out=4·in → 严重掉帧。
- 延迟中位：fr cap37.3/real70.6ms；fr_m3 39.3/72.6ms；fr_m2 38.8/73.4ms；建议保留 fr（MAXLAT4）或 m3，禁用 m2。
- 并行拆分观察：生产端 split streams ON；消费端 split decode ON，但 `prep conv=0.00 dec+up2≈4.7-5.5ms`（q_col 并行后 q_prep 时间戳跨度反而翻倍），总预算仍够；需用 `MGPU_SPLIT_DECODE=0` / `MGPU_SPLIT_STREAMS=0` 做同场景 A/B 验证是否增加抖动。

### 13.16 编解码/预取埋点与首次 harness 分析（2026-12-23 00:55）

新增埋点（默认开启，无开关）：
- 生产端 split 路径：`g_copyq`(MV) / `g_dp_q`(DP) / `g_col_q`(colour) 各一组 `GpuTimer`，1Hz 输出 `[split] enc mv/dp/col=..ms` 并写 `perf_stage`（`enc_mv_split/enc_dp_split/enc_col_split`）；同时落 producer 日志。
- 消费端 `q_col`：`HostCtx.gt_col` 测 `prepare+convert`，1Hz 输出 `[gpu] col dec=..ms` 并写 `perf_stage`（`col_dec`）；`gt_prep`/`gt_pres` 保持不变。
- 预取计数：`HostCtx.pf_call/made/hit/miss/inval/nonew/fwait/busy`，1Hz 输出 `[gpu] pf ... (cum)`。

harness fr 12s 结果：
- 生产端 split GPU 编码：MV p50≈1.0–2.9ms、DP p50≈0.8ms、colour p50≈0.26ms；三条队列末值均 n=1，说明 timer 工作正常；harness 下 MV 是最慢流（2077 4K 待真机复核，尤其 colour）。
- 消费端：`col dec` p50≈1.9ms；`prep dec+up2` p50≈3.25ms（conv=0）；两者合计 ~5.2ms，但 q_prep 时间戳跨度仅 3.25ms，提示存在重叠或计时被并发影响，需真机加队列级起止时间确认。
- **预取计数确认 `made=0 hit=0 miss≈300`（12s），`nonew≈202k`**：packet 路径在 `stage_capture_packet` 里是**先 acquire 当前帧再 prefetch**，`pair_last_seq` 已推进到当前帧；等下一帧发布时又被 acquire 先拿走，prefetch 永远找不到 `frame_key > pair_last_seq` 的新 publication（idle 里轮询几乎全是 nonew）。因此 `dec+up2` 每帧都在 prep 里执行，预取从未生效 —— 这是下一步可安全修复的明确优化点（把 prefetch 调到 acquire 之前，或 acquire 后按当前帧 prefetch），预计可把 MV/DP decode 移出 prep 关键路径。

### 13.17 预取修复（packet 路径，2026-12-23 00:57）

根因：`stage_capture_packet` 原先在 `acquire` 之后才调用 `try_prefetch_new_publication`；acquire 已把 `pair_last_seq` 推进到当前帧，新 publication 又被下一轮 acquire 先拿走，prefetch 永远看不到 `frame_key > pair_last_seq`（实测 `made=0 hit=0`，`nonew` 20 万+）。

修复：把 prefetch 调用移到 `acquire` 之前（idle 分支保留调用）；命中时 prep 直接使用 local，不再每批 decode MV/DP。
harness fr 12s 验证：`pf made=271 hit=264 miss=9 invalid=8`，`prep conv=0.00 dec+up2=0.00`（命中时），`col dec≈2.0ms`，`out=120 / rpp=1.00`。
2077 4K 真机待跑：`cons_2077_stream_fr.bat` / `_m3.bat`，观察 `[split] enc`（预计 colour 为慢流）、`[gpu] col dec`、`[gpu] pf ...` 命中率与 `dec+up2`。

### 13.18 预取修复后 2077 4K 真机 A/B（2026-12-23 01:01-01:04，m3 先跑、fr 后跑）

**生产端 split enc（4K，1Hz GPU 时间）**：
- fr(m4)：MV p50 4.29 / p90 6.91 / max 8.57ms；DP p50 3.52 / p90 4.03；colour p50 4.81 / p90 6.89 / max 9.91ms。
- m3：MV 4.40/6.86/7.79；DP 3.63/3.99；colour 4.71/6.37/9.86ms。
- 三流 sum 均值 13.5ms vs max 均值 5.3ms ⇒ 拆队列确实并行（约省 8ms）；4K 下 **MV 与 colour 并列慢流**，DP 快 ~1.2ms；colour p90 ~6.4-6.9、max~10ms。

**消费端预取/解码**：
- pf：fr made1517 hit1498 miss231 invalid31；m3 made1579 hit1567 miss162 invalid22（命中率 86.6% / 90.6%）。
- `prep dec+up2`：旧 pre-pf fr p50 5.10 / p90 8.45 / max 12.81ms → 新 fr **0.00 / 6.54 / 11.45**，m3 **0.00 / 0.00 / 9.83**；命中帧不再在 prep decode MV/DP，仅剩余 miss 帧有 ~6-11ms 尖峰。
- `col dec`（新埋点）：fr p50 5.18 / p90 7.84 / max 10.45ms；m3 p50 4.70 / p90 6.75 / max 8.31ms。
- `pres_exec` p50 8.34ms 不变，p90 11.0-11.3ms。

**帧率/稳定性**：
- fr：ratio 0.9785，mean in 29.36 / out 117.41，≥119 25/57，大间隔 92，gen0 flip 队列 29.89ms，[lat] cap36.0 / real69.0ms，waitable avg0.47/max22.15ms。
- m3：ratio 0.9789，mean in 29.40 / out 117.61，≥119 28/57，大间隔 88，gen0 flip 队列 21.78ms，[lat] cap39.0 / real71.5ms，waitable avg4.10/max16.85ms。
- 对比旧 pre-pf fr：ratio 0.9888 / in 29.65 / out 118.59 / flip 队列 28.85 / lat 37.3/70.6；**新轮稳定性略低来自输入更差**（game present p90 38.2-38.3ms / p99 43.7-44.3ms / >34ms 41-43%，旧轮 p90 36.7 / p99 42.6 / >34ms 39%），且 `out=4*in` 仍精确成立（out/(4in)=1.000），消费者没有额外掉帧。
- 延迟：预取修复对 `real_at_present` 带来约 1-1.6ms 改善（fr 70.6→69.0；m3 72.6→71.5），中位受网格 slack 吸收；m3 实际 flip 仍比 fr 低约 8ms。

**后续**：① 剩余 10-13% prefetch miss 多因选 oldest publication 与 acquire 选 newest 不一致 / fence 未完成 / L5 猜测冲突，下一步对齐选择逻辑并统计 miss 原因，目标命中 >99%、消掉 prep 6-11ms 尖峰；② 4K colour decode p50 ~5ms、encode p50 ~4.8ms 是下一个明显热点，降 fr 码流字节或优化 colour 编解码收益会同时落到生产端争用与消费端；③ 本轮输入抖动更大，需同场景复测才能公平比较稳定性。

### 13.19 生产端关键路径排查、marker 清理与 prefetch 收尾（2026-12-23 01:12）

**生产端关键路径排查（基于 01:02-01:04 真机日志）：**
- 游戏线程 CPU：producer metrics `rec_avg≈0.14ms`、`tot_avg≈0.37ms`（含 wait_ring），`skip slot/ring/credit=0`、`wait_slot_max=0`、`fail_enc=0`；无 CPU 阻塞。
- 渲染卡 GPU：split enc 4K 总工作量均值 MV4.3-4.4 + DP3.5-3.6 + colour4.7-4.8 ≈ **13.5ms/帧**（p90 MV/colour 6.9、max ~10ms）；并发后墙钟均值 5.3ms，但 GPU 总占用不变。游戏 4K GPU 已接近 33.3ms 预算（`acc_p50≈34ms`、`gpu_busy_p50≈30-35ms`），encode 尖峰把游戏帧推过 33.3ms → limiter anti_burst 整格跳过（game present p90 38.2-38.3 / p99 43.7-44.3ms / >34ms 41-43%）→ 平均输入 29.4fps → `out=4*in` 回落到 117.4-117.6。**当前输入抖动的主因是渲染卡 GPU 争用（colour/MV encode）而不是 CPU 或队列等待**。
- 新增 metrics：`wait(ringw_sum/ringw_max)`（split wait_ring CPU 等待）+ split `sub_avg`（Execute/Signal 提交 CPU）供下一轮确认。

**marker 盖章：**
- stream colour（packet）颜色与 MV/DP 同槽同 fence、frame_key/frame_id 走 metadata；`colour_tx_allow_marker()` 对 stream 返回 false，日志 `mk_ok=0 mk_skip=0`，`MGPU_MARKER=1` 实际不盖章。已把 `prod_2077_stream.bat` 改为 `MGPU_MARKER=0`，并在 `xm_record_win.cpp` 提前跳过 marker 块。
- `dxgi_hook` 的 `present_marker()` 调用**必须保留**：stream 模式下它走 `stream_colour_present_hook`（Present 时刻捕获后缓冲/菜单 colour-only），不是 marker 盖章。

**prefetch 收尾修复：**
- early prefetch 改为与 `StreamColourSource::acquire`/`XmConsumer::acquire` 一致：扫描时要求槽 fence 已完成，默认选**最新** publication（FIFO 开关时最旧）；
- packet 模式下禁用 L5 的“下一槽猜测”预取，避免 speculative pf_valid 与 acquire 选帧冲突；
- harness fr 12s：`pf made=304 hit=303 miss=2 invalid=1 fwait=0 busy=0`，`prep dec+up2=0.00` 全命中，`out=120 / rpp=1.00 / exit=0`（旧版 miss 9/271，真机 miss 162-231）。

### 13.20 本轮收尾与下一阶段交接（2026-12-23）

- 本轮完成：统一颜色、生产端三队列拆分、消费端 q_col 拆分、split/col/prefetch 埋点、prefetch 两级修复（先移到 acquire 前；再对齐 acquire 选最新 completed、禁用 packet L5 猜测预取）、marker 盖章清理、生产端 metrics `ringw/sub` 补充。
- 当前构建（01:12）已部署；harness fr：`pf made=304 hit=303 miss=2 invalid=1`、`prep dec+up2=0.00`、`out=120 / rpp=1.00 / exit=0`；**最终版 prefetch 尚未跑 2077 真机**（01:02-04 数据是上一版 prefetch，miss 162-231）。
- 2077 基线：生产端 4K split enc 总 GPU 工作量 ≈13.5ms/帧（MV4.3-4.4/DP3.5-3.6/colour4.7-4.8）；消费端 col dec 4.7-5.2ms、pres_exec 8.34ms；colour 23.3MB/frame（1.36×）；输入抖动主因是 render GPU 争用（游戏 Present p90 38.2ms/p99 44ms，out=4*in，平均 in 29.4）。
- 下一阶段编码/传输优化（独立程序/复现台快速迭代，最后统一真机）详见 [`72_CODEC_TRANSFER_OPTIMIZATION_HANDOFF.md`](72_CODEC_TRANSFER_OPTIMIZATION_HANDOFF.md)：P0 补 MV/DP coded bytes+ablation，P1 warp scan/打包/row decode，P1.5 kSlotWords 128B 对齐，P2 tile 64x8/predictor v3，P3 colour 通道去相关；保留 `present_marker` 钩子、不在 game_q 插 Wait、m2 不可用。
