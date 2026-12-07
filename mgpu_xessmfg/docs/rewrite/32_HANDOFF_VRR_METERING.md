# 交接文档：双卡 VRR + XeFG 帧生成 的"输出节拍/状态-动作"系统（P29）

> 用途：在新对话里继续。本文描述**项目进度、环境、架构、已测数据与结论、未解问题、下一步方向**。
> 日期：2026-12-07。当前部署版本：`mgpu_vrr_host.exe` / `xess_mfg_producer.dll` / `fakerFG.dll` @ 07:03（握手 v1 + 全局上限 cap + 逐帧仪表）。

## 0. 一句话目标与现状
把 Magpie / OptiScaler 的思路落地到我们**双卡（N 卡渲染 + A 卡显示）+ XeFG 帧生成（k=2..4）**的 VRR 消费端：
**输出永远落在面板 VRR 区间、不掉出、不顶 120、尽量平滑，且从"连上"起就稳定**。
现状：**稳态已达标**（输出 116fps、`vrr=active`、`dup/gap≈0`）；**启动收敛（~14s）仍未彻底解决**；已引入"全局输出上限 cap"与"握手阶段"作为正式的**状态-动作入口**，但更大的"状态描述 + 动作"抽象还需继续设计。

## 1. 环境与操作（关键！）
- 平台：WSL2；Windows 盘挂在 `/mnt/c|d|e...`；**可直接用 `cmd.exe /c "..."` 调 Windows**（WSLInterop enabled）。
- 项目源码：`/home/cainiao/m_local/mgpu/mgpu_xessmfg/`（构建为 Windows x64）。
- **测试目录**：`/mnt/e/mgpu_trackb_test/`（= `E:\mgpu_trackb_test`）。含 `src/ bin/ build/ logs/ backup/game/` + 一堆 `.bat`。
- **游戏**：`E:\SteamLibrary\steamapps\common\Cyberpunk 2077\bin\x64\Cyberpunk2077.exe`。
- 编译器：只有 Windows 侧 MSVC（本机 Linux 无 mingw，**Windows 目标只能在 WSL-interop 下用 cmd 编译**）。

### 1.1 生成/更新测试目录（改源码后必做）
```bash
cd /home/cainiao/m_local/mgpu/mgpu_xessmfg
bash scripts/testharness/gen_trackb_harness.sh /mnt/e/mgpu_trackb_test
```
作用：rsync 源码到 `E:\mgpu_trackb_test\src`，并把 `templates/*.in` 渲染成 CRLF 的 `.bat/.txt` 到根目录。只同步 src、渲染模板，**不动 bin/build/backup**。

### 1.2 编译（非交互）
```bash
cd /mnt/e/mgpu_trackb_test && rm -f logs/build.log && \
cmd.exe /c "cd /d E:\mgpu_trackb_test && _build_once.bat"
```
配置+Release 构建+ctest，日志写 `logs/build.log`。~30s+，**建议后台跑 + 轮询 build.log**。产物在 `build/Release/`、`build/tools/Release/`、`build/shaders/`。

### 1.3 收集到 bin + 部署
```bash
cd /mnt/e/mgpu_trackb_test && \
cp -f build/Release/{fakerFG.dll,xess_mfg_producer.dll,mgpu_consumer.exe,mgpu_consumer_v3.exe,mgpu_vrr_host.exe,mgpu_vrr_probe.exe} \
      build/tools/Release/{mgpu_cli.exe,mgpu_probe.exe} bin/ && \
cp -f build/shaders/*.cso bin/shaders/ && \
cmd.exe /c "cd /d E:\mgpu_trackb_test && 02_deploy.bat" < /dev/null
```
`02_deploy` 把 `fakerFG.dll` 当 `dxgi.dll`/`nvngx_dlssg.dll`/`fakerFG.dll` 拷进游戏目录，另拷 `xess_mfg_producer.dll`、`libxess_fg/libxell/libxess`、`shaders\*.cso`；原文件备份到 `backup\game`，`06_restore.bat` 还原。

