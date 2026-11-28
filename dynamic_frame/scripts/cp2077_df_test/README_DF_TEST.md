# dynamic_frame · CP2077 真机测试包（df_test）

本目录部署在 **游戏 exe 旁边**：`...\Cyberpunk 2077\bin\x64\df_test\`。
游戏侧文件（`fakerFG.dll` / `dxgi.dll` / `nvngx_dlssg.dll` /
`xess_mfg_producer.dll` / `fakerFG.ini`）在上一级目录，已由部署脚本覆盖并备份。

## 0. 一次性准备

1. 游戏内：**DLSS 超分开**，**DLSS 帧生成（Frame Generation）也必须开**，分辨率/画质按平时。
   > 这一版走的是 **provider 模式**（`FgInput=DLSSG` / `FgOutput=Capture` / `Passthrough=0`）：
   > 游戏只有把帧生成打开，才会向我们的 `nvngx_dlssg.dll` 调 `CreateFeature/Evaluate`，
   > HUDless、UI、相机矩阵、`MvecScale`、`Reset` 这些**只有 DLSS-G 参数块才带**的输入才会出现。
   > 游戏里显示"帧生成：开"，但真实的多倍输出是**消费卡**生成的（游戏只出真实帧）。
   > 链接模式（`FgInput=Upscaler` + `FakeDlssgFeature=0`）才是"游戏内 FG 关"，那是另一套配置。
2. 显示模式用**无边框全屏/窗口化全屏**（独占全屏下 WGC 抓不到）。
3. 帧率限制：每组测试要求不同，见下表；用游戏内限帧或 RTSS。
4. 进到**游戏内并读档**（不要停在菜单/加载画面）。
5. 先跑 `df_00_preflight.bat`，必须显示 `preflight OK`。

> **怎么确认 FG 真的开了**：CP2077 走的是 **Streamline**（`sl.interposer` → `sl_dlss_g` 插件），
> 不是 NGX thunk，所以看这两处：
> - 游戏目录 `Cyberpunk2077_fakerFG.log` 里应有 `sl: plugin ... (kind 2) ... sl_dlss_g ... hooked`
>   或 `sl: game requested DLSS-G mode=... framesToGenerate=...`——
>   **Streamline 只有在游戏开着 FG 时才会加载 `sl_dlss_g`**；`df_00` 也会检查这一条。
> - 若没有，consumer 日志会出现 `no producer publication yet (frame_published=0)`：
>   那是"没有输入"，不是配对问题，该组数据不可用（`df__run` 结束时也会提示）。

> 同一目录只能有一个消费者。跑之前确认 `lock_frame.exe` 和
> `dynamic_frame.exe` 都没有在运行（`df_kill.bat` 可停掉后者）。

> ⚠ **`--df-presenter` 必须配 `--df-probe`**（A13，v3.8 起有明确日志）。
> 不开 probe 就没有\"游戏能跑多快\"的独立观测，于是 `f_cap` 在启动 30 s 内是 0，
> 控制器会**保持 k 不动**（这是设计：宁可不动，也不拿被自己压塑的中位数去算）。
> 日志会直接说：`df state: no rate yet (S2 capped-us) - holding k=3, waiting for a probe
> (f_cap=0, probe pending)` 或 `probe disabled - add --df-probe`。
> 看到\"整场 k 没动过\"先查这一行，而不是怀疑控制器坏了。
> 另外 `--dyn-mfg` 与 `--df-presenter` 互斥（A10）：前者在场时 C4 会打
> `df C-target: disabled (--dyn-mfg owns k)` 并让路。

## 1. 测试顺序

| 脚本 | 游戏限帧 | 消费者模式 | 看什么 |
|---|---|---|---|
| `df_00_preflight.bat` | — | — | 文件/ini/进程/显卡信息；**部署**与**运行前置**分开判定 |
| `df_01_40_3x.bat` | **40** | 固定 3x + `--df-presenter` | 基线：`pair exact`、约 120 fps 输出、信用回压**不**触发 |
| `df_02_50_3x.bat` | **50** | 固定 3x + `--df-presenter` | 回压：producer 应把输入从 50 拉向 ~40 |
| `df_03_30_c4.bat` | **30** | C4（容量 4x，3x 起步） | 第一次决策 `k=4 (was 3)`，tick 33.3 ms |
| `df_04_35_c4.bat` | **35** | C4 | `k=4` + 回压把 35 拉向 ~30 |
| `df_05_45_c4.bat` | **45** | C4 | `k=3` + 拉向 ~40 |
| `df_06_60_c4.bat` | **60** | C4 | 默认 `k=3`/40 in/120 out；要试 2x 加 `DF_EXTRA=--df-probe` |
| `df_07_free_3x.bat` | 任意 | 固定 3x，无时长限制 | 肉眼流畅度 / 试别的限帧值 |
| `df_08_40_3x_trace.bat` | **40** | 固定 3x + `--metrics-frames`，只跑 30 s | **本轮新增**：`frames.jsonl` 每批次 trace（稳态样本） |
| `df_09_60_c4_probe.bat` | **60** | C4 + `--df-probe` | **本轮新增**：放开回压测自由速率，判断 k=2 是否可达 |
| `df_12_35_4x_nopresenter.bat` | **35** | 固定 4x，**不开 presenter** | **第三轮**：唯一能看到非整除间距（`s=3.43`，`hold3 57% / hold4 43%`）的配置 |
| `df_13_30_c4_trace.bat` | **30** | C4 + `--metrics-frames`，30 s | **第三轮**：30 档 ±1vb 是相位滑动还是输入抖动（看 `phase`） |
| `df_14_step_40to30_trace.bat` | 40→30 | C4 + trace，120 s | **第三轮**：换档瞬态；**到 ~60 s 要把限帧改成 30** |
| `df_15_60_probe_heavy.bat` | **60** | C4 + `--df-probe`，180 s | **第三轮**：重场景下 k 是否 2/3 震荡（Q6） |
| `df_16_long_10min.bat` | **30** | C4，600 s，无 trace | **第三轮**：`T2_slot_age_max` / `slot_drop` 是否随时间增长 |
| `df_17_suite_all.bat` | 多种 | **一键跑完第三轮七组**（约 25 min） | **第三轮**：组间只提示改限帧；结束自动 `df_99` |
| `df_41_suite_r7.bat` | 多种 | **一键跑完第七轮八组**（约 18 min，**v3.8 新基线**） | **第七轮**：T1/T2/T3（深度曲线，同一地点）→ T6（25，S3）→ T4（90，1x）→ T7（60→30→60）→ B1（60→40，死区保持）→ B2（60→35，死区放行）；T1/T2/T3/T7 带帧级 trace；结束自动 `df_99`。判据见 `docs/RUN_PLAN_ROUND7_2026-11-28.md` |
| `df_18_no_limiter.bat` | **关掉限帧** | C4 + `--df-probe`，180 s | **目标模式验证**：不用外部限帧器，credit 把渲染卡钉到 `C/k`；`probe_free` 显示真实余量 |
| `df_20_leak_base.bat` | **30** | C4，120 s（A 组基线） | **host 内存泄漏二分**：RSS 增速（04:50 实测 1.41 MB/s = 51.2 KB/批） |
| `df_21_leak_pdh5s.bat` | **30** | C4 + `--rs-pdh-ms 5000`，120 s（B 组） | **同上**：PDH 采样降到 1/20，泄漏率降 20× 则 PDH 是源 |
| `df_22_leak_k2.bat` | **60** | C4 + `--df-quality-cap 2`，120 s（C 组） | **同上**：k=2（批数翻倍、输出帧不变）→ 泄漏率翻倍=每批，不变=每输出帧 |
| `df_23_leak_nointerp.bat` | **30** | C4 + `--df-no-interp`，120 s（D 组） | **已失效**：libxess_fg 1.3.1 拒绝 `SetNumInterpolatedFrames(0)`（`ERR_INVALID_ARGUMENT`，2x 是下限），跑出来与 `df_20` 等价。保留作档案 |
| `df_24_leak_nofg.bat` | **60** | C4 + `--no-fg`，120 s（E 组） | **只排除"插值 pass 每帧分配"，不是判厂商**：`--no-fg` 只跳过 `SetEnabled(1)`，libxess_fg 仍加载、proxy swapchain 仍由它创建（`InitFromSwapChainDesc SUCCESS`、`GetSwapChainPtr SUCCESS`），每张图仍走 `xefgSwapChainPresent`。实测 **+0.774 MB/s = 13.2 KB/图**（图数 60/s，正好一半）= 第三次复现"每张图"。判厂商用 `tests/swapchain_leak/`（见 `DESIGN_RENDER_SIDE §7.19`）：AMD 13.4 KB/flip、NVIDIA 0.0 |
| `df_25_probe_calib.bat` | **50** | C4 + `--interp-start 2`（= 3x）+ **`--unlock-mfg --mfg-model=keep2x`** + `--df-probe --df-probe-period-ms 30000`，120 s（**A 组：1a+1b，已通过**） | **p95 容量 + 校准式 probe**。06:17 实测：p95/p25 = **1.019**（≤1.15）、`K_probe_free_hz` = 50.16 / 50.61 / 49.53 / 48.10（与日志 `free=` 逐字相同）、间隔 **30.0 / 30.1 / 31.1 s**、`K_k_switches` = 2、k=3 稳态 `T=25.03 ms`（3.00 vb）/ hold 3vb **97.9%** / alt 32/1k。**先验无效判据**：日志必须有 `applied maxInterpolatedFrames (capacity) = 3 -> up to 4x` 和 `df cap: provider max=4x`；若是 2x（漏 `--unlock-mfg`），k 被夹到 2、probe 永不放开（06:06 那次） |
| `df_26_beat_first.bat` | **50** | 与 `df_25` 完全相同，只加 `--df-beat-max 25`，120 s（**A/B 对照：原始帧优先**） | **和 `df_25` 只差一个策略**：`df_25` 把 k 抬到 3 并节流到 40 fps（hold 3vb 97.9%、alt 32/1k）；`df_26` 保持 k=2、不节流、接受每秒 ~20 个重复帧（内容 50 fps、hold 2vb ~55%/3vb ~41%、alt 749/1k）。日志出现 `df k policy: beat-first` 与 `df beat: ... costs 20.x repeats/s (<= 25) - not throttling` 才有效；**哪个更好只能靠眼睛判**，两组要站在同一地点跑 |
| `df_27_up_render.bat` | **50** | 与 `df_25` 相同 + **`--up-target render`**，120 s（**链路审计 #6：MV/depth 网格**） | `--upsample` 现在把 MV+depth 重建到 **3840x2160**（捕获/输出尺寸），而 `motionVectorScale` 仍是 1920 —— 库只能从 `resourceSize` 推断网格，`HIGH_RES_MV` 已废弃。两种读法差 2×：4K 网格 + 1920 scale = **半速运动**；1080p 网格 + 1920 scale = 正确（SDK 定义的 low-res）。本组把 MV/depth 标成 1920x1080，其余与 `df_25` 完全一样。**判据**：日志必须出现 `reconstruction targets 1920x1080` 与 `xefg-in: mv=1920x1080 depth=1920x1080`；肉眼在快速平移处看移动物体边缘是"单影"还是"拖尾重影" |
| `df_28_vblank_anchor.bat` | **50** | 与 `df_25` 相同 + **`--df-vblank`**，120 s（**控制面：相位锁**） | tick 从墙钟改为锚 `DwmFlush`。判据（与 `df_25` 对比）：`M5_hold3` 份额 97.9% → 更高更好（上限 100%）、`M8_alt` 下降、`phase`/`M9_short` 变小；`P_present_ms` 可能略升（等合成的代价） |
| `df_29_queue1.bat` | **50** | 与 `df_25` 相同 + **`--df-queue 1`**，120 s（**控制面：延迟**） | 延迟大头是输入积压（`K_pending` 4–5 帧 ≈ 80–125 ms）。判据：`K_pending` 4–5 → 1–2 是收益；`M5_hold3`/`M8_alt` 若因此变差，就得到延迟与平滑的真实交换曲线；`df_bp_timeout` 不得上升 |
| `df_30_step_60to45.bat` | **60→45** | C4 + probe 15 s 周期，150 s（**验证 2x 冻结修复**） | 开局 60 限帧 → k=2；**~60 s 时把限帧改成 45**（别的都别动）。判据：日志出现 `free=44.xx fps` 与 `-> k=3 (was 2)`，`F_xn` 2.00→3.00、`K_k_switches`=2。修好后才会升；修前 probe 在 k=2 根本不打开 |
| `df_31_dump_mv.bat` | **50** | 30 s，`--dump 8 --dump-after 200 --dump-dir dump_mv`（**离线 MV 校验，运动画面**） | 站在有明显水平运动处。离线跑 `metrics_mv_quality.py <df_test>\dump_mv`：`meta_plus` 赢 = tag 的 scale 与网格一致；**`image_plus` 赢 = 网格比 scale 大一档（运动被压缩，见审计 §1.2，解法是 `df_27`）**；`meta_minus` 赢 = 符号反了（要 `--mv-flip`）；四个都接近 = MV 与颜色不是同一帧 |
| `df_32_dump_static.bat` | **50** | 30 s，`--dump 8 --dump-after 200 --dump-dir dump_static`（**jitter 声明真伪**） | 站**完全静止**处（对着墙/天）。离线看 dump 的 MV 均值：≈0 = 游戏 `MVJittered=false` 声明为真（我们现在的配对正确）；逐帧交替 ±0.5 px = 声明是错的，要加 `--fg-jittered-mv` |
| `df_33_best_config.bat` | **50** | T1 + **`--up-target render --df-queue 1`**，120 s（**第五轮胜出配置 / 新基线**） | 第五轮 A/B 里胜出的两项：T3（MV/depth 标 1080p）画面更好、T5（队列 1）流畅度与延迟都更好。判据：`reconstruction targets 1920x1080`、`xefg-in: mv=1920x1080`、`ready queue Q=1`、k=3 稳态、hold3 ≥96%、alt ≤50/1k。**后续改动的对照就是这一组** |
| `df_34_ceiling.bat` | **25** | C4 + probe 15 s，120 s（**第 2 步：诚实上限**） | 场景重到 4x 也只有 100 Hz 时，控制器必须报 `df cap: 120 Hz is unreachable here - f_cap=25.xx (probe) x k=4 = 100.0 Hz` 并保持 k=4，而不是继续欠供。判据：`F_xn` 4.00、`I_game` ≈40 ms（游戏自己的 25 帧是瓶颈，credit 不再压它）、hold 呈 4/5vb 混合（= 每秒 20 个 vblank 没有新帧，这是诚实的"此处不可平滑"）。若 k 越过 4 或 credit 把游戏压到 25 以下，则 f_cap 路径有错 |
| `df_35_1x_test.bat` | **120** | C4 + **`--df-force-1x`**，60 s（**阶段 B1：k=1 路径的机械验证**） | 强制走 `SetEnabled(0)` + tick=1 vblank + 不插帧。判据：日志 `df 1x: frame generation OFF (SetEnabled -> SUCCESS (0))`、`df state: … k=1 (1x) f=120.00`；数据 `F_xn=1.00`、tick 8.333 ms（1.00 vb）、presented ≈120。**画面会顿**（4K@120 超出渲染卡：`L_r>1`），本组只验通路 |
| `df_36_depth2.bat` | **50** | `df_33` + **`--df-kernel-depth 2`**，120 s（**阶段 A：延迟硬边界**） | 生产端信用加深度约束：`pending ≥ 2` 时游戏的 Present 等消费者，不再排到前面。判据（对比 `df_33`）：`K_pending` 4–6 → **≤2**、`hold3` ≥97% 不降、`alt` ≤50/1k 不升、`df_bp_timeout` 平。**hold3 掉了说明深度应当设 3** |
| `df_37_depth3.bat` | **50** | `df_36` 但深度 3，120 s（**阶段 A：延迟/平滑交换曲线**） | 与 `df_36`（深度 2）、`df_33`（深度 0）三点连成一条曲线：`K_pending`/`T3_p50` 随深度下降，`hold3`/`alt` 是代价。判据同 `df_36`，另外看 `T3_p50` 是否落在 33 与 36 之间 |
| `df_38_judge.bat` | **60→30→60** | C4 + probe 8 s，200 s（**v3：变更裁决必须沉默**） | 60 限帧下 k=2；~60 s 改 30（需 k=4）；~130 s 改回 60（需 k=2）。判据：两次 `df solve` 都出现、**没有** `df judge: … did not earn it`（正常变更必须通过裁决）、`df mode:` 在限帧期间是 `S2 capped-us`。出现 `k_revert` 只在之后 k 能稳 ≥10 s 时才算可接受 |
| `df_39_step_60to40.bat` | **60→40** | C4 + probe 15 s，150 s（**v3.2：真正跨 k 边界的台阶**） | 开局 60 限帧 → k=2；**~60 s 改 40**（需 k=4，`ceil(120/40)=3`→4 跨两档）。判据：改完 ≤1 个 probe 周期出现 `df solve … -> k=4`，且**没有** `k_revert`；`df mode:` 在限帧期间 `S2 capped-us`。为什么不用 45：45 只需要 k=3，而 T5 跑到改限帧时已经是 3，那级台阶是空操作（第六轮实测） |
| `df_40_step_60to35.bat` | **60→35** | C4 + probe 15 s，150 s（**v3.4：死区必须放行的那一侧**） | 开局 60 限帧 → k=2；**~60 s 改 35**。35 fps 下 `3×35 = 105` 只有面板的 87.5%，远低于死区 97% 的上调线 → **必须**升到 k=4，且之后不回落（`K_k_switches` 保持 1）。与 `df_39`（40 fps，必须保持 k=3）配对，证明死区"该挡的挡、该放的放" |



| `df_99_collect.bat` | — | — | 把全部日志 + **metrics** + 机器信息收进一个目录 |

每组默认跑 **120 秒**（`--run-sec 120`），到点消费者自己退出；也可以随时按
**Ctrl+Alt+End** 提前结束（日志会保留）。

**建议**：每组测完先把游戏内限帧改到下一组的值，等画面稳定 2–3 秒再双击脚本。
每组之间不需要重启游戏（`--df-presenter` 是运行时参数）。

**临时加参数（A/B 用）**：`df__run` 会追加环境变量 `DF_EXTRA`，不用改脚本：

```bat
set DF_EXTRA=--df-gpu-wait
df_06_60_c4.bat
```

`--df-gpu-wait` = 在默认 D3D12 拷贝路径里等 producer 的 fence（SetEventOnCompletion，约 10 µs/帧），
让 `gpu->wait` 链路有意义、读取变成"正确优先"；默认关闭是为了保持与上一轮可比的基线。

### 2.2 全部 df 开关（都可用 `DF_EXTRA` 传）

| 开关 | 默认 | 作用 | 日志看点 |
|---|---|---|---|
| `--df-presenter` | 关 | C2 固定 tick + C3 信用 + C4 控制器 | 必须开 |
| `--df-queue N` | 2 | ready 队列 / `df_queue_target`（1=低延迟） | 延迟 vs `bp_timeout` |
| `--df-quality-cap N` | 无 | k 上限（`--interp 3` 下容量仍 4x） | `df C-target ... max=Nx` |
| `--df-gpu-wait` | 关 | 拷贝前等 producer fence | `gpu->wait` 有样本 |
| `--df-probe` | 关 | 自由速率**校准**：默认每 30 s 一次 + intent 变化时补一次，每次放开回压 350 ms | `df probe: calibration every ...` / `releasing ... trigger=` / `window closed, free=` |
| `--df-probe-period-ms N` | 30000 | 校准周期（2..300 s）；有效期 = 周期 + 15 s | 同上 |
| `--df-latency-budget-ms N` | 0（关） | **v3**：延迟预算。>0 时深度上限由它反解 `Q_max = clamp(floor((budget − k·V)/(1000/f)), 1, 4)`，`--df-kernel-depth` 退化为手动覆盖 | `df state: … kd=N`（N 来自预算） |
| `--df-quality-min N` | 0（关） | **v3 约束 ⑤**：画质下限 `f_q`（Hz）。`f = R/k < f_q` 时走降级阶梯：运动小（`V4_mv_b*` 的 5–7 桶 <2%）→ L1 保持 k；运动大 → L2 关 FG 走 1x | `df ladder: L1/L2 - f=… < f_q=…` |
| `--df-beat-max N` | 0 | **k 的裁定策略**：0 = smooth-first（`k=ceil(R/f)` + 节流，每个 vblank 都有新帧）；N>0 = beat-first（`k=floor(R/f)`、不节流，接受每秒 ≤N 个重复帧） | `df k policy: smooth-first \| beat-first`、`df beat: ... costs N repeats/s` |
| `--df-vblank` | 关 | tick 锚到 DWM 合成（`DwmFlush`） | `age` / `HITCH` 是否变小 |

UI 侧没有新控件，改 `dynamic_frame_ui.ini` 的 `[cfg]` 段即可，键名：
`df_presenter` / `df_queue` / `df_quality_cap` / `df_probe` / `df_vblank` / `df_gpu_wait`
（UI 会把这些原样拼进 consumer 命令行）。

## 2. 每组要看的日志（判据）

consumer 日志在 `df_test\logs\<label>_<时间>.log`，游戏侧日志会被复制成
`<label>_<时间>_fakerFG.log` / `..._producer.log`。

`df_01`（基线）应有：

```text
[lock] df-v1: session 0x... queue_target=2 policy=0 target_out=120
[lock] C2.1 presenter: fixed tick 25.000 ms (3x, 3.00 vblanks)
[lock] pair: exact=... no_slot=0 ...
```

且**不应**出现 `df: Present credit timeout`。

`df_02`（回压）应有 `df: Present credit wait active (target=2, pending=...)`；
`df_bp_timeout` 不应持续增长（偶发个位数可以接受）。

`df_03`–`df_06`（C4）应有形如：

```text
[lock] df C-target: f=60.00 fps median=16.67 -> k=2 (was 2, C=120, input_target=60.00); applied=2x max=4x
[lock] C2.1 presenter: tick -> 16.667 ms (2x, 1.00 vblanks)
```

每个统计窗口还有一行回压账本（所有组都有）：

```text
[lock] df credit: presented=... newest=... pending=2 bp_timeout=0 (+0) slot_drop=0 queue_target=2 k=3 [sync]
[lock] df sync: pub_age p50=8192us p99=16384us max=20480us n=40 | gpu->wait p50=0us p99=0us max=0us n=0 | present->ack p50=8us p99=64us n=40 | gen=1
```

- `pub_age` 是"最新发布被我们注意到时已经过了多久"，**受我们自己的轮询/节拍上界约束**
  （ready 队列满时每 tick 才看一次），它衡量"producer 领先多少"，不是链路时延；
- `gpu->wait` 在默认路径是 0 条样本：默认 D3D12 拷贝路径**不等** producer 的 fence
  （只有 WARP 路径调 `wait_slot`）。要看这条链路，用 `DF_EXTRA=--df-gpu-wait`；

- `pending` 常驻在 `queue_target`（=2）说明 producer 正在被回压**按住了**，这是正常的；
- `bp_timeout` 的 `(+N)` 应在 0 附近；持续增长才说明 consumer 没按时 Present；
- `[sync]` 表示信用/时间戳走的是独立 `DfSync` 页（协议 v2）；`[mailbox]` 是回退路径；
- `present->ack` 是"Present 到游戏线程拿回信用"的时间：应看到**几十 µs 到几百 µs**，
  p99 不超过 ~1 ms。若这里还是 1–15 ms，说明事件没有生效（看 producer 日志里
  `df: ack event ... opened`）。

> 注意：**C4 的 3x 起步是有意的**（2026-11-27 实测）。2x 起步时 16.7 ms 的 tick 装不下
> 这一帧（Present 自己涨到 15 ms、total 18.8 ms），回压会把输入压到 ~32 fps，前 3 秒
> 输出只有 65–67 fps。3x 起步从第一帧就是 120 fps。想让控制器自己找到 2x，用
> `DF_EXTRA=--df-probe`：它会放开回压 600 ms，用 producer 的发布序号测自由速率，
> 且只在当前每帧成本 < 目标 tick 的 60% 时才降到 2x。

### 2.1 关于 game 侧日志

`df__run` 会在每组结束时尝试把 `Cyberpunk2077_fakerFG.log` /
`Cyberpunk2077_mfg_producer.log` 复制到 `logs\`。游戏运行时这些文件被占用，复制可能
失败（脚本会提示）。**测完关掉游戏再跑一次 `df_99_collect.bat`** 即可拿到完整的两份
游戏侧日志（它们按会话累计）。

## 3. 出问题先看什么

| 现象 | 先查 |
|---|---|
| 黑屏 / 没有画面 | 是否独占全屏；`--streams` 配方；consumer 日志里 `WGC` 相关行 |
| consumer 一直等共享内存 | 游戏侧 `fakerFG` 是否加载：`_fakerFG.log` 开头有版本行；`dxgi.dll` 三别名是否一致（preflight 会查） |
| `Flavor` / `version` 不匹配 | 说明 `fakerFG.ini` / `producer` / `consumer` 不是同一版，重新部署 |
| `pair: no_slot` 很高 | producer 没发布（`_mfg_producer.log` 有 `publish skip`）；或 `TransportSlots` 太小 |
| `no producer publication yet (frame_published=0)` | **游戏内 DLSS 帧生成没开**（provider 模式必须有 Evaluate）；或 DLSS 超分没开 |
| 一直 1X（presented=1） | DLSS 超分没开，或 XeFG 拒绝 tag（日志 `XeFG ... failed`），或 `MvCodec` 解不出来 |
| `df_bp_timeout` 一直涨 | consumer 端没在 Present（卡住/掉到 1X），或显示器不是 120 Hz |

## 4. 测完把什么发回来

双击 `df_99_collect.bat`，把生成的 `df_test\logs\collect_<时间>\` 整个目录发回即可。
里面有：每组 consumer 日志、游戏侧 fakerFG/producer 日志、`system.txt`
（显卡/驱动/OS/文件 MD5）。

---

## 5. 本轮：指标采集（默认开启，无需额外参数）

从本版起，**每次运行都会自己留下可离线复算的数据**，不需要加任何开关
（`--no-metrics` 可关，`--metrics-frames` 额外产出逐批次 trace）。

### 5.1 数据落在哪

```text
<game>\bin\x64\df_test\metrics\<YYYYMMDD-HHMMSS>\
    run.json          # 版本/协议/GPU/驱动/CPU/刷新率/生效配置 + expect
    windows.jsonl     # 每 ~40 帧一行：I/P/F/K 组 + L1 节奏 + P2 逐 pass + P4 账本
    events.jsonl      # k_switch / gap / reset / tag_fail / hitch
    frames.jsonl      # 只有 df_08（--metrics-frames）才有，每批次一行
