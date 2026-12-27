// ============================================================================
//  mgpu_xessmfg / include / mgpu / runtime / fg_peer.h
//  ★ 2026-12-25（docs/rewrite/84 §2.2/§2.3）：FG Event Bus v2 端点（Peer）。
//
//  一条链路（P↔S 或 S↔W）= 两条单向 ring（本端 out 写 / in 读）+ 两个命名事件。
//  Peer 负责：seq 分配、seq 缺口检测（→ EvResync）、ack 跟踪与重传、Ping/Pong、
//  心跳（hb_tick_us）、自动应答（auto_ack / auto_pong）与按类型分发。
//  约定：**每个 Peer 只在一个线程里使用**（send / pump / tick 同线程）。
// ============================================================================
#pragma once
#include <cstdint>
#include "mgpu/transport/fg_bus.h"
#include "mgpu/transport/fg_ring.h"

namespace mgpu::fg {

class Peer {
public:
    using Handler = void (*)(void* user, const bus::EvHdr& hdr, const void* payload, uint32_t len);

    struct Config {
        uint32_t role = bus::kRoleNone;        // kRoleP / kRoleS / kRoleW
        uint32_t pid = 0u;                     // 0 = 取当前进程
        uint32_t instance = 0u;                // 0 = (pid<<8) ^ tick
        uint32_t ack_timeout_ms = 300u;        // 未确认重传间隔
        uint32_t max_retry = 3u;               // 重传次数上限
        uint32_t ping_ms = 250u;               // 发送 Ping 周期（0 = 不发）
        uint32_t stall_ms = 1000u;             // 对端 hb_tick 停滞阈值（stall）
        uint32_t ctl_cap = bus::kCtlCap;       // 仅创建者用
        uint32_t info_cap = bus::kInfoCap;     // 仅创建者用
        bool auto_ack = true;
        bool auto_pong = true;
        bool auto_resync = true;
    };

    struct Stats {
        uint64_t tx_ctrl = 0, tx_info = 0, tx_retransmit = 0, tx_fail_ctrl = 0, tx_fail_info = 0;
        uint64_t tx_window_ovf = 0;   // 未确认窗口（64）被覆盖的次数（正常应为 0）
        uint64_t rx_ctrl = 0, rx_info = 0, rx_ack = 0, rx_dup = 0, rx_gap = 0, rx_unknown = 0;
        uint64_t ack_timeout = 0;
    };

    Peer() = default;
    ~Peer();
    Peer(const Peer&) = delete;
    Peer& operator=(const Peer&) = delete;

    // base_name 例：L"Local\\mgpu_fg_ring_v2_<inst>_ps"；本端 out 环 = base+"_o"，peer 环 = base+"_p"
    // creator=true 时创建两条 ring + 两个事件（本端先建，另一端 open）。
    bool start(const wchar_t* base_name, const Config& cfg, bool creator);
    void close();
    bool running() const { return tx_.valid() && rx_.valid(); }

    void on(uint32_t type, Handler h, void* user);
    void on_any(Handler h, void* user);

    // 发送；返回分配的 seq（0 = 失败：ctrl 满或 payload 超限）
    uint32_t send(uint32_t type, const void* payload, uint32_t len, uint32_t sid = 0u,
                  uint16_t flags = 0u, uint32_t corr = 0u);
    // 按 84 §3 的 ★ 表自动加 NeedAck
    uint32_t send_auto(uint32_t type, const void* payload, uint32_t len,
                       uint32_t sid = 0u, uint32_t corr = 0u);

    uint32_t pump(uint32_t timeout_ms);   // 等 + drain 两条 lane + 定时器
    void tick() { (void)pump(0u); }

    bool ack_pending(uint32_t seq) const;
    uint32_t unacked_count() const;
    uint32_t last_rx_seq() const { return rx_last_seq_; }
    uint32_t ack_timeouts() const { return err_timeouts_; }

    // 存活：0=未知 1=OK 2=stalled（进程在但不推进）3=dead
    uint32_t peer_liveness() const;
    uint64_t last_rx_ms() const { return rx_last_ms_; }
    uint32_t last_rtt_us() const { return rtt_us_; }

    Stats stats() const;
    bus::FgRingHdr* rx_hdr() const { return rx_.hdr(); }
    bus::FgRingHdr* tx_hdr() const { return tx_.hdr(); }
    const Config& config() const { return cfg_; }

    static bool type_needs_ack(uint32_t type);

private:
    struct Pending {
        bool used = false;
        uint32_t seq = 0u;
        uint32_t type = 0u;
        uint32_t sid = 0u;
        uint32_t corr = 0u;
        uint16_t flags = 0u;
        uint16_t retries = 0u;
        uint32_t len = 0u;
        uint32_t sent_ms = 0u;
        uint8_t  payload[bus::kEvCtlMaxPayload]{};
    };

    static void rec_tramp(void* self, const bus::EvHdr& h, const void* p, uint32_t len);
    void on_record(const bus::EvHdr& h, const void* p, uint32_t len);
    void dispatch(uint32_t type, const bus::EvHdr& h, const void* p, uint32_t len);
    void resolve_ack(uint32_t seq);
    void timers();
    uint32_t alloc_seq() { uint32_t s = ++seq_; if (s == 0u) { s = ++seq_; } return s; }

    bus::Ring tx_, rx_;
    Config cfg_{};
    uint32_t pid_ = 0u, instance_ = 0u;
    uint32_t seq_ = 0u;
    uint32_t rx_expected_ = 0u;
    uint32_t rx_last_seq_ = 0u;
    uint64_t rx_last_ms_ = 0u;
    uint32_t rtt_us_ = 0u;
    uint32_t last_ping_ms_ = 0u;
    uint32_t last_hb_ms_ = 0u;
    uint32_t err_timeouts_ = 0u;
    Pending pend_[bus::kReplayMax]{};
    Handler h_[bus::kEvCount]{};
    void*   hu_[bus::kEvCount]{};
    Handler any_ = nullptr;
    void*   anyu_ = nullptr;
    Stats st_{};
};

}  // namespace mgpu::fg
