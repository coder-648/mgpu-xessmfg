# dynamic_frame v1 落地文档（实现前定稿）

> 状态：**实现前定稿（2026-11-27）**。配套设计：
> [`../../docs/design/DYNAMIC_FRAME_V2.md`](../../docs/design/DYNAMIC_FRAME_V2.md)。
>
> **C4 已落地（C-target）**：C0–C3 的独立工作空间/协议/post-pair queue/producer 信用
> 已完成；每秒按 `k=ceil(C/f)` 选 2/3/4x（40/60 边界 3% 滞回），并更新 presenter
> tick 与 `df_k`/`df_input_target`。post-publish wait 收紧是 C3.1，post-copy 是 C2.2。
>
> 本文是**照着写代码用的**：工作空间、协议、producer 回压、consumer 控制器/presenter、
> 算法审计、文件级改动、测试与验收。实现中如发现与本文冲突，先改文档再改代码。

---

## 0. v1 完成定义（Definition of Done）

在 CP2077 4K / 120 Hz / 3x 配置下：

1. `dynamic_frame/` 可独立构建，产物为 `dynamic_frame.exe` / `dynamic_frame_ui.exe` /
   `fakerFG.dll` / `xess_mfg_producer.dll`；构建过程不引用 `../lock_frame`。
2. 游戏锁定 40 fps：`bp_wait≈0`、`pair exact`、`out 120/120`、`q≈0`、UI 正常。
3. 游戏不锁帧、输入 30–50：C-target 下 30–40→120（4x/压到30）、40–50→120（3x/压到40）；
   `--df-quality-cap 3` 时 35→105（cap-limited）；无连续 >2 次 hold。
4. 自由渲染 50–70 + C-target：50–60→3x/压到40，60–70→2x/压到60，输出 120；
   `bp_wait` 出现；关闭回压时退回 no-bp/slot gate。
5. 杀掉 consumer：3 s 内 producer 自动解压，游戏恢复；不会冻结/崩溃。
6. 配对率 ≥99.5%；渲染卡额外开销 ≤5%（不含 FG 启动必需成本）；UI mode 4 不退化。
7. `lock_frame` 与 `dynamic_frame` 的 producer/consumer 不能互相 attach；
   日志明确 `flavor mismatch`。

### 0.1 单卡 FG 算法特性对照（v1 必须保留）

| 单卡 FG 特性 | dynamic_frame v1 |
|---|---|
| present 队列吸收渲染抖动 | ready-frame queue（Q=1/2） |
| 队列满 → 阻塞 Present | producer `df_presented_seq` 信用等待 |
| 固定 k（不逐帧换档） | epoch 内 k 固定；只在 40/60 边界跨档 |
| 显示端固定 vblank | vblank presenter；`frameRenderTime=k·V` |
| 输入被压到显示能消费的速率 | C-target：`input_target=C/k` |
| Reflex/XeLL 对齐 | 保留 XeLL 标记；回压是队列守卫，不写 `minimumIntervalUs` |
| 不逐帧 Bresenham | 不采用；switch loss 只影响跨档 |
| MFG 时不用 VRR | 保持关闭 |
| 4x 画质限制 | `--df-quality-cap 3`；默认 C-target 允许 4x |

---

## 1. 工作空间与隔离

### 1.1 目录（实现时创建）

```text
dynamic_frame/
  build.sh / build.bat / release.sh
  version.h
  include/                 # 共享结构/常量（独立副本）
  shaders/                 # fork 后独立
  modules/                 # consumer 单翻译单元，fork 后独立
    010_platform.inc
    ...
    160_main.inc
    170_df_control.inc     # 新增：C-target k
    180_df_present.inc     # 新增：ready queue + presenter
    190_df_backpressure.inc# 新增：consumer 侧水位/心跳/ACK
    cadence_core.h         # 复制 src/cadence_core.h 的独立副本
  producer/                # fork；Present 回压
  faker_fg/                # fork；DLSSG 车道/marker/UI/Present 路径
  ui/                      # dynamic_frame_ui.exe
  tests/cadence_core/      # 复制并扩展仿真
  scripts/                 # 诊断/回归
  docs/                    # 本文 + PROTOCOL/TESTPLAN/RELEASE
```

### 1.2 硬规则

- **禁止** `#include "../lock_frame/..."`、`add_library(lock_frame ...)`、运行时加载
  `lock_frame.exe`/其 DLL；两边独立修 bug、独立发布。
- 共享内存：独立 mapping 名 `Local\mgpu_df_mailbox_v1` + 独立 magic（例如
  `0x4D475044`，`MGPD`）；`kDfSharedVersion = 1`。
- 游戏侧 DLL 文件名固定为 `fakerFG.dll` / `xess_mfg_producer.dll`；由
  `dynamic_frame_ui.exe` 安装/备份。**同一目录只能装一套**。
- `fakerFG.ini` 写 `Flavor=dynamic_frame`；producer/consumer 启动校验 flavor + magic +
  version，不匹配直接拒绝并写日志。
- 配置/日志/profile：`dynamic_frame_ui.ini`、`dynamic_frame*.log`、
  `profiles/`；不读写 lock_frame 的文件。
- 产物/发布：`dynamic_frame-<ver>.zip`、`-src.zip`、`manifest.json` 记录 flavor。

### 1.3 构建/发布

```bash
./dynamic_frame/build.sh all      # consumer / producer / fakerFG / UI
./dynamic_frame/release.sh        # dist/dynamic_frame-<ver>.zip
```

- 版本从 `0.1.0` 起；协议 `df-v1`；不要复用 lock_frame 的版本号。
- 构建脚本只允许引用 `dynamic_frame/` 与仓库 `third_party/`。
- CI 回归脚本放 `dynamic_frame/scripts/`，不调用 `lock_frame/`。

