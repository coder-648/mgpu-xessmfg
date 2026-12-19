// ============================================================================
//  tools/fr_decode_dataset_win.cpp
//
//  **离线解码 consumer 侧 dump 数据集**（2026-12-19 v16 等）：
//    fNNNNNN_{colour,mv,depth}.raw 是共享槽原样字节（16B 头 {w,h,fmt,pitch}
//    + 整槽 fr 无损码流）；本工具在本地 GPU 上用**出货的同一份 fr_codec**
//    （fr_codec_bridge_win.h: fr_decode_colour / fr_decode）逐帧解码，
//    readback 后写成 RAW 数据集（16B 头 {w,h,fmt,pitch} + 像素/浮点数据），
//    供离线逐帧对比 / 复现台注入。
//
//  用法（exe 放 bin 目录：需要同目录 fr_codec.hlsl + shaders\*.cso）：
//    fr_decode_dataset.exe --in D:\mgpu_dataset\20261219_r10_v16 ^
//                          --out D:\mgpu_dataset\20261219_r10_v16_raw
//        [--only colour,mv,depth] [--from A --to B] [--max N]
//        [--mv-w 3840 --mv-h 2160] [--dp-w 3840 --dp-h 2160]
//        [--adapter N]      (-1 = 自动：显存最大的硬件适配器)
//
//  说明：
//    · colour 输出 R10G10B10A2_UNORM（fmt 24），MV 输出 R16G16_FLOAT（fmt 34），
//      depth 输出 R32_FLOAT（fmt 41）；行距 align256(w*4)；
//    · 源槽字节数 < 解码所需（tiles*258*4）时尾部零填充并计数提示
//      （v16 colour dump 曾按 pitch*h 截断，见 dump 修复）；
//    · 输出目录自动创建；每帧写 fNNNNNN_<stream>.raw + 复制原 meta +
//      汇总 decode_meta.txt。
// ============================================================================
#ifndef NOMINMAX
#define NOMINMAX
#endif
#include <windows.h>
#include <d3d12.h>
#include <dxgi1_6.h>
#include <wrl/client.h>

#include <algorithm>
#include <cstdint>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <string>
#include <vector>

#include "mgpu/fg/fr_codec_bridge_win.h"   // fr_ready / fr_decode_colour / fr_decode

using Microsoft::WRL::ComPtr;

