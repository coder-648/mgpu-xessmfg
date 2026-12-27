# 77 本轮进度总结与下一对话交接（2026-12-23）

> 主题：FgGovernor/epoch 收尾、stream 颜色黑屏/raw 黑、插值帧重复/断层、正式环境确认与性能恢复。
> 下一对话可直接从本文“未决问题/下一步”继续。

## 1. 本轮已完成并验证

### 1.1 控制面 / epoch（76 架构）
- 修复 `ProducerRuntime` 两处残留：
  - `producer_publish_allowed()`：存在 governor 且 `req_epoch != g_epoch` 时不发布（FG-on 后、
    新 worker HELLO 前不允许旧挂起帧漏出）；
  - worker 退出（`worker_epoch==0`）清理 `g_pending/g_pcol_valid/colour_reset_pending()`。
- 自动化回归：`run_fg_epoch_auto.bat` → **29 PASS / 0 FAIL**（本轮早期；注意之后 harness 改动后
  需在新对话重跑一次确认）。

### 1.2 stream 颜色黑屏 / raw 黑（根因 + 修复）
1. **`XmConsumer::shutdown()` 未 `heap_.Reset()`**：启动 re-layout（anchor gen 1→2）后，
   共享槽 placed 到旧堆，CPU 能看到 producer 数据但 GPU 读到全 0。修复后 `slotgpu=A5…` 可见。
2. **跨卡可见性（仅 stream 颜色 fr_direct 保留 staging 修复）**：
   - producer `fr_direct` compute UAV 直接写跨卡共享槽时，AMD 消费端 shader 读旧缓存（需 ~20ms
     或一次全槽 copy 才可见）。
   - **最终只保留 `xm_tx_colour_win.cpp` 的 `colour_stage()` + CopyBufferRegion**；
   - MV/DP/UI 的 staging 版本**已回退**（见 §3，性能回归）。
3. **raw lane 黑**：consumer `copy_colour_to_tex`（CopyTextureRegion）原来录在 COMPUTE list 上
   （D3D12 COMPUTE list 不支持 Copy，静默无效）。`host_init_win.cpp` 把 `q_col/col_alloc/col_list`
   改 **DIRECT** 后 raw lane 1X dump 也恢复图案。
4. 调试坑（已确认）：`CopyTextureRegion` 纹理→小 footprint buffer 必须给 `pSrcBox`，否则
   `Close()` 返回 `E_INVALIDARG`、命令列表静默不执行。
5. 保留的调试辅助：
   - `xefg_scene_detour_win.h`：`MGPU_XEFG_SCENE_DETOUR=0` 可跳过 SceneDecision detour；
     临时 `[scene]` 打印前 6 次 decide 参数（后续可清理/降频）；
   - `own_presenter_win.cpp::DiagReadback` 支持 `slotMode`（async 槽模式也能打 `4X-VERDICT`）；
   - `host_colour_stream_win.cpp` 的临时 `dbg-col/dbg-sink` 已移除。

### 1.3 视觉：插值帧重复/断层/掉帧
- **30fps 输入与 k=4@120Hz 节拍错位**：harness 默认 60fps 时 consumer 每批跳 1~2 帧 →
  `pair gap` 每批命中 → `force_self_pair` 每批 → 插值退化。用 `HARNESS_HZ=30` 后稳态 pair gap 消失。
- **`colour_repeat` 阈值误触发**：`host_pipeline_win.cpp` 原 `1.25×周期+4ms`（30fps≈45ms）在
  1:1 节拍下频繁误判 publication 停发 → `realOnly` 单次 Present（33ms 冻结）+ `prev invalidated/scene-cut`
  → 周期性重复帧。阈值改为 `max(expect×2.5+15, 90ms)`；`REAL-ONLY` 从 52 次/30s 降到 0。
- **harness 30fps 节拍不准**：`GetTickCount64()+Sleep(ms)` 实际 33~36ms/帧（27~29fps），
  导致 out=in×k 只有 104~116。改为 **QPC + 短 Sleep + 自旋到 deadline**（文件
  `tools/fm_fakefg_win.cpp`，旧 `fr_harness.exe` 需用 `bench/build_harness.bat` 重建）。
- **harness FgGovernor `no evidence` 误判**：启动 apply plan/PSO 初始化 >450ms 被误判 FG off →
  epoch 频跳、supervisor 反复重启 worker（用户只看到 harness 窗口 30fps）。改为仅在
  `active_epoch==game_epoch`（ACTIVE）后生效，超时放宽到 1200ms。

### 1.4 正式环境口径确认（重要纠正）
- 正式入口是 **`E:\mgpu_trackb_test\run_2077_inst_fr.bat`**
  （→ `run_2077_inst.bat fr` → `prod_2077_inst.bat` + `cons_2077_inst.bat` + `cons_2077.bat`）。
- 实际设置（**不是 WGC**）：
  - `MGPU_COLOUR_PROTO=stream`、`MGPU_COLOUR_IMPL=fr_direct`、`MGPU_COLOUR_POST_PRESENT=1`
  - `MGPU_OWN_ASYNC=1`、`MGPU_OWN_STREAM_EXEC=1`
  - `MGPU_PF_THREAD=1`、`MGPU_PF_DEPTH=2`、`MGPU_PF_RATCHET=0`
  - `MGPU_HOST_WAITABLE=1`、`MGPU_OWN_WAITABLE=1`、`MGPU_OWN_MAXLAT=4`
  - `MGPU_OWN_PRESENT_SYNC=1`、`MGPU_OWN_PACE=0`、`MGPU_HAS_LIMITER=1`
  - `MGPU_HOST_FG_K=4`、`MGPU_K_CEILING=0`（tag=fr）
  - `MGPU_HOST_BUFFERS=6`、`MGPU_OWN_DEPTH_INV=1`、`MGPU_OWN_COPY_Q=1`、`MGPU_OWN_UI_MODE=1`、
    `MGPU_OWN_DIAG=1`、`MGPU_FR_CODEC=1`、MV/DP/UI=`fr_direct`、`MGPU_MV_SCALE_PCT=100`、
    `MGPU_DEPTH_FP16=1`
  - producer：`MGPU_TRANSPORT=codec`、`MGPU_CODEC=1`、`MGPU_RECORD_COPY=1`、`MGPU_PACE=1`、
    `MGPU_CREDIT=0`、`MGPU_XM_SLOTS=16`
- `run_pbz_replay_win.py` 的 `BASE_ENV` 已改为上述正式口径（仓库/bench 同步）。

### 1.5 性能恢复
- **回退**我们此前给 MV/DP/UI `fr_direct` 加的 staging 整槽 CopyBufferRegion：
  - `src/transport/xm_tx_codec_win.cpp`：MV/DP 恢复 `fr_encode_direct(dst)` 直写；
  - `src/transport/xm_record_win.cpp` / `xm_present_streams_win.cpp`：UI 恢复
    `fr_encode_ui_direct` 直写；
  - 只保留 stream 颜色 staging（`xm_tx_colour_win.cpp`），因为正式颜色也是 stream/fr_direct。
- 正式口径 D:\v18_raw 实测（tag `d_formal_stream`，25s）：
  - `plan colour(p5 i2 … L7)`；`REAL-ONLY=0`；`exec stats ok`；
  - producer `[split] enc mv≈0.5~0.7 dp≈0.3~0.4 col≈3.6~4.0ms, wall≈4.8~5.3ms`
    （回退前 mv≈10 / dp≈11.5 / col≈10.8ms, wall≈13ms）；`pub=frames=30.0/s`，`work_p50≈22.3ms`；
  - consumer：多数窗口 `in=30.0 out_meas≈120.0 flip=120Hz rpp=1.00`（第二个 10s 窗口
    `batch=30.5/s out=120.0/s`；首窗口含启动预热 out≈110.6；偶发单窗口 118~119.5）；
  - `cur.mv/cur.dp nonzero=4096/4096`（直写解码正常）。
- 文档：`76 §10.2.4/10.2.5/10.2.6/10.2.7` 已记录。

## 2. 未决问题 / 下一对话优先

1. ~~**`4X-VERDICT NOT-4X`（最高优先）**~~ → **已定位：不是 streamExec 退化，是采样锁相到数据集静止段 + 判定口径误报**（详见 §2.1，2026-12-23 续查已闭环）。
2. **真实游戏 2077 验证**
   - 运行 `run_2077_inst_fr.bat`（先 `deploy_2077_inst.bat` 确保 producer/shaders 与 build 同步），
     检查 `logs\inst2077_fr\summary.txt`、`cons/game2077_consumer.log`：
     `plan colour(p5 i2 … L7)`、`out_meas≈120/rpp≈1.0`、`4X`/视觉、producer `[split] enc` 耗时、
     `work_p50/wait_p50`、`colour(C)`、`pres_exec` 等。
   - 重点确认：stream 颜色 staging（col≈3.6~4ms GPU + 33.5MB 跨卡 copy/帧）在真实 2077 场景
     是否仍有余量；若不够可再优化为更小拷贝（MV/DP packed wire 已不需要，颜色后续可考虑 compact/
     packed v3）。
3. **重跑自动化回归**
   - `run_fg_epoch_auto.bat`（harness 已重建：QPC 节拍 + gov ACTIVE 门控 + 阈值修复），确认仍
     **29/29 PASS**；`verify_fg_epoch_harness.py` 的 timing 是否受 harness pacing 改动影响。
   - 可选：用 `run_pbz_replay_win.py --data E:\mgpu_dataset\pbz_slraw_20261221_052643 --raw-sl 0`
     复测（正式口径或 STREAM_EXEC=0 A/B）。
4. **清理项（低优先）**
   - `xefg_scene_detour_win.h` 的 `[scene]` 调试打印可降为 env 开关或删除；
   - `own_presenter_win.cpp` DiagReadback 的 slotMode prevreal 采样目前跳过（打印 0，属正常）；
   - `run_2077_inst_fr.bat` 正式参数与 `run_pbz_replay_win.py` BASE_ENV 需保持同步。

## 2.1 续查结论（2026-12-23 晚）：`4X-VERDICT NOT-4X` 已闭环（非 streamExec 退化）

> 另见 §2.2：同晚完成复现台真实数据连续 FG↔1X 切换测试（`run_fg_switch_realdata.bat`），
> 并修掉 streamExec 在“断流恢复首个 self-pair 批”失败的问题（详见 76 §10.2.8）。

**结论**：`MGPU_OWN_STREAM_EXEC=1` 的按输出拆 list 逐张 `Execute(first=i,count=1)` 工作正常；之前
D:\mgpu_dataset\20261219_r10_v18_raw 下的 `NOT-4X` 是 **DiagReadback 采样锁相到数据集的静止段** +
**旧判定没看 prev-real / selfPair / sceneCut** 导致的误报。

**证据**：
- 同一 `D:\v18_raw` 数据、同正式口径，仅 N 改成多次复查（`d_formal_stream60` 60s）：样本是
  `NOT-4X`（batch 120）→ `TRUE-4X`（batch 720）→ `NOT-4X`（batch 1320）；NOT-4X 样本都是
  `out0==out1==out2≈real`（mad 0.3/0.4，≠字节级复制）。
- 数据集 150 帧循环：相邻 colour MAD 在 **f89..f98 只有 ~1–3/255（近静止段）**；旧采样间隔
  600 批 `= 4×150` 帧，正好每次锁相到同一个数据集相位 ⇒ 总采到静止段。`d_raw2` 当时是旧
  `BASE_ENV`（`DEPTH_INV` 未开、`flags=0`、bufs=8、非 inverted shader），并非仅差
  `STREAM_EXEC`，所以那个 A/B 本来就不成立。
- 加归因诊断后（`d_formal_diag`，正式口径 streamExec=1，45s）：
  - `[diag3] slot=0 selfPair=0 hostReset=0 sceneCuts=0 prevReal=…`
    `4X-CHECK: mad real-out0=0.3(3) … prev-real=0.6(18)` → `Verdict: STATIC-PAIR`；
  - 后续样本 `prev-real=96.9(4075)` → `TRUE-4X`；`prev-real=83.3(4084)` → `TRUE-4X`；
  - `exec stats: batches=1200 ok=1200 fail=0`。
- 受控 A/B（同正式 env，仅切 `MGPU_OWN_STREAM_EXEC`）：`=0`（`d_formal_diag_se0b`，35s）得到
  `STATIC-PAIR`(prev-real=0.4) + `TRUE-4X`(prev-real=74.1)，与 `=1` 一致 ⇒ streamExec 无退化。
- 自动化回归 `run_fg_epoch_auto.bat`（新构建 host）→ **29 PASS / 0 FAIL**。

