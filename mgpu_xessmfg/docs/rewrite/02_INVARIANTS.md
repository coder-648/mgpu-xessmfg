# 02 全局不变量与实现纪律（Invariants）

> 不变量是**整条链路**的，不属于任何单块。每块的实现与测试都必须引用本文件的编号；
> 违反任一条的症状都曾在真机上出现过（括号内为版本/文档依据）。

## 2.1 控制类不变量

| # | 不变量 | 违反后的症状 | 重写落点 / 守护 |
|---|---|---|---|
| **I1** | `w` 的**采用**只发生在 MEASURE 事件窗口。生产者可全程采样做诊断，但进入 MEASURE 必须清空采样环（`shift_gen`），DECIDE 只读清环后的样本 | 菜单/瞬态帧进决策 → 档位跳变（0.1.134 x2 凹陷） | `WorkSampler::reset()` + `ConsumerControl`；`tests/test_cap_loop.cpp` |
| **I2** | 输入速率只由**限帧器上限**决定（`now ≥ next`）。任何“队列/ack/心跳为空就放行”的早退都是缺陷；豁免只允许来自显式时态（1X/MEASURE/未知）或启动头几帧 | 超供（0.166：输入 14.1 ms）、限速被旁路（0.184/0.194） | `RateLimiter` + `PublishGate`；`tests/test_core.cpp`（同帧 ack、gen 不重置） |
| **I3** | `k` 只依赖 `w`；`C`、vblank 是面板常数，不参与“第二个凭据” | 死区/量化/回差从执行器漏进决策；DLAA 被高估 → 永远 x2 | `decide.h::k_from_w`；`tests/test_core.cpp` |
| **I4** | 决策只在**事件**发生：1X→FG 边沿（100 ms 去抖）、渲染尺寸变化。RUN 内不换档 | 稳态来回换档（60x2↔40x3）、2 s 冻结 | `fsm_step` 纯函数；`tests/test_core.cpp` |
| **I5** | 换档 = 一次整体重置：作废旧批间距环 + `shift_gen+1` + 强制重写 interp（必要时 SetEnabled false/true） | 旧 plan 残留（batch 占 2.7 vb、输出 71 fps） | `ConsumerControl` 的 apply 路径；`99_ROADMAP` M8 真机项 |
| **I6** | 限帧器只做**上限**：两帧至少间隔 `tick`，不规定输出间隔；迟到把相位推到 now，不 burst/不追赶 | 强制网格 → 33 ms 空洞/追赶（0.175–0.178） | `RateLimiter::commit` 的 `next += tick; if(next<now) next=now` |
| **I7** | 两侧只交换**常量/世代**（`k/refresh_hz/state/gen/shift_gen/k_target`），没有测量反馈 | 面板/呈现反拖渲染卡（网格漂到 16.89 ms） | `PaceView`；producer 不读 DWM 刷新率 |
| **I8** | 呈现“有多少交多少”，欠供交给 VRR，**不补重复帧**（除非显式 `reuse_fill`） | 硬撑 120 → 重复帧 + 卡顿（0.166） | `decide_present`；`tests/test_present.cpp` |
| **I9** | **k 所有权唯一**：发布版只有 `df_k_from_w` 能写 k；第二控制器必须编译期不存在或启动期互斥，并打印 `k owner=df` | 行为随命令行漂移；两套控制器互相让路（`--dyn-mfg`/`--interp-*`） | `ConsumerControl`；M10 隔离；`test_core.cpp` |
| **I11** | **游戏内 DLSS-G 只作输入源**：provider 回答成功但**不生成插值**——FG 输出的内容必须是**真实帧**（B 方案允许写，保证两个背缓冲有效）；呈现侧对每个输入帧**只放行 1 次 Present**，同一输入帧的第二个 present（插值帧）直接丢弃；颜色**只从 WGC 取原始帧**；插帧只在消费卡完成 | 游戏“执行 FG”-> 2x 重复帧、呈现节奏翻倍、WGC 抓到重复帧、配对/限帧全乱；不写输出则黑屏 | provider 只采集；present 1X；`14/17` 的颜色/呈现路径 |
| **I10** | 辅助/诊断是**只读**：OSD/dump/quirks/stream_auto 不得改变 tag、Present、限帧相位、配对策略；quirks 默认 `log` | 打开诊断后指标/画面变化，无法复盘 | `04` R13–R15/S6/S7；块 22 |
| **I12** | 叠加层/OSD **永不接收输入、永不持有焦点**；样式被改坏必须自愈；OSD 内容/位置不变不重画；第三方前台（Alt+Tab）不回送焦点 | 菜单点不动 / 点击被吃 / 焦点风暴 / 2.5 Hz 闪烁 / DWM 重组打断翻转 | `shell/overlay_input.h` + `consumer_main_win.cpp` 维护拍；`tests/test_overlay_input.cpp` |

