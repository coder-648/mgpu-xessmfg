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

## 5. 追加：2026-12-19 真机长跑（启动→进世界→菜单/场景）暴露的问题与修复
见 57 文档 §6.5.31。要点：
- 1X/菜单：生产端 marker 冻结/缺失时 lane 的 fid 去重把实时菜单帧全丢了 → worker Skip、
  `pf_q.take()` 卡 ~1s。已加 `WgcCapture::set_onex`（跳过 marker 去重/解码）+ lane 预取 1X 不 Skip。
- gap 伪影：self-pair 批次 MV scale 未归零；且退出 1X 后第一批 Execute 未触发 self-pair
  （沿用旧 previous/MV）。已修 `own_presenter_win.cpp` / `host_present_win.cpp`。
- 构建已发布 `bin\mgpu_vrr_host.exe`（23:11），待真机复测确认。


## 6. 追加：2026-12-19 第二轮真机长跑（日志 game2077_long_20261219_231618）
- 已回滚 self-pair 的 MV scale=0（导致 222 次 `Execute FAILED -4`）。
- 菜单偶发「卡死」：暂停菜单原生 ~40fps 时 1X acquire 仍做 8ms 重试等待 + WGC 不抓光标。
  已改为 onex 下非阻塞取帧（120Hz 重复最近真帧）并默认捕获光标（`MGPU_WGC_CURSOR=0` 可关）。
- DLSS 质量档：`render<output` 时 `dlssg_provider` 丢 SR-lane MV、producer 忽略小尺寸记录，
  FG 回退 1X（设计限制）。切回 DLAA 崩溃已做状态清理防护（xm_record_win.cpp）；根治需支持
  MV/DP 尺寸动态变更与上采样。
- 已重新构建并部署（mgpu_vrr_host.exe 23:45:15 / xess_mfg_producer.dll 23:45:08）。

## 7. 追加：方案 A —— 1X/no-pending 路径补上限帧（2026-12-19 23:53）
- 背景：producer `api_present` 在 `!g_pending.valid`（菜单/加载时游戏不调用 DLSS-G Evaluate）
  直接早退，限帧器从未被调用（长跑菜单期 `lim(calls=0 engage=0)`），consumer 写的
  `cap_max_hz=120 / df_lim_k=1` 在 1X 实际不生效。
- 改动（`src/transport/xm_producer_win.cpp`）：no-pending 早退前，若
  `g_sync && g_pace_on && g_psess_engage`，同样调用 `g_pacer.before_present()` → 需要则
  `wait_until_us()` → `g_pacer.after_present()`，并计入 `lim_calls/lim_engoff/lim_waits`。
  不写 `fg_enabled/pub_*`。1X 下 `df_lim_k=1`、`cap_max_hz=120` ⇒ `cap_tick≈8.33ms`（≤120Hz）。
- 影响：重场景暂停菜单（原生~40fps）不受影响；简单菜单/加载若超过 120fps 会被限到 120，
  兑现“全程 ≤ panel_hz”。
- 构建/部署：`xess_mfg_producer.dll` 23:53:07 已发布并 `_deploy_once.bat` 部署到游戏目录。

## 8. 追加：颜色/MV/Depth 动态尺寸（2026-12-20 00:05）
- provider 不再丢 render<output 的 SR-lane MV/DP；`render_w/h`=MV 实际尺寸、`output_w/h`=颜色尺寸。
- producer 支持 shrink/grow/patch 变化异步重排槽（缩小需连续 15 帧防其它 NGX 特征插播误判）。
- consumer ring 重开移到 worker 线程并与 presenter `ring_mu` 互斥；更新 ssw/ssh/up/prefetch。
- 颜色：`WgcCapture::refresh_size()` 窗口尺寸变化重建 WGC 池；ColourBridge 源尺寸变化只重建
  source、保留 sink（输出固定 4K）。
- 已构建并部署（mgpu_vrr_host.exe / fakerFG.dll / xess_mfg_producer.dll 00:04），待真机验证。

## 9. 追加：复现台验证 —— 动态尺寸 + 异常情况（2026-12-20 00:40）

复现台（`bench\fr_harness.exe` + `bench\perf\run_scenarios_win.py`）用 v18_raw 真机数据集
（48 帧，colour/MV/DP 由 harness 按目标尺寸降采样）验证第 8 节的动态尺寸实现，并加异常场景。
运行条件：harness 30Hz、WGC 颜色、lane=1、marker 读写开、LAGMARK=0、`MGPU_FR_CODEC=1`、
`ME/DP=fr_direct`，warmup 30s + 运行 20–24s。

### 9.1 复现台新增开关（`tools/fm_fakefg_win.cpp`）
- `HARNESS_SIZE_SCRIPT="outW,outH,mvW,mvH,dpW,dpH:frames;..."`（段间 `;`；按帧循环）
  → 段切换时 `flush` 等 GPU idle 后：`ResizeBuffers` + `SetWindowPos`（输出/颜色）、
  重建 MV/DP 纹理与逐帧上传缓冲；数据集按目标尺寸预降采样并缓存。
- `HARNESS_NO_MV=1` / `HARNESS_NO_DEPTH=1`：对应 stream `resource=null`（宽度/高=0）。
- `HARNESS_DROP_MV_EVERY=N` / `HARNESS_DROP_DEPTH_EVERY=N`：每 N 帧丢 1 帧。
- `HARNESS_MV_DP_MISMATCH=1`：强制 DP = 0.75×MV 尺寸（不一致）。
- `MGPU_HARNESS_MAX_FRAMES=N`：数据集加载帧数上限（加速 warmup）。

### 9.2 复现台发现并修复的两个设备移除（已构建部署 00:17）
1. `decode_to_local` 的 scratch 纹理只在首次创建时定型（2227x1253）→ 重排版到 3840x2160 后
   按旧尺寸解码，UAV 写/拷贝 box 越界 → `DXGI_ERROR_INVALID_CALL` 设备移除。
   修：按 `(w,h,format)` 校验并重建 scratch（`src/transport/xm_consumer_transport_win.cpp`）。
2. `host_maybe_reinit_ring` 未重建 prefetch 槽尺寸 pool（旧 2227x1253）→ 新槽尺寸 box 拷入
   越界 `CopyTextureRegion`。修：重排版后重建 `mv_pool/dep_pool`（`src/runtime/host_pacing_win.cpp`）。

### 9.3 结果（无一次 device removed / Execute FAILED）

| 场景 | 尺寸变化 | 结果 |
|---|---|---|
| `ds_dyn_mv_sizes` | MV/DP 4K→2560x1440→2227x1253→4K 每 2s，输出 4K | ring re-init + pool rebuilt 每次成功；pair2 稳态 100%；marker ok=600/0；out_real≈90（重排期间 1X） |
| `ds_dyn_mv_pf1_lane1` | 同上 + `PF_THREAD=1` + `lowlat` | worker 线程重开 ring 与 presenter 互斥正常；0 设备移除；pair2 稳态 100% |
| `ds_dyn_colour_out` | 输出/颜色 4K↔2K（MV/DP 同步） | `[wgc] item size changed` + `[colour] source size ... (sink kept 3840x2160)` 各 8 次；marker ok=295/5；pair2 93% |
| `ds_dyn_mixed_pf1` | 输出 4K→2K 与 MV/DP 3840→2560→2227 同时变 + PF_THREAD=1 | ring re-init / WGC 重建 / 颜色 source 重建同时发生仍稳定；pair2 100%；marker ok=295/5 |
| `ds_dyn_mismatch` | 4K 匹配 → 2560/2227 不一致 → 2560/2560 恢复 → 4K/4K 恢复 | 不一致段 producer 拒绝记录→consumer 1X（`pub stall`）；恢复后 ring re-init + FG 恢复；pair2 100%；marker ok=300/0 |
| `ds_drop_mv_every` | 每 7 帧无 MV | 无崩溃；pair2 100%；marker ok=300/0；out_real≈94.8 |
| `ds_no_mv` | 始终无 MV | producer 不做槽布局 → consumer 打印 `xm producer not ready` 后 exit=9 干净退出（无崩溃/无设备移除） |
| `ds_no_depth` | 始终无 Depth | 同 `ds_no_mv`：exit=9 干净退出 |
| `ds_mvdp_mismatch` | MV 与 DP 尺寸始终不一致 | producer 每帧拒绝记录（不布局）→ consumer exit=9 干净退出 |

### 9.4 观察 / 后续
- producer 重排版本身会短暂停发（约 0.2–0.6s，1GB 槽重建），consumer 走 1X 后自动恢复；
  首次重排后 consumer 有 ~5 个批次 `MV/Depth copy+upscale failed -> skip frame`（瞬态，其后恢复）。
- 「始终无 MV / 始终 MV-DP 不一致」时 producer 不会建槽，consumer 以 exit=9 退出（安全但不够友好）；
  若要支持“游戏永远不给 MV”应让 consumer 在无 ring 时停留 1X 而不是退出（真机不触发：
  2077 即使菜单也发 DLSS-G 记录）。
- 后续：用同一套 `run_scenarios_win.py` 场景做真机 DLSS 档位切换回归（对照 9.3 行为）。

## 10. 追加：真机启动标题界面白屏修复（2026-12-20 00:36）
- 现象（日志 game2077_long_20261220_003018）：进游戏开始界面白屏；consumer 打印
  `1X: fg_enabled=0 -> FG off` 后 1~2 秒内只拿到 34 帧 WGC 颜色，随后 `[wf] capture=0.0ms`、
  `[colour] update` 完全不再出现（WGC 帧池不再被消费）⇒ 覆盖层冻结在进入 1X 前的最后一帧
  （启动白屏）；同时 producer 停发后 `hb_producer_ms` 不再更新 ⇒ consumer `ConnectedRun -> Searching`。
- 根因：`stage_capture` lane 预取门 `if (lane_mode && (h.cap_fid == 0 || h.cap_fid == h.pair_last_fid))`
  在进入 1X 的瞬间若 `cap_fid != pair_last_fid`（配对 miss / self-pair 后），`drain_game` 一次也不调用
  ⇒ WGC 永不消费。23:45 加入的 onex 非阻塞 acquire 使该路径首次被真机触发。
- 修复：
  1. `host_pipeline_win.cpp`：`onex_pre = pf_fg1x() || mv_starve1x || ring.unsupported()`；
     `if (lane_mode && (onex_pre || cap_fid==0 || cap_fid==pair_last_fid))` 每轮 drain；
     `got_pre` 时置 `h.col_pre_drained = true`（下游直接消费，不再重复 drain）。
  2. `xm_producer_win.cpp`：api_present 的 no-pending 早退路径同样刷新 `g_sync->hb_producer_ms`，
     菜单/1X 期 consumer 不再误判生产端失联（保持 ConnectedRun，不再反复 Searching）。
