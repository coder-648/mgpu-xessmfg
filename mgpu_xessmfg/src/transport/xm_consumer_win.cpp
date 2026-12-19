// ============================================================================
//  mgpu_xessmfg / src / transport / xm_consumer_win.cpp  （Windows，Track B）
// ============================================================================
#include "mgpu/transport/xm_consumer.h"
#ifdef _WIN32
#include <cstddef>
#include <cstdio>
#include <cstdlib>
#include <atomic>
#include <cstring>
#include "mgpu/proto/camera_build.h"
#include "mgpu/fg/codec_win.h"
#include "mgpu/fg/fr_codec_bridge_win.h"
#include "mgpu/transport/acquire_policy.h"   // 26.12：acquire_next 的纯逻辑策略
#include "mgpu/transport/xm_session.h"
#include "mgpu/transport/xm_transport.h"   // ★ 传输协议：流描述里的 lane
#include "mgpu/transport/shared_fence_wait.h"  // ★ 2026-12-19 P0：跨卡 fence 不用 GetCompletedValue

namespace mgpu::fg {


namespace {
void mkname(wchar_t* out, int cap, const char* ansi) { MultiByteToWideChar(CP_UTF8, 0, ansi, -1, out, cap); }
// 码流解码要"具体格式"（typed 变体按格式选 PSO）；typeless 一律映射成族里的具体格式。
DXGI_FORMAT concrete_fmt(DXGI_FORMAT f) {
    switch (f) {
        case DXGI_FORMAT_R16G16_TYPELESS: return DXGI_FORMAT_R16G16_FLOAT;
        case DXGI_FORMAT_R32_TYPELESS:    return DXGI_FORMAT_R32_FLOAT;
        case DXGI_FORMAT_D32_FLOAT:       return DXGI_FORMAT_R32_FLOAT;
        default: return f;
    }
}
}

bool XmConsumer::make_local(DXGI_FORMAT fmt, uint32_t w, uint32_t h,
                            Microsoft::WRL::ComPtr<ID3D12Resource>& out) {
    if (dev_ == nullptr || w == 0 || h == 0) { return false; }
    D3D12_RESOURCE_DESC rd{};
    rd.Dimension = D3D12_RESOURCE_DIMENSION_TEXTURE2D; rd.Width = w; rd.Height = h;
    rd.DepthOrArraySize = 1; rd.MipLevels = 1; rd.Format = fmt; rd.SampleDesc.Count = 1;
    // 验证版用 LAYOUT_UNKNOWN + 显式节点掩码创建本地 MV/depth；ROW_MAJOR 会被 XeFG 拒收。
    rd.Layout = D3D12_TEXTURE_LAYOUT_UNKNOWN;
    // C-2：允许 UAV —— typed 解码直写本地纹理（省掉 scratch + 一次 4K 拷贝）
    rd.Flags = D3D12_RESOURCE_FLAG_ALLOW_UNORDERED_ACCESS;
    D3D12_HEAP_PROPERTIES hp{}; hp.Type = D3D12_HEAP_TYPE_DEFAULT;
    hp.CreationNodeMask = 1; hp.VisibleNodeMask = 1;
    return SUCCEEDED(dev_->CreateCommittedResource(&hp, D3D12_HEAP_FLAG_NONE, &rd,
                                                   D3D12_RESOURCE_STATE_NON_PIXEL_SHADER_RESOURCE, nullptr,
                                                   IID_PPV_ARGS(&out)));
}

bool XmConsumer::open_slots() {
    if (c_ == nullptr || dev_ == nullptr || slots_ == 0 || map_ == nullptr) { return false; }
    if (mv_.size() != slots_) { mv_.resize(slots_); dp_.resize(slots_); fwd_.resize(slots_); }
    const uint32_t ui_n = c_->streams[xm::kStreamUi].slots;
    const uint32_t dh_n = c_->streams[xm::kStreamHudless].slots;
    ui_.resize(ui_n); dh_.resize(dh_n);
    Microsoft::WRL::ComPtr<ID3D12Device3> d3;
    if (FAILED(dev_->QueryInterface(IID_PPV_ARGS(&d3))) || !d3) { return false; }
    if (!heap_ && FAILED(d3->OpenExistingHeapFromFileMapping(map_, IID_PPV_ARGS(&heap_)))) { return false; }
    auto place = [&](uint64_t off, DXGI_FORMAT f, Microsoft::WRL::ComPtr<ID3D12Resource>& r,
                     uint32_t pw = 0u, uint32_t ph = 0u) -> bool {
        D3D12_RESOURCE_DESC rd{};
        rd.Dimension = D3D12_RESOURCE_DIMENSION_TEXTURE2D;
        // UI/H 流常是降采样尺寸：**必须**用 stream 的 slot_w/h 放置，否则行距不一致
        rd.Width = (pw != 0u) ? pw : rend_w_;
        rd.Height = (ph != 0u) ? ph : rend_h_;
        rd.DepthOrArraySize = 1; rd.MipLevels = 1; rd.Format = f; rd.SampleDesc.Count = 1;
        // §27.15d 与生产者逐字段一致：ROW_MAJOR + ALLOW_CROSS_ADAPTER + 具体格式
        rd.Layout = D3D12_TEXTURE_LAYOUT_ROW_MAJOR;   // 共享堆强制要求（与 cross-adapter 成对）
        rd.Flags = D3D12_RESOURCE_FLAG_ALLOW_CROSS_ADAPTER;
        return SUCCEEDED(dev_->CreatePlacedResource(heap_.Get(), off, &rd,
                                                    D3D12_RESOURCE_STATE_COMMON, nullptr,
                                                    IID_PPV_ARGS(&r)));
    };
    const uint64_t mv_off = c_->streams[xm::kStreamMv].offset;
    const uint64_t mv_sz = c_->streams[xm::kStreamMv].slot_size;
    const uint64_t dp_off = c_->streams[xm::kStreamDepth].offset;
    const uint64_t dp_sz = c_->streams[xm::kStreamDepth].slot_size;
    HANDLE proc = nullptr;
    if (c_->producer_pid != 0) {
        proc = OpenProcess(PROCESS_DUP_HANDLE, FALSE, static_cast<DWORD>(c_->producer_pid));
    }
    const uint64_t ui_off = c_->streams[xm::kStreamUi].offset;
    const uint64_t ui_sz = c_->streams[xm::kStreamUi].slot_size;
    const auto uif = static_cast<DXGI_FORMAT>(c_->streams[xm::kStreamUi].format);
    const uint64_t dh_off = c_->streams[xm::kStreamHudless].offset;
    const uint64_t dh_sz = c_->streams[xm::kStreamHudless].slot_size;
    const auto dhf = static_cast<DXGI_FORMAT>(c_->streams[xm::kStreamHudless].format);
    // ★ 2026-12-16（颜色流协议 stream）：槽位 3（历史 HUDless）承载颜色 raw buffer。
    const uint32_t col_n = c_->streams[xm::kStreamHudless].slots;
    if (col_.size() != col_n) { col_.resize(col_n); }
    for (uint32_t s = 0; s < slots_; ++s) {
        if (!mv_[s]) {
            // §27.7 MV 也可能是码流 BUFFER（producer 用 MGPU_CODEC=1 时）
            if (c_->streams[xm::kStreamMv].codec != 0u) {
                D3D12_RESOURCE_DESC bd{};
                bd.Dimension = D3D12_RESOURCE_DIMENSION_BUFFER;
                bd.Width = mv_sz; bd.Height = 1; bd.DepthOrArraySize = 1; bd.MipLevels = 1;
                bd.Format = DXGI_FORMAT_UNKNOWN; bd.SampleDesc.Count = 1;
                bd.Layout = D3D12_TEXTURE_LAYOUT_ROW_MAJOR;
                bd.Flags = D3D12_RESOURCE_FLAG_ALLOW_CROSS_ADAPTER | D3D12_RESOURCE_FLAG_ALLOW_UNORDERED_ACCESS;
                (void)dev_->CreatePlacedResource(heap_.Get(), mv_off + static_cast<uint64_t>(s) * mv_sz,
                                                 &bd, D3D12_RESOURCE_STATE_COMMON, nullptr,
                                                 IID_PPV_ARGS(&mv_[s]));
            } else {
                // ★★ 2026-12-14（MGPU_MV_RAW）：raw 槽必须按**码流几何**放置
                //   （生产者就是 w_s x h_s 放的；用 rend_w_/rend_h_ 会越界/错位，
                //    raw 拷贝只写到本地纹理左上角 ⇒ [diag3] cur.mv=0）。
                const uint32_t sw = c_->streams[xm::kStreamMv].slot_w;
                const uint32_t sh = c_->streams[xm::kStreamMv].slot_h;
                (void)place(mv_off + static_cast<uint64_t>(s) * mv_sz, mvf_, mv_[s],
                            (sw != 0u) ? sw : rend_w_, (sh != 0u) ? sh : rend_h_);
            }
        }
        if (!dp_[s]) {
            if (c_->streams[xm::kStreamDepth].codec != 0u) {
                D3D12_RESOURCE_DESC bd{};
                bd.Dimension = D3D12_RESOURCE_DIMENSION_BUFFER;
                bd.Width = dp_sz; bd.Height = 1; bd.DepthOrArraySize = 1; bd.MipLevels = 1;
                bd.Format = DXGI_FORMAT_UNKNOWN; bd.SampleDesc.Count = 1;
                bd.Layout = D3D12_TEXTURE_LAYOUT_ROW_MAJOR;
                bd.Flags = D3D12_RESOURCE_FLAG_ALLOW_CROSS_ADAPTER | D3D12_RESOURCE_FLAG_ALLOW_UNORDERED_ACCESS;
                (void)dev_->CreatePlacedResource(heap_.Get(), dp_off + static_cast<uint64_t>(s) * dp_sz,
                                                 &bd, D3D12_RESOURCE_STATE_COMMON, nullptr,
                                                 IID_PPV_ARGS(&dp_[s]));
            } else {
                const uint32_t sw = c_->streams[xm::kStreamDepth].slot_w;
                const uint32_t sh = c_->streams[xm::kStreamDepth].slot_h;
                (void)place(dp_off + static_cast<uint64_t>(s) * dp_sz, df_, dp_[s],
                            (sw != 0u) ? sw : rend_w_, (sh != 0u) ? sh : rend_h_);
            }
        }
        if (ui_sz != 0 && s < ui_n && !ui_[s]) {
            if (c_->streams[xm::kStreamUi].codec != 0u) {   // §27.9 UI 支撑域是码流 BUFFER
                D3D12_RESOURCE_DESC bd{};
                bd.Dimension = D3D12_RESOURCE_DIMENSION_BUFFER;
                bd.Width = ui_sz; bd.Height = 1; bd.DepthOrArraySize = 1; bd.MipLevels = 1;
                bd.Format = DXGI_FORMAT_UNKNOWN; bd.SampleDesc.Count = 1;
                bd.Layout = D3D12_TEXTURE_LAYOUT_ROW_MAJOR;
                bd.Flags = D3D12_RESOURCE_FLAG_ALLOW_CROSS_ADAPTER | D3D12_RESOURCE_FLAG_ALLOW_UNORDERED_ACCESS;
                (void)dev_->CreatePlacedResource(heap_.Get(), ui_off + static_cast<uint64_t>(s) * ui_sz,
                                                 &bd, D3D12_RESOURCE_STATE_COMMON, nullptr,
                                                 IID_PPV_ARGS(&ui_[s]));
            } else {
                (void)place(ui_off + static_cast<uint64_t>(s) * ui_sz, uif, ui_[s],
                            c_->streams[xm::kStreamUi].slot_w, c_->streams[xm::kStreamUi].slot_h);
            }
        }
        if (dh_sz != 0 && s < dh_n && !dh_[s]) { (void)place(dh_off + static_cast<uint64_t>(s) * dh_sz, dhf, dh_[s]); }
        // ★ 颜色流槽（raw buffer；跨卡共享堆上的 BUFFER）
        if (col_n != 0u && s < col_n && !col_[s] && dh_sz != 0ull) {
            D3D12_RESOURCE_DESC bd{};
            bd.Dimension = D3D12_RESOURCE_DIMENSION_BUFFER;
            bd.Width = dh_sz; bd.Height = 1; bd.DepthOrArraySize = 1; bd.MipLevels = 1;
            bd.Format = DXGI_FORMAT_UNKNOWN; bd.SampleDesc.Count = 1;
            bd.Layout = D3D12_TEXTURE_LAYOUT_ROW_MAJOR;
            bd.Flags = D3D12_RESOURCE_FLAG_ALLOW_CROSS_ADAPTER |
                       D3D12_RESOURCE_FLAG_ALLOW_UNORDERED_ACCESS;
            (void)dev_->CreatePlacedResource(heap_.Get(),
                dh_off + static_cast<uint64_t>(s) * dh_sz, &bd,
                D3D12_RESOURCE_STATE_COMMON, nullptr, IID_PPV_ARGS(&col_[s]));
        }
        if (!fwd_[s] && proc != nullptr) {
            HANDLE src = reinterpret_cast<HANDLE>(static_cast<uintptr_t>(c_->fence_forward[s]));
            HANDLE dup = nullptr;
            if (src != nullptr && DuplicateHandle(proc, src, GetCurrentProcess(), &dup,
                                                  0, FALSE, DUPLICATE_SAME_ACCESS)) {
                (void)dev_->OpenSharedHandle(dup, IID_PPV_ARGS(&fwd_[s]));
                CloseHandle(dup);
            }
        }
    }
    if (proc != nullptr) { CloseHandle(proc); }
    return true;
}

bool XmConsumer::init(ID3D12Device* device, const wchar_t* /*name*/) {
    if (device == nullptr) { return false; }
    dev_ = device;
    // 1) 打开固定名 anchor（producer 在槽就绪时创建；重建后只改它的 generation/data_name）。
    if (anchor_map_ == nullptr) {
        anchor_map_ = OpenFileMappingA(FILE_MAP_ALL_ACCESS, FALSE, xm::kAnchorName);
        if (anchor_map_ != nullptr) {
            anchor_ = static_cast<xm::XmAnchor*>(
                MapViewOfFile(anchor_map_, FILE_MAP_ALL_ACCESS, 0, 0, sizeof(xm::XmAnchor)));
        }
    }
    // ★ 没有 anchor 就继续等，**绝不回退旧的 kName**：
    //   旧名字可能是上一个进程遗留的 stale mapping（head 永远不涨 → 一直 1X）。
    if (anchor_ == nullptr || anchor_->magic != xm::kMagic ||
        anchor_->data_name[0] == '\0') {
        return false;
    }
    const char* data_name = anchor_->data_name;
    gen_ = anchor_->generation;
    std::snprintf(cur_name_, sizeof(cur_name_), "%s", data_name);
    map_ = OpenFileMappingA(FILE_MAP_ALL_ACCESS, FALSE, data_name);
    if (map_ == nullptr) { return false; }
    void* v = MapViewOfFile(map_, FILE_MAP_ALL_ACCESS, 0, 0, sizeof(xm::XmControl));
    if (v == nullptr) { shutdown(); return false; }
    c_ = static_cast<xm::XmControl*>(v);
    if (c_->magic != xm::kMagic || c_->version != xm::kVersion) { shutdown(); return false; }
    std::printf("[xm] opened data '%s' gen=%u pid=%lu slots=%u head=%llu\n", data_name, gen_,
                static_cast<unsigned long>(c_->producer_pid), c_->slots,
                static_cast<unsigned long long>(c_->frames_published));
    std::printf("[xm] layout: ctl=%zu pub=%zu frames=%zu frame=%zu puboff=%zu\n",
                sizeof(xm::XmControl), sizeof(c_->frames_published),
                sizeof(c_->frames), sizeof(c_->frames[0]),
                static_cast<size_t>(offsetof(xm::XmControl, frames_published)));
    // ★ 端到端对齐（消费者解析视图）：lane 由生产者按共享规则 plan_lane() 发布；
    //   这里把 (proto/impl/lane/几何/槽数) 打出来，与 [host] plan / [tx] applied 的
    //   `L<n>` 字段逐项比对即可确认协议一致。
    {
        char b[288]; size_t used = 0u;
        const char* nm[4] = { "mv", "dp", "ui", "colour" };
        for (uint32_t i = 0; i < 4u && used < sizeof(b); ++i) {
            const xm::XmStreamShared& ss = c_->streams[i];
            const uint32_t proto = (ss.lane == 1u || ss.lane == 2u || ss.lane == 5u) ? 1u
                                 : (ss.lane == 3u || ss.lane == 4u) ? 2u
                                 : (ss.lane == 6u) ? 4u : 0u;
            const uint32_t impl = (ss.lane == 2u) ? 1u : (ss.lane == 5u ? 2u : 0u);
            const int w = std::snprintf(b + used, sizeof(b) - used,
                                        "%s(p%u i%u %ux%u sl%u L%u)%s", nm[i], proto, impl,
                                        ss.width, ss.height, ss.slots, ss.lane,
                                        (i + 1u < 4u) ? " " : "");
            if (w <= 0) { break; }
            used += static_cast<size_t>(w);
        }
        std::printf("[rx] streams: %s\n", b);
        std::fflush(stdout);
    }
    // ---- v4 canonical 硬检查（13 §13.8）----
    //   不是"尽力兼容"：做不到就**直接告知**（打印原因 + unsupported()），由上层停在 1X。
    //   绝不允许悄悄退回纹理槽/降采样解码 —— 那是"测完再开"的降级方案。
    {
        const xm::CanonicalCheck cc = xm::check_canonical(*c_);
        unsupported_ = !cc.ok;
        unsupported_reason_ = cc.reason;
        if (unsupported_) {
            std::printf("[xm] UNSUPPORTED: %s (reason=%u) - this build requires the canonical\n"
                        "     transport (100%% + lossless codec mv/depth/patch); no silent\n"
                        "     fallback. FG stays at 1X.\n",
                        xm::unsupported_text(cc.reason), cc.reason);
        } else if (c_->degraded != 0u) {
            std::printf("[xm] NOTE: producer declared a DEGRADED transport (resample copy);"
                        " canonical form is codec 100%%.\n");
        }
    }
    std::fflush(stdout);
    // P1-7：写会话 token + 请求位（producer 发现变化会清 ACK/水位，避免旧 ACK 领先）。
    session_ = xm::make_consumer_session(GetCurrentProcessId(),
                                         static_cast<uint64_t>(GetTickCount64()));
    c_->consumer_session = session_;
    c_->request_mask = xm::kReqMv | xm::kReqDepth | xm::kReqMeta;
    slots_ = c_->slots;
    rend_w_ = c_->streams[xm::kStreamMv].width;
    rend_h_ = c_->streams[xm::kStreamMv].height;
    mvf_ = concrete_fmt(static_cast<DXGI_FORMAT>(c_->streams[xm::kStreamMv].format));
    df_ = concrete_fmt(static_cast<DXGI_FORMAT>(c_->streams[xm::kStreamDepth].format));
    (void)open_slots();
    if (rend_w_ && rend_h_ && mvf_ != DXGI_FORMAT_UNKNOWN) {
        // ★★ 2026-12-14（MGPU_MV_RAW / 33% MV）：本地 MV/Depth 必须是**码流几何**
        //   （1267x712），不是渲染尺寸。否则 raw texcopy / decode 只写左上角，
        //   XeFG 读到的中心区域是 0（[diag3] cur.mv=0，画面像 keep2x）。
        const uint32_t lw = (c_ != nullptr && c_->streams[xm::kStreamMv].slot_w != 0u)
                                ? c_->streams[xm::kStreamMv].slot_w : rend_w_;
        const uint32_t lh = (c_ != nullptr && c_->streams[xm::kStreamMv].slot_h != 0u)
                                ? c_->streams[xm::kStreamMv].slot_h : rend_h_;
        // ★ L5（2026-12-11，对齐 lock_frame 的 --prefetch-inputs）：本地 MV/Depth
        //   **双缓冲**。预取要解下一槽，而本批的 Execute 可能还在读本槽的解码结果
        //   （100% 传输时 stage_record_own 直接 tag 这两张 local），单缓冲会撕裂。
        for (int i = 0; i < 4; ++i) {
            (void)make_local(mvf_, lw, lh, mv_local_[i]);
            (void)make_local(DXGI_FORMAT_R32_FLOAT, lw, lh, depth_local_[i]);
        }
    }
    return true;
}

void XmConsumer::pair_select(const mgpu_pair_proto::PairProtocolSpec& spec) {
    pair_spec_ = spec;
    if (!mgpu_pair_proto::valid_spec(pair_spec_)) {
        pair_spec_ = mgpu_pair_proto::default_spec(mgpu_pair_proto::kPairProtoV1);
    }
    const uint32_t caps = (c_ != nullptr) ? c_->pair_proto_caps : 0u;
    // 能力协商：生产者明确声明不支持所选协议时降级到 v1。
    if (pair_spec_.protocol == mgpu_pair_proto::kPairProtoV2 && caps != 0u &&
        (caps & mgpu_pair_proto::kPairCapV2) == 0u) {
        char b[96]; mgpu_pair_proto::format_spec(pair_spec_, b, sizeof(b));
        std::printf("[pair-proto] producer caps=0x%X lack v2 -> fallback v1 (requested %s)\n",
                    caps, b);
        pair_spec_ = mgpu_pair_proto::default_spec(mgpu_pair_proto::kPairProtoV1);
    }
    if (c_ != nullptr) {
        c_->pair_proto_ver = pair_spec_.version;
        c_->pair_proto     = pair_spec_.protocol;
        c_->pair_flags     = pair_spec_.flags;
        c_->pair_watermark_key   = 0ull;
        c_->pair_watermark_seq12 = 0u;
        c_->pair_watermark_ms12  = 0u;
        c_->pair_stat_miss = 0ull;
        c_->pair_stat_reanchor = 0ull;
        MemoryBarrier();
    }
    char b[96]; mgpu_pair_proto::format_spec(pair_spec_, b, sizeof(b));
    std::printf("[pair-proto] consumer selected %s caps=0x%X effective_proto=%u\n",
                b, caps, pair_spec_.protocol);
    std::fflush(stdout);
}

void XmConsumer::pair_update_watermark(uint64_t key, uint32_t seq12, uint32_t ms12,
                                       bool reanchor) {
    if (c_ == nullptr) { return; }
    if (reanchor) {
        ++c_->pair_stat_reanchor;
    } else if (key != 0ull) {
        c_->pair_watermark_key = key;
        c_->pair_watermark_seq12 = seq12;
        c_->pair_watermark_ms12 = ms12;
    }
    if (key != 0ull && reanchor) {
        c_->pair_watermark_key = key;
        c_->pair_watermark_seq12 = seq12;
        c_->pair_watermark_ms12 = ms12;
    }
    MemoryBarrier();
}

void XmConsumer::shutdown() {
    mv_.clear(); dp_.clear(); fwd_.clear(); ui_.clear(); dh_.clear(); col_.clear();
    for (int i = 0; i < 4; ++i) { mv_local_[i].Reset(); depth_local_[i].Reset(); }
    if (c_ != nullptr) { UnmapViewOfFile(c_); c_ = nullptr; }
    if (map_ != nullptr) { CloseHandle(map_); map_ = nullptr; }
    if (anchor_ != nullptr) { UnmapViewOfFile(anchor_); anchor_ = nullptr; }
    if (anchor_map_ != nullptr) { CloseHandle(anchor_map_); anchor_map_ = nullptr; }
    dev_ = nullptr; slots_ = 0; last_ = 0; gen_ = 0; cur_name_[0] = '\0';
}

bool XmConsumer::poll_reinit(ID3D12Device* device) {
    if (anchor_map_ == nullptr) {
        anchor_map_ = OpenFileMappingA(FILE_MAP_ALL_ACCESS, FALSE, xm::kAnchorName);
        if (anchor_map_ != nullptr) {
            anchor_ = static_cast<xm::XmAnchor*>(
                MapViewOfFile(anchor_map_, FILE_MAP_ALL_ACCESS, 0, 0, sizeof(xm::XmAnchor)));
        }
    }
    if (anchor_ == nullptr || anchor_->magic != xm::kMagic) { return false; }
    const uint32_t g = anchor_->generation;
    if (g == gen_ && std::strcmp(cur_name_, anchor_->data_name) == 0) { return false; }
    ID3D12Device* dev = (dev_ != nullptr) ? dev_ : device;
    if (dev == nullptr) { return false; }
    std::printf("[xm] anchor generation %u -> %u (%s)\n", gen_, g, anchor_->data_name);
    std::fflush(stdout);
    shutdown();
    return init(dev);
}

bool XmConsumer::acquire(uint32_t& out_slot, uint64_t& out_seq, uint32_t& out_frame_id) {
    if (c_ == nullptr || slots_ == 0) { return false; }
    // P1-7：producer 因新会话清过水位（frames_published==0）时，本地 last_ 必须归零，
    // 否则新会话的第一帧会被当成“旧帧”跳过。
    if (c_->frames_published == 0ull && last_ != 0ull) { last_ = 0ull; }
    uint32_t best = 0xFFFFFFFFu; uint64_t best_key = last_;
    for (uint32_t s = 0; s < slots_; ++s) {
        const xm::XmFrameShared& fr = c_->frames[s];
        if (fr.published == 0u || fr.frame_key <= best_key) { continue; }
        // 只取“GPU 拷贝已经完成”的槽：published 在 Signal 之后写入，fence 未必完成。
        // 阻塞等待会把 consumer 主循环钉到游戏帧率（实测 heavy 10-22ms）。
        ID3D12Fence* f = (s < fwd_.size()) ? fwd_[s].Get() : nullptr;
        if (f != nullptr && fr.published != 0ull &&
            !shared_fence_completed(f, fr.published)) {
            continue;
        }
        best_key = fr.frame_key; best = s;
    }
    if (best == 0xFFFFFFFFu) { return false; }
    out_slot = best; out_seq = best_key; out_frame_id = c_->frames[best].frame_id;
    last_ = best_key;
    return true;
}

bool XmConsumer::acquire_fifo(uint32_t& out_slot, uint64_t& out_seq, uint32_t& out_frame_id) {
    if (c_ == nullptr || slots_ == 0) { return false; }
    if (c_->frames_published == 0ull && last_ != 0ull) { last_ = 0ull; }
    uint32_t best = 0xFFFFFFFFu; uint64_t best_key = 0ull;
    for (uint32_t s = 0; s < slots_; ++s) {
        const xm::XmFrameShared& fr = c_->frames[s];
        if (fr.published == 0u || fr.frame_key <= last_) { continue; }
        ID3D12Fence* f = (s < fwd_.size()) ? fwd_[s].Get() : nullptr;
        if (f != nullptr && fr.published != 0ull &&
            !shared_fence_completed(f, fr.published)) { continue; }
        if (best == 0xFFFFFFFFu || fr.frame_key < best_key) { best_key = fr.frame_key; best = s; }
    }
    if (best == 0xFFFFFFFFu) { return false; }
    out_slot = best; out_seq = best_key; out_frame_id = c_->frames[best].frame_id;
    last_ = best_key;
    return true;
}
bool XmConsumer::acquire_any(uint32_t& out_slot, uint64_t& out_seq, uint32_t& out_frame_id) {
    if (c_ == nullptr || slots_ == 0) { return false; }
    if (c_->frames_published == 0ull && last_ != 0ull) { last_ = 0ull; }
    uint32_t best = 0xFFFFFFFFu; uint64_t best_key = last_;
    max_key_ = 0;
    for (uint32_t s = 0; s < slots_; ++s) {
        const xm::XmFrameShared& fr = c_->frames[s];
        if (fr.published != 0u && fr.frame_key > max_key_) { max_key_ = fr.frame_key; }
        if (fr.published == 0u || fr.frame_key <= last_) { continue; }
        {
            ID3D12Fence* f = (s < fwd_.size()) ? fwd_[s].Get() : nullptr;
            if (f != nullptr && !shared_fence_completed(f, fr.published)) { continue; }
        }
        // fifo_：取**最旧的**未消费 publication（key 递增，跳过数 -> 0）；
        // 默认：取最新（v1 行为；延迟最低但会跳过中间帧，26.14-2 禁止）。
        if (best == 0xFFFFFFFFu ||
            (fifo_ ? (fr.frame_key < best_key) : (fr.frame_key > best_key))) {
            best_key = fr.frame_key; best = s;
        }
    }
    if (best == 0xFFFFFFFFu) {
        // 自愈：本地水位与 producer 发布数严重脱节（会话重置/槽复用/帧键重排）时归零重扫一次。
        const uint64_t pub = c_->frames_published;
        if (pub != 0ull && (last_ > pub + slots_ || pub > last_ + static_cast<uint64_t>(slots_) * 4ull)) {
            last_ = 0ull; best_key = 0ull; best = 0xFFFFFFFFu; max_key_ = 0ull;
            for (uint32_t s = 0; s < slots_; ++s) {
                const xm::XmFrameShared& fr = c_->frames[s];
                if (fr.published != 0u && fr.frame_key > max_key_) { max_key_ = fr.frame_key; }
                if (fr.published != 0u && fr.frame_key != 0ull && fr.frame_key > best_key) {
                    ID3D12Fence* f = (s < fwd_.size()) ? fwd_[s].Get() : nullptr;
                    if (f != nullptr && !shared_fence_completed(f, fr.published)) { continue; }
                    best_key = fr.frame_key; best = s;
                }
            }
        }
        if (best == 0xFFFFFFFFu) { return false; }
    }
    if (best_key > last_ + 1ull && last_ != 0ull) { jumped_ += (best_key - last_ - 1ull); }
    out_slot = best; out_seq = best_key; out_frame_id = c_->frames[best].frame_id;
    last_ = best_key;
    return true;
}

// 26_CONSUMER_V2 §26.12：严格 FIFO 取帧（v2 线程 A 唯一使用）。
// 与 acquire_any(fifo=true) 同策略，但策略体走纯逻辑 `xm::pick_next_key()`（可离线单测）。
bool XmConsumer::acquire_next(uint32_t& out_slot, uint64_t& out_seq, uint32_t& out_frame_id) {
    if (c_ == nullptr || slots_ == 0u) { return false; }
    if (c_->frames_published == 0ull && last_ != 0ull) { last_ = 0ull; }
    const uint32_t n = (slots_ < xm::kMaxSlots) ? slots_ : xm::kMaxSlots;
    uint64_t keys[xm::kMaxSlots]{};
    bool     pres[xm::kMaxSlots]{};
    uint64_t lmax = 0ull;   // 本帧环里现存 key 的最大值（最新发布）
    for (uint32_t s = 0; s < n; ++s) {
        bool ready = (c_->frames[s].published != 0u);
        if (ready) {
            ID3D12Fence* f = (s < fwd_.size()) ? fwd_[s].Get() : nullptr;
            if (f != nullptr && !shared_fence_completed(f, c_->frames[s].published)) {
                ready = false;
            }
        }
        pres[s] = ready;
        keys[s] = pres[s] ? c_->frames[s].frame_key : 0ull;
        if (pres[s] && keys[s] > max_key_) { max_key_ = keys[s]; }
        if (pres[s] && keys[s] > lmax) { lmax = keys[s]; }
    }
    // 33：**通用 seek 最新**。发布(ring)是连续的，而 acquire 在 1X/MEASURE 被门控暂停(last_ 冻结)，
    //   生产端仍在发。任何"落后最新 lmax 超过 kSeekLag"的场合——连接、1X→FG、菜单→游戏、卡顿恢复——
    //   都直接在最新一帧呈现，绝不从头 FIFO 回放旧发布(否则回放期间多 present → 顶 120，约半程才追上)。
    //   稳态下 last_≈lmax(每帧都取最新)，只有真落后才触发；kSeekLag 容忍 1~2 帧正常抖动。
    constexpr uint64_t kSeekLag = 2ull;
    if (lmax != 0ull && (last_ == 0ull || lmax > last_ + kSeekLag)) {
        for (uint32_t s = 0; s < n; ++s) {
            if (pres[s] && keys[s] == lmax) {
                out_slot = s; out_seq = lmax; out_frame_id = c_->frames[s].frame_id;
                if (last_ != 0ull && lmax > last_) { jumped_ += lmax - last_; }   // 诊断：跳过量
                last_ = lmax;
                return true;
            }
        }
    }
    xm::PickResult r = xm::pick_next_key(keys, pres, n, last_, /*fifo=*/true);
    if (!r.found) {
        // 自愈（与 acquire_any 同规则）：本地水位与生产者严重脱节时归零重扫一次。
        const uint64_t pub = c_->frames_published;
        if (pub != 0ull &&
            (last_ > pub + slots_ || pub > last_ + static_cast<uint64_t>(slots_) * 4ull)) {
            last_ = 0ull;
            r = xm::pick_next_key(keys, pres, n, last_, /*fifo=*/true);
        }
        if (!r.found) { return false; }
    }
    jumped_ += r.jump;
    out_slot = r.idx; out_seq = r.key; out_frame_id = c_->frames[r.idx].frame_id;
    last_ = r.key;
    return true;
}

void XmConsumer::ack(uint64_t seq) {
    if (c_ == nullptr) { return; }
    for (uint32_t s = 0; s < slots_; ++s) {
        if (c_->frames[s].frame_key == seq) {
            // 只把“这一 publication”记成已消费（token，不是水位；I2）。
            xm::ack_publication(*c_, s);
            return;
        }
    }
}

PairHit XmConsumer::pair(const PairQuery& q) const {
    PairHit hit;
    if (c_ == nullptr || slots_ == 0) { return hit; }
    uint64_t best = ~0ull;
    const bool by_time = (q.frame_id == 0u);   // 无颜色 marker：按抓取时刻配对
    for (uint32_t s = 0; s < slots_; ++s) {
        const xm::XmFrameShared& fr = c_->frames[s];
        if (fr.published == 0u) { continue; }
        if (!by_time && (fr.frame_id & kFrameIdMask) != (q.frame_id & kFrameIdMask)) { continue; }
        const uint64_t a = fr.qpc_ms, b = q.qpc_ms;
        const uint64_t d = (a > b) ? (a - b) : (b - a);
        const uint64_t win = by_time ? (q.window_ms * 3ull) : q.window_ms;   // 抓取到呈现有延迟
        if (d <= win && d < best) { best = d; hit.kind = PairKind::Exact; hit.slot = static_cast<int>(s); hit.seq = fr.frame_key; }
    }
    return hit;
}

ID3D12Fence* XmConsumer::fence(uint32_t slot) const { return (slot < fwd_.size()) ? fwd_[slot].Get() : nullptr; }

bool XmConsumer::peek_latest_ready(uint32_t& out_slot) const {
    if (c_ == nullptr || slots_ == 0u) { return false; }
    uint32_t best = 0xFFFFFFFFu;
    uint64_t best_key = 0ull;
    for (uint32_t s = 0; s < slots_; ++s) {
        const xm::XmFrameShared& fr = c_->frames[s];
        if (fr.published == 0ull) { continue; }
        ID3D12Fence* f = (s < fwd_.size()) ? fwd_[s].Get() : nullptr;
        if (f != nullptr && !shared_fence_completed(f, fr.published)) { continue; }
        if (best == 0xFFFFFFFFu || fr.frame_key > best_key) { best_key = fr.frame_key; best = s; }
    }
    if (best == 0xFFFFFFFFu) { return false; }
    out_slot = best;
    return true;
}
uint64_t XmConsumer::fence_value(uint32_t slot) const { return (c_ && slot < slots_) ? c_->frames[slot].published : 0ull; }

bool XmConsumer::wait_ready(uint32_t slot) const {
    ID3D12Fence* f = fence(slot);
    const uint64_t val = fence_value(slot);
    if (f == nullptr || val == 0ull) { return true; }
    return shared_fence_wait(f, val, 1000u);
}


// §27.16 方案A：把池纹理共享给生产者（生产者直接往里拷 MV/Depth）。
//   共享句柄必须是 SHARED 堆上的 committed 资源（UNKNOWN 布局，XeFG 认可）。
bool XmConsumer::publish_pools(ID3D12Device* device, ID3D12Resource* const* mv,
                               ID3D12Resource* const* dp, uint32_t count, uint32_t w, uint32_t h) {
    if (c_ == nullptr || device == nullptr || mv == nullptr || dp == nullptr) { return false; }
    if (count == 0u || count > xm::kMaxPools) { return false; }
    Microsoft::WRL::ComPtr<ID3D12Device1> d1;
    if (FAILED(device->QueryInterface(IID_PPV_ARGS(&d1))) || !d1) { return false; }
    for (uint32_t i = 0; i < count; ++i) {
        if (mv[i] == nullptr || dp[i] == nullptr) { return false; }
        HANDLE hm = nullptr, hd = nullptr;
        if (FAILED(d1->CreateSharedHandle(mv[i], nullptr, GENERIC_ALL, nullptr, &hm))) { return false; }
        if (FAILED(d1->CreateSharedHandle(dp[i], nullptr, GENERIC_ALL, nullptr, &hd))) { return false; }
        c_->pool_mv_handle[i] = static_cast<uint64_t>(reinterpret_cast<uintptr_t>(hm));
        c_->pool_dp_handle[i] = static_cast<uint64_t>(reinterpret_cast<uintptr_t>(hd));
        c_->pool_filled_seq[i] = 0ull;
    }
    c_->consumer_pid = GetCurrentProcessId();
    c_->pool_w = w;
    c_->pool_h = h;
    c_->pool_count = count;      // 最后写：生产者看到非 0 才开始用
    return true;
}

CameraFrame XmConsumer::camera(uint32_t slot) const {
    CameraFrame cam{};
    if (c_ == nullptr || slot >= slots_) { return cam; }
    const xm::XmFrameShared& fr = c_->frames[slot];
    if ((fr.flags & xm::kFrameHasMatrix) == 0u) { return cam; }
    if (fr.vfov_rad <= 0.0f || fr.near_plane <= 0.0f || fr.far_plane <= fr.near_plane || fr.render_h == 0u) { return cam; }
    const float aspect = static_cast<float>(fr.render_w) / static_cast<float>(fr.render_h);
    const bool inv = (fr.flags & xm::kFrameDepthInverted) != 0u;
    return camera_from_vp(fr.view_to_clip, fr.vfov_rad, aspect, fr.near_plane, fr.far_plane, inv,
                          fr.jitter_x, fr.jitter_y, fr.mv_scale_x, fr.mv_scale_y);
}

}  // namespace mgpu::fg
#endif  // _WIN32
