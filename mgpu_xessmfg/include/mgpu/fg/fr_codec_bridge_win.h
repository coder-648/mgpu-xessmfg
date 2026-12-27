// ============================================================================
//  mgpu_xessmfg / include / mgpu / fg / fr_codec_bridge_win.h
//
//  `fr_codec_win.h` 的进程级桥：一个全局 FrCodecGpu + HLSL 定位 + 环境开关。
//  生产端 / 消费端各自 include 即可，调用形式：
//      if (fr_encode(cl, tex, state, slotBuf, w, h, depth)) { /* 已完成 */ }
//      else { /* 回退到原路径 */ }
//  开关：`MGPU_FR_CODEC=1` 全开 / `=d` 只开 depth / `=m` 只开 MV（默认关）。
//  HLSL：`fr_codec.hlsl` 放在 exe 同目录（或 exe/xefg_programs 上级），找不到就整条不启用。
// ============================================================================
#pragma once
#ifdef _WIN32
#ifndef NOMINMAX
#define NOMINMAX      // ★ 不能把 min/max 宏带进其他 TU（会破坏 std::max）
#endif
#include <windows.h>
#ifdef max
#undef max
#endif
#ifdef min
#undef min
#endif

#include <cstdarg>
#include <mutex>
#include <cstdlib>
#include <cstdio>
#include <fstream>
#include <string>

#include "mgpu/fg/fr_codec_win.h"

