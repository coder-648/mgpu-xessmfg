# 75. stream 颜色模式：菜单开关后 FG 回跳 / 切 DLSS 档位游戏崩溃（修复记录，2026-12-23）

> 背景：上一轮把颜色从 WGC 换成 stream（`MGPU_COLOUR_PROTO=stream`，配合
> `MGPU_COLOUR_IMPL=fr_direct` + 三队列 split + unified colour），2077 真机暴露两个问题：
> 1) **菜单打开/关闭后，FG 画面出现周期性回跳**；
> 2) **游戏内切换 DLSS 档位后，游戏崩溃**。
> 这两个场景的处理原先只落在 WGC 颜色路径上（57/58/59 文档），stream 路径把它们丢了。

## 1. 问题 1：菜单开关后 FG 回跳

### 1.1 根因（stream 路径缺失的 WGC 语义）

1. **菜单帧率污染 FG 输入间隔（主因）**
   - WGC 路径：菜单/1X 期间 `mv_starve1x=true`，`stage_capture` 主路径只在
     `if (!h.mv_starve1x)` 里写 `h.pf_in_dt_ms` / `h.meter_batch_us`（`host_pipeline_win.cpp:708-731`），
     菜单帧**永远不进 `h.iv_in`**。
   - stream 路径：菜单会发 `kFrameColourOnly` publication（60fps 菜单），
     `StreamColourSource::packet_in_dt` 把菜单间隔（~16.7ms）照常交给
     `stage_capture_packet → h.pf_in_dt_ms → PrepSlot.in_dt_ms → h.iv_in.push()`。
   - `iv_in.median()/last()` 是 `FsrGear`（`host_pacing_win.cpp:425`）、KSelector
     （`:530`）、KSwitchGuard、band 等的输入，菜单 60fps 被当成"游戏输入 60fps" ⇒
     出菜单后 k 被拉到 2 / 在档位间来回切（输出 120→60→120 抖动，主观即画面周期性回跳）。
   - 同时 `stage_capture_packet` 从未更新 `h.meter_batch_us / meter_trend_us`，
     FG 稳态的帧级 meter 网格退化成 `cap.period_p50_us`。

2. **`frame_colour_only` 不随批过河（depth=2 竞态）**
   - `h.frame_colour_only` 是 HostCtx 上的全局 bool：worker 在 acquire 时写，presenter 在
     `stage_present / own_record_b` 里读（是否 1X/real-only、是否跳过 Execute、
     ceiling `frozen`）。depth=2/latest-wins 下 worker 会提前 acquire 下一帧并改写它，
     presenter 手里的批读到的是**下一批**的标志 ⇒ FG 批被按 1X 只呈真帧、菜单批走 FG 路径
     ⇒ 1X 与插帧交替（回跳/顿挫）。
   - 对比：WGC 的 1X 状态来自稳定的 `h.mv_starve1x`/`h.fg1x`，并随 `PrepSlot.starve1x` 过河。

3. **菜单↔FG 边沿状态未复位**
   - 菜单期 1X 批不执行 Execute（`own_record_b` 早退），XeFG 的 previous 真帧/MV/常量停留在
     进菜单前；`prev_mv_slot` 还被 colour-only 批逐帧推进到从没解过 MV/DP 的菜单槽。
   - stream 路径的 `try_prefetch_new_publication` 会把 colour-only publication 当成 FG 帧
     预取（解旧槽里的 MV/DP 写进该槽 `mv_local_`）。
   - `mv_starve1x` 在 acquire 成功时被无条件清掉并 `fg.set_enabled(true)`：菜单 quiet 窗口
     后第一帧 colour-only 就把 FG 重新 enable（WGC 路径 menu 期保持 1X）。

### 1.2 修复

