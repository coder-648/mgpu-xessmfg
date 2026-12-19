// ============================================================================
//  mgpu_xessmfg / transport / pair_protocol.h
//
//  **配对协议抽象（带版本，纯逻辑、平台无关）**。
//
//  与传输协议（xm_transport.h）同构：
//    · 消费者选择配对协议（PairProtocolSpec: schema version + protocol id +
//      flags + miss policy），随 TransportPlan 下发；生产者按选定协议交互。
//    · 每种协议独立实现 IPairProtocol：
//        v1 = 现有主路径（marker/frame_id+ms12 精确匹配 + 无 marker 时间戳兜底）
//        v2 = lock_frame 风格（WGC 颜色锚定：严格 marker 配对、重复帧丢弃、
//             miss 立即 re-anchor 水位、不阻塞等 MV；生产者按水位窗口限发）
//    · 运行时消费者/生产者只持有 IPairProtocol* 与 PairProtocolSpec，
//      配对规则不再散落在 host_pipeline / producer publish 里。
// ============================================================================
#pragma once
#include <cstdint>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#ifndef _WIN32
#include <strings.h>
#endif

#include "mgpu/transport/pair_core.h"

namespace mgpu_pair_proto {

inline constexpr uint32_t kSchemaVersion = 1u;

enum PairProtocolId : uint32_t {
    kPairProtoNone = 0u,
    kPairProtoV1   = 1u,   // marker exact + legacy timestamp fallback
    kPairProtoV2   = 2u,   // lock_frame WGC-anchor: exact + reanchor + watermark
};

enum PairMissPolicy : uint32_t {
    kMissDrop     = 0u,   // v1: miss 由上层有限等待/acquire_next 兜底
    kMissReanchor = 1u,   // v2: miss 立刻重锚水位并丢弃本颜色（不等 MV）
};

// 能力位（生产者写进 XmControl.pair_proto_caps；消费者据此协商降级）
inline constexpr uint32_t kPairCapV1         = 1u << 0;
inline constexpr uint32_t kPairCapV2         = 1u << 1;
inline constexpr uint32_t kPairCapWatermark  = 1u << 2;
inline constexpr uint32_t kPairCapReanchor   = 1u << 3;
inline constexpr uint32_t kPairCapOfFallback = 1u << 4;   // 预留：OF/last-slot 降级
inline constexpr uint32_t kPairCapAll        = kPairCapV1 | kPairCapV2 |
                                               kPairCapWatermark | kPairCapReanchor;

// 协议标志（随 spec 下发）
inline constexpr uint32_t kPairFlagWatermarkGate = 1u << 0;  // 生产者按消费端水位窗口限发
inline constexpr uint32_t kPairFlagMissReanchor  = 1u << 1;  // miss 立即重锚（不等待）
inline constexpr uint32_t kPairFlagDuplicateDrop = 1u << 2;  // 重复颜色直接丢弃
inline constexpr uint32_t kPairFlagGapSelfPair   = 1u << 3;  // 序列 gap 时本批 self-pair
inline constexpr uint32_t kPairFlagOfFallback    = 1u << 4;  // 预留：配对 miss 用 OF/last-slot 降级

// 版本化的配对协议描述（随 TransportPlan 下发，参与 CRC/校验/日志）
struct PairProtocolSpec {
    uint32_t version     = kSchemaVersion;
    uint32_t protocol    = kPairProtoV1;
    uint32_t flags       = 0u;
    uint32_t miss_policy = kMissDrop;
};

inline const char* protocol_name(uint32_t id) {
    switch (id) {
        case kPairProtoV1: return "v1";
        case kPairProtoV2: return "v2";
        default:           return "none";
    }
}

inline const char* miss_policy_name(uint32_t p) {
    return (p == kMissReanchor) ? "reanchor" : "drop";
}

inline bool protocol_valid(uint32_t id) { return id == kPairProtoV1 || id == kPairProtoV2; }

inline uint32_t default_flags(uint32_t protocol) {
    if (protocol == kPairProtoV2) {
        return kPairFlagWatermarkGate | kPairFlagMissReanchor |
               kPairFlagDuplicateDrop | kPairFlagGapSelfPair | kPairFlagOfFallback;
    }
    return kPairFlagGapSelfPair;
}

inline uint32_t default_miss_policy(uint32_t protocol) {
    return (protocol == kPairProtoV2) ? kMissReanchor : kMissDrop;
}

inline PairProtocolSpec default_spec(uint32_t protocol = kPairProtoV1) {
    PairProtocolSpec s{};
    s.version     = kSchemaVersion;
    s.protocol    = protocol_valid(protocol) ? protocol : kPairProtoV1;
    s.flags       = default_flags(s.protocol);
    s.miss_policy = default_miss_policy(s.protocol);
    return s;
}

inline uint32_t protocol_from_name(const char* v, uint32_t def) {
    if (v == nullptr || v[0] == '\0') { return def; }
    auto eq = [](const char* a, const char* b) {
#ifdef _WIN32
        return _stricmp(a, b) == 0;
#else
        return strcasecmp(a, b) == 0;
#endif
    };
    if (eq(v, "v1") || eq(v, "1") || eq(v, "legacy") || eq(v, "marker"))
        { return kPairProtoV1; }
    if (eq(v, "v2") || eq(v, "2") || eq(v, "lock") || eq(v, "lock_frame") ||
        eq(v, "wgc_anchor") || eq(v, "anchor"))
        { return kPairProtoV2; }
    return def;
}

inline uint32_t miss_policy_from_name(const char* v, uint32_t def) {
    if (v == nullptr || v[0] == '\0') { return def; }
#ifdef _WIN32
    const bool reanchor = (_stricmp(v, "reanchor") == 0) || (_stricmp(v, "1") == 0);
    const bool drop     = (_stricmp(v, "drop") == 0) || (_stricmp(v, "0") == 0);
#else
    const bool reanchor = (strcasecmp(v, "reanchor") == 0) || (strcmp(v, "1") == 0);
    const bool drop     = (strcasecmp(v, "drop") == 0) || (strcmp(v, "0") == 0);
#endif
    if (reanchor) { return kMissReanchor; }
    if (drop)     { return kMissDrop; }
    return def;
}

inline bool valid_spec(const PairProtocolSpec& s) {
    if (s.version != kSchemaVersion) { return false; }
    if (!protocol_valid(s.protocol)) { return false; }
    if (s.miss_policy != kMissDrop && s.miss_policy != kMissReanchor) { return false; }
    return true;
}

// 消费者侧：从 env 选择配对协议（默认 v1，保持现行主路径）。
//   MGPU_PAIR_PROTO=v1|v2|lock|anchor
//   MGPU_PAIR_FLAGS=<u32>   （缺省使用协议默认 flags）
//   MGPU_PAIR_MISS=drop|reanchor
inline PairProtocolSpec spec_from_env() {
    uint32_t proto = kPairProtoV1;
    if (const char* e = std::getenv("MGPU_PAIR_PROTO")) {
        proto = protocol_from_name(e, kPairProtoV1);
    }
    PairProtocolSpec s = default_spec(proto);
    if (const char* e = std::getenv("MGPU_PAIR_FLAGS")) {
        if (e[0] != '\0') { s.flags = static_cast<uint32_t>(std::strtoul(e, nullptr, 0)); }
    }
    if (const char* e = std::getenv("MGPU_PAIR_MISS")) {
        s.miss_policy = miss_policy_from_name(e, s.miss_policy);
    }
    return s;
}

inline void format_spec(const PairProtocolSpec& s, char* out, size_t n) {
    if (out == nullptr || n == 0u) { return; }
    std::snprintf(out, n, "pair(v%u p%u:%s f0x%X miss=%s)",
                  s.version, s.protocol, protocol_name(s.protocol),
                  s.flags, miss_policy_name(s.miss_policy));
}

inline bool spec_equal(const PairProtocolSpec& a, const PairProtocolSpec& b) {
    return a.version == b.version && a.protocol == b.protocol &&
           a.flags == b.flags && a.miss_policy == b.miss_policy;
}

// ---------------------------------------------------------------- 决策结果
enum class PairDecisionKind : uint32_t {
    Paired = 0,       // 精确命中（slot >= 0, seq = frame_key）
    Duplicate = 1,    // 同帧重复交付 → 丢弃，不 Present，不推进 seq
    Miss = 2,         // 没有匹配的 publication
    Ambiguous = 3,    // 两个槽同 seq12（回绕歧义）→ 绝不猜
    NoMarker = 4,     // v2：颜色没有可读 marker
    FallbackLastSlot = 5, // v2 DEGRADED：用 last verified MV/depth 保持输出（OF 入口）
};

struct PairContext {
    bool pair_on = true;
    bool marker_ok = false;       // 是否解出了 marker（v2 必需）
    uint32_t marker_seq12 = 0u;
    uint32_t marker_ms12 = 0u;
    uint32_t cap_fid = 0u;        // v1 兼容：WGC FrameArrival frame_id
    uint64_t cap_qpc_ms = 0ull;   // v1 兼容：无 marker 时的时间戳兜底
    const mgpu_pair::SlotView* slots = nullptr;
    int nslots = 0;
    uint64_t last_seq = 0ull;         // 上一次成功配对的 frame_key
    uint32_t last_seq12 = 0u;         // 上一次成功配对的 marker seq12
    bool last_was_exact = false;      // 上一次是否 exact 命中（v2 重复判定）
    uint64_t producer_newest = 0ull;  // 环里最大的 frame_key（v2 reanchor/重复判定）
    // v2 DEGRADED：最后一个验证成功的 MV/Depth 槽（miss 时保底）
    bool     have_last_slot = false;
    int      last_slot = -1;
    uint64_t last_slot_seq = 0ull;
    uint32_t tol_ms = 120u;
};

struct PairDecision {
    PairDecisionKind kind = PairDecisionKind::Miss;
    int slot = -1;
    uint64_t seq = 0ull;
    bool gap = false;
    bool ms_loose = false;
    bool reanchor = false;
    uint64_t reanchor_key = 0ull;
    uint32_t seq12 = 0u;
    uint32_t ms12 = 0u;
    const char* reason = "ok";
};

// 重锚：用 marker 的 seq12 在 producer_newest 附近（同 4K 块 / ±1 块）挑最近的完整 seq。
inline uint64_t reanchor_key_near(const mgpu_pair::SlotView* slots, int nslots,
                                  uint32_t seq12, uint64_t producer_newest,
                                  uint64_t max_delta = 512ull) {
    uint64_t newest = producer_newest;
    for (int i = 0; i < nslots; ++i) {
        if (slots != nullptr && slots[i].frame_key > newest) { newest = slots[i].frame_key; }
    }
    if (newest == 0ull) { return 0ull; }
    const uint64_t block = newest & ~0xFFFull;
    uint64_t best = 0ull;
    int64_t best_mag = 0x7FFFFFFFFFFFFFFFll;
    for (int step = -1; step <= 1; ++step) {
        const int64_t cand = static_cast<int64_t>(block) +
                             static_cast<int64_t>(step) * 4096 +
                             static_cast<int64_t>(seq12);
        if (cand <= 0) { continue; }
        const int64_t delta = cand - static_cast<int64_t>(newest);
        const int64_t mag = (delta < 0) ? -delta : delta;
        if (mag < best_mag) { best_mag = mag; best = static_cast<uint64_t>(cand); }
    }
    if (best == 0ull || best_mag > static_cast<int64_t>(max_delta)) { return 0ull; }
    return best;
}


// ---------------------------------------------------------------- 协议接口
class IPairProtocol {
public:
    virtual ~IPairProtocol() = default;
    virtual uint32_t    id() const = 0;
    virtual const char* name() const = 0;
    virtual uint32_t    capabilities() const = 0;
    virtual uint32_t    default_flags() const = 0;
    virtual uint32_t    default_miss_policy() const = 0;

