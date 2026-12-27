# 86 本轮交接：事件总线重构 + 复现台验收 + XeFG 干净重置（2026-12-25）

新对话直接接手看这篇即可。全部工作都在**复现台**（`fr_harness` + 真实 `mgpu_vrr_host`），**未上真机**。
细节过程在 `84_FG_EVENT_BUS_REDESIGN_2026-12-25.md`（§15–§27 落地切片）与
`85_XEFG_CLEAN_RESET_REFERENCES_2026-12-25.md`（§7–§10）。

---

## 1. 本轮完成的三件事

### 1.1 双端通信事件总线重构（84 文档）
- 落了完整的「WebSocket 风格长连接 + 事件字典 + 三端状态机（P/S/W）」协议层，并且**接进了真实宿主**：
  - P 端：`fg_governor_win.cpp`（`MGPU_FG_BUS=1` 才开；默认 0 = 旧 FgLink 路径不变）
  - S 端：`host_run_win.cpp` 内置 supervisor；W 端：`mgpu_vrr_host` + 专用泵线程
- 新增代码（约 3384 行）：
  | 文件 | 行 | 作用 |
  |---|---|---|
  | `include/mgpu/transport/fg_bus.h` / `fg_ring.h` / `src/transport/fg_bus_win.cpp` | 181/75/263 | 事件字典（37 type）、信封、1写1读 ring（ctrl+info）、命名事件唤醒 |
  | `include/mgpu/runtime/fg_peer.h` / `src/runtime/fg_peer_win.cpp` | 124/283 | 端点 Peer：自动 ack/pong、未确认窗口+重传、seq 去重、resync、liveness |
  | `…/fg_producer_sup.h` / `fg_producer_sup_win.cpp` | 107/367 | P 状态机：OffGrace 可取消、EvStreamPause 1X 保活、standby 回收、两级发布门 |
  | `…/fg_supervisor.h` / `fg_supervisor_win.cpp` | 95/498 | S 状态机：spawn/Job Object 回收、同 sid 重拉、Relayout、End 握手、`[sup]` 日志 |
  | `…/fg_worker.h` / `fg_worker_win.cpp` | 74/222 | W 状态机：Hello→PlanUpdate→WorkerReady→Active→Suspended→Drain |
  | `tools/perf/win/test_fg_bus.cpp` / `test_fg_session.cpp` / `test_fg_gov_bus.cpp` | 299/310/174 | 三套协议/状态机冒烟（含跨进程、三进程） |
  | `tools/perf/win/verify_fg_events.py` | 312 | bus 场景判据 + 事件时延指标/阈值 |
- 关键修复（真 bug）：
  1. `fg_peer_win.cpp` 重复 seq 仍回 Ack 但不再派发（幂等升级到传输层）；
  2. `fg_producer_sup_win.cpp` **OffGrace 丢边沿**（off 早于 `EvSessionActive` 到达时不武装 grace）；
  3. `fg_supervisor_win.cpp` 重复 `EvSessionRequest` 忽略、worker exit0 收尾、worker 重试与唯一链路名；
  4. bus 泵独立线程（不再被 stage_pacing/present 阻塞）；producer bus 门控两级（full / colour-only）。

### 1.2 复现台验收场景族 + 事件时延指标（84 §27）
- 9 个 bus 场景（`MGPU_FG_BUS=1` + `MGPU_COLOUR_PROTO=stream`）：
  `ev_flap_coalesce / ev_flap_burst / ev_menu_burst / ev_long_off_teardown / ev_1x_standby /
ev_geometry / ev_worker_kill / ev_loading_stall / ev_consumer_kill` — **全 PASS（9/9）**。
- 时延埋点 `[ev] who=<P|S|W> event=… t_us=QPC`；阈值见 84 §27.2。
  实测控制面各跳 **≤0.3ms**（最差 p95：accept→plan_applied 396ms、spawn→worker_ready 33-322ms、
  ready→ACTIVE 0.1ms、end→end_ack 418ms；全部在阈值内）。
