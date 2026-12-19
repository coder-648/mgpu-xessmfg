# 58. 2026-12-19 本轮总结：WGC 低延迟档 + capture lane（新对话交接）

## 1. 最终默认（已落地）

- **WGC 颜色协议**：默认 `MGPU_COLOUR_PROTO=wgc`；`stream` 仅保留为 opt-in A/B（实测开销爆炸、延迟不好，不采用）。
- **WGC 档位**：代码默认 `lowlat`（未设置 `MGPU_WGC_PROFILE` 也按 `lowlat`）：
  - `lowlat`（默认）：轮询 2ms + 输入队列关 + `colq` 上限 1；真机延迟 `wgc_cap≈48ms / real_at_present≈61ms`（末窗 48/56ms）；
  - `balanced`：轮询 1ms + 队列 max2；延迟约 88ms；
  - `smooth`：轮询 1ms + 队列 max3；约 110ms，稳态 0 gap。
- **capture lane**：代码默认开启（`MGPU_WGC_LANE=0` 可回退旧路径），lane 线程持续 drain WGC→rawq，worker 解 marker/去重→colq；默认 `rawcap=4`、WGC pool 7。
- **`cons_2077.bat`（repo / E 根 / bench/perf）** 已显式设置 `MGPU_WGC_PROFILE=lowlat`、`MGPU_WGC_LANE=1`，并保持 `LAGMARK=0 / MV100`。
- 新增脚本：`run_ab_def_lowlat_standalone.bat`（lowlat+lane1）、`run_ab_def_smooth_standalone.bat`、`run_ab_def_poll_standalone.bat`、`run_ab_stream_standalone.bat`。

## 2. 本轮关键改动

1. WGC 块指纹验证（`MGPU_WGC_VERIFY=1`）：48×27 块、只在 FG 稳定 out≈120Hz 段、每 5 帧采样，写 `wgc_verify.csv`；离线 `verify_wgc_vs_dataset.py` 与 v18 数据集对比。
2. MV/DP 块指纹验证（`MGPU_WGC_VERIFY_MVDP=1`）：`stage_prepare` 采样 32×18 块到 readback，写 `wgc_verify_mvdp.csv`；离线 `verify_mvdp_vs_dataset.py` 对比 `_mv.raw/_depth.raw`。
3. 发现并修复 **残影根因**：`stage_capture` 原来配对用旧 `cap_fid`、末尾 drain 新颜色；lane 预取使末尾 drain 成功 → `stage_prepare` 颜色 F+1 配 MV/DP F（差 1 帧）。修复：lane 模式配对前先取新颜色，配对后不再 drain 下一帧；验证颜色 offset 48 == MV/DP offset 48（修复前 65 vs 64）。
4. lane `colq` 按档位限深（lowlat1/balanced2/smooth3），修复启动积压后稳态 1 进 1 出永不排空的问题；真机 lane=1 `colq=0 raw_drop=0 dup=0`。
5. 其它 WGC 路径优化（详见 57 文档 §6.5.17–§6.5.30）：LAGMARK=0 根因（同步等待/陈旧预取）修复、prefetch 精确 key + GPU Wait、独立 COMPUTE allocator 预解码、WGC FrameArrived 事件 + 短轮询、`pf-ratchet` 阈值 2ms。

## 3. 验证结果

- **颜色内容**（lane=1，稳定 120 段，48×27）：transition mismatches **0 / 59**（direct 有相邻静态帧 ±1 歧义，top1/top2 仅差 ~0.0001）；lane=0 同样 0 / 77。
- **MV/DP**：lane=1 direct **60/60**、correlation 0.9998~1.0000；lane=0 direct 58/58；颜色/MV/DP 同帧对齐。
- **真机 lowlat+lane 90s**：用户确认**无残影**；`wgc_cap mean 47.63 / med 47.40 / p99 56.20ms`，`real_at_present mean 61.08 / med 55.05 / p99 85.90ms`，末窗 48.4/56.5ms；marker 100%（miss0/stale0）；exit=0/fatal=[]；`[wgc-lane] colq=0` 全程；out 稳态 119–120。
- **剩余 gap**：真机 88 窗中 80×100%，8 个 gap 窗（启动 gap2 + 7×gap1，共 9 帧）；因 lane 无队列丢帧、无 marker miss，剩余为 WGC/DWM 自身偶发未交付一帧（约 7 次/90s）。
- **复现台默认档回归**：`profile=lowlat lane=1 rawcap=4`、`colq=0 raw_drop=0`、strict 100%（20s 短窗），`lat 50.4/82.8ms`。

## 4. 已知剩余问题 / 后续方向

- WGC/DWM 固有偶发丢帧（~7 次/90s）不是消费端引起；如需进一步消减只能换更低延迟/更可靠的采集路径（stream 已因成本/延迟被否）。
- 真机长期稳定性/不同场景仍需继续采样；`pf-ratchet` 在低延迟档也会 1↔2 切换（当前低延迟 lane 下 worker 更及时，需观察日志噪声）。
- 验证工具本身开销大，仅限实验（`MGPU_WGC_VERIFY*` 默认关闭）；`MGPU_WGC_LANE=0` 可回退旧路径对照。
- 尚未真机验证的游戏侧场景：长时间运行、菜单/切场景、不同分辨率/HDR 配置。
- 新对话可直接按本文档 + 57 文档 §6.5.17–6.5.30 继续；部署目录 `E:\mgpu_trackb_test`。
