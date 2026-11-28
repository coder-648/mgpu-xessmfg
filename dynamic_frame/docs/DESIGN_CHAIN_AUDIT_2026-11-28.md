# 双卡 FG 链路数据审计：每个环节用的是不是正确的数据（2026-11-28）

> 目的：逐段核对"应该用什么数据"与"实际用了什么"，把结论落到**代码行 / 日志字段 /
> SDK 原文**三样证据上。凡是只能靠实验判定的，明确写成实验（V1–V3），不写成结论。
>
> 证据来源：`logs/collect_20261128_061740/25_probe_calib_20261128_061525.log`（120 s，k=3，
> 4x，限帧 50）、`third_party/xess/doc/xess_fg_developer_guide_english.md`、
> `third_party/xess/inc/xess_fg/xefg_swapchain.h`。

## 0. 结论表

| # | 环节 | 应该用的数据 | 实际用的（代码 / 日志） | 判定 |
|---|---|---|---|---|
| 1 | 颜色源 | 游戏最终画面（含超分、不含 UI） | WGC 抓 3840×2160 FP16 scRGB（`030_devices_capture_fg.inc:363`） | ✅ |
| 2 | 颜色转换 | BT.2020 + PQ → `R10G10B10A2` | 独立 convert pass（`140_frame.inc:941-946`），`P_colour` 0.16 ms | ✅ |
| 3 | 颜色空间 | 与 swapchain 一致（HDR10） | `SetColorSpace1(HDR10)` ok；`display mode … HDR10 active` | ✅ |
| 4 | 深度方向 | 反相（reversed-Z）声明 | `initFlags=0x1 (inverted_depth=1)`；`zn=0.020 zf=16777` | ✅ |
| 5 | 相机矩阵 | 游戏未加 jitter 的 view/proj | `proj=game view-to-clip view=camera camera=producer`（不自己算） | ✅ |
| 6 | 帧身份/配对 | 同一帧的 colour+MV+depth | slot + `seq12`/`ms12` 精确配对，`pair: exact`；marker repair 兜底 | ✅ |
| 7 | MV 值（单位/符号） | 屏幕空间像素、prev−cur | producer 发布 `MV.Scale=(1920,1080)`（uv）+ `prev-cur`；消费者原样转发 | ✅（值）/ ⚠️（网格，见 §1） |
| 8 | **MV/depth 网格 vs scale** | 两者必须一致地定义"像素" | **MV 标成 3840×2160，scale 仍是 1920** | ❌ **重点疑点，见 §1** |
| 9 | jitter | 与 MV 是否含 jitter 匹配 | 传 jitter=(−0.43…0.49)，`jittered_mv=0`（游戏声明未加 jitter） | ⚠️ 见 §2 |
| 10 | present_id | 每个 Present 一个、单调 | `SetPresentId(present_id)`，`xN=4.00` 稳定、无 gap | ✅ |
| 11 | 插值 rect | 有效画面区域 | `rect=3840x2160+0+0`（全屏，无 letterbox） | ✅ |
| 12 | HUDless/UI | 与 backbuffer 同尺寸同格式 | `hudless=0x0`（本条链没有 HUDless 平面 → UI 由游戏合成进 colour） | ✅（降级） |

---

## 1. 重点疑点：4K 的 MV 配 1080p 的 scale（差 2×）

### 1.1 我们现在做了什么

```text
producer ：游戏渲染 1920x1080，DLSS-G 的 MV.Scale = (1920, 1080)（uv → 1080p 像素）
consumer ：--upsample 把 MV+depth 重建成 3840x2160（= 捕获/输出尺寸，g_full_w/h）
tag       ：xefg-in: mv=3840x2160 depth=3840x2160 … mvscale=(1920.000, 1080.000)
             （upsample_joint.hlsl:56 只做加权平均，**MV 的数值不变**，仍是 uv）
```

### 1.2 SDK 怎么定义

```text
“Motion vectors specify the screen-space motion in pixels …”
“Low-res motion vectors are a texture at the resolution of the input to Super Sampling
 pass or TAAU, whereas high-res motion vectors are a texture at the target resolution.”
HIGH_RES_MV = “Deprecated. Setting this flag has no effect.”
```

⇒ 低/高分辨率**不能靠 flag 声明**，库只能从 **tag 的 `resourceSize`** 推断 MV 网格，
再用 `motionVectorScale` 把纹素值换成像素。于是两种读法：

