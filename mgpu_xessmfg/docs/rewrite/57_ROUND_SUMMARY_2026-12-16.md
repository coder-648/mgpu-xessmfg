# 57 · 2026-12-16 本轮总结与真机测试交接

> 本轮主线：修 CP2077 多帧 `lag0` 重影/菜单延迟，落地配对协议 v1/v2 + OF 降级，
> 明确 1X 消费端纯显示通路 + 握手全程 120Hz 上限，以及自动档 k 换档迟滞/稳定度守卫。
> 复现台已验证；1X 原子切换/菜单流程与 k 守卫真机效果待下一轮新对话上真机确认。

## 1. 已完成并验证

| 项 | 状态 | 关键结论 |
|---|---|---|
| lock_frame 风格 lag0 重影修复 | **真机已验证** | `wgc_capture_win.cpp::emit()` 先同步读当前 WGC 帧 marker（copy→staging→Map 阻塞作 GPU 同步点），再整帧 `CopyResource` + fence wait；`settle` 默认 8→0ms。`DEF_20261216_050705.log`：`[pair2] strict 100%`、`wgc_cap=53.4ms(max 78)/real_at_present=81.6ms(max 94)`、`out_meas=120Hz`、无 `marker staging Map waited`，用户确认残影消失。 |
| 版本化配对协议 v1/v2 | **完成，复现台通过** | `pair_protocol.h`：v1 旧 marker/时间戳；v2 WGC-anchor + 水位限发 + reanchor + 重复丢弃 + last-slot/OF 兜底。`PairProtocolSpec` 进入 `TransportPlan`（plan version=2）、`DfSync`、`XmControl`；消费端 `MGPU_PAIR_PROTO=v1|v2`，生产端读 plan。 |
| v2 miss 降级链 | **完成，复现台通过** | `FallbackLastSlot` + FFX Optical Flow + depth 引导上采样：`include/mgpu/runtime/of_fallback_win.h`、`src/runtime/host_of_fallback_win.cpp`、`host_present_win.cpp`；`MGPU_PAIR_TEST_DEGRADE_EVERY=N` 可强制验证降级路径。 |
| 菜单 1X 修复（第一版） | **真机部分验证** | `df_lim_k` 全部 9 处写点按 `h.fg1x` 保护；自动档补上 1X 进入/退出（只 `set_enabled`，不改 interp）；`Ctrl+Alt+Q` 退出 overlay。菜单延迟根因：`state=2` 路径把 `df_lim_k` 写回 1，生产端跑到 ~120fps/更高而消费端 realOnly 60，WGC 积压 1–2s。 |
| 1X 纯显示通路 + 握手全程帧率上限 | **已实现，复现台无回归，真机待验证** | 见 §2。 |
| 自动档 k 换档区间/稳定度守卫 | **已实现，单测+复现台通过** | 见 §3。 |

## 2. 1X 态纯显示通路与生产端全程帧率上限

### 2.1 日志证据（`DEF_20261216_051109.log`）

同一次运行中两次进入 1X，一次异常一次正常：

- **异常那次**：
  - 进 1X 前已有 `wgc_cap=508ms` 积压；
  - 进 1X 后 `[own] take: avg=47.08ms max=941.63ms`、`out_meas=3.9`、`[wf] ... (skip)` 连续刷；
  - 根因：worker 读 `pf_fg1x()` 是主线程 `publish_pf()` 的发布快照；主线程正卡在 `present take()` 等 worker，
    worker 还停在旧 FG 流程里等 publication，双方互相等待，worker 不能立刻看到 1X。
- **正常那次**：
  - `[own] 1X present: REAL-ONLY` 后 `out_meas=120`、`[own] take avg=0.02ms`，120Hz 菜单直通干净。

### 2.2 修改

1. **1X 定义 = 只显示真实画面**：
   - `HostCtx::fg1x` 改为 `std::atomic<bool>`；`pf_fg1x()` 直接读原子位（不再等主线程下一次 publish）；
   - worker 在 1X 立即跳过 FG 配对、publication 等待、MV/Depth 采集与回压链路；`stage_capture` 重复/配对守卫加 `!fg1x` 旁路；
   - 仅走 WGC 最新颜色 → 颜色准备 → own presenter `REAL-ONLY` 单帧呈现；`stage_prepare`/present 中所有 MV/FG 分支由 `wg_fg1x` 跳过。
2. **握手/控制面告诉生产端全程 ≤ 屏幕最大刷新率**：
   - `stage_pacing()` 每次控制面把 `DfSync.cap_max_hz = round(panel_hz)`（当前 120）写入；
   - 生产端 `ProducerLimiter` 的全程上限 `cap_engage = cap_on && pace_valid`，**不再依赖 ack 心跳**；
   - 1X 下 `df_lim_k=1`，`cap_max_hz=120` ⇒ tick = `1e6×1/120 = 8.33ms` ⇒ 输入/交付 ≤120Hz；
   - FG 运行下 `df_lim_k=applied_k`，tick = `applied_k×1e6/120` ⇒ 输入 ≤120/k，输出 = 输入×k ≤120。
3. 相关文件：`host_ctx.h`、`host_pacing_win.cpp`、`host_pipeline_win.cpp`、`producer_limiter.h`、`wgc_capture_win.cpp`、`host_present_win.cpp`、`own_presenter_win.cpp`。

## 3. 自动档 k 换档迟滞 + 稳定度守卫

### 3.1 日志证据

`DEF_20261216_051109.log` 自动档反复换 k：

```text
[host] ctl RUN -> k=3 (plan 4->3 fin=55.5 lim_k=3)
[host] ctl RUN -> k=4 (plan 3->4 fin=34.4 lim_k=4)
[host] ctl RUN -> k=3 (plan 4->3 fin=40.6 lim_k=3)
[host] ctl RUN -> k=4 (plan 3->4 fin=37.2 lim_k=4)
```

原因：`plan_k_step(auto_band)` 是无状态的 `ceil(cap/fin)`，输入率在 `cap/k` 边界（k=3↔40Hz、k=4↔30Hz）
附近波动时每 50ms 就会来回切；菜单/1X 的 `fin` 跳变也会触发换档。

### 3.2 实现（`k_planner.h::KSwitchGuard` + `host_pacing_win.cpp`）

- **升档区间**：`k_cur * fin < cap * (1 - up_margin)`，默认 `up_margin=0.15`；且每次只升一档；
- **降档区间**：`k_cand * fin >= cap * (1 + down_margin)`，默认 `down_margin=0.05`；且每次只降一档；
- **稳定度**：候选档连续 `stable_ticks=8` 次（50ms/tick ≈400ms）一致才计数；中途变化清零；
- **最小换档间隔**：`dwell_ms=1500ms`；
- **1X/MEASURE 不换档**；MEASURE 落位、进出 1X 时 `note_external()` 同步并重置计数/dwell；
- **`df_lim_k` 用实际应用的 `applied_k`**，不用被守卫拦截的 plan 值（避免“想升 4 被留在 3 却把输入限到 30Hz”自锁）；
- 环境变量可调：`MGPU_K_UP_MARGIN`、`MGPU_K_DOWN_MARGIN`、`MGPU_K_STABLE_TICKS`、`MGPU_K_DWELL_MS`。
- **⚠ 2026-12-16 06:00 更新**：阈值口径已改为“稳定 120Hz 输出”（扣 8% 开销 + 5% 余量、降 k 难升 k 容易），
  默认值见 §6.4-B；本节旧的 15%/5% 阈值描述仅作历史记录。
- 单测：`tests/test_k_planner.cpp::test_k_switch_guard`，Windows 运行 `mgpu_k_planner_tests.exe` → `OK: pass=96 fail=0`。

## 4. 复现台验证（2026-12-16，最新构建）

命令（在 Windows cmd 中运行，使用 Windows Python；WSL python 因路径/tasklist 不可用）：

```bat
cd /d E:\mgpu_trackb_test
python bench\perf\run_scenarios_win.py --duration 28 --warmup 4 --only auto_steady_30,auto_steady_40,auto_fluc_30_40_jit,auto_fluc_30_60
python bench\perf\run_scenarios_win.py --duration 24 --warmup 4 --only auto_fluc_heavy,auto_light_burst
```

| 场景 | 结果 |
|---|---|
| `auto_steady_30` | `k4=100%`，`ctl transitions=0`，`out_real=113.1`、`out_decl=119.0`，`pair2 strict 100%`，`drainfail=0` |
| `auto_steady_40` | `k3=100%`，`ctl transitions=0`，`out_real=112.8`、`out_decl=117.9`，`strict 100%` |
| `auto_fluc_30_40_jit` | `k4=100%`，`ctl transitions=0`，`strict 100%`；40↔30fps + ±15% 抖动无换档抖动 |
| `auto_fluc_30_60` | `k4=100%`，`ctl transitions=0`，`strict 100%` |
| `auto_fluc_heavy` | 45/32/26/38fps + ±12% 抖动 + 重负载：`k4=100%`，`ctl transitions=0`，`drainfail=0`，`strict 100%` |
| `auto_light_burst` | 30fps 中插 70fps 段：仅 2 次换档，每次升一档 `k2→k3→k4`（`guards=3/0`/`4/0`），无来回抖；`strict 100%` |

