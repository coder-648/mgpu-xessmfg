# 104 — FSR 输入 → FSR 输出（双卡）：OptiScaler 实现通读 + 落地方案（2026-12-28）

> 前置：`103_NEXT_FSR_FSR_DUALGPU_OPTISCALER_2026-12-28.md`（话题交接）、
> `60_OPTISCALER_SL_XEFG_UE5.md`（同一份源码的 SL 车道逐段对照）、`102_...md`（当前基线）。
> 源码位置：`third_party/OptiScaler-master/OptiScaler/`（行号按当前下载版本）；
> 本仓 FFX 头：`mgpu_xessmfg/third_party/ffx/api/include/ffx_api/`；
> AMD 官方运行时：`third_party/FidelityFX-SDK-2.4.0/Kits/FidelityFX/signedbin/`
> （含 `amd_fidelityfx_framegeneration_dx12.dll` / `amd_fidelityfx_loader_dx12.dll`）。

## 1. 结论摘要

1. **FSR3 帧生成的输入抓取点就是 FFX API 本身**（不是 D3D12 层）：OptiScaler 用 Detours 钩
   `amd_fidelityfx_dx12.dll` / `amd_fidelityfx_framegeneration_dx12.dll` 的 5 个导出
   （`ffxCreateContext / ffxConfigure / ffxQuery / ffxDispatch / ffxDestroyContext`），
   按 desc 的 `type` 路由到自己的 FG 输入车道；老 FSR 3.0 则钩
   `ffx_backend_dx12_x64.dll` + `ffx_frameinterpolation_x64.dll`（或 exe 静态链接）的 12 个导出。
2. **输入字段与我们的 SL 车道同构**，而且更直接：
   - 现代（FSR 3.1+ / FFX API）：`ffxDispatchDescFrameGenerationPrepare(.V2)` 一次给出
     `depth / motionVectors / renderSize / jitterOffset / motionVectorScale / frameTimeDelta /
     cameraNear/Far/FovY / viewSpaceToMetersFactor`（+ `pNext` 的 `..._CAMERAINFO`）；
     `ffxConfigureDescFrameGeneration` 给 `HUDLessColor / generationRect / frameID / enabled / flags`；
     `ffxDispatchDescFrameGeneration` 给 `presentColor / outputs[4] / numGeneratedFrames / reset`。
   - 老（FSR 3.0）：`FfxFrameInterpolationDispatchDescription` 给
     `dilatedDepth / dilatedMotionVectors / currentBackBuffer(_HUDLess) / interpolationRect /
     cameraNear/Far/FovY / frameTimeDelta / reset / frameID`。
   - 注意：OptiScaler 的老车道 `hkffxFrameInterpolationDispatch` **只抓 hudless + 相机**，
     没抓 `dilatedDepth/dilatedMotionVectors`（它靠 `SetUpscalerInputs` 从上采样器参数块补）——
     我们自己做的话直接从 dispatch desc 抓全（这是比 OptiScaler 更完整的地方）。
3. **输出端 FSR3 FG 有两种驱动方式**（都能用在我们的消费卡）：
   - **交换链托管**（`FSRFG_Dx12.cpp`）：`ffxCreateContextDescFrameGenerationSwapChainNewDX12/ForHwndDX12`
     建 FFX 自己的 swapchain 上下文 → `ffxConfigure` 注册 `swapChain` → `ffxDispatch(PREPARE)` →
     SDK 的 swapchain 上下文自己插值 + Present；`presentCallback/frameGenerationCallback` 只是
     UI 合成钩子。**它会接管现呈节奏**，不适合我们的 own presenter。
   - **无交换链（headless）**（`Nvngx_FFX.cpp:560-838`，SDK sample
     `fsrapirendermodule.cpp:1308` 同样用法）：只建 FG 上下文（`BACKEND_DX12` 是消费卡设备），
     `ffxConfigureDescFrameGeneration.flags |= FFX_FRAMEGENERATION_FLAG_NO_SWAPCHAIN_CONTEXT_NOTIFY`，
     先 `ffxDispatch(PREPARE)`，再 `ffxDispatch(FRAMEGENERATION)`：
     `presentColor` + `outputs[0..k-1]` + `numGeneratedFrames=k-1` + `reset` + `generationRect` +
     `backbufferTransferFunction(PQ/SRGB)` + `minMaxLuminance` + `frameID`。
     **生成帧落进我们自己的输出纹理** → 与 own presenter 的「worker Execute → presenter copy/flip」
     完全同形。**这是我们的目标形态。**