| 读法 | 换算 | 结果 |
|---|---|---|
| A：网格 = resourceSize（本文认为更可能，因为 flag 已废弃） | `uv × 1920 / 3840` | **半个正确运动** |
| B：网格 = backbuffer/2（库内部固定假设低分辨率 = 输出的一半） | `uv × 1920 / 1920` | 正确 |

**如果 A 成立**，每个插出来的帧都只走到真实位移的一半，表现是：

- 静止/慢速画面：完全看不出（0 的 2 倍还是 0）；
- 快速平移：移动物体的插值帧滞后 → **拖尾/双影**，且 4x 比 2x 更明显（插 3 张，越排后越偏）；
- 边缘、HUD、粒子上尤其明显（本来就靠 MV 纠错）。

### 1.2.1 一个必须先纠正的前提：`--upsample` 现在不是"可以关"的

```text
[lock] MV 1920x1080 and depth 1280x720 differ - the reconstruction pass is forced ON
       so both reach one size before tagging (XeFG requires it)
[lock] --upsample: switched ON automatically (the two streams differ)
[lock] WARNING: --no-upsample with mismatched MV/depth sizes - XeFG will refuse the frame
```

代码在 `060_frame_io.inc:572` 强制打开它：SDK 要求 "motion vectors and depth have the same
`resourceSize`"，而这个游戏的 MV 是 1080p、深度是 720p。所以**能选的只有重建目标**，
不是"开/关"：

| 目标 | MV/depth 标签尺寸 | scale 1920 的含义 |
|---|---|---|
| `output`（现行默认） | 3840x2160 | 与网格差 2x（本文疑点） |
| `render`（`--up-target render`） | 1920x1080 | 与网格一致 = SDK 的 low-res 类 |

也就是说 `df_27` 是"OptiScaler 那种 1080p MV"在本机**唯一可行的等价配置**：
MV 与 depth 都标成 1080p，scale 1920，网格与 scale 一致。

### 1.3 为什么以前没被发现（也不该被"结论"掩盖）

`080_warp_upsample.inc:426` 记着：**2026-11-25 试过"只用渲染网格"的版本，被回退了** ——
但当时是连同 `StreamPercent=100/100` 一起改的，**两个变量同时动**，所以那次回退不能证明
4K 网格是对的。这正是本次审计要单独做 A/B 的原因。

### 1.4 判定方法（`df_27_up_render.bat`，零代码改动）

```text
df_25 (现行)          MV/depth = 3840x2160，scale 1920
df_27 (--up-target render) MV/depth = 1920x1080，scale 1920   ← SDK 定义的 low-res 类
```

两组只差这一个 flag，其余（限帧 50、k、probe 节奏）完全相同。判据：

```text
数据：df_27 的日志必须是  reconstruction targets 1920x1080
                          xefg-in: mv=1920x1080 depth=1920x1080
眼睛：在**快速水平平移**（开车/转视角）处看移动物体边缘：
      单影 + 边缘干净          → 这一组的运动是对的
      拖尾、双边缘、越排后越偏  → 这一组的运动是被压缩的
```

顺带一个可量化的旁证：`--up-target render` 还能省掉 4K MV/depth 的写入带宽
（3840×2160×(4+4) B ≈ 66 MB/帧 → 1080p 的 1/4）。如果画质一样，选它是**既对又省**。

---

### 1.5 结论（2026-11-28 07:34，df_33 真机）：网格不是伪影来源，但 1080p 仍然更划算

第一次真正生效的 1080p 对比（`df_33`：`reconstruction targets 1920x1080`、
`xefg-in: mv=1920x1080 depth=1920x1080`）：

| | T1（4K 标签，Q=2） | df_33（1080p 标签，Q=1） |
|---|---|---|
| hold3 | 95.9% | **98.4%** |
| alt/1k | 54 | **20** |
| 消费卡显存 | 1510 MB | **1412 MB（−98 MB）** |
| `xN` / ERR_OTHER / HITCH | 3.00 / 1 / 3 | 3.00 / 2 / 3 |
| **物体边缘伪影** | 一样 | **一样** |

**用户的判断（本机实测）**：两组边缘伪影**完全没有区别**，那个伪影是 XeFG 模型本身的问题。

⇒ 于是审计 §1.2 的两种读法里，**B 成立**（库不按 `resourceSize` 推断网格，或两种网格它都能
正确处理），"运动被压一半"的假设**证伪**。这也解释了为什么之前 4K 标签能正常工作。

但 1080p 标签仍然应当保留，因为它有三个**不依赖伪影**的好处：

