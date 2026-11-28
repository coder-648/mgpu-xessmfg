# 输出平滑度的可复现度量（2026-11-28）

> 工具：`dynamic_frame/scripts/df_smooth.py`　测试：`tests/df_smooth`（15 项）
> 数据源：`--metrics-frames` 的 `frames.jsonl`（每批次一行，**已有**，不需要重新采集）

## 0. 一句话

平滑度不是"方差小"，而是**每一张图有没有落在该落的那个刷新上**。
`frames.jsonl` 里的 `sync_refresh` 是 `DXGI_FRAME_STATISTICS.SyncRefreshCount` ——
硬件 vblank 计数、整数、无 QPC 抖动。相邻两行之差就是"这一批占了多少个刷新"，
与 `k·m` 一比就是一个**二值事实**。所以这件事可以做到"比人眼准"，因为它是数的，
不是感觉的。

## 1. 为什么现有的 `M2_std_vb` / `M7_cv` 不够

| 问题 | 说明 |
|---|---|
| 平均掉了尾巴 | 99% 完美 + 1% 掉帧：CV ≈ 0.03（看起来极平滑），而那 1% 正是人眼唯一看见的 |
| 分不清漂移与抖动 | 每帧都晚 0.3 vb（看不见）与每 10 帧晚一下（刺眼）可以有一模一样的 σ |
| 口径是"相邻差" | `out_vb` 是**我们自己算的**，面板到底给了几个刷新它不知道 |
| 超供看不见 | 两批挤进同一个刷新时 `out_vb` 仍是完美的 3.000，CV 仍是 0 —— 但有一批从没上屏 |

第四条是本轮实测发现的（见 §4 的 FAIL 行）：**过供时所有"均匀性"指标都会说很好**。

## 2. 定义：五个类 + 三个数

对每个相邻批次对（用后一批的 k、m）：

```text
Δref = sync_refresh(n) − sync_refresh(n−1)        硬件刷新数，整数
ideal = k·m                                       这一批"应该"占几个刷新

perfect      Δref == ideal        正好落地
late         Δref == ideal + 1    晚一个刷新（相位错一次，画面"顿"一下）
early        Δref <  ideal        早一个刷新（上一批没占满 → 重复/跳帧）
same vblank  Δref == 0            两批挤同一个刷新 → **有一批没上屏**（超供）
stall        Δref ≥  ideal + 2    卡顿/丢刷新
```

三个输出（每个 (k,m) 分组各一份）：

```text
slip/s      (n − perfect) / 秒      "没落对位置"的批次数
hitch/s     stall / 秒              其中"多占 ≥2 个刷新"的
phase_p99   p99 |phase − median|    相位抖动（单位 vb；只有 perfect 的样本参与）
```

**判定（120 Hz，1 vb = 8.33 ms）**

| | slip/s | hitch/s | phase_p99 | 含义 |
|---|---|---|---|---|
| PASS | ≤ 0.5 | ≤ 0.1 | ≤ 0.25 vb | 肉眼在运动画面里也挑不出来 |
| WARN | ≤ 2.0 | ≤ 0.5 | ≤ 0.50 vb | 认真看能看出，日常可接受 |
| FAIL | 超过任一条 | | | 有明确可见的顿挫 |

阈值依据：1 vb = 一整个理想间隔的 100%，在运动画面里必被察觉；0.25 vb ≈ 2 ms，
是当前 pacer 的实测水平（见 §4），留 3–4 倍余量。**阈值的绝对位置需要一次
配对比较（A/B）来校准**，但"谁更好"的排序不需要校准。

## 3. 它看不见什么（必须写在前面）

批次边界之间的 k−1 张**生成帧**是 XeFG 内部 present 的，DXGI 的 frame statistics
只统计我们自己的 Present。所以 `Δref = 3` 既可能是 `1,1,1`（完美）也可能是
`1,2,0`（中间顿一下）—— 那是库内 pacer 的事（缺陷 D5），本工具管不到。

要看那一层只有三条路：

1. **PresentMon 的 ETW**（推荐，一次 120 s 跑）：

   ```bat
   PresentMon.exe --process_name Cyberpunk2077.exe ^
       --output_file df_presentmon.csv --terminate_after_timed 120
   ```

   看 `msBetweenDisplayChange` 的分布 —— 它是**每一张上屏的图**（含生成帧）的间隔。
   注意：需要先确认它能看见 XeFG 生成的帧（它们由库在内部 Present，通常是
   独立的 DXGI Present 调用，PresentMon 能看到）；如果只看到我们自己的 1/k，
   那这条数据只能用来验证批次层。
2. 改成自己插值（`--fg warp` + FSR3 式 pacer），间距就归我们管了（架构级决定）。
3. 高速相机 / 光电二极管（不必）。

## 4. 本机实测（已有 trace，`collect_2026*`，已按 §4.5 的有效性门过滤）