### 1.4 真机运行脚本（用户手动双击）
| 脚本 | 作用 |
|---|---|
| `03e_run_game_auto.bat` | 启动游戏（auto k，producer auto-headroom）；推荐 |
| `03c_run_game_rate98.bat` / `03d_run_game_rate90.bat` | 起游戏并显式 `MGPU_PACE_RATE_SCALE=0.98/0.90`（对照/深欠供） |
| **`96_vrr_host_p29_auto.bat`** | **host 自动三态**（无固定 k：1X→MEASURE→RUN）+帧级meter+waitable+Present(0,0)。**主用** |
| `94_vrr_host_p29_frame_meter.bat` | host **固定 k=3**+帧级meter（基线） |
| `97_vrr_host_p29_auto_nometer.bat` | 同96但关帧级meter（对照：证meter必需） |
| `95_vrr_host_p29_undersupply.bat` | 欠供抓帧（配03d），日志名不覆盖 |
| `90/91/92/93` | 历史对照（90 DPL-QPC；91 V1；92 批级waitable；93 TS takeover=有害） |

流程：`03e` 起游戏 → 进里世界 warm → 双击 `96`(~30s) → 回传 `logs\vrr_host_p29_auto.log` / `.jsonl` / `_p29.csv`。

> ⚠ **批处理编码坑**：`templates/*.bat.in` **只写纯 ASCII 注释**（cmd 会把 CJK/`<<`/`->` 当命令/重定向 → 闪退）。避免 `<` `>` `|`。

## 2. 架构与数据流
```
游戏(Cyberpunk) --D3D12--> fakerFG.dll(=dxgi, 进程内, 用 xess_mfg_producer) --共享内存 ring(MV/Depth/colour)-->
   mgpu_vrr_host.exe (独立进程, WGC 抓游戏窗口 + 读 ring) --XeFG(libxess_fg)--> 我们的 VRR 覆盖层窗口 Present
```
- **生产者 = `xess_mfg_producer.dll`（进程内 fakerFG）**：每帧把游戏帧 MV/Depth/colour 记进共享 ring，并按 **pace 限帧**（ProducerLimiter）。启动读 env。
- **消费者 = `mgpu_vrr_host.exe`**：WGC 抓游戏 → 喂 XeFG 生成 k 帧 → 在 VRR 覆盖层窗口 Present(0,0)；每 100ms 经 `ConsumerControl` 发布 `pace`。

### 2.1 关键文件
| 文件 | 角色 |
|---|---|
| `src/runtime/vrr_host_win.cpp` | **消费者主**：WGC、D3D12、XeFG init、present 循环、遥测、三态机驱动、**握手**、cap 写入 |
| `src/fg/xess_fg_backend_win.cpp` | XeFG 封装：init(handover/desc)、swapchain、waitable、present、pacing 透传 |
| `src/fg/xefg_pacing_win.cpp` / `include/mgpu/fg/xefg_pacing.h` | **批内接管**：Detour 钩 present/sched/timestamp；`MeterPace`(帧级 QPC vblank 网格)、`set_frame_waitable`、`TsDetour` |
| `src/transport/xm_producer_win.cpp` | **生产者主**：WGC→ring、credit、限帧应用、**握手 ack**、遥测 |
| `include/mgpu/runtime/producer_limiter.h` | **限帧器**：`on_frame` 算 `fg_tick`+**`cap_tick`(全局上限)取 max**；engage=`fg\|\|cap` |
| `src/fsm.cpp` | 三态机 `fsm_step`：1X→(100ms去抖)→MEASURE→(稳定/超时)→RUN。**`kMeasureMinMs=1200` 定义了但没被用** |
| `include/mgpu/runtime/consumer_control.h` | fsm 结果写 pace 到 DfSync（1X/MEASURE 发 k=1，RUN 发 k） |
| `include/mgpu/runtime/pace_view.h` | DfSync→PaceView 投影（含新 `cap_max_hz`） |
| `third_party/mgpu_shared/mgpu_shared.h` | **共享协议 DfSync**（见 §2.2） |

### 2.2 DfSync 关键字段（`third_party/mgpu_shared/mgpu_shared.h`）
- `pace`: `qpc_period, qpc_phase, measured_batch, valid(kDfPaceClockValid), gen, k_target, refresh_hz, shift_gen, state(0=RUN/1=MEASURE/2=1X), k`
- `df_presented_seq/qpc`（消费心跳/ack）、`df_credit_flags/stall/inflight/wait_us`
- **追加尾部（旧偏移不变）**：`cap_max_hz`（全程输出上限）、`hs_req, hs_ack, hs_action(0=FG/1=1X), hs_k_init`（握手）

