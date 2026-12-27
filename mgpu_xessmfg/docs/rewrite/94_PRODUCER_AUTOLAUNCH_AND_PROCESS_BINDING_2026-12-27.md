# 94 Producer 拉起 Consumer Supervisor + 进程绑定 + 自动退出（2026-12-27）

> 触发：`logs\instwuchang_live` 真机日志显示早期 spare 流程本身成功（等待链接/预热/首会话
> 复用），但末尾 `^C` / `hot standby exit 0xC000013A` / 无 auto-exit 日志：外部常驻 S 在游戏
> 退出后不退出，用户手动关窗口把 worker 一起 Ctrl-C 掉，且 S/worker 共写同一日志有行交错。
> 结论：产品化改为 **游戏内 producer supervisor（fakerFG/FgGovernor）拉起 consumer supervisor，
> Job Object + game_pid 双重绑定，游戏退出 S 自动退出**；外部 early/persist 模式保留给调试/复现台。

## 1. 实现内容

### 1.1 fakerFG 内 autolaunch（`src/runtime/fg_governor_win.cpp`）
- `ensure_init_locked()` 在 FgLink/ProducerSup（bus）就绪后调用 `autolaunch_consumer_locked()`：
  - 触发配置（env > `mgpu_shim.ini`）：
    `MGPU_FG_SUP_AUTOLAUNCH=1`、`MGPU_FG_SUP_LAUNCHER=<bat 路径>`；
  - 同一游戏进程多别名（dxgi.dll/fakerFG.dll）用命名事件
    `Local\mgpu_fg_sup_autolaunch_<pid>` 去重；
  - 若 `Local\mgpu_consumer_supervisor_v1` 已存在（外部 early/回归 S 在跑）→ 跳过，不重复拉；
  - 创建 **Job Object（`JOB_OBJECT_LIMIT_KILL_ON_JOB_CLOSE`）** 并保留句柄在游戏进程；
  - `CreateProcessW(ComSpec, " /d /c call \"<launcher>\" <game_pid>", CREATE_NO_WINDOW|CREATE_SUSPENDED)`
    → `AssignProcessToJobObject(job, child)` → `ResumeThread`；
    launcher cmd→bat→mgpu_vrr_host→worker 均在同一 Job 内；
  - 日志：`fg_governor: autolaunch consumer supervisor game_pid=.. launcher=.. job=1 child_pid=..`。
- Job 绑定效果：游戏正常退出/崩溃/被强杀 → Job 句柄关闭 → S 及所有 worker 由内核立即回收，
  绝不残留；游戏正常退出前 fakerFG 的 `fg_governor_shutdown()` 仍会尽量发 `EvBye`（best-effort）。

### 1.2 Consumer Supervisor bound 模式（`src/runtime/host_run_win.cpp`）
- 新增 env：`MGPU_FG_SUP_BOUND=1` + `MGPU_FG_GAME_PID=<pid>`（由 producer/launcher 传入）：
  - `persist` 自动失效（不再跨局等待）；`early_spare` 默认开；忽略 `host_deadline`；
  - 启动 `OpenProcess(SYNCHRONIZE, game_pid)`，每 tick `WaitForSingleObject(h,0)`：
    游戏退出 → 日志 `game process exited -> graceful shutdown/exit 0` → `sup.shutdown()` → 退出；
  - P 退出/liveness=3 → `producer exited -> bound exit 0`（不等待下一局）；
  - 等 P link 超时：`MGPU_FG_SUP_WAIT_P_MS`（默认 15000，0=关）；超时且游戏仍活 → 日志并 exit 1；
    游戏先退出 → `bound: game process exited before producer link -> exit 0`；
  - 仍支持外部 `MGPU_FG_SUP_PERSIST=1`（跨游戏常驻）用于调试/复现台。
- `host_init_win.cpp`：`MGPU_FG_SUP_BOUND=1` 与 PERSIST 同样视为不限时（不写 deadline）。

