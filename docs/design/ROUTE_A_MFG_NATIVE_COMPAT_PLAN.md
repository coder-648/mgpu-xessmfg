# 路线 A（修订）：改我们的结构去贴合 MFG-Unlocker，保留双卡全部成果

日期：2026-12-08　状态：**已选定，待落地**（本文取代路线 B 作为主线）
基线：提交 `9a437289` + flip queue 自研移植（作为回退保留）
上游：`third_party/MFG-Unlocker-main` = **V1.7.3**（`source/native/xess/sdk_pacing.cpp` 4211 行）

> **一句话**：宿主仍然是我们（三态 FSM、WGC+xm 传输、VRR/cap、颜色/HDR 全部不动），
> 但把 **呈现层削成与 MFG-Unlocker 同构**（desc 建链 + native Present/Pace 双 hook + owner=CreateContext handle），
> 于是上游的 `sdk_pacing.cpp` 可以**原样编进我们的 build**，以后升级只需 `rsync third_party` + 重编 + 回归。

---

## 0. 决策（与路线 B 的区别）

| | 路线 B（已放弃） | 路线 A（本方案） |
|---|---|---|
| FG/pacing 由谁跑 | OptiScaler + 插件（外部进程/游戏进程） | **上游源码直接编进 `mgpu_consumer`** |
| 双卡（XeFG 在 AMD） | 丢失（除非重做 P2） | **保留**（我们本来就是 AMD 侧宿主） |
| 三态 FSM / transport / cap | 交给 OptiScaler | **完全保留**，仍是速率主人 |
| 追上游方式 | 换 DLL | `third_party` 原样同步 + 重编（不改上游一行源码） |
| 代价 | 丢双卡、GPL 打包 | 需要我们改 4 处结构（下面 §1） |

---

## 1. 现状 vs 上游：要改的 4 处结构（都有今天的真机证据）

| # | 差异 | 现状 | 上游要求 | 证据 |
|---|---|---|---|---|
| **S1** | **交换链路线** | 我们 `CreateSwapChainForHwnd` 自建链 → handover 给 XeFG（`swapchain_desc=nullptr`），XeFG 内部再建 native 链 | `InitFromSwapChainDesc(hwnd, desc, fs, queue, factory, params)`，`pApplicationSwapChain=NULL` → **按 desc 建链**，再 `NativeBuffersScope` 抬到 8/16 | `vrr_host_win.cpp:1066`；2026-12-08 实测链 **>4 buffers → DEVICE_REMOVED** |
| **S2** | **hook 层次** | 打 thunk `0x25C0`；所有 Present 的 `_ReturnAddress()` 都是 `0x220A57` | MinHook 挂 **native Present `0x21F730` + native Pace `0x21EE30`**，用三站点 `0x220db2/0x2202ed/0x220467` + 栈帧（`First()`）识别批 | `sdk_pacing.cpp:3480`；今天 `[fg] flipq probe` 全部 `site_off=0x220A57` |
| **S3** | **owner 生命周期** | 无 owner 概念；我们自造 `presenter+0x10` 取队列、`lastGenerated` 兜批首 | `Register(handle, generation, device)` + `Live()/ContextParts()` 每批校验 handle→impl→chain→presenter/native/queue | 今天 `queue_layout` 失败即为此 |
| **S4** | **延迟/显示统计** | 无 | `latency_pacing`（需 game-thread sleep 点）、`dispoll`（displayed gap）、`VrrRefreshNs()`/`OutputPresents()` | 上游能力，我们缺 |

**不需要改的（必须原样保留）**：三态 `1X→MEASURE→RUN`（`fsm.cpp`/`consumer_control`/`pacing_governor`）、
transport（WGC 颜色 + xm 环 MV/Depth + credit + `df_lim_k`/cap）、VRR 策略与遥测、颜色/HDR（R10G10B10A2+PQ）、
UI/HUDless、`MGPU_*` 模板与四个测试脚本。

---

## 2. 目标结构