---

## 2. 协议与握手

### 2.1 共享结构

从 lock_frame 的 `mgpu_shared.h` **复制**一份到 `dynamic_frame/include/mgpu_shared.h`，
保留 `SharedControl / StreamShared / FrameShared / frames[] / consumed[] / fences` 的既有布局，
在 `SharedControl` 尾部追加（或使用保留位）：

| 字段 | 写方 | 含义 |
|---|---|---|
| `df_magic` | 双方 | `MGPD`；不匹配拒绝 |
| `df_version` | 双方 | `1` |
| `df_flavor` | producer | `dynamic_frame` |
| `df_session` | consumer | 会话令牌（高 32 位 pid） |
| `df_flags` | consumer | bit0=backpressure 允许；bit1=coast 允许；… |
| `df_queue_target` | consumer | 允许未呈现 publication 数（1–2） |
| `df_target_out` | consumer | 目标输出 C |
| `df_k` / `df_m` | consumer | 当前 epoch 的 k/m |
| `df_input_target` | consumer | `C/k` 诊断 |
| `df_copied_seq` | consumer | 已拷贝/解码的 `pub_seq`（槽安全诊断） |
| `df_presented_seq` | consumer | 已 Present 或已丢弃的 `pub_seq`（**回压信用**） |
| `df_heartbeat_qpc_ms` | consumer | 每 ~100 ms 更新 |
| `df_policy` | consumer | 0=c-target / 1=quality-cap / 2=no-bp |
| `df_caps` | producer | bit0=支持 Present 队列信用回压（producer 版本能力）；consumer 读 |
| `df_bp_timeout` | producer | 回压超时计数（诊断） |

`FrameShared.pub_seq` 已存在，继续作为**全局 publication 序号**；不要复用
`colour_seq`（marker 配对水位）做回压信用。

### 2.2 命名事件

| 事件 | 创建方 | 用途 |
|---|---|---|
| `Local\mgpu_df_ack_v1` | consumer | 每次 `df_presented_seq` 前进时 `SetEvent`；producer 等待 |
| `Local\mgpu_df_present_v1` | producer | 可选：发布时唤醒 consumer capture（现有 `kConsumerPresentEvent` 可复用/改名） |

- 事件名带 flavor/版本，避免与 lock_frame 冲突；
- consumer 退出时关闭自己的句柄；producer 用 `OpenEventW` 失败/心跳过期判定无 consumer。

### 2.3 握手

```text
consumer 启动:
  open mapping → 校验 magic/version/flavor
  df_session = (pid<<32) | nonce
  df_flags = backpressure on
  df_queue_target = Q_ready
  df_presented_seq = df_copied_seq = pub_seq（读取当前发布水位；clamp，不倒退）
  df_heartbeat = now
  create ack event

producer 启动/每帧:
  校验 magic/version/flavor
  写 df_caps（bit0=Present 回压支持）
  session 变化 → 清 df 水位/超时计数，重新起锚
  heartbeat > 500 ms → backpressure off（但仍发布）
```

- consumer 先启动/后启动都允许；producer 在无有效 session 时**不得等待**。
- consumer 重启：session 变化，producer 重置信用，不沿用旧 `df_presented_seq`。
- **C-target 只在 `df_caps.bit0=1` 且心跳有效时启用**；否则 consumer 自动切
  `no-bp fallback`，避免对旧 producer 过供。

---

## 3. 线程与数据流

```text
游戏进程（渲染卡）
  render → fakerFG → producer:
      MgpuProducerPresent:
        1. 读 df 控制块（session/heartbeat/flags/queue_target/presented_seq）
        2. prepare_copy → 等信用（queue 满时）→ publish_metadata
  producer 共享环（16 槽，现有结构）

consumer（插帧卡）
  capture thread:
      WGC → marker pair → slot gate → 拷贝/解码 → 放入 ready queue
      拷贝退休后写 df_copied_seq；丢帧同时写 copied/presented
  presenter thread:
      vblank tick → 取 ready → epoch k → tag/present
      Present 返回后写 df_presented_seq + SetEvent(ack)
      无 ready → coast ≤2；积压 >Q → 丢最旧（写 presented + signal）
  UI/OSD/统计 thread（沿用 lock_frame 结构，独立实现）
```

### 3.1 资源与所有权

- ready queue 项拥有：本地 color 纹理、本地 MV/depth、UI patch/资源引用、
  `frame_id/pub_seq`、`game_qpc_ms`、fence；
- 入队前必须完成生产端共享槽的读取（copy/decode 已提交）；出队 Present 前由
  `gpu_throttle` 等上一批退休；
- 出队/Present 后按现有路径释放/归还；不得在 GPU 仍读时复用；
- capture 与 presenter 共享的状态（ready queue）用无锁/短锁；D3D12 队列只在
  presenter/提交线程使用；capture 只做拷贝/解码到自己的 list（沿用 lock_frame 的模型）。

### 3.2 时间域

| 时钟 | 用途 |
|---|---|
| QPC | presenter tick、bp 超时、心跳、延迟统计 |
| 游戏 `frame_qpc_ms` | 输入间隔 `T_est`、k 决策 |
| DXGI waitable/DwmFlush | vblank 锚点（presenter 的 tick 不应自由漂移） |
| `pub_seq` | 回压信用；不是时间 |

**不要**用 consumer 自己的 Present 阻塞时间去测输入间隔；`T_est` 只来自 producer 的游戏时钟。

---

## 4. Producer Present 回压（v1 核心）

### 4.1 两个水位

| 水位 | 写方 | 推进时机 | 用途 |
|---|---|---|---|
| `df_copied_seq` | consumer capture | 本地 copy/decode 的 GPU 工作退休 | 诊断；共享槽可复用的参考（实际槽 ACK 仍用 `consumed[]`） |
| `df_presented_seq` | consumer presenter | Present 返回；或 ready/slot gate 明确丢弃 | **producer 信用** |