## 2.2 传输类不变量

1. **跨卡槽不能带 UAV**：UAV 只能在本地纹理上，再把结果拷进槽（producer
   `layout_streams` 的 texture 分支与 buffer 分支二选一）。
2. **颜色格式**：WGC 给 BGRA8/scRGB；XeFG 颜色输入只能是
   `R16G16B16A16_FLOAT`（scRGB）或 `R10G10B10A2_UNORM`（HDR10 PQ）
   （`060_frame_io.inc:20-24` 的 `colour_sink_format`）。
3. **XeFG 的 MV/depth 输入必须同 grid**：传输侧的内容尺寸可以不同（如 MV 100% /
   depth 150%），但消费端必须用同一个 joint pass 重建到相同尺寸后再 tag；
   `stream_plan.needs_rebuild` 必须被消费端消费，不能忽略。
4. **本地输入纹理**：`LAYOUT_UNKNOWN` + `CreationNodeMask/VisibleNodeMask = 1`；
   tag 的 `validity` 必须与**所有权/生命周期**相符：标题资源 `ONLY_NOW`（本帧内读），
   我们自己的副本 `UNTIL_NEXT_PRESENT`；`incomingState` 必须与资源真实状态一致
   （`faker_fg/backend_xefg.cpp:191-211`）。
5. **跨卡 fence**：`SHARED | SHARED_CROSS_ADAPTER`；消费端按 producer pid
   `DuplicateHandle`；fence 值只代表**该槽该次发布**，不是全局水位。
6. **堆打开/放置不在渲染线程**：producer 用工作线程 `start_shared_init`
   （`producer.cpp:2606`），consumer 在启动/布局变化时重建本地视图。
7. **不传整帧颜色/HUDless**：颜色走 WGC；HUDless 只传 UI 支撑域 patch
   （`include/mgpu_shared.h:237-245`, `085_ui_unblend.inc`）。
8. **槽容量一次算好**：`slot_w/slot_h` 是放置容量，`width/height` 是内容；
   同一条流的内容矩形只在其内移动（`producer.cpp:1069-1084`）。
9. **ACK 语义**：`consumed[k] / df_presented_seq` 只表示“我读完/呈现到哪个
   publication”，用于槽回收；**不得**作为速率/限帧的触发条件（I2/I7）。

## 2.3 DfSync 写纪律（热页，`mgpu_shared.h:682-940`）

- 每个字段**一个写者**；读者只读单调值，8 字节计数在 x64 原子，不需要锁。
- producer：先写 `pub_qpc`，再 release 写 `pub_seq`；consumer：先写
  `presented_qpc`，再 release 写 `presented_seq`。
- `pace` 块由 consumer 写，`(state, k, period, phase, refresh_hz, shift_gen)`
  必须随 `pace.gen` 同一次发布；producer 做 gen 双读。
- `cap` 块由 producer 写，`gen` 最后写；消费者看到 `cap.valid == kDfSyncCapability`
  才相信。
- `DfCapability` 与计数器各自 `alignas(64)`，避免 false sharing。

## 2.4 热线程纪律