namespace {

// ---------------------------------------------------------------- 参数
struct Args {
    std::string in, out;
    bool do_col = true, do_mv = true, do_dp = true;
    uint32_t col_w = 0, col_h = 0;      // 0 = 从 colour 文件头读
    uint32_t mv_w = 0, mv_h = 0;        // 0 = 用 colour 尺寸
    uint32_t dp_w = 0, dp_h = 0;
    uint64_t from = 0, to = ~0ull;
    uint32_t max_frames = 0;            // 0 = 全部
    int adapter = -1;
};

uint32_t Align256(uint32_t v) { return (v + 255u) & ~255u; }
uint64_t Align64k(uint64_t v) { return (v + 65535ull) & ~65535ull; }

bool ReadFileAll(const std::string& path, std::vector<uint8_t>& out) {
    FILE* f = std::fopen(path.c_str(), "rb");
    if (f == nullptr) { return false; }
    std::fseek(f, 0, SEEK_END);
    const long n = std::ftell(f);
    std::fseek(f, 0, SEEK_SET);
    if (n <= 0) { std::fclose(f); return false; }
    out.resize(static_cast<size_t>(n));
    const size_t got = std::fread(out.data(), 1, out.size(), f);
    std::fclose(f);
    return got == out.size();
}

bool WriteFileAll(const std::string& path, const void* p, size_t n) {
    FILE* f = std::fopen(path.c_str(), "wb");
    if (f == nullptr) { return false; }
    const size_t put = std::fwrite(p, 1, n, f);
    std::fclose(f);
    return put == n;
}

uint64_t Fnv64(const uint8_t* p, size_t n) {
    uint64_t h = 1469598103934665603ull;
    for (size_t i = 0; i < n; ++i) { h ^= p[i]; h *= 1099511628211ull; }
    return h;
}

std::string FrameBase(uint64_t seq, bool pad6) {
    char b[32]{};
    if (pad6) { std::snprintf(b, sizeof(b), "f%06llu", static_cast<unsigned long long>(seq)); }
    else      { std::snprintf(b, sizeof(b), "f%03llu", static_cast<unsigned long long>(seq)); }
    return std::string(b);
}

bool FileExists(const std::string& p) {
    return GetFileAttributesA(p.c_str()) != INVALID_FILE_ATTRIBUTES;
}

// 同 seq 的文件：优先 6 位补零，其次 3 位（旧 ds 命名）。
std::string FindFrameFile(const std::string& dir, uint64_t seq, const char* suffix) {
    for (int pad6 = 1; pad6 >= 0; --pad6) {
        const std::string p = dir + "\\" + FrameBase(seq, pad6 != 0) + "_" + suffix;
        if (FileExists(p)) { return p; }
    }
    return std::string();
}

std::string ReadMetaKeys(const std::string& dir, uint64_t seq) {
    const std::string mp = FindFrameFile(dir, seq, "meta.txt");
    if (mp.empty()) { return std::string(); }
    std::vector<uint8_t> raw;
    if (!ReadFileAll(mp, raw)) { return std::string(); }
    const std::string s(raw.begin(), raw.end());
    const size_t p = s.find("keys ");
    if (p == std::string::npos) { return std::string(); }
    const size_t e = s.find('\n', p);
    std::string line = s.substr(p, (e == std::string::npos) ? std::string::npos : (e - p));
    while (!line.empty() && (line.back() == '\r' || line.back() == '\n' || line.back() == ' ')) {
        line.pop_back();
    }
    return line;
}


bool ListFrames(const std::string& dir, std::vector<uint64_t>& seqs) {
    const char* pats[2] = { "\\f*_colour.raw", "\\f*_meta.txt" };
    HANDLE h = INVALID_HANDLE_VALUE;
    for (int k = 0; k < 2 && h == INVALID_HANDLE_VALUE; ++k) {
        const std::string pat = dir + pats[k];
        WIN32_FIND_DATAA fd{};
        h = FindFirstFileA(pat.c_str(), &fd);
        if (h == INVALID_HANDLE_VALUE) { continue; }
        do {
            const std::string nm(fd.cFileName);
            if (nm.size() < 2 || nm[0] != 'f') { continue; }
            uint64_t v = 0ull; size_t i = 1; bool any = false;
            while (i < nm.size() && nm[i] >= '0' && nm[i] <= '9') {
                v = v * 10ull + static_cast<uint64_t>(nm[i] - '0');
                ++i; any = true;
            }
            if (any) { seqs.push_back(v); }
        } while (FindNextFileA(h, &fd));
        FindClose(h);
    }
    std::sort(seqs.begin(), seqs.end());
    seqs.erase(std::unique(seqs.begin(), seqs.end()), seqs.end());
    return !seqs.empty();
}

// ---------------------------------------------------------------- D3D12
bool PickAdapter(ComPtr<IDXGIFactory4>& fac, int want, ComPtr<IDXGIAdapter1>& out) {
    if (FAILED(CreateDXGIFactory1(IID_PPV_ARGS(&fac)))) { return false; }
    ComPtr<IDXGIAdapter1> best;
    SIZE_T best_vram = 0;
    int idx = 0;
    for (;;) {
        ComPtr<IDXGIAdapter1> ad;
        if (fac->EnumAdapters1(static_cast<UINT>(idx), &ad) == DXGI_ERROR_NOT_FOUND) { break; }
        DXGI_ADAPTER_DESC1 d{};
        if (SUCCEEDED(ad->GetDesc1(&d))) {
            char nm[256]{};
            WideCharToMultiByte(CP_UTF8, 0, d.Description, -1, nm, sizeof(nm), nullptr, nullptr);
            const bool soft = (d.Flags & DXGI_ADAPTER_FLAG_SOFTWARE) != 0u;
            std::printf("[adp] #%d %s  vram=%lluMB%s\n", idx, nm,
                        static_cast<unsigned long long>(d.DedicatedVideoMemory >> 20),
                        soft ? " (software)" : "");
            if (!soft && want < 0 && d.DedicatedVideoMemory >= best_vram) {
                best = ad; best_vram = d.DedicatedVideoMemory;
            }
        }
        ++idx;
    }
    if (want >= 0) {
        best.Reset();
        ComPtr<IDXGIAdapter1> ad;
        if (SUCCEEDED(fac->EnumAdapters1(static_cast<UINT>(want), &ad))) { best = ad; }
    }
    if (best == nullptr) { return false; }
    out = best;
    return true;
}

ComPtr<ID3D12Resource> MakeBuf(ID3D12Device* dev, uint64_t bytes, D3D12_HEAP_TYPE heap,
                               D3D12_RESOURCE_STATES st, D3D12_RESOURCE_FLAGS flags) {
    D3D12_HEAP_PROPERTIES hp{};
    hp.Type = heap;
    D3D12_RESOURCE_DESC d{};
    d.Dimension = D3D12_RESOURCE_DIMENSION_BUFFER;
    d.Width = bytes; d.Height = 1; d.DepthOrArraySize = 1; d.MipLevels = 1;
    d.Format = DXGI_FORMAT_UNKNOWN; d.SampleDesc.Count = 1;
    d.Layout = D3D12_TEXTURE_LAYOUT_ROW_MAJOR;
    d.Flags = flags;
    ComPtr<ID3D12Resource> r;
    if (FAILED(dev->CreateCommittedResource(&hp, D3D12_HEAP_FLAG_NONE, &d, st, nullptr,
                                            IID_PPV_ARGS(&r)))) {
        return nullptr;
    }
    return r;
}

ComPtr<ID3D12Resource> MakeTex(ID3D12Device* dev, uint32_t w, uint32_t h, DXGI_FORMAT fmt,
                               D3D12_RESOURCE_STATES st, D3D12_RESOURCE_FLAGS flags) {
    D3D12_HEAP_PROPERTIES hp{};
    hp.Type = D3D12_HEAP_TYPE_DEFAULT;
    D3D12_RESOURCE_DESC d{};
    d.Dimension = D3D12_RESOURCE_DIMENSION_TEXTURE2D;
    d.Width = w; d.Height = h; d.DepthOrArraySize = 1; d.MipLevels = 1;
    d.Format = fmt; d.SampleDesc.Count = 1;
    d.Layout = D3D12_TEXTURE_LAYOUT_UNKNOWN;
    d.Flags = flags;
    ComPtr<ID3D12Resource> r;
    if (FAILED(dev->CreateCommittedResource(&hp, D3D12_HEAP_FLAG_NONE, &d, st, nullptr,
                                            IID_PPV_ARGS(&r)))) {
        return nullptr;
    }
    return r;
}

void Bar(ID3D12GraphicsCommandList* l, ID3D12Resource* r,
         D3D12_RESOURCE_STATES a, D3D12_RESOURCE_STATES b) {
    if (r == nullptr || a == b) { return; }
    D3D12_RESOURCE_BARRIER t{};
    t.Type = D3D12_RESOURCE_BARRIER_TYPE_TRANSITION;
    t.Transition.pResource = r;
    t.Transition.Subresource = D3D12_RESOURCE_BARRIER_ALL_SUBRESOURCES;
    t.Transition.StateBefore = a;
    t.Transition.StateAfter = b;
    l->ResourceBarrier(1, &t);
}

// ---------------------------------------------------------------- 单条流的资源/解码
// fr 线格式：每 tile 32x8、槽内步长 258 words（fr_codec_win.h kSlotWords）。
struct Stream {
    const char* name = "";
    const char* suffix = "";
    DXGI_FORMAT fmt = DXGI_FORMAT_UNKNOWN;
    uint32_t w = 0, h = 0, row_pitch = 0;
    uint64_t slot_bytes = 0;
    int pad_count = 0;
    ComPtr<ID3D12Resource> slot;   // DEFAULT buffer：共享槽原样字节（SRV raw 输入）
    ComPtr<ID3D12Resource> up;     // UPLOAD buffer：每帧槽字节上传
    ComPtr<ID3D12Resource> dst;    // 解码目标纹理（UAV）
    ComPtr<ID3D12Resource> rb;     // READBACK buffer：解码结果
};

uint64_t FrNeedBytes(uint32_t w, uint32_t h) {
    const uint64_t tiles = static_cast<uint64_t>((w + 31u) / 32u) *
                           static_cast<uint64_t>((h + 7u) / 8u);
    return tiles * 258ull * 4ull;
}

bool EnsureStream(ID3D12Device* dev, Stream& s, uint32_t w, uint32_t h,
                  DXGI_FORMAT fmt, uint64_t payload_bytes) {
    const uint64_t need = FrNeedBytes(w, h);
    const uint64_t slot_bytes = Align64k((payload_bytes > need) ? payload_bytes : need);
    if (s.slot != nullptr && s.w == w && s.h == h && s.fmt == fmt &&
        s.slot_bytes >= slot_bytes) {
        return true;
    }
    s.slot.Reset(); s.up.Reset(); s.dst.Reset(); s.rb.Reset();
    s.w = w; s.h = h; s.fmt = fmt;
    s.row_pitch = Align256(w * 4u);
    s.slot_bytes = slot_bytes;
    s.slot = MakeBuf(dev, slot_bytes, D3D12_HEAP_TYPE_DEFAULT,
                     D3D12_RESOURCE_STATE_COMMON, D3D12_RESOURCE_FLAG_NONE);
    s.up = MakeBuf(dev, slot_bytes, D3D12_HEAP_TYPE_UPLOAD,
                   D3D12_RESOURCE_STATE_GENERIC_READ, D3D12_RESOURCE_FLAG_NONE);
    s.dst = MakeTex(dev, w, h, fmt, D3D12_RESOURCE_STATE_COMMON,
                    D3D12_RESOURCE_FLAG_ALLOW_UNORDERED_ACCESS);
    s.rb = MakeBuf(dev, static_cast<uint64_t>(s.row_pitch) * h, D3D12_HEAP_TYPE_READBACK,
                   D3D12_RESOURCE_STATE_COPY_DEST, D3D12_RESOURCE_FLAG_NONE);
    if (s.slot == nullptr || s.up == nullptr || s.dst == nullptr || s.rb == nullptr) {
        std::printf("[dec] %s: resource create FAILED (%ux%u %u slot=%.1fMB)\n",
                    s.name, w, h, static_cast<unsigned>(fmt),
                    static_cast<double>(slot_bytes) / 1048576.0);
        return false;
    }
    std::printf("[dec] %s: %ux%u fmt=%u slot=%.1fMB (payload=%.1fMB need=%.1fMB)\n",
                s.name, w, h, static_cast<unsigned>(fmt),
                static_cast<double>(slot_bytes) / 1048576.0,
                static_cast<double>(payload_bytes) / 1048576.0,
                static_cast<double>(need) / 1048576.0);
    std::fflush(stdout);
    return true;
}


// 录一帧：upload → slot → fr 解码 → readback（槽字节不足 need 时尾部补零）。
bool RecordDecode(ID3D12Device* dev, ID3D12GraphicsCommandList* cl, Stream& s,
                  const std::vector<uint8_t>& payload, bool is_colour, bool is_depth) {
    const uint64_t need = FrNeedBytes(s.w, s.h);
    if (payload.size() < need) {
        ++s.pad_count;
        if (s.pad_count == 1 || s.pad_count == 10 || s.pad_count == 100) {
            std::printf("[dec] %s: payload %.2fMB < need %.2fMB -> tail zero-filled (%d frames)\n",
                        s.name, static_cast<double>(payload.size()) / 1048576.0,
                        static_cast<double>(need) / 1048576.0, s.pad_count);
            std::fflush(stdout);
        }
    }
    {
        void* p = nullptr;
        const D3D12_RANGE wr{ 0, 0 };
        if (FAILED(s.up->Map(0, &wr, &p)) || p == nullptr) { return false; }
        std::memcpy(p, payload.data(), payload.size());
        if (s.slot_bytes > payload.size()) {
            std::memset(static_cast<uint8_t*>(p) + payload.size(), 0,
                        static_cast<size_t>(s.slot_bytes - payload.size()));
        }
        s.up->Unmap(0, nullptr);
    }
    Bar(cl, s.slot.Get(), D3D12_RESOURCE_STATE_COMMON, D3D12_RESOURCE_STATE_COPY_DEST);
    cl->CopyBufferRegion(s.slot.Get(), 0ull, s.up.Get(), 0ull, s.slot_bytes);
    Bar(cl, s.slot.Get(), D3D12_RESOURCE_STATE_COPY_DEST,
        D3D12_RESOURCE_STATE_NON_PIXEL_SHADER_RESOURCE);
    Bar(cl, s.dst.Get(), D3D12_RESOURCE_STATE_COMMON, D3D12_RESOURCE_STATE_UNORDERED_ACCESS);
    bool ok = false;
    if (is_colour) {
        ok = mgpu::fg::fr_decode_colour(cl, dev, s.slot.Get(), s.dst.Get(), s.w, s.h);
    } else {
        ok = mgpu::fg::fr_decode(cl, dev, s.slot.Get(), s.dst.Get(), s.w, s.h, is_depth);
    }
    if (!ok) {
        std::printf("[dec] %s: fr_decode FAILED (%ux%u)\n", s.name, s.w, s.h);
        std::fflush(stdout);
        Bar(cl, s.dst.Get(), D3D12_RESOURCE_STATE_UNORDERED_ACCESS, D3D12_RESOURCE_STATE_COMMON);
        Bar(cl, s.slot.Get(), D3D12_RESOURCE_STATE_NON_PIXEL_SHADER_RESOURCE,
            D3D12_RESOURCE_STATE_COMMON);
        return false;
    }
    {
        D3D12_RESOURCE_BARRIER u{};
        u.Type = D3D12_RESOURCE_BARRIER_TYPE_UAV;
        u.UAV.pResource = s.dst.Get();
        cl->ResourceBarrier(1, &u);
    }
    Bar(cl, s.dst.Get(), D3D12_RESOURCE_STATE_UNORDERED_ACCESS, D3D12_RESOURCE_STATE_COPY_SOURCE);
    {
        // ★ CopyTextureRegion(dst, src)：dst = readback buffer 的 placed footprint，
        //   src = dst 纹理的 subresource（写反会 Close() 返回 E_INVALIDARG）。
        D3D12_TEXTURE_COPY_LOCATION tex{};
        tex.pResource = s.dst.Get();
        tex.Type = D3D12_TEXTURE_COPY_TYPE_SUBRESOURCE_INDEX;
        tex.SubresourceIndex = 0;
        D3D12_TEXTURE_COPY_LOCATION fo{};
        fo.pResource = s.rb.Get();
        fo.Type = D3D12_TEXTURE_COPY_TYPE_PLACED_FOOTPRINT;
        fo.PlacedFootprint.Offset = 0;
        fo.PlacedFootprint.Footprint.Format = s.fmt;
        fo.PlacedFootprint.Footprint.Width = s.w;
        fo.PlacedFootprint.Footprint.Height = s.h;
        fo.PlacedFootprint.Footprint.Depth = 1;
        fo.PlacedFootprint.Footprint.RowPitch = s.row_pitch;
        cl->CopyTextureRegion(&fo, 0, 0, 0, &tex, nullptr);
    }
    Bar(cl, s.dst.Get(), D3D12_RESOURCE_STATE_COPY_SOURCE, D3D12_RESOURCE_STATE_COMMON);
    Bar(cl, s.slot.Get(), D3D12_RESOURCE_STATE_NON_PIXEL_SHADER_RESOURCE,
        D3D12_RESOURCE_STATE_COMMON);
    return true;
}

bool WriteDecoded(const std::string& path, Stream& s, uint64_t* out_hash) {
    void* p = nullptr;
    const size_t bytes = static_cast<size_t>(s.row_pitch) * s.h;
    const D3D12_RANGE rr{ 0, bytes };
    if (FAILED(s.rb->Map(0, &rr, &p)) || p == nullptr) { return false; }
    if (out_hash != nullptr) { *out_hash = Fnv64(static_cast<const uint8_t*>(p), bytes); }
    uint32_t hdr[4] = { s.w, s.h, static_cast<uint32_t>(s.fmt), s.row_pitch };
    bool ok = false;
    FILE* f = std::fopen(path.c_str(), "wb");
    if (f != nullptr) {
        ok = (std::fwrite(hdr, sizeof(hdr), 1, f) == 1) &&
             (std::fwrite(p, 1, bytes, f) == bytes);
        std::fclose(f);
    }
    const D3D12_RANGE wn{ 0, 0 };
    s.rb->Unmap(0, &wn);
    return ok;
}

void Usage() {
    std::printf(
        "usage: fr_decode_dataset --in <dir> --out <dir>\n"
        "       [--only colour,mv,depth] [--from A] [--to B] [--max N]\n"
        "       [--mv-w W --mv-h H] [--dp-w W --dp-h H] [--adapter N]\n");
}

bool ParseArgs(int argc, char** argv, Args& a) {
    for (int i = 1; i < argc; ++i) {
        const std::string k = argv[i];
        auto val = [&]() -> const char* {
            if (i + 1 >= argc) { std::printf("[dec] missing value for %s\n", k.c_str()); return nullptr; }
            return argv[++i];
        };
        if (k == "--in") { const char* v = val(); if (!v) return false; a.in = v; }
        else if (k == "--out") { const char* v = val(); if (!v) return false; a.out = v; }
        else if (k == "--only") {
            const char* v = val(); if (!v) return false;
            a.do_col = a.do_mv = a.do_dp = false;
            const std::string s(v);
            if (s.find("colour") != std::string::npos || s.find("col") != std::string::npos) { a.do_col = true; }
            if (s.find("mv") != std::string::npos) { a.do_mv = true; }
            if (s.find("depth") != std::string::npos || s.find("dp") != std::string::npos) { a.do_dp = true; }
        }
        else if (k == "--from") { const char* v = val(); if (!v) return false; a.from = strtoull(v, nullptr, 10); }
        else if (k == "--to") { const char* v = val(); if (!v) return false; a.to = strtoull(v, nullptr, 10); }
        else if (k == "--max") { const char* v = val(); if (!v) return false; a.max_frames = static_cast<uint32_t>(atoi(v)); }
        else if (k == "--col-w") { const char* v = val(); if (!v) return false; a.col_w = static_cast<uint32_t>(atoi(v)); }
        else if (k == "--col-h") { const char* v = val(); if (!v) return false; a.col_h = static_cast<uint32_t>(atoi(v)); }
        else if (k == "--mv-w") { const char* v = val(); if (!v) return false; a.mv_w = static_cast<uint32_t>(atoi(v)); }
        else if (k == "--mv-h") { const char* v = val(); if (!v) return false; a.mv_h = static_cast<uint32_t>(atoi(v)); }
        else if (k == "--dp-w") { const char* v = val(); if (!v) return false; a.dp_w = static_cast<uint32_t>(atoi(v)); }
        else if (k == "--dp-h") { const char* v = val(); if (!v) return false; a.dp_h = static_cast<uint32_t>(atoi(v)); }
        else if (k == "--adapter") { const char* v = val(); if (!v) return false; a.adapter = atoi(v); }
        else { std::printf("[dec] unknown arg: %s\n", k.c_str()); return false; }
    }
    return true;
}


}  // namespace

