// ============================================================================
//  mgpu_xessmfg / tests / test_fg_data_validity.cpp
//  ★ 2026-12-27（docs/rewrite/89 §2 / 90）：FG 数据有效性纯逻辑单测
//    · Producer 帧有效性判定（缺 MV/DP、tag stale、尺寸不符、camera fallback/invalid、
//      enc fail、colour stale、同帧第二 lane 不误判）
//    · Consumer DataHold1X 状态机（hold/恢复迟滞/计数、colour-only、内容兜底、
//      Execute 失败/输出退化、相机来源切换）
// ============================================================================
#include <cstdio>
#include <cstring>
#include "mgpu/transport/fg_data_validity.h"

using namespace mgpu::fg::data;

static int g_fail = 0;
#define CHECK(c, msg)                                                        \
    do {                                                                     \
        if (!(c)) { std::printf("  [FAIL] %s (line %d)\n", msg, __LINE__); ++g_fail; } \
        else { std::printf("  [ok]   %s\n", msg); }                          \
    } while (0)

static ProducerFrameFacts good_facts() {
    ProducerFrameFacts f{};
    f.seq = 10; f.last_seq = 9; f.gseq = 5; f.last_gseq = 4; f.has_last_valid = true;
    f.mv_present = true; f.dp_present = true;
    f.mv_w = 2560; f.mv_h = 1440; f.dp_w = 2560; f.dp_h = 1440;
    f.decl_mv_w = 2560; f.decl_mv_h = 1440;
    f.has_camera = true; f.has_matrix = true;
    f.frame_qpc_ms = 1000; f.last_frame_qpc_ms = 900;
    return f;
}

static void test_producer() {
    std::printf("== producer_evaluate ==\n");
    {
        const auto v = producer_evaluate(good_facts());
        CHECK(v.valid && v.reason == kOk && !v.camera_fallback, "good frame valid");
    }
    {
        auto f = good_facts(); f.mv_present = false;
        const auto v = producer_evaluate(f);
        CHECK(!v.valid && v.reason == kMvMissing, "mv missing -> mv_missing");
    }
    {
        auto f = good_facts(); f.dp_present = false;
        const auto v = producer_evaluate(f);
        CHECK(!v.valid && v.reason == kDepthMissing, "dp missing -> depth_missing");
    }
    {
        auto f = good_facts(); f.mv_suspect = true;
        const auto v = producer_evaluate(f);
        CHECK(!v.valid && v.reason == kMvStale, "mv suspect -> mv_stale");
    }
    {
        auto f = good_facts(); f.seq = 9;   // same tag seq on a new publish seq
        const auto v = producer_evaluate(f);
        CHECK(!v.valid && v.reason == kTagStale, "same tag seq next frame -> tag_stale");
    }
    {
        auto f = good_facts(); f.seq = 9; f.gseq = 4;   // same publish seq: 2nd lane
        const auto v = producer_evaluate(f);
        CHECK(v.valid, "same-frame 2nd record lane not tag_stale");
    }
    {
        auto f = good_facts(); f.seq = 0; f.frame_qpc_ms = 1000; f.last_frame_qpc_ms = 1000;
        const auto v = producer_evaluate(f);
        CHECK(!v.valid && v.reason == kTagStale, "seq=0 and qpc not advanced -> tag_stale");
    }
    {
        auto f = good_facts(); f.mv_fresh = false;
        const auto v = producer_evaluate(f);
        CHECK(!v.valid && v.reason == kMvStale, "mv not fresh -> mv_stale");
    }
    {
        auto f = good_facts(); f.dp_fresh = false;
        const auto v = producer_evaluate(f);
        CHECK(!v.valid && v.reason == kDepthStale, "dp not fresh -> depth_stale");
    }
    {
        auto f = good_facts(); f.dp_w = 1280; f.dp_h = 720;
        const auto v = producer_evaluate(f);
        CHECK(!v.valid && v.reason == kDimMismatch, "mv/dp dim mismatch -> dim_mismatch");
    }
    {
        auto f = good_facts(); f.decl_mv_w = 1920; f.decl_mv_h = 1080;
        const auto v = producer_evaluate(f);
        CHECK(!v.valid && v.reason == kDimMismatch, "declared dim mismatch -> dim_mismatch");
    }
    {
        auto f = good_facts(); f.colour_fresh = false;
        const auto v = producer_evaluate(f);
        CHECK(!v.valid && v.reason == kColourStale, "colour stale -> colour_stale");
    }
    {
        auto f = good_facts(); f.decl_mv_w = 1920; f.decl_mv_h = 1080;
        f.enforce_decl_dims = false;   // SL tag.extent != MV desc（合法）
        const auto v = producer_evaluate(f);
        CHECK(v.valid, "declared dim != MV desc skipped when SL tag extent differs");
    }
    {
        auto f = good_facts(); f.has_camera = false; f.has_matrix = false;
        const auto v = producer_evaluate(f);
        CHECK(v.valid && v.camera_fallback && v.reason == kOk,
              "no camera -> valid with explicit camera_fallback");
    }
    {
        auto f = good_facts(); f.has_camera = true; f.has_matrix = false; f.camera_finite = false;
        const auto v = producer_evaluate(f);
        CHECK(!v.valid && v.reason == kCameraInvalid, "camera non-finite -> camera_invalid");
    }
    {
        auto f = good_facts(); f.enc_ok = false;
        const auto v = producer_evaluate(f);
        CHECK(!v.valid && v.reason == kEncFail, "enc fail -> enc_fail");
    }
    {
        auto f = good_facts(); f.has_last_valid = false; f.seq = 0; f.frame_qpc_ms = 0;
        const auto v = producer_evaluate(f);
        CHECK(v.valid, "first frame (no history) with seq/qpc=0 valid");
    }
}

