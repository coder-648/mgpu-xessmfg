# 13 拷贝通道 + 无损码流（Copy & Codec）

## 13.1 职责与边界

把 MV/depth（必要时 UI patch）从渲染卡搬到显示卡：**要么**直接纹理拷贝，
**要么**编码成字节流再解码。颜色不在此块（14）。

边界：不决定传什么（12 的请求位）、不做上采样/重建（15）。

## 13.2 验证版事实：拷贝通道

- producer 的 `copy_stream()`（`producer.cpp:2766-2884`）：
  - 目标槽 = `g_cur_slot`（UI/HUDless 用 `g_cur_slot % slots`）；
  - 源尺寸大于放置容量 → 跳过并一次性日志（`:2783-2796`）；
  - 格式必须可拷贝（`copy_formats_ok`）；
  - 声明状态未知（0）→ 用 `COPY_SOURCE` 且**不**发 barrier（DLSSG 参数块 lane）；
  - COPY 队列不能 barrier：colour/UI 仅在状态已是 `COPY_SOURCE` 时执行；
  - 其余情况 `barrier(before→COPY_SOURCE)` → `CopyTextureRegion(box)` → 恢复。
- 跨卡安全：渲染卡上**不能**直接对标题资源做写/转换；必须
  “游戏队列 Signal → 独立拷贝队列 Wait → 拷贝 → Signal 槽 fence”。
- 拷贝队列：默认 DIRECT（可 barrier），DMA COPY 仅用于无需 barrier 的流。

### 13.2.6 生产侧缩放/降采样着色器

| shader | 用途 |
|---|---|
| `producer/shaders/downsample_mv.hlsl` | MV 按 `StreamPercent` 缩放（保留符号/单位） |
| `producer/shaders/downsample_depth.hlsl` | depth 缩放（R32，保持位型/方向） |
| `producer/shaders/downsample_ui.hlsl` | UI 降采样（mode 4 的 UI 流） |
| `producer/shaders/synth_ui_full.hlsl` | 渲染卡全分辨率 UI synth（v31，`kUiSourceSynth`） |

这些 pass 与 `fr_encode` 在同一个 ECL 上；目标都是共享槽的上传/缩放纹理，
不是标题资源。缩放比例变化只改内容矩形，不改槽布局。

## 13.3 验证版事实：无损码流（bitstream v2.2）

参考实现：`tests/lossless_bench/fr_codec.h`（CPU 契约）；GPU 生产：
`dynamic_frame/shaders/fr_codec.hlsl`（22 KB，生产 kernel）。

### 几何

- tile = **32×8 像素**（宽 32 = 128 B/行 = 1 cacheline）；右/下边缘裁剪。
- 每像素 `nw` 个 u32：MV RG16F = 1（2×half 打包成 u32）；depth R32 = 1；
  RGBA16F 颜色类 = 2；UI R10/RGBA8 = 1（打包后的 u32）。
- 压缩侧：每 tile 一个固定 **264 字（1056 B）槽** + `TileLen[t]` = 实际用字节
  （`fr_codec.hlsl:12-20`）。最坏 = raw escape `4 + 256×nw×4` 字节。

### 逐 tile 位流（v2.2）

```text
u32 header : bits0..5 = w (0..31/32), bits6..7 = mode
mode 0 plain      : nw absolutes，然后 cnt 个值，每个 w bit（LSB-first, pixel-major）
mode 1 exception  : nw absolutes，mask 字（ceil(cnt/32) 个 u32，字对齐），
                    然后 cnt 个值：mask=1 → 32 bit 原值；mask=0 → w bit
mode 2 raw escape : pw*ph*nw 个 u32 原样（无 absolutes）
mode 3 sparse     : 只有 4 B header；解码端填 0（UI 空 tile）
```

- `cnt = pw*ph*nw - nw`（首像素是 absolute，不参与预测）。
- 预测器：每个 lane 独立；像素 (x,y) 的参考 = 左邻（x>tx），否则上邻（y>ty），
  否则 absolute；残差 `z = zigzag(mono(px) - mono(ref))`。
- `mono()` 把 float/有符号位型映射成单调整数；全整数运算，NaN/Inf 位型不变。
- 选 mode：`wmax>=32` → raw；否则在 plain(w=wmax) 与 exception(w=0..31) 中
  按总 bit 数取最小（`fr_codec.h` 的 `plan_tile` 逐项算）。
- 写完 tile `align()` 到字节；解码按同一规则镜像。**逐位精确**。
- 交叉校验（本次）：对 80 组随机尺寸/内容（1,634 个 tile）与验证版 CPU 参考
  `tests/lossless_bench/fr_codec.h` 逐字节比较，编码结果与 `TileLen` 完全一致；
  我们的解码与参考解码结果一致。稀疏 mode 3 是 shader 侧扩展（参考 CPU 不产生），
  仅由 `allow_sparse` 显式开启。参考头只在开发期用于交叉校验，**不进入交付树**；
  交付测试用硬编码已知向量（4x2 平滑块 13 B）锁定位流。

