# 98 本轮交接：RED（CP2077）+ UE5（Wuchang / PBZ）完成，下一步 UE4 / RE

日期：2026-12-27。本文是**下一对话交接**：汇总本轮所有改动/验证/坑，以及 UE4 与 RE Engine 真机接入的检查清单。
详细过程见 95 / 96 / 97（索引见文末）。

## 1. 当前基线（所有游戏共用，已部署）

| 文件 | md5 | 说明 |
|---|---|---|
| `xess_mfg_producer.dll` | `79d1443732aa1037a3849af6bb9348da` | producer（相机/有效性、layout 等待、格式恢复等） |
| `mgpu_vrr_host.exe` | `d501b1d9d2576d5cf95e67e12ea46bdd` | consumer host/own presenter（4X k=5、exec k 标签、容量表老化） |
| `fakerFG.dll`（= `dxgi.dll` = `nvngx_dlssg.dll`） | `9ba822202c402db9c5990818ef4b299f` | dxgi/SL/NGX shim + FgGovernor（autolaunch、RR reset、MvConvert、SL lane 诊断） |
| `fr_codec.hlsl`（游戏目录） | `6e5ce38f1674b4e34eec1c431e7ada8c` | 来自 `bench\fr_codec.hlsl`；`fr_codec.cfg=1` |
| `shaders\*.cso` | 52 个 | 含 `mv_to_rg16.cso` / `mv4_to_rg16.cso` |