**不能只用 copied**：consumer 可以很快拷贝并堆在 ready 队列，按 copied 回压会让
producer 跑得比显示端快。必须用 presented 作为信用。

### 4.2 producer 算法

**顺序：新源帧 → 占安全槽 + prepare_copy（资源生命周期）→ 等信用（回压）→
publish_metadata（真实 Present 之前）。** 当前帧颜色还没产生，metadata→color 顺序安全。

```cpp
void MgpuProducerPresent(void* queue) {
    // 0) 只在“真的产生新 publication”时回压；fakerFG 可能同一源帧多次 Present
    if (!df_is_new_source_frame(queue)) { publish_frame(queue); return; }
    if (!df_backpressure_ok()) { publish_frame(queue); return; }

    // 1) 立刻占安全槽并排入当前帧拷贝；没有安全槽就跳过，不覆盖未读槽
    const int slot = claim_safe_slot_nonblocking();
    if (slot < 0) { ++df_slot_drop; skip_this_frame(); return; }
    prepare_copy(slot);                 // color/MV/depth/UI copy enqueue

    // 2) 等信用：发布后的未呈现数 <= queue_target；超时仍发布（拷贝已做）
    const uint64_t next_pub = pub_seq + 1;
    const uint64_t deadline = now_ms() + df_max_wait_ms();
    while ((next_pub - df_presented_seq) > df_queue_target) {
        if (!df_backpressure_ok()) break;                 // session/心跳在等待中失效
        if (now_ms() >= deadline) { ++df_bp_timeout; break; }  // 软超时
        wait_event(df_ack_event, min(2u, (DWORD)(deadline - now_ms())));
    }

    // 3) 发布元数据 + fence；随后返回真实 Present
    publish_metadata(slot);
}
```

> **重复 Present 不等待**：`MgpuProducerPresent` 可能在同一源帧上被调用多次；
> 只有 `df_is_new_source_frame`（`frame_qpc_ms`/`frame_id` 变化）才执行信用等待，
> 否则直接走原发布逻辑。否则会把回压放大成多次等待。

> **为什么 prepare_copy 先、publish_metadata 后**：
> - 游戏在 DLSSG Evaluate 交出的资源是 ONLY_NOW；先占槽、把拷贝排进队列，资源最安全；
> - 等待期间 Present 线程被阻塞，当前帧还没被游戏真正 Present；metadata 在等待后、
>   真实 Present 前发布，WGC 颜色不可能先到，配对时序安全；
> - 等待只影响当前帧的 Present 时刻，不改变内容顺序。
>
> **实现注意**：如果现有 `publish_frame` 难以拆分，C1 就要先把它拆成
> `claim_safe_slot + prepare_copy + publish_metadata` 三段；**不允许**在信用等待之后
> 才去 enqueue 游戏资源的拷贝。

### 4.3 为什么等待在 publish 之前

- consumer 可以靠 **present 旧帧、丢弃旧帧** 推进 `df_presented_seq`，不需要当前帧
  元数据；因此不会死锁。
- 等待发生在“拷贝已排、metadata 未发布”之间：consumer 看不到当前帧，但可以处理旧帧；
  当前帧的拷贝可以在等待期间完成。
- 等待后发布 metadata，然后返回真实 Present；WGC 颜色在真实 Present 之后才产生，
  所以 metadata 一定在 color 之前，配对不会 miss。
  （代码点：fakerFG 的 `xefg_before_present()` 先 `before_present` + `producer_present`，
  再走真实 Present。）
- 超时后仍然 publish（拷贝已完成），让 consumer 决定丢弃；不能因为回压超时白丢一帧。
- 这比“发布后再等”更紧：不会多一帧在飞，ready queue 容量 = `df_queue_target`。

### 4.4 边界与降级

| 条件 | 行为 |
|---|---|
| 无 consumer / session 无效 | 不等待，正常发布 |
| 心跳 >500 ms | 关闭回压，正常发布；日志 `bp: consumer heartbeat lost` |
| `df_flags.bit0=0` | 不等待 |
| loading/菜单/首 60 帧 | 不等待（`pub_seq` 未推进/窗口不在前台） |
| 无安全槽 | 跳过当前帧（不覆盖未读槽），`df_slot_drop++` |
| 等待超过 deadline | 仍发布当前帧（拷贝已做），`df_bp_timeout++` |
| 连续 3 次 timeout | 临时关闭回压 1 s；consumer 恢复心跳后重新启用 |
| 游戏自己的限帧器/Reflex 已限速 | 队列不会满，回压自然不触发；不写 `minimumIntervalUs` |
| 多 consumer | 只接受一个 session；后启动的覆盖前一个，producer 重新起锚 |
| 同一源帧多次 Present | 只有新源帧才等待；重复 Present 直接发布 |

### 4.5 与 `claim_slot`/`consumed[]` 的关系

- `consumed[slot]` 仍是槽复用的唯一安全条件；`df_copied_seq` 只做诊断；
- `claim_safe_slot_nonblocking` 无安全槽时直接跳过（不等待），避免在资源生命周期
  关键区等待；
- 不回退到“覆盖最旧槽”（lock_frame 的 `claim_slot` 已改为安全槽；dynamic_frame 保持）。

### 4.6 回压观测

---

## 5. Consumer 控制器（v1：C-target + producer 回压）

### 5.1 记号

```text
R=120, V=8.333ms, C=min(R,--df-cap), f_est=1000/T_est
k=每个真实帧输出张数（2..J），m=输出间距（vblank），v1 取 m=1
J_eff=min(DLL上限, 用户 cap, 成本上限)
```

