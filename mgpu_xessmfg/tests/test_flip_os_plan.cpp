// ============================================================================
//  tests/test_flip_os_plan.cpp — OptiScaler flip meter 纯核单测（第三条 lane）
//
//  覆盖 `PlanConstantRate`（相位跨批累加 = 绝对网格）与 `FlipOsFollow`（闭环 offset/shift）。
//  纯核（无平台依赖），Linux 直接跑。
// ============================================================================
#include <cstdint>
#include <cstdio>

#include "mgpu/runtime/flip_os_plan.h"

static int g_fail = 0, g_pass = 0;
#define CHECK(c) do { if (c) { ++g_pass; } else { ++g_fail; std::printf("FAIL %s:%d  %s\n", __FILE__, __LINE__, #c); } } while (0)

namespace {

using mgpu::runtime::FlipOsFollow;
using mgpu::runtime::PlanConstantRate;

constexpr int64_t kMs = 1000000;

// 周期 10ms、批间隔 30ms：每批正好 3 帧，且相位连续（每批 offsets = 10,20,30）。
void test_plan_steady() {
    int64_t phase = 0;
    float pos[8]{};
    int64_t off[8]{};
    for (int batch = 0; batch < 3; ++batch) {
        const uint32_t n = PlanConstantRate(phase, 30 * kMs, 10 * kMs, pos, 8, off);
        CHECK(n == 3);
        CHECK(off[0] == 10 * kMs && off[1] == 20 * kMs && off[2] == 30 * kMs);
    }
    CHECK(phase == 10 * kMs);   // tick 走到 40 ⇒ 余 10
}

// 批间隔抖动：33ms 时 3 帧但相位前移；27ms 时 2 帧——**网格位置不变**。
void test_plan_jitter_keeps_grid() {
    int64_t phase = 0;
    float pos[8]{};
    int64_t off[8]{};
    uint32_t n = PlanConstantRate(phase, 30 * kMs, 10 * kMs, pos, 8, off);
    CHECK(n == 3);
    n = PlanConstantRate(phase, 33 * kMs, 10 * kMs, pos, 8, off);   // 晚到
    CHECK(n == 3);
    CHECK(off[0] == 10 * kMs && off[1] == 20 * kMs && off[2] == 30 * kMs);
    CHECK(phase == 7 * kMs);                                       // 40-33
    n = PlanConstantRate(phase, 27 * kMs, 10 * kMs, pos, 8, off);   // 早到
    CHECK(n == 3);                                                 // 7,17,27
    CHECK(off[0] == 7 * kMs && off[2] == 27 * kMs);
    CHECK(phase == 10 * kMs);                                      // tick 7,17,27 -> 37 ⇒ 37-27=10
}

// 批间隔远大于容量：只出玩家的帧（OptiScaler 的退化语义）。
void test_plan_too_many_frames() {
    int64_t phase = 0;
    float pos[8]{};
    int64_t off[8]{};
    const uint32_t n = PlanConstantRate(phase, 200 * kMs, 10 * kMs, pos, 4, off);
    CHECK(n == 1);
    CHECK(pos[0] == 1.0f);
    CHECK(off[0] == 200 * kMs);
    CHECK(phase == 10 * kMs);
}

// follow：4 个样本 ⇒ offset 为中位；下一组的 shift = clamp(gain·(offset−usual))。
void test_follow_shift() {
    FlipOsFollow f;
    // 第一组：target=1000，4 张，显示时刻都晚 2000 ⇒ offset=2000
    auto ended = f.StartGroup(0, 1000);
    CHECK(!ended.valid);
    for (uint32_t slot = 0; slot < 12; ++slot) {   // SettledSlot=4 ⇒ 至少 4 个样本
        const int64_t t = 1000 + int64_t(slot) * 1000;
        f.Sent(10 + slot, slot, t);          // presentCount 递增
        f.Displayed(10 + slot, t + 2000, 1000);
    }
    ended = f.StartGroup(1, 7000);           // 结束第 0 组
    CHECK(ended.valid);
    CHECK(ended.offset == 2000);
    CHECK(ended.usual == 2000);
    CHECK(ended.samples >= 4);

    // 第二组整体晚 1000（offset=3000）⇒ 下一组应被后移 0.75*1000
    for (uint32_t slot = 0; slot < 12; ++slot) {
        const int64_t t = 7000 + int64_t(slot) * 1000;
        f.Sent(20 + slot, slot, t);
        f.Displayed(20 + slot, t + 3000, 1000);
    }
    ended = f.StartGroup(2, 13000);
    CHECK(ended.valid);
    CHECK(ended.offset == 3000);
    CHECK(ended.usual > 2000 && ended.usual < 3000);
}

// 样本不足 ⇒ 用 copyDone 兜底；再不足 ⇒ usual；都没有 ⇒ invalid。
void test_follow_fallbacks() {
    FlipOsFollow f;
    auto ended = f.StartGroup(0, 500);
    f.CopyDone(800);                          // 只有 copyDone，没有显示时刻
    ended = f.StartGroup(1, 1500);
    CHECK(!ended.valid);                      // 第一次没有 copyToOffset 的映射
    for (uint32_t slot = 0; slot < 12; ++slot) {
        const int64_t t = 1500 + int64_t(slot) * 1000;
        f.Sent(30 + slot, slot, t);
        f.Displayed(30 + slot, t + 500, 1000);
    }
    ended = f.StartGroup(2, 7500);
    CHECK(ended.valid && ended.offset == 500);
    f.Reset();
    CHECK(f.Group() == 0);
}

}  // namespace

int main() {
    test_plan_steady();
    test_plan_jitter_keeps_grid();
    test_plan_too_many_frames();
    test_follow_shift();
    test_follow_fallbacks();
    std::printf("%s: pass=%d fail=%d\n", g_fail ? "FAIL" : "OK", g_pass, g_fail);
    return g_fail ? 1 : 0;
}
