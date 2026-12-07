# mgpu_xessmfg 实现方案（规划）

> 定位：mgpu_xessmfg 是在 **lock_frame**（基础双卡补帧）与 **dynamic_frame**
> （lock_frame + 控制算法模块）两个**已大量实机验证**版本之上的**干净重写**：
> 继承它们的**核心算法设计 / 核心解决方案 / 核心实现方式**；清理实验期遗留的
> 错误、缺陷与冗余设计；统一构建/部署/诊断。本文先规划，不写代码。
>
> 参考仓库：`dynamic_frame/`、`lock_frame/`、`dist/`；旧部署 `dynamic_frame 0.1.194`（可运行）。

---

## 1. 两版的定位与差异（事实）
模块级 diff（`lock_frame/modules` vs `dynamic_frame/modules`）只有两处增加：
- `012_metrics.inc`（指标）
- `013_render_side.inc`（渲染侧测量：PDH 引擎/显存、pid×LUID 3D/Copy 利用率）

其余管线模块完全一致：`010_platform / 020_state_overlay / 025_input_quirks /
030_devices_capture_fg / 040_cadence / 050_shaders / 060_frame_io / 070_osd /
080_warp_upsample / 085_ui_unblend / 090_stream_auto / 100_convert_warp /
110_pair_dump / 115_marker / 118_tag_dump / 120_dump_of / 130_input_cache /
140_frame / 150_probe_mfg / 160_main`。

结论：
- **lock_frame = 核心双卡补帧管线**（注入、采集、跨卡传输、消费端 XeFG 呈现、锁帧）。
- **dynamic_frame = lock_frame + 控制算法层**（能力区间/倍率决策/FSM/指标/渲染侧测量）。
- mgpu_xessmfg 需**同时继承两条线**：核心管线（lock_frame）+ 控制算法（dynamic_frame 的
  `040_cadence / 150_probe_mfg / 012 / 013`），并清理缺陷。

---

## 2. 核心设计（要继承的部分）

### 2.1 进程/模块架构（faker_fg 内核，`dynamic_frame/faker_fg/`）
- 同一 `fakerFG.dll` 以多别名部署：`dxgi.dll` / `nvngx_dlssg.dll` / 自有名；转发真运行库
  `nvngx_dlssg_real.dll`；`sl.interposer.dll` 代理 Streamline。（`fg_internal.h:1-30`）
- **注入链**：游戏经 Streamline `sl.dlss_g` 用 `GetProcAddress` 从驱动 `_nvngx.dll`
  取 NGX 入口——exe 旁 `nvngx_dlssg.dll` 不被加载。故需：
  模块加载层（LoadLibrary/GetModuleHandle/LdrLoadDll）+ GetProcAddress 拦截
  （kernel32+kernelbase），**只路由 `NVSDK_NGX_Feature_FrameGeneration`**，其余转发真核，
  能力参数只在**真实参数块**上改 FG 字段。（`proxy_kernel.cpp`、`proxy_nvngx.cpp`、`provider.cpp`）
- **架构伪装**：DLSS-G 插件 `slOnPluginLoad` 里把 `SystemCaps.adapters[].architecture`
  临时设 `0xFFFFFFFF` 再恢复，使非 RTX 也能出现 FG 菜单。（`proxy_kernel.cpp:216-341`）
- **双实例桥**：dxgi 实例为“主实例”（先加载、拿 swapchain），nvngx 实例经 `NgxBridge`
  转发到主实例，避免跑两份空管线。（`faker_fg.cpp` / `fg_internal.h` NgxBridge）
- **DXGI 代理**：工厂 vtable 钩子 + 完整 dxgi 导出转发（`fakerFG.def` ~20 个）；
  capture lane 用观察者钩子（不替换标题链）。（`proxy_dxgi.cpp`）

### 2.2 记录与传输（producer，`dynamic_frame/producer/producer.cpp`）
- fakerFG 采集出 `MgpuFgFrame`（MV/depth/hudless/ui/backbuffer、相机、矩阵、jitter、
  mv_scale、reset、declared_frames、flags），经 `MgpuFgApi.subscribe` 同步交给 producer。
- producer 放置共享堆（`OpenExistingHeapFromFileMapping` / `CreatePlacedResource`），
  每帧把 MV/depth 拷进共享槽，写 `frames[]` 元数据，Signal per-slot 前向 fence。
- 跨卡安全拷贝：**独立 DIRECT 拷贝队列** + `g_frame_fence`（游戏队列 Signal→拷贝队列
  Wait→拷贝→Signal `g_fwd[slot]`），DMA COPY 队列用于无需 barrier 的情形。
- 颜色不走跨卡（消费端 WGC 抓取）；`MvCodec/DepthCodec` 可选无损码流；
  `StreamPercent` 下采样省带宽；多 lane（Upscaler/DLSSG/NVNGX/FSR）。

