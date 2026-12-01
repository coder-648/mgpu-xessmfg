# DESIGN：双卡 FG 链路的显式状态机（OFF / ARMED / RUN / SUSPEND / FAULT）

> 版本：0.1.76（consumer）。生产侧 fakerFG/producer 仍是 0.1.67 构建，协议不变。
> 目标只有一条：**producer 侧被 fakerFG 门控中止 FG 时，后续链路整体走 1X 通道** ——
> 必要的环节继续，不必要的环节关闭。

---

## 1. 问题重述（为什么是状态机）

fakerFG 的门控是**单向广播**：`slDLSSGSetOptions(mode=eOff)` → `g_stage.game_enabled=false`
→ `xefg_capture_disable()` → producer **停止发布**。consumer 拿不到“FG off”这个事件，
只能观测“没有新 publication”。

0.1.68–0.1.75 把这件事做成了**每拍重算的布尔表达式**：

```text
1x = gate_off(停发 >200 ms) || loading_safe(CPU>90% 500 ms) || !pair_ready
```

它有三个结构性问题：

1. **没有边沿**。`flush ready / 重置配对 / SetEnabled(0|1) / 恢复 interp` 这些“一次性动作”
   只能散落在调用点，漏一处就出现“先启用再发现没有输入”的窗口 —— 03:19 的 8 条
   `Failed to allocate ... BACKBUFFER/DEPTH` 正是这个窗口。
2. **没有故障态**。Present 卡 1 s 只写一行日志，`SetEnabled(1)` 失败也只是日志。
3. **各个下游各自拼条件**。`!g_df_1x_mode` 出现在 12 处，语义各不相同（tag / interp /
   预取 / upsample / XeLL / 请求掩码 / 节拍），任何新增环节都要重新推导一遍。

状态机把“现在走哪条通道”变成**一个变量**，下游只读它的派生出量。

---

## 2. 状态定义与转移

```text
OFF       producer 没有 publication（游戏 DLSS-G off / 菜单 / 启动），或强制 1X
ARMED     有新 publication，但还没有 N 个连续 verified pair（保持 1X，只做配对检测）
RUN       verified pair 达成，XeFG enabled，正常 FG
FAULT     XeFG 启用 / Present 失败：强制 1X，默认不再重试
```

`SUSPEND`（CPU 高压）在 0.1.78 被**删除**：判定“渲染卡还能不能生成”的地方只有渲染卡的
FG 门控一处，加载/菜单本来就会让 fakerFG 关掉 DLSS-G（→ producer 停发 / `fg_enabled=0`
→ OFF）。消费卡用系统 CPU 去猜、再从消费卡反控渲染卡的 FG 门控，信号本身不相关；
之前需要它，是因为 1X 链路还不完整。详见 §3.5。

转移优先级（`df_fg_fsm` 里的 if 顺序，就是优先级）：

```text
FAULT（sticky）
  > force_off        --df-force-1x / 控制器 k=1
  > 门控 off(OFF)    显式 fg_enabled=0，或（老 producer）停发 > gate_ms（默认 200 ms）
  > RUN / ARMED      连续 verified pair 数
```

### 2.1 每个状态的下游行为（单一真源）

| 环节 | OFF | ARMED | RUN | FAULT |
|---|---|---|---|---|
| `g_df_1x_mode`（1X 通道） | 1 | 1 | 0 | 1 |
| XeFG `SetEnabled` | 0 | 0 | 1 | 0 |
| `fg_set_interp` / dyn-mfg | 拒绝 | 拒绝 | 允许 | 拒绝 |
| marker 配对（CPU） | **关** | 开 | 开 | 仅 `--df-fault-retry` |
| 跨卡预取 / `request_mask` | 0 | 0 | 全量 | 0 |
| MV/depth/colour 拷贝 | 无 | 无 | 有 | 无 |
| tag / present id | 无 | 无 | 有 | 无 |
| upsample / UI unblend / XeLL | 跳过 | 跳过 | 正常 | 跳过 |
| 重复帧 | 不丢 | 不丢 | 丢 | 不丢 |
| 节拍 | arrival + 地板 | arrival | VRR/fixed/beat | arrival + 地板 |
| credit/ACK drain | 每 100 ms | 每 100 ms | 正常 | 每 100 ms |
| WGC 捕获 / 真实颜色上屏 | **继续** | **继续** | 继续 | **继续** |

“必要环节继续”落在这四行：捕获、真实颜色上屏、Present、credit/ACK + 地板节拍。
1X 通道里一次 Present 只做“真实帧上屏”，没有任何 XeFG 分配。

### 2.2 输入 / 输出（纯函数）

```cpp
struct DfFgIn {   // 这一拍已经知道的事实
    bool pub_alive, pub_fresh;   // 本会话有发布 / 门控认为 FG 正在跑
    bool fault;                  // XeFG 启用/Present 失败（粘性）
    bool force_off;              // --df-force-1x / 控制器 k=1
    bool retry, rearm_ok;        // FAULT 的重试开关与冷却
    int  pair_run, miss_run;     // 连续 verified pair / 连续 miss
    int  pair_run_need, miss_drop;
};
struct DfFgOut {  // 下游八个环节的启停
    int  state;
    bool onex, pair_work, xefg_on, tag, prefetch, changed;
};
DfFgOut df_fg_fsm(int state, const DfFgIn& in);
```

`changed == true` 的那一拍才做一次性动作：flush ready、重置配对、`SetEnabled`、
恢复 interp、写状态日志。这就是“边沿”。

调用方（160 presenter 循环）只做三件事：填输入、存输出、在 changed 时执行动作。

---

## 3. 关键定义（回答交接文档 §6 的问题）

### 3.1 门控真源：游戏侧 `fg_enabled` 的显式广播（0.1.77 起）

