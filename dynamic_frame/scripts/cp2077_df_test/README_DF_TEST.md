# dynamic_frame · CP2077 真机测试包（df_test）

> 约定：**一个脚本只跑一个场景**（单场景脚本各自调用一次 `df__run`，末尾不自动收数据）。
> 历史套件（df_10/17/41/54/62/63/67/68）是归档记录，不代表当前流程。
>
> **0.1.134 口径变化（读历史行时注意）**：
> - `--df-k-pin` / `--df-no-k-pin` / `--df-k-pin-band=` / `--df-k-round` /
>   `--df-beat-max` / `--df-quality-min` 已**退役**（仍被识别，只在启动日志里提示）。
>   `K_k_pin` / `K_k_pin_holds` / `K_k_pin_band` 三个指标字段**已删除**。
> - k 现在的判据是 `c ≤ k'·vblank/out_min`，`c = max(work_p50, free_period)`
>   （`K_df_c_ms` / `K_df_k_opt` / `K_df_batch_ms` / `K_df_out_hz` 直接给出中间量）。
> - 降档验收改成**输出侧**：`df k: down verified k=.. (out=..% of C, batch=..vb, interp=..x)`，
>   `df shift: timeout ...` 换成 `df shift: exit ...`。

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
| `df_42_f1_free_wave.bat` | **不锁** | T2 配置 + **`--df-probe-period-ms 8000`**，180 s（**第九轮 F1：自由帧率下的波动**） | 探针从 30 s 单点提到 8 s（TTL = 周期+15 s，所以 `f_cap` 几乎全程走 probe，不再落回中位数）。**只改这一个旋钮**，其余与 `df_36` 相同（queue 1 / depth 2 / 4x / up-target render）。判据：`K_probe_free_hz` max/min **>1.3**（场景真的在波动，否则本组无效）、`K_k_switches` **≤0.2/s**、slip **≤3/s**。日志必须有 `df probe: calibration every 8000 ms`。判据表见 `docs/RUN_PLAN_ROUND9_2026-11-28.md` §3 |
| `df_43_f2_capped_wave.bat` | **50** | 与 `df_42` 相同，但带 50 限帧（**第九轮 F2：波动 + 我们本来在限流**） | 与 `df_42` 同一地点、同一路线、同一时序（0–60 开车 / 60–120 战斗 / 120–180 开车），变量只有"有没有限帧"。这一组才是 S2 下的真实组合：`f_cap` 在 45–60 之间游走时死区边界（58.2 / 58.8，滞回仅 0.6 fps）会不会被反复穿越。另看 `K_pending ≤2`、`bp_timeout = 0`（period 降到 8 s 后生产端每次要放开 ~22 次） |
| `df_44_quality55.bat` | **50** | `df_36` + **`--df-quality-min 55`**，180 s（**Q1：画质阶梯 + 1x 非法**） | 50 限帧下 k=3 → `f=R/k=40 < f_q=55`，阶梯**必然**触发。0.1.18 起：没有 `--df-allow-1x` 时**整条阶梯跳过**，期望恰好一行 `df ladder: skipped (1x not allowed) … keeping k=3`，`K_fg_off=0`、`F_xn=3.00`、`K_k_switches` 不增。（0.1.17 的旧行为是 L2 设 k=1 被夹回 2 → `hold3` 98%→15.7%，见 `ROUND14_RESULTS` §3 缺陷 1） |
| `df_45_quality55_1x.bat` | **50** | `df_44` + **`--df-allow-1x`**，180 s（**Q2：L2 真的关 FG**） | 同一路线，让 L2 能真正执行（`df 1x: frame generation OFF`）。判据不是画面而是 **toggle 次数**：`df 1x:` 行 ≤2 次/分钟（每次 `SetEnabled` 都会重置 XeFG 历史）。0.1.18 起 L2 有驻留：进入需连续 ≥1 s 快速运动、退出需连续 ≥3 s 非快速、进出各锁 3 s（`L2` / `L2 exit` 各一行）。`K_fg_off` 随场景变，`F_xn` 必须等于当拍 k（L2 时 1.00） |
| `df_46_defaults_on.bat` | **50** | `df_36` 但 **probe 8 s**，120 s（**第十轮 D1：候选出厂默认值**） | 与 `df_36` 的唯一差别是校准周期 30 s→8 s，且在同一站位跑，所以是纯 A/B。若结果与 R2 一致（slip 1.19、hold3 99.3%、pending 2.03、40 ms、`bp_timeout=0`、`free=` 行 ≥13），"打开默认值"就是一处**纯默认值改动**。若变差，说明探针本身（每次放开 350 ms）有成本 |
| `df_47_budget70.bat` | **50** | `df_36` 把 `--df-kernel-depth 2` 换成 **`--df-latency-budget-ms 70`**，120 s（**第十轮 D2：预算反解深度**） | `Q_max = floor((70 − 25) / 20) = 2`，应当得到与手拍深度 2 相同的行为。判据：`df state: … kd=2`，其余同 R2。读成 kd=1 说明 `f_cap` 走了 median 分支（先看 src 再怀疑预算公式） |
| `df_48_budget50.bat` | **50** | 同 D2 但预算 **50**，120 s（**第十轮 D3：kd=1 的代价**） | `floor((50−25)/20) = 1`，只允许一帧领先。判据：`kd=1`、`T3_p50` 低于 D2（收益）、`M5_hold3` 的跌幅（代价）、**`bp_timeout` 必须仍是 0**（涨了就是喂不饱 presenter，kd=1 不能出厂） |
| `df_49_beat10.bat` | **55** | `df_36` 但限帧 55 + **`--df-beat-max 10`**，150 s（**第十轮 B1：beat 的唯一精确边界**） | 为什么是 55：`floor(120/55)=2`、repeats = `120−110 = 10`，正好等于阈值；50 档下 repeats 是 20，这一组会变成空操作。判据：日志 `df k policy: beat-first` + `df beat: … <= 10`、k 落到 2、hold2/hold3 混合、`M8_alt` 上百/1k、`I_game≈18 ms`；**好不好看只能靠眼睛**，与 R2 同站位同路线 |
| `df_50_longrun10.bat` | **50** | 与 D1 相同，**600 s**，不带帧 trace（**第十轮 E1：10 分钟长跑**） | 只有长跑才看得见的三件事：`K_pending` 是否随时间爬、`T2_slot_age_max` 是否上涨、RSS 是否 +1 MB/s（2026-11-28 的泄漏签名）。判据：首末 60 s 的 `M5_hold3` 都 ≥98%、`K_k_switches` 0–2、`I_dup_ratio<0.5` |
| `df_51_vblank.bat` | **50** | `df_36` + **`--df-vblank`**，120 s（**第十轮 E2：相位锁 DWM 的收益/代价**） | A19a 之后相位已在区间中部（0.519），`DwmFlush` 还有没有用是开放问题，也是 1.19 slip/s 的最后一个候选。判据：slip 要低于 **1.19**，`phase_p99 ≤0.25 vb`；代价看 `P_present_ms` 与 `T3_p50`（涨 ≤8.3 ms = 一帧可接受） |
| `df_52_input120.bat` | **120** | `df_36` + **`--df-allow-1x`**，限帧 120，120 s（**第十轮 E3：D10 负向验证**） | 输入 = 面板（120 < 1.05×120=126），所以 1x 的门**不应**打开：`K_fg_off` 恒 0、日志里**没有** `df 1x:` 行、k=2、`F_xn=2.00`、hold2 ≥95%。出现 toggle 就是 1.05R 入口线写错 |
| `df_53_free_allow1x.bat` | **不锁** | `df_52` 去掉限帧，120 s（**第十轮 E4：1x 该亮的那一侧**） | 站在能跑 >126 fps 的轻负载处（场地 C）。判据：出现 `df 1x: frame generation OFF`、`K_fg_off=1`、`F_xn=1.00`、tick 8.333 ms、`M5_hold1` 100%；**toggle 1–2 次**为合格（120–126 之间会抖）。跑不到 126 时本组只证明"没有误切" |
| `df_54_suite_r10.bat` | 多种 | **一键跑完第十轮 18 组**（约 50 min；`DF_SKIP_LONG=1` 跳过 10 分钟长跑；`DF_DRYRUN=1` 只打印计划） | 顺序 = 先场地 A（R1–R3 深度曲线 → R4 台阶 → R5 上限 → R6 1x → D1–D3 → B1），再场地 B（F1/F2 → Q1/Q2），再场地 C（E2–E4），最后 E1。每组前提示该把限帧设成多少、跑动中做什么；结束自动 `df_99`。判据见 `docs/RUN_PLAN_ROUND10_2026-11-28.md` §3 |
| `df_55_median_est.bat` | **50** | `df_36` + **`--df-rate-est median --df-no-pframe`**，120 s（**R11：旧口径侧**） | 完整回到 0.1.9：输入速率用 1 ms 中位数、关掉逐帧重建。判据：日志必须是 `df rate est: input=median-16, probe=endpoint …, pframe=off`；`K_f_cap_src` 只会是 1/2、绝不是 4；`K_f_free_frame_hz`=0；`K_probe_free_hz` 出现 `54.29/57.14` 台阶。与 `df_36` 成对 |
| `df_56_est55.bat` | **55** | 新口径 + **固定 55 fps** 180 s（**R11：估计器最坏情况**） | 55 fps 是旧估计器的死穴：350 ms 数到 19 或 20 个发布（54.29/57.14 = 5% 假差异），1 ms 中位数把 18.18 ms 读成 18/19。判据：`K_f_cap_src` 几乎全是 **4**、`K_f_free_frame_hz` ≈ **55±1**、`K_probe_free_hz` 相邻差 **<1 Hz**、`K_k_switches` 0–2、`hold3 ≥98%`。与 `df_57` 同站位成对 |
| `df_57_est55_legacy.bat` | **55** | `df_56` + **`--df-rate-est median --df-no-pframe`**，180 s（**R11：同一 55 fps 的旧口径**） | 与 `df_56` 只差估计器，所以两组的 `K_k_switches` / `hold3` / slip 之差就是这次改动的收益。判据：探针值出现 2.86 Hz 台阶，`K_f_free_frame_hz`=0 |
| `df_58_step_legacy.bat` | **60→30→60** | `df_38` + 旧口径，200 s（**R11：台阶的旧口径侧**） | 台阶是估计器影响最大的场景：`f_cap` 陈旧时会在 30 fps 下继续用 k=2（输出只有一半）。与 `df_38`（新口径）比 **改完限帧后几秒到位的换档**、`K_k_switches`、`hold2` 份额。时序与 `df_38` 完全相同（~60 s 改 30、~130 s 改回 60） |
| `df_59_wave_legacy.bat` | **50** | `df_43` + 旧口径，180 s（**R11：同一路线的波动旧口径**） | 与 `df_43` 同路线同时序（0–60 开车 / 60–120 战斗 / 120–180 开车），变量只有估计器。用 `df_wave.py` 一次出两行对比 switches/slip |
| `df_60_pframe_nokd.bat` | **50** | **深度 0**（不开 `--df-kernel-depth`）+ probe 8 s，120 s（**R11：pframe 的门控**） | 逐帧重建只在"游戏真的被我们挡住"时成立；kd=0 时 credit 只排队、不拖慢游戏，减 wait 会高估。判据：`K_f_free_frame_hz` **恒 0**、`K_f_cap_src` 绝不出现 4。这里非零就是门控写错，属于失败而不是回归 |
| `df_61_pframe_on.bat` | **50** | `df_36` + **`--df-pframe`**，120 s（**可选：逐帧重建复测**） | 0.1.11 首轮真机（`collect_20261129_052645`）证明它**高估约 2×**：src=4 的窗口 84–100% 都 >1.2×探针（p50 95–104 Hz vs 探针 50–54），每个这样的窗口都把 k 推到 2，换档从 0 涨到 6–22 次。因此**默认已关**，只有这个开关能打开。任何 `src=4 且 f_frame > 1.25×probe` 的窗口都算 FAIL，即使换档数看起来正常 |
| `df_62_suite_r11.bat` | 多种 | **一键跑完第十一轮 9 组**（约 25 min；`DF_SKIP_WAVE=1` 跳过两条波动组） | 顺序：55 fps 估计器最坏情况（E1/E2）→ 50 fps 交付配置（E3/E4）→ 60→30→60 台阶（E5/E6）→ kd=0 门控（E7）→ 波动（E8/E9）。每组前提示限帧、跑动时做什么；结束自动 `df_99`。判据见 `docs/RUN_PLAN_ROUND11_2026-11-29.md` |


