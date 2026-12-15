# tools/perf · 55 实测矩阵的可复现工具

`docs/rewrite/55_PERF_MATRIX_PLAN.md` 说"先跑 Phase 1 的 7 组矩阵"，但原文引用的
`/tmp/run_variant.sh`、`98f_perf_*.bat` 只在复现机 `/tmp`、`bench/` 下，**仓库里没有**
⇒ 换台机器就不可复现。这里把"矩阵定义 + 流程 + 汇总口径"落进仓库，`bench/` 下的
bat 仍由复现台提供（不复制，避免与出货脚本打架）。

## 1. 文件

| 文件 | 作用 |
|---|---|
| `matrix.tsv` | 10 组矩阵（含 08/09 fr_direct）：`tag / proto / pct / env / expect_lanes`（55 §3 的表格，唯一数据源） |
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
- 只保留 `out_per_s > 0` 的窗口（过滤菜单/加载帧），生产者还要 `skip_total == 0`
  （末窗常落在关消费者后的 skip 段）；
- 取最后 3 个稳态窗口的**中位数**；
- `acq` 在 `perf_consumer.csv` 里是**每窗计数**（`dacq`），`acq/s = acq / 窗口长度`；
- `MGPU_MV_SCALE_PCT` 是"内容分辨率占渲染的百分比"：4K 默认 auto=33%，"100%" 行必须显式
  `MGPU_MV_SCALE_PCT=100`；
- 带宽 = `(b_mv+b_dp+b_h) × pub/s`，`b_*` 取 `metrics:` 行中位数
  ——这是**槽大小**；实测线上三条协议都是整块拷贝（fr 258 words/tile、legacy 264、
  raw 4B/px），所以**压缩并没有减少跨卡字节**（见 55 §8.3）；
- lane 从 `[host] plan:` / `[rx] streams:` 解析；两处不一致会打 `LANE MISMATCH plan/rx`
  警告（55 §6：改协议先核对三行 `L` 值）；
- 再与 `matrix.tsv` 的 `expect_lanes` 比对：不符说明 **bat 内部 `set` 覆盖了 env**
  （复现台两个 bat 里常有 `FR_CODEC=d` 之类），汇总输出 `LANE MISMATCH expect=… got=…`。
  这条一定要看：否则"legacy 行"实际测的是 fr 路径，整张表都不可信。

## 5. Phase 2：埋点落地后的扩展

埋点按 55 §4 写 `logs/perf_stage.csv`，当前实现（55 §4.4）：

```
t_s,side,stage,us_per_frame
12,P,enc_mv,95        # 渲染卡：MV 段（legacy/fr=编码，raw=tex→buffer 拷贝，rs=0）
12,P,enc_dp,85
12,P,enc_tail,0
12,C,conv,1836        # 显示卡：按**批**（k 帧）计
12,C,dec_up2,4699
12,C,hud,1
12,C,pres_copy,0
12,C,pres_exec,15718
```

`summarize_matrix.py` 自动按 `(side, stage)` 取中位数：§5 表里的 `mv_seg/dp_seg`
与第三张"GPU 分段"表都来自它；没有该文件时输出 `-`。

## 7. Windows 复现台（`E:\mgpu_trackb_test`）直接跑

复现台的 bench 脚本会把 `MGPU_LOG_DIR` / `MGPU_FR_CODEC` 写死，`export` 压不过 `set`。
所以用 `tools/perf/win/` 里的**底座 bat**（改成 `if not defined`，外部 env 优先）+
Windows 驱动脚本；已镜像到 `E:\mgpu_trackb_test\bench\perf\`：

| 文件 | 作用 |
|---|---|
| `win/prod_base.bat` | 渲染卡：`_fr_harness_run.bat` 的底座版（`MGPU_LOG_DIR`/`FR_CODEC`/`TRANSPORT` 可外部覆盖） |
| `win/cons_base.bat` | 显示卡：`98f_raw.bat` 的底座版（去掉 `TRANSPORT_MODE=raw`，`LOG` 跟随 `MGPU_LOG_DIR`） |
| `win/run_matrix_win.py` | 10 组矩阵驱动：每项独立 `logs\matrix\<tag>\`、先优雅关消费者、打印实际 `[host] plan` 并对比期望 lane |

```bat
cd /d E:\mgpu_trackb_test
python bench\perf\run_matrix_win.py --duration 44 --warmup 4
:: 或单项： --only 05_raw_100
```

- **44 s** 而不是 40 s：消费者 10 s 窗口在第 40 s 边界常常差一点，44 s 才能稳定拿到
  `10/20/30/40` 四个窗，丢前 10 s 后正好 3 个；
- 消费者用 `taskkill`（不加 `/F`）优雅关，12 s 不退才 `/F`，`run_meta.txt` 会写 `forced=1`；
- 产物直接落在 `logs\matrix\<tag>\`（`perf_*.csv`、`xess_mfg_producer.log`、
  `harness_consumer.log`、`run_meta.txt`），汇总命令见 `run_matrix_win.py` 结尾输出；
- 跑前确认 `Cyberpunk2077.exe` **没在运行**（脚本会检查并拒绝），部署产物 md5 应为
  `xess_mfg_producer.dll=80c6fdac…`、`mgpu_vrr_host.exe=884773df…`。

## 6. 注意

- 消费者**先**关（脚本用 `taskkill` 不加 `/F`，等于 WM_CLOSE；5s 不退才 `/F`），
  这样 teardown/fence 清理才会执行（55 §6）；
- 每项开始会 `rm -rf` 该 run 目录，避免上一轮 CSV 追加污染；
- 矩阵里 `raw` 与 `MGPU_FR_CODEC` 不要同时设：计划规范化会把非 codec 流的
  impl 归零（54 §15.2），混着测等于测错位路径。

## 8. 2077 真机实验（4K DLAA / 100% MV+Depth / UI sparse / 重场景 / 自动档）

- 详细步骤与判据：`docs/rewrite/56_ROUND_SUMMARY_2026-12-15_AND_2077_PLAN.md` §4。
- 底座脚本：`tools/perf/win/prod_2077.bat`（游戏进程 env）、`tools/perf/win/cons_2077.bat`（`mgpu_vrr_host.exe` 消费端）；
  两个脚本也会出现在 `E:\mgpu_trackb_test\` 根目录。
- 一键流程：`02_deploy.bat` 部署 → `prod_2077.bat` 启动 2077（4K DLAA、FG ON、重场景存档）→ `cons_2077.bat` 启动消费端 →
  日志/CSV 落在 `E:\mgpu_trackb_test\logs\game2077\`。
- 关键判据：`[perf]` 的 `out≈k×in`、`starve=0`、`pairmiss=0`、`drainfail=0`、0 设备移除；`[fr] coded mv/depth/ui` 与
  lane `5/5/5` 一致；UI 无明显接缝/拖影。
