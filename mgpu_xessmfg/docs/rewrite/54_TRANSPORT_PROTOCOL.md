# 54 · 传输协议：三种形态解耦 + 消费者协商（2026-12-14）

> 背景：经过本轮排查，MV/Depth 有三条互斥的数据通路（码流 / raw 纹理 / 升降采样纹理）。
> 现在把它们做成**协议**：消费者选择并在握手时告知生产者，双方按同一 spec 初始化并传输。

## 1. 协议（`include/mgpu/transport/xm_transport.h`）

```
TransportKind
  kTpCodec      = 1   无损码流（buffer 槽；UI patch 也走码流）
  kTpRawTexture = 2   raw 纹理槽（MV/Depth 不编解码；UI patch 仍走码流）
  kTpResample   = 3   升降采样纹理槽（显式降级；degraded=1）

TransportLane（每条流独立）
  kLaneUnknown=0（老生产者→消费者退回 env） / kLaneLegacyCodec=1 / kLaneFrCodec=2 /
  kLaneRawTexture=3 / kLaneRawBuffer=4 /
  kLaneFrCodecDirect=5（★ 2026-12-14：fr 直写/直读共享槽，lock_frame 式，无 staging/DMA）

TransportSpec { magic, kind, mv_lane, dp_lane, ui_lane, mv_pct, slots, flags, crc }
  · mv_pct/slots 的 0 = "用生产者默认"
  · pcrc = fnv1a(前 8 个字段)
```

## 2. 握手（消费者 → 生产者）

1. 消费者启动时 `tp_from_env()` 生成 spec（env 只是默认；见 §4）。
2. `host_publish_session()`（每次 `sreg.sweep`）把 spec 写进该 worker 的 DfSync：
   `tp_req = magic|gen`、`tp_kind/tp_*_lane/tp_mv_pct/tp_slots/tp_flags/tp_crc`、`tp_state=pending`。
3. 生产者 `api_present`／`on_record` 每帧调用 `tx::poll(g_sync)`：
   - 校验 magic/crc；
   - **与当前状态相同 ⇒ 只回 ack，不重建布局**（避免无谓的映射/槽重建中间态）；
   - 不同 ⇒ 应用 lane/pct/slots，`tp_layout_gen++`，`tp_state=applied`，回 `tp_ack`，
     并 `on_relayout_request()` 作废当前槽布局（下一次 on_record 按新协议走 `start_slot_init`）。
4. 生产者的新布局把**每条流的实际 lane**发布到 `XmStreamShared.lane`；
   消费者 `poll_reinit` 看到 anchor generation 变化后重开映射，之后按 lane 选解码器。

## 3. 文件解耦

| 文件 | 职责 |
|---|---|
| `include/mgpu/transport/xm_transport.h` | 协议定义（kind/lane/spec/crc/env） |
| `src/transport/xm_tx_internal.h` | 生产者侧内部接口（协商状态 + 三种模式的策略） |
| `src/transport/xm_tx_apply_win.cpp` | 协商落地：`init_from_env` / `poll` / apply / ack |
| `src/transport/xm_tx_codec_win.cpp` | 形态 A：码流（legacy/fr 的 lane 策略） |
| `src/transport/xm_tx_texture_win.cpp` | 形态 B：raw 纹理槽策略 |
| `src/transport/xm_tx_resample_win.cpp` | 形态 C：升降采样（degraded）策略 |
| `src/transport/xm_producer_win.cpp` | 只做编排：按 tx 的 lane/pct/slots 选择布局与编码/拷贝路径 |
| `src/transport/xm_consumer_win.cpp` | 按 `XmStreamShared.lane` 选 legacy/fr 解码；codec=0 走 texcopy |

## 4. 开关

| 用途 | 新开关 | 兼容旧开关 |
|---|---|---|
| 形态 | `MGPU_TRANSPORT_MODE=codec|raw|resample` | `MGPU_TRANSPORT=resample`、`MGPU_MV_RAW=1` |
| MV lane | `MGPU_MV_LANE=legacy|fr|raw` | `MGPU_FR_CODEC=1/d/m` |
| Depth lane | `MGPU_DP_LANE=legacy|fr|raw` | 同上 |
| UI lane | `MGPU_UI_LANE=legacy|fr` | — |
| MV/Depth 比例 | `MGPU_MV_SCALE_PCT=25..100`（0=auto） | 同名 |
| 槽数 | `MGPU_XM_SLOTS=2..16`（0=默认） | 同名 |