### 2.3 消费端（`dynamic_frame/modules`）
- 选卡：**消费端跑“非渲染卡”**（渲染卡 LUID 来自 producer；选另一块支持 XeFG 的卡）。
- 配对：WGC 颜色帧的 **marker 12-bit frame_id** 与 `frames[]` 配对（辅以 qpc 窗）。
- 处理/输入（硬约束）：**复制 producer 的跨卡 fence（SHARED_CROSS_ADAPTER）并等
  `published`→把跨卡 MV/depth 拷到本卡本地纹理→tag 本地副本**（不能直接 tag 跨卡资源）。
- XeFG 呈现：`xefgSwapChainD3D12InitFromSwapChainDesc`（XeFG 自建链，Desc 唯一可用）、
  必须先挂 **XeLL 延迟降低**（否则 init=-15）；`SetPresentId`+tag+`GetSwapChainPtr`→Present。

### 2.4 控制算法（lock_frame 基础 + dynamic_frame 增量）
- 纯控制核：限帧器（RateLimiter 累加推进）、发布门（PublishGate 心跳超时）、
  FSM（RUN/MEASURE/1X）、倍率决策（k）、能力区间（lo/hi/work_p50）、指标。
- `mgpu_shared.h` 的 `DfSync`（独立 4KB 同步页，cacheline 隔离）+ `SharedControl`（大块）。

---

（下一节：两版遗留缺陷清单）

## 3. 两版遗留缺陷（要清理的，逐项带证据）

> 这些是“实验期遗留”，不是核心方案；mgpu_xessmfg 保留方案、清掉缺陷。

**D1 `frames[].ready` 语义失效。** 实测 producer 发布时只写 `fr.ready = 0`
（`producer.cpp:5696`），**从不置 1**；就绪完全靠 per-slot `g_fwd` fence + `published`。
消费者若按 header 注释用 `ready` 判就绪会永远拿不到帧（我们真机已踩：`ready=0` 恒）。
→ 清理：删除 `ready` 语义或明确标注 deprecated，统一用 `published`+fence。

**D2 SharedControl 协议膨胀/历史包袱。** `mgpu_shared.h` 从 v2 涨到 v35：
`kMaxSlots` 4→8→16→32 反复、fr 无损码流、scar、`marker_tile[]`、UI patch/mode、
`ui_source/synth` 等不断追加；`marker_*`/`marker_tile`/`record_scar` 已废弃仍占结构
且注释“legacy unused”。→ 清理：新协议 v1 固定结构，去掉所有 dead/实验字段与 codec/scar。

**D3 跨卡传输过重且易崩。** 拷贝链同时有：独立 DIRECT 拷贝队列、DMA COPY 队列、fr codec、
`StreamPercent` 下采样、多 lane；`ready/fence` 语义混杂。我们实测在 present 时对标题
资源做 barrier+Copy 直接把 `nvwgf2umx.dll` 干崩（0xC0000005）——**必须**用“独立队列 +
跨卡 fence 等待 + 本地拷贝”这一验证路径，不能简化。→ 清理：只保留一条经过验证的
“fence→本地拷贝”路径，去掉 codec/StreamPercent/scar 等实验分支。

**D4 多 DLL/多实例注入复杂。** dxgi + nvngx_dlssg + sl.interposer 三别名 + `NgxBridge`
双实例桥；`NgxCoreProxy` 默认关（WIP 会破坏 DLSS-SR）；sl 插件 JSON 钩子依赖
`nlohmann/json`。→ 清理：保留必要别名与桥，但收敛为“模块层 + GetProcAddress 层 + 桥”
三件套；JSON 仅保留架构伪装必需的最小子集或去除。

**D5 架构伪装/能力补丁散落。** arch spoof 依赖 NVIDIA 插件路径与 `SystemCaps` 结构布局
（OptiScaler 拷贝）；能力补丁在 GetProcAddress 层手工 Set 多个键。→ 清理：集中为
“非 RTX 开门”一个组件，含布局断言与失败降级。

**D6 XeFG 初始化陷阱未集中校验。** 该 libxess_fg 版本：`InitFromSwapChain` 不可用
（-4 invalid / -17 hresult），必须 `InitFromSwapChainDesc`（XeFG 自建链）；
未挂 XeLL→-15；Desc 路线 node mask 用 0；`maxInterpolatedFrames` 需哨兵。
这些散落多文件、无一处集中校验。→ 清理：封装一个“XeFG 正确初始化”组件，
带结果码映射与前置校验（Desc+XeLL+掩码）。

**D7 消费端“处理/输入”硬约束隐性化。** 跨卡资源不可直接 tag，必须“复制跨卡 fence
→等 published→拷到本地→tag 本地”。这条约束散落在 `060_frame_io/140_frame`，
极易被重写者漏掉（我们已漏一次，导致 tag 无效/白屏）。→ 清理：把这条固化为
transport 的**唯一接口**（`wait_ready()+copy_to_local()`），消费端只能拿本地纹理。

