# R64 第一轮结果（2026-12-01）—— 89–93 实测与问题归因

> 版本：0.1.67；数据目录：`df_test/metrics/20261201-0055xx … -0107xx`
> 结论：**89 通过；90/91/92/93 的脚本设计有 3 处失效；菜单卡顿已定位为“游戏在菜单里关闭
> DLSS-G”，不是 0.1.67 的探针/idle 代码。**

---

## 1. 五组数据

| 组 | k | distinct | I_game | gpu% | hold/rep | probe_starts | interval | holds | 结论 |
|---|---|---|---|---|---|---|---|---|---|
| 89 baseline | 3 | 117 | 25.46 ms | 88.9 | 0/0 | **7** | **20000** | 0 | **PASS** |
| 90 probe_step | 2 | 111 | 18.16 ms | 40.3 | 0/0 | 3 | 20000 | 0 | 设计失效 |
| 91 boundary_round | 4 | 120 | 33.35 ms | 23.5 | 0/0 | 13 | 8000 | 0 | PASS（参照） |
| 92 boundary_band | 4 | 120 | 33.38 ms | 23.4 | 0/0 | 12 | 16000 | 0 | **未测到 band** |
| 93 vrr_spike | 2 | 120 | 16.42 ms | 78.5 | 0/0 | **0** | — | 0 | 设计失效 |

---

## 2. 89：0.1.67 的目标全部达成

- `K_probe_starts` 全场合计 **7**（0.1.66 同场景是 14/120 s）；
- `K_probe_interval_ms` 达到 **20000**；`K_f_cap_age` 最大 20 s（TTL 35 s，不再过期）；
- `K_k_pin_band=0`、`K_k_pin_holds=0`，k=3、0 换档；
- hold/rep 0、distinct 117、gpu 88.9% —— 与 0.1.66 一致，无回归。

---

## 3. 菜单卡顿：游戏在菜单里关闭 DLSS-G（已坐实）

df_90 在 **t=55.7–70.2 s** 出现一个 **14.5 s** 的窗口：`I_dup_ratio=0.95`、
`K_vrr_skips=1687`、只出了 **79 帧**、`K_distinct=0`，而同期游戏日志：

```text
[00:59:19.961] sl: game requested DLSS-G mode=0   <- 打开菜单/设置
[00:59:33.700] sl: game requested DLSS-G mode=1   <- 离开菜单
```

时间差 **13.7 s**，与 14.5 s 卡顿一致。期间游戏自己仍然 120 fps（`present: 120 frames ...`），
但我们的 producer 不再收到 DLSS-G 请求 → 不发布新批次 → consumer 的 ready 队列空 →
VRR 空批跳过 Present → overlay 保持上一帧。**这是“菜单会关 DLSS-G”的必然结果**，
与探针/idle 门无关（当时 k=2，探针按设计禁用，`K_probe_age=51 s`）。

> 产品层面的缺口：菜单/设置里没有 1x passthrough，所以画面只能冻结。要修需要在
> “无新发布 >200 ms”时用 WGC 帧做 1x 呈现（需确认 HUDless colour 是否包含菜单 UI）。

---

## 4. 三个测试设计失效点

### 4.1 S1 用了 60 fps → k=2，探针被禁用

限帧 60 时 `round(120/60)=2`，k 在 4.8 s 就变成 2。而 k=2 **按设计不探针**（R25），
所以 154 s 内只有早期 k=3 时的 3 次探针，`K_probe_age` 到 154 s。
**修正**：S1 改成 40 fps（k=3）0–90 s → 30 fps（k=4）90–180 s。

### 4.2 S2/S3 都从 k=4 开始，band 没机会生效

两个脚本用 `--interp 3` 启动 k=4；探针 f_cap=32.9 时 want=3.65，k 已经就是 4，
band 不会把它“保住”。所以 91/92 都是 k=4、distinct 120。
**修正**：S2/S3 改 `--interp 2`（启动 k=3）；S3 用 `--df-k-pin-band=0.20`（33 fps 下
want=3.64，0.20 的带更稳）。

### 4.3 S4 在 60 fps/k=2 下没有 underfill

