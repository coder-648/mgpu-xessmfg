# 第十一轮：估计器与逐帧自由速率的验收（9 组，约 25 分钟）

> 环境：`E:\SteamLibrary\steamapps\common\Cyberpunk 2077\bin\x64\df_test\`
> 二进制：**0.1.11** consumer `18d715f6…` + producer `a7896dde…`（两个都要是这一版，
> 逐帧重建依赖 producer 的共享环）
> 本轮**只验估计器**：算法（死区、裁决、dwell、深度、预算）一行没改。

## 0. 为什么单独一轮

0.1.11 换了三个估计器，都不改采样率，只改**分辨率**：

| 量 | 0.1.9 | 0.1.11 | 误差 |
|---|---|---|---|
| 探针自由速率 | 350 ms 内数整数个发布 | `dpub / (t_last − t_first)`（QPC µs） | 2.86 Hz（5%）→ **0.3%** |
| 输入速率 | 16 点中位数（1 ms 量化） | `(n−1) / span`（16 帧的时间戳） | ±2.7% → **±0.34%** |
| 自由速率（新） | 无 | 每帧 `1/(Δt_pub − wait)`，`src=4` | 40–90 Hz 连续 |

判据的细度没变（2↔3 的死区仍是 0.60 Hz）。**上一轮的问题就是判据比传感器细 4.8 倍**，
所以这一轮每一项都是"A/B 只差估计器"。

## 1. 矩阵（9 项，每项一个独立脚本）

| # | 脚本 | 限帧 | 时长 | 意图 |
|---|---|---|---|---|
| **E1** | `df_56_est55.bat` | **55** | 180 s | 新口径。55 fps 是旧估计器的死穴（19/20 个发布 = 54.29/57.14） |
| **E2** | `df_57_est55_legacy.bat` | **55** | 180 s | 同位置、同限帧，完整旧口径（`--df-rate-est median --df-no-pframe`） |
| **E3** | `df_36_depth2.bat` | 50 | 120 s | 交付配置回归（新口径） |
| **E4** | `df_55_median_est.bat` | 50 | 120 s | 交付配置的旧口径 |
| **E5** | `df_38_judge.bat` | 60→30→60 | 200 s | 台阶（新口径） |
| **E6** | `df_58_step_legacy.bat` | 60→30→60 | 200 s | 台阶（旧口径），时序与 E5 完全相同 |
| **E7** | `df_60_pframe_nokd.bat` | 50 | 120 s | **深度 0**：pframe 必须被门控关掉（恒 0） |
| **E8** | `df_43_f2_capped_wave.bat` | 50 | 180 s | 开车路线（新口径） |
| **E9** | `df_59_wave_legacy.bat` | 50 | 180 s | 同一路线（旧口径） |

> E1/E2、E3/E4、E5/E6、E8/E9 都是**只差估计器**的成对组。组内不要动站位、不要动画质。

## 2. 判据总表

`src` = `K_f_cap_src`：0 none / 1 probe / 2 median / 3 gpu_p95 / **4 pframe**。

| # | 主判据（在哪看） | PASS | 失败长什么样 |
|---|---|---|---|
| E1 | `K_f_cap_src` 直方图 + `K_f_free_frame_hz` + `K_probe_free_hz` | src=4 占多数；`f_free_frame` 55±1；探针相邻差 <1 Hz；`K_k_switches` 0–2 | 探针仍出现 54.29/57.14 → 端点差分没生效；`f_free_frame`=0 或偏离 >10% → pframe 门控/公式问题 |
| E2 | 同上（旧口径） | src 只有 1/2；`f_free_frame`=0；探针有 2.86 Hz 台阶 | 若 E2 也出现 src=4，说明 `--df-no-pframe` 没生效 |
| E3 | 与 E4 对比 | `K_k_switches` ≤ E4；`hold3` 不降；`M8_alt` 不升 | 明显变差 → 逐帧估计在 50 档反而不稳（见 §5 分支 B） |
| E4 | — | 作为 E3 的对照 | — |
| E5 | 改限帧后到 k 到位的秒数（`events.jsonl` 的 `k_switch` 时间）+ `hold2` 份额 | 比 E6 更快到位；`K_k_switches` 不高于 E6 | 比 E6 慢 → pframe 在台阶上给出反向结论（检查 `df rate: frame-wise … distrusting` 是否出现） |
| E6 | 同上 | 作为 E5 的对照 | — |
| E7 | `K_f_free_frame_hz` / `K_f_cap_src` | **恒 0**、src 绝不出现 4 | 非零 = 门控写错，属于**失败**（kd=0 的部署会用假速率） |
| E8 | `df_wave.py`（switches/slip）+ `src` | src=4 多数；switches ≤0.2/s；slip 与 E9 同量级或更低 | 见 §5 分支 B |
| E9 | 同上 | 作为 E8 的对照 | — |

每组都要看的三条公共项（不对就是数据无效，不是算法问题）：

```text
日志有 "df rate est: input=…, probe=endpoint …, pframe=…"
日志有 "applied maxInterpolatedFrames (capacity) = 3 -> up to 4x"
bp_timeout 全程 0；k_revert 0；judge did-not-earn 0
```

## 3. 无效数据判据

```text
x  producer 不是 a7896dde…  -> 逐帧重建永远拿不到数据（caps=0），E1/E3/E5/E8 退化成旧口径
x  日志没有 "pframe=on (depth-gated)" 而 E1 却期望 src=4
x  E7 里 K_f_free_frame_hz 非 0                -> 门控错（这是 bug，不是数据问题）
x  探针周期不是 8000 ms（日志 "calibration every 8000 ms" 缺失）
x  I_dup_ratio > 0.5 / 日志 "colour capture is duplicating"
```

## 4. 运行顺序与时长

| 段 | 组 | 场地 | 分钟 |
|---|---|---|---|
| 1 | E1 → E2（55 固定，同一位置） | A | 6 |
| 2 | E3 → E4（50 固定，同一位置） | A | 4 |
| 3 | E5 → E6（60→30→60，记得 60 s / 130 s 改限帧） | A | 7 |
| 4 | E7（深度 0） | A | 2 |
| 5 | E8 → E9（开车路线，同一走法） | B | 6 |

加暂停与换场地 ≈ **27 分钟**。全部都在 90 fps 以下，**不受"游戏最高 90"的影响**。

## 5. 三种结果怎么读（先写在这里，省得现场猜）

| 分支 | 现象 | 含义 | 下一步 |
|---|---|---|---|
| **A. 全绿** | E1 src=4、探针无台阶；E3≈E4 或更好；E5 快于 E6；E7 恒 0 | 估计器改动是纯收益 | 可以改默认值（probe 8 s / queue 1 / depth 2），并做第 4 步 CUSUM |
| **B. E3/E8 变差** | 换档次数或 slip 高于旧口径 | pframe 在某些场景**过冲**（wait 与游戏帧时间不成线性） | 只保留 `--df-rate-est span` 与探针端点差分，**关掉 pframe**（`g_df_pframe=false` 默认）；把 pframe 降级为"变化提示"而不是 `f_cap` |
| **C. E1 探针仍有台阶** | `K_probe_free_hz` 出现 54.29/57.14 | 端点差分没生效（`pub_qpc` 为 0、或 span 落在 50 ms..dt+60 ms 之外） | 查日志有没有 `df rate: frame-wise … distrusting`；必要时把 span 的下限从 50 ms 放宽 |

## 6. 一键套件

```bat
df_62_suite_r11.bat                  rem 9 组，约 25 分钟
set DF_SKIP_WAVE=1 ^& df_62_suite_r11.bat   rem 跳过 E8/E9（约 19 分钟）
set DF_DRYRUN=1 ^& df_62_suite_r11.bat      rem 只打印计划
```

## 7. 分析命令（在仓库里跑）

```bash
C="<collect 目录>"

