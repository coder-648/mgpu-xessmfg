# 106 — 下一对话交接：FSR 输入 → FSR 输出落地（从 S0 探针开始）

> 上一轮：`105_ROUND_SUMMARY_RELEASE_V1_2026-12-28.md`（v1.0.0 已发布，`main = 9877c6df`）。
> 方案依据：`104_FSR_IN_FSR_OUT_OPTISCALER_REVIEW_AND_PLAN_2026-12-28.md`（OptiScaler 通读 + S0/S1/S2 + 7 条坑）。
> 背景：`103_NEXT_FSR_FSR_DUALGPU_OPTISCALER_2026-12-28.md`。

## 1. 目标（本话题唯一目标）

让 **A 卡（6750 GRE）当渲染卡** 的游戏也能走双卡补帧：**FSR 输入（游戏自己的 FSR3 FG 请求）→ 跨卡 → FSR 输出（消费卡用 FSR3 FG 插帧）**。
现有链路只覆盖 N 卡游戏（靠 DLSS-G / SL tag 触发，输出用 XeSS-FG）。

已定路线（104 §4）：**A = 复用游戏自带的 FSR3 FG 抓流 + 现有 xm 跨卡传输 + 消费卡 FSR3 FG + our own presenter**。
排除：方案 C（注入 OptiScaler，与我们的 dxgi 代理冲突、也不解决跨卡）。

阶段：

| 阶段 | 内容 | 回退开关 |
|---|---|---|
| **S0** | FFX API 探针（只观察，不改行为），在 6750 GRE 上抓一条游戏 → FSR3 FG 的 `ffx*` trace | `MGPU_FSR_TRACE=0`（默认 0） |
| **S1** | FSR 输入 → **现有 XeFG 输出**（消费端零改动） | `MGPU_FSR_LANE=0` |
| **S2** | 消费端换 **headless FSR3 FG 输出**（`NO_SWAPCHAIN_CONTEXT_NOTIFY`） | `MGPU_FG_OUTPUT=xefg` |

## 2. 开工前必须知道的现状（不要踩）

1. **v1.0.0 已发布**（`main = 9877c6df`，tag 由用户手动打）。新工作请开分支（如 `exp/fsr-lane`），别在 `main` 上直接改；
   合并前必须保证 xefg 路径零回归（五款游戏基线 md5 与 102 §10.1 的行为一致）。
2. **消费端当前只认 XeFG**：`include/mgpu/fg/backend.h` 的 `IFgBackend` 是「经代理 swapchain present」的旧抽象，
   **不等于**现在 `own_presenter_win.cpp` 的实际用法（`own_presenter_win.cpp` 直接调 `XessFgBackend::Execute(ctx, list, ep)`，
   批级 `first/count`、`Present(1,0)` + waitable、`k` 帧铺 k 个 vblank）。S2 要接的是**后者**（`src/fg/xess_fg_backend_win.cpp` 同层新增 `fsr3fg_backend_win.cpp`），
   不要试图往 `IFgBackend` 里塞。
3. **输入侧已有统一发布函数**：`mgpu_sl_fg_publish(cmd, colour, hudless, depth, mv, mw, mh, jitx, jity, mvscalex, mvscaley, hudw, hudh, ui, uiw, uih)`
   （`src/shim/sl_proxy_win.cpp:1204` / 定义在 `src/shim/dlssg_provider_win.cpp:323`，由 `tests/...` 与 `dlssg_provider_win.cpp` 内部消费）。
   FSR 车道抓到的字段应尽量走**同一个函数**，这样 xm 传输 / 同槽同 fence / pair2 / 自动 k 全部白拿。
4. **shim 现有钩法**（照抄）：`sl_proxy_win.cpp` = MinHook 原地钩 `sl.interposer.dll` 导出（不替换 DLL）；
   `ngx_host_bridge_win.cpp`（kernel `GetProcAddress` 路由）+ `ngx_exports_win.cpp`（导出/架构伪装）= 目前 NGX 的钩法；
   `fakerFG.dll` 只是 `dxgi.dll` / `nvngx_dlssg.dll` 的别名本体。FSR 车道同理：**MinHook 原地钩已加载的 FFX 模块导出**，
   自己不做代理 DLL（不新增 `amd_fidelityfx_dx12.dll` 假 DLL，避免和游戏的加载顺序打架）。
