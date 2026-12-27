# 60. OptiScaler `SL 输入 → XeFG 输出` 完整处理链（含 UE5 特判）与对齐记录

> 目的：CP2077 走通、PBZ（UE5）出「边缘伪影 + 模型伪影」时，把社区基准
> `third_party/OptiScaler-master/OptiScaler` 里 **Streamline 输入车道 + XeFG 输出**
> 的全部处理按顺序读清，逐项对照 `mgpu_xessmfg`。
> 源码位置以 `OptiScaler-master/OptiScaler/` 为根，行号按当前下载版本。

## 1. 结论摘要（先看这段）

CP2077 与 UE5 的差别**不在某一条 API**，而在 OptiScaler 对 UE 做的显式特判 /
隐含约定，缺任何一条在 UE5 上都会表现为边缘/模型伪影：

| # | 规则 | OptiScaler 位置 | 我们原先的差距 |
|---|---|---|---|
| 1 | **引擎判定来自 `slInit(Preferences::engine)`**（`eUnreal` ⇒ `ForceUnrealEngine`） | `hooks/Streamline_Hooks.cpp:203-207` | 没读 engine，恒按“非 UE”处理 |
| 2 | **UE 不能用 `cameraViewToClip` 反推 near/far/fov/aspect**，要用 `sl::Constants` 显式相机字段 | `inputs/FG/Streamline_Inputs.cpp:219-222` | 默认 `MGPU_CAM_MODE=0`（矩阵反推）对 UE 也生效 ⇒ 相机平面对/投影整片错 |
| 3 | **UE 无限远平面换成有限值**（75000，UE DLSSG 的 `r.Streamline.CustomCameraFarPlane`） | `inputs/FG/XeFG_Inputs_Dx12.cpp:465-474` | 只有无限远分支，UE 走无限远投影，XeFG 后端不接受 |
| 4 | **tag 尺寸优先 `sl::ResourceTag::extent`**，其次才是资源 desc；MV 尺寸直接决定 `mvecScale` 乘数、HUDless 决定插值 rect | `inputs/FG/Streamline_Inputs.cpp:409-421` | 只读资源 desc（UE 的资源常带对齐/padding 或小有效区） |
| 5 | **按 `FrameToken` 帧号配对 tag 与 constants**（`CheckForFrame` + `_frameIdIndex`），同一帧多批 tag 累积，绝不跨帧混用 | `inputs/FG/Streamline_Inputs.cpp:7-51, 348, 381-399`；`hooks/Streamline_Hooks.cpp:583/665/1355` | 不认帧号；分多次 call 的 tag / 缺一帧时会拿旧 MV/depth 配新 jitter |

另外 3 条是 SL 车道的通用规则（CP2077 恰好也满足，所以一直没暴露）：

- **`mvecScale` 一律乘 MV 分辨率**（即使 scale=1.0）；"Some games (UE, Dead Rising) expect
  that multiplication"（`Streamline_Inputs.cpp:243-250`）。
- **XeFG init flags 由 SL constants 自动决定并持久化**：
  `depthInverted→INVERTED_DEPTH`、`motionVectorsJittered→JITTERED_MV`、
  `motionVectorsDilated→HIGH_RES_MV`（`Streamline_Inputs.cpp:115-126` →
  `framegen/xefg/XeFG_Dx12.cpp:358-383/489-514`）。
  `USE_NDC_VELOCITY` **不用于 SL 车道**（只用于游戏原生 `TagFrameConstants` 带
  `INIT_FLAG_USE_NDC_VELOCITY` 时，`XeFG_Inputs_Dx12.cpp:522-526`）。
- **每帧常量顺序**：先 `TagFrameConstants(frameId)` 再 `SetPresentId(frameId)`，帧号单调
  递增（`XeFG_Dx12.cpp:920-932`；帧号回退被禁 `framegen/IFGFeature.cpp:195-202`）。

## 2. OptiScaler `FGInput=DLSSG → FGOutput=XeFG` 逐段读法

### 2.1 启动 / 引擎判定
- `hooks/Streamline_Hooks.cpp:189-208` `hkslInit`：`reportEngineType(localPref.engine)`；
  `engine==eUnreal` ⇒ `gameQuirks |= ForceUnrealEngine`。
- 其它引擎来源：exe 名/公司/版权/`Binaries\Win64` 结构（`Util.cpp:280-298`）、NGX engine
  （`NVNGX_Parameter.cpp:713/789/827`）、per-game `.ueExes`（`misc/GameConfigs.cpp:818/839/850`）。

### 2.2 SL tag 采集（`FGInput::DLSSG`）
- `hooks/Streamline_Hooks.cpp:506-593` `hkslSetTag`、`595-675` `hkslSetTagForFrame`、
  `677+` `hkslEvaluateFeature`(inputs 里的 ResourceTag 也采)。
  - 只收：`HUDLessColor / Depth / HiResDepth / LinearDepth / MotionVectors / UIColorAndAlpha /
    BidirectionalDistortionField`；其余忽略。
  - `CyberpunkHudlessState` 只对 CP2077 把 HUDless state 改成 UAV（`:568-575`）。
  - `IgnoreTagsWithoutHudlessForFG`：有 depth+MV 无 hudless 就跳过（`:524-552`）。
  - 帧号：`slSetTag` 传 `0`，`slSetTagForFrame` 传 `(uint32_t)frame`（`:583/665`）。
- `inputs/FG/Streamline_Inputs.cpp:324-467` `reportResource`：
  - 类型映射、`lifecycle==eValidUntilPresent ⇒ UntilPresent`，否则 `ValidNow`；无 cmdList 且
    ValidNow ⇒ 升级为 UntilPresent 并 warning（`:364-372`）。
  - **尺寸**：`tag.extent ? extent.w/h : desc.Width/Height`（`:409-410`）。
  - `state = tag.resource->state`（`:459`），`cmdList = cmdBuffer`（`:456`）。
  - `Velocity` 尺寸记到 `mvsWidth/mvsHeight`（`:412-416`，供 2.3 乘 scale）；
    `HudlessColor` 尺寸 → `SetInterpolationRect`（`:418-421`，UI 尺寸作 fallback）。
  - 帧号配对：`CheckForFrame`（`:7-40`，帧号变大或 present/已派发 且 `frameId==0` 时
    `StartNewFrame` 换 buffer index）、`IndexForFrameId`（`:42-51`）。

### 2.3 SL constants（`inputs/FG/Streamline_Inputs.cpp:53-265`）
- **结构版本提升**（`:66-82`）：v1 / 0 的 `sl::Constants` 拷贝到 v2 零初始化结构，
  避免把 v2 尾巴当有效字段；不匹配则丢弃。
- 相机（`:165-239`）：
  - `loadCameraMatrix`：从 `cameraViewToClip` 反推 near/far/fov，`e<0` 走一套、否则另一套，
    `depthInverted` 时交换 near/far（`:197-209`）。
  - **只有 `engineType != eUnreal && !dontRecalc` 才调用**（`:219-222`）。UE 直接用
    `sl::Constants.cameraNear/cameraFar/cameraFOV/cameraAspectRatio`。
  - `cameraNear!=0 && cameraFar==0` ⇒ `InfiniteDepth` flag，`cameraFar = near+1`（`:228-237`）。
  - `SetCameraValues(near, far, fov, aspect, 0)`（`:239`），`SetJitter`（`:241`），
    **`SetMVScale(mvecScale.x * mvsWidth, mvecScale.y * mvsHeight)`**（`:243-250`），
    `SetCameraData(pos, up, right, fwd)`（`:252-253`），`SetReset`（`:255`），
    `SetFrameTimeDelta(lastFGFrameTime)`（`:257`）。
- flags（`:100-126`）：`InvertedDepth / JitteredMVs / DisplayResolutionMVs(=dilated) / Async /
  InfiniteDepth`；`depthInverted/motionVectorsJittered/motionVectorsDilated` 变化时写回配置并
  `SaveXeFG()`（下一局作为 XeFG init flags）。

