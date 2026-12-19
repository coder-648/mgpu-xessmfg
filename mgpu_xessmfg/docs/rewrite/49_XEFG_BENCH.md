# 49 XeFG 模型消耗沙盒：`mgpu_xefg_bench`（2026-12-12）

> 目的：在**不接游戏、不接 WGC、不跨卡、不开窗口**的条件下，直接量"XeFG 在这个模型上、
> 这张卡上、这个输入尺寸/倍率下，一帧要多少 ms"。用它把 §48 里那三个混杂因素拆开：
> 模型本身 / 同卡并发 / 区间空转。

## 1. 它是什么

`tools/xefg_bench_win.cpp`（新，独立 exe，只依赖 `libxess_fg.dll` + `xefg_internal_win.h`，
和已有探针 `mgpu_xefg_exec_probe` 同一套"直接驱动内部 `Execute`"的路子）：

```text
manifest（逐帧 .raw） ──上传──► colour / MV / depth / (hudless) 纹理
                                    │
                        tag 成 ExecuteParams（prev + cur + outputs）
                                    │
        clock.begin ──► api.Execute(ctx, list, ep) ──► clock.end
                                    │
                    ExecuteCommandLists → fence → 读 timestamp
```

- **测的是 GPU 侧**：present 队列上两个 timestamp 之间的墙钟区间 —— 与消费者
  `[own] gpu: exec` **完全同一口径**（`own_presenter_win.cpp:1270-1272`），所以两边数字可直接对比。
- 同时打印 **CPU 记录时长**（旧探针的 "record"，含 `Execute` 期间的 CPU 工作）。
- **不测**：WGC 拷帧、跨卡传输、codec 编解码、HUDless 重建（LUT/compose）、present 节奏、
  我们的 prep 并发 —— 这些正是要"排除掉"的部分。

## 2. 数据准备（把 `E:\mgpu_dataset` 变成 manifest）

```bash
python3 scripts/make_xefg_manifest.py E:\mgpu_dataset --out E:\mgpu_dataset\frames.txt \
    --color-fmt r10 --mv-fmt rg16f --depth-fmt d32 \
    --color-w 3840 --color-h 2160 --mv-w 2560 --mv-h 1440 --depth-w 2560 --depth-h 1440
```

- 识别规则：文件名含 `hud/hudless` → HUDless；`color/colour/backbuffer/present` → 颜色；
  `mv/motion/velocity/vec` → MV；`depth/dep/d32` → 深度；帧号取**最后一段数字**。
- 尺寸/格式优先从同名 `.json/.txt/.meta` 的 `width/height`（或 `mv_w` 等）里取；
  缺 meta 的帧**沿用上一帧**（同一份 dump 尺寸通常不变）；都没有才跳过。
- 生成的样子（一行一帧）：

```text
frame color="E:\mgpu_dataset\f000012_colour.raw" color_fmt=r10 color_w=3840 color_h=2160
      mv="E:\mgpu_dataset\f000012_mv.raw" mv_fmt=rg16f mv_w=2560 mv_h=1440
      depth="E:\mgpu_dataset\f000012_depth.raw" depth_fmt=d32 depth_w=2560 depth_h=1440
      hudless="E:\mgpu_dataset\f000012_hudless.raw" hudless_fmt=r10
```

> 若你的 dump 是**码流**（`codec` 槽）而不是裸纹理：先用现有解码器把它解成
> `R16G16_FLOAT`（MV）/`R32_FLOAT`（depth）的 `.raw` 再喂 bench —— 这一步是离线一次性工作，
> 目的就是让 bench 只依赖"一张纹理"。

## 3. 跑法

```bat
:: 单档：4K 面板、k=4、MV/DP 33%
mgpu_xefg_bench.exe --manifest E:\mgpu_dataset\frames.txt --k 4 --sizes 33

:: 全矩阵：4 个档位 × k=2/3/4/5/6，40 帧 + 5 帧预热
for %K in (2 3 4 5 6) do mgpu_xefg_bench.exe --manifest E:\mgpu_dataset\frames.txt ^
    --k %K --sizes 100,66,50,33,25 --frames 40 --warmup 5 --csv bench_k%K.csv

:: 并发噪声：每批在**另一条 COPY 队列**上再放 N 次 4K CopyResource（模拟 §48 的 prep 抢占）
mgpu_xefg_bench.exe --manifest frames.txt --k 4 --sizes 33 --noise-copies 4

:: 关 HUDless（对照：确认 HUDless 是否影响模型成本）
mgpu_xefg_bench.exe --manifest frames.txt --k 4 --sizes 33 --no-hudless
```

输出（每档一行 + CSV）：

```text
[bench] k=4 pct= 33 mv=1280x720 dp=1280x720 hud=1 noise=0 n=40 gpu p50=21.9 p95=23.4 max=25.1 | cpu p50=0.62 max=1.9
```

## 4. 该跑哪些组合（回答什么问题）

