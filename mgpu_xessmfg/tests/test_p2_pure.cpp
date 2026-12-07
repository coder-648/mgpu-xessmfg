// ============================================================================
//  mgpu_xessmfg / tests / test_p2_pure.cpp
//
//  P2 的纯逻辑校验（不碰 Windows/GPU）：
//    · P2-9 `xm_layout.h`：16 槽布局（64K 对齐/无重叠/短环/needs_rebuild/预算）；
//    · P2-2 `marker_code.h`：BGRA8/RGBA8 32-bit 往返、R10 30-bit 配对码、格式闸门；
//    · P2-8 `camera_fill.h`：view*projection、vfov 反推、flags；
//    · P2-5 `frame_times.h`：三时间戳次序校验 + WorkSampler 喂样本。
// ============================================================================
#include <cmath>
#include <cstdint>
#include <cstdio>

#include "mgpu/fg/marker_code.h"
#include "mgpu/proto/camera_fill.h"
#include "mgpu/runtime/frame_times.h"
#include "mgpu/transport/xm_layout.h"

static int g_fail = 0, g_pass = 0;
#define CHECK(cond) do { if (cond) { ++g_pass; } else { ++g_fail; \
    std::printf("FAIL %s:%d  %s\n", __FILE__, __LINE__, #cond); } } while (0)
#define CHECK_EQ(a, b) do { auto _a = (a); auto _b = (b); if (_a == _b) { ++g_pass; } else { \
    std::printf("FAIL %s:%d  %s(%lld) != %s(%lld)\n", __FILE__, __LINE__, \
    #a, (long long)_a, #b, (long long)_b); ++g_fail; } } while (0)

namespace {

using namespace mgpu::fg;

void test_layout_basic() {
    xm::LayoutRequest r{};
    r.mv_percent = 100; r.depth_percent = 100;
    const xm::Layout L = xm::plan_layout(2560u, 1440u, r);
    CHECK(L.ok);
    CHECK(!L.needs_rebuild);
    CHECK_EQ(L.streams[xm::kStreamMv].slots, 16u);
    CHECK_EQ(L.streams[xm::kStreamDepth].slots, 16u);
    CHECK_EQ(L.streams[xm::kStreamUi].slots, 0u);        // UI 默认关
    CHECK_EQ(L.streams[xm::kStreamHudless].slots, 0u);
    CHECK_EQ(L.streams[xm::kStreamUi].offset, 0ull);      // 关闭的流不占容量
    CHECK_EQ(L.streams[xm::kStreamMv].offset, xm::kDataStart);
    CHECK(L.streams[xm::kStreamDepth].offset > L.streams[xm::kStreamMv].offset);
    CHECK_EQ(L.streams[xm::kStreamMv].offset % 65536ull, 0ull);
    CHECK_EQ(L.streams[xm::kStreamDepth].offset % 65536ull, 0ull);

    const uint64_t mv_end = L.streams[xm::kStreamMv].offset +
                            L.streams[xm::kStreamMv].slot_bytes * 16ull;
    CHECK(mv_end <= L.streams[xm::kStreamDepth].offset);   // 不重叠
    CHECK_EQ(L.total_bytes, L.streams[xm::kStreamDepth].offset +
                            L.streams[xm::kStreamDepth].slot_bytes * 16ull);
}

void test_layout_geometry() {
    xm::LayoutRequest r{};
    r.mv_percent = 100; r.depth_percent = 150;
    r.ui_patch = true; r.ui_slots = 4;
    const xm::Layout L = xm::plan_layout(1920u, 1080u, r);
    CHECK(L.ok);
    CHECK(L.needs_rebuild);                                   // MV 100% / depth 150%
    CHECK_EQ(L.streams[xm::kStreamMv].content_w, 1920u);
    CHECK_EQ(L.streams[xm::kStreamDepth].content_w, 2880u);   // 150%
    CHECK_EQ(L.streams[xm::kStreamDepth].content_h, 1620u);
    CHECK_EQ(L.streams[xm::kStreamUi].slots, 4u);
    CHECK(L.streams[xm::kStreamUi].offset > L.streams[xm::kStreamDepth].offset);
    CHECK_EQ(L.streams[xm::kStreamUi].offset % 65536ull, 0ull);
    // slot_w 是放置容量（8 对齐），只 >= 内容
    CHECK(L.streams[xm::kStreamMv].slot_w >= L.streams[xm::kStreamMv].content_w);

    // 预算不足 -> 显式失败而不是截断
    xm::LayoutRequest tight = r;
    tight.budget_bytes = 1024ull * 1024ull;
    const xm::Layout bad = xm::plan_layout(3840u, 2160u, tight);
    CHECK(!bad.ok);
}

void test_layout_codec() {
    xm::LayoutRequest r{};
    r.codec_depth = true;
    const xm::Layout L = xm::plan_layout(1280u, 720u, r);
    CHECK(L.ok);
    CHECK(L.streams[xm::kStreamDepth].codec);
    const uint64_t expect = plan_codec_slot_bytes(1280u, 720u);
    CHECK_EQ(L.streams[xm::kStreamDepth].slot_bytes, plan_align64k(expect));
    CHECK(!L.streams[xm::kStreamMv].codec);
}

void test_marker_roundtrip_8bit() {
    const uint32_t code = marker_encode(MarkerId{ 0xABC, 0x12345 });
    for (MarkerFormat f : { MarkerFormat::Bgra8Unorm, MarkerFormat::Rgba8Unorm }) {
        CHECK(marker_format_supported(f));
        const MarkerChannels c = marker_pack(f, code);
        CHECK_EQ(marker_unpack(f, c), code);
        // 通道值都在 8-bit 范围内
        CHECK(c.r <= 255u && c.g <= 255u && c.b <= 255u && c.a <= 255u);
    }
    // BGRA 与 RGBA 的 r/b 顺序不同
    const MarkerChannels cb = marker_pack(MarkerFormat::Bgra8Unorm, code);
    const MarkerChannels cr = marker_pack(MarkerFormat::Rgba8Unorm, code);
    CHECK_EQ(cb.r, cr.b);
    CHECK_EQ(cb.b, cr.r);
}

void test_marker_roundtrip_r10() {
    const uint32_t fid = 0x5A5u;
    const uint32_t ms  = 0x12344u;           // 4ms 对齐，便于精确往返
    const uint32_t code = marker_encode(MarkerId{ fid, ms });
    const MarkerChannels c = marker_pack(MarkerFormat::R10G10B10A2, code);
    CHECK(c.r < 1024u && c.g < 1024u && c.b < 1024u && c.a < 4u);
    const MarkerId back = marker_decode(marker_unpack(MarkerFormat::R10G10B10A2, c));
    CHECK_EQ(back.frame_id, fid);
    CHECK(marker_ms_diff(back.qpc_ms, ms) <= 4u);   // ms 分辨率 4ms
    // 30 bit 容量：pair code 不能超过 0x3FFFFFFF
    CHECK(marker_pair_code_30(0xFFFu, kMarkerMsMask) <= 0x3FFFFFFFu);
}

void test_marker_format_gate() {
    CHECK(!marker_format_supported(MarkerFormat::Unsupported));
    CHECK_EQ(marker_unpack(MarkerFormat::Unsupported, MarkerChannels{}), 0u);
    // DXGI 映射：87=BGRA8, 28=RGBA8, 24=R10, 其它 unsupported
    CHECK(marker_format_from_dxgi(87u) == MarkerFormat::Bgra8Unorm);
    CHECK(marker_format_from_dxgi(28u) == MarkerFormat::Rgba8Unorm);
    CHECK(marker_format_from_dxgi(24u) == MarkerFormat::R10G10B10A2);
    CHECK(marker_format_from_dxgi(10u) == MarkerFormat::Unsupported);   // R16G16B16A16_FLOAT
    // 矩形收缩
    CHECK_EQ(marker_rect(2u, 2u, 4u).w, 2u);
    CHECK_EQ(marker_rect(1920u, 1080u, 0u).w, 4u);
}

void test_camera_fill() {
    CameraFrame cam{};                    // valid=0 -> 不写
    xm::XmFrameShared f{};
    CHECK(!fill_camera_frame(f, cam));
    CHECK_EQ(f.flags, 0u);

    // view = translate(1,2,3)，projection 的 m11=1（fov_y=90°）
    for (int i = 0; i < 16; ++i) { cam.view[i] = 0.0f; cam.projection[i] = 0.0f; }
    cam.view[0] = cam.view[5] = cam.view[10] = cam.view[15] = 1.0f;
    cam.view[12] = 1.0f; cam.view[13] = 2.0f; cam.view[14] = 3.0f;
    cam.projection[0] = 2.0f; cam.projection[5] = 1.0f;
    cam.projection[10] = 0.5f; cam.projection[11] = -1.0f;
    cam.projection[14] = 4.0f; cam.projection[15] = 0.0f;
    cam.near_z = 0.1f; cam.far_z = 1000.0f;
    cam.jitter_x = 0.25f; cam.jitter_y = -0.25f;
    cam.mvec_scale_x = 0.5f; cam.mvec_scale_y = 0.5f;
    cam.valid = 1u;

    CHECK(fill_camera_frame(f, cam));
    CHECK_EQ(f.near_plane, 0.1f);
    CHECK_EQ(f.far_plane, 1000.0f);
    CHECK(std::fabs(f.vfov_rad - 1.5707964f) < 1e-5f);      // 2*atan(1)
    CHECK_EQ(f.jitter_x, 0.25f);
    CHECK_EQ(f.mv_scale_x, 0.5f);
    CHECK((f.flags & xm::kFrameHasCamera) != 0u);
    CHECK((f.flags & xm::kFrameHasMatrix) != 0u);
    // view_to_clip = view * projection（行向量约定）：平移行 dot 投影各列
    CHECK(std::fabs(f.view_to_clip[12] - 2.0f) < 1e-5f);    // 1*2
    CHECK(std::fabs(f.view_to_clip[13] - 2.0f) < 1e-5f);    // 2*1
    CHECK(std::fabs(f.view_to_clip[14] - 5.5f) < 1e-5f);    // 3*0.5 + 1*4
}

void test_frame_times() {
    FrameTimes t{};
    CHECK(!frame_times_valid(t));
    t = FrameTimes{ 7u, 1000u, 7000u, 8000u };
    CHECK(frame_times_valid(t));
    CHECK_EQ(frame_work_us(t), 6000ull);
    CHECK_EQ(frame_wait_us(t), 1000ull);
    // 次序坏 / 超上限
    CHECK(!frame_times_valid(FrameTimes{ 1u, 1000u, 900u, 2000u }));
    CHECK(!frame_times_valid(FrameTimes{ 1u, 1000u, 3000u, 2000u }));
    CHECK(!frame_times_valid(FrameTimes{ 1u, 1000u, 400000u, 400001u }));

    WorkSampler ws;
    uint64_t begin = 1000;                  // 真实 QPC 不会为 0
    for (uint32_t i = 0; i < 10u; ++i) {
        const FrameTimes s{ i, begin, begin + 6000u, begin + 7000u };
        CHECK(frame_times_feed(ws, s));
        begin += 16667u;
    }
    CHECK(ws.ready());
    CHECK_EQ(ws.work_p50(), 6000ull);
    CHECK_EQ(ws.samples(), 10u);
    // 非法样本不进入环
    const uint32_t before = ws.samples();
    CHECK(!frame_times_feed(ws, FrameTimes{ 99u, 5u, 4u, 6u }));
    CHECK_EQ(ws.samples(), before);
}

}  // namespace

int main() {
    test_layout_basic();
    test_layout_geometry();
    test_layout_codec();
    test_marker_roundtrip_8bit();
    test_marker_roundtrip_r10();
    test_marker_format_gate();
    test_camera_fill();
    test_frame_times();

    std::printf("test_p2_pure: %d passed, %d failed\n", g_pass, g_fail);
    return g_fail == 0 ? 0 : 1;
}
