# 23 真机测试目录（Track B harness）

> 目的：**单开一个测试目录**做 CP2077 的 Track B 验证，游戏目录只在“部署”那一步被改动，
> 一条还原脚本可回退。脚本由用户点击执行；`mgpu_xessmfg` 只负责生成目录与内容。

## 23.1 目录与生成方式

```text
E:\mgpu_trackb_test\
  src\                 源码副本（Windows 侧 cmake 构建；由生成脚本 rsync 同步）
  bin\                 产物：fakerFG.dll / xess_mfg_producer.dll / mgpu_consumer.exe
                       mgpu_cli.exe / mgpu_probe.exe / shaders\*.cso / libxess_fg.dll ...
  build\               Windows 构建目录（01_build 生成）
  backup\game\         游戏目录被替换文件的备份（首次部署时创建，带 SHA256）
  logs\                运行产物：fakerFG.log / xess_mfg_producer.log / *_metrics.jsonl
                       *_events.jsonl / build.log / deploy_log.txt
  00_README.txt        使用顺序 + 判据 + 回传清单
  01_build.bat         构建 + ctest + probe + 收集产物（全量日志写 logs\build.log）
  02_deploy.bat        备份 → 放别名/producer/shaders → 写 mgpu.ini/manifest（游戏运行中拒绝）
  03_run_game.bat      带环境变量启动游戏（MGPU_LOG_DIR 指到 logs\）
  04_run_consumer.bat  新窗口启 consumer（同样带环境变量）
  05_analyze.bat       analyze.py（consumer + producer 两份 JSONL）
  06_restore.bat       还原游戏目录（关闭游戏后执行）
  07_collect.bat       Compress-Archive 出 diag_*.zip（回传用）
```

生成/更新（在 WSL 里）：

```bash
bash scripts/testharness/gen_trackb_harness.sh            # 默认 /mnt/e/mgpu_trackb_test
# 模板在 scripts/testharness/templates/*.in（LF → CRLF 输出）
```

## 23.2 部署边界（为什么这样最安全）

| 位置 | 放什么 | 回退 |
|---|---|---|
| 游戏 `bin\x64` | `dxgi.dll` / `nvngx_dlssg.dll` / `fakerFG.dll` = 同一份我们的 `fakerFG.dll`；`xess_mfg_producer.dll`；`shaders\*.cso` | `06_restore.bat`（按 `backup\game` 恢复/删除） |
| 测试目录 | consumer、CLI、probe、xess 运行时、ini、日志、指标 | 直接删目录 |

- `fakerFG.dll` 只有**别名**进游戏目录（12.6 方案 A：注入/记录在游戏侧）。
- `xess_mfg_producer.dll` 必须与 `fakerFG.dll` **同目录**（loader 先找 module dir）。
- CSO：Steam/资源管理器启动拿不到 `MGPU_CSO_DIR`，所以放到 `bin\x64\shaders\`。
- 日志/JSONL：`MGPU_LOG_DIR`（03/04 已设）→ 全部落 `logs\`，不污染游戏目录。
- `mgpu.ini`：当前运行时**尚未读取**（键表已单一来源，接线在后续）；本版配置以 03/04 的
  环境变量为准，ini 只作留档/给后续版本。
- `backup\game\` 备份的是“**部署前那一刻**的游戏目录”，如果之前已装过旧 Track A，备份的是旧
  fakerFG；要恢复**原版**请用 Steam「验证文件完整性」。

## 23.3 运行顺序与判据

1. `01_build.bat` → 结尾 `[OK] build done`，`bin\` 里有 3 个产物 + `shaders\*.cso`。
2. `02_deploy.bat` → `[OK] deployed`，`backup\game\` 有备份、`manifest.txt` 有 hash。
3. `03_run_game.bat` → 游戏起来后**读档进游戏**，并在设置里打开 **DLSS Frame Generation**。
4. `04_run_consumer.bat` → 新窗口；先等 `[wait] producer xm v1 mapping`。
5. `05_analyze.bat` → 报告；关键判据见 18.9 / 12.5。
6. `07_collect.bat` → `diag_*.zip` 回传；需要时 `06_restore.bat` 还原。

**链路通了的最小证据**（`logs\`）：

- `fakerFG.log`：`producer api v6 loaded`、`producer: present queue captured`、`fg api: mode=4`
- `xess_mfg_producer.log`：`sync: ok pace.valid=1`、`slots: ok`、`xm: slots=16 head=… acc_p50≈tick`、`cap: work_p50=…`
- `mgpu_consumer_metrics.jsonl`：`tag_ok` 增长、`pair_exact>0`、`drop_oldest=0`、`out_hz≈C`

## 23.4 已知风险（第一次跑最可能卡的地方）

| 风险 | 症状 | 处置 |
|---|---|---|
| Windows 编链从未验证 | `01_build.bat` 失败 | 把 `logs\build.log` 回传；按报错修（本仓只在 Linux 校验过纯逻辑） |
| 无 dxc/fxc | `bin\shaders\*.cso` 缺失 → 颜色/HUDless/UI/marker 降级 | 装 Windows SDK 的 fxc 或 dxc 后重跑 01 |
| 别名未生效 | consumer 一直 `[wait] … mapping`；无 `fakerFG.log` | 确认 `dxgi.dll` 时间戳=新构建；Steam 启动参数/覆盖层干扰 |
| DLSS-G 没开 | producer 无发布、consumer 无 `pace` | 游戏设置里开 FG；确认菜单出现“帧生成” |
| 设备移除 | `[fault] device removed -> exit` | 记录场景回传；`06_restore.bat` 后复现一次 |
| marker 未开 | `pair_exact` 低 | `MGPU_MARKER=0` 是默认；配对先靠槽内 `frame_id/qpc`，颜色 marker 属 S3 标定 |

## 23.5 与 06 的 P8 对应

| P8 场景 | 本目录操作 | 判据 |
|---|---|---|
| S0 冒烟 | 01→02→03→04 | `slots>0`、`head` 增长、`pair exact>0`、不崩 |
| S1 数据面 | 同上 + 05 | `acq_ok≈cap`、`K_drop_oldest=0`、`content_ms p90<200` |
| S2 控制 | 同上 + 05 | `acc_p50≈tick`、`out_hz≈C`、`K_1x_*≈0` |
| S3 画质 | 同上（`MGPU_MARKER=1` 可试） | 无黑屏/白点/重影；HUD 清晰 |
| S4 长跑 | 30 min | 无设备移除/无内存增长；菜单进出不冻结 |
| S5 切换 | 06_restore → 重跑 02 | 还原后游戏可正常启动 |

## 23.6 已完成的构建/部署（2026-12-04，代理执行）

环境：VS2022 BuildTools 14.44 + CMake（VS 自带）+ Windows Kits 10.0.26100 的 `fxc`。

```text
01（等价 _build_once.bat）: configure + build + ctest  -> 100% tests passed, 34/34
产物: fakerFG.dll(48128) / xess_mfg_producer.dll(63488) / mgpu_consumer.exe(103936) / mgpu_cli / mgpu_probe
CSO : colour_convert / hudless_reconstruct / codec_encode / codec_decode / ui_synth / xm_marker（fxc 全部编出）
02（等价 _deploy_once.bat）: 备份旧文件 -> 放置别名 + producer + shaders -> mgpu.ini / manifest.txt
校验: 游戏目录 dxgi.dll = nvngx_dlssg.dll = fakerFG.dll = 我们的 48128（sha256 一致）
      PowerShell LoadLibrary：fakerFG OK；CreateDXGIFactory1 / NVSDK_NGX_D3D12_Init /
      EvaluateFeature / MgpuFgGetApi / slGetFeatureFunction 均可解析；producer 的 MgpuProducerGetApi OK
      mgpu_consumer.exe 启动 6 s 不崩，停在 "[wait] game window (Cyberpunk2077.exe)"
```

**构建期关键修正（必须保留）**：`fakerFG.dll` 的 NGX/SL 导出都在静态库里，链接器默认会丢弃
未被引用的成员 -> DLL 里没有 `NVSDK_NGX_*`，游戏看不到 DLSS-G。CMake 对 fakerFG 加了
`/WHOLEARCHIVE:mgpu_win_shim` 与 `/WHOLEARCHIVE:mgpu_win_ngxfront` 后，15 个 `NVSDK_NGX_*`
与 `sl*` 代理导出才出现。

**仍未做**：真机 S0–S5 本身（需要启动游戏 + 运行 consumer）。
### 23.6.1 首跑问题：游戏菜单没有 DLSS-FG（2026-12-04 已修）

现象：游戏能进，但设置里没有 Frame Generation。

诊断（对比备份中的旧 fakerFG 导出表，84 项 vs 我们 29 项）：
1. **缺 NGX 入口**：Streamline/DLSS-G 会查 `DLSSG_NVSDK_NGX_D3D12_*`、
   `NVSDK_NGX_D3D12_PopulateParameters_Impl`、`NVSDK_NGX_GetAPIVersion/GetGPUArchitecture/...`；
   缺失时插件直接放弃 -> 菜单不出现。
2. **架构伪装从未安装**：`MgpuSlArchInstall()` 在旧内核里由初始化调用，我们的 fakerFG
   没有调用点（非 RTX 上必定隐藏 FG 菜单）。
3. `fakerFG.log` 为空 = provider 从未被调用，与“没有导出”一致。

修复：
- 新增 `src/shim/ngx_exports_win.cpp`：`DLSSG_*` 三个别名、`PopulateParameters_Impl`/
  `PopulateDeviceParameters_Impl`（写 `DLSSG.MultiFrameCountMax=1`）、`GetAPIVersion` /
  `GetApplicationId` / `GetDriverVersionEx` / `GetGPUArchitecture` / `GetSnippetVersion` /
  `Set*Callback`，以及 `mgpu_shim_install_hooks_once()`（调用 `MgpuSlArchInstall`）。
- provider 的 `seed_caps` 补 `MultiFrameCountMax=1`（2x）；Init/Caps/CreateFeature 加可达性日志。
- `CreateDXGIFactory*` 与 provider Init 各调用一次安装（幂等）。
- 导出数 29 -> 54（含 15 个 `NVSDK_NGX_*` + 3 个 `DLSSG_*` + 代理）。
### 23.6.2 二次问题：菜单出现了但画面花（黑块/黑底彩点）

结论：**producer 在自己的拷贝队列上改写游戏资源（MV/depth 的 barrier+copy）造成跨队列竞争**，
不是 NGX/菜单问题。修复与开关：

| `MGPU_RECORD_COPY` | 行为 | 用途 |
|---|---|---|
| `0`（默认） | 只发元数据（`published=0`），**完全不碰游戏资源** | 验证画面与原生一致（隔离） |
| `1` | present-staged：我们队列拷贝（旧路径，可能花屏） | 仅回退对照 |
| `2` | **CMD_OPEN**：在游戏打开的 list 上记录拷贝，present 只 signal 槽 fence | 喂 consumer 的推荐路径 |

`03/04_run_*.bat` 里已显式 `set MGPU_RECORD_COPY=0`，方便逐档切换。
### 23.6.3 三次问题：黑屏、Win+Alt 后才有画面（已修）

根因：`src/runtime/dxgi_hook_win.cpp` 把 `CreateSwapChainForHwnd` 的 vtable 槽位写成 **14**，
实际是 **15**（14 是 `EnumAdapterByLuid`）。后果两条：
1. 真正的 `CreateSwapChainForHwnd` 没被接管 -> 从来没有 Present 钩子（producer 的 `present()` 从未执行）；
2. 把 `EnumAdapterByLuid` 改坏 -> 适配器枚举/呈现异常 -> **黑屏，Win+Alt 触发 DWM 重绘后才出图**。

修复：槽位改回 15（与旧内核一致）；包装成功时写 `dxgi: swapchain wrapped (Present hook active)`。
验证方式：`logs\fakerFG.log` 应出现该行；`MGPU_RECORD_COPY=0` 下画面应与原生一致，
并且 producer 日志出现 `present: copy mode 0 (metadata only, NO GPU work)`。
### 23.6.4 四次问题：仍然黑屏/崩溃 -> 改成“不换对象”的 vtable 直钩（已修）

按用户要求对齐 lock_frame / dynamic_frame 的形态：**不做 COM 包装**。

- `fg_swapchain_hooks.cpp`（旧内核）注释写得很清楚：OptiScaler 把 libxess 建的交换链交给标题，
  然后 detour **具体对象**的 vtable 槽（Release 2 / Present 8 / SetFullscreenState 10 /
  GetFullscreenState 11 / ResizeBuffers 13 / ResizeTarget 14 / GetFullscreenDesc 19 /
  Present1 22 / GetFrameLatencyWaitableObject 33 / ResizeBuffers1 39），
  “no proxy, no facade, no identity difference”。
- 我们的 `dxgi_hook_win.cpp` 改为同样思路：工厂槽 10/15 之后，**只 patch 真实交换链对象**
  的 slot 8（Present）与 22（Present1），detour 只做通知再转发；不再 `new ProxySwapChain`、
  不再 `Release` 原对象、不再改变标题拿到的对象身份。
- 这样黑屏/崩溃（包装对象的 vtable 槽位与实际 SDK 接口不一致）从根上去掉；
  `ProxySwapChain` 类保留但不再使用。
### 23.6.5 五次问题：黑屏的真正原因 —— 不该在游戏里开 DLSS-G（已按旧内核对齐）

对照 `dynamic_frame` 的出货形态（`proxy_nvngx.cpp` 注释 + 现场日志）：**Track A 从不开
游戏内 DLSS-G**（`FakeDlssgFeature=0`）—— 它从 **DLSS-SR（upscaler lane）的 Evaluate**
采 Color/Depth/MV，画面完全由标题自己呈现；XeFG 在消费卡上插帧。

我们之前的做法相反：把 FG 广告成“可用” -> 游戏把 FG 打开 -> 它会去呈现
`InterpolatedFrames`/`Output`，而我们从不写这些资源 -> **黑屏/黑底彩点**。
（`Win+Alt` 让 DWM 重绘最后一帧才“看起来恢复”。）

对齐后的行为（`MGPU_ADVERTISE_FG=0` 默认）：
- 不广告 DLSS-G：游戏里保持 **DLSS 超分开、FG 关**（Quality/Balanced/DLAA 都可以）；
- `ngx_front` 现在也路由 `NVSDK_NGX_D3D12_Init`（`host: NGX Init observed`），
  并把它当作加载 producer 的时机；
- 每次 **非我们 handle** 的 Evaluate（也就是 DLSS-SR）→ `mgpu_ngx_on_upscaler_eval` →
  provider 用同一套参数抽取发布记录（`provider: upscaler-lane record published`）；
- 我们自己的 FG handle 才走 host（只有 `MGPU_ADVERTISE_FG=1` 时才会创建）。

日志判据：`host: NGX Init observed` → `provider: upscaler-lane record published` →
producer 的 `producer api v6 loaded` / `slots: ok` / `present: copy mode 0`。
### 23.6.6 首亮推进：upscaler lane 已通（2026-12-04）

实测（`MGPU_RECORD_COPY=0`）：`producer api v6 loaded`、`provider: upscaler-lane record published`、
`xm: slots=16 head=4150 acc_p50≈11ms`、`cap: work_p50` 每秒更新 —— **记录链路已通，画面正常**。

接着做的两件事：
1. `MGPU_RECORD_COPY=2`（默认）：在**游戏自己的 list** 上记录 MV/depth 拷贝（跟随游戏提交顺序，
   不跨队列碰游戏资源）；
2. 消费端配对：没有颜色 marker 时，WGC 用**抓取时刻**当配对键（`frame_id=0` → 按时间最近，
   窗口 3×40ms），`pair()` 相应支持 time-only 模式。

下一步：`04_run_consumer.bat` -> 看 `pair_exact` 增长（S0）。
### 23.6.7 设计纠正（I11，B 方案）：游戏 FG 只作输入源，呈现保持 1X

用户指出：**游戏跑在 FG 上只是为了拿 FG 输入**，不执行具体 FG；颜色仍要由 WGC 取屏幕上的
**原始帧**。原文档没把这条写成不变量（只在 17 章间接提过），已补进 `02`（I11）、`12`（规则 6）。

实现（B 方案，用户选定）：
- FG 输出仍写**真实帧**（`OutputReal/OutputInterpolated <- DLSSG.Backbuffer`），保证两个背缓冲有效；
- `Present` 钩子按 `fg_latest_seq()` 去重：**同一输入帧的第二个 present 直接丢弃**（返回 S_OK，不转发、
  不通知 producer）→ 游戏窗口以 1X 真实帧呈现，WGC 抓到的是原始颜色；
- 插帧与呈现全部在消费卡完成。

日志判据：`dxgi: duplicate present dropped (1X presentation)` 出现一次；
producer 的 `head` 增长速度 ≈ 游戏输入帧率（不再是 2x）；consumer 的 WGC 帧不在成对重复。
### 23.6.8 Present 去重的安全阀（菜单卡死复盘）

首版去重是“同 seq 就丢”，结果**菜单/加载阶段没有新记录**（seq 不变）时把所有 Present 都丢了，
游戏等一个永远不来的呈现 -> 卡在开始界面。

修正后的规则（`should_drop_present`）：
- 只在 **同一 seq + 距上次放行 ≤ 8ms + 该 seq 还没丢过** 时丢 1 次；
- seq 变化 -> 正常放行并清状态；
- 菜单/加载（seq 不变但间隔变大）-> 一律放行，绝不饿死呈现；
- 环境开关 `MGPU_PRESENT_DEDUPE=0` 可整体关闭去重。
### 23.6.9 按旧内核接管交换链（A 方案，2026-12-04）

对齐 `dynamic_frame/faker_fg/proxy_dxgi.cpp:6-8` 的原理：
> “`CreateSwapChainForHwnd` … that is the only place XeFG can be made the presenter —
> XeFG creates its own chain (`InitFromSwapChainDesc`) and hands it to the game.”

实现（`src/runtime/dxgi_hook_win.cpp`，fakerFG 内）：
- slot 15 detour：主窗口 / 尺寸≥320×240 / flip 模型 / D3D12 队列 → 用 `XessFgBackend`
  建 XeFG 链（`init(Desc)`），`set_interp(1)` + **`set_enabled(false)`（1X，只呈现真实帧）**，
  把 `proxy_swapchain()` 作为 `*out` 返回给标题；同 hwnd 二次建链时**复用**同一条链
  （对应旧内核 `xefg_owned_chain`，避免切设置建新链导致黑窗口）；
- 初始化失败一次即**永久回退**到标题自己的链（日志 `dxgi: XeFG chain init failed`）；
- 依赖：游戏目录需有 `libxess_fg.dll / libxell.dll / libxess.dll`（02_deploy 会放，06_restore 会清）。

日志判据：`dxgi: own chain via XeFG (1X real frames)` / `dxgi: same window -> reuse XeFG chain`。
### 23.6.10 A 方案启动崩溃复盘：libxess 的嵌套建链（已加重入守卫）

现象：`MGPU_OWN_CHAIN=1` 时游戏启动即闪退，`fakerFG.log` 停在 `GetCapabilityParameters` 之后、
`dxgi: own chain via XeFG` 之前。

根因（旧内核注释已经写明）：`D3D12InitFromSwapChainDesc` 内部会**再调一次
`CreateSwapChainForHwnd`**（“nested `count=3` CreateSwapChainForHwnd inside
InitFromSwapChain”）。这次嵌套创建又进入我们的槽 15 detour -> 再次 `init` -> 递归 -> 栈溢出。
旧内核用 `g_took_over` 状态挡住；我们加 `thread_local t_in_xefg_init`：
- init 期间置位；detour 看到置位就**原样直通真 DXGI**；
- init 结束清位（失败则 `g_chain_failed=true` 永久回退）。

调试入口：`_test_own_chain.bat`（只把 `MGPU_OWN_CHAIN=1` 打开，其余同 03）。
判读：`dxgi: xefg init attempt …`（进入）→ `dxgi: own chain via XeFG (1X real frames)`（成功）
或 `dxgi: xefg init returned false`（库拒绝，未崩）。
### 23.6.11 A 方案已跑通（2026-12-04）

加重入守卫后：`dxgi: xefg init attempt … 3840x2160 fmt=24 effect=4 count=2 flags=0x840` →
`dxgi: own chain via XeFG (1X real frames)` → `producer api v6 loaded` →
`provider: fill …` → `xm: slots=16 head=709`，游戏进程存活。

因此：`03/04_run_*.bat` 的 `MGPU_OWN_CHAIN` 默认改为 **1**（A 方案）；
`MGPU_OWN_CHAIN=0` 保留为回退（标题自己的链 + 真实帧填充，2x 重复帧）。
### 23.6.12 不再压制渲染节奏（实测，2026-12-04）

| 配置 | 质量档帧率 | 渲染卡占用 | 结论 |
|---|---|---|---|
| `MGPU_UNCAPPED_PRESENT=1` | **82 fps** | **82–90%** | 去掉 vsync/库阻塞后，渲染卡按自身能力跑 |
| `MGPU_FG_MULTIFRAME=0` | 同上 | 同上 | 游戏不用该字段压节奏（或内部夹到 1）-> 保持默认 1 |

所以 `03/04_run_*.bat` 默认 `MGPU_UNCAPPED_PRESENT=1`：**输入速率上限只由 `RateLimiter` 决定**
（`tick = k·1e6/refresh`；k=2、120Hz -> 16.67ms -> 输入 60/s、输出 120/s），符合 I2/I6。
游戏侧任何“按 FG 目标反推”的节流不再参与（I3：k 只由 `w` 决定）。

注意：uncapped 下游戏窗口可能撕裂；最终画面由 consumer 的呈现窗口负责。
### 23.6.13 consumer 首次跑通（2026-12-04）：5 个运行期 bug 与判据

consumer 以前**从没真正跑起来过**（没有任何一轮产生 `logs\mgpu_consumer_metrics.jsonl`）。
本轮逐个修掉 5 个只有真机才暴露的问题，现在 `res=0`、`framesPresented=2`、`engage=1`：

| # | 现象 | 根因 | 修法 |
|---|---|---|---|
| 1 | `[cso] colour_convert.cso rejected by driver (hr=80070057)` → `colour bridge failed` → 退出 | 三个 compute 根签名**只声明了 SRV 范围**，shader 却写 `u0`（未绑定）-> `CreateComputePipelineState` E_INVALIDARG | `colour_convert` / `hudless_reconstruct` / `codec` 根签名补 UAV 范围（`OFFSET_APPEND`） |
| 2 | 同上（补 UAV 后仍失败） | 目标纹理是 **R10G10B10A2_UNORM**（float 类），shader 却用 `RWTexture2D<uint>` 写 -> 视图类别不匹配 | 三个 shader 改 `RWTexture2D<float4>` + 归一化写入（数值等价） |
| 3 | `pair_noslot == frames_in`（配对全 miss） | 没盖 marker 时，游戏左上角**纯色块**会让 16 个像素投票一致，被误判成合法 marker -> 走 frame_id 精确匹配必然失败 | `wgc_capture` 加可信度校验：`votes >= 15` **且** `marker_ms_diff <= 40ms`，否则按无 marker 走时间配对 |
| 4 | `[pres] res=-14 (INCORRECT_INPUT_RESOURCES)` 一直失败 | 输出/MV/Depth **尺寸不一致**（交换链 3840x2160，MV/Depth 是渲染分辨率 2560x1440） | 新增 `MGPU_OUT_FOLLOW_RENDER=1`（默认）：输出跟随生产者 `streams[0]` 的渲染尺寸；颜色桥按 WGC 原生尺寸建源、shader 归一化双线性缩放（4K→1440p） |
| 5 | `res=4 (FRAMES_ID_MISMATCH)`，`framesPresented=1`（不出插值帧） | `pid` 每拍都自增，但只有部分拍真的 Present -> presentId 跳号 | `pid` 只在真正 `Present` 时 +1；`have==false` 时不 Present（避免未打标 Present 触发 -14）；1X 时走 `CopyResource(sink->backbuffer)` 直通 |

跑通后的判据（一轮 22s 内的稳定读数）：

```
[size] output follows render 2560x1440 (game client 3072x1728)
[colour] src rebuilt 3840x2160 -> sink 2560x1440
[pres] frames=2 enabled=1 res=0 have=1        <- 每个输入帧送出 真实帧 + 1 插值帧
[ctrl] state=0 k=2 w=5.3~6.0ms tick=8333us    <- consumer 处于 RUN
xm: slots=16 head=... acc_p50=16.6~17.4ms acc_p90<=22.1ms tick=16667us engage=1   <- 游戏被限到 60fps
metrics: pair_exact == frames_in, tag_ok>0, xefg_result=0, xefg_frames_presented=2
```

已知未完成（不影响 S0 判据）：
- `cam_valid=0`：SL proxy 未被游戏加载，相机常量全是 0 -> 插值质量差（P2-8 待做）。
- `metrics.drops` 仍等于 `frames_in`：`ConsumerPipeline` 的 `ready_` 环在现行呈现路径里**没有被消费**
  （呈现直接读共享环），该计数目前无意义，待 P4 收口时改成真实丢帧数或删除。
### 23.6.17 本轮结束时的状态快照（2026-12-04，交接用）

**已经跑通（真机验证）**

| 项 | 证据 |
|---|---|
| consumer 能出图，不再黑屏 | `logs/consumer_window.png` 是夜之城街景，均值 ~101 |
| 输入速率被限到 60fps | 生产者 `acc_p50=16667 tick=16667 engage=1`（游戏窗口自身 60Hz） |
| 2x 帧生成 | `[pres] frames=2 enabled=1 res=0`，`xefg_result=0` |
| 配对 | `pair_exact == frames_in`（时间配对 100%） |
| 4K 输出 | `[win] overlay shown at 0,0 3840x2160`、`[out] colour space = RGB_FULL_G2084_NONE_P2020 (HDR10)` |
| MV/Depth 上采样 | `[upscale] 3840x2160 MV/Depth upscale ready (pso=cso)`，4K 下仍 `frames=2 res=0` |
| 菜单/加载不冻屏 | 1X 门控：不打 tag、不发 presentId，真实帧照常上屏（`140_frame.inc:1252-1305` 同形） |
| OSD | 独立分层窗口（`include/mgpu/fg/osd_panel_win.h`），400ms 刷新 |
| 窗口/输入 | `WS_POPUP + TOPMOST|NOACTIVATE|TOOLWINDOW|TRANSPARENT`、`WM_NCHITTEST→HTTRANSPARENT`、`keep_game_focus()`、`MGPU_RELAY_INPUT` 备用转发 |

**还没解决（按优先级）**

1. **输入**：真机仍反馈"操作无响应"。已加的诊断没被采集到——
   `[input] WARNING overlay received a left click`（说明穿透失败，此时应开 `MGPU_RELAY_INPUT=1`）
   `[input] foreground was our window (class=…)`（说明焦点被抢）。
   下一步：先看这两条日志落在哪一种，再决定走"relay"还是修样式/焦点。
2. **颜色**：已按 HDR10 + `k709to2020` + PQ 实现（`[colour] mode=1`），真机是否仍偏色未复验。
   若不是 HDR 桌面，`MGPU_COLOUR_MODE=2` 走线性→sRGB。
3. **`res=-12`（MISMATCH_INPUT_RESOURCES）**：出现在 `have=0` 的 1X 复用帧上（我们 Present
   但不打 tag）。功能上真实帧仍上屏，但最好按老代码把"1X 帧不 Present"或"保持 tag 集合一致"收敛掉。
4. **marker 在 FP16 下失效**：WGC 改 FP16 后 `marker_from_rgba` 仍按 8 位读，配对退化为纯时间配对
   （`pair_exact` 只有 ~33% 命中）。要恢复精确配对需按 FP16 重新解 marker。
5. **`cam_valid=0`**：SL proxy 未被游戏加载 -> 相机常量全 0 -> 插值质量（重影/错位）未达标。
6. `metrics.drops` / `out_hz` 仍是假指标。

**诊断开关清单**（都默认关闭）

| 开关 | 作用 |
|---|---|
| `MGPU_D3D_DEBUG=1` | D3D12 调试层 + InfoQueue，`ensure()` 失败点直接 dump 违规信息 |
| `MGPU_DIAG_INIT_ONLY=1` | 不启动游戏，只跑初始化自检（颜色桥/上采样/DPI/适配器）后退出 |
| `MGPU_OUT_FOLLOW_RENDER=1` | 输出=渲染尺寸（不上采样，调试用）；默认 0 = 输出=面板 4K |
| `MGPU_COLOUR_MODE=0/1/2` | 直通 / 线性→PQ(HDR10) / 线性→sRGB(SDR)；默认按输出色彩空间自动选 |
| `MGPU_TAG_HUDLESS=0` | 不打 hudless（老内核 Upscaler lane 形态） |
| `MGPU_RELAY_INPUT=1` | 叠加窗口自己收鼠标并转发给游戏（穿透失效时用；mousemove 8ms 节流） |
| `MGPU_OVERLAY_LAYERED=1` | 叠加窗口加 WS_EX_LAYERED（A/B；**与 VRR 互斥**） |
| `MGPU_OVERLAY_HIDDEN=1` | 叠加窗口只留交换链/Present、不上屏（隔离“叠加层是否害了翻转”） |
| `MGPU_OSD_CORNER=bottom` | OSD 改到游戏客户区左下角（默认左上角 + 8dp） |
| `MGPU_SINK_PROBE=1` | colour.sink 回读均值（诊断用，会把设备打挂，仅限单次） |
| `MGPU_NO_COLOUR` / `_USE` / `_COPY` | 三档绕开颜色桥，用于二分 |
| `MGPU_EMPTY_FRAME` / `MGPU_NO_PRESENT` | 只 Present / 完全不 Present |

辅助脚本（`E:\mgpu_trackb_test\`）：`_build_once.bat`（构建+ctest）、`_deploy_once.bat`、
`_run_consumer_long.ps1`（40s 后台跑，日志 `logs/c_out.log`）、`_shot2.ps1`（DPI 感知截屏 +
均值）、`_thumb.ps1`（缩略图）、`_diaginit.ps1`（初始化自检）、`_whynot.ps1`（WER 崩溃查询）。

### 23.6.15 consumer 的黑屏/崩溃根因（2026-12-04，逐层二分结果）


**根因（一行代码）**：`ColourBridge::write_srv()` 里 SRV 格式硬编码成
`DXGI_FORMAT_R8G8B8A8_UNORM`，而 WGC 纹理是 `B8G8R8A8_UNORM`。
D3D12 里给 B8G8R8A8 资源建 R8G8B8A8 的 SRV 属于非法调用 -> 设备被
`DXGI_ERROR_INVALID_CALL (0x887A0001)` **移除**，之后每个调用都返回
`DEVICE_REMOVED (0x887A0005)`。表现就是：**颜色永远进不了 sink（黑屏）+ 后续一切崩溃**。
调试层原话：

```
CreateShaderResourceView: The Format (0x1c, R8G8B8A8_UNORM) is invalid when creating a
View; it is not a fully qualified format within the same family as the Format of the
Resource (0x57, B8G8R8A8_UNORM).
```

修法：`sv.Format = src_fmt;`（源格式跟着 WGC 帧走）。

> 教训：**遇到 DEVICE_REMOVED 立刻开 `MGPU_D3D_DEBUG=1`**（本仓已内置：调试层 +
> InfoQueue + 在 `ensure()` 失败点直接 dump）。这次的根因靠它一句话就定位了，
> 之前靠二分猜了十几轮。

### 23.6.16 consumer 首次出图（2026-12-04）——S0 判据全绿

修掉 §23.6.15 的 SRV 格式 bug 之后，真机首次拿到**正常游戏画面**（截图
`logs/consumer_window.png`，2560x1440，均值 ~101.6，画面为夜之城街景），同时：

```
[size] colour source 3840x2160 (client 3072x1728 @ dpi=120 scale=1.25)
[colour] pso=cso ; sink 2560x1440 R10G10B10A2 ; src 3840x2160 fmt=87
[tag] pid=... fails=0
[pres] frames=2 enabled=1 res=0
xm: acc_p50=16667 acc_p90=17334 tick=16667 engage=1      <- 生产者网格锁定（输入 60fps）
metrics: pair_exact=575/575  tag_fail=0  xefg_result=0  k=2
```

即 S0 的判据全部满足：`pair_exact` 100%、`tag_fail=0`、`xefg_result=0`、
`framesPresented=2`（真实帧+插值帧）、`engage=1` 且 `acc_p50≈tick`。

出图后仍待处理（不影响"能出图"这个结论）：
1. `cam_valid=0`：SL proxy 未被游戏加载，相机常量为 0 -> 插值质量会明显不对（重影/错位）。
2. 输出尺寸 = 渲染尺寸（2560x1440），要铺满 4K 面板需要 MV/Depth 上采样（尚未实现）。
3. `metrics.drops` / `out_hz` 仍是假指标（`ConsumerPipeline::ready_` 未被消费）。
4. 复现方式：`03_run_game.bat`（进场景、FG 开）-> `04_run_consumer.bat`；
   诊断开关 `MGPU_D3D_DEBUG=1`（调试层+InfoQueue）、`MGPU_DIAG_INIT_ONLY=1`
   （不启动游戏、只做初始化自检）默认都关闭。


1. **一次建好，不要销毁重建**：老消费者是启动时按 WGC 的**物理**尺寸一次建好共享纹理，
   之后从不重建。我们也改成用 `GetDpiForWindow(游戏窗口)/96` 把客户区换算成物理像素
   （本机 3072x1728 @125% -> 3840x2160）后一次建好。
2. **同步只有一向**：`D3D11 Acquire(0) -> CopyResource -> Release(0) -> `ctx11->Signal`
   -> `queue->Wait`。老代码没有回向 fence，我们也不再做。
