# FSR3 FG 的单卡控制实现：读源码 + 对映到我们的问题（2026-11-28）

> 源码：`third_party/FidelityFX-SDK-2.4.0/Kits/FidelityFX/framegeneration/fsr3/`
> （`dx12/FrameInterpolationSwapchainDX12.{h,cpp}` 2641 行 + `include/ffx_framegeneration_api_types.h`）
> 结论先行：**它解决的是"提交节拍与队列深度"，不解决"速率决定"**——后者它交给 app 自己限帧。
> 我们有它没有的那一层（`k` 的裁定 + credit），它有我们缺的两层（逐输出 deadline、结构性 1 帧前瞻）。

## 1. 它到底怎么控制（五个机制，都有行号）

### 1.1 独立 presenter 线程（不是 app 线程）

```cpp
SetThreadDescription(presenterThreadHandle, L"AMD FSR Presenter Thread");   // :820
while (!presenter->shutdown) {
    WaitForSingleObject(presenter->presentEvent, INFINITE);                 // :831
    PacingData entry = presenter->scheduledInterpolations;                   // :837
```

app 的 `Present` 只做"排程 + SetEvent"（`:2022-2033`），真正的提交在这个线程里。
**我们的对比**：tick 与 Present 都在主循环同一线程，`P_present` 的阻塞直接串进决策循环。

### 1.2 逐**输出**的 deadline，而不是逐批

```cpp
int64_t targetDelta = (previousPresentQPC + previousDelta) - preWaitQPC;    // :844
uint64_t targetQpc  = previousPresentQpc + frameInfo.presentQpcDelta;       // :783
waitForPerformanceCount(targetQpc, qpcFrequency, timerCaps.wPeriodMin, hybridSpinTime); // :784
```

每张图（Real 与 Interpolated）各有一个 deadline，`presentQpcDelta` 由滚动平均算出：

```cpp
double conservativeAvg = frameTime.getAverage() * 0.5 - frameTime.getVariance() * varianceFactor;  // :887
int64_t deltaToUse     = conservativeAvg - qpcSafetyMargin;                                        // :888
```

- `* 0.5`：**因为一帧真帧出两张**（`Interpolated_1` + `Real`），所以每个输出的间距是半帧；
- `− variance·0.1`：方差越大目标越提前，**宁可早到也不要错过 vblank**；
- `− safetyMarginInMs`（默认 0.1 ms）：给 sleep 精度留余量（官方注释：
  "larger varianceFactor or safetyMarginInMs results in higher variance"）。

### 1.3 滚动平均 + 超时重置（吸收单次 hitch）

```cpp
SimpleMovingAverage<10, double> frameTime{};                    // :822  10 个样本
if ((deltaQpc > 0.1s * freq) || presenter->resetTimer) frameTime.reset();  // :870-874
```

> 0.1 s 以上的间隔视为"场景切换/卡顿"，直接清空平均，不让它污染节拍。

### 1.4 sleep + 自旋的混合等待（`waitForPerformanceCount`，Helpers.cpp:45-73）

```cpp
while (millis > spinTime * timerResolution) {      // 还早 → Sleep，提前 spinTime 个单位醒
    timeBeginPeriod(timerResolution); Sleep(millis - timerResolution*spinTime); timeEndPeriod(...);
}
do { QueryPerformanceCounter(&currentCount); } while (currentCount < targetCount);  // 最后自旋
```

`hybridSpinTime` 默认 2（timer resolution 单位），注释写明"低于 1 会频繁 overshoot"。

### 1.5 结构性 1 帧前瞻（这才是我们缺的那条）

```cpp
PacingData frames[FrameType::Count];        // 只有 2 个槽：Real + Interpolated_1
nextPresentWaitValue = entry.numFramesSentForPresentationBase;   // :2041
// 下一次 Present 会等这个值 → app 最多领先 1 帧
```

再加上公开 API `waitForPresents()`（`:1634`）把 game/interp/present 三条 fence 都等掉：
app 想自己限速时调它。**结果：队列深度由结构保证是 1 帧，不是一个可调参数。**

### 1.6 速率决定？它不做

- FI 固定 **2x**（`Interpolated_1 + Real` 各一张），没有 `k` 的概念；
- 2.4.0 里**没有** `maxRenderFrameRate`（那是早期版本/UE 插件里的东西）；
- 官方 sample 的做法是**让 app 自己限帧**（"Set app fps cap to 33.33ms"），
  这样 2f 正好落回面板节拍。

⇒ "怎么决定渲染率"这一层，**FSR3 根本不在库里做**；我们用自己的 credit + `k = ceil(R/f_cap)`，
   比它多一层，而且我们的做法是必要的（我们无法要求游戏自己限帧）。

## 2. 它文档里写下的失效模式（和我们的 T6 同源）

`ffx_framegeneration_api_types.h:26-56` 原话：

```text
Example #1 - Actual Game Cutscene …
- Default Tuning now gets stuck at targeting ~33ms after panning to a complex scene.
  GPU utilization significantly lower in this case.
- Tuning Set B and Tuning Set A are able to recover close to ~19ms …
```

