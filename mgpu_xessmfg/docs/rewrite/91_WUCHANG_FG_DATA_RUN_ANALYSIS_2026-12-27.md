# 91 Wuchang 真机 FG 数据有效性日志分析 + 误触发修复（2026-12-27）

> 日志：`E:\mgpu_trackb_test\logs\instwuchang_bus`（04:27–04:31，~4 分钟，
> `run_wuchang_bus_inst.bat 120`，二进制 producer `e16941f0…` / host `e14f849d…`）。
> 已补生成 `summary.txt`（含 `--- fg data validity (DataHold1X) ---`）。

## 1. 真机结果总览

| 项 | 结果 |
|---|---|
| 会话/worker | 单会话 `sid=2566914049`：`spawn=1 active=1 present_ready=1(+2265ms)`、`reuse=0`、`standby_spawn=1 hot_ready=1`、`wexit=0`、无 teardown；仅末尾 `EvStreamPause reason=1 → 1X keep-alive`，随后 `hot standby exit 0xC000013A`（Ctrl-C 广播，已知） |
| bus 时延 | `S.req_rx→accept_tx` 0.0ms；`spawn→worker_ready` 30.9ms；`spawn→present_ready` 2282.2ms；`S.pause_rx→W.pause_rx` 0.3ms；P 的 `[ev]` 行未进日志（stdout 未落盘 → summary `P_events=0`，仅遥测缺口） |
| 输出/性能 | `out_meas` 采样 256 个：mean **118.9** / min 52.7（k=3 过渡）/ max 121.0；k=4 mean 119.5、k=5 mean 116.7、k=6 mean 117.7；`rpp=1.00`、`flip=118.2Hz`；最终 `exec stats batches=7560 ok=7560 fail=0 sameMv=3` |
| 配对/插值 | `pair2` 256 窗全部 **100%**、`marker` 100%；`4X-VERDICT`：**16 TRUE-4X**、4 STATIC-PAIR、3 SKIP-K（k=3/5/6）、1 EXPECTED-REAL、2 NOT-4X（低运动边缘，见 §2.2） |
| 异常 | `DEVICE_REMOVED_lines=0`、无 Execute failed、无 worker 重启/ring re-init、无崩溃 |
| k 轨迹 | k=3（13 个 rate 样本，含启动）→4（207）→5（24）→6（12）→4/5；k=5/6 期间 out 仍 116.7–117.7，`SKIP-K` 正常；k≥5 多帧差异仍未用专门样本复核 |

## 2. `[fg-data]` 统计与问题定位

summary 段：
```
C: holds=28 recoveries=27 max_hold_frames=59 max_hold_ms=140
   reasons=colour_only:51,output_degenerate:4
C last: holding=1 reason=colour_only holds=28 recoveries=27 hold_frames=59
        hold_ms_total=1577 hold_ms_max=140 data_invalid=0 colour_only=30
        exec_fail=0 degen=2 camera_fb=7613 camera_sw=0
P: data_invalid_events=0 invalid_total=0 reasons=-
```
（注：summary 的 max_hold_frames 取的是 C 行累计 hold_frames，不是单次；单次 hold 由 recovered 行看。）

### 2.1 `colour_only`：26 次 hold 实为 Producer 同帧第二拍泄漏（已修）
- 消费端 hold 原因分布：`colour_only` 26 次（recovered 25 次 + 末尾未恢复 1 次），
  每次恢复 `frames=2 ms=31–78 valid_streak=2 -> prev invalidated + cut(2) + self-pair`；
  `hold_ms_total=1577ms`，单次最长恢复 78ms（末尾那次持续 140ms 后运行结束/暂停）。
- Producer 侧 `[colour] stream(P)` 统计：`colour_only=1` 的 1 秒窗口 **19 次** +
  `colour_only=2` **4 次**（合计 27 条孤立 colour-only，另有末尾退出阶段 `colour_only=30`）。
  与消费端 26 次 hold 一一对应。
- 根因：Wuchang 每帧两次 Present；第一拍带 record 走 full 发布，第二拍无 pending 走
  `stream_colour_present_hook` 的 colour-only 分支。原有「距上次发布 <3ms 去重」在第二拍
  偶发 >3ms 时失败 → 泄漏一条孤立 colour-only publication（此时 game FG 仍 ON）。