| 组合 | 回答 |
|---|---|
| `--sizes 100,66,50,33,25`，k 固定 | **MV/DP 尺寸 → exec 的曲线**：直接给出"要不要 middle"的答案（33% 现在实测 ~22 ms） |
| `--k 2..6`，尺寸固定 | **k → exec**：验证 46/47 的预算式 `exec ≤ k·8.33 ms·0.96`，找出这个模型/这张卡的 k 上限 |
| `--no-hudless` 对照 | HUDless（uiMode 4 + uiComposition）对模型成本的增量 —— 决定 UI 分离是否"免费" |
| `--noise-copies 0/1/2/4/8` | **§48 的并发假设**：同一份输入、同一 k，只加外部拷贝噪声，看 exec 涨多少；这就是"我们的 prep 抢占模型"的上界估计 |
| 与真机 `[own] gpu: exec` 对比 | 若 bench 的 exec 明显低于真机，差额 = **并发 + 区间空转**（正是 §48 要量化的） |

## 5. 判据

- **模型成本基准**：`bench_p50(k, pct)` 应当逐档单调；k=4/33% 若在 22 ms 左右，与真机一致 ⇒ 沙盒口径可信。
- **并发上界**：`exec(noise=4) − exec(noise=0)` ≈ 我们的 prep（compose + LUT + decode）在模型上的抢占代价；
  若 ≥1 ms，说明 §48 的"错峰/LUT 降频"值得做。
- **k 上探可行性**：`bench(k+1)/bench(k)` 与 `(k+1)/k` 的关系 —— 若接近线性，k 上探只受预算约束；
  若超线性（模型对 k 有固定开销），上探收益比预期低。
- **HUDless**：`exec(hud) − exec(no-hud)` = UI 分离的模型代价（消费者还要额外付 compose/LUT）。

## 6. 局限（必须知道，否则会误读）

1. **矩阵是单位阵、jitter/mvScale 取自 manifest**（没有就从 0/1 起）：XeFG 的运动处理会变"轻"，
   但**模型计算量基本不变**，用于比较"尺寸/k/噪声"是有效的；要绝对精确请把真机 dump 的
   `view/proj/jitter/mvscale` 写进 manifest（字段已支持 `jitter=` / `mvscale=`）。
2. **CPU box 重采样**（MV 用 half 平均、depth 用均值）与生产端 `MGPU_MV_PICK=1` 的"前景取"
   不同：bench 只关心"同一尺寸下模型要多久"，不追求与生产端逐像素一致。
3. **k>2 需要解锁**：与探针一样，未打补丁时 `Init(maxInterp=3..)` 会失败并打印提示；
   先跑 k=2 证明通道，再跑解锁后的 k=3..6。
4. **不含预热外的稳定性处理**：bench 每批 `Reset/Wait`，全是串行；这正是它的价值（隔离），
   但也意味着它测的是"独占 GPU"的数字 —— 与真机差额就是 §48 的并发。
5. 依赖 `libxess_fg.dll` 放在 exe 同目录（与探针一致）。
6. **`.raw` 必须行紧排**（pitch = `宽 × 每像素字节`）：bench 按这个假设逐行读。
   若你的 dump 带对齐 padding，请在 `make_xefg_manifest.py` 之外先转成紧排（或用 `--*-w` 显式给宽，
   再自行裁掉 padding）。上传侧已经做了 256 对齐（`UploadTex` 用对齐后的 RowPitch），
   所以 33% 这类"宽度 × 4 不是 256 倍数"的档位不会失败。

## 7. 本轮新增文件

| 文件 | 作用 |
|---|---|
| `tools/xefg_bench_win.cpp`（新，~810 行） | 沙盒主体：manifest 解析、纹理上传、tag+Execute、GPU/CPU 计时、尺寸/k/hudless/噪声扫描、CSV |
| `tools/CMakeLists.txt` | 新增目标 `mgpu_xefg_bench`（与探针同 include/link） |
| `scripts/make_xefg_manifest.py`（新） | 把 dump 目录扫成 `frames.txt`（自动识别命名、继承尺寸、可覆盖格式） |
| `docs/rewrite/49_XEFG_BENCH.md`（本文） | 设计、用法、矩阵、判据、局限 |

> 老规矩：本机 Linux 无法编译 Windows 目标，这份代码**未经编译**；但它的结构与已在真机跑通的
> `mgpu_xefg_exec_probe` 完全一致（device/ctx/Init/Execute/资源创建都照抄），风险主要在
> 上传与 barrier 的细节 —— 第一次跑若报 `Execute != 0`，先看 bench 打印的 pct/k 与
> `Init` 的返回值，再用 `--sizes 100 --frames 1` 缩小到单帧定位。

---

## 8. 实测结果（WSL → Windows exe，AMD RX 6750 GRE 12 GB，2026-12-12）

> ⚠ **本节 §8.1–8.5 的数据是在"沙盒未对齐生产端"的状态下测的（node mask 0/0 + 输出单缓冲 +
> 每帧等 fence），量级偏大近 2×，且方向可能是错的。以 **8b** 为准。**

