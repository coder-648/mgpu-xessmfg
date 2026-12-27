# 延迟 / 传输 / 自适应 k 本轮收口（2026-12-24 ~ 12-25）＋ PBZ 真机交接

> 配套：`77_PROGRESS_HANDOFF_2026-12-23.md` §2.13~§2.22（每一步的数据与推导）、`73_CODEC_BENCH_FAST_ITER.md`（编解码/传输迭代）、`74_ROUND_HANDOFF_DUALGPU_LATENCY_AND_NEXT.md`（上一轮定版）。

## 0. 一句话结论

**定版配置 = `run_2077_mvdppdma.bat auto`**：DMA 全开（`MGPU_COLOUR_DMA=1 / COLOUR_PACKED=1 / MVDP_DMA=1`）＋ V29 按流单独 fence
（`MGPU_STREAM_FENCE` 默认开）＋ 自适应 k（V25 带内容忍/指数退避/`PROD_SAFETY=1.10`）。
**无 producer 相位 PLL（`MGPU_LIM_PHASE` 不设）、无 chain-trim（V31c 后默认 0）**。
实测 **`real_at_present` p50 ≈ 72ms（稳态 73–78）**，`out_meas` 稳态 120.0、k 稳 4，`pair2 100%`、`fail_dma 0`。
接受 72ms 作为当前基线；把延迟再压下去的前提（见 §3）在 V29 之后不再成立。

## 1. 本轮做完的事（按版本）

| 版本 | 内容 | 结论 |
|---|---|---|
| **V24** | `k_ceiling.h`：VRR 带内容忍（短窗 `under_short_frac=0.05`、`slip_needs_out_below_band`、`verify_miss_frac 0.015→0.03`） | k 3↔4 的带内回退 4→0 |
| **V25** | `band_gate_short`/`under_short_deep_frac`、`NoteDownFail` 指数退避（15/30/60/120/300s）、`down_short_ms=5000`、`MGPU_K_CEIL_PROD_SAFETY=1.10` | `out<115` 秒 11→3；k 稳 4；单测 137 passed |
| **V29** | 协议 v8：`XmFrameShared.data_fence` + `data_fence_of()`；槽 fence 只在编码完成 signal（`published`），DMA 完成后抬到 `data_fence`；consumer 在 GPU 上 `Wait(data_fence)` | `pub_age` 28.7→21.7（−7.0，DMA 移出 Δfence）；`real p90 85.7→78.1`；**采纳** |
| **V30** | consumer one-shot chain-trim（`MGPU_OWN_CHAIN_TRIM`）；tearing launcher（`run_2077_auto_tear.bat`）；producer 3 队列并行（`MGPU_SPLIT_3Q`） | trim 无净收益（§2）；tearing 未跑；3Q 复现台 wall 1.11 vs 单 list 0.89 → **默认关** |
| **V31 / V31b** | producer 相位 PLL（`MGPU_LIM_PHASE=1`）重启用；fence 探针改等 `data_fence`；reflex 改绝对边界目标 + `hi=tick−0.8` + 不可行跳过 | 两轮真机 79.6 / 81.2（都差于基线）→ **判定不可行，默认关**（§3） |
| **V31c** | `MGPU_OWN_CHAIN_TRIM` 默认 0；`MGPU_LIM_PHASE` 默认 0 | 回到 72ms 基线 |

## 2. 延迟专题关键数据（同机、4K 原生 + DLSS-FG + 自动 k，p50）

| 配置 | `real_at_present` | `pub_age` | `wgc_cap` | `enc wall` | render `prod` | k / `out_meas` | 结论 |
|---|---|---|---|---|---|---|---|
| `auto` 旧（DMA 全开，无 split fence） | 74.9（p90 85.7） | 28.7 | 32.8 | 0.93 | 1.1 | k4 稳 / 119.8 | 基线 |
| `auto_ll`（MAXLAT 2 / BUFS 4） | 79.7 | 29.4 | 32.8 | 0.93 | 1.1 | k4 / 118.2 | ✗ 更差（等待从 floor 挪到 waitable） |
| `auto_nd`（DMA 关，整槽 31.9MiB 拷） | 71.0 | 26.8 | 29.2 | 6.6–7.8 | 7.1–7.6 | 27–30s 被顶到 5 | ✗ 吃渲染卡预算 |
| `auto_cdma`（仅 colour DMA，单 list） | 74.5（p90 80.2） | 23.5 | 26.2 | 2.59 | 2.7 | k4 稳 / 119.8 | pub_age/尾分位更好，p50 持平 |
| **`auto` + V29 split fence** | **74.5（p90 78.1）** | **21.7** | 25.7 | **0.92** | 1.1 | k4 稳 / 119.9 | ✔ 定版 |
| `auto` + trim=1（V30） | 72.1 | 21.8 | 25.5 | 0.92 | 1.1 | k4 / 119.3 | 与下者相同 → 无收益 |
| `auto_notrim`（trim=0，同二进制） | **72.2**（p90 76.1） | 21.9 | 25.5 | 0.93 | 1.1 | k4 / 119.5 | ✔ 定版实测 |
| `auto_pll` V31（modulo PLL） | 79.6（p90 85.4） | — | 25.7 | — | — | 4↔3/5 | ✗ lead 贴 wrap 点饱和打摆 |
| `auto_pll` V31b（绝对目标） | 81.2（p90 111.3） | — | 25.2 | — | — | 4→5→6，`in min 19.2` | ✗ nstep 恒 2 → 丢节拍 |

**延迟账本（定版 `auto`）**：输入采样量化 ~15 → 游戏 `SimStart→Present` 20.2 → 游戏 GPU 尾 20.5 → 编码 0.92 → DMA ~7（data_fence）
→ col dec 1.3 → XeFG 首帧 2.9 → 批内 (k−1)×8.33 = 25 → present/pacing ~1 → 上屏 8–17ms；
合计 **输入→光子 ~118–127ms**，其中「我们的数据面（编码+传输+解码）≈ 9ms」。

**trim 为什么无效**：一次性少呈 1 张插值帧只把 120Hz 链提前 8.33ms，前期实测 68.0→63.8（−4.2ms），但 producer 输入网格与面板 vblank
存在 ~0.1–0.14ms/s 慢漂，~1 分钟滑一格回 76–78；两轮整段 p50 完全相同（72.1 vs 72.2）。

## 3. PLL 为什么不可行（留给后来人）

PLL 要求一个 tick 内完成「唤醒→发布→数据就绪→余量」：

```
off(wake→publish ≈3.5ms) + Δdata(publish→data_fence ≈28.5ms) + margin(3ms) ≈ 35ms  >  tick 33.3ms
```

- Δdata = 游戏 GPU 尾 ~20.5 + 编码 0.9 + **DMA ~7**（V29 把 DMA 移到 `data_fence`，探针如实测到 25–31ms；旧 P1.2 能跑 66.2ms
  是因为当时 Δfence 22.9ms → 29.4 < 33.3 ✓）；
- modulo 相位检测（`lobs=(pres−pub) mod tick`, `err=wrap(lobs−lead, ±tick/2)`）在 `lead≈tick` 时目标贴到 wrap 跳变沿
  （`lead−tick/2`）→ `delta` 饱和 ±2500、`lobs` 0–27ms 游走 → 每 ~1s 滑一格（real 79.6）；
- 绝对边界目标（`B=presented_qpc+n·tick`）则 `nstep` 恒 2 → 目标唤醒时刻落在「现在之前」→ 推迟一整拍 → `in` 掉到 19 → k 被顶到 6（real 81.2）；
- 将来若再试：先让 `off+Δdata+margin < tick`（`auto_cdma` Δdata≈27、`auto_cd` ≈26，或 `MGPU_LIM_PHASE_MARGIN_US=1000~1200`），
  再用 `MGPU_LIM_PHASE=1` + V31b 绝对目标版（`nstep` 应恒 1、`target_d` 稳定）。

## 4. 当前部署状态（E:\mgpu_trackb_test）

