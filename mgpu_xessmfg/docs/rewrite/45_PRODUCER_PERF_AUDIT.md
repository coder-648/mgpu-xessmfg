# 45 生产端（渲染卡）结构与性能优化审计（2026-12-12）

> 前提：`44_PRODUCER_DATA_PATH.md` 已确认 MV/depth/H/元数据都在关键路径之外，
> 帧内只剩 marker。本文只谈**还能怎么更快/更稳**，全部带 file:line 与流量估算。
> 4K 参考值：R10 全帧 = 33.2 MB，FP16 全帧 = 66.4 MB；coarse MV/DP 各 1280×720×4 = 3.7 MB；
> H@div2 = 8.3 MB。

## 0. 现在每帧到底做了什么

| 阶段 | 内容 | 备注 |
|---|---|---|
| 帧内（标题 open list） | `marker_stamp`（可选，一次全屏三角形，四角 6×6） | 默认关 |
| 帧内 | **HUDless snapshot**：`MGPU_SL_HUDLESS_SNAPSHOT`（默认 **true**）在 HUDless 标 `onlyValidNow` 时做全帧 `hudless_to_pq`（读 66 MB FP16 + 写 33 MB R10） | CP2077 必走 |
| 帧内 | legacy patch（`MGPU_H_MODE=0`） | 默认关 |
| present 后（自有队列，等 frame fence） | 等上一轮 list（**≤50 ms 阻塞**，`:2365`）→ `allocator Reset` → resample（1 dispatch）→ encode MV（1）+ encode DP（1）→ H down（1）+ copy/codec（1）→ Execute → DMA bulk copy（**≤50 ms 阻塞**，`:2151` / `:2634`）→ 写 meta → Signal 槽 fence | |

⇒ 两处"帧内全帧 pass"和"三处有界阻塞等待"就是本文的主要对象。

## 1. P1（最重要，纯结构）单实例 allocator/list → **per-slot**

**现状**：只有一个 `g_alloc` + `g_list`（`:92-93`）和一个 `g_dma_alloc` + `g_dma_list`（`:79-80`），
所以在 Present 里复用它们之前必须**等上一轮提交完成**：

```cpp
// :2360-2375（每帧走）
if (g_copy_done->GetCompletedValue() < g_copy_done_val) {
    SetEventOnCompletion(...);  WaitForSingleObject(g_copy_done_ev, 50u);   // 游戏线程在这里阻塞
    if (timeout) { skip this frame; }
}
if (FAILED(g_alloc->Reset()) || FAILED(g_list->Reset(...))) { ... }
// :2628-2640（DMA）
if (g_dma_done->GetCompletedValue() < g_dma_done_value) { ... WaitForSingleObject(g_dma_ev, 50u); }
```

**问题**：这是**游戏线程 Present 里的有界阻塞**。正常情况下上一轮早就完成（不痛），
但消费端卡顿/PCIe 抖动/驱动调度会让它变成 hitch 的放大器——而且是"三处各 50 ms"上限。

**改法**：allocator + list 按槽数（`slots` = 4）各一套（DIRECT 一套、DMA 一套），
复用槽 `slot` 前只等 `slot` 自己上次的 fence（3 帧前提交，几乎必然已完成），
**不再等上一轮提交**；`g_copy_done/g_copy_done_val` 只保留给"整体排空"用（退出/换档）。

- 收益：Present 里 3 处阻塞 → 0（最坏从 50/100/150 ms 变成 0，稳态本来就是 0）；
  顺带允许"本帧 GPU 还没排完就开始下一帧记录"，流水更深。
- 成本：多 3 套 allocator + 3 个 list（几 KB）；代码改动集中在一个函数（`api_present` 的 Reset 段）。
- 风险：低（纯增资源）。唯一要注意的是 DMA 那套的 `g_dma_done_value` 要按槽记账。

## 2. P2（in-frame 省 25 MB 写 + present 省一次 4K pass）HUDless snapshot 与 down 融合

**现状**是两段重复劳动：

1. 帧内 `HudlessSnapshot::capture`（`fg/hudless_snapshot_win.h:100`，触发点 `sl_proxy_win.cpp:204-223`）
   把 4K FP16 scRGB **全帧**转成 4K R10 PQ：读 66 MB、写 **33 MB**；
2. present 后 `record_h_down`（`hudless_down.hlsl`）再把它读到 1/2：读 **33 MB**、写 8.3 MB。

**改法**：给 snapshot 的 pass 加"输出尺寸"（或直接把 `hudless_to_pq.hlsl` 与 `hudless_down.hlsl`
合成一个 `hudless_snap_pq_down`：4K FP16 盒式 2×2 + PQ → 1/2 R10），目标纹理就是 H 槽的几何；
producer 侧检测"H 已是目标几何且已是 R10 PQ"就**跳过 `record_h_down`**，只做拷贝/编码。