默认（消费者，`plan_from_env()`）= `kind=codec, mv=legacy, dp=legacy, ui=raw`。
想要此前 `MGPU_FR_CODEC=d` 的 depth 码流行为，必须显式设 `MGPU_FR_CODEC=d`（复现台 bat 就是这么设的，
所以日志里才常见 `mv L1/dp L2/ui L4`）；`MGPU_FR_CODEC=1` 则 mv/dp 都走 fr。

## 5. 复现台验证（2026-12-14）

| 用例 | 结果 |
|---|---|
| 消费者请求 = 生产者默认（codec/legacy+fr） | `[tx] consumer spec == current -> no relayout`；1 次布局；`cur.mv=4096/4096`；out 79.5 @k=2 |
| 消费者请求 **raw** | `[tx] applied consumer: kind=2 mv=3 dp=3`；`tx: relayout`；`slots: ok canonical=0 codec=1`（UI 仍 codec）；消费者 `ring re-init` + `[xm] raw mv copy`；out 93.1 @k=2 |
| 关 consumer（Ctrl-C/自终止） | 生产者同帧停手；无 DEVICE_REMOVED |

> raw 33% 的 MV 仍为 0（§8.3 的粗分辨率共享槽问题，与协议无关）；
> 协议链路本身已验证：模式切换、布局重建、消费者重开、按 lane 解码全部生效。

## 6. 下一步

1. 把 MV/Depth 的**编码/拷贝函数体**从 `xm_producer_win.cpp` 继续下沉到
   `xm_tx_codec_win.cpp` / `xm_tx_texture_win.cpp`（当前先解耦了策略与文件，函数体仍在主文件）。
2. 修 raw 33% 的共享槽（`mv_slot/al_mv` 按内容尺寸分配/对齐），之后 `MGPU_TRANSPORT_MODE=raw` 即可上线。

## 7. 2026-12-14 第二步：按流的 TransportPlan（消费者完全拥有传输定义）

> 目标：**传什么、怎么传由消费者决定**；生产者在握手前不做任何传输初始化，
> 收到计划后才创建，消费者结束后析构。

### 7.1 协议升级：从"全局 spec"到"按流计划"

```cpp
StreamProtocol : kSpCodec(1) / kSpRawTexture(2) / kSpResample(3)
StreamImpl     : kImplLegacy(0) / kImplFr(1)
StreamSpec     : {protocol, impl, width, height, pct, slots, flags}   // 0 = 自动
TransportPlan  : { magic, version, count=3, StreamSpec s[3], crc }
                  s[0]=MV, s[1]=Depth, s[2]=UI patch —— **任意流 × 任意协议 × 任意参数**
```

### 7.2 握手/生命周期

```
消费者: plan_from_env()  ->  host_publish_plan()  ->  DfSync.tp_plan_*（req=(pid<<32)|gen）
生产者: tx::poll() 每帧:
          req 未变 -> 什么都不做
          校验失败 -> tp_plan_state=rejected
          与当前计划相同 -> 只 ack（不重建）
          不同 -> g_plan=...; g_ready=true; ack; tp_plan_gen++; on_relayout_request()
消费者: 等待期间（host_init_inputs 的 ring 等待循环）**持续重发**计划（幂等）；
        生产者建好布局后 ring.init 成功，继续正常流程。
消费者结束: 心跳过期 5s -> tx::teardown() -> on_teardown_request() 释放
        映射/堆/槽/围栏/fr staging；保留"已见 token"防止在无消费者时反复重放。
```

**关键修复（鸡生蛋）**：消费者原本在 `host_init_inputs` 里等生产者布局，
而生产者要等计划。现在初始化顺序改为 `session -> inputs`，并在 ring 等待循环里
持续 `host_publish_plan()` ⇒ 双方都能推进。

### 7.3 验证（复现台）

```
producer: [tx] producer transport: idle (waiting for consumer plan)
producer: [tx] applied plan: mv(proto=1 impl=0) dp(proto=1 impl=1) ui(proto=1 impl=0)
consumer: [host] plan -> producer ... / [host] plan applied by producer: state=1 gen=1
producer: slots: ok ...（1 次）；cur.mv=4096/4096；out 82.6 @k=2
producer: [tx] producer transport torn down (consumer gone)   ← 恰好 1 次
```

