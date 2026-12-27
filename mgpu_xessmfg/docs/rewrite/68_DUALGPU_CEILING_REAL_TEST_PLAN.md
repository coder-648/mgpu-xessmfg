# 68 双卡自适应帧上限（CeilingSelector）真机测试准备与步骤

> 前置阅读：`66`（设计与 V1–V17 实验）、`67`（阶段总结与配置表）。
> 目标：在真机 PBZ（UE5）上验证 CeilingSelector 的**正确性（不盲升/不振荡/失败可撤销）**
> 与**标定参数**（prewarm、γ、slip 阈值、verify_tol），并确认"高原始帧低 k + 无缝"。

## 1. 一次性准备（部署检查）
1. 构建：`E:\mgpu_trackb_test\01_build.bat`（或至少 `mgpu_vrr_host` / `mgpu_producer` / `mgpu_fakerfg`），
   确认 `build\Release\` 下三个产物是最新。
2. 部署到 `bin\`：`mgpu_vrr_host.exe`、`fakerFG.dll`、`xess_mfg_producer.dll`。
3. 部署到游戏目录 `F:\steam\steamapps\common\PBZ\platform\steam`：
   `fakerFG.dll → dxgi.dll / nvngx_dlssg.dll / fakerFG.dll` + `xess_mfg_producer.dll`
   （`redeploy_pbz.bat`，会备份旧文件到 `.mgpu_pbz_bak_<ts>`；本轮已备份到 `.mgpu_pbz_bak_ceilprep` 并更新）。
4. 游戏内设置：DLSS 超分辨率 ON、DLSS 帧生成 ON；进到游戏画面（站街/可操作），保持**前台**。
5. 真机启动脚本：`E:\mgpu_trackb_test\run_pbz_ceiling.bat [秒数] [profile]`
   - 自动建日志目录 `logs\gamepbz_ceil_<profile>_<ts>\`，写 `env_ceil.txt`，启动 `focus_pbz.ps1` 保持前台，
     设 `MGPU_HOST_SECS` 后调用 `cons_pbz.bat`（cons_pbz 的默认环境不变，只额外加 ceiling + trace 变量）。
   - 四个 profile：`default`（ceiling+evidence）、`baseline`（关 ceiling，对照）、
     `margin`（γ 余量兜底主动升档）、`off`（关主动升档，只保留 under/starved 升档）。

## 2. 测试矩阵（建议顺序；每项 2–3 分钟，先短后长）
| # | 命令 | 目的 |
|---|---|---|
| T0 | `run_pbz_ceiling.bat 150 baseline` | 关 ceiling 基线：`exec(k)` 分布 / out / flip 计数器；确认无 k_ceil 事件 |
| T1 | `run_pbz_ceiling.bat 180 default` | 默认策略：k 轨迹、trigger 分布、slip、prewarm 时长、是否振荡 |
| T2 | `run_pbz_ceiling.bat 180 off` | 关主动升档对照：低 k 下 slip/out 掉是否会出现、何时升档 |
| T3 | `run_pbz_ceiling.bat 180 margin` | γ=3% 余量兜底对照（看是否比 T1 更保守/误升） |
| T4 | 场景交互（任意 profile）：进出**暂停菜单/地图**、快速转视角/加载 | 1X 生命周期冻结/恢复、layoutReset/暖机重启、切场景有无残影/振荡 |
| T5 | 长跑 `run_pbz_ceiling.bat 600 default` | 稳定性：trigger 频率、blocked 次数、flip 计数器 |

若 T1 出现 4K k5↔k6 摆动：用 `k_ceil_request` 的 `trigger` 区分是 `slip` 还是 `margin`；
对应调 `MGPU_K_CEIL_PROACTIVE=off` 或 `MGPU_K_CEIL_GAMMA`（0.05/0.08）后再跑。

## 3. 观察点（日志与判据）
日志文件（都在 `logs\gamepbz_ceil_*\`）：`gamepbz_consumer.log`、`pacing_trace.csv`、
`events_consumer.csv`、`lim_trace.csv`、`flip_trace.csv`、`host_metrics.jsonl`。

1. **prewarm**：`gamepbz_consumer.log` 里 `[own] prewarm done after X s (reason=steady|max), N batches, exec_n=M`；
   期望 reason=steady，X 在合理范围（4K ~3–8s）；若总是 max 说明 exec 稳态判据未达标（看 `exec_n`）。
2. **换档事件**（`events_consumer.csv`）：
   `k_ceil_request,from=.. to=.. state=.. reason=up/down trigger=warmjump|slip|margin|under|down Ftail= out= cap_ms= exec= slip= winN= mode= gamma=`
   - 期望：稳态后极少换档（<1 次/10s）；`trigger=warmjump` 仅在启动后短暂出现；
   - 不应出现周期性 `down → undo → blocked → 再 down` 振荡；`blocked=K` 表示该档已因校验失败被冻结；
   - `k_apply_effective` 与 `k_ceil_request` 同帧/次批（q≈0）；
   - `k_display_first` 为首次新 k 呈现。
3. **每批指标**（`pacing_trace.csv`）：`exec_ms`（消费卡 XG 时间）、`out_est`、`starve/drainfail/pairmiss`、`batch_period_ms`、`present_ms`；
   期望稳态 `exec p90` 与预算 `k/C'` 有 ≥3% 余量、`starve=0`。
4. **显示真值**（`flip_trace.csv`）：
   `python tools\perf\win\analyze_flip_trace.py E:\mgpu_trackb_test\logs gamepbz_ceil_default_<ts>`
   （在仓库/WSL 里 `python3 tools/perf/win/analyze_flip_trace.py /mnt/e/mgpu_trackb_test/logs <dir>`）
   看 `dPres/dRefr ratio`、`lost_win_max`、`submit_stall`、`switch_stall/switch_lost`；
   注意真机游戏可能 game-bound（out<108 的窗口会被过滤）。
5. **主观**：切换/长时间运行是否无重复帧/无卡顿/无输入延迟突变；HUD/菜单是否正常；暂停菜单 1X 是否响应正常。
6. **回退**：异常时直接 `MGPU_K_CEILING=0`（即 baseline profile）或旧路径 `MGPU_K_SELECTOR=0`；
   部署层回退：用 `.mgpu_pbz_bak_ceilprep\` 备份还原游戏目录 dll。

## 4. 通过门槛（建议）
- T1：`prewarm reason=steady`；稳态 `trigger=down` 换档 ≤ 1 次/10s；无 `undo` 循环；
  近贴顶窗口 `lost_win_max=0`（计数器守恒）；`switch_stall=0`、`switch_lost=0`；
- T4：进出菜单 `state=freeze reason=lifecycle`，回到游戏后重新 INIT 无振荡；
- T5：长跑无累积漂移（dPres≈dRefr），无内存/句柄泄漏，无 k 单调漂到 max。

## 5. 记录模板（每次 run 抄一份到 66/67 或新文档）
```
profile=default  secs=180  tag=gamepbz_ceil_default_<ts>
prewarm: reason=steady X=__s batches=__ exec_n=__
k 轨迹: __ → __ → __ ; 换档次数=__ (trigger: warmjump=__ slip=__ margin=__ under=__ down=__)
exec p50/p90: k=__ __/__ ms (预算 __ ms)  out_est: __
flip: dPres=__ dRefr=__ ratio=__ lost_win_max=__ submit_stall=__ switch_stall=__ switch_lost=__
主观: __ (丝滑/重复帧/延迟变化)
异常/结论: __
```
