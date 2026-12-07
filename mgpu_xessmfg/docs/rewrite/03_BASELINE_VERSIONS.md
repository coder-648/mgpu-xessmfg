# 03 两版基线对照（lock_frame vs dynamic_frame）

> 目的：把“以谁为准”落到文件/行。所有数字来自本仓库当前快照（2026-12）。
> 只描述事实，不做评价；评价与处置见 `04_RESIDUE_LEDGER.md`。

## 3.1 规模与组成

| 项 | lock_frame | dynamic_frame | 说明 |
|---|---|---|---|
| C/C++（不含 ui） | ~18.1k 行 | ~22.7k 行 | modules + producer + faker_fg + include |
| `modules/*.inc`（不含 `input_quirks_data.h`） | 16,987 | 22,725 | 单 TU 拼装；dynamic 多 012/013 与扩展 |
| `040_cadence.inc` | 1,857 | 2,750 | dynamic 增加 df 控制/FSM/决策/网格 |
| `160_main.inc` | 1,702 | 3,646 | dynamic 增加 presenter/ready queue/三态/限帧发布 |
| `140_frame.inc` | 2,526 | 3,347 | dynamic 增加 1X 早退、配对健康、UI patch 分支 |
| `producer/producer.cpp` | 5,093 | 6,607 | dynamic 增加 credit 限帧/DfSync/cap/时间戳 |
| `faker_fg/` | 同源 | 同源（+~700 行） | backend/provider/hooks 少量增强 |
| `include/mgpu_shared.h` | 637 | 948 | dynamic 增加 DfSync/df-v1/v2 字段 |
| `ui/mgpu_ui.cpp` | 7,585 | 7,631 | 基本一致 |

`dynamic_frame` 独有源文件/头：`012_metrics.inc`、`013_render_side.inc`、
`include/{mgpu_pair_core,mgpu_output_stats,xefg_dyn,xefg_dynamic_count,xefg_unlock}.h`。
两版入口分别是 `lock_frame/lock_frame.cpp` 与 `dynamic_frame/dynamic_frame.cpp`：
它们只做 include 顺序与全局初始化，实现都在 `modules/*.inc`（单 TU）。

## 3.2 模块清单与职责（两版顺序一致）

| 模块 | 行数（lock/dyn） | 职责 | 重写块 |
|---|---|---|---|
| `010_platform` | 229/244 | 日志、路径、计时、进程/线程基础 | 20 |
| `012_metrics` | —/727 | run.json / windows.jsonl / events.jsonl / 逐帧 trace | 19 |
| `013_render_side` | —/848 | PDH GPU 引擎/显存、NVML 时钟/温度（只读） | 19 |
| `020_state_overlay` | 1223/1290 | 全局状态、参数、共享视图、overlay 窗口、相机矩阵 | 12/14/16 |
| `025_input_quirks` | 195/195 | 每游戏输入修正（MV/depth 约定） | 11/15 |
| `030_devices_capture_fg` | 607/683 | 选卡、D3D11/12 设备、WGC、XeFG init/SetEnabled/interp | 10/14/17 |
| `040_cadence` | 1857/2750 | cadence、frameRenderTime、MFG、df 控制/FSM/决策/网格 | 17/18 |
| `050_shaders` | 459/475 | 运行时 CSO 嵌入与 PSO 创建 | 13/16 |
| `060_frame_io` | 1876/1931 | 输出统计、fence、发布队列、流几何、本地拷贝、码流解码 | 12/13/14 |
| `070_osd` | 334/445 | OSD 叠加与指标面 | 19 |
| `080_warp_upsample` | 499/595 | MV/depth 联合重建/上采样、OF warp 辅助 | 15 |
| `085_ui_unblend` | 1991/1991 | UI unblend（mode 4）、patch（mode 5）、occ、synth | 16 |
| `090_stream_auto` | 317/317 | 流自适应（StreamPercent 反馈，A/B only） | 22 |
| `100_convert_warp` | 288/289 | 颜色转换/重采样（HDR10/scRGB） | 14 |
| `110_pair_dump` | 311/352 | 配对/dump + **qpc/精确等待** | 20/22 |
| `115_marker` | 676/704 | 四角 marker 解码、配对健康、session reset | 11/12 |
| `118_tag_dump` | 318/318 | tag 前后 buffer 视觉核对 | 17/19 |
| `120_dump_of` | 728/728 | 光流 dump/诊断 | 15/19 |
| `130_input_cache` | 603/604 | 本地输入缓存与槽回收 | 12/13 |
| `140_frame` | 2526/3347 | 单帧主流程（配对→重建→tag→present） | 13–17 |
| `150_probe_mfg` | 247/247 | MFG 解锁/模型选择（每进程） | 22 |
| `160_main` | 1702/3646 | 参数、启动、捕获/present 循环、控制核 | 17/18/21 |