1. 消费卡显存 −98 MB（4K MV 33 MB + 4K depth 66 MB 的一半）；
2. 重建 pass 的写带宽降到 1/4；
3. 这一组里 `hold3 98.4% / alt 20` 都比 T1 好（注意：df_33 同时开了 `--df-queue 1`，
   两者的贡献无法分离；但没有任何一项变差）。

**遗留**：伪影本身（边缘）不再是数据面问题，属于 XeFG 模型能力。若仍要压它，可选方向是
`--df-quality-cap 2`（少插一张）或降低内容率，二者都要与"平滑度"权衡 —— 记录在案，不列入
本轮改动。

## 2. 疑点 2：jitter 与 `JITTERED_MV` 的配对

```text
日志：jitter=(0.4937, 0.0417)        ← 每帧传进去的相机 jitter
      initFlags=0x1 (… jittered_mv=0 …)  ← 没有声明"MV 已含 jitter"
```

SDK 的两个字段是**配对使用**的：

- `jitterOffsetX/Y`：本帧投影用的 jitter（`[-0.5,0.5]`）；
- `JITTERED_MV`："motion vectors are **not un-jittered**"，即 MV 里已经烤进了 jitter，
  库要自己减掉。

四种组合里有两种是自相矛盾的：

| jitter 传入 | JITTERED_MV | 含义 |
|---|---|---|
| ≠0 | 置位 | MV 含 jitter → 库减掉 ✓ |
| ≠0 | 不置位 | **我们现在**：MV 不含 jitter、投影 jittered → 库自己补 ✓（前提是声明为真） |
| =0 | 不置位 | 库忽略 jitter，但 MV 里其实有 → 每帧 ±0.5 px 误差 |
| =0 | 置位 | 自相矛盾 |

所以**我们现在这一组是自洽的，前提是游戏的 `MVJittered=false` 声明为真**。
`A2` 的规则是"声明优先"，所以代码没错；要验证的是声明本身。

**怎么验（V2，5 分钟，需要一次 `--dump`）**：静止画面（不移动镜头）连抓两帧，看 MV 的
均值。如果 MV 含 jitter，静止画面里 MV 会呈现**逐帧交替的 ±0.5 px**（Halton 序列），
均值不为 0；如果 MV 干净，静止画面 MV ≈ 0。`tests/metrics_mv_quality` 已经有读 dump 的工具。

---

## 3. 疑点 3：深度为什么是 1280×720

```text
日志：MV 1920x1080, depth 1280x720 (stream size)
      --upsample: joint MV/depth reconstruction ready (depth K=200)
      重建后两者都是 3840x2160（或 1080p，取决于 §1 的选择）
```

720p 深度是**游戏发布的**（DLSS-G 的深度可以低于渲染分辨率，NV 允许），我们只是透传 +
重建。SDK 只要求 "motion vectors and depth have the same resourceSize" —— 我们满足了。
720p→4K 是 3× 且深度是**低频**信号，重建 pass 用"深度引导的 2×2 加权 + 深度取最近赢家"
（`upsample_joint.hlsl:58-70`），不会把前景深度平均到背景上。**判定：可接受，无改动。**

---

## 4. 已确认正确的部分（附证据）

1. **颜色**：WGC 抓的是游戏**已经过超分**的最终画面（3840×2160），因此 jitter 在颜色里
   已经被解析掉 —— 但 MV 是在**jittered 渲染**上算的（这是为什么 jitter 必须传，见 §2）。
2. **相机**：`proj=game view-to-clip`、`view=camera`、`camera=producer` —— 三个来源都来自
   游戏自己的相机，不是我们用 `--fg-fov` 猜的（fov 是从矩阵反解出来的 51.01°，与游戏一致）。
3. **配对**：`pair: exact`，且 `marker repair: ON`；`T2_slot_age_max` 恒为 15（环深 16）——
   槽没有积压到溢出。
4. **present_id**：`xN=4.00` 在整个稳态里没有跳变（`F_xn_miss` 只在启动时为 1）。
5. **rect**：`3840x2160+0+0`，与 backbuffer 同尺寸 —— letterbox 场景才会不同。
6. **mv_scale 逐帧取**（`140_frame.inc:1803` 从 `frames[slot].mv_scale_x`），不是全局常量，
   所以换档/换场景时不会用旧值。

---

## 5. 实验清单

