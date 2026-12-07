# 11 记录与标签采集（Record）

## 11.1 职责与边界

把游戏这一帧“我交给 FG 的东西”变成一条**记录**（`MgpuFgFrame` / `FrameDesc`）：
MV、depth、HUDless、UI、backbuffer、相机/矩阵/抖动、MV scale、reset、声明帧数、标志。
记录是**数据**，不是钩子副作用；传输/呈现只消费记录。

边界：不决定 FG 是否开启（那是门控）；不写标题的输出纹理（非法且会黑屏）。

## 11.2 验证版事实

- 记录结构：`faker_fg/fg_internal.h` 的 `MgpuFgFrame`，stream 枚举 7 条
  （BACKBUFFER/MV/DEPTH/HUDLESS/UI_COLOR/UI_ALPHA/OUTPUT_*）；`mgpu_fg_api.h` 是
  fakerFG ↔ producer 的 C ABI（`subscribe/acquire/release`）。
- 采集：`provider.cpp:110-257 harvest()` 逐参数读取：
  - 资源：Backbuffer/MVecs/Depth/HUDLess/UI/UIAlpha/OutputReal/OutputInterpolated；
  - 尺寸：`Width/Height`，缺失时回退 MV 尺寸（`:132-146`）；
  - 标志：DepthInverted/HDR/Reset/CameraMotion/MV active/HiResMV/MvecJittered/
    InvertX/InvertY（`:149-172`）；
  - 相机：near/far/fov/aspect/right/up/fwd/pos + `CameraViewToClip`/
    `ClipToPrevClip`/`PrevClipToClip`（`:178-200`）；
  - `MultiFrameCount` → `declared_frames`（`:202-204`）；
  - `ResourceAlways/NeverProvided_Flags`：若声明 MV never → `MV_SUSPECT`
    （`:206-239`）；
  - `MvecInvalidValue` / `TargetFrameRate`（`:241-245`）；
  - `flags |= CMD_OPEN` 只对 Evaluate 的开放 list 成立（`:248-251`）。
- 多 lane：`provider_evaluate()`（`provider.cpp:396-503`）按 ini 选一条：
  `Upscaler`（DLSS-SR 参数块）/ `DLSSG`（Streamline tag）/ `NVNGX`（DLSS-G 块）。
  CP2077 实测只有 Upscaler lane 给 XeFG 正确的 R32 depth + RG16F MV。
- Streamline lane：`proxy_streamline.cpp:1459-1563` `sl_stage_inputs()` 从
  `sl::ResourceTag` 取；`slSetConstants`（`:1103-1139`）捕获相机/矩阵。
- 去重：`faker_fg.cpp:797-881`：同一 present 的第二条 lane 折叠
  （`g_record_pending` + 100 ms 陈旧阈值），并按 MV/depth 资源指针 + 5 ms 窗去重。
- 每游戏输入修正：`modules/025_input_quirks.inc` + `input_quirks_data.h`（49 条，
  OptiScaler `GameConfigs.cpp` 的子集）。映射包括：
  `ForceUnrealEngine→--fg-far-finite`、`ForceFGRenderSizeMVs→--upsample`、
  `FGXeFGJitteredMV`、`FGXeFGDepthInverted`、`ForceDepthD32S8` 等。
  模式 `off/log/apply`，**验证版默认 apply**；CLI 显式开关永远优先。
  这一层只影响“记录里的语义声明”，不参与 k/pace；重写默认改为 `log`（见 22.5）。
- 配对纯逻辑：`include/mgpu_pair_core.h`（`find_exact`：frame_id 低 12 位 + ms12 圆距；
  `ack_value`；`required_depth`），单测 `tests/pair_core`。重写用 `proto/marker.h` +
  `FrameRing::pair` 表达同一语义。
- 身份：`publish_record` 给记录分配 `seq` 并写 `g_pending_seq`，供 12/17 的 marker。
- marker 盖章 shader：`faker_fg/shaders/marker.hlsl`；生产侧 MV 重采样是
  `faker_fg/shaders/mv_resample.hlsl`（不要混为 marker）。

## 11.3 失败模式 / 已知缺陷

