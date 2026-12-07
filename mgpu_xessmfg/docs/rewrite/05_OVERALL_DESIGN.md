# 05 整体设计（Overall Design）

> `01` 回答“链路由哪些块组成”，本文回答“它们如何一起工作”：时序、线程、预算、
> 失败域与模块归属。任何块的实现都必须与本文的时序/预算/失败域一致。

## 5.1 系统边界

```text
游戏进程（渲染卡）                      消费进程（显示卡）
fakerFG.dll（注入/记录）                mgpu_consumer.exe
  └─ xess_mfg_producer.dll（传输/限帧）    ├─ 控制核（FSM/决策/限帧参数）
        │                                  ├─ WGC 颜色 + 本地配对
        │  Local\mgpu_df_mailbox_v1        ├─ MV/depth 解码/重建 + UI patch
        │  Local\mgpu_df_sync_v1           ├─ XeFG 后端 + Present
        └──────── 共享环 + 热页 ──────────► └─ 指标/日志
```

- 只有**两个**进程：同进程第二厂商设备会死锁；拆开也让消费卡崩溃不带走游戏。
- 只有**两条**跨进程通道：共享环（MV/depth[/UI patch] + 元数据）和热页（pace/ack/指标）。
- 颜色**不跨卡**；UI/HUDless 只传支撑域 patch（16）。
- 游戏与消费者可独立启停；消费者不在时 producer 不建任何跨卡资源（安全降级）。

## 5.2 端到端时序（正常 RUN，一批 k 帧）

```text
渲染卡                                                 显示卡
──────                                                 ──────
[ECL] begin timestamp
  游戏渲染（MV/depth/HUDless）
  fakerFG 记录 + 盖 marker(seq)
  producer: 等独立拷贝队列 → CopyTextureRegion → Signal(slot)
  endw timestamp（Present 入口、任何等待前）
  producer 限帧器：now ≥ next ? 发布 : 等
  发布 frames[slot]（published/pub_seq）→ Signal
  Present 返回；present timestamp
                                                       WGC 抓颜色（异步、滞后）
                                                       解码 marker → 在环里精确配对
                                                       wait published + 拷贝到本地
                                                       重建 HUDless/UI、MV/depth 同 grid
                                                       tag 常量/资源 → SetPresentId
                                                       XeFG Present(sync=1)
                                                       读结果码 → 指标 → ack(presented_seq)
```

关键不变量（详见 `02`）：

- producer 的 `tick = k × 1/refresh_hz` 是**上限**，游戏慢时不干预；
- consumer 的 `k` 只在 MEASURE 退出时由 `w` 决定一次；
- `presented_seq` 只用于环回收，**不驱动** producer 速率；
- 换档 = 一次整体重置（清队列/锚点/批间距 + `shift_gen+1` + 强制 interp）。

## 5.3 线程模型与阻塞点

| 进程 | 线程 | 允许做的事 | 禁止 |
|---|---|---|---|
| 渲染卡 | 游戏 Present/ECL 线程 | 记录、拷贝提交、限帧等待（有界）、信号 | 建堆/放资源、读盘、DWM 查询 |
| 渲染卡 | producer 初始化线程 | `OpenExistingHeapFromFileMapping`、放槽 | 触碰游戏资源状态 |
| 显示卡 | 呈现线程 | 取 WGC、配对、重建、tag、Present、ack | 落盘、百分位报表、DWM 同步查询 |
| 显示卡 | 指标写线程 | 写 JSONL、rotate | 回写控制字段 |
| 显示卡 | 控制线程（可并入呈现） | 每 500 ms/事件推进 FSM、决策、发布 pace | 周期性重置限帧器 |

阻塞点必须有上界：producer 等待 ≤ `min(2×tick, 50 ms)`（无网格时 25 ms）；
consumer 地板等待 ≤ 0.6 vb；WGC 取帧不阻塞（池空即返回）。

## 5.4 资源与预算（目标值，按 1440p render / 4K output）

| 项 | 预算 | 说明 |
|---|---|---|
| mapping 预留 | MV+depth 16 槽 ≈ 1.06 GB（4K），1440p ≈ 472 MB | 只是虚拟预留；实际每帧流量 = 2×render×4 B |
| UI patch | < 整帧 HUDless 的 10% | 只传支撑域；空 tile 4 B |
| 跨卡带宽 | ≤ 5.5 GB/s（含 StreamPercent） | `090` 的模型只作 A/B 参考 |
| 消费卡拷贝 | `copy` p50 < 6 ms/批 | 含解码/上采样/UI |
| 消费卡 Present | p50 < 1 vb | XeFG 库内 pacer 不可控，只能压输入抖动 |
| 显存 | 消费卡 ≥ 8 GB（4K x3/x4） | 不足时降 `k_max`/关 upsample |

任何容量变化必须由 `transport/stream_plan.h` 先算；禁止在运行期“看到不够再扩”。

## 5.5 失败域与降级