| # | 实验 | 脚本 | 成本 | 判定 |
|---|---|---|---|---|
| **V1** | **MV/depth 网格 A/B**（本文最重要的一条） | `df_25` vs `df_27_up_render` | 2×2 min | §1.4：日志尺寸 + 快速平移处的边缘是单影还是拖尾 |
| V2 | jitter 声明是否为真 | `--dump` 静止画面两帧 | 5 min | MV 均值 ≈0 → 声明为真；逐帧交替 ±0.5 px → 声明是错的，要加 `--fg-jittered-mv` |
| V3 | 4x 是否放大 §1 的误差 | `df_27` 再跑一次 `--df-quality-cap 2`（2x）对比 | 2 min | 若 4x 的拖尾明显比 2x 重，就与"运动被压缩"的机制吻合 |

**顺序**：V1 → 若 V1 判出"现行是错的"，V3 就变成必然（k 越大越糟）；V2 独立，随时可做。

---

## 6. 本轮为审计增加的代码

```text
--up-target render|output   （060_frame_io.inc 声明、160_main.inc 解析、080 里选目标）
                            默认 output = 现行行为，一行不改
日志                        --upsample: ON - … to the game render size / capture/output size
                            （原来注释写"render size"、代码用 capture size，审计时对齐了）
脚本                        df_27_up_render.bat（V1 的第二组）
```


### 7.4 第五轮 T6 把三个根因一次暴露（2026-11-28 07:23，全部已修）

限帧 60 → 45 之后 k 停在 2（34 个窗口），I_game 22.1 = 45 fps，即 2×45 = 90 Hz 内容落在
120 Hz 面板上（每秒 30 个 vblank 没有新帧）。链路上三个门依次把"升 k"挡住了：

| # | 门 | 为什么在 T6 里挡住 | 修法 |
|---|---|---|---|
| 1 | `probe_gate = pinned>=3` | 45 fps 输入 < 60/s 消费 → pending 掉到 0–1 → pinned 恒 0 → **校准永久不再刷新**（整场只剩 1 次） | `pinned>=3 || !probe_fresh`（过期必须允许刷新） |
| 2 | `we_limit = pinned>=3` | 把"队列在目标深度"当成"我们在限流"；k=2 时目标=游戏能力，队列自然在目标深度 | 速率判据：`probe_f_free × cur > C × 1.02` |
| 3 | `cost_limited` / A11 守卫 | 用 `g_ms_total`（含 Present 与 credit 等待）→ 健康 3x 读到 97%，`out_cap` 113 < 117.6 → 判"成本受限"，拒绝升 k | 换 `g_ms_work+colour+inputs+fg+xell`，不再重复加 `g_ms_present` |

第 3 条是同一个口径错误的**第三次**出现（前两次是 `df_solver` 的 `c_out` 与 A11 的假告警，
§7.20 已记）。这次的教训：**`g_ms_total` 永远不能当成本用**，它含的等待正是我们自己在节流
造成的；要判"每个输出多贵"只能用非阻塞分量，真正的答案要等 V3 的 GPU 时间。

修完链路应当是：k=2 → 每 15/30 s 一定有新校准（门 1）→ 若游戏只能到 45，`we_are_the_limiter`
为假（门 2 不再误挡）→ `own_cost_per_output` ≈ 0.2 ms，成本守卫不触发（门 3）→ `out_now = 45×2 = 90
< 108` → 升到 k=3。

### 7.5 第 2 步落地（2026-11-28）：决策换成闭式三选一

`df_control_tick` 里原来的"探针分支 / 中位数分支 + 死区 + 单步限幅"整块被替换成一次求解：

```text
f_cap = min(f_cpu, 1000/c_in_p95)        f_cpu 只来自校准；没有校准且我们不在限流 → 中位数下界
k     = ceil(R / f_cap)  clamp [2, kmax]
beat-first（--df-beat-max N）：允许 floor(R/f)，条件 repeats = R − k·f ≤ N
连 kmax 都撑不住           ：打 "df cap: 120 Hz is unreachable here" 并保持 kmax
A11（单个输出 > 一个 vblank）：保持当前 k（口径已是 c_own_ms）
```

| 删掉的 | 为什么 |
|---|---|
| 单步限幅（DF-INV-6） | 当初为压 3<->4 震荡；根因是拿被自己回压塑形的中位数当 f_cpu，现在 f_cpu 只来自校准 |
| 0.90 死区、中位数升/降 k | 同一根因；输入正确时它只拖慢收敛（T6 实测 60->45 花了一分多钟） |
| 探针/中位数两条分支 | 合并成一条：只有 `f_cap` 的来源不同，日志里打出来（`df solve: f_cap=… (probe/gpu_p95/median)`） |
| 重复加 `g_ms_present` | 同一口径错误的第四次；`own_cost_per_output` 已统一 |