3. **SRV 不要建在共享资源上**：老消费者是 `CopyResource(g_hist, g_shared12)` 后只采样
   本地副本；我们同样在 `convert()` 里先把共享纹理拷到 `res_local`，SRV 建在 `res_local`。
4. 备份实验（都做过、都排除）：反向共享（D3D12 建 / D3D11 `OpenSharedResource1`）返回
   `E_INVALIDARG`；`NTHANDLE` 必须与 `SHARED` 或 `KEYEDMUTEX` 组合，单独用会 `E_INVALIDARG`；
   node mask 0/0 与 1/1、`IDXGISwapChain` 与 `IDXGISwapChain4`、keyed mutex 拿不拿，
   都不改变上面那条根因。


按"最小化二分"得到的**可复现结论**（每一步都单独跑过，`MGPU_*` 开关可复现）：

| 实验 | 配置 | 结果 |
|---|---|---|
| G | `MGPU_NO_COLOUR=1` + `MGPU_EMPTY_FRAME=1`（不建颜色桥、只 Present） | **正常**，`[pres] frames=1 res=-4`，设备存活 |
| H | 建颜色桥但**不使用**（`MGPU_NO_COLOUR_USE=1`） | **正常**，设备存活 |
| J | 跳过 D3D11 侧的 `CopyResource`（`MGPU_NO_COLOUR_COPY=1`） | **正常**，设备存活 |
| I | 只做 D3D11 `CopyResource`（不 convert） | **DEVICE_REMOVED** |
| L | D3D12 **不** `OpenSharedHandle` 这把共享纹理，仍做 D3D11 拷贝 | **正常** |

→ 结论（L vs I）：**"D3D12 打开 D3D11 创建的共享纹理" + "D3D11 再往里面 CopyResource"
在本机 AMD 6750 驱动上会把 GPU 打挂**（Present 返回 `0x887A0005 DEVICE_REMOVED`）。
把 D3D12 侧的 open 去掉、或把 D3D11 侧拷贝去掉，两者各自都正常。

注意：这正是**老消费者 `060_frame_io.inc` 用的那条路径**（D3D11 建 `NTHANDLE|KEYEDMUTEX`
共享纹理 → `CreateSharedHandle` → D3D12 `OpenSharedHandle` → 只有 D3D11 侧 Acquire/Release）。
也就是说这条"被广泛验证"的路径在**本机这块 AMD 卡上并不成立**（老消费者很可能实际是跑在
NVIDIA 上）。keyed mutex 拿不拿、`MGPU_NO_COLOUR_MUTEX`、node mask 0/0 还是 1/1、
`IDXGISwapChain` 还是 `IDXGISwapChain4` 都试过，都不改变上面这条结论。

第二层（与上面独立）：颜色桥被绕开后（G/H/J），**XeFG 的 Present 仍然出问题**：

- `MGPU_ADAPTER=1`（整体跑在 3080 Ti）+ 打 hudless → **崩在 libxess_fg 内部**
  （`0xc0000005` at `libxess_fg+0x2197e4`）
- `MGPU_ADAPTER=1` + 不打 hudless → `0x887A0005 DEVICE_REMOVED`

所以即使颜色路径修好，XeFG 的喂帧/呈现形态（tag 组合、hudless/UI 模式、rect）
仍与老消费者不一致，需要按 `140_frame.inc:2098-2148` 与 `100_convert_warp.inc`
逐行对齐（或直接把老消费者的这一整段搬过来），不能继续凭猜。

已按老消费者对齐但仍未通过的部分（留档）：
- 顺序：`TagFrameConstants` → `SetPresentId` → `BACKBUFFER(哨兵 list 1, pResource=nullptr)` → `Present`
- `uiMode`：仅当存在 UI/patch 流时 AUTO，否则 NONE
- init 后先 `SetEnabled(0)`，首个 publication 后再 `SetEnabled(1)`
- MV/Depth/Hudless 都用 `UNTIL_NEXT_PRESENT` + `incomingState=COMMON` + 本帧命令列表


代理用文本工具改过 `03/04_run_*.bat` 之后，用户双击直接报：

```
'锛?set' 不是内部或外部命令
'屼竴娆?Present锛圛11锛夛紱0' 不是内部或外部命令
```

两个独立原因，必须同时满足：

1. **行尾必须是 CRLF**。写回时若变成 LF-only，cmd 会把多行合成一行解析（`rem` 失效、中文碎片被当成命令）。
   `gen_trackb_harness.sh` 已经用 `awk '{printf "%s\r\n", $0}'` 统一转换。
2. **批处理里不能有中文**，连 `rem` 注释和 `echo` 都不行。`chcp 65001` 只改控制台**输出**码页，
   解析器仍按 ANSI 码页读字节；某些 UTF-8 中文字节序列会被当成命令分隔符。
   实测同一文件里 `echo 1) 进入…` 正常、`echo 2) 设置里打开 DLSS Frame Generation（DLSS-G），…` 报错，
   加 UTF-8 BOM 反而让第 1 行 `@echo off` 失效。**结论：.bat 全部英文，中文只放 `00_README.txt` / `docs/`。**

修改脚本后的自检（不需要真跑游戏，避免误启动）：

```bash
# 1) 结构自检：行尾 + 中文
python3 - <<'PY'
import io,re
for p in ['E:/mgpu_trackb_test/03_run_game.bat','E:/mgpu_trackb_test/04_run_consumer.bat']:
    d=io.open(p,'rb').read()
    print(p,'CRLF',d.count(b'\r\n'),'bareLF',d.count(b'\n')-d.count(b'\r\n'),
          'chinese',len(re.findall('[\u4e00-\u9fff]',d.decode('utf-8'))))
PY
# 2) 解析自检：把 pause/start 换成 echo 再跑一遍，确认没有 "不是内部或外部命令"
```

### 23.6.18 本轮重写修复（2026-12）：叠加/OSD/输入穿透 + 三态机


针对“23.6.17 还没解决 #1 输入无响应”和“三态机行为不一致”两条：

1. **块 24 新增**（文档 `24_OVERLAY_INPUT.md` + `include/mgpu/shell/overlay_input.h`）：
   - 叠加窗口样式改成**单一策略**：passthrough / relay / layered / hidden；
   - 周期维护（400 ms）：ex-style 自愈（`TRANSPARENT` 丢了会重写）、z 序（overlay 紧贴
     OSD 之下，消除 2.5 Hz 闪烁）、跟随游戏客户区、焦点只从“我们的前台”回送、
     `IsWindow(game)==false` 即退出；
   - relay：mousemove 8 ms 节流；**只有滚轮 lParam 是屏幕坐标**（修掉对
     `WM_XBUTTON*` 多做 `ClientToScreen` 的位置错误）；双击/X 键也走同一张表；
   - OSD：锚点回到旧仓的“游戏客户区左上角 + 8dp”（`MGPU_OSD_CORNER=bottom` 可切），
     文本/位置/DPI 不变就**不重画**（避免 DWM 重组打断翻转）；
   - 新开关：`MGPU_OVERLAY_LAYERED`（A/B，与 VRR 互斥）、`MGPU_OVERLAY_HIDDEN`。
2. **三态机修复**（`core/fsm.h` + `src/fsm.cpp`）：
   - 门控 1X 内忽略 `size_event`；启动非门控 OneX 的首拍尺寸事件仍立即 MEASURE；
   - MEASURE 内再次尺寸变化 -> `measure_since` 重锚 + `enter_measure`（清环）；
   - `quiet/measure` 用显式 active 位（不再用 `==0` 哨兵，now=0 也能正确去抖）；
   - 时钟回退不再因无符号下溢被误判为“到期/超时”；
   - 稳定判据用真中位（排序后中位），不是 `(lo+hi)/2`。
3. **测试**：`ctest` 38 套全绿（新增 `mgpu_overlay_input_tests` 72 断言 +
   `mgpu_cli overlay*` 3 条冒烟；`test_core` 增加 `test_fsm_regressions`）。
   真机仍未复跑：下一轮按 23.3 跑 S0/S4，判据新增
   `logs` 里 `[input]` 无 WARNING、OSD 不闪、Alt+Tab 后焦点回游戏、游戏退出 consumer 退出。



### 23.6.48 “一直 1X / out 对不上”：consumer 连到了上一进程遗留的 stale mapping

输入日志：`_prev_logs_run29/`
```
[xm] ...（没有 opened 行）
[self] head=32 不变、pid=2、acq_ok=0      ← 消费者读到的 frames_published 永远 32
[ctrl] state=2 k=2 w≈24ms tick=16667us    ← 一直 1X
producer: head=4448 且 +40/s、tick=8333 engage=0（因为消费者发的是 1X）
RTSS≈80，OSD out 也不一致
```

**根因**：`XmConsumer::init()` 在没有读到 anchor（producer 还没建好槽）时
**回退到了旧名字 `Local\mgpu_xessmfg_v1`**。这个 mapping 可能是上一进程残留的
（head 冻结在 32）。init 一次“成功”后就不再等 anchor，`poll_reinit` 也因
`anchor_==nullptr` 永远不触发 → 消费者读到的是死数据 → 没有 publication →
`no_pub_1x` 一直成立 → 永远 1X。

修复：
- `init()` 必须读到 anchor（magic + data_name）才继续，**不再回退 kName**；
  没有就返回 false，让等待循环重试；
- `poll_reinit()` 在 anchor 缺失时也会重新尝试打开 anchor；
- 打开数据映射时打印 `[xm] opened data '<name>' gen=<n> slots=… head=…`；
  `[self]` 增加 `gen=`，便于一眼看出是不是 stale；
- 切档位重建后 anchor generation 变化 → `[xm] anchor generation a -> b` 并重连。

**部署**：ctest 39/39；`mgpu_consumer.exe f6cd0e1e…`（fakerFG/producer 未变，
游戏可以不用重启，直接重跑 08）。

重跑预期：
- 启动即见 `[xm] opened data '..._gN' gen=… head=…`，随后 `head` 随 40/s 增长；
- `[ctrl] state=0 k=3`，`[pres] frames=3`，`[self] gen` 不再变；
- `out`（真实 flip）与 RTSS 一致；若 1X 段真实 flip 仍是 present 的 2 倍，
  那是 1X present 路径/交换链问题，按 §25.6 继续单独查。


### 23.6.93 按用户要求：链路全部改用“不处理的真实值”

run55 数据（脚本 10）：

```
k=2 fg=1: ps_med=50 (max 60)  q=17.0  D=16.7(63/65)   out≈100
k=3 fg=1: ps_med=40           q=25.0  D=25.0           out=120
[perf] present=3.9~5.1ms  loop=8.0~10.0ms  pmax 偶发 203ms
[rate] acq=ps，pub=52~62  → 每秒少取 8~10 个 publication
```

D 的 clamp 已生效（不再有 19.2/33.3），但 60x2 仍差 ~10 批。
按用户要求，**去掉一切估计/夹紧**，全链路只用真实值：

1. `D`（frameRenderTime）= **相邻两次 publication 的真实 QPC 间隔**
   （按 `frame_key-1` 找到上一条 publication 的 `qpc_us`，µs 精度）；
   consumer 的 arrival 分支与 `BatchScheduler` 都不再 clamp/平滑；
2. 呈现仍由 arrival 驱动（来帧即 Present），不引入任何合成网格；
3. `gate/D` 里不再有 EMA、span、±5%/±15% 这些统计层。

**部署**：`mgpu_consumer.exe ef61e458…`（producer 未变，不必重启游戏）。

预期与代价：

- 输出会**严格跟随游戏真实帧间隔**：游戏 60.00fps 时就是 120，游戏抖就是抖；
- 加载/流式造成的 100~200ms 间隔会原样传给 XeFG（可能出现一次长伸展），
  这是“真实值”的必然代价，`[stall]` 行会记录它们；
- 若想 A/B 回“估计值”，用 `MGPU_D_MODE=ema`（仍保留开关）。

### 23.6.92 run54：present 3.3ms（双 sink 生效）；60x2 仍 ~48 批 —— D 的负反馈

分段统计（脚本 10，60x2 → 40x3 → 60x2）：

```
k=3 fg=1: ps_med=40  q=25.2  D=25.0        ← 满 120
k=2 fg=1: ps_med=48  q=18.8  D=19.2（28/54 窗口）
1X  menu : ps_med=32~37      q=27.5        （菜单期 WGC 本身降频）
[perf]   present=3.3~3.6ms（之前 6ms）  loop=7.0~7.9ms
```

**双 sink + 提前 convert 生效了**：`present` 6ms → 3.3ms，`loop` 11.6 → 7.4ms。
剩下的 60x2 缺口是 **D 的负反馈**：

```
ps≈48 < 60  →  “已 Present 的 publication 间隔” ≈ 20ms
            →  D 被夹到 19.2 → XeFG 把 2 帧铺 19.2ms
            →  输出更低 →  间隔更大 …（锁在 48~53 批）
```

D 的语义是“这一批 k 帧在面板上占多久”，它应由**面板**决定（`k/C_max`），
不该由“我们自己的呈现间隔”反推。

修复：

- `BatchScheduler` 与 arrival 分支统一：`D = min_gap = k/C_max`（±5%），
  不再用 publication 间隔反推；输入真慢时由 FSM 降 k 处理。

**部署**：`mgpu_consumer.exe cfd7c11a…`（producer 未变，不必重启游戏）。

预期：

```
k=2: D=16.7 恒定，ps→58~60，out≈118~120
k=3: 保持 40 / 120
present 维持 ~3.3ms
```

### 23.6.91 run53：60x2 只有 ~95、菜单掉到 29~43 —— acquire 跳帧 + arrived 被误清

日志（脚本 10，60x2 → 40x3 → 60x2）：

```
k=2: ps_med=47 (max 53)  q=18.4  D 多为 19.2（上限）
k=3: ps_med=40 (max 46)  q=25.0  D=25.0            ← 40x3 满 120
[perf] present=5.0~6.2ms  loop=9.7~11.6ms  pslow=98
1X 菜单: ps=29~43  starve=374~404  it=435  cap=42~59
```

两个问题：

1. **k=2 的 D 常顶到 19.2 上限**：`acquire_any` 之前改成“优先 fence 已完成的最新帧”，
   producer 领先 16 槽时经常拿不到最新（fence 未完成）→ 跳过 publication，
   下一次拿到的两帧间隔就是 19~20ms，被夹到 19.2 → 输出 ~95。
   现在 Present 前的 `waitready` 只有 0.3~0.5ms，**已无“等最新”的必要**：
   回退成“恒取最新”，不再跳帧（预期 D 回到 16.7）。
2. **1X 菜单掉到 29~43**：`colour_arrived` 在每轮末尾被无条件清掉，
   而 1X 的 `frame_ready` 正是它 → 没 Present 的那一轮把到达事件丢了。
   现在只在 `present_now` 时才清 `colour_new/colour_arrived`。

（另外确认：`present≈6ms` 与 colour convert 无关——双 sink/提前 convert 已生效但没降它，
说明那 6ms 是**后缓冲 4K 颜色拷贝 + XeFG 自身 workload**。）

**部署**：`mgpu_consumer.exe 7fc45144…`（producer 未变，不必重启游戏）。

重跑预期：

```
k=2: D=16.7（偶发 19.2）、ps≈58~60、out≈118~120
k=3: 保持 40 / 120
菜单 1X: ps 回升到 ~WGC 帧率（40~60），不再 starve 400+
```

### 23.6.90 重做双 sink + 提前 convert（正确语义）

上次失败的根因是“提前 convert 消费了 `colour_new`，而 1X 的 `frame_ready` 正是它”。
这次把语义拆成三个独立标志：

| 标志 | 含义 | 谁用 |
|---|---|---|
| `colour_dirty` | 有新的 WGC 颜色**尚未 convert** | 提前 convert / Present 前补 convert；convert 后清 |
| `colour_arrived` | 自上次 Present 以来有新的 WGC 颜色 | **1X 的 `frame_ready`**；Present 后清 |
| `colour_new` | 同上（保留给旧逻辑/诊断） | 不参与决策 |

流程：

```
WGC 帧到：dirty=true, arrived=true, new=true
  ↓
提前 convert（独立 list，双 sink 交替写入）→ dirty=false
  ↓
Present 前：若 dirty 仍为真（等待期间又来新颜色）→ 再 convert 一次
  ↓
Present → 后缓冲拷贝(sink) + tag
  ↓
arrived=false / new=false（dirty 已是 false）
```

双 sink 默认启用（`MGPU_DUAL_COLOUR_OFF=1` 回退单 sink）；
提前 convert 默认启用（`MGPU_EARLY_CONVERT=0` 回退）。

**部署**：`mgpu_consumer.exe 9d119e49…`（producer 未变，不必重启游戏）。

预期：

```
[perf] present 从 ~4ms → 1.5~2ms；loop 8.3ms → ~5.5ms
[rate] ps 52~56 → 58~60（60x2）/ 38~40（40x3）
out ≈ 118~120；菜单/1X 不再卡死（arrived 独立驱动）
```

### 23.6.89 run52：60x2 仍 ~95 的原因 —— arrival 分支的 D 上限用了 C_min

日志（单次会话 60x2 → 40x3 → 60x2）：

```
k 切换正常：[shift] k=3 / k=2
[rate] ps=47~55  q=17~18.4  present=4.5~5.9ms  werr=4~6(max 21~24)
       D 有约 20~25% 的窗口是 33.3（其余 16.7）
       out = ps×2 ≈ 94~110
```

根因：arrival 分支给 `frameRenderTime` 夹紧时用的是
`hi = k*1000 / 48`（C_min=48 → k=2 时 41.7ms），
于是被加载窗口污染的 33.3ms 间隔原样喂给 XeFG，2 帧铺 33ms → 该窗口输出 ~60~95。

修复：arrival 分支与 scheduler 同纪律 ——
`D = clamp(raw, 0.9×min_gap, 1.15×min_gap)`（k=2 → 15.0~19.2；k=3 → 22.5~28.8）。

**部署**：`mgpu_consumer.exe 1b470952…`（producer 未变，不必重启游戏）。

另外确认已生效的项：
`[sched] priority=time-critical mmcss=Games`、`[prep] input copy queue = ON`、
`present≈5ms`（准备队列 + upscale 双缓冲生效）。

重跑预期：

```
[rate] D 只出现 16.7 或 25.0（±15% 内），不再有 33.3
ps ≈ 60（60x2）/ ≈ 40（40x3）；out ≈ 120
werr 均值 <1ms（TIME_CRITICAL + MMCSS 生效后）
```

### 23.6.88 run51：回退到单 sink 后仍 90 —— D 被 ema 污染 + 调度抢占

日志（c_grid_out，60x2）：

```
D 出现 33.3（应为 16.7/19.2 上限）   gerr=16~18  werr=6.5~7.8(max 24~27)
ps=37~48  q=21~25  present=6.2~7.3ms  it=78~222  skip=31~185
[stall] 多数 pub+0（加载/流式），偶发 pub+4
```

两个原因：

1. **`D` 又被 ema 路径带偏**：raw 无效时回落到 `input_ema_ms`，而 ema 被加载窗口
   （几十 ms 的间隔）污染成 33ms，于是把 2 帧铺成 33ms。之前只对 raw 做了 ±15% 夹紧。
   → 现在 **ema 路径同样夹在 `0.9~1.15 × min_gap`**（真慢由 FSM 降 k 处理）。
