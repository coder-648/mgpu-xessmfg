// ============================================================================
//  mgpu_xessmfg / runtime / flip_buffer_clock.h
//
//  ⚠ 路线 A / M5：**回退专用**（fallback only）—— 自 M2 起批内节奏由上游
//    `sdk_pacing` 的 flip queue 决定（`mfg_pacing_host.h`）。本时钟只在
//    `MGPU_XEFG_PACING=self` / 上游失败 / 无上游树的构建里作为 self flip queue 的
//    节拍源使用；纯核、Linux 可单测，所以保留（它也是 `MGPU_METER_GRID=buf` 的实现）。
//
//  **帧级 flip 的"抖动缓冲时钟"**（纯核，无平台依赖，Linux 可单测）。
//
//  为什么需要它（2026-12-08 的结论，见 docs/findings/FLIP_QUEUE_MFG_UNLOCKER.md）：
//  当前的 MeterPace 把每张输出"钉到 QPC 网格槽"——**每一帧都必须落格**，于是游戏的
//  交付抖动、GPU 生产/拷贝抖动**全部原样传到屏上**（这正是 gap 卡在 ~10 的下限）。
//  显示侧的通行做法（DLSS-G、MFG-Unlocker 的 flip queue）是把它当**媒体抖动缓冲**：
//
//    率(rate)   = 游戏"交付批"的节奏（平滑批间隔 / outputs），不是我们自己的 flip 节奏；
//    相位(phase)= 每个批首相对上一 flip 加一个 interval，然后**最多 ±kMaximumCorrection**
//                 往目标缓冲深度拉 —— 游戏来早/来晚改变的是**缓冲深度**，不是显示间距；
//    目标(target)= 生产延迟 p90 + 余量，夹在 [buffer 分数 × 批, 容量上限]。
//
//  再叠一层**反自锁**：时钟比游戏快时游戏会被顶住、按我们的 flip 节奏交付，率会把这个
//  节奏学下来（lock-in）。coupled / deep / kept 是推断规则；compensated 是"有证据"规则
//  （宿主测到游戏在 Present 里实际等了多久），有证据时不跑推断。
//
//  语义与 MFG-Unlocker V1.7.1 `source/native/xess/sdk_pacing_meter.h` 的
//  `JitterBufferClock` / `GatePassLead` / `WaitMargin` **逐条对应**（方法名保持同名，
//  便于逐行对照上游）。`Plan()` 的入参含义、内部常量、每条规则的触发条件都未改，
//  只做了：①去平台化（不用 Windows 类型）②命名空间换成 mgpu::runtime。
//
//  ---------------------------------------------------------------------------
//  Portions ported from MFG-Unlocker (https://github.com/dashdogy/MFG-Unlocker)
//  source/native/xess/sdk_pacing_meter.h
//  Copyright (c) 2026 Michael Robles — MIT License (see NOTICE).
//  ---------------------------------------------------------------------------
//
//  用法（纯核）：每个 XeFG owner 一个时钟；每张输出帧调一次 Plan()，用返回的 ns 作为
//  "该帧应当 flip 的时刻"。批首额外传 submit（本批交付时刻）与 outputs（= k），
//  宿主若能测到"游戏在 Present 里等了多久"就传 gameWaitNs（否则 -1 走推断规则）。
//
//  纯 C++17、无 IO、无锁、无分配；单测 tests/test_flip_buffer_clock.cpp。
// ============================================================================
#ifndef MGPU_RUNTIME_FLIP_BUFFER_CLOCK_H
#define MGPU_RUNTIME_FLIP_BUFFER_CLOCK_H

#include <algorithm>
#include <array>
#include <cmath>
#include <cstddef>
#include <cstdint>

namespace mgpu::runtime {

// ---------------------------------------------------------------------------
// 时钟本体
// ---------------------------------------------------------------------------
class FlipBufferClock {
public:
    // 一个批间隔的合法范围（太小=异常输入，太大=停顿/暂停），以及单帧最多被 hold 多久。
    static constexpr int64_t kMinimumDelta = 1000000;    // 1 ms
    static constexpr int64_t kMaximumDelta = 250000000;  // 250 ms
    static constexpr int64_t kMaximumHold = 100000000;   // 100 ms

