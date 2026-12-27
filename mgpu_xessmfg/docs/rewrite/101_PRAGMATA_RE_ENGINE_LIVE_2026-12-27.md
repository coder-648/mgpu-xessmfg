# 101 · PRAGMATA（RE Engine）live 接入 + k 失效分析（2026-12-27）

> 目标：`E:\PRAGMATA\PRAGMATA.exe`（RE Engine + SL 同时做 SR/FG → 走 SL tag lane）。
> 结论：**画面/数据链路跑通**（4K DLAA + DLSS-G、pair/exec 全过、无白屏），
> 自动 k 在 RE Engine 上**退化为「只升不降」**（见 §5），本轮已加 3 个 env 开关修它。

## 1. 部署要点（RE Engine 和其它游戏不一样）

| 项 | 处理 |
|---|---|
| DLL/配置读取目录 | 进程级重定向到 **`E:\PRAGMATA\_storage_`** → `dxgi.dll`/`nvngx_dlssg.dll`/`fakerFG.dll`/`xess_mfg_producer.dll`/`shaders\*.cso`/`fr_codec.hlsl`/`fr_codec.cfg`/`mgpu_shim.ini` **两目录各一份**（`deploy_pragmata_inst.bat`） |
| REFramework（`dinput8.dll`） | 与我们的交换链钩子冲突 → 改名为 **`dinput8.dll.off`**（恢复即改名回来） |
| SL tag 在 **render pass 内** 调用 | depth→R32 转换必须用 **`MGPU_DEPTH_CONVERT_OWN_QUEUE=1`**（记到我们自己的队列/命令列表，不碰游戏 list 状态） |
| SL 配置 | `MGPU_SL_TAG_LANE=1` `MGPU_FAKE_SL_PLAYER=1` `MGPU_STRIP_DLSSG=1` `MGPU_SL_HUDLESS_AS_COLOUR=0` `MGPU_SL_IGNORE_EVAL_TAGS=0` `MGPU_SL_MV_PROBE=1`（不给 FORCE_UNREAL） |
| 消费端 | `MGPU_OWN_DEPTH_INV=1`（flags InvertedDepth）、`MGPU_OWN_JITTERED_MV=0`、auto k、stream colour |
| 脚本 | `pragmata_tag_env.bat` / `prod_pragmata_live.bat`（写两份 ini）/ `cons_pragmata_launch.bat` / `cons_pragmata.bat` / `start_pragmata_live.bat` / `stop_pragmata_live.bat` / `deploy_pragmata_inst.bat`；`inst_2077_report.py` 已加 PRAGMATA 标题 |

## 2. 两个崩溃/白屏根因（已修）

1. **`Fatal D3D error (1, E_FAIL 0x80004005)`**：REFramework 也 hook D3D12/Present，和我们的交换链 vtable 钩子叠加 → Present 返回 E_FAIL。隔离证据：`dinput8.dll` 在 → 崩；改名 `.off` → 同钩子完全正常；反向 `MGPU_DXGI_HOOKS=0` 也正常。
2. **`0xC0000005` in `nvwgf2umx`**：RE 在 **active render pass 内** 调 `slSetTag`，我们在游戏 command list 上做 `SetPipelineState/SetComputeRootSignature/SetDescriptorHeaps`（非法）→ 驱动崩。修：`MGPU_DEPTH_CONVERT_OWN_QUEUE=1`。
3. **attach 时白屏 30s 自恢复**：producer `adopt recreated slot fences`（新 fence 计数从 0）而消费端拿到旧 `data_fence` 大值 → `queue->Wait` 永不完成 → 整队列卡死；producer 后来真 relayout 才恢复。修：`shared_fence_queue_wait()` 先 CPU 有界等 50ms，未到就不排 GPU wait（`host 2c256336…`）。

## 3. 关键实测数据（`logs\instpragmata_live`）

- 格式：`sl: lane formats mv=3840x2160 fmt=34 depth=3840x2160 fmt=19`，`MV/depth unified ... conv=1`，`sl_cam fov≈58° inv=1`，`tags=0x201B`，`mvecScale` 旧 SL 未报 → 按 1.0。
- 画质：`pair2 strict` / `pair marker` **100%**，`exec stats ok=840/960/1800 fail=0`，`4X-VERDICT TRUE-4X×3`（k=4）、`SKIP-K`(k≥5 按设计)、`[fg-data]` 仅 `colour_only` hold（1X/菜单）。
- **游戏原生 65 fps**（GPU 探针 wall 15.3ms；FG 关时 `perf_producer.csv frames=65.3/s, pub=0`）。
- 打开 DLSS-G 后：限帧器把游戏**真压住**到 `120/k`（k=5→24fps、k=6→20fps；探针 wall = tick）。
- `exec`（fence 墙钟，含等待）：k=4→20.9ms / k=5→26.4–27.0 / k=6→34.2–36.1，对应 tick 33.3/41.7/50.0 → **k=4 批周期 34.7ms 略超 tick 1.4ms → out 掉到 112.8**；k=5 能稳但偶发迟到；k=6 稳定 out=120。
- 探针 `intercepts`（每帧 ExecuteCommandLists）：**p50=6, max=7**（Khazan 也是 p50=5 → 说明该阈值只在 2077 有效）。

## 4. 自动 k 为什么在 RE 里失效（本轮复测现象）

`events_consumer.csv` 全程 `gpu90=0.0/0.0`、`Ftail=0.0`：
1. **`ip50 >= 8` 过滤**：RE 每帧 6–7 次提交 → 探针 116770 行样本 **全部被丢**；
2. **`busy >= 0.5×wall`**：限帧器真压住游戏时 wall = tick（50ms），busy=17.4 → 0.35 → 仍判“非 GPU-bound”丢掉；
3. **`slipfast` 单批触发**：一次 `take max=26.6ms` 迟到 → `out 113.4` → k 永久 +1；
4. 模型只在分别判「输入供给」与「我们 exec 容量」，没判 `game_gpu + exec ≤ k×8.33ms`（这里真正的约束）。

现象：`5→4(down, 唯一一次来自限帧器瞬时松开的 cap_ms=22.14)→0.6s 后 slipfast 4→5→slipfast 5→6→1s 后 down 6→5→又被 slipfast 拉回 6 → 停在 k=6(20fps 输入)`。

## 5. ★★ 正确解法：DXGK 每进程真实 GPU 忙时（引擎无关，取代上面两条启发式）

> 结论先说：**问题不在 k 算法的公式，而在 GPU busy 的采集方式依赖引擎形态**。
> 旧探针 hook `ID3D12CommandQueue::ExecuteCommandLists` 并按帧求和，天然依赖
> ①每帧提交条数（UE 15~30 / RE 6~7）、②帧边界=我们的 Present（限帧压住时 wall=tick）。
> 换成**内核自带的每进程 GPU 运行时间**后这两条依赖全部消失。

### 5.1 数据源
`gdi32.dll!D3DKMTQueryStatistics`（SDK：`d3dkmthk.h`）：

* `D3DKMTOpenAdapterFromLuid(LUID)` → `hAdapter`（LUID 取 `ID3D12Device::GetAdapterLuid()`）
* `D3DKMTQueryStatistics(PROCESS)` → `NodeCount`（本机 AMD RX 6750 GRE = 15）
* 每帧 `D3DKMTQueryStatistics(PROCESS_NODE, NodeId=0..N-1)` → `ProcessNodeInformation.RunningTime`（**µs**，内核按「进程 × 引擎」累计的真实 GPU 执行时间）
* `hProcess = OpenProcess(...)`（失败退回 `GetCurrentProcess()` 伪句柄，实测同样有效）
* ★★ **单位是 100 ns，不是 µs**（SDK 头注释写的是 µs，实测打脸）：
  `10×1GiB` 拷贝 wall=74.7ms ↔ `RunningTime` 增量 741424 → ×100ns = 74.1ms ✔（带宽 290GB/s 也吻合）；
  满负荷 7s 循环增量/1e7 = 6.93s（99% 占用）；两进程并发各 ≈49%（和≈wall）→ 归因公平。
  模块内统一 `raw/10` 换算成 µs。