4. **方案（按阶段，先验证输入车道，再换输出后端）**：
   - **S0 探针**（6750 GRE 上抓 trace，只观察不改行为）→ 确定测试游戏走 FFX API 3.x 还是 3.0、
     模块名/导出、desc 序列、格式/尺寸/flag、是否调 hudless/query interpolationTexture。
   - **S1 FSR 输入 → 现有 XeFG 输出**（只加 shim 抓流车道并把游戏 FFX FG 变 no-op；消费端零改动）。
     这是最小风险，先证明「A 卡渲染 + 双卡链路出帧」。
   - **S2 FSR 输入 → FSR3 FG 输出（headless）**：消费端新增 `fsr3fg_backend_win.cpp`（替换
     own presenter 里的 XeFG Execute 点，`MGPU_FG_OUTPUT=xefg|fsr3` 切换）。
   - **B（预留）无 FG 游戏**：从 FSR2/FSR3 超分（`FfxFsr2DispatchDescription` / FFX API
     `ffxDispatchDescUpscale`）抓 depth/MV（+相机），输出仍走 XeFG/FSR3。
   - **C（否决）**：注入 OptiScaler 来“翻译” → 与我们自己的 dxgi/SL/NGX 代理双重注入冲突，
     且它也不解决跨卡传输/呈现。

## 2. OptiScaler 的 FSR 实现：逐文件读法

### 2.1 输入车道 A：FSR 3.1+（`FGInput::FSRFG`，FFX API）

钩子安装（`proxies/FfxApi_Proxy.h`）：
- `InitFfxDx12()`（:319）负责通用 `amd_fidelityfx_loader_dx12.dll` / `amd_fidelityfx_dx12.dll`；
  `InitFfxDx12_FG()`（:622）负责 `amd_fidelityfx_framegeneration_dx12.dll`。
  两者都：先标记「游戏已加载的模块」`*_hooked.dll`，再另外 Load 一份自己的（`LoadSdkLibrary`），
  取 5 个导出，并在 `EnableFfxInputs` 时 DetourAttach 到 `ffxCreateContext_Dx12` 等包装函数。
- 模块名来源：`hooks/LibraryLoad_Hooks.cpp:607/639`（`amd_fidelityfx_dx12` / `amd_fidelityfx_framegeneration_dx12`）、
  `DllNames.h:144-155`。

路由（`inputs/FfxApi_Dx12.cpp`）：
- `ffxCreateContext_Dx12`（:212）：`type==SwapchainDX12||FG` 且 `activeFgInput==FSRFG`
  → `ffxCreateContext_Dx12FG`；否则走上采样器（FSR→NGX 转译）或透传。
- `ffxConfigure_Dx12`（:383）/`ffxQuery_Dx12`（:422）/`ffxDispatch_Dx12`（:586）同形。
- `ffxDispatch_Dx12` 的非 FG 分支（:618-706）把 `ffxDispatchDescUpscale` 全字段（color/depth/MV/
  output/renderSize/upscaleSize/jitter/mvScale/cameraNear/Far/Fov/frameTimeDelta/preExposure/
  sharpness/reactive/transparency）塞进 NGX 参数 → 这就是「SR 输入」的参考（方案 B）。

输入实现（`inputs/FG/FfxApi_Dx12_FG.cpp`）：