说明：
- 复现台生产端限帧器把输入钉到 `cap/k`，所以多数波动场景输入读数落在 30fps 附近，`ctl transitions=0` 说明守卫不会因菜单/抖动误切；`auto_light_burst` 是唯一真正触发多档变化的场景，体现逐档 + dwell 生效。
- 复现台没有“游戏菜单 `fg_enabled=0`”触发源，1X 原子切换/菜单 120Hz 需真机验证。
- 复现台基准脚本副本位于 `E:\mgpu_trackb_test\bench\perf\`，部分新增场景（如 pair_v2）需从 `mgpu_xessmfg/tools/perf/win/run_scenarios_win.py` 同步。

## 5. 构建/部署/源码同步注意事项（重要）

- 工作源码：`/home/cainiao/m_local/mgpu/mgpu_xessmfg/`；
- 实际构建目录：`E:\mgpu_trackb_test\src\`（**是副本，不是符号链接**）。改动 `mgpu_xessmfg/include|src|tests|tools` 后，必须同步到 `E:\mgpu_trackb_test\src\` 再构建，否则编译的是旧代码：
  ```bash
  cp mgpu_xessmfg/include/mgpu/runtime/host_ctx.h /mnt/e/mgpu_trackb_test/src/include/mgpu/runtime/
  ...（按改动文件对应复制到 src/include、src/src、src/tests、src/tools）
  ```
- 构建：`cd /d E:\mgpu_trackb_test && set SKIP_TESTS=1&& _build_once.bat`（`ctest` 有 5 个历史遗留失败断言：transport/xm_protocol/fg_contract/p2_pure/credit_gate，故用 `SKIP_TESTS=1` 或单独跑目标测试）；发布到 `bin\`。
- 部署游戏目录：`E:\mgpu_trackb_test\_deploy_once.bat`（复制 `fakerFG.dll`→`dxgi.dll`/`nvngx_dlssg.dll`/`fakerFG.dll`、`xess_mfg_producer.dll`、shaders）。
- 单独跑测试：`cmd /c build\tests\Release\mgpu_k_planner_tests.exe`。
- 当前构建/部署状态：已完成并同步到工作目录与 `E:\mgpu_trackb_test\src`；游戏当前已关闭；所有改动尚未 git commit。

## 6. 下一轮真机测试清单（新对话直接照此做）

### 6.1 启动
1. 确认没有残留 `Cyberpunk2077.exe` / `mgpu_consumer` / `mgpu_vrr_host.exe`。
2. 通过 `prod_2077.bat` 或现有方式启动游戏（CP2077 4K 无边框，DLSS FG=ON，最好先停在可操作场景或菜单）。
3. 启动消费端：
   - Windows cmd / 带 Windows PATH 的环境：`python E:\mgpu_trackb_test\run_ab_2077.py --run DEF --seconds 60 --note k_guard_1x`；
   - 或直接用户原有 `run_ab_2077.py` 方式（注意 WSL 下 python 直接跑会因 `tasklist/taskkill/cmd` 找不到而失败，需 `--skip-game-check` 或使用 Windows Python）；
   - 默认配置：`MGPU_WGC_LAGMARK=0`、`MGPU_PF_DEPTH=2`、`MGPU_WGC_SETTLE_MS=0`、`MGPU_PAIR_PROTO=v1`、自动档 `MGPU_HOST_FG_K=0`、`MGPU_LOG_DIR=logs\ab2077`。

### 6.2 观察项（按优先级）

1. **k 收敛/稳定（本轮重点）**
   - 启动后看 `[host] ctl RUN -> k=... (plan ... fin=... lim_k=... guards=... )`：每次换档应间隔 ≥1.5s，且一次只变一档；
   - `fin≈34–40Hz` 波动阶段不应出现频繁 `k=3↔4`；应保持在某个档位直到场景真正持续变化（例如 `fin<34Hz` 持续 400ms 才升 4，`fin>42Hz` 持续才降 3）；
   - 若仍抖动，可用环境变量临时收紧/放宽：`MGPU_K_UP_MARGIN=0.15`、`MGPU_K_DOWN_MARGIN=0.05`、`MGPU_K_STABLE_TICKS=8`、`MGPU_K_DWELL_MS=1500`。
2. **菜单 1X（上一轮修复 + 本轮原子/上限）**
   - ESC 进菜单 5 次：每次应见 `[host] 1X: fg_enabled=0 -> FG off ...` 与 `[own] 1X present: REAL-ONLY`；
   - 菜单期间 `out_meas≈120`，不应再出现 `out_meas=3.9` / `[own] take max ~1000ms`；`real_at_present` 不应有 1s 级尖峰；
   - 菜单时 `in` 应被限制 ≤120（`cap_max_hz=120`），生产端不应跑飞；退出菜单 `[host] FG on` 后回到 FG/自动档。
3. **lag0 重影（已真机修过，回归确认）**
   - 默认 `LAGMARK=0 + settle=0 + PF_DEPTH=2 + v1`；看 `[pair2] strict` ≥99.8%（最好 100%）、`[lat] wgc_cap/real_at_present` 远低于 lag1 的 ~118ms；
   - 画面快速转动/菜单切换无残影/回放旧帧。
4. **可选 v2 / 长稳**
   - 回归通过后可设 `MGPU_PAIR_PROTO=v2` 跑一次对比，再跑 10–15 分钟（`MGPU_HOST_SECS=900`）确认无累积积压/设备移除。

### 6.3 日志判据与抓取

- 归档：`E:\mgpu_trackb_test\logs\ab2077\DEF_<stamp>.log/.meta.txt/.summary.txt`；
- 关键 grep：
  ```text
  [host] ctl RUN -> k=      （换档是否带 guards、是否逐档）
  [host] 1X / [host] FG on   （菜单进出）
  [own] 1X present          （REAL-ONLY）
  [host] rate=              （in/out_decl/out_meas/k/band）
  [lat] / [own] take / [pair2] strict
  ```

## 6.4 真机第二轮追加修复（2026-12-16 06:00）

### A. 菜单 1X 卡顿 ~1s 修复（`pub stall` 时长阈值）

- 日志证据（`DEF_20261216_055003.log`，菜单进出 21 次）：3 次出现
  `[own] take: avg=232.44ms max=1125.40ms` / `max=1060.48ms` / `max=1145.79ms`，
  时间点与 `[host] pub stall <n> -> 1X present colour (menu/paused)` 完全重合。
- 根因：`host_pipeline_win.cpp` 的 `pub stall` 等待是 `60 × Sleep(1)`；Windows 默认
  定时器粒度 ~15.6ms 时单次 Sleep(1) 实际睡 ~15.6ms ⇒ 60 次 ≈ 0.94–1.1s。
  暂停菜单时生产端 `pub=0 skip(pending=1)` 停发，worker 空转 ~1s 才切 1X，
  主线程卡在 `pf_q.take()` ⇒ 用户看到“菜单卡 1 秒多”。
- 修复：改用时长阈值 ≥120ms（与 `ring starve` 同口径），用 `GetTickCount64`
  （`HostCtx::pub_stall_t0_ms`），等待中 `Sleep(0)`；新 publication 到达时清零。
- 另：菜单 1X 期间 `wgc_cap/real_at_present` 报 1–2s 是**指标假象**——marker 只在
  生产端 publish 时写入（`xm_marker_win.cpp`），停发时角落 marker 不刷新
  （`[wgc] normal emit age=2281ms`），不代表画面真旧 2s；`in=120` 为 WGC/DWM 合成
  重复交付率。

### B. k 决策改为“稳定 120Hz 输出”标准（降 k 难、升 k 容易）

用户口径：120Hz 稳定输出观感最好；决策要以“当前场景扣掉其它开销后能否**稳定**
跑满 120”为准，并保守偏向更高 k：

- 扣渲染卡其它操作开销 8%（`overhead_ratio`），并要求高出 cap 5% 余量（`need_margin`）；
- `k_from_measure`（MEASURE 落位）与 `plan_k_step(auto_band)`：
  `k = ceil(cap*(1+need_margin) / (in_free*(1-overhead_ratio)))`
  ⇒ c=120 时：39–40fps→k4、45fps→k4（3×45×0.92=124.2<126）、48fps→k3；
- `KSwitchGuard`：`eff=fin×(1-overhead_ratio)`；
  - 升 k（容易）：`k_cur×eff < cap×(1+up_margin=5%)` → 升一档，稳定 8 tick / dwell 1.5s；
  - 降 k（难）：`(k-1)×eff ≥ cap×(1+up_margin+down_margin=10%)` → 降一档，
    且需 `down_stable_ticks=16`（≈800ms）稳定窗；
- 环境变量：保留 `MGPU_K_UP_MARGIN`（=need_margin，默认 0.05）、`MGPU_K_DOWN_MARGIN`
  （=down 额外迟滞，默认 0.05）、`MGPU_K_STABLE_TICKS`（8）、`MGPU_K_DWELL_MS`（1500）；
  新增 `MGPU_K_OVERHEAD`（0.08）、`MGPU_K_DOWN_TICKS`（16）。
- 单测：`mgpu_k_planner_tests` pass=115 fail=0；`mgpu_k_capacity_tests` pass=239 fail=0
  （`tests/test_k_planner.cpp` / `tests/test_k_capacity.cpp` 已按新口径更新：
  fin=40/45→k4，fin=48→k3）。
- 备注：复现台 `auto_steady_40` 等场景的预期 k 从 3 变为 4（因稳定 120 标准），
  如有断言需同步调整。

## 6.5 颜色流传输协议（第 4 条流：wgc / stream，消费者选择）

> ★ 2026-12-16：把 **colour** 接入与 MV/DP 同一套 per-stream TransportPlan 机制，
> 协议二选一由消费者决定（默认 `wgc` = 原路径，100% 兼容）：
>
> | 协议 | lane | 生产者 | 消费端 |
> |---|---|---|---|
> | `kSpWgc` | `kLaneWindowCapture(6)` | 不做颜色工作（环里只声明） | 原 WGC 窗口抓取（`drain_game`） |
> | `kSpStream` | `kLaneRawBuffer(4)` | backbuffer→staging→DMA→共享 raw buffer 槽 | 同槽同 fence 读 → D3D12 纹理 → ColourBridge（无 WGC/D3D11） |

### 协议/规划
- `xm_transport.h`：`kStreamCount 3→4`、`kStreamColour=3`（复用历史 HUDless 控制槽位 3）；
  新增 `kSpWgc=4` / `kSpStream=5`、`kLaneWindowCapture=6`、`colour_proto_is_wgc/stream()`；
  `plan_check` 强约束（颜色流只接受 wgc/stream，其它流不接受）；
  `TransportPlan()` 默认颜色流 = wgc（旧行为）；`plan_from_env`：`MGPU_COLOUR_PROTO=wgc|stream`
  （别名 raw）、`MGPU_COLOUR_SLOTS=2..8`（默认 3）。
- `third_party/mgpu_shared/mgpu_shared.h`：`DfSync.tp_s_*[3]` → `[4]`。
- `stream_plan.h` / `xm_layout.h`：`RingRequest/LayoutRequest` 增加 `colour_enabled/colour_slots`
  （`kPlanColour=3`）；`plan_ring` 第 4 槽位按 colour 规划（raw buffer，4B/px）。

### 生产者（按协议分派）
- 新文件 `src/transport/xm_tx_colour_win.cpp`：`colour_stream_enabled()` / `colour_submit(io)`；
  wgc = no-op；stream = `tex_to_buf(staging[2])` + `add_pending_copy` 到颜色槽。
- `xm_tx_layout_win.cpp`：`colour_stream_plan` 时分配颜色短环（`pitch256(g_patch_w)*h+256`，64K 对齐，
  默认 3 槽），控制流 3 发布 `offset/slot_size/slot_w/h/slots/width/height/format/codec=2/lane`；
  每槽 `g_slot[i].col`（BUFFER + cross-adapter/UAV）。
- `xm_producer_win.cpp`：`detail::slot_col(slot)`（`slot % colour_slots`）；`Slot::col`。
- `xm_tx_stage_win.cpp`：raw staging 扩到 3 格（idx 2 = colour），pending copy 名单 4→8。
- `xm_present_streams_win.cpp`：DP 段之后提交颜色流（`proto_is_colour_stream()` 且 `pending.bb`），
  并把真实 backbuffer 格式写进 `streams[3].format`。

### 消费端（颜色来源抽象）
- 新文件 `include/mgpu/runtime/colour_source.h` + `src/runtime/host_colour_stream_win.cpp`：
  `host_colour_is_stream()` / `host_colour_stream_capture()` / `host_colour_stream_prepare()`；
  `drain_game` 在 `colour_proto==1` 时直接分派（WGC 原实现不变）。
- `HostCtx::colour_proto`（`host_run_win.cpp` 由 `tp_plan.s[kStreamColour]` 设置）。
- `stage_capture` 开头（stream）：`peek_latest_ready` 取最新 ready 槽 → 以同槽 `frame_id/qpc_ms`
  填 `cap_fid/cap_qpc_ms`（配对协议 v1/v2 仍按同一规则匹配，颜色与 MV/DP 同 fence，天然 100% 配对）；
  `stage_prepare` 在 `colour.convert` 前把槽拷进 bridge 的 D3D12 源纹理。
- `xm_consumer.h/.cpp` + `xm_consumer_transport_win.cpp`：`col_` 槽（stream 槽位 3 的 raw buffer）、
  `peek_latest_ready()`、`copy_colour_to_tex()`（256B 行距 footprint，20ms 有界 fence 等待）；
  `[rx] streams` 日志加 `colour(...)` 第 4 段。
- `colour_bridge_win.h`：新增 `ensure_d3d12_stream(w,h,fmt)` / `d3d12_stream_target()` /
  `stream_src_` 模式（write_srv 绑定 `stream_tex_`；convert 跳过 D3D11/共享 res 拷贝，
  dispatch 后把源还回 COMMON）。

### 验证与状态
- 构建：`_build_once.bat`（`SKIP_TESTS=1`）0 error；已 `_deploy_once.bat`。
- 单测：`mgpu_k_planner_tests` 115/0、`mgpu_k_capacity_tests` 239/0、
  `mgpu_producer_tests` 4802/0、`mgpu_consumer_tests` 22/0、
  `mgpu_transport_tests` 73 passed / 2 failed（2 条为历史遗留 UI 默认 raw 断言）、
  `mgpu_xm_protocol_tests` 29/4（历史遗留 canonical 断言）。
- **尚未真机 GPU 验证**（需要重启游戏 + `MGPU_COLOUR_PROTO=stream`）：
  1) 先默认 `wgc` 回归（必须 100% 等价旧路径：`plan` 多一段 `colour(p4 ... L6)`、`[rx] streams` 多一段 colour）；
  2) `MGPU_COLOUR_PROTO=stream`：看 `[tx] applied plan ... colour(proto=5...)`、`[rx] streams colour(p2 ... sl3 L4)`、
     `[colour] stream source ...`、`[host] rate`/`out_meas`/`pair2 strict`、`real_at_present` 是否从 ~72ms 降到 ~30ms；
  3) 已知限制/待办：`fg_enabled=0`（暂停菜单，生产端 `pub=0 skip(pending=1)`）时颜色流会停发，
     需要后续让 producer 在 FG 关闭时仍拷颜色（或消费端 1X 临时回退 WGC）。

### 6.5.1 复现台测试 + 性能埋点（2026-12-18）

**修复（复现台暴露）**：stream 协议下若在 present 的拷贝队列里读游戏 backbuffer，会因
状态已变（PRESENT）造成非法 barrier → **device removed 0x887A002B**（与 UI patch 同坑）。
已改为在 `on_record` 的**游戏 open list** 上录颜色拷贝（`xm_record_win.cpp` 内联，
`MGPU_FG_FRAME_CMD_OPEN` + 消费者心跳有效时），槽号 = `pick_slot() % colour_slots`；
`xm_present_streams_win.cpp` 不再碰 backbuffer。修复后 stream 场景 0 device removed / 0 codec FAILED。

**新增埋点**：
- 生产者（`xess_mfg_producer.log`）：1 Hz `[colour] stream(P): n= fail= bytes_mb= bw_mb_s= cpu_us= cpu_max_us= slots= lane=`；
  `perf_stage.csv` 新增 `P/col_cpu`（游戏 list 上录拷贝的 CPU 时间，µs）；
- 消费者（`harness_consumer.log`）：1 Hz `[colour] stream(C): cap_n= age_ms= age_max= copy_n= ok= fail= cpu_us= cpu_max_us= bytes_mb_s=`；
  `perf_stage.csv` 新增 `C/col_stream_cpu`（`copy_colour_to_tex` 记录 CPU µs）；
  GPU 侧：颜色 buffer→texture 的 `CopyTextureRegion` 落在批次 `C/conv` 段（与 convert 同段）。
- bench：`run_scenarios_win.py` 新增场景 `colour_wgc_steady_30 / colour_stream_steady_30 /
  colour_stream_steady_40 / colour_stream_auto_30`，`summarize_run` 解析上述埋点并写
  `colour_stats.txt` 到场景目录；`PURGE` 增加 `MGPU_COLOUR_PROTO/SLOTS`。

**首轮结果**（Windows bench，24s/项，dur=24 warmup=5，4K，fr_direct 100%）：

| 场景 | proto | in/out_real | strict | P/col_cpu | C/col_stream_cpu | C/conv (GPU) | bytes / bw | lat (cap/real) |
|---|---|---|---|---|---|---|---|---|
| colour_wgc_steady_30 | wgc (L6) | 28.8 / 110.8 | 100% | — | — | **218.6µs** | — | — |
| colour_stream_steady_30 | stream (L4) | 29.6 / 111.8 | 100% | **7.1µs** | **21.6µs** | **2771µs (+2.55ms)** | 33.2MB/帧, 949MB/s | 44.3/77.9ms |
| colour_stream_steady_40 | stream (L4) | 29.5 / 111.8 | 100% | 7.9µs | 18.8µs | 2810µs | 949MB/s | 58.0/91.5ms |
| colour_stream_auto_30 | stream (L4) | 29.6 / 111.9 | 100% | 7.8µs | 15.5µs | 2787µs | 949MB/s | 31.3/64.5ms |

- out/strict/无 drainfail 与 WGC 基线一致；**新增成本**：生产者 CPU ~8µs/帧（GPU 拷贝与游戏 list 同队列，
  未单独拆 GPU 段）、显示卡 GPU +**2.55ms/批**（4K 33MB 共享 buffer→本地纹理，读侧带宽 ≈13GB/s 等效）；
  总线：colour 写 949MB/s（30fps），与理论预测 995MB/s 一致；steam 40 场景因 FSR lane 实际仍落 k=4
  （in=29.5），40fps 带宽按比例外推 ≈1265MB/s。
- 延迟：`real_at_present` 在 bench 下 64–92ms（harness work=0.9×周期，与真机 72ms 同量级；
  A/B 对比 WGC 需开 marker 走同一 `[lat]` 口径）。

**延迟 A/B（2026-12-18，bench 同口径 `[lat]`，固定 k4 @30fps，4K）**：

| 场景 | proto | lat wgc_cap(mean) | lat real_at_present(mean) |
|---|---|---|---|
| `colour_wgc_marker_30`（marker+LAGMARK=0） | wgc L6 | 73.1ms | **103.0ms** |
| `colour_stream_steady_30` | stream L4 | 37.0ms | **68.4ms** |
| 差值 | — | **−36.1ms** | **−34.6ms** |

（`colour_wgc_marker_lag1_30` 场景也已加入脚本作安全基线对照；WGC 无 marker 时不产出 `[lat]`，
因此延迟对比必须用 marker 版基线。两次 stream 重跑 37–44ms / 68–78ms，波动来自 bench 调度。）

**下一步**：
1. 真机 `MGPU_COLOUR_PROTO=stream` A/B（先 `wgc` 回归，再 `stream` 看 `real_at_present` 是否 72→~30ms）；
2. 复现台可加 `colour_wgc_steady_30 + MGPU_MARKER=1/READ=1/LAGMARK=0` 做同口径延迟 A/B；
3. 菜单 `fg_enabled=0` 时颜色流停发问题仍待处理（producer 需在 FG 关闭时也拷颜色，或消费端回退 WGC）。

### 6.5.2 颜色双版本隔离重构（2026-12-19）

目标：WGC 与 stream 两套颜色实现**同接口共存、互不耦合**，不再在现有函数里到处插 `if (colour_proto)`。

**消费者侧（`include/mgpu/runtime/colour_source.h`）**：`IColourSource` 接口 + 工厂
`make_colour_source(ColourProto)`：
- `WgcColourSource`（新 `host_colour_wgc_win.cpp`）：WgcCapture init/重采纳/首帧预热/
  acquire（原 drain_game WGC 分支）/ColourBridge D3D11 update；`packet_paired()=false`；
- `StreamColourSource`（`host_colour_stream_win.cpp`）：`acquire` = `ring.acquire_next`
  取 publication + 延迟/间隔统计；`prepare` = 槽 buffer→bridge D3D12 纹理；
  `packet_paired()=true`（`packet_slot/seq/in_dt`）；
- 工厂 `host_colour_source_win.cpp`；`HostCtx` 只持有 `unique_ptr<IColourSource>` +
  `colour_proto`（日志用），删掉旧的 `colour_slot/valid/key` 字段。

**消费者流水线（`host_pipeline_win.cpp`）**：
- `stage_capture` 入口按 `colour_source->packet_paired()` 分派：**stream 走独立的
  `stage_capture_packet()`**（publication 槽=帧身份，无重复守卫/marker 配对/pub_stall；
  120ms 无 publication 走 `stream starve` 1X；FG 恢复 `stream resumed`）；WGC 原路径
  一字不改；
- `stage_prepare` 只调 `colour_source->prepare()`；窗口重采纳调
  `on_window_reacquire()`；`host_init` 的 WGC/ColourBridge 初始化与首帧预热改为
  `source->init()/warmup()`；`host_common::drain_game` 变薄转发。

**生产者侧（`xm_tx_colour_win.cpp` + `xm_tx_internal.h`）**：`colour_tx_*` 策略接口：
- `colour_tx_enabled_stream()` / `colour_tx_allow_marker()` / `colour_tx_record(ColourRecordIn)`；
- WGC = no-op（marker 允许）；stream = 游戏 open list 上 bar+CopyTextureRegion 写共享颜色槽
  （含 `P/col_cpu` 与 `[colour] stream(P)` 埋点），marker 禁止；
- `xm_record_win.cpp` 只保留“条件 + 组装参数 + 调用策略”，不再内联颜色拷贝代码；
  marker 块改用 `colour_tx_allow_marker()`。

**验证**：全量 `cmake --build build --config Release --parallel` 0 error；单测
`k_planner 115/0、transport 73/2(历史)、producer 4802/0、consumer 22/0`；
复现台回归 `colour_wgc_steady_30` 与 `colour_stream_steady_30`（20s）均 strict 100%、
out≈110、0 drainfail；stream 埋点 `P/col_cpu=7.2µs、C/conv=3.08ms、951MB/s` 正常。
`bin\` 与游戏目录已部署最新（producer 00:05 / consumer 00:04）。

**后续可选**：P1 菜单 FG off 仍发颜色（解 stream 1X）；ColourBridge 内 WGC(D3D11) 与
stream(D3D12) 两段可再拆成适配器；WGC 专属配对协议/环境变量可进一步归档。

### 6.5.3 stream 菜单/FG-off 解决方案 + 性能优化方向（2026-12-19）

**结论：菜单不需要 FG 后段任何环节**——颜色走 stream 后，FG off 时只需“一次颜色拷贝”。
实现采用 **Present 钩子 colour-only publication**（不改 FG-on 主路径，WGC 模式不变）：

- 生产者（`xm_producer_win.cpp`）：
  - `api_present_marker(queue, swapchain)` 在 stream 协议下变为**颜色 present 钩子**
    （WGC 模式仍是 marker；dxgi_hook 已调整为先 present_marker 再 api_present）；
  - FG-on：钩子看到 `g_pending.valid` 直接返回（走原 record 发布，颜色拷贝照旧）；
  - 菜单/FG-off（无 record）：在**游戏 present 队列**提交只含
    `PRESENT→COPY_SOURCE→CopyTextureRegion(bb→共享颜色槽)→PRESENT` 的迷你 list，
    写元数据 + `kFrameColourOnly` 标志 + **同队列 signal 槽 fence**，发布 colour-only
    publication（不做 MV/DP/UI 编码、不做 marker、不走 credit）；默认限速 120Hz
    （`MGPU_STREAM_COLOUR_MAX_HZ`）；无 record 时从 present 队列取设备并补一次槽初始化；
  - 埋点复用 `[colour] stream(P)` 并增加 `colour_only=N`。
- 消费端：`StreamColourSource::acquire` 读 `kFrameColourOnly`；`stage_capture_packet`
  置 `HostCtx::frame_colour_only`；`stage_prepare` / `stage_record_own` / `own_presenter`
  在 colour-only 帧跳过 MV/DP 解码与 XeFG tag，直接 1X REAL-ONLY 呈现。
- 复现台验证（`colour_stream_menu_60`，HARNESS_MENU=1 模拟无 record 只剩 Present，60fps）：
  - out_real=**60.9**、producer `colour_only=60/s`、mb/s≈**1.9GB/s**、`P/col_cpu≈109µs`；
  - 消费端 `[own] 1X present: REAL-ONLY`、`copy fail=0`、`[lat] real_at_present≈4.3ms`；
  - 无 device removed / 无 codec FAILED；`colour_stream_steady_30` FG-on 回归仍 strict 100%。
- 已知/后续优化：
  1. 显示卡 `buffer→texture` 拷贝（`C/conv` +2.5–3ms/批）可改为 convert shader 直接读
     共享颜色 buffer（ByteAddressBuffer SRV），菜单 60fps 场景可省 ~180ms/s GPU；
  2. 菜单期 `C/col_stream_cpu≈2.7ms` 是 `copy_colour_to_tex` 的 CPU fence 等待，
     改为 prep 队列 GPU 等待/直读后消失；
  3. FG-on 颜色拷贝可逐步统一到 present 钩子（去掉 record 拷贝），但需同步 bench 与验收。

### 6.5.4 stream 颜色性能优化（对齐 MV/DP 思路，2026-12-19）

把 MV/DP 已有的优化理念搬到颜色流，并对 stream 源做“输出参考”直通：

1. **输出参考直通（正确性 + 省一条全屏 pass）**：
   - stream 颜色源 = 游戏最终后缓冲（HDR10=PQ / SDR=sRGB 编码值），不再需要 WGC 的
     scRGB 线性→PQ/sRGB 数学；`StreamColourSource::init` 与 `ColourBridge::ensure_d3d12_stream`
     强制 `Mode 0` 直通（WGC 仍用 `colour_mode_force`，不受影响）；
   - **R10 直通快路径**（源格式 == sink 格式 `R10G10B10A2`，CP2077 HDR 即是）：
     `ColourBridge::ensure_direct_sink()/stream_next_sink()/stream_commit_sink()` —— 双 sink
     交替，`copy_colour_to_tex(..., end_common=true)` 直接把共享颜色 buffer 拷进 sink，
     `convert()` 本帧空操作；省掉 convert shader 与中间 33MB 流纹理（`[colour] stream direct sink`）。
     非 R10 源（SDR BGRA8）仍走 convert（Mode 0 直通）。
2. **生产者 FG-on 颜色拷贝改 staging+DMA（3D 引擎不做跨卡写）**：
   `colour_tx_record` 在 canonical(`g_copy_mode==1`) 下按 MV/DP raw 同一原则：
   游戏 open list 只把 bb 拷到本地 staging → copy 引擎 DMA 到跨卡颜色槽
   （`add_pending_copy(2,...)`，顺序由 `g_frame_fence` 保证）；其它模式回退直接拷贝。
   菜单 present 钩子仍直写（没有 api_present 的 DMA 阶段）。
3. **消费者 fence-aware acquire**：`StreamColourSource::acquire` 改用 `XmConsumer::acquire()`
   （只取槽 fence 已完成的 publication），消除 `copy_colour_to_tex` 的 CPU fence 等待；
   packet 路径补 `n_pair_seq1++` 恢复 `[pair2] strict` 可观测性。

**复现台结果（2026-12-19，14s/项，warmup4）**：

| 场景 | 指标 | 优化前 | 优化后 |
|---|---|---|---|
| stream_steady_30 | out_real / strict | 104.8 / 100% | 102.0 / 100% |
| | `C/conv`（GPU copy） | 2.68–3.08ms | 3.00ms（PCIe 读 33MB 物理成本主导） |
| | `C/col_stream_cpu`(record CPU) | 77µs | 71µs |
| | `P/col_cpu`（含 staging record） | 7µs | 26µs |
| | `[lat]` cap / real | 28.2 / 61.8ms | 18.9 / 52.9ms |
| stream_menu_60 | out_real / strict | 61.0 / 100% | 61.0 / 100% |
| | `cons copy_cpu_us`（等待） | **2743µs** | **79µs** |
| | `C/col_stream_cpu` | 2739µs | **65µs** |
| | `[lat]` cap / real | 0 / 4.7ms | 4.1 / 4.8ms |
| wgc_steady_30 | out_real / strict / conv | 105.0 / 100% / 223µs | 回归不变 |

**剩余最大开销与下一步**：`C/conv≈2.8–3.0ms` 是显示卡跨 PCIe 读 33MB 颜色（菜单 60fps
≈168ms/s ≈17% GPU）。物理上无法靠“少一次拷贝”消除（XeFG 只能 tag 本地 concrete/UNKNOWN
资源，不能直接 tag 跨卡共享纹理），下一杠杆是**颜色无损压缩**（复用 MV/DP 的 fr codec 思路，
full-frame R10 变体）：预计 ratio 1.5–1.8× ⇒ 跨卡读 −33–45%，代价渲染卡 encode ~0.4–0.8ms +
显示卡 decode ~0.3–0.6ms（需 A/B 测收益）；或对菜单 1X 颜色流按需降帧率
（`MGPU_STREAM_COLOUR_MAX_HZ`，默认 120）。

### 6.5.5 stream 颜色无损压缩（fr codec 复用，A/B 可选，2026-12-19）

复用 MV/DP/UI 的 fr_codec 体系给颜色做无损压缩（R10 full-frame）：

- **新 CSO `fr_encode10o.cso`**：`UIFMT_R10 + Encode`，**不带** `UI_ALPHA_SPARSE`
  （颜色全帧编码，不按 alpha 跳 tile；R10 每像素往返精确）；解码复用 `fr_decode10.cso`（`dec_ui`）。
  `build_fr_cso.bat`（工作目录 + `bench/`）已加该行；CSO 已放入 `bin\shaders` / 游戏目录
  `shaders\` / `bench\cso` / `bench\shaders`。
- **协议**：`kSpStream` 的 `impl=kImplFr/kImplFrDirect` = 压缩颜色，lane 新增
  `kLaneColourFr(7)`（raw 仍 `kLaneRawBuffer`）；消费者选择 `MGPU_COLOUR_IMPL=raw|fr`
  （默认 raw，向后兼容）。`plan_check`/`plan_from_env`/`plan_lane` 已支持。
- **生产端**：颜色槽大小按 `FrCodecGpu::bytes(w,h)` 分配（≈raw 最坏值）；
  `colour_tx_record`（FG-on）与 `stream_colour_present_hook`（菜单 colour-only）在 fr 模式
  改为 `fr_encode_colour_direct`：游戏 list / present 队列上 R10 full-frame fr **UAV 直写共享槽**
  （无 staging/DMA；与 UI patch 同通路），并 `fr_tilelen_tick_colour` 输出 `[fr] coded colour x MB/frame (ratio)`；
  menu 路径补装 `fr_log_hook`。raw 路径保持不变。
- **消费端**：`StreamColourSource::prepare` 检测 `lane==kLaneColourFr` →
  共享槽(COMMON→SRV) → `fr_decode_colour`（`dec_ui`，direct 读共享 buffer）→ 直接写双 sink(R10 UAV) → COMMON；
  `convert()` 跳过（与 R10 直通快路径同样零中间纹理）。
- **复现台 A/B（14s/项）**：

| 场景 | 指标 | raw | fr 压缩 |
|---|---|---|---|
| `stream_steady_30` | out_real / strict | 105.0 / 100% | 105.0 / **100%** |
| | `C/conv`（显示卡 GPU） | 2.68–3.00ms | **0.77ms** |
| | `C/col_stream_cpu` | 71µs | 299µs（含 decode 记录/描述符） |
| | `P/col_cpu` | 26µs | 312µs（encode 记录） |
| | `[fr] coded colour` | — | **0.25 MB/frame**（bench 合成画面 124.9×，**不代表真机**） |
| `stream_menu_60` | out_real / strict | 61.0 / 100% | 60.7 / **100%** |
| | `C/conv` | 2.80ms | **0.89ms** |
| | `[lat]` cap/real | 4.1 / 4.8ms | 0.3 / 2.8ms |

- **caveat**：harness 画面为近乎均匀的合成纹理，124× 压缩率不具代表性；真机 CP2077 预计
  1.3–2×（跨卡读成本随之下降约 1/3–1/2，decode 增 ~0.3–0.6ms、encode 增 ~0.4–0.8ms，需真机
  A/B 定夺是否默认开启）。当前默认 `raw`；用 `MGPU_COLOUR_IMPL=fr` 开启。`[colour] stream(P)` 的
  `bytes_mb_s` 仍是名义 raw 值（真实线上字节看 `[fr] coded colour`）。
- 已回归：`wgc_steady_30` 不受影响（WGC 走原 colour_mode_force/convert）。

### 6.5.6 菜单 1X 画面错序/撕裂修复 + 画面对比工具（2026-12-19）

**根因（1X 呈现与 worker 拷贝无排序）**
- 1X/real-only 时 `stage_record_own`（B 段）直接早退：不 Execute、不 `Signal(h.fence)`，也不
  `h.queue->Wait(h.copy_fence, copy_val_pending)`。于是 presenter 在 `h.queue` 上把
  `realTex[own_real]` 拷到后缓冲时，与 worker A 段（COPY 队列 `sink→realTex`）之间**没有任何排序**；
  `own_real = own_batch & 3` 轮转 ⇒ 可能读到 4 批前的旧 realTex 或半更新帧，菜单/1X 看起来像
  "帧前后顺序错乱 / 撕裂"（复现台新增自检计数确认：100% 批在提交瞬间 copy 尚未完成）。
- 另外发现 `colour_bridge` 双 sink 选择三元条件笔误（`sink == sinkA_ ? sinkA_ : sinkB_` 恒等）⇒
  双缓冲从未生效、永远写 sinkA_。

**修复**
1. `host_present_win.cpp::stage_record_own` 早退分支：补 `h.queue->Wait(h.copy_fence, copy_val_pending)`
   （GPU 侧等待、不阻塞 CPU）+ 自检计数 1Hz 输出
   `[own] 1X order: batches=N copy_pending_at_present=N wait_sum=..ms`（修复后 1X 每批都会等，但
   GPU 侧等待实测 ~0.005ms/批，几乎零成本；该计数用来确认"提交时 copy 未完成"这个竞态窗口）。
2. `host_present_win.cpp::stage_present`（own 模式）：real-only 成功 Present 后补 `++h.fval; Signal(h.fence); h.fval_prev_b = h.fval`
   ⇒ 下一批 A 段（COPY 队列）会等本批 presenter 的 realTex→后缓冲拷贝结束（读后写保护）。
3. `colour_bridge_win.h`：`stream_next_sink()` / `convert()`（两处）改为真正的 A↔B 交替
   （`(!dual || sink == sinkB_) ? sinkA_ : sinkB_`）。

**画面对比工具（新增，默认关）**
- `MGPU_DUMP_1X_FRAMES=<n>`：1X/real-only 时把**实际呈现用的真帧源**（realTex）读回并存 BMP；
  `MGPU_DUMP_1X_DIR=<目录>` 指定输出目录（默认当前目录），文件 `mgpu_1x_0001.bmp ...`
  （3840×2160 BGRA32 自下而上，R10G10B10A2 线性映射 8bit）。
- 实现位于 `own_presenter_win.cpp`（在 real 帧的 frame list 里追加 `CopyTextureRegion → readback`，
  Present 后等 presenter fence 再写文件），只在 dump 开启时执行。
- 复现台验证（`colour_stream_menu_60`，`MGPU_DUMP_1X_FRAMES=4`）：4 张 BMP 均 33,177,654B、
  header/尺寸正确、画面非空且相邻帧内容递增（120.2→131.3→135.5→137.5 均值），顺序正常。

**复现台回归（16s/项，修复后）**

| 场景 | out_real | strict | 关键指标 |
|---|---|---|---|
| `colour_wgc_steady_30` | 107.2 | 100% | C/conv=222.8µs（WGC 未受影响） |
| `colour_stream_steady_30` | 107.1 | 100% | lat cap/real=34.3/68.0ms、C/conv=3041µs、P/col_cpu=27µs |
| `colour_stream_menu_60`（1X） | 60.5 | 100% | `[own] 1X order: batches=60 copy_pending_at_present=60 wait_sum=0.3ms`、lat cap/real=4.3/4.9ms、colour_only=60/s、fail=0 |

- 0 device removed / 0 Execute failed；`bin\` 与游戏目录已部署最新（`mgpu_vrr_host.exe` 00:54）。
- 真机菜单（stream）待验证：预期 `[own] 1X order` 每批 copy 都已被等待、菜单画面顺序正常；
  如仍怀疑可开 `MGPU_DUMP_1X_FRAMES=8` 抓 BMP 与游戏原生画面对比。

### 6.5.7 真机 stream 首跑崩溃（白屏→device removed 0x887A0001）根因与修复（2026-12-19）

**现象**：真机启动 consumer 约 9s 后白屏崩溃；producer 日志
`record: transport disabled (slot init failed)`（其实是初始化过渡期的误报）、
`published slot=.. val=0`、`DEVICE REMOVED(per-frame) reason=0x887A0001 seq=14 slot=14 pending_copy=2`。

**根因（bpp 假设错误）**
- 复现台 harness 的 DLSS-G BACKBUFFER 流是 R10G10B10A2（4B/px），而真机 CP2077 HDR 下
  `f->stream[BACKBUFFER]` 是 **R16G16B16A16_FLOAT（fmt=10，8B/px）**（日志 `marker dbg: ... fmt=10(res=10)`）；
- `colour_tx_record` / 颜色槽布局 / 消费端 `copy_colour_to_tex` 全都按 **4B/px** 算 RowPitch 与字节数：
  RowPitch=w*4 < w*8 ⇒ `CopyTextureRegion` 行距不足/越界 ⇒ 设备移除 `0x887A0001`（DXGI_ERROR_INVALID_CALL）；
- 另有两个隐患：`colour_tx_record` 没有 `g_psess_engage` 门（Standalone 也录拷贝，而 meta-only 的
  submit 分支不清 pending ⇒ 拷贝名单泄漏）；`g_raw[2]` 单格 staging 被游戏队列写/DMA 读跨队列复用（撕裂）。

**修复**
- `xm_tx_colour_win.cpp`：按真实格式取 bpp（4/8；未知格式跳过并打日志）；pitch=`align256(w*bpp)`、
  bytes=pitch*h；校验颜色槽容量（不足则跳过并打日志）；fr 模式要求 4B/px 源（FP16 跳过）；
  staging 3 格轮转（`ensure_raw_stage(2 + slot%3)`）。
- `xm_tx_stage_win.cpp`：raw staging 池扩到 5 格（col 占 2/3/4）。
- `xm_tx_layout_win.cpp`：颜色槽按 **8B/px 上限**预留（4K 每槽 ≈66.4MB，3 槽 ≈199MB）。
- `xm_record_win.cpp`：颜色拷贝加 `&& g_psess_engage` 门；`xm_present_streams_win.cpp` meta-only 分支
  `stage::clear_pending()`。
- 消费端：`copy_colour_to_tex` 按格式 bpp 算 RowPitch；`StreamColourSource::prepare` 按源格式选
  convert 模式：**FP16(scRGB 线性) → Mode 1(HDR10 PQ)/2(SDR sRGB)**（与 WGC 同口径）、编码类 → Mode 0；
  `colour_bridge::ensure_d3d12_stream` 不再硬编码 Mode 0。
- `xm_producer_win.cpp` 菜单 Present 钩子（colour-only）同样按 `bd.Format` 取 bpp + 槽容量检查。

**复现台回归（12s/项，R10 4B/px harness）**：`colour_stream_steady_30` out=102/strict=100%/lat real=58ms、
`colour_stream_menu_60` out=61/strict=100%/lat real=4.8ms、fail=0（无回归）；已构建/部署，待真机复测。
真机预期日志：`[colour] stream source fmt=10 -> convert mode=1`、`[colour] stream(P) bytes_mb≈66.4/帧`、
`[rx] streams colour(p2 ...)`。

### 6.5.8 真机 stream 第二次（颜色偏蓝 + 性能）分析与修复（2026-12-19）

真机 STREAM_20261219_011123（62s，`onex=4 fg_on=4` 菜单进出正常、fail=0、strict 100%、无 device removed）。

**1. FG-on 画面偏蓝（与 lock_frame 从生产端 dump 一致）**
- 根因：`f->stream[BACKBUFFER]`（DLSS-G 的颜色输入）是**色彩后处理前**的场景线性缓冲（FP16 scRGB），
  并非最终画面；游戏是 `backbuffer → DLSS-G 插帧 → 输出帧 → 颜色后处理 → 显示`。
  1X/菜单画面正常，因为菜单走的是 Present 钩子 → 拷的是 swapchain 后缓冲（最终画面）。
- 修复（`xm_producer_win.cpp` + `xm_record_win.cpp`）：
  - `colour_tx_record` 的 record 时点颜色拷贝**移除**（record 块删除）；
  - `stream_colour_present_hook` FG-on 也做颜色拷贝：从 swapchain 后缓冲写同号槽（`g_pcol_slot/seq`），
    只拷、不发布；`api_present` 用该槽发布（同队列：钩子 list 先于 `game_q->Signal(g_frame_fence)`，
    ⇒ 颜色落地早于 MV/DP DMA/槽 fence）；格式/尺寸写 `streams[3]`（消费端按 swapchain 格式选 convert mode）。
  - 效果：颜色源与 1X 统一为“最终画面”（必然与系统/游戏色彩一致），且每帧只拷一次。

**2. 性能（RTSS 观察到双卡消耗更高、难稳 120）日志数据**
- producer `[colour] stream(P)`：真机 FG-on 段出现 `n=60/s、bytes_mb=3800/s`（≈3.8 GB/s）——
  CP2077 每帧有**两次** record（两套 backbuffer），旧代码两处都拷了 66 MB FP16 → 双倍 PCIe/显存开销；
  本次移除 record 时点拷贝后每帧只剩 present 一次（30fps ⇒ ~1.9 GB/s）。
- consumer：`prep conv≈7–10ms/批`（`C/conv`），其中 ~2–3ms 是 66MB 共享 buffer→FP16 纹理拷贝
  + ~4–5ms 是 FP16→PQ→R10 convert pass；`exec≈30–40ms`、`out≈99/s`（k=4 时批周期 32–36ms），
  `[lat] wgc_cap=50.4 / real_at_present=69.5ms`。
- 结论：stream 的颜色链路（FP16 2× 字节 + 两段 GPU pass）让显示卡在 FG 批次里更紧 ⇒ 120 更难稳。
  后续可选优化（未做）：① 单 pass convert：compute 直接读共享颜色 buffer（half4 按 ByteAddress/uint2），
  省掉 66MB buffer→纹理拷贝与中间纹理读写（预计 conv 7–10ms → ~3–4ms）；② 菜单 1X 默认限速 60Hz
  （`MGPU_STREAM_COLOUR_MAX_HZ=60`，FP16 下 3.8GB/s → 1.9GB/s）；③ 若游戏支持，最终画面优先走 4B/px。

**复现台回归**：`colour_stream_steady_30`（harness present 钩子路径，`colour_only=0`）out=102、
strict=100%、fail=0、lat real=44.9ms；`colour_stream_menu_60` 同前（60/100%）。已构建并部署（01:18）。

### 6.5.9 stream 颜色默认 fr 压缩（2026-12-19）

- 真机第 3 次（STREAM_20261219_012255）：颜色源 = swapchain 后缓冲 **R10G10B10A2（4B/px）**，
  走 direct-sink（无 convert）；`[colour] stream(P) bytes≈840–934MB/s`（30fps×~31MB）不再是 3.8GB/s；
  `out≈119–120、strict 100%、fail=0`；但仍有 `prep conv 4.7–7.3ms`（33MB 跨卡读+拷）与 FG 移动残影
  （颜色在 Present 取、MV/DP 在 Evaluate/拷贝队列，二者到达/帧对齐可能不一致）。
- **改动**：`xm_transport.h` — stream 颜色默认 impl = **kImplFrDirect**（R10 full-frame fr 直写/直读，
  与 MV/DP 同一套优化）；`impl_from_name` 支持 `raw` 回退；`run_ab_2077.py` 新增 `STREAM_RAW`
  （`MGPU_COLOUR_IMPL=raw`）对照配置；`STREAM` 默认即 fr。
- **复现台回归（fr 默认）**：`colour_stream_steady_30` plan `colour(p5 i2 ... L7)`、
  `[fr] coded colour` 输出、`C/conv 5.3→1.4ms`、strict 100%；`colour_stream_menu_60`
  out=60.8/strict 100%/lat real=3.0ms。已构建并部署（01:31）。
- **待做（下一轮）**：按“整体打包”方向把颜色+MV+DP 合成一个包（单次提交/单次 DMA/单 fence 或同一 slot
  连续区域），消除任何到达偏差 → 期望消除 FG 残影；fr 压缩后三流字节量同量级（真机 ratio 待看
  `[fr] coded colour`）。

### 6.5.10 FramePacket 整体打包（单提交/单 fence）（2026-12-19）

**定位**：独立的“帧打包层”，不是新传输协议；与各流协议正交（WGC 颜色不在包里，仍走 pair v1/v2）。

- `xm_tx_internal.h` 新增打包层 API：`packet_mode_enabled()` /
  `packet_take_colour_list()` / `packet_release_colour(q)`；
  条件：`colour=stream + fr`、`MV/DP impl=fr_direct`、`UI 为空或 fr_direct`。
- 生产者 `xm_producer_win.cpp`：
  - present 钩子（FG-on + 打包模式 + `copy_mode==1`）：颜色 fr 命令列表**只录制、不单独提交**，
    挂起到 `g_pkt_pending`（`g_pkt_pmr_s` 记录 pmr 环槽）；
  - `xm_present_streams_win.cpp`（copy_mode==1）：`submit_streams` 录制完 MV/DP/UI 的 fr 列表后，
    取挂起的颜色列表，**同一队列（游戏 present 队列）一次 `ExecuteCommandLists({col, mvdp})`** 提交，
    随后 `packet_release_colour` 推进 pmr fence，`g_copy_done`/`slot fence` 都在该队列上 signal
    （`sig_q = game_q`）；此路径无 pending copy，DMA 块跳过（`!pkt_done`）。
  - `copy_mode!=1`（含 bench 的 CMD_OPEN 路径）不启用挂起，保持原行为。
- 效果：颜色 + MV/DP(+UI) 属于**同一次提交、同一条队列、同一个 slot fence** → 不存在“先后到达”；
  消费端本来就是等 slot fence 后一起解码/呈现，无需改动。
- 复现台回归（fr 默认、mode 2 回退路径）：`colour_stream_steady_30` strict 100%、fail=0、
  `[fr] coded colour` 输出。已构建并部署（01:39）。
- 真机（`copy_mode==1`）待统一验证：日志应无 `present: copy mode 0`、有
  `[colour] stream(P) ... colour_only=0`、`[fr] coded colour X MB/frame (raw 31.64, Nx)`、
  strict 100%、FG 移动残影是否消失；若仍有残影则为“颜色(Present 帧) vs MV/DP(Evaluate 帧)”的
  帧对齐问题（下一步在 packet 里加 frame_id 一致性断言/延迟对齐）。

### 6.5.11 离线解码工具 + dump 截断修复 + 复现台逐帧 MV/Depth（2026-12-19）

**背景**：v16 真机数据集（`D:\mgpu_dataset\20261219_r10_v16`，150 帧 30Hz、keys 全等）
是**未解码的 fr 码流整槽**，不能直接做逐帧对比 / 复现台注入，需要离线解码成 RAW。

- **新工具 `tools/fr_decode_dataset_win.cpp`（目标 `fr_decode_dataset`，发到 `bin\`）**：
  - CLI：`--in <数据集> --out <输出目录> [--only colour,mv,depth] [--from A] [--to B] [--max N]`
    `[--mv-w/--mv-h/--dp-w/--dp-h] [--adapter N]`（默认自动选显存最大的硬件适配器）。
  - 走**出货同一份** `fr_codec_bridge_win.h`：`fr_decode_colour`（R10 `fr_decode10.cso`）/
    `fr_decode`（MV `fr_decode.cso`、depth `fr_decode32.cso`）；调用前用 `_putenv("MGPU_FR_CODEC=1")`
    强制全开（MSVC `getenv` 不认 `SetEnvironmentVariable`，且 exe 旁 `fr_codec.cfg` 可能是 `d`）。
  - 逐帧：upload 槽字节 → fr 解码 → readback → 写 `fNNNNNN_{colour,mv,depth}.raw`
    （16B 头 `{w,h,fmt,pitch}`：colour R10=A2_UNORM(24)、MV R16G16_FLOAT(34)、depth R32_FLOAT(41)，
    行距 align256(w*4)=15360）；复制原 meta；汇总 `decode_meta.txt`（每帧 hash/keys + summary）。
  - `CopyTextureRegion` 参数必须 dst=buffer placed footprint、src=纹理 subresource（写反 `Close()` 返回 E_INVALIDARG）；
    `MGPU_DEC_DEBUG=1` 可开 D3D12 调试层 + InfoQueue 打印。
  - **验证（v16）**：`D:\mgpu_dataset\20261219_r10_v16_raw` 150 帧 × 3 流全部 ok、fail=0（14GB）。
    抽帧合成 PNG 检查：colour 是正常 2077 画面；MV 只在移动 NPC 上有值（其余近零，因镜头基本静止）；
    depth 是完整深度图。**MV 语义实测**（用 colour 帧间配准）：`dx_px = mv.x * W, dy_px = mv.y * H`，
    且 `colour_N(x) ≈ colour_{N-1}(x + mv_N*(W,H))`（warp 残差 18.8 vs 同位置 121.0）——
    即 MV 为「当前帧→上一帧」、归一化 1=整幅宽高，与真机 `sl::Constants.mv_scale=(W,H)` 一致。
- **修 `host_dataset_dump_win.cpp` 颜色截断**：v16 的 colour 文件只有 `pitch*h`（33,177,600B），
  而 fr 槽真实大小 33,488,896B（`tiles*258*4` 对齐 64K）⇒ **尾部 ~251 个 tile（底部 16 行 + 右下角）
  丢失**（离线解码时尾部补零，`pad_colour=150`）。现改为按槽真实宽度 `col->GetDesc().Width`
  整槽 dump；meta 增加 `codec fr|raw` / `slot_bytes`（`cdump_note_colour_fr()`）；
  颜色行距按源格式 bpp 算（HDR FP16=8B/px）。下次真机采集即为完整槽。
- **复现台 `fm_fakefg_win.cpp` 逐帧 MV/Depth**：`MGPU_HARNESS_DATASET_COLOUR=1` 时同帧号加载
  `fNNN[N]_mv.raw` / `_depth.raw`（RAW 数据集，4B/px），每帧与 colour 一起上传
  （COMMON↔COPY_DEST，stream 状态统一按 COMMON 声明；init 的 f00 上传后也回 COMMON）；
  真实数据集 MV 时 `mv_scale_x/y = rw/rh`（与真机一致）。
  注意：`prod_base.bat`/`cons_base.bat` 必须 CRLF（LF 会让 cmd 逐行解析错乱）；
  加载 64×3 帧约 6.3GB，场景启动 warmup 需 ≥ 40s。
  `MGPU_HARNESS_DATA=D:\mgpu_dataset\20261219_r10_v16_raw` 跑 `colour_stream_ds_cm1`（warmup 45s）：
  `dataset mv/depth: mv=64 dp=64 frames`、`dataset colour: frames=64`；
  `[fr] coded colour 22.76 MB/frame (1.39x)`（此前数据集未真正加载时只有 0.25MB/125x）、
  `mv 19.57 (1.62x)`、`depth 9.45–10.46 (3.0–3.4x)`；strict 100%、fail=0、out≈100.8、exit=0；
  消费端 `consts->lib mvscale=(3840,2160)`。

### 6.5.12 复现台：删除合成红色 UI 块 + 全 150 帧循环（视觉判断）（2026-12-19）

- `fm_fakefg_win.cpp`：**删除合成 HUDless / 红色 UI 块**（`MGPU_HARNESS_HUDLESS` 只打印一行提示，
  不再往 backbuffer 贴 1200×800 红色块、不再伪造 HUDless 流）——数据集 colour 本身来自 Present
  后缓冲、已含 HUD，无需自造画面；后续缺什么直接真机采集。
- 数据集加载不再限制 64 帧（上限 512），并支持 `f%06d`/`f%03d`/`f%02d` 三种命名；
  colour/MV/depth 同帧号整体循环（`f % frames`）。v16_raw：150 帧 × 3 流约 15GB RAM，
  单次加载 < 20s（机器 64GB）。
- `run_scenarios_win.py` 新增场景 `colour_ds_v16_loop`（stream+fr+FramePacket、k=4@30Hz、
  `MGPU_HARNESS_DATA=D:\mgpu_dataset\20261219_r10_v16_raw`）；`MGPU_HARNESS_DATA` 加入 PURGE 防串场。
- 用法：`python run_scenarios_win.py --only colour_ds_v16_loop --duration 90 --warmup 30`
  （加载 ~15–20s，warmup 30s 足够；consumer 窗口在屏幕右侧 (1980,0) 1800×1000）。
- 一键入口 `E:\mgpu_trackb_test\run_v16_visual.bat [秒数]`（默认 300s）：跑完/出错都会停住等按键；
  `run_scenarios_win.py` 新增**实时进度**（warmup 每 5s / running 每 10s 打印，含 prod/cons 存活状态）
  + `Ctrl+C` 优雅停止（kill producer/consumer 并输出 summary），避免“长时间无输出像卡死”。

### 6.5.13 残影审计：帧元数据采集/重放 + 兜底投影深度方向（2026-12-19）

**视觉反馈**：复现台循环 v16 数据时仍有边缘伪影/残影。审计结论：

- **生产端统一性（stream 协议）**：`on_record`(Evaluate) 填 `g_meta`（camera/view_to_clip/
  jitter/mv_scale/near-far-vfov/flags）+ 编 MV/DP；`stream_colour_present_hook`(Present) 把
  最终后缓冲写进**同一 g_seq/slot** 的颜色槽；`submit_streams`（FramePacket）一次提交颜色+MV/DP(+UI)
  同一队列/同一 fence，`publish_frame` 先写 `frames[slot]=g_meta` 再 Signal。v16 150/150 keys 全等。
  → 颜色/MV/DP/元数据是**同一发布单元**；颜色(Present 后处理最终帧)与 MV/DP(Evaluate 场景)同 seq。
- **v16 采集缺口**：dataset dump 只存了 colour/mv/depth 槽字节 + keys，**没存相机/投影/抖动等元数据**。
  真机当时其实有完整数据（fakerFG.log：`sl: constants cam fov=0.8902 aspect=1.7778 near=0.02
  far=16777.2 inv=1 derived=1 ok=1 jit=0.401/-0.314 | mv dilated=0 jittered=0 camMotion=1`、
  `camera view basis=1`；producer：`record: mv_scale=(3840,2160)`、`camera: filled from sl block`）。
  → 复现台重放时元数据缺失，走 own_presenter 兜底（identity view / fov60° / near0.1 / far10000 /
  jitter0 / 非反向 Z），与真实相机(51°/0.02/16777/invZ/jitter±0.5)不一致。
- **stream vs WGC 元数据处理**：两者走同一 `host_present_win.cpp` 的 kconsts 代码
  （`ring.camera(sl.mv_slot)` + `frame_meta(sl.mv_slot)` 覆盖 mv_scale/jitter）。stream 的
  `stage_capture_packet` 用 packet slot（= 颜色/MV/DP 同槽，元数据必同帧）；WGC 的 `mv_slot`
  由配对协议决定（marker/时间戳，degrade 时 fallback last slot ⇒ 元数据可能旧 1 帧）。stream 更准。
- **修 1（真 bug，兜底投影）**：`own_presenter_win.cpp` 兜底 projD 恒为非反向 Z，而 XeFG init
  `INVERTED_DEPTH=1`（MGPU_OWN_DEPTH_INV=1）⇒ 深度反投影整片错、边缘伪影。现按 `p->initFlags&1`
  选反向 Z 公式（near→1, far→0）。测试数据本身就是 reversed-Z（近处 depth 大）。
- **修 2（采集补全）**：`dataset_dump` 新增 `cdump_note_meta()`：`host_colour_stream` 在 acquire 时把
  `XmFrameShared` 快照存下、prepare 时交给 dump → `fNNNNNN_frame.bin`（400B 原样结构）。
  `fr_decode_dataset` 解码时同步复制 `_frame.bin`。`run_ab_2077.py STREAM1X_DUMP` 输出目录改为 v17。
- **修 3（复现台重放）**：`fm_fakefg_win.cpp` 加载同帧号 `frame.bin` → 填 `MgpuFgFrame`：
  `flags`（xm→MGPU 位映射：DEPTH_INVERTED/MV_JITTERED/HI_RES_MV/HAS_CAMERA/HAS_MATRIX/RESET/
  MV_INVERT_X/Y）、`view_to_clip`/`clip_to_prev_clip`/`prev_clip_to_clip`、`camera_near/far/fov_y`、
  camera basis、`jitter_x/y`、`mv_scale_x/y`、`mv_invalid_value`；无 frame.bin 时保持旧行为。
  `run_scenarios_win.py` 的 `DS_V16_RAW` 支持 `MGPU_V16_DATA` 覆盖方便 A/B。
- **验证**：用 1 帧带 `frame.bin` 的合成元数据跑 `colour_ds_v16_loop` →
  `[harness] dataset frame meta: 1/1 frames`；consumer `[diag3] consts: mv_scale=(3840,2160)
  jitter=(0.3100,-0.2200) view0=1.000 proj0=1.179 proj5=2.096`（即真实相机/投影/抖动已贯穿到 XeFG）。
- **下一步**：真机重新采集（`run_ab_2077.py --run STREAM1X_DUMP` → `D:\mgpu_dataset\20261219_r10_v17`，
  含完整 colour 槽 + frame.bin）→ `fr_decode_dataset --in ...v17 --out ...v17_raw` →
  `run_v16_visual.bat`（`MGPU_V16_DATA` 或直接改脚本指向 v17_raw）做视觉对比，验证残影是否来自元数据。
- **v17 采集已完成（2026-12-19 05:2x，真机）**：
  - 采集前修了 dump drain 吞吐：`host_dataset_dump_win.cpp` MV/DP 两个 34MB 拷贝改**并行线程** +
    非零初始化缓冲（`unique_ptr<uint8_t[]>`）+ `kPool 16→32` + `ram.reserve(max_frames)`。
    （首轮 v17 因 drain 44ms>33ms 追不上：60→150 帧间 drops=48、49 个 seq 缺口 → 已删；修后重采 drops=0。）
  - v17 结果：150 帧 seq 456..606（仅 1 处 gap 457→459）、keys 150/150 `mv=dp=pres=seq`、
    colour 文件 33,488,912B（=16+整槽 33,488,896，**截断已修**）、`frame.bin` 150 个（400B）、
    flags 全 `0x33`=DEPTH_INVERTED|MV_ACTIVE|HAS_CAMERA|HAS_MATRIX、mv_scale=(3840,2160)、
    near/far/vfov=(0.02,16777.2,0.8902)、jitter 逐帧不同（±0.5，150 个唯一值）、view_to_clip 有值。
  - 离线解码 → `D:\mgpu_dataset\20261219_r10_v17_raw`：150×3 全 ok、fail=0、**pad_colour=0**（完整槽）。
  - `run_scenarios_win.py` 的视觉判断数据集默认改指 `20261219_r10_v17_raw`（`MGPU_V16_DATA` 可覆盖）。
  - 复现台视觉判断需先关游戏（scenario runner 拒绝在 Cyberpunk2077.exe 运行时跑 bench）。

### 6.5.14 残影根因：stream 颜色短环（3 槽）与 16 槽发布环共址 → 颜色/MV 错帧（2026-12-19）

**现象**：用 v17_raw（真元数据）在复现台循环时仍有边缘伪影/残影；用户要求确认复现台是否用完所有帧、
以及严格对比 WGC/stream 的颜色与其他数据匹配。

- **复现台帧利用**：加载并循环全部帧（v17_raw 150 帧 / v17c_raw 134 帧，colour/mv/depth/meta 都按同下标
  `f % N`）；循环回绕处（150 帧=5s）有 1 次时间跳跃，但那是瞬态，不是持续残影。
- **数据审计（关键发现）**：v17_raw 的 colour 有 **16 帧与别的帧字节级相同**（MV/depth/meta 均不同）：
  重复组 `[474,477] [475,478] [476,479] [480,483] [481,484] [487,490] [488,491] [489,492]
  [503,506] [504,507] [515,518] [516,519] [517,520]` + 相邻 `[463,464] [495,496] [511,512]`；
  全部满足 **slot%3 碰撞**（474%16=10→buf1，477%16=13→buf1；相邻三组恰是 slot15→0 都%3=0）。
- **根因**：stream 颜色槽数默认 **3**（`MGPU_COLOUR_SLOTS=3`），而发布环是 **16 槽**；生产端写
  `g_slot[slot % 3].col`、消费端读 `col_[slot % 3]` ⇒ 相隔 3~5 个发布槽共用同一物理颜色缓冲。
  该缓冲只由“发布槽自己的 fence”保护（CPU 侧等 `fwd_[slot]` 完成后才记录消费端 prep GPU 拷贝），
  但消费端滞后（v17 采集日志开头 `age_ms=435/369/112ms`，即滞后 4~15 帧）或 GPU 拷贝异步执行时，
  生产端已把后续帧写进同一缓冲 ⇒ 消费端把**别的帧的颜色**配给当前 MV/DP/元数据（残影/边缘伪影）。
  WGC 颜色从窗口抓取、不经过这套共享颜色环 ⇒ 没有该问题（解释了 WGC 同 MV 无残影）。
- **修复**：`xm_transport.h` 颜色槽默认 3→**16**（`MGPU_COLOUR_SLOTS` 允许 2..16 但 `<16` 强制回 16）；
  `xm_layout.h` / `stream_plan.h` / `xm_tx_layout_win.cpp` 默认值同步改 16；`run_scenarios_win.py`、
  `run_ab_2077.py` 里的 `MGPU_COLOUR_SLOTS` 全部改 16。共享映射多 ~13×33.5MB=436MB（总 ~1.63GB）。
  旧版 producer DLL 无需重部署（槽数由消费端 plan `sl16` 驱动）。
- **验证**：新 consumer 跑 bench：`colour(p5 ... sl16 ...)`、`[rx] streams ... colour(... sl16 L7)`、
  `prod: ... slots=16`、`dataset frame meta 134/134`、strict 100%、fail=0。
- **临时干净数据集**：`20261219_r10_v17c_raw` = v17_raw 剔除 16 个颜色被覆盖的帧（硬链接，134 帧），
  供立即视觉判断；最终干净 150 帧需用新 consumer 重采（`run_ab_2077.py STREAM1X_DUMP` → 已改指
  `20261219_r10_v18`；需游戏启动）。
- **对照场景**：`run_scenarios_win.py` 新增 `colour_wgc_ds_loop`（同数据集走 WGC 颜色 + 相同
  MV/depth/元数据）用于严格 WGC vs stream 对比。
- **v18 重采（消费端、修好的 sl16 consumer，2026-12-19 05:5x 真机）**：
  - `run_ab_2077.py --run STREAM1X_DUMP --seconds 15`（plan `colour(p5 i2 ... sl16 ...)`）→
    `D:\mgpu_dataset\20261219_r10_v18`：**150 帧 seq 19..168 连续 0 缺口**、drops=0、
    colour/mv/depth **各 150 个唯一**（**0 个颜色重复**，sl16 修复确认）、keys 150/150 全等、
    colour 33,488,912B（整槽）、`frame.bin` 150×400B（flags 0x33、mv_scale=(3840,2160)、
    jitter 150 唯一、near/far/vfov=(0.02,16777.2,0.8902)）。
  - 离线解码 → `D:\mgpu_dataset\20261219_r10_v18_raw`：150×3 全 ok、fail=0、pad_colour=0、
    frame.bin 150；抽帧配准 `seq79`: N-1 s=+1 warp=21.0 vs same=67.3（colour↔MV 语义正确对齐）。
  - `run_scenarios_win.py` 视觉判断数据集默认改指 `20261219_r10_v18_raw`；v17c 临时集作废。

### 6.5.15 同槽发布确认 + 数据对齐校验 + A/B 开关（2026-12-19）

**用户反馈**：v18（sl16）视觉仍有边缘伪影；怀疑颜色/MV 仍有错配。核查结论：

- **stream FG-on 发布单元已是“同槽/同 fence/同提交”**（代码路径）：
  1. Present 钩子 `stream_colour_present_hook`：`slot = pick_slot(g_c, g_seq)`，把颜色写进
     `g_slot[slot].col`，记 `g_pcol_slot/g_pcol_seq/g_pcol_valid`（颜色 list 挂起）；
  2. `api_present`：`slot = g_pcol_slot`（要求 `g_pcol_seq == g_seq`），`submit_streams` 以
     `sc.slot = slot` 把 MV/DP 也编进 `g_slot[slot].mv/dp`（`io.slot = slot`）；
     FramePacket：`ExecuteCommandLists({colour_list, mvdp_list})` 同一队列一次提交 →
     `publish_frame(slot)` 写 `frames[slot] = g_meta` 再 `Signal(g_slot[slot].fence)`；
  3. 消费端 `stage_capture_packet` 把 `mv_slot = packet slot`，`prepare/dump` 读
     `colour_slot(slot)` / `slot_mv(slot)` / `slot_depth(slot)` / `frame_meta(slot)` 同一槽号。
- **v18_raw 数据对齐校验（全帧）**：colour/mv/depth 各 150 唯一、keys 150/150 相等；用 MV 做帧间配准
  （`I_N(x) ≈ I_{N-1}(x + mv_N*W/H)`）抽样 100 对连续帧：**0 对异常、100/100 命中（<0.6×same），
  中位 warp/same = 0.16** ⇒ 数据本身颜色↔MV 已对齐，不再是残影来源。
- **加固（生产者）**：`api_present` 增加硬门 —— FG-on + stream 颜色时，若本帧 present 钩子**没有**
  成功写颜色（`g_pcol_valid && g_pcol_seq == g_seq` 不成立），**整帧不发布**（否则会拿 16 帧前
  旧颜色配新 MV/DP）；已编译并部署 `xess_mfg_producer.dll`（05:56，游戏目录）。
- **A/B 开关（消费端，默认无操作）**：`host_present_win.cpp::host_consts_apply_env`：
  `MGPU_XEFG_TRANSPOSE=1`（view/proj 转置）、`MGPU_JITTER_SIGN_X/Y=±1`、`MGPU_JITTER_SCALE=<f>`
  （0=关 jitter）、`MGPU_MV_SIGN_X/Y=±1`（乘到 mv_scale）。用于下一步定位剩余伪影。
- **WGC 对照场景已验证**：`colour_wgc_ds_loop`（同 v18_raw 数据集、`MGPU_COLOUR_PROTO=wgc`）跑通：
  plan `colour(p4 i0 w0 h0 pc0 sl0 f0 L6)`、in=30 / out=120、strict 100%、无 fatal
  （注：WGC 模式 `wgc marker decode ok=0/fail=300` 仍存在，但 pairing 走 timestamp 分支达成 strict）。

### 6.5.16 性能分析与优化（2026-12-19，复现台 v18_raw 150 帧）

**测试口径**：`run_scenarios_win.py`，`colour_ds_*` 系列（v18_raw 150 帧循环，4K，k=4@30Hz，
`MGPU_PF_THREAD=0`，`HARNESS_WORK_FRAC=0.9` → 实际输入 ~29.2–29.7fps），每项 30–40s；
GPU 分阶段取自 `perf_stage.csv`（P=渲染卡 NVIDIA 3080Ti，C=显示卡 AMD 6750 GRE）。

**基线（stream + fr_direct 颜色 + 100% MV/DP）**：
- 显示卡（瓶颈）：`C/pres_exec`(XeFG Execute 3 帧) **24.5–29.4ms**、`C/conv`（颜色准备）
  **7.3ms**（fr 从跨卡共享槽散读 26MB+解码）、其余可忽略；合计≈32–36ms vs 33.3ms/批预算 → 掉格。
- 渲染卡：`P/enc_mv` ~1.9ms + `P/enc_dp` ~1.2ms（4K fr 编码 GPU）+ 颜色 fr 编码（CPU record ~0.1ms）。
- 输出：`out_real_mean 113.4`（med 116.8）；PCIe 颜色 917MB/s（fr）/ 949MB/s（raw）。

**A/B 结论**（同机连跑，存在 ±2–4ms 噪声；看趋势）：
| 方案 | 颜色 `C/conv` | `C/pres_exec` | `P/enc_mv+dp` | `out_real` |
|---|---|---|---|---|
| stream + fr_direct 100% | **7.29ms** | 24.5ms | 1.85+1.19ms | 113.4 (med 116.8) |
| stream + **raw** 100% | **3.32ms** | 24.7ms | —（拷贝引擎） | 115.2 (**med 120**) |
| stream + WGC 颜色 100% | 0.26ms | 26.4ms | 1.96+1.54ms | 109.8 |
| MV/DP 66%（修 dims 后） | 2.58ms | 25.1ms | 0.76+0.73ms | 112.6 |
| MV/DP 33%（修 dims 后） | 3.54ms | 25.9ms | **0.31+0.24ms** | 112.4 |

- **优化 1（已应用）颜色 stream 默认改回 raw**（`xm_transport.h`：`kImplLegacy`；`MGPU_COLOUR_IMPL=fr_direct|fr`
  可切回压缩做 A/B）：fr 只省 ~7MB/帧 PCIe（26 vs 33MB，216MB/s@30fps，可忽略），但消费端从跨卡
  共享槽散读解码比 raw 顺序拷贝慢 **~4ms/批**，且渲染卡还要多做一次颜色 fr 编码。实测 `C/conv`
  7.3→2.8ms、`out_real` 中位 120；已重编并部署 producer DLL（06:18）。
- **修 2（MV/DP 降档正确性/性能）**：`stage_record_own` 之前把 MV/DP 纹理尺寸硬写成输出 W×H
  （MV_SCALE_PCT<100 时把 1267×712 的 MV 当 4K 传给 XeFG ⇒ 降档失效/越界风险）。现按实际资源 desc
  传尺寸；`host_present_win` 把 `mv_scale` 归一到输出版（×W/render_w，用 `fm.render_w`）；
  `own_presenter` 去掉多余的 `W/mw` 再乘。修后 MV/DP 33%：渲染卡 fr 编码 GPU 2.0+1.6ms→0.3+0.24ms
  （~7×），PCIe MV/DP 字节大幅下降；但显示卡 XeFG Execute 不随 MV 分辨率明显下降（4K UNet 输出侧
  占主导，25→25.9ms），所以是否降档按画质/渲染卡余量决定。
- **瓶颈结论**：显示卡 XeFG Execute（4K、3 张插值）~25ms/批是硬下限；颜色 raw 后消费端总 GPU
  ≈28–29ms < 33.3ms，稳态可 120（`out_decl` 受复现台 `WORK_FRAC=0.9` 输入 ~29.4fps 限制在 ~117）。
  进一步可选（未做）：省掉 sink→realTex 33MB 拷贝（解码/拷贝直写 realTex 环）、测量 prefetch
  MV/DP 解码占比、减少 harness work 垫片以测满 30fps 输入上限。

### 6.5.17 WGC 真实代价量化与现有机制问题（2026-12-19）

**目的**：确认 WGC 颜色是否真的“借到 OS 跨卡上屏的东风”（渲染卡零额外颜色流量），并量化其显示卡/延迟/CPU 代价。

**测量口径**：复现台 `run_scenarios_win.py` 合成 harness（4K、HARNESS_HZ=30、k=4、BASE_ENV），
同步 `nvidia-smi dmon -s putc -d 1` 采 NVIDIA 侧 PCIe/利用率；取稳态样本中位（去掉起停）。
`stream_fr_steady_30` 合成画面 fr 压缩 128×（0.25MB/frame）作为“consumer 已连接、颜色流量≈0”
的 MV/DP/UI 基线。注意：15s 短跑的 10s perf 窗口含启动过渡（out_real≈101.8），28s 跑第二个
10s 窗口才到 120.0，比较吞吐需用 ≥28s；dmon txpci 是含协议/采样开销的相对量。

**NVIDIA 侧（渲染卡）**：

| 场景（15s，稳态中位） | txpci MB/s | rx MB/s | SM % | 说明 |
|---|---|---|---|---|
| producer-only 预热（未连 consumer） | 1778 | 2 | 8 | harness 展示 + producer 空转 |
| `colour_wgc_steady_30` | **2944** | 2 | 17 | WGC 颜色（无 marker，LAGMARK=0） |
| `colour_wgc_marker_30` | **2945** | 3 | 15 | WGC + marker，marker ok=300/0 |
| `colour_wgc_marker_lag1_30` | **2943** | 3 | 17 | WGC + marker + LAGMARK=1 |
| `colour_stream_fr_steady_30`（近零颜色基线） | **3003** | 2 | 15 | MV/DP/UI 发布开销 |
| `colour_stream_steady_30`（raw 33MB/帧） | **4722** | 2 | 22.5 | +~1.72GB/s TX，SM +~7% |

→ **WGC 颜色在 NVIDIA 侧没有可测的额外 PCIe 流量**：2944 ≈ fr 基线 3003（差异在采样噪声内），
而 stream raw 多 ~1.7GB/s TX、SM +7%（P/enc_mv+dp 也由 ~1.1+1.0ms 升到 ~1.6+1.3ms）。
WGC 确实把颜色搬运留在了 OS/DWM/显示卡侧，渲染卡只付 MV/DP/UI 发布与 harness 显示成本。

**显示卡/消费者侧（WGC 颜色源，4K FP16 = 66.4MB/帧）**：

- 每帧数据量是 game 后缓冲 R10（33MB）的 2×：DWM→WGC 帧池交付 66MB（在 OS 计时外）+
  `WgcCapture::emit` 环拷贝 66MB（默认 `MGPU_WGC_NOCOPY` 未开）+ `ColourBridge::update`
  共享纹理拷贝 66MB；@30fps 仅本地显存搬运约 **6GB/s**，另有 keyed-mutex/flush。
- `[colour] update` CPU：acq 0.02–0.06ms、copy 0.00ms、flush 0.07–0.14ms（GPU 拷贝异步 66MB）。
- `[wgc] next_latest` CPU 阻塞：**LAGMARK=0 默认 emit=0.99ms**（marker Map + 66MB ring copy +
  `MGPU_WGC_COPY_SYNC` 自旋等拷贝完成）/ 旧长跑 3.68ms / 首帧 `marker staging Map waited 4.99–6.23ms`；
  `MGPU_WGC_NOCOPY=1` 借用 WGC 纹理（跳过 ring copy+sync）**emit=0.44ms**（仅 marker Map）。
- convert pass `C/conv`：**223–251µs**（FP16 本地读；15s 全稳态短跑），28s default 跑第 20s 窗口
  偶发升到 492→1401µs；`C/pres_exec` 22–26ms（XeFG 主导）。
- 延迟（marker 时间 → capture / → Present return）：
  - WGC marker LAGMARK=0：**wgc_cap 34.2ms / real 66.9ms**（15s 跑；28s 跑漂到 45–60 / 77–92ms；
    NOCOPY=1 的 28s 跑又回到 26.4 / 59.1ms，单次 A/B 需复跑确认）。
  - WGC marker LAGMARK=1（cons_2077 默认）：**98.2ms / 130.9ms**（多等一帧）。
  - stream raw：**17.7ms / 51.3ms**（age 13–31ms）；stream fr：21.1 / 54.6ms。
  - 真机旧 WGC 日志（`logs/ab2077/DEF_20261218_235239.log`，colour(p4)）：wgc_cap 60–70ms、
    real 74–78ms、marker ok=1500 fail=0、pair 100%，首帧 Map waited 6.23ms。
- WGC steady 偶发 `drainfail/10s=1`（acquire 3ms 内取不到 WGC 帧）；stream 0。

**结论 / 现有 WGC 机制的问题**：

1. **渲染卡代价确实≈0（优点）**，问题不在“借东风”，而在 WGC 消费者侧实现与 DWM 捕获管线本身。
2. **默认路径多一次 66MB FP16 环拷贝 + COPY_SYNC 自旋同步**（`emit` 默认拷贝，`borrow` 两处默认值
   还不一致：`next_latest` 注释说默认借用、`emit` 实际默认拷贝）；该 Map/Copy 与 ColourBridge
   共用同一 D3D11 immediate context，`Map(READ)` 会等前面排队的拷贝。
3. **捕获管线固有延迟 1–2 帧且抖动大**：WGC 帧由 DWM 合成/捕获节奏驱动，不是与 producer 同刻；
   LAGMARK=1 再加一帧；配对只能靠 marker（时间戳回退在快速运动/遮挡可能错配）。
4. **窗口依赖/脆弱性**：完全遮挡时 DWM 可能不更新窗口表面 → WGC 降频（monitor capture 兜底
   会抓到自己的 overlay，重复帧/自反馈）；窗口尺寸/边框/DPI 与后缓冲不一致时（WGC item 含非客户区，
   如 3842×2174 vs 3840×2160）marker 角点错位 → `marker decode ok=0`（文档已有记录）；
   `colour_wgc_ds_loop` 因 BASE_ENV `MGPU_MARKER=0`，实际 ok=0/fail=900 走时间戳配对。
5. **色彩链多一次转换/双倍字节**：WGC 固定 FP16 scRGB（非 game 的 R10 PQ/sRGB 编码值），
   消费端仍需 FP16→PQ convert；stream raw 是 Mode 0 直通 + R10 direct sink，数值精确。
6. **共享纹理同步隐患**：`ColourBridge::update` 只有 D3D11→D3D12 单向 shared fence（老代码无回向），
   D3D12 convert 读单缓冲共享 `tex` 时下一帧 D3D11 可能已开始覆盖（keyed mutex 只在 D3D11 侧），
   需双缓冲或回向 fence 才能严格避免撕裂/重影。
7. **下一步可选**：优先把 WGC 改成 NOCOPY 借用 + 双缓冲/fence（省 66MB 环拷贝，emit 0.99→0.44ms）、
   marker 读取移出 acquire 关键路径或按需读、`MGPU_COLOUR_D11=1` 直转共享 R10 省一份 FP16 拷贝做
   A/B 并复跑确认延迟稳定性；若仍要消掉 FP16 二次转换/捕获延迟，则走“AMD 第二输出 + DDA”
   （抓 OS 已合成到 AMD 本地的表面，见上一轮讨论）。

### 6.5.18 放弃 color stream 默认、恢复 WGC + WGC 借帧/低延迟优化（2026-12-19）

**决策**：颜色默认回 **WGC**（§6.5.17 实测 WGC 渲染卡侧零额外跨卡流量），`MGPU_COLOUR_PROTO=stream`
保留为显式 opt-in A/B（`STREAM*` 配置）。`cons_2077.bat` / `cons_base.bat` / `run_ab_2077.py` 的
`DEF` 显式设为 `MGPU_COLOUR_PROTO=wgc` + `MGPU_WGC_LAGMARK=0`；`run_ab_2077.py` 新增 `WGC_COPY`
（`MGPU_WGC_NOCOPY=0`）做旧环拷贝路径 A/B。

**WGC 优化（`src/transport/wgc_capture_win.cpp`）**：

1. **默认借用 WGC 帧纹理（NOCOPY=1 默认）**：`emit` 默认不再做 66MB FP16 `CopyResource` 到自有环
   + `COPY_SYNC` 自旋等待；实测 `emit` 0.99–3.68ms → 0.00–0.24ms。`MGPU_WGC_NOCOPY=0` 可退回旧路径。
2. **借用帧生命周期安全**：`next()` / `next_latest(lag1)` 借用时把 `IDirect3D11CaptureFrame` 持有到
   后续轮次（不再 emit 后立即 Close）；释放前 `drain_before_release()` 用 event query（End/Flush/GetData）
   确认同 D3D11 context 上 ColourBridge 的 66MB 拷贝已完成，避免 WGC 帧回池覆盖（marker 关闭也安全）。
3. **LAGMARK 默认 0**：避免真机旧默认 LAGMARK=1 额外一帧延迟（bench：98.2/130.9ms → 29.2/61.9ms）；
   marker 同步 Map 仍作 GPU 同步点，marker decode ok=600/0、pair2 strict 100%。

**复现台回归（28s，4K 30Hz k=4，合成 harness，重建后 `mgpu_vrr_host.exe` 07:00）**：

| 场景 | 关键结果 |
|---|---|
| `colour_wgc_marker_30`（marker=1, LAGMARK=0, borrow=1） | `[wgc] init ... borrow=1`；`next_latest emit=0.24ms`；marker ok=600 fail=0；strict 100%；out 第二窗口 120.0；`lat wgc_cap=29.2ms / real_at_present=61.9ms`；C/conv 218µs；无 device removed |
| `colour_wgc_steady_30`（marker=0, borrow=1） | `emit=0.00ms`；update acq 0.02–0.03ms / flush 0.11ms；strict 100%；out 第二窗口 120.0；drainfail 0 |
| `colour_wgc_ds_marker_loop`（v18_raw 150 帧真实数据，90s 视觉/性能） | plan `colour(p4...)`；`[wgc] init borrow=1`；`emit=0.24–0.31ms`；marker ok=2400 fail=0；pair2 strict 100%；out_real mean 116.2 / med 118.8 / max 120；drainfail/pairmiss/starve 0；`lat wgc_cap=43.0ms / real_at_present=74.8ms`；C/conv 219µs；C/pres_exec 28.4ms（真实数据下仍 120） |
| `colour_wgc_ds_marker_lag1_loop`（同数据，LAGMARK=1 对照） | marker ok=2400 fail=0；pair2 strict 100%；out_real mean 117.2 / med 119.9 / max 120；`lat wgc_cap=81.3ms / real_at_present=113.9ms`（比 LAGMARK=0 多约 1 帧 ≈38ms）；C/conv 211µs；`lagmark emit age 62–94ms` |

**仍保留的可选妙招（未默认开）**：

- WGC 比 stream 仍多约 1 帧捕获延迟（29 vs 18ms age；62 vs 51ms present），是 DWM 捕获管线固有；
  要再降需 event-driven 批对齐或“AMD 第二输出 + DDA”直接抓 OS 已合成到 AMD 本地的表面；
- `MGPU_COLOUR_D11=1`（D3D11 直转共享 R10 省 66MB FP16 共享拷贝）此前实测 conv 尖峰且无帧率收益，
  保持默认关；
- `ColourBridge` 共享纹理仍为单缓冲 + 仅 D3D11→D3D12 单向 shared fence，可后续做双缓冲/回向 fence。

已同步源码到 `E:\mgpu_trackb_test\src` 并重建发布 `E:\mgpu_trackb_test\bin`（mgpu_vrr_host.exe 07:00，
producer DLL 也因头文件重编）；真机用 `python run_ab_2077.py --run DEF` 或 `cons_2077.bat` 验证。

### 6.5.19 WGC 定位实验：为什么 LAGMARK=1 视觉/流畅度优于 LAGMARK=0（2026-12-19）

**背景**：用户用 v18 真实数据 150 帧循环视觉对比，LAGMARK=1 的伪影和流畅度都优于 LAGMARK=0
（但两者 marker ok=2400/0、pair2 strict 100%、out≈120 相同）。加了三组 env 实验开关定位：

- `MGPU_WGC_EXP_STABLE=N`：每 N 帧对同一 WGC 帧在“刚取到(T0)”和“下一拍(T1)”各采样 8×8
  棋盘格（每格 32×32 FP16）逐字节比较 → 验证“帧纹理送达时未完全落定”假设；
- `MGPU_WGC_EXP_TIMING=1`：打印 `emit`/marker Map/`drain_before_release` 与 host `acquire`
  的 avg/max/p50/p95/p99；
- `MGPU_WGC_EXP_NOWAIT=1`：临时跳过 `drain_before_release()` 等待，验证停顿归因。

**结果 1：帧内容稳定性（排除“未落定”假设）**
- `colour_wgc_ds_marker_loop`（LAGMARK=0, borrow=1）40s：**73/73 次采样全部 `diff_pix=0/65536`、
  `diff_bytes=0`**（T0→T1 间隔 31–47ms）→ 同一 WGC 帧在交付后一整拍内像素完全不变；
  lag1 晚一拍使用到的就是 lag0 当时拿到的同一份像素，视觉差异不是“帧内容没写完”。

**结果 2：LAGMARK=0 的关键路径同步停顿（根因）**

| 30s 计时跑 | host-acq tot p50/p95/p99/max | `drain_before_release`（rel avg / max / >1ms） | marker Map avg/max | retries/fail |
|---|---|---|---|---|
| LAGMARK=0 window1 | 0.86 / 12.1 / 19.4 / 22.3ms | 3.00 / 21.5ms / 124/300 | 0.42 / 16.0ms | 10 / 1 |
| LAGMARK=0 window2 | 0.93 / 8.1 / 11.7 / 13.3ms | 1.11 / 9.3ms / 90/300 | 0.34 / 4.0ms | 128 / 18 |
| LAGMARK=1 window1 | 0.33 / 5.8 / 14.2 / 15.3ms | （无 rel wait） | 上轮 staging，已就绪 | 1 / 0 |
| LAGMARK=1 window2 | 0.32 / 5.0 / 6.4 / 6.8ms | （无 rel wait） | 上轮 staging，已就绪 | 104 / 14 |
| LAGMARK=0 window（45s 跑，退化窗口） | 5.96 / 10.5 / 11.9 / 13.9ms | 2.09 / 7.6ms / 154/300 | 0.44 / 7.2ms | **696 / 113** |

- `MGPU_WGC_EXP_NOWAIT=1`（跳过 rel wait）：rel 变 0，但 **marker Map 立刻吸收停顿**
  （emit avg 4.54ms / max 15.9ms / >1ms 213/301，host-acq p50 4.58ms）→ 说明根因不是某一条
  wait，而是 **LAGMARK=0 在 acquire 里对“当前帧”做同步 D3D11 等待**（marker Map / release wait），
  而 GPU 同时被上一批 XeFG Execute（~22–28ms）占用，这些 D3D11 小拷贝要排队，CPU 等待时间
  随 GPU 负载在 0.x–20+ms 间剧烈波动。
- LAGMARK=1 把当前帧的 marker 拷贝提交后**不等待**，输出上一拍帧（marker/staging 上拍已就绪），
  且不调用 `drain_before_release`；稳定窗口 host-acq p50 0.33ms / p95 0.53ms / max 0.69ms /
  retries=0 → 批节拍不被 GPU 反向阻塞。长跑后段两种模式都会出现 WGC 帧未就绪的重试潮
  （retries 数百/300 帧，input 掉到 27.2–27.9fps、out≈106–108），这是 WGC 捕获节拍 vs producer
  publication 相位的另一个独立问题（需要 FrameArrived 事件/更多池缓冲/发布相位对齐解决）。
- 结论：**内容/配对没问题；LAGMARK=0 的问题是 acquire 里对当前帧的同步等待 + 重试阻塞造成
  批启动/提交时刻抖动（occasional gap/掉帧），LAGMARK=1 用“上一拍已就绪帧”把这些等待移出
  关键路径，所以视觉伪影和流畅度最好**；代价是固定 +1 帧延迟（wgc_cap 43→81ms）。
- 实验开关都 env-gated 默认关闭；`drain_before_release` 默认仍保留。若以视觉优先建议真机默认
  改回 `MGPU_WGC_LAGMARK=1`；或后续实现“当前帧异步 marker 读取 + 非阻塞 release fence”以兼顾低延迟。

### 6.5.20 真凶：MV/DP 预取读到旧槽（stale slot）/半写槽（2026-12-19）

**假设**（用户提出）：marker 命中/配对正确，但 MV/DP 是流量传输的，槽位可能不是完整数据，FG 用旧/半写
MV/DP 解码导致画面异常。**查代码 + 探针后确认：host_pipeline 的 `prefetch` 存在 stale-slot bug，
且 LAGMARK=0/1 的视觉差异正好由它解释。**

**代码位置（`src/runtime/host_pipeline_win.cpp` 两条预取：纹理 pool 路径 + L5 codec/up2 路径）**：

- 原逻辑：`nslot=(h.mv_slot+1)%ns`，只取 `pfv = ring.fence_value(nslot)` 并判
  `fence->GetCompletedValue() >= pfv` → 预取 `nslot`（codec 路径 `copy_to_local(nslot)` 解码
  MV/DP 进 `mv_local[nslot]`/`up2`，并置 `pf_valid=true, pf_slot=nslot`）。
- **缺陷**：`fence_value(nslot)` 是该槽**当前 metadata 的 published**；若 producer 还没发布
  下一帧，槽里仍是 **16 帧前的旧帧**（旧 published/旧 fence 已完成），检查通过 →
  预取把旧 MV/DP 解码/拷进 local+up2 并标 `pf_valid`；下一批新帧配对到同一槽号时，
  `stage_prepare` 只看 `pf_slot==mv_slot` 就命中，拿旧 MV/DP 配新 colour → 边缘伪影/拖影。
  另外若 producer 正覆写该槽，旧 metadata/fence 检查期间还可能读到半写数据。

**探针实测（`MGPU_PF_DEBUG=1`，v18 真实数据 150 帧循环）**：

- LAGMARK=0（consumer 尽量跟最新 publication）：20s 内预取 **raw 统计 479 stale / 21 fresh**
  （例：`mv_seq=561 slot=1` 时 `nslot=2` 的 metadata `key=546`（15 帧前）、`pub=1 …` 旧 fence
  已完成 → 预取旧槽数据）。
- LAGMARK=1（慢 producer 一拍）：**stale=0，fresh 300+**（每 `key == mv_seq+1`，下一帧已发布），
  所以视觉/流畅度明显更好——**这不是“晚一拍 settle”，而是避开了 stale 预取**。

**修复（已落地并重建 07:43）**：

1. 两条预取都要求：`meta.published != 0`、`meta.frame_key == mv_seq + 1`、
   `fence->GetCompletedValue() >= meta.published`；并通过**二次读回** `frame_meta(nslot)` 确认
   `frame_key/published` 未变（防检查期间被 producer 覆写/撕裂）；不满足就跳过预取，本批
   走正常 `copy_to_local` 解码。
2. `HostCtx` 增加 `pf_seq`，命中条件从 `pf_slot == mv_slot` 改为
   `pf_slot == mv_slot && pf_seq == mv_seq`，失配即作废预取。
3. 复验（修复后 LAGMARK=0 v18 60s）：`[pfdbg] ... key==mv_seq+1 ok=1`（无 stale）;
   marker ok=1500 fail=0；pair2 strict 100%；out_real mean 113.2 / med 118.4 / max 120；
   `C/dec_up2` 由命中预取时的隐藏成本变为显式 **~2.87ms**（现在多数预取跳过、decode 回到 prep
   关键路径），`C/pres_exec` 26.3ms；后续可再优化安全预取/解码调度。

**结论**：用户的怀疑方向正确；WGC 本身帧内容稳定（§6.5.19），真正导致“marker 配对 100%
但画面仍有伪影”的是 **MV/DP 预取读旧槽/半写槽**；LAGMARK=1 因为消费节拍落后一拍，预取时下一帧
已发布，stale 预取自然消失，所以视觉最佳。修复后 LAGMARK=0 也不再使用旧 MV/DP。

### 6.5.21 修复后性能优化：MV/DP 33% 降档（2026-12-19）

prefetch 修复（§6.5.20）后 LAGMARK=0 的 MV/DP decode 回到关键路径（`C/dec_up2≈2.87ms`），
`out_real` mean 113.2 / med 118.4（v18 150 帧，45–60s）。做两组优化 A/B：

| 场景（v18 真实数据，WGC，LAGMARK=0，45–60s） | out_real mean/med | C/dec_up2 | P/enc_mv+dp | C/pres_exec | lat cap/present |
|---|---|---|---|---|---|
| 修复后 100%（PF_THREAD=0） | 113.2 / 118.4 | **2867µs** | 1625+1489µs | 26.3ms | 44.4 / 74.5ms |
| `MGPU_PF_THREAD=1 depth=1` | 112.1 / 117.6 | 3122µs | 1837+1653µs | 23.3ms | 42.9 / 72.3ms（偶发 gap=1，无收益，不采用） |
| **`MGPU_MV_SCALE_PCT=33`（coarse）** | **114.6 / 119.6** | **397µs（7.2×↓）** | **187+140µs（8.7~10.6×↓）** | 27.1ms | 43.0 / 74.7ms |
| LAGMARK=1 100%（对照） | 114.6 / 119.1 | 0.3µs（预取隐藏） | 1983+1949µs | 26.9ms | 85.7 / 118.4ms |

- MV/DP 33%：槽 1267×712（`[rx] streams`），consumer decode 2.87→0.40ms、producer 编码
  1.6+1.5ms→0.19+0.14ms，`out_real` med 118.4→119.6，延迟不变（43/75ms）；strict 100%、
  marker 1200/0、无 drainfail。画质按 4K coarse 观感（此前用户实测无感；不满意可
  `MGPU_MV_SCALE_PCT=100` 回退）。
- 已把真机 `cons_2077.bat` 默认 `MGPU_MV_SCALE_PCT=33`；`run_ab_2077.py` 新增
  `WGC_MV33` / `WGC_MV100` A/B 配置；复现台场景 `colour_wgc_ds_marker_mv33_loop`。
- **★ 用户视觉反馈（2026-12-19 稍后）**：MV/DP 33% 画面几乎不可用 → **33% 仅作性能参考、不采用**；
  真机 `cons_2077.bat` 默认已回退 `MGPU_MV_SCALE_PCT=100`。结论：**生产端 FG 输入必须 100%
  对接消费端 FG 输入**，不能靠降档换性能。
- 仍未做：LAGMARK=0 的 acquire 同步等待（marker Map / deferred release）和 WGC 帧未就绪
  retries 仍会造成偶发尾延迟；若要视觉/流畅优先可切 `LAGMARK=1`（+1 帧，decode 隐藏在预取）。
  PF_THREAD=1 在复现台偶发 gap，保持默认 0 复现、真机继续观察。

### 6.5.22 lock_frame 对照与 P0：跨卡 fence 语义修正（2026-12-19）

**对照 lock_frame 可借鉴项**（`lock_frame/modules/`）：

- `060_frame_io.inc:212-260`：`SHARED_CROSS_ADAPTER` fence 在消费节点 `GetCompletedValue()` 不可信
  （其 PBZ 实测 UINT64_MAX）；`wait_slot()` 用每次新 event + `SetEventOnCompletion(expected)`；
- `130_input_cache.inc:393-401` `order_publication_read()`：读槽前在消费队列
  `q->Wait(fwd[slot], frames[slot].published)`（GPU 侧 wait，CPU 不阻塞）；审计 A 项曾因缺它
  读到未写完 MV/DP（一帧鬼影）；
- `130_input_cache.inc:470-600` `prefetch_publications()` / `--pub-fifo`：按真实新
  `frames[s].published` 扫描、按 publication 排序、copy queue 上先 `Wait(fwd[s],pub)` 再拷，
  缓存 keyed 精确 publication；不猜槽；codec 流禁用 copy-queue 预取（需 Dispatch）；
- `160_main.inc:1503-1663` + `020_state_overlay.inc:360-375`：`--slack/--slack-auto/--jbuf/--pace`
  固定延迟吸收到达抖动；`--jbuf` 拷到自有颜色池、不占 WGC pool，队列 N+1 最旧优先；
  slack 只在稳态余量足时有效；slack-auto 仅 producer 有新发布时多留一帧，重复帧免费丢；
- `060_frame_io.inc:360-430` `--pub-fifo` 顺序消费 publication，无 slot 猜测/无 miss；
- lock_frame 也明确 `prefetch_next_inputs` codec 守卫修复（审计 E）与未消费槽不可覆盖风险（B）。

**P0 已落地（2026-12-19，重建 08:11）**：

1. 新增 `include/mgpu/transport/shared_fence_wait.h`：`shared_fence_completed()` /
   `shared_fence_wait()` 用每次新建 event + `SetEventOnCompletion` 查询/有界等待共享跨卡 fence
   （不复用 event，避免超时残留误报）；`shared_fence_queue_wait()` 做 GPU 队列 Wait。
2. 替换所有共享跨卡 fence 的 `GetCompletedValue` 判断：
   - `host_pipeline_win.cpp` 主路径 slot fence 等待（3×20ms 有界，改 event）；
   - 两条 prefetch：fence 判断改 event；提交 `q_prep` 前加 `q_prep->Wait(fwd, published)`；
   - `xm_consumer_win.cpp`：acquire / acquire_fifo / acquire_any / acquire_next /
     peek_latest_ready / wait_ready 全部改 event 查询/等待（acquire_next 之前完全没查 fence）；
   - `xm_consumer_transport_win.cpp` raw/prep 与 colour copy 的 fence 等待改 event。
3. 实测（`MGPU_FENCE_DEBUG=1`，v18 WGC 30s）：本机该共享 fence `GetCompletedValue()` 返回真实值
   （打印 `1`，非 lock_frame 的 UINT64_MAX；可能驱动/OS 差异）；event 查询同样正确且更稳。
   v18 回归 marker ok=600/0、pair2 strict 最终 100%、无 device removed；P0 未改 MV 100% 默认。

**仍待做（P1）**：按 lock_frame 的 copy-on-publication 重做 MV/DP 预取（按真实新 publication
+ exact key + GPU Wait，借 `--pub-fifo`/`--jbuf`），WGC `FrameArrived` 事件驱动 + 颜色锚定
节点队列 + 棘轮延迟 D；以及用 `q_prep->Wait` 替代剩余 CPU 有界等待。

### 6.5.23 P1 第一版：copy-on-publication 安全预取（2026-12-19）

**实现**（`host_pipeline_win.cpp::try_prefetch_new_publication`，在 `stage_capture` 开头、等
WGC 颜色/配对之前调用）：

- 扫描 xm 环真实新发布槽：`frame_key > pair_last_seq` 且 `published != 0`，取最旧新 publication；
- metadata 二次读回确认 `frame_key/published` 未撕裂；共享 fence 用 `shared_fence_completed`
  (event) 确认已就绪，再在 `q_prep` 上 `shared_fence_queue_wait(fwd, published)`；
- 用**专用 COMPUTE allocator/list**（`HostCtx.pf_alloc/pf_list`，q_prep 是 COMPUTE 队列）在
  `q_prep` 上 decode MV/DP 到槽 local（codec 流必须 DIRECT/COMPUTE，不能照抄 lock_frame 的 copy queue）；
  信号 `prep_fence` 并置 `pf_valid/pf_up2/pf_slot/pf_seq/frame_key` 精确命中；
- 命中条件仍是 `pf_slot==mv_slot && pf_seq==mv_seq`；不匹配立即作废，绝不使用旧槽；
- 修复 `xm_consumer_transport_win.cpp` inline fr decode 里的 fence 预等（原来用
  `GetCompletedValue`，共享跨卡 fence 不可信；改 `shared_fence_completed/wait`）。

**调试过程踩坑**：v1 把 `pf_alloc/pf_list` 错建成 DIRECT，提交到 COMPUTE 的 `q_prep` 立即
`0x887A0001` device removed；改为 COMPUTE 后正常。修复后 fr-dbg 不再报错。

**v18 30s 回归（WGC, LAGMARK=0, borrow, MV100）**：

- `[pfdbg] early` 452 次 + 原 post-prepare 预取 23 次 → 预取基本覆盖所有帧；
- `C/dec_up2`: **3.43ms → 0.4µs**（MV/DP decode 从 prep 关键路径隐藏到颜色等待窗口）；
- marker ok=600/0、pair2 strict 100%、无 device removed / fr-dbg 异常；
- out_real mean 110.6 / med 110.6（min 101.2 max 120.0；in=28.9、out_decl=118.0，30s 短窗口）；
  `C/pres_exec=22.45ms`、lat 49.4 / 80.3ms；`[fr-job]` ~60/s 说明每帧 2 路 decode 都在预取里跑。

**下一步（P1 余项）**：WGC `FrameArrived` 事件驱动 capture 线程 + 自有颜色池 `jbuf` 队列 +
以颜色到达为锚的节点队列 + 棘轮延迟 D（借 lock_frame `--jbuf/--pub-fifo/--slack-auto`）。

### 6.5.24 P1 第二版：WGC FrameArrived 事件驱动取色（2026-12-19）

- `WgcCapture`（`wgc_capture_win.cpp`）：`CreateFreeThreaded` 帧池注册 `FrameArrived` 回调，
  回调只 `SetEvent`（shared_ptr<ArrivalSignal> 保证 shutdown 安全）；新增 `wait_arrival(ms)`。
- `host_colour_wgc_win.cpp::acquire`：原来 `next_latest` 失败后 `3×Sleep(1)` 轮询重试，改为
  **事件等待**（`MGPU_WGC_EVENT_WAIT_MS` 总超时默认 6ms，事件到达立刻唤醒并重试
  `next_latest`）；保留 `MGPU_WGC_RETRY=0` 关闭。
- 与 P1 copy-on-publication 预取叠加后，v18 30s 回归（WGC, LAGMARK=0, borrow, MV100）：
  - `early prefetch=797` + post-prepare `codec=20`；`C/dec_up2=0.3µs`（decode 仍完全隐藏）；
  - marker ok=600/0、pair2 strict 100%、无 device removed；
  - `lat wgc_cap=40.6ms / real_at_present=70.3ms`（事件等待前为 49.4 / 80.3ms，**−9~10ms**）；
  - out_real mean 108.2 / med 108.2（min 98.7 max 117.6，输入 28.9、out_decl 114.8，30s 短窗口）；
    `C/pres_exec=25.7ms`、`C/conv=366µs`。
- 已重建 `bin/mgpu_vrr_host.exe` 08:26；源码/头文件已同步 E 盘。
- **P1 余项**：自有颜色池 `jbuf` + 以颜色到达为锚的节点队列 + 棘轮延迟 D（借 lock_frame
  `--jbuf/--slack-auto/--pub-fifo`）；当前颜色仍走 `WgcCapture` 内部 borrow hold 两轮机制。

### 6.5.25 P1 余项：节点队列 + 棘轮延迟 D（2026-12-19）

**架构选择（复用已验证队列，不另造 `jbuf` 拷贝池）**：

- 真实游戏默认 `MGPU_PF_THREAD=1`（cons_2077.bat），worker 做 `stage_capture`（WGC 事件
  取色 + copy-on-publication MV/DP 精确配对/预解码）→ `stage_prepare` 组成 **节点**（PrepSlot：
  同帧颜色 sink/MV 槽/元数据/own 提交）→ `pf_q.fill`；presenter 线程 `pf_q.take` 取**最旧**
  节点呈现。这个 `Depth1Handoff<PrepSlot>` 就是颜色锚定的节点队列：队列深度 = 延迟缓冲，
  节点始终是同一帧颜色 + 精确 `frame_key/published` 匹配的 MV/DP（100% 配对、无降采样）。
- 颜色仍由 `WgcCapture` borrow hold（`MGPU_WGC_NOCOPY=1`）直接给 GPU 用，无需 66MB 拷贝到
  自有池；`pf_q` 里存的是已提交/记录的 PrepSlot（不长期占 WGC frame）。own 真实纹理环深 4，
  故队列深度上限安全值 3（默认棘轮上限 2）。
- `host_run_win.cpp`：`MGPU_PF_DEPTH`（base，默认 1，cons_2077 也统一为 1）设置初始深度；
  `MGPU_PF_DEPTH_MAX` 可显式放宽；默认棘轮上限 = `base+1`（**D 1→2 封顶**，最多多留 1 批
  = 1 个输入帧周期，对应约 33ms 延迟边界；`MGPU_PF_RATCHET=0` 关闭）。
- `host_present_win.cpp::stage_present`：每次 `pf_q.take` 测等待 `tw`：
  - `tw > 1.0ms`（节点欠载/抖动）⇒ 立即升 1 档（最高 2，快升）；
  - 连续 8s 所有 take 等待 ≤1ms ⇒ 降 1 档回 base（慢降，滞回）；
  - 打印 `[pf-ratchet] depth X -> Y ...`，退出打印 up/down 次数。

**实测（v18，WGC LAGMARK=0，MV100，45s，warmup30）**：

| 场景 | out_real mean/med | strict | lat wgc_cap / present | C/dec_up2 |
|---|---:|---:|---:|---:|
| PF_THREAD=0（单线程，事件驱动+预取+棘轮无效） | 113.2 / 118.9 | 100% | 44.8 / 76.3ms | 0.3µs |
| PF_THREAD=1, DEPTH=2 显式（不靠棘轮） | 113.7 / 118.4 | 100% | 39.6 / **52.6ms** | 1.41ms |
| PF_THREAD=1, DEPTH=1 + 棘轮（→depth2） | **114.1 / 119.0** | 100% | 45.8 / 56.8ms | 2.38ms |

- 棘轮在启动首帧 take 等待 122ms 时自动 `depth 1 -> 2`，之后全程保持 depth2，无 gap/fallback/
  miss、marker ok=1200/0、无 device removed。
- 对比测试过 max=3：启动抖动会连续升到 depth3，out_real 掉到 108.8、`C/dec_up2` 2.89ms，
  说明**多留 2 批反而伤害吞吐/预取**；故默认上限封在 depth2（D 最多 2 个输入帧周期）。
- `C/dec_up2` 在 PF_THREAD=1 下为 1.4–2.4ms（比单线程 0.3µs 高：worker 与 presenter 抢调度，
  预取窗口略变窄），仍远小于帧周期；如后续需要可把预取移到 presenter 空档/专用线程再压。
- 同步：源码/头文件已同步 `E:\mgpu_trackb_test\src`；`bin/mgpu_vrr_host.exe` 已更新（08:36）；
  `cons_2077.bat`（repo + E:）统一 `MGPU_PF_DEPTH=1`（由棘轮按需升 2），`cons_base.bat` 保持
  `PF_THREAD=0` 作为单线程对照。

### 6.5.26 P2：WGC 输入侧全量 drain + 颜色队列 + 棘轮 D（2026-12-19）

**真机独立运行发现的问题（DEF 90s，无后台分析）**：`exit=0 / fatal=[] / marker 99.96%`，
但 `pair2 strict` 88 个窗口里 32 个有 `gap`（25×gap1、6×gap2、1 启动 gap4），总 gap 41 帧
（约 1.58%）；最后 10s 出现一次 `pair miss#1 why=no_seq12 fid=0`、`starve=250`、
`drainfail=1`、`out_in=116 vs out_acq=120` → 约每 2–4s 一次轻微跳帧 + 约 80s 一次明显小卡。