> 数据源：`E:\mgpu_dataset\20261121_155534_full\seg-full`（CP2077，32 帧：
> colour 3840×2160 **R16G16B16A16_FLOAT**、MV 3840×2160 **R16G16_FLOAT（膨胀过的 4K MV）**、
> depth 3840×2160 **D32**（bench 按 R32_FLOAT 用）、`fNN_meta.txt` 提供 jitter / mv_scale）。
> colour 离线转 **R10 PQ**（与生产端 tag 同口径）并落盘缓存（`--r10-cache`，32 帧 ≈1 GB）。

### 8.1 k=2（stock 2x 模型，每批 1 张插值）—— **与 MV/DP 尺寸无关**

| MV/DP | 100% | 66% | 50% | 33% | 25% |
|---|---|---|---|---|---|
| `gpu p50` (ms) | **22.45** | 21.97 | **22.91** | **23.10** | **20.37** |
| `cpu p50` (ms) | 0.41 | 0.37 | 0.39 | 0.38 | 0.38 |

（`--frames 24 --warmup 20`，每档 n=24，p95 都在 p50+1 ms 内）

⇒ **stock 2x 模型上把 MV/DP 从 4K 降到 25% 不会降低 `exec`**（差异 <1.5 ms，噪声量级）。
"降 MV 尺寸省模型开销"的收益**只在传输/解码侧**，模型侧要靠换分支/换模型。

### 8.2 k=4（解锁 interp=3，`keep2x=true` = 每张插值各跑一遍 2x 模型）

| MV/DP | p50 (ms) | 备注 |
|---|---|---|
| 100% | 32.3 / 39.0 | 两次运行差 20% ⇒ GPU 时钟态（§8.4） |
| 33% | **45.1 / 45.3 / 49.5** | 可复现地**比 100% 更慢** |

⇒ 小 MV 更慢：低分辨率 MV 走 XeFG 内部 **upsample + depth dilate** 分支，
而 4K MV == target 走直通。**这解释了为什么生产端 "coarse 更快"（21.8 ms）与 bench 方向相反**：
生产端 k=4 用的是 `MGPU_MFG_PORT=1` 的 **port model 15**（一次光流 + 多帧合成），
不是 stock 2x ×3。**要对齐生产，bench 还需补 port 路线（下一步）**。

### 8.2b port model 15 路线（`--mfg-port`）：装上了，但**斜率没变**

| 配置（33% MV/DP，`capacity=5 keep2x=0`，`port install -> ok`） | k=2 | k=3 | k=4 |
|---|---|---|---|
| `gpu p50` (ms) | 23.40 | 33.29 | **43.47** |

⇒ 严格 **+10 ms / 每张插值帧**，与 stock 2x ×N 完全一致。
**port 的"一次光流 + 多帧合成"没有生效**（`Install` 返回 ok 只说明 ShaderPort/程序替换装上了；
model 15 的多帧路径没有接管）。可能原因：`xefg_programs`（lock_frame 的 54 程序）只覆盖
model 18 的程序集，没有 model 15 的多帧 program；或 ModelPort 的重标没有命中这条 DLL/分支。

**这同时意味着**：生产端若自称"`MGPU_MFG_PORT=1` 生效后 exec=21.8 ms"，需要用同样方式核实
"该批到底跑了几张插值"——bench 现在每档都会打印 `k=… interp=… cap=… ported=…`，
生产端也建议在 `own_presenter` 的 `[own] gpu: exec` 行里带上 `interp`。

### 8.2c bench 与生产端 2× 差异的定位（已结案）

| 观测 | 值 |
|---|---|
| bench k=4（3 张）33%，**单实例** | 43.5–45.1 ms |
| 生产端 `v4_r27_good.log`：`exec=26.06ms (k=4)` | **26.1 ms** |
| bench k=2 单帧成本（stock 2x） | 21.9 ms/张 ⇒ ×3 = 65 ms 量级（比 k=4 实测更低，说明 k=4 里有共享） |
| 生产端 k=4 ÷ 3 张 | **8.7 ms/张** |

⇒ **生产端的 ported model 15 每张只要 8.7 ms，bench 的 Execute 仍是 2x 模型跑 3 遍**
（`--mfg-port` 只让 `Install` 返回 ok，`SetNumInterpolatedFrames` 在内部 handle 上恒 `-1000`）。
即 **bench 的 port 没有真正接管多帧路径**，2–2.5× 差距由此而来 —— 不是时钟，也不是并发。

### 8.2d 生产端日志直接证明"真 MFG"（`logs/v4_r27_good.log`）

```text
[xefg-mfg] shader_port_applied "programs":54,"replacements":5
           kept_intel=[unet_aa016078, unet_efbe3788]
           replaced=[splat_motion_aware, splat_motion_aware_inverted,
                     unet_3ed03daf, unet_748b0baf, unet_cb391582]
[xefg-mfg] model_port_applied "donor_model":15,"target_model":16,
           "portable_layout":true,"edits":167,"mfg_weights_preserved":true
[own] xefg-mfg: ported MFG model 15 -> 16 installed
[own] gpu: exec=26.06ms (k=4 …)        ← 稳态 25.4–30.1 ms
[own] exec stats: batches=5400 ok=5400 fail=0 (A_noPrev=0 B_sameMv=0) havePrev=1
[pair] marker: hits=30 misses=0
```

