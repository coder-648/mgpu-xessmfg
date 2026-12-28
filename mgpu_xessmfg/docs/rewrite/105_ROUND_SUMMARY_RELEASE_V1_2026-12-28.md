# 105 — 本轮收口：FSR 调研（104）+ 正式版 v1.0.0 发布（构建 / 发布包 / 视频 / GitHub）

> 前置：`102_ROUND_SUMMARY_PRAGMATA_RE_2026-12-28.md`（功能基线）、
> `103_NEXT_FSR_FSR_DUALGPU_OPTISCALER_2026-12-28.md`（FSR 话题交接）、
> `104_FSR_IN_FSR_OUT_OPTISCALER_REVIEW_AND_PLAN_2026-12-28.md`（本轮新增：OptiScaler FSR 通读 + 方案）。
> 下一对话入口：`106_NEXT_FSR_IN_OUT_IMPLEMENTATION_2026-12-28.md`。

## 1. 本轮做了什么（一句话）

把 `mgpu_xessmfg` 从「开发中的单机双卡原型」收口成 **第一个正式版 v1.0.0**：
通读 OptiScaler 的 FSR 实现并定稿方案（104）→ 核对并重写主页 README / 视频讲稿 / 动画 PPT → 构建正式版二进制与发布包
→ 产出 1080p 解说视频 → 提交并推送 GitHub（`main = 9877c6df`）。

## 2. 代码 / 产物改动（全部已提交 `9877c6df`）

| 文件 | 改动 |
|---|---|
| `src/runtime/fg_governor_win.cpp` | 自动拉起消费端：`MGPU_FG_SUP_LAUNCHER` 支持**相对文件名**——按当前模块（游戏 exe）所在目录解析成绝对路径（原来按进程 cwd；游戏 cwd 不一定是 exe 目录）。配合发布包「复制全部文件到游戏根目录」+ 通用 `mgpu_shim.ini` |
| `include/mgpu/runtime/prep_slot.h` | 补 `#include <cstdlib>`（`std::getenv/std::atoi`；Linux 纯核构建唯一编译错误） |
| `release/mgpu_shim.ini`（新） | **全游戏通用配置**（119 键、无重复）：FR 码流 + stream 颜色 / SL 车道 / 事件总线 + 自动拉起（`MGPU_FG_SUP_LAUNCHER=mgpu_launch.bat`，BOUND/EARLY/WARM/HOT/INPROC_RESET）/ UI 关闭 / 自持 VRR 呈现 / 自动 k（`K_CEILING=1、GPU_ONLY=1、VERIFY=off、UNDER_SLOW_MS=1500、GPU_BUSY_DXGK=1`）/ `VRR_MAX_HZ=120`。文末「可选」注释：`MGPU_FORCE_UNREAL`（UE4.27）、`BORDERLESS_CHAIN/OWN_CHAIN`（Wuchang）、`DEPTH_CONVERT_OWN_QUEUE/PF_DEPTH=3`（RE）、`MGPU_ADAPTER` |
| `release/mgpu_launch.bat`（新） | 通用拉起脚本：接收 `%1=game_pid` → `MGPU_FG_GAME_PID` + `SUP_BOUND/SUP_EARLY` → `%~dp0mgpu_vrr_host.exe`（由 fakerFG 调用，用户不手动运行） |
| `release/使用说明.txt`（新） | 发布包快速上手（先裸跑一次游戏 → 全部文件复制到游戏根目录 → 开 DLSS FG；含文件清单/卸载/FAQ/许可） |
| `README.md`（重写） | 只讲当前主线：架构（双端 Supervisor + 事件总线 + 颜色跨卡 stream + FR 码流 + 自持 VRR）、实测、使用方式（通用 ini / 复制到游戏根目录 / 先裸跑一次）、文档索引；历史三代各一句带过（旧 1.3.3 说明移到 `lock_frame/README_1.3.3.md`） |
| `docs/README.md` | 顶部加 2026-12-28 指引（新主页 / 视频讲稿 / 1.3.3 旧说明位置） |
| `docs/PRESENTATION_PPT_SCRIPT.md`（新） | 17 页连续 PPT 讲稿（每页画面 + 口播 + 事实出处表 + 录完检查清单） |
| `docs/presentation/`（新） | `mgpu-xessmfg-v1.0.0-ppt.html`（自包含交互动画 PPT：JS 时间轴 / SVG 数据流 / 数字滚动 / 字幕） + `README.md` |
| `docs/rewrite/104_*.md`（新） | OptiScaler FSR 完整实现通读（输入两条 FG 车道 + FSR2/3 超分 + 输出两套驱动）与 S0/S1/S2 方案 |