### 实测（4K / 33 MB/流）

- encode 1.02 ms、decode 0.58–0.72 ms（RTX 3080 Ti，`fr_codec.hlsl` 头注释）。
- 固定 264 字/块 → 槽大小可预分配；解码一次线性 pass，无熵编码延迟。

## 13.4 重写现状与差距

`include/mgpu/fg/lossless_codec.h` 已按验证版 **v2.2** 重写（CPU 参考，逐字节交叉校验）。

⚠ **GPU 实现不一致**：`include/mgpu/fg/codec_win.h` 仍是早期的**简化固定 264 字**
方案（header 直接是 mode 0/1/2，CONST/DELTA16/RAW，无 width/mask/稀疏），
与 v2.2 CPU 参考**不是同一位流**。当前 depth 码流能在自己的 GPU 编/解之间跑，
但不能与 CPU 参考或验证版互读。

P2-4 必须先二选一，不能混用：

- **A（推荐）**：把 `codec_win.h` 的 HLSL 替换为 v2.2（width/mask/raw/sparse、
  `TileLen`），与 `lossless_codec.h` 逐位一致；
- **B**：保留简化 GPU 方案，同时把 CPU 参考也降为同一位流，并在文档中删除
  “与验证版 v2.2 一致”的表述（不推荐，失去与旧数据/工具的对照）。

在完成之前，**默认 `MGPU_CODEC=0`（纹理路径）**，码流只能作为实验 A/B。

## 13.5 失败模式

| 现象 | 原因 | 处置 |
|---|---|---|
| 解码花屏 | 位流 v1/v2 混用；mask 偏移错 | 版本/模式集中在 header；单测锁布局 |
| 4K 解码错位 | 按 `slot_w/h` 而非内容 `w/h` 编码 | 编码用内容矩形；槽容量只做上界 |
| UI patch 空 tile 占带宽 | 没有 mode 3 稀疏 | 支撑域空 tile 写 4 B |
| COPY 队列崩溃 | 在 COPY list 上 barrier | 只在状态已 `COPY_SOURCE` 时拷贝 |
| 颜色错 | 把 scRGB 当 PQ 传 | 格式由 14 决定；码流只搬运位型 |

## 13.6 验收

- 离线：随机/常量/平滑/稀疏四类 tile 的往返逐位精确；mode 选择与字节上界；
  `TileLen <= 264*4`；`codec_slot_bytes` 与帧编码实际占用一致。
- 真机：MV 100% 比特精确、depth 150%（历史结论）；
  `K_mv_decode_us`/`K_depth_decode_us` 与上面预算一致；`codec_on` 可 A/B。

## 13.7 当前状态

- CPU v2.2 参考 + 单测完成；**GPU `codec_win.h` 仍是简化位流，与 CPU/v2.2 不一致**。
- **P2-4 决策（2026-12-04）：选 B —— 发布版默认 `MGPU_CODEC=0`（纹理槽）**。
  理由：
  1. 位流不一致属于“画质/正确性”风险，而纹理槽只是带宽成本（4K MV+depth ≈ 66 MB/帧
     上限，16 槽是 **mapping 预留** 而非每帧流量）；
  2. GPU v2.2 需要真机逐位对齐 + CSO，属于性能优化，应在 G8 之后按 `stream_plan`
     预算做 A/B，而不是在功能接线阶段承担双重风险；
  3. `MGPU_CODEC=1` 保留为实验开关（走字节槽），默认关闭，`test_p2_pure` 锁定
     `layout.codec_depth` 为 false 时的容量。
- **已接线**：`xm_producer_win.cpp` 的 depth 编码/解码路径（实验）、`stream_plan` 的
  码流槽容量、`xm_layout` 的 codec 分支。
- **待办（P8 之后）**：GPU 位流改 v2.2（与 `lossless_codec.h` 逐位一致）+ 构建期 CSO +
  MV/UI 码流 + `MGPU_CODEC=1` 的 A/B 表。
## 13.8 定版传输形态（canonical，2026-12-11）

> 这一节是**形态定义**，不是建议。生产者 / 消费者两边都必须按这个形态实现；
> 做不到就**直接声明不支持**（见 13.8.3），**不允许**静默降级。

### 13.8.1 默认形态（唯一默认）