| `df_63_suite_r12.bat` | 多种 | **一键跑完第十二轮 7 组**（约 22 min；`DF_SKIP_STEPS=1` 跳过 V6/V7） | **验证 pframe 修复**（不是算法改动）：V1/V2 = 55 固定（新/旧口径，期望换档 22→0）、V3/V4 = 50 交付配置（6→0–2）、V5 = `--df-pframe` 门控（越界 ≤3 且出现 `distrusting it for this session`）、V6/V7 = 台阶（上一轮缺的两组）。判据用 `dynamic_frame/scripts/df_rate_check.py` 一条命令给出 PASS/FAIL，见 `docs/RUN_PLAN_ROUND12_2026-11-29.md` |
| `df_64_switch_cost.bat` | **50** | **`--df-force-k-cycle 2,3,4000`**（dev），180 s（**R13：恒定速率下量切档代价**） | 正常策略下 k 只在速率变化时动，所以"切档 ±2 s"里永远混着场景变化（`replay_gate.py` 因此判 G2a N/A）。这组用 dev 开关每 4 s 强切 2↔3 → 约 22 次**速率不变**的切档，作为 `timeline.py` 切档模型的标定集。日志必须有 `df k-cycle: forcing k 2<->3 every 4000 ms`；限帧必须保持 50（否则游戏自身速率在动，标定失效）。判据：`df_switch.py` 的 `first_clean`、`alt` 前后、`K_interp_call_us` |
| `df_65_dyn_normal.bat` | **50** | 动态场景（0–60 开车 / 60–120 战斗 / 120–180 开车），probe 2 s，180 s（**R13-A：动态基线**） | 求真实速率剖面（给 `timeline.py --trace`）与基线 alt/hold。**必须不切窗口、走完三段**；与 `df_66` 同存档同路线同时序 |
| `df_66_dyn_kcycle.bat` | **50** | 与 `df_65` 完全相同 + **`--df-force-k-cycle 2,3,4000`**，180 s（**R13-B：同一场景里的切档代价**） | 同一动态场景里 ~22 次切档。与 `df_65` 做差分：`df_switch.py --pair A B` → `cost(t) = alt_B − mean(alt_A | 同 k、同 I_game 桶)`，只统计切档 ±2 s。这是第一次把"切档代价"与"场景变化"分开 |
| `df_67_suite_r14.bat` | 多种 | **一键采集（第十四轮，约 16 min）**：P1 `df_65`/`df_66` 成对（动态场景，B 只多 `--df-force-k-cycle 3,4,4000`）→ P2 `df_36` → P3 `df_38` → P5 `df_44`/`df_45`；全部带 `--df-trace`，每组跑完自动校验日志里是 `dynamic_frame 0.1.17`（否则告警：trace/probe 字段可能缺） | 需要 0.1.17；`DF_SKIP_PAIR/DF_SKIP_STEPS/DF_SKIP_QUALITY/DF_DRYRUN` 可裁剪。结束后自动 `df_99` 并打印仓库侧的三条分析命令。判据见 `docs/DATA_PLAN_2026-11-29.md` |
| `df_68_suite_r15.bat` | 多种 | **一键验收（第十五轮，约 10 min）**：Q1 `df_44` → Q2 `df_45` → R1 `df_36`，全部带 `--df-trace`，每组跑完自动校验日志里是 `dynamic_frame 0.1.18` | 验证 **0.1.18 的画质 L2 两处修复**：Q1 期望恰好一行 `df ladder: skipped (1x not allowed)`、`K_fg_off=0`、`F_xn=3.00`、`K_k_switches` 不增；Q2 期望 `df 1x:` ≤2 次/分钟、`L2`/`L2 exit` 成对；R1 回归 0 换档、`hold3` ≥98%。`DF_SKIP_Q2/DF_DRYRUN` 可裁剪。旧版 0.1.17 的接口同样是这三组（`df_67` 里的 P5），但要复跑 R14 基线请用 `df_67` |
| `df_69_stale_probe.bat` | **50** | T4-Q1：先 60、**第 20 s 手动改 50**，180 s，探针 5 s | **R16 的核心验收**：改限帧后换档 **≤1**、`F_xn=3.00`、`hold3 ≥98%`、`K_f_avail_hz≈50`、`K_capped=1`、`trial(result=2) ≤1`。无效：无 `kind=probe`、`K_epoch≠0`、版本不是 0.1.22 |
| `df_72_limiter_drop.bat` | **60** | T4-Q4：限帧 60 → **第 15 s 改 55**，探针周期 30 s（故意错过），120 s | `K_underfill` 先为 1，**≤8 s 回 k=3**，换档 ≤1、之后 out ≥117。场景跑不满 60 则无效 |
| `df_74_limiter50.bat` | **50** | R30-A3a：限帧 50，120 s，探针 8 s（单场景） | 0 换档、content ≈120（40×3）、`K_underfill=0`；出现 `df aimd:` 即为缺陷 |
| `df_75_limiter55.bat` | **55** | R30-A3b：限帧 55，120 s（**k=3 与 k=4 的取舍点**） | ≤1 次换档；记录最终 k：k=3 → 110（55 基础）/ k=4 → 120（30 基础）；加 `--df-aimd-low=0.90` 可强制 k=3 做对照 |
| `df_76_limiter59.bat` | **59** | R30-A3c：限帧 59，120 s（k=2 边界下方） | ≤1 次换档、之后 content ≥117、不得 2↔3 循环 |
| `df_78_sup_aimd.bat` | **60** | R30-A2b：默认 AIMD，120 s，同 df_77 路线 | 换档 ≤ df_77；content 均值 ≥ df_77；`bound_by` 只出现 `aimd_up`/`aimd_down` |
| `df_81_heavy_static.bat` | **关闭** | R42-H1：GPU ≥90% 负载、静止场景，120 s | `K_game_gpu_pct ≥ 90`；0 换档；content ≥0.90·C_eff 占 ≥95%；`K_vb_miss ≤1/10 s`；`K_pace_idle=0` |
| `df_82_heavy_sweep.bat` | **关闭** | R42-H2：同负载，固定路线让输入率自然漂移（60→40→30→45），180 s | ≤3 次换档且单调；每次换档后 3 s 内 content 回到 ≥0.90·C_eff；`bound_by` 只有 `aimd_*` |
| `df_83_heavy_spike.bat` | **关闭** | R42-H3：同负载、站定，第 30 s 转向重景 8 s 再转回，120 s | ≤2 次换档（上去 1 次、回来 1 次）；尖峰期间 content <0.90·C_eff ≤3 s；之后不振荡 |
| `df_84_heavy_near120.bat` | **关闭** | R42-H4：负载调到“卡刚好能到 110–120”，120 s | 不得 2↔3 抖动；若卡只能 ~55，则应稳定在 k=3、content 120 |
| `df_85_heavy_fgcost.bat` | **关闭** | R42-H5：**4K 输出**（我们插值最贵）+ 静止，120 s | `K_game_gpu_ms − K_game_gpu_only_ms > 1 ms`；出现 `df gpu: k=... refused` 之后 k 稳定不抖 |
| `df_86_beat_fixed.bat` | **关闭** | R55：非 VRR 分数平均（`--df-beat`）。同 df_81 路线/限帧，120 s | 对比 df_81@0.1.57：`K_hold_frames`/`K_frozen_ms` → 0（当时 1 批/s、25 ms/s）；`K_rep_exact_pct` → 0（当时 2.5%）；`K_beat_n` 只有 3/4 且比例 ≈16:1；`K_interp_switch_us_max` 是"逐批换 interp 到底贵不贵"的判决数；输出必须仍是 118–120 |
| `df_87_kpin.bat` | **关闭** | R56：非 VRR **输入优先**（`--df-k-pin`）：k=round(C/f_cap)，两个 k 控制器都停，beat 不参与 | `K_k_credit` 全程 3；`I_game_ms` 25–28.6（35–40 fps，游戏不被掐）；`K_game_gpu_pct` 80–90%；`K_rep_exact_pct` ≤3%；`K_interp_switch_us_max`=0 |
| `df_88_vrr.bat` | **关闭** | R59：**VRR**（先开显示器 OSD / AMD FreeSync / Windows VRR，且只留 AMD 那一路输入）+ `--df-k-pin --df-pace=vrr --df-vrr-min=120 --df-vrr-max=48` | `K_pace_mode=1`；`K_pace_period_ms` ≈25–29 且在**浮动**（不是恒定 25.000）；**`K_hold_frames → 0`**；`K_rep_exact_pct → 0`；`K_vb_miss ≤1`；`K_k_credit=3`；`I_game_ms` 25–28.6 |
| `df_89_baseline.bat` | **关闭** | **R63：默认值验收**。与 df_88 同路线/同设置，但**不传** `--df-pace` / `--df-k-pin` / `--df-vrr-min` / `--df-vrr-max` —— 0.1.66 起默认就是 VRR + k-pin + auto 窗口 | 与 df_88 逐列一致：`K_pace_mode=1`、`K_k_pin=1`、`K_k_max=0`、`K_vrr_min_hz=120`（auto = 当前面板刷新率）、`K_vrr_max_hz=48`、`K_hold_frames=0`、`K_rep_exact_pct=0`、`K_k_credit=3`、`k_switches=0`、`I_game_ms` 25–28.6。**0.1.67 追加**：`K_probe_starts` 合计约 6（不再是 14）、`K_probe_interval_ms` 会到 20000、`K_k_pin_holds=0`（稳态）、`credit timeout` 约降一半；hold/distinct/k/gpu 不变 |
| `df_90_probe_step.bat` | **60→55** | **R64 S1：探针退避 / TTL（限帧台阶）**。0–90 s 限帧 **40**，**~90 s 手动改 30**，180 s | `K_probe_interval_ms` 到 20000、`K_probe_starts` 合计 ~8–10；`K_f_cap_src` 全程 1；`K_f_cap_age_ms < 35000`；~110 s 时 `K_k_credit=4`（30×4=120）、`k_switches=1`；`hold/rep=0`。40 fps 时 k=3，探针才允许（k=2 按设计不探针） |
| `df_91_boundary_round.bat` | **34** | **R64 S2：3/4 边界、默认纯 round（band=0）**。限帧 33 固定、`--interp 2` 从 k=3 起，120 s | 启动 k=3，探针后 round(120/33)=4 → `K_k_credit=4`、`K_k_pin_holds=0`、`K_distinct≈120`、`hold/rep=0`。这是 df_92 的对照 |
| `df_92_boundary_band.bat` | **34** | **R64 S3：边界实验（`--df-k-pin-band=0.20`，opt-in）**。限帧 33 固定、`--interp 2` 从 k=3 起，120 s | `K_k_pin_holds>0`、`K_k_credit=3`、`k_switches ≤ df_91`、`K_distinct≈99`（用输出换稳定，**不是默认**）；`hold=0`。distinct 若仍 ~120 说明 band 没生效 |
| `df_93_vrr_spike.bat` | **60** | **R64 S4：重景尖峰与恢复**。限帧 **40**（k=3），**~30 s 进重景到 ~30 fps 8 s** 再回原视角，120 s | 尖峰内 `K_underfill=1`（≥2 窗）、`k=4`；回轻景后 **≤20 s 回到 k=3**、`k_switches≤2`；`hold/rep=0`；`K_distinct` 中位 ≥115 |
| `df_94_idle_menu.bat` | **60** | **R65 S5：consumer FG 门控**。限帧 **40**；0–30 游戏、**30–60 游戏菜单**、60–90 游戏、90–120 菜单，120 s | 菜单期间 `K_fg_gate=1`、`K_gate_frames>0`、`K_gate_enters≈2`，`K_distinct` 接近游戏速率（**不应再有 10 s+ 冻结**）；`K_layout_changes` 记录 render 尺寸变化（>0 且伴随黑闪 = DLSS 预设/DRS 切换）；加载阶段 `K_floor_frames>0`/`K_vrr_floor_hz=60`（0.1.69 VRR 地板）；0.1.70 的 P2 加载安全模式：`K_sys_cpu_pct>90`、`K_loading_safe=1`、`K_1x_mode=1`、`K_safe_frames>0`、`K_distinct≈60`（固定 60 Hz），CPU<75% 后退出；`--probe-colour 240` 的 `BLACK CAPTURE` 区分“游戏自己是黑的”；恢复后 `K_fg_gate=0`、`hold/rep=0`、`k=3` |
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
| `--df-rate-est median` | 跨度 | **v0.1.10**：输入速率的估计器。默认用 16 个输入帧的**时间戳跨度** `(n−1)/Δt`（±0.34% @55 fps）；加这个开关回到 1 ms 中位数（±2.7%，A/B 用） | `df rate est: input=timestamp-span(16)` / `input=median-16` |
| `--df-trace` | 关 | **v0.1.15**：把共享环里**每次发布**写成 `trace.jsonl`（`t_ms, pub_ms, wait_us, k, pending`）。这是唯一能按帧分开"游戏帧时间"与"我们加的等待"的探针；模型 `timeline.py` 的标定就用它 | `trace.jsonl` 行数 ≈ 发布数（40–90/s） |
| `--df-force-k-cycle a,b,ms` | 关 | **v0.1.14（dev）**：每 `ms` 毫秒在 k=a/b 之间强切（不参与裁决）。只用于**量切档代价**（`df_64`/`df_66`） | `df k-cycle: forcing k a<->b every …` |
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

