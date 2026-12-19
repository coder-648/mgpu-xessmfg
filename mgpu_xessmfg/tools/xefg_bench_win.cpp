// ============================================================================
//  mgpu_xessmfg / tools / xefg_bench_win.cpp
//
//  XeFG 模型开销离线沙盒（2026-12-12）：
//    读一份真实 dump（colour / MV / depth / hudless）→ 上传 → tag → Execute
//    → 用 present 队列上的 GPU timestamp 量出"每批"耗时（与消费端
//    `[own] gpu: exec` **同一口径**），并支持扫 MV/DP 尺寸、k、HUDless、噪声。
//
//  ★ 与生产端（src/runtime/own_presenter_win.cpp）逐条对齐的清单：
//      - InitParams: format=R10, flags=0, **nodeMask 1/1**, maxInterpolatedFrames=capacity
//      - 顺序：装 ported MFG model（ShaderPort+ModelPort）→ 解锁(keep2x=!ported) → Init
//      - Execute：outputs 数组 + outputBases 全 0 + firstOutput=0/outputCount=0
//      - **输出双缓冲** + 每槽 allocator/list/计时器 ⇒ 可流水（生产端 8 缓冲）
//      - previous/current 用**同一个** jitter、mv_scale 有 `!=0 ? s : 1` 兜底
//      - 自验：4X-VERDICT（是否 DISTINCT）+ ORDER（插值帧时间位置是否单调）
// ============================================================================
#define NOMINMAX
#include <windows.h>
#include <d3d12.h>
#include <dxgi1_4.h>
#include <wrl/client.h>

#include <algorithm>
#include <cmath>
#include <cstdint>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <filesystem>
#include <map>
#include <memory>
#include <string>
#include <vector>

#include "mgpu/fg/xefg_internal_win.h"
#include "mgpu/fg/xefg_unlock_win.h"
#include "mgpu/fg/xefg_mfg/xefg_mfg_port.h"

using Microsoft::WRL::ComPtr;
using namespace mgpu::fg::xefg_internal;

namespace {

double NowMs() {
    static LARGE_INTEGER f{};
    if (f.QuadPart == 0) { QueryPerformanceFrequency(&f); }
    LARGE_INTEGER c{};
    QueryPerformanceCounter(&c);
    return static_cast<double>(c.QuadPart) * 1000.0 / static_cast<double>(f.QuadPart);
}

UINT Align256(UINT v) { return (v + 255u) & ~255u; }

bool ReadFileVec(const std::string& path, std::vector<uint8_t>& out) {
    FILE* f = std::fopen(path.c_str(), "rb");
    if (f == nullptr) { return false; }
    (void)std::fseek(f, 0, SEEK_END);
    const long n = std::ftell(f);
    if (n <= 0) { std::fclose(f); return false; }
    (void)std::fseek(f, 0, SEEK_SET);
    out.resize(static_cast<size_t>(n));
    const size_t rd = std::fread(out.data(), 1, out.size(), f);
    std::fclose(f);
    return rd == out.size();
}

struct Fmt {
    DXGI_FORMAT dxgi = DXGI_FORMAT_UNKNOWN;
    uint32_t    bpp = 4;
};

bool ParseFmt(const std::string& s, Fmt& f) {
    if (s == "rgba16f") { f = { DXGI_FORMAT_R16G16B16A16_FLOAT, 8 }; return true; }
    if (s == "rg16f")   { f = { DXGI_FORMAT_R16G16_FLOAT, 4 };       return true; }
    if (s == "rg32f")   { f = { DXGI_FORMAT_R32G32_FLOAT, 8 };       return true; }
    if (s == "r32f")    { f = { DXGI_FORMAT_R32_FLOAT, 4 };          return true; }
    if (s == "r16f")    { f = { DXGI_FORMAT_R16_FLOAT, 2 };          return true; }
    if (s == "r10")     { f = { DXGI_FORMAT_R10G10B10A2_UNORM, 4 };  return true; }
    if (s == "rgba8")   { f = { DXGI_FORMAT_R8G8B8A8_UNORM, 4 };     return true; }
    return false;
}

struct InputTex {
    std::vector<uint8_t> raw;
    uint32_t sw = 0, sh = 0;
    Fmt      fmt{};
};

}  // namespace