| 项 | 默认 | 说明 |
|---|---|---|
| 内容尺寸 | **100%**（render 分辨率，不升降采样） | `MGPU_MV_SCALE_PCT` 只在降级路径才读 |
| 载荷 | **无损码流**（32×8 tile / 264 字，`lossless_codec` 位流） | MV、depth、UI patch 三条流全部 `codec=1` |
| 队列 | **独立队列**：游戏队列 `Signal(frame_fence)` → 编/拷队列 `Wait` → `Execute` → `Signal(copy_done)` + `Signal(slot fence)` | 拷贝与编码都不在游戏的 list 上（`MGPU_RECORD_COPY=1`） |
| 元数据 | **完整**（`XmFrameShared` v4：render/output、jitter、mv_scale、near/far/vfov、view_to_clip、前后帧 clip 矩阵、相机三轴、present_id、frame_time、pub_seq） | **先写元数据、最后 Signal fence** |
| UI | **只有 patch**：P=backbuffer、H=hudless → 稀疏 R10 patch → 消费者重建 HUDless | 游戏自带的 UI 流（`MGPU_FG_STREAM_UI_COLOR`）**不使用** |

实现落点（`src/transport/xm_producer_win.cpp`）：

- `g_transport = kTransportCodec`（默认）；`g_copy_mode = 1`（默认）。
- `ensure_slots_impl()`：`codec_mv = codec_depth = codec_ui = true`；槽字节数
  `align64k(LosslessCodecGpu::bytes(w,h))`；patch 槽按 **输出尺寸** 预留。
- `api_present()`：独立队列上 encode（`LosslessCodecGpu::encode`）→
  `frames[slot] = g_meta` → `Signal(slot fence)`。
- `g_patch_pending` 决定 `kFrameHasUi`：**只有本帧真的编码了 patch 才置位**。

### 13.8.2 几何：patch 必须是输出尺寸

`ui_synth.hlsl` / `hudless_reconstruct.hlsl` 都用**绝对像素索引**（`Load(int3(id.xy,0))`），
消费者 `HudlessReconstruct::init(W,H)` 也是面板尺寸。因此：

- P（backbuffer）与 H（hudless）必须**同尺寸**，且 = 输出（面板）尺寸；
- patch 槽 / patch 码流按该尺寸预留（`g_patch_w/g_patch_h`）；
- 尺寸不一致时本帧**不做 patch**（`kFrameHasUi=0`），宁可不糊也不喂错。

### 13.8.3 不支持 = 直接告知（禁止静默降级）

`XmControl` v4 新增能力声明：`codec_required / unsupported / unsupported_reason / degraded`。

生产者侧（`declare_unsupported()`）在以下情形写 `unsupported=1` + 原因、发布 anchor
（让消费者能打开并读到原因）、**并且不再产出数据**：

| reason | 触发 |
|---|---|
| `kXmUnsupportedCodecInit` | 码流 CSO/PSO 起不来（`LosslessCodecGpu::init` 失败） |
| `kXmUnsupportedCodecSlot` | MV/depth 码流字节槽放置失败 |
| `kXmUnsupportedPatchSlot` | patch（stream UI）码流槽放置失败 |
| `kXmUnsupportedNoPatch` | 布局里没有 patch 流（`ui_slots=0`） |
| `kXmUnsupportedCodecFmt` | 源不是 32 bit/像素（宽 depth 需转换 pass） |

消费者侧 `xm::check_canonical()`（纯逻辑，离线单测 `test_xm_protocol`）要求
**MV/depth/patch 三条流都是码流**且版本匹配；不满足就打印
`[xm] UNSUPPORTED: <原因>`，`XmConsumer::unsupported()=true`，上层（`consumer_main`
的 `want_1x`、v4 host 的 `wg_fg1x`）**停在 1X**：不 tag、不插帧，也不退回纹理槽解码。

### 13.8.4 降级路径（测完再开，默认关）

- `MGPU_TRANSPORT=resample`：允许纹理槽 + `MGPU_MV_SCALE_PCT` 升降采样拷贝，
  控制块 `degraded=1`；消费者会打印 `NOTE: producer declared a DEGRADED transport`。
- `MGPU_RECORD_COPY=0/2` 在 canonical 下被**忽略**（强制 1），并打印一行。
- 游戏自带 UI 流、consumer 侧 UI 合成（mode 5）都属于"以后再设计"的场景，当前不接线。

### 13.8.5 验收

- 离线：`test_xm_protocol`（canonical 判定 5 条 + 元数据默认值）、`test_xm_session`、
  `test_stream_plan`、`mgpu_probe` 全绿（本机 56/56）。
- 真机：`xess_mfg_producer.log` 出现
  `start: TRANSPORT=canonical(codec 100% + own queue + patch)`、
  `slots: ok canonical=1 codec=1 ... patch=3840x2160(4 slots)`；
  消费端出现 `[xm] opened ...` 且**没有** `UNSUPPORTED`；
  每帧 `~33 MB MV + ~33 MB depth + patch` 走码流（不再是纹理 100 MB 级）。