### 2.4 XeFG 输出初始化（`framegen/xefg/XeFG_Dx12.cpp`）
- `CreateSwapchainInternal` / `CreateSwapchain1Internal`（`:252-551`）：
  - `params.initFlags`：`INVERTED_DEPTH` / `JITTERED_MV` / `HIGH_RES_MV`（配置值，即 2.3 自动落盘的
    那三个）；`!UIPremultipliedAlpha` 另加 `UITEXTURE_NOT_PREMUL_ALPHA`。
  - 注意：本仓库 `third_party/xess` 头里 `HIGH_RES_MV` 已标 **Deprecated（无效果）**
    （`xefg_swapchain.h:89-91`）。
  - XeLL 必须先挂上（`CreateSwapchainContext` `:69-146`），否则 init 报 -15。

### 2.5 每帧资源 + 常量（`XeFG_Dx12.cpp:1364-1649` `SetResource`；`:683-997` `Dispatch`）
- `SetResource`：`validity`/`state`/`left/top/width/height` 原样来自 SL tag；
  `GetResourceData`（`:200-250`）映射到 `XEFG_SWAPCHAIN_RES_*`，`incomingState=fResource->state`。
  - `Depth/Velocity` 每个 frameIndex 只收一次（`:1437-1440`）。
  - `ValidNow` 无 cmdList 直接拒（`:1442-1446`）；`ValidButMakeCopy` 才拷贝（`:1528-1549`）。
  - SDK<2.1.1 的兼容 hack：无 cmdList 用 `(ID3D12CommandList*)1`（`:1590-1595`）、
    `COPY_SOURCE` 状态先转 `COPY_DEST`（`:1597-1608`）。
  - 深度反相：SDK<1.2.2 且 init 没置 `INVERTED_DEPTH` 时用 DI shader 拷贝反相（`:1477-1525`）。
  - Hudless 格式变化 ⇒ `fgChanged → Deactivate`（`:1567-1580`）。
  - `TagFrameResource(frameId = frameCount - indexDiff)`（`:1611-1625`）。
- `Dispatch`（`:683-997`）：
  - 缺 depth/velocity 的 frame 不派发（`:697-704`）。
  - 1X/动态 MFG：`SetNumInterpolatedFrames`、`SetEnabled` 做法（`:730-788, 1007-1024`）。
  - 常量（`:842-912`）：
    - `viewMatrix` 由 cameraRight/Up/Forward/Pos 构造（行向量约定，`:844-861`）。
    - **`FGXeFGDepthInverted` ⇒ 交换 `_cameraNear/_cameraFar`**（`:863-864`）。
    - `_infiniteDepth` ⇒ 把交换后“远”的那侧设成 `inf`（`:866-869`）。
    - `projectionMatrix = XMMatrixPerspectiveFovLH(vfov, aspect, near, far)`（`:873-883`）。
    - `jitterOffsetX/Y`、`motionVectorScaleX/Y`、`resetHistory`、`frameRenderTime`（ms）直填
      （`:889-912`）。`resetHistory` 可被 `FGSkipReset` 压掉。
  - 先 `TagFrameConstants(frameId)` 再 `SetPresentId(frameId)`（`:920-932`）。
  - SL 车道不是 `Upscaler`：**还要补一个 BACKBUFFER rect tag**（`:944-992`）：
    `resourceSize = 插值 rect`（来自 HUDless tag；为 0 退 swapchain 尺寸）、居中算 left/top、
    `validity=UNTIL_NEXT_PRESENT`、`cmdList=(ID3D12CommandList*)1`。
  - 失败一律 `fgChanged=true; Deactivate()`（`:921-941`）。

### 2.6 原生 XeFG 输入车道（非 SL）的 UE 规则（为何要读它）
`inputs/FG/XeFG_Inputs_Dx12.cpp` 是 `FGInput::XeFG`（游戏直接调 libxess_fg）路径，但它是
OptiScaler 对 UE 语义最完整的书面化：
- `TagFrameConstants`（`:431-535`）：从投影矩阵推近远（`:450-460`）；
  **无限远且引擎/NGX 是 Unreal 时 `farZ = 75000`、清 `InfiniteDepth`**（`:465-474`）；
  `USE_NDC_VELOCITY` 时 `mvScale *= (w*0.5, -h*0.5)`（`:522-526`，SL 车道不走）；
  `frameRenderTime` 秒/毫秒自适应（`:297-316`）。
- `SetUpscalerInputs`（`:745-810`）：游戏不 tag depth/MV 时用上采样器参数块兜底，
  flags 取 `feature->JitteredMV()` / `!feature->LowResMV()`，state 用
  `MVResourceBarrier/DepthResourceBarrier`（默认 NON_PIXEL_SR）；UE 上采样器输入的
  state 参考 `upscalers/xess/XeSSFeature_Dx12.cpp:79-108`（UE 的 MV 常是 UAV、Color 是 RT）。

### 2.7 其余“可抄”的兼容性细节（第二轮补漏）

**A. 剥掉 DLSS-G 插件后的门面（Streamline 视角）**
- `hkslInit` 只在 `activeFgInput==DLSSG || activeFgOutput==DLSSG` 时才把 `kFeatureDLSS_G`
  从 `featuresToLoad` 删掉（`Streamline_Hooks.cpp:324-334`）；否则让真插件加载、由自己的
  NGX provider 接住（lock_frame 注释：CP2077 的 FG 由 sl.dlss_g 插件驱动，剥了反而没帧生成）。
- 六个门面回答（`:352-407`）：
  `slIsFeatureSupported(DLSS_G)→eOk`、`slIsFeatureLoaded→loaded=true`、
  `slGetFeatureRequirements(DLSS_G)→eOk`、`slGetFeatureVersion(DLSS_G)→versionSL + versionNGX{4,2,0}`、
  `slSetFeatureLoaded(DLSS_G)→eOk`；`slGetFeatureFunction(DLSS_G,...)` 给 dummy
  `slDLSSGSetOptions/slDLSSGGetState`（其余未知函数 `eErrorFeatureMissing`）。
- `slAllocateResources/slFreeResources(feature==DLSS_G)→eOk`（`:711-726`，无副作用）。
- `slEvaluateFeature` 会把 `inputs[]` 里的 `sl::ResourceTag` 同样当 FG 输入采
  （`:677-709`，`structType == sl::ResourceTag::s_structType`）。
- `hkslDLSSGSetOptions`（`:1407-1506`）：**按 `structVersion` 拷 104/112/120B 到零初始化 v5 结构**
  （防止读越过老游戏更短的结构）；`reportGameMode(mode)`；`eAuto→eOn`；`numFramesToGenerate`
  经 `Nvngx_FG::limitToProvider` 限幅；`eDynamic` 可改 `dynamicTargetFrameRate`。
- `hkslDLSSGGetState`（`:1510-1597`）：`numFramesActuallyPresented = interp+1`、
  `numFramesToGenerateMax` 取 XeFG 的 `QueryMaxInterpolationCount`（须在 swapchain 前可用，
  `:405-437`）、VRAM 估 256/300MB、vsync 可用、v1–v3 结构按偏移回写。
- `hkslPCLSetMarker`（`:1870-1948`）：`eRenderSubmitStart → slFGInputs.evaluateState()`
  （连续 >10 次 `FrameCount` 不前进 ⇒ `fgChanged` 停 FG，`Streamline_Inputs.cpp:267-297`）；
  `ePresentStart → markPresent(frame)`（`_isFrameFinished=true`、`SetFrameCount(frame)`，
  见 `Streamline_Inputs.cpp:475-484`）；`FixSlSimulationMarkers` 修正 SimulationStart 晚于
  SimulationEnd 的帧号。PCL 函数可通过 `slGetFeatureFunction(kFeaturePCL, "slPCLSetMarker")`
  或 interposer 导出 `slPCLSetMarker` 取得。