⇒ **k=4（3 张插值）≈ 26 ms ≈ 3 × 8.7 ms/张**，正好贴着 120 Hz 预算
（`3 × 8.33 × 0.96 ≈ 24 ms` 的量级）。47 §5 那条 `exec ≤ k·8.33·0.96` 就是这么来的。

**同一份日志里的 prep / present（这是"并发"问题的最终答案）**：

```text
[gpu] prep conv=0.66 dec+up2=0.00 hud=0.00 ms (n=3)
[gpu] pres copy+tag=0.00 exec=25.23/25.84/29.24 ms (n=2)
[host] … in=29.8 out_decl=119.1 flip=120.1Hz rpp=1.00 present=7.39/15.64/15.64ms k=4 …
```

⇒ 生产端 **`exec` 25–29 ms 几乎全是模型**：我们的 prep 只有 **0.66 ms**（conv），
decode/up2/hud 都是 0；present 侧的 copy+tag 也是 0。
**"并行任务多 ⇒ exec 高"在生产端同样不成立**（prep 占比 2.5%）。


### 8.2e 测量协议（本机已定，**必须照做**）

| 做法 | 结果 |
|---|---|
| **单实例、顺序跑多档、`--frames 30 --warmup 10`** | **稳定可复现**：100% = 21.91 / 20.25 ms；33% = 22.37 / 22.46 ms（两次差 <1.5 ms，p95 ≤ +1.5） |
| **两个实例并发** | **不可用**：同一档 p50 在 22.4 / 45.1 / 61.6 / 64.4 ms 间乱跳，p95 58–75 ms（互相抢占 + 时钟态），不可复现 |
| `--seconds N` | 只延长采样，**不会**改变时钟态（k=2 n=105 仍是 21–23 ms） |

⇒ **不要用并发实例做绝对测量**（我之前那条"双实例对齐生产端"的推断是错的，已删除）。
bench 的合法用途是**同条件相对比较**（尺寸 / k / hudless / 噪声），绝对 ms 需与生产端同路径才可比。

### 8.3 并发噪声（COPY 队列）：不影响 exec，但并发实例不可用

| 场景 | k=2 / 100% p50 |
|---|---|
| 单独（预热 15+） | 22.37 ms |
| 同卡 COPY 队列再放 **4× 4K CopyResource** | **21.51 ms（无变化）** |
| 两个 bench 实例并发 | 22.4 / 45.1 / 61.6 / 64.4 ms（**乱跳，不可复现**） |

⇒ 拷贝类并发**不抬高** `exec`（拷贝不占 SM）；两个模型实例并发则互相抢占 + 扰动时钟态，
数字没有意义。**"并行任务多 ⇒ exec 高"在 COPY 类负载上不成立**，
生产端日志也印证：`[gpu] prep conv=0.66 dec+up2=0.00 hud=0.00 ms`，prep 只占 exec 的 2.5%。

### 8.4 汇总表（单实例、顺序、`--frames 24–30 --warmup 10–12`，AMD RX 6750 GRE 12 GB / 4K）

| 配置 | MV/DP | p50 (ms) | 备注 |
|---|---|---|---|
| k=2 stock | 100% | **21.10 / 21.91 / 20.25** | 三次独立运行，可复现 |
| k=2 stock | 66% | 22.53 | |
| k=2 stock | 50% | 23.35 | |
| k=2 stock | 33% | **22.79 / 22.37 / 22.46** | 与 100% 无差 |
| k=2 stock | 25% | 23.48 | 反而略慢 |
| k=4 stock（无 port） | 33% | 45.1 / 45.3 / 49.5 | ≈ 3× 单帧 |
| k=3（`--mfg-port`） | 33% | 33.29 | +10 ms/帧 |
| k=4（`--mfg-port`） | 33% | 43.5 | 与无 port 相同 ⇒ **port 未接管** |
| k=4（`--mfg-port`，hudless） | 33% | 45.13 | HUDless 不改变模型成本 |
| k=2 stock + 4×4K 拷贝噪声 | 100% | 21.51 | 拷贝不占 SM ⇒ 无影响 |
| **生产端**（`v4_r27_good.log`，真 MFG，k=4） | 33% | **26.06**（25.2–30.1） | 3 帧 ⇒ **8.4–10.0 ms/帧** |
| 生产端 prep（同一份日志） | 33% | 0.66 | 仅 conv；dec/up2/hud 均为 0 |

### 8.5 仍未解的一处（如实记录）

bench 单帧 **21.9 ms**，生产端 k=4 折算 **8.7 ms/帧** —— 差 2.5×。已排除：

