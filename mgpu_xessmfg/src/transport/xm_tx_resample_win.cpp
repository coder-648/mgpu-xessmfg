// ============================================================================
//  src/transport/xm_tx_resample_win.cpp
//
//  传输形态 C：**升降采样纹理槽**（显式降级路径，`MGPU_TRANSPORT=resample`）。
//    与 raw 的区别：MV/Depth 在生产者侧先做任意尺寸重采样再进纹理槽，
//    控制块 `degraded=1`。本文件只负责"是否处于该形态"的策略判定。
// ============================================================================
#include "xm_tx_internal.h"

namespace mgpu::fg::xm::tx {

bool resample_kind() {
    return plan_ready() && (proto_is_resample(kStreamMv) || proto_is_resample(kStreamDepth));
}

}  // namespace mgpu::fg::xm::tx
