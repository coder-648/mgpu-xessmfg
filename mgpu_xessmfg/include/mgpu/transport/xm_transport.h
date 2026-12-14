// ============================================================================
//  mgpu_xessmfg / transport / xm_transport.h
//
//  **传输协议**：消费者在握手时把"用哪种传输 + 参数"写进 DfSync，生产者按它
//  初始化自己的槽布局/编解码状态，双方之后都按这份 spec 传数据。
//
//  三种传输形态（互相独立，各自实现文件）：
//    · kTpCodec        —— MV/Depth 走无损码流（buffer 槽）；lane 决定每条的编码器
//    · kTpRawTexture   —— MV/Depth 走 raw 纹理槽（codec=0，不编解码）
//    · kTpResample     —— 升降采样纹理槽（显式降级路径）
//
//  每条流（lane）：
//    · kLaneLegacyCodec —— 旧 LosslessCodecGpu（buffer 码流）
//    · kLaneFrCodec     —— fr_codec（CSO；无损 32x8 tile）
//    · kLaneRawTexture  —— 直接纹理（无编解码）
//    · 0 = 未知：老生产者/未协商 —— 消费者退回自己的 env 判断（兼容）
// ============================================================================
#pragma once
#include <cstddef>
#include <cstdint>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#ifndef _WIN32
#include <strings.h>   // strcasecmp
#endif

#include "mgpu/transport/xm_protocol.h"   // kStreamMv / kStreamDepth / kStreamUi