    // 核心：给定一帧 WGC 颜色身份 + 当前环快照，返回配对决策。
    virtual PairDecision evaluate(const PairContext& ctx, uint32_t flags) const = 0;

    // 生产者侧：按选定协议决定该帧是否发布/是否被水位窗口挡住（v1 永远放行）。
    virtual bool producer_allow_publish(uint64_t seq, uint64_t watermark_key,
                                        uint32_t slots, uint32_t flags) const = 0;

    // 运行时策略参数（host 用它决定 miss 后行为，而不是自己 if(proto==...)）。
    virtual uint32_t miss_wait_iterations() const = 0;
    virtual bool     allow_timestamp_fallback() const = 0;
    virtual bool     use_loose_seq_match() const = 0;
    virtual bool     reanchor_on_miss() const = 0;
    virtual bool     needs_marker() const = 0;
    // 是否以生产者 publication 作为节拍（v1）；v2 以 WGC 颜色到达为唯一节拍。
    virtual bool     publication_paced() const = 0;
};

class PairProtocolV1 final : public IPairProtocol {
public:
    uint32_t id() const override { return kPairProtoV1; }
    const char* name() const override { return "v1"; }
    uint32_t capabilities() const override { return kPairCapV1; }
    uint32_t default_flags() const override { return mgpu_pair_proto::default_flags(kPairProtoV1); }
    uint32_t default_miss_policy() const override { return kMissDrop; }
    uint32_t miss_wait_iterations() const override { return 400u; }
    bool allow_timestamp_fallback() const override { return true; }
    bool use_loose_seq_match() const override { return false; }
    bool reanchor_on_miss() const override { return false; }
    bool needs_marker() const override { return false; }
    bool publication_paced() const override { return true; }

