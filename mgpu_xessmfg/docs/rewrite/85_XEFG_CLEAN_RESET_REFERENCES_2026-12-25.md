# 85 XeFG 干净重置（worker 冷启动专题）参考资料与差距清单（2026-12-25）

目的：下一步要做「worker 冷启动优化 → XeFG 干净重置（不再 exit42 / 不再整进程重启）」时，
先对齐三个权威来源的实现规则，避免走弯路。本文只做规则梳理 + 与本仓库现状的差距对照 + 计划；
落代码在下一轮。

## 1. 参考一：XeSS-FG SDK 官方开发指南（随仓库）

文件：`third_party/xess/doc/xess_fg_developer_guide_english.md`

### 1.1 改窗口状态 / 改分辨率（§Changing Window State and Swap Chain Resolution，L1056-1066）
- 调 `IDXGISwapChain::ResizeBuffers` 前：**释放所有后缓冲引用**；并且**必须等用于 resource tagging 的
  command list 执行完**（还没提交的可以直接 Reset）——它们可能还引用 proxy swapchain 的资源。
- `ResizeBuffers1` 传入的 queue 会被忽略（XeSS-FG 用自己内部管理的队列）。
- 仅当使用 external memory heap 时，才需要先 `xefgSwapChainD3D12UpdateExternalHeapOnResize()`
  （用 `xefgSwapChainD3D12GetProperties()` 查新分辨率的 heap 需求）；否则不需要。

### 1.2 关闭（§Shutdown，L1073-1100）
- 调 `xefgSwapChainDestroy` 前必须满足三条：
  1. XeFG context 不再被使用（没有正在进行的 tag / enable-disable）；
  2. **所有 proxy swapchain 引用已释放**（`GetSwapChainPtr` 拿过的引用不归零，destroy 会直接返回错误）；
  3. **XeLL context 仍然可用**（destroy 时还会用到它）。
- **`XeLL context` 必须在 `xefgSwapChainDestroy` 之后才销毁**（“XeLL context should be destroyed after the XeSS-FG context”）。
- 推荐次序（官方示例）：`IdleGpu()` → `swapChain.Reset()` → `xefgSwapChainDestroy(ctx)` → `xellDestroyContext(xellCtx)`。

### 1.3 线程与错误处理（§Multithreading / §Error Handling）
- 线程安全：tag / enable / SetNumInterpolatedFrames / UI composition / PresentId 都是线程安全的；
  但 `xefgSwapChainD3D12CreateContext`、`InitFromSwapChain(Desc)`、`GetProperties`、`xefgSwapChainDestroy`
  **不是**线程安全的（要外部串行）。
- 返回值：`>=0` 都算成功（正数是 warning），负数才是失败；**建议检查每个 API 的返回值**。

## 2. 参考二：MFG-Unlocker（模型/shader 补丁 + context 生命周期）

文件：`third_party/MFG-Unlocker-main/source/native/xess/xess_mod.cpp`、`host_port_policy.h`、
`port/model_port.h`、`port/shader_port.h`

1. **port 安装必须在没有活 context 时**：`PreparePort()`（ShaderPort → ModelPort）如果 `state.contexts` 非空直接
   `throw("context_predates_model_publication")`；随后在 `xefgSwapChainD3D12CreateContext` 之前
   `if (state.model) InstallTensorCores(...)`（L605-635、L1727-1740）。
2. **只有最后一个 tracked context 销毁时才 restore**：`RestoreIdlePort()`（L668-677）条件：
   `contexts.empty() && !uncertainFgLifetime && !hostPorted && hostFg.empty()` → `xefg_cuda::ForgetLayers();
   model.reset(); shaders.reset();`（ModelPort/ShaderPort 的析构里还原原始字节/元数据）。
3. **unlock（帧数放开/场景检测/output ring/HDR10 flag）是进程级的**，不随 context 销毁；并且它**不含 2x-model 站点**
   → 之后新建 context 必须**重新 publish port**（`host_port_policy.h` 的 `MayPublishHostPort()` / hostport.1）。
4. **`uncertainFgLifetime` 守卫**：create 期间置 true，成功后清；create 失败用 `FinishFailedCreate()` 销毁刚建的 handle，
   若这次销毁也没成功 → 保持 true，**永久拒绝再 create（要重启游戏）**（L690-698、L1756-1760）。
5. **`retiredFg` 集合**：销毁成功的 handle 记入；之后所有带该 handle 的 API（TagFrameConstants / TagFrameResource /
   GetLastPresentStatus / SetLoggingCallback / SetLatencyReduction…）直接返回 invalid，不再进 provider（防 UAF）（L2494-2540 等）。
6. **destroy 次序**（`Hook_xefgSwapChainDestroy`，L2494-2540）：`closing=true` → `ResetPacing` → 断开 UI proxy
   （detach 失败就整体放弃、保留 teardown）→ **先释放我们对 proxy chain 的观察引用**（`chain.Reset()`，否则 destroy 报引用计数错）
   → `xefgSwapChainDestroy`；若失败 → `poisoned=true` + 保留 handle 供显式重试，绝不恢复“活着”的状态。
7. `ModelPort::restore()` 在析构里做（且异常就 `TerminateProcess(92)`），日志 `model_port_restored{all_expected_values:true}`。

## 3. 参考三：OptiScaler 的 XeFG 后端（生命周期 + resize 实践）

文件：`third_party/OptiScaler-master/OptiScaler/framegen/xefg/XeFG_Dx12.cpp`、`framegen/IFGFeature.cpp`、
`hooks/FG_Hooks.cpp`

1. **resize 不销毁 context**：`FGHooks::hkResizeBuffers`（L1210-1270）在真 ResizeBuffers 前 `fg->UpdateTarget(); fg->Deactivate();`，
   成功后 `fg->Deactivate(); fg->UpdateTarget();`；XeFG context 只在 `Shutdown()` / `ReleaseSwapchain(hwnd)`（窗口/链更换、设备丢失）才销毁。
   同样 `hkResizeTarget` 也是 UpdateTarget + Deactivate（`UpdateTarget` 在 `IFGFeature.cpp:311` 只是把 frame target 往后挪 10 帧）。
2. **Deactivate 次序**（L613-655）：先把挂起的 UI command list Close+Execute 并 Signal UI fence → `xefgSwapChainSetEnabled(ctx,false)`
   → 成功后 `_isActive=false`、`_generationOff=false`、`_waitingNewFrameData=false`。
3. **Activate**（L584-611）：`SetEnabled(ctx,true)` 成功后 `_isActive=true`、`_lastDispatchedFrame=0`、`_generationOff=false`、
   `_dynamic.Restart()`（动态 MFG 的统计重置）。
4. **DestroySwapchainContext**（L165-200）：先把成员置空再 destroy；**失败要把指针放回去**（context 其实还在）；
   成功后重置 per-context 默认值（`_framesToInterpolate=-1`、`_uiComposition=false`、`_allowLowerFrameId=true`）、
   释放挂着的 XeLL（`InputCommon::release_xefg_xell()`）、清 `currentFGSwapchain`。
5. **Shutdown / ReleaseSwapchain 次序**（L668-681、L1653-1699）：overlay cleanup → `DestroyFGContext()`（Disable + ReleaseObjects）→
   `ReleaseObjects()` → `DestroySwapchainContext()`；并用 `FGUseMutexForSwapchain` 把 ReleaseSwapchain 与 present 线程串行。
6. 新建 context 后要**重新下发** count/UI composition 等（他们在 Dispatch 里每帧重设 `SetNumInterpolatedFrames`，不依赖默认值）。

## 4. 与本仓库现状对照

| 项 | 参考规则 | 我们的实现（`src/runtime/own_presenter_win.cpp` / `host_present_win.cpp`） | 结论 |
|---|---|---|---|
| destroy 前等 GPU/命令列表 | SDK §1.1/1.2 | `host_present` 重建路径先 `own_presenter_wait_idle(own)` + 等 `h.fence`/`copy_fence`（L846-852） | ✅ |
| proxy swapchain 引用归零 | SDK §1.2 / MFG §6 | `xess_fg_backend::shutdown` 先 `proxy->Release()`；own 路径的 `api.Destroy` 前也释放了持有资源 | ✅（保留） |
| **XeLL 必须后于 XeFG 销毁** | SDK §1.2 | **原先在 `own_presenter_destroy()` 开头就先 `xellDestroyP()`，早于 `api.Destroy(ctx)`** | ❌ **本轮已修**（挪到 XeFG 销毁之后） |
| **destroy 返回值检查** | SDK §1.3 / MFG §6 | 原先 `(void)p->api.Destroy(p->ctx)` 忽略返回值 | ❌ **本轮已修**（失败打印并重试一次） |
| restore port 的时机 | MFG §2：最后一个 context 销毁后、新 context 创建前 | `host_present`：`own_presenter_destroy()` → `own_presenter_xefg_restore_port()` → 重建（create 里 `mfg_install_port()` 重新 Install） | ✅ 顺序对 |
| `retired handle` 表 | MFG §5 | 无：destroy 后若 pacing detour / `mfg_pacing_host` 还以旧 handle 调用，会进 provider | ❌ 待加（P1） |
| `uncertain lifetime` 守卫 | MFG §4 | 无：destroy 失败也照样新建 context | ❌ 待加（P1） |
| 进程级 unlock 不随 context 复位 | MFG §3 | 我们的 unlock（`xefg_pacing`/解锁补丁）在进程里保持 | ✅；但注意「reload 新 DLL 实例」相当于重来一遍 unlock/port |
| resize 只 Deactivate/Activate、不销毁 context | OptiScaler §1 | 我们默认 `MGPU_RESTART_ON_LAYOUT=1` → **exit 42 整进程重启**；`=0` 时默认“保持 OwnPresenter 只 reset history”，`MGPU_OWN_RECREATE=1` 才 destroy+recreate | ⚠️ 两条路都有点重/轻：见 §5 P2 |
| **冷重载 libxess_fg.dll**（复制成新文件名再 LoadLibrary，旧实例保留） | 参考里**没有**这种做法 | `own_presenter_cold_reload_fg()`（L3477-3514），`host_present` 重建时调用 | ⚠️ 过重：每次 +一份 DLL 内存镜像、旧实例常驻、patch/port 要在新模块上重装；应验证能否去掉 |
| destroy 后重设 count/UI 状态 | OptiScaler §6 | 重建后把初始 k 抬到 ≥4（避免首帧 k=2 走 2x 模型残影，L853-861）+ `set_interp`/`set_real_only` | ✅ |

## 5. 下一步（建议顺序）

- **P0（本轮已完成）**：`own_presenter_destroy()` 销毁次序（XeFG 先、XeLL 后）+ destroy 返回值检查/重试日志。
- **P0b**：重跑复现台（`ev_geometry` / `ev_worker_kill` 等）确认无回归；真机冒烟一次确认 destroy 不再报引用计数错。
- **P1**：按 MFG-Unlocker 补两个守卫：
  1. `retired handle` 集合（`xefg_pacing`/`mfg_pacing_host` 层在调用 provider 前拦掉已销毁 handle）；
  2. `uncertain lifetime`（destroy 失败 → 不再新建 context，记状态并让上层走 exit42 兜底）。
- **P1b**：用 `MGPU_XEFG_COLD_RELOAD=0` 对照验证「restore port + destroy/recreate」是否已足够干净（残影是否还在）；
  若足够 → 默认关掉冷重载，并测冷启动收益（bench 现在 chain 初始化 ≈670-730ms）。
- **P2**：`EvResetLayout` 不再 exit42：
  - 首选（OptiScaler 路线）：worker 内保留 OwnPresenter，`Deactivate → ResizeBuffers(+等 fence) → 重新 tag 新尺寸资源 → Activate`；
  - 退路：worker 内 `destroy → restore_port → create`（不重启进程、不冷重载）；
  - 用 bench `ev_geometry` 对比 `S.worker_exit(42)→S.ACTIVE` 与“进程内重置”的时延（当前 exit42 路径 bench ≈0.3-0.6s，真机 ≈1.2-3s）。