2. **睡眠被系统抢占**：`werr` 均值 6.5~7.8ms、最大 24~27ms —— 这是偶发掉帧的直接来源。
   → 主线程提升为 `THREAD_PRIORITY_TIME_CRITICAL` + MMCSS `"Games"`（`[sched]` 行会打印）。
3. **每帧 `[pt]` 日志**（120 行/s + fflush）也在这轮被默认关闭：
   需要时用 `MGPU_PT=1` 打开。

**部署**：`mgpu_consumer.exe 15a7ba10…`（producer 未变，不必重启游戏）。

重跑（40x3 → 60x2）：

```
[sched] priority=time-critical mmcss=Games
[rate] D 只应出现 25.0 或 16.7（±15%）；werr 均值应 <1ms
[perf] present≈6ms 不变；ps 应回到 40 / 60
[stall] pub+0 居多 = 外部加载
```

### 23.6.87 回退：双 sink/提前 convert 造成 1X 冻结与 60x2 掉到 ~90

现象：修复黑屏后，启动先黑一下再恢复；60x2 只有 ~90；**开菜单后画面卡死**。

日志（c_grid_out）：

```
启动段：ps=11~49，it=447 但 acq=11（starve 半秒）
稳定段：ps=45~49  q=20~22  D=33.3  gerr=18~19  werr=6.5~9.1
菜单段：pub=0  ps=0  starve=502~520  colour cap=120（WGC 还在抓）
```

两个根因：

1. **提前 convert 消费了 `colour_new`**：
   菜单/1X 的 `frame_ready = colour_new`，被提前 convert 置 false 后
   调度器永远 starve → **不再 Present → 画面卡死**（日志里 `ps=0, starve=500+`）。
2. **提前 convert 让每帧 convert 两次**（WGC 到达一次、Present 前 `colour_new`
   又为真再一次），并且和准备队列抢 GPU → `present`/`gerr` 变大，60x2 掉回 ~90。

处理（`mgpu_consumer.exe e36dd2ca…`，producer 未变）：

- **默认单 sink**：`convert()` 恒写 `sinkA_`、表基址 0；
  双 sink 保留在 `MGPU_DUAL_COLOUR=1`（仅 A/B，未修 1X 语义前别开）；
- **提前 convert 默认关**：`MGPU_EARLY_CONVERT=1` 才开（同上，需先修 1X 语义）；
- 其余优化（准备队列、upscale 进准备队列+双缓冲、元数据补齐、arrival+1ms 轮询）保持不变。

回到刚才稳定 120 的形态（c38d58bc + 1ms 轮询 + `[stall]`）。

#### 若以后要重做双 sink，正确做法

- 新增独立标志 `colour_arrived`（drain 置 true），1X 用 `frame_ready = colour_arrived`；
- `colour_new` 只表示“convert 之后又来了新颜色”，Present 前用它决定是否再 convert；
- 每次 convert 后清 `colour_arrived` 而不是 `colour_new`。

### 23.6.86 修复：双 sink 导致黑屏（根描述符表被移走，SRV 读到 UAV）

症状：加 colour 双 sink 后启动即黑屏。

根因：`make_pipeline` 的根签名里，`SetComputeRootDescriptorTable(1, …)` 绑定的是
**一个包含 SRV+UAV 两段的表**（描述符 0=SRV，1=UAV）。
我为了选 sinkB 把表基址整体移到 `+inc*2`，于是 SRV(t0) 读到了 UAV 描述符 → 采样全 0 → 黑屏。

修复：给两张表各配一份 SRV：

```
heap: [0]=SRV_A  [1]=UAV_A(sinkA)
      [2]=SRV_B  [3]=UAV_B(sinkB)
表基址 = 0（A）或 +inc*2（B）—— SRV/UAV 都落在正确位置
```

- `write_srv()` 同时写 `[0]` 和 `[2]`；
- `convert()` 用 `table_off = 0/2`，`uav_desc = table_off+1`；
- ClearUAV 诊断路径同样用 `uav_desc`。

**部署**：`mgpu_consumer.exe 53a024c7…`。

验证/回退：

```
正常跑：画面应恢复；[perf] present 应 <3ms
若仍黑：MGPU_EARLY_CONVERT=0（convert 回 tag 列表，双 sink 仍在）再看
若还黑：MGPU_EARLY_CONVERT=0 + 单 sink（回退 a59f72fd 之前的构建）
```

### 23.6.85 集成旧版核心优化③：colour 双 sink + 提前 convert

- `ColourBridge` 现在有 `sinkA_`/`sinkB_` 两张输出，`convert()` 交替写入，
  `sink` 始终指向“刚写好的那张”（描述符 1/2 分别对应 A/B）；
- consumer 在 **WGC 帧一到**就用独立 list（`col_alloc/col_list`）提前 convert，
  主队列 Present 前只剩“后缓冲颜色拷贝 + tag”；
- 若 convert 之后又来了更新的颜色，Present 前会再 convert 一次（`colour_new`）；
- `MGPU_EARLY_CONVERT=0` 可回退（convert 回到 tag 列表里）。

这样 Present 前的 CPU/GPU 工作量降到：**一次 4K 颜色拷贝 + tag 调用**。

**部署**：`mgpu_consumer.exe a59f72fd…`（producer 未变，不必重启游戏）。

#### 重跑（40x3 → 60x2）

```
[rate] ps≈40 / ≈60   q≈25 / ≈16.7   werr 尖峰是否减少
[perf] present 期望 <3ms（之前 ~6ms）
[stall] …            ← 用来区分“输入停了”还是“我们晚了”
```

若 `present` 已 <3ms 而仍有卡顿，就只剩两类：
`[stall] pub+0`（游戏加载/流式）与 `werr` 尖峰（系统调度）。

### 23.6.84 run50：两种倍率都到 120 了；剩余为抖动/突发掉帧

```
60x2（c_grid_out）: dpc=55~61  q=15.1~16.7  ps=55~61  flip=111~118  exp=110~122
[perf] present=5.9~6.0ms  pslow=65~83  werr=1.5~3.7(max 12.9)  gerr=7~13
[pt]   p50=24.2  p95=35.9  p99=48.4  max=261.4  slow>40 = 125
```

- **输出速率已到 120**（`ps×k ≈ 110~122`），准备队列（`[prep] ON`）生效；
- 剩余问题：
  1. `present≈6ms`（pslow 65~83）——颜色路径（convert + 后缓冲拷贝）还在 Present 前；
  2. `werr` 偶发 12~13ms（睡眠被抢占，或 Present 之后才醒）；
  3. 偶发 100~260ms 的停顿（`max=261`）。

本轮两个改动（`e82eb464`，producer 未变）：

1. **arrival 模式改用 1ms 小步轮询**（不再等 8.33ms 网格）：
   来帧即 Present，减少网格量化带来的抖动；
2. 新增 **`[stall]` 归因行**：任何 `dt > 3×k·vblank` 时打印
   `[stall] dt=… pub+<publication 增量> werr=…`：
   - `pub+0~1` → **输入源真的停了**（加载/存档/流式），不是我们；
   - `pub+≥3` → 我们没取/没交，继续查 acquire/Present。

下一步（等这轮 stall 数据）：

- 若 `present≈6ms` 是主因 → 做 **colour 双 sink + 提前 convert**（把颜色也移出 Present 路径）；
- 若 `[stall] pub+0` 居多 → 就只是游戏加载/流式，属于外部停顿，不再优化链路。

### 23.6.83 集成旧版核心优化②：upscale 也进准备队列（双缓冲输出）

旧版 `--upsample` 与拷贝同一 list；我们照做，并把 upscale 输出做成**双缓冲**，
避免“准备下一帧时覆盖正在被 XeFG 读取的上采样结果”：

- `MvDepthUpscale upscale / upscale_alt`（两套 PSO/资源，`up_toggle` 交替）；
- `prep_inputs()` 里顺序：`copy_to_local(slot)` → 若尺寸不等则 `upscale.record(...)`
  （写入交替实例），同一个 compute 队列、同一次 Signal；
- Present 端用 `pend[0].up_idx` 选择 `upscale/upscale_alt` 的 `mv()/dep()` 去 tag，
  主队列不再录制 upscale；`cur_prep_val` 的 `queue->Wait` 已经保证它们就绪。

至此 Present 前主队列只剩：**colour convert + 后缓冲颜色拷贝 + tag 调用**。

**部署**：`mgpu_consumer.exe c38d58bc…`（producer 未变，不必重启游戏）。

已集成的旧版优化清单：

| # | 优化 | 版本 |
|---|---|---|
| 1 | 元数据补齐（mv_scale/jitter/projection/reset）+ extents 对齐检查 | b64cf2ae |
| 2 | 输入准备队列（MV/depth 拷贝离开 Present 队列，prefetch） | ab425c50 |
| 3 | upscale 进准备队列 + 双缓冲输出 | c38d58bc |
| 4 | 真实 publication 间隔作 D（0.9~1.15×min_gap） | 0d711357 |
| 5 | 默认 arrival（无网格/reuse 补帧） | 0d711357 |

尚未集成（可继续）：

- **colour sink 双缓冲**（convert 与上一帧 Present 重叠，约 1~2ms）；
- **MV/depth codec 直接解到目标尺寸**（旧版 `MvCodec=1`，进一步减拷贝量）；
- UI 模式自适应（NONE / BACKBUFFER_UITEXTURE 等）。

### 23.6.82 集成旧版核心优化①：输入准备队列（MV/depth 拷贝离开 Present 队列）

#### 旧版结构（`130_input_cache.inc:221-410`）

```
copy ring 槽 → copy_inputs_local() → Execute(copy queue) → Signal(copy_fence)
...
direct list（convert + tag）提交之后、Present 之前：input_copy_wait()  ← 只等 fence
```

“copy queue 与 colour convert 并行；Present 前只插一次 Wait”。

#### 我们现在的实现

- 新建**独立 compute 队列** `prep_q` + `prep_fence` + 4 槽 ring（allocator/list）；
- **publication 到达（预取）时**立即：`prep_q->Wait(producer fence)` →
  `ring.copy_to_local(slot)` → Execute → Signal；
- 主队列在 **ExecuteCommandLists 之后、Present 之前**：
  `queue->Wait(prep_fence, cur_prep_val)`（旧版 `input_copy_wait` 的等价位置）；
- tag 列表里不再包含 `copy_to_local`（`cur_prep_val != 0` 时跳过）；
- 启动打印 `[prep] input copy queue = ON (compute)`；
- `MGPU_INPUT_Q=0` 可回退到“拷贝留在主队列”的旧路径（A/B）。

`upscale.record` 仍在主列表（旧版在 upscale 模式下也会关掉 copy queue，
因为重建 pass 要读拷贝结果）；但跨卡拷贝这条最重的已经移走。

**部署**：`mgpu_consumer.exe ab425c50…`（producer 未变，不必重启游戏）。

#### 重跑（x3 / x2）

```
[prep] input copy queue = ON (compute)
[perf] present 是否从 13~15ms 掉到 3~6ms（若拷贝是主因）
[rate] ps 是否回到 40 / 60
```

#### 旧版还有、尚未集成的（按价值排序）

1. **colour sink 双缓冲**：让下一帧 convert 与上一帧 Present 重叠（约 1~2ms）；
2. **upscale 也进准备队列**：需要把 upscale 输出双缓冲（否则与在飞的 tag 冲突）；
3. MV/depth **codec 解码直接落到目标尺寸**（旧版 `MvCodec=1`，减少拷贝量）；
4. UI 模式（NONE/BACKBUFFER_UITEXTURE 等）按内容自适应选择。

### 23.6.81 补上“与 MV 一起传的元数据”，并强制 extents 对齐

旧版把 `mv_scale / jitter / near-far / vfov / view_to_clip / reset` 与 MV 同帧传输，
并在 tag 前强制“MV/depth/HUDless 与 backbuffer 同 extents、同格式”
（`140_frame.inc:1130-1195`，注释点名 “unaligned extent” 与
“XeFG requires equal extents; no centred sub-rect guess”）。

我们的问题：

- producer **确实**在 `XmFrameShared` 里写了这些字段（`xm_producer_win.cpp:710-724`），
  但 consumer 只在 `cam.valid` 时使用；而 CP2077 的 `cam_valid=0` 恒成立
  → `mv_scale=0、jitter=0、projection=0` 被送进 XeFG → **MV 解释错误 → 重影/错位**。

本轮改动：

1. `!cam.valid` 时从 `ring.frame_meta(slot)` **补齐**：
   `motionVectorScaleX/Y`、`jitterOffsetX/Y`、`resetHistory`；
   并用 `vfov/near/far` 现场构造 LH 投影矩阵（view 缺失时保持单位阵）。
2. tag 前新增 **extents 对齐检查**：`mv/depth`（含 upscale 后）必须 `== W×H`，
   否则不打这两个 tag 并打印一次 `[tagres] extent mismatch …`（宁可单帧退化，
   也不把错位输入喂给 XeFG）。

**部署**：`mgpu_consumer.exe b64cf2ae…`（producer 未变，不必重启游戏）。

#### 与旧版还没对齐的一项（下一步）

旧版把 MV/depth 的拷贝/decode 放在**独立 COPY 队列**并提前预取
（`130_input_cache.inc:221-410`，`input_copy_wait()` 紧贴 Present 之前），
我们目前把它们录在 Present 同一条队列上 —— 这就是 `21_probe_empty_frame`
从 13ms 掉到 0.8ms 的原因。下一步按旧版结构加“输入准备队列 + ring + fence”。

### 23.6.80 按 OptiScaler 形态收口：默认 arrival、移除 reuse、D 用真实 publication 间隔

用户要求“回到 consumer 只用真实值、去掉残余旧机制”，本轮改动：

1. **默认 `arrival`**：`MGPU_PACING` 默认就是 arrival（来帧即 Present）；
   `MGPU_PACING=grid` 才回到累计网格（仅留作 A/B）。
2. **删除 reuse-fill 的生效路径**：`reuse_fill_enabled` 常量置 false，
   `starve→reuse` 分支和 `else if (reuse_frame)` 分支都已移除。
   （`20_probe_reuse.bat` 现在等价于默认路径，可以不再跑。）
3. **D 只来自真实 publication 间隔**：
   `dt = qpc_us(本批) − qpc_us(上一张已 Present)`，夹紧在 `0.9~1.15×min_gap`
   （25 → 22.5~28.75；16.67 → 15~19.2），不再接受 acquire 间隔。
4. 预取仍保留 depth-1（`pend_cap=1`），只为“取到帧再 Present”，不参与节奏。

现在的链路等价于 OptiScaler 的形态：

```
publication 到达 → tag(MV/depth/colour) → SetPresentId → Present
frameRenderTime = 两张真实 publication 的间隔
no gate / no grid(默认) / no reuse / no 补帧
```

**部署**：`mgpu_consumer.exe 0d711357…`（producer 未变，不必重启游戏）。

#### 重跑

```
10_run_consumer_grid.bat   （虽然名字叫 grid，但它不再设置 MGPU_PACING，
                            所以跑的就是默认 arrival）
x3 场景 → 期望 D=25.0、q≈25、ps≈40、out≈120
x2 场景 → 期望 D=16.7、q≈16.7、ps≈60（若 present 仍 11ms 则 ~45~50）
```

判读：

- `D` 应只有 25.0（x3）/16.7（x2）两个值；出现 35/50 就说明“真实间隔”仍被跳帧污染；
- 若 `ps` 仍明显低于 40/60，则只剩 `present≈11ms` 这一条（XeFG 内部 workload），
  下一步用 DLAA（去掉 `[upscale]`）或降低插值分辨率来验证。

### 23.6.79 run49：D 已回 25，但 `present` 在 10~19ms 波动 → x3 只有 105~110

```
c_grid   : D top = 25.0(396) / 35.0(120)  q中位=27.2  ps=29~37  present=16.5ms  it=45
c_arrival: D top = 25.0(409) / 50.0(78)   q中位=27.4  ps=33~36  present=9.8ms
probe    : D top = 25.0(107) / 35.0(64)   q中位=28.1  ps=31~35  present=19.4ms
```

两个残留：

1. **D 仍有 35/50 的尖峰**：raw 夹紧原本是 `1.4×min_gap`（25→35）；
   一次跳帧/present 迟到就落到 35，XeFG 把 3 帧铺 35ms → 该窗口只有 ~85。
   已收紧到 `0.9~1.15×min_gap`（25→22.5~28.75）。
2. **`present = 10~19ms` 抖动**：XeFG 在 Present 里提交并等待它的 workload；
   4K + 上采样 + 拷贝的成本在不同窗口之间波动（run42 曾只有 1~3ms），
   `ps` 就被压到 29~37（应 40）。

**部署**：`mgpu_consumer.exe 7ed4fd56…`（producer 未变，不必重启游戏）。

#### 重跑（x3）

```
1) 10_run_consumer_grid.bat   → D 应全程 25.0，q≈25，ps≈37~40
2) 游戏切 DLAA 再跑 10        → 去掉 [upscale]，看 present 能否稳定 <6ms
```

如果 DLAA 后 `present` 仍 10ms+，那就不是 upscale，而是 4K 下
“convert + 两次 4K 拷贝 + 推理”的总成本；下一步只能让 producer 直接给 4K MV/depth，
或把消费端插值分辨率降一档（等价旧版 `--den 2`）。

### 23.6.78 run48：x3 掉到 105 的两个原因（都是“间隔/等待”被自己的节奏污染）

日志（x3，k=3）：

```
c_grid(10)   : waitready=17.2ms  loop=32ms  present=6.3ms  ps=30  q=30.5 D=35
probe(20)    : present=19.4ms    loop=28.6  ps=31~37      q=26   D=35
c_arrival(09): present=16.0ms    ps=29~35                 q=27   D=50
```

#### ① `D` 又变成“自己的消费周期”：raw 间隔取的是 acquire 间隔

预取用 `last_input_qpc_us`（上一次 acquire）做差 → 循环被 Present 拖慢后，
间隔就是 35ms/50ms，被夹到 `1.4×min_gap`，XeFG 把 3 帧铺成 35ms → 输出 ~85~90。

修复：D 改用 **publication 时间戳**：记录上一张已 Present 的 `frame_qpc_us`，
`dt = qu(本批) - last_presented_pub_us`（真实输入间隔）；acquire 间隔只做诊断。

#### ② `waitready=17ms`：抢到了“最新但 fence 未完成”的 publication

producer 允许领先（16 槽），`acquire_any` 取最新一帧时它的 GPU 拷贝还没做完，
`wait_ready` 就要等 17ms，把循环钉在 32ms。

修复：`acquire_any` 优先取 **fence 已完成的最新一帧**；
一帧都没就绪才退回最新（Present 前再等），这样既不吃旧帧也不空等。

**部署**：`mgpu_consumer.exe 3f251be4…`（producer 未变，不必重启游戏）。

#### 重跑预期

```
x3: D≈25.0  waitready≈0  ps≈40  q≈25.0   out≈120
x2: D≈16.7  ps≈45~50（仍受 present≈11ms 限制）
```

x2 的 100 仍然是 `present≈11ms` 那条线；下一步用 **DLAA（MV/depth 4K，去掉
[upscale] pass）**验证它能否降到 4~6ms。

### 23.6.77 run47：reuse 错位 = 跳过了颜色拷贝；x3 变慢 = fence 等待被提前

#### ① 20（reuse）错位的原因

```
[rate] ru=3~5  ps=47~49  present=12.7~14.4ms
```

reuse 分支把 **`colour.convert` 和后缓冲 `CopyTextureRegion` 也跳过了**，
但 `tag_backbuffer` 每一次用的是**当前 back buffer index**（新的那张）。
结果：MV/depth 是上一帧的（一致），颜色却是另一个 buffer 的旧内容 →
**颜色与 MV 不同帧 → 错位/重影**。

旧版 `run_frame(nullptr)` 的 reuse **仍然做完整颜色拷贝**，只复用 MV/depth/常量。

修复：reuse 只跳过 **`copy_to_local` / `upscale.record` / UI patch**，
`colour.convert + 后缓冲拷贝` 照做。

#### ② 10（x3）只能到 ~105 的原因

```
[perf] waitready=14.4~14.9ms  loop=28ms  present=4~6ms  ps=32~34  D=26~35
```

`waitready` 变成 14ms 是**我上一轮把跨卡 fence 等待提前到预取阶段**造成的：
预取拿的是“最新的 publication”，它的 fence 往往还没完成 →
每拍先在 prefetch 里等 14ms，循环被拉长到 28ms。

修复：`wait_ready` 回到 **Present 前**（那时候 fence 通常已完成，实测 0.02ms）。

**部署**：`mgpu_consumer.exe f12794bd…`（producer 未变，不必重启游戏）。

#### 重跑

```
1) 10_run_consumer_grid.bat   x2：看 ps/present 是否回到 45~50 / ~11ms（基线）
2) 20_probe_reuse.bat         x2：ru>0，画质应正常（不再错位），ps 略高于 10
3) 若 x2 仍 <110：游戏切 DLAA 再跑 10（去掉 [upscale] pass），看 present 是否掉到 4~6ms
```

### 23.6.76 run46 结论：slots=Little（4）导致重影，因为 producer 没有 credit；reuse 改回 opt-in

日志（本轮的 09/10）：

```
c_grid  : [self] slots=4   [rate] ps=44~47 ru=3~4 present=13.2ms gerr=19ms
c_arrival: [self] slots=4  [rate] ps=37~47 ru=0   present=11.0ms gerr=19~24ms
c_out(旧): [self] slots=16 [rate] ps=45~50        present=11.7ms
```

两个事实：

1. **slots=4 没有提高 ps，反而把 `present` 从 11.7ms 推到 13.2ms**；
2. **09（ru=0，无 reuse）也同样重影** → 共同变量是 `slots=4`，不是 reuse。

根因：旧版把 `slots` 降到 Little 值时，**producer 侧有 credit**——
消费者 ack 之前生产者不会复用该槽（`df credit` / `pace.in_flight_max`）。
我们的 producer 只是 `slot = seq % slots` 直接写：
slots=4 时，消费者还在 copy MV/depth 时槽已被覆盖 →
**MV 来自帧 N+2、颜色还是帧 N** → 重影/错位（`pair=100%` 也挡不住，因为配对看的是时间/标记）。

修复：

1. producer `slots` 默认回 **16**，Little 定律的值只打印为建议：
   `xm: slots=… (little-law recommends N; credit not implemented)`；
2. `reuse-fill` 改为 **opt-in**（`MGPU_REUSE_FILL=1` 才启用），
   以便在 slots=16 的干净条件下单独评估它；
3. 新脚本 `20_probe_reuse.bat`（slots=16 + reuse-only）。

**部署**：`mgpu_consumer.exe 580e7daf…` / `xess_mfg_producer.dll 7dd8a60e…`
（producer 变了，需重启游戏）。

结论：**要吃到 slots=Little 的收益，必须先实现 producer credit
（等待消费者 ack 再复用槽）**，否则就是拿画质换延迟，不可接受。
下一步建议先跑 10（确认重影消失）→ 20（reuse 单变量）。

### 23.6.75 落地旧版两条：reuse-fill（空拍补上一批）+ producer slots 按 Little 定律

#### ① consumer：空拍 reuse-fill

旧版 `160_main.inc:3345` 的结论（“fixed 模式空的时候重复上一批，输出恒等于 120.000”），
在下面两处落地：

- `starve && fg_active && pend_n==0 && have_last` → 本拍改为 **复用上一批 Present**：
  `sdec.present=true; reuse_frame=true;`，`slot=last_slot`，presentId 照常 +1；
- 复用那一拍**跳过全部重活**：`wait_ready`、`colour.convert`、后缓冲 `CopyTextureRegion`、
  `copy_to_local`、`upscale.record`、UI patch 都不做（资源沿用上一批的），
  只剩 `tag_res + tag_constants + set_present_id + Present`；
- 新指标：`[rate] … ru=<每秒 reuse 次数>`；`have_last` 在 1X/换档时清零。

输入帧不会因此丢失：迟到的帧在下一拍作为新帧 Present，只是那一拍多一对重复。

#### ② producer：slots 按 Little 定律

旧版 `CHANGELOG 0.1.122`：

```
slots = 1 + ceil(链路延迟 / (k×vblank))    k=2 → 4、k=3 → 3、k=4 → 3
```

实现：producer 读 `g_sync->pace.k`，`链路延迟=35ms`（WGC age + bridge + present 实测），
`slots = clamp(1+ceil(35/(k·8.333)), 2..8)`；`MGPU_XM_SLOTS` 仍可覆盖。
启动日志 `xm: slots=N`（不再是 16）。

**部署**：`mgpu_consumer.exe 1a94e778…` / `xess_mfg_producer.dll 3bace727…`
—— **producer 变了，本次必须重启游戏**。

#### 重跑判读

```
[rate] … ps≈60（x2）/≈40（x3）  ru=0~3/s  starve≈0  it≈60~120
[perf] present 是否从 11ms 下降（reuse 拍几乎不占 GPU）
[self] slots=4（x2）/ 3（x3）
```

- `ps` 到 60 且 `ru` 只有 1~3/s → 就是旧版的形态，输出应贴 120；
- 若 `ru` 很大（>10/s）→ 输入确实长期慢于网格（回到“卡/加载/分辨率”那条线）；
- 若 `ps` 上去了但 `present` 仍 11ms → 说明剩余成本在真实帧那半（upscale/拷贝），
  下一步再切 DLAA 或让 producer 给 4K MV/depth 去掉 upscale。

### 23.6.74 能不能“让窗口直接用 XeFG 的呈现”？

可以，而且**我们的窗口其实已经是用 XeFG 的 swapchain 在呈现**：
`[pres]` 前的建链走的是 desc 路线（XeFG 按 desc 在**我们的 HWND** 上自己建链），
`fg.proxy_swapchain()` 就是这条链。真正的差别不在“谁建链”，而在**DWM 是否只扫这一条链**：

- 屏幕上还有游戏窗口（被我们盖住但仍在合成）；
- OSD 是另一个**分层窗口**（layered 与 independent flip/MPO 互斥）；
- 只要 DWM 插入一次合成，Present 就会被拉长（本轮 `present≈11.6ms` 的主因之一）。

要让“窗口直接用 XeFG 呈现”（independent flip / MPO），三件事缺一不可：

1. **屏幕上只剩这一条 flip 链** → 新开关 `MGPU_CLOAK_GAME=1`：
   FG 生效时 `DwmSetWindowAttribute(game, DWMWA_CLOAK, TRUE)`，
   游戏窗口仍在渲染（producer 不受影响），但 DWM 不再合成它；
   FG 退出（1X/菜单）时自动解除。
