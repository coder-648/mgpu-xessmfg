# 96 CP2077 第二轮真机：RT/路追下插值回退 1X 的根因与格式支持（2026-12-27）

> 本轮日志归档：`E:\mgpu_trackb_test\logs\inst2077_live_rt_20261227_0551`
> （对应 05:51 结束的一轮；上一轮崩溃日志在 `logs\inst2077_live_crash_20261227_053951`）

## 1. 本轮正常项（确认上一轮修复有效）

- autolaunch / bound 正常：`fg_governor: autolaunch ... game_pid=15740 job=1`，supervisor
  `bound=1 game_pid=15740`，early spare（21400）→ ACTIVE → present ready；hot spare 30176 复用。
- 切 DLSS 档位正常：`2560x1440 -> 3840x2160` `record: size CHANGE` 后
  `slots: ok canonical=1 codec=1 slots=16 content=3840x2160`（上一轮 `place mv buf fail` /
  `UNSUPPORTED lossless codec slot placement` 不再出现，且无新崩溃包）。
- 稳定期质量：final 4K 段 perf 10s 全部 `out≈119.1~120.0/s decl≈119.8~120.2 k=4 in=30.0`；
  `4X-VERDICT TRUE-4X` 7 次；`pair2 strict` 100%、`pair` marker 100%、`exec stats` 全 ok；
  `fg-data` 只有菜单/FG-off 的 `reason=colour_only` hold（`data_invalid=0 exec_fail=0 degen=0`）。
  多次设置 Apply 引发的 FG off/on、`EvStreamPause/Resume`、`EvFlushHistory`、
  `recovered reason=colour_only -> prev invalidated + cut(2) + self-pair` 均为预期流程。
- 自动 K：`k=2..6` 随负载调整；`SKIP-K` 仅表示 4X 校验在 k≠4 时不做（不是插值失败）。

## 2. RT/路追下的真正异常（日志直接证据）

设置 Apply 后（`producer: swapchain resize` @44393781 → `fg gate enable` @44396406）：
- `prod/xess_mfg_producer.log`：
  `[44396406] UNSUPPORTED: source format is not 32-bit/pixel (wide depth needs a convert pass) ...`
  之后 producer `metrics` 持续 `data(bb=0 mv=0 dp=0 ...) fail(unsup=1)`、`skip(pending=1)`：
  **full record 被拒发**，只发 colour-only（`colour stream(P) ... colour_only=...`）。
- `cons/worker_5276_0_2.log`：
  `FG on` 之后立即 `stream starve -> 1X colour`，`[fg-data] hold reason=colour_only`，
  `1X present: REAL-ONLY`；该 hold 持续 **1763 帧 / 39.25s**，直到下一个设置 Apply
  （44419656 resize / 44422859 gate enable）格式恢复后才
  `[fg-data] recovered reason=colour_only` 并恢复 `present 120`。
- 用户观感即「开光追后插值出问题」（实际退化为 1X/real-only）；日志里没有任何
  MV/DP 配对错误或崩溃。

## 3. 根因

CP2077 在 **Ray Tracing / Path Tracing / Ray Reconstruction** 路径下会改变 SL tag 的
MotionVectors（可能也包括 depth）资源格式。fakerFG 的 SL tag lane（`sl_proxy_win.cpp`）：
- 只在 **MV/Depth 网格不匹配** 或 **已知 wide depth（R32G8X24/D32S8）** 时做深度转换，
  **没有处理 MV 变成 64bpp 格式**（如 `R32G32_FLOAT`、`R16G16B16A16_FLOAT`）的情况；
- producer (`xm_record_win.cpp`) 的 canonical codec 要求 MV/depth 源为 32bpp
  (`R16G16_FLOAT/TYPELESS`、`R32_FLOAT/TYPELESS/UINT`)；收到 64bpp MV 时直接
  `declare_unsupported(kXmUnsupportedCodecFmt)` → 本次日志的 `UNSUPPORTED source format ...`。
- 因此 RT/PT 期间 full record 停产、consumer 进入 `colour_only` hold/1X；
  恢复设置后格式变回 32bpp 才恢复插值。

另发现一个元数据 bug：`xm_record_win.cpp` 的相机有效性判据只看输入 `f->flags`，
没看 `fill_camera_frame()` 写入的 `g_meta.flags`，导致 2077/Wuchang 每个 full 帧都带
`kFrameCameraFallback`（日志 `camera_fb=3838` 实为全部 full 帧）；相机块实际有效。

## 4. 修复（已构建/部署）