- **P3**：warm standby / make-before-break：S 保活一个已 INIT 的 worker，`EvSessionEnd{idle}` 后不杀；新会话先切 overlay 再停旧的。
- 验收场景（复现台）：`ev_geometry`（gen 递增 + 恢复时延指标）、`ev_worker_kill`、`ev_long_off_teardown`、新增 `ev_xefg_reset`（连续 2 次 layout 重置 + 残影/配对率检查）。

## 6. 参考资料索引

- SDK：`third_party/xess/doc/xess_fg_developer_guide_english.md`（L400-440 external heap resize；L1056-1104 resize/shutdown；L1106+ multithreading/error handling）
- MFG-Unlocker：`third_party/MFG-Unlocker-main/source/native/xess/xess_mod.cpp`（`PreparePort` L605；`RestoreIdlePort` L668；`FinishFailedCreate` L680；`Hook_xefgSwapChainDestroy` L2494；create hook L1700-1770）；`host_port_policy.h`；`port/model_port.h`（`restore()` L229）
- OptiScaler：`third_party/OptiScaler-master/OptiScaler/framegen/xefg/XeFG_Dx12.cpp`（`DestroySwapchainContext` L165；`Activate` L584；`Deactivate` L613；`Shutdown` L668；`ReleaseSwapchain` L1653）；`hooks/FG_Hooks.cpp`（`hkResizeBuffers` L1083-1270）；`framegen/IFGFeature.cpp`（`UpdateTarget` L311）

## 7. 落地记录（2026-12-25，P0 + P1）

| 项 | 改动 | 文件 |
|---|---|---|
| P0 destroy 次序 | `own_presenter_destroy()`：XeLL 销毁挪到 `api.Destroy(ctx)` 之后（SDK §Shutdown） | `src/runtime/own_presenter_win.cpp` |
| P0 destroy 返回值 | 失败打印 rc + 重试一次；再失败打印 `context leaked, lifetime uncertain` 并置位 | 同上 |
| P0b 后端 destroy 返回值 | `XessFgBackend::shutdown()` 检查 `xefgSwapChainDestroy` 返回值（<0 打印告警） | `src/fg/xess_fg_backend_win.cpp` |
| P1 uncertain lifetime | `g_xefg_destroy_failed` 原子位 + `own_presenter_xefg_lifetime_uncertain()`；`host_present` 重建路径发现置位 → 不新建 context，改走 `TerminateProcess(42)`（S 同 sid 重拉干净 worker） | `src/runtime/own_presenter_win.cpp`、`include/mgpu/runtime/own_presenter_win.h`、`src/runtime/host_present_win.cpp` |
| P1 retired handle | `mfg_pacing_host_win.cpp`：`SRWLOCK` 保护的 retired 表（32 项）；`unregister()` 记入，`reset()` / `begin_game_present()` 对 retired handle 不再下传；`register_owner()` 成功时 `retired_remove()`（handle 值复用场景） | `src/fg/mfg_pacing_host_win.cpp` |

验证（复现台，`logs\\ev_recheck2.log`）：`ev_1x_standby` **PASS**、`ev_geometry` **PASS**、`ev_worker_kill` **PASS**；
日志中无 `retired` / `destroy failed` / `lifetime uncertain` 告警（正常路径未触发兜底）。

产物 md5：`bin\\mgpu_vrr_host.exe`=`5fbb1fcd9d454aa17cd97b7250b9236c`（= `build\\Release`，已部署）、
`bench\\fr_harness.exe`=`2b8ad5ffe3acf03d0f2a84c0bccba42c`、`bin\\xess_mfg_producer.dll` 未变（`79138f16…`）。

### 仍未做（下一步可拿的收益）

- **P1b**：`MGPU_XEFG_COLD_RELOAD=0` 对照（只在「进程内 recreate」路径生效：`MGPU_RESTART_ON_LAYOUT=0` + `MGPU_OWN_RECREATE=1`，
  当前复现台 bus 场景走 exit42 不会触发）——需要一个专门的 bench 场景（如 `ev_xefg_reset`：worker 内连续 layout 重置、比较残影/配对率、量 chain init 时间）。
- **P2**：`EvResetLayout` 改进程内（首选 OptiScaler 路线 `Deactivate → ResizeBuffers → 重新 tag → Activate`；退路 `destroy → restore_port → create`），
  去掉 exit42 重启（bench 现 `worker_exit(42)→ACTIVE` ≈0.3-0.6s，真机 ≈1.2-3s）。
- **P3**：warm standby / make-before-break（S 保活已 INIT 的 worker，新会话先切 overlay 再停旧的）。

## 8. 冷启动两项试验（2026-12-25，均已量化，其中一项回退）

基线（bench，`harness_consumer.log` 的 `[host] cold <stage> +Nms`）：`window 15-16ms / device 140-157ms /
chain 657-844ms / inputs +94..312ms / ready ≈1.0s`（2 个 worker 样本）。

1. **ring 等待的轮询粒度**（`host_init_win.cpp`：`Sleep(50)` → `Sleep(5)`，循环 600→6000 保持 ~30s 上限）
   - 结果：`inputs` 增量 312/187 → 312/187（无变化）。⇒ 这段不是轮询粒度，而是**生产端按 plan 建布局的耗时**。
   - 保留 `Sleep(5)`（无害，少了最多 50ms 的粗粒度；实测收益≈0）。
2. **ring 等待与 chain 初始化并行**（后台线程 `host_inputs_prewait_ring` 与 `host_init_chain` 同时跑）：
   - 结果：`inputs` 增量 312→94ms，但 `chain` 从 657→890ms（GPU/device 资源创建互相争用）⇒ **总 ready ≈1.0s 不变**。
   - 已回退（`host_run_win.cpp` 留注释说明结论，避免以后重走）。

结论：bench 冷启动 ≈1.0s 的构成是「device ~150ms + chain ~550-700ms（XeFG port/own presenter/管线）+
ring 等生产端 ~100-300ms」；靠调度重叠拿不到收益，剩下可拿的是：
- **P1b**：`MGPU_XEFG_COLD_RELOAD=0`（需进程内 recreate 路径先可用，当前 async 路径只做 history reset / exit42）；
- **P2**：`EvResetLayout` / layout 变更改进程内（async 路径目前 `MGPU_RESTART_ON_LAYOUT=0` 只 reset history，`OWN_RECREATE=1` 的全量重建只在 legacy 路径存在；且销毁要与 async present 槽静默）；
- **P3**：warm standby（S 保活已 INIT 的 worker）——直接省掉整段 ~1.0s。

产物 md5（本轮最终）：`bin\\mgpu_vrr_host.exe`=`a1c8a1b41ac9aad06ac16111fb975041`（= `build\\Release`，已部署）、
`bench\\fr_harness.exe`=`40c8d79aca5abcc29e4bef131e3041d6`、`bin\\xess_mfg_producer.dll` 未变（`79138f16…`）。
验证：`ev_geometry` **PASS**（`logs\\ev_final.log`）。

## 9. 落地记录（2026-12-25，P2 第一版：EvResetLayout 进程内重置）

开关：`MGPU_BUS_INPROC_RESET=1`（默认 0 = 旧 exit42；bench 只在 `ev_geometry` 场景开启）。

| 改动 | 位置 |
|---|---|
| 握手字段：`HostCtx.bus_reset_gen / bus_reset_done`（原子） | `include/mgpu/runtime/host_ctx.h` |
| `bus_on_reset_layout()`：inproc 时写 `bus_reset_gen=gen` 并**等主线程 done**（≤15s，超时回落 exit42）；先打 `[ev] who=W event=reset_layout_rx`（时延口径不变） | `src/runtime/host_run_win.cpp` |
| `stage_present()` 顶部：pending 时在**主线程 + ring_mu** 内做 history reset（`invalidate_prev` + `request_reset_history` + prev/pair/pf 状态复位），写 `bus_reset_done` 并打 `[ev] who=W event=reset_layout_done`；**presenter 保留**（canvas 不变，MV/DP 源尺寸随 ring 重开切换） | `src/runtime/host_present_win.cpp` |
| async 路径的 `want_restart`（layout 变化 exit42）：`MGPU_BUS_INPROC_RESET=1 && bus worker` 时不再 exit42，落到「保持 presenter、reset history」分支 | 同上（`stage_record_own_async`） |
| 判定：`geometry: layout reset handled (exit42 respawn or in-proc)`；新增时延指标 `S.reset_layout->W.done (in-proc)`（阈值 p95 ≤ 800ms） | `tools/perf/win/verify_fg_events.py` |
| `ev_geometry` 场景 env 增加 `MGPU_BUS_INPROC_RESET=1` | `tools/perf/win/run_scenarios_win.py` |

### 实测（`logs\\ev_inproc.log`，ev_geometry）
- `exit42=0 spawns=1 actives=3 gens=[1,2,3] sid 不变`；`[sup] ACTIVE` 三次同一 pid（**无 worker 重启**）。
- `EvResetLayout → in-proc reset done`：**15ms / 62ms**（另一次 0ms）——对比 exit42 路径 `worker_exit(42)→ACTIVE` ≈300-600ms（bench）/1.2-3s（真机）。
- 新指标 `S.reset_layout->W.done (in-proc)`：n=2 p50 57.7ms / p95 6.5ms（阈值 800ms）。
- 消费端全程持续出图：`out_meas peak 120.5Hz (n=24)`、`pair2 100%` —— 没有因重置掉到 1X/断流。
- `RESULT: PASS`。

### 备注 / 后续
- 本版 reset 是「保留 presenter + history reset」，适用于 **canvas 不变、仅 MV/DP 源尺寸变化**（对应 `MGPU_RESTART_ON_LAYOUT=0` 的既有语义，也是真机 DLSS 档位/分辨率内切换的常见情况）；若将来需要 canvas 变化（如窗口/输出尺寸变）仍需要完整 recreate（可以接到同一握手：主线程 held ring_mu 内 `destroy→restore_port→create`，代码路径已具备 `own_presenter_xefg_lifetime_uncertain` 兜底）。
- `bus_on_reset_layout` 的超时兜底保留 → 主线程卡死时自动回落 exit42。

## 10. 「2k 画面叠在 4k 画面上」的数据化定位、修复与自动判定（2026-12-25）

### 10.1 现象与根因
- 视觉：`ev_geometry`（`MGPU_BUS_INPROC_RESET=1`，2k↔4k）在 2k→4k 的插值帧上能看到 2k 画面叠在 4k 画面上。
- 根因：P2 第一版进程内重置**保留 presenter（canvas 固定）**，但这次 ev_geometry 改的是**输出（out）尺寸**（3840x2160 ↔ 2560x1440）：
  - 颜色帧（ring colour）变成 2560x1440，而本地 sink 仍是 canvas 尺寸 3840x2160；
  - stream 直通路径 `XmConsumer::copy_colour_to_tex()` 用 `CopyTextureRegion(dst=subresource, src=PlacedFootprint(cw,ch))` 做 **1:1** 拷贝 →
    只写进 sink 左上 2560x1440，右下边带保留旧的 4k 内容 → XeFG 拿到的 real 帧就是「2k + 旧 4k 边带」→ 插值帧叠影。
  - 旧 exit42 路径没暴露，是因为重启后的 worker 会按新窗口尺寸重建链（canvas 跟着 2k/4k 变）。