<game>\bin\x64\Cyberpunk2077_metrics.jsonl
                      # producer 侧：C2 逐流 MB/s、C4 每帧 CPU、C3 编码 CPU、I1 Evaluate/s
                      # 带 t_wall，同一游戏会话里的多段测试按时间归属
```

每次运行一个独立 `metrics\<stamp>\` 目录，`run.json` 里的 `args` 决定它属于哪一组。

### 5.2 本轮建议顺序（约 9 分钟）

| 顺序 | 脚本 | 游戏限帧 | 采到什么 |
|---|---|---|---|
| 1 | `df_01_40_3x.bat` | 40 | 稳态：`q_meas≈0`、`alt=0`、`budget=0`（最小充分集） |
| 2 | `df_06_60_c4.bat` | 60 | k 决策 + 成本上限；`intent=` 应显示 60 |
| 3 | `df_03_30_c4.bat` | 30 | `k=4`（120/30 整除，`q_meas` 应为 0） |
| 4 | `df_02_50_3x.bat` | 50 | 回压把输入拉向 40；`K_pending` 应钉在 `queue_target` |
| 5 | `df_08_40_3x_trace.bat` | 40 | 30 s 逐批次 trace（`frames.jsonl`） |

每组之间把游戏内限帧改成下一个值、等画面稳定 2–3 秒再双击；**不需要重启游戏**。

### 5.3 跑完看一眼（可选，但很有用）

在 `metrics\<stamp>\` 目录里：

```bat
rem 每个窗口一行，看节奏三项
powershell -NoProfile -Command "Get-Content windows.jsonl | Select-Object -Last 5"

