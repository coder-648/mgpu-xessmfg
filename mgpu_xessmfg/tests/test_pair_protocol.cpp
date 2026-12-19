// test_pair_protocol.cpp — versioned pairing protocol (v1/v2) pure logic + plan.
#include "mgpu/transport/pair_protocol.h"
#include "mgpu/transport/xm_transport.h"
#include <cstdio>
#include <cstdlib>
#include <cstring>

using namespace mgpu_pair_proto;

static int g_fail = 0;
#define CHECK(x) do { if (!(x)) { std::printf("FAIL %s:%d: %s\n", __FILE__, __LINE__, #x); ++g_fail; } } while (0)
#define CHECK_EQ(a,b) do { if ((a) != (b)) { std::printf("FAIL %s:%d: %s != %s\n", __FILE__, __LINE__, #a, #b); ++g_fail; } } while (0)

static void set_env(const char* k, const char* v) {
#ifdef _WIN32
    _putenv_s(k, v ? v : "");
#else
    if (v != nullptr) { setenv(k, v, 1); } else { unsetenv(k); }
#endif
}

static mgpu_pair::SlotView slot(uint64_t fid, uint64_t qpc, uint64_t pub, uint64_t key) {
    mgpu_pair::SlotView v{};
    v.frame_id = fid; v.frame_qpc_ms = qpc; v.published = pub; v.frame_key = key;
    return v;
}

static void test_spec_and_env() {
    CHECK(valid_spec(default_spec(kPairProtoV1)));
    CHECK(valid_spec(default_spec(kPairProtoV2)));
    CHECK_EQ(default_spec(kPairProtoV2).miss_policy, static_cast<uint32_t>(kMissReanchor));
    CHECK((default_spec(kPairProtoV2).flags & kPairFlagWatermarkGate) != 0u);
    CHECK_EQ(protocol_from_name("v2", kPairProtoV1), static_cast<uint32_t>(kPairProtoV2));
    CHECK_EQ(protocol_from_name("lock_frame", kPairProtoV1), static_cast<uint32_t>(kPairProtoV2));
    CHECK_EQ(protocol_from_name("unknown", kPairProtoV1), static_cast<uint32_t>(kPairProtoV1));

    set_env("MGPU_PAIR_PROTO", "v1"); set_env("MGPU_PAIR_FLAGS", nullptr); set_env("MGPU_PAIR_MISS", nullptr);
    PairProtocolSpec s = spec_from_env();
    CHECK_EQ(s.protocol, static_cast<uint32_t>(kPairProtoV1));
    CHECK_EQ(s.miss_policy, static_cast<uint32_t>(kMissDrop));
    set_env("MGPU_PAIR_PROTO", "v2");
    s = spec_from_env();
    CHECK_EQ(s.protocol, static_cast<uint32_t>(kPairProtoV2));
    CHECK_EQ(s.miss_policy, static_cast<uint32_t>(kMissReanchor));
    set_env("MGPU_PAIR_FLAGS", "0x11"); set_env("MGPU_PAIR_MISS", "drop");
    s = spec_from_env();
    CHECK_EQ(s.flags, 0x11u);
    CHECK_EQ(s.miss_policy, static_cast<uint32_t>(kMissDrop));
    set_env("MGPU_PAIR_PROTO", nullptr); set_env("MGPU_PAIR_FLAGS", nullptr); set_env("MGPU_PAIR_MISS", nullptr);

    PairProtocolSpec bad = default_spec(kPairProtoV2);
    bad.version = kSchemaVersion + 1u;
    CHECK(!valid_spec(bad));
    bad = default_spec(kPairProtoV2); bad.protocol = 99u;
    CHECK(!valid_spec(bad));
}

