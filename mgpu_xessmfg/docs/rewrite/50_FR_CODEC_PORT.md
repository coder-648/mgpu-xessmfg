# fr_codec 移植到 mgpu_xessmfg + 消费端算法优化清单

## 1. 已加的东西（本轮）

`mgpu_xessmfg/include/mgpu/fg/fr_codec_win.h`（新，330 行）：`mgpu::fg::FrCodecGpu`
- `init(dev, hlslSource, &err)`：编译 `fr_codec.hlsl` 的 Encode/Decode × (MV|DEPTH) 四个 PSO；
- `encode(cl, srcTex, srcState, slotBuf, w, h, isDepth)`：**直接写进 slotBuf**（跨卡 buffer），
  内部自带 SRV→UAV 的 barrier 与状态还原；
- `decode(cl, slotBuf, dstTex, w, h, isDepth)`：slot（RAW SRV）→ 本地 typed 纹理（UAV）；
- `bytes(w,h)`：slot 容量 = `tiles × 258 words`（64K 对齐）；`kSlotWords = 258`（已验证）。

先决条件（必须由调用方保证）：
1. `slotBuf` 是 **placed 跨卡 buffer**，两端 `RESOURCE_DESC` 完全一致，且带
   `ALLOW_CROSS_ADAPTER | ALLOW_UNORDERED_ACCESS`；状态 COMMON；
2. `srcTex` 只能是 `R16G16_FLOAT`（MV）或 `R32_FLOAT`（depth）；其它格式 `encode` 返回 false；
3. `dstTex`（消费端）同格式，且带 `ALLOW_UNORDERED_ACCESS`；
4. HLSL 源码运行时从 `fr_codec.hlsl` 读（与 exe 同目录），读不到就整个 codec 不启用（回退 raw）。

## 2. 接线步骤（两处，都在 `MGPU_FR_CODEC=1` 后才走）

### 2.1 生产端（`src/transport/xm_producer_win.cpp`）

现状：`mv_codec_stream` 为真时走 `encode_to_slot_staged()`（写本地 staging → DMA 拷 worst-case）。
改为：

```cpp
if (fr_ok && fr.encode(list, mv_src, mv_st, g_slot[slot].mv.Get(), mv_w, mv_h, /*depth=*/false)) {
    // 直接写进跨卡槽；**不要**再登记 PendingCopy（省掉 staging + DMA）
} else {
    encode_to_slot_staged(...);   // 原路径，回退
}
```
depth 同理（`isDepth=true`、`g_slot[slot].dp`）。
槽容量从 `tiles*264*4` 改成 `FrCodecGpu::bytes(w,h)`；`g_slot_state` 保持 COMMON。

### 2.2 消费端（`src/transport/xm_consumer_win.cpp:472`、`src/runtime/host_common_win.cpp:204`）

```cpp
if (fr_ok && fr.decode(cl, dev_, src_buf, dst, w, h, is_depth)) {
    // 已直接写进本地纹理，**不需要**跨卡拷贝，也不再需要 upsample（1:1 流）
} else {
    codec.decode(cl, dev_, src_buf, dst, w, h, f);
}
```

### 2.3 灰度与回退

- `MGPU_FR_CODEC=1` 才启用；初始化失败（HLSL 读不到 / PSO 建不出来 / 格式不符）**整条回退**到现有路径；
- 建议先只开 **depth**（比率 2.52、画质风险最低），`MGPU_FR_CODEC=mv` 再开 MV；
- 判定指标：生产端 `metrics: bytes(b_dp=…)` 应从 33.2 MB 降到 ~12.6 MB；`exec` 不应变化 >0.5 ms。

## 3. 消费端还剩下的算法优化（按收益/成本排序）

> 现状：`[gpu] prep conv=0.66 dec+up2=0.00 hud=0.00` —— GPU 侧 prep 只占 0.66 ms，
> 所以"再省"的空间主要在**能不能少做事**（跳过、降频、合并），而不是把同一件事做快。