rem 期望：M6_q_meas 接近 0、M8_alt 为 0、M4_budget_err 为 0
```

**更好的办法**：在仓库里跑离线分析器（它不部署到游戏目录，避免影响 `df_test` 的
脚本计数）。它按 `k` 分组、剔掉换档窗、预测 hold 分布并和实测对照：

```bat
rem <repo> 下执行；Windows 用目录形式传路径最省事
python dynamic_frame\scripts\analyze_windows.py "E:\SteamLibrary\steamapps\common\Cyberpunk 2077\bin\x64\df_test\metrics\<stamp>"

rem 机器可读（要贴回来时用这个）
python dynamic_frame\scripts\analyze_windows.py "<stamp>" --json
```

三个判定：`PASS`（实测 hold 落在预测 ±5 pp 内）、`JITTER`（`T/V` 是整数格却仍
外溢 → 输入抖动/相位）、`FAIL`（非整数格但比例对不上 → 先查 `m`/`k` 口径）。

`events.jsonl` 里如果出现 `"kind":"k_switch"`，说明控制器在换档（60/30 组正常各一次）；
`"kind":"hitch"` 或 `"kind":"tag_fail"` 则是需要单独看的问题。

### 5.4 发回来什么

直接跑 `df_99_collect.bat`。本轮它会额外收集：

- `collect_<时间>\metrics\<stamp>\*`（每次运行的 run/windows/events[/frames]）
- `collect_<时间>\producer_metrics.jsonl`（C 组）

**不用手动挑文件**，整个 `collect_<时间>` 目录压缩发回即可。

---

## 6. 第二轮（指标复核，一次双击跑完）

这一轮用**修好的采集**重跑，回答三个问题：节奏是否仍然 q_meas=0、成本真实值、60 档能不能 2x。

### 6.1 用法

1. 游戏内：**DLSS 超分 ON + DLSS 帧生成 ON**，无边框全屏，读档，分辨率/画质按平时。
2. 双击 **`df_10_round2_all.bat`**（约 11 分钟）。
3. 每到下一组它会停下来并提示 `SET THE IN-GAME FPS LIMITER TO nn fps NOW`：
   切到游戏改限帧，回来按任意键即可。**不用重启游戏**。
4. 六组跑完会自动调用 `df_99_collect.bat`，把生成的 `logs\collect_<时间>\` 压缩发回。

想先看计划不跑：`set DF_DRYRUN=1` 再双击 `df_10_round2_all.bat`。

### 6.2 这六组分别回答什么

| 顺序 | 组 | 限帧 | 回答 |
|---|---|---|---|
| 1 | `01_40_3x` | 40 | 稳态最小充分集：`q_meas≈0 / alt=0 / budget=0` |
| 2 | `06_60_c4` | 60 | 60 档选 k；`C4_cpu_us_avg` 与 `C1_wait_us_avg` 拆开后我们的真实开销 |
| 3 | `03_30_c4` | 30 | `k=4`（120/30 整除） |
| 4 | `02_50_3x` | 50 | 回压把输入压到 ~40；`C2_*_MBps` 现在是真值 |
| 5 | `09_60_c4_probe` | 60 | **`--df-probe`**：放开回压测自由速率，是判断 2x 的唯一路径 |
| 6 | `08_40_3x_trace` | 40 | 30 s 逐批次 trace（`out_vb` 已修好） |

### 6.3 可选：UI 合成成本

默认 recipe 是 `--streams=mv,depth`，所以 `P2_ui_*` 恒为 0（不是 bug）。
要测 UI patch 路径，单独跑 **`df_11_ui_patch_40_3x.bat`**（限帧 40，90 s，加了 `--ui-unblend`）。
部署的 ini 是 `UiPatch=1 / HudlessStream=1 / UiStream=0`，所以这一组看 `P2_ui_patch_ms`，
`P2_ui_unblend_ms` 仍是 0。

### 6.4 这一轮修掉了什么（上一轮数据里发现的）

| 问题 | 上一轮的假象 | 现在 |
|---|---|---|
| C2 逐流 MB/s 乘错（累加字节 × fps） | `mv=49336 MB/s` | 除以窗口秒，真值 ~244 MB/s |
| C4 把信用等待算进我们的 CPU | `6.1 ms/帧` | 拆成 `C4_cpu_us_avg`（work）+ `C1_wait_us_avg`（有意的回压） |
| trace 的 `out_vb` 没接线 | 全 0 | 用最近一次显示间距 |
| producer 跳帧对 consumer 不可见 | 跳帧后不 reset | 跳帧 → 下一帧置 `kInputFlagResetHistory` |
