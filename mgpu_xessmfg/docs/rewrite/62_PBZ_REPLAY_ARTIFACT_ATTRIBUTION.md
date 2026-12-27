# 62. PBZ(SL lane) 原始数据集离线重放 —— 伪影归因实验

> 2026-12-21。承接 [61](61_RAW_DUMP_CHANNEL_AND_OFFLINE_REPLAY.md) §4 的首批 A/B 矩阵。
> 数据集：`E:\mgpu_dataset\pbz_slraw_20261221_052643`（90 帧, seq 297..386 连续, `check_dataset.py` PASS）。
> 执行器：`tools/perf/win/run_pbz_replay_win.py`（同步 `E:\mgpu_trackb_test\bench\perf\`）。
> 日志：`E:\mgpu_trackb_test\logs\pbz_replay\<tag>\`。

## 1. 前置（本轮发现并修复，跑实验前必须先做）

1. **重建假游戏端 `fr_harness.exe`**：桌面 `bench\fm_fakefg_win.cpp` 是旧版（无 `MGPU_HARNESS_RAW_SL`/`sl_raw`），
   且已编译 `fr_harness.exe` 停在 Dec 20。Windows 侧 `src\tools\fm_fakefg_win.cpp`（与仓库一致）已含 RAW_SL，
   用 `bench\build_harness.bat` 重建即可（旧 exe 备份为 `fr_harness.exe.prev_20261221`）。重建后二进制含
   `MGPU_HARNESS_RAW_SL`，支持 `--data` + 原始 SL 快照重放。
2. **消费端用 `bin\mgpu_vrr_host.exe`**（Dec 21，含 dump/stream-FIFO 修复），不是 `bench\` 的旧版（Dec 16）。
3. **`focus_pbz.ps1` / `dump_pbz.bat` 已同步回仓库**（此前仓库缺 focus 脚本与 3 行启动逻辑）。
4. 复现台不需要 PBZ 游戏进程：`fr_harness.exe` 扮演假游戏，producer 的 `xess_mfg_producer.dll`/shaders
   从 `E:\SteamLibrary\steamapps\common\Cyberpunk 2077\bin\x64` 加载（`prod_base.bat` 里 `cd` 到该目录）。

## 2. 执行方式（`run_pbz_replay_win.py`）

复用 `bench\perf\prod_base.bat`（`fr_harness --data <dir>`）+ `cons_base.bat`（`mgpu_vrr_host.exe`，
`MGPU_HOST_SOURCE=game / MGPU_GAME_EXE=fr_harness.exe`，own presenter `MGPU_PRESENT_OWNER=ours`，
`MGPU_OWN_UI_MODE=1` 等），与 `run_scenarios_win.py` 同一套 `BASE_ENV`/`PURGE`/启停顺序，只跑单组：

```bat
cd /d E:\mgpu_trackb_test\bench\perf
G:\Python\Python310\python.exe run_pbz_replay_win.py ^
  --data E:\mgpu_dataset\pbz_slraw_20261221_052643 ^
  --raw-sl 0 --tag raws0 --duration 12 --fg-k 4 --hz 30