非数据面但同属系统的源（必须在规划里有归属）：

| 源 | 行数（lock/dyn） | 职责 | 块 |
|---|---|---|---|
| `ui/mgpu_ui.cpp` | 7585/7631 | 选游戏/profile/安装/还原/启动/统计/日志/双语/UIA | 21 |
| `modules/090_stream_auto` | 317/317 | StreamPercent 慢控制器（A/B） | 22 |
| `modules/110_pair_dump` | 311/352 | 配对/dump + **qpc/精确等待** | 22（时间→20） |
| `modules/118_tag_dump` | 318/318 | tag 前 BMP/meta dump | 22 |
| `modules/120_dump_of` | 728/728 | 光流 dump/诊断 | 22 |
| `modules/130_input_cache` | 603/604 | ack 窗口/退役队列/预取/独立拷贝队列 | 12/13 |
| `modules/150_probe_mfg` | 247/247 | MFG 模型/程序选择 | 22 |
| `include/{xefg_unlock,xefg_dyn,xefg_dynamic_count}.h` | — | 解锁/加载/实验控制器 | 22 |
| `include/mgpu_output_stats.h` | — | 输出节奏纯计算 | 19 |

## 3.3 `faker_fg/`（两版同源，注入与记录的事实）

| 文件 | 行数 | 事实 |
|---|---|---|
| `proxy_dxgi.cpp` | 600/644 | DXGI 工厂/swapchain 代理；`CreateSwapChainForHwnd` 路径；别名部署 |
| `proxy_kernel.cpp` | 552/552 | LoadLibrary/GetProcAddress 拦截；只路由 FG；架构伪装 |
| `proxy_ngx.cpp` | — | DLSS-SR（NGX）入口代理；给 Upscaler lane 提供输入 |
| `proxy_ffx.cpp` | — | FSR（ffxDispatch）输入 lane 代理 |
| `nvapi_arch.cpp` | — | NVAPI 架构/能力伪装辅助（与 proxy_kernel 的 spoof 配合） |
| `mv_resample.cpp` | 249/249 | 生产侧 MV 重采样/缩放（与 consumer upsample 对应） |
| `fakerFG.def` | — | 导出表（DXGI/NGX/SL 别名所需） |
| `fg_swapchain.h` | — | XeFG 代理 swapchain 的 facade（Present/Resize 转发） |
| `mgpu_producer_api.h` | 76/90 | fakerFG ↔ producer 的 C ABI（记录/事件） |
| `proxy_nvngx.cpp` | 1198/1202 | NVSDK_NGX 导出转发；只拦 DLSS-G 的 CreateFeature/Evaluate |
| `proxy_streamline.cpp` | 1696/1697 | sl.interposer 代理；`slSetConstants` 捕获相机/矩阵；DLSSG SetOptions 门控 |
| `provider.cpp` | 568/674 | 回答 DLSS-G；`harvest()` 把参数块变成 `MgpuFgFrame` |
| `faker_fg.cpp` | 1179/1208 | 配置/日志/记录 API；`publish_record` 去重（同 present 只发一次） |
| `backend_xefg.cpp` | 2064/2228 | XeFG 上下文、swapchain 代理、tag、SetPresentId、Present、结果码 |
| `fg_swapchain_hooks.cpp` | 403/725 | XeFG 链 vtable detour（Present/Resize/Fullscreen/waitable） |
| `passes.cpp` | 702/702 | marker/HUD copy/render UI 的 PSO 与 dispatch |
| `producer_link.cpp` | 88/107 | 加载 producer DLL 并转发 Present/Evaluate 事件 |

关键事实（行号）：

- `provider.cpp:110-257`：`harvest()` 逐参数读取；`f.flags |= CMD_OPEN` 只在
  Evaluate 的开放 list 上成立（`provider.cpp:248-251`）。
- `faker_fg.cpp:797-881`：`publish_record` 用 `g_record_pending` + 100 ms 陈旧阈值
  解决“一个 present 多条 lane 重复发布”（`:794`）。
- `backend_xefg.cpp:1-22`：XeFG **自己创建** swapchain（Desc 路线），因此 Present
  由库执行；tag 只声明 COMMON，backbuffer 不 tag。
- `fg_swapchain_hooks.cpp:1-14`：对 XeFG 自有链做具体对象 vtable detour，
  与 OptiScaler 同法；非该链一律转发。

## 3.4 producer（共享传输 + 限帧）

- 头部注释声明职责：fakerFG record → barrier+CopyTextureRegion；Present → frames +
  Signal（`producer.cpp:1-16`）。
- 布局：`layout_streams()` 一次把 5 条流按容量排进 mapping，`slots` 由 ini
  `TransportSlots` 决定；MV/depth 可切 codec（字节槽），UI/HUDless 可用短环
  （`producer.cpp:981-1086`）。