- `src/shim/sl_proxy_win.cpp`：
  - 新增 `MvConvert`：把 `R32G32_FLOAT` / `R16G16B16A16_FLOAT(TYPELESS)` /
    `R32G32B32A32_FLOAT(TYPELESS)` 的 MV 通过 compute 转成 `R16G16_FLOAT`（32bpp），
    供 producer canonical codec 使用；新增 CSO `shaders/mv_to_rg16.cso` /
    `shaders/mv4_to_rg16.cso`（`shaders/mv_to_rg16.hlsl` / `mv4_to_rg16.hlsl`）。
  - 新增格式诊断日志 `sl: lane formats mv=%ux%u fmt=%u depth=%ux%u fmt=%u`（格式变化时打印）；
    `sl: MV/depth unified ...` 增加 `mvconv=` 字段。
  - 注意：当前对 4 通道 MV 取 `.xy`；若后续确认 Path Tracing 使用 3D MV
    (`sl::Constants::motionVectors3D=eTrue`)，需再做 3D→2D 投影（见 §6）。
- `src/transport/xm_record_win.cpp`：
  - 32bpp 格式拒绝时打印 `record: unsupported source format mv=.. fmt=.. depth=.. fmt=..`；
  - 格式恢复后清除 control block 的 `unsupported/unsupported_reason`（避免残留）；
  - 相机判据修正：`fill_camera_frame()` 只填矩阵、不填 camera_right/up/fwd；`g_meta.flags`
    只贡献 `HAS_MATRIX`（三轴仍只认 `f->flags`/cam_basis），否则会误判 `camera_invalid` 导致
    DataHold1X 全程 1X（已在 06:0x 一轮真机中出现并即时修复）。
- `CMakeLists.txt` / shaders：加入两个新 CSO；`deploy_2077_inst.bat` 改为复制
  `bin\shaders\*.cso`（之前只复制 `fr_*.cso`，新 CSO 不会自动过去；已手工同步到 2077）。
- 新构建与部署（2026-12-27）：
  - `fakerFG.dll/dxgi.dll/nvngx_dlssg.dll = 2d5fefa6ff87d13a5ed212eeb7880d0f`
  - `xess_mfg_producer.dll = 5d29b3dae26c03c744f3343fc28dafaa`（含 camera_invalid 回归修复）
  - `bin\mgpu_vrr_host.exe = d323512bdb5e2788db1bb759bee12ef6`（未改）
  - 2077 `shaders\mv_to_rg16.cso`、`mv4_to_rg16.cso` 已部署；
  - 2077 preflight：**RESULT: OK**。

## 5. 复测要点

1. 继续用 `start_2077_live.bat` 配置的 2077 ini；Steam 启动游戏，进入存档；
2. 正常（RT off）确认稳定 120/4X；**开启 Ray Tracing**（以及单独测试 Path Tracing / Ray
   Reconstruction 开关）各停留 ≥10s；
3. 预期：
   - `prod/fakerFG.log` 出现 `sl: lane formats ...`，若 MV 为 64bpp 会出现
     `sl: MV format convert ready` 且 `sl: MV/depth unified ... mvconv=1`；
   - `xess_mfg_producer.log` **不再出现** `record: unsupported source format` /
     `UNSUPPORTED: source format...`；`fail(unsup=0)`、`pub=1 skip(pending=0)`；
   - consumer 不出现 `stream starve`/长 `colour_only hold`；`k=4 out≈120`、`TRUE-4X`；
   - 无崩溃包；
4. 若仍失败，把新日志的 `sl: lane formats` / `record: unsupported source format` 行发回，
   可直接确定真实格式（若 `sl::Constants.motionVectors3D=1` 则进入 §6 的 3D MV 支持）。

## 6. 若确认是 3D MV / Ray Reconstruction 的后续工作

- 3D MV（`motionVectors3D=eTrue`）通常在 4 通道里给世界/相机空间位移；XeFG 需要 2D
  屏幕空间速度，需用当前/上一帧 clip 矩阵 + depth 做重投影得到 2D 速度（不能只取 .xy）。
- 若 RR 使用自己的 MV/depth（与 DLSS-G tag 不同），需按 feature/context 区分来源或改用
  RR 的输入资源；先通过 `MGPU_DATASET_DUMP=1` 对比 RT on/off 的帧元数据再定方案。

## 7. 第三轮真机（DLAA → 性能 RT → 性能 PT → 性能 RT → DLAA）分析

日志归档：`logs\inst2077_live_pt_20261227_0610`（对应 06:10 结束的一轮）。
- **格式修复生效**：性能档（RT/PT）`sl: lane formats mv=1920x1080 fmt=10 depth=fmt39`，
  `sl: MV format convert ready` + `mvconv=1`，producer 无 `UNSUPPORTED source format`；
  pair2/marker 100%、exec fail=0、无崩溃；性能 RT 阶段正常。
- **PT 阶段识别**：worker `sl_raw tag_mask` 从 `0x2000001F` 变为 `0x2000419F`（新增
  Albedo=7 / SpecularAlbedo=8 / NormalRoughness=14，即 **Ray Reconstruction 生效**，
  路径追踪自动走 DLSS RR），时间点对应 PT 切换（日志 line 2229 / t≈45575.3）。