**这就是"反馈只看自己的输出 → 锁到一个慢状态"**：复杂场景把 10 样本平均拉高，之后即使场景变简单，
目标仍停在 33 ms（因为目标就是从平均推出来的）。他们的补救是**非对称调参**（更早的目标），
不是状态机。

我们的同源 bug 是 f_cpu 陈旧导致卡在 k=2（第五轮 T6），补救是**独立测量**（校准）。
两条经验可以合并成一句：

> 任何"从自己的输出反推目标"的环都需要一个**独立的观测**；没有独立观测时，至少要把目标
> **往早/往小偏**（非对称），否则会锁在慢状态。

## 3. 我们能直接借的三件事（按价值排序）

### P1 结构性队列深度（对应我们的 `pending` 4–6 帧）

FSR3 用两个 pacing 槽把"app 领先量"钉死在 1 帧；我们用一个按速率发牌的 token bucket，
允许 4–6 帧积压（第五轮估算 80–150 ms，是延迟的最大单项）。

**改法**：credit 从"按速率发牌"改成 **"按深度发牌 + 速率上限"**（两者取更严的那个）：

```text
允许发布当且仅当 pending < Q_max      Q_max = 1 或 2（可调，默认 2）
并且速率不超过 C/k                     保留现有的 token bucket 作为上限
```

**预期**：`K_pending` 4–6 → ≤2；`hold3` 不降（第五轮 T5 已经证明 `--df-queue 1` 在本机没坏处，
`alt` 反而 54→39/1k）。**代价**：抖动吸收变少（输入抖动会直接体现为 under-supply）。

### P2 逐输出 deadline 的"均分"思想（我们只有一半）

FSR3 是"一张真帧拆成两个 Present"，所以它自己能控制两个输出的间距（平均/2）。
我们是"一次 Present 由 XeFG 内部展开 k 张"，**批内间距完全在库内部**，我们只能通过
`frameRenderTime` 影响它。

所以在 XeFG 架构下 P2 只能做到：

1. 保证 `frameRenderTime` 与 tick 一致（我们现在稳态是对的：25.0 ms = 3 vb）；
2. **在速率变化瞬间不要喂 raw**（第五轮已记录：`auto` 模式在 `game_rate_moving()` 时喂 33.3 ms
   给一个 25 ms 的 tick，差整整 1 vblank）。这是唯一还在我们手里的旋钮。

若将来要真正实现"逐输出均分"，只有一条路：**放弃 XeFG 的 k 展开，改成我们自己插值 + 每输出
一次 Present**（即 `--fg warp` 的结构 + FSR3 式 pacer）。那是架构级决定，不在本轮。

### P3 它的 pacing 可视化（我们有 OSD，没画这个）

`FrameInterpolationSwapchainDX12_DebugPacing.{h,cpp}` + HLSL：在画面上画 target/actual 的
pacing 线。我们的 `070_osd.inc` 已有 OSD 基础设施，加一条"target vs actual present interval"
曲线成本很低，而且是**唯一能肉眼看出节拍偏差**的手段（日志只能事后算）。

## 4. 不能借的部分（避免走错方向）

| 想法 | 为什么不行 |
|---|---|
| "让 FSR3 的 pacer 来决定 k" | 它没有 k；固定 2x |
| "套用它的 `* 0.5` 均分" | 我们一次 Present 出 k 张，间距在 XeFG 内部 |
| "用它来解决非整除档的 beat" | 它也要求 2f = 面板刷新（sample 里靠 app 限帧）；固定刷新下同样躲不掉 |
| "用它的 `waitForPresents()` 当 credit" | 它等的是**自己 swapchain 的**三条 fence；我们的 credit 要跨进程约束 producer |

## 5. 一句话

> FSR3 的 FI 把"**提交节拍**"和"**队列深度**"做成了结构（独立线程 + 逐输出 deadline +
> 2 槽前瞻），但把"**速率决定**"留给了 app。我们正好相反：速率决定做得比它细（校准 + 闭式 k），
> 提交节拍与队列深度还是软的（tick 在主线程、积压 4–6 帧）。
> **下一步应当借它的是 P1（深度硬边界）和 P3（pacing 可视化），P2 只能在 `frameRenderTime`
> 上做文章，除非改变架构。**

## 6. 附带一个解释 T4 的假设：`DwmFlush` 是"等到"vblank，不是"在 vblank 前"

FSR3 的余量是**负向**的：`delta - safetyMargin - variance·factor`，即**提前**提交，宁可早一点
到也不要错过 vblank。

我们用 `--df-vblank` 时的锚是 `DwmFlush()` —— 它**等到**合成器下一次 vblank 才返回，于是
我们是在 vblank *之后*才去 Present，离**下一个** vblank 只剩不到 8.33 ms；任何一点抖动就只能
落到再下一个。这与 FSR3 的偏置方向正好相反。

**可测假设**：在 `--df-vblank` 下把 tick 目标改成 `下次 vblank − margin`（margin ≈ 0.5–1 ms，
对应 FSR3 的 0.1–0.75 ms 安全边距），`hold` 的 ±1 vb 应当减少。第五轮 T4 用的是"vblank 之后"
的锚，所以那组数据**不能**用来否定"锚定"这个方向本身。
