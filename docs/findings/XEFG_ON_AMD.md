# XeFG 在 AMD 卡上的注意事项（MFG-Unlocker / OptiScaler 交叉核对 + 实测）

> 结论先说：**两个项目都没有"AMD 专属开关"**。AMD 上 XeFG 开箱即用，
> 差别只有三条：没有张量核心加速、没有驱动 flip meter（RX 6000/7000）、
> 以及库内部某些路径在 AMD 上更贵（实测发现，文档未提）。

## 1. 文档里与 AMD 相关的全部条目

| 出处 | 原文要点 | 对我们的含义 |
|---|---|---|
| `MFG-Unlocker-main/docs/compatibility.md:18` | GPU 表：**AMD Radeon → XeMFG = Yes**（Intel Arc 才是 Experimental） | AMD 是**正式支持**路线，不是 hack |
| `docs/xemfg.md:133-140`「Model and tensor cores」 | "MFG Unlocker runs Intel's multi frame model on **any GPU** by default. … On RTX 20–50 the model's int8 layers run on the tensor cores … **Other GPUs, and any layer this does not cover, run as before**" | AMD 走 DXIL/INT8 的通用路径；**没有**额外配置能开加速 |
| `docs/xemfg.md:126-134`「Pacing」 | RX 9000 + Adrenalin 26.10.1+ 有驱动 flip meter，但**只在 2X**；**RX 7000 及更老没有驱动 flip meter**，全靠自建 flip queue；NVIDIA 也只有驱动报告支持时才用 | 我们的 6750 GRE = RX 6000 ⇒ `meter=0` 属**预期**，必须自持节奏 |
| `CHANGELOG.md:311`（V1.6.0） | "Lower XeMFG latency **without flip metering (AMD and Intel GPUs)**：pacing 不再按 XeFG 报的 GPU latency 扣住每帧" | 我们 `PRESENT_OWNER=1` 自定节奏 = 同一件事，方向正确 |
| `CHANGELOG.md:124-127`（V1.7.2） | OptiScaler 构建"**turns XeFG off instead of crashing in Crimson Desert on AMD while RTSS runs**" | AMD + RTSS/第三方 overlay 叠加会让 XeFG 崩 ⇒ 不要在 AMD 上叠 overlay |
| `OptiScaler-master/OptiScaler/Config.h:742-756` | XeFG 的 14 个旋钮（Dynamic MFG 5 个 + UIComposition / DepthInverted / JitteredMV / HighResMV / DebugView / ForceBorderless / OverrideInterpolationCount / IgnoreInitChecks / InterpolationCount） | **没有任何厂商相关项**，也没有 AMD 专属默认值 |
| `framegen/xefg/XeFG_Dx12.cpp:1585-1605` | 通用库 bug workaround：#45 tag 必须给 cmd list（`RV_UNTIL_NEXT_PRESENT` 下也检查）、#47 资源在 `COPY_SOURCE` 会崩、#48 hudless 状态变化要跳 10 帧、#50 depth 反相 | 与厂商无关，但**AMD 上更容易踩**（驱动行为差异），我们的 tag 路径应对齐这三条 |
| `XeFG_Dx12.cpp:593-595`（`IsLowResMV()` 闸门）+ `misc/GameConfigs.cpp:203-208` | 只有 `IsLowResMV() \|\| nativeAA \|\| ForceFGRenderSizeMVs \|\| IgnoreInitChecks` 才允许开；`ForceFGRenderSizeMVs` 是 **Where Winds Meet** 的 quirk（把 MV 强制成渲染尺寸） | 官方立场：**接受低分辨率 MV**；没有"AMD 要特殊处理 MV"的说法 |

## 2. 我们自己的实测（同一 dump / 同一 exe / 4K / ported MFG）

> ⚠ 修正（2026-12-13）：早先记的"AMD k=2 33% 慢 2.4×（21.6 vs 9.1）"是**低时钟态**的测量。
> 同一会话内**交错**复测（33/100/33/100）后是 **12.4 vs 9.0（+38%）**，见下表。

| 配置 | RTX 3080 Ti | RX 6750 GRE |
|---|---|---|
| k=2 stock，100% | 3.56 ms | 9.00 / 9.01 ms |
| k=2 stock，33% | **3.33 ms（−6%）** | **12.44 / 12.49 ms（+38%）** |
| k=4 ported，100% | 8.27 ms | 24.52 / 24.55 ms |
| k=4 ported，33% | **6.69 ms（−19%）** | **23.28 / 23.32 ms（−5%）** |
| k=6 ported，33% | 11.28 ms | 31.10 ms |

