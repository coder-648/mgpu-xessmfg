# ALGO REVIEW R64（2026-12-01）—— dynamic_frame 当前算法的问题与优化

> 版本：**0.1.67**（源码；0.1.66 已部署的数据是本文基线）
> 数据：df_88/df_89（0.1.66，各 120 s）+ 0.1.64 旧 df_88
> 结论：**稳态已经达标**（117 distinct / 0 hold / 0 rep / k=3 / gpu 89%）。
> 剩余问题集中在**探针调度、f_cap 时效、k-pin 迟滞、idle 与延迟**，不是“画不出来”。

---

## 1. 基线数据（稳态，剔除预热窗）

| 指标 | 89（默认值） | 88（显式） | 0.1.64 旧 88 |
|---|---|---|---|
| `K_distinct_hz` | **117** | 117 | 117 |
| `K_hold_frames` / `K_rep_exact_pct` | **0 / 0** | 0 / 0 | 0 / 0 |
| `I_game_ms` | 25.66（39.0 fps） | 25.89（38.6） | 25.44（39.3） |
| `K_game_gpu_pct` | 89.1% | 89.1% | 88.4% |
| `K_k_credit` / `k_switches` | 3 / 0 | 3 / 0 | 3 / 0 |
| `K_f_cap_hz` 中位（min–max） | **39.06（37.28–46.15）** | 39.10（36.84–42.57） | — |
| `K_probe_free_hz` 中位 | **39.08** | 40.01 | — |
| `K_f_cap_src` | 1（probe；少数 3=gpu_p95） | 1 | — |
| 探针窗口数 / 120 s | **14**（≈8.5 s 一次） | 14 | 14 |
| `Present credit timeout` / 120 s | **50** | 50 | 50 |
| `pair miss` / 120 s | 15 | 19 | 15 |

两个重要修正（相对 HANDOFF 的旧口径）：

1. **本场景的探针没有 43–46 的系统偏差**：`K_probe_free_hz` 中位 39–40，`K_f_cap_hz`
   中位 39.1；43–46 是别的场景/旧轮次。探针噪声是 ±8%，不是恒定高估。
2. 探针窗口占空比 = 14 × 350 ms / 120 s ≈ **4.1%**；每次放开 credit 对应一组
   `Present credit timeout`（50 条 ≈ 14 × 3–4）。**这是当前唯一的周期性扰动源。**

---

## 2. 当前算法的分层（0.1.66 生效路径）

```text
capture/WGC -> pair -> ready queue(Q=1) -> presenter(VRR slot=0)
                                           |-- 空批: skip Present, Sleep(1/8ms)
                                           |-- 有批: run_frame(k 张) -> Present(1,0)
credit:   producer 侧 target_out = C*headroom/k, pending 目标 = queue
k:        k-pin = round(C/f_cap)            （AIMD/legacy/band/quality/judge 停用）
f_cap:    probe(350ms 放开 credit) -> 平滑 -> TTL -> 状态机 S0–S3
recovery: underfill(2 拍 out<0.90C + game_short) -> f_avail = f_est -> f_cap
```

稳态正确性由 88/89 证明；下面的问题都是**扰动/鲁棒性/效率**。

---

## 3. 发现的问题

### P0-1 探针自适应退避**实际没有生效**

代码要求“连续两次 probe 差 ≤3%”才把间隔翻倍（上限 60 s）。但自由速率本身在
37–43（±8%），3% 几乎不可能连续成立 → 120 s 里仍是 **14 次探针、4.1% 占空比**，
每次放开 credit 都产生一组 producer credit timeout / pending 尖峰。
（证据：89 日志 14 条 `df probe: releasing`，period 全为 8000。）

### P0-2 f_cap 的 TTL 用了**基准周期**，不是实际间隔

`probe_ttl_ms = g_df_probe_period_ms + 15 s`。一旦退避到 20–60 s，f_cap 会在两次
探针之间过期 → 决策退回被 credit 塑形的中位数（src=2），而 k-pin 正依赖 f_cap。
这是“退避一旦生效就会引入新 bug”的隐患。

### P1-1 k-pin 没有迟滞、也不受 dwell 约束

`k = round(C/f_cap)` 每拍重算。3/4 的边界在 f_cap ≈ 34.3（want=3.5），2/3 在 48。
探针噪声 ±8% 在边界附近会让 k 在 3↔4 之间翻。88/89 的 want≈3.07 很稳（0 次切换），
但重景/轻景切换或探针落在边界时会出现无意义换档。

### P1-2 探针没有 idle 门

菜单/加载/存档时发布可能已经停了，此时放开 credit 测到的不是“游戏自由速率”。
f_cap 被污染后会把回到游戏的 k 带偏。

### P1-3 underfill 是 k-pin 唯一的“变重/变轻”恢复通道，但它依赖 f_est

重景：2 拍 out<0.90C + game_short → f_avail=f_est → k 升高（工作正常）。
轻景：k=4 把 credit 钉在 30.6，f_est 也变 30.6 → 没有欠供信号；只能等探针。
如果探针间隔被拉长，恢复 x3 的时间会变长。**这是 H1 退避上限必须保守（20 s）的原因。**

### P1-4 VRR 的 `Present(1,0)` 与 1 ms skip 轮询

- Present 同步 1 会在到达后最多等一个 vblank（8.3 ms）；`K_pending=2` 说明队列里
  还有一拍。延迟还有优化空间（帧延迟 1 + 0/tearing 的实验），但不能动默认值。
