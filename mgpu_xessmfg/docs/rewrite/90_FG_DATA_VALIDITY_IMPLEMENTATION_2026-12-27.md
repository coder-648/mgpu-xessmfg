# 90 FG 数据有效性落地（89 §2）：Producer 判定 + kFrameDataInvalid + Consumer DataHold1X（2026-12-27）

> 依据：`89_ROUND_HANDOFF_WUCHANG_BUS_AND_FG_DATA_VALIDITY_2026-12-27.md` §2。
> 核心语义：**数据结构无效 ≠ game FG off** —— session / worker / k / pacer 都不动，
> 1X 真帧保活；恢复时统一复位（prev invalid + cut(2) + self-pair）。

## 1. 协议（`include/mgpu/transport/xm_protocol.h`）

`XmFrameShared.flags` 新增（版本仍 v8，flags 位向后兼容）：

| 位 | 名称 | 含义 |
|---|---|---|
| 1<<11 | `kFrameDataInvalid` | game FG 仍 ON，但本帧数据不完整/不正确（producer 不发 full record） |
| 1<<12 | `kFrameCameraFallback` | 相机/矩阵缺失 → 显式 fallback（帧仍有效） |
| 13..16 | `kFrameDataReasonShift/Mask` | 4-bit reason（0..15，见 `data::reason_name`） |

辅助：`frame_data_reason_of(flags)` / `frame_data_reason_set(flags, reason)`。
数据无效 publication 固定同时置 `kFrameColourOnly | kFrameDataInvalid + reason`，
因此既有消费端「跳过 MV/DP 解码/预取、1X 直通」路径天然生效。

## 2. 平台无关纯逻辑（新头文件 + 单测，Linux 可跑）

### 2.1 `include/mgpu/transport/fg_data_validity.h`

- `data::Reason`（0..15）：`ok/mv_missing/depth_missing/mv_stale/depth_stale/tag_stale/
  dim_mismatch/camera_invalid/enc_fail`（producer）+ `mv_zero_frozen/mv_frozen/
  output_degenerate/execute_fail/colour_stale/camera_switch/colour_only`（consumer/内部）。
- **`producer_evaluate(ProducerFrameFacts)`**（权威判定）：
  - MV/DP 存在且尺寸非 0、MV/depth 尺寸一致、声明尺寸（`stream[MV].width/height`）与
    实际资源一致 → 否则 `mv_missing/depth_missing/dim_mismatch`；
  - `MGPU_FG_FRAME_MV_SUSPECT` → `mv_stale`；
  - tag 新鲜：`f->seq <= 上次有效 seq`（或 seq=0 时 `frame_qpc_ms` 未前进）→ `tag_stale`；
    **同一发布帧内第二条 record lane（同 g_seq）不判 stale**；
  - 有相机/矩阵但非 finite 或基向量退化 → `camera_invalid`；
  - 无相机且无矩阵 → 仍有效，但 `camera_fallback=true`（显式标记）；
  - `colour_fresh/enc_ok` 预留（colour 由 api_present 硬门校验，enc 由提交失败路径计数）。
- **`ConsumerDataHold`**（DataHold1X 状态机）：
  - 输入 `ConsumerObservation`：publication、`colour_only`、`data_invalid`、reason、
    camera fallback/known、MV 零/冻结（预留）、execute_failed、output_degenerate；
  - 任一 invalid → `hold_1x=true`（`enter_hold` 仅首次）；hold 中连续
    `recover_valid_frames`（默认 2）帧有效 full record 才 `recover=true`；
  - 计数：`holds/recoveries/hold_frames/hold_ms_total/hold_ms_max/data_invalid_frames/
    colour_only_frames/camera_fallback_frames/camera_switch_holds/exec_fail_frames/
    output_degenerate_frames`；相机来源切换边沿 hold N 帧（`camera_switch`）。
  - 无 publication（starve）不改变 hold 状态、不额外计帧。

### 2.2 单测：`tests/test_fg_data_validity.cpp`（已加 `tests/CMakeLists.txt`）

覆盖 producer 15 项判定 + consumer 10 组场景（迟滞/恢复/计数/内容兜底/相机切换/禁用开关）。
Linux 本地验证：`g++ -std=c++17 -I mgpu_xessmfg/include mgpu_xessmfg/tests/test_fg_data_validity.cpp`
→ `=== PASS (fail=0) ===`；`cmake --build mgpu_xessmfg/build-verify --target
mgpu_fg_data_validity_tests` 通过。

## 3. Producer 接入

### 3.1 判定与降级（`src/transport/xm_record_win.cpp`）