* ★★ **只能取 node0（3D/graphics 引擎），不能把 15 个 node 相加**：不同 node 是并行引擎
  （3D / compute / SDMA / 视频），同一时刻可同时在跑 ⇒ 相加会超 100%（PRAGMATA 实测：
  各 node 之和 游戏 29ms/帧 + 消费者 37ms/批 > tick 41.7ms，而旧队列探针只有 17ms）。
  → `take_us()` 只返回 node0 增量；`take_sum_us()` 仅作诊断；`take_total_us()` = 整卡 node0（全部进程）。
* 成本实测：**0.52 µs/节点，15 节点 8.6 µs/次** → 每帧调用可忽略

验证（`E:\mgpu_trackb_test\tmp\d3dkmt_test.cpp`，本机 AMD）：给本进程 300×(8×16MB) GPU 拷贝 → `node0 delta = 1 042 084 µs`（≈1.04 s，与拷贝量吻合），其余节点 0 → 数值就是真实 GPU 忙时。

### 5.2 落在哪里
| 位置 | 做法 |
|---|---|
| `include/mgpu/runtime/gpu_busy_dxgk.h` + `src/runtime/gpu_busy_dxgk_win.cpp`（新） | `init(luid)` / `ready()` / `take_us()`（自上次调用以来本进程 GPU µs，全 node 求和）/ `status()` |
| 游戏进程（fakerFG，`gpu_frame_probe_win.cpp`） | `on_queue()` 里拿 device→LUID→`init`；**每次 `on_present()` 调 `take_us()`**，1 Hz 发布到 `DfSync.gpu_own`（`DfGpuOwn{p50_us,p90_us,last_us,nodes}`，`kDfGpuOwnValid`）；`MGPU_GPU_BUSY_DXGK=0` 可关（默认开，与 timestamp 探针独立） |
| 消费者进程（host） | `host_init_win.cpp` 用 `h.dev->GetAdapterLuid()` 起自己的采样器；`host_present_win.cpp` 每批 `pacer_wait()` 后 `take_us()` → `ownGpuMs`（我们每批真实 GPU 成本：XeFG exec + copy + flip） |
| 自动 k（`k_ceiling.h`） | `Input.gameGpuMs`（游戏每帧 p90）/`Input.ownGpuMs`（我们每批）；① **供给**：`Feed()` 直接 `sup_ms = gameGpuMs × gpu_own_safety(1.05)` → `F_tail = 1000/sup_ms`（不再看 intercepts/wall）；② **容量预算**：`ConsProven(k)` 增加 `gameGpuMs + ownGpuMs·(k/curK) ≤ (1−γ)·k/120`（这就是以前缺的“两者之和”判据）；`Config::gpu_own_budget`（默认开）|
| 事件日志 | `k_ceil_request/state` 追加 `gpuOwnG=%.2f gpuOwnC=%.2f`（游戏/我们 的真实 GPU ms） |

### 5.3 仍然保留的两条辅助开关（默认不依赖）
* `MGPU_K_CEIL_SLIP_HOLD`（PRAGMATA=2）：`slipfast` 需连续 2 窗口欠供才升档（单批迟到不再永久 +1）。
* 旧探针的 `MGPU_K_CEIL_GPU_IP_MIN` / `MGPU_K_CEIL_GPU_BOUND`：只在 `gameGpuMs` 不可用（DXGK 失败）时兜底；PRAGMATA ini 已不再设置。

### 5.4 新基线
`fakerFG.dll / dxgi.dll / nvngx_dlssg.dll = 8423ae1bdb344ec7e1ae81a2370ff75b`、
`xess_mfg_producer.dll = 79378b1381c41b7d602fbb49795799e2`、
`mgpu_vrr_host.exe = 5bc32609be853f1ac41f2dcc41f939b9`；
`mgpu_k_ceiling_tests` **146 passed / 0 failed**；host 1Hz 新增 `[host] gpuOwn: game(p50/p90/hz) own=…ms/batch total=…ms/s sum=…` 诊断行；PRAGMATA ini（root+`_storage_`）`62b1fd51…`：`MGPU_GPU_BUSY_DXGK=1`、`MGPU_K_CEIL_SLIP_HOLD=2`、`MGPU_DEPTH_CONVERT_OWN_QUEUE=1`、`MGPU_GPU_PROBE=1`。

## 5.5 ★★ 结论：单卡 FG 自动档的“降 k”靠闭环试探，不靠测游戏 GPU 忙时（2026-12-27 晚）

前面折腾 GPU busy 采集（队列探针 / DXGK）得到的教训：**任何“开环测游戏 GPU 时间”的做法都受口径影响**
（每帧提交条数、限帧是否压住、DXGK 100ns 单位、并行引擎不能相加…），不该成为降档的必要条件。
单卡 FG 的自动 k 的正确形态是**把 k 当拥塞窗口**（AIMD / probe & verify）：

| 方向 | 触发证据 | 说明 |
|---|---|---|
| 升 k（快） | 输出侧欠供：slip / starve / out 掉出带下沿 | 这就是“升 k 容易反映”的那半；`under` / `slipfast` / proactive `slip` |
| 降 k（试探） | 输出稳定贴顶（out ≥ 带下沿、无 slip/starve）+ 我们自己的成本有余量（exec 自己可测）+ dwell | **不再要求先测到游戏 GPU 忙时** |
| 降档验证 | 试 k−1 后一个 verify 窗：out 仍在带内、无 slip/starve → 接受 | 已有 `Transition → Verify` |
| 降档失败 | out 掉出带 → **UNDO 回原档 + 指数退避**（15→30→60→120→300s） | 已有 `NoteDownFail`；代价只有 0.3~0.5 s |

本轮据此改的三处（`k_ceiling.h`，`tests/test_k_ceiling.cpp` 同步）：
1. **降档门槛**：`supplyOk` 从「必须有供给证据且够」改成「**没有供给证据就不否决**（`!supplyValid ||` 够）」
   → 测不到游戏 GPU 忙时也能探 k−1（T24 改成“无供给也能探到 kmin”，新增 T24b“试探失败必 UNDO”）。
2. **proactive `slip` 升档要持续**：`bandLowRun_ >= slip_fast_hold`（连续出带批数，PRAGMATA=2）
   → 修掉 k=4 实测 out≈117.7 时“一窗 115.8（比带下沿只低 0.2）就顶回 5”。
3. 消费者自身成本（`ownGpuMs`）用 EMA(0.3) + 预算门限 1.00×budget；`gameGpuMs` 用 p50。

DXGK 采集**降级为诊断/参考**（不再作为降档必要条件）；旧队列探针同理。

### 5.6 又一处被实测打掉：DXGK 的“每进程 GPU 忙时”在竞争下多计（2026-12-28 00:0x）
真机新数据（`worker_26788_0_1.log` 的 `[host] gpuOwn:`）：

| 量 | 值 |
|---|---|
| 游戏 node0 / 帧 | **p50 16.76ms**（p90 17.7；与旧队列探针 17.2ms 一致 ✔）|
| 我们（消费者）node0 / 批 | **29.4~30.9ms**（exec 记录 22.9ms）|
| 整卡 node0（全部进程） | **780~820 ms/s（≈78~82% 占用）** |
| game×hz + own×批率 | **1110~1140 ms/s** ← 比整卡还大 1.4× |

