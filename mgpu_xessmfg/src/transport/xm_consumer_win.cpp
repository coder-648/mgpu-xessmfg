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
#include "mgpu/transport/fg_link.h"   // ★ 2026-12-23（76）：FgLink（worker HELLO/READY）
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
        std::lock_guard<std::recursive_mutex> lk(mu_);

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
        std::lock_guard<std::recursive_mutex> lk(mu_);

    if (c_ == nullptr || dev_ == nullptr || slots_ == 0 || map_ == nullptr) { return false; }
    // ★ 2026-12-24（PBZ 变长切换偶发 0xC0000005 硬化）：layout 换代瞬间 c_ 可能是半初始化/旧值的
    //   短暂视图；槽数越界直接拒绝并让上层重试，绝不能用越界 slots 去 resize/索引。
    if (slots_ > xm::kMaxSlots) { return false; }
    if (mv_.size() != slots_) { mv_.resize(slots_); dp_.resize(slots_); fwd_.resize(slots_); }
    const uint32_t ui_n = c_->streams[xm::kStreamUi].slots;
    const uint32_t dh_n = c_->streams[xm::kStreamHudless].slots;
    if (ui_n > xm::kMaxSlots || dh_n > xm::kMaxSlots) { return false; }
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
    // ★ 2026-12-24：任一必需共享槽创建失败（换代竞态/堆映射未就绪）→ 拒绝本次 mapping，
    //   让 host 的 poll_reinit/init 循环重试；不能带着 null 资源继续跑（后续 decode 会崩）。
    for (uint32_t s = 0; s < slots_; ++s) {
        if (mv_sz != 0ull && !mv_[s]) { return false; }
        if (dp_sz != 0ull && !dp_[s]) { return false; }
        if (dh_sz != 0ull && col_n != 0u && s < col_n && !col_[s]) { return false; }
    }
    return true;
}

bool XmConsumer::init(ID3D12Device* device, const wchar_t* /*name*/) {
        std::lock_guard<std::recursive_mutex> lk(mu_);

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
    // ★ 2026-12-23（76 epoch）：session token 只在**本进程首次 init** 生成；poll_reinit（anchor
    //   generation 变化 → shutdown+init）必须沿用同一 token —— 否则每次 ring 重开都变成
    //   "新 consumer session"，producer 会再触发 relayout → worker 再 poll_reinit → 死循环。
    if (session_ == 0ull) {
        session_ = xm::make_consumer_session(GetCurrentProcessId(),
                                             static_cast<uint64_t>(GetTickCount64()));
    }
    // ★ 2026-12-23（consumer 重启/producer 重置竞态）：**在宣告新 session 之前**把水位放到
    //   当前已发布处，忽略属于上一个 consumer/上一段布局的旧 publication（它们随后会被
    //   producer 的 session reset / relayout 清掉；新布局 generation 变化后 poll_reinit
    //   会按新 mapping 重新 init 并 last_=0）。
    last_ = c_->frames_published;
    c_->consumer_session = session_;
    if (epoch_ != 0u) { c_->worker_epoch = epoch_; }   // ★ 76：worker HELLO epoch（producer 据此 begin_epoch）
    if (worker_ready_ && epoch_ != 0u) {
        // ★ 76：producer 重新改 layout（新 XmControl）后，worker 对同一 epoch 仍是 READY，
        //   把 worker_ready_epoch 写回新控制块，否则 producer 的 worker_ready 门控会卡死。
        c_->worker_ready_epoch = epoch_;
        MemoryBarrier();
    }
    c_->request_mask = xm::kReqMv | xm::kReqDepth | xm::kReqMeta;
    slots_ = c_->slots;
    // ★ 2026-12-24（layout 换代竞态硬化）：c_ 可能刚被 producer 重建/尚未写完；
    //   槽数/流槽数越界直接拒绝，让调用方（host ring.init / poll_reinit）重试。
    if (slots_ == 0u || slots_ > xm::kMaxSlots) {
        std::printf("[xm] reject mapping '%s': bad slots=%u (retry)\n", data_name, slots_);
        std::fflush(stdout);
        shutdown();
        return false;
    }
    for (uint32_t i = 0; i < xm::kMaxStreams; ++i) {
        if (c_->streams[i].slots > xm::kMaxSlots) {
            std::printf("[xm] reject mapping '%s': bad stream[%u].slots=%u (retry)\n",
                        data_name, i, c_->streams[i].slots);
            std::fflush(stdout);
            shutdown();
            return false;
        }
    }
    rend_w_ = c_->streams[xm::kStreamMv].width;
    rend_h_ = c_->streams[xm::kStreamMv].height;
    mvf_ = concrete_fmt(static_cast<DXGI_FORMAT>(c_->streams[xm::kStreamMv].format));
    df_ = concrete_fmt(static_cast<DXGI_FORMAT>(c_->streams[xm::kStreamDepth].format));
    if (!open_slots()) {
        std::printf("[xm] open_slots failed for '%s' -> reject mapping (retry)\n", data_name);
        std::fflush(stdout);
        shutdown();
        return false;
    }
    fwd0_at_init_ = c_->fence_forward[0];   // ★ 85 §20.5：记下本次 init 打开的槽 fence 句柄值（供检测 producer adopt 重建 fence）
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
        std::lock_guard<std::recursive_mutex> lk(mu_);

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
        std::lock_guard<std::recursive_mutex> lk(mu_);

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
        std::lock_guard<std::recursive_mutex> lk(mu_);

    mv_.clear(); dp_.clear(); fwd_.clear(); ui_.clear(); dh_.clear(); col_.clear();
    for (int i = 0; i < 4; ++i) { mv_local_[i].Reset(); depth_local_[i].Reset(); }
    // ★ 2026-12-23（黑屏真根因）：heap_ 是从旧代 map_ 打开的；shutdown 必须 Reset，
    //   否则 poll_reinit 换到新 anchor generation 后，open_slots 的 `if (!heap_)` 会
    //   继续把全部共享槽（colour/mv/dp/ui/dh）放到**上一代旧堆**上 —— CPU 视图
    //   （新映射）看得到 producer 数据，GPU 却从旧映射读到全 0 ⇒ stream 颜色全黑、
    //   MV/DP 也全 0（WGC 不读共享槽所以不受影响）。
    heap_.Reset();
    patch_local_.Reset();
    if (c_ != nullptr) { UnmapViewOfFile(c_); c_ = nullptr; }
    if (map_ != nullptr) { CloseHandle(map_); map_ = nullptr; }
    if (anchor_ != nullptr) { UnmapViewOfFile(anchor_); anchor_ = nullptr; }
    if (anchor_map_ != nullptr) { CloseHandle(anchor_map_); anchor_map_ = nullptr; }
    dev_ = nullptr; slots_ = 0; last_ = 0; gen_ = 0; cur_name_[0] = '\0';
}

