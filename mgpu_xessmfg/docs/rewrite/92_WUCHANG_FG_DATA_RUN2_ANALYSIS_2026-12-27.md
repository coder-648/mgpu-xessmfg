# 92 Wuchang 真机第二轮（修复后）日志分析（2026-12-27）

> 日志：`logs\instwuchang_bus`（04:4x–04:45，约 6 分钟，10800 批 / 365 个 10s 级样本窗口）。
> 二进制：producer `f06d7522bb041db128dbdc622d940fed` / host
> `f8b73673d12d0cfec4b02db14d4dfb8c` / fakerFG `b3df53dd8a98e87604d405c75650a35c`。
> summary 已补生成（无 `[fg-data]` 行时 summary 不输出该段，属预期：0 事件）。

## 1. 与 91 对比（90/91 修复验证）

| 项 | 第 1 轮（e16941f0/e14f849d） | 第 2 轮（f06d7522/f8b73673） | 结论 |
|---|---|---|---|
| DataHold holds / recoveries | 28 / 27 | **0 / 0** | 无 hold 触发 |
| `colour_only` publications | 57（27 孤立 + 末尾 30） | **0** | 同帧第二拍泄漏已消除 |
| `output_degenerate` | 2（低运动 NOT-4X 误报） | **0** | 退化门限已生效 |
| `4X-VERDICT` | 16 TRUE / 2 NOT-4X（误报） | **24 TRUE / 0 NOT-4X**、5 STATIC-PAIR、7 SKIP-K | 插值判据干净 |
| `camera_fallback` | 7613 帧（恒 1） | 无 hold 日志（不再触发 DataHold）；代码已改为 SL 相机基向量非零即 valid | 语义修正 |
| `out_meas` | mean 118.9 | **mean 119.2**（min 52.9 为启动 k=3；max 121.0） | 稳定 |
| `pair2` / `marker` | 256/256 100% | **366/366 100%** | 稳定 |
| `exec stats` | ok=7560 fail=0 | **ok=10800 fail=0**（sameMv=2） | 无退化/失败 |
| 会话/worker | 单会话，无 teardown | 单会话 `sid=348127233`：spawn=1/active=1/present_ready=1(+2233.9ms)、hot_standby=1、reuse=0、wexit=0 | 稳定 |
| 错误 | 无 DEVICE_REMOVED | 无 DEVICE_REMOVED / Execute failed / ring re-init / worker 重启 | 稳定 |

## 2. 详细统计

- k 分布（`[host] rate=` 366 条）：k=3 29 条（mean out 117.2，min 52.9 启动段）、k=4 253 条
  （mean 119.7）、k=5 51 条（mean **118.8**）、k=6 33 条（mean **118.2**）；k last=4。
  k≥5 期间输出仍 ~119，但 4X 判定按 `SKIP-K` 跳过（7 次），多帧差异仍需专门样本复核。
- 10s perf：稳态 `batch≈30.4/s out≈120.0/s decl≈120.0/s`；`present≈33.15ms`；
  `lim lk=4 wait_avg=26.59ms`；无 `starve/drainfail/pairmiss`（窗口内）。
- starve 5 次（全部恢复，未触发 teardown）：
  141ms（启动首帧后）、157ms、**750ms**、172ms、125ms；
  均 `stream starve -> 1X colour, interp KEPT` → `stream resumed after starve -> FG on`
  + prev invalid/cut(2) 恢复（如 line 244→246、1117→1139）。
- 末尾：`[ev] who=S pause_rx … reason=1` → `[host] bus: EvStreamPause … 1X keep-alive` →
  `EvFlushHistory` → `force 2 self-pair batches`，随后 `[sup] hot standby exit 0xC000013A`
  （Ctrl-C 广播）→ 正常结束；无 resume，符合关闭操作。
- `EvStreamPause → resume_tx (evidence)` 长载入路径本轮仍未出现：最长无证据 750ms
  < 1500ms evidence timeout。建议下一轮专门触发一次 >2s 的地图载入/过场。
- 遥测缺口：run 目录仍无 producer stdout，`[ev] who=P` 未落盘（summary `P_events=0`）。

## 3. 结论与下一步

- 91 的两项修复有效：Wuchang 真机不再出现 DataHold 抖动（本场 0 hold），无 low-motion
  NOT-4X 误报；稳定段 119–120Hz、配对 100%、exec 0 失败。
- 遗留验证项：
  1. 长载入 >1500ms 触发 `EvStreamPause` → 载入结束 `resume_tx (evidence)`（应同 sid、
     无 `standby reuse`/无首帧重拉）；
  2. k=5/6 下用非静止样本核对多帧差异（当前仅 `SKIP-K` + 输出率 ~119 证据）；
  3. 若需观察 `camera_fb` 实际计数，可在 consumer 启动时输出一次 `[fg-data] C:` 基线
     （目前仅在 hold 期间 1Hz 输出）。
