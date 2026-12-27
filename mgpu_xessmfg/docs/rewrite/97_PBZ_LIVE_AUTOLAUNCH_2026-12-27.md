# 97 PBZ（UE5，Steam appid 4115450）live：producer autolaunch + bound

日期：2026-12-27。目标：把 CP2077 / Wuchang 已验证的 **producer autolaunch + Job 绑定 +
early spare + worker 日志分离** 流程复制到 PBZ 真机（Steam 启动、游戏内 DLSS SR+FG）。

## 1. 环境
- 游戏目录：`F:\steam\steamapps\common\PBZ\platform\steam`（`PBZ.exe`）
- 现网已有 fakerFG 别名：`dxgi.dll` / `nvngx_dlssg.dll` / `fakerFG.dll`（同一份 fakerFG.dll）
- PBZ/UE5 特殊项（沿用 `prod_pbz_inst.bat`）：`MGPU_SL_TAG_LANE=1`、`MGPU_FAKE_SL_PLAYER=1`、
  `MGPU_STRIP_DLSSG=1`、`MGPU_SL_*` 兼容键；consumer 侧（`cons_pbz.bat`）：
  `MGPU_OWN_DEPTH_INV=1`（UE 反向 Z）、`MGPU_OWN_JITTERED_MV=0`（=1 会让 XeFG Execute 返回 -3）、
  `MGPU_OWN_DIAG=1`、`MGPU_FG_LANE=sl`。
- 注：PBZ 由 Steam 启动不继承 launcher env → 生产者配置全部写进 `<PBZ>\mgpu_shim.ini`
  （工具 `pbz_shim_ini.py`）。

## 2. 本轮新增脚本（E:\mgpu_trackb_test\，并同步 bench\perf / src\tools\perf\win / 本地 tools\perf\win）
- `prod_pbz_live.bat`：写 PBZ `mgpu_shim.ini`：
  - PBZ auto 生产者配置（codec/fr_direct/DMA 全开/STREAM_FENCE/SL 兼容）+ `MGPU_LIM_WAIT_PHASE=reflex`
  - 总线/autolaunch：`MGPU_FG_BUS=1`、`MGPU_FG_ON_QUIET_MS=600`、`MGPU_FG_EVIDENCE_TIMEOUT_MS=1500`、
    `MGPU_FG_OFF_GRACE_MS=1500`、`MGPU_FG_STANDBY_TEARDOWN_MS=20000`、
    `MGPU_FG_SUP_AUTOLAUNCH=1`、`MGPU_FG_SUP_LAUNCHER=E:\mgpu_trackb_test\cons_pbz_launch.bat`
  - 日志/跟踪全部指向 `logs\instpbz_live\prod`（`gpu_busy_pbz.csv`/`reflex_sleep.csv`/…）；
    `PROD_NO_LAUNCH=1` 只写 ini（否则 `steam.exe -applaunch 4115450`）。
- `cons_pbz_launch.bat <game_pid>`：游戏内 fakerFG/FgGovernor 拉起的 supervisor launcher：
  - bound 模式：`MGPU_FG_BUS=1`、`MGPU_FG_SUP_BOUND=1`、`MGPU_FG_SUP_EARLY=1`、`MGPU_FG_GAME_PID=<pid>`、
    `MGPU_HOST_SECS=0`；热备 `WARM_STANDBY/HOT_STANDBY=1 delay=1500`、`MGPU_BUS_INPROC_RESET=1`、
    `MGPU_FG_SUP_WORKER_LOG=1`、`MGPU_NO_FOCUS=1`、`MGPU_CONS_NO_KILL=1`；
  - PBZ live consumer env = `pbz_tag_env auto` + `cons_pbz_inst auto`（auto k：START_K=2/WARMUP=2000）
    + stream colour（`protocol=stream, impl=fr_direct, post_present=1`）+ async/stream_exec；
  - 日志目录固定 `logs\instpbz_live\cons`，最后 `call cons_pbz.bat`。
- `cons_pbz.bat`（小改，与 cons_2077 对齐）：`MGPU_CONS_NO_KILL=1` 时不 `taskkill` 其他实例；
  `MGPU_CONS_APPEND=1` 时不删旧日志（默认仍覆盖）。
