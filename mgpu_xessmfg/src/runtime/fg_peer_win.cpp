// ============================================================================
//  mgpu_xessmfg / src / runtime / fg_peer_win.cpp
//  ★ 2026-12-25（docs/rewrite/84 §2.2/§2.3）：FG Event Bus v2 端点（Peer）实现。
// ============================================================================
#ifdef _WIN32
#ifndef NOMINMAX
#define NOMINMAX
#endif
#include <windows.h>
#include <cstring>
#include <string>
#include "mgpu/runtime/fg_peer.h"

namespace mgpu::fg {

namespace {
std::wstring make_ring(const wchar_t* base, const wchar_t* suffix) {
    std::wstring s(base ? base : L"");
    s += suffix;
    return s;
}
}  // namespace

bool Peer::type_needs_ack(uint32_t type) {
    switch (type) {
        case bus::kEvHello: case bus::kEvHelloAck: case bus::kEvFullState:
        case bus::kEvResync:
        case bus::kEvGeometry: case bus::kEvUserEnabled:
        case bus::kEvSessionRequest: case bus::kEvSessionAccept: case bus::kEvSessionReject:
        case bus::kEvPlanUpdate: case bus::kEvPlanApplied:
        case bus::kEvProducerReady: case bus::kEvWorkerReady: case bus::kEvSessionActive:
        case bus::kEvStreamPause: case bus::kEvStreamResume:
        case bus::kEvSessionEnd: case bus::kEvSessionEndAck:
        case bus::kEvResetSession: case bus::kEvResetLayout: case bus::kEvResetXefg:
        case bus::kEvResetColour: case bus::kEvFlushHistory:
        case bus::kEvWorkerStop: case bus::kEvWorkerExited: case bus::kEvFault:
        case bus::kEvSessionAssign: case bus::kEvPresentReady:
            return true;
        default:
            return false;   // ☆：GameFgOn/Off/GameGone/Bye/Ping/Pong/Ack/WorkerFault/OutputChanged/OverflowDrop/Stat
    }
}

Peer::~Peer() { close(); }

bool Peer::start(const wchar_t* base_name, const Config& cfg, bool creator) {
    close();
    if (base_name == nullptr || cfg.role == bus::kRoleNone) { return false; }
    cfg_ = cfg;
    pid_ = cfg.pid ? cfg.pid : static_cast<uint32_t>(GetCurrentProcessId());
    instance_ = cfg.instance ? cfg.instance : (((pid_ & 0xFFFFu) << 8) ^ (bus::tick_ms() & 0xFFu) ^ 0xA5u);
    const std::wstring o_ring = make_ring(base_name, L"_o");
    const std::wstring o_ev   = make_ring(base_name, L"_oev");
    const std::wstring p_ring = make_ring(base_name, L"_p");
    const std::wstring p_ev   = make_ring(base_name, L"_pev");
    if (creator) {
        // 创建者：本端 out = `_o`（我写、对方读），本端 in = `_p`（对方写、我读）
        tx_ = bus::Ring::create(o_ring.c_str(), o_ev.c_str(), pid_, instance_,
                                cfg.ctl_cap, cfg.info_cap);
        rx_ = bus::Ring::create(p_ring.c_str(), p_ev.c_str(), 0u, 0u, cfg.ctl_cap, cfg.info_cap);
    } else {
        // 加入者：本端写的是对方的 out（`_p`），本端读的是对方的 in（`_o`）
        tx_ = bus::Ring::open(p_ring.c_str(), p_ev.c_str());
        rx_ = bus::Ring::open(o_ring.c_str(), o_ev.c_str());
    }
    if (!running()) { close(); return false; }
    tx_.set_peer(pid_, instance_);
    rx_.set_reader(pid_, instance_);
    tx_.set_hb(bus::tick_ms());
    last_hb_ms_ = last_ping_ms_ = bus::tick_ms();
    seq_ = 0u; rx_expected_ = 0u; rx_last_seq_ = 0u; rx_last_ms_ = 0u; rtt_us_ = 0u;
    err_timeouts_ = 0u;
    st_ = Stats{};
    for (auto& p : pend_) { p = Pending{}; }
    return true;
}

void Peer::close() {
    tx_.close();
    rx_.close();
    for (auto& p : pend_) { p.used = false; }
}

void Peer::on(uint32_t type, Handler h, void* user) {
    if (type < bus::kEvCount) { h_[type] = h; hu_[type] = user; }
}

void Peer::on_any(Handler h, void* user) { any_ = h; anyu_ = user; }

uint32_t Peer::send(uint32_t type, const void* payload, uint32_t len,
                    uint32_t sid, uint16_t flags, uint32_t corr) {
    if (!running()) { return 0u; }
    const bool info = (flags & bus::kEvFlagInfo) != 0u;
    bus::EvHdr h{};
    h.type = type;
    h.ver = 1u;
    h.flags = flags;
    h.src = cfg_.role;
    h.seq = alloc_seq();
    h.corr = corr;
    h.sid = sid;
    h.t_us = bus::qpc_us();
    if (!tx_.write(info, h, payload, len)) {
        if (info) { ++st_.tx_fail_info; } else { ++st_.tx_fail_ctrl; }
        return 0u;
    }
    if (info) { ++st_.tx_info; } else { ++st_.tx_ctrl; }
    if (!info && (flags & bus::kEvFlagNeedAck) != 0u) {
        Pending* slot = nullptr;
        for (auto& p : pend_) { if (!p.used) { slot = &p; break; } }
        if (slot == nullptr) {   // 窗口满：覆盖最旧（单独计数，不算 ack 超时）
            uint32_t best = 0xFFFFFFFFu;
            for (auto& p : pend_) {
                if (p.used && p.sent_ms < best) { best = p.sent_ms; slot = &p; }
            }
            ++st_.tx_window_ovf;
        }
        if (slot != nullptr) {
            slot->used = true;
            slot->seq = h.seq;
            slot->type = type;
            slot->sid = sid;
            slot->corr = corr;
            slot->flags = flags;
            slot->retries = 0u;
            slot->len = (len <= bus::kEvCtlMaxPayload) ? len : bus::kEvCtlMaxPayload;
            slot->sent_ms = bus::tick_ms();
            if (slot->len > 0u && payload != nullptr) {
                std::memcpy(slot->payload, payload, slot->len);
            }
        }
    }
    return h.seq;
}

uint32_t Peer::send_auto(uint32_t type, const void* payload, uint32_t len,
                         uint32_t sid, uint32_t corr) {
    const uint16_t flags = type_needs_ack(type) ? bus::kEvFlagNeedAck : 0u;
    return send(type, payload, len, sid, flags, corr);
}

void Peer::resolve_ack(uint32_t seq) {
    for (auto& p : pend_) {
        if (p.used && p.seq == seq) { p.used = false; return; }
    }
}

bool Peer::ack_pending(uint32_t seq) const {
    for (const auto& p : pend_) {
        if (p.used && p.seq == seq) { return true; }
    }
    return false;
}

uint32_t Peer::unacked_count() const {
    uint32_t n = 0u;
    for (const auto& p : pend_) { if (p.used) { ++n; } }
    return n;
}

Peer::Stats Peer::stats() const { return st_; }

void Peer::rec_tramp(void* self, const bus::EvHdr& h, const void* p, uint32_t len) {
    static_cast<Peer*>(self)->on_record(h, p, len);
}

void Peer::dispatch(uint32_t type, const bus::EvHdr& h, const void* p, uint32_t len) {
    if (type < bus::kEvCount && h_[type] != nullptr) { h_[type](hu_[type], h, p, len); }
    if (any_ != nullptr) { any_(anyu_, h, p, len); }
}

void Peer::on_record(const bus::EvHdr& h, const void* p, uint32_t len) {
    rx_last_ms_ = static_cast<uint64_t>(GetTickCount64());
    rx_last_seq_ = h.seq;

    if (h.type == bus::kEvAck && p != nullptr && len >= sizeof(bus::EvAck)) {
        const auto* a = static_cast<const bus::EvAck*>(p);
        resolve_ack(a->ack_corr);
        ++st_.rx_ack;
    }
    if (h.type == bus::kEvPong && p != nullptr && len >= sizeof(bus::EvPong)) {
        const auto* po = static_cast<const bus::EvPong*>(p);
        const uint64_t nowu = bus::qpc_us();
        rtt_us_ = (nowu >= po->t_us) ? static_cast<uint32_t>(nowu - po->t_us) : 0u;
    }

    // seq 连续性
    bool duplicate = false;
    if (rx_expected_ == 0u) {
        rx_expected_ = h.seq + 1u;
    } else if (h.seq == rx_expected_) {
        ++rx_expected_;
    } else if (h.seq > rx_expected_) {
        ++st_.rx_gap;
        if (cfg_.auto_resync && h.src != cfg_.role) {
            bus::EvResync rs{};
            rs.from_seq = rx_expected_;
            (void)send_auto(bus::kEvResync, &rs, sizeof(rs));
        }
        rx_expected_ = h.seq + 1u;
    } else {
        ++st_.rx_dup;
        duplicate = true;   // 同 seq 重传：仍需 ack，但不再重复派发给 handler
    }

    // 自动应答
    if ((h.flags & bus::kEvFlagReply) == 0u && (h.flags & bus::kEvFlagNeedAck) != 0u && cfg_.auto_ack) {
        bus::EvAck a{};
        a.ack_type = h.type;
        a.ack_corr = h.seq;
        a.ok = 1u;
        (void)send(bus::kEvAck, &a, sizeof(a), h.sid, bus::kEvFlagReply, h.seq);
    }
    if (h.type == bus::kEvPing && cfg_.auto_pong) {
        bus::EvPong po{};
        po.t_us = (p != nullptr && len >= sizeof(bus::EvPing))
                      ? static_cast<const bus::EvPing*>(p)->t_us : 0ull;
        (void)send(bus::kEvPong, &po, sizeof(po), 0u, 0u, h.seq);
    }

    if (!duplicate) { dispatch(h.type, h, p, len); }
}

uint32_t Peer::pump(uint32_t timeout_ms) {
    if (!running()) { return 0u; }
    if (timeout_ms > 0u) { (void)rx_.wait_readable(timeout_ms); }
    const uint32_t n1 = rx_.drain(false, &Peer::rec_tramp, this);
    const uint32_t n2 = rx_.drain(true, &Peer::rec_tramp, this);
    st_.rx_ctrl += n1;
    st_.rx_info += n2;
    timers();
    return n1 + n2;
}

void Peer::timers() {
    if (!running()) { return; }
    const uint32_t now = bus::tick_ms();
    if (now - last_hb_ms_ >= 50u) {
        last_hb_ms_ = now;
        tx_.set_hb(now);
    }
    if (cfg_.ping_ms != 0u && now - last_ping_ms_ >= cfg_.ping_ms) {
        last_ping_ms_ = now;
        bus::EvPing pi{};
        pi.t_us = bus::qpc_us();
        (void)send(bus::kEvPing, &pi, sizeof(pi), 0u, 0u, 0u);
    }
    for (auto& pe : pend_) {
        if (!pe.used) { continue; }
        if (now - pe.sent_ms < cfg_.ack_timeout_ms) { continue; }
        if (pe.retries >= cfg_.max_retry) {
            pe.used = false;
            ++err_timeouts_;
            continue;
        }
        ++pe.retries;
        pe.sent_ms = now;
        bus::EvHdr h{};
        h.type = pe.type;
        h.ver = 1u;
        h.flags = pe.flags;
        h.src = cfg_.role;
        h.seq = pe.seq;     // 同一 seq 重传（接收方按 seq 去重）
        h.corr = pe.corr;
        h.sid = pe.sid;
        h.t_us = bus::qpc_us();
        if (tx_.write(false, h, pe.payload, pe.len)) { ++st_.tx_retransmit; }
    }
}

uint32_t Peer::peer_liveness() const {
    const bus::FgRingHdr* h = rx_.hdr();
    if (h == nullptr) { return 0u; }
    const uint32_t ppid = h->peer_pid;
    if (ppid == 0u) { return 0u; }
    if (!bus::process_alive(ppid)) { return 3u; }
    const uint32_t hb = h->hb_tick_us;
    if (hb != 0u && bus::tick_ms() - hb > cfg_.stall_ms) { return 2u; }
    return 1u;
}

}  // namespace mgpu::fg
#endif  // _WIN32