### 2.3 重要 env 开关
- 生产者：`MGPU_PACE_RATE_SCALE`(<1 显式降速/其它=auto)、`MGPU_PACE_HEADROOM`(0关auto)、`MGPU_CREDIT`、`MGPU_INFLIGHT`、`MGPU_RECORD_COPY`
- 消费者：`MGPU_HOST_FG_K`(设=固定档,不设=auto三态)、`MGPU_HOST_WAITABLE`、`MGPU_VRR_PRESENT`(3=Present(0,0))、`MGPU_FRAME_METER`(1=帧级meter)、`MGPU_XEFG_PACING`(observe/takeover)、`MGPU_MAX_OUT_HZ`(cap)、`MGPU_VRR_MAX_HZ`(面板C)、`MGPU_DEPTH_INVERTED`

## 3. 已实现的关键机制
1. **生产端 auto-headroom**：`tick = 1e6·k/(refresh·rs)`，`rs = 1 − refresh/3600`（OptiScaler 的 VRR 目标：120→116）→ 目标输出 116。
2. **全局输出上限 cap（本轮新增）**：`ProducerLimiter.on_frame` 里 `cap_tick = 1e6·k/cap_max_hz`，`effective = max(fg_tick, cap_tick)`，`engage = fg_engage || cap_engage`（**1X/菜单也限**）。consumer 握手时写 `cap_max_hz`（默认 116）→ 输出全程 ≤cap<120 ⇒ 面板全程 VRR。
3. **帧级 meter（MeterPace）**：Detour 里把每张输出帧延到 flip 锚定的 vblank 网格(QPC)，`MGPU_FRAME_METER=1`。**仪表已证 meter 必需**（关掉→dup/gap 飙到 70/39）。
4. **waitable + Present(0,0)**：链带 `FRAME_LATENCY_WAITABLE_OBJECT`+`SetMaximumFrameLatency(1)`，每帧等 waitable 再 `Present(0,0)`（跟随 VRR）。
5. **三态 FSM**：1X→MEASURE→RUN，消费者唯一决策者，pace 发布给生产者。
6. **VRR 判据修正**（`vrr_host.h`）：`below_max` 0.95→**0.97·C**、`pinned` 5%→**2%**（让 116 能判 `flip_vrr`）；`NoVrr` 允许被 `flip_vrr` **复活为 Active**（否则面板降到 116 后仍卡 novrr）。
7. **握手 v1（本轮新增，standard entry）**：连上即：写 cap + 据 fg 门定 `hs_action/k_init` + 预发 pace(限到 C·rs/k_init) + `hs_req++` → 等 producer `hs_ack`(≤400ms) → 才进常规 measure/run。日志 `[host] handshake: ...`。

## 4. 真机实测：关键数据与结论（务必读）
仪表字段（每窗 `[host] rate=...` 末尾）：`cap`=WGC抓帧数、`pres`=我们Present次数、`fgpres`=XeFG自身报告上屏增量(实测恒0,API无用)、`flipD`=SyncRefreshCount增量(真实显示翻转)、`pDx`=PresentCount增量。

**已确立事实：**
- **稳态完美**：96(auto+meter) 稳态 `out_decl≈116、flip≈116、rpp≈1.0、dup 0–2、vrr=active`。
- **生产端输入稳**：producer `acc_p50=25862us`(=38.67fps) 从 consumer 一连上就稳（tick 25862 一直在）。**consumer CSV 的 `in_hz` 抖动是测量噪声，不是真输入**。
- **`pres=40` 干净**：我们每输入帧只 Present 一次。**但 `pDx/flipD≈120`(启动)→117(稳态)** —— 多出的上屏是 **XeFG 库内部 ×3**（对 capture≈39–40 做 ×3）。
- **启动 ~14s**：前 ~14 窗 `pDx≈120`（顶面板上限、无 VRR 余量→卡），之后才降到 ~117 进 VRR。不是面板介入慢（measure 期 1X 早该在低帧 VRR），而是**输出在启动期达到 120**。
- **`MEASURE` 其实只 ~300ms**：`fsm.cpp` 一旦 `measure_stable`(3 个 w 样本)就 decide→RUN，**`kMeasureMinMs=1200` 未被使用**。且 `want_1x=(游戏 fg_enabled==0)`：**游戏 FG 门开着 → want_1x=false → 几乎直进 FG，没有"1X 低帧停留"**。
- **游戏 `acc=38.67` 但 capture≈39–40**：×3=117–120，偶顶 120。
- **VRR 掉出机制**：输出顶到 120(=面板上限) → VRR 掉 → 再回 <120 要重新介入 → 启动观感来源。

