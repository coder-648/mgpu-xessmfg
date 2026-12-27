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
| `win/run_scenarios_win.py` | 变帧率/重负载/自动 k 场景（§9）：每项独立 `logs\\scenarios\\<tag>\\`，跑完打印 out/k分布/换档次数/mk_ready/drainfail |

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


## 9. 复现台补强：变帧率 / 重负载 / 自动 k 场景（2026-12-15）

2077 真机（4K 重场景）暴露了两个复现台原来没有覆盖的因素：
1) **原生帧率波动**（约 25–70fps：重载 ~29fps、轻载瞬间 >40fps，生产端限帧器压帧）；
2) **自动档 k（`MGPU_HOST_FG_K=0`）** 在限帧器回压时 `k_from_measure` 报 `gated`（wait_p50>1.5ms）
   → `mk.ready=false` → 回落 FSM `co.k`(=3) → k 4↔3 反复切换（out 108 而不是 116–120）。

为此 `tools/fm_fakefg_win.cpp` 新增（CLI 参数，也可用同名 env 供矩阵只传 env）：

| 开关 | env | 作用 |
|---|---|---|
| `--hz N` | `HARNESS_HZ` | 固定原生帧率（原有 `--hz`；默认 60） |
| `--hz-script "hz:ms,hz:ms,..."` | `HARNESS_HZ_SCRIPT` | 循环分段原生帧率，如 `40:3000,30:4000`；设置后覆盖 `--hz` |
| `--hz-rand "lo:hi:seg_ms"` | `HARNESS_HZ_RAND` | 剧烈随机波动输入：每 seg_ms 在 [lo,hi] 均匀取新目标帧率（如 `20:60:500`），确定性种子；与 script 互斥（script 优先） |
| `--hz-jitter PCT` | `HARNESS_HZ_JITTER` | 每帧周期 ±比例抖动（0.12=±12%，确定性种子；可与 script/rand 叠加） |
| `--w N --h N` | `HARNESS_W` / `HARNESS_H`（`prod_base.bat` 透传） | 改 harness 窗口/合成纹理分辨率；配合 `MGPU_HARNESS_NODATA=1` 降低生产端每帧开销（4K+FR 数据集约 44fps 上限） |

### P0 埋点（docs/rewrite/65 §5.2；默认全关，`=1` 落 `MGPU_LOG_DIR`）

| env | 产物 | 用途 |
|---|---|---|
| `MGPU_PACING_TRACE=1` | `pacing_trace.csv` | consumer 每批 trace（k_req/k_applied、in/ema、exec_ms(seq)、present/fs 翻转差分、计数增量） |
| `MGPU_EVENT_TRACE=1` | `events_consumer.csv` | `k_sel_decision/k_apply_request/k_apply_effective/k_display_first/...`（QPC µs） |
| `MGPU_LIM_TRACE=1` | `lim_trace.csv` + `events_producer.csv` | producer 每帧限帧器 trace（tick/next/allow/wait/resets/work）与 tick/dlk/pace 变化事件 |
| `--seed N` | `HARNESS_HZ_SEED` | 抖动 PRNG 种子 |
| `--gpu-copies N` | `HARNESS_GPU_LOAD_COPIES` | 每帧额外 N 次 4K 整帧 `CopyResource`（模拟游戏 render 占渲染卡） |
| `--work-frac F` | `HARNESS_WORK_FRAC` | 每帧在 producer present 前 pad 到 `F×(1000/hz_cur)` ms（模拟游戏 render 耗时；场景默认 0.9，2077 真机 work≈帧周期） |
| `--work-ms N` | `HARNESS_WORK_MS` | 固定把每帧 work pad 到 N ms（`--work-frac` 优先） |

场景脚本 `win/run_scenarios_win.py`（镜像 `bench\perf\run_scenarios_win.py`）：

```bat
cd /d E:\mgpu_trackb_test
python bench\perf\run_scenarios_win.py --dry-run
python bench\perf\run_scenarios_win.py --duration 44
:: 单项： --only auto_steady_30,auto_fluc_30_40
```