**根因（对照 lock_frame）**：`WgcCapture::next_latest()` 虽抽干 WGC 池，但 `if (held) held.Close()`
**只保留最后一帧、丢掉中间真实帧**；WGC `FrameArrived` 事件被合并/worker 晚醒时一次到达两帧，
中间帧被丢 ⇒ 下一次配对看到 `frame_key k→k+2` 即 `gap=1`。WGC 本身可合法重复/丢帧
（`docs/design/PAIRING_100.md`），但这是**我们自己额外丢帧**。lock_frame 的做法是全量 drain
所有可取帧 + marker 去重 + 最旧优先队列（`--slack-auto` / `--jbuf`），不是事件单帧唤醒。

**实现（`src/transport/wgc_capture_win.cpp` / `include/mgpu/transport/wgc_capture.h`）**：

- 新增 `WgcCapture::next_queued()`，`host_colour_wgc_win.cpp` 的 acquire 改调它；默认开启，
  `MGPU_WGC_QUEUE=0` 回退旧 `next_latest`（lagmark=1 / lag1=1 / 非 borrow 自动回退旧路径）。
- 每次调用先把 WGC 池所有可取帧 drain 出来（上限 64），逐帧读 marker 身份：
  - marker 成功且 `fid == q_last_fid` → WGC 重复交付，立即 `frame.Close()`，计入 `q_dup`；
  - 其余入 FIFO（最旧优先），FIFO 里保留 WGC frame+tex，借用生命周期仍走
    `live` + `drain_before_release()`（返回前不释放，下一拍先等 D3D11 GPU 读完再 Close）。
