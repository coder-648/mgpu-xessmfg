# 44 生产端数据路径审计：ui-patch / mv / depth / 元数据 / mark（2026-12-12）

> 问题：UI patch 的获取/传输、消费端重建是否"正确且已经不在关键路径"？
> 生产端还有哪些事**必须**留在帧内？游戏不提供某些数据时怎么降级？

## 0. 结论先行

1. **默认配置（canonical 码流 + `MGPU_RECORD_COPY=1` + H 车道）下，MV / depth / H(patch) /
   元数据全部已经在关键路径之外**：`api_present` 里先 `game_q->Signal(frame_fence)`，
   再 `g_copyq->Wait(frame_fence)`，我们的 list 在**游戏这一帧的 GPU 工作之后**才开始跑
   （`xm_producer_win.cpp:2307-2310`）。码流模式还会**强制** `g_copy_mode = 1`
   （`:2856-2864`：`MGPU_RECORD_COPY` 被忽略）。
2. **唯一还在帧内的是 marker**（`marker_stamp` 录在标题的 open list 上，`on_record:1962-1969`，
   默认关 `MGPU_MARKER=0`）。这与"present 阶段对 out color 的 mark"目标一致：**它是唯一
   必须留在关键路径的操作**，成本是一次全屏三角形 draw（四角各 6×6、其余 discard，≈µs）。
3. 与 lock_frame 的差距不在"是否移出关键路径"，而在**三处正确性/效率细节**：
   - 兜底 HUDless 的四个问题（裸指针 / 猜状态 / 写死格式 / 200 ms 太宽）→ **本轮已修**；
   - UI 流槽的 `slot_w/h` 发布顺序 + raw 槽按渲染尺寸分配 → **本轮已修**；
   - **support 覆盖率闸门**（lock_frame 要求 >35% 不发布）→ 我们还没有，见 §4.2。

## 1. 数据清单（现状，含执行点）

| 数据 | 来源 | 记录点 | 执行点 | 帧内？ |
|---|---|---|---|---|
| MV | SL tag / NGX 参数（`MGPU_FG_STREAM_MV`） | `on_record` 只填 `g_pending`（`:1623-1700`） | `api_present` → `g_copyq`（等 frame fence）→ 可选重采样 → 码流编码 | ❌ |
| Depth | 同上 | 同上 | 同上 | ❌ |
| H（HUDless，默认 H 车道） | `MGPU_FG_STREAM_HUDLESS` | 同上（含跨车道兜底 `:1825-1882`） | present 后：`hudless_down`（降采样+PQ）→ raw R10 槽（`:2501-2526`） | ❌ |
| UI patch（旧路径，`MGPU_H_MODE=0`） | P=backbuffer + H | **标题 open list**（`record_patch_on_title_list:1554-1583`）或 present 后（`:2531-2556`） | 前者帧内 | ⚠ |
| 元数据 | `on_record` 填 `g_meta`（`:1890-1950`） | present ⑤ 先写 `frames[slot]`、再 Signal fence（`:2634-2661`） | ❌ |
| marker | 标题 backbuffer **四角 6×6**（一次全屏图形 pass，其余 discard） | `on_record`（`marker_stamp:1967`） | 帧内（**唯一**，≈µs） | ✅ |

## 2. lock_frame 的做法：为什么它能"快速算出正确的 patch"

| # | 要点 | 出处 | 我们的对应 |
|---|---|---|---|
| 1 | **锚点正确**：H 就是"被 UI 遮挡的画面"、P 是含 UI 的最终画面 ⇒ support = `\|P−H\|>ε`（或游戏 UI alpha>0），**不需要 matting/反卷积/除法** | `UI_SUPPORT_PATCH.md` §0 | 同（`hudless_compose.hlsl:20-26`，support 在消费端按 4K 算） |
| 2 | **宁多勿少**：多传的像素是合法场景，漏传才有 1px 拖影 ⇒ 阈值 8/255、可 dilate、alpha 与差分取并集 | `UI_SUPPORT_PATCH.md` §2.1 | 同（`MGPU_H_THRESH` 默认 0.02） |
| 3 | **稀疏化靠 codec 不靠 shader**：patch 分支全帧写 `PQ(H)`，codec 以 32×8 tile 为单位、全空才写 mode=3 头 ⇒ 2.2 MB（vs 全帧 H 22.7–27.6 MB） | `UI_PATCH_PERF.md` §2 | H 车道改为"降采样整帧 H + raw 槽"（8.3 MB@div2 / 2.1 MB@div4），省掉编解码两个 pass |
| 4 | 传输格式 R10 PQ；FP16 scRGB 源在 shader 里转 PQ | `UI_SUPPORT_PATCH.md` §2.3 | 同（`hudless_down.hlsl:38`，`mode` 区分 FP16/R10） |
| 5 | 消费端**不做反演**：`H' = support ? LUT(H) : present`，33³ 3D LUT 消亮度/色度接缝，3D 失败退 1D 32 档，全 GPU 无回读 | `UI_PATCH_PERF.md` §4 | 同（`hudless_lut_win.h` 的 `update_h`/`compose` + `hudless_compose.hlsl`） |
| 6 | 发布点在 **P 完整之后**（present 侧），patch 与 P 同帧 | `UI_HUDFIX_RENDER_CARD.md` §4.2 | 同（`g_copyq + Wait(frame fence)`） |

