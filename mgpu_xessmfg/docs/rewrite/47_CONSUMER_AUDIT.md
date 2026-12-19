# 47 消费端审计：HUDless/MFG tag、三态卡顿、回压链路、k 上探（2026-12-12）

## 0. 结论先行

1. **HUDless 结构是对的**：H 车道在 prep 队列重建（`lut.update_h` + `lut.compose`），
   每批只 tag **一次** `XEFG_SWAPCHAIN_RES_HUDLESS_COLOR`；MFG（interp = k−1）走
   own presenter 的 `ep.current/previous.hudless` 双份，`uiComposition=1` **只在"本批真的
   重建出 H"时**才打开。**不 tag `RES_UI`** ⇒ XeFG AUTO 选 mode 4。
2. **三态菜单卡顿/卡死的根因找到并已修**：1X 里调了 `set_interp`（两处），
   `SetNumInterpolatedFrames` 会让 XeFG 重建资源（模型/描述符/历史）⇒ 每次开关菜单冻 4–6 s，
   与 present 竞态就是卡死。现在 1X **只 `set_enabled(false)`**，interp 保持不动
   （与 OptiScaler `SetGenerationOff` 同语义）。
3. **回压有两条独立通道**：① **限帧器**（`g_pacer`）阻塞在**游戏 Present 里** = 真回压；
   ② **credit**（ack 流量闸）只决定"生产端是否因为没 ack 而丢帧"。
   "不用 credit 也能回压" ⇒ 是限帧器在起作用（真回压），不是丢输入。新增 `lim(...)` 指标可直接判（§4）。
4. **k 上探必然要求输入降速**：`k_decide` 只看"每输入帧的 GPU 工作 w"，升 k 就是要求
   `cap = C/k` 下降 ⇒ **生产端限帧不可省**；可以关的只有 credit（§5）。
5. 消费端剩余优化项按性价比列在 §6，最大一项仍是 **support 覆盖率闸门**（`44 §4.2`）。

---

## 1. 消费端每帧结构（谁在哪个队列）

```text
[consumer 主循环 / CPU]
  ├─ WGC capture（consumer 线程）：取颜色帧 → 记 marker/时间戳            （与 GPU 无关）
  ├─ 三态机 tick（每 50 ms）：fsm_step + k_decide + publish(pace, credit)   （§3）
  └─ 每批：
      [prep 队列 q_prep]
        decode MV/depth（codec 时）→ up2/upsample（仅 ssw!=W 时）
        → H 车道：lut.update_h（干净像素建 33³ H→P LUT）+ lut.compose（support=diff(P,H↑)）
        → hud.out（R10，4K）
      [present 队列 q_present]
        sink → 后缓冲；tag backbuffer rect / MV / depth / HUDLESS / 帧常量；
        Execute(interp=k-1)；Present(sync=1)
```

证据：`src/runtime/host_pipeline_win.cpp:388-483`（prep + H 车道）、
`src/runtime/host_present_win.cpp:561-598`（tag 顺序）、`:635`（帧常量）、
`src/runtime/own_presenter_win.cpp:1121-1150`（MFG 的 hudless 双份 + uiComposition）。

## 2. HUDless 重建与 MFG 的 tag 方式

### 2.1 重建（消费端唯一入口）

```text
H 车道（默认）：流里是**降采样 H**（R10 PQ）
  lut.update_h(P, H↑)          // 只吃"干净像素"（|P−H↑| ≤ thr）建 33³ 码值 LUT，0.92 时间平滑
  lut.compose(P, H↑, LUT, out) // support = max|P−H↑| > thr
                               // support 内 → LUT(H↑)；support 外 → **直接用 P**
```

不变式（都在代码里）：
1. `support` 判在**消费端**、按 4K `P` 计算（生产者只传降采样 H，不传掩码）⇒ 支持域精度 = 4K；
2. `support 外 = P`（原生全分辨率）⇒ "多传"无害，"漏传"才有 1px 拖影；
3. LUT 全 GPU 构建、无 CPU 回读；3D 失败退回 1D 32 档；
4. `hud_ok` 只在**真的写出 `hud.out`** 时为真（`host_pipeline_win.cpp:432`）。

### 2.2 tag（两条路，语义不同）