```
mgpu_consumer.exe（AMD 6750 GRE）  ← 仍然是我们
 ├ 三态 FSM / 速率 cap(116) / VRR 策略 / 遥测        （原样）
 ├ WGC 颜色 + xm 环 MV/Depth（跨卡）                 （原样）
 ├ XeFG 后端（xess_fg_backend_win）
 │    · 改：CreateSwapChain **desc 路线**，BufferCount=8（S1）
 │    · 新：把 CreateContext 的 **handle** 暴露出来（S3）
 ├ ★ 上游 pacing 层（原样源码编入）
 │    sdk_pacing.cpp + sdk_pacing_meter.h + latency_pacing.h + pacing_trace/diag.h + cadence_stats.h
 │    · Install(libxess_fg.dll)：MinHook native Present(0x21F730) + Pace(0x21EE30)   （S2）
 │    · Register(handle, generation, device) → flip queue 自己解析队列/链/容量       （S3）
 │    · NativeBuffersScope(factory, provider, 8)：把 XeFG 自建的链抬到 8              （S1）
 │    · SetLatencyPacing(auto) + SleepBeforeInput(false)：把我们的帧循环 sleep 点给它 （S4）
 │    · SetPacingDiagnostics(on)：出 per-output trace / CSV                          （S4）
 └ 我们只做"胶水"：9 个 shim 符号 + 生命周期调用（§4）
```

**速率分工（关键，不许动摇）**：
- **我们**决定 k（三态 FSM）与输入速率（producer limiter + cap 116）→ 保证面板留在 VRR 带内。
- **上游**只决定"批内 k 张怎么摊到屏幕上"（flip queue 的 slot/lead/相位/缓冲）与低延迟 sleep。
- 上游的 `DynamicMFG` 不使用（那是 OptiScaler 的 k 决策，与我们的 FSM 冲突）。

---

## 3. 三个设计决定

### D1：上游 pacing **整包编入**，我们只补符号（不改上游一行源码）

已验证：`sdk_pacing.cpp` 对外部世界的依赖**只有 9 个符号**：

| 上游符号 | 用在哪 | 我们怎么实现（新文件 `src/fg/mfg_compat_win.cpp`） |
|---|---|---|
| `xess_mod::WriteLog(tag, json)` | 所有事件日志 | 转发到我们的日志（`[mfg] <tag> <json>`），保证 `flip_queue_config/native_buffers/flip_queue_latency` 可抓 |
| `xess_mod::Self()` | 模块固定（pin） | 返回 `mgpu_consumer` 的 HMODULE |
| `xess_mod::kGeneratedCapacity` | 批容量上界 | 直接用 `xess_policy.h` 的常量（他们头文件里已有） |
| `single_overlay::native::PinInterface(iface, slots)` | 队列/设备校验 | 校验 vtable 槽位可读（`VirtualQuery` 版），失败返回 false |
| `single_overlay::native::Unwrap(iface, out)` | 取真接口 | 直接 `QueryInterface`/原样返回（我们没有 overlay 包装层） |
| `single_overlay::dx12::DeviceIdentity(dev, out)` | 判同一设备 | 用 `IDXGIDevice::GetAdapter()->GetLuid()` 生成 identity |
| `adapter_vendor_kmt::Query(luid, ids)` | 记 vendor | DXGI 枚举 LUID→VendorId（0x1002/0x10DE/0x8086） |
| `optiscaler_host::MenuBackBuffers()` | 仅 OptiScaler 路由用 | 返回 8（我们不用 OptiScaler 的菜单） |
| `diagnostic_paths::Executable/FileName/LogDirectory` | trace/CSV 落盘 | 指向 `MGPU_LOG_DIR`（我们已有该 env） |
| `latency_probe::XefgOutput(...)` | latency 统计 | 返回 `OutputPresents()` 的等价计数（我们已有输出计数） |

外加两个**纯头文件**直接复用：`sdk_pacing_meter.h`（时钟）、`latency_pacing.h`（无 Windows 依赖）、
`cadence_stats.h`、`pacing_trace.h`、`pacing_diag.h`。
`xess_policy.h` 也用他们的（`kGeneratedCapacity=5` 等常量）。