**D8 控制/节拍历史 bug（已在 mgpu_xessmfg 修复）。**
`RateLimiter` 因 `pace.gen`/500ms 周期重锚清零；`PublishGate` 的 `nowq > s_ack_qpc`
在同一帧 ack 时恒假（越健康越被禁用）；credit 深边界、cap 区间/自由速率反复删改。
→ 已在 `include/mgpu/core/*` 重写并用 19 组单测锁定（累加推进、`now-last_ack`、
不读 gen 重置）。

**D9 ini 旋钮/每游戏 quirk 漂移。** 大量 `fakerFG.ini` 开关 + `input_quirks/Quirks`
per-title；配置错误难定位。→ 清理：默认“安全且正确”的最小集合，其余归入
带校验的高级配置，日志回显实际生效值。

**D10 颜色双路径残留。** v22 曾把颜色放进 stream0，v31 退役改为 WGC；遗留 stream0/
颜色相关 dead 字段与分支。→ 清理：颜色只走 WGC，协议不提供 colour stream。

**D11 多 lane 选择靠 ini、文档化不足。** Upscaler/DLSSG/NVNGX/FSR 四 lane，CP2077 实测
Upscaler lane 才给 XeFG 正确的 R32 depth + RG16F MV（DLSS-G 块是 D32）。→ 清理：
lane 选择有明确文档与“按 API 能力自动优选”，减少手工 ini。

**D12 构建/部署/诊断分散。** `deploy_game.bat` 等散落，缺统一“可逆部署 + 冒烟 +
指标收集”。→ 清理：统一 `scripts/`：构建、部署（含备份/还原）、运行、收集。

---

（下一节：mgpu_xessmfg 目标与总策略）

## 4. mgpu_xessmfg 目标与总策略

### 4.1 原则
1. **继承核心方案**：注入链（模块层+GetProcAddress 层）、架构伪装、能力补丁、
   双实例桥、XeFG Desc+XeLL、跨卡 fence+本地拷贝、多 lane、控制核——**方案不变**。
2. **清理缺陷**：逐条消除 D1–D12（dead 字段/协议膨胀/过重传输/隐性约束/历史控制 bug）。
3. **统一工程**：单一构建、可逆部署、统一日志/指标、单测覆盖可移植层。
4. **可对照、可回退**：保留一条“验证版基线”，新组件逐个替换并对照，出问题可退回。

### 4.2 双轨推进（关键）
- **Track A（黄金基线，已达成）**：`验证版 fakerFG.dll + 验证版 producer.dll +
  我们的 consumer(DfConsumer)` 已打通数据面：`acq_ok=60/60、cam_valid=1、无崩溃`。
  它作为**参照系**，任何自研组件都要与它行为对齐。
- **Track B（干净重写）**：在**新协议 v1** 上，按验证逻辑移植/重写 producer+consumer，
  逐模块替换 Track A 中的对应件；每替换一件都用 Track A 的指标对照。

> 顺序：先用 Track A 得到“绿”，再以 Track B 逐件替换——**不重走“猜-试-崩”**。

---

## 5. 模块化实现方案（继承 / 优化 / 重写）

| # | 模块 | 来源（继承） | 优化/重写要点 | 现状 |
|---|---|---|---|---|
| M1 | 可移植控制核 | lock_frame 的限帧/门控 + dynamic_frame 的 FSM/能力/指标 | 修 D8；纯函数、无全局、单测锁定 | **已完成**（19 组测试全绿） |
| M2 | 传输协议 | `mgpu_shared.h` SharedControl/DfSync | 新**协议 v1**（见 §6），去 D1/D2/D10 包袱 | 规划 |
| M3 | 注入内核（fakerFG） | `faker_fg/*`（多游戏验证） | 保留方案；收敛为“模块层+GetProcAddress 层+桥”；去 JSON 依赖(D4)；集中架构伪装/能力(D5) | 已复制源码；当前用验证版**二进制**作基线 |
| M4 | XeFG 后端（消费端） | `backend_xefg.cpp` | 只走 Desc 路线；强制挂 XeLL；掩码/哨兵；集中结果码校验(D6) | **已实现**（init=0，XeLL 通） |
| M5 | 传输 producer | `producer.cpp` 拷贝路径 | 只保留“独立 DIRECT 拷贝队列 + frame fence + 本地/共享槽拷贝”，去 codec/StreamPercent/scar(D3)；`ready`→`published`(D1) | 基线用验证版二进制 |
| M6 | 传输 consumer | `060_frame_io/140_frame` | 固化 `wait_ready()+copy_to_local()`(D7)；配对用 12-bit marker+qpc | **已实现**（fence 复制+本地拷贝） |
| M7 | 消费端呈现/打 tag | `140_frame.inc` | 按验证顺序：等 fence→本地拷贝→tag 本地 MV/depth+颜色/backbuffer→SetPresentId→Present | **进行中**（本地 tag 已接，待呈现验证） |
| M8 | 颜色采集 | `WGC` | 只走 WGC(D10)；去掉 stream0 颜色路径 | consumer 已有 WGC |
| M9 | 多 lane / quirks | `proxy_*` + `input_quirks` | 明确文档 + 自动优选(D11)；默认最小安全集(D9) | 规划 |
| M10 | 指标/诊断 | `012/013` + `metric_*` | 统一 `mgpu_consumer_metrics.jsonl` + 单一日志时间线 | portable metrics 已有 |
| M11 | 构建/部署 | `deploy_game.bat` 等 | 统一 `scripts/`：构建/可逆部署/运行/收集(D12) | 部分已有 |
| M12 | 单测/冒烟 | — | 可移植层 ctest；Windows 用 MSVC 编链+冒烟 | 19 组已绿 |