- **棘轮深度 D（快升慢降）**：
  - base 默认 1，max 默认 3（`MGPU_WGC_QDEPTH` / `MGPU_WGC_QDEPTH_MAX`，clamp 1..4）；
  - 只有「队列装不下、即将丢真实帧」才升档（一次可升多档），`q_drops` 只计真实帧；
  - 只有队列已排空（pop 后为空）且 10s 无溢出才降 1 档回 base；队列里还压帧时不降，
    避免 `1→2→1→2` 抖动循环；
  - 队列深度是**上限不是固定延迟**：只有 1 帧时立刻返回，稳态不额外加延迟；出现 2–3 帧
    突发时才临时多留帧吸收，之后排空即自动降回。
- WGC 池/显存：借用模式下把 `frame pool` 自动扩到 `q_max+3`（默认 6，`[wgc] init ...
  buffers=6 queue=1 qdepth=1/3`）；整帧 ring 在 borrow 模式只分配 1 张（不再白占 4 张 4K FP16）。
- 新增诊断 `[wgc-q] cap X -> Y (overflow q=N up=..)`、`[wgc-q] n=300 cap=../.. q=.. dup=..
  up=.. down=.. drop=..`。

**复现台验证（v18，WGC LAGMARK=0，MV100，45s / 30s）**：