> 说明：`git add -A` 时把本地 `mgpu_xessmfg/build-verify/` 的 Linux 构建产物改动先 `git checkout --` 还原，
> **没有把编译噪音提交**；其它 296 个文件（202 新增 / 94 修改）全部入提交。

## 3. 正式版 v1.0.0 基线（二进制 md5）

在 Windows 侧（VS2022 BuildTools + CMake，`E:\mgpu_trackb_test`，与仓库 `mgpu_xessmfg` 同步）增量重编三个目标：

| 文件 | md5 | 说明 |
|---|---|---|
| `fakerFG.dll`（= `dxgi.dll` = `nvngx_dlssg.dll`） | `87bf6154bd77694103b7fdad2ee98e86` | 相对 102 基线 `4833ebc1…` 多了：相对 launcher 路径解析 + prep_slot 头 |
| `xess_mfg_producer.dll` | `e56059b65b7e835f2b54efd032f38306` | 与 102 基线一致（未改） |
| `mgpu_vrr_host.exe` | `0c0feb33e11079dd9dea4d2701fac754` | 重编（prep_slot 头） |
| `fr_codec.hlsl` | `6e5ce38f1674b4e34eec1c431e7ada8c` | 与 102 基线一致 |
| `libxess_fg.dll` / `libxell.dll` | `e5da7e91…` / `831a165e…` | 取自 `E:\mgpu_trackb_test\bin`（live 跑的就是它们） |

发布包：`C:\Users\symbiosis\Downloads\mgpu-xessmfg-v1.0.0.zip`（15.2 MB，74 项），sha256
`26794e78ff72f4cc6db5d91b587bcc16f13a97e659b25958209400ff27858633`，内含：
`fakerFG.dll`/`dxgi.dll`/`nvngx_dlssg.dll`、`xess_mfg_producer.dll`、`mgpu_vrr_host.exe`、`mgpu_launch.bat`、`mgpu_shim.ini`、
`shaders\*.cso`（54：build 新鲜 29 + `fr_*.cso` 23 + `xm_marker_ps/vs` 2）、`fr_codec.hlsl/.cfg`、
`libxess_fg.dll`/`libxell.dll`、`INTEL-XESS-LICENSE.txt`、`LICENSE`/`NOTICE`/`README.md`、`使用说明.txt`、`MD5SUMS.txt`/`SHA256SUMS.txt`。

视频（可选资产）：`mgpu-xessmfg-v1.0.0-ppt.mp4`（1920×1080 · 25 fps · H.264+AAC · 401.0 s = 6:41 · 25.7 MB，
sha256 `d383e40cce83c929ea6c5dbf4e85037bae1645bfca0dfdb0ad0a6fda89c89615`），
制作：`edge-tts`（zh-CN-YunxiNeural 逐页解说）→ Playwright/Chromium 逐帧 `__seek(t)` 截图（10025 帧）→ ffmpeg 合成；
同目录另有 `mgpu-xessmfg-v1.0.0-ppt.html`。

## 4. 本轮核对/纠正的事实（README 与讲稿的最终口径）