- `T_est`：producer `frame_qpc_ms` 的 16–32 样本中位数；忽略 >200 ms。
- `k` 只在 epoch（默认 1000 ms）或连续 2 个窗口跨档时变化；epoch 内固定。
- v1 默认 **J=4**（允许 4x）；`--df-quality-cap 3` 可禁 4x。
- **C-target 需要 `df_caps.bit0=1` + 心跳有效**；否则自动 `no-bp fallback`，
  避免对旧 producer 过供（3x@50=150）。

### 5.2 k 的选择：C-target（输出优先）

**目标：输出恒为 C；用 producer 回压把输入压到 `C/k`。**
选“能达到 C 的最小 k”（也就是最大的输入目标，最少节流）：

```text
k_want = ceil(C / f_est)          // 例如 45 fps -> ceil(2.67)=3
k      = clamp(k_want, 2, J_eff)
input_target = C / k

if input_target <= f_est * 1.02:  // 能到 C：回压到 input_target
    输出 = C
else:                             // cap-limited：J*f < C，压不到 C
    不回压；输出 = k * f_est；日志/OSD 明确
```

| 输入 f | k | input_target | producer 回压 | 输出 |
|---|---|---|---|---|
| 30–40 | 4 | 30 | >30 时压到 30 | 120（4x） |
| 40–60 | 3 | 40 | >40 时压到 40 | 120（3x） |
| 60–120 | 2 | 60 | >60 时压到 60 | 120（2x） |
| >120 | 2 | 60 | 压到 60 | 120（2x） |
| 25–30（J=4） | 4 | 30 | 压不到（f<30） | 100–120，cap-limited |
| <40（J=3） | 3 | 40 | 压不到（f<40） | 3f = 90–117，cap-limited |

- 35 fps：k=4、target=30、回压 35→30、输出 120（**4x**）；
  若 `--df-quality-cap 3`，则 k=3、输出 105、cap-limited。
- 45/50 fps：k=3、target=40、回压到 40、输出 120；游戏实际按 40 fps 跑。
- 70 fps：k=2、target=60、回压到 60、输出 120。
- 30 fps：k=4、target=30，正好 120。
- 这就是单卡 FG 的形态：**k 决定目标输入率，Present 队列把游戏压到该速率，
  输出恒为 C**；不是“3×原始输入”再丢帧。

**滞回**：`k` 只在 `f_est` 跨过 `C/k` 边界并持续 2 个窗口时 ±1；
40/60 边界留 ±2–5% 死区，epoch 内不换。

> **跨档的内容速度跳变**：k 从 4→3（40 fps）时 input_target 从 30→40；
> k 从 3→2（60 fps）时 40→60。输出仍是 C，但内容更新速度会跳一次。
> 这是整数 k + 固定 C 的算术结果，滞回只能避免来回抖，不能消除这一次跳。
> 如果需要内容速度也连续，只能用 no-bp fallback（输出 k·f）。

### 5.3 cap-limited / no-bp fallback

**no-bp fallback（回压不可用/关闭）**：不要用 C-target 的 `ceil`（会过供）。
用 `k = clamp(floor(C/f_est), 2, J_eff)`，不回压，输出 `k·f`（≤C）：

| 输入 | k | 输出 |
|---|---|---|
| 30 | 4 | 120 |
| 32 | 3 | 96 |
| 35 | 3 | 105 |
| 40 | 3 | 120 |
| 45 | 2 | 90 |
| 50 | 2 | 100 |
| 60 | 2 | 120 |

- **cap-limited**（C-target 可用但 `J*f < C`）：
  - `J_eff=3`、输入 30–40：k=3，target=40 但 f<40，压不到 120；
    输出 3f（90–117），**不回压**，日志/OSD 说明“4x 被禁用”；
    `--df-allow-4x` 恢复 120。
  - `J_eff=4`、输入 25–30：k=4，target=30 但 f<30，输出 4f（100–120）；
    v1 先如实报告；`m`/降 C 的 q 优化留 v1.1。
- 输入 <20：建议 1:1 直通或降分辨率；不要硬撑 k>J。
- `C<R` 时优先 `C=R/n`（120/60/40/30）；非整除接受 Bresenham 的 2 vb 图案。

### 5.4 `frameRenderTime`

| 场景 | 取值 |
|---|---|
| M1（无 presenter，输入驱动） | `max(k*m*V, T_est)`；k 固定时即 lock_frame v30 的 `max(plan, median)` |
| M2+（presenter 槽驱动） | `k*m*V`（批次正好占 k*m 个 vblank） |
| cap-limited | `T_est`（不用 k*V 反压输入） |

- 输入测速只用 `frame_qpc_ms`；不要用 consumer Present 阻塞时间。
- 一批的预算必须覆盖该批 `k*m` 个 vblank；不要把“下一帧间隔”喂给当前批。

### 5.5 epoch 状态机

```text
INIT → RUNNING ⇄ COAST(≤2) → STALLED(>800ms 无发布/连续 8 次 pair miss)
                 ↑                │
                 └── RESYNC ←─────┘

RUNNING: 正常 ready/tick
COAST:   无 ready；复用 last inputs；不推进 df_presented_seq
STALLED: 不刷 Present；不 ACK 不存在的帧；producer 停止时回压自动关闭
RESYNC:  producer 恢复；重锚 next_tick；保留 epoch k（除非输入跨档）
```

- k 变化只在 `RUNNING` 且上一批已排空；`COAST/STALLED` 不改 k。
- `switch loss` 只在真实 Present 后采样；coast/丢弃不计入。

---

## 6. Presenter / ready queue

### 6.1 tick 锚定

