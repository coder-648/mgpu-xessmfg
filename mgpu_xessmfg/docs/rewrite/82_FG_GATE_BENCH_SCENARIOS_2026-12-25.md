# 82 FG 门控复现台场景族与冷启动基线（2026-12-25）

> 接 `81_WUCHANG_ROUND_HANDOFF_2026-12-25.md` 第 3.2 节：先把 **FG 门控场景族** 在复现台
> 搭起来并自动判定，拿到 make-before-break / warm standby 的对照基线；本轮未动真机。
> 所有场景在 `E:\mgpu_trackb_test` 复现台（`fr_harness.exe` + `mgpu_vrr_host.exe` +
> 出货 `xess_mfg_producer.dll`）实跑，7/7 PASS。

## 1. 本轮改动

### 1.1 复现台 `fr_harness`（`tools/fm_fakefg_win.cpp`）

- **改走生产 FgGovernor**：不再在 harness 里手写 FgLink 状态机，改为直接编入并调用
  `src/runtime/fg_governor_win.cpp`（`fg_governor_init/set_options/fg_evidence/tick`）：
  - 600ms quiet、1500ms off-grace（`MGPU_FG_OFF_GRACE_MS`）、450ms no-evidence 超时
    与真机 fakerFG 完全同一条代码路径；
  - 保留 `[harness] gov: FG on/off/ACTIVE` 兼容日志（边沿从 FgLink 读回打印），
    另把 `fg_log` 输出到 `[harness][gov] ...`（stdout）。
- **新增 `HARNESS_FG_GATE_SCRIPT=on_ms,off_ms[,n]`**（等价定时调 `slDLSSGSetOptions` →
  `mgpu_producer_set_game_fg` 同链路）：
  - `HARNESS_FG_GATE_WARMUP_MS`（默认 4000）先跑一段 on，让首个 worker 起来；
  - `n` 缺省/0 = 无限循环；`n>0` 走完 n 个周期后保持 on。
- **新增 `HARNESS_PRESENT_STALL_SCRIPT=start_ms:dur_ms[,...]`**：窗口内不 sink / 不 present /
  不 tag（模拟加载/菜单冻结），仍泵窗口消息并驱动 `fg_governor_tick()`（心跳）。
- **pattern + size script 支持**：`apply_plan` 重建 mv/depth 纹理后同步重建 pattern 的 UAV
  描述符（原来两者组合被强制禁用）。
- `build_harness.bat` 增加 `fg_governor_win.cpp` 与 `/I %SRC%\third_party`。

### 1.2 冷启动 / starve 埋点（为 make-before-break 基线）

- `host_run_win.cpp`：`[host] cold <stage> +Nms`（hello / params / session / window / device /
  chain（含 XeFG port + 自建链 + selftest）/ targets / inputs（含 xm ring 映射）/ overlay /
  capture / ready）；supervisor 在 ACTIVE 时打 `[supervisor] cold epoch=E spawn_to_active=Nms`。
- `host_pipeline_win.cpp` / `host_pacing_win.cpp` / `host_ctx.h`：
  - starve 恢复打时长 `[host] (stream|ring) resumed after starve (Nms) -> FG on`；
  - 1X 退出打时长 `[host] FG on: ... (1X exit, interp_changed=%, 1x_ms=N)`。

### 1.3 场景 runner 与自动判定

- `bench/perf/run_scenarios_win.py`（= `tools/perf/win/run_scenarios_win.py`）新增 7 个场景
  （`FG_GATE_ENV` 与 `run_fg_epoch_auto.bat` 已验证配置对齐 + marker=1）：
  - `gate_flap_fast`：warm 8s 后 `300on/200off` 无限；
  - `gate_flap_burst`：warm 8s 后 `350on/250off × 8` 再保持 on；
  - `gate_flap_long`：warm 8s 后 `6000on/4500off × 2` 再保持 on；
  - `menu_burst`：`on:4000,off:800,on:1000,off:800,on:1000,off:800,on:1000,off:2200,on:6000,off:600,on:4000`；
  - `loading_stall`：`HARNESS_PRESENT_STALL_SCRIPT=11000:3000`（Harness t0 计时）；
  - `size_switch`：4K↔1440 三段×150 帧 + 短门控 + **`MGPU_RESTART_ON_LAYOUT=1`**（走生产 exit 42 重排路径）；
  - `consumer_kill`：运行到一半按日志里的 worker pid `taskkill /F /PID`（只杀 worker，不杀 supervisor）。