**波动组（`df_42` / `df_43`）改用一条命令**：`df_wave.py` 把「探针散布 / 换档率 /
`f_cap` 抖动 / 帧级 slip」四件事一次算完并给判定（判据表见
`docs/RUN_PLAN_ROUND9_2026-11-28.md` §3）：

```bat
python dynamic_frame\\scripts\\df_wave.py "<collect 目录>"          rem 传 collect 目录或 metrics\\<stamp>
python dynamic_frame\\scripts\\df_wave.py "<collect 目录>" --json   rem 机器可读
```

它复用 `df_smooth.py` 的帧级口径，不重复实现 slip：

```text
probe   WAVE  n=22 every 8.1 s  p50=54.40  min=43.20  max=62.30  max/min=1.44
k       PASS  0.06 switches/s (11 in 179.0 s, 10 reversals, 2->3/3->2/...)
f_cap   p50=53.60  range 43.20..62.30  21 jumps  11 reversals (0.06/s)  src probe 180
slip    k=2  0.00 /s (perfect 100.0%, hitch 0.00 /s, 5 s)  -> PASS
```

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

---

# 0.1.80 组（R73–R77）：FG 门控状态机 / 显式 fg_enabled / 1X / 无边框

本组脚本对应 consumer **0.1.80** 与 fakerFG/producer **api v5**。顺序：