- 优先：`IDXGISwapChain2::GetFrameLatencyWaitableObject` 或 `IDXGIOutput::WaitForVBlank`；
- 回退：`DwmFlush()`；再回退：高分辨率 waitable timer + QPC 自旋（最后 0.3 ms）；
- tick 之间用 `next_tick += slot`（slot=k*m*V）；错过 tick **不补**，直接重锚；
- **k 改变后**：`next_tick = now + new_slot`，不要沿用旧 `next_tick`（否则会多/少一个 vblank）；
- 记录 tick p50/p95/p99；p99 超过 0.5 ms 要查。

### 6.2 每 tick

```cpp
while (ready_q.size() > Q) drop_oldest_and_ack();   // 先处理积压
r = ready_q.take_oldest(now + 0.5);                 // FIFO，保持内容顺序
if (!r) {
    if (have_last && ++coast_run <= 2) present_reuse(last_inputs, epoch_k);
    else { ++underfill; wait_publication_or_timeout(next_tick + slot); continue; }
} else {
    coast_run = 0;
    present_batch(r, epoch_k);
}
advance_presented_if_needed();   // Present 返回后（max，不倒退）
next_tick = max(now, next_tick) + slot;
if (now - next_tick > 2*slot) next_tick = now + slot;  // 大迟到重锚
```

### 6.3 ready queue

- 深度 `Q_ready`（1/2）；**FIFO，按 `pub_seq` 单调**；超深**丢最旧**：即使丢，也要推进 `df_presented_seq` 并 signal；
- 入队：capture 完成 copy/decode 后；带 `pub_seq/game_qpc_ms/fence`；比 `df_presented_seq` 旧的帧直接丢弃并推进；
- 出队：presenter 取**最旧且不晚于 tick**的项；不要取最新，否则积压时会跳内容；
- 资源生命周期：`gpu_throttle` 等上一批退休后释放；不得提前复用；
- UI patch：coast 复用上一帧；新 ready 帧用其自己的 patch；不重新 synth。

### 6.4 水位推进（必须实现）

| 事件 | `df_copied_seq` | `df_presented_seq` | signal ack |
|---|---|---|---|
| 拷贝/解码完成 | 推进 | — | 否 |
| Present 返回 | — | 推进 | 是 |
| ready 队列丢最旧 | — | 推进 | 是 |
| slot gate 丢帧（未拷贝） | 推进 | 推进 | 是 |
| pair miss drain | 推进（该帧不再用） | 推进 | 是 |
| coast | — | — | 否 |

> 任何“不会呈现”的 publication 都必须推进 `df_presented_seq`，否则 producer 会等满
> deadline 后跳过帧，表现为输入掉帧。
>
> `df_presented_seq` / `df_copied_seq` **只增不减**。如果 presenter 手上有一个比
> 当前 presented 更旧的 ready 帧（因为中间有帧被丢弃），Present 后不要把水位回退；
> 用 `max(current, seq)`。producer 只用 presented 的单调性做信用。
>
> 两个水位是 64-bit、跨进程共享；读写用对齐的原子/内存屏障（或 seqlock），
> 不要用普通非原子读写。presenter 与 capture 都可能推进 presented，必须用
> `InterlockedCompareExchange64` 做单调 max。

### 6.5 UI / XeLL / present id

- 每次 Present（含 coast）`present_id` 递增；XeLL 标记按现有顺序；
- coast 复用 color/MV/depth/UI，不 reset history；
---

## 7. 算法实现审计（实现前必须逐条确认）

### 7.1 已解决的实现级问题

| # | 问题 | 结论/实现要求 |
|---|---|---|
| A1 | 回压用“拷贝完成”还是“呈现完成” | **必须用 `df_presented_seq`**；拷贝完成只写 `df_copied_seq`。否则 producer 会比显示端快，回压失效 |
| A2 | 先 publish 还是先等信用 | **先 prepare_copy，再等信用，最后 publish_metadata**；metadata 在真实 Present 前，配对安全 |
| A3 | 等待会不会卡死游戏 | 事件等待 + 心跳 + deadline；超时跳过当前帧；连续 3 次 timeout 关闭回压 1 s |
| A4 | 等待会不会忙等 | 不用 spin；`WaitForSingleObject` 最多 2 ms 分片；presenter 推进后 signal |
| A5 | k 在 40/60 跨档的抖动/内容跳 | 用 C-target + ±2–5% 死区；epoch 内不变；跨档一次跳不可避免 |
| A6 | 4x 画质 | v1 默认允许 4x（30–40 必须）；`--df-quality-cap 3` 可禁；禁用时 30–39 输出 3f（90–117），必须日志/OSD 说明 |
| A7 | cap-limited 的 m | v1 取 m=1；`J*f < C` 时如实输出 k*f，不硬撑 k>J；m/q 优化留 v1.1 |
| A8 | 输入 >60 fps | C-target k=2、target=60、回压到 60、输出 120；不需要 slot gate 大丢帧 |
| A9 | `frameRenderTime` 反馈环 | 只用 producer `frame_qpc_ms` 测 T；paced 用 `k*m*V`；unpaced 用 `max(k*m*V,T)` |
| A10 | 切换成本 | epoch 内不换；真实 Present 后采样 `framesPresented`；loss>0.5 加驻留/禁用 carry |
| A11 | pair miss | 瞬时用上一组有效输入 coast，不 1X、不 reset；连续 8 次才 1X |
| A12 | 资源生命周期 | ready 项持有本地资源；`gpu_throttle` 等上一批退休；ACK 只在安全后 |
| A13 | 协议混用 | 独立 mapping/magic/version/flavor；不匹配直接拒绝 |
| A14 | presenter tick 漂移 | DXGI waitable/DwmFlush 锚 vblank；QPC 只做超时；错过不补 |
| A15 | 回压计数溢出 | `pub_seq/presented_seq` 用 `uint64_t`；`pending = next - presented` 无符号差，presented 不得超过 pub_seq |
| A16 | ready queue 取最新还是最旧 | **FIFO 取最旧**；积压丢最旧。取最新会跳内容、presented 乱序 |
| A17 | 等信用期间 ONLY_NOW 资源失效 / 配对 miss | **先占安全槽 + prepare_copy，再等信用，最后 publish_metadata**；metadata 在真实 Present 前 |
| A18 | 跨进程读 `pub_seq`/水位撕裂 | 64-bit 对齐 + 原子/seqlock；presented 用单调 max；session 变化重新起锚 |