// ★ 2026-12-27（85 §20.5 性能）：只重开槽共享 fence（producer adopt 重建 fence 后句柄变化）。
//   槽 placed 资源/堆/映射保持不变 → 免掉 shutdown+init 的 ~280ms（热备首帧）。
bool XmConsumer::refresh_fences() {
        std::lock_guard<std::recursive_mutex> lk(mu_);

    if (c_ == nullptr || dev_ == nullptr || slots_ == 0u || map_ == nullptr) { return false; }
    if (slots_ > xm::kMaxSlots) { return false; }
    HANDLE proc = nullptr;
    if (c_->producer_pid != 0) {
        proc = OpenProcess(PROCESS_DUP_HANDLE, FALSE, static_cast<DWORD>(c_->producer_pid));
    }
    if (proc == nullptr) { return false; }
    std::vector<Microsoft::WRL::ComPtr<ID3D12Fence>> nf(slots_);
    bool ok = true;
    for (uint32_t s = 0; s < slots_; ++s) {
        HANDLE src = reinterpret_cast<HANDLE>(static_cast<uintptr_t>(c_->fence_forward[s]));
        if (src == nullptr) { ok = false; break; }
        HANDLE dup = nullptr;
        if (!DuplicateHandle(proc, src, GetCurrentProcess(), &dup, 0, FALSE,
                             DUPLICATE_SAME_ACCESS)) { ok = false; break; }
        ID3D12Fence* f = nullptr;
        const HRESULT hr = dev_->OpenSharedHandle(dup, IID_PPV_ARGS(&f));
        CloseHandle(dup);
        if (FAILED(hr) || f == nullptr) { ok = false; break; }
        nf[s].Attach(f);
    }
    CloseHandle(proc);
    if (!ok) { return false; }
    fwd_.swap(nf);
    fwd0_at_init_ = c_->fence_forward[0];
    return true;
}

bool XmConsumer::poll_reinit(ID3D12Device* device) {
        std::lock_guard<std::recursive_mutex> lk(mu_);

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
    const uint32_t keep_epoch = epoch_;
    shutdown();
    epoch_ = keep_epoch;
    return init(dev);
}

// ★ 2026-12-23（76）：worker READY —— 写 XmControl/FgLink，供 producer/supervisor 推进。
void XmConsumer::mark_worker_ready(uint32_t e) {
        std::lock_guard<std::recursive_mutex> lk(mu_);

    if (e != 0u) { epoch_ = e; }
    worker_ready_ = true;
    if (c_ != nullptr) {
        c_->worker_epoch = epoch_;
        c_->worker_ready_epoch = epoch_;
        MemoryBarrier();
    }
    mgpu::fg::FgLink* L = mgpu::fg::fg_link_open();
    if (mgpu::fg::fg_link_valid(L)) {
        L->worker_epoch = epoch_;
        L->worker_ready_epoch = epoch_;
        L->worker_state = mgpu::fg::kWorkerReady;
        L->worker_hb_ms = mgpu::fg::fg_link_tick_ms();
        MemoryBarrier();
    }
}

