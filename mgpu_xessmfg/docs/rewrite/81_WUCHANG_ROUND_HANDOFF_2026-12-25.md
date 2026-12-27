# 81 Wuchang 生产侧收尾与交接（2026-12-25）

> 接 `80_PRODUCER_XEFG_BACKEND_ALIGNMENT_2026-12-25.md`。本轮从「Wuchang 真机 Win+Tab 崩溃」一路
> 排到「consumer 起不来」，根因链已基本清完；游戏侧缺陷已定性；生产侧结构性改动（XeFG 后端 +
> OptiScaler 对齐）保留。剩余是「软重启/make-before-break」与真机复测。过程细节见 `78` 第三十~五十二批。

## 1. 本轮已定论

| 问题 | 结论 |
|---|---|
| Wuchang Win+Tab / 切 HDR 崩溃 | **游戏厂商问题**：明末自实现 HDR（`fmt=24` + `SetColorSpace1(G2084/P2020)`，绕过引擎开关）+ HDR 下 FSR-FG 本就失效（游戏内提示）；lock_frame 文档 §12.5 早已要求 Wuchang 开 FG 必须 HDR off。**HDR 关闭后崩溃消失**。Wuchang 测试一律 HDR OFF。 |
| producer 结构 | 已按 lock_frame `faker_fg` + OptiScaler 对齐：libxess(XeFG) 建链交给游戏（`MGPU_OWN_CHAIN=1`）、真链 vtable 钩子、无边框 + 全屏模拟；`sl.dlss_g` 插件剥离（`STRIP_DLSSG=1/SL_LOAD_PLUGIN=0`，对齐 `Streamline_Hooks:287`）；每帧喂 XeFG：`TagFrameConstants → SetPresentId → TagResource(MV/dp/HUDless) → BACKBUFFER rect`（仅游戏 FG 开时，`en=0` 保持 1X）；常量含相机 basis view + LH 投影；FG 边沿 `set_interp(1)+set_enabled(true→false)`、pause10；resize：`wait_game_queue_idle` + `keep_flags` + Activate/Deactivate + 后置 pause10 + producer `MgpuProducerOnSwapchainResize`；`MGPU_XEFG_ACTIVE=1` 仅诊断（prod 脚本自动删）。 |
| consumer 起不来（连锁） | 已修四处：① `api_present` 的 quiet/resize-pause 早退跳过 `tx::poll` → 移入 poll；② `tx::poll` teardown 后同 req 被早退 → 允许重应用（1s 节流）；③ consumer 心跳只在主循环写（主循环等首帧阻塞）→ **worker 线程也刷 `hb_consumer_ms`** + producer `plan_grace` 10s；④ `on_record` 的 `g_game_fg` 门控在 Wuchang 频繁 `eOff/eOn` 下丢 record → **1.5s 门控宽限**；另 ⑤ quiet 窗口不再丢弃已录制的 pending（`!g_pending.valid` 才早退）。 |
| 软重启（已落第一版） | governor `SetOptions(eOff)` 宽限 `MGPU_FG_OFF_GRACE_MS`=1500ms（宽限内不动 `game_fg/epoch`）；supervisor `!still` 宽限 `MGPU_FG_STOP_GRACE_MS`=3000ms 才停 worker；brief off 期间 producer 不 teardown、consumer 1X 呈现。 |
| 结构方向共识 | 不做“worker 巨型状态机”：保留**硬重启语义**，用 **epoch 合并 + make-before-break（先起新 worker 再停旧）+ warm standby（预热 device/窗口/pipeline cache/XeFG port）+ pipeline library 缓存** 让重启变快；同时把“菜单/加载/DLSS 档位/高帧菜单”等场景做成**复现台场景**快速迭代，避免真机试错。 |

## 2. 当前二进制（三游戏/镜像已核对）

- `fakerFG.dll`（= dxgi.dll）= `db51c3f21dfa2049bb532dc8e30489fe`
- `xess_mfg_producer.dll` = `cbaa5e3c42cc96a4a2ac0beb7e557588`
- `mgpu_vrr_host.exe` = `377799eb0f4fa6920ddf84b360e83fac`（build = bin）
- 源码/文档与 `E:\mgpu_trackb_test\src\` 镜像同步（每次改后即 cp，个别 D: 写入需 md5 复核）。

## 3. 尚未验证 / 下一步（新对话起点）

1. **真机复测 Wuchang consumer**（HDR 关闭，`run_wuchang_mvdppdma.bat`）：验证第五十二批（quiet 不丢帧）+ 第五十三批（record 门控 1.5s 宽限）后 `pub>0`、consumer 不再 `stream starve`，产出 `summary.txt` → 做 Wuchang 延迟基线（对比 79 的 PBZ）。
2. **复现台 FG 门控场景族**（用户提出的下一步）：
   - `fr_harness` 加 `HARNESS_FG_GATE_SCRIPT=on_ms,off_ms[,n]`（定时调 `slDLSSGSetOptions` 走 fake player→FgGovernor 同链路）与 `HARNESS_PRESENT_STALL_SCRIPT`（暂停 present/tag 模拟加载/菜单）；
   - `bench/perf/run_scenarios_win.py` 加 case：`gate_flap_fast`（300on/200off）、`gate_flap_burst`、`gate_flap_long`、`menu_burst`、`loading_stall`、`size_switch`（`HARNESS_SIZE_SCRIPT` + flap）、`consumer_kill`；
   - 判定：supervisor `stop worker` 次数、producer `pub` 增长 / `no consumer (hb` 窗口时长、consumer `stream starve` 时长、`pair2`、`real_at_present`；
   - 另加 worker 冷启动阶段计时（device/窗口/XeFG port/chain/ring/READY）作为 make-before-break 基线。
3. **make-before-break + warm standby**（待做）：supervisor 不先杀旧 worker；新 worker READY 后原子交接；warm standby 预热 device/窗口/pipeline cache/XeFG port；`D3D12PipelineLibrary` 缓存；epoch 合并（FG 稳定 400–600ms 才落定）。
4. **档位切换 / 菜单 / 高帧**：允许时分硬重启走 make-before-break；菜单高帧限速、repeat-last、1X 呈现（若做 in-place 软路径再补，优先台架上验证）。
5. 其他遗留：`hkFGRelease` 旧后缓冲/旧链引用保护（OptiScaler）；`dummy_get_state` 的 `numFramesActuallyPresented`；`api_set_game_fg(1)` 侧是否同样需要 1.5s 对称宽限（现只在 record 门控侧）。

## 4. 相关文件

- 过程：`78_LATENCY_ROUND_SUMMARY_AND_PBZ_HANDOFF_2026-12-25.md`（第三十~五十二批）
- 结构：`80_PRODUCER_XEFG_BACKEND_ALIGNMENT_2026-12-25.md`
- 基线：`79_PBZ_LATENCY_BASELINE_2026-12-25.md`
- 台架：`23_TESTHARNESS.md`、`49_XEFG_BENCH.md`、`73_CODEC_BENCH_FAST_ITER.md`；`E:\mgpu_trackb_testench\perf\{run_scenarios_win.py,prod_base.bat,cons_base.bat}`
- 脚本：`prod_wuchang_inst.bat`（默认 `STRIP_DLSSG=1, SL_LOAD_PLUGIN=0, OWN_CHAIN=1, BORDERLESS_CHAIN=1, GAME_FG_IGNORE=0`，每轮删 `XEFG_ACTIVE/DXGI_HOOKS/SL_ARCH`）、`run_wuchang_mvdppdma.bat`、`wuchang_noplug_fg.bat`、`wuchang_xefg_active.bat`
