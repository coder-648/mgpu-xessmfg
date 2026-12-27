# PBZ 真机延迟基线与账本（2026-12-25 定版）

> 数据源：`E:\mgpu_trackb_test\logs\instpbz_auto`（最新 PBZ 定版运行，01:00:58–01:02:38）；
> 对照：`E:\mgpu_trackb_test\logs\inst2077_auto_notrim`（2077 定版，`run_2077_mvdppdma.bat auto`）。
> 相关：`78_LATENCY_ROUND_SUMMARY_AND_PBZ_HANDOFF_2026-12-25.md`（2077 定版与 PBZ 接入/修复记录）。

## 0. 运行与配置（归档元数据）

| 项 | 值 |
|---|---|
| 入口脚本 | `run_pbz_mvdppdma.bat auto 1200`（PBZ 经 Steam appid 4115450 启动；配置写 `PBZ\mgpu_shim.ini`） |
| producer 配置 | `COLOUR_DMA=1 / COLOUR_DIRECT=0 / COLOUR_PACKED=1 / MVDP_DMA=1 / STREAM_FENCE=1 / LIM_PHASE=(空) / MARKER=0 / HUDLESS_AS_COLOUR=1`；SL tag lane + FakeSlDlssg + strip DLSSG；`MGPU_LIM_WAIT_PHASE=reflex`（ini 原有） |
| consumer 配置 | `auto k`（`K_CEILING=1 START_K=2 WARMUP=2000`）、`OWN_ASYNC=1 / OWN_STREAM_EXEC=1 / PF_DEPTH=2 / PF_RATCHET=0 / WAITABLE=1 / OWN_MAXLAT=4 / PRESENT_SYNC=1 / HAS_LIMITER=1 / HOST_BUFFERS=6`；`FG_LANE=sl`、`DEPTH_INV=1`、`JITTERED_MV=0`；`COLOUR_PROTO=stream / COLOUR_IMPL=fr_direct / POST_PRESENT=1` |
| 二进制 | host `a5f27daf6f2c134f514dc34aa6285bf0`；producer `053c58cd83f289fae91669fa37ccc5ac`；fakerFG `669ac2cbc69fb4cb15fb24bacd30ec94`（build = bin = PBZ 目录） |
| 段 | epoch6（启动后稳态）：2718 帧 / ~90s；传送触发 1X → graceful exit 43 → epoch8 重启：438 帧 / ~15s |
| 健康度 | `out_meas 118–120`、`pair2 100%`、`colour fail=0`、`fr-job fail=0`、`DEVICE_REMOVED=0`、`pacer skips=0`、`rpp≈1.00` |

统计口径：
- 百分位来自 **1 Hz 窗口均值**（`[lat]` / `[colour]` / `[host] rate` / `[host] cap` 行）：p50/p90 均为窗口均值的分位；
  `real_at_present` 另有“窗口内 max 的 p90”（见 §1 备注）。
- `real_at_present` = marker（产端记录/Evaluate 时刻，ms 模 4096）→ 自绘 Present 返回；
  `wgc_cap` = 同 marker → 颜色流 consumer acquire；`pub_age` = producer publish 时间戳 → consumer acquire。
- PBZ 游戏侧来自 `reflex_markers.csv`（QPC µs：SimulationStart/End、RenderSubmitStart/End、PresentStart/End）
  与 `gpu_busy_pbz.csv`（GPU busy ms）；2077 游戏侧参考 78 的既有记录。

## 1. 总览（稳态）

| 指标 | PBZ 整体（85 窗） | PBZ k=3（58 窗） | PBZ k=4（24 窗） | 2077 定版 k=4（86 窗） |
|---|---|---|---|---|
| 输入 / 输出 | in p50 39.9 Hz → out p50 120.0 | 40.0 → 120.0 | ~30 → 120.0 | 30.0 → 120.0 |
| **real_at_present mean / p50 / p90** | **61.8 / 56.4 / 82.8 ms** | **53.8 / 51.4 / 60.8** | **75.3 / 73.4 / 96.4** | **72.1 / 72.1 / 76.1** |
| （备注）窗口内 max 的 p50 / p90 | 63.0 / 110.0 ms | — | — | 79.0 / 79.0 |
| wgc_cap（marker→acquire）mean / p50 / p90 | 21.4 / 20.1 / 29.2 | 19.5 / 19.4 / 22.7 | 24.1 / 21.6 / 39.1 | 25.8 / 25.5 / 29.3 |
| pub_age（publish→acquire）mean / p50 / p90 | 17.3 / 16.5 / 22.1 | 16.6 / 16.6 / 20.4 | 19.1 / 16.2 / 29.4 | 21.6 / 21.4 / 24.0 |
| 编码 wall p50（mv/dp/col） | **0.53 ms**（0.16/0.16/0.21） | 0.53 | 0.53 | 0.92 ms（0.35/0.35/0.22） |
| 码流 MB/帧（mv/dp/col） | 7.94 / 6.64 / 15.88（30.5） | 同 | 同 | 13.64 / 9.93 / 15.25（38.8） |
| 游戏帧耗时 work_p50 mean / p50 / p90 | 27.2 / 25.1 / 33.0 | 25.2 / 24.9 / 25.8 | 31.3 / 32.7 / 33.2 | 32.2 / 33.1 / 33.4 |
| 限帧等待 cap wait mean / p50（producer） | 19.6 / 19.5 | — | — | 18.9 / 20.1 |
| k 窗口分布 | k3:58, k4:24, k2:1, k5:2 | — | — | k4:78, k3:7, k2:1 |