- **producer** `24ae1870af3b7a9e13a2cc45fcaebbcc`（`build\Release` = `bin\` = CP2077 `bin\x64\` 一致）
- **host** `9c2da2f400cea3b7fa0deeb147577ea6`（`build\Release` = `bin\`）；旧版备份在 `logs\inst2077_deploy_backup\`
- 源码与单测已与 `src\` 镜像一致（`include/**`、`src/**`、`tests\test_k_ceiling.cpp` md5 全同）；文档同步 `src\docs\rewrite\`
- 单测 `tests/test_k_ceiling.cpp`（本机 g++）：**137 passed / 0 failed**（覆盖 V24/V25 的 T17/T26/T34/T35/T36）

### 脚本（E:\mgpu_trackb_test）

| 脚本 | tag | 用途 |
|---|---|---|
| **`run_2077_mvdppdma.bat auto 1200`** | `auto` | **推荐/定版**：DMA 全开 + V29 split fence + 自适应 k |
| `run_2077_auto_notrim.bat` | `auto_notrim` | 同定版、显式 `CHAIN_TRIM=0`（72.2ms 基线复现） |
| `run_2077_auto_pll.bat` | `auto_pll` | V31b PLL A/B（已知不可行） |
| `run_2077_auto_tear.bat` | `auto_tear` | ALLOW_TEARING + `PRESENT_SYNC=0` + MAXLAT1/BUFS3（**未跑**） |
| `run_2077_auto_cd.bat` / `_cdma.bat` / `_nd.bat` | `auto_cd/cdma/nd` | 传输路径 A/B 留档 |
| `run_2077_mvdppdma.bat k3\|k2\|fr\|m3` | 固定 k / 固定 4 | 固定档对比 |

**坑（都踩过）**：`run_2077_inst.bat` 只负责流程，**DMA/colour env 只在 launcher 里设**（漏设会静默退回 no-DMA 的
staging+整槽拷贝：enc col 5.3ms / prod 7.4ms / k 被顶高）；`alt-tab` 切出会造成一次 hitch → `slipfast` 把 k 抬一档且短时间内回不来；
bat 里不要写中文 `rem`（chcp 65001 下会按字节错位）。

**运行期开关**：`MGPU_STREAM_FENCE=0`（回旧 fence 语义）、`MGPU_SPLIT_3Q=1`（三队列并行）、`MGPU_OWN_CHAIN_TRIM=0..3`、
`MGPU_LIM_PHASE=1` + `MGPU_LIM_PHASE_MARGIN_US`、`MGPU_K_CEIL_PROD_SAFETY`、`MGPU_K_CEIL_BAND_GATE=0`、
`MGPU_K_CEIL_UNDER_SHORT`、`MGPU_K_CEIL_SLIP_BAND=0`、`MGPU_K_CEIL_DOWN_SHORT_MS=0`、`MGPU_PF_DEPTH`、
`MGPU_OWN_MAXLAT`、`MGPU_HOST_BUFFERS`、`MGPU_TX_Q_PRIO=0`。

## 5. 下一步：PBZ 真机测试（新对话）

**目标**：验证同一套定版链路在 PBZ 上的延迟 / k 自适应 / 传输稳定性。

**现有素材**
- 数据集：`E:\mgpu_dataset\pbz_slraw_20261221_052643`（PBZ SL raw 帧，离线重放用）
- 复现台入口：`G:\Python\Python310\python.exe bench\perf\run_pbz_replay_win.py --data E:\mgpu_dataset\pbz_slraw_20261221_052643
  --raw-sl 0 --tag <tag> --duration 14 --hz 30 --fg-k 0 --extra MGPU_COLOUR_DMA=1 --extra MGPU_MVDP_DMA=1
  --extra MGPU_COLOUR_PACKED=1 --extra MGPU_K_CEILING=1`
  （日志落 `logs\pbz_replay\<tag>\`：`prod_console.log` / `xess_mfg_producer.log` / `harness_consumer.log` / `host_metrics.jsonl`）。
  本轮每次改动的冒烟：`v29_smoke`、`v30_smoke`/`v30b_smoke`、`v31_pll_smoke`、`v31b_smoke`（均 pair2 100%、无 fail）。
- 真机脚本骨架：以 `run_2077_inst.bat` / `cons_2077_inst.bat` / `prod_2077_inst.bat` / `run_2077_mvdppdma.bat` 为模板改游戏路径与 tag
  （PBZ 的 exe/目录、shim ini、日志 tag）；**一定要沿用 launcher 里的 DMA/colour env 块**。

**建议顺序**
1. 离线重放（上面那条命令，不带 `MGPU_LIM_PHASE`）：确认 `[split] enc`≈0.9ms、`pair2 100%`、`TRUE-4X`、`out_meas` 120；
2. 真机 1：`auto` 等价配置（DMA 全开 + split fence + `MGPU_K_CEILING=1`、`START_K=2`），120–180s；
3. 看：`[lat] real_at_present / wgc_cap`、`[split] enc wall/bytes`、`pub_age`、`out_meas`、`events_consumer.csv` 的
   `k_ceil_request`（trigger/out）、`fail_dma / pair2 / pf`、`gpu_busy`；
4. 若 PBZ 的 Δdata（publish→data_fence）明显更小（可从 `pub_age`+DMA 或 `[lim-phase]` 的 `fp50` 看），可再评估
   `MGPU_LIM_PHASE=1`（条件 `off+Δdata+margin < tick`，见 §3）；否则保持无 PLL；
5. 记录模板：直接复用 §2 的表（配置 / real / pub_age / wgc_cap / enc wall / prod / k / out）。

## 6. 本轮新增：PBZ 真机 inst 脚本（与 2077 定版对齐）

> 位置：`E:\mgpu_trackb_test\`（仓库同源：`mgpu_xessmfg\tools\perf\win\`）。
> 关键点：**PBZ 必须由 Steam 启动（appid 4115450），launcher 的 env 到不了游戏进程**，
> 所以 producer 侧所有 `MGPU_*` 由 `prod_pbz_inst.bat` 合并写入
> `F:\steam\steamapps\common\PBZ\platform\steam\mgpu_shim.ini`（shim/producer：env > ini > 默认），
> consumer（`mgpu_vrr_host.exe`）由 bat 直接启动，env 正常生效。

| 脚本 | 作用 |
|---|---|
| `deploy_pbz_inst.bat` | 部署 build\Release\{xess_mfg_producer.dll, mgpu_vrr_host.exe, fakerFG.dll} → bin\ / PBZ 目录（dxgi/nvngx_dlssg/fakerFG 同一份）、bin\shaders\*.cso → PBZ\shaders\、fr_codec.cfg=1；备份在 logs\instpbz_deploy_backup |
| `pbz_shim_ini.py` | 安全 set/del/show ini 里的 MGPU_* key（保留注释与顺序，先备份 mgpu_shim_before.ini） |
| `pbz_tag_env.bat` | tag → DMA env 单一来源（auto 族=dma 全开；auto_nd/cd/cdma 同 2077 A/B；外部 env 优先） |
| `prod_pbz_inst.bat [tag]` | 写 ini（PBZ/UE5 compat、DMA、per-run log/trace 路径、GPU probe CSV、`MGPU_STREAM_FENCE=1`；删旧 `MGPU_LIM_PHASE`，仅 auto_pll 写 1）→ `steam.exe -applaunch 4115450`；`PROD_NO_LAUNCH=1` 只写 ini 不启动 |
| `cons_pbz.bat` | 消费者本体（对齐 cons_2077.bat + PBZ 默认：GAME_EXE=PBZ.exe / FG_LANE=sl / DEPTH_INV=1 / JITTERED_MV=0 / DIAG） |
| `cons_pbz_inst.bat [tag] [secs]` | 消费者 env（与 cons_2077_inst.bat 同分支：auto/k2/k3/fr/m3/auto_ll/ll1/nd/cd/cdma/notrim/pll/tear）+ 自动起 focus_pbz.ps1 抢回前台 |
| `run_pbz_inst.bat [tag] [secs]` | 流程：preflight（`inst_2077_report.py preflight --game-exe PBZ.exe`，额外校验 dxgi/nvngx_dlssg/fakerFG 与 build fakerFG 同 md5）→ prod → 暂停等进游戏 → cons → summary（`--cons-log gamepbz_consumer.log`） |
| `run_pbz_mvdppdma.bat [tag] [secs]` | **主入口**，默认 `auto 120`；默认关 WGC/Flip/Pacing trace（同 2077 定版）= 2077 `run_2077_mvdppdma.bat auto` 的 PBZ 等价 |
| `prod_pbz.bat [tag]` | 旧手动入口改为薄包装 → `prod_pbz_inst.bat`（原直接 start PBZ.exe 在 Steam 版不可用） |

补充：`inst_2077_report.py` 增加 `--game-exe`（默认 Cyberpunk2077.exe）与 `--cons-log`（默认 game2077_consumer.log），2077 用法不变；另修了 `cons_2077.bat` 里 `echo ... -> ...` 被 cmd 当重定向上报 Access denied 的旧坑（改 `-^>`）。

跑法：`deploy_pbz_inst.bat`（关着游戏）→ 双击 `run_pbz_mvdppdma.bat`（默认 auto 120）→ 等 Steam 起 PBZ → 载档 + DLSS SR ON + DLSS FG ON 停 10s → 回窗口按任意键 → 自动抢前台跑 consumer → summary。

> 2026-12-25 首轮真机踩坑：`focus_pbz.ps1` 原为 UTF-8(无 BOM)+LF，Windows PowerShell 5.1 按 ANSI 解析报 ParserError
> 直接退出 → 按任意键后 PBZ 失焦，UE 立刻 `SetOptions(eOff)` → FgGovernor `game_fg=0` → consumer 永远停在
> `[supervisor] wait ... game_fg=0`（producer 日志 `fg gate: enabled=1` 0.5s 后 `enabled=0`、`no consumer`）。
> 已改为 **ASCII+CRLF** 并用伪 `PBZ.exe`（mstsc 改名）验证能抢前台写 `focus_pbz.log`；`cons_pbz_inst.bat` 的
> focus `-Total` 改为 `SECS+15`；`run_pbz_inst.bat` 提示里加了手动点回 PBZ 的兜底说明。

### 2026-12-25 首轮真机结果 + 启动异常根因与修复

- 首轮真机（`instpbz_auto`）：稳态 105s 正常——out 119–120、k 3↔4、pair2 100%、enc wall 0.54ms、pub_age ~16ms、
  `real_at_present` p50 ~50–58ms；`summary.txt` 已补生成（用户 Ctrl-C 前 consumer 停在 supervisor wait）。
- **启动异常（约 19s 才稳定，00:16:11→00:16:30）**：PBZ/UE 窗口失焦即 `slDLSSGSetOptions(eOff)` → FgGovernor
  `game_fg=0` → supervisor 250ms 内杀 worker（exit 43）→ 下次 FG on 重新拉起全新 worker（XeFG model/shader port
  + swapchain + layout ≈ 2–4s）。本轮连拉 5 个 worker（epoch 10/12/14/16/18）：
  1) 旧 `focus_pbz.ps1` 每 500ms 无条件 ShowWindow/BringWindowToTop/SetForegroundWindow+ALT（即使已在前台）→
     前台 Idle/PBZ 抖动 → epoch10 FG on 0.97s 就被 eOff；
  2) epoch12（13.4s）：worker 主循环阻塞在 `pf_q.take()`（`[wd] main loop stuck 1500ms stage=pacing`、
     `stream starve`），主循环不再刷新 `hb_consumer_ms` → producer  `prod: no consumer (hb 2703ms)` 停止发布 →
     **互等死锁**（直到 00:16:25 失焦到 explorer 触发 eOff 才杀掉 worker）；
  3) 00:16:27–30 焦点反复 Idle/PBZ（旧脚本每 500ms 抢回）→ 3 次 eOff/eOn，worker 14/16 没来得及 init 就死。
- **修复**：
  - `focus_pbz.ps1`：仅当 PBZ 不在前台时才抢前台（去掉无条件的 ALT/Show/SetForegroundWindow 每拍调用），
    避免自造焦点抖动；仍 ASCII+CRLF。
  - host 新增独立心跳线程 `host_hb_keepalive_start/stop`（`host_common_win.cpp`，RAII 在 `host_run` 任何
    return 路径 join）：主循环阻塞时也每 100ms 刷新 `hb_consumer_ms`，消除「等第一帧 ↔ hb 过期停发」死锁；
    优雅退出写 dead mark(hb=1) 前先 stop。重建 `mgpu_vrr_host.exe`（build=bin md5 `0dfa8d4649f8581bd04287ef029d05ed`，
    旧版 `bin\mgpu_vrr_host.exe.bak_hbka`），源码已同步 `src\` 镜像，preflight OK。

### 2026-12-25 第二轮（新 host 心跳线程）回归与回滚

- 现象：实测 00:26:03–00:27:20 一直进不了稳态 FG；consumer 14 次 `spawn worker`（epoch 4..34）**无一 ACTIVE**；
  focus 稳定（`focus_pbz.log` 00:26:03→00:27:03 一直 PBZ），排除焦点；game `present gap` 280–610ms、
  `fg_governor: FG off (no FG evidence)` / `SetOptions(eOff)` 反复出现；worker 多为 `epoch N invalidated during init /
  FG off while waiting slots -> exit 43`，epoch8 等 `xm producer not ready` 30s → rc=9。
- 根因（新 host 心跳线程改变时序，暴露 producer 侧已存在的竞态）：worker 在 HELLO 后立刻 publish plan；
  producer 有时先 `tx: relayout requested` 应用 plan，15ms 后才处理 `xm: new worker epoch/session -> per-epoch reset
  (defer layout reset)` 把 transport 拆掉；由于 plan 已 ack，之后不再触发 relayout → 生产者持续
  `prod: no consumer transport plan -> idle`，worker 等不到 slots（30s 超时 rc=9）；期间 FG on/off 又不断使
  worker 在 init 中被 epoch 失效杀掉，形成死循环。
- 处理：**回滚 host 心跳线程改动**，`bin/mgpu_vrr_host.exe` 与 `build/Release/mgpu_vrr_host.exe` 恢复为
  `9c2da2f400cea3b7fa0deeb147577ea6`（上一轮稳态验证过的版本）；4 个源文件已精确还原并同步 `src\`（md5 与改前一致）；
  `focus_pbz.ps1` 的非侵入式修复保留。preflight OK。
- 遗留（下一步若要根治启动慢）：producer 应在 per-epoch reset 之后保证 plan 重新应用/relayout（或让 epoch sync
  先于 plan apply），并把 consumer 心跳与主循环解耦但不要改变 plan 时序。

### 2026-12-25 第三轮（回滚 host 后）结果与启动优化

- 结果：进入稳态（epoch6 ACTIVE + `overlay shown`），稳态约 20s：out 119–120、k 4→3、
  `real_at_present` 稳态 ~45–51ms（首拍 k=4 时 102ms）、`enc wall 0.54ms`、`pub_age ~14ms`、pair2 100%；
  `summary.txt` 已补生成。
- 启动仍有一次浪费：按任意键瞬间 PBZ 失焦，但 supervisor 在 UE 处理失焦前看到旧的 `game_fg=1`，
  先 spawn 了 worker epoch4；约 1s 后 UE `SetOptions(eOff)`（`fg gate enabled 1→0→1`，仅 0.14s）把 epoch4 杀掉，
  随后 focus 抢回前台、epoch6 才成功（worker4 的 init ~2s 白做 → 体感“卡几次”）。
- 优化（脚本层，无需重编）：`focus_pbz.ps1` 改用 `AttachThreadInput + SetForegroundWindow`（不再注入 ALT
  键，仅最小化时 ShowWindow）；`cons_pbz_inst.bat` 先启动 focus（`-Delay 0.2`）并 `timeout 2s` 等 UE 完成
  eOff→eOn→600ms quiet 后再起 consumer，避免在旧 FG-on 边上 spawn 废 worker。

### 2026-12-25 第四轮：AttachThreadInput 抢前台导致 UE 长期“半激活”抖动 → 换回 ALT-tap

- 现象（00:37:21–00:37:45）：按任意键后 focus 脚本把 `GetForegroundWindow` 设成 PBZ（focus log 只有一行 00:37:21 PBZ），
  但 consumer 连拉 7 个 worker（epoch 4..14，全部在 XeFG init `props:` 阶段被 `game_fg=0` 杀掉），
  每次 `producer_ready_epoch=E` 后 ~40ms 出现 `fg gate disable`→`enable`（UE `SetOptions(eOff)/(eOn)`），
  worker 反复重启；用户点了几下 PBZ 窗口（真正激活）后 eOff 停止，worker16 ACTIVE + overlay shown 跑通。
- 根因：新 `focus_pbz.ps1` 用 `AttachThreadInput + SetForegroundWindow` 只改了前台句柄，**没有给 UE 真正的
  `WM_ACTIVATEAPP` 激活**；游戏处于“半失活”状态反复开关 DLSS-G（每次 ~2.2s 周期，恰好打断 worker init）；
  鼠标点击游戏窗口才完成真正激活。
- 修复：`focus_pbz.ps1` 换回 **ALT-tap + BringWindowToTop + SetForegroundWindow**（仅当前台进程名 != PBZ 时才动作），
  并记录 `was=<原前台进程>` 以暴露瞬时失焦；保留 `cons_pbz_inst.bat` 的 `-Delay 0.2` + `timeout 2s` 等待
  （确保激活/quiet 完成后才起 consumer，避免旧 FG-on 边上的废 worker）。伪 PBZ 测试通过，两侧 md5 一致。

### 2026-12-25 第五轮：定位并修复启动死循环根因（host_init_window 的 SetWindowPos 激活隐藏窗）

- 现象（00:47:01–00:48:13）：consumer 连拉 15+ 个 worker 无一 ACTIVE；focus 日志每 ~2s 出现
  `was=mgpu_vrr_host`（前台被我们自己的进程抢走）；用户点击窗口也无效。
- **代码根因**：`src/runtime/host_init_win.cpp::host_init_window()` 的 normal_win 分支
  1) `CreateWindowExW(WS_EX_TOOLWINDOW, ..., WS_OVERLAPPEDWINDOW, ...)` 创建隐藏窗时没带 `WS_EX_NOACTIVATE`；
  2) 随后 `SetWindowPos(h.win, nullptr, ..., SWP_NOZORDER | SWP_NOMOVE)` **漏了 `SWP_NOACTIVATE`**
     （dw/dh 修正帧尺寸时会执行）。按 Win32 语义无 `SWP_NOACTIVATE` 的 SetWindowPos 会激活窗口 →
     隐藏的 h.win 变成前台窗（进程 mgpu_vrr_host）→ 游戏失活 → UE `slDLSSGSetOptions(eOff)` →
     FgGovernor `game_fg=0` → supervisor 258ms 内杀 worker → 下一个 worker 建窗再次激活 → 无限重启。
     前几轮偶发/间歇的 worker 在 init 中被杀也是同一 bug（当时 focus 日志没有 was= 字段）。
- 修复：normal_win 创建带 `WS_EX_TOOLWINDOW | WS_EX_NOACTIVATE`；该 SetWindowPos 加 `SWP_NOACTIVATE`；
  审计其余 SetWindowPos（host_init_win / host_pacing / osd_panel_win）都已带 `SWP_NOACTIVATE`。
  重建 host：`build_exit=0`，`build = bin` md5 `50e2007836309d6339be415a955a5a7e`，旧版备份
  `bin\mgpu_vrr_host.exe.bak_noact`（`9c2da2f4…`）；源码已同步 `src\` 镜像；preflight OK；selftest 通过。

### 2026-12-25 第六轮：修掉 host 抢焦点后暴露的第二个启动死锁（producer 2s grace teardown）

- 现象：no-activate 修复生效（focus 日志不再出现 `was=mgpu_vrr_host`，PBZ 一直是前台），worker epoch2/6 都能
  `worker READY`+`ACTIVE`，但从不呈现：`stream starve -> 1X colour`、`[wd] main loop stuck 1500ms stage=pacing`；
  producer 在 `producer_ready_epoch=2` 后约 2.1s 打出 `tx: transport torn down (all stream resources released)`，
  之后持续 `prod: no consumer transport plan -> idle` 与 `prod: no consumer (hb 1016ms→25s)`，直到用户 alt-tab
  触发 eOff 才杀 worker。
- **代码根因（producer）**：`src/transport/xm_producer_win.cpp` hb 门控里
  `hb_dead_mark = (hb_raw == 0 || hb_raw <= 1)` 把 **hb==0（新消费者还没写心跳）当 dead mark**，
  `plan_grace` 只有 2s（自 plan apply）。PBZ worker 冷启动（XeFG model/shader port）>2s：2s 后 `hb_old && app_old`
  成立 → `tx::teardown()` 拆 transport/清 plan → 永不发布；worker 主循环阻塞在 `pf_q.take()` 等第一帧 →
  `host_session_tick` 不再运行 → hb 永不写出 → 互等死锁。
- 修复：
  - producer：`hb_never=(hb_raw==0)`、`hb_dead_mark=(hb_raw==1)`；新 plan 应用后给 **10s startup grace**
    （hb==0 或 1 都算，期间不 skip/不 teardown；10s 仍无 hb 才按无消费者处理）；
  - host：`host_run` 在 `host_init_session` 后立刻写一次 `hb_consumer_ms`（表明消费端已起，主循环起来后照常刷新）。
  - 重建 host + producer：`build_exit=0`（两者）；`mgpu_vrr_host.exe` md5 `a5f27daf6f2c134f514dc34aa6285bf0`，
    `xess_mfg_producer.dll` md5 `053c58cd83f289fae91669fa37ccc5ac`（build = bin = PBZ 目录）；preflight OK。

### 2026-12-25 第七轮：修复后 PBZ 真机验证通过（首个完整可用基线）

- 启动：`01:00:58` 起 consumer，**只 spawn 1 个 worker（epoch6）** → READY → ACTIVE → `overlay shown`，约 2–3s 进入插值；
  `focus_pbz.log` 全程无 `was=mgpu_vrr_host`；producer 无 2s teardown（仅正常 epoch 切换的 `transport torn down`）。
- 稳态（epoch6，2718 帧 ≈ 90s）：`out_meas ~118–120`、自动 k 3↔4、`pair2 100%`、`colour fail=0`、`fr-job fail=0`、
  `DEVICE_REMOVED=0`、`enc wall 0.53ms`、`pub_age ~12–17ms`、`real_at_present` 约 55–68ms（p50 量级，随场景波动）。
- 传送：进 1X/加载 → `fg_enabled=0 -> close consumer (exit 43 graceful)` → 传送结束新 epoch8 → 重新
  spawn/ACTIVE/`overlay shown` 正常（438 帧），无重启异常；最后 alt-tab 结束。`summary.txt` 已生成。
- 部署确认：`mgpu_vrr_host.exe` `a5f27daf…`、`xess_mfg_producer.dll` `053c58cd…`（build=bin=PBZ 目录），preflight OK。

> 延迟数据归档：PBZ 定版基线与账本见 `79_PBZ_LATENCY_BASELINE_2026-12-25.md`（数据目录 `logs\instpbz_auto`）。

### 2026-12-25 第八批：Wuchang（明末，UE5）真机测试脚本（与 PBZ / 2077 定版同结构）

- 游戏：`D:\SteamLibrary\steamapps\common\Wuchang Fallen Feathers\Project_Plague\Binaries\Win64`，
  exe `Project_Plague-Win64-Shipping.exe`，Steam appid **2277560**（`F:\steam\steam.exe -applaunch 2277560`）。
  同样必须 Steam 启动 ⇒ producer `MGPU_*` 走游戏目录 `mgpu_shim.ini`（只 consumer 用 bat 环境变量）。
- 新增脚本（`tools\perf\win\` 与 `E:\mgpu_trackb_test\` 双份 md5 一致）：
  - `run_wuchang_mvdppdma.bat [tag] [secs]` 主入口（= `run_2077_mvdppdma.bat` 的 Wuchang 等价，默认 `auto 120`）
  - `run_wuchang_inst.bat`（preflight → 写 ini + Steam 启动 → 暂停 → consumer → summary）
  - `prod_wuchang_inst.bat` / `prod_wuchang.bat`、`cons_wuchang.bat` / `cons_wuchang_inst.bat`
  - `deploy_wuchang_inst.bat`（build → bin + Wuchang 目录；备份 `logs\instwuchang_deploy_backup`）
  - `wuchang_tag_env.bat`（tag→DMA 映射，同 2077/PBZ）、`focus_wuchang.ps1`（进程名 `Project_Plague-Win64-Shipping`）
  - `inst_2077_report.py`：`--game-exe` 非 `Cyberpunk2077.exe` 时同样校验 dxgi/nvngx_dlssg/fakerFG 三份 shim；
    summary 标题识别 `WUCHANG`。
- 已部署并核对：fakerFG `669ac2cb…`、producer `053c58cd…`、host `a5f27daf…`（build = bin = Wuchang 目录）；
  21 个 `fr_*.cso` 全 OK、`fr_codec.cfg=1`；preflight **OK**。
- 与 PBZ 配置差异：仅有 `MGPU_LIM_WAIT_PHASE=reflex`（与 2077 定版同项，PBZ ini 里也一直带）写进 ini；
  其余 UE5 SL tag-lane 块完全同 PBZ（`SL_TAG_LANE/FAKE_SL_PLAYER/STRIP_DLSSG=1`、`SL_HUDLESS_AS_COLOUR=1`、
  `SL_HUDLESS_SNAPSHOT=0`、`CP_HUDLESS_UAV=0`、`OWN_DEPTH_INV=1`、`OWN_JITTERED_MV=0`、`FG_LANE=sl`）。
- **关于「这个游戏好像没有 MV」**：历史（2026-11-21 CHANGELOG）是「只开头几帧 tag MV，之后 depth-only」。
  但本机最近日志（11-23 / 11-24 / 12-25 三次启用 DLSS-SR 的会话）显示 Wuchang 的 SL tag lane
  **持续**给 `mv`（extent 2558x1439，与 depth 同尺寸；fmt 34=R16G16_FLOAT；lc=now），
  `sl: present fallback publish` 一直带非空 mv 指针；而没开 DLSS-SR（TAA/TSR）的会话 SL tag 一条都没有。
  ⇒ 本轮测试**游戏内必须开 DLSS Super Resolution**（FG 开/关按脚本提示），不要用 TAA/TSR。
  另：当前 shim 的 SL lane `lane_publish_if_ready()` 仍要求 `mv != nullptr`；若真遇到只 tag depth 的场景，
  表现是 fakerFG.log 无 `sl: tag lane pub=…`、consumer 打印 `xm stream has no MV geometry` 后 exit=9，
  届时再补 depth-only 兜底（零 MV 合成或 FFX OF）。
- HDR：Wuchang 是 HDR10 输出（旧 create flags `0x69` → DepthInverted=1/MvJittered=0/HighResMv=1/HDR=1）；
  新栈与 2077/PBZ 同一条链（consumer 按输出色彩空间选 G2084/PQ）。若画面颜色/黑屏异常先关游戏内 HDR。
- 自测（无游戏）：preflight OK；`prod_wuchang_inst.bat auto` 写 ini 39 key 正常（有 `mgpu_shim_before/effective` 快照，
  无 `MGPU_LIM_PHASE` 残留）；`cons_wuchang_inst.bat selftest/auto` 环境文件与 supervisor 启动正常
  （`K=0 / FGLANE=sl / FGMODEL=auto / DEPTHINV=1 / JITMV=0`，与 PBZ 相同 host 行为）；
  `focus_wuchang.ps1` 解析 OK，用伪 `Project_Plague-Win64-Shipping.exe`（mstsc 改名）验证抢前台成功
  （`fg=Project_Plague-Win64-Shipping … was=chrome`）。

### 2026-12-25 第九批：Wuchang 启动 Fatal Error 根因（14.44 constexpr std::mutex vs 游戏自带旧 msvcp140）

- 现象：装上新栈后 Wuchang 启动即崩，UE 报 `EXCEPTION_ACCESS_VIOLATION reading address 0x0`（`SecondsSinceStart=0`）。
  崩溃目录 `%LOCALAPPDATA%\Project_Plague\Saved\Crashes\UECC-...`，栈：
  `MSVCP140+0x12590 -> dxgi+0x58ca -> dxgi+0x550d -> dxgi+0x1a52 -> Project_Plague+0x26f59a2`。
- 定位（对二进制做 RVA 反查）：
  - `dxgi+0x1a10` = 我们导出的 `CreateDXGIFactory`：调真 dxgi → `mgpu_dxgi_hook_install()`（0x54f0）→ 第一句
    `fg_governor_init()` → `std::lock_guard<std::mutex> lk(g_mu)`（0x58b0，内联 lock + `_Count==INT_MAX` 校验）
    → `_Mtx_lock`；
  - Wuchang 目录**自带旧版 `msvcp140.dll`**（618 KB，2024-11），其 `_Mtx_lock` 把 `mtx+8` 当**指针**解引用
    （`mov rax,[rcx]; mov rax,[rax]`）→ 我们的对象该槽是 0 → AV reading 0x0；
  - 根因：本机工具链 MSVC **14.44** 的 `<mutex>` 把 `std::mutex` 构造函数做成 **constexpr**
    （`_Mtx_storage._Critical_section = {}; _Thread_id=-1; _Type=...; _Count=0`，**不调 `_Mtx_init_in_situ`**），
    依赖 14.4x 的 msvcp140 内嵌 SRWLOCK 实现；CP2077 / PBZ 目录不带 msvcp140（走 System32 新的）所以正常，
    Wuchang 带旧的 → 任何 `std::mutex` / `std::condition_variable` 第一次使用就崩。
- 修复：编译期定义 STL 官方兼容开关 `_DISABLE_CONSTEXPR_MUTEX_CONSTRUCTOR`（`<mutex>` / `<condition_variable>`
  回到运行时 `_Mtx_init_in_situ` / `_Cnd_init_in_situ`，**新旧 msvcp140 都导出这两个符号**）。
  改 `CMakeLists.txt`（`add_compile_definitions`，repo 与 `E:\mgpu_trackb_test\src` 同步）。
  校验：重建后 `fakerFG.dll` / `xess_mfg_producer.dll` 导入表出现 `_Mtx_init_in_situ` / `_Cnd_init_in_situ`。
- 重建与部署（三处一致）：`fakerFG.dll` **dcf5e18630a0720473f212593633a3ea**（= dxgi.dll = nvngx_dlssg.dll）、
  `xess_mfg_producer.dll` **21f213ce538a7696f5b84f9fc9c8a241**、`mgpu_vrr_host.exe` **7ef451fb1b5c5cf12e000a6ea818990c**；
  Wuchang / PBZ / CP2077 三个游戏目录与 bin 已同步；三处 preflight **OK**。
  （`_build_all.bat`：build 成功；`mgpu_k_ceiling_tests` 通过；ctest 另有 7 个历史遗留失败用例，与本次改动无关。）
- 验证：`prod_wuchang_inst.bat auto` 通过 Steam 启动 Wuchang → **不再崩**，进程存活、主窗口 `Project_Plague`，
  游戏目录写出 `fakerFG.log`（`fg_governor: init`、`dxgi: factory vtable hooked`、`shim: sl_arch=1`、
  `sl: engine type=1 unreal`、`sl.interposer: DLSS-G plugin STRIPPED`、`sl: fake DLSS-G SetOptions mode=0`、
  `sl: PCL present frame=N`、`dxgi: present took ...`）；`logs\instwuchang_auto\prod` 里也有
  `present_trace.csv` / `reflex_markers.csv` / `reflex_sleep.csv` / `gpu_busy_wuchang.csv`（说明 producer 探针已工作）。
- 下一步：直接 `run_wuchang_mvdppdma.bat`（默认 `auto 120`）进游戏开 DLSS-SR + DLSS-FG 做真机测试。

### 2026-12-25 第十批：Wuchang 真机 —— MV 结论修正 + ResizeBuffers assert 遥测

- **好消息（MV 结论修正）**：Wuchang 开机跑起来后 `sl: tag lane pub=40..168/s tags=... mismatch=0 nocolour=... hud=N/N`
  持续输出，`sl: MV/depth unified to 2558x1439 (mv fmt 34 depth fmt 19 conv=1 ...)`——SL tag lane 的 MV 是
  **一直有**的（之前「只开头几帧 tag MV」是 11 月的旧版本/旧配置）。所以 `MGPU_FG_LANE=sl` 路线可用，不需要 depth-only 兜底。
- **新问题**：游戏跑了 ~223 s（SecondsSinceStart=223，`-GraphicsAdapter=0`，exclusive fullscreen `fs=1`、
  backbuffer R10G10B10A2 3840x2160 count=3 FLIP_DISCARD flags=0x802）时 UE 断言：
  `SwapChain1->ResizeBuffers(NumBackBuffers, SizeX, SizeY, GetRenderTargetFormat(PixelFormat), SwapChainFlags) failed`
  错误 `DXGI_ERROR_INVALID_CALL`（`D3D12Util.cpp:903` / `WindowsD3D12Viewport.cpp:384`）。调用栈全是游戏自身代码
  （没有 dxgi / 我们的模块帧），即**真 DXGI 拒绝**这次 ResizeBuffers。崩溃前最后一条事件是
  `fg_governor: FG off (SetOptions(eOff)) -> 1X (epoch=3)`（游戏把 DLSS-G 关掉/切换设置）。
- **已加遥测（只打印、不改行为）**：`src/runtime/dxgi_hook_win.cpp` 在 swapchain vtable 上多挂 3 个直通 detour
  （slot 10 `SetFullscreenState`、13 `ResizeBuffers`、14 `ResizeTarget`），并在 `CreateSwapChain(ForHwnd)` /
  `swapchain created` / `resize before|after` 打 `GetDesc1`（尺寸/格式/count/effect/flags/scaling/alpha/fs）与 `hr`。
  → `fakerFG.log`（游戏目录，在 DLL 同目录）里会有：
  `dxgi: CreateSwapChain 3840x2160 fmt=24 count=3 effect=4 flags=0x802 ...`、
  `dxgi: ResizeBuffers(self=..., count=3 3840x2160 fmt=24 flags=0x802)` / `dxgi: ResizeBuffers -> hr=0x...` /
  `dxgi: resize before|after sc=... 3840x2160 fmt=24 count=3 effect=4 flags=0x802 scaling=0 alpha=3 fs=1`。
- 自测（新构建）：启动时两次 ResizeBuffers（`fs=0` 与 `SetFullscreenState(1)` 之后 `fs=1`）都 **hr=0**，
  Alt+Enter 切换全屏的那次也是 **hr=0**，所以普通全屏切换本身没问题；要复现的是「FG 开→关 / 改显示设置」那一类操作。
  新 `fakerFG.dll` md5 **b1feb7440abb8ab07568c9c8c252f000**（已部署 Wuchang / PBZ / CP2077，三处一致；
  producer 仍是 `21f213ce...`，host `7ef451fb...`）。

### 2026-12-25 第十一批：Win+Tab 崩溃定位与修复（ResizeBuffers 重试 + 可选强制无边框 + 焦点脚本）

- **复现**：Win+Tab（任务视图）→ 游戏把 DLSS-G 关掉（`fg_governor: FG off (SetOptions(eOff))`）→
  `dxgi: SetFullscreenState(0) -> hr=0` → 立刻 `dxgi: ResizeBuffers(count=3 3840x2160 fmt=24 flags=0x802)`
  → **`hr=0x887A0001` (DXGI_ERROR_INVALID_CALL)** → UE 断言崩（`D3D12Util.cpp:903`）。
  遥测确认：创建时与本次请求的参数完全一致（3840x2160 / fmt24 / count3 / 0x802），且就在 `SetFullscreenState(0)` 之后；
  `fs=0`（无边框/窗口）状态下同样的 Win+Tab 里 ResizeBuffers **hr=0**（本机实测）。
- **第一次尝试（已作废）**：请求与当前链相同时把 INVALID_CALL 当 no-op 返回 S_OK → 结果紧接着的
  `Present` 返回 `hr=0x887A0001` → `GetDeviceRemovedReason() failed … DXGI_ERROR_ACCESS_DENIED`
  （`D3D12Submission.cpp:984`）。结论：**不能伪造成功**，独占全屏退出时那次 ResizeBuffers 必须真成功。
- **正式修复（`src/runtime/dxgi_hook_win.cpp`，已部署）**：
  1. `ResizeBuffers` 直通 detour：首次 INVALID_CALL 时 **`Sleep(5)` 重试直到成功，上限 30 s**
     （Win+Tab/任务视图期间 DWM 占着翻转表面 → DXGI 拒绝；任务视图关闭/切走后即成功。期间游戏在后台，
     阻塞在 RHI 线程无副作用）。日志：`dxgi: ResizeBuffers retry: tries=N elapsed=Mms -> hr=0x…`。
  2. **可选强制无边框**（新键 `MGPU_FORCE_BORDERLESS=1`，默认 0，写在 `mgpu_shim.ini`）：
     吞掉 `SetFullscreenState(TRUE/FALSE)`（把窗口改成覆盖显示器的无边框 WS_POPUP），
     `GetFullscreenState` 假装仍为 FALSE/TRUE。彻底不走独占全屏 → Win+Tab/alt-tab 不再触发那条
     SetFullscreenState(0)+ResizeBuffers 路径；旧 lock_frame 在 Wuchang 上用的 ForceBorderless 同一思路。
     日志：`dxgi: SetFullscreenState(1) swallowed -> borderless WxH at x,y`。
  3. 焦点脚本 `focus_pbz.ps1` / `focus_wuchang.ps1`：前台是 Task View（`ShellExperienceHost`）/`SearchHost` /
     `StartMenuExperienceHost` / `LockApp` / `TextInputHost` 时**不抢焦点**（Win+Tab 浏览窗口时不再被我们拉回游戏）。
- 新 `fakerFG.dll` md5 **553799f8259d9fcd6e6cf531b0dd5040**（Wuchang / PBZ / CP2077 三处一致；producer `21f213ce…`，
  host `7ef451fb…`）。更早的中间版（只有 no-op 伪造的 `241abec0…`）已被此版取代。
- 待验：用户在独占全屏 gameplay 里按 Win+Tab（任务视图停留数秒后 Esc 或点回游戏）——看
  `fakerFG.log` 是否出现 `ResizeBuffers retry: tries=… -> hr=0x00000000` 且不崩；若任务视图停留超过 30 s，
  可在 `mgpu_shim.ini` 加 `MGPU_FORCE_BORDERLESS=1` 走无边框路线。
- 相关遗留（2077 实测）：Win+Alt 切出再切回后「降 k 不及时」——属于 supervisor 在 FG off 时杀 worker +
  回来冷启动（k 从 START_K 重新 warmup）的节奏问题，下一轮单独处理。

### 2026-12-25 第十二批：Win+Tab 二次崩溃（重试无效）→ Wuchang 默认强制无边框

- 第二次复现（`SecondsSinceStart=76`，独占全屏 `fs=1`、FG on、无 consumer）：Win+Tab →
  `SetFullscreenState(0) hr=0` → ResizeBuffers 重试 **5543 次 / 30000 ms 全部 `hr=0x887A0001`**
  （`dxgi: ResizeBuffers retry: tries=5543 elapsed=30000ms -> hr=0x887A0001`）→ 渲染线程冻结 30s
  （画面卡死）→ UE 断言崩。结论：**Win+Tab 之后这条独占全屏 swapchain 根本 Resize 不了**（不是短暂过渡），
  只靠重试救不回来；必须避免独占全屏。
- 修复（已部署）：
  1. `prod_wuchang_inst.bat` 默认写入 `MGPU_FORCE_BORDERLESS=1`（可用外部 env/ini 覆盖）：
     `SetFullscreenState(TRUE/FALSE)` 被吞掉并把窗口切成覆盖显示器的 WS_POPUP 无边框；
     `GetFullscreenState` 返回假状态；日志 `dxgi: SetFullscreenState(1) swallowed -> borderless 3840x2160 at 0,0`。
  2. 无边框路线下实测 Win+Tab：`SetFullscreenState(0) swallowed (force borderless)` →
     `ResizeBuffers -> hr=0x00000000` → 回来 `SetFullscreenState(1) swallowed -> borderless ...` →
     `ResizeBuffers -> hr=0x00000000` → 画面正常、present hr=0、不崩。
  3. 重试 detour 仍保留（给 PBZ / 2077 或手动关掉强制无边框的场景）：并在重试汇总里加窗口状态
     （iconic/visible/win rect/client rect），若窗口被最小化（IsIconic）先 `SW_RESTORE` 再重试。
- 新 `fakerFG.dll` md5 **fe240a129e23032d1da9d3a01138d9c4**（Wuchang / PBZ / CP2077 一致；producer `21f213ce…`、
  host `7ef451fb…`）。`prod_wuchang_inst.bat` 两份（repo + E:）同步。
- 备注：Win+Tab 仍会让游戏 `SetOptions(eOff)` → FgGovernor `game_fg=0` → supervisor 杀 worker → 回来重新 spawn
  （冷启动 + k 从 START_K warmup）——与 2077 Win+Alt「降 k 不及时」同一处，下一轮统一做「短失焦宽限 + 快速恢复」。

### 2026-12-25 第十三批：Win+Tab 第三次（无边框下仍失败）→ 诊断 + kick + no-op 兜底

- 用户在 force-borderless 生效（`SetFullscreenState(1/0) swallowed`，真实 swapchain 一直是窗口态）的 gameplay 里按 Win+Tab：
  `FG off` → `SetFullscreenState(0) swallowed` → `ResizeBuffers` 重试 5553 次 / 30000 ms 全 `hr=0x887A0001`，
  日志确认连接窗口状态 `iconic=0 visible=1 win=3840x2160 client=3840x2160`（不是最小化）。
  即：**不是独占全屏问题**——Win+Tab 之后这条 flip 链在无边框下同样再也 Resize 不了（Present 之前全 hr=0）。
- 新一轮改动（`src/runtime/dxgi_hook_win.cpp`，已部署）：
  1. 重试预算从 30 s 降到 **1.2 s**（不再长时间冻结画面）；
  2. 首次 INVALID_CALL 时打诊断：真实全屏态（绕过我们假状态）、`DwmGetWindowAttribute(DWMWA_CLOAKED)`、
     以及官方「保持现有缓冲」变体 `ResizeBuffers(0,0,0,DXGI_FORMAT_UNKNOWN,flags)` 的结果；
     `keep_variant_hr=0` 时直接当成功返回（DXGI 真的接受了一次 resize）；
  3. 重试 300 ms 仍失败时做一次 **kick**：`ShowWindow(SW_MINIMIZE)` → 80ms → `SW_RESTORE` + 恢复原矩形
     （逼 DWM 释放旧表面），之后继续重试；
  4. 1.2 s 后仍 INVALID_CALL 且请求与当前链一致 → **no-op 成功** 返回（不再 assert 崩溃；让游戏继续，
     之后是否能 Present 由日志判定）。
- 新 `fakerFG.dll` md5 **c2536501d2c1f2492d1e68d8806ce521**（Wuchang / PBZ / CP2077 三处一致）。
- 下一批按日志里的 `diag: real_fs=.. cloaked=.. keep_variant_hr=..` 与 `kick` 结果决定最终方案
  （若 keep 变体有效 → 用它；若 kick 后成功 → 用它；若都不行而 no-op 后 Present 正常 → 就用 no-op；
   若 no-op 后 Present INVALID_CALL → 只能考虑重建链/绕开该触发）。

### 2026-12-25 第十四批：Win+Tab 第四次 —— kick 造成 device removed，撤掉；保留诊断+no-op 兜底

- 本次日志（pid 31624，无 consumer）：gameplay 里 `SetOptions on` → `SetFullscreenState(1) swallowed` →
  `ResizeBuffers` 失败：`diag: real_fs=0 cloaked=0 keep_variant_hr=0x887A0001`（窗口态、未 cloaked、
  连官方「保持现有缓冲」变体都被拒）→ 300ms kick（`ShowWindow(SW_MINIMIZE)`+`SW_RESTORE`）→ 仍失败 →
  1.2s give-up no-op → 随后 `Present hr=0x887A0005`（DEVICE_REMOVED）→ `GetDeviceRemovedReason … ACCESS_DENIED` 崩。
- 判断：**kick 是在游戏自己的 ResizeBuffers 里同步调 ShowWindow** → 同线程/WndProc 重入（UE 收到 WM_SIZE 又去碰
  渲染/交换链）→ 把 device 弄 removed（Present 直接 0x887A0005）。已**删除 kick**。
- 现在逻辑（`src/runtime/dxgi_hook_win.cpp`）：
  1. ResizeBuffers 首次 INVALID_CALL → 打 diag（real_fs / cloaked / keep 变体）→ keep 变体成功就直接成功；
  2. 否则 1.2s 内每 5ms 重试（若窗口 iconic 先 SW_RESTORE，不做 minimize kick）；
  3. 仍失败且请求 == 当前链 → **no-op 成功**，并打 `dev_removed=0x…`（区分「device 已死」和「链拒绝 resize」）；
  4. `Present/Present1` 只要 `FAILED` 就打一行 `dxgi: Present hr=0x… sync=… flags=…`（之前只在慢的时候打）。
- 新 `fakerFG.dll` md5 **8efa41e08d541c3bd116d406a2486a49**（Wuchang / PBZ / CP2077 一致）。
- 待验：若 no-op 后 `Present hr=0` 正常 → 说明链仍能 Present，只是 ResizeBuffers 被拒（参数相同，等于无操作）→
  可接受；若 `Present hr=0x887A0005` → device 真的被 Win+Tab 弄掉，只能换路线（重建链 / 规避触发）。

### 2026-12-25 第十五批：Win+Tab —— 证据指向「呈现路径被破坏」，准备原版 A/B

- 去 kick 后复测（pid 29016，无 consumer）：`FG off` → `SetFullscreenState(0) swallowed` → ResizeBuffers
  `diag: real_fs=0 cloaked=0 keep_variant_hr=0x887A0001` → retry 221 次/1203ms 仍 `0x887A0001` →
  `give-up … dev_removed=0x00000000 -> no-op success`（**此刻 device 还活着**）→ 紧接着
  `dxgi: Present hr=0x887A0005 sync=0 flags=0x200 dev_removed=…`（DEVICE_REMOVED；flags 0x200 = ALLOW_TEARING）
  → `GetDeviceRemovedReason … DXGI_ERROR_ACCESS_DENIED` 崩。
- 结论修正：**不是 ResizeBuffers 单点问题**——Win+Tab 之后这条 flip 链既不能 Resize 也不能 Present，
  最后 DXGI 以 ACCESS_DENIED 报 device removed。典型于「跨适配器/翻转表面被 DWM 重新接管后丢了输出访问」。
- 新遥测（`fakerFG.dll` = **da95c85ea8132843254210a962592c1d**，三游戏一致）：
  - `CreateSwapChain(ForHwnd)` 时打 `dxgi: present device adapter: <名> (vendor=… device=… vram=…MB)`
    —— 确认游戏是不是**跨适配器**（NV 渲染 → AMD 显示）；
  - `Present` 失败行加 `dev_removed=0x…`（区分 Present 失败本身 vs 设备已死）。
- 新增 A/B 脚本（`E:\mgpu_trackb_test\` 与 `tools\perf\win\`）：`wuchang_shim_off.bat`（把 4 个 DLL
  改名 `*.off`，跑**原版 Wuchang**）/ `wuchang_shim_on.bat`（还原）。目的：确认 Win+Tab 崩溃是否是
  平台固有（UE5.1 + HDR10 flip + 跨适配器 + Win+Tab）还是我们 shim 引入。

### 2026-12-25 第十六批：原版对照确认（原版 OK）→ 二分开关 + OptiScaler 对照

- 用户确认：**原版 Wuchang（无我们 shim）Win+Tab 不崩** → 问题在我们侧。producer 与窗口状态无关，
  嫌疑集中在挂在窗口/D3D12 路径上的 hook：① dxgi 交换链 vtable（Present/Present1/SetFullscreenState/
  GetFullscreenState/ResizeBuffers/ResizeTarget）② gpuprobe（改游戏 CommandQueue 的 ExecuteCommandLists +
  每帧插 timestamp 列表 + Signal）③ reflex（nvapi_QueryInterface 钩子）④ SL/NGX 层（sl.interposer 13 个
  export 钩子、ngx_front GetProcAddress、fake SL player）。
- 读 OptiScaler 源码（`third_party/OptiScaler-master`）：Wuchang 专属只有 `SkipFirstFrames=10`
  （+ changelog「don't update Streamline files」的 boot 崩溃提示），没有额外 Win+Tab/焦点补丁；它的
  `FGXeFGForceBorderless` 与我们做法几乎一样（吞 SetFullscreenState(TRUE)+改 WS_POPUP+SetWindowPos），
  另外它还伪 `GetFullscreenDesc`（Windowed=false）、`GetFullscreenState`、Present 里 `_borderlessPending`
  重试、失焦后 `RestoreWindow`；关键差别是**它接管 CreateSwapChain 返回自己建的 FG 链**，而我们是 patch
  游戏链 vtable + 改 CommandQueue vtable（gpuprobe）。
- 新增二分开关/脚本（`fakerFG.dll` = **1cb8cf941ace1b5a528b599a6e046f0b**，三游戏一致）：
  - `MGPU_DXGI_HOOKS=0`：`mgpu_dxgi_hook_install()` 直接返回（不装工厂/交换链任何钩子），日志
    `dxgi: swapchain/factory hooks DISABLED (MGPU_DXGI_HOOKS=0)`；
  - `wuchang_bisect_min.bat`：DXGI_HOOKS=0 + GPU_PROBE=0 + 删掉 reflex/trace 键（只留 SL/NGX 层，
    显示行为等同原版独占全屏）；
  - `wuchang_bisect_nohw.bat`：保留 dxgi 钩子 + force-borderless，但 GPU_PROBE=0、无 reflex/trace。
  - 判定：min 不崩 → 跑 nohw（不崩→ gpuprobe/reflex；崩→ dxgi 交换链钩子）；min 也崩 → SL/NGX 层。

### 2026-12-25 第十七批：二分 step1 —— 「最小 shim」仍崩 ⇒ 元凶在 SL/NGX 层

- `wuchang_bisect_min.bat` 复测（pid 26052）：日志头 `dxgi: swapchain/factory hooks DISABLED (MGPU_DXGI_HOOKS=0)`，
  无 gpuprobe / reflex / trace；SL 侧照常（`sl.interposer hooked 13/16`, `DLSS-G plugin STRIPPED`, fake SetOptions,
  `sl: tag lane pub=58/s`）。Win+Tab → `FG off (SetOptions(eOff))` → UE 断言 `ResizeBuffers ... INVALID_CALL` 崩
  （这次是**原样真 DXGI**，没经过我们的任何 dxgi 钩子）。
  ⇒ 排除 dxgi 钩子 / gpuprobe / reflex；**问题在 SL/NGX 层**：
  ① `MGPU_STRIP_DLSSG=1`（从 slInit 的 featuresToLoad 里去掉 kFeatureDLSS_G）+ `MGPU_FAKE_SL_PLAYER=1`
     （我们自己答 slDLSSGSetOptions/GetState）→ 游戏认为 FG 开，但 **Streamline 的 sl.dlss_g 插件不在**
     （原版里它自己会 hook Present/交换链）；
  ② sl_proxy 的 13 个 sl.interposer export 钩子（slInit/SetTag/SetTagForFrame/SetConstants/GetFeatureFunction/
     IsFeatureSupported/IsFeatureLoaded/SetFeatureLoaded/Evaluate/Alloc/Free/PCL…）；
  ③ sl_arch（LdrLoadDll 钩子、逐插件 slGetPluginFunction/slOnPluginLoad 改架构）；
  ④ ngx_front（kernel32/kernelbase GetProcAddress MinHook + NGX 入口路由）。
- 新增开关/遥测（`fakerFG.dll` = **beb3010bf73234b93c97dc5eefbe9b3e**，三游戏一致）：
  - `MGPU_SL_ARCH=0`：不装 sl_arch（模块/插件钩子全不装）；
  - 新日志：`sl: slUpgradeInterface a -> b rc=`、`sl: slGetNativeInterface`、`sl: slSetD3DDevice`
    （这 3 个 export 我们此前只转发——如果 UE 用 slUpgradeInterface 让 Streamline 包了 swapchain，
     插件在不在会影响它包不包）。
- 新增二分脚本：`wuchang_bisect_nostrip.bat`（min + `MGPU_STRIP_DLSSG=0` + `MGPU_FAKE_SL_PLAYER=0`：
  真 DLSS-G 插件照常加载=原版行为，我们的 SL tag/constant 钩子仍观察）；`wuchang_bisect_sloff.bat`
  （再叠 `MGPU_SL_TAG_LANE=0` + `MGPU_SL_ARCH=0`，最接近只加载 fakerFG.dll）。

### 2026-12-25 第十八批：FG 开关无关 + 新思路「插件在场但不插帧」(MGPU_SL_LOAD_PLUGIN)

- 两次 bisect 结果：
  - `nostrip`（strip=0/fake=0）：**启动即崩**（`EXCEPTION_ACCESS_VIOLATION 0x0`，SecondsSinceStart=0，栈是游戏调空指针）——
    真 `sl.dlss_g` 插件加载时把游戏目录里的 `nvngx_dlssg.dll`（= 我们部署的 fakerFG）当 NGX 运行时，
    与我们 ngx 导出/路由撞车；且 `hk_sl_setloaded(DLSS_G)` 被我们吞掉也没真让 Streamline 去加载插件。
  - `min + MGPU_GAME_FG_IGNORE=1`（游戏内 FG 关）→ 仍崩同样的 `ResizeBuffers INVALID_CALL` ⇒ **与游戏 FG 开关无关**。
- 收敛出的关键差别：**原版里 sl.dlss_g 插件在 Streamline 侧是“已加载/已初始化”的**（UE 在 slInit 就把它放
  featuresToLoad，slSetFeatureLoaded 也会加载；插件会像原版一样包 swapchain / 挂 Present）。我们 strip=1 后
  Streamline 侧完全没有这个插件（而且 hk_sl_setloaded/loaded/supported/requirements/version/alloc/free 都只假答 eOk、
  不转发）——这与 FG 菜单开关无关（原版即便 FG 关着，插件也在）。
- 新实验开关（`src/producer/sl_arch_win.cpp`）：**`MGPU_SL_LOAD_PLUGIN=1`**——DLSS-G 的
  `slSetFeatureLoaded/slIsFeatureLoaded/slIsFeatureSupported/slGetFeatureRequirements/slGetFeatureVersion/
  slAllocateResources/slFreeResources` 以及未知名字的 `slGetFeatureFunction(DLSS_G, …)` **全部转发真 interposer**
  （让插件真加载、照原版包链），但 `slGetFeatureFunction(DLSS_G, "slDLSSGSetOptions"/"slDLSSGGetState")`
  **仍返回我们的 fake** → 游戏永远不真正开插帧。配合 `MGPU_STRIP_DLSSG=0` + 把 `nvngx_dlssg.dll` 改名
  `.mgpu`（让插件用驱动真 NGX 运行时）。
- 脚本：`wuchang_bisect_pluginfake.bat`（min 配置 + 上述开关 + 自动改名 nvngx_dlssg.dll→.mgpu，开跑前自动还原上次
  的 .mgpu）、`wuchang_restore.bat`（把 .mgpu/.off 改回原名）。新 `fakerFG.dll` = **665f288680ff2f7cdc2d94dd3b19773a**。

### 2026-12-25 第十九批：Win+Tab 根因确认（sl.dlss_g 插件必须在场）→ Wuchang 默认切「插件在场 + fake FG」

- `wuchang_bisect_pluginfake.bat`（strip=0 + `MGPU_SL_LOAD_PLUGIN=1` + fake=1 + nvngx_dlssg.dll 改名 + min 配置）
  **不崩**。结合前面：FG 开关无关、dxgi/gpuprobe/reflex 无关、原版没问题 ⇒ **根因 = 我们 `MGPU_STRIP_DLSSG=1`
  把 Streamline 的 `sl.dlss_g` 插件拿掉了**（原版即便 FG 关着，插件也在 slInit 的 featuresToLoad 里、
  会被 slSetFeatureLoaded 加载，并像原版一样去包 swapchain/挂 Present）。插件不在时，Win+Tab 时 UE 的
  fullscreen-exit `ResizeBuffers` 被真 DXGI 拒绝（INVALID_CALL），随后 Present DEVICE_REMOVED / ACCESS_DENIED。
- Wuchang 默认配置切换（`prod_wuchang_inst.bat` + `sl_arch_win.cpp` + `deploy_wuchang_inst.bat`）：
  - `MGPU_STRIP_DLSSG=0`、`MGPU_SL_LOAD_PLUGIN=1`、`MGPU_FAKE_SL_PLAYER=1`、`MGPU_FORCE_BORDERLESS=0`
    （插件在场后不再需要假无边框，回到原版显示行为）；
  - `MGPU_SL_LOAD_PLUGIN=1` 语义：DLSS-G 的 `slSetFeatureLoaded/slAllocateResources/slFreeResources/
    slGetFeatureRequirements/slGetFeatureVersion` 以及未知名字的 `slGetFeatureFunction(DLSS_G,…)` **转发真 interposer**
    （插件真加载/初始化）；`slIsFeatureSupported` 恒 eOk（菜单保留 FG 开关）；`slGetFeatureFunction(DLSS_G,
    "slDLSSGSetOptions"/"slDLSSGGetState")` 仍返回 **fake** → 游戏永远不真正开插帧，FG 开关状态只喂给
    FgGovernor/producer。`slIsFeatureLoaded` 转发真值、失败时回退 true。
  - `deploy_wuchang_inst.bat`：不再把 fakerFG 部署为 `nvngx_dlssg.dll`（并删除已存在的；备份到
    `logs\instwuchang_deploy_backup\game_nvngx_dlssg*.dll`）—— 否则真插件会把它当 NGX DLSS-G 运行时（nostrip 启动 AV 的原因）。
  - `inst_2077_report.py` preflight：Wuchang 只校验 `dxgi.dll` / `fakerFG.dll`，nvngx_dlssg.dll 存在会 WARN。
- 二进制：`fakerFG.dll` = **6854159864234394fa2ff6f3d2c93659**、`xess_mfg_producer.dll` = **d932ae93b7e3e10fd4cb8e8d8a340fc3**
  （均三游戏同步）；Wuchang preflight **OK**。

### 2026-12-25 第二十批：插件在场后 —— FG 关安全、FG 开（我们的 fake）仍崩 ⇒ 下一步走「FG 常关 + SL/NGX 输入」

- `MGPU_SL_LOAD_PLUGIN=1`（插件在场）下：**游戏内 FG 关 → Win+Tab 正常**；**FG 开（我们的 fake SetOptions）→
  仍 `ResizeBuffers INVALID_CALL` 崩**。原版 FG 开不崩 ⇒ 差别只剩「插件是否被 SetOptions(eOn) **激活**」
  （原版 plugin 激活后会接管 present；我们 fake 吞掉 eOn，插件 loaded 但 never active）。
- 推论：要让 Win+Tab 安全，要么激活插件（= 原版真 DLSS-G 出帧，和我们的消费端冲突），要么**根本不让游戏进 FG-on 状态**。
  后者更容易：我们链路真正需要的是**输入数据**（MV/DP/相机），不一定非要 UE 的 DLSS-G 开着——
  待验证：FG 常关时 SL tag lane / NGX upscaler lane 是否仍出数据（旧 lock_frame Wuchang 的 `sl: tags` 就是在 FG 没开时
  出现的；但新栈日志里目前只在 `SetOptions mode=1` 之后看到 `sl: constants/tag lane`）。
- 已实现 `MGPU_GAME_FG_IGNORE=1`（fg_governor + producer api_set_game_fg 忽略 eOff），配合 FG 常关可让
  supervisor/producer 门控照常开。新脚本 **`wuchang_fgoff_full.bat`**：完整 shim（dxgi 钩子/gpuprobe/reflex/trace/DMA）+ 
  `MGPU_SL_LOAD_PLUGIN=1 STRIP_DLSSG=0 FAKE_SL_PLAYER=1 FORCE_BORDERLESS=0 GAME_FG_IGNORE=1`；
  要求游戏内 FG 保持 OFF、DLSS-SR ON，进 gameplay 停 ~30s（先不 Win+Tab），看 `fakerFG.log` 是否有
  `sl: constants cam#…` / `sl: publish mv_scale` / `sl: tag lane pub=`。
- 当前二进制：fakerFG **6854159864234394fa2ff6f3d2c93659**、producer **d932ae93b7e3e10fd4cb8e8d8a340fc3**（Wuchang 已无 nvngx_dlssg.dll）。

### 2026-12-25 第二十一批：Win+Tab 真根因 = 我们长期 AddRef 了游戏后缓冲（HUDless）；UI 方案退役

- 对照 lock_frame：本版 lock_frame 只有 DLSSG 车道（`FgInput=DLSSG`），Wuchang 实际配置
  `fake_dlssg=1 fake_sl=1 strip_sl=1 write_real=1`（**同样剥 sl.dlss_g 插件 + fake SetOptions**，不是 NGX 车道）；
  差别在 swapchain 归 XeFG 管，且 `fg_swapchain_hooks.cpp` 接管 ResizeBuffers/SetFullscreenState
  （`keep_flags` 沿链原 flags、borderless 延迟到 Present 应用、`xefg_pause(10)`）。
- **真根因（`src/transport/xm_record_win.cpp::on_record`）**：把 `g_pending.dh`（HUDless）
  `AddRef` 进 `g_last_hudless` 长期持有。Wuchang 的 `HUDlessColor` 就是 3840x2160 fmt24 的**swapchain 后缓冲**
  （`MGPU_SL_HUDLESS_AS_COLOUR=1` 又把 hudless 当 colour ⇒ bb==dh）⇒ 只要 FG 开（UE 每帧 slSetTag → 我们 publish
  → on_record）我们就一直握着某个后缓冲的引用 ⇒ Win+Tab 的 SetFullscreenState(0)+ResizeBuffers 永远
  `DXGI_ERROR_INVALID_CALL`（重试 5543 次无效）→ Present `DEVICE_REMOVED`/ACCESS_DENIED。FG 关/原版没有这条 ⇒ 不崩。
- 修复（UI 合成性价比低，按用户意见**退役**）：
  - `on_record`：不再缓存/AddRef HUDless（改用即弃；有旧缓存就 Release）；`MGPU_UI_OFF=1`（ui slots=0）本就只用不到它；
  - `MgpuProducerPostPresent`：`colour_post_flush()` 之后追加 `colour_reset_pending()` —— stream-colour 路径
    的 `g_col_bb`（ComPtr AddRef 后缓冲）在 Present 之后就放掉，不在帧间持有；
  - `api_set_game_fg(0)`（FG 被打断）：先 `colour_reset_pending()` 放掉持有的后缓冲再广播 off。
- 部署：`xess_mfg_producer.dll` = **db822c83628af218a9257bc80a7dda58**（Wuchang / PBZ / CP2077），
  `fakerFG.dll` = 6854159864234394fa2ff6f3d2c93659（未变）。Wuchang 默认 = 插件在场 + fake FG + force-borderless=0。

### 2026-12-25 第二十二批：bisect 键泄漏 + 后缓冲引用计数诊断

- 上一轮用户「全功能」复测的日志里是 `dxgi: swapchain/factory hooks DISABLED (MGPU_DXGI_HOOKS=0)` ——
  bisect 脚本写进 ini 的 `MGPU_DXGI_HOOKS=0` 没被 `prod_wuchang_inst.bat` 清掉，导致 `run_wuchang_mvdppdma.bat`
  仍然跑的是「最小 shim」（无 dxgi 钩子、无新诊断），所以那轮崩溃**没有**验证到 HUDless-AddRef 修复配合 
  dxgi 钩子诊断的状态。
- 修：`prod_wuchang_inst.bat` 每次 `del MGPU_DXGI_HOOKS MGPU_SL_ARCH`（并已从当前 ini 删掉）。
- 新诊断（`src/runtime/dxgi_hook_win.cpp` detour_resize_buffers）：每次 ResizeBuffers 前读 3 个后缓冲的
  **额外引用数**（`GetBuffer` + `AddRef`/`Release` 读数，立即释放）：
  `dxgi: backbuffer refs: [0]=x [1]=y [2]=z` —— 0 = 没有外部引用（那么失败就不是引用问题，而是状态/flag）；
  >0 = 还有谁握着引用，按数字定位。
- 新 `fakerFG.dll` = **8fbc2b7217a10c26264d94994375eeba**（三游戏同步）；producer = db822c83628af218a9257bc80a7dda58。

### 2026-12-25 第二十三批：不再崩溃之后 Win+Tab 卡死 → 证实是「命令列表持有后缓冲引用」，加 drop 修复

- 全功能复测（dxgi 钩子 ON + 插件在场 + fake FG + HUDless 不再 AddRef）：**不再崩**，但 Win+Tab 切出再回
  画面卡死。日志给出铁证：`dxgi: backbuffer refs: [0]=4 [1]=4 [2]=4`（每个后缓冲多 3 个引用）→
  `ResizeBuffers INVALID_CALL diag: real_fs=1/0 cloaked=0 keep_variant_hr=0x887A0001` → 重试 1.2s 失败 →
  `give-up … dev_removed=0x00000000 -> no-op success`（我们撒谎说成功）→ 之后 `Present hr=0x887A0001` 持续
  （链其实没 resize 成）→ 画面冻结；`fg_governor: FG off (no FG evidence)` → supervisor 一直 `wait game_fg=0`。
- 引用来源：**producer 的 stream 颜色拷贝命令列表**（unified 路径在 `g_list[cs]` 上 `CopyTextureRegion(bb→槽)`；
  已录制/已提交的列表会一直持有其引用过的资源，直到 `Reset`）→ 三个轮转的后缓冲各被 3 个列表引用。
- 修复：
  - producer 新增导出 **`MgpuProducerDropSwapchainRefs()`**：拿 tx 锁后把 `g_list/g_dp_list/g_col_list/g_dma_list[]`
    与 `g_pmr.list[]` 全部 `alloc->Reset()` + `list->Reset()` + `Close()`，引用立即释放（日志
    `producer: drop swapchain refs -> reset=N fail=M`）；
  - `dxgi_hook` 的 `detour_resize_buffers` 在打印参数之后、refcount 诊断之前先调它；
  - 这样随后的 refs 诊断应显示 `[0]=0 [1]=0 [2]=0`，真 ResizeBuffers 直接成功（no-op give-up 只在仍失败时兜底）。
- 新二进制：`fakerFG.dll` = **27dbda7bbbd3a614fe299918f595350b**、
  `xess_mfg_producer.dll` = d8cd836ff3775fda0ffc0e4abaed36a9（三游戏同步）。

### 2026-12-25 第二十四批：drop 修复没生效的原因（GetProcAddress 只试一次）+ 引用计数细读

- refcount 诊断细读（同一会话）：启动时 `[0]=0 [1]=0 [2]=0`；进 gameplay 后 `[3]=3 [3]=3` → 那时
  ResizeBuffers **仍然成功**（说明 2 个额外引用是 DXGI 内部/present 队列基线，可容忍）；Win+Tab 时变成
  `[4]=4 [4]=4`（比基线多 1）→ `INVALID_CALL`；然后 `give-up` no-op + `Present hr=0x887A0001` 持续 →
  最终 `DEVICE REMOVED reason=0x887A002B`（producer 日志）。多出来的那 1 个引用正是我们的 stream 颜色拷贝
  **命令列表**（`g_list[cs]` 等）持有的后缓冲引用。
- 上一版 `MgpuProducerDropSwapchainRefs()` 没被调用：`dxgi_hook` 里的查找用了 `static bool tried` ——
  首次 ResizeBuffers（启动时，producer 还没加载）就把 `tried` 置真，之后永远不再找。改为「只在找到函数后缓存」，
  找不到时打 `dxgi: drop-fn not available yet (producer not loaded?)`。
- 新 `fakerFG.dll` = 7babbcff9f339ce80e96318e40887e4e（三游戏同步）；`xess_mfg_producer.dll` = d8cd836ff3775fda0ffc0e4abaed36a9。

### 2026-12-25 第二十五批：对照 lock_frame → Wuchang 改回 WGC 颜色（producer 不碰游戏后缓冲）+ 强制无边框

- 对照 lock_frame：Wuchang 用 `FgInput=DLSSG`（SL tag，同 OptiScaler），**颜色由消费端 WGC 抓取，渲染卡只传
  MV / depth / UI，不做颜色拷贝**（`fakerFG.ini` 第 11 行原文）。它的 in-game 介入只有：DXGI factory/present 观察、
  SL tag/constants 钩子（同 OptiScaler）、producer 在自己队列上读 MV/DP 纹理拷贝（先等游戏帧 fence），
  全程**不引用 swapchain 后缓冲**；换链/无边框由 XeFG 链时另有 `fg_swapchain_hooks`（keep_flags / 延迟 borderless / pause）。
- 我们 Wuchang 的 inst 脚本以 PBZ 为模板，默认 `MGPU_COLOUR_PROTO=stream`（`cons_pbz_inst` 的写法）→
  producer 每帧在 `g_list[cs]` 上录 `CopyTextureRegion(后缓冲→共享槽)` ⇒ 已录制命令列表持有后缓冲引用 ⇒
  Win+Tab 的 ResizeBuffers 永远 `INVALID_CALL`（诊断 refs=[4] vs 基线 [3]）→ give-up 假成功 → Present INVALID_CALL →
  画面卡死 / device removed（0x887A002B）。这就是「对游戏渲染链路介入过重」的本质。
- 调整（仅脚本，无新二进制）：
  - `cons_wuchang_inst.bat`：`MGPU_COLOUR_PROTO` 默认 **wgc**（消费端 WGC 抓窗；producer 不再拷贝颜色/后缓冲）；
  - `prod_wuchang_inst.bat`：`MGPU_FORCE_BORDERLESS=1`（吞 SetFullscreenState + WS_POPUP 覆盖屏；独占全屏下 WGC
    抓不到，同时也避开独占全屏的 Win+Tab 坑）。
  - 此前已退役 UI patch（`MGPU_UI_OFF=1`、不再 AddRef HUDless）、`MGPU_MARKER=0`（不盖后缓冲）。
  ⇒ 之后我们对游戏链只剩：SL tag/constants 读取（同 OptiScaler 口径）、MV/DP 读纹理（自有队列）、
     present 上的 fence signal、限帧 sleep（游戏线程 D3D_Sleep 点）。

### 2026-12-25 第二十六批：颜色必须 stream（WGC 废弃）+ gpu_busy 保留 → 用「完成后立刻 Reset 列表」解引用

- 约束：颜色必须走 **stream**（WGC 因延迟已废弃边缘）；`gpu_probe`（gpu_busy）是自适应 k 的核心参照不能关。
  所以上一批的「改回 WGC」作废（`cons_wuchang_inst.bat` 恢复 stream；`prod_wuchang_inst.bat` FORCE_BORDERLESS 回 0）。
- 真正的修法 = **缩短命令列表持引用的时间**：我们把 stream 颜色拷贝录在 `g_list[cs]`（8 槽环）上，
  原先是槽位轮转（8 帧后）才 Reset ⇒ 三个后缓冲各自被若干列表长期引用（refs 4 vs 基线 3 就能拒 ResizeBuffers）。
  改成：`MgpuProducerDropSwapchainRefs()` 加 **fence 完成判定**（`g_copy_done/g_dp_done/g_col_done/g_dma_done` 的
  per-slot 值、`g_pmr.fence`），只 Reset 已完成执行的 allocator/list（未完成的计入 busy 跳过），
  并在 **`MgpuProducerPostPresent`（真实 Present 返回后）每帧调用一次** + ResizeBuffers 前 + FG off 时各调一次。
  这样上一帧的拷贝一旦 GPU 完成就把引用放掉 ⇒ Win+Tab 时 refs = 基线 → 真 ResizeBuffers 成功。
- 二进制：`xess_mfg_producer.dll` = d0ec6a42a360fa6e5856ba0fe78c767b（三游戏同步）；`fakerFG.dll` = 7babbcff9f339ce80e96318e40887e4e（未变）。

### 2026-12-25 第二十七批：排除 producer 列表后仍多 1 个引用 → 加「每秒 ref 变化」探针，准备插件 A/B

- `wuchang_nolane.bat`（全功能 + `MGPU_SL_TAG_LANE=0`，FG 开，无 consumer）：Win+Tab 时仍是
  `dxgi: backbuffer refs: [4]=4` → `ResizeBuffers INVALID_CALL`（起止几次 resize 是 `[0]=0/[3]=3` 正常）。
  即：**既不是 producer 的 stream 颜色列表，也不是 SL lane 在游戏 command list 上录的 pass**（两者这次都没工作）。
- 剩下的差别只有「FG 开着」：我们现在是「插件加载（SL_LOAD_PLUGIN=1）+ SetOptions 被 fake」⇒ 加载的 `sl.dlss_g` 插件
  收到了 UE 的 tag/constants/Evaluate（我们转发真 interposer）但从未被 SetOptions 激活；怀疑它的 staging/包装持有后缓冲引用。
- 新增探针：`detour_present` 里每 1s 读一次后缓冲 refs，**只在总和变化时**打 `dxgi: backbuffer refs (1s): [0]=…`
  → 能看出 +1 是「FG 一开就出现」还是「Win+Tab 瞬间才出现」。
- 新脚本 `wuchang_bisect_b.bat`：全功能 + `MGPU_SL_TAG_LANE=0` + `MGPU_STRIP_DLSSG=1` + `MGPU_SL_LOAD_PLUGIN=0`
  （插件不加载，fake player 仍答 SetOptions）→ 若 refs 回 3/不崩则元凶=加载的插件。
- 新 `fakerFG.dll` = cc7340582171d0226439b0564aeca702（三游戏同步）；producer 不变（d0ec6a42…）。

## 第二十八批（2026-12-25）：对齐 lock_frame 的 resize 处理（keep_flags + resize 后 pause 10 帧）

- 复核纠正：lock_frame 在 Wuchang 上是**开启游戏内 FG** 的（旧日志 `sl: game requested DLSS-G mode=1`、
  `xefg: paused for 10 frames (UpdateTarget + Deactivate)`；docs/design/FAKER_FG_PORT.md §21）。
  它禁真插帧仍是 strip_dlssg=1 + dummy SetOptions/GetState（与我们的 STRIP/FAKE 一致）。
- 新增（按 fg_swapchain_hooks.cpp 对齐）：
  - `dxgi_hook_win.cpp`: `keep_flags_for_resize()`（ResizeBuffers 沿用链自身 flags；borderless 时去 ALLOW_MODE_SWITCH）
    + 日志 `dxgi: ResizeBuffers keep_flags 0x.. -> 0x..`；
  - `dxgi_hook_win.cpp` + `xm_producer_win.cpp`: resize 成功后 `MgpuProducerOnSwapchainResize()` —— 作废
    挂起的颜色/record 状态并**停发布 10 个 Present**（xefg_pause(10) 等价物），日志
    `producer: swapchain resize -> pending reset + pause 10 presents`。
- 二进制：fakerFG.dll = 1c71832cbeb81be9eb514b84b52265d2（=dxgi，三游戏）；
  xess_mfg_producer.dll = 71cbd9e2544a30391d83beb37264d95c。

## 第二十九批（2026-12-25）：改为 lock_frame/OptiScaler 形态 —— 自己建无边框链交给游戏

- `dxgi_hook_win.cpp`（`MGPU_BORDERLESS_CHAIN=1`，Wuchang 默认）：
  - `CreateSwapChain` / `CreateSwapChainForHwnd` 里**我们自己建链**：`flags &= ~ALLOW_MODE_SWITCH`、
    `Windowed=TRUE`、`Scaling=STRETCH`，然后交给游戏并在其 vtable 上挂钩（Present/Present1/
    ResizeBuffers/ResizeTarget/SetFullscreenState/GetFullscreenState/GetFullscreenDesc）；
  - 全屏改为模拟：`GetFullscreenState/GetFullscreenDesc` 按游戏诉求回答，`SetFullscreenState(TRUE)`
    吞掉并把窗口改成 WS_POPUP 覆盖显示器（lock_frame `apply_borderless` 同形）；
  - 沿用 keep_flags（链 flags 永远没有 ALLOW_MODE_SWITCH）+ resize 后 pause 10 帧。
- 日志：`dxgi: borderless chain: creating 3840x2160 fmt=24 count=3 flags 0x802->0x800 ...`，
  `dxgi: swapchain created ... flags=0x800`。
- 二进制：fakerFG.dll = 9407c434f7987806a54c213dc90ac213（=dxgi，三游戏）。

## 第三十批（2026-12-25）：启用 lock_frame 的 OwnSwapchain（XeFG 建链）

- `MGPU_OWN_CHAIN` 现在也读 `mgpu_shim.ini`（原来只读 env）；Wuchang 默认 `MGPU_OWN_CHAIN=1`。
- `dxgi_hook_win.cpp`：把 own-chain（libxess 建链 + 交给游戏）抽成 `own_chain_try()`，并在
  `CreateSwapChain`（v1，UE5.1 实际走的入口）也接上；建链 desc 按 lock_frame proxy_dxgi 形态
  改成无边框（Windowed=TRUE / 去 ALLOW_MODE_SWITCH / STRETCH），全屏模拟。
- 冒烟（Wuchang，Steam 启动）：`dxgi: xefg own-chain init ...` → `dxgi: own chain via XeFG
  (1X real frames, handed to game)` → 游戏到标题页且 Responding（doc 23 的启动闪退未复现）。
- 二进制：fakerFG.dll = (本次构建) —— 见日志/部署核对。

## 第三十一批（2026-12-25）：own chain（XeFG 链）下 Win+Tab 的 ResizeBuffers = E_PENDING

- own chain 已于 Wuchang 生效（`dxgi: xefg own-chain init` → `own chain via XeFG (1X real frames, handed to game)`）。
- Win+Tab 时 ResizeBuffers 不再 INVALID_CALL，而是 `0x8000000A`（E_PENDING，libxess 链在 present 在飞时给的值）。
- 修：`detour_resize_buffers` 的重试块从「仅 INVALID_CALL」改成 `FAILED(hr)`（含 E_PENDING），
  成功（S_OK）即 break；不再对非 INVALID_CALL 触发 no-op give-up。
- fakerFG.dll = f979227565841f46bf562d03cc6ab00e（三游戏同步）。

## 第三十三批（2026-12-25）：生产端 fakerFG 补成完整 FG 后端（XeFG 全程 1X 驱动）

- 设计（按 lock_frame `faker_fg` 的 DLSS-G 输入 → XeFG 输出；生产端**全程 1X**，`set_enabled(false)`，
  只为让游戏处于真 FG 态并提供完整输入，不浪费渲染卡算力）：
  - `include/mgpu/fg/xess_fg_backend.h` + `src/fg/xess_fg_backend_win.cpp`：新增 `XefgFrameTag` 与
    `XessFgBackend::tag_frame()` —— `xefgSwapChainD3D12TagFrameResource`（MV / depth / HUDless / backbuffer rect，
    UNTIL_NEXT_PRESENT）+ `xefgSwapChainTagFrameConstants`（identity view + LH 投影（dinv 交换 near/far）
    + jitter + mvScale verbatim + resetHistory + frameRenderTime）。
  - `include/mgpu/shim/sl_xefg_bridge.h` + `src/shim/sl_proxy_win.cpp`：SL tag lane 每次 publish 时快照
    本帧 MV/dp/HUDless 资源 + 相机（on_constants_impl 的 zn/zf/fov/aspect/inv/reset）+ jitter/mvScale，
    导出 `mgpu_sl_xefg_tag()`。
  - `src/runtime/dxgi_hook_win.cpp`：`feed_xefg_chain(self)`（每次 Present）→ `++g_chain_pid` →
    `g_chain.tag_frame(t, id)` → `g_chain.set_present_id(id)` → 真 Present。
- 二进制：fakerFG.dll = 5ac5483a1f32b48614dc9d2b391ba210（三游戏同步）。
- 冒烟：Wuchang own-chain 启动到标题 `Responding=True`，ResizeBuffers hr=0。

## 第三十四批（2026-12-25）：XeFG 1X 驱动诊断

- `XessFgBackend::enable_log(1)` 启动后在 exe 目录写 `mgpu_xefg_lib.log`（库自身消息）。
- `dxgi: xefg feed id=%u tagged=%d setid=%d last(fp=%u en=%u res=%d)` 每 2s 一行
  （tagged = tag_frame 是否被接受，last = xefgSwapChainGetLastPresentStatus）。
- 冒烟（标题页，无 DLSS-SR）：`tagged=0 setid=1 last(fp=1 en=0 res=0)`；游戏到标题正常。
- fakerFG.dll = caeb354dc6cb2b0f346195ac27139fb9（三游戏同步）。

## 第三十五批（2026-12-25）：XeFG 库报 “Back buffers have outstanding references”

- 开库日志（`mgpu_xefg_lib.log`）后拿到库自己的错：`[xefg/err] Back buffers have outstanding references`；
  同一时刻我们的探测 `backbuffer refs: [0]=2 [1]=1 [2]=1` —— 后缓冲 0 被多持 1 个引用。
- 原因：Wuchang 的 HUDLess 就是 swapchain 后缓冲（bb == hudless）；`tag_frame` 把
  `t.hud` 以 UNTIL_NEXT_PRESENT 喂给 XeFG → XeFG AddRef 了后缓冲 → 它自己的 ResizeBuffers
  直接以 E_PENDING 拒绝（lib 注：outstanding references）。
- 修：`feed_xefg_chain` 在 tag 前比较 `st.hud` 与链的后缓冲（GetBuffer 0..n），相同则**不 tag**
  （日志一次性：`dxgi: xefg feed: hudless == backbuffer -> not tagged`）。
- 另：本次运行确认 `tagged=1`（tag_frame 已被库接受）、`setid=1`、`last(fp=1 en=0 res=0)`。
- fakerFG.dll = 339ef899f52f6701775f44c8a5d3f162（三游戏同步）。

## 第三十六批（2026-12-25）：outstanding refs 仍在 —— GAME_FG_IGNORE 让 Win+Tab 的 eOff 被忽略

- `hudless == backbuffer` 不成立（Wuchang 的 HUDless 是独立 3840x2160 纹理），所以那修没触发；
  Win+Tab 时 refs `[0]=1 [1]=1 [2]=2`（当前后缓冲 +1），库仍报 `Back buffers have outstanding references`。
- 定位：Wuchang 的 `MGPU_GAME_FG_IGNORE=1`（旧 FG-off 配方遗留）把 Win+Tab 的 `SetOptions(eOff)` 当成 on，
  producer 在 FG off 后仍走 stream-colour 统一路径，`g_col_bb`（ComPtr）一直持着当前后缓冲。
- 修：
  - `prod_wuchang_inst.bat`：`MGPU_GAME_FG_IGNORE` 默认回到 0（现在游戏内 FG 真开、后端真驱动）；
  - `MgpuProducerDropSwapchainRefs()` 里也调用 `colour_reset_pending()`（resize 前必定放掉 `g_col_bb`）。
- xess_mfg_producer.dll = 4fc12b5ff4b566c6be139cc0c070d724（三游戏同步）；fakerFG.dll 未变 339ef899…。

## 第三十七批（2026-12-25）：去掉 backbuffer rect tag + 探针加 cur 索引

- 本轮：`GAME_FG_IGNORE=0` 生效后 Win+Tab refs `[0]=1 [1]=1 [2]=2`，库仍报 outstanding references；
  该轮没有 consumer（producer 日志 `no consumer (hb …)`），说明持有者不是 producer 的颜色采集。
- 嫌疑改为 **tag_frame 的 BACKBUFFER rect tag**：generation 关闭（1X）时库可能把被 tag 的
  后缓冲一直持着（等 generation 才放）→ 库自己的 ResizeBuffers 报引用未释放。
- 改：`XessFgBackend::tag_frame` 不再发 BACKBUFFER rect tag（只发 MV / depth / HUDless + constants
  + SetPresentId）；我们的 ref 探针加 `(cur=N)` 当前索引。
- fakerFG.dll = 897d54e433531153764e1c4bd77d1957（三游戏同步）。

## 第三十八批（2026-12-25）：对照 OptiScaler hkResizeBuffers —— 先等 GPU 队列空闲

- OptiScaler `FG_Hooks.cpp` 的 resize 路径要点：
  1) `WaitForFGQueuesIdle()`：对游戏队列 + FG present 队列各 signal 一个 fence 并 wait
     （“Waiting for GPU to finish before resizing buffers”）—— 在调真 ResizeBuffers **之前**；
  2) 保持链 flags（FGXeFGForceBorderless 时去 ALLOW_MODE_SWITCH；DLSSG 强制保留 ALLOW_TEARING）；
  3) `ResizeScope` 持 FG mutex；`fg->IsActive()` 时 `UpdateTarget()+Deactivate()`（先于 resize，成功后再一次）；
  4) 成功后若 borderless-exclusive → `_borderlessPending`，下一个 Present 应用；
  5) `hkRelease` 里对旧后缓冲做引用计数保护（XEFG_RESOURCE_REF_LIMIT / oldBackBuffers）。
- 我们缺的是第 1 条（之前只在 resize 前 reset 我们自己的命令列表，没等游戏队列上的 GPU 工作完成）。
- 改：`dxgi_hook_win.cpp` — 记录建链时的游戏命令队列 `g_game_q`，新增 `wait_game_queue_idle(ms)`
  （signal + fence wait），在 `detour_resize_buffers` 进入时（50ms）和每次重试前（20ms）调用。
- fakerFG.dll = 见部署核对（本轮构建）。

## 第三十九批（2026-12-25）：resize 前后对齐 OptiScaler 的 Activate/Deactivate 序列

- `detour_resize_buffers`：queue idle 等待后、调真 ResizeBuffers 之前，若 own chain 生效则做
  `g_chain.set_enabled(true)` → `set_enabled(false)`（= OptiScaler `fg->UpdateTarget(); fg->Deactivate();`，
  flush 库内挂起的 frame 状态）；
- resize 成功后：`set_enabled(false)` + `set_interp(1)` 再 `notify_producer_resize()`
  （= OptiScaler 成功分支里的 `Deactivate(); UpdateTarget();`）。
- fakerFG.dll = 2d761f166070c06104e7d1e56c55874b（三游戏同步）。

## 第四十批（2026-12-25）：对齐 OptiScaler Dispatch 的门控 —— 仅在游戏 FG 开时喂 XeFG

- OptiScaler `XeFG_Dx12::Dispatch()`：`if (!IsActive() || IsPaused()) return false;` —— FG 关着时**不发**
  TagFrameResource / TagFrameConstants / SetPresentId；`UpdateTarget()` 暂停 10 帧；`SetResource()` 在
  `!IsActive() || IsPaused()` 时对 MV/DP/HUDless 直接 return。
- 我们之前从第 1 帧起每帧都发 SetPresentId（+ tag），FG 关/标题页也在发 —— 这是 OptiScaler 从不做的。
- 改：`sl_proxy` 导出 `mgpu_sl_xefg_fg_on()`（= fake DLSS-G SetOptions 的 enabled 状态）；
  `feed_xefg_chain()`：FG 关 → 不发（首次关闭时 `set_enabled(false)` + 暂停 10 帧）；FG 开 → 继续发；
  暂停计数 >0 时跳过（= OptiScaler UpdateTarget 的 10 帧暂停）。
- fakerFG.dll = 2401d34f5c0f6e8f2987135bf25dcc80（三游戏同步）。

## 第四十一批（2026-12-25）：DLSSG→XeFG 链路细节全量对齐 OptiScaler

- 补上的 OptiScaler 细节（`XeFG_Dx12::Dispatch/Activate/SetResource`）：
  1) FG 开边沿：`SetEnabled(true)` → `SetEnabled(false)`（Activate + Dynamic-MFG 1X 的
     SetGenerationOff 等价；库记录了一次激活但输出仍 1X，不花渲染卡算力）；
  2) 顺序改为 OptiScaler 的 `TagFrameConstants → SetPresentId → TagFrameResource(BACKBUFFER rect)`
     （rect tag 放回 SetPresentId 之后，`XessFgBackend::tag_backbuffer_rect`）；
  3) 常量里的 `viewMatrix` 用相机 basis（sl_proxy 的 V 矩阵，`MgpuSlXefgTag.view/has_view`），
     不再 identity；投影仍 LH（dinv 换 near/far）；
  4) FG 关/暂停期间不发任何 tag/SetPresentId（`g_last_enabled` 初值 false → 启动即 off）；
  5) 状态切换与 resize 成功后暂停 10 个 Present（`g_xefg_feed_pause`，= OptiScaler UpdateTarget）。
- 冒烟（标题页，FG 关）：`fg_on=0` → 0 条 feed；启动/切全屏 ResizeBuffers hr=0；游戏 Responding。
- fakerFG.dll = fc62aa7344cf8b68dbcbb9541e241823（三游戏同步）。

## 第四十二批（2026-12-25）：STRIP=1 仍 outstanding refs → 加 MGPU_XEFG_ACTIVE 诊断开关

- 复核 OptiScaler `Streamline_Hooks.cpp:287-300`：`activeFgInput==DLSSG` 时确实把 `kFeatureDLSS_G`
  从 `featuresToLoad` 删掉（= strip），我们上轮 `wuchang_noplug_fg.bat`（STRIP=1/LOAD_PLUGIN=0）
  实测：仍 `backbuffer refs: [0]=2 [1]=1 [2]=1` + lib `Back buffers have outstanding references`
  ⇒ 持有者与插件无关。
- 新开关 `MGPU_XEFG_ACTIVE=1`（实验）：FG 开时保持 `SetEnabled(true)`（OptiScaler 默认、真 2x），
  resize 时 `SetEnabled(false)`（Deactivate），10 帧 pause 后重新 `SetEnabled(true)`；
  用来判定『1X(enabled=false) 是否就是 lib 拒绝 ResizeBuffers 的原因』。
- 新脚本 `wuchang_xefg_active.bat`（STRIP=1 + LOAD_PLUGIN=0 + XEFG_ACTIVE=1）。
- fakerFG.dll = 9d332bacf31da34f8a5fbb880adc2e6e（三游戏同步）。

## 第四十三批（2026-12-25）：HDR 关键线索 —— 关 HDR 触发同款崩溃

- 用户实测：游戏内关闭 HDR 也触发与 Win+Tab 相同的崩溃；明末提示 HDR 下 FSR 系 FG 失效。
- lock_frame 历史结论（docs/design/FAKER_FG_PORT.md §12.5）：Wuchang 的 HDR 是游戏自实现
  （fmt=24 R10G10B10A2 + SetColorSpace1(G2084/P2020)，绕过引擎开关），走 DWM 合成时
  XeFG 只能出黑；**开 FG 时必须关闭 HDR**。
- 新日志：hook IDXGISwapChain3::SetColorSpace1（slot 38）→ `dxgi: SetColorSpace1(<cs>) -> hr=`，
  用来把崩溃钉在 HDR10<->SDR 色彩空间切换 + ResizeBuffers 上。
- fakerFG.dll = 63cb83c699ff7449bd5774e85710b08f（三游戏同步）。

## 第四十四批（2026-12-25）：consumer 起不来（producer 不发布/无 plan）根因 = quiet 早退跳过 poll

- 现象：HDR off 后 consumer 能拉到 worker（`epoch=6/8 ACTIVE`），但 `stream starve -> 1X colour`；
  producer `no consumer transport plan -> idle`、`pub=0`、`nocon=1`。
- 根因：Wuchang 频繁 `SetOptions(eOff/eOn)`（焦点抖动/自身 FG 重开，日志 `FG off/on` epoch 6→9），
  每次切换都重新武装 `g_fg_quiet_until_ms = +600ms`；`api_present` 的 quiet/`g_resize_pause_n` 早退
  位于 `producer_epoch_sync / tx::poll` **之前** ⇒ 反复早退时 producer 永不 poll plan ⇒ 不 apply、
  不发布 ⇒ 消费端 starve。
- 修（`src/transport/xm_producer_win.cpp`）：quiet / resize-pause 早退分支里仍执行
  `producer_epoch_sync()` → `producer_apply_pending_layout_reset()` → `tx::poll(g_sync)`（+ metrics）。
  quiet 只应跳过 GPU 工作，不能挡住会话/plan 握手。
- xess_mfg_producer.dll = 817de500d18c3336b1f9b8509f22e006（三游戏同步）。

## 第四十五批（2026-12-25）：plan 仍未在 producer 侧生效 —— 加 DfSync plan 字段诊断

- 第四十四批把 poll 放进 quiet 早退后，仍 `prod: no consumer transport plan -> idle`、`pub=0`；
  producer `hs-idle req=0 ack=0`，但 consumer 曾打印 `plan applied by producer: state=1 gen=1`（ack 生效），
  二者矛盾 ⇒ 需确认 producer 看到的 `tp_plan_req` 是否真的非 0（是否同一 DfSync 块/同一实例）。
- 诊断：idle 日志改为
  `prod: no consumer transport plan -> idle (req=… ack=… st=… gen=… ver=… cnt=… crc=0x… hb=…)`，
  直接反映 producer 侧 DfSync 里的 plan 请求/确认字段与心跳。
- xess_mfg_producer.dll = a3f90a70e1e19c20b40e9c05a0aec6ee（三游戏同步）。

## 第四十六批（2026-12-25）：consumer 起不来的真根因 = teardown 后同 req 的 plan 被 poll 早退

- 诊断日志给出决定性数据：producer DfSync 里 `req==ack st=1 gen=1 ver=3 cnt=4`（**plan 已应用**），
  但同时 `prod: no consumer transport plan -> idle` + `nocon=1` + `no consumer (hb 10~15s)`。
- 机制：Wuchang 频繁 FG off/on（焦点/自身逻辑）→ consumer worker 被 supervisor 停掉 → hb 过期 →
  producer `tx::teardown()` 置 `g_ready=false`（按设计保留 `g_plan_req`）；consumer 重新拉起 worker 后
  写入 **同一个 req** → `poll()` 的 `if (req == 0 || req == g_plan_req) return;` 直接早退 → `g_ready`
  永远回不到 true → producer 永不发布 → consumer `stream starve`。
- 修（`src/transport/xm_tx_apply_win.cpp`）：`poll()` 改为 `req==0 || (req==g_plan_req && g_ready)` 才早退；
  当 `!g_ready && req==g_plan_req` 时，若 consumer 心跳新鲜（`hb_consumer_ms` 在 1.5s 内）则**重新应用**同一 plan。
- xess_mfg_producer.dll = 90467041e8fb43f89b703011f575ce87（三游戏同步）。

## 第四十八批（2026-12-25）：teardown 后同 req 重应用改为无条件（1s 节流）

- 第四十七批的“hb 必须晚于 teardown”条件在真机仍不满足：worker 主循环卡在等第一帧，hb 只在
  worker init 写一次（早于 teardown）→ 永不重应用 → 死锁。
- 改：`!g_ready && req == g_plan_req` 直接重应用同一 plan（1 秒节流，避免消费者真缺席时
  apply↔teardown 抖动）。
- xess_mfg_producer.dll = 296ec858219a5b901258f67818ae65ce（三游戏同步；此前一次部署 Wuchang
  目录未落盘导致 preflight MISMATCH，已核对 md5）。

## 第四十九批（2026-12-25）：结构性修复方向 —— 引擎快速切 FG 的软重启（先做 governor 宽限）

- 结论：根因不是单点 bug，而是「FG 态 ↔ 1X 的启停机制」：引擎快速 eOff/eOn 时，旧的
  硬启停（governor 立刻 epoch++ → supervisor 200ms 杀 worker → 冷启动 2-4s）无法适配。
- 设计（向软重启演进，减少对引擎的干涉）：
  1) **brief FG-off 不拆**：governor 对 `SetOptions(eOff)` 加 grace（`MGPU_FG_OFF_GRACE_MS`，默认
     1500ms）：宽限期内 `game_fg/epoch` 不变 → supervisor 的 `still` 仍成立 → worker 不杀、
     producer 不 teardown；期间按 1X 走；超时才真正 off（epoch++ / teardown，现有路径）。
  2) 下一步（尚未做）：worker 在真正 off 时也不退出而进入 1X-pause（对应 OptiScaler
     `Deactivate()+UpdateTarget()`：SetEnabled(false) + 暂停 10 帧，回来时 Activate 重新 SetEnabled(true)）；
     supervisor 只在长时间 idle / game 退出时回收；producer 在 FG-off 期间保持 plan 并继续
     colour-only 发布（已有 stream colour-only 路径），不再 teardown。
- fakerFG.dll = db51c3f21dfa2049bb532dc8e30489fe（三游戏同步）。

## 第五十批（2026-12-25）：软重启落地（第一版完整状态）

- governor 宽限（49 批）：`SetOptions(eOff)` 后 `MGPU_FG_OFF_GRACE_MS`（默认 1500ms）内不递增
  `game_epoch/req_epoch`、不清 `game_fg`；期间链路按 1X 走；超时才真正 off。
- supervisor 宽限（本批，`host_run_win.cpp`）：`!still`（fg off / epoch 变）不再 200ms 杀 worker，改为
  `MGPU_FG_STOP_GRACE_MS`（默认 3000ms）后才 stop；期间 FG 以同一 epoch 回来 → worker 直接续跑
  （不再退出、不再冷启动），producer 的 plan/槽/映射保持，hb 不断 → 无 teardown、无同 req 重应用死锁。
- 全链路在 brief off 期间：producer `api_set_game_fg(0)` 只置 `fg_enabled=0` + quiet 300ms（不 teardown），
  stream colour-only 路径保持 1X 出画；consumer `stream starve -> 1X colour`（XeFG 不生成、interp KEPT）；
  producer 侧 XeFG feed 在 mode=0 边沿 `set_enabled(false)+pause10`，mode=1 边沿 `set_interp(1)+set_enabled(true→false)`。
- 真正长 off（> grace）仍走原路径：epoch++ → supervisor 停 worker → 下次 on 冷启动（含 XeFG 重置）。
- mgpu_vrr_host.exe = 1c50f4eeb836f7d809b406c8fbee50d0（build = bin）；fakerFG.dll = db51c3f2…；producer = 296ec858…

## 第五十一批（2026-12-25）：consumer 心跳从 worker 线程刷新（解开最后死锁）

- 上一轮：consumer epoch=4 ACTIVE、producer 重新 apply+relayout gen 7、consumer 打开新 ring，但
  `hb_consumer_ms` 冻结（present 主循环等第一帧，`host_session_tick` 没跑）→ producer 
  `no consumer (hb …) -> skip` → 不发布 → 主循环更拿不到帧 → 死锁。
- 修：
  1) `host_pipeline_win.cpp` `worker_loop()` 每次迭代刷新 `h.sync->hb_consumer_ms`（PF/capture 线程
     独立心跳）；
  2) `xm_producer_win.cpp` `plan_grace` 2s → 10s（apply 后即 hb 老也先放行发布）。
- 部署：xess_mfg_producer.dll = 4bbb6623bcca3fb4ac973f9ebb9100d0；
  mgpu_vrr_host.exe = 377799eb0f4fa6920ddf84b360e83fac（build = bin，已核对 game 目录 md5）；
  fakerFG.dll = db51c3f21dfa2049bb532dc8e30489fe（未变）。

## 第五十二批（2026-12-25）：quiet 窗口不再丢弃已录制的 frame

- 上轮：plan 已应用（nocon=0）且 hb 正常，但 Wuchang 反复 SetOptions 让 `g_fg_quiet_until_ms` 持续被
  重新武装 → `api_present` 在 quiet 早退里把 `g_pending.valid` 清掉 → `pub=0 skip(pending=1)`
  永不发布（`fg gate: record x30 while gate=0 -> switch to FG on` 说明 record 一直在产出）。
- 修：quiet 早退条件加 `&& !g_pending.valid`（只有空闲帧被 quiet 跳过；本帧已有 record 就继续发布）。
- xess_mfg_producer.dll = 6a8fd0456d2abed836603b6e0e9d9e64（三游戏同步）。