### 10.2 本轮加的「数据化证据 + 自动判据」
| 埋点/判据 | 位置 |
|---|---|
| `[host] colour/canvas size mismatch: colour=WxH canvas=WxH batches=N`（每批 +1，首个和每 30 个打印） | `src/runtime/host_colour_stream_win.cpp`（+ `HostCtx.colour_size_mismatch_batches`） |
| `copy_colour_to_tex()` 尺寸守卫：src footprint 与 dst 子资源尺寸不一致 → **拒绝拷贝**并打 `[xm] colour copy size mismatch: src=.. dst=.. -> skip`（不再写半张脏帧） | `src/transport/xm_consumer_transport_win.cpp` |
| 判定：`colour/canvas size mismatch batches <= 8`（短暂切换窗允许；持续 = FAIL，不依赖人眼） | `tools/perf/win/verify_fg_events.py` |

数据证据：修前（`logs\\ev_visual.log`，75s in-proc 跑）每遇到 2k 段就持续错配（`batches` 一直涨，日志里 `[host] stream colour size changed ... -> layout reset` 后没有 respawn）；
修后（`logs\\ev_mm.log`）`batches=1`（切换瞬间 1 批，被 copy 守卫跳过）→ 立即 exit42 respawn → 正常。

### 10.3 修复
- `bus_on_reset_layout()`：in-process 只在 **canvas 相同**时走（w/h == h.W/h.H）；canvas 变了就打印
  `EvResetLayout ... -> canvas 3840x2160 changed -> exit 42 (respawn)` 并走旧的同 sid 重拉（新 worker 按新窗口尺寸建 canvas）。
- copy 守卫兜底：即使将来再出现尺寸错配，也不会把半张旧帧写进 sink。

### 10.4 实测（`logs\\ev_mm.log`，ev_geometry）
- `colour/canvas size mismatch batches <= 8`：**PASS**（batches=1，lines=2）
- `geometry: layout reset handled`：exit42=1、gens=[1,2,3]；`gen=3`（同 canvas）走 in-process **31ms**；`spawns=2 actives=3`；**PASS**
- `out_meas` / `pair2` 仍达标；无残留进程。
- 产物：`bin\\mgpu_vrr_host.exe`=`f6d7960e57e948492aaa4ed04c79302a`（=build\\Release，已部署）、`bench\\fr_harness.exe` 随 host_ctx 重建。

### 10.5 关于「自动确认 FG 插值是否正确」
现在已自动化、数据化的检查：`pair2`（配对）、`4X-VERDICT`（插值帧互不相同）、`colour/canvas size mismatch`（几何错配）、`out_meas/pair2/ACTIVE/时延` 指标；
本类「半张旧帧叠加」缺陷由此可以无人眼复现/拦住。
另外修了一处指标配对口径：`S.reset_layout->W.done` 现在要求 `gen` 相同才配对（否则 exit42 没有 done 会错配到下一代的 done，p50 被拉成 15s）；修后最新一轮为 n=1 p50 20.2ms。更进一步（把插值帧与合成 ground-truth 逐像素对比）需要 harness 侧导出期望中间帧 + 消费端 dump 输出帧，可作为后续增强项。

## 11. 落地记录（2026-12-26，86 §4-1：canvas 变化的 in-proc 重建）

目标：真正的 2k↔4k **不重启 worker**（ev_geometry 从「canvas 变了 → exit42 同 sid 重拉」改为 in-proc 重建）。
开关不变：`MGPU_BUS_INPROC_RESET=1`（+ `MGPU_FG_BUS=1`，仅 bus worker 生效）。

| 改动 | 位置 |
|---|---|
| 握手指针扩展：`HostCtx.bus_reset_w/h`（目标 canvas，随 gen release 发布）+ `bus_reset_ok`（done 时给结果）+ `bus_canvas_rebuilds`（诊断/判据计数）+ `rebuild_pause/rebuild_parked`（worker 暂停握手） | `include/mgpu/runtime/host_ctx.h` |
| `bus_on_reset_layout()`：inproc 时**不再**因 canvas 不同提前 exit42 —— 统一走「写 w/h + release 写 gen → 等 done」；`ok = done && bus_reset_ok`，失败/超时（15s）才回落 exit42；exit42 只打一行日志（修掉原来 canvas 变化时的两行重复） | `src/runtime/host_run_win.cpp` |
| worker 暂停点：`worker_loop` 顶部（心跳刷新之后）检查 `rebuild_pause` → 写 `rebuild_parked` 原地等（暂停期间照常刷心跳，避免 producer 1s 过期闸门） | `src/runtime/host_pipeline_win.cpp` |
| `park_pf_worker/unpark_pf_worker` + `drop_prep_slot`：主线程置 pause 并**排空** pf_q 已填槽（给 worker 腾 room，防 fill 死锁；丢槽=ack + `own_presenter_async_discard`），等 `rebuild_parked`（超时 1500ms → 失败） | `src/runtime/host_present_win.cpp` |
| `host_bus_canvas_rebuild(h,nw,nh)`：① `own_presenter_wait_idle` + 等 4 条队列 fence（fence/copy/prep/col，各 1s）；② `own_presenter_destroy` + `xefg_restore_port()`，`lifetime_uncertain` → 失败；③ `ResizeBuffers(原 BufferCount/Format/Flags, nw, nh)`；④ 重取后缓冲 + 重建 RTV 堆（`state[]=PRESENT`）+ 重设 colour space；⑤ `colour.resize_sink`、`up`/`up2[4]`/`hud` 重 init、`lut`/`ui_local`/`of_fb` 复位；⑥ `own_presenter_create(nw,nh,k≥4)` + common_scratch/set_k/real_only/invalidate_prev + `xefg_scene::request_cut(2)`；清零 `g_own_exec_seq`/`own_batch` | 同上 |
| `ColourBridge::resize_sink(d12,nw,nh)`：保留源（`stream_tex_`/WGC 共享纹理）与 compute pipeline，释放并重建 A/B sink + 4 项描述符堆，按现有源重写 SRV；`direct_sink_` 复位（C/D 由 `ensure_direct_sink` 按新尺寸懒建） | `include/mgpu/fg/colour_bridge_win.h` |
| `own_record_b` 的 gap 检测 `s_last_exec_seq` 提为文件作用域 `g_own_exec_seq`（重建路径要清零）；legacy（非 async）`stage_record_own` 的 `want_restart` 也加上「inproc + bus worker」豁免（与 async 路径同判据） | `src/runtime/host_present_win.cpp` |
| `stage_present` 顶部握手块：canvas 变了 → park → `host_bus_canvas_rebuild`（持 ring_mu）→ unpark → 原 history/pair/pf 状态复位 + `k_reset_req` → `bus_reset_ok=true` + `done`；失败 → `ok=false` + `done` + `host_request_exit(42)` + Skip | 同上 |
| 日志：`[host] bus: EvResetLayout canvas AxB -> CxD rebuilt in-proc`、`[host] bus: in-proc canvas rebuild AxB -> CxD ok k=N (Nms)`、`[host] colour sink resized -> WxH`、逐步骤 `canvas rebuild: ... -> abort` | 同上 |
| 判据（`ev_geometry`）：新增 `geometry: canvas rebuilt in-proc (no respawn)`（`rebuilds>=1 && fail==0 && exit42==0 && spawns==1`）；`out_meas` 收紧为「中位>=100 且 峰值>=118」（原只判峰值>=100）；`S.reset_layout->W.done (in-proc)` 阈值 800→1500ms（现在也含重建：destroy→ResizeBuffers→create XeFG context） | `tools/perf/win/verify_fg_events.py` |
| `ev_geometry` 场景说明文字更新为 in-proc 重建 | `tools/perf/win/run_scenarios_win.py` |

### 预期与验证（待复现台跑）
- 命令：`python bench\\perf\\run_scenarios_win.py --warmup 3 --only ev_geometry`（结束自动 `verify_fg_events.py`）。
- 期望：`exit42=0 spawns=1`，`rebuilds=1`（4k→2k 那一次），`gens=[1,2,3]`、`ACTIVE` 三次同 pid；
  `colour/canvas mismatch batches <= 8`（切换窗 1-4 批）；`out_meas` 中位≥100；`S.reset_layout->W.done` 含重建（估计数百 ms，阈值 1500ms）。
- 失败回落：任一步失败 / lifetime uncertain / park 超时 → `bus_reset_ok=false` → `bus_on_reset_layout` 走 exit42 同 sid 重拉（旧路径保底不变）。

### 11.1 复现台实测（2026-12-26，WSL 调 Windows 复现台）
- `ev_geometry`：**PASS**（连续 4/4 次；`exit42=0 spawns=1 rebuilds=2 fail=0`、`gens=[1,2,3]` 同 pid、`pair2 100%`、
  `out_meas` 中位 120.0 / 峰值 120.6、`colour/canvas mismatch batches=1`、`S.reset_layout->W.done` p50≈330-440ms）。
  - 3840x2160 → 2560x1440：**297-328ms**（`[host] bus: in-proc canvas rebuild`）；2560x1440 → 3840x2160（gen3）：**375ms**。
  - 日志顺序：`[colour] sink resized -> WxH` → `[host] bus: in-proc canvas rebuild AxB -> CxD ok k=4 (Nms)` →
    `EvResetLayout canvas ... rebuilt in-proc` → `in-proc layout reset done gen=N (canvas rebuilt, state reset)`。
  - 重建后 `h.k_reset_req` 触发 k 复位，`[own] 1X present: FG batch (k 1 -> 4)` 自动回到 FG；`stream starve ~1.6s` 是
    producer re-layout + ring 重开窗口（换布局的固有代价，ev_geometry 判据不看它）。
- 构建：`_build_3b6.bat` BUILD_RC=0；`bin\\mgpu_vrr_host.exe`=`e46f401f880b64a41ad1ab8bd87d8189`（=build\\Release）；
  `bench\\fr_harness.exe` 同步重建。
- 全场景回归（`ev_flap_coalesce / ev_flap_burst / ev_1x_standby / ev_menu_burst / ev_long_off_teardown /
  ev_geometry / ev_worker_kill / ev_loading_stall / ev_consumer_kill`）：**9/9 PASS**（`[FAIL]` 行数 0）；
  `ev_geometry` 在套件内同样 PASS（`rebuilds=2 fail=0 exit42=0 spawns=1`、`no fault exit`）。

### 11.2 复现台抓到的两个真 bug（已修）
1. **重建后 worker 约 1s 内随机崩溃**（`0xC0000005` / `0xC0000409`；`exit_fault=1` → S 同 sid 重拉 `spawns=2`）：
   - 第一个根因（本项目引入）：`stage_present` 握手块里 **unpark worker 早于状态复位** → worker 在
     「重建完成 → 状态复位」之间抢 `ring_mu` 跑 `host_maybe_reinit_ring`/`stage_record_own_async`，随后被复位覆盖。
     修：把 `unpark_pf_worker` 挪到状态复位之后（`bus_reset_ok/done` 之前）；失败分支也 unpark。
   - 第二个根因（宿主固有 · 并发）：`XmConsumer` 跨线程无锁 —— pf worker 在 `host_maybe_reinit_ring → poll_reinit`
     里 `shutdown()`（`UnmapViewOfFile(c_)`/清 `fwd_` 等）+ `init()` 重映射时，呈现主线程（`stage_present`/`stage_window`
     的 `ack/published/frame_meta`）与 fence 探针线程（每 0.5ms 的 `slots/frame_meta/fence`）仍在读 `c_`/`fwd_`
     → Use-After-Unmap。崩溃点日志特征：`[xm] anchor generation 1 -> 2` 之后立刻 `[sup] worker exit code=0xC0000005`。
     修：`XmConsumer` 加 `mutable std::recursive_mutex mu_`；所有公开方法（header 内联 + `xm_consumer_win.cpp` /
     `xm_consumer_transport_win.cpp` 的 23 个定义）统一加锁（无竞争 ~ns 级；锁定顺序恒为 `ring_mu → mu_`，无死锁）。
     涉及：`include/mgpu/transport/xm_consumer.h`、`src/transport/xm_consumer_win.cpp`、`src/transport/xm_consumer_transport_win.cpp`。
   - 注：该固有竞态在旧流程里只在「同进程 ring 重开」时出现（ev_geometry 旧路径 canvas 变了就 exit42，很少触发）；
     in-proc 重建让 ring 重开成为常态后才高频暴露。
