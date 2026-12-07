# 07 重写组件索引（Component Index）

> 目的：`mgpu_xessmfg/` 里每个头/源/测试/工具都必须有**归属块**和**状态**，
> 防止“文档只覆盖旧仓、重写树没人管”。状态：✅ 可编/可测 · 🟡 骨架/部分 · ⏳ 待写。

## 7.1 控制核 / 协议（平台无关）

| 文件 | 角色 | 归属 | 状态 |
|---|---|---|---|
| `include/mgpu/core/contract.h` | 状态/常量/DoD 参数 | 18 | ✅ |
| `include/mgpu/core/rate_limiter.h` | 纯限帧器（累加/迟到 clamp） | 18 | ✅ |
| `include/mgpu/core/publish_gate.h` | 何时 engage（时态/心跳） | 18 | ✅ |
| `include/mgpu/core/decide.h` | `k_from_w` 唯一决策式 | 18 | ✅ |
| `include/mgpu/core/env_flag.h` | **P1-3**：环境开关按值解析（`MGPU_PACE/MGPU_CODEC`，20.3） | 18/20 | ✅ 本次新增 |
| `include/mgpu/core/fsm.h` + `src/fsm.cpp` | 三态机纯步进 | 18 | ✅ |
| `include/mgpu/proto/marker.h` | 32-bit marker 编解码 | 11/12 | ✅ |
| `include/mgpu/proto/present_id.h` | present id 序列 | 11/17 | ✅ |
| `include/mgpu/proto/frame_desc.h` | 跨模块帧最小描述 | 11 | ✅ |
| `include/mgpu/proto/camera.h` | 相机常量 POD + 跨 DLL 块名 | 11/17 | ✅ |
| `include/mgpu/proto/camera_build.h` | view/projection 分解 | 11/17 | ✅ |

## 7.2 传输 / 呈现 / 指标 / 运行时

