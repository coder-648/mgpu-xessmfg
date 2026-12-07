// ============================================================================
//  mgpu_xessmfg / src / transport / mv_ring_win.cpp   （Windows 专用，自有实现）
// ============================================================================
#ifdef _WIN32
#ifndef NOMINMAX
#define NOMINMAX
#endif
#endif
#include "mgpu/transport/mv_ring.h"
#ifdef _WIN32

#include <algorithm>
#include <cstring>
#include <cwchar>

namespace mgpu::fg {
namespace {

bool make_shared_tex(ID3D12Device* dev, uint32_t w, uint32_t h, DXGI_FORMAT fmt,
                     const wchar_t* name,
                     Microsoft::WRL::ComPtr<ID3D12Resource>& out, HANDLE& handle) {
    D3D12_HEAP_PROPERTIES hp{};
    hp.Type = D3D12_HEAP_TYPE_DEFAULT;
    hp.CreationNodeMask = 1; hp.VisibleNodeMask = 1;

    D3D12_RESOURCE_DESC rd{};
    rd.Dimension = D3D12_RESOURCE_DIMENSION_TEXTURE2D;
    rd.Width = w; rd.Height = h; rd.DepthOrArraySize = 1; rd.MipLevels = 1;
    rd.Format = fmt; rd.SampleDesc.Count = 1;
    rd.Layout = D3D12_TEXTURE_LAYOUT_UNKNOWN;
    rd.Flags = D3D12_RESOURCE_FLAG_ALLOW_SIMULTANEOUS_ACCESS;

    if (FAILED(dev->CreateCommittedResource(&hp, D3D12_HEAP_FLAG_SHARED, &rd,
            D3D12_RESOURCE_STATE_COMMON, nullptr, IID_PPV_ARGS(out.GetAddressOf())))) {
        return false;
    }
    if (FAILED(dev->CreateSharedHandle(out.Get(), nullptr, GENERIC_ALL, name, &handle))) {
        out.Reset();
        return false;
    }
    return true;
}

}  // namespace

bool MvDepthRingPublisher::init(ID3D12Device* device, uint32_t slots, uint32_t width,
                                uint32_t height, DXGI_FORMAT mv_fmt, DXGI_FORMAT depth_fmt,
                                const wchar_t* name) {
    if (!device || width == 0 || height == 0) return false;
    shutdown();
    device_ = device;
    slots_ = std::min(slots ? slots : 1u, kMvRingMaxSlots);

    mv_.resize(slots_); depth_.resize(slots_); mv_h_.resize(slots_); depth_h_.resize(slots_);
    for (uint32_t i = 0; i < slots_; ++i) {
        wchar_t nm[160];
        swprintf(nm, 160, L"%s_mv%u", name ? name : L"mgpu_mvring", i);
        if (!make_shared_tex(device, width, height, mv_fmt, nm, mv_[i], mv_h_[i])) { shutdown(); return false; }
        swprintf(nm, 160, L"%s_depth%u", name ? name : L"mgpu_mvring", i);
        if (!make_shared_tex(device, width, height, depth_fmt, nm, depth_[i], depth_h_[i])) { shutdown(); return false; }
    }

    meta_handle_ = CreateFileMappingW(INVALID_HANDLE_VALUE, nullptr, PAGE_READWRITE, 0,
                                      sizeof(MvRingShared), name);
    if (!meta_handle_) { shutdown(); return false; }
    meta_ = static_cast<MvRingShared*>(MapViewOfFile(meta_handle_, FILE_MAP_ALL_ACCESS, 0, 0, sizeof(MvRingShared)));
    if (!meta_) { shutdown(); return false; }

    std::memset(meta_, 0, sizeof(MvRingShared));
    meta_->magic = kMvRingMagic;
    meta_->slots = slots_;
    meta_->width = width;
    meta_->height = height;
    meta_->mv_fmt = static_cast<uint32_t>(mv_fmt);
    meta_->depth_fmt = static_cast<uint32_t>(depth_fmt);
    meta_->head = 0;
    meta_->acked = 0;
    cursor_ = 0;
    seq_ = 1;
    return true;
}

void MvDepthRingPublisher::shutdown() {
    if (meta_) { UnmapViewOfFile(meta_); meta_ = nullptr; }
    if (meta_handle_) { CloseHandle(meta_handle_); meta_handle_ = nullptr; }
    for (HANDLE h : mv_h_) if (h) CloseHandle(h);
    for (HANDLE h : depth_h_) if (h) CloseHandle(h);
    mv_h_.clear(); depth_h_.clear();
    mv_.clear(); depth_.clear();
    slots_ = 0; cursor_ = 0; seq_ = 1;
    device_.Reset();
}

int MvDepthRingPublisher::publish(ID3D12GraphicsCommandList* cl, uint64_t qpc_ms,
                                  uint32_t frame_id, ID3D12Resource* mv,
                                  ID3D12Resource* depth, uint64_t fence_value) {
    if (!meta_ || !cl || !mv || !depth || slots_ == 0u) return -1;
    const uint32_t slot = cursor_ % slots_;

    // 槽纹理与源资源须同尺寸/格式（CopyResource 要求一致；不同请用 CopyTextureRegion）。
    cl->CopyResource(mv_[slot].Get(), mv);
    cl->CopyResource(depth_[slot].Get(), depth);

    const uint64_t seq = seq_++;
    MvSlotMeta& m = meta_->slot[slot];
    m.frame_id = frame_id & 0xFFFu;
    m.seq      = seq;
    m.qpc_ms   = qpc_ms;
    m.fence    = fence_value;
    m.ready    = 1u;
    meta_->head = seq;                        // 最后写（消费者据此判断新帧）

    cursor_ = (cursor_ + 1u) % slots_;
    return static_cast<int>(slot);
}

void MvDepthRingPublisher::ack(uint64_t seq) {
    if (meta_ && seq > meta_->acked) meta_->acked = seq;
}

// ---- MvDepthRingConsumer ----
bool MvDepthRingConsumer::init(ID3D12Device* device, const wchar_t* name) {
    if (!device || !name) return false;
    shutdown();
    device_ = device;

    meta_handle_ = OpenFileMappingW(FILE_MAP_ALL_ACCESS, FALSE, name);
    if (!meta_handle_) return false;
    meta_ = static_cast<MvRingShared*>(MapViewOfFile(meta_handle_, FILE_MAP_ALL_ACCESS, 0, 0, sizeof(MvRingShared)));
    if (!meta_ || meta_->magic != kMvRingMagic || meta_->slots == 0u) { shutdown(); return false; }

    slots_ = std::min(meta_->slots, kMvRingMaxSlots);
    mv_.resize(slots_); depth_.resize(slots_);
    mv_open_.resize(slots_); depth_open_.resize(slots_);

    for (uint32_t i = 0; i < slots_; ++i) {
        wchar_t nm[160];
        swprintf(nm, 160, L"%s_mv%u", name, i);
        if (FAILED(device->OpenSharedHandleByName(nm, GENERIC_ALL, &mv_open_[i]))) { shutdown(); return false; }
        if (FAILED(device->OpenSharedHandle(mv_open_[i], IID_PPV_ARGS(mv_[i].ReleaseAndGetAddressOf())))) { shutdown(); return false; }

        swprintf(nm, 160, L"%s_depth%u", name, i);
        if (FAILED(device->OpenSharedHandleByName(nm, GENERIC_ALL, &depth_open_[i]))) { shutdown(); return false; }
        if (FAILED(device->OpenSharedHandle(depth_open_[i], IID_PPV_ARGS(depth_[i].ReleaseAndGetAddressOf())))) { shutdown(); return false; }
    }
    last_taken_ = 0ull;
    return true;
}

void MvDepthRingConsumer::shutdown() {
    if (meta_) { UnmapViewOfFile(meta_); meta_ = nullptr; }
    if (meta_handle_) { CloseHandle(meta_handle_); meta_handle_ = nullptr; }
    for (HANDLE h : mv_open_) if (h) CloseHandle(h);
    for (HANDLE h : depth_open_) if (h) CloseHandle(h);
    mv_open_.clear(); depth_open_.clear();
    mv_.clear(); depth_.clear();
    slots_ = 0; last_taken_ = 0;
    device_.Reset();
}

bool MvDepthRingConsumer::acquire(uint32_t& out_slot, uint64_t& out_seq, uint32_t& out_frame_id) {
    if (!meta_ || slots_ == 0u) return false;
    const uint64_t h = meta_->head;
    if (h <= last_taken_) return false;
    const uint32_t slot = mv_slot_for_seq(h, slots_);
    if (meta_->slot[slot].ready == 0u) return false;
    last_taken_ = h;
    out_slot     = slot;
    out_seq      = meta_->slot[slot].seq;
    out_frame_id = meta_->slot[slot].frame_id;
    return true;
}

void MvDepthRingConsumer::ack(uint64_t seq) {
    if (meta_ && seq > meta_->acked) meta_->acked = seq;
}

PairHit MvDepthRingConsumer::pair(const PairQuery& q) const {
    PairHit h;
    if (!meta_ || q.frame_id == 0u) { h.kind = PairKind::Unreadable; return h; }
    const uint32_t want = q.frame_id & kFrameIdMask;
    int best = -1; uint64_t best_d = UINT64_MAX; int count = 0;
    for (uint32_t i = 0; i < slots_; ++i) {
        const MvSlotMeta& m = meta_->slot[i];
        if (m.ready == 0u) continue;
        if ((m.frame_id & kFrameIdMask) != want) continue;
        const uint64_t d = (m.qpc_ms > q.qpc_ms) ? (m.qpc_ms - q.qpc_ms) : (q.qpc_ms - m.qpc_ms);
        if (d > q.window_ms) continue;
        ++count;
        if (d < best_d) { best_d = d; best = static_cast<int>(i); }
    }
    if (best < 0) { h.kind = PairKind::NoSlot; return h; }
    h.slot = best;
    h.seq  = meta_->slot[best].seq;
    if (q.last_seq != 0u && h.seq == q.last_seq) h.kind = PairKind::Duplicate;
    else if (count > 1) h.kind = PairKind::Ambiguous;
    else h.kind = PairKind::Exact;
    return h;
}

}  // namespace mgpu::fg
#endif  // _WIN32