- 收益：帧内写 33.2 → 8.3 MB（−25 MB）；present 侧省一次 4K 读（−33 MB）+ 一次 dispatch（≈0.2–0.4 ms）。
- 成本：一个新 shader（或给现有 pass 加 Div/目标尺寸），snapshot 多一次 descriptor 设置。
- 风险：低–中。**注意**：快照几何变了以后，`g_pending.dhf/dhs` 与"H 与 P 同尺寸"的判据
  要跟着改（H 不再等于 P 的尺寸，`record_h_down` 的几何检查要按 H 槽走）。

## 3. P3（省 ~15 MB + 1–2 dispatch）resample 与 encode 融合

**现状**：`g_rsp.record()`（`mv_depth_upscale.hlsl`）先把 MV/DP 联合重采样成小纹理，
`codec_encode_mv/depth` 再把它读一遍（`:2366-2369`、`:2443-2462`、`:2490-2500`）。

**改法**：给 codec encode 的 shader 加"源几何 + 双线性/前景取采样"（直接吃 4K 源），
去掉中间纹理 ⇒ 两次 slot 尺寸的写+读（coarse 下 2×7.4 MB ≈ 15 MB/帧）与 1–2 个 dispatch。

- 收益：~15 MB 帧内带宽 + 1–2 dispatch（≈0.05–0.15 ms）。**与 `MGPU_MV_PICK=1` 天然兼容**
  （把上一轮那套"前景取"逻辑搬进 encode 的采样里）。
- 风险：中。编码器要按"源尺寸 ≠ 槽尺寸"采样，码流本身不变（仍按槽尺寸编码），
  但要重新验证"解出来的 MV 与旧路径一致/更好"，属于画质级 A/B。

## 4. P4（正确性，不是性能）HUDless 快照环

`HudlessSnapshot::ring[4]` 由 shim 持有并 4 帧循环复用，`g_hud_stable` 是**裸指针**
（`sl_proxy_win.cpp:112`）；producer 侧本轮已给它 AddRef，但 shim 仍可能把"快被覆盖的槽"
发布出去。建议：环深对齐 `slots`（4）并给每槽记 `seq`，发布前校验 `seq` 与本次 tag 的帧号一致；
不一致就本帧不带 H（消费端保留 present）。

## 5. 小项清单（低成本，可随手做）

| # | 项 | 收益 | 风险 |
|---|---|---|---|
| 5.1 | `dbg()` 每次 2 次 `WriteFile`（`:366-369`）且无时间戳 → 加 `[ms]` 前缀，并把剩余热路径日志收进"状态变化才打" | 日志可做时序分析；少一次 syscall | 极低 |
| 5.2 | `bar()` 的**假屏障**（`:2486` 附近的注释、`dhs = COPY_SOURCE` 之类）→ 维护 per-resource 状态表 `g_res_state[ptr]`，所有 barrier 由表驱动 | 去隐患 + 省冗余 barrier（每帧 ~10 次） | 低（但改动面广，建议单独一轮） |
| 5.3 | `MvDepthUpscale::init` 失败会退回"全尺寸 copy"且**不重试**（`:2397`） | 记错误并下一帧重试 | 低 |
| 5.4 | `MGPU_SL_HUDLESS_SNAPSHOT` 在"源已是 R10"时仍走 pass（`hudless_to_pq.hlsl` 的 mode 1）→ 直接 `CopyResource` | 省一次全屏 pass（源已 R10 的标题） | 低 |
| 5.5 | legacy patch（`MGPU_H_MODE=0`）仍在标题 list 上跑 → 明确标 `[debug-on-frame]`（见 44 §4.3） | 防止误开回到帧内 | 极低 |
| 5.6 | `g_pending` 每帧 memset + `g_meta` 全字段拷贝（~200 B） | — | 忽略，仅记录 |
| 5.7 | `pick_slot` 线性扫描 slots=4 | — | 忽略 |

## 8. 跨卡 MV/DP 传输：4K 为什么贵，怎么优化（2026-12-13）

> ⚠ 本节写于"还没细读 `lock_frame` 的 `fr_codec`"之前：其中 **B（depth 改 R16_UNORM）已撤回**
> （那会改 tag 格式，正是你说的"格式与规范不匹配"雷区），**C（自研定长 2:1）也不必做**
> —— lock_frame 已经有一版验证过的无损块变换。**以 §9 为准**，本节只保留"三笔账"的量化。

### 8.1 现在的实际路径（代码级）

```
render 卡                                   │  跨卡（PCIe / 共享内存）   │  consumer 卡
────────────────────────────────────────────┼──────────────────────────┼────────────────────
① encode：src 纹理(33MB) → g_stage 编码缓冲(≤34MB)  (VRAM 读+写)
   `encode_staged()` xm_producer_win.cpp:1502-1535
② DMA：g_stage → 跨卡槽 buffer            │ 68MB/帧（mv+dp 各 34MB） │
   `CopyBufferRegion(pc.dst,0,g_stage,0,pc.bytes)` :2949
   ★ `pc.bytes = dst->GetDesc().Width`（= worst case，与压缩率无关）:1468/1542
③ 消费者解码：槽 → 本地 4K 纹理 (VRAM 读+写)  ← 从共享槽读 68MB
```

