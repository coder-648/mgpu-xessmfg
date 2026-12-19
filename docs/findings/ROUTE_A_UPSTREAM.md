# 路线 A · 追上游记录（ROUTE_A_UPSTREAM）

用途：每次 `rsync third_party/MFG-Unlocker-main` 或每完成一个里程碑（M0…M5）都在这里追加一段，
写清 **版本 / 改动文件 / 指标 / 结论 / 是否回滚**。计划本体见
`docs/design/ROUTE_A_MFG_NATIVE_COMPAT_PLAN.md`。

一句话原则：**上游源码不改一行**；我们只有两样自有资产 —— `src/fg/mfg_compat_win.cpp`（shim）
与 `CMakeLists.txt` 里的 `mfg_pacing` 目标。升级后若这两样不需要动，说明同构保持住了。

---

## 基线

| 项 | 值 |
|---|---|
| 上游 | `third_party/MFG-Unlocker-main` = **V1.7.3**（`source/native/xess/sdk_pacing.cpp` 4211 行） |
| 宿主基线提交 | `9a437289` + 自研 flip queue 移植（保留为 `MGPU_XEFG_PACING=self` 回退） |
| 我们使用的上游文件集合 | `source/native/xess/{sdk_pacing.cpp,sdk_pacing.h,sdk_pacing_meter.h,cadence_stats.h,pacing_trace.h,pacing_diag.h,xess_policy.h,xess_mod.h}`、`source/native/{latency_pacing.h,adapter_vendor_kmt.h,overlay_native.h,overlay_slots.h,overlay_device_identity.h,optiscaler_host.h,latency_probe.h,diagnostic_paths.h,runtime_layout.h,runtime_layout.generated.h,sha256_util.h}`、`source/native/xess/port/port_support.h`、`source/native/xess/vulkan/xvk_output_frame.h` |

---

## M0 · 适配层（shim + CMake 库 `mfg_pacing`）— 2026-12-08

### 结论

- ✅ **Linux 纯核**：`cmake --build` + `ctest` → **49/49 通过**（改动前后一致，无回归）。
- ⏳ **Windows 编译**：本机是 Linux、无 MSVC/MinGW 头，**未验证**。真机首次构建时按下方"验收命令"跑一次即可定性。
- ✅ **符号面核实**：逐符号 grep `sdk_pacing.cpp` + 逐头文件确认，**真正需要外部定义的链接符号是 5 个**，
  不是计划里写的 9 个。差异原因（重要，影响 M4）：

  | 计划里以为要实现 | 实情 |
  |---|---|
  | `single_overlay::native::PinInterface/Unwrap` | `overlay_native.h` 里 **inline**，无外部符号 |
  | `single_overlay::dx12::DeviceIdentity` | `overlay_device_identity.h` 里 **inline** |
  | `adapter_vendor_kmt::Query` | `adapter_vendor_kmt.h` 里 **inline**（走 gdi32 的 D3DKMT_*） |
  | `diagnostic_paths::Executable/FileName/LogDirectory` | `diagnostic_paths.h` 里 **inline**；**目录不可重定向**（exe 目录 → 不可写则 `%TEMP%`），M4 取 pacediag CSV 必须按此找 |
  | `xess_mod::kGeneratedCapacity` | `xess_policy.h` 的 `constexpr`（=5），无需实现 |

  真正要我们写的 5 个：`xess_mod::WriteLog`、`xess_mod::Self`、`optiscaler_host::MenuBackBuffers`、
  `latency_probe::XefgOutput`、`xvk::SetOutputFrame/ClearOutputFrame`。

### 改动文件

| 文件 | 作用 |
|---|---|
| `mgpu_xessmfg/include/mgpu/fg/mfg_compat.h` | 适配层门面（日志 sink / self module / menu buffers / 输出帧计数 / 当前输出帧），C++17、无上游 include |
| `mgpu_xessmfg/src/fg/mfg_compat_win.cpp` | 实现上面 5 个链接符号 + 门面。日志默认 `[mfg] <tag> <json>` 到 stdout，设了 `MGPU_LOG_DIR` 再镜像到 `<dir>\mfg_pacing.log` |
| `mgpu_xessmfg/src/fg/mfg_pacing_check_win.cpp` | **不部署**的链接验收目标：取上游 20 个公开入口 + 5 个 shim + 门面地址，缺定义即 unresolved |
| `mgpu_xessmfg/CMakeLists.txt` | 新增库 `mfg_pacing`（上游 `sdk_pacing.cpp` 原样 + shim，`CXX_STANDARD 20`，链 `mgpu_minhook`）；三个 exe 链接；新增 `mgpu_mfg_pacing_check` |

### 两个编译期坑（已提前规避）

1. **C++20 必需**：上游 `xess_mod.h` 用 `std::span`；MSVC 在 `/std:c++17` 下 `<span>` 是**硬错误**（不是警告）。
   → `mfg_pacing` 单独设 `CXX_STANDARD 20 / CXX_STANDARD_REQUIRED ON`，不影响其他目标。
2. **MinHook 版本**：上游自带 `source/native/third_party/minhook/include/MinHook.h` 与仓内
   `mgpu_xessmfg/third_party/minhook/include/MinHook.h` **只差注释**（`MH_STATUS` / `MH_HOOK_ENTRY`
   布局逐字一致），所以 include 走上游树、实现链 `mgpu_minhook`，不需要第二份 MinHook 源码。

### 验收命令（真机，Windows）

```bat
cmake -S mgpu_xessmfg -B mgpu_xessmfg\build-win -G "Visual Studio 17 2022" -A x64
cmake --build mgpu_xessmfg\build-win --config Release --parallel
mgpu_xessmfg\build-win\Release\mgpu_mfg_pacing_check.exe
::  期望： [m0] mfg_pacing link check: 36 symbols resolved (MFG-Unlocker V1.7.3)
::        （20 个上游公开入口 + 6 个 shim 符号 + 10 个适配层门面）
ctest --test-dir mgpu_xessmfg\build-win -C Release --output-on-failure
::  期望： 100% tests passed, 0 tests failed out of 49
```