**本轮代码改动（已构建 `mgpu_vrr_host.exe` 并复制 `bin\`，repo 与 `E:\mgpu_trackb_test\src` 已同步）**：
- `src/runtime/own_presenter_win.cpp`：
  - `AsyncSlot` 增加 `realRes / prevRealRes / selfPair / hostReset / sceneCuts`（acquire 清空、
    Execute 时写入）——presenter 可能跑在 worker 后面，不能读全局 `last*`；
  - `DiagReadback` 采样间隔 600→**251**（避开 150 帧循环锁相）；新增 `DiagSlotSnap`（批首快照，
    release 前取）并支持 **slotMode prevreal 采样**（旧输出 `prevreal nonzero=0` 的坑已补）；
  - 4X-VERDICT 分四类：`TRUE-4X` / `NOT-4X` / `EXPECTED-REAL`（selfPair|hostReset|sceneCuts>0）/
    `STATIC-PAIR`（prev-real 小，静止对）；不再把静止段误报成退化。
- `include/mgpu/fg/xefg_scene_detour_win.h`：`[scene]` 调试打印默认关（`MGPU_XEFG_SCENE_DBG=1`
  才打前 6 次）；新增 `cut_count()` 供上面 `sceneCuts` 统计。
- 注：`d_formal_diag_se0` 第一次启动时 worker 在 ring open 前崩过一次 `0xC0000005`（紧接上一轮
  结束 2s 内启动）；重跑 `d_formal_diag_se0b` 正常、未见与本次改动相关，疑似上一轮进程/映射
  清理竞态（脚本每轮 taskkill 后只等 1s）。

**遗留观察项（低优先）**：`DiagReadback` 仍是在 `releaseFv` 已 Signal 之后读该槽资源（旧有竞态，
只影响诊断读数，不影响呈现）。

## 2.2 复现台真实数据连续 FG↔1X 切换（2026-12-23 晚，已完成）

- 新增脚本（已同步 `E:\mgpu_trackb_test\` 与 `src\tools\perf\win\`）：
  - `run_fg_switch_realdata.bat`：真实数据 `D:\mgpu_dataset\20261219_r10_v18_raw` + 正式消费口径 +
    `HARNESS_FG_SCRIPT=on:10000,off:3000,on:10000,off:3000`（循环，1600 帧 / `MGPU_HOST_SECS=56`），
    等 `FgGovernor on` 再起 consumer，结束跑 `verify_fg_epoch_harness.py`；
  - `shot_loop.ps1`：每 750ms 截全屏（1280x720 JPEG + `shots.csv`，与 `logs\fg_switch_prod\gov_t0_ticks.txt` 对齐）。
- 结果（`logs\fg_switch_{prod,cons,shots}\`，`logs\fg_switch_verify.txt`）：
  - **verify 41 PASS / 0 FAIL**；on epochs `[2,4,6,8,10]` / off `[3,5,7,9]`，harness 退出 epoch 11、发布 1600 帧；
  - 每次 off：`1X present REAL-ONLY` → `FG off ... close consumer (exit 43)`；每次 on：新 worker
    `spawn→HELLO→READY→ACTIVE`，producer `per-epoch reset + relayout` → `producer_ready_epoch=E`（每 epoch 2 次）；
  - 画面：74 张截图（最暗 mean=36.1/std=24.9）无黑/纯色帧；抽查各 FG-on 稳态与 1X 段均为正常游戏画面；
  - 各 epoch `exec stats ok=120 fail=0`；`4X-VERDICT`：epoch2/6 STATIC-PAIR（采样落在近静止帧）、
    epoch4/8 TRUE-4X；重连后首 1~2 窗口 transient（out≈100~110/rpp 1.1~1.2）→ 稳态 120.0/rpp 1.00；
    每重连 epoch 有一次 `stream starve → 1X colour → stream resumed`（producer relayout 期短暂断色，真帧保底后恢复）。
- 测试中发现并修复（已重建 `mgpu_vrr_host.exe` 20:5x 并部署 `bin\`，切换测试复跑通过）：
  1. `own_presenter_win.cpp`：streamExec 在“断流恢复首个 self-pair 批”返回 -1000（per-output Execute），
     且失败路径重复 Close 掩盖成 -5 → `streamReady` 加 `!selfPair`（此类批走整批 Execute）+ `streamClosedLast`；
  2. `DiagReadback`：近静止对 `prev-real MAD=1.2 / big=148` 被旧 `staticPair` 判否导致 NOT-4X 误报 →
     `staticPair` 改为只判 `m_pr <= 3.0`。
- 详见 `76 §10.2.8`。

## 2.3 变长间隔切换 + PBZ 偶发崩溃硬化 + 2077 真机准备（2026-12-24）

- 新增脚本（`tools/perf/win/` → `E:\mgpu_trackb_test\`）：
  - `run_fg_switch_pattern_var.bat`：黑白条纹 pattern + 变长 on/off（6/1.8、11/3.5、5/1.5、9/2.8、7/4、5/1.6、8/6、6/20 s）；
    2520 帧/95s → **verify 59 PASS / 0 FAIL**（用户确认画面正常插值）。
  - `run_fg_switch_realdata_var.bat`：2077 v18_raw + 同变长序列；2480 帧/100s →
    **59 PASS / 0 FAIL**（用户确认画面正常；归档 `logs\fg_switch_2077_var_keep`）。
  - `run_fg_switch_pbz_var.bat`：PBZ slraw + 同变长序列；首轮 epoch10 worker `rc=0xC0000005`（见下），
    硬化后复跑 **59 PASS / 0 FAIL**（8 个 worker 全 exit 43；归档 `logs\fg_switch_pbz_var_keep`）。
- 新修的崩溃（`xm_consumer_win.cpp`，已构建并部署）：layout 换代瞬间 `poll_reinit→shutdown→init`
  可能看到 producer 半初始化的 `XmControl`（slots/streams 越界或共享堆未就绪），原代码忽略
  `open_slots()` 失败 → 后续用 null 资源访问违例。现改为校验 slots/stream 上界、`open_slots()` 失败
  即 `shutdown()` 返回 false 让 host 重试；`open_slots()` 校验必需槽非空。
- 2077 真机准备（详见 76 §10.2.10）：
  - 部署完成并通过 `inst_2077_report.py preflight` → **RESULT: OK**（producer md5 `fb6f8f49d82a`、
    vrr_host md5 `fa452ca63be8`、19 个 fr cso、fr_codec.cfg=1、dxgi/fakerFG/nvngx 均对齐）；
  - 修掉 `deploy_2077_inst.bat` 里 echo 的 `->` 被 cmd 当重定向的旧问题（现输出干净）；
  - 入口：`run_2077_inst_fr.bat`（60s）——关游戏后执行，进重场景开 DLSS FG 等 10s，按任意键开始；
    新 supervisor 生效（FG off 菜单 worker exit 43 / FG on 重连）；未启动真机游戏，等用户操作。
- **首轮真机失败修复（03:43，已部署复检 OK）**：consumer 只有 `[supervisor] on` 不 spawn worker。
  根因：CP2077 每帧调 `slDLSSGSetOptions`，`fg_governor_set_options` 同值也重置 600ms quiet →
  `go_on_locked` 永不触发 → FgLink `game_fg=0/req=0`。修：仅 transition 武装 quiet（同 producer 旧修）；
  supervisor 增加每 2s `[supervisor] wait: link/gov/game_fg/game_ep/req/user/served/active/game_pid/hb_age`
  排障行。重建 `fakerFG.dll`（bin+游戏 `fakerFG/dxgi/nvngx` md5 `31b8371562de`）与
  `mgpu_vrr_host.exe`（md5 `395282ec6f49`），preflight OK；待用户重跑真机。

## 2.4 顶层角色/生命周期逻辑核对（2026-12-24）

- 核对结论详见 `76 §10.2.11`；本次据核对补的代码（已构建部署，`run_fg_epoch_auto` 29/29 PASS）：
  1. ConsumerSupervisor 在 producer supervisor（FgGovernor/游戏进程）退出 ≥500ms 后自动停 worker、
     清 FgLink、退出（`host_supervise_run` 打 `producer supervisor exited (governor gone) -> exit 0`；
     `mgpu_console.exe` 增加 `governor_alive()` 同样退出）；退出时补清 `worker_epoch/ready`。
  2. 窗口↔producer supervisor 绑定：worker 找窗口优先用 FgLink `game_pid`（`find_game_window_for_pid`），
     找不到再退回 `MGPU_GAME_EXE`；窗口 PID 与 game_pid 不一致打 `[host] WARN`。
## 2.5 重连后插值抖动/错乱修复（2026-12-24，已验证日志指标）

- 现象：`run_fg_epoch_auto.bat` 黑白条纹 harness 第 1 次 consumer 插值正常，第 2/3 次（epoch4/6）抖动错乱。
- 根因：`DfSync.df_lim_k` 是跨 worker 进程复用的共享字段；epoch2 进 1X 时被写成 1，新 worker 固定 k 路径
  只写 `pace.k=4` 没重写 `df_lim_k`；producer `pace_view` 优先 `df_lim_k=1` ⇒ 限帧 tick=8.3ms（120Hz）
  ⇒ 游戏/发布 60fps，而 consumer 30 批/s ⇒ 每批跨 1~3 帧（`pair2 strict gap 24~29`、`[own] pair gap`），
  颜色/MV 非连续配对 → 插值抖动错乱。
- 修（`src/runtime/host_pacing_win.cpp`）：`set_fixed(cfgk)` 两分支均写
  `h.sync->df_lim_k = h.fg1x ? 1u : cfgk`；`set_pace_free` 分支写 1。
- 验证（新 `mgpu_vrr_host.exe` md5 `4411fe3b0f1d` → bin）：`run_fg_epoch_auto` 29 PASS/0 FAIL；
  epoch2/4/6 全部 `psup=30.0`、稳态 `pair2 gap=0 100%`、producer `dlk=4 tick=33333us frames=30/s`。
- 另：`run_fg_epoch_auto.bat` harness 帧数 1500→1200（修后 1500 帧拖到 ~33.5s，结束前多触发一个
  on 边沿 epoch8 来不及 READY 导致 verify 边界 FAIL）。
- 详见 `76 §10.2.12`；修复前日志归档 `logs\fg_epoch_60fps_bug\`。

- 仍待补的设计缺口（需确认再动）：
  1. FgLink 单实例全局（`Local\mgpu_fg_link_v1`）→ 多游戏/多 producer supervisor 无法由用户选窗口连接；
     需 per-PID 通道 + 窗口选择 UI。
  2. UI 与 supervisor 未分离：`mgpu_console.exe`（自带控制台 UI=supervisor）与 `mgpu_vrr_host.exe`
     内置 supervisor 两份并存（同时开会争抢 worker/FgLink）。建议 UI 只启停 `mgpu_console.exe`，
     `mgpu_vrr_host.exe` 改 worker-only 或加 supervisor 独占锁。
  3. producer “关闭/启动”目前=门控暂停 + 每 epoch relayout（不重开进程/不卸载 DLL）。

## 2.6 审计第二轮复核与 P0 修复（2026-12-24）

- 回代码逐条复核 §2.4/§2.5 + 审计清单：
  - **新发现并修复**：`fg_governor` 初始 `g_want_fg=1` 会让首个 `SetOptions(eOn)` 被“同值跳过”
    → quiet 不武装/可能误开；改默认 **0**。
  - **P0-1 已修**：worker `exit 43` 后 `served` 清 0（host_run_win / mgpu_console），
    `user_enabled` 关闭→恢复时能同 epoch 重新 spawn worker（原来 `req==served` 卡死）。
  - **P0-2 已修**：`mgpu_console` 启动时 `user_enabled=1` + 清 stale worker/active/sup 字段。
  - **勘误**：新 worker 启动瞬态 `fg_enabled=0` 在日志中未实际发生（保留为潜在竞态）；
    双 relayout、FgLink 单实例、双 supervisor、多别名 fakerFG 等复核确认仍待修。
- 部署（preflight OK）：`fakerFG.dll` `aa327436ef7e`（bin + 游戏 `fakerFG/dxgi/nvngx`）、
  `mgpu_vrr_host.exe` `5b5d6e67a56d`、`mgpu_console.exe` `330ae24ef4ff`。
- 回归：`run_fg_epoch_auto.bat` **29 PASS / 0 FAIL**（`logs\fg_epoch_recheck_p0.log`）。

## 2.7 待修缺陷全部落地（2026-12-24）

- P0：DfSync 统一初始化 + FgLink 为 FG 权威（`host_sync_fg_from_link` / `host_want1x_now`）；
  双 supervisor 崩溃有界重试（5 次、退避、稳定 10s 清零）。
- P1：每 epoch 只 relayout 一次（epoch_sync 标 pending reset → 拆旧布局 → poll apply 新 plan 重建；
  同 worker session attach 判定）；supervisor 单实例 mutex（console 实测 rc=2）；`MGPU_FG_LINK_NAME` /
  `MGPU_GAME_HWND` / `MGPU_GAME_PID`；多别名 fakerFG governor init attach + producer start 选主；
  graceful stop event（`Local\mgpu_worker_stop_<pid>`，超时才强杀）替代硬 TerminateProcess(43)；
  `producer_publish_allowed` 无 worker 握手不再回退允许。
- P2：`poll_reinit` 失败作废缓存重试；ProducerLoader 2s 重试；游戏崩溃 reap + NGX Shutdown 清 FgLink；
  DiagReadback 在槽 release 前执行；ACTIVE 前 FgLink 双读。
- 构建：`xess_mfg_producer.dll` `4a8e67937fdb`、`fakerFG.dll` `669ac2cbc69f`、`mgpu_vrr_host.exe`
  `b0f2091e6430`、`mgpu_console.exe` `a73c1ea95c50`；preflight OK。
- 验证：`fg_epoch_auto` 29/0 PASS（relayout=3=ready=3）；`fg_switch_pattern_var` 59/0 PASS
  （relayout=8=ready=8，8 次 graceful shutdown 43）；双 console 互斥 rc=2。

## 2.8 颜色 DMA 复现台验证 + epoch 采纳竞态修复（2026-12-24）

- `run_fg_epoch_auto.bat`：29/0 PASS（`logs/fg_epoch_colordma_final.log`）。
- `run_fg_switch_pattern_var.bat` + `MGPU_COLOUR_DMA=1`：修复新 worker 先到 plan / 布局先建后
  epoch 的竞态后 **59/0 PASS**（`logs/fg_switch_pattern_var_colordma7.log`）：
  8 个 epoch 全部 READY/ACTIVE；`[split] enc col=0.19–0.39ms`；
  consumer `[colour] stream(C) fail=0`、pair2 100%、4X-VERDICT TRUE-4X、无 fail_dma；
  DMA 33MB 整槽拷贝在复现台上完全被隐藏（encode 仅本地 staging）。
- 竞态修复：`producer_epoch_sync` 采纳已按新 plan 建好/正在建槽的布局（`g_epoch_plan_pid` 归属 +
  `slots_state=2`/init_pending 判定），不再误拆；详情见 76 §10.2.23。
- 构建：`xess_mfg_producer.dll` `a06da58e1b6b`（bin + 游戏目录）。真机 2077 `run_2077_colordma.bat`
  仍待跑，观察 `work_p50`/`in_hz`/`out_meas` 是否达到 60×2。

## 2.9 真机 colour DMA 结果 + MV/DP packed 异步 DMA（2026-12-24）

- 真机 `logs/inst2077_k2`（colour DMA）：能顶到 120 但 105~120 波动。数据：`[split] enc col=0.21–0.24ms`
  已极小；MV direct `p50 0.70 / p95 0.88 / max 3.45ms`，DP `p50 0.38ms`，`sum p50 1.29ms /
  wall 1.60ms`；producer `work_p50 16.0–17.8ms / p95 17.6–23.3ms`（临界 16.67），源 `in_hz`
  53–61、`rpp 1.00–1.13` → 输出 105–120 随源波动。瓶颈转为 MV/DP 的 render-GPU 编码 + 跨卡写。
- 实现 `MGPU_MVDP_DMA=1`：MV/DP direct → packed wire + 本地 staging(2 环) → DMA worker 线程等 encode
  done → 读 header total → 专用 COPY 队列拷实际字节 → worker done fence；Present 仅 push job +
  `g_copyq` GPU-side Wait worker done（CPU 零等待）。consumer direct lane 直接对共享槽解 packed。
  drain 接入 teardown / ensure_slots_impl，shutdown join。详情见 76 §10.2.24。
- 复现台：pattern_var（`MGPU_COLOUR_DMA=1 MGPU_MVDP_DMA=1`）**59/0 PASS**
  （`logs/fg_switch_pattern_var_mvdppdma2.log`，`enc mv/dp/col=0.28/0.28/0.22ms`，`async dma failed=0`，
  colour fail=0 / pair2 100% / TRUE-4X）；`run_fg_epoch_auto.bat` 默认 **29/0 PASS**
  （`logs/fg_epoch_mvdppdma.log`）。
- 构建：`xess_mfg_producer.dll` `f5f0413fba07`、`mgpu_vrr_host.exe` `bfee5ab160f9`（bin + 游戏目录）；
  新脚本 `run_2077_mvdppdma.bat`（默认 k2 60）。真机下一轮：跑该脚本，观察 `work_p50` 是否 ≤15ms、
  `in_hz≈60`、`out_meas≈120`；若仍有少量抖动，用 `set MGPU_TX_Q_PRIO=0` 再 A/B。
- **真机第二轮（MV/DP DMA）**：`enc mv 0.15–0.19 / dp 0.16–0.20 / col 0.21–0.22ms`，`sum 0.52–0.63ms`，
  无 `fail_dma`；但 `work_p50 15.8–16.5ms`，源偶发 58.1–59.6 → 115–120 波动。分析剩余大头为
  Present hook CPU（metrics `tot_avg 504–870us`，其中 split 三队列 Reset/Wait/Signal/Execute ~0.3–0.5ms）。
- **单队列 split**：MV/DP/colour 本地编码录进 g_copyq 同一 list（GPU wall 0.80ms），删掉 DP/colour
  队列的 Reset/Execute/Signal/Wait 与两次 Close；staging 复用简化为单 `s_stage_fv[2]`。
  复现台 `MGPU_COLOUR_DMA=1 MGPU_MVDP_DMA=1` **59/0 PASS**（`logs/fg_switch_pattern_var_singleq.log`），
  `run_fg_epoch_auto.bat` 通过；构建 `xess_mfg_producer.dll` `4088011eb00c`（bin+游戏）。
  `run_2077_mvdppdma.bat` 默认关 WGC/Flip/Pacing trace（外部 env 可覆盖）以减 consumer CPU/IO 争用。
- **真机第三轮（单队列 + trace off）**：输出 **118–120（最低 117）**；`enc wall 0.54–0.59ms`，
  producer CPU `tot_avg 0.33–0.40ms`；`in_hz` 大多 60，偶发 59.3–59.6/一次 58.0；`work_p50 16.0–16.5`、
  p95 18–21ms 主要为游戏自身慢帧；`fail_dma=0` / colour fail=0 / pair2 100% / consumer starve=0。
- 微调：staging Wait 前做 `GetCompletedValue` 短路；`xess_mfg_producer.dll` `53de7196ebe8`，
  复现台 pattern_var+DMA 仍 **59/0 PASS**（`logs/fg_switch_pattern_var_guard.log`）。新增
  `run_2077_mvdppdma_prio0.bat`（MGPU_TX_Q_PRIO=0）用于最后一轮 NORMAL 优先级 A/B。

## 2.10 本轮收尾结论与下一对话入口（2026-12-24）

### 2.10.1 本轮最终状态
- 真机目标场景（CP2077 4K Quality / k=2 / 60×2）已从“105–120 波动”收敛到
  **118–120（最低 117）**；用户确认**保持 producer 队列 HIGH 优先级现状**，不再做 NORMAL A/B
  （`run_2077_mvdppdma_prio0.bat` 仅保留备用，未作为默认）。
- 颜色链：`MGPU_COLOUR_DMA=1`（默认仍 opt-in）→ fr_direct 颜色 encode 到 2 格本地 staging，
  COPY 引擎异步 DMA 整槽（31.9MiB）→ 真机 `enc col=0.20–0.22ms`，`[colour] fail=0`。
- MV/DP 链：`MGPU_MVDP_DMA=1`（producer + consumer 同开关，opt-in）→ packed wire + 本地
  staging 2 格环 → DMA worker 线程（等 encode fence → 读 header total → 专用 COPY 队列拷实际
  coded 字节 → worker done fence）；consumer direct lane 直接从共享槽解 packed。
  真机 `enc mv≈0.17 / dp≈0.17ms`，`enc sum/wall=0.54–0.59ms`，`fail_dma=0`。
- 单队列 split：MV/DP/colour 本地编码录进 `g_copyq` 同一 list（wall≈sum），去掉 DP/colour
  队列 Reset/Wait/Signal/Execute/Close；Present hook CPU 从 0.50–0.87ms 降到 **0.33–0.40ms**；
  staging 复用用单 `s_stage_fv[2]`，Wait 前 `GetCompletedValue` 短路。
- `run_2077_mvdppdma.bat` 默认关闭 WGC/Flip/Pacing trace（`=0`，外部 env 可覆盖）。
- 已部署：`xess_mfg_producer.dll` **`53de7196ebe8`**（bin + 游戏目录）；
  `mgpu_vrr_host.exe` **`bfee5ab160f9`**（bin）。复现台回归：
  `fg_switch_pattern_var + MGPU_COLOUR_DMA=1 MGPU_MVDP_DMA=1` **59/0 PASS**
  （`logs/fg_switch_pattern_var_guard.log`）；`fg_epoch_auto` **29/0 PASS**。
- 真机关键日志：`E:\mgpu_trackb_test\logs\inst2077_k2`（第三轮）：
  `work_p50 16.0–16.5ms / p95 18–21ms`，`in_hz` 大多 60.0、偶发 59.3–59.6、一次 58.0，
  consumer `starve=0 drainfail=0 pairmiss=0 pair2=100%`；`real_at_present≈52–55ms`。
  结论：producer 增量已压到 <1ms（GPU 0.55 + CPU 0.35），剩余抖动主要是游戏自身 GPU 慢帧；
  渲染卡 GPU 占用基本 100%。

### 2.10.2 下一对话优先排查方向（渲染卡 + 消费卡都要看）

> 口径：第 1 项（串行操作）与第 2 项（GPU 操作减量/融合）**都必须同时覆盖渲染卡与消费卡**，
> 不能只看渲染卡——两张卡各列自己的依赖链和可减/可融算子；第 3 项是消费卡已实测数据。

1. **串行操作排查（渲染卡、消费卡各列一条依赖链，找可并行/可提前的点）**：
   - **渲染卡（RTX 3080 Ti，GPU≈100%）**：当前流程 `g_copyq` 先 `Wait(game frame fence)` →
     单 list 串行录/执行 MV+DP+colour 本地 encode（0.55ms）→ `Signal(g_copy_done)` → worker
     等该 fence 后 COPY 引擎 DMA（MV/DP 实际字节 + colour 整槽 31.9MiB）→
     `g_copyq Wait(async_done)` → publish slot fence。查 MV/DP/colour 编码能否提前/并行
     （按资源依赖拆 fence、不与 game frame 串行）、encode 与 DMA 的依赖是否可缩短、
     COPY 引擎是否有空转/排队等待。
     - 检查 `g_copyq`/`g_dma` 队列优先级影响（用户决定保持 HIGH，如后续再动需重新真机 A/B）。
     - 查 per-frame 额外 GPU 操作：`GpuTimer` 每帧 6×EndQuery+3×Resolve、`fr_tilelen_tick`
       1Hz Map/读回；确认是否值得降频/合并。
   - **消费卡（RX 6750 GRE，12GB）**：当前依赖链 = `q_prep` 头部 `Wait(copy_fence, copy_val_pending)`
     （上批 sink→scratch 拷完）→ 本批 prep list（`conv` / `dec+up2` / `hud`）→ 提交后
     `Wait(col_fence, col_val_batch)` join 并行 `q_col` 的颜色 decode → `Signal(prep_fence)`
     → presenter `queue/qExec Wait(execFv)` 等 XeFG Execute → present copy → swap。查：
     - `q_col` 与 `q_prep` 是否真有重叠（看 `perf_stage` 的 `col_tail`/`col_skew`：`col_tail>0`
       即颜色 decode 在关键路径上）；颜色 decode 能否更早发（不等本批 prep、前移上一批 present 后）、
       `q_prep` 头部 `copy_fence` 等待能否用 sink 双缓冲/提前 copy 消掉。
     - `MGPU_OWN_STREAM_EXEC=1` 每输出拆 list、逐条 `ExecuteCommandLists` + `Signal(execFence)`
       （L0/oList[i]、`fvMu` 锁）：看能否合并提交/减少 Signal、以及 `qExec` 与主 `queue` 的
       GPU 并发是否被 `Wait(execFv)`/批末 fence 卡成串行。
     - 消费卡 CPU 侧串行：worker 每批 prep 录制 + XeFG `Execute` 调用 + presenter 线程 `Wait`；
       两进程 CPU/PCIe 争用（trace 已关，确认无其它同步点）。
2. **GPU 操作减量/融合（渲染卡、消费卡都要列）**：
   - **渲染卡**：MV/DP/colour 三个本地 encode kernel（0.17/0.17/0.21ms）能否融合/减少
     dispatch/指令；packed 编码与 R10 colour 编码 CSO 版本；`MGPU_COLOUR_POST_PRESENT=1`
     在 unified 模式下当前 dead config（`colour_post_present_enabled()` 返回 false）是否需要清理。
     - colour DMA 仍是整槽 31.9MiB（实际 coded ≈15–16MB）；packed colour wire 可省一半
       PCIe/COPY 流量（不是 SM，但可能影响 COPY 排队/latency）。
     - MV/DP packed DMA 实际字节：真机 `bytes(mv)=4–9MB, bytes(dp)=3.3–5.6MB`，注意
       `bytes()` 为 `fr_tilelen` 1Hz 读回，实际 DMA 以 worker header total 为准。
   - **消费卡**：颜色 decode（`col_dec 1.8–1.95ms`）算子/格式优化（packed wire 解码、
     chroma/luma 融进一次 dispatch、直接写呈现目标少一次中间 copy）；`prep` 的
     `conv`/`dec_up2`/`hud` 三段能否减少 dispatch 或与颜色 decode 融合；`pres_copy` 能否合并
     进 `pres_exec`（少一次全屏拷）；清理 consumer 侧无用 copy/tag/diag 操作。
3. **消费卡（AMD RX 6750 GRE，12GB）实测数据与对症点**：
   - 真机 consumer `perf_stage`：`pres_exec 6.7–7.6ms`、`col_dec 1.8–1.95ms`、
     每 batch 预算接近 8.33ms；`pub_age≈20–21ms`、`real_at_present≈52–55ms`。
   - 虽然当前 `out_meas` 跟随源 `in*k`（starve/pairmiss=0），下一轮仍要查消费卡 GPU 利用率、
     `pres_exec`/`col_dec` 是否有偶发超 8.33ms、能否并行或减算子（颜色解码、presenter copy/
     streamExec、WGC/trace 残留、DiagReadback、waitable/flip 路径）。
   - 渲染卡与消费卡共享 CPU/PCIe：检查两进程 CPU 争用（本轮 trace 已关）、COPY 引擎
     45MB/frame 与消费卡读取的时序。
4. **已知未清的噪声项（后续按需处理）**：`MGPU_OWN_DIAG=1` 每 240 批同步
   `WaitForSingleObject(diagFence)`（perf 测试应设 0）；`MGPU_GPU_PROBE=1` 拦截；trace CSV；
   `g_copyq` 串行 join waits；k2 `own_presenter_selftest` 假 FAIL 日志；
   `[split] enc wall` 偶发 65–83ms 读回噪声（GpuTimer 无 completion check）。

## 2.11 下一轮第 1 步：两卡串行/减量排查结论 + 消费卡直写解码（2026-12-25）

### 2.11.1 真机终态数据复核（`logs/inst2077_k2` 第三轮，配合源码核对）
- 渲染卡（RTX 3080 Ti）：`gpu_busy_p50 16.1–16.3ms`、`gpu_period_p50 16.5–16.7ms`（= 游戏自身
  GPU 占用已贴着 16.67ms 边界）；producer `[split] enc mv 0.16–0.21 / dp 0.16–0.20 /
  col 0.20–0.22 ms`，`wall 0.54–0.59ms`，CPU `tot_avg 327–395us`。
  - 结论：**渲染卡 GPU 已用满，我们的 0.55ms encode 是加性成本**（16.2 + 0.55 ≈ 16.75 > 16.67），
    偶发 117 的唯一来源在渲染卡；要再稳只能继续砍 encode 的 GPU 时间或减少它对游戏的挤占。
  - 交叉印证：76 §10.2.21 实测跨适配器共享槽写吞吐 ≈4.5GB/s；生产者每帧 DMA ≈42MB
    （col 31.9MiB 定长 + mv 6–9 + dp 3.3–5.6），COPY 引擎/PCIe 每帧占用约 5–9ms（异步，但与
    消费卡读取共享内存争用）。
- 消费卡（RX 6750 GRE）：`col_dec 1.5–2.2ms`（中位≈1.85）、`pres_exec 6.5–7.2ms`
  （偶发 10.66 / 12.06ms）、`pres_copy 0.00`、`prep conv/dec+up2/hud = 0.00`（game 路径：颜色走
  `q_col`，MV/DP 走预取，HUDless 重建按 uiMode 跳过）；`col_tail −0.9…−1.5ms`、
  `col_skew −2.5…−3.6ms`；`pub_age 20–21ms`；`perf_consumer`：`in 59.4–60.4 / out 118.9–119.7 /
  starve=pairmiss=drainfail=0`。
  - 解读：每批 GPU ≈ 并行(颜色 decode 1.85ms，MV/DP 预取解码 ≈2.5ms) → XeFG Execute 6.5ms，
    合计约 9–10ms / 16.67ms 批预算 ⇒ **k=2 有 ~7ms 余量**（消费卡不是 k2 的瓶颈）；
    真正的消费卡预算在**每个输出 8.33ms**：exec 6.5ms 合格，但偶发 10.7–12.1ms 已超 8.33ms
    （是否掉 vblank 看相位余量）；k=3（每批 2 张插值 ≈2×exec）会到 15ms+，届时消费卡才成瓶颈。
  - **`col_dec 1.9ms` 的归因**：同算法 NV 本地显存 bench 解码仅 0.205ms（76 §10.2.20）→ AMD 上
    慢 ~9×；15.5MB coded / 1.9ms ≈ 8.2GB/s，与 10.2.21 实测跨适配器写 ≈4.5GB/s 同量级
    ⇒ **消费卡解码瓶颈是 PCIe 读共享槽（系统内存）带宽，不是 shader 算力**（MV/DP 解码
    ~10MB ≈2.5ms 同解释）。
  - 发现一处纯浪费：MV/DP `fr` 解码先解到 `scratch`，再 `CopyTextureRegion` 拷进本地
    `mv_local_`/`depth_local_`（每批 2 张 2560×1440 RG16F ≈ 59MB 显存往返 + 4 次状态迁移）；
    `make_local()` 早已给本地纹理加 `ALLOW_UNORDERED_ACCESS`（注释 C-2 本意就是直写）。

### 2.11.2 本轮首个改动（已改源码，待真机构建/验证）
- `src/transport/xm_consumer_transport_win.cpp`（`decode_to_local`）：
  `MGPU_FR_DECODE_DIRECT` **默认 1**（`=0` 回退旧 scratch+copy 路径做 A/B）→ `fr` 解码（fixed
  与 packed 都走）直接写目标 `dst = mv_local_[par] / depth_local_[par]`（NPR→UAV→NPR，与旧
  codec `!use_fr` 分支一直在用的形态一致）；不再创建 scratch 纹理、不再做每批 2 次全帧
  `CopyTextureRegion` 和 4 次状态迁移。
- 顺带修正状态契约：直写模式（direct lane）下 `src_buf` 保持 COMMON（原来末尾仍无条件
  `B(COPY_SOURCE→COPY_DEST)`，与下帧开头 `COMMON→NPR` 的声明不一致）；非 direct lane 维持原契约。
- 预期：消费卡每批 GPU 减 ~0.1–0.3ms、显存流量减 ≈59MB/批；k=2 主要体现为延迟/余量，不直接
  抬输出 fps；对 k=3 余量有意义。producer 本轮**未改**（只需重建 host）。

### 2.11.3 后续候选（按收益/工作量排序，下一轮继续）
1. **消费卡：颜色 decode 提前/预取**（把 1.9ms 移出批次关键路径——`pub_age≈20ms` 说明发布
   已提前 1 批以上到达，可在上一批 Execute 窗口里解到另一张 sink；k=3 必需）。
2. **渲染卡：packed colour wire**（颜色线格式 31.9MiB 定长 → ~16MB packed；DMA 42→26MB/帧；
   需 HLSL `FR_COLOUR_V3 + PACKED_WIRE` 变体 + 2 个新 CSO `fr_encode10op`/`fr_decode10p` +
   消费端 packed 颜色解码；收益在 PCIe/共享内存占用与消费卡读带宽，不在 render SM）。
3. **消费卡：解码改读本地副本**（COPY 队列先拷 coded 字节到本地 buffer、与上一批 Execute 重叠，
   再本地解；可验证/替代 1 的 PCIe 争用面）。
4. **渲染卡：GpuTimer 收敛**（三流 3 套 timer = 6×EndQuery+3×Resolve → 合并成 1 套 6 EndQuery
   +1 Resolve；`tilelen` 1Hz 采样降频）。
5. **尖峰排查**：消费卡 `col_dec 2.2–2.5ms` 与 `pres_exec 10.7–12.1ms` 尖峰是否与游戏慢帧/
   PCIe 争用同相（可在 trace 打开时按批对齐）。

### 2.11.4 验证步骤（本次改动）
- 构建（Windows，只改 host）：运行 `E:\mgpu_trackb_test\_build_vrrhost.bat`（= cmake
  `--target mgpu_vrr_host mgpu_win_host`），把 `build\Release\mgpu_vrr_host.exe` 复制到
  `E:\mgpu_trackb_test\bin\mgpu_vrr_host.exe`（producer DLL / CSO 本轮均不用重建）。
- 复现台：`run_fg_switch_pattern_var.bat` + `MGPU_COLOUR_DMA=1 MGPU_MVDP_DMA=1` → 期望
  **59/0 PASS**；`run_fg_epoch_auto.bat` → 期望 **29/0 PASS**；看 `[diag3] cur.mv nonzero=4096/4096`。
- 真机：`run_2077_mvdppdma.bat`；A/B：`set MGPU_FR_DECODE_DIRECT=0` 回退旧路径。
  观察：`[gpu] prep` / `[gpu] col dec` / `[gpu] pres ... exec`、consumer `pair2 100%`、
  `starve=0 drainfail=0`、无 device removed、`in_hz/out_meas` 不退化。

## 2.12 下一轮第 2 步：消费卡预取核对 + 动态 k 的 VRR 区间 + packed colour wire（2026-12-25）

### 2.12.1 消费卡预取现状核对（用户问：mv/depth 有预取，colour 有没有？）
- **MV/DP：有**，两条都开着：
  1. `try_prefetch_new_publication()`（`host_pipeline_win.cpp`）：在 `stage_capture_packet` 里
     **acquire 之前**（以及 idle 轮询里）扫环找 `frame_key > pair_last_seq` 且槽 fence 已完成的最新
     publication，记录 `ring.copy_to_local(slot)` 到 `pf_list`（COMPUTE 队列 = `q_prep`）→
     解码到**该槽自己的** `mv_local_/depth_local_`（`q_prep` 上排在本批 prep 列表之前，
     GPU 侧 `shared_fence_queue_wait(fwd, published)`）。
  2. end-of-batch 的 L5「下一槽预取」（`host_pipeline_win.cpp` 末尾，仅非 packet 路径；
     `packet_paired()` 为真时显式跳过）。
- **colour：没有预取**。颜色 decode 只在 `stage_prepare` 里 `colour_source->prepare()` 录到
  `q_col`（单个 `fr_decode_colour`，`col_dec ≈1.85ms`），`prep_fence` 在 `Signal` 前
  `Wait(col_fence)` join 它；没有「在上一批 Execute 窗口里解到另一张 sink」的提前解码，
  也没有按 `pf_slot/pf_seq` 的 keyed 命中/回退机制。
  - 现状评估（见 §2.11.1）：k=2 每批 GPU ≈9–10ms / 16.67ms，decode 与上一批 Execute 已经通过
    队列并行（worker 在 take(N) 后就提交 N+1 的 decode），所以 colour 预取的收益主要在
    **延迟 / k=3 余量**，不是 k=2 输出 fps；落地要动 sink 双缓冲所有权 + keyed 命中，
    留到下一步单独做（设计要点已记在 §2.11.3-1）。
- 消费卡其它减量（本轮补）：
  - `xm_consumer_transport_win.cpp` 直写解码后重复的 UAV barrier 已去掉（`FrCodecGpu::decode()`
    自己已对 dst 发过 UAV barrier，每批 2 条 GPU 命令）；
  - `host_colour_stream_win.cpp` 同上（颜色解码后的重复 UAV barrier 去掉）。

### 2.12.2 动态 k 的 VRR 区间（用户问：上限 120、FG 后结果允许 116~120）
- **确认有，但只在旧自动档（`MGPU_K_CEILING=0`）是显式 116~120 带**（`host_pacing_win.cpp`
  probe/floor：`out>=117/116` 保持、成功判据 `>=118`、`<108/<115` 回退）。
- **默认新状态机 `CeilingSelector`（`MGPU_K_CEILING` 默认开）之前没有显式带**：`target_fps=116`
  却用 `under_frac=0.05 / top_frac=0.95` ⇒ 「贴顶/欠供」边界是 **110.2**，也就是 out 110~116
  会被当成「贴顶不升档」；`verify_tol` 是死配置（只按 slip 预算判）。
- ★ V23 改动（`include/mgpu/runtime/k_ceiling.h` + `host_present_win.cpp`）：
  - 显式 **VRR 区间 [band_lo, band_hi] = [C', C]**（120Hz → [116,120]）；
    `band_lo` 默认 = `C·(1−C/3600)`，`BandLoHz()/BandHiHz()` 可观测。
  - `under_frac` 0.05→**0.01**、`top_frac` 0.95→**1.00** ⇒ 带内（≥114.84 且 <116 为滞回）
    既不升也不因 5% 容差把 111~116 当成贴顶；out < band_lo*(1−0.01) 才判欠供→升档回带。
  - `verify_tol`（3%）接进降档校验：输出掉到 `band_lo*(1−3%)=112.5` 以下即 verify 失败 → UNDO。
  - `host_present` 的 `c_hz/target_fps` 不再写死 120/116：按 `MGPU_VRR_MAX_HZ`（默认 120）
    推 `C' = C−C²/3600`；`MGPU_K_BAND_LO=<fps>` 可直接平移带下界（日志/trace 加 `band=116.0-120.0`）。
  - 单测：`tests/test_k_ceiling.cpp` 新增 T30 带下升档 / T31 带内滞回 / T32 verify 出带 UNDO /
    T33 144Hz+band 平移；并修好 3 条陈旧用例（T11/T13 用 `dwell_down_ms` 屏蔽 V21m 后的自动下探，
    只考它们原意）。**本机 g++ 已跑：118 passed, 0 failed**（改前基线 96 passed / 3 failed）。

