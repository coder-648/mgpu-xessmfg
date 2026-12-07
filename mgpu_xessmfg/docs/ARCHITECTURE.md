# mgpu_xessmfg 架构

## 1. 目标 / 非目标
- 目标：在双卡（渲染卡跑游戏 + 显示卡跑 XeSS-FG 与 Present）下，得到**可预测、可单测**的
  输入限帧 + 三态决策 + 传输 + 呈现。代码干净、模块单一职责、控制核可离线验证。
- 非目标：重写 XeSS-FG 运行时/垫片与跨进程协议字段（复用旧仓已验证件）。

## 2. 复用 vs 重写（基于 lock_frame + dynamic_frame）

> **边界**：`third_party/` 只放**外部第三方库**（XeSS/XeLL、Streamline、FFX、DLSS 头、MinHook）与本工程
> **vendored 的验证版协议契约** `mgpu_shared.h`（仅 Track A 兼容，不是自有代码）；
> **本工程不复制旧仓源码** —— DLSS-G 垫片、XeSS-FG 接线、shader、WGC、presenter、producer/consumer
> 全部在 `src/`、`include/mgpu/` 内**自有重写**（P0-4 已清理 `producer/faker_fg` 旧副本，
> 只保留 `third_party/mgpu_contract/` 的 ABI 契约头）。

| 组件 | 决定 | 说明 |
|---|---|---|
| fakerFG 垫片（proxy_dxgi/nvngx/streamline/ffx、backend_xefg、passes） | **契约复用，代码自有重写** | 旧仓实现仅作行为规范；`producer/faker_fg` 副本已按 P0-4 删除 |
| xefg_mfg / third_party/xess | 复用 | 黑盒依赖 |
| 无损 MV/depth 编解码 + shaders | 复用 | 已验证 |
| 共享内存协议字段（DfSync/DfPaceClock） | 复用字段契约，重做发布纪律 | 双方 ABI |
| **控制核（限帧/决策/FSM/呈现/指标）** | **重写** | 历史反噬全在此 |

## 3. 模块边界
```
core/      limiter(纯)  gate(纯)  decide(纯)  fsm(纯)  contract
transport/ ring.h/cpp   wgc.h/cpp
present/   presenter.h/cpp
metrics/   sink.h        (双缓冲 + 后台线程写)
runtime/   producer_main.cpp  consumer_main.cpp
```
依赖方向：`runtime → {transport, present, metrics, core}`；`core` 不依赖任何 Windows/GPU。

## 4. 不变量（重写必须满足）
- **I1** w 的采用只在 MEASURE 窗口（进入 MEASURE 清环；DECIDE 只读清环后样本）。
- **I2** 输入速率只由限帧器上限决定；**任何"队列/ack 为空就放行"的早退都是缺陷**。
- **I3** k 只依赖 w（C、vblank 是常数）。
- **I4** 决策只在事件（1X→FG / 尺寸变化）发生，一次事件一次决策。
- **I5** 换档 = 一次整体重置（清批环 + 世代 +1 + 强制重写 interp）。
- **I6** 限帧器只做上限（两帧至少间隔 tick），不规定输出间隔。
- **I7** 两侧只交换常量/世代，无测量反馈。
- **I8** 呈现"有多少交多少"，欠供交 VRR，不补重复帧。

## 5. 速率机制（本工程的核心修正）
- `RateLimiter`（纯）：`allow(now) ⇔ next==0 || now≥next`；`commit(now): next+=tick; if(next<now) next=now`。
  **只有 `set_tick` 值真的变化才重锚**；`reseed()` 仅由换档/尺寸等真实重规划显式调用。
- `PublishGate`（纯）：`limiter_should_engage = pace_valid && state==RUN && ack_live`，
  其中 `ack_live = ack_valid && (now >= last_ack) && (now - last_ack < timeout)`。
  —— 旧代码写成 `now > last_ack`，在"同一帧推进 ack"时恒假，导致"消费者越健康越不限速"。
- 单元测试直接锁这两条（见 `tests/test_core.cpp`）。

