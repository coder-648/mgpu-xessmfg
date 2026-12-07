// ============================================================================
//  mgpu_xessmfg / tests / test_stream_plan.cpp
//
//  容量/几何规划（transport/stream_plan.h）的离线校验：
//    · 内容尺寸 = render × StreamPercent；slot = 内容向上对齐；
//    · MV/depth 尺寸不同 -> needs_rebuild；禁止重建时失败；
//    · codec 槽字节与 lossless_codec.h 的 264 字/tile 一致；
//    · 每条流独立 slots（UI/HUDless 短环）；总容量 64K 对齐；
//    · 超预算/非法尺寸显式失败。
// ============================================================================
#include <cstdio>
#include <cstdint>

#include "mgpu/transport/stream_plan.h"
#include "mgpu/fg/lossless_codec.h"

namespace {
int g_fail = 0;
int g_checks = 0;
void check(bool ok, const char* what) {
    ++g_checks;
    if (!ok) { ++g_fail; std::printf("FAIL: %s\n", what); }
}
}  // namespace

int main() {
    using namespace mgpu::fg;

    // 1) 默认：1440p render、MV 100%、depth 150% -> 内容不同（消费端重建）。
    RingRequest r;
    r.transport_slots = 16;
    r.mv_percent = 100;
    r.depth_percent = 150;
    RingPlan p = plan_ring(2560, 1440, r);
    check(p.ok, "default plan ok");
    check(p.needs_rebuild, "mv/depth differ -> needs_rebuild");
    check(p.streams[kPlanMv].content_w == 2560u && p.streams[kPlanMv].content_h == 1440u,
          "mv content = render * 100%");
    check(p.streams[kPlanDepth].content_w == 3840u && p.streams[kPlanDepth].content_h == 2160u,
          "depth content = render * 150%");
    check(p.streams[kPlanMv].slots == 16u && p.streams[kPlanDepth].slots == 16u,
          "mv/depth slots = transport_slots");
    check((p.streams[kPlanMv].total_bytes % 65536ull) == 0ull, "mv total 64K aligned");
    check(p.total_bytes > p.streams[kPlanMv].total_bytes, "total includes both streams");

    // 2) 禁止重建 -> 显式失败。
    RingRequest strict = r;
    strict.require_same_content = true;
    RingPlan bad = plan_ring(2560, 1440, strict);
    check(!bad.ok, "require_same_content rejects mismatch");

    // 3) 相同 percent -> 无需重建；UI/HUDless 独立短环。
    RingRequest same = r;
    same.depth_percent = 100;
    same.ui_enabled = true;
    same.ui_slots = 8;
    same.hudless_enabled = true;
    same.hudless_slots = 4;
    RingPlan ps = plan_ring(1920, 1080, same);
    check(ps.ok && !ps.needs_rebuild, "equal percent needs no rebuild");
    check(ps.streams[kPlanUi].slots == 8u, "ui uses ui_slots");
    check(ps.streams[kPlanHudless].slots == 4u, "hudless uses hudless_slots");
    check(ps.streams[kPlanUi].enabled && ps.streams[kPlanHudless].enabled, "optional streams on");

    // 4) 对齐与容量：70x21 -> slot 72x24；纹理 bpp=4。
    RingRequest small;
    small.mv_percent = 100;
    small.depth_percent = 100;
    small.transport_slots = 2;
    RingPlan psm = plan_ring(70, 21, small);
    check(psm.ok, "small plan ok");
    check(psm.streams[kPlanMv].slot_w == 72u && psm.streams[kPlanMv].slot_h == 24u,
          "texture slot aligned to 8");
    check(psm.streams[kPlanMv].total_bytes == plan_align64k(72ull * 24ull * 4ull) * 2ull,
          "texture slot bytes = w*h*bpp, 64K aligned, times slots");

    // 5) codec 槽字节必须与 lossless_codec 的固定 264 字/tile 一致。
    check(plan_codec_slot_bytes(70, 21) == codec_slot_bytes(70, 21),
          "codec slot bytes match lossless_codec");
    RingRequest cod;
    cod.mv_percent = 100;
    cod.depth_percent = 100;
    cod.codec_mv = true;
    cod.codec_depth = true;
    cod.transport_slots = 4;
    RingPlan pc = plan_ring(64, 32, cod);
    check(pc.ok, "codec plan ok");
    check(pc.streams[kPlanMv].slot_w == 64u && pc.streams[kPlanMv].slot_h == 32u,
          "codec slot keeps content dims");
    check(pc.streams[kPlanMv].slot_bytes == codec_slot_bytes(64, 32), "codec per-slot bytes");

    // 6) 预算：小于总容量 -> 失败。
    RingRequest budget = r;
    budget.budget_bytes = p.total_bytes - 1ull;
    check(!plan_ring(2560, 1440, budget).ok, "budget too small rejected");

    // 7) 非法尺寸。
    check(!plan_ring(8, 8, r).ok, "tiny render rejected");

    // 8) 未启用流不占容量。
    check(psm.streams[kPlanUi].total_bytes == 0ull &&
          psm.streams[kPlanHudless].total_bytes == 0ull, "disabled streams cost nothing");

    std::printf("%s: %d checks, %d failures\n",
                g_fail == 0 ? "PASS" : "FAIL", g_checks, g_fail);
    return g_fail == 0 ? 0 : 1;
}