namespace {

// ---------------------------------------------------------------- d3d12 helpers

ComPtr<ID3D12Resource> Tex(ID3D12Device* dev, UINT w, UINT h, DXGI_FORMAT fmt,
                           D3D12_RESOURCE_STATES state, bool uav) {
    D3D12_HEAP_PROPERTIES hp{};
    hp.Type = D3D12_HEAP_TYPE_DEFAULT;
    D3D12_RESOURCE_DESC d{};
    d.Dimension = D3D12_RESOURCE_DIMENSION_TEXTURE2D;
    d.Width = w; d.Height = h; d.DepthOrArraySize = 1; d.MipLevels = 1;
    d.Format = fmt; d.SampleDesc.Count = 1; d.Layout = D3D12_TEXTURE_LAYOUT_UNKNOWN;
    d.Flags = uav ? D3D12_RESOURCE_FLAG_ALLOW_UNORDERED_ACCESS : D3D12_RESOURCE_FLAG_NONE;
    ComPtr<ID3D12Resource> r;
    if (FAILED(dev->CreateCommittedResource(&hp, D3D12_HEAP_FLAG_NONE, &d, state, nullptr,
                                            IID_PPV_ARGS(&r)))) {
        return nullptr;
    }
    return r;
}

// 上传紧密排列（pitch = w*bpp）的 2D 纹理；上传缓冲托管到 keep（GPU 用完再放）。
bool UploadTex(ID3D12Device* dev, ID3D12GraphicsCommandList* list, ID3D12Resource* tex,
               const std::vector<uint8_t>& src, UINT w, UINT h, UINT bpp,
               std::vector<ComPtr<ID3D12Resource>>* keep) {
    if (tex == nullptr || src.size() < static_cast<size_t>(w) * h * bpp) { return false; }
    const UINT pitch = Align256(w * bpp);
    D3D12_HEAP_PROPERTIES hp{};
    hp.Type = D3D12_HEAP_TYPE_UPLOAD;
    D3D12_RESOURCE_DESC bd{};
    bd.Dimension = D3D12_RESOURCE_DIMENSION_BUFFER;
    bd.Width = static_cast<UINT64>(pitch) * h;
    bd.Height = 1; bd.DepthOrArraySize = 1; bd.MipLevels = 1;
    bd.Format = DXGI_FORMAT_UNKNOWN; bd.SampleDesc.Count = 1;
    bd.Layout = D3D12_TEXTURE_LAYOUT_ROW_MAJOR;
    ComPtr<ID3D12Resource> up;
    if (FAILED(dev->CreateCommittedResource(&hp, D3D12_HEAP_FLAG_NONE, &bd,
                                            D3D12_RESOURCE_STATE_GENERIC_READ, nullptr,
                                            IID_PPV_ARGS(&up)))) {
        return false;
    }
    uint8_t* dstp = nullptr;
    if (FAILED(up->Map(0, nullptr, reinterpret_cast<void**>(&dstp))) || dstp == nullptr) {
        return false;
    }
    const size_t rowBytes = static_cast<size_t>(w) * bpp;
    for (UINT y = 0; y < h; ++y) {
        std::memcpy(dstp + static_cast<size_t>(pitch) * y, src.data() + rowBytes * y, rowBytes);
    }
    up->Unmap(0, nullptr);

    D3D12_TEXTURE_COPY_LOCATION d{};
    d.pResource = tex;
    d.Type = D3D12_TEXTURE_COPY_TYPE_SUBRESOURCE_INDEX;
    d.SubresourceIndex = 0;
    D3D12_TEXTURE_COPY_LOCATION s{};
    s.pResource = up.Get();
    s.Type = D3D12_TEXTURE_COPY_TYPE_PLACED_FOOTPRINT;
    s.PlacedFootprint.Offset = 0;
    s.PlacedFootprint.Footprint.Format = tex->GetDesc().Format;
    s.PlacedFootprint.Footprint.Width = w;
    s.PlacedFootprint.Footprint.Height = h;
    s.PlacedFootprint.Footprint.Depth = 1;
    s.PlacedFootprint.Footprint.RowPitch = pitch;
    list->CopyTextureRegion(&d, 0, 0, 0, &s, nullptr);
    if (keep != nullptr) { keep->push_back(up); }
    return true;
}

float Half2F(uint16_t v) {
    const uint32_t sign = (v >> 15) & 1u;
    const uint32_t exp = (v >> 10) & 0x1Fu;
    const uint32_t man = v & 0x3FFu;
    float f = 0.0f;
    if (exp == 0) { f = static_cast<float>(man) / 1024.0f * std::pow(2.0f, -14.0f); }
    else if (exp == 31) { f = (man == 0) ? 65504.0f : 65504.0f; }
    else {
        f = (1.0f + static_cast<float>(man) / 1024.0f) *
            std::pow(2.0f, static_cast<float>(static_cast<int>(exp)) - 15.0f);
    }
    return sign ? -f : f;
}

uint16_t F2Half(float f) {
    if (std::fabs(f) < 6.1e-5f) { return 0u; }
    const uint32_t sign = (f < 0.0f) ? 0x8000u : 0u;
    f = std::fabs(f);
    int e = 0;
    while (f >= 2.0f && e < 15) { f *= 0.5f; ++e; }
    while (f < 1.0f && e > -14) { f *= 2.0f; --e; }
    const uint32_t exp = static_cast<uint32_t>(e + 15);
    const uint32_t man = static_cast<uint32_t>((f - 1.0f) * 1024.0f + 0.5f) & 0x3FFu;
    return static_cast<uint16_t>(sign | (exp << 10) | man);
}

// MV/DP 降采样（CPU，最近邻）。只用于"喂给 XeFG 的输入尺寸"。
//   ★ 纯字节拷贝：不做 half→float→half 的往返（那会让 2M 像素多花 20–40 ms CPU，
//     导致 GPU 在批之间长时间空闲、掉时钟，把"CPU 慢"污染成"GPU 慢"）。
std::vector<uint8_t> Resample(const InputTex& t, uint32_t dw, uint32_t dh) {
    std::vector<uint8_t> out(static_cast<size_t>(dw) * dh * t.fmt.bpp, 0);
    if (t.raw.empty() || t.sw == 0 || t.sh == 0) { return out; }
    const uint32_t sbpp = t.fmt.bpp;
    for (uint32_t y = 0; y < dh; ++y) {
        const uint32_t y0 = std::min(t.sh - 1u, y * t.sh / dh);
        const uint8_t* srow = t.raw.data() + static_cast<size_t>(y0) * t.sw * sbpp;
        uint8_t* orow = out.data() + static_cast<size_t>(y) * dw * sbpp;
        for (uint32_t x = 0; x < dw; ++x) {
            const uint32_t x0 = std::min(t.sw - 1u, x * t.sw / dw);
            std::memcpy(orow + static_cast<size_t>(x) * sbpp, srow + static_cast<size_t>(x0) * sbpp, sbpp);
        }
    }
    return out;
}

}  // namespace

