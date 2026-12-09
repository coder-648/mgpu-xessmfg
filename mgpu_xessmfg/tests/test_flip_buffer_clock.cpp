// ============================================================================
//  tests/test_flip_buffer_clock.cpp — 抖动缓冲时钟（flip_buffer_clock.h）纯核单测
//
//  来源：MFG-Unlocker V1.7.1 tests/xemfg_standalone/flip_queue_tests.cpp 的对应用例，
//  按本仓的 CHECK 风格重写；括号里的 "mirror" 数字来自上游的离线模型，边界留了余量。
//  纯核（无平台依赖），Linux 直接跑。
// ============================================================================
#include <algorithm>
#include <cmath>
#include <cstdint>
#include <cstdio>

#include "mgpu/runtime/flip_buffer_clock.h"

static int g_fail = 0, g_pass = 0;
#define CHECK(c) do { if (c) { ++g_pass; } else { ++g_fail; std::printf("FAIL %s:%d  %s\n", __FILE__, __LINE__, #c); } } while (0)

namespace {

using mgpu::runtime::FlipBufferClock;
using mgpu::runtime::GatePassLead;
using mgpu::runtime::WaitMargin;

constexpr int64_t kMs = 1000000;

struct Lcg {
    uint32_t state;
    int64_t Next(int64_t low, int64_t high) {
        state = state * 1664525u + 1013904223u;
        return low + int64_t(uint64_t(state >> 8) % uint64_t(high - low + 1));
    }
};

// gate-ahead：闸门在拷贝就绪前就按此槽位 signal（宿主侧等价实现）。
int64_t Committed(const FlipBufferClock& clock, bool first, int64_t ready) {
    const int64_t slot = clock.Slot(first);
    return slot <= 0 ? 0 : ready < slot ? (std::min)(slot, ready + FlipBufferClock::kMaximumHold) : slot;
}

void test_chain_capacity() {
    CHECK(mgpu::runtime::chain_capacity(3, 3) == 3);
    CHECK(mgpu::runtime::chain_capacity(4, 3) == 3);
    CHECK(mgpu::runtime::chain_capacity(5, 3) == 4);
    CHECK(mgpu::runtime::chain_capacity(8, 3) == 7);
    CHECK(mgpu::runtime::chain_capacity(16, 3) == 15);
    // 3 buffers、无驱动排程：5X/6X（插 4/5 张）不能 gate，4X 可以。
    CHECK(mgpu::runtime::small_chain(false, 3, 5));
    CHECK(mgpu::runtime::small_chain(false, 3, 4));
    CHECK(!mgpu::runtime::small_chain(false, 3, 3));
    CHECK(!mgpu::runtime::small_chain(true, 3, 5));    // 有驱动排程则照 gate
    CHECK(!mgpu::runtime::small_chain(false, 0, 5));   // 容量未知不拒绝
    // 抬到 8 buffers 后 6X/7X 能 gate，8X（9 输出）装不下。
    const uint32_t cap = mgpu::runtime::chain_capacity(8, 3);
    CHECK(!mgpu::runtime::small_chain(false, cap, 5));
    CHECK(!mgpu::runtime::small_chain(false, cap, 6));
    CHECK(mgpu::runtime::small_chain(false, cap, 8));
    // resize 退回 3 buffers 后又不能 gate。
    CHECK(mgpu::runtime::small_chain(false, mgpu::runtime::chain_capacity(3, 3), 5));
}

// 2X、20 ms 一批、批首在交付后 5 ms 就绪、真帧在首个 flip 后 1 ms 就绪。
struct Displayed { int64_t gap{}, interval{}; bool firstHeld{}, realHeld{}; };
Displayed TwoX(int64_t pass, int64_t told) {
    FlipBufferClock clock;
    clock.SetFirstAtReadiness(true);
    clock.SetCapacity(8);
    clock.SetUnmetered(true);
    clock.SetPassLatency(told);
    Displayed result{};
    int64_t submit = 1000 * kMs;
    for (int batch = 0; batch < 12; ++batch, submit += 20 * kMs) {
        const auto first = clock.Plan(submit + 5 * kMs, submit, true, 2);
        const auto real = clock.Plan(first.ns + kMs, 0, false, 2);
        const int64_t firstFlip = first.ns + (first.held ? 0 : pass);
        const int64_t realFlip = real.ns + (real.held ? 0 : pass);
        result = {realFlip - firstFlip, real.interval, first.held, real.held};
    }
    return result;
}

void test_pass_latency() {
    const auto none = TwoX(0, 0);
    CHECK(none.interval == 10 * kMs);
    CHECK(!none.firstHeld && none.realHeld);
    CHECK(none.gap == 10 * kMs);
    // 0.6 ms 的闸门通过延迟，但没告诉时钟：首帧之后的间隔被压短了。
    const auto before = TwoX(600000, 0);
    CHECK(before.gap == 10 * kMs - 600000);
    // 告诉了时钟：真帧的槽位跟着首帧的**flip**（而不是 signal）走。
    const auto after = TwoX(600000, 600000);
    CHECK(!after.firstHeld && after.realHeld);
    CHECK(after.gap == 10 * kMs);

    FlipBufferClock clock;
    clock.SetPassLatency(9 * kMs);
    CHECK(clock.PassLatency() == FlipBufferClock::kMaximumPass);
    clock.SetPassLatency(-5);
    CHECK(clock.PassLatency() == 0);
    clock.SetPassLatency(300000);
    clock.Reset();
    CHECK(clock.PassLatency() == 300000);   // Reset 保留 pass 延迟（宿主测的，不是一轮率的）
}

void test_gate_lead() {
    GatePassLead lead;
    for (uint64_t i = 0; i + 1 < GatePassLead::kMinimumSamples; ++i) lead.Add(22000);
    CHECK(lead.Lead(500000) == 500000);     // 样本不够：用 fallback
    CHECK(lead.Pass() == 0);
    lead.Add(22000);
    CHECK(lead.Lead(500000) == GatePassLead::kMinimumLead);   // 钳到 50 µs
    CHECK(GatePassLead::kMinimumLead == 50000);
    CHECK(lead.Pass() == 22000);
    GatePassLead slow;
    for (int i = 0; i < 64; ++i) slow.Add(650000);
    CHECK(slow.Lead(500000) == 650000);
    CHECK(slow.Pass() == 650000);
    GatePassLead stuck;
    for (int i = 0; i < 64; ++i) stuck.Add(3000000);
    CHECK(stuck.Lead(500000) == GatePassLead::kMaximumLead);
    CHECK(stuck.Pass() == GatePassLead::kMaximumLead);
}

void test_wait_margin() {
    WaitMargin margin;
    CHECK(margin.Margin() == 1000000);      // 未学到之前 = 1 ms
    for (int i = 0; i < 400; ++i) margin.Add(80000);
    CHECK(margin.Late() >= 80000 && margin.Late() < 81000);
    CHECK(margin.Margin() == WaitMargin::kMinimum);
    for (int i = 0; i < 60; ++i) margin.Add(1200000);
    CHECK(margin.Margin() > 500000);
    CHECK(margin.Margin() <= WaitMargin::kMaximum);
    WaitMargin early;
    for (int i = 0; i < 400; ++i) early.Add(-50000);
    CHECK(early.Late() >= 0 && early.Margin() == WaitMargin::kMinimum);
    WaitMargin spike;
    for (int i = 0; i < 400; ++i) spike.Add(80000);
    spike.Add(1000000000);
    CHECK(spike.Late() <= 80000 + 1000 + WaitMargin::kSampleLimit / WaitMargin::kGain);
    CHECK(spike.Margin() <= WaitMargin::kMaximum);
    CHECK(margin.Samples() == 460);
}

// ---------------------------------------------------------------------------
//  3X、未 metered（AMD 路线）、8 buffers 的仿真宿主。
//  Batch(at, wait)：at 时刻交付（wait = 游戏在 Present 里被我们等住的时长，-1 = 无证据），
//  批首在 at+production 就绪，另两张在上一释放后 0.5 ms 就绪（被压在各自槽位上）。
// ---------------------------------------------------------------------------
struct Clock3X {
    FlipBufferClock clock;
    int64_t submit = 1000 * kMs, gate = 0, production = 3 * kMs;
    bool evidence = true;
    Clock3X() {
        clock.SetFirstAtReadiness(true);
        clock.SetCapacity(8);
        clock.SetUnmetered(true);
    }
    FlipBufferClock::Release Batch(int64_t at, int64_t wait, int64_t slept = 0, int64_t host = -1) {
        submit = at;
        const auto first = clock.Plan(at + production, at, true, 3, gate, false, false,
                                      evidence ? wait : -1, 0, slept, host);
        gate = first.ns;
        for (int i = 1; i < 3; ++i) gate = clock.Plan(gate + kMs / 2, 0, false, 3, gate).ns;
        return first;
    }
};

// 40 批、每批 20 ms、没人等：稳定到 6.667 ms 一张。
Clock3X Primed() {
    Clock3X c;
    for (int b = 0; b < 40; ++b) c.Batch(c.submit + 20 * kMs, 0);
    return c;
}

// 一次学习后的率应该是 before + 1/8 × (sample - before)（截断范围内）。
bool Learned(const FlipBufferClock& clock, int64_t before, double handover_ns) {
    const auto expected = int64_t(double(before)
        + FlipBufferClock::kRateGain * (handover_ns / 3.0 - double(before)));
    return std::llabs(clock.Interval() - expected) <= 1;
}

// 自锁：游戏本可以 15 ms 交付一批，但被 20 ms 批的时钟顶住，于是每批都"刚好"在槽位前 1 ms 就绪，
// 宿主因此测到额外的等待。
Clock3X LockIn(bool evidence, int batches) {
    Clock3X c = Primed();
    c.evidence = evidence;
    for (int b = 0; b < batches; ++b) {
        const int64_t want = c.submit + 15 * kMs;
        const int64_t at = (std::max)(want, c.clock.Slot(true) - c.production - kMs);
        c.Batch(at, at - want);
    }
    return c;
}

void test_evidence() {
    const Clock3X primed = Primed();
    const int64_t before = primed.clock.Interval();
    CHECK(before == 6666666);

    // 准时（17 ms 后交付，早于槽位就绪），游戏等了 2 ms → 学成 15 ms。
    Clock3X a = primed;
    const auto ra = a.Batch(a.submit + 17 * kMs, 2 * kMs);
    CHECK(ra.coupled && !ra.late && ra.held);
    CHECK(a.clock.Compensated() == 1);
    CHECK(Learned(a.clock, before, 15.0 * kMs));

    // 等待低于 kEvidenceMinimum：不算证据，按 17 ms 学。
    Clock3X b = primed;
    const auto rb = b.Batch(b.submit + 17 * kMs, 400000);
    CHECK(!rb.coupled && b.clock.Compensated() == 0);
    CHECK(Learned(b.clock, before, 17.0 * kMs));

    // 最多只减掉一半的 handover。
    Clock3X c = primed;
    CHECK(c.Batch(c.submit + 17 * kMs, 12 * kMs).coupled);
    CHECK(Learned(c.clock, before, 8.5 * kMs));

    // 批首迟到（节奏由 GPU/游戏决定）且等待低于 2/5：按 25 ms 原样学。
    Clock3X d = primed;
    const auto rd = d.Batch(d.submit + 25 * kMs, 5 * kMs);
    CHECK(rd.late && !rd.coupled && d.clock.Compensated() == 0);
    CHECK(Learned(d.clock, before, 25.0 * kMs));

    // 迟到但游戏等了 2/5 以上：是我们顶住的，25-15=10 ms，最多减半 → 学成 12.5 ms。
    Clock3X g = primed;
    const auto rg = g.Batch(g.submit + 25 * kMs, 15 * kMs);
    CHECK(rg.late && rg.coupled && g.clock.Compensated() == 1);
    CHECK(Learned(g.clock, before, 12.5 * kMs));

    // 低延迟 sleep 全额计入：17 ms 中 2 ms 等待 + 1 ms sleep → 14 ms。
    Clock3X h = primed;
    const auto rh = h.Batch(h.submit + 17 * kMs, 2 * kMs, kMs);
    CHECK(rh.coupled && h.clock.Compensated() == 1);
    CHECK(Learned(h.clock, before, 14.0 * kMs));

    // 有证据时推断规则完全不跑（coupled/full 都不计数）。
    Clock3X e = primed;
    const int64_t at = e.submit + 17 * kMs;
    CHECK(e.clock.Plan(at + e.production, at, true, 3, e.gate, true, true, 2 * kMs).coupled);
    CHECK(e.clock.Coupled() == 0 && e.clock.Deep() == 0
          && e.clock.DeepRefused() == 0 && e.clock.Compensated() == 1);
    e.clock.Reset();
    CHECK(e.clock.Compensated() == 1);      // 统计量跨 Reset

    // 自锁逃逸：有证据时 40 批内到游戏的 5 ms（mirror 5.011 ms）；没有证据时仍在 5.5 ms 以上（mirror 5.569）。
    const auto with = LockIn(true, 40);
    const auto without = LockIn(false, 40);
    CHECK(std::llabs(with.clock.Interval() - 5 * kMs) < 100000);
    CHECK(with.clock.Compensated() > 0);
    CHECK(without.clock.Interval() > 5500000);
    CHECK(without.clock.Compensated() == 0);
}

// gate-ahead：闸门在拷贝就绪前就先按槽位 signal（committed）。批内帧的释放与"没有 gate-ahead"
// 完全一致；批首的槽位早于它这一批 handover 的学习，所以两者可能差一点，但学到的 interval 相同。
// 4X、16 ms 一批带抖动、输出常常迟到、0.3 ms pass 延迟，后半段加 V-Sync floor。
void test_gate_ahead() {
    FlipBufferClock clock;
    clock.SetFirstAtReadiness(true);
    clock.SetCapacity(8);
    clock.SetUnmetered(true);
    clock.SetPassLatency(300000);
    Lcg random{7};
    int64_t submit = 1000 * kMs;
    bool innerSame = true, firstRule = true, intervalSame = true;
    int moved = 0, outputs = 0;
    for (int batch = 0; batch < 300; ++batch) {
        if (batch == 150) clock.SetFloor(8333333);
        submit += 16 * kMs + random.Next(-3 * kMs, 3 * kMs);
        int64_t ready = submit + 4 * kMs + random.Next(-2 * kMs, 2 * kMs), previous = 0;
        for (uint32_t i = 0; i < 4; ++i, ++outputs) {
            const bool first = i == 0;
            if (!first) ready = previous + random.Next(200000, 8 * kMs);
            const int64_t slot = clock.Slot(first);
            const int64_t committed = slot <= 0 ? 0
                : ready < slot ? (std::min)(slot, ready + FlipBufferClock::kMaximumHold) : slot;
            FlipBufferClock twin = clock;
            const auto ra = clock.Plan(ready, first ? submit : 0, first, 4, previous, false, false, -1, committed);
            const auto rb = twin.Plan(ready, first ? submit : 0, first, 4, previous);
            intervalSame = intervalSame && ra.interval == rb.interval;
            if (first) {
                const int64_t want = committed
                    ? (std::min)((std::max)(ready, committed), ready + FlipBufferClock::kMaximumHold)
                    : rb.ns;
                firstRule = firstRule && ra.ns == want;
                moved += ra.ns != rb.ns;
            } else {
                innerSame = innerSame && ra.ns == rb.ns;
            }
            previous = ra.ns;
        }
    }
    CHECK(outputs == 1200);
    CHECK(innerSame);
    CHECK(firstRule && intervalSame);
    CHECK(moved > 0 && moved < 300);        // mirror: 132
    CHECK(clock.Interval() == 8333333);     // floor 生效
}

// 由驱动统一排程的批：只 gate 批首，其余按一个 interval 顺延（AdvanceUngated）。
void test_ungated() {
    FlipBufferClock fresh;
    fresh.AdvanceUngated(3);
    CHECK(fresh.Slot(true) == 0 && fresh.Slot(false) == 0);

    FlipBufferClock clock;
    clock.SetFirstAtReadiness(true);
    clock.SetCapacity(8);
    int64_t submit = 1000 * kMs, last = 0, previous = 0;
    bool spaced = true;
    for (int batch = 0; batch < 40; ++batch) {
        submit += 20 * kMs;
        const int64_t ready = submit + 2 * kMs;
        const int64_t slot = clock.Slot(true);
        const int64_t committed = slot <= 0 ? 0
            : ready < slot ? (std::min)(slot, ready + FlipBufferClock::kMaximumHold) : slot;
        last = clock.Plan(ready, submit, true, 4, 0, false, false, -1, committed).ns;
        clock.AdvanceUngated(3);
        if (batch >= 20) spaced = spaced && last - previous == 20 * kMs;
        previous = last;
    }
    const int64_t interval = clock.Interval();
    CHECK(interval == 5 * kMs);
    CHECK(spaced);
    CHECK(clock.Slot(true) == last + 3 * interval
          + int64_t(FlipBufferClock::kFirstGap * double(interval)));
    CHECK(clock.Slot(false) == last + 3 * interval + interval);
}

// 自由跑的 4X（每批 6 ms = 1.5 ms 一张）带抖动，XeFG Present 里有 0.2–1.7 ms 不是我们造成的等待：
// 率保持在游戏节奏 3% 内，基线学到等待的均值附近。
void test_baseline() {
    FlipBufferClock clock;
    clock.SetFirstAtReadiness(true);
    clock.SetCapacity(8);
    Lcg random{3};
    int64_t at = 1000 * kMs;
    for (int n = 0; n < 600; ++n) {
        at += 6 * kMs + random.Next(-300000, 300000);
        const int64_t wait = random.Next(200000, 1700000);
        const int64_t ready = at + 400000 + random.Next(0, 300000);
        clock.Plan(ready, at, true, 4, 0, false, false, wait, Committed(clock, true, ready));
        clock.AdvanceUngated(3);
    }
    // mirror: 1491463 ns，基线 846666 ns（等待均值 0.95 ms）
    CHECK(std::llabs(clock.Interval() - 1500000) < 45000);
    CHECK(clock.WaitBaseline() > 700000 && clock.WaitBaseline() < 1300000);
}

// 交付就在 floor 上的游戏（Vulkan fixture 6X：6 输出 / 5.9 ms）不是跑飞：率永不重启。
void test_floor_is_not_runaway() {
    FlipBufferClock clock;
    clock.SetFirstAtReadiness(true);
    clock.SetCapacity(10);
    Lcg random{5};
    int64_t at = 1000 * kMs;
    for (int n = 0; n < 800; ++n) {
        at += 5900000 + random.Next(-150000, 150000);
        const int64_t ready = at + 5 * kMs;
        clock.Plan(ready, at, true, 6, 0, false, false, random.Next(200000, 500000),
                   Committed(clock, true, ready));
        clock.AdvanceUngated(5);
    }
    CHECK(clock.FloorResets() == 0);
    CHECK(clock.Interval() >= 1000000 && clock.Interval() < 1050000);
}

// 重启后的率取"头两次交付的较小值"：Reset 后紧跟一次 155 ms 停顿，不能当节奏。6X、12 ms 一批。
void test_relearn() {
    FlipBufferClock clock;
    clock.SetFirstAtReadiness(true);
    clock.SetCapacity(10);
    int64_t at = 1000 * kMs;
    const auto batch = [&clock, &at](int64_t step) {
        at += step;
        clock.Plan(at + 2 * kMs, at, true, 6, 0, false, false, 300000, 0);
        clock.AdvanceUngated(5);
    };
    for (int n = 0; n < 30; ++n) batch(12 * kMs);
    CHECK(clock.Interval() == 2 * kMs);
    clock.Reset();
    batch(12 * kMs);    // 前面没有 handover：还没率
    batch(155 * kMs);   // 停顿：先记着，还不算率
    CHECK(clock.Interval() == 0);
    batch(12 * kMs);    // 取两者较小
    CHECK(clock.Interval() == 2 * kMs);
    // 活体改 k 会把"记着的那个"按每输出重标。
    clock.Reset();
    batch(12 * kMs);
    batch(12 * kMs);    // 记着 6X 的 2 ms/张
    at += 12 * kMs;
    clock.Plan(at + 2 * kMs, at, true, 4, 0, false, false, 300000, 0);   // 4X → 3 ms/张
    CHECK(clock.Interval() == 3 * kMs);
}

// heldprobe：宿主看不到的 hold（OptiScaler 路线真帧只 hold 0.2 ms，低于 kEvidenceMinimum）。
// 游戏本可以 15 ms 交付，但被压在槽位前 1 ms。
Clock3X UnseenLock(int batches, int64_t floor = 0) {
    Clock3X c = Primed();
    if (floor) c.clock.SetFloor(floor);
    for (int b = 0; b < batches; ++b) {
        const int64_t want = c.submit + 15 * kMs;
        const int64_t at = (std::max)(want, c.clock.Slot(true) - c.production - kMs);
        c.Batch(at, 200000);
    }
    return c;
}

void test_held_probe() {
    // 40 批内到游戏的 5 ms（mirror 5000450，7 次衰减），没有任何 compensated。
    const auto forty = UnseenLock(40);
    CHECK(std::llabs(forty.clock.Interval() - 5 * kMs) < 150000);
    CHECK(forty.clock.Deep() > 0 && forty.clock.Compensated() == 0 && forty.clock.Coupled() == 0);
    // 长跑后停在游戏的节奏（mirror 4999999）。
    const auto longRun = UnseenLock(400);
    CHECK(longRun.clock.Interval() > 4700000 && longRun.clock.Interval() < 5200000);
    // 永不掉到 V-Sync floor 以下（120 Hz 比游戏慢：不该衰减）。
    const auto vsync = UnseenLock(300, 8333333);
    CHECK(vsync.clock.Interval() >= 8333333 && vsync.clock.Deep() == 0);
}

// host 侧接线的纯核仿真（对应 xefg_pacing_win.cpp 的 BufferClockPace）：
// host 每批喂一次 (submit, k) 并推进 epoch，批内 k 张依次调用 Plan()；第一张 = 批首。
// 断言：①批内间隔 == interval；②批首距上一 flip ≥ 0.9*interval；③稳态 interval == 批间隔/k。
void test_host_glue() {
    FlipBufferClock clock;
    clock.SetFirstAtReadiness(true);     // MGPU_BUF_BUFFERED 未开（默认）
    clock.SetUnmetered(true);
    clock.SetCapacity(3);
    constexpr uint32_t k = 3;
    int64_t submit = 1000 * kMs;
    int64_t lastFlip = 0, prevFirst = 0;
    bool innerOk = true, firstGapOk = true;
    for (int batch = 0; batch < 200; ++batch) {
        submit += 20 * kMs;                      // 50 fps 输入 → k=3 → 6.667 ms/张
        int64_t epochSeen = 0;
        for (uint32_t i = 0; i < k; ++i) {
            // 呈现线程看到的是"本批是否已经取过一个输出"
            const bool first = (i == 0 && epochSeen == 0);
            if (first) epochSeen = 1;
            const int64_t ready = (i == 0) ? submit + 2 * kMs : lastFlip + 300000;
            const auto r = clock.Plan(ready, first ? submit : 0, first, k);
            if (!first && lastFlip > 0 && r.held && r.ns - lastFlip != r.interval) innerOk = false;
            if (first && prevFirst > 0) {
                const int64_t gap = r.ns - prevFirst;
                if (gap < int64_t(FlipBufferClock::kFirstGap * double(r.interval))) firstGapOk = false;
                prevFirst = r.ns;
            } else if (first) {
                prevFirst = r.ns;
            }
            lastFlip = r.ns;
        }
    }
    CHECK(innerOk);
    CHECK(firstGapOk);
    CHECK(std::llabs(clock.Interval() - 6666666) < 40000);   // 20ms / 3
    // 稳态批间隔 = k×interval 时批首正好落在"上一 flip + interval"的边界上，late 会偶发；
    // 关键是**没有**被误判成自锁/深缓冲（那会让率衰减、越跑越快）。
    CHECK(clock.Coupled() == 0 && clock.Deep() == 0 && clock.Kept() == 0);
}

}  // namespace

int main() {
    test_chain_capacity();
    test_pass_latency();
    test_gate_lead();
    test_wait_margin();
    test_evidence();
    test_gate_ahead();
    test_ungated();
    test_baseline();
    test_floor_is_not_runaway();
    test_relearn();
    test_held_probe();
    test_host_glue();
    std::printf("%s: pass=%d fail=%d\n", g_fail ? "FAIL" : "OK", g_pass, g_fail);
    return g_fail ? 1 : 0;
}

