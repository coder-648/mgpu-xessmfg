// ============================================================================
//  mgpu_xessmfg / src / runtime / host_colour_stream_win.cpp
//
//  ★ 2026-12-18：颜色来源实现之二 —— **stream 协议**（与 MV/DP 同槽同 fence）。
//    颜色=MV=DP=UI 在同一个环 publication；packet_paired()=true：
//      · acquire : 从环取下一个 publication（slot/seq/frame_id/qpc），更新延迟统计
//      · prepare : 把该槽的共享 raw buffer 拷进 ColourBridge 的 D3D12 源纹理
//      · packet_slot/seq/in_dt 供 stage_capture_packet 直接组批（无 marker/配对协议）
//    与 WGC 实现互不引用；不含任何 WGC/D3D11 依赖。
// ============================================================================
#include "mgpu/runtime/host_ctx.h"
#include "mgpu/runtime/colour_source.h"
#include "mgpu/runtime/dataset_dump.h"
#ifdef _WIN32
#include <cstdio>
#include "mgpu/runtime/perf_stage.h"
#include "mgpu/fg/fr_codec_bridge_win.h"   // ★ 2026-12-19：stream 颜色 fr 解码

namespace mgpu::host {

namespace {
struct ColourStreamStats {
    uint64_t cap_n = 0, age_sum = 0, age_max = 0;
    uint64_t copy_n = 0, copy_ok = 0, copy_fail = 0;
    uint64_t cpu_sum_us = 0, cpu_max_us = 0;
    uint64_t bytes_sum = 0;
    uint64_t last_ms = 0;
} g_cs{};

inline uint64_t qpc_us_cs() {
    LARGE_INTEGER f{}, t{};
    QueryPerformanceFrequency(&f); QueryPerformanceCounter(&t);
    return (f.QuadPart > 0)
        ? static_cast<uint64_t>(static_cast<double>(t.QuadPart) * 1e6 /
                                static_cast<double>(f.QuadPart)) : 0ull;
}

void colour_stream_flush_1s() {
    const uint64_t now = static_cast<uint64_t>(GetTickCount64());
    if (g_cs.last_ms == 0ull) { g_cs.last_ms = now; return; }
    if (now - g_cs.last_ms < 1000ull) { return; }
    const double dt_s = static_cast<double>(now - g_cs.last_ms) / 1000.0;
    if (g_cs.cap_n > 0ull || g_cs.copy_n > 0ull) {
        std::printf("[colour] stream(C): cap_n=%llu age_ms=%.1f age_max=%llu "
                    "copy_n=%llu ok=%llu fail=%llu cpu_us=%.0f cpu_max_us=%llu "
                    "bytes_mb_s=%.1f\n",
                    static_cast<unsigned long long>(g_cs.cap_n),
                    g_cs.cap_n ? (static_cast<double>(g_cs.age_sum) /
                                  static_cast<double>(g_cs.cap_n)) : 0.0,
                    static_cast<unsigned long long>(g_cs.age_max),
                    static_cast<unsigned long long>(g_cs.copy_n),
                    static_cast<unsigned long long>(g_cs.copy_ok),
                    static_cast<unsigned long long>(g_cs.copy_fail),
                    g_cs.copy_n ? (static_cast<double>(g_cs.cpu_sum_us) /
                                   static_cast<double>(g_cs.copy_n)) : 0.0,
                    static_cast<unsigned long long>(g_cs.cpu_max_us),
                    static_cast<double>(g_cs.bytes_sum) / 1048576.0 / dt_s);
        std::fflush(stdout);
    }
    g_cs.cap_n = 0; g_cs.age_sum = 0; g_cs.age_max = 0;
    g_cs.copy_n = 0; g_cs.copy_ok = 0; g_cs.copy_fail = 0;
    g_cs.cpu_sum_us = 0; g_cs.cpu_max_us = 0; g_cs.bytes_sum = 0;
    g_cs.last_ms = now;
}

class StreamColourSource final : public IColourSource {
public:
    const char* name() const override { return "stream"; }
    bool packet_paired() const override { return true; }

