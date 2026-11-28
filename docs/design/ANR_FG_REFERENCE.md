# ANR（Apex Neural Rendering）的 FG 实现审阅：可借鉴点与 dynamic_frame 的落点

> 审阅对象：`third_party/ANR-main`（`README.md`、`record/README.md`、`record/FORMAT.md`、
> `record/capture/{README.md,capture.cpp,nr_record.ini}`、`record/replay/{README.md,ngx_generator.cpp,replay_io.h,nr_replay.cpp}`、
> `record/{recorder.h,record_pack.slang}`、`renderer/clips/*`）。
> 对照实现：`dynamic_frame/`（`faker_fg/provider.cpp`、`producer/producer.cpp`、`modules/140_frame.inc`、
> `modules/160_main.inc`）。
>
> **先说清楚一件事**：ANR 的神经网络 FG 本体不在开源仓库里（`README.md:15` "Source code: coming soon"）。
> 仓库里可审的是它**围绕 FG 的三层外围**，而这恰好是我们最缺的东西：
>
> 1. `record/capture/capture.cpp` —— 一个**冒充 DLSS-G provider 的完整实现**（`nvngx_dlssg.dll`），
>    包含 NGX 全部导出、参数集、`MultiFrameCount/Index` 循环、`OutputReal/OutputDisableInterpolation`
>    降级、以及"一次真实帧一遍 GPU pass"的记录器接入；
> 2. `record/replay/ngx_generator.cpp` + `nr_replay.cpp` —— 一个**严格的 DLSS-G host 调用循环**
>    （每生成帧一次 `EvaluateFeature`、reset 语义、输出格式/状态）；
> 3. `record/{recorder.h,recorder.cpp}` + `FORMAT.md` —— **逐帧无等待**的传输纪律：环形槽、
>    独立 copy queue、低优先级 worker、"落后就丢帧并标 gap"。
>
> 结论先行：**它不给控制律**（仓库里没有任何 pacer / vblank / k 控制器 / Reflex，见 §9），
> 但给了三样比控制律更硬的东西：① DLSS-G 输入契约的**完整字段清单与语义**（我们现在漏读一半，
> §2）；② "一次真实帧 = count 次 Evaluate + 一个 reset 状态"的**确定性时序**（§3）；
> ③ 三条**降级规则**（bypass 只出真实帧而不清历史、丢帧即标 discontinuity、hudless 可能晚一帧要
> 检测并补偿，§4/§5/§6）。外加一个可直接修我们 P1/P2 的**测速定义**（§7）。
>
> ⚠️ **§10 的排期是初版判定，已被 §14 的架构适配性复核取代**：P0-1 要按
> "免费元数据 / 副卡不改 pass / 只能 gate"分三类；P0-3 **撤销**（`pub_qpc` 同样被
> 我们自己的回压塑形）；P0-2 降级并跟随 color-in-slot 迁移；只有 P0-4 原样保留。

## 0. 一句话

> ANR 证明了单卡 FG 的正确形态是 **"一个真实帧 = 一条记录（颜色/MV/depth/UI 同槽）+ 一串
> count 次生成调用 + 一个显式的 discontinuity 状态"**；我们现在的配对问题，本质上是把这个
> 记录拆成了两个异步源。控制律仍要自己写，但输入语义、降级语义、测速语义可以直接抄。

---

## 1. ANR 的 FG 路径长什么样（端到端）

```text
【在线：游戏进程内，单卡，游戏唯一 swapchain】
  游戏 Present 前
    DLSSG EvaluateFeature(index=i, count=n, reset, 6 张纹理, 参数…)
        │  capture.cpp:961  Evaluate()
        ├─ index<=1 → RealFrame()：本真实帧的 6 张纹理 → 记录器（capture.cpp:734）
        │              recorder->Frame(list, n, inputs)       ← 游戏自己的 command list
        │                  一个 compute pass 把 6 张纹理编码进 GPU ring 槽
        │                  独立 copy queue + 低于 normal 的 worker 线程搬运/压缩
        │                  ring 满 → 丢真实帧，下一帧标 gap（record/README.md:22-27）
        └─ 不录制时：forward 到另一个 DLSS-G，或 Bypass()
                        OutputDisableInterpolation=1 + 把 backbuffer 拷进 OutputReal
                        → “只出真实帧”，但 feature/历史还在（capture.cpp:830）

【离线：nr-replay】
  recording → 上传纹理 → Create(setup) → 每个真实帧 n-1 次 Evaluate → 读回
                ngx_generator.cpp:220  ← 这就是一个“理想 host”的调用循环
                reset=1 在段首/丢帧之后（replay/README.md:36）
                输出 fps = 干净间隔中位数 × 每真实帧输出数，2% 内取整（replay_io.h:138）
```

映射到我们的三层：

| ANR | dynamic_frame | 关系 |
|---|---|---|
| `nvngx_dlssg.dll` 记录器（`capture.cpp`） | `faker_fg/`（DLSSG 车道 + provider） | **同形态**：都在游戏 Present 路径里冒充 DLSS-G provider；它是我们的"参考前端" |
| 记录器的 ring + copy queue + worker | `producer/`（MV/depth/UI 跨卡槽） | 同形态；它的纪律比我们更严（§5） |
| `nr-replay` 的 NGX host 循环 | consumer 的 XeFG tag/present | 它不是 consumer，但它定义了"输入侧应该长什么样" |
| `record.json` / `frames.idx` 的 `dropped` 标记 | 我们的 `pub_seq` 跳变 / `df_slot_drop` | 它有**显式 discontinuity**，我们没有（§5.3） |

**最重要的一条结构差异**：ANR 把 6 个 role 放在**同一条记录、同一个槽**里（`FORMAT.md:173`
"The slot"），所以它**根本不需要配对**——不存在"颜色晚到 / MV 早到"这回事。
`dynamic_frame` 现在的四角 marker 精确配对（`modules/115_marker.inc:1-18`，实测 99.8%）
是在**弥补"记录被拆成 WGC 颜色 + producer MV/depth 两路"**。这和 `问题和描述.md`
"从代码中彻底移除 wgc，改用 color 替代" 的方向一致：**配对能力是拆分带来的成本，
不是 FG 的固有需求**。ANR 的存在是这条路线最强的旁证。

---

## 2. 契约：一个真实帧的完整输入（我们漏了什么）

`capture.cpp:443-482` 的 `PARAMETERS[]` 是**DLSS-G host 可能 set 的全部字段**的清单
（`record.json.parameters` 原样落盘，`nr-record params` 可按名字读回）。按组对比我们：

| 组 | ANR 字段（`PARAMETERS[]`） | dynamic_frame 现状 | 结论 |
|---|---|---|---|
| 尺寸/格式 | `Width/Height/BackbufferFormat/InternalWidth/InternalHeight/DynamicResolution` | 有（`provider.cpp`） | 够 |
| 6 个 role | `Backbuffer/HUDLess/UI/UIAlpha/Depth/MVecs` | 有（`provider.cpp:119-120` 等） | 够 |
| **每个 role 的 subrect** | `*SubrectBaseX/Y`、`*SubrectWidth/Height`（backbuffer/hudless/ui/depth/mvecs/output） | **无**（grep 无 `SubrectBaseX`） | **P1**：分屏/画中画/动态分辨率的 title 会喂进"整张纹理"，我们按 whole texture 处理 → 边界错 |
| 相机标量 | `CameraNear/Far/FOV/AspectRatio/PinholeOffsetX/Y` | 有 near/far/fov/aspect；**无 PinholeOffset** | P2 |
| 相机基 | `CameraPos/Up/Right/Fwd` 各 3 | 有 | 够 |
| 4 个矩阵 | `CameraViewToClip/ClipToCameraView/ClipToPrevClip/PrevClipToClip`（+`ClipToLensClip`） | 有 view_to_clip / clip_to_prev / prev_clip | 够（`ClipToCameraView`、`ClipToLensClip` 未用） |
| 语义布尔 | `DepthInverted`、`MvecJittered`、**`MvecDilated`**、**`OrthoProjection`**、**`InvertXAxis/InvertYAxis`**、`CameraMotionIncluded`、**`NotRenderingGameFrames`**、**`MenuDetectionEnabled`**、**`EvalFlags`** | 只有 inverted/jittered/camera-motion；其余**无** | **P0/P1**，见下 |
| 数值语义 | **`MvecInvalidValue`**、**`LinearizedDepth_Scale/NearFarPartition`**、**`MinRelativeLinearDepthObjectSeparation`** | **全无** | **P0**（`MvecInvalidValue`）/ P2 |
| 资源稳定性 | **`ResourceAlwaysProvided_Flags`**、**`ResourceNeverProvided_Flags`** | **无** | P1：用它判断"这一帧的 MV 是否可信"，比现在靠 `valid_w/h` + quirks 猜更准 |
| 节奏/身份 | **`TargetFrameRate`**、`FullscreenMode`、**`BackbufferFrameID`**、`MultiFrameCount/MultiFrameIndex/MultiFrameCountMax` | 只有 MultiFrameCount（`provider.cpp:184`）与 frame_key（`mgpu_shared.h:511`） | **P0**：`TargetFrameRate` 是游戏**自己声明的目标帧率**，是 `f_est` 最好的先验（§7） |