### 7.4 仍待完成（下一步）

1. 把 MV/Depth 的**编码/拷贝函数体**与**槽资源创建**继续下沉到
   `xm_tx_codec_win.cpp` / `xm_tx_texture_win.cpp`（当前已把"策略/参数/生命周期"
   完全解耦，函数体仍在主文件）。
2. UI patch 的 lane 已在协议里，但消费者 `decode_patch` 仍固定用 legacy codec；
   需要按 `streams[Ui].lane` 选择（UI impl=fr 时）。
3. raw 33% 的共享槽问题（§8.3）与协议无关，修好即可任意流选择 raw。


## 8. 2026-12-14 第三步：编码实现下沉 + 缺陷修复

### 8.1 已下沉

- **MV/Depth 编码函数体**已从 `xm_producer_win.cpp` 移到 `xm_tx_codec_win.cpp`
  （`codec_encode_mv/dp`：按 lane 选 fr_encode+PendingCopy 或 encode_to_slot_staged）。
  主文件只填 `StreamIo{list,slot,src,src_state,w,h,fmt}` 并调用；通过
  `tx::detail::{device,slot_mv,slot_dp,slot_width,dma_copy_enabled,ensure_fr_stage,
  fr_stage,add_pending_copy,legacy_encode,note_enc_fail}` 这些薄原语访问内部状态，
  不再把 g_* 全局暴露给策略文件。
- raw 纹理拷贝仍在主文件（texture 策略文件负责协议判定）；下一步继续下沉。

### 8.2 已修缺陷

| 缺陷 | 修复 |
|---|---|
| UI 流的显式尺寸字段没生效 | `on_record` 里按 `plan.s[Ui].width/height` 覆盖 patch 尺寸 |
| 消费者 UI patch 总是用 legacy codec | `decode_patch` 按 `streams[Ui].lane` 选 fr_decode（私有 buffer + UAV 状态） |
| 槽的物理大小按渲染尺寸算 | 改为按内容尺寸 `w_s/h_s`（raw 33/50% 的偏移/行距契约更一致） |

### 8.3 仍未解决

- **raw 粗分辨率（25/33/50%）MV 仍为 0**：100% 正常；内容尺寸分配已改仍不通，
  说明剩余问题在共享纹理在非 4K 尺寸下的拷贝/行距契约（与协议无关）。
- raw 纹理拷贝的函数体还留在主文件。

### 8.4 回归

默认（codec）复现台：`[tx] applied plan: mv(proto=1 impl=0) dp(proto=1 impl=1)` →
`cur.mv=4096/4096`、out 99.1 @k=2；raw 计划：`mv(proto=2)` 生效、out 103.1（MV 仍 0）。

## 9. 2026-12-14 第四步：raw 改 buffer 承载（缺陷修复）+ 拷贝下沉

### 9.1 根因与修法

raw（纹理）在 25/33/50% 一直读到 0，100% 才正常 —— 排除源/格式/状态/fence/对齐后，
判定为共享纹理在非 4K 尺寸下的 sub-box 拷贝契约问题。

**修法：raw 统一用 buffer 承载**（`XmStreamShared.codec = 2`，`lane = kLaneRawBuffer(4)`）：

```
生产者: 纹理 --CopyTextureRegion(footprint)--> 私有 staging buffer
        --DMA CopyBufferRegion--> 共享 buffer（行距 256 对齐）
消费者: 共享 buffer --CopyTextureRegion(footprint)--> 本地纹理
```

- 任意尺寸（25/33/50/100%）都安全；缓冲行距固定 256 对齐，不再依赖共享纹理行距。
- `codec` 字段语义明确：**0 纹理 / 1 码流 / 2 raw-buffer**；
  `mv_codec_stream/dp_codec_stream` 改为 `codec == 1`（之前 `!= 0` 会把 2 误判成码流）。
- 这段实现已下沉到 `xm_tx_texture_win.cpp`（`texture_copy_mv/dp`），通过
  `tx::detail::{ensure_raw_stage, tex_to_buf, bar, add_pending_copy}` 访问内部原语。

### 9.2 复现台结果

| 配置 | 本地 MV/DP | 输出(k=2) | DEVICE REMOVED |
|---|---|---|---|
| 默认 codec（mv=legacy, dp=fr） | 4096/4096 | 99.1 | 0 |
| **raw（25/33/50 均可）** | **4096/4096** | 95.6 | **0** |

