# 20 构建 / 部署 / 配置 / 测试（Build & Test）

## 20.0 职责与边界

把“源码 → 可运行产品 → 可逆部署 → 可量化验收”串起来：
一个 CMake 工程、一套脚本、一个配置 schema、一套测试/诊断。
**不**决定运行时算法（18）、不实现数据面（12–17）；只保证它们以正确版本/参数/
路径被构建、部署和验证。

## 20.1 目标

一个工程、一条命令、可逆部署、统一诊断。旧仓的 `build.sh/build.bat/deploy_game.bat/
collect_diagnostics.bat` 分散且与源码目录耦合；新工程用 CMake + 脚本收敛。

## 20.2 构建（现状）

```text
Linux（纯核 + 单测，无需 Windows）：
  cmake -S . -B build -DCMAKE_BUILD_TYPE=Release
  cmake --build build -j
  ctest --test-dir build --output-on-failure     # 当前 34 套

Windows（CMake 优先，cl 兜底）：
  scripts\build_windows.bat        # cmake --preset windows-x64 + ctest + probe
  scripts\build_windows_cl.bat     # 纯 cl（VS2022 Build Tools）
  bash scripts/build_windows.sh    # 从 WSL 暂存到 C:\temp 再调 cmd

构建开关（P1-1，12.6 方案 A）：
  -DMGPU_LEGACY_MVRING=OFF（默认）  # xm v1 + DfSync，独立 xess_mfg_producer.dll
  -DMGPU_LEGACY_MVRING=ON           # 回退：fakerFG 内 MvDepthRing（G1 后删除）
```

产物：

| 目标 | 产物 | 说明 |
|---|---|---|
| `mgpu_core` | 静态库 | 纯控制核（限帧/门控/决策/FSM/环） |
| `mgpu_win_transport` | 静态库 | WGC + MV/depth 共享环 |
| `mgpu_win_fg` | 静态库 | XeSS-FG 后端 |
| `mgpu_consumer` | `mgpu_consumer.exe` | 显示侧主程序 |
| `mgpu_producer` | `xess_mfg_producer.dll` | 协议 v1 生产者（**P1-2：fakerFG 已在 NGX Init 时 LoadLibrary + api_start**，见 12.6） |
| `mgpu_win_shim` | 静态库 | **P1-6：已链接进 `fakerFG.dll`**（SL 代理/相机捕获/DLSS-G provider 都在产物里） |
| `mgpu_win_ngxfront` | 静态库 | **P1-6 新增**：NGX 前置 + SL 架构伪装（依赖 `mgpu_minhook`） |
| `mgpu_fakerfg` | `fakerFG.dll` | 游戏侧垫片 + `MgpuFgGetApi` + producer 加载器（P1-1/P1-2/P1-6） |
| `mgpu_ui`（规划） | `mgpu_ui.exe` | 外壳：profile/安装/启动/统计（块 21；先落纯逻辑） |
| `mgpu_probe` | `mgpu_probe` | 不接游戏的冒烟：DfSync 限帧器 + **xm v1 1000 帧假数据**（P1-5） |
| `mgpu_cli` | `mgpu_cli` | 外壳 CLI（ini/deploy/launch/quirks，只规划/回显，P6-4） |
| `mgpu_*_tests` | 34 个（含 2 个 CLI smoke） | ctest 离线套件（含 `test_fg_contract` / `test_xm_session` / `test_p2_pure` / `test_p3_pure`） |

## 20.3 配置（最小安全集）

原则：默认值必须“安全且正确”，其余进高级配置；启动日志回显**实际生效值**。

| 类别 | 键 | 默认 | 说明 |
|---|---|---|---|
| 传输 | `TransportSlots` | 16 | MV/depth 环深（32 上限） |
| 传输 | `StreamPercentMv/Depth` | 150/150（模板） | 内容缩放；消费端可覆盖 |
| 编码 | `MvCodec/DepthCodec` | `auto` | `auto` 按格式解析；可强制 0/1（A/B） |
| UI | `UiSource` | `Off`（模板） | Off/Game/Hudless/Synth；`Auto` 才自动选 |
| UI | `UiSlots` | 2（模板） | UI 短环；代码默认 8 |
| UI | `UiPatch` | 1 | 支撑域 patch（mode 4） |
| FG | `Interpolated` | 1（ini 默认） | 初始化容量；运行时由 `--interp`/决策覆盖 |
| FG | `FgInput` | DLSSG（模板） | 一条 lane；CP2077 可改 Upscaler |
| 编码 | `MGPU_CODEC` | 关（设 `1` 开启 depth 码流） | **按值解析**（`0/off/false/no` = 关；空/未设 = 关） |
| 控制 | `MGPU_PACE` | 开（`0/off/false/no` 可关） | **按值解析**；限帧器只在 `pace.valid && RUN && 心跳活` 时 engage |
| UI | `MGPU_UI_PATCH` | 开 | 支撑域 patch 合成；关 = 不占 UI 短环 |
| 传输 | `MGPU_MV_PERCENT` / `MGPU_DEPTH_PERCENT` | 100 / 100 | 内容缩放（100..400）；不同即 `needs_rebuild` |
| 颜色 | `MGPU_MARKER` | 关 | 颜色帧 4×4 marker 盖章（P2-2；需目标格式支持，P8 标定） |
| 构建 | `MGPU_CSO_DIR` | 空 | CSO 搜索目录（默认 exe 目录/shaders、cwd/shaders） |
| 运行 | `MGPU_LOG_DIR` | 空 | 日志/JSONL 目录（测试用；空 = 模块目录/当前目录） |
| 构建 | `MGPU_DEV_D3DCOMPILE` | 关 | **仅开发**：CSO 缺失时用 `shaders/*.hlsl` 现场编译（发布不设） |
| 控制 | `MGPU_REFRESH_HZ` | 120（当前 main） | 目标：面板最大刷新率；生产者 tick 的常数来源 |
| 控制 | `MGPU_K` | 2（当前 main） | 仅冒烟/调试；正式由决策发布 |

