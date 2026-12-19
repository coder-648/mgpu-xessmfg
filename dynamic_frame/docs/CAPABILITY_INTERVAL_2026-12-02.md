# 渲染卡能力区间（生产端被动测量）—— 0.1.99

> 结论先行：**能力不再"测"，而是"记"。** 生产端在游戏自己的队列上括住每一帧的
> GPU 忙时（对 credit 免疫），每秒发布一个区间 `[lo, hi]`；消费端把区间翻成档位区间，
> 区间内不动、单点时精确跟随。探针从"每 8–20 s 定时放开 credit"降级为"只在区间跨档时
> 消歧"，4% 的周期性扰动随之消失。

## 1. 为什么要换掉"探针测能力"

| 问题 | 事实 |
|---|---|
| 探针是**有成本的观测** | 放开 credit 350 ms，R64 实测 4% 占空比，每次对应 3–4 条 `Present credit timeout` |
| 它测的是**另一个工作点** | 放开后是"自由速率"，我们要预测的是"换档后的速率" |
| 它会**报出物理不可能的值** | 37.28 < 交付 39.0（能力低于交付）—— 这是把 k 推高的假信号 |
| 精度天花板很低 | 350 ms 只有 ~13 个间隔；想 ±2% 需要 2.5 s 窗口（扰动不可接受） |
| 决策容差是 0 | 3/4 边界 f=34.286，探针噪声 ±2.7 fps |

R54 已经证明"零扰动 + 无删失"不可兼得。所以换一个**不被 credit 污染**的量：
GPU 每帧忙时。

## 2. 两条不变量

- **I1 对 credit 免疫**：节流只让 GPU 在**帧间**空转，**帧内工作量不变**。
- **I2 `cap ≥ 交付率`**：`busy ≤ period` ⇒ `hi ≥ lo`。探针能给出 `cap < 交付`，
  忙时口径**结构上不可能**，这消灭了最有害的一类误差（低估 → k 偏高 → 过度节流）。

## 3. 采集（生产端）

```text
每帧：
  ts_b  该帧第一段命令"开始执行"前（由 fakerFG 的 ECL 观察者触发，api v6 frame_begin）
  ts_e  该帧 Present 之后的工作"完成"（既有 df_gts_frame，Present 后一条 EndQuery）
  busy  = ts_e - ts_b            （µs，GPU 时间线；对 credit 免疫）
  period= ts_e - 上一帧 ts_e      （µs，交付间隔；只在 fid 连续时采用）

每秒（窗口 = 最近 64 帧）：
  busy_p50 / busy_p90 / period_p50 / jitter(=per90-per50)
  lo = 1e6 / period_p50          hi = 1e6 / busy_p50
  wait%   = 本窗 credit 等待 >0.5ms 的帧占比
  backlog%= 本窗队列有积压的帧占比
  bind    = GPU(backlog≥50% 或 busy≥0.90·period) / LIMITER(jitter≤300µs) / CPU
```

写入 `DfSync::cap`（独占一条 cache line）：字段全部写完**最后**写 `valid/gen`，
读者按 `gen → 字段 → gen` 一致读取。

### 为什么帧首必须来自 ECL

只有"Present 后的尾尾之差"（旧 `gpu_frame_span_us`）拿到的是**交付间隔**，
包含被我们节流出来的空闲 —— 那正是 `f_est` 的翻版。帧首时间戳必须在游戏的
第一段命令**之前**落，所以需要一次 `ExecuteCommandLists` 观察：

- 只对**Present 那条队列**生效（指针比较）；
- `thread_local` 递归保护（生产端自己的 mini-list 提交直通真实入口）；
- 不改 list / 参数 / 状态，失败只是没有 `hi`（`cap.valid` 不置，退回旧路径）。

## 4. 决策（消费端）

```text
cap ∈ [lo, hi]  ⇒  want = C/cap ∈ [C/hi, C/lo]
                ⇒  k ∈ [round(C/hi), round(C/lo)]
区间内：保持当前 k（迟滞内置，不需要 band）
单点：  精确跟随
```

两条性质决定了它比点估计稳：

1. **未节流时 `lo` 就是能力**（限帧 / CPU 受限 / 游戏自己不变）→ 区间单点 → 精确；
2. **节流时 `lo` 被塑形** → `round(C/lo) = 当前 k` → 区间只能**允许降档**，
   升档必须等一个新的、未塑形的样本。也就是说：**需要动作时测量是精确的，
   测量模糊时不需要动作。**