| 路径 | 位置 | 做什么 |
|---|---|---|
| 库路径（XeFG 自己合成 UI） | `host_present_win.cpp:589-592` | 每批 tag **一次** `RES_HUDLESS_COLOR`（仅 `sl.hud_ok`）；同时 tag backbuffer rect/MV/DP/常量。**不 tag `RES_UI`** ⇒ AUTO 选 mode 4 |
| own presenter（我们持 Present） | `own_presenter_win.cpp:1128-1145` | `ep.current.hudless = hudTex[rs]`、`ep.previous.hudless = hudTex[rp]`（**MFG 需要上一批的真实 H**）；`ep.uiComposition=1` **仅当 `hudCur != nullptr`** |

为什么这样：MFG（interp = k−1 ≥ 1）一次 Execute 要插 k−1 帧，历史必须包含"上一批的 H"；
而 1X/菜单期不产 H，**不能**沿用上一批的指针（否则库会把旧 H 合成进插值帧 —— 历史上
"两张大小不同的画面叠加"就是这个，`:1122-1127` 的注释记着）。

### 2.3 一个仍需真机确认的边角

`previous.hudless` 在**刚从 1X 回到 FG 的第一批**是缺失/陈旧的。现在的行为：
`hudTex[rp] != nullptr` 就给，否则 `ep.previous = ep.current`（`:1141-1143`）。
建议 A/B "第一批不 tag previous" 与"复制 current"，看 1X→FG 边界那一批有无可见错帧
（属观感项，不是数据项）。

### 2.4 MV 尺寸 ↔ 模型开销（决定要不要 middle）

- 实测（`43 §23.4`，4K / k=4 / 同机）：MV/DP 从 100% 降到 33% ⇒
  `[own] gpu: exec` **29.4 → 21.8 ms（−25%）**、`present p50` 8.73 → 5.77 ms、`rpp` 1.36 → 0.99。
- 判据：**`exec + other ≤ 32 ms`**（k=4 / 120 Hz 的 33.3 ms × 0.96）。
  现在 coarse `22 + ~10 ≈ 32 ms` 已贴边；middle(50–66%) 会把 exec 抬回 24–27 ms ⇒
  必须先有 §6 的消费端余量，否则 `rpp < 1`（输出不满 120）。
- ⇒ **要不要 middle 由数据决定**：coarse 下 `rpp ≥ 0.98` 且观感可接受，就不必上 middle。

---

## 3. 三态（1X / MEASURE / RUN）卡顿与卡死

### 3.1 状态机（纯函数，`core/fsm.h`）

| 事件 | 行为 |
|---|---|
| `want_1x`（游戏关 FG / 开菜单：`fg_enabled == 0`） | **立即 1X**，k 冻结；1X 期间 `publish()` 写 `k=1`（生产者自由） |
| 退出 1X（连续 100 ms 不再 want_1x） | 距上次决策 ≥3 s → **MEASURE**；否则 **RUN**（保持 k） |
| MEASURE（≥1.2 s 采 `work_p50`） | 稳定或 8 s 超时 → **DECIDE 一次** → RUN |

### 3.2 根因：1X 里改了 interp（两处）

```cpp
// ① 固定档 src/runtime/host_pacing_win.cpp:462（旧）
if (want1x && !h.fg1x) { fg.set_enabled(false); fg.set_interp(0); ... }
else if (!want1x && h.fg1x) { fg.set_enabled(true); fg.set_interp(cfgk-1); ... }
// ② 自动档 :248（旧）：plan_k_step 的 apply_now 在 MEASURE/1X 也会 set_interp
```

`set_interp` → `XeFGProxy::SetNumInterpolatedFrames(context, n)`。项目自己的结论
（`43` 引的 `030:469`）：**1X 里改 interp 会重新初始化/分配 XeFG 资源，那正是
"开菜单冻 4–6 s"的成因**。旧代码进 1X 改一次、出 1X 又改回来 ⇒ 每次开关两次重建；
重建与 `Present` 竞态时就是卡死。

### 3.3 修复（已落地）