禁止：把“诊断开关”（ForceVsync/beat/force-k-cycle）当产品默认。

## 20.4 部署（可逆）

```text
安装：备份 dxgi.dll/nvngx_dlssg.dll → 写别名 fakerFG.dll → 放 Intel 运行时到 <game>\fakerFG\
     → 写 fakerFG.ini（模板：`fakerFG.ini` 精简 / `fakerFG.full.ini` 全量）
还原：用备份恢复别名与配置；删除 fakerFG 目录
游戏运行中：拒绝安装/还原（避免占用）
```

新工程脚本目标：

- `scripts/deploy_cp2077.sh`（已有）与 `deploy_trackb.sh`（已有）：
  部署 Track B 产物（consumer/fakerFG/producer）到测试目录；
- `scripts/build_windows_products.bat`：一次构建全部产品。
- 诊断包：日志 + `fakerFG.ini` + metrics JSONL + 设备/显示器信息，一次打包。

## 20.5 测试分层

| 层 | 内容 | 命令 |
|---|---|---|
| L0 纯核 | 限帧/门控/决策/FSM/环/队列/呈现/指标 | `ctest`（Linux/Windows） |
| L0 平台原件 | `010_platform.inc`（日志/路径/计时）、时间等待（原 `110` 的 `qpc_ms/df_wait_until_ms`） | 平台层单测 + build |
| L1 参考实现 | 码流/颜色/UI/光流/相机/常量/容量规划 | `test_fg_reference`、`test_stream_plan` 等 |
| L1 外壳纯逻辑（规划） | `deploy_plan/ini_map/launch_plan/input_quirks` | `test_shell_*` |
| L2 冒烟 | `mgpu_probe`（真实 DfSync 限帧） | 构建脚本末尾 |
| L3 Windows 编链 | 全部目标 MSVC 编译 + 链接 | `build_windows*.bat` |
| L4 真机 | Track A 对照 + 指标判据 | `99_ROADMAP` |

新增代码的准入：L0/L1 必须覆盖新逻辑；没有测试的纯逻辑不得合入。

## 20.6 当前状态

- Linux：34/34 通过（含 P1 新增 `test_fg_contract` / `test_xm_session` / `mgpu_probe`）；
  Windows：MSVC 编链**待 Windows 验证**（P1-6 改了目标结构：`mgpu_win_shim` 链进 fakerFG、
  新增 `mgpu_win_ngxfront`/`mgpu_minhook`、`MGPU_LEGACY_MVRING` 开关；P1-4 让 consumer 只链 `XmConsumer`）。
- 待补：`deploy_*` 的备份/还原自动化、诊断包脚本、
  `MGPU_CODEC/MGPU_UPSAMPLE` 的 A/B 说明与默认值表。

## 20.7 验收

- 构建可重复：同一 commit + 同一工具链，产物 hash 一致（至少组件层稳定）；
  Linux `ctest` 全绿；Windows 全部目标编链 + `PROBE OK`。
- 部署可逆：安装→启动→还原后，游戏目录文件 hash 与安装前一致；失败自动回滚。
- 配置可回显：启动日志逐项打印实际生效值（不是“默认值”）。
- 诊断可复盘：一次 run 的日志 + JSONL + dump 能回答“谁限速/谁丢帧/谁没 tag”。

## 20.8 失败模式

| 现象 | 原因 | 处置 |
|---|---|---|
| 新旧 DLL 混用 | 别名/版本未校验 | `kSharedVersion/flavor` 校验；部署写 manifest |
| 安装后游戏起不来 | 覆盖未备份/文件只读/游戏在运行 | 先 plan 校验再执行；失败回滚 |
| 缺 Intel 运行时 | `libxess_fg/libxell` 未放 `<game>\fakerFG` | 部署前检查文件清单 |
| 构建脚本漂移 | `build.sh`/`build.bat`/CMake 三套 | 以 CMake 为准，脚本只做薄封装 |
| 测试未跑就发版 | 无 CI/无门禁 | 发布脚本强制 `ctest` + probe |
| 诊断开关泄漏到默认 | ini/env 默认值错 | 默认安全集；启动日志回显；发布前 diff 默认值 |
| `MGPU_PACE=0` 仍限帧 | 用 `getenv != nullptr` 判断 | 解析值：空/0 = 关；见 20.3 |
| `MGPU_CODEC=0` 仍开码流 | 同上 | 解析值；码流失败回纹理 |
| 组件“编过”但不在产物里 | 静态库未链接/源未加入目标 | CMake 目标审计（06 P1-6）；产物符号检查 |

> **构建事实（2026-12-04）**：`fakerFG.dll` 的 `NVSDK_NGX_*` / `sl*` 代理都在静态库里，
> CMake 必须对 `mgpu_fakerfg` 使用 `/WHOLEARCHIVE:mgpu_win_shim` 与
> `/WHOLEARCHIVE:mgpu_win_ngxfront`，否则链接器丢弃未引用成员，DLL 里没有 NGX 导出
> （游戏看不到 DLSS Frame Generation）。Windows 实编：34/34 ctest 通过。