结论：
- PBZ 轻/常态场景以 **k=3（40Hz 输入）** 为主：`real_at_present` p50 **51.4ms**（p90 60.8），比 2077 定版 k=4（72.1ms）低约 **20.7ms**；
  主要来自批内铺开少 8.3ms + 游戏帧耗时 25 vs 33ms + 数据面/取批相位少约 4–5ms。
- **同 k=4**：PBZ p50 73.4 vs 2077 72.1（基本持平），但 PBZ p90 96.4 更差——k=4 窗口集中在重场景过渡（work≈33ms，见 §4）。
- 编码极轻（0.53ms/帧；PBZ MV/DP 分辨率 2562x1441 比 2077 4K 小、字节少 21%）；
  数据面瓶颈不在编码，而在取批相位 + 消费端 GPU 批次处理 + 批内铺开。

## 2. 延迟账本（均值口径，闭环校验）

`real_at_present ≈ wgc_cap + 消费端 GPU 三段 + (k−1)×8.33 + waitable`

| 阶段 | PBZ k=3 | PBZ k=4 | 2077 k=4 |
|---|---|---|---|
| marker→consumer acquire（wgc_cap，含取批相位） | 19.4 | 24.1 | 25.8 |
| 消费端 GPU：colour decode/copy | 2.2 | 2.2 | 1.41 |
| 消费端 GPU：MV/DP decode + upscale | 4.8 | 4.8 | 4.67 |
| 消费端 GPU：XeFG/批 exec | 7.5–7.8 | 7.5–7.8 | 8.46 |
| 批内铺开 `(k−1)×8.33` | **16.7** | **25.0** | **25.0** |
| present waitable 平均 | 2.4 | 2.4 | 4.23 |
| **合计（推算）** | **53.2** | **66.2** | **69.9** |
| **实测 real mean** | **53.8** | **75.3** | **71.2** |
| 差值 | +0.6 | +9.1（重场景尖峰/额外等待） | +1.3 |

补充实测（1 Hz 窗口）：
- `[own] take avg` p50 ≈ 0ms（偶发 max 33ms 对应首帧/切换）；`own pacer skips=0`；
- `loop prep 0.39–0.45ms`、`wf capture 0.79–0.80ms`、`fr-job 37–52us`、`mt pacing ≈0`；
- `floorW 4.08ms`（k=3 时）、`waitable max p90 37.3ms`（偶发尖峰）；
- `wgc_cap` 含取批相位：批周期 25ms（k3）/33.3ms（k4），半批≈12.5/16.7ms；
  按此推算纯数据面（编码 0.53 + 传输/DMA ≈5–6ms）约 6–7ms/帧，与 78 中 2077 的 ~7ms DMA 同量级。
  **注意**：DMA 时间是按字节量/2077 实测比值推算（PBZ 30.5MB/帧 @40Hz ≈ 1.22GB/s；2077 38.8MB @30Hz ≈ 1.16GB/s），
  当前日志没有直接 DMA 时长埋点。

## 3. 游戏侧时间线（PBZ `reflex_markers.csv` / `gpu_busy_pbz.csv`）

epoch6 稳态（marker 连续段 2829 帧 / 74.3s）：

| 区间 | p50 | p90 | 备注 |
|---|---|---|---|
| SimStart→SimEnd | 5.74 ms | 9.25 ms | 游戏模拟/输入段 |
| RenderSubmitStart→End | 16.98 ms | 23.18 ms | 渲染线程提交（与 Present 线程有重叠） |
| PresentStart→PresentEnd | 3.28 ms | 6.16 ms | Present 调用 |
| **SimStart→PresentEnd** | **21.32 ms** | **37.11 ms** | 游戏 CPU 跨度（对照 2077 ≈20.2ms） |
| SimStart 周期（输入网格） | 25.0 ms | 33.33 ms | p50 对应 k=3(40Hz)，p90 对应 k=4 窗口 |
| GPU busy（稳态 2489 帧） | **20.2 ms** | 23.7 ms | 平均 19.7（对照 2077 GPU 尾 ≈20.5ms） |