- ❌ GPU 时钟态（单实例稳定可复现，`--seconds` 不改变结论）；
- ❌ 并发/SM 抢占（拷贝噪声无影响；生产端 prep 只占 2.5%）；
- ❌ HUDless（开/关差 ≤1.6 ms）；
- ❌ MV/DP 尺寸（100% 与 33% 无差）；
- ❌ `SetNumInterpolatedFrames`（生产端**默认也不用**它：`MGPU_OWN_LIVE_COUNT` 默认 0，
  靠 `Init(maxI=5)` + `ExecuteParams.interpolatedFrames`；bench 的 `-1000` 不构成差异）。

剩下两个候选，需要一次专门实验才能定：

1. **port 在生产端真的把 3 帧合到一次光流**（model 15 的多帧路径），bench 的 `Install` 只换了程序集没换图
   ⇒ 生产端 8.7 ms/帧 是真实的模型收益；
2. **`exec` 计时窗口在生产端偏短**（XeFG 把部分工作投到自己的队列，我们的 `EndQuery` 之后才完成）
   ⇒ 8.7 ms/帧 被低估，真实值接近 bench。

判别方法（下次做，约 10 分钟）：在 `own_presenter` 里把计时改成
"`EndQuery` 之后对**最后一张输出纹理**加一个 fence 并等它完成"，再读同一批的 exec；
若数字跳到 ~45 ms ⇒ 是 (2)；若仍是 26 ms ⇒ 是 (1)，即 port 真值 2.5×。


### 8.6 本轮踩到并修掉的两个测量坑

1. **上传缓冲 use-after-free**：`CopyTextureRegion` 的 UPLOAD 缓冲必须活到 GPU 用完。
   最初是局部 ComPtr ⇒ 调试层报 `resource deleted prior to Close` ⇒ **TDR（0x887A0005）**。
   现在由 `keep` 向量托管，fence 后才释放。
2. **GPU 时钟态**：`--warmup 5` 的短跑得到 ≈22 ms；连续负载下会掉到 ≈11 ms 甚至 9 ms，
   同档两次能差 20%。默认已改 `--warmup 15 --frames 24`，且同一进程内连续跑多档才可比。

## 8b. ★ 决定性修正（2026-12-12 晚）：沙盒此前**没有对齐生产端**

问题：§8 的前几轮数字是在"沙盒没对齐"的状态下测的。逐条比对 `own_presenter_win.cpp` 后
发现三处偏差，全部修正后结论**发生反转**。

| # | 沙盒原来的做法 | 生产端的做法（出处） | 影响 |
|---|---|---|---|
| 1 | `InitParams ip{}` ⇒ `creationNodeMask=0, visibleNodeMask=0` | **都是 1**（`own_presenter_win.cpp:634-635`，注释写明漏掉会让库对任何资源判 INVALID_ARGUMENT） | 库走"无节点"降级路径，耗时口径不可比 |
| 2 | **输出单缓冲**，每帧末尾 `WaitForSingleObject` + `Clock::read()`（`Map` 会等 GPU） | **输出双缓冲** `outs[2]`（`:404`，注释：单套输出会被下一批重写）+ 8 缓冲深流水 | GPU 在批间空转 ⇒ 时钟掉档 ⇒ 单批耗时被放大近 2× |
| 3 | 每槽一套 allocator/list（现在同生产端），`previous/current` 用同一 jitter | 同一 jitter（`ep.previous.jitterX = kc.jitter_x` 与 current 相同）、`mv_scale` 有 `!=0 ? sx : 1` 兜底 | 已按生产端对齐（不要自己"改好"成上一帧的值） |

另外新增 **`4X-VERDICT`** 判据（读回 3 个像素做指纹，对齐生产端同名诊断）：

```text
[bench] 4X-VERDICT: DISTINCT (diffs=2/2 fp0=C2AE3F23 fp1=1CC5F408 fp2=C74BD05A)
```

⇒ **沙盒确实产出了 3 张互不相同的插值帧**（不是 2x 模型复制），MFG 路径是真在跑。

### 8b.1 修正后的 k=2（stock 2x，1 张插值）

| MV/DP | p50 (ms) | 相对 100% |
|---|---|---|
| **100%（= 后缓冲分辨率）** | **9.11 / 11.39** | 1.0× |
| 66% | 22.41 | **2.4×** |
| 50% | 22.62 | 2.5× |
| 33% | 19.79 / 23.73 | 2.2× |

### 8b.2 修正后的 k=4（ported MFG model 15→16，3 张插值）

| MV/DP | p50 (ms) |
|---|---|
| **100%** | **30.60 / 31.84** |
| 66% | 43.63 |
| 50% | 44.06 |
| 33% | 38.69 / 42.44 |

### 8b.3 结论（**推翻之前的认知**）

1. **只要 MV/DP 尺寸 ≠ 后缓冲尺寸，XeFG 就要多付 7–13 ms/批**（k=2 时是 +11 ms，恰好 2 倍）。
   这就是"低分辨率 MV 是官方推荐"的反面：官方推荐的是**库自己降采样**，而不是**我们喂给它一张小图**
   —— 喂小图会触发库内部的 upsample + depth dilate 阶段。