| 调用 | 关键行为 | 行 |
|---|---|---|
| CreateContext `FRAMEGENERATION` | 从 `pNext` 取 `BACKEND_DX12.device`；读 `displaySize/maxRenderSize/flags`（`ASYNC / DISPLAY_RESOLUTION_MV / JITTER_CANCELLATION / DEPTH_INVERTED / DEPTH_INFINITE / HDR`）→ 写进 `_fgConst`（并落盘 XeFG flags）；`CreateContext(device,_fgConst)`；返回假 context `fgContext` | :256-328 |
| CreateContext `...SWAPCHAIN_WRAP_DX12` | 直接把 `*swapchain = currentFGSwapchain`、返回 `scContext` | :330-345 |
| CreateContext `...SWAPCHAIN_NEW_DX12` / `FOR_HWND_DX12` | **用真 factory/queue 建一个普通 DXGI swapchain**（不套 FFX 包装），返回 `scContext` | :346-437 |
| DestroyContext | `scContext`→`ReleaseSwapchain`；`fgContext`→`DestroyFGContext` | :442-479 |
| Configure `FRAMEGENERATION` | 读 `frameGenerationEnabled / generationRect / frameID / allowAsyncWorkloads / onlyPresentGenerated`、`HUDLessColor`（有就 `HudlessColor` 资源，validity 默认 `UntilPresent`，`FGHudlessValidNow` 可强制 `ValidNow`）、`pNext` 里的 `REGISTERDISTORTIONRESOURCE`、`REGISTERUIRESOURCE_DX12`（`UIColor`）、回调指针；enabled 变化驱动 `Activate/Disable` | :481-693 |
| Configure `REGISTERDISTORTION` / `REGISTERUIRESOURCE` / `KEYVALUE` | 分别存 `Distortion`/`UIColor`（UntilPresent）、key-value 只记日志 | :695-874 |
| Query `FRAMEGENERATION_GPU_MEMORY_USAGE` / `SWAPCHAIN_GPU_MEMORY_USAGE(_V2)` | 固定回答 32KB（游戏只用来估显存） | :887-894, :961-984 |
| Query `SWAPCHAIN_INTERPOLATIONCOMMANDLIST_DX12` | 返回 `fg->GetUICommandList(...)`（游戏写 UI 用的命令表） | :895-918 |
| Query `SWAPCHAIN_INTERPOLATIONTEXTURE_DX12` | 返回当前 backbuffer 的一个副本资源（`_interpolation[fIndex]`） | :919-960 |
| Dispatch `FRAMEGENERATION_PREPARE` | 读 `renderSize / jitterOffset / motionVectorScale / frameTimeDelta / unused_reset / cameraNear/Far/FovY / viewSpaceToMetersFactor`、`depth`、`motionVectors`；`pNext` 的 `CAMERAINFO`；`frameID` 走 `CheckForFrame/IndexForFrameId` 分槽 | :1063-1167 |
| Dispatch `FRAMEGENERATION_PREPARE_V2` | 同上，相机字段直接内嵌 | :1168-1259 |
| Dispatch `FRAMEGENERATION` | 读 `generationRect/reset`，若没 hudless 则把 `presentColor` 当 `HudlessColor`（`cmdList=desc->commandList`、`ValidNow`） | :1004-1062 |
| Dispatch `SWAPCHAIN_WAIT_FOR_PRESENTS_DX12` | 直接返回 OK（吞掉） | :1260-1264 |

呈现侧（`hooks/FG_Hooks.cpp:1733-1755`）：Present 时若 `FGInput==FSRFG` 调
`ffxPresentCallback()`（`FfxApi_Dx12_FG.cpp:1269`）→ 用游戏自己给的 `frameGenerationCallback`
（`ffxDispatchDescFrameGeneration`）+ `presentCallback`（`ffxCallbackDescFrameGenerationPresent`）
驱动 OptiScaler 自己的输出 FG；`currentBackBuffer` 作为 `presentColor` 交给回调，回来的
`presentColor` 再存成 `HudlessColor`。

### 2.2 输入车道 B：FSR 3.0（`FGInput::FSRFG30`，`inputs/FG/FSR3_Dx12_FG.cpp`）

- 钩子目标：`ffx_backend_dx12_x64.dll`（swapchain 系列）+ `ffx_frameinterpolation_x64.dll`
  （context/dispatch 系列），或 exe 静态链接时用 `exeModule`（`:875/:988`）。
- 12 个导出：`ffxReplaceSwapchainForFrameinterpolationDX12`、
  `ffxCreateFrameinterpolationSwapchainDX12/ForHwndDX12`、`ffxWaitForPresents`、
  `ffxRegisterFrameinterpolationUiResourceDX12`、`ffxGetFrameinterpolationCommandlistDX12`、
  `ffxGetFrameinterpolationTextureDX12`、`ffxSetFrameGenerationConfigToSwapchainDX12`、
  `ffxFrameInterpolationContextCreate/Dispatch/ContextDestroy`、`ffxFsr3ConfigureFrameGeneration`。
- swapchain 钩子：`Replace…` 直接回 `currentFGSwapchain`（`:372`）；`Create…DX12/ForHwndDX12` 用真
  factory/queue 建普通 swapchain（`:389/:412`）；`WaitForPresents` 空实现（`:443`）。
- `ContextCreate`（`:540`）：从 `FfxFrameInterpolationContextDescription` 取
  `displaySize` 与 flags（`DEPTH_INVERTED / DEPTH_INFINITE / HDR_COLOR_INPUT`），
  `backendInterface.device` 作为 device。