> **为什么不挑函数复制**：挑函数 = 每次上游修 bug 都要重新 diff。整包编入 = `rsync`
> `third_party/MFG-Unlocker-main/source/native/{xess/sdk_pacing.*, xess/sdk_pacing_meter.h,
> …, latency_pacing.h, pacing_*.h, cadence_stats.h}` + 重编即可；shim 是我们自己的、稳定的 9 个符号。

> **⚠ M0 实施后的更正（2026-12-08）**：上表 9 行里，只有 **5 个**是真正的链接符号
> （`xess_mod::WriteLog/Self`、`optiscaler_host::MenuBackBuffers`、`latency_probe::XefgOutput`、
> `xvk::SetOutputFrame/ClearOutputFrame`）；`single_overlay::native::PinInterface/Unwrap`、
> `single_overlay::dx12::DeviceIdentity`、`adapter_vendor_kmt::Query`、`diagnostic_paths::*`
> 在上游是**头文件里的 inline 实现**，链接期不需要我们提供 —— 也就是说 §3-D1 表格里的
> "我们怎么实现"那三行实际是"**不用实现**"，代价是 `diagnostic_paths` 的落盘目录无法重定向
> （M4 取 pacediag 产物要按 exe 目录 / `%TEMP%` 找，而不是 `MGPU_LOG_DIR`）。
> `xess_mod::kGeneratedCapacity` 同理由 `xess_policy.h` 的 `constexpr` 提供。

### D2：链走 **desc 路线 + 8 buffers**（S1）

- `vrr_host` 不再自建链：把 `DXGI_SWAP_CHAIN_DESC1`（8 buffers、R10G10B10A2、FLIP_DISCARD、
  可选 FRAME_LATENCY_WAITABLE_OBJECT）交给 `XessFgInitDesc{ hwnd, factory, swapchain_desc, fullscreen_desc }`，
  `pApplicationSwapChain=nullptr`（backend 已支持这条分支）。
- 若 8 buffers 仍掉设备，再叠上游的 `NativeBuffersScope`（我们持有 factory，比他们更好做：
  直接 `factory->CreateSwapChainForHwnd` 我们自己接管，或在 scope 里临时换 vtable）。
- **验收点**：`[mfg] native_buffers ... buffers=8`；`chain latency base=1 capacity=7`；
  `96/96b/96c` 三个脚本行为与今天**一致或更好**。
- **回退**：`MGPU_HOST_CHAIN=desc|handover`（默认 desc，handover 保留）。

### D3：hook 改 **native Present + native Pace**，owner = 我们手里的 handle（S2/S3）

- 后端 `enable_pacing()` 改为**不再打 thunk 补丁**，而是：
  1. `sdk_pacing::Install(libxess_fg.dll, err)`（他们内部 MinHook 两个函数 + pin 模块 + 校验布局/SHA）；
  2. `sdk_pacing::Register(handle, generation, device, err)` —— `handle` 就是
     `xefgSwapChainD3D12CreateContext` 的返回值（我们本来就调它，改成存下来）；
  3. `sdk_pacing::SetFlipQueue(true)`、`SetPacingDiagnostics(on)`、`SetLatencyPacing(auto)`；
  4. 退出：`Unregister(handle, generation)` → 再 `enabled=0` → `destroy`（顺序照他们的注释）。
- **P29 的 thunk 补丁退役**：`PresentThunkRva(0x25C0)` 不再打；`SchedThunk/TimestampThunk` 停用
  （它们的 `HookPace` 已经接管 pace；我们的 `TryPace/TsDetour` 在 thunk 上本就不生效）。
  `xefg_pacing_win.cpp` 保留为 `MGPU_XEFG_PACING=self` 的**回退**，默认关。
- **k 变化 / 重连**：每次 FSM 改 k 或 1X↔RUN 切换 → `sdk_pacing::Reset(handle, ++generation)`；
  1X（FG 关）时保持 owner 但不出批（他们的 `RestoreIdleLatency` 会在 16 个非批 Present 后把延迟降回）。