| 位置 | 现在 |
|---|---|
| 固定档进 1X | **只** `set_enabled(false)`；interp 保持；`fg1x_k = fg_k`、`++n_1x_enter`；日志 `interp KEPT at k=…` |
| 固定档出 1X | `set_enabled(true)`；**只有 `cfgk != fg1x_k` 才** `set_interp`，并 `++n_1x_interp_restore`；日志 `interp_changed=0/1` |
| 自动档 `plan_k_step` | apply 条件加 `co.state == FgState::Run`（MEASURE/1X 只更新 `df_lim_k` 预限帧，不动库） |

与 OptiScaler 一致：它的 1X（`SetGenerationOff`）也只调 `SetEnabled`，
原文 *"XeFG keeps its count, so nothing is rebuilt"*。

### 3.4 验证

开关菜单 10 次：每次只有两行日志且 `interp_changed=0`；`n_1x_interp_restore` 保持 0；
无 4–6 s 冻结；`present p99` 不抬。

## 4. 回压链路：真回压 还是 丢输入

### 4.1 三条通道

```text
消费端决策 k ──pace.k / refresh──► 生产端 g_pacer.before_present()
                                        └─ wait_until_us(...)   ← **阻塞在游戏 Present 里**
                                             = 真回压（游戏帧间隔被拉长）
消费端 credit ──df_credit_flags/ack──► 生产端 PublishGate
                                        └─ 不发布本帧（数据丢）  ← 仅 MGPU_CREDIT=1
消费端自身   ──配对失败 / 预算超───► 丢这一批（输出少 k−1 帧）
```

**限帧器不依赖 credit**：`g_pacer.before_present()` 只看 `pace`（k / refresh / qpc 网格）；
credit 关掉时它照常工作。`PublishGate` 的 ack 超时（200 ms）只让它在消费端沉默时 free-run。

### 4.2 判定（用新指标 `lim(...)`，1 Hz）

| 现象 | `lim(engage/waits/wait_max/lk)` | `pub` vs `frames` | 消费端 |
|---|---|---|---|
| **真回压**（限帧在起作用） | `engage≈pub`、`waits>0`、`wait_max ≥ 8000 µs`、`lk = k` | 高 | `rpp ≈ 1.0` |
| **只丢输入**（消费端丢批） | `engage=0` 或 `waits=0` | 低（`skip(credit/slot/ring)` 增长） | `rpp < 0.95` |
| 与限帧无关（游戏自己慢） | `engage=0`、`lk=1` | 高 | 输入间隔不变 |

### 4.3 对"渲染卡占用高、不用 credit 仍能回压"的解释与证明

解释：那是**限帧器** —— `pace.k = k`、`refresh = 120` ⇒ 目标间隔 = `16.67·k` 的网格，
生产端在游戏 Present 里等到网格点才发布 ⇒ 游戏帧率被钉到 ~C/k。
证明（一次即可）：`MGPU_CREDIT=0` + 高占用场景 ⇒ `lim_wait_max ≥ 8000 µs` 且 `rpp∈[0.98,1.02]`；
若 `lim_waits≈0` 而 `rpp<0.95`，才是"丢输入"。

## 5. k 上探：能不能自动扩输入/降 k？限帧还有必要吗？

1. **决策式**：`k = clamp(ceil(out_min·C·w/1000), kmin, kmax)`，`w = 每输入帧 GPU 工作 ms`。
   它回答"每帧要多少时间"，**不回答"输入可以多快"** —— 输入速率由 `cap = C/k` 决定。
2. 所以"消费卡更闲 ⇒ 上探 k"必然伴随**输入降速**：
   - **不降输入**：`k·in > C` ⇒ 超供，只能**丢输入**（`rpp < 1`）维持，
     表现是"输出掉帧 + 输入白跑"，最差解；
   - **降输入**（限帧）：`k·in = C`，每帧都用上，延迟也最小。
3. **结论**：
   - **生产端限帧不可省**（它是"降输入"的唯一实现）。它的成本 = 游戏被钉到 C/k，正是我们要的；
     `credit` 只是"生产端要不要因为 ack 缺失而丢帧"，**可关**。
   - **唯一可以关限帧的情形**：`k` 不升且 `k·in_native ≤ C` 恒成立（固定 k=1 的 1X，
     或面板仍有余量）。这时 `MGPU_PACE=0` 不影响正确性。
4. **k 上探的自身上限**：升 k 会抬 `Execute`（模型 × k），而预算是 `k·vblank`。
   要求 `exec ≤ k·8.33 ms·0.96`（120 Hz）。这正是 §2.4 的判据 ⇒
   **k 上探与"MV 尺寸 / middle"是同一个预算问题**，必须一起看。