namespace mgpu::fg::xm {

enum TransportKind : uint32_t {
    kTpCodec      = 1,   // 无损码流（buffer 槽）
    kTpRawTexture = 2,   // raw 纹理槽
    kTpResample   = 3,   // 降采样/升降采样纹理槽（degraded）
};

enum TransportLane : uint32_t {
    kLaneUnknown      = 0,   // 老生产者：消费者退回 env
    kLaneLegacyCodec  = 1,
    kLaneFrCodec      = 2,
    kLaneRawTexture   = 3,   // 共享纹理槽（直接 2D 纹理）
    kLaneRawBuffer    = 4,   // ★ 2026-12-14：raw 以 **buffer** 承载（任意尺寸都安全）
    kLaneFrCodecDirect = 5,  // ★ 2026-12-14：lock_frame 式 fr——UAV 直写共享槽 / 直读共享槽解码（无 staging/DMA）
};

inline constexpr uint32_t kTpMagic = 0x4D525054u;   // 'TPRM'
inline constexpr uint32_t kPlanMagic = 0x4E414C50u; // 'PLAN'（0x504C414E? 小端）
inline constexpr uint32_t kPlanVersion = 1u;
inline constexpr uint32_t kTpStatePending   = 0;
inline constexpr uint32_t kTpStateApplied   = 1;
inline constexpr uint32_t kTpStateRejected  = 2;

// ---- 按流（per-stream）协议：MV / Depth / UI patch 各自独立选择 ----
//   流 id 复用 xm_protocol.h 的 kStreamMv/kStreamDepth/kStreamUi；这里只加计数常量。
inline constexpr uint32_t kStreamCount = 3u;

enum StreamProtocol : uint32_t {
    kSpCodec      = 1,   // 码流（buffer 槽）
    kSpRawTexture = 2,   // raw 纹理槽
    kSpResample   = 3,   // 升降采样纹理槽
};

enum StreamImpl : uint32_t {
    kImplLegacy = 0,     // 旧 LosslessCodecGpu
    kImplFr     = 1,     // fr_codec（CSO）
    kImplFrDirect = 2,   // ★ 2026-12-14：fr_codec 直写/直读共享槽（lock_frame 式，无 staging/DMA）
};

// 一条流的完整描述（消费者决定：协议、编码器实现、尺寸/比例、槽数、标志）。
struct StreamSpec {
    uint32_t protocol = kSpCodec;
    uint32_t impl     = kImplLegacy;
    uint32_t width    = 0;   // 0 = 自动（MV/DP: 按 pct 或渲染尺寸；UI: 输出尺寸）
    uint32_t height   = 0;
    uint32_t pct      = 0;   // 0 = 自动
    uint32_t slots    = 0;   // 0 = 生产者默认
    uint32_t flags    = 0;
};

struct TransportPlan {
    uint32_t magic   = kPlanMagic;
    uint32_t version = kPlanVersion;
    uint32_t count   = kStreamCount;
    uint32_t reserved = 0;
    StreamSpec s[kStreamCount];
    uint32_t crc = 0;
};

inline uint32_t plan_crc(const TransportPlan& p) {
    const uint8_t* b = reinterpret_cast<const uint8_t*>(&p);
    uint32_t h = 2166136261u;
    const size_t n = offsetof(TransportPlan, crc);
    for (size_t i = 0; i < n; ++i) { h ^= b[i]; h *= 16777619u; }
    return h;
}
inline bool plan_seal(TransportPlan& p) {
    if (p.magic != kPlanMagic) { return false; }
    p.crc = 0;
    p.crc = plan_crc(p);
    return true;
}
inline bool plan_validate(TransportPlan& p) {
    if (p.magic != kPlanMagic || p.version != kPlanVersion) { return false; }
    const uint32_t want = p.crc;
    p.crc = 0;
    const uint32_t got = plan_crc(p);
    p.crc = got;
    return (want == 0u) || (want == got);
}
inline bool plan_valid_proto(uint32_t p) { return p >= kSpCodec && p <= kSpResample; }
inline bool plan_valid_impl(uint32_t i) {
    return i == kImplLegacy || i == kImplFr || i == kImplFrDirect;
}

// ---- 端到端对齐：规范的 lane 映射 + 语义校验 + 规范化字符串 -----------------
//   生产者与消费者**都**用这一份规则：lane 由 (protocol, impl) 唯一决定，
//   两边日志打印同一个 plan_format() 字符串，机械 diff 即可确认对齐。
inline uint32_t plan_lane(const StreamSpec& s) {
    if (s.protocol == kSpCodec) {
        if (s.impl == kImplFrDirect) { return kLaneFrCodecDirect; }
        return (s.impl == kImplFr) ? kLaneFrCodec : kLaneLegacyCodec;
    }
    if (s.protocol == kSpRawTexture) { return kLaneRawBuffer; }  // raw 统一 buffer 承载
    if (s.protocol == kSpResample)   { return kLaneRawTexture; } // 降级：纹理拷贝
    return kLaneUnknown;
}

// 语义校验（与 CRC 分开）：协议/实现/lane/几何/槽数是否自洽。
//   err（可空）返回第一条失败原因，便于两端打印同一个理由。
inline bool plan_check(const TransportPlan& p, const char** err) {
    auto fail = [&](const char* e) { if (err != nullptr) { *err = e; } return false; };
    if (p.magic != kPlanMagic)   { return fail("magic"); }
    if (p.version != kPlanVersion) { return fail("version"); }
    if (p.count != kStreamCount) { return fail("count"); }
    static const char* kNames[kStreamCount] = { "mv", "dp", "ui" };
    for (uint32_t i = 0; i < kStreamCount; ++i) {
        const StreamSpec& s = p.s[i];
        (void)kNames;
        if (!plan_valid_proto(s.protocol)) { return fail("protocol"); }
        if (!plan_valid_impl(s.impl))      { return fail("impl"); }
        // fr 只对 codec 有意义；raw/resample 必须 legacy（impl 字段无意义但必须规范）
        if (s.protocol != kSpCodec && s.impl != kImplLegacy) { return fail("impl-not-codec"); }
        if (s.pct > 100u)                  { return fail("pct"); }
        if (s.slots > kMaxSlots)           { return fail("slots"); }
        if ((s.width == 0u) != (s.height == 0u)) { return fail("wh-pair"); }
        if (s.width != 0u && (s.width < 64u || s.height < 64u)) { return fail("wh-min"); }
        if (plan_lane(s) == kLaneUnknown)  { return fail("lane"); }
    }
    if (err != nullptr) { *err = "ok"; }
    return true;
}

// 规范化字符串（两端日志必须完全一致；用于机械比对）。
//   mv(p1 i0 w0 h0 pc100 sl16 f0 L1) dp(...) ui(...)
inline void plan_format(const TransportPlan& p, char* out, size_t n) {
    if (out == nullptr || n == 0u) { return; }
    out[0] = '\0';
    const char* names[kStreamCount] = { "mv", "dp", "ui" };
    size_t used = 0;
    for (uint32_t i = 0; i < kStreamCount; ++i) {
        const StreamSpec& s = p.s[i];
        const int w = std::snprintf(out + used, (used < n) ? (n - used) : 0u,
                                    "%s(p%u i%u w%u h%u pc%u sl%u f%u L%u)%s",
                                    names[i], s.protocol, s.impl, s.width, s.height,
                                    s.pct, s.slots, s.flags, plan_lane(s),
                                    (i + 1u < kStreamCount) ? " " : "");
        if (w <= 0) { break; }
        used += static_cast<size_t>(w);
        if (used >= n) { return; }
    }
}


inline int plan_stricmp(const char* a, const char* b) {
#ifdef _WIN32
    return _stricmp(a, b);
#else
    return strcasecmp(a, b);
#endif
}

inline StreamProtocol sp_from_name(const char* v, StreamProtocol def) {
    if (v == nullptr || v[0] == '\0') { return def; }
    if (plan_stricmp(v, "codec") == 0) { return kSpCodec; }
    if (plan_stricmp(v, "raw") == 0 || plan_stricmp(v, "texture") == 0) { return kSpRawTexture; }
    if (plan_stricmp(v, "resample") == 0) { return kSpResample; }
    return def;
}
inline StreamImpl impl_from_name(const char* v, StreamImpl def) {
    if (v == nullptr || v[0] == '\0') { return def; }
    if (plan_stricmp(v, "fr") == 0) { return kImplFr; }
    if (plan_stricmp(v, "fr_direct") == 0 || plan_stricmp(v, "frdirect") == 0 ||
        plan_stricmp(v, "frd") == 0) { return kImplFrDirect; }
    if (plan_stricmp(v, "legacy") == 0 || plan_stricmp(v, "lossless") == 0) { return kImplLegacy; }
    return def;
}

// ---- 消费者侧：从 env 生成整个 TransportPlan（默认 = 旧主路径）----
inline TransportPlan plan_from_env() {
    TransportPlan p{};
    // 兼容旧开关：MGPU_TRANSPORT=resample -> 全部 resample
    bool all_resample = false;
    if (const char* e = std::getenv("MGPU_TRANSPORT")) {
        if (plan_stricmp(e, "resample") == 0 || plan_stricmp(e, "texture") == 0) { all_resample = true; }
    }
    // 兼容：MGPU_FR_CODEC=1/d/m 决定默认 impl
    StreamImpl mv_impl = kImplLegacy, dp_impl = kImplLegacy, ui_impl = kImplLegacy;
    if (const char* e = std::getenv("MGPU_FR_CODEC")) {
        if (e[0] == '1') { mv_impl = dp_impl = ui_impl = kImplFr; }
        else if (e[0] == 'd' || e[0] == 'D') { dp_impl = kImplFr; }
        else if (e[0] == 'm' || e[0] == 'M') { mv_impl = kImplFr; }
    }
    // 兼容：MGPU_MV_RAW=1 -> MV/DP raw
    bool mv_raw = false;
    if (const char* e = std::getenv("MGPU_MV_RAW")) { mv_raw = (e[0] == '1'); }

    StreamProtocol mv_p = all_resample ? kSpResample : (mv_raw ? kSpRawTexture : kSpCodec);
    StreamProtocol dp_p = all_resample ? kSpResample : (mv_raw ? kSpRawTexture : kSpCodec);
    // ★ 2026-12-14（端到端对齐）：canonical 的 H 车道把**降采样 HUDless 纹理**直接
    //   拷进 UI 槽（codec=0），所以 UI 的默认协议必须是 raw，计划才是"真话"。
    //   需要码流 patch 时显式 MGPU_UI_PROTO=codec（生产者会切到 encode_patch 路径）。
    StreamProtocol ui_p = all_resample ? kSpResample : kSpRawTexture;
    if (const char* e = std::getenv("MGPU_TRANSPORT_MODE")) {
        if (plan_stricmp(e, "raw") == 0 || plan_stricmp(e, "texture") == 0) {
            mv_p = dp_p = kSpRawTexture;
        } else if (plan_stricmp(e, "resample") == 0) {
            mv_p = dp_p = ui_p = kSpResample;
        } else if (plan_stricmp(e, "codec") == 0) {
            mv_p = dp_p = ui_p = kSpCodec;
        }
    }
    p.s[kStreamMv].protocol    = sp_from_name(std::getenv("MGPU_MV_PROTO"), mv_p);
    p.s[kStreamMv].impl        = impl_from_name(std::getenv("MGPU_MV_IMPL"), mv_impl);
    p.s[kStreamDepth].protocol = sp_from_name(std::getenv("MGPU_DP_PROTO"), dp_p);
    p.s[kStreamDepth].impl     = impl_from_name(std::getenv("MGPU_DP_IMPL"), dp_impl);
    p.s[kStreamUi].protocol    = sp_from_name(std::getenv("MGPU_UI_PROTO"), ui_p);
    p.s[kStreamUi].impl        = impl_from_name(std::getenv("MGPU_UI_IMPL"), ui_impl);

    // ★ 规范化：非码流（raw/resample）没有 impl 语义 -> 一律 legacy。
    //   （否则 MGPU_FR_CODEC=d 之类会给 raw 流留下 impl=fr，计划自相矛盾；
    //     plan_check() 会直接拒绝。）
    for (uint32_t i = 0; i < kStreamCount; ++i) {
        if (p.s[i].protocol != kSpCodec) { p.s[i].impl = kImplLegacy; }
    }

    // 尺寸/比例（0 = 自动）。兼容 MGPU_MV_SCALE_PCT 作用于 MV/DP 两条。
    if (const char* e = std::getenv("MGPU_MV_SCALE_PCT")) {
        const int v = std::atoi(e);
        if (v >= 25 && v <= 100) {
            p.s[kStreamMv].pct = static_cast<uint32_t>(v);
            p.s[kStreamDepth].pct = static_cast<uint32_t>(v);
        }
    }
    if (const char* e = std::getenv("MGPU_XM_SLOTS")) {
        const int v = std::atoi(e);
        if (v >= 2 && v <= 16) {
            p.s[kStreamMv].slots = p.s[kStreamDepth].slots = static_cast<uint32_t>(v);
        }
    }
    if (const char* e = std::getenv("MGPU_FUSE_ENC")) {
        if (e[0] == '1') { p.s[kStreamMv].flags |= 1u; p.s[kStreamDepth].flags |= 1u; }
    }
    (void)plan_seal(p);
    return p;
}


struct TransportSpec {
    uint32_t magic   = kTpMagic;
    uint32_t kind    = kTpCodec;
    uint32_t mv_lane = kLaneLegacyCodec;
    uint32_t dp_lane = kLaneFrCodec;
    uint32_t ui_lane = kLaneLegacyCodec;
    uint32_t mv_pct  = 0;      // MV/Depth 内容百分比（0 = auto/33）
    uint32_t slots   = 0;      // 0 = 生产者默认
    uint32_t flags   = 0;      // bit0 = fuse_enc
    uint32_t crc     = 0;
};

inline uint32_t tp_crc(const TransportSpec& s) {
    const uint8_t* p = reinterpret_cast<const uint8_t*>(&s);
    uint32_t h = 2166136261u;
    const size_t n = offsetof(TransportSpec, crc);
    for (size_t i = 0; i < n; ++i) { h ^= p[i]; h *= 16777619u; }
    return h;
}

inline bool tp_validate(TransportSpec& s) {
    if (s.magic != kTpMagic) { return false; }
    if (s.kind < kTpCodec || s.kind > kTpResample) { return false; }
    const uint32_t want = s.crc;
    s.crc = 0;
    const uint32_t got = tp_crc(s);
    s.crc = got;
    return (want == 0u) || (want == got);
}

inline bool tp_seal(TransportSpec& s) {
    if (s.magic != kTpMagic) { return false; }
    s.crc = 0;
    s.crc = tp_crc(s);
    return true;
}

// ---- 消费者侧：从 env 生成 spec（默认 = 当前主路径：codec + MV legacy + DP fr + 33%）----
inline TransportLane tp_parse_lane(const char* v, TransportLane def) {
    if (v == nullptr || v[0] == '\0') { return def; }
    if (plan_stricmp(v, "legacy") == 0 || plan_stricmp(v, "lossless") == 0) { return kLaneLegacyCodec; }
    if (plan_stricmp(v, "fr") == 0 || plan_stricmp(v, "frcodec") == 0) { return kLaneFrCodec; }
    if (plan_stricmp(v, "fr_direct") == 0 || plan_stricmp(v, "frdirect") == 0 ||
        plan_stricmp(v, "frd") == 0) { return kLaneFrCodecDirect; }
    if (plan_stricmp(v, "raw") == 0 || plan_stricmp(v, "texture") == 0) { return kLaneRawTexture; }
    return def;
}

inline TransportSpec tp_from_env() {
    TransportSpec s{};
    s.kind = kTpCodec;
    // 兼容旧开关：MGPU_TRANSPORT=resample/texture -> resample；MGPU_MV_RAW=1 -> raw
    if (const char* e = std::getenv("MGPU_TRANSPORT")) {
        if (plan_stricmp(e, "resample") == 0 || plan_stricmp(e, "texture") == 0) { s.kind = kTpResample; }
    }
    if (const char* e = std::getenv("MGPU_TRANSPORT_MODE")) {
        if (plan_stricmp(e, "raw") == 0 || plan_stricmp(e, "texture") == 0) { s.kind = kTpRawTexture; }
        else if (plan_stricmp(e, "resample") == 0) { s.kind = kTpResample; }
        else if (plan_stricmp(e, "codec") == 0) { s.kind = kTpCodec; }
    }
    if (const char* e = std::getenv("MGPU_MV_RAW")) {
        if (e[0] == '1') { s.kind = kTpRawTexture; }
    }
    // 兼容旧开关：MGPU_FR_CODEC=1 全 fr / =d 只 depth fr / 其它 -> legacy
    TransportLane mv_def = kLaneLegacyCodec, dp_def = kLaneLegacyCodec;
    if (const char* e = std::getenv("MGPU_FR_CODEC")) {
        if (e[0] == '1') { mv_def = dp_def = kLaneFrCodec; }
        else if (e[0] == 'd' || e[0] == 'D') { dp_def = kLaneFrCodec; }
        else if (e[0] == 'm' || e[0] == 'M') { mv_def = kLaneFrCodec; }
    }
    s.mv_lane = tp_parse_lane(std::getenv("MGPU_MV_LANE"), mv_def);
    s.dp_lane = tp_parse_lane(std::getenv("MGPU_DP_LANE"), dp_def);
    s.ui_lane = tp_parse_lane(std::getenv("MGPU_UI_LANE"), kLaneLegacyCodec);
    // raw 形态下两条都必须是 raw（协议上 raw kind = 无编解码）
    if (s.kind == kTpRawTexture) { s.mv_lane = s.dp_lane = kLaneRawTexture; }
    if (s.kind == kTpResample) { s.kind = kTpResample; }
    if (const char* e = std::getenv("MGPU_MV_SCALE_PCT")) {
        const int v = std::atoi(e);
        s.mv_pct = (v >= 25 && v <= 100) ? static_cast<uint32_t>(v) : 0u;
    }
    if (const char* e = std::getenv("MGPU_XM_SLOTS")) {
        const int v = std::atoi(e);
        s.slots = (v >= 2 && v <= 16) ? static_cast<uint32_t>(v) : 0u;
    }
    if (const char* e = std::getenv("MGPU_FUSE_ENC")) {
        if (e[0] == '1') { s.flags |= 1u; }
    }
    tp_seal(s);
    return s;
}

}  // namespace mgpu::fg::xm
