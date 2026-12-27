# 72 编码/传输优化交接（2026-12-23）

> 本文用于新对话接续：延迟/并行/prefetch 阶段已收尾，下一阶段专注 **fr 编解码与跨卡传输优化**（优先用独立程序/复现台快速迭代，最后统一真机测试）。

## 1. 本轮已完成的最终状态

### 1.1 架构/并行已落地
- **统一颜色机制**（默认 ON）：颜色与 MV/DP/UI 同槽/fence/发布，`MGPU_COLOUR_UNIFIED=0` 回退旧 post-present。
- **生产端三队列并行**（默认 ON，`MGPU_SPLIT_STREAMS=0` 回退）：
  - MV：`g_copyq/g_list/g_copy_done`
  - DP：`g_dp_q/g_dp_list[8]/g_dp_done`
  - colour：`g_col_q/g_col_list[8]/g_col_done`
  - 三流等 `g_frame_fence` 后并发，`g_copyq` GPU 侧 Wait DP/colour 后 publish 槽 fence；**game_q 上不插任何 Wait**。
- **消费端颜色 decode 独立队列**（默认 ON，`MGPU_SPLIT_DECODE=0` 回退）：
  - colour prepare+convert 在 `q_col`（`col_fence/col_list[4]`），MV/DP decode/prefetch 在 `q_prep`；`q_prep` Signal 前 GPU 侧 Wait `col_fence`；呈现侧仍只等 `prep_fence`。

### 1.2 埋点（当前默认开启）
- 生产端 split 1Hz：`[split] enc mv=.. dp=.. col=.. ms`（三队列各自 `GpuTimer`，写 `perf_stage`：`enc_mv_split/enc_dp_split/enc_col_split`）。
- 消费端 1Hz：`[gpu] col dec=.. ms`（`HostCtx.gt_col` on `q_col`，`perf_stage.col_dec`）；原有 `prep conv/dec+up2/hud`、`pres copy+tag/exec` 保持。
- 预取计数：`[gpu] pf call= made= hit= miss= invalid= nonew= fwait= busy=`。
- 生产端 metrics：新增 `wait(ringw_sum/ringw_max)`（split `wait_ring` CPU 等待），split 路径也累计 `cpu.sub_avg`（Execute/Signal 提交 CPU）。

### 1.3 prefetch 收尾修复（已编译部署，harness 已验证）
- `stage_capture_packet` 的 early prefetch 调到 `acquire` **之前**；
- `try_prefetch_new_publication` 与 `acquire` 对齐：要求槽 fence 已完成，默认取**最新** publication（`MGPU_STREAM_FIFO=1` 时最旧）；
- packet 模式禁用 L5“下一槽猜测”预取，避免 speculative `pf_valid` 与 acquire 冲突；
- harness fr 12s：`pf made=304 hit=303 miss=2 invalid=1 fwait=0 busy=0`，`prep conv=0.00 dec+up2=0.00` 全命中，`out=120 / rpp=1.00 / exit=0`。
- **尚未做最终版 2077 真机复测**（01:02-04 的 2077 数据来自上一版 prefetch，miss 162-231）；新对话应先用当前已部署二进制跑一轮 fr/m3 作为编码优化前基线。

### 1.4 marker 清理
- stream colour/packet 模式颜色与 MV/DP 同槽同 fence、身份走 metadata，`colour_tx_allow_marker()` 返回 false，日志 `mk_ok=0 mk_skip=0`；**marker 盖章不需要**。
- `prod_2077_stream.bat` 的 `MGPU_MARKER` 已改 `0`；`xm_record_win.cpp` 在非 marker 协议提前跳过整块。
- **不要删除** `dxgi_hook` 的 `present_marker()` 调用：stream 模式下它是 `stream_colour_present_hook`（Present 时刻捕获后缓冲 / 菜单 colour-only 发布），不是 marker 盖章。