### 7.2 仍需实机确认的假设

| # | 假设 | 验证 |
|---|---|---|
| B1 | 这份 pacer 的 switch loss ≈1 张 | 40/35/45 各切 10 次，统计 `framesPresented` |
| B2 | 4x 在 30–34 的观感可接受 | CP2077/PBZ 边缘/重影 A/B |
| B3 | Q_ready=2 的延迟收益值得 | Q=1 vs 2，HITCH/age/bp_wait |
| B4 | Reflex/XeLL 与队列回压不冲突 | 40/50/60 三档 `bp_wait` + 游戏帧时间 |
| B5 | WGC 抖动被 presenter 吸收 | tick p99、coast/s、queue depth |
| B6 | coast 复用 UI patch 无小 UI 抖动 | UI 开关/移动 UI 场景 |

### 7.3 必须写的单元/仿真检查

1. `m/k` 公式：slots=1.4/1.5/2.6/3.5/4.5/5.71，J=2/3/4，C=R/90/60；
2. 输入 30/35/40/45/50/70/100 的 C-target k、input_target、输出、q/hold；
3. 回压信用：pending/Q_target、presented 推进、丢帧推进、超时；
4. 回压死锁：consumer 不推进 presented → producer 超时跳过，不永久阻塞；
5. presenter：tick 错过、coast≤2、Q 溢出、大迟到重锚；
6. k 切换：epoch 边界、switch loss、coast 不改 k；
7. 协议：magic/version/flavor/session 不匹配拒绝；
8. 水位回绕：pub_seq 接近 UINT64_MAX（无符号差仍正确）。

---

## 8. 文件级改动清单

> 以下路径均在 `dynamic_frame/` 内；从 lock_frame 复制后修改，不引用原目录。

### 8.1 协议/生产端

| 文件 | 改动 |
|---|---|
| `include/mgpu_shared.h` | 复制布局；改 magic/version/mapping 名；追加 §2.1 字段；加 `df_ack` 事件名常量 |
| `producer/producer.cpp` | `MgpuProducerPresent`：claim_safe_slot → prepare_copy → 等信用 → publish_metadata；`df_backpressure_ok()`；`skip_frame()`；超时/心跳/日志；session 变化重置 |
| `producer/` 其他 | 保持 MV/depth codec、UI patch、StreamPercent、fence/ACK；只改协议字段与回压 |
| `faker_fg/backend_xefg.cpp` | 保持 Present 路径调用 producer；不新增固定 sleep；Flavor 校验；ack 事件句柄生命周期 |
| `faker_fg/*.ini` | `Flavor=dynamic_frame`；回压默认 on；日志前缀 |

### 8.2 Consumer

| 文件 | 改动 |
|---|---|
| `modules/020_state_overlay.inc` | df 配置/状态：policy、Q_ready、Q_target、allow_4x、bp 开关 |
| `modules/030_devices_capture_fg.inc` | 保持 XeFG 初始化/tag；k 初值来自 df 控制器 |
| `modules/040_cadence.inc` | 保留 `rt auto` fallback；`170_df_control` 提供 k/m/frameRenderTime |
| `modules/130_input_cache.inc` / `060_frame_io.inc` | `df_copied_seq` 推进；ready 入队；`consumed[]` 仍按现有退休后 ACK |
| `modules/140_frame.inc` | 抽出 `present_batch`；coast/pair 降级；`df_presented_seq` 在 Present 后推进 |
| `modules/160_main.inc` | capture loop → ready queue；presenter loop/tick；CLI `--df-*` |
| `modules/170_df_control.inc` | 新增：T_est、C-target k、40/60 滞回、switch loss、q/hold/age |
| `modules/180_df_present.inc` | 新增：ready queue、vblank 锚、coast/drop、present 调度 |
| `modules/190_df_backpressure.inc` | 新增：consumer 侧水位/心跳/ack event/session |
| `modules/085_ui_unblend.inc` | coast 复用 patch；不重新 LUT |
| `ui/` | `dynamic_frame_ui.exe`：安装/备份/Flavor 校验/profile/策略选择/诊断 |

### 8.3 构建/发布/测试

| 文件 | 改动 |
|---|---|
| `build.sh` / `build.bat` | 只编译 dynamic_frame；产物改名；不引用 `../lock_frame` |
| `release.sh` | `dist/dynamic_frame-<ver>.zip`；manifest flavor/协议/构建哈希 |
| `tests/cadence_core/sim.cpp` | 复制并加 30–50/自由渲染/回压 pattern；加控制器单测 |
| `scripts/` | 诊断包、日志检查、A/B 脚本 |
| `docs/` | 本文、`PROTOCOL.md`、`TESTPLAN.md`、`RELEASE.md` |

---

## 9. 实现顺序（按提交拆分）