| 位置 | 改动 |
|---|---|
| `include/mgpu/runtime/host_ctx.h` | `PrepSlot` 新增 `bool colour_only`（随槽过河）；HostCtx 新增 `prev_colour_only`（边沿检测） |
| `src/runtime/host_colour_stream_win.cpp` | `packet_in_dt` 对 colour-only 返回 false（菜单帧不产生输入间隔）；`on_layout_reset` + ring 代次/几何变化清缓存；prepare 越界保护 + 颜色尺寸变化触发 layout reset |
| `src/runtime/host_pipeline_win.cpp` | `stage_capture_packet`：colour-only 不写 `pf_in_dt_ms`/meter 并在 `stage_prepare` 里 `in_dt_ms=0`、`prev_mv_slot` 不推进；非 colour-only 帧补回 `meter_batch_us/trend_us`（与 WGC 同公式）；边沿 `colour-only → FG` 置 `own_prev_invalid`（invalidate_prev+self-pair）、清 prefetch 与 `prev_mv_slot`；`mv_starve1x` 只在真正 FG 批上清并使能；prefetch 跳过 `kFrameColourOnly` 且 ring 代次变化作废 |
| `src/runtime/host_present_win.cpp` | `own_record_b` / `real_only_now` / ceiling `frozen` 一律读 `sl.colour_only`（不再读全局 `h.frame_colour_only`）；`iv_in.push` 增加 `!sl.starve1x && !sl.colour_only` 守卫 |
| `src/runtime/host_pacing_win.cpp` | `host_maybe_reinit_ring`：ring 重开后调用 `colour_source->on_layout_reset(h)`，清 `frame_colour_only/prev_colour_only/prev_mv_slot/cap_fid` 与 prefetch |

## 2. 问题 2：切 DLSS 档位后游戏崩溃

### 2.1 根因

1. **producer re-layout 与在飞 present/record 的 use-after-free（主因）**
   - 切档（3840↔2560↔2227）由 `on_record`（render 线程）检测并在**独立 init 线程**里
     `start_slot_init → ensure_slots_impl` 重建布局：`Unmap g_c / CloseHandle(g_map) /
     g_slot[i] = Slot{} / g_heap.Reset()`。
   - 同时 present 线程可能已在 `api_present` / `stream_colour_present_hook` 里（已过
     `g_slots_state==2` 检查），继续在 `submit_streams / colour_unified_record /
     pick_slot / publish_frame / session_changed` 里解引用 `g_c/g_slot` ⇒ 进程级 UAF
     （游戏崩溃 / device removed）。
   - stream 颜色显著拉长了这条窗口：present 钩子要读 `g_c/g_slot` 写 colour 槽，
     unified 提交又要在 `submit_streams` 里用 `g_c/g_slot`（WGC 模式颜色不碰这些）。

2. **挂起的颜色/packet 状态跨重排残留**
   - `g_col_bb`（旧 swapchain 后缓冲）、`g_col_pending`、`g_pcol_*`、`g_pkt_pending`、
     `g_post_col` 引用的都是旧布局/旧 bb；重排后第一帧可能拿旧状态写新槽。

3. **consumer stream 颜色源没有"重排/尺寸变化"处理（WGC 有）**
   - WGC：`WgcColourSource::acquire` 检测 `fa.width/height` 变化 →
     `layout_epoch++ / own_recreate / own_prev_invalid / k_reset_req`；
     `WgcCapture::refresh_size` 重建 capture。
   - stream：`StreamColourSource` 的 `slot_/have_/colour_only_` 指向旧映射槽；ring 重开后
     `prepare` 可能拿新 ring 去解旧槽号（越界/垃圾码流头 → GPU 挂起/崩溃）。
   - 另：ring 重开后 prefetch 计划也需作废。

### 2.2 修复

| 位置 | 改动 |
|---|---|
| `src/transport/xm_producer_state.{h,cpp}` | 新增 `g_tx_inflight` + `TxInflightGuard`（RAII） |
| `src/transport/xm_producer_win.cpp` | `api_present` / `api_present_marker` 入口挂 guard；新增 `colour_reset_pending()` 清挂起颜色/packet/post 状态 |
| `src/transport/xm_record_win.cpp` | `on_record` 入口挂 guard |
| `src/transport/xm_tx_layout_win.cpp` | `ensure_slots_impl` 在真正拆旧映射/槽之前：等 `g_tx_inflight==0`（3s 上限）+ 等 MV/DP/colour/DMA 队列最近 fence 完成 + `colour_reset_pending()`（身份相同的早退路径不等待/不清） |
| `src/runtime/host_colour_stream_win.cpp` | 新增 `on_layout_reset`；acquire 检测 ring generation/slots/colour_slots 变化清缓存；prepare 校验槽号在当前颜色槽环内、失败不再保留 `have_`；颜色尺寸变化按 WGC 同口径触发 layout epoch/reset |
| `include/mgpu/runtime/colour_source.h` | `IColourSource::on_layout_reset`（WGC 默认空操作） |
| `src/runtime/host_pacing_win.cpp` / `host_present_win.cpp` | ring 重开/尺寸变化时调用 `on_layout_reset` 并清 `frame_colour_only/prev_colour_only/prev_mv_slot/cap_fid` |

## 3. 验证清单（真机 2077）

