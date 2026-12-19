# 40 · v4 测试计划（统一口径）

> 2026-12-10。承接 37（v4 决策）、38（交接）、39（v4 落地）。
> 本文是 v4 的**唯一**测试与验收口径：三层测试（L0 纯核 / L1 离线分析 / L2 真机）、
> 单一变量阶梯、判据总表、失败决策树、回归门槛。
> 每一步都能独立判定"过/不过"，不需要等全部做完。

---

## 0. 三层测试（为什么要这么分）

| 层 | 在哪 | 时延 | 覆盖什么 | 什么时候跑 |
|---|---|---|---|---|
| **L0 纯核单测** | Linux / CI（`ctest`） | 0.3s | 所有与平台无关的**决策逻辑**：相位/漂移/滑格、k 滞回/闸门、队列/slot、gear 等 | 每次改代码 |
| **L1 离线分析** | Linux（读日志） | 秒级 | 分布、相关性、逐秒对齐、A-B 差分；**不需要游戏** | 每次真机跑完 |
| **L2 真机** | Windows + CP2077 | 分钟 | 端到端行为：`flip_hz / rpp / v4late / out_decl` | 每个候选变更一次 |

铁律：**能进 L0 的判断，绝不留到 L2**。v4 的两个新机制（V1 pacer、V2 band）都把
"决策"抽成了纯核（`vblank_pll.h` / `k_band_vsync.h`），所以 L2 只需要验"接线对不对"。

---

## 1. L0：纯核单测（离线，秒级）

```bash
cmake -S . -B build-v4 -DCMAKE_BUILD_TYPE=Release
cmake --build build-v4 -j
ctest --test-dir build-v4 --output-on-failure      # 期望 56/56
```

| 套件 | 覆盖 | 断言 |
|---|---|---|
| `mgpu_vblank_pll_tests` 🆕 | 锁相/准时推进/**迟到跳格不补帧**/重复与半格样本丢弃/慢速 PLL 收敛（0.1% 周期误差）/坏样本夹紧/周期变更重锁 | 43 |
| `mgpu_k_band_vsync_tests` 🆕 | 温度门/首次 `ceil(C/in)`/带内 Hold/欠供升/超供降/**滞回不抖**/k_min·k_max 饱和/dwell 待定/同窗不累加/不变量 `cap·k=C` | 64 |
| `mgpu_k_gear_sw_tests` | （V2 回退路径）34 的 gear 不回归 | 237 |
| `mgpu_pf_slot_tests` | （V3）深度 1 交接：Free→Filled→Consuming→Free、quit 不丢槽 | — |
| 其余 52 个套件 | 契约/传输/策略/会话/… | — |

**加新判断时**：先往这两个纯核里加一条 `CHECK`，再改胶水。胶水里不允许出现
"只有真机才能验"的算术（相位、滞回、饱和都属纯核）。

---

## 2. L1：离线分析（真机日志 → 指标）

真机跑完只产出**日志**，指标一律在 Linux 侧算（可复现、可 A/B）：

| 脚本（`E:\mgpu_trackb_test`） | 用途 |
|---|---|
| `_r0_analyze.py logs/vrr_host_<tag>.log [<log2>]` | 分布 + A-B 差分（`p50/p95/p99`、`flip_hz`、`rpp`） |
| `_episodes.py logs/*_p29.csv …` | 干净秒 vs 爆发秒 |
| `_timeline.py logs/vrr_host_<tag>` | 逐秒对齐（含 flip / rpp / **v4late**） |
| `_jitter.py logs/*_p29.csv …` | 形状/相关性（displaced%、gap/dup） |

**v4 新增的日志字段**（每秒一行 + JSONL）：

```text
... healthy=1 v4late=0 pll=1 corr=533ns band_k=4
```

