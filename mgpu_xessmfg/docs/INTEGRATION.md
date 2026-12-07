# 集成与交接（组件可编/可测；协议与控制接线待完成）

> 本工程已把组件以自有实现重写，并通过当前环境可做的验证：
> Linux 离线单测（34 套全绿）+ Windows MSVC 编/链/运行（**待 Windows 验证**）。
> **但“组件完成”不等于“链路接通”**：当前 producer/consumer 各用一套协议
> （`MvDepthRing` vs `XmConsumer`），且 `consumer_main` 的控制输入是行为规格骨架。
> 真机前先按 `docs/rewrite/12_SHARED.md` 12.6 统一协议，再按 18.11 接控制。

## 1. 组件清单（自有实现，路径 + 验证）
| 组件 | 文件 | 验证 |
|---|---|---|
| 基础件 marker/present-id/frame-desc | `include/mgpu/proto/` | 单测 |
| 控制核 限帧/门控/档位/三态 | `include/mgpu/core/`, `src/fsm.cpp` | 单测 |
| 传输 环/队列/抽干/抓取抽象/可插拔配对 | `include/mgpu/transport/`, `src/frame_ring.cpp` | 单测 |
| 呈现 策略/presenter(+pre-present 钩子) | `include/mgpu/present/` | 单测 |
| 指标 sink/后台写线程 | `include/mgpu/metrics/` | 单测 |
| 运行时 pace/limiter/producer_pipeline/consumer_control/consumer_pipeline/consumer_runtime/work_sampler/cap | `include/mgpu/runtime/` | 单测 |
| WgcCapture | `src/transport/wgc_capture_win.cpp` | MSVC 编+链 |
| MV/depth 共享环 发布+消费(+IPairSource) | `src/transport/mv_ring_win.cpp` | MSVC 编+链+运行 |
| XeSS-FG 后端(含 tag_constants/tag_resource) | `src/fg/xess_fg_backend_win.cpp` | MSVC 编+链+运行 |
| DXGI swapchain 代理 | `src/shim/proxy_swapchain_win.cpp` | MSVC 编+链 |
| DLSS-G provider(导出) + NgxParameter | `src/shim/dlssg_provider_win.cpp`, `ngx_parameter_win.cpp` | MSVC 编+链+运行 |
| marker 盖章(HLSL+C++) | `shaders/marker.hlsl`, `src/shim/marker_stamper_win.cpp` | fxc + MSVC |
| sink 粘合(DLSS-G eval→marker/MV-ring) | `src/shim/producer_sink_win.cpp` | MSVC 编+链+运行 |
| Streamline 相机常量 + interposer 代理 | `src/shim/sl_capture_win.cpp`, `sl_proxy_win.cpp` | MSVC 编+链+运行 |

第三方仅：`third_party/{xess,streamline,ffx,dlss,minhook}` + 自有协议 `third_party/mgpu_shared`。

## 2. 构建
- Linux（可移植层）：`cmake --preset linux-release && cmake --build --preset linux-release && ctest --preset linux-release`
- Windows：`scripts\build_windows.bat`（有 CMake）/ 缺 CMake 自动回退 `scripts\build_windows_cl.bat`；产物目标 `mgpu_win_transport / mgpu_win_fg / mgpu_win_shim`（仅 Windows 编译）。

## 3. `consumer.exe` 接线配方（组件/API 均已就位）
```
窗口 → D3D12 设备 + 命令队列 + swapchain(CreateSwapChainForHwnd, 尺寸=环宽高)
     → D3D11 设备（供 WGC）
     → XessFgBackend.init({d3d12dev, app_swapchain, queue, max_interp, xell?})
     → MvDepthRingConsumer.init(d3d12dev, ring_name)
     → MetricSink + MetricWriter(file) + ConsumerRuntime(ring_consumer, backend, &sink)
     → WgcCapture.init(hwnd, d3d11dev)

主循环：
  PeekMessage；
  drain WgcCapture → 每个 FrameArrival: rt.on_capture(frame_id, qpc_ms)   // 配对入队
  到 vblank:  rt.on_vblank(now_ms, hold, prep)
              prep 内（顺序）：backend.set_interp(k-1)
                               backend.set_present_id(pid)
                               backend.tag_constants(pid, &xefg_consts_from(camera, jitter, reset, frame_time))
                               backend.tag_resource(cmdlist, pid, &resData{Colour|Depth|MotionVectors|Output})
  Presenter 调 backend.present(sync=1)；MvDepthRingConsumer.ack(seq)
```