- **PT 开始时画面错乱（过渡期）**：t≈45573–45575 有 `EvStreamPause/Resume` +
  `EvFlushHistory` + 两次 `history reset` + `recovered colour_only -> self-pair`；
  同时帧时间从 25ms 跳到 41.7ms（40→24fps），auto-K 在 ~2s 内 `3→5→4→5→6`；
  首个 perf 窗口 `out=78.7/s decl=150.9/s rpp=1.75`、`real_at_present≈182ms`、
  `take max=88ms`——历史复位 + K 重选 + 延迟抖动叠加，随后稳定到 120/s。
- **PT 持续期间的抖动/伪影线索**：
  1. **K 高频振荡**：`set_k 5↔6` / `5↔4` 共 ~14 次（2255/2355/2385/2413/2477/2539/
     2570/2584/2718/3151/3219/3266/3752…），real 帧周期在 33.3/41.7/50ms 间跳，
     `pacer: k=` 同步变化；k=5/6 时 `4X-VERDICT` 多为 `SKIP-K`（仅在 k=4 出现一次
     TRUE-4X @2624），插值验证覆盖不足。
  2. **高延迟/输入不平滑**：PT 段 `real_at_present` 155–202ms（RT 段 ~86ms 级），
     `[colour] stream(C) age_ms` 90–125ms（max 141ms），`take` 尖峰 59–88ms，
     `present` 41–50ms；输出仍 120/s、rpp=1.00，但帧间输入节奏抖动会被 XeFG 放大成
     抖动/伪影。
  3. **RR/PT 语义未被单独处理**：`tag_mask=0x419F` 表明 RR 生效，但 SL lane 只取
     MV/Depth/HUDless/Colour，忽略 Albedo/SpecularAlbedo/NormalRoughness；MV 仍是
     RGBA16F(1920x1080) 且转换只取 `.xy`。若 PT 打开 `motionVectors3D`（当前日志未打印），
     XY 不是屏幕空间速度，会持续产生偶发插值伪影；需补 `mv3d` 日志/3D→2D 重投影。
- 后续建议：
  1. 在 `sl_proxy` 的 `sl: lane formats` / constants 日志补 `motionVectors3D/orthographic`
     与 tag_mask；必要时开启 `MGPU_SL_MV_PROBE=1`/`MGPU_DATASET_DUMP=1` 对比 PT 帧；
  2. RR 模式切换（tag_mask 0x1F↔0x419F）时显式触发 history reset（避免跨 RR/非 RR 历史）；
  3. PT/高负载下给 k 加 dwell/hysteresis（避免 5↔6 振荡；A/B: `MGPU_K_CEIL_DOWN_BLOCK=1`
     或增大 down/up dwell）；
  4. 若 `motionVectors3D=1`：按当前/上一帧 clip+depth 做 3D→2D 重投影，再喂 XeFG。

## 8. 2026-12-27 迭代：PT/RR 诊断 + RR 切换复位 + K dwell（已构建）

- **诊断**（`sl_proxy_win.cpp`）：`sl: lane formats ... mv3d=%u ortho=%u tags=0x%X`
  （`motionVectors3D` / `orthographic` / tag_mask）；PT 日志可直接确认是否 3D MV。
- **RR 切换复位**：`slraw_note_tag` 首次见到 RR tags（Albedo=7 / SpecularAlbedo=8 /
  NormalRoughness=14）→ `sl: RR tags detected ... -> request history reset`，下一帧给
  `MGPU_FG_FRAME_RESET_HISTORY`；`host_present_win.cpp` own/library 两处补齐
  `fm.flags & kFrameResetHistory → kconsts.reset_history`（之前 own 路径漏了），
  own presenter 会 `host reset_history -> forced scene-cut + self-pair`。
- **K dwell/hysteresis**（`k_ceiling.h` + `host_present_win.cpp`）：新增
  `MGPU_K_CEIL_DWELL_UP_MS` / `MGPU_K_CEIL_DWELL_DOWN_MS`（默认 0 保持旧行为）；
  `cons_2077_launch.bat` 对 2077 live 设置 UP=2000 / DOWN=1500 ms，抑制 PT 下 k=5↔6
  高频振荡及 33/41.7/50ms 周期抖动；`dwell_up_ms` 作用于所有升档分支。
- 构建/部署 md5：
  - `fakerFG.dll/dxgi/nvngx_dlssg = 9ba822202c402db9c5990818ef4b299f`
  - `xess_mfg_producer.dll = 5d29b3dae26c03c744f3343fc28dafaa`（未改）
  - `bin\mgpu_vrr_host.exe = e3ce6545fd4b03480c85be00ab9b2041`（dwell + reset 传播）
  - `cons_2077_launch.bat`（root/bench/src 镜像）已更新；2077 preflight **OK**。
- 复测预期：PT 切换时 faker 出现 `RR tags detected`，worker 出现 `[own] host reset_history
  -> forced scene-cut (1 batch) + self-pair`（一次）；PT 段 `set_k 5↔6` 频率显著降低；
  `sl: lane formats` 显示 `mv3d=0/1` 作为后续 3D MV 判断依据。