具体几处必须点名的缺口：

1. **`MvecJittered` 我们是从 ini 读的，不是从参数读的。**
   `provider.cpp:154` 用 `cfg().mv_jittered`；而 ANR 记录的是 `DLSSG.MvecJittered`
   （`capture.cpp:460`）。游戏自己声明"MV 里还带着 jitter"时我们必须跟着翻位，
   否则 XeFG 的 `XEFG_SWAPCHAIN_INIT_FLAG_JITTERED_MV`（`backend_xefg.cpp:1077`）是错的。
2. **`MvecDilated` / `Mv3D` 的协议位是空转的。**
   `include/mgpu_shared.h:172-173` 定义了 `kInputFlagMvDilated` / `kInputFlagMv3D`，
   全仓 grep **没有任何一处写或读**。ANR 明确记录 `DLSSG.MvecDilated`（`capture.cpp:460`）。
   已膨胀的 MV 再被 XeFG 当稀疏 MV 用，会在细物体边缘出错。
3. **`MvecInvalidValue` 完全没读。** 大量 title 用 `0xFFFF`（或 `-65536`）标记"该像素无运动"；
   XeFG 会把它当成巨大位移。ANR 把它当一等参数存盘（`capture.cpp:459`，`ngx_generator.cpp:50`）。
4. **`OrthoProjection` / `InvertXAxis/Y` 没读。** 正交相机（UI/2D/等距游戏）和翻转轴
   直接改变投影与 UV 约定；我们目前一律按透视、按未翻转处理。
5. **`ResourceAlways/NeverProvided_Flags` 没读。** 这是 host 告诉 provider
   "哪些纹理每帧都会给 / 哪些永远不会给"的**显式契约**；有它就不必用
   `025_input_quirks.inc` 里的 per-game 猜测（`IgnoreTagsWithoutHudlessForFG`、
   `CyberpunkHudlessState`）来救火。

> 资源状态契约（`capture.cpp:432-440`）也值得抄进注释/断言：**backbuffer 是
> `NON_PIXEL_SHADER_RESOURCE`，hudless/ui/depth/motion 是 `COPY_DEST`，三个 output 是
> `UNORDERED_ACCESS`**。这是 Streamline 交给 DLSS-G 的状态，也是我们自己 producer
> 拷贝前必须看到的那个状态；把它写死成契约，比"某游戏在某版本是 UAV"的口口相传可靠。

---

## 3. 时序：一次真实帧 = count 次 Evaluate（照抄到控制层）

ANR 的 host 循环（`replay/README.md:33-38`、`ngx_generator.cpp:220-273`）：

```text
每个真实帧：
  for i in 1..count:                       # count = multiplier-1 = 本帧要生成的张数
      Reset           = (段首 or 上一帧被丢) ? 1 : 游戏本帧声明的 reset
      MultiFrameCount = count
      MultiFrameIndex = i
      OutputInterpolated = outputs[i-1]
      OutputReal         = outputs[real]
      EvaluateFeature(list, handle, params)
```

四条可直接落地的规则：

1. **`MultiFrameCountMax` 必须从 provider 协商，不能假设 3。**
   `ngx_generator.cpp:167-196` 先 `GetCapabilityParameters` 再读 `MultiFrameCountMax`，
   超了就**报错拒绝**；`capture.cpp:1118` 在 `PopulateParameters_Impl` 里把它报出去。
   我们现在 `--interp 3` 硬开 4x（`HANDOFF §4.2`），k 上限来自 CLI 而不是能力查询。
   → **落点**：`faker_fg` 在 `PopulateParameters_Impl` 报 `MultiFrameCountMax`；
   consumer 的 `kmax` = `min(provider 能力, --interp+1, --df-quality-cap)`（`160_main.inc:1564-1565`），
   并在 k 变更时断言 `k-1 <= 能力`。
2. **`index` 是"这一帧 batch 内的第几张"，不是全局帧号。** 我们的 presenter 每次 tick 出一批 k 张，
   等价于一次 `count=k-1` 的批；所以 **k 只能在批边界变**（`DF-INV-6`），并且
   `frameRenderTime` 描述的是这一批的跨度（`DYNAMIC_FRAME_V2 §6.6`）。这一条我们是对的，
   ANR 从 host 侧给了同样的形状。
3. **Reset 只有两个来源**：段首 / 不连续。见 §5.3。
4. **同一真实帧被 Present 多次只记一次**：`capture.cpp:969` 只在 `index<=1` 时
   `RealFrame()`，之后的 index 不再记输入 —— 对应我们"同一 publication 被 Present 两次不重复发布"
   （`producer.cpp` 的 `df_is_new_source_frame`）。

---

## 4. 降级：ANR 的 bypass 就是"1X 但不清历史"

`capture.cpp:830-892` + `replay/README.md:26`：

```text
OutputDisableInterpolation = 1     → host 丢掉这一张生成帧
OutputReal = copy(backbuffer)      → 这张真实帧照样有合法输出
feature / 历史 / 会话全部保留        → 下一次 Evaluate 可以继续插值
```

这是"**降级为 1X 但不拆管线**"的标准做法，和我们的两种降级都相关：

| 我们的场景 | 现在的做法 | ANR 的启发 |
|---|---|---|
| pair miss / no_slot | 本帧不打 tag，直接上屏真实帧（`140_frame.inc:372`、`:1112`） | 等价于 bypass，**但 History 没被显式重置**；下一次带 `resetHistory=0` 打 tag 时，XeFG 用的是"上一个成功插值帧"的历史，中间隔了若干真实帧 → 残影 |
| presenter 无 ready（coast） | `g_reuse_frame` 复用上一组输入再打一次 tag（`160_main.inc:1833-1841`） | 复用**不清历史**是对的（`DF-INV-4`）；但复用**跨过了一个 discontinuity** 时应该 reset |

> 结论：**"不出生成帧"和"历史失效"是两件事，我们现在把它们混在一起了。**
> ANR 把它们拆开：`OutputDisableInterpolation` 管前者，`Reset` 管后者。
> 落点见 §10 的 P0-4 / P1-2。

---

## 5. 传输：ANR 记录器的纪律（我们已符合两条，缺第三条）

### 5.1 已符合的部分