⇒ 进程级 `RunningTime` 在两者竞争时会重复计时（多队列/重叠），**不能相加、不能当预算门**。
后果：`ConsProven` 的预算项 `game(16.76)+own·(4/5)=23.5 → 40.3ms > budget(4)=34.5ms` 直接把 k=4 否掉
→ k=5 长时间保持（本轮 33s 直到 freeze）。
**处置**：`Config::gpu_own_budget` 默认 **false**（`MGPU_K_CEIL_GPU_BUDGET=1` 可开回来实验）；
降档只走闭环（exec 容量表 + verify/UNDO/退避），DXGK 只作诊断。

## 6. 复测要点 / 待办

0. 口径（2026-12-27 午夜）：`in.gameGpuMs` 用 **p50（典型帧）** 而不是 p90（最坏帧，会把贴边的 k=4 直接否掉）；
   消费者自身 `ownGpuMs` 用 EMA(0.3) 平滑；预算门限 = **1.00×budget**（不留 γ），贴边档先试、失败由 verify/UNDO+退避兜底。
1. 真机复测（直接开 `PRAGMATA.exe`，DLAA + DLSS FG）：
   * `fakerFG.log` 应有 `gpu busy (DXGK): ok(nodes=15)`；
   * host 日志应有 `[host] gpu busy (DXGK): ok(nodes=..)`；
   * `events_consumer.csv` 的 `k_ceil_*` 行应出现 `gpuOwnG=… gpuOwnC=…` 非零，且 `Ftail=1000/(gpuOwnG×1.05)`；
   * 观察 k 能否按真实预算稳定（预期：k 不再单向爬高；`SLIP_HOLD=2` 挡住单批 hiccup）。
2. 若 `gpuOwnG=0`：说明游戏进程里的 `init()` 没成功（看 fakerFG.log 的状态串）或 `gpu_own` 过期（>5s）。
3. 其它游戏（PBZ / Khazan / 2077 / REDengine）也用同一套 DXGK 供给/预算 → 建议各跑一轮，看是否比旧探针更稳（旧探针保留作兜底/诊断）。
4. `gpu_busy_dxgk` 只统计“本进程的 GPU 运行时间”，不含 CPU 侧瓶颈；纯 CPU-bound 场景仍由 `cap_ms`（限帧未压住时的 period）
   与 `exec` 容量表兜住。

## 7. UI 流（2026-12-28）：自动传输 + 自动使用 UI（不动 hudless）

### 结论先讲
* XeFG 有正好对应的模式：**`XEFG_SWAPCHAIN_UI_MODE_BACKBUFFER_UITEXTURE = 2`**（“Interpolate back buffer,
  refine UI using UI texture + alpha”）→ **只要 backbuffer(我们的 colour) + UI 纹理(颜色+alpha)，不需要 HUDless**；
  内部 API 里对应 `Frame::ui`（Resource，+0x48）与 `ExecuteParams::uiComposition`。
* PRAGMATA（FG 打开时）确实提供 UI：SL tag **type 23 = `kBufferTypeUIColorAndAlpha`**
  （3840x2160, fmt 29 = R8G8B8A8_UNORM_SRGB；alpha=覆盖率），同时还有 type 2 = `HUDLessColor`
  （3840x2160, fmt 24 = R10G10B10A2_UNORM）。
* 之前“UI 不生效”第一层原因是**发布时机**：`sl: tag lane … hud=24/0 snap=0`（hudless/UI 看到 24/s、发布 0/s）——
  游戏先 tag SR 集 `[3,4,0,1,13]`（我们此时就 publish 并置 published），UI/HUDless `[2,23]` 在**同一帧稍后单独一批 tag**才来，
  被 `if (g_stage.published) return;` 吃掉。

### 已做（本轮）
* `sl_proxy_win.cpp`：`SlStage` 增 `ui/uiw/uih/ui_state`；处理 `kBufferTypeUIColorAndAlpha`；
  `lane_publish_if_ready(force)` —— “最近 1.5 s 还在给 UI/HL”时**等 UI 到齐再发布**，并把 pending stage 在
  **新 frame_id 开始前强制 flush**（不丢帧）；lane_diag 增 `ui=seen/pub`。
* `dlssg_sink.h` / `dlssg_provider_win.cpp`：`DlssgEvalInput` 增 `ui/ui_w/ui_h`；
  `mgpu_sl_fg_publish(...)` 增 ui 参数；`mgpu_publish_eval` 填 `f.stream[MGPU_FG_STREAM_UI_COLOR]`；
  dedup key 加 `ui`（带 UI 的补发不算重复）。
* `xm_producer_state.h` / `xm_record_win.cpp`：`Pending` 增 `ui/uif/uis/uiw/uih`；`on_record` 记录并提供
  `ui: game UI stream present (%ux%u fmt=%u) n=/s` 日志（先只做“收到”验证，未进槽传输）。

### 下一步（Part 2，UI 真正上屏）
1. **布局**：`kStreamUi` 当前是 patch 语义（R10G10B10A2、patch 几何、且 `MGPU_UI_OFF` 默认可能 0 槽）→
   需给 UI ColorAndAlpha 一条自己的槽配置（RGBA8，输出几何）或把 `kStreamUi` 改成“UI 原图”语义；
2. **producer 编码**：把 `g_pending.ui` 编进 UI 槽（FR codec；4K RGBA8=33MB/帧，先用 alpha-only 或 FR 压缩率评估）；
3. **consumer 解码** → OwnPresenter：`uiTex[2]`（双缓冲）、`uiMode=2`、`ep.current.ui = {uiTex[rs],0,0,W,H}`、
   `ep.previous.ui = {uiTex[rp],…}`、`ep.uiComposition=1`；无 UI 时回退 uiMode=1 (NONE)（现状）；
4. 验证：`[own] exec inputs: uiMode=2 uiComp=1 … ui=…`、UI 不再被插值糊；盯 GPU（k=3 时已 90%）。

### 7.1 已接通（2026-12-28，路径 A：游戏 UI 原图 RGBA8 → XeFG uiMode=2）
* CSO：`fr_encode8.cso` / `fr_decode8.cso`（`/DUIFMT_RGBA8=1`，`build_fr_cso.bat` 新增两条；已部署两目录各 54 个 CSO）。
* `fr_codec_win.h`：`enc_ui8/dec_ui8` PSO（CSO 缺失 `ui8_ready=false` 自动回退）；`encode_ui_direct(..., ui8)` / `decode(..., ui8)`；
  `fr_codec_bridge_win.h`：`fr_encode_ui8_direct()` / `fr_decode_ui8()`。
* 布局：`MGPU_UI8=1` 时 `streams[kStreamUi].format = R8G8B8A8_UNORM_SRGB`（槽宽沿用 codec 槽，264≥258 words 够）；
  `host_run_win.cpp`：`uiMode==2` 时**不**再关 UI 流（原来只放行 0/4）。
* producer（`xm_record_win.cpp`）：`g_pending.ui` 存在（`MGPU_UI8=1`）→ `record_patch_on_title_list()` 里改调
  `fr_encode_ui8_direct()` 把**游戏 UI 原图**写进 UI 槽；`g_patch_on_title` → `kFrameHasUi` 置位；无 UI 时回退老 patch 路径。
* consumer：`host_pipeline_win.cpp` 在 `uiMode==2 && ring.ui_valid(slot)` 时 `fr_decode_ui8()` → `h.ui8_tex`（R8G8B8A8_SRGB, UAV）；
  槽里带 `ui8_ok`；`host_present_win.cpp` 4 处 copy 站点在 uiMode==2 时 `own_presenter_copy_ui*()`（含“无新 UI → 用另一格兜底”）。
* OwnPresenter：`uiTex[8]/uiSt[8]`（RGBA8_SRGB 双缓冲，async 每槽/legacy 4 格），`own_presenter_copy_ui*()`，
  `own_execute_impl` 在 `uiMode==2` 时填 `ep.current.ui / ep.previous.ui` + `uiComposition=1`；`own_presenter_ui_mode()`。