rem A/B：--extra KEY=VAL（可重复）
```

公共配置：`fr_direct` 100% MV/Depth、`MGPU_HARNESS_DATASET_COLOUR=1`、`MGPU_HOST_FG_K=4`（k=4 固定）、
`HARNESS_HZ=30`、`MGPU_OWN_DIAG=1`（`[diag3]` 像素读回判证）、`MGPU_PF_THREAD=0`。
数据加载：harness 从 `f%06d_colour/mv/depth/frame.bin` 循环读 90 帧（从 0 扫到 10000，自动跳过 0..296，
`f000297` 起为 index 0）。

### 判证口径（消费端日志）
- `[own] live: k=4 interp=3` + `[own] gpu: exec=<ms> (k=4 interp=3)`：4X 生效、模型 GPU 耗时。
- `[own] exec stats: batches=N ok=N fail=0`：Execute 成功。
- `[diag3] 4X-CHECK@center` / `4X-VERDICT`: 中心 64×64 像素读回 `real/out0/out1/out2/prev`；
  `TRUE-4X` = 三张 output 互不相同且≠real。**注意**：该判据只区分“真插值 vs 拷贝真帧”，
  **测不出插值方向/空间正确性**（方向错它仍报 TRUE-4X）——方向须靠肉眼。
- `RTSS`/`[host] loop ... out_in=`：输出帧率 = 输入 × k。

## 3. 实验矩阵与结果（单组 12s ≈ 360 批；2026-12-21）

| tag | 配置 | flags | k/interp | 4X 判定 | real-out0 / out0-out1 / out1-out2 / prev-real(mad) | exec ms | RTSS | 肉眼 |
|---|---|---|---|---|---|---|---|---|
| `raws0` | RAW_SL=0（meta 派生相机）基线 | 0 | 4/3 | TRUE-4X | 13.6 / 11.6 / 11.1 / 13.7 | 26.07 | 120 | 干净 |
| `raws1` | RAW_SL=1（raw sl::Constants 全字段） | 0 | 4/3 | TRUE-4X | 14.4 / 12.1 / 11.9 / 15.6 | 24.57 | 120 | 干净 |
| `raws2` | RAW_SL=2（+raw cameraViewToClip/clipToPrevClip） | 0 | 4/3 | TRUE-4X | 13.6 / 11.6 / 11.1 / 13.7 | 26.52 | 120 | 干净（退化同 raws0） |
| `depthinv1` | MGPU_OWN_DEPTH_INV=1（reversed-Z） | 1 | 4/3 | TRUE-4X | 13.6 / 11.6 / 11.2 / 13.7 | 26.37 | 120 | 干净 |
| `mvsign_flip` | MGPU_MV_SIGN_X/Y=-1（MV 方向翻反） | 0 | 4/3 | TRUE-4X | 12.7 / 11.1 / 10.8 / 13.5 | 24.97 | 120 | **严重屏幕边缘+模型边缘伪影** |
| `transpose1` | MGPU_XEFG_TRANSPOSE=1 | 0 | 4/3 | TRUE-4X | 13.2 / 11.4 / 11.1 / 13.9 | 21.21 | 120 | 干净 |
| `jitter_scale0` | MGPU_JITTER_SCALE=0（关 jitter） | 0 | 4/3 | TRUE-4X | 13.2 / 11.7 / 11.2 / 14.3 | 24.31 | 120 | 干净 |
| `jitter_sign` | MGPU_JITTER_SIGN_X/Y=-1 | 0 | 4/3 | TRUE-4X | 13.2 / 11.4 / 11.1 / 13.9 | 24.35 | 120 | 干净 |
| `jitteredmv1` | MGPU_OWN_JITTERED_MV=1（PBZ 误开） | 16 | **2/1** | **NOT-4X** | 13.2 / **334.2** / 0.0 / 14.0 | 7.13 | **60** | **卡顿不流畅** |

> `MGPU_OWN_NDC_MV=0` 为默认值（代码未设=0），等同基线，无需单独跑。

## 4. 结论

1. **有效 PBZ 原始数据集 + 默认配置 ⇒ XeFG 正确 4X 插值、画面干净、无伪影**。
   - 这是首个客观“真插值”判证：`TRUE-4X`（out0/out1/out2 互异且≠real）+ `exec ok` + `exec≈24–26ms` GPU；
     此前 `RAW_SL=0` 下还逐项核对了 `[own] live: k=4 interp=3`、`[host] loop out_in=120`。
   - 说明之前真机 PBZ 的边缘/模型伪影，根因是输入数据无效（MV=0 等，见 61），**不是 XeFG 模型/管线 bug**。
2. **`mvsign_flip`（MV 符号翻反）→ 严重屏幕边缘 + 模型边缘伪影**：这是本轮**唯一**复现出伪影类别的开关。
   - 证明 MV 被 XeFG 正确使用、默认 `mv_scale=+1` 符号正确、且实验链路足够敏感（“干净”是真干净）。
   - 该现象与历史真机伪影同类，反向印证伪影归因指向 MV/输入口径。
   - 注意 `4X-CHECK` 测不出方向错（翻反仍报 TRUE-4X），**方向正确性只能靠肉眼**。
3. **depth 方向影响很小**：`MGPU_OWN_DEPTH_INV=1` 使 `flags=1` 生效，但 4X-CHECK/exec 与基线几乎一致；
   说明该内容下 XeFG 插值几乎由 MV 主导，depth 不是伪影来源（也解释了基线 flags=0 也干净）。
4. **非 MV 常量（jitter/transpose/rawSL）影响小**：`RAW_SL=1` 确实改变喂入常量（jitter 等原值不同），但画面仍干净；
   `transpose=1`、`jitter_scale=0`、`jitter_sign=-1` 的 4X-CHECK 与基线数值几乎一致。
5. **`RAW_SL=2` 的 raw 矩阵未生效**：harness 把 raw `cameraViewToClip` 直接 `memcpy` 到 `fr.view_to_clip`
   （复合 view×proj 矩阵），消费端拆解不干净 ⇒ `[diag3] consts view0=1.778` 恒定、4X-CHECK 与 raws0 完全相同。
   要让 RAW_SL=2 有意义，需要处理矩阵分解/转置约定（或改用分离的 view/proj）。
6. **`JITTERED_MV=1` 对 PBZ 有害**（sl_raw `jittered=0`）：误开后 4X 掉成 **2X**（`live: k=2 interp=1`）、
   `NOT-4X`（out1/out2 未被真正写入，mad 334）、`RTSS=60`、画面卡顿。⇒ **PBZ 必须保持 JITTERED_MV 关闭**。
   （`dilated=0` 同理，`RAW_SL≥1` 时由 sl_raw 标志驱动。）

## 5. 复现命令（单组）

```bat
cd /d E:\mgpu_trackb_test\bench\perf
rem 基线
G:\Python\Python310\python.exe run_pbz_replay_win.py --data E:\mgpu_dataset\pbz_slraw_20261221_052643 --raw-sl 0 --tag raws0 --duration 12 --fg-k 4 --hz 30
rem 复现边缘伪影（MV 翻反）
G:\Python\Python310\python.exe run_pbz_replay_win.py --data E:\mgpu_dataset\pbz_slraw_20261221_052643 --raw-sl 0 --tag mvsign_flip --duration 12 --fg-k 4 --hz 30 --extra MGPU_MV_SIGN_X=-1 --extra MGPU_MV_SIGN_Y=-1
rem 复现掉帧/卡顿（误开 JITTERED_MV）
G:\Python\Python310\python.exe run_pbz_replay_win.py --data E:\mgpu_dataset\pbz_slraw_20261221_052643 --raw-sl 0 --tag jitteredmv1 --duration 12 --fg-k 4 --hz 30 --extra MGPU_OWN_JITTERED_MV=1
```

判读：看 `logs\pbz_replay\<tag>\harness_consumer.log` 的 `4X-CHECK` / `4X-VERDICT` / `live: k` / `gpu: exec`。
注意工具单次命令 30s 超时：一次只跑一组（单组 warmup 5s + duration 12s ≈ 17s）。

## 6. 后续

- **RAW_SL=2 修正**：处理 raw `cameraViewToClip` 的分解/转置（可与 `MGPU_OWN_NDC_MV` 一起验证矩阵约定）。
- **更多伪影归因**：本数据集 + 这批开关下只有 MV 方向错能诱发边缘伪影；如需继续追“残余伪影”，
  可在真机/更极端运动数据上复跑，或用 `MGPU_OWN_MV_SIGN`/`MV_SCALE_FORCE` 做幅度扫描定位阈值。
- **UI/合成**：当前 dump 颜色是 HUDless（无 HUD），PBZ `Backbuffer(53)` tag 带 UI 可用于后续显示/合成。
- 把 `run_pbz_replay_win.py` 与 `62` 的结论同步回 `61` §4/§5 索引。

## 7. 定版结论与排查方法论

- **数据口径**：DLSS-FG SL lane 输入 → XeFG 输出的数据处理，**与 OptiScaler 严格对齐即可**
  （相机/投影/jitter/mv_scale/深度方向/flags 等按 SL 原始语义原样传递与换算；对齐后即无伪影）。
- **出问题时的首选排查流程**：游戏画面异常 → 优先用 dump 机制（`MGPU_DUMP_DATASET` + `dump_pbz.bat`，
  见 61 号文档）采集原始数据 → `check_dataset.py` 数据校验 → 复现台离线重放（本文 `run_pbz_replay_win.py`）
  定位根因，而不是先怀疑 XeFG/管线 bug。
- **实证**：PBZ 真机画面异常的根因是**消费者拿到的 MV 全为 0**，而问题出在 **MV 的传输/编码过程**
  （`fr_codec.cfg=d` 只放行 depth → 生产端每帧 `mv codec FAILED`、MV 槽未编码，见 61 §1 #6）。
  修复后数据集校验 PASS、离线重放 4X 真插值且干净；把 MV 符号翻反即可复现同类边缘/模型伪影
  （本文 §3 `mvsign_flip`），反证归因指向 MV/输入口径——与 OptiScaler 对齐后伪影消失。

## 8. PBZ 长跑测试（2026-12-21，两次，含 DLSS 档位切换 + 菜单）

执行脚本：`tools/perf/win/longrun_pbz.bat`（设 `MGPU_HOST_SECS` + 后台 `focus_pbz.ps1` 保前台 + 调 `cons_pbz.bat`）。
日志：consumer `logs\gamepbz_longrun_周一022612_055344`（~10min）/ `..._060401`（~3min）；
producer/game 侧 `F:\...\PBZ\platform\steam\xm_producer.log`（分段看 `BUILD=` 之后）。

### 8.1 排除我们的代码问题（数据）
| 项 | run1 (k=4, in≈30) | run2 (k=3, in≈40) |
|---|---|---|
| `DEVICE REMOVED` / `[wd]` / `[dred] node` | 0 / 0 / 0 | 0 / 0 / 0 |
| `exec stats` ok/fail | 4920/0 | 7680/0 |
| `starve` / `drainfail` / `pairmiss` | 0 / 0 / ~0 | 0 / 0 / 0 |
| 当前长跑段 `mv codec FAILED` / `fail(enc=1)` | **0 / 0**（`[fr] coded mv=791`） | 同 |
| `pair2 strict` | 多为 100%，偶发 gap=1(96.77%) | 偶发 gap=3(92.31%)，多 100% |
| `self-pair` gap 次数 | 27 / 4920 批 (≈0.55%) | 6 / 7680 批 (≈0.08%) |
| `set_k` 自动档切换 | 23 次（2↔3↔4, cap_k=4） | 14 次 |
| 切档/分辨率变化 | `3840x2160→2562x1441` → `layout change rc=42` 重启恢复 | 同机制 |

> 注：`xm_producer.log` 里 529 条 `mv codec FAILED` 在更早的历史会话（分段 B），**长跑段为 0**——不是本次问题。
> `fail=[1-9]` 实为 `[wgc] marker decode: ok=0 fail=...`（WGC 颜色里 marker 解不出，配对靠 seq/fallback；`[pair] marker rate=100%`、pair2 仍 ~97-100%）。`submit_ms` 巨大值只在每轮 t=10 起始窗口（启动热身）。

**结论**：代码侧无故障（无设备丢失/看门狗/DRED/Execute 失败/编码失败/饥饿/回压丢帧）。
小 gap 与草丛/着色器卡顿来自 **游戏侧输入不规则**（in_hz 中位 30、p25=28.4；草地/编译掉到 ~24-28），
consumer 用 `self-pair` 兜底（本批不插值、无伪影无崩溃）；`out = k·in` 随输入等比下滑（cap_k=4 下 in<30 时 out<120，属 4X 上限）。

### 8.2 UE5「开 FG 显卡占用反而下降」——不是双重回压，是单一设计内限帧器
- 机制（见 43 §1262-1264、55 §507、`host_pacing_win.cpp`）：**唯一真实回压 = 生产端限帧器**（`api_present` 的游戏 Present 里阻塞），
  速率设定点 `cap = cap_max_hz / df_lim_k`（`df_lim_k` = RUN 态实际 k，由消费端规划器写入 `DfSync`）；
  `MGPU_HAS_LIMITER=1` 只是告知规划器可下压输入；`MGPU_FSR_REGULATE=1` 是同一规划环内的 k 搜索。
- 数据佐证：producer 长跑段 `credit=0` 全程 28462 帧（信用闸从未等待/丢弃）；`lim(calls=1 engage=1 waits=1 wait_sum≈21833 lk=4)`，
  `wait_sum ≈ 整帧时间`（限帧等待主导），`lk` 分布 4/3 为主（也有 2/1/0）。→ **只有这一个限帧器在压游戏，信用闸未参与 → 非双重回压**。
- 因此开 FG 后限帧器把游戏压到 `C/k`（k=4→30fps、k=3→40fps）以保 120 输出；若游戏本来能跑更快就出现 GPU 闲置——
  这是**整数 k 的固有代价**（要 120 输出就必须喂 `C/k` 输入），不是 bug。run2 档位变轻后自动档降到 k=3（in→40）就是这套在自适应。

### 8.3 对策
1. **确认非双重回压**：A/B `MGPU_CREDIT=0`（信用闸关）→ `lim wait_sum` 应不变（只剩限帧器）。
2. **提高 GPU 利用率 / 减少闲置**：让自动档更倾向**低 k**（`cap=C/k` 更大 → 游戏跑更快），如 k=2→cap 60；
   固定 `MGPU_HOST_FG_K=2` 可对照 GPU 占用与 out（out=2·in，in≈45→90 会低于 120，是平滑度 vs 占用的取舍）。
3. **重场景保 120（草丛 in<30）**：把 `cap_k` 上限从 4 提到 5（`kXefgCapacity=5`，需支持 interp=4）——in≈24 时 5×24=120；
   代价是 XeFG GPU 时间上升（exec 4X→5X 需实测）。
4. **降 OVER_SUPPLY / 节拍余量**：`OVER_SUPPLY` 约 117/582 窗口（~20%）；可让 cap 目标略低于面板（如 117-119）换更稳的网格。
5. **输入抖动/编译停顿**：游戏侧不可根除；用缓冲/槽吸收（`MGPU_XM_SLOTS=16`、`MGPU_HOST_BUFFERS=6`、`MGPU_OWN_MAXLAT=3` 已够），
   `self-pair` 已保证无伪影；游戏内可预编译着色器/关动态编译减少大帧。

## 9. UE5 自身的 FG 态回压（非我方引入）与草丛 GPU 余量

用户观察：**PBZ 单游戏（无 consumer）开 DLSS FG → 渲染卡占用自动下降**；CP2077 无此现象；草丛里 RTSS 渲染卡仍有 ~10% 余量（非 GPU 满载）。

- 我方排除：无 consumer 时不存在我方限帧器；有 consumer 时长跑段 `credit=0`（§8.2）。
- **UE5/游戏侧两个候选（都不是我们引入）**：
  1. **UE5 引擎 DLSS-FG 的 base 帧率定节拍**：按 FG 倍率 N 把游戏 base 限到 ≈ `refresh/(1+N)`（2x@120→60fps）。
     我方 shim `sl_proxy_win.cpp::fake_get_state` 报 `numFramesToGenerateMax=1`（=2x）。→ 开 FG 后游戏被引擎压到 ~60fps，GPU 有余量即闲置。
  2. **PBZ mod 层的 `fakenvapi`（NVAPI/Reflex 模拟 + LatencyFlex）**：`ProjectPBZ/Binaries/Win64/fakenvapi.dll`
     已激活（`.original` 为 0 字节=被替换），`fakenvapi.ini`：`force_reflex=0`（跟随游戏）、`latencyflex_mode=0`。
     UE5 开 FG 会联动 Reflex → LatencyFlex 按 GPU 延迟 **sleep 限流** → 直接压低占用，且**草丛这类 GPU 活多的场景也会留余量**
     （最符合“10% 余量、非 GPU 满载”）。同目录还有 `dlssg_to_fsr3_amd_is_better.dll`、`amd_fidelityfx_*`（早期 AMD FG mod）。
- **叠加关系（“双重/三重”）**：UE5 base 节拍 +（fakenvapi LatencyFlex）+ 我方 limiter（cap=C/k）。
  当 `C/k < 引擎 base 目标` 时我方限帧器绑定（例：2x→引擎 base 60，而我方 k=4→cap 30 → 多压一档、GPU 更闲）。
  把 **k 对齐到 1+N**（2x→k=2, cap 60）即可消除我方叠加，让游戏在引擎目标处跑满、out 仍 = 120。
- **验证/对策**：
  1. 关 LatencyFlex：备份后把 `fakenvapi.ini` 的 `force_reflex=1`（强制关 Reflex）；单游戏 FG on 复测 RTSS GPU/fps
     → 若占用恢复，LatencyFlex 是主因。
  2. 量 UE5 引擎 cap：单游戏 FG off vs on，并切 2x/3x/4x 档看 base fps 是否 ≈ `refresh/(1+N)`。
  3. 我方对齐：`MGPU_HOST_FG_K=1+N`（2x→`2`, 3x→`3`, 4x→`4`）对比 GPU 占用与 out（避免我方多压）。
  4. 草丛满占用：若关 LatencyFlex 后仍受引擎 base 节拍限制，需找 UE5 关闭 FG 引擎限帧的 cvar/配置，
     或接受整数 k 的取舍。

## 10. 复现台 k=5 / k=6 容量验证（2026-12-21）

`kXefgCapacity=5`（maxInterpolatedFrames），own_presenter/selftest 夹 k∈[2,6]。固定档才能到 5/6
（自动档 `cc.kmax=4`）。测法：`run_pbz_replay_win.py --fg-k 5 --extra MGPU_PRESENT_OWNER_K=5`
（`cons_base.bat` 里 `MGPU_PRESENT_OWNER_K` 已改 `if not defined` 以便覆盖）。

| k | interp | init accepted | live | exec ok/fail | GPU exec | loop period / in | out | 4X 判定 |
|---|---|---|---|---|---|---|---|---|
| 4 | 3 | max 5 (req 3) | k=4 interp=3 | 480/0 | ~24–26ms | 33.3ms / 30 | 120 | TRUE-4X |
| **5** | **4** | max 5 (req 4) | **k=5 interp=4** | 120/0 | **33.55ms** | 41.7ms / 24 | 120 | TRUE-4X |
| **6** | **5** | max 5 (req 5) | **k=6 interp=5** | 120/0 | **39.62ms** | 50.0ms / 20 | 120 | TRUE-4X |

- **k=5、k=6 均可用**（k=6 正好到容量上限；k≥7 需提高 kXefgCapacity）。`out = k·in = 120` 保持（limiter 自动把 in 压到 C/k）。
- GPU exec 随 interp 线性增长（4x≈25ms → 5x≈33.6ms → 6x≈39.6ms）。
- 注：`4X-CHECK` 像素读回只核 out0/out1/out2（3 张），k≥5 的 out3/out4 未单独核；`exec ok + live interp + GPU 时间` 佐证。
- 启动握手：复现台执行器改为**轮询 producer `set_game_fg(1)` 就绪**再起 consumer（避免磁盘忙时 DfSync 未建好→consumer `DfSync unavailable` 退出）。

### 10.1 自动档放开到 k=6（2026-12-21）

自动档原来被 `cap_interp=3`（→cap_k=4）和若干 `4u` 默认夹在 k≤4。改为：
- `own_presenter_win.cpp`：`cap_interp` 由 `min 3` 改为按容量 `kXefgCapacity`(=5) 分配（→`set_k` 可到 `cap_k=6`；自动档以 init_k=2 建但 outputs 分配满容量）。
- `host_init_win.cpp`：`vcfg.kmax` 4→6、`cc.kmax` 4→6；`host_window_win.cpp`：`cc.kmax` 4→6、`s_kcap_kmax` fallback 4→6；
  `host_pacing_win.cpp`：`s_meas_kmax`/`s_auto_kmax` fallback 4→6。
- 复现台验证（自动档，`--fg-k 0`）：
  - `--hz 24`：`set_k 2 -> 5 (interp=4, cap_k=6)`、`band=[3,5]`、`k=5 out_meas=120.0`、exec 120/0、TRUE-4X、`gpu exec=27.93ms`。
  - `--hz 20`：`set_k 2 -> 6 (interp=5, cap_k=6)`、exec 240/0、TRUE-4X、`gpu exec=33.74ms`。
- 注：消费端 `mgpu_vrr_host.exe` 从 `bin\` 运行（`cons_pbz.bat` 在 `bin` 里起），不进游戏目录；PBZ 重装后只需 `redeploy_pbz.bat` 恢复 shim/producer（dxgi/nvngx/fakerFG + xess_mfg_producer）。

### 10.2 k 上探超供闪烁修复（2026-12-21）

放开 auto kmax=6 后，长跑 073918 在重场景瞬态出现 `ctl RUN -> 4→5→6` 且 `in×k=132/141 > 120`（OVER_SUPPLY）→ 轻微闪烁。
根因：auto 升档在"限帧器未压住输入（Free）"的瞬态也会升（`plan_k_step ceil` + `k_guard` 升档容易规则），旧 kmax=4 时该路径没被走过。修复（`mgpu_vrr_host.exe`）：
1. **升档预算门限**（`host_pacing_win.cpp`）：升 k 要求 `(k_cur+1)×fin ≤ cap×1.02`（fin≤24 才升 5、≤20 才升 6），否则不升——从源头杜绝升档超供。
2. **over-supply guard auto 也 clamp**（`host_window_win.cpp`）：`decl > 1.05·C` 连续 2 窗降一档（旧代码内层 `!h.k_auto` 是死代码，永不 clamp）；轻微超供（in≈30.x/k=4）不降。
3. **换档驻留加大**（`k_planner.h`）：`stable_ticks 8→12`、`dwell_ms 1500→3000`。
复现台验证：auto `--hz 29.5` → `ctl RUN -> k=4 (plan 3->5 …)` 停在 4、`out=118`、OVER_SUPPLY=0；`--hz 24/20` 仍可达 k=5/6。

## 11. 自动 k 改用 OptiScaler 式动态选择器（2026-12-21）

参考 OptiScaler `framegen/xefg/XeFG_DynamicCount`（+ `XeFG_DynamicCap`/`XeFG_DynamicMFG`），
自研等效纯核 **`include/mgpu/runtime/k_selector.h::KSelector`**，解决"相邻 k 分界随 k 增大越来越窄 → 来回抖"

（k=3/4/5/6 对应输入带 20/10/6/4 fps，UE 抖动就能跨过 4/5、5/6 边界）：

- 0.8 档**滞回带**（不是 0.5 边界），capped/free 两 regime（由 waitShare + atCap 判定，cap 记忆 2s）；
- hold：升 0.3s / 降 1s；**变更校验 + 撤销**（换档后跳过 3 帧在飞帧、判 1.5s，没更好就撤销）；
- 每档独立**退避**（3s→60s，远低预期 ×4），负载没变轻前该方向被阻；升后 20s 不回头；
- **帧成本学习**（生成帧要赚回 30% 增量）；**hitch 忽略**（单帧 >2.5×均值且连续 ≤2 帧忽略）；
- 目标帧率 `refresh - refresh²/3600`（120Hz→116，VRR 帽位置），与 OptiScaler `TargetFps` 同口径。
- 接入：`host_pacing_win.cpp` 自动档（`!fsr_path && k_auto`）默认走选择器（`MGPU_K_SELECTOR=0` 回退旧
  `plan_k_step+KSwitchGuard+probe`）；sample 取 `period_p50_us`(frameMs) / `wait_p50_us`(waitMs) / `out_meas`(presented)；
  换档写 `h.fg_k` + `set_interp/enabled` + `df_lim_k`。原有 over-supply clamp 保留兜底。
- 纯核单测 `tests/test_k_selector.cpp`（capped 升档 / 稳态保持 / hitch 忽略 / hold 时间 / 改目标）→ 7/0 通过。
- 复现台 sanity：auto `--hz 29.5` → `k sel: 3 -> 4`、稳定 k=4、`out=118`、OVER_SUPPLY=0、exec ok。
- **更正**：073918 的"轻微闪烁"经真机验证**根因是 UE5 游戏内锐化强度**（设 0 后闪烁消失），不是 k 上探/OVER_SUPPLY；
  但 §10.2/§11 的改动仍是好的（避免无谓超供/抖动）。
- **k 升到 5/6 后回轻负载不降**（080659 长跑）：`cap:` 显示 k=5 时 `nat≈82` 但 `in=24 wait=29.5ms`（被限帧器压住），
  每次 `5→4` 后输入没回到 30（presented 掉 96）→ 撤销→backoff 翻倍（3→12→…）→ 卡高 k。
  根因：选择器路径只写 `df_lim_k`、没同步 `pace.k`（`h.ctl.set_fixed`）；限帧器跟随固定档 set_fixed 那套。
  修：选择器换档时同时 `h.ctl.set_fixed(nk)`（已在 `host_pacing_win.cpp`）。
- **仍卡 k=5（081708 长跑，轻负载 nat≈90 / GPU 60%）**：`5→4` 后在 400ms 校验内 presented 仍读出 96 → 判变差→撤销→
  backoff 翻倍→锁高 k。根因：喂选择器的 `frameMs` 用了 `cap.period_p50_us`（producer 64 样本 p50，滞后 ~2s）；
  限帧器已即时放宽到 30fps，但 p50 仍 41.6ms → presented=96 假象。
  修：选择器 `frameMs` 改用 `h.iv_in.last()`（呈现侧每帧写的新鲜输入间隔，等效 OptiScaler `lastFGFrameTime`），
  `work` 用 `work_p50`（≈GPU 渲染时间、与 k 无关），`wait = frameMs - work`（已在 `host_pacing_win.cpp`）。

## 12. KSelector v2（双卡口径，2026-12-21）

双卡观察：生成帧在**消费卡**，对渲染卡成本≈0（只要消费卡不吃不住回压）→ OptiScaler 的 `kWorth=30%`/帧成本学习
不适用。目标改为"**贴顶 C 且 k 最小**"（= 高原始帧+低k→顶满；延迟与消费卡开销更低）。自研 `k_selector.h` 重写 v2：

- 决策用**即时输出估算** `out=(count+1)·in`（in 来自新鲜 `iv_in` EMA），**不用** 1s 窗 `out_meas`（滞后会致启动误判/降档校验读到旧 k）；
- 升保守：`out < 0.90C` 持续 600ms → 升一档（不要求 `(k+1)in≥C`，低输入可逐档升到 k_max），校验 1.2s 无改善则撤销+短阻；
- 降主动（探针）：`out≥0.97C` 且 `in≥(C/k)(1−5%)`（限帧器在压=有多余）持续 800ms → 降一档；校验窗均值 <0.95C 则撤销+退避（×2→60s）；
- 死区 [0.90C,0.97C) 保持；hitch 忽略；启动 0.8s 稳定期；`execMs` 接口预留 `k_sustain` 消费卡容量兜底（wire 暂 0）；
- `minCount=1`（暂不接 1X/k=1）；`MGPU_K_SELECTOR=0` 可回退旧路径。
- 纯核单测 `test_k_selector.cpp` 14/0；复现台 `--hz 29.5` auto：`4→3(probe)` → `3→4(undo)` → **稳 k=4、out 118**（不再抖）。



