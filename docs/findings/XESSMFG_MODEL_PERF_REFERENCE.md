# OptiScaler / MFG-Unlocker 里有没有现成的 XeSS(M)FG **模型级**性能优化
（源码 + 文档核对，2026-12-12）

> 范围：`third_party/OptiScaler-master/`（上游 master 快照）与
> `third_party/MFG-Unlocker-main/`（V1.7.3 快照，含 CHANGELOG 与 docs）。
> 结论：**OptiScaler 侧没有；MFG-Unlocker 有一整套（int8 层跑张量核心）**。

---

## 0. 一句话结论

| 项目 | 有没有模型级优化 | 具体是什么 |
|---|---|---|
| **OptiScaler** | **没有** | 它的 XeFG 相关旋钮全在“调度 / 呈现 / 输入语义”上（`Config.h:742-756` 一共 14 个键：Dynamic MFG 的 5 个、`XeFGUIComposition`、`DepthInverted/JitteredMV/HighResMV`、`DebugView`、`ForceBorderless`、`OverrideInterpolationCount`、`IgnoreInitChecks`、`InterpolationCount`）。模型本身还是 Intel 的 `libxess_fg.dll`；`FG_Flags::Async` 只在 FFX 路线上生效（`FSRFG_Dx12.cpp:450`），`framegen/xefg/` 里 grep 不到任何 `Async`/`IsAsync`。 |
| **MFG-Unlocker** | **有，且是唯一公开的** | ① 模型 **int8 卷积层改跑张量核心 CUDA 内核**（V1.6.0 起，V1.7.3 收尾）；② 会话内保留 XeFG 的 compute pipeline；③ 深度/MV **格式变化时保留 context** 而不是重建；④ 不再按 XeFG 的 GPU latency 扣住每一帧（延迟）；⑤ flip metering / flip queue 呈现节奏。 |

---

## 1. MFG-Unlocker 的模型级优化：int8 层 → 张量核心

文档：`docs/xemfg.md:140-155`（“Model and tensor cores”）

