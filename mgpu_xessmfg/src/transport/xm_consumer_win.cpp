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

namespace mgpu::fg {

namespace {
// ★ 2026-12-13 性能埋点：INLINE 解码的槽 fence 预等（次数/累计微秒）
std::atomic<uint64_t> g_frw_n{0}, g_frw_us{0};
// ★★ 2026-12-13：**codec 专用作业队列**（单深度）。
//   目的：decode 不再记录进 XeFG 库的 command list —— 与库零共享 GPU 状态。
//   提交后 CPU 等本次作业 fence（decode ~0.5–1 ms，30 批/秒绰绰有余）。
struct FrJobQ {
    Microsoft::WRL::ComPtr<ID3D12CommandQueue> q;
    Microsoft::WRL::ComPtr<ID3D12CommandAllocator> alloc;
    Microsoft::WRL::ComPtr<ID3D12GraphicsCommandList> list;
    Microsoft::WRL::ComPtr<ID3D12Fence> fen;
    HANDLE ev = nullptr;
    uint64_t val = 0;
    bool ready = false;
    bool busy = false;      // 上一次作业可能仍在 GPU 上（超时返回 false 时）

    bool init(ID3D12Device* dev) {
        if (ready) { return true; }
        D3D12_COMMAND_QUEUE_DESC qd{};
        qd.Type = D3D12_COMMAND_LIST_TYPE_DIRECT;
        if (FAILED(dev->CreateCommandQueue(&qd, IID_PPV_ARGS(&q))) ||
            FAILED(dev->CreateCommandAllocator(D3D12_COMMAND_LIST_TYPE_DIRECT, IID_PPV_ARGS(&alloc))) ||
            FAILED(dev->CreateCommandList(0, D3D12_COMMAND_LIST_TYPE_DIRECT, alloc.Get(), nullptr,
                                          IID_PPV_ARGS(&list))) ||
            FAILED(dev->CreateFence(0, D3D12_FENCE_FLAG_NONE, IID_PPV_ARGS(&fen)))) {
            return false;
        }
        ev = CreateEventW(nullptr, FALSE, FALSE, nullptr);
        // ★ 给 list 命名：Aftermath/DRED 的 breadcrumbs 会打印它（SetMarker 不被记录）
        (void)list->SetName(L"[fr] decode list");
        list->Close();
        ready = true;
        return true;
    }

