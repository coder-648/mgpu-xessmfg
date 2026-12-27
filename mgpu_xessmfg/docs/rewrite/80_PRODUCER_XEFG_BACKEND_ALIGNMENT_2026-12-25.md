# 80 生产侧引入 XeFG 后端与 OptiScaler 对齐（2026-12-25）

> 状态：**保留引入（路线 A）**。游戏侧根因（Wuchang HDR）已定位并记录；本文整理生产侧
> （游戏进程内 `fakerFG` + `xess_mfg_producer`）在本轮发生的结构性变化、开关地图、与 OptiScaler
> 的逐项对照，以及待办。过程数据见 `78_LATENCY_ROUND_SUMMARY_AND_PBZ_HANDOFF_2026-12-25.md`
> 第三十~四十三批。

## 1. 为什么要引入（结构性缺口）

生产侧原来的形态只有“**采集 + 传输**”：SL tag lane 采 MV/depth/常量 → producer 跨卡送到消费端，
消费端 XeFG 做插帧。但多数（UE5）游戏**只有运行在 FG 态时才给完整 FG 输入**（MV / depth / HUDless /
相机常量），我们过去靠 `fake SetOptions` 让游戏“以为 FG 开着”，却**没有对应的 FG 输出链路**：
- XeFG 链（`MGPU_OWN_CHAIN=1`）只当 1X 透传用（`set_enabled(false)`，从不喂 tag/常量/SetPresentId）；
- 游戏/引擎侧状态与我们的链路状态不对称，Win+Tab / 改设置等窗口事件暴露成 `ResizeBuffers` 失败。

lock_frame 的 `faker_fg` 是完整后端：**DLSS-G/Streamline 输入 → XeFG 输出**（生产端自己跑 XeFG），
我们按这个把生产侧补成同样的结构，但按需求**输出保持 1X**（不花渲染卡算力做插帧）。

## 2. 现在的生产侧结构

```text
游戏（UE5）
  │ Streamline API（slInit/slSetTag/slSetConstants/slGetFeatureFunction/slDLSSGSetOptions…）
  ▼
[slim shim: sl_proxy_win.cpp]  采集 + 快照 + 假 DLSS-G 玩家
  │   ├─ 逐帧 stage: MV / depth / HUDless + camera constants（view/proj/jitter/mvScale/reset）
  │   ├─ mgpu_sl_fg_publish()  → producer 跨卡发布（原路径，消费端插帧）
  │   └─ mgpu_sl_xefg_tag()    → 本次新增：给进程内 XeFG 后端的快照（含 view 矩阵）
  ▼
[dxgi_hook_win.cpp]  链与呈现
  │   ├─ 建链：MGPU_OWN_CHAIN=1 → libxess（XeFG）建链交给游戏 + 真链 vtable 钩子
  │   │      （无边框 desc：Windowed/去 ALLOW_MODE_SWITCH/STRETCH；全屏模拟；GetFullscreenDesc 钩子）
  │   ├─ Present：feed_xefg_chain()  → TagFrameConstants → SetPresentId → TagResource(BACKBUFFER rect)
  │   ├─ ResizeBuffers：wait_game_queue_idle → keep_flags → (Activate→Deactivate) → resize →
  │   │      成功后 set_enabled(false)+set_interp(1)+pause10 → 通知 producer（reset pending + 暂停 10 帧）
  │   └─ SetColorSpace1 日志（HDR 切换诊断）
  ▼
[xess_fg_backend_win.cpp]  XeFG 后端（libxess_fg 动态加载，XessFgBackend）
      init(desc) / tag_frame(MV+dp+HUDless+constants) / tag_backbuffer_rect /
      set_present_id / set_enabled / set_interp / last_status / enable_log(-> mgpu_xefg_lib.log)
  ▼
[producer xm_*]  跨卡传输（不变）：MV/DP/colour(stream)/fence/plan；新增 MgpuProducerOnSwapchainResize
```

## 3. 与 OptiScaler 的逐项对照

