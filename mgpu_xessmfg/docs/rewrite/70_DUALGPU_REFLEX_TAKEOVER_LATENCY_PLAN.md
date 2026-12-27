# 70 双卡链路 Reflex 接管与延迟优化方案（Step 0 观测已落地）

> 关联：`69`（CeilingSelector 收尾 + 延迟议程）、`65`（操作成本/埋点审计 §3.2 O7 wait_p50、§5.2 P0）、
> `docs/design/DYNAMIC_FRAME_V2.md` §17（Reflex/Anti-Lag/XeLL 双卡可行性）。
> 前提（用户确认）：**渲染卡是 N 卡；游戏必须开 DLSS-FG（我们的 FG 输入来自它）⇒ 游戏侧 Reflex 基本默认开启**；
> 消费卡（多线程+预取）与传输（frcode+WGC）已优化到极限，剩余优化只能看结构。

## 1. 结论（结构性剩余只有三块）

1. **游戏 Reflex sleep 与我们的 producer 限帧器"两级等待"**（最大、最便宜的一刀）：
   - 游戏 Reflex 的 `NvAPI_D3D_Sleep`（官方文档建议放在**每帧最开头、输入采样之前**）由驱动按游戏自己的
     交换链/GPU 队列节奏睡；它不知道我们 consumer 的 120Hz 输出网格与 k；
   - 我们 producer 限帧器 `lim_wait_interruptible` 在 `api_present` 里、marker 盖戳/渲染完成之后、真实
     `p->present` 之前睡（`src/transport/xm_producer_win.cpp:570-600`，由 `dxgi_hook_win.cpp` 的
     `present_marker → on_before_present` 进入）；
   - 两段合计受 tick（`C'/k` = 25.0/33.3/41.7/50.0 ms @k3..k6）约束，但被拆开，且我们的那段在渲染之后
     （纯延迟）。**先把两段量出来，再合并成单一 owner、放在离输入采样最近的相位**，预期省
     ≈ 原游戏 sleep + 我们的 wait（20～40ms 量级，看真机数据）。
2. **WGC/DWM 固定段**（P0 之后最大的一项）：lowlat `wgc_cap≈48ms`，扣掉 wait≈23.6ms 还剩 ~24ms 是
   DWM/WGC 固有；唯一绕法是 producer 侧直接发颜色（stream 协议 58 §1 已因开销/延迟否过），重做成本高，P2。
3. **FG 固有 1 输入帧地板**（不可消除）：插值必须等下一真帧+MV/depth；只有 k 更小 / tick 更短
   （动态上限 CeilingSelector 已在做最小可行 k）。

## 2. Step 0 埋点（本轮已实现，默认全关）

### 2.1 开关（游戏进程 `mgpu_shim.ini` 或 env；优先级 env > ini > 默认）

| 变量 | 值 | 产物 | 说明 |
|---|---|---|---|
| `MGPU_REFLEX_LOG` | `1`（→ `MGPU_LOG_DIR/reflex_sleep.csv`）或绝对路径 | `reflex_sleep.csv` | NVAPI 低延迟接口观测（只观察、原样转发） |
| `MGPU_PCL_TRACE` | `1`（→ `reflex_markers.csv`）或绝对路径 | `reflex_markers.csv` | SL PCL / Reflex marker 时间线 |
| `MGPU_LIM_TRACE` | `1` | `lim_trace.csv` + `events_producer.csv` | 既有；本轮新增 `present_done` 事件 |
| `MGPU_PROD_EVENTS` | `1` | `events_producer.csv` | 既有；同上 |

> 消费卡/宿主侧无需新开关。`MGPU_LOG_DIR` 未设时相对名写当前目录，建议在游戏目录 `mgpu_shim.ini` 里用绝对路径
> （与 `MGPU_GPU_PROBE_CSV` 同一做法）。

### 2.2 `reflex_sleep.csv`（`t_qpc_us,kind,thread_id,detail`；detail 空格分隔 key=value）

| kind | detail 字段 | 来源 |
|---|---|---|
| `sleep` | `dev dur_us status` | `NvAPI_D3D_Sleep`（真实调用耗时 = 驱动睡的量） |
| `set_sleep_mode` | `ver low boost interval_us markers minq dur_us status` | `NvAPI_D3D_SetSleepMode` |
| `marker` | `type name frame status` | `NvAPI_D3D_SetLatencyMarker`（游戏直接调 NVAPI 时） |
| `get_sleep_status` | `low fs_vrr cpl_vsync sleep_interval_us use_game_sleep fullscreen_iflip fg_mult dfg_ctrl dfg_target_us` | `NvAPI_D3D_GetSleepStatus`（驱动实际生效状态） |
| `set_reflex_sync` | `enable disable vblank_us tq_us tq_target_us fg_mult dfg_max dfg_target_fps status` | `NvAPI_D3D_SetReflexSync` |
| `get_latency` | `frame input sim_s sim_e submit_s submit_e present_s present_e drv_s drv_e gpu_s gpu_e gpu_active_us gpu_frame_us cross_us ai_us`（最近一帧） | `NvAPI_D3D_GetLatency` |

实现：`src/producer/reflex_hook_win.cpp`（新，编进 `mgpu_win_ngxfront` → 进 fakerFG.dll）。
- 钩 `nvapi64.dll!nvapi_QueryInterface`（MinHook，与 `sl_arch_win.cpp` 共用 MinHook；nvapi 已加载时 /
  `LdrLoadDll`/`hook_module` 发现 nvapi 模块时安装，可重试）；
- 6 个接口 ID 取官方 `nvapi_interface.h`：GetSleepStatus `0xaef96ca1`、SetSleepMode `0xac1ca9e0`、
  Sleep `0x852cd1d2`、SetReflexSync `0xb9f6faff`、GetLatency `0x1a587f9c`、SetLatencyMarker `0xd9984c05`；
- ABI 结构按官方 nvapi.h（#pragma pack(push,8)）复制并 static_assert 尺寸（44/136/88/48/15400）；
- **只观察不改行为**：每个 wrapper 调真实函数、记一行、原样返回其结果；`status != 0` 也照记。

### 2.3 `reflex_markers.csv`（`t_qpc_us,marker,name,frame_id,thread_id`）

`slPCLSetMarker` / `slReflexSetMarker` 已有 thunk（`sl_arch_win.cpp` → `mgpu_sl_on_pcl_marker` →
`sl_proxy_win.cpp:on_pcl_marker_impl`），本轮在 `on_pcl_marker_impl` 入口加时间戳记录（`MGPU_PCL_TRACE`）。
名称表：`SimulationStart/End, RenderSubmitStart/End, PresentStart/End` 等（数值见 `third_party/streamline/include/sl_pcl.h:60-80`）。

### 2.4 `events_producer.csv` 新增 `present_done`

`dxgi_hook_win.cpp` 的 `detour_present / detour_present1` 在真实 `p->present` 前后记 QPC：
`t_us,kind=present_done,detail="before_us=.. after_us=.. dur_us=.. hr=0x.."`。
与 `lim_trace.csv` 的 `t_enter_us / t_after_us / wait_req_us / wait_act_us / work_us` 联合即可把
「限帧 wait」与「真实 Present 阻塞」分开（延迟分解；仅 `MGPU_LIM_TRACE`/`MGPU_PROD_EVENTS` 开时写）。

### 2.5 分析

```
python tools/perf/win/analyze_reflex_trace.py <log_dir>
```
输出：Reflex Sleep 次数/时长分布/线程与墙钟占比；SetSleepMode/GetSleepStatus/SetReflexSync/GetLatency 最近值；
marker 每帧 `SimStart→SimEnd / SimStart→SubmitStart / SubmitEnd→PresentStart / PresentStart→PresentEnd /
SimStart→PresentEnd` 的 p50/p90/max；`lim_trace` 的 `wait_act`/`tick`/`work`；`present_done` 分布。

### 2.6 已改文件清单