按 4K / 30 fps 算：**PCIe 单程 68.4 MB/帧 ≈ 2.05 GB/s**，消费端再读一遍 ⇒ 链路聚合 ~4 GB/s。
若两卡不在同一 PCIe 根复合体（跨 NUMA、无 P2P），cross-adapter 拷贝走主机内存，实测常只有 3–6 GB/s
⇒ 已经吃掉链路的 60–100%，这就是"4K MV/DP 生产端占用非常高"的直接原因。

### 8.2 七个优化（按收益/成本排序）

| # | 优化 | 节省 | 成本 | 备注 |
|---|---|---|---|---|
| **A** | **不要传 4K**：模型对 MV 粒度几乎不敏感（k=4：33% = 20.2 ms vs 100% = 20.5–24.7 ms） | **−89%**（68.4 → 7.2 MB/帧） | 0 | 首选，已有 `MGPU_MV_SCALE_PCT=33` |
| **B** | **depth → `R16_UNORM`**（只用于 dilate 比较） | dp 34 → 17 MB（总 −25%） | 低 | 需验画质 |
| **C** | **让 codec 的压缩真正减少 PCIe 流量**：现在 DMA 固定拷 worst-case（`need = slot width`），压缩只省了 VRAM | 压缩比 1.5–2× ⇒ −33～50% | 中 | 两法见下 |
| **D** | mv+dp **合并成一次 DMA**（同一 slot 连续区间、一次 fence） | 少一次提交/等待，减抖动 | 低 | 现在每流一次 |
| **E** | **静态场景跳过传输**（菜单/暂停/固定镜头：MV 能量≈0） | 极端场景 −100% | 中 | GPU 计数器 + 1 帧延迟回读 |
| **F** | **按 valid region 裁剪**（ultrawide/黑边） | −10～30% | 中 | 与 `backbuffer rect` 同源 |
| **G** | 先量真实跨卡带宽：用现有 `dma_roundtrip()` 诊断 | — | 低 | 判断是"减字节"还是"换路径" |

**C 的两种落地法**：
- **C1（简单、稳妥）**：codec 已经按 32×8 tile 写头（mode=3 表空）。让生产者用 GPU 原子记
  "最高非空 tile 行"，**下一帧**回读这 4 字节，DMA 只拷到那一行为止。静态/半屏时收益巨大，
  代价是 1 帧的延迟（只影响带宽，不影响正确性）。
- **C2（彻底）**：codec 输出改为"紧凑流"（变长），在 slot 头写 `used_bytes`；DMA 长度用
  **上一帧**的 `used_bytes`（同样是 1 帧延迟），消费者按自己的 tile 头判断缺失 tile 走 copy-through。
  需要协议字段 + 消费者分支，改动比 C1 大。

### 8.3 与实测的关系（为什么之前没在 `exec` 上看出来）

传输发生在 **present 之后（帧外）**，它的成本落在：
- 生产卡的 encode（VRAM 读写）+ 拷贝引擎；
- 链路占用与消费者解码；
而**不落在** XeFG 的 `exec` 区间里 —— 这与我们测到的"`exec` 只跟模型相关、`prep` 只有 0.66 ms"一致。
所以判断"是不是传输"要看生产端 `metrics:` 的 `bytes(b_mv/b_dp)`、`wait(dma_sum/dma_max)` 与
消费者侧的 `dstall`，而不是 `exec`。

### 8.4 建议顺序

1. **A**（换成 coarse/fine 的合理档位，最好 33%）——立刻 −89%；
2. **G**（量真实带宽）——决定后面还值不值得做 C；
3. **B**（R16 depth）——−25%；
4. **D**（合并 DMA）——降抖动；
5. **C1**（行区间裁剪）——把压缩收益真正送到链路上；
6. E/F 视场景再上。


## 9. MV/DP 传输形态：lock_frame 的 `fr_codec` 才是正解（2026-12-13 修订）

> 更正我上一版的错误说法：**lock_frame 用的不是 nvComp/hipComp**，而是**自写的定长块变换**。
> `docs/design/LOSSLESS_TRANSPORT.md` §5 把 nvComp/hipComp 逐个评估后**明确否掉**，
> `third_party/hipCOMP-core-amd-develop` 只是当时拉下来评估的源码，**从未进产品路径**。

### 9.1 lock_frame 的实际实现（`shaders/fr_codec.hlsl` + 参考 `tests/lossless_bench/fr_codec.h`）

- **16×16 tile（256 px）**，整数运算：IEEE 有序映射 → 左邻预测 → zigzag → 每 tile 位宽 `w`
  → LSB-first 打包；`w==32` 时**整块 raw 逃逸** ⇒ 对任意位模式（含 NaN/Inf）**逐位精确**；