namespace mgpu::fg {

// 日志出口：producer 在 DLL 里 printf 会丢（游戏 stdout 不进我们的日志），
// 所以暴露一个 hook，producer 在自己的启动处把它指向 dbg()。
inline void (*fr_log_hook)(const char* line) = nullptr;

// ★★ 2026-12-13：FrCodecGpu 是**进程级单例且非线程安全**（`ring++` + 描述符堆写入）。
//   游戏里 encode 在 record 线程、decode 在消费端 PF/呈现线程都可能调；并发调用会
//   写出互相覆盖的描述符 ⇒ GPU 读到垃圾描述符 ⇒ device hung（工具是单线程，永远正常）。
inline std::mutex& fr_lock() { static std::mutex m; return m; }
inline void fr_log_line(const char* fmt, ...) {
    char buf[512]{};
    va_list ap;
    va_start(ap, fmt);
    (void)vsnprintf(buf, sizeof(buf), fmt, ap);
    va_end(ap);
    if (fr_log_hook != nullptr) { fr_log_hook(buf); }
    else { std::printf("%s\n", buf); std::fflush(stdout); }
}

inline FrCodecGpu& fr_codec() {
    static FrCodecGpu c;
    return c;
}

// ★ 2026-12-14（A：DepthFp16）：深度按 fp16 精度编码（-34% 字节 / ~70% tile 常量提前退出 /
//   最大相对距离误差 0.089%）。默认开，`MGPU_DEPTH_FP16=0` 可退回逐位无损深度。
inline bool fr_depth_fp16() {
    static const bool on = [] {
        const char* e = std::getenv("MGPU_DEPTH_FP16");
        return !(e != nullptr && e[0] == '0');
    }();
    return on;
}

// which: 0 = MV, 1 = depth
// 开关优先级：环境变量 MGPU_FR_CODEC → 同目录的 fr_codec.cfg（内容：1 / d / m）。
// ★ 为什么要文件：游戏常见由 Steam 重新拉起，环境变量会在那一步丢失；
//   文件放在 DLL 同目录，进程一定能读到。
inline const char* fr_switch() {
    static char cached[8]{};
    static bool inited = false;
    if (inited) { return cached[0] != 0 ? cached : nullptr; }
    inited = true;
    if (const char* e = std::getenv("MGPU_FR_CODEC"); e != nullptr && e[0] != 0) {
        cached[0] = e[0];
        return cached;
    }
    char exePath[MAX_PATH]{};
    if (GetModuleFileNameA(nullptr, exePath, MAX_PATH) != 0) {
        std::string dir(exePath);
        const size_t slash = dir.find_last_of("\\/");
        if (slash != std::string::npos) {
            dir = dir.substr(0, slash + 1) + "fr_codec.cfg";
            std::ifstream f(dir, std::ios::binary);
            if (f.good()) {
                std::string v;
                std::getline(f, v);
                f.close();
                if (!v.empty()) { cached[0] = v[0]; return cached; }
            }
        }
    }
    return nullptr;
}
inline bool fr_enabled(int which) {
    const char* e = fr_switch();
    if (e == nullptr) { return false; }
    if (e[0] == 'd' || e[0] == 'D') { return which == 1; }
    if (e[0] == 'm' || e[0] == 'M') { return which == 0; }
    return e[0] == '1';
}

inline std::string fr_read_hlsl() {
    char exePath[MAX_PATH]{};
    if (GetModuleFileNameA(nullptr, exePath, MAX_PATH) == 0) { return std::string(); }
    std::string dir(exePath);
    const size_t slash = dir.find_last_of("\\/");
    if (slash == std::string::npos) { return std::string(); }
    dir = dir.substr(0, slash + 1);
    for (int up = 0; up < 3; ++up) {
        const std::string cand = dir + "fr_codec.hlsl";
        std::ifstream f(cand, std::ios::binary);
        if (f.good()) {
            std::string src((std::istreambuf_iterator<char>(f)), std::istreambuf_iterator<char>());
            f.close();
            return src;
        }
        // 往上一级
        std::string parent(dir);
        if (!parent.empty() && (parent.back() == '\\' || parent.back() == '/')) { parent.pop_back(); }
        const size_t s2 = parent.find_last_of("\\/");
        if (s2 == std::string::npos) { break; }
        dir = parent.substr(0, s2 + 1);
    }
    return std::string();
}

inline bool fr_ready(ID3D12Device* dev) {
    FrCodecGpu& c = fr_codec();
    if (c.ready) { return true; }
    if (dev == nullptr) { return false; }
    static bool tried = false;
    static bool ok = false;
    if (tried) { return ok; }
    tried = true;
    const std::string hlsl = fr_read_hlsl();
    if (hlsl.empty()) {
        fr_log_line("[fr] fr_codec.hlsl not found next to the exe -> codec disabled");
        return false;
    }
    std::string err;
    ok = c.init(dev, hlsl, &err);
    fr_log_line("[fr] fr_codec init -> %s%s%s", ok ? "ok" : "FAILED",
                ok ? "" : " : ", ok ? "" : err.c_str());
    if (ok) {
        const bool want_f16 = fr_depth_fp16();
        c.depth_fp16 = want_f16 && c.depth_fp16_ready;
        fr_log_line("[fr] depth fp16 -> %s", c.depth_fp16 ? "ON" : (want_f16 ? "OFF (CSO missing)" : "OFF"));
    }
    return ok;
}

// ★ 2026-12-14（fr_direct）：lock_frame 式直写——encode 直接 UAV 写共享槽，槽保持 COMMON；
//   无 staging、无 DMA。调用方不能再用 packed 解码（线格式是旧固定 stride）。
inline bool fr_encode_direct(ID3D12GraphicsCommandList* cl, ID3D12Device* dev, ID3D12Resource* src,
                             uint32_t state, ID3D12Resource* slotBuf, uint32_t w, uint32_t h,
                             bool depth) {
    if (!fr_enabled(depth ? 1 : 0)) { return false; }
    if (!fr_ready(dev)) { return false; }
    std::lock_guard<std::mutex> gk(fr_lock());
    const bool ok = fr_codec().encode(cl, src, state, slotBuf, w, h, depth, false, true);
    static int told = 0;
    if (ok && told < 3) { ++told; fr_log_line("[fr] encodeDirect %s %ux%u", depth ? "depth" : "mv", w, h); }
    return ok;
}

// ★ 2026-12-14（B：UI patch sparse）：R10 patch 直写共享槽 / R10 解码。
inline bool fr_encode_ui_direct(ID3D12GraphicsCommandList* cl, ID3D12Device* dev, ID3D12Resource* src,
                                uint32_t state, ID3D12Resource* slotBuf, uint32_t w, uint32_t h) {
    if (!(fr_enabled(0) || fr_enabled(1))) { return false; }
    if (!fr_ready(dev)) { return false; }
    std::lock_guard<std::mutex> gk(fr_lock());
    const bool ok = fr_codec().encode_ui_direct(cl, src, state, slotBuf, w, h);
    static int told = 0;
    if (ok && told < 3) { ++told; fr_log_line("[fr] encodeUiDirect %ux%u", w, h); }
    return ok;
}

inline bool fr_decode_ui(ID3D12GraphicsCommandList* cl, ID3D12Device* dev, ID3D12Resource* slot,
                         ID3D12Resource* dst, uint32_t w, uint32_t h) {
    if (!(fr_enabled(0) || fr_enabled(1))) { return false; }
    if (!fr_ready(dev)) { return false; }
    std::lock_guard<std::mutex> gk(fr_lock());
    return fr_codec().decode(cl, slot, dst, w, h, false, false, true);
}

// ★ 2026-12-28（UI 原图 RGBA8，XeFG uiMode=2）：游戏 UI tag（R8G8B8A8_UNORM_SRGB）直写共享槽 / 解码
inline bool fr_encode_ui8_direct(ID3D12GraphicsCommandList* cl, ID3D12Device* dev, ID3D12Resource* src,
                                 uint32_t state, ID3D12Resource* slotBuf, uint32_t w, uint32_t h) {
    if (!(fr_enabled(0) || fr_enabled(1))) { return false; }
    if (!fr_ready(dev)) { return false; }
    std::lock_guard<std::mutex> gk(fr_lock());
    const bool ok = fr_codec().encode_ui_direct(cl, src, state, slotBuf, w, h, true);
    static int told = 0;
    if (ok && told < 3) { ++told; fr_log_line("[fr] encodeUi8Direct %ux%u", w, h); }
    return ok;
}

inline bool fr_decode_ui8(ID3D12GraphicsCommandList* cl, ID3D12Device* dev, ID3D12Resource* slot,
                          ID3D12Resource* dst, uint32_t w, uint32_t h) {
    if (!(fr_enabled(0) || fr_enabled(1))) { return false; }
    if (!fr_ready(dev)) { return false; }
    std::lock_guard<std::mutex> gk(fr_lock());
    return fr_codec().decode(cl, slot, dst, w, h, false, false, true, false, true);
}

// ★ X1b：UI 解码 + LUT + HUDless 重建融合单 pass（槽 raw -> hud.out）
inline bool fr_decode_ui_final(ID3D12GraphicsCommandList* cl, ID3D12Device* dev, ID3D12Resource* slot,
                               ID3D12Resource* present, ID3D12Resource* lut3d,
                               ID3D12Resource* dst, uint32_t w, uint32_t h) {
    if (!(fr_enabled(0) || fr_enabled(1))) { return false; }
    if (!fr_ready(dev)) { return false; }
    std::lock_guard<std::mutex> gk(fr_lock());
    return fr_codec().decode_ui_final(cl, slot, present, lut3d, dst, w, h);
}

inline bool fr_encode(ID3D12GraphicsCommandList* cl, ID3D12Device* dev, ID3D12Resource* src,
                      uint32_t state, ID3D12Resource* slot, uint32_t w, uint32_t h, bool depth,
                      bool final_copy = true) {   // final_copy=false：只写私有 staging（生产端交给 COPY 引擎）
    if (!fr_enabled(depth ? 1 : 0)) { return false; }
    if (!fr_ready(dev)) { return false; }   // ★ 之前传的是 fr_codec().dev（还没 init 时为 null）→ 永远 false
    std::lock_guard<std::mutex> gk(fr_lock());
    const bool ok = fr_codec().encode(cl, src, state, slot, w, h, depth, final_copy);
    static int told_enc[2] = { 0, 0 };
    if (ok && told_enc[depth ? 1 : 0] < 3) {
        ++told_enc[depth ? 1 : 0];
        fr_log_line("[fr] encode %s %ux%u tiles=%llu", depth ? "depth" : "mv", w, h,
                    static_cast<unsigned long long>(FrCodecGpu::tiles(w, h)));
    }
    return ok;
}

inline bool fr_packed_enabled() {
    static const bool on = [] {
        const char* e = std::getenv("MGPU_FR_PACKED");
        return (e == nullptr) || (e[0] != '0');
    }();
    return on;
}

// ★ 2026-12-24（MV/DP 异步 DMA）：fr_direct 改走 packed wire + 本地 staging + COPY 引擎
//   异步 DMA；消费端 direct lane 直接从共享槽解 packed（省掉整槽 34MB 复制）。
//   两个进程必须同开关（run_2077_* 脚本同时导出给 game 与 consumer）。
inline bool fr_direct_packed_enabled() {
    static const bool on = [] {
        const char* e = std::getenv("MGPU_MVDP_DMA");
        return (e != nullptr) && (e[0] == '1');
    }();
    return on;
}

// 紧凑线格式是否可用（CSO 齐 + 没被 env 关掉）。调用前需 fr_ready(dev) 已成功。
inline bool fr_packed_ready(ID3D12Device* dev) {
    if (!fr_packed_enabled()) { return false; }
    if (!fr_ready(dev)) { return false; }
    return fr_codec().packed_ready;
}

// ★ 2026-12-19（stream 颜色压缩）：R10 full-frame（不稀疏）直写共享槽 / 解码 / coded 统计
inline bool fr_colour_ready(ID3D12Device* dev) {
    return fr_ready(dev) && fr_codec().colour_ready;
}
inline bool fr_encode_colour_direct(ID3D12GraphicsCommandList* cl, ID3D12Device* dev,
                                    ID3D12Resource* src, uint32_t state,
                                    ID3D12Resource* slotBuf, uint32_t w, uint32_t h) {
    if (!(fr_enabled(0) || fr_enabled(1))) { return false; }
    if (!fr_ready(dev)) { return false; }
    std::lock_guard<std::mutex> gk(fr_lock());
    const bool ok = fr_codec().encode_colour_direct(cl, src, state, slotBuf, w, h);
    static int told = 0;
    if (ok && told < 3) { ++told; fr_log_line("[fr] encodeColourDirect %ux%u", w, h); }
    return ok;
}
inline bool fr_decode_colour(ID3D12GraphicsCommandList* cl, ID3D12Device* dev,
                             ID3D12Resource* slot, ID3D12Resource* dst, uint32_t w, uint32_t h) {
    if (!(fr_enabled(0) || fr_enabled(1))) { return false; }
    if (!fr_ready(dev)) { return false; }
    std::lock_guard<std::mutex> gk(fr_lock());
    {
        static const bool s_dbg = [] {
            const char* e = std::getenv("MGPU_DEBUG_DECODE_COLOUR");
            return e != nullptr && e[0] == '1';
        }();
        if (s_dbg) {
            static int told = 0;
            if (told < 3) {
                ++told;
                std::printf("[dbg-dec] ui_ready=%d ready=%d dec_ui=%p rs=%p dst=%p fmt=%u slot=%p bytes=%llu\n",
                            fr_codec().ui_ready ? 1 : 0, fr_codec().ready ? 1 : 0,
                            static_cast<void*>(fr_codec().dec_ui.Get()),
                            static_cast<void*>(fr_codec().rs_dec.Get()),
                            static_cast<void*>(dst),
                            dst ? static_cast<unsigned>(dst->GetDesc().Format) : 0u,
                            static_cast<void*>(slot),
                            static_cast<unsigned long long>(slot ? slot->GetDesc().Width : 0ull));
                std::fflush(stdout);
            }
        }
    }
    const bool ok = fr_codec().decode(cl, slot, dst, w, h, false, false, true);
    static int told = 0;
    if (ok && told < 3) { ++told; fr_log_line("[fr] decodeColour %ux%u", w, h); }
    return ok;
}
// ★ 2026-12-25（packed colour wire）：颜色 v3 紧凑线格式（packed 布局，DMA 只拷 coded 字节）。
//   开关 `MGPU_COLOUR_PACKED=1`（producer + consumer 必须同开关）+ 两个新 CSO
//   （fr_encode10op / fr_decode10p）齐才启用；否则调用方回退整槽 31.9MiB 路径。
inline bool fr_colour_packed_ready(ID3D12Device* dev) {
    static const bool on = [] {
        // 必须同时开 MGPU_COLOUR_PACKED=1 **和** MGPU_COLOUR_DMA=1：
        //   生产端只有 DMA 分支（staging + 异步拷贝）才走 packed 布局，两端必须一致。
        const char* p = std::getenv("MGPU_COLOUR_PACKED");
        const char* d = std::getenv("MGPU_COLOUR_DMA");
        return (p != nullptr) && (p[0] == '1') && (d != nullptr) && (d[0] == '1');
    }();
    if (!on) { return false; }
    if (!fr_ready(dev)) { return false; }
    return fr_codec().colour_packed_ready;
}
inline bool fr_encode_colour_packed(ID3D12GraphicsCommandList* cl, ID3D12Device* dev,
                                    ID3D12Resource* src, uint32_t state,
                                    ID3D12Resource* outBuf, uint32_t w, uint32_t h,
                                    ID3D12Resource* zero16, ID3D12Resource* hdrRb) {
    if (!(fr_enabled(0) || fr_enabled(1))) { return false; }
    if (!fr_colour_packed_ready(dev)) { return false; }
    std::lock_guard<std::mutex> gk(fr_lock());
    const bool ok = fr_codec().encode_colour_packed(cl, src, state, outBuf, w, h, zero16, hdrRb);
    static int told = 0;
    if (ok && told < 3) { ++told; fr_log_line("[fr] encodeColourPacked %ux%u", w, h); }
    return ok;
}
inline bool fr_decode_colour_packed(ID3D12GraphicsCommandList* cl, ID3D12Device* dev,
                                    ID3D12Resource* slot, ID3D12Resource* dst,
                                    uint32_t w, uint32_t h) {
    if (!(fr_enabled(0) || fr_enabled(1))) { return false; }
    if (!fr_colour_packed_ready(dev)) { return false; }
    std::lock_guard<std::mutex> gk(fr_lock());
    const bool ok = fr_codec().decode(cl, slot, dst, w, h, /*isDepth*/false,
                                      /*packed*/true, /*ui*/true, /*colourPacked*/true);
    static int told = 0;
    if (ok && told < 3) { ++told; fr_log_line("[fr] decodeColourPacked %ux%u", w, h); }
    return ok;
}

inline void fr_tilelen_tick_colour(ID3D12GraphicsCommandList* cl, ID3D12Device* dev) {
    if (!fr_ready(dev)) { return; }
    FrCodecGpu& c = fr_codec();
    static uint64_t last = 0ull;
    uint64_t b = 0ull;
    {
        std::lock_guard<std::mutex> gk(fr_lock());
        c.tilelen_tick(cl, 2);
        b = c.coded_ui_bytes();
        if (b == last || b == 0ull) { return; }
        last = b;
    }
    const double coded = static_cast<double>(b) / 1048576.0;
    const double raw = static_cast<double>(c.tl_tiles[2]) * 1024.0 / 1048576.0;
    fr_log_line("[fr] coded colour %.2f MB/frame (raw %.2f, %.2fx)", coded, raw,
                coded > 0.001 ? raw / coded : 0.0);
}

inline bool fr_encode_packed(ID3D12GraphicsCommandList* cl, ID3D12Device* dev, ID3D12Resource* src,
                             uint32_t state, ID3D12Resource* stage, uint32_t w, uint32_t h,
                             bool depth, ID3D12Resource* zero16, ID3D12Resource* hdrRb) {
    if (!fr_enabled(depth ? 1 : 0)) { return false; }
    if (!fr_ready(dev)) { return false; }
    std::lock_guard<std::mutex> gk(fr_lock());
    const bool ok = fr_codec().encode_packed(cl, src, state, stage, w, h, depth, zero16, hdrRb);
    static int told = 0;
    if (ok && told < 3) { ++told; fr_log_line("[fr] encodePacked %s %ux%u", depth ? "depth" : "mv", w, h); }
    return ok;
}

inline bool fr_decode_packed(ID3D12GraphicsCommandList* cl, ID3D12Device* dev, ID3D12Resource* slot,
                             ID3D12Resource* dst, uint32_t w, uint32_t h, bool depth) {
    if (!fr_enabled(depth ? 1 : 0)) { return false; }
    if (!fr_ready(dev)) { return false; }
    std::lock_guard<std::mutex> gk(fr_lock());
    const bool ok = fr_codec().decode(cl, slot, dst, w, h, depth, true);
    static int told = 0;
    if (ok && told < 3) { ++told; fr_log_line("[fr] decodePacked %s %ux%u", depth ? "depth" : "mv", w, h); }
    return ok;
}

// ★ 2026-12-14：真实 coded 字节（1Hz 读回 TileLen；每秒变化时打一行 `[fr] coded ...`）
inline void fr_tilelen_tick(ID3D12GraphicsCommandList* cl, ID3D12Device* dev, bool depth) {
    if (!fr_ready(dev)) { return; }
    FrCodecGpu& c = fr_codec();
    static uint64_t last[2] = { 0ull, 0ull };
    uint64_t b = 0ull;
    {
        std::lock_guard<std::mutex> gk(fr_lock());
        c.tilelen_tick(cl, depth);
        b = c.coded_bytes(depth);
        if (b == last[depth ? 1 : 0] || b == 0ull) { return; }
        last[depth ? 1 : 0] = b;
    }
    const int ds = depth ? 1 : 0;
    const double coded = static_cast<double>(b) / 1048576.0;
    const double raw = static_cast<double>(c.tl_tiles[ds]) * 1024.0 / 1048576.0;
    fr_log_line("[fr] coded %s %.2f MB/frame (raw %.2f, %.2fx)", depth ? "depth" : "mv   ",
                coded, raw, coded > 0.001 ? raw / coded : 0.0);
}
// ★ B（UI 支撑域 sparse）：UI 流真实 coded 字节（1Hz 读回 TileLen，流索引 2）
inline void fr_tilelen_tick_ui(ID3D12GraphicsCommandList* cl, ID3D12Device* dev) {
    if (!fr_ready(dev)) { return; }
    FrCodecGpu& c = fr_codec();
    static uint64_t last = 0ull;
    uint64_t b = 0ull;
    {
        std::lock_guard<std::mutex> gk(fr_lock());
        c.tilelen_tick(cl, 2);
        b = c.coded_ui_bytes();
        if (b == last || b == 0ull) { return; }
        last = b;
    }
    const double coded = static_cast<double>(b) / 1048576.0;
    const double raw = static_cast<double>(c.tl_tiles[2]) * 1024.0 / 1048576.0;
    fr_log_line("[fr] coded ui    %.2f MB/frame (raw %.2f, %.2fx)",
                coded, raw, coded > 0.001 ? raw / coded : 0.0);
}
inline uint64_t fr_coded_bytes(ID3D12Device* dev, bool depth) {
    if (!fr_ready(dev)) { return 0ull; }
    std::lock_guard<std::mutex> gk(fr_lock());
    return fr_codec().coded_bytes(depth);
}
// ★ colour / UI 流真实 coded 字节（同一 stream index 2；流色模式 UI slots=0）
inline uint64_t fr_coded_bytes_colour(ID3D12Device* dev) {
    if (!fr_ready(dev)) { return 0ull; }
    std::lock_guard<std::mutex> gk(fr_lock());
    return fr_codec().coded_ui_bytes();
}

inline bool fr_decode(ID3D12GraphicsCommandList* cl, ID3D12Device* dev, ID3D12Resource* slot,
                      ID3D12Resource* dst, uint32_t w, uint32_t h, bool depth) {
    if (!fr_enabled(depth ? 1 : 0)) { return false; }
    if (!fr_ready(dev)) { return false; }
    std::lock_guard<std::mutex> gk(fr_lock());
    const bool ok = fr_codec().decode(cl, slot, dst, w, h, depth);
    static int told_dec[2] = { 0, 0 };
    if (ok && told_dec[depth ? 1 : 0] < 3) {
        ++told_dec[depth ? 1 : 0];
        fr_log_line("[fr] decode %s %ux%u", depth ? "depth" : "mv", w, h);
    }
    return ok;
}

}  // namespace mgpu::fg
#endif  // _WIN32
