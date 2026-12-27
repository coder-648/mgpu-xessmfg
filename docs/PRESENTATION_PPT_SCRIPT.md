# 视频 / 连续 PPT 讲稿：mgpu 双显卡补帧（当前主线 `mgpu_xessmfg`）

> 目标：用一套连续 PPT（约 17 页、**10–12 分钟**）讲清 **核心价值 → 核心架构 → 使用方式**，
> 配合视频发布与 GitHub 项目主页。只讲当前主线 `mgpu_xessmfg`；历史版本只在"演进"一页一笔带过。
> 讲法：一页一个结论；下一页只展开上一页的一个点；数字全部来自仓库实测文档（文末列出处）。

---

## 使用说明（录之前看）

- **节奏**：每页 30–45 秒；架构/控制面页可 60–80 秒；总时长 10–12 分钟。
- **画面**：每页 1 个主视觉（架构图 / 截图 / 数字表 / 实机录屏）；口播稿不要照读。
- **统一比喻**：
  - 渲染卡 = **"画师"**（只画 + 记下动作草稿）；
  - 消费卡 = **"动画师"**（把 1 张画变成 k 张前后帧，按显示器节拍播）；
  - 跨卡数据 = **colour / MV / depth 的"压缩小数据"（FR 码流）**，写进同一个共享槽；
  - 控制面 = 两端各有"**导演**"（Supervisor）＋ 一条**对讲机事件总线**。
- **素材**：`docs/bilibili/images/*.png`（界面截图）、本文件 ASCII 图（PPT 用方框重画）、
  `README.md`「实测数字」、`mgpu_xessmfg/docs/rewrite/102_…md`、实机录屏（OSD 帧率/延迟对比）。

---

## Slide 1 — 封面

**画面**：项目名 + 实拍 120fps OSD

**口播**：
> "这是 mgpu，一个把游戏的**帧生成拆到第二块显卡**上的开源项目。
> 不换显卡，把 30、40、60 帧补到 120 帧。今天用十几分钟讲清三件事：它解决什么问题、它的核心架构怎么搭、以及怎么用。"

---

## Slide 2 — 问题：单卡帧生成在跟游戏抢 GPU

**画面**：单卡示意图（游戏渲染 + DLSS-FG 挤在同一块 GPU）

**口播**：
> "开 DLSS 帧生成，插帧和游戏跑在同一块显卡上：帧数上去了，但帧时间抖、延迟涨。
> 我们的思路很直接：**渲染留在主力卡，插帧和上屏搬到第二块卡**。"

---

## Slide 3 — 一句话方案：两张卡 + 一份跨卡小数据

**画面**：渲染卡 ——「colour / MV / depth（FR 码流，同槽发布）」→ 消费卡（插帧 + 上屏）

**口播**：
> "渲染卡只多干一件事：把每帧的**颜色、运动矢量、深度**编码成 FR 码流，写进跨卡的共享槽。
> 第二块卡解码、用 XeSS-FG 把 1 张变 k 张、再按显示器节拍逐帧上屏。
> 两张卡各有自己的 Supervisor，用一条共享内存**事件总线**对讲，谁该启动、该重置、该退出都靠事件，不靠猜。"

---

## Slide 4 — 为什么必须是两个进程

**画面**：两个进程框 + 两个"死亡点"（同进程建第二厂商设备 = 死锁；副卡崩 = 不带走游戏）

**口播**：
> "两个硬事实：同一进程里建第二家厂商的 D3D12 设备会**死锁**；拆开后副卡崩溃、被回收，也不带走游戏。
> 所以消费卡是独立进程，而且由游戏里的 `FgGovernor` 用 Job Object + 游戏 PID 绑定拉起，游戏退出它自动回收。"

---

## Slide 5 — 核心架构（全片最重要的一页）

**画面**：完整架构图（照 `README.md`「核心架构」重画，含数据面 + 控制面两条连线）：

```text
渲染卡（游戏进程）                                      消费卡（独立进程）
  Game.exe                                                mgpu_vrr_host.exe（Supervisor）
   ├ fakerFG.dll（dxgi / nvngx_dlssg 代理；sl.interposer 原地钩） ├ 拉起/回收 worker、early spare、热备
   │   · 冒充 DLSS-G / 代理 swapchain                        └ ConsumerWorker
   │   · 抓输入 colour/MV/depth/相机/jitter/reset               ├ 等槽 fence → 解码 colour/MV/depth
   │   · FgGovernor：游戏态权威 + 自动拉起消费端                 ├ XeFG：1 输入 → k-1 张插值帧
   └ xess_mfg_producer.dll                                       └ own presenter：自有 flip 链 + VRR
       · FR 码流（colour R10 无损 / MV 逐位无损 / depth FP16 近似）    real + gen0..k-1 逐帧 vblank 上屏
       · 16 槽共享环 + 跨卡 fence；限帧器把输入压到 120/k
   ① 数据面：共享内存槽 + 共享纹理 + fence（同 publication：colour+MV+depth）
   ② 控制面：FG Event Bus v2：P(FgGovernor) ↔ S(Supervisor) ↔ W(Worker)
```