| 脚本 | 时长 | 需要游戏 | 目的 |
|---|---|---|---|
| `df_95_default_vrr.bat` | 120 s | 是（DLSS SR+FG ON） | 默认形态（VRR+k-pin+arrival-driven），菜单/加载各一次 |
| `df_95_lowvram.bat` | 120 s | 是 | 低负载对照：`--no-upsample --df-k-max=3` |
| `df_95_up4k.bat` | 60 s | 是 | 复现：`--up-target output` 强制 4K 重建，预期 DEVICE LOST |
| `df_95_fixed.bat` | 120 s | 是 | 固定刷新 A/B（`--df-pace=fixed`）：区分“VRR/LFC 闪”与“DWM 合成闪” |
| `df_96_1x_osd.bat` | 90 s | 是 | 1X 通道 + OSD 直观验收（菜单里应是 `x1 1X OFF`，不是 `x3`） |
| `df_96_cap.bat` | 120 s | 是 | **v0.1.99 能力区间验收**：`K_cap_*` / I2（busy≤period）/ 探针降扰；跑完用 `df_98` |
| `df_97_vrrfill.bat` | 120 s | 是 | **v0.1.130 VRR 输出模式**（`--df-out-min=0.85`）：DLAA 应稳在 x3、Quality 应落到 x2；验收按 `k·f ≥ 0.85·C`。场景顺序：DLAA 40 s → Quality 40 s → DLAA 40 s |
| `df_97_vrrfill_nobp.bat` | 97_vrrfill + `--df-no-bp`（**完全关闭反压**）：用来验证"固定倍率 FG 的基础管线本来就该正常" |
| `df_97_vrrfill_gate.bat` | 97_vrrfill + `--df-no-bp`：**反压关闭、由消费者侧 slot gate 抽帧**（游戏不被阻塞，用于低负载场景） |
| `df_97_vrrfill_tag.bat` | 97_vrrfill + `--fg-debug-tag-interp`（给插值帧打角标：用来肉眼判断卡顿帧是插值帧还是基础帧） |

| `df_97_fill120.bat` | 120 s | 是 | **v0.1.130 贴满模式**（`--df-fill-panel`，out_min=1.00）：k 会高一档（DLAA→x4、Quality→x3），用于与 `df_97_vrrfill` 做 A/B |
| `df_97_cpu45.bat` | 120 s | 是 | **v0.1.134 CPU/限帧绑定判别器**：限帧 45 → `free_period=22.2 ms` → `c=max(w,free)=22.2` → `K_df_k_opt=3`（不是 2）、`K_df_out_hz≈117-120`，且**不该**再出现每 60 s 一次的 `up aborted`/`down-revert`（0.1.133 及以前的 D3 缺陷）。若停在 k=2 而 `K_df_free_ms≈22`，看 `K_cap_free_age_ms` 是否 <2000 |
| `df_97_fault_drill.bat` | 45 s | 是 | FAULT 演练（`--df-fault-present-ms=50 --df-fault-retry=3000`） |
| `df_98_verify.bat` | — | 否 | 核对最新一次日志 + metrics + 游戏侧日志，输出 PASS/FAIL |