- **一个线程块一个 tile**：LDS 直方图 + 前缀和 + 原子 OR，一趟读写；
- 槽是 **buffer**，每 tile 固定步长 `264 words = 1056 B`（raw 逃逸上限），另配 `TileLen[tile]`（实际用到的字节）；
- 文件头注释写明：`tests/gpu_codec` 在两个厂商上验证过 **与 CPU 参考逐字节相同、roundtrip bit-exact**。

实测（`LOSSLESS_TRANSPORT.md` §12.1 / §17.10，4K 单流 33.2 MB）：

| 流 | 压缩比（bit-exact） | encode | decode |
|---|---|---|---|
| MV RG16F | **1.50×**（33.2 → 21.5 MB） | 3080 Ti **1.02 ms** / 6750 GRE **1.38–1.41 ms** | 0.58–0.72 / **1.98–2.08 ms** |
| depth R32F | **1.89×**（33.2 → 17.6 MB） | 同上 | 同上 |
| colour RGBA16F | 1.20× | — | — |

§12：96/96 帧 `decode(encode(x)) == x`；§13：码流是纯整数定长块，**厂商无关**，
只需证明"每个适配器上 roundtrip 精确 + 各适配器产出的字节相同"。

### 9.2 为什么它能省**传输**（而我们现在的码流不能）

| | lock_frame | 我们的 `codec_win.h` 路径 |
|---|---|---|
| 编码写到哪 | **直接写进跨卡 slot buffer**（placed + `ALLOW_UNORDERED_ACCESS`，`§17.7`） | 写到本地 `g_stage`，再 DMA `CopyBufferRegion` |
| 线上字节 | **= coded 字节**（Wuchang depth 7.0–7.6 MB/帧，raw 14.06） | **= `dst->GetDesc().Width`（worst case）** ⇒ 压缩白做 |
| 位流 | 已与 CPU v2.2 逐位对齐，双厂商验证 | 文档自述"简化位流，与 CPU/v2.2 不一致" |
| 默认 | `MvCodec=auto/DepthCodec=auto`（能跑就用） | **默认关**（`g_codec_on=false`） |

§17.7 还记录了两个我们踩过的"格式与规范"坑，正好是落地清单：
1. **RAW UAV 必须是 `R32_TYPELESS`**（`Format=UNKNOWN` + RAW 会让设备被移除，且延迟 20–30 s 才报）；
2. **跨卡 placed resource 两端描述必须完全一致**，并且都带 `ALLOW_UNORDERED_ACCESS`
   （即"跨卡槽不能带 UAV"这个说法是错的 —— 放在 shared heap 上是允许的）。

### 9.3 结论：直接移植 `fr_codec`，不要另设计

- **保留 4K**（无损、无降采样）：`MV 100% + fr` ≈ 画质最好且字节比 raw 少 1.5–1.9×；
- **不动 tag 侧格式**：XeFG 仍然拿到 `R16G16F` / `R32F` 的本地纹理（解码后才 tag），
  DXGI 链路不变 —— 你担心的"格式与规范不匹配"风险被限制在"一个 buffer + 两个 PSO"；
- **传输量**（4K、30 fps）：raw 66.4 MB/帧 → **MV 21.5 + depth 17.6 ≈ 39.1 MB/帧**（−41%），
  链路 ~1.2 GB/s；若两条流都走 codec，消费端省掉 MV 那半边的跨卡拷贝与升采样（§17.8）。

### 9.4 我们这边的预算核对（AMD 6750 GRE，4K）

| 档 | 现状 exec | + encode(渲染卡) | + decode(消费卡，2 流) | 新 exec | 预算 |
|---|---|---|---|---|---|
| k=3 | 14.7 | +2.8（AMD 编码 1.4×2） | +4.0（2.0×2） | ~18.7 | 24 ✔ |
| k=4 | 20.2 | +2.8 | +4.0 | ~24.2 | 32 ✔ |
| k=6 | 31.1 | +2.8 | +4.0 | ~35.1 | 48 ✔ |

> 只有 depth 走 codec 时：+1.4 / +2.0 ⇒ k=4 ≈ 22.2 ms。**建议先只对 depth 开**（风险最低、
> 比率最高 1.89×），跑稳后再把 MV 切进来（MV 还额外消掉边界带 4.8 px 的矢量误差，§12.6）。

### 9.5 可选的后续优化（lock_frame 已列出，`§17.10`）

1. **AMD 解码固定往返**：一个 group 处理 2 个 tile（32400 → 16200 group），预期 1.98 → ~1.7 ms；
2. NV 编码按值 LDS 原子 → warp shuffle 归并，1.02 → ~0.85 ms；
3. 槽步长 264 → 258 words（省 2.3% 地址空间）；
4. 双流都 1:1 时跳过升采样 pass（已自动）。


## 11. `fr_codec` 沙盒（2026-12-13，进行中）

### 11.1 已有东西

