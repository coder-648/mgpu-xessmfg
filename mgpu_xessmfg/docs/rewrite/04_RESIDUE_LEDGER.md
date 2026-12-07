# 04 残留机制与缺陷台账（Residue Ledger）

> “残留”= 版本演进中为修某个真机问题叠加、但后来变成反噬的机制；“缺陷”= 明确
> 与设计/协议不符的实现。每条给出：证据 → 症状 → 处置（保留/修/删）→ 守护。
> 处置为“删”的项，重写工程里**不得**以任何形式复活（需要新机制时另开文档）。

## 4.1 控制类（最重要）

| # | 残留/缺陷 | 证据（当前源码） | 症状 | 处置 |
|---|---|---|---|---|
| R1 | 用 `pace.gen`（每 500 ms 自增）或周期事件清 `s_next` | `producer.cpp:5304-5329` 已修；“gen 每 500ms +1”在 `160_main.inc:2397-2406` | 限帧器周期性放开：60 目标跑成 62 | **删**：只有 tick 真变/显式事件重锚；`tests/test_core.cpp` |
| R2 | ack 判活 `nowq > s_ack_qpc` | `producer.cpp:5371-5377` 已修为 `>=` | 同帧 ack 恒假 → 越健康越不限速 → 过供 65/s | **删**：`PublishGate` 用 `now-last_ack`；单测 |
| R3 | `inflight==0` 当限速豁免 | `producer.cpp:5413-5424` 的注释与当前判定 | 呈现越快越豁免 → 每帧旁路 | **删**：只允许 presented==0 / state≠RUN |
| R4 | `kernel_depth` / Little `in_flight_max` 当速率机制 | `mgpu_shared.h:858-862`, `160_main.inc:2841-2844`（已删执行） | 消费者 present 时长反向决定输入（00:20 双吸引子） | **删**：只保留环容量安全边界 |
| R5 | 探针 / 自由速率 / 自由样本环 | `040_cadence.inc:1604-1612`（定义，已无消费者）、`160_main.inc:2847-2848`（删除说明）；`DfCapability` 墓碑 `mgpu_shared.h:788-791` | 周期性放开 credit 制造 gap；`1/(Δt−wait)` 高估 ~2× | **删**：能力只由 `w`（work_p50）给出 |
| R6 | AIMD / k-pin / beat / 每档 w 表 / 滞回带 | `040_cadence.inc:1788-1799, 2065-2071, 2118-2148` | 多控制器互相补偿：稳态 60x2↔40x3、2 s 冻结 | **删**：单凭据决策 + 事件驱动；`decide.h` |
| R7 | SHIFT 态 / 两段式升档 / 试降 | `160_main.inc:2604-2607, 2663-2671`（SHIFT 删除说明） | 旧 plan 残留、换档 0.7 s 凹陷 | **删**：换档 = 一次整体 reset（I5） |
| R8 | 用 `wait%/samples/settled` 推断采样有效性 | `DfCapability.settled_ms` / `k_measured` 注释 `mgpu_shared.h:788-791` | 22:04 那轮 wait 冻结、三次窗口全失败 | **删**：显式三态机 + MEASURE 清环（I1） |
| R9 | 1X 里仍 credit/depth 节流 | `160_main.inc:2786-2799`（幂等写 1X 豁免） | 菜单被压到 30 fps、自由样本缺失 | **保留正确行为**：1X/MEASURE 一律豁免；单测 |
| R10 | 队列满就停取 WGC | `160_main.inc:3226-3269`（0.188 已修） | WGC 池堵死 → 游戏被反压冻结、菜单长卡 | **保留正确行为**：永远抽干、满丢最旧；`K_drop_oldest` |
| R11 | 用 `K_cap_period_ms` 当限帧精度 | `DUAL_GPU_FG_DESIGN` §8/§10.3 | 把 GPU present 节奏（≈I_game）误当限帧器精度 | **修**：限帧精度只看 producer `acc_p50/p90`；指标文档化 |
| R12 | 每 500 ms `DwmGetCompositionTimingInfo` | CHANGELOG 0.1.194 条 | 同步 COM 在呈现线程 → 菜单/合成繁忙时卡上屏 | **修**：10 s/事件触发；生产者只用本地 refresh_hz |
| R13 | 多套 k 控制器并存（`--dyn-mfg` / `--interp-auto` / `--interp-cadence` / `--df-beat`） | `040_cadence.inc:724-822`、`040:205-480`、`160_main.inc:3104+`；互斥逻辑 `160_main.inc:1878-1884` | 谁写 k 不确定；两套控制器互相让路，行为取决于命令行 | **删**：发布版唯一 `df_k_from_w`；日志 `k owner=df`；见 22.3 |
| R14 | per-game quirks 默认 `APPLY` | `025_input_quirks.inc:37` | 未显式开启就改 MV 抖动/深度方向，问题被掩盖 | **改**：默认 `LOG`；apply 显式并逐项回显 |
| R15 | `090_stream_auto` 第二慢控制器 | `090_stream_auto.inc:1-90` | 改 StreamPercent 会清发布帧、改变带宽/延迟，易被误当控制效果 | **移出控制**：仅 A/B，默认关；不得影响 k/pace |

## 4.2 协议/传输类