- 早期失败：缺 MV/DP（`mv_missing/depth_missing`）、MV/depth 尺寸不一致（`dim_mismatch`）
  → `g_pending.valid=false` + `data_note_invalid(reason)`（仅 `g_game_fg>0` 时）。
- 相机填充后：组装 `ProducerFrameFacts` 调 `producer_evaluate`；无效 →
  `data_note_invalid(reason)`、`g_pending.valid=false`、return（本帧不发 full record）；
  有效：记录 last-valid 追踪（`g_data_last_tag_seq/qpc/gseq`），`camera_fallback` 时
  `g_meta.flags |= kFrameCameraFallback`。总开关 `MGPU_FG_DATA_VALIDATE=0` 回退旧行为。
- `src/transport/xm_producer_win.cpp`：`submit_streams` 失败 → 计 `enc_fail`（本帧不发布，
  消费者 starve→1X 兜底），不污染下一帧 colour-only marker；`producer_reset_state` /
  layout reset 调 `data_validity_reset()`。
- 状态与计数（`xm_producer_state.h/.cpp`）：`g_data_invalid_reason/seq`、
  `g_data_valid_last_ms`、`g_data_invalid_frames/valid_frames`；
  `data_note_invalid` 打 `[fg-data] P: data invalid reason=<n> seq=...`（reason 变化时）
  + 1Hz `[fg-data] P: invalid_1s=... invalid_total=... valid_total=...
  last_valid_age_ms=... reason=...`。

### 3.2 colour-only 1X 保活（`stream_colour_present_hook`）

- 同 `g_seq` 的 invalid marker → 发布 `kFrameColourOnly | kFrameDataInvalid | reason`；
- **不**触发 `fg_enabled=0`（原 150ms menu 判定）与 `EvStreamPause/teardown`；
- 证据链：`fg_governor` 在 fakerFG（同进程），每次 Evaluate/tag 已调用
  `fg_governor_fg_evidence()`；producer DLL 不链接 `fg_governor_win.cpp`。因此数据无效帧
  （game FG 仍 ON）期间证据仍由 fakerFG 持续刷新，不会触发 `EvStreamPause/teardown`
  （同 sid/同 worker）。

## 4. Consumer 接入（DataHold1X）

- `IColourSource` 新增 `packet_flags()`（Stream 源返回本 publication 的 `XmFrameShared.flags`）。
- `HostCtx` 新增 `data_hold / data_hold_cfg / data_hold1x / data_hold_log_ms` 以及
  `data_exec_fail_seq` / `data_degen_seen` 等异步信号。
- `src/runtime/host_pipeline_win.cpp`（`stage_capture_packet`）：
  - 由 `packet_flags()` 构造 observation（`colour_only/data_invalid/reason/camera_fallback`）；
  - Execute 失败（`host_present_win.cpp` 在 `!ok` 时 `data_exec_fail_seq++`）与输出退化
    （`own_presenter_win.cpp` 在 diag `NOT-4X` 时递增 `own_presenter_degenerate_count()`）
    转成一次性 `execute_failed/output_degenerate` 观测；
  - `hold_1x` → 强制 `h.frame_colour_only=true`（沿用既有 1X 路径：不 Execute、不喂
    `iv_in`/meter、`PrepSlot.colour_only/starve1x`、presenter real-only；**k/FsrGear/
    session/worker 不变**）；
  - `enter_hold` → `[fg-data] hold reason=<name> frames=... ms=... seq=...`；
  - `recover` → `own_prev_invalid=true`、`prev_mv_slot=0`、清 prefetch、`request_cut(2)`、
    打 `[fg-data] recovered reason=... frames=... ms=... valid_streak=... -> prev invalidated
    + cut(2) + self-pair`（与既有 85 §16.2 恢复语义一致）；
  - hold 期间 1Hz `[fg-data] C: holding=1 reason=... holds=... recoveries=...
    hold_frames=... hold_ms_total=... hold_ms_max=... data_invalid=... colour_only=...
    exec_fail=... degen=... camera_fb=... camera_sw=...`。
- `src/runtime/host_pacing_win.cpp`：ring re-init / 新布局 → `data_hold.reset()` + 重置
  信号 seen 值。
- 回退/调参（env，消费端）：
  - `MGPU_FG_DATA_HOLD=0`：关闭 DataHold（退回旧的立即边沿复位）；
  - `MGPU_FG_DATA_RECOVER_VALID=1..8`（默认 2）：恢复迟滞帧数；
  - `MGPU_FG_DATA_MV_ZERO_LIMIT / MGPU_FG_DATA_MV_FROZEN_LIMIT`（默认 3，0=关）；
  - `MGPU_FG_DATA_CAMERA_EDGE`（默认 2，0=关）。

