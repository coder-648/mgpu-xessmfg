# 重写规划（Rewrite Plan）

> **开始落地**：新对话直接用 [`KICKOFF.md`](KICKOFF.md) 作为第一条指令；
> P0–P7 全部完成前不做真机测试（P8 需用户明确启动）。

本目录是 `mgpu_xessmfg` 的**唯一规划来源**：先有文档与契约，再有代码。
源码参照是 `lock_frame/`（基础管线）与 `dynamic_frame/`（管线 + 动态控制）；
新工程**不复制**它们的源码，只复刻逻辑并用测试证明等价。

## 近期交接（按时间）

- [`55_PERF_MATRIX_PLAN.md`](55_PERF_MATRIX_PLAN.md) —— 复现台矩阵与 perf 结论。
- [`56_ROUND_SUMMARY_2026-12-15_AND_2077_PLAN.md`](56_ROUND_SUMMARY_2026-12-15_AND_2077_PLAN.md) —— 2026-12-15 总结与 CP2077 真机方案。
- [`57_ROUND_SUMMARY_2026-12-16.md`](57_ROUND_SUMMARY_2026-12-16.md) —— **2026-12-16 本轮总结 + 真机测试交接**（lag0 重影修复、配对 v1/v2 + OF 降级、1X 纯显示/120Hz 全程上限、k 换档守卫、复现台结果与启动步骤）。
- [`58_WGC_LOWLAT_LANE_SUMMARY_2026-12-19.md`](58_WGC_LOWLAT_LANE_SUMMARY_2026-12-19.md) —— **2026-12-19 WGC 低延迟档 + capture lane 总结**（颜色/MV/DP 指纹验证、残影根因修复、lane/lowlat 默认、真机结果与后续）。
- [`59_ROUND_SUMMARY_2026-12-20.md`](59_ROUND_SUMMARY_2026-12-20.md) —— **2026-12-19~20 本轮总结**（动态尺寸、DLSS 切档伪影治理、plan v3 车道、切档重启 consumer、fg gate quiet window、已知问题与 PBZ(UE5) 测试交接）。
- [`60_OPTISCALER_SL_XEFG_UE5.md`](60_OPTISCALER_SL_XEFG_UE5.md) —— **OptiScaler `SL 输入 → XeFG 输出` 完整处理链（含 UE5 特判）**：引擎判定/相机源/UE 远平面 75000/tag.extent/帧号配对/mvecScale/flags，与本次 shim 对齐改动及 PBZ 验证观察点。
- [`61_RAW_DUMP_CHANNEL_AND_OFFLINE_REPLAY.md`](61_RAW_DUMP_CHANNEL_AND_OFFLINE_REPLAY.md) —— **原始 SL 数据集采集（消费端 dump）独立通路 + 校验 + 离线复现前置**：本轮 8 个根因与修复、dump 数据格式/环境变量/新游戏车道接入清单、`check_dataset.py` 校验、复现台首批 A/B 矩阵。
- [`62_PBZ_REPLAY_ARTIFACT_ATTRIBUTION.md`](62_PBZ_REPLAY_ARTIFACT_ATTRIBUTION.md) —— **PBZ 原始数据集离线重放伪影归因实验**：`run_pbz_replay_win.py` 执行器 + 前置(重建 fr_harness)、RAW_SL 0/1/2 + depth_inv + MV 符号翻反(MV翻反→严重边缘伪影) + transpose/jitter + JITTERED_MV 误开(掉 2X/卡顿) 的 9 组结果与结论。
- [`63_DUALGPU_ADAPTIVE_STATE_AND_NEXT.md`](63_DUALGPU_ADAPTIVE_STATE_AND_NEXT.md) —— **双卡链路自动 k / 动态自适应：当前进度与交接**：本轮完成、KSelector v2（贴顶C且k最小/即时输出估计/升保守降主动/校验撤销）、延迟按 k、切换反应链结论（限帧器 sleep/set_tick、XeFG count1↔2、pacer 相位）、未决问题与下一对话议程。
- [`64_DUALGPU_ADAPTIVE_DESIGN_AND_EXPERIMENTS.md`](64_DUALGPU_ADAPTIVE_DESIGN_AND_EXPERIMENTS.md) —— **双卡链路动态自适应设计与复现台实验**：目标函数/可行性域（k=保险倍数）、批原子与换档下界、无感三条件与破坏源、观测缺口、状态机 v3 草案、E1–E5 实验设计 + Phase-1/Phase-2 复现台结果（探针保留率≈0、k=2@60 复验 120Hz、动态输入/随机波动 HARNESS_HZ_RAND）。
- [`65_CHAIN_FEATURES_OPERATION_COST_TELEMETRY_AUDIT.md`](65_CHAIN_FEATURES_OPERATION_COST_TELEMETRY_AUDIT.md) —— **双卡链路特性/操作成本与反应时间/遥测埋点审计**：D1–D11 链路特性与设计覆盖评级、O1–O14 操作成本与生效延迟表（实测/代码/未知）、端到端反应时间预算、P0 埋点清单（事件时间轴/每批 trace/限帧器 trace/翻转级显示真值/execMs）、下一步顺序。
- [`66_DUALGPU_ADAPTIVE_CEILING_ALGORITHM_DESIGN.md`](66_DUALGPU_ADAPTIVE_CEILING_ALGORITHM_DESIGN.md) —— **双卡链路动态自适应帧上限算法设计**：硬约束/目标、两个独立能力估计器（供给 `F_tail`/消费卡 `exec(k)+ovh`）、可行域与 `k*` 选档、批计数状态机、双侧原子切换顺序与相位（pacer 格子+步长、限帧器保留相位/可中断）、失败证据门控、生命周期、参数标定（P0 trace）与实现顺序。
- [`67_DUALGPU_ADAPTIVE_CEILING_SUMMARY.md`](67_DUALGPU_ADAPTIVE_CEILING_SUMMARY.md) —— **双卡链路动态自适应帧上限：阶段总结与交付**：最终设计（CeilingSelector 状态机/估计器/证据门控）、配置与环境变量表、V1–V17 验证结论（计数器口径真值、prewarm、γ 与 slip 阈值、trigger 埋点）、已知问题与真机标定下一步。
- [`68_DUALGPU_CEILING_REAL_TEST_PLAN.md`](68_DUALGPU_CEILING_REAL_TEST_PLAN.md) —— **真机（PBZ）CeilingSelector 测试准备与步骤**：部署检查、`run_pbz_ceiling.bat` 四个 profile、T0–T5 测试矩阵、日志观察点（prewarm/trigger/slip/exec/flip）、通过门槛与回退方式、记录模板。
- [`69_DUALGPU_ADAPTIVE_CEILING_ROUND_SUMMARY_AND_LATENCY_HANDOFF.md`](69_DUALGPU_ADAPTIVE_CEILING_ROUND_SUMMARY_AND_LATENCY_HANDOFF.md) —— **本轮收尾总结 + 延迟问题交接**：CeilingSelector 最终算法/参数/ini 配置/部署状态、PBZ 与 2077 真机验证结论（含 GPU busy 探针、降档慢修复 V22b/V22c、白屏/抢前台修复）、遥测与工具、已知限制、下一对话延迟问题议程与回退。
- [`70_DUALGPU_REFLEX_TAKEOVER_LATENCY_PLAN.md`](70_DUALGPU_REFLEX_TAKEOVER_LATENCY_PLAN.md) —— **双卡链路 Reflex 接管与延迟优化方案（Step 0 观测已落地）**：N 卡渲染卡 + 游戏 Reflex 默认开启下的两级等待问题、`MGPU_REFLEX_LOG`/`MGPU_PCL_TRACE` 观测（reflex_sleep.csv / reflex_markers.csv / present_done）、三个判定点、Step 1 单一 owner + 最优相位（post/reflex 档）A/B 方案、Step 2 Reflex Sync/OSD、Step 3 WGC/DWM 等结构性残余。
- [`71_DUALGPU_LATENCY_ROUND_SUMMARY_AND_ASYNC_PRESENT_PLAN.md`](71_DUALGPU_LATENCY_ROUND_SUMMARY_AND_ASYNC_PRESENT_PLAN.md) —— **2026-12-22 延迟深挖本轮总结 + 消费端异步 prep/呈现方案（方案 A 已实现，复现台已验证，2077 待测）**：延迟口径（gen0 首帧变化 vs real）、WGC/GPU 尾段与低负载 A/B 结论、GetLatency/库呈现/XeLL 结论、新增 cap_fid/present sc 等指标、方案 A（消费端异步 prep/exec + 120Hz go 门控）/B（waitable 浅队列）/C（stream raw 颜色）与验收清单；§8 落地记录（`MGPU_OWN_ASYNC=1`、`flip_trace` 新列 `t_pcall_us/cs_ready_us`、`stage_record_own_async`/`own_record_b`/`present_slot`）；§9 复现台 A/B（depth1+棘轮关：legacy 3.2ms vs async 2.8ms pickup→gen0；**深交接深度=直接加延迟**，故 async 默认不改 `MGPU_PF_DEPTH` 且默认关棘轮）。
- [`72_CODEC_TRANSFER_OPTIMIZATION_HANDOFF.md`](72_CODEC_TRANSFER_OPTIMIZATION_HANDOFF.md) —— **编码/传输优化交接（2026-12-23）**：本轮最终代码/部署状态（双拆分、prefetch 收尾、marker 清理、埋点）、4K 基线数据、fr 编解码/传输实现与优化路线（P0 补测→P1 shader 微优化→P1.5 256/128B 对齐→P2 tile/predictor v3→P3 通道去相关）、独立 bench/复现台/真机验收流程。
- [`73_CODEC_BENCH_FAST_ITER.md`](73_CODEC_BENCH_FAST_ITER.md) —— **编码/传输快速迭代台（2026-12-23）**：`fr_codec_bench` 补齐 colour(R10)+`--define`+`--load-all`+manifest 生成器；三流 4K 基线（v18/PBZ/旧 2077）与双卡 GPU 时间；P0 ablation（固定开销占 encode ~62%，scan −14%、atomic −4%）；常量 tile 快速路径失败回退记录；**续作 §6：位宽扫描解析化（位流不变）—— encode barrier 15→6（NV −4~−7%）、decode barrier 18→7（NV/AMD 均 −18~−21%）**；**§7：端到端埋点 + 复现台实测**；**§8：2077 真机测试脚本与部署（含启动失败复盘修复）**；**§9：2077 首轮真机结果（fr/m3：col dec 3.5–3.9ms、pf miss 52/117、wall/sum 0.57、bytes 44.6MB/帧、pub_age~35ms）**；**§10：colour 按通道 v3（magic=0xA5，mode0+owner 打包+SWAR 解码）—— bytes 26.36→22.06MB（−16.3%）、enc/dec 0.27/0.20ms（NV 更快）**；**§11：MV 按 16-bit lane v3（magic=0xA6）—— 高运动帧 bytes 19.5→5.8MB（−70%）、decode −21~27%**；**§12：Depth(fp16) 码字改 f16 位型 —— 8.33→3.55MB（−57%），encode/decode 略快**；**§13：2077 真机三流 v3 复测 —— 总码流 44.8→28.1MB（−37%）、生产 GPU sum −41%、col dec −25%、pf miss 52→2；lat/pub_age +8~9ms 与 pres exec 两态待复测确认**；**§14：colour 通道去相关（R-G/B-G）—— colour 22.06→17.10MB（再 −22.5%），decode 不变、encode +~10%，按预期真机总码流 ~24–25MB（最初 −46%），已部署 CSO 待真机复测**；**§15：depth 例外位宽 17（`FR_EXC_BITS`）—— depth 3.55→3.01MB（−15.2%，速度不变）；colour/MV 逐值例外模式经估算/实测后否决（shared 原子直方图 +0.46ms/block，收益 −5.4%/−24% 不划算），最终 CSO=depth 例外17+去相关 colour+MV v3，已部署待真机复测**；**§16：v3 编码残差缓存（owner 打包不再重复计算）—— colour encode −34%、MV encode −39%，位流/字节不变，已重建 CSO 部署并过 harness/preflight，待真机复测**；**§17：真机复测通过 —— enc wall 4.92→4.24ms、三流码流 28.1→24.2MB/帧（最初 −46%）、pub_age 45.3→36.6ms、pres exec 回单态 8.44ms、pf hit 99.8%、exit=0/DEVICE=0；并给出渲染卡余量证据（lk=4 时限帧器 wait_avg=21.2ms）与 40×3 实验脚本 run_2077_inst_k3/c3（固定 k=3 / ceiling 起始 3），summary 增 lim/cap/k 诊断**；**§17.3：c3 未能降 k 的原因 = ConsProven 在 exec 遥测缺失时恒 false（每次升档后永久下不来，被 slipfast 推到 k=6）；已在 k_ceiling.h 放宽（无样本不否决，verify 兜底）并重建 vrr_host；c3 改 warmup=0，建议重跑 c3 + 直接跑 k3**；**§17.4：k3 真机 —— 40×3 供不到：in p50 36.2（仅 3/45 秒≥39）、限帧器几乎不睡（wait_p50≈0.4ms，GPU 99% 满载）、总帧 26.5~28.5ms（游戏~19-20 + 编码~6.5-7）、rpp 1.08~1.28 重复帧、满载时 enc wall 有 7 次 >50ms 尖峰（max 112ms）并把 pf miss 拉到 30%；结论本场景保持 k=4，要 40×3 需游戏降负载或编码再省 2~3ms/提队列优先级**；**§18：bench 拆解（pack 占 encode 22~27%，Store2/浮点倒数无收益，depth mode0-only +52~76% 否决）+ producer 三条 DIRECT 队列默认 HIGH 优先级（MGPU_TX_Q_PRIO=0 回退，已重编 producer DLL 部署并过 harness/preflight），待真机 A/B**；**§19：fr（HIGH 优先级）与上轮一致（120Hz 稳态 rpp=1.00，enc wall 4.30/sum 6.20，bytes 24.7MB）；输入延迟拆解 record→上屏≈82ms = record→publish≈4 + pub_age 38.5（≈1 批 33.3+5）+ 批内 3 插帧后真帧 Present 返回 +32.3 + 上屏 +6.5；指出 producer 发布比真帧上屏早约 2.2 批（多 1 批前视）+ 下一阶段串并行/时点方向（P1 相位对齐、P2 插帧逐张生成、P3 提前 acquire/prep、P4 按流 fence 解耦）**；**§20：P3 落地（depth2 交接 + latest-wins take_newest/discard + worker 0.8ms 精等消热转）——复现台 pub_age 17.7→2.6ms、take 0.9→0、out=120/rpp=1.00/exit=0；depth2 纯 FIFO 证伪（lat +24ms）；P2 流式逐帧已启用；P1 相位对齐已实现但 env-gated 默认关（P3 后相位已自然 JIT）；已部署 DLL/vrr_host、preflight OK，2077 脚本切 PF_DEPTH=2**；**§20.6：2077 fr 真机（depth2+latest）—— pub_age 38.5→23.8ms、wgc_cap 42→25、real-present spacing max 43→34.8（更稳），但 real_at_present 75.6→83.3（相位提前 ~6ms 致 publish→上屏变差）、col dec 5.9（与呈现重叠争用）；根因 Δfence≈24ms，已修正 P1 目标公式（下一个可赶上的边界−lead，lead=28ms 默认）并重编 producer DLL，待跑 fr_p1 验证**；**§20.7：fr_p1 真机成功 —— real_at_present 75.6/83.3→68.6ms、publish→Present 返回 70.9/78→61.2ms、ready−B −20→−5.6ms、enc/bytes 回正常、out 120.1/rpp 1.00/exit 0/pair 100%；代价 present p95 34.75 与输入率 29~31 抖动；新增 fr_p1b（lead=24ms）可再省 ~4ms**；**§20.8：fr_p1b 真机 —— real_at_present 68.5/68.6 持平、present p95 34.07（略好）、wgc_cap 23.7、pf miss 18、out 120/rpp 1.00/exit 0/pair 100%/无丢批；lead 24~28ms 同档，fr/m3 脚本默认已写 P1 lead=26ms；下一步 P1.1 自适应 lead**；**§20.9：m3(MAXLAT=3+lead26) —— real_at_present 64.0ms（最好）但抖动更大（ready−B 至 −33ms、1 次 52.8ms 间距尖峰、prep dec max 7.53ms）；out 120/rpp 1.00/exit 0/pair 100%；默认仍建议 fr(MAXLAT=4)**；**§21：P1.1 lead 自适应落地 —— DfSync 末尾追加 phase_pub_age_p50/n/gen，consumer 写 32 帧 pub_age 中位，producer lead=clamp(p50+3ms,6ms,min(tick−3ms,40ms)) 斜率限幅 ±80µs/帧；复现台验证 p50=2.9ms→lead 自动降到 6ms、out 120/rpp 1.00/exit 0；fr/m3 脚本改自适应，fr_p1/p1b 保留固定 lead A/B**；**§21.1：发现 2077 用 shimini 的 MGPU_LIM_WAIT_PHASE=reflex 路径，P1 之前只在 api_present(pre) 分支→真机从未生效（p1/p1b/自适应差异是相位噪声）；已把 P1/P1.1 抽公共函数并在 reflex 路径也调用（extra_off=EMA(wake→publish)），部署验证 harness OK，待重跑 2077 fr**；**§21.2：P1 进 reflex 实测 —— lead(pub_age 估算) 过估 ~12ms 致 ready−B −15.5/real 76.6 变差；根因 pub_age 在 depth2 下不等于 Δfence；改 ready-lead 闭环后复现台 lead 到 4ms 但 obs 不动（target 覆盖链路待查）；fr/m3 脚本暂回退为无 P1（P3+latest，real 68~69 最稳）**；**§21.3：QPC 绝对对齐调试 —— target 覆盖生效（after==tgt、落边界前 lead），但 obs 闭环在跨批错位时分层（ready−B 分叉 −32/−0.3ms）、lead 被推到底；结论：先做独立 Δfence 探针再启 P1，当前保持 P3+latest 稳定部署**；**§22：P1.1 v2 落地 —— consumer 独立 fence_probe 线程测 Δfence(p50/p90→DfSync)，producer lead=clamp(Δfence_p50+3ms,6ms,min(tick−3ms,40ms))；复现台 p50=2.45ms、lead=6000、ready−B p50 −1.81ms 单峰（无分叉）、120/rpp1.00/exit0；fr/m3 脚本重新启 P1 自适应，待 2077 真机验证**；**§22.1：2077 首测 —— 探针 Δfence≈22.0~22.5ms、wake→pub≈10ms，但 target 公式强制 nstep≥1 导致边界错位一拍（ready−B −24.3、real 84.2）；已修 nstep=0 对齐"即将到来的边界"，复现台恢复 ready−B −1.80 单峰/120/rpp1.00/exit0，待 2077 重跑**；**§22.2：nstep=0 后 2077 fr —— Δfence p50 20.8~23.2、lead 24~26 但 eff==lead（wake→pub EMA 丢失/归零）→ ready−B −13.9、real 75.6（仍不如无 P1 68.5）；已加 [phase-dbgR] 同钟绝对时间日志，下轮对齐定式**；**§23：放弃 P1（4 轮真机 68.5~69.2 vs 75.6~84.2 无改善，wake→pub 偏移不稳）；给出当前延迟账本：record→pub≈4、Δfence 22.3~22.9（游戏 GPU 尾+编码 4.3）、ready→B 5.9、批内 4 vblank（真帧第 4，B+32.1）、上屏+3.7 ⇒ record→photon≈69~73ms；消费者侧 exec/解码/copy 均不在关键路径或已隐藏**；**§25 / 74_HANDOFF：本轮定版总结（P1.2 PLL 生效：real_at_present 66.2ms、ready−B −2.6ms、pub_age 22.9、码流 24.4MB；长跑脚本 run_2077_long.bat / _long_m3.bat；PBZ/其他游戏交接见 74 文档）**；**§24：P1.2 —— reflex 路径直接对 publish 相位做 PLL（lobs=wrap(pres−pub,tick)，err=lobs−lead，delta=0.4err 限幅；pre 路径保留绝对目标），复现台 ready−B −1.78 单峰/120/rpp1.00/exit0，已部署并重新启用 fr/m3 的 MGPU_LIM_PHASE，待 2077 真机验证**。
- [`74_ROUND_HANDOFF_DUALGPU_LATENCY_AND_NEXT.md`](74_ROUND_HANDOFF_DUALGPU_LATENCY_AND_NEXT.md) —— **交接（2026-12-23）**：当前部署/指标基线/脚本地图（长跑脚本 run_2077_long/_m3）/回退开关/下一阶段（PBZ 与其他游戏真机）。
- [`75_MENU_ROLLBACK_AND_PRESET_SWITCH_CRASH_FIX.md`](75_MENU_ROLLBACK_AND_PRESET_SWITCH_CRASH_FIX.md) —— **stream 颜色真机两问题修复（2026-12-23）**：① 菜单开关后 FG 周期性回跳（colour-only 帧污染 `iv_in`/meter + `frame_colour_only` 不随批过河 + 菜单↔FG 边沿未复位 → 已随 `PrepSlot.colour_only`/边沿复位/采集间隔屏蔽修复）；② 切 DLSS 档位游戏崩溃（producer re-layout 与在飞 present/record 的 UAF + consumer stream 源缺重排处理 → 加 `g_tx_inflight` 护栏/等 GPU 静默/颜色源 `on_layout_reset`）；**§6（架构调整）**：按 FG 态开关 consumer（`fg_enabled=0`/无真帧 → exit 43，supervisor 等 FG 恢复重拉全新进程；42 切档重拉不变）+ 覆盖窗延迟到第一帧就绪才 show（启动无白屏）。
- [`76_FG_SUPERVISOR_ARCHITECTURE_DESIGN.md`](76_FG_SUPERVISOR_ARCHITECTURE_DESIGN.md) —— **顶层结构设计（2026-12-23）**：`FgGovernor`（fakerFG 内，游戏态权威）/`ProducerRuntime`/`ConsumerSupervisor`（常驻 `mgpu_console.exe`，用户意图/UI/worker 生命周期）/`ConsumerWorker`（`mgpu_vrr_host.exe --worker`）+ `FgLink` 共享通道 + **epoch** 边界（1X↔FG 显式时序、HELLO/READY/ACTIVE、旧 epoch 帧过滤、按 epoch 重置 producer/worker）；含 FgLink 草案、状态机、超时表、迁移步骤与现状对应关系。
- [`77_PROGRESS_HANDOFF_2026-12-23.md`](77_PROGRESS_HANDOFF_2026-12-23.md) —— **2026-12-23 进度总结与下一对话交接**：stream 颜色黑屏/raw 黑根因与修复（heap_.Reset、仅颜色 staging+CopyBuffer、q_col DIRECT、scene detour 调试）、插值帧重复/断层修复（colour_repeat 阈值、harness QPC 30fps、FgGovernor ACTIVE 门控）、正式环境口径纠正（run_2077_inst_fr：stream/fr_direct/async/stream_exec 等）与性能恢复（回退 MV/DP/UI staging、MV/DP 编码 0.5~0.7/0.3ms）、未决项（D v18 下 streamExec 4X 退化、2077 真机验证、重跑 29/29）。
- [`78_LATENCY_ROUND_SUMMARY_AND_PBZ_HANDOFF_2026-12-25.md`](78_LATENCY_ROUND_SUMMARY_AND_PBZ_HANDOFF_2026-12-25.md) —— **延迟/传输/自适应 k 本轮收口（2026-12-25）＋ PBZ 交接**：V24/V25 自适应 k（带内容忍/指数退避/PROD_SAFETY）、V29 按流单独 fence（`data_fence`，pub_age 28.7→21.7）、V30 chain-trim/3Q/tearing 评估、V31/V31b 相位 PLL 不可行结论；定版 `run_2077_mvdppdma.bat auto`（real p50 ≈72ms）、部署 md5、脚本/开关地图、PBZ 真机测试步骤。
- [`79_PBZ_LATENCY_BASELINE_2026-12-25.md`](79_PBZ_LATENCY_BASELINE_2026-12-25.md) —— **PBZ 真机延迟基线与账本（2026-12-25 定版）**：定版配置/二进制 md5、PBZ 整体/k=3/k=4 与 2077 k=4 对照、延迟账本（wgc_cap + 消费端 GPU 三段 + (k−1)×8.33 + waitable，闭环误差 <1ms）、游戏侧 marker/GPU busy 时间线、传送后重场景段、可优化空间与归档清单。
- [`80_PRODUCER_XEFG_BACKEND_ALIGNMENT_2026-12-25.md`](80_PRODUCER_XEFG_BACKEND_ALIGNMENT_2026-12-25.md) —— **生产侧引入 XeFG 后端与 OptiScaler 对齐（整理）**：为什么引入（FG 输入完整性）、生产侧新结构图、与 OptiScaler 逐项对照、开关地图、Wuchang HDR 根因（厂商）记录、待办。
- [`81_WUCHANG_ROUND_HANDOFF_2026-12-25.md`](81_WUCHANG_ROUND_HANDOFF_2026-12-25.md) —— **Wuchang 本轮收尾与交接**：游戏侧 HDR 根因、生产侧 XeFG/OptiScaler 对齐现状、consumer 启动死锁四处修复清单、软重启第一版、下一步（复现台 gate_flap 场景族 / make-before-break / warm standby）。
- [`82_FG_GATE_BENCH_SCENARIOS_2026-12-25.md`](82_FG_GATE_BENCH_SCENARIOS_2026-12-25.md) —— **FG 门控复现台场景族与冷启动基线**：harness 改走生产 FgGovernor + `HARNESS_FG_GATE_SCRIPT`/`HARNESS_PRESENT_STALL_SCRIPT`；7 个场景（gate_flap_fast/burst/long、menu_burst、loading_stall、size_switch、consumer_kill）7/7 PASS 数据、冷启动分阶段基线（ready≈1.0–1.2s）、暴露的 producer quiet 饥饿问题与 make-before-break 目标。
- [`83_WUCHANG_TEST_PREP_2026-12-25.md`](83_WUCHANG_TEST_PREP_2026-12-25.md) —— **Wuchang 真机测试准备与部署检查**：部署 md5/预检全 OK（preflight RESULT: OK）、HDR 配置已 OFF、脚本提示修正（HDR OFF + DLSS FG ON）、运行步骤与成功判据。
- [`84_FG_EVENT_BUS_REDESIGN_2026-12-25.md`](84_FG_EVENT_BUS_REDESIGN_2026-12-25.md) —— **双端通信重构：FG 事件总线 v2 设计（2026-12-25，四轮修订）**：现状盘点（FgLink 4 块、XmControl、DfSync 三代握手 hs_/tp_/tp_plan_+fg 镜像、exit 42/43+心跳轮询）；目标模型（**星形 P↔S↔W**、每跳 1写1读 ring + 命名事件、ctrl/info 双 lane、`FgRingHdr`、HELLO/PING/BYE/RESYNC/FULL_STATE、进程判活 vs stall、Job Object 防孤儿、**P 多别名 primary+同进程 inbox**、ring 创建权/S 单实例互斥）；事件字典（★需ack/☆纯通告；连接/FG/会话/重置/其它 + EvAck/EvFault/EvOutputChanged）；`EvGameFgOff` 源端合并 + **`EvStreamPause/Resume` 1X 保活（Suspended，同 sid 同 worker）**；三端状态机 + S 转发规则 + §2.6 协议不变式；数据面收敛（epoch→sid、`EvPlanUpdate` W→S→P、`EvSessionActive.pace_k`、删 consumer_session/pid 匹配/`g_plan_req` 补丁）；逐文件清单（含 CMake/构建/单测）；复现台 16 条 `ev_*` 场景与验收指标；6 步可回退迁移；§12 自审 22 条缺陷与处置 + 5 项待拍板；**§13 现有实现支撑度核对**（消费者 fg1x/real-only/colour-only/reset_history/layout 重建均现成，5 处必须改：两级发布门、pause 不退出且不写 hb dead mark、resume 旁路 600ms quiet/30 帧、pause 不 colour_reset_pending、新增 `own_presenter_reset_xefg`）+ 事件→现有函数映射表；**§14 第四轮复查**：多别名≠多写者、两个 hello 合并、ack 归属、创建权、无 S 行为、`layout_gen`/`reused`、pause/resume 边界、记录大小 static_assert + 优化（**布局复用快路径免 2s 静默**、☆免 ack、同批合并、S 不转发☆给 W）。**§15 落地记录（切片 1 已落地）**：新增 `fg_bus.h`/`fg_ring.h`/`fg_bus_win.cpp`/`fg_peer.h`/`fg_peer_win.cpp`（事件字典 37 个 + ring + Peer：ack/重传/resync/ping/存活/stats），`test_fg_bus.cpp` 冒烟 **28/28 PASS**（含跨进程 `--child`），CMake 已并入 6 个目标（暂未被业务调用）；附链路命名约定（`_o`/`_p`/`_oev`/`_pev`，加入者 tx=`_p`）与写测试时抓到的 2 个 bug。**§16 落地记录（切片 2）**：`fg_producer_sup.h/.cpp`（P 状态机）、`fg_supervisor.h/.cpp`（S hub：spawn+Job Object/握手/转发/Relayout/End）、`test_fg_session.cpp` 三进程冒烟 **39/39 PASS**（抖动合并零边沿、真 off 1X 保活、resume 同 sid、长 off 回收、新会话、几何 Relayout gen+1）；CMake 已并入 6 目标；附实现取舍与切片 3 计划。**§17 落地记录（切片 3a）**：`fg_governor_win.cpp` 接入 `ProducerSup`（`MGPU_FG_BUS=1`，默认关=旧路径不变；新增 `fg_governor_bus_state/pub_mode/bus_sid` 与 9 个 env 旋钮）；新增 `test_fg_gov_bus.cpp`（真实 governor + Supervisor 子进程 + worker 替身）**17/17 PASS ×3**；harness 构建补 3 个 cpp 后 `fr_harness.exe` 重建通过；修 `test_fg_session` Relayout 等待竞态（连跑 5 次 PASS）。**§18 落地记录（切片 3b-1）**：FgLink 加 `bus_on/bus_pub_mode/bus_sid/bus_state` 派生快照；governor 写快照 + `fg_governor_set_geometry`（dxgi ResizeBuffers 触发 `EvGeometry`）；producer `producer_publish_allowed` 按 bus 门控 + 新增 `producer_colour_only_allowed`（Suspended 继续发色）、`api_set_game_fg` bus 下静音 quiet 且不 `colour_reset_pending`；`test_fg_gov_bus` 23/23 PASS ×3；`xess_mfg_producer.dll`/`fakerFG.dll`/`fr_harness.exe` 重建成功（仅 build\Release 未部署）。**§19 落地记录（切片 3b-2）**：新增 W 端状态机 `FgWorker`（fg_worker.h/.cpp：Hello→PlanUpdate→PlanApplied→WorkerReady→Active⇄Suspended→Drain，hooks 驱动 fg1x/reset_history/reset_xefg/stop）；复现台 worker 改用真实 FgWorker：`test_fg_session` 39/39 PASS ×3、`test_fg_gov_bus` 23/23 PASS ×6（日志 logs\all_3b2.log）；CMake 加入 6 目标；附切片 3b-3 计划（接进 host_run/mgpu_vrr_host）。**§20 落地记录（切片 3b-3a）**：Supervisor 支持 worker 意外退出→`EvResetSession{counters}`+同 sid 重拉（`worker_retry`）、每 worker 链路名 `_w<sid>_<n>`、spawn 前 env 交接（`MGPU_FG_WORKER/BUS_WLINK/BUS_SID`）；复现台新增 `ev_worker_kill`：`test_fg_session` **44/44 PASS**（连跑 8 次 0 FAIL，logs\all_3b3.log）。**§21 落地记录（切片 3b-3b）**：`mgpu_vrr_host` 接入 Supervisor/FgWorker（`MGPU_FG_BUS=1`）：host_supervise_bus（建 Supervisor/重试 start/tick）＋ host_run bus worker（FgWorker + hooks：pause→bus_paused 不退出、flush→reset_history、reset_layout→exit42、stop→exit0）＋ host_pacing 的 want1x/exit43 按 bus 改；Supervisor 支持 exit42 同 sid 重排；governor 默认链路改 `..._default_ps`；`mgpu_vrr_host.exe`/`fr_harness.exe` 重建成功（未部署）；三套协议测试仍全 PASS。**§22 落地记录（切片 3b-3c：复现台端到端首跑）**：producer 在 `bus_on` 时只认 `bus_pub_mode==2`；host bus 超时调大（spawn4s/ready8s）；harness 每帧 tick；新脚本 `run_fg_epoch_bus.bat`；部署 producer/host/harness（备份 `*.bak_3b3c`）。首跑：单 sid 直达 Active、3 轮 on/off 保持 1X 保活（pause/resume/flush 生效）、pair2 100%、out 119/120Hz k=4、graceful exit 0；遗留：pause/flush 各重传 4 次 + 1X 段 worker present 卡 3s（待查 colour-only 是否发出/ack 消费）。**§23 落地记录（切片 3b-4）**：`Peer` 重复 seq 只回 ack 不再 dispatch（消除重传簇/重复事件，test_fg_session 仍 44/44）；bus 复现台 **WGC 复跑干净**：单 sid 直达 Active、3×Pause/3×Resume/6×Flush（1/边沿）、pair2 100%、exit 0；**stream 颜色首会话未 ACTIVE**（accept=2/active=0/fault=1）列为下一轮待查；附 md5 与待办（reset_xefg、ev_* 脚本、present 内 pump）。**§24 落地记录（切片 3b-5）**：Supervisor 加 7 条 `[sup]` 状态日志；根因=bus pump 只在主循环顶部而 stream 初段主循环卡 `stage_pacing` → 改**专用 bus 泵线程**（收尾 join）；stream 颜色复跑：首会话直接 ACTIVE、单 sid、3×(Pause/Resume) 1/边沿、producer stream(P) 30/s、pair2 100%、frames=850、exit 0；三套协议测试仍全 PASS；`bin\mgpu_vrr_host.exe`=`bf473701…`。**§25 落地记录（切片 3b-6）**：`EvResetXefg` 落点改为 `own_recreate`（复用 own_presenter 重建）；harness size 脚本切尺寸后调 `fg_governor_set_geometry`；新脚本 `run_fg_bus_size.bat`；复跑：同 sid gen1→4、5 次 exit42 同 sid 重拉、ACTIVE×6、0 fault、pair2 100%（几何/重排链在真宿主打通）；md5 与下一步（并入 run_scenarios_win.py+verify_fg_events.py、真机冒烟）。**§26 落地记录（切片 3b-7）**：新增 `verify_fg_events.py`（bus 场景判定，窗口截止首个 graceful shutdown exit_code=0）+ `run_scenarios_win.py` 的 `BUS_ENV/BUS_TAGS` 与 6 个 `ev_*` 场景；修 S 端两 bug（重复 `EvSessionRequest` 忽略、worker exit0 不重拉）；复现台 **6/6 PASS**（flap_coalesce/1x_standby/geometry/worker_kill/loading_stall/consumer_kill，logs\ev_suite_verdict.txt）；下一步=真机冒烟。；§15–§27 落地记录（切片 1–3b-8：fg_bus/fg_peer → ProducerSup/Supervisor/FgWorker → governor/host_run 接入 → bus 复现场景 6/6；§27 复现台验收场景族 9 个 + 事件时延指标与阈值，9/9 PASS；§27.8 ev_geometry 修复记录）。
- [`85_XEFG_CLEAN_RESET_REFERENCES_2026-12-25.md`](85_XEFG_CLEAN_RESET_REFERENCES_2026-12-25.md) —— **XeFG 干净重置参考资料与差距清单（worker 冷启动专题）**：XeSS-FG SDK 指南（resize/shutdown/XeLL 顺序/线程安全）、MFG-Unlocker（port 生命周期/retired handle/uncertain lifetime/最后 context 才 restore）、OptiScaler（resize 不销毁 context、Deactivate/Activate、DestroySwapchainContext/ReleaseSwapchain）；本仓库 9 项对照（已修 own_presenter_destroy 的 XeLL 先于 XeFG 销毁 + destroy 返回值检查；§7 P0+P1 已落地：uncertainFgLifetime 兜底 + mfg_pacing retired handle 表）；§8 冷启动两项试验（轮询粒度无效/线程重叠回退）；§9 P2 第一版 EvResetLayout 进程内重置（MGPU_BUS_INPROC_RESET=1；canvas 变化时仍 exit42）；§10 「2k 叠 4k」数据化定位（colour/canvas size mismatch 埋点 + copy 守卫 + 自动判据 batches<=8）与修复；**§11（2026-12-26）canvas 变化的 in-proc 重建**：`host_bus_canvas_rebuild`（pause worker→drain→GPU 空转→destroy→ResizeBuffers→重建 sink/up/up2/hud/lut/ui_local/of_fb→create 新 canvas k≥4，失败回落 exit42）、`ColourBridge::resize_sink`、`bus_on_reset_layout` 不再因 canvas 变化提前 exit42、`ev_geometry` 判据 `canvas rebuilt in-proc (no respawn)` + out_meas 中位≥100 + done 阈值 800→1500ms；**§12（2026-12-26）切换窗口「叠加帧」定位与修复**：producer colour hook 在 relayout 前原地更新 `streams[Hudless]` 尺寸 → 消费端 fr lane `fr_decode_colour` 无 dst 尺寸校验 → 4K sink 只写左上 2K（2K 叠 4K）；修：`colour_sink_matches` 守卫（不匹配不解码保持上一帧 + 强制 1X）→ 1X dump 实证拼缝消失、ev_* 9/9 PASS；**§13（2026-12-26）producer 侧顺序修正**：`record` 对输出尺寸变化立即重排（`out_changed`，不再走 15 帧候选窗口）、colour hook 校验后缓冲尺寸 == ring 布局（不等则不发布并触发重排）、去掉原地改写 `streams[Hudless]` 尺寸 → 窗口消失（0 条 mismatch/decode skip）、1X dump 切换帧无拼缝、ev_* 9/9 PASS；`xess_mfg_producer.dll`=`49b836fa…`（已同步部署到游戏目录+bench）。；**§15（2026-12-26）P3 增强**：`kEvPresentReady`（首帧真上屏信号，host_show_overlay→W→S，指标 spawn/standby_reuse→present_ready）、bus worker Active 前不碰 ring/呈现、standby pending-hello 绑定。；**§14（2026-12-26）P3 warm standby / make-before-break**：`kEvSessionAssign` 事件 + S 在 Idle 预拉 standby worker(sid=0) 并在 `EvSessionRequest` 直接绑定（`[sup] standby reuse`，req→ACTIVE **4.4ms**）、`Stopping` 期间的新请求不再丢弃（`break busy` 收旧立即服务新 sid）、standby 阶段不写 `[ev]` 避免污染时延指标；判据新增 `teardown: warm standby reused` + `S.standby_reuse->S.active_tx`；ev_* 9/9 PASS；`MGPU_FG_WARM_STANDBY=0` 可回退。
- [`86_ROUND_HANDOFF_EVENTBUS_XEFG_2026-12-25.md`](86_ROUND_HANDOFF_EVENTBUS_XEFG_2026-12-25.md) —— **本轮交接（事件总线重构 + 复现台验收 + XeFG 干净重置）**：三项完成内容 + 代码清单（~3384 行新增）/修复 bug、部署 md5、最新数据（9/9 场景、时延指标、冷启动基线、ev_geometry in-proc 20.2ms、mismatch batches=1）、未完成项与新对话起点（~~canvas 进程内重建~~ 已由 2026-12-26 / 85 §11 实现，待复现台验证 / warm standby / 真机回归 / ground-truth 插值对比）。
- [`87_WUCHANG_BUS_REGRESSION_2026-12-27.md`](87_WUCHANG_BUS_REGRESSION_2026-12-27.md) —— **Wuchang 真机回归准备（事件总线 + 热备 + adopt fence 修复）**：部署 md5（fakerFG `32137f…` / producer `0466de…` / host `ca417d…`，preflight OK）、脚本改动（prod 写 `MGPU_FG_BUS`、cons/run 支持 `bus` tag、summary 增加 bus 段）与新增脚本（`run_wuchang_bus_inst.bat`、`wuchang_bus_kill_worker.bat`、`wuchang_bus_summary.bat`）、用户执行步骤（稳态/菜单/Win+Tab/加载/切档/杀 worker）、验收判据与回退开关。
- [`88_WUCHANG_BUS_REGRESSION_RESULT_AND_FIX_2026-12-27.md`](88_WUCHANG_BUS_REGRESSION_RESULT_AND_FIX_2026-12-27.md) —— **Wuchang 事件总线首轮真机结果与修复**：传送后首帧 568ms 日志定位（evidence 450ms 误判 FG off → 10s teardown → 热备重拉；ring adopt 全量 shutdown+init；PF t_prep 首帧为 0；Diag k≠4 误判 NOT-4X）；修复（ProducerSup 证据恢复同 sid 自动 resume、`XmConsumer::refresh_fences` 轻量重开 fence、stage_present 取槽后快照 t_prep、standby 门控前移、bus tunables 走 shimini、4X 诊断记录 k/SKIP-K）与新 md5/复测期望；插值核对：传送后 8×TRUE-4X、pair2 100%、exec fail=0，k≤4 正常（k=5 待复核）。
- [`89_ROUND_HANDOFF_WUCHANG_BUS_AND_FG_DATA_VALIDITY_2026-12-27.md`](89_ROUND_HANDOFF_WUCHANG_BUS_AND_FG_DATA_VALIDITY_2026-12-27.md) —— **本轮交接：Wuchang 事件总线真机回归 + FG 数据有效性策略**：两轮真机结果（首轮传送异常定位与 7 项修复、第二轮单会话稳定/starve 9 次安全 1X/pair2 100%/TRUE-4X、k=4 低运动 NOT-4X 说明、当前 md5）、脚本/源码/文档清单；下一对话落地策略（producer 帧有效性判定 + kFrameDataInvalid、consumer DataHold1X 保持会话 + 恢复 prev invalid/self-pair/cut2、轻量内容兜底、harness 注入场景与真机复测项）。
- [`90_FG_DATA_VALIDITY_IMPLEMENTATION_2026-12-27.md`](90_FG_DATA_VALIDITY_IMPLEMENTATION_2026-12-27.md) —— **FG 数据有效性落地（89 §2）**：协议 flags（`kFrameDataInvalid/kFrameCameraFallback/reason`）、平台无关 `fg_data_validity.h`（Producer 判定 + Consumer DataHold1X 状态机 + Linux 单测）、producer 逐帧判定与 colour-only 1X 保活（证据保持/不 Pause）、consumer DataHold1X（迟滞恢复 prev invalid+cut(2)+self-pair、Execute 失败/输出退化/相机切换兜底、`[fg-data]` 日志与计数）、复现台 `HARNESS_DATA_SCRIPT` + `run_fg_data_invalid.bat`/`verify_fg_data_invalid.py`、summary FG data 段、Wuchang 真机复测项与回退开关（`MGPU_FG_DATA_VALIDATE=0` / `MGPU_FG_DATA_HOLD=0`）；已构建部署（producer `e16941f0…` / host `e14f849d…` / harness `c0c21c46…`，Wuchang preflight OK）并复现台自动测试 PASS（6 次 hold/recovered、reason 覆盖 mv_missing/mv_stale/tag_stale/dim_mismatch/colour_only、exec_fail=0、无 worker 重启）。
- [`91_WUCHANG_FG_DATA_RUN_ANALYSIS_2026-12-27.md`](91_WUCHANG_FG_DATA_RUN_ANALYSIS_2026-12-27.md) —— **Wuchang 真机 FG 数据有效性日志分析 + 误触发修复**：单会话稳定（sid=2566914049，spawn=1/hot standby=1/无 teardown）、out mean 118.9、pair2/marker 100%、exec ok=7560 fail=0、16×TRUE-4X；DataHold 28 holds/27 recovers 中 26 次 colour_only 来自 Producer 同帧第二拍 >3ms 泄漏（修复：game FG ON 且距上次完整发布 <100ms 抑制 colour-only）、2 次 output_degenerate 为低运动 NOT-4X 误报（修复：仅 out 两两及与 real MAD≤1.0/像素≤20 才计）、camera_fb 恒 1 修正（SL 相机基向量）；新二进制 producer `f06d7522…`/host `f8b73673…` 已部署+preflight OK，复现台 PASS；遗留长载入 `EvStreamPause→resume(evidence)` 与 k≥5 专门复核。
- [`92_WUCHANG_FG_DATA_RUN2_ANALYSIS_2026-12-27.md`](92_WUCHANG_FG_DATA_RUN2_ANALYSIS_2026-12-27.md) —— **Wuchang 真机第二轮（修复后）日志分析**：`[fg-data]` **0 事件**（0 hold / 0 colour_only / 0 output_degenerate），`out_meas` mean 119.2（k=4 119.7、k=5 118.8、k=6 118.2）、`pair2/marker` 366/366 100%、`exec ok=10800 fail=0`、24×TRUE-4X / 0×NOT-4X / 7×SKIP-K；单会话 `sid=348127233` 无 teardown，starve 5 次（125–750ms）均安全恢复；遗留长载入 `EvStreamPause→resume(evidence)` 与 k≥5 多帧差异专门复核。
- [`93_EARLY_PERSISTENT_SUPERVISOR_2026-12-27.md`](93_EARLY_PERSISTENT_SUPERVISOR_2026-12-27.md) —— **早期/常驻 Consumer Supervisor（游戏全流程免操作）**：`MGPU_FG_SUP_PERSIST=1`（无 P 时等待/跨游戏重启常驻/忽略 deadline）与 `MGPU_FG_SUP_EARLY=1`（Connected/Idle 预拉 spare、首 `EvSessionRequest` 直接提升）、spare 首次 ACTIVE attach 门控与 bus DfSync gate 竞态修复、`MGPU_FG_SUP_TRACE` 诊断；复现台单周期/双周期 PASS（`early_armed`→parked 预初始化→`standby reuse (early spare)`→ACTIVE→attach≈0.5s→present ready；无 exit43/worker_exit），默认回归 PASS；Wuchang 一键脚本 `start_wuchang_live.bat`/`stop_wuchang_live.bat`（先启 supervisor、再启动游戏，关闭/重启自动等待下一次）；host `64378d7e…`。
- [`94_PRODUCER_AUTOLAUNCH_AND_PROCESS_BINDING_2026-12-27.md`](94_PRODUCER_AUTOLAUNCH_AND_PROCESS_BINDING_2026-12-27.md) —— **Producer 拉起 Consumer Supervisor + 进程绑定 + 自动退出**：解决 `instwuchang_live` 末尾外部常驻 S 被 Ctrl-C/不自动退出/日志交错问题。fakerFG/FgGovernor 在 FgLink+ProducerSup 就绪后 autolaunch（命名事件去重、既有 S 跳过、Job `KILL_ON_JOB_CLOSE`、`ComSpec /d /c call launcher <game_pid>`）；S 新增 `MGPU_FG_SUP_BOUND=1`+`MGPU_FG_GAME_PID`（OpenProcess 监视游戏进程、P/游戏退出自动 graceful shutdown/exit，等 P 超时 `MGPU_FG_SUP_WAIT_P_MS`）、worker 独立日志 `MGPU_FG_SUP_WORKER_LOG=1`；脚本 `cons_wuchang_launch.bat`/`cons_wuchang.bat`(NO_KILL/APPEND)/`prod_wuchang_inst live` 写 `MGPU_FG_SUP_AUTOLAUNCH/LAUNCHER` 到 shim.ini、`start_wuchang_live.bat` 改为仅配置 ini（用户直接启动游戏即可）；复现台 `run_fg_auto_test.bat` PASS（producer autolaunch job=1→bound→early spare reuse→ACTIVE→present→杀游戏后 S 自动退出、worker 日志分离）；新 md5 fakerFG `224704c9…`/host `d323512b…` 已部署，Wuchang ini 已写入 autolaunch。
- [`95_CP2077_DLSS_SWITCH_CRASH_ANALYSIS_2026-12-27.md`](95_CP2077_DLSS_SWITCH_CRASH_ANALYSIS_2026-12-27.md) —— **CP2077 live 首测：切 DLSS 档位崩溃分析与修复**：崩溃包 `Cyberpunk2077-20261227-053951-26128-30008`（`Device Removed 0x887A0006` / DRED page fault 访问 Freed Heap(25)+Resource(34)）。时间线：DLAA 4K 正常 → 切 DLSS Quality 2560x1440 → producer `record: size CHANGE` → `slots: place mv buf fail` + `UNSUPPORTED`（设备已挂后的结果）→ 崩溃。根因：`wait_layout_quiet()` 拆旧槽前漏等 **g_pmr**（FG-off/colour-only 在游戏队列写共享颜色槽的 PresentMarkerRing fence），导致 GPU 访问已释放共享槽；另发现 3Q 路径 `g_dp_done_val/g_col_done_val` 用 static 局部值恒 0 的同类潜在 bug。修复：新增 `wait_present_marker()` 并在 re-layout 等待；3Q 改递增全局 fence 值；`CreatePlacedResource` 失败日志补 `i=/hr=0x…`。新 producer md5 `f5d41aff…` 已构建/部署/2077 preflight OK；待按步骤复测切档。
- [`96_CP2077_RT_PATH_TRACING_FORMAT_SUPPORT_2026-12-27.md`](96_CP2077_RT_PATH_TRACING_FORMAT_SUPPORT_2026-12-27.md) —— **CP2077 RT/路追格式与 PT/RR 支持**：① 第二轮发现 RT/PT/RR 把 SL MV 改成 64bpp → producer `UNSUPPORTED: source format is not 32-bit/pixel` → 1X hold；faker 新增 `MvConvert`（R32G32/RGBA16F→R16G16_FLOAT，CSO `mv_to_rg16/mv4_to_rg16`）、诊断、producer 恢复清 unsupported，格式问题修复（性能 RT 正常）。② 第三轮 DLAA→性能RT→性能PT→性能RT：PT 阶段 `tag_mask 0x1F→0x419F`（Albedo/NormalRoughness = RR 生效）；PT 开始有 pause/flush/history reset + K 3→5→4→5→6 过渡错乱；持续期 K 5↔6 振荡 ~14 次、`real_at_present` 155–202ms、col age 90–125ms、take 59–88ms；RR/PT 语义未单独处理（MV RGBA16F 取 XY，未知 mv3d）。③ 本轮实现：`sl: lane formats ... mv3d/ortho/tags` 诊断、RR tags 首次出现→`kFrameResetHistory`→own forced scene-cut+self-pair（补齐 host_present own/library 的 reset_history 传播）、`MGPU_K_CEIL_DWELL_UP/DOWN_MS`（2077 live 设 2000/1500）抑制 K 振荡；最新 md5 fakerFG `9ba82220…` / host `e3ce6545…` / producer `5d29b3da…`，preflight OK；相机判据回归（g_meta 只贡献 HAS_MATRIX）已修。
- [`97_PBZ_LIVE_AUTOLAUNCH_2026-12-27.md`](97_PBZ_LIVE_AUTOLAUNCH_2026-12-27.md) —— **PBZ（UE5, Steam appid 4115450）live 迁移**：复用 Wuchang/CP2077 的 producer autolaunch + Job 绑定 + early spare + worker 日志分离流程；新增 `prod_pbz_live.bat`(ini 写入 PBZ auto 生产者键 + `MGPU_FG_BUS=1`/`SUP_AUTOLAUNCH`/`SUP_LAUNCHER=cons_pbz_launch.bat` + `logs\instpbz_live\prod` 日志)、`cons_pbz_launch.bat`(bound/early/热备 + PBZ live consumer env)、`start_pbz_live.bat`/`stop_pbz_live.bat`；`cons_pbz.bat` 支持 `MGPU_CONS_NO_KILL/APPEND`；最新 producer `79d14437…`/fakerFG `9ba82220…`/host `c01067be…` 与 52 个 CSO、`fr_codec.hlsl` 已部署到 PBZ，preflight OK；ini 已写入，待 Steam 启动真机复测。
- [`100_KHAZAN_UE4_LIVE_2026-12-27.md`](100_KHAZAN_UE4_LIVE_2026-12-27.md) —— **Khazan（UE 4.27）live 接入 + 复测通过**：新增 `deploy_khazan_inst.bat`/`prod_khazan_live.bat`/`cons_khazan_launch.bat`/`cons_khazan.bat`/`start/stop_khazan_live.bat`/`khazan_tag_env.bat`（`BBQ\Binaries\Win64\mgpu_shim.ini`，`MGPU_FORCE_UNREAL=1`，producer 直接 start Shipping exe）；首轮问题：① ACTIVE 后 `ASYNC acquire timeout (>1s, slots=4)`/`ring wait 1000ms` 死锁 → 覆盖窗停在 stream-starve 首批（白屏观感），加 acquire/ring-wait 诊断（fence/execFence/slot 状态）；② 快速重开 `bus start-failed`（旧 bus 共享内存仍在）→ 永不 autolaunch，`fg_governor_win.cpp` 改为每 400ms 重试并补 autolaunch；复测（`logs\instkhazan_live_kfix_ok_20261227_2119`）：pair2/marker 100%、exec 5760/5760、TRUE-4X×3、fg-data 仅 colour_only hold 且全恢复、k==ceil(116/in) 164/181（k>need 全在 hold 的 1X 窗）、k=3 in=40 out=120（out p50=120.0/p10=119.0）、exec 9.77–14.8ms；新基线 fakerFG `1cf75320…` / host `93abd660…` / producer `79d14437…`，preflight OK；遗留：白屏死锁未复现待复测。
- [`98_ROUND_HANDOFF_RED_UE5_DONE_NEXT_UE4_RE_2026-12-27.md`](98_ROUND_HANDOFF_RED_UE5_DONE_NEXT_UE4_RE_2026-12-27.md) —— **本轮交接：RED（CP2077）+ UE5（Wuchang/PBZ）完成，下一步 UE4 / RE**：当前基线 md5（producer `79d14437…` / host `d501b1d9…` / fakerFG `9ba82220…`）、fakerFG/producer/host 改动清单（RT/PT MV convert、RR reset、4X k=5 TRUE-5X、exec k 标签 + cons 15s 老化、相机 cam_basis、g_pmr re-layout fence）、已撤销的 PT 专项 k 调参（dwell/capPeriod）、2077/复现台/PBZ 验证结果、踩坑 10 条、UE4/RE 新游戏接入清单（探测/脚本模板/判读标准）与待办。
- [`101_PRAGMATA_RE_ENGINE_LIVE_2026-12-27.md`](101_PRAGMATA_RE_ENGINE_LIVE_2026-12-27.md) —— **PRAGMATA（RE Engine）live 接入 + 自动 k 的 GPU busy 采集改造**：RE 从 `_storage_\` 读 DLL/配置（双份部署）、REFramework（`dinput8.dll`）与交换链钩子冲突（`.off`）、`slSetTag` 在 render pass 内（`MGPU_DEPTH_CONVERT_OWN_QUEUE=1`）、attach 白屏=槽 fence 重建使 `queue->Wait` 永不完成（`shared_fence_queue_wait` 先 CPU 等 50ms）。核心：自动 k 在 RE 退化为“只升不降”的根因是 **GPU busy 采集依赖引擎形态**（旧探针依赖每帧 ExecuteCommandLists 条数 intercepts≥8 与 busy/wall≥0.5，RE 是 6~7 条 + 限帧器真压住游戏）→ 新增 **DXGK 每进程真实 GPU 忙时**（`gdi32!D3DKMTQueryStatistics` PROCESS_NODE.RunningTime，`include/mgpu/runtime/gpu_busy_dxgk.h` + `gpu_busy_dxgk_win.cpp`，0.52µs/节点，实测 1.04s 拷贝=1.042s 读数）：游戏进程（fakerFG）每 Present 采样→1Hz 发布 `DfSync.gpu_own`；消费者每批采样自身（XeFG/copy/flip）；`k_ceiling` 供给 `F_tail=1000/(gameGpuMs×1.05)`、容量 `gameGpuMs+ownGpuMs·k/curK ≤ (1−γ)·k/120`。新基线 fakerFG `60bef263…` / producer `fd30d72c…` / host `bb56a58a…`，`k_ceiling` 单测 144/0。**（2026-12-28 更新）**：自动 k 在 RE 上退化为“只升不降”→ 改为 **闭环试探**（降档不依赖游戏 GPU 忙时，靠 probe+verify+UNDO/退避；DXGK 每进程 GPU 忙时降级为诊断）；**UI 合成定论**：双卡链路放弃 UI 合成（uiMode=2 实测 GPU 87%→88–92%、k=3 掉到 86–102，收益不抵成本；关键在 HUDless 而 HUDless 传输更贵）→ `MGPU_UI_OFF=1`、`MGPU_OWN_UI_MODE=1`，UI 原图路径保留为 opt-in。
- [`102_ROUND_SUMMARY_PRAGMATA_RE_2026-12-28.md`](102_ROUND_SUMMARY_PRAGMATA_RE_2026-12-28.md) —— **本轮收口总结（PRAGMATA/RE）**：自动 k **只由 gpu_busy 决定**（`want=ceil(target/F_tail)`，`MGPU_K_CEIL_GPU_ONLY=1`、`MGPU_K_CEIL_VERIFY=off` 取消 verify，probe 口径 `GPU_IP_MIN=4`/`GPU_BOUND=0.35`，`UNDER_SLOW_MS=1500`）；消费端两处自旋修复（`try_colour_prefetch` col_fence 自旋 100ms→0.5ms、`prefetch_next` 只对 data_fence 已完成的 publication 预取）；结果 **k=3 稳定、out p50 119.9、worker capture 0.8/prepare 0.4ms**（残余偶发 115~118 属呈现侧 waitable 反压+输入抖动，按约定不动）；含撤销记录（LIM_PHASE、WAIT_PHASE=present、WAITABLE_PRESENT0/PACE/LEAD、UI 合成定论）、新基线 md5（fakerFG `4833ebc1…` / producer `e56059b6…` / host `4d03b326…`）、**已部署 PRAGMATA/2077/Wuchang/PBZ/Khazan 并核对 md5**、以及回归测试注意点（4 条共享改动）。
- [`103_NEXT_FSR_FSR_DUALGPU_OPTISCALER_2026-12-28.md`](103_NEXT_FSR_FSR_DUALGPU_OPTISCALER_2026-12-28.md) —— **下一对话交接：FSR 输入 → FSR 输出双卡链路（参考 OptiScaler；目标 A 卡当渲染卡）**：当前链路（SL/DLSS-G 触发 + XeFG 插值）只覆盖 N 卡；A 卡游戏走 FSR2/FSR3（FG 输入与 DLSS-G 同构）→ 需读清 OptiScaler 的 `FGInput=FSR3 / framegen/fsr3 / hooks/*fsr*`：抓流点（`amd_fidelityfx_dx12` ffx context/dispatch 还是 D3D12 层）、`FfxFrameGenerationConfig` 字段与 SL tag 的对应、呈现接管方式、跨卡资源契约；给出 A/B/C 三个落地方案（A 推荐：复用 FSR3 FG 抓流 + 现有 xm 传输 + 消费卡 FSR3 FG + own presenter）与下一步（先在 6750 GRE 上抓一条 ffx 调用 trace）。
- [`104_FSR_IN_FSR_OUT_OPTISCALER_REVIEW_AND_PLAN_2026-12-28.md`](104_FSR_IN_FSR_OUT_OPTISCALER_REVIEW_AND_PLAN_2026-12-28.md) —— **FSR 输入 → FSR 输出：OptiScaler 完整实现通读 + 落地方案**：输入抓流点就是 FFX API（`ffxCreateContext/Configure/Query/Dispatch/Destroy` on `amd_fidelityfx_framegeneration_dx12.dll` 等；老 FSR3.0 钩 `ffx_backend_dx12_x64/ffx_frameinterpolation_x64` 12 导出）；字段→资源契约清单；输出端两条路（`FSRFG_Dx12` 交换链托管 vs `Nvngx_FFX` 无交换链 headless：`NO_SWAPCHAIN_CONTEXT_NOTIFY` + Dispatch(PREPARE) + Dispatch(FRAMEGENERATION, presentColor/outputs[]/transferFunction/minMaxLuminance)）；与我们 shim/xm/own_presenter 的逐项对照与 **S0 探针 → S1 FSR 输入→XeFG 输出 → S2 headless FSR3 FG 输出** 分阶段方案（含验收/回退、7 条坑、第一步）。

## 阅读顺序

1. [`00_STRATEGY.md`](00_STRATEGY.md) —— 为什么重写、策略、硬规则、里程碑总览。
2. [`01_PIPELINE_MAP.md`](01_PIPELINE_MAP.md) —— 双卡链路一张图 + 13 块清单（10–22）+ 依赖/所有权。
3. [`02_INVARIANTS.md`](02_INVARIANTS.md) —— 全局不变量 I1–I8、传输约束、热线程纪律、禁止机制。
4. [`03_BASELINE_VERSIONS.md`](03_BASELINE_VERSIONS.md) —— 两版逐文件/行号事实对照。
5. [`04_RESIDUE_LEDGER.md`](04_RESIDUE_LEDGER.md) —— 残留机制/缺陷台账（保留/修/删）。
6. [`05_OVERALL_DESIGN.md`](05_OVERALL_DESIGN.md) —— 端到端时序、线程模型、预算、失败域、模块所有权。
7. [`06_EXECUTION_PLAN.md`](06_EXECUTION_PLAN.md) —— **完整落地规划**：WBS、依赖/关键路径、验收门禁、工时、风险。
8. [`07_COMPONENT_INDEX.md`](07_COMPONENT_INDEX.md) —— 重写树每个头/源/测试/工具/脚本的归属与状态。
9. 逐块：`10_SEAM` → `11_RECORD` → `12_SHARED` → `13_COPY_CODEC` →
   `14_COLOUR` → `15_MV_DEPTH_OF` → `16_UI_HUDLESS` → `17_CONSUMER_XEFG` →
   `18_CONTROL` → `19_METRICS` → `20_BUILD_TEST` → `21_SHELL_UI` → `22_AUX_DIAGNOSTICS` →
   `23_TESTHARNESS`（真机测试目录 E:\mgpu_trackb_test）→
   `24_OVERLAY_INPUT`（叠加窗口 / OSD / 输入穿透）→
   `25_CONSUMER_SCHEDULE`（XeFG + VRR 整体调度模型）→
  `26_CONSUMER_V2`（双卡“单卡等价”消费端 v2：线程/环/池/credit 设计与落地清单）→
  `27_CONSUMER_V3`（单线程 + 自持交换链 + VRR 窗口，当前可跑版本）→
  `28_VRR_HOST`（把 VRR 抬到消费者整体：先做能 VRR 的窗口宿主，再装采集→FG→呈现）→
  `29_XEFG_PACING_TAKEOVER`（XeFG 批内逐帧节奏接管：hook present thunk 把中间生成帧交回
  provider 自己的调度器；x3/x4 批次挤压的系统性修复）→
  `30_DUALGPU_FLIP_METERING`（DPL-Pacer→帧级 meter→OptiScaler 目标→全状态 cap→握手；§30.9–30.14 真机结论）→
  `32_HANDOFF_VRR_METERING`（双卡 VRR 输出节拍 P29 的交接：已达标/未解/弯路/下一步）→
  `33_ROLE_SESSION_CONTROL_PLANE`（角色/会话/动作表：生产者自治 vs 消费者连接运行、租约判活、
  多卡多任务扩展位；纯核 `session.h` + 离线单测）→
  `34_FSR_LANE_REGULATOR`（FSR-lane 专线：H 固定 → cap=H/k 派生 → 窗口级 k 搜索；
  固定 T 断掉 credit 反馈环，消掉 30×3 棘轮；纯核 `k_gear_sw.h` + 离线单测）→
  `35_PROBE_POLICY_AND_PRESENTER`（下探策略修正：余量+长驻留+逐档退避；以及
  presenter/interpolation 双线程结构项的可行性判定 —— v2 失败教训与 FSR3 官方对照）→
  `36_JITTER_FLICKER_ANALYSIS`（抖动/闪烁归因：**输出侧网格相位**，与采集侧无关；displaced 4.2%→4.8% 的实验）→
  `37_CONSUMER_V4_NONVRR`（v4 决策：不再依赖 VRR，把"贴面板翻转"换成"贴名义 vblank"；V0–V3 分步）→
  `38_HANDOFF_CONSUMER_V4`（交接：输入链 1X（strip+fake player+8 钩子）、tag lane、开关表、落点）→
  `39_CONSUMER_V4_V0`（第 ② 轮落地 + **六轮真机对照 + §17 v4 定版**：开环 limiter / 面板网格 / k 禁下探 / 关键路径与天花板结论）→
  `40_CONSUMER_V4_TEST_PLAN`（v4 的唯一测试口径：L0 纯核 / L1 离线 / L2 真机阶梯 S0–S6、判据总表、失败决策树）→
  `41_OPS_AUDIT_PRESENT_PATH`（**呈现路径操作审计**：30×4 下 producer 33.33ms ✅ / consumer 38.7–39.4ms ❌ 的
  逐操作账、δ=5.4–6.1ms 的三种机制（Sleep 过冲 / perNs 偏大 / lead < Present 成本）、
  决定性测量与 M1–M7 改动清单。**下一轮先做 M1（零代码）**）→
  `42_LOCK_FRAME_PRESENT_REFERENCE`（**以 lock_frame 为基线**：它 4K 40×3（25ms）达标的
  真实原因是"每批只 Present 1 次 + maxlat=1 + buffers=2 + 帧首等待"；我们 own presenter 的
  k 次 copy+Present 把 5.8ms 额外开销加在 33.33ms 上 = δ。给出 L1–L6 与零代码 A/B 矩阵 R1–R4）。
10. [`99_ROADMAP.md`](99_ROADMAP.md) —— 里程碑、验收、本次落地清单与风险回退。

## 每块文档的固定结构

```text
职责与边界 → 验证版事实（文件/行号） → 失败模式/已知缺陷
 → 重写方案（接口/文件/规则） → 验收（离线 + 真机） → 当前状态
```

> 例外：块 20 是构建/部署块，结构为“职责 → 目标 → 构建/配置/部署/测试 → 验收 → 失败模式”；
> 块 21/22 的“重写方案”按组件分节。其余块必须满足上述固定结构。

## 状态看板（2026-12，本次会话后）

| 块 | 文档 | 离线实现 | Windows 编链 | 真机 |
|---|---|---|---|---|
| 10 注入/代理 | ✅ | 🟡 接口+shim | ✅ | ⏳ |
| 11 记录/标签 | ✅ | 🟡 接口+harvest 等价 | ✅ | ⏳ |
| 12 共享/槽 | ✅ | ✅ 环/协议 + 本次 `stream_plan`；❌ 协议未统一（12.6） | ✅ | ⏳ |
| 13 拷贝/码流 | ✅ | ✅ v2.2 码流（本次）；❌ 未接 producer/consumer | ⏳ 接线 | ⏳ |
| 14 颜色 | ✅ | ✅ 参考实现 + ColourBridge 接口 | ⏳ pass | ⏳ |
| 15 MV/depth/OF | ✅ | ✅ 参考 + `stream_plan` | ⏳ pass | ⏳ |
| 16 UI/HUDless | ✅ | ✅ 参考 + `ui_patch`（本次） | ⏳ pass | ⏳ |
| 17 消费端 XeFG/呈现 | ✅ | ✅ 策略/backend；🟡 main 仍是骨架 | ✅ | ⏳ |
| 18 控制 | ✅ | ✅ 纯核；🟡 运行时接线（w/cap/shift_gen 未接） | — | 🔬 |
| 19 指标 | ✅ | ✅ sink/writer/telemetry | 🟡 | ⏳ |
| 20 构建/部署/测试 | ✅ | ✅ CMake/ctest/脚本 | ✅ | — |
| 21 外壳 UI/安装 | ✅ | ⏳ 纯逻辑待落 | ⏳ | ⏳ |
| 22 辅助/诊断 | ✅ | 🟡 参考/规划 | ⏳ | ⏳ |
| 24 叠加/OSD/输入穿透 | ✅ | ✅ 纯策略 + consumer 接线（本次） | ⏳ 编译验证 | ⏳ |
| 25 消费端批调度 | ✅ | ✅ 纯逻辑 + 单测（本次）；consumer 接线待 P-S2 | — | ⏳ |

图例：✅ 完成 · 🟡 部分 · ⏳ 待做 · 🔬 需真机。

## 事实等级（防止“文档一错全错”）

| 等级 | 含义 | 例子 |
|---|---|---|
| **A 代码事实** | 有 `file:line` 且被本次审计核对 | FSM 在 `040`、限帧 `next+=tick`、`ready` 恒 0 |
| **B 真机事实** | 有历史日志/CHANGELOG 依据，但当前环境无法复跑 | `acc_p50≈tick` 的目标、x2 88→60、4K 预算 |
| **C 设计目标** | 本工程要达成的约束，不是现状 | `K_drop_oldest=0`、UI patch <10%、启动 1 s |
| **D 待验证** | 必须在真机/实验中确认，**不得**据此改控制核 | 单像素 marker 抗滤镜、WGC 抖动来源、`090` 模型、XeFG 库内 pacer |

规则：
1. 写“事实”必须能给出 A/B 依据；只有 C/D 依据时明确标注。
2. D 类结论只能进入实验计划（99 的风险/下一步），不能进入 `02/_18_` 的硬规则。
3. 每次真机回来，把 D 升级为 A/B 或删除；不要把猜测留在文档里。

当前 D 类清单：`14` 的 marker/repair 面积、`17` 的库内 pacer、`22.3` 的 `--dyn-mfg`
行为、`21` 的 UI 行号（近似）、`05` 的 4K 预算（估算）。

## 文档自检（每次改文档后跑）

本次审计覆盖 120 处 `file:line` 引用，全部能解析到文件且行号存在；另检查
`mgpu_xessmfg/` 下全部 include/src/tests/tools/shaders：**0 个文件未在文档中归属**
（见 `07_COMPONENT_INDEX.md`）。人工抽查修正了：
多处“文件对、行号/归属错”的问题（FSM 在 `040` 不在 `160`、marker 修复、
FFX 引入、quirks 默认值、colour shared 死路径、validity 与所有权、WGC 颜色格式），
并补齐了整体设计（05）、UI（21）、辅助/诊断（22）三块。

```bash
# 1) 所有 file:line 引用是否存在（在 docs/rewrite 下运行）
python3 - <<'EOF'
import re,os
root='/home/cainiao/m_local/mgpu'
dirs=['dynamic_frame','lock_frame','', 'mgpu_xessmfg']
subs=['','modules','producer','include','faker_fg','shaders','ui','xefg_mfg','docs']
def resolve(rel):
    for b in dirs:
        base=os.path.join(root,b) if b else root
        for s in subs:
            p=os.path.join(base,s,rel)
            if os.path.isfile(p): return p
    return None
bad=[]
for fn in sorted(os.listdir('.')):
    if not fn.endswith('.md'): continue
    for m in re.finditer(r'`?([0-9A-Za-z_./]+\.[a-z]+):(\d+)', open(fn).read()):
        rel,ln=m.group(1),int(m.group(2)); p=resolve(rel)
        if not p: bad.append((fn,rel,ln,'missing')); continue
        n=sum(1 for _ in open(p,errors='ignore'))
        if ln>n: bad.append((fn,rel,ln,f'>{n}'))
print('\n'.join(map(str,bad)) or 'all refs ok')
EOF
# 2) 状态看板与本目录文件是否一一对应
ls *.md
```

## 维护规则

- 改控制核前先改 `02_INVARIANTS` / `04_RESIDUE_LEDGER`；禁止“直接改代码再补文档”。
- 删除类残留（R1–R8、P1/P4）不得复活；需要新机制时先在 `99_ROADMAP` 立项。
- 每个块完成后回填“当前状态”与本表；验收数据写进对应块文档，不写进代码注释。
- 旧仓只作行为规范；任何“从旧仓复制源码”的提交都不接受。