    template <class F>
    bool run(F&& record, ID3D12Fence* wait_fence = nullptr, uint64_t wait_value = 0ull,
             unsigned timeout_ms = 50u) {
        if (!ready || ev == nullptr) { return false; }
        // ★★ 2026-12-13（**真机 TDR 根因 #2**）：
        //   上一次作业可能还在跑（超时返回 false 后 allocator 仍被 GPU 占用）。
        //   以前无条件 `alloc->Reset()`：真机上就表现为
        //   `Reset FAILED -> hr=0x80070057 / dev_removed=0x887A0001`。
        //   现在先等上一次的 fence，等不到就放弃本帧（不碰 allocator）。
        if (busy && fen != nullptr && fen->GetCompletedValue() < val) {
            fen->SetEventOnCompletion(val, ev);
            if (WaitForSingleObject(ev, timeout_ms) != WAIT_OBJECT_0) { return false; }
        }
        busy = false;
        if (FAILED(alloc->Reset()) || FAILED(list->Reset(alloc.Get(), nullptr))) { return false; }
        record(list.Get());
        if (FAILED(list->Close())) { return false; }
        // ★★ 2026-12-13（**真机/本地 TDR 的直接根因，别再把跨进程 fence 排进队列**）：
        //   以前这里 `q->Wait(wait_fence, wait_value)` —— 而 `wait_value` 是
        //   `frames[slot].published`，是生产者**未来才会 signal** 的值；一旦生产者掉到
        //   Standalone 停发（消费者心跳一停就会这样），这个值**永远不会到达** ⇒
        //   整条解码队列被挂死 1~2 秒 ⇒ 驱动以 `DXGI_ERROR_INVALID_CALL(0x887A0001)`
        //   移除设备 ⇒ 游戏和消费端一起崩。
        //   现在改成**有界 CPU 预等**（≤20ms）；等不到就放弃本帧（上层走 1X 直通），
        //   GPU 队列里永远只有"一定能完成"的提交。
        if (wait_fence != nullptr && wait_value != 0ull &&
            wait_fence->GetCompletedValue() < wait_value) {
            (void)wait_fence->SetEventOnCompletion(wait_value, ev);
            if (WaitForSingleObject(ev, 20u) != WAIT_OBJECT_0) { return false; }
        }
        ID3D12CommandList* ls[1] = { list.Get() };
        q->ExecuteCommandLists(1, ls);
        q->Signal(fen.Get(), ++val);
        busy = true;
        if (fen->GetCompletedValue() < val) {
            fen->SetEventOnCompletion(val, ev);
            if (WaitForSingleObject(ev, timeout_ms) != WAIT_OBJECT_0) { return false; }
        }
        return true;
    }
};

inline FrJobQ& fr_job() { static FrJobQ j; return j; }

// ★ 2026-12-13：量出"解码把主循环阻塞了多久"（1 秒汇总）。
//   现在解码走 fr_job 并**CPU 停等**，如果这个数大，主循环的心跳就会停 ——
//   实测真机上消费端接上 1 秒内心跳就 stale 了（hb_cons_age=1032ms）。
struct FrJobStat {
    uint64_t sum_us = 0, max_us = 0, n = 0, fail = 0, win_ms = 0;
    void add(uint64_t us, bool ok) {
        const ULONGLONG now = GetTickCount64();
        sum_us += us; if (us > max_us) { max_us = us; } ++n;
        if (!ok) { ++fail; }
        if (win_ms == 0 || now - win_ms >= 1000ull) {
            std::printf("[fr-job] n=%llu avg=%llu us max=%llu us fail=%llu (CPU block) "
                        "| fence_wait n=%llu avg=%.1f us\n",
                        static_cast<unsigned long long>(n),
                        static_cast<unsigned long long>(sum_us / (n ? n : 1)),
                        static_cast<unsigned long long>(max_us),
                        static_cast<unsigned long long>(fail),
                        static_cast<unsigned long long>(g_frw_n.load(std::memory_order_relaxed)),
                        (g_frw_n.load(std::memory_order_relaxed) > 0)
                            ? static_cast<double>(g_frw_us.load(std::memory_order_relaxed)) /
                              static_cast<double>(g_frw_n.load(std::memory_order_relaxed))
                            : 0.0);
            std::fflush(stdout);
            sum_us = 0; max_us = 0; n = 0; fail = 0; win_ms = now;
            g_frw_n.store(0); g_frw_us.store(0);
        }
    }
};
inline FrJobStat& fr_stat() { static FrJobStat s; return s; }
}  // namespace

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

void XmConsumer::shutdown() {
    mv_.clear(); dp_.clear(); fwd_.clear(); ui_.clear(); dh_.clear();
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
        if (f != nullptr && fr.published != 0ull && f->GetCompletedValue() < fr.published) {
            continue;
        }
        best_key = fr.frame_key; best = s;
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
        pres[s] = (c_->frames[s].published != 0u);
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
uint64_t XmConsumer::fence_value(uint32_t slot) const { return (c_ && slot < slots_) ? c_->frames[slot].published : 0ull; }

bool XmConsumer::wait_ready(uint32_t slot) const {
    ID3D12Fence* f = fence(slot);
    const uint64_t val = fence_value(slot);
    if (f == nullptr || val == 0ull) { return true; }
    HANDLE ev = CreateEventW(nullptr, FALSE, FALSE, nullptr);
    if (ev == nullptr) { return true; }
    f->SetEventOnCompletion(val, ev);
    WaitForSingleObject(ev, 1000);
    CloseHandle(ev);
    return true;
}

bool XmConsumer::copy_to_local(uint32_t slot, ID3D12GraphicsCommandList* cl, uint32_t parity) {
    if (cl == nullptr || c_ == nullptr || slot >= slots_) { return false; }
    (void)open_slots();
    // ★ 2026-12-12 对齐 lock_frame：解码目标 = **本槽自己的 local**（g_mv_local[slot]）。
    (void)parity;   // 1:1 对齐 lock_frame：本地纹理每槽一份，parity 参数已废弃
    const uint32_t par = slot;
    if (slot >= mv_.size() || !mv_[slot]) { return false; }
    {
        const uint32_t lw = c_->streams[xm::kStreamMv].width;
        const uint32_t lh = c_->streams[xm::kStreamMv].height;
        if (lw == 0u || lh == 0u || mvf_ == DXGI_FORMAT_UNKNOWN) { return false; }
        // ★★ 2026-12-14：**按实际几何校验**本地纹理（不是只看非空）。
        //   init 时流布局可能还没发布 ⇒ 本地被按 4K 建出来；raw/decode 只写
        //   左上角 1267x712 ⇒ XeFG 中心读 0（[diag3] cur.mv=0，画面像 keep2x）。
        auto wrong_geom = [&](ID3D12Resource* r) {
            if (r == nullptr) { return true; }
            const D3D12_RESOURCE_DESC d = r->GetDesc();
            return static_cast<uint32_t>(d.Width) != lw ||
                   static_cast<uint32_t>(d.Height) != lh;
        };
        if (wrong_geom(mv_local_[par].Get())) {
            if (!make_local(mvf_, lw, lh, mv_local_[par])) { return false; }
        }
        if (wrong_geom(depth_local_[par].Get())) {
            if (!make_local(DXGI_FORMAT_R32_FLOAT, lw, lh, depth_local_[par])) { return false; }
        }
    }
    // ★★ 2026-12-14（**raw / 旧 codec 读到全 0 的根因**）：这里原来**不等生产者的槽 fence**。
    //   fr 的 inline 路径在解码前有 `fence(slot)` 有界等待，所以 =1 时 MV 非零；
    //   而 raw / 旧 lossless codec 直接开拷 ⇒ 槽还没写完就读（全 0）⇒ XeFG 无运动矢量。
    //   这里补上同一份等待：等不到就返回 false（本批跳过/走 1X），绝不读半填的槽。
    //   ★ 只对 raw/旧 codec 生效：fr inline 路径在 decode_to_local 里已有一份同样的等待，
    //     不要在这里重复阻塞主路径。
    ID3D12Fence* wf = fence(slot);
    if (wf != nullptr && fence_value(slot) != 0ull) {
        if (wf->GetCompletedValue() < fence_value(slot)) {
            static const DWORD s_wait_ms = [] {
                const char* e = std::getenv("MGPU_FR_WAIT_MS");
                const int v = (e != nullptr) ? std::atoi(e) : 20;
                return static_cast<DWORD>((v >= 1 && v <= 50) ? v : 20);
            }();
            HANDLE wev = CreateEventW(nullptr, FALSE, FALSE, nullptr);
            bool ready = false;
            if (wev != nullptr) {
                (void)wf->SetEventOnCompletion(fence_value(slot), wev);
                ready = (WaitForSingleObject(wev, s_wait_ms) == WAIT_OBJECT_0);
                (void)CloseHandle(wev);
            }
            if (!ready) {
                static int told_wait = 0;
                if (told_wait < 5) { ++told_wait;
                    std::printf("[xm] raw/prep wait timeout: slot=%u val=%llu done=%llu\n",
                                slot, static_cast<unsigned long long>(fence_value(slot)),
                                static_cast<unsigned long long>(wf->GetCompletedValue()));
                    std::fflush(stdout);
                }
                return false;
            }
        }
    }
    auto bar = [&](ID3D12Resource* r, D3D12_RESOURCE_STATES a, D3D12_RESOURCE_STATES b) {
        if (r == nullptr || a == b) { return; }
        D3D12_RESOURCE_BARRIER t{}; t.Type = D3D12_RESOURCE_BARRIER_TYPE_TRANSITION;
        t.Transition.pResource = r; t.Transition.Subresource = D3D12_RESOURCE_BARRIER_ALL_SUBRESOURCES;
        t.Transition.StateBefore = a; t.Transition.StateAfter = b;
        cl->ResourceBarrier(1, &t);
    };
    const bool dp_codec = (c_->streams[xm::kStreamDepth].codec != 0u);
    const bool mv_codec = (c_->streams[xm::kStreamMv].codec != 0u);
    // ★★ 2026-12-14（MGPU_MV_RAW）：生产端把 raw 槽留在 **COPY_DEST**（DMA/纹理拷贝目标），
    //   消费者读它时声明 COPY_DEST -> COPY_SOURCE，读完还原 COPY_DEST（不是 COMMON）。
    if (!mv_codec) { bar(mv_[slot].Get(), D3D12_RESOURCE_STATE_COPY_DEST, D3D12_RESOURCE_STATE_COPY_SOURCE); }
    if (!dp_codec) { bar(dp_[slot].Get(), D3D12_RESOURCE_STATE_COPY_DEST, D3D12_RESOURCE_STATE_COPY_SOURCE); }
    auto texcopy = [&](ID3D12Resource* src, ID3D12Resource* dst) {
        if (src == nullptr || dst == nullptr) { return; }
        D3D12_TEXTURE_COPY_LOCATION sc{};
        sc.pResource = src; sc.Type = D3D12_TEXTURE_COPY_TYPE_SUBRESOURCE_INDEX; sc.SubresourceIndex = 0;
        D3D12_TEXTURE_COPY_LOCATION dc{};
        dc.pResource = dst; dc.Type = D3D12_TEXTURE_COPY_TYPE_SUBRESOURCE_INDEX; dc.SubresourceIndex = 0;
        // ★★ 2026-12-14（MGPU_MV_RAW）：拷贝几何 = **槽/码流几何**（33% 时 1267x712），
        //   不是渲染尺寸（按 4K 拷会越界 ⇒ 设备移除）。
        const uint32_t cw = (c_ != nullptr && c_->streams[xm::kStreamMv].width != 0u)
                                ? c_->streams[xm::kStreamMv].width : rend_w_;
        const uint32_t chh = (c_ != nullptr && c_->streams[xm::kStreamMv].height != 0u)
                                ? c_->streams[xm::kStreamMv].height : rend_h_;
        const D3D12_BOX box{ 0, 0, 0, cw, chh, 1 };
        cl->CopyTextureRegion(&dc, 0, 0, 0, &sc, &box);
    };
    // ★★ 2026-12-14（raw via buffer）：lane=4 -> 共享 buffer -> 本地纹理。
    //   producer 把 (可能的) 重采样结果写进共享 buffer（行距 256 对齐）；这里按
    //   同样的 footprint 拷回本地纹理，任何尺寸都安全。
    if (c_->streams[xm::kStreamMv].lane == mgpu::fg::xm::kLaneRawBuffer) {
        static D3D12_RESOURCE_STATES s_lmv[xm::kMaxSlots] = {};
        static D3D12_RESOURCE_STATES s_ldp[xm::kMaxSlots] = {};
        const uint32_t si = (par < xm::kMaxSlots) ? par : 0u;
        const uint32_t bw2 = c_->streams[xm::kStreamMv].width;
        const uint32_t bh2 = c_->streams[xm::kStreamMv].height;
        if (bw2 < 16u || bh2 < 16u) { return false; }
        const uint32_t pitch = (bw2 * 4u + 255u) & ~255u;
        auto buf_to_tex = [&](ID3D12Resource* buf, ID3D12Resource* tex, DXGI_FORMAT f,
                              D3D12_RESOURCE_STATES& texst) {
            if (buf == nullptr || tex == nullptr) { return; }
            bar(buf, D3D12_RESOURCE_STATE_COMMON, D3D12_RESOURCE_STATE_COPY_SOURCE);
            bar(tex, texst, D3D12_RESOURCE_STATE_COPY_DEST);
            D3D12_TEXTURE_COPY_LOCATION sc{};
            sc.pResource = buf; sc.Type = D3D12_TEXTURE_COPY_TYPE_PLACED_FOOTPRINT;
            sc.PlacedFootprint.Offset = 0;
            sc.PlacedFootprint.Footprint.Format = f;
            sc.PlacedFootprint.Footprint.Width = bw2;
            sc.PlacedFootprint.Footprint.Height = bh2;
            sc.PlacedFootprint.Footprint.Depth = 1;
            sc.PlacedFootprint.Footprint.RowPitch = pitch;
            D3D12_TEXTURE_COPY_LOCATION dc{};
            dc.pResource = tex; dc.Type = D3D12_TEXTURE_COPY_TYPE_SUBRESOURCE_INDEX;
            dc.SubresourceIndex = 0;
            cl->CopyTextureRegion(&dc, 0, 0, 0, &sc, nullptr);
            bar(tex, D3D12_RESOURCE_STATE_COPY_DEST,
                D3D12_RESOURCE_STATE_NON_PIXEL_SHADER_RESOURCE);
            texst = D3D12_RESOURCE_STATE_NON_PIXEL_SHADER_RESOURCE;
            bar(buf, D3D12_RESOURCE_STATE_COPY_SOURCE, D3D12_RESOURCE_STATE_COMMON);
        };
        buf_to_tex(mv_[slot].Get(), mv_local_[par].Get(), mvf_, s_lmv[si]);
        buf_to_tex(dp_[slot].Get(), depth_local_[par].Get(), DXGI_FORMAT_R32_FLOAT, s_ldp[si]);
        return true;
    }
    // v4 canonical：码流解码必须走 **typed** 变体（直接写目标格式）。
    //   uint 变体只能写 R32_UINT / R32_TYPELESS；把 R32_TYPELESS 拷进 R16G16_FLOAT
    //   是**非法 CopyTextureRegion**（设备移除），所以 scratch 与目标同格式。
    auto make_scratch = [&](DXGI_FORMAT f, uint32_t w, uint32_t h,
                            Microsoft::WRL::ComPtr<ID3D12Resource>& out) {
        D3D12_RESOURCE_DESC td{};
        td.Dimension = D3D12_RESOURCE_DIMENSION_TEXTURE2D;
        td.Width = w; td.Height = h;
        td.DepthOrArraySize = 1; td.MipLevels = 1;
        td.Format = f; td.SampleDesc.Count = 1;
        td.Layout = D3D12_TEXTURE_LAYOUT_UNKNOWN;
        td.Flags = D3D12_RESOURCE_FLAG_ALLOW_UNORDERED_ACCESS;
        D3D12_HEAP_PROPERTIES hp{}; hp.Type = D3D12_HEAP_TYPE_DEFAULT;
        hp.CreationNodeMask = 1; hp.VisibleNodeMask = 1;
        (void)dev_->CreateCommittedResource(&hp, D3D12_HEAP_FLAG_NONE, &td,
                D3D12_RESOURCE_STATE_COMMON, nullptr, IID_PPV_ARGS(&out));
    };
    auto decode_to_local = [&](ID3D12Resource* src_buf, DXGI_FORMAT f,
                               Microsoft::WRL::ComPtr<ID3D12Resource>& scratch,
                               ID3D12Resource* dst, uint32_t w, uint32_t h) -> bool {
        static mgpu::fg::LosslessCodecGpu codec;
        if (src_buf == nullptr || dst == nullptr) { return false; }
        const bool fr_dp = (f == DXGI_FORMAT_R32_FLOAT || f == DXGI_FORMAT_D32_FLOAT);
        // ★★ 2026-12-14（传输协议）：生产者已在流描述里发布 lane；有值就以它为准，
        //   只有 lane==0（老生产者/未协商）才退回本地 env。
        const uint32_t lane = fr_dp ? c_->streams[xm::kStreamDepth].lane
                                    : c_->streams[xm::kStreamMv].lane;
        const bool use_fr = (lane == mgpu::fg::xm::kLaneFrCodec) ||
                            (lane == mgpu::fg::xm::kLaneUnknown &&
                             mgpu::fg::fr_enabled(fr_dp ? 1 : 0));
        if (!use_fr && (!codec.init(dev_) || !codec.supports_typed(f))) {
            static bool told = false;
            if (!told) {
                told = true;
                std::printf("[xm] codec: no typed decode for fmt %d -> frame skipped\n",
                            static_cast<int>(f));
                std::fflush(stdout);
            }
            return false;   // canonical：解码不了就不产出（上层停在 1X / 跳帧）
        }
        // C-2：typed 解码**直写**目标纹理（dst 带 UAV flag），不再 scratch + 拷贝
        // ★ 状态契约照拄 lock_frame decode_mv_slot：生产者把槽留在 **COPY_DEST**
        //   （它是拷贝目标）。声明成 COMMON 是假屏障，读到的就是零。
        //
        // ★★ 2026-12-13（**消费端 device hung 的根因**，真机对照实验定位）：
        //   fr 的 decode 用 **raw SRV（ByteAddressBuffer）直接读跨适配器共享内存**；
        //   而旧 codec 用 typed SRV 直读一直没问题。对照实验：消费端关掉 fr（旧 decode
        //   去解 fr 码流，画面花屏）⇒ 游戏与消费者全程存活（submit 34 ms），只要开 fr
        //   decode 就 submit 阻塞 ~10 s → TDR。
        //   ⇒ 让 fr 也**不直接读共享内存**：先 COPY 到消费端私有 buffer 再解码
        //     （与生产端"不直接写共享内存"对称）。旧 codec 保持直读。
        // ★★ 2026-12-13（消费端终局）：fr decode 全部搬到**专用队列**上做，
        //   不再记录进 XeFG 库的 command list（与库零共享 GPU 状态）。
        //   顺序：槽(生产者 DMA 留在 COPY_DEST) → SRV → decode 到私有 scratch
        //        → scratch COPY_SOURCE → 拷进库的本地纹理 → 两边状态还原。
        if (use_fr) {
            // ★★ 2026-12-13（**缩小复现**）：MGPU_FR_MAX_DECODE=N —— 只做前 N 次 fr 解码，
            //   之后一律跳过（上层停在 1X）。用来回答"是不是第 1 帧解码就把设备打掉"。
            static long s_ndec = -1;
            static const long s_lim = [] {
                const char* e = std::getenv("MGPU_FR_MAX_DECODE");
                return (e != nullptr && e[0] != '\0') ? std::atol(e) : -1L;
            }();
            if (s_ndec < 0) { s_ndec = 0; }
            if (s_lim >= 0 && s_ndec >= s_lim) {
                static bool told = false;
                if (!told) {
                    told = true;
                    std::printf("[fr] MAX_DECODE=%ld reached -> 之后不再解码（走 1X）\n", s_lim);
                    std::fflush(stdout);
                }
                return false;
            }
            if (scratch == nullptr) { make_scratch(f, w, h, scratch); }
            static Microsoft::WRL::ComPtr<ID3D12Resource> priv_mv, priv_dp;
            Microsoft::WRL::ComPtr<ID3D12Resource>& priv = fr_dp ? priv_dp : priv_mv;
            if (scratch != nullptr && fr_job().init(dev_)) {
                bool ok = false;
                static LARGE_INTEGER s_freq{};
                if (s_freq.QuadPart == 0) { (void)QueryPerformanceFrequency(&s_freq); }
                LARGE_INTEGER t0{}; (void)QueryPerformanceCounter(&t0);
                auto record_body = [&](ID3D12GraphicsCommandList* L) {
                    auto B = [&](ID3D12Resource* r, D3D12_RESOURCE_STATES a, D3D12_RESOURCE_STATES b) {
                        if (r == nullptr || a == b) { return; }
                        D3D12_RESOURCE_BARRIER t{};
                        t.Type = D3D12_RESOURCE_BARRIER_TYPE_TRANSITION;
                        t.Transition.pResource = r;
                        t.Transition.Subresource = D3D12_RESOURCE_BARRIER_ALL_SUBRESOURCES;
                        t.Transition.StateBefore = a; t.Transition.StateAfter = b;
                        L->ResourceBarrier(1, &t);
                    };
                    // ★★ 2026-12-13：**不直接读跨进程共享内存**（注释里一直是这么写的，
                    //   但代码没实现）。先把共享槽 COPY 到消费端**私有 buffer**，再从私有
                    //   buffer 解码。直接对共享资源做 raw SRV 读在 AMD 上会挂起。
                    const uint64_t nb = src_buf->GetDesc().Width;
                    if (priv == nullptr || priv->GetDesc().Width < nb) {
                        priv.Reset();
                        D3D12_HEAP_PROPERTIES ph{};
                        ph.Type = D3D12_HEAP_TYPE_DEFAULT;
                        ph.CreationNodeMask = 1; ph.VisibleNodeMask = 1;
                        D3D12_RESOURCE_DESC pd{};
                        pd.Dimension = D3D12_RESOURCE_DIMENSION_BUFFER;
                        pd.Width = nb; pd.Height = 1; pd.DepthOrArraySize = 1; pd.MipLevels = 1;
                        pd.Format = DXGI_FORMAT_UNKNOWN; pd.SampleDesc.Count = 1;
                        pd.Layout = D3D12_TEXTURE_LAYOUT_ROW_MAJOR;
                        if (FAILED(dev_->CreateCommittedResource(&ph, D3D12_HEAP_FLAG_NONE, &pd,
                                D3D12_RESOURCE_STATE_COMMON, nullptr,
                                IID_PPV_ARGS(&priv)))) { return; }
                    }
                    B(src_buf, D3D12_RESOURCE_STATE_COPY_DEST,
                      D3D12_RESOURCE_STATE_COPY_SOURCE);
                    B(priv.Get(), D3D12_RESOURCE_STATE_COMMON,
                      D3D12_RESOURCE_STATE_COPY_DEST);
                    L->CopyBufferRegion(priv.Get(), 0, src_buf, 0, nb);
                    B(priv.Get(), D3D12_RESOURCE_STATE_COPY_DEST,
                      D3D12_RESOURCE_STATE_NON_PIXEL_SHADER_RESOURCE);
                    // ★★ 2026-12-13（**消费端把 GPU 挂死的直接原因**）：fr codec 按设计
                    //   **只放 UAV barrier、不转状态**（fr_codec_win.h），所以解码前必须自己
                    //   把目标转到 UNORDERED_ACCESS。以前没转：scratch 实际是 COMMON，
                    //   却对它做 UAV 写，紧接着那条 `UNORDERED_ACCESS -> COPY_SOURCE`
                    //   又是**假屏障** ⇒ AMD 上直接挂起（本地 10s 内必现 0x887a0001；
                    //   本地把消费端 fr 关掉则 30.0/s、零移除，对照成立）。
                    B(scratch.Get(), D3D12_RESOURCE_STATE_COMMON,
                      D3D12_RESOURCE_STATE_UNORDERED_ACCESS);
                    if (!mgpu::fg::fr_decode(L, dev_, priv.Get(), scratch.Get(), w, h, fr_dp)) { return; }
                    {
                        D3D12_RESOURCE_BARRIER u{};
                        u.Type = D3D12_RESOURCE_BARRIER_TYPE_UAV;
                        u.UAV.pResource = scratch.Get();
                        L->ResourceBarrier(1, &u);
                    }
                    B(scratch.Get(), D3D12_RESOURCE_STATE_UNORDERED_ACCESS,
                      D3D12_RESOURCE_STATE_COPY_SOURCE);
                    B(dst, D3D12_RESOURCE_STATE_NON_PIXEL_SHADER_RESOURCE,
                      D3D12_RESOURCE_STATE_COPY_DEST);
                    {
                        D3D12_TEXTURE_COPY_LOCATION sc{};
                        sc.pResource = scratch.Get();
                        sc.Type = D3D12_TEXTURE_COPY_TYPE_SUBRESOURCE_INDEX;
                        sc.SubresourceIndex = 0;
                        D3D12_TEXTURE_COPY_LOCATION dc{};
                        dc.pResource = dst;
                        dc.Type = D3D12_TEXTURE_COPY_TYPE_SUBRESOURCE_INDEX;
                        dc.SubresourceIndex = 0;
                        mgpu::fg::fr_detail::dred_marker(L, 0x2003ull);   // DRED: scratch copy
                        // ★★ 2026-12-13（**消费端 TDR 的直接根因**）：
                        //   box 必须用**码流几何**(w,h = 槽尺寸 1267x712)，不能是渲染尺寸
                        //   3840x2160 —— 之前按 4K 拷，源纹理只有 1267x712 ⇒ 越界，
                        //   驱动以 DXGI_ERROR_INVALID_CALL 移除设备（复现台可 1 秒复现）。
                        const D3D12_BOX box{ 0, 0, 0, static_cast<UINT>(w),
                                             static_cast<UINT>(h), 1 };
                        L->CopyTextureRegion(&dc, 0, 0, 0, &sc, &box);
                    }
                    B(dst, D3D12_RESOURCE_STATE_COPY_DEST,
                      D3D12_RESOURCE_STATE_NON_PIXEL_SHADER_RESOURCE);
                    B(scratch.Get(), D3D12_RESOURCE_STATE_COPY_SOURCE,
                      D3D12_RESOURCE_STATE_COMMON);
                    B(priv.Get(), D3D12_RESOURCE_STATE_NON_PIXEL_SHADER_RESOURCE,
                      D3D12_RESOURCE_STATE_COMMON);
                    B(src_buf, D3D12_RESOURCE_STATE_COPY_SOURCE,
                      D3D12_RESOURCE_STATE_COPY_DEST);   // 还原消费者既有契约
                    ok = true;
                };
                // ★★ 2026-12-13（**对齐 lock_frame 的形态**）：`MGPU_FR_INLINE=1` 时把解码
                //   记录进**调用方的 prep 命令列表**（和旧 codec 同一队列、同一次提交），
                //   不再走独立 `FrJobQ` 队列 —— lock_frame 就是这样（库/主队列串行），
                //   而我们之前是"两个队列并发碰同一批资源"，是 hang 的头号嫌疑。
                //   inline 下槽就绪用**有界 CPU 预等（≤20ms）**，等不到就本批 1X。
                // ★★ 2026-12-13：**默认 INLINE**（解码记录进 prep 队列，与 lock_frame 同形）。
                //   实测对照：独立 FrJobQ 6~84 秒内必 hang；INLINE 80+ 秒无 DEVICE REMOVED。
                //   `MGPU_FR_INLINE=0` 可回退到独立队列做 A/B。
                static const bool s_inline = [] {
                    const char* e = std::getenv("MGPU_FR_INLINE");
                    return (e == nullptr) || (e[0] != '0');
                }();
                bool ran = false;
                if (s_inline) {
                    bool ready = true;
                    LARGE_INTEGER w0{}, w1{}, wf{};
                    (void)QueryPerformanceFrequency(&wf);
                    (void)QueryPerformanceCounter(&w0);
                    ID3D12Fence* f2 = fence(slot);
                    const uint64_t v2 = fence_value(slot);
                    if (f2 != nullptr && v2 != 0ull && f2->GetCompletedValue() < v2) {
                        HANDLE ev2 = CreateEventW(nullptr, FALSE, FALSE, nullptr);
                        if (ev2 != nullptr) {
                            // ★ 2026-12-13：预等时长可配。k=3（25ms 批周期）时 20ms 会把 worker
                            //   拖到 prep=9ms，导致 40×3 失稳；降到 5ms 后等不到就 reuse/1X。
                            static const DWORD s_wait_ms = [] {
                                const char* e = std::getenv("MGPU_FR_WAIT_MS");
                                const int v = (e != nullptr) ? std::atoi(e) : 20;
                                return static_cast<DWORD>((v >= 1 && v <= 50) ? v : 20);
                            }();
                            (void)f2->SetEventOnCompletion(v2, ev2);
                            ready = (WaitForSingleObject(ev2, s_wait_ms) == WAIT_OBJECT_0);
                            (void)CloseHandle(ev2);
                        }
                    }
                    (void)QueryPerformanceCounter(&w1);
                    if (wf.QuadPart > 0) {
                        const double us = static_cast<double>(w1.QuadPart - w0.QuadPart) * 1e6 /
                                          static_cast<double>(wf.QuadPart);
                        g_frw_n.fetch_add(1, std::memory_order_relaxed);
                        g_frw_us.fetch_add(static_cast<uint64_t>(us), std::memory_order_relaxed);
                    }
                    if (!ready) { return false; }   // 槽没写完：本批不解码（上层走 1X）
                    record_body(cl);
                    ran = true;
                } else {
                    ran = fr_job().run(record_body, fence(slot), fence_value(slot));
                }
                LARGE_INTEGER t1{}; (void)QueryPerformanceCounter(&t1);
                const uint64_t dt_us = (s_freq.QuadPart > 0)
                    ? static_cast<uint64_t>((t1.QuadPart - t0.QuadPart) * 1000000ll / s_freq.QuadPart)
                    : 0ull;
                ++s_ndec;
                fr_stat().add(static_cast<uint64_t>(dt_us), ran && ok);
                // ★★ 2026-12-13（**异常感知：逐帧埋点**）：把这一帧解码的全部输入条件打出来。
                //   判读：`fwd`/`done`=排进队列时槽 fence 的值与此刻已完成值（done<fwd 说明我们会
                //   在槽还没写好时解码）；`removed`=**提交前**设备是否已经掉了（不是这帧造成的）；
                //   `dt_us`>50ms ⇒ 这次作业没在预算内完成（GPU 卡住/被驱动复位）。
                if (ran && ok) {
                    const HRESULT rr = (dev_ != nullptr) ? dev_->GetDeviceRemovedReason() : S_OK;
                    // 默认只打"异常"（dt 超预算 / 设备已移除）；全量逐帧用 MGPU_FR_DBG=1。
                    static const bool s_dbg = [] {
                        const char* e = std::getenv("MGPU_FR_DBG");
                        return e != nullptr && e[0] == '1';
                    }();
                    if (s_dbg || dt_us > 50000ull || rr != S_OK) {
                        std::printf("[fr-dbg] dec#%ld %s slot=%u %ux%u fwd=%llu done=%llu dt_us=%llu "
                                    "removed=0x%08lX\n",
                                    s_ndec, fr_dp ? "dp" : "mv", slot, w, h,
                                    static_cast<unsigned long long>(fence_value(slot)),
                                    static_cast<unsigned long long>(
                                        (fence(slot) != nullptr) ? fence(slot)->GetCompletedValue() : 0ull),
                                    static_cast<unsigned long long>(dt_us),
                                    static_cast<unsigned long>(rr));
                        std::fflush(stdout);
                    }
                    if (rr != S_OK) { mgpu::fg::fr_detail::dred_report(dev_); }
                }
                if (ran && ok) { return true; }   // ★ 全部在专用队列完成，库的 list 干净
            }
        }
        // ★★ 2026-12-14（**`=d` 时 MV 全 0、画面像 keep2x 的根因**）：
        //   fr 移植时把**旧 lossless codec 的解码调用整段丢了** —— `use_fr == false`
        //   时函数只把 src 状态还原就 return true，`mv_local_`/`depth_local_` 从未被写。
        //   复现台证据：`[diag3] cur.mv nonzero=0/4096`（=d）vs 4096/4096（=1）。
        //   这里补回旧 typed 解码（与 decode_patch 的用法一致：src NON_PIXEL / dst UAV）。
        if (!use_fr) {
            if (dst == nullptr) { return false; }
            bar(src_buf, D3D12_RESOURCE_STATE_COPY_DEST,
                D3D12_RESOURCE_STATE_NON_PIXEL_SHADER_RESOURCE);
            bar(dst, D3D12_RESOURCE_STATE_NON_PIXEL_SHADER_RESOURCE,
                D3D12_RESOURCE_STATE_UNORDERED_ACCESS);
            codec.decode(cl, dev_, src_buf, dst, w, h, f);
            {
                D3D12_RESOURCE_BARRIER u{};
                u.Type = D3D12_RESOURCE_BARRIER_TYPE_UAV;
                u.UAV.pResource = dst;
                cl->ResourceBarrier(1, &u);
            }
            bar(dst, D3D12_RESOURCE_STATE_UNORDERED_ACCESS,
                D3D12_RESOURCE_STATE_NON_PIXEL_SHADER_RESOURCE);
            bar(src_buf, D3D12_RESOURCE_STATE_NON_PIXEL_SHADER_RESOURCE,
                D3D12_RESOURCE_STATE_COPY_DEST);
            return true;
        }
        bar(src_buf, D3D12_RESOURCE_STATE_NON_PIXEL_SHADER_RESOURCE, D3D12_RESOURCE_STATE_COPY_DEST);
        return true;
    };
    // ★ 2026-12-12 诊断：本地解码目标格式/尺寸（一次），用来区分"槽是空的" vs "解错格"
    {
        static int told_ld = 0;
        if (told_ld < 3) { ++told_ld;
            std::printf("[xm] local decode: slot=%u fmt=%d %ux%u codec(mv=%d dp=%d)\n",
                        slot, static_cast<int>(mvf_),
                        c_->streams[xm::kStreamMv].width, c_->streams[xm::kStreamMv].height,
                        mv_codec ? 1 : 0, dp_codec ? 1 : 0);
            std::fflush(stdout);
        }
    }
    bool mv_ok = true;
    // ★★ 2026-12-13：解码用的几何 = **码流/槽几何**（`kStreamMv` 的 width/height），
    //   不是渲染尺寸。fr 码流是按槽尺寸编码的（日志 `[fr] encode depth 1267x712`），
    //   按 4K 解/拷会越界 ⇒ 设备被移除（0x887A0001）。
    const uint32_t dec_w = c_->streams[xm::kStreamMv].width;
    const uint32_t dec_h = c_->streams[xm::kStreamMv].height;
    if (dec_w == 0u || dec_h == 0u) { return false; }
    if (!mv_codec) {
        // ★★ 2026-12-14：raw 拷贝的目标（本地 MV 纹理）必须先转到 COPY_DEST。
        //   之前没有任何状态迁移 ⇒ AMD 上 CopyTextureRegion 被静默丢弃（本地永远 0）。
        static D3D12_RESOURCE_STATES s_mvst[xm::kMaxSlots] = {};
        static D3D12_RESOURCE_STATES s_dpst[xm::kMaxSlots] = {};
        const uint32_t si = (par < xm::kMaxSlots) ? par : 0u;
        {
            static int told_rawc = 0;
            if (told_rawc < 3) { ++told_rawc;
                const D3D12_RESOURCE_DESC sd = mv_[slot]->GetDesc();
                const D3D12_RESOURCE_DESC dd = mv_local_[par]->GetDesc();
                std::printf("[xm] raw mv copy: slot=%u src=%ux%u dst=%ux%u fmt=%d\n",
                            slot, static_cast<unsigned>(sd.Width), static_cast<unsigned>(sd.Height),
                            static_cast<unsigned>(dd.Width), static_cast<unsigned>(dd.Height),
                            static_cast<int>(sd.Format));
                std::fflush(stdout);
            }
        }
        bar(mv_local_[par].Get(), s_mvst[si], D3D12_RESOURCE_STATE_COPY_DEST);
        bar(depth_local_[par].Get(), s_dpst[si], D3D12_RESOURCE_STATE_COPY_DEST);
        texcopy(mv_[slot].Get(), mv_local_[par].Get());
        texcopy(dp_[slot].Get(), depth_local_[par].Get());
        bar(mv_local_[par].Get(), D3D12_RESOURCE_STATE_COPY_DEST,
            D3D12_RESOURCE_STATE_NON_PIXEL_SHADER_RESOURCE);
        bar(depth_local_[par].Get(), D3D12_RESOURCE_STATE_COPY_DEST,
            D3D12_RESOURCE_STATE_NON_PIXEL_SHADER_RESOURCE);
        s_mvst[si] = D3D12_RESOURCE_STATE_NON_PIXEL_SHADER_RESOURCE;
        s_dpst[si] = D3D12_RESOURCE_STATE_NON_PIXEL_SHADER_RESOURCE;
        if (!mv_codec) { bar(mv_[slot].Get(), D3D12_RESOURCE_STATE_COPY_SOURCE, D3D12_RESOURCE_STATE_COPY_DEST); }
        if (!dp_codec) { bar(dp_[slot].Get(), D3D12_RESOURCE_STATE_COPY_SOURCE, D3D12_RESOURCE_STATE_COPY_DEST); }
        return true;
    } else {
        static Microsoft::WRL::ComPtr<ID3D12Resource> scratch_mv;
        mv_ok = decode_to_local(mv_[slot].Get(), mvf_, scratch_mv, mv_local_[par].Get(),
                                dec_w, dec_h);
    }
    bool dp_ok = true;
    if (!dp_codec) {
        texcopy(dp_[slot].Get(), depth_local_[par].Get());
    } else {
        static Microsoft::WRL::ComPtr<ID3D12Resource> scratch_dp;
        dp_ok = decode_to_local(dp_[slot].Get(), DXGI_FORMAT_R32_FLOAT, scratch_dp,
                                depth_local_[par].Get(), dec_w, dec_h);
    }
    if (!mv_codec) { bar(mv_[slot].Get(), D3D12_RESOURCE_STATE_COPY_SOURCE, D3D12_RESOURCE_STATE_COPY_DEST); }
    if (!dp_codec) { bar(dp_[slot].Get(), D3D12_RESOURCE_STATE_COPY_SOURCE, D3D12_RESOURCE_STATE_COPY_DEST); }
    return mv_ok && dp_ok;
}

// ---- v4 canonical：patch 码流 -> 本地 R10 纹理（13 §13.8）----
//   stream UI 的槽是字节缓冲（稀疏码流），必须先解码成纹理才能参与 HUDless 重建。
//   v1/v2 的 main 用这个入口；v3/host 有自己的 decode_codec_slot（语义相同）。
bool XmConsumer::decode_patch(uint32_t slot, ID3D12GraphicsCommandList* cl) {
    if (cl == nullptr || c_ == nullptr || dev_ == nullptr || slot >= slots_) { return false; }
    const xm::XmStreamShared& us = c_->streams[xm::kStreamUi];
    // 只有码流 patch 需要解码；纹理槽（降级路径）直接把资源交给调用方。
    if (us.codec == 0u) { return false; }
    if (ui_.empty()) { return false; }
    const uint32_t uslot = slot % static_cast<uint32_t>(ui_.size());
    if (uslot >= ui_.size() || !ui_[uslot]) { return false; }
    const uint32_t w = us.width, h = us.height;
    if (w < 64u || h < 64u) { return false; }
    if (!patch_local_) {
        D3D12_RESOURCE_DESC rd{};
        rd.Dimension = D3D12_RESOURCE_DIMENSION_TEXTURE2D;
        rd.Width = w; rd.Height = h;
        rd.DepthOrArraySize = 1; rd.MipLevels = 1;
        rd.Format = DXGI_FORMAT_R10G10B10A2_UNORM;
        rd.SampleDesc.Count = 1;
        rd.Layout = D3D12_TEXTURE_LAYOUT_UNKNOWN;
        rd.Flags = D3D12_RESOURCE_FLAG_ALLOW_UNORDERED_ACCESS;
        D3D12_HEAP_PROPERTIES hp{}; hp.Type = D3D12_HEAP_TYPE_DEFAULT;
        hp.CreationNodeMask = 1; hp.VisibleNodeMask = 1;
        if (FAILED(dev_->CreateCommittedResource(&hp, D3D12_HEAP_FLAG_NONE, &rd,
                                                 D3D12_RESOURCE_STATE_COMMON, nullptr,
                                                 IID_PPV_ARGS(&patch_local_)))) {
            static bool told = false;
            if (!told) { told = true; std::printf("[xm] patch local alloc FAILED\n"); std::fflush(stdout); }
            return false;
        }
    }
    static mgpu::fg::LosslessCodecGpu codec;
    if (!codec.init(dev_)) { return false; }
    if (!codec.supports_typed(DXGI_FORMAT_R10G10B10A2_UNORM)) {
        static bool told = false;
        if (!told) { told = true; std::printf("[xm] codec: no typed R10 decode (patch off)\n"); std::fflush(stdout); }
        return false;
    }
    auto bar = [&](ID3D12Resource* r, D3D12_RESOURCE_STATES a, D3D12_RESOURCE_STATES b) {
        if (r == nullptr || a == b) { return; }
        D3D12_RESOURCE_BARRIER t{};
        t.Type = D3D12_RESOURCE_BARRIER_TYPE_TRANSITION;
        t.Transition.pResource = r;
        t.Transition.Subresource = D3D12_RESOURCE_BARRIER_ALL_SUBRESOURCES;
        t.Transition.StateBefore = a;
        t.Transition.StateAfter  = b;
        cl->ResourceBarrier(1, &t);
    };
    // ★★ 2026-12-14（传输计划）：UI 流按发布出来的 lane 选解码器。
    //   lane=kLaneFrCodec -> fr_decode（槽 buffer 先拷到私有 buffer，再解到 R10 patch）。
    if (us.lane == mgpu::fg::xm::kLaneFrCodec) {
        static Microsoft::WRL::ComPtr<ID3D12Resource> priv;
        const uint64_t nb = ui_[uslot]->GetDesc().Width;
        if (!priv || priv->GetDesc().Width < nb) {
            priv.Reset();
            D3D12_HEAP_PROPERTIES hp{}; hp.Type = D3D12_HEAP_TYPE_DEFAULT;
            D3D12_RESOURCE_DESC pd{};
            pd.Dimension = D3D12_RESOURCE_DIMENSION_BUFFER; pd.Width = nb;
            pd.Height = 1; pd.DepthOrArraySize = 1; pd.MipLevels = 1;
            pd.Format = DXGI_FORMAT_UNKNOWN; pd.SampleDesc.Count = 1;
            pd.Layout = D3D12_TEXTURE_LAYOUT_ROW_MAJOR;
            if (FAILED(dev_->CreateCommittedResource(&hp, D3D12_HEAP_FLAG_NONE, &pd,
                    D3D12_RESOURCE_STATE_COMMON, nullptr, IID_PPV_ARGS(&priv)))) {
                return false;
            }
        }
        bar(ui_[uslot].Get(), D3D12_RESOURCE_STATE_COPY_DEST,
            D3D12_RESOURCE_STATE_COPY_SOURCE);
        bar(priv.Get(), D3D12_RESOURCE_STATE_COMMON, D3D12_RESOURCE_STATE_COPY_DEST);
        cl->CopyBufferRegion(priv.Get(), 0, ui_[uslot].Get(), 0, nb);
        bar(priv.Get(), D3D12_RESOURCE_STATE_COPY_DEST,
            D3D12_RESOURCE_STATE_NON_PIXEL_SHADER_RESOURCE);
        bar(patch_local_.Get(), D3D12_RESOURCE_STATE_COMMON,
            D3D12_RESOURCE_STATE_UNORDERED_ACCESS);
        if (!mgpu::fg::fr_decode(cl, dev_, priv.Get(), patch_local_.Get(), w, h, false)) {
            return false;
        }
        {
            D3D12_RESOURCE_BARRIER u{};
            u.Type = D3D12_RESOURCE_BARRIER_TYPE_UAV;
            u.UAV.pResource = patch_local_.Get();
            cl->ResourceBarrier(1, &u);
        }
        bar(patch_local_.Get(), D3D12_RESOURCE_STATE_UNORDERED_ACCESS,
            D3D12_RESOURCE_STATE_COMMON);
        bar(priv.Get(), D3D12_RESOURCE_STATE_NON_PIXEL_SHADER_RESOURCE,
            D3D12_RESOURCE_STATE_COMMON);
        bar(ui_[uslot].Get(), D3D12_RESOURCE_STATE_COPY_SOURCE,
            D3D12_RESOURCE_STATE_COPY_DEST);
        return true;
    }
    bar(ui_[uslot].Get(), D3D12_RESOURCE_STATE_COMMON, D3D12_RESOURCE_STATE_NON_PIXEL_SHADER_RESOURCE);
    bar(patch_local_.Get(), D3D12_RESOURCE_STATE_COMMON, D3D12_RESOURCE_STATE_UNORDERED_ACCESS);
    codec.decode(cl, dev_, ui_[uslot].Get(), patch_local_.Get(), w, h,
                 DXGI_FORMAT_R10G10B10A2_UNORM);
    {
        D3D12_RESOURCE_BARRIER u{};
        u.Type = D3D12_RESOURCE_BARRIER_TYPE_UAV;
        u.UAV.pResource = patch_local_.Get();
        cl->ResourceBarrier(1, &u);
    }
    bar(patch_local_.Get(), D3D12_RESOURCE_STATE_UNORDERED_ACCESS, D3D12_RESOURCE_STATE_COMMON);
    bar(ui_[uslot].Get(), D3D12_RESOURCE_STATE_NON_PIXEL_SHADER_RESOURCE, D3D12_RESOURCE_STATE_COMMON);
    return true;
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