### 9.3 现状

- 三种传输（codec / raw / resample）与三条流（MV/Depth/UI）已完全由消费者计划驱动，
  生产者零初始化、握手后创建、消费者结束后析构。
- 编码与 raw 提交实现都已下沉到各自策略文件；主文件只剩编排与发布。

## 10. 2026-12-14 第五步：按模块/协议拆分（代码级接口，不是 `.inc` 拼接）

### 10.1 拆分结果

```
include/mgpu/transport/xm_transport.h      传输协议（Kind/Lane/Spec/Plan/CRC/env）
src/transport/xm_tx_internal.h             生产者侧协议内部（plan 状态 + detail 原语）
src/transport/xm_tx_apply_win.cpp          协商：poll / ack / relayout / teardown
src/transport/xm_tx_codec_win.cpp          协议：codec（legacy/fr 编码）
src/transport/xm_tx_texture_win.cpp        协议：raw（纹理/buffer 承载）
src/transport/xm_tx_resample_win.cpp       协议：resample
src/transport/xm_tx_stage.h/.cpp           模块：staging 池（fr/raw 暂存 + 待提交拷贝）
src/transport/xm_tx_diag.h/.cpp            模块：日志 + 源纹理诊断采样
src/transport/xm_producer_win.cpp          编排：会话/初始化/record/present/发布
src/transport/xm_consumer_win.cpp          消费者会话：打开槽/acquire/ack/pair
src/transport/xm_consumer_transport_win.cpp 消费者传输：copy_to_local / decode_patch（按 lane）
```

### 10.2 两个新模块的接口

**staging 池**（`xm_tx_stage.h`）—— 主文件不再持有任何暂存资源：
```cpp
stage::bind_device(dev);  stage::set_dma_copy(on);
stage::ensure_fr(stream,bytes);  stage::fr(stream);
stage::add_copy(stream,slot,dst,bytes,src);  stage::pending_count();
stage::ensure_raw(stream,bytes);  stage::release_all();
```
`MGPU_DMA_COPY` 的开关也从主文件搬进模块（`stage::dma_copy()`）。

**诊断/日志**（`xm_tx_diag.h`）：`xm_tx::dbg()`、`xm_tx::diag_src_block()`，
被所有传输策略共用（主文件用 `using` 引入，调用点零改动）。

### 10.3 消费者传输模块

`copy_to_local`（codec 解码 legacy/fr、raw 纹理、raw buffer）和 `decode_patch`
整体搬到 `xm_consumer_transport_win.cpp`，随行的单深度解码作业队列
（`FrJobQ/FrJobStat`）也一起搬走；`xm_consumer_win.cpp` 只剩会话职责。

### 10.4 回归（拆分后，复现台）

| 配置 | 本地 MV/DP | 输出(k=2) | DEVICE REMOVED | teardown |
|---|---|---|---|---|
| 默认 codec | 4096/4096 | 102.5 | 0 | 1 |
| raw（buffer） | 4096/4096 | 101.4 | 0 | 1 |

## 11. 2026-12-14 第六步：state 模块 + layout/资源模块

### 11.1 共享状态模块（`xm_producer_state.h` / `xm_producer_state_win.cpp`）

生产者原来把 ~140 个全局定义在**匿名命名空间**里，跨 TU 无法共享（内部链接）。
现在：

```
namespace xm_p {            // 声明在头文件（extern），定义只在一处
extern ID3D12Device* g_dev;  extern Slot g_slot[N];
extern ComPtr<ID3D12CommandQueue> g_copyq, g_dma_q;
... 设备/槽/队列环/会话/限帧/credit/指标/传输开关/元数据/staging 状态 ...
}
```

- 类型 `Slot` / `Pending` / `ProdMetrics` / `TransportMode` 与常量 `N` / `kCopyRing`
  一起进头文件；主文件和所有模块 `using namespace xm_p;` 后**调用点零改动**。
- 头文件提供 `namespace xm = mgpu::fg::xm;` 别名（`xm::` 在模块里直接可用）。

### 11.2 布局/资源模块（`xm_tx_layout.h` / `xm_tx_layout_win.cpp`，~790 行）

