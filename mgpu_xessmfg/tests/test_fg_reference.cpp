// ============================================================================
//  mgpu_xessmfg / tests / test_fg_reference.cpp
//
//  五大核心子系统“参考实现”的离线校验：
//    1) 颜色处理链路   — sRGB/PQ 传递函数、BGRA8→线性、R10 打包
//    2) UI 反混合/HUDless 重建 — unblend→overlay 还原、全不透明邻域填充
//    3) 光流降级       — 已知平移能被块匹配找回
//    4) 无损码流       — 常量/平滑/随机三态逐位精确 + 整帧往返
// ============================================================================
#include <cstdio>
#include <cstring>
#include <cmath>
#include <vector>
#include <algorithm>
#include <random>

#include "mgpu/fg/colour_pipeline.h"
#include "mgpu/fg/ui_unblend.h"
#include "mgpu/fg/optical_flow.h"
#include "mgpu/fg/lossless_codec.h"
#include "mgpu/fg/ui_patch.h"

namespace {

int g_fail = 0;
int g_checks = 0;

void check(bool ok, const char* what) {
    ++g_checks;
    if (!ok) { ++g_fail; std::printf("FAIL: %s\n", what); }
}

bool near(float a, float b, float eps = 1e-4f) { return std::fabs(a - b) <= eps; }

void test_colour() {
    using namespace mgpu::fg;
    check(near(srgb_to_linear(0.0f), 0.0f), "srgb 0 -> 0");
    check(near(srgb_to_linear(1.0f), 1.0f, 1e-3f), "srgb 1 -> 1");
    check(near(linear_to_srgb(srgb_to_linear(0.5f)), 0.5f, 1e-4f), "srgb roundtrip 0.5");
    check(near(pq_to_linear(linear_to_pq(0.5f)), 0.5f, 1e-4f), "pq roundtrip 0.5");
    check(linear_to_pq(0.0f) < linear_to_pq(0.5f), "pq monotonic");

    uint8_t px[4] = { 0, 0, 255, 255 };       // B,G,R,A
    float out[4]{};
    Bgra8View v{ px, 1, 1, 4, true };
    convert_bgra8_to_linear(v, out);
    check(near(out[0], 1.0f, 1e-3f), "bgra red -> linear 1.0");
    check(near(out[1], 0.0f, 1e-6f), "bgra green -> 0");
    check(near(out[3], 1.0f, 1e-6f), "alpha passthrough");

    const uint32_t packed = pack_r10g10b10a2(ColourSpace::ScRgbLinear, 0.5f, 0.25f, 1.0f, 1.0f);
    check(((packed >> 30) & 3u) == 3u, "r10 alpha = 3");
    const float r_back = static_cast<float>(packed & 1023u) / 1023.0f;
    check(std::fabs(r_back - 0.5f) <= (1.0f / 1023.0f) + 1e-5f, "r10 quantisation (linear)");
    check(pick_transport_format(ColourSpace::Hdr10Pq) == TransportFormat::R10g10b10a2, "pq -> r10");
    check(pick_transport_format(ColourSpace::ScRgbLinear) == TransportFormat::Rgba16f, "scrgb -> fp16");
}

void test_ui_unblend() {
    using namespace mgpu::fg;
    const Rgb base{ 0.25f, 0.50f, 0.75f };
    const Rgba ui{ 1.0f, 0.0f, 0.0f, 0.25f };
    const Rgb present{ base.r * 0.75f + ui.r * 0.25f,
                       base.g * 0.75f + ui.g * 0.25f,
                       base.b * 0.75f + ui.b * 0.25f };
    Rgb solved{};
    check(unblend_ui(present, ui, solved), "unblend supported");
    check(near(solved.r, base.r) && near(solved.g, base.g) && near(solved.b, base.b),
          "unblend recovers base");
    const Rgb back = overlay_ui(solved, ui);
    check(near(back.r, present.r) && near(back.g, present.g) && near(back.b, present.b),
          "overlay == present");

    const Rgba full{ 0, 0, 0, 1.0f };
    Rgb dummy{};
    check(!unblend_ui(present, full, dummy), "opaque ui has no base");

    Rgb buf[9]{};
    uint8_t valid[9] = { 1, 1, 1, 1, 0, 1, 1, 1, 1 };
    for (int i = 0; i < 9; ++i) { buf[i] = Rgb{ 0.5f, 0.5f, 0.5f }; }
    fill_unsupported(buf, valid, 3, 3);
    check(valid[4] == 1 && near(buf[4].r, 0.5f), "fill unsupported from neighbours");
}

void test_optflow() {
    using namespace mgpu::fg;
    const uint32_t w = 64, h = 64, ds = 4;
    std::vector<uint8_t> prev(static_cast<size_t>(w) * h), cur(prev.size());
    std::mt19937 nrng(7);
    for (auto& v : prev) { v = static_cast<uint8_t>(nrng() & 0xFF); }
    for (uint32_t y = 0; y < h; ++y) {
        for (uint32_t x = 0; x < w; ++x) {
            const uint32_t sx = (x >= 8) ? (x - 8) : 0;
            cur[static_cast<size_t>(y) * w + x] = prev[static_cast<size_t>(y) * w + sx];
        }
    }
    uint32_t ow = 0, oh = 0;
    const std::vector<uint8_t> pds = luma_downsample(prev.data(), w, h, ds, ow, oh);
    const std::vector<uint8_t> cds = luma_downsample(cur.data(), w, h, ds, ow, oh);
    const FlowField f = compute_flow(pds.data(), cds.data(), ow, oh, ds, 4, 2);
    check(f.w > 0 && f.h > 0, "flow grid non-empty");
    float dx_sum = 0.0f, dy_sum = 0.0f;
    int n = 0;
    for (uint32_t by = 1; by + 1 < f.h; ++by) {
        for (uint32_t bx = 1; bx + 1 < f.w; ++bx) {
            const size_t i = static_cast<size_t>(by) * f.w + bx;
            if (f.conf[i] < 8) { continue; }
            dx_sum += f.dx[i]; dy_sum += f.dy[i]; ++n;
        }
    }
    check(n > 0, "some blocks confident");
    if (n > 0) {
        const float dx = dx_sum / n, dy = dy_sum / n;
        check(dx > 4.0f && dx <= 16.0f, "shift magnitude detected");
        check(std::fabs(dy) <= 8.0f, "no vertical drift");
    }
}

void test_codec() {
    using namespace mgpu::fg;
    std::mt19937 rng(1234);
    std::uniform_int_distribution<uint32_t> dist(0u, 0xFFFFFFFFu);
    std::vector<uint32_t> out(kCodecSlotWords), back(kCodecTilePixels);
    CodecTilePlan plan;

    // 常量 tile：mode 0 / width 0，逐位往返。
    std::vector<uint32_t> tile(kCodecTilePixels, 0xDEADBEEFu);
    codec_plan_tile(tile.data(), kCodecTileW, kCodecTileH, 1u, 0u, 0u, plan);
    uint32_t used = codec_write_tile(plan, tile.data(), kCodecTileW, kCodecTileH, 1u,
                                     0u, 0u, out.data());
    check((out[0] & 0x3Fu) == 0u && ((out[0] >> 6) & 3u) == kCodecModePlain, "const -> mode0 w0");
    check(used == 8u, "const tile = header + absolute (8 B)");
    check(codec_decode_tile(out.data(), kCodecTileW, kCodecTileH, 1u, back.data()), "const decode");
    check(std::memcmp(tile.data(), back.data(), sizeof(uint32_t) * tile.size()) == 0,
          "const bit-exact");

    // 平滑 tile：plain 或 exception；往返精确，字节不超槽。
    for (uint32_t i = 0; i < kCodecTilePixels; ++i) {
        tile[i] = 0x100000u + i * 3u + (i & 1u);
    }
    codec_plan_tile(tile.data(), kCodecTileW, kCodecTileH, 1u, 0u, 0u, plan);
    used = codec_write_tile(plan, tile.data(), kCodecTileW, kCodecTileH, 1u, 0u, 0u, out.data());
    check(used > 8u && used <= kCodecSlotBytes, "smooth tile fits slot");
    check(codec_decode_tile(out.data(), kCodecTileW, kCodecTileH, 1u, back.data()), "smooth decode");
    check(std::memcmp(tile.data(), back.data(), sizeof(uint32_t) * tile.size()) == 0,
          "smooth bit-exact");

    // 随机 tile：wmax>=32 -> raw escape；最坏字节 4 + 256*4。
    for (uint32_t i = 0; i < kCodecTilePixels; ++i) { tile[i] = dist(rng); }
    codec_plan_tile(tile.data(), kCodecTileW, kCodecTileH, 1u, 0u, 0u, plan);
    used = codec_write_tile(plan, tile.data(), kCodecTileW, kCodecTileH, 1u, 0u, 0u, out.data());
    check(((out[0] >> 6) & 3u) == kCodecModeRaw, "random -> raw escape");
    check(used == 4u + kCodecTilePixels * 4u, "raw escape bytes");
    check(codec_decode_tile(out.data(), kCodecTileW, kCodecTileH, 1u, back.data()), "raw decode");
    check(std::memcmp(tile.data(), back.data(), sizeof(uint32_t) * tile.size()) == 0,
          "raw bit-exact");

    // 稀疏 tile：只有 allow_sparse 时才写 4 B header；解码填 0。
    std::vector<uint32_t> zero(kCodecTilePixels, 0u);
    codec_plan_tile(zero.data(), kCodecTileW, kCodecTileH, 1u, 0u, 0u, plan);
    used = codec_write_tile(plan, zero.data(), kCodecTileW, kCodecTileH, 1u, 0u, 0u,
                            out.data(), true);
    check(((out[0] >> 6) & 3u) == kCodecModeSparse, "sparse header");
    check(used == 4u, "sparse tile = 4 B");
    std::fill(back.begin(), back.end(), 0xFFFFFFFFu);
    check(codec_decode_tile(out.data(), kCodecTileW, kCodecTileH, 1u, back.data()), "sparse decode");
    bool all_zero = true;
    for (uint32_t v : back) { if (v != 0u) { all_zero = false; break; } }
    check(all_zero, "sparse decodes to zeros");
    // 不允许稀疏时必须正常编码（全 0 常量块）。
    used = codec_write_tile(plan, zero.data(), kCodecTileW, kCodecTileH, 1u, 0u, 0u,
                            out.data(), false);
    // 已知向量：4x2 平滑块（与验证版位流逐字节一致）。
    {
        const uint32_t seq_src[8] = { 0u, 1u, 2u, 3u, 10u, 11u, 12u, 13u };
        const uint8_t expect[13] = { 0x05, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00,
                                     0x00, 0x42, 0x08, 0x2a, 0x84, 0x00 };
        CodecTilePlan vp;
        codec_plan_tile(seq_src, 4u, 2u, 1u, 0u, 0u, vp);
        const uint32_t vused = codec_write_tile(vp, seq_src, 4u, 2u, 1u, 0u, 0u, out.data());
        check(vused == 13u, "known vector length");
        check(std::memcmp(out.data(), expect, sizeof(expect)) == 0, "known vector bytes");
        check(codec_decode_tile(out.data(), 4u, 2u, 1u, back.data()), "known vector decode");
        check(std::memcmp(seq_src, back.data(), sizeof(seq_src)) == 0, "known vector roundtrip");
    }
}

void test_codec_frame() {
    using namespace mgpu::fg;
    for (uint32_t nw = 1; nw <= 2; ++nw) {
        const uint32_t w = 70, h = 21;
        std::vector<uint32_t> frame(static_cast<size_t>(w) * h * nw);
        for (uint32_t y = 0; y < h; ++y) {
            for (uint32_t x = 0; x < w; ++x) {
                for (uint32_t l = 0; l < nw; ++l) {
                    frame[((static_cast<size_t>(y) * w + x) * nw) + l] =
                        (y * w + x) * 37u + (x & 1u) + l * 11u;
                }
            }
        }
        const uint64_t bytes = codec_slot_bytes(w, h);
        std::vector<uint32_t> enc(static_cast<size_t>(bytes / 4u), 0u);
        const uint32_t tiles = codec_tiles_x(w) * codec_tiles_y(h);
        std::vector<uint32_t> lens(tiles, 0u);
        codec_encode_frame(frame.data(), w, h, nw, enc.data(), lens.data());
        std::vector<uint32_t> dec(frame.size(), 0u);
        check(codec_decode_frame(enc.data(), w, h, nw, dec.data()), "frame decode");
        check(std::memcmp(frame.data(), dec.data(), frame.size() * sizeof(uint32_t)) == 0,
              "frame roundtrip bit-exact");
        uint64_t used_sum = 0;
        bool lens_ok = true;
        for (uint32_t v : lens) {
            if (v > kCodecSlotBytes) { lens_ok = false; }
            used_sum += v;
        }
        check(lens_ok, "tile len within slot");
        check(used_sum <= bytes, "sum(tile_len) <= reserved slot bytes");
        check(bytes == static_cast<uint64_t>(tiles) * kCodecSlotBytes,
              "slot layout = tiles * 1056 B");
    }
}


void test_ui_patch() {
    using namespace mgpu::fg;
    // 1) 打包往返（R10 量化误差 <= 1/1023）。
    float r = 0.0f, g = 0.0f, b = 0.0f;
    bool has = false;
    ui_patch_unpack(ui_patch_pack(0.5f, 0.25f, 1.0f, true), r, g, b, has);
    check(has, "patch alpha says has");
    check(std::fabs(r - 0.5f) <= 1.0f / 1023.0f + 1e-5f, "patch r quantisation");
    check(std::fabs(g - 0.25f) <= 1.0f / 1023.0f + 1e-5f, "patch g quantisation");

    // 2) 2x2 图：只有 (1,0) 需要 patch；H' 在该点用 hudless，其余用 present。
    const uint32_t w = 2, h = 2;
    std::vector<float> present = { 0.1f, 0.1f, 0.1f,
                                   0.9f, 0.9f, 0.9f,
                                   0.2f, 0.2f, 0.2f,
                                   0.3f, 0.3f, 0.3f };
    std::vector<float> hudless(12, 0.0f);
    hudless[0] = 0.1f; hudless[1] = 0.1f; hudless[2] = 0.1f;
    hudless[3] = 0.1f; hudless[4] = 0.1f; hudless[5] = 0.1f;   // 与 present 差 0.8 -> mask
    hudless[6] = 0.2f; hudless[7] = 0.2f; hudless[8] = 0.2f;
    hudless[9] = 0.3f; hudless[10] = 0.3f; hudless[11] = 0.3f;
    PatchConfig cfg; cfg.threshold = 0.05f;
    std::vector<uint32_t> packed(4, 0u);
    const PatchStats st = ui_patch_build(present.data(), hudless.data(), w, h, cfg, packed.data());
    check(st.pixels == 4u && st.masked == 1u, "patch mask count");
    std::vector<float> comp(12, 0.0f);
    ui_patch_compose(present.data(), packed.data(), w, h, comp.data());
    check(std::fabs(comp[3] - 0.1f) < 1.0f / 255.0f, "masked pixel -> hudless");
    check(std::fabs(comp[0] - 0.1f) < 1e-5f, "unmasked pixel -> present");
    check(std::fabs(comp[9] - 0.3f) < 1e-5f, "unmasked pixel 3 -> present");

    // 3) occupancy：mode 3 的 tile header 视为空；其它为非空。
    const uint32_t headers[3] = { (3u << 6), (0u << 6), (1u << 6) | 5u };
    const std::vector<uint8_t> occ = ui_tile_occupancy(headers, 3);
    check(occ[0] == 0u && occ[1] == 1u && occ[2] == 1u, "occupancy from headers");
    check(ui_tile_index(0, 0, 70, 21) == 0u, "tile index origin");
    check(ui_tile_index(33, 9, 70, 21) == 4u, "tile index (1,1) with 3 tiles/row");
}

}  // namespace

int main() {
    test_colour();
    test_ui_unblend();
    test_optflow();
    test_codec();
    test_codec_frame();
    test_ui_patch();
    std::printf("%s: %d checks, %d failures\n", g_fail == 0 ? "PASS" : "FAIL", g_checks, g_fail);
    return g_fail == 0 ? 0 : 1;
}