## 9. 第四轮真机（RR 复位 + dwell + mv3d 诊断）验证分析

日志归档：`logs\inst2077_live_rrfix_20261227_0622`（06:22 结束，game_pid=30392，
worker 28548 会话 sid=1803550722，hot spare 23028 未接管）。无新崩溃包、无残留进程。

### 9.1 三项修改均生效
1. **mv3d 诊断**：PT 阶段
   `sl: lane formats mv=1920x1080 fmt=10 depth=1920x1080 fmt=39 mv3d=0 ortho=0 tags=0x2000419F`
   → **PT 不使用 3D 运动矢量**，是 2D 屏幕空间速度；无需 3D→2D 重投影。
   RR tags 在切 RT（性能 pt→性能 rt）和 DLAA（epoch 12，3840x2160）后仍保持 `0x419F`，
   说明 DLSS Ray Reconstruction 开关一直开着（非 PT 阶段也带 Albedo/NormalRoughness）。
2. **RR 切换复位**：faker 在进入 PT（epoch=8）首次见到 RR tags 时打
   `sl: RR tags detected (Albedo/NormalRoughness) -> request history reset`（整轮 1 次）；
   worker 在 PT resume（t=46333421）出现
   `[own] host reset_history -> forced scene-cut (1 batch) + self-pair`（1 次），
   跨 RR/非 RR 的历史污染问题已按预期处理。
3. **K dwell**：PT 稳态（t=46342687 → 46421390，**78.7 s**）`set_k` 变更 **0 次**，
   恒定 k=5 / 41.67ms / out=120.0/s；上一轮同段 14 次 `set_k 5↔6` 的振荡消失。

### 9.2 PT 稳态质量（k=5）
- `[perf] 10s` 稳定窗口：`out=120.0/s decl=120.0 k=5 in=24.0`，`present=40.8–41.5ms`，
  `starve=0 drainfail=0 pairmiss=0`；`rate`: `out_meas p50=120.0 / flip p50=120.0 /
  rpp=1.00 / ivp50=41.65 / ivmax=41.66`（节拍整齐）。
- 正确性：`pair2 strict 100.00%`、`[pair] marker 100.00%`、`exec stats ok=fail 0`、
  `data_invalid=0 exec_fail=0 degen=0 camera_fb=0`、无 `UNSUPPORTED`；
  `cap` 计数 `HeldAtC Hold 79 / Starved Hold 2 / Free Hold 4`（不再频繁饥饿）。
- 延迟比上一轮明显改善：`real_at_present ≈ 86–91 ms`（上一轮 155–202ms）、
  `wgc_cap ≈ 40ms`、`[colour] age_ms p50=22ms, max 94ms`（上一轮 90–125/141）。

### 9.3 仍存在的问题（对应「PT 开始错乱 + 持续偶发抖动/伪影」）
1. **PT 入口假降档仍会发生**（唯一错误决策）：
   - t=46338444：`down 5→4`，日志 `Ftail=42.2 gpu90=23.7/27.8 prod=0.55`；
     `cand*Ftail = 4*42.2 = 168.8 ≥ 120*1.03` 被接受；
   - 1.1s 后 t=46339540：`verify` 失败（`out` 掉到 96.3）→ `undo 4→5`；
   - 0.9s 后 t=46340469：`under` → 升 k=6（present 50ms）；t=46343660 `down 6→5`；
   - 结果 PT 最初 ~9s 内节拍 41.67→33.33→41.67→50→41.67ms 连续跳变，
     叠加进场 pause（7.15s）/history reset/self-pair，正是“开始时画面错乱/抖动”的日志形态。
   - **根因**：`capFrameMs` 在限帧器压住（`wait_high`）时回退到
     `gpu_busy_p90 + prod_cost`，PT 下只有 ~24ms，而实际帧周期 41.7ms（缺的部分在
     限帧等待/异步 RT 队列），`Ftail` 被高估 ~1.75×（显示 42.2fps，实际 24fps）。
     DLAA 首段同类：`Ftail=38.5 / gpu90=25.9` 而下 5→4 后 undo（out 掉到 96）。
   - **建议**：`Feed()` 里做上限钳制——当 `h.sync->cap.period_p50_us` 有效时
     `cap_ms = max(cap_ms_from_gpu_busy, period_p50_ms)`，或令
     `Ftail_eff = min(Ftail, 1000/period_p50)`；这样 PT 供给=24fps，
     `4*24=96 < 123.6` → 不会误降 k=4。另可给 `undo` 之后的“立即再升”加 dwell，
     避免 `down→undo→up→down` 四连跳（现在 undo 不更新 `lastChangeMs_`）。