    // "证据" 门槛：低于它的 gameWait 只算定时器噪声，不算被我们顶住。
    static constexpr int64_t kEvidenceMinimum = 500000;  // 0.5 ms

    // 批首"至少隔多少 interval 才放"（FirstAtReadiness）：0.9 而不是 0.5，
    // 让早到的批首被压在槽位附近（自由跑的游戏抖动以 ~0.33 斜率上屏而不是 ~0.9）。
    static constexpr double kFirstGap = 0.9;

    // 率 / 相位。
    static constexpr double kRateGain = 0.125;            // 1/8 EMA
    static constexpr double kPhaseGain = 0.05;
    static constexpr double kMaximumCorrection = 0.04;    // 每帧最多 ±4%
    static constexpr double kCoupledDecay = 32.0;         // 自锁时每批衰减 1/32
    static constexpr double kCoupledFloor = 4.0;          // 衰减不低于 learned/4
    static constexpr double kMinimumInterval = 1000000.0; // 1 ms（= 1000 输出/秒）
    static constexpr double kFollowTolerance = 0.02;      // handover 在自身节奏 ±2% 内 = 跟随我们

    // deep（缓冲深/整批阻塞）。
    static constexpr double kDeepTolerance = 0.1;
    static constexpr double kDeepCorrection = 0.025;
    static constexpr uint32_t kDeepRun = 3;
    static constexpr int64_t kDeepHoldSlack = 250000;

    // 生产延迟 → 目标。
    static constexpr int64_t kProductionMargin = 2000000; // 2 ms
    static constexpr int64_t kRelaxStep = 100000;
    static constexpr int64_t kTargetFollow = 8;
    static constexpr size_t kProductionWindow = 64;
    static constexpr int64_t kGateBoundSlack = 1500000;   // 1.5 ms

    // hitch（长帧）：>1.5× 当前批 = hitch；孤立才丢；连续 kHitchRun 次则 clamp 到 2× 并重学。
    static constexpr int64_t kHitchNumerator = 3, kHitchDenominator = 2;
    static constexpr uint32_t kHitchRun = 3, kHitchSpacing = 8;
    static constexpr double kCadenceClamp = 2.0;

    // heldprobe（"有东西在 hold 游戏但我们看不见"）：连续 kHeldRun 个批首早于槽位 ≥kHeldSlack。
    static constexpr uint32_t kHeldRun = 5;
    static constexpr int64_t kHeldSlack = 500000;

    // 贴在 floor 连续 kFloorRun 批 ⇒ 判定跑飞、率重启。重启要 handover 本身 > kFloorEscape×floor。
    static constexpr uint32_t kFloorRun = 60;
    static constexpr double kFloorEscape = 1.5;

    // 有证据时：gameWait 占 handover 的 2/5 以上就算"被顶住"（实测被 hold 60–100%、自由跑 <25%）。
    static constexpr int64_t kHeldNumerator = 2, kHeldDenominator = 5;
    static constexpr double kBaselineGain = 0.0625;       // 1/16 EMA

    // pacerfix.1：一个"没被我们 hold"的输出，signal 之后多久才真的 flip（实测 22 µs–2 ms）。
    static constexpr int64_t kMaximumPass = 2000000;

    struct Release {
        int64_t ns{};        // 该帧应当 flip 的时刻
        int64_t interval{};  // 当前每输出间隔
        int64_t latency{};   // slot - submit（本批缓冲深度）
        int64_t target{};    // 目标缓冲深度
        bool held{}, batchStart{}, late{}, hitch{}, coupled{}, deep{}, deepRefused{}, floorReset{};
    };