- **验收点**：日志出现三站点 `site_off=0x220db2/0x2202ed/0x220467`（他们的 `flip_queue` 行里带 index/
  outputs）；我们的 `[fg] flipq probe` 可以删掉。

---

## 4. 里程碑（含验收与回退）

### M0 适配层就位（1–2 天）— **已落地**（Linux 验证完毕；Windows 编译待真机）
- [x] 新建 `src/fg/mfg_compat_win.cpp` + `include/mgpu/fg/mfg_compat.h`：实现 §3-D1 的符号。
      **核实修正（M0 实施时逐符号 grep + 逐头文件核对）**：真正需要我们**定义**的只有 **5 个**：
      `xess_mod::WriteLog`、`xess_mod::Self`、`optiscaler_host::MenuBackBuffers`、
      `latency_probe::XefgOutput`、`xvk::SetOutputFrame/ClearOutputFrame`。
      而 `single_overlay::native::PinInterface/Unwrap`、`single_overlay::dx12::DeviceIdentity`、
      `adapter_vendor_kmt::Query`、`diagnostic_paths::Executable/FileName/LogDirectory`
      在上游是**头文件里的 inline 实现**（无外部链接符号）→ 不需要、也**不可能**由我们实现。
      副作用：pacediag 的落盘目录改不了（它自己挑 exe 目录，不可写则 %TEMP%），
      **M4 取 CSV 必须按这个事实找文件，不能假设它读 `MGPU_LOG_DIR`**。
      同理 `xess_mod::kGeneratedCapacity` 来自 `xess_policy.h` 的 `constexpr`，无需实现。
- [x] `CMakeLists.txt`：新增库 `mfg_pacing`（`third_party/MFG-Unlocker-main/source/native/xess/sdk_pacing.cpp`
      原样 + `mfg_compat_win.cpp`），include 路径指到上游 `source/native`（含 `xess/`、`port/`、
      `vulkan/`、上游自带的 `third_party/minhook`），链接 `mgpu_minhook`（其 `MinHook.h` 与上游只差注释，
      `MH_STATUS`/`MH_HOOK_ENTRY` 布局逐字一致）。
      **`CXX_STANDARD 20`**：上游 `xess_mod.h` 用 `std::span`，MSVC 在 C++17 下是硬错误。
      上游树不入库 → `MGPU_MFG_NATIVE_ROOT` 自动探测（`mgpu_xessmfg/third_party/…` 或仓根 `../third_party/…`），
      找不到只 WARNING 并回落自研 flip queue，不阻塞构建。
- [x] `mgpu_consumer` / `mgpu_consumer_v3` / `mgpu_vrr_host` 链接 `mfg_pacing`；
      另加**不部署**的 `mgpu_mfg_pacing_check`（取上游 20 个公开入口 + 5 个 shim + 适配层门面的地址）
      —— 静态库里"没人引用就不拉对象"会让符号解析变得无法验证，这个目标是 M0 的唯一硬证据。
- **验收**：Linux 纯核测试 **49/49 ✅**；Windows 编译通过 + `mgpu_mfg_pacing_check` 跑出
  `[m0] mfg_pacing link check: N symbols resolved` ⏳（本机 Linux 无 MSVC，需在真机跑一次）。
  记录见 `docs/findings/ROUTE_A_UPSTREAM.md`。
- **风险**：上游头文件对 `Windows.h` 宏/`MinHook` 版本的假设 → 编译期暴露，1 天内可收敛。

### M1 desc 路线 + 8 buffers（1 天）— **代码已落地**（待真机验收）
- [x] `vrr_host` 增加 `MGPU_HOST_CHAIN=desc|handover`（**默认 desc**）；desc 时
      `MGPU_HOST_BUFFERS` 默认 8、上限放到 **16**；handover 保持 2..8 / 默认 3（原行为）。
- [x] desc 时**完全不建链**：`CreateSwapChainForHwnd` 那段跳过，改由
      `XessFgInitDesc{hwnd, factory, swapchain_desc=&scd, fullscreen_desc=nullptr,
      application_swapchain=nullptr}` 让 XeFG 走 `xefgSwapChainD3D12InitFromSwapChainDesc`
      （后端的 desc 分支本来就在，走 `creationNodeMask=visibleNodeMask=0` 那条已跑通的参数）。