| 提交 | 内容 | 可验证结果 |
|---|---|---|
| **C0** | 新建 workspace + fork + rename + 独立 mapping/magic/flavor；build/release | 基线 40/3x 可跑；lock_frame 组件无法 attach |
| **C1** | 协议字段 + consumer 写心跳/水位；producer 读但**不等待** | 字段/日志正确；行为不变 |
| **C2** | ready queue + presenter（Q=1），固定 3x，paced `k*V`；**先不加回压** | 40 锁定 out 120/120；50 输出 120 但丢 ~20% 输入（基线） |
| **C3** | producer Present 回压（claim_safe_slot → prepare_copy → 等信用 → publish_metadata）；presenter 固定 3x | 50 输入被压到 40、输出 120；40 锁定 bp≈0；杀 consumer 解压 |
| **C4** | epoch C-target（`k=ceil(C/f)`/滞回）；Q=1；30–50 | 30–50 输出≈120；35 用 4x/压到30；quality-cap 35→105；无连续 hold |
| **C5** | Q=2、quality-cap/no-bp、4x 画质 cap、UI/profile | 30–39 的 4x 是否可接受；不需要 4x 时输出如实 |
| **C6** | 长跑/故障注入/发布包 | DoD §0 全绿 |

---

## 10. 测试计划

### 10.1 离线/单元（Linux 可跑）

- 复制 `tests/cadence_core/sim.cpp`，增加：
  - `steady30/35/40/45/50/60/70/100`；
  - `walk30-50`（随机游走）、`step40-30-50`、`burst`；
  - `credit` 模拟：presented 推进、丢帧、超时、Q_target；
  - presenter tick 模拟：错过 tick、coast、Q 溢出、重锚。
- 通过标准：
  - 输出不超过 C；k 切换≤1/epoch；q 与表一致；
  - 回压不会永久阻塞；presented 不倒退；
  - `m/k` 边界不出现 k=1/0；k>J 不出现。

### 10.2 实机场景（CP2077 4K/120 为主，PBZ 抽测）

| 场景 | 输入 | 策略 | 观察 |
|---|---|---|---|
| S1 | 锁 40 | C-target | **基准**：pair exact、out 120/120、bp≈0、q≈0 |
| S2 | 不锁，约 40 | C-target | bp 轻推、输出稳定、无连续 hold |
| S3 | 35 | C-target / quality-cap | 4x+压到30→120；quality-cap→105 |
| S4 | 30 | C-target（4x） | 输出 120；4x 边缘/重影主观 |
| S5 | 45 | C-target | 3x+压到40→120；主观 A/B |
| S6 | 50 | C-target | 3x+压到40→120；bp_wait 出现 |
| S7 | 50–70 | C-target | k=3/2，压到 40/60；输出 120；内容步进可接受 |
| S8 | 30–50 快速变化 | C-target | 跨 40/60 档不抖动；epoch 切换≤1/s |

### 10.3 故障注入

| 注入 | 期望 |
|---|---|
| 杀 consumer | 3 s 内 producer 解压；游戏恢复；日志 `bp lost` |
| 杀 producer | consumer 进入 STALLED，不刷 Present；恢复后 RESYNC |
| 游戏 alt-tab / 加载 | 不等待、不 coast 到黑屏；恢复后重锚 |
| 改分辨率/HDR/UI 开关 | UI/颜色路径不崩；pair 恢复 |
| consumer 卡 GPU（人为 load） | bp 生效、输入下降；无 slot 覆盖 |
| 协议混用（lock_frame producer） | consumer 拒绝，日志 flavor mismatch |
| consumer 重启 | session 变化；producer 重置信用；无旧水位残留 |

### 10.4 验收矩阵

| 指标 | 目标 |
|---|---|
| pair | ≥99.5%，稳态 `exact` |
| overhead | ≤5%（不含 FG 启动） |
| `bp_wait` | 40 锁≈0；50 自由渲染出现且输入≈40 |
| `presents/vblanks` | C-target ≈1；quality-cap <1 时如实报告 |
| hold | 无连续 >2；C-target 回压后 q≈0；quality-cap <40 允许均匀 hold |
| switch | epoch 内 0；跨档 ≤1/s |
| latency | Q=1 ≤ lock_frame+1 帧；Q=2 ≤ +2 帧 |
| 稳定性 | 30 min 无泄漏/崩溃/水位异常 |

### 10.5 日志字段

```text
df: policy=c-target C=120 k=3 m=1 target_q=3 allow4x=1
df: in=36.2 fps (27.6ms) slots=3.31 q=0.094
df: out: presents=... vblanks=... hold1/2/3+=...
df: queue: depth min/mean/max coast/s drop/s age p50/p95
df: bp: pending min/mean/max wait p50/p95 timeout/s enabled session
df: pair: exact/no_slot/...  ui: patch/fresh  overhead: ...
```

---

## 11. 风险、回退与不采纳

### 11.1 风险

| 风险 | 影响 | 对策 |
|---|---|---|
| 回压等待卡住游戏 | 严重 | prepare_copy 后等信用，再 publish_metadata；事件；心跳；deadline；连续 timeout 关闭 |
| 回压与 Reflex/游戏限帧冲突 | 延迟/双重限帧 | 队列守卫而非固定限速；游戏限帧优先；`bp_wait` 观测 |
| `df_presented_seq` 不推进 | producer 反复 timeout/掉帧 | 所有“不呈现”路径都推进；单测覆盖 |
| Q=2 延迟 | 手感 | 默认 Q=1；`--df-latency smooth` 才 Q=2 |
| 4x 画质 | 30–34 观感差 | 默认允许但 A/B；`--df-quality-cap 3` |
| k 跨档阈值不合适 | 40/60 跨档抖动/内容跳 | ±2–5% 滞回；E2 调参；epoch |
| switch loss >1 | 输出低于理论 | 学习/加驻留；退回固定 k |
| WGC/pair miss | coast/1X | 瞬时 coast；连续 8 次才 1X |
| UI patch 过期 | HUD 残影 | coast 复用 patch；必要时重 synth |
| 协议混用 | 读错数据 | 独立 mapping/magic/flavor/version |
| 独立 workspace 漂移 | 两边 bug 不同步 | 只共享“已验证结论”，不共享代码；各自回归 |