## 6. 决策 / 时态 / 传输 / 呈现
- 决策：`k_from_w(w,C,out_min,kmin,kmax)`，唯一实现。
- 时态：`fsm_step(state, input) -> output`，纯函数；Debounce/timeout 常量见 `contract.h`。
- 传输：colour 恒走 WGC；共享环仅 MV/depth；取帧抽干 WGC 池、队列满丢最旧。
- 呈现：到达驱动；距上次提交 ≥0.6×vblank；VRR 用 Present(sync=1)；无帧跳过（交 VRR）。

## 7. 热线程纪律（旧仓踩过）
呈现线程**只做**：取帧 → 配对 → Present。以下**必须**移到后台线程或低频/事件驱动：
- `DwmGetCompositionTimingInfo`（同步 COM，菜单时阻塞）；
- metrics 落盘 / 百分位报表 / 日志 flush；
- 任何周期性重置限速相位。

## 8. 指标
- 限帧精度 = **CPU 侧相邻两次发布间隔**（`acc_p50/acc_p90`），目标 ≈ tick。
- `K_cap_period` 是 GPU present 节奏（≈游戏自身时钟），**不能**当限帧精度。
- colour/配对/丢弃各有独立计数器；指标是被动 sink，不回灌控制。

## 9. 里程碑与验收
- **M1（已完成）** 纯核 + 离线单测（limiter/gate/decide/fsm）。
- **M2（已完成）** 传输纯逻辑：`FrameRing` 发布/配对/安全槽 + `ReadyQueue` 满丢最旧 + `drain_to_empty`。
- **M3-a（已完成）**：`MetricSink`（热路径累加 + 每秒 rotate + 后台写、有界丢最旧、绝不阻塞）；
  `present` 纯时序策略（到达驱动 + 0.6*vblank 地板 + 欠供跳过/补齐 + VRR sync）。
- **M3-b（已完成）**：**已 vendoring 复用协议 `mgpu_shared.h`（windows.h-free，可 Linux 编译）**；
  **生产者 `ProducerLimiter`** 与**消费者 `ConsumerControl`** 均已接线并通过真实 `DfSync` 离线单测
  （同帧 ack / gen 不重置 / 换档重锚 / 三态去抖 / DECIDE 写回 / 1X 冻结 / gen 仅在变化时 +1）。
- **M3-c（已完成）离线端到端仿真**：假时钟(100µs)把 限帧器→FrameRing→配对→ReadyQueue→Present
  串成闭环（消费者 presented 水位驱动生产者心跳）。实测 RUN：70fps→60.2/s、k×out=120.5、
  mean_iv≈16588µs、ring_drop=0、ready_drop=0、pair exact 全中；对照 1X=69.8/s。
- **M3-d 构建骨架（已完成）**：跨平台 `mgpu_probe`、`CMakePresets.json`、`scripts/build_windows*.{bat,sh}`；
  `third_party/` 仅含外部第三方库 + 自有协议契约。Linux ctest(7/7) + probe 通过；Windows MSVC 编过并 `PROBE OK`。
- **M3-f（已完成）可移植层闭合**：proto(基础件) / core(控制核) / transport(环+抓取抽象) / present(时序) /
  metrics(sink) / runtime(生产编排 producer_pipeline + 消费编排 consumer_pipeline) / measurement(work_sampler + cap 闭环)
  全部**自有实现**并通过离线单测（13 套，≈5466 断言）。Windows 后端仅剩 I/O 与 D3D 调用。
- **M3-g（本次）参考层补齐**：无损码流升级为 **v2.2**（32×8 tile、264 字槽、
  mode 0/1/2 + 稀疏 3），与验证版 CPU 参考逐字节交叉校验（1,634 tiles）；
  新增 `fg/ui_patch.h`（支撑域/occupancy）与 `transport/stream_plan.h`（容量/几何/MV==depth）；
  ctest 34 套全绿。
- **M4** 菜单/1X、抖动调参、Windows 构建与部署脚本、砍旧仓。
