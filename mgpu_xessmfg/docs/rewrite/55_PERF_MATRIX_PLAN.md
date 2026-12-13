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

| # | 协议 | 比例 | 环境变量（消费者 bat 里） | 预期 |
|---|---|---|---|---|
| 1 | legacy | 100% | 默认 | 编码 CPU 高、带宽中 |
| 2 | legacy | 50% | `MGPU_MV_SCALE_PCT=50` | 带宽↓、编码↓ |
| 3 | fr | 100% | `MGPU_FR_CODEC=1` | 编码↓、解码↑ |
| 4 | fr | 50% | `MGPU_FR_CODEC=1 MGPU_MV_SCALE_PCT=50` | 同上更强 |
| 5 | raw | 100% | `MGPU_TRANSPORT_MODE=raw` | 编码=0、带宽↑ |
| 6 | raw | 50% | `MGPU_TRANSPORT_MODE=raw MGPU_MV_SCALE_PCT=50` | 带宽↓↓ |
| 7 | rs | 50% | `MGPU_TRANSPORT_MODE=resample MGPU_MV_SCALE_PCT=50` | 降级对照 |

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
| `tools/perf/summarize_matrix.py` | §5 两张表 + CSV；丢前 10s、out>0、后 3 窗中位数、带宽、L 值对齐 | **单测 8/8 通过** |
| `tools/perf/test_summarize_matrix.py` | 合成 CSV/日志锁口径 | `python3 tools/perf/test_summarize_matrix.py` |
| `tools/perf/README.md` | 用法 / 目录约定 / Phase 2 `perf_stage.csv` 列格式 | — |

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

### 7.3 仍未完成（需要复现台）

- **Phase 1 实测数据**：本机是 Linux，跑不了 `fr_harness.exe`/`mgpu_vrr_host.exe`；
  §5 的两张表目前是空的，等复现台执行 §3 命令后由汇总器生成。
- **Phase 2 埋点**（§4）：GPU 时间戳（编码/DMA/解码/present）与 `tx_bytes` 尚未写，
  汇总器已预留 `perf_stage.csv` 读取路径（列格式见 `tools/perf/README.md` §5）。

### 7.4 下一步（复现台一次性执行）

```bash
cd mgpu_xessmfg
bash tools/perf/run_matrix.sh                 # 约 7 × (3+40+5)s
python3 tools/perf/summarize_matrix.py logs/matrix \
        --csv logs/matrix/matrix.csv --md logs/matrix/matrix.md
# 看 §5 判据：raw enc=0 / dma 占比；fr enc↓dec↑；wait_slot/fence_wait 变大 = 反压
```