2. **PT 内的两次 1X 窗口（~8s / ~7s）**：不是 bug——是游戏自己调用
   `sl: fake DLSS-G SetOptions mode=0`（`fg_governor: FG off ... -> 1X`，epoch 9/11），
   对应打开设置菜单（`in` 从 24 跳到 61fps、`[fg-data] hold reason=colour_only`
   frames=452/539、恢复时 `recovered -> self-pair`，`EvStreamPause reason=1`）。
   视觉上是菜单 1X + 恢复清零，属预期；但两次 eOff/eOn 与 PT 的 pause 叠加会放大
   “偶发抖动”的主观感受。
3. **PT 段 4X 校验覆盖不足**：k=5/6 时 `4X-VERDICT` 全是 `SKIP-K`（仅入口 k=4 那次
   `TRUE-4X` 1 次、`STATIC-PAIR` 1 次）。插值正确性在 PT 稳态只能靠 pair2/marker
   100% + exec fail=0 间接佐证；若要定位“偶发伪影”，建议让 4X-CHECK 支持 k=5
   （等分点 1/5…4/5）或在 PT 下临时把 `MGPU_K_CEIL_BAND_HI` 放宽以做 k=4 对照。
4. **延迟尖峰**：`take max` 50–119ms（10/77 窗口 >50ms）、`[fg-data] recovered` 后
   `wgc_cap` 峰值 63–94ms、colour `age_max` 94ms。输出节拍未破，但尖峰时刻
   插值帧会用到较旧的颜色，是伪影/拖影的候选来源；与 RR 的 PT 渲染耗时波动
   （`render_ms` 41.25–49.94ms，k=5 只留 41.67ms 预算）相关。
5. 退出：末尾 `[wd] main loop stuck 1500ms stage=pacing` + `EvStreamPause`，随后
   游戏进程退出、Job 回收 S/worker，无残留（预期）。

### 9.4 结论
- mv3d=0 → **不需要 3D 重投影**；RR 历史复位与 K dwell 都已生效，PT 稳态 120/5X
  长稳（78.7s 零切换），延迟比上一轮下降约一半。
- 剩余“抖动/伪影”的确定性根因是 **PT 入口 `Ftail` 高估导致的 5→4→5→6→5 假降档链**，
  修法是给供给估计加 `cap period` 上界（或 undo 后加 dwell）；其余为游戏菜单 eOff
  引起的 1X 窗口与 PT 延迟尖峰，属可解释现象。



## 10. 2026-12-27 第二轮迭代：PT 假降档修复 + k=5 在复现台验证

### 10.1 修复 1：供给估计用捕获周期钳制 + undo 计入 dwell
- `k_ceiling.h`
  - `Input` 新增 `capPeriodMs`（producer 捕获周期 p50）；`Feed()` 里
    `if (capPeriodMs>0.5 && (sup_ms<=0.5 || sup_ms<capPeriodMs)) sup_ms=capPeriodMs;`
    → 供给 fps 硬上界 = 1000/捕获周期（PT：钳到 24fps，`4*24=96 < 116*1.03` → 不再误降 k=4）。
  - 降档 verify 失败 `undo` 时也记 `lastChangeMs_ = now`（撤销算一次 k 变更），
    `dwell_up_ms` 门控紧随的 `under/slipfast/proactive` 升档，消除 PT 入口
    `5→4→5→6→5` 四连跳。
- `host_present_win.cpp`：从 `h.sync->cap.period_p50_us` 取 `cap_period_ms` 填
  `in.capPeriodMs`；`k_ceil_request` / `k_ceil_state` 日志追加 `cap_per=%.2f`（真机复核用）。
  保留原 `cap_ms` 计算不变（`s_fake_cap_fps`/probe 覆盖逻辑不动）。
- 单测（`tests/test_k_ceiling.cpp`）：新增 T37（PT 场景：gpu-busy 回退 23.7+0.55ms + 无钳制→5→4
  假降档；capPeriod=41.67→保持 k=5、Ftail≤25；60fps 反向仍允许降档）与 T38（undo 后
  dwell_up=2s 内不得升档，实测 tUp6-tUndo≥2000ms）。`test_k_ceiling` **147 passed / 0 failed**；
  `test_fg_data_validity` PASS。

### 10.2 修复 2（复现台暴露）：HAS_CAMERA flag-only 误判 camera_invalid
- `xm_record_win.cpp`：`vf.has_camera = cam_basis`（三轴实际存在才算相机）。
  背景：PBZ 复现台的 dataset meta 只置 `kFrameHasCamera` flag、三轴为 0（相机走矩阵）→
  旧判据进三轴非退化检查 → 全程 `camera_invalid` → `DataHold1X`（bench out=24、k 锁死）。
  纯 flag + 零三轴现在走 `has_matrix`（有效）或 `camera_fallback`（良性计数），与真机一致
  （2077/Wuchang 的 SL camera basis 非零 → `cam_basis=1`，行为不变）。