### 已知边界（本轮范围）

- MV 全零/冻结的 GPU 轻量内容采样（readback/指纹）状态机与 reason 已就绪，但**默认未接**
  实际 GPU 采样；harness 可通过 producer `kFrameDataInvalid`（`mv_suspect` 等）覆盖同类
  降级路径。后续如需真内容判定可在 prep 后对 MV 小样本做 `MGPU_FG_DATA_MV_SAMPLE=1`。
- `enc_fail` 在 submit_streams 失败时只计数 + 本帧不发布（走既有 starve→1X），尚未在同帧
  补发 colour-only（需要重新编码颜色列表，成本/风险另评估）。
- camera fallback 缺失不判无效（按 89 §2.3「或显式标记 fallback」），只在来源切换边沿 hold。

## 5. 复现台（`tools/fm_fakefg_win.cpp`）

- `HARNESS_DATA_SCRIPT="mode:ms,mode:ms,..."`（循环；`--data-script` 等价）：
  `valid / no_mv / no_dp / stale_tag / mv_suspect / dim_bad / colour`。
  - `no_mv/no_dp`：stream resource=null；`stale_tag`：fr.seq/frame_qpc_ms 不更新；
    `mv_suspect`：置 `MGPU_FG_FRAME_MV_SUSPECT`；`dim_bad`：`stream[MV].width/height`
    与资源尺寸不一致；`colour`：不调 sink（game FG 保持 ON，只发 colour-only）。
  - 每段切换打 `[harness] data-script -> <mode> t=...s`。
- `tools/perf/win/run_fg_data_invalid.bat`：默认脚本
  `valid:3000,no_mv:1200,valid:2500,stale_tag:1200,valid:2500,mv_suspect:1200,valid:2500,dim_bad:1200,valid:2500,colour:1200,valid:4000`，
  stream packet + bus on，结束跑 `verify_fg_data_invalid.py`。
- 判据：`[fg-data] P:` 出现 data invalid 且 reason ∈ {mv_missing, depth_missing,
  tag_stale, mv_stale, dim_mismatch}；C 出现 `hold` 与 `recovered`；`exec_fail=0`、
  `DEVICE_REMOVED=0`、无 worker 重启。
- `inst_2077_report.py summary` 新增 `--- fg data validity (DataHold1X) ---` 段
  （C holds/recoveries/max_hold_frames/max_hold_ms/reasons、P data_invalid_events/
  invalid_total/reasons、harness 段落计数）。

## 6. Wuchang 真机复测（下一轮，`run_wuchang_bus_inst.bat 120`）

1. 地图传送 / 长载入 / 过场 / 菜单切换 / Win+Tab / 切档：
   - 检查 `[fg-data] P:` / `[fg-data] hold/recovered/C:` 计数与 summary
     `--- fg data validity ---` 段；理想情况多数异常走 **data-invalid colour-only**
     （不触发 `EvStreamPause`、`standby reuse`、worker 重启）；
   - 若仍出现 `stream starve -> 1X`（>120ms 无 publication），确认恢复仍为
     `resumed -> prev invalidated + cut(2) + self-pair`。
2. 长载入 `EvStreamPause → resume_tx (evidence)` 完整路径（第二轮未触发）：
   - 期望 P 日志 `event=pause_tx` 后 `event=resume_tx sid=... (evidence)`，**无新 sid**；
   - `[sup] standby reuse` / `[sup] worker exit` 不出现（载入 < 20s）。
3. 插值复核：
   - k=4 `4X-VERDICT: TRUE-4X`；k≥5 样本（`SKIP-K` 之外用专门样本复核多帧差异）；
   - DataHold 恢复后首批 `EXPECTED-REAL`（self-pair）→ 随后 `TRUE-4X`，无果冻状错位/残影。
4. 回归：`pair2`/`marker` 100%、`out_meas≈116–120`、`rpp≈1.0`、`exec fail=0`。

## 7. 构建 / 部署 / 回退

- 构建：Windows 侧 `E:\mgpu_trackb_test\01_build.bat`（cmake Release + ctest；新增单测
  `mgpu_fg_data_validity_tests`）。
- 部署：`deploy_wuchang_inst.bat` 后 `preflight`：**RESULT: OK**（21 cso bad=0；
  fakerFG/dxgi/producer/host/fr_codec.hlsl 一致）。
- 本轮已构建并部署的二进制（2026-12-27，WSL 调 cmd 构建）：
  - `fakerFG.dll` / `dxgi.dll` = `b3df53dd8a98e87604d405c75650a35c`（本轮未改 fakerFG）
  - `xess_mfg_producer.dll` = `e16941f0f3804e51757fe8d9d1591676`
  - `bin\mgpu_vrr_host.exe` = `e14f849d08042a428acb4a09ca416bbb`
  - `bench\fr_harness.exe` = `c0c21c46beb00c00a68fbb806164540e`