### 2.1 数据内容实验（回答"是不是 DLSS-G 的数据不和 A 卡"）

在 AMD / k=2 / 同一会话里改**内容**再测（`--mv-zero` / `--mv-mul` / `--depth-one`）：

| MV/DP | 基线 | MV 全 0 | MV ×4 | depth 全 1.0 |
|---|---|---|---|---|
| 33% | 12.44 | **12.24** | **12.33** | **12.22** |
| 100% | 9.01 | 8.94 | 7.95 | 9.92 |

⇒ **耗时与 MV/DP 的内容无关**（全 0、放大 4 倍、抹平深度都只差 ±1 ms 内），
只与**尺寸**有关（33% 固定 +3.4 ms 的 resize/dilate 路径）。
所以"复用 DLSS-G 管线拿到的膨胀 MV 让 A 卡变慢"这个假设**不成立** —— 同样的数据在 3080 Ti 上更便宜。

### 2.3 ★ MV 粒度对模型的影响（2026-12-13 修正版）

> 曾记录"AMD 上 47–95% 有一个慢 2× 的中间带"——**那是 bench 的测量假象**：
> `xefg_bench` 的 CPU 重采样每像素做 half→float→half，2–8 MP 要花 20–40 ms CPU，
> 把 GPU 饿到掉时钟。改成纯字节最近邻后该带**完全消失**。

修正后的真实数据（同一份对齐过的 runtime/payload，同会话交错）：

| MV/DP | AMD k=2 | AMD k=3 | AMD k=4 | 3080 Ti k=4 |
|---|---|---|---|---|
| 33% | 8.02 / 8.03 | 14.70 / 14.72 | 20.16 / 20.19 | 7.29 / 6.69 |
| 50% | **11.82 / 12.21 / 11.63** | 15.17 / 15.18 | 20.87 / 20.86 | 6.92 / 6.94 |
| 100% | 8.95 / 8.98 | 17.65 / 17.64 | 20.49 / 24.74 | 8.22 / 8.24 |

实践含义：
- **k=3 / k=4 都能用 fine(100%)**，模型只贵 0.3–2.9 ms；
- **k=2 用 33% 或 100%，别用 50%**（50% 比两端都慢 3–4 ms）；
- 提粒度的真正代价是传输（100% = 66.4 MB/帧 ≈ 2 GB/s，见 `47_CONSUMER_AUDIT.md §9.2`）。


### 2.4 两条只能实测发现的事实

1. **AMD 上"非原生 MV 尺寸"要付固定成本**：k=2 时 +38%（12.4 vs 9.0）；k=4 + 多帧模型后
   ≤45% 的档位反而 −5%～−20%（见 §2.3 的带）。
2. **绝对算力差 3×**（k=4 100%：8.3 vs 24.5）—— 这就是"AMD 没有张量核心 + 通用 INT8/DXIL 路径"的代价，
   与数据、配置都无关。

## 3. AMD 上的落地清单（按性价比）

1. **MV/DP 选档规则**：**≤45%（推荐 33%）或 100%**；**47%–95% 一律不要**（A 卡上慢 2×）。
   k=2 单帧模型下非原生尺寸 +38%，所以 k=2 建议 100%。
2. **自持 present 节奏，不等 XeFG 报的 GPU latency**（`PRESENT_OWNER=1`，已是现状）。
3. **RX 6000/7000 不要指望驱动 flip meter**：`MGPU_AMD_FLIPMETER` 探测会失败，走自研 flip queue，
   日志里 `meter=0` 正常（正好对上 MFG-Unlocker 的 "RX 7000 and older have no driver flip meter"）。
4. **不要在 AMD 上叠 RTSS / 第三方 overlay**（Crimson Desert + RTSS 直接把 XeFG 拉崩）。
5. **tag 兼容三条**（OptiScaler #45/#47/#48）：始终传 cmd list；tag 时避免 `COPY_SOURCE` 状态；
   hudless 有无切换时跳过若干帧再恢复（1.3.1.78 已修，但我们自己的 hudless 开关仍建议带滞回）。
6. 想再快只有换卡（张量核心路径 AMD 不可用）；降 k 或降分辨率是唯一剩下的旋钮。

## 4. 复现

```bat
:: AMD
mgpu_xefg_bench.exe --manifest frames.txt --k 4 --vendor 0x1002 --mfg-port ^
    --sizes 100,33,100,33 --frames 16 --warmup 8 --r10-cache r10cache
:: NVIDIA
mgpu_xefg_bench.exe --manifest frames.txt --k 4 --vendor 0x10DE --mfg-port ^
    --sizes 100,33,100,33 --frames 16 --warmup 8 --r10-cache r10cache
```