    void Reset() noexcept {
        // 统计量与"宿主学到的东西"跨 Reset 保留（上游同样如此：floor/fraction/capacity/
        // 计数器/pass/baseline 都是宿主或长期统计的，不是这一轮率的）。
        const auto floor = floor_; const auto fraction = fraction_; const auto buffers = buffers_;
        const auto late = lateFirsts_; const auto hitches = hitches_; const auto coupled = coupled_;
        const auto deep = deep_; const auto kept = kept_;
        const auto firstReady = firstReady_; const auto gapHolds = gapHolds_;
        const auto deepRefused = deepRefused_; const auto floorResets = floorResets_;
        const auto pass = pass_; const auto compensated = compensated_;
        const auto baseline = baseline_; const auto heldSuppressed = heldSuppressed_;
        const auto fixed = fixed_;
        *this = FlipBufferClock{};
        floor_ = floor; fraction_ = fraction; buffers_ = buffers;
        lateFirsts_ = late; hitches_ = hitches; coupled_ = coupled; deep_ = deep;
        kept_ = kept; firstReady_ = firstReady; gapHolds_ = gapHolds;
        deepRefused_ = deepRefused; floorResets_ = floorResets;
        pass_ = pass; compensated_ = compensated; baseline_ = baseline;
        heldSuppressed_ = heldSuppressed;
        fixed_ = fixed;     // I2：冻结的 T 跨 Reset 保留（它是宿主设定，不是本轮率）
    }

    // 下一张输出在"按当前时钟"下最早的释放时刻；<=0 = 还没有 interval（按就绪放行）。
    int64_t Slot(bool first) const noexcept {
        if (!released_ || effective_ <= 0) return 0;
        const int64_t spacing = first && firstReady_
            ? (std::max)(int64_t(kFirstGap * double(effective_)), floor_)
            : effective_;
        return last_ + spacing;
    }

    // 连续 count 张不做闸门的输出（例如由驱动统一排程的批内帧）：下一槽位顺延。
    void AdvanceUngated(uint32_t count) noexcept {
        if (released_ && effective_ > 0 && count) last_ += int64_t(count) * effective_;
    }

    // ---- 宿主设定的旋钮 ----------------------------------------------------
    void SetCapacity(uint32_t buffers) noexcept { buffers_ = buffers; }   // native 链 back buffers
    uint32_t Capacity() const noexcept { return buffers_; }
    void SetFloor(int64_t interval) noexcept {                            // V-Sync 刷新周期（0=VRR）
        floor_ = interval > 0 && interval <= kMaximumHold ? interval : 0;
    }
    void SetBufferFraction(double fraction) noexcept {                    // 目标缓冲 = 多少批
        fraction_ = fraction >= 0.0 && fraction <= 1.0 ? fraction : 0.5;
    }
    // 批首"按就绪放行"（不缓冲，只保证 kFirstGap 间隔）——flip queue 的默认形态。
    void SetFirstAtReadiness(bool ready) noexcept { firstReady_ = ready; }
    bool FirstAtReadiness() const noexcept { return firstReady_; }
    // ★ 目标结构 I2：**把 T 冻结成常数**（0 = 不冻结，走学习）。
    //   抖动缓冲的基石：长期必须 T = 1/(k·R_long)；输入抖动只能进深度、不能进 T。
    //   设了它以后 `Learn()` 不再从单批 delta 里学率（E1 实验与"常数 T"生产形态共用）。
    void SetFixedInterval(int64_t ns) noexcept { fixed_ = ns > 0 ? ns : 0; }
    int64_t FixedInterval() const noexcept { return fixed_; }
    // 没被 hold 的输出 signal 之后要多久才 flip；0 = 未知/由驱动排程。
    void SetPassLatency(int64_t ns) noexcept {
        pass_ = ns > 0 ? (std::min)(ns, kMaximumPass) : 0;
    }
    int64_t PassLatency() const noexcept { return pass_; }
    // 没有任何"驱动级 flip 排程"接管这批（AMD/Intel，或 NVIDIA 关掉 metering）：启用跟随规则。
    void SetUnmetered(bool unmetered) noexcept { unmetered_ = unmetered; }