- 输入采样平均等待 ≈ 半周期：k=3 时 12.5ms、k=4 时 16.7ms（均匀到达假设）。
- 因此输入→marker 固定成本（输入等待 + 游戏 CPU 21.3 + GPU 尾 20.2）约 **54ms（k3）/58ms（k4）**，
  其余为我们的取批/解码/插值/批铺开 + 上屏。

## 4. 分段数据

### epoch6（启动后稳态，71 个 1Hz 窗口）
- k 分布：k3 55 / k4 15 / k2 1；`in` 主要 40Hz。
- `real_at_present` mean 58.8 / p50 55.0 / p90 74.5；`wgc_cap` 20.9 / 20.1 / 24.4；
  `pub_age` 17.0 / 16.6 / 21.9；`work_p50` 26.5 / 25.0 / 32.7。

### 传送后 epoch8（重场景重启，14 个窗口）
- k 分布：k4 9 / k3 3 / k5 2；`work_p50` p50 32.7（in 网格 33.3ms）。
- `real_at_present` mean 77.1 / p50 67.5 / **p90 108.9**；`wgc_cap` 23.6 / 20.2 / 39.1；
  `pub_age` 19.2 / 16.3 / 29.4；marker 连续段 608 帧/17.6s：SimStart 周期 p50 33.19ms、
  SimStart→PresentEnd p50 27.84 / p90 63.89；GPU busy p50 19.1 / p90 23.0。
- 结论：重场景变慢主要来自游戏帧耗时 25→33ms + k 4→5 的批铺开 + 偶发大帧（wgc_cap/real 尾部），
  链路/重启本身正常（out 118–120、pair2 100%、fail=0）。

## 5. 可优化空间（按量级）

1. **k 仍是最大杠杆**：PBZ k=3 → p50 51.4ms；k=4 → 73.4ms。保持轻场景 k=3、重场景按需升 4 已生效；
   再往下需游戏降负载（native 40fps→更高）而不是链路侧。
2. **批内铺开 (k−1)×8.33**：k=3 占 16.7ms、k=4 占 25.0ms（结构项，占总延迟约 1/3；顺序倒置此前已否决）。
3. **消费端 GPU 段**（~14.5ms/批）：`col dec 2.2ms`（HDR10 stream，比 2077 的 1.41 高 0.8ms）、
   `prep dec+up2 4.8ms`、`exec 7.5ms`。可试 `MGPU_MVDP_DMA=0`（auto_cdma 类，缩短 data_fence 等待）
   或 colour stream 解码路径优化，预期 1–2ms 级。
4. **取批相位**：`wgc_cap/pub_age` 中约半个批周期的量化等待由消费端取批节奏决定；
   `PF_DEPTH=2`/`OWN_ASYNC=1` 已是供给/延迟折中（78 已验证再加深收益为负）。
5. **尾部**：PBZ 重场景 p90（96–109ms）来自游戏 work 尖峰（p95 40ms）与取批抖动（wgc_cap p90 39ms），
   可后续结合 `gpu_busy_pbz.csv` / `lim_trace.csv` 定位具体场景事件。

## 6. 归档清单

| 文件 | 内容 |
|---|---|
| `logs\instpbz_auto\summary.txt` | `inst_2077_report.py summary` 输出（enc/dec/pub_age/lat/host/CSO 等） |
| `logs\instpbz_auto\latency_report.md` | 本文档副本（与运行数据同目录） |
| `logs\instpbz_auto\cons\gamepbz_consumer.log` | consumer 全量日志（[lat]/[host] rate/[gpu]/[own]/[pair] 等） |
| `logs\instpbz_auto\prod\xess_mfg_producer.log` | producer 全量日志（[split]/[cap]/[lim]/epoch/relayout） |
| `logs\instpbz_auto\prod\reflex_markers.csv` / `present_trace.csv` / `gpu_busy_pbz.csv` | 游戏侧 marker / Present / GPU busy |
| `logs\instpbz_auto\cons\events_consumer.csv` / `host_metrics.jsonl` | k_ceil 换档事件 / 1Hz consumer 指标 |
| `logs\inst2077_auto_notrim\` | 2077 定版对照数据 |
| 本文档 | 汇总表、账本、口径与结论（分析脚本为一次性 Python 解析上述日志，无独立产物） |