**B. XeFG 输出侧的前置检查 / 合法配置（menu_common.cpp:5750-5811, XeFG_Dx12.cpp:593-595）**
- **dilated MVs 规则**：`Activate()` 要求 `IsLowResMV() || nativeAA || ForceFGRenderSizeMVs ||
  FGXeFGIgnoreInitChecks`；`IsLowResMV = !DisplayResolutionMVs(=motionVectorsDilated)`。
  不满足时菜单直接置 `FGEnabled=false` 并提示 “Requires disabling dilated motion vectors”；
  tooltip 明确警告“不要用 Ignore Init Checks 跳过 UE 游戏的 MV 尺寸检查，可能崩溃/画质差”。
  `ForceFGRenderSizeMVs` 的 per-game 例子是 Where Winds Meet（UE，`GameConfigs.cpp:203-209`，
  注释：避免被强制 DLSS dilated MVs）。lock_frame 的结论：按真实 extent + 必要时
  `mv_resample_frame()` 把 MV 重采样到 depth 网格，而不是改配置猜尺寸。
- **XeFG 只支持 borderless**：`state.realExclusiveFullscreen` ⇒ 不允许（除非 ignoreChecks）；
  `FGXeFGForceBorderless=true` 时在 `DxgiFactory_Hooks.cpp:518-527/938-947/1533-1542`
  把游戏请求改成 `Windowed=true`、清 `ALLOW_MODE_SWITCH`、`Scaling=STRETCHED`，并发送
  window 消息把窗口贴到目标输出（`FG_Hooks.cpp:439-460 ApplyBorderless`）。
- **XeFG 只支持 HDR10**：HDR 下 swapchain 格式落在 scRGB/FP16 区间
  （`R32G32B32A32_TYPELESS..R16G16B16A16_SINT`）⇒ “XeFG only supports HDR10”。
- DX12 swapchain 的 `SEQUENTIAL/DISCARD` 会被 OptiScaler 改成 `FLIP_SEQUENTIAL/FLIP_DISCARD`
  （`FG_Hooks.cpp:589-596/732-739`）。
- `restartNeeded`：`FGXeFGDepthInverted / FGXeFGJitteredMV / FGXeFGHighResMV` 与运行期
  flag 不一致 ⇒ 要重启游戏才能换 init flags（`menu_common.cpp:5772-5774`）。
- 默认配置（`Config.h:659-756`）：`FGXeFGDepthInverted=true`、`JitteredMV=false`、
  `HighResMV=false`、`FGXeFGUIComposition=false`、`FGUIPremultipliedAlpha=true`（⇒ 默认不设
  `UITEXTURE_NOT_PREMUL_ALPHA`）、`FGAsync=false`、`FTInput=Input`（frameRenderTime 取输入、
  `XeFG_Dx12.cpp:899-912`）、`FGXeFGIgnoreInitChecks=false`、`FGXeFGInterpolationCount=1`。
  XeFG 的 `init_params.uiMode` OptiScaler 从不设置 ⇒ 默认 0 (AUTO)，由实际 tag 的资源决定。
- `SetUiCompositionState` 状态机（`XeFG_Dx12.cpp:708-728`）：只有 `IsUsingHudless` 时才允许切，
  切换时置 `WAR_xefgRequestFGToggle`（`fgChanged→Deactivate` 10 帧）；UI tag 在非
  `SetUiCompositionState/FGDrawUIOverFG` 下不会 `TagFrameResource`（`:1617-1625`）。
- `FGXeFGIgnoreInitChecks` 只是跳过判断，不改变 MV 尺寸 / HDR / borderless 语义。

**C. 帧计数 / 槽位生命周期（IFGFeature*.cpp）**
- `StartNewFrame()`：`_frameCount++`，清该槽 `_resourceReady/_waitingExecute/_noUi/_noHudless/
  _noDistortionField`；`NewFrame()`：清 `_frameResources[fIndex]`、重置
  `_lastFGFramePresentId`；`_uiCommandList` 若未提交会在复用槽前提交（`IFGFeature_Dx12.cpp:319-341`）。
- 帧号必须单调（XeFG）：`SetFrameCount` 拒绝减小，除非 XeFG context 刚销毁
  （`_allowLowerFrameId`，`IFGFeature.cpp:179-203`）。
- 派发帧选择 `NextDispatchFrame()`（`:129-151`）：有 `_presentFrame`（来自 `SetPresentId`
  路径）且在 `(_lastDispatchedFrame, _frameCount]` 内就用它；`_lastDispatchedFrame==0` 用
  `_frameCount`（“+1 会是 frame 1，XeFG 要它与 tag 的 frame id 对上”）；落后超过
  `FGAllowedFrameAhead` 且当前槽已有任一 FG 资源 ⇒ 直接追到 `_frameCount`；
  同一 `_frameCount` 重复 `GetDispatchIndex()` 返回 -1（一帧只派发一次）。
- 缺 Depth/Velocity 不派发（`XeFG_Dx12.cpp:697-704`）；`SetResourceReady` 只在
  `TagFrameResource` 成功后置位（`:1643`）。
- `FlipResource` 只在 `FGInput::Upscaler` 生效（`IFGFeature_Dx12.cpp:373-383`）；SL 车道
  不翻转资源（`sl::ResourceTag` 的原始坐标/方向原样进 XeFG）。
- `XeFG_Dx12::Present()` 看门狗：`_fgFramePresentId - _lastFGFramePresentId > 3` 且无新帧数据
  ⇒ `Deactivate()` + `_waitingNewFrameData=true`；新帧 `NewFrame()` 时自动 `Activate()`
  （`XeFG_Dx12.cpp:1351-1357`，`IFGFeature_Dx12.cpp:319-327`）。

**D. `Sl_Inputs`（SL2）的其余状态机（Streamline_Inputs.cpp）**
- `reportGameMode`/`reportTagState`：`_gameFGOff = (mode==eOff)`，Depth/Velocity 的
  `resource==nullptr||native==nullptr` ⇒ `_inputsUntagged=true`；`setConstants` 里只有
  `DLSSG && _gameFGOff && _inputsUntagged` 才 `Disable()+ResetCounters()`
  （“有些游戏关了 DLSSG 仍在 tag，等输入也消失才停”），否则 `!active&&!paused → Activate()`。
- `reportResource`：`FGHudlessValidNow/FGDepthValidNow/FGVelocityValidNow` 可强制
  `ValidNow`（`:374-379`）；`frameId==0` 时取 `GetIndexWillBeDispatched()`，
  该槽已有同类型资源则改用 `GetIndex()`（一帧多 tag 落不同槽，`:393-399`）；
  `frameId>0` 找不到映射时 warning 并回退 `_currentIndex`（`:383-391`）。
- `setConstants` 的 `dontRecalc`：一旦某帧 `cameraNear<0 || cameraFar<0` 就永久停止从
  `cameraViewToClip` 反推（“broken cameraViewToClip” 标题的兜底，`:215-226`）。
- `CyberpunkHudlessState`：只有 CP2077 把 `PIXEL|NON_PIXEL` 的 HUDless tag **原地**改成
  `UNORDERED_ACCESS`（`Streamline_Hooks.cpp:568-575`，改的是游戏的 tag 结构，转发给真插件也生效）。
- `IgnoreTagsWithoutHudlessForFG` 在 `slSetTag`/`slSetTagForFrame` 两处都提前返回
  （“有 depth+MV 无 hudless 视为给 DLSS-SR 的 tag”，`:524-552/616-644`）。
- `IgnoreValidUntilEvaluateForFG`：忽略 `eValidUntilEvaluate` 的 tag（`:336-343`）。

**E. Streamline v1（SL1）兼容（老 DLSS-G 游戏）**
- OptiScaler 先读 `sl.interposer.dll` 文件版本：`major>=2` 钩 SL2 导出（5 参 `slSetTag` 等），
  `major==1` 钩 **SL1 ABI**（`sl1::slSetTag(Resource*, BufferType, id, Extent*)`、
  `sl1::slSetConstants(values, frameIndex, id)`、`sl1::slEvaluateFeature(cmd, feature, frameIndex, id)`
  — 与 SL2 参数个数不同！`Streamline_Hooks.cpp:2247-2410`）。**不能拿 SL2 ABI 去钩 SL1 导出**。