    // ---- 观测量 ------------------------------------------------------------
    int64_t Interval() const noexcept { return effective_; }
    int64_t Target() const noexcept { return target_; }
    int64_t Latency() const noexcept { return latency_; }
    int64_t Cap() const noexcept { return cap_; }
    int64_t LastHold() const noexcept { return lastHold_; }
    uint64_t LateFirsts() const noexcept { return lateFirsts_; }
    uint64_t Hitches() const noexcept { return hitches_; }
    uint64_t Coupled() const noexcept { return coupled_; }
    uint64_t Deep() const noexcept { return deep_; }
    uint64_t Kept() const noexcept { return kept_; }
    uint64_t DeepRefused() const noexcept { return deepRefused_; }
    uint64_t FloorResets() const noexcept { return floorResets_; }
    uint64_t GapHolds() const noexcept { return gapHolds_; }
    uint64_t Compensated() const noexcept { return compensated_; }
    uint64_t HeldSuppressed() const noexcept { return heldSuppressed_; }
    int64_t WaitBaseline() const noexcept { return int64_t(baseline_); }
    int32_t CorrectionPpm() const noexcept { return int32_t(correction_ * 1e6); }
    int64_t ProductionQuantile(double q) const noexcept {
        if (!productionCount_) return 0;
        std::array<int64_t, kProductionWindow> sorted{};
        for (size_t i = 0; i < productionCount_; ++i) {
            sorted[i] = production_[(productionStart_ + i) % kProductionWindow];
        }
        const size_t k = size_t(q * double(productionCount_ - 1) + 0.5);
        std::nth_element(sorted.begin(), sorted.begin() + k, sorted.begin() + productionCount_);
        return sorted[k];
    }