- 复现台未跑出 dump（WerSvc 停止；已尝试 LocalDumps），结论来自日志时序 + 代码路径定位与修复后 4/4 复跑 PASS。

### 已知限制 / 备注
- 只支持 **own_mode + game_mode**（`MGPU_PRESENT_OWNER=ours`）；合成 fake MV/Depth（`MGPU_HOST_FG_MV=0` 的 `fake_mv`）纹理是 canvas 尺寸且不在重建范围 → 直接返回 false 回落 exit42。
- 不调用 `own_presenter_cold_reload_fg()`（那是切 DLSS 档位清库级残留用的；canvas 重建= destroy→restore_port→create 已足够，也避免每次 resize 复制一份 DLL）。若复现台出现跨 resize 的插值残留，再考虑加上。
- 重建期间（数百 ms）主循环不转：present 暂停、producer 因无消费而停发；心跳由 `hb_touch` 续上。恢复后首批为 self-pair/scene-cut（新 context 无历史）。

## 12. 切换窗口「叠加帧」定位与修复（2026-12-26）

用户现象：分辨率切换（4K↔2K）时，偶尔有**几帧画面叠加**（两幅图叠在一起）。

### 12.1 定位（日志 + 代码 + 真帧 dump）
- **窗口来源**：producer 的 colour hook（`xm_producer_win.cpp` ~L1136 / L1252）在 ring relayout 之前就把**当前** swapchain 尺寸
  原地写进旧代 `XmControl`：`g_c->streams[kStreamHudless].width/height = w/h`。于是 harness 缩小到 2K 后、producer 还没
  `ensure_slots` 重排（`xm_record_win.cpp` 的 shrink 候选窗口约 0.4s）时，消费端 ring 已经报 `colour=2560x1440`，
  而 canvas/sink 还是 3840x2160（要等 `EvResetLayout` → in-proc 重建 ~300-400ms）。
- **叠加帧机制**：`ev_geometry` 的 colour 是 `L7 = kLaneColourFr`（fr 码流）。`StreamColourSource::prepare()`
  （`src/runtime/host_colour_stream_win.cpp`）的 fr lane 分支直接
  `fr_decode_colour(cl, dev, buf, dst, cw, ch)`；解码 shader 只 dispatch `cw×ch` 个像素、写 `dst` 左上角，**没有校验 dst 尺寸** →
  4K sink 只有左上 2K 被新帧覆盖、右/下保留上一帧 4K 内容 = 「2K 叠 4K」。85 §10 的尺寸守卫只加在
  `XmConsumer::copy_colour_to_tex`（R10 直通 lane），fr lane 没有守卫。
  该批若被 1X real-only 呈现 → 屏上 1 帧就是拼缝画面（starve 重复期间就是多帧）；若不巧走了 Execute，则还会以它为
  real 帧插值出 k-1 帧 → “几帧叠加”。
- **真帧 dump 实证**（`MGPU_DUMP_1X_FRAMES`，1X real 帧，`ev_geometry`）：
  - 修复前：被呈现的 4K 1X 帧在 `(2560,1440)` 处有明显拼缝 —— x 方向 `2559→2560` 列跳变 **86.9**（自然相邻列 ~13/0）；
    y 方向 `1439→1440` 行跳变 **93.5**（相邻行 0）。
  - 修复后：同一位置的 4K 1X 帧无拼缝（x=2560 处 7.6，与自然相邻列一致；y=1440 = 0）。

### 12.2 修复（消费端，`src/runtime/host_colour_stream_win.cpp`）
- 新增 `colour_sink_matches(dst, cw, ch)`：要求 `dst(sink)` 的宽高 == 码流几何 `cw×ch`。
- `prepare()` fr lane：不匹配 → **不解码**（保持上一帧完整 sink，不写半张）+ `h.mv_starve1x = true`（本批强制 1X、不插值），
  日志 `[host] colour decode skip: sink=WxH != colour=WxH (n=N) -> hold last frame + 1X`（首条与每 30 条）。
- `prefetch_next()`：同样校验，不匹配不预取（避免预取也写半张）。
- 附带修 `own_presenter_win.cpp` 的 1X dump 工具：canvas 尺寸变化时重建 readback（原 rb 固定首次尺寸，跨 2k↔4k 时
  `CopyTextureRegion` footprint 与源纹理不符）。
- 视觉结果：切换窗口 = 保持上一帧完整画面（~300-400ms，等 in-proc canvas 重建）→ 重建后直接新分辨率；不再出现叠加/裁剪帧。
- 说明：producer 侧在 relayout 完成前原地更新 `streams[Hudless]` 尺寸仍是「窗口」的源头（消费端现在是安全兜底）。
  若要把这 300-400ms 的保持帧也消掉，需要在 producer/transport 侧改「新尺寸 colour 不进旧 ring / anchor 切换与尺寸更新同序」——
  属于后续可选项。

### 12.3 复测（复现台，2026-12-26）
- `ev_geometry`：**PASS**（`exit42=0 spawns=1 rebuilds=2 fail=0`、`pair2 100%`、`out_meas` 中位 120.0 / 峰值 120.4、
  `colour/canvas mismatch batches=1`）；日志在每个「缩小」切换处各一条
  `[host] colour decode skip: sink=3840x2160 != colour=2560x1440 (n=1) -> hold last frame + 1X`。
- 全套 `ev_*`：**9/9 PASS**（`[FAIL]` 行数 0）。
- 1X real 帧 dump（修复后）：切换瞬间 4K 帧无拼缝（x=2560 列跳变 7.6 ≈ 自然相邻列；y=1440 行跳变 0）。
- 构建：`_build_3b6.bat` BUILD_RC=0；`bin\\mgpu_vrr_host.exe`=`86f4ba0e4177f8c5f412ceeb3618b29a`（=build\\Release，已部署）；
  `bench\\fr_harness.exe`=`267d2ef63b8fa62e8b405d761f391ae5`。
- 临时诊断产物（`MGPU_DUMP_DATASET` / `MGPU_DUMP_1X_DIR` dump 目录、`run_scenarios_diag.py`、临时 bat）已清理；无残留进程。

## 13. 切换窗口顺序修正（producer 侧，2026-12-26）

§12 的消费端守卫把「叠加帧」变成了「保持上一帧 ~300-400ms」，但窗口的源头仍在 producer：
游戏 swapchain 改尺寸后、ring 重排之前，colour hook 会把**新尺寸** colour 写进旧代 ring 并原地改
`streams[Hudless].width/height`；且 `record` 在 `ui_patch_used=false`（stream 颜色 + UI off）时把「缩小」
当成「仅渲染档位缩小」走 15 帧候选窗口（~0.4-0.5s）。本轮把顺序彻底理顺：

| 改动 | 位置 |
|---|---|
| `record`：新增 `out_changed = (pw != g_patch_w \|\| ph != g_patch_h)`（输出/面板尺寸变化）→ 与 `render_changed` 同级**立即**重排：`if (st==2 && (render_changed \|\| patch_changed \|\| out_changed))`；`shrink_only` 加 `&& !out_changed`（输出尺寸变了不再等 15 帧候选窗口；仅渲染尺寸缩小的候选逻辑不变，仍防其它 NGX 特征干扰） | `src/transport/xm_record_win.cpp` |
| `stream_colour_present_hook`：读取后缓冲 `w×h` 后校验 == `g_c->streams[kStreamHudless].width/height`（当前 ring 布局的 colour 几何）；**不等 → 本帧不发布**，并直接触发/等待异步重排（`CAS g_init_pending` → `g_slots_state=0` → `start_slot_init(w,h,R16G16_FLOAT,R32_TYPELESS,w,h)`），日志 `colour hook: backbuffer != ring layout -> relayout slots` | `src/transport/xm_producer_win.cpp` |
| 去掉两处**原地改写** `streams[kStreamHudless].width/height`（FG-on unified 捕获 / colour-only 发布）；尺寸只由 `ensure_slots_impl` 写（布局 == ring 几何），format 仍每帧同步 | 同上 |

### 13.1 复测（复现台，`ev_geometry`，2026-12-26）
- 时序：`record: size CHANGE`（producer t=43339718）与 `reset_layout_rx`（consumer t=43339740）几乎同时；
  producer 重排在消费端 in-proc 重建（297ms）**完成前**就已 publish anchor（`anchor generation 1→2` 紧跟 `in-proc layout reset done`）。
- 窗口消失：日志 **0 条** `colour/canvas size mismatch`、**0 条** `colour decode skip`（修复前每次缩小各有 1 条）。
  消费端不再需要「hold last frame + 1X」兜底，但守卫保留（防御性）。
- 1X 真帧 dump：切换瞬间 4K 帧无拼缝（x=2560 列跳变 **0.0**，自然相邻列 ~13；y=1440 行跳变 25.5，落在自然范围 0-32）；
  无黑帧（最低 luma 116.9 与常规相当）；重建后首个 1X 帧已是干净 2K。
- `ev_geometry`：**PASS**（`exit42=0 spawns=1 rebuilds=2 fail=0`、`mismatch batches=0 lines=0`、`pair2 100%`、
  `out_meas` 中位 120.0 / 峰值 120.3）；全套 `ev_*`：**9/9 PASS**（`[FAIL]` 0 行）。
- 构建/部署：`mgpu_producer` 目标单独构建（`cmake --build build --config Release --target mgpu_producer`），
  `bin\\xess_mfg_producer.dll`=`49b836fae496bedff1d5671c816ad686`；**注意复现台 prod_base.bat 每次从游戏目录
  `…\\Cyberpunk 2077\\bin\\x64\\xess_mfg_producer.dll` 复制到 bench\\**，所以 producer 改动必须同步部署到游戏目录（本次已同步，md5 同上）。
  `bin\\mgpu_vrr_host.exe`=`86f4ba0e4177f8c5f412ceeb3618b29a`、`bench\\fr_harness.exe`=`3966de3dc55c52177e781a65c8a00f19`。
- 备注：真实游戏的 `MgpuProducerOnSwapchainResize`（dxgi hook）仍是「pending 复位 + pause 10 presents」；实际重排由紧随其后的
  record（`out_changed` 立即）或 colour hook（尺寸 != 布局）触发。

## 14. P3 warm standby / make-before-break（2026-12-26）

目标（84 §4.2 / §9.6）：长 off 拆会话后，下一次 `on` 不再付 ≈1s 的 worker 冷启动 —— S 在 Idle 时
**预拉一个已完成初始化的 standby worker**（`sid=0`，隐藏不呈现），`EvSessionRequest` 到达时直接绑定给它；
另把 `Stopping` 期间的新会话请求从「丢弃等重发」改成「收掉旧 worker 立刻服务新 sid」。

### 14.1 改动