- 修复（producer `stream_colour_present_hook`）：`!fg_on_frame && !fg_data_invalid` 时，
  若 `g_game_fg>0` 且距上次**完整** FG 发布 `<100ms` → 抑制 colour-only；真停发超过
  100ms 后仍照常发 colour-only 1X 保活（data-invalid 帧不抑制）。

### 2.2 `output_degenerate`：2 次均为 diag NOT-4X 低运动误报（已修）
- 两次 `4X-VERDICT: NOT-4X` 的 `4X-CHECK@center`：
  - line 4184：`out0-out1=0.3 out1-out2=0.3 out0-real=2.6 | prev-real=4.7`
  - line 8661：`out0-out1=0.1 out1-out2=0.1 out0-real=3.0 | prev-real=5.8`
  三张输出几乎一致但 out 与 real 仍差 2.6–3.0 MAD（低运动中心区域阈值边缘），
  并非「输出全等真帧」退化；旧逻辑把 diag `NOT-4X` 直接当 DataHold 触发 → 2 次不必要
  `hold + prev invalidate + cut(2)`（各 ~62ms）。
- 修复（`own_presenter_win.cpp`）：只有 `NOT-4X` 且 `m_01<=1.0 && m_12<=1.0 &&
  m_r0<=1.0 && b_r0<=20`（输出两两及与 real 均几乎全等）才递增 degenerate 计数。

### 2.3 `camera_fallback` 恒为 1（已修）
- `C last camera_fb=7613`、`camera_sw=0`：Wuchang SL lane 不置 `HAS_CAMERA/HAS_MATRIX`
  flag，但 SL 块实际填充了有效相机基向量；producer 仅看 flag → 每帧都标
  `kFrameCameraFallback`。因来源不切换（`camera_sw=0`）不会触发 hold，但语义不准。
- 修复（`xm_record_win.cpp`）：`has_camera = flag || camera_right/up/fwd 非零`。

### 2.4 starve / 长载入 / data-invalid
- `starve=5`：157ms / 141ms / **750ms** / 141ms / 140ms，全部
  `stream starve -> 1X colour, interp KEPT at k=...` → `stream resumed after starve ->
  FG on` + 恢复时 `prev invalidated + cut(2)`；750ms 那次仍 < evidence 1500ms，
  未触发 `EvStreamPause`。
- `EvStreamPause → resume_tx (evidence)` 完整路径本轮仍未出现（只有末尾暂停），长载入
  >1500ms 场景仍需下轮专门触发确认。
- `P: data_invalid_events=0`：Wuchang 数据中断表现为「不产 record（colour-only/starve）」
  而非「非法 record」；producer 判定路径本身已在复现台 5 种 reason 上验证。

## 3. 修复后复测与部署（2026-12-27）

- 重新构建并部署 Wuchang（preflight OK），新二进制：
  - `fakerFG.dll` / `dxgi.dll` = `b3df53dd8a98e87604d405c75650a35c`（未变）
  - `xess_mfg_producer.dll` = `f06d7522bb041db128dbdc622d940fed`
  - `bin\mgpu_vrr_host.exe` = `f8b73673d12d0cfec4b02db14d4dfb8c`
  - `bench\fr_harness.exe` = `c0c21c46beb00c00a68fbb806164540e`（未变）
- 复现台回归 `run_fg_data_invalid.bat`（`logs\fg_data_verify.txt`）：
  ```
  producer: data_invalid_events=6 invalid_total=199 reasons=dim_mismatch,mv_missing,mv_stale,tag_stale
  consumer: holds=6 recoveries=6 max_hold_ms=1266
            hold_reasons=colour_only,dim_mismatch,mv_missing,mv_stale,tag_stale
  consumer: c_lines=9 worker_restart=0 exec_fail=0 DEVICE_REMOVED=0
  === PASS ===
  ```
  无 `output_degenerate` 误触发（NOT-4X=0）；session/worker 稳定。

## 4. 下一轮 Wuchang 真机关注点

1. `colour_only` 泄漏应显著下降（预计 `<5` 次/场）；若仍 >10 次，检查是否双 Present 间隔
   >100ms 或游戏真实缺帧。
2. `output_degenerate` 计数应为 0（真实全等真帧退化仍会被 `m_r0<=1 && b_r0<=20` 捕获）。
3. `camera_fb` 应接近 0（仅真无相机帧计），`camera_sw` 仍为 0。
4. 仍未覆盖：`EvStreamPause → resume_tx (evidence)` 长载入（>1500ms 无证据）与 k≥5
   插值多帧差异的专门复核。