---

（下一节：新协议 v1 设计）

## 6. 传输协议 v1（mgpu_xessmfg 自有，精简、固定、语义明确）

> 目标：保留验证版“放置共享纹理 + per-slot fence + session/ack”核心，去掉 codec/scar/
> marker_tile/颜色流/ready 等包袱（D1/D2/D10）。**独立命名**，与旧 `v35` 不混用。

- 映射名：`Local\mgpu_xessmfg_v1`（独立于旧的 `mgpu_df_mailbox_v1`）。
- 固定容量：`kMaxSlots=16`、`kMaxStreams=2`（MV、Depth）、`kStreamMaxW/H=3840x2160`；
  槽容量固定，内容尺寸可变（width/height），改分辨率只改内容尺寸不重建映射。
- 颜色不入协议（只走 WGC，D10）。
- 同步块独立：复用现有 `DfSync`（pace/presented/心跳/能力），仍单独 4KB 页、cacheline 隔离。

结构草图（POD、`#pragma once`、按 64KB 对齐放置）：
```
struct XmStreamShared {            // 每条流：MV / Depth
    uint32_t width, height, format; // 内容尺寸/格式
    uint64_t offset, slot_size;     // 槽 0 在映射内的偏移 / 每槽字节
    uint32_t slot_w, slot_h;        // 放置容量（行距来源）
    uint32_t seq;                   // seqlock（content 尺寸）
    uint32_t slots;                 // =kMaxSlots
};
struct XmFrameShared {             // 每槽一帧
    uint32_t frame_id;             // marker 12-bit
    uint32_t render_w, render_h;
    uint64_t frame_key;            // 配对键（producer seq / Streamline token）
    uint64_t qpc_ms;
    float    jitter_x, jitter_y, mv_scale_x, mv_scale_y;
    float    near_plane, far_plane, vfov_rad;
    float    view_to_clip[16];     // row-major（相机）
    uint32_t flags;                // invertedDepth/hasMatrix/mvJittered/highResMv/reset/...
    uint64_t published;            // 该槽 fence 值（就绪 = fence 到它；无 ready 字段）
};
struct XmControl {
    uint32_t magic, version, flavor, slots, stream_count, generation;
    uint64_t mapping_size;
    uint32_t producer_pid;
    uint64_t producer_luid;
    XmStreamShared streams[kMaxStreams];
    XmFrameShared  frames[kMaxSlots];
    uint64_t fence_forward[kMaxSlots]; // NT handle（producer 进程内有效）
    uint64_t consumed[kMaxSlots];      // consumer ack（= published）
    uint64_t consumer_session;         // consumer 启动写入，变化触发重置
    uint32_t request_mask;             // MV/Depth/Meta 请求位
    // 诊断：frames_published / overrun / wait
};
```
语义（与验证版一致，去掉歧义）：
- **就绪** = `frames[slot].published` 且 `fence_forward[slot]` 到达该值
  （跨卡 `SHARED_CROSS_ADAPTER`；consumer `DuplicateHandle`→`OpenSharedHandle`→
  `SetEventOnCompletion`）。**不存在 `ready` 字段**（D1 清除）。
- **会话**：consumer 启动写 `consumer_session`+`request_mask`；producer 见变化重置
  `consumed/frames` 并重新发布（解决早期“无会话即冻结/不复制”）。
- **ack**：consumer 读毕写 `consumed[slot]=published`；producer 复用槽前须看到 ack。
- **接口固化**：consumer 只调 `wait_ready(slot)` + `copy_to_local(slot, list)`（D7），
  永不直接 tag 跨卡资源。

---

## 7. 里程碑与验收