- 冷启动基线（bench）：`window 15-16 / device 140-157 / chain 657-875 / inputs +94-312 / ready ≈1.0s`。

### 1.3 XeFG 干净重置（85 文档）
参考 `third_party/xess` SDK 指南、`MFG-Unlocker-main`、`OptiScaler-master` 三条规则来源，落地：
- **P0**：`own_presenter_destroy()` 销毁次序改为 XeFG 先 / XeLL 后（SDK §Shutdown 硬规则）；
  `xefgSwapChainDestroy` 返回值检查+重试+显式日志；`XessFgBackend::shutdown()` 同步检查。
- **P1**：`uncertainFgLifetime`（destroy 两次失败 → 重建路径改走 exit42 兜底）；
  `mfg_pacing_host_win.cpp` **retired handle 表**（unregister 记入，reset/begin_game_present 不再下传）。
- **P2 第一版**：`EvResetLayout` 进程内重置（`MGPU_BUS_INPROC_RESET=1`）：
  `bus_on_reset_layout` 置 `bus_reset_gen` 等主线程 done（≤15s，超时回落 exit42）；
  主线程 `stage_present` 持 `ring_mu` 做 history reset、presenter 保留；`FgWorker` 照常发 `EvWorkerReady{gen}`。
  实测 `EvResetLayout→done` **15-62ms / 20ms**（对比 exit42 的 0.3-0.6s bench / 1.2-3s 真机）。
- **「2k 叠 4k」修复（85 §10）**：根因=进程内重置保留 canvas，但 out 尺寸变了 → 颜色帧 2560x1440
  1:1 拷进 3840x2160 sink 左上、留旧 4k 边带 → 插值叠影。修：
  ① `bus_on_reset_layout` canvas 变了就回 exit42（新 worker 按新窗口尺寸建链）；
  ② `copy_colour_to_tex()` 尺寸守卫（不一致拒绝拷贝并告警）；
  ③ 数据埋点 `[host] colour/canvas size mismatch: colour=WxH canvas=WxH batches=N`；
  ④ 自动判据 `colour/canvas size mismatch batches <= 8`。
- 冷启动两项试验（85 §8）：轮询粒度 `Sleep(50→5)` 无收益（保留）；ring 等待与 chain 并行会拖慢 chain、
  总时长不变（**已回退**，host_run_win.cpp 留注释）。

---

## 2. 当前部署 / md5（`E:\mgpu_trackb_test`）
| 文件 | md5 |
|---|---|
| `bin\mgpu_vrr_host.exe`（= `build\Release`，已部署） | `f6d7960e57e948492aaa4ed04c79302a` |
| `bench\fr_harness.exe` | `e49d3e584300d812e883c85fe07b814d` |
| `bin\xess_mfg_producer.dll`（本轮未改） | `79138f1673c03d91ef1f3ffdcb76d809` |
| `bench\test_fg_bus.exe` / `test_fg_session.exe` / `bench\test_fg_gov_bus.exe` | `c23f2013…` / `3269a86f…` / `15ba36b0…` |

- 仓库 ↔ `E:\mgpu_trackb_test\src` / `bench\perf` 源码与脚本逐文件一致（最新一轮已 cmp 校验）。
- 常用命令：
  - 复现台场景：`run_scenarios_win.py --warmup 3 --only ev_geometry`（其它 `ev_*` 同理）
  - 单场景重判：`verify_fg_events.py --dir logs\scenarios\<tag> --tag <tag>`
  - 构建：`E:\mgpu_trackb_test\_build_3b6.bat`（= vrr_host + harness，`logs\build_3b6.log`）

---

## 3. 最新数据快照
- bus 场景：**9/9 PASS**；`ev_geometry`：`exit42=1 spawns=2 actives=3 gens=[1,2,3] pair2=100% out_meas peak 120.7Hz(n=22)`、
  同 canvas 的 gen3 进程内重置 **20.2ms**、`colour/canvas mismatch batches=1`。
