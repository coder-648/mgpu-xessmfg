# 15 MV / 深度 + 光流降级（MV & Depth & OF）

## 15.1 职责与边界

给 XeFG 提供**同一网格、方向/单位正确**的运动矢量与深度；当游戏 MV 不可用时，
在显示卡上自己算一张可用的矢量场。

边界：不做配对（12）、不做颜色（14）、不决定是否插帧（18）。

## 15.2 验证版事实

### 15.2.1 语义（谁告诉消费者“这些 MV 是什么”）

- `ProducerInfo.input_flags`：`kInputFlagMvNdc/MvJittered/HiResMv/MvDilated/Mv3D/
  CameraMotion/MvInvertX/MvInvertY`（`mgpu_shared.h:158-190`）。
- 生产者自己的在线探针结论：`FrameShared.semantics`（`kSemMvUnit/Sign/Depth/
  MvUsable/QualityKnown`，`:247-262`）。
- 实测结论：**不同 lane 的 MV 语义不同**；CP2077 的 DLSS-G 块给 D32 depth + 非预期
  MV，只有 Upscaler lane 给 XeFG 正确的 R32 depth + RG16F MV（`03` 文档、真机记录）。
- 消费端有 `--mv-sign`/`--mv-scale`/`--mv-auto` 等现场开关；`mv_auto` 在
  “producer 有 MV 且非 Unreal 策略”时用原生 MV（`140_frame.inc:407-441`）。

### 15.2.2 StreamPercent 与上采样

- 生产端每条流有 `percent`（100..400，`mgpu_shared.h:604-614`），
  `compute_target()` 决定内容矩形；MV 与 depth 的 slot 容量可以不同，
  但**消费端必须把两者重建到同一尺寸**（`030:995-1019`, `15_MV_DEPTH_OF` 规则）。
- 消费端 `080_warp_upsample.inc`：
  - `ensure_upsample_targets(w,h)` / `record_upsample(slot)`：
    一个 joint pass 同时重建 MV + depth 到目标尺寸（默认输出尺寸；可选游戏渲染尺寸）；
    shader 为 `shaders/upsample_joint.hlsl`；
  - XeFG 要求两者 `resourceSize` 相同，因此 upsample 是 all-or-nothing。
- 也支持 `--streams=rawmv,rawdepth`（dumb producer）：producer 1:1 拷，
  consumer 重采样/转换（`admin` 的 `kRequestRawMv/RawDepth`）。

### 15.2.3 MV 校验与光流

- `060_frame_io.inc:686+ init_mv_verify()`：把解码后的 MV 与下一帧颜色做残差/相关性
  校验，输出 `semantics`（是否 usable/quality），失败只降级不阻断。
- `080_warp_upsample.inc` 的 warp/OF 路径：`--fg-of` 强制光流；`--mv-auto`
  在 MV 无数据/可疑时切光流（`140_frame.inc:407-441` 的 `mv_from_flow`）。
- FFX optical flow 后端：`dynamic_frame.cpp:107-109` 引入 `ffx_opticalflow`，
  `120_dump_of.inc` 提供 dump/诊断。
- 真机教训：PBZ 的 MV 全零/无相关性 → 必须能降级；而“零 MV”不能当 reset（I5）。

## 15.3 失败模式

| 现象 | 原因 | 处置 |
|---|---|---|
| 插值画面撕裂/重叠 | MV 符号/单位错 | `semantics` + 现场开关；优先用实测 |
| XeFG 拒绝 tag | MV/depth 尺寸不一致 | joint upsample；同尺寸断言 |
| 运动中拖影 | MV 是低分辨率/已 dilate | 重建到正确 grid；必要时光流 |
| **运动中边缘回拉/双影（平坦区正常）** | 把 **dilated** MV **加权平均**着缩小 ⇒ 边缘得到「半前景半背景」的不存在速度 | `MGPU_MV_PICK=1`（前景取：完整 footprint 里取与参考深度同一表面的 texel，不平均）。原理与 A/B 步骤见 `43_FLOW_AUDIT.md` §27 |
| 完全静止/黑 | MV 死字段仍被喂 | `MV_SUSPECT`/`MvUsable=0` → 光流 |
| 帧间抖动 | 每帧 MV scale 不一致 | scale 随帧记录（`FrameShared.mv_scale_*`） |

## 15.4 重写方案

- 纯逻辑参考：`include/mgpu/fg/optical_flow.h`（已有）：
  1/8 均值降采样 + 块匹配（SAD）+ 次优差置信度 + `flow_mv_scale()`。
- 传输/几何：`include/mgpu/transport/stream_plan.h`（本次新增）负责
  MV/depth 的 slot 与 percent 规划、同尺寸校验。
- Windows 层：
  - `MvDepthRingPublisher/Consumer`（已有）负责槽与句柄；
  - `df_consumer_win.cpp` 负责 wait_ready + copy_to_local；
  - upsample/verify 的 GPU pass 接入（与 `080` 等价），开关 `MGPU_UPSAMPLE=1`。
- 规则：
  1. **MV 与 depth 同 grid** 是硬约束；任何只改一条流的操作都要同步。
  2. 语义优先级：实测 `semantics` > `input_flags` > 现场开关 > 默认。
  3. 光流只在 MV 缺失/可疑时启用；置信度低的块不写（保留 0 或上一帧）。
  4. 光流输出必须与 MV 同尺寸/同 scale 约定，否则不 tag。

## 15.5 验收

- 离线：已知平移场景检测误差 < 1 px（`test_fg_reference.cpp`）；
  静止场景 `flow_p95≈0`；`stream_plan` 在 MV/depth 内容不同时置 `needs_rebuild`，
  且 `require_same_content=1` 时返回错误。
- 真机：`mv=fmtsize` 与 depth 一致；`pair exact` 正常；
  `K_1x_mv`（因 MV 缺失早退）应接近 0；切光流时画面无冻结。

## 15.6 当前状态

- 参考实现与单测已有；共享环发布/消费已有（Windows 编链）。
- 待接线：joint upsample pass、MV verify pass、FFX OF host 接线（Windows）。
- 本次新增 `stream_plan` 的 MV/depth 同尺寸与容量校验，从源头避免“尺寸不一致”。