- `Dispatch`（`:612`）：取 `interpolationRect(left/top/w/h)`、`cameraNear/Far/FovY`、
  `viewSpaceToMetersFactor`、`frameTimeDelta`、`reset`；
  `currentBackBuffer_HUDLess` 非空 → `HudlessColor`（`ValidNow`、`cmdList=params->commandList`）；
  否则 `currentBackBuffer` 当 hudless。
  **未读 `dilatedDepth / dilatedMotionVectors`**（desc 里有，见
  `third_party/ffx/include/FidelityFX/host/ffx_frameinterpolation.h:247-282`）。
- `ConfigureFrameGeneration`（`:712`）/`SetFrameGenerationConfigToSwapchainDX12`（`:794`）：
  `frameGenerationEnabled` → `Activate/Disable`；`HUDLessColor` → `HudlessColor(UntilPresent)`；
  记下 `frameGenerationCallback / presentCallback`。
- 呈现侧：`FSR3FG::ffxPresentCallback()`（`:1115`）在 Present 时构造 `FfxFrameGenerationDispatchDescription`
  （`outputs[0]=currentBuffer`、`presentColor=hudlessCopy`）调游戏给的 `frameGenerationCallback`。

### 2.3 输入车道 C：FSR2 / FSR3 超分（方案 B 参考）

- `inputs/FSR2_Dx12.cpp`：钩 exe/模块的 `ffxFsr2ContextCreate/Dispatch/Destroy`（含 FSR2.0 与
  FSR2-tiny 两套 ABI、`?ffxFsr2ContextDispatch@@…` 修饰名、特征码扫描兜底）。
- `inputs/FSR3_Dx12.cpp`：`HookFSR3ExeInputs/HookFSR3Inputs/HookFSR3Dx12Inputs`（`:668/:845/:936`）。
- FFX API 版本走 `FfxApi_Dx12.cpp:618-706`（`ffxDispatchDescUpscale`）。
- 我们要的只有 depth/MV/相机（颜色继续 WGC/stream），所以 FSR2/FSR3 SR 车道是「无 FG 游戏」的兜底。

### 2.4 输出侧：FSR3 FG 的两种驱动（`framegen/ffx/FSRFG_Dx12.cpp`）

**A. 交换链模式（OptiScaler 主用）**
- 建链：`CreateSwapchainInternal/CreateSwapchain1Internal`（:1127/:1172）用
  `ffxCreateContextDescFrameGenerationSwapChainNewDX12/ForHwndDX12` + 版本描述
  （`FFX_API_CREATE_CONTEXT_DESC_TYPE_FRAMEGENERATIONSWAPCHAIN_VERSION_DX12=0x3000b`，
  `FFX_FRAMEGENERATION_SWAPCHAIN_DX12_VERSION 3.1.6`）→ `_swapChainContext`。
- 建上下文（`:1267-1440`）：`ffxQuery` 取 FG 版本列表（`OverrideVersion`，0=非 ML FG，1=ML FG）；
  `ffxCreateContextDescFrameGeneration`（`displaySize/maxRenderSize/flags/backBufferFormat`）
  + `pNext` `BACKEND_DX12`（`device`）+ 可选 `FRAMEGENERATION_HUDLESS`（hudless 格式）。
- 每帧（`:334-650`）：`ffxConfigure`（`swapChain=_swapChain`、`HUDLessColor`、`generationRect`、
  `frameID`、`allowAsyncWorkloads`、`onlyPresentGenerated`、回调）→ `ffxDispatch(PREPARE)`
  （`commandList=_fgCommandList[fIndex]`、`renderSize=真实 depth 尺寸`、`jitterOffset/motionVectorScale/
  cameraNear/Far/FovY/frameTimeDelta/viewSpaceToMetersFactor`、`depth`、`motionVectors`、`pNext` 相机信息）。
- 回调：`DispatchCallback`（:838）转发 SDK 的 `frameGenerationCallback`；`PresentCallback`（:699）做重投影/UI。
- 帧节奏调节：`ffxConfigureDescFrameGenerationSwapChainKeyValueDX12 key=2`
  （`FfxSwapchainFramePacingTuning`，:272-302）。

**B. 无交换链 headless（我们消费端要用的）— `framegen/nvngx/Nvngx_FFX.cpp:560-838`**
- `ffxCreateContextDescFrameGeneration`（`displaySize/maxRenderSize=输出尺寸`，flags 由上游语义决定：
  `HDR / DEPTH_INVERTED / JITTER_CANCELLATION / DISPLAY_RESOLUTION_MV / ASYNC / DEPTH_INFINITE`，
  `backBufferFormat=输出格式`）+ `pNext` `BACKEND_DX12(device)` + 可选 `HUDLESS`；
  用 `FFX_API_DESC_TYPE_OVERRIDE_VERSION` 选 FG 版本（只创建时有效）。