## 0.1.80 第一轮（2026-12-01 04:28，df_95）实测结论 —— 先看这里

只产出 **15 s** 有效数据，之后整段无效。决定性的三行：

```text
[lock] --upsample: reconstruction targets 3840x2160          <- --up-target render 没生效
[lock] local input copy FAILED hr=0x887A0005 (format=10 2560x1440)   <- DEVICE_REMOVED
[lock] consumer DEVICE LOST ...
```

- **AMD 消费卡被移除**（DXGI_ERROR_DEVICE_REMOVED），不是门控逻辑错。
  0.1.75 的日志（03:19）里也有同样的三行 → **不是 0.1.80 引入的**。
- 之后每次 Present ~1 s（`present=1002 ms`），0.1.80 还照样跑满 120 s → 那 2 分钟
  “1.3 fps 的数据” 看起来很像“黑屏闪烁”，其实是死掉的设备。
- 门控本身是**对的**：`K_fg_flag_valid=1`、`DF gate: ... game DLSS-G flag = on/off`、
  `FSM RUN -> FAULT`、`XeFG disabled (FSM FAULT)` 都按设计发生了。

0.1.81 的两个修复（本部署已包含）：

1. `--up-target render` 真正指向**流尺寸**（2560x1440 = 超分输入分辨率）；
   它以前等于 `frames[].render_w`，而 producer 把那个字段填成了 **DLSSG 输出**尺寸，
   所以这个 pass 一直在做 4K 重建。现在会打印
   `--upsample: pair already at the render size (2560x1440) - skipping the 4K rebuild`。
2. `DEVICE_REMOVED/RESET/DRIVER_INTERNAL` = **立即终止**（`consumer DEVICE LOST ...`
   + `hard_exit`），metrics 增加 `K_device_lost`。不会再产出 2 分钟垃圾。

**建议顺序**：`df_95`（现在应为低负载路径）→ `df_98`；若仍有 DEVICE LOST，
跑 `df_95_lowvram`（`--no-upsample --df-k-max=3`）→ `df_98`；需要确认因果时跑
`df_95_up4k`（`--up-target output`，预期 DEVICE LOST）。

## 0.1.82：黑屏闪烁（窗口/DWM 合成）修了什么

`df_98` 在 0.1.81 的日志上会直接报出三条（说明这三条确实是当时的现场）：

```text
[FAIL] the overlay is WS_EX_LAYERED ... -> VRR flicker
[FAIL] the overlay was hidden/shown during the run ... -> flash
[FAIL] fakerFG still REPLACES the title swap chain (old build, or OwnSwapchain=2)
```

0.1.82 的对应改动：

| 问题 | 改动 |
|---|---|
| `--overlay-layered` 在默认 CAPTURE 里 → 分层窗口只能被合成 | 从 `df__env.bat` 默认里删除；打开时打印“这就是黑闪机制” |
| OSD 是 overlay 之上的第二个 topmost 窗口 | **VRR 下默认不建 OSD**；`--osd` 显式打开（只有 `df_96` 用它） |
| 空闲 >250 ms `ShowWindow(SW_HIDE/SW_SHOW)` | 默认不再隐藏；`--overlay-hide-on-idle` 为 A/B |
| 每 400 ms 把游戏窗口挪到 overlay 下面 | 只“抬起 overlay”（被挡住时，2 s 限流，1X 里不做） |
| 生产端把标题的链**替换**成 libxess 链 | capture lane 改为 `xefg_capture_attach()`：原样建标题的链、只挂钩子；新链会重新挂 → **关光追/改画质后 FG 能恢复** |

跑完 `df_95` 后看这几条（`df_98` 会自动核对）：

- **不应出现**：`--overlay-layered`、`overlay hidden`、`WS_EX_LAYERED`、`OUTPUT FRAMES MISSING`；
- **应出现**：`OSD suppressed under VRR`（如果没有 `--osd`）、
  `z-order: overlay stays above the game`、fakerFG 日志的
  `capture lane - the title keeps its own swap chain ... (hooked, not replaced)`。
- 关光追实验：改完设置后 FG 应能在下一次进/出菜单后恢复，不需要重启游戏。

## 0.1.83：两个决定性发现（2026-12-01 04:56 的 df_95）

**1) 灰/黑闪的直接原因是我们自己的脚本配置**：`df_95` 继承了 `df_94` 的 `--mode 4x`
（固定 4x + 把输入锁到 120/4 = 30 fps）。你关光追后游戏跑到 78 fps，于是：

```text
mode: fixed 4x (output = input x4; lock input = panel Hz / 4)
game clock: in 77.6 fps target 30.0 fps OVER -> kept=35 dropped=53 (60.2%)
out: presents=43 expected=160 vblanks=139 <== OUTPUT FRAMES MISSING
```

60% 的帧被我们自己丢掉、每批却还要 XeFG 出 4 张 → 送给面板的是一条忽快忽慢的流。
0.1.83 的 `df_95` 改成真正的基线：`--df-pace=vrr --df-k-pin`（**不带 `--mode`**），
让 k-pin 按实际帧率选 k（78 fps → k=2）。`df_95_fixed` 保留固定刷新做 A/B。

**2) 四角白点 = 你看到的是“游戏自己的窗口”**，不是我们的画面：

- 我们的画面里 repair 是开着的：`convert marker repair constant = 1`、`marker repair: ON`；
- 只要游戏窗口跑到 overlay 上面，看到的就带 marker 的原始帧（而且两个不同帧率的可见
  窗口交替 = 闪）。0.1.82 为了减少 DWM 抖动把“把游戏压到 overlay 下面”去掉了 —— 0.1.83
  恢复它（2 s 限流）并每 5 s 打印真实邻居：
  `z-order: overlay=... prev=... next=... game=... topmost=1`。

诊断白点最快的一步（不改代码）：把 `marker_disable.on` 放到游戏 exe 旁边再启动 ——
那是 fakerFG 自带的 marker 总开关。若白点消失 → 白点就是我们的 marker；若不消失 →
白点来自游戏本身。用完记得删掉（删掉之前 FG 无法配对）。

**跑法（0.1.83）**：`df_95`（VRR 基线）→ `df_98`；若仍闪，跑 `df_95_fixed` 对照：
固定刷新不闪、VRR 闪 → 面板 LFC/背光；两者都闪 → 仍是 DWM 合成（看 z-order 日志）。

## 0.1.84：**运行期间已经不闪了**；剩下的闪是“退出后控制台在前台”

05:08 的 `df_95`（0.1.83）实测：从开始界面 → 加载 → 进游戏 → 菜单 → 切 DLSS 档位，
**全程没有黑闪**。日志同时证明我们的 overlay 拿到了 independent flip：

```text
z-order: overlay=0000000000090DD0 prev=...0F0DB6 next=...260DDC game=...0F0DBC topmost=1
convert marker repair constant = 1 / marker repair: ON
out: presents=80  expected=80  vblanks=156          <- 后半段 k-pin 到 2 之后
```

用户实测的另一半：**consumer 退出后，只要不关那个 cmd 窗口就继续闪；关掉终端就恢复**。
原因是控制台窗口在前台、盖在游戏的 borderless 全屏窗口上 → DWM 必须合成 → 面板离开
independent flip → 黑闪。0.1.84 两个改动：

1. `hard_exit` 里调用新的 `restore_game_foreground()`：退出前把游戏窗口抬回前台
   （`SetForegroundWindow` + `BringWindowToTop`，带日志）。控制台自然落到它后面。
2. `df__run.bat` 在 `pause` 之前用 `AppActivate` 激活游戏窗口（consumer 崩了也管用）。
   提示语改成 “alt-tab back for this console”。

