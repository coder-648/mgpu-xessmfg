# mgpu — 把游戏的帧生成拆到第二块显卡上

**双显卡补帧（Dual-GPU Frame Generation）。** 游戏在你的主力显卡上照常渲染 + DLSS 超分，
第二块显卡（核显 / 副卡 / 另一张独显）负责 **XeSS-FG 插帧** 并上屏——
不换显卡，把 30 / 40 / 60 fps 补到 **120 fps**。

- 许可证：**GPL-3.0-or-later**（[`LICENSE`](LICENSE) / [`NOTICE`](NOTICE)）
- 当前主线：**`mgpu_xessmfg/`**（自动 k + 自持 VRR 呈现 + 双端 Supervisor/事件总线 + 事件驱动自动拉起）
- 实机验证：**5 款游戏**（CP2077、Wuchang、PBZ、Khazan、PRAGMATA）
- 小白图文教程：[`docs/bilibili/使用说明.md`](docs/bilibili/使用说明.md)（旧图形界面版）
- 视频 / PPT 讲稿：[`docs/PRESENTATION_PPT_SCRIPT.md`](docs/PRESENTATION_PPT_SCRIPT.md)

![旧图形界面版主界面](docs/bilibili/images/01-main.png)

*（上图是上一代 1.x 的图形客户端截图；当前主线 `mgpu_xessmfg` 用 `tools/perf/win/` 下的脚本启动。）*

