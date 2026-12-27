# 63. 双卡链路自动 k / 动态自适应 —— 当前进度与交接（2026-12-21）

> 承接 [61](61_RAW_DUMP_CHANNEL_AND_OFFLINE_REPLAY.md)（采集/校验/离线重放）与
> [62](62_PBZ_REPLAY_ARTIFACT_ATTRIBUTION.md)（伪影归因 + KSelector v2）。
> 本文把本轮进度收口，作为新对话"双卡链路动态自适应设计"的输入。

## 1. 本轮完成（按链路）
- **数据集/工具**：PBZ 原始 SL 数据集 `E:\mgpu_dataset\pbz_slraw_20261221_052643` 有效
  （90 帧 seq 297..386，`check_dataset.py` PASS）；dump 通路、校验、复现台重放进 61/62。
- **归因实验（62 §3）**：RAW_SL 0/1/2 都干净；`mvsign_flip` → 严重屏幕/模型边缘伪影
  （确认 MV 口径正确、链路敏感）；`depthinv` 影响小（XeFG 主要由 MV 驱动）；`transpose/jitter/sign/scale0` 干净；
  `jittered_mv=1`（PBZ 误开）→ k 4→2、NOT-4X、卡顿；`RAW_SL=2` raw cameraViewToClip 未分解（view0=1.778 恒定）。
- **真机/环境**：UE5 开 FG 自降占用根因 = `fakenvapi`(LatencyFlex) + UE base pacing（62 §9）；用户重装 PBZ 清 mod
  后 GPU 可到 100%；按 61 重新部署 shim/producer/shaders/`fr_codec.cfg=1`/`mgpu_shim.ini`。
- **自动档 k 上限**：4→6（`own_presenter` cap_interp 按容量分配 + 多 kmax fallback）；k=5/6 复现台验证可用
  （interp=4/5、TRUE-4X、out=120@in24/20）；`--hz 24/20` 对齐可看 5X/6X 观感。
- **闪烁归因更正**：073918 轻微闪烁 = **UE5 游戏内锐化强度**（设 0 消失），非 k/OVER_SUPPLY；
  但 §10.2 的 over-supply clamp 与 v2 仍保留（避免无谓超供）。
- **KSelector 落地**：先等效 OptiScaler `XeFG_DynamicCount`（§11），再重写 **v2 双卡口径**（§12）：
  目标=贴顶 C 且 **k 最小**；即时 `out=(count+1)·in`（弃滞后 `out_meas`）；升保守（out<0.9C,600ms）/
  降主动探针（out≥0.97C 且 in≥(C/k)(1−5%),800ms）；校验 1.2s（降后<0.95C 撤销+退避×2→60s）；
  死区 [0.9C,0.97C)；hitch 忽略；启动 0.8s 稳定期；`execMs` 预留 `k_sustain`；`minCount=1`（暂不接 1X）。
  单测 14/0；复现台 `--hz 29.5` auto：`4→3(probe)`→`3→4(undo)`→**稳 k=4/out118**（不再抖）。
  `MGPU_K_SELECTOR=0` 回退旧路径。
- **延迟数据（按 k，marker→capture / →Present）**：k3 48.2/65.1ms、k4 47.6/64.9ms、k5 56.3/77.0ms
  （样本少 k3；k 越大输入帧率越低→延迟越高）。严格 PCL（ePresentStart→ePresentEnd）**尚未打点**（只有 token）。
- **切换反应链结论**：XeFG `set_k` ≤1 批生效（不重建 context）；限帧器下一帧生效但**被当前 sleep 拖**（~wait+1 帧）；
  `RateLimiter::set_tick` 变值就 `next_=0` → **收紧(升k)时漏放一帧**；XeFG **count 1↔2（k=2↔3）可能 re-init**；
  host pacer `pacer_set_k→vpll.set_period_ns(k/C)` 需确认保相位。

