# 93 早期/常驻 Consumer Supervisor（游戏全流程免操作体验）2026-12-27

> 目标：consumer supervisor 可以在游戏之前启动并常驻等待 producer supervisor（fakerFG/FgGovernor）
> 的事件；游戏任意顺序启动/关闭/重启都能自动进入正确会话流程，用户启动游戏后无需手动操作。

## 1. 问题与修复（实机/复现台暴露）

1. **warm standby 在 FG 未 ON 时 exit 43 循环**：`host_init_inputs_ring()` 的旧 DfSync gate
   （`host_fg_gate_state()==0`）会把尚未 On 的完整初始化 warm standby 判死，S 每 500ms 重拉一次
   → 启动/菜单阶段反复 D3D/XeFG 初始化。
2. **spare 首次 ACTIVE 无法 attach**：`host_run` 主循环 `bus_worker && !host_bus_active()`
   门控在 attach 块之前就 `continue`，而 spare 的 `g_spare_attach_pending` 让 `host_bus_active()`
   恒 false → 永远进不了 `attach_producer()`（热备被提升后同理会卡住）。
3. **attach 竞态**：首会话 ACTIVE 紧跟在 `SetOptions ON` 证据之后，P 的 `go_on_locked()` 可能
   还没执行，DfSync `fg_enabled=0`；bus worker 用旧 DfSync gate 会被误判 exit 43。
4. **P/S 跨游戏重启**：常驻 S 若不关闭旧 peer ring，下一局 P 的 `Ring::create` 会
   `ERROR_ALREADY_EXISTS` 失败；P 退出后 S 必须 `shutdown()` 释放 ring 并重新等待建链。
5. **deadline**：`MGPU_HOST_SECS` 在启动/菜单阶段会提前到期退出；常驻模式需不限时。

## 2. 实现

### 2.1 Supervisor / host_run / host_init
- `fg_supervisor.h` `Config::early_spare`：
  - `Connected/Idle` 且无会话、`sid=0` 时预拉 **spare**（`MGPU_FG_SPARE=1`，只做
    window/device/chain/targets/inputs_pre，不碰 DfSync/plan/ring/capture，停泊不退出）；
  - `EvSessionRequest` 到达：若 spare 存活 → `swap_slots()` + `EvSessionAssign` 直接提升
    （日志 `[sup] standby reuse sid=.. pid=.. (early spare)` + `spawn .. (warm standby reuse)`）；
  - P 对 sid=0 plan 的 `EvPlanApplied/EvProducerReady` 在 early_spare 下转发给 spare
    （`Supervisor::on_p/on_w_spare`）；
  - `early_spare=1` 时禁用旧的 full-init warm standby（避免 exit43 循环）；
  - `worker_alive_spare()/spare_pid()` 查询接口。
- `host_run_win.cpp`：
  - `MGPU_FG_SUP_PERSIST=1`：`host_supervise_bus` 无 P 时持续重试 `sup.start`（2s 打一次
    `waiting for producer supervisor link ...`）；P 退出/失联后 `sup.shutdown()` 释放旧 ring →
    回到外层等待下一个游戏；**忽略 deadline**；
  - `MGPU_FG_SUP_EARLY=1`（缺省跟随 PERSIST）：启用 `c.early_spare`；
  - `MGPU_FG_SUP_TRACE=1`：1Hz `[supervisor] trace st=.. sid=.. p_live=.. rx_ctrl=..` 诊断；
  - **spare attach 门控修复**：`spare_attach_now = attach_pending && g_bus_active` 时放行门控，
    本拍跳过 `stage_pacing`，先执行 `attach_producer()`（session/plan/inputs/ring/overlay/capture）
    再进入正常 capture/present；attach 日志 `spare worker: ACTIVE -> attach producer ...` /
    `attach done (..ms)` / `ring fences refreshed after adopt ok`。
- `host_init_win.cpp`：
  - `MGPU_FG_SUP_PERSIST=1` 或 `MGPU_HOST_SECS<=0` → `p.game_secs=365天`（不限时，不写
    `host_deadline.txt`）；
  - `host_init_inputs_ring()` 对 **bus worker** 不再用旧 DfSync gate 判 `exit 43`（会话生命周期
    由事件总线 `EvStreamPause/Resume/End` 管），避免 attach 抢跑竞态。
- `cons_wuchang_inst.bat`：`MGPU_LOG_DIR` 支持外部覆盖；新增 tag `live`（同 bus/auto 的
  DMA/auto-k 设置）；等待用 `ping` 代替 `timeout`。