| ANR 规则（`record/README.md:22-29`） | dynamic_frame |
|---|---|
| 一次真实帧只做**一遍 GPU pass**，跑在**游戏自己的 command list** 上 | ✅ `producer.cpp:496` 在 record 的 list 上 `CopyTextureRegion` |
| **独立 copy queue** 承接搬运，游戏 Present 不排在传输后面 | ✅ `producer.cpp:5234-5249`（`g_copy_active_q` + fence；注释："the game's present is never behind the transfer"） |
| **不在游戏线程上等待**（除显式回压） | ✅ 唯一的等待就是 `df_present_credit_wait`（`producer.cpp:4881`，spin 120µs → 事件） |
| 环深同为 **16 槽**（`MAX_SLOTS=16` vs `TransportSlots=16`） | ✅ 一致 |
| 成本标尺：4K 全套输入 **26 MB/帧 / 1.6 GB/s @60**，GPU pass **0.33 ms/帧**（RTX 5090），worker **8.9 ms CPU/帧**，600 帧 0 丢 | 我们的 6%/15% 预算可以按这个口径复核：**"一遍 pass + 独立搬运"是被实测过的形态**，不要再往游戏队列加第二次提交 |

### 5.2 缺的第一条：worker 优先级

`record/README.md:25` 明确 "Worker threads **below normal priority**" 负责拷贝/压缩。
我们 producer 的搬运在 copy queue 上（GPU 侧天然低干扰），但任何 CPU 侧的后处理
（哈希、统计、dump）都应该显式降优先级，否则会和游戏线程抢核，反过来污染 `f_est`。

### 5.3 缺的第二条（重要）：丢帧必须**显式标 discontinuity**

`record/README.md:26`：

> "If the GPU's packs or copies, or the disk, fall behind, the ring fills and **real frames are
> dropped; the next recorded frame marks the gap, and replays reset there**."

对应 `frames.idx` 的 `dropped` 字段（`FORMAT.md:158`："Real frames dropped right before it:
replays reset here"），以及 `nr_replay.cpp:36` 的 "Reset is 1 … after dropped frames"。

我们现在的等价物只有**推断**：

- consumer 侧：marker `no_slot` 连续 8 次才降级（`140_frame.inc:501`），
  单次 miss 靠 coast 兜；**没有任何字段告诉 consumer"producer 刚才跳了 N 个真实帧"**；
- producer 侧：`g_publish_skips` 只进日志（`producer.cpp:5288`），不进协议。

→ **落点**：producer 在"跳过当前真实帧 / 槽位不足"时，给下一次 publication 打一个
**显式的 discontinuity 序号**（`pub_seq` 与"真实帧序号"的差值就够，或者由 producer
自己置 `kInputFlagResetHistory`）。consumer 收到"跳了 ≥1 个真实帧"时**下一次打 tag 必须
`resetHistory=1`**，而不是等 8 次 miss。这比"猜"精确，也比"每次都 reset"保守。

> 这与 `DF-INV-4`（瞬时 miss 不 reset）不冲突：**瞬时 miss（颜色晚到、同一条记录还在）→ coast；
> producer 明确跳帧（记录不存在）→ reset。** 区别就在"有没有一条被跳过的记录"。

---

## 6. HUDless 可能晚一帧：一个可自动检测的具体 bug 类

`nr_replay.cpp:149-183` + `:460-472`：

> "some games' DLSS-G hosts copy it into the texture they pass **after** the call that passes it …
> it counts those whose HUD-less color is closer to the **previous** backbuffer than to their own."
> 判定：最多 12 个运动帧，**≥3 个运动帧且 2/3 投票**；命中后"每个真实帧改用**下一帧**记录的
> HUDless"，并跳过最后一帧。
>
> 后果（`nr_replay.cpp:460-462`）："**ANR FG generates from the HUD-less color**, so its frames
> would land **one real interval late**."

为什么这条对我们特别值钱：

- 我们**也用 HUDless 当生成/合成源**：stream 0 是 HUDless colour，stream 4 是
  "clean HUDless / patch payload"，consumer 拿它做 `UI unblend`（mode 4）和
  `HUDless patch`（mode 5）（`020_state_overlay.inc:479-500`、`060_frame_io.inc:1654`）。
- 如果 title 属于"hudless 晚一帧"这一类，我们的 unblend 就是**用上一帧的 UI 去减当前帧的颜色**
  → 移动 HUD 的边缘鬼影、patch 区域错位、`UiStats` 看起来正常但画质差。
  这类 bug 极难从日志看出，因为我们所有配对都 "exact" —— **HUDless 是在自己那一槽里晚的，
  marker 配对完全正确**。
- 我们已经有 `025_input_quirks.inc` 的 per-game 兜底（`CyberpunkHudlessState` 等），
  说明确实撞过 HUDless 相关的坑；但那是**按标题硬编码**，ANR 给的是**通用自动检测**。

**落点（P0-2）**：consumer 在成功配对的帧上，用已有的本地 colour 与 hudless
各取 8×8 个采样点算 MSE，比较 `hud(h) vs bb(h)` 与 `hud(h) vs bb(h-1)`（与 ANR 同判据），
前 12 个运动帧内 ≥2/3 就置 `hudless_late=1`；之后 pair 时把 hudless 的来源槽从 N 改成 N+1
（最后一帧不推流水）。日志一行：`df hudless: late=1 votes=8/10 replayed=next`。
成本可忽略（每帧 128 个 texel），而且这段逻辑与 WGC / color-in-slot 都无关。

---

## 7. 测速：ANR 的 fps 定义可以直接修 P1 / P2

> ⚠️ **本节的结论已被 §14.3 修正**：`pub_qpc` 是 **publish 时刻**，而信用等待是
> post-publish，所以 publish 间隔**同样被我们自己的回压塑形**，不能当输入速率。
> 本节保留作"ANR 口径"的原始记录；落地只取其中"排除跳号样本 + 中位数"作为
> L1 采样过滤器，替换信源的说法作废。

`replay_io.h:138-151`：

```text
取相邻真实帧的时间戳差，**只取中间没有丢帧的**；
取中位数；× 每真实帧的输出张数；
若与整数相差 ≤2%，取整数（60 / 30 / 120 而不是 59.6）。
```

对照我们的痛点（`HANDOFF §9.2 P1`、`§9.4`）：

- `game_median_ms()`（`140_frame.inc:145-157`）取的是**我们接受的帧**的中位数。
  回压恰好把输入钉在 `C/k`，所以这个中位数**测的是我们自己的 tick**，不是游戏的自由速率——
  这就是"60 档被永久锁在 k=3"的根因。
- C4.1 探针已经修对了方向：放开回压、用 `pub_seq` 增量 / 时间（`160_main.inc:1587-1592`）。
  但**默认路径（不探针）仍然用被塑形的 median**。

ANR 的口径给出三处可直接补的修正：

1. **主测速源换成 `pub_seq`/`pub_qpc` 的"干净间隔中位数"**。producer 已经每帧写
   `pub_qpc`（`DfSync` line 1，`HANDOFF §9.7`），consumer 只要保存上一批的
   `(pub_seq, pub_qpc)`，就能算"中间没有跳号的相邻发布间隔"，**天然排除回压塑形和丢帧**。
   `game_median_ms()` 降级成交叉校验（两者差 >15% 时只信 `pub_seq`）。
   → "游戏变快/变慢"在**默认路径**上就可见，不再必须依赖 `--df-probe`。
2. **整数吸附 + 双阈值**：`f_est` 先按 2% 吸附到整数，再参与 `k = ceil(C/f_est)`；
   k 的升降仍用现有的 5% / 1.03 滞回。这样 59.6 / 60.4 不再在 k=2/3 之间抖。
3. **`DLSSG.TargetFrameRate` 作为先验**：游戏自己声明目标帧率时（`capture.cpp:478`
   记录了它），它比任何测量都干净。`f_est = target>0 ? target : 测量值`，
   日志标 `src=target|pubqpc|median`。

> 三条加起来，`HANDOFF §9.8` 的"游戏运行中变快，k 不会自己降"在**默认路径上**
> 就有了出路，探针退化成二线校验而不是唯一出路。

---

## 8. 编码：参考帧差分（可选，非控制面）