- 初版 base=2 常驻 1 帧：strict 100%、marker 1200/0，但 `wgc_cap` 44.8→62.1ms（常驻多 1 帧延迟）。
- 改 base=1/max=3 且允许队列未空时降档：出现 `1→2→1→2` 反复，`wgc_cap` 82ms，不合用。
- 最终版（base1/max3 + 仅队列排空才降档）：
  - `colour_wgc_ds_marker_pf1_loop` 30s：strict 100%、marker ok=600/0、无 device removed；
  - `lat wgc_cap=43.0ms / real_at_present=73.7ms`（与关闭队列前 45.8/56.8 同一量级，无稳态常驻延迟）；
  - `[wgc-q]`：启动 `1→3`、10s 后 `3→2`、再 10s `2→1`，末尾一次真实双帧突发 `1→2`，
    `drop=1`（仅启动积压，稳态 0）；
  - out_real mean 110.7（30s 短窗）/ out_decl 118.6，drainfail/pairmiss/starve 0。
- 新增场景 `colour_wgc_ds_marker_noq_loop`（`MGPU_WGC_QUEUE=0`）供真机 A/B。
- 已同步 `E:\mgpu_trackb_test\src` 并部署 `bin\mgpu_vrr_host.exe`（09:05）。
- **下一步**：真机独立运行 90s（`run_ab_def_standalone.bat`）对比 `pair2 gap` 与主观卡顿；
  若 gap 仍存在则剩下的是 WGC 自身合法丢帧，不再由消费端队列造成。