### 2.2 Wuchang 常驻使用方式（用户零操作）
- `start_wuchang_live.bat`：写 Wuchang `mgpu_shim.ini`（`MGPU_FG_BUS=1`、
  `MGPU_FG_ON_QUIET_MS=600`、`MGPU_FG_EVIDENCE_TIMEOUT_MS=1500`、`MGPU_FG_OFF_GRACE_MS=1500`、
  `MGPU_FG_STANDBY_TEARDOWN_MS=20000`，`PROD_NO_LAUNCH=1` 不启动游戏），然后以
  `MGPU_FG_SUP_PERSIST=1 MGPU_FG_SUP_EARLY=1 MGPU_HOST_SECS=0` 最小化启动常驻 supervisor；
  用户随后从 Steam 启动 Wuchang（或 `start_wuchang_live.bat game` 直接拉起 Steam）。
  - 日志：`logs\instwuchang_live\cons\gamewuchang_consumer.log`、`logs\instwuchang_live\prod\`。
- `stop_wuchang_live.bat`：停止 supervisor/worker。
- 行为：supervisor 启动后等待 P link；游戏启动出现 FgGovernor 事件后立即连接并预热 spare；
  游戏 FG ON 发 `EvSessionRequest` → `standby reuse (early spare)` → ACTIVE → attach(≈0.5s) →
  首帧上屏；游戏关闭 → `producer exited -> waiting for next producer supervisor` → 旧 ring
  释放，下一次启动游戏重新连接，无需重启 supervisor。

## 3. 验证

### 3.1 复现台：`run_fg_early_supervisor.bat`（新增）+ `verify_fg_early.py`
- 场景：supervisor 先启（3s 前）；harness 后启且 `HARNESS_FG_SCRIPT=off:8000,on:30000`（窗口存在、
  FG 8s 后才 ON）。验证日志：
  - `early spare armed` → 预热 `cold chain +704ms` / `spare worker: parked before producer attach`
    在 `session request` 之前完成；`standby_exit43=0`；
  - FG ON 后 `[sup] session request` → `standby reuse (early spare)` → `ACTIVE` →
    `spare worker: ACTIVE -> attach producer` → `attach done (500ms)` → `present ready`。
- **单周期 PASS**：`early_armed=1 reuse_tag=True active=1 present_ready=1 parked=2
  park_before_session=True attach=1/1 standby_exit43=0 worker_exit=0 DEVICE_REMOVED=0`。
- **双周期（`FG_EARLY_CYCLES=2`，跨两次游戏启动/退出）PASS**：
  `wait_link=4 early_armed=2 active=2 present_ready=2 wait_next=2 attach=2/2
  standby_exit43=0 worker_exit=0`；第 1 次 `present ready +9188ms`（含等待 FG ON 8.6s），
  第 2 次 `+1343ms`；两次均 `standby reuse (early spare)` + `ring fences refreshed`。

### 3.2 默认流程回归
- `run_fg_data_invalid.bat`（early/persist 均关闭）：**PASS**（`data_invalid_events=6`、
  `holds=6 recoveries=6`、`reasons=colour_only,dim_mismatch,mv_missing,mv_stale,tag_stale`、
  `worker_restart=0 exec_fail=0 DEVICE_REMOVED=0`）。

## 4. 新二进制 / 部署
- `bin\mgpu_vrr_host.exe` = `64378d7e6c72b554e9b15401feb4446f`（本轮变化：early spare /
  persist / attach 修复 / bus gate 竞态）
- `xess_mfg_producer.dll` = `638870059efbff13f21db479ce335432`（本轮代码未改；全量构建重链）
- `fakerFG.dll` / `dxgi.dll` = `e65f2cebec01af5f8a79e6a371c8f64b`（本轮代码未改；全量构建重链）
- 已 `deploy_wuchang_inst.bat` 部署，preflight **RESULT: OK**（producer/fakerFG/dxgi、host、
  21 cso 一致）。
- 测试脚本：`tools/perf/win/run_fg_early_supervisor.bat`、`verify_fg_early.py`、
  `start_wuchang_live.bat`、`stop_wuchang_live.bat`、`cons_wuchang_inst.bat`（live tag）。
- 真机使用：先 `start_wuchang_live.bat`，再启动 Wuchang；日志/汇总在
  `logs\instwuchang_live\`（可用 `inst_2077_report.py summary logs/instwuchang_live ...`）。