`FORMAT.md:179-190`（Coding 3）允许每个纹理声明一个 `reference`，残差 = 自身 − 参考
（同格式同尺寸）；`capture.cpp:689-691` 里唯一的用法是：

```cpp
{"backbuffer", true, "hudless"}      // backbuffer 相对 hudless 编码
```

也就是 **`backbuffer − hudless = UI 层`**，几乎全 0，编码后极小。两点意义：

1. **如果要传 UI 层，这是无损且最省的形态**（我们现在的 UI 方案是
   "color+alpha / patch payload / synth"，见 `020_state_overlay.inc:479-500`）。
   ⚠️ 但要注意：**差分只能恢复颜色，恢复不了 alpha**——`UIAlpha` 是独立语义，
   不能由 `backbuffer − hudless` 推出。所以它只能当 "UI patch 的颜色残差"，
   不能替代 `UIAlpha`；如果 title 只给 UI 颜色不给 alpha，这条路径比现在的阈值/合成更准。
2. **depth 支持"相对参考编码"**（`REC_REFERENCE`，`record_pack.slang:69`；
   `recorder.h:46`）。跨卡 depth 现在是 150% 码率（`DYNAMIC_FRAME_V2 §2.2`），
   时间冗余差分是潜在的省带宽手段 —— 纯 P2，必须先 A/B 画质（深度误差会被联合重建放大）。

---

## 9. 不要照搬的部分

| ANR 的做法 | 为什么不能直接搬 |
|---|---|
| **没有 pacer / vblank / k 控制器 / Reflex / VRR** | 它是"游戏 Present 内、唯一 swapchain"的单卡形态，**节拍由游戏给**；我们的双卡 consumer 必须自己当唯一输出时钟（`DYNAMIC_FRAME_V2 §5/§7`）。控制律仍以 `DYNAMIC_CADENCE_ANY_CAP.md` / `DYNAMIC_FRAME_V2 §6` 为准 |
| 记录器"允许丢帧、允许 300 s、默认 bypass" | 那是**离线取证**语义；在线一帧都不能白丢，丢必须进协议（§5.3） |
| `reset=1` 在段首与**每次丢帧后** | 离线可以"一丢就 reset"；在线会变成"每次 hiccup 都清历史"，违反 `DF-INV-4`。要区分 §5.3 的两种不连续 |
| `MultiFrameCountMax` 默认报 5（`nr_record.ini` `max_generated=5`） | 那是记录器的**自报能力**（为了录到 6x）；我们的 kmax 必须来自真实 provider 能力 + `--df-quality-cap` |
| 相机缺省矩阵（near/far/fov/aspect 造透视、其余 identity，`ngx_generator.cpp:335-385`） | 只用于"回放一个没给相机的录制"。它可以当**我们缺相机时的兜底**（比 `--fg-fov` 猜更明确），但不能替代真实矩阵 |
| 渲染器里的 `offset_estimate` / `lockstep` / `pair_registry` | 那是**离线视频对齐/对比**工具（帧级互相关找 K），与在线配对无关；不要被 "pair" 这个词误导 |

---

## 10. 落到代码的清单（按优先级）

> ⚠️ **本节的 P0/P1/P2 排期已被 §14.6 取代**（下面是初版判定，保留以便对照差异）。
> 主要差异：P0-1 缩水为"免费元数据 + 副卡 compare + gate 三类"；P0-3 **撤销**
> （`pub_qpc` 同样被回压塑形），改为接线既有的 `J_eff`；P0-2 降级并拆成
> 检测/补偿两项，跟随 color-in-slot 迁移。

### P0（正确性 / 直接修已知问题）

| # | 改动 | 落点 | 验收 |
|---|---|---|---|
| P0-1 | 读全 DLSS-G 语义参数：`MvecInvalidValue`、`MvecDilated`、`MvecJittered`(**从参数**)、`OrthoProjection`、`InvertXAxis/Y`、`ResourceAlways/NeverProvided_Flags`、各 `*Subrect*`、`TargetFrameRate`、`BackbufferFrameID` | `faker_fg/provider.cpp:140-197`（现在只读 ~20 个）；置位已有但空转的 `kInputFlagMvDilated`/`Mv3D`（`include/mgpu_shared.h:172-173`） | 日志打印这一帧的"参数指纹"；MV 语义位与实际一致；无新增渲染卡 pass |
| P0-2 | HUDless 晚一帧自动检测 + 补偿（§6） | consumer 的 pair 成功路径（`modules/140_frame.inc:725` 附近） | 有该 bug 的 title 上 `hudless: late=1`，UI 边缘鬼影消失；无该 bug 的 title 不误判（`late=0`） |
| P0-3 | `f_est` 改用 `pub_qpc` 干净间隔中位数 + 2% 整数吸附 + 双阈值（§7） | `modules/160_main.inc:1617-1619`；采样落 `modules/140_frame.inc` | 60 档默认（非探针）稳定 k=2；59.6/60.4 不抖；日志标 `src=` |
| P0-4 | producer 跳帧时给下一 publication 打**显式 discontinuity**；consumer 据此 `resetHistory=1`（§5.3） | `producer/producer.cpp`（`g_publish_skips` 附近，`:5288`）+ `modules/140_frame.inc:1787`（`cd.resetHistory`） | 跳帧后第一帧生成无残影；稳态不出现多余 reset（计数可见） |

### P1

| # | 改动 | 落点 |
|---|---|---|
| P1-1 | `kmax` 与 provider 能力协商并断言 `k-1 <= MultiFrameCountMax`（§3） | `modules/160_main.inc:1564`；`faker_fg` 的 `PopulateParameters_Impl` |
| P1-2 | 把"1X / coast"拆成两个概念：**不出生成帧**（keep history）vs **不连续**（reset）（§4） | `modules/140_frame.inc:372/1112`、`modules/160_main.inc:1833-1841` |
| P1-3 | 资源状态契约写成断言/注释：backbuffer=SRV、其余=COPY_DEST、output=UAV（§2 末） | `producer/producer.cpp` 的 record/copy 入口；`faker_fg/fg_swapchain.h` |
| P1-4 | 把 `ResourceAlways/NeverProvided_Flags` 作为 `025_input_quirks.inc` per-game 猜测的前置判据 | `modules/025_input_quirks.inc` |
| P1-5 | CPU 侧后处理 worker 显式降优先级（§5.2） | `producer/`、consumer 的 dump/统计线程 |

### P2

| # | 改动 | 说明 |
|---|---|---|
| P2-1 | `backbuffer − hudless` 作为 UI 颜色残差（§8.1） | 只补颜色，不替代 `UIAlpha`；先 A/B 画质与码率 |
| P2-2 | depth 的时间参考差分（§8.2） | 需联合重建 A/B；画质风险高 |
| P2-3 | 相机缺省矩阵按 `ngx_generator.cpp:335-385` 的规则（near/far/fov/aspect 造透视，其余 identity，基向量对齐轴） | 只在我们**完全没有**矩阵时兜底，替换 `--fg-fov` 的猜测 |

---

## 11. 验收口径

| 项 | 现在 | 目标 | 依据 |
|---|---|---|---|
| pair 正确性 | marker exact 99.8% | **不因 P0-1 下降**；subrect title 从"错"变"对" | §2 |
| 60 档 k | 默认 k=3（被自己塑形） | 默认 k=2（`f_est` 来自 pub_qpc/target） | §7，`HANDOFF §9.2 P1` |
| 跳帧后画质 | 残影（历史没清） | 第一帧无残影；稳态 reset 计数 0 | §5.3 |
| HUDless 类 title | 边缘鬼影、无日志 | `hudless: late=1` + 观感恢复 | §6 |
| 渲染卡开销 | ~6%（用户实测） | **不增加**：P0 全是读参数/CPU 侧，无新增 pass | §5.1 |
| 3 条链路时延 | `present->ack` 8/64 µs | 不变 | 与本文改动无关 |

---

## 12. 一句话总结