| 字段 | 派生指标 | 判据 |
|---|---|---|
| `v4late` | 每秒增量 = **丢 vblank 次数**（1 格 = k 个 vblank） | 增量 ≤ 1 / 30s |
| `pll` | 是否锁相（1 = 有真实翻转做相位） | 稳态必须 1 |
| `corr` | 上一次相位矫正 | `|corr| < 0.25ms`（被夹过 = 坏样本） |
| `band_k` | k 环当前档位 | 与 `k=` 一致；30s 内换档 ≤ 2 次 |

JSONL 里同名键为 `v4late / pll / corr_ns / band_k`，A-B 脚本按 tag 对齐即可。


---

## 3. L2：真机阶梯（单一变量，每步独立判定）

前置（每次跑之前都要满足，否则数据作废）：

- 面板 **关 VRR/FreeSync**（v4 的整个前提）；刷新固定 **120Hz**；HDR 状态固定不变。
- 游戏进同一场景（建议 96e 那套"城区驾车"），分辨率/画质不变，`MGPU_HOST_SECS=86400`。
- **60s × 3 轮**，每轮之间 `taskkill` 重启（`MGPU_PACER` 的相位不跨进程）。
- 每次只改**一个** env（下表"改动"列），其它照抄 `96f_v4_vsync.bat`。

| 步 | tag | 改动（相对 96f） | 要回答的问题 | 判据（见 §4） |
|---|---|---|---|---|
| **S0** | `s0_96e` | 用 `96e_vrr_host_fsr.bat`（= 96e 原样） | 基线还在吗（复现 96e 的 116Hz/1X） | `flip≈116`、`rpp≈1.00`、`present p50≈4-6ms` |
| **S1** | `s1_v4` | 无（96f 全量） | v4 能跑吗？丢 vblank 多不多 | **`v4late` 增量 ≤ 1/30s**、`flip 119.5-120.5`、`rpp 1.00`、`out_decl 120±1`、`present p50 ≤ 9ms` |
| **S1b** | `s1b_v4exe` | `97_v4_consumer.bat`：跑 `mgpu_consumer_v4.exe`，**一个 v4 开关都不设** | "v4 是默认值"这件事成立吗 | 启动日志必须有 `profile=v4` / `v4 engine: pacer=1 waitable=1 k_band=1` / `PF thread ON`；数值判据同 S1 |
| **S2** | `s2_nopacer` | `MGPU_PACER=0` | 抖动是不是 pacer 引入的？（关掉它应更差或一样） | 若 S2 明显优于 S1 ⇒ pacer 实现有问题（回 §5 决策树） |
| **S3** | `s3_gear` | `MGPU_K_BAND_VSYNC=0` | 新的 k 环 vs 34 的 gear | S1 vs S3：`out_decl` 更稳、换档更少的一侧胜 |
| **S4** | `s4_nopf` | `MGPU_PF_THREAD=0` | V3 的拆线程有没有让 vblank 更准 | S1 vs S4：`v4late` 更低的一侧胜（预期 S1） |
| **S5** | `s5_tear` | `MGPU_VRR_PRESENT=2` | 低延迟档（tearing）能不能接受 | `present p50` 明显下降、无可见撕裂 ⇒ 记为可选档 |
| **S6** | `s6_k4` | `MGPU_FSR_KMIN=4 MGPU_FSR_KMAX=4` | 锁死 k=4 对照（消掉 k 变量） | 与 S1 对比：若 S6 明显更稳 ⇒ 本场景应先锁 k 再谈自适应 |

跑的顺序：**S0 → S1**（必须先证明 v4 不比基线差），再 S2/S3/S4 逐个排除，
S5/S6 是可选探索（不阻塞）。

---

## 4. 判据总表（pass / 观察 / fail）