**真机独立运行结果（2026-12-19 09:10，DEF 90s，无后台分析）**：

- `exit=0 / fatal=[] / marker 累计 100.00%（misses=0、stale=0）`；无 device removed；
- `pair2 strict`：88 个窗口中 **87 个 100%**；唯一异常是首个启动窗口
  `Free Start / flip=0` 下 `gap=3 (90.91%)`，属启动瞬态；稳态 **0 gap、0 miss**；
  对比修复前同配置 90s：32 个 gap 窗口 / 41 gap 帧 / 1 次 marker miss。
- 稳态 10s 统计块：`out=120.0/s`、`decl=120.0/s`（连续 7 个 10s 块）；
  `starve=0 / drainfail=0 / pairmiss=0`；`present≈32ms`；`[own] take max≈0.0ms`；
  `lat wgc_cap≈57ms / real_at_present≈89ms`（无异常长尾）。
- `[wgc-q]`：`cap 1->3`（启动积压 q=6，drop=7 全在启动）后 10s 降 2；运行中
  真实突发 `2->3` 共 4 次、10s 无溢出降回 2；稳态 `drop` 不再增长；
  `dup=0`（WGC 重复帧在队列入队前已去重，未进配对）。
- 结论：消费端 `next_latest` 主动丢中间帧造成的周期性 gap/小卡已消除；剩余首个窗口是游戏启动瞬态。
  另：`[pf-ratchet]` 在 take wait 1.0–2.3ms 时仍会有 `1↔2` 档位来回（up=6/down=5），
  但不影响 out=120，后续可把升档阈值调到 ~2ms 降低日志噪声。

**延迟优化（2026-12-19 09:16）**：上述 90s 运行虽然顺畅，但 `wgc_cap` 平均 79.05ms/
`real_at_present` 平均 109.54ms（p90 94/126、p99 119/151），比无队列基线（50.85/68.76ms）
高约 28/41ms；原因是 max=3 时 4 次三帧突发把 cap 顶到 3，队列常驻 1–2 帧（+33–66ms）。
调整：

- 输入队列默认上限从 3 降到 **2**（base1→max2，最多多留 1 帧；`MGPU_WGC_QDEPTH_MAX`
  仍可显式放宽）；三帧突发时只丢最旧 1 帧而非长期多压 1 帧；池自动 6→5（`qdepth=1/2`）。
- `pf-ratchet` 升档阈值 1.0ms → **2.0ms**，减少 1↔2 来回。
- 复现台 20s 验证：`queue=1 qdepth=1/2 buffers=5`、strict 100%、marker 300/0、
  无 device removed；`lat 66.3/97.3ms`（短窗含启动）。
- 已同步 E: 并部署 `bin\mgpu_vrr_host.exe`（09:16）；待真机 90s 复测延迟与 gap。

**真机复测（09:20 DEF 90s，max2）**：`exit=0 / fatal=[] / marker 100%（miss0 stale0）`；
88 窗口中 82 个 100%，6 个 gap 窗口（启动 1 个 gap3 + 稳态 5 个，gap 合计 9 帧）；
`miss/starve/drainfail/pairmiss=0`；`out` 多数 120（两块 117.5–119.8）。延迟：

| 指标 | 无队列基线 08:47 | max3 09:10 | max2 09:20 |
|---|---:|---:|---:|
| `wgc_cap` 平均/中位 | 50.85 / 50.00 | 79.05 / 79.70 | **59.54 / 54.85** |
| `real_at_present` 平均/中位 | 68.76 / 69.50 | 109.54 / 111.70 | **89.15 / 84.40** |
| `wgc_cap` p90 / p99 | 57.4 / 64.1 | 94.3 / 118.8 | **80.9 / 86.9** |
| `real_at_present` p90 / p99 | 83.1 / 91.5 | 126.0 / 151.0 | **111.5 / 119.7** |
| 末窗 `wgc_cap / present` | 57.4 / 82.4 | 57.0 / 89.6 | **48.4 / 78.1** |

