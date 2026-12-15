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