若 configure 阶段出现
`mgpu: MGPU_MFG_PACING=ON 但找不到 MFG-Unlocker 的 source/native`，用
`-DMGPU_MFG_NATIVE_ROOT=<repo>\third_party\MFG-Unlocker-main\source\native` 指定（上游树不入库）。

### 回退

M0 不改任何运行时行为：`mfg_pacing` 只是进链接行，没人引用 → 上游对象不会被拉入。
关掉即回到今天的状态：`-DMGPU_MFG_PACING=OFF`。

---

## M1 · desc 路线 + 8 buffers — 2026-12-08（代码已落地，待真机验收）

### 改了什么（宿主侧，不是上游）

| 文件 | 改动 |
|---|---|
| `src/runtime/vrr_host_win.cpp` | `MGPU_HOST_CHAIN=desc\|handover`（**默认 desc**）；desc 时不建链，把 `hwnd/factory/desc` 交给 XeFG；`MGPU_HOST_BUFFERS` desc 默认 8、上限 16；proxy 回读 `BufferCount` 覆盖 `h.bufs`；`backbuf[4]/state[4]` → `kMaxChainBuffers=16` |
| `src/fg/xess_fg_backend_win.cpp` | desc 参数给了但 `InitFromSwapChainDesc` 导出缺失时明确报错并提示回退（不再退化成 `result=-4`） |
| `scripts/testharness/templates/96c_*.in` | `MGPU_HOST_CHAIN=desc` + `MGPU_HOST_BUFFERS=8`，旧"只能 4"注释改成回退说明 |
| `scripts/testharness/templates/96_*.in` / `96b_*.in` | 仍钉 `MGPU_HOST_BUFFERS=3`，注释写明"相对 M1 前只变路线一个变量" + 回退开关 |
| `scripts/testharness/templates/99_check_flipq.bat.in` | 新增 chain/buffers/`DEVICE_REMOVED` 摘要段 |
| `scripts/testharness/templates/99_flipq_runbook.txt.in` | 判据与排查改成 desc（8）/ handover（<=4）两分法 |

### 后端本来就是 desc 路线

`XessFgBackend::init()` 里两条分支都在，且 `xess_fg_backend.h` 早就注明
"Desc 路线（验证版唯一支持）：XeFG 自己创建交换链"。M1 的实质是**让宿主真的走它**：
原来是宿主先建链再 `InitFromSwapChain`（handover），现在改成只给 desc。
后端 desc 分支的 `creationNodeMask = visibleNodeMask = 0` 是历史上真机跑通过（res=0）的参数，
没有改动。

### 两个在写代码时才暴露的坑（重要）

1. **`HostCtx::backbuf[4]` / `state[4]` 是写死的 4**。只把 `MGPU_HOST_BUFFERS` 放开到 8
   会直接越界写（`GetBuffer(i)` 写穿数组）。已改成 `kMaxChainBuffers = 16`
   （DXGI 的 BufferCount 上限），清理循环同步改。
2. **容量不能相信"我请求的 8"**。XeFG/驱动的策略可能改数量，所以 proxy 一拿到就
   `GetDesc1` 回读 `BufferCount` 并覆盖 `h.bufs`；RTV 堆、flip queue capacity、
   抖动缓冲时钟全部以回读值为准。日志两行对照：
   `[host] chain route=desc bufs=8` → `[host] chain desc bufs=8 (capacity=7)`；
   若库改了数量会额外打 `[host] chain bufs: requested=8 -> proxy=N`。

### 验收（真机，尚未执行）

```bat
rem 1) 先跑基线两组（各 ~60s，同一场景/存档）
96_vrr_host_p29_auto.bat        rem 期望 [host] chain route=desc bufs=3 + 无 DEVICE_REMOVED
96b_vrr_host_buf.bat            rem 同上；dup/gap 相对 M1 前不劣化
rem 2) flip queue 组
96c_vrr_host_flipq.bat          rem 期望 [host] chain route=desc bufs=8
                                rem      [host] chain desc bufs=8 (capacity=7)
99_check_flipq.bat              rem 期望 refuse=0（small_chain 消失）、wd=0、ready_to=0
```

判定（6 指标里的 4 条在 M1 就能看）：

| 指标 | 期望 |
|---|---|
| `DEVICE_REMOVED` / `0x887A0005` | 0 次 |
| `[host] chain route=` | `desc`，`bufs=8` |
| `refuse(=small_chain)` | 0（M1 前是 >0） |
| `96`/`96b` 的 out fps / dup / gap | 不劣于 M1 前 |

### 回退

```bat
set "MGPU_HOST_CHAIN=handover"
set "MGPU_HOST_BUFFERS=4"
```

即完全回到今天的路径（自建链 + 移交，4 buffers）。

### 已知未做（属于 M2）

- 上游 `sdk_pacing::Install/Register` 还没接（`flip queue` 仍是自研 `flip_queue_win.cpp`）。
- `NativeBuffersScope`（把 native 链再抬到 8/16）还没接 —— M1 只保证**用 desc 我们能请求到 8**。


## M2 · native hook + owner — 2026-12-08（代码已落地，待真机验收）

### 改了什么