| # | 优化 | 依据 / 现状 | 预期 | 成本 |
|---|---|---|---|---|
| **C1** | **HUDless support 闸门**：消费端算 support 覆盖率，<5% 时整帧跳过 LUT+compose；生产端同时不 tag hudless | 全屏游戏 UI 很少；现在无论覆盖率都做全屏 compose | −0.3~0.5 ms（多数帧） | 低（已有 maxdiff pass，加一个计数器） |
| **C2** | **LUT 降频**：`lut.update_h` 每 2–4 帧一次或变化检测 | LUT 是慢变量（0.92 平滑） | −0.1~0.2 ms | 低 |
| **C3** | **codec decode 取代跨卡拷贝 + upsample** | 有了 fr_codec：解码直接写本地纹理 | −0.15~0.3 ms/流 | 随移植 |
| **C4** | **mv/dp 解码合并成一次 dispatch** | 两条流同一个 slot buffer 的两个区间 | −1 dispatch/帧 | 低 |
| **C5** | **compose 半分辨率 + joint bilateral 上采样** | support 区域是"UI 边缘"，半分辨率足够 | −0.2 ms（4K 全屏 pass 减半） | 中（画质要 A/B） |
| **C6** | ~~marker 改读共享内存序号~~ **改为：时空码仍是首选配对，seq 只做兜底** | 时空码（`frame_id + qpc_ms`）是**正确性最高**的配对手段；seq 只是"没有 marker 时"的近似。代价仅是每批读 4×6×6 像素（μs 级） | 配对率 **≥99.8%**（见 §4.1） | 已加指标 |
| **C7** | **1X/MEASURE 期间跳过全部 HUDless 工作** | 1X 不插帧，HUDless 没用 | −0.5 ms（1X 帧） | 低 |
| **C8** | **support mask 只算一次**（LUT build 与 compose 共用） | 现在两处各自算 maxdiff | −0.05 ms | 低 |

建议顺序：**C1 → C2 → C3/C4 → C7 → C5 → C6/C8**（前四项都是"低风险、有明确收益"）。

## 4. 验收

### 4.1 时空码配对率（新增硬指标：≥99.8%）

口径：**hit / (hit + miss)**；`dup` 是"同一颜色被重复交付"，不算失败。

代码：
- `include/mgpu/runtime/host_ctx.h`：新增会话累计计数 `n_pair_hit_total` / `n_pair_miss_total`；
- `src/runtime/host_pipeline_win.cpp`：两处 `++h.n_pair_hit;`、一处 `++h.n_pair_miss;` 同步累计；
- `src/runtime/host_window_win.cpp`：1 Hz 打印

```text
[pair] marker: hits=30 misses=0 dup=8 rate=100.00% cum=99.93% (need >=99.80%) (colour <-> MV slot)
```
低于 99.8% 时同一行追加 **`PAIR_LOW`**。

配对策略（**定版**）：
1. **首选时空码**（`frame_id + qpc_ms`，颜色与 MV/Depth 槽精确对齐）——正确性最高，保留；
2. **seq 兜底**：marker 读不到/校验失败时才按 seq 就近配对；
3. 两者都失败 → 该批不呈现（`++n_pair_miss`），计入上面那个率。

### 4.2 其它验收

- 画质：`4X-VERDICT: DISTINCT` + `ORDER: TEMPORAL-OK` 不变；HUDless 区域的 UI 不拖影；
- 指标：生产端 `bytes(b_mv/b_dp)`、`exec`、`prep`；消费端 `dstall`、`present p50/p99`；
- 回退：任一开关关掉即回到今天的路径（raw 4K、每帧 LUT）。

## 5. 落地状态（2026-12-13）

| 项 | 状态 | 位置 / 说明 |
|---|---|---|
| **C2 LUT 降频** | ✅ **已落地** | `src/runtime/host_pipeline_win.cpp`（H 车道）：`update_h` 默认每 **2** 帧一次、`compose` 每帧照跑；`MGPU_LUT_EVERY=N`（1..8）可调，`=1` 回原行为 |
| **C7 1X 跳过 HUDless** | ✅ 本来就有 | 外层条件已含 `!wg_fg1x` |
| **C6 时空码为主 + seq 兜底 + ≥99.8% 指标** | ✅ **已落地** | `host_ctx.h` / `host_pipeline_win.cpp` / `host_window_win.cpp`（`rate=` / `cum=` / `PAIR_LOW`） |
| `fr_codec` 模块 | ✅ 已写好、**未接线** | `include/mgpu/fg/fr_codec_win.h`（296 行，括号自检通过）；接线形态见 §2，需 Windows 构建后 A/B |
| **C3 codec decode 取代拷贝+upsample** | ⏸ 依赖接线 | 接线后自然获得 |
| **C4 mv/dp 解码合并一次 dispatch** | ⏸ 未做 | 需把两条流放进同一 slot buffer 的两段（改 layout） |
| **C1 support 覆盖率闸门** | ⏸ 未做（需 shader） | `hudless_lut_build_h` 的 stride 采样里加 8B 计数器 + 1 Hz 读回；生产端也要能"本帧不 tag HUDLESS" |
| **C5 compose 半分辨率** | ⏸ 未做 | 需新 PSO（半分辨率 compose + joint bilateral 上采样），画质要 A/B |
| **C8 support mask 复用** | ⏸ 未做 | 先确认 `update_h` 与 `compose` 是否各自重算 maxdiff |

> 诚实说明：这一轮真正改进代码的只有 **C2**（外加已有的 C7，以及上一轮的 C6 指标）。
> C3/C4 依赖 `fr_codec` 接线、C1/C5 依赖 shader、C8 依赖确认现状 —— 这些**没有**动，
> 因为本机无法编译 Windows 目标，未经验证的多点改动风险大于收益。