    // -----------------------------------------------------------------------
    //  每张输出帧调一次。返回的 ns = 该帧应当 flip 的时刻。
    //   ready       : 本帧的拷贝完成时刻（GPU 侧就绪）；<=0 = 无效（Reset 并按就绪放行）
    //   submit      : 本批交付时刻（**仅批首**有意义；批内传 0）
    //   first       : 是否批首
    //   outputs     : 本批输出帧数 = k（插帧数 + 1）
    //   gateSignal  : 上一张输出的闸门 signal 时刻（0=未知；用于判定"就绪被我们自己的闸门挡住"）
    //   coupled     : 上一批的 present 在原生 Present 里阻塞过（交付节奏可能是我们造成的）
    //   full        : 那个阻塞超过"一整批"的闸门
    //   gameWaitNs  : 宿主测到的"游戏在 Present 里等了多久"（-1 = 无证据）
    //   committed   : gate-ahead：闸门在拷贝就绪前已按此槽位 signal（0 = 无）
    //   sleptNs     : 我们自己造成的低延迟 sleep（算进 hold）
    //   hostSleptNs : 宿主测到的 Reflex/XeLL/AntiLag sleep（-1 = 未测；<kEvidenceMinimum = 没睡）
    // -----------------------------------------------------------------------
    Release Plan(int64_t ready, int64_t submit, bool first, uint32_t outputs, int64_t gateSignal = 0,
                 bool coupled = false, bool full = false, int64_t gameWaitNs = -1, int64_t committed = 0,
                 int64_t sleptNs = 0, int64_t hostSleptNs = -1) noexcept {
        Release result{};
        if (ready <= 0 || outputs < 2) { Reset(); result.ns = ready; return result; }
        if (first) {
            result.batchStart = true;
            const bool evidence = gameWaitNs >= 0;
            const int64_t delta = submit - lastSubmit_;
            // 活体改 k（Dynamic MFG）：保持批周期，只重标每输出间隔，避免切换批被当 burst 甩出去。
            if (outputs != outputs_ && outputs_ && interval_ > 0.0) {
                interval_ = interval_ * double(outputs_) / double(outputs);
            }
            if (outputs != outputs_ && outputs_ && pending_ > 0.0) {
                pending_ = pending_ * double(outputs_) / double(outputs);
            }
            // 批首还在等它在这条时钟上的槽位（= 队列把它 hold 住了）。
            const bool onTime = released_ && effective_ > 0 && ready <= last_ + effective_;
            // 最近几批的缓冲一直高于目标 ≥kDeepCorrection。
            deepRun_ = released_ && correction_ >= kDeepCorrection ? deepRun_ + 1 : 0;
            const double cadence = double(effective_) * double(outputs_);
            const bool follows = coupled && double(delta) <= cadence * (1.0 + kFollowTolerance);
            const bool held = unmetered_ && coupled && onTime && gateSignal > 0
                && ready <= gateSignal + kGateBoundSlack;
            const bool deepWanted = (full || deepRun_ >= kDeepRun)
                && double(delta) >= cadence * (1.0 - kDeepTolerance);
            // 而且我们的时钟确实 hold 住了上一批的真帧（上一个被 Plan 的输出）。
            const bool deep = deepWanted && lastHold_ >= kDeepHoldSlack;
            // heldprobe：本批首在"它自己的槽位"（gate-ahead 下是 committed）之前 ≥kHeldSlack 就绪。
            const int64_t firstSlot = released_ && effective_ > 0
                ? (committed > 0 ? committed : Slot(true)) : 0;
            heldRun_ = firstSlot > 0 && ready + kHeldSlack <= firstSlot ? heldRun_ + 1 : 0;
            if (!evidence && deepWanted && !deep && !follows && onTime && interval_ > 0.0) {
                result.deepRefused = true; ++deepRefused_;
            }
            if (submit <= 0 || !lastSubmit_ || delta < kMinimumDelta || delta > kMaximumDelta) {
                interval_ = 0.0; effective_ = 0; hitchRun_ = 0; deepRun_ = 0; pending_ = 0.0;
            } else if (evidence) {
                // 有证据：由"游戏实际等了多久"决定，不跑下面的推断规则。
                const int64_t slept = sleptNs > 0 ? sleptNs : 0;
                const bool heldShare = (gameWaitNs + slept) * kHeldDenominator
                    >= delta * kHeldNumerator;
                const int64_t baseline = int64_t(baseline_);
                const int64_t excess = (gameWaitNs > baseline ? gameWaitNs - baseline : 0) + slept;
                const bool admitted = heldShare || (onTime && interval_ > 0.0);
                const int64_t wait = admitted && excess >= kEvidenceMinimum
                    ? (std::min)(excess, delta / 2) : 0;
                if (wait) { result.coupled = true; ++compensated_; }
                // 基线只从"我们没 hold 的批"学：批首迟到、且游戏等待没到 2/5。
                if (released_ && effective_ > 0 && !onTime && !heldShare) {
                    baseline_ += kBaselineGain * (double(gameWaitNs) - baseline_);
                }
                Learn(delta - wait, outputs, result);
                // heldprobe：连续 kHeldRun 个批首早于槽位 ⇒ 有东西在我们看不见的地方按我们的节奏
                // hold 游戏 → 走 deep 衰减，但不低于 floor（宿主测到"没睡"时不跑）。
                const double bound = (std::max)(kMinimumInterval, double(floor_));
                const bool unseenHold = hostSleptNs < 0 || hostSleptNs >= kEvidenceMinimum;
                if (heldRun_ >= kHeldRun && interval_ > bound
                    && double(delta) >= cadence * (1.0 - kDeepTolerance)) {
                    if (!unseenHold) ++heldSuppressed_;
                    else {
                        interval_ = (std::max)(interval_ - interval_ / kCoupledDecay, bound);
                        result.coupled = true; result.deep = true; ++deep_;
                    }
                }
            } else if (onTime && interval_ > 0.0 && (follows || deep)) {
                // 交付节奏跟上了我们自己的 flip：别学它，反过来探更快（有界）。
                const double floor = follows
                    ? (std::max)(learned_ / kCoupledFloor, kMinimumInterval)
                    : kMinimumInterval;
                interval_ = (std::max)(interval_ - interval_ / kCoupledDecay,
                                      (std::min)(floor, interval_));
                result.coupled = true; ++coupled_; hitchRun_ = 0;
                if (!follows) { result.deep = true; ++deep_; }
            } else if (held && interval_ > 0.0 && double(delta) > interval_ * double(outputs)) {
                ++kept_; hitchRun_ = 0;   // 不学也不衰减：率保持不变
            } else {
                Learn(delta, outputs, result);
            }

            // 率贴在 floor 上、而 handover 又比 floor 慢 kFloorEscape 倍：判定跑飞，率重启。
            // ★ F1：**已知 floor（V-Sync 刷新）时不再判跑飞** —— 那正是"我们被链顶住"的正常形态，
            //   重置只会把闸门关掉（真机 20:56 起连续 floorResets 的表现）。
            const bool floorRunaway = floor_ <= 0 && interval_ > 0.0
                && interval_ <= kMinimumInterval * 1.01
                && submit > 0 && double(delta) > kFloorEscape * kMinimumInterval * double(outputs);
            floorRun_ = floorRunaway ? floorRun_ + 1 : 0;
            if (floorRun_ >= kFloorRun) {
                interval_ = 0.0; learned_ = 0.0; effective_ = 0;
                hitchRun_ = 0; deepRun_ = 0; floorRun_ = 0; pending_ = 0.0;
                result.floorReset = true; ++floorResets_;
            }
            lastSubmit_ = submit > 0 ? submit : 0;
            outputs_ = outputs;
            correction_ = 0.0;
            if (interval_ > 0.0) {
                const double batch = interval_ * outputs;
                base_ = int64_t(fraction_ * batch);
                cap_ = buffers_
                    ? int64_t(double(buffers_ > outputs + 3 ? buffers_ - outputs - 2 : 1) * interval_)
                    : int64_t(1.5 * batch);
                if (base_ > cap_) base_ = cap_;
                if (!target_ || target_ < base_) target_ = base_;
                if (target_ > Ceiling()) target_ = Ceiling();
                // 这一批"按当前时钟"会拿到多深的缓冲。
                const int64_t slot = released_ ? last_ + effective_ : 0;
                if (slot && submit > 0 && effective_ > 0) {
                    latency_ = slot - submit;
                    double error = double(latency_ - target_) / batch;
                    error = error > 1.0 ? 1.0 : error < -1.0 ? -1.0 : error;
                    double correction = kPhaseGain * error;
                    correction = correction > kMaximumCorrection ? kMaximumCorrection
                        : correction < -kMaximumCorrection ? -kMaximumCorrection : correction;
                    correction_ = correction;
                    // FirstAtReadiness 下相位照测（deep run 要读），但**不施加**。
                    effective_ = firstReady_ ? int64_t(interval_) : int64_t(interval_ * (1.0 - correction));
                } else {
                    effective_ = int64_t(interval_);
                }
                if (effective_ < floor_) effective_ = floor_;
            }
        }


        int64_t release = ready;
        if (committed > 0) {
            // gate-ahead：闸门已按该槽位 signal，flip = later(就绪, 槽位)。
            if (committed > ready) release = committed;
        } else {
            // FirstAtReadiness 下批首只等"上一 flip 之后的最小间隔"（不低于 V-Sync floor），不等槽位。
            const int64_t spacing = first && firstReady_
                ? (std::max)(int64_t(kFirstGap * double(effective_)), floor_)
                : effective_;
            if (released_ && effective_ > 0 && last_ + spacing > ready) release = last_ + spacing;
        }
        if (release - ready > kMaximumHold) release = ready + kMaximumHold;
        result.held = release > ready;
        if (first && firstReady_ && result.held) ++gapHolds_;
        if (first && released_ && effective_ > 0 && ready > last_ + effective_) {
            result.late = true; ++lateFirsts_;
        }
        if (first && target_) {
            const bool sample = !result.coupled && submit > 0 && ready > submit
                && ready - submit < kMaximumHold
                && (gateSignal <= 0 || ready > gateSignal + kGateBoundSlack);
            const int64_t production = sample ? ready - submit : 0;
            if (sample) {
                production_[(productionStart_ + productionCount_) % kProductionWindow] = production;
                if (productionCount_ < kProductionWindow) ++productionCount_;
                else productionStart_ = (productionStart_ + 1) % kProductionWindow;
            }
            // 下一批的目标（本批已经按自己的规则放掉了）。
            if (sample && production + kProductionMargin > target_) {
                target_ = production + kProductionMargin < Ceiling()
                    ? production + kProductionMargin : Ceiling();
            } else {
                // 高于生产延迟所需（一段慢速期设下的底会黏住几百批）：每批向需求收 1/kTargetFollow。
                const int64_t need = (std::max)(base_, productionCount_
                    ? ProductionQuantile(0.9) + kProductionMargin : base_);
                const int64_t step = target_ > need
                    ? (std::max)(kRelaxStep, (target_ - need) / kTargetFollow) : kRelaxStep;
                target_ = target_ - step > base_ ? target_ - step : base_;
            }
        }
        // pacerfix.1：记的是 flip 而不是 signal —— 没被 hold 的输出在就绪后 pass_ 才 flip。
        released_ = true;
        last_ = result.held ? release : release + pass_;
        lastHold_ = release - ready;
        result.ns = release; result.interval = effective_;
        result.latency = latency_; result.target = target_;
        return result;
    }

private:
    // 目标上限：容量是"就绪之后的排队时间"，叠在生产延迟（p90）之上。
    int64_t Ceiling() const noexcept { return cap_ + ProductionQuantile(0.9); }