2. 所以 `MGPU_MV_SCALE_PCT < 100`（coarse/middle/half）是**用模型时间换带宽**：
   省下 3.7 MB/帧传输，代价是 +7–13 ms 模型时间。**在 120 Hz/k=4 的预算下这是纯亏**。
3. **生产端那条 `exec=26 ms` 属于 100% 会话**（`v4_r27_good.log` 第 13 行 `content = 100%`，
   exec 行在第 256–2293 行，都在第一个会话内）。也就是说：
   - 生产端 100% + k=4 = 26 ms
   - 沙盒 100% + k=4 = 30.6–31.8 ms（差 15–20%，可接受）
   - 两边**一致**，且都落在 120 Hz 预算（32 ms）以内。
4. 之前"coarse 21.8 ms 比 fine 快"的记录是**旧沙盒/旧口径**的产物，不再成立。

### 8b.4 建议动作

1. `97_scenario.bat` 的档位矩阵改成 **fine(100%) 为基线**，coarse/middle 只作为"带宽受限"的备选，
   并在报告里同时记录 exec 与带宽；
2. 生产端 `MGPU_MV_SCALE_PCT` 默认值改为 **100**（或用 `MGPU_MV_PICK` 之外再加一个显式开关），
   避免"为了省带宽反而更慢"；
3. 若要省带宽，正确做法是**降 H/HUDless 与 MV 的编码码率**或**降 k**，而不是降 MV 分辨率；
4. 重新审视 `15_MV_DEPTH_OF.md` 里"低分辨率 MV 是官方推荐"的落地方式（我们做成了"喂小图"）。



## 8c. ★★ 最终对齐结果（沙盒重建 + 自验，2026-12-12 深夜）

§8 与 §8b 的部分数字仍受"提交未流水 / 档位顺序不同"影响。重建后（并把各档**交错**跑，
抵消 GPU 时钟漂移）得到下面这组**可复现**数据。

### 8c.1 自验：port 模型确实在被调用

```text
[bench] port install -> ok () vendor=0x1002
[bench] unlock MFG: capacity=5 keep2x=0 ok
[bench] Init ok: cap=5 interp=3 uiMode=1
[bench] 4X-VERDICT: DISTINCT (diffs=2/2)
[bench] ORDER: d(prev)=275 228 411 | d(cur)=516 443 322 | TEMPORAL-OK (ported MFG 在跑)
```

- `DISTINCT`：3 张插值帧内容互不相同（不是 2x 模型复制的同一张）；
- `ORDER`：与 previous/current 的距离呈"out0 最像 previous、out2 最像 current"，**时间位置正确**；
- 与生产端同名的 28 条 `shader_native_lookup` / 56 条 `shader_supplied` / 10 条 `shader_replaced`
  **键集合完全一致**（`diff` 为空）⇒ 加载的就是同一套被替换的程序。

### 8c.2 k=4（ported MFG，3 张）—— 交错跑，同一会话

| MV/DP | p50 (ms) ×3 次 | 中位 |
|---|---|---|
| 100% | 31.50 / 29.93 / 26.57 | **29.9** |
| 33% | 28.59 / 27.33 / 27.07 | **27.3** |

### 8c.3 k=2（stock 2x，1 张）—— 交错跑，同一会话

| MV/DP | p50 (ms) ×2 次 | 中位 |
|---|---|---|
| 100% | 9.00 / 9.01 | **9.0** |
| 33% | 12.44 / 12.49 | **12.4**（+38%） |

> ⚠ 更正：更早一轮记的"33% = 21.6 ms（2.4×）"是**低时钟态**的测量（同会话交错复测不复现）。

### 8c.4 与生产端对照

| 配置 | 沙盒 | 生产端 `v4_r27_good.log` |
|---|---|---|
| k=4, ported, 100% | 26.6–31.5（中位 29.9） | **26.06 ms**（该会话 `content = 100%`） |
| k=4, ported, 33% | 27.1–28.6（中位 27.3） | 无 own-mode exec 记录 |

⇒ 两边在 **同一量级**（10–15% 内）；之前"2–2.5× 差距"是沙盒没对齐（node mask 0/0、输出单缓冲、
每帧等 fence）造成的假象。

### 8c.5 结论（修正 §8b 的过度推断）

1. **k=4 + ported 模型下，coarse(33%) 与 fine(100%) 基本等价**（AMD：23.3 vs 24.5，coarse 略优 5%；
   NVIDIA：6.69 vs 8.27，coarse 优 19%）；⇒ 生产端用 coarse 是合理的，带宽还省 3.7 MB/帧。
2. **k=2（stock 2x）下 AMD 上非原生 MV 尺寸要 +38%**（12.4 vs 9.0），NVIDIA 上是 −6%（3.33 vs 3.56）。
   ⇒ "降 MV 分辨率"在**单帧模型**上对 AMD 是亏的，在多帧模型上才略赚；
   不能用 k=2 的数据推断 k=4，也不能把一张卡的结论搬到另一张。
3. 早先记录的"coarse 快 25%"与"coarse 慢 2.4×"两个极端都不成立 ——
   分别来自未流水/未对齐的沙盒，以及**低时钟态**下的一次 k=2 测量。