- 每帧 `ffxConfigureDescFrameGeneration`：`frameGenerationEnabled=true`、`allowAsyncWorkloads`、
  `flags = FFX_FRAMEGENERATION_FLAG_NO_SWAPCHAIN_CONTEXT_NOTIFY`（+ debug 位）、`generationRect`、
  `HUDLessColor`（可选）、`frameID`。
- `ffxDispatch(PREPARE)`：`commandList`、`frameID`、`renderSize`（= depth/MV 网格）、`jitterOffset`、
  `motionVectorScale`、`cameraNear/Far/FovY`、`frameTimeDelta`、`viewSpaceToMetersFactor`、`depth`、
  `motionVectors`（+ 可选 `CAMERAINFO`）。
- `ffxDispatch(FRAMEGENERATION)`：`commandList`、`frameID`、
  `backbufferTransferFunction = FFX_API_BACKBUFFER_TRANSFER_FUNCTION_PQ | _SRGB`、`minMaxLuminance[]`、
  `numGeneratedFrames=k-1`、`outputs[0..k-2]`、`presentColor`、`reset`、`generationRect`。
- SDK sample 对应：`third_party/FidelityFX-SDK-2.4.0/Samples/Upscalers/FidelityFX_FSR/internal/
  fsrapirendermodule.cpp:1308`（无 swapchain 上下文时自动加 `NO_SWAPCHAIN_CONTEXT_NOTIFY`）。

### 2.5 关键描述符字段 → 资源契约（我们照抄的清单）

- 创建 flag → 语义：`ENABLE_DEPTH_INVERTED`（反转 Z）、`ENABLE_DEPTH_INFINITE`（无限远）、
  `ENABLE_HIGH_DYNAMIC_RANGE`、`ENABLE_MOTION_VECTORS_JITTER_CANCELLATION`（MV 带抖动）、
  `ENABLE_DISPLAY_RESOLUTION_MOTION_VECTORS`（MV 是输出分辨率网格）、`ENABLE_ASYNC_WORKLOAD_SUPPORT`。
- 每帧语义：`jitterOffset`（像素）、`motionVectorScale`（MV 值→像素位移）、`frameTimeDelta`（ms）、
  `cameraNear/Far/FovY`（弧度）、`viewSpaceToMetersFactor`、`reset`（不连续/切换/读档）。
- 资源：`depth`（renderSize 网格，R32_FLOAT/D32；反转由 flag 声明）、`motionVectors`
  （renderSize 或输出网格，R16G16_FLOAT 等）、`presentColor`（displaySize，R10/BGRA8/FP16）、
  `outputs[i]`（同 presentColor 尺寸/格式）、可选 `HUDLessColor`（displaySize）、
  可选 `UI resource`（displaySize，`USE_PREMUL_ALPHA`）、可选 `distortionField`（RG）。
- `generationRect`（黑边/插值区域）、`frameID`（严格 +1；不连续会重置历史）。

## 3. 与 `mgpu_xessmfg` 的逐项对照