- 构建/部署：mgpu_vrr_host.exe 00:35:55、xess_mfg_producer.dll 00:35:55，`_deploy_once.bat` 已部署。

## 11. 追加：DLSS 档位切换 FG 异常/低占用/伪影修复（2026-12-20 00:46）
- 现象（日志 game2077_long_20261220_003746）：DLAA→质量档后 FG 不可用、平衡档输入 ~8fps/渲染卡占用极低、切回 DLAA 大量伪影。
- 根因：`patch_dims_from_frame` 原先优先取 record 里 BACKBUFFER 的 desc 作为 patch 几何；DLSS 上采样档位下
  游戏部分 record 的 bb 是渲染分辨率（2560x1440/2227x1253）、部分仍是输出分辨率（3840x2160）⇒
  patch 尺寸每帧在 4K↔2K 抖动 ⇒ `patch_changed` 触发 re-layout（本次长跑 226 次 `size CHANGE`，
  consumer 反复 `ring re-init 2560x1440->2560x1440`）⇒ 槽 1GB 反复重建阻塞 record/publish
  （输入 ~8fps、限帧/呈现节奏崩坏、GPU 占用低），且 `shrink_only` 因 `!patch_changed` 不成立
  使平衡档切换也走立即重排；切回 DLAA 后代际/历史污染产生伪影。
- 修复（`src/transport/xm_record_win.cpp`）：
  1. `patch_dims_from_frame` 改为**优先 `f->output_w/h`**（provider 填的稳定输出尺寸），bb desc 仅兜底；
  2. `patch_changed` 只在 UI patch 流实际分配槽（plan ui slots≠0）时才作为 re-layout 判据；
  3. bb 资源 desc 与 patch 几何不一致时仅本帧 `patch off`（清 `g_pending.bb`，不影响 MV/DP/FG）。
- 构建/部署：xess_mfg_producer.dll 00:45:02 已构建并部署到 bin + 游戏目录（mgpu_vrr_host.exe 仍为 00:35:55）。

## 12. 追加：UI patch / UI 流 / HUDless 默认关闭（消费端 plan 驱动，2026-12-20 00:52）
- 成本/收益评估后 UI 合成性价比过低，默认关闭：
  - 代码默认：`g_ui_patch=false`（xm_producer_lifecycle_win.cpp / xm_producer_state_win.cpp）、
    `tag_hudless=false`（host_init_win.cpp / consumer_main_win.cpp / consumer_v3_win.cpp）；
    需实验时显式 `MGPU_UI_PATCH=1` / `MGPU_TAG_HUDLESS=1` / `MGPU_OWN_UI_MODE=0|4`。
  - `prod_2077.bat`：`MGPU_UI_PATCH=0`、`MGPU_UI_OFF=1`、`MGPU_UI_SPARSE=0`；
  - `cons_2077.bat`：`MGPU_UI_OFF=1`、`MGPU_TAG_HUDLESS=0`、`MGPU_HUDLESS_LUT=0`（`MGPU_OWN_UI_MODE=1` 保持）。
- 效果：plan 的 ui 流带 kStreamFlagOff（`ui(... f1)`）→ producer `ui_slots=0`/`lreq.ui_patch=false`，
  不 synth/encode patch、不读 HUDless；consumer 不重建 HUDless。
- 修正：是否传 UI/patch/颜色/MV/DP 及协议参数**由消费者 TransportPlan 决定**（生产端只按 plan 提供），
  生产端不再用本地 `MGPU_UI_PATCH` 默认值改行为：
  - `xm_tx_layout_win.cpp`：`lreq.ui_slots = ui_off_plan ? 0 : 4`、`lreq.ui_patch = !ui_off_plan`、
    canonical 门槛 `!ui_off_plan && (!ui_on || ui_slots==0)`（去掉 `g_ui_patch`）；
  - `xm_record_win.cpp` / `xm_present_streams_win.cpp`：patch 门控只看 UI 流槽/codec（plan 结果）；
    `ui_patch_used = spec(ui).slots!=0 && !stream_off(spec(ui))`；
  - `g_ui_patch` 恢复默认 true 仅作诊断日志；`prod_2077.bat` 不再设 `MGPU_UI_PATCH/MGPU_UI_OFF`；
  - 默认关闭由消费端表达：`cons_2077.bat` 的 `MGPU_OWN_UI_MODE=1` + `MGPU_UI_OFF=1`（plan ui 流
    带 kStreamFlagOff）以及 `MGPU_TAG_HUDLESS=0` / `MGPU_HUDLESS_LUT=0`；
  - 默认关闭 = 消费者不请求；开 UI 只需消费者设 `MGPU_UI_OFF=0` / `MGPU_OWN_UI_MODE=0|4`（+`MGPU_TAG_HUDLESS=1`）。
- 构建/部署：xess_mfg_producer.dll 00:51:34 已部署（host 仍 00:48:25）。

## 13. 追加：DLSS 档位切换伪影 + 自动 k 不降（2026-12-20 01:02）
- 日志 game2077_long_20261220_005236：切档只产生 3 次 re-layout（3840→2560→2227→3840，patch 稳定 3840），
  但切档后 FG 大量伪影（切回 DLAA 仍残留）；自动档一直 k=4（质量档下 `cap: HeldAtC ... wait=23ms in=30 nat=94~100`）。
- 根因 1（伪影）：`host_present_win.cpp` 选择 MV/DP 源时，码流 local 直喂分支条件里仍写着
  `h.ssw == h.W && h.ssh == h.H`；DLSS 质量/平衡档 `ssw/ssh`（2560x1440 / 2227x1253）≠ 输出 4K
  ⇒ 回退到 `up2` 上采样纹理。而 `MGPU_MV_UPSCALE` 默认关，`stage_prepare` 的 `need_up=false`
  ⇒ `up2` 从未写入（旧值/零/NaN）⇒ XeFG 读脏 MV/DP 出大片伪影（diag3：`cur.mv nonzero=1561/4096
  maxabs=65535`、`cur.dp 0/4096`），历史污染后切回 DLAA 仍残留。修复：去掉 `ssw==W` 限制，
  只要有 local 就直喂（mw/mh/dw/dh 已按资源 desc 传）。
- 根因 2（切档后残留）：ring 重排会 `shutdown()` 释放旧的 `mv_local_/depth_local_`，但
  `own_presenter` 缓存的 `prevMvRes/prevDepthRes` 仍指向旧 texture（悬空/尺寸不符），下一批
  Execute 的 previous 读到脏资源。修复：新增 `own_presenter_invalidate_prev()`（清 prev 指针/
  havePrevBatch/havePrevConst 并 forceSelfPair）；`host_maybe_reinit_ring` 在尺寸变化时置
  `HostCtx::own_prev_invalid`，呈现线程 Execute 前消费并清零 `s_last_exec_seq`（首帧 self-pair）。
- 根因 3（自动 k 不降）：限帧器把输入钉到 C/k 后 `period_p50` ≡ 33.3ms(30Hz)，`plan_k_step` 的
  `fin_hz=1e6/period_p50` ⇒ kfit=ceil(120/30)=4，看不到真实能力（`nat=1e6/(period−wait)≈95Hz`）。
  修复：`host_pacing_win.cpp` 在 RUN 规划前用 wait 补偿 `pin.fin_hz = 1e6/(period_p50 − wait_p50)`
  （与 k_capacity 的 nat 同口径）；质量档 nat≈95 → kfit≈2，KSwitchGuard 会按迟滞/稳定窗 4→3→2。
- 构建/部署：`mgpu_vrr_host.exe` 01:01:46（已含全部修复，已 `_deploy_once.bat`）；producer 仍 00:51:34。

## 14. 追加：切档后白色色块 + 自动 k 抖动（2026-12-20 01:16）
- 日志 game2077_long_20261220_010301：切档后 `diag3 cur.mv/cur.dp` 部分为 0xFFFF/NaN（脏）；自动 k 出现
  `ctl RUN -> k=1`（非法档）并在 1/2/3/4 间每秒抖动（`fin=33/40/53/91/138/206`）。
- 修复：
  1. **k 下限/平滑**（`host_pacing_win.cpp`）：RUN 规划输入 `pin.fin_hz` 改用 `nat=1e6/work_p50`
     （去掉限帧 wait 的真实能力，与 cap 日志 nat 同口径），并对最近 8 拍取中位数平滑
     （避免 work 6↔12ms → nat 160↔80 导致 2/3/4 抖动）；`plan_k_step` 结果夹紧 `[2, k_max]`、
     `applied_k<2 → 2`。k=1 时 `own_presenter_set_k` 夹到 2 而 `set_interp(0)` 给库 0 帧 →
     插值输出未写（白色块），故禁止。
  2. **prefetch up2 门控**（`host_pipeline_win.cpp`）：DLSS 上采样档（ssw!=W）下 prefetch 仍每批
     记录 MvDepthUpscale（无人消费、纯浪费 GPU）；现在只有 `MGPU_MV_UPSCALE=1` 才做。
  3. **meta 诊断**（`xm_record_win.cpp`）：`record: meta f->mv=(..) render=.. output=..` 在值变化时
     打印（≤2/s），用于核对切档后两条 lane 的 output/mv_scale（下次真机日志可据此定位
     若仍存在 MV 归一化/lane 不一致问题）。
- 构建/部署：mgpu_vrr_host.exe 01:14:34、xess_mfg_producer.dll 01:15:25，已 `_deploy_once.bat`。

## 15. 追加：尺寸变化 = 全链路重置（含 XeFG 模型重建）（2026-12-20 01:25）
- 日志 game2077_long_20261220_011714：质量档进入正常（k 在 2↔3 抖动也不出问题）；切到 DLAA
  （唯一一次 2560→3840 re-layout）后出现大量伪影。`record: meta` 显示切档后两 lane
  mv_scale=(3840,2160)、render=3840（归一化一致），传输/资源均已正常。
- 结论（用户判断一致）：本质是**重置**问题 —— 颜色/MV/Depth 尺寸变化时，除了传输链路
  （anchor/ring 重开）与资源（local/pool/WGC/ColourBridge）重置外，**XeFG 模型/上下文必须重置**；
  own 路径的 ExecuteParams 没有 resetHistory 字段，self-pair 清不干净库内 history/模型状态。