> ANR 的公开仓库不含 FG 网络，但它把**"单卡 FG 应该被怎样调用、怎样降级、怎样测速"**
> 写成了可执行的代码：一个真实帧 = 一条记录（所以不需要配对）、count 次 Evaluate + 一个
> reset 状态、bypass 只出真实帧而不拆管线、丢帧显式标 discontinuity、fps 只取干净间隔的中位数。
> `dynamic_frame` 的控制律仍要自己写，但**输入语义、降级语义、测速语义**这三块
> 可以按 §10 的 P0 四条直接落地，收益分别是：画面对了（P0-1/P0-2）、
> k 不再被自己的回压骗（P0-3）、跳帧不再留残影（P0-4）。

---

## 13. 附：上面的"漏读"是机器校验过的

对 `third_party/ANR-main/record/capture/capture.cpp` 的 `PARAMETERS[]` 与
`dynamic_frame/`（排除 `build/`）全部 `.cpp/.h/.inc` 做字符串比对：

```text
parameter                                  ANR  DF
MvecInvalidValue                           YES  MISSING
MvecDilated                                YES  MISSING
MvecJittered                               YES  MISSING      # 我们只有 ini 的 MvJittered
OrthoProjection                            YES  MISSING
InvertXAxis / InvertYAxis                  YES  MISSING
NotRenderingGameFrames                     YES  MISSING
MenuDetectionEnabled                       YES  MISSING
EvalFlags                                  YES  MISSING
ResourceAlwaysProvided_Flags               YES  MISSING
ResourceNeverProvided_Flags                YES  MISSING
SubrectBaseX / SubrectWidth                 YES  MISSING
LinearizedDepth_Scale                      YES  MISSING
CameraPinholeOffsetX                       YES  MISSING
MinRelativeLinearDepthObjectSeparation     YES  MISSING
TargetFrameRate                            YES  MISSING
BackbufferFrameID                          YES  YES(*)      # (*) 只在 mgpu_shared.h 注释里作为 frame_key
UserInterfaceRecompositionEnabled          YES  MISSING
FullscreenMode                             YES  MISSING
```

20 个里 19 个在我们的代码里**完全没有名字**，唯一"出现"的 `BackbufferFrameID`
是 `mgpu_shared.h:511` 的一句注释（`frame_key`），并没有从参数里读。
这就是 §2 表格的依据，也是 P0-1 的工作量清单。

---

## 14. 架构适配性复核（取代 §10 的 P0 判定）

### 14.0 为什么必须复核

ANR 的前提是 **"离线记录/回放 + 单 swapchain + FG 本体自持"**；
我们是 **"在线双进程 + 双 swapchain + XeFG 自持 FG + 秒级控制平面"**。
两者只有 **P1（内容语义）** 和 **P3（身份/传输）** 两层可以直接对齐，**P4（控制）不可移植**。

三条硬约束决定了一条 ANR 规则能不能落地：

1. **Dumb Producer**（`TRANSFER_V2 §11`）：游戏 GPU 只发拷贝指令，**不做任何像素工作**；
   主卡的一次全屏 pass 就是游戏帧率本身。
2. **渲染卡 6% 预算**（`问题和描述.md`）：任何新增主卡 pass 都要重算这笔账。
3. **P4 铁律**（`TOTAL_ARCHITECTURE §1.3`）：*"任何'输入速率'必须以 per-presentation 为单位；
   任何混入我们自己的处理间隔、丢弃、节流的估计都不可用"*；`frames[].frame_qpc_ms`
   被明令禁止做帧间隔（一帧多次 Evaluate）。

按五个平面分诊（`TOTAL_ARCHITECTURE §0`）：ANR 的东西落在 **P1/P3/P5**，我上一版把它们
当成 P4 的改动来排优先级，这就是"混平面"。

| ANR 的可借鉴项 | 归属平面 | 我们的对应实现 |
|---|---|---|
| 6 role 输入契约、参数语义 | **P1 内容** | `faker_fg/provider.cpp` → `MgpuFgFrame` |
| 一真实帧一遍 pass、ring、drop+gap | **P3 传输** | `producer.cpp`（已同形） |
| 一次真实帧 count 次 Evaluate | **P3 身份 / P4 接线** | `fg_set_interp` + presenter 批次 |
| fps 定义、hudless 检测 | **P5 测量** | L1 估计器 / 缺 |

### 14.1 P0-1 改形：不是"读全 20 个"，是三类分开处理

原表把 20 个参数都列成 P0，那是把 ANR 的"FG 本体自持"套到我们头上。
真实约束是 **XeFG 能表达什么** 和 **谁来做那一步**：

| 类别 | 字段 | 真实作用 | 判定 | 落点（成本） |
|---|---|---|---|---|
| **A 免费元数据**（只改 tag/选择，不改像素） | `MvecJittered`（**从参数读**，覆盖 ini）、`InvertXAxis/Y`（→ MV 符号按轴取反；现在只有单一的 `g_mv_sign`，需拆成两轴）、`*Subrect*`（改拷贝区域：分屏/DRS）、`ResourceAlways/NeverProvided_Flags`（判断 MV 是否可信）、`BackbufferFrameID`（身份链第二键）、`TargetFrameRate`（见 14.3） | 正确性/选择性 | **采纳** | `provider.cpp` + `producer.cpp`；主卡 **0 pass** |
| **B 需要逐像素改数据** | `MvecInvalidValue` | 把等于该值的 MV 当"无运动"清 0，否则 XeFG 当巨大位移 | **采纳，但必须放副卡** | 副卡已有的 `prepare_stream` MV 重采样 pass（`050_shaders.inc:391`、`060_frame_io.inc:1499`）里加一次 compare —— **0 额外 pass** |
| **B' 同上的反例** | `MvecDilated` | 要求把已膨胀的 MV **反向稀疏化** | **放弃** | 数学上不可逆；主卡做 pass 违反 Dumb Producer → 只能当 gate |
| **C XeFG 无法表达** | `OrthoProjection`、`LinearizedDepth_Scale/NearFarPartition`、`Mv3D`、`NotRenderingGameFrames`、`MenuDetectionEnabled`、`EvalFlags`、`FullscreenMode`、`UserInterfaceRecompositionEnabled`、`CameraPinholeOffset`、`MinRelativeLinearDepthObjectSeparation` | 要么需要改 XeFG 的投影模型，要么需要一次全屏转换 | **只做 gate**（`provider_block_fg()`，已有） | `provider.cpp`；不产生新 pass |

> **结论**：P0-1 从"20 个 P0"变成 **A 类 8 项免费 + 1 个副卡 compare + 1 个 gate 类**。
> 同时撤回"读全参数就能提高画质"的暗示：**大部分参数在我们这里只能决定"能不能开 FG"，
> 不能决定"怎么算"** —— 因为算的人不是我们。

### 14.2 P0-2 改形：检测留，补偿必须跟"hudless 当输入颜色"一起上

上一版把 ANR 的"晚一个间隔"直接搬过来了，漏了一个前提：

| 阶段 | 喂给 XeFG 的颜色 | hudless 的角色 | ANR 结论是否成立 |
|---|---|---|---|
| **现在**（lock_frame 行为） | WGC **backbuffer（含 UI）** | 只用于 `UI unblend` / `patch` 重建 | **不成立**：XeFG 不从 hudless 生成，晚一帧只影响 UI 减法的准确度 |
| **V2 计划**（`TRANSFER_V2 §6`："**HUDless 就是 FG 的输入颜色**"） | hudless | 生成源 | **一阶成立**，与 ANR 完全同构 |

所以：

1. **检测现在就可以写**，但只有迁移到 color-in-slot 之后才**低成本且有判定意义**
   （那时 colour 与 hudless 在**同一条记录**里，比较不需要等两个源）。
2. **补偿不是"加一帧延迟"**：无论补偿与否，输出都晚一个输入间隔；补偿只是把
   "颜色与 MV 错位"换成"对齐"。ANR 的下一帧 hudless 正好是**本帧的** hudless。