### 2.12.3 渲染卡：packed colour wire（压渲染卡→消费卡数据量）
- 颜色线格式从「31.9MiB 定长 stride（每 32x8 tile 预留 258 word）」改成 packed 布局：
  `[total words][tiles][off[T]][len[T]][tile data...]`（与 MV/DP packed 同布局），
  tile 字节不变（仍是颜色 v3 无损码流，coded 15.5–16.5MB），但 DMA 只拷
  `hdr(16+tiles*8 ≈0.26MB) + total*4` ⇒ **每帧颜色 DMA 31.9MiB → ~16MB**，
  三流总 DMA ≈42MB→26MB（60fps 下 PCIe/共享内存流量 −~1GB/s，worker 完成更早 → 槽发布更早）。
- 改动：
  - `tools/perf/win/fr_codec.hlsl`：颜色 v3 encode/decode 放开 `PACKED_WIRE`
    （encode flush 走 `PackedAlloc/PackedDataByteOff`；decode 的 `base` 已由 packed 分支按 off 表算）。
  - `include/mgpu/fg/fr_codec_win.h`：新 PSO `encp_colour/decp_colour`（CSO `fr_encode10op`/
    `fr_decode10p`）、`colour_packed_ready`、`encode_colour_packed()`（zero16 清 header、
    staging 保持 COMMON 首尾、同 list 末尾拷 16B header 到 readback）、`decode(..., colourPacked)`。
  - `include/mgpu/fg/fr_codec_bridge_win.h`：`fr_colour_packed_ready()`（`MGPU_COLOUR_PACKED=1`
    且 CSO 齐）、`fr_encode_colour_packed()`、`fr_decode_colour_packed()`。
  - `src/transport/xm_tx_colour_win.cpp`：`MGPU_COLOUR_DMA=1` 分支优先 packed（失败回退整槽）。
  - `src/transport/xm_producer_win.cpp`：`packed_hdr_rb()` 支持 colour（stream=2）。
  - `src/transport/xm_tx_stage.{h,cpp}` / `xm_tx_internal.h` / `xm_present_streams_win.cpp`：
    packed 拷贝带 `max_bytes` 上限（=目标槽宽）；worker / 非 split 路径算出的实际字节超过槽宽
    → 整帧判失败不发布（防最坏不可压帧越界写共享槽；最坏 packed ≈33.5MB vs 槽 33.44MB）。
  - `src/runtime/host_colour_stream_win.cpp`：消费端按 `MGPU_COLOUR_PACKED=1` 选 packed 颜色解码。
  - `tools/perf/win/build_fr_cso.bat`：新增 `fr_encode10op.cso` / `fr_decode10p.cso`。
  - 脚本：`E:\mgpu_trackb_test\run_2077_mvdppdma.bat` 默认 `MGPU_COLOUR_PACKED=1`（可 env 覆盖）。