- 本轮实现（`host_present_win.cpp` / `own_presenter_win.cpp/.h` / `host_pacing_win.cpp` / `host_ctx.h`）：
  - `host_maybe_reinit_ring` 尺寸变化时置 `HostCtx::own_recreate`；
  - 主线程 `stage_record_own`（do_exec=true，持 ring_mu）消费该标志：先
    `own_presenter_wait_idle` + 等 h.fence / copy_fence → `own_presenter_create(...)` 新建
    XeFG 上下文/模型 → `own_presenter_destroy(old)` → 重设 common_scratch / set_k /
    set_real_only / invalidate_prev（havePrev=true + forceSelfPair）→ 为当前批重做一次
    A 段 sink→realTex 拷贝（q_copy 或主队列）→ 打印 `[own] presenter RECREATED (XeFG model reset)`。
  - 失败则保留旧实例（仅 invalidate_prev 兜底）。
- k 变化（尺寸不变、仅负载变化）**不需要**重建模型：本轮质量档 k 2↔3 动态变化期间画面正常；
  ExecuteParams.interpolatedFrames 本就按批传入，XeFG 支持动态插帧数。只需避免非法 k=1 与
  过度抖动（上轮已夹 k≥2 + nat 中位平滑）。
- 构建/部署：mgpu_vrr_host.exe 01:24:29（已 `_deploy_once.bat`）；producer 仍 01:15:25。

## 16. 追加：自动 k 周期振荡修复（复现台验证，2026-12-20 02:00）
- 现象（日志 game2077_long_20261220_013110）：DLAA 稳定档下 k 周期性 4→3→2→3→4（约每 1~1.5s 一次），
  用户观感为"无法稳定 120Hz、周期性升降帧率"（并非 XeFG 重建，`recreating OwnPresenter`=0）。
- 根因：上一版用 `1e6/work_p50` 估自然帧率是**错的** —— 限帧 wait 插在 Present 钩子里与游戏 GPU
  渲染重叠：k=4（wait≈22ms）时 work_p50 被压到 12ms→"92fps"，k=2（wait≈0）时才是真值 26ms/38fps；
  planner 在 k=4 认为该降、到 k=2 认为该升 → 周期振荡。
- 修复（`host_pacing_win.cpp`）：
  1. `pin.fin_hz` 恢复用 `period_p50`（仅未回压时=真实输入率）；**限帧器回压中（holding：
     wait>1500us 且 >20% period）不做规划**（period 是被钉住的 C/k，无能力信息）→ 不再振荡。
  2. 降 k 改为**探针**：holding 且 out>=116 时每 6s 试降一档；窗口 3.5s（out_meas 1s 窗需 2 个
     窗口才干净），out>=118 接受并把该 k 记为 floor（输出保持期间禁止规划器抬回），否则回退；
     失败退避 30s→60s→120s；`MGPU_K_PROBE=0` 可关。
  3. 规划器在 out>=116 或 <116 未持续 3s 时不允许抬 k（防测量瞬态抬档）；floor 需持续 <115
     超 5s 才放开。
  * 实现期发现并修掉单位 bug：el/退避等阈值原写成秒（3.5/30.0）而 tn 是 ms → 探针首个 50ms tick
    就判定超时；全部改为 ms（3500/30000…）。
- 复现台验证（`run_scenarios_win.py`，auto 档 MGPU_HOST_FG_K=0）：
  - `auto_steady_30`：k=4 稳定，0 次换档，out=120.0；
  - `auto_steady_40`：k=3 稳定，out=120.0；
  - `auto_steady_60`：探针 3→2 OK（out=120, in=60）后保持 k=2，不再被抬回/无振荡；
  - `auto_steady_38`（新增回归场景）：探针 4→3 FAILED（out=114）→ 回退 4（退避 30s），k=4 稳定。
- 部署：mgpu_vrr_host.exe 01:59:23。

## 17. 切 DLSS 档位后伪影/白点：fr_codec 非对齐 tile 边界 bug（2026-12-20 02:20）

### 现象（真机 `game2077_long_20261220_020131`，DLAA→质量→平衡→DLAA）
- `size CHANGE` 仅 3 次（3840→2560→2227→3840，patch 恒 3840），ring re-init / presenter RECREATED 各 3 次，k 在质量/平衡=3（探针 3→2 失败回退 3，符合预期）。
- 但质量/平衡期间画面有伪影 + **少量白点**；回到 DLAA 后仍大量伪影。
- 查 `fr_codec`：用真机 v18_raw 数据集裁剪（`fr_codec_gpu_test --shared`）做往返校验：
  - 3840x2160 MV/DP：PASS（bit-exact）；2560x1440 MV/DP：PASS；
  - **2227x1253（DLSS 平衡档渲染分辨率）MV/DP：FAIL —— 0.28% 像素不一致、maxdiff 巨大**。

### 根因
`src/shaders`/`bench/fr_codec.hlsl` 的 32×8 tile 编解码对部分 tile（`pw<32` 或 `ph<8`）
错误地使用固定 `kTileW=32` 做行 stride：
- Encode：像素加载 `y0 = ty + t/kTileW, x0 = tx + t%kTileW`、残差参考 `p1 % kTileW` 都用 32；
- Decode：raw/sparse 路径坐标、phase2 的 `c=t%kTileW, r=t/kTileW`、行内前缀、column-0 链同样用 32。
⇒ 最后一行/列 tile 的像素顺序错位，解码得到错值（0.28% 像素）→ 插值帧出现散点/白点。
2560x1440 与 2227x1253 的区别就是 `W%32 / H%8` 是否对齐（2560/1440、3840/2160 对齐）。

### 修复
把上述 `kTileW` 换成 `pw`（部分 tile 的实际宽；整 tile pw==kTileW 时字节流与原来完全一致）：
- Encode：像素加载 `t/pw, t%pw`；残差参考 `(p1 % pw) ? p1-1 : p1-pw`；
- Decode：raw/sparse `t/pw, t%pw`；phase2 `c=t%pw, r=t/pw`；行内前缀 `g_z[(t-1)*NW+l]`；column-0 链 `g_z[(rr*pw-1)*NW+l]`。

### 验证（`fr_codec_gpu_test --shared`，固定新 fxc CSO）
| 尺寸 | 结果 |
|---|---|
| 3840x2160 MV/DP | PASS bit-exact |
| 2560x1440 MV/DP | PASS bit-exact |
| **2227x1253 MV/DP** | **PASS bit-exact（修复前 FAIL 0.28%）** |
| 1333x777 / 1919x1079（随机+零混合） | PASS bit-exact |

复现台 `ds_dyn_mv_sizes`（v18_raw，3840→2560→2227 循环）修复后重跑：每次 size change 均触发
`ring re-init` + `presenter RECREATED (XeFG model reset)`，无 device removed / Execute failed，
`pair2 strict 96.7%`（1 个 gap），`marker ok=600 fail=0`。

### 顺带修（诊断路径本身有副作用）
`own_presenter_win.cpp` `DiagReadback()`：`block()` 读回真实状态是 `NON_PIXEL_SHADER_RESOURCE`
（real/MV/DP），但代码写死 `from=COMMON` 且读完还原成 COMMON ⇒ 每 240 批（`MGPU_OWN_DIAG=1`）
把当批槽的 real/MV/DP 留在 COMMON，下一轮 decode 的 `Bar(dst, NON_PIXEL_SR->COPY_DEST)` 声明错，
可能偶发解码异常（白点/残影）。已改为传真实状态并还原。
`host_present_win.cpp`：`[diag3] consts/fm.mv_scale` 除了第 120 批外，改为**常量/几何变化时(≤2Hz)**也打印
（含 render_w/h、ssw、k）→ 下次真机可直接核对切档后的 view/proj/jitter/mv_scale。

### 部署
- `fr_codec.hlsl`（repo: `tools/perf/win/fr_codec.hlsl`、E: `src/tools/perf/win/`）→ `build_fr_cso.bat`
  重编全部 `fr_*.cso` → `bin/shaders` + `bench/cso` + 游戏目录 `shaders`（02:14–02:15）；
- `bin\mgpu_vrr_host.exe` 02:18:57（DiagReadback 状态修复 + consts 变化打印）；`_deploy_once.bat` `[OK]`。

### 待真机复测确认
- 平衡档白点应消失（codec 已 bit-exact）；
- 若 DLAA 切回后的伪影仍在，看新增的 `[diag3] consts`（view0/proj0/proj5/jitter/mv_scale/render=…）
  是否在切档后失真（相机退化→兜底 60° 投影）或 `fm.render=` 与 `ssw` 不一致，以及 `[diag3] cur.mv/cur.dp`
  是否仍有 NaN(0xFFFF) 采样。

## 18. 切 DLSS 档位：屏幕边缘伪影 = mv_scale 被二次归一化（2026-12-20 02:33）

### 本轮真机日志（game2077_long_20261220_022315）逐项核对元数据
| 项目 | DLAA 初段 | 质量 (2560x1440) | 平衡 (2227x1253) | 回 DLAA |
|---|---|---|---|---|
| producer `record: meta` mv_scale | (3840,2160) | (2560,1440) | (2227,1253) | (3840,2160) |
| `fm.render` / 环 ssw | 3840x2160 | 2560x1440 | 2227x1253 | 3840x2160 |
| `[diag3] consts` mv_scale（host 传入） | (3840,2160) | **(3840,2160)** | **(3840,2160)** | (3840,2160) |
| jitter（±0.5 内，每帧变） | 正常 | 正常 | 正常 | 正常 |
| proj0 / proj5（aspect 恒 1.778） | 0.977/1.737（初段兜底 60°） | 1.179/2.096 | 1.179/2.096 | 1.179/2.096 |
| view0 | 0.721 | 随相机 | 随相机 | 随相机 |
| k | 4（探针 4→3 失败回退） | 3（探针 4→3 OK，3→2 失败） | 3 | 4 |
| `cur.mv/cur.dp` maxabs(diag3) | 33902/15001 | NaN 采样(65535)但4X-VERDICT TRUE-4X | 同左 | 正常 |
| pair2 strict / marker | 100% / 100% | 100% / 100% | 100% / 100% | 100% / 100% |

结论：除 mv_scale 外所有元数据（render/output 几何、jitter、view/proj、k、配对）都随 DLSS 档位自动正确变化。

### 根因（屏幕边缘伪影）
`host_present_win.cpp` 把 `fm.mv_scale`（= mvecScale×MV纹理宽 = 渲染尺寸像素，生产端已算好）
再乘 `h.W/fm.render_w` 归一化到输出宽（2560→3840 = 1.5×，2227→3840 = 1.72×）。
但对照参考实现 lock_frame（`modules/140_frame.inc`："XeFG's definition of 'pixels' has to agree with
the depth/MV grid it gets"、`faker_fg/proxy_streamline.cpp` mvecScale×MV 宽后 verbatim 传）——
**XeFG 的 motionVectorScale 就是 MV/Depth 网格像素**，库自己用 MV 资源宽高与 Frame.outputWidth/Height 换算。
⇒ 质量/平衡档位移整体放大 1.5/1.72 倍，大位移/边缘区域被拉出屏幕 → 屏幕边缘伪影；
DLAA 时 render=output 乘 1，从未暴露。

