// ============================================================================
//  tests/dynamic_frame_gap/sim.cpp - host-side proof for
//  dynamic_frame/include/mgpu_pair_core.h :: pub_gap, and for the two decisions the
//  consumer builds on it:
//
//    A1  a publication hole between two TAGGED publications -> reset XeFG history once
//    A8  a hole between two ACCEPTED publications          -> exclude that interval
//                                                             from the rate estimator
//
//  The model below is the consumer's own state machine (last tagged seq / last accepted
//  seq), so "reset exactly once", "coast does not reset" and "1X in between costs one
//  reset" are asserted here rather than argued about.
//  Build+run: tests/dynamic_frame_gap/run.sh
// ============================================================================
#include "mgpu_pair_core.h"

#include <cstdint>
#include <cstdio>

using namespace mgpu_pair;

static int g_fail = 0;
static int g_checks = 0;

static void check(bool ok, const char* what)
{
    ++g_checks;
    if (!ok) { ++g_fail; std::printf("[FAIL] %s\n", what); }
    else     { std::printf("[ ok ] %s\n", what); }
}

// The consumer's tag-side state: baseline + counters, exactly as modules/140_frame.inc
// keeps them (g_df_last_tagged_seq / g_df_gap_resets).
struct TagState
{
    uint64_t last = 0;
    uint32_t resets = 0;

    // One tagged batch for publication `seq`. Returns whether history was reset.
    bool tag(uint64_t seq)
    {
        const bool gap = pub_gap(seq, last);
        if (seq != 0 && (last == 0 || seq > last)) { last = seq; }
        if (gap) { ++resets; }
        return gap;
    }
};

// The consumer's accept-side state: one boolean per accepted frame (A8).
struct AcceptState
{
    uint64_t last = 0;
    // Returns true when this accepted frame's interval spans a hole (do not feed it to
    // the input-rate estimator).
    bool accept(uint64_t seq)
    {
        const bool spans = pub_gap(seq, last);
        last = seq;
        return spans;
    }
};

int main()
{
    std::printf("=== dynamic_frame_gap: pub_gap ===\n");

    check(!pub_gap(0, 0),    "start: seq 0 / no baseline is not a gap");
    check(!pub_gap(7, 0),    "start: first publication after no baseline is not a gap");
    check(!pub_gap(0, 7),    "seq 0 never counts as a gap");
    check(!pub_gap(8, 7),    "consecutive publications (+1) are not a gap");
    check(!pub_gap(7, 7),    "coast re-tagging the same publication is not a gap");
    check(pub_gap(9, 7),     "one skipped publication (delta 2) is a gap");
    check(pub_gap(20, 7),    "many skipped publications is one gap");
    check(!pub_gap(5, 7),    "a non-advancing / older seq is not a gap (session change)");

    std::printf("\n=== dynamic_frame_gap: A1 reset decision (tag side) ===\n");
    {
        TagState t;
        check(!t.tag(10), "first tag: no reset");
        check(!t.tag(11), "consecutive tag: no reset");
        check(!t.tag(11), "coast: re-tagging the same publication does not reset");
        // Publication 12 was presented as 1X (or dropped by the slot gate): it is never
        // tagged, so the baseline stays at 11 and the next tag is 13.
        check(t.tag(13),  "12 never tagged: the next tag sees a hole and resets");
        check(t.resets == 1, "exactly one reset so far");
        check(!t.tag(14), "the frame after the reset is consecutive again");
        check(t.resets == 1, "no extra reset once consecutive");
        check(t.tag(20),  "six publications never tagged: one hole");
        check(t.resets == 2, "a multi-frame hole still costs exactly one reset");
        check(!t.tag(5),  "stale / rewound seq (new session): no reset");
        check(t.last == 20, "a rewound baseline is not lowered");
        check(!t.tag(21), "the producer's counter continues: no reset");
        check(t.resets == 2, "total resets still 2");
    }

    std::printf("\n=== dynamic_frame_gap: A8 sample exclusion (accept side) ===\n");
    {
        AcceptState a;
        check(!a.accept(10), "first accepted frame: no interval to exclude");
        check(!a.accept(11), "consecutive accepted frames: sample is usable");
        check(a.accept(13),  "12 was accepted but dropped by the gate: interval spans a hole");
        check(!a.accept(14), "baseline already moved: the next interval is usable again");
        check(a.accept(18),  "several publications missing: interval spans a hole");
        check(!a.accept(19), "recovered");
    }
    {
        // The difference between the two baselines is the point: a publication that was
        // accepted but never tagged (slot gate) is a hole for A1, not for A8.
        TagState t;
        AcceptState a;
        t.tag(10); a.accept(10);
        a.accept(11);                 // accepted, then dropped by the slot gate: never tagged
        check(!a.accept(12),          "12 follows 11 on the accept side: interval usable");
        check(t.tag(12),              "12 follows 10 on the tag side: one hole, reset");
    }

    std::printf("\n%d checks, %d failure(s)\n", g_checks, g_fail);
    return g_fail == 0 ? 0 : 1;
}