2. **OSD 不要独立分层窗口** → 该脚本里同时 `MGPU_NO_OSD=1`
   （后续可改成画进 swapchain）。
3. **overlay 全屏无边框、非 layered、topmost**（当前默认已满足；脚本里显式关掉 layered）。

判定指标（本轮新增）：`[rate] … flip=<实测翻转/s> exp=<ps×frames>`：

- `flip ≈ exp` → DWM 按我们的批直接扫描（independent flip 生效）；
- `flip > exp` → 合成器在补帧/重复扫描；
- `flip < exp` → 有帧被合并。

**新增脚本**：`17_probe_cloak_game.bat`（`MGPU_CLOAK_GAME=1` + `MGPU_NO_OSD=1`），
日志 `logs\probe_cloak_out.log`，`16_probe_report.bat` 会自动纳入对比。

注意：cloak 可能让 WGC 抓到黑帧（画面变黑是预期），本轮只看 `present/it/acq/ps/flip`。
若 cloak 后 `present` 从 11.6ms 掉到 <3ms 且 `flip≈exp`，说明“DWM 合成”就是那 8~10ms 的来源；
下一步再把 OSD 画进 swapchain、并让游戏窗口常驻 cloak（或直接改成单窗口形态）。

### 23.6.73 参照 OptiScaler 的整条链路：正确的解是“不要自己拥有时钟”

读 `third_party/OptiScaler-master/OptiScaler`：

| 事实 | 位置 |
|---|---|
| FG 挂在**游戏自己的** `IDXGISwapChain::Present`，每输入帧只调一次 | `hooks/FG_Hooks.cpp:1255 hkFGPresent` |
| 顺序：`TagFrameConstants(frameId)` → `SetPresentId(frameId)` → 资源 tag → `Present(SyncInterval, Flags)` | 同上 / `framegen/xefg/XeFG_Dx12.cpp:918-960` |
| `frameId` = 输入帧序号（`willDispatchFrame`），不是自造的时间网格 | 同上 |
| `frameRenderTime` 三种来源：`Input`（默认，本帧真实间隔）/ `Opti`（两次 FG Present 的真实差）/ `Zero` | `Config.h:651`、`XeFG_Dx12.cpp:899-906`、`FG_Hooks.cpp:1358` |
| 从不创建第二个窗口/第二条交换链；XeFG 的 swapchain 直接替换游戏的 | `XeFG_Dx12.cpp:251-400` |
| 可选 XeLL latency reduction | `XeFG_Dx12.cpp:109-117` |

结论：**正确实现里根本没有“输出网格”**——游戏自己的 Present 就是时钟，
库拿真实输入间隔和真实 presentId 去铺 k 帧。我们一直在用定时器模拟这个时钟。

本轮据此做的两件事（剩余工作 = 真正的 prepare/present 拆分）：

1. **把跨卡 fence 等待提前到预取阶段**（不再占用 Present 前的关键路径）；
2. 新增每秒计数，用来定位“60 输入只交 45 次 Present”到底丢在哪：
   `[rate] it=<循环次数> acq=<acquire成功> ps=<Present次数> skip=<nosdec>/<nobb>/<colour>/<other>`

**部署**：`mgpu_consumer.exe cd7f4ddb…`（producer 已是 v2，无需再重启游戏）。

判读：

- `it≈120, acq≈60, ps≈45, skip.nosdec≈75` → 我们醒得太勤、gate 挡住了，
  arrival 模式应得 `ps≈60`；
- `it≈60, acq≈60, ps≈45, skip.colour/nobb>0` → 丢掉的是“颜色/后缓冲未就绪”；
- `it≈60, acq≈45` → acquire 本身少（fence/水位问题）。

### 23.6.72 大掉帧归因 + “去统计量、用真实值”改造

#### 掉帧归因（本轮日志）

把 `dt>50ms` 的事件按 gate 时间聚类：

```
gate≈21.9 / 31276ms : dt=194 / 250ms, loop_to_pres≈0.2   ← 醒来就晚了 200ms
gate≈34.9k~35.7k    : dt=150~250ms, D=41.7               ← 输入停顿（加载/存档）
gate≈37.8k~39k      : D=35, loop_to_pres=50~60ms         ← 输入降到 ~28fps（流式加载）
producer JSONL      : 27.2s 空档 ×1、5.4s 空档 ×1         ← 生产端确实停过
```

结论：**不是间隔算法导致的**，是游戏在存档/加载/流式时**输入源真的停了**；
我们的网格在停顿后还残留旧的 `grid_next`，所以恢复瞬间出现 150~250ms 的一拍。
（改进：停顿 >2×gap 时直接 `grid_next=0` 重建——下轮一起验证。）

#### “用真实值，不做统计量干预”（你的想法）——部分采纳，已落地三项

1. **协议加真实 QPC 微秒时间戳**（`XmFrameShared.qpc_us`，`kVersion=2`）
   - `frame_qpc_ms` 只有 1ms 分辨率（55fps 只有 18/19），而 `qpc_us` 是真实微秒；
   - D、输入间隔、端到端延迟全部优先用它，`qpc_ms` 只做兼容回退。
2. **D 默认用“本批真实输入间隔”**（已在上一轮做）——真实值，不再平滑。
3. **新增 arrival 呈现模式**：`MGPU_PACING=arrival`
   - 有新的真实 publication 就 Present，**不再合成 k·vblank 网格**；
   - `frameRenderTime` = 该批真实间隔（0.85×min_gap ~ k/48 夹紧）；
   - 让 XeFG 内部铺开 k 帧、VRR 吸收欠供——即“把真实值交给库和面板”。

默认仍是 `grid`（累计网格），方便 A/B。

**注意：producer 协议升到 v2，本次必须重启游戏**。
部署：`mgpu_consumer.exe 09bba1f9…` / `xess_mfg_producer.dll a969d4e1…`。

#### A/B 请这样跑

```
① 默认（grid）        → 看 dt/out 是否仍 16.7/120
② MGPU_PACING=arrival → 看 out、outj、体感（是否更顺）
③ 再各跑一次 x3(40fps) / x2(60fps)
```

判读：

- arrival 模式下 `dpc` 应等于真实输入率（60 或 40），`q` 跟随输入间隔；
  若 out≈120 且体感更好 → 就把 arrival 设默认（我们不再做任何“合成节奏”）；
- 若 arrival 出现 over-supply（输入 > panel/k）导致卡顿，则保留 grid，
  只在 gate 里加“真实停顿时重建网格”。

### 23.6.71 x2 仍 ~100：改成“累计网格”（旧版 slot = k·vblank）

本轮 x2 日志：

```
[pres] sync=0
[perf] present=5.4~6.5ms  heavy=6.5~8.0ms  waitready=0.5~2.1ms  pslow=77/120
[rate] dpc=49~56  q=16.7~17.3ms  gerr=12~17ms(max 42)  werr=2~4ms
[pt]   dt=11.3 / 17.6 / 22.9 / 30.5 / 35.8（无固定节拍）
```

原因：旧实现是“`gate = pr0 − work_est + gap`”，而 `pr0` 是**做完
tag/copy/convert（6~8ms）之后**的时刻；工作耗时一变（waitready 抖动），
网格就跟着变，`dt` 变成 11~36 的乱序。

修复：改为**累计网格**（旧版 `slot = k·vblank` 的等价形态）：

```
grid_next += gap;  grid_next = max(grid_next, pr0 + 0.1·gap)
gate = grid_next - gap   （喂给 scheduler 的锚点）
```

好处：工作耗时只吃掉本拍余量，不累加进周期；k 变化/离开 RUN 时网格重置。

另外从旧文档确认了一条背景（`CHANGELOG.md` §out_min）：

```
Quality  w≈18（cap≈55） → k=2：2×55=110，VRR 吸收 8%（out_min=0.85）
```

旧版在 **VRR 模式下默认接受 110 而不是 120**（out_min=0.85），
所以“x2 只有 100~110”在旧版里曾被当作可接受范围；我们要的是 120，
因此这轮按严格网格（out_min=1.0 等价）来要求。

**部署**：`mgpu_consumer.exe d9386eaa…`（producer 未变，不必重启游戏）。

重跑预期：

```
[rate] dpc≈60  q≈16.7  gerr 仍会显示工作耗时（但不再进网格）
[pt]   dt≈16.7（k=2）/25.0（k=3），不再 11/35 乱跳
out≈118~120
```

如果 `dt` 稳了但 `present` 仍 5~6ms，下一步查 `waitready≈2ms`（跨卡 fence）
与 XeFG 的 buffer 占用：那属于“提交被卡”，与网格无关。

### 23.6.70 run45：sync=1 反而更差；改为“真实间隔驱动 + 直接补偿”

日志（sync=1、latency 默认）：

```
[pres] sync=1 tearing_supported=1 buffers=4
[rate] dpc=48~55  q=17.2~18.3ms  D=16.7  werr=0.8~2.5  gerr=5~10(max 30+)
[perf] present=2.3~4.2ms  pslow=50~68/145
[pt]   dt=17.5 均值 19.4（x2），x3 段 29+，最低 88~90
```

结论：

1. **sync=1 在“一次 Present 交付 k 帧”的代理链上是负作用**：
   Present 阻塞 2~4ms、`gerr` 被抬到 5~10ms，out 上不去。
   旧版那条“VRR 用 sync=1”的注释针对**一 Present 一帧**的形态，不适用于我们。
   → 默认回到 `sync=0`（tearing），`MGPU_PRESENT_SYNC=1` 可显式 A/B。
2. **dt = min_gap + (gerr − work_est) + werr**，其中 `work_est` 原来用 EMA 且有
   0.4×D 上限，追不上 5~10ms 的 gerr → 每批多 2~3ms（x2 只有 ~100、偶发 88）。
   → 补偿量改为**直接取本次 gerr**（上限 0.8×D）。
3. **给 XeFG 喂真实间隔**（你的第 3 点）：D 现在优先用“本批 producer qpc 差”
   （真实输入间隔），只做 `0.85~1.4×min_gap` 的窄夹；`MGPU_D_MODE=ema` 可退回平滑值。

**部署**：`mgpu_consumer.exe 9d66e55c…`（producer 未变，不必重启游戏）。

重跑对照：

```
[pres] sync=0
[perf] D=16.7(x2)/25.0(x3)  present<1.5ms  pslow 明显下降
[rate] dpc≈60 / ≈40   q≈16.7 / 25.0
[pt]   dt 中位 = min_gap，p95 比之前小
```

### 23.6.69 run44 归因：三项里 (a)、(c) 有害，(b) 根本没生效

日志：

```
[pres] sync=0 tearing_supported=1 buffers=4        ← 我加的默认 sync=1 没生效
[swap] SetMaximumFrameLatency(1) hr=0x00000000     ← 生效了，且有害
[rate] dpc=34~36 q=26.8~27.5 D=25/29/31            ← D 被“消费速率”污染
[perf] present=2~11ms heavy=4~12ms pslow=29~73     ← Present 阻塞回来了
[pt]   x3 段 dt 26~47ms，out 88~105
```

逐项归因：

| 改动 | 是否生效 | 效果 |
|---|---|---|
| (a) `SetMaximumFrameLatency(1)` | **生效**（hr=0） | **有害**：一次 Present 交付 k 帧 + 在飞上限 1 → 队列无余量，Present 阻塞 8~11ms，x3 掉到 88~105 |
| (b) 默认 `sync=1` | **没生效**：模板里 `MGPU_UNCAPPED_PRESENT=1` 仍把它压成 0 | 未测到 |
| (c) 跨度估计 | 生效但**实现错**：样本取的是“我们 acquire 的帧” | **有害**：`(n-1)/span` 变成自己的消费速率 → D=29~31、自锁 |

修复（`47c4b256…`）：

1. `pres_sync` 默认恒为 **1**；只有显式 `MGPU_PRESENT_SYNC=0` 才改（不再受
   `MGPU_UNCAPPED_PRESENT` 影响）；
2. `SetMaximumFrameLatency` 改为**默认不设置**，`MGPU_MAX_LATENCY=N` 才显式开启（A/B 用）；
3. 跨度估计改为对 **producer 发布计数**采样：每 250ms 记录 (t, published)，
   `interval = Δt·1000/Δpublished`，彻底去掉“用自己的 acquire 节奏反馈”的路径。

预期：`[pres] sync=1`、`[swap] …(default, not forced)`、`D≈25.0(x3)/16.7(x2)`。

### 23.6.68 通读旧消费者后补齐的三处关键处理

从 `dynamic_frame/modules/{140_frame,040_cadence,020_state_overlay,030_devices_capture_fg}.inc`
逐段对照，旧版有三处我们没做、且与“帧数够但卡顿 / 2X 只有 100”直接相关：

1. **`SetMaximumFrameLatency(1)`**（旧版 `--latency` 默认 1）
   旧注释：Present 阻塞 31~47ms、把循环压到 ~24fps、造成巨大输入延迟，
   用“只排一个在飞帧”修掉。我们的 D3D12 默认 2~3 + 一次 Present 交付 k 帧
   → 队列贴满 → Present 阻塞 8ms。
   已加：`[swap] SetMaximumFrameLatency(1) hr=…`。

2. **VRR 下必须 `SyncInterval=1`**（旧版 v0.1.176 的结论）
   `sync=0` 允许一批 k 帧在同一个 vblank 内连提，合成器只显示 1 帧
   （旧版实测 sync_qpc 16.5ms/2 帧、mean_vb 2.00→2.37）——这就是“帧数够但持续卡顿”。
   已改：默认 `pres_sync=1`；`MGPU_PRESENT_SYNC=0` 才回 sync=0（需 ALLOW_TEARING）。

3. **输入速率用“跨度估计”而不是单间隔 EMA**
   （旧版 `game_rate_span_hz`）qpc_ms 只有 1ms 分辨率，55fps 只有 18/19 两种间隔，
   EMA 会被量化噪声带偏，把 2↔3 的控制推来推去。旧版用
   `(n-1)·1000/(t_last-t_first)` 摊到 16 个样本（±0.34%）。
   已加：`game_ts[16]` + `[rate]` 的 `input_interval_ms` 优先取跨度值。

另外旧版还有、我们暂未移植（下一步候选）：

- `xellSetSleepMode(lowLatency)` + `xefgSwapChainSetLatencyReduction`（需 XeLL，非 Intel 卡通常不可用）；
- 漏桶 gate：在拷贝前就丢“超出 panel/(k) 的多余输入”，并把丢弃如实计入
  `frameRenderTime` 的 accepted-to-accepted 间隔；
- `--fg-rt-mode ema|raw|median|quant` 多模式（我们目前只有 EMA）；
- `--slack-auto` 在超时吸收一个排队帧而不是丢弃。

### 23.6.67 补上旧实现的 WGC 细节：MinUpdateInterval / border / secondary / monitor

旧 `dynamic_frame/modules/030_devices_capture_fg.inc` 里已经明确处理过（原注释）：

```
IGraphicsCaptureSession5::MinUpdateInterval defaults to one compositor interval
(~16.6 ms), i.e. WGC hands over at most ~60 frames/s no matter how fast the game
presents - the "WGC has a 16 ms floor" ... Setting it to 0 removes the throttle
```

我们的新 `wgc_capture_win.cpp` 一直没设它 → 这就是 `cap=43` 而 `pub=70` 的直接原因之一
（合成器繁忙时投递会低于 60）。

已移植（`0ac86fa0…`）：

- `session.MinUpdateInterval(0ms)`，失败自动回退并**读回实际值**打印：
  `[wgc] MinUpdateInterval zero accepted (applied=0ms)`；
- `IsBorderRequired(false)`、`IncludeSecondaryWindows(false)`（减少捕获工作/避免多余内容）；
- 捕获对象可选：`MGPU_CAPTURE_MONITOR=1` → `CreateForMonitor`（显示什么抓什么，
  不受“窗口被 overlay 遮挡”影响），默认仍是 window；
  启动打印 `[wgc] capture item = window|monitor`。

验证顺序：

1. 直接跑：看 `[wgc] MinUpdateInterval zero accepted` 与
   `[rate] cap≈pub≈74`（若成立，1X 从 45~50 回到 74，RUN 的颜色/MV 错位也随之消失）；
2. 若 cap 仍低 → `MGPU_CAPTURE_MONITOR=1` 再跑一次（注意：monitor 捕获会抓到我们
   自己的 overlay，需要下一步给 overlay 加 `WDA_EXCLUDEFROMCAPTURE` 才能用于正式链路）；
3. 若两种都低 → 才是 WGC/转换本身限速，考虑 DXGI Desktop Duplication 或 producer 传颜色。

其他捕获方式的取舍（供决策）：

| 方式 | 优点 | 代价 |
|---|---|---|
| WGC window（现状 + MinUpdateInterval=0） | 最简单、窗口级、HDR 可选 | 被完全遮挡时可能降频 |
| WGC monitor | 不受遮挡影响 | 会抓到自身 overlay；出现重复帧 |
| DXGI Desktop Duplication | 延迟最低、可拿 dirty rect | 仅显示器、同适配器、HDR/格式处理复杂 |
| producer 传颜色 | 与 MV/depth 同源同帧，最优 | 需要改 producer/协议与槽布局 |

### 23.6.66 盲点确认：WGC 颜色率 ≠ 游戏 publication 率（1X 45~50 vs 74）

数据（run43）：

```
[rate] dpc=43~48  cap=43~45  pub≈70
```

- `cap`（WGC 每秒交付颜色帧）≈ 43~45，而 producer `pub` ≈ 70~72；
- **1X 的输出速率 = colour_new 速率**，所以上层 RTSS 只有 45~50，
  下层游戏自身仍是 74 —— 两者不是同一个计数源；
- RUN 下输出速率由 `gate=k/C_max` 决定（不受 cap 限制），但 cap 低会带来
  **颜色/MV 时间错位**：publication 前进了 N 帧，颜色还是更早的 WGC 帧，
  XeFG 用旧颜色+新 MV 插值 → 画面抖/糊（用户感知为卡顿），而 `dt` 却是稳的。

最可能的成因：我们的 **topmost 覆盖窗口把游戏窗口完全遮住**，
DWM 对“被完全遮挡的窗口”会做 occlusion culling，WGC 的 window capture
随之降频（甚至停更）。这也解释了为什么“透过 RTSS 能看到下层 74”。

验证（不用改代码，env 已支持）：

1. 正常跑：`[rate] cap≈43 pub≈70`（应复现 cap 明显低于 pub）；
2. `MGPU_OVERLAY_HIDDEN=1`（保留交换链但不上屏）→ 游戏窗口不再被遮挡，
   再看 `cap` 是否升到 ~74。若是，则成因确认。

若确认，三条路：

- **A（推荐）**：producer 直接把游戏 backbuffer 颜色一起传（颜色/MV/depth 同源），
  WGC 完全退出关键路径；
- B：改为捕获**显示器**（CreateForMonitor）并给 overlay 设
  `SetWindowDisplayAffinity(WDA_EXCLUDEFROMCAPTURE)`，避免自捕获；
  但合成器 120Hz 会产生重复帧，FG 输入质量变差；
- C：保持 window capture，但让游戏窗口不被完全遮挡（例如 overlay 不 topmost /
  半透明穿透）——与显示需求冲突，仅作对照实验。

已加诊断：`[rate] cap=<每秒WGC帧> pub=<每秒publication>`，用于持续监控这一错位。

### 23.6.65 run43：pend=1 把 1X 锁死（队列不再刷新）；RTSS 45~50 vs 游戏 74

观测：

```
游戏自身上屏 74fps；开 consumer 后 stage=1X 不变
RTSS 上层（我们的窗口）45~50，下层（游戏原始）74
[rate] dpc=43~48  q=19~24ms  starve=23~33  pend=1/1  fg=0
[self] head=8102 pub=9253 cap=43~45  acq_ok=0
[ctrl] state=2 k=2 w=13.7ms tick=16667（FSM 进不了 RUN）
```

根因（回归）：`pend_cap` 改成 1 后，1X 期间 `while (pend_n < 1)` 立刻满足，
预取不再执行；而 1X 分支（`sdec.present && fg_active`）也不消费队列 →
`last_pub_ms` 老化 → `no_pub_1x` 永远成立 → **stage 永远 1X**。
之前的 trim 只在 `pend_n>1` 时生效，pend=1 正好绕过了它。

修复：非 FG 时**主动刷新**：每个 beat 尝试 `acquire_any` 拿最新 publication，
满队列就 ack 掉最旧再塞入（与 pend_cap 无关，cap=1 也生效），
`last_pub_ms` 保持新鲜 → FSM 可进 RUN。

关于 45~50 vs 74：

- `[self] cap=43~45` 是每秒 WGC 实际交付的颜色帧数，并不是 74；
  1X 只按“有新颜色”Present，所以输出被 WGC/桌面合成限制在 45~50；
- 游戏自己的 Present 仍是 74（RTSS 下层显示的是它的 present 计数），
  但两个窗口同时参与 DWM 合成时，我们的 overlay 才是可见层；
- 进入 RUN 后输出由 `gate=k/C_max` 决定（k=2 → 120），
  WGC 只承担“每帧颜色”，不再决定输出速率。

**部署**：`mgpu_consumer.exe 1d018c17…`（producer 未变，不必重启游戏）。

重跑预期：

```
[rate] fg=1  pend=1/1（或 0/1） starve≈0  dpc≈60  q≈16.7
[ctrl] state=0 k=2
[pres] frames=2 enabled=1
out≈118~120，RTSS 上层≈下层×k
```

### 23.6.64 queue-depth 默认改为 1（低延迟优先）

`pend_cap` 默认 2 → **1**（`MGPU_PEND_DEPTH` 仍可 1..4）。

理由与代价：

- 我们取 `pend[0]`（最旧优先），depth=2 在 k=3/40fps 下等于白送 ~50ms 延迟；
- depth=1 时 Present 用的是“最新一拍 publication”，延迟降到 ≈一个批周期
  （k=3 ≈25ms、k=2 ≈16.7ms），`lat` 应同步下降；
- 风险：若 publication 到达晚于 gate，会 `starve`（1ms 重试）后补一拍，
  dt 尾部可能略多。判据看 `[rate] starve` 与 `[pt] dt` 的 p95；
- 若画质/稳定性变差（MV 与颜色年龄更近其实是好事），优先保证 `starve≈0`。

**部署**：`mgpu_consumer.exe 7a141845…`（producer 未变，不必重启游戏）。

重跑关注：

```
[rate] pend=1/1  lat=<应比之前小约 25ms(k=3)/16.7ms(k=2)>  starve≈0
[pt]   dt 中位仍 25.0（或 16.7），p95 不比之前差
```

### 23.6.63 queue-depth（pend）与 kernel-depth（slots）的影响面 + 可调开关

两个“深度”在我们的链路里指的不是一回事：

| 名称 | 代码位置 | 含义 | 影响的量 |
|---|---|---|---|
| **queue-depth** | consumer `pend_cap`（`MGPU_PEND_DEPTH`，1..4，默认 1） | 预取队列：已取到、待 Present 的批 | 抗输入到达抖动 vs 延迟（≈depth×k×vblank） |
| **kernel-depth** | producer `slots`（`MGPU_XM_SLOTS`，2..16，默认 16） | 共享槽环在飞帧上限（旧 dynamic_frame 的 kernel_depth） | 生产者覆盖/丢帧风险 vs 端到端延迟、内存 |

结论（可直接用于判读）：

1. **两者都不改变平均输出速率**——速率只由 `gate=k/C_max` 决定；
2. **queue-depth 增大**：`starve` 减少（输入晚到不再空批），但
   `lat`（worker→Present）线性增加 `depth × k × vblank`；
   在 k=3/40fps 下 depth=2 已是 ~50ms，depth=4 会到 ~100ms；
   我们用 `pend[0]`（最旧优先）→ 深度=延迟，这点要明确。
3. **kernel-depth 过大（16）**：消费者落后时不会阻塞生产者，但会读到更新的
   key、丢掉中间帧；`lat` 增大、MV/颜色年龄差变大（画质风险），排程不受影响；
4. **kernel-depth 过小（2~4）**：producer 可能在 consumer copy 前覆盖槽
   → `no_slot/overrun`（producer JSONL）上升，表现为偶发跳帧/starve；
   旧实现用 Little 定律：`in_flight = 1 + ceil(link_latency/(k×vblank))`，
   k=3→3、k=2→4，比 16 保守得多。

已加诊断（`[rate]`）：

```
pend=<本秒最大深度>/<cap>   lat=<平均>/<最大>ms   （producer qpc_ms → Present）
starve=…  dt 尾部依旧是 pacing 判据
```

A/B 建议（每档 20~30s，稳定段取数）：

```
MGPU_PEND_DEPTH=1 / 2 / 3
MGPU_XM_SLOTS=4 / 8 / 16        （producer 侧，改了要重启游戏）
```

判读表：

| 现象 | 结论 |
|---|---|
| `pend=cap` 长期贴顶、`starve=0` | 队列够用；再加深只加延迟 |
| `starve>0` 且 `pend<cap` | 输入到达晚 → 加深或修传输 |
| `lat` 随 depth 线性涨 | 正常（深度=延迟） |
| `no_slot/overrun` 涨（slots 小） | 环太浅，加 slots |
| `lat` 大但 dt 稳 | 延迟/画质问题，不是 pacing |

### 23.6.62 run42：werr 归零、Present 回到 ~1ms；残差只剩“gate→Present 的工作耗时”

```
[pres] sync=0 tearing_supported=1 buffers=4
[rate] werr=0.00~0.08（max 0.15~2.3）      ← 睡眠问题已解决
       gerr=1.6~2.0（max 5~7）            ← Present 起点比 gate 晚 ~1.7ms
       dpc=36~38  q=26.2~26.4ms  D=25.0  pair=100%
[perf] present=0.9~1.5ms  pmax=3.5~24.7ms  pslow=3~22/150   ← 阻塞基本消失
[pt]   dt 均值 26.8（25.4~27.6），无 40ms 尾巴（30~40s 的 20 次是切档过渡）
out≈112（=38×3）
```

结论：

1. `werr` 从 ~3ms 降到 **0.03ms**（timer 提前 8ms + 末段 8ms 自旋）；
2. `present` 从 5.7~8.8ms 降到 **0.9~1.5ms**，`pslow` 从 92/160 降到 3~22/150；
3. 剩下的 `dt=25+1.7` 来自结构：`pr0`（Present 起点）记录在 tag/copy/convert
   **之后**，而 gate 以 `pr0` 为锚 → 每次周期都被加上这 1.7ms 工作耗时
   （正好是 `gerr` 的均值），于是 40fps 输入只出 37~38 批。

