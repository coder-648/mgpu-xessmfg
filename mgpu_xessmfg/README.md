# mgpu_xessmfg

双卡（渲染卡 + 显示卡）XeSS-FG 补帧系统的**干净重写**。以 `lock_frame` / `dynamic_frame`
的实战结论为参照，代码实现与工程结构全部重做，并把历史轮次里「辅助机制反噬上游」的
坑从架构上排除。

## 目录
```
include/mgpu/core/      纯控制核头文件（平台无关，可 Linux 单测）
include/mgpu/proto/     跨进程基础件（marker 编解码 / present-id / 帧描述）
include/mgpu/{runtime,transport,present,metrics}/  组装与各链路（自有实现）
src/                    非 header-only 实现（fsm / frame_ring）
tests/                  离线单测（cmake + ctest）
tools/probe/            跨平台冒烟（真实 DfSync 跑限帧器）
third_party/            **外部第三方依赖**(XeSS/XeLL、Streamline、FFX、DLSS 头、MinHook) + **vendored 验证版协议契约** mgpu_shared.h
                        （仅 Track A 兼容，不是自有代码；见 third_party/README.md）
scripts/                Windows/WSL 构建脚本
```

## 构建与测试（Linux，仅纯核）
```bash
cmake -S . -B build -DCMAKE_BUILD_TYPE=Release
cmake --build build -j
ctest --test-dir build --output-on-failure      # 或直接跑 build/tests/mgpu_core_tests
```

## Windows 构建（可用 CMake，或有 cl 兜底）
- 装了 CMake（`winget install Kitware.CMake`）：
  ```
  scripts\build_windows.bat        :: cmake --preset windows-x64 + ctest + probe
  ```
- 没装 CMake：同一脚本会**自动回退**到 `scripts\build_windows_cl.bat`（纯 `cl` + VS2022 Build Tools），
  编 `core + 冒烟 probe` 并运行，末行 `PROBE OK` 即工具链通畅。
- 从 WSL 构建：`bash scripts/build_windows.sh`（暂存到 `C:\temp\mgpu_xessmfg` 再调 cmd，不改源目录）。
- 冒烟程序 `mgpu_probe`：不接游戏、不碰 GPU，用真实 `mgpu::DfSync` 跑一段限帧器，打印
  `tick=16667us mean_accept≈16667us` 与 `PROBE OK`。

## 当前状态
- **组件层完成（自有实现）**：控制核 / 传输 / 呈现 / 指标 / 运行时编排 / 测量 / 以及对 Windows 的 WgcCapture、MV 共享环、XeSS-FG 后端、DXGI swapchain 代理、DLSS-G provider、marker、Streamline 代理——见 `docs/COMPONENTS.md`。
- 两个 main 已有骨架，但**尚未接通**：producer/consumer 各用一套协议（见 `docs/rewrite/12_SHARED.md` 12.6），
  `consumer_main` 的控制输入仍是行为规格骨架（见 `docs/rewrite/18_CONTROL.md` 18.11）。真机前必须先统一。
  → **进度（2026-12-04）**：方案 A 的 fakerFG 半边已落地（P1-1/P1-2/P1-6：导出 `MgpuFgGetApi`
  并加载 `xess_mfg_producer.dll` + `api_start`）；producer/consumer 数据面（P1-3/4/5/7）待接。
- ✅ **合规项已清理**：`producer/faker_fg/` 的 25 个旧仓副本已删除（P0-4），只保留
  `third_party/mgpu_contract/` 的两个 ABI 契约头；门禁 `scripts/check_old_copies.sh`。
- **M1 纯控制核**：限帧器 / 门控 / 档位公式 / 三态机 —— 已实现并有离线单测（含两个回归：
  「周期性同值 set_tick 不得重置」「同一帧 ack 仍算活」）。
- **M3-a 呈现与指标（纯逻辑）**：`MetricSink`（热路径累加 + 每秒 rotate + 后台写、有界丢最旧、
  绝不阻塞）、`present` 纯时序策略（到达驱动 + 0.6*vblank 地板 + 欠供跳过/补齐 + VRR sync）—— 已实现并单测。
- **M3-b 组装（已完成）**：**已 vendoring 复用协议** `third_party/mgpu_shared/mgpu_shared.h`（windows.h-free，
  离线可用真实 `mgpu::DfSync` 校验 ABI）；**生产者 `ProducerLimiter` + 消费者 `ConsumerControl`** 均已接线并通过离线单测。
- **M3-c 离线端到端仿真（已完成）**：70fps 输入在 RUN 下被限到 60.2/s、输出 k×60≈120、配对全 Exact、
  无环溢出；对照 1X=69.8/s —— 控制/传输/呈现全链路离线验证通过。
- **M3-d 构建骨架（已完成）**：端到端离线仿真通过；跨平台 `mgpu_probe`、CMake 预设、Windows/WSL 构建脚本就绪
  （Linux ctest 34/34；Windows MSVC 编链**待 Windows 验证**）。
- **M3-e（进行中）自有实现剩余组件**：`third_party/` 只保留**外部第三方库**（XeSS/Streamline/FFX/DLSS/MinHook）
  与自有协议契约 `mgpu_shared.h`；DLSS-G 垫片、XeSS-FG 接线、shader、WGC、presenter、producer/consumer
  **目标上全部在本工程重写**（不复制旧仓源码；P0-4 已清理 `producer/faker_fg`，ABI 头在
  `third_party/mgpu_contract/`），并接 Windows 目标与真机验收。
- **M3-g 参考层补齐（本次）**：`lossless_codec.h` 升级为 **v2.2**（32x8 tile / 264 字槽 /
  mode 0/1/2 + 稀疏 3），与验证版 CPU 参考逐字节交叉校验 1,634 tiles；新增
  `fg/ui_patch.h`（UI 支撑域/occupancy）与 `transport/stream_plan.h`（容量/几何/MV==depth）；
  重写规划文档在 `docs/rewrite/`（00–20 + 99）。

## 文档
- 重写规划（策略/链路拆解/不变量/逐块方案/路线图）：`docs/rewrite/README.md`
- 架构与组件：`docs/ARCHITECTURE.md`、`docs/COMPONENTS.md`、`docs/INTEGRATION.md`

## 设计铁律（详见 docs/ARCHITECTURE.md）
1. 限帧器只有一条语义：`allow ⇔ now≥next`；`commit: next+=tick`（迟到 clamp）。
   **只有 tick 真变化才重锚**，绝不因世代/周期事件清零。
2. 心跳门用「距上次 ack 的时长」，同一帧 ack 也算活（旧 `nowq > s_ack_qpc` 恒假是 bug）。
3. 热路径（呈现线程）零周期任务：DWM 查询、指标落盘、百分位报表一律移出。
4. colour 恒走 WGC；共享环只放 MV/depth；取帧永远抽干 WGC 池、满则丢最旧。
5. 决策唯一凭据 `w`；三态机纯函数、事件驱动、3s 重测抖、100ms 出 1X 去抖。
6. 指标是被动 sink，不进控制回路；`K_cap_period` 是 GPU 节奏，不能当限帧精度。