    // 把一个交付间隔学进率（hitch 规则见文件头）。
    void Learn(int64_t delta, uint32_t outputs, Release& result) noexcept {
        // ★ I2：冻结 T 时，率完全由宿主给定，单批 delta 只用于 hitch 统计，不参与学率。
        if (fixed_ > 0) {
            interval_ = double(fixed_);
            learned_ = interval_;
            pending_ = 0.0;
            hitchRun_ = 0;
            (void)delta; (void)outputs; (void)result;
            return;
        }
        const double batch = interval_ * double(outputs);
        const bool hitch = interval_ > 0.0
            && double(delta) * kHitchDenominator > batch * kHitchNumerator;
        const bool isolated = sinceLong_ > kHitchSpacing;
        sinceLong_ = hitch ? 0 : (std::min)(sinceLong_ + 1, kHitchSpacing + 1);
        if (hitch) ++hitchRun_;
        if (hitch && isolated && hitchRun_ < kHitchRun) { result.hitch = true; ++hitches_; return; }
        const bool lasting = hitch && hitchRun_ >= kHitchRun;
        // ★ F1（2026-12-08）第 2 版：**只用单次样本**（已由 floor 钳住下限），
        //   不再用 production 中位数——实测它返回的是**批间隔**，除 outputs 后学出 30ms，
        //   导致 held=22ms / present=76ms / 输出掉到 35~40/s（过度纠偏）。
        double sample = double(delta) / double(outputs);
        if (hitch && !lasting) sample = (std::min)(sample, interval_ * kCadenceClamp);
        // 重启后的率取"头两次交付的较小值"（一次卡顿不是节奏）。
        if (interval_ <= 0.0) {
            if (pending_ <= 0.0) { pending_ = sample; return; }
            sample = (std::min)(sample, pending_);
            pending_ = 0.0;
        }
        interval_ = interval_ > 0.0 && !lasting
            ? interval_ + kRateGain * (sample - interval_) : sample;
        // ★ F1：每输出间隔的**物理下限**是 floor（V-Sync 刷新周期）—— 设了就绝不越过；
        //   没设时用 kMinimumInterval。原来只有 kMinimumInterval(1ms)，会学出 2.7ms 的假节奏。
        const double minIv = (floor_ > 0) ? double(floor_) : kMinimumInterval;
        if (interval_ < minIv) interval_ = minIv;
        learned_ = interval_;
        if (!hitch || lasting) hitchRun_ = 0;
    }