- 拷贝：`copy_stream()` 处理格式/尺寸/状态；COPY list 不能 barrier，因此只在
  state 已匹配时使用（`producer.cpp:2766-2884`）。
- 发布：`publish_frame()` 每源帧一次（按 seq 去重），写 `frames[slot]` 元数据 +
  per-slot fence（`producer.cpp:5598` 起）；`published`/`pub_seq` 是消费者唯一依据。
- 限帧：`df_present_credit_wait()` 是唯一速率机制（`producer.cpp:5145-5596`）：
  - tick = `k × (1/refresh_hz)`；`refresh_hz` 由消费者发布，生产者在本地推导周期；
  - `s_next += tick`，迟到 clamp 到 now；
  - 豁免：presented==0 / state≠RUN / 心跳 >200 ms / 发布调用 <60；
  - **不**因 `pace.gen` 重锚（0.194 修正，`:5304-5329`）；
  - 心跳判活用 `now >= s_ack_qpc`（0.194 修正，`:5371-5377`）。
- 测量：`gts_*` 在游戏队列上落 begin/endw/present 三个 GPU timestamp，
  同一 fid 才成样本；每 500 ms 发布 `cap.work_p50/p95/mean`（`producer.cpp:6041-6383`）。

## 3.5 dynamic_frame 消费者（控制 + 呈现）

- `dynamic_frame.cpp:137-158`：模块单 TU 顺序；`040` 在 `030` 之后、`060` 之前，
  `140` 在 `160` 之前。
- 配对：`115_marker.inc:514-646` 解码四角 marker → `mgpu_pair::find_exact`
  （frame_id 低 12 位 + ms12 圆距 120 ms）；无匹配显式返回，不猜。
- 三态机：`160_main.inc:2440-2540`（`s_phase ∈ {kRun,kMeasure,kState1x}`）；
  规则：want_1x 立即 1X；退出 1X 100 ms 去抖 + 3 s 最小重测；尺寸变化直接 MEASURE；
  MEASURE 稳定（3 样本极差/中位 <5%）或 8 s 超时 → DECIDE 一次。
- 决策：`040_cadence.inc:2166-2178` `df_k_from_w()`；`160_main.inc:2626-2652`
  只在 MEASURE 退出时调用，`w` 取 `cap.work_p50`。
- 换档：`160_main.inc:2727-2771` 一次整体 reset：推 `presented_seq=pub_seq`、
  清 ready、清批间距、`SetEnabled(false/true)` + 强制 interp。
- 呈现：`160_main.inc:3225-3460`：永远抽干 WGC 池；队列满丢最旧；
  RUN 到达驱动 + 0.6 vb 地板；无新帧跳过（`K_skip_empty`）；VRR 下 `Present(sync=1)`。
- 1X：`df_fg_fsm`（`040_cadence.inc:1900-1933`，调用点 `160_main.inc:3029`）以
  OFF/ARMED/RUN/FAULT 显式状态
  驱停下游（XeFG/tag/预取/配对/UI），避免“先启用再发现没输入”的窗口。

## 3.6 指标与渲染侧测量（dynamic 独有）

- `012_metrics.inc`：`frames.jsonl`（每批一行）、`windows.jsonl`（每窗聚合）、
  `events.jsonl`（换档/门控/故障）、`trace.jsonl`（逐发布，`--df-trace`）。
  原则是“采集一次、派生多次；EMA 只给控制用；每个量带单位与口径”。
- `013_render_side.inc`：PDH `GPU Engine`（3D/Copy，pid×LUID）、
  `GPU Process Memory`（Local/NonLocal）、DXGI `QueryVideoMemoryInfo`、NVML。
  全部只读，250 ms/1 s 节流，失败即降级；提供 `R1–R12` 字段。
- `DfSync` 热页：`link[]` 三条链路直方图、`pub_ring`、`cap`、`pace`、`fg_*`。

## 3.7 测试与工具（两版的“经验资产”）

- `tests/df_*`（约 20 组）离线校验控制纯函数、脚本参数、指标判据；
  `tests/pair_core`、`tests/gpu_codec`、`tests/lossless_bench` 校验配对与码流。
- `scripts/df_solver.py`、`df_wave.py`、`df_rate_check.py`、`df_switch.py`、
  `analyze_windows.py`：把 JSONL 变成判据（p50/p95、换档、波动、切档代价）。
- 这些工具是重写的**验收语言**：新工程必须能产出同样的字段（块 19），
  否则无法与旧数据对照。

> 其他目录：`src/` 是更早的 `bridge`/`xess_mfg_consumer`/`xess_mfg_producer` fork
> （单文件/模块混合），`dist/` 是历史发布包；它们**只作历史参考**，不进入重写基线。
> 若某条结论只在 `src/` 出现，必须回到 `lock_frame`/`dynamic_frame` 复核。