| 场景 | 输入条件 | 目的 |
|---|---|---|
| `auto_steady_30` | 30fps 稳态，自动档 | k=4/out≈120；复现 1:1 取 WGC 的 `drainfail` |
| `auto_steady_40` | 40fps 稳态，自动档 | 期望 k=3（3×40=120）或 k=4 被限回 30 |
| `auto_steady_60` | 60fps 稳态，自动档 | 基线 k=2/out≈120 |
| `auto_fluc_30_40` | `40:6000,30:4000`（10s 周期；warmup 4s 落在 40fps 段，让 MEASURE 取到 w≈22.5ms），自动档 | 复现 2077 的 k 4↔3 振荡 |
| `auto_fluc_heavy` | `45:2000,32:3000,26:2000,38:2000` + 12% 抖动 + 8×4K copies | 重负载综合场景 |
| `auto_light_burst` | `30:3000,70:1500`，自动档 | 轻载突发 → 限帧器回压 → mk gated |
| `fixed4_fluc_30_40` | 同上波动，固定 k=4 | 对照：应恒 k=4、out≈120 |
| `fixed4_steady_30` | 30fps 稳态，固定 k=4 | 对照：隔离 1:1 取帧 drainfail |

每个 run 目录（`logs\scenarios\<tag>\`）同矩阵产物，另在 stdout 打印：
`perf out_mean/med`、`drainfail/10s`、`rate: in_mean/out_decl_mean + 各 k 占比与 out`、
`fsm mk_ready=1 比例`、`ctl transitions`、`dev_removed`。



**首轮验证（2026-12-15，Windows 复现台，30s/项）：**
- `auto_steady_30`（修复前跑的一版，`work_frac` 未开）：30fps 稳态自动档得到 k=4、out=119.4，
  但 **`drainfail/10s=246`（≈24/s）**，与 2077 真机 `drainfail≈239` 量级一致；
  说明 1:1 取 WGC 颜色帧（k=4 @ 30fps）是 drainfail 复现条件（旧矩阵 60fps×k2 时 drainfail=0）。
- `auto_fluc_30_40`（`work_frac=0.9` + 1ms 定时器）：MEASURE 在 40fps 段取到 `w_med=22.5ms`
  → `k_target=3`；随后 24s 内 **`ctl transitions=4`、k3 占 68%（out≈112.9）、k4 占 32%（out≈123.1）**，
  成功复现 2077 的自动 k 3↔4 振荡（out 均值 117.3 而非 120）。
  说明必须同时具备：①变帧率 40↔30fps；②work≈0.9×帧周期（不是旧的 3ms）让 MEASURE 定到 k_target=3；
  ③1ms 定时器（`timeBeginPeriod(1)`）让 40fps 真的跑到 40fps。
- 注意：若把 `warmup` 改成落在 30fps 段，MEASURE 会得到 `w≈30ms→k_target=4`，不会触发振荡；
  真机里同样是「开局那一刻的 w 决定 k_target，再由 cap 迟滞保持」。

**自动 k 修复（2026-12-15）与回归：**
- `k_planner.h`：`KStepIn` 新增 `k_max`（auto_band 的真正上限=库容量 4）；auto_band 不再用
  `k_target`(=FSM co.k=3) 截断 `ceil(C/fin)`。
- `host_pacing_win.cpp`：`mk` 未就绪（限帧器正常回压导致 `gated`）时沿用**上次有效 `mk.k`**
  （无则保持当前 `fg_k`），不再回落到 `co.k`；并把 `pin.k_max=4` 传入规划器。
- 单测 `mgpu_k_planner_tests`：49 pass / 0 fail（新增 auto_band 回归：kt=3/k_max=4/fin=30 → k=4）。
- 复现台回归（30s/项，`work_frac=0.9`）：

| 场景 | 修复前 | 修复后 |
|---|---|---|
| `auto_fluc_30_40` | out=117.3，k3 68%(112.9)/k4 32%(123.1)，ctl transitions=4 | **out=120.0，k4 96%(120.4)/k3 4%，transitions=1** |
| `auto_steady_30` | out=119.4 k4 100% drainfail/10s=246 | out=119.4 k4 100% drainfail/10s=281（不变） |
| `auto_steady_40` | k4 100%(in=30) out=119.9 | **k3 100%(in=39.9) out=119.6**，transitions=0 |
| `auto_light_burst` | out=119.7 k4 100% | out=119.8 k4 100%，transitions=0 |
| `auto_fluc_heavy` | — | out=116.1 k4 100%（in 均值 29.2，4×in≈116.7），transitions=0 |
| `fixed4_fluc_30_40` | out≈118.6 k4 100% | out=118.8 k4 100%，drainfail=0 |

**drainfail 修复（2026-12-15，复现台复现并修复）：**
- 复现：`auto_steady_30`（k=4@30fps）`drainfail/10s=246~281`、`dr≈5.1ms`；新增
  `MGPU_DRAIN_TRACE=1`（`[dtr]` 顺序日志）显示：**时间戳配对的 dup 分支**（`frame_key <= pair_last_seq`）
  先 `drain_game()` 拿到新颜色然后 `Sleep(1)+Skip`，下一迭代主路径又 `drain_game()` → 此时已无新颜色，
  3×`Sleep(1)` 重试后 `drainfail++`（每批白耗 ~3–5ms，`idle` 被挤到 16ms）。
- 修复：`HostCtx` 新增 `col_pre_drained`；重复守卫 / dup 分支 `drain_game()` 成功即置位；
  主路径 `had_col = pre_drained_col || h.col_pre_drained` 直接消费并清除，不再重复 drain。
- 回归（24s/项）：`auto_steady_30` **drainfail 255→0、dr 5.1→0.00ms、idle 16→22.9ms**、out=119.3 k4 100%；
  `auto_steady_40` drainfail=0、out=121.3、k4 91%（mk_ready=1 仅 5%，fix 生效保持 k4）；
  `auto_fluc_30_40` **out=120.0、drainfail=0**、k4 95%/k3 5%、transitions=1；
  `auto_fluc_heavy` **out=116.5、drainfail=0**、k4 100%、transitions=0；
  `auto_light_burst` out=119.9、drainfail=0、k4 100%。全部 pairmiss=0、starve=0、0 设备移除。

**输出指标口径修正 + OwnPresenter k 修复（2026-12-15，RTSS 对照发现）：**
- 现象：`auto_steady_30`（自动档）日志 `out_decl=120 / flip=120Hz`，但 RTSS 一直 **60Hz**、GPU 占用像 30×2。
- 根因 1：`MGPU_PRESENT_OWNER=ours` 下 OwnPresenter 的 `k` 在 `own_presenter_create` 时定死；自动档
  创建时 `h.fg_k` 还是占位值 1，旧代码回退成 **k=2**（`[own] live: k=2 interp=1`），随后
  `measure->k: k=4 ... ok=0/0 SET_FAILED`（h.fg.set_interp 在 own 模式不生效）。
- 根因 2：`out_decl = in×k` 是名义值；`out_meas` 旧口径是 1/批间隔（k=4 时 30）。真正的上屏帧率 =
  DXGI `ΔPresentCount/Δt`（= `flip_hz/rpp`：旧日志 `flip=120Hz rpp=2.00` 实为 **60fps**）。
- 修复：
  1) `host_init_win.cpp`：own presenter 创建 k 优先取 `MGPU_PRESENT_OWNER_K`（默认 4）；own 模式
     把 host k 锁成同一值（`k_auto=false` + `ctl.set_fixed(own_k)` + 日志 `auto-k locked to own k=4`）；
     band/fsr/cap-AIMD/k-budget 等 k 控制器在 own 模式下禁用改 k；
  2) `host_window_win.cpp`：`out_meas` 改为 `ΔPresentCount/Δt`（无 stats 时回退 `flip/rpp`/批率）；
     `[perf] 10s out=` 改用实测上屏帧率，名义值另打 `decl=`；CSV 追加 `out_decl_per_s` 列；
     scenario 汇总打 `out_real_mean` / `out_decl_mean` 并在 decl/real<0.85 时打 `[MISMATCH]`。
- 复测（`auto_steady_30` 40s）：`[own] live: k=4 interp=3`、`flip=120Hz rpp=1.00`、
  `out_real` 稳态窗口 **120.0**（首窗含启动 102，3 窗均值 114/中位 120）、`out_decl=120`、
  `drainfail=0`、`pres_exec` 21.8ms/批（原 k=2 时 12.4ms，GPU 负载现在才是真正的 30×4 档）。

**OwnPresenter 动态 k + 波动输入场景（2026-12-15）：**
- `own_presenter_win.cpp`：`outs` 按容量分配（`capInterp` 至少 3 张 ⇒ 支持 k≤4，按库回写
  `maxInterpolatedFrames` 夹紧）；新增 `own_presenter_set_k(p,k)`（只改下次 Execute/present 的
  插值张数，不重建 context/资源）；`kExec[parity]` 记录本批 Execute 的 k，present 按同 parity 取；
  `stage_record_own` 每批 Execute 前调 `own_presenter_set_k(own, h.fg_k)`（`fg_k<=1` 传 2）。
- `host_init_win.cpp`：own 模式自动档保留 `k_auto`（init k=2，MEASURE 后动态 set_k）；固定档用
  `OWNP_K`/`FG_K`；恢复 band/fsr/capAIMD/k-budget 对 `h.fg_k` 的调节（会随批下发 set_k）。
- 新增波动输入场景：`auto_fluc_30_60`（60↔30fps）、`auto_fluc_30_40_jit`（40↔30fps ±15% 抖动）；
  汇总行新增 `own set_k=N`。
- 验证（24s/项）：`auto_steady_30` → `set_k 2->4` 一次、`flip=120Hz rpp=1.00`、稳态 `out_real=120.0`、
  `drainfail=0`；`auto_fluc_30_40` → `set_k 2->3`（40fps 段）→ `set_k 3->4`（30fps 段）、
  `ctl transitions=1 / own set_k=2`、稳态 `out_real=120`；`auto_steady_40` → k3 100%(in=39.9)、
  `set_k 2->3`、稳态 out_real 119.5；`auto_fluc_30_40_jit` → k4 100%、`set_k 2->4`、稳态 120、drainfail=0。

**marker 精准配对检查（2026-12-15）：**
- 真机第二跑 `[wgc] marker decode ok=0 fail=2100`、`prod_2077 MGPU_MARKER=0` / `cons_2077 MARKER_READ=0,LAGMARK=0`
  → `[pair]` 的 100% 实际来自**时间戳启发式回退**，可能造成运动/遮挡处颜色↔MV 错配（边缘/拖影伪影候选源）。
- 已把 `prod_2077.bat` 默认 `MGPU_MARKER=1`、`cons_2077.bat` 默认 `MGPU_MARKER_READ=1` / `MGPU_WGC_LAGMARK=1`；
  复现台新增 `auto_steady_30_marker`、`auto_fluc_30_40_marker` 两个 marker-on 场景（其余同基线），
  summary 打 `wgc marker decode: ok/fail`，marker on 但 `ok==0` 会打 `[MARKER DECODE FAIL]`。
- 注意方案文档里的旧结论（keep2x 优于 port model）已被后续实验推翻：多帧 3x/4x 用
  **100% MV/Depth + ported model 15→16** 画质最好，`MGPU_MFG_PORT=1` 保持开启；`MFG.md` §7.4 已加更正说明。

构建假 FG 进程（改了 `fm_fakefg_win.cpp` 后必须先重编）：
`E:\mgpu_trackb_test\bench\build_harness.bat`（从 `src\tools\fm_fakefg_win.cpp` → `bench\fr_harness.exe`）。
