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
  kLaneUnknown=0（老生产者→消费者退回 env） / kLaneLegacyCodec=1 / kLaneFrCodec=2 / kLaneRawTexture=3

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

默认（消费者）= `kind=codec, mv=legacy, dp=fr`，即此前的 `MGPU_FR_CODEC=d`。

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