* launcher（PRAGMATA）：`MGPU_UI_OFF=0`、`MGPU_OWN_UI_MODE=2`、`MGPU_UI8=1`（cons 两个 bat + ini；prod bat 设 `MGPU_UI8=1`
  并写入 ini，保证 producer/consumer 布局一致）。

### 7.2 复测看点
1. `xess_mfg_producer.log`：`ui: game UI stream present (3840x2160 fmt=29)`、`[fr] encodeUi8Direct 3840x2160`、`[ui-rec] … cpu=`；
2. consumer：`[own] uiMode=2`、`[own] exec inputs: uiMode=2 uiComp=1 | cur ui=…（非 0）`；`[fr] decode…` 不报错；
3. 画质：UI 是否不再被插值糊（尤其 HUD 文字/准星）；配对/exec 指标仍全过；GPU 占用（加 UI 编解码后看 total ms/s）。
4. 回退：若 `ui8_ready=false`（CSO 缺）或游戏不给 UI → 自动回到 `uiMode=1`（现状），无副作用。

### 7.3 第一次跑 uiMode=2 崩掉的原因（2026-12-28 00:55）
现象：本轮「没有插值」；consumer 从第一批起全是 `[host] MV/Depth copy+upscale failed -> skip frame`，
`mv_fail` 单调涨到 156+；`[fr-dbg] dec#3 … removed=0x887A0001`（DXGI_ERROR_INVALID_CALL）。
producer 侧正常：`ui slots 4 codec 1`、`[fr] encodeUi8Direct 3840x2160`、`[ui-rec] 30~50us/frame`。

根因：**UI 解码目标用了 `R8G8B8A8_UNORM_SRGB` + `ALLOW_UNORDERED_ACCESS`，而 `FrCodecGpu::decode()`
把目标纹理自己的格式原样拿去做 UAV view** —— D3D12 里 **UAV 不能建在 sRGB（也不能建在 TYPELESS）格式上**，
非法描述符 → 整块 device 被拔（invalid call）→ 之后所有 decode 失败（MV/DP 也读不出来）→ 一帧都插不了。

修（三处）：
1. `fr_codec_win.h` `decode()`：UAV 格式对 `R8G8B8A8_UNORM_SRGB / _TYPELESS` 一律映射到 `R8G8B8A8_UNORM`；
2. `host_pipeline_win.cpp`：`h.ui8_tex` 改建成 `R8G8B8A8_UNORM`（UAV 合法；拷进 sRGB 的 `uiTex[]` 是 copy-compatible）；
3. `own_presenter_win.cpp`：selftest 在 `uiMode==2` 时用 NONE（selftest 不提供 UI 纹理，否则误报 `-12`）。

新基线：`mgpu_vrr_host.exe = 8842227f22dfbca9e3597e1e06cc4968`、`xess_mfg_producer.dll = 958efb43fbe0034c840fcff627826924`、
`fakerFG.dll = e98d43fa…`。

## 8. ★ 定论（2026-12-28）：双卡补帧链路**放弃 UI 合成**，只传 colour + MV + depth

### 实测（PRAGMATA k=4，4K DLAA）
| | uiMode=1（NONE，只插值 colour+MV+DP）| uiMode=2（游戏 UI 原图 RGBA8 → BACKBUFFER_UITEXTURE）|
|---|---|---|
| 整卡 node0 | 869 ms/s (87%) | **878–922 ms/s (88–92%)** |
| 输出 | out=118.8（k=4）/ 120.0（k=5）；k=3 有机会 | out 112–120 抖动；**k=3 时掉到 86–102**（UNDO） |
| 每批额外 | — | UI encode（game）+ decode（consumer）+ 33MB copy + XeFG UI refine pass |
| 观感 | UI 被插值（糊） | UI 精修有收益，但**边缘伪影**需继续调 premul/sRGB；且整体不如“省下的 GPU 换稳定 120” |

### 结论
1. **UI 合成的关键在 HUDless**（要“插值干净背景 + 把 UI 原样贴回”），而 HUDless 的传输（4K R10 16MB/帧 + 同几何约束）
   比 UI 原图（RGBA8 33MB/帧）**更贵**；我们已经传了 colour + MV + depth，再加一条 UI/HL 流在双卡上
   （共享内存 + 往返读）成本已经过了收益拐点。
2. 因此 **双卡 FG 默认形态 = colour + MV + depth，`uiMode=1 (NONE)`，`MGPU_UI_OFF=1`**；
   UI 原图路径（路径 A 全套：`fr_encode8/fr_decode8` CSO、`enc_ui8/dec_ui8` PSO、`uiTex[8]`、`ui8_tex[4]` 环、
   `MGPU_OWN_UI_MODE=2` / `MGPU_UI8=1` / `MGPU_OWN_UI_NOT_PREMUL`）**保留为 opt-in**（代码/CSO 都在，设 env 即可再试）。
3. 已回退：`cons_pragmata*.bat`（`MGPU_UI_OFF=1`、`MGPU_OWN_UI_MODE=1`，去掉 `MGPU_UI8`）、`prod_pragmata_live.bat`、
   PRAGMATA 两份 `mgpu_shim.ini`（删 `MGPU_UI8`、`MGPU_UI_OFF=1`）。
4. 单卡（同卡、无传输）场景 UI 合成成本低得多，那条路（uiMode 2/4 + 本地 UI/HUDless）以后在单卡模式里再考虑，
   与双卡链路解耦。

## 9. 双卡（3080 Ti 渲染 + 6750 GRE 消费）+ 绑定诊断（2026-12-28）
- 双卡配置：注册表 `UserGpuPreferences` 把 `PRAGMATA.exe` 指到 adapter 1（3080 Ti，luid 00000000:00012C91）；
  consumer `MGPU_ADAPTER=0`（6750 GRE，luid 00000000:0000FF14）。
- 实测（`[host] gpuOwn:` DXGK node0）：
  | 状态 | 每帧 GPU(p50) | 帧率 | 渲染卡占用 |
  |---|---|---|---|
  | k=5 | 20.0ms | 24 | 48% |
  | k=4 | 18.6ms | 30 | 56% |
  | k=3 | 18.7ms | 40 | **74%**（max 81%）|
  整轮均值 637 ms/s = **64%**（与任务管理器 65% 一致）。**每帧 GPU 成本恒定 18.6–20ms，占用率只是帧率的函数**。
- k=3 守不住的原因不是消费卡/GPU，而是**游戏自身 CPU-bound 窗口**：`cap: Starved in=32.2 work=31.4` 而
  `game(p50=20.03)` ⇒ 31.4ms 里 GPU 只占 20ms。此时升 k 到 4 是保持 out=120 的正确动作。
- 我们的成本可忽略：producer `[split] enc wall p50=0.87/max=1.05ms`（CPU/帧）、GPU 编码 ≈0.8ms/帧（≈3%@40fps）；
  consumer 真实 GPU 8.5–13ms/批（`[gpu-tl]`：exec 8.2–10.8ms，prep 0/4.7–8.8ms，与 exec 重叠）。
  DXGK `total` 80–92% 是把 `queue->Wait(fence)` 计入 running time 的假读数。
- 诊断加在 `[host] cap:` 行尾：`| gamegpu=… gpu%=… bound=CPU|MIX|GPU tick=… over=0|1`
  （`gpu% = 每帧 GPU / 每帧 work`：<70% CPU、70–85% MIX、≥85% GPU；`tick=k·1000/C`，`over=1` 表示 work>tick 必然掉档）。
  host `mgpu_vrr_host.exe = cfd768979b23c2f248c2057d9b7f362c`。