    bool init(HostCtx& h) override {
        std::printf("[init] colour bridge init %ux%u (stream source) ...\n", h.W, h.H);
        if (!h.colour.init(h.dev.Get(), h.d11.Get(), h.W, h.H)) {
            std::printf("[host] ColourBridge::init failed\n");
            return false;
        }
        // ★ 2026-12-19：stream 源格式不固定 —— 真机 CP2077 HDR 下 DLSS-G 的 BACKBUFFER 是
        //   R16G16B16A16_FLOAT（线性 scRGB），需要 Mode 1/2 换算；bench/R10 直通路径是编码值
        //   （Mode 0）。模式在 prepare() 里按实际源格式选择（R10 走 direct sink，不看 mode）。
        mgpu::host::cdump_set_queue(h.q_prep.Get());
        std::printf("[host] colour source = stream (packet-paired: colour+MV+DP same slot/fence;"
                    " mode picked by source format)\n");
        std::fflush(stdout);
        return true;
    }

    void on_window_reacquire(HostCtx& /*h*/) override {}
    void shutdown(HostCtx& /*h*/) override {}

    bool acquire(HostCtx& h) override {
        uint32_t slot = 0u; uint64_t seq = 0ull; uint32_t fid = 0u;
        // ★ 2026-12-19：用 fence-aware 的 acquire()（只取“槽 fence 已完成”的 publication）：
        //   避免取到“元数据已写、GPU 拷贝还没落地”的槽，从而消掉 prepare 里的 CPU fence 等待
        //   （菜单 60fps 时 col_stream_cpu 曾达 ~2.7ms，全是等待）；取不到就 Skip 让 worker 轮询。
        static const bool s_fifo = [] {
            const char* e = std::getenv("MGPU_CAPTURE_ONLY");
            return e != nullptr && e[0] == '1';
        }();
        const bool acq = s_fifo ? h.ring.acquire_fifo(slot, seq, fid) : h.ring.acquire(slot, seq, fid);
        if (!acq) {
            colour_stream_flush_1s();
            return false;
        }
        mgpu::fg::xm::XmFrameShared fm{};
        if (!h.ring.frame_meta(slot, &fm) || fm.frame_id == 0u) { return false; }
        slot_ = slot; seq_ = seq; fid_ = static_cast<uint32_t>(fm.frame_id);
        have_ = true;
        colour_only_ = (fm.flags & mgpu::fg::xm::kFrameColourOnly) != 0u;
        key_mv_ = fm.rec_key_mv; key_dp_ = fm.rec_key_dp; key_pres_ = fm.pres_key;
        xframe_ = fm;   // ★ 2026-12-19：整份帧元数据快照（dump -> frame.bin，复现台重放）
        h.cap_fid = fid_;
        h.cap_qpc_ms = fm.qpc_ms;
        ++h.cap_frames;
        if (fm.qpc_us != 0ull) {
            if (last_qpc_us_ != 0ull && fm.qpc_us > last_qpc_us_) {
                in_dt_ms_ = static_cast<double>(fm.qpc_us - last_qpc_us_) / 1000.0;
            }
            last_qpc_us_ = fm.qpc_us;
        }
        {
            const uint64_t nowm = static_cast<uint64_t>(GetTickCount64());
            const uint32_t lag = static_cast<uint32_t>((nowm - (fm.qpc_ms & 0xFFFu)) & 0xFFFu);
            if (lag < 1500u) {
                h.lat_cap_sum_ms += lag; ++h.lat_cap_n;
                if (lag > h.lat_cap_max) { h.lat_cap_max = lag; }
                ++g_cs.cap_n; g_cs.age_sum += lag;
                if (lag > g_cs.age_max) { g_cs.age_max = lag; }
            }
        }
        colour_stream_flush_1s();
        return true;
    }

