# 59. 2026-12-19 ~ 12-20 本轮总结：动态尺寸 + DLSS 切档伪影治理 + 切档重启 consumer + 菜单切换崩溃防护

> 基线提交：`09739c73`（默认 lowlat + capture lane）。本轮所有过程明细在
> `57_ROUND_SUMMARY_2026-12-16.md` §6.5.17–§6.5.34 与 `58_WGC_LOWLAT_LANE_SUMMARY_2026-12-19.md` §5–§39；
> 本文做**一页式汇总**（最终状态 / 默认值 / 开关 / 已知问题 / 下一对话 PBZ 交接）。

## 1. 最终默认状态（CP2077 真机，2026-12-20 06:07 已部署）

| 项 | 默认 | 开关/备注 |
|---|---|---|
| 颜色 | WGC（`MGPU_COLOUR_PROTO=wgc`） | — |
| WGC | `profile=lowlat`、`lane=1`、`LAGMARK=0`、poll 2ms、输入队列 0 | — |
| MV/DP | `fr_direct` 100% | — |
| UI patch / UI 流 / HUDless | **关**（消费者 plan 的 ui 流 `kStreamFlagOff`；`MGPU_OWN_UI_MODE=1`、`MGPU_UI_OFF=1`、`TAG_HUDLESS=0`） | 需要时可 `set MGPU_UI_OFF=0 & MGPU_OWN_UI_MODE=4 & MGPU_TAG_HUDLESS=1`（`cons_2077.bat` 已改 `if not defined`） |
| FG 输入车道 | `fg(l1 m0)` = SL tag lane（TransportPlan v3） | `MGPU_FG_LANE=auto\|sl\|ngx\|upscaler`、`MGPU_FG_MODEL=auto\|port\|keep2x` |
| XeFG 模型 | **全程 model 16**（ported MFG；`keep2x=false`、`live_count` no-reinit） | `MGPU_MFG_PORT=0` 回退全 model 18；`MGPU_XEFG_LIVE_NO_REINIT=0` 走 stock |
| 自动 k | 探针 + floor（不出现 k=1；`nat` 用周期中位） | `MGPU_K_PROBE=0` 关探针 |
| **切档（颜色/MV/DP 尺寸变化）** | **重启 consumer 进程**：host `TerminateProcess(...,42)` → `cons_2077.bat` 循环重启；总时长由 `MGPU_LOG_DIR\host_deadline.txt` 跨重启保持 | `MGPU_RESTART_ON_LAYOUT=0` 回退进程内路径 |
| 进程内 reset（回退路径） | `invalidate_prev + forceSelfPair + SceneDecision detour scene-cut ×2`（保持同一 context/port） | `MGPU_OWN_RECREATE=1` 重建 presenter；`MGPU_XEFG_COLD_RELOAD=0` 不冷重载 |
| 菜单 DLSS/RT 切换 | `fg gate quiet window`：关闭 300ms / 开启 600ms 内不盖 marker/不 present/不 record | `xess_mfg_producer.dll` 06:07:34 |

## 2. 本轮关键改动（按主题，细节见 58 § 对应节）

### 2.1 颜色 / MV / Depth 动态尺寸（58 §8–§9）
- provider 不再丢弃 render<output 的 SR-lane MV/DP（`MGPU_DROP_SR_LANE_MV=1` 可回退）；
- producer：尺寸变化统一异步重排槽（grow 立即 / shrink 需 15 帧候选防 DLSS-RR 小尺寸插播）；
- consumer：`ring.poll_reinit` → 重开 ring + prefetch pool/scratch 重建 + MV/DP upscale 重建；
- 颜色：`WgcCapture::refresh_size()` 重建 WGC 池/session；`ColourBridge::ensure` 只重建 source（sink 固定输出 4K）。
- 复现台（`fr_harness`）：`HARNESS_SIZE_SCRIPT`（`outW,outH,mvW,mvH,dpW,dpH:frames;...`）+ `HARNESS_NO_MV/NO_DEPTH/DROP_*_EVERY/MV_DP_MISMATCH` 等异常开关；
  场景 `ds_dyn_mv_sizes`、`ds_dyn_mv_pf1_lane1`、`ds_dyn_colour_out`、`ds_dyn_mixed_pf1`、`ds_no_mv`、`ds_no_depth`、`ds_drop_mv_every`、`ds_mvdp_mismatch`、`ds_dyn_mismatch`（均 0 device removed）。