链路：`slDLSSGSetOptions(mode=eOff)` → fakerFG `xefg_capture_disable()` →
`producer_game_fg(false)` → producer `DfSync::fg_enabled = 0` + `fg_valid = 'FFGN'`；
producer 每次**发布**时置 1（发布本身就是“FG 在跑”的证据）。

consumer：`gate_off = fg_valid ? (!fg_enabled || 停发 > 500 ms) : 停发 > 200 ms`

- `fg_valid` 是 magic：老 producer（v4 及以前）从不写它 → 退回 0.1.76 的推断，
  混装组合的行为不会更差；producer 崩溃时 500 ms 兜底仍然成立。
- OFF 边沿从 200 ms 变成**立即**：菜单里不再先按旧帧上屏一次再切 1X。
- `fg_epoch` 每次变化 +1（`K_fg_flag_epoch`），离线可以把状态时间轴对齐到游戏事件。
- 不动 `kSharedVersion` / `kDfSyncVersion`：字段追加在 `DfSync` 末尾，偏移不变
  （与 `pub_ring` 的处理一致）。fakerFG → producer 走 api **v5** 的
  `set_game_fg`，老 producer 由 `version >= 5` 检查安全跳过。

### 3.2 verified pair 的定义

`lp.verified`（marker 精确匹配 + slot 有效 + payload 有效）**且**该帧能给出可用
MV（producer MV 或本卡光流）。进 RUN 要求**连续 N=2**（`--df-pair-run=`）：

- N=1 就是 0.1.75，实测首个 publication 可能是冻结/1x 帧；
- N=2 的代价是 1X 多 2 帧（120 Hz 下 ~17 ms），换来“启用 XeFG 时输入一定连续”。

**进 RUN 时的 interp 恢复**：`fg_set_interp` 在 1X 里一律拒绝，所以 init
（`fg_apply_interp("after SetEnabled")`）那次实际没生效，`g_fg_interp_actual` 还停在默认 1。
因此**首次**进 RUN 调 `fg_apply_interp("FSM RUN (first)")`，把
`--interp` / `--dyn-mfg` / `--interp-start` / `--df-no-interp` 这一套配置补上；
之后的 RUN 才回到“恢复控制器当前的 k”。

RUN 里不靠 pair_run 退出，靠 `--df-pair-drop=30`（连续 miss）。gate 停发 200 ms
会先命中 OFF，所以 miss_drop 只是“还在发布但配不上”的兜底，不会与 gate 抢。

### 3.3 启动 / 菜单 / 分辨率切换

- 启动：状态初值 OFF（= 0.1.73 的“首个 publication 前直接 1X”），XeFG 从一开始
  `SetEnabled(0)`，永远不会在没有输入时分配。
- 菜单/暂停：游戏关 DLSS-G → producer 停发 → 200 ms 后 OFF；配对也一起关。
- 加载：SUSPEND（固定 60 Hz）。
- 分辨率/渲染尺寸变化：`generation` 变化 → 发布中断 → OFF → 重新 ARMED，
  新尺寸的第一个 verified pair 到位才回 RUN（`K_layout_changes` 可见）。

### 3.4 FAULT 的触发与恢复

触发（任一）：

1. 进入 RUN 时 `SetEnabled(1)` 返回非 `XEFG_SWAPCHAIN_RESULT_SUCCESS`；
2. RUN 中一次 Present `>= --df-fault-present-ms=`（默认 250 ms）。
   这是唯一可靠的观测：库自己的 `xefg error:` 只打到 stdout，我们拿不到返回值。

默认 **sticky**：FAULT 不自动重试。一次分配失败之后设备/VRAM 已进入退化状态，
再 `SetEnabled(1)` 只会把 1 s 卡顿再来一次。恢复方式：

- 重启游戏/consumer（最干净）；
- `--df-fault-retry[=ms]`：冷却（默认 5 s）+ **新的 verified pair**（N=2）才回 ARMED，
  再按 ARMED→RUN 正常启用。冷却与 pair 两个条件缺一不可。

### 3.5 为什么取消 CPU 高压检测（0.1.78）

“CPU > 90%”从来不是“渲染卡需要停 FG”的判据，它是**消费卡**用系统 CPU 去猜**另一个
进程/另一张卡**的状态，再去反控渲染卡的 FG 门控 —— 信号与决策对象不相关。

更正确的做法（本版采用）：**门控真源只有渲染卡的 FG 门控一处**。加载场景本来就会让
fakerFG 关掉 DLSS-G（或干脆不再 Evaluate），于是 producer 停发 / `fg_enabled=0`，
consumer 自然进 OFF 走 1X。之前需要 CPU 兜底，是因为 1X 链路还不完整（会冻帧、
四角白点、Present 1 s），并不是因为 CPU 是有效信号。

所以 0.1.78 删除了：系统 CPU 采样、`--df-loading-60` / `--df-loading-cpu=` 的行为、
`SUSPEND` 状态，以及 `K_sys_cpu_pct` / `K_loading_safe` / `K_loading_enters` /
`K_safe_frames` 指标。两个旧开关仍被识别（打一行 `retired (0.1.78)`），历史脚本不用改。

### 3.6 1X 的节拍 = arrival-driven

1X（OFF/FAULT）不锁固定节拍：有新帧就按真实帧率上屏（slot=0，`Present sync=1`），
没有新帧时由 `--df-vrr-floor`（默认 60 Hz）的地板补上一帧，避免掉到面板 VRR 下沿以下。

历史：0.1.70–0.1.76 曾在 loading safe 里锁 16.7 ms 固定 60 Hz（怕 OLED 在 LFC 区间闪），
实测固定节拍会与自己的 tick、Present 队列、面板 LFC 切换的相位相撞，引入别的抖动；
0.1.77 先收回“固定 60”，0.1.78 连那个状态一起删除。