- `[wgc-q]`：`qdepth=1/2`，`q=0` 多数采样；cap 1↔2 往返 5–6 次，`drop=12`
  （9 启动 + 3 稳态：三帧突发在 max2 下各丢最旧 1 帧，对应稳态 5 个 gap 窗口）。
- 结论：max2 把平均延迟压回约 20ms（中位 −25/−27ms、p99 −32ms），接近无队列基线
  （仍高约 9/20ms，来自偶发队列留 1 帧与 pf-ratchet 1↔2）；代价是 90s 稳态有 5 个
  单帧 gap 窗口（max3 时稳态 0 gap）。`pf-ratchet` 阈值调 2ms 后仍因 take wait
  2.1–3.8ms 触发 up=6/down=5，可再放缓/提高阈值但非主要延迟来源。

**WGC 激进轮询 / 低延迟下限 A/B（2026-12-19 09:35、09:36 真机 90s）**：

| 配置 | wgc_cap 平均/中位 | real_at_present 平均/中位 | p99 cap/pres | gap 窗口/总 gap | miss |
|---|---:|---:|---:|---:|---:|
| max2 事件等待 09:20 | 59.54 / 54.85 | 89.15 / 84.40 | 86.9 / 119.7 | 6 / 9 | 0 |
| **max2 + 轮询 poll=1ms 09:35** | 58.30 / 52.65 | 87.87 / 80.15 | 83.7 / 116.5 | **3 / 5** | 0 |
| **轮询 2ms + 关队列 09:36** | **44.60 / 42.20** | **55.62 / 50.75** | **58.3 / 82.2** | 8 / 11 | 1 |

- 轮询单独收益很小（−1.2ms cap / −1.3ms pres），但 gap 窗口 6→3、总 gap 9→5；
  证实轮询可能让 worker 更及时取帧、减少一次到达两帧后 `next_latest` 丢中间帧。
- 关闭输入队列 + 轮询 2ms：末窗 `wgc_cap=45.8ms / real_at_present=50.5ms`，平均
  55.62ms（比 max2 低 **33.5ms**，已低于 08:47 无队列基线 68.76ms）；WGC 路径延迟下限。
  代价：gap 窗口 8（启动 1 个 gap4 + 稳态 7 个 gap1）、1 次 marker miss（同 10s 块
  `starve=352 drainfail=1 pairmiss=1`）；out 多数 119–120（一块 119.1）。
- 取舍结论：要低于 ~70ms 只能不压队列（低延迟/偶发单帧 gap）；要稳态 0 gap 必须保留
  输入队列留帧（延迟 +~30ms）。轮询建议默认开（低风险，减少 gap）；队列开关待用户
  对 lowlat 视觉确认后决定默认值。

**WGC 档位（2026-12-19 09:43 落地，`MGPU_WGC_PROFILE`）**：显式 `MGPU_WGC_POLL*`/
`MGPU_WGC_QUEUE*` 仍可逐项覆盖。默认 `balanced`（轮询默认开）。

| profile | poll | 输入队列 | 适用场景 | 实测/预期 |
|---|---|---|---|---|
| `lowlat` | 2ms | 关 | 最在意输入延迟 | 平均 `cap 44.6 / pres 55.6ms`，末窗 45.8/50.5；偶发单帧 gap（8 窗/90s、miss1） |
| `balanced`（默认） | 1ms | max2 | 延迟/顺畅均衡 | 平均 `58.3 / 87.9ms`，中位 52.7/80.2；gap 3 窗/5 帧、miss0 |
| `smooth` | 1ms | max3 | 最顺 | 稳态 0 gap，延迟约 110ms 档 |

- 脚本：`run_ab_def_standalone.bat`（balanced）、`run_ab_def_poll_standalone.bat`（balanced+poll1）、
  `run_ab_def_lowlat_standalone.bat`（lowlat）、`run_ab_def_smooth_standalone.bat`（smooth）；
  直接跑 `cons_2077.bat` 时可在前一行 `set MGPU_WGC_PROFILE=lowlat`。
- DXGI 讨论结论：DXGI Desktop Duplication 仍走 DWM 合成后桌面，固有捕获延迟与 WGC 同级，
  只可能省少量回调/唤醒开销且引入整屏/overlay/HDR 复杂度，不推荐作为主降延迟手段；
  producer 侧 DXGI swapchain 直接取 backbuffer 就是已验证开销爆炸的 stream 路线；跨 NVIDIA→AMD
  无零拷贝共享，需 PCIe 拷贝/编码，暂不具可行性。保留 WGC + 档位。

### 6.5.27 gap 根因细分（2026-12-19，基于已有真机日志对齐）

**队列开启档（balanced/smooth）的稳态 gap = 消费端输入队列溢出丢真实帧**：

- `DEF_20261219_093507`（poll + max2）：稳态 2 个 gap 窗口与 `[wgc-q] drop` 增量严格一一对应：
  - line 498 `gap=1` ↔ `drop 6→7`（n300→n600 之间，`cap 1→2 overflow q=2` 之后的一次 3 帧溢出）；
  - line 1507 `gap=1` ↔ `drop 7→8`（n1800→n2100 之间）。
- `DEF_20261219_092006`（event + max2）：`gap=2`（line516）↔ `drop 9→11`（+2）；
  `gap=1`（line1595）↔ `drop 11→12`（+1）。
- `DEF_20261219_091036`（event + max3）：稳态 `drop=7` 不再增长 ↔ 稳态 0 gap；
  只有启动窗口 `gap=3`（启动积压 `cap 1→3`、`drop=7` 全在启动）。
- 结论：队列档的 gap 不是 producer 漏发，也不是 WGC 漏帧，而是**我们队列深度有限，三帧突发
  超过 cap=2 时 trim 掉最旧真实帧**；max3 可完全吸收（0 稳态 gap），代价是延迟。

**队列关闭档（lowlat）的 gap = `next_latest` 丢中间帧 + 偶发 marker 读失败**：

- `DEF_20261219_093647`（poll2 + queue=0）：88 窗口，8 个 gap 窗口：
  - 启动首窗 `gap=4`（WGC/消费端启动积压）；
  - 稳态 7 个 `gap=1` 窗口；其中 line1085 明确为 marker 读失败
    `[pair] miss#1 why=no_seq12 fid=0 ms12=513`（同窗口 `gap=1 miss=1`），
    伴随 `starve=352 / drainfail=1 / pairmiss=1`；
  - 其余 6 个稳态 `gap=1`：marker 全部命中（hits=30/31、misses=0、stale=0），无 queue drop；
    日志中 `[wgc] next_latest: drained/loop=1.01 max=3/2`，而该路径的语义是
    `while(TryGetNextFrame) { if(held) held.Close(); held=latest; }`：
    一次 drain 拿到 ≥2 个**不同 marker 身份**的真实帧时只保留最新帧，中间帧被消费端丢弃
    ⇒ 下一次配对 frame_key 跳号。
  - WGC 重复交付（同 fid）在低延迟档仍由重复守卫丢弃，marker `dup≈40–60/s`，本身不产生
    frame_key 跳号；只有「一 drain 多张不同 fid」才产生 gap。
- 若要 100% 区分剩余低延迟档 gap 是 `next_latest` 丢中间帧还是 WGC 自身漏交，需要一次
  `MGPU_WGC_DIAG=1` 诊断运行：在 `next_latest` drain 时对每帧解 marker 并打印
  `fid list + kept`，`pair gap` 时打印 `last_seq/new_seq/colour_fid`；现有数据已能确定
  队列开关与 gap 的归因边界，剩余 6 个低延迟 gap 的结构只可能来自该路径。

**进一步定位：触发操作 = `pf_q.wait_room()` 阻塞期间 WGC 帧积压，醒来后一次 drain 多帧**

- 日志里每个 gap 窗口之前的 `[wf]` 行都出现 **≈26–32ms 的 `room=` 等待**：
  - lowlat gap line351: `room=25.9ms`；line1058: `room=26.0–27.6ms`；line1345: `room=30.7ms`；
    line1835: `room=31.8–32.3ms`；line643/1114 则是 `capture=10–14ms (skip)` 的连续 skip 段；
  - poll+queue gap line498: `room=22.2ms capture=22.3ms`；line1507: `room=31.8–32.3ms`。
- `worker_loop`（`host_pipeline_win.cpp:1310+`）每批在 `h.pf_q.wait_room()` 上等待
  presenter 释放队列槽（pf_q depth2：worker 填完下一批后阻塞，约 33ms/批）。**阻塞期间没人
  drain WGC**，帧在 `Direct3D11CaptureFramePool` 里排队；醒来后 `stage_capture` 一次
  `acquire` 把 1–3 帧全部抽干，产生多帧突发。
- 多帧突发的两个具体缺陷点：
  1. `next_queued`（`wgc_capture_win.cpp:1063–1081`）：`q_max=2` 不够装
     “已持有的 1 帧 + 新到 2 帧”或 startup 积压时，`while (I.colq.size() > I.q_cap)`
     直接 `Close()` 队头真实帧并 `++q_drops`；被丢帧 ID 没成为 `cap_fid`，下一次配对的
     `frame_key` 跳号 → `pair_protocol.h:335 d.gap=true` → `host_pipeline_win.cpp:400 n_pair_gap++`。
     即**丢弃发生在输入队列的溢出 trim，不是 WGC 漏交**。
  2. `next_latest`（`wgc_capture_win.cpp:921–928`）：`while(drained<64){ ... if(held)
     held.Close(); held=frame; }` **只保留最新帧、且旧帧连 marker 都不读**；一次醒来
     drain 到 ≥2 个不同 fid 时，旧真实帧被无条件丢弃 → 同样的 frame_key 跳号。
- 次要独立点：`read_marker_tex`（`wgc_capture_win.cpp:247`）单次 Map+解码失败返回
  `fid=0`，`host_pipeline_win.cpp` miss 路径（line535 `no_seq12` / line560 记
  `pair_last_fid` 后丢帧）造成 gap+miss；本次 90s 仅 1 次。
- 修复方向（代码级）：
  - 根本修复：**WGC drain 与 `pf_q.wait_room()` 解耦**——独立 capture lane/线程持续
    `TryGetNextFrame` + marker 去重 + 入 FIFO；worker 只消费 FIFO。这样帧到达即被收走，
    不会在 `wait_room` 的 30ms 里堆成 2–3 帧突发；cap2 足够且不需长期留帧。
  - 低延迟档若保留 `next_latest`，必须把“丢弃旧真实帧”改为“入 FIFO/最旧优先”，
    否则与 gap 是同一件事。
  - marker 读失败处加一次重试/校验后再判 miss（不能拿旧 MV 硬配）。

### 6.5.28 P4 实施：独立 WGC capture lane + raw FIFO（2026-12-19 21:35）

**实现**（`src/transport/wgc_capture_win.cpp`，`MGPU_WGC_LANE=0` 可回退旧路径）：

- `WgcCapture::Impl` 新增 lane 线程 + `rawq` FIFO（mutex/cv，`raw_cap` 默认 4，
  `MGPU_WGC_RAWCAP` 2..6）：
  - lane 每秒/事件驱动持续 `pool.TryGetNextFrame()`，把**所有 WGC 交付帧**（含重复合成帧）
    立刻搬进 `rawq`，**不碰 D3D11 immediate context**（只做 WinRT frame/tex 取引用）；
  - worker 的 `next_latest`/`next_queued` 在 lane 开启时统一走 `next_from_lane()`：
    一次把 `rawq` 全部搬到本地 → 工作线程解 marker（`read_marker_tex`，D3D11 context 只由
    worker 使用，无并发）→ 同 fid 重复帧直接丢弃（`dup`）→ 去重后的真实帧入 `colq`
    → **最旧优先**返回；rawq/cold 有界，不再按 profile 做 cap trim；
  - warmup 仍走旧 `next()`；lane **惰性启动**（首次真正 acquire），启动前清空 WGC 池积压、
    只保留最新一帧，避免 MEASURE/warmup 历史帧把 colq 常驻抬高（第一次复现台实测
    colq=1/3 导致 cap 140ms，修正后 colq=0）；
  - shutdown 先 `stop_lane()`（SetEvent 唤醒 + join）再关 pool/session。
- WGC pool 在 lane 开启时至少 `raw_cap+2`（默认 6）；borrow 模式 ring 仍只 1 张。
- 新增诊断：`[wgc-lane] n=300 colq=.. rawq=.. raw_drop=.. dup=.. rawcap=4`。

**复现台验证（v18 loop 20s，21:35）**：`lane=1 rawcap=4`、`colq=0 rawq=0 raw_drop=0 dup=3`、
`pair2 strict 100%`、marker ok=300/0、无 device removed；`lat wgc_cap=58.0ms /
real_at_present=89.5ms`（同场景无 lane 的旧队列短窗 66/97，lane 更低且无 backlog）。
真实游戏 lowlat 档待复测：预期 rawq 逐帧取走后 `next_latest` 丢中间帧路径不再生效，
colq 最旧优先不 trim，稳态 gap 应显著下降。已同步 E: 并部署 `bin\mgpu_vrr_host.exe`（21:35）。

**伪影修复（21:38，用户反馈 21:35 复现台运行看到视觉伪影）**：

- 根因排查到 lane 的两个不安全点并修正：
  1. lane 线程原先调用 `wgc_surface_tex(frame)`（`frame.Surface()` + D3D11 texture COM 查询）；
     改为 lane **只 `TryGetNextFrame()` 搬 WinRT frame 引用进 rawq**，`wgc_surface_tex` +
     marker 解码全部在 worker 线程做，避免跨线程碰 D3D11/COM 资源；
  2. 第一版 lane 对借用帧只持有一轮（下一 call 就 drain_before_release+Close），而旧
     `next_latest` 是两轮（live→live_prev）——若 `drain_before_release` 自旋超时，纹理可能
     在 D3D11 拷贝完成前被 WGC 池回收产生伪影；lane 路径恢复同样的两轮生命周期，
     WGC pool 需 `raw_cap+3`（默认 7）。
  3. lane 空闲等待 2ms→16ms（FrameArrived 事件仍即时唤醒）+ 线程优先级降到 below-normal，
     避免 lane 高频唤醒干扰 presenter 定时。
- 复现台复测（21:39，20s）：`buffers=7 lane=1 rawcap=4`、`colq=0 rawq=0 raw_drop=0 dup=3`、
  strict 100%、marker 300/0、`lat 58.3/90.2ms`；视觉伪影待用户确认（可 `MGPU_WGC_LANE=0` A/B）。

**残影仍未消除（21:41）**：用户确认修正跨线程/两轮生命周期后 lane 复现台**依旧残影**。
已把 lane 改为**默认关闭**（`MGPU_WGC_LANE=1` 才显式开启），避免默认路径带视觉问题；
重新构建部署 21:41。复现台 lane=0 复测（20s）：`buffers=5 lane=0 queue=1 ...`、
strict 100%、marker 300/0、`lat 72.3/104.5ms`，无异常日志。
下一步（若确认 lane=0 无残影）：
- 放弃在独立 lane 线程里持有/跨线程传递 WinRT WGC frame（嫌疑：WGC free-threaded frame
  跨线程持有/Close 或 Direct3D11CaptureFrame 生命周期与 WGC 池复用语义）；
- 改为**全员 worker 单线程预取**：给 `pf_q.wait_room()` 加超时分段等待，worker 在等待 room 的
  空档用非阻塞方式 drain WGC（同一线程解 marker/去重入 FIFO），彻底避免跨线程 frame 传递，
  同时仍能防止 WGC 池在 wait_room 30ms 内堆成突发。

### 6.5.29 验证实验：WGC 内容指纹 vs v18 数据集（2026-12-19 21:51）

**方法**：`MGPU_WGC_VERIFY=1` 时消费端每帧取 WGC 纹理主体区 16×9 块（每块 8×8 中心像素，
避开 marker 四角）平均亮度写 `wgc_verify.csv`；离线 `verify_wgc_vs_dataset.py` 对数据集
150 帧 `f000019..f000168_colour.raw`（R10 3840×2160）计算同网格指纹，对每帧做 direct
最佳匹配 + 相邻帧 transition（差分）匹配，检查是否按数据集序列连续推进。

场景（20s，warmup10）：

| 指标 | lane=1 (`verify_lane`) | lane=0 (`verify_nolane`) |
|---|---:|---:|
| WGC 帧行数 | 553 | 560 |
| marker fid 跳号 | **0（全 +1）** | 8 次（fid +2：34→36 ... 117→119） |
| transition 匹配连续 | **552/552（offset=89）** | 463/559（offset=75），mismatch 96 |
| direct Pearson corr min/med/max | 0.9558 / 0.9734 / 0.9868 | 0.9558 / 0.9736 / 0.9868 |
| strict gap 窗口 | 1×95%（启动）+17×100% | 4 个 gap 窗口（85.7~96.7%） |

- lane=1：**所有帧的 WGC 内容 transition 与数据集序列一一对应、连续无错位**；
  direct best_idx 的 90/553 mismatch 只是相邻静态帧高度相似导致的歧义（top1/top2 仅差
  ~0.001），连帧差分 transition 全部命中，足以排除 stale/mixed 颜色内容。
- lane=0：出现 8 个 marker fid +2 跳号（对应旧路径丢中间帧），transition 也随之出现
  96 个 mismatch；与 gap 日志一致。
- 结论：**验证实验证明 lane=1 的 WGC 颜色内容本身没有数据问题**（至少 16×9 块亮度层面），
  残影不是“拿到了旧帧/错帧颜色”；问题应出在采集之后的处理/合成链路，或属于该粗粒度指纹
  检测不到的局部/高频差异。
- 后续定位：
  1. 提高分辨率/局部覆盖做二次内容验证（例如 64×36 块或对可疑帧 dump 4K 对比），排除
     局部/边缘/HUD 残影；
  2. 对 consumer 实际使用的 MV/DP（配对槽本地副本）与数据集 `_mv.raw/_depth.raw` 做同帧
     内容校验，区分“颜色对但 MV/DP 不匹配/转换问题”；
  3. 若颜色+MV/DP 都匹配，则问题在 HUDless/UI patch/own presenter/XeFG 插值呈现阶段。

**增强验证（2026-12-19 22:05）：稳定 out120 段 + 48×27 采样**

- 采样升级：16×9 → **48×27 块（1296 块）**；CSV 增加 `out_hz` 列；
- 只在 **FG 稳定 out≈120Hz** 时采样（`fg_k>=2 && 118<=out_meas_last<=124`），并改为稳定段内
  每 5 帧采一次（`MGPU_WGC_VERIFY_EVERY=5`）——每帧 1296 块读回会把实际输出拖到 105/120
  振荡，破坏“稳定段”条件；每 5 帧采一次后采样行的 `out_hz` 均在 118.67–120.83；
- 比较脚本改为按 **marker fid 差值**做跳步 transition 匹配（处理采样间隔和丢帧），
  直接匹配仅作参考（相邻静态帧 ±1 索引差 top1/top2 仅差 ~0.0001）。

| 指标（稳定段采样） | lane=1 | lane=0 |
|---|---:|---:|
| 有效采样帧（CSV 行） | 60 | 78 |
| `out_hz` min–max | 118.67–120.83 | 118.80–120.82 |
| transition mismatches | **0 / 59** | **0 / 77** |
| direct Pearson corr min/med/max | 0.9246 / 0.9513 / 0.9642 | 0.9220 / 0.9505 / 0.9697 |

- 结论不变且更强：48×27 分辨率、仅稳定 120Hz 段，lane=1 采样内容 transition 全部与数据集
  连续序列一致（0 错配），颜色内容没有 stale/错帧；lane=0 稳定采样同样一致。
  残影不是 WGC 颜色内容问题。下一步按用户要求：**必要时校验 MV/DP**（对比 consumer 实际喂给
  XeFG 的 up2 mv/dep 与数据集 `_mv.raw/_depth.raw`），区分 MV/DP 配对/解码/上采样问题。

### 6.5.30 MV/DP 验证 + 残影根因修复（2026-12-19 22:30）

**MV/DP 采样**：`MGPU_WGC_VERIFY_MVDP=1` 在 `stage_prepare` 中对本批 `mvsrc/dpsrc` 按 32×18 块
（8×8）copy 到 D3D12 READBACK buffer，prep fence 后写 `wgc_verify_mvdp.csv`；离线
`verify_mvdp_vs_dataset.py` 与数据集 `_mv.raw`(R16G16F)/`_depth.raw`(R32F) 做同网格指纹 +
按 marker fid 差值的 transition 匹配。

**关键结果**：

| 运行 | colour offset_fid | MV/DP offset_fid | 说明 |
|---|---:|---:|---|
| lane=0 | 49 | 49 | 颜色/MV/DP 同帧对齐（MV/DP direct 58/58，corr 0.9998~1.0000） |
| lane=1 修复前 | 65 | **64** | **颜色内容比 MV/DP 领先 1 帧 → 残影根因** |
| lane=1 修复后 | 48 | **48** | 重新对齐；MV/DP direct 60/60、transition 59/59、corr≈1.0000 |

