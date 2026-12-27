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
#include "mgpu/transport/shared_fence_wait.h"   // ★ 2026-12-25：颜色预取查槽 fence

namespace mgpu::host {

namespace {
struct ColourStreamStats {
    uint64_t cap_n = 0, age_sum = 0, age_max = 0;
    uint64_t age_us_n = 0, age_us_sum = 0, age_us_max = 0;   // 精确 QPC(acquire - fm.qpc_us)
    uint64_t copy_n = 0, copy_ok = 0, copy_fail = 0;
    uint64_t cpu_sum_us = 0, cpu_max_us = 0;
    uint64_t bytes_sum = 0;
    uint64_t last_ms = 0;
    // ★ 2026-12-25（消费卡·颜色预取）：made=预取解码次数 / hit=下批命中 / drop=不匹配丢弃
    uint64_t pf_made = 0, pf_hit = 0, pf_drop = 0;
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
                    "pub_age_ms=%.2f pub_age_max=%.2f "
                    "copy_n=%llu ok=%llu fail=%llu cpu_us=%.0f cpu_max_us=%llu "
                    "bytes_mb_s=%.1f pf(made=%llu hit=%llu drop=%llu)\n",
                    static_cast<unsigned long long>(g_cs.cap_n),
                    g_cs.cap_n ? (static_cast<double>(g_cs.age_sum) /
                                  static_cast<double>(g_cs.cap_n)) : 0.0,
                    static_cast<unsigned long long>(g_cs.age_max),
                    g_cs.age_us_n ? (static_cast<double>(g_cs.age_us_sum) /
                                     static_cast<double>(g_cs.age_us_n) / 1000.0) : 0.0,
                    static_cast<double>(g_cs.age_us_max) / 1000.0,
                    static_cast<unsigned long long>(g_cs.copy_n),
                    static_cast<unsigned long long>(g_cs.copy_ok),
                    static_cast<unsigned long long>(g_cs.copy_fail),
                    g_cs.copy_n ? (static_cast<double>(g_cs.cpu_sum_us) /
                                   static_cast<double>(g_cs.copy_n)) : 0.0,
                    static_cast<unsigned long long>(g_cs.cpu_max_us),
                    static_cast<double>(g_cs.bytes_sum) / 1048576.0 / dt_s,
                    static_cast<unsigned long long>(g_cs.pf_made),
                    static_cast<unsigned long long>(g_cs.pf_hit),
                    static_cast<unsigned long long>(g_cs.pf_drop));
        std::fflush(stdout);
    }
    g_cs.cap_n = 0; g_cs.age_sum = 0; g_cs.age_max = 0;
    g_cs.age_us_n = 0; g_cs.age_us_sum = 0; g_cs.age_us_max = 0;
    g_cs.copy_n = 0; g_cs.copy_ok = 0; g_cs.copy_fail = 0;
    g_cs.cpu_sum_us = 0; g_cs.cpu_max_us = 0; g_cs.bytes_sum = 0;
    g_cs.pf_made = 0; g_cs.pf_hit = 0; g_cs.pf_drop = 0;
    g_cs.last_ms = now;
}

