// ============================================================================
//  mgpu_xessmfg / transport / xm_tx_colour_win.cpp
//
//  ★ 2026-12-18/19：**颜色流发送策略**（消费者按 TransportPlan 选择）：
//    · kSpWgc    -> no-op（颜色由消费端窗口抓取）；allow_marker=true
//    · kSpStream -> 在**游戏 open list** 上读 backbuffer 写入共享颜色槽：
//                   canonical(copy_mode=1)：游戏 list 拷到本地 staging → COPY 引擎 DMA 到跨卡槽
//                   （与 MV/DP 相同的“3D 引擎不直接做跨卡写”原则；3D 队列只做本地拷）
//                   其它模式：直接 CopyTextureRegion 到共享槽（回退）
//                   颜色=MV=DP 同槽同 fence；allow_marker=false（省渲染卡 marker）。
//  安全约束：backbuffer 只能在游戏 open list 上读（present 队列读会非法 barrier → device removed）。
// ============================================================================
#include "xm_tx_internal.h"
#include "mgpu/runtime/perf_stage.h"
#include "xm_tx_diag.h"
#include "xm_producer_state.h"
#include "mgpu/fg/fr_codec_bridge_win.h"
using xm_tx::dbg;

namespace mgpu::fg::xm::tx {

namespace {
inline uint64_t col_qpc_us() {
    LARGE_INTEGER f{}, t{};
    QueryPerformanceFrequency(&f); QueryPerformanceCounter(&t);
    return (f.QuadPart > 0)
        ? static_cast<uint64_t>(static_cast<double>(t.QuadPart) * 1e6 /
                                static_cast<double>(f.QuadPart)) : 0ull;
}
// ★ 2026-12-19（真机崩溃修复）：backbuffer 不一定是 4B/px。CP2077 HDR 下 DLSS-G 的
//   BACKBUFFER 流是 R16G16B16A16_FLOAT（8B/px，fmt=10）——按 4B/px 算 RowPitch/大小会
//   写出越界的 CopyTextureRegion ⇒ 设备移除 0x887A0001（INVALID_CALL）。这里按真实格式取 bpp。
inline uint32_t colour_bpp(DXGI_FORMAT f) {
    switch (f) {
        case DXGI_FORMAT_R10G10B10A2_UNORM:
        case DXGI_FORMAT_R10G10B10A2_TYPELESS:
        case DXGI_FORMAT_R8G8B8A8_UNORM:
        case DXGI_FORMAT_R8G8B8A8_UNORM_SRGB:
        case DXGI_FORMAT_R8G8B8A8_TYPELESS:
        case DXGI_FORMAT_B8G8R8A8_UNORM:
        case DXGI_FORMAT_B8G8R8A8_UNORM_SRGB:
        case DXGI_FORMAT_B8G8R8A8_TYPELESS:
            return 4u;
        case DXGI_FORMAT_R16G16B16A16_FLOAT:
        case DXGI_FORMAT_R16G16B16A16_TYPELESS:
            return 8u;
        default:
            return 0u;
    }
}
// ★ 2026-12-23：fr_direct 颜色编码先落到**生产端本地 staging**，再用 CopyBufferRegion 写共享槽。
//   真机/复现台是跨卡（生产 NVIDIA / 消费 AMD）：compute UAV 直写跨卡共享槽后，
//   消费卡 shader 读到的仍是旧缓存（要等 ~20ms 或一次拷贝引擎读才可见）⇒ 解码全 0 黑屏。
//   走一次本地→共享的 copy（与 raw/MV-DP 的 DMA 原则一致）后消费端立即可见。
// ★ 2026-12-24：颜色 staging 改成 2 格环（DMA 异步 copy 时避免下一帧 encode 覆盖正在拷的 stage）。
//   索引固定 = in.slot & 1u（split 路径在 g_col_q 复用它之前插 GPU Wait(g_dma_done)）。
ID3D12Resource* colour_stage_idx(uint32_t idx, ID3D12Device* dev, uint64_t bytes) {
    static Microsoft::WRL::ComPtr<ID3D12Resource> s[2];
    static uint64_t s_bytes[2] = { 0ull, 0ull };
    const uint32_t i = idx & 1u;
    if (s[i] != nullptr && s_bytes[i] >= bytes) { return s[i].Get(); }
    s[i].Reset(); s_bytes[i] = 0;
    if (dev == nullptr || bytes == 0ull) { return nullptr; }
    D3D12_HEAP_PROPERTIES hp{}; hp.Type = D3D12_HEAP_TYPE_DEFAULT;
    D3D12_RESOURCE_DESC bd{};
    bd.Dimension = D3D12_RESOURCE_DIMENSION_BUFFER;
    bd.Width = (bytes + 65535ull) & ~65535ull;
    bd.Height = 1; bd.DepthOrArraySize = 1; bd.MipLevels = 1;
    bd.Format = DXGI_FORMAT_UNKNOWN; bd.SampleDesc.Count = 1;
    bd.Layout = D3D12_TEXTURE_LAYOUT_ROW_MAJOR;
    bd.Flags = D3D12_RESOURCE_FLAG_ALLOW_UNORDERED_ACCESS;
    if (FAILED(dev->CreateCommittedResource(&hp, D3D12_HEAP_FLAG_NONE, &bd,
            D3D12_RESOURCE_STATE_COMMON, nullptr, IID_PPV_ARGS(&s[i]))) || s[i] == nullptr) {
        return nullptr;
    }
    s_bytes[i] = bd.Width;
    return s[i].Get();
}
ID3D12Resource* colour_stage(ID3D12Device* dev, uint64_t bytes) {
    return colour_stage_idx(0u, dev, bytes);
}
ID3D12Resource* ui_stage_buf(ID3D12Device* dev, uint64_t bytes) {
    static Microsoft::WRL::ComPtr<ID3D12Resource> s;
    static uint64_t s_bytes = 0;
    if (s != nullptr && s_bytes >= bytes) { return s.Get(); }
    s.Reset(); s_bytes = 0;
    if (dev == nullptr || bytes == 0ull) { return nullptr; }
    D3D12_HEAP_PROPERTIES hp{}; hp.Type = D3D12_HEAP_TYPE_DEFAULT;
    D3D12_RESOURCE_DESC bd{};
    bd.Dimension = D3D12_RESOURCE_DIMENSION_BUFFER;
    bd.Width = (bytes + 65535ull) & ~65535ull;
    bd.Height = 1; bd.DepthOrArraySize = 1; bd.MipLevels = 1;
    bd.Format = DXGI_FORMAT_UNKNOWN; bd.SampleDesc.Count = 1;
    bd.Layout = D3D12_TEXTURE_LAYOUT_ROW_MAJOR;
    bd.Flags = D3D12_RESOURCE_FLAG_ALLOW_UNORDERED_ACCESS;
    if (FAILED(dev->CreateCommittedResource(&hp, D3D12_HEAP_FLAG_NONE, &bd,
            D3D12_RESOURCE_STATE_COMMON, nullptr, IID_PPV_ARGS(&s))) || s == nullptr) {
        return nullptr;
    }
    s_bytes = bd.Width;
    return s.Get();
}
}  // namespace

// ★ 2026-12-23：UI patch fr_direct 同样先写本地 staging 再 copy 到跨卡共享槽（理由同颜色）。
bool encode_ui_direct_shared(ID3D12GraphicsCommandList* cl, ID3D12Device* dev, ID3D12Resource* src,
                             uint32_t src_state, ID3D12Resource* dst, uint32_t w, uint32_t h) {
    if (cl == nullptr || dst == nullptr) { return false; }
    const uint64_t nbytes = dst->GetDesc().Width;
    ID3D12Resource* stg = ui_stage_buf(dev, nbytes);
    if (stg == nullptr) { return false; }
    if (!mgpu::fg::fr_encode_ui_direct(cl, dev, src, src_state, stg, w, h)) { return false; }
    auto bar = [&](ID3D12Resource* r, D3D12_RESOURCE_STATES a, D3D12_RESOURCE_STATES b) {
        D3D12_RESOURCE_BARRIER t{};
        t.Type = D3D12_RESOURCE_BARRIER_TYPE_TRANSITION;
        t.Transition.pResource = r;
        t.Transition.Subresource = D3D12_RESOURCE_BARRIER_ALL_SUBRESOURCES;
        t.Transition.StateBefore = a; t.Transition.StateAfter = b;
        cl->ResourceBarrier(1, &t);
    };
    bar(stg, D3D12_RESOURCE_STATE_COMMON, D3D12_RESOURCE_STATE_COPY_SOURCE);
    bar(dst, D3D12_RESOURCE_STATE_COMMON, D3D12_RESOURCE_STATE_COPY_DEST);
    cl->CopyBufferRegion(dst, 0, stg, 0, nbytes);
    bar(dst, D3D12_RESOURCE_STATE_COPY_DEST, D3D12_RESOURCE_STATE_COMMON);
    bar(stg, D3D12_RESOURCE_STATE_COPY_SOURCE, D3D12_RESOURCE_STATE_COMMON);
    return true;
}

bool colour_tx_enabled_stream() {
    return plan_ready() && proto_is_colour_stream();
}

bool colour_tx_allow_marker() {
    return !(plan_ready() && proto_is_colour_stream());
}

bool colour_tx_record(const ColourRecordIn& in) {
    if (!plan_ready()) { return false; }
    if (!proto_is_colour_stream()) { return true; }   // WGC：生产者不产生颜色数据
    if (in.cl == nullptr || in.bb == nullptr || in.w < 64u || in.h < 64u) { return false; }
    ID3D12Resource* dst = detail::slot_col(in.slot);
    if (dst == nullptr) { return false; }
    const uint64_t t0 = col_qpc_us();
    // ★ 2026-12-19（颜色压缩 A/B）：impl=fr/fr_direct -> R10 full-frame fr 直写共享槽
    //   （与 UI patch 同一通路：游戏 open list 上 UAV 写 → COMMON；无 staging/DMA）。
    //   fr 只支持 4B/px 源（R10/BGRA8）；HDR FP16 源在 fr 模式下直接跳过（避免发错格式）。
    {
        const bool want_fr = impl_is_fr_direct(kStreamColour) || impl_is_fr(kStreamColour);
        if (want_fr && colour_bpp(in.fmt) != 4u) {
            static int told = 0;
            if (told < 3) { ++told;
                char b[144];
                std::snprintf(b, sizeof(b), "colour: impl=fr requires 4B/px source; fmt=%u -> skip",
                              static_cast<unsigned>(in.fmt));
                dbg(b);
            }
            return false;
        }
    }
    if (impl_is_fr_direct(kStreamColour) || impl_is_fr(kStreamColour)) {
        // ★ 2026-12-24：MGPU_COLOUR_DIRECT=1 实验：直接 UAV 写共享颜色槽（去掉本地 staging +
        //   整槽 31.9MiB CopyBufferRegion）。menu colour-only 路径本来就是 direct，且 heap Reset
        //   修复后 MV/DP/UI 直写已在真机验证；若真机 cross-adapter 可见性 OK，col GPU 可从
        //   ~6ms 降到 encode 本体（bench ~0.3ms）。
        static const bool s_dma = [] {
            const char* e = std::getenv("MGPU_COLOUR_DMA");
            return (e != nullptr) && (e[0] == '1');
        }();
        static const bool s_direct = [] {
            const char* e = std::getenv("MGPU_COLOUR_DIRECT");
            return (e != nullptr) && (e[0] == '1');
        }();
        bool ok = false;
        if (s_dma) {
            // ★ 2026-12-24：颜色 encode 到本地 staging（0.3ms SM），shared slot 写由 COPY 引擎
            //   （g_dma_q）异步完成，和游戏渲染并行。split 路径在 split_fr_submit 里提交 DMA 并
            //   让 slot fence 等 DMA；非 split 路径由既有 DMA block 处理 pending copy。
            const uint64_t nbytes = dst->GetDesc().Width;
            // ★ 2026-12-25：packed 布局比整槽多「header(16B) + off/len 表(tiles*8B)」，
            //   staging 按 worst-case packed 尺寸建（否则极端帧 shader 会写出 staging 边界）。
            uint64_t stage_bytes = nbytes;
            if (mgpu::fg::fr_colour_packed_ready(detail::device())) {
                const uint64_t tn = mgpu::fg::FrCodecGpu::tiles(in.w, in.h);
                const uint64_t need = 16ull + tn * 8ull +
                                      tn * static_cast<uint64_t>(mgpu::fg::FrCodecGpu::kSlotWords) * 4ull;
                if (need > stage_bytes) { stage_bytes = need; }
            }
            ID3D12Resource* stg = colour_stage_idx(in.slot & 1u, detail::device(), stage_bytes);
            if (stg != nullptr) {
                // ★ 2026-12-25（packed colour wire，MGPU_COLOUR_PACKED=1 + 新 CSO）：
                //   颜色 v3 紧凑线格式（header + off/len 表 + coded tile 字节），worker 读 header
                //   total 后只拷实际字节（~16MB；原整槽 31.9MiB）⇒ 渲染卡→消费卡 DMA/PCIe 减半。
                if (mgpu::fg::fr_colour_packed_ready(detail::device())) {
                    ID3D12Resource* z = detail::packed_zero16();
                    ID3D12Resource* rb = detail::packed_hdr_rb(2, static_cast<int>(in.slot & 1u));
                    if (z != nullptr && rb != nullptr &&
                        mgpu::fg::fr_encode_colour_packed(in.cl, detail::device(), in.bb,
                                                          in.bb_state, stg, in.w, in.h, z, rb)) {
                        mgpu::fg::fr_tilelen_tick_colour(in.cl, detail::device());
                        const uint64_t hdr = 16ull +
                            mgpu::fg::FrCodecGpu::tiles(in.w, in.h) * 8ull;
                        ok = detail::add_pending_packed_copy(2, in.slot, dst, stg, hdr, rb,
                                                             nbytes);
                    }
                }
                if (!ok) {
                    ok = mgpu::fg::fr_encode_colour_direct(in.cl, detail::device(), in.bb,
                                                           in.bb_state, stg, in.w, in.h);
                    if (ok) {
                        mgpu::fg::fr_tilelen_tick_colour(in.cl, detail::device());
                        ok = detail::add_pending_copy(2, in.slot, dst, stg, nbytes);
                    }
                }
            }
        } else if (s_direct) {
            ok = mgpu::fg::fr_encode_colour_direct(in.cl, detail::device(), in.bb,
                                                   in.bb_state, dst, in.w, in.h);
            if (ok) { mgpu::fg::fr_tilelen_tick_colour(in.cl, detail::device()); }
        } else {
            const uint64_t nbytes = dst->GetDesc().Width;
            ID3D12Resource* stg = colour_stage(detail::device(), nbytes);
            if (stg != nullptr) {
                ok = mgpu::fg::fr_encode_colour_direct(in.cl, detail::device(), in.bb,
                                                       in.bb_state, stg, in.w, in.h);
                if (ok) {
                    auto cbar = [&](ID3D12Resource* r, D3D12_RESOURCE_STATES a,
                                    D3D12_RESOURCE_STATES b) {
                        D3D12_RESOURCE_BARRIER t{};
                        t.Type = D3D12_RESOURCE_BARRIER_TYPE_TRANSITION;
                        t.Transition.pResource = r;
                        t.Transition.Subresource = D3D12_RESOURCE_BARRIER_ALL_SUBRESOURCES;
                        t.Transition.StateBefore = a; t.Transition.StateAfter = b;
                        in.cl->ResourceBarrier(1, &t);
                    };
                    cbar(stg, D3D12_RESOURCE_STATE_COMMON, D3D12_RESOURCE_STATE_COPY_SOURCE);
                    cbar(dst, D3D12_RESOURCE_STATE_COMMON, D3D12_RESOURCE_STATE_COPY_DEST);
                    in.cl->CopyBufferRegion(dst, 0, stg, 0, nbytes);
                    cbar(dst, D3D12_RESOURCE_STATE_COPY_DEST, D3D12_RESOURCE_STATE_COMMON);
                    cbar(stg, D3D12_RESOURCE_STATE_COPY_SOURCE, D3D12_RESOURCE_STATE_COMMON);
                    mgpu::fg::fr_tilelen_tick_colour(in.cl, detail::device());
                }
            }
        }
        const uint64_t dt = col_qpc_us() - t0;
        mgpu::perf::stage_add("P", "col_cpu", static_cast<double>(dt));
        const uint32_t pitch = (in.w * 4u + 255u) & ~255u;
        const uint64_t bytes = static_cast<uint64_t>(pitch) * in.h;
        static uint64_t s_n = 0, s_bytes = 0, s_us = 0, s_us_max = 0, s_last = 0;
        ++s_n; s_bytes += bytes; s_us += dt;
        if (dt > s_us_max) { s_us_max = dt; }
        const uint64_t nowc = static_cast<uint64_t>(GetTickCount64());
        if (s_last == 0ull) { s_last = nowc; }
        if (nowc - s_last >= 1000ull) {
            const double dt_s = static_cast<double>(nowc - s_last) / 1000.0;
            char cb[240];
            std::snprintf(cb, sizeof(cb),
                "[colour] stream(P): n=%llu fail=%d bytes_mb=%.2f bw_mb_s=%.1f "
                "cpu_us=%.0f cpu_max_us=%llu slots=%u len=%u",
                static_cast<unsigned long long>(s_n), ok ? 0 : 1,
                static_cast<double>(s_bytes) / 1048576.0 / dt_s,
                static_cast<double>(s_bytes) / 1048576.0 / dt_s,
                s_n ? (static_cast<double>(s_us) / static_cast<double>(s_n)) : 0.0,
                static_cast<unsigned long long>(s_us_max),
                static_cast<unsigned>(spec(kStreamColour).slots),
                static_cast<unsigned>(plan_lane(spec(kStreamColour))));
            dbg(cb);
            s_n = 0; s_bytes = 0; s_us = 0; s_us_max = 0; s_last = nowc;
        }
        return ok;
    }
    auto bar = [&](ID3D12Resource* r, D3D12_RESOURCE_STATES a, D3D12_RESOURCE_STATES b) {
        if (r == nullptr || a == b) { return; }
        D3D12_RESOURCE_BARRIER t{};
        t.Type = D3D12_RESOURCE_BARRIER_TYPE_TRANSITION;
        t.Transition.pResource = r;
        t.Transition.Subresource = D3D12_RESOURCE_BARRIER_ALL_SUBRESOURCES;
        t.Transition.StateBefore = a; t.Transition.StateAfter = b;
        in.cl->ResourceBarrier(1, &t);
    };
    // ★ 2026-12-19：按源真实格式算 bpp（HDR FP16=8B/px）；不支持的格式直接放弃（不录非法拷贝）
    const uint32_t bpp = colour_bpp(in.fmt);
    if (bpp == 0u) {
        static int told_fmt = 0;
        if (told_fmt < 5) {
            ++told_fmt;
            char b[128];
            std::snprintf(b, sizeof(b), "colour: unsupported backbuffer fmt=%u -> stream copy skipped",
                          static_cast<unsigned>(in.fmt));
            dbg(b);
        }
        return false;
    }
    const uint32_t pitch = (in.w * bpp + 255u) & ~255u;
    const uint64_t bytes = static_cast<uint64_t>(pitch) * in.h;
    if (dst->GetDesc().Width < bytes) {
        static int told_sz = 0;
        if (told_sz < 5) {
            ++told_sz;
            char b[160];
            std::snprintf(b, sizeof(b),
                          "colour: slot too small (%llu < %llu, fmt=%u bpp=%u) -> skip",
                          static_cast<unsigned long long>(dst->GetDesc().Width),
                          static_cast<unsigned long long>(bytes),
                          static_cast<unsigned>(in.fmt), bpp);
            dbg(b);
        }
        return false;
    }
    bool ok = false;
    // ① 优先：游戏 list 只做本地拷贝 → COPY 引擎 DMA 到跨卡槽（与 MV/DP raw 传输一致）
    //    顺序：record 在游戏 list 写 staging；api_present 的 copy_mode=1 路径先
    //    game_q->Signal(g_frame_fence) 并让 g_copyq Wait；DMA 在 g_copyq 之后执行 ⇒ 有序。
    if (xm_p::g_copy_mode == 1) {
        // ★ 2026-12-19：3 格轮转（游戏队列写 staging 与 DMA 读跨队列无序，单格会撕裂）
        ID3D12Resource* stage = detail::ensure_raw_stage(2 + static_cast<int>(in.slot % 3u), bytes + 256ull);
        if (stage != nullptr) {
            bar(in.bb, static_cast<D3D12_RESOURCE_STATES>(in.bb_state),
                D3D12_RESOURCE_STATE_COPY_SOURCE);
            // buffer 无状态跟踪（D3D12 buffer 隐式 COMMON/COPY）；同一游戏 list 内顺序执行
            detail::tex_to_buf(in.cl, in.bb, stage, in.fmt, in.w, in.h, pitch);
            bar(in.bb, D3D12_RESOURCE_STATE_COPY_SOURCE,
                static_cast<D3D12_RESOURCE_STATES>(in.bb_state));
            ok = detail::add_pending_copy(2, in.slot, dst, stage, bytes);
        }
    }
    // ② 回退（或非 canonical 模式）：直接写共享槽（游戏 list 一次跨卡拷贝）
    if (!ok) {
        bar(in.bb, static_cast<D3D12_RESOURCE_STATES>(in.bb_state),
            D3D12_RESOURCE_STATE_COPY_SOURCE);
        D3D12_TEXTURE_COPY_LOCATION sc{};
        sc.pResource = in.bb;
        sc.Type = D3D12_TEXTURE_COPY_TYPE_SUBRESOURCE_INDEX;
        sc.SubresourceIndex = 0;
        D3D12_TEXTURE_COPY_LOCATION dc{};
        dc.pResource = dst;
        dc.Type = D3D12_TEXTURE_COPY_TYPE_PLACED_FOOTPRINT;
        dc.PlacedFootprint.Offset = 0;
        dc.PlacedFootprint.Footprint.Format = in.fmt;
        dc.PlacedFootprint.Footprint.Width = in.w;
        dc.PlacedFootprint.Footprint.Height = in.h;
        dc.PlacedFootprint.Footprint.Depth = 1;
        dc.PlacedFootprint.Footprint.RowPitch = pitch;
        in.cl->CopyTextureRegion(&dc, 0, 0, 0, &sc, nullptr);
        bar(in.bb, D3D12_RESOURCE_STATE_COPY_SOURCE,
            static_cast<D3D12_RESOURCE_STATES>(in.bb_state));
        ok = true;
    }
    const uint64_t dt = col_qpc_us() - t0;
    mgpu::perf::stage_add("P", "col_cpu", static_cast<double>(dt));
    static uint64_t s_n = 0, s_bytes = 0, s_us = 0, s_us_max = 0, s_last = 0;
    ++s_n; s_bytes += bytes; s_us += dt;
    if (dt > s_us_max) { s_us_max = dt; }
    const uint64_t nowc = static_cast<uint64_t>(GetTickCount64());
    if (s_last == 0ull) { s_last = nowc; }
    if (nowc - s_last >= 1000ull) {
        const double dt_s = static_cast<double>(nowc - s_last) / 1000.0;
        char cb[240];
        std::snprintf(cb, sizeof(cb),
            "[colour] stream(P): n=%llu fail=0 bytes_mb=%.2f bw_mb_s=%.1f "
            "cpu_us=%.0f cpu_max_us=%llu slots=%u len=%u",
            static_cast<unsigned long long>(s_n),
            static_cast<double>(s_bytes) / 1048576.0 / dt_s,
            static_cast<double>(s_bytes) / 1048576.0 / dt_s,
            s_n ? (static_cast<double>(s_us) / static_cast<double>(s_n)) : 0.0,
            static_cast<unsigned long long>(s_us_max),
            static_cast<unsigned>(spec(kStreamColour).slots),
            static_cast<unsigned>(plan_lane(spec(kStreamColour))));
        dbg(cb);
        s_n = 0; s_bytes = 0; s_us = 0; s_us_max = 0; s_last = nowc;
    }
    return ok;
}

}  // namespace mgpu::fg::xm::tx