已部署并 preflight OK：`bin\`、CP2077 `E:\SteamLibrary\steamapps\common\Cyberpunk 2077\bin\x64`、
PBZ `F:\steam\steamapps\common\PBZ\platform\steam`（+ `bin\shaders` → PBZ `shaders\`）。
Wuchang 在 `D:\SteamLibrary\steamapps\common\Wuchang Fallen Feathers`。

## 2. 已覆盖引擎与游戏

| 引擎 | 游戏 | 状态 |
|---|---|---|
| REDengine | CP2077（Steam 1091500） | live autolaunch + bound 跑通；切档崩溃修；RT/PT/RR 支持；k 回归原逻辑 |
| UE5 | Wuchang（Fallen Feathers） | live autolaunch + bound + early spare 跑通（docs 89–94），2077/PBZ 复用同框架 |
| UE5 | PBZ（Steam 4115450） | 首轮真机 + k 修复复测通过（k=3 稳定，docs 97） |
| **UE4（下一步）** | 例：`F:\The First Berserker Khazan`（`KZ.exe` → `BBQ\Binaries\Win64\BBQ-Win64-Shipping.exe`，需确认引擎） | 待接入 |
| **RE Engine（下一步）** | 例：`F:\steam\steamapps\common\OnimushaWotS_Demo`（RE Engine，需确认 DLSS/FG 路径） | 待接入 |

## 3. 本轮代码改动（按模块）

### 3.1 fakerFG（`src/shim/sl_proxy_win.cpp` 等，→ `9ba82220…`）
- **RT/PT/RR**：MV 64bpp（`R32G32_FLOAT` / `RGBA16F`）→ `R16G16_FLOAT`（`MvConvert`，CSO `mv_to_rg16` / `mv4_to_rg16`）；
  `sl: lane formats mv=.. fmt=.. depth=.. fmt=.. mv3d=.. ortho=.. tags=0x..` 诊断（CP2077 PT 实测 `mv3d=0` → 2D MV）；
  RR tags（Albedo/SpecularAlbedo/NormalRoughness=0x4180）首次出现 → 下一帧带 `MGPU_FG_FRAME_RESET_HISTORY`。
- **PBZ/UE5 兼容（沿用）**：`MGPU_FAKE_SL_PLAYER=1`（fake SetOptions → `set_game_fg` → governor）、`MGPU_SL_TAG_LANE=1`、`MGPU_STRIP_DLSSG=1` 等。

### 3.2 producer（`xess_mfg_producer.dll`，→ `79d14437…`）
- `xm_record_win.cpp`：FG 数据有效性判定；`record: unsupported source format …` 诊断；**相机判据 `vf.has_camera = cam_basis`**（三轴存在才算），`has_matrix` 单独判（修 PBZ 复现台 `camera_invalid` → DataHold1X）。
- `xm_tx_layout_win.cpp`（docs 95）：re-layout 前等 `g_pmr` fence（`wait_present_marker`），修切 DLSS 档位 `0x887A0006`；3Q fence 全局递增；`CreatePlacedResource` 失败补 `i=/hr=0x…`。

### 3.3 host / own presenter（`mgpu_vrr_host.exe`，→ `d501b1d9…`）
- **4X 诊断**：支持 k=5（diagBuf 增 `OFF_OUT3=0x24000`，k≥5 才拷贝；输出 `out2-out3`/`out3-real`；verdict `TRUE-5X/NOT-5X`；k<5 打印 `-1.0(0)`）。
- **RR reset 传播**：own/library 两处 `fm.flags & kFrameResetHistory → kconsts.reset_history`。
- **exec 遥测（PBZ k 修复）**：gqe 环每槽记 Execute 的 k（`gqeSlotK`→`gqeLastK`），导出 `own_presenter_exec_k()`；`gqe_poll()` 里 `gqExecMs = gqeLastMs`；host 中 `exec_k != in.kApplied` → `in.execMs=0`；env `MGPU_K_CEIL_CONS_AGE_MS`。
- **已撤销（回归原有 k 逻辑）**：`dwell_up_ms / lastChangeMs_ / upDwellOk`、undo 计入 dwell、`capPeriodMs` 钳制（Feed 与 ftDown）、host `MGPU_K_CEIL_DWELL_UP/DOWN_MS`、`cap_period_ms` 与日志 `cap_per=`、`cons_2077_launch.bat` 的 dwell 行。

### 3.4 k selector（`include/mgpu/runtime/k_ceiling.h`）
- 最终 = **原 0610 逻辑 + 一项通用修复**：`Config.cons_max_age_ms`（默认 **15000ms**，0=旧行为；env `MGPU_K_CEIL_CONS_AGE_MS`）；
  容量表样本带时间戳，`ConsP90/ConsSamples` 忽略过期样本（防瞬时高 exec 样本永久锁档）。
- 单测 `tests/test_k_ceiling.cpp`：**144 passed / 0 failed**（含 T40：15s 老化后可 4→3；age=0 对照仍卡 4）。

### 3.5 脚本（E:\mgpu_trackb_test\，镜像 bench\perf / src\tools\perf\win / 本地 tools\perf\win）
- 2077：`prod_2077_live.bat`、`cons_2077_launch.bat`、`start_2077_live.bat`、`stop_2077_live.bat`；`cons_2077.bat` 支持 `NO_KILL/APPEND`。
- PBZ（新增）：`prod_pbz_live.bat`（PBZ auto 生产键 + UE5 SL 兼容 + `FG_BUS/SUP_AUTOLAUNCH/SUP_LAUNCHER` + `logs\instpbz_live\prod`）、
  `cons_pbz_launch.bat`（bound/early/热备 + live consumer env）、`start_pbz_live.bat`、`stop_pbz_live.bat`；`cons_pbz.bat` 支持 `NO_KILL/APPEND`。
- `deploy_pbz_inst.bat` 已覆盖 `bin\shaders\*.cso`（含 mv_to_rg16）；fr_codec.hlsl 用 `bench\fr_codec.hlsl`。

## 4. 本轮真机/复现台验证结果（要点）

### 4.1 CP2077（REDengine）
- 切 DLSS 档位崩溃（`0x887A0006` page fault）：re-layout 漏等 `g_pmr` fence → 已修（docs 95）。
- RT/PT：`sl: lane formats ... mv3d=0 ortho=0 tags=0x2000419F`；`sl: MV format convert ready`；producer 无 `UNSUPPORTED`；性能 RT 正常；PT 阶段 RR 生效并触发一次 history reset。
- PT 入口短暂抖动/伪影（warmjump→down→verify 失败 undo）**定位为压力过大时的正常现象**，不做 PT 特判。
- 最终：k 规则回归原有逻辑（docs 96 §13）；**撤销后未再跑 CP2077 真机回归**（可选待办）。
- 复现台（PBZ raw 重放）：k=5 `4X-VERDICT: TRUE-5X`；k=4 `TRUE-4X`；命令见 docs 96 §10.4（需 `--extra MGPU_PRESENT_OWNER_K=5`）。

### 4.2 PBZ（UE5）
- 首轮（`logs\instpbz_live_kfix_20261227_2041`）：autolaunch/bound/early spare 正常；pair2/marker 100%；4X TRUE-4X×9；k 卡在 4（应可到 3，容量表旧样本 exec 27.11ms 永久否决 k=3）。
- 修复后复测（`logs\instpbz_live_kfix_ok_20261227_2053`）：
  - `k==ceil(116/in)` **142/155**、`k>need` **0**；k=3 共 100 窗（86 窗 in≈40），`out p50=120.0 / p10=119.2`；
    连续 10 个 `[perf] 10s`：`k=3 in=40.0 out=120.0 present=24.7–25.0ms`；`band=[2,2] k=3`；
  - 18 次 set_k 无 undo、无 verify 失败；`[fg-data]` 0 事件；starve 1 次（末尾）；
  - exec 平台值 25.32 / 21.14 / 12.39 / 17.13 / 27.45ms（与 k 无关；高值伴随 work 33→49ms、`nat=0`、`in` 30→16、gap 110ms、`stream starve`）→ 与「着色器编译/加载 CPU 饱和」一致；k 标签 + 15s 老化后不再锁档。

## 5. 踩过的坑（新游戏务必注意）
1. **不要为单场景改 k 全局规则**（PT 的 dwell/capPeriod 曾导致卡高一档、5↔4 振荡、PT 后降档异常）；k 只做通用修复（遥测污染/老化）。
2. **DfSync `cap.period_p50` 在限帧器钉 tick 时等于 `k·1000/C`**，不反映原生速率，不能当供给上界（capPeriod 方案已撤销）。
3. **exec 遥测会被 CPU 饱和/着色器编译拉长**（Execute timestamp 区间含提交停顿）；用于容量表必须带 k 标签 + 超时老化。
4. **4X diag 251 批节流**是为避开 bench 150 帧数据集锁相，不要改 60；k=5 校验用 `OFF_OUT3`。
5. **相机**：`has_camera = cam_basis`（三轴实际存在）；只有 `HAS_CAMERA` flag、三轴 0 时交给 `has_matrix`/`camera_fallback`。
6. **UE5/PBZ 兼容键**：`MGPU_SL_TAG_LANE=1`、`MGPU_FAKE_SL_PLAYER=1`、`MGPU_STRIP_DLSSG=1`、`MGPU_SL_HUDLESS_AS_COLOUR=1`；consumer：`MGPU_FG_LANE=sl`、`MGPU_OWN_DEPTH_INV=1`（UE 反向 Z）、`MGPU_OWN_JITTERED_MV=0`（=1 会让 XeFG Execute 返回 -3）、`MGPU_OWN_DIAG=1`。
7. UE 失焦会 `SetOptions(eOff)`：live 真机保持窗口在前台（`MGPU_NO_FOCUS=1` 仅禁 focus 脚本）。
8. 日志：live 目录 `logs\inst<game>_live\{prod,cons}`；worker 独立日志需 `MGPU_FG_SUP_WORKER_LOG=1`；autolaunch 需 `MGPU_CONS_NO_KILL=1`。
9. Steam 启动不继承 launcher env → 生产配置必须写 `<游戏exe目录>\mgpu_shim.ini`（`pbz_shim_ini.py`）。
10. preflight 用 `python3 inst_2077_report.py preflight <dir> --game-dir <win或/mnt路径> --game-exe <exe>`（WSL 下用 `/mnt/...` 路径）。

## 6. 新游戏接入清单（UE4 / RE Engine）

### 6.1 探测（先做，不改代码）
1. 找游戏 exe 目录 / Steam appid / 渲染 API（D3D12 必需）。
2. 备份并在 exe 目录部署基线：`xess_mfg_producer.dll`、`fakerFG.dll → dxgi.dll / nvngx_dlssg.dll / fakerFG.dll`、`shaders\*.cso`、`fr_codec.hlsl`、`fr_codec.cfg=1`；`bin\mgpu_vrr_host.exe`。
3. 跑一次探针（临时按 UE5 模板写 shim ini，先 `MGPU_FG_LANE=sl`、`MGPU_OWN_DIAG=1`），看：
   - `fakerFG.log`：`sl: lane formats mv=.. fmt=.. depth=.. fmt=.. mv3d=.. ortho=.. tags=0x..`、`sl: fake DLSS-G SetOptions`、`sl: camera view basis=`；
   - producer：`record: unsupported source format …`（MV/DP 是否 64bpp/宽深度 → 可能需新 convert）、`slots: ok`、`[fg-data]`；
   - worker：`[rx] streams`、`[diag3] sl_raw/consts`、`pair2/marker`、`4X-VERDICT`、`[fg-data]` hold reason；
   - 确认 DLSS-G（FG）开关是否走 SL `slDLSSGSetOptions`（RE/UE4 可能走 NGX `nvngx_dlssg` 或只有 DLSS-SR）。
4. 引擎差异键（按探测结果启用）：
   - UE4：预计同 UE5（SL tag lane、`OWN_DEPTH_INV=1`、`OWN_JITTERED_MV=0`、HUDless 可用性）；若 UE4 DXGI flip/全屏行为不同，注意 `MGPU_FORCE_BORDERLESS`。
   - RE Engine：先看 `sl_raw` 的 mv/depth fmt、`inv`；若只有 NGX 路径，fake SL player 可能不生效 → 需 `nvngx` 侧 fake/alias（参考 2077 `nvngx_dlssg.dll = fakerFG.dll` 布置）；DLSS SR 档位动态分辨率会触发 `layout reset`，确认 `slots: ok`。

### 6.2 脚本模板（照 PBZ/2077 复制）
- `prod_<game>_live.bat`：写 `<game>\mgpu_shim.ini` = 该游戏 producer 键（codec/fr_direct/DMA/STREAM_FENCE + 引擎兼容键）+ 总线/autolaunch 键：`MGPU_FG_BUS=1`、`ON_QUIET_MS=600`、`EVIDENCE_TIMEOUT_MS=1500`、`OFF_GRACE_MS=1500`、`STANDBY_TEARDOWN_MS=20000`、`MGPU_FG_SUP_AUTOLAUNCH=1`、`MGPU_FG_SUP_LAUNCHER=E:\mgpu_trackb_test\cons_<game>_launch.bat` + 日志 `logs\inst<game>_live\prod`。
- `cons_<game>_launch.bat <game_pid>`：`FG_BUS/SUP_BOUND/SUP_EARLY/WARM_STANDBY/HOT_STANDBY/BUS_INPROC_RESET/HOST_SECS=0/SUP_WORKER_LOG/NO_FOCUS/CONS_NO_KILL` + 该游戏 consumer env（auto k：`K_CEILING=1 START_K=2 WARMUP=2000`、stream colour、async/stream_exec、`OWN_MAXLAT=4` 等）+ `MGPU_LOG_DIR=logs\inst<game>_live\cons`。
- `start_<game>_live.bat` / `stop_<game>_live.bat`；`cons_<game>.bat` 支持 `MGPU_CONS_NO_KILL/APPEND`。
- 同步到 `bench\perf\`、`src\tools\perf\win\`、本地 `tools\perf\win\`；跑 preflight；`start_<game>_live.bat` 写 ini 后由 Steam 启动游戏验证。

### 6.3 判读标准（沿用本轮）
- 流程：`fg_governor: autolaunch ... job=1`、`bound=1`、early spare 复用、ACTIVE、present ready；退出后 Job 清理、无残留。
- 画质：`pair2/marker 100%`、`exec stats fail=0`、`4X-VERDICT`（k=4 TRUE-4X / k=5 TRUE-5X；k=3/6 SKIP-K 正常）、`[fg-data]` hold 只在菜单/暂停且能 recover。
- k：`k==ceil(116/in)` 占比高、`k>need` 为 0；exec 高值与 `work`/`in` 变化（加载/编译）相关属正常；若卡档先查容量表/遥测污染。

## 7. 待办（下一对话）
1. **UE4 真机**（如 Khazan）：按 §6 接入 + live 脚本 + 探测日志。
2. **RE Engine 真机**（如 Onimusha Demo）：确认 DLSS-G 调用路径（SL vs NGX）、MV/Depth 格式与反向 Z；可能需要新格式转换。
3. 可选：CP2077 在 k 回归后再跑一轮确认（对照 docs 96 §11–13）。
4. 可选：若 exec 异常值仍困扰，可加“异常 exec 样本拒绝”（高 CPU/加载时丢弃样本）；目前靠 k 标签 + 15s 老化已足够。

## 8. 文档索引
- [`94_PRODUCER_AUTOLAUNCH_AND_PROCESS_BINDING_2026-12-27.md`](94_PRODUCER_AUTOLAUNCH_AND_PROCESS_BINDING_2026-12-27.md) —— autolaunch/Job/game_pid 绑定/early spare/worker 日志分离（Wuchang 源头）。
- [`95_CP2077_DLSS_SWITCH_CRASH_ANALYSIS_2026-12-27.md`](95_CP2077_DLSS_SWITCH_CRASH_ANALYSIS_2026-12-27.md) —— CP2077 切档 0x887A0006 崩溃（g_pmr fence）。
- [`96_CP2077_RT_PATH_TRACING_FORMAT_SUPPORT_2026-12-27.md`](96_CP2077_RT_PATH_TRACING_FORMAT_SUPPORT_2026-12-27.md) —— RT/PT 格式、mv3d=0、RR reset、k=5 复现台、k 调参多轮与最终撤销（§13）。
- [`97_PBZ_LIVE_AUTOLAUNCH_2026-12-27.md`](97_PBZ_LIVE_AUTOLAUNCH_2026-12-27.md) —— PBZ live 脚本/部署/首轮真机/k 偏高一档根因与修复（cons 老化 + exec k 标签）与复测结果（§9）。
- [`98_ROUND_HANDOFF_RED_UE5_DONE_NEXT_UE4_RE_2026-12-27.md`](98_ROUND_HANDOFF_RED_UE5_DONE_NEXT_UE4_RE_2026-12-27.md) —— 本文。