## 3. 本轮修复（都在生产端，只影响"异常路径"）

### 3.1 兜底 HUDless 的四个问题

`g_last_hudless` 是"另一条 record 车道没带 HUDless 时沿用上一次"的快照。原实现：

| 问题 | 后果 | 修复 |
|---|---|---|
| 只存**裸指针** | 游戏 `ResizeBuffers` / 换 DLSS 档销毁旧纹理 ⇒ 悬空 | `AddRef` 持有 + `api_shutdown` 里 `Release` |
| 状态写死 `COPY_SOURCE` | 与我们上次 list 做的 barrier 不符 ⇒ **假屏障**，驱动丢命令（与 §23 同类 bug） | 沿用**上次记录声明的状态**（`g_last_hudless_state`） |
| 格式写死 `R10G10B10A2_UNORM` | HUDless 是 FP16 scRGB 时颜色全错 | 取真实 `desc.Format` |
| 新鲜度 200 ms | 旧 H 配新 P ⇒ `\|P−H\|` 把运动边缘整片判成 support ⇒ 被换成上采样的旧 H（**拖影**） | 收紧到 **≤50 ms 且与 P 同几何**；否则本帧不出 H（消费端保留 present） |

新增 1 Hz 计数：`sum: … h_stale=uses/drops(age=..ms)` —— 一眼看出兜底是否在频繁触发。

### 3.2 UI 流槽的两个布局 bug

- **顺序**：`streams[Ui].slot_w/h` 原来在 `g_h_w/g_h_h` 计算**之前**发布 ⇒ 首次建布局时是 0，
  H 模式下之后再没写过。消费端 `open_slots()` 用 `place(..., slot_w, slot_h)` 放置纹理，
  `place()` 把 0 当成"渲染尺寸"（`xm_consumer_win.cpp:59-61,128-129`）⇒ 消费端按 render 尺寸
  读一张按 H 尺寸写入的纹理 ⇒ `hudless_compose` 的 uv 归一化对不上、H' 取错区域。
  **修复**：几何只算一次（`h_content_w/h`），`slot_w/h` 与 `width/height` 同源发布。
- **容量**：raw H 槽原来按 **渲染尺寸** `alloc_al(R10)` 分配，而内容是"输出尺寸 ÷ div"。
  4K + DLSS 性能档（render < output/2）时**装不下** → `CreatePlacedResource` 失败/越界。
  **修复**：`alloc_al` 支持按内容尺寸分配，UI 槽用 `h_content_w/h`。

## 4. 剩余项（需要决策，未改）

### 4.1 marker 的位置（**核对后建议保持现状，不必移到 present**）

实际情况（`xm_marker_win.cpp`，2026-12-12 已一比一移植 lock_frame 的时空码）：

- **一次全屏图形 pass**：`DrawInstanced(3,1,0,0)`，PS 用 `SV_Position` 自己画
  **四个角各一个 6×6 块**（3×3 个 2×2px 单元 = 8 数据位 + 1 参考格、XOR 0x5A、CRC-8），
  其余像素 `discard`；边距 = 帧尺寸/32（`proto/marker_snowflake.h:22-42`）；
- 内容是 `snow::code32(frame_id12, qpc_ms12)`，每角写 1 byte；
- 落点：**标题 Evaluate 的 open list 上**（`on_record:1962-1969`），barrier
  declared→`RENDER_TARGET`→declared；
- 读回：消费端 `wgc_capture_win.cpp` 从 WGC 颜色里 copy 四个 6×6 块、逐块解码、
  拼 32 位、校验 CRC-8 → (frame_id, qpc_ms) → 配对（`MGPU_MARKER=0` 时退化为"抓帧时刻 + 时间窗"）。