另外：这批日志显示 `--unlock-mfg` 不带 `--mode` 时会默认 4x，开头 30 s 仍丢 60% 的帧
（`kept=35 dropped=52`），并在 k-pin 纠正到 2 时吃了一次 25 ms 的 `SetNumInterpolatedFrames`
切换。脚本统一加了 `--interp 3 --interp-start 1`（容量 4x、起步 2x）。

**验证**：跑 `df_95` → 结束后**不要**手动关终端，看黑闪是否停止（日志里应有
`--run-sec reached: game window brought back to the foreground`）；游戏里再切一次 DLSS
档位，FG 应能继续（`capture lane - the title keeps its own swap chain` 会再出现一次）。

## 0.1.86：DLL 全关 + 真 nvngx = 不闪 → 把两条嫌疑拆成可判定

你的对照实验（三个 DLL 全 `.off`、恢复真 `nvngx_dlssg` → 启动游戏 + 窗口叠加**不闪**）
说明闪烁与“我们的 DLL 在游戏进程里”有关，不是纯 Windows 行为。

0.1.86 两件事：

1. **没有 consumer 时 Present 钩子纯透传**：`xefg_before_present()` 先查
   `consumer_present_event()`，没有就 return —— 不再 publish、不在游戏队列写 GTS 时间戳、
   不画 marker。日志：`no consumer attached - Present hook is a pure pass-through ...`。
   于是“只跑游戏”就等价于原生 DXGI；它若仍闪，就与我们的 Present 钩子无关。
2. **`nvngx_dlssg_real.dll` 已保存**（7.5 MB 真插件，部署时不会被覆盖）。
   `nvngx_dlssg.ini` 的 `FgBackendOurs=0` 让我们的 proxy **纯转发**给它。

| 组 | dxgi/fakerFG | nvngx_dlssg | FgBackendOurs | 说明 |
|---|---|---|---|---|
| A | 关（`.off`） | 真插件 | — | 基线：已验证不闪 |
| B | 我们 | proxy + real | 1 | 现状（我们全在） |
| C | 我们 | proxy + real | **0** | 我们的 Present 钩子 + **真 FG** |
| D | 关 | proxy | 1 | 假 FG、**没有**我们的 dxgi 钩子 |

判读：**C 闪 / D 不闪 ⇒ 我们的 Present 钩子**；**C 不闪 / D 闪 ⇒ 假 FG 车道**
（游戏相信 FG 已开，于是走它自己的 FG 呈现路径）。每组只需：改文件/改一行 ini → 启动
游戏（不跑 consumer）→ 在游戏上放一个窗口 → 看是否闪。

## 0.1.87：为什么 df_95 进不了 FG + 黑闪的触发条件

05:29 那次会话（0.1.86 确实在跑：`producer ... api v5`、`capture lane ...`）：

```text
sl: SetOptions mode=0 frames=1 ...          <- 游戏报告 DLSS-G off（mode=0 = eOff）
sl: present fallback publish #1 render=2227x1253 ...   <- 菜单/加载画面
producer: no consumer present - transport idle, no mapping/heap created
```

- **进不了 FG 的真实原因：游戏当时没有“要”FG。** 菜单里“帧生成=开”只是设置；CP2077
  只有在**读档进游戏之后**才 `SetOptions(mode=1)`。没有 DLSS-G record，producer 就不会
  创建共享邮箱（transport 是**第一条 record** 才建的），consumer 只能等 10 s 超时。
  **所以 df_95 必须在“已经读档、人在游戏里”时启动/运行。**
- **这次叠加窗口不闪，是因为这次 FG 是关的**：FG off 时游戏走普通呈现，不闪；
  三次实测合起来 = “游戏以为 FG 开着 + 我们的假插件 + 有窗口压在上面”才闪。

0.1.87 先补证据：`hk_present/hk_present1` 记录标题的 `(sync, flags)`（前 8 组去重）：

```text
xefg: Present(sync=0, flags=0x0) no-vsync-wait
xefg: Present(sync=1, flags=0x200) ALLOW_TEARING
```

下次 **in-game、FG 开**的日志里如果看到 `sync=0`，修法就是在“窗口被 DWM 合成时把 Present
钳到 sync=1”（FG-on 的 ForceVsync 回退）—— 这正是真插件替游戏做的事。







**部署前提（一条都不能少）**

1. 游戏完全退出后再 `deploy_cp2077.sh`（否则 DLL 被锁，别名校验会失败）。
2. 本次必须**同时**更新游戏侧的 `fakerFG.dll / dxgi.dll / nvngx_dlssg.dll /
   xess_mfg_producer.dll`（api v5 + `fg_enabled` 广播 + 无边框改写移除都在游戏侧）。
   只换 consumer 时 `K_fg_flag_valid=0`，行为退回 0.1.76 的“停发推断”。
3. 游戏内设置：**DLSS Super Resolution ON + DLSS Frame Generation ON**，
   窗口用 **3840x2160 无边框全屏**（FG 的 overlay 在真 FSE 下无法合成）。
   本组顺便验证：把游戏切到“全屏(FSE)”重启一次，日志应出现
   `keeping its own chain ... borderless rewrite removed in 0.1.80`，
   且不再有周期黑闪（这时没有 FG overlay，属于预期）。

**跑完先看这四行（`df_98_verify.bat` 会自动核对）**

```text
[lock] df FSM OFF -> ARMED -> ARMED -> RUN        # 状态机真的按 pair 走
[lock] XeFG enabled (FSM RUN)                     # 只在 RUN 里 SetEnabled(1)
[lock] df FSM RUN -> OFF (...) -> 1X passthrough  # 菜单/加载：OFF，pair 也停
[lock] --df-loading-60 / --df-loading-cpu= are retired (0.1.78)
```

metrics（`df_test\metrics\<时间戳>\windows.jsonl`）：

- 新增 `K_fg_state`(0=OFF,1=ARMED,2=RUN,3=FAULT) / `K_pair_work` / `K_fg_flag_valid` /
  `K_fg_flag` / `K_fg_flag_epoch` / `K_fault_enters`；
- 已删除 `K_sys_cpu_pct` / `K_loading_safe` / `K_loading_enters` / `K_safe_frames` /
  `K_pace_60`（`df_98` 会把它们仍存在当 FAIL）；
- 1X 窗口的 `k` 必须是 **1**（不是上一次 RUN 的 3/4）。

**OSD 对照**

```text
游戏内     120 fps   x3   FG         in 40.0 fps   gpu 1.2 ms   game 25.0 ms   mvN 96%  OK
菜单/加载  120 fps   x1   1X OFF     in 40.0 fps   gpu 0.9 ms   game 25.0 ms   pair 0/2
进游戏瞬间           x1   1X ARMED                                              pair 1/2
FAULT 演练           x1   1X FAULT                                              pair n/a
```

OSD 里 **1X 不显示 `in xxMB x.xG`**（没有跨卡拷贝，那些数会是旧值）。

---

## 0.1.90（R87）：黑闪的真正原因 —— "这张卡根本没有 FG 后端"

0.1.88 的规整确实生效了（日志里 `-> sync=1, flags=0x0`），但**闪没停**。然后两条决定性信息：

1. 游戏里**一开 FG，V-Sync 那一项直接变灰**（CP2077 的 FG 呈现模式强制关同步）；
2. 把 `dxgi.dll`、`fakerFG.dll` **全部 `.off`**，只留我们的 `nvngx_dlssg.dll`，
   不启 consumer、叠加任意窗口 —— **照样闪**。

第 2 条把责任从我们的钩子上彻底摘清：一个钩子都没装、只是"游戏相信自己有 FG"就足够闪。
用户的卡是 **3080 Ti**，本身不支持 DLSS-G —— 菜单里能开 FG 完全是我们的 cheat。于是因果链闭合：