### 3.7 1X 的呈现路径 / UI / HDR

1X 直接上屏 WGC 真实颜色（含菜单 UI），HDR 走既有的 scRGB 路径，不做任何
unblend/upsample。因为 1X 不打 tag、不改 interp、不做跨卡拷贝，
所以 UI/HDR/分辨率变化都不会留下“上一状态”的资源引用。

### 3.8 统一已有开关

| 开关 | 归属 | 说明 |
|---|---|---|
| `--df-force-1x` | `force_off` → OFF | 强制 1X 也走同一条通道（含 ACK drain），不再是平行分支 |
| `--df-fg-off`（控制器 k=1） | `force_off` → OFF | 同上 |
| `--df-no-interp` | 不进 1X | 测量模式：XeFG 保持 enabled、interp=0，每个 Present 出真实帧 |
| `--df-pace=fixed` / `--df-beat` | 与 FSM 正交 | 只影响 RUN 的节拍；1X 一律 arrival-driven + 地板 |
| `--df-loading-60` / `--df-loading-cpu=` | **已停用** | 0.1.78 起只打一行 retired（见 3.5） |

### 3.9 1X 里的 HDR 编码与四角时空码（0.1.77）

1X **不跳过** convert pass：`scRGB -> BT.2020/PQ (R10G10B10A2)` 的编码一直在这个
pass 里（`100_convert_warp.inc` 的 `conv_constants` + `050_shaders.inc` 的 `ps_main`），
与 1X/配对状态无关。

原来只有**四角时空码的回填**依赖“最近解出过 marker”（250 ms 窗口），而 0.1.76 让
OFF/SUSPEND 不再解码 marker → 真实颜色直接上屏时四角会冒出白点。0.1.77 改成：

- 1X（OFF/ARMED/FAULT）**盲填**：位置/尺寸固定（`w/32` 起 8x8），
  即使画面上没有 marker，也只是把 8x8 的邻块抄过去，肉眼不可见；
- RUN 仍按“最近解出 marker 的 250 ms 窗口”判断（原行为）；
- `marker_repair_off.on` 仍是 A/B 总开关。

### 3.10 1X 的 OSD / 指标（0.1.79）

1X 里 `g_fg_interp_actual` 还是**上一次 RUN 留下的值**（3/4），直接拿来显示或上报就是假数据。
0.1.79 把所有“显示/上报”的地方按 1X 校正：

| 位置 | 1X 下 |
|---|---|
| OSD 倍率 `x%u` | **x1**（不是 interp+1） |
| OSD 状态 | 直接写 `1X OFF` / `1X ARMED` / `1X FAULT`（RUN 显示 `FG`，XeFG 未启用显示 `FG(off)`） |
| OSD 输出 fps | 不变：swap-chain 实际 presents/秒，每张真实帧 1 次 |
| OSD `in fps` / `game ms` | 由 **WGC arrival** 喂 `note_game_input()`（1X 不配对，配对路径不会喂） |
| OSD 跨卡预算 `in xxMB x.xG` | **不显示**（request_mask=0，stream_bytes 停在最后一次发布上） |
| OSD `mvN %` / pair health | 换成 `pair <verified>/<need>`（mvN 只在配对成功时累加，1X 会冻结） |
| metrics `k` | **1**（windows.jsonl 的 content 分析不再把 1X 当成 x3） |
| `K_hold_frames` / `K_frozen_ms` | 按 1 张/拍算（原来乘 interp+1，1X 下高估 3 倍） |
| HITCH 的 `expect` / `out:` 的 `expected` | 按 1 张/拍算（否则正常 1X 被判成 HITCH / “OUTPUT FRAMES MISSING”） |
| `game clock: target` / present-cap 提示 | 按 1 张/拍算；present-cap 提示只在 RUN 出现 |

`K_fg_state` / `K_1x_mode` / `K_pair_work` 仍是判断 1X 的第一手信号，OSD 的状态文字与它们一致。

### 3.11 fakerFG 的“强制无边框”与 VRR 黑屏（0.1.80）

现象：VRR 下周期性黑屏闪烁（FreeSync ON 后减轻但仍存在）。

嫌疑（本轮已改）：`faker_fg/proxy_dxgi.cpp` 的 `IDXGIFactory2::CreateSwapChainForHwnd`
里有一段**无条件**的“FG 链必须 windowed”改写（从 OptiScaler 的 FGXeFGForceBorderless 抄来）：

```text
标题请求 FSE (fs->Windowed == FALSE)
  -> fakerFG 用 Windowed=TRUE、去掉 ALLOW_MODE_SWITCH、Scaling=STRETCH 建链
  -> 标题随后自己 SetFullscreenState(TRUE)（ForceBorderless 默认关，转发）
  -> 链被真正切到 FSE：又一次模式切换
```

双卡 capture lane 里 **fakerFG 不生成任何帧**（FgOutput=Capture，生成在消费卡上），
这一段没有任何收益，却让“建链 windowed + 随后切 FSE”成为两次模式切换 —— VRR 下正好
表现为黑屏闪烁。它也从别的产品形态带进来了 `Scaling=STRETCH` / 丢掉 ALLOW_MODE_SWITCH
的副作用。

0.1.80：

- `xefg_generates_in_process()`（只看配置：`FgOutput==XeFG && FgInput!=0`）；
- `force_borderless()` 在 capture lane **默认返回 false**（profile 里的 Dead Space/Metro
  默认值不再生效）；ini 里**显式**写 `ForceBorderless=1` 仍然尊重（`force_borderless_explicit`）；