1. **菜单回归**：进重场景（4K DLAA+FG ON）→ 开/关暂停菜单 3~5 次 → 观察：
   - 出现 `[host] colour-only -> FG batch (seq=..): prev invalidated (self-pair next batch)`；
   - 之后 `out_meas/rpp` 回 120/1.00；`[host] rate=` 里 `in` 不再出现 60Hz 时段把 k 拉走；
   - 日志无 `k probe`/`k_ceil_request` 因菜单 60 反复换档；画面无周期性回跳。
2. **切档回归**：DLAA → DLSS 质量 → 平衡 → DLAA：
   - producer 日志 `record: size CHANGE ... re-layout slots #` 后出现 `slots: ok ...`；
   - 不再出现 `slots: re-layout wait ... TIMEOUT`；游戏不崩、`DEVICE_REMOVED_lines=0`；
   - consumer `ring re-init (producer re-layout)` → 重启（rc=42）或 in-process reset 后恢复 FG。
3. 回归底：长跑脚本 `run_2077_long.bat` 的常规验收项不变（`out=120 rpp=1.00 exit=0
   DEVICE=0 pair strict 100%`、`[pf-latest]` 无丢弃、`pub_age/ready−B/real_at_present` 不恶化）。

## 4. 回退

- 本轮改动均在 stream 颜色路径与 producer re-layout 安全护栏内；WGC 模式行为不变
  （`on_layout_reset` 默认空操作、`sl.colour_only` 恒 false）。
- 如需快速对照：`MGPU_COLOUR_PROTO=wgc` 回到旧颜色路径；或 `MGPU_COLOUR_IMPL=raw` 关掉
  颜色压缩（不影响本轮安全护栏）。

## 5. 真机复测后的追加修复（同日第二轮）：开菜单卡一下 / 关菜单后插值异常

真机按 §3 验证后仍有两点：

1. **打开菜单会卡一下（~300ms 冻结）**
   - 根因：producer 的 `g_fg_quiet_until_ms`（menu DLSS/RT 切换的崩溃护栏）在
     `api_present_marker` 里整段 return，stream 模式在 quiet 窗口 300ms（开）/600ms（关）
     完全没有任何 publication；stream packet 路径 acquire 失败时只 `return Skip`，
     presenter 主线程卡在 `pf_q.take()` 上整个窗口不 Present（WGC 路径有 repeat-last-frame
     兜底，stream 路径没有）。
   - 修复：
     - producer `api_present_marker`：quiet 期仍允许 **stream colour-only** publication
       （只读 swapchain 后缓冲；record/api_present 仍被 quiet 跳过），菜单/过渡按 1X 持续出画；
     - consumer `stage_capture_packet`：真停发（age > 1.25×输入周期 + 4ms）时重复上一帧颜色
       （`HostCtx.colour_repeat`，~120Hz 限速、同 WGC repeat-last-frame）——`stage_prepare`
       跳过 colour prepare/convert（保住上一帧 sink）、批按 1X real-only 呈现，presenter
       不再阻塞在 `take()`。

2. **关闭菜单后 FG 插值异常 / 没有正常插值**
   - 根因（两处叠加）：
     - quiet 期间没有任何 publication ⇒ 没有 1X 批经过 `own_record_b`（`s_last_exec_seq=0`
       不会发生），且 producer 的 `g_seq` 在 quiet 也不前进 ⇒ 恢复后的第一帧 key 与停发前
       **连续**，gap 自配对不触发；同时 `prev_colour_only` 边沿也从未发生 ⇒ XeFG 拿
       **进菜单前**的 previous 真帧/MV/常量/内部 history 去和新帧插值。
     - 即使发生过 colour-only，`own_presenter_invalidate_prev` 只清 presenter 侧 previous，
       XeFG **库内 history** 停在进菜单前（未请求 scene-cut）。
   - 修复（`host_pipeline_win.cpp`）：
     - `stage_capture_packet`：colour-only → FG 边沿与 **starve → 恢复** 都置
       `own_prev_invalid` + `prev_mv_slot=0` + 清 prefetch，并 `xefg_scene::request_cut(1)`
       （下一批整帧真帧 + 重算历史）；
     - 输入间隔窗口化：`packet_in_dt` 的 `pf_in_dt_ms`/`meter_batch_us/trend_us` 只在
       2..120ms 内写入（quiet 的 600ms 间隔不再进 `iv_in` 的 last/spread）；
     - （已在 §1）菜单帧不喂 `iv_in`/meter、`sl.colour_only` 随批过河。