static ConsumerObservation full_obs(uint64_t seq, uint64_t now) {
    ConsumerObservation o{};
    o.publication = true;
    o.seq = seq;
    o.now_ms = now;
    o.camera_known = false;   // WGC/bench default: camera unknown
    return o;
}

static void test_consumer() {
    std::printf("== ConsumerDataHold ==\n");
    ConsumerDataHoldConfig c{};   // recover=2, zero/frozen=3, camera edge=2
    {
        ConsumerDataHold d;
        auto o = full_obs(1, 100);
        auto s = d.step(o, c);
        CHECK(!s.hold_1x && !s.recover && !d.holding(), "valid frame no hold");
    }
    {
        // colour-only → hold 1X，不 Exit；reason colour_only
        ConsumerDataHold d;
        auto o = full_obs(1, 100); o.colour_only = true;
        auto s = d.step(o, c);
        CHECK(s.hold_1x && s.enter_hold && d.holding(), "colour-only enters hold_1x");
        CHECK(s.reason == kColourOnly, "colour-only reason");
        o.seq = 2; o.now_ms = 116;
        s = d.step(o, c);
        CHECK(s.hold_1x && !s.enter_hold && s.hold_frames == 2, "colour-only continues hold");
    }
    {
        // data-invalid producer 原因保留；恢复需要连续 N 帧有效（迟滞）
        ConsumerDataHold d;
        auto o = full_obs(1, 100);
        o.colour_only = true; o.data_invalid = true; o.reason = kTagStale;
        auto s = d.step(o, c);
        CHECK(s.hold_1x && s.enter_hold && s.reason == kTagStale, "data-invalid keeps producer reason");
        o = full_obs(2, 200);
        s = d.step(o, c);
        CHECK(s.hold_1x && !s.recover && s.valid_streak == 1, "valid #1 still hold (hysteresis)");
        o = full_obs(3, 216);
        s = d.step(o, c);
        CHECK(!s.hold_1x && s.recover && !d.holding(), "valid #2 recovers");
        CHECK(s.reason == kTagStale, "recover reports held reason");
        CHECK(s.hold_frames == 2, "recover reports hold frames (excl. recovery frame)");
        CHECK(s.hold_ms == 116, "recover reports hold duration ms");
        const auto& k = d.counters();
        CHECK(k.holds == 1 && k.recoveries == 1 && k.data_invalid_frames == 1,
              "counters: holds=1 recoveries=1 data_invalid=1");
        CHECK(k.hold_ms_max == 116 && k.hold_ms_total == 116, "hold ms counters");
    }
    {
        // 恢复前再次无效 → valid_streak 归零
        ConsumerDataHold d;
        auto o = full_obs(1, 100); o.data_invalid = true; o.reason = kDimMismatch;
        d.step(o, c);
        o = full_obs(2, 110); auto s = d.step(o, c);
        CHECK(s.hold_1x && s.valid_streak == 1, "streak=1");
        o = full_obs(3, 120); o.data_invalid = true; o.reason = kDimMismatch;
        s = d.step(o, c);
        CHECK(s.hold_1x && s.valid_streak == 0, "invalid resets streak");
        o = full_obs(4, 130); s = d.step(o, c);
        CHECK(s.hold_1x && s.valid_streak == 1, "streak rebuilds");
        o = full_obs(5, 140); s = d.step(o, c);
        CHECK(s.recover && !s.hold_1x, "recovers after N consecutive valid");
    }
    {
        // 无 publication：状态不变、不额外计 hold
        ConsumerDataHold d;
        auto o = full_obs(1, 100); o.colour_only = true;
        d.step(o, c);
        ConsumerObservation none{};
        none.now_ms = 200;
        const auto s = d.step(none, c);
        CHECK(!s.hold_1x && s.hold_active, "no publication keeps hold_active, no 1X override");
        CHECK(d.hold_frames() == 1, "no publication does not advance hold frames");
    }
    {
        // MV 连续全零 → 第 3 帧触发 hold（mv_zero_frozen）
        ConsumerDataHold d;
        auto o = full_obs(1, 100); o.mv_all_zero = true;
        auto s = d.step(o, c);
        CHECK(!s.hold_1x, "zero mv #1 not yet hold");
        o = full_obs(2, 116); o.mv_all_zero = true; s = d.step(o, c);
        CHECK(!s.hold_1x, "zero mv #2 not yet hold");
        o = full_obs(3, 132); o.mv_all_zero = true; s = d.step(o, c);
        CHECK(s.hold_1x && s.enter_hold && s.reason == kMvZeroFrozen, "zero mv #3 hold mv_zero_frozen");
        o = full_obs(4, 148); o.mv_all_zero = false; s = d.step(o, c);
        CHECK(s.hold_1x && s.valid_streak == 1, "nonzero resets zero streak, hold hysteresis");
        o = full_obs(5, 164); s = d.step(o, c);
        CHECK(s.recover, "recover after zero-mv hold");
    }
    {
        // MV 连续冻结（不同帧但内容指纹相同）→ mv_frozen
        ConsumerDataHold d;
        auto o = full_obs(1, 100); o.mv_same_as_prev = true;
        auto s = d.step(o, c);
        CHECK(!s.hold_1x, "frozen mv #1 not yet hold");
        o = full_obs(2, 116); o.mv_same_as_prev = true; s = d.step(o, c);
        CHECK(!s.hold_1x, "frozen mv #2 not yet hold");
        o = full_obs(3, 132); o.mv_same_as_prev = true; s = d.step(o, c);
        CHECK(s.hold_1x && s.reason == kMvFrozen, "frozen mv #3 hold mv_frozen");
    }
    {
        // Execute 失败 / 输出退化立即 hold
        ConsumerDataHold d;
        auto o = full_obs(1, 100); o.execute_failed = true;
        auto s = d.step(o, c);
        CHECK(s.hold_1x && s.reason == kExecuteFail, "execute fail -> hold execute_fail");
        o = full_obs(2, 116); o.output_degenerate = true;
        s = d.step(o, c);
        CHECK(s.hold_1x && !s.enter_hold, "degenerate while holding stays hold");
        CHECK(d.counters().exec_fail_frames == 1 && d.counters().output_degenerate_frames == 1,
              "exec fail/degenerate counters");
        o = full_obs(3, 132); s = d.step(o, c);
        CHECK(s.hold_1x && s.valid_streak == 1, "clean frame #1 still hold");
        o = full_obs(4, 148); s = d.step(o, c);
        CHECK(s.recover && s.reason == kExecuteFail, "recover reports execute_fail reason");
    }
    {
        // 相机来源切换：real -> fallback 边沿触发 N 帧 hold（reason camera_switch）
        ConsumerDataHold d;
        auto o = full_obs(1, 100); o.camera_known = true; o.camera_fallback = false;
        auto s = d.step(o, c);
        CHECK(!s.hold_1x && !s.enter_hold, "camera real initial no hold");
        o = full_obs(2, 116); o.camera_fallback = true; o.camera_known = true;
        s = d.step(o, c);
        CHECK(s.hold_1x && s.enter_hold && s.reason == kCameraSwitch, "camera switch -> hold camera_switch");
        o = full_obs(3, 132); o.camera_fallback = true; o.camera_known = true;
        s = d.step(o, c);
        CHECK(s.hold_1x && !s.enter_hold, "camera edge hold frame 2");
        o = full_obs(4, 148); o.camera_fallback = true; o.camera_known = true;
        s = d.step(o, c);
        CHECK(s.hold_1x && s.valid_streak == 1, "camera edge done -> hysteresis valid #1");
        o = full_obs(5, 164); o.camera_fallback = true; o.camera_known = true;
        s = d.step(o, c);
        CHECK(s.recover, "camera switch hold recovers");
        CHECK(d.counters().camera_fallback_frames == 4 &&
              d.counters().camera_switch_holds == 1, "camera counters");
    }
    {
        // 禁用开关：任何 invalid 都不 hold（回退旧行为）
        ConsumerDataHold d;
        ConsumerDataHoldConfig off = c; off.enabled = false;
        auto o = full_obs(1, 100); o.colour_only = true; o.data_invalid = true;
        auto s = d.step(o, off);
        CHECK(!s.hold_1x && !d.holding(), "disabled: no hold");
    }
}

int main() {
    std::printf("=== fg_data_validity tests ===\n");
    test_producer();
    test_consumer();
    std::printf("=== %s (fail=%d) ===\n", g_fail == 0 ? "PASS" : "FAIL", g_fail);
    return (g_fail == 0) ? 0 : 1;
}