- `CreateSwapChainForHwnd`：只有 `xefg_generates_in_process() || force_borderless()` 才把
  FSE 改写成 windowed；否则标题请求 FSE 时**直接透传**（它的链、ALLOW_MODE_SWITCH、
  Scaling、SetFullscreenState 全部原样），日志
  `dxgi: title asked exclusive fullscreen - keeping its own chain ...`。

边界（必须知道）：真正的 FSE 下消费卡的 overlay 无法合成（FSE 绕过 DWM），所以
**FG 只能在无边框窗口下工作**（`HANDOFF` §4 的前提不变）。这条改动的意义是把“静默把链
换成 windowed 再让它切回 FSE”这个双跳去掉：现在要么（无边框）完全不触发，要么（FSE）
完全交给标题自己 —— 两种情况下都不再有半转换状态。

验收：VRR ON 下菜单/分辨率切换/alt-tab 不应再出现周期黑闪；日志里没有
`FG chain created windowed`（无边框游戏本来就不会有），FSE 游戏会出现上面那条
“keeping its own chain”。若仍闪，按 `P0_FLICKER` 的结论归因到面板 LFC。

### 3.12 4K MV/depth 重建把 AMD 卡打挂（0.1.81）

0.1.80 的第一次真机（df_95，04:28）只跑了 15 s 有效数据，之后整段是假的。日志：

```text
[lock] --up-target render: ... targets the game render size (low-res pair)
[lock] --upsample: reconstruction targets 3840x2160          <-- 还是 4K
[xefg error] Failed to allocate memory for a copy of BACKBUFFER
[lock] local input copy FAILED hr=0x887A0005 (format=10 2560x1440)   <-- DEVICE_REMOVED
[lock] XeFG FAULT: Present took 1000.8 ms ... -> 1X
0.1.75 的日志（03:19）里同样有 3 条 local input copy FAILED hr=0x887A0005
```

两个独立问题：

1. **`--up-target render` 从来没生效**。`frames[].render_w` 在这条链路上是 DLSSG 的
   **输出**尺寸（producer: `f.render_w = f.output_w = pr.width`），所以它一直等于 output。
   真正的“低分辨率对”是 MV/depth 的**流尺寸**（2560x1440 = 超分输入分辨率）。
   0.1.81 改成用流尺寸：在 4K 输出 + 1440p 渲染下，这个 pass 直接跳过
   （log: `pair already at the render size (2560x1440) - skipping the 4K rebuild`），
   tag 用 2560x1440 的对。想强制回到 4K 重建用 `--up-target output`（df_95c）。
2. **设备被移除后不应该继续跑**。0.1.81 把 `DXGI_ERROR_DEVICE_REMOVED / RESET /
   DRIVER_INTERNAL` 变成一个显式的失败态：`df_note_device_lost()` 打一行
   `consumer DEVICE LOST at <where>: hr=... reason=...`，并且 `run_frame_ex` 下一次进入
   就 `hard_exit`。0.1.80 在那种状态下又跑了 2 分钟，每次 Present ~1 s —— 看起来
   正好像“黑屏闪烁”，其实是已经死掉的设备。
   metrics 里多一个 `K_device_lost` / `K_device_lost_hr`。

注意：**这不是 0.1.80 引入的**（0.1.75 的日志里就有同样的 DEVICE_REMOVED），
0.1.80 只是第一次把它暴露成“跑满 120 s 的 1.3 fps 数据”。

### 3.13 黑屏闪烁：窗口/DWM 合成（0.1.82）

0.1.81 的低负载跑通了（`df_98` 全 PASS、162 个窗口、`K_fg_state` 0/1/2、无 DEVICE
LOST），剩下的唯一大问题是**黑屏闪烁**。原因不在门控，而在“我们的 overlay 能不能拿到
**independent flip**”：只有整块屏上只有一个可见的全屏窗口、且它用的是 flip 链，DWM 才会
把它直接扫出去，面板刷新率才跟着我们的 Present 走。0.1.80 的实测配置同时破坏了三件事：

| 破坏点 | 出处 | 后果 |
|---|---|---|
| `--overlay-layered`（`df__env.bat` 的默认 CAPTURE 里就有） | 040 `SetWindowLongPtr(ex\|WS_EX_LAYERED)` + `SetLayeredWindowAttributes` | 分层窗口永远只能走 DWM 合成 → 面板跟着 DWM，不跟我们的 Present |
| OSD 是**第二个 topmost 可见窗口**（压在 overlay 之上） | 070 `osd_update` / `assert_topmost` | 两个可见窗口 → 必须合成 → 没有 independent flip |
| 空闲时 `ShowWindow(SW_HIDE/SW_SHOW)` | 140 `lock_overlay_stall_gate`（无发布 >250 ms） | 每次都是一次 DWM 可见集合变化；实测 120 s 里 3 次，正好是菜单/加载切换 |
| 每 400 ms 把游戏窗口挪到 overlay 下面 | 070 `assert_topmost` | 每次都是 DWM 顺序变化，还把游戏抬进 topmost band |

0.1.82：

- `--overlay-layered` 默认关、并从 `df__env.bat` 的 CAPTURE 默认里删掉；打开时打印
  “a layered window can never be an independent-flip surface（这就是黑闪机制）”。
- **VRR 下默认不显示 OSD**（`--osd` 显式打开）。视觉验收脚本 `df_96` 显式带 `--osd`。
- **默认不再隐藏/显示 overlay**（`--overlay-hide-on-idle` 是 A/B 逃生口）：1X 通道
  本来就用 WGC 真实颜色持续上屏，藏起来没有任何收益。
- z-order：**不再搬动游戏窗口**；只在“游戏跑到我们上面、画面被挡”时把 overlay 抬到
  最前，且 2 s 最多一次；1X（菜单）里干脆不做。