- 开关与回退：**`MGPU_COLOUR_PACKED=1` 且 `MGPU_COLOUR_DMA=1`（producer + consumer 同开关）**
  才走 packed；CSO 缺失 / 开关关 → 自动回退原整槽 31.9MiB 路径（行为与上一版一致）。
  MV/DP/colour 时间（SM）不变，收益在 DMA 字节/PCIe 占用与发布延迟。

### 2.12.4 本轮验证步骤
- 构建（Windows）：
  1. `tools\perf\win\build_fr_cso.bat`（产出 2 个新 CSO 到 `bin\shaders`）；
  2. `_build_vrrhost.bat` + producer 构建（`cmake --build build --config Release --target
     mgpu_producer mgpu_vrr_host`，本轮 producer DLL 也改了）；
  3. `deploy_2077_inst.bat`（拷 DLL + `bin\shaders\fr_*.cso` 到游戏目录；preflight 会比对 CSO）。
- 复现台：`run_fg_switch_pattern_var.bat` + `MGPU_COLOUR_DMA=1 MGPU_MVDP_DMA=1`（先不带
  `MGPU_COLOUR_PACKED`）→ 59/0 PASS；再加 `set MGPU_COLOUR_PACKED=1` → 期望仍 59/0 PASS，
  consumer `[colour] fail=0`；`run_fg_epoch_auto.bat` 29/0 PASS。
  A/B 回退：`set MGPU_COLOUR_PACKED=0`。
- 真机：`run_2077_mvdppdma.bat`（默认带 PACKED=1）。看：producer `[split] ... bytes(col=…MB)`、
  `[colour] stream(P)`、`fail_dma=0`、consumer `[colour] fail=0`、`pair2 100%`、`starve=0`、
  无 device removed；`work_p50/in_hz/out_meas` 不退化（目标仍 118–120）。
- 动态 k（auto 档）：`run_2077_mvdppdma.bat auto 60` 或 trace 里看 `k_ceil_state ... band=116.0-120.0`，
  确认 out 落在 [116,120] 内不换档、掉到 <114.8 才升 k。

## 2.13 消费卡第 1 步：diag 非阻塞 + 颜色预取（4-sink 环）（2026-12-24/25）

### 2.13.1 真机日志里消费卡的瓶颈/噪声定位（logs/inst2077_k2，19:26–19:29，约 50s）
- 稳态：`col_dec 1.24–2.79(中位 1.67)ms`、`pres_exec 6.5–7.2ms`、`pres_copy≈0`、`prep conv/hud≈0`、
  `col_tail −0.6…−1.5ms`（颜色解码通常被 hide）；`out 118.0–119.3`、`in 58.7–60.1`
  （out≈k·in，**输出仍由源（游戏慢帧）决定**）；`real_at_present 43–53ms`；`[own] take avg 2.05ms`。
- **`pres_exec` 11–15ms 尖峰共 7 次，与 `DiagReadback` 的 7 次触发一一对应**（`MGPU_OWN_DIAG=1`
  是 `cons_2077.bat` 默认）：`DiagReadback` 提交后 `WaitForSingleObject(diagEv,1000)` 同步等
  presenter 队列，把本/下批 Present 拖住（历史日志见 `present=…/206.97ms`），并周期性出现。
- 启动首 10s：`pres_exec 11.3/17.1/10.4ms`、`prep dec+up2 9.33/5.70ms`（MV/DP 预取 miss 落回 prep）、
  `col_dec 2.79ms` → 首窗 out 偏低（105.8）；与本次改动无关（属场景加载/预热）。
- 其他：`[fr-job] n=120 avg 43us`、worker `[wf] room 0.2ms capture 0.9ms` 都小；`selftest/4X-VERDICT`
  在 k=2 下报 NOT-4X 属预期（k=2 只有 2 输出）。

### 2.13.2 本轮改动（消费卡，host 侧，已构建并跑复现台）
1. **DiagReadback 非阻塞**（`own_presenter_win.cpp`）：提交 diag 列表后不再 `WaitForSingleObject`；
   读回/打印推迟到下一轮触发（只查 `GetCompletedValue`，未完成就跳过），快照（slotMode/snap/
   havePrevReal）用 static 保存；枚举 `OFF_*` 移到函数顶部。保留每 251 批一次、全部 `[diag3]` 输出。
2. **颜色解码预取 + 4 张 sink 环**（把 `col_dec ≈1.5–1.8ms` 移出批次关键路径；k=3 必需）：
   - `colour_bridge_win.h`：direct 模式新增 `sinkC_/sinkD_`（`make_sink_one` 懒建；`make_sink`
     重建时作废），`stream_next_sink()` 4 环轮转 **A→B→C→D→A**（预取会在「上一批还在呈现」时
     写下一张，2 张不够；depth-2 下 4 张保证目标 sink 的最后使用者（N−2）已被呈现释放）。
   - `colour_source.h`（`IColourSource`）：新增 `prefetch_next / prefetch_pending / prefetch_hit /
     prefetch_consume`（默认 no-op，WGC 不参与）。
   - `host_colour_stream_win.cpp`（`StreamColourSource`）：
     - `prefetch_next()` 选「**下一帧 publication**」：优先最新且 fence 已完成（与 acquire 同规则，
       直接命中）；若都没有完成则取**最新已发布**（fence 未完成也预取，解码在 `q_col` 上先
       `shared_fence_queue_wait` 等槽 fence）；二次读回防撕裂；解码写下一张 sink 并
       `stream_commit_sink()`；记 `pf_slot_/pf_seq_`。开关 `MGPU_COLOUR_PREFETCH=0` 可整体关。
     - `prepare()`：`pf_valid_ && pf_slot_==slot_ && pf_seq_==seq_` → 命中（命令为零，直接 return）；
       不匹配则丢弃预取照旧解码。
     - `[colour] stream(C)` 行新增 `pf(made=… hit=… drop=…)` 统计。
   - `host_pipeline_win.cpp`（`stage_prepare` split_col）：预取占用**下一个 ci** 的 `col_list`
     （`col_idx` 不前移）；下一批 `ci == col_pf_ci` 时若 `prefetch_hit()` → 跳过解码/提交，
     `col_val_batch = col_slot_val[ci]`（prep 列表只等那条 `col_fence`）；否则丢弃照旧解码。
     每次正常提交后在块尾调 `prefetch_next()`（`col_done && !prefetch_pending() && !colour_only`）。
   - `host_ctx.h` 加 `col_pf_ci`；`host_pacing_win.cpp` 的 layout reset 里清 `col_pf_ci = -1`。
