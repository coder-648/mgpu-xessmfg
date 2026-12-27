// ============================================================================
//  mgpu_xessmfg / transport / xm_consumer_transport_win.cpp
//  消费者侧**传输实现模块**（按 lane 分派）：
//   · copy_to_local   —— codec 解码（legacy / fr）、raw 纹理拷贝、raw buffer 拷贝
//   · decode_patch    —— UI patch 码流 -> 本地 R10 纹理（legacy / fr）
//  槽的打开/校验在 xm_consumer_win.cpp（会话模块），这里只做"槽 -> 本地"。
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
#include "mgpu/transport/xm_transport.h"   // 传输协议：流描述里的 lane
#include "mgpu/transport/shared_fence_wait.h"  // ★ 2026-12-19 P0：跨卡 fence 不用 GetCompletedValue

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

bool XmConsumer::copy_to_local(uint32_t slot, ID3D12GraphicsCommandList* cl, uint32_t parity) {
        std::lock_guard<std::recursive_mutex> lk(mu_);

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
    if (wf != nullptr && fence_value(slot) != 0ull &&
        !shared_fence_completed(wf, fence_value(slot))) {
        static const DWORD s_wait_ms = [] {
            const char* e = std::getenv("MGPU_FR_WAIT_MS");
            const int v = (e != nullptr) ? std::atoi(e) : 20;
            return static_cast<DWORD>((v >= 1 && v <= 50) ? v : 20);
        }();
        const bool ready = shared_fence_wait(wf, fence_value(slot), s_wait_ms);
        if (!ready) {
            static int told_wait = 0;
            if (told_wait < 5) { ++told_wait;
                std::printf("[xm] raw/prep wait timeout: slot=%u want=%llu\n",
                            slot, static_cast<unsigned long long>(fence_value(slot)));
                std::fflush(stdout);
            }
            return false;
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
                            (lane == mgpu::fg::xm::kLaneFrCodecDirect) ||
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
            // ★ 2026-12-25（消费卡 GPU 操作减量）：typed 解码**直写本地纹理** dst
            //   （dst 在 make_local 里已带 ALLOW_UNORDERED_ACCESS；旧 codec 的 !use_fr 分支
            //   本来也是直写 dst）。省掉 scratch 纹理 + 每批 2 次全帧 CopyTextureRegion +
            //   4 次状态迁移。`MGPU_FR_DECODE_DIRECT=0` 回退旧的 scratch+copy 路径做 A/B。
            static const bool s_dec_direct = [] {
                const char* e = std::getenv("MGPU_FR_DECODE_DIRECT");
                return !(e != nullptr && e[0] == '0');
            }();
            // ★ 2026-12-19（动态尺寸）：scratch 必须**按当前码流几何/格式校验**。
            //   以前只在 nullptr 时建一次 → 生产者重排版（DLSS 档位/分辨率切换，MV/DP 变大）
            //   后仍按旧尺寸解码：UAV 写越界 + scratch->dst 拷贝 box 越界 ⇒
            //   DXGI_ERROR_INVALID_CALL（设备移除，复现台 1 秒复现）。
            if (!s_dec_direct) {
                if (scratch != nullptr) {
                    const D3D12_RESOURCE_DESC sd = scratch->GetDesc();
                    if (static_cast<uint32_t>(sd.Width) != w ||
                        static_cast<uint32_t>(sd.Height) != h ||
                        sd.Format != f) {
                        scratch.Reset();
                    }
                }
                if (scratch == nullptr) { make_scratch(f, w, h, scratch); }
                if (scratch == nullptr) { return false; }
            }
            static Microsoft::WRL::ComPtr<ID3D12Resource> priv_mv, priv_dp;
            Microsoft::WRL::ComPtr<ID3D12Resource>& priv = fr_dp ? priv_dp : priv_mv;
            if ((s_dec_direct || scratch != nullptr) && fr_job().init(dev_)) {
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
                    const bool direct = (lane == mgpu::fg::xm::kLaneFrCodecDirect);
                    ID3D12Resource* codec_src = src_buf;
                    if (direct) {
                        // ★ 2026-12-14（fr_direct / lock_frame 式）：直接对共享槽做 raw SRV 读
                        //   （槽由生产者直写并留在 COMMON）。不再拷到消费端私有 buffer。
                        B(src_buf, D3D12_RESOURCE_STATE_COMMON,
                          D3D12_RESOURCE_STATE_NON_PIXEL_SHADER_RESOURCE);
                    } else {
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
                    codec_src = priv.Get();
                    }
                    // ★★ 2026-12-13（**消费端把 GPU 挂死的直接原因**）：fr codec 按设计
                    //   **只放 UAV barrier、不转状态**（fr_codec_win.h），所以解码前必须自己
                    //   把目标转到 UNORDERED_ACCESS。以前没转：scratch 实际是 COMMON，
                    //   却对它做 UAV 写，紧接着那条 `UNORDERED_ACCESS -> COPY_SOURCE`
                    //   又是**假屏障** ⇒ AMD 上直接挂起（本地 10s 内必现 0x887a0001；
                    //   本地把消费端 fr 关掉则 30.0/s、零移除，对照成立）。
                    // ★ 2026-12-25：直写模式解码目标是 dst（本地 MV/DP 纹理，NPR→UAV→NPR）；
                    //   旧模式走 scratch（COMMON→UAV→COPY_SOURCE→cp→COMMON）。
                    ID3D12Resource* dec_dst = s_dec_direct ? dst : scratch.Get();
                    if (dec_dst == nullptr) { return; }
                    B(dec_dst,
                      s_dec_direct ? D3D12_RESOURCE_STATE_NON_PIXEL_SHADER_RESOURCE
                                   : D3D12_RESOURCE_STATE_COMMON,
                      D3D12_RESOURCE_STATE_UNORDERED_ACCESS);
                    // ★ 2026-12-14（packed wire）：与生产端同一开关；消费端按 compact 解码。
                    //   fr_direct 走旧固定 stride（lock_frame 线格式），不能走 packed。
                    // ★ 2026-12-24（MGPU_MVDP_DMA）：direct lane 也可走 packed（生产端 packed
                    //   encode -> 本地 staging -> COPY 引擎 DMA 写共享槽）；直接对共享槽解 packed，
                    //   仍不做整槽 34MB 私有拷贝。
                    const bool pk = mgpu::fg::fr_packed_ready(dev_) &&
                                    (!direct || mgpu::fg::fr_direct_packed_enabled());
                    const bool dec_ok = pk
                        ? mgpu::fg::fr_decode_packed(L, dev_, codec_src, dec_dst, w, h, fr_dp)
                        : mgpu::fg::fr_decode(L, dev_, codec_src, dec_dst, w, h, fr_dp);
                    if (!dec_ok) { return; }
                    if (direct) {
                        B(src_buf, D3D12_RESOURCE_STATE_NON_PIXEL_SHADER_RESOURCE,
                          D3D12_RESOURCE_STATE_COMMON);
                    }
                    {
                        // ★ 2026-12-25：直写模式下 FrCodecGpu::decode 已对 dst 发过 UAV barrier
                        //   ⇒ 不再重复一条（消费卡每批 2 条少 2 条 GPU 命令）
                        if (!s_dec_direct) {
                            D3D12_RESOURCE_BARRIER u{};
                            u.Type = D3D12_RESOURCE_BARRIER_TYPE_UAV;
                            u.UAV.pResource = dec_dst;
                            L->ResourceBarrier(1, &u);
                        }
                    }
                    if (s_dec_direct) {
                        // dst: UAV → NPR（XeFG 输入；presenter Execute 前/后都按 NPR 处理）
                        B(dst, D3D12_RESOURCE_STATE_UNORDERED_ACCESS,
                          D3D12_RESOURCE_STATE_NON_PIXEL_SHADER_RESOURCE);
                        if (!direct) {
                            // 非 direct lane（旧 fr 通道）：priv 与槽状态按既有契约还原
                            B(priv.Get(), D3D12_RESOURCE_STATE_NON_PIXEL_SHADER_RESOURCE,
                              D3D12_RESOURCE_STATE_COMMON);
                            B(src_buf, D3D12_RESOURCE_STATE_COPY_SOURCE,
                              D3D12_RESOURCE_STATE_COPY_DEST);
                        }
                        ok = true;
                        return;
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
                    if (f2 != nullptr && v2 != 0ull && !shared_fence_completed(f2, v2)) {
                        // ★ 2026-12-19 P0：跨卡 fence GetCompletedValue 不可信（fr-dbg 实测
                        //   done=UINT64_MAX），必须用 event 等待。
                        static const DWORD s_wait_ms = [] {
                            const char* e = std::getenv("MGPU_FR_WAIT_MS");
                            const int v = (e != nullptr) ? std::atoi(e) : 20;
                            return static_cast<DWORD>((v >= 1 && v <= 50) ? v : 20);
                        }();
                        ready = shared_fence_wait(f2, v2, s_wait_ms);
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
// ★ 2026-12-16（颜色流协议 stream）：共享 raw buffer 槽 -> 本地纹理（256B 行距 footprint）。
//   与 copy_to_local 的差异：目标是调用方持有的纹理（ColourBridge 的 stream 源），
//   槽 fence 用同一份有界等待（20ms）；等不到就跳过本帧（上层 1X / skip）。
bool XmConsumer::copy_colour_to_tex(uint32_t slot, ID3D12Resource* dst_tex,
                                    ID3D12GraphicsCommandList* cl, bool end_common) {
        std::lock_guard<std::recursive_mutex> lk(mu_);

    if (cl == nullptr || dst_tex == nullptr || c_ == nullptr || slot >= slots_) { return false; }
    ID3D12Resource* src = colour_slot(slot);
    if (src == nullptr) { return false; }
    const uint32_t cw = colour_width();
    const uint32_t ch = colour_height();
    const uint32_t fmt_raw = colour_format();
    if (cw < 16u || ch < 16u || fmt_raw == 0u) { return false; }
    // ★ 2026-12-25（85 §10）：src footprint 与 dst 子资源必须同尺寸；不一致时 1:1 CopyTextureRegion
    //   会把小尺寸画面写进大 canvas 的左上角、留下旧内容的边带（2k 叠 4k）→ 直接拒绝并告警。
    {
        const D3D12_RESOURCE_DESC dd = dst_tex->GetDesc();
        if (static_cast<uint32_t>(dd.Width) != cw || static_cast<uint32_t>(dd.Height) != ch) {
            static uint32_t tw = 0u, th = 0u;
            if (tw != cw || th != ch) {
                tw = cw; th = ch;
                std::printf("[xm] colour copy size mismatch: src=%ux%u dst=%llux%llu -> skip\n",
                            cw, ch, static_cast<unsigned long long>(dd.Width),
                            static_cast<unsigned long long>(dd.Height));
                std::fflush(stdout);
            }
            return false;
        }
    }
    ID3D12Fence* wf = fence(slot);
    if (wf != nullptr && fence_value(slot) != 0ull &&
        !shared_fence_completed(wf, fence_value(slot))) {
        static const DWORD s_wait_ms = [] {
            const char* e = std::getenv("MGPU_FR_WAIT_MS");
            const int v = (e != nullptr) ? std::atoi(e) : 20;
            return static_cast<DWORD>((v >= 1 && v <= 50) ? v : 20);
        }();
        if (!shared_fence_wait(wf, fence_value(slot), s_wait_ms)) { return false; }
    }
    auto bar = [&](ID3D12Resource* r, D3D12_RESOURCE_STATES a, D3D12_RESOURCE_STATES b) {
        if (r == nullptr || a == b) { return; }
        D3D12_RESOURCE_BARRIER t{};
        t.Type = D3D12_RESOURCE_BARRIER_TYPE_TRANSITION;
        t.Transition.pResource = r;
        t.Transition.Subresource = D3D12_RESOURCE_BARRIER_ALL_SUBRESOURCES;
        t.Transition.StateBefore = a; t.Transition.StateAfter = b;
        cl->ResourceBarrier(1, &t);
    };
    bar(src, D3D12_RESOURCE_STATE_COMMON, D3D12_RESOURCE_STATE_COPY_SOURCE);
    bar(dst_tex, D3D12_RESOURCE_STATE_COMMON, D3D12_RESOURCE_STATE_COPY_DEST);
    // ★ 2026-12-19：按源真实格式取 bpp（HDR FP16 = 8B/px）；RowPitch 必须 ≥ w*bpp。
    uint32_t bpp = 4u;
    switch (static_cast<DXGI_FORMAT>(fmt_raw)) {
        case DXGI_FORMAT_R16G16B16A16_FLOAT:
        case DXGI_FORMAT_R16G16B16A16_TYPELESS:
            bpp = 8u; break;
        default: bpp = 4u; break;
    }
    const uint32_t pitch = (cw * bpp + 255u) & ~255u;
    D3D12_TEXTURE_COPY_LOCATION sc{};
    sc.pResource = src; sc.Type = D3D12_TEXTURE_COPY_TYPE_PLACED_FOOTPRINT;
    sc.PlacedFootprint.Offset = 0;
    sc.PlacedFootprint.Footprint.Format = static_cast<DXGI_FORMAT>(fmt_raw);
    sc.PlacedFootprint.Footprint.Width = cw;
    sc.PlacedFootprint.Footprint.Height = ch;
    sc.PlacedFootprint.Footprint.Depth = 1;
    sc.PlacedFootprint.Footprint.RowPitch = pitch;
    D3D12_TEXTURE_COPY_LOCATION dc{};
    dc.pResource = dst_tex; dc.Type = D3D12_TEXTURE_COPY_TYPE_SUBRESOURCE_INDEX;
    dc.SubresourceIndex = 0;
    cl->CopyTextureRegion(&dc, 0, 0, 0, &sc, nullptr);
    bar(dst_tex, D3D12_RESOURCE_STATE_COPY_DEST,
        end_common ? D3D12_RESOURCE_STATE_COMMON
                   : D3D12_RESOURCE_STATE_NON_PIXEL_SHADER_RESOURCE);
    bar(src, D3D12_RESOURCE_STATE_COPY_SOURCE, D3D12_RESOURCE_STATE_COMMON);
    return true;
}

bool XmConsumer::decode_patch(uint32_t slot, ID3D12GraphicsCommandList* cl) {
        std::lock_guard<std::recursive_mutex> lk(mu_);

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


}  // namespace mgpu::fg

#endif  // _WIN32