# 成对比较：探针/换档/slip 一次出两行（E1 vs E2、E3 vs E4、E8 vs E9）
python3 dynamic_frame/scripts/df_wave.py "$C"

# 按 src 分组：src=4（pframe）占多少；这是"逐帧估计有没有接管"的唯一直接证据
python3 - "$C" <<'PY'
import json, glob, sys, collections
for f in sorted(glob.glob(sys.argv[1] + '/metrics/*/windows.jsonl')):
    rows = [json.loads(l) for l in open(f, errors='ignore') if l.strip()]
    if not rows: continue
    src = collections.Counter(int(r.get('K_f_cap_src') or 0) for r in rows)
    ff  = [r.get('K_f_free_frame_hz') or 0 for r in rows]
    pf  = [r.get('K_probe_free_hz') or 0 for r in rows]
    print('%-28s src=%s  f_frame p50=%.1f  probe p50=%.1f' % (
        f.split('/')[-2], dict(sorted(src.items())),
        sorted(ff)[len(ff)//2], sorted(pf)[len(pf)//2]))
PY

# 探针的量化台阶（E1 应 <1 Hz，E2 应 ~2.86 Hz）
grep -a "df probe: window closed" <log> | sed 's/.*free=//' | cut -d' ' -f1 | head -20

# 台阶响应：k 变化发生的时刻（E5 vs E6 比第 1/2 次换档的秒数）
python3 -c "import json,sys;e=[json.loads(l) for l in open(sys.argv[1]) if l.strip()];print([(round(x['t_ms']/1000,1),x.get('v')) for x in e if x.get('kind')=='k_switch'])" \
    "$C/metrics/<stamp>/events.jsonl"

# 帧级平滑（按 k 分段）
python3 dynamic_frame/scripts/df_smooth.py "$C"
```

## 8. 收盘要回的四张表

```text
(a) E1/E2：K_f_cap_src 直方图、K_probe_free_hz 的相邻差、K_f_free_frame_hz 的 p50
(b) E3/E4 + E8/E9：df_wave.py 的 switches/s 与 slip/s（成对）
(c) E5/E6：每次 k_switch 的时刻（相对改限帧的秒数）、K_k_switches、hold2 份额
(d) E7：K_f_free_frame_hz 的最大值（必须是 0）
```

## 9. 通过之后

1. 把 **probe 8 s / queue 1 / depth 2** 改成出厂默认（一处代码改动），用 E3/E4 的结论做回归。
2. 第 4 步 CUSUM：现在逐帧序列已经有了（`K_f_free_frame_hz`），变化检测可以只在
   "pframe 被判不可信"的窗口里启用，代价最小。
3. 画质维度（012 的清零）仍然独立待修，见 `ROUND10_RESULTS` §3.1。