3. 但对**在线**来说，"等 N+1 的记录"要占用 ready 队列深度。可行的形态是
   **producer 侧延迟绑定**：**记录 N 的 MV/depth/矩阵 与 记录 N+1 携带的 hudless
   （它就是第 N 帧的 hudless）一起绑定**，consumer 不感知、协议不改字段语义；
   `Q≥2` 时无额外延迟，`Q=1` 时不补偿。
4. WGC 时代不要做补偿：两个源不同步，补偿会把 WGC 抖动放大。

> **结论**：P0-2 降级为 **P1（随 color-in-slot 迁移一起做）**；检测与补偿拆开排期。

### 14.3 P0-3 **撤回**：`pub_qpc` 同样被我们自己的回压塑形

上一版写"用 `pub_qpc` 干净间隔中位数"——这与架构铁律冲突，必须撤回：

- 信用等待是 **post-publish**（C3，`producer.cpp:5326`）：publish N 之后等，
  所以 **publish N → publish N+1 的间隔里就含着我们为 N 施加的等待**。
  它不是"游戏的自由速率"，它和 `frame_time_ms` 一样被塑形，只是没经过 EMA。
- `TOTAL_ARCHITECTURE §1.3` 规定 `frame_time_ms` 是决策用 `T` 的唯一合法信源 ——
  但**它在回压下同样被塑形**。这不是引用错误，而是 P1 根因的另一面：
  **只要回压开着，任何以 publish 为锚的间隔都测不到自由速率**，
  这正是设计里要加探针（C4.1）的原因。
- ANR 那条规则里**真正可用的部分**是"**排除跳号样本 + 中位数**"，
  它应该作为 L1 采样过滤器（`cadence_core` 的 ring 输入）的一个补丁，
  **不是**替换信源。

真正能解"60 档被自己钉死在 k=3"的，是设计里**已经写好但还没接线**的东西：

```text
J_eff = min(--interp+1, DLL max+1, floor((T − o) / c))     // DYNAMIC_CADENCE §12.1
```

即 **k 的上界由副卡实测成本决定**（本地、不被回压塑形），速率只做下界/提示；
再配合 C4.1 探针（唯一能测到自由速率的手段）。

`TargetFrameRate` 也不能当 `f_est` 用：它是**游戏声明的意图**（目标输出率/限帧目标），
不是可达速率。正确用法是：① 校验 `C`（输出目标）是否与游戏意图一致；
② 作为"输入受限 vs 游戏受限"的分诊线索；③ 仅当它明显低于测得速率时才采信。

> **结论**：P0-3 取消。替换为 **P0-C"接线 `J_eff`"** —— 这是既有设计的未完成项，
> 与 ANR 无关。

### 14.4 P0-4 保留，且**不需要新协议字段**

- **不能用 `seq`**：`g_record.seq = ++g_seq` 在 `faker_fg.cpp:839`，是**每次 Evaluate 递增**
  （CP2077 ≈3.3×/帧），正是 §1.3 禁止做间隔的那个量。
- **`pub_seq` 就是"每真实帧一个"**：`g_pub_seq = ++g_pub_seq`（`producer.cpp:5097`），
  一次 publish 一次。
- consumer 已经知道每批配对的 `pub_seq`（`160_main.inc:1826` 的 `r.lp.pub_seq`）
  和 `df_presented_seq` → **记住上一个已呈现的 `pub_seq`，`new − last > 1` 即"跳了真实帧"**。
- 为什么必须 reset：`clip_to_prev` 是 **N→N+1** 的关系，而 XeFG 内部历史停在 **N−1**，
  跳过一个真实帧后两者差一个间隔 → 重投影错、残影。
- 落点：一次性 `gap_reset` 标志，在**下一个 tag** 的 `cd.resetHistory` 置 1
  （`140_frame.inc:1787`）；coast 不置；不按 `no_slot` 次数猜。
- 注意 reset 有成本（首帧质量/dispatch），所以只在"真跳号"时置 —— 这正是 ANR
  "丢帧才 reset" 的语义，但触发源换成了我们自己的 `pub_seq`。

> **结论**：P0-4 保留为 **P0-A**，改动量约"一个计数器 + 一个标志位"，无协议变更。

### 14.5 两条"ANR 有、我们没有"的硬结论

1. **bypass 原语在我们的架构里不存在，而且连"降级到 1X"都表达不出来。**
   ANR 用 `OutputDisableInterpolation`（一个**参数**）在一批里"只出真实帧"，
   同时把 feature 和历史留着。我们的 1X 是"**这一 tick 不调用 XeFG**"；
   而唯一能表达"这批不出生成帧"的 `SetNumInterpolatedFrames(0)` **被我们的封装挡掉了**——
   `fg_set_interp()` 第一行就是 `if (want < 1) { want = 1; }`（`030_devices_capture_fg.inc:437`），
   所以 `count = 0` 这条路根本走不通。
   即使放开，它也和换档共用同一条路径 → **会付切换成本**。
   所以 §4 的建议只能落成"跳过后下一次 tag 置 reset"，**不能**落成"bypass"。
2. **我们只能消费 XeFG 能表达的语义。**
   ANR 自己算 FG，所以它可以消费任意 DLSS-G 语义；我们要么把它翻译成 XeFG 的输入
   （可能不成立，如 dilated）、要么在副卡已有的 pass 里改像素、要么**直接 gate**。
   这是 §14.1 那张三分类表的来源。

### 14.6 修正后的优先级（取代 §10）

| 新编号 | 内容 | 平面 | 成本 | 原编号 |
|---|---|---|---|---|
| **P0-A** | 跳帧（`pub_seq` 跳号）→ 下次 tag `resetHistory=1` | P3→P4 交界 | 1 计数器 + 1 标志 | 原 P0-4（保留） |
| **P0-B** | A 类免费元数据（`MvecJittered` 从参数、`InvertXAxis/Y`、`Subrect*`、`ResourceAlways/Never`、`BackbufferFrameID`）+ 副卡 `prepare_stream` 里清 `MvecInvalidValue` | P1 内容 | 主卡 0 pass；副卡 1 次 compare | 原 P0-1（缩水） |
| **P0-C** | 接线 `J_eff = min(interp, DLL, ⌊(T−o)/c⌋)`；速率只做下界/提示 | P4 控制 | 控制器读实测成本 | 原 P0-3（**替换**） |
| **P1** | hudless 晚帧**检测**（随 color-in-slot 一起）；补偿用"记录 N 绑 N+1 的 hudless" | P5→P1 | 128 texel | 原 P0-2（降级/拆开） |
| **不做** | 读全 20 参数、`pub_qpc` 替换 `T`、模拟 bypass、主卡像素 pass | — | — | 原 P0-1/P0-3 的一部分 |

一句话：**ANR 教我们的是"输入语义要读全、身份要显式、测速要干净"；
但它假设 FG 本体和数据所有权都在自己手里。我们的架构里，前两条能落，第三条必须换成本地成本模型。**

---

## 15. 采纳清单：成本 × 收益

### 15.1 排序口径

- **成本**按"改动面"算，不是按想法复杂度：`改几处` / `是否要重编 HLSL` / `是否动共享协议` /
  `是否需要实机 A/B`。四档：**S**（≤1 文件、纯读参数/日志）、**M**（2–3 文件、逻辑改动）、
  **L**（跨 producer+consumer 或动协议）、**XL**（要新 pass / 新码流）。
- **收益**按影响的平面算（P1 内容 / P3 身份 / P4 控制 / P5 测量），并标注是否**条件性**
  （只有设置该参数的 title 才受益）。
- ROI = 收益 / 成本。**条件性收益一律打折**，因为我们的实测样本集中在 CP2077 一类。

### 15.2 A：立即可采纳（不依赖架构迁移，ROI 高→中）