- [x] 后端补了一道**明确报错**：宿主给了 desc 但 `InitFromSwapChainDesc` 导出不存在（旧 libxess_fg）
      → 直接说清原因并让用 `MGPU_HOST_CHAIN=handover`，不再退化成 `result=-4` 谜团。
- [x] **容量以 native 链的实际值为准**：proxy 拿到后立刻 `GetDesc1` 回读 `BufferCount` 并覆盖
      `h.bufs`（`[host] chain desc bufs=N (capacity=N-1)`），RTV 堆 / flip queue capacity /
      抖动缓冲时钟全部跟着它 —— 否则"请求 8 但库给了 3"会静默错算容量。
- [x] **修掉一个会直接踩内存的硬限制**：`HostCtx` 里 `backbuf[4]` / `state[4]` 是写死的 4，
      8 buffers 会越界写 → 改成 `kMaxChainBuffers=16`（DXGI 上限），清理循环同步改。
- [x] 模板/runbook 同步：`96c` 改成 `MGPU_HOST_CHAIN=desc` + `MGPU_HOST_BUFFERS=8`
      （并把"只能 4"的旧注释和回退方法写清）；`96`/`96b` 仍钉 3 buffers，让它们相对 M1 前
      只变一个变量（=路线）；`99_check_flipq` 新增 chain/buffers 与 `DEVICE_REMOVED` 摘要。
- **验收（真机，必须先跑）**：`[host] chain route=desc bufs=8`、`[host] chain desc bufs=8 (capacity=7)`；
  **不再出现 0x887A0005**；三态正常走到 RUN（k=3/4）；`96/96b` 两组输出 fps 与 dup/gap **不劣化**；
  `96c` + `99_check_flipq` 的 `refuse` 应能从 `small_chain` 变成 0。
- **回退**：`MGPU_HOST_CHAIN=handover`（+ `MGPU_HOST_BUFFERS<=4`）= 今天的路径。

### M2 native hook + owner（2–3 天）— **代码已落地**（待真机验收）
- [x] 新门面 `include/mgpu/fg/mfg_pacing_host.h` + `src/fg/mfg_pacing_host_win.cpp`：
      上游 `sdk_pacing` 的**唯一调用点**（Install / Register / Reset / Unregister / SetFlipQueue /
      SetPacingDiagnostics / SetLatencyPacing / OutputPresents / VsyncRefreshNs）。
      编译期开关 `MGPU_HAVE_MFG_PACING`；没有上游树时整个门面编译成空操作 → 行为回到 M1，调用点不变。
      **这一层让 fakerFG 之类不该有上游树的目标也不必 include 上游头。**
- [x] 后端暴露 owner 身份：`XessFgBackend::xefg_handle()`（= `xefgSwapChainD3D12CreateContext`
      的返回值，本来就存着）+ `pacing_generation()` / `upstream_pacing_live()`；
      `Impl` 里补 `dev`（非持有）与 `generation`。
- [x] 后端新增 `enable_pacing_upstream(flip_queue, diagnostics)`：
      `Install(libxess_fg)` → `SetFlipQueue/SetDiagnostics/SetLatencyPacing(0=auto)` → `Register(handle,gen,device)`。
      顺序按上游注释（hook 先装、开关先设、再注册 owner）。
- [x] **生命周期**：`shutdown()` 里 `Unregister(handle, gen)` 排在 `destroy` **之前**
      （顺序：`enable(0)` → `Unregister` → 自研 `release` → 放代理链 → `destroy`）。
- [x] **k 变化的世代语义**：`set_interp()` 成功且上游已在管时 `generation++` 并 `Reset(handle, gen)`；
      init 阶段那次 `set_interp`（还没 Register）不会空转。1X **不** Unregister（上游 `RestoreIdleLatency`
      会在 16 个非批 Present 后自己降压）。
