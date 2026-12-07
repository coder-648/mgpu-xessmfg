# 组件重写清单（全部为自有实现）

> ⚠ **集成状态**：组件层“可编译/可单测”不等于“已接线”。当前三个已知缺口：
> ① producer/consumer 各用一套协议（`MvDepthRing` vs `XmConsumer`，见 `docs/rewrite/12_SHARED.md` 12.6）；
> ② `consumer_main_win.cpp` 的控制输入仍是行为规格骨架（w=present interval，见 18.11）；
> ③ ~~`producer/faker_fg/` 旧仓逐字副本~~ → ✅ **P0-4 已清理**，只剩 `third_party/mgpu_contract/` 两个 ABI 头。
> 真机前必须先解决 ①②。

> 原则：**不复制旧仓源码**。`third_party/` 只放外部第三方库与 **vendored 验证版协议契约**
> （`mgpu_shared.h`，仅 Track A 兼容，非自有代码）。`producer/faker_fg` 副本已按 P0-4 删除（07.6）。
> 每个组件都按“接口头 → 实现 → 离线单测 → （如需）Windows 目标”推进，一个一个来。

| # | 组件 | 归属/位置 | 状态 |
|---|---|---|---|
| 1 | 跨进程基础件：marker 编解码 / present-id 序列 / 帧描述 | `include/mgpu/proto/` | **完成（已测）** |
| 2 | 控制核：限帧器 / 门控 / 档位 / 三态机 | `include/mgpu/core/`, `src/fsm.cpp` | 完成（已测） |
| 3 | 传输：MV/depth 发布环 / ready 队列 / 抽干 / 抓取抽象 / WgcCapture / **MV-depth 共享环(发布+消费)** | `include/mgpu/transport/`, `src/frame_ring.cpp`, `src/transport/wgc_capture_win.cpp`, `src/transport/mv_ring_win.cpp` | 逻辑+抽象(已测)；WgcCapture 编+链过；**MV 共享环 pub+consumer 编+链+运行过(MSVC)**；待真机 |
| 4 | 呈现：时序策略 / presenter | `include/mgpu/present/` | **策略 + presenter 完成（已测；presenter 组合 IFgBackend+指标）** |
| 5 | 指标：passive sink / 后台写线程 | `include/mgpu/metrics/` | **sink + writer 完成（已测，含后台线程写文件）** |
| 6 | 生产者运行时：限帧 + 发布（编排层） | `include/mgpu/runtime/producer_pipeline.h`(+`producer_limiter.h`) | **编排层完成（已测）**；Windows 运行时待写 |
| 7 | 消费者运行时：决策 + 抓取/配对/呈现（编排层） | `include/mgpu/runtime/consumer_pipeline.h`(+`consumer_control.h`) | **编排层完成（已测）**；Windows(WGC/Present) 待写 |
| 8 | DLSS-G/DXGI/Streamline 垫片 | `include/mgpu/shim/`, `src/shim/`, `include/mgpu/transport/mv_ring.h` | **完成（自有实现，MSVC 编+链+运行；GPU 运行时待真机）**：swapchain 代理 / NgxParameter / DLSS-G provider / MV-depth 环 / marker 盖章 / sink 粘合 |
| 9 | XeSS-FG 后端（接口+Windows 实现） | `include/mgpu/fg/backend.h`, `include/mgpu/fg/xess_fg_backend.h`, `src/fg/xess_fg_backend_win.cpp` | **完成（Windows，MSVC 编+链接过；动态加载 libxess_fg）** |
| 10 | HLSL shader（编码/解码/UI/patch…） | `shaders/`（自有，源码+嵌入） | 进行中：**marker.hlsl ✅(fxc 编过)**；CPU 参考 **v2.2 码流 ✅**（与验证版逐字节交叉校验）、UI 支撑域 `ui_patch.h` ✅、容量规划 `stream_plan.h` ✅；GPU 编解码/UI/patch shader 待写 |
| 13 | Streamline 相机常量捕获 + interposer 代理 | `include/mgpu/shim/sl_constants_sink.h`, `src/shim/sl_capture_win.cpp`, `src/shim/sl_proxy_win.cpp` | **完成（CameraConstants + sl.interposer 代理：17 导出转发 + slSetConstants 捕获；MSVC 编+链+运行过）** |
| 11 | 测量：work/wait/period 采样环（`w` p50）+ **cap 闭环** | `include/mgpu/runtime/work_sampler.h`, `cap.h` | **完成（已测，含 测量→协议→决策 闭环）** |
| 12 | runtime 组装：ConsumerRuntime + 可插拔配对 | `include/mgpu/runtime/consumer_runtime.h`, `include/mgpu/transport/pair_source.h` | **完成（已测）**：ConsumerRuntime 组合抓取/队列/控制+present/FG；配对来源 `IPairSource`（FrameRing / MvDepthRingConsumer 均可注入）；Windows main 待接 |

## 目录约定
- 命名空间统一 `mgpu::fg`（协议层 `mgpu::`）。
- 平台无关代码放 `include/mgpu/*`，实现放 `src/*`；Windows/GPU 相关用 `#ifdef _WIN32` 或独立目录，保证 Linux 侧仍可编纯核与测试。
- 测试放 `tests/`，每个组件一个 `test_<name>.cpp`，接入 ctest。
- 只从 `third_party/` 引入外部库头；自有协议用 `third_party/mgpu_shared/mgpu_shared.h`。
