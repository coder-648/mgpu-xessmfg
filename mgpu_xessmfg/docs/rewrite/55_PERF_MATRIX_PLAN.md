# 55 · 不同协议的实测矩阵：双卡分环节消耗（交接计划）

> 状态：**计划**（2026-12-14 由 54 的拆分/对齐工作收尾后制定）。
> 目标读者：下一个对话。按 §3 的矩阵跑、按 §5 的表填、按 §4 补埋点即可。

## 1. 要回答的问题

对**四种传输协议**分别回答：

1. **渲染卡（生产者）**每帧花在哪：编码（codec）、拷贝提交、DMA（跨卡写）、等待；
2. **显示卡（消费者）**每帧花在哪：等槽 fence、解码/拷贝、抓取/准备、呈现；
3. 每协议的**跨卡带宽**（MB/帧 × pub/s）与**双卡 GPU 占用**；
4. 换协议后这些数字怎么变（用来判断"该把哪段搬到哪张卡"）。

四种协议（消费者计划里的 per-stream 组合，见 54 §15）：

| 代号 | 计划写法 | 实际 lane | 说明 |
|---|---|---|---|
| `legacy` | `MGPU_TRANSPORT_MODE=codec`（默认） | MV/DP=1 | 旧无损码流（buffer 槽） |
| `fr` | `MGPU_FR_CODEC=1`（或 `d`/`m`） | 对应流=2 | fr_codec（CSO tile 码流） |
| `raw` | `MGPU_TRANSPORT_MODE=raw` | MV/DP=4 | raw buffer 承载 + 纹理拷贝 |
| `rs` | `MGPU_TRANSPORT_MODE=resample` | MV/DP=3 | 降采样纹理（degraded） |

## 2. 现有测量面（本轮拆分后已在跑）

| 位置 | 内容 | 文件 |
|---|---|---|
| `logs/perf_producer.csv` | 每 10s：pub/s、frames/s、work_p50/p95、wait_p50、acc_p50、skip_total | `xm_present_publish_win.cpp` |
| `logs/perf_consumer.csv` | 每 10s：batch/out/in、present/prep/submit/idle ms、acq/starve/drainfail/pairmiss | `host_window_win.cpp` |
| 生产者 `metrics:`（1 Hz） | `cpu(rec_avg sub_avg tot_avg tot_max)`、`wait(slot/dma)`、`bytes(b_mv b_dp b_h)`、`fail(...)` | `xm_present_publish_win.cpp` |
| 生产者 `[perf] 10s` | 同上 10s 汇总（stdout，harness 捕获） | 同上 |
| 消费者 `[fr-job]` | 解码次数/CPU 阻塞 avg,max,fail + fence_wait | `xm_consumer_transport_win.cpp` |
| 消费者 `[diag2]/[diag3]` | 槽字节 / 本地 MV/DP 非零采样（**正确性**，不是性能） | `xm_consumer_win.cpp` |
| 计划对齐三行 | `[host] plan:` / `[tx] ... PLAN=` / `[rx] streams:` | 54 §15 |

**已有能力即可做**：协议间 CPU 与"整卡 GPU work"的粗对比（§3 Phase 1）。
**还缺**：按环节的 **GPU 时间**（编码/解码各多少 µs），需要 §4 的埋点。

## 3. 测试矩阵（Phase 1：先用现有口径）

固定条件：复现台 `fr_harness` + `harness_consumer`，3840×2160 输出，k=2，每项跑 **40 s**，
丢弃前 10 s（换档/建槽），取后 3 个 10s 窗口的中位数。

| # | 协议 | 比例 | 环境变量（消费者/生产者两侧） | 预期 |
|---|---|---|---|---|
| 0 | legacy | auto（4K→33%） | 默认 | 出厂基线（此前复现台口径） |
| 1 | legacy | 100% | `MGPU_MV_SCALE_PCT=100` | 全分辨率：带宽/编码 CPU 最高 |
| 2 | legacy | 50% | `MGPU_MV_SCALE_PCT=50` | 面积↓到 1/4，带宽/编码↓ |
| 3 | fr | 100% | `MGPU_FR_CODEC=1 MGPU_MV_SCALE_PCT=100` | 编码↓、解码↑ |
| 4 | fr | 50% | `MGPU_FR_CODEC=1 MGPU_MV_SCALE_PCT=50` | 同上更强 |
| 5 | raw | 100% | `MGPU_TRANSPORT_MODE=raw MGPU_MV_SCALE_PCT=100` | 编码=0、带宽↑ |
| 6 | raw | 50% | `MGPU_TRANSPORT_MODE=raw MGPU_MV_SCALE_PCT=50` | 带宽↓↓ |
| 7 | rs | 50% | `MGPU_TRANSPORT_MODE=resample MGPU_MV_SCALE_PCT=50` | 降级对照（纹理全尺寸槽） |

> **比例语义（2026-12-14 实测更正）**：`MGPU_MV_SCALE_PCT` 是"MV/Depth 内容分辨率占
> 渲染的百分比"（`xm_tx_layout_win.cpp`）。4K 下 **默认 auto=33%（coarse）**，不是 100%；
> 所以"100% 行"必须显式写 `=100`，否则测到的是 auto。字节 ≈ 面积比例：50% 的槽只有
> 100% 的 ~1/4（实测 mv 8.3 MB vs 33 MB），auto(33%) 约 1/9（3.8 MB）。

执行（每项，脚本已落仓库：`tools/perf/run_matrix.sh` + `matrix.tsv`，见 `tools/perf/README.md`）：
```bash
cd mgpu_xessmfg
bash tools/perf/run_matrix.sh --dry-run              # 先核对将执行的 env/命令
bash tools/perf/run_matrix.sh                        # 7 项 × 40s，日志按 run 分目录
python3 tools/perf/summarize_matrix.py logs/matrix \
        --csv logs/matrix/matrix.csv --md logs/matrix/matrix.md
# 产物（每项）：logs/matrix/<tag>/{run_meta.txt,perf_producer.csv,
#   perf_consumer.csv,xess_mfg_producer.log,harness_consumer.log}
# 汇总器已经实现：丢前 10s、只取 out>0 窗口、后 3 窗中位数、带宽=布局字节×pub/s，
#   并从 [host] plan / [rx] streams 解析 L 值、不一致时打 LANE MISMATCH。
```

## 4. Phase 2 埋点（补"按环节的 GPU 时间"）

### 4.1 生产者（渲染卡）

在 `xm_present_streams_win.cpp` 的独立队列提交段加 **GPU 时间戳**：

1. `CreateQueryHeap(TIMESTAMP, 2×N)` + `ResolveQueryData` 到 READBACK buffer（每 10s 一次，不打断帧）；
2. 采样点：
   - `t0` = 帧开始（list Reset 后第一条命令前）
   - `t1` = 编码结束（最后一个 codec dispatch / copy 之后）
   - `t2` = DMA Execute 前、`t3` = 槽 fence signal 后（DMA 完成由下一帧 wait 时间近似也可）
3. 输出（新 CSV `logs/perf_stage.csv`，`side=P`）：
   `proto,lane_mv,lane_dp,enc_mv_us,enc_dp_us,enc_h_us,dma_us,submit_us,wait_slot_us`

### 4.2 消费者（显示卡）

在 `xm_consumer_transport_win.cpp` 的解码队列 + presenter 加同样的时间戳：

- `dec_mv_us / dec_dp_us / dec_patch_us`（按 lane 分桶，与 `[fr-job]` 合并成一行 `[dec] 10s`）；
- `present_gpu_us`（presenter 的 Execute → Present 之间）；
- 输出 `side=C`：`proto,lane_mv,lane_dp,dec_mv_us,dec_dp_us,present_gpu_us,fence_wait_us`

### 4.4 实现状态（2026-12-14 已落地）

| 位置 | 已实现 | 说明 |
|---|---|---|
| 生产者 `xm_present_streams_win.cpp` | `P/enc_mv`、`P/enc_dp`、`P/enc_tail` | `GpuTimer` 在 `g_copyq`（DIRECT）的 list 上打 4 个 stamp；**段 = 编码（legacy/fr）或 tex→buffer 拷贝（raw）**；raw/rs 无编码 |
| 消费者 `host_pipeline_win.cpp` | `C/conv`、`C/dec_up2`、`C/hud`、`C/pres_copy`、`C/pres_exec` | 复用已有 `gt_prep/gt_pres` 时间戳，**按批**（k 帧）导出 |
| `include/mgpu/runtime/perf_stage.h` | 10 s 窗口 → `perf_stage.csv`（`t_s,side,stage,us_per_frame`） | `MGPU_LOG_DIR` 下，DLL/exe 各写各的行 |
| 未实现 | `dma_us`、`tx_bytes`、`dec_mv/dec_dp` 分 lane | DMA 在 COPY 队列、需独立 heap；解码目前合并成 `dec_up2` |

> 判读注意：`C/*` 是**每批**的 GPU 时间（k=2 → 每输出帧 ≈ 值/2）；
> `P/*` 是每帧。`pres_exec` 是 XeFG 的 `Execute`（与 `[own] gpu: exec` 同口径）。

### 4.3 带宽

`bytes(b_mv b_dp b_h)` 已有（每帧布局字节）。带宽 = `(b_mv+b_dp+b_h) × pub/s`；
**注意（2026-12-14 实测更正）**：fr/legacy/raw 在线上都是**整槽/固定长度整块**拷贝
（`CopyBufferRegion(..., pc.bytes)`）：fr 拷 `tiles × 258 × 4`（4K = 33.44 MB/流），
legacy 拷整槽（`264 words/tile` = 34.28 MB/流），raw 拷 33.23 MB/流。
**压缩没有变成"少拷"**——详见 §8.3；`tx_bytes` 若要量，应直接累加 `pc.bytes`（当前≈槽字节）。

## 5. 结果表模板（每协议一行）

```
proto  pct | out/s | 渲染卡: enc_mv enc_dp enc_h dma wait | GPU work_p50/p95 | 带宽 GB/s
           | 显示卡: dec_mv dec_dp dec_patch present_gpu fence_wait | acq/pub | starve/drainfail
```

判据（用来抓"搬错卡"）：
- `raw`：`enc_*=0`、`dma_us` 应≈带宽/PCIe；若 `dma` 占比 > 30% ⇒ 考虑压缩（fr）或降 pct；
- `fr`：`enc_*` 应显著低于 legacy，`dec_*` 上升；若 `dec` 成为显示卡瓶颈 ⇒ 换 legacy 或把解码挪到计算队列；
- 任何协议若 `wait_slot`/`fence_wait` 变大 ⇒ 是**反压**而不是计算，先看 k / credit 再谈优化。

## 6. 坑（已踩过的）

- 关消费者用 **Ctrl-C/关窗口**，`taskkill /F` 不执行收尾（teardown/fence 清理看不到）；
- 日志目录由 `MGPU_LOG_DIR` 决定，每个 run 前清 `xess_mfg_producer.log`/`harness_consumer.log`；
- 菜单/加载帧 `pub=0` 会污染均值：只统计 `out>0` 的窗口；
- `MGPU_FR_CODEC` 与 `MGPU_TRANSPORT_MODE=raw` 同时设置时，impl 会被规范化成 legacy（54 §15.2）；
- 改协议后先确认三行日志的 `L` 值一致，再谈性能（否则测的是错位路径）。

## 7. 工具落地状态（2026-12-14 交接后）

### 7.1 已落仓库并验证（Linux 可跑的部分）