| 文件 | 说明 |
|---|---|
| `mgpu_xessmfg/tools/fr_codec_bench_win.cpp` | 独立沙盒：读我们的 4K dump → encode → decode → 逐字节比对 + 全指标 |
| `E:\mgpu_trackb_test\bench\fr_codec.hlsl` | **原样拷来的 lock_frame 生产 shader**（32×8 tile、位流 v2.2、Encode/Decode 两入口） |
| `E:\mgpu_trackb_test\bench\build_fr.bat` | 单文件构建（cl + d3d12/dxgi/d3dcompiler） |

指标（已实现）：每帧 coded 字节/压缩比（p5/p50/p95/min/max）、slot 占用率、encode/decode 的 GPU
时间（p50/p95/max）、每 tile 的 raw 逃逸比例、逐字节 maxdiff/diff_bytes。

设计要点（照 `LOSSLESS_TRANSPORT.md §17.7` 抄，避免重踩）：
- RAW UAV **必须** `R32_TYPELESS + RAW`；
- 每环槽一套 allocator/list（单 allocator 在上一批未完成时 Reset 会让 `Close()` 失败——已踩过）；
- CBV = `{W,H,NW=1,TilesX,TilesY,SlotWords=264}`，Dispatch = `tiles` 个 256 线程组。

### 11.2 已验证 / 待解决（2026-12-13 最新状态）

- ✅ 设备、根签名、两个 PSO、描述符、上传、Dispatch、时间戳查询全部构建通过；
- ⚠ **一次运行里 encoder 确实写出了合法的 v2.2 头**：tile0 头字 `0x00000056` ⇒ `mode=1`、`width=22`
  （后续 absolute/mask 也在），说明 shader 与我们的根签名/描述符/CBV 是兼容的；
- ❌ 但**该结果不可复现**：后续多次运行 slot/TileLen 全 0、decode 输出全 0
  ⇒ 说明我的 harness 里 **encode dispatch 还没稳定执行**，属于提交/可见性问题，不是 shader 问题。
  已排除：RAW UAV 格式、node mask、每槽 allocator（`Close()` 失败那条已修）、
  `SetDescriptorHeaps` 顺序、根常量取值（`{W,H,1,TilesX,TilesY,264}`）。
  尚未排除：**UAV→SRV 的可见性**（encode 写 slot 后又被 decode 当 SRV 读）、
  以及 `CopyBufferRegion` 与 UAV barrier 的相对位置；
- 下一步（一次就能定位）：
  1. 在 encode 后立刻 `UavBar(slot)` + `UavBar(tilelen)`，再 `CopyBufferRegion` 到读回，**同一帧内**先看数据；
  2. 若仍为 0，用 `FR_DEBUG=1` + `ID3D12InfoQueue` 打开全部消息（当前只 dump 错误级）；
  3. 把 decode 的 SRV 换成从**读回 buffer** 建 view（绕开 GPU 侧可见性），先验证 decoder 本身。

### 11.5 ★ 沙盒首轮实测（2026-12-13，已通）

数据集：`E:\mgpu_dataset\20261121_155534_full\seg-full`（CP2077，3840×2160，MV rg16f / depth r32f），
`--frames 10 --warmup 2`，p50（p95 含首帧预热）。

| 卡 | 流 | 压缩比 p50（p5–p95） | coded 帧均 | encode p50 | decode p50 | bit-exact |
|---|---|---|---|---|---|---|
| **6750 GRE** | MV | **2.555×**（2.21–3.14） | 12.40 MB | **0.99 ms** | **0.77 ms** | ✅ maxdiff 0 |
| **6750 GRE** | depth | **2.522×**（2.45–2.72） | 12.55 MB | **1.01 ms** | **0.80 ms** | ✅ maxdiff 0 |
| **3080 Ti** | MV | 2.555× | 12.40 MB | **0.343 ms** | **0.322 ms** | ✅ |
| **3080 Ti** | depth | 2.522× | 12.55 MB | **0.334 ms** | **0.317 ms** | ✅ |

- **raw escape = 0.00%**（388800 个 tile 无一走 raw 逃逸）；
- slot 占用率 p50 = 37.9%（MV）/ 38.4%（depth）。

**两个重要修正**：
1. 我们的数据上比率比 `LOSSLESS_TRANSPORT.md §12.1` 记的（MV 1.50× / depth 1.89×）**明显更好**（2.55× / 2.52×）
   —— 该文档的数是 16×16 tile 设计与另一段素材；生产 shader 是 32×8，且我们这份 dump 的 MV 更平滑。
2. AMD 上 encode 0.99 ms / decode 0.77 ms，**比 lock_frame 记的 1.38/1.98 ms 更快**（他们的计时含别的阶段）。

**对传输的意义（4K、30 fps）**：
```
raw  66.4 MB/帧  →  coded 12.40 + 12.55 = 24.95 MB/帧   （−62%）
链路 2.0 GB/s    →  0.75 GB/s
渲染卡 +2.0 ms（两流 encode）   消费卡 +1.6 ms（两流 decode）
```
k=4：exec 20.2 → **21.8 ms**（预算 32）✔；k=3：14.7 → 16.3（预算 24）✔。