| 保留的 | 理由 |
|---|---|
| 3 s 驻留 | 唯一剩下的防抖动安全网；T6 里它已不是收敛瓶颈（爬升发生在驻留之外） |
| A11 | 安全网，口径已修，实测不再误触发 |
| `--df-beat-max` | 目标函数里那个"节流 vs 重复"的产品开关 |

**新增的约束**：渲染卡容量（`c_in_p95`，R 组 p95 口径）第一次进了决策 —— 这正是
`DESIGN_RENDER_SIDE` 里 `f_cap = min(1/c_in, f_cpu)` 的落地。`c_in_p95` 由 013 写入
`g_rs_c_in_p95_ms`，PDH 无样本时清 0（控制器当它不存在）。

**等价性证据**（`tests/df_solver` F3，Linux 可跑）：`f_cpu` 25..70 扫 91 个点，新旧规则
给出**完全相同**的 k；当渲染卡成为约束时新规则只会更保守（`c_in=30 ms`：旧规则选 k=2 让
`L_r=1.8` 过载，新规则选 k=4、`L_r=0.90`）。

---

# 第二部分：控制逻辑用的是不是正确的量（2026-11-28）

> 前面的 12 项是**数据面**；这一部分是**控制面**：C4 决策、presenter tick、credit 各自读的量。
> 另外回答一个用户直接提出的问题：**XeFG 内部是不是也有一套控制算法在跑？**

## 7. 控制面逐项核对

| # | 量 | 谁用 | 定义 / 来源 | 判定 |
|---|---|---|---|---|
| C1 | `c_hz` | k 的裁定 | `g_refresh_hz`（显示模式 120） | ✅ |
| C2 | `f_est` | 无 probe 时的升/降 | `1000/game_median_ms()`（游戏 present 时钟） | ⚠️ 被我们塑形过，只在无 probe 时用（见 C2 说明） |
| C3 | `probe_f_free` | 有 probe 时的 k | `Δpub_seq / Δt`，credit 放开 350 ms | ✅（用**发布计数**而不是我们接受的帧，这点是对的） |
| C4 | `pending` | `pinned` → `we_limit` | `pub_seq − presented_seq` | ❌ **恒在 4–5，永远 ≥ queue_target=2**（见 §7.2） |
| C5 | `g_ms_total` | A11 / cost guard | 整批 run_frame 的墙钟 | ❌ 含 Present 与 credit 等待（`§7.20` 已记，`L_c` 会虚高 10–45×） |
| C6 | tick | presenter | `k × refresh_ms()`，自由运行的墙钟 | ⚠️ 与显示/ pacer 无相位锁（见 §8） |
| C7 | `frameRenderTime` | 喂给 XeFG 的 pacer | `--fg-rt-mode auto`：稳态 quant(=25 ms)，速率变化时 raw | ⚠️ 稳态正确；变化瞬间会喂 33.3 ms 给一个 25 ms 的 tick |
| C8 | `I_intent_hz` | probe 触发 | 游戏声明的目标帧率 | ✅（本机为 0，游戏没声明） |

### 7.1 结论：C4 决策依赖的量只有 C3 是干净的

稳态下真正驱动 k 的是 C3（probe），其余都是兜底。**问题在于兜底链路是死的**（§7.2）。

### 7.2 `pinned` / `we_limit` 恒为真 —— 中位数分支的"升 k"是死代码

```text
pinned = (pending >= g_df_queue) 连续 3 tick  → we_limit = pinned >= 3
实测 pending 4–5，而 g_df_queue = 2        → pinned 永远 ≥ 3 → we_limit 永远 true
升 k 的条件：cur < kmax && !cost_limited && !throttled && !we_limit && out_now < C*0.90
                                                        ^^^^^^^^^ 恒 false
```

为什么 `pending` 不是 2：生产端的信用是 **token bucket 按速率 `C/k` 发牌**（`producer.cpp:5112` 起），
槽深只作诊断与溢出保护 —— **它根本不把 pending 控到 queue_target**。于是 `pinned` 这个
"我们是不是在限流"的代理量，从 token bucket 上线那天起就失效了。

### 7.3 因此 1b 引入了一个"永久卡在 2x"的状态（已修）

