# 73 编码/传输快速迭代台（2026-12-23）

> 接 [`72_CODEC_TRANSFER_OPTIMIZATION_HANDOFF.md`](72_CODEC_TRANSFER_OPTIMIZATION_HANDOFF.md)。
> 本轮按 72 的要求，**先把独立 bench 补成 mv/depth/colour 三流都能快速迭代**，并完成 P0 补测
> （三流 coded bytes / encode+decode GPU ms / ablation / slot-words A/B）。
> 生产二进制与 CSO **本轮未重建/未部署**；下面所有改动只在 bench 与 `tools/perf/win/fr_codec.hlsl`。

## 1. 本轮改动（全部已验证 bit-exact）

### 1.1 `tools/fr_codec_bench_win.cpp`（独立 4K 沙盒，直接跑真实 dump）
- **新增 colour 流**：`--streams mv,depth,color`（或 `all`）。
  - R10G10B10A2_UNORM 纹理，shader 自动加 `UIFMT_R10=1`；读回用同一 R10 格式逐字节比对。
  - manifest 的 `color`/`colour`、`color_fmt`（数字或 `r10`）都会解析；非 24（如旧数据集
    RGBA16F=10）直接跳过并打印原因。
  - colour 不支持 `--packed`（生产也是 direct 非 packed）。
- **`--define NAME[=VAL]`**：透传 shader 宏（用于 `ABLATE_LOADS/SCAN/ATOMICS` 等实验）。
- **`--load-all`**：默认只载入 16 帧并循环计时（每次 4K 三流读取从 ~15GB 降到 ~1.6GB）；
  需要 150 帧统计分布时加 `--load-all`。
- **16B dump 头剥离**：检测 `{w,h,fmt,pitch}` 头并剥掉（之前把 16B 头当像素 0..3，虽然
  bit-exact 自洽但压缩比/像素语义偏了 4 像素）；colour 会校验头 fmt==24。
- **`tiles const(8B)` 统计**：`TileLen==8`（mode0/width0，整块常量）占比，用来判断快速路径收益。
- 新 manifest 生成器：`tools/perf/win/make_codec_manifest.py <dataset_dir> <out.txt>`
  （自动读三流 16B 头；WSL `/mnt/d/...` 自动转 `D:\...` Windows 路径）。
- **测量协议（重要）**：单次 16 帧会有 GPU 频率两态抖动（同 shader 0.321 vs 0.369ms 交替）。
  A/B 必须 **warmup≥20、frames≥100，并交替重复 2–3 轮**；本文数据全部采用该协议。

### 1.2 `tools/perf/win/fr_codec.hlsl`
- `e_out[520] → e_out[264]`、`e_px[512] → e_px[256]`（NW 恒为 1；worst case 258 words =
  `kSlotWords`）。位流/输出完全不变；实测 encode 不回归（NV mv 0.321→0.319 / AMD 0.707→0.693）。
- **尝试并回退**：encode/decode 常量 tile（mode0/width0）快速路径。原因见 §3。
- `PACKED_WIRE` / `DEPTH_FP16` / `UIFMT_R10` / `UI_ALPHA_SPARSE` / `ABLATE_*` 等变体仍然可编译。

## 2. 基线（4K，`--streams all --depth-fp16`，warmup 20 / frames 120）

### 2.1 数据集对比（NVIDIA RTX 3080 Ti，coded bytes / 压缩比）
| 数据集（150/90/32 帧） | MV coded p50 | MV 比 | DP(fp16) coded p50 | DP 比 | colour coded p50 | colour 比 |
|---|---|---|---|---|---|---|
| `D:\mgpu_dataset\20261219_r10_v18_raw`（2077，R10） | 5.86 MB | 5.40× | 8.32 MB | 3.80× | 26.36 MB | 1.20× |
| `E:\mgpu_dataset\pbz_slraw_20261221_052643`（PBZ） | 13.76 MB | 2.30× | 11.18 MB | 2.83× | 26.50 MB | 1.19× |
| `E:\mgpu_dataset\20261121_155534_full\seg-full`（旧 2077，colour 为 RGBA16F） | 11.75 MB | 2.69× | 8.39 MB | 3.77× | — | — |

- v18 MV p95 coded 19.78 MB（min ratio 1.60）——MV 存在高运动/切镜帧，取均值要留意分布。
- 三流都在 0 逃逸、bit-exact；`const(8B)` 占比：v18 mv 0.1% / dp 0.2% / colour 0.0%，
  PBZ 0.7/0.8/0.0，旧 2077 1.8/1.1%。**真实 dump 上并不存在 hlsl 注释里说的“fp16 depth 70% 常量 tile”**。
- colour coded 26.3–26.5MB ≈ 83% 槽占用（比 72 里真机的 23.3MB 略高，属数据集差异）。

### 2.2 GPU 时间（warmup 20 / frames 120，p50 ms）
| 卡 | MV enc/dec | DP(fp16) enc/dec | colour enc/dec |
|---|---|---|---|
| RTX 3080 Ti | 0.321 / 0.288 | 0.315 / 0.286 | 0.325 / 0.290 |
| RX 6750 GRE | 0.707 / 0.545 | 0.689 / 0.540 | 0.730 / 0.555 |

（AMD 单发偶发 max 2.6–3.5ms 尖峰，p50/p95 稳定；NV 用长跑后无尖峰。）

### 2.3 P0 ablation（NVIDIA，MV，warmup 20 / frames 120，`--no-verify`）
| 变体 | encode p50 | 相对 base |
|---|---|---|
| base | 0.321 ms | — |
| `ABLATE_SCAN=1`（去 8-step LDS scan） | 0.276 ms | −14% |
| `ABLATE_ATOMICS=1`（去每值 LDS atomic 打包） | 0.309 ms | −4% |
| `ABLATE_LOADS=1`（不读纹理；残差全 0 → 走 mode0/width0 提前返回） | 0.198 ms | −38% |

**解读**：`ABLATE_LOADS` 同时去掉了 load + mask + scan + atomic + 全字 flush，只剩
“清 LDS + 直方图 + 合并 + 单线程 mode 选择 + 常量 tile 输出”，仍要 **0.198ms**。
即每 tile 固定开销（barrier/LDS/组调度）≈ **62%**，真正可变部分 ≈ 0.12ms：
scan ≈ 0.045ms、atomic ≈ 0.012ms、纹理 load + mask + flush ≈ 0.06ms。
AMD 短跑 ablation 受频率影响大（p50 差异 <0.05ms），趋势一致但需更长跑确认。

### 2.4 tick 对齐 A/B（`--slot-words 258/288/320`）
- 同一次运行内 NV 的 258/288/320 无差异；跨运行的“0.29 vs 0.33ms”差异来自 GPU 频率两态，
  **不能归因于 128B 对齐**。要在真机/长跑下重测才能定论（当前先不改 `kSlotWords`）。

## 3. 失败实验记录（已回退，避免重复踩）
- **encode 常量 tile 快速路径**（在 atomic barrier 后读 `e_hist[*33]` 判全部残差 0，写
  `e_meta[1]` 再 barrier 后提前返回）：实测 **encode 变慢 ~7%**（NV mv 0.321→0.343）。
  原因：(a) 为了保持 group sync 在统一控制流，必须多插 1 个 barrier（对所有 tile 生效）；
  (b) 真实数据常量 tile <2%，收益几乎为 0。
- **decode 常量 tile 快速路径**（mode0/width0 直接广播 absolute 写像素）：同样因常量 tile
  太少（<2%）无可测收益，回退以保持解码路径单一。
- 结论：**不要为稀疏特例加 barrier/分支；先减每 tile 固定开销或减 tile 数**。

## 4. 下一步建议（按性价比）
1. **P2 原型（tile 64×8）先在 bench 做**：给 shader 加 `FR_TILE_W/FR_TILE_H` 宏 +
   256 线程每线程 2 值，`--slot-words 576`（1152×2=2304B，256B 对齐），group 数 32400→16200，
   固定开销近似减半；同时看 coded bytes（行更长→列 0 重置更少）。若 NV/AMD 都有 >15% 收益，
   再改 `lossless_codec.h` CPU 参考 + `stream_plan` 槽字 + 双端部署（v3 版本握手/回退）。
2. **decode 侧拆解**：给 decode 加 `ABLATE_DEC_UNPACK/ROWSCAN/COL0` 变体（或直接写一个
   行内 warp/LDS 优化对比），当前 decode 与 encode 同量级，收益可能更大。
3. **encode 固定开销**：在不动 bitstream 的前提下，尝试减少 barrier 合并（hist merge 与
   meta 选择合并到 warp 0）、降低 `e_out`/`e_hist` 清零量、评估 128 线程/组。
4. 改动稳定后再统一重建 CSO（`tools/perf/win/build_fr_cso.bat`）→ 复现台 harness → 2077
   真机 A/B（按 72 §5 流程）。

## 5. 复现命令（WSL 直接调 Windows GPU）
```bash
# 1) 生成 manifest（数据集目录可为 /mnt/d/... 或 D:\...）
python3 tools/perf/win/make_codec_manifest.py /mnt/d/mgpu_dataset/20261219_r10_v18_raw \
    /mnt/e/mgpu_trackb_test/bench/frames_r10v18.txt

# 2) 编译 bench（源码同步到 E:\mgpu_trackb_test\bench / src 后编译）
cd /mnt/e/mgpu_trackb_test/bench
cmd.exe /c "call ..\env_setup.bat >nul && cl /nologo /O2 /std:c++17 /EHsc /utf-8 /MD \
    fr_codec_bench_win.cpp /Fe:fr_codec_bench.exe d3d12.lib dxgi.lib d3dcompiler.lib"

# 3) 三流基线（colour 用 R10 数据集；depth-fp16 对齐生产）
cmd.exe /c "fr_codec_bench.exe --manifest frames_r10v18.txt --frames 120 --warmup 20 \
    --vendor 0x10DE --streams all --depth-fp16 --shader fr_codec.hlsl"
# AMD 用 --vendor 0x1002；快验证 bit-exact 用 --frames 8 --warmup 2（默认带 verify）

# 4) ablation（encode；--no-verify 因码流在 ablation 下无效）
cmd.exe /c "fr_codec_bench.exe --manifest frames_r10v18.txt --frames 120 --warmup 20 \
    --vendor 0x10DE --streams all --depth-fp16 --no-verify --shader fr_codec_base.hlsl \
    --define ABLATE_SCAN=1"
# 5) 槽对齐 / 其他宏
... --slot-words 288      /  --define SOME_FLAG=1
```
- `fr_codec_base.hlsl` = 本轮改动前的 shader（在 `E:\mgpu_trackb_test\bench\fr_codec_base.hlsl`），
  用于 A/B；正式 shader 为 `fr_codec.hlsl`。
- bench 结果日志暂存 `E:\mgpu_trackb_test\bench\{base,abl,sw,ab}_*.log`。

## 6. 续作（同日）：位宽扫描解析化 —— 位流不变、encode/decode 双降

### 6.1 改动（`tools/perf/win/fr_codec.hlsl`）
NW==1（MV/depth/colour 全部产物）时每线程正好 1 个值（cnt≤255），field 位偏移不需要
block prefix scan，可直接解析计算：

- **decode phase 1**：`mode 0 -> bitpos = valBase + t*width`；`mode 1 -> bitpos = valBase + t*width + popcount(g_mask[0..t))*(32-width)`。
  去掉 8 步 LDS Hillis-Steele + 初始化 barrier（9 barrier）+ g_scan/g_scan2 往返；只对 `t<cnt`
  计算，mask 前缀用固定 8 字 `[unroll]`（`g_mask[wi0] & ((2u<<((t-1)&31))-1u)`）。`NW>1` 保留原 scan 路径。
- **decode phase 2**：① 把行扫描第一步（off=1）折进 init 写入（6→5 barrier）；② 列 0 链改为
  每线程从 `g_z` 最多 7 次 LDS 累加（去掉 thread0 串行链 + 1 barrier + `g_col0` LDS 往返）。
  decode barrier 总数 **18 → 7**。
- **encode**：同样用解析 bitpos 替换 8 步 scan + 初始化 barrier；`maskWords<=8` 固定 8 字展开，
  只让打包线程(t<cnt)算 bitpos、只让 t==0 算总位数（`TileLen`）。删除不再使用的
  `e_scan[256]/e_scan2[256]` LDS 数组。encode barrier 总数 **15 → 6**。`ABLATE_SCAN` 仍保留
  （跳过解析偏移，全部值落 base）。
- 位流/字节/`TileLen` 完全不变（coded bytes p50 与改前逐项一致）。

### 6.2 实测（v18_raw 4K，warmup 20 / frames 120，p50 ms）
| 卡 / 流 | decode 改前 | decode 改后 | 变化 | encode 改前 | encode 改后 | 变化 |
|---|---|---|---|---|---|---|
| NV mv | 0.288 | **0.230** | −20% | 0.319 | **0.306** | −4% |
| NV depth(fp16) | 0.286 | **0.229** | −20% | 0.314 | **0.297** | −5% |
| NV colour | 0.290 | **0.230** | −21% | 0.325 | **0.303** | −7% |
| AMD mv | 0.545 | **0.449** | −18% | 0.694 | 0.703 | +1% |
| AMD depth(fp16) | 0.549 | **0.449** | −18% | 0.678 | 0.684 | +1% |
| AMD colour | 0.564 | **0.465** | −18% | 0.710 | 0.705 | −1% |

- 生产分布是 N 卡渲染(encode) + A 卡消费(decode) 时：encode NV −4~−7%，decode AMD −18%，
  两个热点同时受益；AMD encode +1% 属 p50 抖动/非热点（保留观察）。
- 解码中间结果（仅 phase 1 解析化后）：NV 0.288→0.243（−16%），AMD 0.545→0.498（−9%）；
  phase 2 两处改动把 AMD 再降到 0.449、NV 到 0.230。