**口播**：
> "左边渲染卡：`fakerFG.dll` 顶替 DXGI 和 DLSS-G 的位置，游戏以为自己在跑帧生成，其实我们只**记录输入**。
> `xess_mfg_producer.dll` 把 colour/MV/depth 用 FR 码流编进 16 槽共享环，同时用限帧器把输入压到 120/k。
> 右边消费卡：Supervisor 管会话，worker 解码、插帧，最后**我们自己的呈现器**按 vblank 上屏。
> 两条连线：数据面走共享槽；控制面走事件总线——这是最新版和早期最大的不同。"

---

## Slide 6 — 控制面：双端 Supervisor + FG 事件总线

**画面**：星形图 P↔S↔W + 事件时序（SessionRequest → PlanUpdate → Ready → Active → Pause/Resume → End）

**口播**：
> "控制面是这版的核心：
> 游戏里是 **FgGovernor**——只有它知道游戏现在是不是在出 FG 帧（quiet 窗 + 证据）；
> 消费端是 **Supervisor**——只有它知道用户要不要开、worker 活不活；
> worker 只服务当前会话号 `sid`。
> 三者用一条**星形事件总线**：共享内存里每条链路双向 1 写 1 读环，加命名事件唤醒，微秒级、不轮询。
> 会话生命周期、布局/颜色/XeFG 重置、暂停/恢复、热备切 worker、心跳和重传，全都是**显式事件 + 确认应答**。
> 效果：游戏开关 FG、切分辨率、菜单，不再出现'互相观察对方变了再补救'的时序抖动。"

---

## Slide 7 — 一帧的旅程（6 步）

**画面**：横向 6 格时序图

**口播**：
> "① 游戏渲染，DLSS-G Evaluate 被接住；
> ② FgGovernor 确认 FG 状态，事件总线完成会话；
> ③ producer 编码 colour/MV/depth、写槽、Signal fence，限帧器卡住下一帧；
> ④ 消费卡 worker 等 fence、解码、组批（同一 publication，天然同帧）；
> ⑤ presenter 按 vblank 播 real 和 k-1 张生成帧；
> ⑥ presented/ACK 和 GPU busy 反馈回来，自动决定下一批 k。"

---

## Slide 8 — 关键设计 ①：同槽同 fence 的跨卡数据

**画面**：一个 16 槽环的示意：每槽 = colour + MV + depth 同一个 fence；旁边标流量（4K：colour ~23MB/帧、MV/depth 压缩）

**口播**：
> "第一个关键设计：**颜色也跨卡，而且和 MV/depth 同槽同 fence**。
> 早期用 WGC 抓窗口，延迟高；最新版为了延迟把颜色也做成跨卡流：`fr_direct` 压缩后 4K 每帧约 23MB，走异步 DMA 拷贝。
> 三条流写进同一个 publication，消费端按槽和 fence 取——**天然同帧**，`pair2 strict` 实测 100%，不需要再靠画面四角画 marker 去配对。
> 码流方面：colour 是 R10 无损、MV 逐位无损、depth 默认 FP16 近似（最大相对距离误差约 0.09%，可开关退回逐位无损）；这是画质不爆的前提。"

---

## Slide 9 — 关键设计 ②：自持呈现 + VRR

**画面**：一批 = real + gen0..gen(k-1) 铺在 k 个 vblank 上；标注 waitable / maxlat=4 / present sync

**口播**：
> "第二个关键设计：**呈现器自己写**。
> 一批 k 帧——1 张真帧 + k-1 张插值帧——铺在 k 个显示器 vblank 上；用 waitable 交换链 + VRR + 自己的节拍器。
> 欠供就交给 VRR，绝不补重复帧。只有自己控制呈现，才能决定这一批怎么铺、怎么和 k 联动。"

---

## Slide 10 — 关键设计 ③：自动 k（只信 GPU busy）

**画面**：公式 + 状态机：
`T_render = gpu_busy(P90)×safety(1.25) + prodCost`；`F_tail = 1000 / T_render`；`k = ceil(target_fps / F_tail)`（target_fps = VRR 下界，120Hz→116）；升档即时、降档驻留 600ms