    bool producer_allow_publish(uint64_t, uint64_t, uint32_t, uint32_t) const override {
        return true;
    }

    PairDecision evaluate(const PairContext& ctx, uint32_t) const override {
        PairDecision d{};
        if (!ctx.pair_on) { d.reason = "pair_off"; return d; }
        // 兼容旧路径：无 marker（cap_fid==0）时按时间戳找；有 marker 时只信 marker。
        if (ctx.cap_fid == 0u) {
            if (!allow_timestamp_fallback() || ctx.cap_qpc_ms == 0ull || ctx.slots == nullptr ||
                ctx.nslots <= 0) {
                d.kind = PairDecisionKind::NoMarker;
                d.reason = "no_marker";
                return d;
            }
            const double cm = static_cast<double>(ctx.cap_qpc_ms);
            int best_slot = -1;
            double best_dt = 1.0e9;
            for (int i = 0; i < ctx.nslots; ++i) {
                const uint64_t t = ctx.slots[i].frame_qpc_ms;
                if (t == 0ull) { continue; }
                const double dt = cm - static_cast<double>(t);
                if (dt < -2.0 || dt > 250.0) { continue; }
                if (dt < best_dt) { best_dt = dt; best_slot = i; }
            }
            if (best_slot < 0) {
                d.reason = "ts_no_slot";
                return d;
            }
            const uint64_t fk = ctx.slots[best_slot].frame_key;
            if (fk != 0ull && fk > ctx.last_seq) {
                d.kind = PairDecisionKind::Paired;
                d.slot = best_slot;
                d.seq = fk;
                d.gap = (ctx.last_seq != 0ull && fk != ctx.last_seq + 1ull);
                d.reason = "pair_ts";
            } else {
                d.kind = PairDecisionKind::Duplicate;
                d.reason = "ts_duplicate";
            }
            return d;
        }
        // marker 精确匹配（seq12 + ms12 环差 <= tol）
        const uint32_t seq12 = ctx.cap_fid & 0xFFFu;
        const uint32_t ms12  = static_cast<uint32_t>(ctx.cap_qpc_ms & 0xFFFu);
        const mgpu_pair::Match m = mgpu_pair::find_exact(
            ctx.slots, ctx.nslots, seq12, ms12, ctx.tol_ms, true);
        d.seq12 = seq12;
        d.ms12 = ms12;
        if (m.slot >= 0 && !m.ambiguous) {
            const uint64_t fk = ctx.slots[m.slot].frame_key;
            if (fk != 0ull && fk > ctx.last_seq) {
                d.kind = PairDecisionKind::Paired;
                d.slot = m.slot;
                d.seq = fk;
                d.gap = (ctx.last_seq != 0ull && fk != ctx.last_seq + 1ull);
                d.reason = "exact";
            } else {
                d.kind = PairDecisionKind::Duplicate;
                d.reason = "consumed";
            }
            return d;
        }
        if (m.ambiguous) {
            d.kind = PairDecisionKind::Ambiguous;
            d.reason = "ambiguous";
        } else {
            d.reason = "no_slot";
        }
        return d;
    }
};


class PairProtocolV2 final : public IPairProtocol {
public:
    uint32_t id() const override { return kPairProtoV2; }
    const char* name() const override { return "v2"; }
    uint32_t capabilities() const override {
        return kPairCapV2 | kPairCapWatermark | kPairCapReanchor;
    }
    uint32_t default_flags() const override { return mgpu_pair_proto::default_flags(kPairProtoV2); }
    uint32_t default_miss_policy() const override { return kMissReanchor; }
    uint32_t miss_wait_iterations() const override { return 0u; }
    bool allow_timestamp_fallback() const override { return false; }
    bool use_loose_seq_match() const override { return true; }
    bool reanchor_on_miss() const override { return true; }
    bool needs_marker() const override { return true; }
    bool publication_paced() const override { return false; }