| # | 缺陷 | 证据 | 症状 | 处置 |
|---|---|---|---|---|
| P1 | `frames[].ready` 只写 0 从不置 1 | `producer.cpp:5696`；`mgpu_shared.h:469-473` 注释 | 按注释判就绪永远拿不到帧 | **删**：就绪只用 `published`+fence；新协议不设 ready |
| P2 | `SharedControl` 从 v2 膨胀到 v35 | `mgpu_shared.h:25-124` 的版本史 | 死字段（`marker_tile[]`、scar、colour stream）占结构、误导读法 | **修**：新协议固定字段；旧字段标注 deprecated |
| P3 | `kMaxSlots` 4→8→16→32 反复 + 每流 slots 不同 | `mgpu_shared.h:294-310, 440-443` | 容量/延迟/显存来回翻烧饼 | **修**：容量由 `SlotPlan` 一次算清（块 12） |
| P4 | 颜色双路径残留（stream0 曾传 colour） | `mgpu_shared.h:98-105`；v31 退役 | 两套颜色路径分支 + dead 字段 | **删**：colour 只走 WGC |
| P5 | `consumer_request` / `StreamPercent` 是单向 hint 但被当反馈 | `mgpu_shared.h:192-212` | 控制环里出现“producer 按请求改内容”的隐含回路 | **修**：只作为 A/B 开关，不进控制 |
| P6 | 跨卡 fence 与 ack 语义混用 | `mgpu_shared.h:469-495`；`producer.cpp:5182-5184` | 用 per-slot fence 当全局水位 → 漏排/重复 ack | **修**：`pub_seq` 排序、`published` 做 ACK token（块 12 文档化） |
| P7 | COPY list 上做 barrier / 对 title 资源 barrier 崩驱动 | `producer.cpp:2813-2847` | `nvwgf2umx.dll` 0xC0000005 | **保留**：只用独立 DIRECT 队列 + frame fence；COPY 仅在状态匹配 |
| P8 | `--fg-colour shared` 死路径仍在解析/建 sink | `020_state_overlay.inc:880`、`160_main.inc:640-651`；producer `g_want_colour_session=false`（`producer.cpp:322-323, 4188-4191`） | 用户以为可切跨卡 colour；实际无发布，白等/黑屏 | **删/标注**：发布版只 WGC；开关保留但日志明确“dead/legacy” |

## 4.3 注入/记录类

| # | 缺陷 | 证据 | 症状 | 处置 |
|---|---|---|---|---|
| S1 | 多别名 + 双实例桥复杂 | `faker_fg.cpp`, `proxy_kernel.cpp`, `fg_internal.h:NgxBridge` | 难以定位“哪个实例在回答” | **保留方案**，收敛为三件套并文档化（块 10） |
| S2 | 架构伪装/能力补丁散落 | `proxy_kernel.cpp:216-341` | 非 RTX 开门失败难查 | **集中**为一个组件 + 布局断言（块 10） |
| S3 | XeFG 初始化陷阱散落 | `040_cadence.inc:903+`（init_fg）、`faker_fg/backend_xefg.cpp:1190-1240`（Desc/掩码/哨兵） | InitFromSwapChain 不可用/-15 无 XeLL/掩码 | **集中**：`XessFgBackend::init` 结果码映射（块 17） |
| S4 | 一个 present 多 lane 重复记录 | `faker_fg.cpp:797-881` | producer 3x 发布 → no_slot | **保留正确行为**：按 pending/seq 去重；单测/真机 |
| S5 | 记录里的资源状态靠猜 | `provider.cpp` 状态默认值；`producer.cpp:2816-2833` | 错误 barrier / 错误颜色 | **修**：能声明就声明；不能声明走“已验证状态”并留日志（块 11/13） |
| S6 | UI 与数据面强耦合且无重写计划 | `ui/mgpu_ui.cpp` 7,631 行；安装/ini/启动/统计全在手写 Win32 里 | 改 consumer 参数/ini 就要改 UI；无法单测 | **分层**：`deploy_plan/ini_map/launch_plan` 纯逻辑 + Win32 执行（块 21） |
| S7 | 模块职责交叉：`110` 名字是 dump 却含时间原语；`130` 含 ack/预取/拷贝队列 | `110_pair_dump.inc:1-30`（`qpc_ms/df_wait_until_ms`）；`130_input_cache.inc:55-437` | 读文档找不到“等待/ack/预取”在哪；重写易漏 | **拆**：时间→platform；ack/预取/拷贝→transport 对象；dump 独立（块 12/13/22） |

## 4.4 “必须保持”的正确机制（不要误删）

1. 限帧器的累加推进与迟到 clamp（R1 的修法本身）。
2. 三态机（RUN/MEASURE/1X）与 100 ms/3 s/8 s 常数。
3. MEASURE 期间 k=1、无反压；DECIDE 只读清环后的 `w`。
4. 换档 = 一次整体 reset（含 presented_seq 推进 + ready 清空 + XeFG 重初始化）。
5. 呈现：到达驱动 + 0.6 vb 地板 + 欠供跳过（VRR）；sync=1。
6. 配对：marker 的 seq12+ms12 精确匹配；无匹配显式 1X，不猜。
7. 跨卡：独立拷贝队列 + per-slot fence + 本地拷贝后再 tag。
8. colour 恒走 WGC；共享环只有 MV/depth[/UI patch]。
9. 指标是被动 sink，任何字段不得回灌控制。

## 4.5 台账使用方式

- 每个块文档的“问题”一节必须引用本表编号；实现提交信息也引用编号。
- 删除类项（R1–R8、P1/P4）在 `mgpu_xessmfg` 中**没有对应代码**；
  只允许存在“为什么没有它”的注释与测试。
- 若真机出现新问题需要新机制：先在 `99_ROADMAP.md` 记录现象与判据，
  再新增不变量/机制文档，**不得**直接改控制核。
