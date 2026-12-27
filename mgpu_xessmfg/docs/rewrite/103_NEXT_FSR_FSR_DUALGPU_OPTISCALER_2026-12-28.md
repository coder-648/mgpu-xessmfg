# 103 — 下一对话交接：FSR 输入 → FSR 输出的双卡链路（核心参考 OptiScaler；目标：让 **A 卡当渲染卡**）

> 前置阅读：`102_ROUND_SUMMARY_PRAGMATA_RE_2026-12-28.md`（本轮收口/基线）、
> `101_PRAGMATA_RE_ENGINE_LIVE_2026-12-27.md`（PRAGMATA 全程）、
> `60_OPTISCALER_SL_XEFG_UE5.md`（OptiScaler 的 `SL 输入 → XeFG 输出` 逐段对照，**同一份源码**这次要看 FSR 侧）。
> OptiScaler 源码：`third_party/OptiScaler-master/OptiScaler/`（行号按该下载版本）。

## 1. 当前链路（已完成，供对照）

```
[渲染卡] 游戏 + fakerFG(shim)             [消费卡] mgpu_vrr_host
   SL tags (colour / MV / depth / hudless)   xm ring (共享内存槽 + 共享 fence)
   → producer: FR codec 编码 + 写槽   ────►  worker: 解码/上采样
                                              → XeFG（Intel XeSS-FG）插值 k 帧
                                              → 自持 flip 链 Present（VRR）
```
- 触发方式：游戏走 **DLSS-G（SL / NGX）** → 我们 hook 这些接口 → 拿 colour/MV/depth。
  ⇒ 只覆盖 **N 卡（DLSS 可用）** 的游戏。
- 五款已接入：CP2077 / Wuchang / PBZ / Khazan / PRAGMATA（本轮基线 `fakerFG 4833ebc1…`、
  `producer e56059b6…`、`host b3df6a4f…`，详见 102 §10）。

## 2. 本轮要解决的问题

**让 A 卡（AMD）当渲染卡**：A 卡上游戏没有 DLSS/DLSS-G，通常只有 **FSR2/FSR3 超分**，
支持帧生成的游戏会用 **FSR3 FG（AMD FidelityFX FrameInterpolation）**——其输入与 DLSS-G 同构
（colour + depth + motion vectors + jitter/camera + frame time），所以理论上同一条双卡链路能复用：
**渲染卡抓 FSR3 FG 的输入 → 传输 → 消费卡用 FSR3 FG（或 XeFG）插值 + 呈现**。

需要先弄清楚「FSR 输入」到底从哪里抓、以及谁能替游戏做掉 FSR3 FG 的调用：
**核心参考 OptiScaler**（它做的就是“把游戏的 DLSS/FSR/XeSS 请求翻译/接管成另一套实现”，
并内置 FSR3 FG 的角色）。

## 3. 需要从 OptiScaler 读清的点（建议顺序）

1. **FG 输入车道（`FGInput=FSR3`）**：
   - 文件：`inputs/FG/FSR3_Inputs*.cpp`（或同名 FGInput 实现）、`hooks/*FSR*`、`framegen/fsr3/*`。
   - 它从哪拿到 colour/depth/MV：是 hook `amd_fidelityfx_dx12`（`ffxQuery/ffxDispatch` 的
     `FFX_API_CREATE_CONTEXT_DESC_TYPE_FRAMEGENERATION` + `FFX_API_DISPATCH_DESC_TYPE_FRAMEGENERATION`）、
     还是 `FfxApiCreateContext`、还是 `D3D12` 层的 `FSR3` 打包结构？
   - **输入描述符**的字段清单（`FfxFrameGenerationConfig`：`frameGenerationEnabled / allowAsyncWorkloads /
     depth / motionVectors / hudlessColor / uiBuffer / output / frameID / minMaxLuminance / flags`）与
     我们 SL 车道的对应关系（谁等价于 `sl::ResourceTag` 的 HUDless/Depth/MV）。
   - FSR3 FG 的**前提/限制**：需要 `HUDlessColor`（不像 XeFG 可以只用 backbuffer）？是否需要
     `FfxSwapchain`/`Present` 接管（`ffxConfigure` 的 `FFX_API_CONFIGURE_DESC_TYPE_FRAMEGENERATION`）？
     HDR / 反转深度 / jittered MV 的 flag 约定。