| OptiScaler | 我们 |
|---|---|
| `Streamline_Hooks.cpp:287`：`activeFgInput==DLSSG` 时从 `slInit.featuresToLoad` 删掉 `kFeatureDLSS_G`（不加载插件） | `MGPU_STRIP_DLSSG=1`（Wuchang 默认） |
| `hkslGetFeatureFunction(DLSS_G, slDLSSGSetOptions/GetState)` → dummy；`slSetFeatureLoaded(DLSS_G)`→eOk | `MGPU_FAKE_SL_PLAYER=1`（`fake_set_options/fake_get_state`） |
| `hkslSetTag/hkslSetTagForFrame`：记录到输入层后仍转发 `o_slSetTag` | 同样先采集再转发 |
| `XeFG_Dx12::CreateSwapchainInternal`：`D3D12InitFromSwapChainDesc` + `GetSwapChainPtr`，`initFlags` 含 INVERTED_DEPTH 等 | `own_chain_try()` 同两步；`depth_inverted=true` |
| 交给游戏 **库自己的链对象** + vtable detour（`FG_Hooks::HookFGSwapchain`） | `g_chain.proxy_swapchain()` 即库对象，`hook_swapchain()` patch 其 vtable |
| `Dispatch()`：`!IsActive() || IsPaused()` 不发；顺序 `TagFrameConstants → SetPresentId → TagFrameResource(BACKBUFFER rect)` | `feed_xefg_chain()` 同门控/同顺序；`pause=10` 对应 `UpdateTarget()` |
| `constData`：viewMatrix 由 camera basis 构造，`XMMatrixPerspectiveFovLH`（dinv 换 near/far） | `MgpuSlXefgTag.view/has_view` + LH 投影（dinv 换 near/far） |
| `Activate()` = `SetEnabled(true)`；Dynamic-MFG 1X = `SetGenerationOff`（`SetEnabled(false)`，仍活跃） | FG 开边沿 `set_interp(1); set_enabled(true); set_enabled(false)`（**输出保持 1X**，本项目的差异点） |
| `hkResizeBuffers`：`WaitForFGQueuesIdle` →（active 时）`UpdateTarget(); Deactivate()` → resize → 成功再 `Deactivate(); UpdateTarget()` | `wait_game_queue_idle()` + `set_enabled(true→false)` + 成功后再 `set_enabled(false)/set_interp(1)/pause=10` |
| 链 flags：沿用原 flags（XeFG 去 ALLOW_MODE_SWITCH；DLSSG 保 ALLOW_TEARING） | `keep_flags_for_resize()` |
| borderless：`SetFullscreenState` 伪造 + 改动延后到下一 Present | `detour_set_fullscreen_state` swallow + WS_POPUP；`GetFullscreenState/GetFullscreenDesc` 伪造 |
| `hkFGRelease` 旧后缓冲/旧链引用保护、`FGPreserveSwapChain` | **未做**（见 §6 待办） |
| 生成真实插帧（2x/3x） | **不做**：`set_enabled(false)` 全程 1X（实验开关 `MGPU_XEFG_ACTIVE=1` 可临时真 active 用于诊断） |

## 4. 开关地图（Wuchang 默认见 `prod_wuchang_inst.bat`）

| 键 | 默认 | 作用 |
|---|---|---|
| `MGPU_OWN_CHAIN` | 1 | libxess 建链交给游戏（`own_chain_try`，`CreateSwapChain` v1 与 `ForHwnd` 两个入口） |
| `MGPU_BORDERLESS_CHAIN` | 1 | own-chain 失败时的回退：自建无边框链（去 ALLOW_MODE_SWITCH/Windowed/STRETCH） |
| `MGPU_FORCE_BORDERLESS` | 0 | 另一条回退：吞 SetFullscreenState + WS_POPUP |
| `MGPU_STRIP_DLSSG` | 1 | `slInit` 不加载 `sl.dlss_g` 插件（对齐 OptiScaler DLSSG 输入） |
| `MGPU_SL_LOAD_PLUGIN` | 0 | 1=允许插件加载（旧方案；与 fake SetOptions 组合会留下未关闭的引用） |
| `MGPU_FAKE_SL_PLAYER` | 1 | `slDLSSGSetOptions/GetState` 由我们答 |
| `MGPU_GAME_FG_IGNORE` | 0 | 1=忽略游戏 eOff（旧 FG-off 配方；FG 真开方案下必须 0） |
| `MGPU_XEFG_ACTIVE` | (删) | 实验：生产端 XeFG 真 active（2x，诊断用；`prod_wuchang_inst.bat` 每轮自动删除） |
| `MGPU_DXGI_HOOKS` / `MGPU_SL_ARCH` | (删) | bisect 用；prod 脚本每轮自动删除 |
| `MGPU_COLOUR_PROTO=stream` / `DMA=1` / `PACKED=1` / `MVDP_DMA=1` / `STREAM_FENCE=1` | 定版 | 跨卡传输（V29 split fence） |