### 2.2 1X / 菜单 / 启动白屏（58 §5–§7、§10）
- onex 下 `WgcColourSource::acquire` 不再做 8ms 重试（无新帧立即返回 → repeat-last-frame 按 120Hz）；
- WGC 默认捕获光标（`MGPU_WGC_CURSOR=0` 关）；
- 1X 下 lane 预取门误判导致 `drain_game` 停摆（白屏）已修（`onex_pre = pf_fg1x()||mv_starve1x||ring.unsupported()`）；
- producer `api_present` no-pending 路径刷新 `hb_producer_ms`（菜单不再掉 Searching）；
- 方案 A：no-pending 路径也走限帧器（`df_lim_k=1` ⇒ ≤120Hz）。

### 2.3 自动 k（58 §13–§16、§19）
- `in` 口径为“我方取帧率”，新增 `psup`（生产端发布率）区分“游戏供给”与“消费侧取不上面”†；
- 周期振荡（4→3→2→3→4）根因：把 wait 补偿后的 `work_p50` 当 nat ⇒ 改为 `period_p50` + 回压时（holding）不规划；
- 探针下探：失败退避 30/60/120s；成功后记 floor，禁止规划器抬回；下限夹到 2；
- 实测：`auto_steady_30` k=4 稳、`auto_steady_40` k=3 稳、`auto_steady_60` 探针 3→2 OK 后保持 k=2；质量档 k=3、平衡档 k=2 可达（视消费侧吞吐）。

### 2.4 DLSS 切档核心 bug（58 §17–§18、§22–§25）
- `fr_codec.hlsl` 非对齐 tile 边界编解码错位（2227x1253 等）→ 用 `pw` 代替 `kTileW`（bit-exact 回归通过）；
- `mv_scale` 被消费端二次归一化（×W/render_w）→ 改为生产端 verbatim（XeFG 单位=MV 网格像素）；
- **FG 输入车道**：SL tag lane 与 NGX/upscaler lane 竞争 `g_pending` → 消费者 TransportPlan v3 增加 `fg_lane`（`cons_2077.bat` 默认 `sl`），shim 按 plan gate 其它 lane；`fg_model` 预留；
- MV/DP NaN（0xFFFF）清理（fr_codec `ldPix`）已加；（质量/平衡档仍见 NaN 记录，需另查）；
- 配对/水位/断言诊断（`[diag3]`, `4X-VERDICT`）。

### 2.5 切档伪影的探索历程（58 §15、§20–§21、§26、§29–§38）
- 试过并保留为可回退选项：presenter recreate、restore/reinstall port、冷重载 libxess_fg（复制 `libxess_fg_gN.dll`）、
  保持同一 context + invalidate/selfPair + `SceneDecision` detour 强制 scene-cut（MFG-Unlocker 方案，
  含 hostReset→scene-cut、1X-exit→scene-cut）；**都只能减轻不能消除**；
- 结论：**进程内无法把 XeFG 状态彻底洗净**（实验 A：只重启 consumer 残影消失）⇒ 定案 **切档重启 consumer 进程**：
  - `host_present_win.cpp`：`own_recreate` 分支默认 `want_restart` → 打印 `layout change (epoch, mv/dp) -> restart consumer process (exit code 42)` → `TerminateProcess(...,42)`；
  - `cons_2077.bat`：`:cons_loop` 运行 host；返回 42 则 `>> log` 追加并重启；
  - `host_init_win.cpp`：`host_deadline.txt`（epoch 秒）跨重启保持总时长（`deadline set` / `restart deadline: remaining`）。
  - 真机结果（055313 轮）：3 次切档（2560/2227/3840）每次 consumer 重启续时正常；**所有档位伪影全部消失**。