    void prepare(HostCtx& h, ID3D12GraphicsCommandList* cl) override {
        if (cl == nullptr || !have_) { return; }
        const uint32_t cw = h.ring.colour_width();
        const uint32_t ch = h.ring.colour_height();
        const DXGI_FORMAT cfmt = static_cast<DXGI_FORMAT>(h.ring.colour_format());
        if (cw < 16u || ch < 16u ||
            cfmt == DXGI_FORMAT_UNKNOWN || static_cast<uint32_t>(cfmt) == 0u) {
            return;
        }
        // ★ 2026-12-19：consumer 侧（副卡）数据集 dump：同 seq 的 colour/mv/depth 槽读回
        if (mgpu::host::cdump_enabled()) {
            mgpu::host::cdump_note_keys(key_mv_, key_dp_, key_pres_);
            mgpu::host::cdump_note_colour_fr(
                h.ring.colour_lane() == mgpu::fg::xm::kLaneColourFr);
            mgpu::host::cdump_note_meta(&xframe_, static_cast<uint32_t>(sizeof(xframe_)));
            mgpu::host::cdump_frame(h.dev.Get(), h.q_prep.Get(), cl, h.ring.colour_slot(slot_),
                h.ring.slot_mv(slot_), h.ring.slot_depth(slot_),
                cw, ch, static_cast<uint32_t>(cfmt), seq_);
        }

        // ★ 2026-12-19（颜色压缩 A/B）：lane=kLaneColourFr -> 直接对共享槽做 R10 fr 解码写 sink
        //   （与 MV/DP fr_direct 同思路：不拷贝中间纹理；解码结果直接给 XeFG）。
        if (h.ring.colour_lane() == mgpu::fg::xm::kLaneColourFr) {
            const uint64_t tf0 = qpc_us_cs();
            bool ok = false;
            if (h.colour.ensure_direct_sink()) {
                ID3D12Resource* dst = h.colour.stream_next_sink();
                ID3D12Resource* buf = h.ring.colour_slot(slot_);
                if (dst != nullptr && buf != nullptr) {
                    auto bar = [&](ID3D12Resource* r, D3D12_RESOURCE_STATES a,
                                   D3D12_RESOURCE_STATES b) {
                        if (r == nullptr || a == b) { return; }
                        D3D12_RESOURCE_BARRIER t{};
                        t.Type = D3D12_RESOURCE_BARRIER_TYPE_TRANSITION;
                        t.Transition.pResource = r;
                        t.Transition.Subresource = D3D12_RESOURCE_BARRIER_ALL_SUBRESOURCES;
                        t.Transition.StateBefore = a; t.Transition.StateAfter = b;
                        cl->ResourceBarrier(1, &t);
                    };
                    bar(buf, D3D12_RESOURCE_STATE_COMMON,
                        D3D12_RESOURCE_STATE_NON_PIXEL_SHADER_RESOURCE);
                    bar(dst, D3D12_RESOURCE_STATE_COMMON,
                        D3D12_RESOURCE_STATE_UNORDERED_ACCESS);
                    ok = mgpu::fg::fr_decode_colour(cl, h.dev.Get(), buf, dst, cw, ch);
                    {
                        D3D12_RESOURCE_BARRIER u{};
                        u.Type = D3D12_RESOURCE_BARRIER_TYPE_UAV;
                        u.UAV.pResource = dst;
                        cl->ResourceBarrier(1, &u);
                    }
                    bar(dst, D3D12_RESOURCE_STATE_UNORDERED_ACCESS,
                        D3D12_RESOURCE_STATE_COMMON);
                    bar(buf, D3D12_RESOURCE_STATE_NON_PIXEL_SHADER_RESOURCE,
                        D3D12_RESOURCE_STATE_COMMON);
                    if (ok) { h.colour.stream_commit_sink(); }
                }
            }
            const uint64_t d = qpc_us_cs() - tf0;
            ++g_cs.copy_n;
            if (ok) { ++g_cs.copy_ok; } else { ++g_cs.copy_fail; }
            g_cs.cpu_sum_us += d;
            if (d > g_cs.cpu_max_us) { g_cs.cpu_max_us = d; }
            g_cs.bytes_sum += static_cast<uint64_t>((cw * 4u + 255u) & ~255u) * ch;
            mgpu::perf::stage_add("C", "col_stream_cpu", static_cast<double>(d));
            colour_stream_flush_1s();
            if (ok) { have_ = false; }
            return;
        }
        const uint64_t t0 = qpc_us_cs();
        bool ok = false;
        // ★ 2026-12-19：直通快路径 —— 源已是 R10G10B10A2（= sink 格式，输出参考）：
        //   直接把共享颜色 buffer 拷进双 sink（End=COMMON 供 XeFG tag），跳过 convert pass
        //   与中间 33MB 流纹理（与 MV/DP 的“解码直写本地资源”同理念）。
        if (cfmt == DXGI_FORMAT_R10G10B10A2_UNORM && h.colour.ensure_direct_sink()) {
            ID3D12Resource* dst = h.colour.stream_next_sink();
            if (dst != nullptr) {
                ok = h.ring.copy_colour_to_tex(slot_, dst, cl, /*end_common=*/true);
                if (ok) { h.colour.stream_commit_sink(); }
            }
        }
        if (!ok) {
            // 其它源格式：FP16(scRGB 线性/HDR 后缓冲) → Mode 1(HDR10 PQ)/2(SDR sRGB)；
            //   编码类（BGRA8 等）→ Mode 0 直通。模式与源格式族绑定，避免二次变换/发灰。
            const bool src_fp16 = (cfmt == DXGI_FORMAT_R16G16B16A16_FLOAT ||
                                   cfmt == DXGI_FORMAT_R16G16B16A16_TYPELESS);
            const uint32_t want_mode = src_fp16
                ? ((h.colour_mode_force == 1u || h.colour_mode_force == 2u) ? h.colour_mode_force : 1u)
                : 0u;
            h.colour.set_mode(want_mode);
            static uint32_t s_told_fmt = 0xFFFFFFFFu;
            if (static_cast<uint32_t>(cfmt) != s_told_fmt) {
                s_told_fmt = static_cast<uint32_t>(cfmt);
                std::printf("[colour] stream source fmt=%d -> convert mode=%u\n",
                            static_cast<int>(cfmt), want_mode);
                std::fflush(stdout);
            }
            if (!h.colour.ensure_d3d12_stream(cw, ch, cfmt)) { return; }
            ok = h.ring.copy_colour_to_tex(slot_, h.colour.d3d12_stream_target(), cl);
        }
        const uint64_t dt = qpc_us_cs() - t0;
        ++g_cs.copy_n;
        if (ok) { ++g_cs.copy_ok; } else { ++g_cs.copy_fail; }
        g_cs.cpu_sum_us += dt;
        if (dt > g_cs.cpu_max_us) { g_cs.cpu_max_us = dt; }
        g_cs.bytes_sum += static_cast<uint64_t>((cw * 4u + 255u) & ~255u) * ch;
        mgpu::perf::stage_add("C", "col_stream_cpu", static_cast<double>(dt));
        colour_stream_flush_1s();
        if (ok) { have_ = false; }
    }

    uint32_t packet_slot() const override { return slot_; }
    uint64_t packet_seq() const override { return seq_; }
    bool packet_in_dt(double* dt_ms) const override {
        if (dt_ms != nullptr) { *dt_ms = in_dt_ms_; }
        return in_dt_ms_ > 0.0;
    }
    bool packet_colour_only() const override { return colour_only_; }

private:
    uint32_t slot_ = 0u;
    uint64_t seq_ = 0ull;
    mgpu::fg::xm::XmFrameShared xframe_{};   // 本帧元数据快照（dump 用）
    uint32_t fid_ = 0u;
    bool     have_ = false;
    bool     colour_only_ = false;
    uint64_t key_mv_ = 0, key_dp_ = 0, key_pres_ = 0;
    uint64_t last_qpc_us_ = 0ull;
    double   in_dt_ms_ = 0.0;
};

}  // namespace

std::unique_ptr<IColourSource> make_stream_colour_source() {
    return std::make_unique<StreamColourSource>();
}

}  // namespace mgpu::host
#endif  // _WIN32