- [x] **不许双门控**：后端 `present()` 的 waitable 门控在 `upstream_live` 时**关掉**
      （上游 flip queue 自己在 presentation queue 上排 gate）；自研 meter/flip-queue 整块在
      `upstream_pacing` 为真时跳过。
- [x] env 语义合并：`MGPU_FLIP_QUEUE=1` **= 上游**（M2 默认主线）；`MGPU_XEFG_PACING=self` = 自研回退；
      `observe|takeover|1|2` 仍是自研路径（`96`/`96b` 的历史语义不变，它们根本不设 `MGPU_FLIP_QUEUE`）；
      上游 install/register 失败**自动**退回自研 takeover。`MGPU_PACING_DIAG=1` → 上游 pacediag。
- [x] 遥测：上游接管时每秒打 `[host] upstream pacing: out=.. (+../s) vsync=..ms gen=..`
      （`OutputPresents` 与实测刷新，M4 直接拿 `vsync` 替换名义 120）。
- [x] P29 的 present thunk 补丁**未删除**，但默认不再启用（只有 `self` 路径会走），
      `xefg_pacing_win.cpp` 保留为回退实现。
- **验收（真机）**：`[mfg] Install(...) -> 1`、`[mfg] Register(...) -> 1`、
      `[mfg] flip_queue_config enabled=true`；`[mfg] flip_queue` 行 `outputs=3/4`、`index` 递增；
      `refuse(=small_chain)=0`、`watchdog=0`；输出 fps 贴 116；`96c` 走上游、`96c + MGPU_XEFG_PACING=self` 走自研。
- **回退**：`MGPU_XEFG_PACING=self`（自研 flip queue，= M1 前行为）。

### M3 低延迟 pacing（1–2 天）— **代码已落地**（待真机验收）
- [x] `SleepBeforeInput(false)` 接到**我们的帧循环 sleep 点**：单 allocator 的 producer/GPU
      fence 等待之后、本帧提交之前（`vrr_host_win.cpp` 主循环顶部）。`proven=false` 是上游
      明确支持的"宿主自有回退点"（不是游戏自己的 XeLL/Reflex sleep）。
- [x] `BeginGamePresent(handle)` / `EndGamePresent()` 包住**真帧**的 `h.fg.present(...)`
      （`handle` = 我们 `CreateContext` 的那个）。上游据此拿到"游戏线程在这个 Present 里
      等了多久"（wall−CPU）作为 flip queue 的 hold 证据与低延迟基准。
- [x] `SetLatencyPacing(auto=0)`；`MGPU_LATENCY_PACING=0|1|2` 可覆盖（0 auto / 1 强制开 / 2 关）。
- [x] 遥测：每秒一行 `[host] latency pacing: mode=.. frame=.. take=.. missed=.. backoff=..
      ineffective=.. held=..ms slack=..ms slept=..ms age=..ms`（后端门面把上游
      `LatencyPacingSnapshot` 逐字段映射过来，上层不认识上游类型）。
- [x] 只在 `upstream_pacing` 为真时启用 —— 自研/meter 路径完全不受影响（没有上游接管时
      这些调用都是空操作）。
- **验收（真机）**：`[mfg] flip_queue_latency` 出现 `base→capacity` 的抬/降；1X/菜单不抬；
      `[host] latency pacing` 的 `take` 递增而 `slept` 量级合理（不是 0 也不是几十 ms）；
      dup/gap 不变差。
- **回退**：`MGPU_LATENCY_PACING=2`（只关低延迟，保留 flip queue）。

### M4 显示统计 + VRR 联动（1 天）— **代码已落地**（待真机验收）
- [x] `SetPacingDiagnostics(on)`：`MGPU_PACING_DIAG=1` → 上游 per-output trace + CSV + pacediag 段。
      **⚠ 与本文原写的更正**：上游 `diagnostic_paths.h` 是头文件 inline，落盘目录**改不了**，
      文件在 **exe 目录**（不可写则 `%TEMP%`），不是 `MGPU_LOG_DIR`。取文件要按这个事实找。