2. **FSR2/FSR3 超分（SR）输入**：`FGInput` 只看 FG；SR 侧（`FSR2_Inputs`）也要看，因为很多游戏
   只给 FSR 超分档位，而我们要从 **SR 的输入**（colour/depth/MV）里顺手拿到三个流。
   - 关键点：FSR 的输入是**分阶段**的（`FfxFsr2DispatchDescription`/`FfxFsr3UpscalerDispatch`），
     时机与 DLSS 的 `slSetTag / EvaluateFeature` 不同（在 render pass 内还是 pass 外？
     这与 PRAGMATA `MGPU_DEPTH_CONVERT_OWN_QUEUE` 的教训直接相关）。
3. **“输出”侧**：我们要的是**双卡**——即 FSR3 FG 的计算放在消费卡、呈现也由消费卡做：
   - 看 OptiScaler 怎么把 FG 的**呈现**接过来（`IFGFeature::fg_output_present`、`fgOutput` 是
     `SwapChain`/`Own` 两种模式，`60_...md §2.3` 已有 XeFG 侧的对照）；
   - 我们已有的 `own presenter`（自持 flip 链 + VRR pacing）能否直接喂 FSR3 FG 的输出纹理；
   - `ffx` API 是否允许自己 `Present`（`FfxSwapchain` 可以传外部 swapchain/窗口句柄）。
4. **资源契约（跨卡）**：FSR3 FG 需要的输入/输出都用 D3D12 纹理；我们的 xm 传输已经能搬
   colour/MV/depth（FR codec）；需要确认 FSR3 FG 对格式/分辨率的硬要求
   （如 colour `R10G10B10A2`/`RGBA16F`、depth `D32`/`R32`、MV `RG16F`/`R16G16B16A16`）。

## 4. 可能的落地方案（待验证）

| 方案 | 做法 | 优点 | 风险 |
|---|---|---|---|
| **A（推荐先探）** | 用 OptiScaler 的 **FSR3 FG 输入车道**当“抓流器”：游戏本来就要调 FSR3 FG → 我们 hook
`ffx`（或直接复用 OptiScaler 的 hook）拿 colour/depth/MV → 走现有 xm 传输 → 消费卡用
**FSR3 FG**（AMD 原生）插值 + 我们 own presenter 呈现 | 抓流点天然存在（游戏自己就调 FSR3 FG）；
AMD 消费卡上 FSR3 FG 没有兼容问题 | 要弄清 `ffx` 的 context/dispatch 生命周期与资源所有权 |
| B | 游戏只给 **FSR2/FSR3 超分**（没有 FG）：从 FSR 超分的输入抓 colour/depth/MV，
消费卡上仍用 XeFG 插值 | 覆盖“无 FG”的游戏 | 抓流时机/RenderPass 约束（同 PRAGMATA 的问题）|
| C | 用 OptiScaler 的 “DLSS → FSR” 桥把 A 卡上的游戏伪装成有 DLSS-G（OptiScaler 能把
DLSSG 换成 FSR3 FG：`FGInput=DLSSG, FGOutput=FSR3`），我们再 hook 生成后的输入 | 复用我们现成的 SL 车道 | OptiScaler 自身要注入/hook，和我们的 shim 可能冲突（参考 PRAGMATA REFramework 冲突教训）|

## 5. 建议的下一步（下一个对话）

1. 在 `third_party/OptiScaler-master/OptiScaler/` 里定位 FSR 相关实现：
   `ls inputs/FG/ framegen/ hooks/ | grep -i fsr`，读 `FSR3_Inputs` / `framegen/fsr3`；
2. 用本机现有的 **A 卡（RX 6750 GRE）** 选一个“A 卡渲染 + FSR3 FG”的游戏做探针
   （例：`E:\PRAGMATA` 在 6750 GRE 上跑 AVX 档位是否可选 FSR3 FG？或找现成支持 FSR3 FG 的测试游戏），
   抓一个“游戏→FSR3 FG”调用的最小 trace（是否调用 `amd_fidelityfx_dx12.dll` 的
   `ffxQueryDesc`/`ffxCreateContext`/`ffxDispatchDescFrameGeneration`）；
3. 再决定是复用 OptiScaler 的 hook（方案 A/C）还是自己 hook `ffx` 导出（方案 A 的精简版）。

## 6. 备注 / 已知约束

- 本轮的“统一配置 + 基线/部署/回归数据”见 `102_...md`（§1–§9.2），改任何共享代码前先对一下那几条共享改动。
- 白屏（stale 槽共享 fence）已**单独归类**（102 §9）：`shared_fence_queue_wait` 默认 `cpu_ms=0`
  （直接排 GPU wait）；保护模式 `MGPU_FENCE_QWAIT_CPU_MS=50`；`XmConsumer::acquire` 有 `refresh_fences()`。
- 消费卡是 AMD 6750 GRE，XeFG 目前能跑（Intel XeSS-FG 支持 A 卡）；FSR3 FG 在 A 卡上更“原生”。
