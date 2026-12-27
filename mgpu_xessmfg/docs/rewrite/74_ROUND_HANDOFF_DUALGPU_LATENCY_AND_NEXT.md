# 双卡链路交接：编解码/传输/延迟优化定版（2026-12-23）

> 配套阅读：`72_CODEC_TRANSFER_OPTIMIZATION_HANDOFF.md`（编解码/传输起点与路线）、`73_CODEC_BENCH_FAST_ITER.md`（全部迭代细节与数据，§1~§25）。

## 1. 当前部署状态（E:\mgpu_trackb_test + CP2077）
- 二进制：`bin\xess_mfg_producer.dll`、CP2077 `bin\x64\xess_mfg_producer.dll`、`bin\mgpu_vrr_host.exe`（与 `build\Release` md5 一致，preflight OK）。
- CSO（colour v3 去相关 / MV v3 / depth v3+例外17，19 个 `fr_*.cso`）在 `bin\shaders`、CP2077 `bin\x64\shaders`、`bench\shaders`，备份链 `bin\shaders_prev_dpexc / prev_coldec / prev_mvv3 / prev_v3 / old_20261223`。
- 游戏目录 `bin\x64\mgpu_shim.ini` 关键项：`MGPU_LIM_WAIT_PHASE=reflex`、`MGPU_MARKER=1`（注：stream 颜色模式 marker 不生效）；`fr_codec.cfg=1`。
- 默认消费端 env（`cons_2077_inst.bat`）：`MGPU_OWN_ASYNC=1 / OWN_STREAM_EXEC=1 / PF_DEPTH=2 / PF_RATCHET=0 / HOST_WAITABLE=1 / OWN_WAITABLE=1 / OWN_MAXLAT=4(m3 为3) / HOST_FG_K=4` 等；P1.2 由脚本 `MGPU_LIM_PHASE=1` 开。

## 2. 关键指标基线（2077 4K DLAA+FG，k=4 30→120Hz）
- 码流 **~24.4MB/帧**：colour ~13.2（去相关）、MV ~8.3、depth(fp16) ~3.0。
- 编码（渲染卡）：`enc mv≈3.2 / dp≈0.64 / col≈2.3，wall≈4.2，sum≈6.0~6.4ms`；三队列 HIGH 并行。
- 解码（显示卡）：`col dec≈5.8ms`（与呈现并发）但被 prefetch 隐藏（`prep dec+up2=0`、`col_tail −1.1ms`、`pf hit 98.9~99.9%`）。
- 延迟账本（record→photon ≈ 66~70ms）：record→publish ~4；Δfence **≈22ms**（游戏 GPU 尾 ~18 + 编码 4.2）；fence→ready ~0.4；ready→B（P1.2 后）**~2.6ms**；批内 4 vblank（真帧第 4，B+32.1）；Present→vblank ~3.7；前端点击→record 0~33（均 16.7，未测）；面板响应 1~10（未测）。
- 消费者侧 exec 8.4ms/decode/copy 均不在真帧关键路径。

## 3. 脚本地图（E:\mgpu_trackb_test）
- 短测：`run_2077_inst_fr.bat`（fr=MAXLAT4 + P1.2）、`run_2077_inst_m3.bat`（MAXLAT3 + P1.2）、`run_2077_inst_k3.bat`（固定 k=3，已知供不到）、`run_2077_inst_c3.bat`（auto-k 起 3）。
- 长跑：**`run_2077_long.bat [秒]`**（默认 600s，日志 `logs\inst2077_fr_long`）、**`run_2077_long_m3.bat [秒]`**。
- 对照：`run_2077_inst_fr_lat0.bat`（FIFO, `MGPU_PF_LATEST=0`）、`run_2077_inst_fr_p1.bat`(固定28ms)/`_p1b.bat`(固定24ms)；关 P1 办法：不设 `MGPU_LIM_PHASE`。
- 解析：`inst_2077_report.py preflight|summary`（通用；summary 输出 enc/bytes/lim/cap/pub_age/lat/pf/join/k 等）。
- 复现台：`run_stream_test_fr.bat`（12s，depth2+latest，无 P1）；bench：`bench\fr_codec_bench.exe`（`--streams mv,depth,color --define FR_MV_V3=1 --define FR_COLOUR_V3=1 --define FR_DEPTH_V3=1`）。

## 4. 回退/关闭开关
- `MGPU_PF_DEPTH=1`（回 depth1）；`MGPU_PF_LATEST=0`（FIFO）；`MGPU_LIM_PHASE` 去掉（关 P1.2）；`MGPU_FENCE_PROBE=0`（关探针线程）；`MGPU_TX_Q_PRIO=0`（producer 队列回 NORMAL）。
- CSO 整套回退见 §1 备份链（producer/consumer 必须同步）。

## 5. 下一阶段（新对话）
1. **PBZ 真机/数据集测试**：先把 `run_2077_inst*` 骨架复制改名为 pbz（改 `MGPU_GAME_EXE`/路径/日志 tag），或直接用 harness+PBZ 数据集跑 `run_stream_test_fr.bat`；按 no-P1 → P1.2 两轮对比 `ready−B/real_at_present/Δfence`；
2. **其他游戏真机**：同样先 preflight（DLL/CSO 同步）→ 观察 `[rx]/[fr]/[split]/[gpu]/[lim-phase]` 是否正常、颜色源是否 stream/R10、layout 变化是否触发重启（`MGPU_RESTART_ON_LAYOUT`）；
3. 若某游戏 Δfence 很小/很大，P1.2 会自动按探针 p50+3ms 调 lead，下限 6ms/上限 min(tick−3ms,40ms)；如出现 `[pf-latest]` 丢弃或 spacing 尖峰，先微调 `MGPU_LIM_PHASE_MARGIN_US`（默认 3000）；
4. 可选遗留：PLL 增益/死区微调（0.4→0.3 / 死区 0.4→0.8ms）；前端“鼠标点击→record”真机埋点；k=3 可行性的渲染负载评估。