| 里程碑 | 内容 | 验收 |
|---|---|---|
| M0 | 可移植控制核 | ✅ 19 组 ctest 全绿 |
| M1 | Track A 数据面（验证 fakerFG+producer + 我们的 DfConsumer） | ✅ `acq_ok=60、cam_valid=1、无崩溃` |
| M2 | 消费端呈现绿（本地拷贝→tag 本地→Present） | `framesPresented>0` 且画面正确 |
| M3 | 协议 v1 + 自研 producer（移植验证拷贝路径）替换 Track A producer | 指标对齐 Track A（acq/pair/无崩） |
| M4 | 注入内核源码化（模块层+GetProcAddress+桥，去 JSON）替换验证二进制 | 菜单 FG + DLSS-SR 正常 + 无崩 |
| M5 | 控制/节拍闭环（MGPU_PACE） | `acc_p50≈tick`、`K_drop_oldest≈0`、`df_out_hz≈C` |
| M6 | 多游戏矩阵 + 清理 debug + 文档/部署脚本 | 多款游戏可跑；脚本可逆部署 |

验收指标（沿用验证版）：`acc_p50≈tick`、`K_drop_oldest≈0`、`df_out_hz≈C`、
无崩溃、画面无花屏/错位。

---

## 8. 风险与回退
- **风险**：注入时序（dxgi/sl 加载顺序）、跨卡 fence 读取限制（HANDOFF 8.6）、
  每游戏 quirk、XeFG 结果码差异、驱动/版本差异。
- **回退**：保留 Track A 基线二进制，随时可部署；每个自研模块可独立回退到基线件；
  部署脚本自动备份 `dxgi/nvngx/sl`，一键还原。
- **验证纪律**：先 MSVC 编链 → 再 Track A 对照 → 再真机看 `[self]/[pres]/[tag]` 指标；
  不靠“猜-试-崩”。

---

## 附：当前进度快照（截至本次真机）
- 注入/架构伪装/能力补丁：✅（菜单出现 DLSS-FG）。
- 验证 producer 发布：✅（`present fallback publish #N` 持续）。
- DfConsumer 取帧：✅（`acq_ok=60/60、none≈0、cam_valid=1`，格式 MV R16G16F / depth R32）。
- XeFG 后端：✅（`InitFromSwapChainDesc=0`，XeLL 通）。
- 稳定性：✅ 采用“只读 SharedControl + 本地拷贝”后无崩溃。
- **剩余**：消费端把“本地拷贝→tag 本地→Present”跑到 `framesPresented>0` 且画面正确（M2）。

---

## 9. 控制算法：核心设计 vs 实验遗留（异常来源）——移植准则

> 前提（用户确认）：dynamic_frame 的控制算法经过大量版本演变，**当前版本的核心设计已定型且正确**；
> 但实验过程中叠加的“额外工作/补丁”会让控制算法表现异常。mgpu_xessmfg 的移植/重写
> **只继承核心设计，系统性清除实验遗留**，并用单测把“核心语义”钉死，防止回归到旧异常。

### 9.1 核心设计（必须继承）
1. **限帧器是唯一速率机制**：`allow(now) ⇔ next==0 || now>=next`；`commit` 累加推进，
   迟到只把相位推到 now（不 burst、不追赶）。同值 tick 不重锚。
2. **发布门判活用 `now - last_ack`**（同一帧 ack 也算活）；不是 `nowq > s_ack_qpc`。
3. **唯一时态 = FSM（RUN/MEASURE/1X）**：只有 RUN 且桥在线才 engage 限帧；
   MEASURE/1X 一律豁免。采样只在 MEASURE 窗内进行。
4. **倍率 k 由能力/目标推导**；升档用显式两段式（`k_target` 覆盖 + `shift_gen`），
   不靠“落后 2 拍”的隐式推断。
5. **能力区间取 `work_p50`**（每帧纯 GPU 工作，对 credit 免疫）；`lo/hi/bind` 仅诊断。
6. **心跳/pacing 与“FG 可用性”解耦**：生产者只读 pace；可用性由注入层回答。
7. **DfSync 独立 4KB 页**（cacheline 隔离），prod/cons 各自单向写。

### 9.2 实验遗留（导致异常，必须清除）
- **E1 周期性重锚/清零限帧器**：`pace.gen`、每 500ms 自增等事件触发 `reseed` → 把累加限帧器
  清零（实测导致节拍失效）。**禁止**读 `gen` 做任何重置。
- **E2 ack 悖论**：`nowq > s_ack_qpc` 在同一帧 ack 时恒假 → 越健康越被禁用。
- **E3 credit 深边界**：`kernel_depth`/`in_flight_max`（Little 定律）当唯一限定输入 →
  把 credit 网格旁路（真机 00:20 双吸引子）。