**根因**：`stage_capture` 原先用上一轮 `h.cap_fid` 配色，然后在本轮末尾 `drain_game()` 再取
下一帧颜色更新 colour sink；旧路径末尾 drain 通常拿不到（对齐），lane 持续预取后末尾 drain
立即成功 ⇒ `stage_prepare` 用 **颜色 F+1 + MV/DP F**，造成 1 帧错位残影。
修复（仅 lane 模式）：配对前先取新颜色（`cap_fid==pair_last_fid`/空时），配对后本轮末尾不再
drain 新颜色；颜色和 MV/DP 同帧。

**lane backlog**：修完顺序后非验证 bench 出现 `colq=4`（启动积压后稳态 1 进 1 出永不清空，
延迟 ~201ms）。修复：lane 也按档位限制 colq 深度（lowlat=1、balanced=2、smooth=3），
只丢启动/异常积压。复现台 25s lane=1 无采样：`colq=1 raw_drop=0`、strict 100%（无 gap）、
`lat wgc_cap=68.7 / real_at_present=100.8ms`（与 lane0 的 72.3/104.5 相当）。
`run_ab_def_lowlat_standalone.bat` 已加 `MGPU_WGC_LANE=1` 供真机视觉/低延迟验证；lane 代码
默认仍关闭（仅脚本显式开）待真机确认后决定默认。

**真机 lane=1 lowlat 回归（22:35 DEF 90s，用户确认无残影）**：

- `[wgc] profile=lowlat ... lane=1 rawcap=4`，全程 `[wgc-lane] n=300..2400 全部 colq=0 rawq=0
  raw_drop=0 dup=0`（lane 无积压、无自丢帧）；
- marker 累计 100%（misses=0/stale=0/dup=0），`exit=0 / fatal=[]`；无 starve/drainfail/pairmiss；
- `pair2 strict`：88 窗中 80×100%，8 个 gap 窗（1 启动 gap2 + 7×gap1，共 9 gap 帧）；
  与旧 lowlat 相同量级，但本次无 marker miss；因 lane colq0/rawdrop0/dup0，剩余 gap 不再来自
  消费端丢帧，属 WGC/DWM 自身未交付某帧；
- 延迟：`wgc_cap mean 47.63 / med 47.40 / p99 56.20ms`，`real_at_present mean 61.08 /
  med 55.05 / p99 85.90ms`，末窗 `48.4 / 56.5ms`；与旧 lowlat（44.63/55.68，末窗45.8/50.5）
  基本持平，远低于队列档 89ms；out 稳态 119–120；
- 结论：lane + 取帧顺序修复后**残影消失且保持低延迟**；剩余偶发 gap=1 为 WGC 侧丢帧
  （真机 4K 场景约 7 次/90s），非消费端队列/配对问题。


### 6.5.31 真机长跑（启动→进世界→菜单/场景切换）暴露的两个问题与修复（2026-12-19 23:10）

**长跑会话**：`E:\mgpu_trackb_test\logs\game2077_long_20261219_224734`（`run_long_2077.py` 自动编排：
`prod_2077.bat` 启动 → 窗口出现即起消费端；启动早期 `xm producer not ready` 自动重试 2 次，
第 3 次 22:49:16 `ConnectedRun` 接入，约 11.5 分钟后环境清理中断 `exit=1073807364`）。
配置：默认 `lowlat + lane=1 + LAGMARK=0 + wgc + MARKER_READ=1 + MV100`。

**日志量化**：617 个 `[pair2] strict` 窗；55 gap 窗 / 94 gap 帧（其中 4 个菜单→加载切换窗
`gap=4/6/9/6` 且 `fallback=1`，其余为 `gap=1`）；`raw_drop=663`（全部发生在菜单/加载期：
lane `n=2700..4200` 三次，之后为 0）；4 次 `[pair] miss why=no_seq12 fid=0`；marker decode
`ok=21539 fail=61`（fail 集中在启动/菜单期）；4 次 `[host] 1X:` / 4 次 `[host] FG on:`；
`session ConnectedRun -> Searching` 每次菜单/加载都发生（与旧 20261216 轮相同）且伴随
`[wf] ... (skip)` 连续刷、`[own] take max≈1s`、`out_meas` 掉到 1.9–65Hz、`real_at_present`
到 1–1.6s。

**问题 1：菜单/加载巨大延迟与卡顿（1X 路径回归）**
- 根因：1X（`fg_enabled=0`）时生产端停发，marker **冻结**（fid 不变）或缺失；新 lane 路径
  `next_from_lane` 仍按「同 fid = 重复帧」丢弃 WGC 帧（`dup+=1259`/`1071`），worker 抽不到
  颜色 → 每次 `drain_game` 还做同步 marker Map（~15ms）后 Skip，主线程卡在 `pf_q.take()`
  ~1s；`session` 掉 `Searching` 只是结果。旧 `next_latest/emit` 没有 fid 去重，所以旧轮菜单正常。
- 修复：
  1. `WgcCapture::set_onex(bool)`（`MGPU...` 运行时状态）：1X 时跳过 marker 解码与 fid 去重，
     每个 WGC 交付帧都作为新颜色；`WgcColourSource::acquire` 每轮按
     `h.fg1x || h.mv_starve1x` 设置（`include/mgpu/transport/wgc_capture.h`、
     `src/transport/wgc_capture_win.cpp`、`src/runtime/host_colour_wgc_win.cpp`）。
  2. `stage_capture` lane 预取门：1X（`pf_fg1x/mv_starve1x/unsupported`）下没新颜色不再
     `return Skip`，走 `game_mode` 的 repeat-last-frame 颜色直通；并要求已有颜色帧
     （`cap_frames>0`）才重复。同时把 `s_wgc_lane` 默认改为与 capture 一致（未设/非 0 = 开）
     （`src/runtime/host_pipeline_win.cpp`）。

**问题 2：少量可感知 gap 同时伴画面伪影（颜色/MV 错位观感）**
- 日志显示稳态 gap 窗 marker hits/misses=0，且 `[own] pair gap ... self-pair` 逻辑已存在
  （gap 批次不再插值），但伪影仍出现，两个原因：
  1. `own_presenter_execute` 的 self-pair 只做 `previous=current`，仍把 current 的非零真实
     运动场（`motionVectorScale`）传给 XeFG；同一张真帧按真实 MV 做位移采样 ⇒ 该批（33ms）
     观感像拖影/颜色-MV 错位。修复：self-pair 时把 current/previous 的
     `motionVectorScaleX/Y` 归零（库按零运动处理 → 生成帧=真帧副本）；并把
     `kconsts.reset_history` 也作为 self-pair 触发（场景切换/瞬移的 history 重置）
     （`src/runtime/own_presenter_win.cpp`）。
  2. 1X/菜单退出时 `s_last_exec_seq=0`，原 gap 条件要求 `s_last_exec_seq!=0` ⇒ 退出菜单/加载
     后的**第一批 Execute 不做 self-pair**，拿切菜单前的旧 previous 真帧 + 旧 MV 插值新场景
     （对应 `gap=4/6/9/6 + fallback=1` 那几个大窗）。修复：条件改为
     `s_last_exec_seq==0 || mv_seq!=last+1` 即触发 self-pair（`src/runtime/host_present_win.cpp`）。
- 剩余稳态 `gap=1`（~6 次/8 分钟）来自 WGC/DWM 自身未交付某帧（marker/dup/raw_drop 均无变化），
  属采集固有；修复后至少该批只做真帧重复、不再带 MT 位移伪影。

**构建**：已同步到 `E:\mgpu_trackb_test\src`，`_build_once.bat`（SKIP_TESTS=1）通过并发布
`bin\mgpu_vrr_host.exe / mgpu_consumer_v4.exe`（23:11）。全量 4K 真机复测待下一轮。

### 6.5.32 第二轮真机长跑：菜单偶发卡死 + DLSS 档位切换（2026-12-19 23:45）

**会话**：`logs\game2077_long_20261219_231618`（attempt3 接入 965.9s，游戏在最后切回 DLAA 时
终止）。日志量化：27 次 1X / 26 次 FG on；menu 期 `[wf] (skip)` 为 0、`take max` 中位 1.2ms
（上一轮问题 1 已解决）；`raw_drop` 仍集中在启动/菜单（4845，之后不再增长）；`[wgc-lane] dup=37`。

**问题 A（回归，已修）：self-pair 的 MV scale=0 使 Execute -4**
- 本轮 `[own] Execute FAILED -4` 共 222 次（上一轮 0 次），`exec stats fail=221`，且 166/222 紧跟在
  gap 窗口后、菜单退出后集中出现（`prevMvEqCur=1` = self-pair 批次）。原因：6.5.31 里给
  self-pair 把 `motionVectorScaleX/Y` 归零，XeFG 拒绝该参数 → `-4`。
- 修复：回滚 MV scale 归零（`own_presenter_win.cpp`）；保留「退出 1X 后第一批 self-pair」与
  `reset_history → self-pair`（这两个逻辑本轮未造成 -4）。

**问题 B：菜单「正常 / 卡死」两态**
- 日志：只有两次长暂停菜单（#49 boot 1451593..1469875、#51 1729406..1747734，均 18.3s）异常：
  out_meas 掉到 27–48Hz、`present p50=16–25ms`、`wf capture=10–13ms`、lane pops≈42/s；
  其余菜单（含 13–14s 的加载/长菜单）out=120、take<1ms 正常。
- 根因：暂停菜单下游戏 FG 关闭、原生只有 ~40fps，WGC 以 ~42帧/s 交付；1X onex 下没有新帧时
  `WgcColourSource::acquire` 仍走 poll/事件 ~8ms 等待 → worker 只有 ~40 节点/s、Present 阻塞
  16–25ms；同时 WGC `IsCursorCaptureEnabled(false)` 不抓硬件光标，暂停菜单背景静止 + 光标不可见
  ⇒ 观感「画面卡死」。退出菜单后 producer 日志显示游戏自身仍有 ~13s `fg gate enabled=0`
  （游戏侧过渡），期间 consumer 保持 1X。
- 修复：
  1. `WgcColourSource::acquire`：onex（`fg1x || mv_starve1x`）下不做 8ms 重试等待，没帧立即
     返回 false → worker 立即走 repeat-last-frame，按面板 120Hz 重复最近真帧（新 WGC 帧到达替换）
     （`host_colour_wgc_win.cpp`）。
  2. WGC 默认捕获光标（`IsCursorCaptureEnabled(true)`，`MGPU_WGC_CURSOR=0` 可关）
     （`wgc_capture_win.cpp`）。

**问题 C：游戏内切换 DLSS 档位**
- 日志：切到 DLSS 质量/平衡档时 render 分辨率 < output（`rec2: mv=2560x1440 render=2560x1440
  output=2560x1440`、`2227x1253`），`dlssg_provider` 打印
  `provider: drop SR-lane MV ... (render<output)` 主动丢弃 SR-lane MV/DP；producer 再把小于首帧
  槽尺寸的记录当「其它 NGX 特征」忽略（`record: ignore 2560x1440 (slots at 3840x2160)`）→ 无发布
  → consumer 回 1X。**当前设计不支持 DLSS 上采样档位下的 FG**（槽按首帧 3840x2160 固定，避免
  与 DLSS-RR 的小尺寸记录互相触发 1GB 重排与崩溃）。切回 DLAA（boot 1912359/1912375）producer
  打印 `rec2: mv=3840x2160 ... render=3840x2160 output=3840x2160` 后日志终止（无 WER/系统事件，
  游戏进程在此终止/挂死）。
- 修复（防护，未根治）：`xm_record_win.cpp` 在「忽略小尺寸记录」分支中，若距上次正常发布
  >100ms（持续其它模式，非同帧插播），清空遗留的 `g_pending / g_rec_slot_valid /
  g_patch_on_title / g_patch_pending / g_cmd_open_pending`，避免切回 DLAA 使用已销毁的资源/槽位。
- 后续：若需 DLSS 质量档也开 FG，需要 producer 允许 MV/DP 尺寸变更（重排槽，且区分 DLSS-RR
  小尺寸记录）+ consumer `poll_reinit` 后上采样 MV/DP 到输出尺寸；属于独立大改。

**构建/部署**：同步 `E:\mgpu_trackb_test\src` → `_build_once.bat`（SKIP_TESTS=1）通过 →
`mgpu_vrr_host.exe` 23:45:15、`xess_mfg_producer.dll` 23:45:08；已 `_deploy_once.bat` 部署到游戏目录。

### 6.5.33 正式实现：颜色 / MV / Depth 动态尺寸（DLSS 档位 & 分辨率切换）（2026-12-20 00:05）

**目标**：游戏中切换 DLSS 档位（MV/DP = 渲染分辨率 2560x1440 / 2227x1253，输出仍 4K）或
输出分辨率变化（颜色 4K↔2K）时不再回退/崩溃，动态重建链路并继续 FG。

**provider (`src/shim/dlssg_provider_win.cpp`)**
- 移除 render<output 时丢弃 SR-lane MV/DP 的逻辑（`MGPU_DROP_SR_LANE_MV=1` 可回退 A/B）。
- `mgpu_publish_eval`：`render_w/h` 取 MV/Depth 资源实际尺寸（渲染分辨率），`output_w/h`
  取颜色/后缓冲实际尺寸（输出分辨率）；consumer 已有 `mv_scale * (W/render_w)` 归一化。
- 两个发布车道（SL tag lane / NGX lane）都按各自资源实际 desc 填 stream；SL lane 的
  `mgpu_sl_fg_publish` 本来就用 MV 尺寸作为 w/h。

**producer (`src/transport/xm_record_win.cpp` / `xm_tx_layout_win.cpp`)**
- `on_record`：尺寸变化（grow / 持续 shrink / patch 变化）统一走异步 `start_slot_init`
  重排槽+映射（新 data_name/gen → consumer 通过 anchor 重开）。
- 缩小需连续 `kSmallNeed=15` 帧同尺寸才认定真实档位（避免 DLSS-RR 等其它 NGX 特征
  插播小尺寸记录触发反复 1GB 重排）；同尺寸正常记录清零候选；grow/patch 变化立即重排。
- 重排前清 `g_pending / g_rec_slot_valid / g_patch_on_title / g_patch_pending /
  g_cmd_open_pending`；`ensure_slots_impl` 重建时同样清空旧状态。

**consumer (`src/runtime/host_*.cpp`)**
- `host_maybe_reinit_ring`：检测 `ring.poll_reinit`（anchor 变化）→ 更新 `h.ssw/ssh`、
  重建 `h.up`、清 prefetch 状态；节拍 200ms。
- PF 线程下由 `worker_loop` 每轮调用（单线程模式由 `stage_pacing` 调用）；与 presenter
  的 `stage_record_own` 用 `HostCtx::ring_mu`（recursive_mutex）互斥，避免 shutdown/init
  撞到呈现侧正在使用的 ring/本地纹理。
- XeFG 直接接受渲染分辨率的 MV/DP（XeSS-FG 指南：MV/DP 不必等于后缓冲；`mw/mh` 按
  实际 desc 传入，`motionVectorScale` 由 `render_w` 归一）。

**颜色动态尺寸**
- `WgcCapture::refresh_size()`：检测 `item.Size()` 变化（4K↔2K）→ shutdown + init 重建
  frame pool/session/lane（`acquire` 每轮调用）。
- `ColourBridge::ensure`：源尺寸变化时**只重建 source**（源纹理/共享句柄/SRV），保留
  sink（固定输出 4K）/描述符堆/PSO/fence，避免 presenter 持有 sink 悬空；缩放由 convert
  pass 全屏采样完成。

**构建/部署**：`_build_once.bat`（SKIP_TESTS=1）通过；`bin\mgpu_vrr_host.exe`、
`fakerFG.dll`、`xess_mfg_producer.dll` 更新到 00:04，`_deploy_once.bat` 已部署游戏目录。
待真机验证：DLAA↔DLSS 质量/平衡档切换后 FG 持续、MV/DP 槽动态 3840↔2560/2227、
输出分辨率 4K↔2K 颜色缩放。

### 6.5.34 复现台验证：动态尺寸 + 异常情况（2026-12-20 00:30）

**复现台增强**（`tools/fm_fakefg_win.cpp` → `bench\fr_harness.exe`，v18_raw 数据集 48 帧 + 降采样）
- `HARNESS_SIZE_SCRIPT="outW,outH,mvW,mvH,dpW,dpH:frames;..."`（段间 `;`，按帧循环）：
  段切换时 GPU idle 后重建 swapchain（`ResizeBuffers` + `SetWindowPos`）、MV/DP 纹理与
  上传缓冲；数据集按目标尺寸预降采样并缓存（`[harness] downscale caches ready ...`）。
- 异常模拟：`HARNESS_NO_MV=1`（MV resource=null）/`HARNESS_NO_DEPTH=1`、
  `HARNESS_DROP_MV_EVERY=N`/`HARNESS_DROP_DEPTH_EVERY=N`（周期丢帧）、
  `HARNESS_MV_DP_MISMATCH=1`（DP 尺寸强制与 MV 不同）、`MGPU_HARNESS_MAX_FRAMES=N`。
- `run_scenarios_win.py` 新增场景：`ds_dyn_mv_sizes`（4K↔2560x1440↔2227x1253）、
  `ds_dyn_mv_pf1_lane1`（PF_THREAD=1 + lowlat）、`ds_dyn_colour_out`（输出 4K↔2K）、
  `ds_dyn_mixed_pf1`、`ds_no_mv`、`ds_no_depth`、`ds_drop_mv_every`、`ds_mvdp_mismatch`、
  `ds_dyn_mismatch`；PURGE 加入这些开关防串场。

**复现台发现并修复的两个设备移除根因**
1. `xm_consumer_transport_win.cpp` `decode_to_local`：scratch 纹理只在 nullptr 时创建一次
   （首个几何 2227x1253）；producer 重排版到 3840x2160 后仍按旧尺寸解码 ⇒ UAV 写越界 +
   scratch→dst 拷贝 box 越界 ⇒ `DXGI_ERROR_INVALID_CALL`（设备移除，1 秒复现）。已改为按
   `(w,h,format)` 校验并重建 scratch。
2. `host_pacing_win.cpp` `host_maybe_reinit_ring`：prefetch 槽尺寸 pool（`h.mv_pool/dep_pool`）
   仍是旧槽尺寸；下一批用新槽尺寸 box 拷入 ⇒ 越界 `CopyTextureRegion`。已在重排版时重建
   pool（`[host] prefetch pools rebuilt: ok (2 x WxH slot-size)`）。

**复现台结果**（harness 30Hz/30 批·s⁻¹，WGC lane1，warmup 30s + 运行 20–24s）
- `ds_dyn_mv_sizes`：尺寸循环 4K→2560x1440→2227x1253→4K 每 2s 一次，consumer
  `ring re-init (producer re-layout)` + `prefetch pools rebuilt` 每次成功，**无 device removed /
  Execute FAILED**，稳态窗 pair2 100%、marker ok=600/0；`out_real≈90`（re-layout 期间
  producer 不发布 → 1X，属重排代价；稳态段 `out_decl≈120`）。
- `ds_dyn_mv_pf1_lane1`（PF_THREAD=1 + lowlat）：同上，worker 线程重开 ring 与 presenter
  互斥正常，0 设备移除。
- `ds_dyn_colour_out`（输出 4K↔2K）：`[wgc] item size changed 2560x1440 ↔ 3840x2160:
  recreate capture pool/session` + `[colour] source size ... (sink kept 3840x2160)` 各 8 次，
  无设备移除；marker ok=295/fail=5（切换瞬态），pair2 93%。
- 异常场景（同样 0 设备移除/0 Execute FAILED）：
  - `ds_dyn_mixed_pf1`（输出 4K→2K + MV/DP 3840→2560→2227 同时变 + PF_THREAD=1）：ring/PF/WGC/颜色
    重建同时发生仍稳定，pair2 100%、marker ok=295/fail=5。
  - `ds_drop_mv_every`（每 7 帧无 MV）：无崩溃，pair2 100%、marker ok=300/0、out_real≈94.8。
  - `ds_dyn_mismatch`（4K 匹配→2560/2227 不一致→恢复）：不一致段 producer 拒绝记录 → consumer
    1X（`pub stall`），恢复后 ring re-init + FG 恢复；pair2 100%、marker ok=300/0。
  - `ds_no_mv` / `ds_no_depth` / `ds_mvdp_mismatch`（始终无 MV/DP 或尺寸始终不一致）：producer
    始终不布局 → consumer 打印 `xm producer not ready` 后 exit=9 干净退出（安全但不够友好）。
- 完整结果表与观察见 58 文档 §9。

## 7. 仍未完成/风险

- 1X 原子标志 + 全程 120Hz 上限目前仅复现台间接验证，**真机菜单必测**；
- `KSwitchGuard` 真机阈值（up 0.15/down 0.05/stable 8/dwell 1.5s）可能需按实际场景微调；
- 复现台不能复现 CP2077 专属 lag0 重影（目前仅真机可复现，已修）；
- 所有改动未 commit；真机确认后统一提交并更新 CHANGELOG/交接文档。