| OptiScaler | 我们已有 | 差距/要做 |
|---|---|---|
| `amd_fidelityfx_*` / `ffx_frameinterpolation_*` 模块钩子（Detour） | 自有代理：`dxgi.dll`（`src/runtime/producer_dll_win.cpp`）、SL（`src/shim/sl_proxy_win.cpp`）、NGX（`src/shim/dlssg_provider_win.cpp`+`ngx_exports_win.cpp`）；MinHook 已在用（`src/producer/ngx_front_win.cpp` 钩 kernel `GetProcAddress`、`src/producer/sl_arch_win.cpp` 钩 interposer 导出）；CMake 有 `mgpu_minhook` | **新增 FFX 输入车道**：同 `sl_arch_win` 的「模块加载/GetProcAddress 钩 + MinHook 导出」识别 FFX 模块并挂钩（或部署同名代理 DLL，见 §4.1） |
| `ffxDispatch(PREPARE)` → depth/MV/相机/jitter/reset | SL 车道 `sl_proxy_win.cpp` 的 `lane_capture` → `mgpu_sl_fg_publish` → `xm_record`/`xm_producer` 发布 | 发布入口做成 **lane 无关**（SL/FFX 两个 lane 共用）；按 §2.5 映射字段（`extent` 优先、MV 网格→`mv_scale`、相机 direct） |
| 颜色：`presentColor`/`HUDLessColor`（渲染卡进程内） | colour 走 WGC（消费端抓窗口）或 `kStreamColour`（`MGPU_SL_HUDLESS_AS_COLOUR` 可把 HUDless 当 colour） | S1/S2 继续用现有 colour 源；UI/HUDless 合成按 102 §2 结论保持关闭 |
| 游戏自己的 FSR FG 交换链/呈现被接管 | `dxgi_hook_win.cpp` 已有代理交换链；`own_presenter` 自持 flip 链 + VRR pacing | FFX 车道返回「普通 DXGI swapchain」并吞掉 FG 配置/dispatch（同 `FfxApi_Dx12_FG.cpp:346-437`）；`GetInterpolationTexture/CommandList` 给回退资源 |
| `FSRFG_Dx12` 交换链模式驱动输出 | `own_presenter_win.cpp` 直接调 XeFG 内部 API（输出到自选纹理）；`include/mgpu/fg/backend.h` 抽象目前只被 libxess_fg swapchain 版实现 | **S2 新增 `fsr3fg_backend_win.cpp`**（headless：Create/Configure/Dispatch PREPARE/Dispatch FG，`outputs[]` 指向 own presenter 输出纹理）；按 `MGPU_FG_OUTPUT` 切换 |
| `Nvngx_FFX` headless 驱动 + `CopyTexture` 真/假帧 | own presenter 已有「real + gen0..k-1」输出数组 + per-parity exec 结果 + 逐帧 copy/flip | 对齐：`outputs[0..k-2]` 数量 = k-1；`outputs[4]` → **k 上限 4**（待实测；先按 k=3 验） |
| `FSR3FG::SetUpscalerInputs`（上采样器参数块补 depth/MV） | SL 车道已有相机/near-far/extent/mv_scale/重采样全部规则（60 号） | 不用另做；FSR 输入直接从 FFX desc 拿全 |
| `FfxApi_Proxy` 加载 `amd_fidelityfx_framegeneration_dx12.dll` | `third_party/ffx/api` 头已 vendored；SDK 2.4 signedbin 有官方签名 DLL | S2 需要把 DLL 部署到消费端 exe 目录并动态加载（`LoadLibrary`，无导入库） |

## 4. 方案（分阶段，含验收与回退）

### 4.1 抓流实现方式的选择（S1 前定）

| 选项 | 做法 | 优点 | 缺点 |
|---|---|---|---|
| **a. 同名代理 DLL**（与 dxgi/sl 同思路） | 部署 `amd_fidelityfx_framegeneration_dx12.dll`(→`..._real.dll`) / `amd_fidelityfx_dx12.dll` / `amd_fidelityfx_loader_dx12.dll` / `ffx_backend_dx12_x64.dll` / `ffx_frameinterpolation_x64.dll` 的代理，转发全部导出 | 不依赖 MinHook，不受加载时序影响；与已有做法一致 | 每个 DLL 的导出表要完整转发（需从官方 DLL 导出表生成 stub）；要核对 DLL 搜索顺序（游戏目录 vs System32） |
| **b. MinHook 钩已加载模块导出**（`sl_arch_win` 同思路） | 用 `GetProcAddress/LoadLibrary` 钩（`ngx_front_win.cpp` 已有模式）发现 FFX 模块 → 对 `ffxCreateContext/ffxConfigure/ffxQuery/ffxDispatch/ffxDestroyContext`（+ 老 12 导出）下钩 | 不替换游戏目录里的 AMD 官方 DLL；实现小、可先做观察模式 | 要处理「游戏先 GetProcAddress 拿指针再调」的时序（我们正钩 GetProcAddress，可即时替换）；需验证 MinHook 在该 DLL 上可用 |

建议 **先 b**（可观察模式先跑，与 `dynamic_frame/faker_fg/proxy_ffx.cpp` 原型同形），遇时序/加固问题再切 a。

### 4.2 S0 探针（第一步，约 0.5–1 天）

1. 选 **6750 GRE 渲染** 的测试游戏（优先已有游戏；PRAGMATA 在 AMD 上是否有 FSR3 FG 需实测；
   否则任一支持 FSR3 FG 的 DX12 标题）。
2. 用 b 方案只装 **观察钩**（`MGPU_FSR_TRACE=1`），不改行为，日志/CSV 记：
   `ffxQuery/GetVersions`（FG 版本列表）、`CreateContext`（type/flags/display/maxRender/backBufferFormat/
   hudless desc）、`Configure`（enabled/generationRect/HUDLessColor/frameID/onlyPresentGenerated）、
   `Dispatch`（type：FG / PREPARE / PREPARE_V2 / WAIT_FOR_PRESENTS；`renderSize`、depth/MV 的
   resource/format/w/h/state、jitter、mvecScale、cameraNear/Far/Fov、frameTimeDelta、reset、
   numGeneratedFrames、outputs[]）、以及老 API 的 `FfxFrameInterpolationDispatchDescription` 字段。
   同时记模块名/路径/导出是否存在/每帧调用次数。
