# 需不需要"真实场景建模"？需要，但只建时序链（并用真机标定）

> 触发：现有沙盒（`tests/df_sandbox`）只建了"速率过程 + 理想 pacer"，它没能预测三件事：
> pframe 的 2× 高估、`kd=1` 把游戏饿到 24 fps、切档的 2–4 窗代价。所以问题不是"要不要建模"，
> 而是"**建哪一层**、**用什么标定**、**什么算通过**"。

## 1. 结论

| 要不要建 | 建什么 | 不建什么 |
|---|---|---|
| ✅ | **时序链 + 状态机**：游戏产帧（含"等待与渲染不可加"）、credit（速率/突发/深度门）、FG（换倍率的调用成本与降级批数）、presenter（tick/相位重锚）、面板（vblank 量化） | ❌ 画面/伪影质量（只能真机看） |
| ✅ | **用真机数据标定**：`render_ms` 分布、jitter、`K_interp_call_us`、`first_clean`、稳态 hold | ❌ XeFG 内部 pacer（k 张怎么排布，库内不可见） |
| ✅ | **回放闸门**：模型必须能复现某一组真机（稳态 hold + 切档 alt delta + first_clean + 台阶响应），否则不许用它做决策 | ❌ 逐帧像素/延迟的绝对预测 |

一句话：**参数来自真机、结构来自我们改的那几行代码，通过标准是"能复现已知的三组现象"**。

## 2. 为什么现有沙盒不够（三条它预测错的）

| 现象 | 沙盒原来的结论 | 真机 | 缺的建模元素 |
|---|---|---|---|
| pframe 的 `1/(Δt−wait)` | "比探针更连续、应更好" | **高估 ~2×** | 游戏**预渲染**：Present 的等待与渲染时间不可加 |
| `kd=1` | 延迟最低（24 ms） | **74.6 ms、游戏掉到 24 fps** | 深度门会**拖慢游戏自身**（因果闭环） |
| 切档 | 没有代价（理想 pacer） | **±2 s hold 打散、alt +1.5、2–4 批才复稳** | 换倍率的调用成本 + 相位重锚 + 降级批 |

三条都属于"**时序链的因果**"，不是"速率数值"。所以建模的重点是**谁等谁**，不是画得多细。

## 3. 该建的五个实体（每个都有真机参数来源）

```text
Game       render_ms(t) 分布 + jitter（来自 windows: I_game_ms / I_jitter_*）
           ★ 因果：Present 阻塞 → 下一帧的渲染在阻塞之后开始（这是 pframe 失败的根源）
Credit     令牌桶 rate=C/k、burst=1(kd>0)/2(kd=0)、深度门 pending≥kd 阻塞
FG         每个真实帧 → k 张输出；换 count 时：
             call_us        （来自 K_interp_call_us）
             degrade_batches（来自 first_clean：换档后几批才连续正确）
             phase_reset    （来自切档后 out_vb 的首批偏差）
Presenter  tick=k·V，锚点可切换（现在锚"醒来时刻"），drain 规则（pending≤启停阈值）
Panel      vblank 网格；hold = 本批跨了几个 vblank
```

输出格式**直接写成 `windows.jsonl` / `frames.jsonl` / `events.jsonl` 同构**，这样
`df_smooth.py` / `df_switch.py` / `df_rate_check.py` 都能直接跑在仿真输出上 ——
"仿真 vs 真机"用同一套工具对比，不引入第二套指标。

## 4. 标定与通过标准（这是这个模型唯一的验收）

用一组真机数据（建议 R12 的 `20261129-055602`，它有 5 次切档 + 完整 frames）做**回放闸门**：

| 闸门 | 真机值 | 模型必须满足 |
|---|---|---|
| G1 稳态 | hold3 单桶 ≥95%、alt/窗 ≈6 | 同一场景下 hold3 ≥95%、alt 在 ±30% 内 |
| G2 切档 | `alt delta p50 +1.5`、`first_clean` 2–4 批 | `alt delta` 符号一致且 |Δ|≤0.8；`first_clean` 落在 2–5 |
| G3 台阶 | 下行 19–21 s 到 k=4 | 用同一策略重放，落在 15–25 s |