- SL1 输入（`Streamline_Inputs_Sl1_Dx12.cpp`）：tag 按 `(id,type)` 缓存，`resource==nullptr`
  即删除；在 `evaluateFeature(eFeatureReflex)` 时把缓存 tag 全报给 FG，**再重放一次 constants**
  （“MV scale depends on the tagged MV resource resolution”，`:369-418`）；
  validity 恒 `UntilPresent`（除非配置 ValidNow）；`eReflexMarkerRenderSubmitStart` 调
  `evaluateState()`、`eReflexMarkerPresentStart` 调 `markPresent(frameIndex)`；
  `notRenderingGameFrames` 时 Disable、恢复时 Activate（`:138-152`）；
  `CheckForFrame` 用 `frameIndex-1` 设 `SetFrameCount`（`:14-30`）。
  SL1 的 `applyConstants` 里 `loadCameraMatrix` **没有** Unreal 特判（`:203-204`）。

**F. Upscaler 车道的对应规则（对照用）**
- `IFeature.cpp:111-120`：`FGInput::Upscaler` 时把上采样器 init flags 回写
  `FGXeFGDepthInverted/JitteredMV/HighResMV(!LowResMV)` 并 `SaveXeFG()`。
- `Upscaler_Inputs_Dx12.cpp:84-247`：`SetInterpolationRect(feature->DisplayWidth/Height)`；
  MV 尺寸按 `LowResMV()? Render : Target`；depth 尺寸 `RenderWidth/Height`；
  validity `ValidNow`；state `MVResourceBarrier/DepthResourceBarrier`（默认 NON_PIXEL_SR），
  可由 `OptiKeys::DepthState` 覆盖；可选 `FGEnableDepthScale`（DS shader 后 `UntilPresent`）；
  `Opti.Hudless`/`Opti.Hudless.State`/`Opti.Hudless.Flip` 作为预渲染 HUDless 输入。
- UE 上采样器输入 barrier 惯例（`XeSSFeature_Dx12.cpp:79-108`）：`Color` 按 `RENDER_TARGET`、
  `MotionVectors` 按 `UNORDERED_ACCESS` 进 `NON_PIXEL_SHADER_RESOURCE`（仅当配置未显式覆盖）。

### 2.8 第三轮补读：SL→XeFG 其余细节（已抄 / 已对照但暂不抄）

**已抄进本仓库（见 §3.18/§3.19）**
1. **DLSS-G 插件加载时的 SystemCaps 伪装（OptiScaler `Streamline_Hooks.cpp:911-1004`）**：
   - 写 `SystemCaps` 前先 `IsWritableMemory`（`VirtualQuery`: `MEM_COMMIT`、非 `PAGE_GUARD/NOACCESS`、
     可写、区间完整，`:79-98`）；
   - `spoofArch` 只在 `currentArch < AD100` 时伪装（`DLSS_G` 门限 `NV_GPU_ARCHITECTURE_AD100=0x190`；
     DLSS/DLSS_RR 门限 TU100=0x160；Reflex/PCL 仅 fakenvapi）；`currentArch` 取所有 adapter 最大值，
     未知时回退 GP100；
   - `setArch` 伪装的不只是 `architecture=max`：还有 `vendor=Nvidia(0x10DE)`、
     `hwsSupported=true`，且原 GPU 非 Nvidia / fakenvapi 时 `driverVersionMajor=999`；
   - 插件 `slOnPluginLoad` 返回后恢复（OptiScaler 只回写 arch，我们连 vendor/hws/driverVersion 一起恢复）。
2. **Reflex 插件的 `slReflexSetMarker` 也当 PCL 帧边界**
   （OptiScaler `Streamline_Hooks.cpp:1856-1868`：`slReflexSetMarker` 与 `slPCLSetMarker` 同签名，
   在 `FGInput==DLSSG` 或 `FixSlSimulationMarkers` 时一起接管）。PBZ/UE 可能走 Reflex 插件的
   marker 而不走 PCL 插件。

**已对照、暂不抄（原因写清）**
3. **DLSS-G 插件 JSON 补丁**（`Streamline_Hooks.cpp:1180-1240`）：当 `FGInput/FGOutput == DLSSG` 时
   清 `hooks` / `exclusive_hooks` / `external.feature.tags`，并在 `FGInput==DLSSG||NvngxFG` 时把
   `vsync.supported=true`（去 `eVSyncOffRequired`）、`external.hws.required=false`
   （去 `eHardwareSchedulingRequired`）。我们 SL 车道直接 `slInit` 剥掉 DLSS-G 插件，插件不加载 ⇒
   无需补丁；只有 `MGPU_STRIP_DLSSG=0` / 纯 NGX 车道才可能需要（且 CP2077 的 NGX 车道依赖插件
   自身 hooks，清 `hooks` 会破坏它）——保持现状。
4. **`slInit` 的 OTA 关闭**（`Streamline_Hooks.cpp:342-347`）：`DisableOTA` 时清
   `eAllowOTA|eLoadDownloadedPlugins`，防止 ProgramData 里的 OTA 插件覆盖本地版本。
   我们没清；如遇到“同一个游戏两次启动用到不同 sl.dlss_g 版本”可加 `MGPU_DISABLE_OTA=1` 等价开关。
5. **`frameRenderTime` 的取值来源不同**：OptiScaler SL 车道 `SetFrameTimeDelta(lastFGFrameTime)`
   （`Streamline_Inputs.cpp:257`），`lastFGFrameTime` 是**游戏 Present 到 Present 的毫秒差**
   （`FG_Hooks.cpp:1632-1641`，`Util::MillisecondsNow()`；DX12 wrapped swapchain 同源）。
   我们的 `kconsts.frame_render_ms` 是**本批 k 帧的铺开预算**（`max(k*vblank, period/iv中位)`），
   这是 §26.20 真机调过的节拍不变量，保持默认；生产者已在元数据里填 `XmFrameShared.frame_time_ms`
   （present 到 present 的 ms，`xm_present_publish_win.cpp:269-276`），消费端尚未使用；若 A/B
   “游戏帧时间”对 XeFG 内部时间/残影有无影响，可用它做 opt-in 开关。
6. **XeLL 集成**（`low_latency/input/input_xell.cpp`、`input_common.cpp`）：
   - OptiScaler 给游戏一个 wrapper 的 XeLL context，XeFG 要用时再惰性创建真 context 并拷贝
     `impl/magic` 两个字段（libxell 句柄布局同形）；
   - 老 libxell 缺导出时返回 `XELL_RESULT_ERROR_NOT_IMPLEMENTED`，不崩；
   - `SetRealSleepMode` 把 `minimumIntervalUs` 设为 FPS limiter 目标（仅非本地 context），
     并保持 `bLowLatencyMode`；游戏开 XeFG 时游戏自己的 XeLL 直通、关 XeFG 时恢复低延迟输入；
   - 我们消费端 `backend_xefg_win.cpp::attach_xell()` 设 `bLowLatencyMode=1, interval=0`，
     限帧由自研 pacer 做（`MGPU_XEFG_PACING=self`）——架构不同，无需照搬；
     若以后把限帧交给 XeLL，应照 `SetRealSleepMode` 传 `minimumIntervalUs`。
7. **XeFG 只支持 HDR10 的强制转换**（`wrapped_swapchain.cpp:672-712`）：OptiScaler 的 `UseForceHDR`
   会把 swapchain 格式改成 `R10G10B10A2_UNORM`（或 scRGB `R16G16B16A16_FLOAT`）并
   `SetColorSpace1(RGB_FULL_G2084_NONE_P2020 或 G10_NONE_P709)`。我们的消费端链固定
   R10G10B10A2 + HDR10 色彩空间，游戏侧 HDR(scRGB) 经 WGC/colour bridge 转 PQ ——
   **真机若出现 HDR 偏灰/校验失败，先查这条**（XeFG 拒收 FP16 scRGB 测试过的）。