- 生产端：capture lane **不再替换标题的 swap chain**（见 §3.14），游戏自己的 DWM/flip/
  HDR 语义完全不动。

验收：日志里不应再出现 `--overlay-layered`、`overlay hidden`、`WS_EX_LAYERED`；
`z-order: overlay stays above the game`；VRR 下画面不再周期性黑闪，`out: presents`
应接近 `expected`（不再 `OUTPUT FRAMES MISSING`）。

### 3.14 生产端 capture 输出：不再替换标题的 swap chain（0.1.82）

旧行为（`OwnSwapchain=1`，capture lane 也走）：`proxy_dxgi` 拿 libxess 建的链**替换**掉
标题的链，然后把 Present/ResizeBuffers 钩子装在我们那条链上。两个问题：

1. libxess 的链在 buffer 数/flag/HDR 处理上都和标题原来的不同 —— 等于我们改写了它的
   DWM/flip/VRR 语义（黑闪的另一半来源）。
2. 标题一旦重建链（**关光追、改画质、切分辨率**），我们就留在旧链上：`g_took_over`
   分支要么 `ResizeBuffers` 复用旧链，要么直接透传（“second swap chain requested -
   passing through”）。透传的那条链**没有 Present 钩子** → `producer_present()` 不再被
   调用 → 没有 publication → **FG 通路再也不启动**，直到重启游戏。这就是“关光追后 FG
   不启动”的机制。

0.1.82：capture lane 走 `xefg_capture_attach()`：

```text
CreateSwapChainForHwnd
  -> 原样 original(...) 建出**标题自己的**链（desc/fs/flags 一个不改）
  -> xefg_capture_attach(chain, queue, hwnd, device)
       g_chain_api/g_queue/g_xdev/g_owner_hwnd = ...
       新链先 fg_reset_swapchain_hook()，再 fg_hook_swapchain(新链)
  -> 把标题自己的链还给它
```

于是：DWM/flip/HDR/VRR 完全由游戏决定；窗口重建后钩子自动跟过去（FG 能恢复）；
游戏进程里也不再创建 XeFG 上下文（少一份显存）。`OwnSwapchain=2` 保留旧的“替换成库链”
路径做 A/B。日志：`capture lane - the title keeps its own swap chain ... (hooked, not
replaced)`。

### 3.15 04:56 的 df_95：白点与黑闪的两个真因（0.1.83）

**A. `--mode 4x` 与 78 fps 的输入不兼容**（脚本错误，不是代码错误）：

```text
mode: fixed 4x (output = input x4; lock input = panel Hz / 4)
game clock: in 77.6 fps target 30.0 fps OVER -> kept=35 dropped=53 (60.2%)
out: presents=43  expected=160  vblanks=139  <== OUTPUT FRAMES MISSING
```

`--mode 4x` 把输入锁到 30 fps 并丢掉 60% 的帧，每批仍让 XeFG 出 4 张 → 面板收到一条
忽快忽慢的流，VRR 上就是黑闪。0.1.83 的 `df_95` 改成真正的基线
（`--df-pace=vrr --df-k-pin`，**不带 `--mode`**），k 由 k-pin 按实际帧率选；
新增 `df_95_fixed.bat`（`--df-pace=fixed`）做“VRR/LFC vs DWM 合成”的 A/B。

**B. 四角白点 = 看到的是游戏自己的窗口**：我们的画面里 repair 一直是开的
（`convert marker repair constant = 1`、`marker repair: ON`）。0.1.82 为了减少 DWM 抖动
去掉了“把游戏窗口压到 overlay 下面”，一旦游戏窗口跑到上面，用户看到的就是带 marker 的
原始帧（并且两个不同帧率的可见窗口交替 = 闪）。0.1.83 恢复该顺序（2 s 限流）并每 5 s
打印真实邻居 `z-order: overlay=… prev=… next=… game=… topmost=…`。

诊断白点的最快一步（不改代码）：在游戏 exe 旁边放 `marker_disable.on`（fakerFG 自带的
marker 总开关）。白点消失 ⇒ 白点就是我们的 marker（说明看到的不是我们的画面）；
不消失 ⇒ 白点来自游戏。用完删掉（否则无法配对，FG 不工作）。

### 3.16 「副卡有占用」的解释

消费卡（6750 GRE）在 1X/RUN 里都在做事：WGC 解码 + convert（HDR/缩放/四角回填）+
overlay Present；RUN 里再加 XeFG。占用高本身正常，但**如果 `out: presents` 明显低于
`expected`，说明 XeFG 没在按 k 出帧**（0.1.83 的 k-pin 修复后应接近）。

### 3.17 05:08 的 df_95：运行期间不闪了；剩下的闪是“退出后控制台在前台”（0.1.84）

实测（0.1.83）：开始界面 → 加载 → 进游戏 → 菜单 → 切 DLSS 档位，**全程无黑闪**。
日志同时给出 overlay 拿到 independent flip 的证据：

```text
z-order: overlay=...090DD0 prev=...0F0DB6 next=...260DDC game=...0F0DBC topmost=1
convert marker repair constant = 1 ; marker repair: ON
out: presents=80  expected=80  vblanks=156        (k-pin 到 2 之后)
```

用户观察的另一半：**consumer 退出后，不关那个 cmd 窗口就继续闪；关掉终端就恢复**。
机制：控制台是可见的小窗口，盖在游戏的 borderless 全屏窗口上 → DWM 必须合成 →
面板离开 independent flip → 黑闪。与我们无关的“播放”已经结束，问题在“谁在前台”。

0.1.84：

- `hard_exit` 在 `restore_game_zorder()` 之后调用新的 `restore_game_foreground()`：
  `SetForegroundWindow(g_game_wnd)` + `BringWindowToTop`，日志
  `<why>: game window brought back to the foreground (ok=…, was fg=…)`。