> On RTX 20, RTX 30, RTX 40 and RTX 50 GPUs, the model's int8 network layers run on the tensor
> cores (CUDA kernels launched inside XeFG's own command list; their output is identical to
> Intel's). Other GPUs, and any layer this does not cover, run as before. …
> `XeFGTensorCores = off` turns CUDA off on every route. For diagnosis,
> `XeFGTensorCoresMask` selects layers by a hexadecimal 17-bit mask (default `1ffff`), and
> `XeFGTensorCoresVulkanBarriers = on` adds a full barrier after each Vulkan launch (default `off`).

实现（`source/native/xess/cuda/cuda_route.h:1-20`、`cuda_layers.h:10-38`、`xefg_cuda_layers.cu:1-16`）：

- 机制：**每个被识别的 int8 卷积层 Dispatch 被换成等价的 CUDA 内核**，
  在**同一条 D3D12 命令列表**上通过 `NvAPI_D3D12_LaunchCubinShader` 发射 ——
  “no CUDA context, no second queue, no fence”；
- 识别是**精确**的：只有“PSO 由 SHA-256 在层表里的 program 创建”才算
  （直接创建、经 device wrapper、或经中间 hook 模块的栈帧），否则保留原 Dispatch 走 DXIL；
- 层表 17 条：**libxess_fg 3.0.2 的 11 个 U-Net program + 2 个 flow program**，
  再加 **4 个 RTXMFG 自己的 flow program**（其中 5 层还准备了自译 DXIL，`ShaderPort` 可原位替换）；
- 内核形状：M=16 个卷积位置、N=8 个输出通道、K=tap×16 输入通道；taps (0,1)(2,3)(4,5)(6,7) 走
  `m16n8k32`、tap 8 走一条 `m16n8k16`（sm_75 用 `m8n8k16`，寄存器逐位同构）；
  **B 直接读 Intel 自己的 weight buffer（不重打包）**，资源用 XeFG 自己的（`xefg_cuda_params.h`）；
- 正确性口径：输出与 Intel program **逐字节相同**（`tests/xess_cuda`）；
- 平台：sm_75（RTX 20，无张量核心的 Turing 除外）/ 8.6 / 8.9 / 12.0；Intel Arc 上不适用
  （走 Intel 原生驱动模型）。

**量化**：公开文档里只有一个数字 —— CHANGELOG V1.6.0：“On other GPUs the model runs
**about 7% faster** than in V1.5.0”（这是**非**张量核心路径的改善）。张量核心的 ms 数字在
作者私有 build 文档里（`cuda_route.h` 注释引用的 `build\cubin-bench-20261014\README.md`、
`build\vk-layer-port-20261008\README.md`），**不在仓库快照内**，所以拿不到。

**但同一件事在 `dlssg_for_sm86` 上被量化过**（它自己做 XeSS-FG 的 int8 张量核心内核，
是同一族的优化）：`third_party/dlssg_for_sm86-main/docs/INSTALL.md:139` —— Blackwell 上把
INT8 内核从“共用 compute_75 PTX（每条 m16n8k16 只用一半）”换成 `<内核>.bw`
（compute_86 PTX，3×3 卷积相邻两个抽头合成一条 `m16n8k32`）后，输出逐字节相同，速度：

| 场景 | 改前 | 改后 |
|---|---|---|
| RTX 5070 合成 3440×1440，4X，每个真实帧 | 5.68 ms | **4.31 ms**（−24%） |
| 同上，2X，每张生成帧 | 2.77 ms | **1.89 ms**（−32%） |
| 赛博朋克 2077 3440×1440，4X 游戏内 | 5.81 ms | **4.68 ms**（真实帧率 48.5 → 52.0） |

⇒ **int8 张量核心这条路的量级是“模型时间 −25%～−30%”**，这是目前唯一能用来估计收益的公开数字。
（附带一个参照：它的 XeSS 引擎在 RTX 3070 上 4X 每个真实帧 1440p 4.5–5.0 ms、4K 10.3–10.8 ms，
`docs/INSTALL.md:137`；我们 `[own] gpu: exec` 在 4K/k=4 是 21.8–29 ms —— 两边口径、MV 分辨率、
传输/解码边界都不同，只能当作“还有余量”的粗参照，不能直接相减。）

---

## 2. 其余三条（不是模型级，但直接决定“体感性能”）

| 改动 | 位置 | 效果 |
|---|---|---|
| XeFG 的 compute pipeline **保留整个会话** | CHANGELOG V1.7.3：turning it back on“much quicker because XeFG's compute pipelines are kept for the session” | 重开 FG 不再付重建代价（我们 `43_FLOW_AUDIT` 里“开菜单冻 4–6 s”就是这类代价） |
| 深度/MV **格式变化时保留 context** | CHANGELOG V1.7.3（Dying Light 2 / The Beast“pile up VRAM and stutter”：“the XeFG context is kept when the game changes its depth or motion vector format instead of being made again”） | 换格式/换档不重建、不堆 VRAM |
| **不按 XeFG 的 GPU latency 扣住每帧** | CHANGELOG V1.6.0：“pacing no longer holds each frame back by XeSS Frame Generation's GPU latency; frames go out on XeFG's own schedule” | 降延迟（AMD/Intel 或无 flip metering 时） |
| flip metering / flip queue | `docs/xemfg.md:126-138` | 呈现节奏（我们已是自持链 + VRR，不是同一问题） |
| Dynamic MFG | `docs/xemfg.md:43-49`、OptiScaler `XeFG_DynamicCount.h` | 选 k，不是模型提速（见 `dynamic_frame/docs/OPTISCALER_MFG_REFERENCE_2026-11-28.md`） |

另外两条**副作用级**的（列出来避免误当性能项）：`XeFGSceneChangeThreshold`（默认关，Intel 的
场景切换检测会把快转当切场景）、`XeFGHdr10Flag=stock`（默认关，极亮 HDR 区域插值出错）。

---

## 3. 我们（`lock_frame` / `dynamic_frame` / `mgpu_xessmfg`）现在处在哪一段

`lock_frame/xefg_mfg/NOTICE.md`：我们 vendor 的是 **MFG-Unlocker V1.7.1 的
`ShaderPort` + `ModelPort`**（54 个可移植 DXIL program + 把 donor model 15 重标成 model 16），
**没有** vendor `source/native/xess/cuda/`（`cuda_route.*`、`cuda_layers.h`、`xefg_cuda_layers.cu`）
也没有 cubin/fatbin 资源。

⇒ 我们的 MFG 路线跑的是 **DXIL 端口**，与 MFG-Unlocker 里“张量核心关闭 / 层不匹配时的回退路径”
等价。张量核心那条路（每帧省多少毫秒）对我们仍是**未实现的选项**。

## 4. 对我们的取舍（按成本从低到高）

**A. 现在就该核对的三件事（零风险，都是“别多做”）**

1. 我们的 `pipeline` / `context` 生命周期有没有“能保留却重建”的地方：
   现状里 `MvDepthUpscale` 重建、`up2[4]` 初始化、consumer `release_local_inputs`
   都是 generation 变化触发（`43_FLOW_AUDIT` §23.2/§4）；MFG-Unlocker 明确说
   格式变化重建 XeFG context 会“堆 VRAM + 卡顿”，我们是保留 context 的（只重建本地纹理），
   这一点是对的，别改成重建 context。
2. 改 `interp` / k 时有没有走“拆库上下文再建”的重型路径（MFG-Unlocker 特意做了
   “pipelines kept for the session”，还特意做到“toggle 不重启”）。
3. 确认 pacer 里没有“等 XeFG 报告的 GPU latency”那一段（我们 `PRESENT_OWNER=1` 自定节奏，
   这条应当已满足；MFG-Unlocker 的这条改动本身就是为“没有 presenter 所有权”的代理准备的）。

**B. 中期（只有 `exec` 再次成为瓶颈时才做）**

张量核心化的前提条件都写在 `cuda_route.h` 里，可以直接照抄设计：
hook provider 的 `CreateComputePipelineState` → 按 **DXIL 的 SHA-256** 认层 →
同一条命令列表里 `NvAPI_D3D12_LaunchCubinShader` 发我们的 kernel。
代价：17 层 CUDA kernel（`m16n8k32`/`m16n8k16`，B 直接读 Intel weight buffer）+ PSO hook +
一张 17 位 mask 的开关；收益**没有公开数字**，但“逐字节相同”这条已被 MFG-Unlocker 验证。

**C. 不建议**

- `XeFGModel=default`（切回 Intel 的 2x 模型）：只是换模型，不是提速手段；
- flip metering / flip queue：那是给“Present 不归自己”的代理用的，我们已经是自持链 + VRR；
- 抄 `XeFGTensorCoresVulkanBarriers`：我们 DX12 only。

---

## 5. 复现（只读）

```bash
M=third_party/MFG-Unlocker-main
O=third_party/OptiScaler-master/OptiScaler

# 1) MFG-Unlocker 的模型级优化（文档 + 实现）
sed -n '140,160p' $M/docs/xemfg.md
sed -n '1,20p'   $M/source/native/xess/cuda/cuda_route.h
sed -n '10,40p'  $M/source/native/xess/cuda/cuda_layers.h      # 17 条层表
sed -n '1,16p'   $M/source/native/xess/cuda/xefg_cuda_layers.cu
grep -n -i "tensor core" $M/CHANGELOG.md

# 2) OptiScaler 侧：只有调度/呈现/输入语义，没有模型级旋钮
sed -n '742,757p' $O/Config.h
grep -rn "IsAsync\|Async" $O/framegen/xefg | wc -l    # → 0

# 3) 我们 vendor 的是哪一段
sed -n '1,20p' lock_frame/xefg_mfg/NOTICE.md
```