8. **XeFG 交换链/Present 相关（OptiScaler 的 `FG_Hooks`/`wrapped_swapchain`）**：
   - `hkFGPresent/1` 用 `_skipPresent/_skipPresent1` 让 XeFG 自己的 proxy Present 直通；
     `hkResizeBuffers/1` 用 `_skipResize/_skipResize1` 跳过 XeFG 内部 resize；
   - XeFG 下 hook `GetFullscreenState/GetFullscreenDesc`（报告 windowed，因为只能 borderless）；
     `SimulateWaitableObject` 或 Unity 时用自建 semaphore 模拟
     `GetFrameLatencyWaitableObject`（`:1032-1080`）；
   - resize 时若 `SwapChainFlags` 变化，XeFG 直接恢复旧 flags（“Preventing flag change for XeFG!”，
     `:1344-1361`）——我们的 own chain 同样不要在 resize 时改 flags（`ALLOW_MODE_SWITCH` 等）。
9. **`XeFG_Dx12::EvaluateState` 生命周期**（`:1026-1105`）：`fgChanged → Deactivate() + UpdateTarget()`
   （暂停 10 帧）；`scChanged → DestroyFGContext()`；`!FGEnabled → Disable() +
   ReleaseResourceCopies() + clearCapturedHudlesses`；`state.fgChanged` 清标志并解锁 mutex。
   与我们的做法（切档重启 consumer / `own_presenter_invalidate_prev` + forceSelfPair）方向一致；
   区别是它们靠 10 帧 pause，我们靠 self-pair + scene-cut。
10. **Dynamic MFG 算法参考**（`XeFG_DynamicCount.h` / `XeFG_DynamicCap.h` / `XeFG_DynamicMFG.cpp`）：
    - 目标默认 `refresh - refresh²/3600`（120Hz→116），或 FPS limit，或 `FramerateTargetDMFG` 取 min；
    - 有 cap 时用 `XeFG_DynamicCap`：up 需持续 0.3s 低于目标 3%；down 需“真帧率（frameMs−sleepMs）
      在少一档仍覆盖目标且余量 4%”持续 1.5s；down 后 3 帧在飞跳过、至少 6 帧/0.4s 评估，
      低于目标 7% 则撤销并指数退避（5s→60s）；可达率比失败时高 10% 可提前再试；
    - 无 cap 时用 `XeFG_DynamicCount`：邻档比较需更接近目标 3% 才切；up 保持 0.3s / down 保持 1s；
      切后按“3 帧在飞之后”评估，不达预期撤销；每张生成帧必须“挣到”一个自由帧增益的 30%
      （GPU 成本）；1X 在 target 的 56% 以下保持、2X 在 83% 以下让位 1X；
    - hitch 过滤：单帧 >250ms 或 isolated > `kHitchFactor` 不调档（连续 3 次才算 load 变化）；
      失焦保持当前档，回来重开统计；`Restart()` 在 FG 重开（`Activate`）时清平均但保留学习。
    与我们 `docs/rewrite/34_FSR_LANE_REGULATOR.md` / `51_BACKPRESSURE` 的 k 规划器是同一问题；
    可对照 hysteresis/挣得率/在飞帧数，不必整套替换。
11. **AMD 驱动兼容**（`D3D12_Hooks.cpp:1920-1932`）：AMD Windows 25.20 驱动上 xess/xefg 模块调用
    `ID3D12Device::SetResidencyPriority` 会 `E_INVALIDARG`，OptiScaler 对 xess/xefg 调用者假装成功。
    我们消费端若在 AMD 上遇到 XeFG 初始化/Residency 相关失败，可抄这个 fake-success。
12. **XeFG Proxy 的可选导出**（`proxies/XeFG_Proxy.h`）：`InitXeFG` 只要求
    `xefgSwapChainGetVersion` 非空，其余（`SetNumInterpolatedFrames`、`SetUiCompositionState`、
    `SetSceneChangeThreshold`、`GetPipelineBuildStatus`、`EnableDebugFeature`、`D3D12SetDescriptorHeap`、
    `D3D12UpdateExternalHeapOnResize`、`D3D12BuildPipelines`、`SetLoggingCallback`、`SetLatencyReduction`）
    都可空；`Version()` 拿不到时回退 1.0.0；`SetSceneChangeThreshold` 在本版本仅 passthrough 回答 Ok。
    我们 `own_presenter` 已有自己的 Resolve/witness；版本兼容处理一致。
13. **Steam Overlay 例外**（`Streamline_Hooks.cpp:1740-1780` `hkdlssg_slGetPluginFunction`）：
    调用者模块是 `gameoverlayrenderer64.dll` 时返回原始 DLSS-G 函数指针（否则 overlay 自己的 hook 会
    套在我们的 dummy 上）。我们只钩 interposer 导出、不钩插件 `slGetPluginFunction`，无需处理。
14. **Reflex / 延迟报告**（`wrapped_swapchain.cpp:573-600`、`Reflex_Hooks.cpp:384-390,557`）：
    XeFG/FSRFG 输出时用 `InputCommon::fg_output_present(queue, false/true, multiplier)` 在 Present
    前后报告生成帧/真帧；`NvAPI_D3D_SetReflexSync` 直接 `NVAPI_OK`（自己报倍率）；
    RTSS Reflex 注入与 XeFG 冲突（弹通知要求关闭）。属延迟统计/兼容提示，不影响图像正确性。

## 3. 本次对 `mgpu_xessmfg` 的对齐改动

文件：`src/shim/sl_proxy_win.cpp`、`src/producer/sl_arch_win.cpp`（都在 shim/producer DLL 内）。

1. **引擎判定**：`hk_sl_init` / 导出 `slInit` 调 `mgpu_sl_on_engine_type(p.engine)`；
   `slInit` 里 `SL_API slInit`（代理直载模式）同样上报。`MGPU_FORCE_UNREAL=1` 可强开。
   日志：`sl: engine type=N (0=custom 1=unreal 2=unity) -> unreal=0/1`。
2. **UE 相机源**：`on_constants_impl` 的 `MGPU_CAM_MODE` 默认从 `0` 改 `-1`（auto）：
   - auto：Unreal 且 `sl::Constants` 相机字段合法 ⇒ 用显式字段（跳过矩阵反推）；
     否则用矩阵反推（= OptiScaler 的非 UE 路径 / lock_frame 的“UE 且 sl 字段不可用才回退”）。
   - `MGPU_CAM_MODE=0/1/2` 仍可强制 A/B。
   - 拒绝 `INVALID_FLOAT`（3.4e38）；`cameraFar==INVALID_FLOAT` 视作无限远。
3. **UE 无限远平面**：`infinite && unreal` ⇒ `zf = 75000, infinite=false`
   （对齐 `XeFG_Inputs_Dx12.cpp:465-474` + lock_frame PBZ 验证）。
   开关：`MGPU_UE_FAR_FINITE=0` 关回无限远；`MGPU_UE_FAR=<v>` 改数值。
4. **`tag.extent` 优先**：新增 `tag_size(t, native, w, h)`，MV/depth/HUDless/colour 全部
   先取 `t.extent`（宽高均非 0 时），否则 desc（对齐 `Streamline_Inputs.cpp:409-410`）。
   `mvecScale × mw/mh` 与 MV/depth 同网格裁剪（`tw=min`）随之用逻辑尺寸。
5. **帧号配对**：
   - `hk_sl_tagf` / `hk_sl_constants` / 导出 `slSetTagForFrame` / `slSetConstants` 传
     `FrameToken` 数值到 `lane_capture` / `on_constants_impl`；
   - `lane_capture` 帧号变化才 `stage_reset`（同帧多批 tag 累积）；旧 API（帧号 0）保留
     发布后 reset 的旧行为；
   - 同帧只发布一次（`SlStage.published`）；新帧号到达或旧 API 下次调用再清。