- `df__run.bat` 在 `pause` 前用 `AppActivate` 激活游戏进程（consumer 崩溃时也有效）。

顺带：这批日志显示 `--unlock-mfg` 不带 `--mode` 时默认 4x（开头 30 s 丢 60% 的帧，
并在 k-pin 纠正时吃了一次 25 ms 的 `SetNumInterpolatedFrames`）。脚本统一加
`--interp 3 --interp-start 1`（容量 4x、起步 2x）。

### 3.18 “任何窗口压在游戏上”都会黑闪 —— 与我们的出帧无关（0.1.85）

用户实测：**只跑游戏、完全不启动 consumer**，随便放一个窗口在游戏上，也会疯狂黑闪。
这直接证明了机制：Windows 在 HDR + VRR 下，只要“唯一可见的全屏窗口”被另一个可见窗口
盖住，DWM 就必须合成，面板离开 independent flip；HDR 的色彩空间在“直接扫描 / 合成”之间
来回切换，每一次切换就是一次黑闪。终端的例子（0.1.84）是同一个机制的特例。

我们自己的半边是干净的：`df_present_credit_wait()` 在 `hb == 0 || now > hb + 500` 时
直接 return —— **没有 consumer 心跳就不回压**，所以“只跑游戏”不会被 producer 拖慢。

0.1.85 增加归因日志（consumer 每 2 s 扫一次，**变化时才打**）：

```text
[lock] overlay is the topmost visible window on the monitor (independent flip possible)
[lock] WARNING: N visible window(s) above the overlay: <hwnd>(<class>), ... - DWM must compose,
       VRR black flash is expected while this is true
```

`df_98` 把出现 WARNING 判 FAIL —— 那次运行的“闪”就有客观原因。

归因实验（不需要我们的代码）：把 `dxgi.dll / fakerFG.dll / nvngx_dlssg.dll` 改名 `.off`，
只跑游戏 + 一个窗口压在上面。仍闪 ⇒ Windows HDR/VRR 行为；不闪 ⇒ 回到 fakerFG 侧。
再分别关 HDR / 关 VRR 判断是色彩空间切换还是 LFC。

### 3.19 05:2x 的对照实验：**DLL 全关 + 真 nvngx → 不闪**（0.1.86）

用户把我们的三个 DLL 全改名 `.off`、并把真 `nvngx_dlssg` 恢复之后：启动游戏 + 任意窗口
压在游戏上**不再闪烁**。所以闪烁与“我们的 DLL 在游戏进程里”相关，而不是纯 Windows。

0.1.86 做两件事，把这条链路变成可判定的：

1. **没有 consumer 时，Present 钩子是纯透传**：`xefg_before_present()` 先问
   `consumer_present_event()`，没有就 return —— 不再 `producer_present()`（publish +
   在游戏队列上写 GTS 时间戳）、不画 marker。日志：
   `xefg: no consumer attached - Present hook is a pure pass-through (no publish, no GTS
   timestamp, no markers)`。
   这样“只跑游戏”这条路径就等价于原生 DXGI；它若仍闪，就与我们的 Present 钩子无关。
2. **假 FG 的 A/B 变成一行配置**：`nvngx_dlssg_real.dll`（7.5 MB 真插件）已保存；
   `nvngx_dlssg.ini` 的 `FgBackendOurs=0` 让我们的 proxy 纯转发给它。矩阵：

| 组 | dxgi/fakerFG | nvngx_dlssg | FgBackendOurs | 说明 |
|---|---|---|---|---|
| A | 关 | 真插件 | — | 基线（已验证不闪） |
| B | 我们 | 我们的 proxy + real | 1 | 现状（我们全在） |
| C | 我们 | 我们的 proxy + real | **0** | 我们的 Present 钩子 + **真 FG** |
| D | 关 | 我们的 proxy | 1 | 假 FG、**没有**我们的 dxgi 钩子 |

判读：C 闪 / D 不闪 ⇒ 我们的 Present 钩子；C 不闪 / D 闪 ⇒ 假 FG 车道（游戏相信 FG 已开，
于是走它自己的 FG 呈现路径）。

### 3.20 05:29 的会话：两件事各自有了答案（0.1.87）

**A. `df_95` 进不了 FG 的原因：游戏当时根本没有“要”FG。**

```text
[05:29:37] producer: xess_mfg_producer.dll -> start=0 (api v5)          <- 0.1.86 已加载
[05:29:56] xefg: capture lane - the title keeps its own swap chain ...  <- 0.1.82 的钩子生效
[05:29:56] sl: SetOptions mode=0 frames=1 ...                          <- 游戏报告 DLSS-G **off**
[05:30:02] sl: present fallback publish #1 render=2227x1253 ...        <- 菜单/加载画面
[producer] producer: no consumer present - transport idle, no mapping/heap created
```

`slDLSSGSetOptions` 的 `mode=0` 就是 `eOff`。CP2077 的**菜单里“帧生成=开”只是设置**
—— 它只有在**读档进游戏之后**才会把 `mode` 置 1 并开始 Evaluate。没有 record，producer
就不会创建共享邮箱（transport 是**第一条 DLSS-G record** 才建的），consumer 等 10 s 超时，
这就是“启动 95 无法进入 FG”。

**B. 这次叠加窗口不闪，因为这次 FG 是关的。**

| FG 状态 | 游戏侧插件 | 叠加窗口 | 黑闪 |
|---|---|---|---|
| **off（mode=0）** | 我们（DLL 全在） | 有 | **不闪** ← 05:29 这次 |
| on（mode=1） | 我们的假 FG | 有 | 闪 |
| on（mode=1） | 真 nvngx_dlssg | 有 | 不闪 ← 你的 A/B |