| 失败 | 检测 | 降级 | 恢复 |
|---|---|---|---|
| 消费者不存在 | producer 等 `kConsumerPresentEvent` 超时 | 不建资源、直通 Present | 消费者启动后建环 |
| 菜单/加载（DLSS-G off） | `fg_enabled=0` / 停发 > 阈值 | FSM → OFF/1X（WGC 颜色直通） | 门控 on + 连续 pair |
| 配对 miss | marker 无 exact / ambiguous | 本帧 1X，不 tag；连续 miss → ARMED | 连续 verified pair ≥N → RUN |
| MV 可疑/缺失 | `MV_SUSPECT` / 语义探针 | 光流或 1X | 语义恢复 |
| MV/depth 尺寸不一致 | tag 前检查 / plan | 不 tag，1X | 重建后一致 |
| XeFG SetEnabled/Present 失败 | 结果码 | FAULT → 1X（sticky，可配置重试） | 重启或重试冷却 |
| 消费卡设备移除 | `DEVICE_REMOVED/RESET` | 立即终止本次 run（不产出垃圾数据） | 重启进程 |
| 渲染尺寸/画质变化 | `regime` 变化 | MEASURE → DECIDE → RUN | 事件驱动 |
| 布局/会话变化 | `generation`/`consumer_session` | 重建本地视图；清 ACK/水位 | 自动 |

降级只允许发生在**边界层**（10/12/17）；控制核不感知失败，只接收“是否可跑”的输入。

## 5.6 模块所有权矩阵（防遗漏）

| 源 | 行数（lock/dyn） | 归属块 | 说明 |
|---|---|---|---|
| `modules/010_platform` | 229/244 | 20 | 日志/路径/计时 |
| `modules/012_metrics` | —/727 | 19 | JSONL/窗口/事件 |
| `modules/013_render_side` | —/848 | 19 | PDH/NVML（只读） |
| `modules/020_state_overlay` | 1223/1290 | 12/14/16/21 | 全局状态/共享视图/overlay 窗口 |
| `modules/025_input_quirks` | 195/195 | 22 | 每游戏输入修正数据 |
| `modules/030_devices_capture_fg` | 607/683 | 10/14/17 | 选卡/WGC/XeFG 生命周期 |
| `modules/040_cadence` | 1857/2750 | 17/18 | cadence/MFG/FSM/决策 |
| `modules/050_shaders` | 459/475 | 22 | CSO 嵌入/PSO |
| `modules/060_frame_io` | 1876/1931 | 12/13/14 | fence/队列/流几何/码流解码 |
| `modules/070_osd` | 334/445 | 22 | OSD 叠加 |
| `modules/080_warp_upsample` | 499/595 | 15 | 联合重建/OF |
| `modules/085_ui_unblend` | 1991/1991 | 16 | mode4/mode5/occ/synth |
| `modules/090_stream_auto` | 317/317 | 22 | StreamPercent 慢控制器（A/B only） |
| `modules/100_convert_warp` | 288/289 | 14 | 颜色转换 |
| `modules/110_pair_dump` | 311/352 | 22 | 配对 dump |
| `modules/115_marker` | 676/704 | 11/12 | marker 解码/配对健康 |
| `modules/118_tag_dump` | 318/318 | 22 | tag 视觉核对 |
| `modules/120_dump_of` | 728/728 | 22 | OF dump |
| `modules/130_input_cache` | 603/604 | 12/13 | 本地输入缓存/水位 |
| `modules/140_frame` | 2526/3347 | 13–17 | 单帧主流程 |
| `modules/150_probe_mfg` | 247/247 | 22 | MFG 解锁（<6x） |
| `modules/160_main` | 1702/3646 | 17/18/21 | 参数/启动/循环/控制 |
| `producer/producer.cpp` | 5093/6607 | 12/13/18/19 | 传输/限帧/测量 |
| `faker_fg/*` | 11818/12585 | 10/11/17 | 注入/记录/XeFG |
| `ui/mgpu_ui.cpp` | 7585/7631 | 21 | 安装/配置/启动外壳 |
| `include/*`（pair/output_stats/xefg_unlock…） | — | 11/19/22 | 纯逻辑/协议 |

> 行数用于判断“这块有多少历史包袱”，不是重写工作量。归属块负责该源的行为规范。

## 5.7 兼容与版本

- 协议字段：`mgpu_shared.h` 只追加不改变既有偏移；双方 `version/flavor` 不匹配即拒绝。
  **目标状态**：当前 `DfSync.flavor` 两边写法不一致且无人校验（见 12.6），P1 必须先修。
- 新工程自有协议 `xm_protocol` 与旧 `SharedControl` 可并存（Track A/B），不混用二进制。
- XeFG / XeLL / Streamline / FFX 属外部依赖，版本固定在 `third_party/`，升级单独评估。

## 5.8 整体验收（不随块变化）

1. 画面：无黑屏/白点/重影；HUD 清晰；SDR/HDR 正确。
2. 节奏：`K_df_out_hz≈C`、`K_drop_oldest=0`、`K_reuse_hold=0`、`acc_p50≈tick`。
3. 稳定性：菜单进出无冻结；设备移除立即终止；崩溃可定位到类别。
4. 可对照：同一 schema 的 JSONL 能与 Track A 做 A/B diff。
5. 可回退：关闭新组件即回到 Track A（旧二进制），不需要重装游戏。