namespace {

// FP16 scRGB(线性) → R10 PQ（BT.2100，1000 nits 峰值）。落盘缓存后不再重复计算。
std::vector<uint8_t> ColorToR10Pq(const std::vector<uint8_t>& src, uint32_t w, uint32_t h) {
    std::vector<uint8_t> out(static_cast<size_t>(w) * h * 4u, 0);
    const float m1 = 2610.0f / 16384.0f;
    const float m2 = 2523.0f / 4096.0f * 128.0f;
    const float c1 = 3424.0f / 4096.0f;
    const float c2 = 2413.0f / 4096.0f * 32.0f;
    const float c3 = 2392.0f / 4096.0f * 32.0f;
    auto pqu = [&](float lin) -> uint32_t {
        const float L = std::max(0.0f, std::min(1.0f, lin));
        const float p = std::pow(L, m1);
        const float v = std::pow((c1 + c2 * p) / (1.0f + c3 * p), m2);
        return static_cast<uint32_t>(std::max(0.0f, std::min(1.0f, v)) * 1023.0f + 0.5f);
    };
    for (size_t i = 0, n = static_cast<size_t>(w) * h; i < n; ++i) {
        const uint8_t* s = src.data() + i * 8u;
        const float r = Half2F(*reinterpret_cast<const uint16_t*>(s + 0)) / 1000.0f;
        const float g = Half2F(*reinterpret_cast<const uint16_t*>(s + 2)) / 1000.0f;
        const float b = Half2F(*reinterpret_cast<const uint16_t*>(s + 4)) / 1000.0f;
        const uint32_t R = pqu(r), G = pqu(g), B = pqu(b);
        const uint32_t packed = (R & 0x3FFu) | ((G & 0x3FFu) << 10) | ((B & 0x3FFu) << 20) | (3u << 30);
        std::memcpy(out.data() + i * 4u, &packed, 4u);
    }
    return out;
}

// MV 内容变换（试验用）：zero / ×系数。只处理 rg16f / rg32f。
std::vector<uint8_t> MvVariant(const std::vector<uint8_t>& src, uint32_t w, uint32_t h,
                               const Fmt& fmt, bool zero, double mul) {
    if ((!zero && mul <= 0.0) || src.empty()) { return src; }
    std::vector<uint8_t> out = src;
    const size_t n = static_cast<size_t>(w) * h;
    if (fmt.dxgi == DXGI_FORMAT_R16G16_FLOAT) {
        for (size_t i = 0; i < n; ++i) {
            float a = Half2F(*reinterpret_cast<const uint16_t*>(out.data() + i * 4 + 0));
            float b = Half2F(*reinterpret_cast<const uint16_t*>(out.data() + i * 4 + 2));
            if (zero) { a = 0.0f; b = 0.0f; }
            else { a = static_cast<float>(a * mul); b = static_cast<float>(b * mul); }
            *reinterpret_cast<uint16_t*>(out.data() + i * 4 + 0) = F2Half(a);
            *reinterpret_cast<uint16_t*>(out.data() + i * 4 + 2) = F2Half(b);
        }
    } else if (fmt.dxgi == DXGI_FORMAT_R32G32_FLOAT) {
        for (size_t i = 0; i < n; ++i) {
            float a = 0.0f, b = 0.0f;
            std::memcpy(&a, out.data() + i * 8 + 0, 4);
            std::memcpy(&b, out.data() + i * 8 + 4, 4);
            if (zero) { a = 0.0f; b = 0.0f; }
            else { a = static_cast<float>(a * mul); b = static_cast<float>(b * mul); }
            std::memcpy(out.data() + i * 8 + 0, &a, 4);
            std::memcpy(out.data() + i * 8 + 4, &b, 4);
        }
    }
    return out;
}

// depth 全 1.0（R32_FLOAT）：几乎没有深度边缘的对照。
std::vector<uint8_t> DepthOne(const std::vector<uint8_t>& src, uint32_t w, uint32_t h,
                              const Fmt& fmt) {
    std::vector<uint8_t> out = src;
    if (fmt.dxgi != DXGI_FORMAT_R32_FLOAT || out.empty()) { return out; }
    const size_t n = static_cast<size_t>(w) * h;
    const float one = 1.0f;
    for (size_t i = 0; i < n; ++i) { std::memcpy(out.data() + i * 4, &one, 4); }
    return out;
}

// ---------------------------------------------------------------- manifest

struct FrameIn {
    InputTex color, mv, depth, hudless;
    bool     hasHudless = false;
    double   jx = 0.0, jy = 0.0;
    double   msx = 1.0, msy = 1.0;
    int      index = 0;
};

struct Sizes {
    uint32_t cw = 0, ch = 0, mw = 0, mh = 0, dw = 0, dh = 0;
};

bool LoadManifest(const std::string& path, std::vector<FrameIn>& out, std::string& err) {
    FILE* f = std::fopen(path.c_str(), "rb");
    if (f == nullptr) { err = "manifest not found"; return false; }
    char line[8192];
    Sizes last{};
    int idx = 0;
    while (std::fgets(line, sizeof(line), f) != nullptr) {
        std::string s(line);
        while (!s.empty() && (s.back() == '\n' || s.back() == '\r')) { s.pop_back(); }
        if (s.empty() || s[0] == '#') { continue; }
        if (s.rfind("frame", 0) != 0) { continue; }
        // 解析 key=value / key="quoted"
        std::map<std::string, std::string> kv;
        size_t p = 5;
        while (p < s.size()) {
            while (p < s.size() && s[p] == ' ') { ++p; }
            const size_t ke = s.find('=', p);
            if (ke == std::string::npos) { break; }
            const std::string key = s.substr(p, ke - p);
            size_t v = ke + 1;
            std::string val;
            if (v < s.size() && s[v] == '"') {
                const size_t qe = s.find('"', v + 1);
                if (qe == std::string::npos) { break; }
                val = s.substr(v + 1, qe - v - 1);
                p = qe + 1;
            } else {
                const size_t se = s.find(' ', v);
                val = s.substr(v, (se == std::string::npos) ? std::string::npos : se - v);
                p = (se == std::string::npos) ? s.size() : se;
            }
            kv[key] = val;
        }
        FrameIn fr;
        fr.index = idx++;
        auto geti = [&](const char* k, uint32_t& dst, uint32_t dflt) {
            auto it = kv.find(k);
            dst = (it == kv.end()) ? dflt : static_cast<uint32_t>(std::atoi(it->second.c_str()));
        };
        auto load = [&](const char* fileKey, const char* fmtKey, InputTex& t,
                        const char* wKey, const char* hKey,
                        uint32_t defW, uint32_t defH, const char* defFmt) -> bool {
            auto it = kv.find(fileKey);
            if (it == kv.end()) { return false; }
            if (!ReadFileVec(it->second, t.raw)) {
                std::printf("[bench] 读不到 %s: %s\n", fileKey, it->second.c_str());
                return false;
            }
            auto ft = kv.find(fmtKey);
            const std::string fs = (ft == kv.end()) ? std::string(defFmt) : ft->second;
            if (!ParseFmt(fs, t.fmt)) { return false; }
            geti(wKey, t.sw, defW);
            geti(hKey, t.sh, defH);
            if (t.sw == 0 || t.sh == 0) { return false; }
            const size_t want = static_cast<size_t>(t.sw) * t.sh * t.fmt.bpp;
            if (t.raw.size() < want) {
                std::printf("[bench] %s 尺寸不符: 期望 %zu 实际 %zu\n", fileKey, want, t.raw.size());
                return false;
            }
            return true;
        };
        const bool ok = load("color", "color_fmt", fr.color, "color_w", "color_h",
                             last.cw, last.ch, "rgba16f") &&
                        load("mv", "mv_fmt", fr.mv, "mv_w", "mv_h", last.mw, last.mh, "rg16f") &&
                        load("depth", "depth_fmt", fr.depth, "depth_w", "depth_h",
                             last.dw, last.dh, "r32f");
        if (!ok) { continue; }
        last = { fr.color.sw, fr.color.sh, fr.mv.sw, fr.mv.sh, fr.depth.sw, fr.depth.sh };
        if (load("hudless", "hudless_fmt", fr.hudless, "hudless_w", "hudless_h",
                 fr.color.sw, fr.color.sh, "r10")) {
            fr.hasHudless = true;
        }
        auto pair = [&](const char* k, double& a, double& b) {
            auto it = kv.find(k);
            if (it == kv.end()) { return; }
            const size_t comma = it->second.find(',');
            if (comma == std::string::npos) { return; }
            a = std::atof(it->second.substr(0, comma).c_str());
            b = std::atof(it->second.substr(comma + 1).c_str());
        };
        pair("jitter", fr.jx, fr.jy);
        pair("mvscale", fr.msx, fr.msy);
        out.push_back(std::move(fr));
    }
    std::fclose(f);
    return !out.empty();
}

}  // namespace

