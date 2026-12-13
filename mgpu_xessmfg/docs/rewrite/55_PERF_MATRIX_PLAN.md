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

### 4.3 带宽

`bytes(b_mv b_dp b_h)` 已有（每帧布局字节）。带宽 = `(b_mv+b_dp+b_h) × pub/s`；
注意 raw/fr 的**实际传输字节**不同（raw=buffer 全帧、fr=压缩后 tile、legacy=压缩码流），
Phase 2 同时在 `[tx]` 里补一个 `tx_bytes` 计数（按 protocol 累加 `need`/`pc.bytes`）。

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

- **Phase 1 实测数据已完成**：见 §8（8 项、0 设备移除、lane 全对齐）。
- **Phase 2 埋点**（§4）：GPU 时间戳（编码/DMA/解码/present）与 `tx_bytes` 尚未写，
  汇总器已预留 `perf_stage.csv` 读取路径（列格式见 `tools/perf/README.md` §5）。
- **rs 的假 `fail_enc`**（§8.1-5）：计数器 bug，需改 `xm_tx_texture_win.cpp` 的
  resample 分支后重编/重部署再复测。

### 7.4 下一步

1. **Phase 2 埋点**：按 §4 加 GPU 时间戳（`xm_present_streams_win.cpp` 编码/DMA、
   `xm_consumer_transport_win.cpp` 按 lane 解码 + presenter），统一写 `perf_stage.csv`，
   再用 `summarize_matrix.py` 复跑（表里 `enc_*/dec_*/dma` 会自动填）。
2. **修 rs 假失败**：`xm_tx_texture_win.cpp` 的 resample 分支（见 §8.1-5），重编部署后
   复跑 07 一项，确认 `fail_rows=0`。
3. 需要新增对照时只改 `matrix.tsv` + `run_matrix_win.py` 的 `CASES`（两处保持一致）。

```bash
# 复现台（已实测过一次）
cd /d E:\mgpu_trackb_test
python bench\perf\run_matrix_win.py --duration 44 --warmup 4
# 汇总（WSL 也能读 /mnt/e）
python3 tools/perf/summarize_matrix.py logs/matrix --csv logs/matrix/matrix.csv
```

## 8. Phase 1 实测结果（2026-12-14，复现台）

条件：`E:\mgpu_trackb_test`，`fr_harness` + `mgpu_vrr_host`，3840×2160、k=2、
每项 44 s（10 s 建槽 + 3 个稳态窗）、丢前 10 s 取中位数；
部署 `xess_mfg_producer.dll md5=80c6fdac…`、`mgpu_vrr_host.exe md5=884773df…`。
8/8 run 优雅收尾（`forced=0`）、`DEVICE REMOVED=0`、实际 lane 与 `expect_lanes` 全一致。

| # | proto | pct | lanes | out/s | pub/s | wait_p50 | work_p50 | work_p95 | BW GB/s | acq/pub | drainfail/10s |
|---|---|---|---|---|---|---|---|---|---|---|---|
| 1 | legacy | auto(33%) | L1/L1/L4 | **112.8** | 60.0 | 12.5ms | 3057 | 19552 | 0.96 | 0.92 | 15 |
| 2 | legacy | 100% | L1/L1/L4 | 77.6 | 58.8 | 14.6ms | 1597 | 3823 | **4.52** | 0.66 | 27 |
| 3 | legacy | 50% | L1/L1/L4 | 103.7 | 60.0 | 14.8ms | 1917 | 4808 | 1.53 | 0.87 | 3 |
| 4 | fr | 100% | L2/L2/L4 | 72.2 | **55.7** | 14.9ms | 1545 | 3092 | 4.28 | 0.68 | 39 |
| 5 | fr | 50% | L2/L2/L4 | 98.2 | 60.0 | 13.0ms | 3459 | 7236 | 1.53 | 0.83 | **0** |
| 6 | raw | 100% | L4/L4/L4 | 73.9 | 58.2 | 15.2ms | **1416** | 6789 | 4.35 | 0.67 | 58 |
| 7 | raw | 50% | L4/L4/L4 | 100.1 | 60.0 | 15.3ms | 1372 | 12520 | 1.50 | 0.83 | 6 |
| 8 | rs | 50% | L3/L3/L3 | 104.7 | 60.0 | 13.7ms | 2031 | 16963 | 4.49* | 0.85 | 25 |