| 内容 | 说明 |
|---|---|
| `ensure_queues()` | DIRECT 环 + COPY(DMA) 环（per-slot 分配器/list/fence） |
| `ensure_slots_impl()` | 共享堆/数据映射/槽资源/命名句柄/文件映射（工作线程里跑） |
| `publish_anchor()` / `declare_unsupported()` | anchor 与"不支持"声明 |
| `start_slot_init()` / `slot_init_thread()` | 槽初始化线程（`g_slots_state` 记账） |
| `synth_patch()` / `ensure_synth()` | UI 支撑域合成（P/H -> patch） |
| `copy_formats_ok()` / `to_state()` | 格式族比较 / state 转换 |

导出接口只 5 个（`ensure_queues` / `declare_unsupported` / `copy_formats_ok` /
`synth_patch` / `start_slot_init` / `to_state`），其余模块内部使用。

### 11.3 踩到的坑（重要）

搬迁时 layout 里**同时**残留了 `g_slots_state / g_meta / g_mvs / g_dps` 的定义
（`xm_layout::` 命名空间），把 state 模块的同名 extern **遮蔽**成两个不同变量：
主文件读到 `slots_state=1` 永远不变 → 不发布 → 消费者 MV 全 0。
教训：**拆分后必须扫描模块内是否还有 `g_*` 定义**（`awk` 扫 indent-0 定义行），
并且同名变量只能有一个定义处。

### 11.4 回归（拆分后）

| 配置 | 本地 MV/DP | 输出(k=2) | DEVICE REMOVED | teardown |
|---|---|---|---|---|
| 默认 codec | 4096/4096 | 101.8 | 0 | 1 |
| raw（buffer） | 4096/4096 | 100.4 | 0 | 1 |

主文件：3897 -> **2925 行**（编排：会话/record/present/API）。

## 12. 2026-12-14 第七步：record / encode / util 三个模块

### 12.1 新增模块

| 模块 | 内容 | 对外接口 |
|---|---|---|
| `xm_record.{h,cpp}` | `on_record`（claim 槽 / 抓 P/H / patch 提交）+ `patch_dims_from_frame` + `record_patch_on_title_list` | `on_record()` |
| `xm_tx_encode.{h,cpp}` | `encode_staged`（本地编码 -> staging -> 槽）、`encode_to_slot_staged`、`ensure_h_objects`、`record_h_down`、`copy_h_to_slot`、`copy_src_to_slot`、`encode_patch_into_slot` | 6 个（记录/呈现共用） |
| `xm_prod_util.{h,cpp}` | `env_bool` / `qpc_us_now` / `wait_until_us` / `open_sync` / `open_camera` / `mkname` / `credit_*` | 全部（工具 + credit 闸门） |

### 12.2 当前生产者结构（按职责）

```
state      xm_producer_state_win.cpp   共享状态唯一拥有者
util       xm_prod_util_win.cpp        环境/QPC/等待/共享页/相机/credit
layout     xm_tx_layout_win.cpp        队列环/槽布局/anchor/synth
encode     xm_tx_encode_win.cpp        编码/拷贝（staging -> 槽）
record     xm_record_win.cpp           Record 回调（游戏 list）
协议       xm_tx_codec/texture/resample/apply
diag       xm_tx_diag_win.cpp          日志/源诊断
staging    xm_tx_stage_win.cpp         fr/raw 暂存 + 待提交拷贝
orchestr.  xm_producer_win.cpp         init/session/启动停止/present/API 表
```

### 12.3 回归

| 配置 | 本地 MV/DP | 输出(k=2) | DEVICE REMOVED | teardown |
|---|---|---|---|---|
| 默认 codec | 4096/4096 | 100.6 | 0 | 1 |
| raw（buffer） | 4096/4096 | 102.9 | 0 | 1 |

主文件：2925 -> **1790 行**（本轮共 3897 -> 1790）。

## 13. 2026-12-14 第八步：发布模块（present tail）

### 13.1 拆出 `xm_present_publish.{h,cpp}`（260 行）

`api_present` 的后半段整体搬出，保持**顺序纪律**在一个函数里：

| 段 | 内容 |
|---|---|
| ④b | credit live 且无数据槽 -> 抑制发布（返回 false，调用方直接 return） |
| ⑤ | 写 `g_meta`（frame_key/pub_seq/qpc/flag/published）+ `frames[slot]` + head |
| ⑥ | **最后** Signal 槽 fence（独立队列 / 游戏队列） |
| 指标 | 整帧 CPU 时长、pub 计数、每帧设备丢失检查 |
| 推进 | 限帧 `after_present`、三时间戳、cap 发布、心跳、acc |
| 遥测 | 1 Hz JSONL（pace/credit/cap/sess）+ 状态行 + 前 5 帧 marker |

