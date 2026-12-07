# 99 路线图与落地记录（Roadmap）

> 每个里程碑都是“可验收的完成”，不是“写完代码”。状态标记：
> ✅ 完成（离线/编译） · 🟡 部分 · ⏳ 待做 · 🔬 需真机。
>
> **执行顺序以 [`06_EXECUTION_PLAN.md`](06_EXECUTION_PLAN.md) 的 P0–P8 / G0–G8 为准**；
> 本文的 M0–M10 是历史/总览视图，二者不冲突但不要混用编号。
>
> **当前两大阻塞**（真机前必须清）：① producer/consumer 协议未统一（12.6）；
> ② consumer 控制输入仍是骨架（18.11）。

## M0 契约与文档（✅ 本次）

- 本目录 00–07 + 03/04 + 10–22 + 99：策略、整体设计、**完整落地规划**、组件索引、
  链路拆解、不变量、两版对照、残留台账、逐块方案（含 UI/辅助）、路线图。
- 新对话启动指令：`KICKOFF.md`（P0–P7 完成前不做真机）。
- 验收：每块有“验证版事实（文件/行）→ 问题 → 方案 → 验收”；不变量可被代码/测试引用；
  文档自检脚本（README）全部引用可解析。

## M1 纯控制核（✅）

- 限帧器（同值不重锚、迟到 clamp）、门控（同帧 ack 算活）、决策（单一 `w`）、
  三态机（事件驱动、去抖/超时/最小重测）、心跳安全阀。
- 验收：`test_core.cpp` 全绿；离线回放与真机结论一致。

## M2 传输纯逻辑（✅）

- `FrameRing`（发布/配对/安全槽/ack）、`ReadyQueue`（满丢最旧）、`drain_to_empty`、
  `MvRingShared` POD、`xm_protocol` v1。
- 验收：`test_transport.cpp` / `test_xm_protocol.cpp`。

## M3 呈现 / 指标 / 运行时编排（✅）

- `MetricSink`（热路径累加 + rotate + 后台写）、`decide_present`（到达驱动 +
  0.6 vb 地板 + 欠费跳过）、`Presenter`、`ConsumerControl`、`ProducerLimiter`、
  `WorkSampler`/`cap` 闭环、`ConsumerPipeline`/`ProducerPipeline`、`ConsumerRuntime`。
- 验收：`test_metrics*`、`test_present*`、`test_consumer*`、`test_producer*`、
  `test_cap_loop`、`test_integration`（70 fps→60.2/s，k×out≈120）。

## M4 Windows 编链（🟡）

- 目标：`mgpu_fakerfg` / `mgpu_producer` / `mgpu_consumer` / `mgpu_win_*` 全部 MSVC 编链。
- 现状：组件与 main 已写，脚本可跑；`PROBE OK`。
- 验收：三个产物可加载/启动，日志出现 `shim/producer/consumer` 各自 banner。

## M5 块 13/15/16 的参考实现（🟡 本次推进）

| 项 | 文件 | 状态 |
|---|---|---|
| v2.2 无损码流（mode 0/1/2/3、TileLen、264 字槽） | `include/mgpu/fg/lossless_codec.h` | ✅ 本次重写 + 单测 |
| UI 支撑域（mask/patch/H'/occupancy） | `include/mgpu/fg/ui_patch.h` | ✅ 本次新增 + 单测 |
| 容量/几何规划（MV==depth、64K、预算） | `include/mgpu/transport/stream_plan.h` | ✅ 本次新增 + 单测 |
| 颜色/光流参考 | `colour_pipeline.h` / `optical_flow.h` | ✅ 已有 |
| GPU shader/接线 | `src/fg/*_win.cpp`, shaders | ⏳ 下一步 |

- 验收：新增测试全绿；码流任意输入逐位往返；`plan_ring` 对非法几何返回错误。

## M6 真机 Track B 接线（✅ P0-4 + P1…P7 代码完成；真机 P8 待用户启动）

前置（必须先做，见 12.6/18.11）：
1. **协议统一**：✅ P1 完成。fakerFG 侧：`MgpuFgGetApi` + `producer_loader` 加载
   `xess_mfg_producer.dll` + `api_start`；producer 侧：DfSync 校验、16 槽 `pick_slot`、
   `ProducerPacer` 精确等待、session/ack、`acc_p50/p90`；consumer 侧：只留 `XmConsumer`、
   写 session、present 后 ack、静态 pace、`kmin=2`；`producer/faker_fg` 旧副本按 P0-4 删除。
   离线：`test_xm_session` + `mgpu_probe`（1000 帧）全绿。**P2（producer 数据面）已完成**：present-staged 拷贝+frame fence、16 槽
   `xm_layout`、三时间戳→`cap`、UI patch 闸门、FG 门控（sl thunk）、相机块填充、
   码流默认关（决策 B）；marker 4×4 盖章实现但默认关（`MGPU_MARKER`）。
   **P3（consumer 数据面）已完成**：颜色/HUDless/码流/marker 改**构建期 CSO**、
   marker 4×4 多数票读回、1X 门控、设备移除/FAULT 退出。
   **P4（控制收口）已完成**：`w=cap.work_p50`、MEASURE 稳定/超时、DECIDE 一次、
   `shift_gen` 重锚+清环、1X/MEASURE 豁免、`k owner=df`。
   **P5（指标）已完成**：schema 扩展、事件行导出、producer JSONL、`output_stats`、`analyze.py` 新口径。
   **P6/P7 已完成**：`ini_map`/`deploy_plan`/`launch_plan`/`mgpu_cli`、诊断包、
   quirks=log、安全默认、无第二控制器。
   **停止点**：P0–P7 全部落地、`ctest` 34/34 全绿。
   **P8 入口已就绪**：`E:\mgpu_trackb_test`（`docs/rewrite/23_TESTHARNESS.md`），
   用户点 01→02→03→04 即可开始 S0；还原用 06。
