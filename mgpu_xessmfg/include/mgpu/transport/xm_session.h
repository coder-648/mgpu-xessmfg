// ============================================================================
//  mgpu_xessmfg / transport / xm_session.h
//
//  自有协议 v1 的**会话 / ACK 水位 / 槽回收**纯逻辑（可移植、可离线单测）。
//  对应 12.2.4 与 06 的 P1-7：
//   · consumer 启动写 `consumer_session`；变化即视为新会话，旧 ACK 一律作废
//     （否则旧 consumer 的 consumed[] 可能领先几千帧，producer 会“永远跳过发布”）；
//   · `consumed[slot]` 只是**该槽这次 publication 的 token**（= published），
//     不是全局水位，也**不参与限帧/速率**（I2/I7）；
//   · 槽复用：从未发布 / 已 ACK / 已绕环一整圈（安全最旧槽）三种情况可复用。
// ============================================================================
#pragma once
#include <cstdint>

#include "mgpu/transport/xm_protocol.h"

namespace mgpu::fg::xm {

// consumer 启动写的会话 token：高 32 位 pid、低 32 位启动毫秒。
// 只要求“与上一会话不同”，不做安全用途。
inline uint64_t make_consumer_session(uint32_t pid, uint64_t tick_ms) {
    return (static_cast<uint64_t>(pid) << 32) | (tick_ms & 0xFFFFFFFFull);
}

inline bool session_changed(const XmControl& c, uint64_t seen) {
    return c.consumer_session != seen;
}

// 新会话：清 ACK/帧记录/发布计数（12.2.4 的“会话重置”）。
inline void reset_for_session(XmControl& c, uint64_t session) {
    c.consumer_session = session;
    for (uint32_t i = 0; i < kMaxSlots; ++i) {
        c.consumed[i] = 0;
        c.frames[i] = XmFrameShared{};
    }
    c.frames_published = 0;
    c.overrun = 0;
    c.no_slot = 0;
}

// 槽可复用判据：
//  1) 从未发布（published == 0）；
//  2) consumer 已 ACK 到这次发布（consumed >= published）；
//  3) 环已绕满一圈：slot_seq + slots <= next_seq —— 安全最旧槽，防止无 ACK 时卡死。
inline bool slot_reusable(uint64_t slot_seq, uint64_t next_seq, uint64_t published,
                          uint64_t consumed, uint32_t slots) {
    if (slots == 0u) { return false; }
    if (published == 0ull) { return true; }
    if (consumed >= published) { return true; }
    return (slot_seq + static_cast<uint64_t>(slots)) <= next_seq;
}

// 选槽：优先 seq % slots（保持单调的槽轮转），否则向后找第一个可复用槽。
// 全部不可用则返回 false —— 调用方跳过本次发布并累加 no_slot（不覆盖在飞数据）。
inline bool pick_slot(const XmControl& c, uint64_t seq, uint32_t& out_slot) {
    const uint32_t n = (c.slots != 0u) ? c.slots : kMaxSlots;
    const uint32_t want = slot_for_seq(seq, n);
    for (uint32_t i = 0; i < n; ++i) {
        const uint32_t s = (want + i) % n;
        const XmFrameShared& f = c.frames[s];
        if (slot_reusable(f.frame_key, seq, f.published, c.consumed[s], n)) {
            out_slot = s;
            return true;
        }
    }
    return false;
}

// ACK：只标记“我读到的这个 publication”，不是水位（12.2.4 / I2）。
inline void ack_publication(XmControl& c, uint32_t slot) {
    if (slot < kMaxSlots && c.frames[slot].published != 0ull) {
        c.consumed[slot] = c.frames[slot].published;
    }
}

}  // namespace mgpu::fg::xm