- **E4 “自由速率/自由样本环”** 与 `k_measured/settled_ms` 推断（v0.1.137 已删）→ 不要复活。
- **E5 用 `wait% / samples / settled` 多推断拼“采样有效性”** → 用 FSM 时态替代。
- **E6 诊断性 Present 改写**（如 ForceVsync 撕 ALLOW_TEARING、改 sync）混入常态 →
  应区分诊断/常态，默认不扰动呈现语义。
- **E7 大量 ini 旋钮/每游戏 quirk 渗入控制路径** → 控制默认最小安全集，旋钮需校验并回显。
- **E8 “能力区间/档位”与“credit/pacing”互相补偿的代码** → 单一职责，不互相打补丁。

### 9.3 mgpu_xessmfg 的落实（已用单测锁定）
`include/mgpu/core/*` + `include/mgpu/runtime/*` 已把 9.1 的核心语义纯函数化，并由
19 组 ctest 覆盖：`rate_limiter / publish_gate / fsm / decide / contract / cap_loop /
work_sampler / consumer_pipeline / presenter / producer_limiter / metrics …`。
重写时准则：
- 控制核**只吃纯输入**（`PaceView` / `DfSync` 视图），**不读 gen 重置**、不塞实验分支。
- 每删除一个 E1–E8 机制，**必须有一条单测**证明“不会回归旧异常”（如：周期 gen 不得清零、
  同帧 ack 仍 engage、迟到不 burst）。
- 阈值/参数**单一来源**，日志回显实际生效值。

> 结论：控制算法按“核心设计（9.1）”重写，逐条清除“实验遗留（9.2）”，用单测守护；
> 这正是 mgpu_xessmfg 相对两版验证版本的价值所在。

---

## 10. 监控 / 日志 / 量化体系（mgpu_xessmfg 从底层内置）

> 两版的日志是“边做边加”的：文本 logf、零散计数器、临时 trace 开关，能定位但难以
> **统一量化与 A/B 对照**。mgpu_xessmfg 把可观测性当作一等公民：**低开销、结构化、
> 分层、可量化、可回放**，直接服务性能分析与验收指标。

### 10.1 目标
- **可量化**：直接产出验收指标（`acc_p50≈tick`、`K_drop_oldest≈0`、`df_out_hz≈C`、
  `pair_exact%`、`copy_wait_p50/p95`、`tag→present` 等），而不是靠肉眼看帧率。
- **可对照**：同一 schema 下 A/B（Track A 基线 vs 自研模块）diff。
- **低开销**：每帧 O(1)、无锁、cacheline 隔离、可编译期分级、采样可调。
- **可回放/关联**：事件时间线把“换档/掉帧/崩溃/tag 失败/会话重置”串起来。

### 10.2 分层
1. **L0 计数器（原子、单调、cacheline 隔离，单写者）**
   帧数/接收/发布/消费/呈现/丢弃/覆盖/空槽、`consumed` 与 `published` 水位、ack 年龄、
   overrun/skip/wait、lane 命中、tag 成功/失败、XeFG present 成功/失败、会话重置次数。
2. **L1 直方图（log2 µs 桶，复用 `DfLinkHist`）**
   链路时延：publish→consume、copy_wait、pair 时延、tag→present、input→present、
   present 间隔（帧时间）、GPU busy。每项含 count/sum/max/pct(p50/p95/p99)。
3. **L2 事件环形缓冲（带时间戳/级别/类别，定长、崩溃安全）**
   `session_reset / slot_reuse_caution / device_removed / tag_fail / xell_init /
   arch_spoof / capacity_shift / drop_oldest / overrun` 等；用于时间线关联与事后复盘。
4. **L3 周期性快照（1 Hz）**
   JSONL（`mgpu_consumer_metrics.jsonl` / `mgpu_producer_metrics.jsonl`）+ 人类可读日志；
   可选渲染侧测量（dynamic_frame `013_render_side` 的 PDH 3D/Copy/VRAM）作为“外部真值”。

### 10.3 GPU 时间线（性能分析的关键）
- **producer（渲染卡）**：`frame_begin`（本帧第一次 ECL 前）与 present 后各打一个
  GPU timestamp（`EndQuery+Resolve`），`busy = ts_end - ts_begin`、`period = ts_end(n)-ts_end(n-1)`
  → 直接得到“每帧纯 GPU 工作”（对 credit 免疫，是能力区间的来源）。
- **consumer（生成卡）**：在拷贝/tag/present 关键点打 timestamp → `copy_ms/tag_ms/present_ms`。
- GPU 频率/计数器（可选）用于校准；与 QPC/PDH 对照消除窗口误差。

### 10.4 统一 schema（示例键）
```
session, t_ms, level, category,
frames_in, frames_pub, frames_cons, frames_present, drops, overruns, no_slot,
pace_state, k, refresh_hz, acc_p50_us, tick_us,
pair_exact_pct, copy_wait_p50_us, copy_wait_p95_us,
tag_ok, tag_fail, xefg_frames_presented, xefg_result,
gpu_busy_p50_us, gpu_period_p50_us, capability_lo_hz, capability_hi_hz,
pdh_render_3d_pct, pdh_consumer_copy_pct, vram_render_mb, vram_consumer_mb
```
- 每行自洽（同一 1Hz 窗口）；字段缺失用 null；JSONL 便于脚本/表格/A-B diff。