### 10.3 修复 3：4X-CHECK 支持 k=5（复现台可直接验）
- `own_presenter_win.cpp` DiagReadback：新增 `OFF_OUT3 = 0x24000`（diagBuf 10×16KB 正好），
  `diagK>=5` 才拷贝 out3（k<5 状态不确定，避免非法 barrier）；读回新增
  `out2-out3` / `out3-real`（k<5 打印 `-1.0(0)` 占位）；`k==5` 判 `TRUE-5X/NOT-5X`
  （4 个相邻差都需 >阈值），`NOT-5X` 的退化计数同样按 4 帧全等判定；k=4 逻辑不变。

### 10.4 复现台（PBZ 重放）实测
命令（Windows）：
```
python bench\perf\run_pbz_replay_win.py --data E:\mgpu_dataset\pbz_slraw_20261221_052643 ^
  --raw-sl 0 --tag k5_diag --duration 18 --fg-k 5 --hz 24 ^
  --extra MGPU_OWN_DIAG=1 --extra MGPU_PRESENT_OWNER_K=5
```
（注意：`cons_base.bat` 默认把 `MGPU_PRESENT_OWNER_K` 设 4 → 不显式传 5 会被锁成 k=4。）
- **k=5（`logs\pbz_replay\k5_diag`）**：`PRESENT_OWNER=ours -> k locked to 5`；
  `4X-VERDICT: TRUE-5X`（out0/out1/out2/out3 相邻 MAD 22–25、像素 3000+，两次采样一致）；
  `pair2/marker 100%`、`[perf] 10s out=110.3–120.0 k=5 in=24 present≈41.5–41.9ms
  starve/drainfail/pairmiss=0`；无 `camera_invalid`。
- **k=4 对照（`logs\pbz_replay\k4_diag`）**：`TRUE-4X` 正常，out3 字段打印 `-1.0(0)`，无回归。

### 10.5 构建/部署（md5）
- `xess_mfg_producer.dll = 79d1443732aa1037a3849af6bb9348da`（bin / 2077 bin\x64 一致）
- `bin\mgpu_vrr_host.exe = 1e0cbb71ab8bb76a1eed849fe8e4ac81`（bin / 2077 一致）
- `fakerFG.dll/dxgi/nvngx_dlssg = 9ba822202c402db9c5990818ef4b299f`（未改）
- 2077 preflight（`--game-dir /mnt/e/.../bin/x64`）：**RESULT: OK**
- 复现台日志：`logs\pbz_replay\k5_diag`（最终一轮，TRUE-5X）、`logs\pbz_replay\k4_diag`
  （k=4 对照）。


## 11. 2026-12-27 第四轮真机：k 比预期高一档 → capPeriod 钳制过度（tick 钉住）

日志归档：`logs\inst2077_live_kclamp_20261227_0645`（06:45 结束，game_pid=20768，
worker 27368 会话 sid=301989890）。本轮画面正常、无崩溃/残留；用户反馈
「应该 k=4 的场景 k=5（甚至 k=6）」——上一轮新加的 `capPeriodMs` 钳制过度导致。

### 11.1 现象与日志证据
- DLAA 起手 k=4 稳定：`in=30 out=120 k=4 Ftail=37.8 cap_per=24.88`（正常）。
- t=47640843：一次菜单/恢复的短暂欠供（`cap: Starved Hold ... in=20.0 out=86.8`、
  `rate in=20 out_meas=86.8 rpp=1.35`）→ `warmjump` 4→5（当时合理）；
- 此后 k=5 稳态：`rate in=24 out_meas=120 k=5 band=[2,4] OVER_SUPPLY`（**pacer 说 k=4 就够**），
  但 `set_k` 再无变化；`k_ceil_state` 显示 `cap_per=41.57`（≈ k·1000/120 = 5 的 tick）。
- 用户误选 DLSS+RT / 菜单高负载段：k 升到 6（`in=20 out=120 k=6 band=[2,4]`），
  回到 DLAA（47764 后 ring re-init 到 3840x2160）仍停在 k=6，`in=20 out=119.8`。
- 根因：`cap_period_ms = cap.period_p50` 在限帧器压住时等于 **tick (=k·1000/C)**：
  k=5 → 41.57ms（24fps），k=6 → 50.09ms（20fps）。上一轮 `Feed()` 无条件下钳
  `sup_ms = max(sup_ms, capPeriodMs)` → `Ftail = 1000/41.57 = 24.0` →
  `4*24=96 < 116*1.03=119.5` → `supplyOk` 永远 false → **k 只能升不能降**（卡上一档/两档）。
  DLAA 原生 30fps、k=4 就够，却被 tick 钳成 24fps。

### 11.2 修复（host 只在"未钉住"时给 capPeriod）
`host_present_win.cpp`：
```cpp
const double per = cap.period_p50_ms;
const double tick_ms = k * 1000.0 / panel_hz;      // k=h.fg_k（当前档）
if (!(tick_ms > 1.0) || per > tick_ms * 1.02) cap_period_ms = per;   // 只有比 tick 慢才是真供给上界
```
- `per ≈ tick`（限帧器钉住）→ period 只反映 tick、不含原生速度 → 不传给 selector
  （`capPeriodMs=0`），供给仍走 gpu-busy/probe → DLAA k=5/6 可正常降回 4。
