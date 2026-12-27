# 89 本轮交接：Wuchang 事件总线真机回归 + FG 数据有效性策略（2026-12-27）

> 本轮从「Wuchang 真机回归准备」做到「两轮真机执行 + 修复 + 复测」；
> 文末的 **FG 数据有效性策略** 是下一对话的落地点（本轮先定方案，未改代码）。

## 1. 本轮完成清单

### 1.1 Wuchang 真机回归准备（scripts / deploy）
- 部署最新二进制到 Wuchang 游戏目录（`deploy_wuchang_inst.bat`）并 `preflight RESULT: OK`（21 cso bad=0；dxgi/fakerFG/producer/host/fr_codec.hlsl 全一致）。
- 脚本（repo `tools/perf/win` == `E:\mgpu_trackb_test` == `E:\mgpu_trackb_test\src\tools\perf\win`）：
  - `prod_wuchang_inst.bat`：写/删 `MGPU_FG_BUS` 与 bus P 调参（`MGPU_FG_ON_QUIET_MS / MGPU_FG_EVIDENCE_TIMEOUT_MS / MGPU_FG_OFF_GRACE_MS / MGPU_FG_STANDBY_TEARDOWN_MS`）。
  - `cons_wuchang_inst.bat`：新增 `bus` tag（DMA/auto-k 同 `auto`）。
  - `run_wuchang_inst.bat`：允许 `bus` tag（run dir `logs\instwuchang_bus`）。
  - 新增 `run_wuchang_bus_inst.bat`（默认 `MGPU_FG_BUS=1`、`MGPU_BUS_INPROC_RESET=1`、warm/hot standby=1、hot delay=1500ms、`MGPU_FG_EVIDENCE_TIMEOUT_MS=1500`、`MGPU_FG_STANDBY_TEARDOWN_MS=20000`）。
  - 新增 `wuchang_bus_kill_worker.bat`、`wuchang_bus_summary.bat`；`inst_2077_report.py summary` 增加 `--- bus mode ---` 段（`[sup]` 计数、bus exit、P 事件数、事件时延 p50/p95/max）。
- 文档：`87_WUCHANG_BUS_REGRESSION_2026-12-27.md`（部署/脚本/步骤/判据/回退）。

### 1.2 首轮真机结果与修复（`88_...md`，已构建部署并二次验证）
首轮暴露：地图传送（game FG 仍 ON，但 >450ms 无 FG 证据）→ evidence 超时误判 off → Pause/1X → 10s standby teardown → 旧 worker 退出；载入结束新 sid 由 hot standby 提升，但 adopt 后 `ring reinit` 走完整 `shutdown+init`，首帧 `present_ready +568ms`、`[mt] pacing=453ms`、`submit=36213753ms`。
已修复：
1. `ProducerSup::advance`：Suspended 且 `want_fg_` 仍 true 时，evidence 在超时内恢复 → **同 sid 立即 EvStreamResume+EvFlushHistory**（真实 eOff 时 `want_fg_=false` 不会误 resume）。
2. `XmConsumer::refresh_fences()`：adopt 后只重开槽共享 fence 句柄（不销毁/重建 16 槽资源）；host 冷 worker 与热备两处 adopt 后路径改走 refresh，失败回退 shutdown+init。
3. `stage_present` 在 `take()` 后刷新 `t_prep0/1`（修首帧 submit 指标爆炸）；first ACTIVE 重置 loop/take 统计并打印 `pacing/attach/ring/other/total` 拆分。
4. `bus_worker && !host_bus_active()` 门控移到 `stage_pacing` 之前。
5. `fg_governor` `bus_env_ms` 走 `shimini::cfg_int`（env > `mgpu_shim.ini` > 默认）。
6. `DiagSlotSnap` 记录本批 `k`；`4X-VERDICT` 在 k≠4 输出 `SKIP-K`（修 k=3 快照/延迟读回误判 NOT-4X）。

### 1.3 第二轮真机结果（当前 `logs\instwuchang_bus`，已生成 summary.txt）
- 单会话 `sid=545259521`：`spawn=1 active=1 present_ready=1`、`reuse=0`、`standby_spawn=1/hot_ready=1`，无 worker 重启/无 teardown；冷启动 `S.spawn→present_ready=2574.7ms`（冷启动基线口径）。
- 短时数据中断全部安全兜底：`starve=9`（单次约 140–594ms）均 `stream starve -> 1X colour, interp KEPT` → `stream resumed -> FG on` + `prev invalidated -> self-pair`；`colour-only -> FG batch ... prev invalidated + scene-cut` 正常出现。
- 性能/稳定：`pair2`/`marker` 每窗口 100%；`out_meas` 稳态约 116–120、rpp≈1.0、flip≈120Hz、`exec stats fail=0`、`DEVICE_REMOVED_lines=0`、无崩溃。
- 插值：k=4 有效样本 8×`TRUE-4X`、2×`STATIC-PAIR`、1×`NOT-4X`（line 9025：`prev-real=6.2`、`out0/1/2 mad≈3.6`，低运动中心区域阈值边缘，非全等真帧）；k≠4 输出 `SKIP-K` 已生效；k 自动档曾到 5/6（`in≈18–25` 时），k≥5 仍建议后续用专门样本复核。
- 末尾 `[sup] hot standby exit code=3221225786 -> respawn in 500ms`：`0xC000013A` 是控制台 Ctrl-C/关闭信号同时命中子 worker（不是运行期故障）；如需消掉可在 shutdown 前先让 S 停 standby worker 或在 bat 结束时避免 Ctrl-C 广播。
- 注：第二轮 `pause_rx` 只在末尾出现，未再次出现长载入触发 `EvStreamPause → 20s → resume_tx (evidence)` 的完整路径；该路径下轮（地图传送/长加载）需再确认日志。