`metrics_log_1s` / `metrics_reset_window` 也一并搬进该模块（它只依赖 state + 日志）。

调用点变成一行：
```cpp
if (!xm_pub::publish_frame(slot, published_val, sig_q, sig_f)) { return; }
```

### 13.2 回归

| 配置 | 本地 MV/DP | 输出(k=2) | DEVICE REMOVED | teardown |
|---|---|---|---|---|
| 默认 codec | 4096/4096 | 101.6 | 0 | 1 |
| raw（buffer） | 4096/4096 | 102.4 | 0 | 1 |

主文件：1790 -> **1400 行**（累计 3897 -> 1400）。

## 14. 2026-12-14 第九步：流提交模块 + 生命周期模块

### 14.1 `xm_present_streams.{h,cpp}`（731 行）—— api_present 的 ④ 段

整段搬出（662 行），用上下文结构体把 in/out 局部变量显式化：

```cpp
struct SubmitCtx {
    uint32_t slot;                        // in/out（CMD_OPEN 会改写）
    uint64_t published_val;               // out
    ID3D12CommandQueue* sig_q;            // out
    ID3D12Fence* sig_f;                   // out
};
bool submit_streams(void* queue_raw, SubmitCtx& ctx);  // false = 本帧中止
```

内容：codec/raw/resample 三条流分派、独立队列（游戏 Signal -> 拷贝队列 Wait ->
Execute）、H 车道、UI patch、DMA bulk copy、设备丢失诊断。原函数里 6 处
`return;` 改为 `return false;`（lambda 内的 `return;` 保持不变——用括号栈 + `[&]`
判定，踩过一次"嵌套 if 里误判"的坑）。

### 14.2 `xm_producer_lifecycle.{h,cpp}`（235 行）

`api_start` / `api_shutdown` / `api_ui_tag` / `api_set_game_fg` / `api_frame_begin`
整体搬出（环境开关解析、订阅 fg api、初始化顺序、退出清理）。

### 14.3 池资源归位

`g_pool_*`（消费者预取池）从主文件匿名命名空间迁到 state 模块；
`ensure_pools/reset_pools` 移到 layout 模块并导出 `ensure_pools()`。

### 14.4 回归

| 配置 | 本地 MV/DP | 输出(k=2) | DEVICE REMOVED | teardown |
|---|---|---|---|---|
| 默认 codec | 4096/4096 | 96.8 | 0 | 1 |
| raw（buffer） | 4096/4096 | 101.0 | 0 | 1 |

主文件：1400 -> **576 行**（累计 3897 -> 576，仅剩早退门 + 选槽 + 编排 + API 表）。

## 15. 2026-12-14 第十步：协议端到端对齐（可机械验证）

### 15.1 一份规则，三处打印

`xm_transport.h` 新增三个纯函数（两端共用）：

| 函数 | 作用 |
|---|---|
| `plan_lane(spec)` | **唯一**的 (protocol, impl) -> lane 映射（codec/legacy=1, codec/fr=2, resample=3, raw=4） |
| `plan_check(p, &why)` | 语义校验：协议/实现/lane/pct/slots/几何自洽；返回第一条原因 |
| `plan_format(p, buf, n)` | 规范化字符串：`mv(p1 i0 w0 h0 pc0 sl0 f0 L1) ...` |

三处日志（字段顺序完全一致，`L<n>` 直接可比）：

```
[host] plan:            mv(... L1) dp(... L2) ui(... L4)      // 消费者组计划（先校验）
[tx] applied plan: ...  PLAN=mv(... L1) dp(... L2) ui(... L4)  // 生产者应用后回读
[rx] streams:           mv(... L1) dp(... L2) ui(... L4)      // 消费者按控制块解析的视图
```

机械比对（复现台）：
```bash
grep -o 'PLAN=.*' prod.out | head -1
grep -o '\[rx\] streams:.*' cons.log | head -1
# 两行的 L 值必须逐项一致；不一致即协议错位
```

### 15.2 对齐检查抓到的两个真实缺陷

1. **UI 流计划不真**：默认计划把 UI 声明成 codec，但 canonical 的 H 车道实际把
   降采样 HUDless **纹理**拷进 UI 槽（codec=0）。现在默认 `ui_p = kSpRawTexture`，
   生产者 `codec_ui` 完全由计划的 UI 协议决定（`MGPU_UI_PROTO=codec` 才走码流），
   lane 也统一由 `plan_lane()` 发布。