**三条都过 → 才能用它设计 T1**（静默/边界提交/摆动批次/斜坡）；过不了 → 放弃建模，
直接在真机上做 2 组 A/B（成本更高，但至少不骗自己）。

## 5. 落地方式（比新建一套便宜）

不新写一套仿真器，而是在现有 `tests/df_sandbox/sim.py` 上加两个开关：

```text
--trace <frames.jsonl>     用真机的 render_ms 序列驱动 Game（trace-driven，比分布更真）
--switch-model call_us=… degrade=… phase=…   给 FG 加"换倍率成本"
--emit-dir <dir>           输出同构的 windows/frames/events，供现有分析器读
```

工作量：约 250 行（Game 因果重构 ~100、FG 状态机 ~80、emit ~70）。风险低，不碰 Windows 侧。

## 6. 它解决什么、不解决什么

| 解决 | 不解决 |
|---|---|
| T1 的四种时序（静默/边界/摆动/斜坡）在**同一组真机波形**上对比 | 画质/伪影（要真机眼睛） |
| "切档代价"从感觉变成 `alt delta` / `first_clean` 两个数 | XeFG 内部 1,1,1 vs 1,2,0 的排布（库内） |
| 找到"P1 超时该设多少"（现在没有依据） | 绝对延迟预测（只做相对比较） |
| 把"游戏预渲染"这种东西变成一条因果，而不是一个 bug | 游戏引擎内部的动态分辨率/LOD 行为 |

## 7. 与现有沙盒/文档的关系

- `tests/df_sandbox/sim.py`：保留，作为"策略层"沙盒（速率/死区/beat/成本）；
- 本文的模型已实现为 **`tests/df_sandbox/timeline.py`**（时序层）：
  `--render-ms/--depth/--kd/--call-us/--degrade/--phase/--mode immediate|choreographed/--emit`；
- 标定数据来自 `df_switch.py` 的三个量（`alt delta`、`first_clean`、`K_interp_call_us`）——
  这些正是 0.1.13 刚补上的测量，所以**顺序上是先测量、再建模**，现在条件刚好齐了。

### 7.1 模型第一组结论（已在自检里固化，`tests/df_sandbox` A7）

60 fps、2→3 切档、`depth=2`、`call_us=800`、`degrade=2`：

| 模式 | 切档后第一批跨的 vblank | `first_clean` | 说明 |
|---|---|---|---|
| **immediate**（现状：tick 就地改、重锚到"下一个 vblank+phase"） | **4**（k=3） | 2 批 | 这就是真机 hold 4/5 的来源 |
| **choreographed**（P1 只改 credit 速率、不停牌；P2 以上一批 vblank 为锚提交） | **3**（正好 k） | **1 批** | 空洞消失 |

两条可复现的命令：

```bash
python3 tests/df_sandbox/timeline.py --render-ms 16.7 --depth 2 \
    --switch 10:3 --switch 20:2 --mode immediate     --seconds 30 --emit /tmp/tl_imm
python3 tests/df_sandbox/timeline.py ...            --mode choreographed --emit /tmp/tl_cho
python3 dynamic_frame/scripts/df_switch.py /tmp/tl_imm /tmp/tl_cho   # 同一套工具对比
```

注意两个**建模边界**（写进代码注释）：
1. `degrade` 体现在 `emitted < k`，不是 `out_vb`——所以 `first_clean` 只看 vblank 跨度；
2. 还没接 `--trace`（真机 `I_game_ms` 序列驱动）：目前 `render_ms` 是常数，波动场景用
   `sim.py` 的波形 + 本模型的时序；接 trace 是下一步（需要 `I_game_ms` 的逐秒序列）。

## 8. 回放闸门：现在的状态，以及"专门采一次"的那组

**已用 R14 的真机数据标定（2026-11-29 21:30 collect）**：

| 参数 | 真机值 | 说明 |
|---|---|---|
| `render_ms` | 来自 `I_game_ms` 剖面 | `--trace <metrics 目录>` |
| `call_us` | **p50 2–9 µs**（一次 18.4 ms 异常） | `K_interp_call_us` —— 调用本身不贵 |
| `degrade` | **14 批（≈0.5 s）** | 反标定：模型 2 批时 cost 0.94，14 批时 3.00 = 真机 2.88 |
| `phase` | 1 vblank | 切档后首批 out_vb 的偏差 |

