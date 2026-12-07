# 19 遥测与量化（Metrics）

## 19.1 职责与边界

把链路变成**可量化、可对照、可回放**的数据：计数器、直方图、事件、JSONL。
指标是**被动 sink**：只读链路状态并累加，**任何字段不得回灌控制**。

## 19.2 验证版事实

| 层 | dynamic_frame | 说明 |
|---|---|---|
| 每批 | `frames.jsonl`（`--metrics-frames`） | 每批一行：k、out_vb、hold、content_ms、pair、成本 |
| 每窗 | `windows.jsonl` | 40 帧/窗聚合：`K_*`/`M*`/`I_*`/`R*` 字段 |
| 事件 | `events.jsonl` | `k_switch/gate/fault/session_reset/...` |
| 逐发布 | `trace.jsonl`（`--df-trace`） | 分离 render 与 wait；pframe 高估 2× 的教训 |
| 热页 | `DfSync` | `pub_seq/pub_qpc/presented_*/link[]/cap/pace`，cacheline 隔离 |
| 渲染侧 | `013_render_side.inc` | PDH 3D/Copy、VRAM、NVML；只读、250 ms/1 s、失败降级 |
| 工具 | `scripts/*.py` | `df_solver/df_wave/df_rate_check/df_switch/analyze_windows` |

关键指标口径（必须沿用）：

- 限帧精度 = producer **CPU 相邻发布间隔** `acc_p50/acc_p90`，不是 GPU 节奏。
- 输出率 = `k × 1000 / K_df_batch_ms`；k 用**实测**每批张数（Σn/批数）。
- 欠供/丢弃必须分开：`K_skip_empty`（没帧）、`K_drop_oldest`（我们丢的）、
  `K_reuse_hold`（重复帧）、`K_drop_dup`（WGC 重复）。
- `M1_mean_vb` 不可作帧间距判据（转发统计含插值帧，采样混叠）。

## 19.3 重写现状

| 组件 | 文件 | 状态 |
|---|---|---|
| 指标热路径 sink（累加/rotate/后台写、有界丢最旧） | `include/mgpu/metrics/metric_sink.h`, `src/...` | 完成，单测 |
| 后台写线程 | `include/mgpu/metrics/writer.h` | 完成，单测 |
| telemetry / schema | `include/mgpu/metrics/telemetry.h` | 完成，单测 |
| GPU timer 接口 | `include/mgpu/metrics/gpu_timer.h` | 接口（Windows 实现待接） |
| JSONL 分析器 | `tools/metrics/analyze.py` | 完成（基础版） |
| 输出节奏纯计算（q_meas/CV/间距/游程/预算） | `dynamic_frame/include/mgpu_output_stats.h`（188 行） | 验证版已有，待迁入 `metrics/` + 单测 |
| OSD 单行显示 | `070_osd.inc`（445 行，2.5 Hz，GDI layered window） | 可选，默认关（22） |
| tag/OF/配对 dump | `118/120/110` | 仅诊断开关（22） |

`MetricSink` 的纪律：热路径只做 O(1) 累加；每秒 rotate 一次；写失败丢最旧；
`skip/drop/reuse` 各有独立计数器；绝不阻塞呈现线程。

## 19.4 目标 schema（与旧 JSONL 对齐）

```json
{"t_ms":..., "session":..., "state":"RUN", "k":2, "refresh_hz":120,
 "tick_us":16667, "acc_p50_us":16672, "acc_p90_us":16710,
 "frames_in":..., "frames_pub":..., "frames_pres":...,
 "pair_exact":..., "pair_miss":..., "drop_oldest":0, "skip_empty":3,
 "reuse_hold":0, "drop_dup":0, "out_hz":119.8, "batch_ms":16.7,
 "xefg_frames_presented":2, "xefg_result":0,
 "gpu_busy_p50_us":..., "gpu_period_p50_us":...,
 "pdh_render_3d_pct":..., "vram_render_mb":..., "vram_consumer_mb":...}
```

规则：

1. 每行自洽（同一 1 s 窗口）；缺失字段用 `null`，不填 0 冒充。
2. 字段带单位后缀（`_us/_ms/_hz/_pct/_mb`）；计数器用**增量**还是累计要写清。
3. 事件行带 `level/category/detail`，便于与帧行对齐时间轴。
4. 同一指标只有一个定义；分析器与运行时共用常量（避免“两套口径”）。

## 19.5 验收

- 离线：`test_metrics.cpp`（累加/rotate/有界）、`test_metrics_writer.cpp`
  （后台线程写文件/不阻塞）、`test_telemetry.cpp`（schema/序列化）。
- 真机：`analyze.py` 一条命令输出 p50/p95、`acc_p50≈tick`、
  `drop_oldest=0`、`out_hz≈C`；能按 `k`/`state` 分组。

## 19.6 当前状态

- sink/writer/telemetry + 单测完成；`tools/metrics/analyze.py` 基础版可用。
- **P2-5 已落地（2026-12-04）**：producer 三时间戳 → `WorkSampler`（64 帧）→ 每秒
  `publish_cap`（`cap.work_p50/p95/mean/wait_p50/work_n/samples/gen`，`gen` 最后写）；
  日志 `cap: work_p50=… work_p95=… wait_p50=… n=…`。语义由 `test_p2_pure` 锁定
  （`work+wait ≈ period` 的输入侧）。
- **P5 已落地（2026-12-04）**：`acc_p90/out_hz/drop_oldest/skip_empty/reuse_hold/pair_*` 进 schema；
  `EventRing::write_lines` 崩溃安全导出（`*_events.jsonl`）；producer 侧 JSONL
  （`xess_mfg_producer_metrics.jsonl`）；`output_stats.h`（spacing/q_meas/CV/游程/换档次数）；
  `analyze.py` 新口径 + `test_p5_pure`。
- 待补：与旧 `windows.jsonl` 字段的一一映射表（P8 后按真机 JSONL 对齐）。