- 新增 `verify_fg_gate_harness.py`：按日志自动汇总并 PASS/FAIL：
  - supervisor spawn/stop/exit rc/ACTIVE/crash-retry；producer pub_sum、`no consumer` 窗口；
  - consumer `stream/ring starve` 次数与恢复时长、`1X enter`/`1x_ms`、`pub stall`；
  - `[pair2]`、`[lat] real_at_present`、`out_real`；
  - worker 冷启动各阶段耗时 + `spawn_to_active`。
- `run_scenarios_win.py`：gate 场景跑完自动调用判定并落 `judge.txt`；顺带修了 worker 重启后
  `perf_consumer.csv` 重复表头导致 `float('out_per_s')` 抛异常的问题。

## 2. 实跑结果（2026-12-25，复现台，7/7 PASS）

二进制：`fr_harness.exe`=99134f7fd29ccf2d715b18cb1a8370d4、
`mgpu_vrr_host.exe`=b0a095f0516b5a5e477b45e7e8d5a1b8；
`xess_mfg_producer.dll`=cbaa5e3c42cc96a4a2ac0beb7e557588、
`fakerFG.dll`=db51c3f21dfa2049bb532dc8e30489fe 未变。
日志根：`E:\mgpu_trackb_test\logs\scenarios\<tag>\`（含 judge.txt）。

| 场景 | 结果 | 关键证据 |
|---|---|---|
| `gate_flap_fast` | PASS | gov on/off=1/0，active=1，spawn=1/stop=0/crash=0（1500ms off-grace 生效）；pub_sum=101（**抖开始后生产端停发**，pub_stall=1）；pair2 100%；real_at_present 85.9ms(n=4) |
| `gate_flap_burst` | PASS | gov on/off=1/0，spawn=1/stop=0/crash=0；pub_sum=425；starve(ring) 8422ms；pair2 min 91.3%，real_at_present 63.7ms(n=15) |
| `gate_flap_long` | PASS | gov on/off=3/2，active=[2,4,6]；worker 自退 rc43 两次（stop=0，未等 supervisor 3s 强停）；pub_sum=626；1x enter=2；real_at_present 71.0ms(n=21) |
| `menu_burst` | PASS | gov on/off=3/2，spawn=3 active=[2,4,6]；starve 8 段合计 18.8s，**max=5579ms**；pub=9；pair2 min 85.7%，real_at_present 74.3ms(n=30) |
| `loading_stall` | PASS | stall 命中 t=11.0s/3000ms；gov FG off(no FG evidence) → epoch3，14.0s 恢复 → epoch4；stop=1/exit43，spawn=2 active=[2,4]；out_real_min=30.0（回落 1X）；pub_sum=565 |
| `size_switch` | PASS | 4 次 size 切换 → 4× worker exit 42 同 epoch respawn（spawn=5，active 全 2）；pub_sum=491；ring starve max=6156ms；real_at_present 78.2ms(n=14) |
| `consumer_kill` | PASS | kill worker → crash-retry rc=1 ran=12453ms retry 1/5(150ms) → 同 epoch [2,2] 重拉 ACTIVE；后续 rc 规整；pub_sum=646 |

### 2.1 冷启动基线（make-before-break / warm standby 对照）

- 常规 worker（多次场景一致）：`window≈15–31ms`、`device≈141–172ms`、
  `chain≈671–734ms`（含 XeFG port/own presenter init + selftest）、
  `inputs≈150–190ms`（含 xm ring 映射）、`overlay≈0`、`capture≈150–190ms`（含 PF 池/预热）、
  `ready≈953–1154ms`；`spawn_to_active≈969–1328ms`。
- 重排/重启后的 worker（size_switch / consumer_kill）冷启动仍在 ~1.0–1.3s，说明
  **硬重启成本主要花在进程内 chain/XeFG init + capture 预热**，是 warm standby 的主要目标。

## 3. 本轮暴露的问题 / 下一步（按优先级）

1. **快速门控抖动会把生产端“饿死”（新发现，gate_flap_fast）**：
   `api_set_game_fg(enabled)` 每次 enable 边沿都把 600ms quiet 重新武装；`300on/200off` 下
   永远等不到 600ms 连续 enable → producer record 一直是 skip（pub_sum 只有 warmup 段的 101，
   pub_stall=1）。FgGovernor 的 1500ms off-grace 保住了 worker 不重启，但画面没有新 FG 帧。
   与 handoff 第 3.5 条的 `on_record` 1.5s 宽限同类，建议下一轮给 `api_set_game_fg` 的
   quiet 也加“持续 on 才重新武装/短抖动不重置”（或统一到 `MGPU_FG_OFF_GRACE_MS`），
   然后用 `gate_flap_fast` 回归（期望 flutter 期间/结束后 pub 继续增长）。
2. **硬重启观感缺口（make-before-break 目标）**：`menu_burst` starve 合计 18.8s、最长 **5.58s**；
   `gate_flap_long`/`menu_burst` 每次 epoch 切换 ≈1.0–1.3s 冷启动；`size_switch` 4 次重排每次
   ~1s 且最长 ring starve 6.16s；`loading_stall` 3s 冻结后恢复 ACTIVE 用了 ~3.1s（含 supervisor
   3s stop-grace + 新 worker 冷启动）。下一步按 81 的架构方向做 epoch 合并 + make-before-break
   （新 worker 先 READY 再停旧）+ warm standby（预热 device/window/XeFG port/pipeline cache），
   基线直接看这些场景的 `max starve` 与 `spawn_to_active`。
3. **worker 自退 rc43 先于 supervisor grace**：`gate_flap_long` 中 off 提交后 worker 自己
   立即 graceful exit 43（stop=0），supervisor 3s stop-grace 只用于“worker 没自退”的场景
   （如 loading_stall 的 still=0 且 game_epoch 已变）。判定脚本已按 `stop + exit43 >= 1` 口径。
4. **size_switch 需 `MGPU_RESTART_ON_LAYOUT=1`**：默认 bench 配置 `=0` 走 in-process resize
   （无 exit42，无 worker 重启）；gate 场景显式置 1 才覆盖生产“切档重排=重启”路径。
5. `loading_stall` 期间 WGC 直通路径没有 `stream/ring starve` 行（out_real_min=30 已证明回落
   1X 呈现）；判定改用 `out_real_min<60` 兜底，不强制 starve 日志。

## 4. 文件索引

- 复现台：`tools/fm_fakefg_win.cpp`（生产 FgGovernor + gate/stall 脚本 + pattern+size UAV 重建）、
  `mgpu_xessmfg/src/runtime/fg_governor_win.cpp`（编译进 fr_harness）；
  `E:\mgpu_trackb_test\bench\build_harness.bat`（加 `fg_governor_win.cpp` + `/I third_party`）。
- 埋点：`src/runtime/host_run_win.cpp`（cold 阶段 / spawn_to_active）、
  `src/runtime/host_pipeline_win.cpp`（starve 时长）、`src/runtime/host_pacing_win.cpp`（1X 时长）、
  `include/mgpu/runtime/host_ctx.h`（`fg1x_t0_ms`）。
- 场景与判定：`tools/perf/win/run_scenarios_win.py`（= `E:\mgpu_trackb_test\bench\perf\run_scenarios_win.py`）、
  `tools/perf/win/verify_fg_gate_harness.py`（= `E:\mgpu_trackb_test\bench\perf\verify_fg_gate_harness.py`）；
  日志 `E:\mgpu_trackb_test\logs\scenarios\{gate_flap_fast,gate_flap_burst,gate_flap_long,menu_burst,loading_stall,size_switch,consumer_kill}\`。
- 运行命令：`python bench\perf\run_scenarios_win.py --only gate_flap_fast,...`；
  单场景重判：`python bench\perf\verify_fg_gate_harness.py --dir logs\scenarios\<tag> --tag <tag>`。
- 文档镜像：本文件与源码同步到 `E:\mgpu_trackb_test\src\`（docs/rewrite、src、include、tools、bench/perf）。