⇒ 触发器是“**游戏以为 FG 开着**”时的呈现路径：假插件不会像 NVIDIA 那样接管 Present，
游戏就用它自己的 FG 呈现方式（很可能 `sync=0` 不等待 vblank）Present；一旦 DWM 必须合成
（有窗口压在上面），这就是黑闪。

0.1.87 先把缺的那份证据补上：`hk_present/hk_present1` 现在会记录标题的
`(sync, flags)`（前 8 组去重），例如
`xefg: Present(sync=0, flags=0x0) no-vsync-wait`。下一次 **in-game、FG 开** 的日志就能确认
它是否真的用 sync=0；若是，修法就是“**在窗口被合成时把 Present 钳到 sync=1**”
（等价于给 FG-on 加一个 ForceVsync 回退），这也是 NVIDIA 的插件在替游戏做的事。

### 3.21 证据到手：CP2077 用 `Present(sync=0, ALLOW_TEARING)`（0.1.88）

05:36 的会话（用户操作：不启动 consumer、在游戏上加窗口 → 闪；不关游戏、启动 consumer →
进入 FG、正常运行）。日志在**闪的那一刻**给出了答案：

```text
[05:37:02.323] xefg: capture lane - the title keeps its own swap chain ...   （0.1.86 钩子在）
[05:37:02.617] sl: SetOptions mode=0 frames=1 ...
[05:37:02.648] xefg: Present(sync=0, flags=0x200) ALLOW_TEARING no-vsync-wait  ← 就是它
```

- 链是 `flags=0x840`（**没有** ALLOW_TEARING），但游戏每次 Present 都带
  `DXGI_PRESENT_ALLOW_TEARING` 且 `SyncInterval=0` = “撕裂式、不等待 vblank”。
- 撕裂只在**真全屏/独立 flip** 下成立；一旦 DWM 必须合成（任何可见窗口压在游戏上），
  这种提交会被丢弃/撕裂 → **黑闪**。这也解释了为什么启动 consumer 后就不闪了：
  我们的 overlay 成了唯一的全屏 flip 窗口，而游戏窗口被完全遮住。
- 真 `nvngx_dlssg` 不闪，是因为它**接管了 Present**，替游戏把这个提交规整掉。

0.1.88 做同一件事（我们控制着游戏链的 Present 钩子）：

```cpp
// make_present_composite_safe(): ALLOW_TEARING 撕掉、sync 改成 1
if (tear || sync == 0) { flags &= ~ALLOW_TEARING; sync = 1; }
```

- 默认开（`fakerFG.ini` 的 `ForceVsync=1`；`=0` 可关，A/B）；
- `DXGI_PRESENT_TEST` 不动；与 `OverrideVsync=1` 冲突时尊重后者；
- 只改**游戏自己的链**的 Present，我们 overlay（XeFG 链）的呈现不受影响；
- 日志（一次）：
  `xefg: Present(sync=0, flags=0x200) -> sync=1, flags=0x0 (composite-safe: tearing/no-vsync-wait cannot survive DWM composition)`。

代价：游戏的 Present 变成 vblank 等待（≤120 Hz）。我们的 FG 场景里游戏本来 ≤78 fps，
所以只是把“自由提交”变成“vblank 对齐”，反而让 producer 拿到的帧时钟更稳。

### 3.22 更正（0.1.90）：闪的来源是"游戏相信自己有 FG"，不是 Present 参数

0.1.88 上线后实测：`-> sync=1, flags=0x0` 出现了（规整生效），**闪仍在**。两条新证据：

1. 游戏里一开 FG，**V-Sync 选项直接变灰** —— 这是 CP2077 的 FG 呈现模式在强制关同步；
2. `dxgi.dll` + `fakerFG.dll` 全 `.off`、只留我们的 `nvngx_dlssg.dll`、无 consumer、
   叠加任意窗口 → **照样闪**。

第 2 条等价于"我们的所有钩子都不在场"，所以 Present 参数（§3.21）不是充要条件：
**只要游戏相信自己有 FG，它就会进入那个呈现模式**。用户是 3080 Ti（无 DLSS-G 硬件），
菜单能开是我们 cheat 的产物，于是"没有真 FG 后端接管呈现"这件事在这张卡上恒成立。

结论：把 FG 可用性与**桥接存活**绑定（`provider_answers()` + `bridge_live()`，
`Local\mgpu_df_consumer_present_v1`，1 s 缓存；`FgAvailableAlways=1` 恢复老行为）。
桥接在跑时我们的 overlay 是唯一全屏 flip 窗口，所以那条"会闪"的路径根本不存在；
桥接不在时游戏跑原生呈现（菜单 FG 灰掉），也不闪。consumer 加 `--wait-window=<sec>`
让"先桥接、再游戏"这个推荐顺序成为默认（`df__run.bat` → 240 s）。

§3.21 的 Present 规整（`make_present_composite_safe()`）保留：它仍然是"游戏链上撕裂提交
在合成下不安全"的正确处理，只是**不是这次闪的原因**。


---

## 4. 代码落点