| 文件 | 改动 |
|---|---|
| `src/producer/reflex_hook_win.cpp`（新） | nvapi_QueryInterface 钩子 + 6 接口观察 wrapper + `MgpuReflexHookInstall` |
| `src/producer/sl_arch_win.cpp` | `install()` 与 `hook_module()` 发现 nvapi 时调 `MgpuReflexHookInstall()` |
| `src/shim/sl_proxy_win.cpp` | `on_pcl_marker_impl` 写 `reflex_markers.csv`（`MGPU_PCL_TRACE`） |
| `src/runtime/dxgi_hook_win.cpp` | `detour_present/Present1` 写 `present_done` 事件（QPC µs） |
| `include/mgpu/runtime/trace_sink.h` | 新增 `prod_reflex_trace()`（`MGPU_REFLEX_LOG` → `reflex_sleep.csv`）、`prod_pcl_trace()`（`MGPU_PCL_TRACE` → `reflex_markers.csv`） |
| `include/mgpu/runtime/qpc_us_win.h`（新） | 与 `qpc_us_now()`/`qpc_us()` 同钟同单位的 inline QPC µs |
| `CMakeLists.txt` | `mgpu_win_ngxfront` 加 `src/producer/reflex_hook_win.cpp` |
| `tools/perf/win/analyze_reflex_trace.py`（新） | Step 0 分析脚本 |

## 3. Step 0 判定点（拿到真机日志后先回答这三问）

1. **游戏 Reflex sleep 每帧多少？** `reflex_sleep.csv` 的 `sleep` 行 n/总时长/与 tick 的比例。
   - 若 ≈0 行：游戏没调 `NvAPI_D3D_Sleep`（或调用方早于 hook 解析了函数指针）→ 只有我们的 wait，Step 1 只需搬相位。
   - 若明显（如 5～30ms/帧）：与 `lim_trace.wait_act` 相加是否 ≈ tick−work → 双重等待实锤，takeover 收益 = 两者之和。
2. **Present 返回 → 下一帧 `SimulationStart` 的间隔**（`events_producer.csv present_done` + `reflex_markers.csv`）：
   - 间隔≈0 ⇒ Present 阻塞着下一帧输入采样 ⇒ **`MGPU_LIM_WAIT_PHASE=post`（Present 尾部睡）直接省掉整段 wait**（首选）；
   - 间隔明显>0（Present 在 RHI 线程/不阻塞游戏线程）⇒ 选 **`reflex` 档**：把网格等待塞进游戏自己的
     `NvAPI_D3D_Sleep` 调用点（官方建议的帧首/输入采样前位置），等价 Reflex 落点但由我们控 tick。
3. **`set_sleep_mode.interval_us` 与 `get_sleep_status`**：游戏是否自己限帧（minimumIntervalUs≠0）、驱动是否真开
   lowLatency（`low=1`）、`use_game_sleep`（是否真的在用 D3D_Sleep）、`fg_mult`/`fullscreen_iflip`。
   决定 takeover 时要吞掉 `SetSleepMode` 还是把 `bLowLatencyMode` 置 0 后转发。

## 4. Step 1 方案：单一 owner + 最优相位（下一步实现，先做开关 A/B）

- **`MGPU_REFLEX_MODE=observe|takeover|off`**（默认 `observe`=现状）：
  - `takeover`：`NvAPI_D3D_Sleep` 记时长后直接 `NVAPI_OK`（不再让驱动睡）；`SetSleepMode` 记录参数不转发
    （或按需把 lowLatency 置 0 再转发）；`SetLatencyMarker`/`GetLatency` 照常转发（Streamline/驱动统计不断）；
    `SetReflexSync` 转发（或回 `NVAPI_OK` 自己报倍率，参考 OptiScaler `Reflex_Hooks.cpp`）。
- **`MGPU_LIM_WAIT_PHASE=pre|post|reflex`**（默认 `pre`=现状）：
  - `pre`：现状（`api_present` 内、渲染后睡）；
  - `post`：`api_present` 只算 tick/commit 真实 Present 时刻，实际睡眠移到真实 `p->present` 返回之后
    （`dxgi_hook` 的 Present/Present1 尾部调 `api_post_present()`）；网格改锚在"钩子返回/睡眠结束"，
    睡眠量 = `tick − 上一帧实测非睡眠用时`（pacer 已有 work/acc 统计）；仍 1ms 切片可中断（`df_lim_k` 变化重算）；
    1X/no-pending 路径（`xm_producer_win.cpp` ~371 行）同步对齐；`gpuprobe::on_present()` 帧边界不变；
  - `reflex`：在 `hkNvAPI_D3D_Sleep` 里按同一 pacer 睡（若 Step 0 判定 Present 不阻塞下一帧输入采样则用此档）。
- **A/B 矩阵**（PBZ DLAA/Quality + 2077，各 90s）：`observe+pre`（基线） / `takeover+pre` / `takeover+post` /
  `takeover+reflex`。判据：`out/flip/k_ceil_*` 不变；`reflex sleep` 变 0；`lim_trace.wait_act` 上升（吸收原
  Reflex sleep，属预期）；`reflex_markers.csv` 的 `SimStart→PresentEnd` 与 `[lat] wgc_cap/real_at_present` 下降。
- 回退：env 去掉即恢复现状（默认 observe+pre）。

## 5. Step 2（P1）：Reflex 原生部分 + 真延迟 OSD

- k 变化时 `NvAPI_D3D_SetReflexSync(fgMultiplier=k)` 转发（17 §17.1 标的"最高价值"；双卡下主要影响驱动统计/时序，需 A/B）；
- markers + flip 级 `GetFrameStatistics.SyncQPCTime` 组成端到端时间轴（inputSample→sim→submit→marker→
  capture→prep→exec→own present→flip），做 Reflex 风格 PC latency OSD；给 k 选择回归验收；
- **不把 Reflex 当 consumer pacer**（17 §17.2）；consumer 侧不改。

## 6. Step 3（P2）：结构性残余，按量级

1. WGC/DWM（~24ms 固定段）：stream 颜色协议重做（独立 COPY 队列 / 与 MV/DP 共用 slot+fence / 复用 colour bridge）；
2. own presenter 批内顺序与 vblank 量化（≤8.3ms，需 flip+marker 对齐分析）；
3. 在飞批确认：`MGPU_PF_DEPTH/_MAX`、`MGPU_HOST_PREFETCH`、`MGPU_OWN_MAXLAT=3`、`OWN_PRESENT_SYNC=1`、`OWN_LEAD_US`；
4. FG 1 输入帧地板不可消除（只随 k↓/tick↓）。

## 7. 部署/构建注意

- 本轮只改了 mgpu_xessmfg 源（Windows 侧需 MSVC 构建 `fakerFG.dll`：`mgpu_fakerfg` 目标，`/WHOLEARCHIVE`
  已把 `mgpu_win_ngxfront`/`mgpu_win_shim` 整库链入）；
- 部署后**游戏目录 `mgpu_shim.ini`** 加观测开关（示例；这三个 trace 都由游戏进程里的
  fakerFG / xess_mfg_producer 写，Steam 启动拿不到 launcher env ⇒ 请用绝对路径或 `MGPU_LOG_DIR`）：
  ```
  MGPU_REFLEX_LOG=E:\mgpu_trackb_test\logs\pbz_ceiling\reflex_sleep.csv
  MGPU_PCL_TRACE=E:\mgpu_trackb_test\logs\pbz_ceiling\reflex_markers.csv
  MGPU_PROD_EVENTS=E:\mgpu_trackb_test\logs\pbz_ceiling\events_producer.csv
  ```
  （`present_done` 走 `events_producer.csv`，由 `MGPU_LIM_TRACE` 或 `MGPU_PROD_EVENTS` 触发——注意 bat 里设的
  `MGPU_LIM_TRACE=1` 只作用于消费端进程；游戏进程以游戏目录 ini 为准。）
- 观察点：fakerFG 日志应出现 `reflex: nvapi_QueryInterface hooked @ ...`；`reflex_sleep.csv` 应有表头与行。
  若没有 hook 行：确认 nvapi64.dll 加载晚于 / 未被 sl_arch 的模块钩子发现（可重试/手动从 CreateSwapChain 路径再调）。