呈现线程（消费卡）只做：**取 WGC → 配对 → 重建 → tag → Present**。以下必须移出或降频：

- `DwmGetCompositionTimingInfo`（同步 COM）——验证版从每 500 ms 降到 10 s；
  生产者只用本地 `refresh_hz` 重算 period，不用 phase。
- 指标落盘 / 百分位报表 / 日志 flush —— `MetricSink` 热路径只累加，后台线程写。
- 任何周期性重置限速相位 / 换档 / 重新测量。

## 2.5 “辅助机制反噬上游”清单（永久禁止）

| 形态 | 旧版本 | 为什么会反噬 | 重写处置 |
|---|---|---|---|
| 用 `inflight==0` 豁免限速 | 0.184 前 | 呈现越快，inflight 每帧归零 → 每帧豁免 | Gate 只看时态与心跳 |
| ack 判活 `now > last_ack` | ≤0.193 | 同帧 ack 时恒假 → 越健康越不限速 | `now - last_ack < timeout` |
| 每 500 ms `pace.gen` 重锚 | 0.194 前 | 周期性放开限速 → 60 跑成 62 | 只有 tick 真变才重锚 |
| `kernel_depth / in_flight_max` 当速率 | 0.159 | 消费者 present 时长反向决定输入 | 只保留环容量安全边界 |
| 探针/自由速率/AIMD/k-pin/beat 并存 | 0.1.4x–0.1.13x | 多个控制器互相补偿，稳态振荡 | 全部删除，单凭据 `w` |
| 1X 里仍 credit/depth 节流 | 0.101 前 | 菜单/加载拿不到自由速率样本 | 1X/MEASURE 一律豁免 |
| 队列满就停止取 WGC | 0.188 前 | WGC 池堵死 → 游戏被反压冻结 | 永远抽干池，满则丢最旧 |

## 2.6 测试映射（当前 `ctest` 38 套）

| 不变量/机制 | 测试 |
|---|---|
| I2/I6 限帧器（累加、迟到 clamp、同值不重锚） | `test_core.cpp` |
| I2 心跳门（同帧 ack 算活） | `test_core.cpp` |
| I3 档位公式 | `test_core.cpp` |
| I4/I1 三态机与稳定判据 | `test_core.cpp`（含 2026-12 三态修复回归：1X 内尺寸事件、MEASURE 重开、时钟回退、真中位）、`test_consumer*.cpp` |
| I12 叠加层/OSD/输入穿透（样式/relay/维护/锚点/重画） | `test_overlay_input.cpp`, `mgpu_cli overlay*` |
| I8 呈现策略（地板/跳过/补齐/VRR sync） | `test_present.cpp`, `test_presenter.cpp` |
| 环/队列/抽干/配对 | `test_transport.cpp`, `test_consumer_pipeline.cpp` |
| **会话/ACK token/槽复用（P1-7）** | `test_xm_session.cpp`, `mgpu_probe` |
| **env 值解析（20.3 缺陷）** | `test_xm_session.cpp` |
| **发布间隔 p50/p90（acc）** | `test_xm_session.cpp`, `mgpu_probe` |
| **16 槽布局 / marker 量程 / 相机 / 三时间戳（P2）** | `test_p2_pure.cpp` |
| **MEASURE 稳定判据 / 换档 shift_gen（P4）** | `test_p4_pure.cpp` |
| **输出间隔/游程 + schema/事件导出（P5）** | `test_p5_pure.cpp` |
| **配置单一来源 / 部署可逆 / 命令行（P6）** | `test_p6_pure.cpp` |
| **quirks 默认 log、未知 exe 不修正（P7/I10）** | `test_p7_pure.cpp` |
| 指标 sink 非阻塞、后台写 | `test_metrics*.cpp`, `test_telemetry.cpp` |
| 测量闭环 w→cap→决策 | `test_work_sampler.cpp`, `test_cap_loop.cpp` |
| 编码/颜色/UI/光流参考实现 | `test_fg_reference.cpp`（本次扩展 v2.2 码流 + 支撑域） |
