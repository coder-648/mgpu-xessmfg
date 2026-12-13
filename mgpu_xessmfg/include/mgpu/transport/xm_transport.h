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
#include <cstdlib>
#include <cstring>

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
    kLaneRawTexture   = 3,
};

inline constexpr uint32_t kTpMagic = 0x4D525054u;   // 'TPRM'
inline constexpr uint32_t kTpStatePending   = 0;
inline constexpr uint32_t kTpStateApplied   = 1;
inline constexpr uint32_t kTpStateRejected  = 2;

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
    if (_stricmp(v, "legacy") == 0 || _stricmp(v, "lossless") == 0) { return kLaneLegacyCodec; }
    if (_stricmp(v, "fr") == 0 || _stricmp(v, "frcodec") == 0) { return kLaneFrCodec; }
    if (_stricmp(v, "raw") == 0 || _stricmp(v, "texture") == 0) { return kLaneRawTexture; }
    return def;
}

inline TransportSpec tp_from_env() {
    TransportSpec s{};
    s.kind = kTpCodec;
    // 兼容旧开关：MGPU_TRANSPORT=resample/texture -> resample；MGPU_MV_RAW=1 -> raw
    if (const char* e = std::getenv("MGPU_TRANSPORT")) {
        if (_stricmp(e, "resample") == 0 || _stricmp(e, "texture") == 0) { s.kind = kTpResample; }
    }
    if (const char* e = std::getenv("MGPU_TRANSPORT_MODE")) {
        if (_stricmp(e, "raw") == 0 || _stricmp(e, "texture") == 0) { s.kind = kTpRawTexture; }
        else if (_stricmp(e, "resample") == 0) { s.kind = kTpResample; }
        else if (_stricmp(e, "codec") == 0) { s.kind = kTpCodec; }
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