## 6. 消费端结构与性能优化点（按性价比）

| # | 项 | 收益 | 风险 |
|---|---|---|---|
| P0 | **support 覆盖率闸门**（`44 §4.2`）：`build_h` 的 stride 采样里加 8 B 计数，隔 1–2 帧回读，>35% 不 tag HUDLESS | 全屏菜单不再整帧变软 | 低 |
| P1 | **LUT 降频**：`lut.update_h` 每 2–4 帧一次（场景/曝光变化立即重建），`compose` 仍每帧 | 消费端 −0.08–0.2 ms/帧 | 低（LUT 本来就有 0.92 平滑） |
| P2 | `compose` 与旧 patch 的 `hudless_reconstruct` 两套 PSO 合一（现在按车道二选一） | 少一套 PSO/切换 | 低 |
| P3 | prep 阶段 `decode MV/dp + compose` 的 UAV barrier 合并（同一条 prep list） | 几十 µs | 低 |
| P4 | `k_band` / `fsr_gear` 在 1X / MEASURE 期间**不 Step**（现在只在 reg 时下发，Step 照跑） | 少空转 | 极低 |
| P5 | present 路径已收敛（sink→bb + tag + Execute）；剩下只能靠 k / MV 尺寸 | — | — |

## 9. MV 粒度 vs 预算 vs 传输（2026-12-13 实测，AMD RX 6750 GRE / 4K / ported MFG）

背景：A 卡上的模型加速（SDOT 重写）代价高（见 `docs/findings/XEFG_AMD_MODEL_ACCEL_PLAN.md`），
所以**先把消费端的预算与传输算清楚**，回答"k=3/k=4 能不能用更细的 MV"。

### 9.1 模型耗时 vs MV 粒度（★ 修正：bench 修好 CPU 重采样后，同会话交错）

> ⚠ 2026-12-13 更正：`xefg_bench` 原先的 `Resample()` 对每个像素做 half→float→half 往返，
> 2–8 MP 时要花 20–40 ms **CPU**，把 GPU 饿到掉时钟，于是量出"47–95% 慢 2×"的假"中间带"。
> 改成纯字节最近邻后该现象**完全消失**。下面才是真实数字。

| MV/DP | AMD k=2 | AMD k=3 | AMD k=4 | NVIDIA k=4 |
|---|---|---|---|---|
| 33% | 8.02 / 8.03（长跑 6.31） | 14.70 / 14.72 | 20.16 / 20.19 | 7.29 / 6.69 |
| 50% | **11.82 / 12.21 / 11.63** | 15.17 / 15.18 | 20.87 / 20.86 | 6.92 / 6.94 |
| 66% | — | — | 21.60 | — |
| 100% | 8.95 / 8.98 | 17.65 / 17.64 | 20.49 / 24.74 | 8.22 / 8.24 |

**读法**：
- **k=3 / k=4（我们关心的档位）**：33% → 100% 只贵 **+0.3～+2.9 ms**（AMD k=3：14.7→17.6；k=4：20.2→20.5～24.7）。
- **k=2 是唯一有"中段贵"的档**：AMD 50% = 11.8–12.2，比 33%（8.0）和 100%（9.0）都差 ~+3～4 ms。
  ⇒ 单帧模型下 MV 用 **33% 或 100%**，不要用 50%。
- NVIDIA 全档单调、无异常（33% ≈ 50% < 100%）。

### 9.2 真正的代价是传输（每帧 mv+depth，R16G16 + R32F）

| MV/DP | 分辨率 | mv | depth | 合计/帧 | @30 fps |
|---|---|---|---|---|---|
| 25% | 960×540 | 2.07 MB | 2.07 MB | 4.2 MB | 125 MB/s |
| 33% | 1267×712 | 3.61 MB | 3.61 MB | 7.2 MB | 217 MB/s |
| 50% | 1920×1080 | 8.29 MB | 8.29 MB | **16.6 MB** | **498 MB/s** |
| 66% | 2534×1425 | 14.45 MB | 14.45 MB | 28.9 MB | 867 MB/s |
| 100% | 3840×2160 | 33.18 MB | 33.18 MB | **66.4 MB** | **1.99 GB/s** |