## 4. 需在真机标定的集成点（无法离线验证）
- **D3D11(WGC 颜色) → D3D12** 的颜色交接：共享 NT 句柄 + 拷贝到 FG 的 Color 资源，及其资源状态切换。
- `CameraConstants`（来自 sl 代理）→ `xefg_swapchain_frame_constant_data_t`（view/projection 约定、jitter、reset、frameRenderTime）。
- `xefg_swapchain_d3d12_resource_data_t` 的 type/validity/base/size/state（Colour/Depth/MotionVectors/Output 各一份）。
- 字体/格式/子矩形与游戏一致（render vs output 尺寸）。

## 5. `producer`(fakerFG.dll) 接线配方
```
导出 DXGI 工厂（CreateDXGIFactory1/2）→ 用 ProxySwapChain 包住真实 swapchain（CreateSwapChainForHwnd 里）
导出 NVSDK_NGX_*（dlssg_provider_win.cpp）→ Evaluate 走 ProducerSink（marker + MV-ring + present_id）
导出/代理 sl.interposer（sl_proxy_win.cpp）→ slSetConstants 走 CameraConstants 捕获
Present 钩子：ProducerPipeline(limiter) → 发布；ProducerSink 已在 Evaluate 入环
```
（DXGI 工厂代理/注入 + MinHook/vtable 细节按现场 API 选择实现。）

## 6. 真机验收
- `acc_p50 ≈ tick`（生产侧限帧精度，取自 producer 日志 acc_p50）
- `K_drop_oldest ≈ 0`、`K_skip_empty` 仅在欠供时 >0
- `K_df_out_hz ≈ C`（如 120）

## 7. producer 运行时（本工程已落地、可编译）
`fakerFG.dll` 内新增 `src/runtime/producer_runtime_win.cpp`：
- 打开/创建共享 `DfSync`（`Local\\mgpu_df_sync_v1`，消费者拥有 pace、生产者只读）；
- `ProducerPacer`（可移植，`include/mgpu/runtime/producer_runtime.h`，已单测 25 断言）
  把限帧接到 Present 入口：`before_present` 读 pace+presented_seq 决定等待，`after_present` 推进节拍；
- 首次引导建 MV/depth 共享环 + `MarkerStamper`(CSO 由外部提供) + `ProducerSink`，
  并 `dlssg_set_sink` 注入 DLSS-G provider。

**对钩子暴露的两个导出**（DXGI/Present 钩子在真机接通时调用）：
```
void* MGPU_ProducerBootstrap(ID3D12Device*, u32 w, u32 h, u32 mv_fmt, u32 depth_fmt,
                             const void* marker_cso, size_t cso_size, const wchar_t* ring_name);
mgpu::DfSync* MGPU_ProducerSync();   // 取共享同步块指针（含 pace / presented_seq）
```

**consumer 侧环境变量**（`mgpu_consumer.exe`）：
- 默认：`DfSync.pace` 无效 → producer **直通**（不限帧，安全冒烟）。
- `MGPU_PACE=1` 开启限帧；`MGPU_REFRESH_HZ`（默认 240）、`MGPU_K`（默认 2）。
  producer 的 tick = k·(1e6/refresh)，即把游戏输入限到 refresh/k Hz。

**仍差的一步（真机）**：`CreateSwapChainForHwnd`/Present 的 DXGI 钩子——把游戏 swapchain
换成 `ProxySwapChain`、调用 `MGPU_ProducerBootstrap` 并让 `on_before_present` 真正被 Present 触发，
同时确保游戏走 `nvngx_dlssg` 别名的 `NVSDK_NGX_D3D12_EvaluateFeature`（否则不进环）。

