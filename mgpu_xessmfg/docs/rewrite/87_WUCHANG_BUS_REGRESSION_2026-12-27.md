# 87 Wuchang 真机回归准备：事件总线 + 热备 + adopt/fence 修复（2026-12-27）

> 目标：把复现台已验证的「FG 事件总线（MGPU_FG_BUS=1）+ P3 warm/hot standby +
> in-proc canvas 重建 + adopt 后重建共享 fence（修花屏撕裂）」搬到 Wuchang 真机做回归。
> 本文只做部署与脚本准备；实际执行由用户按下面步骤操作。

## 1. 部署（已完成）

游戏目录：`D:\SteamLibrary\steamapps\common\Wuchang Fallen Feathers\Project_Plague\Binaries\Win64`

| 文件 | md5 | 说明 |
|---|---|---|
| `fakerFG.dll` / `dxgi.dll`（游戏目录） | `32137f1775ffd6056b5fe6c19fe15b4d` | 最新 `build\Release\fakerFG.dll`（含 FgGovernor P 事件总线端点） |
| `xess_mfg_producer.dll`（游戏目录 + bin） | `0466de6a983ab50f3445279128e5817d` | 最新 producer（含 adopt fence 重建 / colour sink 尺寸守卫等） |
| `bin\mgpu_vrr_host.exe` | `ca417d08f9a84de6b650bccd833c6505` | 最新 consumer（bus S + hot/warm standby + adopt 重建 fence） |
| `bin\shaders\fr_*.cso` → 游戏 `shaders\` | 21/21 OK | `deploy_wuchang_inst.bat` 已复制 |
| `fr_codec.hlsl`（游戏目录） | `6e5ce38f1674b4e34eec1c431e7ada8c` | 已确认 |
| `fr_codec.cfg` | `1` | MV+DP FR 开启 |

部署方式：`E:\mgpu_trackb_test\deploy_wuchang_inst.bat`（已执行）；
`inst_2077_report.py preflight` 结果 **RESULT: OK**（21 cso bad=0，dxgi/fakerFG/producer/host/fr_codec.hlsl 全一致）。

## 2. 脚本（repo `tools/perf/win` == `E:\mgpu_trackb_test` == `E:\mgpu_trackb_test\src\tools\perf\win`）

改动：
- `prod_wuchang_inst.bat`：把 `MGPU_FG_BUS` 写入游戏目录 `mgpu_shim.ini`（未设置时默认 `0`=旧路径；
  由 bus 入口脚本传入 `1`）；env 记录行增加 `FG_BUS=`。
- `cons_wuchang_inst.bat`：新增 `bus` tag 分支（DMA / auto-k 设置同 `auto`：k 从 2 起步、CeilingSelector、warmup 2000）。
- `run_wuchang_inst.bat`：允许 tag `bus`（run dir `logs\instwuchang_bus`）。
- `inst_2077_report.py summary`：识别 `[supervisor] bus mode` 日志，追加 `--- bus mode ---` 段：
  `[sup]` 计数（spawn / standby_spawn / reuse / active / present_ready / wexit / hot_ready /
  warm_armed / plan_applied / worker_ready / ev_active / ev_reset_layout / starve）、
  `[supervisor] bus exit ...` 汇总行、`prod\fakerFG.log` 的 P 事件数 / `fg_governor: bus` 行、
  以及事件时延（S.req_rx→S.accept_tx、S.accept_tx→P.plan_applied_tx、S.spawn→present_ready、
  S.standby_reuse→active_tx/present_ready、Pause/Resume、End→EndAck 的 p50/p95/max）。

新增：
- **`run_wuchang_bus_inst.bat [seconds]`**：Wuchang 真机 bus 回归入口（默认 120s）。
  默认设置（均可用外部 env 覆盖）：
  - `MGPU_FG_BUS=1`（P/S/W 走事件总线）
  - `MGPU_BUS_INPROC_RESET=1`（切档/改分辨率走 in-proc canvas 重建，不重启 worker）
  - `MGPU_FG_WARM_STANDBY=1`、`MGPU_FG_HOT_STANDBY=1`、`MGPU_FG_HOT_STANDBY_DELAY_MS=1500`
  - `MGPU_WGC_TRACE/FLIP_TRACE/PACING_TRACE=0`（需要诊断时外部设 1）
  流程复用 `run_wuchang_inst.bat bus`：preflight → 写 `mgpu_shim.ini` (含 `MGPU_FG_BUS=1`) → Steam 启动 →
  用户进玩法按任意键 → consumer 跑 N 秒 → summary。
- **`wuchang_bus_kill_worker.bat`**：consumer 运行期间另开窗口执行，解析
  `logs\instwuchang_bus\cons\gamewuchang_consumer.log` 最新的 `[sup] ACTIVE sid=.. pid=..` 并
  `taskkill /F /PID`，用于验证热备提升（应出现 `[sup] standby reuse sid=.. pid=.. (hot swap)`）。
- **`wuchang_bus_summary.bat`**：随时重跑/查看 `logs\instwuchang_bus\summary.txt`。

## 3. 用户执行步骤

1. 确认 Wuchang 未运行；双击 `E:\mgpu_trackb_test\run_wuchang_bus_inst.bat`（默认 120s；
   想更长可命令行 `run_wuchang_bus_inst.bat 180`）。
2. 脚本自动 preflight（应 `preflight RESULT: OK`）→ 写 ini（含 `MGPU_FG_BUS=1`）→ 通过 Steam 启动 Wuchang。
3. 游戏内确认：**HDR OFF**、**DLSS Super Resolution ON**、**DLSS Frame Generation ON**；
   载入存档进入玩法，保持前台约 10 秒。
4. 回到 bat 窗口按任意键，consumer 启动（`[supervisor] bus mode ...`、`[sup] spawn/ACTIVE`）并自动聚焦 Wuchang。
5. 在 %SECS% 运行窗口内依次做以下动作（对照验收）：
   - **A 稳态**：站立/移动 10–15s，看画面正常、无花屏/撕裂；
   - **B 菜单/暂停**：Esc 开菜单停 2–3s 再关，反复 2 次（期望 Pause/Resume 1X 保活，不重建 worker）；
   - **C Win+Tab / 切出切回**：切到桌面 2–3s 再切回（期望无花屏、不崩、Resume 后恢复插值）；
   - **D 加载/读档**：传送或读档一次（期望短暂 starve→1X，恢复后画面正常）；
   - **E 切档/分辨率**：DLSS 档位切换（或窗口/分辨率变化）1 次（期望 `[host] bus: EvResetLayout`，
     默认走 in-proc canvas 重建，无 worker 重启或仅个别 exit42 重拉）；
   - **F 杀 worker**：另开窗口双击 `wuchang_bus_kill_worker.bat`（杀掉 ACTIVE worker，期望
     `[sup] standby reuse ... (hot swap)` 快速恢复，画面正常无撕裂）。
6. 运行结束自动出 summary：`E:\mgpu_trackb_test\logs\instwuchang_bus\summary.txt`；
   日志：`cons\gamewuchang_consumer.log`（S+W 日志）、`prod\xess_mfg_producer.log`、
   `prod\fakerFG.log`（P `[ev] who=P` 与 `fg_governor` 日志）、`events_producer.csv` 等。

## 4. 验收判据

- 画面：稳态/切菜单/Win+Tab/切档/杀 worker 后均无花屏、无撕裂（本轮花屏撕裂修复的核心目标）。
- consumer 日志：
  - 出现 `[supervisor] bus mode (84 §20): link=Local\mgpu_fg_ring_v2_default_ps`；
  - `[sup] spawn` → `[sup] ACTIVE`；稳态期间单 sid、无持续 fault/超时；
  - 菜单/失焦 → `[ev] ... EvStreamPause/Resume`（或 1X keep-alive），不反复重建 worker；
  - 切档/几何变化 → `[host] bus: EvResetLayout` + canvas in-proc rebuild；
  - 杀 worker → `[sup] standby reuse ... (hot swap)` + 新 ACTIVE，present ready 快速恢复；
  - `[supervisor] bus exit` 汇总计数器与预期一致（accept/active/pause/resume/...）。
- 画面质量/性能：`summary.txt` 中 `out_meas` 接近显示刷新（Wuchang 基线 120Hz）、`rpp≈1`、
  `pair2` 高；`prod\fakerFG.log` 有 `fg_governor: bus` 及 P 事件；`pub>0` 持续增长。
- 无设备移除/崩溃（`DEVICE_REMOVED_lines=0`，进程正常退出/可 Ctrl-C 结束）。

## 5. 回退方案

- 任一场景异常需要回退旧路径：
  - 运行旧入口 `run_wuchang_mvdppdma.bat`（`prod_wuchang_inst.bat` 会因未设置 `MGPU_FG_BUS` 写入 `0`，
    consumer 走旧 FgLink epoch supervisor）；
  - 或显式 `set MGPU_FG_BUS=0` 后再跑 `run_wuchang_bus_inst.bat`（会写 `MGPU_FG_BUS=0` 到 ini，但 log dir 仍为 bus）。
- 热备开关单独回退：`set MGPU_FG_HOT_STANDBY=0` 或 `MGPU_FG_WARM_STANDBY=0`；
  in-proc 重建回退：`set MGPU_BUS_INPROC_RESET=0`。