- 其它：`MGPU_HOST_CLICK_THROUGH=2`（httransparent，去 WS_EX_LAYERED）对消费卡占用无明显影响（不是 DWM 的锅）。

## 10. 自动 k 抖动根因：换档瞬间 0.6s out 窗混两档（2026-12-28）
- 数据（`lim_trace.csv`）：限帧器节拍是**精确的** —— 周期 p50/p10/p90 = k·8.333ms：
  k=3 → 25.0 (24.9–25.1)、k=4 → 33.3 (33.2–33.4)、k=5 → 41.7 (41.5–41.8)；present_done 与 sleep 调用 1:1。
  ⇒ 「reflex 相位过供」被排除（此前根据 `[phase-dbgR] wait/wake2pub` 的推断不成立）。
- 真因：**换档所在的那 1 秒内两类 tick 混跑**（例：同一秒 19 批 tick=33.3 + 15 批 tick=25.0 → 34 帧/s）。
  消费者 0.6s `PresentCount` 窗跨了两次 k ⇒ `in(34)×k_new(4)=137 > 120`（OVER_SUPPLY）→ 呈现被 120 削顶
  → `out_meas` 112–115 → 被判 `under/slipfast` → 升到 5 → 再试探降档，来回换档。
- 修复（`host_present_win.cpp`）：**k 变化时清 out 滑窗**（与状态变化清窗同处）：`g_kcm.wn = 0`。
  `out_settled` 需要 ≥0.4s 样本，verify 自然等齐；out 只在单一 k 下统计。