93 全程 k=2、60 fps，重景没有把输入压到 `0.90×target=54` 以下，`K_underfill=0`；
而 k=2 又不探针，所以 `K_f_cap_hz` 在 TTL 后变成 **0**（src=0），k 冻结在 2。
**修正**：S4 改 40 fps（k=3）→ 重景到 ~30 fps（underfill → k=4）→ 回 40（≤20 s 回 3）。

---

## 5. 一个真实的算法边界：k=2 的 f_cap 黑洞

93 里 `K_f_cap_hz` 从 69 掉到 **0**（src=0），之后一直 0；因为：
- k=2 时 `probe_allowed=false`（R25，避免 60 fps 被探针打成半速）；
- f_cap 的 TTL 到期后，状态机落入 S0，`df_pick_f_cap` 返回 0（“S0 不造数”）；
- k-pin 的 `if (f_cap > 1.0)` 不再执行 → k 冻结在 2。

这不是崩溃：60 fps 下 k=2 正好 120；如果游戏变慢，`underfill` 是唯一的出口
（out<0.90C + game_short → f_avail=f_est → k 升）。但 **`K_f_cap_src=0` 会让测试
误以为探针坏了**，文档/判据要写清楚：**k=2 下不探针是设计**。

---

## 6. 恢复后的闪烁

这次没有采集到 flicker 的量化证据（metrics 只有 hold/rep），可能有两种：
1. **P0 环境闪烁**：菜单/Alt-Tab 让另一个窗口参与了 DWM 合成（跨卡）→ 与 dynamic_frame 无关；
2. **consumer 侧恢复瞬态**：14.5 s 空转后 ready 队列里可能有旧帧/旧配对，恢复的前几秒
   出现旧/新交替；日志里 00:59:34.6 有一次 `present max=132.66 ms`。

建议下一轮 S5 复现时：
- 记录“游戏单独”与“有另一个窗口”两种；
- 录屏 10 s；
- 如果只在有另一个窗口时闪 → P0，不修；
- 如果游戏单独也闪 → 我们加“idle→active 时清空 ready、重置 pacing/配对”的实验。

---

## 7. 下一轮已修正的脚本

| 脚本 | 修正 |
|---|---|
| `df_90_probe_step.bat` | 限帧 **40 → 30**；期望 k 3→4、probe 7–9、interval 20000 |
| `df_91_boundary_round.bat` | `--interp 2`（从 k=3 起）；33 fps；round → k=4 |
| `df_92_boundary_band.bat` | `--interp 2` + `--df-k-pin-band=0.20`；期望 k=3、holds>0、distinct≈99 |
| `df_93_vrr_spike.bat` | 限帧 **40**；重景到 ~30 fps；underfill → k=4，恢复 ≤20 s |
| `df_94_idle_menu.bat` | 改成**菜单复现**：30–60 / 90–120 开菜单，记录 `mode=0/1`、dup、长窗口与恢复闪烁 |

> 注意：`--interp 2` 只是**启动档**；k-pin 仍可把 k 升到 4（provider 上限）。

---

## 8. R65（0.1.68）：consumer 侧 FG 门控（按 fakerFG 的语义）

fakerFG 的完整门控是：`slDLSSGSetOptions(mode=eOff)` → `g_stage.game_enabled=false` →
`xefg_capture_disable()` → producer **停止发布**。consumer 不需要识别“菜单”，只需要把
“producer 停止发布 > idle_ms”当成 **FG gate off**：

1. gate off 时不再丢弃重复帧（`lp.duplicate`），把它们放进 ready，走已有的
   **未配对 1X 路径**（`g_mv_gate_off`），用 WGC 真实颜色上屏（含菜单 UI）；
2. gate off 时跳过 pair-miss 的 hold/re-anchor/8 帧惩罚，立即 1X；
3. gate 进入/恢复时**清空 ready、重置 pacing/配对**，避免恢复后旧/新帧交替（闪烁）；
4. 新指标：`K_fg_gate`、`K_gate_enters`、`K_gate_frames`。