验证要点：
- 开/关菜单日志出现 `[... colour-only -> FG batch ... prev invalidated + scene-cut]` 或
  `stream resumed -> FG on`；无 `[pf-latest]` 丢批、无长 `take max`；关菜单后第 1 批真帧
  （self-pair+scene-cut），第 2 批起正常插值；`out_meas≈120 rpp≈1.00`。

## 6. 架构调整（同日第三轮，用户决定）：按 FG 态开关 consumer + 启动无白屏

前两轮仍在菜单/过渡态里维护 1X、复位与 repeat-last-frame，真机复测（开菜单卡一下 /
关菜单插值异常）说明"在非 FG 态维持一个活的 consumer"本身就是问题源。改为：

**游戏脱离 FG 态 → 关闭 consumer；回到 FG 态 → 拉起一个全新的 consumer 进程。**
每次都是干净进程，彻底绕开所有非 FG 态/复位类问题；菜单/加载期间直接显示游戏自己的画面。

### 6.1 FG 态信号（producer → DfSync）

- `api_set_game_fg(0)`（游戏 `slDLSSGSetOptions(eOff)`，菜单/加载）：
  立即 `fg_enabled=0`（`fg_valid` 有效）、`g_game_fg=0`；quiet 300ms 照旧。
- `api_set_game_fg(1)`：`g_game_fg=1`，但**不立即**把 `fg_enabled` 置 1（关菜单后还有
  600ms quiet）——等真正的 FG 数据出现再广播。
- `on_record`（任何能走到记录的回调 = FG 正在跑）：
  - `g_game_fg==0` 时放弃记录（菜单不产 FG 数据；连续 30 次 Evaluate 仍 gate=0 则以记录
    为准自动切回 1，兼容 SetOptions 信号陈旧的标题）；
  - 否则把 `fg_enabled=1`（消费者不在也写；supervisor 据此重新拉起）。
- `stream_colour_present_hook` 的 colour-only 路径：若距上次**完整 FG 发布**
  （`g_last_full_pub_ms`，`publish_frame` 更新）已 >150ms → 广播 `fg_enabled=0`
  （去抖：单帧缺 record 不误报）。
- `publish_frame`：除原有 `fg_enabled=1` 外更新 `g_last_full_pub_ms`。

### 6.2 consumer：exit code 43（FG off）+ supervisor 重拉

- **启动前快速退出**（`host_run` 开头，未建窗/设备）：`host_fg_gate_state()==0` → `return 43`。
  `host_init_inputs` 等 producer 槽时若 gate off 连续 150ms 也 `return 43`。
- **运行中退出**（`stage_pacing`，`MGPU_CAPTURE_ONLY` 除外）：`fg_valid && fg_enabled==0`
  或 `last_real_pub_ms` 超过 500ms 未更新（不再有带 MV/DP 的真帧）持续 150ms →
  `hb_consumer_ms=1`（producer 立即停 GPU 工作）→ `TerminateProcess(..., 43)`。
- **supervisor**（`host_supervise_run`，vrr_host / consumer_v4 默认启用，`MGPU_FG_SUPERVISE=0` 回退）：
  - 父进程与子进程同一个 exe（子进程带 `MGPU_FG_SUPERVISED=1`）；
  - child rc=42（切档重排）→ 立即重拉；rc=43（FG off）→ 轮询 DfSync 直到
    `fg_enabled=1`（或未知/无 producer）再重拉；其它退出码原样返回；
  - 尊重 `host_deadline.txt`（总时长到 → 退出 0）；Ctrl-C 同时终止子进程；
  - 非 game 源 / `MGPU_CAPTURE_ONLY` 不做监督（行为与原来一致）。
- 消费者退出后 producer 侧：present hook 因 `hb_consumer_ms=1` 不再发 colour-only；
  `api_present` no-consumer 门 2s 后 teardown（释放槽/映射），新 consumer 的 plan（新 pid）
  重新 apply → 下一次 on_record 异步重建布局（干净重建）。

### 6.3 启动无白屏（覆盖窗延迟显示）

- `host_init_overlay`：覆盖窗只设样式/z-order，**不 ShowWindow**（`SWP_SHOWWINDOW` 和
  `ShowWindow/UpdateWindow` 移除）；记录 `overlay_noactivate`。opt-in 的
  `MGPU_AMD_FLIPMETER` 探测前才临时 show（探测需要全屏可见窗）。
- `host_show_overlay(HostCtx&)`：在 `stage_present` **第一帧内容已就绪、即将 Present**
  前调用（own presenter 与 library 路径都加），此时才 `SWP_SHOWWINDOW + ShowWindow`。