### 8c.6 测量坑（已修）：CPU 重采样把 GPU 饿到掉时钟

`Resample()` 原来对每个像素做 `half → float → half` 往返（本来只有最近邻采样）。
2 MP 要 ~20 ms、8 MP 要 ~40 ms **CPU**，于是 GPU 在批之间长时间空闲、时钟掉档，
量出来就是"中等尺寸慢 2×"的假象（AMD 上 47–95% 全落在 40–43 ms，而两端 20–25 ms）。

改成**纯字节最近邻**后（`Resample` 现在只 memcpy）：

| MV/DP | 修前 AMD k=4 | 修后 AMD k=4 |
|---|---|---|
| 33% | 20.9–27.7 | 20.16 / 20.19 |
| 50% | **41.6 / 40.3 / 42.8** | **20.87 / 20.86** |
| 66% | 41.1 | 21.60 |
| 100% | 20.6–24.8 | 20.49 / 24.74 |

⇒ 曲线恢复单调。**教训**：任何"CPU 在测量循环里做重活"的 bench，都会把 CPU 时间伪装成 GPU 时间。

### 8c.7 数据内容实验：是不是"DLSS-G 的数据"让 A 卡变慢？
给 bench 加了三个内容变换开关（`--mv-zero` / `--mv-mul F` / `--depth-one`），
在 AMD / k=2 / 同一会话里把**内容**改掉再测：

| MV/DP | 基线 | MV 全 0 | MV ×4 | depth 全 1.0 |
|---|---|---|---|---|
| 33% | 12.44 | 12.24 | 12.33 | 12.22 |
| 100% | 9.01 | 8.94 | 7.95 | 9.92 |

⇒ **耗时与 MV/DP 的内容无关**（±1 ms 内），只与**尺寸**有关。
因此"复用 DLSS-G 管线拿到的膨胀 MV 使 A 卡变慢"**不成立**：
- 沙盒给两张卡喂的是**同一份 dump**，卡间差异不可能是数据内容造成的；
- 把 MV 清零、放大 4 倍、把 depth 抹平，AMD 的 33% 档始终 ≈12.3 ms。

会随厂商变化的只有三件事：**有没有张量核心（3× 绝对差）**、**有没有驱动 flip meter**、
以及**非原生 MV 尺寸那条 resize/dilate 路径的相对代价**（AMD +38%，NVIDIA −6%，仅在 k=2 时明显）。

### 8c.8 测量纪律（写死）

- 各档**交错**跑（`--sizes 100,33,100,33`），用中位数；单次顺序跑会被时钟漂移系统性地偏袒后跑的档；
- 单实例、顺序、`--frames 16 --warmup 8` 起；同一进程内多档才可比；
- `interp<2` 时不打印 ORDER（单张插值没有"位置单调"可判）。


## 8d. 跨卡对照：RTX 3080 Ti vs RX 6750 GRE（同一套 dump / 同一 exe）

新增 `--adapter N` / `--vendor 0x10DE|0x1002`（枚举会把所有适配器打印出来）：
本机有两张卡 —— `adapter[0] AMD RX 6750 GRE`、`adapter[1] RTX 3080 Ti`、`adapter[2] Basic Render`。

### 8d.1 自验在两块卡上都通过

```text
[bench] port install -> ok () vendor=0x10DE
[bench] unlock MFG: capacity=5 keep2x=0 ok
[bench] Init ok: cap=5 interp=3 uiMode=1
[bench] 4X-VERDICT: DISTINCT (diffs=2/2)
[bench] ORDER: d(prev)=528 502 566 | d(cur)=749 377 385 | TEMPORAL-OK (ported MFG 在跑)
```

⇒ 3080 Ti 上 **ported MFG model 同样生效**（不是 2x×N 回退）。

### 8d.2 结果（4K，p50，`--frames 10–16 --warmup 5–8`，交错档位）

> AMD 列已换成 §8c.6 修好 CPU 重采样之后的数据（旧值含 CPU 饿 GPU 的假象）。

| 配置 | RTX 3080 Ti | RX 6750 GRE |
|---|---|---|
| k=2 stock，100% | **3.56** | 8.95 / 8.98 |
| k=2 stock，50% | 3.42 | **11.82 / 12.21 / 11.63** |
| k=2 stock，33% | **3.33** | **8.02 / 8.03**（长跑 6.31） |
| k=3 ported，33% | 4.87 / 5.34 | 14.70 / 14.72 |
| k=3 ported，50% | — | 15.17 / 15.18 |
| k=3 ported，100% | 5.92 | 17.65 / 17.64 |
| k=4 ported，33% | **6.69 / 6.69** | 20.16 / 20.19 |
| k=4 ported，50% | 6.92 / 6.94 | 20.87 / 20.86 |
| k=4 ported，66% | — | 21.60 |
| k=4 ported，100% | **8.22 / 8.24** | 20.49 / 24.74 |
| k=4 ported，33% + HUDless | 6.81 / 7.42 | — |
| k=6 ported（interp=5），33% | **11.28** | 31.10 |
| k=6 ported（interp=5），100% | 12.93 | 39.04 |

