# tools/perf · 55 实测矩阵的可复现工具

`docs/rewrite/55_PERF_MATRIX_PLAN.md` 说"先跑 Phase 1 的 7 组矩阵"，但原文引用的
`/tmp/run_variant.sh`、`98f_perf_*.bat` 只在复现机 `/tmp`、`bench/` 下，**仓库里没有**
⇒ 换台机器就不可复现。这里把"矩阵定义 + 流程 + 汇总口径"落进仓库，`bench/` 下的
bat 仍由复现台提供（不复制，避免与出货脚本打架）。

## 1. 文件

| 文件 | 作用 |
|---|---|
| `matrix.tsv` | 7 组矩阵：`tag / proto / pct / env / expect_lanes`（55 §3 的表格，唯一数据源） |
| `run_matrix.sh` | 按矩阵逐项启动 harness+consumer、计时、优雅关闭、按 run 分目录收日志 |
| `summarize_matrix.py` | 把每个 run 目录汇总成 55 §5 的两张表 + CSV（Phase 2 有埋点就自动填） |
| `test_summarize_matrix.py` | 纯 Python 单测（Linux 可跑；合成 CSV 验证口径） |

## 2. 前提（复现台）

- Windows + git-bash，`bin\fr_harness.exe`、`bin\mgpu_vrr_host.exe` 已部署；
- `bench\98_harness_consumer.bat`（消费者）与 `bench\_fr_harness_run.bat`（渲染卡假 FG）；
- 两个 bat **内部不要硬设** `MGPU_LOG_DIR`（否则按 run 分目录失效），也**不要硬设**
  `MGPU_FR_CODEC` / `MGPU_TRANSPORT_MODE` / `MGPU_MV_SCALE_PCT`（会静默覆盖矩阵 env，
  汇总器靠 `LANE MISMATCH` 抓，但最好事前就改）。
- 3840×2160 输出、k=2。

## 3. Phase 1：跑矩阵

```bash
cd mgpu_xessmfg
bash tools/perf/run_matrix.sh --dry-run        # 先看命令（Linux 上也安全）
bash tools/perf/run_matrix.sh                  # 7 项 × 40s；每项前清目录
bash tools/perf/run_matrix.sh --only 05_raw_100
python3 tools/perf/summarize_matrix.py logs/matrix \
        --csv logs/matrix/matrix.csv --md logs/matrix/matrix.md
```

每项产物（`logs/matrix/<tag>/`）：

```
run_meta.txt               proto/pct/env/duration_s
perf_producer.csv          生产者 10s 窗口（pub、work_p50/p95、wait_p50…）
perf_consumer.csv          消费者 10s 窗口（out、present/prep/submit、starve…）
xess_mfg_producer.log      metrics: 行 + [tx] applied plan / PLAN=
harness_consumer.log       [host] plan: / [rx] streams: / [fr-job]（stdout）
harness_producer_console.log
```

## 4. 汇总口径（与 55 §3 一致，脚本已实现）

- 丢弃 `t_s <= 10` 的窗口（换档/建槽）；
- 只保留 `out_per_s > 0` 的窗口（过滤菜单/加载帧）；
- 取最后 3 个稳态窗口的**中位数**；
- 带宽 = `(b_mv+b_dp+b_h) × pub/s`，`b_*` 取 `metrics:` 行中位数
  ——这是**布局字节**（槽大小），fr 实际传压缩 tile，所以是上界；
- lane 从 `[host] plan:` / `[rx] streams:` 解析；两处不一致会打 `LANE MISMATCH plan/rx`
  警告（55 §6：改协议先核对三行 `L` 值）；
- 再与 `matrix.tsv` 的 `expect_lanes` 比对：不符说明 **bat 内部 `set` 覆盖了 env**
  （复现台两个 bat 里常有 `FR_CODEC=d` 之类），汇总输出 `LANE MISMATCH expect=… got=…`。
  这条一定要看：否则"legacy 行"实际测的是 fr 路径，整张表都不可信。

## 5. Phase 2：埋点落地后的扩展

埋点按 55 §4 写 `logs/perf_stage.csv`，建议列：

```
t_s,side,proto,stage,us_per_frame
12.0,P,fr,enc_mv,412
12.0,P,fr,dma,1180
12.0,C,fr,dec_mv,360
```

`summarize_matrix.py` 自动按 `(side, stage)` 取中位数填进 §5 表的
`enc_mv/enc_dp/enc_h/dma/wait_slot` 与 `dec_mv/dec_dp/dec_patch/present_gpu/fence_wait`；
没有该文件时这些列输出 `-`（Phase 1 的正常形态）。

## 6. 注意

- 消费者**先**关（脚本用 `taskkill` 不加 `/F`，等于 WM_CLOSE；5s 不退才 `/F`），
  这样 teardown/fence 清理才会执行（55 §6）；
- 每项开始会 `rm -rf` 该 run 目录，避免上一轮 CSV 追加污染；
- 矩阵里 `raw` 与 `MGPU_FR_CODEC` 不要同时设：计划规范化会把非 codec 流的
  impl 归零（54 §15.2），混着测等于测错位路径。