**口播**：
> "倍率 k 自动决定：测游戏在渲染卡上的真实 GPU 忙时（乘安全系数、加上我们自己的 producer 成本），换算成可持续输入帧率 F_tail，然后 k = 目标帧率 ÷ F_tail 向上取整——目标帧率默认取面板 VRR 下界，120Hz 就是 116。
> 踩过的坑是想再加一层'翻转计数验证'，结果受驱动采样影响反复误判，k 来回抖；
> 最后收敛成**只看 GPU busy 一个信号**：PRAGMATA 上 k=3 稳、零撤销，五款游戏统一一套代码。"

---

## Slide 11 — 实测数字

**画面**：五游戏表（k 分布 / out p50 / real_at_present p50-p90）

**口播**：
> "五款游戏的实测：
> 输出中位数 118.6 到 120 帧；端到端延迟中位 55 到 74 毫秒，随 tick 走——k=3 约 55~62ms，k=4 约 58~74ms。
> PRAGMATA 上 k 最稳：65 秒里 55 次 k=3，零撤销；消费端 worker 捕获 0.8ms、准备 0.4ms，exec 失败 0。
> 早期 1.x 版实测过渲染卡额外开销约 5~8 个百分点（不含开 FG 本身的 3.5pp）；最新版关了 UI 合成，开销更低。"

---

## Slide 12 — 演进（一笔带过）

**画面**：四个节点时间线，每节点一行字

**口播**：
> "仓库里保留了四代代码：最早是 ReShade 插件加 bridge 的实验版，然后有固定倍率 + 图形界面的 1.x，中间做过动态倍率原型，
> 现在是 `mgpu_xessmfg` 这一代：双端 Supervisor + 事件总线 + 颜色跨卡 + 自持 VRR + 自动 k。
> 旧版今天只提这一句，主线和 Git 历史里都能看到。"

---

## Slide 13 — 工程与质量：怎么保证"改不坏"

**画面**：左"平台无关控制核 = 纯函数 + 离线单测（Linux 可跑）"；右"复现台 fr_harness + 事件场景 9/9 + 指标/数据集 + 离线分析器"

**口播**：
> "工程上分两层：平台无关的控制核——限帧、决策、时态、协议——全是纯函数，Linux 上就能跑单测；
> 数据面有完整指标（每秒 JSONL）和数据集 dump，还能离线重放对照。
> 控制面有专属复现台：用 `fr_harness` 冒充生产端，跟真实 host 跑事件场景——抖动合并、菜单、几何切换、worker 被杀、游戏崩溃等 9 个场景全 PASS，控制事件各跳延迟都在亚毫秒到几百毫秒内。
> 正是这种可定位，才敢把 k 从启发式收敛成一个公式。"

---

## Slide 14 — 支持与限制

**画面**：左：五游戏表（引擎）；右：限制（红字：反作弊 / 独占全屏）

**口播**：
> "已实机验证 5 款：2077、Wuchang、PBZ、Khazan、PRAGMATA，覆盖 RED4、UE5、UE4、RE Engine。
> 边界要说清：只能单机离线，带反作弊的在线游戏千万别用；必须无边框/窗口化全屏；需要两块显卡（核显加独显也算）；HDR 要 R10/HDR10。"

---

## Slide 15 — 怎么用：复制文件就能用

**画面**：三步流程图 —— ① 先把游戏裸跑一遍（着色器编译 + 存档）→ ② 发布包全部文件复制到游戏根目录 → ③ 启动游戏开 DLSS 帧生成；旁边贴 `mgpu_shim.ini`（全游戏通用，标"不用改"）

**口播**：
> "使用非常简单：
> **先建议把游戏裸跑一遍**——不带任何补帧文件启动一次，进到画面、让着色器编译完，并且存一个档再退出；首次启动游戏往往在编译着色器、又没有存档，这时直接挂补帧容易出异常。
> 然后把发布包里的**全部文件复制到游戏根目录**（游戏 exe 所在的目录）就行：不需要安装器、不用改配置、也不用设环境变量——包里带一份**全游戏通用**的 `mgpu_shim.ini`，开关都配好了，不要动它。
> 启动游戏、开 DLSS 帧生成，剩下全自动：游戏里的 FgGovernor 自动拉起消费端，early spare 预热，首帧上屏；游戏退出，消费端自动回收。日志就在游戏目录里。"

---

## Slide 16 — 下一步：让 A 卡也能当渲染卡

**画面**：FSR 输入 → FSR 输出 双卡图（A 卡渲染 FSR3 FG → 现有传输 → 消费卡 headless FSR3 FG）+ 三阶段 S0/S1/S2