修复：**gate 锚点补偿** —— 用 `pr0 - work_est`（`work_est` = gerr 的 EMA，
上限 0.4×D）作为下一批的起点，让 “Present 起点” 而不是 “工作结束时刻”
落在 `k/C_max` 网格上。

**部署**：`mgpu_consumer.exe 31c30ed5…`（producer 未变，不必重启游戏）。

预期：

```
[rate] dpc≈40（k=3）/ 60（k=2）  q≈25.0 / 16.7  gerr≈1.7（锚点已补偿）
[pt]   dt≈25.0±0.4（或 16.7±0.3）
out ≈ RTSS ≈ 118~120
```
### 23.6.61 run41：不再闪退；Present 仍 ~8ms（库侧提交语义），werr 仍 2~3ms



```
[pres] sync=0 tearing_supported=1 buffers=4
[perf] present=5.7~8.8ms  pmax=21~117ms  pslow=92~98 / 160
[rate] dpc=43~50  q=17.9~19.7ms  werr=1.7~3.6（max 109 首秒）  gerr=3.4~4.8  pair=100%
[pt]   dt 均值 20.7（16.9~22.8）
out≈96~100
```

- BufferCount 回到 4 后稳定，无设备移除；`pair=100%` 依旧；
- **Present 依然 5.7~8.8ms**：`sync=0 + ALLOW_TEARING` 无效、BufferCount 不能加，
  说明这就是 XeFG 代理链自己的提交语义（每批 k 帧要等输出队列/扫描进度）；
- `werr≈2.4ms` 说明 waitable timer 在本机确实晚 3~6ms 才唤醒，
  上一轮把自旋扩到 5ms 仍不够（提前量只有 4ms）。

本轮修复：timer 提前量 4ms → **8ms**，末段 8ms 全自旋（QPC 精确到 <0.2ms）。

**部署**：`mgpu_consumer.exe d4ca52e7…`（producer 未变，不必重启游戏）。

预期：

```
[rate] werr<0.3  gerr≈0.3~0.6  dpc≈58~60
[pt]   dt≈16.7~17.0
out≈112~117，RTSS 同步接近
```

如果 `werr` 归零后 `dt` 仍 >17.5，那剩余就是 Present 自身阻塞在批起点造成的
固定偏移；届时的做法是把 gate 锚点从“Present 起点”改成
“Present 起点 + 本批预期扫描时间”或用 `present_dt` 的动态补偿，
而不是继续调 D/k。CPU 代价：每周期 8ms 自旋（约半个核），仅验证期使用。

### 23.6.60 run40：BufferCount=6 直接让 XeFG 设备移除（闪退）——回退并加防护

日志（崩溃前）：

```
[pres] sync=0 tearing_supported=1 buffers=6
[bb] GetBuffer(0..3) ok
[fg] proxy Present failed hr=0x887A0005     ← DEVICE_REMOVED
[fault] device removed -> exit
```

结论：

- **XeFG 的 desc 路线不接受 BufferCount>4**：6 个 buffer 时它内部资源/同步假设
  被破坏，Present 直接设备移除（不是我们 D3D 代码先崩）。
- 我们代码里 `bb_state[4]` 也按 4 个 buffer 写死，BufferCount>4 时
  `GetCurrentBackBufferIndex()` 可能 ≥4 → 越界写（潜在二次崩溃源）。

修复：

1. `BufferCount` 默认回 **4**；`MGPU_SWAP_BUFFERS` 仍可实验（3~8 夹紧），
   但>4 属于不受支持状态，只用于取证；
2. `bb_state` 扩到 16 并用循环初始化为 PRESENT，`idx>=16` 兜底归 0；
3. 保留上一轮的末段自旋 5ms（与本次崩溃无关，用于压 `werr`）。

**部署**：`mgpu_consumer.exe 29f9548d…`（producer 未变，不必重启游戏）。

预期：恢复稳定；`werr` 应从 ~3ms 降到 <0.5ms，`dt≈16.7~17.2`，
`out≈112~118`。BufferCount 这条路到此为止（库侧限制），
剩余 Present 8ms 阻塞属于库的提交语义，改走“窗口/OSD/合成”与
“每批一次 Present”形态再评。

### 23.6.59 run39：sync=0 也挡不住——Present 卡在 **BufferCount=4 的队列满**

```
[pres] sync=0 tearing_supported=1
[perf] present=6.9~8.3ms  pmax=21~27ms  pslow=93~100 / 150   ← 仍然 60%+ 阻塞
[rate] dpc=45~51  q=17.6~19.2ms  werr=2.4~4.4  gerr=3.4~5.6  pair=100%
[pt]   dt 均值 20.7 (16.9 与 23~29 交替)
out≈96~100，RTSS≈100
```

关键判读：**去掉 vsync（sync=0 + ALLOW_TEARING）几乎没改变 Present 耗时**，
说明阻塞不是 sync interval，而是 **buffer 可用性**：

- 交换链 BufferCount=4；每批 k=2 帧在**一次 Present 里全部入队**；
- 面板每 8.33ms 扫描掉 1 帧，而队列容量只有 3 个（4-1 current），
  我们每 16.67ms 塞 2 帧 → 队列长期贴满，Present 必须等“有 buffer 空出来”，
  平均就等出 ~8ms（≈一个 vblank）；
- 这同时解释了 `gerr≈4ms`（提交被卡在 Present 前/中）和 `dt≈20.7`；
- `werr≈3ms` 是 waitable timer 本机唤醒偏晚，末段自旋只覆盖最后 0.6ms。

修复：

1. **交换链 BufferCount 4 → 6**（`MGPU_SWAP_BUFFERS` 可覆盖，3~10 夹紧），
   给 k 帧/批留出 ≥2 个余量；启动打印 `[pres] … buffers=6`；
2. 末段自旋阈值 0.6ms → **5ms**（timer 提前 4ms 唤醒），消掉 3ms 睡眠过冲。

**部署**：`mgpu_consumer.exe db019a7b…`（producer 未变，不必重启游戏）。

重跑预期：

```
[pres] sync=0 tearing_supported=1 buffers=6
[perf] present<1ms  pmax<3ms  pslow=0
[rate] werr<0.5  gerr<1.0  dpc≈60
[pt]   dt≈16.7±0.3
out ≈ RTSS ≈ 118~120
```

若 buffers=6 后 `present` 仍 8ms，则说明 XeFG 代理链自己限制了在飞帧数
（库内部队列），下一步只能从库侧（present 语义/BufferCount 上限）或改为
“每批一次 Present + 库内插值”的形态处理。

### 23.6.58 run38：决定性证据——`Present` 自己在等 vblank（7~8ms），并修掉它

`[rate]/[perf]` 稳定段数据：

```
[rate] dpc=45~51  q=17.5~18.5ms  D=16.7  starve=0  pair=100%   ← 配对率 100%，无降级
       werr=2.2~4.0/12~17ms      ← 睡眠平均睡过头 3ms
       gerr=3.5~4.9/16~23ms      ← Present 起点晚于 gate 4ms
[perf] present=6.6~8.0ms  pmax=20.8~25.3ms  pslow=95~97 / 157  ← 60% 的 Present >3ms
[pt]   dt=16.90 / 17.12 / 17.54（好），间杂 34ms；20~50s 段 slow=0，mean_dt≈20.4
```

三点结论：

1. **`pair=100%`**：配对/降级完全没触发 → 证实“输入自洽只影响画质、不影响节奏”；
2. **`present=7~8ms ≈ 一个 vblank(8.33ms)`**：`Present(sync=1)` 在 XeFG 代理链上
   一直等到 vblank/队列有空位（`pslow` 60%），把我们的 16.67ms 批拉成 18.7ms；
   这也是 `gerr≈4ms`（Present 前就被卡住）的主因；
3. **`werr≈3ms`**：`HiResWait` 的 waitable timer 在末段自旋阈值 0.6ms 太小，
   timer 唤醒粒度导致的过冲；把阈值提到 2.5ms（末段自旋覆盖）。

修复（可 A/B）：

- `MGPU_UNCAPPED_PRESENT=1`（模板已设）且 `CheckFeatureSupport(ALLOW_TEARING)` 通过时：
  - 交换链 desc 加 `DXGI_SWAP_CHAIN_FLAG_ALLOW_TEARING`；
  - `fg.present(0)`，DXGI 标志 `DXGI_PRESENT_ALLOW_TEARING`；
  - 启动打印 `[pres] sync=0 tearing_supported=1`；
- 未通过/未开启则保持 `sync=1` 不变（安全回退）。

**部署**：`mgpu_consumer.exe 2e90914b…`（producer 未变，不必重启游戏）。

重跑预期：

```
[pres] sync=0 tearing_supported=1
[perf] present<1ms  pmax<3ms  pslow=0
[rate] werr<0.3 gerr<0.5  dpc≈60（60fps 输入）
[pt]   dt≈16.7±0.3，无 34ms 尾巴
out ≈ RTSS ≈ 118~120
```

若 `tearing_supported=0` 或库拒绝无同步 Present（res 变化），下一步就是
交换链归属问题（让 DWM 走 MPO/独占，或 BufferCount/窗口形态）。

### 23.6.57 概念校准：输入自洽影响“画质”，不影响“节奏”；残差定位到后程

把整轮按 10s 窗口统计 `[pt] dt`（60fps 输入、k=2 质量档）：

```
 0- 60s  k=3/换档/1X 过渡   mean_dt≈28~30ms   slow(>40ms)=4~22 次/10s
70-100s  稳定 60fps、k=2     mean_dt≈18.7~19.9ms  slow(>40ms)=0
```

结论校准：

- **配对/相机缺失影响的是插值质量**（ghosting、错误外推），不是 Present 节拍；
  节奏只由 `gate = last_start + k/C_max`、Present 提交和 DWM 扫描决定；
- 唯一例外是“降级路径”：配对失败→不 tag→库不生成，或回 1X——那是**控制流**
  改变节奏，不是数据本身；只要降级不触发，输入质量与节奏解耦；
- 因此稳定段 `18.7ms vs 16.67ms（+2ms，out≈107 vs 120）` 是**后程净差异**；
  前 60s 的长尾则是换档/1X/等输入的过渡态。

为把 +2ms 拆开，新增诊断（`mgpu_consumer.exe c958dd3e…`）：

```
[wait] timer=waitable|fallback(spin)      ← 高精度等待计时器是否创建成功
[rate] … werr=avg/max gerr=avg/max pair=N%
        werr = 实际醒来 - 目标唤醒（>0 睡过头）
        gerr = Present 起点 - gate（>0 提交晚于 gate）
        pair = 每秒颜色/元数据配对率
```

判读：

- `werr≈2ms, gerr≈0` → 睡眠精度问题（计时器/自旋），改等待实现；
- `werr≈0, gerr≈2ms` → Present 之前的工作/反压（`pmax/pslow` 对照）；
- 两者都≈0 但 `dt≈18.7` → 库内部或 DWM 扫描（下一步 1X 基线 + 窗口形态 A/B）。

### 23.6.56 run37：6.0fps 输入 / k=2 质量档——度量口径 + 等待期漂移 + 卡顿尖峰

游戏 60fps（DLAA 与质量档都测）：

```
producer: acc_p50=16667us acc_p90=16679us tick=16667 engage=1   ← 输入完美
[ctrl]  state=0 k=2 tick=16667us
[pres]  frames=2 enabled=1 res=0
[rate]  q=17.3~17.9ms  dpc=52~55/s  D=16.7  starve=0
[pt]    dt 中位 25.49（整段混了 k=2 的 17ms 和 k=3 的 25~30ms）
        但存在大量 dt=45~72ms 的尖峰，两次 120/143/275ms
```

问题三条：

1. **OSD out 用中位数算 → 虚高**：`q=17.3ms` → out=115，但真实
   `Present 次数=53/s × 2 = 106`（RTSS 108）。中位数在“短间隔+长尖峰”分布下
   天然高估。→ OSD/metrics 的 `out` 改为 **每秒真实 Present 次数 × frames**
   （`out_rate_hz`），与 RTSS 同定义；`q` 只留作诊断。
2. **等输入时退回 vblank 网格，造成 45~70ms 尖峰**：`step()` 在
   `frame_ready=false && now<gate` 时返回空决策，consumer 只能按 8.33ms 网格睡，
   叠加起来就是 gate+20~45ms。→ 改为即使没有帧也返回 `wait_until=gate`；
   到点后 starve→1ms 重试。整条等待期不再漂到 vblank。
3. **卡顿污染输入估计**：一次 120ms 停顿会把 ema 拉到 ~20ms、D 抬到 19.9ms，
   之后输出被压到 ~100Hz。→ ema 更新拒绝 `>1.5×当前值` 的离群样本。
4. 新增诊断：`[perf] pmax=… pslow=…`（本窗口最大 Present 耗时、>3ms 次数），
   用来判断 120/275ms 的长停顿是不是 XeFG Present 反压。

**部署**：`mgpu_consumer.exe 2170011e…`（producer 未变，不必重启游戏）；
单测 357 assert 全过。

重跑关注：

```
[rate] dpc≈60（60fps 输入 k=2）/ ≈40（40fps k=3），q≈16.7/25.0
[perf] pmax<3ms, pslow=0
[pt]   dt 稳定在 16.7±0.3（或 25±0.3），不再有 45ms+ 尾巴
OSD out == RTSS
```

若 `pmax` 仍出现 20ms+，说明 XeFG 代理链 Present 偶发反压，下一步改
`fg.present()` 的 sync/flags（或 BufferCount）而不是排程。

### 23.6.55 run36：dt 从 35 → 27.7ms，还差“半个 vblank”；D 漂到 26.7

`[pt]` 全量统计（2016 个样本）：

```
dt  min/median/max = 17.2 / 27.75 / 142.6 ms
gate 每次增量 = dt（说明每次 Present 都落在 gate 之后约 2.75ms）
分布峰值：25(344) 26(323) 27(259) 28(244) 29(187) 30(173) 31(132) 32(96) 33(63)
[rate] q=27.2~29.4ms  dpc=34~36/s
[perf] outj=7~17ms  D=25.0~26.7ms
```

两个残留原因：

1. **调度块仍挂在 vblank tick 上**：`if (vb_due) { 预取/决策/Present }`。
   gate 落在两次 tick 之间时，这一批就顺延到下一个 tick（+2.7~8ms，长尾到 33ms），
   于是 dt 中位数 27.75。修复：**每一轮醒来都做预取/决策**，`vb_due` 只用于
   空闲时的网格推进（`if (t >= next_vb) next_vb += vb_ms`）。
2. **D 被 ema 的 1ms 量化带偏**：`D=26.7ms`，3 帧摊 26.7ms → 上限 ~112Hz。
   修复：当 ema 落在 `min_gap ±15%` 内时，D 直接吸附到 `min_gap`（25.0ms）。

**部署**：`mgpu_consumer.exe bc228b34…`（producer 未变，不必重启游戏）。
单测 357 assert 全过。

重跑预期：

```
[pt]   dt 全部≈25.0（min≈24.9 max≈25.5）
[rate] q≈25.0ms dpc≈40/s
out ≈ RTSS ≈ 118~120，outj<2ms
```

### 23.6.54 run35：找到 +8.33ms 的来源——`next_vb` 被末尾的 vblank 推进覆盖

`[pt]` 决定性数据：

```
[pt] dt=36.92 loop_to_pres=0.24 gate=20061.67 D=25.70 pend=1
[pt] dt=34.73 loop_to_pres=0.15 gate=20098.59 D=25.70 pend=1
...
[pt] dt=33.52 loop_to_pres=0.18 gate=20561.12 D=26.52 pend=0
```

- `loop_to_pres≈0.2ms`：醒来时立刻 Present，没有额外业务延迟；
- 但 `dt≈35ms`，且 **gate 本身每次也只前进 35ms** → 说明醒来时间就是
  `last_start + 25 + 8.33`，整整多出一个 vblank。

原因在同一个迭代里的顺序：

```cpp
// 调度分支：等待时
next_vb = gate_ms;            // 精确目标
...
// 迭代末尾（还在同一轮！）
if (vb_due) { next_vb += vb_ms; ... }   // 又把目标推到 gate + 8.33
```

`wake_locked` 修复：本轮一旦把 `next_vb` 设为 gate（或 starve 的 1ms 重试点），
末尾就不再叠加 vblank；`wb_due` 只负责正常网格推进。

同时修掉 `[rate] phz` 的统计 bug（之前先覆盖 `last_pc` 再打印，导致差分恒 0）。

**部署**：`mgpu_consumer.exe a5ce2619…`（producer 未变，不必重启游戏）。

重跑预期：

```
[pt] dt≈25.0  loop_to_pres<1ms
[rate] phz≈40 dpc≈40 q=25.0ms
out ≈ RTSS ≈ 118~120
```

### 23.6.53 run34：out=RTSS≈85（真实只有 ~28 次 Present/s）+ fg 门控抖动

数据：

```
producer: 40.0/s 稳定（acc_p50=25000us）
[ctrl] state=0 k=3 tick=25000us
[pres] frames=3 enabled=1 res=0
[perf] D=25.0ms outj=3~4.5ms loop=18ms
out≈85 = RTSS≈85      ← 声明 3 帧/次，实际每秒只 Present ~28 次
present=1:73  present=0:29   ← 29 次“gate 到点但队列空”
```

两件事：

1. **gate 到点时 publication 还差 1~4ms**：准确睡到 gate 后，队列里还没有新
   publication（`frame_ready=false`）→ starve → 按 vblank 网格退让 8.33ms，
   于是 25ms 被拉成 33ms，平均 28 次/秒 → 85Hz。
   修复：starve 且最近 150ms 内有 publication 时，**1ms 后重试**而不是等 vblank；
   输入随后到 → 立刻 Present，节奏回到 25ms。
2. **`gate_1x` 抖动**（游戏侧 `slDLSSGSetOptions` 的 fg_enabled 写入）：
   `[fg] active` 每 ~1s 开关一次，XeFG 每次被 `set_enabled(false/true)` 清历史，
   并伴随 14~40fps 的 1X 掉帧段（日志 25s~52s）。
   修复：给 `gate_1x` 加 **400ms 迟滞**，并打印 `[gate] 1x on/off (raw=…)`，
   避免库历史反复清空。

**部署**：`mgpu_consumer.exe 7462e292…`（producer 未变，不必重启游戏）。

重跑预期：

```
[perf] D=25.0ms, outj<2ms, loop≈25ms(或 9ms 稳态)
out≈118~120 且与 RTSS 一致
[gate] 1x 只在真正切换 FG 设置时出现，不再每秒抖
```

### 23.6.52 run33：out≈115 但间距抖动 ±10ms（观感卡顿）+ D=30ms

数据（本轮日志）：

```
producer: acc_p50=25000us acc_p90=25009us tick=25000 engage=1   ← 输入完美 40/s
[ctrl] state=0 k=3 w=10ms tick=25000us                          ← RUN 3X
[self] head/pub/maxkey=4311 同步前进                            ← 链路无问题
[perf] loop=12~16ms present=4.6~9ms wait=3~4ms D=30ms outj=10~17ms
out≈111~117, flip≈107~111
```

out 的平均值已经接近 120，但 **present 间距 outj 10~17ms**，这才是“卡顿”的来源；
同时 D=30ms（应为 25ms）。

两个原因：

1. **D 取单次 raw_w**：`raw_w` 来自 1ms 分辨率的 producer qpc，跳一帧就是 30ms；
   `[perf] D=30` 说明我们持续把 30ms 当铺开时长告诉 XeFG → 3 帧摊 30ms。
   改为 **D 只用 ema**（raw 仅在 ema 无效时兜底），稳态恒 25ms。
2. **gate 没有真正“睡到点”**：之前只允许 0.75 个 vblank 提前量，但循环仍按 8.33ms
   网格醒来，25ms 会被排成 25/25/33 → 平均 31ms、方差 ±8ms。现在 `step()` 返回
   `wait_until_us` 时，直接把下一次醒来时间设为 gate 本身（`next_vb = gate`），
   present 严格按 `last_start + k/C_max`：outj 目标 <1ms。

（`grid_ms` 提前容差保留在纯逻辑里并有用例，但 consumer 不再启用。）

**部署**：`mgpu_consumer.exe 6e426c6a…`（producer 未变，不必重启游戏）。

关于和 RTSS 不一致：本轮的 `flip`（SyncRefreshCount 差分）≈107~111 与 out≈115 接近；
如果 RTSS 读数是明显更低的固定值（例如 80），说明库实际只上屏 2 帧/Present
（`frames_presented=3` 只是声明）。请把 RTSS 的具体数字告诉我，我按这个分支继续：
- RTSS≈115：只是平均对齐、瞬时抖动 → 本轮修复就是针对它；
- RTSS≈80：`maxInterpolatedFrames`/presentId 或 UI patch 让库丢一帧，需要查 XeFG
  侧第三个 intermediate 是否真有输出。

另外 24s~76s 有三段 `k=1 state=2` 的 1X（out 24~58），期间 producer 仍是 40/s，
说明是消费端 1X 兜底路径（WGC 颜色）自己掉到 24fps；等排程稳定后单独查
（先确认那几段是否在过场/切窗口）。

### 23.6.51 run32：已经进 RUN 3X，但 out≈100（present 只有 ~32/s）两个原因

日志（`logs/`，本轮）：

```
[ctrl] state=0 k=3 w=25.5ms tick=25000us      ← FSM RUN，3X，健康
[pres] present=1 frames=3 enabled=1 res=0     ← XeFG 接受，tag fails=0
[fg]   active=1 state=0 want_1x=0
[self] head=3863 pub=3864 maxkey=3863         ← 链路正常，输入 ~40/s
producer acc_p50=25.6ms engage=1 tick=25000
[perf] D=25.0ms ... →  D=31.0ms / 32.0ms
out=92~100（= present≈31/s × 3）
```

XeFG 本身没问题；是**我们每 25ms 的那一批，平均 31ms 才发一次**，且 D 偏大。

1. **gate 卡死在 last_start+25.000ms，而消费循环按 8.33ms 网格跑**
   （loop≈8.3~9ms，输入 1ms 分辨率、晚到 0.5ms 就错过本拍，整批推迟一个
   vblank 8.33ms）→ 出现 25/25/33 的间距序列，平均 ≈31ms，present ≈32/s。
   修复：`BatchInput.grid_ms`（=vblank）提供 0.75 个网格的**提前容差**：
   新输入已就绪时允许最多 6.25ms 提前呈现（不会重复用旧帧）。

2. **D 被 raw_w 的尖峰拉大**：`[perf] D=31/32ms`。qpc_ms 只有 1ms 分辨率，
   晚到一帧就是 31ms；把这个值当 D 告诉 XeFG，3X 就变成“3 帧铺 31ms” → 上限
   ~97Hz。修复：D 的夹紧带从 ±50% 收紧到 **±20%**（稳态贴 25ms）。

单测：357 asserts + 新用例 `test_grid_slack_prevents_vblank_miss` 全过
（Linux g++ 直接编译验证；Windows ctest 39 项随构建跑）。

**部署**：`mgpu_consumer.exe 84e08d8a…`（producer 未变，不必重启游戏）。

另外本轮 14s~40s 有一段 `k=1 state=2`（1X），present 从 40 掉到 17/s 再恢复，
这是 1X 兜底路径自身的掉帧，和 FG 排程无关，下一轮单独看（先确认那段是不是
加载/切窗口）。

重跑预期：`[perf] D≈25ms`、present≈40/s、`out≈118~120`。

### 23.6.50 run31 真因：1X 期间 pend 队列被 2 个旧 publication 填满 → 永久 1X（死锁）

日志（`_prev_logs_run31/`）：

```
[xm] opened data '..._p26356_g1' gen=1 pid=26356 slots=16 head=1
[self] head=21  → 34 之后再不动, acq_ok=0, none=16~25/s
producer: head 10→2828（+40/s）
[ctrl] state=2（1X）一直不变
```

对照代码（`consumer_main_win.cpp`）：

1. 每个 vblank 的预取是 `while (pend_n < 2) ring.acquire_any(...)`；
2. 只有 `if (sdec.present && fg_active && pend_n > 0)` 才会从队列取帧（`--pend_n`）；
3. 而 `fg_active = (fsm_state_now == 0) && !want_1x`，`want_1x` 包含
   `no_pub_1x = (t - last_pub_ms) > 250ms`。

于是：开局 FSM 还没到 RUN → `fg_active=false` → 队列只进不出，第一次预取就填满
2 个 publication；之后 `pend_n<2` 不成立 → **不再 acquire** → `last_pub_ms` 永不更新
→ `no_pub_1x` 永远成立 → FSM 永远回不到 RUN → 永久 1X。
`[self] head` 是本地水位 `last_`（成功 acquire 的 key），不是 producer 的
`frames_published`，所以它冻结在 34 正是“停止预取”的证据；producer 的 head 正常涨。

（23.6.49 里“映射名撞车”的判断作废：那轮同样是队列死锁。名字带 PID 仍然保留，
 便于区分进程，但它不是本问题的原因。）

修复：非 FG（1X/菜单）时队列只保留**最新一个** publication，旧的立刻 `ack`
放槽；这样每个 vblank 都能继续取新帧，`last_pub_ms` 保持新鲜，FSM 得以进入 RUN：

```cpp
if (!fg_active && pend_n > 1) {
    const uint32_t keep = pend_n - 1u;
    for (uint32_t i = 0; i < keep; ++i) { ring.ack(pend[i].seq); }
    pend[0] = pend[keep];
    pend_n = 1;
}
```

**部署**：ctest 39/39；`mgpu_consumer.exe 44d891f5…`（producer 未变，无需重启游戏）。

重跑应看到：
- `[self] head/pub/maxkey` 三个数一起前进（pub 与 producer 的 head 相同）；
- `[fg] active=1 state=0 want_1x=0` 出现，`[pres] frames=3`；
- `out≈120`，1X 段 `out=40`（与 RTSS 一致）。

### 23.6.49 run30：mapping 名字跨进程撞车（同名 `_g1`）+ out 语义修正

输入：`_prev_logs_run30/`

```
[xm] opened data 'Local\mgpu_xessmfg_v1_g1' gen=1 slots=16 head=15
[self] head=44 冻结, acq_ok=0, gen=1
producer: head 15→3079（+40/s）      ← 消费者和生产者在写不同的对象
[ctrl] state=2 k=2 w≈24.6ms tick=16667us
RTSS=40, OSD out=80, [perf] merge≈2.00
```