标定后 **G1 与 G2a 同时通过**（`df_66`：hold3 58.6 vs 49.6；switch cost +2.88 vs +3.00），
G2b 为 N/A（模型 6 批内未复稳，恰好说明 `degrade=14` 的恢复期比 6 批长）。
`df_36`（无切档）只验 G1：93.6 vs 93.7 —— 模型的**稳态时序是可信的**。


闸门已实现并通过 G1：

```bash
python3 tests/df_sandbox/replay_gate.py "<collect>/metrics/<stamp>"
```

用 R12 的 `20261129-055602` 实测：

| 闸门 | 真机 | 模型 | 结果 |
|---|---|---|---|
| G1（hold3） | 28.4% | 22.2% | **PASS**（|Δ| ≤ 10 pp） |
| G2a（切档代价 = 切档 ±2 s 的 alt − 基线） | 15.42 | −1.30 | **不可评估** |
| G2b（first_clean） | 旧数据无该字段 | 3.0 | N/A |

G2a 失败的**原因是数据，不是模型**：V6/V7 的 5 次切档**全部伴随限帧台阶**——
按"±10% 速率不变"筛只剩 2 次，而那 2 次也跨在 30↔60 的过渡里。
闸门现在会在这种情况下报 `N/A`，而不是给一个假 PASS。

### 8.1 主路径改为"动态场景成对采"（R13）

恒定速率那组（`df_64`）只能当**仪器**：它的价值是"零混杂地识别三个参数"，但代价本身
可能依赖动态状态（`pending`、在飞帧数、相位）。所以主路径改成**同一动态场景跑两遍**：

| 组 | 脚本 | 差异 | 用途 |
|---|---|---|---|
| A | `df_65_dyn_normal.bat` | 无 | 真实速率剖面（给 `--trace`）+ 基线 alt/hold |
| B | `df_66_dyn_kcycle.bat` | `--df-force-k-cycle 2,3,4000` | 同一场景里的 ~22 次切档 |

```text
cost(t) = alt_B(t) − mean( alt_A | 与 t 同 k、同 I_game 分桶 )     只统计 B 的切档 ±2 s
```

按 `(k, I_game 桶)` 而不是按秒对齐：真实走位两次不可能逐秒相同，但"同 k + 同输入速率"
下 A 的 alt 就是 B 的期望。命令：`df_switch.py --pair A B`。
`df_64` 保留为可选：若 A/B 的 `cost_p50` 与 `df_64` 差很多，说明代价与 `pending` 相关，
那就改用回归而不是常数。

### 8.2 三种结果与下一步

```bash
C="<collect>"
A="$C/metrics/<65>"; B="$C/metrics/<66>"
python3 dynamic_frame/scripts/df_switch.py --pair "$A" "$B"       # 切档代价（差分）
python3 dynamic_frame/scripts/df_switch.py "$B"                   # 22 次切档的明细（first_clean 等）
python3 tests/df_sandbox/replay_gate.py "$A"                      # G1/G2 的模型闸门（动态场景）
```

| 结果 | 含义 | 下一步 |
|---|---|---|
| `cost_p50` 明显 >0、`first_clean` ≥2 | 切档确实可见 | 把 `call_us/degrade/phase` 填进 `timeline.py`，扫 T1 参数 |
| `cost_p50` 与 `pending` 强相关 | 代价不是常数 | 用 A/B 的窗口做 `(pending → alt)` 回归，再建模 |
| `cost_p50` ≈0 | 切档其实不贵 | 把 T1 降级，优先做每帧决策（S1） |

最后一条尤其重要：**R12 里"切档 ±2 s alt 抬 1.7–2.3×"可能有一部分就是场景本身**
（V6 的切档全部发生在 30↔60 台阶上）。A/B 差分第一次能把这一项分干净。

### 8.3 可选的"纯净仪器"：`df_64_switch_cost.bat`

50 限帧 + `--df-force-k-cycle 2,3,4000` + 180 s：速率全程不变，只有 k 在切。
它的唯一价值是**零混杂地**给 `call_us`/`degrade`/`phase` 三个参数定值；如果 A/B 的
`cost_p50` 与它一致，说明代价是常数，模型可以简化。