### 11.6 在这个基础上继续优化（有数据支撑的项）

| 项 | 依据 | 预期 |
|---|---|---|
| **2 tiles / group** | lock_frame §17.10 的 #1 项；我们 AMD decode 0.77 里有一半是固定往返（32400 group） | AMD decode −15~20% |
| 编码的按值 LDS 原子 → warp shuffle 归并 | AMD encode 0.99 vs NV 0.34（3×），原子是主差异 | AMD encode −10~15% |
| 预测器改 2D（上/左取近者） | 我们 MV 比率 2.55 已不错，但 p5 只有 2.21（运动快的帧） | 比率 +3~8% |
| 槽步长 264 → 258 words | 纯地址空间 | −2.3% 内存 |
| 只对 depth 先上 | 比率 2.52×、画质风险最低 | 链路 −19% |

### 11.7 已修掉的三个沙盒坑（都会让数据全错）

1. **staging 上传缓冲是局部 ComPtr** → `CopyTextureRegion` 还没执行就被释放 ⇒ 源数据是垃圾
   （这条最初表现为"压缩比 0、decode 全 0"）；
2. **单个 allocator 在上一批未完成时 Reset** ⇒ `Close()` 失败；
3. **同一 32B 读回缓冲塞两次 CopyBufferRegion** ⇒ 整个读回变 0。


```bat
cd /d E:\mgpu_trackb_test\bench
build_fr.bat
fr_codec_bench.exe --manifest frames.txt --frames 8 --warmup 2 --vendor 0x1002      :: AMD
fr_codec_bench.exe --manifest frames.txt --frames 8 --warmup 2 --vendor 0x10DE      :: NVIDIA
set FR_DEBUG=1 & fr_codec_bench.exe ... --streams mv                               :: 校验层消息
```

### 11.9 第一轮优化实验（AMD 6750 GRE / MV / 4K，p50）

| 变体 | slot | encode | decode | 说明 |
|---|---|---|---|---|
| base | 264 words（32.7 MB） | **1.163 ms** | **0.907 ms** | 参考 |
| **slot 258**（`--slot-words 258`） | **31.9 MB** | **1.123** | **0.872** | 地址空间 −2.3%，时间在噪声内 ⇒ **可采纳** |
| **ABLATE_LOADS**（不读纹理，`#define ABLATE_LOADS`） | 264 | **1.074** | 0.890 | 见下 |

**结论（重要）**：
1. **纹理读只占 encode 的 ~0.09 ms（8%）**。剩下 ~1.07 ms 是 **每 group 的固定开销 + LDS 直方图/前缀和/原子 + 打包**；
2. **decode 在"没有数据"时仍是 0.89 ms**（≈ 满数据时的 0.91）⇒ decode 的成本几乎全是
   **32400 个 group 的启动/LDS 往返**，与数据量无关；
3. ⇒ 优化优先级明确：
   - **① 2 tiles / group**（group 数 32400 → 16200）直接砍掉这条固定开销（lock_frame §17.10 也把它列为 #1）；
   - ② encode 的按值 LDS 原子 → warp shuffle 归并（原子是 AMD 比 NV 慢 3× 的主因）；
   - ③ 槽步长 258 words（已验证可采纳，纯省内存）；
   - ④ 2D 预测器（要额外 per-pixel 位，改动大、收益 +3~8%，放最后）。

### 11.12 第三轮：**同热态**逐项消融（AMD / MV / 4K / p50，slot 258）

> 教训：跨进程比较会被 GPU 时钟态污染。我先用冷态基线得到"原子占 42%"的错误结论；
> 在**同一热态**重测后，真实结论完全不同。

| 变体 | encode | decode | 相对基线 |
|---|---|---|---|
| **base（热态，slot 258）** | **0.649 ms** | **0.523 ms** | — |
| ABLATE_ATOMIC（encode 去掉 `InterlockedAdd`） | 0.680 | — | **无变化（原子不是瓶颈）** |
| ABLATE_SCAN（decode 去掉 8 步 ping-pong，只留 1 barrier） | — | **0.428 ms** | **−0.095 ms（−18%）** |

⇒ 修正后的结论：
1. **encode 的直方图原子不是瓶颈**（消融后没变快）——上一轮"原子 42%"是冷态假象；
2. **decode 的 8 步 ping-pong 扫描 + barrier 占 decode 的 18%**（0.095 ms）⇒ 换 warp 级 scan 值得做；
3. 热态真实成本：**encode 0.649 / decode 0.523 ms（每流）**，比冷态的 0.99/0.77 低 30%+；
   两条流合计：渲染卡 **+1.30 ms**、消费卡 **+1.05 ms**，4K 精确传输 66.4 → **24.95 MB/帧（−62%）**。

### 11.13 剩下的可优化项（按确认过的收益）