| 位置 | 内容 |
|---|---|
| `include/mgpu_shared.h` + `producer/mgpu_shared.h` | `DfSync` 末尾追加 `fg_enabled` / `fg_epoch` / `fg_valid` + `kDfFgFlagValid` |
| `producer/mgpu_producer_api.h` | api **v5**：追加 `set_game_fg`（追加字段，老 fakerFG 不受影响） |
| `producer/producer.cpp` | `df_set_game_fg()`：每次发布置 1；导出 `MgpuProducerSetGameFg`（fakerFG 的 OFF 边沿） |
| `faker_fg/backend_xefg.cpp` | `xefg_capture_disable()` → `producer_game_fg(false)` |
| `faker_fg/proxy_streamline.cpp` | DLSS-G 重新打开 → `producer_game_fg(true)` |
| `faker_fg/producer_link.cpp` | 版本检查（`version >= 5`）后才调 `set_game_fg` |
| `040_cadence.inc` | `DfFgState` / `DfFgIn` / `DfFgOut` / `df_fg_fsm()`（纯函数）/ `df_fg_state_name()`；状态、门控真源与参数变量 |
| `030_devices_capture_fg.inc` | `fg_set_enabled()` 返回“期望状态是否生效”（失败升级为 FAULT） |
| `115_marker.inc` | `lock_marker_should_repair()`：1X 盲填四角时空码（`marker_repair_off.on` 仍是总开关） |
| `140_frame.inc` | 配对整块由 `g_df_pair_work` 门控；1X 强制 `mv_available=false`（复用帧也不打 tag）；Present 超时 → `g_df_fault`；新指标 |
| `160_main.inc` | 门控 = `fg_valid ? fg_enabled : 停发`；每拍一次 `df_fg_fsm` 步进；changed 时 flush/SetEnabled/恢复 interp；配对计数；1X 走 arrival-driven；1X 里由 WGC arrival 喂输入节奏；新开关解析；非 presenter 路径初始化后直接 `SetEnabled(1)` |
| `070_osd.inc` | 1X 下倍率 x1 + 状态文字（1X OFF/ARMED/FAULT）、隐藏跨卡预算、用 pair 进度替代冻结的 mvN |
| `tests/df_beat/check.py` | 16 例状态机用例 + 把 `df_fg_fsm` 原文抽出来编译；M 段覆盖 fg_enabled 全链路与 marker 盲填 |

新开关（默认值 = 基线）：

```text
--df-pair-run=N           进 RUN 的连续 verified pair 数（默认 2；1 = 0.1.75）
--df-pair-drop=N          RUN -> ARMED 的连续 miss 阈值（默认 30）
--df-fault-present-ms=MS  Present 超过它算 XeFG 故障（默认 250）
--df-fault-retry[=MS]     FAULT 允许重试（默认关 = sticky；无值 = 5000 ms）
```

新指标：`K_fg_state`（0..4）、`K_pair_work`、`K_fault_enters`、
`K_fg_flag_valid` / `K_fg_flag` / `K_fg_flag_epoch`（门控真源是否显式、当前值、边沿计数）
（`K_1x_mode` / `K_pair_ready` / `K_xefg_enabled` / `K_gate_*` / `K_loading_*` 保留）。

---

## 5. 真机验收

1. **冷启动**（游戏先 / consumer 先各一次）
   `xefg error` = 0；首个状态日志 `OFF -> ARMED -> RUN`；`K_xefg_enabled` 在
   `K_fg_state=2` 之后才 1；不再有 `pres≈1000 ms` 的 HITCH。
2. **菜单/加载（S5）**
   `K_fg_state=0`（菜单/加载都是 OFF，只是理由不同）、`K_pair_work=0`、
   `K_gate_frames>0`、`K_floor_frames>0`、`K_fg_flag_valid=1` 且 `K_fg_flag` 与菜单同步翻转；
   OFF 边沿应立即（不再等 200 ms），画面**没有 10 s 冻结、四角没有白点**。
3. **恢复**
   回到游戏后 `K_fg_state` 0/3 → 1 → 2；`K_pair_ready` 从 0→1 后 `K_xefg_enabled=1`；
   `K_hold_frames` / `K_rep` 恢复基线（117 distinct / k=3 / GPU≈89%）。
4. **FAULT 演练**
   `--df-fault-present-ms=50` 人为触发：日志出现 `XeFG FAULT`、状态进 FAULT、
   `K_pair_work=0`、`K_fault_enters=1`，且**不再**出现第二次 1 s 卡顿；
   `--df-fault-retry=3000` 下应看到 `FAULT -> ARMED -> RUN`。
5. **分辨率/窗口切换**
   `K_layout_changes` 增长时状态应短暂 OFF 后重新 ARMED；不应直接 RUN。
6. **1X 清洁性**
   1X 期间 `K_xefg_enabled=0`、`K_pair_work=0`（菜单/加载）、无 tag/预取/upsample；
   四角时空码被盲填（无白点）；HDR 画面亮度/色相与 RUN 一致；
   退出 1X 后无 stale 帧（画面不出现“旧帧/新帧交替”）。
7. **旧 producer 混装**
   不部署游戏侧新 fakerFG/producer 时 `K_fg_flag_valid=0`，门控退回“停发 200 ms”，
   其余行为与 0.1.76 完全一致（这是回归保护）。

---

## 6. 已知边界（不在本轮实现）

- **OLED VRR 亮度闪烁**：面板行为。1X 只保证“真实帧率 + 60 Hz 地板”，不锁固定节拍。
- **CPU 高压检测已删除（0.1.78）**：加载/菜单只靠渲染卡的 FG 门控反应；消费卡不再采样
  CPU，也不再“反控”渲染卡。
- **旧组合**：`fg_enabled` 要真正生效，游戏内 fakerFG **和** producer 都得是 api v5。
  - 老 fakerFG + 新 producer：producer 仍会在发布时置 1，但没有 OFF 边沿 →
    菜单退回 500 ms 停发兜底（比 200 ms 慢，但正确）；
  - 新 fakerFG + 老 producer：`version >= 5` 不成立 → 不发 OFF 边沿，
    消费者 `K_fg_flag_valid=0` → 完全退回 0.1.76 的停发推断。
- **FAULT 的 Present 阈值**：250 ms 是“1 s HITCH”与“正常长帧”的分界经验值；
  更低的值会在窗口最小化/加载时误判。