S5 的新判据：菜单期间 `K_fg_gate=1`、`K_gate_frames>0`、`K_gate_enters≈2`，
`K_distinct` 接近游戏速率，**不应再有 10 s+ 的冻结**；返回后 `K_fg_gate=0`、
hold/rep=0、k=3。

> 边界：如果 producer 仍在发布但 marker 配对失败（不是 FG off），行为保持原样；
> 1X 只在 gate off（无新发布）时启用。

### 8.1 df_94 实测（0.1.68）

- gate 共 **3 次** 进入/退出；菜单/加载期间 `K_fg_gate=1`、`K_gate_frames` 持续 ~120/s，
  **没有 10 s 冻结** —— 冻帧问题已解决。
- 加载阶段的黑闪：游戏自身的 loading 黑屏，现在被 1X 透传出来（以前被冻帧遮住）。
- **in-game 黑闪发生在 `K_fg_gate=0`（FG 正常）**，与 gate 无关；consumer 日志：
  `producer published gen 3: mv 2560x1440`（≈01:59:55）、`gen 4: mv 2227x1253`（≈02:00:40），
  对应 DLSS 预设/动态分辨率的两次切换。consumer 会释放/重建 local inputs 与 XeFG 状态，
  黑一帧。**测试时不要在菜单里改 DLSS 质量/FG 设置**。
- 指标修正：gate off 时 `K_distinct_hz` 原来仍乘 `k`（3），读出 240–354 的假值；现在按
  每 WGC 帧 1 输出计算。新增 `K_layout_changes` / `K_producer_gen` / `K_producer_render_w/h`。

### 8.2 第二次 df_94（FreeSync Premium ON）

- **窗口叠加闪烁消失**：显示器打开 AMD FreeSync Premium 后，游戏窗口与其它窗口叠加
  不再黑闪 → 之前的 P0 实质是 **VRR/FreeSync 未真正开启**时的跨卡合成表现。
- gate：13 条日志（6 次进入/退出）；`K_fg_gate` 约一半窗口为 1，1X 期间
  `K_gate_frames` 持续 ~120/s；`K_layout_changes=0`（本次没有 render 尺寸变化）。
- `K_distinct_hz` 在 1X 下已修正为 119/120（不再出现 240+ 的假值）。
- 进游戏后打开菜单、切换档位：正常，无黑闪。
- **加载（CPU 100%）仍有几次黑闪**：此时是 `K_fg_gate=1` 的 1X 透传；
  `--probe-colour 240` 的 29 次采样全部 `ok`（非全黑）。判断为游戏 loading 画面/
  转场被 1X 如实透传；需要“关掉 consumer”的 A/B 才能最终确认。

### 8.3 R66（0.1.69）：加载黑闪的 VRR 地板

用户补充：加载时 CPU 100%，帧率低于 VRR 下限并剧烈波动；OLED 因此剧烈闪烁。
0.1.69 在 gate off 时加 60 Hz 地板：16.7 ms 没有新帧就重复上一帧，并精确等待到下一拍。
预期 `K_floor_frames` 在加载阶段 >0，面板不再掉到 48 Hz 以下。

### 8.4 第三次 df_94（0.1.69，FreeSync Premium ON）

- 加载（0–22 s）与 in-game 黑闪都发生在 **`K_fg_gate=0`（FG 正常，k=2/3，distinct ~120）**；
  不是 gate/1X 段。
- `K_floor_frames` 全程仅 **64**（gate off 段帧率大多 >48，地板几乎不触发）；
  `K_layout_changes=0`，render 恒 3840，pair 全 exact，无 device/reset，probe 采样非黑。
- 结论：0.1.69 的地板没有覆盖这些黑闪；黑闪不在 consumer 的 gate/1X 路径上。
  剩余嫌疑：游戏 loading 自身、XeFG/AMD FG 路径、或 **OLED + AMD FreeSync 的 VRR 亮度闪烁**。
- 判定 A/B：① 显示器/驱动 **FreeSync OFF（固定 120）**；② **关掉 consumer**；
  ③ HDR OFF；④ `--df-pace=fixed --df-k-pin`。若 ① 消失 → FreeSync/OLED 兼容性；
  若 ② 仍闪 → 游戏侧；若 ③ 变化 → HDR+VRR。