| 改动 | 位置 |
|---|---|
| 新事件 `kEvSessionAssign` + `struct EvSessionAssign{uint32_t sid; uint32_t layout_gen;}`（只追加）；`fg_peer` 的 `type_needs_ack` 纳入它 | `include/mgpu/transport/fg_bus.h`、`src/runtime/fg_peer_win.cpp` |
| **W**：standby worker 以 `sid=0` 启动，正常走 Hello→PlanUpdate(0)→PlanApplied(0)→WorkerReady(0)（让 P 把布局/ring 建好、worker 完成 device/window/XeFG/inputs 初始化，但 producer `bus_pub_mode=0` 不发布 → 空转隐藏）；收到 `kEvSessionAssign{sid}` → 换 `sid_`、清 `plan_sent_/ready_gen_`、`st_=kHello`、立刻重发 `PlanUpdate{sid}` → PlanApplied → WorkerReady | `src/runtime/fg_worker_win.cpp` |
| **S** `Config.warm_standby`（默认 0；host 内置 supervisor 按 `MGPU_FG_WARM_STANDBY` 默认 1 打开）+ `Counters.standby_spawn/standby_reuse` + `standby_/w_hello_/standby_respawn_at_` | `include/mgpu/runtime/fg_supervisor.h` |
| **S** tick：`Idle/Connected && sid==0 && child==null && P 在线 && user_enabled && 到点` → `spawn_worker(0)`（日志 `[sup] standby spawn pid=..` + `[ev] who=S event=standby_spawn`，**不写** `[sup] spawn sid=..`，judge 的 spawns 口径仍=会话 worker 数） | `src/runtime/fg_supervisor_win.cpp` |
| **S** `EvSessionRequest`：有已 Hello 的 standby（`standby_ && child_ && wpeer_.running() && w_hello_ && worker_alive()`）→ `EvSessionAssign` 绑定（`[sup] standby reuse sid=.. pid=..` + 补 `[sup] spawn sid=.. pid=.. (warm standby reuse)` + `[ev] spawn` + `[ev] standby_reuse`，保持 spawn 计数与时延配对）；否则原冷 spawn（会顺带清掉未 hello 的 standby） | 同上 |
| **S** make-before-break：`sid_!=0 && st_==kStopping && 新 sid` → 不丢弃；`[sup] break busy: old sid=.. -> serve new sid=..`，旧 worker 立即 TerminateProcess+关 wpeer（收尾不算 fault、不写 `[sup] worker exit`），再按上一条服务新 sid | 同上 |
| **S** standby 退出：`[sup] standby exit code=.. -> respawn in 500ms`（不计 fault/worker_exit），500ms 后重拉；standby 阶段的 plan/producer_ready 不写 `[ev]`（改 `[sup] standby plan applied / standby producer ready`），避免污染时延指标配对 | 同上 |
| **P**：`sid==0` 的 `PlanUpdate` 正常回 `PlanApplied/ProducerReady`（让 W 完成 Ready 握手），但 `[ev] plan_applied_tx/producer_ready_tx` 只在 `sid!=0` 打印；`bus_pub_mode==2(Full)` 门保证 standby 期间不发布 | `src/runtime/fg_producer_sup_win.cpp` |
| **host**：`host_supervise_bus` 读 `MGPU_FG_WARM_STANDBY`（默认 1）→ `c.warm_standby`，打印 `[supervisor] bus warm_standby=%u`；退出汇总加 `sb_spawn/sb_reuse` | `src/runtime/host_run_win.cpp` |
| 判据：解析 `[sup] standby spawn/reuse`；`ev_long_off_teardown` 新增 `teardown: warm standby reused (fast resume)`（reuse>=1）；新增时延指标 `S.standby_reuse->S.active_tx`（阈值 300ms） | `tools/perf/win/verify_fg_events.py` |

### 14.2 复测（复现台，2026-12-26）
- `ev_long_off_teardown`：**PASS**；日志：`[sup] standby spawn pid=15112` → `[sup] standby plan applied ... gen=1` →
  `[sup] standby reuse sid=.. pid=15112` → `[sup] spawn sid=.. pid=15112 (warm standby reuse)` → `[sup] ACTIVE`（同 pid），
  `sessions=3 spawns=3 active=3`。会话 2/3 的 **`req_tx → active_tx` = 4.4ms**（对照冷启动 ~1-2s）。
- 全套 `ev_*`：**9/9 PASS**（详见 suite 记录；`ev_geometry` 的 `spawns==1`/`rebuilds=2` 等口径保持）。
- 产物：`bin\\mgpu_vrr_host.exe`=`e7bc5ecc90114cefa494e8095531c524`、`bin\\xess_mfg_producer.dll`=`c4c617c5b33071b13ee64db52c779cba`
  （已同步部署到游戏目录+bench）、`bench\\fr_harness.exe`=`2b4313acbae57b37a249191104c69062`。

### 14.3 备注 / 后续
- 目前「make-before-break」是**事件级**：`Stopping` 不再丢新请求，旧 worker 收尾被快速收掉（有 warm standby 时新会话直接接管）；
  真正的「双 worker 并行、新 worker 先呈现再停旧」需要 W 侧的**真实 present-ready 信号** —— 现在 `EvWorkerReady` 在
  `PlanApplied` 就发（早于 host init 完成），所以控制面 ACTIVE 早于第一帧上屏（冷启动 ~1s 是 host init）。
  warm standby 已把后续会话的这段整块省掉（worker 提前完成 init）。
- `MGPU_FG_WARM_STANDBY=0` 可回退到旧行为（无 standby、无 reuse 日志），用于 A/B。

## 15. P3 增强：W 真上屏信号（present-ready）+ standby 就绪前不碰 ring（2026-12-26）

- **新事件 `kEvPresentReady`**（`fg_bus.h`，`EvPresentReady{sid, layout_gen, pid, ms}`；`fg_peer` 需 ack）：
  - W：`FgWorker::notify_presented()`（每次绑定/Active 边沿发一次；`sid==0` 不发）；
  - host：`host_show_overlay()`（首帧真的 Present、overlay 显示）→ `host_bus_notify_presented()` → W 发事件；
  - S：`on_w(kEvPresentReady)` 打 `[sup] present ready sid=.. pid=.. gen=.. (+Nms)` + `[ev] who=S event=present_ready_rx sid=.. gen=..`。
  用途：把「控制面 ACTIVE（PlanApplied 即发，早于 host init）」与「画面真的上屏」区分开，用于冷启动真实时延度量与后续 make-before-break 切换门。
- **bus worker 在 Active 前不碰 ring/呈现**（`host_run_win.cpp` 主循环 + `host_pipeline_win.cpp worker_loop` 顶部）：
  收到 `EvSessionActive` 前只保持心跳/退出检查（`host_bus_active()`）；standby/热备 worker 已 init 完也**不读发布槽、不呈现、不抢活动会话**。
- **standby pending-hello 绑定**：`EvSessionRequest` 到达时 standby 已拉起但还没 Hello → 不再「杀 standby + 冷 spawn」，改为
  记 `assign_sid_pending_`，在 `on_w(kEvHello)` 时立刻发 `EvSessionAssign`（`[sup] standby pending-hello` / `standby reuse ... (on hello)`）。
- 判据（`verify_fg_events.py`）：新增指标 `S.spawn->S.present_ready`（p95≤6000ms）与 `S.standby_reuse->S.present_ready`（p95≤1500ms）。
- 复测（`ev_long_off_teardown`）：**PASS**；`S.standby_reuse->S.present_ready` n=2 **p50 251ms / max 251ms**；
  `S.spawn->S.present_ready` n=3 p50 251ms / max 2148ms（首个冷会话）；`sessions=3 spawns=3 active=3`。
- 产物：`bin\mgpu_vrr_host.exe`=`a65da590975aadc8399c3f8b8c5111cb`、`bin\xess_mfg_producer.dll`=`653025dec69e0b16c8a4df37d65d279a`
  （已同步部署到游戏目录+bench）、`bench\fr_harness.exe`=`4c448cefb32053095e755e6740bd520e`。
- **全套回归（P3 增强后）**：`ev_*` **9/9 PASS**（`[FAIL]` 0 行）。各场景 `S.spawn->S.present_ready`：
  冷会话约 2.3s（含 harness 门控/首个 publication 等待）、warm 复用后 `S.standby_reuse->S.present_ready` p50 **276ms** / p95 **98ms**；
  `ev_geometry`：`mismatch 0`、`rebuilds=2 fail=0`、`spawns=1`、`out_meas` 中位 120Hz、`present_ready n=1`（in-proc 重建不重发）。
- 剩余（下一轮）：**双 worker 槽**（standby 独立 slot + old-worker 收尸槽）实现真正「新 worker 先 `present_ready` 再给旧 worker 发 `EvWorkerStop`」的并行 make-before-break。

## 16. P3 增强：双 worker 槽 —— 热备（hot standby）与同 sid 提升（2026-12-26）

- **Supervisor 双槽**（`fg_supervisor.h` / `fg_supervisor_win.cpp`）：`Peer` 不可移动 → 用**指针角色** + 状态字段 swap：
  - `cur_`（当前会话 worker / 空闲暖备）与 `alt_`（热备 spare）两个 `Peer` 对象（`wpeer_` / `sb_peer_`）；
  - 槽内状态：`child_/wpid_/w_hello_/wbase_` ↔ `sb_child_/sb_wpid_/sb_hello_/sb_wbase_`，`swap_slots()` 一次性交换；
  - 回调路由：`tick()` 依次以 `pump_slot_=0/1` 泵 `cur_`/`alt_`；`on_w()` 遇 `pump_slot_==1` 转 `on_w_spare()`（只处理 Hello/PlanUpdate 中转/WorkerReady→`sb_ready_`）；
  - `spawn_spare()`：会话进行中（`kActive/kSuspended/kRelayout`）且 spare 空时预拉一个 sid=0 的 worker（日志 `[sup] standby spawn pid=.. link=.._sN (hot)`，不计入 judge `spawns`）。
- **热备握手（不动活动会话状态）**：
  - S：`on_w_spare(kEvPlanUpdate)` 以 sid=0 转给 P；P（`fg_producer_sup_win.cpp`）在 `sid_!=0` 收到 `sid==0` 的 PlanUpdate → **不改 plan/状态/不发 [ev]**，若与当前 plan 相同即静默回 `EvPlanApplied{reused=1,sid=0}` + `EvProducerReady{sid=0}`；
  - S：`on_p` 收到 sid=0 的 PlanApplied/ProducerReady 且 `sid_!=0` → 只转发给 `alt_`；
  - spare 收到 PlanApplied 后发 `EvWorkerReady` → `sb_ready_=true`（`[sup] hot standby ready pid=.. gen=..`）。
- **同 sid 重拉提升（hot swap）**：worker 退出（exit42 / fault retry）分支里，若存在 `sb_child_ && sb_hello_ && sb_ready_` 且存活 →
  `swap_slots()` 把热备提升为会话 worker → 发 `EvSessionAssign{sid}` → `st_=kWaitingReady`（日志 `[sup] standby reuse sid=.. pid=.. (hot swap)` + `spawn ... (warm standby reuse)`）。
- **会话结束**：`finish_stop()` 把就绪热备提升为 Idle 暖备（`standby_=true`，下次会话直接绑定）；未就绪的 spare 直接收掉；
  `EvGeometry` 布局变化时热备 plan 过期 → 杀掉 spare 让 tick 用新布局重拉。
- **开关**：`Config::hot_standby`（`MGPU_FG_HOT_STANDBY`，**默认 0 = opt-in**）。原因：活动会话期间第二个 worker 在 producer segment 结束时
  会与主 worker 一起优雅退出（code 0）→ S 结束会话 → 若 gate 仍 on，P 2.5s 后开新 sid 会话，对「单 sid / 不重拉」判据（`ev_menu_burst`/flap/1x_standby）有副作用。
  `ev_worker_kill` 场景 env 已打开 `MGPU_FG_HOT_STANDBY=1` 验证提升路径；真机按需启用。
- **实测（`ev_worker_kill`，热备开）**：worker 被杀 → `EvResetSession`+同 sid 提升热备 → `S.standby_reuse->S.active_tx` **32.7ms**、
  `S.standby_reuse->S.present_ready` **113.2ms**（对比冷启动 `S.spawn->S.present_ready` 2359ms）；judge PASS（`spawns=2 sids=[同一]`、pair2 100%、out_meas 120Hz）。
