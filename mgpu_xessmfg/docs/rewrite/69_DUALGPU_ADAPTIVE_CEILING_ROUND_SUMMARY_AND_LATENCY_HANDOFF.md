# 69 双卡动态自适应帧上限（CeilingSelector）本轮收尾总结 + 延迟问题交接

> 关联：`63`（KSelector v2 交接）/`64`（设计与 E1–E5）/`65`（成本与埋点审计）/`66`（算法设计与 V1–V22c 全部实验记录）/`67`（阶段总结）/`68`（真机步骤）。
> 本轮从 V4 迭代到 V22c：算法稳定、默认开启、真机（PBZ/2077）验证通过；下一对话主题 = **延迟**。

## 1. 一句话结论
动态帧率上限自适应 k（`CeilingSelector`）已作为**主机默认配置**上线：
- 两个独立能力源：**GPU 帧忙时探针**（fakerFG 内逐提交 timestamp，1Hz×1GB 中位平滑，×1.25 安全系数）
  与 **补帧卡 exec 容量表**（每批 GPU query）；
- 离散档 2..6，`target=116`；升档激进（slipfast/under/估算跨档），降档谨慎但有证据链（F_tail + 容量 + dwell 0.6s + miss 预算 1.5% 校验 + 失败退避 15s→30s→…≤300s）；
- 配置走 **mgpu_shim.ini（env > ini > 默认）**：consumer 读 `bin\mgpu_shim.ini`，游戏进程读游戏目录 `mgpu_shim.ini`。

## 2. 最终算法（实现：`include/mgpu/runtime/k_ceiling.h` + `host_present_win.cpp`）
| 项 | 最终口径 |
|---|---|
| 目标/约束 | 贴顶 `C'=116`（C=120），硬约束无缝；可行下最小 k；k∈[2,6]，start=4 |
| 供给估计 | `F_tail=1000/P90(capFrameMs)`（1.5s/≥8 样本）；来源：GPU busy 探针（1Hz，`intercepts_p50≥8` 才收样本，最近 8 中位，**下降方向快速跟随**：新样本<0.75×中位 → 用最近 2 均值；`busy×1.25`；要求 `busy≥0.5·wall`）；producer period 仅限帧未压时；短释放窗口/`work_p50` 均弃用 |
| 容量估计 | `exec_p90(k)`（仅满速+暖机后，64 样本）；可行 `≤(1−γ)·k/C'`，γ=3%；未测更低档用线性上界 `exec(curK)·k/curK` |
| 升档 | `slipfast`（slip≥2 或连续 2 批 slip>0，且 outShort<99%·target 或 starved 或 slip≥3）；`under`（starved/短窗<95%×2 批/长窗<95%×4 批/underCap）；proactive slip 窗口（3s Σ≥2 且 ≥3% 期望）或 γ 余量兜底；目标 `nk=ceil(curK·target/out)` 可跨档；暖机欠供跳档；暖机 5s（prewarm 后 1s） |
| 降档 | 需：`(k−1)·F_tail ≥ target·1.03`、容量已证明、贴顶 out≥95% 且 !starved、`settle 4 批` 后、dwell 600ms；TRANSITION skip 6 + VERIFY 16：`!starved && netSlip ≤ max(1, ceil(1.5%·16·k))`（带符号 slip 净和）；失败 undo，记 `retryK/F/at`，退避 15s×2^(n−1)≤300s，F_tail+5% 或 FREEZE/layout 立即清零 |
| 生命周期 | FREEZE（1X/菜单）保 k、清 supply/retry；layoutReset 清 supply/cons/retry 并重新暖机；启动前 masked prewarm 可选（默认关） |
| 观测/门控 | out 0.6s/0.18s 滑窗；`outSettled`（0.4s 窗口跨度）未 settle 不判触发；`slip=ΔRefresh−k` 带符号 |

## 3. 配置面（ini 优先）
- **consumer**：`E:\mgpu_trackb_test\bin\mgpu_shim.ini`（exe 同目录，vrr_host 启动时 `shimini::buffer()` 载入）
  ```
  MGPU_K_CEILING=1        ; 默认开；=0 回退旧 KSelector/planner
  MGPU_EVENT_TRACE=1      ; events_consumer.csv（k_ceil_*）
  ; 可调项：START_K / PROACTIVE / GAMMA / PREWARM_MS / PROBE / DOWN_BLOCK
  ```
- **渲染卡/游戏进程**：游戏目录 `mgpu_shim.ini`（fakerFG/producer 读取）
  - PBZ `F:\steam\...\PBZ\platform\steam\mgpu_shim.ini`：原有配置 + `MGPU_GPU_PROBE=1` + CSV 路径；
  - 2077 `E:\SteamLibrary\...\Cyberpunk 2077\bin\x64\mgpu_shim.ini`：prod_2077 传输配置 + `MGPU_GPU_PROBE=1` + `MGPU_GPU_PROBE_CSV=E:\mgpu_trackb_test\logs\gpu_busy_2077.csv`。
- 优先级：**env > ini > 默认**（bats 仍可 A/B 覆盖）。