- 效果：consumer 启动/重拉期间（建链、XeFG/CSO 初始化、等 producer 槽）覆盖窗保持隐藏，
  用户看到的是游戏自己的画面（FG on 时游戏本来就在出自己的真帧）；第一帧插值输出就绪
  才覆盖上去 → 不再有启动几秒白屏/空白。菜单/FG off 时 consumer 直接关闭，更无覆盖窗。

### 6.4 开关/回退

- `MGPU_FG_SUPERVISE=0`：关闭 supervisor（回到单进程 host_run；此时 exit 43 会让脚本退出，
  仅调试用）。
- `MGPU_CAPTURE_ONLY=1`：不做 FG 态退出/监督（采集长跑照旧）。
- 文件：`host_ctx.h`、`host_common_win.cpp`、`host_init_win.cpp`、`host_run_win.cpp`、
  `host_pacing_win.cpp`、`host_pipeline_win.cpp`、`host_present_win.cpp`、
  `vrr_host_win.cpp`、`consumer_v4_win.cpp`；producer：`xm_producer_state.{h,cpp}`、
  `xm_producer_lifecycle_win.cpp`、`xm_record_win.cpp`、`xm_producer_win.cpp`、
  `xm_present_publish_win.cpp`。

### 6.5 真机预期日志

- 开菜单：`[host] FG off (gate=1 stale=0 ...) -> close consumer (exit 43)`（或 gate=0）→
  `[supervisor] child rc=43 (FG off) -> consumer closed; wait FG on`；覆盖窗消失，菜单由游戏窗口显示。
- 关菜单：600ms quiet 后 producer `on_record` 写 `fg_enabled=1` → `[supervisor]` 重拉子进程
  → `[host] overlay shown (first frame ready)` → 直接进入正常插值（全新进程，无 previous/历史残留）。
- 切 DLSS 档位：子进程仍走 `layout change -> exit code 42` → supervisor 立即重拉。

### 6.6 追加（同日第四轮）：consumer 重启时 producer 必须同步重置

真机复测后确认：consumer 新进程连上后，producer 若没把新 `consumer_session` 当作"重启"处理，
就会继续用旧槽/旧 `g_seq`/旧限帧相位/旧 per-session 统计（`xm_tx_apply_win.cpp` 对"同 plan"
只回 ack 不重建；teardown 也不是必然发生），症状就是新 consumer 起来后插值/节拍异常。

修复：
- **producer**：`producer_check_new_consumer_session()`（`xm_producer_win.cpp` / `xm_producer_state.h`）：
  在 `on_record` 与 `api_present` 每帧检查 `g_c->consumer_session`（非 0 且 != `g_seen_session`）：
  - 清 `reset_for_session`、acc/credit/work/帧时间/`g_meta`/挂起状态/颜色挂起/pacer；
  - 若此前已有会话（`g_seen_session != 0`，即 consumer 重启，非首次连接）→ `g_seq=1 / g_pub_seq=0 /
    g_fv=0` 并 `on_relayout_request()`（下一次 on_record 用当前记录尺寸异步重建：新 mapping/
    anchor generation/fences；`ensure_slots_impl` 清 `g_col_bb/g_pcol/g_pkt`）；
  - 首次连接不做 relayout（保持原有首建流程）。
  - `on_teardown_request` 清 `g_seen_session=0` + `colour_reset_pending()`；
    `ensure_slots_impl` 把 `g_c->consumer_session = g_seen_session` 写入新控制块（避免新映射
    出现 0 != 旧 session 的二次触发）。
- **consumer**：
  - `XmConsumer::init`：在写 `consumer_session` **之前** `last_ = c_->frames_published`，
    忽略属于上一 consumer/上一布局的旧 publication；新布局 generation 变化后 `poll_reinit`
    重新 init（`last_=0`）。
  - `host_maybe_reinit_ring`：**不论尺寸是否变化**，ring 重开都作废 `own_prev_invalid`
    （同尺寸 reinit 也会销毁 `mv_local_/depth_local_`，presenter 缓存的 prev 指针会悬空）、
    清 `pair_last_* / mv_seq / prev_mv_slot / cap_fid / last_real_pub_ms / colour_repeat`。

预期日志：新 consumer 连上时 producer 出现
`xm: new consumer session -> per-session reset (+relayout on restart)`，随后
`record: size CHANGE ... re-layout slots`（仅重启时）与 `slots: ok ...`；consumer 出现
`ring re-init (producer re-layout)`（同尺寸也走 generation 变化）。