为什么**不必**移到 present：DLSS-G 链路里 Evaluate 已经是**帧尾**（后缓冲含 UI、下一步就是
Present），mark 会保留到呈现；只有"Evaluate 之后还写后缓冲"的标题才会把四角覆盖掉，
而那类标题本来也不适合用颜色 marker 配对（配对以 `qpc_us/qpc_ms` 为准，marker 默认关）。

⇒ 结论修正：**保持现状**。它在帧内，但成本是一次全屏三角形 draw（PS 几乎全 discard，
≈µs 级），比"present 侧再提交一次并等完成"更便宜也更安全。

### 4.2 support 覆盖率闸门（lock_frame 有，我们没有）

lock_frame 明确要求"支撑 >35% 本帧不发布 patch"（`UI_SUPPORT_PATCH.md` §5）。
我们把 support 判在消费端（4K `|P−H|`），**没有闸门** ⇒ 全屏菜单、或兜底 H 失配时，
`H'` 会整帧变成"上采样的 H"（整帧变软）。低成本方案：

1. 在 `hudless_lut_build_h.hlsl` 已有的 **stride 采样 pass** 里顺带统计 clean/总数
   （一个 8 B counter，原子加；采样率已存在）；
2. 隔 1–2 帧回读（4–8 B），算 `support = 1 − clean/total`；
3. `support > 0.35` ⇒ 本帧**不 tag HUDLESS**（XeFG 退回 backbuffer），日志一行；复用现有滞回避免抖动。

> 本轮已把"旧 H"这一路收紧到 50 ms，但那只覆盖"跨车道兜底"，不覆盖"全屏 UI"。

### 4.3 旧 patch 路径（`MGPU_H_MODE=0`）仍在帧内

它把 synth+encode 录在标题 open list 上（`:1854-1867`）。码流模式已强制 copy mode 1，
所以只有 present 侧版本会跑（`:2531`）；但 `record_patch_on_title_list` 仍存在。
**建议**：该组合（`MGPU_H_MODE=0` + `g_rec_slot_valid`）明确标为"调试用"，日志加
`[debug-on-frame]`，避免以后误开回到帧内。

## 5. 缺数据处理核对（游戏不提供时）

| 缺什么 | 现在怎么办 | 结论 |
|---|---|---|
| 完全不给 HUDless | `g_pending.dh=nullptr` ⇒ H 车道跳过；`kFrameHasUi` 不置（`:2648`）⇒ 消费端保留 present（XeFG 回退） | ✅ |
| H 只在一条车道出现 | ≤50 ms + 同几何才复用（本轮），否则本帧不出 H | ✅ 本轮收紧 |
| H 与 P 尺寸不同 | 直接禁用 patch/H（一次性日志，`:1830-1841`） | ✅ |
| 不给 UI alpha 平面 | 消费端用 `\|P−H\| > thresh` 判 support（4K 精度） | ✅ 设计如此 |
| MV 格式不认识 | `declare_unsupported(kXmUnsupportedCodecFmt)` ⇒ 不发布码流，绝不喂坏数据 | ✅ |
| depth 是宽格式（R32G8X24 等） | 同样声明不支持（`:1643-1650`） | ✅ |
| MV 与 depth 尺寸不同 | 早退 `+g_dbg_e_size`（`:1639`） | ✅ |
| 不给相机 / 矩阵 | `HAS_CAMERA` / `HAS_MATRIX` 按位；消费端退化到 jitter/mv_scale/proj 合成 | ✅ |
| `frame_qpc_ms = 0` | 回退 `GetTickCount64()`（与 WGC 同时钟域，`:1883`） | ✅ |
| `mv_scale = 0` | 回退 1.0（`:1886-1887`） | ⚠ 与"scale 是否随 tag 网格缩放"仍是开放项（`docs/findings/OPTISCALER_XEFG_MV_DEPTH_SIZING.md` §7.1） |
| 设备移除 | `print_removed_reason` + 退出 | ✅ |

## 6. 验收清单（下一轮真机）

1. `slots: mv/depth content = 33% of render (coarse, auto, 3840x2160)` 出现，且
   `sum:` 行的 `h_stale=0/0`（兜底没在乱用）；
2. `[host] H lane: 1920x1080 -> compose 3840x2160` 出现；`streams[Ui].slot_w/h == width/height`；
3. `MGPU_RECORD_COPY=2` 被忽略（日志 `canonical uses copy mode 1`）；
4. marker 打开时 `stamped` 增长、关闭时不增长；
5. 全屏菜单：确认 `H'` 是否整帧变软（明显 → 做 §4.2 闸门）。