**口播**：
> "现在触发方式是 DLSS-G，只覆盖 N 卡游戏。下一步是 FSR 输入到 FSR 输出，让 A 卡也能当渲染卡。
> 已经通读 OptiScaler 的 FSR 实现，抓流点就是 FFX API；方案在仓库 104 号文档：先抓 trace，再把输入接到现有传输，最后在消费卡用无交换链的 FSR3 FG 出帧。
> 欢迎有兴趣的同学一起做。"

---

## Slide 17 — 结尾：项目主页与参与方式

**画面**：GitHub 仓库首页截图 + GPL-3.0 徽章 + 链接/二维码 + 致谢

**口播**：
> "代码和一百多篇工程文档都在 GitHub，GPL-3.0 开源。
> README 里有架构图、实测数字、使用步骤和关键配置；`mgpu_xessmfg/docs/rewrite/` 里是逐轮实测与踩坑因果链。
> 欢迎提 issue、适配新游戏，或者来讨论 FSR 和延迟优化。谢谢观看。"

---

## 附：录完检查清单

- [ ] 三件事讲清了：**核心价值**（拆到第二块卡，30/40/60 → 120）、**核心架构**（Slide 5 架构图 + Slide 6 控制面 + Slide 7 六步）、**使用方式**（Slide 15：先裸跑游戏一次 → 全部文件复制到游戏根目录 → 启动开 DLSS FG；通用 ini 不用改）
- [ ] 已纠正的口径没有再出现：**颜色是跨卡 stream（同槽同 fence）**、**有 Supervisor + 事件总线**、**marker 配对只是旧 WGC 路径**
- [ ] 提醒了限制：单机/离线、无边框全屏、双卡、HDR R10、当前只覆盖 DLSS FG
- [ ] 视频简介贴：README、`mgpu_xessmfg/docs/rewrite/102`、许可证、免责声明
- [ ] 每页一句大字结论；历史版本只在 Slide 12 一笔带过

## 附：数字与事实出处

| 内容 | 出处 |
|---|---|
| 五游戏 k 分布 / out p50 / real_at_present / PRAGMATA undo=0 / worker 0.8·0.4ms | `mgpu_xessmfg/docs/rewrite/102_ROUND_SUMMARY_PRAGMATA_RE_2026-12-28.md` §10.1、§1 |
| 自动 k 公式、`VERIFY=off`、`UNDER_SLOW_MS=1500`、`IP_MIN=4 / BOUND=0.35` | 同 102 §2；`101_PRAGMATA_RE_ENGINE_LIVE_2026-12-27.md` §4–§5 |
| 颜色跨卡 stream（延迟原因、fr_direct、post-present、DMA/packed、16 槽） | `mgpu_xessmfg/docs/rewrite/78_LATENCY_ROUND_SUMMARY_AND_PBZ_HANDOFF_2026-12-25.md:625`（"颜色必须走 stream，WGC 因延迟废弃"）、`include/mgpu/transport/xm_transport.h:307-340`、`tools/perf/win/cons_pragmata_launch.bat`、`prod_pragmata_live.bat` |
| 同槽同 fence 发布 / pair2 strict 100% / marker 只在 WGC 路径 | `src/runtime/host_colour_stream_win.cpp` 头注、`host_pipeline_win.cpp:272`、`cons_pragmata_launch.bat`（`MGPU_MARKER=0`） |
| FR 码流：colour R10 无损 / MV 逐位无损 / depth 默认 FP16 近似（最大相对距离误差 0.089%，`MGPU_DEPTH_FP16=0` 退回逐位无损）/ 内容尺寸 100% | `docs/rewrite/13_COPY_CODEC.md` §13.8、`include/mgpu/fg/fr_codec_bridge_win.h:55-65`、`include/mgpu/transport/xm_transport.h:160-200` |
| Supervisor / 事件总线（星形 P↔S↔W、事件字典、会话/重置、热备、自动拉起与 Job 绑定） | `include/mgpu/transport/fg_bus.h`、`docs/rewrite/84`、`86`（9/9 场景、热切 33ms/113ms）、`93`、`94`（autolaunch + Job + bound） |
| 协议 v8 / 映射名（`Local\mgpu_xessmfg_v1` + `_anchor` + `_p<pid>_g<gen>`） | `include/mgpu/transport/xm_protocol.h:33-39`、`src/transport/xm_tx_layout_win.cpp:643` |
| UI 合成放弃（87%→92%、k=3 掉到 86~102） | 102 §1/§3 |
| 旧 1.x 渲染卡开销 +5~8pp（94→97.5→100→102.5） | `lock_frame/README_1.3.3.md`「性能开销（实测）」 |
| FSR 输入→输出方案（S0/S1/S2） | `mgpu_xessmfg/docs/rewrite/104_FSR_IN_FSR_OUT_OPTISCALER_REVIEW_AND_PLAN_2026-12-28.md` |