| 文件 | 改动 |
|---|---|
| `include/mgpu/fg/mfg_pacing_host.h`（新） | 上游 `sdk_pacing` 的**唯一门面**：`available/version/install/register_owner/reset/unregister/set_flip_queue/set_diagnostics/set_latency_pacing/sleep_before_input/begin_game_present/end_game_present/output_presents/vsync_refresh_ns` |
| `src/fg/mfg_pacing_host_win.cpp`（新） | 门面实现。`MGPU_HAVE_MFG_PACING` 定义 → 真转发；未定义 → 全空操作（行为回到 M1，调用点不变） |
| `include/mgpu/fg/xess_fg_backend.h` | + `xefg_handle()` / `enable_pacing_upstream()` / `pacing_bump_generation()` / `pacing_generation()` / `upstream_pacing_live()` / `upstream_pacing_error()`；`+<string>` |
| `src/fg/xess_fg_backend_win.cpp` | `Impl` 补 `dev`（非持有）+ `generation` + `upstream_live`；`shutdown()` 里 **Unregister 在 destroy 之前**；`set_interp()` 成功且上游在管 → `generation++` + `Reset`；`present()` 的 waitable 门控在 `upstream_live` 时**关掉**（防双门控） |
| `src/runtime/vrr_host_win.cpp` | `MGPU_FLIP_QUEUE=1` → 上游；`MGPU_XEFG_PACING=self` → 自研；上游失败**自动**退回自研 takeover；上游接管时跳过整个自研 meter/flip-queue 块；每秒打 `[host] upstream pacing: out=.. vsync=..ms gen=..` |
| `CMakeLists.txt` | `mfg_pacing_host_win.cpp` 进 `mgpu_win_fg` / `mgpu_consumer` / `mgpu_consumer_v3`；有上游树时给这三个目标 `MGPU_HAVE_MFG_PACING=1` + `${MGPU_MFG_NATIVE_ROOT}/xess` include，并 `mgpu_win_fg PUBLIC mfg_pacing`（fakerFG 随之可链接） |
| `96c_vrr_host_flipq.bat.in` | 去掉 `MGPU_XEFG_PACING=takeover`（改成上游语义），写清 `self` 回退与 `MGPU_PACING_DIAG`；watch 行改成 `[mfg] ...` |
| `99_check_flipq.bat.in` | 新增上游段：`[mfg] Install/Register/flip_queue_config/flip_queue_latency` + 最近 4 条 `[mfg] flip_queue` |

### 三个设计决定（都在计划 §5 的红线内）

1. **门面而不是直连**：`xess_fg_backend_win.cpp` 不 include 上游头，只调 `mfg_pacing_host::*`。
   好处：没有上游树的构建（或 fakerFG）完全不接触上游；升级上游只动 `mfg_pacing_host_win.cpp`
   + `mfg_compat_win.cpp` 两个文件。
2. **不许双门控**：这是最容易悄悄犯的错 —— 上游 flip queue 在 presentation queue 上排 gate，
   而我们后端 `present()` 原本还会 **先** `WaitForSingleObject(frameWaitable)`。
   现在 `upstream_live` 为真时那道闸直接跳过（`96c` 里 `MGPU_HOST_WAITABLE=1` 仍然合理，
   因为自研回退路径要用它）。
3. **1X 不 Unregister**：上游 `RestoreIdleLatency` 会在 16 个非批 Present 后把延迟降回；
   我们只在 k 变化时 `reset(handle, ++generation)`（`set_interp` 成功即触发，1X 的 `set_interp(0)`
   也算一次世代切换，代价只是重开时钟）。

### 验收（真机，尚未执行）

```bat
96c_vrr_host_flipq.bat        rem 上游路径
99_check_flipq.bat            rem 看 [mfg] 段

rem 回退对照（自研 flip queue，= M1 前行为）
set "MGPU_XEFG_PACING=self"
96c_vrr_host_flipq.bat
```

要看的关键行：

| 行 | 期望 |
|---|---|
| `[mfg] Install(0x...) -> 1` | hook 装上了（失败会带 err=） |
| `[mfg] Register(handle=.. gen=1) -> 1` | owner 注册成功（失败常见原因：`queue_layout`） |
| `[mfg] flip_queue_config ... enabled=true` | flip queue 真的开了 |
| `[mfg] flip_queue ... outputs=3/4 index=..` | 三站点识别到批（`site_off=0x220db2/0x2202ed/0x220467`） |
| `refuse(=small_chain)=0` / `watchdog=0` | M1 的 8 buffers 起作用了 |
| `[host] upstream pacing: out=.. (+116/s)` | 上游 native Present 计数贴面板刷新 |
| `[host] rate=... out_meas≈116` | 端到端输出率 |

### 已知风险 / 未做

- **`queue_layout` 失败**（计划 §7 已列）：上游要 handle→chain→presenter 全链校验。我们是 desc 路线，
  chain 由 XeFG 建，理论上与它 profiled 的布局一致；第一次跑若失败，日志会直接给出原因串，
  此时自动退回自研，不会崩。
- **M3 的 sleep 点 / Present 包夹还没接**（`sleep_before_input` / `begin_game_present` 门面已就位但没人调）。
- **M4 的 pacediag CSV 落盘目录不可重定向**（见 M0 那节的更正）：`MGPU_PACING_DIAG=1` 打开后
  文件在 **exe 目录**（不可写则 `%TEMP%`），不是 `MGPU_LOG_DIR`。


## M3 · 低延迟 pacing — 2026-12-08（代码已落地，待真机验收）

### 三个接线点（都要"位置对"才有意义）

| 上游调用 | 我们放在哪 | 为什么是这个位置 |
|---|---|---|
| `SleepBeforeInput(false)` | 主循环顶部：单 allocator 的 `fence->SetEventOnCompletion + WaitForSingleObject` **之后**、本帧 prep 之前 | 上游把"真帧 Present 里每次都会有的那部分 hold"搬到游戏读输入之前的 sleep 点。我们的循环里，这个 fence 等待点就是"上一帧已结束、本帧还没读 producer"的唯一位置。`proven=false` 表示这不是游戏自己的 XeLL/Reflex sleep（上游明确支持的回退点） |
| `BeginGamePresent(handle)` | 紧贴 `h.fg.present(...)` 之前 | 上游用它量"游戏线程在这个 Present 里等了多久"（wall−CPU） |
| `EndGamePresent()` | `h.fg.present(...)` 返回之后立刻 | 上游要求 "End right after it returns, before the host's sleep point" —— 我们的 sleep 点在下一轮循环顶部，顺序天然正确 |

`handle` 就是 M2 已经暴露的 `XessFgBackend::xefg_handle()`（= `xefgSwapChainD3D12CreateContext` 的返回值），
所以 M3 不需要新的生命周期概念。

### 改了什么