### 2.6 菜单开 RT / 改 DLSS 选项崩溃（58 §39）
- dump 解析：`0xC0000005 READ 0x28` @ `nvwgf2umx.dll+0x341259`（NVIDIA D3D12 UMD）；
  同签名在 2026-12-19 23:33 切 DLSS 档时也出现过；崩溃线程栈含 Cyberpunk2077/nvwgf2umx/ntdll + fakerFG(`dxgi.dll`)；
- 时序：`SetOptions mode=0` → `fg gate enabled=0`（~200ms 菜单）→ `SetOptions mode=1` → `fg gate enabled=1` → ~200ms 后崩；
- 防护：**fg gate quiet window**（`g_fg_quiet_until_ms`）：关闭 300ms / 开启 600ms 内 `api_present_marker`、`api_present`、`on_record` 全直接返回；
- 待复测确认是否解决（下一步）。

## 3. 验证记录（复现台 / 真机）
- 复现台：动态尺寸 9 个场景 0 device removed/0 Execute failed；`auto_fluc_30_60` k 2↔4、`ds_dyn_*` 多次重排；
  `fr_codec_gpu_test --shared` 各尺寸 bit-exact；
- 真机长跑（日志 `game2077_long_20261220_055313`）：3 次切档重启 consumer 后**各档位伪影消失**；之后菜单开 RT 崩溃（已加 quiet window）。

## 4. 本轮改动文件（未提交，43 项）
- 文档：`57_...md`、`58_...md`（+ 本文 59，README 索引）
- 传输/生产者：`xm_producer_lifecycle_win.cpp`、`xm_producer_state.h/.cpp`、`xm_producer_win.cpp`、`xm_record_win.cpp`、
  `xm_present_publish_win.cpp`、`xm_present_streams_win.cpp`、`xm_consumer_transport_win.cpp`、
  `xm_tx_layout_win.cpp`、`xm_tx_apply_win.cpp`、`xm_tx_internal.h`、`mgpu_shared.h`（plan 字段）
- 消费端：`host_ctx.h`、`host_init_win.cpp`、`host_pacing_win.cpp`、`host_pipeline_win.cpp`、`host_present_win.cpp`、
  `host_colour_wgc_win.cpp`、`host_common_win.cpp`、`host_window_win.cpp`、`own_presenter_win.h/.cpp`、`consumer_main/v3`、
  `colour_bridge_win.h`、`wgc_capture.h/.cpp`、`fg_api_win.cpp`
- shim：`dlssg_provider_win.cpp`、`dlssg_sink.h`、`xm_transport.h`（plan v3）、`xefg_unlock_win.h`、新增 `xefg_scene_detour_win.h`
- 工具/脚本：`tools/fm_fakefg_win.cpp`、`tools/perf/win/run_scenarios_win.py`、`cons_2077.bat`、`prod_2077.bat`、
  新增 `tools/perf/win/fr_codec.hlsl`、`run_long_2077.py/.bat`、`run_long_2077_recreate.bat`

## 5. 已知问题 / 风险
1. 菜单开 RT 崩溃：已加 fg gate quiet window（600/300ms），**待真机复测**；若仍崩可延长或进一步在 quiet 内跳过 dxgi `present_marker`。
2. 质量/平衡档 `cur.mv/cur.dp` 仍见 0xFFFF(NaN) 采样（DLAA 无）；fr_codec NaN 清理在该路径是否生效待确认。
3. UI/屏幕边缘的“轻微”重影：切档重启后应无；若在 uiMode=NONE 下仍可见属固有效应（可试 UI 合成 A/B）。
4. 切档重启会闪/短暂 1X（~1–2s，overlay 重建）；`MGPU_RESTART_ON_LAYOUT=0` 可关。
5. `57/58` 文档里 §27/§28 编号缺失（历史编号跳号），按时间顺序以 58 的 § 标题为准。