- 回退开关（不改代码）：
  - producer：`MGPU_FG_DATA_VALIDATE=0`；
  - consumer：`MGPU_FG_DATA_HOLD=0`；
  - 回退后行为与 89 之前一致（invalid 帧仍会表现为 starve/colour-only 边沿）。

## 8. 本轮源码清单（repo == `E:\mgpu_trackb_test\src` 已同步）

- `include/mgpu/transport/fg_data_validity.h`（新）
- `include/mgpu/transport/xm_protocol.h`（flags/reason）
- `include/mgpu/runtime/colour_source.h`（packet_flags）
- `include/mgpu/runtime/host_ctx.h`（DataHold 字段/信号）
- `include/mgpu/runtime/own_presenter_win.h`（degenerate 计数）
- `src/transport/xm_producer_state.h` / `xm_producer_state_win.cpp`（状态/计数/日志/reset）
- `src/transport/xm_record_win.cpp`（producer 判定 + reason）
- `src/transport/xm_producer_win.cpp`（colour-only invalid publication / enc_fail / 证据）
- `src/runtime/host_colour_stream_win.cpp`（packet_flags）
- `src/runtime/host_pipeline_win.cpp`（DataHold1X + 日志 + 恢复复位）
- `src/runtime/host_pacing_win.cpp`（布局变化 reset）
- `src/runtime/host_present_win.cpp`（Execute 失败信号）
- `src/runtime/own_presenter_win.cpp`（NOT-4X degenerate 计数）
- `tools/fm_fakefg_win.cpp`（HARNESS_DATA_SCRIPT 注入）
- `tools/perf/win/run_fg_data_invalid.bat`、`prod_fg_data.bat`、`verify_fg_data_invalid.py`（新）
- `tools/perf/win/inst_2077_report.py`（summary FG data 段）
- `tests/test_fg_data_validity.cpp`、`tests/CMakeLists.txt`
- 文档：`89`（策略）、本文件、`README.md`
- 附带修复（阻断 Windows/Linux 测试编译）：`include/mgpu/runtime/session_registry.h`
  `kick_handshake` 里的 `MemoryBarrier()` → `std::atomic_thread_fence(seq_cst)` + `<atomic>`。

## 9. 复现台自动测试结果（2026-12-27，WSL 调 cmd 执行）

- 构建：`cmake --build build --config Release --parallel` 全量通过；`fr_harness.exe`
  用 `bench\build_harness.bat` 重建通过。
- `ctest -C Release`：`mgpu_fg_data_validity_tests` **Passed**；整体 55/62 通过，
  7 个失败为既有未提交改动导致（`mgpu_transport_tests/mgpu_proto_tests/
  mgpu_xm_protocol_tests/mgpu_fg_contract_tests/mgpu_p2_pure_tests/mgpu_p3_pure_tests/
  mgpu_credit_gate_tests`，与本轮 FG data validity 改动无关）。
- `run_fg_data_invalid.bat`（`logs\fg_data_verify.txt`）：
  ```
  === FG data validity verify ===
  producer: data_invalid_events=6 invalid_total=201 reasons=dim_mismatch,mv_missing,mv_stale,tag_stale
  consumer: holds=6 recoveries=6 max_hold_ms=1282
            hold_reasons=colour_only,dim_mismatch,mv_missing,mv_stale,tag_stale
  consumer: c_lines=8 worker_restart=0 exec_fail=0 DEVICE_REMOVED=0
  === PASS ===
  ```
- 消费端日志细节（`logs\fg_data_cons\harness_consumer.log`）：
  - 6 种注入段各触发 `[fg-data] hold reason=...`，恢复统一为
    `[fg-data] recovered reason=... frames=37/38 ms≈1219–1282 valid_streak=2
    -> prev invalidated + cut(2) + self-pair`；
  - 恢复后 `[own] prev invalidated ... -> next batch self-pair`、
    `[own] 1X present: FG batch (k 1 -> 4)`；`pair2`/`marker` 每窗口 100%、
    `4X-VERDICT: TRUE-4X`、无 `Execute failed`、无 `ring re-init`/worker 重启；
  - 恢复期 `out_meas` 短时回落后回升、`exec fail=0`、`DEVICE_REMOVED=0`。
- 复现台启动方式修正：新增 `prod_fg_data.bat`（从 `bin\` 复制最新 producer 到 `bench\`
  后启动 `fr_harness.exe`，不再依赖 CP2077 旧部署目录的 producer DLL）。