bool XmConsumer::acquire(uint32_t& out_slot, uint64_t& out_seq, uint32_t& out_frame_id) {
        std::lock_guard<std::recursive_mutex> lk(mu_);

    if (c_ == nullptr || slots_ == 0) { return false; }
    // P1-7：producer 因新会话清过水位（frames_published==0）时，本地 last_ 必须归零，
    // 否则新会话的第一帧会被当成“旧帧”跳过。
    if (c_->frames_published == 0ull && last_ != 0ull) { last_ = 0ull; }
    uint32_t best = 0xFFFFFFFFu; uint64_t best_key = last_;
    // ★ 2026-12-28 diag（UE5 回归：acquire 一直拿不到帧）：1Hz 打“跳过原因”
    int d_epbad = 0, d_nokey = 0, d_fw = 0;
    uint64_t d_maxk = 0; uint32_t d_epseen = 0;
    for (uint32_t s = 0; s < slots_; ++s) {
        const xm::XmFrameShared& fr = c_->frames[s];
        if (fr.frame_key > d_maxk) { d_maxk = fr.frame_key; d_epseen = fr.epoch; }
        if (!frame_epoch_ok(fr)) { ++d_epbad; continue; }
        if (fr.published == 0u || fr.frame_key <= best_key) { ++d_nokey; continue; }
        // 只取“GPU 拷贝已经完成”的槽：published 在 Signal 之后写入，fence 未必完成。
        // 阻塞等待会把 consumer 主循环钉到游戏帧率（实测 heavy 10-22ms）。
        ID3D12Fence* f = (s < fwd_.size()) ? fwd_[s].Get() : nullptr;
        if (f != nullptr && fr.published != 0ull &&
            !shared_fence_completed(f, fr.published)) {
            ++d_fw; continue;
        }
        best_key = fr.frame_key; best = s;
    }
    {
        static uint64_t s_last_ms = 0ull, s_calls = 0ull, s_epb = 0ull, s_nk = 0ull, s_fw = 0ull, s_mk = 0ull;
        static uint32_t s_eps = 0u;
        ++s_calls; s_epb += static_cast<uint64_t>(d_epbad); s_nk += static_cast<uint64_t>(d_nokey);
        s_fw += static_cast<uint64_t>(d_fw); if (d_maxk > s_mk) { s_mk = d_maxk; }
        if (d_epseen != 0u) { s_eps = d_epseen; }
        const uint64_t nowms = GetTickCount64();
        if (s_last_ms == 0ull) { s_last_ms = nowms; }
        else if (nowms - s_last_ms >= 1000ull) {
            if (s_epb != 0ull || s_nk != 0ull || s_fw != 0ull) {
                std::printf("[xm-acc] 1s: calls=%llu epoch_bad=%llu nokey=%llu fwait=%llu"
                            " | epoch_=%u seen_epoch=%u max_key=%llu last_=%llu\n",
                            static_cast<unsigned long long>(s_calls),
                            static_cast<unsigned long long>(s_epb),
                            static_cast<unsigned long long>(s_nk),
                            static_cast<unsigned long long>(s_fw),
                            epoch_, s_eps,
                            static_cast<unsigned long long>(s_mk),
                            static_cast<unsigned long long>(last_));
                std::fflush(stdout);
            }
            s_last_ms = nowms; s_calls = s_epb = s_nk = s_fw = 0ull; s_mk = 0ull;
        }
    }
    if (best == 0xFFFFFFFFu) {
        // ★ 2026-12-28（UE5 回归：consumer 进插值后卡死、in=0、worker 空转）：
        //   槽共享 fence 句柄陈旧（producer adopt / 重建 fence）时 `shared_fence_completed(f, published)`
        //   永远 false → acquire 一帧也拿不到（日志同时会打 `[fence-wait] SKIP GPU wait: value=… not reached`）。
        //   这里检测到「有候选但全卡在 fence」→ 调 refresh_fences() 重新 dup 句柄，下一次 acquire 即可恢复。
        static uint64_t s_last_refresh_ms = 0ull;
        const uint64_t nowms2 = GetTickCount64();
        if (d_fw > 0 && (nowms2 - s_last_refresh_ms) >= 500ull) {
            s_last_refresh_ms = nowms2;
            const bool ok = refresh_fences();
            std::printf("[xm-acc] stuck on slot fence (fwait=%d) -> refresh_fences %s\n",
                        d_fw, ok ? "ok" : "failed");
            std::fflush(stdout);
        }
        return false;
    }
    out_slot = best; out_seq = best_key; out_frame_id = c_->frames[best].frame_id;
    last_ = best_key;
    return true;
}