    double interval_{}, fraction_{0.5}, correction_{}, learned_{};
    int64_t lastSubmit_{}, last_{}, effective_{}, target_{}, latency_{}, floor_{}, cap_{}, base_{};
    uint64_t lateFirsts_{}, hitches_{}, coupled_{}, deep_{}, kept_{}, gapHolds_{};
    std::array<int64_t, kProductionWindow> production_{};
    size_t productionStart_{}, productionCount_{};
    uint32_t outputs_{}, buffers_{}, hitchRun_{}, deepRun_{};
    uint32_t heldRun_{};                             // heldprobe：连续早于槽位的批首数
    uint32_t sinceLong_{kHitchSpacing + 1};          // 距上次长帧的批数
    int64_t lastHold_{};                             // 上一张输出的 hold（release-ready, >=0）
    uint32_t floorRun_{};
    uint64_t deepRefused_{}, floorResets_{};
    bool released_{}, unmetered_{}, firstReady_{};
    int64_t pass_{};
    uint64_t compensated_{};
    uint64_t heldSuppressed_{};                      // sleepsight.1（Reset 保留）
    double baseline_{}, pending_{};                  // baseline 由宿主学，Reset 保留
    int64_t fixed_{};                                // I2：冻结的 T（0 = 学习）
};


// ---------------------------------------------------------------------------
// native swap chain 能同时排住多少张 gated Present（= 最大帧延迟 buffers-1）。
// XeFG 自己的链是 3 buffers，于是"5X/6X 根本排不进去"——这就是要抬链深的原因。
// ---------------------------------------------------------------------------
constexpr uint32_t chain_capacity(uint32_t buffers, uint32_t base_latency) noexcept {
    return buffers > base_latency + 1 ? buffers - 1 : base_latency;
}

// 小链规则：**不做驱动级排程**的路线（AMD/Intel），容量装不下一批的插帧数时不要 gate。
// 否则每一批都会在 Present 里阻塞 → 每个阻塞被误判成 coupled → 时钟按 3%/批 衰减到跑飞。
// capacity==0（未知）不拒绝。
constexpr bool small_chain(bool metered, uint32_t capacity, uint32_t generated) noexcept {
    return !metered && capacity && capacity < generated;
}

// ---------------------------------------------------------------------------
// 闸门"从 signal 到真被越过"的延迟（AMD 上就是它决定 lead）。样本少时用 fallback。
// ---------------------------------------------------------------------------
class GatePassLead {
public:
    static constexpr int64_t kMinimumLead = 50000, kMaximumLead = 2000000;
    static constexpr size_t kWindow = 64;
    static constexpr uint64_t kMinimumSamples = 32;