### 1.3 Worker 独立日志（`src/runtime/fg_supervisor_win.cpp`）
- `MGPU_FG_SUP_WORKER_LOG=1`：S 为每个 worker 创建
  `MGPU_LOG_DIR\worker_<sup_pid>_<sid>_<serial>.log`（`STARTF_USESTDHANDLES` + 继承句柄 +
  `CREATE_NO_WINDOW`），不再与 S 共写一个文件（解决 93 live 日志行交错）；默认关保持旧脚本兼容。

### 1.4 脚本
- `cons_wuchang_launch.bat <game_pid>`（新）：producer 拉起的 launcher。设置 Wuchang live 消费端
  env（同 tag `live`：stream colour / auto k / async / DMA 等）+ `MGPU_FG_SUP_BOUND=1`、
  `MGPU_FG_SUP_EARLY=1`、`MGPU_HOST_SECS=0`、`MGPU_FG_SUP_WORKER_LOG=1`、
  **强制 `MGPU_LOG_DIR=logs\instwuchang_live\cons`**（避免继承 game 的 producer log dir），
  不 taskkill 其它实例，调用 `cons_wuchang.bat`（追加日志）。
- `cons_wuchang.bat`：新增 `MGPU_CONS_NO_KILL=1`（不全局 taskkill）与 `MGPU_CONS_APPEND=1`
  （不删旧日志，append）；仍兼容手动回归。
- `prod_wuchang_inst.bat`：tag=`live`（或显式 env）写 `MGPU_FG_SUP_AUTOLAUNCH=1` +
  `MGPU_FG_SUP_LAUNCHER=%~dp0cons_wuchang_launch.bat` 到游戏 `mgpu_shim.ini`；其它回归 tag 清除
  这两个 key（不影响 `run_wuchang_inst/bus` 手动流程）。
- `start_wuchang_live.bat`：改为只写 ini（autolaunch 开启）+ 可选 `game` 拉起 Steam；
  **不再先起外部 supervisor**。用户启动 Wuchang 后无需任何 consumer 操作；游戏退出 S 自动退出。
- `stop_wuchang_live.bat`：清理异常残留的 supervisor/worker。

## 2. 复现台验证（producer autolaunch + Job + bound auto-exit）

新增 `run_fg_auto_test.bat` + `cons_fg_auto.bat` + `verify_fg_auto.py`：
- fr_harness（fakerFG/FgGovernor，FG 脚本 `off:8000,on:30000`）启动时带
  `MGPU_FG_SUP_AUTOLAUNCH=1 MGPU_FG_SUP_LAUNCHER=cons_fg_auto.bat`；
- 结果（`logs\fg_auto_verify.txt`）：**PASS**
  - prod：`fg_governor: autolaunch consumer supervisor game_pid=26376 launcher=.. job=1 child_pid=..`；
  - sup：`bound=1 game_pid=26376`、`early spare armed`、`standby reuse (early spare)`、
    `ACTIVE`、`present ready`；
  - worker 独立日志：`worker_27660_0_1.log`（会话 worker）、`worker_27660_0_2.log`（hot spare），
    均含 `[host] bus worker ON`/完整初始化日志；
  - 杀 harness（模拟游戏退出）后 `tasklist` 无 `mgpu_vrr_host.exe` → **supervisor/worker 自动退出**；
  - 说明：硬杀模拟下 Job KILL_ON_JOB_CLOSE 先杀 S（无 graceful 日志），正常退出路径可由
    EvBye + 游戏进程退出触发 graceful shutdown；两种都保证无残留。
- 回归：`run_fg_data_invalid.bat` 默认 early/persist 关闭流程仍 PASS；`run_fg_early_supervisor.bat`
  外部 early/persist 单/双周期仍 PASS（保留调试能力）。

## 3. 当前部署与 md5（2026-12-27）
- `fakerFG.dll` / `dxgi.dll` = `224704c9079b8ece96c946631c714ebf`（含 producer autolaunch）
- `xess_mfg_producer.dll` = `22bf96f530c06b9759ef37721e798f96`（代码未改，重链）
- `bin\mgpu_vrr_host.exe` = `d323512bdb5e2788db1bb759bee12ef6`（bound/worker 日志）
- `bench\fr_harness.exe` = `aaf6856aa4b37db1eda8a6c867c2597c`
- 已 `deploy_wuchang_inst.bat` 部署；已执行 `start_wuchang_live.bat` 写入 Wuchang
  `mgpu_shim.ini`：`MGPU_FG_BUS=1`、`MGPU_FG_SUP_AUTOLAUNCH=1`、
  `MGPU_FG_SUP_LAUNCHER=E:\mgpu_trackb_test\cons_wuchang_launch.bat`。