### 修复
`host_present_win.cpp` 两处（own 路径 + library 路径）删除 `× (h.W/fm.render_w)` 缩放，
`kconsts.mv_scale_x/y = fm.mv_scale_x/y` **verbatim**。
修复后预期 `[diag3] consts`：质量=2560x1440、平衡=2227x1253、DLAA=3840x2160。

### 部署
`bin\mgpu_vrr_host.exe` 02:32:40（`_deploy_once.bat` `[OK]`）。

### DLAA 切回后伪影说明
本轮日志中 DLAA 切回后的数据与元数据全部正确（fm.mv_scale=(3840,2160) render=3840，proj/jitter/k 正常，
pair2 100%、无 gap、`cur.mv/cur.dp` maxabs 33902/15001 正常，recreate 后首个 4X-CHECK TRUE-4X）。
若 mv_scale 修正后 DLAA 切回仍有伪影，下一步需要抓帧对比（回 DLAA 后与全新启动 DLAA 的输出帧 dump）
以区分是 XeFG 在重建 context 后的模型瞬态还是其它输入差异。

## 19. `in` 指标口径修正 + 平衡档 k=2 失败复盘（2026-12-20 02:40）

### `in` 是什么（旧口径）
`host_window_win.cpp`: `in_hz = Δcap_frames×1000/Δt`，而 `cap_frames` 只在
`host_colour_wgc_win.cpp acquire()` 成功拿到一帧颜色时 `++` ⇒ **`in` = 我们取到/批的速率**
（被限帧器 Hold 钉成 C/k；低 k 时还受消费循环吞吐限制），**不是游戏原始输入帧率**。
真正能代表“游戏能供多少”的是生产端发布率（共享 ctl.frames_published）与 `[host] cap:` 的
`nat/work_p50`。

### 平衡档 `k probe 3→2` 期间生产端度量（该轮 metrics.jsonl）
| 秒 | 生产端 pub/s | acc_p50(限帧 tick) | work_p50 | 消费端 in / out_meas / loop |
|---|---|---|---|---|
| 起探针+0s | 42 | 15757us | 10.9ms | 42 / — (过渡) |
| +1s | 58 | 16672us | 10.8ms | 56.3 / 115.6 / 17.66ms |
| +2s | **60.0** | 16670us | 10.6ms | 59.5 / **120.1** / 16.82ms |
| +3s | 58 | 16673us | **16.1ms** | 54.5 / 109.0 / 18.29ms |
| +4s | 54 | 16777us | 16.3ms | (revert 3) |

- 平衡档**能力确实够 60**：work_p50 10.6–10.9ms（≈92Hz 能力，用户口径 ~90Hz），
  +2s 秒生产端 pub/s=60.0、消费端 in=59.5、out_meas=120.1（k=2 真跑出 60×2）。
- +1s 失败原因是**消费侧吞吐**：限帧器已 Hold（producer 想按 16.67ms 走），消费循环却要 17.66ms/批
  （`[own] take` 2.85ms 等 worker + XeFG exec 15.63ms/批），只能取到 56.3 批/s。
- +3s 是**游戏瞬时掉帧**：work_p50 10.6→16.1ms（≈61Hz），限帧器转 Free，生产端 pub 58→54，
  消费侧 18.29ms/批 → in=54.5 → out=109.0。
- 探针判定：3.5s 超时只看**最后一秒** out_meas（109.0<118）→ FAILED → k 回 3，且前两次质量档
  3→2 失败使退避累计 120s，之后不再试。

结论：`in` 不是“原始输入”（用户记忆质量 ~70 / 平衡 ~90 属于 `nat/work` 口径）；
平衡档 k=2 失败 = 消费侧循环（exec 10.5–15.6ms + take 2.9–5.7ms，6750 每批 16.7ms 预算）
+ 一次 1s 游戏掉帧 + 探针只看尾窗。

### 本次改动
- `host_window_win.cpp`：`[host] rate=` 增加 `psup=%.1f`（= Δ`h.ring.published()`×1000/Δt，
  生产端发布帧率），与 `in`（我方取帧率）并列；下次一眼区分“供给不足”与“消费取不上来”。
- `bin\mgpu_vrr_host.exe` 02:39:01 已构建/部署（`_deploy_once.bat` `[OK]`）。

## 20. 切档瞬间的“跨档位两帧”与“给什么用什么”确认（2026-12-20 02:51）

### 1. “生产端给什么、消费端用什么” —— 当前已满足
- 颜色：WGC 窗口抓取（设计如此），输出/窗口尺寸；MV/Depth：来自同一条 xm ring，
  producer `record()` 拒绝 `md != dd`（`g_dbg_e_size`）⇒ 二者尺寸恒一致；consumer 用
  layout 的 `(width,height)` 解 MV/DP 到同尺寸 local 纹理，Execute 传 `mw/mh`（=资源 desc，二者相等）。
- **不做额外上采样**：`MGPU_MV_UPSCALE` 默认关（`up2` 只在显式开启时用）。
- `motionVectorScale`：上一轮已改为 producer 值 verbatim（`fm.mv_scale = mvecScale×MV宽`）。
  本轮日志证实：质量 `consts mv_scale=(2560,1440)`、平衡 `(2227,1253)`、DLAA `(3840,2160)`，
  与 `fm.mv_scale` / `fm.render` 完全一致（`[diag3] fm.mv_scale … render=… mv=…`）。
- Depth 在 XeFG 里没有独立 scale（只有 `INVERTED_DEPTH` 标志），无需传 scale。

### 2. “切回 DLAA 的最初两帧是否分属不同档位” —— **是，确有这个窗口**（本轮日志实锤）
`game2077_long_20261220_024121`：
- DLAA→质量：`834 [host] FG on` → `840 [own] pair gap seq 0->644 : self-pair`（**这次 Execute 用的是旧环 gen1：
  3840 槽 + 旧 consts 3840**）→ `pub stall -> 1X present colour` → `850 ring re-init 3840->2560` → recreate。
- 原因：`host_maybe_reinit_ring()` 之前 **200ms 节流**，生产者 re-layout（anchor gen 变化）后最多
  0.2s 才被发现；这段时间 FG 仍在用旧档位环（旧尺寸/旧 MV/旧常量）配新颜色跑 Execute ⇒
  会产生少量“跨档位”插值帧（看起来就是切档瞬间的伪影/白点）。
- 平衡→DLAA（1982 FG on → 1988 re-init）这次恰好没撞上（6 行内完成），但同样存在该风险。

### 3. 本次加固（已构建部署）
- `host_pacing_win.cpp`：`host_maybe_reinit_ring` 节流 **200ms → 8ms**（≈每批；`poll_reinit` 只比
  anchor generation，命中才真正重开）⇒ 检测延迟 ≤1 批，跨档位 Execute 最多 1 批，且随后
  `own_prev_invalid/recreate` 强制重建 presenter + 首批 self-pair，history 清空。
- `host_present_win.cpp`：防御性检查 —— 若 `mvRes/dpRes` 的 desc 尺寸不等（理论上 producer 已拒绝），
  本批 `set_force_self_pair(true)` 并打印 `[own] mv/dp size mismatch … -> self-pair this batch`，
  不产生错配插值帧。
- `bin\mgpu_vrr_host.exe` 02:50:27（`_deploy_once.bat` `[OK]`）。

### 4. 本轮白点 / 残余伪影线索
- 质量/平衡期间 diag3 未采到样；平衡 recreate 后的那次 diag3（行 1564）显示
  `cur.mv nonzero=0 maxabs=0`, `prev.mv maxabs=65535`, `cur.dp maxabs=65512`, `prev.dp maxabs=65535`
  （0xFFFF= NaN half / NaN float 特征）→ 需确认 2077 在上采样档的 MV/DP 是否含 NaN 哨兵像素
  （fr codec 无损，会原样传给 XeFG → 白点）。下次可让生产端 dump 数据集核对：
  `prod_2077.bat` 加 `MGPU_DUMP_DATASET=<dir>`（`MGPU_DUMP_FRAMES`/`MGPU_DUMP_EVERY` 可选），
  用 python 统计 `fNNN_mv.raw` 的 half NaN/Inf 数量。若确认有 NaN，可在 producer/consumer 侧
  对 MV/DP 做 NaN→0 清理 pass（或按 `mv_invalid_value` 处理）后再交 XeFG。

## 21. 切档彻底重置：尺寸变化时 consumer 丢弃旧档位批次 + 全量状态复位（2026-12-20 03:01）

### 设计（按“生产端给什么，消费端用什么” + 断开重连语义）
检测到 **颜色 / MV / Depth 任一尺寸变化** 时，consumer 不再“就地修补”，而是：
1. `HostCtx::layout_epoch` ++（`std::atomic<uint32_t>`，初值 1）——
   - MV/DP 尺寸变化：`host_maybe_reinit_ring()`（8ms 节流、≈每批）检测到 anchor gen/尺寸变化时 ++；
   - 颜色源尺寸变化：`WgcColourSource::acquire` 发现 WGC 帧 `fa.width/height` 变化时 ++（并置 recreate 等标志）。
2. **丢弃旧档位准备的批次**：worker `stage_pipeline` 填 `PrepSlot.epoch = h.layout_epoch`；
   呈现侧 `stage_present` take 后若 `sl.epoch != h.layout_epoch` ⇒ `ring.ack` + 直接 `Skip`
   （不 Execute、不 Present；日志 `[host] layout reset: drop stale batch (slot epoch X != Y, drop_n=…)`）。
   ⇒ 旧环/旧 MV 尺寸/旧常量 绝不会配新颜色进入 XeFG。
3. **重建 XeFG presenter（模型重置）**：首批新 epoch 批进入 `stage_record_own(do_exec=true)` 时
   销毁旧 OwnPresenter、新建（`[own] size change -> recreating OwnPresenter` → `RECREATED`）。