### 1.5 当前部署与测试材料
- 最新构建部署（01:12）：`xess_mfg_producer.dll` → `bin\` 与 `2077\bin\x64\`；`mgpu_vrr_host.exe` → `bin\`。
- 脚本：`prod_2077_stream.bat`、`cons_2077_stream_fr.bat`、`_m3.bat`、`_m2.bat`；复现台 `run_stream_test_fr_bg.bat`。
- 日志：`logs/stream1_fr`（01:03 轮，prefetch 上一版）、`stream1_fr_m3`（01:02 轮）、`stream1_fr_pre_pf`（00:29 旧 pre-pf）、`smg_prod_fr/smg_post_fr`（harness 最新）、`logs/lat5/2077`（present/lim/reflex）。
- m2 不可用（ratio 0.9714、waitable max 21ms）；fr(m4)/m3 可选：fr 余量稳，m3 实际 flip 队列低约 8ms 但 Present 等待余量小。

## 2. 已知瓶颈与延迟数据（作为编码优化基线）

### 2.1 4K 2077（01:02-04，上一版 prefetch）
- 生产端 split GPU encode：
  - MV p50 **4.3–4.4ms** / p90 6.9 / max 8.5ms
  - DP p50 **3.5–3.6ms** / p90 4.0 / max 7.5ms
  - colour p50 **4.7–4.8ms** / p90 6.4–6.9 / max 9.9ms
  - 三流 GPU 总工作量均值 **≈13.5ms/帧**；并行墙钟 max 均值 5.3ms（拆队列有效，但 GPU 总占用不变）。
- 消费端：`col dec` p50 **4.7–5.2ms** / p90 6.8–7.8 / max 8.3–10.5ms；`pres_exec` p50 8.34ms / p90 11ms；`prep dec+up2` 命中后 0（旧版 miss 10–13% 时有 6–11ms 尖峰）。
- 码流：colour **23.3MB/frame**（raw 31.64MB，1.29–1.38×）；历史参考 MV ~2.55×（~12.4MB）、depth fp16 ~8.95MB；总码流粗估 **44–45MB/frame ≈1.34GB/s@30fps**。MV/DP 当前 `fr_direct` 未打 coded bytes 日志，需在 P0 补。
- 输入抖动：游戏 Present p90 38.2–38.3 / p99 43.7–44.3ms，>34ms 占 41–43%；`out=4×in` 精确成立；平均 in 29.36–29.40 → out 117.4–117.6。**主因是渲染卡 GPU 争用（encode 总工作量 13.5ms + 游戏 4K 已贴近 33.3ms 预算），不是 CPU 阻塞**（producer metrics `rec_avg≈0.14ms`、`tot_avg≈0.37ms`、skip/wait=0）。
- 延迟参考：`[lat]` fr cap36.0 / real69.0ms；m3 39.0 / 71.5ms；gen0→实际 flip 队列 fr29.89 / m3 21.78ms。

## 3. fr 编码/传输当前实现（优化入口）

### 3.1 路径事实
- `MGPU_MV_IMPL=fr_direct`、`MGPU_DP_IMPL=fr_direct`、`MGPU_COLOUR_IMPL=fr_direct`：
  - **无 staging/DMA 二次拷贝**：编码 shader 直接 UAV 写跨卡共享槽（MV/DP：`fr_encode_direct`→`FrCodecGpu::encode`；colour：`fr_encode_colour_direct`→`encode_colour_direct`，`enc_ui_opaque`/`UIFMT_R10`）。
  - 消费端 colour：`StreamColourSource::prepare` 直接 `fr_decode_colour` 到 XeFG sink，`colour.convert` 是 no-op（`direct_ready_`）。
  - MV/DP 消费端：`ring.copy_to_local`/`fr_decode_packed?`（当前 direct 走非 packed fr decode）到 local；由 prefetch 在 present 窗口完成。
- 布局：tile **32×8**，fixed-stride `kSlotWords=258 words (1032B)`，tile 数 4K=120×270=32400 groups/流；`packed wire` 只用于 staged DMA 路径，**不适合 direct 跨卡**（每 tile 对共享槽 word0 做全局 atomic）。
- 位流：fr_codec **v2.2**（无损块变换）。colour R10 逐 32-bit word 差分（含通道借位问题），压缩率仅 ~1.3×；MV/depth 行内左预测（列 0 取上方）；depth 默认 fp16 精度；encode 常量 tile 有 early exit。

### 3.2 关键文件
- Shader 源码：`tools/perf/win/fr_codec.hlsl`（`Encode/Decode/EncodePacked/DecodePacked`，`UIFMT_R10`、`DEPTH32`、`DEPTH_FP16`、`UI_ALPHA_SPARSE`、`FINAL_COMPOSE` 变体）
- CSO 构建：`tools/perf/win/build_fr_cso.bat`（fxc cs_5_0，输出到 `tools/perf/bin/shaders`；游戏/复现台用 `bin/shaders`，`MGPU_DEV_D3DCOMPILE=0` 时只读 CSO）
- Host 封装：`include/mgpu/fg/fr_codec_win.h`（`FrCodecGpu`，描述符环 kRing16、tilelen 统计、encode/decode）
- 桥接：`include/mgpu/fg/fr_codec_bridge_win.h`
- 生产端调用：`src/transport/xm_tx_codec_win.cpp`（MV/DP）、`src/transport/xm_tx_colour_win.cpp`、`src/transport/xm_present_streams_win.cpp`（split 录制）、`src/transport/xm_producer_win.cpp`
- 消费端调用：`src/runtime/host_colour_stream_win.cpp`、`src/runtime/host_pipeline_win.cpp`
- 独立工具（快速迭代）：`tools/fr_codec_bench_win.cpp`（4K dump→encode/decode→bit-exact+字节/耗时统计，`--manifest frames.txt --streams mv,depth`）、`tools/fr_codec_gpu_test_win.cpp`（直接 include 出货 `fr_codec_win.h`，`--raw ... --w 3840 --h 2160 [--mv|--depth] [--slot-words 258]`）、`tools/fr_decode_dataset_win.cpp`。

## 4. 建议的优化路线（按优先级）

### P0 补测（低风险，先做）
1. 在 split 1Hz / harness 中补 MV/DP 的 `fr_tilelen_tick` → `[fr] coded mv/depth`，确认实际 coded bytes、压缩比、各流占比。
2. 用 HLSL 现有 `ABLATE_LOADS / ABLATE_SCAN / ABLATE_ATOMICS` 变体（独立 bench 或 harness）量化 encode/decode 时间构成：纹理访存 vs 8 步 LDS scan/barrier vs shared atomic 打包。

### P1 不动 bitstream 的 shader kernel 优化（首选，收益直接）
- **encode**：
  - 8 步 Hillis-Steele LDS prefix scan（8 个 group barrier）→ warp shuffle 扫描 + warp total 合并（约 2 barrier）；
  - 每像素 `InterlockedOr(e_out[...])` 打包（最多 2 次/线程，~512 shared atomic/group）→ warp 内算位偏移、合并成 32/64-bit 字后写 LDS，目标把 shared atomic 降一个量级；
  - 合并 stage/减少 `GroupMemoryBarrierWithGroupSync` 数量。
- **decode**：
  - 32 像素行 = 一个 warp，用 shuffle/scan 在 warp 内重建行，去掉 `g_rowsum/g_rowsum2/g_col0` 的 LDS ping-pong 与 barrier；
- 目标：encode 各流 3.5–4.8ms → ~2.8–3.8ms；colour decode 4.7–5.2ms → ~3.5–4.2ms；**bitstream v2.2 保持完全一致**，先过 bit-exact 回归。

### P1.5 跨卡槽 128B 对齐（低成本 A/B）
- `kSlotWords=258` words = 1032B，不是 128B 倍数 → 相邻 tile 共享 cache line，不同 workgroup 并发写可能 false sharing/写放大。
- 改 `kSlotWords=288`（1152B，128B 对齐）或 320（256B 对齐）：tile block 内容/TileLen 不变，槽总容量 +11.6%/+24%，实际写入仍只有 `TileLen` 字节；双端更新 host 常量 + shader CB SlotWords + slot 尺寸协议。

### P2 tile / predictor（bitstream v3，压缩率+吞吐双收益）
- **tile 32×8 → 64×8（512 值，256 线程×2）**：4K group 数 32400→16200，header/TileLen/barrier 减半；行更长减少列 0 重置；worst-case `kSlotWords≈514`（再按 128B 对齐到 576 等）。
- **per-tile predictor 选择**：水平/垂直二选一（header 增 1 bit mode）或 LOCO/Paeth 可逆预测；colour 目标压缩比 **1.36×→1.7–2.0×**（23→16–19MB），MV/depth 也可能 +5–15%。
- 需同步改 CPU 参考/位流版本/双端解码器；保留 v2.2 回退或版本握手。

### P3 colour 通道去相关（高收益 R&D，bitstream v3+）
- 当前 R10G10B10A2 被当单个 32-bit word 差分，R/G/B 借位污染残差；可试可逆通道变换（如 G, R−G, B−G mod 2^10 或 YCoCg-R 10-bit）后再块编码；目标 colour **23→15–18MB**。工作量大（CPU 参考+bit-exact+双端），放在 P2 之后评估。

### P4 可选 near-lossless（非默认，需明确批准）
- 如允许 colour LSB 量化/降位深可显著降字节与耗时，但影响画质；只有用户明确接受才做实验档，默认保持全无损。

### 传输侧结论
- 当前 `fr_direct` 已无 staging/DMA、无额外 convert pass，是链路最短形式；**不建议把 packed wire 用于 direct 共享槽**（全局 atomic 代价）。
- 传输带宽优化 = 降 coded bytes（P2/P3）+ 128B/256B tile 对齐（P1.5）；不需要新增拷贝路径。

## 5. 快速迭代与验收流程

1. **独立程序/沙盒**（改 shader/码流时优先）：
   - `tools/perf/win/build_fr_cso.bat` 生成 CSO；
   - 用 `fr_codec_bench`/`fr_codec_gpu_test` 跑现有 4K dump（MV/depth；colour R10 需补/用 `--raw` 组合验证）：bit-exact、coded bytes、encode/decode GPU ms。
2. **复现台 harness**（集成验证）：
   - 复制 CSO 到 `E:\mgpu_trackb_test\bin\shaders`；重建 shim/vrrhost；跑 `run_stream_test_fr_bg.bat`；
   - 检查 `[split] enc`、`[gpu] col dec`、`[gpu] prep`、`[gpu] pf`、`out=120 / rpp=1.00 / exit=0`、无 DEVICE REMOVED。
3. **2077 真机统一验证**（编码优化稳定后）：
   - 先用当前 01:12 版跑一轮 fr/m3 作基线（确认 prefetch 收尾版 miss≈0、`prep dec+up2=0`、新 `ringw/sub` metrics）；
   - 再按改动 A/B：`[split] enc`、`[gpu] col dec`、`[gpu] pres exec`、`game present p90/p99`、ratio、`[lat]`、实际 flip 队列；保持同场景/同输入条件。

## 6. 新对话第一步建议
1. 先看本文件 + `71` §13.14–13.19；确认 01:12 构建的 prefetch 收尾版真机基线；
2. 做 P0（MV/DP coded bytes 日志 + ablation 量化）；
3. 做 P1（warp scan/打包/row decode）+ bit-exact + harness；
4. 再做 P1.5 对齐 A/B、P2 tile/predictor v3；每步保留可回退开关，最后统一真机。

## 7. 约束/坑（必须保留）
- 绝不在 `game_q` 插 Wait；join fence 只在 `g_copyq`（生产）/`q_prep`（消费）。
- color/MV/DP 的 fr descriptor ring 是进程级单例非线程安全，CPU 录制必须走 `fr_lock()`；三流×在飞 ≤4 < kRing16。
- `fr_encode`/`encode_colour_direct` 直接 UAV 写跨卡共享槽：保持槽状态 COMMON（colour/`fr_direct`）或 packed 的 COPY_SOURCE 状态约定，跨卡两端资源描述一致；不要混用 staging 假设。
- `present_marker()` 钩子必须保留（stream colour present hook）；`MGPU_MARKER=0` 仅关无用 marker 盖章。
- m2 不要作为可用配置；fr/m3 真机 A/B 时注意输入抖动归一化（`out=4×in`）。