2. **raw + FR 的 impl 矛盾**：`MGPU_FR_CODEC=d` 会给 raw 流留下 `impl=fr`，
   计划自相矛盾（生产者一直默默忽略）。`plan_from_env()` 现在做规范化：
   非码流一律 `impl=legacy`；`plan_check()` 作为硬门槛在生产者侧拒绝坏计划。

### 15.3 回归（对齐后）

| 配置 | 计划/host | 生产者 applied | 消费者 rx | MV/DP | 输出 |
|---|---|---|---|---|---|
| 默认 | mv L1 dp L2 ui L4 | 同左 | 同左 | 4096/4096 | 99.0 |
| raw | mv L4 dp L4 ui L4 | 同左 | 同左 | 4096/4096 | 97.9 |

均 0 DEVICE REMOVED、teardown 一次。

## 16. 本轮收尾总结（2026-12-14）

### 16.1 提交序列（f83ae379 之后）

| 提交 | 内容 |
|---|---|
| `7cdc6da0` | 传输按模块/协议拆分（diag / stage / consumer-transport 三个模块） |
| `78df5626` | marker 注释 unicode 还原（仅注释） |
| `334c0573` | 共享状态模块 `xm_producer_state` + 布局/资源模块 `xm_tx_layout` |
| `569d056b` | record / encode / util 三个模块 |
| `722c7fcf` | 发布模块 `xm_present_publish`（⑤元数据 + ⑥fence + 指标/遥测） |
| `a479c17b` | 流提交模块 `xm_present_streams` + 生命周期模块 `xm_producer_lifecycle` |
| `0a52045f` | 文档行数更正 |
| `a67535e7` | 协议端到端对齐（plan_lane/plan_check/plan_format + 三处日志 + 两个真错位修复） |
| `7e8b152b` | 计划对齐规则单测（Linux 纯核可跑）+ 协议头可移植 |

### 16.2 最终文件结构（生产者 12 个源文件，全部 < 800 行）

```
state     xm_producer_state_win.cpp   共享状态唯一拥有者（+ 池）
util      xm_prod_util_win.cpp        env/QPC/等待/共享页/相机/credit
layout    xm_tx_layout_win.cpp        队列环/槽布局/anchor/synth/pools
encode    xm_tx_encode_win.cpp        编码/拷贝（staging -> 槽）
record    xm_record_win.cpp           Record 回调（游戏 list）
streams   xm_present_streams_win.cpp  ④ 流提交（codec/raw/resample/H/UI/DMA）
publish   xm_present_publish_win.cpp  ⑤元数据 + ⑥fence + 指标/遥测/限帧推进
lifecycle xm_producer_lifecycle_win.cpp api_start/shutdown 等 5 入口
codec     xm_tx_codec_win.cpp          codec 策略（legacy/fr）
texture   xm_tx_texture_win.cpp        raw 策略（纹理/buffer）
resample  xm_tx_resample_win.cpp       resample 策略
apply     xm_tx_apply_win.cpp          协商（poll/ack/relayout/teardown）
main      xm_producer_win.cpp          576 行：早退门 + 选槽 + 编排 + API 表 + tx 回调
```

消费端：`xm_consumer_win.cpp`（会话，459 行）+ `xm_consumer_transport_win.cpp`（按 lane 传输，704 行）。

### 16.3 验证（拆分 + 对齐后）

| 配置 | 三处计划一致 | MV/DP | 输出(k=2) | 设备移除 | teardown |
|---|---|---|---|---|---|
| 默认 codec | L1/L2/L4 | 4096/4096 | 101.6 | 0 | 1 |
| raw | L4/L4/L4 | 4096/4096 | 99.2 | 0 | 1 |

单测：`mgpu_transport_tests` 新增 4 组计划用例（Linux g++ 10/10 通过）。

### 16.4 下一步（新对话）

**不同协议的实测矩阵 + 双卡分环节消耗**：见 `55_PERF_MATRIX_PLAN.md`。
Phase 1 用现有 CSV/日志即可对比协议；Phase 2 补 GPU 时间戳埋点后，
按"渲染卡编码/DMA/等待"与"显示卡解码/呈现/等 fence"分列填表。