3. 判据：走哪条 API（3.1 FFX API / 3.0 legacy）、depth/MV 网格与格式、是否传 HUDless、是否调
   `INTERPOLATIONTEXTURE/COMMANDLIST`、swapchain 创建方式、enabled 开关时机。

### 4.3 S1：FSR 输入 → 现有 XeFG 输出（消费端零改动）

- **shim 侧**（`fakerFG.dll`）新增 `src/shim/ffx_lane_win.cpp`：
  - 钩到 FFX 导出后维护 `FfxStage`：按 `frameID` 分槽（同 `FfxApi_Dx12_FG.cpp:93-118`
    `CheckForFrame/IndexForFrameId`）；Prepare 写 depth/MV/jitter/mvecScale/camera/renderSize；
    Configure 写 enabled/hudless/generationRect；Dispatch(FG) 写 presentColor/reset 并**发布**
    （等价 `mgpu_sl_fg_publish`）。
  - 对游戏侧行为：`CreateContext(FG)` 记 `device/displaySize/maxRenderSize/flags` 后回假 context；
    `CreateContext(SWAPCHAIN_*)` 返回**普通 swapchain**（走已有 dxgi 工厂钩子/代理链）；
    `Configure/Configure(SWAPCHAIN_*)` 吞掉并记录；`Dispatch(PREPARE/PREPARE_V2/FG/WAIT_FOR_PRESENTS)`
    吞掉并记录；`Query(INTERPOLATIONTEXTURE)` 回当前 backbuffer 副本（或丢弃纹理）、
    `Query(INTERPOLATIONCOMMANDLIST)` 回空闲 direct command list（或 nullptr，看 S0 trace 是否真录）；
    `Query(VERSIONS/GPU_MEMORY)` 同 OptiScaler 回答。
  - **老 3.0 车道**（S0 命中时）：钩 12 个导出，swapchain 三件套走普通 swapchain，
    `ContextCreate/Dispatch` 抓字段（**含 `dilatedDepth/dilatedMotionVectors`**）。
  - 复用现有发布管线：depth 走 `depth_to_r32.cso` 统一 R32_FLOAT；MV/depth 网格不同则
    `mv_depth_upscale` 重采样（60 号 §3.17）；`mv_scale` 用原始逻辑网格。
- **消费端**：不改（XeFG + own presenter）。
- 验收：A 卡渲染 + 消费卡出帧；`pair/marker 100%`、`exec fail=0`、`out p50≈120`、k 控制正常；
  画面与 A 卡原生 FSR3 FG 对比无结构差异（按 60 号 §4 看 `MGPU_CAM_MODE/near-far/flags`）。
- 回退：`MGPU_FSR_LANE=0`（不装钩子）。

### 4.4 S2：消费端换成 FSR3 FG 输出（headless FFX FG）

- **新增** `src/fg/fsr3fg_backend_win.cpp` + `include/mgpu/fg/fsr3fg_backend.h`：
  - 动态加载 `amd_fidelityfx_framegeneration_dx12.dll`（+ `amd_fidelityfx_loader_dx12.dll` 若有），
    解析 `ffxCreateContext / ffxConfigure / ffxDispatch / ffxQuery / ffxDestroyContext`。
  - `init(device, displayW/H, maxRenderW/H, flags, backBufferFormat)`：建 FG 上下文
    （`pNext=BACKEND_DX12(device)`，可选 `HUDLESS(格式)`）。
  - `begin_batch(k, reset, generationRect, transferFunction, minMaxLuminance)` →
    `ffxConfigure(NO_SWAPCHAIN_CONTEXT_NOTIFY, frameID)` + `ffxDispatch(PREPARE)`
    （depth/MV/jitter/mvecScale/camera/frameTimeDelta/renderSize）。
  - `dispatch_generated(presentColor, outputs[k-1])` → `ffxDispatch(FRAMEGENERATION)`；
    生成帧落到 own presenter 的 `outputs[]`（与 XeFG Execute 的输出数组同址）。
  - 帧号单调 +1，与 presenter 批序号一致；`reset` 用现有 `resetHistoryNext`/scene-cut；k 变化时
    relayout（`outputs[4]` → k≤4）。