### 10.5 开销与纪律
- 每帧仅累加原子/直方图桶（O(1)），**无锁、无分配**；热字段各占独立 cacheline。
- trace 分级：`off / summary(1Hz) / detailed(每帧计数) / verbose(事件)`，默认 summary。
- 单写者原则（producer 写自己的字段，consumer 写自己的），读者只读单调值。
- 崩溃安全：事件环 + 周期 flush，进程崩溃仍留时间线尾部。

### 10.6 工具与验收
- `tools/metrics/`：解析 JSONL → p50/p95/p99、吞吐、`acc_p50≈tick`、`K_drop_oldest`、
  `df_out_hz`、A/B 对照表；一条命令出报告。
- 验收：上述指标可从日志**直接算出**且与真机观感一致；崩溃/掉帧能被事件环定位到类别。

### 10.7 与现有实现的衔接
- 已有：`MetricSink/MetricWriter`、`work_sampler`、`cap`（能力区间）、`DfLinkHist`（`mgpu_shared.h`）。
- 待补：事件环（L2）、GPU timestamp（10.3）、producer 侧 metrics JSONL、`tools/metrics` 分析器、
  统一 schema 与级别开关。→ 纳入 M10（指标/诊断）里程碑。

> 意义：两版是“能跑且经验对”，mgpu_xessmfg 要做到“**可量化、可对照、可复盘**”，
> 控制算法（§9）的每次改动都能用数据证明更好或回退。

---

## 11. 重写纪律（务必遵守）

> 用户明确：**不是移植/复制，而是“逻辑一致的干净重写”（优化重写）**。

1. **禁止复制**：`dynamic_frame/`、`lock_frame/` 的源码**仅作行为规范/参考**（对照逻辑、
   验证假设、结果码），**不搬入** mgpu_xessmfg 的交付树。
2. **自有实现**：consumer 用 mgpu_xessmfg 自己的模块实现，逻辑与验证版**等价**：
   - `consumer_main`：窗口/设备/选卡（非渲染卡）/主循环；
   - `df_consumer`：读 SharedControl、配对（12-bit frame_id+qpc）、
     **跨卡 fence 复制+等待、拷到本地**（D7 的唯一接口）；
   - `xess_fg_backend`：XeFG `Desc` 路线 + 强制 XeLL（D6）；
   - `present/tag`：按验证顺序“tag 常量/资源(本地)→SetNumInterpolated→SetPresentId→Present”；
   - 控制：`include/mgpu/core/*`（§9 核心设计，单测守护，清除 E1–E8）；
   - 监控：§10 分层指标/事件/JSONL。
3. **行为一致**：每个组件以“验证版行为”为规格，用**离线编译 + 单测 + Track A 指标对照**
   证明等价；不引入实验遗留。
4. **流程**：先在 mgpu_xessmfg 内把上述模块全部**干净重写并离线编译通过**，隔离验证；
   **全部完成后再一次性实机**，不再逐点猜试。
5. **生产者**：先以验证版 producer 二进制作 Track A 基线用于对照；Track B 用自有代码
   （协议 v1，§6）**重写**，逻辑等价，指标对齐后再替换。







## 12. 五大核心子系统的干净重写（对齐验证版）

验证版里这五块是“画面正确/清晰/HDR/带宽”的来源，Track B 的 v1 重写必须逐个补齐。
原则：**不复制源码，逻辑等价重写**；每块先落“离线可验证的参考实现 + 单测”，再接 GPU 着色器与链路。

| # | 子系统 | 验证版参考 | 我们（mgpu_xessmfg） | 现状 |
|---|---|---|---|---|
| 1 | 颜色处理链路 | `060_frame_io` colour sink（NTHANDLE+KEYEDMUTEX）+ 传递函数/PQ | `include/mgpu/fg/colour_pipeline.h`（sRGB/PQ、BGRA8→线性、R10 打包、格式选择）+ consumer 颜色桥改为 NT 句柄 | 参考层 ✅ / GPU 转换 pass 待接 |
| 2 | HUDless 重建 | `085_ui_unblend`（present/UI/occupancy → base） | `include/mgpu/fg/ui_unblend.h`（unblend/overlay/邻域填充） | 参考层 ✅ / GPU 着色器待接 |
| 3 | UI 合成路径 | `synth_ui_dispatch`（faker_fg→producer）+ 插帧后 overlay | 协议 UI 流 + `ui_unblend.h::overlay_ui`；producer `ui_tag` 桩待实现 | 参考层 ✅ / 链路待接 |
| 4 | 光流降级 | `080_warp_upsample` 低置信度局部搜索；MV_SUSPECT 触发 | `include/mgpu/fg/optical_flow.h`（1/8 下采样 + 块匹配 + 置信度 + MV scale） | 参考层 ✅ / GPU pass 待接 |
| 5 | 无损码流传输 | 固定码率 32x8 块内预测（264 字/块，bit-exact） | `include/mgpu/fg/lossless_codec.h`（CONST/DELTA16/RAW 三模式，逐位精确 + 校验和） | 参考层 ✅ / 编码解码着色器待接 |