| # | 方案 | 平面 | 成本 | 收益 | 条件性 | ROI | 验收 |
|---|---|---|---|---|---|---|---|
| **A1** | `pub_seq` 跳号 → 下次 tag `resetHistory=1`（§14.4） | P3→P4 | **S**：consumer 加 1 个 `last_presented_pub_seq` + 1 个一次性标志；`140_frame.inc:1787` 一行或 | **高**：修掉"跳过真实帧后重投影错位→残影"这一类无日志的 bug | 否（任何 slot 不足/丢弃都会触发） | **最高** | `gap` 计数 == `reset` 计数；稳态 reset=0；跳帧后首帧无残影 |
| **A2** | `MvecJittered` 从参数读（ini 降为覆盖） | P1 | **S**：`provider.cpp` 1 个 `get_flag` + 优先级 | **中**：jitter 标志按 title 正确（现在全局 ini，错了就整段 MV 语义错） | 否 | 高 | 日志打印 param/ini 两个值；XeFG init flag 与 param 一致 |
| **A3** | `InvertXAxis/Y` → MV 按轴取反 | P1 | **S**：读 2 个 flag；`g_mv_sign` 拆成 `sign_x/sign_y`，改 2 处相乘 | **中**：翻转轴的 title 不再镜像运动（现在是整体一个符号） | 是 | 中高 | 该 title 静止参照物无反向漂移 |
| **A4** | `ResourceAlways/NeverProvided_Flags` 作为 MV 可信判据 | P1 | **S–M**：读 2 个位域 → 映射到已有 `kSemMvUsable` / `provider_block_fg()` | **中**：用 host 的显式契约替代 `025_input_quirks.inc` 的 per-game 猜测 | 是 | 中高 | 该 title 不再需要 quirk 条目；日志说明来源=param |
| **A5** | `kmax` 与 `MultiFrameCountMax` 协商 + 断言 | P1→P4 | **S**：`PopulateParameters_Impl` 报能力；`160_main.inc:1564` 取 `min(...)`；超限打日志 | **中**：不再向 provider 要它不支持的量（现在只靠 `--interp` 硬开） | 否 | 中高 | k 变更日志带 `cap=`；不出现静默 clamp |
| **A6** | 资源状态契约写成断言/一次性日志（backbuffer=SRV、其余=COPY_DEST、output=UAV） | P1 | **S**：注释 + 首次不匹配时一条日志 | **中低但免费**：把 `CyberpunkHudlessState` 这类口口相传变成可检查项 | 否 | 中 | 不匹配时日志能指名 stream 与状态 |
| **A7** | CPU 侧后处理（dump/哈希/统计）显式降优先级 | P3 | **S**：1 行 `SetThreadPriority` | **低**：避免和游戏线程抢核，保护 `T` 的干净度 | 否 | 中低 | 有 dump 时 `frame_time_ms` 分布不变 |
| **A8** | "排除跳号样本 + 中位数"作为 L1 采样过滤器（§14.3 保留部分） | P5 | **S–M**：把 `pub_seq` 跳号（A1 已能识别）标成 invalid 样本，喂 `cadence_core` 前丢弃 | **低**：少几个被塑形的样本，对 T 的稳定性有小幅改善 | 否 | 中低 | 跳帧窗口内 k 不抖 |
| **A9** | `MvecInvalidValue` 在副卡 `prepare_stream` 里清 0 | P1 | **M**：provider 透传 1 个 float；副卡 compute shader 加 1 次 compare（**要重编 HLSL**） | **中**：避免"无运动"哨兵值被 XeFG 当巨大位移 | 是 | 中 | 该 title 天空/远景无撕裂；0 额外 pass |
| **A10** | `TargetFrameRate` 作为 C/意图校验与分诊 | P4 | **S**：读 1 个 u32，写日志 + 与 `C`、`f_est` 并列 | **低–中**：解释"为什么到不了 120"（游戏意图 vs 可达），不能当 `f_est` | 是 | 中低 | 日志一行 `intent=... C=... f_est=...` |
| **A11** | 接线 `J_eff`（成本上界） | P4 | **M**：用已有 `g_ms_total` + 每批成本算 `⌊(T−o)/c⌋`，并入 kmax 与降 k 门 | **高**：这是"60 档被自己钉死/k 选错"的真正解法（设计已写、未接线） | 否 | **高**（但非 ANR 贡献） | 60 档默认稳定 k=2；4x 不再出现在有 4K 成本压力的组 |

### 15.3 B：条件采纳（依赖 color-in-slot 迁移或实机 A/B）

| # | 方案 | 平面 | 成本 | 收益 | 前置/条件 | ROI 判断 |
|---|---|---|---|---|---|---|
| **B1** | hudless 晚一帧**检测**（MSE vs 上一帧 colour，12 帧 2/3 投票） | P5→P1 | **S–M**：consumer ~60 行，128 texel/帧 | **中**（现在）/ **高**（迁移后）：迁移后 hudless 是 FG 输入颜色，ANR 的"晚一个间隔"一阶成立 | 需要 colour 与 hudless **同一条记录**（color-in-slot）；WGC 时代两个源不同步，检测本身也不可靠 | 迁移后高，现在低 |
| **B2** | hudless 延迟绑定（记录 N 的 MV/depth/矩阵 + 记录 N+1 的 hudless） | P1→P3 | **M–L**：producer 发布语义 + consumer 配对假设，需 `Q≥2` | **高**：把"颜色与 MV 错位"变成对齐，且**不增加延迟**（两种做法都晚一个输入间隔） | 依赖 B1 的判定；`Q=1` 档不启用 | 迁移后高 |
| **B3** | `Subrect*` 全量支持 | P1 | **L**：改拷贝区域 + `valid_w/h` + MV scale + 配对尺寸 | **中高（对该类 title）**：分屏/画中画/DRS 现在会按整张纹理处理，边界必错 | 需要已知会设 subrect 的 title 做 A/B | 中（样本少但错得确定） |
| **B4** | `BackbufferFrameID` 作为身份链第二键 | P3 | **S**：1 个读 + 填已有 `frame_key` | **现在低**（marker 99.8% 够用）；**color-in-slot 后高**（marker 可能整条消失，需要新主键） | 与 color-in-slot 同批做 | 现在低，迁移后高 |
| **B5** | 相机缺省矩阵（near/far/fov/aspect 造透视，其余 identity） | P1 | **S** | **低**：我们基本都有真矩阵，只做兜底 | 需要"完全没给矩阵"的 title | 低 |
| **B6** | 参考帧差分编码（`backbuffer − hudless` 作 UI 颜色残差 / depth 时间差分） | P3 | **XL**：新码流 + 编解码 + 联合重建 A/B | **不确定**：带宽可能省，但 alpha 不可恢复、depth 误差会被放大 | 先 gate 1 码率 + gate 2 画质 | 低（P2，最后做） |

### 15.4 C：已判定不采纳

| 方案 | 原因 | 依据 |
|---|---|---|
| 读全 20 个 DLSS-G 参数 | 大部分只能决定"能否开 FG"，不能决定"怎么算"；算 FG 的是 XeFG | §14.1 |
| `MvecDilated` 做反向稀疏化 | 数学不可逆；主卡 pass 违反 Dumb Producer | §14.1 |
| 主卡新增任何全屏 pass（线性深度转换、MV 极性修正等） | 主卡就是游戏帧率本身；6% 预算不允许 | `TRANSFER_V2 §11` |
| `pub_qpc` / publish 间隔替换 `T` | 信用等待 post-publish，publish 间隔被我们自己塑形 | §14.3 |
| `TargetFrameRate` 当 `f_est` | 它是意图不是可达速率 | §14.3 |
| 模拟 ANR 的 bypass（`OutputDisableInterpolation`） | 封装把 `want<1` 夹到 1，`count=0` 不可达；即使放开也付换档成本 | §14.5 |
| 段落级"一丢就 reset" | 在线会变成每次 hiccup 都清历史，违反 `DF-INV-4` | §9 |

### 15.5 建议的批次