## 5. 探针的新角色

```text
probe_allowed = 原有条件 ∧ (没有能力区间 ∨ 区间跨档)
               ∧ 我们在节流(wait%>10) ∧ 非 GPU 满载
```

稳态 / 限帧 / GPU 满载 / 未节流都**不再探针**。探针结果必须落在已发布的
`[lo, hi]` 内，否则按污染丢弃（这条自检以前没有）。

## 6. 失败模式

| 失败 | 现象 | 防护 |
|---|---|---|
| 槽被占用 | 丢一个样本 | 8 槽、`fv` 标志、绝不阻塞 |
| 采样缺口 | 相邻 fid 不连续 | 只接受 `fid == last_fid+1` 的 period |
| 多队列 / 异步 compute | busy 只覆盖主队列 | `bind`/`conf` 降低；`p90/p50` 可判 |
| 我们自己的拷贝在渲染卡上 | busy 偏大 → hi 偏低 | 已知偏保守（朝大 k）；`ProfGpu=1` 时可减 |
| 加载/切分辨率 | 巨大 busy/period | 区间过滤 0.2–200 ms；`age>3s` 丢弃 |
| 老 producer / 钩子失败 | 无 `cap.valid` | 自动退回 `round(C/f_cap)` |

## 7. 验证

离线（已全绿）：

```bash
bash tests/df_cap/run.sh      # 161 + 37(gear) + 83(compile)
bash tests/df_beat/run.sh     # 206
bash tests/df_scripts/run.sh  # 1180
```

真机一轮（看新的 windows.jsonl 字段）：

| 字段 | 期望 |
|---|---|
| `K_cap_bind` | 重场景 GPU / 限帧 LIMITER / 轻场景 CPU |
| `K_cap_lo_hz` vs `K_cap_hi_hz` | GPU 满载时相等；节流时 hi > lo |
| `K_cap_wait_pct` | k-pin 稳态 >10（我们在节流）；限帧场景 ≈0 |
| `K_cap_busy_ms` vs `K_cap_period_ms` | busy ≤ period 恒成立（I2） |
| `K_k_switches` | 边界场景应下降（区间迟滞） |
| `Present credit timeout` | 应接近 0（探针不再定时放开） |

## 8. 本轮删除（被证伪的量）

| 删除 | 原因 |
|---|---|
| `--df-pframe` / `df_free_rate_frame_hz()` | `Δt−wait` 把两段不可加的时间相减，R54 实测高估 ~2× |
| `K_probe_bind` | 判据恒 ≈1，是假信号 |
| AIMD `own_diag_hz` | `f/(1−wait)` 是删失量（R44/R45 两次翻车） |

---

## 9. 真机回归（0.1.100）：区间不能单独当电平

`df_96_cap`（120 s，中途切换 DLSS 档位）暴露了一个**设计层面**的错误，不只是实现 bug：

```text
高原生帧率场景：k_switch 间隔精确 3.0 s（=dwell），共 20 次
                k(interp) 与 K_k_credit 永久差 2 档
                输出 61 fps ↔ 245 fps 来回跳（面板 120）
                每次换档 SetNumInterpolatedFrames = 3–27 ms
DLAA（原生 ~40）：k=3 单点，wait 掉到 0–2%，稳定
```

**结论：稳定 ⇔ 我们没在节流；振荡 ⇔ wait=100%。** 原因：

1. `df_k` 写在 pin 之前（actuator 晚一拍）+ dwell 冻结整拍 → 延迟反馈振子；
2. 节流时 `lo` == 我们的目标；单卡上 `busy` 含 XeFG 成本、也随 k 变 →
   **k=2 和 k=4 都是自洽不动点**，区间没有回复力；
3. 探针门控要求 `!exact`，而两个档都 `exact` → 探针一次没开（`K_probe_starts=0`），
   于是没有任何无塑形样本。

修复后的分工（0.1.100）：

| 量 | 角色 |
|---|---|
| `cap_lo`（未节流） | **电平**：credit 不等待 ⇒ 交付率就是能力，单点精确 |
| 探针（节流时，30 s/350 ms） | **电平**：唯一无塑形样本；没有就保持 |
| `cap_hi` / 区间 | **诊断 + 护栏**，不再单独决定 k |
| dwell / 2 拍确认 | 只挡“改 k”，不挡测量与 actuator 同步 |
| `1X / 非 RUN` 窗口 | 不参与决策（菜单 200+ fps 的样本不进回路） |