离线校验：`tests/test_fg_reference.cpp`（29 项，ctest 22/22 全绿）。

### 12.1 实施顺序（每步都可独立验证）
1. **颜色处理链路**：WGC BGRA8 → 转换 compute/pixel shader → `R16G16B16A16_FLOAT`（SDR scRGB）或 `R10G10B10A2`（HDR10 PQ）；HUDless 与 backbuffer 都取自该 sink。
2. **HUDless 重建 + UI 合成**：协议增加 UI 流（`kStreamUi`），producer 从 fakerFG 的 HUDless/UI tag 取资源；consumer 用 `unblend_ui` 生成 HUDless 供 XeFG，插帧后 `overlay_ui` 合成 UI。
3. **光流降级**：consumer 侧 1/8 降采样 + 块匹配 compute（`optical_flow.h` 同构），仅在 MV 缺失/`MV_SUSPECT` 时替换 MV 输入。
4. **无损码流**：MV/depth 槽改为字节缓冲（`streams[].codec=1`），producer 编码 / consumer 解码（`lossless_codec.h` 同构），按带宽预算决定开启。
5. **联调与量化**：`analyze.py` 增加 `codec_on / ui_source / of_used / colour_space` 字段，逐项确认“画面正确”与预算。

### 12.2 判定标准
- 颜色：SDR 桌面下 `wgc_mean` 与消费端 HUDless 均值一致（±2%），HDR 时 PQ 曲线单调。
- UI：开 HUD 前后，`ui_pixels%` 与 `unblend_error`（unblend→overlay 往返）低于 1/255。
- 光流：静态场景 `flow_p95 ≈ 0`；已知平移场景检测误差 < 1 像素。
- 码流：整帧往返 bit-exact（单测已覆盖），链路字节下降比例与 `StreamPercent` 叠加符合 `LOSSLESS_TRANSPORT.md`。

### 12.3 修正：HUDless/颜色**不做跨卡传输**（按验证版设计）

- 颜色来自**消费端 WGC**（渲染卡零成本）；跨卡只传**小数据**：MV/depth（无损码流）
  与 **UI 支撑域 patch**（只含 UI 覆盖处的干净 HUDless 像素，alpha=1 标记）。
- 渲染卡（producer）侧：`synth_patch` = `|P(backbuffer) − H(HUDless)| > 阈值` 的支撑，
  把支撑区的 H 编成 `R10G10B10A2` 写入 `kStreamUi`（UAV 直写，不整帧拷贝）。
- 消费端：`HudlessReconstruct` = `patch.a>0.5 ? patch.rgb : present(WGC)`，结果作为
  XeFG 的 HUDLESS 输入；UI 在真实帧里由 present 自带，插帧帧用重建 base → 无重影。
- 因此 `kStreamHudless` 保留但默认不传（兼容未来直接提供干净 HUDless 的标题）。
- 下一步：支撑域用**无损码流**压缩（空 tile 用 mode=3 稀疏头），并只传非空 32x8 tile。

### 12.4 进度：第 3/4 步

- **第 4 步（无损码流）**：
  - CPU 参考 `lossless_codec.h`：CONST/DELTA16/RAW 三模式、逐位精确（单测通过）。
  - GPU 模块 `codec_win.h`：encode（纹理→字节缓冲，256 线程/tile，组内并行求差分）与
    decode（缓冲→纹理；DELTA16 是串行前缀累加，由 0 号线程顺序还原，保证逐位精确）。
    264 字/tile 布局与 CPU 参考一致，已随产品编译通过。
  - **待接线**：producer 把 MV/depth 槽改为字节缓冲（`streams[].codec=1`）并在发布前编码；
    consumer 检测 codec 标志后解码到本地纹理。开关建议 `MGPU_CODEC=1`，默认关，便于 A/B。
- **第 3 步（光流降级）**：
  - CPU 参考 `optical_flow.h`（1/8 下采样 + 块匹配 + 置信度 + MV scale）单测通过。
  - **待实现 GPU**：两遍 pass（luma 1/8 → 块匹配），输出 R16G16_FLOAT MV；仅在
    `MV_SUSPECT`/无 MV 时替换 XeFG 的 MV 输入（标签 `resourceSize` 需与 MV 网格一致）。