- bit-exact 复验：v18_raw（NV+AMD，mv/depth-fp16/colour）、PBZ（AMD 三流）全部 `diff_bytes=0`。
- 已知非本轮问题：`--packed` 在 bench 的 verify 本来就 MISMATCH（改前 base 4.4MB 不一致）；
  packed wire 生产已不使用（72 §3.2），本轮未处理。
- **复现台 harness 集成验证（新 CSO）**：`build_fr_cso.bat` 重编全部 CSO（旧 CSO 备份在
  `E:\mgpu_trackb_test\bin\shaders_old_20261223`）→ `run_stream_test_fr_bg.bat`：
  `[split] enc mv=0.95–1.02 dp=0.77–0.79 col=0.26 ms`、`[gpu] col dec=1.75–1.83 ms`、
  `pf call/made/hit/miss=330/328/3 invalid=2 fwait=0 busy=0`、`prep conv=0.00 dec+up2=0.00`、
  `out_meas=120.0 rpp=1.00 exit=0`，无 DEVICE REMOVED；日志 `logs/smg_prod_fr` / `logs/smg_post_fr`（01:39）。

### 6.3 下一步
- P2 tile 64×8 原型（现在 barrier/DPS 已降，固定开销仍占 encode 约一半；先 bench `--slot-words 576`）。
- decode 仍可试：行扫描再折一步（off=1,2 合并，5→4 barrier）或用 `g_z` 直接分块；
  decode 现在 0.23ms(NV)/0.45ms(AMD)，已低于 encode。
- 以上改动稳定后可重建 CSO → 复现台 harness → 2077 真机 A/B（生产二进制本轮仍未部署）。

## 7. 端到端埋点（编码 → 传输 → 解码）与复现台实测（2026-12-23 续）

目标：逐帧把三流编码 / 跨进程发布→取帧 / 解码/join 的耗时与字节对齐，全部走复现台日志可观测，
默认开销只在 1Hz 聚合段（无额外 GPU pass/无 per-frame readback）。

### 7.1 埋点改动
- **`include/mgpu/runtime/gpu_timer.h`**：新增逐帧关联键 `keys[kRing]`、`resolve(cl, key)`、
  `collect_ex(ms,n,key,raw_ts)`（保留原 `collect()` 兼容）；raw_ts 用于同卡跨队列对账。
- **生产端 `src/transport/xm_present_streams_win.cpp`（split 三队列）**：
  - 三流 GpuTimer 统一用 `key = slot<<32 | 槽 fence 值(published)` resolve（consumer 可从
    `XmFrameShared` 的 slot+published 对上同一帧）。
  - 1Hz `[split]` 行追加：`wall=.. sum=..`（同设备绝对 GPU 时间戳 `max(end)-min(begin)` 与三流
    时长之和；wall≈sum=GPU 串行/间隔，wall<sum=并行重叠）与
    `bytes(mv=.. dp=.. col=.. MB)`。
  - **补齐 split 路径的 coded bytes**：原先 `fr_tilelen_tick` 只在非 split 路径调用，split 下
    MV/DP 字节恒为 0；现在 mv/dp 也在各自队列尾做 1Hz TileLen 采样，colour 已有。
  - `perf_stage.csv` 新增 `P/enc_wall`、`P/enc_sum`。
- **消费端 `src/runtime/host_pipeline_win.cpp`**：
  - `gt_col`/`gt_prep` 用 `batch_key = h.mv_seq`（publication frame_key）resolve；
  - 1Hz 新增 `[gpu] join col_tail=.. col_skew=.. ms key=..`：
    `col_tail = col_end - prep_end`（同卡跨队列 GPU 时间戳；>0 表示颜色 decode 晚于 prep，
    `q_prep` 的 `Wait(col_fence)` 会多等这一截；<0 表示颜色被 prep 隐藏）；
    `col_skew = col_begin - prep_begin`（提交/排队的起点差）。
  - `perf_stage.csv` 新增 `C/col_tail`、`C/col_skew`。
- **消费端 `src/runtime/host_colour_stream_win.cpp`（跨进程 age）**：
  - `[colour] stream(C)` 追加 `pub_age_ms` / `pub_age_max`：consumer acquire 的 QPC −
    producer 写 meta 的 `XmFrameShared.qpc_us`（同一 QPC 时钟，精确到 µs）；`perf_stage` 新增
    `C/pub_age`。
- **`include/mgpu/fg/fr_codec_bridge_win.h`**：新增 `fr_coded_bytes_colour()`（取 stream index 2 的
  coded bytes，供 split 1Hz 行显示）。
- 说明：`fr_direct` 下“编码计算”和“跨卡写共享槽”同一 shader pass，这组埋点只能量到
  “编码+写槽”整体与发布→取帧 age；要单独拆传输成本仍用 bench 本地槽 vs 跨卡槽 A/B（Phase C）。

### 7.2 复现台实测（`run_stream_test_fr_bg.bat`，新 producer DLL + 新 vrr_host，12s）
样本：01:53/01:57 轮，`logs/smg_prod_fr`、`logs/smg_post_fr`。
- **生产端 `[split]`（4K，harness 数据）**：
  - `enc mv=0.97–1.03 dp=0.79–0.81 col=0.27 ms`；`sum=2.04–2.09`；`wall=2.33–2.39 ms`
    ⇒ **harness 下三流基本串行/有 ~0.3ms 间隔，wall≈sum（并行度≈1）**；偶发 mv 2.6–3.0ms（GPU 争用/频率）。
  - `bytes mv=10.66 MB (2.97×) dp=8.54 MB (3.71×) col=0.25 MB`（harness 颜色近似静态；真机 23MB 量级）。
  - `perf_stage`: `P/enc_mv_split≈979us, enc_dp_split≈804us, enc_col_split≈277us, enc_wall≈2382us, enc_sum≈2240us`。
- **消费端**：
  - `col dec=1.9–2.9 ms`（个别轮 4.8–5.0ms）；`prep conv/dec+up2/hud≈0.0`（prefetch 命中）；
  - `join col_tail≈-1.3 ms`（颜色在 prep list 结束前就已完成 → 当前 harness 不卡 prep_fence）；
    `col_skew≈-3～-4 ms`（`q_col` 比 `q_prep` 提交早/队列起点早 ~3–4ms）；
  - `pub_age_ms≈7.7 ms`（个别轮 4.0 / 12.9–14.9ms，轮间 GPU/CPU 负载差异明显）；
  - `out_meas=119.9–120.1 rpp=1.00 exit=0`，无 DEVICE REMOVED；`pf hit=330 miss=4 invalid=3 fwait=0`。
- 时间戳校验：三队列 timestamp 频率均 1e9、绝对 epoch 对齐（raw 为 ns 级），wall 物理自洽
  （`wall>=max(单流)`；跨时钟域会打印一次 `split gpu ts not comparable` 并回退 `wall=-1`）。
- 部署记录：`bin\xess_mfg_producer.dll`、`bin\mgpu_vrr_host.exe` 已更新；**CP2077 目录的
  `bin\x64\xess_mfg_producer.dll` 也已更新为带埋点版本**（旧版备份 `.bak_inst_20261223`）。
- 下一步：用这套字段在 2077 真机跑 fr/m3，重点看 `wall vs sum`（GPU 串行/争用）、
  `col_tail` 是否转正（颜色成为 prep_fence 关键路径）、`pub_age` 与 `[lat]` 的差额。

## 8. 2077 真机测试准备（E:\mgpu_trackb_test，2026-12-23）