bool XmConsumer::acquire_fifo(uint32_t& out_slot, uint64_t& out_seq, uint32_t& out_frame_id) {
        std::lock_guard<std::recursive_mutex> lk(mu_);

    if (c_ == nullptr || slots_ == 0) { return false; }
    if (c_->frames_published == 0ull && last_ != 0ull) { last_ = 0ull; }
    uint32_t best = 0xFFFFFFFFu; uint64_t best_key = 0ull;
    for (uint32_t s = 0; s < slots_; ++s) {
        const xm::XmFrameShared& fr = c_->frames[s];
        if (!frame_epoch_ok(fr)) { continue; }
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
        std::lock_guard<std::recursive_mutex> lk(mu_);

    if (c_ == nullptr || slots_ == 0) { return false; }
    if (c_->frames_published == 0ull && last_ != 0ull) { last_ = 0ull; }
    uint32_t best = 0xFFFFFFFFu; uint64_t best_key = last_;
    max_key_ = 0;
    for (uint32_t s = 0; s < slots_; ++s) {
        const xm::XmFrameShared& fr = c_->frames[s];
        if (!frame_epoch_ok(fr)) { continue; }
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
                if (!frame_epoch_ok(fr)) { continue; }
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
        std::lock_guard<std::recursive_mutex> lk(mu_);

    if (c_ == nullptr || slots_ == 0u) { return false; }
    if (c_->frames_published == 0ull && last_ != 0ull) { last_ = 0ull; }
    const uint32_t n = (slots_ < xm::kMaxSlots) ? slots_ : xm::kMaxSlots;
    uint64_t keys[xm::kMaxSlots]{};
    bool     pres[xm::kMaxSlots]{};
    uint64_t lmax = 0ull;   // 本帧环里现存 key 的最大值（最新发布）
    for (uint32_t s = 0; s < n; ++s) {
        bool ready = (c_->frames[s].published != 0u) && frame_epoch_ok(c_->frames[s]);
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
        std::lock_guard<std::recursive_mutex> lk(mu_);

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
        std::lock_guard<std::recursive_mutex> lk(mu_);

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

ID3D12Fence* XmConsumer::fence(uint32_t slot) const {
        std::lock_guard<std::recursive_mutex> lk(mu_);
 return (slot < fwd_.size()) ? fwd_[slot].Get() : nullptr; }

bool XmConsumer::peek_latest_ready(uint32_t& out_slot) const {
        std::lock_guard<std::recursive_mutex> lk(mu_);

    if (c_ == nullptr || slots_ == 0u) { return false; }
    uint32_t best = 0xFFFFFFFFu;
    uint64_t best_key = 0ull;
    for (uint32_t s = 0; s < slots_; ++s) {
        const xm::XmFrameShared& fr = c_->frames[s];
        if (!frame_epoch_ok(fr)) { continue; }
        if (fr.published == 0ull) { continue; }
        ID3D12Fence* f = (s < fwd_.size()) ? fwd_[s].Get() : nullptr;
        if (f != nullptr && !shared_fence_completed(f, fr.published)) { continue; }
        if (best == 0xFFFFFFFFu || fr.frame_key > best_key) { best_key = fr.frame_key; best = s; }
    }
    if (best == 0xFFFFFFFFu) { return false; }
    out_slot = best;
    return true;
}
uint64_t XmConsumer::fence_value(uint32_t slot) const {
        std::lock_guard<std::recursive_mutex> lk(mu_);
 return (c_ && slot < slots_) ? c_->frames[slot].published : 0ull; }

bool XmConsumer::wait_ready(uint32_t slot) const {
        std::lock_guard<std::recursive_mutex> lk(mu_);

    ID3D12Fence* f = fence(slot);
    const uint64_t val = fence_value(slot);
    if (f == nullptr || val == 0ull) { return true; }
    return shared_fence_wait(f, val, 1000u);
}


// §27.16 方案A：把池纹理共享给生产者（生产者直接往里拷 MV/Depth）。
//   共享句柄必须是 SHARED 堆上的 committed 资源（UNKNOWN 布局，XeFG 认可）。
bool XmConsumer::publish_pools(ID3D12Device* device, ID3D12Resource* const* mv,
                               ID3D12Resource* const* dp, uint32_t count, uint32_t w, uint32_t h) {
        std::lock_guard<std::recursive_mutex> lk(mu_);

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
        std::lock_guard<std::recursive_mutex> lk(mu_);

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