- 协议层单测：28/28、44/44、23/23。

### 3.1 P3 增强续（2026-12-26，85 §16）：双 worker 槽 —— 热备（hot standby）与同 sid 提升

- **Supervisor 双槽**：`cur_`/`alt_` 指针角色 + `swap_slots()`（交换 child/pid/hello/wbase）；`pump_slot_` 路由 `on_w` / `on_w_spare`；
  `spawn_spare()` 在会话进行中（kActive/kSuspended/kRelayout）预拉 sid=0 热备（`[sup] standby spawn ... (hot)`，不计 judge spawns）。
- **热备握手不动会话状态**：S 以 sid=0 转 `EvPlanUpdate` 给 P；P 在 `sid_!=0` 收 `sid==0` 的 PlanUpdate → 静默回 `reused=1` 的
  PlanApplied+ProducerReady（无 `[ev]`）；S 把 sid=0 的 PlanApplied/ProducerReady 只转发给 `alt_`；spare 回 `EvWorkerReady` → `sb_ready_`。
- **同 sid 提升（hot swap）**：worker 退出（exit42 / fault retry）且热备就绪 → `swap_slots()` + `EvSessionAssign{sid}` →
  `[sup] standby reuse sid=.. pid=.. (hot swap)`；会话结束把就绪热备提升为 Idle 暖备；`EvGeometry` 布局变化收掉过期热备重拉。
- **开关**：`MGPU_FG_HOT_STANDBY`（默认 **0 = opt-in**：活动会话中第二个 worker 在 producer segment 结束时会一起 exit 0 → S 结束会话 →
  若 gate 仍 on，P 2.5s 后开新 sid，`ev_menu_burst` 等「单 sid/不重拉」判据会失败）；`ev_worker_kill` 场景 env 已开 `=1`。
- **实测（`ev_worker_kill`，hot=1）**：`S.standby_reuse->S.active_tx` **32.7ms**、`S.standby_reuse->S.present_ready` **113.2ms**（冷启动 2359ms）、
  `spawns=2 sids=[同 sid]`、pair2 100%、out_meas 120Hz、judge PASS。
- **全量回归**：`ev_*` **9/9 PASS**（8 场景 hot 默认关 + `ev_worker_kill` hot 开）；`ev_geometry`：rebuilds=2 fail=0 exit42=0 spawns=1、mismatch 0。
- **产物**：`bin\mgpu_vrr_host.exe`=`d00cc1e137d46f21c9e042eec5a42e7d`、`bin\xess_mfg_producer.dll`=`c45f2b39e214f54f776f5c9137343a71`
  （同步 bin / bench / 游戏目录）、`bench\fr_harness.exe`=`8a1bddafc45d51f38292e5d8e50210ab`、`bench\perf\run_scenarios_win.py`=`2ed195ab3725bb68c0418082d12c8787`。
- **下一步（未开始）**：热备默认打开前的「活动会话 + 第二个 worker 共存」语义收敛（spare 在 segment 边界不退出 / 不参与 1X fallback），
  或真机按需 `MGPU_FG_HOT_STANDBY=1` 灰度；以及 86 §4 的真机回归与 FG 插值 ground-truth 自动比对。

---