> XeFG 硬约束：**MV 与 depth 必须同 `resourceSize`** ⇒ 提 MV 粒度就同时要把 depth 提上去。

### 9.3 结论与建议档位（★ 2026-12-13 修订版）

1. **k=3 / k=4 都可以直接用 fine(100%)**：
   AMD k=3 = 17.6 ms（预算 24 ms，余量 27%）；k=4 = 20.5–24.7 ms（预算 32 ms，余量 23–36%）。
   模型侧最多只比 coarse 贵 2.9 ms。
2. **k=2 例外**：MV 用 **33% 或 100%**，别用 50%（50% 比两端都慢 3–4 ms）。
3. **代价在传输，不在模型**（见 §9.2）：100% 是 66.4 MB/帧 ≈ 2 GB/s。
   要提粒度就配 **depth 改 R16_UNORM**（66.4 → 49.8 MB/帧）和/或开 codec。
4. 之前的"50% 甜点"和"47–95% 慢 2×"两个结论**都作废**：前者基于未修 CPU 的测量，
   后者是 bench 的假象（详见 §9.1 的⚠说明）。

### 9.4 提粒度时消费端要顺带做的三件事

| 项 | 为什么 | 预期 |
|---|---|---|
| **support 覆盖率闸门**（§6 P0） | 粒度变细后 support 域更准，但全屏菜单仍会让整帧变软；有闸门才敢把 MV 提细 | 观感 |
| **LUT 降频**（§6 P1） | 传输/解码变重后，把 `lut.update_h` 降到每 2–4 帧 | −0.1–0.2 ms |
| **decode 复用** | 同一份 MV 已被 k−1 张插值共用（现状如此），提粒度后要保持 | 稳定性 |

### 9.5 实测命令

```bat
:: AMD，k=3 / k=4 的粒度阶梯（交错跑，取两次中位）
mgpu_xefg_bench.exe --manifest frames.txt --k 4 --vendor 0x1002 --mfg-port ^
  --sizes 100,66,50,33,25,100,66,50,33 --frames 12 --warmup 6 --r10-cache r10cache
mgpu_xefg_bench.exe --manifest frames.txt --k 3 --vendor 0x1002 --mfg-port ^
  --sizes 100,66,50,33,25,100,50 --frames 12 --warmup 6 --r10-cache r10cache
```


1. **菜单 10 次开关**：`n_1x_interp_restore=0`、无 4–6 s 冻结、`present p99` 不抬（§3.4）。
2. **回压判定**：`MGPU_CREDIT=0` + 高占用 ⇒ `lim_wait_max ≥ 8000 µs`、`rpp≈1.0`；
   再跑 `MGPU_PACE=0` ⇒ `lim(engage)=0`、游戏恢复原生帧率（证明限帧器是唯一回压通道）。
3. **k 上探**：固定档 k=3/4/5 各 60 s，记 `exec`、`present p50/p99`、`rpp`，确认
   `exec ≤ k·8.33·0.96`；不满足就要么降 k、要么降 MV 尺寸（回 coarse）。
4. **H 车道**：全屏菜单确认 `H'` 是否整帧变软（P0 未做前的已知缺口）。
5. **1X→FG 边界**：从菜单退出瞬间录 3 s，确认无错帧（§2.3 的 A/B 项）。

## 8. 本轮代码改动（除了文档）

| 文件 | 改动 |
|---|---|
| `src/runtime/host_pacing_win.cpp` | 1X 只 `set_enabled`（保持 interp）；退出时按需恢复；自动档 `plan_k_step` 的 apply 加 `state==Run` 守卫 |
| `include/mgpu/runtime/host_ctx.h` | 新增 `fg1x_k` / `n_1x_enter` / `n_1x_interp_restore`（诊断计数） |
| `src/transport/xm_producer_win.cpp` | `metrics` 新增 `lim(calls/engage/waits/wait_sum/wait_max/lk)` —— 回压判定的直接证据 |
| `scripts/parse_producer_metrics.py` | CSV 列与汇总加入 `lim_*` |

> 说明：本机 Linux 不能编译 Windows 目标，以上是"已落地、待编译+真机验证"；
> 1X 行为改变属于**可回退**（把两行 `set_interp` 加回去即可），不影响协议。