// 可选：MGPU_DEC_DEBUG=1 打开 D3D12 调试层并把 InfoQueue 消息打出来
ComPtr<ID3D12InfoQueue> g_iq;
void DumpInfoQueue(const char* tag) {
    if (g_iq == nullptr) { return; }
    const UINT64 n = g_iq->GetNumStoredMessages();
    for (UINT64 i = 0; i < n && i < 40ull; ++i) {
        SIZE_T sz = 0;
        if (FAILED(g_iq->GetMessage(i, nullptr, &sz)) || sz == 0) { continue; }
        std::vector<uint8_t> buf(sz);
        auto* m = reinterpret_cast<D3D12_MESSAGE*>(buf.data());
        if (SUCCEEDED(g_iq->GetMessage(i, m, &sz))) {
            std::printf("[d3d12:%s] %s\n", tag, m->pDescription);
        }
    }
    g_iq->ClearStoredMessages();
    std::fflush(stdout);
}

// ---------------------------------------------------------------- main
int main(int argc, char** argv) {
    Args a;
    if (!ParseArgs(argc, argv, a)) { Usage(); return 2; }
    if (a.in.empty() || a.out.empty()) { Usage(); return 2; }
    // fr 桥按 MGPU_FR_CODEC（env 或 exe 同目录 fr_codec.cfg）门控；离线解码强制全开。
    // ★ 必须用 CRT 的 _putenv：MSVC 的 getenv() 读 CRT 环境副本，SetEnvironmentVariable 更新不到它。
    (void)_putenv(const_cast<char*>("MGPU_FR_CODEC=1"));
    std::printf("[dec] fr_decode_dataset: in=%s out=%s only=%s%s%s\n",
                a.in.c_str(), a.out.c_str(), a.do_col ? "colour," : "",
                a.do_mv ? "mv," : "", a.do_dp ? "depth" : "");
    std::fflush(stdout);

    std::vector<uint64_t> all;
    if (!ListFrames(a.in, all)) {
        std::printf("[dec] FAIL: no f*_colour.raw / f*_meta.txt in %s\n", a.in.c_str());
        return 3;
    }
    std::vector<uint64_t> jobs;
    for (uint64_t s : all) {
        if (s < a.from || s > a.to) { continue; }
        jobs.push_back(s);
        if (a.max_frames != 0u && jobs.size() >= a.max_frames) { break; }
    }
    if (jobs.empty()) { std::printf("[dec] FAIL: no frames in range\n"); return 3; }
    std::printf("[dec] frames in dataset=%zu selected=%zu (seq %llu..%llu)\n",
                all.size(), jobs.size(),
                static_cast<unsigned long long>(jobs.front()),
                static_cast<unsigned long long>(jobs.back()));

    // 设备（自动 = 显存最大的硬件适配器）
    const bool dbg_on = (std::getenv("MGPU_DEC_DEBUG") != nullptr &&
                         std::getenv("MGPU_DEC_DEBUG")[0] == '1');
    if (dbg_on) {
        ComPtr<ID3D12Debug> dbg;
        if (SUCCEEDED(D3D12GetDebugInterface(IID_PPV_ARGS(&dbg)))) {
            dbg->EnableDebugLayer();
            std::printf("[dec] D3D12 debug layer ON\n");
        }
    }
    ComPtr<IDXGIFactory4> fac;
    ComPtr<IDXGIAdapter1> ad;
    if (!PickAdapter(fac, a.adapter, ad)) {
        std::printf("[dec] FAIL: no suitable DXGI adapter\n");
        return 4;
    }
    ComPtr<ID3D12Device> dev;
    if (FAILED(D3D12CreateDevice(ad.Get(), D3D_FEATURE_LEVEL_11_0, IID_PPV_ARGS(&dev)))) {
        std::printf("[dec] FAIL: D3D12CreateDevice\n");
        return 4;
    }
    if (dbg_on) { (void)dev->QueryInterface(IID_PPV_ARGS(&g_iq)); }
    if (!mgpu::fg::fr_ready(dev.Get())) {
        std::printf("[dec] FAIL: fr_ready (need fr_codec.hlsl next to exe + shaders\\fr_*.cso)\n");
        return 5;
    }

    // 尺寸：colour 从首帧文件头读（可用 --col-w/h 覆盖）；MV/DP 默认同 colour
    uint32_t col_w = a.col_w, col_h = a.col_h;
    if (a.do_col && (col_w == 0 || col_h == 0)) {
        for (uint64_t s : jobs) {
            const std::string p = FindFrameFile(a.in, s, "colour.raw");
            if (p.empty()) { continue; }
            std::vector<uint8_t> tmp;
            if (!ReadFileAll(p, tmp) || tmp.size() < 16u) { continue; }
            uint32_t hdr[4]{};
            std::memcpy(hdr, tmp.data(), sizeof(hdr));
            if (hdr[0] != 0u && hdr[1] != 0u) { col_w = hdr[0]; col_h = hdr[1]; }
            break;
        }
    }
    if (col_w == 0u || col_h == 0u) { col_w = 3840u; col_h = 2160u; }
    const uint32_t mv_w = (a.mv_w != 0u) ? a.mv_w : col_w;
    const uint32_t mv_h = (a.mv_h != 0u) ? a.mv_h : col_h;
    const uint32_t dp_w = (a.dp_w != 0u) ? a.dp_w : col_w;
    const uint32_t dp_h = (a.dp_h != 0u) ? a.dp_h : col_h;

    Stream st[3];
    st[0].name = "colour"; st[0].suffix = "colour.raw"; st[0].fmt = DXGI_FORMAT_R10G10B10A2_UNORM;
    st[1].name = "mv";     st[1].suffix = "mv.raw";     st[1].fmt = DXGI_FORMAT_R16G16_FLOAT;
    st[2].name = "depth";  st[2].suffix = "depth.raw";  st[2].fmt = DXGI_FORMAT_R32_FLOAT;
    const uint32_t sw[3] = { col_w, mv_w, dp_w };
    const uint32_t sh[3] = { col_h, mv_h, dp_h };
    const bool use[3] = { a.do_col, a.do_mv, a.do_dp };
    std::printf("[dec] dims: colour=%ux%u mv=%ux%u depth=%ux%u\n",
                col_w, col_h, mv_w, mv_h, dp_w, dp_h);
    std::fflush(stdout);

    // 队列 / allocator / list / fence
    ComPtr<ID3D12CommandQueue> q;
    ComPtr<ID3D12CommandAllocator> alloc;
    ComPtr<ID3D12GraphicsCommandList> list;
    ComPtr<ID3D12Fence> fen;
    D3D12_COMMAND_QUEUE_DESC qd{};
    qd.Type = D3D12_COMMAND_LIST_TYPE_DIRECT;
    if (FAILED(dev->CreateCommandQueue(&qd, IID_PPV_ARGS(&q))) ||
        FAILED(dev->CreateCommandAllocator(D3D12_COMMAND_LIST_TYPE_DIRECT, IID_PPV_ARGS(&alloc))) ||
        FAILED(dev->CreateCommandList(0, D3D12_COMMAND_LIST_TYPE_DIRECT, alloc.Get(), nullptr,
                                      IID_PPV_ARGS(&list))) ||
        FAILED(dev->CreateFence(0, D3D12_FENCE_FLAG_NONE, IID_PPV_ARGS(&fen)))) {
        std::printf("[dec] FAIL: command objects\n");
        return 5;
    }
    (void)list->Close();
    HANDLE ev = CreateEventW(nullptr, FALSE, FALSE, nullptr);
    if (ev == nullptr) { std::printf("[dec] FAIL: event\n"); return 5; }
    uint64_t fv = 0ull;
    auto wait_fence = [&]() -> bool {
        ++fv;
        if (FAILED(q->Signal(fen.Get(), fv))) { return false; }
        if (fen->GetCompletedValue() < fv) {
            if (FAILED(fen->SetEventOnCompletion(fv, ev))) { return false; }
            if (WaitForSingleObject(ev, 20000u) != WAIT_OBJECT_0) { return false; }
        }
        return true;
    };

    (void)CreateDirectoryA(a.out.c_str(), nullptr);
    const std::string metaPath = a.out + "\\decode_meta.txt";
    FILE* meta = std::fopen(metaPath.c_str(), "w");
    if (meta == nullptr) { std::printf("[dec] FAIL: cannot write %s\n", metaPath.c_str()); return 6; }
    std::fprintf(meta, "dataset %s\nout %s\nframes %zu\n", a.in.c_str(), a.out.c_str(), jobs.size());
    std::fflush(meta);


    uint64_t ok_n[3] = { 0ull, 0ull, 0ull };
    uint64_t fail_n[3] = { 0ull, 0ull, 0ull };
    uint64_t frames_done = 0ull, frames_bad = 0ull;
    for (size_t fi = 0; fi < jobs.size(); ++fi) {
        const uint64_t seq = jobs[fi];
        std::vector<uint8_t> pay[3];
        bool have[3] = { false, false, false };
        for (int k = 0; k < 3; ++k) {
            if (!use[k]) { continue; }
            const std::string p = FindFrameFile(a.in, seq, st[k].suffix);
            if (p.empty()) { continue; }
            std::vector<uint8_t> raw;
            if (!ReadFileAll(p, raw) || raw.size() <= 16u) {
                std::printf("[dec] seq=%llu %s: read fail (%s)\n",
                            static_cast<unsigned long long>(seq), st[k].name, p.c_str());
                continue;
            }
            uint32_t hdr[4]{};
            std::memcpy(hdr, raw.data(), sizeof(hdr));
            if (k == 0 && (hdr[0] != col_w || hdr[1] != col_h)) {
                std::printf("[dec] seq=%llu colour header %ux%u != expected %ux%u\n",
                            static_cast<unsigned long long>(seq), hdr[0], hdr[1], col_w, col_h);
            }
            pay[k].assign(raw.begin() + 16, raw.end());
            if (!EnsureStream(dev.Get(), st[k], sw[k], sh[k], st[k].fmt, pay[k].size())) {
                continue;
            }
            have[k] = true;
        }
        if (!have[0] && !have[1] && !have[2]) { ++frames_bad; continue; }
        if (FAILED(alloc->Reset()) || FAILED(list->Reset(alloc.Get(), nullptr))) {
            std::printf("[dec] list reset FAILED\n");
            break;
        }
        bool rec_ok[3] = { false, false, false };
        for (int k = 0; k < 3; ++k) {
            if (!have[k]) { continue; }
            rec_ok[k] = RecordDecode(dev.Get(), list.Get(), st[k], pay[k], k == 0, k == 2);
        }
        {
            const HRESULT hrc = list->Close();
            if (FAILED(hrc)) {
                std::printf("[dec] list close FAILED hr=0x%08lX\n",
                            static_cast<unsigned long>(hrc));
                DumpInfoQueue("close");
                break;
            }
        }
        {
            ID3D12CommandList* ls[1] = { list.Get() };
            q->ExecuteCommandLists(1, ls);
        }
        if (!wait_fence()) {
            std::printf("[dec] seq=%llu: fence wait FAILED\n",
                        static_cast<unsigned long long>(seq));
            break;
        }
        const std::string keys = ReadMetaKeys(a.in, seq);
        for (int k = 0; k < 3; ++k) {
            if (!have[k]) { continue; }
            if (!rec_ok[k]) { ++fail_n[k]; continue; }
            const std::string outPath = a.out + "\\" + FrameBase(seq, true) + "_" + st[k].suffix;
            uint64_t hash = 0ull;
            if (WriteDecoded(outPath, st[k], &hash)) {
                ++ok_n[k];
                char line[600];
                std::snprintf(line, sizeof(line),
                    "%s %s ok w=%u h=%u fmt=%u pitch=%u bytes=%zu hash=%016llx %s\n",
                    FrameBase(seq, true).c_str(), st[k].name, st[k].w, st[k].h,
                    static_cast<unsigned>(st[k].fmt), st[k].row_pitch,
                    static_cast<size_t>(st[k].row_pitch) * st[k].h,
                    static_cast<unsigned long long>(hash), keys.c_str());
                std::fputs(line, meta);
            } else {
                ++fail_n[k];
                std::printf("[dec] seq=%llu %s: write fail (%s)\n",
                            static_cast<unsigned long long>(seq), st[k].name, outPath.c_str());
            }
        }
        {
            const std::string mp = FindFrameFile(a.in, seq, "meta.txt");
            if (!mp.empty()) {
                std::vector<uint8_t> mraw;
                if (ReadFileAll(mp, mraw)) {
                    (void)WriteFileAll(a.out + "\\" + FrameBase(seq, true) + "_meta.txt",
                                       mraw.data(), mraw.size());
                }
            }
            // ★ 2026-12-19：逐帧元数据原样复制（frame.bin；复现台重放相机/投影/抖动）
            const std::string fp = FindFrameFile(a.in, seq, "frame.bin");
            if (!fp.empty()) {
                std::vector<uint8_t> fraw;
                if (ReadFileAll(fp, fraw)) {
                    (void)WriteFileAll(a.out + "\\" + FrameBase(seq, true) + "_frame.bin",
                                       fraw.data(), fraw.size());
                }
            }
        }
        ++frames_done;
        if ((frames_done % 10ull) == 0ull || frames_done == jobs.size()) {
            std::printf("[dec] %llu/%zu seq=%llu ok(col=%llu mv=%llu dp=%llu) "
                        "fail(col=%llu mv=%llu dp=%llu)\n",
                        static_cast<unsigned long long>(frames_done), jobs.size(),
                        static_cast<unsigned long long>(seq),
                        static_cast<unsigned long long>(ok_n[0]),
                        static_cast<unsigned long long>(ok_n[1]),
                        static_cast<unsigned long long>(ok_n[2]),
                        static_cast<unsigned long long>(fail_n[0]),
                        static_cast<unsigned long long>(fail_n[1]),
                        static_cast<unsigned long long>(fail_n[2]));
            std::fflush(stdout);
            std::fflush(meta);
        }
    }

    const uint64_t fail_total = fail_n[0] + fail_n[1] + fail_n[2];
    std::fprintf(meta, "summary frames_done=%llu frames_bad=%llu ok_colour=%llu ok_mv=%llu "
                       "ok_depth=%llu fail_colour=%llu fail_mv=%llu fail_depth=%llu "
                       "pad_colour=%d pad_mv=%d pad_depth=%d\n",
                 static_cast<unsigned long long>(frames_done),
                 static_cast<unsigned long long>(frames_bad),
                 static_cast<unsigned long long>(ok_n[0]),
                 static_cast<unsigned long long>(ok_n[1]),
                 static_cast<unsigned long long>(ok_n[2]),
                 static_cast<unsigned long long>(fail_n[0]),
                 static_cast<unsigned long long>(fail_n[1]),
                 static_cast<unsigned long long>(fail_n[2]),
                 st[0].pad_count, st[1].pad_count, st[2].pad_count);
    std::fclose(meta);
    std::printf("[dec] DONE frames=%llu bad=%llu ok(col=%llu mv=%llu depth=%llu) "
                "fail=%llu pad(colour=%d mv=%d depth=%d) -> %s\n",
                static_cast<unsigned long long>(frames_done),
                static_cast<unsigned long long>(frames_bad),
                static_cast<unsigned long long>(ok_n[0]),
                static_cast<unsigned long long>(ok_n[1]),
                static_cast<unsigned long long>(ok_n[2]),
                static_cast<unsigned long long>(fail_total),
                st[0].pad_count, st[1].pad_count, st[2].pad_count, a.out.c_str());
    std::fflush(stdout);
    return (fail_total == 0ull && frames_bad == 0ull) ? 0 : 1;
}