```text
组                       k  批/秒  perfect  slip/s  hitch/s  相位p99   stale   判定
50 限帧，3x             3   39.9   99.5%    0.18    0.07    0.005 vb   0.6%   PASS
50 限帧，3x（另一段）   3   39.9   99.5%    0.19    0.09    0.007 vb   0.5%   PASS
4x，阶跃后稳态          4   30.0   99.6%    0.11    0.11    0.012 vb   0.1%   WARN
k 3→4 的换档窗          3   39.5   92.3%    3.00    1.09    0.004 vb   1.4%   FAIL
df_14 前 66 s           3   39–62   83–99%   —       —        —        21–55% INVALID
```

四个结论：

1. **稳态的批次层已经很好**：相位 p99 = 0.005–0.012 vb（0.04–0.10 ms，即 0.5–1.2% 的
   一个刷新），slip 0.1–0.2/s。两条独立口径互相印证（`M5_hold3 = 97.9%` ↔ slip ≈0.2/s）。
   这一层没有多少可榨的了 —— 别再"优化抖动"。
2. **换档窗是 slip 的唯一大头**：3.00/s，是稳态的 15 倍。所以换档窗必须单列
   （`analyze_windows.py` 已经在剔除），并且它正好对应 A6（tick 相位自累加）与 A2（裁决时机）。
3. **`sync_qpc_ms` 会冻结**：`df_14` 的 120 s 里有约 66 s 的 `sync_qpc_ms` 长期不动
   （最长一段 4.9 s，期间 `t_ms` 正常前进）。这直接说明**显示侧计数器在本配置下
   不可信**，必须先用 §4.5 的门过滤，否则冻结段会被读成"两批挤一个刷新"（假超供）。
4. `lead`（Present → sync）稳定在 −1.27…−1.40 ms，p50 与 p99 只差 0.4 ms
   —— 提交相位是稳的，问题不在这一层。

## 4.5 数据有效性门（**先判这个，再判平滑**）

冻结/漂移的样本必须算 `stale` 而不是算进分类，否则指标会给出完全相反的结论。
三道门（`df_smooth.py` 已实现）：

```text
1) 相邻两批 sync_qpc_ms 完全相同（dt == 0）        → 冻结
2) |lead| = |sync_qpc_ms − t_ms| > 5 ms            → 这一行不是"刚上屏那张"的统计
                                                  （正常值 −1.3 ms 附近）
3) stale 占比 > 5%                                 → 判定 INVALID（不判平滑度）
```

判定的四态：`PASS / WARN / FAIL` 与 **`INVALID`**（数据不可用）。退出码：
`0` PASS/WARN、`1` 有 FAIL、`3` 有 INVALID、`2` 没有可用数据。

`windows.jsonl` 侧的同源信号：**`M1_batches == 0` 的窗口就是无效窗**
（`g_dm_cad.Add()` 没被调用 = 没有可信的输出间距），`analyze_windows.py` 应当把它
从稳态统计里剔除。

## 5. 怎么用（第六轮及以后）

```bash
# 一次跑完（可给目录、通配符、多个文件）
python3 dynamic_frame/scripts/df_smooth.py "<logs_dir>" 
python3 dynamic_frame/scripts/df_smooth.py "<collect_dir>" --json > smooth.json
```

- `--metrics-frames` 默认关，**只在一组里开**（120 s 约 3.7k 行，几十 MB 以内）；
  `df_scripts` 的静态检查限制 ≤240 s 就是这个原因。
- 退出码：0 = 全部 PASS/WARN，1 = 有 FAIL，2 = 没有可用数据（没有 vblank 计数器）。
  可以直接串到收数据的脚本里。
- 与 `analyze_windows.py` 的分工：后者看**窗口级**（hold 分布、q、per-k 拟合），
  本工具看**批次级**（每批落没落对位置）。两者矛盾时以本工具为准 —— 它用的是硬件计数。

## 6. 与控制器缺陷的关系

- **A1（裁决量错了对象）**：本工具的 `slip/s` + `phase_p99` 就是裁决应当读的量。
  落地时不需要新采集点，`frames.jsonl` 里已有；控制器内若要实时用，只需把
  `Δref` 与 `k·m` 的比较结果（一个计数器）放进 `windows.jsonl`。
- **D7（没有 C < R 的合法点）**：本条实测给了它一个硬理由 —— 超供不是"浪费"，
  是**每秒几十批不上屏**，而这是平滑度第一杀手。
- **D5（frameRenderTime 开环）**：本工具测不到批内（§3），恰好标出 D5 盲区的位置；
  要闭合只能用 PresentMon 或自己插值。
- **A1（裁决量错了对象）**：裁决要读的量就是本工具的 `slip/s` + `phase_p99`，
  数据已在 `frames.jsonl` 里，不需要新采集点。

## 7. 建议加进 `windows.jsonl` 的三个字段（可选，需重建）

| 字段 | 定义 | 为什么 |
|---|---|---|
| `M11_slip_per_s` | 本窗口 (n−perfect)/秒 | 与 `k`/`f_cap` 直接相关，能定位"哪个决策时段开始顿" |
| `M11_same_vblank` | 本窗口 Δref=0 的次数 | **超供的直接证据**（现在完全看不到） |
| `M11_phase_p99_vb` | 本窗口相位偏差 p99 | 抖动 vs 偏移的区分 |

不加也能用（离线跑本工具即可）；加了之后 `df_smooth` 与 OSD 可以直接读现成值。