5. **资源契约（不要改）**：16 槽共享环、协议 v8、跨卡 fence、`MGPU_STREAM_FENCE=1`、colour `fr_direct`（R10）、
   MV 逐位无损、depth 默认 FP16 近似（`MGPU_DEPTH_FP16=0` 逐位无损）；MV/depth 保持**渲染分辨率网格**（不要报成 FSR 内部降采样网格）。
6. **UI 合成不做**（102 定论，`MGPU_UI_OFF=1`）。FSR 车道的 `HUDLessColor` / `REGISTERUIRESOURCE_DX12` / `GetInterpolationTexture` 抓下来只落 trace，不接合成。
7. **自动 k 不动**（只由 gpu_busy 决定；FSR 车道的 `k` 上限需实测确认，见 §5）。

## 3. S0：探针（第一个对话就能做完）

**目的**：把「游戏到底怎么用 FSR3 FG」变成事实表，而不是猜。

**做什么**：

1. 新增 `src/shim/ffx_lane_win.cpp` + `include/mgpu/shim/ffx_lane.h`（只读探针版）：
   - `ffx_lane_install()`：在 `dxgi.dll` 的 `CreateDXGIFactory*` / `D3D12CreateDevice` 之后（或模块已加载时立刻）
     枚举已加载模块，匹配 `amd_fidelityfx_dx12.dll`、`amd_fidelityfx_framegeneration_dx12.dll`、
     `amd_fidelityfx_upscaler_dx12.dll`、`ffx_backend_dx12_x64.dll`、`ffx_frameinterpolation_x64.dll`
     （大小写不敏感；也检查 exe 自身静态链接的 `ffx*` 导出）。
   - MinHook 钩以下导出（不存在就跳过，逐条记日志）：
     `ffxCreateContext`、`ffxDestroyContext`、`ffxConfigure`、`ffxQuery`、`ffxDispatch`、`ffxCtxDispatch`、
     `ffxCreateBackendDX12`（3.0 车道）+ 老 12 导出（`ffxFrameInterpolation*` / `ffxCreateContext` 于 `ffx_frameinterpolation_x64`）。
   - `MGPU_FSR_TRACE=1` 时对每个调用落一行：`模块名 | 导出 | descType/flag | 关键字段 | 当前 frameID | 线程 | QPC`。
     逐 descType 打印字段（照 104 §2.5 的清单，**只读、不改行为**）：
     - `ffxCreateContext(desc)`：`type`（`FFX_API_CREATE_CONTEXT_DESC_TYPE_FRAMEGENERATION` / `_UPSCALE`）、
       `flags`（`DEPTH_INVERTED/DEPTH_INFINITE/HDR/JITTER_CANCELLATION/DISPLAY_RESOLUTION_MV/…`）、`maxRenderSize`、`maxUpscaleSize`、
       `fp16Display`、`version`；
     - `ffxConfigure(FrameGeneration)`：`frameGenerationEnabled`、`HUDLessColor`（记资源指针+desc W/H/format）、
       `generationRect`、`frameID`、`onlyPresentGenerated`、`callbacks`（记 presentCallback / frameGenerationCallback 是否非空）、pNext 链（按 structType 打印）；
     - `ffxDispatch(FrameGenerationPrepare / .V2)`：`renderSize`、`jitterOffset`、`motionVectorScale`、`frameTimeDelta`、
       `cameraNear/Far/FovY`、`viewSpaceToMetersFactor`、`depth` / `motionVectors` / `framingChange` / `resolution` 的指针+desc；
     - `ffxDispatch(FrameGeneration)`：`presentColor`（指针+desc）、`outputs[0..3]`（指针+desc）、`numGeneratedFrames`、`reset`、`generationRect`；
     - `ffxQuery`：`INTERPOLATIONCOMMANDLIST / INTERPOLATIONTEXTURE / GPU_MEMORY_USAGE / …`（按 queryType）；
     - `ffxCreateContext(FrameGenerationSwapChain*)`：**关键判定**——游戏是否把 swapchain 交给 FFX 托管
       （是 ⇒ FSR 车道与「own presenter」冲突要额外处理，见 §5-1）。
   - trace 输出：`%GAME_DIR%\fsr_trace_<pid>.log`（与 `fakerFG.log` 同目录），一帧一行的摘要 + 全量细节开关 `MGPU_FSR_TRACE_FULL=1`。