4. **复位 consumer 侧所有几何/帧序相关状态**（“断开重连”后的干净起点），打印
   `[own] consumer state reset for new layout (epoch=…, mv/dp=…)`：
   - `prev_mv_slot/mv_slot/mv_seq = 0`（旧环槽号/配对序号作废）
   - `pf_valid/pf_up2 = false`（旧 prefetch/up2 状态不沿用；池已按新尺寸重建）
   - `cur_fallback_degraded = false`
   - `ring.pair_update_watermark(0,0,0,reanchor=true)`（配对水位重锚）
   - `s_last_exec_seq = 0`（第一批强制 self-pair）
   - ring 本身：`poll_reinit` → `shutdown()+init()`（MV/DP local 纹理按新尺寸重建、shared slots 重开）
   - `k_reset_req` → `stage_pacing` 复位探针/floor/退避计数（`s_probe/s_floor_k/s_fail_n=0`，
     `s_next_probe = now+1.5s`），按新档位重新评估 k。
5. 补充防御：`mv/dp` desc 尺寸不等 → 本批强制 self-pair（`[own] mv/dp size mismatch …`）。

### 涉及文件
`include/mgpu/runtime/host_ctx.h`（PrepSlot.epoch / layout_epoch / k_reset_req / colour_w/h）
`src/runtime/host_pacing_win.cpp`（epoch++、k_reset_req、8ms 轮询）
`src/runtime/host_pipeline_win.cpp`（PrepSlot.epoch 打标）
`src/runtime/host_present_win.cpp`（stale-epoch drop、consumer state reset、mv/dp mismatch→self-pair）
`src/runtime/host_colour_wgc_win.cpp`（颜色尺寸变化 → epoch++ + recreate）

### 部署
`bin\mgpu_vrr_host.exe` **03:01:27**（`_deploy_once.bat` `[OK]`）；复现台 `ds_dyn_mv_sizes`
（3840→2560→2227→3840 循环）用于回归此路径（见下节验证）。

## 22. 颜色↔MV 配对审计 + MV/DP NaN/Inf 清理（2026-12-20 03:20）

### 本轮（game2077_long_20261220_030408）现象
- 质量白点消失（上一节全量重置生效）；DLAA 伪影仍在，质量/平衡也有一定伪影。
- 日志确认切档路径：`ring re-init → layout reset epoch=2/3/4 → consumer state reset → presenter RECREATED`
  三次全部按序发生，无 `drop stale batch`（8ms 轮询下 worker 先于 presenter 拿到新 epoch）。

### 颜色↔MV 配对审计（结论：帧身份配对是精确的）
- `[pair2] strict`：全程 `gap=0 fallback=0 miss=0`（除启动 3 次 `pair miss# why=no_seq12`）→ 100% seq1。
- `[pair] marker`：hits 全命中、misses ≤1、rate=100%，`wgc marker decode ok=… fail=0`。
- `[own] pair gap seq … self-pair`：全程 6 次（启动 5 + 1）。
- `[own] exec stats`：`fail=0`，`sameMv` 仅 5 次（120 批采样）。
- `[diag3] consts`：三档 `mv_scale` 与 `fm.mv_scale` 一致（3840/2560/2227），view/proj/jitter 正常且逐帧平滑。
⇒ 按 marker（seq12+ms12 exact）配出的 colour 与 MV 槽**同帧**，不存在“颜色配到邻帧 MV”的配对错误。

### 但发现 MV/DP 数据含 NaN（0xFFFF）—— 质量/平衡明显
`[diag3] cur.mv/prev.mv/cur.dp/prev.dp maxabs`：
- DLAA：34567 / 32781 / 14995 / 14996（正常）
- 切到质量后多次：`65535`、`65532`、`65534`、`65512`（half/float NaN 位型）且偶发 `nonzero=0/4096`（整块 0）。
- 平衡同样出现 65535。fr codec 无损 ⇒ NaN 原样传给 XeFG；NaN 位移会让插值整块拉飞/变白点，
  观感上很像“颜色/MV 错配”。来源待确认（可能：2077 渲染分辨率的 MV/Depth 含无效/未初始化像素；
  或我们 2560/2227 路径某处写入不完整）。

### 本次改动：fr_codec 编码端 NaN/Inf 清理（零额外 pass）
`bench/fr_codec.hlsl` 三处 `ldPix`（DEPTH32+DEPTH_FP16 / DEPTH32 / MV-default）：
- MV（R16G16_FLOAT）：half 指数位全 1（NaN/Inf）→ 0.0；
- Depth（R32_FLOAT）：float 指数位全 1 → 0u（reversed-Z far）。
正常有限值的字节流与原来逐字节相同。
验证：`fr_codec_gpu_test --shared`（新 CSO）2560_mv / 2227_dp / 3840_mv 仍 PASS bit-exact；
`build_fr_cso.bat` 重编全部 CSO → `bin/shaders`、`bench/cso`、经 `_deploy_once.bat` 同步到游戏目录 `shaders`。

### 若真机伪影仍在
下一步：`prod_2077.bat` 加 `MGPU_DUMP_DATASET=<dir>` 抓生产端输入 MV/DP（质量/平衡档），
离线统计 NaN 像素分布；若 NaN 来自游戏且清理后仍异常，则继续查 2560/2227 的 encode/decode 路径
（例如 producer 读 game MV 的 row-pitch/格式/资源是否在上采样档下不同）。

## 23. “切档后供给源变化”：两条 lane 的 record 竞争（2026-12-20 03:20）

### 日志事实（game2077_long_20261220_030408，按 rec2/meta 统计）
| 阶段 | rec2 打印 | output | mvres（MV 资源指针） |
|---|---|---|---|
| 初始 DLAA | 前 4 帧 2 条/帧（2 个 mvres），之后 `chg=false` 不再打印 | 3840 | C5E390 / 5BD6A0（交汇于单值） |
| 质量 2560 | 54 次 ≈1/s，**每帧 2 条 record** | **3840 与 2560 交替** | F7077B40 ↔ E9236BF0 |
| 平衡 2227 | 33 次 ≈1/s，**每帧 2 条 record** | **3840 与 2227 交替** | 59FD49CA0 ↔ 59FD40D30 |
| 回 DLAA | 仅 1 次（之后 `chg=false`） | 3840 | 单值 E95FBA2C40 |

含义：
- 2077 每帧会走**两条 lane**：SL tag lane（`mgpu_sl_fg_publish`，颜色=ScalingOutputColor）与 NGX Evaluate lane
  （`mgpu_do_eval`，颜色=DLSSG.Backbuffer）。DLAA 下两条 lane 的 (mv,depth,colour,jitter) 指针相同 ⇒
  `mgpu_publish_eval` 的 4ms 去重把第二条丢掉 ⇒ 只有 1 条 record；
  质量/平衡下两条 lane 的 colour 指针不同（4K vs 渲染分辨率）⇒ 去重失效 ⇒ **每帧 2 条 record 都进入
  `record()`**，各自覆盖 `g_pending`/`g_meta` 并各自往自己的颜色资源盖 marker。
- 但 `g_meta.frame_id = g_seq & 0xFFF`（g_seq 每次 **publish** ++，同一帧两条 record 同值），所以两条 lane
  盖出的 marker 码**相同** ⇒ 消费端 marker/pair 检查无法区分“发布的是哪条 lane 的 MV”。
- 最终发布的槽用的是**最后一条 record 的 g_pending（mv/dp/colour几何/常量）**。若两条 lane 的 MV/Depth 缓冲
  （F7077B40 vs E9236BF0）不是逐字节相同（它们是不同来源：DLSS-G 参数块 vs Streamline SR 参数块），
  就会表现为“颜色（WGC 4K 帧）与 MV 来源不一致”的伪影 —— 且随档位切换，两条 lane 的存在/顺序可能变化。
- 回 DLAA 后 rec2/meta 收敛为单值（去重恢复生效），但若上一档位期间被污染的 XeFG/历史…（已做全量重置）
  仍可能看到残留；另外 DLAA 下两条 lane 的 colour/mv 指针虽相同但 jitter 等字段来源不同（SL 常数 vs NGX 参数）。

### 本次新增诊断（已构建部署，03:18:59）
- `dlssg_sink.h`：`DlssgEvalInput.lane`；
- `dlssg_provider_win.cpp`：SL lane `lane=1`、NGX lane `lane=2` → `f.generation = in.lane`；
- `xm_record_win.cpp`：`g_meta._pad_v4 = f->generation`（随槽发布）；同一 `g_seq` 第二次 record 时打印
  `record: same-frame 2nd record g_seq=… lane=… (prev_lane=…) prev_mv=… new_mv=… output=… mv=…`；
  `rec2` 的 `gen=` 现在即 lane 号；
- `xm_present_publish_win.cpp`：`publish: lane=%u g_seq=… frame_key=… (last record wins)`（变化时 ≤1Hz）。

### 部署
`fakerFG.dll` / `xess_mfg_producer.dll` **03:18:59**（`bin` + 游戏目录 `dxgi/nvngx_dlssg/fakerFG/xess_mfg_producer`）；
fr_codec CSO（NaN 清理）03:14。下一次真机跑日志即可直接看出每个档位“谁赢了”。
若确认为双 lane 交替/错误 lane 胜出，修正方向：producer 在两条 lane 同时到达时**只接受
与输出颜色一致的 lane（ScalingOutputColour/4K lane）的 MV/DP**（或按固定优先级合并，确保
同帧的两条 record 只产生一次 g_pending，且 MV/DP/jitter/camera 与输出的 4K 颜色来自同一条 lane）。

## 24. 四次切换的 lane 一致性复查：第二笔 record 来自 upscaler lane（未 gate 到）（2026-12-20 03:34）

### 本轮日志（game2077_long_20261220_032735）
- 切换事件齐全：DLAA→质量→平衡→DLAA，`layout reset epoch=2/3/4` + `consumer state reset` + `presenter RECREATED` 全部按序；
- **平衡档 k 到 x2**：`k probe: 3 -> 2 OK (out=120.1) -> keep`（质量档 k=3；回 DLAA 后 `ctl RUN -> k=3 -> k=4`，探针 4→3 两次失败保留 4）——自动档在平衡档确实能降 k=2；
- **lane 仍不一致**：
  - `same-frame 2nd record` 19 次（启动段 g_seq 1..8 每帧都有：prev_mv=C74C70 / new_mv=41F010，output 均 3840）；
  - quality/balance 的 `rec2` 仍呈 3840/2560、2227/3840 交替（每帧 2 条 record）；DLAA 稳态仅 1 条；
  - `publish: lane=0`、`rec2 gen=0`（lane 标记被覆盖，见下）；没有 `anchored to SL tag` 日志。
- 原因：上一轮只 gate 了 `mgpu_do_eval`（NGX DLSS-G Evaluate lane），但实际每帧第二笔 record 来自
  **`mgpu_fg_publish_upscaler_eval`（DLSS-SR upscaler lane，`dlssg_provider_win.cpp:556` 直接 `mgpu_publish_eval`）**；
  另外 `fg_api_win.cpp:152-153` 的 `fg_publish()` 把 `frame.generation = g_generation`（0）覆盖掉了 provider 写的 lane 号，
  导致 `gen=` 与 `_pad_v4` 一直是 0。