// ★ 2026-12-26（切换窗口「叠加帧」根因）：
//   fr 解码把 cw×ch 像素写进 dst 左上角（UAV 只覆盖 dispatch 范围），若 dst(sink) != cw×ch：
//     · colour 变小（4k→2k，sink 仍 4k）：左上角新帧 + 右/下保留上一帧 4k 内容 ⇒ "2k 叠 4k" 叠加帧；
//     · colour 变大（2k→4k，sink 仍 2k）：4k 画面只写进 2k 左上角（越界丢弃）⇒ 裁剪帧。
//   切换窗口的来源：producer 的 colour hook 在 ring relayout 之前就原地改写
//   streams[Hudless].width/height（xm_producer_win.cpp ~1136/1252），消费端 ring 先报新尺寸、sink 还是旧尺寸。
//   这里统一校验「dst 必须与码流几何同尺寸」，不匹配就**不解码**（保持上一帧完整 sink）+ 本批强制 1X。
static bool colour_sink_matches(ID3D12Resource* dst, uint32_t cw, uint32_t ch) {
    if (dst == nullptr) { return false; }
    const D3D12_RESOURCE_DESC dd = dst->GetDesc();
    return static_cast<uint32_t>(dd.Width) == cw && static_cast<uint32_t>(dd.Height) == ch;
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
    // ★ 2026-12-23（切档/重排）：ring 重开后旧映射/旧槽的缓存全部作废。
    void on_layout_reset(HostCtx& /*h*/) override {
        slot_ = 0u; seq_ = 0ull; fid_ = 0u;
        have_ = false; colour_only_ = false;
        key_mv_ = key_dp_ = key_pres_ = 0ull;
        last_qpc_us_ = 0ull; in_dt_ms_ = 0.0;
        ring_gen_ = 0u;
        ring_slots_ = 0u; ring_cslots_ = 0u;
        pf_valid_ = false; pf_slot_ = 0u; pf_seq_ = 0ull; last_key_ = 0ull;   // ★ 2026-12-25 颜色预取作废
    }
    void shutdown(HostCtx& /*h*/) override {}

    bool acquire(HostCtx& h) override {
        // ★ 2026-12-23（切档/重排）：ring 代次变了（anchor 重开）→ 清掉旧槽缓存。
        //   否则 have_/slot_/seq_ 会指向旧映射的槽号，prepare 拿新 ring 去解旧槽。
        {
            const uint32_t rg = h.ring.generation();
            const uint32_t rs = h.ring.slots();
            const uint32_t rc = h.ring.colour_slots();
            if (rg != ring_gen_ || rs != ring_slots_ || rc != ring_cslots_) {
                if (ring_gen_ != 0u) {
                    slot_ = 0u; seq_ = 0ull; fid_ = 0u;
                    have_ = false; colour_only_ = false;
                    last_qpc_us_ = 0ull; in_dt_ms_ = 0.0;
                }
                ring_gen_ = rg; ring_slots_ = rs; ring_cslots_ = rc;
            }
        }
        uint32_t slot = 0u; uint64_t seq = 0ull; uint32_t fid = 0u;
        // ★ 2026-12-19：用 fence-aware 的 acquire()（只取“槽 fence 已完成”的 publication）：
        //   避免取到“元数据已写、GPU 拷贝还没落地”的槽，从而消掉 prepare 里的 CPU fence 等待
        //   （菜单 60fps 时 col_stream_cpu 曾达 ~2.7ms，全是等待）；取不到就 Skip 让 worker 轮询。
        static const bool s_fifo = [] {
            // ★ v6.1：MGPU_STREAM_FIFO=1 只让 stream 颜色取帧走 FIFO（不跳帧）；
            //   不要用 MGPU_CAPTURE_ONLY（那是 host 全局采集模式：无 pace/present，PF_THREAD=1 会卡死）。
            const char* f = std::getenv("MGPU_STREAM_FIFO");
            if (f != nullptr && f[0] == '1') { return true; }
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
        last_key_ = fm.frame_key;   // ★ 2026-12-25：颜色预取只看 frame_key > last_key_ 的更新 publication
        xframe_ = fm;   // ★ 2026-12-19：整份帧元数据快照（dump -> frame.bin，复现台重放）
        h.cap_fid = fid_;
        h.cap_qpc_ms = fm.qpc_ms;
        ++h.cap_frames;
        if (fm.qpc_us != 0ull) {
            if (last_qpc_us_ != 0ull && fm.qpc_us > last_qpc_us_) {
                in_dt_ms_ = static_cast<double>(fm.qpc_us - last_qpc_us_) / 1000.0;
            }
            last_qpc_us_ = fm.qpc_us;
            // ★ 精确跨进程 age：consumer acquire 时刻 - producer 写 meta 的 qpc_us（同一 QPC 时钟）
            const uint64_t nowus = qpc_us_cs();
            if (nowus > fm.qpc_us) {
                const uint64_t d = nowus - fm.qpc_us;
                g_cs.age_us_sum += d;
                if (d > g_cs.age_us_max) { g_cs.age_us_max = d; }
                ++g_cs.age_us_n;
                mgpu::perf::stage_add("C", "pub_age", static_cast<double>(d));
                // ★ 2026-12-23（P1.1 自适应 lead）：把最近 32 帧 pub_age 的中位写回 DfSync，
                //   producer 用它设 lead = p50 + margin（跨进程相位对齐）。
                if (h.sync != nullptr) {
                    static uint32_t s_ring[32]{};
                    static uint32_t s_n = 0u, s_i = 0u;
                    const uint32_t dv = (d > 0xFFFFFFFFull) ? 0xFFFFFFFFu
                                                            : static_cast<uint32_t>(d);
                    s_ring[s_i] = dv;
                    s_i = (s_i + 1u) & 31u;
                    if (s_n < 32u) { ++s_n; }
                    uint32_t tmp[32];
                    for (uint32_t k = 0u; k < s_n; ++k) { tmp[k] = s_ring[k]; }
                    for (uint32_t k = 1u; k < s_n; ++k) {
                        const uint32_t v = tmp[k];
                        int j = static_cast<int>(k) - 1;
                        while (j >= 0 && tmp[j] > v) { tmp[j + 1] = tmp[j]; --j; }
                        tmp[j + 1] = v;
                    }
                    const uint32_t p50 = tmp[s_n / 2u];
                    h.sync->phase_pub_age_p50_us = p50;
                    h.sync->phase_pub_age_n = s_n;
                    MemoryBarrier();
                    ++h.sync->phase_gen;
                }
            }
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
        // ★ 2026-12-25（消费卡·颜色预取）：命中 → 本帧颜色已在预取时解好并 commit 到 sink，无需录制
        if (pf_valid_ && pf_slot_ == slot_ && pf_seq_ == seq_) {
            pf_valid_ = false;
            have_ = false;
            h.colour.stream_commit_sink();   // ★ 2026-12-25：命中才切 sink
            ++g_cs.pf_hit;
            return;
        }
        if (pf_valid_) { pf_valid_ = false; ++g_cs.pf_drop; }   // 换了新 publication：丢弃预取，照旧解码
        // ★ 2026-12-23（切档/重排防御）：槽号必须落在当前 ring 的颜色槽环内；否则
        //   旧槽号会拿新映射的越界/未写缓冲去解码（垃圾头 → GPU 挂起/崩溃）。
        if (slot_ >= h.ring.slots() || slot_ >= h.ring.colour_slots() ||
            h.ring.colour_slots() == 0u) {
            have_ = false;
            return;
        }
        const uint32_t cw = h.ring.colour_width();
        const uint32_t ch = h.ring.colour_height();
        const DXGI_FORMAT cfmt = static_cast<DXGI_FORMAT>(h.ring.colour_format());
        if (cw < 16u || ch < 16u ||
            cfmt == DXGI_FORMAT_UNKNOWN || static_cast<uint32_t>(cfmt) == 0u) {
            have_ = false;
            return;
        }
        // ★ 2026-12-23（与 WGC 源同口径）：颜色源尺寸变化（输出分辨率/窗口尺寸切换）
        //   与 MV/DP 尺寸变化同等对待 —— 触发 layout epoch++ / 重建 presenter / 状态复位。
        //   WGC 源在 acquire 里做过这件事；stream 源此前没有任何尺寸变化处理。
        if (h.colour_w == 0u) { h.colour_w = cw; h.colour_h = ch; }
        else if (cw != h.colour_w || ch != h.colour_h) {
            std::printf("[host] stream colour size changed %ux%u -> %ux%u -> layout reset (epoch=%u)\n",
                        h.colour_w, h.colour_h, cw, ch,
                        h.layout_epoch.load(std::memory_order_relaxed) + 1u);
            std::fflush(stdout);
            h.colour_w = cw; h.colour_h = ch;
            h.layout_epoch.fetch_add(1u, std::memory_order_relaxed);
            h.own_recreate.store(true, std::memory_order_relaxed);
            h.own_prev_invalid.store(true, std::memory_order_relaxed);
            h.k_reset_req.store(true, std::memory_order_relaxed);
        }
        // ★ 2026-12-25（85 §10）：颜色帧尺寸 vs 本地 sink(canvas) 尺寸不一致 -> 1:1 拷贝会在
        //   sink 里留下旧尺寸区域（2k 画面叠在 4k 画面上的根因）→ 显式告警（供自动判定抓）。
        if (h.colour.w != 0u && h.colour.h != 0u && (cw != h.colour.w || ch != h.colour.h)) {
            const uint32_t nb = h.colour_size_mismatch_batches.fetch_add(1u, std::memory_order_relaxed) + 1u;
            if (nb == 1u || (nb % 30u) == 0u) {
                std::printf("[host] colour/canvas size mismatch: colour=%ux%u canvas=%ux%u batches=%u\n",
                            cw, ch, h.colour.w, h.colour.h, nb);
                std::fflush(stdout);
            }
        }
        // ★ v6.1：dump 改由 host_pipeline 在解码完 MV/Depth 后统一调用（传 sink + 解码后的
        //   mv_local/depth_local 纹理；这里传的是码流槽，不能直接当原始像素 dump）。

        // ★ V29（按流单独 fence）：槽 published 只代表编码完成；颜色字节若由 DMA 拷贝，
        //   在 q_col 上先 GPU 等 data_fence 再解/拷（命令行随后在该队列执行，顺序保证）。
        if (h.q_col != nullptr && xframe_.data_fence != 0ull) {
            if (ID3D12Fence* cf = h.ring.fence(slot_)) {
                if (!mgpu::fg::shared_fence_completed(cf, xframe_.data_fence)) {
                    mgpu::fg::shared_fence_queue_wait(h.q_col.Get(), cf, xframe_.data_fence);
                }
            }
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
                    if (!colour_sink_matches(dst, cw, ch)) {
                        // ★ 2026-12-26：sink 与码流几何不等 → 不写半张（叠加/裁剪帧）；保持上一帧 sink，
                        //   本批强制 1X（real-only、不 Execute 插值），等 canvas 重建 / ring 重开。
                        h.mv_starve1x = true;
                        static uint32_t s_dim_skip_n = 0u;
                        ++s_dim_skip_n;
                        if (s_dim_skip_n == 1u || (s_dim_skip_n % 30u) == 0u) {
                            const D3D12_RESOURCE_DESC dd = dst->GetDesc();
                            std::printf("[host] colour decode skip: sink=%ux%u != colour=%ux%u (n=%u)"
                                        " -> hold last frame + 1X\n",
                                        static_cast<unsigned>(dd.Width),
                                        static_cast<unsigned>(dd.Height), cw, ch, s_dim_skip_n);
                            std::fflush(stdout);
                        }
                    } else {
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
                    // ★ 2026-12-25（packed colour wire）：producer 同开关时槽是 packed 布局
                    //   （MGPU_COLOUR_PACKED=1 + 新 CSO fr_decode10p）；否则走原整槽固定 stride。
                    const bool pk_col = mgpu::fg::fr_colour_packed_ready(h.dev.Get());
                    ok = pk_col
                        ? mgpu::fg::fr_decode_colour_packed(cl, h.dev.Get(), buf, dst, cw, ch)
                        : mgpu::fg::fr_decode_colour(cl, h.dev.Get(), buf, dst, cw, ch);
                    // ★ 2026-12-25：FrCodecGpu::decode 自己已对 dst 发 UAV barrier，这里不再重复
                    bar(dst, D3D12_RESOURCE_STATE_UNORDERED_ACCESS,
                        D3D12_RESOURCE_STATE_COMMON);
                    bar(buf, D3D12_RESOURCE_STATE_NON_PIXEL_SHADER_RESOURCE,
                        D3D12_RESOURCE_STATE_COMMON);
                    if (ok) { h.colour.stream_commit_sink(); }
                    }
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
            have_ = false;   // ★ 2026-12-23：成功/失败都不再重试本 publication（防旧槽被再次解）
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
            if (!h.colour.ensure_d3d12_stream(cw, ch, cfmt)) { have_ = false; return; }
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
        have_ = false;   // ★ 2026-12-23：同上（单帧一次性消费）
    }

    // ---- ★ 2026-12-25（消费卡·颜色预取）----
    //   把「下一帧」publication 的颜色提前解到下一张 sink（占 host 的下一个 col_list 槽）。
    //   下一批 acquire 到同一 publication 时 prepare() 直接命中（命令为零）→ 把 col_dec ≈1.5–1.8ms
    //   从『批次关键路径』挪到上一批的 Execute/呈现窗口里。
    bool prefetch_pending() const override { return pf_valid_; }
    bool prefetch_hit() const override {
        return pf_valid_ && have_ && pf_slot_ == slot_ && pf_seq_ == seq_;
    }
    // ★ 2026-12-25 修：预取时**不提交** sink（否则当前批 PrepSlot.sink 会被换成下一帧的 sink →
    //   真机画面抖动/错乱）；命中时才把那张 sink 提交为当前 sink。
    void prefetch_commit(HostCtx& h) override {
        h.colour.stream_commit_sink();
        ++g_cs.pf_hit;   // ★ 2026-12-25：stage_prepare 的命中路径不经过 prepare() → 在这里计数
    }
    void prefetch_consume() override { pf_valid_ = false; }
    bool prefetch_next(HostCtx& h, ID3D12GraphicsCommandList* cl) override {
        // 开关：MGPU_COLOUR_PREFETCH=0 可整体关掉颜色预取（回退到批次内解码，A/B 或排障用）
        static const bool s_on = [] {
            const char* e = std::getenv("MGPU_COLOUR_PREFETCH");
            return !(e != nullptr && e[0] == '0');
        }();
        if (!s_on) { return false; }
        if (cl == nullptr || pf_valid_) { return false; }
        if (h.ring.colour_lane() != mgpu::fg::xm::kLaneColourFr) { return false; }   // 只支持 fr_direct lane
        const uint32_t ns = h.ring.slots();
        if (ns == 0u) { return false; }
        // 选下一帧 publication：优先「最新且 fence 已完成」的那个（与 acquire 选帧规则一致 → 直接命中）；
        // 若一个都还没完成，就预取「更新的、fence 未完成」的最新那个（解码在 q_col 上先 GPU-side 等槽 fence）。
        uint32_t best = 0u; uint64_t best_key = 0ull; mgpu::fg::xm::XmFrameShared best_fm{};
        bool found = false, best_ready = false;
        uint32_t best_any = 0u; uint64_t best_any_key = 0ull; mgpu::fg::xm::XmFrameShared best_any_fm{};
        bool found_any = false;
        for (uint32_t s = 0; s < ns; ++s) {
            mgpu::fg::xm::XmFrameShared fm{};
            if (!h.ring.frame_meta(s, &fm)) { continue; }
            if (fm.published == 0ull || fm.frame_key == 0ull) { continue; }
            if (fm.frame_key <= last_key_) { continue; }
            if ((fm.flags & mgpu::fg::xm::kFrameColourOnly) != 0u) { continue; }   // 菜单/FG off 帧不预取
            if (!found_any || fm.frame_key > best_any_key) {
                best_any = s; best_any_key = fm.frame_key; best_any_fm = fm; found_any = true;
            }
            ID3D12Fence* fs = h.ring.fence(s);
            // ★ V29：就绪判定用 data_fence（DMA 完成；0 时 = published）
            if (fs != nullptr && !mgpu::fg::shared_fence_completed(fs, mgpu::fg::xm::data_fence_of(fm))) { continue; }
            if (!found || fm.frame_key > best_key) {
                best = s; best_key = fm.frame_key; best_fm = fm; found = true; best_ready = true;
            }
        }
        if (!found && found_any) {
            best = best_any; best_key = best_any_key; best_fm = best_any_fm; found = true; best_ready = false;
        }
        if (!found) { return false; }
        {   // 二次读回防撕裂
            mgpu::fg::xm::XmFrameShared fm2{};
            if (!h.ring.frame_meta(best, &fm2) || fm2.frame_key != best_fm.frame_key ||
                fm2.published != best_fm.published ||
                fm2.data_fence != best_fm.data_fence) { return false; }
            best_fm = fm2;
        }
        ID3D12Fence* f = h.ring.fence(best);
        // ★ 2026-12-28（k=3 每批 8~20ms 卡在 prefetch）：原来这里对「还没就绪的最新 publication」
        //   也会预取，并在末尾 `shared_fence_queue_wait` → 该函数内部 CPU 等最多 50ms
        //   （白屏修复引入）→ 实测 `pc pf` p50 8.1 / p90 19.5 / max 31.2ms，占 prepare 全部。
        //   预取是可选优化：**只对已就绪（data_fence 完成）的 publication 预取**；否则直接返回，
        //   由正常 decode 分支（下一批）处理，不在 worker 关键路径上等。
        // ★ 2026-12-28（统一配置）：**不再按“data_fence 是否已就绪”限制预取** ——
        //   统一回旧行为（未就绪也预取，靠 q_col 上的 GPU wait 顺序化；UE5 依赖它，见 102 §8）。
        //   PRAGMATA 之前的 worker 卡顿根源是 `shared_fence_queue_wait` 里的 50ms CPU 等，
        //   现在那个 CPU 等默认改 0（不阻塞 worker），所以不再需要在这里分游戏。
        const uint32_t cw = h.ring.colour_width();
        const uint32_t ch = h.ring.colour_height();
        const DXGI_FORMAT cfmt = static_cast<DXGI_FORMAT>(h.ring.colour_format());
        if (cw < 16u || ch < 16u || cfmt == DXGI_FORMAT_UNKNOWN || static_cast<uint32_t>(cfmt) == 0u) {
            return false;
        }
        if (h.colour_w != 0u && (cw != h.colour_w || ch != h.colour_h)) { return false; }  // 尺寸变化期不预取
        if (!h.colour.ensure_direct_sink()) { return false; }
        ID3D12Resource* dst = h.colour.stream_next_sink();
        ID3D12Resource* buf = h.ring.colour_slot(best);
        if (dst == nullptr || buf == nullptr) { return false; }
        if (!colour_sink_matches(dst, cw, ch)) { return false; }   // ★ 2026-12-26：尺寸不匹配不预取（防叠加帧）
        auto bar = [&](ID3D12Resource* r, D3D12_RESOURCE_STATES a, D3D12_RESOURCE_STATES b) {
            if (r == nullptr || a == b) { return; }
            D3D12_RESOURCE_BARRIER t{};
            t.Type = D3D12_RESOURCE_BARRIER_TYPE_TRANSITION;
            t.Transition.pResource = r;
            t.Transition.Subresource = D3D12_RESOURCE_BARRIER_ALL_SUBRESOURCES;
            t.Transition.StateBefore = a; t.Transition.StateAfter = b;
            cl->ResourceBarrier(1, &t);
        };
        bar(buf, D3D12_RESOURCE_STATE_COMMON, D3D12_RESOURCE_STATE_NON_PIXEL_SHADER_RESOURCE);
        bar(dst, D3D12_RESOURCE_STATE_COMMON, D3D12_RESOURCE_STATE_UNORDERED_ACCESS);
        const bool pk_col = mgpu::fg::fr_colour_packed_ready(h.dev.Get());
        const bool ok = pk_col
            ? mgpu::fg::fr_decode_colour_packed(cl, h.dev.Get(), buf, dst, cw, ch)
            : mgpu::fg::fr_decode_colour(cl, h.dev.Get(), buf, dst, cw, ch);
        bar(dst, D3D12_RESOURCE_STATE_UNORDERED_ACCESS, D3D12_RESOURCE_STATE_COMMON);
        bar(buf, D3D12_RESOURCE_STATE_NON_PIXEL_SHADER_RESOURCE, D3D12_RESOURCE_STATE_COMMON);
        if (!ok) { return false; }
        // GPU 侧顺序等该 publication 的槽 fence（CPU 未确认完成时靠它；已完成也只是空等）
        // ★ V29：等 data_fence（DMA 完成）——槽 published 只是编码完成
        if (f != nullptr) { mgpu::fg::shared_fence_queue_wait(h.q_col.Get(), f, mgpu::fg::xm::data_fence_of(best_fm)); }
        // ★ 2026-12-25 修：这里**不要** stream_commit_sink() —— 预取写的是「下一帧」的 sink，
        //   而 h.colour.sink（→ PrepSlot.sink）此刻还属于当前批；命中时由 prefetch_commit() 才切过去。
        pf_valid_ = true; pf_slot_ = best; pf_seq_ = best_fm.frame_key;
        ++g_cs.pf_made;
        return true;
    }

    uint32_t packet_slot() const override { return slot_; }
    uint64_t packet_seq() const override { return seq_; }
    bool packet_in_dt(double* dt_ms) const override {
        // ★ 2026-12-23（菜单帧率污染修复）：colour-only（菜单/FG off）publication 的
        //   间隔是菜单帧率（~16.7ms），不是 FG 输入周期。WGC 路径在 1X/menu 时根本不
        //   push iv_in；这里必须同样屏蔽，否则 h.iv_in.median()/FsrGear/KSelector 会
        //   把菜单速率当输入速率 → k 反复换档（画面周期性回跳/掉帧）。
        if (colour_only_) {
            if (dt_ms != nullptr) { *dt_ms = 0.0; }
            return false;
        }
        if (dt_ms != nullptr) { *dt_ms = in_dt_ms_; }
        return in_dt_ms_ > 0.0;
    }
    bool packet_colour_only() const override { return colour_only_; }
    uint32_t packet_flags() const override { return xframe_.flags; }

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
    uint32_t ring_gen_ = 0u, ring_slots_ = 0u, ring_cslots_ = 0u;   // ★ 2026-12-23：ring 代次/几何缓存
    // ★ 2026-12-25（消费卡·颜色预取）
    bool     pf_valid_ = false;
    uint32_t pf_slot_ = 0u;
    uint64_t pf_seq_ = 0ull;
    uint64_t last_key_ = 0ull;    // 最近一次 acquire 的 frame_key（预取只找 > 它的 publication）
};

}  // namespace

std::unique_ptr<IColourSource> make_stream_colour_source() {
    return std::make_unique<StreamColourSource>();
}

}  // namespace mgpu::host
#endif  // _WIN32