两个问题：

1. **映射名跨进程撞车**：数据名只有 `_g<gen>`，而 `g_gen` 每个进程都从 1 开始。
   旧游戏/旧进程（崩溃或被挂起）仍持有旧的 `..._g1` 对象（head 冻结在 44），
   新生产者又用同名 `..._g1` → 消费者拿到的不是当前生产者的控制块。
   之前的 anchor 代际比较只比 `generation`，新旧进程都是 1 时察觉不到。
   修复：
   - 数据名加入生产者 PID：`Local\mgpu_xessmfg_v1_p<pid>_g<gen>`；
   - anchor 里的 `data_name` 是唯一事实来源，消费者 `poll_reinit()` 同时比较
     `generation` **和名字**，任一变化就重连；
   - `[xm] opened` 打印 `pid=`，`[self]` 打印 `gen=`，一眼识别错连；
   - 另外：测试前请确认没有遗留的旧游戏/消费者进程（任务管理器里
     `mgpu_consumer.exe`/游戏 exe 全部结束），否则旧进程仍可能占着旧对象。

2. **out 的语义**：`SyncRefreshCount` 在这条 XeFG 代理交换链上每次 Present 会 +2
   （1X 下 present 40 → flip 80，RTSS 40），它不是“显示帧数”。
   现在 OSD/metrics 的 `out = present_hz × framesPresented`（1X 时=40，与 RTSS 一致）；
   `[perf] merge=` 改为 `flip=`（原始诊断值，预期≈2×present），不再当合并率。

**部署**：ctest 39/39；`mgpu_consumer.exe 051fd176…`，`fakerFG.dll 0cce5daf…`
（producer 名字改了，**必须重启游戏**）。

重跑验证点：
- `[xm] opened data '..._p<pid>_g1' … pid=<producer pid>`，pid 与游戏一致；
- `[self] head` 与 producer 日志的 head 同步增长（40/s）；
- `[ctrl] state=0 k=3`、`[pres] frames=3`、`out≈120`；
- 1X 段 `out=40` 与 RTSS 一致。

### 23.6.47 P-S2a：BatchScheduler 已接入 consumer（gate/D/starve 统一）

改动（`consumer_main_win.cpp`）：
- 删除自制的 `next_present_ms/gap` 逻辑，全部改为 `BatchScheduler::step`：
  - `gate = last_start + k/C_max`（只看物理上限，不再被单次输入空洞锁死）；
  - `D = clamp(输入估计, k/C_max, k/C_min)`，直接作为 `frameRenderTime`；
  - `starve`（gate 到点无批）显式跳过，VRR 保持上一帧；
- k 变化通过 `sched.set_k()` 作为事件重建批链；
- 1X/MEASURE：`frame_ready = colour_new, k=1`，与 RUN 共用同一调度器但不 tag；
- `[perf]` 增加 **`D=`（本批 frameRenderTime）** 与 **`merge=`**
  （`flip_hz/(present×frames)`，<0.98 表示批内帧被合成器合并）；
- 真实 flip 速率（`SyncRefreshCount` 差分）继续作为 OSD/JSONL 的 `out`。

这一版把“输入→FG→呈现”的规则从散落在各处的 `if` 收进一个可单测的调度器；
P-S2b（prepare/present 分离）与 VRR 前提核查仍按 §25.10 继续。

**部署**：`mgpu_consumer.exe` 重新构建（见构建日志），其余组件不变。


### 23.6.46 消费端整体调度重构分析（P-S1：纯逻辑调度器 + 可执行规范）

本轮不再“修一个参数试一次”，而是把消费端建模成**批调度系统**，文档见
`25_CONSUMER_SCHEDULE.md`。核心结论：

1. **两个时间量必须分开**：`W_i`（输入真实间隔）与 `D_i`（告诉 XeFG 的
   frameRenderTime）。`D_i ≈ W_i` 时输出帧间隔 `D_i/k` 才均匀。
2. **gate 只用 `k/C_max`**：若把上一批的 `D` 当硬门，输入抖动 ±0.5ms 会让
   下一批错过 gate，直接跳过一个输入（50ms 空洞）——这正是反复出现“计数对但顿”。
3. **速率估计只能来自 producer 的 `frames_published`**：present/acquire 间隔
   做目标会自反馈（历史 23/26/10fps 都是这类）。
4. **VRR 的前提是独立翻转**：分层 OSD/topmost 工具窗/BufferCount < k+1 都会让
   实际 flip 少于 `framesPresented`（RTSS < OSD 的来源）。
5. **真实 flip 才是指标**：`flip_hz` 用 `SyncRefreshCount` 差分，与 RTSS 对齐。

交付（P-S1）：
- `include/mgpu/runtime/batch_scheduler.h`：gate/D/starve 纯函数；
- `tests/test_batch_scheduler.cpp`：恒定 40x3、超供截断、±抖动跟随、突发不提前、
  长空洞不锁死、k 事件重置（**354 断言全过**，ctest 39 套全绿）；
- 文档 `25_*`：实体/约束/三种节奏对比/自适应批链/四平面结构/VRR 前提/
  指标口径/失败模式/落地阶段（P-S1..P-S5）。

下一步（P-S2）：把 consumer 的“due→acquire→重活→Present”拆成
“prepare 入队 → 调度出队 → 最小 Present 临界区”，并把本调度器接进去。


### 23.6.45 out 掉到 50–60：一次输入空洞被写进排程；OSD 改用“真实 flip 计数”

输入日志：`_prev_logs_run26/`
- `present≈10/s`、`outj=60–90ms`、`[self] pid +10/s`，但 producer `head +40/s`；
- 1X 段：`[pres] frames=1 enabled=0`，OSD `out≈45`，而 RTSS 显示 240。

**问题 1：`gap = max(cur_input_dt, k×vblank)` 把单次异常输入间隔写进了排程。**
只要出现一次 100ms 的空洞（加载/卡顿），`next_present` 就被推到 100ms 后，
present 立刻掉到 ~10/s；`cur_input_dt` 又是逐帧原始值，恢复很慢。
修复：**排程间隔固定为 `frames × 标称 vblank`**；原始输入间隔只用于
`frameRenderTime`（并夹在 3–100ms），绝不用于决定“下一次 Present 最早何时”。

**问题 2：OSD 的 out 是“我们的 Present 次数 × 库声明的帧数”，不是真实 flip。**
1X 下我们每秒 Present ~45 次、库说 frames=1 → OSD 45；
但合成器/交换链实际 flip 是 240（RTSS 看到的是这个）——两者本来就不是一个量。
修复：OSD/JSONL 的 `out` 改成**交换链真实 flip 速率**：
每 ~1s 采样 `GetFrameStatistics().SyncRefreshCount` 差分。
从此 OSD 与 RTSS 应该一致；如果 1X 仍有 240，说明 XeFG 在“禁用”状态下仍在
额外翻转（下一步单独查 1X 的 present 路径/缓冲数）。

**部署**：ctest 38/38；`mgpu_consumer.exe 286eac85…`。

重跑判据：
- `out`（OSD）≈ RTSS；
- 40x3：`present≈40/s`、真实 `out≈120`、`outj<2ms`；
- 1X：真实 `out≈输入`（不再虚报），若仍 240 则按上面第 2 条继续查。


输入日志：`_prev_logs_run24/`
```
k=3 framesPresented=3（库的说法）
out_hz/present ≈ 3.2（OSD 用 present×frames 计算）
RTSS 实测比 OSD 低 5–10Hz          ← 合成器实际显示的帧少于库“送出”的帧
present≈35/s、outj≈7–13ms、vb≈9–10ms
```

两个具体实现问题：

1. **`scd.BufferCount = 2`**（只够 2x）。
   3x 时一批 3 帧还在扫描输出，下一批就进来，2 个后缓冲不够排队，
   DWM/合成器会把其中一帧**合并掉** → 实际 flip 数 < `framesPresented`，
   这就是 RTSS 比 OSD 低的原因，也是“连续微弱卡顿”的来源。
   原版有 `--buffers N`（2..4），3x/4x 需要更大的环。
2. **下一批起点比“本批声明的时长”早 ~0.6ms**：
   `gap = frames×标称vblank = 25.0ms`，而这一批实际声明的 `frameRenderTime`
   是 25.6ms（输入真实间隔）。每批都提前 0.6ms 入队，长期就是队列重叠/合并。

修复：
- `BufferCount = 4`（足够 k≤4 的批 + 在飞的一批）；
- `gap = max(本批声明时长, frames×标称vblank)` —— 下一批不早于上一批铺完。

**部署**：ctest 38/38；`mgpu_consumer.exe 42891966…`。

重跑判据：
- **RTSS 与 OSD 的 `out` 应该收敛**（差距 <2Hz）；
- `outj` 继续 <2ms；
- 缓移视角应不再有“连续的微弱顿”。

如果 RTSS 仍低：说明仍有帧被合成器合并（VRR 未生效/OSD 抢合成），
下一步用 `MGPU_NO_OSD=1` 与 `--buffers` 再加大做 A/B。


### 23.6.43 计数对但视觉卡：批间隔不能用 EMA，frameRenderTime 要用“本批原始间隔”

输入日志：`_prev_logs_run23/`（也适用于上一轮）
```
k=3 frames=3 out≈111–117
outj=8–20ms、present 有时比输入少几个
```
上一版做错了两件事，都发生在“输入→FG→呈现”这一段：

1. **把 present 的最小间隔定成“输入间隔 EMA”**：输入本身是抖的（25–28ms），
   EMA 把它抹平成一个固定值；于是 due 有时早于真实输入（空等），
   有时晚于它（挤压下一批）→ 批间相位差 → 观感卡。
2. **frameRenderTime 也用 EMA**：这一批实际覆盖 27ms，却告诉 XeFG “25.6ms”，
   库就会把 3 帧挤在错误的时间窗里。

修复：
- `next_present = present_start + frames × **标称** vblank`（只作为最小间隔/上限：
  输入更早不许提前塞；输入更晚就自然等它到），
  **不再把任何 EMA 当成 present 目标**；
- 每个 pending 帧记录 `input_dt_ms = 本帧 qpc − 上一输入帧 qpc`（原始间隔，
  不做平滑）；tag 时 `frameRenderTime = 本批原始间隔`，
  XeFG 才把 k 帧精确铺到“这一批实际覆盖的时间”里。

这样：present 跟随输入到达时刻，XeFG 按每批真实时长铺帧；VRR 负责吸收欠供。
数字上 `out = input × k`，时间上批内/批间都是真实间隔。

**部署**：ctest 38/38；`mgpu_consumer.exe 8c69c223…`。

若观感仍卡，按顺序排查（都是链路后段）：
1. `MGPU_NO_OSD=1`：OSD 分层窗口会让 DWM 合成，可能拿不到 independent flip → VRR 不生效；
2. 输入不是整数 vblank（39×3≈117Hz）时，用原版 `--df-beat` 的分数批
   （3,3,3,4,…，Σ张数=Σvblank）消掉批间相位差；
3. `[perf] vb` 若长期是 8.33（不随输出变化）说明 VRR 没起来，问题在窗口/合成层。


### 23.6.42 数字对了但“看着卡”：Present 仍比输入少 ~10%，间隔不匀

输入日志：`_prev_logs_run23/`
```
k=3 frames=3 out≈111–117（数值接近预期）
in≈38–39/s，present≈35/s，outj=8–20ms   ← 视觉卡顿来自这里
[pres] 一半是 present=0 have=0
```

**根因**：预取队列用的是 `acquire()`（只接受 **fence 已完成** 的槽）。
producer 的槽 fence 在游戏 Present 后才完成，due 到点时经常“还差一点”，
`acquire()` 返回失败 → pending 空 → 本拍跳过；下一次重试要等到下一个
8.7ms vblank → Present 间隔被拉成 30–40ms、忽长忽短 → 画面一顿一顿，
虽然平均 out 仍接近 117。

**修复**：
1. 预取改用新 `acquire_any()`：**不要求 fence 已完成**，只保证 frame_key 更新；
2. Present 前的 `wait_ready(slot)` 负责等真正的完成（耗时很小、已计量）；
3. 这样 due 时队列里一定有最新输入，Present 起点稳定贴在网格上。

**部署**：ctest 38/38；`mgpu_consumer.exe a5a9e4af…`。

重跑判据：`present/s ≈ 输入/s`、`outj < 2ms`。

如果 `outj` 仍然大，按顺序再看两件事：
1. `MGPU_NO_OSD=1` 跑一轮：OSD 的分层窗口会让 DWM 合成，
   可能让整屏拿不到 independent flip（VRR 失效）→ 观感卡；
2. 输入间隔不是整数 vblank（39fps × 3 ≈ 117Hz）时，可移植原版
   `--df-beat` 的分数批（3,3,3,4,… 张）让 Σ张数 = Σvblank，彻底消掉相位差。


### 23.6.41 50–60Hz：输入速率估计再次自锁（这次是 acquire 间隔）

输入日志：`_prev_logs_run22/`
```
producer: acc_p50=25000us, head +40/s     ← 供给侧 40fps，完全正常
consumer: present≈16/s, out≈48–60, outj≈1.7ms
[perf] loop=8ms wait=6.3ms（= 62.5ms 的间隙被 clamp 到 2.5×min_gap）
```

**根因**：上一版用 `frames[slot].qpc_ms` 的差来做 `input_interval_ms`。
当消费者落后（pending 空）时，一次 acquire 会“跳过若干个输入”，
相邻两次 acquire 的 qpc 差就变成 2–3 个输入周期；EMA 被越拖越大，
最后撞到 `2.5 × min_gap = 62.5ms` 的上限 → present 16/s，输出 48–60。

**修复**：输入速率改用 **producer 的累计发布计数**：
- 每 250ms 采样 `XmControl::frames_published`，`inst = Δpublished / Δt`；
- `input_interval_ms = 1000/inst`（EMA 0.8/0.2）；
- 该估计只依赖 producer 的发布节奏，**与我们自己的 acquire/present 频率无关**，
  因此不会因落后而自锁；
- `gap` 与 `frameRenderTime` 都用它（下限 `frames×标称vblank`，上限 2.5×）。

**部署**：ctest 38/38；`mgpu_consumer.exe d008779f…`。

重跑判据：`present/s ≈ 40`、`out ≈ 120`（输入是 40 时）、`outj` 仍 ≈1–2ms。
如果 present 仍低于输入，看 `[perf] vb` 与 `[self] head` 增长是否一致，
再判断是 acquire/fence 还是 Present 本身。


### 23.6.40 40x3=80 的真正原因：用“自己的 present 间隔”做目标 → 正反馈自锁

输入日志：`_prev_logs_run21/`
```
k=3 frames=3 res=0        ← 倍率/解锁都正常
outj=1.5ms                ← 呈现已经非常平滑（上一轮 frameRenderTime 修复生效）
in≈39/s, present≈26/s, out≈79
self: pid 每窗口 +26      ← 确认是 present 次数少，不是丢帧
```

**根因**：上一版把“下一批最早起点”定成 **present-to-present 的 EMA**
（`batch_interval_ms`）。一旦某次 present 变慢（例如 38ms），下一步目标是 38ms，
于是永远回不到 25.6ms —— **正反馈自锁在 26/s**。原版 `040_cadence.inc:3140`
的 v0.1.63 注释正是这件事：“p = 1000/f_in 会形成正反馈，锁死在 23 fps”。

**修复**：批次间隔与 `frameRenderTime` 都改用 **producer 输入时钟**：
- 每次 acquire 时读 `frames[slot].qpc_ms`，与上一次输入的时间差 → `input_interval_ms`
  （EMA 0.8/0.2，1ms 分辨率）；
- `next_present = present_start + input_interval_ms`（下限 `frames×标称 vblank`，
  上限 2.5×，防异常样本）；
- `present` 的间隔从此只跟输入走，和自己的历史无关，不会自锁。

**部署**：ctest 38/38；`mgpu_consumer.exe d379af99…`。

重跑判据：`present/s ≈ 输入/s`（39）、`out ≈ 39×3 ≈ 117`，`outj` 仍应 ≈1–2ms；
若输入回到 40，则正好 120。


### 23.6.39 UI 合成现状：消费者在 tag HUDLESS，但生产者从未提供 UI

排查结论：
- `dlssg_provider_win.cpp` 只填 MV / depth / backbuffer / OutputReal，
  **从不填 `MGPU_FG_STREAM_UI_COLOR`，也没有 HUDless 流**；
- producer 只有 `pending.ui != nullptr` 时才合成 patch/拷贝 UI，而它一直是 null；
- consumer 却无条件 `ring.ui(last_slot)` 取 **已 place 但从未写入** 的 UI 槽，
  喂给 `hudless_rec` → **HUDLESS 是垃圾**，再 tag 给 XeFG。
  所以不是“UI 合成没加”，而是“加了但输入无效”。

对照原版 Track A：UI/HUDless 来自**游戏侧**（Streamline/DLSS 的 UI 资源经
`MgpuFgFrame.stream[UI_COLOR]` 传入），producer 按 `ui_source`
（off/game/hudless/synth/patch）选择；consumer 做 unblend → 插值 → overlay UI。
这条捕获路径在我们的 provider 里还没移植。

本轮止血（同时省一次 4K pass）：
1. producer：真的拷贝了 UI 才在帧 flags 打 `kFrameHasUi`；
2. consumer：`ring.ui_valid(slot)` 为假时不跑 `hudless_rec`、**完全不 tag HUDLESS**
   （`uiMode=AUTO` 下由库按 backbuffer 插值；UI 参与插值但不产生错帧/垃圾）；
3. 后续要恢复 UI 合成质量，需要移植 UI/HUDless 捕获
   （SL 代理拿 UI 纹理，或在 consumer 侧用“present − hudless”合成 UI）。

**部署**：ctest 38/38；`mgpu_consumer.exe 2f83eda2…` / `xess_mfg_producer.dll 6b9a8276…`。
producer 变了 → 测试前**先关游戏再 03**。

重跑预期：不再有整帧 HUDLESS 伪造，`[tag] fails=0`，插值画面不再出现 UI 区域的
异常；`record` 成本还会下降（少一个 4K pass）。


### 23.6.38 40x3 只有 90 的两层原因：供给实际 36fps + Present 间隔被 vb_est 抬高

输入日志：`_prev_logs_run19/`。
- producer：`acc_p50≈28ms` → **实际输入 ≈36fps**，不是 40（game 限 40，但 4K DLAA 下
  MV+depth 各 33MB/帧的跨卡拷贝把渲染卡压到 36）；
- consumer：`present≈30/s`、`out≈90`；`[perf] outj=9–25ms`；
- `[pres]` 大量 `present=0 have=0`：Present 到点时队列空。

**Present 间隔为什么被抬高**：上一轮把下一批起点算成
`frames × vb_est`。`vb_est` 来自 `GetFrameStatistics`，反映的是面板“当前实际刷新”，
在 VRR 下它会被拉长（≈11ms），乘 3 就是 33ms → 恰好吃掉输入（28ms）→ 30 present/s。

**修复**：批次间隔的目标改成 **实际输入批间隔 EMA**（`batch_interval_ms`），
`frames × 标称 vblank` 只作为**下限**（防超供瞬间同 vblank 塞两批），
并限制在 `[min_gap, 1.5×min_gap]`。`vb_est` 只用于诊断（`[perf] vb=`）。
这样：输入 28ms → Present 28ms → 36×3 ≈ 108；输入恢复 25ms → 40×3=120。

**剩余瓶颈在供给**：4K DLAA 下 MV(R16G16)=33MB + depth(R32)=33MB，
每帧 66MB，36fps ≈ 2.4GB/s，PCIe 带宽 + 渲染卡拷贝把 game 从 40 压到 36。
下一轮 A/B（只改 08 的 set 行）：
```
set "MGPU_MV_PERCENT=75"
set "MGPU_DEPTH_PERCENT=75"
```
（stream_plan 会按比例缩小内容尺寸，消费端上采样回来；画质略降但带宽减半。）
若输入回到 ~40，则 3x 自然 120。

**部署**：ctest 38/38；`mgpu_consumer.exe 57cc29a7…`。


### 23.6.37 真正漏掉的是 `frameRenderTime`（一直喂 0）

输入日志：`[self] … cam_valid=0`、`outj=7–13ms`（Present 间隔 p95−p50），
`[fg] active=0/1` 切换正常、配对 100%、k=3 正确。

对照 SDK：`xefg_swapchain_frame_constant_data_t::frameRenderTime` 的定义是
> “Time that was required to render current frame in milliseconds.”
它是 XeFG pacer 判断“这批 k 帧应该铺到多长时间里”的输入。我们的 consumer
却一直从相机块取它（`make_xefg_constants(cam)`），而 `cam_valid=0` → **每帧都是 0**，
库只能按默认节奏铺帧 → 计数 120 但呈现间隔抖动（outj 7–13ms）。

原版做法（`dynamic_frame/040_cadence.inc:501–664`、`140_frame.inc:234/2039`）：
- `--fg-rt-mode ema|raw|median|quant`：frameRenderTime 来自 **accepted-to-accepted
  的间隔**（即“这一批覆盖的实际时间”）；
- 固定面板 + 固定倍率时**无条件钉成 k×vblank**（v0.1.35/R34），避免 pacer 用测量
  噪声把 k 帧铺歪；
- 1X/MEASURE 不 tag（我们已一致）。

本轮修复：
```cpp
rt_ms = (batch_interval_ms > 1) ? batch_interval_ms      // Present 起点间隔 EMA
                                : (gk * vb_est_ms);       // 冷启动回退 k×当前 vblank
k.frameRenderTime = rt_ms;
```
- `batch_interval_ms` 每次真实 Present 后按 accepted-to-accepted 间隔做 EMA（0.9/0.1）；
- 不再使用相机块的 0 值（cam 仍用于 jitter/mvScale，无效时保持默认）。

**部署**：ctest 38/38；`mgpu_consumer.exe b524df87…`。

重跑判据：`[perf] outj < 2ms`，`present/s≈输入`、`out≈输入×k`；
如果 `outj` 仍大，下一步把 frameRenderTime 直接取 producer 每条记录的
`frame_qpc_ms` 差值（输入侧真实间隔，不含我们自己的等待）。


### 23.6.36 VRR 的正确语义：吸收欠供；FG 批次按“实际 vblank”自然后移

先明确链路目标：
- 游戏限帧只是**不超供**（≤ C/k）；
- 负载波动会**欠供**（输入间隔 > k·vblank）；这由 **VRR/面板拉伸吸收**，
  不该由消费者补重复帧、也不该用固定标称网格硬顶；
- 同时 FG 有自己的节奏：**一次 Present = k 帧，占掉 k 个“当前”vblank**，
  下一批不能在这 k 个 vblank 结束前开始，否则 XeFG 队列重叠 → 计数对但画面顿。

所以正确排程不是“固定 k·标称 vblank 网格”，也不是“来一帧就立刻 Present”，而是：
```
下一批最早起点 = 本批 Present 起点 + framesPresented × 当前 vblank
```
- 当前 vblank 用 `IDXGISwapChain::GetFrameStatistics` 的
  `SyncQPCTime / SyncRefreshCount` 差值测量（**含 VRR 拉伸**），失败回退标称；
- 输入晚到 → 本批整体后移，面板刷新跟着拉长（VRR 吸收），输出仍是 input×k；
- 输入偏快（超供瞬间）→ 下一批被最小间隔挡住，不会同 vblank 塞两批；
- 长时间没输入 → 本拍**跳过**（面板保持上一帧），不补重复帧。

本轮实现：
1. depth-2 预取队列（slot/seq/fid）把 arrival 抖动从 Present 路径里拿掉；
2. Present 成功后按上式设置 `next_present_ms`（用实际 `framesPresented` 与实测 vblank）；
3. 欠供跳过后做 0.5ms 限速重试，避免空转；
4. `[perf] outj=`（Present 间隔 p95−p50）用于判断“顿”是否来自呈现抖动。

> 修正 §23.6.35 的结论：固定标称网格适合“不欠供”的固定刷新场景；VRR 下必须让
> 网格跟输入/面板一起走，否则欠供时相位被钉死，计数 120 但画面一顿一顿。

**部署**：ctest 38/38；`mgpu_consumer.exe f23b301e…`。

重跑判据：
- 60x2：`present/s≈输入(60)`、`out≈120`、`outj<2ms`；
- 40x3：`present/s≈38.6`、`out≈120`、`outj<2ms`；
- 负载抖动时：present 间隔随输入变大（VRR 吸收），但 `outj` 仍小；
- 若 `outj` 大 → 呈现相位仍有问题；若 `present` > 输入周期 → XeFG 4K 插值 GPU 上限。


### 23.6.35 供给侧没问题；问题在 Present 的“网格纪律”（VRR/非 VRR 都适用）

本轮数据：60x2 → present≈输入(≈50)、out 94–107；40x3 → present≈输入(38.6)、out 120，
但**频繁卡顿**；配对 100%，producer `acc_p50` 正常 → **供给侧数据没问题**，
问题在 FG 的呈现节奏。

对照原版（`040_cadence.inc` v0.1.160/162/176 + `160_main` C2.1 presenter）：
- **VRR 也不能用 arrival-driven + sync=1**：真机 0.1.160 的结论是
  “到帧晚 1 个 vblank → 这批少 1 个 vblank” → 输出 120→100→91；
- **sync=0 也不行**：同一 vblank 连提 k 帧，合成器只显示 1 帧 → 持续卡顿
  （M1_mean_vb 2.00→2.22–2.37）；
- 最终形态：**固定 k·vblank 网格 + SyncInterval=1 + 预取队列**：
  内部按网格取“准备好的一批”，没有新输入就**跳过**（VRR 面板保持上一帧），
  绝不补重复帧、也不相位漂移；
- 有 `--df-beat`/`interp-cadence` 处理“输入间隔不是整数 vblank”的分数平均，
  但那是后续优化；本轮先把网格纪律做对。

我们上一版是“到点再等 publication，然后立刻 Present”：
Present 的**起点被 arrival 抖动拖走**，k 帧铺 vblank 的相位随之漂移，
所以 40x3 虽然计数 120，画面却一节一节地顿；60x2 还会因为晚一拍丢掉整批 → 90–100。

本轮修复（consumer）：
1. **depth-2 预取队列**：每个 vblank 把新 publication 收进小队列（只存 slot/seq/fid）；
2. Present **只按固定 k·vblank 网格**取队头；到点没有新输入 → **跳过这一拍**
   （VRR 语义：面板保持上一帧），不再“等待后才 Present”；