### 修复（已构建部署 03:34:15）
- `dlssg_provider_win.cpp` `mgpu_fg_publish_upscaler_eval`：加与 `mgpu_do_eval` 相同的 SL-anchor gate
  （SL tag 车道 5s 内有 publish ⇒ 本 lane 不 `mgpu_publish_eval`，一次日志
  `provider: FG input lane anchored to SL tag (upscaler lane publish suppressed)`），并 `in.lane = 3u`；
- `fg_api_win.cpp` `fg_publish`：`frame.generation = (frame.generation != 0) ? frame.generation : g_generation`
  （保留 provider 的 lane：1=SL / 2=NGX / 3=upscaler）；
- 部署：`fakerFG.dll`（bin + 游戏目录 dxgi/nvngx_dlssg/fakerFG）**03:34:15**，`_deploy_once` `[OK]`。

### 下一跑预期
`fakerFG.log`：出现 `provider: FG input lane anchored to SL tag (upscaler lane publish suppressed)`；
`xess_mfg_producer.log`：`publish: lane=1` 恒定、`rec2 gen=1`、无 `record: same-frame 2nd record`；
质量/平衡/回 DLAA 三次切换输入 lane 都是 SL tag lane；观察 DLAA 切回残影是否消失。

## 25. FG 输入车道 / 插帧模型 纳入消费者 TransportPlan（v3）（2026-12-20 03:39）

### 设计（与“消费者决定怎么获取，生产端按 plan 提供”一致）
- `TransportPlan`（v2→**v3**）新增：
  - `fg_lane`：`0=auto(SL优先,5s回退)` / `1=SL tag` / `2=NGX DLSS-G Evaluate` / `3=upscaler(DLSS-SR 参数块)`
  - `fg_model`：`0=auto(ported MFG 15->16)` / `1=port` / `2=keep2x`（**先登记 + 日志/导出，行为待后续接 host 的 mfg port 开关**）
- 随 DfSync 下发的字段用原 `_pad_plan[2]` 位置（`tp_fg_lane/tp_fg_model`，偏移/大小不变）；
  CRC 覆盖（`plan_crc` 到 `crc` 字段前）；`plan_check` 校验范围；`plan_format` 末尾追加 `fg(l%u m%u)`
  → 消费端 `[host] plan:` 与生产端 `PLAN=` 机械 diff 即可确认对齐。
- 消费端环境变量：`MGPU_FG_LANE=auto|sl|ngx|upscaler`（`cons_2077.bat` 默认 `sl`）、
  `MGPU_FG_MODEL=auto|port|keep2x`（默认 `auto`）。
- 生产端导出：`mgpu_producer_fg_lane()` / `mgpu_producer_fg_model()`（返回已应用 plan 的值；未握手返回 0）。
- shim（`dlssg_provider_win.cpp`）：每次 publish 前调 `mgpu_producer_fg_lane()`（GetProcAddress 查一次并缓存）：
  - `1`：只有 `mgpu_sl_fg_publish`（SL tag lane）允许；NGX/upscaler 车道抑制（一次日志
    `provider: FG input lane <name> (<n>) suppressed (plan fg_lane=1)`）；
  - `2`：只有 `mgpu_do_eval`；`3`：只有 `mgpu_fg_publish_upscaler_eval`；
  - `0/auto`：保持旧“SL 优先 + 5s 回退”。
  - `fg_api_win.cpp` `fg_publish` 保留 provider 写入的 lane（`generation` 1=SL/2=NGX/3=upscaler）。

### 部署
- `bin/mgpu_vrr_host.exe` 03:39:00、`bin/fakerFG.dll` 03:38:44、`bin/xess_mfg_producer.dll` 03:38:56；
  `_deploy_once.bat` `[OK]`（游戏目录 dxgi/nvngx_dlssg/fakerFG/xess_mfg_producer 同步）；
  `cons_2077.bat`（repo + E 根）加 `MGPU_FG_LANE=sl`、`MGPU_FG_MODEL=auto`。

### 下一跑核对
- 消费端/生产端 plan 日志带 `fg(l1 m0)`；
- `fakerFG.log`：`provider: FG input lane NGX (2) suppressed (plan fg_lane=1)` / upscaler 同；
- `xess_mfg_producer.log`：`publish: lane=1` 恒定、`rec2 gen=1`、无 `same-frame 2nd record`；
- 四次切换（初始 DLAA / 质量 / 平衡 / 回 DLAA）始终同一 lane（SL）。

## 26. 切档彻底重置：consumer + producer + XeFG（还原/重装 port）（2026-12-20 03:54）

背景：上一轮（034119）已验证 lane 锚定生效（plan `fg(l1 m0)`、publish lane=1、rec2 gen=1、
无 same-frame 2nd record）、DLAA 切回后 data 与初始 DLAA 同构（mv_scale/相机/jitter/MV-DP/pair 全正常），
但用户反馈“初始 DLAA 无残影、切回后才有”。⇒ 剩下的只能是**重置不彻底留下的隐藏状态**。

### 本轮加固（两侧 + XeFG）
1. **XeFG 模型表/port 重置**（`own_presenter_win.{h,cpp}`）：新增 `own_presenter_xefg_restore_port()`：
   `xefg_mfg::Restore()` 还原 ported model/shader 补丁（`State().reset()`）；下次 create 内
   `mfg_install_port` 的 `Install()` 因 State 为空而**真正重新安装**（此前 recreate 时 Install 命中
   `if (State()) return true;` 直接跳过）。日志 `[own] xefg-mfg port restored (will re-install on recreate)`。
2. **重建顺序**（`host_present_win.cpp` recreate 块）：`wait_idle + fence waits → destroy 旧 presenter
   （释放旧 XeFG context）→ restore port → create 新 presenter（重新 Install + 新 context）`；
   create 失败时 `own_mode=false` 并本批 Skip（不再保留悬空旧 presenter）。
3. **consumer 配对状态全量复位**：除原有 mv_slot/mv_seq/prev_mv_slot/pf_*/watermark/s_last_exec_seq 外，
   新增 `cap_fid/cap_qpc_ms/pair_last_seq/pair_last_fid/pair_last_seq12/pair_last_was_exact/
   pair_last_good_slot(-1)/pair_last_good_seq` 全清 → 新会话从“无历史配对”开始。
4. **producer 传输重建彻底化**（`xm_tx_layout_win.cpp ensure_slots_impl` 成功分支）：
   `g_seq=1`（frame_key/marker fid 重新从 1 计）、`g_pub_seq=0`、`g_ft={}`、`g_prev_end_us=0`、
   `g_last_pub_ms=0`、`g_pending.valid=false` → 与消费端复位后的配对/水位/帧时间状态对齐。

### 部署
`bin/mgpu_vrr_host.exe` 03:54:23、`bin/xess_mfg_producer.dll` 03:54:17（`_deploy_once` `[OK]`，游戏目录同步）。

### 验证预期（下一跑）
- 切档日志：`ring re-init → layout reset epoch=N → consumer state reset → xefg-mfg port restored →
  [xefg-mfg] model_port_install ... → presenter RECREATED`；
- `rec2` 的 `dpid/marker` 在每次 relayout 后从 1 起；`pair2 strict` 100%；
- 若切回 DLAA 后残影消失 ⇒ 确认是 XeFG 库内/port 状态残留；
- 若仍存在 ⇒ 只剩“库进程级状态需 FreeLibrary 冷重载”（已知 libxess_fg DllMain detach 会崩溃，需
  单独评估）或“游戏切档后 MV/DP 内容语义变化”（需 dump 内容比对）。

## 29. 切档彻底重置（2026-12-20 04:25）：回退 live_count stock 改动 + 库级冷重载

- 真机实验 A：DLAA→质量→平衡→DLAA 出现残影后 **只重启 consumer（不重启游戏）→ 残影消失**
  ⇒ 结论：残留是 **consumer 进程级状态**（XeFG 库进程级静态或 consumer 静态），不是游戏输入。
- MFG-Unlocker 依据（`source/native/xess/host_unlock.h:18-23`、`xess_policy.h`）：
  `fg 0x21B86B` 的 stock 行为 = count 变到/离开 1 时重初始化整条 pipeline（100–350ms，调用线程）
  且 count=1 拿 XeFG 原生 2x 模型（18）；MFG-Unlocker **刻意**把两处 cmp 改成 0（no-reinit），
  让所有 count 跑在 capacity=5 管线上（2x 由 ported MFG 模型 16 的 t=1/2 帧提供）。
  ⇒ 上一轮“恢复 stock re-init”的推断方向错误，**已回退**：默认 `live_no_reinit=true`
  （`MGPU_XEFG_LIVE_NO_REINIT=0` 才走 stock，仅实验用）；日志
  `[own] unlock: live_count 1<->N re-init = suppressed (capacity pipeline serves all counts)`。
- port 的 restore/reinstall 两侧对称且日志成对（recreate 3 次：shader_port_restored/applied 各 4 次、
  model_port_restored/applied 各 4 次），port 重置本身不是问题。
- 新增 `own_presenter_cold_reload_fg()`（host_present_win.cpp recreate 时调用，`MGPU_XEFG_COLD_RELOAD=0` 关闭）：
  把 `libxess_fg.dll` 复制为 `libxess_fg_g<N>.dll` 并 LoadLibrary **全新实例**（旧实例保留不卸载，
  因 DllMain detach 已知 0xC0000005，见 consumer_main_win.cpp:2576），随后按新模块重做
  `xefg_unlock::apply` + `xefg_mfg::Install` + 新 context ⇒ 等价于“重启 consumer”的进程级冷重置，不动窗口。
- 复现台 `ds_dyn_mv_sizes`（30s、7 次尺寸切换）：每次 `xfg cold reload: new libxess_fg instance gen=N`
  → `presenter RECREATED`；`pair2 strict 100%`、`Execute failed=0`、`dev_removed=0`、`4X-VERDICT TRUE-4X`；
  `out_real_mean=76.6`（每 90 帧就换尺寸的极端切换频率下的重建损耗）。
- 部署：`bin\mgpu_vrr_host.exe` 04:25:44（`_deploy_once` OK）。

## 30. 全程 model 16（舍弃 model 18，2026-12-20 04:32）

- 依据 MFG-Unlocker `host_unlock.h` / `xess_policy.h`：`no_reinit` 路线下所有 count 跑在
  capacity=5 管线，**2x 也是 ported MFG 模型 16 的 t=1/2 帧**（“at a live count below the capacity
  the output matches a context created at that count”）；model 18 只在 stock re-init（count=1）或
  `keep2x=true`（2x-model 路线，没有 port）时才会用到。