| 指标 | pass | 观察 | fail |
|---|---|---|---|
| `flip_hz` p50 | 119.5–120.5 | 118–119.5 或 120.5–121 | < 118 或 > 121 |
| `flip_hz` p5 | ≥ 118 | 115–118 | < 115 |
| `rpp`（refresh per present） | 1.00（p95 ≤ 1.02） | 1.02–1.10 | > 1.10 |
| `out_decl` | 120 ± 1 | 118–119 或 121–122 | 偏离 > 3 |
| `present` p50 | ≤ 9 ms | 9–12 ms | > 12 ms |
| **`v4late` 增量** | **≤ 1 / 30s** | 1–3 / 30s | ≥ 4 / 30s |
| `pll` | 稳态 1 | 偶发 0（k 变化瞬间） | 长期 0 |
| `band_k` 换档 | ≤ 2 次 / 30s | 3–5 次 | > 5 次（抖动） |
| displaced（`_jitter.py`） | ≤ 5% | 5–8% | > 8% |
| 体感 | 无撕裂、无亮度调制、无顿挫 | 偶发一次 | 持续可见 |

> "观察"档不阻塞，但要写进当轮结论（下一轮要么解释、要么修）。

---

## 5. 失败 → 决策树（只查根因，不猜）

```text
S1 fail?
├─ v4late 高 + present p50 高
│    ⇒ Present 自己被 vsync 阻塞（窗口化 vsync 的真实延迟）
│    → 先试 S5（tearing 档）；仍不行 ⇒ 查 DWM 合成路径（全屏优化/独占）——37 §6.3 的已知未知
├─ v4late 高 + present p50 正常
│    ⇒ 我们**提交得晚**（capture/prepare 拖住了这一批）
│    → 确认 PF thread 生效（日志有 `PF thread ON`）、看 loop 分段的 idle/work
├─ v4late = 0 但 flip 不到 120
│    ⇒ k·in 不够（欠供），不是节拍问题
│    → 看 `band: ratio=…`：ratio < 0.92 且 `band_k=4` ⇒ 已饱和，属**输入侧**（游戏/限帧）问题
├─ pll 长期 0
│    ⇒ 拿不到 SyncQPCTime（proxy 链不支持）⇒ 日志有 `free-running grid`
│    → `v4late` 仍可看，但相位不再矫正；可试 `MGPU_HOST_CHAIN=handover` 对照
├─ band_k 频繁跳
│    ⇒ 滞回不够 / 场景在边界
│    → 先 S6 锁 k 验证，再决定调 lo/hi/hyst
└─ S1 优于基线但 S2（关 pacer）更好
     ⇒ pacer 的等待点/时长有问题（相位锚错、周期用了 1/C 而不是 k/C）
     → 回 L0 加一条单测复现，再改胶水
```

---

## 6. 回归门槛（什么算"可以进下一轮/合并"）

1. `ctest` 全绿（现 56/56）；新增判断必须有对应 `CHECK`。
2. S1 的判据里 **fail 项为 0**、观察项已在文档里解释。
3. 回退开关全部实测过一次（§7 矩阵），"关掉后回到 S0 的数值"。
4. 结论写进 `docs/rewrite/`（数据 + 归因），不接受"感觉好多了"。

---

## 7. 回退矩阵（每个开关都要真机验一次）

| 目标形态 | env |
|---|---|
| 96e 原样 | `MGPU_V4_H_EQ_C=0 MGPU_VRR_PRESENT=auto MGPU_FLIP_ANCHOR=1 MGPU_VRR_POLICY_DRIVE=1 MGPU_PACER=0 MGPU_K_BAND_VSYNC=0 MGPU_PF_THREAD=0` |
| v4 全量 | `96f_v4_vsync.bat` |
| v4 但 tearing | `MGPU_VRR_PRESENT=2` |
| v4 但 k 用 gear | `MGPU_K_BAND_VSYNC=0` |
| v4 但无 pacer | `MGPU_PACER=0` |
| v4 但五段同线程 | `MGPU_PF_THREAD=0` |

---

## 8. 产物与目录

```text
logs\vrr_host_v4.log            # 96f 的人类可读行（每秒一行）
logs\vrr_host_v4.jsonl          # 结构化遥测（含 v4late/pll/corr_ns/band_k）
logs\*_p29.csv                  # 每窗一行（A-B/时序脚本的输入）
```