- `per > tick·1.02`（游戏比 tick 慢、未被限帧器压住）→ period 是真实上界，继续钳制
  （保留 PT 慢负载下防假降档的意义）。
- selector 侧 `Feed()` 的钳制逻辑、undo dwell 不变；`k_ceil_state` 继续打印 `cap_per`
  （此时 `cap_per=0.00` 就代表"tick 钉住、未参与钳制"）。

### 11.3 备注
- 本轮 `warmjump 4→5` 由真实短暂欠供触发（in=20/out=86.8），并非误触发；修复后
  约 dwell_down(1.5s)+verify 后会回到 4（`band=[2,4]` 也证实 k=4 足够）。
- PT 下 k=5 若 `per≈tick`（原生 24fps 正好=tick）则不会钳制，可能出现一次
  `5→4 verify 失败→undo`（约 1s，undo 后 dwell_up=2s 不再连锁到 6），与 0622 轮一致。

### 11.4 构建
- `bin\mgpu_vrr_host.exe = e67482013f5fb71beb7ffc04c4811b10`（bin / 2077 一致）
- `xess_mfg_producer.dll = 79d1443732aa1037a3849af6bb9348da`（未改）
- `fakerFG.dll/dxgi/nvngx_dlssg = 9ba822202c402db9c5990818ef4b299f`（未改）
- 2077 preflight：**RESULT: OK**；单测 `test_k_ceiling` 147 passed / 0 failed。




## 12. 2026-12-27 第五轮真机：k 降下去马上弹回（5↔4 反复振荡）

日志归档：`logs\inst2077_live_kosc_20261227_0651`（06:51 结束，worker 23084，
会话 sid 稳定、**无档位切换**）。用户反馈：显卡余量先高后低、k 降下去短暂片刻又上去。

### 12.1 根因：capPeriod 钳制放进了供给窗 → underCap 误升档
日志（`cons/events_consumer.csv`）11 组完全相同的循环：
```
k=5 steady → down 5→4 (Ftail=42.4 out=120.1 cap_per=0.00，正确)
→ k=4 accept (cap_per=40.15)
→ up 4→5 trigger=under Ftail=24.9 out=120.0 cap_per=40.08   ← 误升！
```
- k=4 时 `[host] rate`: `in=30.0 out_meas=119.9 out_decl=149.9 band=[2,4] k=4`（**k=4 足够**）；
- 但 `cap.period_p50` 在 k=4 仍读出 ~40ms（DfSync 统计滞后/口径：k=5 期 41.6ms 的尾值，
  > tick 33.3×1.02 → host 传了 cap_per），第 11.2 节把 `capPeriodMs` 无条件下钳进
  `sup_` 供给窗 → `Ftail=1000/40.1=24.9` → `underCap = 4*24.9 < 116*0.98` 成立 →
  2 批后 `under` 又把 k 拉回 5；再 dwell_down 1.5s 降回 4 → 无限循环（周期 ~10s）。
- 上一轮（0645）是"降不下去"，这一轮放开 tick 门控后变成"降了马上弹回"，
  两者都是同一个设计错误：**capPeriod 不该进入供给窗影响升档**。

### 12.2 修复（k_ceiling.h，第三版）
- `Feed()`：**移除** `sup_ms = max(sup_ms, capPeriodMs)`（供给窗只放真实测量）；
- 降档判定（Steady `2) 降档候选`）内单独用捕获周期当上界：
  ```cpp
  const double ftDown = (in.capPeriodMs > 0.5) ? std::min(ft, 1000.0 / in.capPeriodMs) : ft;
  const bool supplyOk = supplyValid && (cand * ftDown >= target * (1.0 + cfg_.eps_down));
  ```
  → 只拦"假降档"（PT 5→4），不影响 `under/underCap` 升档判据。
- `Input.capPeriodMs` 注释、`host_present_win.cpp` 的 tick 门控（per≈tick 传 0）保留。
- 单测：T37 更新（供给窗 Ftail 保持 ~42、仅降档被拦）；新增 **T39**（k=4 + gpu-busy 回退 23.5+1.02ms
  + capPeriod=40.4：600 批内保持 k=4，不升 5、不降 3，Ftail>35）。`test_k_ceiling`
  **150 passed / 0 failed**；`test_k_band_vsync` 72/0。

### 12.3 预期复测现象
- DLAA 正常场景：k=4 稳定；`k_ceil_state` 里 k=4 时 `cap_per≈40` 但不再出现
  `trigger=under` 的 4→5；只在真正丢帧/欠供（out<114.8 或 starved）时才升档。