3. 网格按 tick 推进（跳过也算一拍），只有落后超过半拍才重锚 → 相位稳定；
4. `[perf]` 增加 `outj=`（Present 间隔 p95−p50），直接量化“卡顿”是否为呈现抖动。

**部署**：ctest 38/38；`mgpu_consumer.exe 00cfb426…`。

重跑判据（关键看 `outj`）：
- 60x2：`present/s ≈ 输入(≈60)`、`out≈120`、`outj < 2ms`；
- 40x3：`present/s ≈ 38.6`、`out≈120`、`outj < 2ms`；
- 若 `outj` 大而 `present` 不大 → 还有相位漂移（把 `[perf]` 发我）；
- 若 `present` 本身 > 输入周期 → GPU 侧（XeFG 4K 插值）不够快，需要降 pass/分辨率。


### 23.6.34 OSD 会不会拖性能？会，但主要成本是 DWM 重组（已压到最小）

结论：OSD 不是 120→80 的原因（那是 `maxInterpolatedFrames`），但它确实会
在**重画的那一拍**制造微卡顿：

1. 每个 OSD 是独立的 `WS_EX_LAYERED|TRANSPARENT|NOACTIVATE|TOOLWINDOW` 窗口，
   `UpdateLayeredWindow` 一次会让 **DWM 重新合成**；原版 `070_osd.inc` 的注释
   就是为此写的：“blitting an identical bitmap forces DWM to recompose …
   shows up as dropped input frames, so skip the redraw when neither the text nor
   its position changed”。
2. 旧实现每 400ms 无条件尝试一次，而文本里含 tag/frames 等累计量 → 基本每次都变，
   实测 2.5 次/秒的 DWM 重组；每次还 `CreateFont/CreateDIBSection`。
3. OSD 重画发生在主循环线程上，`UpdateLayeredWindow` 是同步调用，
   正好落在 Present 附近时会推迟那一拍。

本轮优化（对齐原版思路）：
- 字体按 DPI 缓存（不再每次 CreateFont/DeleteObject）；
- 默认刷新降到 **1000ms**（`MGPU_OSD_MS` 可调 200–5000）；
- 显示值量化：`out` 取整到 5Hz、`pair` 取整到 5% → 稳态下文本不变，
  `osd_needs_redraw` 直接跳过，稳态约 1 次/秒而不是 2.5 次/秒；
- 新增 `MGPU_NO_OSD=1`（04/08 已加行）：完全关掉 OSD 做 A/B。

A/B 方法：同一场景分别跑 `MGPU_NO_OSD=1` 与 `=0`，比较
`[perf] present/wait` 的 p50 与 `[pres]` 的 present 速率；如果差 <1%，
说明 OSD 不是你的瓶颈，继续看 `record`（颜色/MV/上采样）与 `present`（XeFG）。

**部署**：`mgpu_consumer.exe a1e2ef30…`。


### 23.6.33 第十四次运行：按原版“arrival-driven”让 Present 不再漏帧

解锁生效：`[xefg] unlock MFG: interp=3 (up to 4x) ok`、`[pres] frames=3`（k=3 时），
但 present 仍只有输入的 ~85%（k=3：输入38/s、present 30/s；k=2：输入51、present 46），
所以实际输出 = present×frames ≈ 1.7–1.8x，而不是 2x/3x。

对照原版消费者：
- 原版 DF presenter 是 **arrival-driven**：producer 限帧器决定输入节奏，消费者
  **每来一个 publication 就 Present 一次**（sync=1 让 k 帧摊到 k 个 vblank），
  没有“自己再排一个 vblank 网格”；
- 我们这版的 `next_present_ms` 网格在 due 时如果 publication/fence 差一点，
  会退避到下一拍 → 整拍丢输入帧，present 永远追不满输入；present × frames
  就变成 ~0.85×k。

修复：
- due 时若最近 200ms 内还有 publication，就**等它到**（0.25ms 高分辨率轮询，
  上限 1.25 个输入周期），拿到立即 Present；不再退避跳帧。
- `[perf]` 增加 `record=`（= heavy − waitready − present），把剩余成本拆成
  **record（颜色转换/MV-Depth 拷贝/上采样/tag）** 与 **present（XeFG）** 两段。

性能对照要点（原版 vs 我们）：
| 项 | 原版 | 我们 |
|---|---|---|
| Present 时机 | 每个 publication 一次（arrival） | 本次起同（due + 等 publication） |
| Present 同步 | sync=1（k 帧各占 1 vblank） | 同 |
| 输入限帧 | producer 高精度等待 | 同（tick=k·vblank） |
| 颜色 | WGC（可选 add-on 直写 HDR10 共享，`colour_shared` A/B） | WGC→D3D11 共享→D3D12→compute 转换 |
| HUDless | `--fg-ui none` 时不打 | `MGPU_TAG_HUDLESS` 默认 1（每帧多一个 4K pass） |
| MV/Depth | 尺寸不同时重建一次 | 每帧上采样（4K 输出时） |

若新 `[perf]` 里 `record` 仍然大（>4ms），按顺序做 A/B（只改 08 里的 set 行）：
1. `MGPU_TAG_HUDLESS=0` —— 去掉每帧 HUDless 重建；
2. `MGPU_OUT_FOLLOW_RENDER=1` —— 输出=渲染尺寸，跳过 MV/Depth 上采样
   （纯 GPU 成本对照，不是最终形态）。

**部署**：ctest 38/38；`mgpu_consumer.exe 7f7dc5b1…`（fakerFG/producer 不变）。


### 23.6.32 MFG（>2x）解锁：按原版做字节补丁

对照原版：XeSS 的 MFG 不是公开开关，stock `libxess_fg.dll` 在**非 Intel 适配器**上
把 `maxInterpolatedFrames` 夹成 1（2x）。原版 `dynamic_frame`：
- `include/xefg_unlock.h`：6 处 one-byte 补丁（libxess_fg 5 处 + libxell 1 处），
  每个站点“模块归属 + 页属性 + 原始字节”校验、写入后 Flush+回读、失败整体回滚；
- `modules/150_probe_mfg.inc::apply_unlock_mfg()`：在选好消费卡之后、**创建 XeFG
  上下文之前**打补丁；`--unlock-mfg`，默认 `interp=3`（4x 上限）；
- 补丁后 `xefgSwapChainGetProperties` 才报告 >1，`SetNumInterpolatedFrames` 才生效；
- 可选 `xefg_mfg::Install`（ModelPort/ShaderPort）走“真 MFG 模型”，否则保留
  `fg_keep_2x_model`（每帧复用 2x 模型，帧数够但质量不是真 MFG）。

重写版移植：
- 新增 `include/mgpu/fg/xefg_unlock_win.h`（同样的补丁表/校验/回滚）；
- `XessFgBackend::init` 在 `LoadLibrary(libxess_fg)` 之后、`create/init` 之前，
  按 `MGPU_UNLOCK_MFG`（默认开）与 `MGPU_MFG_INTERP`（默认 3）打补丁；
  成功则 `p.maxInterpolatedFrames = interp`，失败自动保持 1（2x）并打印原因；
- `04/08` 已加 `MGPU_UNLOCK_MFG=1` / `MGPU_MFG_INTERP=3`。

⚠ 研究用途：改写商业 DLL 内存可能违反厂商 EULA（同原版 LEGAL 说明）。
本轮只走 `keep2x` 路线：**帧数**是真 3x/4x，质量仍是 2x 模型；真 MFG 模型
（ModelPort/ShaderPort）是后续独立工作。

**部署**：ctest 38/38；`mgpu_consumer.exe b73ea412…` / `fakerFG.dll 0cce5daf…` /
`xess_mfg_producer.dll 7a8acf37…`。fakerFG 也变了 → 测试前**先关游戏再 03**。

重跑判据：`[xefg] unlock MFG: interp=3 (up to 4x) ok` →
`[pres] frames=3`（DLAA/40fps）→ RTSS/OSD ≈120。
若 `unlock MFG failed: fg_..._unexpected_bytes`，说明 DLL 版本与补丁表不匹配
（把 `libxess_fg.dll` 版本/大小发我，需要重新标定 RVAs）。


### 23.6.31 第十二次运行：consumer 起不来 —— `maxInterpolatedFrames=3` 被库拒绝

`c_out.log`：`fg: InitFromSwapChainDesc result=-4` → `fg init failed`（INVALID_ARGUMENT）。
即上一轮把 `max_interpolated` 从 1 改成 3 后，该版本 libxess_fg 只接受
**1 或 `XEFG_SWAPCHAIN_USE_MAX_SUPPORTED_INTERPOLATED_FRAMES`**，显式 3 直接失败。

修复：
- `fd.max_interpolated = 0xFFFFFFFFu`（USE_MAX_SUPPORTED，让库自报上限）；
- 后端在 `initdesc` 返回 `-4` 时自动回退到 `1`（2x）并打印
  `fg: maxInterpolatedFrames=%u rejected -> retry with 1`，
  任何情况下 consumer 都能起来；真实上限看 `[pres] frames`。

**部署**：ctest 38/38；
`mgpu_consumer.exe 35adde4a…` / `fakerFG.dll 6f589cc4…`（游戏目录三份别名同 hash）/
`xess_mfg_producer.dll 7a8acf37…`。**fakerFG 变了，测试前要先关游戏再 03 启动。**


### 23.6.30 第十一次运行：OSD 说 120、RTSS 只有 80 —— init 把插帧上限锁成 2x

输入日志：`_prev_logs_run11/`。`[ctrl] k=3 w≈24–26ms tick=25000us`（k 已正确），
`[pres] frames=2`，present≈40/s，metrics `out=40`；OSD 用 `present_hz × k` 算出 120，
但库实际每次只输出 **2** 帧 → 40×2 = **80**，与 RTSS 一致。

**根因**：`XessFgInitDesc.max_interpolated` 在 consumer 里写死 `1`，
init 时传给 `xefg_swapchain_d3d12_init_params_t.maxInterpolatedFrames`。
k=3 时 `SetNumInterpolatedFrames(2)` 被库按上限夹回 1 → 每次 Present 只出 2 帧。
（`[pres] framesPresented` 就是库的“本次实际送出帧数”，一直是 2。）

**修复**
1. `fd.max_interpolated = 3`（= kmax-1 = 4x 上限），让 k=2/3/4 的 `SetInterp(k-1)` 生效；
2. OSD/metrics 的 `out_hz` 改为 **`present_hz × framesPresented`**（用库返回值），
   不再用 `k` 假设 —— 以后 OSD 不会再说谎；
3. JSONL 的 `k/tick_us` 也改用已发布 `pace.k`（MEASURE 显示 1）。

**部署**：`_build_once.bat` → ctest 38/38；`mgpu_consumer.exe 1ac86aea…`。

重跑判据：DLAA/40fps 下 `[pres] frames=3`、present≈40/s、OSD/JSONL `out≈120`，
RTSS 也应显示 120。若 `frames` 仍是 2，说明该卡/该库版本对该配置拒绝 3x
（那就要回到 k=2 + 60fps 输入，而不是靠公式硬抬）。


### 23.6.29 第十次运行（22:50 前）：MEASURE 必须与 1X 完全同形态

用户指出：测量态的**呈现侧**应当和 1X 一样（不插帧、不打 tag、不 tag/不限帧），
测量完成进入 RUN 后才开启 FG + 限帧。原实现只在 `pace.k` 上做到（MEASURE 发布
k=1 → 生产者限帧器不 engage），但 consumer 仍按 RUN 打 tag / `SetEnabled(1)`，
XeFG 在测量窗口里继续插帧，测到的 `w` 不是“纯 1X”下的值。

修复（`consumer_main_win.cpp`）：
- 新语义：`fg_active = (pace.state == RUN) && !want_1x`；
- `fg_active` 变化时 `SetEnabled(fg_active)` 并打印 `[fg] active=… state=… want_1x=…`；
- `fg_frame = have && fg_active`：MEASURE/1X 一律**不打 tag、不 tag MV/Depth/HUDless**；
- `want_draw = have || (!fg_active && colour_new)`：MEASURE/1X 只把 WGC 真实颜色
  `convert → backbuffer copy → Present`；
- 回 MEASURE/1X 时重置 `next_present_ms`（Present 回到输入帧率网格）；
- OSD：`k` 用已发布 `pace.k`，`S=M` 时 `out` 不再乘 k；
- 生产者侧不变：MEASURE 发布 `k=1`，限帧器只在 RUN engage → 测量期间游戏自由跑。

配合 §23.6.28：40fps + DLAA 时测量结束得到 `w≈25ms` → `k=3`，
RUN 后 `SetEnabled(1)`、`tick=25000us`、40×3=120。

**部署**：`_build_once.bat` → ctest 38/38；`mgpu_consumer.exe c93d1a55…`。

重跑判据：进入场景时先看到 `[fg] active=0 state=1 want_1x=0`（测量期 1X 形态），
测量完成后 `[fg] active=1 state=0`；中间 `producer xm:` 在 MEASURE 期间
`engage=0`、RUN 后 `tick=k·8.333ms`。


### 23.6.28 第九次运行（22:42–22:44）：DLAA 40fps 下 k=2（应为 3）+ 档位切换要自动重排

输入日志：`_prev_logs_run9/`（`[ctrl] k=2 w≈2.5–3.3ms`，
producer `cap work_p50≈2.5–3.1ms`，`xm acc_p50≈24–26ms = 40fps`）。

**问题 1：k 总停在 2**
原版 `w` 的 begin 标记挂在游戏的 **ExecuteCommandLists（帧开始）**，
`work = endw - begin ≈ 游戏帧间隔`（40fps → 25ms → `k=ceil(0.85·120·0.025)=3`）。
重写版把 begin 放在 **DLSS-SR Evaluate**（帧尾附近），`work` 只有 ~3ms →
`k=ceil(0.85·120·0.003)=1` → clamp 到 kmin=2。
修复：`api_submit_frame` 的 `begin_us` 改为**上一帧 present_us**（≈原版帧首），
`work` 恢复为帧间隔。40fps/W≈25ms 时 k=3、tick=25000us、40×3=120。

**问题 2：档位切换需要自动重排（原版兼容）**
上一轮为防崩溃改成“切档位后停发”，代价是必须重启 consumer。现在改为：
1. producer 增加固定名 `kAnchorName` 的小映射 `XmAnchor{generation,data_name,width,height}`；
   数据映射名带 generation（`Local\mgpu_xessmfg_v1_g<N>`）；
2. 尺寸/格式变化时：异步线程释放旧堆/槽/映射 → 按新尺寸重建 → 写 anchor（generation 最后写）；
3. consumer 每秒轮询 anchor；generation 变化 → `shutdown()` + 按新 `data_name` 重新 `init`
   （重建 mv/depth 本地纹理、fence 视图），并 `size_event` 回 MEASURE；
4. 重建期间 producer 停发记录 → consumer 自动 1X（真实帧照常上屏），不会越界拷贝；
   provider 的 `copy_common` 尺寸校验仍保留（崩溃保险）。

**部署**：Windows `_build_once.bat` → ctest 38/38；
`mgpu_consumer.exe 66661302…` / `fakerFG.dll 0370a8c1…` / `xess_mfg_producer.dll 7a8acf37…`。

重跑判据：
- DLAA/40fps：`[ctrl] state=0 k=3 w≈25ms tick=25000us`，producer `tick=25000 engage=1`，
  `out≈120`；
- 切档位：producer 打 `record: render size changed … re-layout slots`，
  consumer 打 `[xm] re-layout: consumer reopened mapping`，随后 `k` 按新 w 重算；
  游戏不崩、不需要重启 consumer。


### 23.6.27 第八次运行（22:35–22:36）：自旋刷日志 + DLSS 档位切换崩溃

输入日志：`_prev_logs_run8/`（c_out 18.7MB、metrics 50.5MB —— 本身就说明异常）。

**问题 1：无声自旋 + 刷日志（本轮新引入）**
`next_present_ms` 到点但没东西可呈现时没有回退，而主循环又改成
`vb_due || pr_due` 进入 → 每轮都不等（`wait=0`），以 ~500 kHz 空转：
`[perf] … n=626550…976800`，同时 `[self]/[pres]/metric` 仍是“每 N 次进入打印”，
于是 1 分钟写了 18MB 文本 + 50MB JSONL，白烧一个核，也会拖垮游戏。
修复：
- 到点但没 Present 时退避：有 publication 期望 → 0.75ms 后重试；否则一个 vblank；
- `[ctrl]` 改 **250ms 墙钟**、`[self]/[pres]/[tag]/metric` 改 **1s 墙钟**，
  不再按进入次数打印。

**问题 2：切换 DLSS 档位 → 游戏崩溃（根因不在消费者）**
CP2077 改 DLSS 档位会改**渲染分辨率**。producer 的 16 槽是按首帧尺寸
（2560x1440）放置的；`api_submit_frame` 里发现尺寸变了却仍用新尺寸做
`CopyTextureRegion` 到旧尺寸槽 → D3D12 设备移除（发生在游戏进程）→ 游戏崩溃。
修复：
- `api_submit_frame`：`rw/rh/format != g_slw/g_slh/g_hmvf` 时**停止发布**，
  打一行 `record: render size changed … restart consumer`，绝不越界拷贝；
- CMD_OPEN 拷贝再夹一层 `min(content, slot)` 保险；
- provider 的 `copy_common` 增加尺寸/格式校验（DLSS-G OutputReal 尺寸变化时跳过）。
行为：切档位后 consumer 自动回 1X（真实帧照常上屏，不崩），
**要恢复 FG 需要重启 consumer**（槽重排后重新接线）。

**问题 3：120 的唤醒点**
主循环进入条件改为 `vb_due || pr_due`，唤醒点 `min(next_vb, next_present_ms)`，
Present 网格 = `k × vblank`；预期 Present ≈16.7ms、60 次/s → 屏幕 120。

**部署**：Windows `_build_once.bat` → ctest 38/38；
`mgpu_consumer.exe 0f436ed4…` / `fakerFG.dll 0370a8c1…` / `xess_mfg_producer.dll b1e7bdf4…`。


### 23.6.26 第七次运行（22:29–22:31）对照原版：问题在“唤醒点”而不是 Present 本身

输入日志：`_prev_logs_run7/`（pres 42/s，`present≈12–13ms`，`loop≈19ms`，pair 100%）。

**对照原版（`dynamic_frame`）结论**
- `140_frame.inc:2145` 原文：`Present(1,0) blocked for ~31 ms here … The guide uses
  sync interval 0, and XeSS-FG does its own pacing anyway.`
- 但 `040_cadence.inc:1741`（v0.1.176）又写明：**sync=0 会让同一 vblank 连提两帧、
  合成器只显示一帧**（M1_mean_vb 从 2.00 变 2.22–2.37）；所以锁帧/VRR 路径用
  **sync=1**，让 k 帧各占一个 vblank。也就是说 **Present 阻塞 ~16.7ms 是设计行为**，
  一批 = k 个 vblank，Present 频率就是**输入频率**（60/s）。
- 原版能到 120 的关键不是 Present 参数，而是它的 **DF presenter 是 arrival/输入
  驱动**：唤醒点是“下一批/下一次 arrival”，不是面板 vblank 网格。

**重写版这轮的问题**
`Present` 阻塞 12–16ms 后，代码把 `next_vb` 重锚到 `t + 8.33ms`，而主循环只在
`t >= next_vb` 时进入；于是下一次尝试被推迟到 25ms → Present 40/s → 输出 ~80。
短等逻辑也帮不上，因为根本没在 16.67ms 时被唤醒。

**修复**
1. 主循环进入条件改为 `vb_due || pr_due`（Present 到点就进，不等 vblank 网格）；
2. 唤醒点 = `min(next_vb, next_present_ms)`；
3. Present 网格 = `k × vblank`（RUN），到点但 publication 差一点时用 0.25ms
   高分辨率短等（≤0.6 周期），拿到就立刻 Present。

**部署**：Windows `_build_once.bat` → ctest 38/38；已部署
`mgpu_consumer.exe` sha256 `904e14f4…`。

重跑判据：`[perf] loop≈16.7ms present≈16.5ms waitready≈0`、
`frames_present≈60/s`、OSD `out≈120 Hz`、`[pres] frames=2 res=0`。
若仍 <60 Present/s，则 `present` 会 >16.7ms —— 那是 4K 插值 GPU 成本，
用 `MGPU_OUT_FOLLOW_RENDER=1` 做 1440p 对照即可分离。


### 23.6.25 第六次运行（22:24–22:26）：Present 按面板网格排程，把 x2 输出压到 ~90

输入日志：`_prev_logs_run6/`（90 个窗口 / 101 s）。

**数据（新 `[perf]` 已能直接归因）**
- `wait≈0.5ms`、`waitready≈0.01ms` → 计时器与 fence 都不是瓶颈；
- **`present≈13–21ms`（几乎等于 heavy）** → 瓶颈就是 `xefgSwapChainPresent` 本身
  （XeFG 要等它插出的 k 帧被 GPU/显示消费）；
- `frames_present ≈40–50/s`、`out_hz≈45–53`；`frames_in≈50–58/s`。

**根因**：consumer 的 Present 仍排在**面板 120Hz 网格**上（`next_vb += 8.33ms`）。
一次 Present 阻塞 ~16ms 之后，代码又等到下一个 8.33ms 网格点才做下一帧 →
Present 实际只有 ~43/s；而 XeFG 每次 Present 输出 k=2 帧 →
屏幕 ≈86 帧，用户看到的就是“不是 120”。
正确排程是**输入帧率**：`period = C/k = 16.67ms`（k=2、C=120），
Present 60 次/s × 每次 2 帧 = 120。

**修复**
1. 新增 `next_present_ms`：`period = vb_ms * k`（仅 RUN 且 k>1）；
   只有 `t >= next_present_ms` 才 `ring.acquire()` + 走重活，避免“拿到了 publication
   却因为还没到网格点而白白 consume 掉”。
2. Present 网格**只在真的 Present 成功后推进**；到点但还没有 ready publication 时，
   下一拍（8.3ms 后）再试，不跳过一个输入帧、不 burst。

**部署**：Windows `_build_once.bat` → ctest 38/38；已部署
`mgpu_consumer.exe` sha256 `2c100f1a…`。

重跑判据：`[perf] present≈16.6ms`、`frames_present≈60/s`、`out_hz≈120`；
若 `present` 仍 >16.6ms，则是 4K 插值的 GPU 成本（可先用
`MGPU_OUT_FOLLOW_RENDER=1` 做 1440p 输出对照，确认是否纯 GPU 带宽/算力）。


### 23.6.24 第五次运行（22:18–22:20）：配对率 70% 是两口锅（窗口口径 + fence 阻塞）

输入日志：`_prev_logs_run5/`（93 个窗口 / 109 s）。

**数据**
- `[perf]` 已经能区分：**wait≈0.5ms（高分辨率计时器生效）**，但
  `heavy≈10–22ms` → `loop≈17–30ms`；
- `pair_exact_pct` 100% → 70%：`pair_exact` 在 24–54 s 之间**完全冻结**（1305），
  同时 `pair_noslot` 猛涨 —— 那一段 `head` 不增长（菜单/加载无 publication），
  WGC 仍在出帧，于是每一帧都被记成 noslot；
- 游戏内 `frames_in≈50/s`、`frames_present≈40/s`。

**两个根因**
1. **fence 阻塞**：`XmConsumer::acquire()` 只按 `frame_key` 取“最新已发布”槽，
   而 mode2 的 `published` 写在 `Signal` 之后；槽 fence 往往还没完成，
   于是紧随其后的 `wait_ready()` 一直等到游戏队列跑完 —— 这是 heavy 10–22 ms 的来源。
2. **配对率口径**：OSD/JSONL 用的是“累计 exact / 累计 captured”，把菜单期
   （根本没有 publication）也算进分母，所以游戏里看起来只有 ~70%。

**修复**
1. `acquire()` 只选 **fence 已完成**（`GetCompletedValue() >= published`）的槽；
   没有就本拍 `have=false`（不阻塞、不推进 `last_`），下一拍再看。
   `wait_ready()` 仍保留作为兜底，但正常路径已经是“零等待”。
2. `[perf]` 拆成 `waitready / present` 两段，直接定位剩余 heavy。
3. OSD 与 JSONL 的 `pair%` 改成**窗口内**（OSD 400ms / JSONL 60-vblank 窗口）
   `Δexact/Δcaptured`，不再被菜单期污染。

**部署**：Windows `_build_once.bat` → ctest 38/38；`_deploy_once.bat` 已部署
`mgpu_consumer.exe` sha256 `41f68933…`。

重跑判据：`[perf] heavy≈3–6ms waitready≈0–0.5ms present≈?`、`loop≈8–16ms`、
`frames_in≈60/s`、RUN 内 `pair%≈95–100`；若 `present` 占大头，那就是 XeFG 库内
pacer/呈现成本，下一步单独处理。


### 23.6.23 第四次运行（22:08–22:10）：主循环被 ms 级等待卡在 ~53Hz

输入日志：`_prev_logs_run4/`（`c_out.log` 658 行，consumer 153 s / 135 个 60-vblank 窗口）。

**数据**
- 135 个 metric 行 / 153 s → 每 60 个 vblank 花了 1.13 s → **主循环 ≈53 Hz**；
- `frames_present = 5632/153 s ≈ 37/s`，`out_hz 38–53`，`frames_in ≈45–50/s`；
- 但 GPU 侧只有 2–4 ms（`copy_wait_p50=4096us`、producer `work_p50≈2–4ms`），
  说明时间不是花在渲染，而是花在**等待**。

**根因（用户判断正确）**：主循环末段仍是 `Sleep(d-1)` 的 ms 级等待。
即使调了 `timeBeginPeriod(1)`，`Sleep` 的粒度仍可能被系统合并到 ~15.6 ms：
本拍 8.33 ms 的目标 + 3 ms 的粗睡实际睡 15.6 ms → 每轮 ~19 ms → 53 Hz。
它同时导致 WGC 每 10 帧丢 1–2 帧（`pair_noslot` 缓慢累积、`pair%` 100→76）。

**修复**
1. `HiResWait`：`CreateWaitableTimerExW(CREATE_WAITABLE_TIMER_HIGH_RESOLUTION)`
   + QPC 计算剩余时间，>0.6 ms 用 100 ns 计时器（提前 0.2 ms 醒），末段
   `YieldProcessor` 自旋；不再使用 ms 级 Sleep。