跑完先 `_r0_analyze.py`（分布）→ `_timeline.py`（逐秒）→ `_jitter.py`（形状），
三份结论一起写进当轮文档；单看平均值不算证据（36 的教训）。

---

## 9. 代码拆分与两个入口（v4 的落地形态）

原来的 `vrr_host_win.cpp`（**4470 行**单文件）已按"一段一件事"拆开：

| 文件 | 行数 | 拥有什么 |
|---|---|---|
| `include/mgpu/runtime/host_ctx.h` | 549 | `HostCtx / PrepSlot / LoopState / HostInitParams / HostSetup / DurationRing` + 全部跨文件声明 |
| `src/runtime/host_util_win.cpp` | 235 | 时基/env/窗口过程/输入转发/速率/DWM（**不碰 D3D**） |
| `src/runtime/host_common_win.cpp` | 274 | 会话心跳、提交、barrier、ack、tag、抓取、诊断 |
| `src/runtime/host_pacer_win.cpp` | 91 | **V1** pacer（`pacer_set_k/observe/wait/advance`） |
| `src/runtime/host_pacing_win.cpp` | 601 | `stage_pacing`（控制面：FSM / gear / band / pace） |
| `src/runtime/host_pipeline_win.cpp` | 404 | `stage_capture` + `stage_prepare` + `worker_loop`（**prep_alloc/list 只在这里**） |
| `src/runtime/host_present_win.cpp` | 536 | `stage_present`（**alloc/list + 网格 + pacer 只在这里**） |
| `src/runtime/host_window_win.cpp` | 513 | `stage_window`（遥测面） |
| `src/runtime/host_init_win.cpp` | 1224 | `host_init_*` + `host_shutdown` |
| `src/runtime/host_run_win.cpp` | 217 | `host_run()`（profile → 策略 → 循环骨架 → 收尾） |
| `src/runtime/consumer_v4_win.cpp` | 25 | **v4 入口 `main`** |
| `src/runtime/vrr_host_win.cpp` | 21 | legacy 入口 `main`（A/B 基线） |

**两个 exe 只差 `HostProfile`**（`host_run_win.cpp::host_apply_profile`）：

| exe | profile | 行为 |
|---|---|---|
| `mgpu_consumer_v4.exe` | `V4` | 什么都不改：H=C / sync=1 / 无 anchor / 策略不驱动 / pacer / band / PF thread **全是默认** |
| `mgpu_vrr_host.exe` | `Legacy` | 在"用户没显式设"时把上面 7 项写成 96e 的值 ⇒ 复现基线 |

> 铁律：**显式 env 永远赢**。harness 的 96e/96f 脚本因此不用改；97 脚本刻意一个 v4 开关都不设，
> 用来证明"v4 是默认值"。

CMake：一个 `mgpu_win_host` 静态库存全部模块，两个 `add_executable` 各 20 行入口。

**这次拆分怎么验的（没有编译器也要能验）**：
1. 每段**逐行原样**搬（脚本切片，不重打），文件 `{} () []` 净计数全 0；
2. 用定义行自动生成头文件声明 ⇒ 原型不可能和定义漂移；
3. 交叉检查：每个被跨文件调用的函数必须在头里声明（**0 缺失**）、
   每个 `struct/class` 定义必须只被本文件使用（这项**逮到一个真 bug**：`SlotRelease` 掉进了 pipeline）；
4. `ctest` 56/56 不变（纯核没动）。

---

## 10. 未纳入本轮（明确不做，避免范围蔓延）

- XeFG 拆除（38 §3-5）：与 v4 的判据无关，单独一轮。
- flip meter 代码删除（37 §4）：先用 `MGPU_FLIP_METER=0` 跑 A/B 证明呈现不受影响，再删代码。
- 双卡：v4 的 pacer 在单卡/双卡同形（它只认 Present 与面板），双卡验证放到 v4 收口之后。