## 4. 使用（真机）
1. 部署/配置一次（`deploy_wuchang_inst.bat` + `start_wuchang_live.bat` 或已验证 ini）；
2. 用户直接启动 Wuchang（Steam）；游戏内 fakerFG 初始化后自动拉起 consumer supervisor
   （日志在 `logs\instwuchang_live\cons\gamewuchang_consumer.log` + `worker_*.log`，
   producer 在 `logs\instwuchang_live\prod\`）；
3. 游戏退出时 Job+PID 绑定保证 supervisor/worker 自动回收，无残留、无需手动关窗口；
4. 调试/回归仍可用 `run_wuchang_bus_inst.bat`（手动 consumer + 外部 supervisor 模式）。

## 5. 真机验证（2026-12-27，Steam 启动 + 游戏内按钮退出）— PASS

- 启动：`start_wuchang_live.bat` 只写 ini；Steam 启动 Wuchang（PID 14432）；
  `prod\fakerFG.log`: `fg_governor: init pid=14432` →
  `autolaunch consumer supervisor game_pid=14432 launcher=E:\mgpu_trackb_test\cons_wuchang_launch.bat job=1 child_pid=23028 resume=1`；
  新 supervisor（PID 26084）日志：`persist=0 early_spare=1 bound=1 game_pid=14432 wait_p_ms=15000`；
  全程无需任何手动 consumer 操作。
- 会话：early spare（pid 8668）预初始化 `cold chain +641ms / inputs-pre +672ms` → `parked before producer attach`；
  游戏约 74.3s 后 `session request sid=2248146945` → `standby reuse (early spare)` → `ACTIVE`；
  `spare worker: attach done (359ms, handshake 0ms)` → `present ready (+74328ms from S spawn)`；
  hot spare pid 30660 就绪；日志分离：`gamewuchang_consumer.log`（S 事件）+
  `worker_26084_0_1.log`（会话 worker）/`worker_26084_0_2.log`（hot spare）。
- 运行质量（worker_26084_0_1.log，约 87s 会话）：
  - 86 个 `rate` 采样 `out_meas` 平均 116.7（正常段 118–120），k 分布 3:14 / 4:57 / 5:11 / 6:3；
  - 8 个 `[perf] 10s` 窗口 `out` 约 118–120/s，`starve=0 drainfail=0 pairmiss=0`；
  - `[pair2] strict` 86/86 全 100.00%，`[pair] marker` 86/86 100%，`[own] exec` 2520/2520 ok fail=0，无 worker 重启；
  - `4X-VERDICT`: TRUE-4X 2 / STATIC-PAIR 6 / SKIP-K 1（静态/菜单场景 STATIC-PAIR，运动场景 TRUE-4X）；
  - `fg-data`: 仅首个 `colour_only` hold 1 帧（0ms），78ms 后恢复（`data_invalid=0 exec_fail=0 degen=0`）；
  - 7 次菜单/退出切换 `stream starve`（140–190ms）后恢复 1X→FG on；退出前 1 次
    `main loop stuck 1500ms stage=pacing`。
- 退出（游戏内按钮点退出）：游戏进程结束后 Job `KILL_ON_JOB_CLOSE` 立即回收 S/workers
  （S 无 graceful 行，会话 worker 日志在 `[wf] n=335 ...` 处截断）；`tasklist` 无
  `mgpu_vrr_host.exe` / `Project_Plague`，无残留。
- 备注：本次日志为 append 模式，`gamewuchang_consumer.log` 前 2160 行 / `fakerFG.log` 前 230 行为
  上一轮外部 persist 运行（fakerFG PID 28136）残留，本轮从 consumer 行 2160、fakerFG 行 231 开始；
  后续分析前可先归档/清理日志，或给 launcher 增加按 game_pid 的日志轮转。