```text
cheat 让游戏相信 FG 可用
  -> 游戏进入 FG 呈现模式（V-Sync 被强制关掉，菜单项变灰）
  -> 这张卡上没有真正的 DLSS-G 后端来接管那次呈现
  -> DWM 一合成（有窗口压在游戏上）就丢帧/黑闪
反过来：consumer 在跑 -> 我们的 overlay 是唯一的全屏 flip 窗口 -> 不闪
```

**0.1.90 曾经**把 FG 可用性挂到桥接存活上（`FgAvailableAlways=0`）—— 0.1.91 **撤销了这个默认**
（先开游戏、后开桥接才是直觉；伪装本身不该有前置条件）。现在它只是一个诊断选项，
默认的解法转向"让伪装更深"：

## 0.1.91（R88）：目标模型 = "DLSS-G 的 x1 自动挡"

```text
游戏侧（fakerFG，伪装 DLSS-G）：
  永远回答 FG 可用  ->  菜单能开         <- 这就是伪装的目的：拿到正确的 FG 输入
  不真正生成帧      ->  游戏照常渲染并呈现自己的原生帧（= 相当于 FG x1）
  但它必须和"没开 FG"完全一样地呈现      <- 目前还没做到（会闪）
消费侧（dynamic_frame，补帧端）：
  契约 = A(游戏侧 SetOptions 声明 FG on) ∧ B(消费端就绪)
  A∧B  -> 传输 MV/depth/colour + 插值 + 用 overlay 呈现
  否则 -> x1 直通（不插值；overlay 让位，游戏窗口自己呈现）
两端可以任意时刻启停：生产端永远在发布（x1），消费端随时进来把 k 从 1 升到 N。
```

**未解的那一步**：游戏在 FG 模式下到底改了什么，使它的呈现不能忍受 DWM 合成
（实测：我们的钩子全部 `.off` 也闪）。所以 0.1.91 加了**呈现链路 trace**，
把"FG 开"和"FG 关"两次运行 diff 出来：

```text
xefg: chain desc 3840x2160 fmt=10 buffers=3 effect=4 flags=0x840 refresh=0/0 windowed=1 (hooked)
xefg: ResizeTarget 3840x2160 refresh=120/1 format=0
xefg: SetMaximumFrameLatency(1)
xefg: SetFullscreenState(1, target=...) borderless=1 requested=0
xefg: present 78/s  sync0=78 tear=78 do_not_wait=0  dt 11..14 ms      # 每 2 s 一行
xefg: Present(sync=0, flags=0x200) ALLOW_TEARING no-vsync-wait        # 变化才记
```

顺手修的两个"看不见"的洞：

- `ResizeBuffers1` 原来挂在槽 **39**（越界，永远不会被调用）→ 改成 **36**。
  CP2077 是 D3D12，重建链走 `ResizeBuffers1`，所以以前 FG 开/关时的链重建我们一次都没看到；
- 新增 `SetMaximumFrameLatency`（槽 31）观察 + `chain desc` 变化记录：FG 模式很可能就是
  在"链的形状/延迟/目标模式"这几项上和 FG 关不同。

| 键（`fakerFG.ini`） | 默认 | 含义 |
|---|---|---|
| `FgAvailableAlways` | **1** | 1 = 永远回答 FG 可用（伪装本身，与启动顺序无关）；0 = 只在桥接在跑时回答（诊断） |
| `FgBackendOurs` | 1 | 1 = 我们回答/捕获 DLSS-G；0 = 纯转发给真 DLSS-G（A/B） |
| `FgTrace` | **1** | 呈现链路 trace（链 desc / Present 分布 / 帧率 / 帧间隔 / ResizeTarget / 帧延迟） |

`df__run.bat` 仍然传 `--wait-window=240`，所以桥接先起、游戏先起都能用。

离线：**1722 项全绿**（df_beat 194）。



> 历史条目提醒：以下 0.1.88–0.1.95 各段当时都把"闪"归因到插件侧。**最终结论见文末 ★：
> 黑闪来自 12 bpc 输出色深，与本插件无关。** 这些改动本身仍然是正确的修复（各自独立成立）。

## 0.1.92（R89）：日志里挖出的真凶 —— 720 次/秒的落盘在游戏线程上
你给的 A（FG 关）/ B（FG 开）两份日志里，`xefg_pause()` 的日志出现了 **82,702 次 / 2 分钟
（≈720 次/秒）**，而 `logf()` 是 `fprintf + fflush`（每行一次 WriteFile）。这条路径全部在
游戏的 **Present / Evaluate 线程**上。

来源（capture lane 里我们根本不在本进程生成帧）：

```text
DLSS-SR Evaluate  ->  xefg_tag_at_evaluate()  ->  tag_inputs() 必然失败
                    ->  xefg_pause(10)  ->  UpdateTarget+Deactivate + 一行日志
Present           ->  present_dispatch()      ->  SetPresentId 必然失败 -> 同上
```

`fg_output=Capture` 时这些 XeFG 调用**没有任何意义**（我们没有自己的链，也没有本地生成），
但它们每帧都在失败、每帧都在落盘。以 120 fps 算，每帧要额外做 ~6 次文件写 —— 这足以把
帧时间打散成 0/16 ms 的毛刺（`present 120/s sync0=240 dt 0..16 ms` 就是这个形状），
在 DWM 合成 + VRR 下就是肉眼看到的黑色闪烁。

0.1.92 的修法：

1. `present_dispatch()`：`fg_output != XeFG` 直接返回（不再 SetPresentId）；
2. upscaler lane：`harvested && provider_owns_output()` 才 `xefg_tag_at_evaluate()`
   （记录/publish 不受影响）；
3. `xefg_pause(frames, why)`：带原因（`tag` / `tag_eval` / `present_id_*` / `resize`），
   日志前 20 次全记、之后 1/600 抽样 —— 以后不会再出现这种风暴。

这同时解释了为什么"把 overlay 盖上就不闪"：闪的是**游戏自己的窗口**，overlay 只是把它
挡住了；也解释了为什么 D 组（只留我们的 nvngx_dlssg、dxgi/fakerFG 都 .off）照样闪 ——
`nvngx_dlssg.dll` 就是同一个二进制，这些代码路径同样在跑。

验证方法：重跑一次"FG 关 + 叠加窗口"，然后

```bat
findstr /c:"paused for" Cyberpunk2077_fakerFG.log | find /c "paused for"
```

应该只有个位到几十行（而不是几万行）；日志文件也不该再以 ~3 MB/min 的速度增长。

离线：**1740 项全绿**（df_beat 197）。

## 0.1.93（R90）：规整本身就是"不符合目标"的那一步 —— `ForceVsync` 默认改为 0
`_2A`（FG 关）/ `_2B`（FG 开）两份日志在 0.1.92 之后变干净了（274/323 行，`paused` 只剩
启动期 resize 的 95/119 次），但**还是闪**。干净日志里的硬事实：

```text
chain desc 3840x2160 fmt=24 buffers=3(关)/2(开) effect=4 flags=0x840 windowed=1
Present(sync=0, flags=0x200) -> sync=1, flags=0x0   (composite-safe 规整)
present 120/s  sync0=240 tear=240  dt ...（旧 trace 用 GetTickCount64，15.6 ms 量化，读数无意义）
```

关键推论：

1. **原版 CP2077 也是 `sync=0 + ALLOW_TEARING`、120/s，而且原版不闪**（DLL 全 `.off` 那一组）。
   也就是说"撕裂提交在 DWM 下必闪"这个前提是错的；
