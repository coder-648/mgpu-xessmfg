# 01 双卡链路整体拆解（Pipeline Map）

## 1.1 硬件与进程拓扑（事实）

```text
渲染卡（NVIDIA，游戏所在）                     显示卡（AMD，接面板）
─────────────────────────────                 ─────────────────────────────
Game.exe
 ├─ dxgi.dll / nvngx_dlssg.dll = fakerFG.dll    dynamic_frame.exe / mgpu_consumer
 │    · 回答 DLSS-G、代理 swapchain、盖 marker   · WGC 抓游戏窗口（colour）
 │    · 记录 MV/depth/HUDless/UI/相机/矩阵       · 配对（marker 12-bit + ms12）
 └─ xess_mfg_producer.dll                        · MV/depth 解码/上采样
      · 共享堆 + 槽 + 跨卡 fence                 · HUDless 重建 + UI 合成
      · 每帧发布 + 唯一限帧器                     · XeSS-FG tag/present
      · GPU 时间戳（begin/endw/pres）             · 时态/决策/指标
```

- 两个进程是**必须**的：同进程内建第二厂商 D3D12 设备会死锁；拆开也让消费卡崩溃不带走游戏。
- 颜色**永远**由消费端 WGC 抓取，共享环只有 MV/depth + 元数据（`mgpu_shared.h:113-122`,
  `dynamic_frame.cpp:1-20`）。`--fg-colour shared` 是遗留 A/B：producer v31 起
  `g_want_colour_session` 恒 false、stream 0 不布局（见 14 文档）。
- 跨卡共享用 `Local\mgpu_df_mailbox_v1`（大结构）+ `Local\mgpu_df_sync_v1`（4KB 热页）。

## 1.2 端到端数据流

```text
[渲染卡]
 注入/代理 (10)
   └─ 记录与标签 (11)  MgpuFgFrame{stream[7], camera, matrices, jitter, flags}
        └─ 共享内存与槽 (12)  32 槽上限 / TransportSlots 实际 / 每槽 cross-adapter fence
             ├─ 拷贝通道 (13)  ECL+barrier → CopyTextureRegion（或无损码流编码）
             ├─ 颜色/UI 合成 (14/16)  UI 支撑域 patch 由 producer 在渲染卡算，只写支撑区
             └─ 发布          frames[slot].published/pub_seq + Signal(fwd)
                  │  共享环（只有 MV/depth[/UI patch]）
                  ▼
[显示卡]
 读取/配对 (12)   dup fence + wait published；marker(seq12|ms12|CRC8) 精确匹配
 解码/拷贝 (13)   码流解码 → 本地纹理；纹理直接 CopyResource
 颜色 (14)        WGC → scRGB FP16 / R10 PQ sink
 HUDless 重建 (16) patch.a>0.5 ? patch : present(WGC)
 MV/光流 (15)     MV 不可用时 1/8 块匹配自算
 XeFG 后端 (17)   InitFromSwapChainDesc + XeLL；tag 常量/资源；SetPresentId；Present
 控制 (18)        三态机 + k=ceil(out_min·C·w/1000) + 发布 pace
 仪表 (19)        计数器/直方图/JSONL；绝不回灌控制
```

## 1.3 块清单（每块一份文档）

| 编号 | 块 | 文档 | 主要验证版实现（行号见各文档） |
|---|---|---|---|
| 10 | 注入/代理层 | `10_SEAM.md` | `faker_fg/proxy_*.cpp`, `fg_swapchain_hooks.cpp`, `unity.cpp` |
| 11 | 记录与标签采集 | `11_RECORD.md` | `faker_fg/{provider,faker_fg,proxy_streamline}.cpp`, `mgpu_fg_api.h` |
| 12 | 共享内存与槽 | `12_SHARED.md` | `producer/producer.cpp` layout/place/publish, `include/mgpu_shared.h` |
| 13 | 拷贝通道 + 无损码流 | `13_COPY_CODEC.md` | `producer/producer.cpp copy_stream`, `shaders/fr_codec.hlsl`, `060_frame_io.inc` |
| 14 | 颜色处理链路 | `14_COLOUR.md` | `060_frame_io.inc` colour sink, `020_state_overlay.inc` |
| 15 | MV/深度 + 光流 | `15_MV_DEPTH_OF.md` | `080_warp_upsample.inc`, `030_devices_capture_fg.inc` MV verify, `120_dump_of.inc` |
| 16 | UI / HUDless | `16_UI_HUDLESS.md` | `085_ui_unblend.inc`, producer `synth_ui_dispatch`, `020_state_overlay.inc` |
| 17 | 消费端 XeFG + 呈现 | `17_CONSUMER_XEFG.md` | `faker_fg/backend_xefg.cpp`, `140_frame.inc`, `160_main.inc` presenter |
| 18 | 控制算法 | `18_CONTROL.md` | `040_cadence.inc`, `160_main.inc` 三态/决策, `producer.cpp` 限帧器 |
| 19 | 遥测与量化 | `19_METRICS.md` | `012_metrics.inc`, `013_render_side.inc`, `DfSync` 热页 |
| 20 | 构建/部署/配置/测试 | `20_BUILD_TEST.md` | `build.sh`, `deploy_game.bat`, `fakerFG*.ini`, `tests/` |
| 21 | 外壳：UI/安装/配置 | `21_SHELL_UI.md` | `ui/mgpu_ui.cpp`, `deploy_game.bat`, profiles/ini |
| 22 | 辅助/诊断/实验开关 | `22_AUX_DIAGNOSTICS.md` | `025/050/070/090/110/118/120/130/150`, `xefg_*` |