6. **移除重复的相机覆盖**：导出 `SL_API slSetConstants` 里原先在 `on_constants_impl` 之后
   又用 `camera_from_vp(cameraViewToClip, ...)` 覆盖相机块（proxy 直载路径会把 UE 的正确
   相机覆盖成矩阵反推值）。现在相机块只由 `on_constants_impl` 写。
7. **日志**：`sl: constants cam#...` 追加 `engine=%d ue=%d`，真机首 3 帧即可确认 PBZ 是否
   被识别为 Unreal、相机来自哪条路径。
8. **六个门面补齐**（sl_arch 钩 interposer + sl_proxy 导出两套）：
   `slGetFeatureRequirements(DLSS_G)→eOk`、`slGetFeatureVersion(DLSS_G)→SL{2,11,1}/NGX{4,2,0}`、
   `slAllocateResources/slFreeResources(DLSS_G)→eOk`（之前只有 IsFeatureSupported/Loaded/SetLoaded）。
9. **`slEvaluateFeature` 采集**：interposer 钩子/导出入口在转发前，把
   `inputs[]` 中 `structType==ResourceTag::s_structType` 的 tag 交给 `lane_capture`
   （OptiScaler 同形，覆盖只走 EvaluateFeature(inputs) 而不调 slSetTag 的标题）。
10. **PCL 帧边界**：`slPCLSetMarker`（interposer 导出 + `slGetFeatureFunction(PCL)` 两条路）
    进 thunk；`ePresentStart` 时若旧 slSetTag 路径（帧号 0）有未发布的 mv/depth 则
    `stage_reset()`（PBZ 只 stage tag 不 Evaluate 的帧边界），并打印前 8 次 `sl: PCL present`。
11. **`sl::Constants` 结构版本提升**：`mgpu_sl_on_constants` / 导出 `slSetConstants` 统一走
    `promote_constants`（v1/0 → 拷贝 v1 前缀进零初始化 v2；更新版本按我方前缀读）。
12. **dilated 位修正**：`motionVectorsDilated==eTrue` 时 `g_sl_flags` 同时置
    `HI_RES_MV(1<<3)` 与 `MV_DILATED(1<<10)`；`xm_record_win.cpp:609` 接受两者
    （之前只置 MV_DILATED，而 record 只看 HI_RES_MV ⇒ `kFrameHiResMv` 永远不置）。
13. **SL1 版本守卫**（`sl_arch_win.cpp`）：`hook_interposer` 先用动态 `version.dll` 读
    `sl.interposer.dll` 的 `VS_FIXEDFILEINFO` major；`major==1`（或版本读不到且无 SL2 导出
    `slSetTagForFrame`）⇒ 打印 `sl.interposer v1 detected (SL1 ABI) - SL2 hooks NOT installed`
    并直接返回（不再用 SL2 ABI 去钩 SL1 导出）。
14. **`dontRecalc` 粘滞兜底**（`sl_proxy_win.cpp` `on_constants_impl`）：一旦见到
    `values.cameraNear < 0 || values.cameraFar < 0` ⇒ 永久停用 `cameraViewToClip` 反推
    （打印 `sl: cameraNear/Far < 0 -> cameraViewToClip recalc disabled (sticky)`；日志行加
    `norecalc=%d`）；非 UE 标题随之直接使用 sl 显式相机字段。
15. **PCL 停帧检测**：`on_pcl_marker_impl` 记录 `ePresentStart` 的 frame token；同一 token
    连续重复第 11 次打印 `sl: PCL present token N repeated >10 frames`（OptiScaler
    `evaluateState` 语义，仅告警，不越权停 consumer FG）。
16. **插值 rect 用 HUDless 逻辑尺寸（协议 v5）**：
    - `sl_proxy`：`g_stage.uw/uh` 用 `tag.extent` 优先（HUDless 快照不再把它覆盖成 desc 尺寸）；
      `mgpu_sl_fg_publish` 多传 `hud_w/hud_h` → `DlssgEvalInput.hudless_w/h` →
      `dlssg_provider` 把 `stream[HUDLESS].width/height` 改成逻辑尺寸（流几何也用 extent）。
    - `xm_protocol.h`：`kVersion 4→5`，`XmFrameShared` 末尾加 `interp_w/interp_h`；
      `xm_record_win` 从 HUDless 流尺寸填 `g_meta.interp_w/h`；新增
      `xm::interp_rect_from_frame()`（HUDless 逻辑尺寸 < 画布时居中，否则全屏）。
    - consumer：`host_present`（own + library 两路）与 `consumer_v3` 都按该 helper 调
      `tag_backbuffer_rect(fg, pid, base_x, base_y, w, h)`（6 参）；own 路径新增
      `own_presenter_set_interp_rect()`，写进 `Frame.backbuffer` 的 base/size
      （`outputWidth/Height` 仍是画布 W/H）。变化时打印
      `[own] interp rect WxH+X+Y (canvas WxH)`。
    - 测试：`test_fg_contract.cpp` 升到 `kVersion==5u` 并加 `interp_rect_from_frame` 用例。
17. **MV 网格比例差 → 重采样（不再左上角裁切）**（`sl_proxy_win.cpp`）：
    - 新增 `MvResample`（复用 `shaders/mv_depth_upscale.cso`；SRV Mv+Depth → UAV
      OutMv(R16G16_FLOAT)/OutDepth(R32_FLOAT)；缩小用 Mode=1 前景取、放大用 Mode=0 深度引导；
      `DepthK` 传 `200.0f` 的 float 位模式）；Ring 4 槽、按 (dw,dh) 重建。
    - `lane_publish_if_ready`：`grid_mismatch = 尺寸比差>12% 或宽高比差>2%` 时先把 depth
      转成 R32_FLOAT（完整逻辑网格）再把 MV 重采样到 depth 网格（MV/depth 同 resourceSize）；
      失败自动回退旧裁剪；日志 `sl: MV/depth unified ... resample=1` /
      `sl: MV resample ready (pso=...)`。
    - **mv_scale 用 MV 原始逻辑网格 `orig_mw/mh`**（重采样/裁剪只采样速度场、不缩放数值）：
      `msx = mvecScale.x * orig_mw`（|mvec|≤4 时），日志加 `orig=%u/%u`。
    - 部署注意：shim 与 consumer 都需要 exe 目录下 `shaders/mv_depth_upscale.cso`（CMake
      `MGPU_SHADER_NAMES` 已包含；与 `depth_to_r32.cso` 同目录一起部署）。
    - 状态：协议 `kVersion=5` ⇒ producer/consumer 必须同版本重编部署（旧版本会被 consumer
      的 `version != kVersion` 干净拒绝）。
18. **DLSS-G 插件 `slOnPluginLoad` 的 SystemCaps 伪装加固**（`sl_arch_win.cpp`，对齐 OptiScaler
    `Streamline_Hooks.cpp:79-98,911-1004`）：
    - 新增 `is_writable_memory`（`VirtualQuery`）写前校验，不可写时打印
      `sl: SystemCaps not writable - skipping DLSS-G arch spoof`；
    - 计算所有 adapter 最大 arch：`>= 0x190 (AD100)` 直接不伪装（打印
      `sl: DLSS-G arch spoof skipped (already >= AD100, arch=0x...)`）；
    - 否则伪装 `architecture=max`、`vendor=Nvidia(0x10DE)`、`hwsSupported=true`，
      原 vendor 非 Nvidia 时 `driverVersionMajor=999`，打印一次
      `sl: DLSS-G arch spoof: arch=0x%X -> max, vendor... -> 0x10DE, hws=1, drv=%u`；
    - 插件 `on_load` 返回后按加载前的 count 恢复 arch/vendor/hws/driverVersion。
19. **`slReflexSetMarker` 也接 PCL 帧边界**（`sl_arch_win.cpp` + `sl_proxy_win.cpp`）：
    对齐 OptiScaler `Streamline_Hooks.cpp:1856-1868`——在 `slGetFeatureFunction(kFeatureReflex,
    "slReflexSetMarker")` 与 interposer 导出 `slReflexSetMarker` 两条路都换成 thunk，
    marker 走 `on_pcl_marker_impl`（`ePresentStart` 关旧 API staged 帧/停帧告警）再转发真函数；
    防自递归。日志同 `sl: PCL present frame=...`（不区分来源）。