static void test_v1() {
    mgpu_pair::SlotView sl[3]{ slot(5, 105, 1, 10), slot(6, 139, 1, 11), slot(7, 172, 1, 12) };
    PairContext ctx{};
    ctx.slots = sl; ctx.nslots = 3; ctx.tol_ms = 120u; ctx.pair_on = true;
    ctx.cap_fid = 5u; ctx.cap_qpc_ms = 105ull; ctx.last_seq = 9ull;
    PairDecision d = protocol_v1().evaluate(ctx, default_flags(kPairProtoV1));
    CHECK(d.kind == PairDecisionKind::Paired);
    CHECK_EQ(d.slot, 0); CHECK_EQ(d.seq, 10ull); CHECK(!d.gap);
    ctx.last_seq = 10ull;
    d = protocol_v1().evaluate(ctx, 0u);
    CHECK(d.kind == PairDecisionKind::Duplicate);
    ctx.last_seq = 9ull; ctx.cap_fid = 15u;
    d = protocol_v1().evaluate(ctx, 0u);
    CHECK(d.kind == PairDecisionKind::Miss);
    ctx.cap_fid = 0u; ctx.cap_qpc_ms = 106ull; ctx.last_seq = 9ull;
    d = protocol_v1().evaluate(ctx, 0u);
    CHECK(d.kind == PairDecisionKind::Paired);
    CHECK_EQ(d.slot, 0); CHECK_EQ(d.reason, "pair_ts");
    CHECK(protocol_v1().producer_allow_publish(1000ull, 1ull, 16u, 0xFFFFFFFFu));
}

static void test_v2() {
    mgpu_pair::SlotView sl[3]{ slot(5, 105, 1, 10), slot(6, 139, 1, 11), slot(7, 172, 1, 12) };
    PairContext ctx{};
    ctx.slots = sl; ctx.nslots = 3; ctx.tol_ms = 120u; ctx.pair_on = true;
    ctx.producer_newest = 12ull;
    ctx.marker_ok = false;
    PairDecision d = protocol_v2().evaluate(ctx, default_flags(kPairProtoV2));
    CHECK(d.kind == PairDecisionKind::NoMarker);
    ctx.marker_ok = true; ctx.marker_seq12 = 6u; ctx.marker_ms12 = 139u; ctx.last_seq = 10ull;
    d = protocol_v2().evaluate(ctx, default_flags(kPairProtoV2));
    CHECK(d.kind == PairDecisionKind::Paired);
    CHECK_EQ(d.slot, 1); CHECK_EQ(d.seq, 11ull); CHECK(!d.gap);
    ctx.last_was_exact = true; ctx.last_seq12 = 6u; ctx.last_seq = 11ull; ctx.producer_newest = 11ull;
    d = protocol_v2().evaluate(ctx, default_flags(kPairProtoV2));
    CHECK(d.kind == PairDecisionKind::Duplicate);
    ctx.producer_newest = 12ull;
    d = protocol_v2().evaluate(ctx, default_flags(kPairProtoV2));
    CHECK(d.kind == PairDecisionKind::Miss);
    CHECK(d.reanchor);
    ctx.last_was_exact = false; ctx.last_seq = 9ull; ctx.marker_seq12 = 5u; ctx.marker_ms12 = 300u;
    d = protocol_v2().evaluate(ctx, default_flags(kPairProtoV2));
    CHECK(d.kind == PairDecisionKind::Paired);
    CHECK_EQ(d.slot, 0); CHECK(d.ms_loose);
    ctx.marker_seq12 = 12u; ctx.marker_ms12 = 50u; ctx.producer_newest = 12ull; ctx.last_seq = 10ull;
    d = protocol_v2().evaluate(ctx, default_flags(kPairProtoV2));
    CHECK(d.kind == PairDecisionKind::Miss);
    CHECK(d.reanchor);
    CHECK_EQ(d.reanchor_key, 12ull);
    CHECK_EQ(protocol_v2().miss_wait_iterations(), 0u);
    CHECK(!protocol_v2().publication_paced());
    CHECK(protocol_v1().publication_paced());
    CHECK(find_protocol(kPairProtoV1) != nullptr);
    CHECK(find_protocol(kPairProtoV2) != nullptr);
    CHECK(find_protocol(99u) == nullptr);
    CHECK_EQ(select_protocol(default_spec(99u)).id(), static_cast<uint32_t>(kPairProtoV1));
}
static void test_reanchor_and_watermark() {
    CHECK_EQ(reanchor_key_near(nullptr, 0, 5u, 4101ull), 4101ull);
    CHECK_EQ(reanchor_key_near(nullptr, 0, 4090u, 4101ull), 4090ull);
    CHECK_EQ(reanchor_key_near(nullptr, 0, 4090u, 5ull), 0ull);
    mgpu_pair::SlotView sl[2]{ slot(0, 0, 1, 4100), slot(0, 0, 1, 4105) };
    CHECK_EQ(reanchor_key_near(sl, 2, 4u, 0ull), 4096ull + 4ull);

    // v2 DEGRADED last-slot fallback（补全 miss 分支）：
    mgpu_pair::SlotView sl2[3]{ slot(5, 105, 1, 10), slot(6, 139, 1, 11), slot(7, 172, 1, 12) };
    PairContext c2{};
    c2.slots = sl2; c2.nslots = 3; c2.tol_ms = 120u; c2.pair_on = true;
    c2.marker_ok = true; c2.marker_seq12 = 20u; c2.marker_ms12 = 500u;
    c2.producer_newest = 12ull; c2.last_seq = 12ull;
    c2.have_last_slot = true; c2.last_slot = 1; c2.last_slot_seq = 11ull;
    PairDecision fb = protocol_v2().evaluate(c2, default_flags(kPairProtoV2));
    CHECK(fb.kind == PairDecisionKind::FallbackLastSlot);
    CHECK_EQ(fb.slot, 1); CHECK_EQ(fb.seq, 11ull); CHECK(fb.reanchor);
    CHECK(std::strcmp(fb.reason, "degraded_last_slot") == 0);
    // 关掉 OfFallback 旗标 -> 仍是最初的 Miss 语义
    PairDecision nf = protocol_v2().evaluate(c2, default_flags(kPairProtoV2) & ~kPairFlagOfFallback);
    CHECK(nf.kind == PairDecisionKind::Miss);

    PairProtocolV2 v2;
    const uint32_t f = default_flags(kPairProtoV2);
    CHECK(v2.producer_allow_publish(108ull, 100ull, 16u, f));
    CHECK(!v2.producer_allow_publish(109ull, 100ull, 16u, f));
    CHECK(v2.producer_allow_publish(1000ull, 0ull, 16u, f));
    CHECK(v2.producer_allow_publish(1ull, 1000ull, 16u, f));
    CHECK(v2.producer_allow_publish(1000ull, 100ull, 16u, f & ~kPairFlagWatermarkGate));
}

