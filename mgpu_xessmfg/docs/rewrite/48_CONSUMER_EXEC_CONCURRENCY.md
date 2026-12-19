# 48 消费卡上 `exec` 高消耗，会不会是"并行任务太多"？（2026-12-12）

## 0. 结论

**很可能有贡献，而且这是结构性的**（不是 bug）：

1. `exec` 是**present 队列上的两个 GPU timestamp** 之间的间隔，包住 `XeFG Execute`
   录进 list 的全部 dispatch（`own_presenter_win.cpp:1270-1272`，读回见 `:1523-1535`；
   `host_pipeline_win.cpp:503-506` 另有一份等价的 `[gpu] pres … exec=`）。
   ⇒ 它是**墙钟**间隔：既含"模型本身的计算"，也含**同卡上其它队列抢占 SM/带宽**、
   以及队列内的任何等待。
2. 我们的 prep（`q_prep`）**按设计就与它并发**：`host_run_win.cpp:193-231` 里
   `pf_thread`（预取 worker）跑 `stage_prepare`（解码 MV/DP → up2 → H 的
   `lut.update_h` + `lut.compose`）**同时**主线程跑 `stage_present`（其中就是 Execute）。
   所以 batch N 的 `exec` 与 batch N+1 的 `prep` 在时间上重叠，这是预取的代价。
3. prep 在 4K 下的 GPU 量级不小：`compose` 是一次**全屏 4K** pass（读 P + 读 H↑ + 写 H'），
   `update_h` 是 33³ 直方图（stride 采样 + 3.6 万线程填充）。两者叠加 ≈0.4–0.8 ms；
   若模型是 SM/带宽敏感型，**重叠造成的 exec 增量往往大于 0.8 ms**（缓存/调度抖动）。
4. 反过来说，`exec` 也可能被"**非并发**"因素抬高：
   - XeFG 内部自身的等待（proxy swapchain 的 pacing/内部 fence）；
   - 我们的 `Present(sync=1)`/waitable 在 interval **之外**，但如果队列里还有上一批的
     收尾工作排在前，ts0 之前的时间不算，ts1 之后也不算 —— 所以这部分**不计入**；
   - 队列空转（依赖没就绪）会**计入**：ts0 与 ts1 之间的任何 gap 都算 exec。

⇒ **结论**：`exec` = "模型 + 同卡并发干扰 + 区间内空转"。要判断三者各占多少，见 §2 的实验。

## 1. 消费卡上到底有哪些东西在跑（同一张卡）

| 队列/来源 | 内容 | 与 exec 的关系 |
|---|---|---|
| `q_present`（presenter 线程） | sink→后缓冲拷贝、tag、**Execute**、Present(sync=1) | `exec` 区间只包住 Execute 的 dispatch；拷贝/`Present` 在区间外 |
| `q_prep`（预取 worker） | codec 解码 MV/DP → up2/upsample → `lut.update_h` + `lut.compose` → `hud.out` | **与 exec 重叠**（预取） |
| XeFG 内部 | 模型的 k−1 次合成、可能的内部 pacing/fence | 计入 exec（它就在这条 list 上） |
| 其它 | DWM/合成器对本窗口的合成、驱动的后台任务 | 不受我们控制，也可能抢占 |

## 2. 实验矩阵（每个开关都能独立跑，60 s 一档）

按"先便宜后贵"排；每组只看 `exec`、`[gpu] prep …`、`present p50/p99`、`rpp`：

| # | 环境 | 想证明什么 | 预期 |
|---|---|---|---|
| E1 | 默认（H 车道 + 预取） | 基线 | `exec` 与 `[gpu] prep hud=…` 同时刻的两个 `[ms]` 相邻 |
| E2 | `MGPU_TAG_HUDLESS=0`（不 tag HUDless ⇒ H 车道不跑） | **去掉 compose+LUT 后 exec 降多少** = 并发+本身的贡献 | 若 exec 降 ≥1 ms ⇒ 并发显著 |
| E3 | `MGPU_H_FUSED=1`（快照直出，present 侧只剩拷贝） | 去掉 present 侧的 down pass | exec 基本不变、`prep hud=` 降 |
| E4 | `MGPU_PF_THREAD=0`（关预取线程 ⇒ capture→prepare→present 同线程串行） | **把 prep 挪到 Execute 之前且不重叠**，`exec` 应降到"单跑"值 | exec↓、`present p50`/延迟↑ |
| E5 | `MGPU_MV_SCALE_PCT=100` vs `33` | 区分"模型变大"与"解码变大" | 100 时 exec 升（模型主导），`dec+up2` 也升（解码） |
| E6 | `MGPU_FUSE_ENC=1` | 去掉 resample 中间纹理（生产者侧，不影响 exec） | exec 不变（对照，验证指标不串） |

**判据**：
- E2 的 Δexec ≥ 1 ms ⇒ 并发（或 H 相关的工作）是 exec 的显著构成；
- E4 与 E1 的 exec 差 = **纯并发增量**（E4 串行化了 prep）；
- 若 E2/E4 都几乎没有变化 ⇒ 高 exec 是**模型本身**（那就只能降 MV 尺寸或降 k）。

## 3. 如果确认是并发，怎么改（按代价）

| 方案 | 做法 | 代价/风险 |
|---|---|---|
| **① 错峰**（最便宜） | prep 的 `compose` 推迟到 **Execute 之后**（下一批 prep 里再补上一批的 H'？不行——H' 是 tag 的输入）→ 改为：`update_h`（LUT）挪到 present 之后，`compose` 保留（它必须早于 tag） | LUT 本来就是慢变量（0.92 平滑），挪走几乎无损 |
| ② 降频 | `update_h` 每 2–4 帧一次（47 §6 P1） | 低 |
| ③ 缩尺寸 | compose 的输入 H↑ 已是 1/2；可把 `MGPU_H_DIV=4`（消费端 CPU 从 8.3→2.1 MB/帧） | 观感轻微下降 |
| ④ 串行（反预取） | 只在"`exec` 接近预算"时临时串行（E4 的动态版） | 延迟上升，需要滞回 |
| ⑤ 换队列优先级 | `q_prep` 降到 `LOW`/`NORMAL`，让模型优先拿 SM | 低风险，收益不确定（取决于驱动调度） |

## 4. 为了让"并发"可量化（下一步，很小）

现在的两个 `[gpu]` 行只有**时长**、没有**绝对时间**，只能靠 1 Hz 对齐粗看。建议（未做）：
在 `GpuTimer::collect` 里额外返回每段的 `ts_start`，两个队列的 timestamp 频率相同（同一 device），
于是可以直接算**重叠**：

```text
overlap_us = max(0, min(exec_end, prep_end) - max(exec_start, prep_start))
```

得到"每批 exec 与 prep 重叠了多少 µs"，就能把 `exec` 拆成
`exec_solo ≈ exec − f(overlap)`，并据此判断 E2/E4 的收益上限。

## 5. 与本轮其它结论的关系

- 这和 47 §5 的"k 上探受 `exec ≤ k·8.33·0.96` 约束"直接相关：
  若 `exec` 里有 1–2 ms 是并发干扰，**上探 k 的余量其实是白白送掉的**；
  先错峰/降频 prep，再看能不能上 k 或换 middle。
- 和 46 的 `metrics` 互补：`metrics` 是**生产端**视角，这里要看的是
  `[gpu] prep …` / `[own] gpu: exec` 两行（已加 `[ms]` 前缀，便于对齐）。
