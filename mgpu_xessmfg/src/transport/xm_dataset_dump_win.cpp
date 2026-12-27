#ifndef NOMINMAX
#define NOMINMAX
#endif
#include "xm_dataset_dump.h"
#include <windows.h>
#include <d3d12.h>
#include <wrl/client.h>
#include <atomic>
#include <condition_variable>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <deque>
#include <mutex>
#include <string>
#include <thread>
using Microsoft::WRL::ComPtr;
namespace mgpu::fg::xm::tx {
namespace {
constexpr int kSlots = 8;
struct Slot {
    ComPtr<ID3D12CommandAllocator> alloc;
    ComPtr<ID3D12GraphicsCommandList> list;
    ComPtr<ID3D12Fence> fence;
    HANDLE ev = nullptr;
    UINT64 fv = 0;
    ComPtr<ID3D12Resource> rb;
    UINT64 rb_bytes = 0;
    uint32_t w = 0, h = 0, fmt = 0, pitch = 0;
    bool busy = false;
};
struct Job {
    int slot = -1;
    UINT64 fence_val = 0;
    UINT64 id = 0;
    int kind = 0;   // 0=colour 1=mv 2=depth
    uint32_t w = 0, h = 0, fmt = 0, pitch = 0, flags = 0;
    uint32_t lane = 0;
    std::string path;
};
struct State {
    bool inited = false, on = false;
    std::string dir;
    int max_frames = 600, idx = 0;
    int every = 1; uint64_t seen = 0;
    uint64_t last_colour_id = 0;
    Slot slots[kSlots];
    int rr = 0;
    std::mutex qmu;
    std::condition_variable qcv;
    std::deque<Job> q;
    std::thread writer;
    std::atomic<uint64_t> drops{ 0 };
    std::atomic<uint64_t> done{ 0 };
};
State g_d{};
uint32_t bpp_of(uint32_t fmt) { return (fmt == 10u || fmt == 11u) ? 8u : 4u; }
void writer_loop() {
    for (;;) {
        Job j;
        {
            std::unique_lock<std::mutex> lk(g_d.qmu);
            g_d.qcv.wait(lk, [] { return !g_d.q.empty(); });
            j = std::move(g_d.q.front());
            g_d.q.pop_front();
        }
        Slot& s = g_d.slots[j.slot];
        if (s.fence != nullptr && s.fence->GetCompletedValue() < j.fence_val) {
            (void)s.fence->SetEventOnCompletion(j.fence_val, s.ev);
            (void)WaitForSingleObject(s.ev, 2000u);
        }
        bool ok = (s.fence != nullptr && s.fence->GetCompletedValue() >= j.fence_val);
        if (ok && s.rb != nullptr) {
            void* p = nullptr;
            const UINT64 bytes = static_cast<UINT64>(j.pitch) * j.h;
            const D3D12_RANGE rr{ 0, static_cast<SIZE_T>(bytes) };
            if (SUCCEEDED(s.rb->Map(0, &rr, &p)) && p != nullptr) {
                FILE* f = std::fopen(j.path.c_str(), "wb");
                if (f != nullptr) {
                    uint32_t hdr[4] = { j.w, j.h, j.fmt, j.pitch };
                    std::fwrite(hdr, sizeof(hdr), 1, f);
                    std::fwrite(p, 1, static_cast<size_t>(bytes), f);
                    std::fclose(f);
                    ++g_d.done;
                }
                const D3D12_RANGE wn{ 0, 0 };
                s.rb->Unmap(0, &wn);
            } else { ok = false; }
        }
        if (j.kind == 0) {
            char mp[MAX_PATH];
            std::snprintf(mp, sizeof(mp), "%s\\L%u_f%06llu_meta.txt", g_d.dir.c_str(),
                          static_cast<unsigned>(j.lane), static_cast<unsigned long long>(j.id));
            if (FILE* m = std::fopen(mp, "w")) {
                std::fprintf(m, "id %llu\nseq %llu\ncolour %ux%u fmt %u\npitch %u\nflags %u\nvalid %d\n",
                             static_cast<unsigned long long>(j.id),
                             static_cast<unsigned long long>(j.id),
                             j.w, j.h, j.fmt, j.pitch, j.flags, ok ? 1 : 0);
                std::fclose(m);
            }
        }
        s.busy = false;
    }
}
void init_state() {
    if (g_d.inited) { return; }
    g_d.inited = true;
    const char* e = std::getenv("MGPU_DUMP_DATASET");
    if (e == nullptr || e[0] == '\0') { return; }
    g_d.dir = e;
    if (const char* n = std::getenv("MGPU_DUMP_FRAMES")) {
        const int v = std::atoi(n);
        if (v > 0) { g_d.max_frames = v; }
    }
    if (const char* e2 = std::getenv("MGPU_DUMP_EVERY")) {
        const int v = std::atoi(e2);
        if (v >= 1 && v <= 10) { g_d.every = v; }
    }
    g_d.on = true;
    std::thread(writer_loop).detach();   // ★ detach：退出时不再 terminate（0xC0000409）
    std::printf("[dump] dataset dump ON (ring%d async) dir=%s max_frames=%d\n",
                kSlots, g_d.dir.c_str(), g_d.max_frames);
    std::fflush(stdout);
}
Slot* acquire_slot(ID3D12Device* dev) {
    for (int k = 0; k < kSlots; ++k) {
        Slot& s = g_d.slots[(g_d.rr + k) % kSlots];
        if (s.busy) { continue; }
        if (s.alloc == nullptr) {
            if (dev == nullptr) { return nullptr; }
            if (FAILED(dev->CreateCommandAllocator(D3D12_COMMAND_LIST_TYPE_DIRECT, IID_PPV_ARGS(&s.alloc)))) { return nullptr; }
            if (FAILED(dev->CreateCommandList(0, D3D12_COMMAND_LIST_TYPE_DIRECT, s.alloc.Get(), nullptr,
                                              IID_PPV_ARGS(&s.list)))) { return nullptr; }
            (void)s.list->Close();
            if (FAILED(dev->CreateFence(0, D3D12_FENCE_FLAG_NONE, IID_PPV_ARGS(&s.fence)))) { return nullptr; }
            s.ev = CreateEventW(nullptr, FALSE, FALSE, nullptr);
            if (s.ev == nullptr) { return nullptr; }
        }
        if (s.fence->GetCompletedValue() < s.fv) { continue; }   // 上一轮还没完成：跳过该槽
        s.busy = true;
        g_d.rr = (g_d.rr + k + 1) % kSlots;
        return &s;
    }
    return nullptr;
}
void submit(ID3D12Device* dev, ID3D12CommandQueue* q, ID3D12Resource* tex,
            uint32_t w, uint32_t h, uint32_t fmt, uint32_t from_state,
            int kind, uint64_t id, uint32_t flags, uint32_t lane) {
    if (tex == nullptr || q == nullptr || w < 16u || h < 16u) { return; }
    Slot* sp = acquire_slot(dev);
    if (sp == nullptr) { ++g_d.drops; return; }
    Slot& s = *sp;
    const uint32_t pitch = (w * bpp_of(fmt) + 255u) & ~255u;
    const UINT64 bytes = static_cast<UINT64>(pitch) * h;
    if (s.rb == nullptr || s.rb_bytes < bytes) {
        s.rb.Reset(); s.rb_bytes = 0;
        D3D12_HEAP_PROPERTIES hp{}; hp.Type = D3D12_HEAP_TYPE_READBACK;
        D3D12_RESOURCE_DESC bd{};
        bd.Dimension = D3D12_RESOURCE_DIMENSION_BUFFER;
        bd.Width = bytes; bd.Height = 1; bd.DepthOrArraySize = 1; bd.MipLevels = 1;
        bd.Format = DXGI_FORMAT_UNKNOWN; bd.SampleDesc.Count = 1;
        bd.Layout = D3D12_TEXTURE_LAYOUT_ROW_MAJOR;
        if (FAILED(dev->CreateCommittedResource(&hp, D3D12_HEAP_FLAG_NONE, &bd,
                D3D12_RESOURCE_STATE_COPY_DEST, nullptr, IID_PPV_ARGS(&s.rb))) || s.rb == nullptr) {
            s.busy = false; ++g_d.drops; return;
        }
        s.rb_bytes = bytes;
    }
    if (FAILED(s.alloc->Reset()) || FAILED(s.list->Reset(s.alloc.Get(), nullptr))) {
        s.busy = false; ++g_d.drops; return;
    }
    auto bar = [&](D3D12_RESOURCE_STATES a, D3D12_RESOURCE_STATES b) {
        if (a == b) { return; }
        D3D12_RESOURCE_BARRIER t{};
        t.Type = D3D12_RESOURCE_BARRIER_TYPE_TRANSITION;
        t.Transition.pResource = tex;
        t.Transition.Subresource = D3D12_RESOURCE_BARRIER_ALL_SUBRESOURCES;
        t.Transition.StateBefore = a; t.Transition.StateAfter = b;
        s.list->ResourceBarrier(1, &t);
    };
    const auto st = static_cast<D3D12_RESOURCE_STATES>(from_state);
    bar(st, D3D12_RESOURCE_STATE_COPY_SOURCE);
    D3D12_TEXTURE_COPY_LOCATION sl{};
    sl.pResource = tex; sl.Type = D3D12_TEXTURE_COPY_TYPE_SUBRESOURCE_INDEX; sl.SubresourceIndex = 0;
    D3D12_TEXTURE_COPY_LOCATION dl{};
    dl.pResource = s.rb.Get(); dl.Type = D3D12_TEXTURE_COPY_TYPE_PLACED_FOOTPRINT;
    dl.PlacedFootprint.Offset = 0;
    dl.PlacedFootprint.Footprint.Format = static_cast<DXGI_FORMAT>(fmt);
    dl.PlacedFootprint.Footprint.Width = w;
    dl.PlacedFootprint.Footprint.Height = h;
    dl.PlacedFootprint.Footprint.Depth = 1;
    dl.PlacedFootprint.Footprint.RowPitch = pitch;
    s.list->CopyTextureRegion(&dl, 0, 0, 0, &sl, nullptr);
    bar(D3D12_RESOURCE_STATE_COPY_SOURCE, st);
    if (FAILED(s.list->Close())) { s.busy = false; ++g_d.drops; return; }
    ID3D12CommandList* ls[1] = { s.list.Get() };
    q->ExecuteCommandLists(1, ls);
    ++s.fv;
    (void)q->Signal(s.fence.Get(), s.fv);
    Job j;
    j.slot = static_cast<int>(sp - g_d.slots);
    j.fence_val = s.fv; j.id = id; j.kind = kind;
    j.w = w; j.h = h; j.fmt = fmt; j.pitch = pitch; j.flags = flags; j.lane = lane;
    const char* tag = (kind == 0) ? "colour" : ((kind == 1) ? "mv" : "depth");
    char path[MAX_PATH];
    std::snprintf(path, sizeof(path), "%s\\L%u_f%06llu_%s.raw", g_d.dir.c_str(),
                  static_cast<unsigned>(lane), static_cast<unsigned long long>(id), tag);
    j.path = path;
    {
        std::lock_guard<std::mutex> lk(g_d.qmu);
        g_d.q.push_back(std::move(j));
    }
    g_d.qcv.notify_one();
}
}  // namespace
bool dataset_dump_enabled() { init_state(); return g_d.on; }
void dataset_dump_colour(ID3D12Device* dev, ID3D12CommandQueue* q, ID3D12Resource* bb,
                         uint32_t w, uint32_t h, uint32_t fmt, uint64_t seq, uint32_t flags,
                         uint32_t lane) {
    init_state();
    if (!g_d.on || g_d.idx >= g_d.max_frames) { return; }
    ++g_d.seen;
    if (g_d.every > 1 && ((g_d.seen - 1ull) % static_cast<uint64_t>(g_d.every)) != 0ull) { return; }
    g_d.last_colour_id = seq;
    submit(dev, q, bb, w, h, fmt, D3D12_RESOURCE_STATE_PRESENT, 0, seq, flags, lane);
    ++g_d.idx;
    if ((g_d.idx % 60) == 0) {
        std::printf("[dump] colour idx=%d/%d done=%llu drops=%llu\n", g_d.idx, g_d.max_frames,
                    static_cast<unsigned long long>(g_d.done.load()),
                    static_cast<unsigned long long>(g_d.drops.load()));
        std::fflush(stdout);
    }
}
void dataset_dump_mvdp(ID3D12Device* dev, ID3D12CommandQueue* q,
                       ID3D12Resource* mv, uint32_t w, uint32_t h, uint32_t mv_fmt, uint32_t mv_state,
                       ID3D12Resource* dp, uint32_t dp_fmt, uint32_t dp_state, uint64_t seq,
                       uint32_t lane) {
    init_state();
    if (!g_d.on || seq == 0ull || g_d.idx >= g_d.max_frames) { return; }
    // When colour dumping is active (stream colour protocol) only dump the mv/dp of a frame
    // whose colour was dumped (same seq). With WGC colour there is no colour dump at all
    // (last_colour_id stays 0) -> dump mv/dp unconditionally.
    if (g_d.last_colour_id != 0ull && seq != g_d.last_colour_id) { return; }
    submit(dev, q, mv, w, h, mv_fmt, mv_state, 1, seq, 0u, lane);
    submit(dev, q, dp, w, h, dp_fmt, dp_state, 2, seq, 0u, lane);
    ++g_d.idx;
}
}  // namespace mgpu::fg::xm::tx
