// ============================================================================
//  mgpu_xessmfg / src / transport / df_consumer_win.cpp   （Windows 专用）
// ============================================================================
#include "mgpu/transport/df_consumer.h"
#ifdef _WIN32
#include <cstring>
#include <cstdio>
#include "mgpu/proto/camera_build.h"

namespace mgpu::fg {

bool DfConsumer::place_stream(int stream,
                              std::vector<Microsoft::WRL::ComPtr<ID3D12Resource>>& out) {
    if (c_ == nullptr || heap_ == nullptr) { return false; }
    const mgpu::StreamShared& ss = c_->streams[stream];
    const uint32_t n = ss.slots ? ss.slots : slots_;
    if (ss.slot_w == 0 || ss.slot_h == 0 || ss.format == 0 || n == 0) { return false; }
    out.resize(n);
    for (uint32_t s = 0; s < n; ++s) {
        D3D12_RESOURCE_DESC rd{};
        rd.Dimension        = D3D12_RESOURCE_DIMENSION_TEXTURE2D;
        rd.Width            = ss.slot_w;
        rd.Height           = ss.slot_h;
        rd.DepthOrArraySize = 1;
        rd.MipLevels        = 1;
        rd.Format           = static_cast<DXGI_FORMAT>(ss.format);
        rd.SampleDesc.Count = 1;
        rd.Layout           = D3D12_TEXTURE_LAYOUT_ROW_MAJOR;
        rd.Flags            = D3D12_RESOURCE_FLAG_ALLOW_CROSS_ADAPTER;
        const HRESULT hr = device_->CreatePlacedResource(
            heap_.Get(), ss.offset + ss.slot_size * s, &rd, D3D12_RESOURCE_STATE_COMMON,
            nullptr, IID_PPV_ARGS(&out[s]));
        if (FAILED(hr)) { return false; }
    }
    return true;
}

bool DfConsumer::make_local(DXGI_FORMAT fmt, uint32_t w, uint32_t h,
                            Microsoft::WRL::ComPtr<ID3D12Resource>& out) {
    if (device_ == nullptr || w == 0 || h == 0) { return false; }
    D3D12_RESOURCE_DESC rd{};
    rd.Dimension = D3D12_RESOURCE_DIMENSION_TEXTURE2D;
    rd.Width = w; rd.Height = h; rd.DepthOrArraySize = 1; rd.MipLevels = 1;
    rd.Format = fmt; rd.SampleDesc.Count = 1; rd.Layout = D3D12_TEXTURE_LAYOUT_ROW_MAJOR;
    rd.Flags = D3D12_RESOURCE_FLAG_ALLOW_UNORDERED_ACCESS;
    D3D12_HEAP_PROPERTIES hp{};
    hp.Type = D3D12_HEAP_TYPE_DEFAULT;
    return SUCCEEDED(device_->CreateCommittedResource(&hp, D3D12_HEAP_FLAG_NONE, &rd,
                                                      D3D12_RESOURCE_STATE_COMMON, nullptr,
                                                      IID_PPV_ARGS(&out)));
}

ID3D12Fence* DfConsumer::fence(uint32_t slot) const {
    return (slot < fwd_.size()) ? fwd_[slot].Get() : nullptr;
}
uint64_t DfConsumer::fence_value(uint32_t slot) const {
    return (c_ != nullptr && slot < slots_) ? c_->frames[slot].published : 0ull;
}

bool DfConsumer::wait_ready(uint32_t slot) const {
    ID3D12Fence* f = fence(slot);
    const uint64_t val = fence_value(slot);
    if (f == nullptr || val == 0ull) { return true; }   // 无 fence：尽力直接读
    HANDLE ev = CreateEventW(nullptr, FALSE, FALSE, nullptr);
    if (ev == nullptr) { return true; }
    f->SetEventOnCompletion(val, ev);
    WaitForSingleObject(ev, 1000);
    CloseHandle(ev);
    return true;
}

bool DfConsumer::copy_to_local(uint32_t slot, ID3D12GraphicsCommandList* cl) {
    if (cl == nullptr || slot >= mv_.size() || slot >= depth_.size() ||
        !mv_local_ || !depth_local_) {
        return false;
    }
    auto bar = [&](ID3D12Resource* r, D3D12_RESOURCE_STATES a, D3D12_RESOURCE_STATES b) {
        if (r == nullptr || a == b) { return; }
        D3D12_RESOURCE_BARRIER t{};
        t.Type = D3D12_RESOURCE_BARRIER_TYPE_TRANSITION;
        t.Transition.pResource = r;
        t.Transition.Subresource = D3D12_RESOURCE_BARRIER_ALL_SUBRESOURCES;
        t.Transition.StateBefore = a;
        t.Transition.StateAfter = b;
        cl->ResourceBarrier(1, &t);
    };
    bar(mv_[slot].Get(), D3D12_RESOURCE_STATE_COMMON, D3D12_RESOURCE_STATE_COPY_SOURCE);
    bar(depth_[slot].Get(), D3D12_RESOURCE_STATE_COMMON, D3D12_RESOURCE_STATE_COPY_SOURCE);
    cl->CopyResource(mv_local_.Get(), mv_[slot].Get());
    cl->CopyResource(depth_local_.Get(), depth_[slot].Get());
    bar(mv_[slot].Get(), D3D12_RESOURCE_STATE_COPY_SOURCE, D3D12_RESOURCE_STATE_COMMON);
    bar(depth_[slot].Get(), D3D12_RESOURCE_STATE_COPY_SOURCE, D3D12_RESOURCE_STATE_COMMON);
    return true;
}

bool DfConsumer::init(ID3D12Device* device, const wchar_t* /*name*/) {
    if (device == nullptr) { return false; }
    device_ = device;
    map_ = OpenFileMappingA(FILE_MAP_ALL_ACCESS, FALSE, mgpu::kMappingName);
    if (map_ == nullptr) { std::printf("df: OpenFileMappingA failed err=%lu\n", GetLastError()); std::fflush(stdout); return false; }
    void* v = MapViewOfFile(map_, FILE_MAP_ALL_ACCESS, 0, 0, 0);
    if (v == nullptr) { shutdown(); return false; }
    c_ = static_cast<mgpu::SharedControl*>(v);
    if (c_->magic != mgpu::kSharedMagic || c_->version != mgpu::kSharedVersion) {
        std::printf("df: mapping magic/version mismatch magic=0x%X ver=%u\n", c_->magic, c_->version);
        std::fflush(stdout);
        shutdown();
        return false;
    }
    slots_ = c_->slots;
    Microsoft::WRL::ComPtr<ID3D12Device3> d3;
    if (FAILED(device->QueryInterface(IID_PPV_ARGS(&d3))) || d3 == nullptr) {
        std::printf("df: ID3D12Device3 QI failed\n"); std::fflush(stdout);
        shutdown();
        return false;
    }
    if (FAILED(d3->OpenExistingHeapFromFileMapping(map_, IID_PPV_ARGS(&heap_)))) {
        std::printf("df: OpenExistingHeapFromFileMapping failed\n"); std::fflush(stdout);
        shutdown();
        return false;
    }
    if (!place_stream(mgpu::kStreamMv, mv_) || !place_stream(mgpu::kStreamDepth, depth_)) {
        std::printf("df: place_stream failed\n"); std::fflush(stdout);
        shutdown();
        return false;
    }
    // 登记“消费端会话 + 请求位”：producer 只有看到消费端在线才复制 MV/depth 并置 ready；
    // v27 会在 consumer_session 变化时清空 consumed/frames 并重新发布。
    c_->request_mask = mgpu::kRequestMv | mgpu::kRequestDepth | mgpu::kRequestMeta;
    const uint64_t sess = (static_cast<uint64_t>(GetCurrentProcessId()) << 32) ^
                          static_cast<uint64_t>(GetTickCount64() | 1ull);
    c_->consumer_session = sess;
    c_->df_session = sess;
    c_->df_heartbeat_qpc_ms = GetTickCount64();

    rend_w_ = c_->streams[mgpu::kStreamMv].width;
    rend_h_ = c_->streams[mgpu::kStreamMv].height;
    mv_fmt_ = static_cast<DXGI_FORMAT>(c_->streams[mgpu::kStreamMv].format);
    depth_fmt_ = static_cast<DXGI_FORMAT>(c_->streams[mgpu::kStreamDepth].format);
    if (!make_local(mv_fmt_, rend_w_, rend_h_, mv_local_) ||
        !make_local(depth_fmt_, rend_w_, rend_h_, depth_local_)) {
        std::printf("df: make_local failed mv=%ux%u fmt=%u depthfmt=%u\n", rend_w_, rend_h_,
                    static_cast<unsigned>(mv_fmt_), static_cast<unsigned>(depth_fmt_));
        std::fflush(stdout);
        shutdown();
        return false;
    }
    {
        HANDLE proc = OpenProcess(PROCESS_DUP_HANDLE, FALSE, static_cast<DWORD>(c_->producer_pid));
        fwd_.resize(slots_);
        for (uint32_t s = 0; s < slots_; ++s) {
            const HANDLE fh = reinterpret_cast<HANDLE>(
                static_cast<uintptr_t>(c_->fence_forward[s]));
            if (fh == nullptr || proc == nullptr) { continue; }
            HANDLE dup = nullptr;
            if (DuplicateHandle(proc, fh, GetCurrentProcess(), &dup, 0, FALSE,
                                DUPLICATE_SAME_ACCESS) && dup != nullptr) {
                Microsoft::WRL::ComPtr<ID3D12Fence> f;
                if (SUCCEEDED(device_->OpenSharedHandle(dup, IID_PPV_ARGS(&f)))) { fwd_[s] = f; }
                CloseHandle(dup);
            }
        }
        if (proc != nullptr) { CloseHandle(proc); }
    }
    std::printf("df: slots=%u frame_published=%llu input_flags=0x%X mv(w=%u h=%u fmt=%u slotw=%u sloth=%u off=%llu ss=%llu) depth(fmt=%u)\n",
                slots_,
                static_cast<unsigned long long>(c_->frame_published),
                c_->producer.input_flags,
                c_->streams[mgpu::kStreamMv].width, c_->streams[mgpu::kStreamMv].height,
                c_->streams[mgpu::kStreamMv].format, c_->streams[mgpu::kStreamMv].slot_w,
                c_->streams[mgpu::kStreamMv].slot_h,
                static_cast<unsigned long long>(c_->streams[mgpu::kStreamMv].offset),
                static_cast<unsigned long long>(c_->streams[mgpu::kStreamMv].slot_size),
                c_->streams[mgpu::kStreamDepth].format);
    std::fflush(stdout);
    return true;
}

void DfConsumer::shutdown() {
    fwd_.clear();
    mv_local_.Reset();
    depth_local_.Reset();
    mv_.clear();
    depth_.clear();
    heap_.Reset();
    device_.Reset();
    if (c_ != nullptr) { UnmapViewOfFile(c_); c_ = nullptr; }
    if (map_ != nullptr) { CloseHandle(map_); map_ = nullptr; }
    slots_ = 0;
    last_ = 0;
}

bool DfConsumer::acquire(uint32_t& out_slot, uint64_t& out_seq, uint32_t& out_frame_id) {
    if (c_ == nullptr || slots_ == 0) { return false; }
    uint32_t best = 0xFFFFFFFFu;
    uint64_t best_seq = last_;
    for (uint32_t s = 0; s < slots_; ++s) {
        const mgpu::FrameShared& fr = c_->frames[s];
        // 本 producer 不置 ready；用 published!=0（已 Signal 该槽 fence）判可读。
        if (fr.published != 0u && fr.pub_seq > best_seq) { best_seq = fr.pub_seq; best = s; }
    }
    if (best == 0xFFFFFFFFu) {
        static int dbg_n = 0;
        if ((++dbg_n % 60) == 0) {
            std::printf("df.raw: published=%llu f0.pub=%llu f0.ready=%u f1.pub=%llu f1.ready=%u\n",
                        static_cast<unsigned long long>(c_->frame_published),
                        static_cast<unsigned long long>(c_->frames[0].pub_seq), c_->frames[0].ready,
                        static_cast<unsigned long long>(c_->frames[1].pub_seq), c_->frames[1].ready);
            std::fflush(stdout);
        }
        return false;
    }
    out_slot = best;
    out_seq = best_seq;
    out_frame_id = c_->frames[best].frame_id;
    last_ = best_seq;
    return true;
}

void DfConsumer::ack(uint64_t seq) {
    if (c_ == nullptr) { return; }
    for (uint32_t s = 0; s < slots_; ++s) {
        if (c_->frames[s].pub_seq == seq) { c_->consumed[s] = c_->frames[s].published; }
    }
}

PairHit DfConsumer::pair(const PairQuery& q) const {
    PairHit hit;
    if (c_ == nullptr || slots_ == 0) { return hit; }
    uint64_t best_diff = ~0ull;
    for (uint32_t s = 0; s < slots_; ++s) {
        const mgpu::FrameShared& fr = c_->frames[s];
        if (fr.published == 0u) { continue; }
        if ((static_cast<uint32_t>(fr.frame_id) & kFrameIdMask) != (q.frame_id & kFrameIdMask)) {
            continue;
        }
        const uint64_t a = fr.frame_qpc_ms, b = q.qpc_ms;
        const uint64_t diff = (a > b) ? (a - b) : (b - a);
        if (diff <= q.window_ms && diff < best_diff) {
            best_diff = diff;
            hit.kind = PairKind::Exact;
            hit.slot = static_cast<int>(s);
            hit.seq = fr.pub_seq;
        }
    }
    return hit;
}

CameraFrame DfConsumer::camera(uint32_t slot) const {
    CameraFrame cam{};
    if (c_ == nullptr || slot >= slots_) { return cam; }
    const mgpu::FrameShared& fr = c_->frames[slot];
    if ((c_->producer.input_flags & mgpu::kInputFlagHasMatrix) == 0u) { return cam; }
    if (fr.vfov_rad <= 0.0f || fr.near_plane <= 0.0f || fr.far_plane <= fr.near_plane ||
        fr.render_h == 0u) {
        return cam;
    }
    const float aspect = static_cast<float>(fr.render_w) / static_cast<float>(fr.render_h);
    const bool inverted = (c_->producer.input_flags & mgpu::kInputFlagInvertedDepth) != 0u;
    return camera_from_vp(fr.view_to_clip, fr.vfov_rad, aspect, fr.near_plane, fr.far_plane,
                          inverted, fr.jitter_x, fr.jitter_y, fr.mv_scale_x, fr.mv_scale_y);
}

}  // namespace mgpu::fg
#endif  // _WIN32