| 批次 | 内容 | 为什么这一批 |
|---|---|---|
| **批 1**（纯 consumer + 纯读参数，无需 HLSL/协议） | A1、A2、A3、A5、A6、A7、A10 | 全部 S 级、可独立回滚；A1 直接修一类无日志 bug；A2/A3 是"读对了就对了" |
| **批 2**（要重编 shader 或跨 producer） | A4、A9、A11、A8 | A11 收益最大但需要实机成本数据；A4/A9 依赖有该参数的 title |
| **批 3**（随 color-in-slot） | B1、B2、B4、B3 | 与"移除 WGC + 颜色入槽"同批，否则检测/主键都没有稳定前提 |
| **最后** | B5、B6 | 兜底与带宽优化，收益不确定 |

> 一句话：**批 1 全是"读对参数 / 记一个计数器"，收益集中在 P1 与 P3，成本可以按行数数；
> 真正改变 k 行为的只有 A11，而它不是 ANR 给的，是我们设计里欠的接线。**

---

## 16. 落地记录（A1–A11，2026-11-27）

批 1 + 批 2 的 11 项已全部实现，并用仓库自带的 `dynamic_frame/build.sh all`
（WSL + MSVC 2022 + fxc）编译通过：`consumer/producer/fakerFG/ui` 四目标 exit 0。
新增 `tests/dynamic_frame_gap/`（29 checks, 0 failure）；既有 `tests/pair_core/` 仍 19/19。

| # | 落点 | 实际改动 |
|---|---|---|
| **A1** | `include/mgpu_pair_core.h`（`mgpu_pair::pub_gap`）<br>`modules/140_frame.inc`（tag 路径） | 新增 `pub_gap(seq,last)`（纯函数，主机侧可测）。consumer 维护 `g_df_last_tagged_seq`，**只在真正打 tag 时推进**；`cd.resetHistory = 游戏声明 \| pub_gap(...)`。1X / slot gate 丢弃 / pair miss 会留下 hole → 下一帧 reset 一次；coast 重打同一个 publication（Δ=0）不 reset。计数进 `df credit:` 行（`gap=`/`gaprst=`） |
| **A2** | `faker_fg/provider.cpp` | `MvecJittered` 改为**从 `DLSSG.MvecJittered` 读**；只有 `fakerFG.ini` 的 `MvJittered=1` 仍可强制打开（ini 从唯一来源降为覆盖） |
| **A3** | `include/mgpu_shared.h`（新 flag 位 17/18）<br>`faker_fg/mgpu_fg_api.h`<br>`provider.cpp`<br>`modules/080_warp_upsample.inc`<br>`modules/140_frame.inc`、`100_convert_warp.inc` | 读 `DLSSG.InvertXAxis/InvertYAxis` → `kInputFlagMvInvertX/Y`；consumer 的 `g_mv_sign` 拆成 `g_mv_sign_x/y`，tag 常量与 WARP 路径都按轴取符号。位号 17/18（16 留给 `CMD_OPEN`），与记录侧同号、直接透传 |
| **A4** | `provider.cpp`（create + evaluate 两处）<br>`producer/producer.cpp` | 在 **CreateFeature** 读 `ResourceAlways/NeverProvidedFlags`（SDK 明确是 create-time），evaluate 缺省时回落到 create 的值；一次性日志给出 `always/never` 与 MV/HUDless/UI 三个位的状态。`NeverProvided & MVecs` → `MGPU_FG_FRAME_MV_SUSPECT` → 共享 `kInputFlagMvSuspect`，并且 producer 不再置 `kInputFlagMvActive` |
| **A5** | `modules/160_main.inc` | 启动一次性打印 `provider max / --interp / --df-quality-cap → kmax`，并把 `kmax` 夹到 `g_fg_interp_max + 1`（`--unlock-mfg` 抬高该值时自动跟随） |
| **A6** | `producer/producer.cpp`（copy 的一次性日志） | 日志升级为 `role=… contract=<DLSS-G 期望状态> (declared state 0x…)`：backbuffer → `NON_PIXEL_SHADER_RESOURCE`，MV/depth/UI → `COPY_DEST`；未声明或与契约不同会显式写出（不改变行为，只让它可见） |
| **A7** | `producer/producer.cpp`（`shared_init_thread`） | 唯一 CPU worker 显式 `THREAD_PRIORITY_BELOW_NORMAL`；每帧 CPU 工作仍为 0（拷贝在游戏 list + copy queue 上） |
| **A8** | `modules/140_frame.inc`（accept 路径） | 维护 `g_df_last_acc_seq`：接受间隔跨 hole（Δ>1）时**不喂** `note_game_input`，并清 `g_game_prev_qpc/_acc`，避免 2T 样本污染 L1 |
| **A9** | `mgpu_fg_api.h`（`mv_invalid_value`）<br>`producer.cpp` → `FrameShared`<br>`modules/060_frame_io.inc`、`050_shaders.inc` | 读 `DLSSG.MvecInvalidValue` → 记录（末尾字段，`f.size` 守卫）→ `FrameShared.mv_invalid_value`（字段本来就有，之前恒为 0）→ 副卡 `prepare_stream` 的 cbuffer `pad2` → `ps_prep_mv` 里一次 compare 清 0。**0 额外 pass** |
| **A10** | `mgpu_shared.h`（`_pad_v11` → `target_frame_rate`，零布局变化）<br>`provider.cpp` / `producer.cpp`<br>`modules/140_frame.inc`、`160_main.inc` | 读 `DLSSG.TargetFrameRate`（evaluate 或 create）→ 每帧发布 → consumer 记 `g_df_intent_hz` → 打在 `df C-target` 行（`intent=`）。**不参与 T**（`T` 仍是 `frame_time_ms`） |
| **A11** | `modules/160_main.inc`（C-target 的 else 分支） | 用 `g_ms_total / k` 估单张输出成本；若 `1000/c_out < C·0.98`，判定 **m=1 下 C 不可达**：拒绝升 k（避免"砍 25% 输入换 4% 输出"），并每窗口输出一次 `df cost:` |

### 16.1 已知边界（必须和实现一起读）

1. **A9 只在 raw-MV（Dumb Producer）路径生效**：默认路径 MV 是拷贝引擎 1:1 搬的，
   没有 shader 可插入 compare。要覆盖默认路径需要一次全屏 pass（或改 codec 路径），
   与"主卡零处理"冲突，留待 A/B。
2. **A9 只在该 title 声明了非零 `MvecInvalidValue` 时动作**；`0` 是 DLSS-G 的常见缺省，
   语义是"没声明"，此时不清任何 texel。超出 FP16 表示范围（>65504）的哨兵值用饱和规则匹配。
3. **A4 只对 MV 位动作**；HUDless/UI 的 `NeverProvided` 只记录（要据此关流需要 consumer
   侧调度改动，属于 B 类）。
4. **A11 不做 m>1**：cap-limited 时保持当前输出率并如实报告，不会伪造 120。
   真正的"降输出率保均匀"是 `DYNAMIC_CADENCE §12.2` 的 L3，尚未接线。
5. **A10 只是解释性日志**，不参与控制；`TargetFrameRate` 是意图，不是可达速率。
6. **A1 的两个基线是进程级 static**：`lock_request_session_reset()` 不清它们，但
   `pub_seq` 在生产端单调，所以旧基线只会让检测偏保守（漏一次 reset），不会误 reset。

### 16.2 验收口径（下一次实机）

```text
df credit: ... gap=<holes> gaprst=<resets>      期望 gaprst == gap，稳态 gap 不增长
df C-target: ... intent=<游戏声明>              50/60 组应能看到 intent=60
df cost: one output costs ... ms                4K 且 gpu>8.33ms/张时出现
producer: copy role=mvecs ... contract=COPY_DEST (declared state 0x...)
provider: CreateFeature declares always=... never=... target=... fps
provider: host declares always=... never=... [MV ...]
raw MV ... (prepare pass, invalid=<值>)         只有声明了 MvecInvalidValue 的 title
```