- skip-present 每秒 310–330 次，每次 `PeekMessage + prefetch + poll + Sleep(1)`。
  CPU 可忽略，但 4K 高刷下的功耗/唤醒次数可以事件化。

### P2-1 指标缺口

`K_f_cap_age` 只有秒级（`K_probe_age_s`）、没有探针窗口数/间隔/迟滞次数，
无法判断“这次换档是不是探针噪声”。（0.1.67 已补。）

### P2-2 控制器层级仍然很重

k-pin 模式下 AIMD/legacy/band/quality/judge/trial 都不改 k，但仍在跑状态机、
DXGI 统计与事件；功能正确，维护成本高。后续可做“k-pin 精简路径”，但要先确认
underfill/f_avail 不依赖它们。

### P2-3 x4@25–30 的物理天花板 / 探针 350 ms 的突发性

4x 上限 100 fps；探针 350 ms 的突发能力与持续能力不同（旧文档已记录）。
这两条都属于“不要再调”的物理事实，保持文档化。

---

## 4. 0.1.67 的改动（本轮）

| # | 改动 | 目的 | 风险 |
|---|---|---|---|
| 1 | `df_k_pin_pick` + dwell 3 s；**band 默认 0（纯 round）** | 默认不改变 k、不牺牲输出；`--df-k-pin-band=0.15` 是边界 A/B 实验 | 无（默认）；实验时注意 33–34.3 会压输出 |
| 2 | 探针退避改为**边界感知**：want 离整数边界 <0.20 → 8 s；否则 8→16→20 s | 稳态把 14 次探针降到 ~6 次，减少 4% 的 credit 扰动 | 低；重景由 underfill 兜底 |
| 3 | `probe_ttl_ms` 跟**实际** `probe_interval_ms` +15 s | 退避后 f_cap 不过期 | 低 |
| 4 | `probe_allowed && (g_df_pace_idle == 0)` | 菜单/加载不采 f_cap | 低 |
| 5 | 新指标 `K_probe_starts`（窗增量）、`K_probe_interval_ms`、`K_k_pin_holds`、`K_k_pin_band`、`K_f_cap_age_ms` | 直接验证改动 | 无 |
| 6 | `--df-k-pin-band=`（0..0.45） | A/B 迟滞 | 无 |

离线：`tests/df_beat` 新增 12 个迟滞用例 + 源码抽取编译（C++/Python 逐例一致），
全套 1651 项通过（R72 后）（df_beat 89 · df_scripts 1132 · compile 83 · 其余 313）。

---

## 5. 真机验收计划

### 5.1 稳态（df_89，120 s）

期望与 0.1.66 的 89 逐列一致，但：

| 字段 | 0.1.66 | 0.1.67 期望 |
|---|---|---|
| `K_probe_starts`（本窗） | 未上报 | 多数窗 0，合计约 **6**（不是 14） |
| `K_probe_interval_ms` | 未上报 | 8000 → 16000 → 20000 |
| `Present credit timeout` | 50 | 约 **20–25** |
| `K_k_pin_holds` | 未上报 | 稳态 **0**（want 3.07 离边界远） |
| hold/rep/distinct/k/gpu | 0/0/117/3/89% | 不变 |

### 5.2 边界场景（limiter 55 或 35，触发 2/3 或 3/4 边界）

- 默认（band=0）：`K_k_pin_holds=0`，行为应与 0.1.66 的纯 round 一致；
- 实验（`--df-k-pin-band=0.15`）：`K_k_pin_holds>0`、`k_switches` 少于纯 round，但要同时看
  `K_distinct_hz`（33–34.3 区间可能 99 vs 120，这是用输出换稳定）。

### 5.3 重景/恢复

- 用 df_83（8 s 尖峰）或手动静止→重景切换：
  重景 2 拍内 `K_underfill=1`、f_cap 被 f_est 钳制、k 升；
  回到轻景后，最多 20 s 内探针把 k 拉回 3，期间输出仍 ≥117（k=4 时 credit 30.6）。

### 5.4 扰动计数

- 比较 `Present credit timeout`、`K_pending` 尖峰次数、`K_vrr_skips`；
- 预期 timeouts 降 ~50%，distinct/hold 不变。

---

## 6. 剩余 backlog（按优先级）

1. **探针窗口 800 ms / 消费率交叉验证**：把“突发能力”和“持续能力”分开；
   可在 k-pin 下用 `min(probe, f_sustain*1.15)` 做影子指标，先不改决策。
2. **VRR Present 延迟实验**：`SetMaximumFrameLatency(1)` + `Present(0, ALLOW_TEARING)`
   vs `Present(1,0)`；比较 `K_pending`、端到端延迟、tearing 与 VRR 是否仍生效。
3. **skip-present 事件化**：等 producer 发布事件，降低 4K 下的唤醒次数与功耗。
4. **k-pin 精简路径**：确认 underfill/f_avail 不依赖 AIMD 后，把 k-pin 下不跑的
   状态机/裁决移出热路径（可读性 + 维护成本）。
5. **UI/OSD**：显示 `K_probe_interval_ms`、`K_k_pin_holds`，让“探针在干什么”可见。
6. **指标命名统一**：累计 vs 窗增量（本次已按 `K_vrr_skips` 的口径处理）。

---

## 7. 不变量（不变）

1. k 与 beat/pacing 单向依赖；2. `content=k·f_est`；3. VRR `slot=0` + 空批跳过 +
`Present(1,0)`；4. vblank 契约只在 fixed；5. skip-present 只有一处；6. 默认 VRR 只在
`--df-presenter`；7. beat 与 VRR 不混用。