### 11.2 回退

- `--df-backpressure off` → 不等待，slot gate 兜底；
- `--df-fixed 3x/4x` → 固定 k + `rt auto`（lock_frame 行为）；
- `--df-queue 1` → 最低延迟；
- 回退到上一版 `dynamic_frame` 二进制/包；
- 卸载 dynamic_frame → 恢复原 dxgi/nvngx 备份；lock_frame 可重新安装。

### 11.3 不采纳

| 候选 | 原因 |
|---|---|
| 在 dynamic_frame 里 include/link lock_frame | 双版本耦合；用户明确要求独立 |
| 固定 `desired_input_fps` 作为唯一回压 | 第二个限帧器；与 Reflex 冲突；不能反映 consumer 消费能力 |
| 逐帧 Bresenham 无 hold | 切换成本高，实测更差 |
| 用 `df_copied_seq` 做回压 | consumer 可堆 ready 队列，回压失效 |
| 发布后无限等待 | 可能卡死游戏；必须 deadline/心跳 |
| out-clock 缓存 WGC 捕获帧 | 破坏 prefetch |
| MFG + VRR | 双闭环 |

---

## 12. 实现前最后检查清单

- [ ] `dynamic_frame/` 构建不出现 `../lock_frame` 路径/符号；
- [ ] mapping 名/magic/version/flavor 与 lock_frame 不同；
- [ ] `df_presented_seq` 在所有“不呈现”路径都推进；
- [ ] producer 先 prepare_copy，再等信用，最后 publish_metadata；有 deadline/心跳/超时降级；
- [ ] presenter 锚 vblank；无 busy spin；错过 tick 不补；
- [ ] C-target k/40–60 滞回、cap-limited 有单测；
- [ ] Q=1/2、bp on/off、fixed 3x 都有运行时开关；
- [ ] 40/50/35/30/45 五个场景的日志字段齐全；
- [ ] 杀 consumer/杀 producer/协议混用 三个故障注入通过；
- [ ] UI 安装/卸载/备份/Flavor 校验可用。

---

## 13. 低延迟技术范围（v1）

### 13.1 单卡 FG 特性取舍

| 特性 | v1 | 说明 |
|---|---|---|
| present 队列/回压 | ✅ | producer `df_presented_seq` 信用 |
| vblank presenter | ✅ | 固定输出节拍 |
| frame latency waitable / max latency | ✅ | presenter 用 swapchain waitable；`SetMaximumFrameLatency(1/2)` |
| XeLL 标记 | ✅ 保留 | `minimumIntervalUs=0`；sleep 在 A 卡为空，但标记必须发 |
| XeLL `INPUT_SAMPLE`/frames reports | 可选 P2 | 只读观测，不影响行为 |
| Reflex `SetSleepMode`/sleep | ❌ | 不接管；游戏已有 Reflex 时不破坏 |
| Reflex `SetReflexSync(k)` | ❌ P2 | NVIDIA 渲染卡 + 游戏支持 Reflex 时，告诉它 FG 倍率 |
| Anti-Lag 2 | ❌ | 看不到 consumer 的生成帧，不推荐 |
| Reflex Analyzer | ❌ | 看不到 consumer swapchain，不适用 |
| VRR | ❌ | MFG 时保持关闭 |
| Strict frame token | ❌ P2 | 配对率下降时再 A/B |
| 每帧换 k | ❌ | C-target 只在 40/60 跨档 |

### 13.2 Reflex / Anti-Lag 2 的落地方式

- **Reflex**：只在游戏进程内生效；consumer 不参与。若游戏已启用 Reflex，
  producer 回压只做队列守卫，不写 `minimumIntervalUs`，避免双重限帧。
  P2 可在 producer/fakerFG 侧转发/调用 `SetReflexSync(k)`，让 Reflex 知道 FG 倍率；
  但跨卡传输/FG 队列延迟仍不在 Reflex 模型里，不能把它当完整低延迟方案。
- **Anti-Lag 2**：AMD 游戏侧 API；通过游戏 swapchain 的重复 frame id 识别生成帧。
  我们的生成帧在 consumer swapchain，AL2 看不到，默认不引入。
- **XeLL**：consumer 已在用；`xellSleep` 在 A 卡为空，但 6 个 required marker 是
  XeFG 的时钟，不能跳过。可补 `INPUT_SAMPLE`/frames reports 观测。
- **Reflex Analyzer / click→photon**：不适用（两个 swapchain）；用内部
  `input sample → producer publish → consumer ready → present` 时间戳做端到端 p50/p95。

### 13.3 “物理双卡、逻辑单卡”

- producer/fakerFG = 游戏侧前端；consumer = FG 后端；两者是一条逻辑管线。
- 单一输出时钟（consumer presenter）、单一输入限速 owner（游戏限帧/Reflex 或 producer 回压）、
  单一帧身份/时钟（`frame_qpc_ms` 输入，vblank 输出）。
- 这是 dynamic_frame 把控制面放在 producer 回压 + consumer presenter 的原因；
  未来若要让 consumer 拥有唯一可见 swapchain/隐藏游戏窗口，需单独评估 WGC/兼容性，
  不作为 v1。

## 14. 一句话

> **v1 的骨架是：独立 dynamic_frame 工作空间；producer 按 `df_presented_seq` 做
> Present 队列信用回压；consumer 用 ready 队列 + vblank presenter 消费；C-target
> 选 k（30–40→4x/压30，40–60→3x/压40，60+→2x/压60）；所有“不呈现”的帧都归还信用。
> 先做 C0–C4，再谈 quality-cap/no-bp 和调参。**