- **颜色跨卡**：live 全部 `MGPU_COLOUR_PROTO=stream` + `MGPU_COLOUR_IMPL=fr_direct` + `MGPU_COLOUR_POST_PRESENT=1`（WGC 降级为可选 opt-in；代码默认仍是 wgc）
- **同槽同 fence**：colour/MV/depth 同一 publication（`pair2 strict` 100%）；`MGPU_MARKER=0`，四角 marker 只属旧 WGC 路径
- **码流**：colour R10 无损 / MV 逐位无损 / depth 默认 FP16 近似（最大相对距离误差 0.089%，`MGPU_DEPTH_FP16=0` 逐位无损）；内容尺寸 100%
- **控制面**：`FgGovernor`（fakerFG 内）↔ `ConsumerSupervisor`（`mgpu_vrr_host.exe`）↔ `ConsumerWorker`（**同一 exe**，env `MGPU_FG_WORKER=1` 区分，不是 `--worker`）；事件 `EvHello/EvHelloAck/EvFullState/EvPing/EvPong/EvBye/EvResync/EvAck`；重置事件全套；热备同 sid 33 ms→ACTIVE / 113 ms→present（复现台）
- **sl.interposer 不替换**：真 DLL，MinHook 原地钩其导出；fakerFG 只做 `dxgi.dll` / `nvngx_dlssg.dll` 别名；NGX 走 kernel GetProcAddress 钩
- **自动 k**：`T_render = gpu_busy(P90)×safety(1.25) + prodCost` → `F_tail = 1000/T_render` → `k=ceil(target_fps/F_tail)`，`target_fps` 默认 = VRR 下界（120→116），降档驻留 600 ms；PRAGMATA 专属 `VERIFY=off / UNDER_SLOW_MS=1500 / GPU_SRC=probe / IP_MIN=4 / BOUND=0.35` 留在**发布包 ini 注释**（通用 ini 默认 auto + DXGK 回退）
- **配置差异**：5 款 `cons_*_launch.bat` 共用 30+ 键；Wuchang launch 未设 warm/hot standby 与 `BUS_INPROC_RESET`；`PF_DEPTH` 2（四款）/ 3（PRAGMATA）；`OWN_MAXLAT` 4（launch 覆盖 3）
- **部署**：`mgpu_vrr_host.exe` 只放 `bin\`（测试台）→ 正式包改为**全部文件复制到游戏根目录**（exe 同目录即自动拉起路径/ini 解析目录）
- **Linux 构建**：修 `prep_slot.h` 后 `cmake --build` 0 错误；`ctest` 62 套中 55 通过（7 套旧断言更新中，见 §6）

## 5. 仓库 / 发布状态

- 远端：`git@github.com:coder-648/mgpu-xessmfg.git`（公开仓库），`main` 由 `df7f2cc0` 快进到 **`9877c6df`**（70 个提交；含此前 `exp/thread-model-v2` 的 61 个）
- 提交：`9877c6df release: mgpu-xessmfg v1.0.0 — 首个正式版`（作者 `mgpu <mgpu@local>`，296 文件 / +55,609 −1,674）
- 工作树干净，本地在 `main` 跟踪 `origin/main`；另有本地 `exp/thread-model-v2`（同提交）、`backup/full-history`（未推）
- Release 标题/notes 已给出（见对话；tag 建议 `v1.0.0` → `9877c6df`）；**Release 资产由用户手动上传**

## 6. 遗留（未做，下轮可按需处理）

1. **7 套旧单测断言**未跟上协议版本（Linux `ctest` 62 套中 55 通过）：
   `mgpu_transport_tests / mgpu_proto_tests / mgpu_xm_protocol_tests / mgpu_fg_contract_tests / mgpu_p2_pure_tests / mgpu_p3_pure_tests / mgpu_credit_gate_tests`
2. **仓库卫生（开源整理时讨论过、本轮未执行）**：`mgpu_xessmfg/build-verify/`（465 个构建产物仍被跟踪）、
   `third_party/xess/lib/*.lib`（未链接）、NVIDIA dlss/streamline 头（许可口径）、历史里的大二进制（`third_party/` / xess DLL 等）；当前 `main` 历史与 HEAD 未做清理
3. 通用 `mgpu_shim.ini` 的个别游戏兼容项以「文末注释」形式给出（UE4.27 的 `MGPU_FORCE_UNREAL=1`、Wuchang 的
   `BORDERLESS_CHAIN/OWN_CHAIN`、RE 的 `DEPTH_CONVERT_OWN_QUEUE` / `PF_DEPTH=3`、多卡 `MGPU_ADAPTER`）；
   这是「全游戏通用」与「逐游戏最优」之间的折中，如需彻底统一需回到代码默认值做 A/B
4. Release 资产上传（用户手动）与 tag 创建（如需可代推）
5. **下一话题**：FSR 输入 → FSR 输出落地（见 `106`）

