// ============================================================================
//  mgpu_xessmfg / fg / lossless_codec.h
//
//  **无损码流 v2.2（自有实现）**：与验证版 GPU kernel（fr_codec.hlsl）同一位流契约。
//
//  几何
//    tile = 32 x 8 像素（右/下边缘裁剪）；每像素 nw 个 u32：
//      MV RG16F = 1、depth R32 = 1、RGBA16F = 2、UI R10/RGBA8 = 1。
//    压缩侧每 tile 一个固定 264 字（1056 B）槽，`TileLen[t]` 记录实际字节数；
//    最坏 raw escape = 4 + pw*ph*nw*4 字节（nw=1 时 1028 <= 1056）。
//
//  逐 tile 位流（小端，LSB-first）
//    u32 header : bits0..5 = width(0..31)，bits6..7 = mode
//    mode 0 plain      : nw 个 absolute，然后 cnt 个值，每个 width bit
//    mode 1 exception  : nw 个 absolute，(cnt+31)/32 个 mask 字（字对齐），
//                        然后 cnt 个值：mask=1 -> 32 bit，mask=0 -> width bit
//    mode 2 raw escape : pw*ph*nw 个 u32 原样（无 absolutes）
//    mode 3 sparse     : 只有 4 B header；解码端把整块填 0（UI 空 tile）
//
//  预测器：每个 lane 独立；参考 = 左邻（x>tx），否则上邻（y>ty），否则 absolute；
//  残差 z = zigzag(mono(px) - mono(ref))。mono() 把位型映射成单调整数，
//  全程整数运算（NaN/Inf 位型不变），所以往返逐位精确。
//
//  该文件是**位流契约的 CPU 参考**：GPU encode/decode 着色器必须与之同构
//  （含 mode 选择与字节布局）。纯逻辑、可 Linux 单测。
// ============================================================================
#pragma once
#include <cstdint>
#include <cstring>
#include <algorithm>

namespace mgpu::fg {

inline constexpr uint32_t kCodecTileW      = 32u;
inline constexpr uint32_t kCodecTileH      = 8u;
inline constexpr uint32_t kCodecTilePixels = kCodecTileW * kCodecTileH;   // 256
inline constexpr uint32_t kCodecSlotWords  = 264u;                        // 1056 B
inline constexpr uint32_t kCodecSlotBytes  = kCodecSlotWords * 4u;

inline constexpr uint32_t kCodecModePlain  = 0u;
inline constexpr uint32_t kCodecModeExc    = 1u;
inline constexpr uint32_t kCodecModeRaw    = 2u;
inline constexpr uint32_t kCodecModeSparse = 3u;

// ---------------------------------------------------------------- primitives
inline uint32_t codec_mono(uint32_t v) {
    return (v >> 31) ? (v ^ 0xFFFFFFFFu) : (v ^ 0x80000000u);
}
inline uint32_t codec_unmono(uint32_t u) {
    return (u >> 31) ? (u ^ 0x80000000u) : (u ^ 0xFFFFFFFFu);
}
inline uint32_t codec_zigzag(uint32_t d) {
    return (d << 1) ^ ((d >> 31) ? 0xFFFFFFFFu : 0u);
}
inline uint32_t codec_unzigzag(uint32_t z) {
    return (z >> 1) ^ (0u - (z & 1u));
}
inline int codec_bitlen(uint32_t v) {
    int n = 0;
    while (v) { ++n; v >>= 1; }
    return n;
}

inline uint32_t codec_tiles_x(uint32_t w) { return (w + kCodecTileW - 1u) / kCodecTileW; }
inline uint32_t codec_tiles_y(uint32_t h) { return (h + kCodecTileH - 1u) / kCodecTileH; }

// 槽的**最坏**字节数（raw escape）。布局/镜像大小按它预留。
inline uint64_t codec_slot_bytes(uint32_t w, uint32_t h) {
    return static_cast<uint64_t>(codec_tiles_x(w)) * codec_tiles_y(h) * kCodecSlotBytes;
}

// ---------------------------------------------------------------- bit writer
struct CodecBitWriter {
    uint32_t* out = nullptr;
    uint32_t  wi = 0;
    uint64_t  acc = 0;
    int       nbits = 0;
    uint64_t  bits_used = 0;      // 真实写入的位数（不含末字填充）

    explicit CodecBitWriter(uint32_t* dst) : out(dst) {}

