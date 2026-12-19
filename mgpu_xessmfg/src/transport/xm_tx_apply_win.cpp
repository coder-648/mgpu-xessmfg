// ============================================================================
//  src/transport/xm_tx_apply_win.cpp
//
//  传输计划协商（生产者侧）：
//    消费者在握手时把整个 TransportPlan（MV/Depth/UI 各自的协议+参数）写进 DfSync；
//    这里负责校验、应用、触发布局重建，并回写 tp_plan_ack/tp_plan_state。
//
//  原则：**生产者不做任何传输初始化/默认选择**。g_ready=false 时（没有消费者计划）
//  生产者不创建任何槽/编解码资源，也不发布数据；消费者结束后 teardown() 释放。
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
static uint64_t g_last_apply_ms = 0ull;

TransportPlan g_plan{};
bool         g_ready = false;
uint64_t     g_plan_req = 0;

void init_no_transport() {
    g_plan = TransportPlan{};
    g_ready = false;
    g_plan_req = 0;
    std::printf("[tx] producer transport: idle (waiting for consumer plan)\n");
    std::fflush(stdout);
}

void poll(mgpu::DfSync* sync) {
    if (sync == nullptr) { return; }
    const uint64_t req = sync->tp_plan_req;
    if (req == 0ull || req == g_plan_req) { return; }

    TransportPlan p{};
    p.magic   = kPlanMagic;
    p.version = sync->tp_plan_version;
    p.count   = sync->tp_plan_count;
    for (uint32_t i = 0; i < kStreamCount; ++i) {
        p.s[i].protocol = sync->tp_s_proto[i];
        p.s[i].impl     = sync->tp_s_impl[i];
        p.s[i].width    = sync->tp_s_w[i];
        p.s[i].height   = sync->tp_s_h[i];
        p.s[i].pct      = sync->tp_s_pct[i];
        p.s[i].slots    = sync->tp_s_slots[i];
        p.s[i].flags    = sync->tp_s_flags[i];
    }
    p.pair.version     = sync->tp_pair_version;
    p.pair.protocol    = sync->tp_pair_proto;
    p.pair.flags       = sync->tp_pair_flags;
    p.pair.miss_policy = sync->tp_pair_miss;
    p.crc = sync->tp_plan_crc;

    bool ok = plan_validate(p);
    const char* why = "crc";
    if (ok) { ok = plan_check(p, &why); }
    if (!ok) {
        char pb[320]; plan_format(p, pb, sizeof(pb));
        g_plan_req = req;
        sync->tp_plan_ack = req;
        sync->tp_plan_state = kTpStateRejected;
        std::printf("[tx] REJECTED consumer plan: %s (req=0x%llX crc=0x%08X) plan=%s\n",
                    why, static_cast<unsigned long long>(req), sync->tp_plan_crc, pb);
        std::fflush(stdout);
        return;
    }

    // 与当前计划完全一致 => 只回 ack，不重建（避免无谓的映射/槽重建中间态）。
    bool same = g_ready;
    if (same) {
        for (uint32_t i = 0; i < kStreamCount; ++i) {
            const StreamSpec& a = g_plan.s[i];
            const StreamSpec& b = p.s[i];
            if (a.protocol != b.protocol || a.impl != b.impl || a.width != b.width ||
                a.height != b.height || a.pct != b.pct ||
                (b.slots != 0u && a.slots != b.slots) ||
                (b.flags != 0u && a.flags != b.flags)) { same = false; break; }
        }
        if (same && !mgpu_pair_proto::spec_equal(g_plan.pair, p.pair)) { same = false; }
    }
    if (same) {
        g_last_apply_ms = static_cast<uint64_t>(GetTickCount64());
        g_plan_req = req;
        sync->tp_plan_ack = req;
        sync->tp_plan_state = kTpStateApplied;
        MemoryBarrier();
        char pb[320]; plan_format(g_plan, pb, sizeof(pb));
        char qb[96]; mgpu_pair_proto::format_spec(g_plan.pair, qb, sizeof(qb));
        std::printf("[tx] consumer plan == current -> no relayout plan=%s %s\n", pb, qb);
        std::fflush(stdout);
        return;
    }

    g_plan = p;
    g_ready = true;
    g_last_apply_ms = static_cast<uint64_t>(GetTickCount64());
    g_plan_req = req;
    sync->tp_plan_ack = req;
    sync->tp_plan_state = kTpStateApplied;
    sync->tp_plan_gen = sync->tp_plan_gen + 1u;
    MemoryBarrier();

    {
        char pb[320]; plan_format(g_plan, pb, sizeof(pb));
        char qb[96]; mgpu_pair_proto::format_spec(g_plan.pair, qb, sizeof(qb));
        std::printf("[tx] applied plan: pair=%s mv(proto=%u impl=%u %ux%u pct=%u slots=%u) "
                    "dp(proto=%u impl=%u) ui(proto=%u impl=%u) PLAN=%s\n",
                    qb,
                    g_plan.s[kStreamMv].protocol, g_plan.s[kStreamMv].impl,
                    g_plan.s[kStreamMv].width, g_plan.s[kStreamMv].height,
                    g_plan.s[kStreamMv].pct, g_plan.s[kStreamMv].slots,
                    g_plan.s[kStreamDepth].protocol, g_plan.s[kStreamDepth].impl,
                    g_plan.s[kStreamUi].protocol, g_plan.s[kStreamUi].impl, pb);
    }
    std::fflush(stdout);

    on_relayout_request();
}

uint64_t last_apply_ms() { return g_last_apply_ms; }

void teardown() {
    if (!g_ready) { return; }
    g_ready = false;
    g_plan = TransportPlan{};
    // ★ 不要清零 g_plan_req：保留"已见"的消费者 token。否则消费者不在时，
    //   DfSync 里仍是旧 req，下一帧 poll 会重新应用 → 与 teardown 反复抖动。
    //   新消费者进程的 req 带自己的 pid，必然不同 → 会正常重新应用。
    on_teardown_request();
    std::printf("[tx] producer transport torn down (consumer gone)\n");
    std::fflush(stdout);
}

}  // namespace mgpu::fg::xm::tx