- 基线：`mgpu_vrr_host.exe = 98b562bf7a19bfa14f7694470c699863`（`bin\`）；`mgpu_k_ceiling_tests` 146/0。
- 另加绑定诊断（见 §9）：`cap:` 行 `gamegpu= gpu%= next%= bound=GPU|TIGHT|SLACK tick= own= over=`。

## 11. 4→5/5→6「假升档」：1s 瞬时跌到 114.3~114.5（GPU 还 SLACK）(2026-12-28)
- 统计（`worker_28008_0_1.log`，1s 窗）：
  | k | 窗数 | out mean | p50 | <116 | <114.84(升档阈值) |
  |---|---|---|---|---|---|
  | 4 | 47 | 116.1 | **119.0** | 5 | **5** |
  | 5 | 23 | 119.0 | 119.9 | 3 | 0 |
  | 3 | 13 | 115.7 | 118.8 | 2 | 1 |
- 换档序列：`4→3 down(out 120)` → `3→4 under(out 111~116)` → `4→5 slipfast/under(out **114.3~114.5**)` → 回 4 → 再探 3 … 共 25 次换档/69s；
  所有 4→5 / 5→6 的触发时刻 `out = 114.3~114.5`，**只比阈值 114.84 低 0.3%**，且同刻 `bound=SLACK`（gamegpu 19~21ms、tick 33.3、gpu% 62%）。
- 跌的原因不是 GPU：`[own] take: avg=2.30ms max=20.15ms`、`[host] loop prep=10.88ms submit=13.34 period=30.99ms -> 32.3/s`
  —— 换档瞬间一批迟到 ~20ms → 该秒 out 114.5；`[perf] 10s` 窗口也能看到（out=101.9）。
- 判据错位：升档 `underOutNow = bandLo*(1−0.01)=114.84`、slip 门 `outBelowBand = bandLo=116`，
  而 **verify 允许到 `bandLo*(1−verify_tol)=112.52`** —— 升档比降档校验还严 0.3%，必然 3↔4↔5 抖。
- 修复：新增 `Config::band_edge_frac`（默认 0 = 旧行为 bandEdge=bandLo），env `MGPU_K_CEIL_UNDER_FRAC`
  同时设 `under_frac` 与 `band_edge_frac`；PRAGMATA 设 **0.03** → 两者都按 112.5 判（与 verify_tol 对齐）。
  默认不改其他游戏行为（`mgpu_k_ceiling_tests` 146/0 仍全过）。
- 基线：`mgpu_vrr_host.exe = a86cf1c1bf38c389a8f6a6e8002c21f3`；`cons_pragmata*.bat` 加 `MGPU_K_CEIL_UNDER_FRAC=0.03`。

## 12. 用 DXGK 的 gpu_busy 回到 2077 自动 k（不再调参数）(2026-12-28)
- 结论（用户口径）：2077/PBZ/Wuchang 的自动 k 是「gpu_busy（每帧真实 GPU 忙时）→ 供给 F_tail → 降档」的模型；
  PRAGMATA 的 3↔4↔5 抖动根源是**旧的 gpu_busy 探针在 RE 上拿不到样本**（每帧只有 6~7 次
  ExecuteCommandLists，`intercepts_p50≥8` 过滤全丢；且限帧 wall=tick 时 `busy/wall` 门也不成立），
  之前几轮都在改阈值/容差（参数），治标不治本。
- 新的 gpu_busy 源（已在位，本轮正式接入自动 k）：
  `gdi32!D3DKMTQueryStatistics(PROCESS_NODE).RunningTime`（内核按「进程 × 引擎」累计的真实 GPU 执行时间）。
  - 单位 **100 ns**（校准：10×1GiB 拷贝 wall 74.7ms ↔ 增量 741424）；
  - **只取 node0**（15 个 node 是并行引擎，相加会重复计时：实测 game 16.8 + own 29.4 > 整卡 78%）；
  - 引擎无关：不看提交条数、不受限帧 wall 拉长影响（wall=tick 时 p50 仍是真实值）；
  - 实测 PRAGMATA：游戏每帧 p50 18.6~21.2ms、p90 19~27ms（与旧探针 17.2ms、任务管理器 65% 一致）。
- 接入方式（**= 2077 同一套口径**，`host_present_win.cpp`）：
  1. 来源选择 `MGPU_K_CEIL_GPU_SRC=auto|dxgk|probe`（auto：探针有样本用探针(2077/PBZ/Wuchang 不变)，
     否则用 DXGK(PRAGMATA)）；
  2. 样本进入 2077 的平滑器：8×1Hz 中位 + 轻载快速跟随（newest<0.75×med → 最近 2 样本均值）；
     `gpu_game90 = med × safety(prod_ok?1.10:1.25)`，`gpu_busy90 = gpu_game90 + prodCostMs`；
  3. `Feed()`：`sup_ms = gpuGame90 + prodCost → F_tail=1000/sup_ms`（DXGK 来源时 `gpuBusyAuthoritative`
     跳过 `gpu_bound_frac` 的 busy/wall 门 —— 该门只为过滤旧探针在菜单/加载的小样本）；
  4. 采样口径开关 `MGPU_K_CEIL_GPU_SAMPLE=p50(默认，同 2077 b50)|p90`（RE 帧时间方差大：p50≈19 / p90≈27）。
- 同时**撤掉所有 PRAGMATA 专用阈值补丁**：`MGPU_K_CEIL_UNDER_FRAC=0.03`、`MGPU_K_CEIL_SLIP_HOLD=2`
  （bats + 两份 mgpu_shim.ini 都删了，回 2077 默认判据）。
- 其余改动保留：`k 变更清 out 滑窗`（§10，混档窗导致的假欠供，与阈值无关的真 bug）、
  `cap:` 行绑定诊断（§9）、`Config::band_edge_frac`（默认 0，未启用）。
- 基线：`mgpu_vrr_host.exe = 8af9b331acbea28bdef68aa8a568c0ea`；`mgpu_k_ceiling_tests` 146/0。
- 预算判据 `gpu_own_budget` 仍默认关（DXGK 跨进程相加会重复计时，不能当"游戏+我们"的预算）。

## 13. 探针 vs DXGK 对比 + 放宽探针门槛让 2077 那套探针在 RE 上可用 (2026-12-28)
- 对比（同一轮真机，PRAGMATA 4K DLAA）：
  | 量 | 旧探针 `gpu_busy_pragmata.csv`（逐帧） | DXGK `gpuOwn`（1Hz 窗） |
  |---|---|---|
  | 每帧 GPU busy | **p50 18.03ms / p90 21.0ms / max 25.6ms** | p50(窗) **19.08**（p10 17.8/p90 20.5）；窗内 p90 中位 21.5 |
  | wall | p50 40.3ms（=tick，被我们限帧） | 1000/采样率 同样 = tick |
  | **intercepts（每帧 ExecuteCommandLists）** | **p50 5（5~7）** | — |
  ⇒ 两者数值一致（差 ~1ms）；探针**在 RE 上本来就能出数**，只是被 host 的两道门挡掉了：
  `intercepts_p50 ≥ 8`（RE 只有 5~7）和 `busy/wall ≥ gpu_bound_frac(0.50)`（18/40=0.45）。
- 改动（只改 PRAGMATA launcher 的 env，回到 2077 那条探针路径）：
  `MGPU_K_CEIL_GPU_SRC=probe`（强制用旧探针，DXGK 仅作诊断）、
  `MGPU_K_CEIL_GPU_IP_MIN=4`（intercepts 门槛 8→4）、
  `MGPU_K_CEIL_GPU_BOUND=0.35`（busy/wall 门 0.50→0.35）。
  其他游戏不变（默认 IP_MIN=8 / BOUND=0.50 / auto 先探针）。
- 注意：探针给 F_tail≈1000/(18×1.10+1)≈48，与 DXGK 的 43~48 基本相同 ⇒ **4→5/5→6 的升档不是供给口径造成的**，
  而是 `out_fps`（0.6s PresentCount 窗）在换档/一批迟到瞬间掉到 111.9~114.3（1Hz 的 `rate=` 同刻仍 118~119.9），
  被 `under/slipfast` 判成欠供 —— 下一步要查「一批迟到为什么让 0.6s 窗掉 5%」而不是继续调 gpu_busy。

## 14. flip_trace 定位：批首丢 vblank → Present(0,0)+waitable；再修 k=3 退避被清 (2026-12-28)
- flip_trace（逐 present，含 fs_refresh/fs_present）第一轮（present0=0，Present(1,0)）：
  `mean dRefresh/present = 1.054`（理想 1.000）→ 有效输出 114/s；按批内序号：
  fb=0（批首）**1.171**（11% 的批多等 1 格、5% 被合并）；fb=1/2 ≈1.00；fb=3 1.05。
  ⇒ Present(1,0) 把一批 k 帧串成 k 个 vblank = tick，**零余量**；批到达抖动 >2ms 就丢一格。
- 改 `MGPU_OWN_WAITABLE_PRESENT0=1`（Present(0,0) + frame-latency waitable maxlat=4）：
  `mean dRefresh/present 1.054 → **1.036**`；k=4 的 1s out：mean 118.3→**119.3**、p50 **120.0**、p10 115.2→117.4、<116 窗 4→2。
  present 调用本身不再阻塞（pcall→return p50 0.93ms）。
- 剩余 3.6%：k=4 时 batch start-to-start p50 33.4 / p90 35.1 / 6% >36ms；而 **BufferCount=4 = k**（XeFG desc 路线 >4 会 DEVICE_REMOVED）
  ⇒ 队列只能装 1 批、没有缓冲余量，批迟到 1 格就重复一帧（flip_trace 里 `fs_sync_us` 跳 2 个 vblank）。
- 另一个把 k 顶高的原因（已修，`k_ceiling.h`）：3→4 **undo 后 1~2s 内** 的 5→4 accept 把 `retryK_/failCount_` 清零
  → k=3 的 15s 退避失效、每几秒又去探 k=3（k=3 是 GPU-bound：`bound=GPU next% 104~107`，out 115.8），
  每次探 0.8s 输出掉到 114 → 触发 `slipfast` 顶到 5。
  现改为：**只有「这次降到的这一档」自己曾被标失败才清退避**（别的档降成功不清）。
- 基线：`mgpu_vrr_host.exe = c8b7fdf7a16e6bbcf5f04f13f826a007`；`mgpu_k_ceiling_tests` 146/0。

## 15. 结构性发现：PresentCount ≠ 上屏；present 与 flip 之间的相位没锁 (2026-12-28)
- 三个时刻必须分开看：`t_present`（我们调 Present）→ `PresentCount`（DXGI 记录 present 被接受；
  `out_meas` 用的就是它）→ **`fs_sync_us` / `SyncRefreshCount`（真正 flip 上屏）**。
- 本轮 flip_trace（`waitable_present0=1`，PACE=0）：
  | 量 | 值 |
  |---|---|
  | Present 行 / 时长 | 7666 / 66.1s → **116/s**（1Hz `out_meas` 在 k=4 报 119.3）|
  | **distinct flip / 时长** | 7014 / 66.1s → **106.0/s** |
  | flip 间隔 | 8.33ms ×6234；**16.67ms ×677**；25ms ×76；33ms ×14 … → **11.1% 的 vblank 没新帧（重复）** |
  按 k：k=4 8%、k=3 17%、k=5 10% 的 vblank 重复。
  ⇒ 画面上屏只有 ~106/s 且有 11% 重复（观感“不连贯”），而 PresentCount 显示正常 —— 就是之前
  被归到“统计口径差异”的那一段 present→flip。
- 结构原因：
  1. `Present(1,0)`（旧）：每次 present 等自己的 vblank ⇒ 相位天然锁在面板上（**平滑**），
     但一批 k 帧 = k 个 vblank = tick，**零余量**，批迟到 1 格就丢（上一轮实测 5.4%）。
  2. `Present(0,0)+waitable`（本轮）：present ~0.9ms 返回、队列可压 1~3 帧（有余量），
     但节拍由 **free-running floor(8.333ms，以自身上次 present 为锚)** 决定，与 vblank 无相位锁定
     → 相位漂移 → 有的 vblank 进 2 帧（一帧被覆盖）、有的 vblank 无帧（重复）→ 上屏 106/s。
  ⇒ 正确形态 = **队列余量 + present 相位锁到 vblank 网格**。
- 代码里现成就是这个：`MGPU_OWN_PACE=1`（`nextVbNs` 网格 + err/32 慢矫正 + leadNs 600µs 提前量），
  注释明确写「Present(0,0)+waitable 时也允许用软件 vblank 网格（MGPU_OWN_PACE=1）把每次 Present
  对齐到面板 vblank，避免 sync=0 + floor 的相位漂移丢 vblank」。而 PRAGMATA launcher 里是 `MGPU_OWN_PACE=0`。
  → 已改为 **PACE=1**（+ 保留 WAITABLE_PRESENT0=1）。

## 16. 回滚呈现侧改动 + 试「批到达前移」(PF_DEPTH 2→3) (2026-12-28)
- lead=2500µs 那一轮更差：flip 105.2/s、gap>10ms 11.4%（k 主要停在 5/6）。
- 结论（用户）：**不要动呈现部分**（Present(1,0)+waitable+maxlat=4 是之前延迟优化定下来的），
  问题本质在 k 选择选错高 k。→ 已把呈现侧全部改回：删掉 `MGPU_OWN_WAITABLE_PRESENT0`、
  `MGPU_OWN_LEAD_US`，`MGPU_OWN_PACE=0`（保留 `MGPU_FLIP_TRACE=1` 仅作诊断）。
- 最后试一次「批到达前移」：`MGPU_PF_DEPTH=3` + `MGPU_PF_DEPTH_MAX=3`（worker 提前一批备好，
  presenter 的 take 不再等；批到达提前 → 若那 5% 的批首丢格来自交接抖动，应当消失）。
- 若仍不行 → 回到 k 选择（probe gpu_busy 的供给/降档判据）。

## 17. verify/升档改 exec 口径（不依赖 FrameStatistics 的 flip 计数）(2026-12-28)
- 发现：`flip_trace` 的 distinct flip/s 有 2~4% 系统低估（2077/Wuchang 已知正常轮也只有 114.6~115.3，
  而 out_meas 116.7~120）→ 消费卡没有硬件 flip meter 时 flip 计数不可靠；RTSS 也稳定 120。
- 本轮干净数据（reflex + PF_DEPTH=3）：每批 `ΔRefresh−k` 直方图：
  k=4: 94 批 → 0:86% ±1:9% ≥2:5%（均值 +0.19 帧/批 ≈ 4.8%）；k=5: 370 批 → 0:90% ±1:10% ≥2:**0%**（+0.0135）；
  2077 基线 0:99.6%，Wuchang 0:92.5%。→ verify（16 批、预算 2）在 k=4 必挂（事件里 `4→5 undo` 时 out 仍 118.6 在带内）。
- 用户口径：**k 只验证“消费卡能不能按节拍吐出 k 帧”，帧怎么上屏/上屏多少不管**。
  新增 `Config::verify_by_exec` + env `MGPU_K_CEIL_VERIFY=exec`（默认 false = 旧口径，其他游戏不变）：
  1. VERIFY：`good = !starved && execMs ≤ (1−γ)·tick(curK)`；不再看 out_fps/slip；
  2. STEADY 升档：关掉 slipfast / underOut / underShort / proactive-slip；只看
     `exec 连续 up_trigger_batches 批超预算`（新 trigger 名 `exec`）、`starved`、`underCap`（供给）。
  3. 降档门（ConsProven / supply / outTop）不变。
- PRAGMATA 启动脚本已加 `MGPU_K_CEIL_VERIFY=exec`（cons_pragmata_launch.bat / cons_pragmata.bat）。
- 基线：`mgpu_vrr_host.exe = 716e68688f780a548836255b19a42102`；`mgpu_k_ceiling_tests` 146/0。

### 17.1 最终实现（与原 §17 的差异）
- 更省事的做法：**不改触发逻辑，只换数据源** —— `MGPU_K_CEIL_VERIFY=exec` 时（`host_present_win.cpp`）：
  - `in.outFps = in.outFpsShort = 1000/in_dt_ms × kApplied`（**名义输出 = 输入率×k**，输入率来自每批
    `sl.in_dt_ms`，是我们自己测的交付节拍）；`in.slipVblanks = 0`；
  - verify（`k_ceiling.h`）：`good = outInBand && !starved && (execMs ≤ (1−γ)·tick)`；
  - 其余（under / slipfast / proactive / down-gate）逻辑不变：slip 恒 0 ⇒ slip 类升档不再可能命中；
    `under` 用名义输出 ⇒ k=3（输入 32fps → 96）照样会被判欠供；k=4（30fps → 120）不会。
- 基线：`mgpu_vrr_host.exe = 7ac01e85a7e38a60fa2b48748eb02b0e`；`mgpu_k_ceiling_tests` 146/0（默认
  `verify_by_exec=false`，其他游戏行为不变）。
- PRAGMATA 启动脚本：`MGPU_K_CEIL_VERIFY=exec`（cons_pragmata_launch.bat / cons_pragmata.bat 已加、已同步）。

### 17.2 连锁升档的根因：名义输出用「单批 in_dt」在换档瞬间错位 (2026-12-28)
- 诊断字段（`k_ceil_request` 追加 `outSel/outSelS/inDt`）抓到：
  ```
  to=3 warmjump outSel=80.7 inDt=24.77
  to=4 under    outSel=90.4 inDt=33.20
  to=6 under    outSel=84.4 inDt=47.42
  ```
  `inDt` 已是**新 k 的 tick**（24.8→k3 / 33.2→k4 / 47.4→k6），而 `kApplied` 还是**旧 k**
  → `1000/inDt × kApplied` = 80~90 < 114.84 → `under` 触发 → 4→5→6 连锁。
- 修复（`host_present_win.cpp`，`MGPU_K_CEIL_VERIFY=exec`）：名义输出改为
  **我们自己交付的批率（0.6s 滑窗，≥4 批、跨度>0.25s）× kApplied** —— 换档瞬态被窗口平均掉。
- 基线：`mgpu_vrr_host.exe = d40c3986c907c90c9576bbeaebc7e50c`。

### 17.3 批率窗口换档不清 → verify(k=4) 误挂 → 反复 UNDO (2026-12-28)
- 上一步修好后 `outSel` 稳态已是 118~120；但事件出现成对的
  `4→(down) outSel=120.0` → `5(undo) outSel=118.8 / 116.5 / 117.7`，即 k=4 的 verify 仍失败。
- 原因：新的「批率 0.6s 滑窗」在换档时**没清窗**：5→4 后窗口里混着 k=5 的批(41.7ms)和 k=4 的批(33.3ms)
  → rate×4 掉到 96~110 → verify 的 outInBand 判 fail → UNDO（又回到 5）。
- 修复：
  1. 换档（kApplied 变化）时清该环；
  2. `out_sel` 窗口未就绪（<4 批或跨度 ≤0.25s）时置 `out_sel = 0` 且 `in.outSettled = false`
     （选择器在窗口重建期不做任何判/不计 verify）。
- 基线：`mgpu_vrr_host.exe = 0969120ae7322a61e7abdc95e5e1ef4e`。

### 17.4 取消 verify 环节（`MGPU_K_CEIL_VERIFY=off`）(2026-12-28)
- 思路（用户）：升降 k 已由 gpu_busy（供给）与 under（欠供）驱动，verify 阶段没必要；
  试降错了时 nominal out / 欠供 会立刻把 k 拉回，并记一次 down 失败（`shortDownFail` → `NoteDownFail` 退避）。
- 实现：
  - `Config::verify_skip`（env `MGPU_K_CEIL_VERIFY=off`）：Transition（含 6 批 skip）后**直接回 Steady**
    （`changeKind_<0` 时记 `downOkMs_=now` 供 shortDownFail 用），不再跑 16 批 verify/UNDO；
  - host：`=exec` 与 `=off` 都用「名义输出」（批次滑窗×k，不吃 flip 计数）；区别只是 k_ceiling 是否 verify。
- PRAGMATA 启动脚本：`MGPU_K_CEIL_VERIFY=off`。
- 基线：`mgpu_vrr_host.exe = aec27fa9e6e2b023399756e91f3dee00`；`mgpu_k_ceiling_tests` 146/0。

### 17.5 降 k 后「爬升瞬态」不算欠供：under 需要持续 ≥1.5s (2026-12-28)
- 用户模型（用数据验证成立）：降 k 后游戏从旧限帧爬到新限帧需要时间（4→3：30fps→40fps，
  `outSel` 110→120，约 0.5s）；**gpu_busy 在爬升中基本不变** —— 本轮 `gpuOwn` 实测
  p50 17.6~20.6ms 横跨 hz=24 / 30 / 40（只随场景，不随限帧节拍）。
  ⇒ 用 gpu_busy 做供给的**降档门**天然没有瞬态问题；有瞬态的是“名义输出”口径的**升档门**。
- 修复：`Config::under_slow_ms`（env `MGPU_K_CEIL_UNDER_SLOW_MS`）：名义输出 `underOut` 必须**连续**
  出带 ≥ 该时长才计欠供（`shortTrig` 也改用同一慢判据）；`starved` / `underCap`(gpu_busy 供给) 仍是即时触发。
  PRAGMATA 设 **1500ms** → 4→3 的 ~0.5s 爬升不再被误判欠供；只有真的爬不上来（如以前的 k=3 CPU-bound
  停 105）才会在 1.5s 后升档。
- 基线：`mgpu_vrr_host.exe = 1d3a74801ac82a63d0fcde3f9eef9a28`；`mgpu_k_ceiling_tests` 146/0（默认 under_slow_ms=0 = 旧行为）。

### 17.6 k 只由 gpu_busy 决定（`MGPU_K_CEIL_GPU_ONLY=1`）(2026-12-28)
- 规则（唯一依赖）：
  ```
  want = clamp( ceil(target_fps / F_tail), kmin, kmax )
  F_tail = 1000 / (gpu_busy_probe_smoothed × safety + prodCost)   ← 游戏可持续输入率
  want > curK → 立刻升；want < curK → dwell_down_ms(600ms) 后降；
  ```
  不看 out/slip/starve/verify（`verify_skip` 仍在，`gpu_busy_only` 分支在 supplyValid 时才动，无样本保持不动）。
- 实测 F_tail ≈ 44~50（probe busy p50 18ms×1.10 + prod 1ms）→ `want = ceil(116/47)=3`。
  注意：这会落在 **k=3**，而实测 k=3 时游戏只给到 ~37 批/秒（out≈111）；k=4 给 30 批/秒（out=120）。
  即“纯 gpu_busy”口径认为 k=3 可行（busy 20.3ms×40fps=812ms/s=81% GPU，不饱和），
  但游戏还有 CPU/抖动成本在 gpu_busy 里看不到 —— 先按用户口径跑一轮看实测。
- 基线：`mgpu_vrr_host.exe = 1ae05e1971a63a4e90831473aabb6030`；`mgpu_k_ceiling_tests` 146/0。

### 17.7 worker 细分埋点（定位 k=3 时 prepare=10.2ms / take 等待）(2026-12-28)
- 之前的数据：k=3（tick 25ms）下 worker 每批 `capture 6.2 + prepare 10.2 = 16.4ms`（余量 8.6ms），
  一旦 `acquire` 没拿到新 publication（`pub_age` p50 26.2ms ≈ 1 tick）就超拍 → 主线程 `take` 等 3.5~30ms
  → `period 26.1~26.6ms > 25` → `acq 40 / pres 38` → out 112~115。
- 新增埋点（`host_pipeline_win.cpp`，`[wf]` 行扩展）：
  - `prep col=`    entry → 颜色提交完成（含 alloc/fence 等待）；
  - `prep mid=`    颜色 → `pf_q.fill` 之前（MV/DP decode+up2 等）；
  - `prep tail=`   `pf_q.fill` → 返回（预取/收尾）；
  - `cap pf=`      stage_capture 里两步 prefetch 的耗时；
  - `cap acq=`     `colour_source->acquire()` 的耗时。
- 基线：`mgpu_vrr_host.exe = 326e1d3b30bae2345ebc70077de3e931`。

### 17.8 细分结果：全部在「颜色段」，MV/DP 与收尾都很便宜 (2026-12-28)
24 个 1s 窗口（k=3）统计：

| 项 | p50 | p90 | max |
|---|---|---|---|
| room（等队列空位）| 0.0 | 0.4 | 2.0 |
| capture | 5.0 | 6.7 | 63.0 |
| **prepare** | **12.9** | 17.0 | 31.0 |
| wait_alloc / wait_col（fence 自旋）| 0.0 / 0.0 | 0.0 | 0.0 |
| **prep col（entry→颜色提交+下一帧预取）** | **15.3** | **25.9** | 37.4 |
| prep mid（MV/DP decode+up2）| 0.9 | 2.7 | 10.7 |
| prep tail（pf_q.fill→return）| 0.0 | 0.0 | 0.0 |
| cap pf（capture 里两步预取）| 2.1 | 4.0 | 56.3 |
| cap acq（等 publication）| 0.0 | 0.1 | 0.1 |

- fence 自旋=0 → 不是在等 GPU；MV/DP 与收尾 ~1ms → 便宜；**成本全在“颜色段”**：
  allocator reset → 颜色 decode 提交 → `try_colour_prefetch`（下一帧颜色预取，实测 `[gpu] col dec=1.2~1.4ms`，
  说明 GPU 很小 ⇒ 那 15ms 是 **CPU 侧**）。
- 注：部分窗口 `prep col`(15.3) > `prepare`(12.9) —— 两个累计器的分母不完全一致（stage_prepare 的调用次数
  与 worker 迭代计数 s_n 可能有差），只看相对量级即可。
- 下一步埋点：把该段再拆 `pc alloc / rec(colour_source->prepare+convert) / pf(try_colour_prefetch)`（已加）。
- 基线：`mgpu_vrr_host.exe = 587ce98c6dac6d0ec501755c4171ba43`。

### 17.9 找到真凶：`try_colour_prefetch` 里自旋等 col_fence（最长 100ms）→ 砍成 0.5ms (2026-12-28)
- 新埋点（25 个 1s 窗口，k=3）：
  | prep_col | pc_alloc | pc_rec | **pc_pf** |
  |---|---|---|---|
  | p50 8.1 / p90 19.6 / max 31.3 | **0.0** | **0.0** | **p50 8.1 / p90 19.5 / max 31.2** |
  ⇒ `prep_col == pc_pf`：`prepare` 的开销 **100% 来自 `try_colour_prefetch()`**（下一帧颜色预取）；
  allocator reset 与 颜色命令录制都是 0.0ms。
- 代码（`host_pipeline_win.cpp: try_colour_prefetch`）：
  ```cpp
  while (h.col_fence->GetCompletedValue() < h.col_slot_val[pci] &&
         (now_ms() - t0) < 100.0) { Sleep(0); }      // ← CPU 自旋，最长 100ms
  ```
  预取提交的颜色解码在 GPU 侧还要等 producer 的 data_fence（数据 ~26ms 才到），于是这个 fence
  迟迟不到 → worker 每批自旋 8~20ms → `capture 5.4 + prepare 9~16 ≈ 20-25ms` 贴着 25ms tick
  → 一抖就超拍 → 主线程 `take` 等 → `acq 40 / pres 38` → out 112~115。
- 修复：**有界 0.5ms**，槽还没空出来就 `return false` 跳过本批预取（预取是可选优化，
  下一批/主循环的 decode 分支会正常解颜色），不在关键路径上自旋。
- 基线：`mgpu_vrr_host.exe = 3c9bbed8c9debfba31ead4abd30e8d87`。

### 17.10 修好了：k=3 稳定、out p50=120；残余偶发跌到 116~118 (2026-12-28)
- `prefetch_next` 改成「只对 data_fence 已完成的 publication 预取」后（不再进 `shared_fence_queue_wait`
  的 50ms CPU 等待）：
  - worker：`capture 0.8ms / prepare 0.4ms`（原来 5.4 / 9~16ms），`pc pf ≈ 0`，循环次数 672~915 次/s；
  - `set_k` 只有启动那两次（4→2→3），**k=3 全程稳定**（gpu_busy 驱动）；
  - k=3 的 1s out：p50 **119.9**、mean 116.5、47 窗里 33 窗 ≥119、6 窗 <116；
  - `[host] loop`: `period 24.86~25.41ms → 39.4~40.2/s | k=3 out_in=120.0`。
- 残余偶发（约 1/7 的 1s 窗）跌到 116~118 的两个现象：
  1. `present=24.76/**35.59**/35.59ms`（个别批多占 1 个 vblank，最大 43ms）→ 该秒少 2~3 帧；
  2. 主循环 `prep=3.4~6.3ms`：预取被跳过（data_fence 未就绪）时，主循环自己 decode。
- 这两项属呈现/预取时序，未再动（用户要求不动呈现）；如需进一步可看 (1) 那 1 个 vblank 为何被跳过。
- 基线：`mgpu_vrr_host.exe = 4d03b326108907476924c731561a38f0`（host_colour_stream_win.cpp 改动）。