    void put(uint32_t v, int bits) {
        if (bits <= 0 || out == nullptr) { return; }
        const uint64_t mask = (bits >= 32) ? 0xFFFFFFFFull : ((1ull << bits) - 1ull);
        acc |= (static_cast<uint64_t>(v) & mask) << nbits;
        nbits += bits;
        bits_used += static_cast<uint64_t>(bits);
        while (nbits >= 32) {
            out[wi++] = static_cast<uint32_t>(acc & 0xFFFFFFFFull);
            acc >>= 32;
            nbits -= 32;
        }
    }
    void align() {
        if (out == nullptr) { return; }
        if (nbits > 0) {
            out[wi++] = static_cast<uint32_t>(acc & 0xFFFFFFFFull);
            acc = 0;
            nbits = 0;
        }
    }
    void word(uint32_t v) { align(); if (out) { out[wi++] = v; } bits_used += 32ull; }
    uint32_t bytes() const { return static_cast<uint32_t>((bits_used + 7ull) / 8ull); }
};

// ---------------------------------------------------------------- bit reader
struct CodecBitReader {
    const uint32_t* in = nullptr;
    uint32_t wi = 0;
    uint64_t acc = 0;
    int      nbits = 0;

    explicit CodecBitReader(const uint32_t* src) : in(src) {}

