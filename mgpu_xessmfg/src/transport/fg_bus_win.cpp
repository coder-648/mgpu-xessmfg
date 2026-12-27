// ============================================================================
//  mgpu_xessmfg / src / transport / fg_bus_win.cpp
//  ★ 2026-12-25（docs/rewrite/84 §2.4）：FG Event Bus v2 ring 实现（Win32）。
// ============================================================================
#ifdef _WIN32
#ifndef NOMINMAX
#define NOMINMAX
#endif
#include <windows.h>
#include <cstring>
#include <cstdlib>
#include "mgpu/transport/fg_bus.h"
#include "mgpu/transport/fg_ring.h"

namespace mgpu::fg::bus {

namespace {

inline uint32_t ld_acq(const uint32_t* p) {
    return static_cast<uint32_t>(InterlockedCompareExchange(
        reinterpret_cast<volatile LONG*>(const_cast<uint32_t*>(p)), 0, 0));
}
inline void st_rel(uint32_t* p, uint32_t v) {
    (void)InterlockedExchange(reinterpret_cast<volatile LONG*>(p), static_cast<LONG>(v));
}
inline bool is_pow2(uint32_t v) { return v != 0u && (v & (v - 1u)) == 0u; }

}  // namespace

uint32_t tick_ms() {
    return static_cast<uint32_t>(GetTickCount64() & 0xFFFFFFFFull);
}

uint64_t qpc_us() {
    static const uint64_t f = [] {
        LARGE_INTEGER li{};
        QueryPerformanceFrequency(&li);
        return static_cast<uint64_t>(li.QuadPart ? li.QuadPart : 1);
    }();
    LARGE_INTEGER c{};
    QueryPerformanceCounter(&c);
    return static_cast<uint64_t>((static_cast<unsigned long long>(c.QuadPart) * 1000000ull) / f);
}

bool process_alive(uint32_t pid) {
    if (pid == 0u) { return false; }
    HANDLE h = OpenProcess(SYNCHRONIZE, FALSE, static_cast<DWORD>(pid));
    if (h == nullptr) {
        // 无权打开（受保护进程）→ 视为"未知/活着"，由心跳兜底
        return GetLastError() == ERROR_ACCESS_DENIED;
    }
    const DWORD w = WaitForSingleObject(h, 0);
    CloseHandle(h);
    return w == WAIT_TIMEOUT;
}

void ring_copy_in(uint8_t* base, uint32_t mask, uint32_t off, const void* src, uint32_t len) {
    uint32_t pos = off & mask;
    const uint32_t cap = mask + 1u;
    const uint8_t* s = static_cast<const uint8_t*>(src);
    const uint32_t first = (cap - pos < len) ? (cap - pos) : len;
    std::memcpy(base + pos, s, first);
    if (first < len) { std::memcpy(base, s + first, len - first); }
}

void ring_copy_out(const uint8_t* base, uint32_t mask, uint32_t off, void* dst, uint32_t len) {
    uint32_t pos = off & mask;
    const uint32_t cap = mask + 1u;
    uint8_t* d = static_cast<uint8_t*>(dst);
    const uint32_t first = (cap - pos < len) ? (cap - pos) : len;
    std::memcpy(d, base + pos, first);
    if (first < len) { std::memcpy(d + first, base, len - first); }
}

Ring::~Ring() { close(); }

Ring& Ring::operator=(Ring&& o) noexcept {
    if (this != &o) {
        close();
        map_ = o.map_; view_ = o.view_; hdr_ = o.hdr_; ctl_ = o.ctl_; info_ = o.info_;
        ev_ = o.ev_; ctl_mask_ = o.ctl_mask_; info_mask_ = o.info_mask_;
        o.map_ = nullptr; o.view_ = nullptr; o.hdr_ = nullptr; o.ctl_ = nullptr;
        o.info_ = nullptr; o.ev_ = nullptr;
    }
    return *this;
}

void Ring::close() {
    if (view_ != nullptr) { UnmapViewOfFile(view_); }
    if (map_ != nullptr) { CloseHandle(static_cast<HANDLE>(map_)); }
    if (ev_ != nullptr) { CloseHandle(static_cast<HANDLE>(ev_)); }
    map_ = view_ = nullptr; hdr_ = nullptr; ctl_ = info_ = nullptr; ev_ = nullptr;
    ctl_mask_ = info_mask_ = 0u;
}

Ring Ring::create(const wchar_t* ring_name, const wchar_t* ev_name,
                  uint32_t peer_pid, uint32_t peer_instance,
                  uint32_t ctl_cap, uint32_t info_cap) {
    Ring r;
    if (ring_name == nullptr || ev_name == nullptr) { return r; }
    if (!is_pow2(ctl_cap) || !is_pow2(info_cap)) { return r; }
    const uint64_t bytes = static_cast<uint64_t>(sizeof(FgRingHdr)) + ctl_cap + info_cap;
    HANDLE m = CreateFileMappingW(INVALID_HANDLE_VALUE, nullptr, PAGE_READWRITE, 0,
                                  static_cast<DWORD>(bytes), ring_name);
    if (m == nullptr) { return r; }
    if (GetLastError() == ERROR_ALREADY_EXISTS) { CloseHandle(m); return r; }   // 已经有人建了
    void* v = MapViewOfFile(m, FILE_MAP_ALL_ACCESS, 0, 0, static_cast<SIZE_T>(bytes));
    if (v == nullptr) { CloseHandle(m); return r; }
    HANDLE ev = CreateEventW(nullptr, FALSE, FALSE, ev_name);
    if (ev == nullptr) { UnmapViewOfFile(v); CloseHandle(m); return r; }
    std::memset(v, 0, static_cast<size_t>(bytes));
    FgRingHdr* h = static_cast<FgRingHdr*>(v);
    h->magic = kMagic; h->ver = kProtoVer; h->rec_max = kEvCtlMax;
    h->ctl_cap = ctl_cap; h->info_cap = info_cap;
    h->peer_pid = peer_pid; h->peer_instance = peer_instance;
    h->hb_tick_us = tick_ms();
    MemoryBarrier();
    r.map_ = m; r.view_ = v; r.hdr_ = h;
    r.ctl_ = static_cast<uint8_t*>(v) + sizeof(FgRingHdr);
    r.info_ = r.ctl_ + ctl_cap;
    r.ev_ = ev;
    r.ctl_mask_ = ctl_cap - 1u; r.info_mask_ = info_cap - 1u;
    return r;
}

Ring Ring::open(const wchar_t* ring_name, const wchar_t* ev_name) {
    Ring r;
    if (ring_name == nullptr || ev_name == nullptr) { return r; }
    HANDLE m = OpenFileMappingW(FILE_MAP_ALL_ACCESS, FALSE, ring_name);
    if (m == nullptr) { return r; }
    void* v = MapViewOfFile(m, FILE_MAP_ALL_ACCESS, 0, 0, 0);
    if (v == nullptr) { CloseHandle(m); return r; }
    FgRingHdr* h = static_cast<FgRingHdr*>(v);
    MemoryBarrier();
    if (h->magic != kMagic || h->ver != kProtoVer || !is_pow2(h->ctl_cap) || !is_pow2(h->info_cap)) {
        UnmapViewOfFile(v); CloseHandle(m); return r;
    }
    HANDLE ev = OpenEventW(EVENT_ALL_ACCESS, FALSE, ev_name);
    if (ev == nullptr) { ev = OpenEventW(EVENT_MODIFY_STATE | SYNCHRONIZE, FALSE, ev_name); }
    if (ev == nullptr) { UnmapViewOfFile(v); CloseHandle(m); return r; }
    r.map_ = m; r.view_ = v; r.hdr_ = h;
    r.ctl_ = static_cast<uint8_t*>(v) + sizeof(FgRingHdr);
    r.info_ = r.ctl_ + h->ctl_cap;
    r.ev_ = ev;
    r.ctl_mask_ = h->ctl_cap - 1u; r.info_mask_ = h->info_cap - 1u;
    return r;
}

void Ring::set_peer(uint32_t pid, uint32_t instance) {
    if (hdr_ == nullptr) { return; }
    st_rel(&hdr_->peer_pid, pid);
    st_rel(&hdr_->peer_instance, instance);
}

void Ring::set_hb(uint32_t t_ms) {
    if (hdr_ == nullptr) { return; }
    st_rel(&hdr_->hb_tick_us, t_ms);
}

void Ring::signal_reader() const {
    if (ev_ != nullptr) { SetEvent(static_cast<HANDLE>(ev_)); }
}

void Ring::set_reader(uint32_t pid, uint32_t instance) {
    if (hdr_ == nullptr) { return; }
    st_rel(&hdr_->reader_pid, pid);
    st_rel(&hdr_->reader_instance, instance);
}

bool Ring::write(bool info_lane, const EvHdr& hdr, const void* payload, uint32_t len) {
    if (hdr_ == nullptr) { return false; }
    const uint32_t max_payload = info_lane ? kEvInfoMaxPayload : kEvCtlMaxPayload;
    if (len > max_payload) {
        if (info_lane) { st_rel(&hdr_->overflow_info, ld_acq(&hdr_->overflow_info) + 1u); }
        else { st_rel(&hdr_->overflow_ctrl, ld_acq(&hdr_->overflow_ctrl) + 1u); }
        return false;
    }
    uint8_t* base = info_lane ? info_ : ctl_;
    const uint32_t mask = info_lane ? info_mask_ : ctl_mask_;
    uint32_t* head_p = info_lane ? &hdr_->info_head : &hdr_->ctl_head;
    const uint32_t* ack_p = info_lane ? &hdr_->info_ack : &hdr_->ctl_ack;
    const uint32_t cap = mask + 1u;
    const uint32_t need = kRecOverhead + len;

    const uint32_t head = ld_acq(head_p);
    const uint32_t ack = ld_acq(ack_p);
    const uint32_t used = head - ack;
    if (used + need > cap) {
        if (info_lane) {
            st_rel(&hdr_->overflow_info, ld_acq(&hdr_->overflow_info) + 1u);
        } else {
            st_rel(&hdr_->overflow_ctrl, ld_acq(&hdr_->overflow_ctrl) + 1u);
        }
        return false;
    }
    // 先写记录体（可能跨环尾），最后 release 提交 head
    const uint32_t plen = need;
    ring_copy_in(base, mask, head, &plen, static_cast<uint32_t>(sizeof(plen)));
    ring_copy_in(base, mask, head + static_cast<uint32_t>(sizeof(plen)), &hdr, sizeof(EvHdr));
    if (len > 0u && payload != nullptr) {
        ring_copy_in(base, mask, head + static_cast<uint32_t>(kRecOverhead), payload, len);
    }
    st_rel(head_p, head + need);
    signal_reader();
    return true;
}

uint32_t Ring::drain(bool info_lane, EvHandler cb, void* user) {
    if (hdr_ == nullptr || cb == nullptr) { return 0u; }
    const uint8_t* base = info_lane ? info_ : ctl_;
    const uint32_t mask = info_lane ? info_mask_ : ctl_mask_;
    const uint32_t* head_p = info_lane ? &hdr_->info_head : &hdr_->ctl_head;
    uint32_t* ack_p = info_lane ? &hdr_->info_ack : &hdr_->ctl_ack;
    const uint32_t max_rec = info_lane ? kEvInfoMax : kEvCtlMax;

    const uint32_t head = ld_acq(head_p);
    uint32_t cur = ld_acq(ack_p);
    uint32_t n = 0u;
    while (cur != head) {
        uint32_t plen = 0u;
        ring_copy_out(base, mask, cur, &plen, static_cast<uint32_t>(sizeof(plen)));
        if (plen < kRecOverhead || plen > max_rec || (head - cur) < plen) {
            // 记录损坏/越界：跳到 head 并计 drops（正常不应发生；seq 缺口会触发 Resync）
            st_rel(&hdr_->drops, ld_acq(&hdr_->drops) + 1u);
            cur = head;
            break;
        }
        EvHdr h{};
        ring_copy_out(base, mask, cur + static_cast<uint32_t>(sizeof(plen)), &h, sizeof(EvHdr));
        uint8_t payload[kEvCtlMax]{};
        const uint32_t pl = plen - kRecOverhead;
        if (pl > 0u) {
            ring_copy_out(base, mask, cur + static_cast<uint32_t>(kRecOverhead), payload, pl);
        }
        cb(user, h, payload, pl);
        cur += plen;
        ++n;
    }
    if (cur != ld_acq(ack_p)) { st_rel(ack_p, cur); }
    return n;
}

bool Ring::wait_readable(uint32_t timeout_ms, void* stop_event_handle) const {
    if (ev_ == nullptr) { return false; }
    if (stop_event_handle != nullptr) {
        HANDLE hs[2] = { static_cast<HANDLE>(ev_), static_cast<HANDLE>(stop_event_handle) };
        return WaitForMultipleObjects(2, hs, FALSE, timeout_ms) == WAIT_OBJECT_0;
    }
    return WaitForSingleObject(static_cast<HANDLE>(ev_), timeout_ms) == WAIT_OBJECT_0;
}

RingStats Ring::stats() const {
    RingStats s{};
    if (hdr_ == nullptr) { return s; }
    s.ovf_ctrl = ld_acq(&hdr_->overflow_ctrl);
    s.ovf_info = ld_acq(&hdr_->overflow_info);
    s.drops = ld_acq(&hdr_->drops);
    return s;
}

}  // namespace mgpu::fg::bus
#endif  // _WIN32