20. **原始 SL 输入快照 + 消费端 dump（协议 v6，2026-12-21）**：
    - 新 POD `include/mgpu/proto/sl_raw.h`：`SlRawSnapshot` 原样保存 `sl::Constants`
      **全字段**（5 个 4x4 矩阵、jitter/mvecScale/pinhole、相机 pos/up/right/fwd、
      near/far/fov/aspect、mvInvalid、v2 的 minRelativeLinearDepthObjectSeparation、
      7 个 Boolean 原值）+ 每条 SL tag 元数据（type/extent/资源 desc 尺寸/fmt/state/
      lifecycle，最多 12 条）+ 引擎类型/structVersion/tag mask。
    - 跨 DLL 块 `Local\mgpu_slraw_v1`（同相机块模式）：shim 在 `slSetConstants` 与每条
      `slSetTag/ForFrame/Evaluate(inputs)` 写快照（seq 奇偶 seqlock）；producer
      `xm_record` 每帧拷进 `XmFrameShared.sl_raw`（协议 `kVersion=6`）。
    - 消费端 `host_pipeline`：WGC 颜色路径也补 `cdump_note_meta`（之前只有 stream 颜色源
      note_meta ⇒ WGC dump 的 `fNNNNNN_frame.bin` 实际缺失）；`host_dataset_dump`
      `meta_buf` 512→2048；`_meta.txt` 追加 `sl_raw*` 摘要；`host_present` `[diag3]`
      打印 raw SL 快照（engine/tag mask/extent/原始 mvec/jitter/布尔）。
    - 复现台 `fm_fakefg`：`MGPU_HARNESS_RAW_SL=1` 用 `frame.bin.sl_raw` 的未加工字段
      覆盖喂给生产端的常量/flags（jitter 原值、mvecScale 按原始逻辑 MV 尺寸换算、cam
      显式字段与 basis、depthInverted/jittered/dilated/reset/cameraMotion/3D）；
      `=2` 再叠加原始 `cameraViewToClip/clipToPrevClip/prevClipToClip` 矩阵。
      数据集格式仍是 `fNNNNNN_{colour,mv,depth}.raw + frame.bin`（harness 原加载不变）。
    - 本次 dump 的已知数据边界：SL lane 里 PBZ 的 `ScalingOutputColor` tag **缺失**
      （`sl: tag lane ... nocolour` 每秒 +30），HUDless 每帧都有（`hud=30/30`）；
      consumer 的颜色仍来自 WGC。raw 快照记录了这个事实（tag mask / hudless extent /
      colour=0），MV/depth 经无损码流传输后值不变（MV=R16G16_FLOAT 原值；depth
      wide→R32_FLOAT 逐值不变），因此消费端 dump 的 mv/depth/frame.bin 已可离线重放。
      SL HUDless 原始像素直送消费端仍是后续工作（见 §5.12）。


## 4. PBZ（UE5）真机验证观察点

- `PBZ_fakerFG.log`（或 producer 日志）：
  - `sl: engine type=1 ... -> unreal=1`（若为 0，用 `MGPU_FORCE_UNREAL=1`）。
  - `sl: constants cam#1 ... ue=1`：`near/far/fov/aspect` 应是 UE 的显式相机值
    （far 若原来是 0/inf 现在显示 75000）、`derived=1`；
    `| sl_cam near=.. far=.. fov=.. aspect=..` 可对比原始 SL 字段。
  - `sl: MV/depth unified ...` 尺寸应变为 tag.extent（如 2560x1440）而不是资源 padding。
  - `sl: publish mv_scale=mvec×extent`（如 2560/1440 而不是 3842/2162）。
- consumer：`MGPU_OWN_DEPTH_INV=1` 仍必须（reversed-Z，cons_pbz.bat 已设）；
  `MGPU_OWN_JITTERED_MV=0` 保持（实测置 1 会让 libxess_fg Execute 返回 -3 =
  `ERROR_UNINITIALIZED`；与 OptiScaler 的 `JITTERED_MV` 自动落盘需另做 A/B，见 §5）。
- A/B 顺序：先只看新日志确认引擎/相机/extent；再 A/B `MGPU_UE_FAR_FINITE=0`
  验证 75000 是否关键；再 `MGPU_CAM_MODE=0` 对比矩阵反推。
- 新门面日志：`sl.interposer hooked: N/16 exports (slInit/Tag/TagForFrame/Constants/Feature*/Evaluate/PCL/Alloc/Free)`
  （N 比之前至少多 == 6，且 `slGetFeatureVersion(DLSS_G)` 不再报错）。
- `sl: PCL present frame=...` 出现 ⇒ PCL 钩子生效（PBZ 走 slGetFeatureFunction(PCL)）。
- 若 PBZ 声明 `motionVectorsDilated=1`（看 `sl: constants cam ... mv dilated=1`）：
  说明它的 MV 是 display-res（dilated）；此时 `sl: MV/depth unified` 的尺寸应等于
  output（例如 2560x1440），且 `sl: publish mv_scale` 应等于该尺寸；不要把它当 render-res
  再乘 output/render（§2.7 B 的 “Requires disabling dilated motion vectors” 语义）。
- 架构伪装新日志（`xess_mfg_producer.log` / 游戏日志）：
  - `sl: DLSS-G arch spoof: arch=0x... -> max, vendor... -> 0x10DE, hws=1, drv=999`
    （非 Nvidia 机器会出现 `vendor(non-NV)` / `drv=999`）；
  - `sl: DLSS-G arch spoof skipped (already >= AD100, arch=0x190)`（RTX 40/50 机器）；
  - `sl: SystemCaps not writable - skipping DLSS-G arch spoof`（异常，说明 Streamline 侧
    SystemCaps 指针不可写——DLSS-G 菜单可能不出现）。
- `sl: PCL present frame=...` / `sl: PCL present token ... repeated >10 frames`：PCL 或
  Reflex `slReflexSetMarker` 任一来源都会走到这里（不区分来源）。
- MV 重采样分支：`sl: MV resample ready (pso=cso)` 出现后才可能 `resample=1`；若只有
  `pso unavailable` 则回退裁剪并每秒打一次 `sl: MV/depth unified ... resample=0`。
- 插值 rect：若 HUDless extent 与画布不同，会打印 `[own] interp rect WxH+X+Y (canvas WxH)`；
  全屏时不打印变化行（默认全屏）。
- ★ 2026-12-21 首轮真机日志读出的关键事实（dump/对照前先知道）：
  - `sl: publish mv_scale=1.0/1.0 (mvec=0.000/0.000 ...)` **不是 0 也不是错**：UE 传的
    `mvecScale = (1/width, 1/height) ≈ 0.0002604/0.0004630`（`%.3f` 四舍五入显示成 0.000），
    `× 逻辑 MV 宽高` 正好 = **1.0/1.0**——即 UE 的 MV 纹理已是**像素位移**单位；与
    OptiScaler “UE games expect that multiplication even if the scale is 1.0”一致。
    复现台/消费端的 `mv_scale=(1,1)` 是预期值，不要改成 3840。
  - `sl: tag lane ... nocolour=N hud=N/N`：每帧有 HUDless（2）、Depth（0）、MV（1）、
    （UI/其它），**没有** `ScalingOutputColor`（4）；`nocolour` 每秒 +30 即此。UE 的 SL
    车道给的是「HUDless + 独立 UI」，OptiScaler 走 `uiMode=4`（hudless+UI 合成）；我们当前
    消费端颜色是 WGC 抓取（含 UI、非 SL 原始 tag），这是与 OptiScaler 最大的输入差异。
  - 消费端 `[diag3] sl_raw:` 行会显示 engine=1、tagmask（bit0 depth/bit1 mv/bit2 hudless/
    bit23 ui）、hudless/colour/depth/MV 的 extent 与资源 desc 尺寸、原始 `sl_mvec`/`sl_jit`；
    用它确认 UE tag 的 extent 是否与资源尺寸一致。
  - 复现台把 `MGPU_DUMP_DATASET=<dir> MGPU_DUMP_FRAMES=90` 设在 `cons_pbz.bat`
    （`MGPU_OWN_DIAG=1` 建议同时开）即可在真机采 30Hz 连续数据；`frame.bin` 里现在带
    `sl_raw`，`fNNNNNN_meta.txt` 附带 `sl_raw_*` 文本摘要。

