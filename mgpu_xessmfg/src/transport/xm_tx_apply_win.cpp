// ============================================================================
//  src/transport/xm_tx_apply_win.cpp
//
//  传输协议协商（生产者侧）：
//    消费者在握手时把 TransportSpec 写进 DfSync（tp_req/tp_kind/tp_*_lane/...），
//    这里负责校验、应用（lane/pct/slots）、触发一次布局重建，并回写 tp_ack/tp_state。
//
//  应用点刻意保持很窄：只改"模式与参数"，具体布局/编解码/拷贝仍由
//  xm_producer_win.cpp 与各 lane 实现按这些值执行。
// ============================================================================
#include "xm_tx_internal.h"

#ifndef NOMINMAX
#define NOMINMAX
#endif
#include <windows.h>
#include <cstdio>
#include <cstdlib>
#include <cstring>

#include "mgpu_shared.h"   // mgpu::DfSync

namespace mgpu::fg::xm::tx {

uint32_t g_kind    = kTpCodec;
uint32_t g_mv_lane = kLaneLegacyCodec;
uint32_t g_dp_lane = kLaneFrCodec;
uint32_t g_ui_lane = kLaneLegacyCodec;
uint32_t g_mv_pct  = 0;
uint32_t g_slots   = 0;
uint64_t g_applied_req = 0;

static void apply(const TransportSpec& s, const char* why) {
    g_kind    = s.kind;
    g_mv_lane = s.mv_lane;
    g_dp_lane = s.dp_lane;
    g_ui_lane = s.ui_lane;
    g_mv_pct  = s.mv_pct;
    g_slots   = s.slots;
    std::printf("[tx] applied %s: kind=%u mv=%u dp=%u ui=%u pct=%u slots=%u\n",
                why, g_kind, g_mv_lane, g_dp_lane, g_ui_lane, g_mv_pct, g_slots);
    std::fflush(stdout);
}

void init_from_env() {
    const TransportSpec s = tp_from_env();
    apply(s, "env");
}

void poll(mgpu::DfSync* sync) {
    if (sync == nullptr) { return; }
    const uint64_t req = sync->tp_req;
    if (req == 0ull || req == g_applied_req) { return; }

    TransportSpec s{};
    s.kind    = sync->tp_kind;
    s.mv_lane = sync->tp_mv_lane;
    s.dp_lane = sync->tp_dp_lane;
    s.ui_lane = sync->tp_ui_lane;
    s.mv_pct  = sync->tp_mv_pct;
    s.slots   = sync->tp_slots;
    s.flags   = sync->tp_flags;
    s.crc     = sync->tp_crc;
    if (!tp_validate(s)) {
        g_applied_req = req;
        sync->tp_state = kTpStateRejected;
        sync->tp_ack = req;
        std::printf("[tx] REJECTED consumer spec (req=%llu crc=0x%08X)\n",
                    static_cast<unsigned long long>(req), sync->tp_crc);
        std::fflush(stdout);
        return;
    }

    // ★★ 2026-12-14：**请求与当前状态一致时不要重建布局**。
    //   消费者每次连接都会发一次 spec；如果它正好等于生产者 env 默认（最常见），
    //   盲目 on_relayout_request 会白白重建映射/槽（中间态会让消费者读到旧堆 → MV 全 0）。
    //   pct/slots 的 0 = "不关心/用生产者默认"，比较时按通配处理。
    const bool same = (s.kind == g_kind) && (s.mv_lane == g_mv_lane) &&
                      (s.dp_lane == g_dp_lane) && (s.ui_lane == g_ui_lane) &&
                      (s.mv_pct == 0u || s.mv_pct == g_mv_pct) &&
                      (s.slots == 0u || s.slots == g_slots);
    if (same) {
        g_applied_req = req;
        sync->tp_ack  = req;
        sync->tp_state = kTpStateApplied;
        MemoryBarrier();
        std::printf("[tx] consumer spec == current (kind=%u mv=%u dp=%u) -> no relayout\n",
                    g_kind, g_mv_lane, g_dp_lane);
        std::fflush(stdout);
        return;
    }

    apply(s, "consumer");

    g_applied_req = req;
    sync->tp_ack  = req;
    sync->tp_state = kTpStateApplied;
    sync->tp_layout_gen = sync->tp_layout_gen + 1u;
    MemoryBarrier();

    // 模式/参数变了 => 现有槽布局作废，下一帧按新协议重建（消费者会按 anchor 重开）。
    on_relayout_request();
}

}  // namespace mgpu::fg::xm::tx