> ⚠️ **仅限单机 / 离线游戏。不要用于带反作弊的在线游戏。** 详见[已知限制与免责声明](#已知限制与免责声明)。

---

## 一眼看懂

| | |
|---|---|
| **问题** | 单卡开帧生成，插帧和游戏抢同一份 GPU：开 DLSS-FG 本身就要多付几个百分点占用，插帧再和游戏抢 compute，帧时间抖、延迟涨 |
| **做法** | 渲染卡只多干三件事——记录 **colour / MV / depth**（+ 相机/jitter/reset），走 FR 码流写进跨卡共享槽（colour R10 无损、MV 逐位无损、depth 默认 FP16 近似）；第二块卡解码、插帧、用自己的 flip 链按显示器节拍上屏 |
| **跨卡数据** | 三条在用流共用同一套 16 槽共享环 + 跨卡共享 fence：**colour（stream，延迟优先，fr_direct）、MV（逐位无损）、depth（默认 FP16 近似，误差 ~0.09%）**；UI 流在当前实机形态关闭 |
| **控制面** | **双端 Supervisor + FG 事件总线**：游戏内 `FgGovernor` ↔ 消费端 `ConsumerSupervisor` ↔ `ConsumerWorker`，星形事件流（共享内存 1写1读 环 + 命名事件唤醒）管理会话、布局重置、暂停/恢复与热备 |
| **结果** | 自动 k（120 Hz 目标：2x / 3x / 4x ↔ 输入 60 / 40 / 30 fps）；五游戏输出 p50 **118.6~120.0 fps**，端到端 `real_at_present` p50 **55~74 ms** |

### 它和"把第二块卡当加速卡"的区别

```text
单卡（现状）                           本工具（双卡）
游戏渲染 ─┐                            [渲染卡] 游戏渲染 ─┐
          ├─ 抢同一块 GPU ─► 掉帧                       ├─ 只多传 colour/MV/depth（小数据）
DLSS-FG 插帧 ─┘                                       ▼
                                       [第二块卡] 解码 → XeFG 插帧 → 自己上屏（VRR）
```

## 核心架构（当前主线 `mgpu_xessmfg`）

```text
┌──────────────────────── 渲染卡（游戏所在的 GPU，游戏进程内）────────────────────────┐
│  Game.exe                                                                           │
│   ├─ dxgi.dll = nvngx_dlssg.dll = fakerFG.dll（垫片）                                │
│   │     · 冒充 DLSS-G / 代理 swapchain：让游戏以为 FG 在"自己的卡"上跑                │
│   │     · NGX 入口经 kernel GetProcAddress 钩接管；sl.interposer.dll 保持真 DLL，        │
│   │       其导出由 MinHook 原地钩（不替换文件）                                        │
│   │     · 抓输入：SL tags（colour / MV / depth / HUDless / 相机 / jitter / reset）    │
│   │     · FgGovernor（生产侧 Supervisor）：游戏态权威（game_fg / game_epoch / 稳定窗） │
│   │       + 用 Job Object(KILL_ON_JOB_CLOSE) + game_pid 自动拉起消费端 Supervisor      │
│   └─ xess_mfg_producer.dll（ProducerRuntime）                                         │
│         · 降采样 + 编码（FR 码流：colour R10 无损 fr_direct / MV 逐位无损 / depth 默认 FP16 近似）│
│         · 写共享槽（协议 v8，16 槽）+ 跨卡共享 fence（split fence）                    │
│         · 限帧器：把游戏输入压到 120/k；GPU busy 采样（探针 / DXGK）                   │
└──────────────────────────────────────────────────────────────────────────────────────┘
        │ ① 数据面：控制块 Local\mgpu_xessmfg_v1（anchor：..._v1_anchor）
        │           数据映射 Local\mgpu_xessmfg_v1_p<pid>_g<gen>：共享槽 + 共享纹理 + fence
        │           同一 publication 里：colour + MV + depth（+ UI，默认关）
        │ ② 控制面：FG Event Bus v2（Local\mgpu_fg_bus_v2）
        │           P(FgGovernor) ↔ S(ConsumerSupervisor) ↔ W(ConsumerWorker)
        │           每条链路双向 1写1读 ring + 命名事件唤醒；ctrl/info 双 lane；
        │           EvHello/EvFullState/EvPing/EvPong/EvBye/EvResync + 会话 sid 生命周期 + 重置事件
        ▼
┌──────────────────────── 消费卡（接显示器 / 面板，独立进程）──────────────────────────┐
│  mgpu_vrr_host.exe（Supervisor 模式；MGPU_FG_SUP_BOUND=1 绑定 game_pid）              │
│   ├─ 会话管理：spawn / early spare 预热 / warm & hot standby / 进程内重置 / 退出回收   │
│   └─ ConsumerWorker（子进程 = 同一 exe，经 env MGPU_FG_WORKER=1 区分）               │
│        ├─ 等槽 fence → 解码 colour / MV / depth（含预取、上采样）→ 组批              │
│        ├─ XeFG：一批输入 → k-1 张插值帧（输出到自有纹理）                            │
│        └─ own presenter：自持 flip 交换链 + waitable + VRR，real + gen0..k-1 逐帧上屏 │
└──────────────────────────────────────────────────────────────────────────────────────┘
```

### 一帧的生命周期

1. 游戏渲染 + DLSS 超分；DLSS-G 的 `Evaluate`（Streamline / NGX / SL tag lane）被 `fakerFG.dll` 接住；
2. `FgGovernor` 判定"游戏正在出 FG 帧"（quiet 窗 + 证据），事件总线上完成会话（`EvSessionRequest → … → EvSessionActive`）；
3. `fakerFG` 记录本帧 colour / MV / depth / 相机 / jitter / reset →
   `xess_mfg_producer.dll` 编码（FR 码流）+ 写共享槽 + Signal 跨卡 fence；
   同时**限帧器**按 `面板刷新率/k` 压住游戏的输入节奏；
4. 消费卡 worker 等槽 fence → 解码 / 上采样 → 组批（colour + MV + depth 来自同一 publication，天然同帧）；
5. presenter 按显示 vblank 节拍把 `real` 和 `k-1` 张生成帧逐帧拷到自己的 flip 链上屏（VRR / waitable）；
6. 反馈：presented / ACK 回到 producer；GPU busy 算出 `F_tail`，`k = ceil(target_fps / F_tail)` 自动换档；
   换档/重置通过事件（`EvStreamPause/Resume`、`EvResetLayout`、`EvResetXefg`…）显式同步。

### 控制面：Supervisor + FG 事件总线

| 角色 | 运行位置 | 唯一负责的事 |
|---|---|---|
| **FgGovernor**（生产侧 Supervisor） | 游戏进程（`fakerFG.dll`） | 游戏态权威：`game_fg`、`game_epoch`、quiet/证据窗；决定何时允许 producer 发布；**自动拉起**消费端 Supervisor（Job Object + `game_pid`，游戏退出自动回收）；驱动事件总线 P 端 |
| **ProducerRuntime** | 游戏进程（`xess_mfg_producer.dll`） | 按会话/epoch 捕获、编码、发布；只服从 FgGovernor 与事件总线握手 |
| **ConsumerSupervisor** | 消费卡（`mgpu_vrr_host.exe`，被拉起或常驻） | 用户意图与会话生命周期：spawn/kill worker、early spare 预热、warm/hot standby（复现台热备实测：同 sid 热切 ≈33 ms 到 ACTIVE、≈113 ms 到 present）、进程内 layout 重置、游戏退出自动退出 |
| **ConsumerWorker** | 消费卡（按需子进程） | 建链/映射/解码/插帧/呈现；只服务当前 `sid` |
| **FG Event Bus v2**（`include/mgpu/transport/fg_bus.h`） | 跨进程共享内存 + 命名事件 | 星形 P↔S↔W；双向 1写1读 ring（ctrl 不可丢 / info 可丢）+ 命名事件唤醒（替代 10 ms 轮询）；`EvHello/EvHelloAck/EvFullState/EvPing/EvPong/EvBye/EvResync`；会话（`EvSessionRequest/Accept → EvPlanUpdate/Applied → EvProducerReady/WorkerReady → EvSessionActive → EvStreamPause/Resume → EvSessionEnd`）；重置（`EvResetSession/Layout/Xefg/Colour`、`EvFlushHistory`）；`EvWorkerStop/Exited/Fault`、`EvPresentReady`、`EvAck` |
| **数据面** | 共享内存槽 + 共享纹理 + fence | 控制块 `Local\mgpu_xessmfg_v1`、anchor `..._v1_anchor`、数据映射 `..._v1_p<pid>_g<gen>`（协议 **v8**）；每帧带 `sid` 过滤；`frame_key` 全局单调 |

> 分权原则：**游戏态只有 FgGovernor 知道，用户开关/worker 生命周期只有 ConsumerSupervisor 知道**，两者都同意才 `ACTIVE`；会话切换、布局/颜色/XeFG 重置都变成显式事件 + 确定性 handler，不再靠"观察对方变了再补救"。

### 关键设计（也是踩过的坑）

| 设计 | 为什么这么做 |
|---|---|
| **颜色走跨卡 stream（延迟优先）**：`MGPU_COLOUR_PROTO=stream`、`MGPU_COLOUR_IMPL=fr_direct`、`MGPU_COLOUR_POST_PRESENT=1`，与 MV/depth 同一发布槽/fence | 4K 颜色跨卡每帧 ~23 MB（fr_direct 压缩），换来**更低的端到端延迟**（WGC 路径的采帧/交接延迟更高，已降级为 `MGPU_COLOUR_PROTO=wgc` 可选）；配合 DMA 拷贝 + 消费端预取，解码开销可控 |
| **同槽同 fence 发布 → 天然同帧**：colour / MV / depth 写进同一 publication，消费端按槽 + `seq/fence` 取批 | 不需要跨流猜帧；`pair2 strict` 实测 100%（画面四角 marker 只是旧 WGC 颜色路径的配对手段，当前 live 配置 `MGPU_MARKER=0`） |
| **FR 码流（`fr_direct`）**：MV 逐位无损；depth 默认 FP16 近似（最大相对距离误差 ~0.09%，`MGPU_DEPTH_FP16=0` 可退回逐位无损）；colour 走 R10 无损码流 | 内容尺寸保持 100%（不降采样）；`MGPU_MVDP_DMA` / `MGPU_COLOUR_DMA` 走异步拷贝 + split fence（`MGPU_STREAM_FENCE=1`） |
| **UI 合成定论放弃**：最新双卡形态 `MGPU_UI_OFF=1`、`MGPU_OWN_UI_MODE=1`（UI 原图路径保留 opt-in） | PRAGMATA 实测：UI 合成让消费卡 GPU 87%→88~92%、k=3 掉到 86~102，收益不抵成本 |
| **自持呈现 + VRR**：own flip 交换链 + waitable + `MGPU_OWN_PRESENT_SYNC=1` + `MAXLAT=4` + 固定 vblank 节拍 | 拿到节拍控制权：一批 k 帧铺在 k 个 vblank 上；欠供交 VRR、不补重复帧；与 XeFG 解耦（worker 流式 Execute → presenter 逐帧 copy/flip） |
| **自动 k 只看 GPU busy**：`T_render = gpu_busy(P90)×safety(1.25) + prodCost`，`F_tail = 1000/T_render`，`k = ceil(target_fps / F_tail)`（`target_fps` 默认 = 面板 VRR 下界，120 Hz→116）；升档即时、降档驻留 600 ms；PRAGMATA 口径 `VERIFY=off`、`UNDER_SLOW_MS=1500`、`IP_MIN=4 / BOUND=0.35` | 曾用翻转计数做 verify → 受 FrameStatistics 采样影响反复误判 UNDO；改成 gpu_busy 单一依赖后 PRAGMATA k=3 稳、undo=0 |
| **两个进程必须分开** | 同一进程里建第二家厂商的 D3D12 设备会死锁；拆开后副卡崩溃/被回收也不带走游戏 |

延伸阅读：链路拆解 [`01_PIPELINE_MAP.md`](mgpu_xessmfg/docs/rewrite/01_PIPELINE_MAP.md)、
不变量 [`02_INVARIANTS.md`](mgpu_xessmfg/docs/rewrite/02_INVARIANTS.md)、
事件总线 [`84_FG_EVENT_BUS_REDESIGN_2026-12-25.md`](mgpu_xessmfg/docs/rewrite/84_FG_EVENT_BUS_REDESIGN_2026-12-25.md)、
Supervisor [`76`](mgpu_xessmfg/docs/rewrite/76_FG_SUPERVISOR_ARCHITECTURE_DESIGN.md) /
[`93`](mgpu_xessmfg/docs/rewrite/93_EARLY_PERSISTENT_SUPERVISOR_2026-12-27.md) /
[`94`](mgpu_xessmfg/docs/rewrite/94_PRODUCER_AUTOLAUNCH_AND_PROCESS_BINDING_2026-12-27.md)。

---

## 实测数字（`mgpu_xessmfg`，1 s 窗，统一配置）

### 五游戏 k 稳定性与端到端延迟

| 游戏 | 时长 | k 分布 | set_k(/min) | out p50 / p10 | real_at_present p50 / p90 |
|---|---|---|---|---|---|
| CP2077 | 206 s | {4:150, 3:48, 5:3, 6:3, 2:2} | 8.4 | 120.0 / 115.2 | 74 / 93 ms |
| Wuchang (UE5) | 101 s | {4:57, 3:22, 5:18, 6:2, 2:2} | 16.6 | 119.9 / 112.1 | 58 / 94 ms |
| PBZ (UE5) | 90 s | {3:55, 4:32, 5:2, 2:1} | 9.3 | 120.0 / 116.7 | 62 / 85 ms |
| Khazan (UE4) | 22 s | {3:19, 4:2, 2:1} | 10.9 | 120.0 / 96.7（含启动） | 57 / 82 ms |
| **PRAGMATA (RE Engine)** | 65 s | {3:55, 4:8, 2:2} | **6.5（undo 0）** | 118.6 / 63.8（含启动） | **55 / 64 ms** |

- 延迟随 tick 走：k=3（25 ms）→ 55~62 ms；k=4（33.3 ms）→ 58~74 ms；`[own] take` p50≈0（交接不是瓶颈）。
- 消费端 worker：`capture 0.8 ms / prepare 0.4 ms`，循环 672~915 次/s；`exec stats fail=0`、`pair2 strict 100%`。
- 测试环境：RTX 3080 Ti 渲染 + RX 6750 GRE 补帧，120 Hz 面板（CP2077 / PRAGMATA 为 4K DLAA；其余各轮见文档）。
- 完整数据与推导：[`102_ROUND_SUMMARY_PRAGMATA_RE_2026-12-28.md`](mgpu_xessmfg/docs/rewrite/102_ROUND_SUMMARY_PRAGMATA_RE_2026-12-28.md)、[`101_PRAGMATA_RE_ENGINE_LIVE_2026-12-27.md`](mgpu_xessmfg/docs/rewrite/101_PRAGMATA_RE_ENGINE_LIVE_2026-12-27.md)。
- 渲染卡额外占用：旧 1.x 版实测总计 +8.5 pp（开 FG 本身 ~3.5 pp + 本工具 MV/depth·WGC 2.5 pp + UI patch 2.5 pp）；
  最新主线关闭 UI 合成，口径以消费端 `out / real_at_present` 为准。

### 已实机验证的游戏

| 游戏 | 引擎 | 说明 |
|---|---|---|
| Cyberpunk 2077 | RED4 | SL/DLSS-G 车道；4K DLAA，自动 k（最新一轮以 k=4 为主，输出 120） |
| Wuchang: Fallen Feathers | UE5 | 引擎判定（Unreal）+ 显式相机字段 + `tag.extent` |
| PBZ | UE5 | SL 车道无 colour tag → HUDless/相机字段路径 |
| The First Berserker: Khazan | UE4 | UE4 适配 |
| PRAGMATA | RE Engine | 双目录部署（`_storage_`）、REFramework 冲突、render pass 内 tag、GPU busy 探针口径（IP_MIN=4 / BOUND=0.35） |

---

## 使用方式（当前主线 `mgpu_xessmfg`）

> 需要：Windows 10 1903+ / 11、D3D12、**两块 GPU**（渲染卡 + 接显示器的消费卡；核显也算）、
> 游戏支持 **DLSS 帧生成**、**无边框 / 窗口化全屏**、单机 / 离线游戏。

### 首次使用前：先把游戏裸跑一遍

装好/下载好游戏后，建议**不带任何补帧文件先启动一次**：进主菜单、实际画面，等游戏的**着色器编译完成**，
并**建立或保存一个存档**，然后退出。
首次启动时游戏往往还在编译着色器，而且没有存档——这时直接挂补帧容易卡顿、掉帧或出现异常。

### 部署：把全部文件复制到游戏根目录

1. 把发布包里的**全部文件**复制到**游戏根目录**（= 游戏 exe 所在目录，例如
   `Cyberpunk 2077\bin\x64`、`...\Project_Plague\Binaries\Win64`）——不需要安装器、不需要改配置、也不用设环境变量。
   - 发布包内含一份**全游戏通用**的 `mgpu_shim.ini`（传输 / 自动 k / 自动拉起等全部开关都配好了），**不要改它**；
   - 其中 `fakerFG.dll` 同时以 `dxgi.dll` / `nvngx_dlssg.dll` 的名字提供，直接覆盖即可；
     `xess_mfg_producer.dll`、`mgpu_vrr_host.exe`、`shaders\*.cso`、`fr_codec.hlsl/.cfg`、`mgpu_shim.ini`
     和自动拉起用的启动脚本都在同一目录；
   - 个别引擎会从子目录读文件（如 PRAGMATA 的 `_storage_\`），把上述文件再放一份过去即可。
2. 启动游戏，在设置里开启 **DLSS 帧生成**（无边框 / 窗口化全屏）——其余全自动：
   游戏里的 `fakerFG / FgGovernor` 会自动拉起 `mgpu_vrr_host.exe`（Job Object `KILL_ON_JOB_CLOSE` + `game_pid` 绑定），
   early spare 预热 → `EvSessionRequest` → `ACTIVE` → 首帧上屏；**游戏退出时消费端自动回收**，无需手动开关。
3. 日志默认写在游戏 exe 目录（`fakerFG.log`、`xm_producer.log` 等）。

> 开发 / 排障脚本（逐游戏 launcher、`MGPU_LOG_DIR`、事件时延与数据集分析）在
> [`mgpu_xessmfg/tools/perf/win/`](mgpu_xessmfg/tools/perf/win)——普通使用不需要它们。

### 构建

```bash
# 平台无关的控制核 + 离线单测（Linux / WSL，不需要 Windows）
cmake -S mgpu_xessmfg -B build && cmake --build build -j
ctest --test-dir build

# Windows 全量（MSVC 2022 + Windows SDK 含 fxc；CMake 预设 windows-x64）
cd mgpu_xessmfg
scripts\build_windows.bat        :: cmake --preset windows-x64 + ctest + mgpu_probe
```

- 第三方头/库不入库，按 [`docs/ops/DEPENDENCIES.md`](docs/ops/DEPENDENCIES.md) 拉取（FidelityFX / XeSS SDK、MinHook；NVIDIA DLSS/Streamline 头仅契约参考；MFG-Unlocker 可选）。
- 运行时：消费卡需要 Intel XeSS 运行时（`libxess_fg.dll` / `libxell.dll`，v3.0.2，自 Intel SDK 获取，见下[许可证](#许可证与第三方--致谢)）。
- 离线单测：Linux 下 62 套中 55 套通过，其余 7 套是协议版本演进（v7→v8 等）后尚未同步的旧断言，正在更新中。

### 通用 `mgpu_shim.ini` 里已配好的主要开关（供查阅，无需修改）

| 组 | 键（值） | 含义 |
|---|---|---|
| 控制面 | `MGPU_FG_BUS=1`、`MGPU_FG_SUP_AUTOLAUNCH=1`、`MGPU_FG_SUP_LAUNCHER=…`、`MGPU_FG_ON_QUIET_MS=600`、`MGPU_FG_OFF_GRACE_MS=1500` | 事件总线 + 自动拉起消费端 + FG 开关稳定窗/宽限 |
| 消费端 | `MGPU_FG_SUP_BOUND=1`、`MGPU_FG_SUP_EARLY=1`、`MGPU_FG_WARM_STANDBY=1`、`MGPU_FG_HOT_STANDBY=1`、`MGPU_BUS_INPROC_RESET=1` | 绑定 game_pid、early spare、热备、同 canvas 进程内重置 |
| 传输 | `MGPU_COLOUR_PROTO=stream`、`MGPU_COLOUR_IMPL=fr_direct`、`MGPU_COLOUR_POST_PRESENT=1`、`MGPU_MV_IMPL=fr_direct`、`MGPU_DP_IMPL=fr_direct`、`MGPU_STREAM_FENCE=1`、`MGPU_XM_SLOTS=16`、`MGPU_DEPTH_FP16=1` | 颜色/MV/depth 跨卡 + 同槽同 fence 发布 |
| 自动 k | `MGPU_K_CEILING=1`、`MGPU_K_CEILING_START_K=2`、`MGPU_K_CEIL_WARMUP_MS=2000`、`MGPU_PF_DEPTH=2`、`MGPU_PF_RATCHET=0` | 自动换档（k 只由 GPU busy 决定）与预取深度 |
| 呈现 | `MGPU_OWN_WAITABLE=1`、`MGPU_OWN_PRESENT_SYNC=1`、`MGPU_OWN_MAXLAT=4`、`MGPU_OWN_STREAM_EXEC=1`、`MGPU_OWN_PACE=0`、`MGPU_OWN_ASYNC=1` | 自持 flip 链 + VRR；流式 Execute；节拍不额外限速 |
| UI | `MGPU_UI_OFF=1`、`MGPU_OWN_UI_MODE=1` | 双卡不做 UI 合成（opt-in 保留路径 A） |

> `MGPU_*` 优先级：进程环境变量 > `mgpu_shim.ini`（exe 同目录）> 代码默认值。
> 引擎/SL 车道的兼容项（`MGPU_SL_TAG_LANE` / `MGPU_FAKE_SL_PLAYER` / `MGPU_STRIP_DLSSG` 等）在代码里默认开启，
> 个别游戏的差异项（如 PRAGMATA 的 GPU busy 探针口径）已在发布包 ini 内预置。

---

## 仓库结构

```text
mgpu_xessmfg/            当前主线（本 README 描述的全部内容）
  src/shim/              fakerFG 垫片：dxgi/nvngx 代理、SL 导出 hook 配套、DLSS-G provider、producer sink
  src/producer/          NGX/SL 前端与架构伪装（kernel GetProcAddress 钩、interposer 导出原地钩）
  src/transport/         xm 共享内存协议 v8（槽/流/编码/发布）、FG Event Bus v2、WGC/stream 颜色
  src/runtime/           FgGovernor、ConsumerSupervisor/Worker、own presenter、host pipeline、k 控制
  src/fg/                XeFG 后端、pacing/flip meter、xefg_mfg 端口（MFG-Unlocker 派生）等
  include/mgpu/          控制核/协议/传输/呈现/运行的纯头（Linux 可单测）
  shaders/               FR codec、colour、hudless、ui、marker 等 HLSL
  tests/                 离线单测（cmake + ctest）
  tools/perf/win/        开发/排障脚本（deploy_* / start_*_live / prod_* / cons_*）与离线分析器
  docs/rewrite/          重写规划与逐轮数据（00–104 号，README 是索引）
  release/               正式发布包用的通用文件（mgpu_shim.ini / mgpu_launch.bat / 使用说明）
docs/                    项目级文档（design / findings / ops / bilibili / 视频讲稿）
third_party/             本地第三方依赖（不入库；见 docs/ops/DEPENDENCIES.md）
```

**历史版本（保留作对照，不再发展）**：`lock_frame/`（上一代固定 2x/3x/4x + 图形界面版，1.3.3，见 [`lock_frame/README_1.3.3.md`](lock_frame/README_1.3.3.md)）；
`dynamic_frame/`（动态倍率 C-target 原型）；`src/`（最早 ReShade add-on + bridge 实验版）。

## 路线图

- **FSR 输入 → FSR 输出**：让 **A 卡当渲染卡**（A 卡游戏只有 FSR2/FSR3）；已通读 OptiScaler 的 FFX 实现并出方案：
  [`104_FSR_IN_FSR_OUT_OPTISCALER_REVIEW_AND_PLAN_2026-12-28.md`](mgpu_xessmfg/docs/rewrite/104_FSR_IN_FSR_OUT_OPTISCALER_REVIEW_AND_PLAN_2026-12-28.md)
  （输入抓 FFX API → 现有传输 → 消费卡 headless FSR3 FG 输出）。
- 自动 k 收敛（Wuchang 仍偏抖）、更多游戏适配、延迟继续压。
- 文档：[`mgpu_xessmfg/docs/rewrite/99_ROADMAP.md`](mgpu_xessmfg/docs/rewrite/99_ROADMAP.md)。

## 已知限制与免责声明

- **仅限单机 / 离线游戏**。带反作弊的在线游戏**不要用**（会触发反作弊 / 封号，也别试）。
- **不支持独占全屏**：请用无边框 / 窗口化全屏（需要窗口化交换链 + flip 模型）。
- 需要 **两块 GPU**（核显 + 独显也算）；只有一块显卡也能跑，但插帧会和游戏抢同一块 GPU（不推荐）。
- 游戏需支持 **DLSS 帧生成**（当前主线通过 DLSS-G / Streamline / NGX 触发；FSR 输入是下一阶段）。
- HDR：要求 R10 / HDR10；SDR 标题自动退化。
- UI：最新主线双卡形态不做 UI 合成（`MGPU_UI_OFF=1`）；1.x 旧版的支撑域 patch 路径保留为 opt-in。
- 仓库**不含任何游戏资产、反编译产物或游戏补丁**；`docs/` 中出现的游戏名仅用于说明实测环境。
- 本项目与 AMD / Intel / NVIDIA / ReShade 等公司无任何隶属或背书关系；相关名称是其各自所有者的商标。
- 软件按 GPL-3.0 "AS IS" 提供，不附带任何担保；使用风险自负。
- `xefg_unlock` / MFG 解锁（运行时修改 `libxess_fg.dll` / `libxell.dll` 的字节）仅供个人研究，
  可能违反 Intel 许可与游戏反作弊校验，详见 [`docs/ops/LEGAL.md`](docs/ops/LEGAL.md)。

## 文档索引

| 想了解 | 看这里 |
|---|---|
| 视频 / PPT 讲稿 | [`docs/PRESENTATION_PPT_SCRIPT.md`](docs/PRESENTATION_PPT_SCRIPT.md) |
| 小白上手（旧图形界面版） | [`docs/bilibili/使用说明.md`](docs/bilibili/使用说明.md) |
| 最新主线重写规划（00–104 号） | [`mgpu_xessmfg/docs/rewrite/README.md`](mgpu_xessmfg/docs/rewrite/README.md) |
| 本轮收口（自动 k / 五游戏 / 基线） | [`102_ROUND_SUMMARY_PRAGMATA_RE_2026-12-28.md`](mgpu_xessmfg/docs/rewrite/102_ROUND_SUMMARY_PRAGMATA_RE_2026-12-28.md) |
| 事件总线 / Supervisor / 自动拉起 | [`84`](mgpu_xessmfg/docs/rewrite/84_FG_EVENT_BUS_REDESIGN_2026-12-25.md) · [`76`](mgpu_xessmfg/docs/rewrite/76_FG_SUPERVISOR_ARCHITECTURE_DESIGN.md) · [`93`](mgpu_xessmfg/docs/rewrite/93_EARLY_PERSISTENT_SUPERVISOR_2026-12-27.md) · [`94`](mgpu_xessmfg/docs/rewrite/94_PRODUCER_AUTOLAUNCH_AND_PROCESS_BINDING_2026-12-27.md) |
| 下一话题（FSR 双卡链路） | [`103`](mgpu_xessmfg/docs/rewrite/103_NEXT_FSR_FSR_DUALGPU_OPTISCALER_2026-12-28.md) · [`104`](mgpu_xessmfg/docs/rewrite/104_FSR_IN_FSR_OUT_OPTISCALER_REVIEW_AND_PLAN_2026-12-28.md) |
| 构建 / 依赖 / 合规 | [`BUILD.md`](docs/ops/BUILD.md) · [`DEPENDENCIES.md`](docs/ops/DEPENDENCIES.md) · [`LEGAL.md`](docs/ops/LEGAL.md) |
| 早期架构与踩坑（v0~1.x） | [`ARCHITECTURE.md`](docs/design/ARCHITECTURE.md) · [`CONCLUSIONS.md`](docs/findings/CONCLUSIONS.md) · [`FINAL_CONFIG.md`](docs/findings/FINAL_CONFIG.md) |

## 许可证与第三方 · 致谢

- 项目本体：**GPL-3.0-or-later**（[`LICENSE`](LICENSE) / [`NOTICE`](NOTICE)）。
  选择 GPL-3.0 的直接原因：参考/移植了 **OptiScaler**（GPL-3.0）与 **MFG-Unlocker**（MIT）的实现，
  逐项归因见 [`NOTICE`](NOTICE) 与 [`docs/ops/LEGAL.md`](docs/ops/LEGAL.md)。
- 第三方（许可 / 获取方式）：
  - **AMD FidelityFX SDK**（MIT）——FFX / 光流头与 ffx_api；
  - **Intel XeSS SDK v3.0.2**（Intel Simplified Software License）——`libxess_fg.dll` / `libxell.dll` 需自行从 Intel 获取，**本仓库源码不附带**；再分发须原样保留许可声明、不得修改；
  - **NVIDIA DLSS / Streamline SDK**（NVIDIA RTX SDKs License）——仅头文件/契约参考；
  - **MinHook**（BSD-2-Clause）、**nlohmann/json**（MIT）、**ReShade**（BSD-3-Clause，仅旧版 add-on 时代）。
- 感谢 OptiScaler、MFG-Unlocker、Magpie、ReShade、dlssg_for_sm86 等开源/社区项目提供的参考与工具。

## English (short)

**mgpu** is a dual-GPU frame-generation toolkit for Windows / DirectX 12: the game renders (and upscales)
on the primary GPU while a second GPU (iGPU or secondary dGPU) decodes, interpolates (XeSS-FG) and presents
the frames with its own flip chain / VRR, turning 30 / 40 / 60 fps into 120 fps without replacing your GPU.
Colour, motion vectors and depth are encoded with the FR codec (colour R10 lossless, MV bit-exact, depth FP16
near-lossless by default) and published into a shared slot ring with cross-adapter
fences; a dual-side supervisor and a shared-memory event bus (FgGovernor ↔ ConsumerSupervisor ↔ ConsumerWorker)
manage sessions, layout resets and hot-standby workers, and the render card auto-launches the consumer side
(Job Object + game_pid) on game start. Automatic `k` is driven by GPU-busy measurements. Verified on
Cyberpunk 2077, Wuchang, PBZ, Khazan and PRAGMATA. **Single-player / offline games only — do not use with
anti-cheat protected online games.** Licensed under GPL-3.0-or-later; see [`NOTICE`](NOTICE).

## 反馈

- Issue：<https://github.com/coder-648/mgpu-xessmfg/issues>
- 标题建议：`bug：<一句话现象>` 或 `游戏支持：<游戏名>`；请附游戏名、显卡型号、是否开 DLSS FG，
  以及 `logs\inst<game>_live\{prod,cons}` 的日志（`fakerFG.log`、producer 日志、`game*_consumer.log`、`worker_*.log`）。