离线回归：`tests/df_cap/check_gear.py` §D 用 96_cap 录制的 56 个 `(lo,hi,wait)`
回放：旧规则 **12 次**换档，新规则 **1 次**且收敛到 k=2（探针电平 90 Hz）。

---

## 10. 第二轮真机（0.1.101）：决策要真正落地

0.1.100 让 k 不再抖了，但**档位不跟随能力**：质量档位输入能跑 55–60 却停在 40×3；
高原生帧率段整段 30×4。日志：

```text
df cap: k -> 2 (level=73.08 Hz ...)        <- 决策正确
cadence: interp=3 (avg 4.00x)              <- 实际永远 x4
K_k_meas = 1.00 全程；没有任何 SetNumInterpolatedFrames(1)
```

三个结构性原因：

| # | 问题 | 修复 |
|---|---|---|
| 1 | 决策落在切档/菜单的 OFF 窗口里；`fg_set_interp` 在 1X **静默 early-return** | 1X 拒绝留痕（10 s 一次）；非 SUCCESS 即使 quiet 也打印 |
| 2 | FSM 用 `interp_actual+1` 恢复 → 1X 里 interp 没变，恢复回旧档 | 新增 `g_df_k_want`（控制器想要的档位）；FSM RUN 与 presenter 的 `k` 都读它 |
| 3 | 1X 期间 `cur` 仍按 interp 算 → `df_k=4` → **菜单也被 credit 压到 30**，自由速率样本失真 | 1X 里 `cur=1`、`df_k=1`（producer 深度模式，游戏自由跑）；这段自由速率存成 `s_free_hz`，FG 恢复后 10 s 内直接用它选档 |

另外：探针接受门槛 `dpub >= 8` → `>= 6`（350 ms @30 fps 只有 ~10 个发布）。

**策略本身没有收紧**，`level` 的三个来源与预期一致：

| 场景 | level | k = round(120/level) |
|---|---|---|
| 1X/菜单期间自由跑 | `cap_lo`（无塑形，精确） | 记录到 `s_free_hz` |
| FG 恢复后 10 s | `s_free_hz` | 55–60 → **2** |
| RUN 且未节流（wait≤25%） | `cap_lo` | 40 → 3 |
| RUN 且节流 | 探针（30 s）/ 保持 | 47 → 3、73 → 2 |

---

## 11. 第三轮真机（0.1.104）：dwell 依赖的数据是“混合样本”

0.1.103 修了确认逻辑后，DLAA 仍然停在 x2。数据（t=91–117 s 每窗）：

```text
wait = 0、cap_lo = 42–49（自由速率 ≈45，round(120/45)=3）、k/k_credit = 2
K_k_pin_holds 每窗 +1（控制器每拍都在喊要升 3），但没有任何 "k pinned"
```

### 根因：`cap_lo` 是一个**混合** p50

| 事实 | 后果 |
|---|---|
| 窗口是 64 **帧**（30 fps → 2.1 s、40 fps → 1.6 s） | 3 s 的 dwell 有时比“窗口刷新”还短 |
| 发布只有 1/s，消费者允许 `age<3 s` | 换档后最多 3 s 读到旧值 |
| p50 在“一半旧 k、一半新 k”时**跳变** | “已稳定”这个前提不成立，确认会反复被推翻 |

### 修复：按状态分环（0.1.104）

| 环 | 收哪些帧 | 用途 |
|---|---|---|
| `free` | credit **没等**（`wait<0.5ms`） | 与 k 无关、无塑形 → 直接当电平（`free_age<5s`） |
| `throttled` | credit 等过 | 只在**同一 credit k** 内聚合，k 变即清空，并发布 `k_measured/settled_ms` |

消费端电平优先级：`free` → `1X 交付率` → `交付率（窗口 k == 当前档）` → `s_free` → 探针。
日志写明来源（`from free|1x|delivered|s_free|probe`），`HOLD` 行同时打印
`free=…/n@age`、`kmeas`、`settled`，以后“为什么不动”一眼可见。

`df_96` 的探针周期：30 s → **15 s**（自由样本拿不到时的兜底；350 ms/15 s ≈ 2.3% 占空比）。