## 8. 跨 DLL 相机通道（sl → producer）
- 命名共享块 `Local\mgpu_cam_v1`（`sizeof(CameraFrame)`）：**producer 创建清零**，**sl 代理写入**。
- `sl.interposer.dll`（`sl_proxy_win.cpp`）在 `slSetConstants` 里用 `camera_from_vp()` 把合并的
  `cameraViewToClip` 分解成 `(view, projection)`（`include/mgpu/proto/camera_build.h`，已单测 16 断言），
  写入该块；`ProducerSink` 发布时若自身 `cam_.valid==0` 就用块里的相机填槽。
- 相机数学约定（行/列、z 方向）需真机标定；`build_projection` 支持反向 Z。
- 部署（可选，默认关）：`MGPU2_DEPLOY_SL=1 ./scripts/deploy_cp2077.sh`
  → 原 `sl.interposer.dll` 备份为 `sl.interposer_real.dll`（我们的代理以它作后端）。
- 代理导出覆盖：18 个核心 `SL_API`（`slInit/slShutdown/slSetTag/slSetTagForFrame/slSetConstants/
  slGetFeatureFunction/...`）。**不含 Vulkan 专用 `slSetVulkanInfo`**（D3D12 游戏不导入）。
  若目标游戏导入其它未转发导出，需按 `sl_core_api.h` 补齐。

## 9. CameraFrame → XeSS-FG 帧常量（约定开关）
`include/mgpu/fg/xefg_constants.h`（可移植，13 断言）：把 `CameraFrame` 映射成
`xefg_swapchain_frame_constant_data_t`（row-major view/projection、抖动、MV scale、reset、帧时），
`XefgConstConfig` 提供现场开关。`mgpu_consumer.exe` 用环境变量切换（无需重编）：

| 变量 | 作用 |
|---|---|
| `MGPU_TRANSPOSE=1` | 源矩阵列优先 → 转置为 row-major |
| `MGPU_JITTER_SIGN=-1` | 抖动 X/Y 取反 |
| `MGPU_JITTER_SCALE=1` | 抖动缩放（源单位非 [-0.5,0.5] 时用）|
| `MGPU_MV_SIGN=-1` | MV scale X/Y 取反 |
| `MGPU_PACE=1` / `MGPU_REFRESH_HZ` / `MGPU_K` | 开启限帧 / 面板刷新率 / 倍率 |

## 10. 真机首跑：自检日志 `[self]` 解读
`mgpu_consumer.exe` 每 ~60 帧打印一行：
```
[self] head=<seq> slots=<n> acq_ok=<新帧次数> none=<空轮次数> cap=<WGC捕获数> \
       cam_valid=<0/1> pid=<present计数> mv=<W>x<H>/fmt<DXGI_FORMAT> depth=<W>x<H>/fmt<DXGI_FORMAT>
```
| 现象 | 含义 / 下一步 |
|---|---|
| `slots=0` | 环没建 → 游戏没走 DLSS-G 到我们的 `nvngx_dlssg.dll`（或没开 DLSS-FG） |
| `head` 不增长 | 生产端未发布 MV/depth（`MGPU_ProducerEnsureFromEval` 未触发/设备未取到） |
| `acq_ok=0` 且 `none>0` | 环在但无新帧 → 生产端没 publish |
| `cam_valid=0` | 相机没进来 → 未部署 `sl.interposer`（`MGPU2_DEPLOY_SL=1`）或游戏没调 `slSetConstants` |
| `mv/depth fmt` 非预期 | 格式假设（R16G16_FLOAT/R32_FLOAT）不符 → 改 `MGPU_ProducerEnsureFromEval` |
| `cap=0` | 没抓到游戏窗口颜色（exe/窗口名不匹配） |
| `acq_ok≈cap` 且 `cam_valid=1` 且格式对 | 链路通 → 开 `MGPU_PACE=1` 验收 `acc_p50≈tick` |

推荐顺序：先最小部署（不碰 dxgi/sl）确认 `slots>0 且 head 增长`；再上 SL 让 `cam_valid=1`；
最后按画面用第 9 节约定开关 + 第 10 节格式表标定，再开限帧。