| 文件 | 状态 | 验证 |
|---|---|---|
| `tools/perf/matrix.tsv` | 7 组矩阵唯一数据源（tag/proto/pct/env/expect_lanes） | `run_matrix.sh --dry-run` 逐项打印正确 |
| `tools/perf/run_matrix.sh` | 逐项起 harness/consumer、计时、优雅关、按 run 分目录 | 本机 dry-run 通过；真跑需 Windows 复现台 |
| `tools/perf/summarize_matrix.py` | §5 两张表 + CSV；丢前 10s、out>0、后 3 窗中位数、带宽、L 值对齐 | **单测 11/11 通过** |
| `tools/perf/test_summarize_matrix.py` | 合成 CSV/日志锁口径 | `python3 tools/perf/test_summarize_matrix.py` |
| `tools/perf/README.md` | 用法 / 目录约定 / Phase 2 `perf_stage.csv` 列格式 | — |
| `tools/perf/win/{prod_base,cons_base}.bat` | 复现台底座：改成 `if not defined`，外部 env 优先 | 已用于 §8 的 8 项实测 |
| `tools/perf/win/run_matrix_win.py` | Windows（Python 3.10）驱动：独立 `logs\matrix\<tag>\`、优雅关、lane 校验 | 8/8 run 完成、`forced=0` |

> 原 §3 引用的 `/tmp/run_variant.sh`、`98f_perf_*.bat` 只存在于复现机 `/tmp`、`bench/`，
> 仓库里没有 ⇒ 已用上面的脚本替代；`bench/` 下的 bat 仍由复现台提供（不复制，避免
> 与出货脚本分叉），`run_matrix.sh` 只用 `MGPU_HARNESS_CMD` / `MGPU_CONSUMER_CMD` 调用它们。

### 7.2 审计发现（顺手修/记录）

1. `bench` 的两个 bat 内若硬设 `MGPU_LOG_DIR`，按 run 分目录会失效；若硬设
   `MGPU_FR_CODEC` / `MGPU_TRANSPORT_MODE` 等协议开关，会**静默覆盖**矩阵的 env
   （复现台 bat 里就有 `FR_CODEC=d`）⇒ `matrix.tsv` 现在带 `expect_lanes`，汇总器与
   实际 `L` 值不符时直接报 `LANE MISMATCH expect=… got=…`，先修 bat 再谈性能；
2. 54 §4 的"消费者默认"行写成 `dp=fr`，与代码不符：`plan_from_env()` 默认
   `mv=legacy / dp=legacy / ui=raw`，只有 `MGPU_FR_CODEC=d` 才 dp=fr（已更正 54）；
3. `perf_producer.csv` / `perf_consumer.csv` 的列名与顺序已按源码核对
   （`xm_present_publish_win.cpp` / `host_window_win.cpp`），汇总器按表头读取而非列序；
4. `[fr-job]` 是 CPU 阻塞时长（`FrJobStat`），不是解码 GPU 时间 —— Phase 2 前不要把
   它当 `dec_*` 用（51 §"重要更正"已记，这里再钉一次）。

### 7.3 仍未完成

- **Phase 1 实测**：已完成（见 §8，多轮复测）。
- **Phase 2 首刀**：生产者编码段 + 消费者 conv/dec_up2/hud/pres_* 已落地（§4.4）；
  仍缺 `dma_us`（COPY 队列独立 heap）、`tx_bytes`、`dec_mv/dec_dp` 按 lane 拆分。
- **rs 假失败**：已修并复测（`fail_rows=0`，§8.1-6）。
- **fr packed wire**：已落地（§8.4），写侧 −56%/−38%；**读侧仍整槽**，端到端 bit-exact 待补。
- **fr_direct（lock_frame 式直写/直读）**：已作为新协议 lane=5 落地并实测（§8.5）：
  NV 渲染→AMD 显示方向 44s×2 稳定，100% out 90.3 / 50% out 114.3；真实字节指标与 bit-exact 已完成（§8.6）。

### 7.4 下一步

1. **AMD 渲染的跨卡验证**（§8.7）：复现台的 AMD→NV 方向连 legacy 都 `0x887A0006`，方向本身
   不可用；同卡 AMD 上 `fr_direct` 稳定。需要在可用环境复测 AMD 渲染的跨适配器。
2. **packed 的 atomic 优化**：tile 级 `InterlockedAdd` 在 AMD 上把 encode 从 0.64→3.1 ms；
   可改 per-block 计数 + 前缀和（或只在 `fr_direct` 为默认时保留 packed 作备选）。
3. **消费端读侧**（针对 staged fr）：如需保留 packed 方案，让 consumer 只拷 `header+total*4`。
4. **补 `dma_us` / `dec_mv/dec_dp` 分 lane**（§4.4 未实现项）。
5. 新增对照只改 `matrix.tsv` + `run_matrix_win.py` 的 `CASES`（两处保持一致）。

```bash
# 复现台（已实测过一次）
cd /d E:\mgpu_trackb_test
python bench\perf\run_matrix_win.py --duration 44 --warmup 4
# 汇总（WSL 也能读 /mnt/e）
python3 tools/perf/summarize_matrix.py logs/matrix --csv logs/matrix/matrix.csv
```

## 8. 实测结果（2026-12-14，复现台；Phase 1 + 2 首刀）

条件：`E:\mgpu_trackb_test`，`fr_harness` + `mgpu_vrr_host`，3840×2160、k=2、
每项 44 s（10 s 建槽 + 3 个稳态窗）、丢前 10 s 取中位数；
部署 `xess_mfg_producer.dll md5=3c743bd3…`、`mgpu_vrr_host.exe md5=82797615…`
（含 rs 假失败修复 + Phase 2 埋点）。8/8 run 优雅收尾（`forced=0`）、
`DEVICE REMOVED=0`、实际 lane 与 `expect_lanes` 全一致、`fail_rows=0`。

| # | proto | pct | lanes | out/s | pub/s | mv_seg | dp_seg | conv | dec_up2 | pres_exec | acq/pub | drainfail/10s | BW* |
|---|---|---|---|---|---|---|---|---|---|---|---|---|---|
| 0 | legacy | auto(33%) | L1/L1/L4 | **112.3** | 60.0 | 13 | 13 | 934 | 111 | 12577 | 0.91 | 20 | 0.96 |
| 1 | legacy | 100% | L1/L1/L4 | 77.1 | 57.3 | 95 | 85 | 1836 | **4699** | 15718 | 0.68 | 25 | 4.40 |
| 2 | legacy | 50% | L1/L1/L4 | 106.0 | 60.0 | 25 | 24 | 1205 | 756 | 11764 | 0.80 | 114† | 1.53 |
| 3 | fr | 100% | L2/L2/L4 | 72.6 | **56.2** | **296** | **286** | 1564 | **5900** | 17607 | 0.67 | 40 | 4.32 |
| 4 | fr | 50% | L2/L2/L4 | 98.1 | 60.0 | 77 | 76 | 940 | 1579 | 12421 | 0.82 | 0 | 1.53 |
| 5 | raw | 100% | L4/L4/L4 | 75.7 | 58.7 | 83 | 82 | 1469 | 4480 | 15892 | 0.66 | 44 | 4.39 |
| 6 | raw | 50% | L4/L4/L4 | 102.3 | 60.0 | 19 | 22 | 1321 | 654 | 12612 | 0.81 | 53 | 1.50 |
| 7 | rs | 50% | L3/L3/L3 | 101.0 | 60.0 | 0 | 0 | 1485 | 646 | 12795 | 0.85 | 1 | 4.49* |

单位：`*_seg`/`conv`/`dec_up2`/`pres_exec` = µs。
**`P/*`（mv_seg/dp_seg）按帧**：legacy/fr 是编码、raw 是 tex→buffer 拷贝、rs=0（无编码/无 buffer）；
**`C/*` 按批**（k=2）：`conv`=WGC 色彩转换、`dec_up2`=解码+上采样、`pres_exec`=XeFG `Execute`。
`*` BW 是**布局字节上界**；rs 的槽是 4K 纹理（33 MB/流），实际内容 1920×1080。
`†` 该轮 legacy50 的 drainfail 偏高（上一轮 3）：WGC 抖动，out 仍 106；以多轮中位数为准。

### 8.1 结论（"该把哪段搬到哪张卡"）

1. **显示卡的预算是被 XeFG 吃掉的**：`pres_exec` 11.8–17.6 ms/批，按 out 反推约
   64–70% 的 GPU 占用；`conv`（4K 色彩转换）0.9–1.8 ms；这两项与协议无关。
2. **100% 时 `dec_up2` 从 0.1 ms 涨到 4.5–5.9 ms/批**（解码 4K 内容 + 上采样），
   叠加 `conv` 1.6–1.8 和 `pres_exec` 15.7–17.6 ⇒ 每批 ~22–25 ms，而批周期 ~26 ms
   （out 72–77/s）⇒ 显示卡接近饱和，`acq/pub` 0.66–0.68、drainfail 25–44/10s。
   **不是渲染卡编码救得回来的**：raw（无编码）out 75.7 与 legacy 77.1 基本一样。
3. **渲染卡编码本身很小**：legacy 13→95 µs、fr 13→296 µs、raw 19→83 µs（每帧）。
   fr100 编码两段 ≈0.58 ms/帧（3.5% 帧时间），但它把 `pub` 从 58.8 压到 56.2、
   `rec_avg` 到 250 µs ⇒ 代价在 CPU 记录与资源占用，不在纯 GPU。
4. **50% 是性价比点**：`dec_up2` 0.65–1.6 ms、`pres_exec` 11.8–12.4 ms，out 98–106、
   drainfail 0–53；fr50 的 drainfail=0。
5. **rs50**：mv/dp 段 0（不编码也不 buffer 拷贝），`dec_up2` 646 µs；带宽按槽算是 4.49 GB/s，
   真实内容只有 1080p（≈1.5 GB/s）。
6. **rs 假失败已修**：`fail_rows` 从 2553 降到 0、drainfail 25→1（改法是只有 lane 真的是
   raw(buffer) 才进 raw-buffer 分支；resample 走 pool/rsp）。

### 8.2 踩过的坑（累计）

- `MGPU_MV_SCALE_PCT` 是"内容分辨率占渲染百分比"，4K 默认 auto=33%；"100%" 必须显式写。
- `acq` 是**每窗计数**（`dacq`），不是累计值；按差分算会得到 0.00。
- 生产者末窗会落在关消费者的 skip 段（`skip_total>0`），已剔除；`nocon=1` 帧的 `enc` 不算失败。
- `perf_stage.csv` 由 DLL 与 exe 两个进程追加：MSVC 的 `fopen("a")` 初始 `ftell` 为 0，
  两个进程都写过表头；已改成 `fseek(END)` 再判空（旧数据汇总器会跳过坏行）。
- 消费者 GPU 分段是**按批**的（stamp 包住整批 prep/pres 列表），不要当每帧值直接和
  `P/*` 比较。

### 8.3 为什么 fr 压缩了却没省跨卡带宽（2026-12-14 实测）

**fr 编码器本身确实压缩**（`fr_codec_bench.exe`，4K、10 帧、bit-exact）：

| 流 | raw | coded p50 | 压缩比 p50 | 占用率 |
|---|---|---|---|---|
| MV | 31.64 MB | 11.77 MB | **2.69×**（p5 2.20 / p95 3.17） | 36.8% |
| Depth | 31.64 MB | 12.46 MB | **2.54×**（p5 2.45 / p95 2.73） | 39.0% |

**但传输层没有按 coded 长度拷**：
- 线格式是**固定 stride**：每个 32×8 tile 固定占 258 words（`fr_codec_win.h:39`），
  decode 用固定偏移索引；`TileLen` 只记块内有效长度，空洞不会被跳过。
- 生产者传给 DMA 的字节直接是 `tiles × 258 × 4`（`xm_tx_codec_win.cpp:39-45`），
  4K = 32400×1032 = **33.44 MB/流**；legacy 更直接，`need = 槽宽`（`xm_tx_encode_win.cpp:96,173`）
  = 264 words/tile = **34.28 MB/流**；raw = **33.23 MB/流**。
- DMA 执行 `CopyBufferRegion(dst, 0, src, 0, pc.bytes)`（`xm_present_streams_win.cpp:730`）。

对比（4K、100%）：

| 协议 | mv+dp 实际 DMA | +H | 帧总字节 | 与 raw |
|---|---|---|---|---|
| legacy | 34.28×2 | 8.32 | 76.9 MB | +2.8% |
| fr | 33.44×2 | 8.32 | **75.2 MB** | **+0.6%（比 raw 还大）** |
| raw | 33.23×2 | 8.32 | 74.8 MB | — |
| fr 若按 coded | 11.77+12.46 | 8.32 | **32.6 MB** | −56% |

所以：**压缩只发生在 tile 内部，没变成"少拷"**；fr 的 2.7× 压缩率在线上完全没有体现。
fr 的 `enc`/`dec` 成本是白付的（fr100 `mv_seg+dp_seg` 296+286 µs/帧 vs legacy 95+85；
显示卡 `dec_up2` 5900 vs 4699 µs/批）。

**为什么"加一点 GPU 换带宽"也没换来帧率**（即使改成变长拷贝）：
1. 跨卡拷贝不在关键路径：所有 run `starve=0`（消费者从不缺槽）；`wait_p50≈13–15 ms`
   是 credit 反压，不是 DMA 慢；raw 100% 的 4.4 GB/s（读侧同量级）远低于 PCIe 4.0 x16。
2. 100% 时显示卡 GPU 已接近饱和：`pres_exec` 15.7–17.6 ms + `dec_up2` 4.5–5.9 ms +
   `conv` 1.6–1.8 ms ≈ 22–25 ms/批，批周期 ~26 ms。省 PCIe 字节不会让 `out` 变高。
3. 真正的杠杆是 **pct**（`dec_up2` 4.7–5.9 ms → auto 0.1 ms）与 **XeFG/conv**。

**要做成"无损压缩→省带宽"需要**：
1. 变长紧凑线格式：每帧产出 `tile length table`（32400×4B ≈ 130 KB，或 GPU 前缀和），
   DMA 只拷 `Σlen` 字节（4K 100% 约 24 MB mv+dp → +H 约 32.6 MB）；
2. 消费者 decode shader 按 offset/length 取 tile（不能再用固定 258-word stride）；
3. 收益预期：PCIe 流量 −56%（100%）/ 同比例缩小；但**帧率收益要等显示卡不再是瓶颈**
   才看得到（当前 50% 或 auto 更有机会；100% 要先降 `dec_up2`/`conv`）。

### 8.4 packed wire 落地与复测（2026-12-14）

**实现**（`MGPU_FR_PACKED=0` 可回退旧线格式；默认在 CSO 存在时启用）：
- 线格式：`[u32 total][u32 tiles][u32 rsv][u32 rsv][u32 off[T]][u32 len[T]][tile blocks...]`
  （每 tile 的块字节与原格式相同，只是基址由 `off[t]` 决定）。
- Shader：`fr_codec.hlsl` 新增 `EncodePacked`/`DecodePacked`（编译宏 `PACKED_WIRE=1`，
  生成 `fr_encodep(.32)/fr_decodep(.32).cso`）。编码用 `InterlockedAdd(word0, words)`
  分配紧凑偏移并写 offset/len 表；解码按 offset 取块。
- 生产端：dispatch 前用 16B 全 0 upload buffer 清 `word0`；同 list 末尾把 16B header
  拷到 readback；`submit_streams` 等本帧 `g_copy_done`（有界 100ms）读 `total`，
  把 DMA 长度设为 `align512(16 + tiles*8 + total*4)`，并把 `bytes(b_mv/b_dp)` 改成
  **真实 DMA 字节**（perf 里的 BW 现在是线上字节）。
- 消费端：`fr_decode_packed` 同开关；**读侧仍整槽拷贝**（未改，见下）。

**复测（同一套 8 组矩阵，44s/项；8/8 优雅收尾、0 设备移除）**：

| 配置 | 帧 DMA 字节（前 → 后） | BW GB/s（前 → 后） | out/s（前 → 后） | pub/s |
|---|---|---|---|---|
| fr 100% | 76.9 → **33.7 MB**（−56%） | 4.32 → **1.84** | 72.6 → 69.3 | 56.2 → 54.7 |
| fr 50% | 25.5 → **15.9 MB**（−38%） | 1.53 → **0.95** | 98.1 → 100.1 | 60 → 60 |

细节：fr100 每流 DMA = mv **11.48 MB** + dp **13.92 MB** + H 8.32 MB（原 34.28×2）；
fr50 = 3.71 + 3.86 + 8.32 MB。编码段 GPU 从 296/286 涨到 386/377 µs/帧
（atomic + 打包写），但远小于显示卡 `dec_up2`/`pres_exec`。

**结论**：
1. **"压缩→省带宽"现在成立**：跨卡**写**字节按压缩后长度走，fr100 −56%、fr50 −38%；
2. **帧率没涨（fr100 略降）**：与 §8.1 预判一致——100% 时显示卡 GPU 已饱和
   （`pres_exec` 19.5 ms/批），省 PCIe 不改变 `out`；fr 自己的 encode/decode 反而更贵；
   想拿回帧率要降 `dec_up2`（pct）或减 XeFG/conv。
3. **读侧还没省**：消费者仍把整槽（34 MB）从共享槽拷到本地，PCIe 总流量
   ≈ 写 + 读；下一步要让消费者也只读 `header + total*4`（需 header 读回或间接拷贝）。
4. 正确性：diag3 `nonzero=4096`、无设备移除、循环 44s 稳定；**逐位 bit-exact 端到端
   校验**尚未做（bench 仍测旧固定格式入口），列在 §7.4。

### 8.5 新协议 `fr_direct`：lock_frame 式直写/直读共享槽（2026-12-14）

**动机**：lock_frame 的无损码流不走 staging/DMA——encode 用 **UAV 直接写跨卡共享槽**，
decode 用 **raw SRV 直接读共享槽**。这样跨卡字节 ≈ 实际用到的压缩字节（写/读都不扫空洞），
且省掉两段拷贝引擎操作；代价是 GPU 里的跨适配器访存变慢。

**接入**（新协议，不是开关）：
- `StreamImpl` 新增 `kImplFrDirect=2`；`TransportLane` 新增 `kLaneFrCodecDirect=5`；
  `plan_lane()` 映射 impl=2 → lane=5；env：`MGPU_MV_IMPL=fr_direct` / `MGPU_DP_IMPL=fr_direct`
  （`MGPU_FR_CODEC=1` 仍要开，否则桥不启用 fr）。
- 生产端 `xm_tx_codec_win.cpp`：`impl_is_fr_direct` → `fr_encode_direct()`
  = fr_encode(final_copy=false, **leave_common=true**)：槽 `COMMON→UAV` 直写 → `UAV→COMMON`，
  **不产生 pending copy**（槽 fence 仍由 `g_copyq` 在 list 完成后 signal）。
- 消费端 `xm_consumer_transport_win.cpp`：lane=5 → 跳过 `slot→priv` 拷贝，
  `COMMON→NON_PIXEL_SHADER_RESOURCE` 后直接 `fr_decode`（固定 stride，不走 packed），再还原 COMMON。
- 线格式 = 旧固定 stride（264 words/tile，`TileLen` 只做长度）；不是 packed 格式。

**复测（同一复现台：渲染卡 RTX 3080 Ti，显示卡 RX 6750 GRE；44 s/项）**：
| 配置 | out/s | pub/s | P mv_seg+dp_seg | C dec_up2 | pres_exec | drainfail/10s |
|---|---|---|---|---|---|---|
| legacy 50% | 104.5 | 60.0 | 50 µs | 499 | 12670 | 1 |
| fr packed 50% | 100.1 | 60.0 | 203 µs | 653 | 12608 | 4 |
| **fr_direct 50%** | **107.4** | 60.0 | 874 µs | **356** | 13298 | 6 |
| legacy 100% | 77.9 | 58.9 | 181 µs | 6094 | 14965 | 24 |
| fr packed 100% | 69.3 | 54.7 | 763 µs | 5303 | 19520 | 77 |
| **fr_direct 100%** | **88.2** | **60.0** | 6251 µs | 4627 | 13994 | 1 |

（seg 单位 µs；`P=按帧`，`C=按批`。`fr_direct` 的 `bytes(b_*)` 仍是槽大小，BW 列不代表线上
字节；按 bench 压缩比，实际 mv+dp ≈ 25.4 MB(100%) / 7.6 MB(50%)，加上 H 8.32 MB。）

**结论**：
1. **在这套双卡（NV 渲染 + AMD 显示）上直写/直读共享槽 44s×2 稳定**：0 设备移除、8/8 优雅
   收尾、diag3 nonzero=4096。此前"AMD 直写/直读会挂"的印象**在本方向（NV→AMD）未复现**；
   但 AMD 当渲染卡的反向（`HARNESS_GPU_VENDOR=0x1002`）还没测，不能据此推翻旧结论。
2. **fr_direct 是本轮最快的无损方案**：100% 时 out 88.2（legacy 77.9 / fr packed 69.3），
   50% 时 107.4（legacy 104.5 / fr packed 100.1）；`acq/pub` 0.74 / 0.90。
3. **代价在 GPU 时间**：encode 直写跨卡使 P 段从 0.76 ms 涨到 6.25 ms/帧（100%）；
   decode 直读使 `dec_up2` 从 5303 降到 4627 µs/批（省了整槽 COPY）——总账仍是正的，
   因为渲染卡 GPU 还有余量而显示卡是瓶颈。
4. **跨卡字节最少**：写侧 ≈ 压缩后 + H；读侧也只读用到的字（不像 staged 那样整槽读）。
   粗算 PCIe 总流量（100%）：legacy ≈154 MB/帧，fr packed ≈110 MB，fr_direct ≈59 MB。
5. 端到端 bit-exact 仍未做（同 §8.4 第 4 点）；`fr_direct` 的 `perf` 字节需改成读 `TileLen`
   （像 lock_frame 的 `fr: coded X MB/frame`）才能直接看真实带宽。

### 8.6 指标与 bit-exact（2026-12-14）

#### 8.6.1 `fr_direct` 真实字节指标（已落地）

- `FrCodecGpu::tilelen_tick(cl, depth)`：每 ~1 s 把**最近一次** encode 的 `TileLen[si]` 拷到
  readback（同 list，UAV barrier 后），**下一次** tick 再 Map 求和（不 stall）；
  结果存 `tl_last_bytes[]`，并打 `[fr] coded mv|depth X MB/frame (raw Y, Zx)`（lock_frame 同款）。
- `xm_present_streams_win.cpp`：`impl_is_fr_direct` 时把 `g_m.bytes_mv/dp` 改成读回的 coded 字节
  ⇒ `perf_producer.csv` / `perf_stage` / `summarize_matrix.py` 的 **BW 现在是真实线上字节**（仅 fr_direct；
  legacy/raw/fr-packed 仍是各自口径）。
- 复测（44 s 矩阵，真实字节口径）：`08_fr_direct_50` **BW 0.94 GB/s**（15.7 MB/帧，out 107.8–114.3）、
  `09_fr_direct_100` **BW 1.98 GB/s**（33.1 MB/帧，out **90.3**）；日志里
  `[fr] coded mv|depth X MB/frame (raw 31.64, Zx)`（100% 时 mv ≈ 10.7–11.2、depth ≈ 13.0–13.6 MB）。
  槽字节口径分别是 1.5 / 4.6 GB/s —— 之前 `fr_direct` 的 BW 偏高是口径问题，现在已对齐真实字节。

#### 8.6.2 端到端 bit-exact（已通过）

给 `fr_codec_bench` 加了 `--packed`（`EncodePacked/DecodePacked`、零 header、从 header `total`
算 coded 字节、VerifyOne 逐字节比对）；同一 manifest（4K，3840×2160）实测：

| 入口 | 流 | 结果 | coded p50 | 压缩比 p50 |
|---|---|---|---|---|
| `--packed`（紧凑线格式） | MV | **BIT-EXACT** `maxdiff=0 diff_bytes=0` | 12.06 MB | 2.624× |
| `--packed` | Depth | **BIT-EXACT** `maxdiff=0 diff_bytes=0` | 12.75 MB | 2.481× |
| 默认（固定 stride，`fr_direct` 用） | MV / Depth | **BIT-EXACT** `maxdiff=0 diff_bytes=0` | 11.94 / 12.38 MB | 2.650 / 2.556× |

- 日志：`E:\mgpu_trackb_test\bench\fr_packed.log`、`fr_fixed.log`。
- 说明：`fr_direct` 与 legacy fr 共用固定 stride kernel，所以固定入口 BIT-EXACT 即覆盖 `fr_direct` 的
  编解码正确性；packed 入口单独验证了 header/offset 布局不破坏还原。
- 观察：同机测得的 encode/decode 时间受 GPU 时钟状态影响很大（空载低 P-state 时
  3.0ms/2.3ms，热机时 0.64/0.51ms），**bit-exact 结论不受影响**；packed 的 tile 级
  `InterlockedAdd` 在 AMD 上确实更贵（可改 per-block 计数优化）。
- 仍待做：`fr_direct` 的 AMD-渲染卡反向稳定性（§7.4-1）、packed 的原子优化。

### 8.7 反向双卡（AMD 渲染 → NVIDIA 显示）测试结果（2026-12-14）

**配置**：`HARNESS_GPU_VENDOR=0x1002`（生产/渲染卡 = RX 6750 GRE），`MGPU_ADAPTER=1`
（消费/显示卡 = RTX 3080 Ti；`host_init_device` 新增支持该 env，见提交记录）。

| 用例 | 结果 |
|---|---|
| 08 `fr_direct` 50%（AMD→NV） | 跑 ~11 s 正常（out ~120）后消费端卡在 `prep-submit` 1516 ms → `0x887A0006 DEVICE_HUNG`（消费者 DRED）；**生产者 AMD 全程存活**，随后走 `no consumer` 门 |
| 04 `fr` staged 50%（AMD→NV） | 同样失败：消费端 `device removed reason @present-streak: hr=0x887A0006`（~2 s 内） |
| 00 `legacy` auto（AMD→NV） | **同样失败**：消费端 `@present-streak 0x887A0006` |

**结论**：
1. 这套复现台的 **AMD 渲染 → NVIDIA 显示 方向本身不可用**（连 legacy 都挂），失败点在消费端的
   present/prep 一侧，与本传输协议无关；因此不能用它判定 `fr_direct` 的 AMD 渲染稳定性。
2. 同适配器 AMD（`HARNESS_GPU_VENDOR=0x1002` + 消费端默认 AMD 桌面卡）跑 08 20 s 稳定：
   `encodeDirect`/完整解码、out ≈116/s、0 设备移除 → **fr_direct 的直写/直读在 AMD GPU 上本身能跑**
   （只是不是跨适配器）。
3. `fr_direct` 的 **AMD→NV 跨适配器** 稳定性仍未验证；需要在真正的 AMD 渲染 + 显示卡环境（或修好
   复现台反向 NV 消费端）复测。失败日志留在 `logs/reverse_fail/{00,04,08}_*_rev_fail/`。

### 8.8 N 渲染 → A 显示 性能优化（2026-12-14）

**瓶颈定位**（100% fr_direct，marker 关前）：显示卡 GPU ≈ `pres_exec` 13.8 + `conv` 2.3 +
`dec_up2` 1.5 ≈ 18.6 ms/批，批周期 19.4–21.5 ms；`pres_exec`（XeFG Execute，每插值帧一次）
是固定大头；另一块是 host 循环里的 `dr=9.39ms`。

**优化 1：关掉无用的 marker 同步读**（`MGPU_MARKER_READ=0`，cons_base 新默认）
- 生产端 `MGPU_MARKER=0`（不盖章），消费端却每帧拷 4 角 + `Map(READ)` 等 D3D11 队列，
  结果永远 mr.ok=false 走"无 marker"兜底 → 纯浪费同步。
- 实测：`dr` 9.39 → **0.89 ms**；周期 21.5 → 19.35 ms；out 100% 90.3→99.6、50% 107.8→116.1；
  **pairmiss 仍为 0**（按抓取时刻配对足够）。

**优化 2：颜色转换直读共享纹理**（`MGPU_COLOUR_DIRECT_SRV=1`，cons_base 新默认）
- `conv` 每批先把共享纹理 `CopyResource`（3842×2174 FP16 ≈66MB）到 `res_local` 再采样；
  实测可直接在共享 `res` 上建 SRV 采样（`write_srv`/`convert` 加了 env 门控分支）。
- 实测：`conv` 2.3 → **1.1–1.4 ms**（20s 单测；44s 与 XeFG 并发时中位 2.1ms）；
  总 out 100% → **101.4**、50% → **117.2**。
- 备注：旧注释称"共享纹理建 SRV 会 INVALID_CALL"；本复现台（AMD 6750 GRE）实测 0 设备移除、
  diag3 正常（4096 非零）。若其他驱动复现失败，把 `MGPU_COLOUR_DIRECT_SRV=0` 即可回退。

**最终（44 s/项，默认 cons_base 已含两项优化）**：

| 配置 | out/s（前 → 后） | conv µs | dec µs | pres_exec µs | 备注 |
|---|---|---|---|---|---|
| fr_direct 50% | 107.8 → **117.2**（+9%） | 1135 | 164 | 11429 | 接近 120Hz 上限（k=2×60） |
| fr_direct 100% | 90.3 → **101.4**（+12%） | 2121 | 1533 | 14697 | 仍受显示卡 GPU 限制 |

**剩余**：显示卡 GPU 70–75% 仍是 XeFG `pres_exec`（固定 11–15ms/批）；再往上需要 XeFG 层面
或继续削 `conv`/`dec`。两项优化只改消费端，对所有协议生效（本表 08/09 实测；其余项同配置重跑）。

**两项优化后的 10 组全矩阵（44 s/项，默认 cons_base；k 由 FSM 自动定）**：

| # | proto | pct | k | out/s | 备注 |
|---|---|---|---|---|---|
| 1 | legacy | auto | 2 | 113.2 | 前 110.5 |
| 2 | legacy | 100% | 2 | 83.0 | 前 77.9 |
| 3 | legacy | 50% | **3** | **120.0** | 前 104.5；FSM 自己升到 k=3（40×3=120，`pub` 降到 40） |
| 4 | fr(packed) | 100% | 2 | 75.2 | 前 69.3 |
| 5 | fr(packed) | 50% | 2 | 106.7 | 前 100.7 |
| 6 | raw | 100% | 2 | 77.5 | 前 75.2 |
| 7 | raw | 50% | 2 | 109.0 | 前 100.0 |
| 8 | rs | 50% | 2 | 117.7 | 前 103.1 |
| 9 | **fr_direct** | 50% | 2 | **117.5** | 前 107.8；接近 120Hz 上限 |
| 10 | **fr_direct** | 100% | 2 | **101.4** | 前 90.3；仍显示卡 GPU 限制 |

10/10 `forced=0`、0 设备移除、`pairmiss=0`。注意 k 是 FSM 根据显示卡余量自选的：
legacy50 有余量升到 k=3（out 到 120，`pub` 被限到 40fps），其余仍是 k=2。

### 8.9 复现台补齐 marker 盖章 + 回压评估（2026-12-14）

**背景**：§8.8 关 `MGPU_MARKER_READ` 只是绕开"复现台生产端没盖章"的缺口；marker 的本意是
**WGC 颜色帧 ↔ MV/Depth 的精确配对**。按真实场景补齐：生产端盖章、消费端读回，并优先用
非阻塞的延迟读法（`MGPU_WGC_LAGMARK=1`：本帧只提交拷贝，Map 上一帧的 staging）。

**复现台配置（已写入 `tools/perf/win/{prod,cons}_base.bat`）**：
- `prod_base`: `if not defined MGPU_MARKER set "MGPU_MARKER=1"`
- `cons_base`: `MGPU_MARKER_READ=1` + `MGPU_WGC_LAGMARK=1`（替代原来的 `MARKER_READ=1` 同步 Map）

**过程中修掉的 4 个真实 bug（都是补齐 marker 后暴露的）**：
1. `marker_stamp` 对同状态做 transition barrier（`declared` 已是 RENDER_TARGET 时
   `RT→RT` 非法）→ 复现台跑 ~27 帧 `DEVICE REMOVED 0x887A0001`。改为同状态跳过 barrier；
   RTV 描述符改 4 环；绘制改成 4 个 6×6 小 viewport/scissor（像素覆盖 8.3M→144，lock_frame v32 同款）。
2. harness 窗口是 `WS_OVERLAPPEDWINDOW + AdjustWindowRect`：客户区被压成 3840×2135、
   WGC 抓到 3842×2174 ⇒ marker 角点（按 WGC 尺寸算）与生产端画在 3840×2160 后缓冲上的错位，
   `marker decode ok=0`。改为 `WS_POPUP` 3840×2160（贴合真实 borderless fullscreen）→ WGC client 3840×2160。
3. 配对键混用：marker 路径拿 `published`（槽内代数）与无 marker 时间路径写入的 `frame_key`
   比较，还把它当 `mv_seq` 回报 credit ⇒ `pairmiss`。统一改为 `frame_key`（`pair_core.h` SlotView 加 `frame_key`）。
4. 重复颜色守卫在 `drain_game()` **之前**就 `Skip`：marker 解出 fid 后 `cap_fid` 不再更新 ⇒
   24 帧后永久 Skip（活锁）。改为先 drain 再判重。
- 另加 `[wgc] marker decode: ok=.. fail=..` 统计日志（每 300 帧一行）便于确认。

**验证（20 s pilot，默认 N 渲染 / A 显示）**：
| 配置 | out/s | pairmiss | marker decode | loop period | 设备移除 |
|---|---|---|---|---|---|
| fr_direct 100% | 115.6（末窗 119.1） | **0** | ok=892 fail=8 | 16.8 ms | 0 |
| fr_direct 50% | 115.7（末窗 119.6） | **0** | ok=893 fail=7 | 16.7 ms | 0 |

`dr` ≈5.1–5.6 ms（lagmark 的 Map 仍要等前一帧 D3D11 的 66MB 颜色拷贝；比同步读 9.4 ms 好，
且 loop period 已到 16.7ms≈120Hz 上限）。

**回压评估：已存在且生效，无需新增机制**：
- 两端 `MGPU_PACE=1`；消费端 FSM 把 pace 目标写进 DfSync，生产端 `api_present` 的
  `before_present()` 在**游戏 Present 里真实阻塞**：如 `02_legacy_50`（k=3）metrics
  `lim(calls=1 engage=1 waits=1 wait_sum=22548 lk=3)` —— harness 被从 60 压到 40fps
  （`pub=40`，out=120=3×40）。
- `MGPU_CREDIT=1`：credit 闸门按 `frames[].frame_key` 与 `df_presented_seq` 有界等待
  （50ms 上限，超时丢帧），防止覆盖消费端还在读的槽。
- 与真实游戏仍不同的一点：harness 渲染卡除编码外没有游戏渲染负载、也没有随机 hitch。
  若要更贴合可在 harness 里加背景 GPU 负载（可选，当前结论不受影响）。

### 8.10 A（DepthFp16）落地；B（UI/H 车道 fr R10）落地；C 已放弃；E 评估（2026-12-14）

**A. DepthFp16（默认 ON，`MGPU_DEPTH_FP16=0` 关闭）**
- 复用 lock_frame `fr_codec.hlsl` 已有 `DEPTH32 && DEPTH_FP16` 变体；新增构建期 CSO：
  `fr_encode32f16.cso`、`fr_encodep32f16.cso`（`tools/perf/win/build_fr_cso.bat` 一次产出全部 fr CSO）。
- `FrCodecGpu` 增加 fp16 编码 PSO（缺 CSO 自动回退普通深度）；bridge 按 `MGPU_DEPTH_FP16` 设置并打
  `[fr] depth fp16 -> ON/OFF`。
- 实测：`fr_codec_bench --depth-fp16`：depth coded **12.46 → 8.40 MB**，压缩比 **2.54× → 3.77×（−33%）**；
  复现台 09_fr_direct_100：`[fr] coded depth 8.54 MB/frame (3.71×)`，0 设备移除。

**C. TILE_DELTA —— 已放弃（代码回滚）**
- 原型（整 tile 与上一帧逐像素相同则只写 4B 头，解码端跳过写）曾实现并通过 bench 多帧
  bit-exact（32/32 maxdiff=0；同帧重复 0.12MB/帧 256×）。
- 但真实 dump 相邻帧的“整 tile 逐像素相同”命中率：MV ≈ **0.0%**、depth ≈ **0.7%**；
  真实运动场景几乎不省字节，producer 还要每帧写 prev 纹理（2×33MB）。性价比不成立 ⇒ **放弃并回滚**。

**B. UI 支撑域 sparse 传输（fr R10 + alpha sparse，已跑通）**
- 方案对齐双卡补帧实际 UI 方案：生产端用 **HUDless 与 backbuffer 做差**得到 UI 支撑域（`synth_patch`），
  支撑像素写 HUDless 颜色+alpha=1，其余 alpha=0；码流用 **UI_ALPHA_SPARSE**（整空 tile 只写 4B
  mode=3 头）；消费端解出 patch，经 3D LUT 映射后与 WGC 颜色 (`hud.record`) 重建完整 HUDless 交给 XeFG。
- 改动：`fr_codec.hlsl` 加 `UI_ALPHA_SPARSE`；新增 CSO `fr_encode10`（UIFMT_R10+UI_ALPHA_SPARSE）/
  `fr_decode10`；`FrCodecGpu::encode_ui_direct`（UAV 直写共享槽→COMMON）与 `decode(..., ui=true)`；
  bridge `fr_encode_ui_direct/fr_decode_ui`，UI `TileLen` 1Hz 统计 `[fr] coded ui`；
  生产端 `record_patch_on_title_list`/present 分支在 `impl_is_fr_direct(kStreamUi)` 时走 fr R10 直写；
  host `decode_codec_slot` 按 UI lane 选 R10 fr 解码。
- **修复 patch 模式 device removed 0x887A002B**：原 `record_patch_on_title_list` 要等 `g_psess_engage`，
  首帧改走 present 侧异步读 backbuffer（此时游戏已把 bb 转到 PRESENT）⇒ 非法 barrier。现在只要
  消费者心跳有效就在**游戏 open list** 优先录 synth+encode（与游戏状态迁移同队列有序）。
- 复现台：harness `MGPU_HARNESS_HUDLESS=1` 提供 4 环 HUDless（hudless=纯色，bb 贴 1200×800 UI 块，
  支撑≈12% 面积）；矩阵 `10_fr_direct_patch`（UI proto=codec/impl=fr_direct/H_MODE=0）。
- 实测（15s pilot）：`[fr] encodeUiDirect 3840x2160`；**`[fr] coded ui 0.14 MB/frame（raw 31.64，219×）`**
  （空 tile 被 sparse 跳过，本场景 UI 块为纯色所以压缩比更高）；out **115.9**（out_in 119.0）、in_hz 59.5、
  pairmiss=0、**0 设备移除**；consumer `hud`(重建+LUT+reconstruct) ~1.7–2.0ms/批（可接受）。
- 备注：此路径取代了之前 H 车道整幅半分辨率 HUDless 的 raw 传输；H 车道（`g_h_mode=1`）仍可独立走
  fr R10（已接线，适用于不支持 CMD_OPEN 或无 HUDless 的场景）。

**E. conv 实测结论（暂缓重写）**：`[gpu] prep conv` 逐秒日志显示中位数仅 **0.22 ms/批**，偶发
2.8 ms 尖峰（GPU 时钟/与 XeFG 争用），不是之前认为的 2–3ms 常态。`colour.update` 的 CPU 侧
aq=0.02ms / copy=0.00ms / flush=0.08ms；66MB D3D11 `CopyResource` 的 GPU 带宽开销隐含在 WGC
路径里但未显现在 conv。WGC 与 ColourBridge 确实共用同一台 D3D11 设备（`host_init` 只建一个
`h.d11`），理论上可把 WGC 帧直接当 D3D11 SRV、用 D3D11 compute 转成 R10 写共享槽，省一次
66MB 拷贝与 D3D12 convert pass；但按当前 0.22ms 中位数，ROI 很低，**暂不做**（除非后面 GPU
瓶颈确认落在这一项）。

### 8.11 H 车道完整移除（2026-12-14）

UI 方案统一为“生产端 P/H 差分 → UI 支撑域 sparse R10 码流 → 消费端 WGC 颜色 + LUT + recon 重建 HUDless”：
- **删除**：`g_h_mode/g_h_div/MGPU_H_MODE/MGPU_H_DIV`、`g_h_w/g_h_h`、H 车道 env/状态/PSO（`g_h_rs/g_h_pso/g_h_heap`）、
  `ensure_h_objects/record_h_down/copy_h_to_slot/copy_src_to_slot`、`hudless_down.hlsl`、`hudless_snap_down.hlsl`、
  `hudless_compose.hlsl`、`hudless_lut_build_h.hlsl`、`h_geom_hook.h`、`sl_proxy` 的 `MGPU_H_FUSED`/h_geom/h_geom 快照分支、
  `HudlessSnapshot::capture_down`、`HudlessLut::update_h/compose`、host `h_lane` 分支。
- **UI 默认协议改为 `kSpCodec`**（`plan_from_env`）：支撑域 patch 是唯一 UI 路径；UI impl 沿用/显式
  `MGPU_UI_IMPL`（fr/fr_direct 走 R10 fr 直写；legacy 走 `encode_patch_into_slot` 的 sparse codec）。
  无 UI 码流时（`MGPU_UI_PROTO=raw` 或 HUDless 缺失）UI 流不发布 / 不置 `kFrameHasUi`。
- 布局：UI 槽固定按 patch 几何（输出尺寸）分配 codec buffer，不再有 half-res / raw 纹理槽分支。
- 复现台：`10_fr_direct_patch` 去掉 `MGPU_H_MODE=0` 依赖；实测 15s：`coded ui 0.14 MB/frame`、
  out 115.3（out_in 119.9）、pairmiss=0、0 设备移除。`09_fr_direct_100`（无 HUDless，UI idle）改为 ui lane=2（fr）也正常。

### 8.12 优化实验记录（2026-12-15）

- **X1（已落地，默认开，提交 6ccf5168）**：新增 `hudless_final.hlsl`，把 `lut.apply` + `hudless_reconstruct`
  融合成单 pass（Present + Patch + LUT → hud.out）；LUT build/fill 默认 2→4 帧（`MGPU_LUT_EVERY` 可调）。
  实测 `10_fr_direct_patch`：`hud` GPU **0.87–1.18ms → 0.67–0.69ms**，pairmiss=0、0 移除、out 115.3–116.4。
- **X2（实验开关 `MGPU_COLOUR_D11=1`，默认关）**：D3D11 全屏三角形 + PS（`colour_convert_d11.hlsl`，
  fxc vs/ps_5_0）直接读 WGC FP16→共享 R10（RTV；D3D11 不支持 R10 typed UAV），D3D12 只做 33MB CopyResource
  到本地 sink，省掉 66MB FP16 CopyResource + D3D12 convert pass；需 NTHANDLE|KEYEDMUTEX 才能建共享 R10。
  实测：`d11 conv ON`、0 移除、pairmiss=0、out 115.5/119.9；但 `conv` 仍呈 0.2↔2.8ms 尖峰 ⇒ 尖峰不是
  转换数学，而是 GPU 争用/时钟；k=2 无帧率收益，**保持默认关**。
- **X3（PF_THREAD=1 真实测试）**：在 cons_base 内设 `MGPU_PF_THREAD=1`（注意 WSL→Windows 传 env 不生效，
  必须写进 bat）。worker 确实运行（take avg≈6ms），out 116.4/118.1、0 移除、pairmiss=0；比单线程
  （115.5/119.9）无帧率收益且 out_in 略低（worker 周期 16.9ms），**保持默认 0**。
- 结论：4K/100%/60×2 已顶到 `k × 源帧率`；剩余优化价值在 k=3/更高刷新与稳定性（X4 Frame Bundle、X5 prep/exec 重叠）。
- **X5 前置：k=3 余量实测（2026-12-15）**：cons_base 临时强制 `MGPU_HOST_FG_K=3` 跑 `10_fr_direct_patch` 15s：
  批 39.8/s、**out 117.24（out_in 119.1）**、k=3、period 25.22ms、`pres_exec 15.4–16.0ms`（k=3 interp=2）、
  `conv 0.71ms`、`hud` 0.6–2.5ms、`dr 5.6ms`、pairmiss=0、0 设备移除。说明显示卡 GPU 在 k=3 下仍有
  ~5–6ms 余量（batch 18–19ms vs 25ms 周期），X5（prep/exec 重叠）对 k=3/4K144 有价值；当前默认仍 k 自动=2。
- **X1b（已落地，提交 80e4c346）**：`fr_decode10_final.cso`（`UIFMT_R10 + FINAL_COMPOSE`）把稀疏 patch 解码 +
  LUT 映射 + HUDless 重建合成单 pass（槽 raw -> hud.out），非 LUT 重建帧（默认每 4 帧重建）直接走它；
  省掉 ui_local 中间 R10 的 33MB 写读 + 一个 pass（实测 10_fr_direct_patch：0 移除、pairmiss=0、out 114.9/118.0；
  `hud` 受 GPU 争用尖峰影响波动 0.5–1.0ms，均值收益 ~0.1ms 级）。

- **X4 Frame Bundle 核查（2026-12-15）**：当前 v1/v2 共享协议已经具备 bundle 语义：`XmFrameShared frames[slot]`
  每槽一份元数据（含 `frame_key`、flags、相机），跨卡 fence 是 `fence_forward[slot]` / `frames[slot].published`
  **每槽一个**；MV/DP/UI 三条流都从同一个 slot 的发布里取（UI 环按 `slot % ui_slots` 复用，发布 flags 带
  `kFrameHasUi` 才有效）。所以"单槽单 fence + header frame_key"无需再改 layout/协议；剩余差异只是 UI 4 槽环与
  MV 16 槽环的索引复用（当前在飞 2–3 帧，覆盖安全，`pairmiss=0`）。结论：X4 视为已满足，不做协议重构。
- **X1/X1b 后 44s 定版（10_fr_direct_patch，k=2）**：窗口 out = 115.27 / 118.91 / 118.99 / 117.43，末三窗中位
  **118.91**，out_in 119.9；batch 59.8/s、in 59.5–60.0、present 10.26–10.30ms、prep 0.15ms；pairmiss=0、
  0 设备移除；coded mv 10.66MB / depth 8.54MB / ui 0.14MB 每帧。

### 8.13 双 drain 修复（2026-12-15）

44s 定版里 `acq=599 / drainfail=598`、`dr=5.4ms`：`stage_capture` 的重复颜色守卫已经 `drain_game()`
拿到新颜色后，后面又 drain 了一次——第二次无帧会在 `drain_game` 内重试 3×Sleep(1)（~3ms/帧）并让
`drainfail` 每帧 +1。修复：记录 `pre_drained_col`，守卫已取到新颜色则后续不再 drain、不计 drainfail。

实测 `10_fr_direct_patch` 15s：`dr 5.4ms → 0.83ms`、**`drainfail 598 → 0`**、`out_in 120.0`（精确顶满 60×2）、
out 116.9、period 16.67ms、pairmiss=0、0 设备移除。

- **双 drain 修复后 44s 定版（10_fr_direct_patch，k=2）**：窗口 out = 115.98 / 119.99 / 120.00 / 119.62，
  末三窗中位 **119.99/s**（≈60×2 上限 100%，out_in 119.9）；`drainfail=0`（四窗全 0）、`pairmiss=0`、`dr=1.1–2.3ms`、
  period 16.68ms、0 设备移除；coded mv 10.66 / depth 8.54 / ui 0.14 MB/帧。

- **X6 量化（2026-12-15）**：给 `record_patch_on_title_list` 加 CPU 计时（`[ui-rec] synth+encode record
  cpu=54–59us/frame`）。帧内 UI synth+sparse encode 的录制 CPU 只有 ~56µs/帧，GPU 也远小于 MV/DP encode；
  若搬 off-frame 需在帧内多拷 P+H 两份 4K（~66MB）并引入快照环/状态管理，ROI 很低 ⇒ **不搬**，
  UI 支撑域继续在游戏 open list 上合成（也保证了 backbuffer 状态安全）。

### 8.14 2077 真机首跑（自动档）与复现台补强（2026-12-15）

**真机首跑结论（4K DLAA / 100% MV+Depth / UI sparse / 自动档，约 175s）**：
- 游戏原生均值 `in=29.0Hz`（区间 25–32）；`out_decl` 均值 **107.7**（10s 窗 99.7–114.6、中位 108.5）。
  按 k 分：**k=4 占 73%（out 均值 114.9）、k=3 占 27%（out 均值 89.8）** → 27% 的 k=3 段吃掉约 7fps；
  其余缺口来自原生 <30fps 时 4×in 本身 <120。
- 根因链（自动档）：`k_from_measure()`（`k_capacity.h`）在 `wait_p50>1500µs` 时报 `gated` → `mk.ready=false`；
  `host_pacing_win.cpp` 回落 `kk=co.k`（FSM `k_target=3`，由开局 MEASURE 的 w≈22ms 定下并被 cap 迟滞保持）；
  `plan_k_step(auto_band)` 算出 `ceil(C/fin)=4` 却被 `if (kfit>kt) kfit=kt` 截成 3 → k 4→3；
  直到 wait 落回 <1.5ms 才回到 4。175s 内 `[host] ctl RUN -> k=…` 共 **57 次**（29 次 4→3、28 次 3→4），
  `[host] cap` 同时打印 `Starved … (C=120 k=3 INFEASIBLE)`。
- `drainfail` 真机 20–25/s（`[perf]` 每 10s 窗 199–254，`dr≈3–6ms`），同时 WGC `dup≈32/s`；复现台旧配置
  （60fps×k2）为 0 → 怀疑 1:1 取 WGC 颜色帧（k=4 @ 30fps）+ 相位抖动。
- 正常项：`pair hits≈29.6/s misses=0 rate=100%`、`starve=0`、`pairmiss=0`、0 设备移除、lane 5/5/5、
  `[fr-job] fail=0`；MV ≈11–12MB/帧、Depth(Fp16) ≈7.7–10.4MB/帧；`b_h=34.3MB` 只是 slot_size 默认值
  （`fr_encode_ui_direct` 路径未回写 `bytes_h`，非真实 UI 流量）。

**复现台补强**（`tools/fm_fakefg_win.cpp` + `tools/perf/win/run_scenarios_win.py`，见 `tools/perf/README.md` §9）：
- 新增 `--hz-script`（分段循环原生帧率）、`--hz-jitter`/`--seed`、`--work-frac`/`--work-ms`（在 producer present
  前 pad 到模拟 render 耗时，使 producer `work_p50≈0.9×帧周期`，对齐 2077 的 13–34ms）、`--gpu-copies`（每帧 N 次
  4K `CopyResource` 模拟渲染卡重负载）；env 同名（`HARNESS_*`）便于矩阵只传 env；并 `timeBeginPeriod(1)`。
- 8 个场景：auto_steady_30/40/60、auto_fluc_30_40、auto_fluc_heavy、auto_light_burst、fixed4_fluc_30_40、fixed4_steady_30；
  每 run 打印 out/k 分布/换档次数/mk_ready/drainfail/lane。
- 首轮验证：
  1) **auto_steady_30**（30fps 稳态自动档）：k=4、out=119.4，但 **`drainfail/10s=246`**，复现真机 1:1 drainfail；
  2) **auto_fluc_30_40**（`40:6000,30:4000` + `work_frac=0.9` + 1ms 定时器，warmup 4s 让 MEASURE 落在 40fps 段）：
     MEASURE 取到 `w_med=22.5ms` → `k_target=3`；24s 内 **ctl transitions=4、k3 占 68%（out 112.9）/ k4 占 32%（out 123.1）**，
     成功在复现台复现自动 k 3↔4 振荡（out 均值 117.3 而非 120）。
  3) 对照 `fixed4_fluc_30_40`：恒 k=4、out≈118.6–120、无换档。


**自动 k 修复（2026-12-15，复现台回归通过）**：
- `include/mgpu/runtime/k_planner.h`：`KStepIn` 新增 `k_max`；auto_band 的 `kfit=ceil(C/fin)` 用
  `k_max`(库容量 4) 夹紧，不再被 `k_target`(FSM `co.k=3`) 截断。
- `src/runtime/host_pacing_win.cpp`：`mk.k==0`（限帧器正常回压导致 `k_from_measure` 报 `gated`）时
  沿用上次有效 `mk.k`（无则保持当前 `fg_k`），不再回落 `co.k`；传入 `pin.k_max=4`。
- 单测：`mgpu_k_planner_tests` 49 pass/0 fail（新增 auto_band kt=3/k_max=4/fin=30→4 用例）。
- 复现台回归（30s/项，`work_frac=0.9`）：
  `auto_fluc_30_40` out **117.3→120.0**、k3 段 68%→4%、ctl transitions **4→1**；
  `auto_steady_40` 自动选到 **k3/in=39.9/out=119.6**；`auto_steady_30` out=119.4 k4 100%；
  `auto_light_burst` out=119.8 k4 100%；`auto_fluc_heavy` out=116.1 k4 100%（in 29.2，4×in≈116.7）无换档；
  `fixed4_fluc_30_40` out=118.8 k4 100% drainfail=0。
- 仍未解决：`drainfail`（k=4@30fps 约 24/s、k=3@40fps 约 33/s）在复现台可稳定复现，另行排查。

**drainfail 修复（2026-12-15）**：
- 根因（`MGPU_DRAIN_TRACE=1` 的 `[dtr]` 顺序日志定位）：时间戳配对的 dup 分支
  （`frame_key <= pair_last_seq`）会先 `drain_game()` 拿到新颜色再 `Sleep(1)+Skip`；
  下一迭代主路径又调 `drain_game()`，1:1（k=4@30fps）时已无新帧 → 3×`Sleep(1)` 重试、
  `drainfail++`、`dr≈5ms`（每批白耗 ~3–5ms）。
- 修复：`HostCtx` 新增 `col_pre_drained`；重复守卫/dup 分支 drain 成功即置位，主路径
  `had_col = pre_drained_col || h.col_pre_drained` 直接消费并清除，不再重复 drain。
- 回归：`auto_steady_30` `drainfail 255→0`、`dr 5.1→0.00ms`、`idle 16→22.9ms`、out=119.3；
  `auto_steady_40`/`auto_fluc_30_40`/`auto_fluc_heavy`/`auto_light_burst` 均 `drainfail=0`、
  `pairmiss=0`、`starve=0`；`auto_fluc_30_40` out=120.0（k4 95%/k3 5%，transitions=1）；
  `auto_fluc_heavy` out=116.5（k4 100%，in 29.2≈4×in 116.8）；`auto_light_burst` out=119.9。

**输出指标口径修正 + OwnPresenter k 修复（2026-12-15，RTSS 对照）**：
- 现象：`auto_steady_30` 日志 `out_decl=120`、`flip=120Hz`，RTSS 却是 **60Hz**、GPU 占用像 30×2。
- 根因：`PRESENT_OWNER=ours` 的 OwnPresenter k 在 create 固定；自动档创建时 `h.fg_k=1` →
  旧代码回退 `kk=2`（`[own] live: k=2 interp=1`），`measure->k k=4 ... SET_FAILED`；
  且 `out_decl=in×k` 为名义值、旧 `out_meas` 为批率（30），均非上屏帧率。
  （`flip=120Hz rpp=2.00` 实际是 60fps；`flip/rpp` 才是上屏帧率。）
- 修复：`host_init_win.cpp` own k 取 `MGPU_PRESENT_OWNER_K`（默认 4）并锁 host k（k_auto=false）；
  own 模式禁用 band/fsr/capAIMD/k-budget 改 k；`host_window_win.cpp` 的 `out_meas` 改为
  `ΔPresentCount/Δt`（回退 `flip/rpp`），`[perf] out=` 改实测、另列 `decl=`、CSV 加 `out_decl_per_s`。
- 复测 `auto_steady_30` 40s：`[own] live: k=4 interp=3`、`flip=120Hz rpp=1.00`、稳态
  `out_real=120.0`（首窗含启动 102，3 窗均值 114/中位 120）、`out_decl=120`、`drainfail=0`、
  `pres_exec` 21.8ms/批（k=2 时 12.4ms）——现在才是真正的 30×4 输出与 GPU 负载。
- （已更新：OwnPresenter 现支持动态 k，见下面“OwnPresenter 动态 k”一节。）

**OwnPresenter 动态 k + 波动输入场景（2026-12-15）**：
- `own_presenter_win.cpp`：outputs 按容量分配（capInterp≥3）；新增 `own_presenter_set_k(p,k)`；
  `kExec[parity]` 保证 present 用本批 Execute 的 k；`stage_record_own` 每批 Execute 前下发 `h.fg_k`。
- `host_init_win.cpp`：own 模式自动档恢复 `k_auto`（init k=2，动态 set_k）；固定档用 OWNP_K/FG_K。
- 复现台新增 `auto_fluc_30_60`、`auto_fluc_30_40_jit` 波动输入场景，汇总打 `own set_k=N`。
- 验证：`auto_steady_30` `set_k 2->4`、flip 120/rpp1.00、稳态 out_real=120、drainfail=0；
  `auto_fluc_30_40` `set_k 2->3`→`3->4`（ctl transitions=1）、稳态 out_real=120；
  `auto_steady_40` k3(in=39.9) set_k 2->3 稳态 119.5；`auto_fluc_30_40_jit` k4 set_k 2->4 稳态 120。

### 8.15 2077 真机第二跑（动态 k / 实测输出）与 marker 配对核查（2026-12-15）

**真机第二跑（约 80s，自动档，port model）**：
- OwnPresenter 动态 k 生效：`[own] live: k=2` → `set_k 2->3` → `set_k 3->4`；`[own] exec stats ok=2280 fail=0`；
  `PRESENT_OWNER=ours -> 自建链 + 自持呈现` 确认在走自持呈现。
- 实测输出（口径已修）：`out_real` 稳态中位 112.6（10s 窗 109–117；首窗启动 92.9），`out_decl` 中位 110.3，
  `flip≈120Hz rpp≈1.0–1.2`；`in≈25–30`；`drainfail` 0–9/10s（合计 40/80s，原 ~239/10s）；
  `pairmiss=0/starve=0/0 设备移除`；lane 5/5/5。
- 模型：`MGPU_MFG_PORT=1` → `model_port_install donor=15,target=16,vendor=4098`（ported true-MFG）；
  按后续实验结论，**多帧 3x/4x 应使用 port model + 100% MV/Depth**（keep2x 已淘汰；MFG.md §7.4 已加更正）。
- 伪影核查：本次 **marker 精准配对未启用**（`prod_2077 MGPU_MARKER=0`、`cons_2077 MARKER_READ=0/LAGMARK=0`；
  `[wgc] marker decode: ok=0 fail=2100`）→ `[pair]` 行的 100% 其实是**时间戳启发式回退路径**的计数。
  时间戳配对在快速运动/遮挡处可能选错相邻 publication → 是边缘/拖影伪影的候选来源。
  已将 `prod_2077.bat` 默认 `MGPU_MARKER=1`、`cons_2077.bat` 默认 `MGPU_MARKER_READ=1/MGPU_WGC_LAGMARK=1`；
  复现台新增 `auto_steady_30_marker`、`auto_fluc_30_40_marker` 场景与 summary `wgc marker decode ok/fail` +
  `[MARKER DECODE FAIL]`（marker on 但 ok=0）校验。下一跑 A/B：其余不变，只开 marker 对照伪影与 pair 指标。
- 性能预算分析：2077 跑在 3080Ti（nvidia-smi 92%），**XeFG 插值/呈现/拷贝都在消费端 AMD 6750**；
  `[own] gpu: exec` 23.3–32.2ms/批（中位 ~27ms），`pres_exec` 中位 26.97ms；live 还多 `hud=3.59ms`
  （`MGPU_OWN_UI_MODE=1`=NONE 时 OwnPresenter 不消费 hudless，属纯浪费）+ conv/拷贝/present，
  合计 ~31–35ms vs 33.3ms 预算 → `present` 偶发 36–37ms、批周期漂到 36–46ms、批率 22–28/s → out 108–113；
  游戏原生在重场景也会掉到 `nat=28–30 (work 33–36ms)`，4×in<120。
  另：own pacer floor 平均等 5.8ms（8500+ waits/80s），host 进程未调 `timeBeginPeriod(1)`，CPU 忙时抖动更容易吃预算。
  下一跑 perf A/B：关无用的 UI/HUDless（`prod_2077 MGPU_UI_PATCH=0`、`cons_2077 MGPU_TAG_HUDLESS=0`）
  预期回收 ~3.6ms 显示卡 GPU；复现台已加 `auto_steady_30_noui` / `keep2x` / `keep2x_noui` 对照场景（先关游戏再跑）。

### 8.16 marker 配对真机失败根因与 v7 Present-time 盖章（2026-12-15）

- **复现台 marker 验证（已补齐）**：`auto_steady_30_marker` / `auto_fluc_30_40_marker`：
  `[wgc] marker decode ok=592 fail=8` / `ok=591 fail=9`（约 98.7%，fail 集中在启动），稳态
  `pair hits=30/s misses=0 dup=0 rate=100%`；动态 k `set_k 2->3->4` 正常；`drainfail=0`。
  `run_scenarios_win.py` 已加 marker 场景与 `wgc marker decode ok/fail` + `[MARKER DECODE FAIL]` 校验。
- **真机 marker 失效**：prod/cons 默认改 `MGPU_MARKER=1 / MARKER_READ=1 / WGC_LAGMARK=1` 后，
  2077 日志 `[wgc] marker decode: ok=25 fail=5375`（<0.5%，仅启动瞬间）；`[pair]` 实际仍走时间戳回退。
  原因：游戏侧 marker 是在 Evaluate / SL tag 的 open list 里画的，2077 之后还有
  HUD/后处理/拷贝（HDR scRGB），把 4 个 6×6 角块覆盖/破坏；bench 合成路径没有后续 pass 所以正常。
- **修复（producer API v7）**：新增 `MgpuProducerApi::present_marker(queue, swapchain)`，
  fakerFG 的 DXGI Present/Present1 detour 在**真实 Present 之前**调用；producer 用游戏 present 队列
  提交一个只画 4×6×6 角块的小 list（PRESENT→RT→PRESENT）到 `swapchain->GetBuffer(GetCurrentBackBufferIndex())`，
  marker code 仍用本帧 `g_meta.frame_id/qpc_ms`。这样 marker 是最终画面上最后写入的内容。
  - 涉及：`third_party/mgpu_contract/mgpu_producer_api.h`(v7)、`producer_loader_win.cpp`、
    `dxgi_hook_win.cpp`、`xm_producer_win.cpp`；新增日志 `present_marker: stamped on final backbuffer`。
  - 复现台回归（假 FG 直接调 producer API）：`producer api v7 size=80`、marker decode `ok=293 fail=7` 不变。
- **待真机复测**：用 v7 fakerFG/producer 重新启动 2077（marker=1），确认 `[wgc] marker decode ok>0`
  且 `[pair]` 真正走 marker 路径，再看边缘伪影是否与时间戳错配有关。

**8.16.1 真机复测（v7 present_marker，2026-12-15 22:17–22:26）**：
- 部署确认：`fakerFG.log` → `producer api v7 loaded (from module dir, fg api v4)`；
  `dxgi: swapchain vtable hooked (Present=1 Present1=1)`；`xess_mfg_producer.log` →
  `present_marker: stamped on final backbuffer`。
- **marker 解码 100%**：`[wgc] marker decode: ok=2700 fail=0`（上一跑 time-stamp 回退时 ok=0/25）。
  `[pair] marker` 稳态 `hits≈29-30/s, misses=0, stale=0, rate=100%`（全程仅 1 次启动/卡顿 miss，
  `why=ms_win d_ms=125`）。dup 时有（每行 0–39），但 rate 仍 100%。
  配对路径已从时间戳启发式切到真正的 **colour↔MV marker 精准配对**。
- 运行指标：`own set_k 2->3->4` 动态 k 正常；k=4 全程 100%；
  `perf_consumer.csv` 10s 窗口 out_real = 97.4/110.5/118.1/112.0/117.9/116.9/109.5/112.1/114.2；
  `[host] rate` 88 行：in 中位 29.1、out_meas 中位 **116.6**（out_decl 116.5，口径一致）；
  `drainfail=0`（仅 70s 窗口有 1 次 + starve=60 的瞬时卡顿）、`pairmiss=0`（除 1 次卡顿）、
  `own exec stats fail=0`、0 设备移除；lane 5/5/5。
- 待人工视觉确认：边缘伪影是否随 marker 精准配对改善（若仍存在，下一嫌疑：own uiMode=1
  下 HUDless/UI 流水线是否影响输入、MV/Depth 的 100% 直传缩放、port 模型 15→16 输入口径）。

### 8.17 2077 真机第三跑：帧率不稳 / 跳帧排查（2026-12-15 22:17–22:26 日志）

- **marker 已 100%**（ok=2700 fail=0，pair rate=100%）。
- **帧率不稳**：`perf_consumer` out_real 97.4–118.1（中位 112.6），`[host] loop` period 34.45ms 中位 / 最大 45ms；
  `[own] gpu: exec=27–37ms`（k=4 interp=3）+ `prep hud=2.0–5.5ms` + `conv 0.2–1.5ms` + copy/present；
  显示卡 RX6750 GRE 单批 GPU 预算 33.3ms 被挤爆 ⇒ `floor late≈9%`（floor w/l≈10000/940）、`ringWait max 15ms`、
  `present 30.5ms/批` 偶发 45ms。
- **生产端限帧**：`xm:` 行 `tick=33333 engage=1 dlk=4`，42% 的帧limiter waits 均 7.6ms（Hold 到 30Hz）；
  游戏 tag lane pub 35–39/s（`nat=39–52`），被 Hold 到 30；因 publish 开销/抖动，实际 `acc_p50=34.3ms`
  （out 111–117 而非 120），`[host] cap` 报 `HeldAtC out=0.925–0.954`。
- **浪费已修**：`MGPU_OWN_UI_MODE=1(NONE)` 时 OwnPresenter 不消费 hudless（Execute 只在 uiMode 0/4 传），
  但宿主 prep 每批仍重建 HUDless（真机 2–5.5ms/批，bench 0.6ms）⇒ 新增 `own_presenter_wants_hudless()`，
  prep 侧按 uiMode 跳过（bench 验证 `[gpu] prep hud=0.00`）。
- **跳帧/回放**：日志有 1 次 `ring starve -> 1X present colour` + `repeat last frame` + `slot fence not ready`（70s 窗口
  `starve=60`），以及 ~9% floor 迟到帧；1X 回落会呈现 WGC 实时颜色（比刚呈现的插值帧旧 1–2 帧）再切回 FG，
  与"回放之前一两帧"观感一致；另外 prod `MGPU_PACE_HEADROOM=0`（钉 120/k 精确 30Hz）对抖动敏感，
  建议下次真机 A/B：`MGPU_PACE_HEADROOM=1`（auto 目标 116）对照；并继续观察 `ring starve`/`slot fence not ready` 计数。

**8.17.1 真机验证（修掉 own+NONE 的 HUDless 浪费后，2026-12-15 22:33–22:36）**：
- `[gpu] prep conv=0.22 dec+up2=0.00 hud=0.00`（原 hud=2.0–5.5ms/批）；
- `[own] gpu: exec=23.4–29.5ms`（原 27–37ms）；`[own] pacer` **ringWait max=0.00ms**（原 7.9–15.3ms），
  floor late 528/10919 ≈ 4.8%（原 ≈9%）；
- `[host] loop period` 中位 **33.48ms**（原 34.45），最大 40.7ms（原 45.4）；
- `[host] rate`: 98 行全部 k=4；`in` 中位 29.8、**`out_meas` 中位 118.95**（均值 115.1，仅启动首行 29.8 异常），
  `out_decl` 中位 119.25，`flip=120Hz rpp=1.00–1.01` 稳态；
- `perf_consumer.csv` 10s：115.1 / 115.1 / 119.3 / 116.2 / 119.5 / 119.7 / 114.4 / 119.4（原 97–118，中位 112.6）；
  drainfail=1 次（20s 窗口，启动）、pairmiss=1 次（启动 fid=438 ms_win d_ms=125）、starve 仅启动过渡；
- marker decode ok=2700 fail=0；稳态 `[pair] rate=100%`；0 设备移除；lane 5/5/5。

**8.17.2 真机第二轮（22:39–22:43，hud=0 生效）与 70s 卡顿根因**：
- marker ok=2100+ fail=0、`hud=0.00`、out_real 115.2–118.4（in 29.3–30.0），`flip=120Hz rpp=1.02`。
- **周期性卡顿（~70s 一次）**：
  - 消费端 `[xm] raw/prep wait timeout: slot=7 val=128 done=127`（等槽 fence 20ms 超时）→
    `MV/Depth copy failed -> skip` → `ring starve -> 1X present colour (k=4)`，同一窗口 `starve=60 drainfail=1 pairmiss=1`、
    `out=115.2 / in=26.5`，恢复后 `[host] cap: Starved ... INFEASIBLE`。
  - 生产端同一时刻 `present: credit stall -> skip publish`（credit stall 累计=1，avg wait 11.8ms、link≈100–117ms、inflight=3）。
  - 1X 回落呈现 WGC 实时颜色，比刚呈现的插值帧旧 1–2 帧 → 就是"突然回放之前一两帧"。
- **修复（消费端，已构建）**：
  1. 槽 fence 等待 20ms → 3×20ms=60ms（跨卡传输偶发落后仍能出本批）；
  2. 仍不就绪时不再立刻切 1X，而是 Skip 重试（最多 6 次≈120ms，保持上一帧在屏上）后才切 1X；
  3. `mv_starve_run>=60` 循环计数（~2ms）改为**时长 ≥120ms** 才切 1X（原阈值会因瞬间抖动切 1X→回放）。
  - 另：`MGPU_PACE_HEADROOM=0` 仍钉 30Hz（in 29.3–30、out 117–118）；待 A/B `PACE_HEADROOM=1`（目标 116）。
- 备注：本轮游戏在消费端被结束/重建时退出（Windows 事件日志无 Application Error 记录；producer 最后一行
  `fg gate: enabled=0`），两次都发生在约 4–5 分钟会话末尾，需下次真机观察是否与 v7 present_marker 或消费端 teardown 有关。

### 8.18 2077 真机伪影与帧率不稳根因（2026-12-15 深夜）

**边缘/模型伪影（两大输入语义错配）**：
1. **INVERTED_DEPTH 从未置**：`own_presenter_create` 里 `ip.flags = 0`（forward depth），而 CP2077
   的 depth 实测是 **reversed-Z**（FG_INPUT_V13_2077.md：depth=reversed(measured)）；
   XeFG 按 forward depth 做深度反投影/遮挡判定 ⇒ 屏幕与高对比模型边缘大片伪影。
   已在 `own_presenter_win.cpp` 加 env：`MGPU_OWN_DEPTH_INV=1`（1<<0）、`MGPU_OWN_NDC_MV=1`(1<<3)、
   `MGPU_OWN_JITTERED_MV=1`(1<<4)，`cons_2077.bat` 默认 `MGPU_OWN_DEPTH_INV=1`（bench 合成 forward 保持 0）。
2. **相机块一直是零**：真机 `slSetConstants` 走 `sl_arch_win.cpp` inline hook →
   `mgpu_sl_on_constants` → `on_constants_impl`，而写相机块（`camera_from_vp` → `cam_block()`）只在
   `sl_proxy_win.cpp` 自己导出的 `slSetConstants` 里（真 interposer 被 hook 后是死代码）⇒
   `g_cam->valid` 永远 0 ⇒ producer 槽里 view/proj 全 0 ⇒ own presenter 退回"单位 view + 写死 60° FOV"
   （`[diag3] consts view0=0 proj0=0`）。已把相机块写入搬进 `on_constants_impl`（带合法性校验 +
   一次性日志 `sl: constants cam fov=.. aspect=.. near=.. far=.. inv=.. vp=.. ok=` 与 mv dilated/jittered）。
   → 下一跑看 `[diag3] consts` 的 view0/proj0 是否非零、以及 `sl: constants cam` 日志。

**帧率不稳（真实场景 vs 复现台差异）**：
- 复现台输入是合成 30fps，consumer 侧 ack 快；真机 `credit` 闸门在游戏 Present 线程内
  **每帧等 ~11.8ms**（`credit: inflight=3 link=100–117ms wait_avg=11790us waits≈34/s`），
  与限帧器（tick=33333）叠加 ⇒ 游戏帧周期抖动（`acc_p50=34.3ms p90=42ms`）⇒ 约 5–10% 帧迟到、
  `in=29.3–29.5` 而非 30.0、out 117–118 而非 120；偶发 50ms credit 超时还导致
  `present: credit stall -> skip publish`（与 70s 的 `slot fence not ready`/`ring starve` 同一事件）。
- 已在 `prod_2077.bat` 置 `MGPU_CREDIT=0` 做 A/B（v1 行为，16 槽 + marker 配对仍安全），
  预期 `in→30.0`、out→120、credit wait 消失。
- 另：`cons_2077.bat` 改 `MGPU_HOST_CLICK_THROUGH=1`（原来 0，全屏覆盖层抢输入，无法操作/关闭游戏）。

### 8.19 对照 lock_frame 的 XeFG 输入 + 协议驱动资源（2026-12-15 23:15）

**伪影（对照 lock_frame/faker_fg/{proxy_streamline.cpp,backend_xefg.cpp}）**：
1. **motionVectorScale 恒为 1.0（重 bug）**：`make_xefg_constants(cam)` 的相机默认 mvec_scale=1.0（非 0），
   而 `host_present_win.cpp` 只在本字段 `==0` 时才用 `frame_meta` ⇒ producer 按 lock_frame 规则算好的
   `mv_scale(=mvecScale*MV分辨率)` 被丢掉，交给 XeFG 的是 1.0（MV 是归一化速度 ⇒ 缩放错几千倍，
   插值几乎不跟随运动）。已改为**帧元数据优先**（fm.mv_scale>0 直接覆盖、jitter 用 fm）。
   另在 `sl_proxy` 对 mvecScale 做保护：|mvecScale|≤4 视为归一化乘分辨率，>4 视为已是像素原样传。
2. **相机 block**：照 lock_frame `fill_camera_from_constants`+`tag_frame_constants` 移植进
   `sl_proxy_win.cpp:on_constants_impl`：
   - `cameraFOV` > 3 视为**度**（CP2077 75/60）转弧度；
   - near/far/fov/aspect 从 `cameraViewToClip` 反推（行主序，c=m10≈0→far=∞；zn=d/|e|；
     vfov=2atan(1/|m5|)；aspect=|m5|/|m0|）；
   - 投影按 LH + `depthInverted` 交换 near/far + far=∞ 用极限形式（m10=1,m11=1,m14=-zn）；
   - view 由 cameraRight/Up/Fwd/Pos 构造（pos=0 退单位阵）；
   - 周期日志 `sl: constants cam#N … derived=… mvec=…`。
3. depth_inverted 已由 `MGPU_OWN_DEPTH_INV=1` 生效；`mv jittered/dilated=0`（2077 声明）。

**协议驱动（消费者决定资源/处理；退出回独立态）**：
- `xm_transport.h` 新增 `kStreamFlagOff=1`；`plan_from_env` 支持 `MGPU_UI_OFF=1`。
- `host_run_win.cpp`：`PRESENT_OWNER=ours` 且 `MGPU_OWN_UI_MODE` 非 0/4（即 NONE/不重建 HUDless）时，
  自动在计划里给 ui 流置 `kStreamFlagOff` 并 `plan_seal()` 重算 CRC（首版漏 seal 被 producer `REJECT crc`，已修）。
- producer：`xm_tx_layout_win.cpp` 按 `stream_off(ui)` 建 0 个 ui 槽、`lreq.ui_patch=false`；
  `xm_record_win.cpp` 的 title-list UI synth/encode 仅当 `streams[kStreamUi].slots!=0` 才做；
  `xm_present_streams` 原有门已含 slots!=0。
- marker：`api_present_marker` 增加 `plan_ready()` + 消费者心跳 ≤1s 才盖；record 侧 marker 同样加心跳+plan 门
  ⇒ 消费者退出 1s 后生产者不再对游戏后缓冲/队列插任何 pass（独立运行态）。
- `prod_2077.bat`：`MGPU_UI_PATCH=1`（由协议关 ui）、`MGPU_CREDIT=0`、`MARKER=1`；
  `cons_2077.bat`：`MGPU_OWN_UI_MODE=1`、`MGPU_OWN_DEPTH_INV=1`、`CLICK_THROUGH=1`。
- 复现台回归：`auto_steady_30` plan 变成 `ui(… f1 …)` 且 producer 接受（`[tx] applied plan`），
  k=4 100%、drainfail=0/pairmiss=0/starve=0、dev_removed=0。

**8.19.1 真机验证（相机 + ui-off 协议，23:19–23:24）**：
- **相机已真实**：`sl: constants cam#8400 fov=0.8902 aspect=1.7778 near=0.0200 far=16777.2 inv=1 derived=1 ok=1
  mvec=1.000/1.000 jit=… | mv dilated=0 jittered=0 camMotion=1 | vp=1.179/2.096/-0.000/0.020`；
  `[diag3] consts … view0=-0.364 proj0=1.179 proj5=2.096`（之前全 0）。相机推导自 cameraViewToClip（
  CP2077 的 fov=75°/60° 是度；near/far 由矩阵反推）。
- **ui-off 协议生效**：`[host] plan … ui(… f1 L5)`，producer plan accepted；
  生产端节奏彻底变稳：`acc_p50=33.326ms acc_p90=33.540ms dmax=34.026ms`（之前 42/56ms），
  `[host] cap: HeldAtC Hold … wait=15–16ms in=29–30 | nat=55–60 work=17ms`（游戏原生回到 55–60fps，
  被限帧器稳稳压到 30Hz）。
- **消费端仍有 2.5% 缺口**：consumer `in` 中位 29.2、out_meas 中位 116.8（min 100.5），
  `[host] loop period` 中位 34.22ms > 33.33 —— 因为 `cons_2077.bat` 是 **MGPU_PF_THREAD=0**（单线程
  capture+prepare+present 全在主线程，prep 0.23 + submit 2.45 + dr 1.53 没和 25ms 呈现网格重叠 ⇒
  每批超 ~0.9ms 掉一个 vblank）。已改 `MGPU_PF_THREAD=1`（worker 线程并行 capture/prepare）。
- **mv_scale 仍是 1.0**：host 已改为帧元数据优先，但 `[diag3] fm.mv_scale=(1,1)`，说明 producer
  写进槽的 g_meta.mv_scale 本来就是 1。已在 sl_proxy（`sl: publish mv_scale=… (mvec=… mw=…)`）、
  producer record（`record: mv_scale f->=(…) g_meta=(…)`）、host `[diag3] fm.mv_scale` 三处加一次性诊断，
  下一跑定位是 `mvec=1×mw 没生效` 还是 `record 没拿到 f->mv_scale`。

**8.19.2 用户核对三项（port 模型 / 自持 Execute / 100% MV-Depth）**：
- port 模型：consumer 日志 `[xefg-mfg] model_port_install donor_model=15,target_model=16,vendor=4098` +
  `shader_replacement_set …` + `model_port_applied … edits=167 reconstruction_texture=true` ⇒ 自持呈现确实是 port 15→16。
- 调度：`own_presenter_execute()` 直接调 `xefgInternal Execute(ctx, list, ExecuteParams{firstOutput=0,
  outputCount=0, interpolatedFrames=k-1})`（整批一次，内部 API，**不走库的 swapchain Present 调度**）；
  `[own] exec stats ok=5160/5160 fail=0`、`[own] gpu: exec=28.19ms (k=4 interp=3)`。
- 100% MV/Depth：plan `mv(p1 i2 pc100) dp(p1 i2 pc100)`，producer `mv=100% depth=100%`，
  `pw=3840 ph=2160`，槽字节与 100% fr_direct 一致；**但传给 XeFG 的 motionVectorScale=1.0**（应为
  mvecScale×MV尺寸≈3840/2160）：`[diag3] consts mv_scale=(1.0,1.0)`。这是伪影未改善的首要嫌疑——
  MV 数据是 100% 原生的，但按 1/3840 缩放后等于“几乎没有运动”。可能根因：2077 某时刻的
  `mvecScale=(0,0)` 进入 `sl_proxy`（`if(|msx|<=4) msx*=mw` → 0），producer record `f->mv_scale_x ? … : 1.0`
  ⇒ 1.0。已在 sl_proxy 加 `|msx|<1e-6 → 1.0` 再乘 mw；并在 sl_proxy/producer/host 三处加一次性诊断日志，
  下一跑确认 `sl: publish mv_scale=3840/2160`、`record: mv_scale f->=(3840,2160)`、`[diag3] fm.mv_scale=(3840,2160)`。
- `nat=` 指标口径：`cap.h` 的 `hi_hz = 1e6/work_p50_us`（CPU 忙时上界），**不是游戏原生帧率**；
  限帧器 Hold 时 work≈17ms 得出 ~59，而真实原生 35–45（受 GPU 帧时间决定）。后续不再把它当原生 fps，
  原生帧率改用 `MGPU_PACE=0` 校准跑或由游戏帧间隔测量。
- 消费端 PF_THREAD：上轮确认单线程 loop 34.2ms>33.33 掉 2.5%；已改 `cons_2077.bat MGPU_PF_THREAD=1`（23:25 build）。

### 8.20 对齐 lock_frame / OptiScaler 的 DLSSG→XeFG 输入链（2026-12-16 00:05）

对照 `lock_frame/faker_fg/{proxy_streamline.cpp,backend_xefg.cpp}` 逐项审计：

| 输入 | lock_frame/OptiScaler | 我们（own presenter） | 状态 |
|---|---|---|---|
| 相机 fov/near/far/aspect | 度→rad；非 UE 从 cameraViewToClip 反推；xefg_constants 同式 | 已移植进 sl_proxy on_constants_impl | ✅（真机 view0=-0.364 proj0=1.179 proj5=2.096） |
| 投影矩阵 | LH + depthInverted 交换 near/far + far=∞ 极限形式 | 同上 | ✅ |
| view 矩阵 | cameraRight/Up/Fwd/Pos 构造；无 basis 时保留上次有效值（g_cam_*） | 刚补：basis 持久化（s_basis/s_r…） | ✅（本次构建） |
| jitter | sl::Constants.jitterOffset 每帧直传 | fm.jitter 优先 + cam 兜底 | ✅ |
| motionVectorScale | c.mvecScale × MV_width（MvScaleMultiplyResolution=1），verbatim 交给 XeFG | sl_proxy `|mvec|≤4 → ×mw`，mvec=0 保护为 1.0；host 帧元数据优先；own Execute 再 ×W/mw（1:1 时=1） | ✅（下一跑日志确认 3840/2160） |
| previous/current 帧常量 | 每帧 TagFrameConstants，库自行保存 previous | 刚补：OwnPresenter 保存上一批 view/proj/jitter/mv_scale 作为 previous（原来两者用同一份 current，相机/jitter 每帧变 ⇒ 上一帧重投影错） | ✅（本次构建） |
| depth 方向 | `c.depthInverted` → INVERTED_DEPTH；CP2077 reversed-Z | `MGPU_OWN_DEPTH_INV=1` → flags=0x1 | ✅ |
| MV flags | MV_JITTERED/DILATED/3D/RESET/CAMERA 等随帧发布 | 真机 2077：dilated=0 jittered=0；未做 reset 标志传递（见下） | ⚠️ 部分 |
| depth/MV 资源 | 标题原生资源 verbatim；MV/Depth 尺寸必须一致 | 100% fr_direct 无损（bit-exact fr_codec），3840x2160 两者一致；消费端解码到 R16G16_FLOAT / R32_FLOAT 并以 NON_PIXEL_SR 交给 XeFG | ✅ |
| HUDless/UI | 默认 TagHudless=0/TagUi=0 ⇒ uiMode AUTO→NONE | own uiMode=NONE、协议关 ui 流（省 10ms 游戏 GPU） | ✅ 与 lock_frame 默认一致 |
| resetHistory | c.reset → TagFrameConstants.resetHistory | internal Execute API（xefgInternal ExecuteParams/Frame）**没有 resetHistory / frameRenderTime 字段**，无法传；仅 sl_proxy 写入 cam.reset_history 备查 | ⚠️ 能力限制 |
| frameRenderTime | FG-off 时的原生帧时间 | internal API 无该字段；host 用输入间隔（被限帧到 33.3ms） | ⚠️ 能力限制 |

结论：剩余可见缺口是 motionVectorScale（本轮已修，待日志确认）与 previous/current 常量分离（刚补），
这两项正是“数据 100% 原生但仍大量边缘伪影”的最可能来源；resetHistory/frameRenderTime 受内部 Execute ABI 限制，
若后续仍需要只能换回公开 swapchain 常量接口（或重建 context 做 reset）。

**8.20.1 真机验证（PF_THREAD=1 + previous 常量 + 相机 basis，00:08–00:16）**：
- 相机：`sl: camera view basis=1 reset=0`（2077 给真实相机基向量，view0=-0.237），fov/aspect/near/far 正常；
- **帧率**：`PF_THREAD=1` 生效后轻载段 `in=30.0 out_decl=119.9–120.1 out_meas=119.9–120.1
  flip=119.9–120.1Hz rpp=1.00` —— 首次真正贴满 120；后段重载 `exec=28.7ms`（显示卡 6750）
  → consumer in=28.3–28.9、out=111–115（预算边缘；生产端仍 acc_p50=33.33ms）。
- **mv_scale 之谜解开**：producer 同一毫秒收到两条 record：
  `record: mv_scale f->=(3840,2160) g_meta=(3840,2160)`  **来自 SL tag lane（正确）**；
  `record: mv_scale f->=(1.000,1.000) g_meta=(1.000,1.000)`  **来自 NGX DLSS-G lane（build_input 没读 MvecScale）**。
  2077 同时走两条 lane 发布，消费端按 marker 配对时有时配到后者 ⇒ XeFG motionVectorScale=1.0 ⇒ 伪影不改善。
  修复（已构建 `fakerFG.dll 6e6d55fc`，待部署）：
  - `sl_proxy` 导出 `mgpu_sl_constants_get(jitter/mvecScale 全局)`；
  - `dlssg_provider build_input` 读取 `NVSDK_NGX_DLSSG_Parameter_MvecScaleX/Y`+`JitterOffsetX/Y`，缺则回退 SL 常数；
    按 `|mvec|≤4 → ×MV 分辨率`（=sl_proxy 同规则）写 `in.mv_scale_x/y`。
  - host 侧 `[diag3] fm.mv_scale=(1,1)` 就是配到 NGX lane 的记录；两条 lane 都修正后应恒为 3840/2160。

**8.20.2 真机验证（fill_camera_frame 覆盖修复 + depth 投影符号修复，00:20–00:30）**：
- `record: mv_scale f->=(3840,2160) g_meta=(3840,2160)`（两条 lane 均 3840）；
- `[diag3] fm.mv_scale=(3840,2160)`、`[diag3] consts: mv_scale=(3840,2160)`、`[own] consts->lib mvscale=(3840,2160)` ✓
- `[own] exec inputs: uiMode=1 uiComp=0 | cur ui=0 hud=0 | prev ui=0 hud=0 | cur mv/dp/bb 非空` ✓
- 帧率：69 行 `[host] rate`：in 中位 **30.0**、out_meas 中位 **120.0**，`perf` 10s 窗口 118.5–120.0（50s 一窗 114.8）；
  `flip=120.0Hz rpp=1.00`；starve/slot-fence 事件 1 次（启动）。
- 相机：jitter 正常每帧变、view0 随相机变（-0.006…-0.625），proj0=1.179 proj5=2.096。

### 8.21 延迟基线 + 菜单/崩溃修复（2026-12-16 00:27–00:45）

- **延迟基线与探针**（`[lat]` 1Hz，marker 12-bit ms 为 0 点）：
  `wgc_cap = 77–82ms`（游戏帧记录→WGC drain 到颜色），`real_at_present = 109–113ms`（→真帧 Present 返回）；
  `[lat]` 两项差值 ≈31ms = 消费端 prep/Execute + 批内 gen1..gen3 摊开（25ms）+ 呈现排队。
  当前配置 BUFFERS=12 / LAGMARK=1 / PREFETCH=1 / OWN_MAXLAT=3；`cons_2077.bat` 已改 if-not-defined 便于 A/B。
- **菜单卡死（1X 态）**：`own presenter` 在 `fg1x/mv_starve1x/!tag_mv` 时 present 虽已 realOnly，但 `stage_record_own` 仍每批调 XeFG Execute（用陈旧 MV/新颜色推进 history，4K×3 插值 28ms/帧，菜单 60fps 时压死显示卡并污染 history）。
  修复：`stage_record_own` 在 `!sl.tag_mv || h.fg1x || h.mv_starve1x` 时**跳过 Execute**（只保留 worker A 段真帧拷贝）；退出菜单恢复时 XeFG 从上一批 prev 继续（internal API 无 resetHistory，必要时重建 context）。
- **游戏崩溃（access violation read 0x40，菜单/consumer 断开后）**：2077 菜单直接调 `slDLSSGSetOptions/GetState` 导出符号，我们此前只 hook 了 `slGetFeatureFunction`；剥掉插件后真 interposer 对导出符号行为异常，且 fake_get_state 只写一个字段（status/VRAM/minW 为 0）。
  修复（对齐 lock_frame）：
  - `sl_arch_win.cpp` 直接 inline hook `slDLSSGSetOptions/slDLSSGGetState` 导出 → fake 实现；
  - `hk_sl_gff`：fake player 下未知 DLSS-G 函数返回 `eErrorFeatureMissing`（不再转发给被剥掉的插件，避免返回 eOk 但空指针 → 0x40 崩溃）；
  - `fake_set_options` 读 mode/frames 并限帧日志；`fake_get_state` 填 status=eOk / VRAM / minWidth / v2 字段。
- 新构建已部署（fakerFG `…`，host `bin\mgpu_vrr_host.exe` 00:28+ 延迟探针）。

### 8.22 重连崩溃根因（0x40）2026-12-16 00:41

- **现场**：游戏长时间独立运行后，第二次启动 consumer 的同一毫秒 producer 日志：
  ```
  [24758671] tx: relayout requested (protocol change)
  [24758671] slots: init async / slots: using 16 / canonical / layout: ctl=6464 ...
  [24758671] tx: transport torn down (all stream resources released)
  ```
- **根因**：consumer 退出时 host 写 `hb_consumer_ms=1`；新 consumer 的 TransportPlan 在 `on_record` 的 `poll()` 里被应用并开始 `start_slot_init/ensure_slots_impl`；
  随后同一帧 `api_present` 的“心跳过期”判断只看 `hb_consumer_ms=1` → 判定 >5s stale → **当场 `teardown()` 释放刚建/正在建的
  槽/映射/堆/staging** → 读写已释放对象（读 0x40）→ 游戏崩溃（REDEngine 报告 access violation read 0x40）。
- **修复**（producer）：
  - `xm_tx_apply_win.cpp` 记录 `g_last_apply_ms`（每次 plan 应用/相同也更新），导出 `tx::last_apply_ms()`；
  - `api_present` 心跳有效值取 `max(hb_consumer_ms, last_apply_ms)`；
  - teardown 需同时满足：raw hb 过期 >5s、last_apply 过期 >5s、`g_init_pending==0`、`plan_ready()`；
  - `api_present_marker` 的 hb 门同样用有效心跳（重连瞬间 marker 不会因旧 hb=1 被关掉）。
- 重新构建/部署：`xess_mfg_producer.dll` 00:44、`fakerFG.dll` 00:36（含菜单/1X 跳过 Execute、slDLSSG 导出 hook、fake_get_state 补全）、host 00:36。

### 8.23 延迟 A/B 与 consumer 退出/重连稳定性（2026-12-16 00:46–01:00）

**延迟 A/B（`[lat]`，消费者热重启，游戏不重启）**：

| 配置 | wgc_cap | real_at_present | 帧率 |
|---|---|---|---|
| baseline: LAGMARK=1 BUFS=12 PREFETCH=1 MAXLAT=3 | 77–78ms | 109–111ms | 120.0 |
| LAGMARK=0 | 50ms | 83ms | 120.0 |
| LAGMARK=0 + BUFS=6 | **44–46ms** | **77–79ms** | 120.0 |
| + PREFETCH=0 | 57–65ms | 87–93ms | 117.9（+抖动）|
| LAGMARK=0 + BUFS=6 + MAXLAT=2 | 49–56ms | 82–87ms | 117.8（+抖动）|

- 结论：`LAGMARK=0`（−27ms） + `BUFFERS=6`（−5ms）是纯收益且保持 120.0；`PREFETCH=0`、`MAXLAT=2` 劣化（回退）。
- `cons_2077.bat` 默认已改为 `LAGMARK=0 / BUFFERS=6`（其余不变：PREFETCH=1 / MAXLAT=3）。
- 重连循环（3 次 start→10s→kill→3s）在修 `last_apply_ms` 后通过，Game 存活。
- **BUFFERS=4 测试期间崩溃**（画面卡住几帧后崩溃）：producer teardown 距 consumer graceful 退出仅 ~170ms——
  因为上一版 `hb_eff=max(hb,last_apply)` 让 session>5s 时 `hb==1` 立即触发 teardown，而该批跨卡共享资源/拷贝可能仍在 GPU 在飞
  → device 挂起/移除 → 游戏冻结后崩溃。
  修复（producer）：`hb==1/0` 立即判死；`g_last_pub_ms` 记录最后一次发布/GPU 提交，**teardown 需 `now > last_pub + 2s`
  && init 空闲 && hb/app 旧**；`api_present_marker` 同语义（`hb==1` 立即停、新 plan 2s grace）。

**8.23.1 延迟 A/B 的 2×2 重影定位（T1–T4）**：

| 测试 | LAGMARK | BUFFERS | NOCOPY | wgc_cap/real | 快速转视角 |
|---|---|---|---|---|---|
| T1 | 0 | 6 | 0 | 55/88 | **重影** |
| T2 | 1 | 12 | 1 | 84/117 | 干净 |
| T3 | 0 | 12 | 1 | 44/77 | **重影** |
| T4 | 1 | 6 | 1 | 80/113 | **干净** |

⇒ 重影来自 **`MGPU_WGC_LAGMARK=0`**（T1/T3 都有、T2/T4 都无）；`BUFFERS=6` 安全（T4 干净）。
怀疑：非 lagmark 路径 `emit()` 读 marker 后立即 `held.Close()` / 借用纹理只活一个 drain 间隔，消费端 D3D11 转换（SRV 读 WGC 帧 → R10 sink）在 GPU 侧尚未落地就被 WGC 池复用覆盖
（T1 NOCOPY=0 仍重影：`CopyResource` 是异步的，随后 `held.Close()` 同样过早）。
- 默认已回退为 `MGPU_WGC_LAGMARK=1`（保留 `MGPU_HOST_BUFFERS=6`）；延迟 ~80/113ms（vs 原始 12-buf+lag1 的 83/117）。
- 后续若要拿回 LAGMARK=0 的 −27ms：修 `emit()` 的生命周期——`CopyResource` 后保持 WGC frame 到下一次调用
  （或在环拷后加 GPU 完成同步），让源纹理不在异步拷贝期间回池；再 A/B 验重影与延迟。

### 8.24 配对指标修正 + 延迟指标进入复现台 + WGC lag0 生命周期修复（2026-12-16 01:10）

- **旧 [pair] 指标盲区**：`rate = hits/(hits+misses)` 不计 `ny/stale/dup`，且 **marker 配对失败后 `ring.acquire_next()` 静默拿槽**（fallback）也不计入；重影时仍显示 100%。
- **新指标 `[pair2] strict`**：
  - `seq1` = 成功配对的 `frame_key` 恰为 last+1（连续）；`gap` = 跳号配对；
  - `fallback` = marker 配对失败但 acquire_next 拿到了槽（静默错配，之前完全不可见）；
  - `strict = seq1/(seq1+gap+fallback+miss)`；每 1 Hz 打印；WGC 重复交付(dup) 不计入（不是新颜色）。
- **延迟指标上复现台**：`run_scenarios_win.py` 解析 `[lat]`，summary 输出
  `lat: windows wgc_cap_mean=… real_at_present_mean=…`；新增场景 `pair_lag0` / `pair_lag1_b6` / `pair_lag0_b6`；
  PURGE 增加 `MGPU_HOST_BUFFERS`。
- **WGC lagmark=0 重影修复（wgc_capture_win.cpp）**：
  - 非 lagmark 路径把输出的 WGC frame 多持有**两个 drain 间隔**（新增 `live_prev`，与 lagmark 的 `lm_prev` 对齐）；
  - `NOCOPY=0` 时也不再 emit 后立刻 `held.Close()`（`CopyResource` 是异步的，源纹理必须活到下一 drain）。
  ⇒ 消费端 D3D11 转换（SRV 读 WGC 帧 → R10 sink）不会再读到被 WGC 池复用覆盖的半新半旧纹理。
- 复现台首轮：
  - `pair_lag1_b6`: `[pair2] strict seq1=30 gap=0 fallback=0 miss=0 -> 100.00%`，`lat wgc_cap=57.2 real=87.7ms`
  - `pair_lag0`: `strict 100.00%`，`lat wgc_cap=57.5 real=89.4ms`
  （复现台 harness 窗口按固定 30fps 呈现，WGC 没有真机 120Hz DWM 重复交付，因此 lagmark 的 1 帧~33ms 延迟差在 bench 上量不出来；需真机视觉确认重影修复后切回 LAGMARK=0 拿回 −27ms。）

**8.24.1 复现台延迟指标校准（为什么早先 lag0/lag1 一样）**：
- 首次 8.24 跑 `pair_lag0` 与 `pair_lag1_b6` 的 `wgc_cap` 都是 57ms，且
  `run_meta` 里 `MGPU_HOST_BUFFERS=6` 被 bench `cons_base.bat` 的**无条件** `set MGPU_HOST_BUFFERS=12` 覆盖
  （已改 `if not defined`）。
- 在 `wgc_capture_win.cpp` 加 `[wgc] init: lagmark=… buffers=…` 与每 300 帧 `[wgc] normal/lagmark emit fid age`
  并在最新构建（含 WGC 帧生命周期修复）上重跑：
  - `pair_lag0`: init lagmark=0 → **wgc_cap 36.6ms / real_at_present 67.8ms**，strict 100%
  - `pair_lag1_b6`: init lagmark=1 → **wgc_cap 59.1ms / real_at_present 91.2ms**，strict 100%
  ⇒ 复现台已能量出 lagmark 的 ~22–33ms 延迟差（之前那轮两场景实测同一旧路径/旧 host 未区分）。
- 结论：复现台 `[pair2] strict` + `[lat]` 指标现在能同时覆盖配对质量与延迟；后续优化不依赖真机。

**8.24.2 复现台达标验证（2026-12-16 01:25）**：

| 场景 | strict 配对 | wgc_cap | real_at_present | 稳态 out | drainfail/pairmiss/starve | dev_rm |
|---|---|---|---|---|---|---|
| `pair_lag0_b6`（LAG0+bufs6, 20s） | 100.00% (seq1=30, gap/fallback/miss=0) | **24.9ms** | **56.6ms** | **120.0**（连续 18 窗） | 0/0/0 | 0 |
| `pair_lag1_b6`（LAG1+bufs6, 12s） | 100.00% | 58.6ms | 90.9ms | 120.0 | 0/0/0 | 0 |
| `auto_steady_30`（marker off 回归） | 100.00% | — | — | 120.0 | 0/0/0 | 0 |

- 复现台已能同时度量并区分：配对质量（`[pair2] strict`）、延迟（`[lat]`）；`LAGMARK=0` 相对 `=1` 省约 **33ms（一整帧）**，
  与 2077 真机实测一致（44 vs 74–78ms）。
- `WGC_LAGMARK=0` 的帧生命周期修复后 strict 仍 100%、稳态 120、无 drainfail/starve/dev_removed；
  `wgc marker decode` 在 marker-on 场景 ok=296 fail=4（启动阶段）。
- 下一步真机：`LAGMARK=0` 视觉确认重影是否消失（bench 无法看），并补 ESC 菜单验证。
