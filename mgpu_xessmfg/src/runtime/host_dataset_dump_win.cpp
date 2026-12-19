#ifndef NOMINMAX
#define NOMINMAX
#endif
#include "mgpu/runtime/dataset_dump.h"
#ifdef _WIN32
#include <windows.h>
#include <d3d12.h>
#include <wrl/client.h>
#include <atomic>
#include <condition_variable>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <deque>
#include <functional>
#include <memory>
#include <mutex>
#include <string>
#include <thread>
#include <vector>
using Microsoft::WRL::ComPtr;
namespace mgpu::host {
namespace {
constexpr int kPool = 32;   // ★ 2026-12-19：16→32（30fps 采集时给 drain 留更大缓冲）
struct Slot {
    ComPtr<ID3D12CommandAllocator> alloc;
    ComPtr<ID3D12GraphicsCommandList> list;
    ComPtr<ID3D12Fence> fence;
    HANDLE ev = nullptr;
    UINT64 fv = 0;
    ComPtr<ID3D12Resource> rb[2];   // 0=mv 1=depth (colour goes to VRAM arena)
    UINT64 rb_bytes[2] = { 0, 0 };
    std::atomic<bool> busy{ false };
};
struct GJob {
    int slot = -1; UINT64 fv = 0; uint64_t seq = 0;
    uint32_t w = 0, h = 0, col_fmt = 0, col_pitch = 0;
    bool col_fr = false;
    bool has_mv = false, has_dp = false;
    UINT64 mv_bytes = 0, dp_bytes = 0;
    UINT64 col_off = 0, col_bytes = 0;
    uint64_t kmv = 0, kdp = 0, kpres = 0;
    std::vector<uint8_t> meta;   // ★ XmFrameShared 原样快照（frame.bin）
};
struct WJob {
    uint64_t seq = 0; uint64_t kmv = 0, kdp = 0, kpres = 0;
    uint32_t w = 0, h = 0, col_fmt = 0, col_pitch = 0;
    bool col_fr = false;
    bool has_mv = false, has_dp = false;
    UINT64 mv_bytes = 0, dp_bytes = 0;
    UINT64 col_off = 0, col_bytes = 0;
    std::unique_ptr<uint8_t[]> mv, dp;   // 非零初始化缓冲（避免每帧 68MB memset）
    std::vector<uint8_t> meta;
};
struct State {
    bool inited = false, on = false;
    std::string dir;
    int max_frames = 150, every = 1;
    uint64_t seen = 0, emitted = 0, written = 0, drops = 0;
    uint64_t arena_size = 5040ull << 20;
    ID3D12Device* dev = nullptr;
    ID3D12CommandQueue* q = nullptr;
    ComPtr<ID3D12Resource> arena;
    UINT64 arena_off = 0;
    uint64_t key_mv = 0, key_dp = 0, key_pres = 0;
    bool col_fr = false;
    uint8_t meta_buf[512] = {};
    uint32_t meta_len = 0;
    Slot pool[kPool];
    int rr = 0;
    std::mutex gmu; std::condition_variable gcv; std::deque<GJob> gq;
    std::mutex wmu; std::vector<WJob> ram;
    bool flushed = false;
};
State g_d{};
uint64_t align512(uint64_t v) { return (v + 511ull) & ~511ull; }
void drain_loop() {
    for (;;) {
        GJob j;
        {
            std::unique_lock<std::mutex> lk(g_d.gmu);
            g_d.gcv.wait(lk, [] { return !g_d.gq.empty(); });
            j = g_d.gq.front(); g_d.gq.pop_front();
        }
        Slot& s = g_d.pool[j.slot];
        if (s.fence != nullptr && s.fence->GetCompletedValue() < j.fv) {
            (void)s.fence->SetEventOnCompletion(j.fv, s.ev);
            (void)WaitForSingleObject(s.ev, 2000u);
        }
        WJob w;
        w.seq = j.seq; w.kmv = j.kmv; w.kdp = j.kdp; w.kpres = j.kpres;
        w.w = j.w; w.h = j.h; w.col_fmt = j.col_fmt;
        w.col_pitch = j.col_pitch; w.col_fr = j.col_fr;
        w.col_off = j.col_off; w.col_bytes = j.col_bytes;
        w.meta = j.meta;
        w.has_mv = j.has_mv; w.has_dp = j.has_dp;
        w.mv_bytes = j.mv_bytes; w.dp_bytes = j.dp_bytes;
        // ★ 2026-12-19：MV/DP 两个 34MB 拷贝并行（原来串行 ~44ms/帧 > 33ms ⇒ 30fps 采集
        //   drain 追不上、16 槽用尽后 drops 激增、seq 出现大量缺口）。同时用非零初始化缓冲。
        auto copy_one = [&](int k, bool has, UINT64 bytes, std::unique_ptr<uint8_t[]>& dst,
                            bool& has_out) {
            if (!has || s.rb[k] == nullptr || bytes == 0ull) { has_out = false; return; }
            std::unique_ptr<uint8_t[]> buf(new uint8_t[static_cast<size_t>(bytes)]);
            void* p = nullptr;
            const D3D12_RANGE rr{ 0, static_cast<SIZE_T>(bytes) };
            if (SUCCEEDED(s.rb[k]->Map(0, &rr, &p)) && p != nullptr) {
                std::memcpy(buf.get(), p, static_cast<size_t>(bytes));
                const D3D12_RANGE wn{ 0, 0 };
                s.rb[k]->Unmap(0, &wn);
                dst = std::move(buf);
                has_out = true;
            } else {
                has_out = false;
            }
        };
        bool ok_mv = false, ok_dp = false;
        std::thread t_mv(copy_one, 0, j.has_mv, j.mv_bytes, std::ref(w.mv), std::ref(ok_mv));
        std::thread t_dp(copy_one, 1, j.has_dp, j.dp_bytes, std::ref(w.dp), std::ref(ok_dp));
        t_mv.join();
        t_dp.join();
        w.has_mv = ok_mv;
        w.has_dp = ok_dp;
        s.busy.store(false);
        std::lock_guard<std::mutex> lk(g_d.wmu);
        g_d.ram.push_back(std::move(w));
    }
}
void init_state() {
    if (g_d.inited) { return; }
    g_d.inited = true;
    const char* e = std::getenv("MGPU_DUMP_DATASET");
    if (e == nullptr || e[0] == '\0') { return; }
    g_d.dir = e;
    (void)CreateDirectoryA(g_d.dir.c_str(), nullptr);   // 目录缺失时自动创建（父目录需存在）
    if (const char* n = std::getenv("MGPU_DUMP_FRAMES")) { const int v = std::atoi(n); if (v > 0) { g_d.max_frames = v; } }
    if (const char* n = std::getenv("MGPU_DUMP_EVERY")) { const int v = std::atoi(n); if (v >= 1 && v <= 10) { g_d.every = v; } }
    if (const char* n = std::getenv("MGPU_DUMP_ARENA_MB")) { const int v = std::atoi(n); if (v >= 256 && v <= 11000) { g_d.arena_size = static_cast<uint64_t>(v) << 20; } }
    g_d.on = true;
    g_d.ram.reserve(static_cast<size_t>(g_d.max_frames) + 8u);
    std::thread(drain_loop).detach();
    std::printf("[dumpC] consumer dump ON (VRAM arena %lluMB + mvdp RAM) dir=%s max=%d\n",
                static_cast<unsigned long long>(g_d.arena_size >> 20), g_d.dir.c_str(), g_d.max_frames);
    std::fflush(stdout);
}
bool ensure_arena() {
    if (g_d.arena != nullptr) { return true; }
    if (g_d.dev == nullptr) { return false; }
    D3D12_HEAP_PROPERTIES hp{}; hp.Type = D3D12_HEAP_TYPE_DEFAULT;
    D3D12_RESOURCE_DESC bd{};
    bd.Dimension = D3D12_RESOURCE_DIMENSION_BUFFER;
    bd.Width = g_d.arena_size; bd.Height = 1; bd.DepthOrArraySize = 1; bd.MipLevels = 1;
    bd.Format = DXGI_FORMAT_UNKNOWN; bd.SampleDesc.Count = 1;
    bd.Layout = D3D12_TEXTURE_LAYOUT_ROW_MAJOR;
    if (FAILED(g_d.dev->CreateCommittedResource(&hp, D3D12_HEAP_FLAG_NONE, &bd,
            D3D12_RESOURCE_STATE_COPY_DEST, nullptr, IID_PPV_ARGS(&g_d.arena))) || g_d.arena == nullptr) {
        return false;
    }
    std::printf("[dumpC] arena alloc ok (%lluMB)\n", static_cast<unsigned long long>(g_d.arena_size >> 20));
    std::fflush(stdout);
    return true;
}
Slot* take_slot() {
    for (int k = 0; k < kPool; ++k) {
        Slot& s = g_d.pool[(g_d.rr + k) % kPool];
        if (s.busy.load()) { continue; }
        if (s.fence != nullptr && s.fence->GetCompletedValue() < s.fv) { continue; }
        s.busy.store(true);
        g_d.rr = (g_d.rr + k + 1) % kPool;
        return &s;
    }
    return nullptr;
}
bool ensure_rb(Slot& s, int k, UINT64 bytes) {
    if (s.rb[k] != nullptr && s.rb_bytes[k] >= bytes) { return true; }
    s.rb[k].Reset(); s.rb_bytes[k] = 0;
    D3D12_HEAP_PROPERTIES hp{}; hp.Type = D3D12_HEAP_TYPE_READBACK;
    D3D12_RESOURCE_DESC bd{};
    bd.Dimension = D3D12_RESOURCE_DIMENSION_BUFFER;
    bd.Width = bytes; bd.Height = 1; bd.DepthOrArraySize = 1; bd.MipLevels = 1;
    bd.Format = DXGI_FORMAT_UNKNOWN; bd.SampleDesc.Count = 1;
    bd.Layout = D3D12_TEXTURE_LAYOUT_ROW_MAJOR;
    if (FAILED(g_d.dev->CreateCommittedResource(&hp, D3D12_HEAP_FLAG_NONE, &bd,
            D3D12_RESOURCE_STATE_COPY_DEST, nullptr, IID_PPV_ARGS(&s.rb[k]))) || s.rb[k] == nullptr) { return false; }
    s.rb_bytes[k] = bytes;
    return true;
}
}  // namespace
bool cdump_enabled() { init_state(); return g_d.on; }
void cdump_set_queue(void* q) { if (q != nullptr) { g_d.q = static_cast<ID3D12CommandQueue*>(q); } }
void cdump_note_keys(uint64_t kmv, uint64_t kdp, uint64_t kpres) { g_d.key_mv = kmv; g_d.key_dp = kdp; g_d.key_pres = kpres; }
void cdump_note_colour_fr(bool fr) { g_d.col_fr = fr; }
void cdump_note_meta(const void* data, uint32_t bytes) {
    if (data == nullptr || bytes == 0u) { g_d.meta_len = 0u; return; }
    const uint32_t n = (bytes > sizeof(g_d.meta_buf)) ? static_cast<uint32_t>(sizeof(g_d.meta_buf)) : bytes;
    std::memcpy(g_d.meta_buf, data, n);
    g_d.meta_len = n;
}
void cdump_frame(void* dev_raw, void* q_raw, ID3D12GraphicsCommandList* /*cl*/,
                 ID3D12Resource* col, ID3D12Resource* mv, ID3D12Resource* dp,
                 uint32_t w, uint32_t h, uint32_t col_fmt, uint64_t seq) {
    init_state();
    auto* dev = static_cast<ID3D12Device*>(dev_raw);
    auto* q = static_cast<ID3D12CommandQueue*>(q_raw);
    if (!g_d.on || dev == nullptr || q == nullptr) { return; }
    if (g_d.dev == nullptr) { g_d.dev = dev; }
    if (g_d.emitted >= static_cast<uint64_t>(g_d.max_frames)) { return; }
    ++g_d.seen;
    if (g_d.every > 1 && ((g_d.seen - 1ull) % static_cast<uint64_t>(g_d.every)) != 0ull) { return; }
    if (col == nullptr || !ensure_arena()) { ++g_d.drops; return; }
    // ★ 2026-12-19：按槽**真实字节** dump（旧写法按 pitch*h 截断 ⇒ fr 码流槽尾部
    //   ~250 个 tile 丢失，v16 colour 文件被截）；行距按源格式 bpp 估算写入头。
    const uint32_t bpp = (col_fmt == 10u || col_fmt == 11u) ? 8u : 4u;
    const uint32_t pitch = (w * bpp + 255u) & ~255u;
    const UINT64 need = static_cast<UINT64>(pitch) * h;
    const UINT64 slot_w = col->GetDesc().Width;
    const UINT64 col_bytes = (slot_w > need) ? slot_w : need;
    if (g_d.arena_off + align512(col_bytes) > g_d.arena_size) { ++g_d.drops; return; }
    Slot* sp = take_slot();
    if (sp == nullptr) { ++g_d.drops; return; }
    Slot& s = *sp;
    if (s.alloc == nullptr) {
        if (FAILED(dev->CreateCommandAllocator(D3D12_COMMAND_LIST_TYPE_COMPUTE, IID_PPV_ARGS(&s.alloc))) ||
            FAILED(dev->CreateCommandList(0, D3D12_COMMAND_LIST_TYPE_COMPUTE, s.alloc.Get(), nullptr, IID_PPV_ARGS(&s.list))) ||
            FAILED(dev->CreateFence(0, D3D12_FENCE_FLAG_NONE, IID_PPV_ARGS(&s.fence)))) {
            s.busy.store(false); ++g_d.drops; return;
        }
        (void)s.list->Close();
        s.ev = CreateEventW(nullptr, FALSE, FALSE, nullptr);
    }
    if (FAILED(s.alloc->Reset()) || FAILED(s.list->Reset(s.alloc.Get(), nullptr))) { s.busy.store(false); ++g_d.drops; return; }
    GJob j;
    j.slot = static_cast<int>(sp - g_d.pool);
    j.seq = seq; j.w = w; j.h = h; j.col_fmt = col_fmt;
    j.col_pitch = pitch; j.col_fr = g_d.col_fr;
    j.kmv = g_d.key_mv; j.kdp = g_d.key_dp; j.kpres = g_d.key_pres;
    if (g_d.meta_len > 0u) { j.meta.assign(g_d.meta_buf, g_d.meta_buf + g_d.meta_len); }
    // colour -> VRAM arena（本地显存，copy engine，无 readback/memcpy）
    j.col_off = g_d.arena_off; j.col_bytes = col_bytes;
    s.list->CopyBufferRegion(g_d.arena.Get(), j.col_off, col, 0, col_bytes);
    g_d.arena_off += align512(col_bytes);
    if (mv != nullptr) {
        const UINT64 n = mv->GetDesc().Width;
        if (n >= 16ull && ensure_rb(s, 0, n)) { s.list->CopyBufferRegion(s.rb[0].Get(), 0, mv, 0, n); j.has_mv = true; j.mv_bytes = n; }
    }
    if (dp != nullptr) {
        const UINT64 n = dp->GetDesc().Width;
        if (n >= 16ull && ensure_rb(s, 1, n)) { s.list->CopyBufferRegion(s.rb[1].Get(), 0, dp, 0, n); j.has_dp = true; j.dp_bytes = n; }
    }
    if (FAILED(s.list->Close())) { s.busy.store(false); ++g_d.drops; return; }
    ID3D12CommandList* ls[1] = { s.list.Get() };
    q->ExecuteCommandLists(1, ls);
    ++s.fv;
    (void)q->Signal(s.fence.Get(), s.fv);
    j.fv = s.fv;
    ++g_d.emitted;
    { std::lock_guard<std::mutex> lk(g_d.gmu); g_d.gq.push_back(j); }
    g_d.gcv.notify_one();
    if ((g_d.emitted % 30ull) == 0ull) {
        std::printf("[dumpC] frames=%llu arena=%lluMB drops=%llu\n",
                    static_cast<unsigned long long>(g_d.emitted),
                    static_cast<unsigned long long>(g_d.arena_off >> 20),
                    static_cast<unsigned long long>(g_d.drops));
        std::fflush(stdout);
    }
}
void cdump_commit(ID3D12Fence*, uint64_t) {}
void cdump_begin_flush() {
    if (!g_d.on || g_d.flushed) { return; }
    g_d.flushed = true;
    // 等 drain 排空
    {
        const DWORD t0 = GetTickCount();
        for (;;) {
            bool gq_empty = false, all_idle = true;
            { std::lock_guard<std::mutex> lk(g_d.gmu); gq_empty = g_d.gq.empty(); }
            for (int k = 0; k < kPool; ++k) { if (g_d.pool[k].busy.load()) { all_idle = false; break; } }
            if (gq_empty && all_idle) { break; }
            if (GetTickCount() - t0 > 5000u) { break; }
            Sleep(10);
        }
    }
    std::vector<WJob> jobs;
    { std::lock_guard<std::mutex> lk(g_d.wmu); jobs = std::move(g_d.ram); g_d.ram.clear(); }
    const size_t n = jobs.size();
    std::printf("[dumpC] flushing %zu frames (colour from VRAM arena) ...\n", n);
    std::fflush(stdout);
    // colour 读回：自建 compute list + 4 个 readback 池 + fence
    ComPtr<ID3D12CommandAllocator> fa; ComPtr<ID3D12GraphicsCommandList> fl;
    ComPtr<ID3D12Fence> ff; HANDLE fev = nullptr; UINT64 ffv = 0;
    ComPtr<ID3D12Resource> frb[4]; UINT64 frb_bytes = 0;
    bool can_rb = false;
    if (g_d.dev != nullptr && g_d.q != nullptr && g_d.arena != nullptr) {
        if (SUCCEEDED(g_d.dev->CreateCommandAllocator(D3D12_COMMAND_LIST_TYPE_COMPUTE, IID_PPV_ARGS(&fa))) &&
            SUCCEEDED(g_d.dev->CreateCommandList(0, D3D12_COMMAND_LIST_TYPE_COMPUTE, fa.Get(), nullptr, IID_PPV_ARGS(&fl))) &&
            SUCCEEDED(g_d.dev->CreateFence(0, D3D12_FENCE_FLAG_NONE, IID_PPV_ARGS(&ff)))) {
            (void)fl->Close();
            fev = CreateEventW(nullptr, FALSE, FALSE, nullptr);
            can_rb = (fev != nullptr);
        }
    }
    int nok_total = 0, nfail_total = 0;
    for (size_t i = 0; i < n; ++i) {
        WJob& j = jobs[i];
        int nok = 0;
        // colour
        if (can_rb && j.col_bytes >= 16ull) {
            if (frb_bytes < j.col_bytes) {
                frb_bytes = j.col_bytes;
                for (int k = 0; k < 4; ++k) {
                    frb[k].Reset();
                    D3D12_HEAP_PROPERTIES hp{}; hp.Type = D3D12_HEAP_TYPE_READBACK;
                    D3D12_RESOURCE_DESC bd{};
                    bd.Dimension = D3D12_RESOURCE_DIMENSION_BUFFER;
                    bd.Width = frb_bytes; bd.Height = 1; bd.DepthOrArraySize = 1; bd.MipLevels = 1;
                    bd.Format = DXGI_FORMAT_UNKNOWN; bd.SampleDesc.Count = 1;
                    bd.Layout = D3D12_TEXTURE_LAYOUT_ROW_MAJOR;
                    (void)g_d.dev->CreateCommittedResource(&hp, D3D12_HEAP_FLAG_NONE, &bd,
                        D3D12_RESOURCE_STATE_COPY_DEST, nullptr, IID_PPV_ARGS(&frb[k]));
                }
            }
            const int r = static_cast<int>(i & 3u);
            if (frb[r] != nullptr && SUCCEEDED(fa->Reset()) && SUCCEEDED(fl->Reset(fa.Get(), nullptr))) {
                fl->CopyBufferRegion(frb[r].Get(), 0, g_d.arena.Get(), j.col_off, j.col_bytes);
                if (SUCCEEDED(fl->Close())) {
                    ID3D12CommandList* ls[1] = { fl.Get() };
                    g_d.q->ExecuteCommandLists(1, ls);
                    (void)g_d.q->Signal(ff.Get(), ++ffv);
                    if (ff->GetCompletedValue() < ffv) {
                        (void)ff->SetEventOnCompletion(ffv, fev);
                        (void)WaitForSingleObject(fev, 2000u);
                    }
                    void* p = nullptr;
                    const D3D12_RANGE rr{ 0, static_cast<SIZE_T>(j.col_bytes) };
                    if (ff->GetCompletedValue() >= ffv && SUCCEEDED(frb[r]->Map(0, &rr, &p)) && p != nullptr) {
                        char path[MAX_PATH];
                        std::snprintf(path, sizeof(path), "%s\\f%06llu_colour.raw", g_d.dir.c_str(),
                                      static_cast<unsigned long long>(j.seq));
                        FILE* f = std::fopen(path, "wb");
                        if (f == nullptr) { ++nfail_total; }
                        if (f != nullptr) {
                            uint32_t hdr[4] = { j.w, j.h, j.col_fmt, j.col_pitch };
                            std::fwrite(hdr, sizeof(hdr), 1, f);
                            std::fwrite(p, 1, static_cast<size_t>(j.col_bytes), f);
                            std::fclose(f);
                            ++nok;
                        }
                        const D3D12_RANGE wn{ 0, 0 };
                        frb[r]->Unmap(0, &wn);
                    }
                }
            }
        }
        // mv / depth（RAM）
        if (j.has_mv) {
            char path[MAX_PATH];
            std::snprintf(path, sizeof(path), "%s\\f%06llu_mv.raw", g_d.dir.c_str(),
                          static_cast<unsigned long long>(j.seq));
            if (FILE* f = std::fopen(path, "wb")) {
                const uint32_t big = static_cast<uint32_t>(j.mv_bytes);
                uint32_t hdr[4] = { big, 1u, 0u, big };
                std::fwrite(hdr, sizeof(hdr), 1, f);
                std::fwrite(j.mv.get(), 1, static_cast<size_t>(j.mv_bytes), f);
                std::fclose(f); ++nok;
            }
        }
        if (j.has_dp) {
            char path[MAX_PATH];
            std::snprintf(path, sizeof(path), "%s\\f%06llu_depth.raw", g_d.dir.c_str(),
                          static_cast<unsigned long long>(j.seq));
            if (FILE* f = std::fopen(path, "wb")) {
                const uint32_t big = static_cast<uint32_t>(j.dp_bytes);
                uint32_t hdr[4] = { big, 1u, 0u, big };
                std::fwrite(hdr, sizeof(hdr), 1, f);
                std::fwrite(j.dp.get(), 1, static_cast<size_t>(j.dp_bytes), f);
                std::fclose(f); ++nok;
            }
        }
        // ★ 2026-12-19：逐帧元数据原样落盘（XmFrameShared：camera/view_to_clip/jitter/
        //   mv_scale/near-far-vfov/flags/keys…）→ 复现台 frame.bin 重放
        if (!j.meta.empty()) {
            char fp[MAX_PATH];
            std::snprintf(fp, sizeof(fp), "%s\\f%06llu_frame.bin", g_d.dir.c_str(),
                          static_cast<unsigned long long>(j.seq));
            if (FILE* mf = std::fopen(fp, "wb")) {
                std::fwrite(j.meta.data(), 1, j.meta.size(), mf);
                std::fclose(mf);
            }
        }
        char mp[MAX_PATH];
        std::snprintf(mp, sizeof(mp), "%s\\f%06llu_meta.txt", g_d.dir.c_str(),
                      static_cast<unsigned long long>(j.seq));
        if (FILE* m = std::fopen(mp, "w")) {
            std::fprintf(m, "id %llu\nseq %llu\ncolour %ux%u fmt %u\nkeys mv=%llu dp=%llu pres=%llu\n"
                            "codec %s\nslot_bytes %llu\nvalid %d\n",
                         static_cast<unsigned long long>(j.seq), static_cast<unsigned long long>(j.seq),
                         j.w, j.h, j.col_fmt,
                         static_cast<unsigned long long>(j.kmv),
                         static_cast<unsigned long long>(j.kdp),
                         static_cast<unsigned long long>(j.kpres),
                         j.col_fr ? "fr" : "raw",
                         static_cast<unsigned long long>(j.col_bytes),
                         (nok > 0) ? 1 : 0);
            std::fclose(m);
        }
        if (nok > 0) { ++g_d.written; ++nok_total; }
        if (((i + 1) % 30) == 0) {
            std::printf("[dumpC] flush %zu/%zu written=%llu\n", i + 1, n,
                        static_cast<unsigned long long>(g_d.written));
            std::fflush(stdout);
        }
    }
    (void)nok_total;
    char fb[96];
    std::snprintf(fb, sizeof(fb), "[dumpC] flush done (ok=%d fail_open=%d)", nok_total, nfail_total);
    std::puts(fb);
    std::fflush(stdout);
}
bool cdump_busy() { return false; }
void cdump_status(uint64_t* ram_mb, uint64_t* written, uint64_t* dropped) {
    if (ram_mb) { *ram_mb = g_d.arena_off >> 20; }
    if (written) { *written = g_d.written; }
    if (dropped) { *dropped = g_d.drops; }
}
}  // namespace mgpu::host
#endif
