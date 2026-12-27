// ============================================================================
//  mgpu_xessmfg / include / mgpu / transport / fg_ring.h
//  ★ 2026-12-25（docs/rewrite/84 §2.4）：FG Event Bus v2 的单向 ring（1 写 1 读）。
//
//  · 映射布局：FgRingHdr + ctrl[ctl_cap] + info[info_cap]（容量均为 2 的幂）。
//  · 记录可跨环尾（wrap-aware memcpy）；head/ack 是单调 32-bit 字节偏移，掩码取模。
//  · 写者：先写记录体，再 release 存 head；读者：acquire 读 head → 逐条 → 存 ack。
//  · ctrl 满：write() 返回 false 并计 overflow_ctrl（由上层重试/告警，绝不静默丢）；
//    info 满：丢弃该条并计 overflow_info（可丢 lane）。
// ============================================================================
#pragma once
#include <cstdint>
#include "mgpu/transport/fg_bus.h"

namespace mgpu::fg::bus {

using EvHandler = void (*)(void* user, const EvHdr& hdr, const void* payload, uint32_t len);

struct RingStats {
    uint32_t overflow_ctrl = 0u;
    uint32_t overflow_info = 0u;
    uint32_t drops = 0u;
    uint32_t ovf_ctrl = 0u;      // ring 计数快照（读 header）
    uint32_t ovf_info = 0u;
};

class Ring {
public:
    Ring() = default;
    ~Ring();
    Ring(const Ring&) = delete;
    Ring& operator=(const Ring&) = delete;
    Ring(Ring&& o) noexcept { *this = static_cast<Ring&&>(o); }
    Ring& operator=(Ring&& o) noexcept;

    // 创建者：建映射 + 命名事件（已存在则失败）；ctl_cap/info_cap 必须 2 的幂
    static Ring create(const wchar_t* ring_name, const wchar_t* ev_name,
                       uint32_t peer_pid, uint32_t peer_instance,
                       uint32_t ctl_cap, uint32_t info_cap);
    // 加入者：打开既有映射 + 事件
    static Ring open(const wchar_t* ring_name, const wchar_t* ev_name);

    bool valid() const { return hdr_ != nullptr; }
    FgRingHdr* hdr() const { return hdr_; }

    // ---- 写者 ----
    bool write(bool info_lane, const EvHdr& hdr, const void* payload, uint32_t len);
    void set_peer(uint32_t pid, uint32_t instance);
    void set_hb(uint32_t t_ms);
    void signal_reader() const;

    // ---- 读者 ----
    uint32_t drain(bool info_lane, EvHandler cb, void* user);
    bool wait_readable(uint32_t timeout_ms, void* stop_event_handle = nullptr) const;
    void set_reader(uint32_t pid, uint32_t instance);

    RingStats stats() const;
    void close();

private:
    void*  map_ = nullptr;
    void*  view_ = nullptr;
    FgRingHdr* hdr_ = nullptr;
    uint8_t* ctl_ = nullptr;
    uint8_t* info_ = nullptr;
    void*  ev_ = nullptr;        // HANDLE
    uint32_t ctl_mask_ = 0u;
    uint32_t info_mask_ = 0u;
};

// 记录拷贝（wrap-aware）
void ring_copy_in(uint8_t* base, uint32_t mask, uint32_t off, const void* src, uint32_t len);
void ring_copy_out(const uint8_t* base, uint32_t mask, uint32_t off, void* dst, uint32_t len);

}  // namespace mgpu::fg::bus