## 4. 未完成 / 新对话起点
1. ~~**canvas 变化的进程内处理**~~ → **2026-12-26 已实现（待复现台跑）**：`host_bus_canvas_rebuild()`
   （主线程持 `ring_mu` + pf worker 暂停握手 `rebuild_pause/parked` → 排空旧槽 → GPU 空转 →
   `own_presenter_destroy` + `xefg_restore_port` → `ResizeBuffers` → 重建 sink/up/up2/hud/lut/ui_local/of_fb →
   `own_presenter_create(新 canvas,k≥4)`）；`bus_on_reset_layout` 不再因 canvas 变化提前 exit42（失败/lifetime
   uncertain 才回落 exit42）；`ColourBridge::resize_sink`；`ev_geometry` 判据新增
   `canvas rebuilt in-proc (no respawn)` + `out_meas` 收紧中位≥100 + done 阈值 800→1500ms。
   详见 **85 §11**。**2026-12-26 复现台已验证**：`ev_geometry` 连续 4/4 PASS、全套 `ev_*` **9/9 PASS**
   （`rebuilds=2 fail=0 exit42=0 spawns=1`、3840→2560 297-328ms / 2560→3840 375ms、pair2 100%、out_meas 中位 120）。
   过程中还修了两个真 bug（见 85 §11.2）：① `stage_present` 握手块 unpark 早于状态复位；
   ② `XmConsumer` 跨线程无锁（poll_reinit 的 Unmap 与主线程/探针线程读 `c_`/`fwd_` 竞态 → 0xC0000005）→
   已给 `XmConsumer` 全公开方法加递归锁（`xm_consumer.h` / `xm_consumer_win.cpp` / `xm_consumer_transport_win.cpp`）。
   最新部署 md5：`bin\\mgpu_vrr_host.exe`=`e46f401f880b64a41ad1ab8bd87d8189`（临时；含 canvas 重建 + XmConsumer 锁）。
   **追加（2026-12-26，85 §12）**：切换窗口「几帧叠加」定位并修复 —— producer colour hook 在 relayout 前原地更新
   `streams[Hudless].width/height`，消费端 fr lane `fr_decode_colour` 只写 4K sink 左上 2K（2K 叠 4K）；
   修：`colour_sink_matches` 守卫（不匹配不解码、保持上一帧、强制 1X）+ prefetch 同守卫；1X 真帧 dump 验证拼缝消失、
   ev_* 9/9 PASS。最新部署 md5：`bin\\mgpu_vrr_host.exe`=`86f4ba0e4177f8c5f412ceeb3618b29a`。
   **再追加（2026-12-26，85 §13）**：producer 侧顺序修正 —— `record` 对输出尺寸变化立即重排（`out_changed`，
   不再等 15 帧候选窗口）、colour hook 校验后缓冲尺寸 == ring 布局（不等则不发布并触发重排）、去掉原地改写
   `streams[Hudless].width/height` ⇒ 切换窗口消失（0 条 mismatch / decode skip）；`xess_mfg_producer.dll`=
   `49b836fae496bedff1d5671c816ad686`（构建 `mgpu_producer` 目标，**需同步部署到游戏目录**，复现台 prod_base 从游戏目录复制）。
2. ~~**P3 warm standby / make-before-break**~~ → **2026-12-26 已实现（85 §14）**：新事件 `kEvSessionAssign`；S 在 Idle 预拉 standby worker（sid=0、完成 device/window/XeFG/ring init 但隐藏不发布），`EvSessionRequest` 到达直接绑定（`[sup] standby reuse`）→ 复现台 `ev_long_off_teardown` 会话 2/3 **req→ACTIVE 4.4ms**（冷启动秒级）；`Stopping` 期间新请求不再丢弃（`break busy` 收旧立即服务新 sid）；`MGPU_FG_WARM_STANDBY=0` 可回退；ev_* 9/9 PASS，判据新增 `warm standby reused` + `S.standby_reuse->S.active_tx`（p50 4.4ms）。产物：vrr_host=`e7bc5ecc…`、producer=`c4c617c5…`（部署到游戏目录+bench）、harness=`2b4313ac…`。
3. **真机回归**：bus 模式（`MGPU_FG_BUS=1`）、`MGPU_BUS_INPROC_RESET=1`、P0/P1 守卫都只在复现台验证。
   真机（Wuchang HDR OFF + DLSS FG ON；2077）需确认：`[sup]`/`[host] bus:` 日志、pub、pair2、时延指标、无 destroy 失败告警。