namespace {

// ---------------------------------------------------------------- main helpers

struct Args {
    std::string manifest, csv, r10_cache;
    uint32_t    k = 4u;
    int         adapter = -1;      // 显式选第 N 张（按枚举顺序）
    uint32_t    vendor = 0u;       // 或按 vendor 选（0x10DE=NVIDIA / 0x1002=AMD / 0x8086=Intel）
    std::vector<int> sizes{ 100, 66, 50, 33, 25 };
    int         frames = 24;
    int         warmup = 15;
    int         seconds = 0;
    int         noise_copies = 0;
    uint32_t    capacity = 0;
    bool        mfg_port = false;
    bool        no_hudless = false;
    // ★ 数据内容试验：判断"DLSS-G 风格的膨胀 MV / depth"是否让 XeFG 多做活
    bool        mv_zero = false;   // MV 全 0（退化数据）
    double      mv_mul = 0.0;      // >0：MV × 系数（放大/缩小运动量）
    bool        depth_one = false; // depth 全 1.0（最远平面，几乎无深度边缘）
};

void Usage() {
    std::printf(
        "usage: mgpu_xefg_bench --manifest <frames.txt> [--k 4] [--sizes 100,66,50,33,25]\n"
        "                       [--frames 24] [--warmup 15] [--seconds N]\n"
        "                       [--no-hudless] [--noise-copies N]\n"
        "                       [--mfg-port] [--capacity N] [--r10-cache DIR] [--csv FILE]\n");
}

bool ParseArgs(int argc, char** argv, Args& a) {
    auto next = [&](int& i) -> std::string {
        if (i + 1 >= argc) { return std::string(); }
        return std::string(argv[++i]);
    };
    for (int i = 1; i < argc; ++i) {
        const std::string s = argv[i];
        if (s == "--manifest")      { a.manifest = next(i); }
        else if (s == "--csv")      { a.csv = next(i); }
        else if (s == "--r10-cache") { a.r10_cache = next(i); }
        else if (s == "--k")        { a.k = static_cast<uint32_t>(std::atoi(next(i).c_str())); }
        else if (s == "--frames")   { a.frames = std::atoi(next(i).c_str()); }
        else if (s == "--warmup")   { a.warmup = std::atoi(next(i).c_str()); }
        else if (s == "--seconds")  { a.seconds = std::atoi(next(i).c_str()); }
        else if (s == "--noise-copies") { a.noise_copies = std::atoi(next(i).c_str()); }
        else if (s == "--capacity") { a.capacity = static_cast<uint32_t>(std::atoi(next(i).c_str())); }
        else if (s == "--adapter")  { a.adapter = std::atoi(next(i).c_str()); }
        else if (s == "--mv-zero")  { a.mv_zero = true; }
        else if (s == "--mv-mul")   { a.mv_mul = std::atof(next(i).c_str()); }
        else if (s == "--depth-one") { a.depth_one = true; }
        else if (s == "--vendor")   { a.vendor = static_cast<uint32_t>(std::strtoul(next(i).c_str(), nullptr, 0)); }
        else if (s == "--mfg-port") { a.mfg_port = true; }
        else if (s == "--no-hudless") { a.no_hudless = true; }
        else if (s == "--sizes") {
            const std::string v = next(i);
            a.sizes.clear();                 // ★ 覆盖默认列表（原来 append ⇒ 会跑两遍）
            size_t pos = 0;
            while (pos <= v.size()) {
                const size_t c = v.find(',', pos);
                const std::string one = v.substr(pos, (c == std::string::npos) ? std::string::npos : c - pos);
                if (!one.empty()) { a.sizes.push_back(std::atoi(one.c_str())); }
                if (c == std::string::npos) { break; }
                pos = c + 1;
            }
        } else {
            std::printf("[bench] 未知参数 %s\n", s.c_str());
            return false;
        }
    }
    return !a.manifest.empty() && a.k >= 2u && !a.sizes.empty();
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

struct GpuClock {
    ComPtr<ID3D12QueryHeap> heap;
    ComPtr<ID3D12Resource>  rb;
    uint64_t freq = 0;
    bool init(ID3D12Device* dev, ID3D12CommandQueue* q) {
        if (FAILED(q->GetTimestampFrequency(&freq)) || freq == 0ull) { return false; }
        D3D12_QUERY_HEAP_DESC hd{};
        hd.Type = D3D12_QUERY_HEAP_TYPE_TIMESTAMP;
        hd.Count = 2u;
        if (FAILED(dev->CreateQueryHeap(&hd, IID_PPV_ARGS(&heap)))) { return false; }
        D3D12_HEAP_PROPERTIES hp{};
        hp.Type = D3D12_HEAP_TYPE_READBACK;
        D3D12_RESOURCE_DESC bd{};
        bd.Dimension = D3D12_RESOURCE_DIMENSION_BUFFER;
        bd.Width = 16; bd.Height = 1; bd.DepthOrArraySize = 1; bd.MipLevels = 1;
        bd.Format = DXGI_FORMAT_UNKNOWN; bd.SampleDesc.Count = 1;
        bd.Layout = D3D12_TEXTURE_LAYOUT_ROW_MAJOR;
        return SUCCEEDED(dev->CreateCommittedResource(&hp, D3D12_HEAP_FLAG_NONE, &bd,
                   D3D12_RESOURCE_STATE_COPY_DEST, nullptr, IID_PPV_ARGS(&rb)));
    }
    void begin(ID3D12GraphicsCommandList* l) {
        l->EndQuery(heap.Get(), D3D12_QUERY_TYPE_TIMESTAMP, 0u);
    }
    void end(ID3D12GraphicsCommandList* l) {
        l->EndQuery(heap.Get(), D3D12_QUERY_TYPE_TIMESTAMP, 1u);
        l->ResolveQueryData(heap.Get(), D3D12_QUERY_TYPE_TIMESTAMP, 0u, 2u, rb.Get(), 0u);
    }
    bool read(double& ms) {
        void* p = nullptr;
        if (FAILED(rb->Map(0, nullptr, &p)) || p == nullptr) { return false; }
        const uint64_t* ts = static_cast<const uint64_t*>(p);
        const bool ok = ts[1] > ts[0];
        if (ok) { ms = static_cast<double>(ts[1] - ts[0]) * 1000.0 / static_cast<double>(freq); }
        rb->Unmap(0, nullptr);
        return ok;
    }
};

struct Pct { double p50 = 0.0, p95 = 0.0, mx = 0.0; };

Pct Percentiles(std::vector<double> v) {
    Pct out{};
    if (v.empty()) { return out; }
    std::sort(v.begin(), v.end());
    auto at = [&](double q) {
        const double pos = q * static_cast<double>(v.size() - 1);
        const size_t i = static_cast<size_t>(pos);
        const double frac = pos - static_cast<double>(i);
        const double a = v[i];
        const double b = (i + 1 < v.size()) ? v[i + 1] : v.back();
        return a + (b - a) * frac;
    };
    out.p50 = at(0.50);
    out.p95 = at(0.95);
    out.mx = v.back();
    return out;
}

}  // namespace

namespace {

// 4x4 网格采样（16 点）→ 用于 DISTINCT 与时间位置自验。
bool ReadSamples(ID3D12Device* dev, ID3D12CommandQueue* q, ID3D12Resource* tex,
                 DXGI_FORMAT fmt, UINT w, UINT h, D3D12_RESOURCE_STATES cur,
                 uint32_t* out, int n) {
    if (tex == nullptr || out == nullptr || n <= 0 || n > 16) { return false; }
    const UINT pitch = D3D12_TEXTURE_DATA_PITCH_ALIGNMENT;
    D3D12_HEAP_PROPERTIES hp{};
    hp.Type = D3D12_HEAP_TYPE_READBACK;
    D3D12_RESOURCE_DESC bd{};
    bd.Dimension = D3D12_RESOURCE_DIMENSION_BUFFER;
    bd.Width = static_cast<UINT64>(pitch) * static_cast<UINT64>(n);
    bd.Height = 1; bd.DepthOrArraySize = 1; bd.MipLevels = 1;
    bd.Format = DXGI_FORMAT_UNKNOWN; bd.SampleDesc.Count = 1;
    bd.Layout = D3D12_TEXTURE_LAYOUT_ROW_MAJOR;
    ComPtr<ID3D12Resource> rb;
    if (FAILED(dev->CreateCommittedResource(&hp, D3D12_HEAP_FLAG_NONE, &bd,
                                            D3D12_RESOURCE_STATE_COPY_DEST, nullptr,
                                            IID_PPV_ARGS(&rb)))) {
        return false;
    }
    ComPtr<ID3D12CommandAllocator> ca;
    if (FAILED(dev->CreateCommandAllocator(D3D12_COMMAND_LIST_TYPE_DIRECT, IID_PPV_ARGS(&ca)))) {
        return false;
    }
    ComPtr<ID3D12GraphicsCommandList> cl;
    if (FAILED(dev->CreateCommandList(0, D3D12_COMMAND_LIST_TYPE_DIRECT, ca.Get(), nullptr,
                                      IID_PPV_ARGS(&cl)))) {
        return false;
    }
    Bar(cl.Get(), tex, cur, D3D12_RESOURCE_STATE_COPY_SOURCE);
    const int kGrid = 4;
    for (int i = 0; i < n; ++i) {
        const int gx = i % kGrid, gy = i / kGrid;
        const UINT px = std::min<UINT>(w - 1u, static_cast<UINT>(
            (static_cast<double>(w) * (gx + 0.5)) / kGrid));
        const UINT py = std::min<UINT>(h - 1u, static_cast<UINT>(
            (static_cast<double>(h) * (gy + 0.5)) / kGrid));
        D3D12_TEXTURE_COPY_LOCATION dst{};
        dst.pResource = rb.Get();
        dst.Type = D3D12_TEXTURE_COPY_TYPE_PLACED_FOOTPRINT;
        dst.PlacedFootprint.Offset = static_cast<UINT64>(pitch) * static_cast<UINT64>(i);
        dst.PlacedFootprint.Footprint.Format = fmt;
        dst.PlacedFootprint.Footprint.Width = 1;
        dst.PlacedFootprint.Footprint.Height = 1;
        dst.PlacedFootprint.Footprint.Depth = 1;
        dst.PlacedFootprint.Footprint.RowPitch = pitch;
        D3D12_TEXTURE_COPY_LOCATION src{};
        src.pResource = tex;
        src.Type = D3D12_TEXTURE_COPY_TYPE_SUBRESOURCE_INDEX;
        src.SubresourceIndex = 0;
        D3D12_BOX box{};
        box.left = px; box.top = py; box.front = 0;
        box.right = px + 1u; box.bottom = py + 1u; box.back = 1;
        cl->CopyTextureRegion(&dst, 0, 0, 0, &src, &box);
    }
    Bar(cl.Get(), tex, D3D12_RESOURCE_STATE_COPY_SOURCE, cur);
    if (FAILED(cl->Close())) { return false; }
    ID3D12CommandList* ls[1] = { cl.Get() };
    q->ExecuteCommandLists(1, ls);
    ComPtr<ID3D12Fence> fe;
    if (FAILED(dev->CreateFence(0, D3D12_FENCE_FLAG_NONE, IID_PPV_ARGS(&fe)))) { return false; }
    HANDLE ev = CreateEventA(nullptr, FALSE, FALSE, nullptr);
    if (ev == nullptr) { return false; }
    (void)q->Signal(fe.Get(), 1u);
    if (fe->GetCompletedValue() < 1u) {
        (void)fe->SetEventOnCompletion(1u, ev);
        (void)WaitForSingleObject(ev, 5000u);
    }
    CloseHandle(ev);
    void* p = nullptr;
    if (FAILED(rb->Map(0, nullptr, &p)) || p == nullptr) { return false; }
    for (int i = 0; i < n; ++i) {
        out[i] = *reinterpret_cast<const uint32_t*>(
            static_cast<const uint8_t*>(p) + static_cast<size_t>(pitch) * static_cast<size_t>(i));
    }
    rb->Unmap(0, nullptr);
    return true;
}

}  // namespace

namespace {

// ---------------------------------------------------------------- main

int Run(int argc, char** argv) {
    Args args;
    if (!ParseArgs(argc, argv, args)) { Usage(); return 2; }
    (void)SetConsoleOutputCP(CP_UTF8);

    std::vector<FrameIn> man;
    std::string merr;
    if (!LoadManifest(args.manifest, man, merr)) {
        std::printf("[bench] manifest 解析失败或没有有效帧: %s (%s)\n",
                    args.manifest.c_str(), merr.c_str());
        return 2;
    }
    const FrameIn& f0 = man.front();
    const uint32_t W = f0.color.sw, H = f0.color.sh;
    const bool use_hudless = !args.no_hudless && f0.hasHudless;
    if (W < 64u || H < 64u) { std::printf("[bench] colour 尺寸异常 %ux%u\n", W, H); return 2; }
    if (f0.mv.raw.empty() || f0.depth.raw.empty()) {
        std::printf("[bench] manifest 缺 mv 或 depth：XeFG 的 Execute 需要两者\n");
        return 5;
    }
    std::printf("[bench] frames=%llu colour=%ux%u fmt=%d hudless=%d k=%u sizes=%llu\n",
                static_cast<unsigned long long>(man.size()), W, H,
                static_cast<int>(f0.color.fmt.dxgi), use_hudless ? 1 : 0, args.k,
                static_cast<unsigned long long>(args.sizes.size()));
    std::fflush(stdout);

    // ---- device / queue
    ComPtr<IDXGIFactory4> fac;
    if (FAILED(CreateDXGIFactory1(IID_PPV_ARGS(&fac)))) {
        std::printf("[bench] CreateDXGIFactory1 失败\n");
        return 3;
    }
    ComPtr<ID3D12Device> dev;
    ComPtr<IDXGIAdapter1> chosen;
    {
        // 先枚举并把所有适配器打印出来（多卡机器上便于用 --adapter/--vendor 选）
        struct Cand { ComPtr<IDXGIAdapter1> a; DXGI_ADAPTER_DESC1 d; int idx; };
        std::vector<Cand> cands;
        for (UINT i = 0;; ++i) {
            ComPtr<IDXGIAdapter1> a;
            if (fac->EnumAdapters1(i, &a) == DXGI_ERROR_NOT_FOUND) { break; }
            DXGI_ADAPTER_DESC1 d{};
            a->GetDesc1(&d);
            cands.push_back({ a, d, static_cast<int>(i) });
            std::wprintf(L"[bench] adapter[%d]: %s vendor=0x%04X vram=%llu MB flags=0x%X\n",
                         static_cast<int>(i), d.Description, d.VendorId,
                         static_cast<unsigned long long>(d.DedicatedVideoMemory / (1024ull * 1024ull)),
                         static_cast<unsigned>(d.Flags));
        }
        std::fflush(stdout);
        // 选择：--adapter 优先，其次 --vendor，最后第一张能建设备的非软件适配器
        auto try_create = [&](const Cand& c) -> bool {
            if ((c.d.Flags & DXGI_ADAPTER_FLAG_SOFTWARE) != 0) { return false; }
            if (SUCCEEDED(D3D12CreateDevice(c.a.Get(), D3D_FEATURE_LEVEL_11_0, IID_PPV_ARGS(&dev)))) {
                chosen = c.a;
                std::wprintf(L"[bench] using adapter[%d]: %s (vendor=0x%04X)\n",
                             c.idx, c.d.Description, c.d.VendorId);
                return true;
            }
            dev.Reset();
            return false;
        };
        if (args.adapter >= 0) {
            for (const Cand& c : cands) {
                if (c.idx == args.adapter && try_create(c)) { break; }
            }
        } else if (args.vendor != 0u) {
            for (const Cand& c : cands) {
                if (c.d.VendorId == args.vendor && try_create(c)) { break; }
            }
        } else {
            for (const Cand& c : cands) {
                if (try_create(c)) { break; }
            }
        }
    }
    if (dev == nullptr) { std::printf("[bench] 没有可用的 D3D12 适配器\n"); return 3; }
    std::fflush(stdout);

    D3D12_COMMAND_QUEUE_DESC qd{};
    qd.Type = D3D12_COMMAND_LIST_TYPE_DIRECT;
    ComPtr<ID3D12CommandQueue> queue;
    if (FAILED(dev->CreateCommandQueue(&qd, IID_PPV_ARGS(&queue)))) { return 3; }
    ComPtr<ID3D12Fence> fence;
    if (FAILED(dev->CreateFence(0, D3D12_FENCE_FLAG_NONE, IID_PPV_ARGS(&fence)))) { return 3; }
    HANDLE ev = CreateEventA(nullptr, FALSE, FALSE, nullptr);
    if (ev == nullptr) { return 3; }
    uint64_t fval = 0;

    // ---- libxess_fg + 内部 API
    HMODULE dll = GetModuleHandleA("libxess_fg.dll");
    if (dll == nullptr) { dll = LoadLibraryA("libxess_fg.dll"); }
    if (dll == nullptr) { std::printf("[bench] 找不到 libxess_fg.dll\n"); return 4; }
    Api api{};
    std::string why;
    if (!Resolve(dll, api, why)) {
        std::printf("[bench] Resolve FAILED: %s\n", why.c_str());
        return 4;
    }
    std::printf("[bench] xefg profile=%s version=%s\n", api.family, ProfileVersion(api));

    // ---- ported MFG model（必须在解锁之前、Init 之前；与生产端一致）
    const uint32_t want_interp = (args.k > 1u) ? (args.k - 1u) : 1u;
    bool ported = false;
    if (args.mfg_port) {
        std::filesystem::path dir;
        wchar_t exePath[MAX_PATH]{};
        if (GetModuleFileNameW(nullptr, exePath, MAX_PATH) > 0) {
            const std::filesystem::path cand =
                std::filesystem::path(exePath).parent_path() / L"xefg_programs";
            if (std::filesystem::is_regular_file(cand / L"programs.tsv")) { dir = cand; }
        }
        if (dir.empty()) {
            std::printf("[bench] --mfg-port: xefg_programs 未找到（应与 exe 同目录）\n");
        } else {
            xefg_mfg::SetDataRoot(dir);
            UINT vendor = 0u;
            DXGI_ADAPTER_DESC1 ad{};
            if (chosen != nullptr && SUCCEEDED(chosen->GetDesc1(&ad))) { vendor = ad.VendorId; }
            std::string perr;
            ported = xefg_mfg::Install(dll, vendor, &perr, /*replaceAllIntel=*/false);
            std::printf("[bench] port install -> %s (%s) vendor=0x%04X\n",
                        ported ? "ok" : "FAILED", perr.c_str(), vendor);
        }
        std::fflush(stdout);
    }
    const uint32_t init_capacity =
        (args.capacity != 0u) ? args.capacity
                              : ((ported || args.mfg_port) ? mgpu::fg::kXefgCapacity : want_interp);
    if (init_capacity >= 2u) {
        HMODULE ll = GetModuleHandleW(L"libxell.dll");
        if (ll == nullptr) { ll = LoadLibraryA("libxell.dll"); }
        std::string uerr;
        if (mgpu::fg::xefg_unlock::apply(dll, ll, init_capacity, &uerr, /*keep2x=*/!ported)) {
            std::printf("[bench] unlock MFG: capacity=%u keep2x=%d ok\n",
                        init_capacity, ported ? 0 : 1);
        } else {
            std::printf("[bench] unlock MFG FAILED: %s\n", uerr.c_str());
        }
        std::fflush(stdout);
    }

    // ---- colour → R10 PQ（一次；可落盘缓存）
    const bool color_fp16 = (f0.color.fmt.dxgi == DXGI_FORMAT_R16G16B16A16_FLOAT);
    const DXGI_FORMAT bbFmt = color_fp16 ? DXGI_FORMAT_R10G10B10A2_UNORM : f0.color.fmt.dxgi;
    std::vector<std::vector<uint8_t>> r10_cache;
    if (color_fp16) {
        r10_cache.resize(man.size());
        const double tc0 = NowMs();
        uint64_t conv = 0, loaded = 0;
        for (size_t i = 0; i < man.size(); ++i) {
            std::string cachePath;
            if (!args.r10_cache.empty()) {
                cachePath = args.r10_cache + "\\f" + std::to_string(i) + "_colour_r10.raw";
            }
            const size_t want = static_cast<size_t>(W) * H * 4u;
            if (!cachePath.empty() && ReadFileVec(cachePath, r10_cache[i]) &&
                r10_cache[i].size() == want) {
                ++loaded;
                continue;
            }
            r10_cache[i] = ColorToR10Pq(man[i].color.raw, W, H);
            ++conv;
            if (!cachePath.empty()) {
                FILE* wf = std::fopen(cachePath.c_str(), "wb");
                if (wf != nullptr) {
                    std::fwrite(r10_cache[i].data(), 1, r10_cache[i].size(), wf);
                    std::fclose(wf);
                }
            }
        }
        std::printf("[bench] colour FP16->R10PQ: %llu frames (conv=%llu cached=%llu) %.0f ms\n",
                    static_cast<unsigned long long>(man.size()),
                    static_cast<unsigned long long>(conv),
                    static_cast<unsigned long long>(loaded), NowMs() - tc0);
        std::fflush(stdout);
    }

    FILE* csv = nullptr;
    if (!args.csv.empty()) {
        csv = std::fopen(args.csv.c_str(), "wb");
        if (csv != nullptr) {
            std::fprintf(csv, "case,k,mv_pct,mv_w,mv_h,dp_w,dp_h,hudless,noise,n,"
                              "gpu_p50,gpu_p95,gpu_max,cpu_p50,cpu_max\n");
        }
    }

    const uint32_t interp = args.k - 1u;
    const D3D12_RESOURCE_STATES stIn = D3D12_RESOURCE_STATE_NON_PIXEL_SHADER_RESOURCE;
    const int nfr = static_cast<int>(man.size());
    int case_no = 0;

    for (const int pct : args.sizes) {
        const uint32_t mvW = std::max<uint32_t>(64u, f0.mv.sw * static_cast<uint32_t>(pct) / 100u);
        const uint32_t mvH = std::max<uint32_t>(64u, f0.mv.sh * static_cast<uint32_t>(pct) / 100u);
        const uint32_t dpW = std::max<uint32_t>(64u, f0.depth.sw * static_cast<uint32_t>(pct) / 100u);
        const uint32_t dpH = std::max<uint32_t>(64u, f0.depth.sh * static_cast<uint32_t>(pct) / 100u);

        Handle ctx = nullptr;
        int32_t rc = api.CreateContext(dev.Get(), &ctx);
        if (rc != 0 || ctx == nullptr) {
            std::printf("[bench] CreateContext -> %d (%s)\n", rc, ResultText(rc));
            continue;
        }
        InitParams ip{};
        ip.width = W; ip.height = H; ip.format = static_cast<uint32_t>(bbFmt);
        ip.flags = 0u;
        ip.maxInterpolatedFrames = init_capacity;
        // ★ 与生产端 own_presenter_win.cpp:634-635 一致：node mask 必须 1/1
        ip.creationNodeMask = 1u;
        ip.visibleNodeMask = 1u;
        ip.uiMode = use_hudless ? 4u : 1u;
        rc = api.Init(ctx, ip);
        if (rc != 0) {
            std::printf("[bench] Init(k=%u interp=%u uiMode=%u cap=%u) -> %d (%s)\n",
                        args.k, interp, ip.uiMode, init_capacity, rc, ResultText(rc));
            (void)api.Destroy(ctx);
            continue;
        }
        std::printf("[bench] Init ok: cap=%u interp=%u uiMode=%u\n",
                    init_capacity, interp, ip.uiMode);
        std::fflush(stdout);

        // 资源：prev/cur 双槽 + **输出双缓冲**
        ComPtr<ID3D12Resource> col[2], mv[2], dep[2], hud[2];
        ComPtr<ID3D12Resource> outs[2][8];
        ID3D12Resource* outPtr[2][8] = {};
        std::vector<OutputBase> bases(interp, OutputBase{0u, 0u});
        bool tex_ok = true;
        for (int i = 0; i < 2; ++i) {
            col[i] = Tex(dev.Get(), W, H, bbFmt, stIn, false);
            mv[i]  = Tex(dev.Get(), mvW, mvH, f0.mv.fmt.dxgi, stIn, false);
            dep[i] = Tex(dev.Get(), dpW, dpH, f0.depth.fmt.dxgi, stIn, false);
            if (use_hudless) { hud[i] = Tex(dev.Get(), W, H, bbFmt, stIn, false); }
            tex_ok = tex_ok && col[i] && mv[i] && dep[i] && (!use_hudless || hud[i]);
        }
        for (int q = 0; q < 2; ++q) {
            for (uint32_t i = 0; i < interp && i < 8u; ++i) {
                outs[q][i] = Tex(dev.Get(), W, H, bbFmt,
                                 D3D12_RESOURCE_STATE_UNORDERED_ACCESS, true);
                tex_ok = tex_ok && outs[q][i];
                outPtr[q][i] = outs[q][i].Get();
            }
        }
        if (!tex_ok) {
            std::printf("[bench] case pct=%d 资源创建失败（%ux%u / mv %ux%u）\n",
                        pct, W, H, mvW, mvH);
            (void)api.Destroy(ctx);
            continue;
        }


        auto fill_frame = [&](Frame& fr, int slot) {
            fr = {};
            fr.backbuffer    = { col[slot].Get(), 0u, 0u, W, H };
            fr.depth         = { dep[slot].Get(), 0u, 0u, dpW, dpH };
            fr.motionVectors = { mv[slot].Get(), 0u, 0u, mvW, mvH };
            if (use_hudless && hud[slot]) {
                fr.hudless = { hud[slot].Get(), 0u, 0u, W, H };
            }
            for (int i = 0; i < 16; ++i) {
                fr.viewMatrix[i] = (i % 5 == 0) ? 1.0f : 0.0f;
                fr.projectionMatrix[i] = (i % 5 == 0) ? 1.0f : 0.0f;
            }
            fr.outputWidth = static_cast<float>(W);
            fr.outputHeight = static_cast<float>(H);
        };

        auto upload_slot = [&](ID3D12GraphicsCommandList* l, int slot, const FrameIn& f,
                               std::vector<ComPtr<ID3D12Resource>>& keep) {
            Bar(l, col[slot].Get(), stIn, D3D12_RESOURCE_STATE_COPY_DEST);
            if (color_fp16) {
                if (f.index >= 0 && static_cast<size_t>(f.index) < r10_cache.size()) {
                    (void)UploadTex(dev.Get(), l, col[slot].Get(),
                                    r10_cache[static_cast<size_t>(f.index)], W, H, 4, &keep);
                }
            } else {
                (void)UploadTex(dev.Get(), l, col[slot].Get(), f.color.raw, W, H,
                                f.color.fmt.bpp, &keep);
            }
            Bar(l, col[slot].Get(), D3D12_RESOURCE_STATE_COPY_DEST, stIn);
            const std::vector<uint8_t> mvs = (mvW == f.mv.sw && mvH == f.mv.sh)
                ? std::vector<uint8_t>() : Resample(f.mv, mvW, mvH);
            const std::vector<uint8_t> dps = (dpW == f.depth.sw && dpH == f.depth.sh)
                ? std::vector<uint8_t>() : Resample(f.depth, dpW, dpH);
            // ★ 数据内容试验：--mv-zero / --mv-mul / --depth-one
            const std::vector<uint8_t> mvin = MvVariant(mvs.empty() ? f.mv.raw : mvs,
                                                        mvW, mvH, f.mv.fmt, args.mv_zero, args.mv_mul);
            const std::vector<uint8_t> dpin = args.depth_one
                ? DepthOne(dps.empty() ? f.depth.raw : dps, dpW, dpH, f.depth.fmt)
                : std::vector<uint8_t>();
            Bar(l, mv[slot].Get(), stIn, D3D12_RESOURCE_STATE_COPY_DEST);
            (void)UploadTex(dev.Get(), l, mv[slot].Get(), mvin, mvW, mvH, f.mv.fmt.bpp, &keep);
            Bar(l, mv[slot].Get(), D3D12_RESOURCE_STATE_COPY_DEST, stIn);
            Bar(l, dep[slot].Get(), stIn, D3D12_RESOURCE_STATE_COPY_DEST);
            (void)UploadTex(dev.Get(), l, dep[slot].Get(),
                            args.depth_one ? dpin : (dps.empty() ? f.depth.raw : dps),
                            dpW, dpH, f.depth.fmt.bpp, &keep);
            Bar(l, dep[slot].Get(), D3D12_RESOURCE_STATE_COPY_DEST, stIn);
            if (use_hudless && hud[slot] && f.hasHudless) {
                Bar(l, hud[slot].Get(), stIn, D3D12_RESOURCE_STATE_COPY_DEST);
                (void)UploadTex(dev.Get(), l, hud[slot].Get(), f.hudless.raw, W, H,
                                f.hudless.fmt.bpp, &keep);
                Bar(l, hud[slot].Get(), D3D12_RESOURCE_STATE_COPY_DEST, stIn);
            }
        };

        // 每槽一套 allocator/list/计时器 ⇒ 可流水（不在每帧末尾等 GPU）
        ComPtr<ID3D12CommandAllocator> palloc[2];
        ComPtr<ID3D12GraphicsCommandList> plist[2];
        GpuClock pclock[2];
        bool pclock_ok[2] = { false, false };
        bool ppending[2] = { false, false };
        uint64_t pslot_fval[2] = { 0u, 0u };
        std::vector<ComPtr<ID3D12Resource>> pkeep[2];
        for (int s = 0; s < 2; ++s) {
            (void)dev->CreateCommandAllocator(D3D12_COMMAND_LIST_TYPE_DIRECT,
                                              IID_PPV_ARGS(&palloc[s]));
            if (palloc[s] != nullptr) {
                (void)dev->CreateCommandList(0, D3D12_COMMAND_LIST_TYPE_DIRECT,
                                             palloc[s].Get(), nullptr, IID_PPV_ARGS(&plist[s]));
                if (plist[s] != nullptr) { (void)plist[s]->Close(); }
            }
            pclock_ok[s] = pclock[s].init(dev.Get(), queue.Get());
        }


        std::vector<double> gpu_ms, cpu_ms;
        gpu_ms.reserve(static_cast<size_t>(args.frames));
        cpu_ms.reserve(static_cast<size_t>(args.frames));
        const double t_case0 = NowMs();
        for (int it = -args.warmup;
             (it < args.frames) ||
             (args.seconds > 0 && (NowMs() - t_case0) < static_cast<double>(args.seconds) * 1000.0);
             ++it) {
            const int fi = ((it % nfr) + nfr) % nfr;
            const int slot = static_cast<int>(static_cast<unsigned>(it) & 1u);
            const int pslot = slot ^ 1;
            const FrameIn& f = man[static_cast<size_t>(fi)];

            if (pslot_fval[slot] != 0u && fence->GetCompletedValue() < pslot_fval[slot]) {
                (void)fence->SetEventOnCompletion(pslot_fval[slot], ev);
                (void)WaitForSingleObject(ev, 10000u);
            }
            if (ppending[slot]) {
                double ms = 0.0;
                if (pclock_ok[slot] && pclock[slot].read(ms)) { gpu_ms.push_back(ms); }
                ppending[slot] = false;
            }
            if (palloc[slot] == nullptr || plist[slot] == nullptr) { break; }
            std::vector<ComPtr<ID3D12Resource>>& keep = pkeep[slot];
            keep.clear();
            (void)palloc[slot]->Reset();
            (void)plist[slot]->Reset(palloc[slot].Get(), nullptr);
            ID3D12GraphicsCommandList* cl = plist[slot].Get();
            upload_slot(cl, slot, f, keep);
            if (it == -args.warmup) {
                const int pi = ((fi - 1) % nfr + nfr) % nfr;
                upload_slot(cl, pslot, man[static_cast<size_t>(pi)], keep);
            }

            ExecuteParams ep{};
            fill_frame(ep.previous, pslot);
            fill_frame(ep.current, slot);
            // 与生产端一致：previous/current 同一个 jitter；mv_scale 有 !=0 兜底
            const double msx = (f.msx != 0.0) ? f.msx : 1.0;
            const double msy = (f.msy != 0.0) ? f.msy : 1.0;
            ep.previous.jitterX = static_cast<float>(f.jx);
            ep.previous.jitterY = static_cast<float>(f.jy);
            ep.current.jitterX  = static_cast<float>(f.jx);
            ep.current.jitterY  = static_cast<float>(f.jy);
            ep.previous.motionVectorScaleX = static_cast<float>(msx);
            ep.previous.motionVectorScaleY = static_cast<float>(msy);
            ep.current.motionVectorScaleX  = static_cast<float>(msx);
            ep.current.motionVectorScaleY  = static_cast<float>(msy);
            ep.outputs = outPtr[slot];
            ep.outputBases = bases.data();
            ep.interpolatedFrames = static_cast<uint8_t>(interp);
            ep.uiComposition = use_hudless ? 1u : 0u;
            ep.firstOutput = 0u;
            ep.outputCount = 0u;

            if (pclock_ok[slot]) { pclock[slot].begin(cl); }
            const double t0 = NowMs();
            rc = api.Execute(ctx, cl, ep);
            const double dt_cpu = NowMs() - t0;
            if (pclock_ok[slot]) { pclock[slot].end(cl); }
            if (rc != 0) {
                std::printf("[bench] Execute(k=%u pct=%d interp=%u) -> %d (%s)\n",
                            args.k, pct, interp, rc, ResultText(rc));
                break;
            }
            (void)cl->Close();
            ID3D12CommandList* ls[1] = { cl };
            queue->ExecuteCommandLists(1, ls);
            ++fval;
            (void)queue->Signal(fence.Get(), fval);
            pslot_fval[slot] = fval;
            if (it >= 0 && pclock_ok[slot]) { ppending[slot] = true; }
            if (it >= 0) { cpu_ms.push_back(dt_cpu); }

            const HRESULT rr = dev->GetDeviceRemovedReason();
            if (FAILED(rr)) {
                std::printf("[bench] DEVICE REMOVED 0x%08lX (k=%u pct=%d frame=%d)\n",
                            static_cast<unsigned long>(rr), args.k, pct, fi);
                break;
            }
        }

        for (int s = 0; s < 2; ++s) {
            if (pslot_fval[s] != 0u && fence->GetCompletedValue() < pslot_fval[s]) {
                (void)fence->SetEventOnCompletion(pslot_fval[s], ev);
                (void)WaitForSingleObject(ev, 10000u);
            }
            if (ppending[s]) {
                double ms = 0.0;
                if (pclock_ok[s] && pclock[s].read(ms)) { gpu_ms.push_back(ms); }
                ppending[s] = false;
            }
        }


        // ---- 自验：① 输出是否 DISTINCT；② 插值帧时间位置是否单调
        {
            const int NS = 16;
            uint32_t sp[16]{}, sc[16]{}, so[8][16]{};
            const int last_slot = static_cast<int>(
                static_cast<unsigned>(args.frames > 0 ? args.frames - 1 : 0) & 1u);
            const int prev_slot = last_slot ^ 1;
            bool okall = ReadSamples(dev.Get(), queue.Get(), col[prev_slot].Get(), bbFmt, W, H,
                                     stIn, sp, NS) &&
                         ReadSamples(dev.Get(), queue.Get(), col[last_slot].Get(), bbFmt, W, H,
                                     stIn, sc, NS);
            for (uint32_t i = 0; i < interp && i < 8u; ++i) {
                okall = ReadSamples(dev.Get(), queue.Get(), outPtr[last_slot][i], bbFmt, W, H,
                                    D3D12_RESOURCE_STATE_UNORDERED_ACCESS, so[i], NS) && okall;
            }
            if (okall && interp >= 2u) {
                int n_diff = 0;
                for (uint32_t i = 1; i < interp; ++i) {
                    int d = 0;
                    for (int k = 0; k < NS; ++k) { d += (so[i][k] != so[i - 1u][k]) ? 1 : 0; }
                    if (d > 0) { ++n_diff; }
                }
                std::printf("[bench] 4X-VERDICT: %s (diffs=%d/%u)\n",
                            (n_diff > 0) ? "DISTINCT" : "IDENTICAL",
                            n_diff, static_cast<unsigned>(interp - 1u));
                double dp[8]{}, dc[8]{};
                for (uint32_t i = 0; i < interp && i < 8u; ++i) {
                    for (int k = 0; k < NS; ++k) {
                        dp[i] += std::abs(static_cast<int>(so[i][k] & 0x3FFu) -
                                          static_cast<int>(sp[k] & 0x3FFu));
                        dc[i] += std::abs(static_cast<int>(so[i][k] & 0x3FFu) -
                                          static_cast<int>(sc[k] & 0x3FFu));
                    }
                }
                std::printf("[bench] ORDER: d(prev)=");
                for (uint32_t i = 0; i < interp && i < 8u; ++i) { std::printf("%.0f ", dp[i]); }
                std::printf("| d(cur)=");
                for (uint32_t i = 0; i < interp && i < 8u; ++i) { std::printf("%.0f ", dc[i]); }
                // 判据：out0 最接近 previous、最后一张最接近 current
                //   ⇒ d(prev) 应**递增**、d(cur) 应**递减**（首末两点比较，容忍采样噪声）
                const uint32_t last = interp - 1u;
                const bool ok_prev = (dp[0] < dp[last]);
                const bool ok_cur  = (dc[0] > dc[last]);
                std::printf("| %s\n", (ok_prev && ok_cur)
                            ? "TEMPORAL-OK (ported MFG 在跑)"
                            : "TEMPORAL-BAD (疑似 2x x N 回退)");
            } else {
                std::printf("[bench] 4X-VERDICT: readback failed\n");
            }
            std::fflush(stdout);
        }

        const Pct pg = Percentiles(gpu_ms);
        const Pct pc = Percentiles(cpu_ms);
        std::printf("[bench] k=%u interp=%u cap=%u ported=%d pct=%3d mv=%ux%u dp=%ux%u "
                    "hud=%d noise=%d n=%llu "
                    "gpu p50=%.2f p95=%.2f max=%.2f | cpu p50=%.2f max=%.2f\n",
                    args.k, interp, init_capacity, ported ? 1 : 0, pct, mvW, mvH, dpW, dpH,
                    use_hudless ? 1 : 0, 0,
                    static_cast<unsigned long long>(gpu_ms.size()),
                    pg.p50, pg.p95, pg.mx, pc.p50, pc.mx);
        std::fflush(stdout);
        if (csv != nullptr) {
            std::fprintf(csv, "%d,%u,%d,%u,%u,%u,%u,%d,%d,%llu,%.3f,%.3f,%.3f,%.3f,%.3f\n",
                         ++case_no, args.k, pct, mvW, mvH, dpW, dpH,
                         use_hudless ? 1 : 0, 0,
                         static_cast<unsigned long long>(gpu_ms.size()),
                         pg.p50, pg.p95, pg.mx, pc.p50, pc.mx);
        }
        (void)api.Destroy(ctx);
    }

    if (csv != nullptr) { std::fclose(csv); }
    return 0;
}

}  // namespace

int main(int argc, char** argv) {
    return Run(argc, argv);
}