2. 剩下的唯一差别就是**我们把它改成了 `sync=1`**，而这条链带
   `FRAME_LATENCY_WAITABLE_OBJECT`（`flags=0x840`）—— 游戏用 waitable 做自由提交节拍，
   强行阻塞在 vblank 上会和它打架；
3. 更重要的是：0.1.88 的规整**违背了"x1 伪装"的目标**。目标是"游戏相信自己开着 FG，
   但呈现和没开 FG 一模一样"，而我们把它改成了"和没开 FG 不一样"。

所以 `ForceVsync` 默认改为 **0**（不碰 Present 参数）；`=1` 保留为诊断开关。
同时把 present trace 的时间戳换成 QPC 微秒（`dt` 以后是可解释的数）。

离线：**1741 项全绿**（df_beat 198）。

## 0.1.95（R92）：`FgOutput=Capture` 里把 XeFG 执行层**全部移除**
方向纠正（用户提出，正确）：既然目标形态是 **DLSSG 输入 + capture 输出**，插值发生在消费卡上，
那么游戏侧的 fakerFG 就**不该接入任何 FG 执行**，也不该改呈现语义。0.1.95 把这条做成硬约束：

**一个判据，五处短路**（`backend_xefg.cpp`）：

```cpp
static bool xefg_local() { return cfg().fg_output == FgOutputSink::XeFG; }
// xefg_pause / present_dispatch / before_present / xefg_frame_feedback / xefg_tag / xefg_tag_at_evaluate
// capture lane 里全部 return —— 不 tag、不 SetPresentId、不 pause、不 feedback
```

**观察者安装**（`fg_hook_swapchain_observer()`）：capture lane 只挂 4 个槽，且全部只读——

| 挂着 | 作用 |
|---|---|
| `Present` / `Present1` | 记录 + `xefg_before_present()` 发布；**参数原样转发** |
| `ResizeBuffers` / `ResizeBuffers1` | 记录尺寸；**flags 原样转发**（不再 `keep_flags`） |

**不再挂**：`SetFullscreenState` / `GetFullscreenState` / `GetFullscreenDesc` / `ResizeTarget` /
`SetMaximumFrameLatency` / `GetFrameLatencyWaitableObject`；不模拟 waitable、不做无边框改写、
不建 XeFG 上下文（不需要 libxess、GPU 零参与）。

于是游戏侧只剩三件事：**回答 DLSS-G 契约**（让它相信自己开着 FG，从而交出正确的
MV/depth/hudless/UI）、**采集并发布**、**什么都不碰**。日志里可以直接确认：

```text
xefg: observer hooks installed (4) on 000000A191ADB740 - presentation untouched
xefg: observer hooked Present / Present1 / ResizeBuffers / ResizeBuffers1
xefg: capture lane - the title keeps its own swap chain ... (observer hooks only, not replaced, no XeFG context)
xefg: chain desc 3840x2160 fmt=24 buffers=3 effect=4 flags=0x840 windowed=1 (observer)
xefg: present 120/s (panel 120 Hz) P=120 P1=0 sync0=240 tear=240 over=0 dt 8.30..8.40 ms hist &lt;4:0 4-6:0 6-9:240 9-12:0 ...
```

（`over=0` 表示没有超发；若它接近总数而面板是 120 Hz，说明游戏在自由提交超过刷新率，
那是"游戏内限帧没设"的信号，不是我们的问题。）

离线：**1747 项全绿**（df_beat 204）。

## ★ 结论（2026-12-01）：黑闪 = **12 bpc 输出色深**，与本插件无关

用户实测：显示器输出色深设为 **12 bit** 时，加载和游戏中都会"疯狂黑闪"；**改回 10 bit / 8 bit
立刻恢复**。这与我们做的任何改动都无关——它发生在 DXGI/DWM **之下**，所以：

- 我们的日志里永远看不到任何异常（present 参数、返回码、链形态全都正常）；
- "FG 开/关都闪""叠加任意窗口就闪""DLL 全 `.off` 也闪"这些相关性**全是巧合**：
  4K@120Hz + 12 bpc 已经顶到 DP1.4/HDMI 的带宽上限（DSC 边界），链路需要周期性重训，
  表现就是周期性黑屏；

**排查顺序（以后遇到"黑闪"先查这三条，再谈代码）**

1. NVIDIA 控制面板 → 更改分辨率 → **输出颜色深度 = 10 bpc / 8 bpc**（不要 12 bpc）；
2. 刷新率是否在链路能力内（4K 120Hz 在 DP1.4 上依赖 DSC，DSC 不稳就会黑闪）；
3. 关掉 VRR 做对照（面板/驱动侧行为）。

顺带记录本轮**真正修掉的三个 bug**（都和闪无关，但都是真问题）：

| 版本 | 问题 | 后果 |
|---|---|---|
| 0.1.92 | capture lane 里仍调 XeFG `tag`/`SetPresentId`，必然失败 | `xefg_pause` 落盘 **720 次/秒**（`fflush`），在游戏的 Present/Evaluate 线程上 |
| 0.1.95 | capture lane 仍挂着会改呈现语义的钩子 | 目标形态是"DLSSG 输入 + capture 输出"，游戏侧不该碰呈现 |
| 0.1.89 | `ResizeBuffers1` 挂在越界的槽 39 | D3D12 的 CP2077 重建链我们一次都没拦到 |

**仍然开放的一项**：`present N/s` 与 RTSS 读数不一致（我们数 160–237/s，RTSS ≤100）。0.1.97
已把 `Present` / `Present1` 分开计数并打出 `same=`，下次正常运行时看一眼那行即可确认是
"游戏双提交"还是"我们重复计数"——它是日志准确性问题，不影响画面。

## 0.1.98（R93）：marker 属于配对协议 —— 修掉"有叠加层但没 FG"

0.1.95 把 `before_present()` 在**函数入口**短路（`if (!xefg_local()) return;`），连每帧的
四角 **marker** 一起干掉了。而 marker 不是 XeFG 的执行，它是**配对协议**的一部分：消费端
靠它把 WGC 抓到的颜色和 producer 发布的 MV/depth 对齐。后果就是你看到的：

```text
[lock] pair miss (unreadable) - draining the publication window
[lock] colour/motion pairing unverified -> 1X this frame [pair=0 producer_mv=1 of=0/0]
[lock] df FSM OFF -> ARMED (pub=1 pair_run=0/2) -> 1X passthrough     ← 有叠加层，但 k 一直是 1
```

0.1.98 把判据挪到 marker **之后**：

```cpp
marker_probe_present();                                            // capture lane 也要画
if (!xefg_local() || g_ctx == nullptr || xefg_paused()) return;    // 后面才是 XeFG
```

真机结果（df_95，`95_default_vrr_20261201_082445.log`）：

```text
[lock] df gate: FG on -> pairing (game DLSS-G flag = on)
[lock] df FSM OFF -> ARMED (pub=1 pair_run=0/2) -> 1X passthrough
[lock] df FSM ARMED -> RUN (pub=1 pair_run=2/2) -> FG on
[lock] XeFG enabled (FSM RUN): SUCCESS / SetNumInterpolatedFrames(2) FSM RUN: SUCCESS
[lock] frame 5081 … presented=3 fg=1 SUCCESS
[lock] df credit: presented=4356 … k=3 q=1 sw=1 gap=34
xN: 3.00 × 97 帧（1.0 的段 = 菜单/加载的 1X）；pair=0 unverified 只有 5 次（FG 开关边界）
```

⇒ **双卡 FG 链路在"纯观察者"游戏侧形态下跑通**：门控（fg_enabled）→ 配对（marker）→
XeFG 在消费卡上执行 → k=3 稳定。