### 8.5 结案：OLED + AMD FreeSync 的 VRR 亮度闪烁

用户打开显示器 VRR/AMD FreeSync 后黑闪出现，关闭后消失；数据也显示黑闪都在
`K_fg_gate=0`（FG 正常），而非 gate/1X/floor。**归档为面板/VRR 行为，不是 dynamic_frame
缺陷**。两条路线：

- VRR ON：117 distinct / 0 hold，但 OLED 暗场/加载可能亮度闪烁；
- VRR OFF（固定 120）：限帧 40 + `--df-pace=fixed --df-k-pin`，无 VRR 闪烁，代价是固定
  刷新下的整批 hold。

### 8.6 R67（0.1.70）：P2 加载安全模式

按用户思路实现：系统 CPU >90% 持续 500 ms -> 1X + 固定 60 Hz（slot=16.7 ms），
CPU <75% 持续 1 s 退出；`--df-loading-60` 开启，`--df-loading-cpu=` 可调。
正常游戏重景 <70%，不会触发。新指标 `K_sys_cpu_pct` / `K_loading_safe` /
`K_1x_mode` / `K_safe_frames`。

### 8.7 02:55 异常：XeFG 分配失败 + 渲染卡 VRAM 高

- 02:55 日志 38 条 `xefg error: Failed to allocate memory for a copy of BACKBUFFER/DEPTH`，
  Present ~1 s，producer `frame_published` 冻结；`R3_vram_used=10.3 GB / budget=2.3 GB`。
- 02:39 正常跑：native median 24.9 ms（40 fps），部分窗 51 ms（~20 fps），GPU 94%；
  `loading_enters=0`，所以不是 P2 误触发。
- 处理：0.1.71 在 1X 模式 `SetEnabled(0)`，避免 XeFG 继续分配；重启游戏/consumer 释放
  VRAM；若关 consumer 仍 21 fps → 游戏 4K RT / VRAM 设置问题。

### 8.8 R69（0.1.72）：1X 链路审计

补齐 1X 下仍会继续的路径：prefetch/next-input、pf_hit upsample、producer request_mask、
fg_set_interp/dyn-mfg/quality SetEnabled。1X 现在：SetEnabled(0) + 无预取/无跨卡请求 +
无配对/tag/upsample/UI；退出时 SetEnabled(1) 并强制恢复 interp。

### 8.9 03:08 日志分析（0.1.72）与 R70 修复

- 该 run 是 `--run-sec 1200`（不是标准 df_94 120 s），只有 2 个 metrics 窗口；
- 启动即出现 8 条 XeFG BACKBUFFER/DEPTH 分配失败 + 65 条 1 s HITCH；
- `XeFG disabled (1X mode)` 在错误之后执行；之后 Present 仍 ~1 s → 设备/VRAM 已退化；
- `R3_vram_used 8.2–10.4 GB / budget 2.3 GB`，consumer `R22≈1.1 GB`；
- 0.1.73：首个 publication 前直接 1X，避免第一次 XeFG Present 分配；已退化状态需重启游戏。

### 8.10 03:13 日志分析（0.1.73）与 R71

- 标准 120 s；XeFG errors 8 条在 1X disable 之前，之后 73 次 1 s HITCH（pres=1000.3ms）；
- `R3_vram 6.2–8.2 GB / budget 11.3 GB` → 不是显存耗尽，是 init `SetEnabled(1)` 后
  无 producer 数据的分配失败；
- 0.1.74：init 先 `SetEnabled(0)`，`g_df_1x_mode=true`，首次发布后再启用 + 恢复 interp。

### 8.11 03:19 日志分析（0.1.74）与 R72

- init SetEnabled(0) 生效；但首个 publication 就启用 XeFG，`pair hits=0`、frame_published
  冻结，仍有 8 条分配错误 + 16 次 1 s HITCH；R3 10.4 GB/budget 2.3 GB；
- 0.1.75：1X 中继续配对，只有 verified pair 才退出 1X/启用 XeFG；进入 1X 重置 pair_ready。