- [x] 遥测：上游接管后每秒一条 `[host] upstream pacing: out=.. vsync=..ms gen=..`
      （`OutputPresents()` = 上游 native Present 计数，`VsyncRefreshNs()` = 实测刷新）。
- [x] **cap 用实测刷新**：`[host] pacing diag: vsync=..ms nominal=..ms drift=%+.2f%%`
      每秒报一次「名义 120 与实际节拍差多少」（这正是 120→116 启动漂移的量化）。
      真正替换 cap 用 **opt-in** `MGPU_CAP_FROM_VSYNC=1`（默认关），且只在 RUN 之前
      （`k_auto && fg_k<=1`）校准一次并重建 `ConsumerControl`，日志
      `[host] cap: nominal=120.0Hz -> measured=116.3Hz (...)`。
      **默认关的理由**：cap 决定 producer 的限帧与 VRR 带边界，没有真机数据前不敢默认改。
- **验收（真机）**：`MGPU_PACING_DIAG=1` 产出的 CSV 里 displayed gap p99/p50 < 1.15；
      `pacing diag` 的 drift 幅度先记录一轮，再决定是否把 `MGPU_CAP_FROM_VSYNC` 设成默认 1。

### M5 收尾（1 天）— **已完成**
- [x] 自研 `flip_queue_win.cpp` / `flip_buffer_clock.h` / `MeterPace`（`xefg_pacing_win.cpp`）
      文件头标记 **回退专用（fallback only）**，并写清三条触发条件
      （`MGPU_XEFG_PACING=self` / 上游失败自动退回 / 构建无上游树）。
- [x] 模板：`96c` 已改成走上游（`MGPU_FLIP_QUEUE=1` 即上游）；新增 **`96d`** = 自研回退对照
      （同一套 env，只把 `MGPU_XEFG_PACING=self` 打开），便于 A/B。
- [x] 文档：本文 + `docs/findings/ROUTE_A_UPSTREAM.md`（M0–M5 全记录）+
      `NOTICE`（上游 `sdk_pacing.cpp` 原样编入的 MIT 归属与获取方式）。


---

## 5. 与三态 / 传输的接口细节（别改坏的地方）

| 我们的点 | 现状 | 接上游之后 |
|---|---|---|
`fsm.cpp` / `consumer_control` 决定 k | 1X→MEASURE→RUN，k∈{2,3,4} | **不变**；k 变化时调 `sdk_pacing::Reset(handle, ++generation)` |
`producer_limiter`（cap 116 + `df_lim_k`） | 限输入速率 | **不变**（上游只摊批内，不改速率） |
`h.fg.set_interp(k-1)` | 设插帧数 | 不变；generation++ |
1X（FG 关） | 直通 Present | owner 保留；上游 `RestoreIdleLatency` 会在 16 个非批 Present 后降压；`SetLatencyPacing` 保持 auto |
重连 / 分辨率变化 | 重建后端 | `Unregister` → `shutdown` → 重建 → `Install`（或 `RecheckCapacity`） |
`h.swap`（proxy） | `GetFrameStatistics` 喂我们的锚 | 保留（上游自己也有 dispoll，不冲突） |
真帧 Present | `h.fg.present(sync)` → `proxy->Present` | 用 `BeginGamePresent/EndGamePresent` 包住（M3），让上游拿到 hold 证据 |
我们的 sleep 点 | producer fence 等待 | `SleepBeforeInput(false)`（host 自有回退点，上游明确支持 `proven=false`） |

**绝不做**：让上游决定 k、让上游改输入速率、在我们的 thunk 上再挂第二套 pacing（双门控）。

---

## 6. 追上游更新的固定流程（"只追一个 mfg-unlocker"）

1. `rsync -a third_party/MFG-Unlocker-main/ ...`（替换整包，**不改上游源码**）。
2. 只看我们**用到的文件集合**是否变化：
   `source/native/xess/{sdk_pacing.cpp,sdk_pacing.h,sdk_pacing_meter.h,cadence_stats.h,pacing_trace.h,pacing_diag.h,xess_policy.h}`、
   `source/native/{latency_pacing.h,adapter_vendor_kmt.h,overlay_native.h,overlay_device_identity.h,optiscaler_host.h,latency_probe.h,diagnostic_paths.h}`。
   新增/改名的文件 → 更新 CMake 与 shim。