4. **FG 插值 ground-truth 自动对比**（彻底去掉人眼）：harness 导出期望中间帧 + 消费端 dump 输出帧 → 离线逐像素比对；
   当前已有 `pair2` / `4X-VERDICT` / 几何错配 / 速率 / 时延等自动判据。
5. ~~小项：`bus_on_reset_layout` canvas 变化时日志打两行 exit42~~（2026-12-26 已修：exit42 只打一行）；
   ~~`ev_geometry` 的 `out_meas` 判据收紧为中位≥100~~（已收，见 85 §11；依赖第 1 项跑通）。

---

## 5. 相关文件索引
- 设计/记录：`docs/rewrite/84_FG_EVENT_BUS_REDESIGN_2026-12-25.md`（§14 四轮复查、§15–§27 落地、§27 场景+指标）
- 参考+重置：`docs/rewrite/85_XEFG_CLEAN_RESET_REFERENCES_2026-12-25.md`（§1–§3 三参考规则、§4 差距、§7 P0/P1、§8 冷启动试验、§9 P2、§10 2k↔4k）
- 场景/判定：`tools/perf/win/run_scenarios_win.py`、`verify_fg_events.py`、`verify_fg_gate_harness.py`
- 协议单测构建：`bench\build_fg_bus_test.bat` / `build_fg_session_test.bat` / `build_fg_gov_bus_test.bat`（同 `tools/perf/win/`）
- 日志：`E:\mgpu_trackb_test\logs\`（`ev_*.log`、`scenarios\ev_*\judge.txt`、`ev_suite_verdict.txt`）

### 3.2 热备隔离（默认开）+ SceneDecision 核实（2026-12-26，85 §17）

- **热备（spare）与活动会话彻底隔离，`MGPU_FG_HOT_STANDBY` 默认改 1**：
  - S `spawn_spare()` 设 `MGPU_FG_SPARE=1`（`spawn_worker` 显式 `=0`）；spare worker 在 ACTIVE 前只做
    window/device/chain/targets（隐藏窗口 + D3D + XeFG），**不 attach producer**（不碰 DfSync/plan/xm ring/
    颜色源/overlay，不显示）；ACTIVE 后主线程补做 session/plan/inputs/overlay/capture（`attach_pending` /
    `g_spare_attach_pending` 期间 `host_bus_active()` 仍为 false，pf_worker/主线程都不碰 ring）。
  - 提升路径 3 个新暴露的问题已修：producer 同 plan adopt 用 DfSync 实时 `tp_plan_req` + plan 内容相等判定
    （否则 pending layout reset 被 colour-only 刷新 `g_last_pub_ms` 卡 8–10s）；adopt 走 `keep_ring` 同会话连续
    （不 reset ctl.frames/frames_published/g_seq/g_fv，否则新 worker 的 `last_` 停在旧水位要等 ~250 帧/8s）；
    worker attach 后带 800ms 上限循环 tick 握手直到 `hs_ack==hs_req`（ConsumerSession 150ms settle）；spare 启动
    即按 game 段（`if (p.want_game) h.game_mode=true`）避免先跑 demo 段。
  - 实测 `ev_worker_kill`：`standby_reuse→active_tx` 15–31ms、`standby_reuse→present_ready` **495–499ms**（冷 2313ms）。
- **SceneDecision detour 核实（85 §17.2）**：`libxess_fg 1.3.1.78` 的 `0x18A300` 全镜像只有 1 个引用
  （thunk `0xB9E0`，唯一调用点 `0x18B3B7` 在函数 `0x18B210`；`0x18B210` 仅由 vtable 槽 `0xF45D88→0x4670`
  间接进入 = SDK swapchain 包装层；内部 Execute `0x185800-0x1865B1` 调用图到不了）⇒ 内部 Execute 路径无库内
  scene-cut（`cut_count` 恒 0）。history reset 统一改由调用方 self-pair 批实现：
  `own_presenter_request_reset_history()` → `forceSelfPairN=max(n,2)`（原来只发 request_cut 是空操作）；
  `host_pacing` 两处 1X 退出、`host_present` 重建/canvas 重建改为调它；`host_pipeline` 两处保留 request_cut(2)（无害）。
- **全量 `ev_*` 9/9 PASS**（热备默认开）。产物：`bin\mgpu_vrr_host.exe`=`76ba6763faa9ca548c45bc8a31af478b`、
  `bin\xess_mfg_producer.dll`=`10fce19f7121a34467d0a8dbcd76a730`（已同步 bin/bench/游戏目录）、
  `bench\fr_harness.exe`=`8a1bddafc45d51f38292e5d8e50210ab`、`bench\perf\run_scenarios_win.py`=`2ed195ab3725bb68c0418082d12c8787`。

### 3.3 效率优化全量落地 + 热备提升首插值 settle（2026-12-27，85 §18/§19）

- **优化 5 项**：①`SessionRegistry::kick_handshake`（跳过 kAttachSettle 150ms）+ attach 各阶段刷 hb；
  ②`host_init_inputs` 拆 pre（fake MV/DP + up/up2/hudless 在 parked 预建）/ ring（等 ring/配对/pools）；
  ③`xm_producer_win.cpp` pending layout reset 静默门改看 `g_last_full_pub_ms`（默认 250ms，`MGPU_TX_RESET_QUIET_MS`；
  原 2s 且被 colour-only 刷新永不释放）+ 距任意发布 ≥25ms；④`Supervisor` 早 EndAck：`on_w(EvWorkerExited)`
  只置 `early_end_ack_`（在 pump 回调里 close cur_ 会 AV），`tick()` 里 `finish_stop(true)`，旧进程句柄进
  `zombies_` 后台回收；⑤`Supervisor.active_since_` + `hot_delay_ms`（默认 1500，`MGPU_FG_HOT_STANDBY_DELAY_MS`）
  延迟预拉热备；⑥`fg_governor_win.cpp` P 端点 1ms 泵线程（`CreateThread`，pump+snapshot，shutdown 停止 join）；
  ⑦`fg_producer_sup_win.cpp` EndAck 后保留 plan 缓存 → 同 plan 下个会话 `reused=1`（省 2s layout_settle）。
  注：`bench\fr_harness.exe` 由 `bench\build_harness.bat` 独立编译（不随 cmake 目标）→ 改 fg_governor/fg_producer_sup
  后必须重跑该 bat 并重编 `mgpu_fakerfg`。
- **热备提升首插值果冻（§19）**：`host_run_win.cpp` `first_active_settle` —— bus worker 首次 ACTIVE（冷/热备/暖备）
  先 `own_prev_invalid=true`（invalidate_prev + forceSelfPairN=2）+ 清 prev/pair/prefetch 状态，第 3 批起才插值。
- **实测（最终构建）**：`ev_*` **9/9 PASS**；`accept->P.plan_applied` p50 **2.0ms**（原 28–33ms）；
  `ev_worker_kill` `standby_reuse→active_tx` **2.0ms**、`→present_ready` **340.4ms**；
  `ev_long_off_teardown` `standby_reuse→active_tx` p50 **20.6ms**（原 2205ms）、`→present_ready` p50 **363.8ms/p95 141.2**
  （原 p50 2476ms）、`end_rx→end_ack` p95 **14ms**。
- **产物 md5**：host=`3bec807b480a98295dc4d8f3a4751103`、producer=`16281155512c2a91bb4133d01d50f6ad`、
  fakerFG=`32137f1775ffd6056b5fe6c19fe15b4d`、harness=`f641b2fb7a09aeb215e1411844a88206`。

### 3.4 修复：worker 重启后插值帧持续水平撕裂（adopt/keep_ring 默认关 + fence 静默门，2026-12-27，85 §20）

- 现象：`ev_worker_kill` 恢复后「第一个插值正常、其后所有插值帧一条水平撕裂线（位置随机、上下都有、持续）」。
- 定位（A/B + 用户视觉）：关热备(冷启动)、keep_ring 全状态复位、reset ctl frames 都仍撕裂；**关同布局采纳 `MGPU_TX_ADOPT=0`（真正 teardown+relayout）→ 撕裂消失**。
  ⇒ 根因在 producer 跨 worker 重启复用旧槽布局的 adopt 路径；已把 `MGPU_TX_ADOPT` 默认改为 **0（opt-in=1）**，代码与旋钮保留待后续定位具体字段。
- 配套：`producer_apply_pending_layout_reset` 的 GPU 静默改为 **producer slot 发布 fence 完成判定**（`g_slot[s].fence->GetCompletedValue() >= g_fv[s]`），
  `MGPU_TX_RESET_QUIET_MS` 默认 2000ms 仅作兜底超时（250ms 固定门会在 long_off 会话切换时撞在飞跨卡拷贝 → producer 崩溃）。
- 实测（adopt 关 + fence 门，最终构建）：`ev_worker_kill` `standby_reuse→active_tx` 1.8ms、`→present_ready` **966.6ms**；
  `ev_long_off_teardown` `standby_reuse→present_ready` p50 948.0ms/p95 849.1ms、`end_rx→end_ack` p95 5.5ms；全量 `ev_*` **9/9 PASS**。
- 最终 md5：host=`3bec807b480a98295dc4d8f3a4751103`、producer=`8cec5e02b82f24001c104369ef4db29b`、fakerFG=`32137f1775ffd6056b5fe6c19fe15b4d`、
  harness=`f641b2fb7a09aeb215e1411844a88206`（producer/fakerFG 已同步 bin/bench/游戏目录）。

### 3.5 撕裂根因确认并修复（adopt 默认恢复开启，2026-12-27 晚，85 §20.4–§20.6）

- 继续隔离：`MGPU_TX_ADOPT=1 + MGPU_ATTACH_REINIT=1`（consumer 采纳后重开 ring 映射）→ 撕裂仍在 ⇒ 排除 consumer 映射时机；
  再 `MGPU_TX_RECREATE_FENCES=1`（producer 采纳时重建每槽共享 fence + `fe_h` + `g_fv=0` + 更新 `fence_forward[]`）→ **撕裂消失**。
  ⇒ 根因 = adopt 跨 worker 重启**复用旧槽共享 fence/连续 fence 值**（旧 fence 已高完成值 + 新会话继续递增 → 消费端等待语义错位，
  槽数据（MV/DP/colour）部分新/部分旧 → 插值帧一条水平撕裂线、随机位置、持续；真帧不受 MV/DP 影响）。
- 最终默认实现：`MGPU_TX_ADOPT` 默认 **ON**；adopt 分支 `async_dma_drain()` → `reset_for_session` → `producer_reset_state(true)` →
  **重建槽 fence**（`MGPU_TX_RECREATE_FENCES=0` 可关）；consumer `init()` 记 `fwd0_at_init_`，`fence_forward_changed()` 检测；
  `host_run`：spare attach 握手 ack 后重开 ring 映射；冷启动 bus worker 进主循环前等 `fence_forward_changed()`（≤1s）再重开
  （`MGPU_ATTACH_REINIT=0` 可关）。
- 实测（最终默认构建）：全量 `ev_*` **9/9 PASS**；`ev_worker_kill` `standby_reuse→present_ready` **730.9ms**；
  `ev_long_off_teardown` p50 **698.0ms / p95 135.1ms**（adopt 快路径重新生效）；视觉（用户确认）撕裂消失。
- 最终 md5：host=`ca417d08f9a84de6b650bccd833c6505`、producer=`0466de6a983ab50f3445279128e5817d`、
  fakerFG=`32137f1775ffd6056b5fe6c19fe15b4d`、harness=`f641b2fb7a09aeb215e1411844a88206`。
