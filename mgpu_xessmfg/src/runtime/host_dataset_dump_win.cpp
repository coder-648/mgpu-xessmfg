// ============================================================================
//  mgpu_xessmfg / runtime / host_dataset_dump_win.cpp
//  消费端数据集 dump（MGPU_DUMP_DATASET=<dir>）：
//    - colour: 记录到 prep list（sink 纹理 -> 显存 arena buffer，256B 行距），shutdown 时读回写盘；
//    - MV/Depth: 记录到 prep list（本地纹理 -> 每槽 readback buffer），drain 线程按 prep fence
//      异步直接写盘（不占大块 RAM）；
//    - frame.bin (XmFrameShared，含 v6 sl_raw) / meta.txt：随帧异步写盘。
//  支持 MGPU_DUMP_DELAY_MS（延迟开始，先让游戏进入运动状态）、MGPU_DUMP_ARENA_MB、
//  MGPU_DUMP_FRAMES、MGPU_DUMP_EVERY。
// ============================================================================
#ifndef NOMINMAX
#define NOMINMAX
#endif
#include "mgpu/runtime/dataset_dump.h"
#include "mgpu/transport/xm_protocol.h"   // v6: meta 里带 sl_raw（原始 SL Constants/tag）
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
#include <memory>
#include <mutex>
#include <string>
#include <thread>
#include <vector>
using Microsoft::WRL::ComPtr;
namespace mgpu::host {
namespace {
constexpr int kPool = 32;
struct Slot {
    ComPtr<ID3D12Resource> rb[2];   // 0=mv 1=depth（READBACK）
    UINT64 rb_bytes[2] = { 0, 0 };
    std::atomic<bool> busy{ false };
};
struct GJob {
    int slot = -1;
    uint64_t seq = 0;
    uint32_t w = 0, h = 0, col_fmt = 0, col_pitch = 0;
    bool col_fr = false;
    UINT64 col_off = 0, col_bytes = 0;
    bool has_mv = false, has_dp = false;
    uint32_t mv_w = 0, mv_h = 0, mv_fmt = 0, mv_pitch = 0;
    uint32_t dp_w = 0, dp_h = 0, dp_fmt = 0, dp_pitch = 0;
    UINT64 mv_bytes = 0, dp_bytes = 0;
    uint64_t kmv = 0, kdp = 0, kpres = 0;
    std::vector<uint8_t> meta;
    ID3D12Fence* fence = nullptr;
    uint64_t fence_val = 0;
};
struct WJob {
    uint64_t seq = 0; uint64_t kmv = 0, kdp = 0, kpres = 0;
    uint32_t w = 0, h = 0, col_fmt = 0, col_pitch = 0;
    bool col_fr = false;
    UINT64 col_off = 0, col_bytes = 0;
    bool has_mv = false, has_dp = false;
    uint32_t mv_w = 0, mv_h = 0, mv_fmt = 0, mv_pitch = 0, dp_w = 0, dp_h = 0, dp_fmt = 0, dp_pitch = 0;
    UINT64 mv_bytes = 0, dp_bytes = 0;
    std::unique_ptr<uint8_t[]> mv, dp;
};
struct State {
    bool inited = false, on = false;
    std::string dir;
    int max_frames = 150, every = 1;
    uint64_t delay_ms = 0;
    uint64_t first_ms = 0;
    uint64_t seen = 0, emitted = 0, written = 0, drops = 0;
    uint64_t arena_size = 5040ull << 20;
    ID3D12Device* dev = nullptr;
    ID3D12CommandQueue* q = nullptr;
    ComPtr<ID3D12Resource> arena;
    UINT64 arena_off = 0;
    uint64_t key_mv = 0, key_dp = 0, key_pres = 0;
    bool col_fr = false;
    uint8_t meta_buf[2048] = {};
    uint32_t meta_len = 0;
    Slot pool[kPool];
    int rr = 0;
    bool pend_valid = false;
    GJob pend;
    std::mutex gmu; std::condition_variable gcv; std::deque<GJob> gq;
    std::mutex wmu; std::vector<WJob> ram;
    bool flushed = false;
};
State g_d{};
uint64_t align512(uint64_t v) { return (v + 511ull) & ~511ull; }
uint32_t align256u(uint32_t v) { return (v + 255u) & ~255u; }
uint32_t bpp_of(uint32_t fmt) {
    switch (fmt) {
        case 10u: case 11u: return 8u;   // R16G16B16A16_FLOAT/UNORM
        case 87u: case 88u: return 8u;   // B8G8R8A8_UNORM etc
        default: return 4u;
    }
}

void write_aux_file(const char* suffix, uint32_t w, uint32_t h, uint32_t fmt, uint32_t pitch,
                    const void* data, size_t bytes, uint64_t seq, int* nok, int* nfail) {
    char path[MAX_PATH];
    std::snprintf(path, sizeof(path), "%s\\f%06llu_%s", g_d.dir.c_str(),
                  static_cast<unsigned long long>(seq), suffix);
    FILE* f = std::fopen(path, "wb");
    if (f == nullptr) { ++(*nfail); return; }
    const uint32_t hdr[4] = { w, h, fmt, pitch };
    std::fwrite(hdr, sizeof(hdr), 1, f);
    std::fwrite(data, 1, bytes, f);
    std::fclose(f);
    ++(*nok);
}

void write_meta_files(const GJob& j) {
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
                        "codec %s\nslot_bytes %llu\nmv %ux%u fmt %u pitch %u\ndepth %ux%u fmt %u pitch %u\n",
                     static_cast<unsigned long long>(j.seq), static_cast<unsigned long long>(j.seq),
                     j.w, j.h, j.col_fmt,
                     static_cast<unsigned long long>(j.kmv),
                     static_cast<unsigned long long>(j.kdp),
                     static_cast<unsigned long long>(j.kpres),
                     j.col_fr ? "fr" : "raw",
                     static_cast<unsigned long long>(j.col_bytes),
                     j.mv_w, j.mv_h, j.mv_fmt, j.mv_pitch,
                     j.dp_w, j.dp_h, j.dp_fmt, j.dp_pitch);
        if (j.meta.size() >= sizeof(mgpu::fg::xm::XmFrameShared)) {
            mgpu::fg::xm::XmFrameShared fm{};
            std::memcpy(&fm, j.meta.data(), sizeof(fm));
            const auto& sr = fm.sl_raw;
            std::fprintf(m,
                "sl_raw valid=%u seq=%u engine=%d structVer=%u tagmask=0x%X tagframe=%u\n"
                "sl_raw_mv logical=%ux%u res=%ux%u | depth logical=%ux%u res=%ux%u\n"
                "sl_raw_hudless logical=%ux%u res=%ux%u | colour logical=%ux%u res=%ux%u\n"
                "sl_raw_const near=%.6f far=%.3f fov=%.5f aspect=%.5f mvec=%.6f/%.6f jit=%.4f/%.4f\n"
                "sl_raw_bool inv=%u camMotion=%u mv3d=%u reset=%u ortho=%u dilated=%u jittered=%u\n",
                sr.valid, sr.seq, sr.engine, sr.sl_struct_version, sr.tag_mask, sr.tag_frame_id,
                sr.mvs_logical_w, sr.mvs_logical_h, sr.mvs_res_w, sr.mvs_res_h,
                sr.depth_logical_w, sr.depth_logical_h, sr.depth_res_w, sr.depth_res_h,
                sr.hudless_logical_w, sr.hudless_logical_h, sr.hudless_res_w, sr.hudless_res_h,
                sr.colour_logical_w, sr.colour_logical_h, sr.colour_res_w, sr.colour_res_h,
                static_cast<double>(sr.camera_near), static_cast<double>(sr.camera_far),
                static_cast<double>(sr.camera_fov), static_cast<double>(sr.camera_aspect),
                static_cast<double>(sr.mvec_scale_x), static_cast<double>(sr.mvec_scale_y),
                static_cast<double>(sr.jitter_x), static_cast<double>(sr.jitter_y),
                sr.depth_inverted, sr.camera_motion_included, sr.motion_vectors_3d,
                sr.reset, sr.orthographic, sr.mv_dilated, sr.mv_jittered);
        }
        std::fclose(m);
    }
}