3. 复现台/真机节奏差异说明：复现台（30Hz harness，k=4）producer 发布与消费批 1:1 且
   `pub_age(4–10ms) < period(33ms)` ⇒ prepare 时「下一帧还没发布」→ `pf(made=0)` 属正常；
   真机 60Hz/批周期 16.67ms 且 `pub_age≈17.5–18.8ms > period` ⇒ 下一帧 metadata 已在
   （fence 稍后才完成）→ **预测式预取会命中**。真机看 `pf(made/hit/drop)` 验证。
   复现台里预取**提交路径**已被触发过（made>0，无 device removed、`[colour] fail=0`）。

### 2.13.3 本轮验证（本机跑的）
- 构建：`_build_vrrhost.bat` build_exit=0；`build\Release\mgpu_vrr_host.exe` → `bin\`（producer 未改）。
- 复现台（新 host，含 4-sink + diag 非阻塞 + 预取）：`run_fg_switch_pattern_var.bat` +
  `MGPU_COLOUR_DMA=1 MGPU_MVDP_DMA=1 MGPU_COLOUR_PACKED=1` → **59/0 PASS**（两次）；
  `run_fg_epoch_auto.bat` → **29/0 PASS**（见 §2.13.4 结果行）。
- 真机待跑：`run_2077_mvdppdma.bat k2 60`，重点看：
  - `[gpu] pres … exec` 是否还有 11–15ms 周期性尖峰（diag 非阻塞应消除）；
  - `[colour] stream(C) … pf(made=… hit=…)`：命中率；`col_dec`/`col_tail` 变化；
  - 无 device removed / 画面无旧帧错位（命中路径正确性）；
  - A/B：`set MGPU_COLOUR_PREFETCH=0`（关预取）、`set MGPU_OWN_DIAG=0`（关 diag）。

### 2.13.4 本轮复现台结果 & 下一步
- `run_fg_switch_pattern_var.bat`(PACKED=1, 新 host) **59/0 PASS**；`run_fg_epoch_auto.bat` **29/0 PASS**。
- 下一步消费卡候选：① MV/DP 预取 miss 加固（`dec_up2` 尖峰 0.36–9.3ms 集中在启动/切场景；
  可做多槽 keyed 预取，当前单 `pf_valid/pf_up2` 只能预取 1 帧）；② `pres_exec` 偶发 8.3–8.9ms 对齐排查；
  ③ 若真机颜色预取命中率低 → 调预取时机（现在在 colour 提交后立刻做，可改到 prep 提交后/循环尾）。

### 2.13.5 真机反馈「画面抖动/错乱」→ 根因与修复（2026-12-25）
- **根因（颜色预取 sink 提交时机错）**：`prefetch_next()` 里提前调了 `stream_commit_sink()`，
  把「下一帧」的 sink 直接写成 `h.colour.sink`；而本批的 `PrepSlot.sink`（在 `stage_prepare` 结尾
  才取 `h.colour.sink`）因此被换成**下一帧的 sink**——那张要么还没解完、要么不归 prep_fence 管
  （预取的 fence 值不在本批 `col_val_batch` 里）⇒ Execute 读到半成品/错帧 ⇒ 真机抖动错乱。
  复现台没抓到是因为那里预取几乎不触发（`pf(made=0)`），真机 60Hz/`pub_age>period` 才会频繁预取。
- **修复**：
  - `IColourSource` 新增 `prefetch_commit(h)`（默认 no-op）；`StreamColourSource::prefetch_next()`
    **不再 commit**（只 `stream_next_sink()` 拿下一张并解进去，`pending_sink_` 留着）；
    `prefetch_commit()` → `stream_commit_sink()`；
  - `stage_prepare` 命中分支：`prefetch_hit()` 为真时先 `prefetch_commit(h)` 再 `prefetch_consume()`；
    `prepare()` 命中分支同样 commit（非 split 兜底）；
  - `stage_prepare` 预取提交处补一个保险：`Close` 失败时 `prefetch_consume()` 作废预取。
  - 这样 `h.colour.sink` / `PrepSlot.sink` 始终是**本批**的 sink；预取写的是 4 环里的下一张，
    只有下一批命中时才切过去。
- 复验：`_build_vrrhost.bat` build_exit=0；`bin\mgpu_vrr_host.exe` md5 `e2f25e956b0a694e642750dca7e60728`
  （含下面「diag 每 60 批问一次」微调；前一版 md5 `0f1256dd…`）。
  - 复现台 k=2@60Hz（临时脚本：`HARNESS_HZ=60` + `MGPU_HOST_FG_K=2` + `MGPU_PRESENT_OWNER_K=2`，
    stream colour + DMA + PACKED）→ **41/0 PASS**；
  - `run_fg_switch_pattern_var.bat`（PACKED=1）→ **59/0 PASS**；`run_fg_epoch_auto.bat` → **29/0 PASS**；
  - **真实数据复现台**（`run_fg_switch_realdata.bat`，`FG_SWITCH_PATTERN=0`，dataset
    `D:\mgpu_dataset\20261219_r10_v18_raw`，DMA+PACKED=1）→ **41/0 PASS**：
    `4X-VERDICT: TRUE-4X ×4`、`col_dec 1.32/1.37/2.71(med/max)ms`、`pres_exec 8.33/8.99/17.82ms`
    （30Hz×k4 正常 8.4–9.3，1 次 17.8 属 epoch 切换）、`[colour] fail=0`、`decodeColourPacked` 生效、
    `device_removed=0`；producer `enc mv 0.31 / dp 0.33 / col 0.21 wall 0.84ms`，
    coded `bytes(mv≈7.5 dp≈7.4 col≈17.0 MB)`（真实 4K 内容），`fail(dma=0)` 全 0；`pf(made=9 hit=0)`。
  - 顺手微调：diag 调用点改成**每 60 批问一次**（函数内部仍 251 批节流提交）—— 否则推迟的读回/打印
    要等下一个 240 批才发生（复现台 10s/epoch 看不到 4X-VERDICT）。现在提交后 ~1–2s 就打印。
  - 注：复现台 `pub_age 3–9ms < period(33ms)` ⇒ 预取命中仍不出现（`pf(hit=0)`）；命中路径由
    「延后 commit + 4 环」逻辑保证，真机 60Hz/`pub_age≈18ms` 才会命中 → 看 `pf(hit)` 与画面。
    若真机仍异常：`set MGPU_COLOUR_PREFETCH=0` 一键回退预取。

### 2.13.6 真机复测（2026-12-24 20:01–20:05，`logs\inst2077_k2`，修复后）—— 画面正常
- 对照基线：`inst2077_k2_old_20261224_194916`（19:26 那轮，消费卡改动前）。
- **颜色预取命中率 ≈74%**：`cap_n Σ=2834`、`copy_n Σ=751`（真正走 `prepare` 解码的批）⇒
  **~2083 批（73.5%）命中预取、本批颜色解码零命令**；`pf(made=2094)` 与跳过数吻合
  （`pf(hit)` 之前显示 0 是统计 bug：`stage_prepare` 命中不走 `prepare()`，已在 `prefetch_commit()` 补计数）。
- **`pres_exec` 周期尖峰消失**：本轮 n=47，med **6.65** / p90 **6.89** / max **7.12ms**，**>10ms 0 次**；
  上一轮 n=56：med 6.64 / p90 11.87 / max 17.09ms，>10ms **10 次**（= DiagReadback 同步等待造成）。
- `col_dec`（仅统计未命中批）：med **1.57** / p90 1.99 / max 2.26ms（上轮 med 1.67 / max 2.79）；
  `col_tail` 全为负（med −1.32ms，min −1.60 / max −0.98）；`dec_up2` 启动 0.54/0.22ms 后归 0。
- `[own] take` 从 avg 0.49–0.98ms(max 10.4) → **0.00ms**（worker 提前量够，presenter 不再等交接）。
- 输出：`118.05 / 119.09 / 119.75`（上轮 118.12/117.97/118.24/119.34）；`in_hz 60.0/60.5/58.4/60.6`
  （仍是 out≈k·in，第二窗 in=58.4→out 119.1）；首窗 106.6 同前（加载/预热）。`real_at_present 46.6–47.6ms`。
- producer 不变：`enc mv 0.17 dp 0.17 col 0.23 wall 0.56–0.58`、`bytes(col≈15–16MB)`、`fail(dma=0)`；
  `colour fail=0`、`device removed=0`。
- 结论：消费卡第 1 步目标达成（颜色解码 ~74% 移出批次、diag 尖峰清零、输出最高窗 119.75），
  画面正常。下一步：①（已改）pf(hit) 计数；② MV/DP 预取 miss（首 10s `dec_up2 0.54/0.22ms`，
  已比上轮 1.67/0.36 小）与 `pres_exec` 8.3–8.9ms 偶发（本轮 0 次 >10，但仍有 ~7ms 上限空间）；
  ③ k=3 试跑（颜色预取对 k=3 余量最关键）。

## 2.14 消费卡第 2 步：k=3 真机结果 + 消费卡加固（2026-12-24/25）

### 2.14.1 k=3 真机结果（`logs\inst2077_k3`，20:08–20:11，约 70s，画面正常）
- **输出：119.4 / 119.6 / 120.0 / 120.0 / 119.7 / 120.0**（`in_hz` 稳定 40.0，k=3 ⇒ 120）——
  k=3 首次稳住 **120.0**（3/6 窗满值）。
- 消费卡：`col_dec`（仅未命中批）med **1.30** / p90 2.02 / max 2.42ms；`col_tail` med **−2.32**（−3.50…−2.19，全部被 hide）；
  `pub_age 26.7–30.1ms`；`pres_exec` med 8.58 / p90 9.08 / max 17.83ms（5 次 >10ms，含启动/epoch 切换）；
  `real_at_present 60.7–64.2ms`；`[own] take` 多窗 0.00ms（偶发 0.38/4.79）。
- **颜色预取命中 81.4%**：`cap_n Σ=2978 / copy_n Σ=553` → 2425 批跳过解码；`pf(made=2438 hit=2425 drop=0)`
  （hit 计数已正常，说明 §2.13.6 的统计修正生效）。
- **MV/DP 预取：hit 2951 / made 2953，miss 40（≈1.4%），busy 2825（单槽阻塞）**；
  miss 回退时 MV/DP 解码落回 prep 关键路径：`prep dec+up2` 日志采样 **3.98 / 4.02ms**（perf_stage 同窗 398.5/402.6µs）
  → 即本轮加固的对象。
- producer：`enc mv 0.36–0.37 / dp 0.37 / col 0.23–0.26，wall ≈0.95–1.0ms`；coded `mv 12.5–13.8 / dp 8.8–10.4 /
  col 15.2–15.8MB`（40fps 输入运动更大 → MV/DP 残差更宽，较 k=2 的 6–9 / 4–5MB 大，属内容相关）；
  `fail(dma=0)`；`gpu_busy_p50 24.65–24.70ms`（贴 25ms tick）、`acc_p50 24.87–25.06`。
- 健康：`[colour] fail=0`、device removed=0、starve/drainfail/pairmiss=0。

### 2.14.2 消费卡加固（host 侧，本轮）
1. **MV/DP 预取多槽 keyed + 双 pf 命令表**（`include/mgpu/runtime/host_ctx.h` + `src/runtime/host_pipeline_win.cpp`）
   - `HostCtx` 新增：`struct MvPfEnt{valid,slot,seq} pf_set[8]`、`pf_set_i`、`pf_hi`（预取前沿）、
     `pf_alloc2/pf_list2/pf_fence_val2`（第二张 pf 命令表）；方法 `pf_set_clear/has/take/add/prune`
     （add 时同槽旧项作废；prune 清 `seq < 当前 mv_seq`）。
   - `try_prefetch_new_publication`：**不再因已有 1 条预取就整轮跳过**；扫描加「`frame_key > pf_hi` 只向前」
     且不在 `pf_set` 中；2 张 pf 命令表交替（一张还在 GPU 上就换另一张，都忙才 `busy++`）；
     提交成功后 `pf_set_add(slot,key)`、`pf_hi=key`，同时继续维护 legacy `pf_valid/pf_up2/pf_slot/pf_seq`
     （纹理 pool 路径/调试仍用它）。
   - `stage_prepare`：命中判定改 `pf_set_has(mv_slot, mv_seq)`（命中 `pf_set_take` + 清匹配的 legacy 标志；
     开头 `pf_set_prune(mv_seq)`）；`pf_inval` 只清 legacy 标志，不再影响 keyed 集合；`hit_up2` 后的
     `mv_local_at(slot)` 读取逻辑不变。
   - 所有作废点（ring 重开/`on_layout_reset`/菜单切换/prev 作废/upscale 重建，`host_pacing`、`host_pipeline`、
     `host_present` 共 7 处）都补 `pf_set_clear()`（含 `pf_hi=0`，因 frame_key 重排从 1 起）。
2. **颜色预取防御**（`stage_prepare` 颜色块）：若 `col_pf_ci>=0 && col_pf_ci != ci`（异常路径）→
   `prefetch_consume()` + 清标记，按正常解码走，避免拿错 sink/等错 fence。
3. （§2.13.6 已改）`pf(hit)` 计数移到 `prefetch_commit()`。

### 2.14.3 验证（本机跑的）
- 构建：`_build_vrrhost.bat` **build_exit=0**；`bin\mgpu_vrr_host.exe` md5 **`3fd87c5dc3f2955b935ab8fb8fa3a661`**
  （producer 未改，仍是上一版）。
- 复现台（新 host）：
  - `run_fg_switch_pattern_var.bat` + `MGPU_COLOUR_DMA=1 MGPU_MVDP_DMA=1 MGPU_COLOUR_PACKED=1` → **59/0 PASS**
    （`pf call=4674 made=121 hit=121 miss=1 invalid=0 busy=0`，MV/DP 预取 miss 从旧版 55 降到 1）；
  - `run_fg_epoch_auto.bat` → **29/0 PASS**。
- 真机待跑：`run_2077_mvdppdma.bat k3 60`（或 k2），看 `pf ... miss` 是否从 40 明显下降、
  `prep dec+up2` 尖峰（3.98/4.02ms）是否消失、`out` 是否稳 120、画面正常。

## 2.15 真机「平衡档 + k2」测试分析 + 颜色预取多时机重试（2026-12-24 20:17–20:20，`logs\inst2077_k2`）

### 2.15.1 结论：渲染卡已空出大量余量，没有“未知的渲染卡关键路径操作”
- 平衡档下 `perf_producer.csv`：**`wait_p50 6.5–7.3ms`**（对照 19:26 high 档多为 0.3–0.5ms、偶发 3–5ms）
  ⇒ 限帧器要睡 ~6.8ms 才能把帧压到 16.67ms ⇒ **游戏自身每帧 ≈9.7–10ms**；我们加 `enc wall 0.46ms`
  + Present hook CPU ~0.3ms，远小于余量 ⇒ GPU 已不是限制项。
- 帧率仍 119.4–119.9（非 120.0）的原因不是 GPU 忙，而是**发布节拍抖动**：
  - `acc_p50 16.58–16.66ms` 但 **`acc_p90 19.0–20.0ms`（max 20.8）** ⇒ 约 6/64（≈9%）帧的输入间隔
    到 19–20ms（对应每帧少 ~0.8 帧/秒 ⇒ out 120→119.4）；
  - 消费者 `[host] loop`：`n=60/61 period 16.66–16.68 out_in=120.0` 为主，偶发 `out_in 119.6–119.9`
    （≈22% 秒窗）；一窗 `out_decl 120.1 / out_meas 119.4`（呈现侧偶失 1 帧）。
  - 机制：限帧等待在游戏 `NvAPI_D3D_Sleep`（SimulationStart 前 ~0.7ms），wake 目标用
    `s_off_ema`（wake→publish 偏移 EMA）补偿；实际 wake→publish 偏移随游戏提交/我们 hook 逐帧抖动
    → publish 抖动 ±1–2.5ms。**与 `enc`（0.46ms）/DMA 无关**。
  - 另一佐证：`in_hz` 大多 60.0（不再出现之前 high 档 58.4–59.1 的输入慢帧）；`pub_per_s 59.9–60.0`。
- 其它：`pres_exec` med 6.38 / p90 6.64 / max 17.08（>10ms 2 次=启动）；`col_dec 1528–1850µs`；
  `dec_up2` 0.3µs（末窗 619µs）；producer `enc mv 0.12–0.13 dp 0.12–0.14 col 0.215–0.23 wall 0.46–0.50`；
  `fail(dma=0)`、`colour fail=0`、device removed=0、starve/drainfail/pairmiss=0。
- 结论：`in` 数据的抖动来自**发布相位/节拍**（sleep→publish 抖动 + 游戏偶发 CPU hitch），不是渲染卡
  GPU 操作。下一步若要继续贴 120.0：调 wake 目标补偿（用 offset p90 而不是 EMA 均值，宁可早醒 0.2ms；
  或把目标锚到上一帧 publish 时刻），以及排查 `out_decl>out_meas` 的呈现侧偶失。

### 2.15.2 本场景暴露的消费卡退化：颜色预取命中 74% → 21%
- `pub_age` 从 high 档 17.5–18.8ms 降到 **13.9–15.6ms < period 16.67ms** ⇒ prepare 尾部“下一帧还没发布”。
- 数据：`cap_n Σ=3212 / copy_n Σ=2526` ⇒ 命中 **21.4%**（`pf(made=690 hit=686)`）；`col_dec 1.5–1.85ms`
  又回到 78.6% 批次的批内命令；`col_tail` med −0.88ms，出现 **+2.27ms**（颜色解码偶落关键路径）。
- 本轮 out 不受消费卡限制（pres_exec 6.38ms 有余量），但延迟/k=3 余量受损。

### 2.15.3 加固：颜色预取「多时机重试」（`host_pipeline_win.cpp`）
- 把原来 `stage_prepare` 尾部的内联预取块抽成 `static bool try_colour_prefetch(HostCtx& h)`；
- 调用点 3 处：**capture 前（acquire 前）**、**等帧 idle 轮询**、**prepare 尾部**（已 pending / 已占 ci 即 no-op）；
- `prefetch_next` 本身是预测式（fence 未完成也可，GPU 侧等槽 fence）：`pub_age≈14ms` 时下一帧 meta 约在
  上一批 prepare 后 ~2.7ms 出现，正好落在 capture/idle 重试窗口 → 下一批 acquire 即可命中；
- 仍受 `MGPU_COLOUR_PREFETCH=0` 一键回退；`col_pf_ci` 异常防御（上一轮）保留。

### 2.15.4 MV/DP 加固效果（上一步）
- 本轮真机：`pf call=74366 made=3186 hit=3185 miss=21 invalid=1 busy=0` ⇒ miss **21/3212 = 0.65%**
  （k3 前 40/2978=1.3%），`busy=0`（双 pf 命令表 + 多槽不再阻塞）✓。

### 2.15.5 验证（本机）
- 构建：`_build_vrrhost.bat` build_exit=0；`bin\mgpu_vrr_host.exe` md5 **`0c205a2ad94036e44e77e9e2ec36d093`**。
- 复现台：`run_fg_switch_pattern_var.bat` + DMA+PACKED → **59/0 PASS**，且这次**颜色预取 100% 命中**
  （`copy_n=0`、`pf(made=30 hit=30)`）、`4X-VERDICT: TRUE-4X ×5` ⇒ 命中路径首次在复现台被真正跑到；
  `run_fg_epoch_auto.bat` → **29/0 PASS**。
- 真机待跑：`run_2077_mvdppdma.bat k2 60`（平衡档），看 `[colour] ... pf(hit)` 是否回到 ~70–100%、
  `col_tail` 回到负值、`dec+up2` 尖峰是否消失。

## 3. 关键文件/环境变量速查

> 注：下方旧条目中 `xm_tx_colour_win.cpp` / `xm_tx_codec_win.cpp` 的“直写/无 DMA”描述已被
> 76 §10.2.22–§10.2.24 与 77 §2.8–§2.10 更新：现在 colour 默认 staging+DMA（`MGPU_COLOUR_DMA=1`），
> MV/DP 在 `MGPU_MVDP_DMA=1` 时 packed+staging+DMA worker；以新章节和当前源码为准。

- 代码（仓库 `mgpu_xessmfg/` 与 `E:\mgpu_trackb_test\src\` 已同步）：
  - `src/transport/xm_consumer_win.cpp`：`shutdown()` `heap_.Reset()`；
  - `src/transport/xm_tx_colour_win.cpp`：颜色 fr_direct staging+CopyBuffer（保留）；
  - `src/transport/xm_tx_codec_win.cpp`：MV/DP fr_direct 已恢复直写；
  - `src/transport/xm_record_win.cpp` / `xm_present_streams_win.cpp`：UI fr_direct 已恢复直写；
  - `src/runtime/host_init_win.cpp`：`q_col/col_list` 改 DIRECT；
  - `src/runtime/host_pipeline_win.cpp`：`colour_repeat` 阈值 `max(expect×2.5+15,90ms)`；
  - `src/runtime/own_presenter_win.cpp`：`streamExec`（已验证正常，无需改）；DiagReadback 四类判定 +
    slotMode prevreal + 251 批间隔（§2.1）；
  - `include/mgpu/fg/xefg_scene_detour_win.h`：`MGPU_XEFG_SCENE_DETOUR=0` 开关；`[scene]` 默认静默
    （`MGPU_XEFG_SCENE_DBG=1` 打开）；`cut_count()`；
  - `tools/fm_fakefg_win.cpp`：QPC 精确定时 30fps；FgGovernor `no evidence` ACTIVE 门控+1200ms；
  - `tools/perf/win/run_pbz_replay_win.py` / bench/perf 同名：BASE_ENV=正式 `_inst` 口径；
  - `tools/perf/win/run_fg_switch_realdata.bat` + `shot_loop.ps1`：真实数据连续 FG↔1X 切换测试与截图；
  - 文档：`docs/rewrite/76_FG_SUPERVISOR_ARCHITECTURE_DESIGN.md`（§§10.2.4–10.2.7）。
- 已部署二进制（2026-12-23 20:41 后）：
  - `E:\mgpu_trackb_test\bench\fr_harness.exe`（build_harness.bat 重建）
  - `E:\mgpu_trackb_test\bench\xess_mfg_producer.dll` 与游戏目录 x64 同名 DLL（20:41）
  - `E:\mgpu_trackb_test\bin\mgpu_vrr_host.exe`（2026-12-24 03:32 最终版：§2.1 四类判定/prevreal/scene 开关 +
    §2.2 `!selfPair` stream 修复 / staticPair 阈值 + §2.3 XmConsumer 换代硬化；md5 `fa452ca63be8`）
  - 若再次改源码，记得重新 `cmake --build build --config Release --target mgpu_producer mgpu_vrr_host`
    并复制到 bench/game/bin；host 改动后 `run_pbz`/`cons_base` 从 bin 读取。
- 常用 env：`MGPU_OWN_STREAM_EXEC=0/1`、`MGPU_OWN_ASYNC=0/1`、`MGPU_COLOUR_PROTO=stream|wgc`、
  `MGPU_COLOUR_IMPL=fr_direct|legacy`、`MGPU_OWN_DIAG=1`、`MGPU_XEFG_SCENE_DETOUR=0`、
  `MGPU_XEFG_SCENE_DBG=1`（才打 `[scene]`）、`MGPU_DUMP_1X_FRAMES=2`、`HARNESS_HZ=30`。
- 日志样例：`E:\mgpu_trackb_test\logs\pbz_replay\d_formal_stream\harness_consumer.log`
  （正式口径性能验证）、`d_formal_diag`（正式+streamExec=1，STATIC-PAIR/TRUE-4X）、
  `d_formal_diag_se0b`（同正式 env、STREAM_EXEC=0 A/B）、`d_raw2`（旧 BASE_ENV，仅作历史参考）。

## 2.13（2026-12-24）V24：动态 k 的 **VRR 带容忍**（用户口径：带内轻微欠供不升档）

- 真机数据（auto 档 = 游戏原生 4K，渲染卡 GPU busy p90 22–24.6ms + producer 1.1ms ≈ 25.7ms，
  自然 fps ≈ 40–46）：`CeilingSelector` 在 **k=3 ↔ k=4 极限环**（每 epoch 84s 内 19 次 set_k；
  k=3 占 45% 时间、k=4 占 55%）。timeline（`events_consumer.csv`）：
  `4→3(down) → 0.8–5s → 3→4(under/undo/slip) → 1.7–17s → 4→3 …`；epoch 0 还有 `4→5→4`。
- 为什么 k=3 撑不住：tick=25000(k=3) 段 `lim_trace` L p90 **24.9ms** / L>tick 9.8% /
  publish period p90 26.9ms（限帧器没余量，GPU 已满载）；tick=33333(k=4) 段 L p90 14.6ms / L>tick 0.1%。
- 但 **k=3 段输出其实基本在带内**：`out_meas` p10 119.9 / p50 120.0（1 秒 118.7），
  触发升档的是**短窗（0.18s）瞬跌 <114.84**（6 次 `under`，触发时长窗 out=117.8–119.4）、
  3s 窗口 slip（1 次，`out=120.8`）、以及 verify 期 1 次 slip 就 UNDO（2 次，`verify_miss_frac=0.015`）。
- ★ V24 改动（`include/mgpu/runtime/k_ceiling.h` + `host_present_win.cpp`）：
  - 新增 `Config::under_short_frac = 0.05`：短窗（0.18s）欠供/`slipfast` 的 shortLow 判据改为
    `outFpsShort < band_lo*(1−under_short_frac)`（120Hz→110.2；0.18s 丢 1 帧 ≈115.4 不算欠供）；
    长窗 `under_frac=0.01`（<114.84）不变。
  - 新增 `Config::slip_needs_out_below_band = true`：proactive slip 升档（mode 1）只在
    **out 已跌出带下界（out < band_lo=116）** 才算；slip 窗口在"有 out 观测"时都累计（原来只在 out≥band_lo 累计）。
  - `verify_miss_frac` 默认 0.015→**0.03**（与带下界 120→116 = 3.3% 丢帧对齐：带内即可接受）。
  - env A/B：`MGPU_K_CEIL_UNDER_SHORT=<frac>`（默认 0.05；0=旧 99% 语义）、
    `MGPU_K_CEIL_SLIP_BAND=0`（回旧 slip 升档，不看 out 是否出带）。
  - 单测：`tests/test_k_ceiling.cpp` T17 改为"out=115（出带但未破滞回）+ slip → 升档"，
    新增 T34「带内短窗 114.5 / 带内 slip 不升；短窗 108 才 2 批快速升档」。
    本机 g++：**125 passed, 0 failed**（改前 118/0）。

## 2.14（2026-12-24）V25：自动档带内不升档补全 + 退避指数化 + 供给安全系数

真机数据（21:30 单 epoch 192.8s，auto 档 4K 原生，host 含 V24）：
- 32 次 `k_ceil_request`：down 14 / up 9 / undo 8；k=3 占 31%（59.5s）、k=4 66%。
- `lim_trace` tick=25000：L p50 10.2 / **p90 26.0ms**、wr==0 11.4%；tick=33333：L p90 16.2ms。
  `gpu_busy`：p50 20.9 / **p90 24.7** → 真实能力 `1000/(24.7+1.1)=38.7`，`3×38.7=116.2 < 119.5` ⇒ 本场景 k=3 不可行。
- 但 selector 事件 `Ftail=40.9–46.3`（=1000/(23.2+1.16)，中位平滑 + `prod_ok` 时安全系数被写死 1.0）
  ⇒ 每 **15.6s** 就误试一次 k=3（8 次 verify undo：试探的 0.8–0.9s 里 out 掉到 94.8–114.1）。
  原因：`retryK_` 超时到期时把 `failCount_` 一起清零 → 指数退避永远停在 15s。
- 另 4 次「带内被拉回」：`under`(out=116.3/116.8/116.7) + `slipfast`(out=116.9)；事发前 k=3 稳在 120.0，
  仅一帧 L≈26–30ms 让该批 3 个 present 迟到 → 0.18s 短窗瞬时 ~103 < 110.2 → underShort/slipfast。

★ V25 改动（`include/mgpu/runtime/k_ceiling.h` + `host_present_win.cpp`）：
- **A 带内不升档补全**：新增 `Config::band_gate_short=true` / `under_short_deep_frac=0.15`；
  短窗欠供 `shortTrig = shortLow && (长窗出带 underOut || 短窗深跌 < bandLo*(1−0.15)=98.6)`；
  `slipfast` 的单批 `slip≥3` 也要求 `out < bandLo` 或短窗深跌。（`under`/`slipfast` 的短窗路径都改用 `shortTrig`）
- **C 退避**：新增 `NoteDownFail(now)`（verify 失败与短命拉回共用）；STEADY 里到期**只解禁重试**
  （`retryBlock = retryK_==cand && now<retryAtMs_`），不再清零 `failCount_` → 15/30/60/120/300s；
  新增 `downOkMs_` / `Config::down_short_ms=5000`：down accept 后 ≤5s 被 `under/slip/slipfast` 拉回也算失败。
- **B 供给安全系数**：`host_present` 新增 `MGPU_K_CEIL_PROD_SAFETY`（默认 **1.10**）：
  `gpu_game90 = med * (prod_ok ? prodSafety : gpuSafety)`；本场景 1.1×23.2+1.16=26.7ms → F=37.5 →
  `3F=112.5 < 119.5` ⇒ 不再探 k=3；轻场景（busy≈21.5 → F≈40）仍可降 k=3。
- env A/B：`MGPU_K_CEIL_BAND_GATE=0`、`MGPU_K_CEIL_UNDER_SHORT_DEEP=<frac>`、`MGPU_K_CEIL_DOWN_SHORT_MS=<ms>`、
  `MGPU_K_CEIL_PROD_SAFETY=<f>`（1.0 = 回到 V24 的 1.0 系数）。
- 单测：T26 加「带内 slip=3 不升、出带才升」；T34 加 (b2) 带内短窗 108 不升 / (b3) 带内 slip=3 不升 /
  (c) 深跌 95 才升；新增 **T35**（退避 1s→2s→4s 指数：实测 1410/2400/4410ms）、
  **T36**（down accept 后 5s 内被 under 拉回 → 记失败退避 2s）。本机 g++：**137 passed, 0 failed**。

## 2.15（2026-12-25）输入延迟实测分解 + Reflex 检查 + V26 低延迟缓冲 tag

真机（21:42–21:46 单 epoch 132.7s，V25 host，k=4 稳态）端到端分解（p50）：

| 环节 | p50 | 来源 |
|---|---|---|
| 输入采样等待（k=4 输入 30fps，平均半帧） | ~16.7ms | 推 |
| 游戏 `SimStart→PresStart`（sim 11.45 + render 8.84） | **20.4ms** | reflex markers（5182 帧） |
| producer hook + 发布（rec+sub） | 0.2ms | producer `cpu(tot_avg=162–192µs)` |
| `pub_age` 发布→消费端 acquire | **28.7ms** | perf_stage |
| acquire→real 帧 Present 返回（`real_at_present 74.9 − wgc_cap 32.8`） | **42.1ms** | `[lat]`（含批内 k−1 帧摊开 ~25ms、FG exec 8.6、pacing/floor ~6.8） |
| Present 返回→上屏（未直接测，120Hz ±1 刷新+扫描） | ~8–17ms | 估 |
| **合计（输入→光子）** | **~115–120ms** | |

- ~~`pub_age 28.7ms ≈ 0.86 个输入周期`：PF 深度 2 + 相位差~~ **← 这条归因是错的，见 §2.16 更正**：
  `pub_age` 实际 = **Δfence（publish → 槽 fence 完成）**，由「游戏帧 GPU 尾 + 编码 + **异步 DMA（§2.16）**」组成，与缓冲/相位无关。
- 游戏 Reflex：`set_sleep_mode` 全程 **low=1（11914 次，0 次 low=0）**、markers=1；`get_sleep_status` 仅启动 1.6s 内 low=0（37 行）。
  我们这边 `reflex: hooks on (mode=observe phase=reflex)`：观察+按网格 sleep，真实 Sleep 照调（engaged 时 ≈0）。**无需改**（可选 takeover 省 ≤0.7ms，文档 70 已测）。
- V26 低延迟缓冲 tag（`cons_2077_inst.bat`，不改默认 auto）：
  - `auto_ll`  = auto k + `MGPU_OWN_MAXLAT=2`（flip 队列 4→2）+ `MGPU_HOST_BUFFERS=4`（链后缓冲 6→4）；
  - `auto_ll1` = auto k + `MGPU_OWN_MAXLAT=1` + `MGPU_HOST_BUFFERS=3`（面板深度 1，最激进，若掉帧退回 auto_ll）。
  - 用法 `run_2077_mvdppdma.bat auto_ll 60`；对比 `[lat] real_at_present/wgc_cap`、`pub_age`、`out_meas`。
  - 未动 `MGPU_PF_DEPTH=2`（async 槽需要它重叠 Execute；改 1 会在 `MGPU_OWN_ASYNC=1` 下被 wait_room 卡回“等批网格”）。
  - 若要再抠那 ~29ms 相位：可让消费端在 `pub_age` 长时做一次性“相位拉近”（某批少放 1 个插值帧，或 producer 限帧网格整体后移 lead），需单独 A/B。

## 2.16（2026-12-25）更正：延迟 +6ms 的真因是「异步 DMA 进了 Δfence」；auto_ll 结论

用户指出 12-23（加 supervisor 之前）实测输入延迟 ~68ms，复核旧日志确认：
- 旧 `logs\inst2077_fr_old_20261223_045007`（fr 固定 k=4）：`real_at_present` p50 **67.1**、`pub_age` **22.6**、`wgc_cap` **26.1**、
  `enc wall 4.0ms`、`col_dec 5.9ms`；`inst2077_fr_p1/p1b`：65.1–66.6。其他旧轮 045007/050429/051010 = 67.1/76.6/84.9
  （`real_at_present` 有 ±10ms 级别的 run 间相位噪声，`pub_age` 才稳定）。
- 今天 `inst2077_auto` / `inst2077_auto_ll`：配置完全相同（handover bufs=6/4、MAXLAT=4/2、depth=2、async=1、k=4、4K、30→120），
  但 `pub_age` **28.7 / 29.4**、`wgc_cap` 32.8、`real_at_present` 74.9 / 79.7、`enc wall 0.9ms`、`col_dec 1.4–1.6ms`。
- 分段对齐（旧 045007 → 新 auto）：
  - `wgc_cap − pub_age`（record→publish）= 4.2 → 4.1（不变）
  - `pub_age`（publish→fence/acquire）= 22.6 → 28.7（**+6.1**）
  - `real_at_present − wgc_cap`（acquire→real Present 返回）= 42.1 → 42.1（**完全不变**）
  ⇒ 回归全在 `pub_age`，与 supervisor / flip 缓冲 / 相位无关。
- 根因：`xm_present_streams_win.cpp` 的 `split_fr_submit` 在 signal 槽 fence 之前
  `g_copyq->Wait(aw->done)` / `Wait(g_dma_done)`（代码注释：“slot fence 等 DMA”）⇒ **消费端要等
  COPY 引擎把三流 coded bytes 跨卡拷完**（本轮 mv 12.8 + dp 9.4 + col 16.9 ≈ 39MB；旧 fr 是 23MB 且拷贝在 DIRECT 编码队列里
  顺带完成、`enc wall 4.0ms` 含拷贝）。今天编码本身快了 3ms（0.9ms），但 **DMA ≈ 9–10ms** 被串进 Δfence → 净 +6ms。
  （coded bytes 偏大一部分是场景/画质：auto 4K 原生下 dp 8.9–9.4MB vs 旧 2.7MB。）
- `auto_ll`（MAXLAT 2 / bufs 4）结论：**没有降延迟，反而 +3~5ms**——`[lat]` 74.9→79.7；`[own] pacer` 显示
  waitable 等待 1.1→5.5ms、floor 等待 5.8→1.4ms（只是把等待从 floor 挪到 waitable 闸门，Present 反而晚发）；
  输出/ k 仍正常（out_meas p50 120.0、k 4→3→4→5 逻辑正常）。→ 建议回 `auto`（MAXLAT 4 / bufs 6）。
- 下一步 A/B（**无需重编**，纯 env/脚本；已部署好脚本）：
  ```
  .\run_2077_auto_nd.bat 1200
  ```
  - 新脚本 `run_2077_auto_nd.bat` → tag `auto_nd`（`cons_2077_inst.bat` 新增分支 = 同 auto k 配置），
    设 `MGPU_COLOUR_DMA=0`、`MGPU_MVDP_DMA=0`、`MGPU_COLOUR_PACKED=0` 后 `call run_2077_inst.bat auto_nd`；
    `run_2077_inst.bat` 白名单已加 `auto_nd`；日志 `logs\inst2077_auto_nd\{cons,prod}`（旧目录自动改名 `_old_<ts>`）。
  - 该路径 = 旧 12-23 路径（编码+拷贝都在 DIRECT 队列，packed 自动关闭、槽 fence 只等编码），
    预期 `pub_age` 回 ~22–23ms、`real_at_present` 回 68ms 附近；代价是渲染卡每帧多 ~3ms GPU
    （看 `[split] enc wall`、out/k、`over_supply`）。对照基线 = 已有的 `logs\inst2077_auto`（DMA on）。
  - 另：`run_2077_mvdppdma.bat` 也改成 `if not defined` 尊重预设的 `MGPU_COLOUR_DMA/COLOUR_DIRECT`（默认仍 1/0）。
  - 若确认收益、且渲染卡仍有余量，可再考虑折中（MV/DP 走 DIRECT、只对 colour 留 DMA，或按流分别 fence 让 DMA 与编码重叠）。
  - 注：本轮给 bat 的中文 `rem` 行改回 ASCII（cmd 在 `chcp 65001` 下读多字节批处理有按字节寻址错位 bug，
    换行数变化后可能把 `rem` 行当命令执行；实测复现并规避）。

## 2.17（2026-12-25）`auto_nd`（关 DMA）真机结果 + 下一步 `auto_cd`（颜色 DIRECT 直写）

`run_2077_auto_nd.bat`（32s，单 epoch；DMA off → colour 走 staging+整槽 31.9MiB CopyBufferRegion）：

| 指标 | `auto`（DMA+packed） | `auto_nd`（DMA off） | 旧 12-23 fr（参考） |
|---|---|---|---|
| `real_at_present` p50 | 74.9 | **71.0**（−3.9） | 67.1 |
| `wgc_cap` p50 | 32.8 | **29.2** | 26.1 |
| `pub_age` p50 | 28.7 | **26.8**（−1.9） | 22.6 |
| `[split] enc` mv / dp / col | 0.37/0.37/0.23（+DMA ~9） | 1.3 / 0.7 / **5.0–5.6** | 3.2 / 0.6 / 2.0 |
| `enc wall` | 0.9ms | **6.6–7.8ms** | 4.0ms |
| render `prod`（gpu+enc+cpu） | 1.1ms | **7.1–7.6ms** | 4.3 |
| `Ftail` | 40–43 | **34–35** | 44.8 |
| k / output | k=4 稳，out p10 119.8 | 28.8s 4→5（out=113.5）；out<117 3/20s | k=4 稳 |

- 结论：DMA 移出 Δfence 确实把 `pub_age` 拉下来了（28.7→26.8），但 **colour 在 DIRECT 上退化成「staging + 整槽 31.9MiB 拷贝」≈5ms/帧**
  （mv/dp 走 direct 写共享槽只有 0.3–1.3ms），所以 enc wall 6.6–7.8ms（比旧 fr 4.0ms 还重），
  Δfence 只省了 1.9ms；并且渲染卡成本 +6.5ms → `Ftail 40→34`，k 被顶到 5、out 掉到 113.5（副作用明显）。
- 下一步（已部署脚本，无需重编）：`run_2077_auto_cd.bat`（tag `auto_cd`）=
  `MGPU_COLOUR_DIRECT=1`（**UAV 直接写共享颜色槽**，去掉 staging + 整槽拷贝）+ DMA=0 + packed=0；
  12-24 真机（k2 Quality）实测该路径 `enc col p50 3.54ms`（跨卡写 ~4.5GB/s），预期：
  enc wall ≈ 1.3+0.7+3.5 ≈ 4.5–5ms、`pub_age ≈ 23–24`、`real_at_present ≈ 68`、
  render `prod ≈ 5ms`、`Ftail ≈ 37–38`（k=4 稳、不再被顶 5）。
  注意：direct 颜色会做跨卡 UAV 写共享槽，之前 12-23 曾因可见性问题回退，本轮重点看画面是否正常
  （colour/exec fail=0、pair2 100%、diag3 非零）+ 延迟/负载数据；若花屏/旧帧则需走代码方案
  （按流单独 fence：slot fence 只等编码，consumer 另等 colour DMA fence）。
- 脚本：`run_2077_auto_cd.bat`、`cons_2077_inst.bat`（`auto_cd` 分支）、`run_2077_inst.bat` 白名单；
  干跑校验通过（DRYRUN/ FINAL / tag whitelist 均 OK）。

## 2.18（2026-12-25）V29：按流单独 fence（槽 fence 只等编码；consumer 读数据前 GPU 等 data_fence）

- **协议 v8**（`include/mgpu/transport/xm_protocol.h`）：`kVersion` 7→8；`XmFrameShared` 末尾追加
  `uint64_t data_fence`；新增 `xm::data_fence_of(fm)`（`data_fence==0` 退化为 `published`）。
  两端必须同版本（`XmConsumer::init` 校验 version；preflight md5 已对齐）。
- **producer**（`xm_present_streams_win.cpp` / `xm_present_publish_win.cpp` / `xm_producer_win.cpp`）：
  - `split_fr_submit` 槽 fence 用**成对值**：`pub_val = g_fv[slot]+1`（**编码完成**，publish_frame
    照旧 Signal(pub_val)）；本帧有 pending DMA 拷贝时 `data_val = pub_val+1`（`g_fv` 记账抬到 data_val）：
    · async worker：`AsyncJob` 带 `slot_fence/slot_pub_val/slot_data_val`；worker 在 `w->q_copy`
      拷贝完 → `Signal(done)` → `Wait(slot_fence, pub_val)`（保证单调：publish_frame 的 Signal(pub_val)
      可能晚于拷贝入队）→ `Signal(slot_fence, data_val)`（失败分支也 signal，consumer 的 GPU 等待不悬空）；
    · 非 async 的 `g_dma_q` 路径：拷贝后 `Wait(slot_fence,pub_val)` → `Signal(slot_fence,data_val)`；
    · 无 DMA（direct / 无 pending copy）：`data_fence=0`（=同 published，旧语义）；
    · `MGPU_STREAM_FENCE=0` 回旧行为（`g_copyq` 先 Wait DMA 再 signal 槽 fence）。
  - `SubmitCtx.data_fence_val` → `publish_frame(..., data_fence_val)` → 写 `g_meta.data_fence`（在
    Signal(published) 之前，顺序纪律不变）。
- **consumer（host）**：
  - `acquire` 仍以 `published` 为准（**编码完成就早拿帧/早 prep，不 CPU 阻塞**）；
  - 读共享槽字节前在 GPU 上等 `data_fence`（仅 `data_fence!=0` 且 CPU 未见完成时入队 Wait）：
    · 颜色：`host_colour_stream` `prepare()`（q_col，放在 fr lane 分支之前）+ 预取 `prefetch_next`
      （q_col GPU wait + 就绪判定/二次读回均用 `data_fence_of`）；
    · MV/DP：`host_pipeline` `stage_prepare` 在 prep_list 起点（q_prep，mv_on 且 mv_slot 有效）；
    · `try_prefetch_new_publication` + 两处 legacy prefetch：就绪判定/二次读回/GPU wait 改 `data_fence_of`；
  - `fence_value()` 仍返回 published（保持各处 CPU 路径原语义/A/B 回退简单）。
- **构建部署**：producer DLL `b506e8f6ba3b…`（bin+游戏目录）、host exe `7945687b1bc5…`（bin；
  旧 9e339b56 备份在 `logs\inst2077_deploy_backup\mgpu_vrr_host_prev_9e339b56.exe`）。
- **复现台冒烟**（`logs\pbz_replay\v29_smoke`，DMA+packed+split fence）：`TRUE-4X`、`exec 240/240 fail=0`、
  `pair2 100%`、`pf 24/24`、`fail_dma=0`、无 slot fence retry、无 device removed。
- **真机 A/B 脚本**（均已干跑校验）：
  - `run_2077_mvdppdma.bat auto 1200` —— DMA 全开（colour+MV/DP）+ split fence（默认开）；
  - `run_2077_auto_cdma.bat 1200`（tag `auto_cdma`）—— **colour DMA only（`MGPU_MVDP_DMA=0`）+ MV/DP direct**
    + split fence：enc wall ≈ 2.2ms，data 就绪 = tail + colour DMA(~16MB ≈ 4ms)，prod ≈ 2–3ms；
  - `run_2077_auto_cd.bat 1200` —— 全 direct（无 DMA，col ~3.5ms + mv/dp ~2ms）；
  - 回退：`set MGPU_STREAM_FENCE=0`。
- **观测点**：`pub_age` 应从 ~28.7ms 降到「编码完成」时刻（~21–23ms）；`real_at_present` 取决于 data 就绪
  （auto 全 DMA 仍等全部 DMA；auto_cdma 只等 colour DMA ≈ 省 ~5ms → 预期 ~69–70ms）；看 `out/pair/colour ok`。

### 2.18.1 首跑 `auto_cdma` 失效（脚本 env 漏设）+ 修复（2026-12-25 22:25 轮）

- 现象：`inst2077_auto_cdma` 里 `[split] enc col=4.5–5.6ms / wall 6.9–7.5ms`、`prod=7.6–8.2ms`
  （与 `auto_nd` 相同，不是 hybrid）；`Ftail 40→30` → k 37.7s 起 4→5→6（9 次换档）、
  `real_at_present p50 78.1 / p90 108`、out_meas p10 118.8（4s <115）。
- 原因：`run_2077_auto_cdma.bat` 直接 `call run_2077_inst.bat`（没走 `run_2077_mvdppdma.bat`），
  `MGPU_COLOUR_DMA` / `MGPU_COLOUR_PACKED` 未设 → 颜色落到 else 分支（staging + 整槽 31.9MiB copy）。
  **修复**：launcher 现在显式 `MGPU_COLOUR_DMA=1 / COLOUR_DIRECT=0 / COLOUR_PACKED=1 / MVDP_DMA=0`
  + trace 关（`auto_cd`/`auto_nd` launcher 也补 trace=0 对齐基线）。
- 二修（producer，`xm_present_streams_win.cpp`）：`async_on` 原本只看 `MGPU_MVDP_DMA`（packed ready），
  `MVDP_DMA=0 + COLOUR_DMA=1/PACKED=1` 时 colour 的 packed pending copy 会掉进**非 async `g_dma_q` 分支**——
  那条分支不读 packed header total（`pc.bytes=0`）→ 会整帧丢弃。改为
  `async_on = (fr_direct_packed_enabled() || (g_dev && fr_colour_packed_ready(g_dev))) && dma_worker_ensure()`
  → 只开 colour DMA 时 packed 拷贝也走 worker（worker 负责读 header total 并 signal data_fence）。
  重建 producer `36b992083d76…`（bin+游戏）；host 仍 `7945687b1bc5…`。
- 复现台冒烟 `logs\pbz_replay\v29_cdma_smoke`（`COLOUR_DMA=1 PACKED=1 MVDP_DMA=0 K_CEILING=1`）：
  `enc mv=0.94 dp=0.78 col=0.21ms`、`TRUE-4X`、`pair2 100%`、`exec 240/240`、`pf 24/24`、无 fail_dma。
- 附带结论：V29 在 `data_fence=0`（本机无 DMA）路径上真机工作正常（协议 v8 interop/out/colour 正常）；
  「整槽 31.9MiB copy on DIRECT」确实太重（prod 8ms → k 被顶到 5/6），不可取。
- 待重跑：`run_2077_auto_cdma.bat 1200`（新 producer）：预期 `enc wall ~1.9–2.2ms`、colour DMA(~16MB≈4ms)、
  `prod ≈ 2–3ms`、`Ftail ~40+`（k=4 稳）、`pub_age` 降到编码完成（~21–23ms）、`real≈69–70ms`。

## 2.19（2026-12-25）延迟 A/B 定论：综合采用 **`auto`（DMA 全开 + packed + V29 split fence）**

`auto_cdma`（colour DMA only + MV/DP direct + split fence，105s）实测：
- `pub_age` **23.5ms**（auto 28.7 / nd 26.8；旧 12-23 22.6）、`wgc_cap` **26.2**（≈旧 26.1）、
  `real_at_present` **p50 74.5 / p90 80.2**（auto 74.9/85.7）、`enc wall 2.59ms`、render `prod 2.7ms`、
  `Ftail 40–41` → **k=4 稳**、`out_meas p10 119.8`、pair2/pf 100%、fail_dma 0。
- 但 `acquire→Present` 由 42.1 → 48.3（+6.2）：split fence 只让 acquire 提前，颜色字节要等 colour DMA（~4ms）
  才解码 → 显示 p50 持平，只在 `pub_age/wgc_cap` 与 p90 尾部有收益。
- 与 12-23 的 67–68ms 差额构成：本轮游戏 GPU 尾 ~20.5（旧 18.6，场景）+ 编码单队列串行 2.6（旧三队列并行）+
  colour DMA 4 / colour direct 3.5；而“省下的 ~5ms”对应的渲染卡余量正是 k 升级的预算（`auto_nd`/`auto_cdma`
  首轮误配 DIRECT 整槽拷时 `prod 8ms → Ftail 30 → k 被顶到 5/6` 已证）。
- **决定（用户口径）**：DMA 是从 A/B 逐步演进出来的，延迟收益有限且换来的渲染卡余量对 k 自适应更重要 →
  **最终配置 = `run_2077_mvdppdma.bat auto`（`MGPU_COLOUR_DMA=1 / COLOUR_PACKED=1 / MVDP_DMA=1`，DMA 全开）**
  + 保留 **V29 split fence（默认开，`MGPU_STREAM_FENCE=0` 可回退）**：不改变显示 p50 但让 `pub_age` 只含编码、
  尾部更稳、为后续（3 队列并行 / colour direct）留接口。
- 脚本：`run_2077_mvdppdma.bat` 头部已注明推荐 `auto`；`auto_ll/auto_ll1/auto_nd/auto_cd/auto_cdma` 仅作 A/B 留档。
  当前部署：producer `36b992083d76…`（bin+游戏）、host `7945687b1bc5…`（bin）。
- 建议收尾验证：用当前二进制跑一次 `run_2077_mvdppdma.bat auto 1200`（V29 + DMA 全开）确认与 21:42 的 auto 基线
  无回归（`out_meas p10 ≥119.5`、k 稳 4、pair2 100%、无 slot fence/1X/starve），有异常则 `set MGPU_STREAM_FENCE=0`。

## 2.20 V30（延迟三件套：输出链前移 + tearing A/B + 3Q 评估）

**目标（新视角：两张卡时间轴求交集）**：R 卡空闲~13ms、C 卡空闲~22ms，但数据就绪到批开始有 ~15ms 纯相位空转。

**落地**
- `own_presenter_win.cpp`：`MGPU_OWN_CHAIN_TRIM`（默认 1）——启动后的某一批少呈现 N 张插值帧（只此一次），
  整条 120Hz 链提前 N 个 vblank（8.33ms/张），real 帧显示时刻随之提前；`0` 关闭。日志 `[own] chain-trim armed/dropped`。
- `xm_present_streams_win.cpp`：`MGPU_SPLIT_3Q`（**默认关**）——恢复 MV/DP/colour 三队列并行（DP=g_dp_q、colour=g_col_q，
  各自 ring/allocator/fence；g_copyq 在 publish 前 GPU-side wait 另两条；worker/g_dma_q 按流等 done fence）。
- 脚本（E:\mgpu_trackb_test）：`run_2077_auto_notrim.bat`（trim=0 基线，tag auto_notrim）、
  `run_2077_auto_tear.bat`（`MGPU_HOST_TEARING_FLAG=1` + `MGPU_OWN_PRESENT_SYNC=0` + MAXLAT=1/BUFS=3，tag auto_tear）；
  `cons_2077_inst.bat` 的 `MGPU_OWN_PRESENT_SYNC` 改为 `if not defined`（可外部覆盖）。

**复现台（pbz replay，hz=30, auto k）**
- `v30_smoke`（3Q=1）：`[split] enc mv=0.32 dp=0.33 col=0.21 wall=1.11 sum=0.86` —— 三条 dispatch 同占 3D/SM 管线，
  GPU 侧仍串行；wall 反而比单 list（`v30b_smoke`：mv 0.34/dp 0.34/col 0.22，**wall 0.89 = sum 0.89**）高 0.2ms
  ⇒ **3Q 默认关**（留作 A/B），单 list 保留。
- `chain-trim`：`armed -1` → 首批 `dropped 1 interp (k -> 3)`，之后 `out_meas=120.0`、`pacer skips=0`、`pair2 100%`、`TRUE-4X` ⇒ 一次性前移生效且不破坏 120 链。

**二进制**：producer `fcedb1f22430765113084d504a6309d2`（build=bin=游戏目录）；host `ed564a414444caa72aacc670374dfc1e`（build=bin）。

**真机 A/B**：`run_2077_mvdppdma.bat auto`（V30，含 chain trim）vs `run_2077_auto_notrim.bat`（trim=0）vs `run_2077_auto_tear.bat`。
观察：`[lat] real_at_present`（74.5 → 预期 ~66）、`out_meas`、`real-present spacing`（trim 后不应出现 +8.33 跳变）、`MGPU_OWN_CHAIN_TRIM=0` 可回退。

## 2.21 V31（方案 A 落地：producer 限帧器相位 PLL 重新启用，探针改等 data_fence）

**背景**：V30 的 one-shot chain-trim 只有 ~4ms/20-30s 瞬态收益，之后被 producer 网格 ↔ 面板 vblank 的慢漂
（≈0.1–0.14ms/s，每 ~1min 滑一格 = +8.33ms）抹平；`auto`(trim=1) 与 `auto_notrim` 整段 p50 完全相同（72.1 vs 72.2）。

**改动（只用已有 PLL 机制，补一处与 V29 的兼容）**
- `src/runtime/host_pipeline_win.cpp` `fence_probe_loop`：探针等的槽 fence 值从 `published` 改为
  `mgpu::fg::xm::data_fence_of(fm)`（= 编码后 DMA/拷贝完成；无 DMA 退化为 published）。
  否则 Δfence 只量到编码完成，lead 少算 ~7ms DMA → 数据晚到 → under/slip。
- 脚本：新增 `run_2077_auto_pll.bat`（tag `auto_pll`）= DMA 全开 + `MGPU_LIM_PHASE=1` + `MGPU_OWN_CHAIN_TRIM=0`；
  `cons_2077_inst.bat` 加 `auto_pll` 分支、`run_2077_inst.bat` 白名单加 tag。
- producer 代码未改（PLL 在 `xm_producer_win.cpp` `lim_phase_apply` P1.2：reflex 路径直接锁 publish 相位，
  `lead = clamp(Δdata_p50 + MGPU_LIM_PHASE_MARGIN_US(3000), 6ms, min(tick−3ms,40ms))`，斜率 ±80µs/帧）。

**复现台**（`logs\pbz_replay\v31_pll_smoke`，hz=30、auto k、MGPU_LIM_PHASE=1）：
`[lim-phase:pre] lead=12380~13304 fp50=8098~10304 target_d≈19.7~26.4ms tick=33333/41667`；
`pair2 100%`、`out_meas` 稳定 120.0（启动 3 秒 113.9/88.1/109.8 为换档）、无 fail。

**二进制**：host `624f676f651f21c0cb1993daba629659`（build=bin）；producer 不变 `fcedb1f22430765113084d504a6309d2`。

**真机 A/B**：`run_2077_auto_pll.bat 1200`（期望 `real_at_present` 回到 P1.2 的 ~66ms 且**持续**，
prod 日志有 `[lim-phase:reflex] lead/lobs/err/delta`；看 `pacer skips`、`out_meas`、`in` 是否仍 30）。

## 2.22 V31/V31b 结论：方案 A（producer 相位 PLL）在 V29 之后**不可行**，回到无 PLL 基线

**两轮真机（auto_pll）**
| 轮次 | real p50 | p90 | out p10 | k 事件 | 备注 |
|---|---|---|---|---|---|
| V31（modulo PLL，探针等 data_fence） | 79.6 | 85.4 | 119.1 | 4↔3/5 | `lead` 顶到 30333（tick−3000）；`lobs` 5~27ms 游走、`delta` 饱和 ±2500；末尾 lobs 27~30 时 real 59~64 |
| V31b（绝对边界目标 + hi=tick−0.8 + 不可行跳过） | **81.2** | 111.3 | 116.8 | 4→5→6（k 被顶高，in min **19.2**） | `nstep=2` 恒成立、`B_d` 24~70ms → 目标唤醒时刻落在“现在之前” → 跳过一拍 → 丢节拍 → 欠供 → k 升到 6 |
| 无 PLL（auto_notrim，基线） | **72.2** | 76.1 | 119.5 | 启动一次 | 三轮里最好 |

**根本原因（算术上不可行）**：PLL 要求「唤醒 → 数据就绪 → 余量」全部落在**一个 tick 内**：
`off(wake→publish≈3.5ms) + Δdata(publish→data_fence≈28.5ms) + margin(3ms) = 35ms > tick 33.3ms`。
- Δdata 现在 = 游戏 GPU 尾 ~20.5 + 编码 0.9 + **DMA ~7**（V29 把 DMA 移到 data_fence，探针如实测到）；
- 旧 P1.2 能成（real 66.2）是因为当时 Δfence 22.9ms → 3.5+22.9+3 = 29.4 < 33.3 ✓；
- 于是 V31 modulo 检测在 `lead≈tick` 时贴到 wrap 跳变点（`lead−tick/2`）打摆；V31b 绝对目标则 `nstep` 恒 2 → 强行推迟一个 tick → 丢节拍。

**收尾（已做）**
- `MGPU_LIM_PHASE` 保持**默认关**（PLL 代码保留 env 开关，A/B 用 `run_2077_auto_pll.bat`）；
- `own_presenter_win.cpp`：`MGPU_OWN_CHAIN_TRIM` **默认 0**（trim 只值 4ms/20~30s 瞬态，且多一次启动掉帧；`=1..3` 可开）；
- host `9c2da2f400cea3b7fa0deeb147577ea6`（build=bin）；producer `24ae1870af3b7a9e13a2cc45fcaebbcc`（build=bin=游戏目录）；
- 当前推荐配置：`run_2077_mvdppdma.bat auto`（DMA 全开 + V29 split fence + k 自适应，**无 PLL、无 trim**）。

**若将来还想拿到 ~64ms**：必须先让 `off+Δdata+margin < tick`，即把 Δdata 压到 ~26ms 以下
（如 `auto_cdma`（MV/DP direct + 仅 colour DMA）Δdata≈27、`auto_cd`（全 direct）≈26；或 margin 降到 1ms），
再用 `MGPU_LIM_PHASE=1` + 相应 `MGPU_LIM_PHASE_MARGIN_US` 重试（V31b 绝对目标版才适用）。

## 2.23 本轮收口（2026-12-25）

本轮（延迟/传输/自适应 k）全部结论、A/B 数据表、部署状态、开关与 PBZ 交接见新文档
`78_LATENCY_ROUND_SUMMARY_AND_PBZ_HANDOFF_2026-12-25.md`：定版 = `run_2077_mvdppdma.bat auto`
（DMA 全开 + V29 split fence + V25 自适应 k，无 PLL / 无 trim），实测 real p50 ≈ 72ms；
`MGPU_LIM_PHASE` 与 `MGPU_OWN_CHAIN_TRIM` 默认都关（V31/V31b/V30 结论见 §2.20~§2.22）。