**走过的弯路（勿重蹈）：**
- 批级 waitable 只摊"批"、管不到批内 k 帧 → dup/gap 不降(92)。帧级必须时间基准(meter)。
- **逐帧 waitable = 计数型信号，批内连等 k 次会超时 → 15fps 崩**(94-waitable 异常)。
- **固定档 pre-limit（FG关成1X再开FG）→ pace=Run 与 FG 关错配 → MV 环失步 → 库 `result=-4`、输出塌 39fps**。安全的 1X 是 auto 的 MEASURE 态（pace.state 与 FG 一致）。
- `limiter_should_engage` 改"全状态限帧"会**撞破 test_runtime/test_integration 的 1X 自由跑契约** → 已回滚，改用**独立 cap 字段**实现全状态上限。
- `MeterPace` 用错锚点会漂；已加"每批重锚"。

## 5. 核心未解问题（新对话继续的重点）
1. **启动 ~14s 顶部收敛**：输出启动期顶 120、之后降到 117。根因链：**measure 太短(kMeasureMinMs 未用) + 游戏 FG 门开→无 1X 停留 + capture≈40×3=120(略高于 auto-headroom 38.67) + 库内部×3**。**全局 cap(116) 本轮刚加，尚未真机验证是否把启动从 120 压到 ≤116 从而消掉 14s**。
2. **状态描述 + 动作的更高抽象**（最终诉求，握手只是第一步）：把 `1X / MEASURE / RUN / 菜单加载 / 断连` 等**状态**，与 `上限 / 限帧 / k / 是否FG / 是否采集` 等**动作**，做成统一的"状态机 + 动作表"，由连接握手初始化，而不是散落地 if。握手字段(`hs_* / cap_max_hz`)是这套框架雏形。
3. **"measure 定 k 前先限帧到位再开 FG"**：若要做真正"先1X低帧稳定→再FG"，需要：让 measure 真撑 `kMeasureMinMs`(≥1.2s)、measure 期间按目标限帧、且**保持 pace.state 与 FG 实况一致**（否则 MV 失步）。上一轮在测量源(`h.iv_in`/`iv`)上翻车；如继续，**用 producer 侧 `acc_p50`/`tick` 作"限帧已到位"的权威信号**（真实发布间隔），别再用 consumer 噪声测量。

## 6. 下一步建议（按优先级）
1. **先真机验证本轮 cap + 握手**(`03e`+`96`)：看握手行、启动期 `pDx/flipD` 是否 ≤116、14s 是否消失、菜单是否被压 ≤116 不掉 VRR。
2. cap 后若 FG 启动仍偶顶 120：二选一——①**加深 cap**(如 `MGPU_MAX_OUT_HZ=112`，把 ×3 抖动吞在 120 下)；②过渡期**先用 k=2**(输出=input×2≈80，安全)再切 k(2↔3 库不需重初始化)。
3. 设计 **状态-动作抽象**：把 `cap_max_hz/k/mode/采集/FG on-off` 收进显式状态表；握手负责初始化 + 双方对齐(ack)。
4. 若要"1X 停留再 FG"：用 producer `acc_p50` 判"输入已到 C·rs/k"，`pace.state` 全程与 FG 一致，避免 MV 失步。

## 7. 快速定位命令
```bash
f=/mnt/e/mgpu_trackb_test/logs/vrr_host_p29_auto.log
grep -aE 'handshake|pre-limit|vrr state|ctl |mode .* ->' "$f" | head -20   # 握手/状态迁移
grep -a 'rate=' "$f" | head -14                                          # 启动各窗 cap/pres/fgpres/flipD/pDx
grep -a 'rate=' "$f" | tail -6                                           # 稳态
# producer 真实发布速率随时间（权威输入率）
grep -aE '"t_ms":4[0-9]{7}' /mnt/e/mgpu_trackb_test/logs/xess_mfg_producer_metrics.jsonl | \
  sed -E 's/.*"t_ms":([0-9]+).*"k":([0-9]+).*"acc_p50_us":([0-9]+).*"tick_us":([0-9]+).*/t=\1 k=\2 acc=\3 tick=\4/' | awk 'NR%3==1' | head
```

## 8. 相关文档
- `docs/rewrite/29_XEFG_PACING_TAKEOVER.md`：批内接管设计（thunk/Detour）。
- `docs/rewrite/30_DUALGPU_FLIP_METERING.md`：DPL-Pacer→帧级 meter→OptiScaler 目标→全状态 cap→握手（§30.9–30.14 含大量真机结论）。
- `docs/rewrite/32_HANDOFF_VRR_METERING.md`：**本文**。