void drain_loop() {
    HANDLE ev = CreateEventW(nullptr, FALSE, FALSE, nullptr);
    for (;;) {
        GJob j;
        {
            std::unique_lock<std::mutex> lk(g_d.gmu);
            g_d.gcv.wait(lk, [] { return !g_d.gq.empty(); });
            j = std::move(g_d.gq.front()); g_d.gq.pop_front();
        }
        Slot& s = g_d.pool[j.slot];
        if (j.fence != nullptr && j.fence_val != 0ull && ev != nullptr) {
            if (j.fence->GetCompletedValue() < j.fence_val) {
                (void)j.fence->SetEventOnCompletion(j.fence_val, ev);
                (void)WaitForSingleObject(ev, 2000u);
            }
        }
        WJob w;
        w.seq = j.seq; w.kmv = j.kmv; w.kdp = j.kdp; w.kpres = j.kpres;
        w.w = j.w; w.h = j.h; w.col_fmt = j.col_fmt; w.col_pitch = j.col_pitch;
        w.col_fr = j.col_fr; w.col_off = j.col_off; w.col_bytes = j.col_bytes;
        w.mv_w = j.mv_w; w.mv_h = j.mv_h; w.mv_fmt = j.mv_fmt; w.mv_pitch = j.mv_pitch;
        w.dp_w = j.dp_w; w.dp_h = j.dp_h; w.dp_fmt = j.dp_fmt; w.dp_pitch = j.dp_pitch;
        w.mv_bytes = j.mv_bytes; w.dp_bytes = j.dp_bytes;
        // MV/DP 两路 readback 并行拷进 RAM（flush 时统一写盘，避免采集期被磁盘带宽卡住）
        auto copy_one = [&](int k, bool has, UINT64 bytes, std::unique_ptr<uint8_t[]>& dst,
                            bool& has_out) {
            if (!has || s.rb[k] == nullptr || bytes == 0ull) { has_out = false; return; }
            std::unique_ptr<uint8_t[]> buf(new uint8_t[static_cast<size_t>(bytes)]);
            void* p = nullptr;
            const D3D12_RANGE rr{ 0, static_cast<SIZE_T>(bytes) };
            if (SUCCEEDED(s.rb[k]->Map(0, &rr, &p)) && p != nullptr) {
                if (std::getenv("MGPU_DUMP_SAMPLE") != nullptr) {
                    static int shown = 0;
                    if (shown < 4) {
                        ++shown;
                        const unsigned char* q = static_cast<const unsigned char*>(p);
                        std::printf("[dumpC] sample k=%d seq=%llu bytes=%llu head=%02x%02x%02x%02x %02x%02x%02x%02x "
                                    "%02x%02x%02x%02x %02x%02x%02x%02x\\n",
                                    k, static_cast<unsigned long long>(j.seq),
                                    static_cast<unsigned long long>(bytes),
                                    q[0],q[1],q[2],q[3],q[4],q[5],q[6],q[7],
                                    q[8],q[9],q[10],q[11],q[12],q[13],q[14],q[15]);
                        std::fflush(stdout);
                    }
                }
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
        w.has_mv = ok_mv; w.has_dp = ok_dp;
        write_meta_files(j);
        s.busy.store(false);
        {
            std::lock_guard<std::mutex> lk(g_d.wmu);
            g_d.ram.push_back(std::move(w));
        }
        if ((j.seq % 30ull) == 0ull) {
            std::printf("[dumpC] wrote frame seq=%llu (emitted=%llu drops=%llu)\n",
                        static_cast<unsigned long long>(j.seq),
                        static_cast<unsigned long long>(g_d.emitted),
                        static_cast<unsigned long long>(g_d.drops));
            std::fflush(stdout);
        }
    }
}

void init_state() {
    if (g_d.inited) { return; }
    g_d.inited = true;
    const char* e = std::getenv("MGPU_DUMP_DATASET");
    if (e == nullptr || e[0] == '\0') { return; }
    g_d.dir = e;
    (void)CreateDirectoryA(g_d.dir.c_str(), nullptr);
    if (const char* n = std::getenv("MGPU_DUMP_FRAMES")) { const int v = std::atoi(n); if (v > 0) { g_d.max_frames = v; } }
    if (const char* n = std::getenv("MGPU_DUMP_EVERY")) { const int v = std::atoi(n); if (v >= 1 && v <= 10) { g_d.every = v; } }
    if (const char* n = std::getenv("MGPU_DUMP_ARENA_MB")) { const int v = std::atoi(n); if (v >= 256 && v <= 11000) { g_d.arena_size = static_cast<uint64_t>(v) << 20; } }
    if (const char* n = std::getenv("MGPU_DUMP_DELAY_MS")) { const int v = std::atoi(n); if (v >= 0 && v <= 600000) { g_d.delay_ms = static_cast<uint64_t>(v); } }
    g_d.on = true;
    g_d.ram.reserve(static_cast<size_t>(g_d.max_frames) + 8u);
    std::thread(drain_loop).detach();
    std::printf("[dumpC] consumer dump ON (VRAM arena %lluMB, mv/dp async disk) dir=%s max=%d delay=%llums\n",
                static_cast<unsigned long long>(g_d.arena_size >> 20), g_d.dir.c_str(), g_d.max_frames,
                static_cast<unsigned long long>(g_d.delay_ms));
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
        if (!s.busy.load()) {
            s.busy.store(true);
            g_d.rr = (g_d.rr + k + 1) % kPool;
            return &s;
        }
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
void barrier(ID3D12GraphicsCommandList* cl, ID3D12Resource* r,
             D3D12_RESOURCE_STATES a, D3D12_RESOURCE_STATES b) {
    if (cl == nullptr || r == nullptr || a == b) { return; }
    D3D12_RESOURCE_BARRIER t{};
    t.Type = D3D12_RESOURCE_BARRIER_TYPE_TRANSITION;
    t.Transition.pResource = r;
    t.Transition.Subresource = D3D12_RESOURCE_BARRIER_ALL_SUBRESOURCES;
    t.Transition.StateBefore = a; t.Transition.StateAfter = b;
    cl->ResourceBarrier(1, &t);
}
// texture -> buffer(placed footprint) 拷贝；buf_off 必须 512 对齐；tex_src_state 为读前状态。
bool copy_tex_to_buf(ID3D12GraphicsCommandList* cl, ID3D12Resource* tex, ID3D12Resource* buf,
                     UINT64 buf_off, uint32_t w, uint32_t h, DXGI_FORMAT fmt, uint32_t pitch,
                     D3D12_RESOURCE_STATES tex_state) {
    if (cl == nullptr || tex == nullptr || buf == nullptr) { return false; }
    barrier(cl, tex, tex_state, D3D12_RESOURCE_STATE_COPY_SOURCE);
    D3D12_TEXTURE_COPY_LOCATION d{};
    d.pResource = buf; d.Type = D3D12_TEXTURE_COPY_TYPE_PLACED_FOOTPRINT;
    d.PlacedFootprint.Offset = buf_off;
    d.PlacedFootprint.Footprint.Format = fmt;
    d.PlacedFootprint.Footprint.Width = w;
    d.PlacedFootprint.Footprint.Height = h;
    d.PlacedFootprint.Footprint.Depth = 1;
    d.PlacedFootprint.Footprint.RowPitch = pitch;
    D3D12_TEXTURE_COPY_LOCATION s{};
    s.pResource = tex; s.Type = D3D12_TEXTURE_COPY_TYPE_SUBRESOURCE_INDEX; s.SubresourceIndex = 0;
    cl->CopyTextureRegion(&d, 0, 0, 0, &s, nullptr);
    barrier(cl, tex, D3D12_RESOURCE_STATE_COPY_SOURCE, tex_state);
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
void cdump_frame(void* dev_raw, void* q_raw, ID3D12GraphicsCommandList* cl,
                 ID3D12Resource* col, ID3D12Resource* mv, ID3D12Resource* dp,
                 uint32_t w, uint32_t h, uint32_t col_fmt, uint64_t seq) {
    init_state();
    auto* dev = static_cast<ID3D12Device*>(dev_raw);
    auto* q = static_cast<ID3D12CommandQueue*>(q_raw);
    if (!g_d.on || dev == nullptr || q == nullptr || cl == nullptr) { return; }
    if (g_d.dev == nullptr) { g_d.dev = dev; }
    if (g_d.q == nullptr) { g_d.q = q; }
    if (g_d.emitted >= static_cast<uint64_t>(g_d.max_frames)) { return; }
    if (g_d.delay_ms > 0ull) {
        const uint64_t now = static_cast<uint64_t>(GetTickCount64());
        if (g_d.first_ms == 0ull) { g_d.first_ms = now; }
        if (now - g_d.first_ms < g_d.delay_ms) {
            static uint64_t s_told = 0ull;
            if (now / 1000ull != s_told) {
                s_told = now / 1000ull;
                std::printf("[dumpC] delay: %.1f/%.1fs (waiting before capture)\n",
                            static_cast<double>(now - g_d.first_ms) / 1000.0,
                            static_cast<double>(g_d.delay_ms) / 1000.0);
                std::fflush(stdout);
            }
            return;
        }
    }
    ++g_d.seen;
    if (g_d.every > 1 && ((g_d.seen - 1ull) % static_cast<uint64_t>(g_d.every)) != 0ull) { return; }
    if (col == nullptr || !ensure_arena()) { ++g_d.drops; return; }
    const uint32_t bpp = bpp_of(col_fmt);
    const uint32_t col_pitch = align256u(w * bpp);
    const UINT64 col_bytes = static_cast<UINT64>(col_pitch) * h;
    if (g_d.arena_off + align512(col_bytes) > g_d.arena_size) { ++g_d.drops; return; }
    Slot* sp = take_slot();
    if (sp == nullptr) { ++g_d.drops; return; }
    Slot& s = *sp;
    GJob j;
    j.slot = static_cast<int>(sp - g_d.pool);
    j.seq = seq; j.w = w; j.h = h; j.col_fmt = col_fmt; j.col_pitch = col_pitch;
    j.col_fr = g_d.col_fr; j.col_off = g_d.arena_off; j.col_bytes = col_bytes;
    j.kmv = g_d.key_mv; j.kdp = g_d.key_dp; j.kpres = g_d.key_pres;
    if (g_d.meta_len > 0u) { j.meta.assign(g_d.meta_buf, g_d.meta_buf + g_d.meta_len); }
    // ---- colour -> VRAM arena（texture -> buffer placed footprint / buffer direct） ----
    const D3D12_RESOURCE_DESC cd = col->GetDesc();
    bool ok = true;
    if (cd.Dimension == D3D12_RESOURCE_DIMENSION_TEXTURE2D) {
        ok = copy_tex_to_buf(cl, col, g_d.arena.Get(), j.col_off, w, h,
                             static_cast<DXGI_FORMAT>(col_fmt), col_pitch,
                             D3D12_RESOURCE_STATE_COMMON);
    } else {
        cl->CopyBufferRegion(g_d.arena.Get(), j.col_off, col, 0, col_bytes);
    }
    // ---- MV / Depth -> readback buffers（drain 线程写盘） ----
    auto setup_aux = [&](ID3D12Resource* r, int k, uint32_t& aw, uint32_t& ah, uint32_t& afmt,
                         uint32_t& apitch, UINT64& abytes, bool& has) {
        has = false;
        if (r == nullptr) { return; }
        const D3D12_RESOURCE_DESC d = r->GetDesc();
        if (d.Dimension == D3D12_RESOURCE_DIMENSION_TEXTURE2D) {
            aw = static_cast<uint32_t>(d.Width); ah = d.Height;
            afmt = static_cast<uint32_t>(d.Format);
            apitch = align256u(aw * 4u);
            abytes = static_cast<UINT64>(apitch) * ah;
            if (!ensure_rb(s, k, abytes)) { ok = false; return; }
            if (!copy_tex_to_buf(cl, r, s.rb[k].Get(), 0, aw, ah,
                                 static_cast<DXGI_FORMAT>(afmt), apitch,
                                 D3D12_RESOURCE_STATE_NON_PIXEL_SHADER_RESOURCE)) { ok = false; return; }
        } else {
            aw = w; ah = h; afmt = 0u;
            apitch = align256u(w * 4u);
            abytes = static_cast<UINT64>(apitch) * h;
            if (!ensure_rb(s, k, abytes)) { ok = false; return; }
            cl->CopyBufferRegion(s.rb[k].Get(), 0, r, 0, abytes);
        }
        has = true;
    };
    setup_aux(mv, 0, j.mv_w, j.mv_h, j.mv_fmt, j.mv_pitch, j.mv_bytes, j.has_mv);
    setup_aux(dp, 1, j.dp_w, j.dp_h, j.dp_fmt, j.dp_pitch, j.dp_bytes, j.has_dp);
    if (!ok) {
        s.busy.store(false); ++g_d.drops; return;
    }
    g_d.arena_off += align512(col_bytes);
    ++g_d.emitted;
    g_d.pend = std::move(j);
    g_d.pend_valid = true;
    if ((g_d.emitted % 30ull) == 0ull) {
        std::printf("[dumpC] emitted=%llu arena=%lluMB drops=%llu\n",
                    static_cast<unsigned long long>(g_d.emitted),
                    static_cast<unsigned long long>(g_d.arena_off >> 20),
                    static_cast<unsigned long long>(g_d.drops));
        std::fflush(stdout);
    }
}
void cdump_commit(ID3D12Fence* fence, uint64_t val) {
    if (!g_d.on || !g_d.pend_valid) { return; }
    g_d.pend_valid = false;
    GJob j = std::move(g_d.pend);
    j.fence = fence; j.fence_val = val;
    {
        std::lock_guard<std::mutex> lk(g_d.gmu);
        g_d.gq.push_back(std::move(j));
    }
    g_d.gcv.notify_one();
}
void cdump_begin_flush() {
    if (!g_d.on || g_d.flushed) { return; }
    g_d.flushed = true;
    // 等 drain 排空（mv/dp/frame/meta 已在 drain 写盘）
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
    std::printf("[dumpC] flushing %zu colour frames (VRAM arena) ...\n", n);
    std::fflush(stdout);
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
    bool arena_src = false;
    for (size_t i = 0; i < n; ++i) {
        WJob& j = jobs[i];
        if (!(can_rb && j.col_bytes >= 16ull)) { continue; }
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
        if (frb[r] == nullptr || FAILED(fa->Reset()) || FAILED(fl->Reset(fa.Get(), nullptr))) {
            ++nfail_total; continue;
        }
        if (!arena_src) {
            barrier(fl.Get(), g_d.arena.Get(), D3D12_RESOURCE_STATE_COPY_DEST,
                    D3D12_RESOURCE_STATE_COPY_SOURCE);
            arena_src = true;
        }
        fl->CopyBufferRegion(frb[r].Get(), 0, g_d.arena.Get(), j.col_off, j.col_bytes);
        if (FAILED(fl->Close())) { ++nfail_total; continue; }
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
            int nok = 0, nfail = 0;
            write_aux_file("colour.raw", j.w, j.h, j.col_fmt, j.col_pitch, p,
                           static_cast<size_t>(j.col_bytes), j.seq, &nok, &nfail);
            nok_total += nok; nfail_total += nfail;
            const D3D12_RANGE wn{ 0, 0 };
            frb[r]->Unmap(0, &wn);
        } else {
            ++nfail_total;
        }
        // mv / depth（RAM，flush 统一写盘）
        {
            int nok2 = 0, nfail2 = 0;
            if (j.has_mv && j.mv != nullptr && j.mv_bytes > 0ull) {
                write_aux_file("mv.raw", j.mv_w, j.mv_h, j.mv_fmt, j.mv_pitch, j.mv.get(),
                               static_cast<size_t>(j.mv_bytes), j.seq, &nok2, &nfail2);
            }
            if (j.has_dp && j.dp != nullptr && j.dp_bytes > 0ull) {
                write_aux_file("depth.raw", j.dp_w, j.dp_h, j.dp_fmt, j.dp_pitch, j.dp.get(),
                               static_cast<size_t>(j.dp_bytes), j.seq, &nok2, &nfail2);
            }
            nok_total += nok2; nfail_total += nfail2;
        }
        if (((i + 1) % 30) == 0) {
            std::printf("[dumpC] flush %zu/%zu written=%d\n", i + 1, n, nok_total);
            std::fflush(stdout);
        }
    }
    g_d.written += static_cast<uint64_t>(nok_total);
    std::printf("[dumpC] flush done (colour ok=%d fail=%d written_total=%llu)\n",
                nok_total, nfail_total, static_cast<unsigned long long>(g_d.written));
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