```text
probe 只在 cur > 2 时打开
  → k 掉到 2 后 probe 不再打开
  → probe 45 s（周期+15 s）后过期
  → 落回中位数分支，而那里 we_limit 恒 true → 升不上去
  → 场景变重（f_cpu 50→45）时仍停在 k=2，只能欠供（beat）
```

**已修**（`160_main.inc:1902`）：probe 的条件从 `cur > 2` 改成 `cur >= 2`。
逻辑上更对：k=2 时我们本来就没在限流，放开 350 ms 测到的正是游戏真实速率 ——
那恰好是决策最需要的数。修完链路变成：k=2 → 每 30 s 仍在校准 → 场景变重会被发现并升 k。

---

## 8. XeFG 内部确实有一套控制算法（用户问题的直接答案）

SDK 原文（`xess_fg_developer_guide_english.md:149-153`）：

```text
“This proxy swap chain produces additional frames and **paces presentation** to ensure that
 generated and application-rendered frames appear on the screen at the right time.
 On Intel GPUs, the pacing is performed by the Intel Graphics Driver.
 On GPUs from other vendors, the pacing is handled by a **high-priority background thread**
 that submits presents to an **internally-managed high-priority direct queue**.”
```

我们在 AMD 卡上，所以走的是**第二条**：libxess_fg 里有一个高优先级线程 + 它自己的 direct queue，
**由它决定 k 张图各自什么时候真正上屏**。我们喂给它的唯一“计划”是 `frameRenderTime`
（`040_cadence.inc:500` 的注释也是这么理解的）。

### 8.1 于是链路上有两个 pacing 环

| | 谁 | 决定什么 | 时钟 |
|---|---|---|---|
| 环 A | 我们的 presenter tick（`k × V`） | 我们**什么时候调 Present**（每 k 个 vblank 一次） | 自由运行的墙钟 |
| 环 B | XeFG 的 pacer 线程 | k 张图**各自什么时候上屏** | 显示器的 vblank / 它自己的计划 |

两者只有在 `我们的 tick == frameRenderTime == 真实显示节拍` 时才一致。实测：

```text
稳态：  tick 25.03 ms，frameRenderTime quant = 25.0 ms（3 vblanks，差 0.00 vb）→ hold 3vb 97.9%
变化瞬间：log "input rate is moving (median 33.3 vs 25.0 ms, 0.99 vblanks apart) -> feeding raw"
          → 给一个 25 ms 的 tick 喂了 33.3 ms 的计划（差整整 1 vblank）
```

这就是那 2.1%（2vb/4vb）残余的结构性来源：**不是 credit 的抖动，是两个 pacer 对不齐**。
`--df-vblank`（tick 锚到 `DwmFlush`）就是为这件事准备的开关，目前默认关。

### 8.2 我们能控的三个旋钮（其余在库里）

| 旋钮 | 我们怎么用 | 影响 |
|---|---|---|
| `frameRenderTime` | `--fg-rt-mode auto`（稳态 quant、变化 raw） | 直接决定 pacer 的计划；`raw` 在速率变化时**多给 1 vblank** |
| XeLL sleep mode | `xellSetSleepMode(bLowLatencyMode=1, minimumIntervalUs=0)` | 低延迟模式；`P_xell` 实测 0.02–1.4 ms |
| 我们调 Present 的节奏 | tick = k·V（`--df-presenter`） | pacer 的上游；**它是我们唯一能“告诉” pacer 的部分** |

**不能控的**：pacer 线程的优先级/队列、它内部的 k 张排布、`GetLastPresentStatus` 之类状态
（只读）。所以“关掉 XeFG 的 pacing”这条路不存在；能做的只有**别跟它对着干**。

### 8.3 由此得到两条可执行的改进

1. **让 tick 跟显示对齐**（`--df-vblank`）：现在 tick 是墙钟，长时间会相对 vblank 滑相位；
   hold 97.9% 而不是 100% 就是它的指纹。下一步把这组做 A/B（`DF_EXTRA=--df-vblank`，2 分钟）。
2. **别在速率变化瞬间喂 raw**：`rt_quant` 的 spike 分支是为“单帧迟到”设计的，但 `auto` 模式在
   `game_rate_moving()` 时切 `raw`，会把 33.3 ms 喂给 25 ms 的 tick。要么把 `raw` 限制在
   `|median − plan| < 1 vblank`，要么干脆只在变化结束后才更新（滞回）。

---

## 9. 本轮为控制面审计改的代码

```text
160_main.inc:1902   probe 条件 cur > 2 → cur >= 2（修“永久卡 2x”，附推导注释）
```