    uint32_t get(int bits) {
        if (bits <= 0 || in == nullptr) { return 0u; }
        while (nbits < bits) {
            acc |= static_cast<uint64_t>(in[wi++]) << nbits;
            nbits += 32;
        }
        const uint64_t mask = (bits >= 32) ? 0xFFFFFFFFull : ((1ull << bits) - 1ull);
        const uint32_t v = static_cast<uint32_t>(acc & mask);
        acc >>= bits;
        nbits -= bits;
        return v;
    }
    void align() { acc = 0; nbits = 0; }          // 丢弃当前字的剩余位
    uint32_t word() { align(); return in ? in[wi++] : 0u; }
};

// ---------------------------------------------------------------- plan
struct CodecTilePlan {
    uint32_t mode  = kCodecModePlain;
    uint32_t width = 0;
    uint32_t cnt   = 0;                        // (pw*ph-1)*nw
    uint32_t z[kCodecTilePixels * 2]{};        // 残差（最多 2 words/px）
    uint8_t  patch[kCodecTilePixels * 2]{};    // mode 1：1 = 32-bit 原值
};

// 由一块像素（tile 内按行优先，nw 个 u32/px）计算最优 mode/width。
// `src` 是整帧（w*h*nw，未 padding），tile 原点 (tx,ty)。
inline void codec_plan_tile(const uint32_t* src, uint32_t w, uint32_t h, uint32_t nw,
                            uint32_t tx, uint32_t ty, CodecTilePlan& p) {
    p.mode = kCodecModePlain;
    p.width = 0;
    p.cnt = 0;
    const uint32_t pw = std::min(kCodecTileW, w - tx);
    const uint32_t ph = std::min(kCodecTileH, h - ty);
    int hist[33] = {0};
    int wmax = 0;
    uint32_t n = 0;
    for (uint32_t y = ty; y < ty + ph; ++y) {
        for (uint32_t x = tx; x < tx + pw; ++x) {
            const uint32_t* px = src + (static_cast<size_t>(y) * w + x) * nw;
            const uint32_t* lf = (x > tx) ? px - nw : nullptr;
            const uint32_t* up = (y > ty) ? px - static_cast<size_t>(w) * nw : nullptr;
            if (lf == nullptr && up == nullptr) { continue; }   // absolute
            const uint32_t* ref = (lf != nullptr) ? lf : up;
            for (uint32_t l = 0; l < nw; ++l) {
                const uint32_t z = codec_zigzag(codec_mono(px[l]) - codec_mono(ref[l]));
                p.z[n++] = z;
                const int b = codec_bitlen(z);
                ++hist[b];
                if (b > wmax) { wmax = b; }
            }
        }
    }
    p.cnt = n;
    const uint32_t header = 32u + nw * 32u;

    uint64_t best;
    if (wmax >= 32) {                       // 残差放不进 31 bit：raw escape
        p.mode = kCodecModeRaw;
        p.width = 0;
        best = 32ull + static_cast<uint64_t>(n + nw) * 32ull;
    } else {
        p.mode = kCodecModePlain;
        p.width = static_cast<uint32_t>(wmax);
        best = header + static_cast<uint64_t>(n) * static_cast<uint32_t>(wmax);
    }
    uint64_t over[33];
    over[32] = 0;
    for (int b = 31; b >= 0; --b) { over[b] = over[b + 1] + static_cast<uint64_t>(hist[b + 1]); }
    for (int c = 0; c <= 31; ++c) {
        // 与验证版/着色器一致的**估算**：mask 按 cnt bit 计（实际写入按 32-bit 字对齐）。
        const uint64_t bits = header + static_cast<uint64_t>(n) +
                              (static_cast<uint64_t>(n) - over[c]) * static_cast<uint64_t>(c) +
                              over[c] * 32ull;
        if (bits < best) {
            best = bits;
            p.mode = kCodecModeExc;
            p.width = static_cast<uint32_t>(c);
        }
    }
    if (p.mode == kCodecModeExc) {
        for (uint32_t i = 0; i < n; ++i) {
            p.patch[i] = (codec_bitlen(p.z[i]) > static_cast<int>(p.width)) ? 1u : 0u;
        }
    }
}

// ---------------------------------------------------------------- write tile
// 把一块写进 `out`（至少 264 字），返回实际字节数（= TileLen）。
// allow_sparse=true 且整块全 0 时只写 4 B header（mode 3）。
inline uint32_t codec_write_tile(const CodecTilePlan& p, const uint32_t* src,
                                 uint32_t w, uint32_t h, uint32_t nw,
                                 uint32_t tx, uint32_t ty, uint32_t* out,
                                 bool allow_sparse = false) {
    if (out == nullptr) { return 0u; }
    std::memset(out, 0, kCodecSlotBytes);
    const uint32_t pw = std::min(kCodecTileW, w - tx);
    const uint32_t ph = std::min(kCodecTileH, h - ty);

    if (allow_sparse) {
        bool empty = true;
        for (uint32_t y = ty; y < ty + ph && empty; ++y) {
            for (uint32_t x = tx; x < tx + pw && empty; ++x) {
                const uint32_t* px = src + (static_cast<size_t>(y) * w + x) * nw;
                for (uint32_t l = 0; l < nw; ++l) {
                    if (px[l] != 0u) { empty = false; break; }
                }
            }
        }
        if (empty) {
            out[0] = (kCodecModeSparse << 6);   // width=0, mode=3
            return 4u;
        }
    }

    CodecBitWriter bw(out);
    // 常量块（mode 0, width 0）：与通用路径逐字节一致，但可提前返回。
    if (p.mode == kCodecModePlain && p.width == 0u) {
        bw.word(0u);
        for (uint32_t l = 0; l < nw; ++l) {
            bw.word(src[(static_cast<size_t>(ty) * w + tx) * nw + l]);
        }
        bw.align();
        return bw.bytes();
    }

    bw.word(p.width | (p.mode << 6));
    if (p.mode == kCodecModeRaw) {
        for (uint32_t y = ty; y < ty + ph; ++y) {
            for (uint32_t x = tx; x < tx + pw; ++x) {
                const uint32_t* px = src + (static_cast<size_t>(y) * w + x) * nw;
                for (uint32_t l = 0; l < nw; ++l) { bw.word(px[l]); }
            }
        }
        return bw.bytes();
    }

    for (uint32_t l = 0; l < nw; ++l) {
        bw.word(src[(static_cast<size_t>(ty) * w + tx) * nw + l]);
    }
    if (p.mode == kCodecModePlain) {
        for (uint32_t i = 0; i < p.cnt; ++i) { bw.put(p.z[i], static_cast<int>(p.width)); }
    } else {
        // mask 字在前（字对齐），GPU 可并行算每个字段的偏移。
        const uint32_t maskWords = (p.cnt + 31u) / 32u;
        for (uint32_t wi = 0; wi < maskWords; ++wi) {
            uint32_t bits = 0u;
            for (uint32_t b = 0; b < 32u; ++b) {
                const uint32_t i = wi * 32u + b;
                if (i < p.cnt && p.patch[i] != 0u) { bits |= (1u << b); }
            }
            bw.word(bits);
        }
        for (uint32_t i = 0; i < p.cnt; ++i) {
            bw.put(p.z[i], p.patch[i] ? 32 : static_cast<int>(p.width));
        }
    }
    bw.align();
    return bw.bytes();
}


// ---------------------------------------------------------------- decode tile
// 从 `in` 解一块到 `dst`（pw*ph*nw 个 u32，行优先）。返回 false 仅表示头/模式非法。
inline bool codec_decode_tile(const uint32_t* in, uint32_t pw, uint32_t ph, uint32_t nw,
                              uint32_t* dst) {
    if (in == nullptr || dst == nullptr || pw == 0u || ph == 0u || nw == 0u) { return false; }
    if (nw > 2u) { return false; }        // 本工程只有 1（MV/depth/UI）或 2（RGBA16F）
    CodecBitReader br(in);
    const uint32_t hdr = br.word();
    const uint32_t width = hdr & 0x3Fu;
    const uint32_t mode  = (hdr >> 6) & 0x3u;
    const uint32_t total = pw * ph * nw;
    const uint32_t cnt = total - nw;

    if (mode == kCodecModeSparse) {
        std::memset(dst, 0, static_cast<size_t>(total) * sizeof(uint32_t));
        return true;
    }
    if (mode == kCodecModeRaw) {
        for (uint32_t i = 0; i < total; ++i) { dst[i] = br.word(); }
        return true;
    }
    if (mode != kCodecModePlain && mode != kCodecModeExc) { return false; }

    uint32_t abs0[2] = {0u, 0u};
    for (uint32_t l = 0; l < nw && l < 2u; ++l) { abs0[l] = br.word(); }
    std::memset(dst, 0, static_cast<size_t>(total) * sizeof(uint32_t));
    for (uint32_t l = 0; l < nw && l < 2u; ++l) { dst[l] = abs0[l]; }

    uint32_t mask[16] = {0};
    if (mode == kCodecModeExc) {
        const uint32_t maskWords = (cnt + 31u) / 32u;
        for (uint32_t i = 0; i < maskWords && i < 16u; ++i) { mask[i] = br.word(); }
    }

    uint32_t k = 0;
    for (uint32_t y = 0; y < ph; ++y) {
        for (uint32_t x = 0; x < pw; ++x) {
            if (x == 0u && y == 0u) { continue; }        // absolute
            uint32_t* px = dst + (static_cast<size_t>(y) * pw + x) * nw;
            const uint32_t* ref = (x > 0u)
                ? (px - nw)
                : (dst + (static_cast<size_t>(y - 1u) * pw) * nw);
            for (uint32_t l = 0; l < nw; ++l) {
                const bool patch = (mode == kCodecModeExc) &&
                                   (((mask[k >> 5] >> (k & 31u)) & 1u) != 0u);
                const uint32_t z = br.get(patch ? 32 : static_cast<int>(width));
                px[l] = codec_unmono(codec_mono(ref[l]) + codec_unzigzag(z));
                ++k;
            }
        }
    }
    br.align();
    return true;
}

// ---------------------------------------------------------------- frame APIs
// src: w*h*nw（未 padding）。out: tiles*264 words。tile_len（可为 null）：每 tile 字节数。
inline void codec_encode_frame(const uint32_t* src, uint32_t w, uint32_t h, uint32_t nw,
                               uint32_t* out, uint32_t* tile_len, bool allow_sparse = false) {
    if (src == nullptr || out == nullptr || w == 0u || h == 0u || nw == 0u || nw > 2u) { return; }
    const uint32_t tx_count = codec_tiles_x(w);
    const uint32_t ty_count = codec_tiles_y(h);
    CodecTilePlan p;
    uint32_t tile_index = 0;
    for (uint32_t ty = 0; ty < ty_count; ++ty) {
        for (uint32_t tx = 0; tx < tx_count; ++tx) {
            codec_plan_tile(src, w, h, nw, tx * kCodecTileW, ty * kCodecTileH, p);
            uint32_t* slot = out + static_cast<size_t>(tile_index) * kCodecSlotWords;
            const uint32_t used = codec_write_tile(p, src, w, h, nw,
                                                   tx * kCodecTileW, ty * kCodecTileH,
                                                   slot, allow_sparse);
            if (tile_len != nullptr) { tile_len[tile_index] = used; }
            ++tile_index;
        }
    }
}

// dst: w*h*nw（未 padding）。返回 false 表示位流非法。
inline bool codec_decode_frame(const uint32_t* in, uint32_t w, uint32_t h, uint32_t nw,
                               uint32_t* dst) {
    if (in == nullptr || dst == nullptr || w == 0u || h == 0u || nw == 0u || nw > 2u) {
        return false;
    }
    const uint32_t tx_count = codec_tiles_x(w);
    const uint32_t ty_count = codec_tiles_y(h);
    uint32_t tile[kCodecTilePixels * 2];
    uint32_t tile_index = 0;
    for (uint32_t ty = 0; ty < ty_count; ++ty) {
        for (uint32_t tx = 0; tx < tx_count; ++tx) {
            const uint32_t pw = std::min(kCodecTileW, w - tx * kCodecTileW);
            const uint32_t ph = std::min(kCodecTileH, h - ty * kCodecTileH);
            const uint32_t* slot = in + static_cast<size_t>(tile_index) * kCodecSlotWords;
            if (!codec_decode_tile(slot, pw, ph, nw, tile)) { return false; }
            for (uint32_t y = 0; y < ph; ++y) {
                uint32_t* row = dst + (static_cast<size_t>(ty * kCodecTileH + y) * w +
                                       tx * kCodecTileW) * nw;
                std::memcpy(row, tile + static_cast<size_t>(y) * pw * nw,
                            static_cast<size_t>(pw) * nw * sizeof(uint32_t));
            }
            ++tile_index;
        }
    }
    return true;
}

}  // namespace mgpu::fg