2. **控制接线**：把 `WorkSampler`（cap→w）、`ConsumerControl`（MEASURE 清环/
   `shift_gen`/`qpc_period`）、`ConsumerPipeline`（ready/ack）串成显式链；
   `consumer_main_win.cpp` 当前只是行为规格骨架（w=present interval、无 want_1x/size_event）。

顺序（每步都能回退到 Track A）：

1. **最小部署**（不碰 dxgi/sl）：验证 `slots>0`、`head` 增长、`mv/depth` 格式正确；
2. 上 Streamline 代理让 `cam_valid=1`；
3. 开 upsample/codec A/B，确认 `pair exact` 与画面；
4. 开限帧：`acc_p50≈tick`、`K_drop_oldest=0`、`out_hz≈C`；
5. 三态/换档：菜单进出无冻结、`K_k_switches` 只在事件处；
6. UI patch：开 HUD 前后无重影、`unblend_error<1/255`。

## M7 控制收敛（🔬 真机）

- 判据：x2 原生 88→60 的 `acc_p90−p50 ≤ 0.1 ms`；x3 低负载不“卡”；
  `K_1x_mv≈0`；`K_fgr_3≈0`。
- 若仍有抖动：按 `DUAL_GPU_FG_DESIGN §10.3` 的三数判读，先查限帧器，再查 WGC 抖动，
  最后才考虑换 FG 后端（FSR3-FG）。

## M8 外壳 UI / 安装（⏳）

- 先落纯逻辑：`deploy_plan`（安装/还原/回滚）、`ini_map`（唯一配置 schema）、
  `launch_plan`（exe/args/cwd/env）、`input_quirks` 匹配；全部 Linux 单测。
- 再接 Win32 文件/进程层；绘制层最后迁移。验收：安装→启动→还原可逆，
  profile 与 ini 不漂移，统计 1 s 内刷新。

## M9 辅助 / 诊断（⏳）

- `output_stats` 迁入 `metrics/` 并单测；OSD 默认关；tag/OF/配对 dump 仅显式开启。
- 删除/隔离第二控制器：`--dyn-mfg`、`--interp-auto`、`--interp-cadence`、`--df-beat`、
  `090_stream_auto` 不进入发布路径；启动日志 `k owner=df`。
- 验收：默认参数下 `K_*` 与 Track A 对齐；打开诊断不改变控制/呈现语义。

## M10 收口与旧仓退役（⏳）

- 指标 schema 与旧 JSONL 对齐；`analyze.py` 能产旧报告；
- 部署/还原/诊断一键化；
- 旧仓只保留为参考标签（不再构建）。

## 风险与回退

| 风险 | 影响 | 回退 |
|---|---|---|
| 单像素 marker 在滤镜下读错 | 配对失败 → 1X | 升级为四角块+CRC8（proto 接口不变） |
| v2.2 码流实现与 shader 不一致 | 花屏 | 默认 `codec=0`（纹理路径）；码流仅 A/B |
| XeFG Desc 初始化参数差异 | 白屏 | Track A 二进制对照；结果码日志定位 |
| UI patch 支撑域阈值不当 | 重影/带宽 | 关闭 `UiPatch` 走 Game/Hudless 路线 |
| 第三方/移植代码许可不清（`xefg_dynamic_count.h` 注释矛盾、`xefg_unlock`） | 发布合规风险 | 不进入发布树；仅实验分支，保留 NOTICE；需要时重新实现 |
| 真机驱动差异 | 崩溃/设备移除 | 保留 Track A；`--no-upsample`/`k_max=3` 降级 |

## 本次会话落地清单（可复核）

1. 文档：`docs/rewrite/` 下 00–05、10–22、99（本文件）+ README；含 UI/辅助两块。
2. 代码：`lossless_codec.h` 升级为 v2.2 自有实现；新增 `ui_patch.h`、
   `transport/stream_plan.h`；扩展 `tests/test_fg_reference.cpp`，新增
   `tests/test_stream_plan.cpp`；`ctest` 34/34 全绿（含 `test_fg_contract`）。
3. 文档审计：91 处 `file:line` 全部可解析；修正 FSM 归属（040 非 160）、marker 修复/
   FFX/quirks/colour-shared 等引用；补 UI 与辅助块；README 提供自检脚本。
4. 未做（明确留给下一步）：GPU 着色器/Windows 接线、M8 外壳纯逻辑、M9 诊断与
   第二控制器隔离、事件环 L2、producer JSONL。