| 文件 | 角色 | 归属 | 状态 |
|---|---|---|---|
| `transport/frame_ring.h` + `src/frame_ring.cpp` | 发布/配对/安全槽/ack | 12 | ✅ |
| `transport/ready_queue.h` | 满丢最旧 | 12 | ✅ |
| `transport/drain.h` | 抽干策略 | 12 | ✅ |
| `transport/capture_source.h` / `fake_capture.h` | 抓取抽象 + 假源 | 12/14 | ✅ |
| `transport/wgc_capture.h` + `wgc_capture_win.cpp` | WGC（重写版 BGRA8） | 14 | 🟡 编链，待真机 |
| `transport/mv_ring.h` + `mv_ring_win.cpp` | MV/depth 共享环（legacy 候选） | 12 | 🟡 与 xm 二选一（12.6） |
| `transport/xm_protocol.h` | 自有协议 v1（16 槽） | 12 | ✅ |
| `transport/xm_session.h` | **P1-7**：会话重置/ACK token/槽复用（纯逻辑） | 12 | ✅ 本次新增 |
| `transport/xm_layout.h` | **P2-9**：16 槽 offset/容量（由 stream_plan 派生） | 12 | ✅ 本次新增 |
| `transport/xm_marker.h` + `src/transport/xm_marker_win.cpp` | **P2-2**：颜色帧 4×4 marker 盖章（copy→stamp→copy-back） | 11/12 | 🟡 默认关，待真机 |
| `fg/marker_code.h` | **P2-2**：marker 的格式量程（BGRA8/RGBA8/R10） | 11 | ✅ 本次新增 |
| `fg/marker_read.h` | **P3-6**：4×4 多数票/修复（坏像素不影响配对） | 11 | ✅ 本次新增 |
| `fg/shader_cso.h` + `src/fg/shader_cso_win.cpp` | **P3-1**：构建期 CSO 加载 + PSO 创建（发布不 D3DCompile） | 13/14/16 | ✅ 本次新增 |
| `shaders/colour_convert.hlsl` 等 5 个 | **P3-1/P3-3/P2-2**：构建期 CSO 的 HLSL 源 | 13/14/16 | ✅ 本次新增 |
| `proto/camera_fill.h` | **P2-8**：相机块 → xm 记录（view*projection/vfov/flags） | 11/17 | ✅ 本次新增 |
| `runtime/frame_times.h` | **P2-5**：三时间戳校验 → WorkSampler | 18/19 | ✅ 本次新增 |
| `runtime/measure_window.h` | **P4-1**：MEASURE 稳定判据（3 样本极差/中位<5%） | 18 | ✅ 本次新增 |
| `transport/xm_consumer.h` + `xm_consumer_win.cpp` | v1 消费端（写 session/ack） | 12 | ✅ P1-4/P1-7 接线 |
| `transport/df_consumer.h` + `df_consumer_win.cpp` | 旧 SharedControl 适配（Track A） | 12 | 🟡 兼容用 |
| `transport/pair_source.h` | 配对接口（可插拔） | 12 | ✅ |
| `transport/stream_plan.h` | 容量/几何规划（本次） | 12/15 | ✅ |
| `present/present_policy.h` | 到达驱动/地板/跳过 | 17 | ✅ |
| `present/presenter.h` | 呈现 + FG 后端 + 指标 | 17 | ✅ |
| `metrics/metric_sink.h` | 热路径累加/rotate | 19 | ✅ |
| `metrics/writer.h` | 后台写线程 | 19 | ✅ |
| `metrics/telemetry.h` | 计数器/直方图/事件/JSONL | 19 | ✅ P5-1/P5-2：schema 扩展 + 事件行导出 |
| `metrics/gpu_timer.h` | GPU 时间戳接口 | 19 | 🟡 接口 |
| `metrics/acc_stats.h` | **P1-3**：发布间隔 p50/p90（`acc_p50/acc_p90`） | 19 | ✅ 本次新增 |
| `metrics/output_stats.h` | **P5-5**：输出 spacing/q_meas/CV/k_switches/run_max | 19 | ✅ 本次新增 |
| `runtime/pace_view.h` | 协议 pace 只读视图 | 18 | ✅ |
| `runtime/producer_limiter.h` | 限帧 + 门控组装 | 18 | ✅ |
| `runtime/producer_runtime.h` | `ProducerPacer`/`publish_pace` | 18 | ✅ |
| `runtime/producer_pipeline.h` | 生产者编排（环+marker+id） | 18 | ✅ |
| `runtime/consumer_control.h` | FSM+决策+发布 pace | 18 | ✅ P4-2：`shift_gen`/`qpc_period/phase` 已发布 |
| `runtime/consumer_pipeline.h` | 配对+ready+控制 | 18 | ✅ |
| `runtime/consumer_runtime.h` | 组装 ConsumerPipeline+Presenter | 18 | ✅ |
| `runtime/work_sampler.h` | work/wait/period 环 | 18 | ✅ |
| `runtime/cap.h` | 测量→协议→决策桥 | 18/19 | ✅ |
| `runtime/credit_gate.h` | **26 §26.5**：producer credit 闸门（in_flight_max / 基线锚定 / 超时 stall） | 26 | ✅ P1 落地（`MGPU_CREDIT=1` 才启用） |
| `runtime/prepared_ring.h` | **26 §26.4**：`Prepared`（颜色+MV 绑定）+ SPSC 深度 2 环（满丢新帧） | 26 P2 | ✅ 纯逻辑 + 单测（`mgpu_p2_infra_tests`） |
| `transport/acquire_policy.h` | **26 §26.12**：`pick_next_key()`（newest/FIFO + 跳跃量） | 26 P2 | ✅ 纯逻辑 + 单测；`XmConsumer::acquire_next()` 已接入 |
| `runtime/fg_api.h` + `src/runtime/fg_api_win.cpp` | **P1-2**：MgpuFgApi v4 表 + `MgpuFgGetApi` 导出 + 记录发布 | 11/12 | ✅ 编链，待 Windows 验证 |
| `runtime/producer_loader.h` + `src/runtime/producer_loader_win.cpp` | **P1-2**：LoadLibrary/版本校验/`api_start`/present 通知 | 12 | ✅ 编链，待 Windows 验证 |

## 7.3 FG / shim / 生产者后端