| 文件 | 改动 |
|---|---|
| `mfg_pacing_host.h/.cpp` | 门面补 `LatencySnapshot` + `read_latency_pacing()`（把上游 `LatencyPacingSnapshot` 逐字段映射成我们自己的 POD，上层不认识上游类型） |
| `xess_fg_backend_win.cpp` | `SetLatencyPacing` 改为读 `MGPU_LATENCY_PACING`（0 auto / 1 on / 2 off），仍在 `Register` 之前设 |
| `vrr_host_win.cpp` | ① fence 等待点后 `sleep_before_input(false)`；② 真帧 Present 用 `begin/end_game_present` 包夹；③ 每秒 `[host] latency pacing: ...` |
| `96c` / `99_check_flipq` | 96c 写清 `MGPU_LATENCY_PACING` 与 `[host] latency pacing` 行；99 的 findstr 加上 `latency pacing` |

### 只在 `upstream_pacing` 为真时启用

三处调用都挂在 `h.upstream_pacing`（M2 的 Install+Register 成功）之下。所以：

- 没有上游树 / 上游失败 → 自动退回自研，M3 的所有代码路径**零影响**；
- `MGPU_XEFG_PACING=self` 回退时同样不影响（自研 meter 有自己的节拍，不能被上游 sleep 干扰）。

### 验收（真机，尚未执行）

```bat
96c_vrr_host_flipq.bat                     rem 上游 + 低延迟（默认 auto）
rem A/B：只关低延迟，保留 flip queue
set "MGPU_LATENCY_PACING=2" & 96c_vrr_host_flipq.bat
rem 强制开（auto 判不出来时用）
set "MGPU_LATENCY_PACING=1" & 96c_vrr_host_flipq.bat
```

| 看什么 | 期望 |
|---|---|
| `[mfg] flip_queue_latency` | 出现 `base→capacity` 的抬/降（进 RUN 时抬，回菜单/idle 降） |
| `[host] latency pacing: mode=0 take=N` | `take` 持续递增（说明 sleep 真的被搬走了） |
| `held=..ms slack=..ms slept=..ms` | `slept` 量级与 `held × take比率` 相当，不是 0、也不是几十 ms |
| `age=..ms` | 每帧刷新（不是 -1） |
| dup/gap（`[host] rate=...` / P29 行） | 相对 M2 **不变差** |

1X / 菜单：`[mfg] flip_queue_latency` 不应抬 latency（上游 `RestoreIdleLatency` 负责降回）。

### 已知风险

- **sleep 放错位置会直接掉帧**：我们把 sleep 放在 fence 等待之后。如果真机上 `slept` 明显
  大于 `held`（说明上游按"游戏 sleep 了多久"给了过大的额度），立刻 `MGPU_LATENCY_PACING=2`
  关掉低延迟，只留 flip queue，并把读数记进来。
- **`take=0` 但 `mode=0`**：说明上游判定"没有可搬的 hold"（常见于 1X 或 batch 太浅）。
  这不是错误，`[mfg] flip_queue_latency` 会给出它的理由。
- 上游的 `ReadLatencyPacing()` 返回的是**自上次调用以来**的均值，所以我们每秒读一次，
  数值是"这一秒的真实帧"的统计，不是全程。


## M4 · 显示统计 + VRR 联动 — 2026-12-08（代码已落地，待真机验收）

### 改了什么

| 文件 | 改动 |
|---|---|
| `xess_fg_backend_win.cpp` | （M2 已接）`SetPacingDiagnostics(MGPU_PACING_DIAG)`；本步无新增 |
| `vrr_host_win.cpp` | ① 每秒 `[host] upstream pacing: out=.. vsync=..ms gen=..`；② 每秒 `[host] pacing diag: vsync=..ms nominal=..ms drift=%+.2f%%`；③ **opt-in** `MGPU_CAP_FROM_VSYNC=1` → RUN 之前把 `vcfg.c_max_hz` 换成实测值并重建 `ConsumerControl`（只做一次，日志 `[host] cap: nominal=.. -> measured=..`） |
| `96c` / `99_check_flipq` | 96c 写清 `MGPU_PACING_DIAG`；99 的 findstr 覆盖 `pacing diag` |

### 两处刻意的"保守"

1. **cap 默认不换**：`MGPU_CAP_FROM_VSYNC` 默认 0，只观测。理由：cap 直接影响 producer
   限帧与 VRR 带边界（`cc.c_hz` / `df_lim_k` / flip 锚点周期都吃它），没有真机一轮 drift
   数据之前默认改它就是拿稳定性冒险。先跑 96c 记 `drift` 幅度，再决定是否设默认 1。
2. **CSV 落盘目录不追 MGPU_LOG_DIR**：`diagnostic_paths.h` 是上游头文件里的 inline 实现，
   目录是"exe 目录可写就用它，否则 `%TEMP%`"，**改不了**。`MGPU_PACING_DIAG=1` 之后
   去 exe 目录找 `*.pacediag.*.csv` / `*.pacing.trace`。

### 验收（真机，尚未执行）

```bat
set "MGPU_PACING_DIAG=1" & 96c_vrr_host_flipq.bat
rem 然后去 bin\ 目录找 <exe名>.pacediag.<start>.g<gen>.<n>.csv 和 *.pacing.trace
rem 判据：displayed gap 的 p99/p50 < 1.15
rem 记录一轮 [host] pacing diag 的 drift（名义 120 vs 实测），再决定：
rem   set "MGPU_CAP_FROM_VSYNC=1" & 96c_vrr_host_flipq.bat
```

---

## M5 · 收尾 — 2026-12-08（已完成）