3. `cmake --build`（Windows）+ Linux 纯核 `ctest` → 必须 49/49。
4. 真机：`03e` → `96c`（上游）60s → `99_check_flipq.bat` 看 6 指标（下方）。
5. 记录 `docs/findings/ROUTE_A_UPSTREAM.md`：版本、变更文件、指标、结论；不通过则回滚 `third_party` 到上一版。

**6 指标**：输出 fps≈116 · `flip_queue_config enabled=true` · `small_chain/watchdog=0` ·
displayed gap p99/p50<1.15 · 1X/菜单不抬延迟 · 0 崩溃/0 掉设备。

---

## 7. 风险登记

| 风险 | 可能性 | 缓解 |
|---|---|---|
desc 路线在我们双卡+HDR 下不稳（旧坑：带 ALLOW_TEARING 被拒） | 中 | `MGPU_HOST_CHAIN=desc|handover`；tearing flag 默认关；M1 单独验证 |
8 buffers 仍掉设备（今天 4 上限） | 中 | 叠 `NativeBuffersScope`；再不行 6→4 逐级降并记录；`small_chain` 会整批拒绝而不是崩 |
native Present hook 与 `fakerFG` 的 dxgi hook 冲突 | 低 | 两者目标不同（libxess_fg vs dxgi）；MinHook 已在仓内 |
上游 MinHook 版本/初始化冲突 | 低 | 用他们 `MH_Initialize` 的 `MH_ERROR_ALREADY_INITIALIZED` 容忍（他们已处理） |
`Live()` 校验要求 handle→chain→presenter 全链 | 中 | 我们是 desc 路线，链由 XeFG 建，布局与他们 profiled 一致；M2 首跑看 `queue_layout/pacing_provider_identity` |
延迟 pacing 找不到 sleep 点 | 低 | `SleepBeforeInput(false)` 是官方支持的回退点；先 auto=on，指标不好就关 |
`3 态` 与上游 `generation` 语义不同步 | 中 | 所有 k 变更/重连都 `Reset`；1X 不 Unregister；加断言日志 `[mfg] reset gen=N` |

---

## 8. 下一个对话开场（可直接粘贴）

> 继续**路线 A**（把宿主改到与 MFG-Unlocker 同构，保留双卡）。按
> `docs/design/ROUTE_A_MFG_NATIVE_COMPAT_PLAN.md` 做 **M0（适配层）**：
> 新建 `src/fg/mfg_compat_win.cpp` 实现 9 个 shim 符号，新增 CMake 库 `mfg_pacing`
> 编译 `third_party/MFG-Unlocker-main/source/native/xess/sdk_pacing.cpp`（**不改上游源码**），
> 链接 `mgpu_minhook`，让 `mgpu_consumer(_v3)` 与 `mgpu_vrr_host` 都链上；要求 Windows 编译通过、
> Linux 纯核 `ctest` 仍 49/49。M0 通过后立刻做 M1（`MGPU_HOST_CHAIN=desc` + 8 buffers），
> 用 `96c`/`99_check_flipq` 验收，并把结果写进 `docs/findings/ROUTE_A_UPSTREAM.md`。

---

## 9. 与既有文档的关系

- 自研 flip queue 的分析与真机记录：`docs/findings/FLIP_QUEUE_MFG_UNLOCKER.md`（§7 的四条真机事实
  在 M1/M2 里正好被"上游原样"覆盖：desc 路线解决 buffers、native hook 解决站点/批首）。
- 路线 B 文档：`ROUTE_B_OPTISCALER_MFGUNLOCKER_PLAN.md` —— 已被本文取代，仅作为"外部托管"备选留存。
- 会话控制面与三态：`mgpu_xessmfg/docs/rewrite/33_ROLE_SESSION_CONTROL_PLANE.md`。