- 我们的配置（`MGPU_MFG_PORT=1` → `ported` → `xefg_unlock::apply(..., keep2x=!ported=false,
  live_no_reinit=true)`）本来就是全程 model 16；本轮把默认收紧并显式化：
  - `mfg_install_port` 默认**安装**（`MGPU_MFG_PORT=0` 才回退 old 2x-model/model 18 路线）；
  - `own_presenter_create` 里 install/unlock 不再以 `interp > 1` 为前提（k=2 创建也装 port + apply）；
  - 日志：`[own] unlock: keep2x=0 -> model route = model16 (ported MFG; all counts incl 2x) |
    live_count 1<->N re-init = suppressed (capacity pipeline serves all counts)`。
- 复现台 `auto_fluc_30_60`（60↔30Hz，k 2↔4 自动切换）：model16 route 日志生效、`pair2 strict 100%`、
  `dev_removed=0`、`Execute failed=0`。
- 部署：`bin\mgpu_vrr_host.exe` 04:32:04（`_deploy_once` OK）。

## 31. 回 DLAA 残影的真正根因：presenter 重建后首次 Execute 用 interp==1（k=2）（2026-12-20 04:44）

- 真机 `game2077_long_20261220_043446`：
  - DLAA→平衡：`re-layout #1` → `epoch=2` → `xfg cold reload gen=1` → `presenter RECREATED k=4`（正常）；
  - 平衡→DLAA：`re-layout #2` → `epoch=3` → `xfg cold reload gen=2` → **`presenter RECREATED ... k=2`**
    （平衡档时 `h.fg_k` 已是 2，重建立即用 k=2）→ 残影；
  - 退出到主菜单重进（无尺寸变化 ⇒ 不重建 presenter）→ 残影仍在；
  - 关掉 consumer、用 `run_ab_def_lowlat_standalone.bat` 重启（presenter 以 **k=4** 首次创建）→ 残影消失。
- 根因：XeFG 在 context **首次 Execute** 时按当前生成帧数选模型：`count==1`（k=2, interp=1）→
  XeFG 自带 2x 模型（model 18）；而 `no_reinit` 补丁屏蔽了 `count 1<->N` 的整管线重初始化，
  后续 k 升到 4（interp=3）**不会**切回 ported MFG 模型（16）⇒ 用 2x 模型做 3 帧插值 ⇒ 重影/伪影。
  初始 DLAA（k=4 创建）、质量档（k=3 创建）、重启 consumer（k=4 创建）全都没有 interp==1 首帧 ⇒ 正常；
  只有「平衡档 k=2 → 切回 DLAA（k=2 重建）」这一条路径踩中。
- 修法（`host_present_win.cpp` recreate 块）：`kk = h.fg_k`；若 `kk < 4` 则抬到 4，并同步
  `h.fg_k=4` / `h.fg.set_interp(3)` / `sync->df_lim_k=4`，保证新 context 的**首次 Execute 是 interp=3**
  （→ model 16）；之后 pacing 照常按新档位重新规划（`k_reset_req` 复位探针/floor），若新档位
  真的适合 k=2，会在首帧之后经 `ctl RUN`/探针再降下去。
- 复现台 `ds_dyn_mv_sizes`（25s）：`presenter RECREATED ... k=4`、`pair2 strict 100%`、
  `Execute failed=0`、`dev_removed=0`（该场景 k 恒 4，验证无退化）。
- 部署：`bin\mgpu_vrr_host.exe` 04:44:09（`_deploy_once` OK）。

## 32. 初始 DLAA vs 最终 DLAA 数据对比 + port/unlock 逐次核对（2026-12-20 04:59）

日志 `game2077_long_20261220_044654`（7 次尺寸切换 / 7 次 recreate / 7 次冷重载，回 DLAA 时 presenter 均以 k=4 创建）：

| 项目 | 初始 DLAA (ep1) | 最终 DLAA (ep8) |
|---|---|---|
| fm.mv_scale / consts.mv_scale | (3840,2160) | (3840,2160) |
| render/mv 尺寸 | 3840x2160 | 3840x2160 |
| jitter (consts) | ±0.5 | ±0.5 |
| view0 / proj0 / proj5 | 0.802→-0.739 / 0.977→1.179 / 1.737→2.096（前 500 行是兜底相机）| -0.702 / 1.179 / 2.096 |
| cur.mv maxabs | 34458 | 39579 |
| cur.dp maxabs | 14979 | 15042 |
| pair2 / marker | 100% / 100% | 100% / 100% |

⇒ DLAA 两侧数据一致、无尺寸/scale 错配或 NaN；残影不是 DLAA 输入数据问题。

- 质量/平衡档（2560/2227）`cur.mv/cur.dp maxabs=65535/65534/65507`（0xFFFF=NaN）→ 之前加的
  fr_codec NaN→0 清理在这条编码路径没有生效（待查；DLAA 无 NaN）。
- `4X-VERDICT`：ep1 NOT/TRUE、ep2 TRUE/TRUE、ep3 NOT/TRUE/NOT、ep4 TRUE、ep6 NOT/TRUE、ep7 NOT/TRUE、
  **ep8 两次都 NOT（out0==out1==out2）**；ep8 两次运动量也很小（prev-real=2.9/3.5），不足以定论。
- port/unlock 计数：`model_port_restored (all_expected_values=true)`×7、`shader_port_restored`×7、
  `shader_port_applied`×8、`model_port_applied edits=167 / mfg_weights_preserved=true`×8、
  `model_port_install`×8、`ported MFG model 15 -> 16 installed`×9、`model_port_rejected`/`port not used`/
  `unlock failed`×0 ⇒ 每次 recreate/冷重载后 port+unlock 都成功（“port 没成功解锁”无日志证据）。
- 新增逐次校验日志 `[own] unlock check: module=… ported=1 keep2x_site=74 09 -> stock(model 16 for >1) |
  live_site=83 F8 00 74 -> no-reinit | clamp_n=5`（每次 create 都打印，直接读 DLL 站点字节）；
  `keep2x_site=EB 06` 才代表“全程 model 18”。部署 `bin\mgpu_vrr_host.exe` 04:59:30。
- 建议对照：`MGPU_MFG_PORT=0`（keep2x、全程 model 18）在同一操作序列下看观感是否等同“残影”。

## 33. MFG-Unlocker 的模型 reset 路径 + 新思路：保持同一 context/port，只 reset history（2026-12-20 05:10）

### MFG-Unlocker 里“多帧模型 reset”在哪
- swapchain 常量结构 `xefg_swapchain_frame_constant_data_t.resetHistory`（`xefg_swapchain.h:167`），
  `d3d12_host.cpp:1509` / `vk_host.cpp:1998`：`constants.resetHistory = record->reset ? 1 : 0;`
  → `xefgSwapChainTagFrameConstants(handle, id, &constants)`；OptiScaler 同（`XeFG_Dx12.cpp:895`）。
- `host_unlock.h:69-73`：「XeFG's scene-change decision … The game's resetHistory takes another path
  and still resets」⇒ resetHistory 与 scene-change detour / `fg_live_count_no_reinit` 无关，仍有效。
- 另一条路径：scene-change 判定（fg78 0x18A300，阈值默认 0.7）：判定成立 ⇒ 该批输出全部复制真帧；
  MFG-Unlocker 用 SceneDetour 把它关掉（optiscaler.ini XeFGSceneDetector=off）。

### 我们内部 API 的对应
- `xefg_internal::ExecuteParams`（`xefg_internal_win.h`）**没有** resetHistory 字段；但 `Frame` 的
  `motionVectorScaleY` 之后有 `reserved0, reserved1`（+0x110/+0x114），而 swapchain 的常量结构在同一位置
  是 `resetHistory`(uint32) + `frameRenderTime`(float) ⇒ **`reserved0` = resetHistory**（`reserved1` = frameRenderTime）。
- 已实现：`own_presenter_request_reset_history()` → 下一批 Execute `ep.current.reserved0 = 1`，
  日志 `[own] Execute: resetHistory=1 (current.reserved0) selfPair=1`。

### 新思路（本轮落地）
- 切档（颜色/MV/DP 尺寸变化）时**不再**销毁/重建 XeFG context、**不再**冷重载 libxess_fg、
  **不再** restore/reinstall port ⇒ 保持启动时建立的 port（model 16，含 2x 也走 16）一直到进程结束。
- 只做：`invalidate_prev`（清 previous MV/DP 指针）+ `forceSelfPair` + 下一批 `resetHistory`(reserved0=1)
  + 消费端几何/配对状态复位；旧行为用 `MGPU_OWN_RECREATE=1` 可回退（重建 presenter + 冷重载）。
- 复现台 `ds_dyn_mv_sizes`（25s，多次尺寸切换）：每次 `keep OwnPresenter (model16 kept), reset history only`
  → `Execute: resetHistory=1 … selfPair=1`；`pair2 100%`、`marker ok=600/0`、`Execute failed=0`、`dev_removed=0`；
  无 `recreating`/`xfg cold reload`/port restore（`out_real_med=83.8`，25s 内多次 reset；4X 采样 1 次 NOT）。
- 部署：`bin\mgpu_vrr_host.exe` 05:10:52。

## 34. 回退 reserved0 实验；改用 MFG-Unlocker 的 SceneDecision detour 强制 scene-cut（2026-12-20 05:18）

- 上一轮实验把 `ExecuteParams.current.reserved0 = 1` 当 resetHistory —— 真机 2077 **崩溃**（该字段并非 resetHistory，
  写入非零是非法值）⇒ **已删除该写入**（
  `own_presenter_execute` 的 `resetHistoryNext` 代码块移除；`resetHistoryNext` 字段不再使用）。
- 采用 MFG-Unlocker 的成熟方案（`host_unlock.h` / `host_unlock.cpp` / `xess_mod.cpp` `SceneDetour`）：
  - 在 XeFG 内部 `SceneDecision`（libxess_fg 1.3.1.78 fg78 RVA **0x18A300**）装上 detour：
    入口 12 字节 witness `48 83 EC 48 F3 0F 10 6A 08 0F 57 C0` → `48 B8 <imm64> FF E0`（mov rax,decide; jmp rax），
    与 MFG-Unlocker `kEntry`/after 字节完全一致（`include/mgpu/fg/xefg_scene_detour_win.h`）。
  - `xefg_scene::decide(chain, prevView, curView)`：平时复刻原判定（view 列 2 元素 2/6/10 点积 < 0.7 → scene cut）；
    `xefg_scene::request_cut(n)` 后接下来 n 批强制返回 true ⇒ **整批输出=真帧副本（freeze）+ XeFG 重算历史**
    （host_unlock.h: 「every generated output of that batch is a copy of the real frame」）。
  - 在 `own_presenter_create`（Resolve 之后、CreateContext 之前）对每个 libxess_fg 实例安装一次，日志
    `[own] scene-detour installed (0x18A300 -> xefg_scene::decide, force-cut capable)`。
  - 切档（尺寸变化）的 reset-only 分支（保持同一 context/port，model16 全程）现在调用
    `own_presenter_request_reset_history` → `request_cut(2)`，日志
    `[own] scene-cut forced for next 2 batches (SceneDecision detour -> real-frame pass + history reset)`。