| 项 | 结果 |
|---|---|
| 自研路径标记 | `flip_queue.h` / `flip_queue_win.cpp` / `flip_buffer_clock.h` 文件头都加了 **回退专用（fallback only）** + 三条触发条件（`MGPU_XEFG_PACING=self` / 上游失败自动退回 / 构建无上游树） |
| 主线模板 | `96c` = 上游（`MGPU_FLIP_QUEUE=1`），watch 行改成 `[mfg] ...` |
| 回退对照 | **新增 `96d_vrr_host_flipq_self.bat`**：与 96c 完全同一套 env，唯一差别 `MGPU_XEFG_PACING=self`，输出 `logs\vrr_host_flipq_self.log` |
| 许可 | `NOTICE` 第 2 项补：上游 `sdk_pacing.cpp`（V1.7.3，MIT）**原样编译**、需要哪些头、5 个 shim 符号在哪、上游树不入库与获取方式、无树时的降级行为 |
| 文档 | 本文（M0–M5）+ 计划文档 + `00_README` 的脚本清单 |

### 剩下的只有真机

代码侧 M0–M5 全部落地，但**每一步的验收都必须在 RX 6750 GRE 真机上跑**：

```
03e/03d 起游戏（场景内，DLSS FG on）
96  / 96b        -> 基线（desc + 3 buffers，不应劣化）
96c              -> 上游（Install/Register/flip_queue_config + 低延迟）
96d              -> 自研对照（同一套 env，只换 pacing 拥有者）
99_check_flipq   -> 判定汇总
```

真机若在某一步失败，回退开关都是单变量：

| 失败现象 | 回退 |
|---|---|
| 8 buffers 仍 `DEVICE_REMOVED` | `MGPU_HOST_CHAIN=handover` + `MGPU_HOST_BUFFERS=4` |
| `[mfg] Register ... err=queue_layout` | 自动退回自研（也可显式 `MGPU_XEFG_PACING=self`） |
| 低延迟把帧率压下去（`slept` 远大于 `held`） | `MGPU_LATENCY_PACING=2`（只关低延迟，留 flip queue） |
| 实测 cap 反而变差 | `MGPU_CAP_FROM_VSYNC=0`（默认就是 0） |


---

## 6 指标（每次升级都要过）

1. 输出 fps ≈ 116
2. `[mfg] flip_queue_config enabled=true`
3. `refuse(=small_chain)=0`、`watchdog=0`
4. displayed gap `p99/p50 < 1.15`
5. 1X / 菜单不抬延迟
6. 0 崩溃 / 0 掉设备（无 `0x887A0005`）

---

## 结构修复（S0–S4）· 2026-12-08 起

M0–M5 的结论（desc 链 / native hook / owner handle / 8 buffers / 低延迟接线）全部**成立**，
但四轮真机 96c 暴露了**宿主侧的结构问题**，已单独立案：
**`docs/design/ROUTE_A_STRUCT_FIX_PLAN.md`**。

### 四轮真机数据（上游已接管、buffers=8）

| 轮 | in | k | pres | cap | acq | flip | out_decl | `present_p50` | `production_p50` | `target` | `coupled_full` | `deep` | vper | 现象 |
|---|---|---|---|---|---|---|---|---|---|---|---|---|---|---|
A | 57.9 | 2 | 58 | 58 | 58 | 115.8 | 115.8 | 2.58ms | 13.7 | 16~27 | 89% | 0 | 8626us | ✅ 平稳 |
B | 33~37 | 3 | 31~33 | 36~39 | 31~33 | 95~100 | 98~111 | 13.7ms | 50.0 | 55~62 | ~100% | 0 | 9.9~11.0ms | ⚠️ 开始滑 |
C | 27~30 | 4 | **20** | 30 | **20** | **86.5** | 115 | **24.3ms** | **68.7** | **76** | **100%** | 5 | 11122us | ❌ 塌陷 + 闪烁 |

### 三条实测关系（已写进规划文档 §1.1）

1. **没有"输出短交"，是"输入被我们顶下去"**：`pres = acq = 20 < cap = 30`，
   输出 `= pres × outputs = 80 ≈ flip 86.5` ✓；`out_decl` 用抓帧率算所以显示成"短交 28%"（**假读数**）
2. **`present_p50 ≈ (k−1) × vblank`**：2.58 / 13.7 / 24.3 ms vs 8.3 / 16.6 / 24.9
3. **`production_p50 ≈ 1/pres`**：17.2→13.7 / 32→50 / 50→68.7，**上游把我们的循环周期当成了 production**

### 四个结构缺陷（待修）

| # | 缺陷 | 证据 |
|---|---|---|
D1 | 链预算（8×8.5=68ms）< 深度目标（76ms） | 轮 C `target=76 > 68` → `coupled_full=507/507` |
D2 | 在飞上限（`outputs+1=5`）< 它自己要的深度（≈9 槽） | 自研路径给的是 `buffers-1=7`，所以自研不饱和 |
D3 | `prep`(15~26ms) + `present`(2.6~24.3ms) 串行 → `prep` 是 vblank 的 2~3 倍 | 反推 `1/pres − present_p50` |
D4 | VRR 判据用 `present_p50`(3/6ms) 当"面板跟随证据"，门控后必然 `slow` → 误报 `novrr` | 轮 C `present=24.3ms` + `vper=11.1ms`（面板其实在跟随）|

### 落地顺序

`S0 观测先行` → `S1 容量对齐（当天可验）` → `S2 prep 提前一批（真结构）` → `S3 判据与 k 预算` → `S4 解耦兜底`

### S0 + S1 已落地（2026-12-08，代码 + 部署完成）

| 改动 | 位置 |
|---|---|
`[host] loop: n period prep submit present other (sum) ->/s \| k out_in out_acq` | `vrr_host_win.cpp` 主循环四段计时 + 每秒汇总 |
`out_acq = acq × k`（与 `out_in = in × k` 并列）| 同上（消灭"假短交"读数） |
`XessFgInitDesc::preferred_outputs` | `include/mgpu/fg/xess_fg_backend.h` |
`buffers = clamp(2k+4, 8, 16)`，**仅在走上游 flip queue 时生效** | `xess_fg_backend_win.cpp`（`scope_on`） |
`max_latency` 初值 `chain_bufs-1`，`MGPU_FG_MAXLAT` 放宽到 `1..16`；scope 关掉时仍 `1` | 同上 |
`[mfg] chain budget: buffers=.. vblank=.. budget=..ms maxlat=..` + `[host] chain k-max=..` | 同上 / 宿主 |