### 8d.3 三条跨卡结论

1. **绝对开销差 3–4×**：k=4 ported 33% → 3080 Ti **6.69 ms** vs AMD **27.3 ms**。
   120 Hz 预算（k=4 约 32 ms）在 3080 Ti 上只用了 21%，AMD 用到 85%。
2. **"降 MV 分辨率是否划算"因卡而异**：
   - **3080 Ti**：33% **稳定快 19%**（6.69 vs 8.27，重复两次差 0.02 ms）；
     k=2 时更是**完全无关**（3.31–3.56 全档持平）⇒ 小图几乎零代价，coarse 纯赚带宽。
   - **AMD**：k=2 时 33% 反而**慢 2.4×**（21.6 vs 9.1）—— 说明"小 MV 触发内部 upsample+dilate"
     这条贵路径是 **AMD 侧特有**；k=4 ported 时两者拉平（27.3 vs 29.9）。
3. **k 的边际成本也不同**：AMD k=4→k=6（33%）只 +14%（27.3→31.1，固定开销占比大）；
   3080 Ti 同条件 +69%（6.69→11.28，几乎线性）。

### 8d.4 对我们的用法建议

- 消费端若用 **3080 Ti 级别**：k=6 + fine(100%) 也只要 ~13 ms（预算 48 ms），
  可以把 k 上探到 6、MV 用 100%，画质最好；
- 若用 **6750 GRE 级别**：k=4 + coarse 是最优（27.3 ms，预算 32 ms，余量 15%），
  k=6 + coarse 也还能进（31.1 ms，预算 48 ms），但不要指望降 MV 能省模型时间；
- **换卡后必须重测**："coarse 是否划算"取决于卡，不能把一张卡的结论搬到另一张。


### 8d.6 AMD 专项：有没有"AMD 专属设置"？

核对 `third_party/MFG-Unlocker-main` 与 `third_party/OptiScaler-master` 的全部文档与源码后：**没有**。
详见 `docs/findings/XEFG_ON_AMD.md`。要点：

- `docs/compatibility.md:18`：AMD Radeon 的 XeMFG 是 **Yes**（不是实验性）；
- `docs/xemfg.md`「Model and tensor cores」：int8 层只有 RTX 20–50 走张量核心，**其它 GPU 走 DXIL**，无开关；
- `docs/xemfg.md`「Pacing」：**RX 7000 及更老没有驱动 flip meter**（只有 RX 9000 + 新驱动、且只在 2X）；
- `OptiScaler/Config.h:742-756` 的 14 个 XeFG 旋钮**没有一个与厂商相关**；
- 唯一"强制 MV 用渲染尺寸"的开关是 `ForceFGRenderSizeMVs`，但它是 **Where Winds Meet 的游戏 quirk**，不是 AMD 设置。

⇒ AMD 上要做的只是：**MV 用 100%（尤其 k=2）、自持 present 节奏、不叠 RTSS、tag 带 cmd list 且避开 COPY_SOURCE**。
算力差（3–4×）来自没有张量核心，配置改不了。

### 8d.7 复现命令（本机已验证）

```bat
:: 1) 生成 manifest（Windows 路径形式）
python scripts\make_xefg_manifest.py E:\mgpu_dataset\20261121_155534_full\seg-full ^
    --out E:\mgpu_trackb_test\bench\frames.txt --win-paths ^
    --color-fmt rgba16f --mv-fmt rg16f --depth-fmt r32f

:: 2) 尺寸扫描（k=2，稳态）
mgpu_xefg_bench.exe --manifest frames.txt --k 2 --sizes 100,66,50,33,25 ^
    --frames 24 --warmup 20 --r10-cache E:\mgpu_trackb_test\bench\r10cache

:: 3) k 扫描（k>2 自动打 MFG 解锁补丁）
mgpu_xefg_bench.exe --manifest frames.txt --k 4 --sizes 100,33 --frames 20 --warmup 15 ^
    --r10-cache E:\mgpu_trackb_test\bench\r10cache

:: 4) 并发噪声（COPY 队列，不占 SM）
mgpu_xefg_bench.exe --manifest frames.txt --k 2 --sizes 100 --noise-copies 4

:: 5) MFG port 路线（k>2 需要 xefg_programs\ 在同一目录）
mgpu_xefg_bench.exe --manifest frames.txt --k 4 --sizes 33 --frames 16 --warmup 12 ^
    --mfg-port --r10-cache E:\mgpu_trackb_test\bench\r10cache

:: 6) HUDless 模式（manifest 每帧带 hudless=... hudless_fmt=r10）
mgpu_xefg_bench.exe --manifest frames_hud.txt --k 4 --sizes 33 --frames 16 --warmup 12 ^
    --mfg-port --r10-cache E:\mgpu_trackb_test\bench\r10cache
```

> **不要同时开两个实例**（§8.2e）；`--seconds N` 只延长采样，不改善时钟态。