> 10–20 是数据面/控制面块；21–22 是非数据面但同样必需的块（用户入口、可观测性、
> 实验开关）。整体时序/线程/预算/失败域见 `05_OVERALL_DESIGN.md`。

> 编号不是依赖顺序，依赖见 1.5。块内再分“子块”，但**不变量是链路级**，不随子块重新解释。

## 1.4 全局不变量（摘要，详见 `02_INVARIANTS.md`）

1. 跨卡槽**不能带 UAV**；UAV 用本地纹理，再拷进槽。
2. 颜色输入只能是 **R10G10B10A2**（HDR10 PQ）或 **R16G16B16A16_FLOAT**（scRGB）。
3. **MV 与 depth 的 resourceSize 必须一致**；tag 的 `validity`/`incomingState` 必须与资源实际状态一致。
4. 本地输入纹理：`LAYOUT_UNKNOWN` + `CreationNodeMask/VisibleNodeMask = 1`。
5. 跨卡 fence：`SHARED | SHARED_CROSS_ADAPTER`；消费端按 producer pid `DuplicateHandle`。
6. 堆打开与放置**不在渲染线程做**（工作线程）。
7. 不用“整帧颜色/HUDless 跨卡”；用支撑域 patch 重建。
8. 槽容量按**容量尺寸**一次算好；UI 可用短环，HUDless/patch 不塞进小环。
9. 控制量只有三个旋钮：`k`（2..4/6）、cadence（frameRenderTime）、pace（限帧器）。
10. **k 所有权唯一**：发布版只有 `df_k_from_w` 写 k；第二控制器必须互斥/不存在（I9）。
11. 辅助/诊断只读：OSD/dump/quirks/stream_auto 不改变 tag/Present/限帧/配对（I10）。

## 1.5 依赖顺序与所有权

```text
10 注入 ──► 11 记录 ──► 12 共享/槽 ──► 13 拷贝/码流 ──► 14 颜色
                                              │
                                              ├──► 15 MV/depth + OF
                                              └──► 16 UI/HUDless
                                                        │
                                    17 消费端 XeFG/呈现 ◄┘
                                                        │
                                    18 控制 ◄───────────┘（只读 w、写 pace）
                                    19 指标 ◄── 所有块（被动 sink）
                                    20 构建/部署/测试贯穿全部
                                    21 外壳（UI/安装/启动）→ 10/20/21
                                    22 辅助/诊断（只读，默认关）→ 全部
```

所有权（单一写者）：

| 数据 | 唯一写者 | 读者 |
|---|---|---|
| `frames[].published/pub_seq/frame_id/camera` | producer | consumer |
| `pace.state/k/refresh_hz/shift_gen` | consumer | producer |
| `cap`（w 的统计） | producer | consumer |
| `presented_seq/presented_qpc` | consumer | producer |
| `df_*` 请求位（flags/kernel_depth） | consumer | producer |

## 1.6 两版的差异（决定“以谁为准”）

- 模块 diff：`dynamic_frame` 比 `lock_frame` 多 `012_metrics.inc`、`013_render_side.inc`；
  净增行数：`160_main.inc` +1,944、`producer.cpp` +1,514、`040_cadence.inc` +893、
  `140_frame.inc` +821、`mgpu_shared.h` +311；`faker_fg/` 总量 +767 行
  （backend/provider/hooks 少量增强）。
- `lock_frame` 的 040/160/producer **不含** `df_` 控制机制（grep `df_k_from_w`/`s_phase`/
  `df_present_credit_wait` 均为空），它是纯固定倍率版本。
- 因此：**块 10–17、20 以 lock_frame 的“能跑管线”为准，块 18/19 以 dynamic_frame
  的当前设计为准**；两者冲突时以不变量与真机数据裁决（见 03/04）。