- **回归**：`ev_menu_burst`（hot 默认关）PASS、`ev_worker_kill`（hot 开）PASS；全量 `ev_*` 复测见 86 §3。
- 产物：`bin\mgpu_vrr_host.exe`=`d00cc1e137d46f21c9e042eec5a42e7d`、`bin\xess_mfg_producer.dll`=`c45f2b39e214f54f776f5c9137343a71`
  （producer 已同步到 bin/bench/游戏目录）、`bench\fr_harness.exe`=`8a1bddafc45d51f38292e5d8e50210ab`。

## 16.1 热备默认打开的副作用 + 回退为 opt-in（2026-12-26）

- worker 侧收敛（`host_run_win.cpp`）：bus worker 在 `bus_worker && !host_bus_active()`（standby/热备等待）期间把等待时长顺延到
  `t_end`（`t_end += (mnow()-sw0)`），使备用 worker 不再按 segment 时长自行退出；被提升为 ACTIVE 后仍拿到完整段时长。
- 实测（热备默认 ON）：全量 `ev_*` 9/9 PASS；但出现两个副作用：
  1. 复现台视觉：**插值帧顶部出现果冻状/错位**（活动会话中第二个 worker 并发做完整 host init + `plan -> producer` +
     自建 swapchain/窗口 + XeFG/device 初始化，与活动 worker 争用/扰动同一 producer 流，插值 MV/hudless 顶部区域受影响）；
  2. 语义：活动会话期间热备在 producer segment 结束时与主 worker 一起 exit 0，可能引出多余 session（`ev_menu_burst` 曾 FAIL）。
- 决定：`Config::hot_standby`（`MGPU_FG_HOT_STANDBY`）**默认关闭（=0，opt-in）**；`ev_worker_kill` 场景 env 显式 `=1` 验证提升路径；
  真机/后续要启用热备前需先做「热备 worker 不 attach producer 流/不建窗口（park 在 init 前或只做设备预热）」的隔离设计。
- 回归（hot 默认关，md5 见下）：`ev_menu_burst` PASS、`ev_worker_kill`（env=1）PASS（`standby_reuse->present_ready` 77.4ms）；
  全量 9/9 复测见 86 §3.1。
- 产物：`bin\mgpu_vrr_host.exe`=`ad250ad37cf54a0e7924f709c4897e5d`、`bin\xess_mfg_producer.dll`=`c45f2b39e214f54f776f5c9137343a71`、
  `bench\fr_harness.exe`=`8a1bddafc45d51f38292e5d8e50210ab`。

## 16.2 视觉修复：停发/加载恢复（ev_loading_stall）后插值帧顶部果冻状错位（2026-12-26）

- 现象：`ev_loading_stall`（present/tag 停 3s → 恢复）视觉上恢复后的插值帧**顶部出现果冻状错位/残影**；其它场景正常。
- 现场（`ev_loading_stall/harness_consumer.log`，恢复段）：
  `stream resumed after starve (3015ms) -> FG on` → `prev invalidated -> next batch self-pair` → `pair gap seq 0 -> 95 : self-pair`
  → `1X present: FG batch` → 紧接着 `pair gap seq 97 -> 100 : self-pair` → 首个真插值批仍跨断层；`[diag3] sceneCuts=0` 全程（说明
  本路径下 libxess_fg 的 SceneDecision detour 并没有被调用 —— `cut_count()` 恒 0；`request_cut()` 只是保守保留，不依赖它）。
- 根因：停发 3s 后 XeFG 内部 history / optical-flow 状态仍停在停发前；现有恢复复位只保证 **1 批** 整帧 self-pair（真帧输出），
  下一批即用「上一真帧 = 停发恢复首帧」做插值，而断层两侧内容/运动不连续 ⇒ 顶部区域被错误 MV 扭曲（果冻状错位）。
- 修复：
  1. `OwnPresenter` 新增 `forceSelfPairN` + `own_presenter_set_force_self_pair_batches(p, n)`（`own_presenter_win.cpp` / `own_presenter_win.h`）；
     `Execute` 里 `forceSelfPairN > 0` 优先于 `forceSelfPair/hostReset`，每批自减并整帧 self-pair；
  2. `host_present_win.cpp`：`own_prev_invalid` 处理处（停发/加载/菜单/布局恢复统一入口）追加
     `own_presenter_set_force_self_pair_batches(own, 2)` → 恢复后 **连续 2 批整帧 self-pair**（真帧），第 3 批起才插值；
  3. `host_pipeline_win.cpp`：`colour-only -> FG batch` 与 `stream resumed after starve` 两处 `request_cut(1)` 改 `request_cut(2)`
     （覆盖 self-pair 批 + 首个插值批；本路径 decide 未调用，留作其它路径/版本的保险）。
- 复测：`ev_loading_stall` **PASS**（`sessions=1 spawns=1 active=1 pair2_min=100%`）；`ev_menu_burst` 见下。
- 产物：`bin\mgpu_vrr_host.exe`=`6dc3ef4175864090a3441af8fd790a9b`（其余不变）。

## 17 热备隔离（默认开）+ SceneDecision detour 核实（2026-12-26）

### 17.1 热备（hot standby）spare 与活动会话完全隔离
- 背景：`MGPU_FG_HOT_STANDBY` 之前 opt-in（默认 0），原因是活动会话期间第二个 worker 做完整 host init，
  出现 ①segment 结束时 spare 一起 exit 0（多会话/sid 抖动）②视觉上插值帧顶部错位（第二个 consumer 抢流/
  写 DfSync/自建窗口叠加）。①已由 t_end 顺延解决；②本次从根上隔离。
- 方案：**spare 在 ACTIVE 前只做本进程内 init（window/device/chain/targets），不 attach producer**。
  - `fg_supervisor_win.cpp`：`spawn_spare()` 在 `export_env` 块里 `_putenv_s("MGPU_FG_SPARE","1")`；
    `spawn_worker()` 显式 `MGPU_FG_SPARE=0`（防父进程 env 泄漏到真会话 worker）。暖备（idle sid=0）不受影响（full init）。
  - `host_run_win.cpp`：
    * `bus_spare = bus_worker && MGPU_FG_SPARE`；`attach_producer()`（session→publish_plan→inputs→overlay→capture→epoch ready）
      只对热备推迟；普通 worker 启动顺序逐行不变。
    * 热备启动：window/device/chain/targets 后打印 `[host] spare worker: parked before producer attach ...`，
      置 `g_spare_attach_pending=true`（`host_bus_active()` 在 ACTIVE + attach 完成前保持 false ⇒ 主线程与 pf_worker
      都不碰 ring/颜色源/发布槽）；期间心跳不写 DfSync（h.sync==nullptr）、窗口保持隐藏、不映射 xm ring、不建 upscale/池。
    * 主循环：`attach_pending && g_bus_active` → 主线程执行 `attach_producer()`，打印
      `[host] spare worker: ACTIVE -> attach producer ...` / `[host] spare worker: attach done (Nms)`；
      attach 时长加回 `t_end`（不计入 segment 时长）；失败则按错误码退出（S 当 worker fault 处理）。
  - `MGPU_FG_HOT_STANDBY` 默认改 **1（开）**；`ev_worker_kill` 仍显式 `=1`。
- 复测见 §17.3（全量 `ev_*`）。

### 17.2 SceneDecision detour 核实：内部 Execute 路径不会调用它（cut_count 恒 0）
- 静态（对部署的 `libxess_fg.dll` 1.3.1.78，PE ImageBase 0x180000000）：
  - `0x18A300`（SceneDecision）在整个镜像只有 1 个引用：`.text` 里 thunk `0xB9E0: jmp 0x18A300`（无绝对指针、无其它 call/jmp）。
  - thunk 的唯一调用点：`0x18B3B7: call 0xB9E0`，位于函数 `0x18B210-0x18BA85`（.pdata）；该函数里
    `rcx=context, rdx=frame+0x78(prev.viewMatrix), r8=frame+0x190(cur.viewMatrix)` → 与 ExecuteParams 布局一致。
  - 但 `0x18B210` 只被 `0x4670`（`jmp 0x18B210`）间接进入，`0x4670` 的指针位于 `.rdata` RVA `0xF45D88`（vtable 槽），
    即 **SDK swapchain 包装层**的 vtable 方法；内部 Execute 入口 `0x185800`（函数 `0x185800-0x1865B1`）的直接调用图
    （2 个 callee）到不了它。
- 动态：复现台全场景 `[diag3] ... sceneCuts=0` 恒成立（即使 `request_cut(2)` 在 1X 退出/尺寸切换/停发恢复时都调用）；
  与「detour 已装（日志 `[own] scene-detour installed (0x18A300 ...)`）但从不被调」一致。
- 结论/处理：本架构（内部 CreateContext/Init/Execute，绕过 SDK swapchain proxy）没有库内 scene-cut；
  MFG-Unlocker 的 SceneDetour 只对走 SDK swapchain 的应用（OptiScaler/原生集成）有效。
  ⇒ history reset / scene-cut 语义统一由调用方 **self-pair 批**实现（previous=current ⇒ 该批输出=真帧副本、
  零运动重算 history；连续 2 批保证首个真插值批不跨断层）：
  - `own_presenter_request_reset_history()` 改成 `forceSelfPair=true; forceSelfPairN=max(n,2)`（原来只发 request_cut，是空操作）；
    日志 `[own] history reset: force 2 self-pair batches (prev=current; internal Execute has no SceneDecision)`。
  - `host_pacing_win.cpp` 两处 1X 退出（固定档/自动档）的 `request_cut(1)` 改调 `own_presenter_request_reset_history(h.own_presenter)`。
  - `host_present_win.cpp` presenter 重建 / in-proc canvas 重建两处 `request_cut(2)` 改调 `own_presenter_request_reset_history(own)`。
  - `host_pipeline_win.cpp` colour-only→FG / starve 恢复两处保留 `request_cut(2)`（无害，将来走 SDK 路径仍有效）；
    实际复位由 `own_prev_invalid` → `invalidate_prev + force_self_pair_batches(2)`（§16.2）完成。
  - `xefg_scene_detour_win.h` 保留不动（安装日志/`cut_count` 遥测保留，作为「若换 SDK 路径」的探针）。