## 8. 下一步待办（Step 0 后已更新，见 §9/§10）

1. ~~Windows 构建 + 部署 + PBZ/2077 观测~~ → 2077 已完成（§9），PBZ 待做；
2. 用 `analyze_reflex_trace.py` 回答 §3 三问 → 已答（§9）：**走 `reflex` 档**；
3. Step 1 `MGPU_LIM_WAIT_PHASE=reflex` 已实现（§10），等真机 A/B 数据；
4. 视结果决定是否进入 Step 2（SetReflexSync + OSD）与 Step 3（WGC/DWM）。

## 9. Step 0 真机结果（2077，2026-12-22，Trace 基线）

> 数据：`E:\mgpu_trackb_test\logs\reflex_step0\2077\`（完整 raw 已保留）。
> Run：共 150s；前 ~74s 无消费端（游戏自由跑 ~59 present/s、~54 SimStart/s）；消费端接入后 engaged 66.7s
> （2011 条 lim 行，k=4 tick=33.33ms n=1893，k=5 tick=41.67ms n=46）。分析脚本：
> `tools/perf/win/analyze_reflex_trace.py`。

### 9.1 三个判定点的答案

| 判定点 | 结果 | 结论 |
|---|---|---|
| 游戏 Reflex `Sleep` 每帧多少 | 全程 8151 次（与 SimStart 8152 **1:1**，线程恒为游戏线程 29032，在 SimulationStart **前 0.71ms**）。自由跑阶段 p50 3.29ms / p90 12.33ms / mean 4.95ms；**engaged 阶段 p50 0.003ms / p90 0.006ms / mean 0.68ms** | **没有双重等待**：一旦我们的限帧器钉住输入，驱动 Sleep 几乎不睡。takeover 只能省 engaged 的 ~0.7ms（前段 ~5ms，但那是无消费端阶段） |
| Present 返回 → 下一帧输入采样 | `present_done`（真实 `p->present` 调用）p50 **0.94ms** / p99 1.52ms（非阻塞）；`PresentEnd(N) → SimStart(N+1)` p50 **−32.27ms**（下一帧 SimStart 早于本帧 PresentEnd ~32ms） | Present **不阻塞**下一帧输入采样（游戏线程 ~2 帧在飞）。按 §3 规则 **选 `reflex` 档**（在游戏自己的 `D3D_Sleep` 点睡）；`post`（Present 尾部睡）无收益 |
| SetSleepMode / 驱动状态 | 游戏 ~59/s 重发 `SetSleepMode`：`low=1 boost=0 interval_us=0 markers=1`；`GetSleepStatus`：`low=1 use_game_sleep=1 sleep_interval_us≈19.9ms fg_mult=1` | Reflex 真实生效；`GetLatency`/`SetReflexSync` 游戏未调用（0 行） |

### 9.2 延迟分解（engaged 稳态 k=4 中段：去掉前后 10s、1415 帧）

| 段（marker） | p50 | 说明 |
|---|---|---|
| SimStart → SimEnd | 13.53ms | 游戏线程模拟（含输入） |
| SimEnd → RenderSubmitStart | 18.71ms | 游戏线程等待/帧同步 |
| RenderSubmitStart → PresentStart | 11.08ms | 渲染提交 / 换到 Present 调用线程（Present 线程是线程池，每帧不同 tid；模拟/提交恒为 29032） |
| PresentStart → PresentEnd | **21.86ms** | **= 我们限帧器 wait 19.87ms + 真实 Present 0.94ms**（`lim_trace` k4 wait p50 19.87ms、work p50 13.19ms、tick 33.33ms：wait+work≈tick） |
| **SimStart → PresentEnd** | **65.59ms** | 输入（SimStart）→ 真帧交付 Present 的总龄（≈2 个 tick） |
| SimStart → NextSimStart | 33.30ms | 输入节拍 = tick（限帧器/回压钉住） |
| PresentEnd → NextSimStart | −32.27ms | 游戏线程领先 Present ~2 帧（有界队列） |

**预期收益**：把等待放到游戏线程 `D3D_Sleep`（SimulationStart 前 0.7ms）后，Present 不再等 → `SimStart→PresentEnd`
≈ Sim+pipeline+present ≈ **44.4ms（省 ~21ms）**；输入采样发生在睡醒后（更新鲜）；节拍仍是 tick（33.3ms）、
k/out/flip 不变。`post` 档在 2077 无收益；`takeover` 可选（额外 ≤0.7ms）。

### 9.3 发现并修复的观测缺陷

- `events_producer.csv` 在基线里出现 0.6MB NUL 空洞：fakerFG.dll（present_done）与 xess_mfg_producer.dll
  （lim_* 事件）各自有 `trace_sink.h` 的静态 sink，都按 `MGPU_PROD_EVENTS` 以 `"wb"` 打开同一文件 → 互相截断。
  Step 1 起 present_done 改走独立 sink：`MGPU_PRESENT_TRACE` → `present_trace.csv`（producer 的
  `events_producer.csv` 只由 producer 写）。分析脚本已兼容两种文件与旧空洞。

## 10. Step 1 实现：`MGPU_LIM_WAIT_PHASE=reflex`（本轮已实现，待 A/B）

- **producer（xess_mfg_producer.dll）**：
  - 新增导出 `MgpuProducerReflexSleep()`（`src/transport/xm_producer_win.cpp`）：`g_wait_reflex` 且
    `g_sync/g_pace_on/g_psess_engage` 时，做 `g_pacer.before_present → lim_wait_interruptible → after_present`
    （仍 1ms 切片可中断、`df_lim_k/pace` 变化即重算）；`lim_trace.csv` 照写（wait_act=睡眠时长、t_enter/t_after=睡前后）；
  - `g_wait_reflex`（`MGPU_LIM_WAIT_PHASE == "reflex"`，默认 false=pre，`src/transport/xm_producer_lifecycle_win.cpp`
    开头先 `shimini::buffer()` 再解析）：`api_present`（主路径 + no-pending 路径）**不再等待/推进 pacer**；
    `xm_present_publish_win.cpp` 不再 `after_present`（避免与睡眠点乱序 commit）。
- **fakerFG（fakerFG.dll）**：`hook_sleep`（`NvAPI_D3D_Sleep` 包装）在 `g_wait_reflex` 时调 producer 导出
  `MgpuProducerReflexSleep`（`GetModuleHandleW("xess_mfg_producer.dll")`+`GetProcAddress`，懒解析）；
  `sleep` 行 detail 增加 `grid_us`（网格睡眠耗时）。`MGPU_REFLEX_MODE=takeover` 时不再调用真实驱动 Sleep
  （默认 observe，仍调用真实 Sleep；engaged 阶段它本来就 ~0）。
- **观测**：present_done → `present_trace.csv`（`MGPU_PRESENT_TRACE`）；其余同 Step 0。
- **A/B 开关（游戏目录 `mgpu_shim.ini`）**：
  ```
  MGPU_LIM_WAIT_PHASE=reflex      ; 默认 pre=现状；reflex=游戏线程 D3D_Sleep 点睡
  MGPU_REFLEX_MODE=observe        ; observe=仍调真实 Sleep；takeover=不调（可选再测）
  MGPU_PRESENT_TRACE=...\present_trace.csv
  ```
- **预期/验收**：`reflex_markers.csv` 的 `SimStart→PresentEnd` 65.6→~44.5ms；`PresentStart→PresentEnd`
  21.9→~1ms；`SimStart→NextSimStart` 仍 33.3ms；`PresentEnd→NextSimStart` 从 −32.3 变约 −11ms；
  `out/flip/k_ceil_*` 不变；`lim_trace.wait_act` 出现在 `sleep` 时刻（`sleep.grid_us`≈20ms）。

## 11. Step 1 真机结果（2077，Step1 run）与降 k 失效修复（Step 1b）

### 11.1 延迟收益（已兑现，且比预期更好）

engaged 稳态（markers，按 k 分段）：

| 指标 p50 | 基线 pre（k=4） | reflex（k=4） | reflex（k=5） |
|---|---|---|---|
| SimStart→SimEnd | 13.53 | 13.75 | 13.76 |
| SimEnd→RenderSubmitStart | 18.71 | **0.13**（旧等待耦合消失） | 0.10 |
| RenderSubmitStart→PresentStart | 11.08 | 9.61 | 8.17 |
| PresentStart→PresentEnd | 21.86 | **1.42** | 1.33 |
| **SimStart→PresentEnd** | **65.59** | **24.96**（−40.6ms） | 23.45 |
| SimStart→NextSimStart | 33.30 | 33.33 | 41.67 |
| PresentEnd→NextSimStart | −32.27 | +8.29（不再 2 帧领先） | +18.22 |

- `sleep` 行 `grid_us` = 实际限帧睡眠（k4≈19ms、k5≈27ms）；`Present` 真实耗时 0.77ms；`lim_trace.wait_act` 与 sleep 一致；
- 输入节拍仍是 tick、`out_meas=120.0`、`flip=120.0Hz`、`rpp=1.00`；`[pair2] strict 100%` 全程；
- 结论：等待搬到游戏线程 `D3D_Sleep` 后，**输入→真帧 Present 从 ~65.6ms 降到 ~25ms**（含把旧的
  `SimEnd→SubmitStart` 18.7ms 耦合等待一并去掉）。

### 11.2 降 k 失效（用户观察到 "k 只升不降"）——根因与修复

现象（step1 run）：k 4→5（t≈40865.6）后 70s 不回 4；t≈40935 又 5→6 并卡住。
k_ceil 事件：
```
k_ceil_request 4->5 reason=up trigger=slipfast Ftail=30.0 out=115.2 cap_ms=33.30 exec=27.05
k_ceil_request 5->6 reason=up trigger=slipfast Ftail=23.9 out=105.5 cap_ms=41.74 exec=33.36
```
- 4→5 本身合理：13.5ms 的 SimStart→SimEnd 一度涨到 20–32ms、SimStart 间隔 37–41ms（场景变重/掉到
  ~25fps），`lim_trace` wait=0 连续多帧、`out_decl=115.4`、FLIP_FIXED → slipfast 触发升档正确；
  k=5 稳态后 SimStart→SimEnd 回落到 13.76ms（场景恢复，有充足余量回 k=4）。
- **不可降档的根因**：reflex 相位把限帧等待从 Present 移到了 `D3D_Sleep`，producer 的三时间戳
  （`begin/end_work/present`，WorkSampler）里 `wait = present − end_work` 变成 ~0.1ms
  （`[host] cap: ... wait=0.1ms nat=24.0 work=41.4`）。消费者 `cap auto` 用 `wait_high = wait_p50 ≥ 1ms`
  判断"限帧器是否在压"：误判为**没压** → `cap_ms = period_ms`（恰好 = 当前 tick）→
  `F_tail = 1000/period = 30.0Hz(k4) / 24.0Hz(k5) / 20.0Hz(k6) = target/k`。
  - 降档条件 `(k−1)·F_tail ≥ target·1.03`：k=5 时 4×24=96 < 119.5 → **永远不成立**（k 越大 F_tail 越低）；
  - 同时 `nat = 1e6/(period−wait) = in` → `[host] cap` 影子 `k_need=6` 也失真。
- **修复（Step 1b）**：
  1. producer：`MgpuProducerReflexSleep` 把实际睡眠写入 `std::atomic<uint64_t> g_reflex_wait_us`
     （`xm_producer_state.h/.cpp`）；`xm_present_publish_win.cpp` 的 `frame_times_feed` 在 reflex 相位用
     `present_us += g_reflex_wait_us` 的副本 → `wait_p50` 恢复为网格等待（`wait_high=true`），
     `cap auto` 回到"由 GPU busy 供给估计"（与基线一致，`F_tail≈1000/gpu90≈34.8Hz`，4×34.8=139 ≥119.5 → 可降）；
     短释放探针窗口（`probe.req != ack`）内跳过 sleep 并把 `g_reflex_wait_us` 置 0，使 probe 仍可测原生帧时间。
  2. consumer 防御（`host_present_win.cpp` auto cap）：若 `wait_high=false` 但 `period_ms` 在
     `k·1000/C`（当前 tick）±2% 内 → 视为"仍被钉在 C/k，不是原生供给"，`cap_ms` 保持 0（交给 GPU 估计）。
     这样即使将来 wait 信号再缺失也不会落入 `F_tail=target/k` 的只升不降陷阱。
- **Step 1b 部署**：重编 `xess_mfg_producer.dll` / `mgpu_vrr_host.exe` / `mgpu_consumer_v4.exe`
  （fakerFG 未变）；已部署 bin + PBZ + 2077；PBZ/2077 的 `mgpu_shim.ini` trace 路径改到
  `logs\reflex_step1b\<pbz|2077>\`（`MGPU_LIM_WAIT_PHASE=reflex` 保持）。
- **验收**：`[host] cap:` 的 `wait` 恢复 20～27ms、`nat` 回到 ~70–80 量级；k_ceil 事件 `Ftail` 来自
  gpu90（~34.8），短暂变重 4→5 后场景恢复应在 settle/verify 后自动 5→4。

## 12. Step 1c：GPU busy 安全系数 A/B（`MGPU_K_CEIL_GPU_SAFETY`，默认 1.25）

- Step 1b 实测 k=3 尝试窗口：真实帧周期 / GPU busy p50 = **1.29～1.61**（失败窗口 1.53–1.61，
  唯一 6s 成功窗口 1.29）→ 1.25 偏乐观（不是保守）；固定系数无法同时覆盖 1.29 与 1.61（见 §11 后续分析）。
- 为验证“1.25 是否该改”，`host_present_win.cpp` 把 `gpu90 = med * 1.25` 改为
  `med * MGPU_K_CEIL_GPU_SAFETY`（env > `bin\mgpu_shim.ini` > 默认 1.25，范围 0.5–2.5；启动打印
  `[host] k_ceil: gpu_safety=..`）。
- 本轮实验配置：`bin\mgpu_shim.ini` 设 `MGPU_K_CEIL_GPU_SAFETY=1.00`（F_tail 提高到约 1000/busy，
  预期 k=4→3 尝试显著增多——部分真可行会被接受、部分临界会 undo/退避）。trace 输出改到
  `logs\reflex_step1c\<pbz|2077>\`；step1b raw 与 consumer 关键日志已备份在
  `logs\reflex_step1b\2077_baseline/`、`logs\reflex_step1b/2077_consumer_run/`。
- 回退：`bin\mgpu_shim.ini.step1b` / `*.step1b` 二进制，或删掉 ini 里 `MGPU_K_CEIL_GPU_SAFETY` 行（回默认 1.25）。
- **Step 1c 真机结果（2077）**：`gpu_safety=1.00` 生效（Ftail 抬到 40–51）；4→3 尝试 14 次/185s（1.25 时 8 次/277s），
  但 12 次在 0.8–0.9s 后 undo（失败窗口 dSS p50 26.4–32.4ms、late 37–100%、SimEnd 11–15ms；唯一可行窗口
  SimEnd 9.0–9.2ms）→ 只 2 次真正进 k=3（6.17s/1.95s）。k 占比 k4 84%/k3 10.3%/k5 5.4%；
  out_meas<116 窗 18/180、总缺口 217（1.25 时 8/272、115）；pair/starve/drainfail 仍为 0。
  **结论：1.00 太乐观；1.25 也不是“太宽”——真实帧/GPU busy = 1.29–1.61，GPU busy 看不到 CPU/SimEnd
  （失败窗口 SimEnd 11–15ms vs 成功 9.0ms）；固定系数无法同时覆盖。已恢复默认 1.25（删掉 ini 覆盖）。
  短释放探针（`MGPU_K_CEIL_PROBE`）在 PBZ 上已验证不可用（周期 2–3s 掉帧、破坏视觉），不采用。**

## 13. 延迟深挖第二轮：可优化点与下一轮埋点（Step 2-lat1）

当前可靠账本（2077，k=4 稳态，`SimStart→真帧显示`）：
1. **输入采样 → game PresentStart** 19.6ms p50（SimStart→SimEnd 11.3 + 提交/渲染→Present 8.3）——游戏/渲染卡侧，
   Step 1 reflex 相位已把 Present 前等待去掉（原 65.6ms）。
2. **game PresentStart → 消费端拿到颜色（wgc_cap）** 47.0ms 均值（k3 39.9 / k5 56.6）≈ **1 tick + 14–15ms**。
   其中纯 4K 颜色跨 PCIe 4.0 传输估计只有 ~10ms 级；多余的 ~1 tick 需要区分是
   DWM/WGC/跨卡到达延迟，还是消费端按批节拍取色/配对/队列的量化等待。
3. **capture → 批呈现**：`[wf] room=6–8ms capture=23–27ms prepare≈0.5ms`、`[own] take≈0ms`，
   worker 与 main 按 tick 锁步；`pf_q` depth 1（棘轮偶发到 2 即回 1）；XeFG exec k4≈24ms 在 worker/main 间的
   重叠方式需 trace 确认。
4. **批内显示顺序**：`own_presenter` 先 gen(k−1) 再 **real 最后**（代码 `is_real=i>=interp`；旧 flip_trace 证实
   frame_in_batch 最后为 real）→ 真帧比批首晚 (k−1) 个 vblank（k3 16.7 / k4 25.0 / k5 33.3ms）。
5. **own presenter 在飞队列**：cons_2077 设 `MGPU_OWN_MAXLAT=3`、`buf=6`、Present(1,0) sync=1、OWN_PACE=0；
   实际 Present→扫描出（flip）的延迟未测（`[lat] real_at_present` 有共享字段竞态、偏乐观，已废弃）。

**候选优化点（按预期收益/风险）**：
- **A. 减少 own presenter 在飞帧队列**：`MGPU_OWN_MAXLAT=3→1/2`（可能少 1–2 个 vblank ≈ 8–17ms 扫描延迟），
  用 flip_trace 直接验证 Present→SyncQPCTime 的 lag。
- **B. 拆开 wgc 47ms**：新增 `wgc_arr` 打点（marker/PresentStart → WGC 帧到达 capture lane 入 rawq 的时刻，
  `FrameArrival.arrive_ms`）与 `wgc_cap`（worker 取走）分开；若 arrival→pickup ≈ 1 tick，则调整 worker 取色
  时机/队列可省 ~25ms@k4；若 Present→arrival 本身就 ~30ms+，则是 DWM/WGC/跨卡固定延迟（结构性问题）。
- **C. worker 提前准备**：`pf_q` 深度/`MGPU_HOST_PREFETCH`、worker 唤醒时机（FrameArrived 事件即时）等；
  要先用 pacing_trace 确认 exec/提交是否已与上一批 Present 重叠。
- **D. 游戏段**：SimStart→PresentStart 19.6ms 已是游戏自身；继续降只能靠低 k（每档 −8.3ms vblank spread +
  −7ms wgc tick）与延迟优化，k 选择见 §12。
- **不做**：短释放探针（PBZ 实测破坏视觉）；real/gen 显示顺序倒置（会破坏时间顺序，除非改插值时序）。

**本轮（lat1）已落地埋点**（不改行为，仅观测）：
- `FrameArrival.arrive_ms` + capture lane 入队时间戳；`[lat]` 增加 `wgc_arr=..ms`（marker→lane arrival），
  原 `wgc_cap`（→worker 取走）保留；用于拆 DWM/WGC+跨卡 vs 消费端取色量化。
- `bin\mgpu_shim.ini`：删除 `MGPU_K_CEIL_GPU_SAFETY=1.00`（回默认 1.25），新增 `MGPU_PACING_TRACE=1`、
  `MGPU_FLIP_TRACE=1`（消费端每批 pacing_trace.csv、每帧 flip_trace.csv，落 `logs\game2077\`）。
- 游戏目录 trace 路径改到 `logs\lat1\<pbz|2077>\`；step1c 关键日志已备份 `logs\reflex_step1c\2077_consumer_run\`。



---

## 14. lat1 数据复核 + lat2（exec 下沉 worker，`MGPU_OWN_EXEC_WORKER`）

### 14.1 lat1 的 Present→flip 更正（按 present_count→SyncQPCTime 配对）

- `flip_trace.csv` 每行 `fs_sync_us/fs_present` 读的是**GetFrameStatistics 当前最新**的翻转，
  与同一行的 `t_present_us` **不是同一帧**（直接相减会得到 5~6ms 的假值）。
- 按 `present_seq ↔ fs_present` 配对后（k=4，n=4880）：**Present 返回 → 该帧真实 flip**
  p10 26.6ms / **p50 30.25ms** / p90 35.6ms（real 与 gen 同分布，lag 30.3/30.2ms）。
- 30.25ms ≈ **3 个 vblank（MGPU_OWN_MAXLAT=3 允许 3 帧在飞）+ ~5ms（exec/copy）** ⇒
  这一段是 own presenter 的 flip 队列深度，不是 exec。
- 批内 `present_begin→present_end` ≈ 27.9ms：4 帧 Present 调用间隔 ~8.2ms（Present 自己按 vblank 阻塞），
  4 帧都排在队列里，real（批尾）在 ~25ms 处才 Present，再 +30ms 才上屏。
- `[lat] wgc_arr≈35.8 / wgc_cap≈35.8–37 / real_at_present≈40.8ms`：arrival≈1 tick+2.4ms，
  pickup 这一段窗口几乎 0；`[gpu] pres exec=20.3–24ms`（k4）、`[gpu] prep conv=0.4ms`。

### 14.2 结构性结论

- 直接 `MGPU_OWN_MAXLAT=3→1` 会失败：B 段（Execute）目前在 presenter 里、批边界才提交，
  exec GPU 20.3ms 依赖“3 帧在飞”的 30ms 队列余量去掩盖；队列降到 1 时 gen0 flip 要等 exec ⇒ 掉格。
- 所以先做 **B 段下沉 worker**（`MGPU_OWN_EXEC_WORKER=1`，默认关）：worker 在 A 段（sink→realTex）
  之后立刻做 Execute，批 N 展示的 28ms 里 GPU 已经在跑批 N+1 的 exec ⇒ presenter 只做 copy+Present，
  队列深度才可以降下来。

### 14.3 实现（默认关，env 开关）

- `include/mgpu/runtime/host_ctx.h`：`own_exec_worker_on()`（`MGPU_OWN_EXEC_WORKER=1`）。
- `src/runtime/host_pipeline_win.cpp`（stage_prepare）：own 模式下 A 段之后若开关打开，再调
  `stage_record_own(lc, s, /*do_exec=*/true)`；`s.submitted=true` ⇒ presenter 跳过 record。
- `src/runtime/host_run_win.cpp`：开关打开时 **强制 pf 深度 1、关棘轮**（outs 只有 2 个 parity，
  深度≥2 时 Execute(N+2) 会与正在拷贝的批 N 同 parity 冲突；深度 1 时 N 在展示、N+1 在做 A+B）。
- `src/runtime/own_presenter_win.cpp`：Execute 结果/gqe query 按 parity 存
  （`lastResultP[2]`、`gqeArmP/SlotP/SeqP[2]`），present 只读本批 parity（`kExec[2]` 同规则），
  支持 worker/presenter 跨批并发。
- `src/runtime/host_present_win.cpp`：`h.fval` 递增/Signal 加小锁（worker B 段与 presenter 1X 分支都可能写）。
- 构建：`mgpu_vrr_host.exe` / `mgpu_consumer_v4.exe`（`logs/build_lat2.log`，rc=0），
  已部署到 `bin\`（旧版备份 `*.lat1`）。

### 14.4 A/B 脚本（2077）

- `cons_2077_lat2a.bat`：`MGPU_OWN_EXEC_WORKER=1` + `MGPU_OWN_MAXLAT=3`（隔离 exec 重叠效果），
  日志/追踪落 `logs\lat2_execw\`。
- `cons_2077_lat2b.bat`：`MGPU_OWN_EXEC_WORKER=1` + `MGPU_OWN_MAXLAT=1`（浅 flip 队列），
  日志/追踪落 `logs\lat2_execw_m1\`。
- 判据：flip_trace 按 present→fs_present 配对的 lag 是否降到 ~1–2 个 vblank；
  `out_meas/flip/rpp/starve/pairmiss` 是否维持；pacing_trace 的 exec_ms 与批间隔是否稳定。

---

## 15. lat2 结果（exec 下沉 worker + MAXLAT=1 A/B）与结论

### 15.1 健康度（两次都干净）

| 项 | lat1（exec 在 presenter，MAXLAT=3） | 2a（exec worker，MAXLAT=3） | 2b（exec worker，MAXLAT=1） |
|---|---|---|---|
| 批数 | — | 2397 | 2152 |
| exec ok/fail | — | 2400/0（retry 0） | 2160/0（retry 0） |
| pair2 strict | ~100% | 100%（仅首尾 gap） | 100%（仅首尾 gap） |
| flip 序列校验（fi/k/is_real） | — | 0 违例 / 9506 行 | 0 违例 / 8529 行 |
| Present hr | 全 S_OK | 全 0x0 | 全 0x0 |
| perf starve/drainfail/pairmiss | 0/0/0 | 0/0/0 | 0/0/0 |
| out_meas | ~120 | 119.3–120 | 118.4–120 |
| k 事件 | 4→3 试/撤、4→5 | 同 | 同 |

### 15.2 Present→flip（present_count 配对）

| 配置 | mean | p10 | p50 | p90 |
|---|---|---|---|---|
| lat1（exec 在 presenter，MAXLAT=3） | 31.58ms | 26.62 | 30.56 | 37.83 |
| 2a（exec worker，MAXLAT=3） | 32.97ms | 26.13 | 34.07 | 34.60 |
| 2b（exec worker，MAXLAT=1） | 29.74ms | 27.94 | 29.34 | 33.93 |

- **exec 下沉 worker 单独开（2a）无延迟收益**（32.97 vs 31.58，噪声内）。
- **MAXLAT=1 只省 ~3ms**，且 3 个配置 `Present(i+1) 早于 flip(i)` 的比例都是 ~100%
  （9065/9066、8442/8444、5164/5166）⇒ `SetMaximumFrameLatency` 并未把翻转队列压浅；
  这 ~30ms 更像 DWM 合成/窗口 flip 链路的固有深度（当前 waitable swapchain 只靠软件 floor 定时、
  没走 `WaitForSingleObjectEx` 等待路径）。

### 15.3 2b 画面异常（闪烁 + 鬼影）的定位

- 只有 MAXLAT=1 出现；2a（同 exec-worker、MAXLAT=3）正常。元数据两边都无违例 ⇒ 时序/队列顺序型隐患。
- 节奏指标恶化（2b vs 2a）：`[own] pacer floor` late 10 → 26/s 持续上升；
  batch_period p99 36.42 → 38.28ms；flip 间隔 >20ms 2 → 5；present 间隔 p99 9.98 → 10.86ms；
  `[own] take` avg 1.6–8.6 → 2.0–10.8ms。队列被压到接近干涸。
- 机制（推断）：presenter 的批 N 帧拷贝与 worker 线程提交的 Execute(N+1) 在同一条 D3D12 队列上
  跨线程提交；Execute(N+1) 对 `realTex[N]`（previous）做状态迁移并写 `outs[parity(N+1)]`，
  presenter 拷贝在 `commonScratch` 下对 realTex 不带 barrier。MAXLAT=3 时 3 帧队列余量掩盖了
  跨线程 order 差异；MAXLAT=1 时余量消失，出现读到旧内容/状态不一致 ⇒ 闪烁/鬼影。

### 15.4 决定

1. **MAXLAT 保持 3**（`cons_2077.bat` 默认）。`cons_2077_lat2a/2b.bat` 仅作实验保留，不要日常用。
2. **`MGPU_OWN_EXEC_WORKER` 默认保持关**：无延迟收益、且引入跨线程同队列提交风险；
   默认路径（exec 在 presenter）与 lat1 一致。
3. 后续压 30ms 的方向不再是 maxlat：
   - 验证 waitable swapchain 正确用法（Present 前 `WaitForSingleObjectEx` vs 软件 floor）；
   - 排查 swapchain/DWM 合成/independent flip 路径；
   - WGC/DWM 到达 ~36ms（结构性，stream 颜色协议）；
   - 低 k（每档 −8ms vblank + tick 缩短）。

---

## 16. 延迟指标补充（2026-12-22 lat3：driver 帧时间线 + cap_fid 贯穿）

### 16.1 背景

- 2077 的 30fps 下 RTSS 33–34ms 只是**出帧周期**，不是输入延迟；真正输入→上屏还包含
  输入采样等待（0~33ms）、引擎（SimStart→PresentEnd ~21ms）、Present 之后 GPU 收尾/DWM/WGC
  （~33–37ms）以及消费端批展开/k 帧/翻转（~55ms）。
- 2077 自己不调用 `NvAPI_D3D_GetLatency`（`reflex_sleep.csv` 里从来没有 `get_latency` 行），
  而该接口正好返回每帧 driver 时间线：`inputSample → simStart/End → submitStart/End →
  presentStart/End → driverStart/End → osRenderQueueStart/End → gpuRenderStart/End`
  以及 `gpuActiveRenderTimeUs / gpuFrameTimeUs / crossAdapterCopyTimeUs / aiFrameTimeUs`。

### 16.2 本轮落地（纯观测，不改变行为）

1. **`src/producer/reflex_hook_win.cpp`（fakerFG.dll）**
   - 新增主动轮询：在每帧 `hook_sleep`（游戏线程 Reflex Sleep 点）里调真实
     `NvAPI_D3D_GetLatency`（version=`(1<<16)|sizeof=0x13C28`），把上次之后的新帧
     （最多 8 条/次，按 frameID 升序）写入 `reflex_sleep.csv` 的 `kind=get_latency` 行；
     字段：`frame,input,sim_s,sim_e,submit_s,submit_e,present_s,present_e,drv_s,drv_e,osq_s,osq_e,gpu_s,gpu_e,gpu_active_us,gpu_frame_us,cross_us,ai_us,camera_us`。
   - 失败只记前 3 条 `get_latency_err status=.. ver=..`。
   - 开关：`MGPU_REFLEX_GETLAT`（默认 1，且需 `MGPU_REFLEX_LOG` 打开；设 0 关闭）。
   - 原游戏自己调 `hook_get_latency` 时也复用同一套多帧落盘格式。
2. **消费端 cap_fid 贯穿**
   - `pacing_trace.csv` 末列新增 `cap_fid`（本批颜色的 marker frame_id）。
   - `flip_trace.csv` 末列新增 `cap_fid`（own presenter 每帧行；host 在 present 前
     `own_presenter_set_cap_fid(own, h.cap_fid)` 传入），可与 `wgc_trace.csv.frame_id` 直接 join。
   - `lat_pres`（`[lat] real_at_present`）改用 present 前快照的 `lat_fid0/lat_qpc_ms0`，
     避免 present 期间并发 drain 改写共享字段的竞态。
3. **分析脚本 `tools/perf/win/analyze_latency_ledger.py`**（已复制到
   `E:\mgpu_trackb_test\bench\perf\`）
   - 用法：`python analyze_latency_ledger.py <log_dir>`；自动在 `<dir>` 或 `<dir>\2077` 找
     `reflex_sleep.csv`，并读取同目录的 `wgc_trace.csv` / `flip_trace.csv`。
   - 输出：GetLatency 各段 p50/p90（含 `presentEnd→gpuEnd`、`input→gpuEnd`、`input→osqEnd`、
     `input→presentEnd` 等）、clock check（`getLatency.sim_s − marker.SIM_START`）、
     `TRIGGER_FLASH → RENDERSUBMIT_START/PRESENT_END`、WGC `pickup−sysrel`、
     以及 `cap_fid` join 的 `pickup→realPresent`。

### 16.3 运行/部署（lat3）

- 已重编并部署：`bin\mgpu_vrr_host.exe`、`bin\fakerFG.dll`、`bin\xess_mfg_producer.dll`
  以及 2077 game dir（`dxgi.dll`/`nvngx_dlssg.dll`/`fakerFG.dll`/`xess_mfg_producer.dll`）；
  PBZ dir 同步更新 `dxgi/fakerFG/nvngx_dlssg/xess_mfg_producer`。旧文件备份 `*.lat3`。
- 2077 `mgpu_shim.ini` 的 trace 路径由 `logs\wgcverify4\2077` 改为 `logs\lat3\2077`
  （备份 `mgpu_shim.ini.lat3`）；`MGPU_REFLEX_GETLAT` 默认开，无需新增 ini 行。
- 2077 采集：启动游戏进重场景后跑 `E:\mgpu_trackb_test\cons_2077_lat3.bat`
  （日志 `logs\lat3\`，含 `wgc_trace.csv`；pacing/flip trace 由 `bin\mgpu_shim.ini` 打开）。
  跑完后：`python E:\mgpu_trackb_test\bench\perf\analyze_latency_ledger.py E:\mgpu_trackb_test\logs\lat3`。
- 已做的快速验证：harness 短跑确认新 `flip_trace.csv`/`pacing_trace.csv` 表头带 `cap_fid`、
  消费端启动/退出正常；`get_latency` 行需 2077 真机（游戏调用 Sleep 点）才会产生，待下一轮 2077 跑后确认。

### 16.4 lat3 首跑结果与修正

- `logs\lat3`（已归档为 `logs\lat3_a`）消费端数据正常：`cap_fid` 列生效；
  `capture−tag` p50 37.6ms、`pickup−sysrel` p50 0.5ms、`pickup→realPresent` p50 35.6ms（cap_fid join，n=892）、
  游戏侧 `SimStart→PresentEnd` p50 9.7ms（p90 32.2ms）、`present dur` p50 0.79ms；
  `analyze_flip_trace`：flips 3603 / dPres 3595 / dRefr 3614（ratio 0.9947，lost_win_max=3）。
- **`get_latency` 行为 0**：原因不是轮询没跑（`sleep` 8437 行），而是 2077 从不调用 GetLatency ⇒
  `hook_query` 从未被问过 `kIdGetLatency`，`g_real_get_latency` 一直为空，poll 直接 return。
  已修：poll 第一次运行时自己 `g_real_query(kIdGetLatency)` 解析真实函数指针（失败记 `get_latency_err status=no_fn`）。
  重编 `fakerFG.dll` 已部署到 bin/2077/PBZ；2077 ini 路径改到 `logs\lat4\2077`，
  新脚本 `cons_2077_lat4.bat`（显式 `MGPU_REFLEX_GETLAT=1`）。等下一轮 2077 重启后跑 lat4。

### 16.5 lat4 结果与诊断埋点（lat5）

- `logs\lat4`（归档 `logs\lat4_a`）消费端数据正常：`capture−tag` p50 39.6ms、`pickup−sysrel` p50 7.8ms、
  `pickup→realPresent` p50 39.1ms；游戏 markers：`SimStart→SimEnd` 4.6 / `SimEnd→SubmitStart` 0.1 /
  `SubmitStart→SubmitEnd` 7.6 / `PresentStart→PresentEnd` 1.5 / `SimStart→PresentEnd` p50 13.6ms (p90 34.7)；
  `TRIGGER_FLASH→PRESENT_END` p50 16.67 p90 21.19；`analyze_flip_trace`: flips 3840 / dPres 3833 / dRefr 3855 (0.9943, lost_win_max=4)。
- **lat4 的 `get_latency` 仍是 0 行、0 errs**：已确认 fakerFG 19:07 版（带 `no_fn` 解析）确实被加载、
  `sleep` 行 7072 条且 `dev` 非空。0 行 + 0 errs 只可能是：(a) `g_getlat_on=false`（直接 return，无日志），或
  (b) `GetLatency` 返回 NVAPI_OK 但报告全空（`log_latency_report` n==0 静默）。
- 已加诊断（19:13 版 fakerFG，已部署 bin/2077/PBZ）：`install_if_possible` 写一条
  `init_diag log_on=.. getlat_on=.. getlat_cfg=..`；`poll_get_latency` 前 5 次调用写
  `get_latency_diag status=.. ver=.. fn=.. realq=.. nz=.. minfid=.. maxfid=..`；`no_fn` 错误带 `realq=%p`。
- 2077 ini 路径改 `logs\lat5\2077`，新脚本 `cons_2077_lat5.bat`。下一轮重启 2077 跑 lat5 即可定位。

### 16.6 结论（lat5 不再追 GetLatency）

- 双重补帧链路（游戏 DLSS-G fake + 我们消费端 WGC/XeFG 自持呈现 120Hz）会破坏 NVIDIA 的
driver latency 统计：`NvAPI_D3D_GetLatency` 拿到空报告（lat3/lat4：0 行、0 errs；`g_getlat_on` 与
  函数指针均已确认可达），与“开 Lossless Scaling 补帧时 NVIDIA OSD 延迟数据全 NaN”现象一致。
  不再追该接口；`MGPU_REFLEX_GETLAT` 默认改 0（保留 opt-in 诊断代码：init_diag / get_latency_diag）。
- 现有延迟账本（lat3_a/lat4_a，自持呈现，k=3/4，120Hz 输出）仍成立：
  - 游戏内 markers：`SimStart→PresentEnd` 9.7–13.6ms（p90 32–35）；其中 `SimEnd→SimStart` 4.6、
    `SubmitStart→End` 6.2–7.6、`PresentStart→End` 0.8–1.5；`TRIGGER_FLASH→PRESENT_END` 6.3–16.7ms；
  - `tag→WGC sysrel` 37.6–39.6ms（p90 52）；`pickup−sysrel` 0.5–7.8ms；
  - `pickup→realPresent` 35.6–39.1ms（cap_fid join）；`realPresent→flip` ≈30–36ms；
  - 合计 `SimStart→上屏 ≈115–125ms`，再加物理输入→下一帧 SimStart 的采样等待 0–33ms。

### 16.7 2026-12-22 复算：tag 位置与 WGC sysrel 的对齐关系

- `tag` = `mgpu_publish_eval`（DLSS-G Evaluate 调用）里的 `GetTickCount64()`，经 `g_meta.qpc_ms`
  由 Present 前的 `present_marker` 盖到最终后缓冲（game CPU 时间，不是 GPU timestamp）。
- lat4_a 用 reflex markers 对齐（同一 QPC 时钟）：tag 在 `SimStart + 17.6ms`、`SimEnd + 5.2ms`、
  `PRESENT_END − 4.3ms`（p50）。⇒ `tag→PresentEnd ≈ 4ms`，`PresentEnd→sysrel ≈ 35ms`。
- **关键**：2077 lat3_a/lat4_a 的 WGC `sysrel` 与游戏 Present 强对齐：`sysrel − 最近 PresentStart`
  p50 −2.0/−3.6ms（即落在某个 Present 结束后 2–4ms），而这两个 Present 是 **下一帧** 的 Present
  （present 间隔 p50 33.4ms；tag 后 0–10ms 有一个 Present，sysrel 在 ~1 tick 后的另一个 Present 之后）。
  同一套 WGC/消费端下复现台是 `sysrel − 最近 Present` p50 +7.4ms、`PresentEnd→sysrel` 12–19ms。
  ⇒ 2077 的 ~35ms hop ≈ **一个游戏帧周期（tick）**，不是固定 25ms 的 GPU FG 耗时；
  同轮 `gpu_busy_2077.csv` busy p50 19.4ms（p90 22.5）、wall p50 29.6ms。
- 待验证：是 2077 窗口的 DWM/WGC 合成晚一帧（例如全屏/HDR/被遮/跨卡合成），还是 DLSS-G 模式下
  引擎/Streamline 的 Present 调度（或 present_trace 与 WGC 窗口不是同一条 swapchain）。
  已在 `dxgi_hook_win.cpp` 的 `present_done` 行追加 `sync=.. flags=.. sc=%p` 以区分 swapchain
  （fakerFG 已重编部署；2077 ini 仍指向 `logs\lat5\2077`）。下一步可做：固定 30fps 下降低 GPU 负载
  （DLSS 性能/1440p）看 `PresentEnd→sysrel` 是否仍 ≈ tick；若仍 ≈ tick → WGC/DWM 或 Present 调度，
  若随 GPU busy 下降 → GPU 收尾。

### 16.8 lat5 结果（单 swapchain + Present(0, ALLOW_TEARING)）

- `present_trace.csv` 新字段 `sync/flags/sc`：2077 全程**只有一个 swapchain**（`sc=...DF70`，8881 次 Present 全同）；
  Present 参数为 **`sync=0 flags=0x200`（ALLOW_TEARING）**，dur ~0.6ms；消费窗口内 present 间隔 p50 33.0ms（p10 25.4/p90 35.4）。
- marker 对齐（lat5，n=1456）：`tag−SimStart` 16.63ms、`tag−SimEnd` 5.24ms、`PRESENT_END−tag` **3.34ms**（p90 14.2）；
  `tag→sysrel` p50 **38.73ms**；`SimStart→PresentEnd` p50 7.81（p90 31.1）。
- `sysrel − 最近 PresentStart` p50 −4.52ms（p10 −6.5/p90 −0.2）；`sysrel − 上一 PresentEnd` p50 **4.31ms**
  （p10 1.7/p90 12.3）⇒ `sysrel` 落在某个 Present 结束后 ~4ms；逐帧看该 Present 是**下一帧**的 Present
  （tag+3.3ms 是本帧 PresentEnd，+33ms 后是下一帧 PresentEnd，再 +~2.4ms = sysrel）。
- 单 swapchain 排除“多 swapchain 混算”；`tag→PresentEnd` 仅 ~3.3ms 排除“25ms 固定 FG CPU 段”。
  但 `PresentEnd→sysrel ≈ 35ms` 仍与两种解释兼容：(A) GPU 收尾（gpu_busy p50 19.4ms）+ WGC/DWM ~12–15ms
  ≈ 33ms，恰好≈tick；(B) WGC/DWM 实际晚一帧交付（≈tick+2–4ms）。
  决定性 A/B：固定 30fps 降低 GPU 负载（DLSS 性能/1440p）——A 会降到 ~15–20ms，B 仍 ≈30–35ms。
- 消费端配套（lat5）：`pickup−sysrel` p50 4.75、`pickup→realPresent` p50 35.5、
  `analyze_flip_trace` flips 5758 / dPres 5750 / dRefr 5781（0.9946，lost_win_max=6）；out≈120 @k=3/4，pair2 100%。
- 另注意：2077 是 `Present(0, ALLOW_TEARING)`（vsync off），复现台 harness 是 `Present(1,0)/(0,0)` flags=0；
  可给 harness 加 tearing 形态做 A/B，看是否 tearing/WGC 路径造成一帧延迟。

### 16.9 低负载 A/B（lat5 第二轮：DLSS 超级性能档，30fps 上限不变，k=4/120Hz）

- `gpu_busy_2077.csv`：busy p50 **8.5ms**（p90 9.0，wall p50 33.3）——高负载 lat4 是 19.4ms。
- marker/present 对齐（wgc 853 行，present_trace 单 swapchain、`Present(0,ALLOW_TEARING)`）：
  - `tag→sysrel` p50 **17.0ms**（高负载 38.7ms）；
  - `tag→其帧 PresentStart` p50 4.4ms，`PresentEnd→sysrel` p50 **11.4ms**（p90 19.0，高负载 35.4ms）；
  - `(tag, sysrel)` 之间只有 1 个 Present 的占 825/853（高负载时基本是 2 个 → sysrel 落到下一帧 Present 后）；
  - `sysrel − 最近 PresentStart` p50 −12.2ms（即其自身 Present 之后 ~11ms，恢复正常 WGC 时序）。
- 消费端：out 120 @k=4、pair2 100%、`pickup→realPresent` p50 44.9ms、`[lat] real_at_present` ~62ms（高负载 ~79–89ms）；
  `analyze_flip_trace` flips 3499/dPres 3494/dRefr 3495（ratio 0.9997，lost_win_max=1）。
- 结论：高负载的 ~35ms `PresentEnd→sysrel` = **GPU 渲染尾（busy ~19ms 中 Present 后剩余部分）+ DWM/WGC ~11–15ms**；
  低负载后降到 11.4ms（≈复现台 12–19ms 基线）。之前“sysrel 对齐下一帧 Present”是因为 GPU 尾 + WGC ≈ tick（33ms）的巧合；
  不是固定 25ms 的渲染卡 FG 开销，也不是 WGC 恒晚一帧。
- 注意低负载下 UE5 渲染管线呈跨帧重叠：`SIM_START(N+1)` 出现在 `PRESENT(N)` 之前（高负载时是 SIM_START(N+1) 在 PRESENT(N) 之后）；
  因此 tag 的帧归属要用 present_trace 匹配（tag→下一个 Present），不能按 SIM_START 时间段划分。

### 16.10 方案 A（`MGPU_OWN_ASYNC=1`）实现 + 复现台 A/B（2026-12-22 晚）

- 已按 `71` §3 落地（默认关）：多槽批环（默认 4 槽，每槽 real/hud/outs+DIRECT alloc/list）、worker 侧
  `acquire→A(COPY 队列)→B(Execute)→submit(Signal execFv)`、presenter 只做 `present_slot`（首帧 `queue->Wait(execFv)`，
  批末 Signal 释放槽；fvMu 串行化 `ExecuteCommandLists+++fv+Signal`）；`flip_trace` 新增 `t_pcall_us/cs_ready_us`；
  `analyze_latency_ledger.py` 增加 pickup→gen0 PresentStart/flip、gen0→real 等输出。
- 复现台（fr_harness 30Hz/120Hz，PF_THREAD=1，12s，`logs\h_*`）：
  - legacy depth1 棘轮关：`pickup→gen0 PresentStart` 3.2ms、pickup→gen0 flip 3.8ms、sysrel→real 22.1ms；flip trace PASS（ratio 0.9985）；
  - async depth1 棘轮关：2.8 / 3.5 / 21.8ms；PASS（ratio 0.9954）；`pickup→batch ready` 0.64ms、`ready→gen0 pcall` 6.0ms（floor 网格）；
  - async depth2（或棘轮自动升档）：pickup→gen0 25–62ms、sysrel→gen0 +19~55ms —— **深交接队列 = 直接加输入延迟**（FIFO+credit 相位），
    与预期相反；因此 async 默认不改 `MGPU_PF_DEPTH` 且默认关棘轮（`MGPU_PF_RATCHET=1` 仅实验）。
- 部署：`bin\mgpu_vrr_host.exe` 20:11 构建（旧 `.lat5b`）；新增 `run_harness_one.bat`、`run_async_harness_smoke.bat`、
  `run_ab3*.bat`、`cons_2077_lat6.bat`（async 真机，logs\lat6）。
- 未决：2077 低/高负载 lat5 vs lat6 实测与画面人工确认；`pickup` 口径（harness drain vs 2077 WGC lane arrival）需先对齐再比较。
- 真机首跑（lat5b vs lat6）：lat6 重复帧 → 根因 async 槽 acquire 恒取 slot0（`real==prevReal, rs=prevRs=0`，等价 self-pair）；
  修复为轮转取槽 + 跳过 `asyncLastExec`（`own_presenter_win.cpp`），复现台确认 `rs=0 prevRs=3` 与 legacy 同形；待重跑 2077 lat6 复验。
- 2077 真机复测（修复后 lat5b vs lat6）：两轮画面均正常；lat6 ratio 0.9945/lost_win_max=4（lat5b 0.9927/6）；
  `pickup→gen0 PresentStart` 6.75→6.56ms、`pickup→real` 32.44→32.34ms（持平）；async `pickup→ready` 0.73ms、`ready→gen0` 5.83ms（= floor 网格等待）。
  结论：depth1 下方案 A 性能持平无额外收益；剩余大头在 Present→flip (~24–30ms) 与 WGC/DWM ~11ms（方案 B/C）。