    bool producer_allow_publish(uint64_t seq, uint64_t watermark_key,
                                uint32_t slots, uint32_t flags) const override {
        if ((flags & kPairFlagWatermarkGate) == 0u) { return true; }
        if (watermark_key == 0ull) { return true; }
        // 旧消费者残留的 far-ahead 水位：允许发布，否则永远停发。
        if (watermark_key > seq + 256ull) { return true; }
        uint32_t window = slots / 2u;
        if (window < 2u) { window = 2u; }
        return seq <= watermark_key + static_cast<uint64_t>(window);
    }

    PairDecision evaluate(const PairContext& ctx, uint32_t flags) const override {
        PairDecision d{};
        if (!ctx.pair_on) { d.reason = "pair_off"; return d; }
        if (!ctx.marker_ok) {
            d.kind = PairDecisionKind::NoMarker;
            d.reason = "unreadable";
            return d;
        }
        const uint32_t seq12 = ctx.marker_seq12;
        const uint32_t ms12  = ctx.marker_ms12;
        d.seq12 = seq12;
        d.ms12  = ms12;

        // lock_frame 语义：同一身份重复交付只有在 producer 没继续发布新帧时才算
        // 真正的 duplicate；producer 已前进则让旧颜色走 miss/reanchor。
        if (seq12 == (ctx.last_seq12 & 0xFFFu) &&
            ctx.producer_newest <= ctx.last_seq) {
            d.kind = PairDecisionKind::Duplicate;
            d.reason = "duplicate";
            return d;
        }

        const mgpu_pair::Match exact = mgpu_pair::find_exact(
            ctx.slots, ctx.nslots, seq12, ms12, ctx.tol_ms, true);
        mgpu_pair::Match m = exact;
        if (m.slot < 0 && use_loose_seq_match()) {
            // WGC 时间戳可能偏晚；seq12 唯一时仍可无歧义配对（ms12 仅记 flag）。
            const mgpu_pair::Match loose = mgpu_pair::find_exact(
                ctx.slots, ctx.nslots, seq12, ms12, ctx.tol_ms, false);
            if (loose.slot >= 0 && !loose.ambiguous) {
                m = loose;
                d.ms_loose = true;
            }
        }
        if (m.slot >= 0 && !m.ambiguous) {
            const uint64_t fk = ctx.slots[m.slot].frame_key;
            if (fk != 0ull && fk > ctx.last_seq) {
                d.kind = PairDecisionKind::Paired;
                d.slot = m.slot;
                d.seq = fk;
                d.gap = (ctx.last_seq != 0ull && fk != ctx.last_seq + 1ull);
                d.reason = d.ms_loose ? "loose" : "exact";
                return d;
            }
            d.reason = "stale_colour";
        } else if (m.ambiguous) {
            d.kind = PairDecisionKind::Ambiguous;
            d.reason = "ambiguous";
        } else {
            d.reason = "no_slot";
        }
        if (reanchor_on_miss() && (flags & kPairFlagMissReanchor) != 0u) {
            d.reanchor = true;
            d.reanchor_key = reanchor_key_near(ctx.slots, ctx.nslots, seq12,
                                               ctx.producer_newest);
        }
        // v2 DEGRADED（lock_frame last verified slot）：本帧颜色仍在手，
        // 用最后一个验证成功的 MV/depth 维持输出（后续可由 OF 提供
        // 更新的运动场）；水位仍然重锚、不把它当 verified。
        if ((flags & kPairFlagOfFallback) != 0u && ctx.have_last_slot &&
            ctx.last_slot >= 0 && ctx.last_slot < ctx.nslots) {
            d.kind = PairDecisionKind::FallbackLastSlot;
            d.slot = ctx.last_slot;
            d.seq  = ctx.last_slot_seq;
            d.reason = (d.reanchor ? "degraded_last_slot" : "last_slot");
        }
        return d;
    }
};

// 协议注册表（消费者/生产者只通过 id 取实现，代码级解耦）。
inline const IPairProtocol& protocol_v1() {
    static const PairProtocolV1 p;
    return p;
}
inline const IPairProtocol& protocol_v2() {
    static const PairProtocolV2 p;
    return p;
}
inline const IPairProtocol* find_protocol(uint32_t id) {
    if (id == kPairProtoV2) { return &protocol_v2(); }
    if (id == kPairProtoV1) { return &protocol_v1(); }
    return nullptr;
}
inline const IPairProtocol& select_protocol(const PairProtocolSpec& spec) {
    const IPairProtocol* p = find_protocol(spec.protocol);
    return (p != nullptr) ? *p : protocol_v1();
}

}  // namespace mgpu_pair_proto