## 2. 代码 / 产物现状
- 源码：`include/mgpu/runtime/k_selector.h`（v2 纯核）、`src/runtime/host_pacing_win.cpp`（接线+日志+`set_fixed`+`df_lim_k`）、
  `tests/test_k_selector.cpp`（14/0）、`tests/CMakeLists.txt`（注册 `mgpu_k_selector_tests`）、
  `src/shim/sl_proxy_win.cpp`（`MGPU_SL_MV_PROBE`/tag# 默认关）、`tools/perf/win/run_pbz_replay_win.py`（producer 就绪轮询）、
  `tools/perf/win/longrun_pbz.bat`、`pbz_reflex_toggle.bat`、`check_dataset.py`、`focus_pbz.ps1`/`dump_pbz.bat`（已入库）。
- 二进制（`E:\mgpu_trackb_test\bin`）：`mgpu_vrr_host.exe`（v2，Dec21 09:06）、`fakerFG.dll`（05:50）、
  `xess_mfg_producer.dll`（05:22）、`bench/fr_harness.exe`（重建含 RAW_SL）。PBZ 目录已部署；consumer 从 `bin\` 运行。
- 文档：61（采集/校验/重放）、62（归因 + §9 UE5 自回压 + §10 k 容量/超供 + §11 KSelector/OptiScaler + §12 v2）、本文 63。

## 3. 未决问题（下一对话输入）
1. **限帧器反应速度**：producer limiter 的 sleep 是一次性阻塞（旧 tick 睡完才生效 ~wait+1 帧）；
   `RateLimiter::set_tick` 变值 `next_=0` → 收紧(升k)时漏放一帧。→ 切片/可中断等待 + 收紧保留 `next_`。
2. **XeFG k 反应**：`set_k` 下一批生效（快）；但 **count=1↔2（k=2↔3）可能内部 re-init** → 边界保护/特殊处理；
   pacer 换周期是否保相位需确认（否则切换瞬间一个偏长/短间隔）。
3. **决策窗按帧化**：物理反应≈1 帧后，v2 的 hold 600/800ms、check 1.2s 可缩到"跳过 2–3 在飞帧+观测 3–6 帧"。
4. **`k_sustain` 消费卡容量**：`execMs` 接线（当前 0）+ `exec/k` 预算；**1X(k=1)** 通路（`minCount=0` + own realOnly）。
5. **场景判据**：轻负载 PBZ 实测原生受限于游戏（~31fps）/GPU 60%——需区分 **game-bound vs consumer-bound**
   （否则会误判"该降 k"）。
6. **双卡动态自适应设计（下一主题）**：目标=贴顶 C 且 k 最小（高原始帧+低 k→顶满）；约束=消费卡容量/延迟/
   限帧器反应/整数 k 边界；观测（可达率 fin、exec、限帧器是否在压）与策略（探针时机、k=2↔3 保护、是否允许 1X、
   窗口长度、与 VRR target `refresh−refresh²/3600` 的关系）；2077/PBZ 差异。

## 4. 新对话建议议程
1. 定义目标函数/约束（顶满 C、最小 k、延迟预算、消费卡容量、切换无感）。
2. 观测与状态机（限帧器在压/可达率/exec/k、探针与校验、冻结/1X）。
3. 反应速度工程（限帧器可中断；set_tick 收紧/放宽；pacer 相位；XeFG 边界）。
4. 实验矩阵（复现台 `--hz` 扫 20/24/29.5/40/60/≥116；固定 k vs auto；真机 PBZ）。
5. 验收：切换瞬间帧间隔连续性、RTSS 平滑、延迟、k 收敛路径、无 OVER_SUPPLY。

## 5. 复现/验证速查
- 数据集：`E:\mgpu_dataset\pbz_slraw_20261221_052643`
- 复现台：`run_pbz_replay_win.py --data <dir> --raw-sl 0 --fg-k 0 --hz <20/24/29.5/40/60>`；
  日志 `logs\pbz_replay\<tag>\harness_consumer.log`（看 `[host] k sel:`，带 up/down/probe/undo）。
- 真机长跑：`longrun_pbz.bat 600`；consumer `logs\gamepbz_longrun_<ts>`，producer `logs\gamepbz\`。
- 校验：`python check_dataset.py <dir> --frames 90`。
- 回退：`MGPU_K_SELECTOR=0`（旧 plan_k_step+guard+probe）；PBZ 目录备份 `.mgpu_pbz_bak_*`。