2. 构建接线：`CMakeLists.txt` 的 `mgpu_win_shim`（:215）加入新源文件（`fakerFG` 对 `mgpu_win_shim` 做了 `/WHOLEARCHIVE`，见 :430-432，所以静态库里定义的钩子一定会被链进 `fakerFG.dll`）；
   安装点：`src/runtime/producer_dll_win.cpp:36/43/50` 里 `mgpu_dxgi_hook_install(); mgpu_shim_install_hooks_once();` 之后加 `ffx_lane_install()`。
   **注意时机**：FFX DLL 常常晚于设备创建才被游戏 `LoadLibrary` → 要**惰性重试**（每次 `CreateDXGIFactory*` / `D3D12CreateDevice` / 首个 `nvngx` 或 `slSetTag` 调用时再扫一遍已加载模块，已装过的导出跳过），不要只在 attach 那一刻扫一次。
3. 运行：**6750 GRE 当主力卡** + 任意 DX12 + FSR3 FG 的游戏（优先选一个 FSR3 FG 老游戏如 Cyberpunk 2077 的 FSR3 模式 / 或自带 FSR3 FG 的 UE5 游戏），
   开关 `MGPU_FSR_TRACE=1`，进游戏开 FSR FG 玩 30 秒 → 回写 104 §2 的「实测确认」表。
4. 回写文档：`107_FSR_TRACE_<date>.md`（模块名、API 版本、字段、网格/格式、是否 swapchain 托管、是否查 interpolationTexture）。

**S0 验收**：一张表能回答 —— 走 3.1 FFX API 还是 3.0 legacy；depth/MV 的格式与**网格尺寸**；HUDless 是否有；swapchain 归谁；
每帧调用顺序（CreateContext → Configure → Dispatch Prepare → Dispatch FG → Present）与 frameID 语义。

**S0 不做**：不改任何现有行为；不装 XeFG/FSR 输出；不碰 own presenter。

## 4. S1：FSR 输入 → 现有 XeFG 输出

**目标**：游戏开 FSR FG → 我们抓到 colour/MV/depth → 跨卡 → 消费卡 XeFG 插帧 → own presenter 上屏。**消费端不改一行**。

1. `ffx_lane_win.cpp` 转成「接车道」：
   - 命中 FSR FG（`ffxDispatch(FrameGenerationPrepare)` 或老车道 `Dispatch`）时，把本帧字段填进
     `DlssgEvalInput`（`include/mgpu/shim/dlssg_sink.h:12`）：`command_list / color / hudless / depth / motion / ui / jitter / mv_scale / width / height / lane=3(FSR)`；
     `lane` 新增枚举值（1=SL tag、2=NGX、**3=FSR**），日志与 trace 按 lane 区分；
   - 走 `mgpu_sl_fg_publish(...)`（同槽同 fence；发布点建议在 `ffxDispatch(FrameGeneration)`，即游戏把本帧 colour/presentColor 交出来的那一刻，
     和 SL 车道在 `slSetTag` 之后发布同一节奏）；
   - **吞掉 FFX FG 调用**：`ffxDispatch(FrameGeneration)` 直接返回 `FFX_API_RETURN_OK` 且**不真调**内部实现（否则游戏自己会插帧 → 双份）；
     `ffxConfigure(FrameGeneration)` 记下 `HUDLessColor`/`generationRect` 后返回 OK；`ffxDispatch(Prepare)` 可透传也可吞，S1 建议**透传**（FSR 超分与 FG 解耦时风险小），
     但若游戏把超分也走同 context，需要按 descType 白名单只吞 FG 相关。
   - **swapchain 归属**：若 S0 发现游戏用 `SWAPCHAIN_NEW/FOR_HWND`（游戏自己建链、只让我们看到 `scContext`），则保持现状不动；
     若用 `SWAPCHAIN_WRAP` / FFX 托管链，S1 需按 104 §2.1 的做法**用真 factory/queue 建普通 DXGI swapchain 并把 `scContext` 返回给游戏**（`FfxApi_Dx12_FG.cpp` 里 OptiScaler 的写法可直接照搬）。