## 5. 尚未搬 / 待 A/B 的项

1. **UE 的 `motionVectorsJittered` / `motionVectorsDilated` 自动决定 XeFG init flags**：
   OptiScaler 读 constants 后落盘、下一局生效（`Streamline_Inputs.cpp:115-126`）；
   我们 consumer 的 init flags 仍是 env（`MGPU_OWN_*`）。下一步可让 consumer 首次建 context
   前读共享帧 `kFrameMvJittered` 自动设 `JITTERED_MV`（先要解决 PBZ 的 -3 现象，
   怀疑与 jitter 约定/库版本有关，需单独 A/B）。`HIGH_RES_MV` 在该 SDK 已 deprecated，可忽略。
2. **`sl::Constants` v1/v0 结构提升**：我们只读 v1 字段，暂不受影响；若将来读 v2 尾巴
   （`minRelativeLinearDepthObjectSeparation`）需按 `Streamline_Inputs.cpp:66-82` 拷贝提升。
3. ~~**插值 rect 用 HUDless extent**~~ —— **已实现**（协议 v5）：见 §3.16。PBZ 的真机验证看
   `[own] interp rect ...` / `sl: MV/depth unified ...`；若 HUDless extent == 画布则恒为全屏（无变化）。
4. **SL 车道不走 `XEFG_SWAPCHAIN_INIT_FLAG_USE_NDC_VELOCITY`**：保持现状（MV 按
   `mvecScale × MV 分辨率` 换算到像素）。
5. ~~**MV/depth 尺寸差大时 resample**~~ —— **已实现**（`MvResample`，见 §3.17）：grid 比例差
   >12%（或宽高比差>2%）自动重采样 MV 到 depth 网格；失败回退裁剪。注意 shim 部署目录要有
   `shaders/mv_depth_upscale.cso`（与 `depth_to_r32.cso` 同批）。
6. ~~**SL1（sl.interposer 1.x）标题**~~ —— **已加版本守卫**（§3.13）：读到 major==1 时不装
   SL2 钩子并打印告警。完整 SL1 输入车道（`sl1::` ABI + 缓存 tag + evaluateFeature 重放
   constants）仍未实现；若以后真要支持 SL1 标题，按 §2.7 E 补一套 `sl1::` 钩子。
7. ~~**`dontRecalc` 粘滞兜底**~~ —— **已实现**（§3.14）。
8. **XeFG 初始化前置语义**：消费端 `own_presenter` 直接用 internal Execute，不走
   `XeFG_Dx12::Activate()` 的 `IsLowResMV||nativeAA||ForceFGRenderSizeMVs` 门，因此不会因
   dilated MV 拒绝激活；但 §2.7 B 的语义仍成立：dilated MV = 输出分辨率 MV 网格，
   `mv_scale` 必须按该网格传（我们的 extent + orig 网格规则已覆盖）。若以后换回公开 swapchain
   API，要补这个门（或 `ForceFGRenderSizeMVs`/`IgnoreInitChecks` 等价开关）。
9. **`slDLSSGSetOptions` 结构版本截断读取 / `slDLSSGGetState` 字段**：
   我们的 fake_set_options 已按 `structVersion>=2` 读 `numFramesToGenerate`；
   fake_get_state 写 v1/v2 字段。若 PBZ 菜单读 `numFramesToGenerateMax`（我们写 1→2x，
   有意保持输入速率原生），保持现状；不要照抄 OptiScaler 的“报 XeFG max”否则游戏会按 4x 输入。
10. ~~**PCL 停帧检测**~~ —— **已实现告警**（§3.15）；`eRenderSubmitStart → evaluateState`
    仍不复制（跨进程消费端停 FG 由 consumer fg gate/1X 管）。
11. **已知与本轮改动无关的基线测试失败**（工作树既有）：`test_fg_contract.cpp:66`
    `MGPU_PRODUCER_VERSION(7) != 6u`、`test_xm_protocol.cpp` 的 canonical 期望
    （`kXmUnsupportedConsumerTex/NoPatch`）—— 与本次 SL/XeFG 改动无关；本轮
    `kVersion==6u` 与 `interp_rect_from_frame` 用例通过。
12. **raw SL 数据集采集/重放** —— 最终口径见 **61 号文档**（stream 颜色+FIFO、PF_THREAD=0、fr_codec.cfg=1、HUDless-as-colour、MV 快照、check_dataset.py；最终有效数据集 `pbz_slraw_20261221_052643`）。以下为早期记录：
    - 采集（**必须 1X 真帧 + 连续帧**）：`dump_pbz.bat` 默认走 **stream 颜色（SL HUDless 原始颜色）
      + `MGPU_CAPTURE_ONLY=1` FIFO**（颜色/MV/Depth 同 publication 同 seq，逐帧取不跳帧）；
      WGC 路径（`dump_pbz.bat wgc`）会因 WGC 抓帧/配对偶发丢帧（实测 ~20% seq 跳跃），
      只适合对照。stream 模式需要游戏进程带 `MGPU_SL_HUDLESS_AS_COLOUR=1` 启动
      （脚本会等待退出 PBZ 后用 prod_pbz.bat 带 env 重新启动）。
      另：`dump_pbz.bat` 默认 `MGPU_OWN_REAL_ONLY=1`（1X 真帧，不跑 XeFG Execute/插值）+
      `MGPU_HOST_FG_K=4`（仅让 worker 仍解码 MV/Depth 供 dump）。
    - 采集参数：`tools/perf/win/dump_pbz.bat`
      （一键：`MGPU_DUMP_DATASET`/`MGPU_DUMP_DELAY_MS=10000`/`MGPU_OWN_REAL_ONLY=1`
      + `MGPU_HOST_FG_K=4` —— real-only 使 presenter 不跑 XeFG Execute、每真帧只 Present
      一次，worker 仍解码 MV/Depth 供 dump；`MGPU_DUMP_FRAMES=90`、`MGPU_DUMP_ARENA_MB=3072`
      适配 5GB 显存余量），配 `MGPU_OWN_DIAG=1`；
      同版本重编 producer/consumer（协议 v6）后跑一局，得到 `fNNNNNN_colour.raw`
      （WGC 最终画面，R10）、`fNNNNNN_mv.raw`（R16G16_FLOAT，无损）、
      `fNNNNNN_depth.raw`（R32_FLOAT）、`fNNNNNN_frame.bin`（含 `sl_raw`）、`_meta.txt`。
    - 重放：`fm_fakefg_win --data <dir>` + `MGPU_HARNESS_DATASET_COLOUR=1`
      （还要 `MGPU_HARNESS_RAW_SL=0/1/2` 对照）；消费端现有 A/B 开关：
      `MGPU_MV_SIGN_X/Y`、`MGPU_JITTER_SIGN_X/Y`、`MGPU_JITTER_SCALE`、
      `MGPU_XEFG_TRANSPOSE`、`MGPU_OWN_DEPTH_INV`、`MGPU_OWN_NDC_MV`。
    - 尚未送到的原始资源：**SL HUDless/UI 原始像素**（PBZ 无 ScalingOutputColor）。
      若离线对照显示 WGC 颜色是边缘伪影来源，下一步把 SL lane 的 HUDless（+UI）作为
      colour stream（或 uiMode=4 的 hudless+patch）送消费端；目前 raw 快照已把
      HUDless extent/fmt/state 记录下来先做判断。