- 复现台 `ds_dyn_mv_sizes`（25s，多次尺寸切换）：`scene-detour installed`、每次切换 `scene-cut forced`；
  `pair2 100%`、`marker ok=600/0`、`Execute failed=0`、`dev_removed=0`；`4X-VERDICT: NOT-4X
  (out0!=out1:0 out1!=out2:0 out0!=real:0)` = **out0==out1==out2==real**（正是强制 scene-cut 的预期效果）。
- 部署：`bin\mgpu_vrr_host.exe` 05:18:15。

## 35. MFG-Unlocker 的 reset 相关完整性检查 + 补齐 hostReset / 1X-exit 的 scene-cut（2026-12-20）

MFG-Unlocker 中与“重置/历史”相关的全部机制：
1. **resetHistory（游戏给的）**：`xefg_swapchain_frame_constant_data_t.resetHistory`（`xefg_swapchain.h:167`）
   ← `d3d12_host.cpp:1509` `constants.resetHistory = record->reset ? 1 : 0`（SL `sl::Constants::reset`
   / NGX `NVSDK_NGX_Parameter_Reset`），经 `xefgSwapChainTagFrameConstants`；`host_unlock.h:70` 注明
   “resetHistory takes another path and still resets”。
2. **SceneDecision detour**（fg78 RVA 0x18A300）：MFG-Unlocker 默认 `XefgSceneDetectorOff`（无 ini 时= true）
   → `SceneDecisionOff` 恒 false（关闭 scene-cut）；需要时可用 `xefgSwapChainSetSceneChangeThreshold` 调阈值。
3. 其它常开补丁（不是 reset，但是 MFG-Unlocker 默认）：`ApplyOutputRing`（ring depth=2，stock=1）、
   `ApplyHdr10Flag`（HDR10 flag off；HDR 高亮区插值差问题）、`fg_live_count_no_reinit`、keep2x=false。

本轮补齐（我们自己路径的缺项）：
- 生产者/游戏 `reset_history`（`kFrameResetHistory`：own 路径以前只做 self-pair）→ 现在同时
  `xefg_scene::request_cut(1)`，日志 `[own] host reset_history -> forced scene-cut (1 batch) + self-pair`。
- 1X 退出（菜单/加载 → 回游戏；`host_pacing_win.cpp` 两处 `FG on ... 1X exit`）→ `xefg_scene::request_cut(1)`。
- 上一轮已实现：尺寸变化时 `request_cut(2)` + invalidate_prev/self-pair（保持同一 context/port、model16）。
- 未加（候选）：OutputRing depth=2、HDR10 flag off、默认把 decide 改成 MFG-Unlocker 的“检测关”（false）。

## 36. 残余重影（屏幕边缘 + UI）排查：不是 reset 改了 UI 模式（2026-12-20）

- 检查 `game2077_long_20261220_053233`：初始与所有切档后 `[own] uiMode=1`、
  `[own] exec inputs: uiMode=1 uiComp=0 | cur ui=0 hud=0 | prev ui=0 hud=0`（全程 XEFG_SWAPCHAIN_UI_MODE_NONE）。
  SceneDecision detour（scene-cut）只让该批输出=真帧副本，不改 uiMode/uiComposition。
- ⇒ 残余“屏幕边缘 + UI 重影”是 uiMode=NONE 的固有效应：
  · UI：无 HUDless/UI 纹理、uiComp=0 ⇒ XeFG 把 backbuffer（含 HUD）整体插值，HUD 文字/图标被插值拖影；
  · 屏幕边缘：MV/Depth 在边界无有效重投影，XeFG 边界像素易出拉伸/重影；
  · 与 DLSS 档位无关 ⇒ 质量档和 DLAA 档切换后表现一致（说明切档相关问题已由 reset 修掉）。
- SDK 注释（xefg_swapchain.h:505-508）：“Try no UI composition first (default), then switch to UI
  composition if you are not happy with ...”；MFG-Unlocker `UpdateComposition` 也默认 uiCompositionOff。
- A/B 选项：`cons_2077.bat` 的 `MGPU_UI_OFF` / `MGPU_OWN_UI_MODE` 改为 `if not defined`（repo+E 同步），
  可 `set MGPU_UI_OFF=0 & MGPU_OWN_UI_MODE=4 & MGPU_TAG_HUDLESS=1` 开 UI 合成（代价：UI 流/hudless 成本回来）。

## 37. 初始 DLAA 无伪影 ⇒ 不能归因 uiMode=NONE；疑点转为“同一 context 内见过 2560/2227 MV/Depth”（2026-12-20 05:40）

- 用户指出：刚启动 DLAA 没有这些（屏幕边缘/UI）伪影 ⇒ 与 uiMode=NONE 无关（初始也是 uiMode=1）。
- 切档前后数据一致（[diag3] mv_scale/尺寸/mv/dp 正常）、uiMode 全程 1 ⇒ 差异只能在 **XeFG context 内部状态**。
- 当前默认策略是“保持同一个 XeFG context”（不 recreate，只 invalidate_prev + forceSelfPair + scene-cut）：
  该 context 期间吃过 2560x1440 / 2227x1253 的 MV/Depth（与 Init 的 3840 不同）；scene-cut 只重置
  scene/history，可能清不掉内部缓冲状态 ⇒ 切回 DLAA 后残留“屏幕边缘 + UI”轻量重影，且质量/DLAA 一致。
- 新增 A/B 开关（已构建部署 05:40:57）：旧 recreate 分支现在也会在 `presenter RECREATED` 后
  `xefg_scene::request_cut(2)`。可用：
    set MGPU_OWN_RECREATE=1
    set MGPU_XEFG_COLD_RELOAD=0
    run_long_2077.bat
  即“切档只重建 XeFG context（同一 libxess_fg 实例，port 不重装/不冷重载）+ scene-cut”。
  若残影消失 ⇒ 把“重建 context + scene-cut（不冷重载）”设为默认。

## 38. 最终方案：切档直接重启 consumer 进程（2026-12-20）

- 实验 A 早已证明：切档出现残影后**只重启 consumer（不重启游戏）残影消失**；进程内各种 reset
  （recreate context / 冷重载 / restore-reinstall port / self-pair / SceneDecision scene-cut / hostReset /
  1X-exit scene-cut）都只能减轻、不能全消。⇒ 定案：切档直接重启 consumer 进程。
- 实现：
  * `host_present_win.cpp`（`h.own_recreate` 分支开头）：默认 `want_restart=true`（`MGPU_RESTART_ON_LAYOUT=0`
    可关）→ 打印 `[host] layout change (epoch=.., mv/dp=..) -> restart consumer process (exit code 42)`
    并 `TerminateProcess(GetCurrentProcess(), 42)`（不走 DllMain detach，避免 libxess_fg 崩）。
  * `cons_2077.bat`：改成循环 —— 首次删旧日志 `>` 之后用 `>>` 追加；`mgpu_vrr_host.exe` 返回 42 → 
    `[consumer] layout change -> restarting consumer (rc=42)` → 重新启动（同一日志文件）。
  * `host_init_win.cpp`：跨重启保持总截止时间 —— `MGPU_LOG_DIR\host_deadline.txt` 存 epoch 秒
    （首启写 now+MGPU_HOST_SECS；重启后按剩余时间设 `p.game_secs`；过期文件按新一次启动重写）；
    日志 `[host] deadline set: now+Ns (epoch …)` / `[host] restart deadline: remaining Ns`。
  * `run_scenarios_win.py` BASE_ENV 加 `MGPU_RESTART_ON_LAYOUT=0`（复现台不重启 consumer）。
- 旧的进程内 reset 路径（keep context + scene-cut / `MGPU_OWN_RECREATE=1` 重建）保留，用
  `MGPU_RESTART_ON_LAYOUT=0` 可回退。

## 39. 切档后全部档位伪影消失；菜单开 RT 崩溃分析（2026-12-20 06:07）

- 055313 轮（新重启方案）：3 次切档均触发 consumer 重启（epoch=2、2227、3840），
  `host_deadline.txt` 续时正常（1105→1081→1044→1013s）；**切档后所有档位伪影全部消失**。
- 之后在菜单里开 Ray Tracing → 游戏崩溃（ReportQueue `Cyberpunk2077-20261220-060004-26928-17360`）。
  - 解析 dump：`0xC0000005 READ 0x28`，fault = `nvwgf2umx.dll+0x341259`（NVIDIA D3D12 UMD）。
    崩溃线程栈：Cyberpunk2077/nvwgf2umx/ntdll + 我们的 `dxgi.dll`(=fakerFG) 函数（`detour_present` 活跃）。
  - 同一签名（`nvwgf2umx+0x341259`）在 2026-12-19 23:33:48 也出现过（当时是切 DLSS 档位后崩溃）。
  - 时序：`sl: fake DLSS-G SetOptions mode=0 enabled=0` → `fg gate enabled=0`（菜单 ~60fps 若干帧）
    → `SetOptions mode=1 enabled=1` → `fg gate enabled=1 epoch=19765` → ~200ms 后崩溃。
  - 历史结论（51/52 文档）：同样 `0xC0000005 (读 0x28)` 也出现在“生产端阻塞游戏 ~50ms”时
    （如 credit 等待）⇒ 游戏在菜单重设 DLSS/RT（重建 DLSS-G/NGX/D3D 资源）窗口内被我们的
    D3D 工作（marker 盖章 pass / record / publish）干扰即可崩驱动。
- 防护（`xess_mfg_producer.dll` 06:07:34）：**fg gate quiet window** —— `api_set_game_fg()` 设置
  `g_fg_quiet_until_ms = now + (enable ? 600 : 300)ms`；窗口内 `api_present_marker` / `api_present` /
  `on_record` 直接返回（不插 marker pass、不 record/publish）。日志 `fg gate quiet: enable/disable ->
  skip marker/present/record 600/300ms`。给游戏一个干净的 ~0.6s 重建窗口。
