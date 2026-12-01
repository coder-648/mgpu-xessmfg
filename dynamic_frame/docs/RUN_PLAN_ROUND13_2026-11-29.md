# 第十三轮：在**动态场景**里成对量切档代价（2 组 + 1 组可选，约 12 分钟）

> 起因：用户问"为什么不直接采动态场景"。答案：**应该采动态场景**——它是验证对象。
> 但单跑一遍动态场景量不出切档代价，因为那里每次 k 变化都伴随速率变化（R12 的 V6/V7
> 就是这样，`replay_gate.py` 因此判 G2a 不可评估）。
> 解法不是"改成恒定速率"，而是**同一动态场景跑两遍、做差**。

## 1. 设计：差分（difference-in-differences）

| 组 | 脚本 | 场景 | 唯一差异 | 得到什么 |
|---|---|---|---|---|
| **A** | `df_65_dyn_normal.bat` | 0–60 开车 / 60–120 战斗 / 120–180 开车，限帧 50 | 无（正常策略） | 真实速率剖面（给 `timeline.py --trace`）+ 基线 alt/hold |
| **B** | `df_66_dyn_kcycle.bat` | 同上，同一存档同一路线 | `--df-force-k-cycle 3,4,4000` | 同一场景里的 ~22 次切档 |
| （可选） | `df_64_switch_cost.bat` | 50 固定、不走动 | 同上开关 | 无场景噪声的"纯净仪器"基线 |

代价的算法（`df_switch.py --pair A B`）：

```text
cost(t) = alt_B(t) − mean( alt_A | 与 t 同 k、同 I_game 分桶 )
只统计 B 里切档 ±2 s 的窗口；其余窗口的差是走位差异，不算进切档。
```

> 按 `(k, I_game 桶)` 对齐而不是按秒对齐：真实场景两次走位不可能逐秒相同，
> 但"同样的 k + 同样的输入速率"下 A 的 alt 就是 B 的期望。

## 2. 为什么还要保留 df_64（可选）

`df_64` 的价值只有一个：**零混杂地识别三个模型参数**（`call_us` / `degrade` / `phase`）。
但如果切档代价本身依赖动态状态（`pending`、在飞的帧数、相位），那它就不是常数，
`df_64` 拟合出来的值会偏。所以：

- **主路径**：先跑 A/B 对（本节 §1），用差分拿到"在动态场景里的切档代价"；
- **辅助**：`df_64` 用来验证"代价是不是常数"。若 A/B 的 p50 与 `df_64` 差很多，
  说明代价与 `pending` 相关 —— 那就把 `pending` 作为特征拟合，而不是用常数。

## 3. 判据

| # | 看什么 | 位置 | PASS |
|---|---|---|---|
| 1 | A/B 的速率剖面是否可比 | 两边 `I_game_ms` 的目标秒级均值 | 同段的差 ≤5%（否则走位不同，重跑） |
| 2 | 切档次数 | B 的 `events.jsonl` | ≥15 次（3 分钟、4 s 周期） |
| 3 | **切档代价** | `df_switch.py --pair` 的 `cost_p50` | 有明确正值（>0），p90 ≤ 8 alt/窗 |
| 4 | 调用成本 | `K_interp_call_us` 的 p50/max | 记录；若 >5 ms，T1 必须围着它设计 |
| 5 | 恢复批数 | `df_switch.py` 的 `first_clean`（B） | 记录；T1 的目标是把它压到 1 |
| 6 | 场景没有被改坏 | A 的 `hold3`、`alt` 与 R12 V3 同级 | hold3 ≥95%、alt ≤1.5/窗 |

## 4. 跑法

```bat
df_65_dyn_normal.bat      rem 3 分钟；**别切窗口**，走完三段再手动退出
df_66_dyn_kcycle.bat      rem 3 分钟；同一存档、同一路线、同一时序
```

**两次必须同一路线、同一节奏**（A 和 B 之间只差那个 dev 开关）。中间不要改画质、
不要改限帧（保持 50）、不要开菜单。

## 5. 分析

```bash
C="<collect>"
A="$C/metrics/<65 的 stamp>"; B="$C/metrics/<66 的 stamp>"

python3 dynamic_frame/scripts/df_switch.py "$A"          # 基线：hold/alt/调用成本
python3 dynamic_frame/scripts/df_switch.py "$B"          # B 的 22 次切档
python3 dynamic_frame/scripts/df_switch.py --pair "$A" "$B"   # ← 切档代价（差分）
python3 tests/df_sandbox/replay_gate.py "$A"             # G1/G2 的模型闸门（用动态场景）
```

## 6. 结果怎么用

| 结果 | 含义 | 下一步 |
|---|---|---|
| `cost_p50` 明显 >0、`first_clean` ≥2 | 切档确实可见，且模型可以按常数拟合 | 把 `call_us/degrade/phase` 填进 `timeline.py`，扫 T1 参数 |
| `cost_p50` 与 `pending` 强相关 | 代价不是常数 | 用 A/B 的窗口做 `(pending → alt)` 回归，再建模型 |
| `cost_p50` ≈0 | 切档其实不贵（此前的"2–4 窗"是场景变化） | 直接把优先级从 T1 降到"每帧决策"，先做 S1 |

最后一条尤其重要：**R12 里看到的"切档 ±2 s alt 抬 1.7–2.3×"可能有一部分就是场景本身**
（V6 的切档全部发生在 30↔60 台阶上）。A/B 差分能第一次把这一项分干净。