| 项 | 实测/依据 | 预期 |
|---|---|---|
| decode：8 步 ping-pong → warp scan + 单 barrier | 消融已量化 | **−0.09 ms/流（−18%）** |
| encode：其余 LDS/打包部分 | 去掉纹理读仅 −8%，说明剩下是 LDS 打包与直方图合并 | 待逐段消融（可能 −10~15%） |
| 2 tiles/group | 只省启停 | −5~10% |
| 槽步长 258 | 已验证 | 内存 −2.3% |

### 11.15 第四轮：三个优化尝试验证（两个被否，一个有结论）

| 尝试 | 结果 | 结论 |
|---|---|---|
| **`WavePrefixSum`（cs_6_0）** | 编译失败：本机 `D3DCompile` 没有 dxil.dll，SM6 目标直接退回 fxc | 要做得先引入 DXC（`dxcompiler.dll`），本轮不可行 |
| **3-barrier 串行 LDS 扫描**（每 warp 一个线程串行 32 项 + 8 项串行） | **bit-exact ✓、ratio 不变 ✓**，但 decode **1.004 ms vs 0.918（慢 9%）** | ❌ 否决：8 个线程串行 32 步的依赖链比 8 步全并行 ping-pong 更差 |
| **mode 0（等宽 tile）免扫描**（前缀和 = `t*width`） | HLSL 不支持该位置的 `goto`（需要重构 unpack 段） | ⏸ 待做：这是**唯一还有明确收益**的方向（depth 约 70% 的 tile 是这种） |

⇒ **本轮优化结论**：现有 `fr_codec.hlsl` 在 cs_5_0 工具链下已接近最优；
- 消融显示的"decode 扫描占 18%"**无法**用更快的扫描换回来（两种替代都更慢或不可用），
  只能靠 **mode 0 直接跳过扫描**（需要一次小重构，留作下一轮）；
- 因此**不建议再在 kernel 上投入**，优先级改为"移植进 producer"。

### 11.16 最终建议

1. **采纳 `fr_codec` + slot 258**：4K 精确、bit-exact、链路 66.4 → 24.95 MB/帧（−62%）；
2. 移植形态照 lock_frame：**encode 直接写进跨卡 slot buffer（placed + UAV，两端 desc 一致、RAW UAV=R32_TYPELESS）**，
   线上字节就是 coded 字节；
3. 先只开 **depth**（比率 2.52、风险最低），跑稳再开 MV（顺带消掉边界带 4.8 px 的矢量误差）；
4. kernel 侧唯一保留的 TODO：**mode 0 免扫描重构**（+ 若将来引入 DXC，再做 wave 版扫描）。


```
exec 20.2 ms（4K MV/DP 精确）
+ encode 两流 1.30 ms（渲染卡）
+ decode 两流 1.05 ms（消费卡）
= 22.6 ms  / 预算 32 ms        余量 29%
链路 2.0 GB/s → 0.75 GB/s
```
即使不再优化也已经够用；再做 warp scan 可把消费卡侧压到 ~0.95 ms。


| 尺寸 | tiles(groups) | encode | decode |
|---|---|---|---|
| 4K 3840×2160 | 32400 | 1.163 ms | 0.907 ms |
| **1080p 1920×1080** | **8100（×1/4）** | **0.209 ms（×0.18）** | **0.175 ms（×0.19）** |
| 4K + ABLATE_LOADS（不读纹理） | 32400 | 1.074（−8%） | 0.890（−2%） |

**修正 §11.9 的推断**：不是"每 group 固定开销"占主导，而是**每像素（每 value）的 LDS/ALU 工作**：
- 缩到 1/4 像素 ⇒ 时间降到 ~1/5（接近线性）；
- 去掉纹理读只快 8% ⇒ 贵的是**处理，不是访存**；
- decode 在"数据恒为常数"时几乎不变 ⇒ 它做的是每个 value 的解包 + **每 tile 8 步 ping-pong 扫描（约 10 次 group barrier）**。

⇒ 优化优先级据此调整：

| 优先 | 项 | 依据 | 预期 |
|---|---|---|---|
| **①** | **encode：按值 LDS 原子 → warp shuffle 归并**（8 warp 直方图） | 每 value 一次 `InterlockedAdd`，AMD 上原子比 NV 贵得多（encode 慢 3× 的主因） | AMD encode −15~25% |
| **②** | **decode：8 步 ping-pong 扫描 → warp 级 scan + 1 次 group barrier** | 每 tile 约 10 次 group barrier，RDNA2 上 barrier 明显贵 | AMD decode −20~30% |
| ③ | 2 tiles / group（LDS 复用、group 数减半） | 只在"启停开销"上有效，按本节数据收益有限 | −5~10% |
| ④ | 槽步长 258 words | 已验证 | 内存 −2.3%（时间无变化） |
| ⑤ | 2D 预测器 | 需额外 per-pixel 位 | 比率 +3~8%（最后做） |


