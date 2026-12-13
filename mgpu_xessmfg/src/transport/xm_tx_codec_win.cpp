// ============================================================================
//  src/transport/xm_tx_codec_win.cpp
//
//  传输形态 A：**无损码流**（MV/Depth 走 buffer 槽）。
//    · mv/dp lane = kLaneLegacyCodec -> 旧 LosslessCodecGpu
//    · mv/dp lane = kLaneFrCodec     -> fr_codec（CSO）
//  这里只放"这条 lane 归谁、用哪种编码器"的策略；编码本体仍在生产者主文件里
//  按这两个值选择（fr 路径 / encode_to_slot_staged 路径）。
// ============================================================================
#include "xm_tx_internal.h"

namespace mgpu::fg::xm::tx {

bool codec_mv_enabled() { return g_kind == kTpCodec && g_mv_lane != kLaneRawTexture; }
bool codec_dp_enabled() { return g_kind == kTpCodec && g_dp_lane != kLaneRawTexture; }
bool codec_mv_is_fr()   { return g_mv_lane == kLaneFrCodec; }
bool codec_dp_is_fr()   { return g_dp_lane == kLaneFrCodec; }

}  // namespace mgpu::fg::xm::tx