**为什么 96/96b 不受影响**：`preferred_outputs` 只在 `flip_queue && !pacing_self` 时非 0；
否则 `chain_bufs=0` → 不建 `NativeBuffersScope`、`maxlat` 仍是 1 → **链深与在飞上限与 M2 之前完全一致**。

**验收命令**（真机，两次）
```bat
96c_vrr_host_flipq.bat                          rem k 自动（会到 k=3/k=4）
set "MGPU_HOST_FG_K=4" & 96c_vrr_host_flipq.bat  rem 固定 4X
```
看：
- `[host] chain k-max=4 (auto) -> native buffers 12..16`
- `[mfg] chain budget: buffers=12 vblank=8.333ms budget=100.0ms maxlat=11`
- `[host] loop: period=.. prep=.. present=.. | out_in=.. out_acq=..`（**首次能直接看到 prep 的真实值**）
- `coupled_full`（应 <20%）、`present_p50`（应 <4ms）、`acq ≈ cap`

### S2 已落地 + β 达成（2026-12-08，含真机实测）

**S2 实现**（`vrr_host_win.cpp`）：**双缓冲命令槽** —— `alloc2/list2` 与主槽每次迭代交换
（`ComPtr::Swap`），循环顶部只等"两批之前"那次提交的 fence（`fval_slot[slot]`），
于是"等上一批 GPU 完成"从关键路径消失。`MGPU_PREP_AHEAD=0` 一键回退单缓冲。

**实测效果**（同一台机、我自跑，每组 26s）

| 场景 | 配置 | `period` | `prep+submit` | `present` | `other` | 批/秒 | `flip` | `vrr` |
|---|---|---|---|---|---|---|---|---|
k=2 @ in=57 | β + 单缓冲 | 26~29ms | 0.3 | 2.1~2.7 | **23~27** | 34~38 | 115 | active |
k=2 @ in=57 | **β + S2** | **17.2~22.5** | 0.24 | 8.8~16.5 | **5.8~8.2** | **44~58** | 96~109 | novrr(过渡) |
k=3 @ in=37 | **β + S2**（96d 现状） | 26.4~28.2 | 0.25 | **1.4~3.2** | 23.1~26.3 | 35.4~37.8 | **112~114** | **active** |

> k=3 @ 37fps 时 `other` 又回到 23~26ms —— 但那是 **`drain_game` 在等 WGC 的下一帧**
> （`1/in = 26.7ms`），是物理下限，不是浪费。S2 在 k=2/57fps 那组已经把 GPU 等待压到 6~8ms。

**β 的最终形态（96d）**
```bat
set "MGPU_XEFG_PACING=self"      rem 上游完全不介入（不 Install）
set "MGPU_FLIP_QUEUE=1"          rem 自研 gate 执行上屏节奏
set "MGPU_NATIVE_BUFFERS=0"      rem 不抬 native 链（>8 会崩，8 也会加重反压）
```
```
out_acq == out_decl（不丢输入）   flip 112~114Hz   rpp 1.04   vrr=active
present 1.4~3.2ms                period ≈ 1/in      0 崩溃
```

**仍未解（不阻塞 β）**
1. `NativeBuffersScope > 8` → `0xC0000005`
   （cdb 栈：`xefg_pacing::Detour@615 → libxess_fg native present → d3d11!D3DPerformance_GetStatus+0xcb98`）
   —— 只在"想给 k=4 更大链深"时才需要，当前 scope 默认硬顶 8、β 用 0。
2. k=4 @ 低输入率（≤30fps）在 3 缓冲下会被 `small_chain` 拒 → 需要第 1 条先解。

### 三组同场景对照（2026-12-08 21:25，真机转圈 ~47s/组）

| 指标 | **β（self gate, scope 0）** | **α（上游接管, scope 8）** | **base（完全不接管）** |
|---|---|---|---|
`loop period` | 27.5 ms | 29.9 ms | 26.9 ms |
`present` p50（loop/rate） | **4.3 / 3.2 ms** | 18.6 / 15.5 ms | 8.2 / 6.6 ms |
`other` | 22.9 ms | 11.0 ms | 18.4 ms |
`out_in → out_acq` | 110 → **110** ✅ | 109 → **101** ❌ 丢 7% | 113 → **112** ✅ |
`flip` | 112.9 Hz | 105.2 Hz | **114.8 Hz** |
`rpp` | 1.03 | 1.05 | 1.03 |
`acq / cap` | 37 / 37 ✅ | **34 / 37** ❌ | 38 / 38 ✅ |
**`vrr=active`** | **43/48 = 90%** | 41/48 = 85% | 34/48 = **71%** |
`vrr=novrr` | **1** | 1 | **11** |
`OVER_SUPPLY` / `small_chain` / `refuse>0` | 0 / 0 / 0 | 0 / 0 / 0 | 0 / 0 / 0 |
崩溃 | 无 | 无（scope 硬顶 8 后不再崩） | 无 |

**结论：β 定为主线。**
- `present` 最低（4.3ms vs α 18.6ms）—— I1「关键路径只做 handoff」成立
- **不丢输入**（`out_acq == out_in`、`acq == cap`）；α 丢 7%
- `vrr=active` 90%（base 只有 71%、`novrr` 11 次 → 没 gate 平滑时面板跟随不稳）
- base 的 `flip` 略高（114.8）但状态抖，是"不过问"换来的平稳，不是可控的

### D4 判据收尾（2026-12-08，已落地）

改 `include/mgpu/runtime/vrr_host.h`：

| 改动 | 原因 |
|---|---|
新增输入 `out_acq_hz`（= `acq × k`）| 原来用 `out_decl_hz`（`in × k`）。宿主被 credit 顶住时它会高估 → `flip ≈ out_decl` 的 ±10% 落进灰区（真机 `out_decl=115` / 真实 80） |
新增输入 `gated` | **有 GPU 侧门控时 `present_p50` 是"gate 让我们等多久"，不是"面板是否跟随"**（β 4.3ms、α 18.6ms，都会越过 3/6ms 阈值）→ 门控期间**只信翻转证据**，翻转也不成立就保持状态，不误降级 |
`pinned` 容差 **2% → 3%** | `117.8 vs 120` 只差 1.8%，原来会被判成"钉死刷新"（`FLIP_FIXED`） |