日志新增：`dxgi: xefg feed id=… tagged=… setid=… last(fp=… en=… res=…)`（2s 一行）、
`dxgi: SetColorSpace1(<cs>) -> hr=`、`dxgi: keep_flags …`、`dxgi: backbuffer refs (cur=N): …`、
`mgpu_xefg_lib.log`（XeFG 库自身日志，err 级如 `Back buffers have outstanding references`）。

## 5. 游戏侧根因记录（Wuchang，厂商问题）

- 现象：Win+Tab（或游戏内切 HDR）时 UE5.1 `SwapChain1->ResizeBuffers … DXGI_ERROR_INVALID_CALL`（
  `WindowsD3D12Viewport.cpp:384`）或 `GetDeviceRemovedReason … DXGI_ERROR_ACCESS_DENIED`（`D3D12Submission.cpp:984`）。
- 关闭 **HDR**（游戏内/系统）后一切正常 → 根因是明末自实现 HDR（`fmt=24 R10G10B10A2` + `SetColorSpace1`
  G2084/P2020，绕过引擎开关）+ 该形态下 FSR 系 FG 本就失效（游戏内提示）；lock_frame 文档
  `FAKER_FG_PORT.md §12.5` 早已记录「Wuchang 开 FG 必须 HDR off」。`fg_governor` 之前记录的异常
  （`Back buffers have outstanding references`）在 HDR 开启时由 XeFG 链的 Resize 触发。
- 结论：**Wuchang 测试一律 HDR OFF**（写进测试步骤）；该崩溃不作为我们链路的缺陷追。

## 6. 待办 / 已知问题

1. **消费端拿到 plan 但 producer 不发布**（第四轮末）：HDR 关后 consumer 可起（`epoch=14 ACTIVE`），
   但 producer `no consumer transport plan -> idle` / `pub=0`，consumer `stream starve -> 1X`。
   上一轮该现象伴随 `MGPU_XEFG_ACTIVE=1` 残留（FG 反复 eOff/eOn、`last res=-12`）；已清残留 +
   每轮自动删该键，需在干净配置下复测；若仍复现，查 `tx::poll` / `g_fg_quiet_until_ms` 门控与
   `api_present` 早退（生产侧 `frames=1` 每窗口）。
2. `hkFGRelease` 旧后缓冲/旧链引用保护（OptiScaler）未移植。
3. `dummy_get_state`：OptiScaler 在非 active 时报 `numFramesActuallyPresented=1`（我们固定 2）。
4. `MGPU_XEFG_ACTIVE=1`（真 active 2x）待确认是否影响 FG 稳定性（`-12 MISMATCH_INPUT_RESOURCES`
   出现在 active 模式；1X 默认应为 `res=0`）。
5. 后续扩展：其他输入 lane（Upscaler / NGX / FSR）→ 复用同一 XeFG 后端接口（`tag_frame` + 快照来源可换）。

## 7. 本轮涉及文件（仓库 / 镜像一致）

- `include/mgpu/fg/xess_fg_backend.h`, `src/fg/xess_fg_backend_win.cpp`（`XefgFrameTag`, `tag_frame`,
  `tag_backbuffer_rect`, `enable_log` 文件输出）
- `include/mgpu/shim/sl_xefg_bridge.h`, `src/shim/sl_proxy_win.cpp`（快照、`mgpu_sl_xefg_tag`,
  `mgpu_sl_xefg_fg_on`, view 矩阵, `g_last_enabled` 初值 false）
- `src/runtime/dxgi_hook_win.cpp`（own chain、无边框链、全屏模拟、keep_flags、queue-idle wait、
  feed/pause/active、resize 处理、SetColorSpace1/backbuffer refs 日志）
- `src/transport/xm_producer_win.cpp`（`MgpuProducerOnSwapchainResize`、`DropSwapchainRefs` 含
  `colour_reset_pending`）
- 脚本：`prod_wuchang_inst.bat` / `run_wuchang_inst.bat` / `cons_wuchang_inst.bat`、
  `wuchang_noplug_fg.bat`、`wuchang_xefg_active.bat`（诊断）、`wuchang_bisect_*.bat`（过程）
- 文档：`78_…md` 第三十~四十三批（过程）、本文（整理）