## 4. 部署状态
- `bin\mgpu_vrr_host.exe`（最新 V22c）、`bin\fakerFG.dll`（含 GPU 帧忙时探针，3 份到游戏目录）、`bin\xess_mfg_producer.dll`（含 3 时间戳/限帧器）。
- PBZ 目录已更新（备份 `.mgpu_pbz_bak_v21e` 等）；2077 目录已更新（备份 `bin\x64\.mgpu_bak_v22`）。
- 工具：`tools/gpu_busy_probe_win.cpp`（独立验证工具）、`tools/perf/win/analyze_flip_trace.py`(v2)、`run_pbz_ceiling.bat`、`cons_2077.bat`/`prod_2077.bat`、`focus_pbz.ps1`（已加 consumer 存活检测）。

## 5. 真机验证结论
- **PBZ（DLAA 45↔39Hz）**：k 随负载升降；成功降档 0 缺帧；降档已无感；剩余顿挫=升档前真实欠供（GPU 占用反而降低=游戏侧瞬降）+切换窗口少量；`4↔5` 边界偶发往返（接受）。
- **PBZ DLSS Quality**：切档 transient（layout 重建/consumer 重启）贡献 Quality 缺帧 75%（230/307）；稳态 0.08 帧/s；延迟 `real_at_present` p50 DLAA 73.6ms vs Quality 51.6ms（−22ms）。
- **2077（4K DLAA）**：常规 busy≈22ms→F≈34~36→k4；重场景 busy≈41.8ms→k6；降档逐档 ~2s，6→4 ~4s；V22c 修“加载/菜单样本污染平滑环导致回游戏 ~10s 不降档”。
- **GPU busy 探针**：独立工具 + 真机严格对照（同场景 uncapped 16.2ms/busy12.4 vs capped30 33.4ms/busy11.4）验证通过。
- **稳定性**：V21b 后未再崩溃；白屏 9s（prewarm 判据永不达标）已修（bat 默认 PREWARM=0 + 稳态带 30%）；抢前台（遗留 focus_pbz.ps1）已修（脚本随 consumer 退出）。

## 6. 遥测与工具
- `events_consumer.csv`：`k_ceil_request/k_ceil_state`（from/to、state、reason、trigger、Ftail、out、cap_ms、exec、slip、winN、mode、gamma、gpu90、probe）。
- `pacing_trace.csv`（每批）、`flip_trace.csv`（每 Present）、`gpu_busy_pbz.csv`/`gpu_busy_2077.csv`（每帧 GPU busy/wall/intercepts）、`perf_consumer.csv`、`host_metrics.jsonl`。
- 注意：`gpu_busy_*` 每次游戏启动清空（wb）；pacing 的 per-batch `ΔRefresh/ΔPresent` 有采样混叠，缺帧归因建议用 flip 计数器窗口（`analyze_flip_trace.py`）。

## 7. 已知限制/不做的事
- 不做“按帧间隔动态小数 k”（已讨论放弃）；不做短释放窗口测量（默认关，真机体验不可接受）；不做长期 DOWN_BLOCKED（仅失败退避）。
- GPU busy ×1.25 是经验安全系数；CPU-bound 的原生帧率没有无侵入观测量（若遇到非 GPU-bound 游戏，供给偏乐观，由 verify/退避兜底）。
- k3/k2 在 GPU/CPU 边界场景会试探失败一次（~1s 顿挫，用户已接受为换低 k 的代价）。
- FAST-FOLLOW 只做 busy 下降方向；加载/menu 样本用 intercepts≥8 过滤。

## 8. 下一对话：延迟问题（议程）
已有基线数据：
- `[lat] wgc_cap=..ms | real_at_present=..ms`（marker→capture / marker→Present 返回，1Hz 打印）：
  PBZ DLAA p50 **73.6ms** / Quality **51.6ms**；k 越大输入间隔越长（k3 25ms / k4 33ms / k5 41.7ms）；
- 延迟组成（65 号审计）：游戏渲染→marker 盖戳→传输/解码→WGC 抓取/配对→prep/submit→XeFG exec→own presenter k 帧铺开→Present；
- 既有开关：`MGPU_WGC_LAGMARK`、`MGPU_OWN_MAXLAT`、`MGPU_HOST_BUFFERS`、`MGPU_PF_DEPTH`、`MGPU_OWN_LEAD_US`、`MGPU_FRAME_METER`、`MGPU_MARKER_READ`、presenter floor/pacer 等（见 63/64/65/66）。

建议议程：
1. 定义并测量延迟分解（marker→capture、capture→prep、prep→exec、exec→present、present→display）在 k=2..6 与 DLAA/Quality、PBZ/2077 下的分布；
2. 区分 **k 增大导致的输入延迟**（1/(C/k)）与 **链路固定延迟**（WGC/配对/队列/在飞批 q）；
3. 在不破坏“无缝/贴顶”的前提下，评估低延迟优化：WGC lowlat/lagmark、pf_depth/buffers、own lead、frame_meter、present 阻塞策略、marker 路径等；
4. 用 `k_ceil` 的档位结果做 A/B（k 的“高原始帧低 k”目标本身也是降延迟手段）。

## 9. 回退
- 关掉自适应：`MGPU_K_CEILING=0`（env 或 `bin\mgpu_shim.ini`）；旧路径 `MGPU_K_SELECTOR=0` 可回退 planner；
- 游戏侧进程配置文件还原：PBZ `.mgpu_pbz_bak_v21e`、2077 `bin\x64\.mgpu_bak_v22`；
- 版本基线：`docs/rewrite/66` 的 V1–V22c 记录了每一步改动与实验数据。