消费者侧（`perf_consumer.csv`）：present 9.2–10.7 ms、prep 0.15–0.71 ms、submit 0.59–0.70 ms；
生产者 `rec_avg`：auto 148 µs、legacy100 146 µs、fr100 **250 µs**、raw100 113 µs、rs 108 µs。

`*` **rs 的 4.49 GB/s 不可直接比**：那是**槽尺寸**（4K R16G16F×2 + H），实际内容只有
1920×1080（`sw/sh`），真实带宽约 1.5 GB/s；legacy/fr/raw 的 BW 也同理是"布局字节上界"，
fr 实际传输的更少。

### 8.1 读法

1. **auto(33%) 才是出厂口径**：out 112.8/s、带宽 0.96 GB/s。矩阵里叫"100%"的行必须显式
   `MGPU_MV_SCALE_PCT=100`，否则测的是 auto（本轮第一次跑就踩了这个坑，见 §8.2）。
2. **100% 全线把瓶颈推到显示卡**：三协议 `acq/pub` 都掉到 0.66–0.68、`drainfail` 27–58/10s、
   out 72–78/s；渲染卡 pub 仍 ~58–60/s、`wait_p50`≈15 ms（credit 反压）。说明此时
   **跨卡拷贝/抓取**是瓶颈，不是编码：raw（无编码）与 legacy 的 out 几乎一样。
3. **fr 100% 是唯一把渲染侧拖下来的**：`pub` 55.7/s（legacy 58.8）、`rec_avg` 250 µs、
   out 72.2/s 最低；但 `work_p95` 3092 比 legacy 3823 低。→ 编码省的是 GPU work，
   花的是渲染卡 CPU 记录时间；fr 50% 则 `drainfail=0`、out 98.2/s，是"编码换带宽"最划算的点。
4. **raw 100%**：`fail=0`（无编码），prep 从 0.15 ms 升到 0.71 ms（消费者把 raw buffer
   拷回纹理），out 73.9/s ≈ legacy 100%，即 **省下的编码没有换来帧率**，因为瓶颈在搬运。
5. **rs 50% 的 `enc=5106` 是计数器 bug，不是数据坏了**：`texture_mv_raw()` 对 resample
   返回 true（`!proto_is_codec`），于是每帧调用 `copy_one()`；但 `copy_one()` 里
   `proto_is_raw()` 拒绝 resample（`xm_tx_texture_win.cpp:24`）→ 每帧 2 次假失败。
   数据实际由 rsp 路径正常发布（`diag3 nonzero=4096`、out 104.7/s）。修复方向：resample
   不进 raw-buffer 分支，或 `copy_one` 接受 resample；改完需重编/重部署再复测。
6. **所有配置 `wait_p50` 都≈13–15 ms** ⇒ 全程是 credit/节流反压，不是计算；协议对比看
   `out` 与 `acq/pub`，不要拿 `work_p50` 单独下结论。

### 8.2 本轮踩到/修掉的坑

- `MGPU_MV_SCALE_PCT` 是"内容分辨率占渲染百分比"，4K 默认 auto=33%；第一版矩阵把
  "默认"当 100% 跑，导致 50% 行反而比 100% 行大（8.3 MB vs 3.8 MB）。
- `acq` 在 `perf_consumer.csv` 里是**每窗计数**（`dacq`），不是累计值；按累计差分算会得到
  `acq/pub=0.00`。汇总器已按"计数/窗口长度"修正（单测锁定）。
- 生产者末窗常落在"关消费者→skip"的卸载段（`skip_total>0`），已从稳态窗口剔除；
  `nocon=1` 那一帧的一次性 `enc` 也不再算失败。