| 文件 | 角色 | 归属 | 状态 |
|---|---|---|---|
| `fg/backend.h` | FG 后端抽象 | 17 | ✅ |
| `fg/xess_fg_backend.h` + `src/fg/xess_fg_backend_win.cpp` | XeFG Desc+XeLL | 17 | ✅ 编链 |
| `fg/xefg_constants.h` | CameraFrame→XeFG 常量 | 17 | ✅ |
| `fg/lossless_codec.h` | v2.2 码流 CPU 参考（本次） | 13 | ✅ |
| `fg/codec_win.h` | 码流 GPU 编解码 | 13 | 🟡 构建期 CSO 已接；位流仍是简化的 264 字 tile（非 v2.2，P2-4 决策 B 默认关） |
| `fg/colour_pipeline.h` | 颜色数学参考 | 14 | ✅ |
| `fg/colour_bridge_win.h` | BGRA8→R10 桥 | 14 | ✅ P3-1：构建期 CSO（`shaders/colour_convert.cso`） |
| `fg/hudless_reconstruct_win.h` | HUDless/patch 重建 | 16 | ✅ P3-3：构建期 CSO + xm stream2 映射 |
| `fg/ui_unblend.h` | unblend/overlay 数学 | 16 | ✅ |
| `fg/ui_patch.h` | 支撑域/occupancy（本次） | 16 | ✅ |
| `fg/optical_flow.h` | 光流 CPU 参考 | 15 | ✅ |
| `shim/proxy_swapchain.h` + `_win.cpp` | swapchain 代理 | 10 | 🟡 编链 |
| `shim/dlssg_sink.h` + `src/shim/dlssg_provider_win.cpp` | DLSS-G 回答 | 10/11 | 🟡 编链 |
| `shim/ngx_parameter.h` + `_win.cpp` | 参数块只读视图 | 10/11 | 🟡 编链 |
| `shim/marker_stamper.h` + `_win.cpp` | marker 盖章（格式需按源） | 11 | 🟡 编链 |
| `shim/producer_sink.h` + `_win.cpp` | 记录→传输粘合 | 11/12 | 🟡 编链 |
| `shim/sl_constants_sink.h` + `src/shim/sl_capture_win.cpp`/`sl_proxy_win.cpp` | 相机/矩阵捕获 + SL 代理 | 10/11 | ✅ P1-6：`mgpu_win_shim` 已链进 fakerFG |
| `producer/ngx_front.h` + `src/producer/ngx_front_win.cpp` / `sl_arch_win.cpp` | NGX 前置/架构伪装 | 10/11 | ✅ P1-6：新目标 `mgpu_win_ngxfront`（+ `mgpu_minhook`） |
| `src/producer/ngx_host_win.cpp` | 旧 host（MvDepthRing 发布） | 11 | 🟡 仅 `MGPU_LEGACY_MVRING=1` 时编译 |
| `src/shim/ngx_parameter_win.cpp` / `proxy_swapchain_win.cpp` | 参数块视图/代理链实现 | 10/11 | 🟡 编链，fakerFG 已列源 |
| `src/producer/xess_mfg_producer_win.cpp` | ~~旧入口（MvRing 适配器）~~ | 12 | ❌ **P1-6 已删除**（与 xm_producer 二选一，选 xm） |
| `src/runtime/consumer_main_win.cpp` | 消费主程序 | 17/18/24 | 🟡 P1-4：只留 `XmConsumer`；块 24 已接叠加/OSD/输入维护 |
| `src/runtime/producer_runtime_win.cpp` | 生产者运行时 | 12/18 | 🟡 方案 A 下只剩 present 通知；MvRing 数据面在 `MGPU_LEGACY_MVRING=1` |
| `src/runtime/producer_dll_win.cpp` | fakerFG 导出骨架（DXGI 转发） | 10 | ✅ P1-2：初始化时加载 producer |
| `src/runtime/dxgi_hook_win.cpp` | DXGI 工厂钩子 | 10 | 🟡 编链 |
| `src/transport/xm_producer_win.cpp` | v1 生产者（目标） | 12/13 | ✅ P1-3 + P2-1/3/5/6/8/9：DfSync/限帧/16 槽/session-ack/三时间戳/cap/相机/布局 |
| `third_party/mgpu_contract/mgpu_fg_api.h` | ABI 契约（vendored，非实现） | 11/12 | ✅ P0-4 |
| `third_party/mgpu_contract/mgpu_producer_api.h` | ABI 契约（自有） | 12 | ✅ P0-4 |

## 7.3b 外壳 / 部署（P6/P7，纯逻辑）