## 6. 下一对话：PBZ（UE5）真机测试交接
- 目标 exe：`F:\steam\steamapps\common\PBZ\platform\steam\PBZ.exe`；部署目录 `F:\steam\steamapps\common\PBZ\platform\steam\`（旧 lock_frame 部署位置）。
- lock_frame 里 PBZ 的兼容要点（先看 `lock_frame/docs/PBZ_TEST_STEPS.txt`、`PBZ_DLSSG_LANE_TEST.md`、`PER_GAME_COMPAT_2026-11-25.md`）：
  - **PBZ 会 stage SL tag 但从不 Evaluate DLSS-G**（`mgpu_fg_api.h:32`、`producer.cpp:4279`）——故需 `FakeSlDlssg=1` / tag lane 或 `FakeDlssgFeature=1` 走 DLSSG 参数块（`PBZ_DLSSG_LANE_TEST.md` 的 `FgInput=DLSSG` A/B 配置）；
  - 旧 PBZ `fakerFG.ini`：`Mode=consume, FgInput=Upscaler, DepthInverted=1, ColourStream=0, StreamPercent=150`；
  - PBZ/UE5 的 depth 需 `DepthInverted=1`、`MvResample=1`；UE 自动 `--fg-far-finite 75000`（PBZ.exe 显式标为 UE 表项，far 由相机/派生平面提供时）；
  - 历史坑：PBZ MV 曾被记录为“不可用”；`R32_TYPELESS/D32_FLOAT/R32_FLOAT` 统一 R32_FLOAT；`OpenExistingHeapFromFileMapping` 在 PBZ 上可能阻塞数秒；colour lag 曾达 13 次发布；
  - 面板 120Hz；不要同时跑其他 consumer；日志 `PBZ_fakerFG.log` / `PBZ_mfg_producer.log` / `lock_frame\lock_frame_*.log`。
- 在 mgpu_xessmfg 侧的对应项：`MGPU_SL_TAG_LANE`（默认 1）、`MGPU_FAKE_SL_PLAYER`（默认 1）、`MGPU_STRIP_DLSSG`（默认 1）、
  `MGPU_SL_REQUIRE_HUDLESS`、`MGPU_SL_IGNORE_EVAL_TAGS`、`MGPU_OWN_DEPTH_INV=1`、`MGPU_DEPTH_FP16`、`MGPU_FG_LANE`（plan v3，建议 PBZ 先试 `auto`/`sl`，再 A/B `ngx`/`upscaler`）、
  `MGPU_HOST_SOURCE=game` + `MGPU_GAME_EXE=PBZ.exe` + `MGPU_HOST_FG=1/MV=1`。
- 已新建 PBZ 骨架脚本（纯 ASCII + CRLF，参考 2077 版改 exe/路径/默认 env，可直接拷到 `E:\mgpu_trackb_test` 使用）：
  `mgpu_xessmfg/tools/perf/win/prod_pbz.bat`（`GAME=F:\steam\steamapps\common\PBZ\platform\steam`、`EXE=PBZ.exe`、
  `MGPU_LOG_DIR=logs\gamepbz`；内置 `MGPU_SL_TAG_LANE=1`/`MGPU_FAKE_SL_PLAYER=1`/`MGPU_STRIP_DLSSG=1`（默认已 1，可覆盖 A/B）、
  `MGPU_SL_REQUIRE_HUDLESS=0`/`MGPU_SL_IGNORE_EVAL_TAGS=0`）与
  `mgpu_xessmfg/tools/perf/win/cons_pbz.bat`（`MGPU_GAME_EXE=PBZ.exe`、`MGPU_FG_LANE=sl`（`auto` 等价，可 A/B `ngx`/`upscaler`）、
  `MGPU_FG_MODEL=auto`、`MGPU_OWN_DEPTH_INV=1`，含 rc=42 切档重启循环）。