### 1.4 当前二进制（已部署到 Wuchang 目录 + bin，preflight OK）
- `fakerFG.dll` / `dxgi.dll` = `b3df53dd8a98e87604d405c75650a35c`
- `xess_mfg_producer.dll` = `cfc762540449e8ed2128b2ebec86776e`
- `bin\mgpu_vrr_host.exe` = `bc2284fa96f0d8ca45791e76036080a2`

### 1.5 本轮改动源码（repo == E:\mgpu_trackb_test\src 已同步）
- `include/mgpu/transport/xm_consumer.h`、`src/transport/xm_consumer_win.cpp`（refresh_fences）
- `src/runtime/fg_producer_sup_win.cpp`（evidence auto-resume）
- `src/runtime/fg_governor_win.cpp`（bus_env_ms via shimini）
- `src/runtime/own_presenter_win.cpp`（DiagSlotSnap.k + SKIP-K）
- `src/runtime/host_present_win.cpp`（t_prep snapshot after take + guards）
- `src/runtime/host_run_win.cpp`（standby gate 前移、first ACTIVE breakdown、指标重置、adopt refresh_fences）
- `tools/perf/win/{prod_wuchang_inst,cons_wuchang_inst,run_wuchang_inst,run_wuchang_bus_inst,wuchang_bus_kill_worker,wuchang_bus_summary}.bat`、`tools/perf/win/inst_2077_report.py`
- 文档：`87`、`88`、本文件、`README.md`。

## 2. 下一对话落地：FG 数据有效性（game FG ON 但数据不完整/不正确）

### 2.1 结论
需要显式处理。现有兜底覆盖「缺帧/只有 colour」：
- 120ms 无 publication → `stream starve -> 1X colour, interp KEPT`；
- producer `kFrameColourOnly` → consumer `colour-only -> FG batch: prev invalidated + scene-cut(2) + self-pair`；
- 恢复时 `prev invalidated + self-pair`；
但**内容有效性**仍是缺口：
- producer 未按帧验证 MV/DP/tag 是否本帧刷新（stale tag/MV 可能仍配成 full record；`pair2` 在 packet 模式只是同槽同 fence 的结构配对）；
- consumer 的 `sameMv` 只做指针级检测/计数，不做全零/冻结/异常 MV 的内容降级；camera 缺失仍走 `fallback projection` 继续插值；
- Execute 成功但输出退化（重复/全等真帧）只有 diag 观测，没有实时兜底；
- 没有独立的 “FG ON + data invalid” 状态/日志/计数，排查只能从 starve/colour-only 反推。

### 2.2 目标语义
**数据结构无效 ≠ game FG off**：保持 session/worker/k/pacer 不变，1X real-only 保活；恢复时统一 flush history。

### 2.3 建议实现（下一对话）
1. **Producer（权威判定）**
   - 定义每帧有效：colour 新鲜 + MV 新鲜 + depth 新鲜（tag seq/time 变化、非同帧复用）+ 尺寸/格式匹配 + 编码成功 + camera/consts 有效（或显式标记 fallback）。
   - 任一不满足：不发 full record；发 `kFrameColourOnly`（可再加 `kFrameDataInvalid` + reason：`mv_stale/depth_stale/tag_stale/dim_mismatch/camera_invalid/enc_fail`）；game FG 仍 ON 时**不要**触发 `EvStreamPause`/teardown。
   - 计数 `data_invalid_frames / last_valid_age_ms` 写入 producer log/summary。
2. **Consumer（DataHold1X）**
   - invalid/colour-only：只 Present 真帧 1X（必要时 repeat last），保持 worker/session/k；不把 colour-only 当菜单边沿反复重置；
   - 首个有效 full record 或连续 N 帧有效（迟滞）后：`prev invalidated + request_cut(2) + 2 批 self-pair` 恢复；
   - 轻量内容兜底：MV/depth 连续全零/冻结、camera fallback 切换、Execute 失败/输出退化 → 走同一 DataHold1X + 恢复复位；
   - 日志 `[fg-data] hold reason=... frames=... ms=...` / `[fg-data] recovered ...`；summary 增加 invalid 次数与最长 hold。
3. **复现台/测试**
   - `SetOptions(on)` 保持不变，脚本注入：只发 colour / 停发 MV / MV 冻结 / 写全 0 MV / tag 不更新；
   - 判据：session 不变、0 worker 重启、输出 1X real-only、恢复后 TRUE-4X、无残影/撕裂。
4. **真机**：Wuchang 传送/加载/过场/菜单切换时检查 `[fg-data]` 计数与 summary；顺带复测第二轮未触发的长载入 `EvStreamPause → resume_tx (evidence)` 路径与 k≥5 插值样本。

## 3. 相关文档
- `87_WUCHANG_BUS_REGRESSION_2026-12-27.md`：准备/部署/步骤/判据
- `88_WUCHANG_BUS_REGRESSION_RESULT_AND_FIX_2026-12-27.md`：首轮结果与修复
- `84/85/86`：事件总线设计、XeFG 干净重置、上一轮交接