- `start_pbz_live.bat [game]`：只写 ini（可选 `game` 走 Steam 拉起）；提示直接 Steam 启动 PBZ 即可。
- `stop_pbz_live.bat`：清理残留 `mgpu_vrr_host.exe`。

## 3. 部署（2026-12-27）
- 最新二进制已部署到 `bin\` 与 PBZ 目录（旧文件备份 `logs\instpbz_deploy_backup\`）：
  - `xess_mfg_producer.dll = 79d1443732aa1037a3849af6bb9348da`
  - `fakerFG.dll / dxgi.dll / nvngx_dlssg.dll = 9ba822202c402db9c5990818ef4b299f`
  - `bin\mgpu_vrr_host.exe = c01067bed2a458d0277d17fee37b31ec`
  - `shaders\*.cso` 共 52 个（含 `mv_to_rg16.cso` / `mv4_to_rg16.cso`）
  - `fr_codec.hlsl = 6e5ce38f1674b4e34eec1c431e7ada8c`（由 `bench\fr_codec.hlsl` 更新），`fr_codec.cfg=1`
- PBZ preflight（`inst_2077_report.py preflight logs\instpbz_live --game-dir F:\...\steam --game-exe PBZ.exe`）：
  **RESULT: OK**（21 CSO + producer/host/fakerFG 别名/代码 HLSL 全部一致）。

## 4. ini 已写入（`start_pbz_live.bat` 无 game 参数）
见 `logs\instpbz_live\prod\mgpu_shim_effective.ini`：PBZ 生产者键 + 总线/autolaunch 键齐全，
`MGPU_FG_SUP_LAUNCHER=E:\mgpu_trackb_test\cons_pbz_launch.bat`。

## 5. 真机操作（下一步）
1. 直接 **从 Steam 启动 PBZ**（不需要运行任何 consumer 脚本）；
2. 加载存档进入游戏，设置 **DLSS Super Resolution ON + DLSS Frame Generation ON**，保持窗口在前台
   （UE 在失焦时会 `SetOptions(eOff)`；本流程靠游戏内 SetOptions 驱动 gate）；
3. 正常游玩 30–60 秒（可含移动场景）；
4. 用游戏内菜单/按钮正常退出（或 Alt+F4，Job 会兜底回收）。

## 6. 分析入口（退出后）
- `logs\instpbz_live\prod\fakerFG.log`（若未落到 prod 则在 PBZ 游戏目录 `fakerFG.log`）：
  `fg_governor: init (pid=…)` / `autolaunch consumer supervisor game_pid=… job=1`
- `logs\instpbz_live\cons\gamepbz_consumer.log`（supervisor）：`bound=1 game_pid=…`、early spare、
  `standby reuse`、`ACTIVE`、`present ready`
- `logs\instpbz_live\cons\worker_*.log`：`[own] set_k`、`k_ceil_*`（events_consumer.csv）、`[perf] 10s`、
  `pair2`/`marker`、`exec stats`、`4X-VERDICT`、`[fg-data]`
- 退出后 `tasklist` 应无 `mgpu_vrr_host.exe` / `PBZ.exe` 残留。

## 7. 备注
- PBZ 的 SL DLSS-G SetOptions 走 `MGPU_FAKE_SL_PLAYER=1`（`fake_set_options` → `set_game_fg` →
  `fg_governor_set_options`），因此 gate 由游戏内 FG 开关驱动；autolaunch 在 `fg_governor_init`
  （fakerFG 作为 dxgi proxy 安装钩子时）触发，不依赖 SL 评估。
- 若 PBZ 失焦导致 gate 关：把 PBZ 窗口点回前台即可（不用重启 consumer）。
- 旧的 `run_pbz_inst.bat` / `run_pbz_mvdppdma.bat`（外部 consumer，手动按键启动）仍可用，
  但会 `taskkill mgpu_vrr_host` 并重写 ini（不含 live/autolaunch 键）；测 live 前请勿混用。

## 8. 首轮真机结果与「k 偏高一档」修复（2026-12-27，日志 `logs\instpbz_live_kfix_20261227_2041`）

### 8.1 流程/画质（全部通过）
- autolaunch 正常：`fg_governor: autolaunch consumer supervisor game_pid=15456 launcher=...cons_pbz_launch.bat job=1`；
  supervisor `bound=1 early_spare=1`；early spare(476) 复用 → ACTIVE → present ready；之后 hot spare(25916) 就绪。
- 插值/配对：`pair2 strict` 140/140 100%、`pair marker` 140/140 100%、`exec stats ok=fail=0`（末 3840/3840）、
  `4X-VERDICT`：TRUE-4X ×9、STATIC-PAIR ×4、NOT-4X ×1（低运动边缘，`m_01=0.4 m_r2=6.3`，非退化，degen=0）。
- 数据有效性：仅菜单/暂停期 `colour_only` hold（最长 237 帧/6.08s，`recovered -> prev invalid+cut(2)+self-pair`）；
  `data_invalid=0 exec_fail=0 camera_fb=0`；退出无残留。
- 稳态：`in=30.0 out_meas=120.0 k=4`（111/140 个 rate 窗），`present=33.1ms`、rpp=1.00。

### 8.2 k 偏高一档（确认）
- 用户观感「k 偏高一高」：其实 game CPU/GPU 有富余：`gpu_busy_pbz.csv` busy p50≈18–19ms、p90≈19–21ms；
  在 k=3 期间生产者侧 `wall_p50=25.1ms`（≈39.9fps），3×40=120 在带内；k=4 时 limiter 把输入钉在 tick 33.3ms（30fps）。
- 但 XeFG Execute 实测（RX 6750 GRE @4K）：k=4 ≈27–31ms、k=5 ≈32.6ms（per-batch 环），**并不随 interp 数线性缩小**；
  k=3 时若 exec=27.11ms > 25%预算 25.86ms → `[host] cap: ... (C=120 k=3 INFEASIBLE)`，out≈92/s，被 margin 抬回 k=4 是合理的。
- **真正的 bug 在后面**：执行变轻后 XeFG exec 降到 **17.18ms**（7375.9s 起，k=3 已可行：17.18 ≤ 0.97×25.86），
  但 k 仍卡在 4 长达 ~64s——因为容量表 `cons_[3]` 还保留着早期 k=3 尝试时写下的 8–9 笔 27.11ms 样本（p90=27.11 > 25.08）
  → `ConsProven(3)=false` 永久成立；旧实现 `cons_[k]` 只按条数（64）滚动，某档不再运行时旧样本永不过期。
- 次要问题：per-batch exec 环（gqe）有 1 批滞后，跨档瞬间样本可能属于上一档（易把 k=4 的 exec 记进 k=3）。

### 8.3 修复（不涉及 PT 特判，通用 k 逻辑）
- `k_ceiling.h`
  - 容量表样本带时间戳：`Cons { v[], t[] }`；`Feed()` 写 `t=head=now`；`Update()` 记录 `nowMs_`；
  - `Config.cons_max_age_ms`（默认 **15000ms**，0=不过期=旧行为；env `MGPU_K_CEIL_CONS_AGE_MS`）；
    `ConsP90()/ConsSamples()` 只统计未过期样本；过期后 `ConsProven` 回退到
    “按当前档线性估算”，exec 变低即可降档。
- `own_presenter_win.cpp/.h`：gqe 环每槽记录该批 Execute 的 k（`gqeSlotK`→`gqeLastK`），
  新增 `own_presenter_exec_k()`；`gqe_poll()` 同步 `gqExecMs=gqeLastMs`（`[own] gpu: exec` 日志值不再 10s 才变）。
- `host_present_win.cpp`：`exec_k` 与 `in.kApplied` 不匹配时 `in.execMs=0`（不写入容量表）；
  读取 `MGPU_K_CEIL_CONS_AGE_MS`。
  - **exec 采样周期**：选择器用的 exec 本来就是 per-batch（gqe 环，K_CEILING=1 时自动开启），
    加 k 标签后切到 k=3 后 **1 批（~25ms）** 即拿到 k=3 真值（快于 60 批）；4X diag 仍保持 251 批节流（避免 bench 150 帧锁相）。
- 单测：新增 **T40**（k=3 被 margin 抬 4 → exec 降 17.0 → 前 10s 仍 4 → 过 15s 老化后降回 3；
  对照组 `cons_max_age_ms=0` 仍卡 4）。`test_k_ceiling` **144 passed / 0 failed**。
- 构建/部署：`bin\mgpu_vrr_host.exe = d501b1d9d2576d5cf95e67e12ea46bdd`（bin / 2077 一致）；
  PBZ 与 2077 preflight 均 **RESULT: OK**；其它 DLL 未改。

### 8.4 复测预期
- PBZ 稳态：exec 较低（~17–20ms）时 k 会从 4 降到 3（`in≈40 out=120`），若场景变重 exec 回到 27ms 再由 margin 正常抬回 4；
- 跨档瞬间 exec 不匹配不再污染容量表；`[own] gpu: exec` 日志值每个 diag 打印都是当前值（不再恒定 10s）。

## 9. 第二轮真机（修复后）：k 恢复正常（可稳定 k=3）

日志归档：`logs\instpbz_live_kfix_ok_20261227_2053`（20:53 结束，worker 26116，单会话、无 pause/teardown、无残留）。

### 9.1 流程/画质
- autolaunch/bound/early spare 复用/ACTIVE/present ready 正常；hot spare 就绪；无崩溃。
- `pair2` 156/156 100%、`marker` 156/156 100%、`exec stats ok=fail=0`（末 5520/5520）；
  `4X-VERDICT`：TRUE-4X×2、TRUE-5X×1、STATIC-PAIR×2、SKIP-K×14（k=3/6，按设计跳过）；
  `[fg-data]` 0 事件（无 hold/recover）；`stream starve` 1 次（末尾场景切换/退出阶段）。

### 9.2 k 行为（修复生效）
- 稳态按负载正确选档：`k==ceil(116/in)` 的 rate 窗 **142/155**；`k>need` **0** 窗；13 个 `k<need` 均为切换过渡窗
  （out 实测仍 120，如 k=3/in=37 out=120.1）。
- **k=3 稳定成立**：k=3 共 100 个 rate 窗（其中 86 窗 in≈40），`out_meas p50=120.0 / p10=119.2`；
  连续 10 个 `[perf] 10s` 窗口 `k=3 in=40.0 out=120.0 present=24.7–25.0ms`；
  `cap: HeldAtC Hold ... k_need=3 .. in=40.0 | nat=38.8 work=25.8`、`band=[2,2] k=3`。
- 其他档：k=4（work p50 32.6ms / in 30）、k=5（work 41.3 / in 24）、k=6（work 41 / in 20.9，短暂）。
- 18 次 set_k 全部为 up(warmjump/slipfast/slip/under) 与 down，**无 undo / 无 verify 失败 / 无卡档**。

### 9.3 exec 遥测异常（环境性，已隔离）
- per-batch exec 呈平台值：25.32（起始）→21.14（37.5s）→12.39（46.5s）→17.13（10.6s）→27.45（18.7s，末尾重负载/加载段）；
  平台与 k 无关（如 12.39 同时见于 k=3/4，27.45 见于 k=4/6）。
- 高 exec 段伴随：`work` 33→41→49ms、`nat=0`、`in` 30→25→21→16、`[host] stream starve`、
  `dxgi: present took 0ms (gap 110ms) slow_n=22`、`[wd] main loop stuck` → 与"着色器编译/加载 CPU 饱和"特征一致，
  属遥测异常（Execute timestamp 区间被 CPU 提交停顿拉长），不是 XeFG 真实按档耗时。
- 由于上一轮加了 **k 标签过滤 + 容量表 15s 老化**，异常值不再永久污染：
  27.45 段内 k 仍能 4→3 down、6→5 down；全轮无 k 卡在预期高一档的现象（上一轮同场景卡 k=4 约 64s）。
- 结论：exec 异常属环境性，无需改其采集；现有清理策略（k 标签 + 老化）足够。