宿主侧：`s.out_acq_hz = acq_hz × k`、`s.gated = upstream_pacing || (pacing_live && flip_queue)`。

**真机验证（96d / β，26s）**
```
rate 行 26 条：active=22  novrr=0  probing=3  unknown=1
FLIP_VRR=24   FLIP_FIXED=0   FLIP_LFC=0   OVER_SUPPLY=0
loop: period=27.2~28.7ms  present=2.04~6.10ms  out_in≈out_acq(110=110)  k=3
```
- 启动的 3 个 `probing` + 1 个 `unknown` 之后，**RUN 期间 100% active**
- `FLIP_FIXED` 从"偶尔出现"变成 **0**（pinned 3% 生效）
- `novrr` **0**（之前 base 组有 11 次）
- 单元测试仍 **49/49**（新增字段都有默认值，策略测试不受影响）

### F1 / F2a 探索结论（2026-12-08，代码已就位但**默认关**）

**目标**：让自研闸门真的按槽摊帧（当前 `held=0`、`interval=0`，等于"就绪即放"）。

**过程中修掉 4 个真 bug**（都在"学 interval / 定批锚点"这条链上）：

| # | bug | 证据 | 修法 |
|---|---|---|---|
1 | `submit` 跨线程读 host 喂料，被后续迭代覆盖 | `fq batch` 批间隔 `11.3/34.2/53.7/2.5/31.3ms`（应恒定 ~27） | 改为闸门入口就地 `NowNs()` |
2 | `sample=delta/outputs` 学出 2.7/5.4ms（< 1 vblank，物理不可能） | `interval=2741100 / 5375900` | 给 interval 加**地板** `floor_`（= 批预算/k，夹在 4~20ms） |
3 | `floorRunaway` 把有效 interval 误判"跑飞"→ 重置 | 连续 reset、闸门关掉 | 已知 floor 时不再判跑飞 |
4 | real 帧被 gate → 单线程 Present 被 3 缓冲的链挡住 | 开 floor 后 `present=41~75ms`、输出掉到 35~40/s | **F2a**：real 帧不进闸门（`MGPU_FQ_UNGATE_REAL=1`），gate 只落在 generated 帧 |

**打开后的效果（证明闸门本身可用）**
```
held: 0 → 9~22ms      late_firsts: 232 → 1~6      interval: 0 → 8.8~30ms
```
但随后 `present` 涨到 41~75ms、`rpp` 1.8~2.0 → 输出掉到 35~40/s：**链条被 hold 的帧占满**。

**最后剩下的唯一卡点（F2c）**：**批时间戳的归属错位**。
XeFG 一批的呈现顺序里 **real 帧不在首位**（generated 先出），所以
"host 的 real-frame handover 时刻"（真正代表批交付节奏）与"批首被 gate 的时刻"错开一个批。
现在拿到的 submit 要么是 presenter 线程的 burst 时刻、要么是上一批的残留 → 学出的 interval 仍是 0/8.8ms 抖动。

**开关现状（都默认关，β 已恢复并验证）**
```bat
set "MGPU_FQ_FLOOR=1"        rem F1：给时钟地板（会让闸门真的 hold）
set "MGPU_FQ_UNGATE_REAL=1"  rem F2a：real 帧不进闸门（避免 Present 被链挡住）
```
β 默认态（刚验证）：`present=3.28ms`、`flip=116.2Hz`、`rpp=1.03`、`vrr=active`、`out_acq==out_in`、0 崩溃。

**F2c 要做的（下一步）**：把 host 的 real-frame handover 作为**批锚点**，用一个批的偏移
喂给时钟（`batchSubmit[N]` 作用于第 N 批的批首），而不是在批首呈现时现取。
配合 F2b（解 `scope>8` 崩溃把链抬到 12/16）后，`MGPU_FQ_FLOOR=1 + MGPU_FQ_UNGATE_REAL=1` 才可正式验证。

**F2c（批锚点环形队列）结果：仍然不行，原因已定位**

实现：宿主每帧真帧入队一个 handover 时刻（SPSC 环，16 槽），闸门每个批首出队一个。
真机结果：`ready − submit = **1.87 s**` —— 环里的条目落后 1.87s（宿主推得比闸门取得快），
而 `readyNs` 是 meter 线程的**当前**时刻 → `onTime` 永远为假 → 时钟仍学不出 interval。

即使把两边都改成同一 TU 的 QPC 时基（`set_buffer_batch` 用自己的 `NsFromQpc`），问题依旧：
**宿主的"批交付时刻"与 meter 线程的"当前时刻"之间隔着一段流水线延迟，
靠"喂时间戳"在原理上无法对齐。**

**结论：批锚点必须由宿主线程自己算（F3），不是喂时间戳能解决的。**

```
宿主线程（Present 前）： flip_queue::begin_batch(ctx, outputs)
                         // 用 flip queue 自己的时钟打点 + 规划本批 k 个槽位；
                         // 返回本批首槽时刻
meter 线程：             只按"已规划、未到时刻"的列表 Signal(gate, value)

好处：批时间戳与槽位全部在同一个线程/时基上 → onTime / late / compensated 才成立
工作量：~150 行（把 clock.Plan 的调用点从 meter 线程移到 before_present 的批首，
        meter 线程改为消费规划表）
```

**当前代码状态**：`MGPU_FQ_FLOOR` / `MGPU_FQ_PLAN_ON_HOST` **默认开**（`=0` 可关）；
`MGPU_FQ_UNGATE_REAL` 仍默认关。F2c 的环形队列作为 F3 的基础保留。β 默认态已验证：
`present=1.81ms`、`period=29.87ms`、`out_acq==out_in`、`flip=105.3Hz`、`vrr=active`、0 崩溃、0 残留进程。

