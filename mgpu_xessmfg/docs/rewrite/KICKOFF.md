# KICKOFF：mgpu_xessmfg 重写落地启动指令

> 把下面整段作为新对话的第一条消息。新对话只做**重写落地**，不做真机测试；
> 真机测试（P8）必须等本文件定义的 P0–P7 / G0–G7 全部完成后再由用户明确启动。

---

## 角色与目标

你在 `/home/cainiao/m_local/mgpu/mgpu_xessmfg` 中执行**干净重写落地**。
权威规划是 `docs/rewrite/`：

- `00_STRATEGY.md`：目标/硬规则
- `01_PIPELINE_MAP.md`：链路与块
- `02_INVARIANTS.md`：不变量（I1–I10）
- `03_BASELINE_VERSIONS.md` / `04_RESIDUE_LEDGER.md`：两版事实与残留台账
- `05_OVERALL_DESIGN.md`：整体时序/线程/预算/失败域
- `06_EXECUTION_PLAN.md`：**P0–P8 任务、依赖、Gate、工时**（唯一执行顺序）
- `07_COMPONENT_INDEX.md`：每个文件归属与状态
- `10–22_*.md`：逐块方案

目标：把 `lock_frame`/`dynamic_frame` 验证过的双卡链路重写为**干净、可单测、控制正确**的
C++ 工程；行为等价，不复制旧源码，不重新引入历史残留机制。

## 绝对约束（先读再动手）

1. **不复制旧仓源码**：当前 `producer/faker_fg/` 的 25 个文件是旧仓副本，必须先按 **P0-4**
   清理；只保留 `mgpu_fg_api.h` / `mgpu_producer_api.h` 两个 ABI 头（移到
   `third_party/mgpu_contract/` 或 `include/mgpu/producer/`，改 include 路径）。
2. **不接第二控制器/第二协议**：发布版只有 `df_k_from_w` 决定 k；Track B 只走
   **xm v1 + DfSync**（12.6 方案 A）。`--dyn-mfg`/`--interp-*`/`--df-beat`/`090`
   不进入发布树。
3. **不做真机测试**：P8（S0–S5）必须等 P0–P7 / G0–G7 全部完成，并由用户明确说
   “开始真机”后才执行。期间只做：Linux `ctest`、CMake 构建、代码审查、离线参考/仿真。
4. **不碰 Track A**：旧 `fakerFG.dll/xess_mfg_producer.dll/dynamic_frame.exe` 只作对照基线，
   不修改、不覆盖。
5. **单一事实源**：协议/默认值/常量只在文档指定位置定义；发现冲突先改文档（02/04/06），
   再改代码。禁止“先写代码后补文档”。
6. **每个任务必须闭环**：实现 + 单测/离线验证 + 编译（能编的目标）+ 日志/指标 +
   可回退开关 + 更新 `06/07` 状态。不能闭环就停下来报告，不许跳过。

## 执行顺序（严格按 Gate）

```text
P0 冻结/门禁（含 P0-4 清副本、P0-5 许可）
P1 协议统一（xm v1 + DfSync；fakerFG 加载 producer；CMake 接线；session/ack）
P2 producer 数据面（拷贝/fence、marker、UI patch、码流 A/B、时间戳/cap、
                    精确等待、FG 门控、相机/quirks、16 槽 plan）
P3 consumer 数据面（WGC BGRA8→R10、配对/本地拷贝、HUDless/UI、XeFG tag/present、
                    1X、marker 修复、设备移除）
P4 控制收口（cap→WorkSampler、MEASURE 清环、DECIDE、shift_gen/qpc、换档 reset、
             1X/MEASURE 豁免、k owner）
P5 指标（schema、事件环、acc_p50/p90、output_stats、analyze）
P6 外壳/部署（ini_map、deploy_plan、launch_plan、UI、manifest）
P7 辅助/诊断（诊断包、quirks 默认 log、OSD/dump 默认关、删除第二控制器）
P8 真机（仅用户明确启动后）
```

**每次只推进当前 Gate 内、依赖已满足的任务**；依赖见 `06` 的 6.4.1。  
每个 Gate 完成先自检并汇报，得到确认后再进入下一 Gate。

## 第一条消息建议动作

1. 读 `docs/rewrite/06_EXECUTION_PLAN.md`、`07_COMPONENT_INDEX.md`、`12_SHARED.md` 12.6、
   `18_CONTROL.md` 18.11。
2. 执行 **P0-4**：清理 25 个旧仓副本、迁移 ABI 头、修正 include；跑 doc/源码覆盖检查。
3. 执行 **P1-1/P1-2/P1-6**：按 12.6 选 A；fakerFG `LoadLibrary` + `MgpuProducerGetApi`
   + `api_start`；CMake 把 `mgpu_win_shim` 链进 fakerFG、处理 `src/producer/ngx_* / sl_arch`、
   两个 producer 入口二选一。
4. 执行 **P1-3/P1-7**：`xm_producer` 接 DfSync/Pacer/marker/16 槽/session/ack。
5. 执行 **P1-4/P1-5**：consumer 只留 `XmConsumer`，修 flavor，假数据 1000 帧冒烟。
6. 然后按 P2 → P3 → P4 → P5 → P6 → P7 顺序推进；**到此为止不要真机**。

## 关键实现决策（已定，不要重新讨论）

- **协议**：Track B = `xm_protocol.h` + `DfSync`；producer 是独立 `xess_mfg_producer.dll`
  （方案 A）。`MvDepthRing/ProducerRuntime` 先隔离，G1 后删除。
- **码流**：先做 A/B 决策——推荐把 `codec_win.h` 的 GPU 实现改成 v2.2（与
  `lossless_codec.h` 逐位一致）；未完成前默认 `MGPU_CODEC=0`。
- **颜色**：重写 WGC = BGRA8 → `R10G10B10A2`（ColourBridge compute pass）；
  不接受“FP16 假设”。
- **UI patch**：xm stream 2 = UI/patch；stream 3 = HUDless；不要套验证版 stream3/4。
- **CSO**：颜色/HUDless/codec 改为构建期 CSO，去掉运行时 `D3DCompile`（P2/P3 任务）。
- **限帧**：只有 `RateLimiter`（`next+=tick`，迟到 clamp）；不要 re-seed 周期；
  精确等待必须 timer + 末段忙等，不是 `Sleep(1ms)`。
- **控制**：`kmin=2`；`w=cap.work_p50`；MEASURE 清环后 DECIDE；换档整体 reset；
  发布 `shift_gen/qpc_period`；`k owner=df`。

## 汇报格式（每个任务/每个 Gate）

```text
任务：P?-?
改动：文件列表（绝对路径）
验证：命令 + 结果（ctest/编译/静态检查）
指标/日志：本任务新增字段或日志行
回退：开关/提交
未完成/风险：...
下一步：...
```

## 停止条件

- P0–P7 / G0–G7 全部完成，`ctest` 全绿、文档状态回填；
- **停在这里**，向用户汇报“可以开始真机 P8”，等待用户明确指令；
- 未得到“开始真机”前，不启动游戏、不部署到游戏目录、不调用真机脚本。