- PT 稳态仍 k=5；k=5→4 假降档若发生（原生 24fps）由 `ftDown`/verify 兜底，不会连锁。
- 构建：`bin\mgpu_vrr_host.exe = 8f1658c48ccdaa3174567b6f5a7941ff`（bin / 2077 一致）；
  其余 DLL 未改；2077 preflight **RESULT: OK**。




## 13. 2026-12-27 第六轮真机：决定回归原有 k 处理（撤销 PT 专项 k 调参）

日志归档：`logs\inst2077_live_ptrevert_20261227_0700`（07:00 结束，worker 17148）。
用户反馈：本轮唯一问题是切到性能 PT 瞬间仍有片刻抖动/伪影（压力过大时的结构性现象，
**定位为正常现象、不再特判**）；而 PT 回性能 RT / 切 DLAA 后出现 k 降档异常
（`4→3` 后被 `margin` 拉回 4、随后 `under` 拉到 5）。结论：对 PT 的 k 专项处理
（dwell_up / undo-dwell / capPeriod 钳制）牵连了全局自动 k，**回归原有 k 处理**。

### 13.1 本轮日志要点（佐证）
- DLAA 起手正常：`4→2→3→4→5`；`down 4→3`、`down 5→4` 均正常收敛。
- 48617390 ring re-init 4K→1080p（性能 RT）：`3→4`(warmjump) → `4→3`(down) → k=3 稳。
- 48643703 `host reset_history`（RR/PT 进入）：`3→5`(warmjump, out=76.5) →
  `5→4`(down) → **`4→5`(undo, out=96.6)**（PT 原生 24fps，k=4 撑不住，verify 失败撤销）。
- 48692593 ring re-init 1080p→4K（回 DLAA）：`5→4`(down) → `4→3`(down, accept) →
  2.2s 后 `3→4`(**up trigger=margin**, exec=25.12 > 0.97×25.86) →
  `4→5`(**up trigger=under**, out=104.4)。
- 即：PT 段的 `verify 失败→undo` 与后续 `margin/under` 触发叠加，观感就是
  “PT 后 k 降档异常”；而 PT 前段本身（warmjump/verify/undo）是压力过大时的正常行为。

### 13.2 撤销内容（K 处理回归到 0610/原有逻辑）
- `k_ceiling.h`
  - 删除 `Config.dwell_up_ms`、成员 `lastChangeMs_`、`upDwellOk` 及其 4 处门控
    （slipfast / warmjump / under / proactive 恢复原有的每批立即判定）；
  - 删除 `BeginChange/undo/layoutReset/Freeze 退出` 里的 `lastChangeMs_` 维护；
  - 删除 `Input.capPeriodMs` 及 `Feed()` 注释、降档里的 `ftDown` 上界
    （`supplyOk` 恢复 `cand * ft >= target*(1+eps_down)`）；
  - `BeginChange` 恢复原样（仅记录 oldK_/curK_/state）。
- `host_present_win.cpp`
  - 删除 `MGPU_K_CEIL_DWELL_UP_MS` / `_DOWN_MS` 两个 env 读取；
  - 删除 `cap_period_ms` 计算、`in.capPeriodMs` 赋值、`k_ceil_*` 日志里的 `cap_per=` 字段
    （恢复原日志格式 `... prod=%.2f probe=%.1f` / `band=%.1f-%.1f`）。
- `cons_2077_launch.bat`（root / bench\perf / src 镜像 / 本地 tools 四处）：
  删除 `MGPU_K_CEIL_DWELL_UP_MS=2000` / `_DOWN_MS=1500` 三行（含注释）。
- `tests/test_k_ceiling.cpp`：删除 T37/T38/T39 与 Sim 的 prodCost/capPeriod 扩展参数
  （回到 137 项原始用例，**137 passed / 0 failed**）。
- 保留（与 k 调参无关的成果）：mv3d/ortho/tags 诊断、RR 切换 history reset（faker→host）、
  4X-CHECK 扩展 k=5（`TRUE-5X/NOT-5X`，复现台已验证）、`xm_record` 的 `has_camera=cam_basis`
  （复现台 camera_invalid 修复）、camera 矩阵有效性校验、数据有效性/DataHold 等。

### 13.3 构建与预期
- `bin\mgpu_vrr_host.exe = c01067bed2a458d0277d17fee37b31ec`（bin / 2077 一致）
- `xess_mfg_producer.dll = 79d1443732aa1037a3849af6bb9348da`（未改）
- `fakerFG/dxgi/nvngx_dlssg = 9ba822202c402db9c5990818ef4b299f`（未改）
- 2077 preflight：**RESULT: OK**。
- 预期：DLAA/RT 的 k 升降回到原有节奏（无 dwell_up 延迟、无 capPeriod 干预、undo 不额外
  重置）；PT 入口 `3→5→4→undo`（或 5→4→undo）仍会出现一次，按正常现象接受；
  faker 日志仍保留 `sl: lane formats ... mv3d=0 ortho=0 tags=...` 与 `RR tags detected`。