2. `mgpu_shim.ini` / ini 键：`MGPU_FSR_LANE=1`（默认 0）、`MGPU_FSR_TRACE=0/1`、`MGPU_FSR_DEPTH_INVERTED`（缺省从 CreateContext flags 读）。
3. 验收（在 6750 GRE 渲染 + 3060/3080 Ti 补帧，或反过来先用 N 卡渲染验证逻辑）：
   - `fakerFG.log`：`lane=3` 发布计数、`mv_scale` 合理（不是 1 也不是几千）、`renderSize == colour W/H`；
   - producer：`pair2 strict 100%`、`exec fail=0`、`out p50≈120`、`k` 正常升降；
   - 画面：无重影/无抖动（FSR 的 MV 是 `DISPLAY_RESOLUTION_MV` 还是 render 网格，按 S0 事实决定是否要除以缩放比）；
   - 回退 `MGPU_FSR_LANE=0` 后与 v1.0.0 行为完全一致。

## 5. S2：消费端 headless FSR3 FG 输出

**为什么**：XeFG 是 Intel 的插值器；FSR 输入配 FSR 输出才是同一套运动学（且消费卡若为 A 卡，XeFG 反而要 Intel 运行时）。
**怎么做**（104 §2.4 已确认可行，SDK sample `fsrapirendermodule.cpp:1308` + OptiScaler `Nvngx_FFX.cpp:560-838` 同用法）：

1. 新增 `src/fg/fsr3fg_backend_win.cpp` + `include/mgpu/fg/fsr3fg_backend.h`，与 `xess_fg_backend_win.cpp` **同层**（不是 `IFgBackend`）：
   - `init(device, w, h, flags)`：动态加载 `amd_fidelityfx_framegeneration_dx12.dll`（版本要与游戏/系统一致，**包内自带**一份，见本节第 4 点），
     `ffxCreateContext(FrameGeneration)`：`flags |= FFX_FRAMEGENERATION_FLAG_NO_SWAPCHAIN_CONTEXT_NOTIFY`（头文件在 `mgpu_xessmfg/third_party/ffx/api/include/ffx_api/`）；
     若上游是 FSR 车道，把 CreateContext 的 `DEPTH_INVERTED / DEPTH_INFINITE / HDR / JITTER_CANCELLATION` 原样透传。
   - `prepare(...)`：`ffxConfigure(FrameGeneration)`（`HUDLessColor=nullptr`、`generationRect=renderRect`、`frameID`、`onlyPresentGenerated=1`）
     + `ffxDispatch(FrameGenerationPrepare.V2)`（depth / MV / renderSize / jitter / mvecScale / frameTimeDelta / camera / viewSpaceToMetersFactor）；
   - `execute(first, count, outTex)`：`ffxDispatch(FrameGeneration)`，`presentColor = 本批输入色`、`outputs[0..count-1] = own presenter 的输出槽`、
     `numGeneratedFrames = count`、`reset`、`backbufferTransferFunction`（SDR→SRGB、HDR→PQ + `minMaxLuminance`）；
   - `Execute` 的语义要与 XeFG 对齐：批级 `first/count`、`reset` 时清 history、`Wait` 在 GPU 侧（102 §2 的结论，**不要在 CPU 上自旋等 fence**）。
2. `own_presenter_win.cpp` 里把「调用 XeFG Execute / Present」的两处抽成一个后端 switch（**最小改动**：保持 k/vblank 铺排、waitable、`Present(1,0)` 逻辑完全不变）；
   开关 `MGPU_FG_OUTPUT=xefg|fsr3`（默认 `xefg`，**v1.0.0 行为不变**）。