| 编号 | 现象 | 原因 | 处置 |
|---|---|---|---|
| S4 | producer 发布 3 次 / `no_slot` | 多 lane 对同一 present 各发一次 | 保留 pending 去重；记录层再做 seq 去重 |
| S5 | 错误颜色/错误 barrier | 参数块不带 state，程序猜 | 能声明就声明；不能声明走已验证状态并日志 |
| S1 | 不知道 lane 对不对 | `api_mode` 未贯穿日志 | 记录里带 `lane`，指标输出 |
| — | MV 死字段仍被传 | 主机声明 never 但代码仍发 | `MV_SUSPECT` → 消费端切光流（块 15） |
| — | 相机矩阵来自猜的 FOV | 缺 sl/NGX 矩阵 | 有矩阵用矩阵，无矩阵才用 near/far/fov 合成（块 17） |

## 11.4 重写方案

接口（`include/mgpu/proto/`）：

- `FrameDesc`（已有）：`seq/frame_id/qpc_ms/render_w/h/flags`，跨模块最小集。
- `CameraFrame`（已有）：view/projection 分离 + jitter + mv scale + near/far +
  frame_render_ms + reset_history + valid；跨 DLL 用 `Local\mgpu_cam_v1`。
- `FrameRecord`（新增/扩展 `frame_desc.h`）：在 `FrameDesc` 外增加
  `std::array<StreamView, 5>` 与 `lane`/`declared_frames`/`target_fps`/`semantics`；
  `StreamView{dimension, format, width, height, resource, state, valid}`。

采集规则（`src/shim/*_win.cpp` + `producer/` 重写）：

1. **一条 lane**：由 ini/能力选，不 fallback；失败的 lane 明确日志。
2. 所有参数读取“缺失即零”，零表示“未声明”，不是错误。
3. `resetHistory` 只由游戏的声明置位；不把“漏打 tag/跳帧”当 reset（I5 的教训）。
4. 相机优先真实矩阵；分离 view/projection 在游戏侧现场标定（`camera_build.h`）。
5. 记录时间戳统一 QPC ms（与 WGC `SystemRelativeTime` 同源）。
6. 记录层只产出 `FrameRecord` + `MarkerId`；**不**决定发布节奏。

## 11.5 身份与 marker（重要决策）

- 验证版 marker：四角 6×6 块，`payload24 = seq12|ms12` + CRC8（`mgpu_shared.h:314-415`），
  抗滤镜/缩放；配对容差 120 ms（`115_marker.inc:571-578`）。
- 本工程当前 proto：`marker.h` 用**单像素 32-bit**（frame_id 12 + ms 20）。
  优点：简单、无 patch 面积；风险：WGC 缩放/滤镜/压缩可能读错。
- **决策 D-MARKER**：先在真机验证单像素方案；若读数不稳定，按验证版升级为
  四角块 + CRC8（proto 接口不变，只换 payload 编解码与盖章 shader）。
  该升级不影响 12/17 的配对 API。
- marker 盖章的**格式必须与颜色源一致**：重写 WGC/背缓冲是 BGRA8（UINT 视图），
  验证版是 FP16；用错格式会写不进/读不出。当前 `producer_sink_win.cpp` 硬编码
  `DXGI_FORMAT_R8G8B8A8_UINT`，接 FP16 源时必须按 `GetDesc().Format` 选择。

## 11.6 验收

- 离线：`tests/test_proto.cpp`（marker 编解码/容差/present-id）；
  `test_camera_build.cpp`（矩阵分解）；`test_xefg_constants.cpp`（常量映射）。
- Windows：注入后日志 `record: seq=… lane=… mv=WxH/fmt depth=…` 每帧一行（限频）。
- 真机：`acq_ok ≈ cap` 且 `cam_valid=1`；`pair exact% > 99`；`MV_SUSPECT` 时
  光流接管且无黑屏。

## 11.7 当前状态

- 接口/垫片/记录粘合已有（`src/shim/producer_sink_win.cpp` 等，MSVC 编链过）。
- **P0-4/P1-2 已处理（2026-12-04）**：`producer/faker_fg` 的 25 个旧仓副本已删除；
  记录改为 `src/shim/dlssg_provider_win.cpp` 填 `MgpuFgFrame` → `src/runtime/fg_api_win.cpp`
  的 `fg_publish()` 同步投递给 `xess_mfg_producer.dll`（方案 A）；`mgpu_win_shim` 已整库链进 fakerFG。
- 待补：把 `FrameRecord` 的 `lane/semantics` 贯通到指标（块 19）。
