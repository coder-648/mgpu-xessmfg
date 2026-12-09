// ============================================================================
//  tests/test_flip_batch.cpp — flip queue 的批次身份判定（flip_batch.h）纯核单测
//  与 MFG-Unlocker GateBeforePresent 的语义对应：只有"认得出同一批"的输出才挂闸门。
// ============================================================================
#include <cstdint>
#include <cstdio>

#include "mgpu/runtime/flip_batch.h"

static int g_fail = 0, g_pass = 0;
#define CHECK(c) do { if (c) { ++g_pass; } else { ++g_fail; std::printf("FAIL %s:%d  %s\n", __FILE__, __LINE__, #c); } } while (0)

namespace {

using mgpu::runtime::FlipBatchTracker;

// 4X（generated=3）：生成帧 index 0,1,2 + 真帧 index 3（=generated）。
void test_four_x() {
    FlipBatchTracker t;
    t.SetCapacity(8);                        // capacity = 7
    auto a = t.OnOutput(3, 0, false, true);  // 批首（第一张生成帧）
    CHECK(a.gate && a.first && a.outputs == 4 && a.index == 0);
    CHECK(t.OnOutput(3, 1, false, true).gate);
    CHECK(t.OnOutput(3, 2, false, true).gate);
    auto d = t.OnOutput(3, 3, true, true);   // 真帧 = 最后一个输出
    CHECK(d.gate && d.real);
    CHECK(t.Batches() == 1 && t.Refused() == 0);
    // 下一批照常开始
    CHECK(t.OnOutput(3, 0, false, true).gate);
}

// 3X（generated=2）：0,1 + 真帧 2。
void test_three_x() {
    FlipBatchTracker t;
    t.SetCapacity(4);                        // capacity = 3（4 buffers）
    CHECK(t.OnOutput(2, 0, false, true).gate);
    CHECK(t.OnOutput(2, 1, false, true).gate);
    CHECK(t.OnOutput(2, 2, true, true).gate);
    CHECK(t.Batches() == 1 && t.Refused() == 0);
}

// 2X（generated=1）：0 + 真帧 1 —— 也能 gate。
void test_two_x() {
    FlipBatchTracker t;
    t.SetCapacity(4);
    CHECK(t.OnOutput(1, 0, false, true).gate);
    CHECK(t.OnOutput(1, 1, true, true).gate);
    CHECK(t.Batches() == 1 && t.Refused() == 0);
}

// 链容量装不下整批：整批拒绝（mfg 的 small_chain 规则）。
void test_small_chain() {
    FlipBatchTracker t;
    t.SetCapacity(3);                        // capacity = 3
    const auto d = t.OnOutput(5, 0, false, true);   // 6X：5 个插帧
    CHECK(!d.gate && d.refuse != nullptr);
    CHECK(t.Refused() == 1 && t.Batches() == 0 && !t.Active());
    // 抬到 8 buffers 后同一批可以 gate（6X：0..4 + 真帧 5）
    t.SetCapacity(8);
    CHECK(t.OnOutput(5, 0, false, true).gate);
    CHECK(t.OnOutput(5, 1, false, true).gate);
    CHECK(t.OnOutput(5, 2, false, true).gate);
    CHECK(t.OnOutput(5, 3, false, true).gate);
    CHECK(t.OnOutput(5, 4, false, true).gate);
    CHECK(t.OnOutput(5, 5, true, true).gate);
}

// 万一第一张生成帧拿不到 burst：从 idx 1 开批，那张仍是时钟的批首（first=1）。
void test_open_late() {
    FlipBatchTracker t;
    t.SetCapacity(4);
    const auto a = t.OnOutput(2, 1, false, true);   // 3X，从中间帧开批
    CHECK(a.gate && a.first && a.outputs == 3);
    CHECK(t.OnOutput(2, 2, true, true).gate);       // 真帧收尾
    CHECK(t.Batches() == 1 && t.Refused() == 0);
}

// 序号断裂 / present 模式不对 / 真帧先到：本批失效，下一批重新开始。
void test_layout_refusals() {
    FlipBatchTracker t;
    t.SetCapacity(8);
    CHECK(t.OnOutput(3, 0, false, true).gate);
    CHECK(!t.OnOutput(3, 2, false, true).gate);      // 跳过 index 1
    CHECK(!t.Active());
    CHECK(t.OnOutput(3, 0, false, true).gate);       // 重新开批

    FlipBatchTracker u;
    u.SetCapacity(8);
    CHECK(!u.OnOutput(3, 0, false, false).gate);     // 模式不符
    CHECK(u.Refused() == 1);

    FlipBatchTracker v;
    v.SetCapacity(8);
    // 真帧先到（没有批）：不 gate、不算错（1X 时每帧都是真帧）
    CHECK(!v.OnOutput(3, 0, true, true).gate);
    CHECK(v.Refused() == 0);
}

// outputs 变了（活体改 k）⇒ 本批失效，不会把旧批的序号续下去。
void test_outputs_change() {
    FlipBatchTracker t;
    t.SetCapacity(8);
    CHECK(t.OnOutput(3, 0, false, true).gate);       // 4X
    CHECK(!t.OnOutput(2, 1, false, true).gate);      // 换成 3X：outputs 不一致
    CHECK(t.OnOutput(2, 0, false, true).gate);
}

}  // namespace

int main() {
    test_four_x();
    test_three_x();
    test_two_x();
    test_small_chain();
    test_open_late();
    test_layout_refusals();
    test_outputs_change();
    std::printf("%s: pass=%d fail=%d\n", g_fail ? "FAIL" : "OK", g_pass, g_fail);
    return g_fail ? 1 : 0;
}