| 文件 | 角色 | 归属 | 状态 |
|---|---|---|---|
| `shell/ini_map.h` | **P6-1**：配置单一来源（键/默认/范围/模板/回显） | 20/21 | ✅ 本次新增 |
| `shell/deploy_plan.h` | **P6-2/P6-5**：安装/还原规划 + manifest 校验 | 20/21 | ✅ 本次新增 |
| `shell/launch_plan.h` | **P6-3**：命令行引号/cwd/env | 20/21 | ✅ 本次新增 |
| `shell/input_quirks.h` | **P7-2**：输入 quirks（off/log/apply，默认 log） | 22 | ✅ 本次新增 |
| `shell/overlay_input.h` | **块 24**：叠加窗口样式 / 命中测试 / relay / 周期维护 / OSD 锚点与重画节流的纯策略 | 24 | ✅ 本次新增 |
| `runtime/batch_scheduler.h` | **块 25**：批调度（gate/D/starve）—— VRR + 波动输入的执行规范 | 25 | ✅ 本次新增 |
| `runtime/vrr_host.h` | **块 28（P0）**：VRR 宿主策略 —— 判定状态机 / 呈现模式（V1/V2/immediate）/ VRR 带与档位 / D 慢跟随整形 | 28 | ✅ 本次新增 |
| `tools/shell/mgpu_cli.cpp` | **P6-4**：CLI（ini/deploy/launch/quirks/**overlay**，只规划） | 21/24 | ✅ 本次新增 |
| `scripts/collect_diagnostics.sh` | **P7-1**：诊断包（脱敏/上限/只读） | 22 | ✅ 本次新增 |

## 7.4 测试 / 工具 / 脚本 / shader

| 文件 | 覆盖 | 归属 | 状态 |
|---|---|---|---|
| `tests/test_core.cpp` | 限帧/门控/决策/FSM | 18 | ✅ |
| `tests/test_transport.cpp` | 环/队列/抽干 | 12 | ✅ |
| `tests/test_runtime.cpp` | 运行时组装 | 12/18 | ✅ |
| `tests/test_producer.cpp` / `test_producer_runtime.cpp` | 生产者编排/pacer | 18 | ✅ |
| `tests/test_consumer.cpp` / `test_consumer_pipeline.cpp` / `test_consumer_runtime.cpp` | 消费编排/呈现 | 17/18 | ✅ |
| `tests/test_present.cpp` / `test_presenter.cpp` | 呈现策略/presenter | 17 | ✅ |
| `tests/test_metrics*.cpp` / `test_telemetry.cpp` | sink/writer/JSONL | 19 | ✅ |
| `tests/test_work_sampler.cpp` / `test_cap_loop.cpp` | 测量→cap→决策 | 18/19 | ✅ |
| `tests/test_proto.cpp` / `test_camera_build.cpp` / `test_xefg_constants.cpp` | marker/相机/常量 | 11/17 | ✅ |
| `tests/test_capture.cpp` | 抓取抽象 | 12/14 | ✅ |
| `tests/test_integration.cpp` | 离线端到端 | 18 | ✅ |
| `tests/test_fg_reference.cpp` | 码流/颜色/UI/OF参考 | 13/14/15/16 | ✅ 60 项 |
| `tests/test_stream_plan.cpp` | 容量/几何 | 12 | ✅ 22 项 |
| `tests/test_fg_contract.cpp` | **P1**：ABI 契约/版本门槛/xm 16 槽/DfSync flavor | 11/12 | ✅ 本次新增 |
| `tests/test_xm_session.cpp` | **P1-7**：会话/ACK token/槽复用 + env 值解析 + acc p50/p90 | 12/19 | ✅ 本次新增 |
| `tests/test_p2_pure.cpp` | **P2**：16 槽布局/marker 量程/相机填充/三时间戳 | 12/11/18 | ✅ 本次新增 |
| `tests/test_p3_pure.cpp` | **P3-6**：marker 4×4 多数票/修复 | 11 | ✅ 本次新增 |
| `tests/test_p4_pure.cpp` | **P4**：MeasureWindow + ConsumerControl/shift_gen/pace | 18 | ✅ 本次新增 |
| `tests/test_p5_pure.cpp` | **P5**：OutputStats + Telemetry schema/事件导出 | 19 | ✅ 本次新增 |
| `tests/test_p6_pure.cpp` | **P6**：ini_map / deploy_plan / launch_plan / manifest | 20/21 | ✅ 本次新增 |
| `tests/test_p7_pure.cpp` | **P7**：quirks 三模式 + 未知 exe 不修正 | 22 | ✅ 本次新增 |
| `tests/test_overlay_input.cpp` | **块 24**：叠加窗口样式/命中测试/relay/维护/跟随/OSD 锚点与重画 | 24 | ✅ 本次新增 |
| `tests/test_batch_scheduler.cpp` | **块 25**：批调度 gate/D/starve（恒定 40、±抖动、突发、长空洞、k 变化） | 25 | ✅ 本次新增 |
| `tests/test_vrr_host.cpp` | **块 28（P0/P1）**：VRR 判定（快/慢/中间态/降级/粘性）、模式与 tearing flag、VRR 带边界（含 1e-9 保护）、D 慢跟随与死区、翻转证据（绝对 flip_hz vs rpp 回退，含 LFC 复帧）（120 断言） | 28 | ✅ 本次新增 |
| `tools/CMakeLists.txt` / `tools/probe/probe.cpp` | 工具构建 + DfSync 限帧 + **xm 1000 帧假数据冒烟**（P1-5） | 18/20 | ✅ |
| `tools/metrics/analyze.py` | JSONL 报告 | 19 | ✅ 基础 |
| `scripts/build_windows*.{bat,sh}` | Windows 构建 | 20 | ✅ |
| `scripts/check_old_copies.sh` | **G0 门禁**：旧仓副本 diff 检查 | 20 | ✅ 本次新增 |
| `scripts/deploy_*.sh` | 部署 Track A/B | 20/21 | 🟡 |
| `shaders/marker.hlsl` | marker 盖章（自有实现） | 11 | ✅ 编过 |
| ~~`producer/faker_fg/shaders/*.hlsl`~~ | ~~HUD copy/UI/marker/MV resample~~ | 11/16 | ❌ **P0-4 已删除**（7 个旧仓副本） |
| `third_party/*` | XeSS/SL/FFX/DLSS/MinHook | 20 | ✅ 外部 |
| `third_party/mgpu_shared/mgpu_shared.h` | 验证版协议契约（vendored，与旧仓同 md5；仅 Track A/兼容用，不是自有代码） | 12 | ✅ 兼容层 |

## 7.5 状态汇总（与 06 对应）

| 类别 | 可编译/可测 | 待接线 |
|---|---|---|
| 控制纯核 | ✅ P4 | 决策链已串（cap→w→DECIDE→shift_gen）；真机抖动待 S2 |
| 传输纯逻辑 | ✅ | xm v1 协议纯逻辑（会话/ACK/槽复用）已单测；Windows 双进程待 P8 |
| producer | ✅ P1-3 + P2 | 拷贝/fence、16 槽布局、三时间戳/cap、相机、FG 门控；marker 默认关 |
| consumer | ✅ P1-4 + P3 | 颜色/HUDless 构建期 CSO、marker 读回、1X、设备移除（真机数值待 P8） |
| FG 后端 | ✅ 编链 | 真机 Desc/XeLL/结果码（P3/P8） |
| 注入/记录（fakerFG） | ✅ P1-1/P1-2/P1-6 | Windows 编链 + 真机注入验证 |
| 指标 | ✅ | 事件环/JSONL 接线（P5） |
| 外壳/诊断 | ✅ P6/P7 | Win32 执行层/绘制层后置（真机 S5） |
| **consumer v2** | 🟡 P1 已完成 | `26_CONSUMER_V2.md`：**P1 producer credit 已落地**（`credit_gate.h` + producer/consumer 接线，`MGPU_CREDIT=1` 开关，默认行为不变）；P2~P4（双线程采集/呈现 + prepared ring + 资源池 + `mgpu_consumer_v2.exe`）待做 |

> 规则：本表新增/删除文件必须同步更新；`07` 与 `06` 的任务 ID 必须能对应上。


## 7.6 旧源码副本（P0-4 已清理）

`producer/faker_fg/` 曾是**验证版 `dynamic_frame/faker_fg` 的逐字副本**（18 源 + 7 HLSL）。
**2026-12-04 P0-4 已处理完毕**：

1. 目录 `producer/faker_fg/` 已删除，不再作为编译输入；
2. 只保留两个 ABI 契约头，迁到 `third_party/mgpu_contract/`：
   - `mgpu_fg_api.h`（vendored，md5 `22ebe296…`，仅作 ABI）
   - `mgpu_producer_api.h`（本工程原创）
3. 注入/记录实现全部来自 `src/shim`、`src/runtime` 自有代码；
4. `scripts/check_old_copies.sh` 成为 G0 门禁（`bash scripts/check_old_copies.sh`）：
   目录存在、文件名残留、与旧仓逐字相同都会被拦下；
5. `src/producer/xess_mfg_producer_win.cpp`（旧 MvRing 适配器入口）按 P1-6 二选一删除。

> 引用：`06` 的 **P0-4**（清理副本）+ **P1-2**（自有 shim 接线）+ **P1-6**（构建接线）。