- **own presenter 接线**（`src/runtime/own_presenter_win.cpp`）：在「worker Execute」与「presenter
  copy/flip」之间加后端分支（`MGPU_FG_OUTPUT=xefg|fsr3`，默认先 `xefg`）。pacing/VRR/flip meter
  不变（**不用** FSR3 FG 的 swapchain pacing，节拍仍由我们自己的 pacer 管）。
- **资源契约**：
  - 格式：colour `R10G10B10A2_UNORM`（消费端解码输出即此；SDR→`backbufferTransferFunction=SRGB`，
    HDR→`PQ` + 真实 `minMaxLuminance`）；depth `R32_FLOAT`；MV `R16G16_FLOAT`。
  - 网格：**MV/depth 保持 renderSize 网格**（FSR3 FG 吃 dilated MV/depth，`renderSize` 报该网格）；
    若传输降采样，上传前用现有 `upsample_joint` 回 renderSize，别报成更小 renderSize。
  - flags：从 FSR 输入 desc 透传（`DEPTH_INVERTED / JITTER_CANCELLATION / DISPLAY_RESOLUTION_MV / HDR`）。
  - 暂不做：UI 合成（不传 UI resource）、`distortionField`、HUDless。
- 验收：`out p50≈120`、`exec fail=0`、FFX 返回 `FFX_API_RETURN_OK`、画面（对照 XeFG 输出）无新增
  重影/闪烁、GPU busy 与 k 上限（`k≤4`）符合 `k_ceiling` 预期。
- 回退：`MGPU_FG_OUTPUT=xefg`。

### 4.5 B（预留）无 FG 游戏：FSR2/FSR3 超分输入

- 钩 `ffxFsr2ContextDispatch` / `ffxDispatchDescUpscale`，取 depth/MV/renderSize/jitter/mvScale/
  camera/frameTimeDelta，走同一发布入口；输出仍是 XeFG/FSR3 FG。
- 风险：SR 的 dispatch 在 render pass 内（同 PRAGMATA `MGPU_DEPTH_CONVERT_OWN_QUEUE` 教训），
  需要 trace 确认录制时机与资源 state。

## 5. 需要先确认/可能踩的坑

1. **`frameID` 与「游戏是否每帧都调 FG dispatch」**：部分游戏关 FG 时只调 Configure(false)；
   S1 要按 `enabled` + frameID 单调性做门控（对应现有 `FgGovernor`/`fg_enabled`）。
2. **`GetInterpolationTexture/CommandList` 的语义**：有些 FSR3 游戏会拿它们把 UI 画到「插值纹理」；
   不接管会 UI 丢失/重复。S0 trace 先确认是否被调用（OptiScaler 回 backbuffer 副本 + UI command list）。
3. **HDR/PQ 与 `minMaxLuminance`**：FSR FG 用 `backbufferTransferFunction` 转线性再插值；
   消费端 colour 已是 R10+PQ（HDR）/sRGB（SDR），按 14 号文档口径传对。
4. **MV 语义**：FSR FG 的 `motionVectorScale` 与我们 `mv_scale` 同义；但 FSR 输入的 MV 是 dilated
   （renderSize 网格，抖动由创建 flag 声明），不要套用 SL 的 display-res dilated 推断。
5. **FSR3 FG 对 `outputs[]`/k 的限制**：`outputs[4]`、官方常见 1 张；多帧（k-1>1）需实测确认
   （ML FG 版本可能只支持 1）。先 k=3（2 张）验证，再试 k=4。
6. **`amd_fidelityfx_framegeneration_dx12.dll` 在消费端的可用性/版本**：SDK 2.4 signedbin 自带；
   `ffxQuery(GET_VERSIONS)` 列 FG provider 版本（0=非 ML，1=ML）；消费端无 AMD runtime 时用 vendored DLL。
7. **与游戏自带 FSR runtime 共存**：S1 我们只钩 + 吞，不加载 AMD runtime；游戏的 FSR 超分（SR）
   仍由它自己的 DLL 跑（不动 SR）。

## 6. 下一步（第一条指令即可执行）

1. `MGPU_FSR_TRACE=1` 观察钩（方案 b，MinHook on FFX exports）→ 在 **6750 GRE 渲染** 的游戏上抓一条
   FSR3 FG 的 `ffx*` trace（`CreateContext → Configure → Dispatch PREPARE → Dispatch FG → Present`
   每帧字段），落 CSV/日志，按 101 号文档那样列成表。
2. 按 trace 落 S1（吞掉游戏 FFX FG + 复用发布入口），先跑「FSR 输入 → XeFG 输出」。
3. 通过后做 S2（headless FSR3 FG 后端 + `MGPU_FG_OUTPUT=fsr3`）。