3. 验收：`out p50≈120`、`exec fail=0`、`real_at_present p50/p90` 不劣于 XeFG 基线、画面无新增重影；
   `k` 上限需实测（FSR3 FG 的 `outputs[4]` 支持最多 3 张生成帧 → k≤4，先按 k=3 验再试 k=4）。
4. 分发：`amd_fidelityfx_framegeneration_dx12.dll` 的许可（AMD FFX SDK 允许再分发，需带 LICENSE）与版本策略要在开放前定；
   若游戏本身也加载同名 DLL，需要避免两份不同版本互相踩（同目录同名即可共用，**要在 S0 确认版本**）。

## 6. 需要先确认/可能踩的坑（104 §5 摘要，S0 会给出答案）

1. 游戏是否把 swapchain 交给 FFX（`SWAPCHAIN_WRAP` / `SwapChainNewDX12`）→ 决定 S1 要不要自己建链并把 `scContext` 还回去。
2. `frameID` 门控：`Configure.frameID` 与 `Dispatch.presentColor` 是否同帧；晚到一帧要按 `frameID` 分槽缓存。
3. `GetInterpolationTexture` / `INTERPOLATIONCOMMANDLIST`：游戏是否依赖（依赖就要回一个合法资源，不能回 null）。
4. HDR：FSR 的 `HDR` flag 与 backbufferTransferFunction；我们 SDR 基线是 R10+SRGB。
5. MV 语义：`DISPLAY_RESOLUTION_MV` vs render 网格；`motionVectorScale` 符号与单位（FSR 允许负缩放/像素单位）。
6. `dilatedDepth/dilatedMotionVectors`：3.1 的 Prepare 是否提供（OptiScaler 老车道没抓，我们自己可以直接抓全）。
7. `k` 上限与 `numGeneratedFrames` 语义（k=4 是否稳定）；`onlyPresentGenerated` 的取值习惯。
8. 与游戏自身 FSR 超分 runtime 共存（同进程 JIT 插件 / 符号冲突）。

## 7. 下一条指令（直接可执行）

> 「在 6750 GRE 当主力卡的环境里做 S0：新增 `ffx_lane_win.cpp` 探针，`MGPU_FSR_TRACE=1` 抓一条游戏 → FSR3 FG 的 ffx trace，写 107 文档。」

## 8. 本轮的文档/代码入口

- 方案与字段清单：`104_FSR_IN_FSR_OUT_OPTISCALER_REVIEW_AND_PLAN_2026-12-28.md` §2.1/§2.4/§2.5/§4
- 现有发布入口：`src/shim/sl_proxy_win.cpp:1204`（`mgpu_sl_fg_publish` 调用点）、`include/mgpu/shim/dlssg_sink.h:12`（`DlssgEvalInput`）
- 钩子安装点：`src/runtime/producer_dll_win.cpp:36/43/50`（三个 `CreateDXGIFactory*` 里紧跟 `mgpu_shim_install_hooks_once()` 之后）
- 现有钩法样板：`src/shim/sl_proxy_win.cpp`（MinHook 原地钩）、`src/runtime/ngx_host_bridge_win.cpp`（kernel `GetProcAddress` 路由）+ `src/shim/ngx_exports_win.cpp`（导出与架构伪装）
- 消费端输出：`src/fg/xess_fg_backend_win.cpp`（Execute 语义）、`src/runtime/own_presenter_win.cpp`（k 帧铺 vblank / waitable / Present）
- 构建：`CMakeLists.txt`（`mgpu_win_shim` :215、`mgpu_win_fg` :192、`mgpu_fakerfg` :410）
- FFX 头文件：`mgpu_xessmfg/third_party/ffx/api/include/ffx_api/ffx_framegeneration.h`、
  `third_party/FidelityFX-SDK-2.4.0/Kits/FidelityFX/framegeneration/include/ffx_framegeneration.h`
- OptiScaler 对照：`third_party/OptiScaler-master/OptiScaler/inputs/FG/FfxApi_Dx12_FG.cpp`、
  `inputs/FG/FSR3_Dx12_FG.cpp`、`framegen/ffx/FSRFG_Dx12.cpp`、`framegen/nvngx/Nvngx_FFX.cpp:560-838`

