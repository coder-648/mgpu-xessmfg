# 95 CP2077 live 首测：切 DLSS 档位崩溃分析 + producer re-layout 修复（2026-12-27）

> 崩溃包：`C:\Users\symbiosis\AppData\Local\REDEngine\ReportQueue\Cyberpunk2077-20261227-053951-26128-30008`
> 运行日志归档：`E:\mgpu_trackb_test\logs\inst2077_live_crash_20261227_053951`（原 `logs\inst2077_live`）

## 1. 崩溃包结论

- `stacktrace.txt`：`Error reason: Assert` / `Message: Gpu Crash for unknown reasons! ... Check if Breadcrumbs or Aftermath logged anything useful.`（REDengine `gpuApiDX12Error.cpp(42)`）。
- `attch/gpucrash-2026-12-27_05.39.51.659.log`：
  - `Device Removed Reason: 0x887a0006` = **DXGI_ERROR_DEVICE_HUNG**；
  - `DRED Page Fault Allocation Output1: PageFaultVA: 0x00001a0bad0000`，`Freed Allocations: Unnamed Heap (25) / Unnamed Resource (34)`；
  - Breadcrumbs 停在 RenderCascade/GBuffer 等正常渲染阶段（`Not started`）。
- 游戏进程 PID 26128（与 autolaunch `game_pid=26128` 一致），游戏设备为 RTX 3080 Ti（consumer 在 AMD RX 6750 GRE）。
- 判定：**GPU 访问已被释放的 D3D12 资源（freed Heap + Resource）→ page fault → 设备挂起 0x887A0006 → REDengine assert 崩溃**；不是单纯 DLSS 驱动问题。

## 2. 本轮时间线（producer / consumer / faker）

- 启动正常：fakerFG `fg_governor: init pid=26128` → `autolaunch ... job=1`；supervisor PID 4704：
  `bound=1 game_pid=26128`；early spare（20936）→ `ACTIVE` → `present ready (+25625ms)`；
  进入 DLAA 4K + FG，`TRUE-4X`、pair/marker 100%。
- 第一次改设置（FG off/on）正常：worker_0_2 接任（hot spare 24592），继续 4K。
- 第二次切 DLSS 档位（DLAA 3840x2160 → DLSS Quality 2560x1440）：
  - `fakerFG.log`：`fake DLSS-G SetOptions mode=0` → `fg_governor: FG off ... epoch=5` →
    `dxgi: SetFullscreenState(0)` → `dxgi: ResizeBuffers(count=3 3840x2160 fmt=24)` 成功 →
    `SetColorSpace1(12)` → `SetOptions on` → 数帧后日志终止；
  - `prod/fakerFG.log`：`record: size candidate 2560x1440 (slots at 3840x2160) n=1..15`；
  - `[43880437] record: size CHANGE 3840x2160 -> 2560x1440 ... re-layout slots #1`；
  - `[43883453] slots: using 16 ... slot mv=15269888`（等待约 **3.016s** 后才进入重建）；
  - `[43883468] slots: place mv buf fail` → `UNSUPPORTED: lossless codec slot placement failed`；
  - 同一时刻 consumer（worker_4704_0_2）：
    `EvStreamPause` → `anchor generation 2 -> 3` → `opened data ... g3` →
    `UNSUPPORTED: lossless codec slot placement failed (reason=2)` → `ring re-init` / `layout reset epoch=2` →
    `prefetch pools rebuilt ok (2 x 2560x1440)` → `[wd] main loop stuck 1500ms stage=pacing`；
  - 随后游戏进程崩溃（05:39:51.659），supervisor/worker 由 Job 回收（本轮无残留）。
- 失败前最后一次完整 3 流 record 在 43873000 左右；之后 `fg gate disable`（FG off）期间只有
  **stream colour-only 路径**（`[colour] stream(P) ... colour_only=45/63`，~45–63 fps）在持续提交。

## 3. 根因（代码级）

`xm_tx_layout_win.cpp::wait_layout_quiet()` 在拆旧 `g_slot/g_heap/g_map` 之前会等
`g_tx_inflight==0` + `g_copy_done/g_dp_done/g_col_done/g_dma_done`，但漏掉了两条实际在写
旧共享槽的 GPU 提交路径：

