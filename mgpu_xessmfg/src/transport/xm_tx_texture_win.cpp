// ============================================================================
//  src/transport/xm_tx_texture_win.cpp
//
//  传输形态 B：**raw 纹理槽**（MV/Depth 直接纹理，不做编解码）。
//    生产者把（可能的）重采样结果 texcopy 进共享纹理槽；消费者 texcopy 到本地。
//  共享槽的状态契约：生产者写后 COPY_DEST，消费者读后还原 COPY_DEST。
// ============================================================================
#include "xm_tx_internal.h"

namespace mgpu::fg::xm::tx {

bool texture_mv_raw() { return (g_kind != kTpCodec) || (g_mv_lane == kLaneRawTexture); }
bool texture_dp_raw() { return (g_kind != kTpCodec) || (g_dp_lane == kLaneRawTexture); }

}  // namespace mgpu::fg::xm::tx