2. 新增 `[perf] loop=… heavy=… wait=… n=…`（每 2 s），直接看时间花在哪。
3. 4K WGC 回读探针（`probe_mean`：CreateTexture+Copy+Map，每 120 帧一次）
   改为默认关闭，需 `MGPU_WGC_PROBE=1` 才采样——它本身会造成周期性卡顿。

**部署**：Windows `_build_once.bat` → ctest 38/38；`_deploy_once.bat` 已部署
`mgpu_consumer.exe` sha256 `ba8e0016…`（含 `[perf]` 与高分辨率等待）。

重跑判据：`[perf] loop≈8.3ms heavy≈4ms wait≈4ms`、`frames_in≈60/s`、
`out_hz≈120`、`pair_exact_pct` 回到 ~100、`pair_noslot` 基本不动。


### 23.6.22 第三次运行（22:04–22:05）：进入开始界面时叠加层“卡死”

输入日志：`_prev_logs_run3/`。

**现象**：游戏准备进入开始界面时，叠加窗口停在最后一帧。

**日志事实**
- `[self] head=1718 … acq_ok=0 none=60` 从某一刻起一直重复：**producer 不再发布**
  （开始界面/加载期没有 DLSS-SR Evaluate，`head` 冻结是预期的）；
- 同一段里 WGC 仍在出帧（`cap=17..32`、`wgc_mean≈96`），说明游戏还在画，只是我们没上屏；
- `[pres] … have=0` 且 **没有 `[gate]/[1x]` 行**：`want_1x` 一直为 0，
  `state=0 (RUN)`；上一轮把重活限制成 `have || (want_1x && colour_new)` 后，
  这里 `have=0`、`want_1x=0` → `can_draw=false` → 完全不 Present → 叠加窗口冻结。

**根因**：`want_1x` 只看了 producer 的 `fg_enabled`，没有把“**没有新 publication**”
算进 1X 条件（18.3 的 `want_1x` 本来就包含“配对/FG 可用性”）。

**修复**
1. 新增 `last_pub_ms`；`want_1x = force_1x || gate_1x || (t - last_pub_ms > 250ms)`。
   菜单/开始界面/加载期自动回 1X：`fg.set_enabled(false)`，用 WGC 真实帧按 60Hz 上屏；
   一旦 publication 恢复，250ms 条件消失 → 按 FSM 去抖回 MEASURE/RUN。
2. 1X 路径**不再碰 MV/Depth/HUDless**：`ring.copy_to_local`、barrier、上采样、hudless、
   tag 全部只在 `fg_frame` 时执行，菜单期只做 `colour.convert → backbuffer copy → Present`。
3. `[pres]` 打印改为 `present=%d … want_1x=%d`，不再把“没 Present”也打印成 `have=0` 的旧状态。

验证：Windows `_build_once.bat` → ctest 38/38；`_deploy_once.bat` 已部署
`mgpu_consumer.exe` sha256 `5e47407e…`（含 `no_pub` 1X 兜底与新的 `[pres]` 行）。


### 23.6.21 第二次运行（21:54–21:55）：consumer 退出时崩在 libxess_fg

输入日志：`_prev_logs_run2/`（`c_out.log` 236 行 + JSONL 40 行 / 72 s）。

**正常运行段**
- 新 OSD 口径工作：`[ctrl] state=1→0`、`refresh_hz=120`、`tick_us=16666` 进 JSONL；
- Present 节奏仍偏低：`frames_present=2400/72s ≈ 33/s`，`out_hz 37–60`；
- `[pres]` 在 `have=0` 时仍 `res=-12`（MISMATCH_INPUT_RESOURCES）成片出现。

**根因**
1. `can_draw` 用的是 `have || colour.sink`：没有新 publication 时仍然每拍走
   4K `colour.convert` + `Present`，但没有 `tag_constants/set_present_id/backbuffer tag`
   → XeFG 以 `-12` 跳过插值；同时每拍都做 4K 转换把循环压到 ~30 Hz。
2. 退出：`[input] the game window disappeared -> exiting` 之后，进程在
   `libxess_fg.dll` 内崩溃（Windows 事件 1000，`0xc0000005` @ `libxess_fg+0x220894`，
   模块名显示 `_unloaded`）。即析构时 `FreeLibrary(libxess_fg)` 触发
   DllMain detach/后台线程访问越界。游戏本体没有崩溃记录。

**修复**
1. 重活只在 `have || (want_1x && colour_new)` 时执行（`colour_new` 由 WGC 新帧置位）；
   `have=0` 且 FG 开时不再 Present → 不再有 `-12`，循环回到“轻量 120 Hz 调度、
   ~60 Hz Present”。
2. OSD `out` 按“Present 次数 × RUN 时 k”显示（60 × 2 = 120）；
   `[ctrl]` 的 tick 改为 `k × period`（16666us），不再误显示 8333。
3. 退出：
   - `XessFgBackend::shutdown()` 先 `SetEnabled(0)` 再 destroy，并**不再
     `FreeLibrary(libxess_fg)`**（进程随后结束，保持加载态）；
   - `game_gone` 路径打印 `[exit] game window gone -> hard exit` 后 `_Exit(0)`，
     跳过 XeFG 析构；正常关 consumer 窗口时先等队列 fence 2 s 再 `shutdown()`。

验证：Windows `_build_once.bat` → ctest 38/38；`_deploy_once.bat` 已部署
`mgpu_consumer.exe` sha256 `19695cb4…`（含 `[exit] … hard exit` 与
`timeBeginPeriod`）。


### 23.6.20 首跑日志分析（2026-12-04 21:39–21:41）：三态是好的，OSD/节拍在骗人

输入日志：`_prev_logs_20261204_run1/`（`mgpu_consumer_metrics.jsonl` 104 行 / 148 s，
`xess_mfg_producer.log` 148 条 xm 行，`fakerFG.log` 正常注入）。

**结论 1：三态/限帧是对的。** producer 的 `xm:` 行从
`tick=0 engage=0`（MEASURE/1X 豁免）切到 `tick=16667 engage=1`
（RUN：k=2、C=120 → 输入 60 fps），且之后 `acc_p50=16667 acc_p90=16672`。
即 consumer 确实经历了 `1X/MEASURE → RUN` 并在 RUN 发布 `k=2`。

**结论 2：consumer 主循环只有 ~48–50 Hz。** 证据：
`frames_in` 总速率 7201/148 s = **48.0/s**（游戏发布 60/s → WGC 每 10 帧丢 1–2 帧），
`out_hz` 在 37–60 之间漂移。根因：主循环结尾 `Sleep(1)` 在默认 15.6 ms 时钟粒度下
实际睡 15.6 ms；且每轮只推进一个 vblank，迟到后永不重锚。
这同时解释了 `pair_noslot` 的成片增长（时间配对窗口 3×40 ms 被拉长）。

**结论 3：OSD 自己的算法错，不是控制错。**
- `pair %` = 累计 `exact` ÷ **每 60 帧清零的 `diag_cap`** → 会显示几百上千 %；
- `out Hz` 统计的是“循环迭代间隔”，不是真实 Present 间隔；
- OSD 的 k 显示内部 `gk`，MEASURE/1X 期间仍显示 2；状态没显示；
- JSONL 的 `pace_state/k/refresh_hz/tick_us/pair_exact_pct/frames_present` 根本没填。

**本轮修复（consumer）**
1. `timeBeginPeriod(1)` + 主循环末尾高精度等待（粗睡到 ~1 ms 前、末段 `Sleep(0)`）+
   `next_vb += 1000/C` 且迟到 `next_vb = t + vblank`（I6：不 burst）；
2. `out_stats` 只在**真实 Present 成功**时记录；`present_ct` 单独计数；
3. OSD：`pair% = exact/captured`；`out Hz` 来自 Present；显示 `k` 用已发布 `pace.k`，
   并加三态字母 `S=R/M/1X`；行格式
   `MGPU k=2 S=R out 120 Hz pair 100% tag ok/fail res=0 f=…`；
4. FSM 输入修正：`cin.want_1x = want_1x`（含 `MGPU_FORCE_1X`）、
   `size_event_pending` 首拍为 true（启动立即 MEASURE）；
5. JSONL 补 `pace_state/k/refresh_hz/tick_us/pair_exact_pct`，`frames_present` 用真实
   Present 计数；`pair_exact_pct` 改由 `Counters` 提供（旧实现用 `pair_latency` 恒 0）；
6. 新增 `08_run_consumer_capture.bat`（stdout → `logs\c_out.log`，便于复盘）。

验证：Windows 侧 `_build_once.bat` → ctest **38/38**；`_deploy_once.bat` 已重新部署
（`mgpu_consumer.exe` sha256 `cd5d348d…`，含 `timeBeginPeriod` 与新的 OSD 宽字符串）。

重跑判据（S0）：
`frames_in` 速率 ≈ 60/s、`out_hz ≈ 120`、`pair_exact_pct ≈ 100`、`pair_noslot` 基本不动、
`[ctrl]` 只在进出菜单时出现 state 变化，`acc_p50≈16667µs`。

### 23.6.19 本轮构建/部署（2026-12-04 21:34，代理执行）

环境同 23.6：VS2022 BuildTools 14.44 + VS 自带 cmake + Windows Kits `fxc`；游戏路径已确认为
`E:\SteamLibrary\steamapps\common\Cyberpunk 2077\bin\x64`，执行部署时游戏未运行。

```text
harness 重新生成: bash scripts/testharness/gen_trackb_harness.sh /mnt/e/mgpu_trackb_test
  同步源码（含 include/mgpu/shell/overlay_input.h、tests/test_overlay_input.cpp）
  + 重新生成 00~07/_build_once/env_setup（CRLF；.bat 全英文）
01 等价 _build_once.bat: configure + build + ctest -> 100% tests passed, 38/38
  build/Release: fakerFG.dll(81408) / xess_mfg_producer.dll(65536) / mgpu_consumer.exe(130560)
02 等价 _deploy_once.bat: 备份已有文件 -> 放别名 + producer + shaders*.cso -> mgpu.ini / manifest.txt
校验（sha256 前 16）:
  fakerFG.dll           787ce876ea13b8c2  ; dxgi.dll = nvngx_dlssg.dll = fakerFG.dll = 同一份
  xess_mfg_producer.dll 80e8feddfd8359d3  ; game dir 与 bin 一致
  mgpu_consumer.exe     0df8f29ff223692c
  shaders/ 7 个 cso 已在游戏目录
旧运行日志已归档到 E:\mgpu_trackb_test\_prev_logs_20261204\，logs\ 只留本次 build.log
```

本轮新增可测项（用户按 23.3 跑 S0/S4 时顺带验证）：

| 场景 | 操作 | 判据 |
|---|---|---|
| 输入穿透 | 默认 04（`MGPU_RELAY_INPUT=0`）→ 用鼠标开游戏地图/菜单 | 菜单可点；consumer 无 `[input] WARNING ... NOT passed through` |
| 焦点 | 点桌面再回游戏；Alt+Tab 离开再回来 | 前台回到游戏；consumer 最多一次 `foreground was our window ... returning focus`，不刷屏 |
| OSD | 观察左上角单行 | 位于游戏客户区左上角 +8dp；文本不变时**不**每 400ms 闪 |
| 样式自愈 | 运行中改变窗口/切分辨率（若支持） | 出现一次 `overlay lost its ex-style -> re-applied` 后点击仍正常 |
| 退出 | 关游戏 | consumer 打印 `the game window disappeared -> exiting` 并退出 |
| 三态 | 进菜单（FG 门控）→ 回场景 | `[ctrl]` 在 state=2 ↔ 1 ↔ 0 之间按事件变化；回场景后 k 稳定、`acc_p50≈tick` |

回退开关（都在 04 里改 set 行）：`MGPU_RELAY_INPUT=1`（穿透失效时）、
`MGPU_OVERLAY_HIDDEN=1`（隔离叠加层）、`MGPU_OVERLAY_LAYERED=1`（layered A/B，VRR 会失效）、
`MGPU_OSD_CORNER=bottom`。

## 23.8 P1 producer credit（26 §26.5）的跑法与判据

> 目的：在**不改 v1 consumer** 的前提下，验证“生产者领先量 < in_flight_max”这条背压
> 能把 `acq` 拉回到 `pub`（26_CONSUMER_V2 §26.11 P1 的验收）。

| 开关 | 值 | 谁读 | 作用 |
|---|---|---|---|
| `MGPU_CREDIT` | `1`（默认 0） | producer + consumer | 两侧都开才生效；缺一侧 = free-run（`credit: live=0`） |
| `MGPU_INFLIGHT` | `0`=自动 / `2`..`6` | producer | 钉死 in_flight_max（对照实验） |
| `MGPU_ACQUIRE_FIFO` | `0`=取最新（v1）/ `1`=取最旧 | consumer | **P2 `acquire_next()` 预览**：按 key 递增取，`jmp` 归零，`acq==pub` 才可能成立 |

跑法：`01_build` → `02_deploy` → **`03b_run_game_credit.bat`**（= 03 + `MGPU_CREDIT=1`）→
读档 → **`23_run_credit.bat`** → 45~60s → **`24_credit_report.bat`**（自动 PASS/FAIL）。
`03b` / `23` 都可传一个参数当 k（`03b_run_game_credit.bat 3` = 40x3 场景，两侧必须一致）。
对照：同一场景再跑一次 `10_run_consumer_grid.bat`（不带 credit），
然后 `24_credit_report.bat c_grid_out.log` 用同一套指标看差别。

判据（一次跑完就能判断对错；**2026-12-05 实测校准**）：

| 位置 | 期望 | 说明 |
|---|---|---|
| producer log `credit: live=1` | 两侧都开 | `live=0` 说明 consumer 没开/没连上 |
| producer log `inflight=` | k=2 稳态 2~4 | `MGPU_INFLIGHT` 改动应立即反映 |
| producer log `lead=` | **<= inflight+1 且不随时间增长** | ★ P1 的核心验收（实测 2~4） |
| producer log `stall=` | 整轮 <=4 | 50ms 超时次数（实测 2） |
| producer log `meta_skip=` | 稳态不增长 | 无数据帧被抑制的次数 |
| producer log `link=` | 初始 35ms，稳定后 8~25ms（实测 16~24ms） | pub->呈现的往返 |
| consumer `[stall] pub+>=3` | <=2 次（基线 8 次/轮） | 突发间隔 |
| consumer `[rate] acq=/pub=` | `MGPU_ACQUIRE_FIFO=0` 时差 11~17/s 是 v1 上限；`=1` 时应接近 0 | 差值是“取最新”跳过的帧；`[rate] jmp=` 直接给出每秒跳过数 |
| JSONL | `credit_stall/credit_waits/credit_inflight/credit_wait_us` 四键出现（缺 = 老构建） | |

常见异常：

- `credit: live=0` 且 `stall=0`：consumer 没设 `MGPU_CREDIT=1`（或连的是旧 consumer 二进制）→
  闸门自动 free-run，行为与 v1 完全一致。
- `lead` 随时间单调涨（如 52 -> 119 -> 192）：闸门有路径没生效（历史上是 mode 2 的无数据帧
  绕过 credit，已于 2026-12-05 修）；若仍复现请回传 `xess_mfg_producer.log`。
- `acq` 比 `pub` 少 10~20/s 但 `lead` 稳在窗口内：这是 v1 取最新 publication 的**已知上限**
  （26.14-2）。不要调参数，直接进 P2 的 `acquire_next()`；`MGPU_INFLIGHT=2` 只影响窗口，
  解决不了被跳过的那几帧。
- `stall` 每秒都 >0：`MGPU_INFLIGHT` 设 2 再试；仍不行说明消费端本身慢（present 阻塞），
  只能等 P2/P3 的双线程。
- `acq > pub`：不可能，出现就是 `pub` 差分窗口跨了会话重置（看 `[xm] re-layout` 行）。

## 23.9 P1/P2 测试规划（双击即跑的 5 个脚本）

> 目标：用 4 个单变量场景把“闸门是否生效”“差距是否全部来自取最新”“换档是否安全”
> 一次跑清楚。每个场景**一次全新的游戏启动**（`MGPU_*` env 只在启动时生效），
> 脚本会拒绝在游戏运行时启动；每场景默认 60s；同一存档/站立不动/同分辨率。

| # | 双击这个 | 场景 | 目的 | 通过判据 |
|---|---|---|---|---|
| T1 | `30_t1_credit_newest.bat` | 60x2 · credit=1 · newest | 最快确认链路+闸门 | producer `lead` 2~4 且不涨、`stall`<=4、`[stall] pub+>=3`<=2 |
| T2 | `31_t2_credit_fifo.bat` | 60x2 · credit=1 · fifo | **只做记录**：v1 上 FIFO 更差（present 5→14ms、loop 20.7ms、link 283ms、gap 不变） | 预期 `jmp`≈11、`gap`≈11、`present`≈14ms（比 T1 差）—— 结论：v1 不开 FIFO |
| T0 | `29_t0_baseline_newest.bat` | 60x2 · credit=0 · newest | 回归基线（证明默认行为没变/问题仍在） | `lead` 单调上涨、`stallBig` 多次 |
| T3 | `32_t3_credit_fifo_k3.bat` | 40x3 · credit=1 · fifo | 换档是否仍不跳步 | `ps`≈40、`D`≈25ms、`jmp`≈0、窗口仍成立 |
| AB | `33_credit_ab.bat` | — | 汇总 4 个场景成一张表 + 逐行判定 | T2 应出现 `gap~0 / jmp~0 / window OK` |

推荐顺序：**T1 → T0 → T3 → (可选 T2) → 33**。
2026-12-05 实测结论：T1 窗口生效（lead 2~4）；T2（FIFO）在 v1 上更差，不要开；
T3 曾因“1X 不 ack + 无看门狗”把游戏钉在 12Hz —— 已修（看门狗 1/2 + 1X 也推进 credit），
**T3 必须复跑**确认游戏能恢复。额外验证：跑到一半直接关掉 consumer 窗口，游戏应在
200ms 内回到自身帧率（producer 日志出现 `credit: consumer silent ... -> free-run`）。

每个场景脚本自动完成：启动游戏（带该场景 env）→ 等你读档后按任意键 → 采集 N 秒 →
杀掉 consumer → 归档 producer 日志 → 打印并保存 `logs\scn_<name>_summary.txt`。

辅助开关（命令行附加，不是必须）：

| 开关 | 用法 | 作用 |
|---|---|---|
| `MGPU_SCN_SKIP_GAME` | 先 `set "MGPU_SCN_SKIP_GAME=1"` 再跑场景 | 游戏已在跑（env 已对）时跳过重启 |
| arg6=`dry` | `_scn_run.bat t1 1 0 2 60 dry` | 只打印计划，不启动任何东西 |

回传：`logs\scn_*_summary.txt` + `07_collect.bat` 产出的 `diag_*.zip`。

## 23.10 4K 能力表（2026-12-05 实测，consumer v2）

| 配置 | 渲染 | 游戏 fps | ps | present | out = ps×k | 判定 |
|---|---|---|---|---|---|---|
| **40x3（k=3）** | 2560x1440 + DLSS SR | 69（被 credit 限到 40 发布） | **40** | **1.8ms**（pmax 3.7） | **120 ✅** | acq=pub=ps=40、jmp=6、drop=0、D=25.00 |
| 40x3（k=3） | 原生 4K（无 SR） | 38 | 38 | 2~3ms | 114 | 受游戏侧 GPU 限制 |
| 60x2（k=2） | 2560x1440 + SR | 60（pacer 精确 60） | 46~48 | **21ms** | 94 | present 是瓶颈 |

**核心事实：`fg.present()` 的成本随插值深度变化，不是固定值**：
- k=2（1 帧插值）→ `present ≈ 21ms`（队列很紧，每帧等上一帧插值）
- k=3（2 帧插值）→ `present ≈ 1.8ms`（有富余）

所以 **4K 上要 120Hz 输出，走 40x3；不要在 60x2 上堆优化**。

k=3 达标时的完整指标（`logs\v2_47_v2_k3.log`）：
```
[v2] acq=40 pub=40 ps=40 ring=0 pool=4/4 present=1.85ms pmax=3.7ms
     prep=8.7ms pmax2=12.1ms pid=815 D=25.00 credit=1 stall=0
     push=40 drop=0 ackto=1 skip=0 idle=514 jmp=6 bb=235
[producer] acc_p50=15.0ms tick=25000 engage=0   <-- 节流由 credit 完成（consumer-led）
```

注意 `engage=0` 但 `pub=40`：生产者仍在 69fps 渲染，**是 credit 的窗口把发布量压到 40/s**，
这正是 §26.1 想要的“消费者主导”。

### 23.10.1 画面是否正确的判定（2026-12-05 补）

**“OSD 数字对”不等于“画面对”**：OSD 是独立 topmost 分层窗口，叠窗被游戏窗口压住时它照样显示。

| 现象 | 含义 | 处置 |
|---|---|---|
| 数字全对但画面与原生**一模一样**、RTSS 只报原始帧率 | 叠窗被压在游戏窗口**下面**（Z 序/样式） | 用 `51_v2_mark_real.bat` 看左上角红块是否可见；不可见即此问题 |
| 叠窗在最前但插值没差别 | MV/Depth 可能全零（插值退化成复制） | 下一步加 MV 内容探针 |

v2 已内置修复：`WS_POPUP` + **每秒 `SetWindowPos(HWND_TOPMOST)`** + 样式校验（v1 的 `maintain_overlay` 等价物）。
修复后：`frames=3 / out=120 / present≈2ms` 且**画面为插值结果**。

**推荐入口**：`47_v2_k3.bat`（固定 k=3，4K 上稳定 120 输出）、`49_v2_auto_k.bat`（三态自动选 k）。
诊断用：`40`(k=2) / `44`(k=1) / `50`(interp0) / `51`(真实帧红块) / `52`(kmax=6 压力) / `53`(HUDless)。

### §23.12 v2 波动输入/呈现模式场景矩阵（60~66）

> 目标：一次把"掉帧/抽帧/阻塞/VRR"四件事定位清楚，避免反复试。
> 前提：游戏已在主菜单/存档内，先 `01_build` → `02_deploy`。

| 脚本 | 环境 | 想验证什么 | 通过判据 |
|---|---|---|---|
| **`60_v2_base`** | `TEARING=1 CADENCE=1 LATENCY=0`（默认） | 修好后的基线：预算 + 分数批 + 非阻塞 Present | `present<5ms`、`ps≈37`、`ring=0`、`pool 3~4/4`、`jmp 1~2`、`n` 在 3/4 摆动、`hit≈0` |
| **`61_v2_vrr`** | `SYNC=1 TEARING=0 NO_OSD=1` | **VRR 是否接管**（Present(1,0) + 无 layered OSD） | `present<3ms` 且 `ps` 稳定 → VRR 生效；`present≈8ms` → 固定 120Hz 在等 vblank |
| **`62_v2_osd_off`** | `NO_OSD=1`（其余同 60） | 单独量化 layered OSD 对 direct flip 的影响 | 与 60 比 `present/p99` 是否变化 |
| **`63_v2_nocad`** | `CADENCE=0` | 对照：固定 k 的"指标好看但画面抽帧" | `n` 恒为 3；按 `(rt/3/8.333-1)·ps·3` 仍约 9 帧/秒被量化扣住 |
| **`64_v2_block_present`** | `TEARING=0 LATENCY=1` | **回归护栏**：复现"Present 阻塞 → 正反馈崩塌" | 预期"失败"：`present 7~34ms`、`ring=2`、`pool 0/4`、`jmp≈37`、`stall=2`、出现 `WARN present blocking` |
| **`65_v2_sync_osd`** | `SYNC=1 TEARING=0`（OSD 开） | 隔离 OSD：与 61 唯一的差别 | 61 小 / 65 大 → OSD 破坏 MPO；都小 → OSD 无罪 |
| **`66_v2_report_all`** | — | 汇总判读 60~65 | 每段输出 `[PASS]/[FAIL]/[WARN]` |

**推荐执行顺序**：`60` → `66`（看基线是否 PASS）→ 若 PASS，再 `61`/`62`/`63`/`64`/`65` → `66`（一次看全部对照）。

**判读要点（每个场景 30 秒，脚本会自动存档）**
1. `[v2] up: ... sync=? tearing=?` —— 确认 present 模式真的是你以为的那个；
2. `[v2] k=... rt=? med=? n=?` —— `rt` 应 = `max(25.0, med)`（cadence=0）或 `n·vblank`（cadence=1）；
3. `[v2] smt ...` —— `p99/max/hit`（我们自己的呈现间隔）；
4. `[v2] WARN present blocking` —— 出现即说明 Present 在阻塞（架构不允许）；
5. `66` 的 `--- feed budget / fractional batch ---` 段 —— `present avg` 与 `n min/max`。

**已知结论（由本轮日志确认，作为回归基线）**
- `Present` 一旦阻塞（`present>5ms`）→ `ring` 满、`pool` 枯、`jmp` 暴涨、`credit` 把游戏压到 27fps（正反馈）。
  所以 `TEARING=1`（非阻塞）是**架构必需**，不是选项。
- `present` 间隔干净 ≠ 画面平滑：`rt > k·vblank` 时每秒约 9 帧会被 vblank 量化扣住，
  只有分数批（`n∈{k,k+1}`）能消掉；`SmoothStats` 看不见这一层。


### §23.11 平滑度量化与指标落盘（§26.19）

消费端每秒多打一行**独立**的平滑度指标（老解析器不受影响）：

```
[v2] smt n=37 p50=25.02 p99=26.31 max=33.10 jit=0.86 cv=0.034 hit=0 sc=1.05 tgt=25.00
```

| 字段 | 含义 | 平滑判据 |
|---|---|---|
| `p50` | 中位呈现间隔 | ≈ `1000/(hz·k)` |
| `p99` / `max` | 尾部间隔 | 与 `p50` 接近 |
| `jit` / `cv` | 标准差 / 变异系数 | `cv ≤ 0.05` |
| `hit` | 间隔 > `target×1.5` 的次数 | `≤ 1/秒` |
| `sc` | `p99/p50` | `≤1.15`；`>1.5` 明显顿挫 |

* **JSONL**：每次运行写 `logs\<名称>_metrics.jsonl`（一行一秒，`MGPU_V2_JSONL=0` 可关），
  字段含全部计数 + 平滑度，便于跨轮次批量统计（Excel/脚本直接读）。
* **报表**：`v2_report.ps1` 新增 `--- smoothness ---` 段，并把
  `sc ≤ 1.15 && cv ≤ 0.05 && hit/秒 ≤ 1` 纳入最终 `[PASS]`。
* 主指标行 `ackto=` 已改名 **`prepto=`**（它统计的是 prep fence 等待超时，不是 credit ack）。