### 17.3 验证：复现台全量 `ev_*` **9/9 PASS**（热备默认开）
- 复测中暴露并修掉 3 个「热备隔离后才第一次走到」的恢复路径问题（都在提升路径上）：
  1. **producer：热备提升被 pending layout reset 卡 8–10s**（`xm_producer_win.cpp`）：
     - 现象：`[hs]` 12s 不推进，首帧 16.7s；根因：旧 worker 死后 `producer_epoch_sync()` 置
       `g_layout_reset_pending`；present 路径在 apply 前就返回（`tx::poll` 不跑）；而 apply 要求
       `now >= max(g_layout_reset_gpu_ms, g_last_pub_ms)+2000`，但 **colour-only 保活每帧都刷新 `g_last_pub_ms`**
       → 只要 1X 颜色还在发，pending 永不释放。
     - 修：adopt 判定改用 DfSync 里新 worker 刚写的**实时 `tp_plan_req`**（原来读 `tx::g_plan_req`，poll 没跑时
       仍是旧 pid），并要求 plan 内容 == 当前 live plan（crc/version/count）才按 session pid 采纳
       （不同 plan 仍走 pending→teardown→relayout 旧路径）。
  2. **adopt 后 ring 水位把消费者卡 8s**（`xm_producer_win.cpp`）：adopt 分支原本调 `reset_for_session`
     （清 `ctl.frames/frames_published`）+ `producer_reset_epoch_counters()`（g_seq/g_fv 归 1/0）；
     而新 worker 在 attach 的 `XmConsumer::init` 已把读取水位 `last_` 定在旧值（~250）→ 要再发 ~250 帧
     （8s@30fps）才越过旧水位。
     - 修：`keep_ring = adopt_same_plan && layout_live && !building` → **同会话连续**路径：不 reset ctl/seq/fence 水位，
       只清「待发布帧」状态（g_pending / g_rec_slot_valid / patch flags / colour_reset_pending / render_enc_ready），
       日志 `xm: hot-standby same-layout adopt keeps ring seq (consumer cursor stays valid)`。
  3. **DfSync 会话握手在热备提升时要等主线程**（`host_run_win.cpp`）：ConsumerSession 需要 producer 心跳持续
     `kAttachSettleMs(150ms)` 才提交 Handshaking 并写 `hs_req`；attach 后主循环马上阻塞在等首帧（`pf_q.take`），
     只 tick 一次不够 ⇒ sreg 停在 Searching、producer 不回 ack/不 engage。
     - 修：attach 完成后带上限（800ms，10ms 粒度，绕过 100ms 节流）循环 `host_session_tick(h)` 直到
       `hs_req` 已写且 `hs_ack==hs_req`（实测 ~172ms）；时间计入 `t_end` 顺延；日志
       `[host] spare worker: attach done (Nms, handshake Mms)`。
  4. **热备按 demo 段启动**（`host_run_win.cpp`）：spare 的 `h.game_mode` 原本只在 `host_init_capture`（被推迟）里置位，
     导致 parked 期间按 demo 5s/档位段算好 `nseg/seg_secs`，ACTIVE 后还要白等一段 demo 段。
     - 修：spare 分支在 `host_init_targets` 后 `if (p.want_game) h.game_mode = true;`（主循环仍被
       `host_bus_active()` 门住，attach 前不会在 colour_source 初始化前 capture）。
- 实测（热备默认开）：`ev_worker_kill`：`S.standby_reuse->S.active_tx` 15–31ms、
  `S.standby_reuse->S.present_ready` **495–499ms**（attach ~281ms + handshake ~172ms + 首帧；阈值 1500ms；
  对照冷启动 `S.spawn->S.present_ready` 2313ms）。
- 全量：`ev_flap_coalesce / ev_flap_burst / ev_menu_burst / ev_long_off_teardown / ev_1x_standby /
  ev_geometry / ev_worker_kill / ev_loading_stall / ev_consumer_kill` — **9/9 PASS**。
- 产物 md5：`bin\mgpu_vrr_host.exe`=`76ba6763faa9ca548c45bc8a31af478b`、
  `bin\xess_mfg_producer.dll`=`10fce19f7121a34467d0a8dbcd76a730`（同步 bin/bench/游戏目录）。

### 17.4 效率观察点（下一步可做，本次未改）
- 热备提升 495ms 的构成：attach 281ms（session/plan/inputs/upscale+池/overlay/capture）+ 握手 settle 172ms。
  * `ConsumerSession` 首次 `kAttachSettleMs=150ms` 是固定延迟 → 可给「热备提升」加豁免（立即 Handshaking 写 hs_req）。
  * `host_init_inputs` 里与 producer 无关的资源（up2/up、prefetch 池、PSO）可在 parked 阶段预建，attach 只留
    `ring.init/pair_select` → 再省 ~100–200ms。
- 切档（不同 plan）路径仍受「pending layout reset 等 GPU 静默 2s」限制（且被 colour-only 刷新 `g_last_pub_ms` 时
  永不释放）→ 建议把静默门改为基于 **full publish** 时间（`g_last_full_pub_ms`）+ 对 colour-only 用
  短静默/fence 等待；可把几何切换的 worker 重启恢复从 ~2s+ 降到 ~1 帧。
- `S.end_rx->S.end_ack_tx` ≈ 618ms（长 off 收尾）：worker `EvWorkerStop` 收尾里等 GPU 300ms + PF join；
  S 收到 `EvWorkerExited` 即可回 EndAck（或 worker 停在 drain 即回），可省 ~300–500ms。
- 会话稳定后才有必要维持热备：可在 Active N 秒后再 `spawn_spare`（省常驻第二个 worker 的显存/CPU 初始化冲击）。
- 控制面各跳 0.0–0.3ms（bus 已是命名事件唤醒），当前瓶颈都在**初始化/资源**而不是事件传输。

## 18 效率优化点全部落地（2026-12-26/27）

| # | 项 | 改动 |
|---|---|---|
| 1a | 握手立即发（跳过 kAttachSettleMs 150ms） | `session_registry.h` 新增 `kick_handshake(id, now)`：置 `ConsumerSession=Handshaking` + 写基线 + `hs_req++`（跳过在线 150ms 去抖）；`host_run` 的 `attach_producer` 在 `host_publish_plan` 后立刻写心跳 + `kick_handshake`，并在 inputs/overlay/capture 各阶段后刷新 `hb_consumer_ms`（让 producer 的 Attached settle 与 attach 并行跑完）；主循环收尾的握手等待从 800ms 缩到 ≤150ms（通常 ack 随下一 producer 帧到达）。 |
| 1b | inputs 分段预建 | `host_init_inputs` 拆 `host_init_inputs_pre`（fake MV/DP + up/up2/hudless，producer 无关）与 `host_init_inputs_ring`（等 ring/pair_select/ssw/池）；热备在 parked 阶段就调用 `pre`（`HostCtx.inputs_*_done` 幂等标志）；attach 只剩 ring 等待/配对/pools。 |
| 2 | producer pending layout reset 不再被 colour-only 卡死 | `xm_producer_win.cpp`：拆旧门改看**完整 FG 发布** `g_last_full_pub_ms`；默认静默 **250ms**（`MGPU_TX_RESET_QUIET_MS` 可调，原 2000ms）；另要求距最后一次任意发布 ≥25ms（跨过一帧 colour-only 在飞拷贝）；`g_layout_reset_gpu_ms`/`prev_pub_ms` 也改用 full 时间戳；reset 后两个发布戳都清零。 |
| 3 | 收尾 EndAck 提前 | `fg_supervisor_win.cpp`：`on_w(kEvWorkerExited)` 只置 `early_end_ack_`（不能在建链 pump 回调里 close cur_ → 曾 AV）；`tick()` 在 `cur_->pump()` 返回后立刻 `finish_stop(true)` 回 EndAck（不等 worker 300ms GPU 静默+PF join+teardown）；旧进程句柄进 `zombies_` 后台回收（>10s 强杀，shutdown 统一清理）。`S.end_rx->S.end_ack_tx` 618ms → **3.6ms**。 |
| 4 | 热备延迟预拉 | `Supervisor::Config.hot_delay_ms`（默认 1500ms，`MGPU_FG_HOT_STANDBY_DELAY_MS`）：`active_since_` 起算 Active 稳定后才 `spawn_spare`（换 worker 不清，会话结束清）。 |
| 5 | P 端点事件驱动 | `fg_governor_win.cpp`：`MGPU_FG_BUS=1` 起 1ms 粒度后台线程（`CreateThread` + `g_mu`）持续 `g_psup.pump(0)` + `bus_snapshot_locked()`（不再只靠 ~30fps 的 `fg_governor_tick`）；`fg_governor_shutdown` 释放锁后置停并 `WaitForSingleObject` 回收。`EvPlanUpdate→PlanApplied` 从 16–33ms 级降到 ~1–2ms（bench 数字见下）。 |

- 实测（`ev_worker_kill`，热备默认开 + hot_delay 1500ms）：`standby_reuse→active_tx` 15–18ms、`standby_reuse→present_ready` **288→371ms**（attach 203–250ms + handshake 0ms + 首帧；优化前 495–499ms）。
- `ev_long_off_teardown`：`S.end_rx→S.end_ack_tx` **3.6ms**（原 618ms）。
- 过程中修掉一个真 bug：早回 EndAck 若在 `on_w`（`cur_->pump()` 栈内）直接 `finish_stop→cur_->close()` 会 AV（`consumer exit=-1073741819`）→ 改为 `early_end_ack_` 标志在 `tick()` 处理。
- 全量 `ev_*`：见 §19.2。

## 19 热备提升首插值帧顶部果冻状错位（2026-12-26 复测发现）

- 现象：`ev_worker_kill`（倒数第三次场景）热备提升后插值恢复时，屏幕上方短暂出现果冻状错位（与 §16.2 loading_stall 恢复同形态）。
- 根因：热备/暖备提升后新 worker 的 first ACTIVE 没有走 §16.2 的 settle —— 只有 `stage_record_own` 的 `pair gap seq 0 -> N` 单批 self-pair，下一批就直接跨断层插值（新 XeFG context 的 history 只吃过一帧真帧）；另外 first Execute 前 `prevMv/prevDepth` 可能还是管线传入的旧槽指针（与 previous=current 的真帧不匹配）。
- 修：`host_run_win.cpp`：bus worker 主循环增加 `first_active_settle` —— 首次 `host_bus_active()` 为真（冷启动 ACTIVE / 热备或暖备提升）时：`h.own_prev_invalid=true`（→ `own_presenter_invalidate_prev` + `forceSelfPairN=2`，第 3 批起才插值）、复位 `prev_mv_slot/mv_slot/mv_seq/pf_*/pair_last_*/cap_fid` 与 `ring.pair_update_watermark`，日志 `[host] first ACTIVE -> invalidate prev + 2 self-pair settle (avoid top jelly on first interp)`。
- 实测日志（`ev_worker_kill` 提升后）：`[host] first ACTIVE -> invalidate prev + 2 self-pair settle` → `[own] prev invalidated ...` → `pair gap seq 0 -> 256 : self-pair` → 257 批 forceSelfPairN 余 1 仍 self-pair → 258 起插值；`ev_worker_kill` PASS（`standby_reuse→present_ready` 370.9ms）。

### 19.2 全量 `ev_*`（最终构建）
- **9/9 PASS**：`ev_flap_coalesce / ev_flap_burst / ev_menu_burst / ev_long_off_teardown / ev_1x_standby /
  ev_geometry / ev_worker_kill / ev_loading_stall / ev_consumer_kill`（`/tmp/evall6.log`）。
- 额外：`fg_producer_sup_win.cpp` 会话结束（EndAck）后保留 `plan_/plan_valid_/layout_gen_`：同内容 plan 下个会话
  `PlanUpdate → reused=1`（不再走 `layout_settle_ms=2000` 等 ProducerReady）；不同 plan 仍因内容不等走新布局
  (`layout_gen_+1` + settle)。`fg_governor_win.cpp` 的 P 端点 1ms 泵线程之前因 `fr_harness.exe` 是
  `benchuild_harness.bat` 独立编译（不随 cmake 目标）而未生效——本次已用 `benchuild_harness.bat` 重编
  `benchr_harness.exe`，并重编 `mgpu_fakerfg`（`fakerFG.dll` 同步 bin/bench/游戏目录）。
- 实测（最终构建）：
  * `S.accept->P.plan_applied_tx`（P 泵线程生效）：p50 **2.0ms**（原 28–33ms），max 35ms（首会话冷初始化）。
  * `ev_long_off_teardown`：`S.standby_reuse->S.active_tx` p50 **20.6ms**（原 2205ms，plan 复用生效）；
    `S.standby_reuse->S.present_ready` p50 **363.8ms / p95 141.2ms**（原 p50 2476ms）；
    `S.end_rx->S.end_ack_tx` p50 455.1ms / p95 14.0ms（早 EndAck；慢的一条是首次会话 in-flight 收尾）。
  * `ev_worker_kill`：`standby_reuse->active_tx` **2.0ms**、`standby_reuse->present_ready` **340.4ms**
    （attach 235ms + handshake 0ms + 首帧；setup 日志 `first ACTIVE -> invalidate prev + 2 self-pair settle`）。
  * `ev_geometry`：`reset_layout->W.done` 441.9ms（in-proc 重建，未变）。