**F3 实施方案（已细化，待做）**

真障碍不是"算不出槽位"，而是**时钟对象的所有权**：`JitterBufferClock` 现在按设计
"只归 meter 线程所有"（`flip_queue_win.cpp` 的注释），从宿主线程调 `Plan()` 就是数据竞争。
所以 F3 是一次**所有权迁移**，不是补丁：

1. **时钟所有权从 meter 线程搬到宿主线程**（`before_present` 同线程）
   - `Owner::clock` 的读写全部集中到宿主线程
   - meter 线程只保留 gate/ready/pass 三个 fence + `signaled` 计数（已有 mutex）
2. **`before_present` 内规划**（宿主线程，同一时基）
   ```
   批首： now = NowNs();
          pl  = clock.Plan(now, now, /*first*/true, outputs, lastGateOpenNs, coupled, false);
          item.releaseNs  = pl.ns;           // 本批首槽
          item.intervalNs = pl.interval;
   批内： item.releaseNs = 首槽 + index * interval;
   ```
   （用 `submit` 代替 `ready` 来定批首槽 —— 上游也是用 handover 定批首；`ready` 只留给
     "late/held" 统计，由 meter 线程回报原子计数。）
3. **meter 线程改为纯执行**：`slot = item.releaseNs`，不再调 `Slot()`/`Plan()`，
   保留 `WaitReadyUntil` + `PreciseSleepUntil(committed − lead)` + `Signal`。
4. **统计迁移**：`late/held/deep/compensated` 在宿主线程 `Plan` 之后直接累加；
   `lateOutputs`（真越过槽位）由 meter 线程累加（它才知道实际 signal 时刻）。
5. **灰度**：`MGPU_FQ_PLAN_ON_HOST=1`（默认关），验收四条件
   `held>0 && present<4ms && late_firsts<20 && out_acq≈out_in`。

**当前已落地的准备**：`Item` 已加 `releaseNs / intervalNs / planned` 三个字段（默认不用，
零行为影响）；β 默认态刚复验 `present=2.05ms / flip=109.9Hz / vrr=active / out_acq≥out_in / 0 崩溃`。

**F3 结果：成功（2026-12-08）**

实现：**时钟加一把短锁**（`Owner::clockMutex`，比迁所有权风险小得多），
并让**宿主线程在 `before_present` 的批首**直接调 `clock.Plan(now, now, true, outputs, ...)`
（`now` 与随后的 handover 同一时刻/同一时基），把 `item.releaseNs / intervalNs / planned` 填好；
meter 线程只按 `item.releaseNs` 开闸，不再自己 `Plan`。灰度开关 `MGPU_FQ_PLAN_ON_HOST=1`。

**真机（21s，96d 配置 + `MGPU_FQ_FLOOR=1` + `MGPU_FQ_PLAN_ON_HOST=1`）**

```
[host] flip queue: interval=**9.404ms**  target=14.106ms  lead=500us  **held=0.915ms**
[host] loop: period=27.29ms  prep=0.11  submit=0.08  **present=1.57ms**  other=25.53 -> 36.6/s | k=3
              out_in=**110.0** out_acq=**110.0**
[host] rate: in=36.7 out_decl=110.0 **flip=111.9Hz** rpp=1.01 present_p50=**1.43ms**
              **vrr=active**（17/17 窗口） acq=37=cap vper=8958us
```

**四条件全部满足**：`held>0`(0.915ms) ✓、`present<4ms`(1.43) ✓、`out_acq==out_in` ✓、`vrr=active` ✓
（`late` 计数偏高 —— 是"实际 signal 略晚于规划槽位"，lead 目前还是 500µs 的默认值，属下一轮微调项。）

**这是第一次"抖动缓冲真的在起作用、而关键路径没被反压"**：
`interval` 学到了 9.4ms（≈ 110Hz 的自然间隔）、`held` 只有 0.9ms、`present` 1.4ms。

**F3 已转默认 + 长跑验证（2026-12-08，~240s，无任何 env）**

`MGPU_FQ_FLOOR` / `MGPU_FQ_PLAN_ON_HOST` 默认开（`=0` 才关）；`96d` 脚本无需加任何开关。

```
启动即确认：  [fg] flip queue: PLAN-ON-HOST=1 (F3)

全程累计：    out=22952  batch=7651  refuse=0  ready_to=0  deep=0  wd=0
              → 95.6 输出/s、31.9 批/s、**零拒绝/零就绪超时/零深闸**

interval 序列： 9.36 → 9.92 → 9.20 → 11.09 → 9.49 → 12.51 → 10.30 → 11.42 ms
held 序列：     0.30 → 0.76 → 0.17 → 3.07 → 0.12 → 7.11 → 2.34 → 0.65 ms   ← **闸门自适应真在 hold**
present_p50：   1.5–3.1 ms（最大 5–23ms 偶发 hitch，随场景）
flip：          103.8 – 119.5 Hz        rpp：1.02 – 1.14
out_decl≈out_meas 全程一致（无丢帧）；vrr=active ≈ 85% 窗口
（另 15% 是 fps 突变瞬间 `FLIP_FIXED`，1–2 窗后自动回 active），0 崩溃、0 残留进程
```

**结论**：闸门不再是"空转的支架"——它按学到的 9–12ms 槽位摊帧、只 hold 0.1–7ms，
关键路径 `present` 稳定在 1.5–3ms，`out=in` 不丢，VRR 自动保持。**β 从"手当执行"升级为"手当执行 + 缓冲真生效"。**

**已知待跟进**（不阻塞）：
1. `lead` 仍是 500µs 常量（F3 路径不再喂 `passLead`，`late≈33%` 与此相关）→ 补 `first_lead/inner_lead` 分离
2. `acq!=cap` 约 38% 窗口（fps 迁移瞬间的正常波动，`out_decl==out_meas` 说明没丢帧）

### 判据基准

> 好结构必须让**关键路径与显示节奏解耦** —— 这正是我们自研 flip meter 当初守住的线。