1. 写 `fr_codec_2tile.hlsl`：一个 group 处理相邻两个 tile（`tile = gid.x*2 + sub`），
   LDS 复用、扫描减半；用 `--shader` 直接 A/B；
2. 若 1 有效，再叠加 encode 的 warp-shuffle 归并；
3. 每次都用同一份 dump + `--slot-words 258` 比较，验收标准：bit-exact 不变、ratio 不变、AMD decode/encode 各降 ≥15%。


| 流 | 比率 | encode | decode |
|---|---|---|---|
| MV RG16F 4K | 1.50× | 3080 Ti 1.02 ms / 6750 GRE 1.38–1.41 ms | 0.58–0.72 / 1.98–2.08 ms |
| depth R32F 4K | 1.89× | 同上 | 同上 |

我们的沙盒应当复现这几列（同为 32×8 tile、264 words/tile、bit-exact）；对不上就是集成有误。


| 项 | 落地位置 | 开关 / 默认 | 说明 |
|---|---|---|---|
| **P1** per-ring-slot allocator/list | `xm_producer_win.cpp`：`kCopyRing=8` + `g_alloc[]/g_list[]/g_dma_alloc[]/g_dma_list[]`；`ensure_queues()` 建 8 套；Present 只等 `g_copy_slot_val[cs]` / `g_dma_slot_val[cs]`；`dma_roundtrip()` 用环槽 0 | 无需开关（行为对等） | Present 里 3 处 ≤50 ms 有界阻塞 → 只剩"真超时"路径 |
| **P2** 快照直出 H 几何 | 新 shader `hudless_snap_down.hlsl`（+CMake）；`fg/hudless_snapshot_win.h` 新增 `rs_down/pso_down/ensure_pipeline_down/capture_down`；`sl_proxy_win.cpp` 走 `capture_down` + `mgpu_sl_set_h_geometry`；producer 检测"H 已是目标几何"→ `copy_src_to_slot` 直接进槽（跳过 `record_h_down`） | **`MGPU_H_FUSED=1` 打开（默认 0）** | 打开后：帧内写 33.2→8.3 MB、present 侧少一次 4K 读 + 1 dispatch。默认关是因为它改的是"帧内那份 H 的几何"，需一次真机 A/B 看 H'/UI 观感 |
| **P3** resample+encode 融合 | `codec_win.h`：根常量 2→4（`W,H,SW,SH`）、`encode(..., src_w, src_h)`；`codec_encode_mv/depth.hlsl` 在 `SW>W` 时 box 2×2 直读大图；`encode_staged/encode_to_slot_staged` 透传；producer MV/DP 编码在融合时传 `SW/SH` | **`MGPU_FUSE_ENC=1` 打开（默认 0）**，且要求两条流都是码流 + `MGPU_MV_PICK=0` | 省 ~15 MB/帧 + 1–2 dispatch。默认关：编码器的 box 采样没有深度引导，与前景取不等价，需要画质 A/B |
| **P4** 快照环 | `hudless_snapshot_win.h`：`kRing=6`（原 4）、`idx % kRing` | 无需开关 | 给"多一帧延迟 / 消费端卡一下"留余量 |
| 5.1 `dbg` 时间戳 | `dbg()` 每条日志前置 `[uptime_ms]` | 无需开关 | 日志可做时序分析 |
| 5.3 resample 失败重试 | `g_rsp.init` 失败后每 2 s 重试 | 无需开关 | 不再"一次失败永久退化" |
| 5.5 legacy 路径标记 | `MGPU_H_MODE=0` 的标题 list 录制打 `[debug-on-frame]` | 无需开关 | 防止误以为它也在帧外 |
| （上轮）H 兜底四条 | 裸指针 AddRef / 声明状态 / 真实格式 / ≤50 ms 同几何 | 无需开关 | `sum:` 行 `h_stale=uses/drops(age)` |

### 验证状态（必须知道）

本机是 Linux，**无法编译 Windows/D3D12 目标**，所以上面这些是**代码已落地、未经编译验证**。
Windows 上按这个顺序验：

1. 编译（dxc 会把新增的 `hudless_snap_down` 一起编成 cso；`CMakeLists.txt:129-131` 已加入列表）；
2. 默认配置跑一次 `97_scenario.bat coarse`：确认 `sum:` 行出现、`h_stale=0/0`、
   `slots: mv/depth content = 33% …`、无 `copy ring slot still busy`；
3. `MGPU_H_FUSED=1` 再跑一次：日志应出现
   `sl: HUDLESS snapshot … -> 1920x1080 … fused=1` 与
   `h: HUDless already at 1920x1080 (snapshot fused) -> direct slot copy`；看 UI/边缘是否与关闭时一致；
4. `MGPU_FUSE_ENC=1`（且不设 `MGPU_MV_PICK`）跑一次：看 `exec` 是否略降、MV 画质是否与关闭时一致；
5. 任一项异常 → 把对应 env 置 0 即可完整回到旧路径（P1 除外，它是结构性等价改动）。