static void test_plan_integration() {
    set_env("MGPU_PAIR_PROTO", nullptr);
    mgpu::fg::xm::TransportPlan p = mgpu::fg::xm::plan_from_env();
    CHECK_EQ(p.pair.protocol, static_cast<uint32_t>(kPairProtoV1));
    CHECK(p.magic == mgpu::fg::xm::kPlanMagic);
    const char* why = "";
    CHECK(mgpu::fg::xm::plan_check(p, &why));
    CHECK(std::strcmp(why, "ok") == 0);
    const uint32_t crc_v1 = p.crc;
    p.pair = default_spec(kPairProtoV2);
    CHECK(!mgpu::fg::xm::plan_validate(p));
    CHECK(mgpu::fg::xm::plan_seal(p));
    CHECK(p.crc != crc_v1);
    CHECK(mgpu::fg::xm::plan_validate(p));
    CHECK(mgpu::fg::xm::plan_check(p, &why));
    p.pair.protocol = 77u;
    mgpu::fg::xm::plan_seal(p);
    CHECK(!mgpu::fg::xm::plan_check(p, &why));
    CHECK(std::strcmp(why, "pair") == 0);
    set_env("MGPU_PAIR_PROTO", "v2");
    mgpu::fg::xm::TransportPlan q = mgpu::fg::xm::plan_from_env();
    CHECK_EQ(q.pair.protocol, static_cast<uint32_t>(kPairProtoV2));
    CHECK_EQ(q.pair.miss_policy, static_cast<uint32_t>(kMissReanchor));
    set_env("MGPU_PAIR_PROTO", nullptr);
}

int main() {
    test_spec_and_env();
    test_v1();
    test_v2();
    test_reanchor_and_watermark();
    test_plan_integration();
    if (g_fail != 0) { std::printf("pair_protocol tests FAILED: %d\n", g_fail); return 1; }
    std::printf("pair_protocol tests OK\n");
    return 0;
}