### 8.1 已完成的部署
- 新 `xess_mfg_producer.dll`（含 §7 埋点）：`build\Release` → `bin\` 与 CP2077 `bin\x64\`
  （游戏目录旧版备份 `xess_mfg_producer.dll.bak_inst_20261223`）。
- 新 `mgpu_vrr_host.exe` → `bin\`。
- 新 `fr_*.cso`（§6 优化）：`bin\shaders`（01:38 重建）→ CP2077 `bin\x64\shaders\` 与
  `bench\shaders\`（旧 CSO 备份 `bin\shaders_old_20261223`、`bench\shaders_old_20261223`）。
  - 注：此前 harness 的 producer 实际用的是 `bench\shaders`（旧 9528B CSO，exe_dir=bench），
    更新后复跑确认加载新 CSO（fr_encode=23460 / fr_decode=11236 bytes），
    `[split] enc mv=0.95 dp=0.77 col=0.28 wall=2.29 sum=1.99`，`out=120 rpp=1.00`。
- CP2077 `bin\x64\fr_codec.cfg` 由 `d` 改回 `1`（MV+DP 都启用 FR；旧内容备份
  `logs\inst2077_deploy_backup\fr_codec.cfg`）。
- preflight（Windows Python）已校验：producer DLL / vrr_host / 19 个 fr_*.cso 全部
  `OK`，game exe / dxgi / fakerFG / nvngx_dlssg / fr_codec.cfg 正常。

### 8.2 新脚本（全部在 `E:\mgpu_trackb_test\`）
- `run_2077_inst_fr.bat` / `run_2077_inst_m3.bat`：一键测试入口
  （fr → `MGPU_OWN_MAXLAT=4`；m3 → `3`；其余 env 与 `cons_2077_stream_fr(_m3).bat` 一致）。
- `run_2077_inst.bat [fr|m3] [seconds]`：主流程 = preflight → 启动游戏 →
  暂停等你载入存档/进重场景 → 跑 consumer（默认 60s）→ 生成 `summary.txt`。
- `prod_2077_inst.bat` / `cons_2077_inst.bat`：包装 `prod_2077_stream.bat` / `cons_2077.bat`，
  日志分别进 `logs\inst2077_<tag>\prod` 与 `logs\inst2077_<tag>\cons`。
- `deploy_2077_inst.bat`：重新拷贝 build 产物（DLL/exe/CSO）到 bin 与游戏目录并做备份、
  写 `fr_codec.cfg=1`；preflight FAIL 时运行。
- `inst_2077_report.py`（仓库同源 `tools/perf/win/inst_2077_report.py`）：
  `preflight <run_dir>`（md5 对比）与 `summary <run_dir>`（解析
  `[split]` wall/sum/bytes、`[gpu] join col_tail/col_skew`、`pub_age`、col dec/prep/pf/[lat]/host、
  `exit`/DEVICE REMOVED、perf_stage 最新值）。
- `inst2077_README.txt`：一页操作说明。

### 8.3 执行步骤（用户）
1. 关闭正在运行的 Cyberpunk2077。
2. 双击 `run_2077_inst_fr.bat`：自动 preflight 并启动游戏；
   进游戏读档到重场景、4K DLAA + DLSS Frame Generation ON、停留 ~10s；
   回到控制台按任意键，自动跑 consumer 60s 并打印/写 `logs\inst2077_fr\summary.txt`。
3. 关闭游戏；双击 `run_2077_inst_m3.bat` 用同样场景/条件跑第二轮（m3）。
4. 把 `logs\inst2077_fr\summary.txt` 与 `logs\inst2077_m3\summary.txt`（或整个目录）发回分析。
   - 每次运行若目录已存在会自动改名 `inst2077_<tag>_old_<时间戳>` 不覆盖。

### 8.4 首轮关注指标
- producer：`enc mv/dp/col`、`wall` vs `sum`（并行度=wall/sum；wall<sum 说明重叠）、
  `bytes mv/dp/col MB`（真机期望 mv~12? dp~8.95 colour~23MB）、coded 日志；
- consumer：`col dec`、`prep conv/dec+up2/hud`、`join col_tail`（>0 = 颜色卡 prep_fence）、
  `col_skew`、`pub_age`（发布→取帧）、`pf hit/miss`、`[lat]`、`out_meas/rpp`、`exit=0`、
  `DEVICE_REMOVED_lines=0`。

### 8.5 首次真机启动失败复盘（已修复）
- 现象：`run_2077_inst_fr.bat` 在 preflight 后游戏没有启动，`logs\inst2077_fr\prod` 为空；
  Windows 事件日志无应用崩溃、无 `Cyberpunk2077.exe` 进程。
- 根因：旧 `prod_2077_stream.bat` 是 **UTF-8 中文注释 + LF-only**，且首行 `chcp 65001`；
  cmd 在 65001 下按 LF 读多字节注释会错位拆行（实测报 `'ENT'/'defined'/'MV' 不是内部或外部命令`），
  脚本在写 `env_prod_2077_stream.txt` / `start` 之前就挂了。
- 修复：
  1) `prod_2077_stream.bat` 转为 CRLF（备份 `prod_2077_stream.bat.bak_inst_20261223`）；
  2) `prod_2077_inst.bat` 改为**自包含**（ASCII+CRLF）：直接设置与 `prod_2077_stream.bat`
     相同的 env（MGPU_TRANSPORT/CODEC/FR_CODEC/MV_IMPL/DP_IMPL/.../MGPU_MARKER=0/MGPU_XM_SLOTS=16 等），
     写 `prod\env_prod_2077_stream.txt` 后 `start "" /D <game> Cyberpunk2077.exe`，不再依赖旧 bat；
  3) 新脚本全部核对为 ASCII+CRLF（`cons_2077_inst.bat` 调用的 `cons_2077.bat` 本来就是 CRLF，OK）。
- 验证：单独运行 `prod_2077_inst.bat <tag>` → `Cyberpunk2077.exe` 正常起来（~3.8GB），
  `prod\fakerFG.log` 显示 `producer api v7 loaded` / tag lane pub 80–90/s，
  `prod\xess_mfg_producer.log` 正常刷新（无 consumer 时 `pub=0 nocon=1` 属预期）；测试进程已关闭并清理临时日志。
- 备注：启动时 game 目录生成 `Cyberpunk2077.exe-<时间>-<pid>-<tid>.txt`（内容仅
  `Registered crash info file...`）是 REDEngine 的正常 crash-reporter 注册文件，不是崩溃。

## 9. 2077 真机首轮结果（inst2077_fr / inst2077_m3，2026-12-23 02:09-02:14）

日志：`E:\mgpu_trackb_test\logs\inst2077_fr`、`logs\inst2077_m3`（各 60s，preflight 通过）。
两轮均 `exit=0`、`DEVICE_REMOVED_lines=0`、pair strict 100%、pf invalid=2、flip≈120Hz。

### 9.1 生产端（`[split]`，ms，p50 / p95 / max）
| 指标 | fr | m3 | 旧 2077 基线（72 文档/旧 CSO） |
|---|---|---|---|
| enc mv | 4.21 / 6.58 / 6.84 | 4.30 / 6.65 / 7.80 | 4.3–4.4 |
| enc dp(fp16) | 3.36 / 3.84 / 4.00 | 3.50 / 4.05 / 4.15 | 3.5–3.6 |
| enc col | 4.39 / 5.57 / 5.99 | 4.81 / 6.21 / 8.35 | 4.7–4.8 |
| enc sum | 11.98 / 15.65 / 16.56 | 12.66 / 15.96 / 20.15 | ≈13.5 |
| enc wall | 6.74 / 7.96 / 8.38 | 7.18 / 8.56 / 10.71 | （旧“parallel wall”≈5.3） |
| wall/sum | 0.57 | 0.57 | — |
| bytes mv MB | 12.32 / 18.48 / 19.61 | 12.99 / 18.52 / 20.03 | 12.4≈ |
| bytes dp MB | 8.63 / 10.03 / 10.59 | 9.02 / 10.82 / 12.39 | 8.95≈ |
| bytes col MB | 23.70 / 24.79 / 25.32 | 23.94 / 25.04 / 25.91 | 23.3≈ |

- 三流并行有效（wall/sum≈0.57：sum 12–13ms 压缩到 wall 6.7–7.2ms）；dp/col 对比旧基线约 −4~−9%，
  mv 基本持平（4K 游戏争用主导）；bytes 与旧估算一致（三流中位 44.6MB/帧 ≈1.34GB/s@30fps）。
- mv 字节 p95 18.5MB（高运动帧），说明平均/中位比 tail 更稳；`[fr] coded` 每秒行是“最近变化样本”，
  和 split 行均值会略有差异（属口径，不是矛盾）。

### 9.2 消费端（ms；稳态剔除首 10s/尾 3s）
| 指标 | fr | m3 | 旧基线 fr / m3 |
|---|---|---|---|
| col dec p50 / p95 / max | 3.50 / 6.33 / 8.43 | 3.94 / 7.31 / 7.70 | 5.22 / 9.91 / 10.45 ; 4.71 / 7.08 / 8.31 |
| prep dec+up2 p50 / p95 | 0.00 / 0.00（spike>1: 3/58, max 9.82） | 0.00 / 7.31（spike>1: 6/58, max 8.23） | 旧 spike 6/58 ; 4/58 |
| join col_tail p50 / max | −1.32 / −1.20 | −1.38 / −1.23 | 无（新埋点） |
| join col_skew p50 | −4.77 | −5.13 | 无 |
| pres exec p50 / p95 | 8.34 / 8.42 | 8.36 / 8.46 | ≈8.34 |
| pub_age mean / p50 / p95 | 35.8 / 36.8 / 43.0 | 34.3 / 31.5 / 45.3 | （旧 age_ms≈40.6 粗口径） |
| pf hit / miss / invalid | 1704 / 52 / 2 = 97.0% hit | 1621 / 117 / 2 = 93.3% | 旧 fr 86.6%（miss231/inv31）/ m3 90.6%（miss162/inv22） |
| host in Hz | 30.0（稳态） | 29.3（多段 26.6–28.9，FLIP_FIXED 14 行） | — |
| host out_meas Hz | 120.0（稳态） | p50 119.8，均值 116.4 | — |
| present p50 / p95 | 32.35 / 32.83 | 31.78 / 33.31 | 旧 fr 31.44/33.36 ; old m3 31.97/33.66 |
| lat wgc_cap / real p50 | 39.8 / 72.5 | 35.4 / 68.7 | 旧 fr 36.0/69.0 ; old m3 39.0/71.5（run 间波动） |

### 9.3 结论/观察
1. **shader 优化在真机生效**：`col dec` p50 由旧 4.7–5.2ms 降到 3.5–3.9ms（fr 约 −33%），
   p95 由 9.9ms 降到 6.3ms（fr）；与 bench 预期（decode −18~21%）一致或更好。位流/coded bytes 未变。
2. **prefetch 收尾 + 更快 decode 让命中率提升**：fr miss 231→52（86.6%→97.0%），inv 31→2；
   `prep dec+up2` 稳态几乎全 0，只有 miss 成簇时出现 7–10ms 尖峰（fr 3 次/m3 6 次）。
3. **颜色 decode 不在关键路径**：`col_tail` 58/58 全负（−1.2~−1.4ms 稳态），颜色结束早于 prep list；
   `col_skew≈−5ms` 说明 `q_col` 比 `q_prep` 早 ~5ms 起步（q_prep 有 prefetch/copy 排队），
   `q_prep Wait(col_fence)` 在实测中未产生额外等待。
4. **`pub_age≈35ms`** = producer 写 meta → consumer acquire；≈ 一个 33ms 输入批周期（GPU encode ~7ms +
   worker 等上一批 release/present 的 ~28ms）。旧日志 `age_ms≈40.6` 同量级，不是本轮回归；
   这是批交接结构性延迟，后续若要压延迟应从 consumer pickup 入手，而非 codec。
5. **fr vs m3 的差异主要是输入节拍**：m3 轮 `in` 多次掉到 26.6–28.9Hz、`FLIP_FIXED` 14 行（fr 2 行），
   `out ≈ 4×in` 同比例下降（如 in=27.0→out=107.9）；同时 m3 miss 117 vs 52、`prep` p95 7.31 vs 0.00
   ——输入抖动导致 prefetch 预判窗口失配，进而 prep 出现 decode 尖峰。m3 的 `OWN_MAXLAT=3`
   不能从本轮单独归因；需要同场景 in=30.0 的复测/交替 A/B 才能比较 fr vs m3。
6. `pres exec` 稳态 8.35ms（与旧一致）；m3 末尾 10s 出现 11.3–12.0ms（同时 p95 33.31），
   属偶发（GPU 争用/场景），out 仍 120，无 DEVICE REMOVED。
7. 启动/退出瞬态（首 10s、consumer 断连后 `skip all GPU work/publish`、`fg gate quiet`）均为正常。

### 9.4 下一步建议
- 减少剩余 prefetch miss（fr 3%/m3 6.5%）：在 miss 时打印 reason（key 不匹配 / fence 未完成 /
  被 acquire 抢先 / release 太晚），把 `try_prefetch_new_publication` 的 miss 分类做成计数器。
- 真机做一次同场景 in=30.0 的 fr/m3 交替复测（每轮 30–60s，2 次重复），再判断 OWN_MAXLAT 差异。
- 继续压 encode（render card 仍是主要争用源）：当前 wall 6.7–7.2ms、三流 sum 12–13ms；
  P2 tile 64×8 原型 / colour 通道去相关可同时降 GPU 时间与 23.7MB 码流带宽。

## 10. 优化迭代：colour 按通道 v3（R10，位流头 magic=0xA5，2026-12-23）

### 10.1 动机与设计
真机首轮显示总码流 44.6MB/帧，其中 colour 23.7MB（53%）；旧 v2.2 把 R10G10B10A2 当单个 32-bit
word 做 mono/zigzag 差分，通道借位导致压缩比仅 1.20×。改为 **按通道独立可逆模块残差**：

- 每通道（R10/G10/B10/A2）对左/上邻域做 **mod 2^Wc 有符号居中差分**，再 zigzag → bitlen ≤ Wc；
- 每 tile 为每通道选统一宽度 `w_c = max bitlen`（mode0-only，`0..Wc`）；
- 头：word0 bits0..15 = 4×4bit widths、bits24..31=**0xA5**（旧解码器 magic!=A5 自动回退 v2.2）；
  word1 = absolute R10A2；之后 4 个 **字对齐** 通道块（t*w 连续位流）；
- 最坏 2 + 3×80 + 16 = **258 words**，正好复用 `kSlotWords=258`，槽布局/协议不变；
- 实现要点：
  - 编码：每线程计算 4 通道残差并打包成 1 个 OR word（字段不重叠）→ 两级 OR 归约求各通道
    max bitlen；**owner-thread 打包**（每线程负责一个输出 word，按 `i*w` 反查重叠值、从 e_px
    原地重算 z，无任何 shared atomic 写 e_out）；e_out 无需清零；
  - 解码：magic=0xA5 走 v3 分支；残差按 **16-bit lane SWAR** 存 `g_v3za`(R|G<<16)、`g_v3zb`(B|A<<16)，
    行扫描/列链按 2 lane 一次相加（每 lane 和 <65536 不会跨 lane 进位），LDS 从 12KB 降到 6KB；
    行扫描把 off=1 折进 init（6→5 barrier）。
- 仅用于 **不透明 colour 编码**（`fr_encode10o.cso`）与 colour 解码
  （`fr_decode10.cso` / `fr_decode10_final.cso`）；UI sparse `fr_encode10.cso` 保持旧 v2.2，
  解码器按 magic 自动兼容两种格式。

### 10.2 独立 bench 结果（v18_raw 4K colour）
| 项目 | 旧 v2.2 | v3（按通道 mode0） | 变化 |
|---|---|---|---|
| coded p50 | 26.36 MB（1.200×） | **22.06 MB（1.434×）** | **−16.3%** |
| NV encode / decode p50 | 0.303 / 0.231 ms | **0.274 / 0.205 ms** | −10% / −11% |
| AMD encode / decode p50 | 0.705 / 0.466 ms | 0.731 / **0.402 ms** | +4% / −14% |
| bit-exact | PASS | **PASS（三帧+80 帧循环，diff=0）** | — |

- mode0-only 与 per-channel mode1（完整版）对比：完整版 19.2MB 但 encode/decode 因 4×shared atomic
  与 mask 前缀明显变慢（NV 0.72/0.86ms），故采用 mode0 + owner 打包（速度与旧持平且更快）；
- 真实 2077 预估：colour 23.7 → ~19.8MB，三流总码流 44.6 → ~40.7MB（−9%），跨卡写带宽同步下降。

### 10.3 已部署
- `tools/perf/win/build_fr_cso.bat`：`fr_encode10o/fr_decode10/fr_decode10_final` 加
  `/DFR_COLOUR_V3=1`（`fr_encode10` UI sparse 不加）；
- 重建全部 CSO → `bin\shaders`，并同步到 CP2077 `bin\x64\shaders\` 与 `bench\shaders\`；
  部署前 CSO 备份在 `bin\shaders_prev_v3`；
- 复现台 harness（标准彩色图，新 CSO）验证：pso 正常加载、`col enc 0.27→0.16ms`、
  `out=120 rpp=1.00 exit=0`、无 DEVICE REMOVED；preflight 全 OK（19 个 fr_*.cso md5 一致）；
- 生产 DLL/vrr_host 无需重编（仅 CSO 变化）；**待真机复测**（重跑 `run_2077_inst_fr.bat` /
  `run_2077_inst_m3.bat`，重点看 `bytes col MB`、`col dec`、`enc col`、`out/rpp`、DEVICE=0）。

## 11. 优化迭代：MV 按 16-bit lane v3（RG16F x/y 分半字，magic=0xA6，2026-12-23）

### 11.1 发现
v18_raw 抽样 16 帧：旧 v2.2 MV 码流呈两极——低运动帧 ~5–6.5MB、高运动帧 **19.5–20MB**
（`mono32(word)` 在 y/hi 半字符号翻转/通道借位时残差爆表）；真机首轮 MV p50 12.3 / p95 18.5MB 同源。
改为 **两个 16-bit lane 独立**（x=low16, y=high16）：每 lane 用 `mono16` 映射 + mod 2^16 有符号
居中差分 + zigzag16，每 tile 每 lane 取统一宽度 `w_X/w_Y`。头 magic=**0xA6**、bits0..4=wX、
bits5..9=wY、word1=absolute 32-bit；之后两个字对齐 lane 值块；最坏 2+128×2=**258 words**（复用
kSlotWords=258）。
- 编码：与 colour v3 同架构（OR-word 两级归约求宽度 + owner-thread 打包，无 shared atomic）；
- 解码：残差 **2×16-bit lane SWAR** + `add2` 模 16 位加法（每步修正低 lane 进位，高 lane 自然 mod
  2^16）；行扫描 off=1 折进 init（5 barrier）；只在 mono 域重建，末端 `unmono16`；
- 仅 `fr_encode.cso`/`fr_decode.cso`（MV 非 packed）加 `/DFR_MV_V3=1`；depth(`fr_encode32/decode32`)
  与 UI/colour 路径不受影响；解码器 magic!=A6 自动回退旧 v2.2。

### 11.2 bench 结果（4K v18_raw MV，80 帧循环）
| 数据集/卡 | 旧 v2.2 | MV v3 | 变化 |
|---|---|---|---|
| 低运动 16 帧（默认 manifest）coded p50 | 5.86 MB（5.40×） | 6.42 MB（4.93×） | +9.5% |
| 高运动 16 帧 f55..70 coded p50 | **19.54 MB（1.62×）** | **5.81 MB（5.45×）** | **−70%** |
| NV encode / decode p50 | 0.307 / 0.230 ms | **0.286 / 0.169 ms** | −7% / −27% |
| AMD encode / decode p50 | 0.702 / 0.448 ms | 0.830 / **0.356 ms** | +18% / −21% |
| bit-exact | PASS | **PASS（低/高运动多帧，diff=0）** | — |

- 真机旧 MV 12.3MB（p95 18.5）预期被拉平到 **~6–7MB**（高运动帧 -70%）；总码流从 colour v3 后 ~40.7MB
  再降到 **~34–36MB**（相对最初 44.6MB −20~22%）。
- 生产差异：N 卡（渲染卡/编码）encode −7%（低运动）/+11%（高运动极端帧），decode 明显更快；
  A 卡 encode +18%（非热点），decode −21%——真机 consumer decode 受益。

### 11.3 已部署/验证
- `build_fr_cso.bat`：`fr_encode.cso`/`fr_decode.cso` 加 `/DFR_MV_V3=1`；重建全部 CSO 并同步到
  `bin\shaders`、CP2077 `bin\x64\shaders\`、`bench\shaders\`；部署前备份 `bin\shaders_prev_mvv3`
  （colour v3 前的更早备份仍是 `bin\shaders_prev_v3`）；
- 复现台 harness（新 CSO）：`bytes mv 10.66→9.06MB`、`enc mv 0.95→0.82ms`、
  `out=120 rpp=1.00 exit=0`、无 DEVICE REMOVED；preflight 全 OK；
- **待 2077 真机复测**（`run_2077_inst_fr.bat` / `_m3.bat`）：重点看
  `bytes(mv=..)` 是否降到 ~6–7MB、总码流 ~34–36MB、`enc mv`/`col dec` 不升、`out=120 rpp=1.00`、DEVICE=0。

## 12. 优化迭代：Depth(fp16) 码字改用 f16 位型（`FR_DEPTH_V3`，2026-12-23）

### 12.1 发现
`DEPTH_FP16` 先把深度取整到 f16，再把它展开成 f32 位型（低 13 bit 恒为 0）送进通用 v2.2 编码器：
`mono32` 差分里这 13 个固定低位把残差 bitlen 整体抬高 ~13 bit，导致 depth 码流 8.3MB（3.8×）
远高于实际信息量。
改为 **码字直接用 f16 位型**（16 bit）：
- `DEPTH32 && DEPTH_FP16 && FR_DEPTH_V3` 的 `ldPix`：`h=f32tof16(v)`，NaN/Inf half→0；
  `stPix`：`f16tof32(v & 0xFFFF)` 写回 f32 深度；
- 编码/解码器主体完全复用现有 v2.2（mono/zigzag/mode0/mode1/early-exit/barrier 全不变），
  只是输入值是 16-bit 半字 → 残差 bitlen 约 1–17；`e_out[264]`/`kSlotWords=258` 仍足够；
- decode32 CSO 也编入 `FR_DEPTH_V3`（`DEPTH32` 分支 `stPix` 做 half→f32）。
  **前置条件：`MGPU_DEPTH_FP16=1`（默认/所有脚本已是 1）**；若显式关 fp16（用旧 `fr_encode32`），
  需同时回退 `fr_decode32.cso`（备份 `bin\shaders_prev_dpv3`）。

### 12.2 bench 结果（v18_raw 4K depth fp16）
| 项目 | 旧（f32 位型码字） | Depth v3（f16 码字） | 变化 |
|---|---|---|---|
| coded p50 | 8.33 MB（3.80×） | **3.55 MB（8.92×）** | **−57%** |
| NV encode / decode p50 | 0.342 / 0.262 ms | **0.328 / 0.243 ms** | −4% / −7% |
| AMD encode / decode p50 | 0.684 / 0.451 ms | **0.679 / 0.429 ms** | −1% / −5% |
| bit-exact | PASS | **PASS（diff=0，v18 已是 f16 精度）** | — |

- 真机 DP 8.56MB → 预期 **~3.6–3.8MB**；至此三流总码流：44.6 → colour v3 后 40.7 →
  MV v3 后 ~34–36 → **Depth v3 后 ~30–31MB/帧（相对最初 −32%）**。
- 复现台 harness（新 CSO）：`dp enc 0.77→0.36–0.41ms`、`bytes dp 8.54→3.28MB`、
  `enc wall 2.07→1.63ms`、`out=120 rpp=1.00 exit=0`、无 DEVICE REMOVED；preflight 全 OK。

### 12.3 已部署
- `build_fr_cso.bat`：`fr_encode32f16.cso` 与 `fr_decode32.cso` 加 `/DFR_DEPTH_V3=1`；
- 重建全部 CSO 并同步到 `bin\shaders`、CP2077 `bin\x64\shaders\`、`bench\shaders\`；
  部署前备份 `bin\shaders_prev_dpv3`（含 colour+MV v3）；
- 当前生产 CSO 状态 = colour v3 + MV v3 + Depth(fp16) v3，全部只改 shader/CSO（DLL/vrr_host 不变）；
- **待 2077 真机复测**：预期 `bytes dp ~3.6MB`、三流总码流 ~30MB、`enc dp`/`enc mv`/`enc col` 下降、
  `out=120 rpp=1.00`、DEVICE=0。

## 13. 2077 真机复测：三流 v3（colour+MV+depth）结果（2026-12-23 02:45–02:48）

日志：`logs\inst2077_fr`（新三流 v3）；对照 `logs\inst2077_fr_old_20261223_024555`（上一轮 fr，旧 CSO）。
两轮都 60s、exit=0、DEVICE_REMOVED=0、pair strict 100%。**本轮只重跑了 fr；m3 目录仍为上一轮旧 CSO 数据。**

### 13.1 码流（[split] bytes，MB/frame，mean / p50 / p95）
| 流 | 旧 fr | 新 fr（三流 v3） | 变化 |
|---|---|---|---|
| MV | 12.46 / 12.32 / 18.48 | **8.31 / 8.40 / 10.16** | **−33%（p95 −45%）** |
| Depth(fp16) | 8.56 / 8.63 / 10.03 | **3.48 / 3.45 / 4.04** | **−59%** |
| Colour | 23.77 / 23.70 / 24.79 | **16.29 / 16.01 / 19.10** | **−31%** |
| **合计** | **44.79 / 44.61 / 49.99** | **28.08 / 27.66 / 31.59** | **−37%（−16.7MB/帧 ≈ −0.50GB/s@30fps）** |

注：colour 真机实测压缩比 31.64/16.3≈1.94×，比 bench v18 的 1.43× 更好（数据集/场景差异）。

### 13.2 生产端 GPU 时间（p50 / p95 / max，ms）
| 指标 | 旧 fr | 新 fr | 变化 |
|---|---|---|---|
| enc mv | 4.21 / 6.58 / 6.84 | **3.48 / 4.08 / 4.25** | −17% / p95 −38% |
| enc dp | 3.36 / 3.84 / 4.00 | **0.73 / 0.94 / 1.02** | **−78%** |
| enc col | 4.39 / 5.57 / 5.99 | **2.81 / 3.45 / 3.63** | **−36%** |
| enc sum | 11.98 / 15.65 / 16.56 | **7.11 / 8.07 / 8.78** | **−41%** |
| enc wall | 6.74 / 7.96 / 8.38 | **4.89 / 5.62 / 5.94** | **−27%** |
| wall/sum | 0.57 | **0.71** | 单流变短后队列间间隔/串行(GPU调度)占比变大 |

### 13.3 消费端（p50 / p95 / max）
| 指标 | 旧 fr | 新 fr | 变化 |
|---|---|---|---|
| col dec | 3.50 / 6.38 / 8.43 | **2.63 / 2.95 / 3.95** | **−25% / p95 −54%** |
| prep dec+up2 | mean0.43, spike3/58, max9.82 | **全 0，spike 0/58** | prefetch 全命中 |
| join col_tail | −1.33 / −1.20 | **−1.11 / −1.04** | 颜色始终早于 prep |
| pf hit / miss / invalid | 1704 / 52 / 2（97.0%） | **1773 / 2 / 1（99.9%）** | miss −96%，fwait 50296→564 |
| host in / out_meas | 30.0 / 120.0 | 30.0 / 120.0 | 稳态一致 |
| present p50 / p95 | 32.35 / 32.83 | 32.36 / 32.53 | 持平/略好 |

### 13.4 需要关注：延迟口径变差 ~9ms（待复测确认）
- `[lat] wgc_cap p50 39.8→48.4ms`、`real_at_present p50 72.5→81.7ms`；
  `pub_age p50 36.8→45.25ms`（与上一轮 fr 相比 +8~9ms）。
- 同时 `pres exec` 从旧轮稳定 8.34ms 变为 **在 8.3 与 11.3–12.0ms 两态切换**（均值 10.2ms）；
  `col dec` 反而稳定在 2.2–3.0ms，`present p50` 不变、`out=120 rpp=1.00`、in=30.0。
- 判断：**吞吐/画质/码流全部大幅改善且无功能异常**；延迟指标升高更像
  消费端/生产者 30Hz 网格相位或显示卡两态频率（pres exec 两态）导致，而非 codec 变慢
  （codec 各项 GPU 时间全部下降）。旧 fr/old m3 两轮同代码 phase 也曾差 4~5ms。
- 下一步：**再跑一轮同场景 fr（或 m3）确认 `pub_age/lat real` 是否稳定在 45/81ms**；
  若可复现，再查 consumer pickup 相位/`pres exec` 两态（GPU 频率/时钟或 batch release 时序），
  必要时在 consumer 侧做 phase/latency 专项 A/B（非 codec 回退）。

### 13.5 结论
- 三流 v3 在 2077 真机验证通过：**总码流 −37%、生产端 GPU 总耗时 −41%、消费端 col dec −25%、
  prefetch miss 2/1775（99.9%）**；`out_meas=120 / rpp=1.00 / exit=0 / DEVICE=0`。
- 备份：`bin\shaders_prev_dpv3`（本轮前 CSO，含 colour+MV v3）等四级备份在 `bin\`。

## 14. 优化迭代：colour 通道去相关（R-G / B-G，沿用 v3 格式，2026-12-23）

### 14.1 改动
colour v3 的四个字段在编码前做 **可逆通道去相关变换**：
- `R'=(R-G) mod 1024`、`G'=G`、`B'=(B-G) mod 1024`、`A'=A`；
- 残差、行/列重建都在变换域做；解码末段逆变换 `R=(R'+G) mod 1024`、`B=(B'+G) mod 1024`；
- absolute word 仍存原 R10 像素（解码从它派生变换域初值）；magic 仍 0xA5、header/布局不变；
- 编码首轮预提取一次像素字段（避免 4 通道重复 shift），owner 打包用精简 `colour_field()`。

### 14.2 bench 结果（v18_raw 4K colour，80 帧）
| 项目 | colour v3 | v3 + 去相关 | 变化 |
|---|---|---|---|
| coded p50 | 22.06 MB（1.434×） | **17.10 MB（1.850×）** | **−22.5%** |
| NV encode / decode p50 | 0.275 / 0.205 ms | 0.301 / 0.208 ms | +9.5% / +1.5% |
| AMD encode / decode p50 | 0.731 / 0.401 ms | 0.856 / 0.404 ms | +17% / +0.7% |
| bit-exact | PASS | **PASS（diff=0）** | — |

- 估算（mode1 exceptions）还能从 17.1→15.3MB，但实现/速度代价大，暂不做；
- 真机预期：colour 16.29 → **~12.6MB**（−3.7MB/帧）；三流合计 28.08→**~24.4MB/帧**
  （相对最初 44.8MB **−46%**，跨卡写带宽 ~1.34→~0.73GB/s）；代价是 colour encode 隔离时 +~10%
  （实机 col enc 2.81ms 下约 +0.2~0.3ms，远小于少写 3.7MB 的收益）。

### 14.3 已部署
- 重建全部 CSO 并同步到 `bin\shaders`、CP2077 `bin\x64\shaders\`、`bench\shaders\`；
  部署前备份 `bin\shaders_prev_coldec`；
- 注意：与上一版 colour v3（未去相关）**同 magic 0xA5 但语义不同**，两端 CSO 必须一起更新
  （回退请整套换 `bin\shaders_prev_coldec`）；
- 复现台 harness 验证通过（preflight OK、`out=120 rpp=1.00 exit=0`、无 DEVICE REMOVED）；
- **待 2077 真机复测**：预期 `bytes col ~12.5–13MB`、总码流 ~24–25MB、`col dec` 不变、
  `out=120 rpp=1.00`、DEVICE=0。

## 15. 优化迭代：depth 例外位宽 17（`FR_EXC_BITS`）+ colour/MV 例外模式评估（2026-12-23）

### 15.1 落地：depth v3 例外位宽 17（保留）
depth v3 的值是 16-bit 半字、残差 zigzag ≤17 bit，但 v2.2 的 mode1 例外值仍按 32 bit 写。
新增 `FR_EXC_BITS`（`DEPTH32 && FR_DEPTH_V3` 时为 17，其余仍 32）替换 mode1 的**例外位宽**
（成本估算、编码 `w=bl>width?17:width`、解码 `w=patch?17:width`、扫描累加均随之）。

bench（v18_raw 4K depth fp16，16 帧）与 harness：
| 项目 | 改前 | 改后 | 变化 |
|---|---|---|---|
| coded p50（bench） | 3.55 MB（8.92×） | **3.01 MB（10.51×）** | **−15.2%** |
| NV enc / dec | 0.343 / 0.254 ms | 0.343 / 0.254 ms | 持平 |
| bit-exact（NV+AMD） | PASS | **PASS** | — |
| harness `bytes dp` | 3.28 MB | **2.82 MB** | −14% |

已重建全部 CSO → `bin\shaders`、CP2077 `bin\x64\shaders\`、`bench\shaders\`（备份 `bin\shaders_prev_dpexc`）；
harness `out=120 rpp=1.00 exit=0`、无 DEVICE REMOVED、preflight `RESULT: OK`。

### 15.2 否决：colour / MV 逐值例外模式（mode1）
用 CPU 估算确认收益（v18_raw 单帧）：
- colour（去相关后）：mode0 17.1 → 例外 16.1 MB（**−5.4%**，简单布局：mask+定宽 reg+独立 exc 块）；
- MV：161帧 mode0 6.42 → **4.87 MB（−24%）**；高运动帧收益最大（低运动帧仅 −2%）。

实现后在 bench 实测编码代价过大，遂回退：
| 变体（NV，MV，16 帧） | coded | encode | decode |
|---|---|---|---|
| v3 mode0（现状） | 6.42 MB | **0.33 ms** | 0.19 ms |
| + 例外模式（共享 `InterlockedAdd` 直方图 + mask/exc `InterlockedOr`） | 4.87 MB | **0.91 ms（+0.58）** | 0.21 ms |
| mode0 强制（仅直方图原子） | 6.42 MB | 0.81 ms | 0.21 ms |
| 去原子：去掉直方图原子（强制 wmax=8） | — | 0.35 ms | 0.21 ms |
| 去原子：34 线程扫描计数代替直方图 | 4.87 MB | **1.46 ms** | 0.24 ms |

结论：**瓶颈是 shared 原子/串行扫描**——每 block 510 次 `InterlockedAdd` 约 +0.46 ms，
哪怕换成无原子的 34 线程×255 扫描更慢（+1.1 ms）；`cs_5_0` 无 Wave ballot 可用。
colour 侧同样（0.35→0.83 ms）且仅 −5.4% 字节，明确不划算。

因此**最终保留：colour v3 去相关 + MV v3 + depth v3 + depth 例外位宽 17**；
MV/colour 例外模式暂不做（若将来可用 cs_6_x Wave intrinsics 做无原子直方图/ballot，MV 例外值得重试）。

### 15.3 当前码流预期（相对最初 44.8 MB/帧）
- MV 8.31（v3）→ 不变；DP 3.48 → **~2.95**；colour 16.29 → 去相关后 ~12.6（待真机确认）
- 合计 **~23.9 MB/帧（−47%）**，跨卡写 ~0.72 GB/s@30fps。
- **待 2077 真机复测**（本轮 CSO 仅比上一版多 depth 例外复宽，colour/MV 未变）。

## 16. 优化迭代：v3 编码残差缓存（去掉 owner 打包的重复计算，位流不变，2026-12-23）

### 16.1 改动
colour v3 / MV v3 的 owner-thread 打包为了不复用 shared atomic，每个输出 word 会重新
计算覆盖它的若干 value 的残差（colour 还要做 `colour_field` + 去相关 + zigzag）：
- 第一阶段已经算好的残差缓存进 shared：colour `e_v3res[t] = orw`（与 orw 同一打包：
  R|G<<10|B<<20|A<<30，即 4 个 masked zigzag 已齐全），打包循环改为
  `z = (e_v3res[i] >> sh) & msk`（每 value 2 次 shared 读 → 1 次）；
- MV `e_mvres[t] = orw`（zX | zY<<16），打包循环 `z = (e_mvres[i] >> sh) & 0xFFFF`，
  不再对每个重叠 value 重做 `mono16` 差分 + zigzag；
- 位流、header、TileLen 完全不变（coded p50 逐项一致）。

### 16.2 bench（v18_raw 4K，16 帧，NV RTX 3080 Ti）
| 流 | encode 改前→改后 | decode | coded |
|---|---|---|---|
| colour | 0.349 → **0.230 ms（−34%）** | 0.236 → 0.236 | 17.11 MB（不变） |
| MV | 0.318 → **0.195 ms（−39%）** | 0.186 → 0.179 | 6.42 MB（不变） |
| depth | 0.342 → 0.342（未改） | 0.254 | 3.01 MB |

三流 bit-exact（NV+AMD）全部 PASS；AMD 侧 p50 0.56/0.58（同机有其他负载，频率噪声大）。

### 16.3 部署 / 验证
- 重建全部 CSO → `bin\shaders` + CP2077 `bin\x64\shaders\` + `bench\shaders\`（备份 `bin\shaders_prev_rescache`）；
- 复现台 harness：`[split] enc mv=0.84 dp=0.38 col=0.18 wall=1.71 sum=1.40 bytes(mv=9.06 dp=2.82 col=0.25 MB)`、
  `out=120 rpp=1.00 exit=0`、无 DEVICE REMOVED、preflight `RESULT: OK`；
- DLL / vrr_host 未变；**待 2077 真机复测**（看 `enc mv/col` 是否明显下降、字节应维持
  MV ~8.3 / DP ~2.9 / colour ~12.6、总码流 ~24MB）。

> 顺带记录失败尝试：曾把 colour 残差拆成两字 `R|G<<16`、`B|A<<16` 缓存（与解码 SWAR 同形），
> 结果 13.9KB 像素不一致（同一线程映射下本应等价，疑似 unroll 内条件累加被误优化），改用
> 单字 `orw` 原样缓存后 bit-exact 且更快（0.229ms）——保持单字方案。

## 17. 2077 真机复测（§16 残差缓存 + depth 例外17 + colour 去相关）与 40×3 / k 降档实验脚本（2026-12-23）

### 17.1 真机结果（inst2077_fr，60s，前一轮旧值在括号里）
| 项目 | 本轮 | 上一轮 |
|---|---|---|
| enc mv / dp / col (p50 mean) | **3.13 / 0.63 / 2.31 ms** | 3.42 / 0.75 / 2.85 |
| enc wall / sum | **4.24 / 6.07 ms** | 4.92 / 7.02 |
| bytes mv / dp / col (MB/帧) | **8.03 / 2.96 / 13.21** | 8.31 / 3.48 / 16.29 |
| 三流合计 | **24.2 MB/帧（最初 44.8 → −46%）** | 28.1 |
| col dec | 2.31 ms | 2.65 |
| prep dec+up2 | 0.00（pf hit 1762/1765, miss 2） | 0.00 |
| join col_tail / col_skew | −1.01 / −3.31 ms | −1.14 / −3.79 |
| pub_age mean | **36.58 ms** | 45.33 |
| lat wgc_cap / real_at_present | **39.8 / 73.0 ms** | 48.9 / 81.6 |
| pres exec | 8.44 ms | 10.21（两态） |
| host in/out/rpp | 30.0 / 120.0 / 1.00 | 同 |
| exit / DEVICE | 0 / 0 | 0 / 0 |

- 上一轮担心的 `pub_age +9ms` / `pres exec` 两态本轮**未复现**（回到 36.6ms / 8.44ms 单态），确认是 run 间相位/GPU 状态波动；
- colour 去相关首次真机确认：16.29 → **13.21 MB（−19%）**；depth 例外17：3.48 → 2.96；
- 残差缓存让 enc mv −8.5%、enc col −19%、enc wall −14%。

### 17.2 渲染卡余量证据与 40×3 测试
summary 新增 `lim:` / `cap last:` 后看到：**限帧器 lk=4 每 33.3ms 帧要睡 `wait_avg=21.19ms`**（`cap: work_p50=33.0ms wait_p50=21.2ms`），
说明游戏被 k=4 的 30Hz 上限压住，卡还有大量余量 → 可尝试 **40×3**（输入 40fps × k=3 = 120Hz，
少一次插帧、延迟更低）。当前脚本限制 k=3 的三处：
1. `cons_2077_inst.bat` 固定 `MGPU_HOST_FG_K=4`（固定档，不进自动/ceiling）；
2. 同脚本 `MGPU_K_CEILING=0`；
3. `cons_2077.bat` 无条件 `MGPU_PRESENT_OWNER_K=4`（own presenter / band 档位锁 4）。
（CeilingSelector 本身的下探门槛此前已放松：`eps_down=3%`、`dwell_down=600ms`、`down_block=0`、失败退避 15s 起。）

已准备两个脚本（无需重编，仅 bat 改动）：
- **`run_2077_inst_k3.bat`**（tag `k3`）：固定 k=3：`MGPU_HOST_FG_K=3` + `MGPU_PRESENT_OWNER_K=3` + `MGPU_K_CEILING=0`
  → 生产端限帧 tick = 3/120 = 25ms（40Hz）；能否 120 输出直接检验场景能否 40fps。
- **`run_2077_inst_c3.bat`**（tag `c3`）：自动 k + CeilingSelector，**起始档直接设 3**
  （`MGPU_HOST_FG_K=0`、`MGPU_K_CEILING=1`、`MGPU_K_CEILING_START_K=3`、`MGPU_K_CEIL_WARMUP_MS=1000`、
  `MGPU_K_CEIL_GPU_SAFETY=1.0`），欠供时由 ceiling 自己升回 4。
- `cons_2077.bat`：`MGPU_PRESENT_OWNER_K` 改为 `if not defined` 默认 4（允许脚本覆盖）；备份 `*.bak_k3`；
- `run_2077_inst.bat` 接受 tag `fr|m3|k3|c3`；
- `inst_2077_report.py` summary 新增：`lim: lk=/wait_avg`、`cap last:`、`fg init: k=/auto=`、`k last:`、近 6 条 k 换档日志。

验收看点：`host last in/out_meas/rpp`（k3 期望 in≈40 out≈120 rpp≈1.00；若 in<40 则 out=3·in 并暴露游戏真实帧率）、
`lim: lk=/wait_avg`（k3 下 wait 应≈12ms 或更小）、`[split]` 与 `bytes`（帧率变了字节/GPU 时间会按比例变）。

### 17.3 c3 真机结果分析（auto-k，起始 3）——为什么没降到 3 反而升到 6
事件轨迹（`logs\inst2077_c3\cons\events_consumer.csv`）：
1. `frame=1`: `k_ceil_request from=4 to=3 state=init` → **确实以 k=3 起步**（`[own] set_k 4 -> 3`）。
2. `frame=23`（≈0.65s 后）：`from=3 to=4 reason=up trigger=warmjump out=108.1`
   → warmup 窗内 0.6s 输出滑窗混入了启动瞬间（game 尚未稳定）→ 误判欠供，跳到 4。
3. 此后 k=4 稳态：`Ftail=44.8`（gpu probe: `gpu90=20.5~20.6 / wall=21.6~22.1ms`，GPU-bound 0.95），
   即游戏真实能力约 45fps，`cand=3` 满足 `3×44.8=134 ≥ 116×1.03=119.5`，**供给条件本就够**，
   但 46s 内一次都没有 down；
4. `frame=1527`：`trigger=slipfast out=117.8` → 4→5；`frame=1637`：5→6；最后停在 k=6（in=20/out=120/present 49ms，
   `lat real_at_present=116ms`）。

根因：**`ConsProven(cand)` 永远 false** —— 事件里 `exec=0.00`（`own_presenter_exec_ms` 未就绪，gqe 遥测没出样本）
⇒ 容量表 `ConsSamples(4)==0` ⇒ 既不能用实测，也没有“线性上界”的基准 ⇒ down 分支永不通过。
于是任何一次升档后都无法回落，只能被 slipfast 一路推高。

修复（`include/mgpu/runtime/k_ceiling.h`）：`ConsProven` 在**当前档/候选档都没有 exec 样本**时不再否决
（直接 `return true`，交给 VERIFY 的 slip/out 预算 + UNDO/退避兜底）；有样本时逻辑不变。
重新编译 `mgpu_vrr_host.exe` → `bin\`（preflight OK）；`cons_2077_inst.bat` 的 c3 改成 `MGPU_K_CEIL_WARMUP_MS=0`
（避免启动 0.65s 的 warmjump 误判）。

下一步：重跑 c3（看能否 4→3 或 6→5→4→3 逐档回落并停在 k=3）或直接跑 **`run_2077_inst_k3.bat`**（固定 k=3，
ticks=25ms）——由 gpu probe `wall≈22ms` 推断该场景具备 ~45fps，40×3 应可达成。

### 17.4 k3（固定 k=3，cap=40Hz）真机结果：40×3 供不到（GPU 满载）
运行约 45s（cons 日志以 ^C 结束，exit=None）：
- `[host] rate=` 45 条统计：**in min/mean/p50/max = 25.4 / 35.98 / 36.20 / 39.7**（仅 3/45 秒 ≥39，17/45 秒 <36）；
  out = 3×in（p50 108.8，max 119），flip=120Hz ⇒ **rpp mean 1.08 / p50 1.10 / max 1.28**（`FLIP_FIXED` 全程 40/40），
  即面板 120Hz 上约 8~25% 是重复帧 → 运动不均匀；
- `cap last: work_p50=26511us work_p95=30860us wait_p50=414us`，全程 `wait_p50≈380~410us`，`lim wait_avg=6.52ms`
  （早期几秒）→ **限帧器基本没睡**：不是 cap 卡住，是游戏+我们的 GPU 真满载（RTSS 99%）；
- 生产端 `[split]` 45 条：mv mean 2.79 / col 2.94 / dp 0.72，**enc sum mean 6.45ms**（k=4 时 6.07），
  **wall mean 20.96 / p50 4.91 / max 112.48ms，7 次尖峰 >50ms**（GPU 饱和时的调度/抢占尾）；
- 消费端被拖累：`col dec mean 4.41ms`（k=4 时 2.31）、`pf miss 490/1617（~30%）`、`fwait=946930`、
  `prep dec+up2 mean 2.00 / max 8.88ms`（回退同步解码）、`pub_age` mean 26.1 / max 37.8ms、`lat real=53.4ms`（更低）；
  pres exec 8.46ms 不变；无 DEVICE REMOVED。

结论：该场景/settings 下 **k=3 的 25ms 预算不够**：游戏自身渲染 ≈19~20ms + 我们三流编码 ≈6.5~7ms + 尾巴 ≈ 26.5~28.5ms
（in≈36fps）。要 40×3 必须把每帧总量降到 ≤25ms：
1. 游戏侧降一档渲染负载（DLSS 档位/分辨率缩放）使游戏 ≤ ~18ms；或
2. 我们的编码 GPU 再降 2~3ms（colour/MV 仍是大头）；
3. 满载时 110ms 的 wall 尖峰值得单独处理（如提高 producer 三条队列的 GPU 优先级），可减少 pub_age 尖峰与 pf miss。
当前建议：**本场景保持 k=4（30×4=120 稳定、rpp=1.00）**；c3 在 ConsProven 修复后若再跑，应会回到 k=4 并停住。

## 18. 编解码/传输优化尝试：bench 拆解 + 队列优先级（2026-12-23）

### 18.1 bench 拆解（v18_raw 4K，NV 3080 Ti，16 帧）
| 变体 | MV encode | colour encode |
|---|---|---|
| 现状（v3 owner packing + 残差缓存） | 0.211 ms | 0.230 ms |
| 打包循环去掉（word=i，仅计时/会 MISMATCH） | 0.154（pack ≈ −0.057） | 0.180（pack ≈ −0.050） |
| flush 改 `Store2`（8B，1032B 步长天然 8 对齐，位流不变） | 0.215（无收益，BIT-EXACT） | 0.231（无收益） |
| 打包起始 `bitStart/w` 换成浮点倒数 + 修正 | 0.213（无收益，且有 off-by-one 失配 → 弃） | 0.222（−3%，但失配→弃） |
| flush 去掉（被 DCE，不能作测度） | — | — |

其它评估：
- **depth mode0-only**（去掉 mode1 例外以换成 atomic-free owner packing）：CPU 估算 3.0 → **4.7~5.2MB（+52~76%）**，
  折合 +2MB/帧 → 否决；`depth` 的 v2.2 例外布局（dense mode1）本身难 owner 打包（变长位流求逆），
  改成“mask+定宽 reg+独立 exc”的简单布局也 +4.6%（3.05→3.19MB），收益只 ~0.15ms bench → 暂不做。
- MV/colour 例外模式（上次否决）复测结论不变：shared 原子直方图 ≈ +0.46ms/block，不划算。

### 18.2 传输侧：满载 wall 尖峰的调度对策（已落地）
§17.4 看到 k=3 GPU 99% 满载时 `enc wall` 有 7 次 >50ms（max 112ms）的跨队列跨度，
同时 `pub_age` 尖峰、消费端 `pf miss 30%`。producer 的三条 DIRECT 队列（`g_copyq`/`g_dp_q`/`g_col_q`）
原先用 NORMAL 优先级（只有 COPY 队列 `g_dma_q` 是 HIGH）。

改动（`src/transport/xm_tx_layout_win.cpp`）：三条 DIRECT 队列默认 `D3D12_COMMAND_QUEUE_PRIORITY_HIGH`
（`MGPU_TX_Q_PRIO=0` 回退 NORMAL 做 A/B），启动日志 `split stream queues ready (...) prio=100`。
已重编 `xess_mfg_producer.dll` → `bin\` 与 CP2077 `bin\x64\`（preflight OK），
复现台 harness 通过：`[split] enc mv=0.80 dp=0.35 col=0.16 wall=1.61 sum=1.31`、`out=120 rpp=1.00 exit=0`、DEVICE=0。

**待真机 A/B**：`run_2077_inst_fr.bat`（默认 HIGH）对比上一次 fr；想看 k=3 时 wall 尖峰是否消失，
可再跑 `run_2077_inst_k3.bat`；回退 NORMAL：先在 cmd `set MGPU_TX_Q_PRIO=0` 再跑同一脚本。

## 19. 2077 fr 真机（队列优先级 HIGH）与输入延迟拆解（2026-12-23）

### 19.1 fr 结果（默认 HIGH 优先级）：与上一轮基本一致，120Hz 稳态
| 项目 | 本轮 | 上一轮（NORMAL） |
|---|---|---|
| enc mv / dp / col | 3.21 / 0.65 / 2.34 ms | 3.13 / 0.63 / 2.31 |
| enc wall / sum | 4.30 / 6.20 ms | 4.24 / 6.07 |
| bytes mv/dp/col | 8.41 / 3.03 / 13.30 MB | 8.03 / 2.96 / 13.21 |
| col dec / pres exec | 2.32 / 8.37 ms | 2.31 / 8.44 |
| pub_age | 38.48 ms | 36.58 |
| lat wgc_cap / real_at_present | 42.4 / 75.6 ms | 39.8 / 73.0 |
| pf hit/miss | 1773 / 3 | 1762 / 2 |
| host in/out/rpp | 30.0 / 120.0 / 1.00 | 同 |

- 队列优先级在 k=4（30fps，GPU 有余量）下**无可测差异**（差异在 run 间噪声内）；它的意义只在 k=3/满载时。
- 120Hz 稳态：批周期 33.33ms，`rpp=1.00`、`flip=120Hz`、`[own] take avg≈1.0ms`、`exit=0`、DEVICE=0。

### 19.2 输入延迟拆解（record → 真帧上屏 ≈ 81~82ms）
来自 `[lat]`、`pub_age`、`flip_trace.csv` / `pacing_trace.csv` 并联：
| 阶段 | 数值 | 说明 |
|---|---|---|
| record → publish | ≈ 4 ms（粗） | `wgc_cap 42.4 − pub_age 38.5`；`[lat]` 用 GetTickCount(15.6ms 量化) |
| **publish → consumer acquire** | **38.48 ms**（QPC 精确） | `pub_age`；≈ 1 批(33.3ms) + 5ms |
| acquire → col dec | 2.32 ms GPU | prefetch 命中，已在下一批前完成 |
| 批内阶段（`present_begin` 起算） | fib0 +6.65 / fib1 +15.0 / fib2 +23.4 / **fib3(real) +31.7 ms** | flip_trace vs pacing_trace |
| 真帧 Present 返回 | 批起点 +32.3 ms | 本批 4 帧均在 vblank 格上（周期 33.3ms，仅 1ms 空隙） |
| Present → 上屏 vblank | ≈ +6.5 ms | `fs_sync − t_pcall = −1.84ms` ⇒ 下一 vblank |
| 合计 record→photon | **≈ 81~82 ms** | real_at_present(75.6) + 上屏余量 |

关键事实：
1. **真帧固定在批内第 4 个 vblank（最后）**：批内 3 张插帧（时间上处于 N-1→N）必须先于真帧 N 显示
   ⇒ 批内固定 +25ms；
2. **producer 发布比真帧上屏早 ≈2.2~2.3 个批周期**：由 pub_age 38.5 + 批内偏移反推，
   publish(N) 大致发生在 real(N-2) 上屏前 ~11ms —— 即链路里还压着 1 个批周期的“前视”深度；
3. `[host] loop: period=33.33 prep=0.10 submit=33.03 present=32.22`：worker 提前完成 prep 后等下一批
   播完才交接（`[own] take=1.0ms`），acquire 也是等上一批释放后才做（pub_age 的 33ms 来源）。

### 19.3 可调的串并行/时点（下一阶段方向）
- **P1 相位与流水线深度（最大，潜在 −25~33ms）**：producer limiter 按自身上一拍 sleep（wait≈21ms）
  自由跑相，未锁到 consumer vblank 批格（pace 已发布 `qpc_period/qpc_phase`）。若把发布相位挪到
  “紧邻本批起点前”，可去掉 1 个批的前视；但批间空隙仅 ~1ms + 到 fib0 6.65ms ≈ 7.6ms，
  而 exec 8.37ms 必须挤进去 ⇒ 需配合 P2。
- **P2 插帧生成按帧切分（just-in-time）**：现一批 3 张插帧一次 Execute(8.37ms) 全做完才开播；
  若逐张生成（qExec 独立，与 present 并行），只需第一张在位即可开播，为 P1 创造空间。
- **P3 提前 acquire/prep（便宜）**：worker 在批 N 播放早期就 acquire/prep 批 N+1（CPU 0.1ms），
  present 相位不变；消除 take 1ms 与 exec 起动抖动。当前 worker 是“释放后才做”。
- **P4 生产者侧串行点（小收益）**：三流已并行（wall/sum 0.71）；剩下 ①等 `g_frame_fence`（游戏帧完成）才发编码，
  ②`g_copyq` join 等 DP/colour；可按流 fence 提前/解耦，或 consumer 按流提前 decode（col 已隐藏）。

## 20. 双卡链路串并行/时点优化 P3/P2/P1 + 复现台真实数据验证（2026-12-23）

### 20.1 P3：提前 acquire/prep + latest-wins 交接（已落地）
- `prep_slot.h` 新增 `take_newest()`：深度>1 时取**最新**已填槽，把更旧积压丢给调用方清理
  （`host_present_win.cpp`：ack `mv_seq` + `own_presenter_async_discard`；`MGPU_PF_LATEST=0` 回退 FIFO）。
- `own_presenter_win.cpp`：新增 `own_presenter_async_discard()`（不呈现、保留 execFv）；
  `acquire()` 增加 exec-pending 跳过（被 discard 的槽在 qExec 完成前不复用）。
- `host_pipeline_win.cpp` `stage_capture_packet`：acquire 失败的空转 `Sleep(0)` → `pace_until_ns(+0.8ms)`
  （depth=2 时 worker 会在上一批呈现期间等下一个 publication；原热转实测 ~95 万次/秒吃满一核，现 ~850 次/秒）。
- 脚本：复现台 `run_stream_test_fr.bat` 与 2077 `cons_2077_inst.bat` 的 `MGPU_PF_DEPTH` 1→2。

### 20.2 复现台真实数据验证（`run_stream_test_fr_bg.bat`，12s，in=30/out=120/k=4）
| 指标 | depth1（改前） | depth2+FIFO | **depth2+latest（最终）** |
|---|---|---|---|
| pub_age (QPC 精确) | 17.7 ms | 9.8 ms | **2.5~2.9 ms** |
| wgc_cap（15.6ms 量化） | 50.4 ms | 42.4 | **34~35 ms** |
| real_at_present（15.6ms 量化） | 83.6 ms | **107.9（FIFO 老化 +24）** | **71~79 ms** |
| [own] take | 0.9 ms | 0.0 | **0.0** |
| worker 空转 | n=30/s（wait_room 阻塞） | ~95 万/s 热转 | **~850/s（0.8ms 精等）** |
| out / rpp / exit | 120 / 1.00 / 0 | 120 / 1.00 / 0 | **120 / 1.00 / 0**（DEVICE=0） |

- 结论：depth=2 单独用 FIFO 会把显示相位拖后一批（验证了旧注释），**latest-wins 把它纠正回来**并拿到
  "上一批呈现期间完成下一批 acquire/prep" 的收益：发布→取帧 17.7→~2.6ms，取帧等待归零，lat 改善一个量化档以上。
  注：`real_at_present` 用 GetTickCount(15.6ms) 量化，小改动分辨率不足，主要看 pub_age/take。

### 20.3 P2（插帧逐帧生成）—— 已存在，确认启用
`MGPU_OWN_STREAM_EXEC=1`（脚本默认开）：`own_presenter_execute` 把每张插帧记录到独立命令列表
（L0=bList，其余 `aSlots.oList[i]`），`async_submit_stream` 逐条提交并各自 Signal `outFv[i]`；
present 循环里第 i 张只等 `outFv[i]`（`own_presenter_win.cpp:2577/2683`）→ 已在按帧 just-in-time，无需新改。

### 20.4 P1（producer 发布相位对齐）—— 已实现但默认关闭
- 改动（`src/transport/xm_producer_win.cpp`）：env `MGPU_LIM_PHASE=1` + `MGPU_LIM_PHASE_LEAD_US`（默认 8000）：
  用 consumer 写入 `sync->presented_qpc`（每批末 QPC raw）换算 µs，目标 `presented_us + tick − lead`，
  覆盖 limiter 的 wait_until（只延后不提前，锚点过期/超 1.6·tick 则忽略）；带 `[lim-phase]` 1Hz 调试打印（仅 env 开时）。
- 复现台实测：P3+latest 之后相位其实已自然贴近 JIT（`cs_ready − 批边界 = −7.9ms`、`fib0 − 边界 = +7.7ms`），
  lead=8/14/20ms 强制对齐没有可靠收益（lead 过小会漏 vblank，lat 变差），故**默认不启用**，保留为可调实验开关。

### 20.5 部署
- 重建并部署 `xess_mfg_producer.dll`（→bin 与 CP2077 bin\x64）与 `mgpu_vrr_host.exe`（→bin）；preflight `RESULT: OK`。
- 2077 复测脚本已切到 `MGPU_PF_DEPTH=2`（其余不变）；可先跑 `run_2077_inst_fr.bat` 看真机 pub_age/lat/`[own] take`/`exit`。

### 20.6 2077 真机 fr（depth2+latest）结果分析（2026-12-23，logs\inst2077_fr）
| 指标 | 旧 depth1 | 新 depth2+latest |
|---|---|---|
| pub_age mean | 38.48 ms | **23.75 ms（−14.7）** |
| lat wgc_cap | 42.4 | **25.0** |
| lat real_at_present | 75.6 | **83.3（+7.7，量化 15.6ms）** |
| col dec | 2.32 ms | 5.91 ms（decode 与呈现 GPU 重叠→争用） |
| join col_skew | −3.33 | −7.06 |
| pres exec | 8.37 | 8.80 |
| present p50 | 32.38 | 33.33（batch 间隙 0.92→0.02ms） |
| real-present spacing max | 43.3 ms | **34.8 ms（更稳）** |
| pf hit/miss | 1773/3 | 1748/28（fwait 47812） |
| out/rpp/exit | 120/1.00/0 | 120/1.00/0，DEVICE=0 |

轨迹（flip/pacing 对齐）：旧 `ready−B=−0.01ms`（Execute 在边界提交）；新 `ready−B=−20.1ms`
（在上一批呈现期间提交）→ 发布相位整体**提前了约 6ms**（publish ≈ B−44.8 vs 旧 B−38.5），
而真帧固定在该批第 4 个 vblank（realret−B 32.4→33.3），所以 **publish→上屏反而 +7ms**。
根因：2077 上发布→槽 fence 完成（Δfence）≈24ms（编码要等游戏帧 GPU 完成）；新相位把发布放得离目标批更早，
帧到手后在队列里等边界 ~21ms。这正是 P1 要做的：**把发布推迟到"下一个还赶得上的批边界 − lead"**
（lead ≈ Δfence 24 + 轮询/准备 ~2 + 余量 ≈ 27~28ms）。

已修正 `xm_producer_win.cpp` 的 P1 目标公式（`target = presented + n·tick − lead`，n 取使 target>now 的最小整数；
lead 上限放宽到 40ms、默认 28ms）并重编部署 producer DLL；`run_2077_inst_fr_p1.bat` 已设 lead=28000。
预期：publish→上屏 ≈ 28 + 39.8 ≈ 68ms（比旧 77 好 ~9ms、比当前新相位 85 好 ~17ms）；
若出现 rpp>1/漏 vblank 说明 lead 太紧，可把 `MGPU_LIM_PHASE_LEAD_US` 调到 30000~31000 复试。

### 20.7 2077 真机 fr_p1（P1 lead=28ms）结果（2026-12-23）
| 指标 | 旧 depth1 | depth2+latest | **depth2+latest+P1(28ms)** |
|---|---|---|---|
| real_at_present | 75.6 ms | 83.3 | **68.6 ms** |
| wgc_cap | 42.4 | 25.0 | 25.3 |
| pub_age | 38.48 | 23.75 | **22.83** |
| 推算 publish→真帧 Present 返回 | 70.9 ms | 78.0 | **61.2 ms** |
| ready−B / fib0−B / realret−B | −0.01 / 6.72 / 32.39 | −20.08 / 7.71 / 33.29 | **−5.56 / 6.94 / 33.21** |
| enc mv/dp/col / wall / sum | 3.21/0.65/2.34 / 4.30 / 6.20 | 3.34/0.68/2.52 / 4.52 / 6.54 | 3.08/0.65/2.28 / 4.26 / 6.01 |
| bytes mv/dp/col | 8.41/3.03/13.30 | 8.68/3.10/13.66 | 7.97/3.00/13.19 |
| col dec / col_tail | 2.32 / −1.14 | 5.91 / −1.16 | 5.75 / −1.07（并发但被隐藏） |
| pf hit/miss | 1773/3 | 1748/28 | 1746/26（99.6%+） |
| out / rpp / exit / DEVICE | 120 / 1.00 / 0 / 0 | 同 | **120.1 / 1.00 / 0 / 0**，pair 100% |
| present p50 / p95 | 32.38 / 33.64 | 33.33 / 33.55 | 33.30 / **34.75** |

- P1（目标=下一个赶得上的批边界 − 28ms）生效：ready−B 从 −20ms 收到 −5.6ms；publish→Present 返回 78→61ms（比旧 depth1 好 ~10ms）。
- 代价：`present p95 34.75`（个别批多 ~1.4ms）、1s 输入率在 29~31 间小幅抖动（相位锚点跟随 presented_qpc 抖动）；无丢帧（`[pf-latest]` 无 superseded）、pair strict 100%。
- 余量：ready−B 还有 −5.6ms 空间 → 可把 lead 从 28ms 降到 ~24ms 再省 ~4ms（新增 `run_2077_inst_fr_p1b.bat`，lead=24000；盯 rpp/`[pf-latest]`/漏 vblank）。

### 20.8 2077 真机 fr_p1b（P1 lead=24ms）结果（2026-12-23）
| 指标 | fr_p1 (lead 28) | **fr_p1b (lead 24)** |
|---|---|---|
| real_at_present | 68.6 ms | **68.5 ms** |
| wgc_cap | 25.3 | **23.7** |
| pub_age | 22.83 | 22.97 |
| present p50 / p95 | 33.30 / 34.75 | 33.31 / **34.07** |
| ready−B p50（范围） | −5.56（−13.9~−0.01） | −4.55（−15.4~−0.01） |
| real spacing max / n>36 | 37.72 / 2 | 40.15 / 4 |
| pf hit/miss | 1746/26 | **1751/18** |
| enc mv/dp/col，wall/sum | 3.08/0.65/2.28，4.26/6.01 | 3.24/0.68/2.32，4.29/6.24 |
| bytes mv/dp/col | 7.97/3.00/13.19 | 8.19/2.97/13.19 |
| out / rpp / exit / DEVICE | 120.1 / 1.00 / 0 / 0 | 120.0 / 1.00 / 0 / 0 |
| pair strict / `[pf-latest]` 丢弃 | 100% / 0 | 100% / 0 |

- lead 24ms 与 28ms 的**实际显示延迟相同**（real_at_present 68.5/68.6 在 15.6ms 量化内相等），但 p1b 的 `present p95`（34.07 vs 34.75）、`wgc_cap`、`pf miss` 略好；代价是 1s 内 4 帧 real spacing >36ms（p1 为 2 帧）——属噪声量级。
- `ready−B` 分布仍从 −16ms 到 −0.01ms（Δfence 抖动 + 轮询），已接近边界；继续减小 lead 有漏批风险（`[pf-latest]` 目前 0 丢弃）。
- 结论：**fr/m3 默认改用 P1（`MGPU_LIM_PHASE=1`，`LEAD_US=26000`，取 24~28 中点）**；`run_2077_inst_fr.bat` / `run_2077_inst_m3.bat` 已写入该 env（`fr_p1`/`fr_p1b` 保留做 A/B）。
- 后续可做 P1.1：自适应 lead（consumer 把 pub_age 写回 DfSync，producer 用实测 Δfence p50 + prep + 2ms 作 lead），可进一步压缩 ready 余量又不冒漏批风险。

### 20.9 2077 真机 m3（OWN_MAXLAT=3 + depth2/latest + P1 lead=26ms）结果（2026-12-23）
| 指标 | fr_p1(28) | fr_p1b(24) | **m3(lead26, MAXLAT=3)** |
|---|---|---|---|
| real_at_present | 68.6 | 68.5 | **64.0 ms** |
| wgc_cap | 25.3 | 23.7 | 26.7 |
| pub_age | 22.83 | 22.97 | 22.80 |
| present p50 / p95 | 33.30 / 34.75 | 33.31 / 34.07 | 33.33 / 33.84 |
| ready−B p50（min） | −5.56（−13.9） | −4.55（−15.4） | −10.47（−33.0） |
| real spacing max / n>36 | 37.7 / 2 | 40.2 / 4 | **52.8 / 3** |
| prep dec+up2 mean / max | 0.00 / 0.00 | 0.00 / 0.00 | **0.25 / 7.53** |
| pf hit/miss | 1746/26 | 1751/18 | 1744/24 |
| enc mv/dp/col，wall/sum | 3.08/0.65/2.28，4.26/6.01 | 3.24/0.68/2.32，4.29/6.24 | 3.24/0.64/2.32，4.29/6.20 |
| bytes mv/dp/col | 7.97/3.00/13.19 | 8.19/2.97/13.19 | 8.06/2.87/13.08 |
| out / rpp / exit / DEVICE | 120.1/1.00/0/0 | 120.0/1.00/0/0 | 120.0/1.00/0/0 |
| pair strict / `[pf-latest]` 丢弃 | 100% / 0 | 100% / 0 | 100% / 0 |

- m3（呈现队列更浅 MAXLAT=3）`real_at_present` 最好（64.0），但抖动更大：ready−B 分布更宽（min −33ms）、
  出现一次 52.8ms 的 real-present 间距尖峰、`prep dec+up2` 有 miss 落到同步解码（max 7.53ms）、col dec 6.04。
  吞吐仍 120.0/rpp 1.00/无丢批/无 DEVICE，说明属“轻微更易受系统抖动影响”而非坏掉。
- 建议：默认仍用 **fr（MAXLAT=4）** 作为稳态配置；m3 可作为更低延迟档（-4ms 级），若用建议配 P1.1 自适应 lead 减抖动。

## 21. P1.1：lead 自适应（consumer 反馈 pub_age → producer 动态 lead，2026-12-23）
- `third_party/mgpu_shared/mgpu_shared.h`：`DfSync` 尾部追加 `phase_pub_age_p50_us / phase_pub_age_n / phase_gen / phase_pad`
  （追加字段、不改旧偏移；producer DLL 与 vrr_host 同步重编）。
- consumer（`host_colour_stream_win.cpp` `StreamColourSource::acquire`）：把最近 32 帧 `pub_age`（publish→acquire，≈Δfence+poll）
  的中位写入上述字段（先写字段、MemoryBarrier、再 ++gen）。
- producer（`xm_producer_win.cpp` P1 块）：
  - `MGPU_LIM_PHASE_LEAD_US>0` → 固定 lead（A/B 用）；否则**自适应**：
    `want = clamp(pub_age_p50 + MGPU_LIM_PHASE_MARGIN_US(默认 3000), 6ms, min(tick−3ms, 40ms))`；
    lead 状态斜率限幅 **±80µs/帧**（≈2.4ms/s）；未收到反馈时回落 `min(28ms, tick−3ms)`；
  - `[lim-phase]` 日志（5s 一次）打印 `lead=..(adp) p50=.. target_d=.. nat_d=.. tick=..`。
- 复现台验证（depth2+latest+P1 自适应）：`p50=2892us → lead 从默认 28ms 斜降到 6.3ms（夹到下限 6ms）`，
  `out=120 / rpp=1.00 / exit=0 / DEVICE=0`，无丢批；证明闭环与夹紧工作正常。
- 脚本：`run_2077_inst_fr.bat` / `run_2077_inst_m3.bat` 改为只设 `MGPU_LIM_PHASE=1`（自适应 lead）；
  `fr_p1`(28ms) / `fr_p1b`(24ms) 保留固定 lead 做 A/B。preflight OK。
- 预期真机：lead 从 26ms 自动落到 `pub_age_p50+3ms`（≈25~26ms，场景轻时更小），
  不需手工按环境/场景/帧率改 lead；k 变化时上限随 tick 自动收缩（k=3 → ≤22ms）。

### 21.1 重要更正：2077 走的是 reflex 等待路径，P1 之前从未在真机生效（2026-12-23）
分析 adaptive fr 日志发现：producer log 里**没有任何 `[lim-phase]` 行**，且 `prod` 启动行是
`PACE=1(reflex)`（harness 是 `PACE=1(pre)`）。原因：游戏目录 `bin\x64\mgpu_shim.ini` 写死
`MGPU_LIM_WAIT_PHASE=reflex` → 限帧等待发生在游戏线程 `MgpuProducerReflexSleep`（D3D_Sleep），
而我们 P1 只加在 `api_present` 的 non-reflex 分支 → **2077 的 fr/fr_p1/fr_p1b/自适应 几轮里 P1 都没运行**，
那些 68.5/68.6/69.2/83.3 差异只是 run 间相位噪声。

修正：把 P1/P1.1 抽成公共 `lim_phase_lead_us()` + `lim_phase_apply()`，**两条等待路径都调用**：
- `pre`：`extra_off=0`（target = 发布时刻）；
- `reflex`：`extra_off = EMA(g_last_pub_us − g_last_wake_us)`（wake→publish 实测偏移，
  `g_last_pub_us` 在 publish_frame 写，`g_last_wake_us` 在 ReflexSleep 醒来写），
  target = 唤醒时刻 = 下一个可赶上的批边界 − (lead+eff)；
- 日志 `[lim-phase:pre]` / `[lim-phase:reflex] lead=.. eff=.. p50=.. target_d=..`（5s 一次）。
已重编部署 producer DLL（preflight OK），harness（pre 路径）验证 `lead=6000 p50=2891`、out=120/rpp=1.00/exit=0。
**需重新跑 2077 fr 才真正检验 P1**（看 producer log 是否出现 `[lim-phase:reflex]`，
`ready−B` 是否从当前 ~−5.9ms 收到接近 0 / publish 相位是否后移）。

### 21.2 P1 进 reflex 实测与问题定位（2026-12-23，logs\inst2077_fr）
- P1 确实进了 reflex 路径（日志出现 `[lim-phase:reflex] lead=25.6ms eff=27.0ms p50=22.6ms`），
  但结果：`ready−B p50 −5.9 → −15.5ms`（提交提前了 ~10ms）、`real_at_present 69.2 → 76.6ms`（变差，量化 15.6ms 但也与 −10ms 相符）、
  其余正常（out 120/rpp 1.00/exit 0/无丢批/pair 100%、wgc_cap 24.0）。
- 根因：自适应 lead 用了 `pub_age_p50 + margin` 当 Δfence，但 **depth2+latest 下 pub_age = acquire−publish 被 worker 排队污染**
  （frame fence 完成时 worker 可能还在等 room/轮询），实际 Δfence 远小于 22.6ms → lead 过估 ~12ms → 发布过早、白等。
- 尝试改成"闭环反馈实际提交提前量 obs=批起点−readyUs"（DfSync 加 `phase_ready_lead_p50_us`，
  host_present 在批末写 32 批中位；producer `lead ← lead − (obs−2ms)/2`，并允许 target 覆盖 natural 双向调整）：
  复现台里 `lead` 被拉到下限 4ms 但 `obs` 仍 ~8~9ms 不动 → target 覆盖没有真正改变发布时刻（待查：
  `lim_wait_interruptible` 内重算/或 pre/reflex 的 target 边界映射与 pacing trace 的 present_begin 差一个偏移）。
- 为避免回归：**fr/m3 脚本已暂时去掉 `MGPU_LIM_PHASE`（回到已验证稳定的 P3+latest，real 68~69ms）**；
  P1 代码保留在 env 开关后（`MGPU_LIM_PHASE=1`），待查清 target 覆盖链路后再上真机。

### 21.3 P1 调试（复现台，绝对 QPC 对齐）：target 生效但闭环量测有整批偏移
- 加 `[phase-dbg] enter/after/tgt/wait/pub_prev/tick`（绝对 QPC µs）与 consumer `pacing_trace.present_begin_us` 同钟对齐：
  `after == tgt`（override 生效）；稳态 `tgt` 落在批边界前 ~4.2ms（= lead），证明 target 计算和等待路径没问题。
- 但 ready−B 直方图出现**整批分叉**：多数批 −32.3ms（提前一整批入队）、少数 −0.1~−1.7ms。
  原因：lead=4ms 低于 `Δfence+prep+δ` 最小需求 → 偶尔 ready 落在边界之后，presenter take 阻塞后
  整批相位后移一格；此后 `obs = 批起点 − readyUs` 量到的是“相对错位后的边界”，反馈失真，lead 被越推越低（4ms 地板）。
- 结论：**直接对 `obs` 做闭环在“跨批错位”时不可靠**；正确做法是先精确测 Δfence（publish→槽 fence 完成，
  需要独立探针/同钟时间戳，不能再用 pub_age 或被 worker 排队污染的 acquire 时刻），令 lead = Δfence_p50 + prep + margin，
  并保证 lead 下限 ≥ 最小需求（如 8~10ms）。P1 暂时保持 env 关闭（`MGPU_LIM_PHASE` 不设），部署回到 P3+latest 稳定态。

## 22. P1.1 v2：独立 fence 探针测 Δfence + lead 自适应（2026-12-23，复现台已验证）
- consumer 起独立 `fence_probe_loop` 线程（`host_run_win.cpp`，`MGPU_FENCE_PROBE=0` 可关）：
  每 ~0.5ms 扫环里最新 publication，等其槽 fence 完成 → 记 `完成时刻(qpc_us) − fm.qpc_us`（=Δfence，无 worker 排队污染），
  32 帧 p50/p90 写 DfSync 新字段 `phase_fence_p50_us/p90_us/n/gen`。
- producer `lim_phase_lead_us`：自适应 lead = `clamp(Δfence_p50 + MGPU_LIM_PHASE_MARGIN_US(默认 3000µs), 下限 6000, 上限 min(tick−3ms,40ms))`，
  斜率 ±80µs/帧；`MGPU_LIM_PHASE_LEAD_US>0` 仍走固定值 A/B。同钟单位（QPC µs）跨进程一致。
- 复现台（depth2+latest+P1 自适应）：探针 `p50≈2.43~2.47ms / p90≈2.7ms`；lead 自动=6000（下限）；
  `ready−B` last-half **p50 −1.81ms（min −5.15, max −0.74），单峰同簇（无 −32ms 分叉）**，
  `out=120.0/rpp=1.00/exit=0`，present 33.29/33.56；闭环正常。
- 脚本：`run_2077_inst_fr.bat` / `run_2077_inst_m3.bat` 重新启用 `MGPU_LIM_PHASE=1`（自适应 lead）；
  `fr_p1`/`fr_p1b` 保留固定 lead 对照。部署 producer DLL + vrr_host（preflight OK）。
- 期待 2077：探针会量出真机 Δfence（≈ 游戏帧 GPU 尾 + 编码 4.2ms），lead 自动贴合；`real_at_present` 应≤68ms 且 ready−B 收敛到 −1~−3ms。

### 22.1 2077 fr（P1.1 v2 首测）与 nstep=0 修正
- 2077 真机 fence 探针给出 **Δfence ≈ 22.0~22.5ms**（fp90 22.5~24.2ms），wake→publish EMA = eff−lead ≈ 10ms；
  lead 自适应落到 ~25ms（=22+3），eff≈35ms。
- 但本轮 `ready−B p50 = −24.3ms`（cluster −25~−30），`real_at_present 84.2ms`（变差）：
  原因：`presented_qpc` 实际约等于**即将到来的批边界本身**（不是上一批），而 target 公式强制 `nstep≥1`
  （boundaries = presented + n·tick, n≥1）→ target 永远算到下一个边界，等于整体晚一拍/早一拍错位。
- 修正：允许 `nstep=0` —— 当 `now+lead_eff ≤ presented_us` 时 `target = presented_us − lead_eff`（对齐当前即将到来的边界）；
  否则取最小 n。复现台复测：`ready−B last-half p50 −1.80ms（−5.56~−0.71，单峰）`、
  `[lim-phase:pre] lead=6000 p50(Δfence)=2.41~2.50 fp90=2.6~3.5`、out=120/rpp=1.00/exit=0（恢复）。
- 已部署 producer DLL + preflight OK；fr/m3 脚本仍带 `MGPU_LIM_PHASE=1`。待 2077 重跑验证
  （预期 `ready−B ≈ −1~−3ms`、`real_at_present` 应明显低于 68~69 的旧最好值）。

### 22.2 nstep=0 后 2077 fr 复测（2026-12-23）与下一步精确对齐
- 探针 Δfence p50=20.8~23.2ms（fp90 21.8~24.1ms）；lead 自适应 ≈24~26ms；但日志 `eff==lead` → **wake→publish 偏移 EMA 归零**（上轮为 +10ms，现丢失：
  `g_last_wake_us` 可能被同帧后一次的 ReflexSleep 覆盖，导致 `pub>=wake` 不成立 → EMA 不更新/为 0）。
- 结果：`ready−B p50 −13.94`（cluster −15~−20，上轮 nstep=1 时为 −24.3，无 P1 稳定轮为 −4.5~−5.9）、
  `real_at_present 75.6ms`（仍差于无 P1 的 68.5~69.2），其余正常（120/rpp1.00/exit0/无丢批/pair 100%/spacing max 41.5 n>36:1）。
- 结论：公式里 `eff = lead + off` 的 `off`（wake→publish）不可靠，必须精确量出来；已在 reflex 路径加同钟绝对时间日志
  `[phase-dbgR] now/after/tgt/wait/wake_prev/pub_prev/tick`（1Hz），下次 2077 fr 可直接与 consumer pacing 的
  `present_begin_us`（同 QPC µs）离线对齐，得到真实的 wake→publish、publish→boundary，再锁定 lead/eff 公式。

## 23. 放弃 P1；当前稳定配置的输入延迟完整拆解（2026-12-23）
- P1 结论：4 轮真机（无 P1 68.5~69.2ms vs 带 P1 75.6~84.2ms）未能改善；根因是 2077 reflex 路径下
  wake→publish 偏移不稳定（0~10ms 漂移），lead/eff 模型难稳住；**决定放弃 P1**，脚本不再设 `MGPU_LIM_PHASE`。
  保留代码/探针（env 关闭；`[phase-dbgR]`/fence 探针仅诊断用）。
- 当前稳定配置 = P3 latest-wins（depth2 + take_newest/discard + CP2077 队列 HIGH）+ 三流 v3 编解码。

### 23.1 延迟账本（取 no-P1 干净轮 logs\inst2077_fr_old_20261223_045007；单位 ms）
| 段 | 数值 | 来源/说明 |
|---|---|---|
| record → publish（meta 写出） | ≈ 4 | `wgc_cap 27.1 − pub_age 22.9`（15.6ms 量化，粗） |
| publish → 槽 fence 完成（Δfence） | **22.3~22.9** | fence 探针 p50 22.3 / pub_age 22.9；= 游戏帧 GPU 尾（g_frame_fence，~18）+ 我们的编码 wall 4.3 |
| fence 完成 → ready（acquire+prep CPU） | ≈ 0.3~1 | take=0，prep dec+up2=0（prefetch hit 99.7%） |
| ready → 批边界 B | **5.9** | `ready−B p50 −5.88`（相位余量；P1 想消的就是这段） |
| B → fib0/1/2/3 Present 调用 | 7.1 / 15.4 / 23.8 / **32.1** | 4 个 vblank 格；真帧固定第 4 个 |
| 真帧 Present 返回 | B+33.3 | present 本身 ≈1.2ms |
| Present 调用 → 实际 vblank 上屏 | ≈ +3.7 | `fs_sync−pcall=−4.64ms` ⇒ 下一 vblank |
| **record → 真帧上屏（photon）** | **≈ 69~73** | real_at_present 69.2（到 Present 返回）+ ~3.7 |

### 23.2 消费者侧（XeFG exec / 呈现）现状与剩余空间
- **XeFG exec 8.8ms GPU/批**（3 张插帧，~2.9ms/张）：stream-exec 逐帧提交+fence，fib0 只等第一张；执行起点在 ready（B−5.9）→ 第一张 ~B−3 就绪 < fib0(B+7.1) ⇒ **不在真帧关键路径**，只是 consumer GPU 负载（与 decode/呈现 copy 并发）。
- **colour decode 5.8ms**：与上一批呈现并发被拉长，但 `col_tail −1.1ms`、`prep dec+up2=0`、`take=0`、`pf hit 1747/1749` ⇒ **完全被 prefetch 隐藏，不占关键路径**。
- **呈现**：`pres copy+tag 0.4ms`、present p50 33.33/p95 34.13、rpp 1.00、real-present 间距 max 37.2（2 帧>36ms）。批次 tiling 4 vblank 无空隙。
- 结论：**消费者侧已基本无可压项**（exec/解码/copy 都不在关键路径或已很小）；真帧延迟主要由
  ①Δfence 22ms（游戏渲染尾 + 编码 4.3ms）②k=4 的 3 插帧窗口 25ms ③相位余量 ~6ms ④record→publish 4ms ⑤vblank 对齐 3.7ms 构成。
  要继续降只能：减编码（~1ms 级）、或降 k（需 40fps 供不到）、或游戏侧降渲染负载（降 Δfence）。

## 24. P1.2：reflex 路径 publish 相位 PLL（直接测被控量，2026-12-23）
- 观察：P1 的前几版都卡在"缺可靠观测量"（wake→publish 偏移 EMA 被多次 D3D_Sleep 打乱、pub_age/obs 被排队污染）。
  改法：**直接闭环 publish 相位本身**（`g_last_pub_us` 同钟可测、consumer 批边界 `presented_qpc` 同钟可测）：
  `lobs = wrap(pres_us − pub_us, tick)`（publish 比最近边界早多少；目标 = lead）；
  `err = wrap(lobs − lead, ±tick/2)`；`delta = clamp(err·0.4, ±2.5ms)`（±0.4ms 死区）；
  `target_wake = base(natural next) + delta`（积分由"唤醒即 commit"天然提供，PLL 不需要知道 wake→publish）。
- 实现区分两条路径：`tag==reflex`（2077）走 PLL；`tag==pre`（复现台）保留绝对目标 `边界−lead（nstep≥0）`。
- 复现台（pre）验证：`ready−B p50 −1.78ms（−5.4~−0.01，单峰）`、`lead=6000 fp50=2.4ms`、`out=120/rpp=1.00/exit=0`（恢复稳定）。
- 已部署 producer DLL（+vrr_host 保留 fence 探针/feedback 字段），fr/m3 脚本重新带 `MGPU_LIM_PHASE=1`。
  待 2077 真机验证：看 `[lim-phase:reflex] lead=.. fp50=Δfence lobs=.. err=.. delta=..`：
  lobs 应收敛到 lead（≈Δfence+3ms≈25ms）、err→0、`ready−B` 应从 −5.9 收到 −1~−3ms、
  `real_at_present` 应 < 68.5ms；若 lobs/err 发散或丢批则回退（去掉环境变量即可回到 P3+latest）。

## 25. 本轮收尾总结（2026-12-23）：延迟优化定版 + 长跑脚本 + 交接

### 25.1 本轮净结果（2077，4K DLAA + FG，k=4，30fps→120Hz）
| 维度 | 起点(本轮初) | 终点(当前) |
|---|---|---|
| 三流码流 | 44.8 MB/帧 (colour 23.7/MV 12.3/dp 8.6) | **~24.4 MB/帧** (colour ~13.2/MV ~8.3/dp ~3.0；**−46%**) |
| 编码 GPU | mv 4.3 + dp 3.5 + colour 4.7 ≈ 13.5ms 工作量 | **sum 6.0~6.4ms / wall 4.2ms**（三队列并行 0.7） |
| 解码 | col dec 5.2ms、prefetch miss 117 | **col dec ~5.8ms 但完全隐藏**（prep dec=0、col_tail −1.1ms、pf hit 98.9~99.9%） |
| 呈现 | pub_age 38.5ms、ready−B −14~0ms、real-present 间距 max 43.3 | **pub_age ~22.9ms**；P1.2 PLL 后 **ready−B −2.6ms**、real_at_present **66.2ms**、间距 max 38.2（>36ms 4 帧） |
| 健康度 | — | `out=120.0 rpp=1.00 exit=0 DEVICE=0 pair 100%`、`[pf-latest]` 0 丢弃 |

本轮落地清单：colour/MV/depth 三流 v3 编解码（含 colour 去相关、depth 例外 17、MV 16bit lane）→ 残差缓存编码提速 34/39% → depth2+latest-wins 交接（`take_newest`/`async_discard`）→ producer 三队列 HIGH → 按帧 stream-exec（已有）→ P1.2 reflex publish 相位 PLL（独立 fence 探针测 Δfence + 直接锁 publish 相位）。
本轮否决/放弃：colour/MV 逐值例外模式（shared 原子直方图 +0.46ms/block 不划算）、tile 64×8/半 tile、depth mode0-only（+52~76% 字节）、P1 的 pub_age/obs/wake→publish-EMA 版本（观测量被污染/错位）、k=3（40×3 GPU 满载供不到 in≈36）。

### 25.2 长跑脚本（真机稳定性）
- **`run_2077_long.bat [秒]`**（默认 600s）：fr 配置（MAXLAT=4 + depth2/latest + P1.2 PLL），tag=`fr_long`，日志 `logs\inst2077_fr_long\`。
- **`run_2077_long_m3.bat [秒]`**：m3 配置（MAXLAT=3），tag=`m3_long`。
- 流程同 `run_2077_inst`：preflight → 启动游戏 → 进重场景（4K DLAA+FG ON）停 10s → 回窗口按键 → consumer 跑 N 秒 → 自动 summary。
- 长跑重点验收：`out_meas/rpp` 全程 1.00、`DEVICE_REMOVED_lines=0`、`pair strict 100%`、`[pf-latest]` 无丢弃/无 starve、`pub_age/ready−B/real_at_present` 尾部不恶化、`present p95`、`enc wall` 无持续尖峰、内存/句柄稳定（若需可加 10min 后手动检查任务管理器）。

### 25.3 下一阶段（新对话）
- **PBZ 真机测试** 与 **其他游戏真机**：沿用同一套 inst 脚本骨架（`run_2077_inst.bat` 可复制改 exe/窗口名与日志目录）与 `inst_2077_report.py`（preflight/summary 通用）；
- 先跑 no-P1（去掉 `MGPU_LIM_PHASE`）建立基线，再开 P1.2 对比 `ready−B/real_at_present`；
- 交接文档见 `74_ROUND_HANDOFF_DUALGPU_LATENCY_AND_NEXT.md`。