    void Add(int64_t pass_ns) noexcept {
        if (pass_ns <= 0) return;
        window_[(start_ + count_) % kWindow] = pass_ns;
        if (count_ < kWindow) ++count_;
        else start_ = (start_ + 1) % kWindow;
        ++samples_;
        std::array<int64_t, kWindow> sorted{};
        for (size_t i = 0; i < count_; ++i) sorted[i] = window_[(start_ + i) % kWindow];
        std::nth_element(sorted.begin(), sorted.begin() + count_ / 2, sorted.begin() + count_);
        median_ = sorted[count_ / 2];
    }
    uint64_t Samples() const noexcept { return samples_; }
    int64_t Median() const noexcept { return median_; }
    // 闸门提前量：样本够了就用中位（钳在 [50 µs, 2 ms]），否则 fallback。
    int64_t Lead(int64_t fallback) const noexcept {
        return samples_ < kMinimumSamples ? fallback
            : (std::clamp)(median_, kMinimumLead, kMaximumLead);
    }
    // 交给时钟的 pass 延迟：样本够了才有值（0 = 未知）。
    int64_t Pass() const noexcept {
        return samples_ < kMinimumSamples ? 0 : (std::min)(median_, kMaximumLead);
    }

private:
    std::array<int64_t, kWindow> window_{};
    size_t start_{}, count_{};
    uint64_t samples_{};
    int64_t median_{};
};

// ---------------------------------------------------------------------------
// 高精度 timer 的唤醒余量：睡到 target - margin，只自旋 margin。
// margin = 唤醒迟到均值 + 2×平均偏差，钳 [100 µs, 1.5 ms]（比固定 1 ms 稳得多）。
// ---------------------------------------------------------------------------
class WaitMargin {
public:
    static constexpr int64_t kMinimum = 100000, kMaximum = 1500000;
    static constexpr int64_t kStartLate = 500000, kStartDeviation = 250000;
    static constexpr int64_t kSampleLimit = 5000000;  // 被抢占的极端迟到按此计
    static constexpr int64_t kGain = 16;              // 每样本 1/16 EMA

    // 定时器比应到时刻晚了 late_ns（负 = 早到）。
    void Add(int64_t late_ns) noexcept {
        late_ns = (std::clamp)(late_ns, int64_t(0), kSampleLimit);
        late_ += (late_ns - late_) / kGain;
        const int64_t deviation = late_ns > late_ ? late_ns - late_ : late_ - late_ns;
        deviation_ += (deviation - deviation_) / kGain;
        ++samples_;
    }
    int64_t Margin() const noexcept {
        return (std::clamp)(late_ + 2 * deviation_, kMinimum, kMaximum);
    }
    int64_t Late() const noexcept { return late_; }
    uint64_t Samples() const noexcept { return samples_; }

private:
    int64_t late_{kStartLate}, deviation_{kStartDeviation};
    uint64_t samples_{};
};

}  // namespace mgpu::runtime

#endif  // MGPU_RUNTIME_FLIP_BUFFER_CLOCK_H