1. **`g_pmr`（PresentMarkerRing，`xm_producer_win.cpp`）未等待（本次直接触发）**
   - 当 `fg_on_frame == false`（菜单/FG off/切档静默窗口）时，`stream_colour_present_hook`
     走 `g_pmr` 路径：在**游戏队列**上提交 colour-only packed encode + `CopyBufferRegion`
     直接写入 `g_slot[slot % cslots].col`（共享颜色槽），并用 `g_pmr.fence` 记账
     （[xm_producer_win.cpp:1187-1293](src/transport/xm_producer_win.cpp)）。
   - `wait_layout_quiet` 没有等 `g_pmr.fence`。切档时 colour-only 正以 45–63 fps 连续提交，
     re-layout 线程随即 `Unmap g_c / CloseHandle(g_map) / g_heap.Reset() / g_slot[]=Slot{}`，
     游戏队列上仍在执行的命令继续访问**已释放的共享 Heap/颜色槽资源**
     ⇒ DRED `Freed Allocations: Heap(25)/Resource(34)` page fault
     ⇒ `DXGI_ERROR_DEVICE_HUNG (0x887A0006)`；设备已挂死后 `CreatePlacedResource` 返回
     `DEVICE_REMOVED`，于是出现 `slots: place mv buf fail` + `UNSUPPORTED`（是结果，不是首因）。
2. **`g_dp_done_val/g_col_done_val` 从未更新（潜在同类 bug）**
   - 三队列 split 路径（`MGPU_SPLIT_3Q=1`）里 `xm_present_streams_win.cpp` 用
     `static s_dp_done_val/s_col_done_val` 递增并 Signal `g_dp_done/g_col_done`，
     而 `wait_layout_quiet` 等的是全局 `g_dp_done_val/g_col_done_val`（恒为 0）。
     一旦启用 3Q，re-layout 同样不会等 DP/colour 队列，存在相同 UAF 风险。

## 4. 修复

- `xm_producer_win.cpp`：新增 `mgpu::fg::xm::tx::wait_present_marker(timeout_ms)`，
  等 `g_pmr.fence >= g_pmr.fv`（超时打 `slots: re-layout wait present-marker fence TIMEOUT`）。
- `xm_tx_internal.h`：声明 `wait_present_marker`。
- `xm_tx_layout_win.cpp`：
  - `wait_layout_quiet()` 末尾调用 `wait_present_marker(timeout_ms)`，确保游戏队列上的
    colour-only/marker 命令全部完成后再拆旧槽/映射；
  - `CreatePlacedResource` 失败日志补充 `i=` 与 `hr=0x%08X`（后续可直接区分
    `DEVICE_REMOVED` 与真正 placement 参数/OOM 问题）；mv/dp buf 失败同样打印 index+HRESULT。
- `xm_present_streams_win.cpp`：3Q 路径改为递增全局 `g_dp_done_val/g_col_done_val`
  （删除同名 static 局部变量），让 `wait_layout_quiet` 真正等待 DP/colour 队列。

## 5. 构建与部署（2026-12-27）

- `_build_producer.bat` 构建成功（`build_exit=0`），新 producer md5：
  **`f5d41affa4ab924ecff80774cde3b406`**；已复制到 `bin\` 与 CP2077 `bin\x64\`。
- 其余不变：`fakerFG.dll/dxgi.dll/nvngx_dlssg.dll = 224704c9079b8ece96c946631c714ebf`，
  `bin\mgpu_vrr_host.exe = d323512bdb5e2788db1bb759bee12ef6`。
- 2077 preflight（`inst_2077_report.py preflight logs/inst2077_live --game-dir <2077 bin\x64> --game-exe Cyberpunk2077.exe`）：
  **RESULT: OK**。

## 6. 复测步骤（真机 2077）

1. 保持 `start_2077_live.bat` 写好的 2077 `mgpu_shim.ini`（autolaunch 已开）；
2. Steam 启动 2077，进入存档，4K DLAA + DLSS Frame Generation ON，正常游玩 ~20s；
3. 在游戏设置里切换 DLSS 档位：DLAA → DLSS Quality（2560x1440）→ 再切回 DLAA / 或切到 Balanced；
4. 每次切换后停留 ≥10s 观察画面/帧率；预期日志：
   - `record: size CHANGE 3840x2160 -> 2560x1440` 后出现 `slots: ok ... content=2560x1440 ...`
     （不再 `place mv buf fail` / `UNSUPPORTED`；也不再有 `present-marker fence TIMEOUT`）；
   - consumer：`UNSUPPORTED` 不再出现；出现 `ring re-init`/`layout reset` 后恢复 FG（`ACTIVE/present`）；
   - 无崩溃包、无 `0x887A0006`；
5. 最后游戏内正常退出，确认 Job 自动回收 supervisor/worker、无残留进程。

## 7. 备注

- 若复测仍出现 `slots: place mv buf fail`，新日志里的 `hr=` 会区分：
  `0x887A0006/0x887A0005`（设备已挂/移除 → 另有 GPU 触发源）vs `0x8007000E/0x80070057`
  （placement 参数/内存问题）。
- 本轮失败日志已归档到 `logs\inst2077_live_crash_20261227_053951`，复测将生成新的
  `logs\inst2077_live`。