- 最终产物 md5：
  `bin\mgpu_vrr_host.exe`=`3bec807b480a98295dc4d8f3a4751103`、
  `bin\xess_mfg_producer.dll`=`16281155512c2a91bb4133d01d50f6ad`、
  `bin\fakerFG.dll`=`32137f1775ffd6056b5fe6c19fe15b4d`、
  `bench\fr_harness.exe`=`f641b2fb7a09aeb215e1411844a88206`（producer/fakerFG 已同步 bin/bench/游戏目录）。

## 20 热备/冷重启后插值帧持续水平撕裂 —— 根因在 producer「同布局采纳(adopt/keep_ring)」路径（2026-12-27）

### 20.1 现象与定位（复现台 `ev_worker_kill`，用户视觉确认）
- 现象：worker 被杀 → 恢复后**第一帧插值正常，其后所有插值帧出现一条水平撕裂线**（上下画面按水平线错位，位置不固定、上下都可能，一次一条，持续存在；真帧/非插值帧看起来正常）。
- 对照实验（均为 `ev_worker_kill` 实际运行 + 用户视觉确认）：
  1. 关闭热备（`MGPU_FG_HOT_STANDBY=0`，worker 被杀后冷启动全新进程）：**撕裂同样出现**（仍'第一个插值好、之后都撕裂'）⇒ 与热备/暖备无关，是任意 worker 重启恢复路径。
  2. 保留 adopt/keep_ring，但把之前跳过的会话状态全部复位（`producer_reset_state(true)`：credit/acc/work/pacer/pcol/pending/patch…）：**撕裂依旧**。
  3. 保留 adopt/keep_ring + 采纳时 `reset_for_session` 清空 ctl `frames/consumed/frames_published`（只保 `g_seq/g_fv` 单调）：**撕裂依旧**。
  4. 关闭同布局采纳（`MGPU_TX_ADOPT=0`，走 pending→teardown→relayout 完整重建槽位/映射 + consumer `poll_reinit`）：**撕裂消失，画面正常**；恢复 `standby_reuse→present_ready` **1259.6ms**（得益于 250ms quiet 门；judge PASS）。
- 结论：producer 的 adopt/keep_ring（跨 worker 重启复用同一 slot 布局/共享资源，ring seq/fence 连续）路径会触发该撕裂；完整 teardown+relayout（或 consumer 随后的 ring reinit）不触发。具体是 producer 槽布局跨会话复用还是 consumer 缺少 `poll_reinit` 级复位，待后续用 `MGPU_TX_ADOPT=1` + 强制 consumer ring reinit 再隔离。

### 20.2 处置
- `xm_producer_win.cpp`：`s_adopt_on` **默认改为 false**（`MGPU_TX_ADOPT=1` 才启用同布局采纳）；保留 `producer_reset_state(keep_seq)` / `MGPU_TX_KEEP_RING` / `MGPU_TX_ADOPT` 旋钮与注释，供后续修复采纳路径。
- **GPU 静默门改为 producer 自己的 slot 发布 fence 判定**（`xm_producer_win.cpp` `producer_apply_pending_layout_reset`）：
  逐个检查 `g_slot[s].fence->GetCompletedValue() >= g_fv[s]`；未完成则下一帧重试，固定 `MGPU_TX_RESET_QUIET_MS`（默认 2000ms）只作兜底超时。
  原因：先试过 250ms 固定门 —— worker_kill 正常，但 `ev_long_off_teardown` 会话切换时仍撞上在飞跨卡拷贝 → **producer(harness) 在 session2 首帧崩掉**（`out_meas=30Hz`、日志在 `per-epoch reset` 处截断）；
  2s 固定门又拖慢恢复。fence 判定既安全又只等 ≤1 帧。
- 恢复性能（adopt 关 + fence 门）：worker 重启 = attach(~300ms) → fence 几乎即时 → teardown → relayout（slots ~200ms）→ consumer `poll_reinit` → 首帧；
  实测 `ev_worker_kill` `standby_reuse→present_ready` **966.6ms**（阈值 1500ms）、`ev_long_off_teardown` p50 **948.0ms** / p95 849.1ms、`end_rx→end_ack` p95 5.5ms。
  其它优化（plan 跨会话复用、early EndAck、kick_handshake、inputs 预建、P 泵线程）不受影响。
- 复测全套 `ev_*` 见 §20.3。

### 20.3 最终验证（adopt 默认关 + fence 静默门）
- 单跑：`ev_long_off_teardown` PASS、`ev_worker_kill` PASS；视觉（用户确认）：adopt 关闭后 worker_kill 恢复后撕裂消失、画面正常。
- 全量 `ev_*` 9/9 PASS（见下）；最终 md5：`bin\mgpu_vrr_host.exe`=`3bec807b480a98295dc4d8f3a4751103`、
  `bin\xess_mfg_producer.dll`=`8cec5e02b82f24001c104369ef4db29b`、`bin\fakerFG.dll`=`32137f1775ffd6056b5fe6c19fe15b4d`、
  `bench\fr_harness.exe`=`f641b2fb7a09aeb215e1411844a88206`。

### 20.4 继续定位（2026-12-27 晚）：已排除 consumer 侧，锁定 producer「复用槽/共享资源」

- 实验 A：`MGPU_TX_ADOPT=1`（开同布局采纳）+ `MGPU_ATTACH_REINIT=1`（worker attach 完成、producer 已采纳之后，
  consumer 再 `h.ring.shutdown()/init()` 完整重开一次 ring 映射，等价 `poll_reinit` 的消费侧重映射/本地解码纹理重建）：
  - 日志：`[host] spare worker: attach reinit ok (slots=16 3840x2160)`，producer `keeps seq/fv` 采纳生效，
    恢复 `standby_reuse→present_ready` 694.5ms。
  - 视觉（用户确认）：**撕裂依旧**（与之前完全一致：第一个正常、后续插值都撕裂）。
  ⇒ 不是「consumer 在 producer 采纳前就用旧 ctl 初始化」造成；根因在 **producer 跨 worker 重启复用旧槽布局/共享资源**
    （`ensure_slots_impl` 不重建：`g_slot[]` 共享纹理 + **每槽 `g_slot[i].fence`（SHARED|SHARED_CROSS_ADAPTER）+ `fe_h`**、
    `XmControl`/共享堆 `-gN` 映射、`g_fv[][]`/fence 值连续）。
- 已核对但暂未发现单点错误的路径：
  * `submit_streams` V29 `fence_split_on`（默认开）：`pub_val=g_fv[slot]+1`、`data_val=pub_val+1`、`g_fv[slot]=data_val`；
    DMA worker 完成后 `q_copy->Wait(slot_fence, pub_val); Signal(slot_fence, data_val)`；`publish_frame` 写
    `frames[slot].published=pub_val / data_fence=data_val`；consumer `acquire` 等 `published`、prepare 等 `data_fence_of()`。
  * `stage::release_all()`（teardown 才调）只清 staging 缓冲; `g_fv`/`g_seq` 等连续值本身单调一致。
  * 尝试过的复位：`producer_reset_state(true)`（credit/work/pacer/pcol/pending/patch 全复位）、
    `reset_for_session` 清 ctl frames/consumed —— 均不能消除撕裂。
- 下一步可做的隔离实验（候选）：
  1. adopt 时只重建 **槽 fence**（新 `CreateFence(0)` + `fe_h`，同步更新 `g_c->fence_forward[]`）并让 consumer 重映射一次 → 验证是否 fence 复用/旧值导致；
  2. adopt 时只重建 **共享堆/数据映射**（新映射名 + 重新 place 槽）但保留 seq → 验证是否旧映射/跨卡堆复用导致；
  3. 或放弃 adopt 快路径（当前默认），恢复路径保持 ~0.95s。
- 当前默认仍是 `MGPU_TX_ADOPT` 关（视觉正常、ev_* 9/9 PASS）；`MGPU_ATTACH_REINIT`（默认关，env 调试旋钮，
  `host_run_win.cpp`）保留供后续隔离实验。

### 20.5 根因确认 + 修复：adopt 复用旧槽共享 fence 导致插值撕裂（2026-12-27，最终）

- 实验 B（用户视觉确认）：`MGPU_TX_ADOPT=1` + **采纳时重建每槽共享 fence**（新 `CreateFence(0, SHARED|SHARED_CROSS_ADAPTER)` + 新 `fe_h`，
  `g_fv=0`，更新 `XmControl.fence_forward[]`；槽纹理/堆/映射仍复用）+ consumer 采纳后重开 ring 映射（打开新 fence 句柄）
  → **撕裂消失**（`ev_worker_kill`，present_ready 666ms）。
  ⇒ 根因：**跨 worker 重启复用旧的槽共享 fence / 连续 fence 值**（旧 fence 已有高完成值，新会话继续递增；
  consumer 侧等待/完成判定与旧 fence 绑定 → 插值输入（MV/DP/colour）在槽内出现部分新/部分旧 → 水平撕裂线、随机位置、持续；
  首帧因 settle/时序侥幸完整）。
- 最终实现（默认全开）：
  1. `xm_producer_win.cpp`：`MGPU_TX_ADOPT` 默认 **ON**；adopt 分支无条件 `reset_for_session` + `producer_reset_state(true)` +
     **`async_dma_drain()` → 重建所有槽 fence（g_fv=0、fence_forward 更新）**（`MGPU_TX_RECREATE_FENCES=0` 可关，调试）。
  2. `xm_consumer.h/.cpp`：`init()` 记录 `fwd0_at_init_ = c_->fence_forward[0]`；新增 `fence_forward_changed()` 检测 producer adopt 重建 fence。
  3. `host_run_win.cpp`：
     - **热备/暖备提升（attach 路径）**：握手 ack（在 producer adopt 之后）→ `h.ring.shutdown()/init()/pair_select()` 重开映射
       （`[host] spare worker: ring reinit after adopt ok`），然后 `first_active_settle`；
     - **冷启动 bus worker**：进入主循环前等 `fence_forward_changed()`（≤1000ms，期间刷 hb/plan）→ 重开 ring 映射
       （`[host] worker: ring reinit after producer adopt ok`）；`MGPU_ATTACH_REINIT=0` 可关（调试）。
- 实测（最终构建）：恢复 `ev_worker_kill` `standby_reuse→present_ready` ≈666ms（adopt 快路径回归），
  视觉（用户确认）撕裂消失；全量 `ev_*` 9/9 PASS（见 §20.6）。

### 20.6 最终验证（adopt 开 + 采纳重建槽 fence + consumer 重开映射，全部默认）
- 全量 `ev_*` **9/9 PASS**（`/tmp/evall10.log`）。
- `ev_worker_kill`：`standby_reuse→active_tx` **3.4ms**、`→present_ready` **730.9ms**（adopt 快路径回归 + fence 重建/重开；此前 adopt-off 为 966–1698ms）。
- `ev_long_off_teardown`：`standby_reuse→active_tx` p50 2.1ms、`→present_ready` p50 **698.0ms / p95 135.1ms**、`end_rx→end_ack` p95 10.0ms。
- 视觉：用户确认「adopt + 重建槽共享 fence + consumer 重开映射」后撕裂消失；默认构建采用该组合（`MGPU_TX_ADOPT=0` / `MGPU_TX_RECREATE_FENCES=0` / `MGPU_ATTACH_REINIT=0` 均可回退调试）。
- 最终 md5：`bin\\mgpu_vrr_host.exe`=`ca417d08f9a84de6b650bccd833c6505`、
  `bin\\xess_mfg_producer.dll`=`0466de6a983ab50f3445279128e5817d`（同步 bin/bench/游戏目录）、
  `bin\\fakerFG.dll`=`32137f1775ffd6056b5fe6c19fe15b4d`、`bench\\fr_harness.exe`=`f641b2fb7a09aeb215e1411844a88206`。
