// ============================================================================
//  mgpu_xessmfg / transport / xm_present_streams_win.cpp
//  流提交模块实现（接口见 xm_present_streams.h）。
// ============================================================================
#ifdef _WIN32
#define NOMINMAX
#include <windows.h>
#include <atomic>
#include <d3d12.h>
#include <d3dcompiler.h>
#include <dxgi.h>
#include <wrl/client.h>
#include <algorithm>
#include <cstdio>
#include <share.h>   // _fsopen/_SH_DENYNO：CSV 采集时也能被别人读
#include <cstring>
#include <cstdlib>
#include <cmath>
#include <condition_variable>
#include <deque>
#include <mutex>
#include <thread>
#include "mgpu_contract/mgpu_fg_api.h"
#include "mgpu_contract/mgpu_producer_api.h"
#include "mgpu/transport/xm_protocol.h"
#include "mgpu/transport/xm_session.h"
#include "mgpu/transport/xm_layout.h"
#include "mgpu/transport/xm_marker.h"
#include "mgpu/runtime/producer_runtime.h"   // ProducerPacer（读 DfSync.pace）
#include "mgpu/runtime/pace_view.h"
#include "mgpu/runtime/frame_times.h"
#include "mgpu/runtime/work_sampler.h"
#include "mgpu/runtime/gpu_timer.h"        // 55 §4：编码分段 GPU 时间戳
#include "mgpu/runtime/perf_stage.h"       // 55 §4：perf_stage.csv
#include "mgpu/runtime/cap.h"                // publish_cap
#include "mgpu/proto/camera_fill.h"
#include "mgpu/metrics/acc_stats.h"          // acc_p50 / acc_p90
#include "mgpu/metrics/telemetry.h"          // P5：生产者 JSONL（acc/head/tick）
#include "mgpu/core/env_flag.h"              // MGPU_CODEC / MGPU_PACE / MGPU_MARKER 按值解析
#include "mgpu/runtime/credit_gate.h"        // 26_CONSUMER_V2 §26.5：producer credit
#include "mgpu/proto/marker.h"
#include "mgpu/fg/codec_win.h"
#include "mgpu/fg/fr_codec_bridge_win.h"   // fr_codec（MGPU_FR_CODEC）
#include "mgpu/fg/mv_upscale_win.h"   // §27.17 降尺寸传输用的联合重采样（任意 in/out 尺寸）
#include "mgpu/fg/shader_cso.h"   // 构建期 CSO（颜色/UI/marker）
#include "xm_tx_internal.h"
#include "xm_dataset_dump.h"       // 传输协议（消费者协商 -> lane/pct/slots）
#include "xm_tx_diag.h"           // 基础设施：日志 + 源纹理诊断
#include "xm_tx_stage.h"          // staging 池（fr/raw 暂存 + 待提交拷贝）
#include "xm_producer_state.h"      // 共享状态模块（设备/槽/队列/会话/指标）
#include "xm_present_streams.h"
#include "xm_tx_encode.h"
#include "xm_tx_layout.h"
#include "xm_tx_stage.h"
#include "xm_tx_diag.h"
#include "xm_prod_util.h"
#include "xm_present_publish.h"

using namespace mgpu::fg;
using xm_tx::dbg;
using xm_tx::diag_src_block;
namespace stage = xm_tx::stage;
using namespace xm_p;
using namespace xm_util;
using namespace xm_enc;
using namespace xm_layout;
using namespace xm_pub;
using Microsoft::WRL::ComPtr;

namespace xm_streams {

// ============================================================================
// ★ 2026-12-24（MV/DP 异步 DMA）：split 路径的 pending copies 交给一个 DMA worker 线程，
//   等编码队列完成 → 读 packed header total → 在专用 COPY 队列拷实际长度 → signal done fence。
//   Present 线程只登记 job + 在 g_copyq 上 GPU-side Wait(done, seq)，不阻塞 CPU、不占 3D/SM。
// ============================================================================
struct AsyncCopyDesc {
    int stream = 0;
    ID3D12Resource* dst = nullptr;
    ID3D12Resource* src = nullptr;
    uint64_t bytes = 0ull;
    uint32_t packed = 0u;
    uint64_t hdr_bytes = 0ull;
    ID3D12Resource* hdr_rb = nullptr;
    uint64_t max_bytes = 0ull;   // ★ 2026-12-25：packed 实际字节上限（目标槽宽）；超了判失败
};
struct AsyncJob {
    uint64_t seq = 0ull;
    uint32_t slot = 0u, cs = 0u, n = 0u;
    bool need_mv = false, need_dp = false, need_col = false;
    uint64_t mv_done_val = 0ull, dp_done_val = 0ull, col_done_val = 0ull;
    // ★ V29（按流单独 fence）：拷贝完成后在**槽 fence** 上 signal data_val（先 GPU-side
    //   Wait 槽 fence 到 pub_val 保证单调：g_copyq 的 Signal(pub_val) 可能在拷贝之后才入队）。
    ID3D12Fence* slot_fence = nullptr;
    uint64_t slot_pub_val = 0ull, slot_data_val = 0ull;
    AsyncCopyDesc pc[8];
};

// ★ V29：槽 fence 只在编码完成时 signal（published），DMA 完成后再 signal data_fence；
//   consumer acquire 看 published、读数据前在 GPU 上等 data_fence。MGPU_STREAM_FENCE=0 回旧行为。
static bool fence_split_on() {
    static const bool v = [] {
        const char* e = std::getenv("MGPU_STREAM_FENCE");
        return !(e != nullptr && e[0] == '0');
    }();
    return v;
}
struct DmaWorker {
    std::mutex mu;
    std::condition_variable cv;
    std::condition_variable done_cv;
    std::deque<AsyncJob> q;
    std::thread th;
    bool started = false, stop = false;
    int in_flight = 0;
    ComPtr<ID3D12CommandQueue> q_copy;
    ComPtr<ID3D12Fence> done;
    ComPtr<ID3D12CommandAllocator> alloc[kCopyRing];
    ComPtr<ID3D12GraphicsCommandList> list[kCopyRing];
    uint64_t cs_fv[kCopyRing]{};
    std::atomic<uint64_t> seq{0ull};
};

static DmaWorker* dma_worker() {
    static DmaWorker* w = new DmaWorker();   // 故意不析构：进程退出时线程随进程结束
    return w;
}

static void dma_worker_loop(DmaWorker* w);

static bool dma_worker_ensure() {
    DmaWorker* w = dma_worker();
    if (w->started) { return true; }
    if (g_dev == nullptr) { return false; }
    D3D12_COMMAND_QUEUE_DESC qd{};
    qd.Type = D3D12_COMMAND_LIST_TYPE_COPY;
    qd.Priority = tx_q_priority();   // ★ 2026-12-24：跟 DIRECT 队列同一开关（MGPU_TX_Q_PRIO=0 -> NORMAL）
    if (FAILED(g_dev->CreateCommandQueue(&qd, IID_PPV_ARGS(&w->q_copy))) || w->q_copy == nullptr) {
        dbg("async dma: create COPY queue FAILED");
        return false;
    }
    bool ok = SUCCEEDED(g_dev->CreateFence(0, D3D12_FENCE_FLAG_NONE, IID_PPV_ARGS(&w->done)));
    for (uint32_t i = 0; i < kCopyRing && ok; ++i) {
        ok = SUCCEEDED(g_dev->CreateCommandAllocator(D3D12_COMMAND_LIST_TYPE_COPY,
                                                     IID_PPV_ARGS(&w->alloc[i]))) &&
             SUCCEEDED(g_dev->CreateCommandList(0, D3D12_COMMAND_LIST_TYPE_COPY,
                                                w->alloc[i].Get(), nullptr,
                                                IID_PPV_ARGS(&w->list[i])));
        if (ok) { (void)w->list[i]->Close(); }
    }
    if (!ok) {
        dbg("async dma: worker queue/fence/list init FAILED");
        return false;
    }
    w->started = true;
    w->th = std::thread([w]() { dma_worker_loop(w); });
    dbg("async dma: COPY worker ready (split MV/DP/colour -> worker thread)");
    return true;
}

static bool dma_worker_push(DmaWorker* w, AsyncJob& job) {
    if (w == nullptr || !w->started) { return false; }
    job.seq = ++w->seq;
    {
        std::lock_guard<std::mutex> lk(w->mu);
        ++w->in_flight;
        w->q.push_back(job);
    }
    w->cv.notify_one();
    return true;
}

static void dma_worker_loop(DmaWorker* w) {
    HANDLE ev = CreateEventW(nullptr, FALSE, FALSE, nullptr);
    auto waitf = [&](ID3D12Fence* f, uint64_t v) -> bool {
        if (f == nullptr || v == 0ull) { return true; }
        if (f->GetCompletedValue() >= v) { return true; }
        if (ev == nullptr) { return false; }
        if (FAILED(f->SetEventOnCompletion(v, ev))) { return false; }
        return WaitForSingleObject(ev, 250u) == WAIT_OBJECT_0;
    };
    for (;;) {
        AsyncJob job;
        {
            std::unique_lock<std::mutex> lk(w->mu);
            w->cv.wait(lk, [&] { return w->stop || !w->q.empty(); });
            if (w->stop && w->q.empty()) { break; }
            job = w->q.front();
            w->q.pop_front();
        }
        bool ok = true;
        if (job.need_mv)  { ok = waitf(g_copy_done.Get(), job.mv_done_val) && ok; }
        if (job.need_dp)  { ok = waitf(g_dp_done.Get(), job.dp_done_val) && ok; }
        if (job.need_col) { ok = waitf(g_col_done.Get(), job.col_done_val) && ok; }
        uint64_t bytes[8]{};
        if (ok) {
            for (uint32_t i = 0; i < job.n && i < 8u; ++i) {
                const AsyncCopyDesc& pc = job.pc[i];
                if (pc.dst == nullptr || pc.src == nullptr) { ok = false; break; }
                if (pc.packed != 0u) {
                    void* mp = nullptr;
                    const D3D12_RANGE rr{ 0, 16 };
                    if (pc.hdr_rb == nullptr ||
                        FAILED(pc.hdr_rb->Map(0, &rr, &mp)) || mp == nullptr) { ok = false; break; }
                    const uint32_t total = *reinterpret_cast<const uint32_t*>(mp);
                    // ★ 2026-12-25：readback heap 的 Unmap pWrittenRange 必须为空区间
                    //   （原来给 {0,16} → debug layer 报 id=929「pWrittenRange does not point to an empty range」）
                    const D3D12_RANGE wnr{ 0, 0 };
                    pc.hdr_rb->Unmap(0, &wnr);
                    if (total == 0u || total > (16u << 20)) { ok = false; break; }
                    uint64_t b = pc.hdr_bytes + static_cast<uint64_t>(total) * 4ull;
                    // ★ 2026-12-25：超目标槽宽就整帧放弃（绝不越界 DMA 进共享槽）
                    if (pc.max_bytes != 0ull && b > pc.max_bytes) {
                        static int s_told_cap = 0;
                        if (s_told_cap < 5) {
                            ++s_told_cap;
                            dbg("packed dma: bytes exceed slot width -> frame dropped");
                        }
                        ok = false; break;
                    }
                    bytes[i] = (b + 511ull) & ~511ull;
                } else {
                    bytes[i] = pc.bytes;
                }
                if (bytes[i] == 0ull) { ok = false; break; }
            }
        }
        if (ok && job.cs < kCopyRing && w->q_copy != nullptr && w->done != nullptr) {
            ID3D12CommandAllocator* al = w->alloc[job.cs].Get();
            ID3D12GraphicsCommandList* li = w->list[job.cs].Get();
            if (w->cs_fv[job.cs] != 0ull && w->done->GetCompletedValue() < w->cs_fv[job.cs]) {
                if (!waitf(w->done.Get(), w->cs_fv[job.cs])) { ok = false; }
            }
            if (ok && (al == nullptr || li == nullptr ||
                FAILED(al->Reset()) || FAILED(li->Reset(al, nullptr)))) {
                ok = false;
            }
            if (ok) {
                for (uint32_t i = 0; i < job.n && i < 8u; ++i) {
                    li->CopyBufferRegion(job.pc[i].dst, 0, job.pc[i].src, 0, bytes[i]);
                }
                if (FAILED(li->Close())) { ok = false; }
            }
            if (ok) {
                ID3D12CommandList* ls[1] = { li };
                w->q_copy->ExecuteCommandLists(1, ls);
                (void)w->q_copy->Signal(w->done.Get(), job.seq);
                w->cs_fv[job.cs] = job.seq;
            }
        } else {
            ok = false;
        }
        if (!ok) {
            ++g_m.fail_dma;
            static int s_told = 0;
            if (s_told < 5) { ++s_told; dbg("async dma: job failed/timeout -> signal done anyway"); }
            if (w->q_copy != nullptr && w->done != nullptr) {
                (void)w->q_copy->Signal(w->done.Get(), job.seq);
            }
        }
        // ★ V29：在槽 fence 上 signal data_val（失败也 signal，保证 consumer 的 GPU 等待不悬空）。
        //   先 Wait 槽 fence 到 pub_val：g_copyq 的 Signal(pub_val) 是 publish_frame 里才入队的，
        //   可能晚于这里拷贝完成 → 设备侧等它落地后再抬到 data_val（严格单调）。
        if (job.slot_fence != nullptr && job.slot_data_val != 0ull && w->q_copy != nullptr) {
            if (job.slot_pub_val != 0ull) {
                (void)w->q_copy->Wait(job.slot_fence, job.slot_pub_val);
            }
            (void)w->q_copy->Signal(job.slot_fence, job.slot_data_val);
        }
        {
            std::lock_guard<std::mutex> lk(w->mu);
            if (w->in_flight > 0) { --w->in_flight; }
            if (w->in_flight == 0) { w->done_cv.notify_all(); }
        }
    }
    if (ev != nullptr) { CloseHandle(ev); }
}

void async_dma_drain() {
    DmaWorker* w = dma_worker();
    if (!w->started) { return; }
    {
        std::unique_lock<std::mutex> lk(w->mu);
        w->done_cv.wait(lk, [&] { return w->q.empty() && w->in_flight == 0; });
    }
    const uint64_t last = w->seq.load();
    if (last != 0ull && w->done != nullptr && w->done->GetCompletedValue() < last) {
        HANDLE ev = CreateEventW(nullptr, FALSE, FALSE, nullptr);
        if (ev != nullptr) {
            (void)w->done->SetEventOnCompletion(last, ev);
            (void)WaitForSingleObject(ev, 1000u);
            CloseHandle(ev);
        }
    }
}

void async_dma_shutdown() {
    DmaWorker* w = dma_worker();
    if (!w->started) { return; }
    async_dma_drain();
    {
        std::lock_guard<std::mutex> lk(w->mu);
        w->stop = true;
    }
    w->cv.notify_all();
    if (w->th.joinable()) { w->th.join(); }
    w->started = false;
    w->stop = false;
    w->q_copy.Reset();
    w->done.Reset();
    for (uint32_t i = 0; i < kCopyRing; ++i) {
        w->alloc[i].Reset();
        w->list[i].Reset();
        w->cs_fv[i] = 0ull;
    }
}

// ★ 2026-12-22（stream 并行拆分 Phase 1）：MV / DP / colour 各走独立队列。
static bool split_fr_applicable(uint32_t slot) {
    static const bool s_env = [] {
        const char* e = std::getenv("MGPU_SPLIT_STREAMS");
        return !(e != nullptr && e[0] == '0');
    }();
    if (!s_env || g_dp_q == nullptr || g_col_q == nullptr || g_dp_done == nullptr ||
        g_col_done == nullptr || g_c == nullptr || g_pending.mv == nullptr ||
        g_pending.dp == nullptr) { return false; }
    if (!mgpu::fg::xm::tx::colour_unified_enabled() ||
        !mgpu::fg::xm::tx::colour_stream_is_fr()) { return false; }
    if (!mgpu::fg::xm::tx::proto_is_codec(xm::kStreamMv) ||
        !mgpu::fg::xm::tx::proto_is_codec(xm::kStreamDepth)) { return false; }
    if (!mgpu::fg::xm::tx::impl_is_fr_direct(xm::kStreamMv) ||
        !mgpu::fg::xm::tx::impl_is_fr_direct(xm::kStreamDepth)) { return false; }
    if (g_c->streams[xm::kStreamUi].slots != 0u) { return false; }   // UI 开启则回退统一单列表
    return g_slot[slot].w == g_pending.w && g_slot[slot].h == g_pending.h; // 无 resample
}

static bool split_fr_submit(ID3D12GraphicsCommandList* list_mv, uint32_t slot, uint32_t cs,
                            SubmitCtx& ctx) {
    static bool s_told = false;
    if (!s_told) { s_told = true; dbg("present: split streams ON (MV=g_copyq, DP=g_dp_q, colour=g_col_q)"); }
    auto wait_ring = [&](ID3D12Fence* f, uint64_t* vals, HANDLE* evp) -> bool {
        if (f == nullptr || vals[cs] == 0ull || f->GetCompletedValue() >= vals[cs]) { return true; }
        if (*evp == nullptr) { *evp = CreateEventW(nullptr, FALSE, FALSE, nullptr); }
        if (*evp == nullptr) { return false; }
        (void)f->SetEventOnCompletion(vals[cs], *evp);
        const uint64_t w0 = qpc_us_now();
        const DWORD wr = WaitForSingleObject(*evp, 50u);
        const uint64_t dt = qpc_us_now() - w0;
        g_m.ring_wait_us_sum += dt;
        if (dt > g_m.ring_wait_us_max) { g_m.ring_wait_us_max = dt; }
        return wr == WAIT_OBJECT_0;
    };
    // ★ 2026-12-24（单队列 split，CPU 降开销）：MV/DP/colour 的本地编码全部录进 g_copyq 的
    //   同一个 command list（三个小 dispatch 串行 GPU 仅 ~0.55ms），省掉 DP/colour 两个队列的
    //   Reset/Wait/Signal/Execute CPU 开销（真机 Present hook CPU 0.5–0.9ms → 关键帧时间）；
    //   跨卡写仍统一由 async DMA worker（COPY 引擎）完成。
    // ★ V30（`MGPU_SPLIT_3Q`，默认开）：恢复 MV/DP/colour **三队列并行**编码
    //   （MV=g_copyq、DP=g_dp_q、colour=g_col_q，各自 per-ring-slot allocator/list/fence）
    //   → enc wall = max(mv, dp, col) 而不是 sum（auto_cdma 单 list 串行 2.6ms → ~1.5ms）。
    //   g_copyq 在 publish 前 GPU-side Wait 另两条队列的完成（槽 fence 只在三流都完成后 signal），
    //   DMA worker / g_dma_q 分别等各自流的 done fence。`MGPU_SPLIT_3Q=0` 回单队列串行。
    //   ★ 复现台实测（V30）：三条流的 dispatch 都在同一 3D/SM 管线里执行，GPU 侧仍然串行，
    //     `[split] enc wall` 单 list 0.93ms（=sum）vs 3Q 1.11ms（=sum + 跨队列调度开销）→
    //     默认**关**（`MGPU_SPLIT_3Q=1` 才启用，留作 A/B）。
    static const bool s_3q = [] {
        const char* e = std::getenv("MGPU_SPLIT_3Q");
        return (e != nullptr && e[0] == '1');
    }();
    const bool use3q = s_3q && g_dp_q != nullptr && g_col_q != nullptr &&
                       g_dp_alloc[cs] != nullptr && g_dp_list[cs] != nullptr &&
                       g_col_alloc[cs] != nullptr && g_col_list[cs] != nullptr &&
                       g_dp_done != nullptr && g_col_done != nullptr;
    static uint64_t s_dp_slot_val[kCopyRing] = {};
    static uint64_t s_col_slot_val[kCopyRing] = {};
    static HANDLE s_dp_ev = nullptr;
    static HANDLE s_col_ev = nullptr;
    uint64_t dp_dv = 0ull;
    uint64_t col_dv = 0ull;
    if (use3q) {
        auto ring_ready = [](ID3D12Fence* f, uint64_t v, HANDLE* evp) -> bool {
            if (f == nullptr || v == 0ull || f->GetCompletedValue() >= v) { return true; }
            if (*evp == nullptr) { *evp = CreateEventW(nullptr, FALSE, FALSE, nullptr); }
            if (*evp == nullptr) { return false; }
            (void)f->SetEventOnCompletion(v, *evp);
            return WaitForSingleObject(*evp, 50u) == WAIT_OBJECT_0;
        };
        if (!ring_ready(g_dp_done.Get(), s_dp_slot_val[cs], &s_dp_ev) ||
            !ring_ready(g_col_done.Get(), s_col_slot_val[cs], &s_col_ev)) {
            ++g_m.skip_ring_busy;
            static int told3q = 0;
            if (told3q < 5) { ++told3q; dbg("split 3q: dp/col ring slot busy (50ms) - frame skipped"); }
            stage::clear_pending();
            g_pending.valid = false;
            return false;
        }
        // 三条队列都必须等游戏这一帧 GPU 完成（g_frame_fence）才读 g_pending 的纹理
        if (g_frame_fence != nullptr && g_frame_val != 0ull) {
            (void)g_dp_q->Wait(g_frame_fence.Get(), g_frame_val);
            (void)g_col_q->Wait(g_frame_fence.Get(), g_frame_val);
        }
        if (FAILED(g_dp_alloc[cs]->Reset()) ||
            FAILED(g_dp_list[cs]->Reset(g_dp_alloc[cs].Get(), nullptr)) ||
            FAILED(g_col_alloc[cs]->Reset()) ||
            FAILED(g_col_list[cs]->Reset(g_col_alloc[cs].Get(), nullptr))) {
            ++g_m.fail_enc;
            static int told3qr = 0;
            if (told3qr < 5) { ++told3qr; dbg("split 3q: dp/col list Reset FAILED - frame skipped"); }
            stage::clear_pending();
            g_pending.valid = false;
            return false;
        }
    }
    ID3D12GraphicsCommandList* list_dp = use3q ? g_dp_list[cs].Get() : list_mv;
    ID3D12GraphicsCommandList* list_col = use3q ? g_col_list[cs].Get() : list_mv;
    // ★ 2026-12-23 分队列 GPU 时间埋点：MV(g_copyq) / DP(g_dp_q) / colour(g_col_q)
    static mgpu::host::GpuTimer s_gt_mv, s_gt_dp, s_gt_col;
    static bool s_gt_init = false;
    if (!s_gt_init && g_dev != nullptr && g_copyq != nullptr &&
        g_dp_q != nullptr && g_col_q != nullptr) {
        s_gt_init = true;
        (void)s_gt_mv.init(g_dev, g_copyq.Get());
        (void)s_gt_dp.init(g_dev, g_dp_q.Get());
        (void)s_gt_col.init(g_dev, g_col_q.Get());
        char tb[128];
        std::snprintf(tb, sizeof(tb), "producer: split enc gpu timers mv=%d dp=%d col=%d",
                      s_gt_mv.ready ? 1 : 0, s_gt_dp.ready ? 1 : 0, s_gt_col.ready ? 1 : 0);
        dbg(tb);
    }
    auto bar_on = [](ID3D12GraphicsCommandList* cl, ID3D12Resource* r,
                     D3D12_RESOURCE_STATES a, D3D12_RESOURCE_STATES b) {
        if (cl == nullptr || r == nullptr || a == b) { return; }
        D3D12_RESOURCE_BARRIER t{};
        t.Type = D3D12_RESOURCE_BARRIER_TYPE_TRANSITION;
        t.Transition.pResource = r;
        t.Transition.Subresource = D3D12_RESOURCE_BARRIER_ALL_SUBRESOURCES;
        t.Transition.StateBefore = a; t.Transition.StateAfter = b;
        cl->ResourceBarrier(1, &t);
    };
    static uint64_t s_col_stage_fv[2] = { 0ull, 0ull };   // sync 路径 colour DMA staging ring fences
    static uint64_t s_stage_fv[2]     = { 0ull, 0ull };   // async 路径统一 staging 环 fence（单 Wait）
    const uint32_t sring = slot & 1u;
    DmaWorker* aw = dma_worker();
    // ★ V29：async DMA worker 也用「colour packed wire ready」触发 —— MGPU_MVDP_DMA=0（MV/DP direct）
    //   + MGPU_COLOUR_DMA=1/PACKED=1 时 colour 的 packed 拷贝仍走 worker（worker 负责读 header total；
    //   非 async 的 g_dma_q 路径没有 packed 长度读回）。
    const bool async_on = (mgpu::fg::fr_direct_packed_enabled() ||
                           (g_dev != nullptr && mgpu::fg::fr_colour_packed_ready(g_dev))) &&
                          dma_worker_ensure();
    bool pend_mv = false, pend_dp = false, pend_col = false;
    bool ok_all = true;
    s_gt_mv.begin_frame();
    s_gt_dp.begin_frame();
    s_gt_col.begin_frame();
    // MV（+UI；本分支 UI slots=0）
    s_gt_mv.stamp(list_mv);
    bar_on(list_mv, g_pending.mv, g_mvs, D3D12_RESOURCE_STATE_COPY_SOURCE);
    mgpu::fg::xm::tx::StreamIo mv_io{};
    mv_io.list = list_mv; mv_io.slot = slot; mv_io.src = g_pending.mv;
    mv_io.src_state = static_cast<uint32_t>(D3D12_RESOURCE_STATE_COPY_SOURCE);
    mv_io.w = g_pending.w; mv_io.h = g_pending.h; mv_io.fmt = g_pending.mvf;
    ok_all = mgpu::fg::xm::tx::codec_encode_mv(mv_io) && ok_all;
    // ★ split 路径同样做 1Hz TileLen 采样（coded bytes 日志/指标；非 split 路径在下方有）
    if (mgpu::fg::xm::tx::impl_is_fr_direct(mgpu::fg::xm::kStreamMv)) {
        mgpu::fg::fr_tilelen_tick(list_mv, g_dev, false);
    }
    bar_on(list_mv, g_pending.mv, D3D12_RESOURCE_STATE_COPY_SOURCE, g_mvs);
    s_gt_mv.stamp(list_mv);
    // DP
    s_gt_dp.stamp(list_dp);
    bar_on(list_dp, g_pending.dp, g_dps, D3D12_RESOURCE_STATE_COPY_SOURCE);
    mgpu::fg::xm::tx::StreamIo dp_io{};
    dp_io.list = list_dp; dp_io.slot = slot; dp_io.src = g_pending.dp;
    dp_io.src_state = static_cast<uint32_t>(D3D12_RESOURCE_STATE_COPY_SOURCE);
    dp_io.w = g_pending.w; dp_io.h = g_pending.h; dp_io.fmt = g_pending.df;
    ok_all = mgpu::fg::xm::tx::codec_encode_dp(dp_io) && ok_all;
    if (mgpu::fg::xm::tx::impl_is_fr_direct(mgpu::fg::xm::kStreamDepth)) {
        mgpu::fg::fr_tilelen_tick(list_dp, g_dev, true);
    }
    bar_on(list_dp, g_pending.dp, D3D12_RESOURCE_STATE_COPY_SOURCE, g_dps);
    s_gt_dp.stamp(list_dp);
    // colour
    s_gt_col.stamp(list_col);
    ok_all = mgpu::fg::xm::tx::colour_unified_record(list_col, slot) && ok_all;
    // ★ 2026-12-28（并行化实验）：UI 原图（RGBA8）编码挂在 colour 队列（g_col_q，等 g_frame_fence 后
    //   与游戏渲染并行）——不再占游戏自己的 command list。
    if (g_ui8_pending) {
        g_ui8_pending = false;
        if (g_ui8_slot < xm::kMaxSlots && g_slot[g_ui8_slot].ui != nullptr && g_pending.ui != nullptr) {
            const bool ok_ui = mgpu::fg::fr_encode_ui8_direct(
                list_col, g_dev, g_pending.ui,
                static_cast<D3D12_RESOURCE_STATES>(g_pending.uis),
                g_slot[g_ui8_slot].ui.Get(), g_pending.uiw, g_pending.uih);
            ok_all = ok_ui && ok_all;
            if (ok_ui) { mgpu::fg::fr_tilelen_tick_ui(list_col, g_dev); }
            if (!ok_ui) { ++g_m.fail_enc; }
        }
    }
    s_gt_col.stamp(list_col);
    // ★ 逐帧关联键：slot<<32 | 即将发布的槽 fence 值（consumer 可从 XmFrameShared 的
    //   slot+published 对应上同一帧）
    const uint64_t skey = (static_cast<uint64_t>(slot) << 32) |
                          ((g_fv[slot] + 1ull) & 0xFFFFFFFFull);
    s_gt_mv.resolve(list_mv, skey);
    s_gt_dp.resolve(list_dp, skey);
    s_gt_col.resolve(list_col, skey);
    if (FAILED(list_mv->Close())) { ok_all = false; }
    if (use3q) {
        if (FAILED(list_dp->Close())) { ok_all = false; }
        if (FAILED(list_col->Close())) { ok_all = false; }
    }
    g_m.rec_us_sum += (qpc_us_now() - g_t_rec0_us);
    if (!ok_all) { ++g_m.fail_enc; stage::clear_pending(); return false; }
    if (g_sync != nullptr && g_sync->hb_consumer_ms != 0ull &&
        static_cast<uint64_t>(GetTickCount64()) > g_sync->hb_consumer_ms + 1000ull) {
        ++g_m.skip_no_consumer;
        return false;
    }
    if (async_on) {
        for (uint32_t i = 0; i < stage::pending_count(); ++i) {
            const stage::PendingCopy& pc = stage::pending(i);
            if (pc.stream == 0) { pend_mv = true; }
            else if (pc.stream == 1) { pend_dp = true; }
            else { pend_col = true; }
        }
    }
    const uint64_t t_sub0 = qpc_us_now();
    // ★ staging 环复用保护（单次 Wait 覆盖 MV/DP/colour 全部 stage）；
    //   上一轮 DMA 通常早已完成，GetCompletedValue 检查可省掉一次 GPU Wait 队列命令 CPU 开销。
    if (async_on && aw->done != nullptr && s_stage_fv[sring] != 0ull &&
        aw->done->GetCompletedValue() < s_stage_fv[sring]) {
        (void)g_copyq->Wait(aw->done.Get(), s_stage_fv[sring]);
        if (use3q) {
            (void)g_dp_q->Wait(aw->done.Get(), s_stage_fv[sring]);
            (void)g_col_q->Wait(aw->done.Get(), s_stage_fv[sring]);
        }
    } else if (!async_on && g_dma_done != nullptr && s_col_stage_fv[sring] != 0ull &&
               g_dma_done->GetCompletedValue() < s_col_stage_fv[sring]) {
        (void)g_copyq->Wait(g_dma_done.Get(), s_col_stage_fv[sring]);
        if (use3q) {
            (void)g_dp_q->Wait(g_dma_done.Get(), s_col_stage_fv[sring]);
            (void)g_col_q->Wait(g_dma_done.Get(), s_col_stage_fv[sring]);
        }
    }
    ID3D12CommandList* lm[1] = { list_mv };
    g_copyq->ExecuteCommandLists(1, lm);
    ++g_copy_done_val;
    (void)g_copyq->Signal(g_copy_done.Get(), g_copy_done_val);
    g_copy_slot_val[cs] = g_copy_done_val;
    if (use3q) {
        // ★ V30：DP / colour 各自在 g_dp_q / g_col_q 上并行执行（enc wall = max 而不是 sum）。
        ID3D12CommandList* ld[1] = { list_dp };
        g_dp_q->ExecuteCommandLists(1, ld);
        // ★ 2026-12-27：更新全局值（旧代码用 static 局部变量，wait_layout_quiet 的
        //   g_dp_done_val/g_col_done_val 永远为 0 → re-layout 不等 DP/colour 队列）。
        dp_dv = ++g_dp_done_val;
        (void)g_dp_q->Signal(g_dp_done.Get(), dp_dv);
        s_dp_slot_val[cs] = dp_dv;
        ID3D12CommandList* lc[1] = { list_col };
        g_col_q->ExecuteCommandLists(1, lc);
        col_dv = ++g_col_done_val;
        (void)g_col_q->Signal(g_col_done.Get(), col_dv);
        s_col_slot_val[cs] = col_dv;
        // 槽 fence(pub_val) 的 Signal 在 g_copyq 上（publish_frame）→ 先 GPU-side wait
        // 另两条队列，保证 published 完成时三条流编码都已完成（与单队列语义一致）。
        (void)g_copyq->Wait(g_dp_done.Get(), dp_dv);
        (void)g_copyq->Wait(g_col_done.Get(), col_dv);
    }
    // ★ 2026-12-24（颜色 DMA 异步并行）：颜色 encode 只写本地 staging；staging -> 跨卡共享槽
    //   由 COPY 引擎 (g_dma_q) / DMA worker 在 g_col_done 之后异步执行，不占 3D/SM 队列。
    // ★ V29（按流单独 fence，MGPU_STREAM_FENCE 默认开）：
    //   槽 fence 只在**编码完成**时 signal（published = pub_val），consumer 可据此早 acquire/prepare；
    //   DMA 完成后在同一槽 fence 上再 signal 更高值 data_fence（data_val）；consumer 读数据前
    //   在 GPU 上 Wait(data_fence)。MGPU_STREAM_FENCE=0 回旧行为（published = DMA 后）。
    const bool fsplit = fence_split_on();
    const bool has_dma = (stage::pending_count() > 0u);
    const uint64_t pub_val = g_fv[slot] + 1ull;
    const uint64_t data_val = (fsplit && has_dma) ? (pub_val + 1ull) : 0ull;
    g_fv[slot] = (data_val != 0ull) ? data_val : pub_val;
    bool col_dma_used = false;
    uint64_t col_dma_fv = 0ull;
    bool async_dma_used = false;
    uint64_t async_dma_fv = 0ull;
    if (async_on && stage::pending_count() > 0u) {
        AsyncJob job{};
        job.slot = slot; job.cs = cs;
        // ★ V30 3Q：MV 在 g_copyq、DP 在 g_dp_q、colour 在 g_col_q → worker 等各自流的 done fence
        //   （槽 fence 已在 g_copyq 上 wait 另两条，故 pub/data fence 语义不变）。
        job.need_mv = use3q ? pend_mv : (pend_mv || pend_dp || pend_col);
        job.need_dp = use3q && pend_dp;
        job.need_col = use3q && pend_col;
        job.mv_done_val = g_copy_done_val;
        job.dp_done_val = dp_dv;
        job.col_done_val = col_dv;
        if (data_val != 0ull) {
            job.slot_fence = g_slot[slot].fence.Get();
            job.slot_pub_val = pub_val;
            job.slot_data_val = data_val;
        }
        bool okj = true;
        for (uint32_t i = 0; i < stage::pending_count(); ++i) {
            if (job.n >= 8u) { okj = false; break; }
            const stage::PendingCopy& pc = stage::pending(i);
            AsyncCopyDesc& d = job.pc[job.n++];
            d.stream = pc.stream; d.dst = pc.dst; d.src = pc.src; d.bytes = pc.bytes;
            d.packed = pc.packed; d.hdr_bytes = pc.hdr_bytes; d.hdr_rb = pc.hdr_rb;
            d.max_bytes = pc.max_bytes;
        }
        if (!okj || !dma_worker_push(aw, job)) {
            ++g_m.fail_dma;
            stage::clear_pending();
            g_pending.valid = false;
            return false;
        }
        async_dma_used = true;
        async_dma_fv = job.seq;
        s_stage_fv[sring] = job.seq;
        stage::clear_pending();
    } else if (stage::pending_count() > 0u) {
        bool dma_ok = (g_dma_q != nullptr && g_dma_enabled && g_dma_alloc[cs] != nullptr &&
                       g_dma_list[cs] != nullptr && g_dma_done != nullptr);
        bool need_mv = false, need_dp = false, need_col = false;
        if (dma_ok) {
            if (g_dma_ev == nullptr) { g_dma_ev = CreateEventW(nullptr, FALSE, FALSE, nullptr); }
            if (g_dma_ev != nullptr && g_dma_slot_val[cs] != 0ull &&
                g_dma_done->GetCompletedValue() < g_dma_slot_val[cs]) {
                (void)g_dma_done->SetEventOnCompletion(g_dma_slot_val[cs], g_dma_ev);
                if (WaitForSingleObject(g_dma_ev, 50u) != WAIT_OBJECT_0) {
                    dma_ok = false;
                    ++g_m.fail_dma;
                    dbg("split colour dma: ring slot busy (50ms)");
                }
            }
        }
        if (dma_ok && (FAILED(g_dma_alloc[cs]->Reset()) ||
                       FAILED(g_dma_list[cs]->Reset(g_dma_alloc[cs].Get(), nullptr)))) {
            dma_ok = false;
        }
        if (dma_ok) {
            for (uint32_t i = 0; i < stage::pending_count(); ++i) {
                const stage::PendingCopy& pc = stage::pending(i);
                ID3D12Resource* ssrc = (pc.src != nullptr) ? pc.src : nullptr;
                if (pc.dst == nullptr || ssrc == nullptr || pc.bytes == 0ull) { dma_ok = false; break; }
                g_dma_list[cs]->CopyBufferRegion(pc.dst, 0, ssrc, 0, pc.bytes);
                if (pc.stream == 0) { need_mv = true; }
                else if (pc.stream == 1) { need_dp = true; }
                else { need_col = true; }
            }
        }
        if (dma_ok && FAILED(g_dma_list[cs]->Close())) { dma_ok = false; }
        if (dma_ok) {
            // 单队列：全部编码在 g_copy_done 之前完成
            if (need_mv || need_dp || need_col) {
                (void)g_dma_q->Wait(g_copy_done.Get(), g_copy_done_val);
                if (use3q) {
                    (void)g_dma_q->Wait(g_dp_done.Get(), dp_dv);
                    (void)g_dma_q->Wait(g_col_done.Get(), col_dv);
                }
            }
            ID3D12CommandList* dl[1] = { g_dma_list[cs].Get() };
            g_dma_q->ExecuteCommandLists(1, dl);
            ++g_dma_done_value;
            (void)g_dma_q->Signal(g_dma_done.Get(), g_dma_done_value);
            g_dma_slot_val[cs] = g_dma_done_value;
            if (need_col) { s_col_stage_fv[slot & 1u] = g_dma_done_value; }
            col_dma_used = true;
            col_dma_fv = g_dma_done_value;
        } else {
            ++g_m.fail_dma;
            stage::clear_pending();
            g_pending.valid = false;
            return false;
        }
        stage::clear_pending();
    }
    if (!fsplit) {
        // 旧行为：publish_frame 在 g_copyq 上 signal 槽 fence；其前 GPU-side Wait DMA done。
        if (async_dma_used && async_dma_fv != 0ull && aw->done != nullptr) {
            (void)g_copyq->Wait(aw->done.Get(), async_dma_fv);
        }
        if (col_dma_used && col_dma_fv != 0ull && g_dma_done != nullptr) {
            (void)g_copyq->Wait(g_dma_done.Get(), col_dma_fv);
        }
    } else if (data_val != 0ull && col_dma_used && g_dma_q != nullptr) {
        // V29 非 async 的 DMA 路径：DMA 队列自己等槽 fence(pub_val) 再抬到 data_val（单调）。
        ID3D12Fence* sf = g_slot[slot].fence.Get();
        if (sf != nullptr) {
            (void)g_dma_q->Wait(sf, pub_val);
            (void)g_dma_q->Signal(sf, data_val);
        }
    }
    ctx.published_val = pub_val;
    ctx.data_fence_val = data_val;
    ctx.sig_q = g_copyq.Get();
    ctx.sig_f = g_slot[slot].fence.Get();
    g_m.submit_us_sum += (qpc_us_now() - t_sub0);
    // 1Hz 打印三条队列各自的 GPU 编码时间（collect 读两帧前结果，不阻塞提交）
    {
        static double s_gt_last_ms = 0.0;
        const double now_ms = static_cast<double>(GetTickCount64());
        if (s_gt_last_ms == 0.0) { s_gt_last_ms = now_ms; }
        else if (now_ms - s_gt_last_ms >= 1000.0) {
            s_gt_last_ms = now_ms;
            double mv[16]{}; uint32_t nm = 0;
            double dp[16]{}; uint32_t nd = 0;
            double col[16]{}; uint32_t nc = 0;
            uint64_t raw_mv[16]{}, raw_dp[16]{}, raw_col[16]{};
            uint64_t kmv = 0, kdp = 0, kcol = 0;
            const bool hm = s_gt_mv.collect_ex(mv, &nm, &kmv, raw_mv);
            const bool hd = s_gt_dp.collect_ex(dp, &nd, &kdp, raw_dp);
            const bool hc = s_gt_col.collect_ex(col, &nc, &kcol, raw_col);
            // ★ 同卡跨队列 GPU 时间戳对账：wall = max(end)-min(begin)（含游戏争用/并行重叠），
            //   sum = 三流时长之和；wall_ok 仅在 key 相同、freq 相同且数值物理自洽时置位。
            double sum = (hm ? mv[0] : 0.0) + (hd ? dp[0] : 0.0) + (hc ? col[0] : 0.0);
            double wall = 0.0;
            bool wall_ok = false;
            if (hm && hd && hc && kmv == kdp && kdp == kcol && kmv != 0ull &&
                s_gt_mv.freq > 0ull && s_gt_dp.freq > 0ull && s_gt_col.freq > 0ull &&
                raw_mv[1] != 0ull && raw_dp[1] != 0ull && raw_col[1] != 0ull) {
                // 各队列按自己的 freq 折算成 ms（同设备时钟域对齐时可直接相减）
                const double m0 = static_cast<double>(raw_mv[0]) * 1000.0 / static_cast<double>(s_gt_mv.freq);
                const double m1 = static_cast<double>(raw_mv[1]) * 1000.0 / static_cast<double>(s_gt_mv.freq);
                const double d0 = static_cast<double>(raw_dp[0]) * 1000.0 / static_cast<double>(s_gt_dp.freq);
                const double d1 = static_cast<double>(raw_dp[1]) * 1000.0 / static_cast<double>(s_gt_dp.freq);
                const double c0 = static_cast<double>(raw_col[0]) * 1000.0 / static_cast<double>(s_gt_col.freq);
                const double c1 = static_cast<double>(raw_col[1]) * 1000.0 / static_cast<double>(s_gt_col.freq);
                const double t0 = std::min(std::min(m0, d0), c0);
                const double t1 = std::max(std::max(m1, d1), c1);
                const double w = (t1 > t0) ? (t1 - t0) : 0.0;
                const double mx = std::max(std::max(mv[0], dp[0]), col[0]);
                // wall 可以大于 sum（流之间有 GPU 调度/队列间隔）或小于 sum（并行重叠），
                // 只需满足 wall>=最长流且 <200ms；epoch 不同的时钟域会给出巨大/负值 → 拒绝。
                if (w >= mx - 0.05 && w < 200.0) { wall = w; wall_ok = true; }
                else {
                    // 一次性诊断：跨队列时间戳是否同源/对齐
                    static bool s_told_ts = false;
                    if (!s_told_ts) {
                        s_told_ts = true;
                        char tb[256];
                        std::snprintf(tb, sizeof(tb),
                            "split gpu ts not comparable: mv0=%.3f dp0=%.3f col0=%.3f "
                            "mv1=%.3f dp1=%.3f col1=%.3f mx=%.2f sum=%.2f "
                            "freq=(%llu,%llu,%llu)",
                            m0, d0, c0, m1, d1, c1, mx, sum,
                            static_cast<unsigned long long>(s_gt_mv.freq),
                            static_cast<unsigned long long>(s_gt_dp.freq),
                            static_cast<unsigned long long>(s_gt_col.freq));
                        dbg(tb);
                    }
                }
            }
            if (hm || hd || hc) {
                const uint64_t bmv = mgpu::fg::fr_coded_bytes(g_dev, false);
                const uint64_t bdp = mgpu::fg::fr_coded_bytes(g_dev, true);
                const uint64_t bcol = mgpu::fg::fr_coded_bytes_colour(g_dev);
                const char* fmt_txt =
                    "[%llu][split] enc mv=%.2f dp=%.2f col=%.2f ms (mv_n=%u dp_n=%u col_n=%u)"
                    " wall=%.2f sum=%.2f bytes(mv=%.2f dp=%.2f col=%.2f MB)%s";
                const unsigned long long tlog = static_cast<unsigned long long>(GetTickCount64());
                char lb[384];
                std::snprintf(lb, sizeof(lb), fmt_txt, tlog,
                              hm ? mv[0] : 0.0, hd ? dp[0] : 0.0, hc ? col[0] : 0.0,
                              nm, nd, nc, wall_ok ? wall : -1.0, sum,
                              static_cast<double>(bmv) / 1048576.0,
                              static_cast<double>(bdp) / 1048576.0,
                              static_cast<double>(bcol) / 1048576.0,
                              wall_ok ? "" : " (wall cross-queue ts not comparable)");
                std::printf("%s\n", lb);
                std::fflush(stdout);
                dbg(lb);
            }
            if (hm) { mgpu::perf::stage_add("P", "enc_mv_split", mv[0] * 1000.0); }
            if (hd) { mgpu::perf::stage_add("P", "enc_dp_split", dp[0] * 1000.0); }
            if (hc) { mgpu::perf::stage_add("P", "enc_col_split", col[0] * 1000.0); }
            if (wall_ok) { mgpu::perf::stage_add("P", "enc_wall", wall * 1000.0); }
            mgpu::perf::stage_add("P", "enc_sum", sum * 1000.0);
            // ★ 2026-12-24：把每帧渲染卡 encode 成本汇总为 1Hz 中位/p90，供 DfSync.render 发布
            if (hm && hd && hc && sum > 0.0) {
                static double s_enc_ring[16]{};
                static int s_enc_i = 0, s_enc_n = 0;
                s_enc_ring[s_enc_i] = sum;
                s_enc_i = (s_enc_i + 1) & 15;
                if (s_enc_n < 16) { ++s_enc_n; }
                double t[16];
                for (int k = 0; k < s_enc_n; ++k) { t[k] = s_enc_ring[k]; }
                for (int a = 1; a < s_enc_n; ++a) {
                    const double v = t[a]; int b = a - 1;
                    while (b >= 0 && t[b] > v) { t[b + 1] = t[b]; --b; }
                    t[b + 1] = v;
                }
                const double med = t[s_enc_n / 2];
                const int p90i = (s_enc_n > 1) ? (s_enc_n - 1) * 9 / 10 : 0;
                g_render_enc_sum_us = static_cast<uint32_t>(med * 1000.0 + 0.5);
                g_render_enc_p90_us = static_cast<uint32_t>(t[p90i] * 1000.0 + 0.5);
                g_render_enc_wall_us = wall_ok ? static_cast<uint32_t>(wall * 1000.0 + 0.5) : 0u;
                g_render_enc_mv_us = static_cast<uint32_t>(mv[0] * 1000.0 + 0.5);
                g_render_enc_dp_us = static_cast<uint32_t>(dp[0] * 1000.0 + 0.5);
                g_render_enc_col_us = static_cast<uint32_t>(col[0] * 1000.0 + 0.5);
                g_render_enc_n = static_cast<uint32_t>(s_enc_n);
                g_render_enc_qpc_ms = static_cast<uint32_t>(GetTickCount64() & 0xFFFFFFFFull);
                InterlockedExchange(&g_render_enc_ready, 1);
            }
        }
    }
    stage::clear_pending();
    return true;
}

bool submit_streams(void* queue_raw, SubmitCtx& ctx) {
    uint32_t& slot = ctx.slot;
    uint64_t& published_val = ctx.published_val;
    ID3D12CommandQueue*& sig_q = ctx.sig_q;
    ID3D12Fence*& sig_f = ctx.sig_f;
    // ★ 55 §4（Phase 2）：编码/尾段的 GPU 时间（渲染卡，g_copyq DIRECT 队列）。
    //   GpuTimer 的 ring 是 4 帧；collect() 读"两帧前"的结果（此时 GPU 已完成）。
    //   段：[0]=MV 编码（含重采样）、[1]=DP 编码、[2]=H/UI/收尾。
    static mgpu::host::GpuTimer s_gtp;
    static bool s_gtp_init = false;
    if (!s_gtp_init && g_dev != nullptr && g_copyq != nullptr) {
        s_gtp_init = true;
        (void)s_gtp.init(g_dev, g_copyq.Get());
    }
    if (s_gtp.ready) {
        double ms[16]{};
        uint32_t nseg = 0;
        if (s_gtp.collect(ms, &nseg)) {
            mgpu::perf::stage_add("P", "enc_mv", ms[0] * 1000.0);
            if (nseg > 1u) { mgpu::perf::stage_add("P", "enc_dp", ms[1] * 1000.0); }
            if (nseg > 2u) { mgpu::perf::stage_add("P", "enc_tail", ms[2] * 1000.0); }
        }
    }
    // ④ 按模式决定 GPU 工作（P8 排查：默认 0 = 完全不碰游戏资源）
    //   0 = 只发元数据（published=0，消费端不配对；画面应与原生一致）
    //   1 = present-staged：自己的队列拷贝（跨队列改写游戏资源，可能花屏）
    //   2 = CMD_OPEN：拷贝已在游戏的 list 上记录，这里只 signal 槽 fence
    // 本帧是否真的产出了 patch（决定 kFrameHasUi；每帧重置）
    // ★ 46：本帧数据可用性 + 槽字节（"数据齐不齐"就看这几个数）
    if (g_pending.bb != nullptr) { ++g_m.bb_ok; }
    if (g_pending.mv != nullptr) { ++g_m.mv_ok; }
    if (g_pending.dp != nullptr) { ++g_m.dp_ok; }
    if (g_pending.dh != nullptr) { ++g_m.h_present; } else { ++g_m.h_missing; }
    g_m.bytes_mv = g_c->streams[xm::kStreamMv].slot_size;
    g_m.bytes_dp = g_c->streams[xm::kStreamDepth].slot_size;
    g_m.bytes_h  = g_c->streams[xm::kStreamUi].slot_size;
    g_patch_pending = false;
    // 信号推迟到元数据写完之后（13 §13.8：**元数据先写、fence 最后 signal**）
    if (g_copy_mode == 2 && g_cmd_open_pending) {
        auto* gq = static_cast<ID3D12CommandQueue*>(queue_raw);
        if (gq == nullptr) { g_pending.valid = false; return false; }
        slot = g_cmd_slot;
        published_val = ++g_fv[slot];
        sig_q = gq;
        sig_f = g_slot[slot].fence.Get();
    } else if (g_copy_mode == 1 && g_psess_engage) {   // 33：Standalone 不做双队列拷贝+重采样
        auto* game_q = static_cast<ID3D12CommandQueue*>(queue_raw);
        if (game_q == nullptr) {
            static int qn = 0;
            if (qn < 5) { ++qn; dbg("present: queue=nullptr -> publish skipped (no frame fence)"); }
            g_pending.valid = false;
            return false;
        }
        Microsoft::WRL::ComPtr<ID3D12Device> qdev;
        game_q->GetDevice(IID_PPV_ARGS(&qdev));
        // ★ 2026-12-19：真机数据集 dump —— MV/Depth 在 FG 输入时刻（g_pending）取，同帧号
        if (mgpu::fg::xm::tx::dataset_dump_enabled() && g_pending.valid) {
            mgpu::fg::xm::tx::dataset_dump_mvdp(g_dev, game_q, g_pending.mv, g_pending.w, g_pending.h,
                static_cast<uint32_t>(g_pending.mvf), static_cast<uint32_t>(g_mvs),
                g_pending.dp, static_cast<uint32_t>(g_pending.df), static_cast<uint32_t>(g_dps), g_seq,
                g_meta._pad_v4);
        }
        if (qdev.Get() != g_dev) {
            static bool warned = false;
            if (!warned) { warned = true; dbg("present: queue device != g_dev -> publish skipped"); }
            g_pending.valid = false;
            return false;
        }
        ++g_frame_val;
        game_q->Signal(g_frame_fence.Get(), g_frame_val);
        g_copyq->Wait(g_frame_fence.Get(), g_frame_val);

        // ★★ P1（45 §1）：**per-ring-slot** 命令分配器/列表。
        //   只等"本环槽上次提交"（3~4 帧前，几乎必然已完成），不再等上一轮提交 ⇒
        //   Present 里不再有 ≤50 ms 的有界阻塞；只有真超时才丢帧（保持原有兜底）。
        const uint32_t cs = static_cast<uint32_t>(slot) % kCopyRing;
        if (g_copy_done != nullptr && g_copy_slot_val[cs] != 0ull &&
            g_copy_done->GetCompletedValue() < g_copy_slot_val[cs]) {
            if (g_copy_done_ev == nullptr) {
                g_copy_done_ev = CreateEventW(nullptr, FALSE, FALSE, nullptr);
            }
            if (g_copy_done_ev != nullptr) {
                const uint64_t w0 = qpc_us_now();
                (void)g_copy_done->SetEventOnCompletion(g_copy_slot_val[cs], g_copy_done_ev);
                if (WaitForSingleObject(g_copy_done_ev, 50u) != WAIT_OBJECT_0) {
                    const uint64_t dt = qpc_us_now() - w0;
                    g_m.wait_slot_us_sum += dt;
                    if (dt > g_m.wait_slot_us_max) { g_m.wait_slot_us_max = dt; }
                    ++g_m.skip_ring_busy;
                    static int told = 0;
                    if (told < 5) { ++told; dbg("present: copy ring slot still busy (50ms) - frame skipped"); }
                    g_pending.valid = false;
                    metrics_log_1s(false);
                    return false;
                }
                const uint64_t dt = qpc_us_now() - w0;
                g_m.wait_slot_us_sum += dt;
                if (dt > g_m.wait_slot_us_max) { g_m.wait_slot_us_max = dt; }
            }
        }
        // ★ 46：record 时长 = allocator Reset → list Close（barrier + dispatch 记录的 CPU 成本）
        g_t_rec0_us = qpc_us_now();
        if (FAILED(g_alloc[cs]->Reset()) || FAILED(g_list[cs]->Reset(g_alloc[cs].Get(), nullptr))) {
            static int told2 = 0;
            if (told2 < 5) {
                ++told2;
                // ★ 2026-12-13：这里失败几乎只有两种原因 ——
                //   ① 环形槽的上一批 GPU 工作还没跑完（fence 记账错/漏等）；
                //   ② **设备已丢失/挂起（TDR）**。必须把 HRESULT 与
                //      GetDeviceRemovedReason() 打出来，否则只剩一句"帧被跳过"。
                const HRESULT hr_a = g_alloc[cs]->Reset();
                const HRESULT hr_l = FAILED(hr_a) ? E_FAIL
                                                  : g_list[cs]->Reset(g_alloc[cs].Get(), nullptr);
                const HRESULT hr_dev = (g_dev != nullptr) ? g_dev->GetDeviceRemovedReason()
                                                          : E_FAIL;
                char b[224];
                std::snprintf(b, sizeof(b),
                    "present: async copy reset FAILED cs=%u hr_alloc=0x%08lX hr_list=0x%08lX "
                    "dev_removed=0x%08lX (hung=%d)",
                    cs, static_cast<unsigned long>(hr_a), static_cast<unsigned long>(hr_l),
                    static_cast<unsigned long>(hr_dev),
                    (hr_dev == DXGI_ERROR_DEVICE_HUNG) ? 1 : 0);
                dbg(b);
            }
            g_pending.valid = false;
            return false;
        }
        ID3D12GraphicsCommandList* list = g_list[cs].Get();
        auto bar = [&](ID3D12Resource* r, D3D12_RESOURCE_STATES a, D3D12_RESOURCE_STATES b) {
            if (r == nullptr || a == b) { return; }
            D3D12_RESOURCE_BARRIER t{};
            t.Type = D3D12_RESOURCE_BARRIER_TYPE_TRANSITION;
            t.Transition.pResource = r;
            t.Transition.Subresource = D3D12_RESOURCE_BARRIER_ALL_SUBRESOURCES;
            t.Transition.StateBefore = a; t.Transition.StateAfter = b;
            list->ResourceBarrier(1, &t);
        };
        // ★ 2026-12-22（stream 并行拆分 Phase 1）：MV/DP/colour 独立队列分支。
        if (split_fr_applicable(slot)) {
            if (split_fr_submit(list, slot, cs, ctx)) { return true; }
            g_pending.valid = false;
            metrics_log_1s(false);
            return false;
        }
        // §27.17 降尺寸传输（MGPU_MV_SCALE_PCT，默认 67 ≈ 2/3）：
        //   槽比渲染尺寸小，先把游戏 MV/Depth 联合重采样到槽尺寸（复用
        //   mv_depth_upscale.hlsl —— 它对任意输入/输出尺寸都成立），再按**槽尺寸**拷贝。
        static mgpu::fg::MvDepthUpscale g_rsp;
        static uint32_t rsp_w = 0, rsp_h = 0;
        static uint64_t rsp_fail_ms = 0;
        const uint32_t sw = g_slot[slot].w, sh = g_slot[slot].h;
        const bool need_rsp = (sw != g_pending.w || sh != g_pending.h);
        // ★ 45 §5.3：init 失败后**每 2 s 重试**（原来失败一次就永久退化成全尺寸拷贝）
        if (need_rsp && (rsp_w != sw || rsp_h != sh) &&
            (rsp_fail_ms == 0ull || GetTickCount64() - rsp_fail_ms > 2000ull)) {
            g_rsp = mgpu::fg::MvDepthUpscale{};
            if (g_rsp.init(g_dev, sw, sh)) {
                rsp_w = sw; rsp_h = sh; rsp_fail_ms = 0ull;
            } else {
                rsp_fail_ms = GetTickCount64();
                ++g_m.fail_rsp_init;
                dbg("present: resample init fail -> full-size copy (retry in 2s)");
            }
        }
        // ★ 45 §3（P3）：`MGPU_FUSE_ENC=1` 时编码器直接从**大图**做 box 采样，省掉
        //   resample 中间纹理（一次写+读，coarse 下约 15 MB/帧 + 1 个 dispatch）。
        //   仅在"两条流都是码流 + 不做前景取（MGPU_MV_PICK=0）"时启用：编码器的 box
        //   采样没有深度引导，和 Mode 1 的前景取不等价。
        static const bool fuse_enc_env = [] {
            const char* e = std::getenv("MGPU_FUSE_ENC");
            return (e != nullptr) && (e[0] == '1');
        }();
        const bool fuse_enc = fuse_enc_env && need_rsp &&
                              (g_c->streams[xm::kStreamMv].codec == 1u) &&
                              (g_c->streams[xm::kStreamDepth].codec == 1u) &&
                              (mgpu::fg::mv_pick_mode() == 0u);
        const bool rsp_ok = need_rsp && g_rsp.ready() && !fuse_enc;
        // ★ 2026-12-12 诊断：codec 流绝不能走"重采样"分支 —— g_rsp 是纹理，
        //   而 codec 的槽是 BUFFER，`CopyTextureRegion` 到 BUFFER 非法 ⇒ 什么都不会写。
        if (need_rsp && g_c->streams[xm::kStreamMv].codec != 0u) {
            static int told_rsp = 0;
            if (told_rsp < 3) { ++told_rsp;
                char b[192];
                std::snprintf(b, sizeof(b),
                    "codec MV resample: encode the RESAMPLED TEXTURE (slot=%ux%u pending=%ux%u codec=1)",
                    sw, sh, g_pending.w, g_pending.h);
                dbg(b);
            }
        }
        if (rsp_ok) {
            ++g_m.path_resample;
            g_rsp.record(list, g_pending.mv, g_pending.w, g_pending.h,
                         g_pending.dp, g_pending.w, g_pending.h);
            bar(g_rsp.mv(), D3D12_RESOURCE_STATE_COMMON, D3D12_RESOURCE_STATE_COPY_SOURCE);
            bar(g_rsp.dep(), D3D12_RESOURCE_STATE_COMMON, D3D12_RESOURCE_STATE_COPY_SOURCE);
            // 注意：record() 结束时已把 g_pending.mv/dp 还原为 COMMON
        } else {
            bar(g_pending.mv, g_mvs, D3D12_RESOURCE_STATE_COPY_SOURCE);
            bar(g_pending.dp, g_dps, D3D12_RESOURCE_STATE_COPY_SOURCE);
        }
        auto texcopy = [&](ID3D12Resource* src, ID3D12Resource* dst, DXGI_FORMAT sf, DXGI_FORMAT df2,
                           uint32_t bw, uint32_t bh) {
            if (src == nullptr || dst == nullptr) { return; }
            if (!copy_formats_ok(sf, df2)) {
                static bool told = false;
                if (!told) { told = true; dbg("present: src/dst format family mismatch, copy skipped"); }
                return;
            }
            D3D12_TEXTURE_COPY_LOCATION sc{};
            sc.pResource = src; sc.Type = D3D12_TEXTURE_COPY_TYPE_SUBRESOURCE_INDEX; sc.SubresourceIndex = 0;
            D3D12_TEXTURE_COPY_LOCATION dc{};
            dc.pResource = dst; dc.Type = D3D12_TEXTURE_COPY_TYPE_SUBRESOURCE_INDEX; dc.SubresourceIndex = 0;
            const D3D12_BOX box{ 0, 0, 0, bw, bh, 1 };
            list->CopyTextureRegion(&dc, 0, 0, 0, &sc, &box);
        };
        static mgpu::fg::LosslessCodecGpu g_codec;   // MV/Depth 共用一个实例（同队列顺序执行）
        // §27.16 方案A：池可用且尺寸一致 -> 生产者的拷贝直接写进消费者池（消费者零拷贝）
        //   ★ 只在**纹理槽**路径（降级实验）成立：码流模式下池里没有写数据，
        //     还去填 pool_filled_seq 会让消费者拿到上一轮的空/旧池（13 §13.8）。
        const bool use_pool = (g_c->streams[xm::kStreamMv].codec == 0u) &&
                              ensure_pools() &&
                              g_pending.w == g_pool_w && g_pending.h == g_pool_h;
        const uint32_t pidx = use_pool ? static_cast<uint32_t>(g_seq % g_pool_n) : 0u;
        ID3D12Resource* mv_dst = use_pool ? g_pool_mv[pidx].Get() : g_slot[slot].mv.Get();
        ID3D12Resource* dp_dst = use_pool ? g_pool_dp[pidx].Get() : g_slot[slot].dp.Get();
        const DXGI_FORMAT mv_df = use_pool ? DXGI_FORMAT_R16G16_FLOAT : g_slot[slot].mvf;
        const DXGI_FORMAT dp_df = use_pool ? DXGI_FORMAT_R32_FLOAT : g_slot[slot].df;
        if (use_pool) {
            bar(mv_dst, D3D12_RESOURCE_STATE_COMMON, D3D12_RESOURCE_STATE_COPY_DEST);
            bar(dp_dst, D3D12_RESOURCE_STATE_COMMON, D3D12_RESOURCE_STATE_COPY_DEST);
        }
        // 55 §4：开始本帧分段计时（t0）
        s_gtp.begin_frame();
        s_gtp.stamp(list);
        // 内核必须先 init（CSO 加载）再判 supports_encode，否则第一帧会把
        // "PSO 还没建"误判成"格式不支持"（2026-12-11 真机：false UNSUPPORTED）。
        const bool codec_ready = g_codec.init(g_dev);
        // ★★ 2026-12-12 修复：codec 流**不能**因为"需要重采样"就退回纹理拷贝。
        //   `texcopy(...)` 的目标在 codec 模式下是 **BUFFER**，CopyTextureRegion 到 buffer 非法
        //   ⇒ 什么都不会写 ⇒ 槽保持零（真机：消费者读到 MV 全 0、插值退化成复制）。
        //   正确做法（与 lock_frame 一致）：重采样在渲染卡上得到**纹理**，再把**它**送去编码，
        //   几何用槽尺寸（= 消费者解码时用的 stream 宽高）。
        // ★ 2026-12-12 轨迹：为什么 MV 编码没跑（一行，前 3 帧）
        {
            static int told_tr = 0;
            if (told_tr < 3) { ++told_tr;
                char b[224];
                std::snprintf(b, sizeof(b),
                    "trace mv blk: mode=%d engage=%d codec=%u rsp_ok=%d need_rsp=%d "
                    "sw=%u sh=%u pw=%u ph=%u bisect=%d",
                    g_copy_mode, g_psess_engage ? 1 : 0,
                    static_cast<unsigned>(g_c->streams[xm::kStreamMv].codec),
                    rsp_ok ? 1 : 0, need_rsp ? 1 : 0, sw, sh,
                    g_pending.w, g_pending.h, g_bisect);
                dbg(b);
            }
        }
        // ★ fr_codec 的日志出口指向 dbg（DLL 里 printf 会丢，看不到 [fr] 行）
        static const bool s_fr_hooked = [] {
            mgpu::fg::fr_log_hook = [](const char* s2) { dbg(s2); };
            return true;
        }();
        (void)s_fr_hooked;
        // ★ 2026-12-14：codec 字段语义：0=纹理, 1=码流, 2=raw-buffer。
        //   只有 1 才是"码流"，2 必须走 raw 提交（之前 !=0 会把 2 误判成码流）。
        const bool mv_codec_stream = (g_c->streams[xm::kStreamMv].codec == 1u);
        // ★★ 2026-12-14（resample 假失败）：codec=0 有两种承载——
        //   raw(lane 4) 的槽是 **buffer**，要走 staging+DMA（texture_copy_mv）；
        //   resample(lane 3) 的槽是 **纹理**，数据走 pool/rsp 路径，
        //   这里**不能**调 raw-buffer 拷贝（copy_one 里 proto_is_raw 会拒绝，
        //   每帧白记 2 次 fail_enc）。44s 实测 rs：enc=5106 就是这么来的。
        const bool mv_raw_buf = mgpu::fg::xm::tx::proto_is_raw(mgpu::fg::xm::kStreamMv);
        const bool dp_raw_buf = mgpu::fg::xm::tx::proto_is_raw(mgpu::fg::xm::kStreamDepth);
        // ★ 2026-12-13（TDR 防御，51 §7.4）：**没有 consumer 就不跑 codec**。
        //   三次 TDR 全落在 consumer 启动/退出窗口；`fr_codec.hlsl` 里 **0 个循环**
        //   ⇒ 不是 shader 活锁，而是 codec 的**单份共享 scratch**（e_hist/e_mask/e_out）
        //   在"无背压 ⇒ 多批并发"时被多条 command list 同时写（UAV 无跨 list 屏障）
        //   ⇒ AMD 队列挂起 ⇒ 驱动超时（TDR）。
        //   语义上也不需要：没人消费时编出来的槽不会被任何人读。
        const uint64_t now_hb = static_cast<uint64_t>(GetTickCount64());
        const bool consumer_alive = (g_sync != nullptr) &&
                                    (g_sync->hb_consumer_ms != 0ull) &&
                                    (now_hb < g_sync->hb_consumer_ms + 1000ull);
        if (mv_codec_stream && !consumer_alive && g_bisect != 2) {
            static uint64_t s_fr_skip_ms = 0ull;
            if (now_hb - s_fr_skip_ms >= 1000ull) {
                s_fr_skip_ms = now_hb;
                dbg("[fr] skip: no consumer (hb stale) -> codec idle");
            }
        }
        // ★★ 2026-12-13（**TDR 根因 / 槽状态**）：`fr_codec::encode` 只对槽缓冲放 UAV barrier、
        //   **不转状态**（fr_codec_win.h:246），而槽是 COMMON 创建的（本文件 1208）；
        //   沙盒里是显式 `Bar(dst → UNORDERED_ACCESS)`（tools/fr_codec_bench_win.cpp:531），
        //   所以 bench bit-exact、游戏内第一次 dispatch 就在错误状态下 UAV 写 ⇒ AMD 设备移除。
        if (mv_codec_stream && g_bisect != 2 && consumer_alive) {
            ID3D12Resource* mv_src = rsp_ok ? g_rsp.mv() : g_pending.mv;
            const DXGI_FORMAT mv_f = rsp_ok ? DXGI_FORMAT_R16G16_FLOAT : g_pending.mvf;
            const bool mv_resampled = rsp_ok || fuse_enc;   // 内容几何 = 槽尺寸
            const uint32_t mv_w = mv_resampled ? sw : g_pending.w;
            const uint32_t mv_h = mv_resampled ? sh : g_pending.h;
            // ★★ 2026-12-12 修复：重采样路径的源纹理刚被 barrier 到 COPY_SOURCE
            //   （见上面 `bar(g_rsp.mv(), COMMON -> COPY_SOURCE)`）；这里再声明 COMMON 会让
            //   编码器发出 `COMMON -> NON_PIXEL` 的**假屏障**（实际在 COPY_SOURCE），
            //   驱动直接丢掉那次拷贝 ⇒ 槽里永远是零（真机：解出 MV=0、插值退化成复制）。
            const auto mv_st = D3D12_RESOURCE_STATE_COPY_SOURCE;
            // ★ 与 depth 同一条：用**真实格式**判断（MV 常见 R16G16_FLOAT，但不是必然）
            const DXGI_FORMAT mv_real = (mv_src != nullptr)
                ? mv_src->GetDesc().Format : DXGI_FORMAT_UNKNOWN;
            const bool mv_fmt_ok = (mv_real == DXGI_FORMAT_R16G16_FLOAT ||
                                    mv_real == DXGI_FORMAT_R16G16_TYPELESS);
            // ★★ 2026-12-13（**TDR 根因 / 槽状态**）：`fr_codec` 的 encode 只对槽缓冲放 UAV barrier，
            //   **不转状态**（`fr_codec_win.h:246`），而槽是 `COMMON` 创建的（本文件 1208）；
            //   沙盒里是显式 `Bar(dst → UNORDERED_ACCESS)`（tools/fr_codec_bench_win.cpp:531），
            //   所以 bench bit-exact、游戏内第一次 dispatch 就在错误状态下 UAV 写 ⇒ AMD 设备移除。
            if (!codec_ready || !mv_fmt_ok || !g_codec.supports_encode(mv_f)) {
                declare_unsupported(xm::kXmUnsupportedCodecFmt);
            } else {
                if (fuse_enc) { ++g_m.path_fuse_enc; }
                // ★ 2026-12-13：**跨卡槽只能由 COPY 引擎写**（lock_frame："3D 引擎不发这次跨卡写"）。
                //   fr_encode 只把码流写进 g_stage[0] 并留在 COPY_SOURCE，再登记 PendingCopy，
                //   由 api_present 的 g_dma_q(COPY) 把它拷进共享槽。
                // ★ 2026-12-13：**上一次 DMA 拷贝未完成就不进 codec**（stage/槽 会被并发读写）。
                // ★ 有界等待上一次 DMA 拷贝 retire（通常 <1ms）：保证 stage/槽 不被并发使用，
                //   但**不跳帧**（跳帧会让消费端等不到发布 ⇒ submit 阻塞十几秒的那种挂法）。
                if (g_dma_done != nullptr && g_dma_done->GetCompletedValue() < g_dma_done_value) {
                    static HANDLE s_fr_ev = nullptr;
                    if (s_fr_ev == nullptr) { s_fr_ev = CreateEventW(nullptr, FALSE, FALSE, nullptr); }
                    if (s_fr_ev != nullptr) {
                        (void)g_dma_done->SetEventOnCompletion(g_dma_done_value, s_fr_ev);
                        (void)WaitForSingleObject(s_fr_ev, 20u);
                    }
                }
                // ★★ 2026-12-14（下沉）：编码函数体在 xm_tx_codec_win.cpp（按 lane 选 fr/legacy）。
                mgpu::fg::xm::tx::StreamIo mv_io{};
                mv_io.list = list; mv_io.slot = slot; mv_io.src = mv_src;
                mv_io.src_state = static_cast<uint32_t>(mv_st);
                mv_io.w = mv_w; mv_io.h = mv_h;
                mv_io.fmt = rsp_ok ? DXGI_FORMAT_R16G16_FLOAT : g_pending.mvf;
                const bool fr_mv_ok = mgpu::fg::xm::tx::codec_encode_mv(mv_io);
                if (mgpu::fg::xm::tx::impl_is_fr_direct(mgpu::fg::xm::kStreamMv)) {
                    // ★ 2026-12-14：真实 coded 字节 = 1Hz 读回 TileLen 的 Σlen（lock_frame 同款）
                    mgpu::fg::fr_tilelen_tick(list, g_dev, false);
                    const uint64_t cb = mgpu::fg::fr_coded_bytes(g_dev, false);
                    if (cb != 0ull) { g_m.bytes_mv = cb; }
                }
                const bool fr_stage_ok = fr_mv_ok;
                const bool fr_enc_ok = fr_mv_ok;
                const bool fr_dma_ok = fr_mv_ok;
                if (!fr_mv_ok) {
                    // ★★ 2026-12-13（**"卡死几秒→突发→再卡→TDR" 的根因**）：
                    //   **绝不允许回退旧 codec**。流描述符里 `codec=1` 是常量，消费端永远用
                    //   fr_decode；槽里若混入旧 codec 的码流，消费端按 fr 解析垃圾长度/索引
                    //   ⇒ GPU 乱读 ⇒ 提交长时间阻塞后一次性放行（stall→burst）⇒ 最终 TDR。
                    //   跑不了 codec 就**整帧不发布**。
                    g_pending.valid = false;
                    ++g_m.fail_enc;
                    // ★★ 2026-12-14（诊断）：把"编码失败"拆成 dma/stage/encode 三个原因，
                    //   否则只能靠猜（真机 40fps 掉到 30fps 就是这条路径在丢帧）。
                    static uint64_t s_enc_warn_ms = 0ull;
                    const uint64_t noww = static_cast<uint64_t>(GetTickCount64());
                    if (noww - s_enc_warn_ms >= 1000ull) {
                        s_enc_warn_ms = noww;
                        char b[192];
                        std::snprintf(b, sizeof(b),
                            "warn: mv codec FAILED (input frame dropped): dma_ok=%d "
                            "stage_ok=%d enc_ok=%d %ux%u pending=%u",
                            fr_dma_ok ? 1 : 0, fr_stage_ok ? 1 : 0, fr_enc_ok ? 1 : 0,
                            mv_w, mv_h, stage::pending_count());
                        dbg(b);
                    }
                }
                {
                    static int told_enc = 0;
                    if (told_enc < 3) { ++told_enc;
                        char b[192];
                        std::snprintf(b, sizeof(b),
                            "codec mv encode dispatched: slot=%u %ux%u fmt=%u rsp=%d "
                            "src=%p dst=%p",
                            slot, mv_w, mv_h, static_cast<unsigned>(mv_f),
                            rsp_ok ? 1 : 0, static_cast<void*>(mv_src),
                            static_cast<void*>(g_slot[slot].mv.Get()));
                        dbg(b);
                    }
                }
            }
        } else if (mv_raw_buf) {
            // ★★ 2026-12-14（raw via buffer，已下沉到 xm_tx_texture_win.cpp）：
            //   纹理 -> 私有 staging buffer -> DMA -> 共享 buffer。
            mgpu::fg::xm::tx::StreamIo raw_io{};
            raw_io.list = list; raw_io.slot = slot;
            raw_io.src = rsp_ok ? g_rsp.mv() : g_pending.mv;
            raw_io.src_state = static_cast<uint32_t>(D3D12_RESOURCE_STATE_COPY_SOURCE);
            raw_io.w = rsp_ok ? sw : g_pending.w;
            raw_io.h = rsp_ok ? sh : g_pending.h;
            raw_io.fmt = rsp_ok ? DXGI_FORMAT_R16G16_FLOAT : g_pending.mvf;
            if (!mgpu::fg::xm::tx::texture_copy_mv(raw_io)) {
                g_pending.valid = false;
                ++g_m.fail_enc;
            }
        }
        // 55 §4：t1 = MV 段结束（编码/重采样/raw 拷贝 + barrier，均在 list 上）
        s_gtp.stamp(list);
        const bool dp_codec_stream = (g_c->streams[xm::kStreamDepth].codec == 1u);
        // ★ 2026-12-12 诊断：读回游戏给的 MV/Depth **源纹理**一块（第 150 帧后一次）
        {
            static int told_src = 0;
            if (told_src == 0 && g_seq > 150ull) {
                told_src = 1;
                ID3D12CommandQueue* dq = (g_dma_q != nullptr) ? g_dma_q.Get() : game_q;
                const uint32_t mw2 = rsp_ok ? sw : g_pending.w;
                const uint32_t mh2 = rsp_ok ? sh : g_pending.h;
                diag_src_block(g_dev, dq, rsp_ok ? g_rsp.mv() : g_pending.mv, mw2, mh2, "MV");
                diag_src_block(g_dev, dq, rsp_ok ? g_rsp.dep() : g_pending.dp, mw2, mh2, "DEPTH");
            }
        }
        if (dp_codec_stream && consumer_alive) {
            if (g_bisect == 2) {
                // bisect：只验 patch，不碰 MV/depth
            } else {
                // ★ 与 MV 同一条修复：重采样结果（纹理）→ 编码，几何 = 槽尺寸
                ID3D12Resource* dp_src = rsp_ok ? g_rsp.dep() : g_pending.dp;
                const DXGI_FORMAT dp_f = rsp_ok ? DXGI_FORMAT_R32_FLOAT : g_pending.df;
                const bool dp_resampled = rsp_ok || fuse_enc;
                const uint32_t dp_w = dp_resampled ? sw : g_pending.w;
                const uint32_t dp_h = dp_resampled ? sh : g_pending.h;
                const auto dp_st = D3D12_RESOURCE_STATE_COPY_SOURCE;   // ★ 同上（假屏障）
                // ★★ 2026-12-13（崩溃根因之二）：**用纹理的真实格式判断能力**，不能用假设值。
                //   `dp_f` 在 rsp_ok 时被写死成 R32_FLOAT；而游戏深度常见 D32_FLOAT_S8X24，
                //   它**不允许**被当成 R32_FLOAT 的 SRV 读 ⇒ 描述符非法 ⇒ dispatch 后
                //   设备移除（CPU 侧 encode 返回 true，GPU 立刻死）。
                //   沙盒里 depth 是自己建的 D32_FLOAT，所以永远没踩到。
                const DXGI_FORMAT dp_real = (dp_src != nullptr)
                    ? dp_src->GetDesc().Format : DXGI_FORMAT_UNKNOWN;
                const bool dp_fmt_ok = (dp_real == DXGI_FORMAT_R32_FLOAT ||
                                        dp_real == DXGI_FORMAT_D32_FLOAT ||
                                        dp_real == DXGI_FORMAT_R32_TYPELESS);
                {
                    static int told_fmt = 0;
                    if (told_fmt < 3) { ++told_fmt;
                        char b[320];
                        const D3D12_RESOURCE_DESC sd = (dp_src != nullptr)
                            ? dp_src->GetDesc() : D3D12_RESOURCE_DESC{};
                        std::snprintf(b, sizeof(b),
                            "codec depth src fmt=%u real=%u usable=%d rsp=%d is_rsp=%d "
                            "dim=%u wh=%ux%u mips=%u arr=%u flags=0x%x heap=own",
                            static_cast<unsigned>(dp_f),
                            static_cast<unsigned>(dp_real), dp_fmt_ok ? 1 : 0,
                            rsp_ok ? 1 : 0,
                            (dp_src != nullptr && dp_src == g_rsp.dep()) ? 1 : 0,
                            static_cast<unsigned>(sd.Dimension),
                            static_cast<unsigned>(sd.Width), static_cast<unsigned>(sd.Height),
                            static_cast<unsigned>(sd.MipLevels),
                            static_cast<unsigned>(sd.DepthOrArraySize),
                            static_cast<unsigned>(sd.Flags));
                        dbg(b);
                    }
                }
                if (!codec_ready || !dp_fmt_ok || !g_codec.supports_encode(dp_f)) {
                    declare_unsupported(xm::kXmUnsupportedCodecFmt);
                } else {
                    // ★★ 2026-12-14（传输协议）：depth 的编码器由协商后的 lane 决定。
                    mgpu::fg::xm::tx::StreamIo dp_io{};
                    dp_io.list = list; dp_io.slot = slot; dp_io.src = dp_src;
                    dp_io.src_state = static_cast<uint32_t>(dp_st);
                    dp_io.w = dp_w; dp_io.h = dp_h;
                    dp_io.fmt = rsp_ok ? DXGI_FORMAT_R32_FLOAT : g_pending.df;
                    const bool dp_ok = mgpu::fg::xm::tx::codec_encode_dp(dp_io);
                    if (mgpu::fg::xm::tx::impl_is_fr_direct(mgpu::fg::xm::kStreamDepth)) {
                        mgpu::fg::fr_tilelen_tick(list, g_dev, true);
                        const uint64_t cb = mgpu::fg::fr_coded_bytes(g_dev, true);
                        if (cb != 0ull) { g_m.bytes_dp = cb; }
                    }
                    const bool fr_dma_ok = dp_ok, fr_stage_ok = dp_ok, fr_enc_ok = dp_ok;
                    if (!dp_ok) {
                        // ★ 同 MV：绝不回退旧 codec（否则槽里混格式 ⇒ 消费端乱读）。
                        g_pending.valid = false;
                        ++g_m.fail_enc;
                        static uint64_t s_enc_warn_ms2 = 0ull;
                        const uint64_t noww2 = static_cast<uint64_t>(GetTickCount64());
                        if (noww2 - s_enc_warn_ms2 >= 1000ull) {
                            s_enc_warn_ms2 = noww2;
                            char b[192];
                            std::snprintf(b, sizeof(b),
                                "warn: dp codec FAILED (input frame dropped): dma_ok=%d "
                                "stage_ok=%d enc_ok=%d %ux%u pending=%u",
                                fr_dma_ok ? 1 : 0, fr_stage_ok ? 1 : 0, fr_enc_ok ? 1 : 0,
                                dp_w, dp_h, stage::pending_count());
                            dbg(b);
                        }
                    }
                }
            }
        } else if (g_bisect == 2) {
            // bisect：码流槽里没有数据，不做纹理拷贝（那会是非法 CopyTextureRegion）
        } else if (dp_raw_buf) {
            // ★★ 2026-12-14（raw via buffer，已下沉）：depth 同样走 staging buffer + DMA。
            mgpu::fg::xm::tx::StreamIo raw_io{};
            raw_io.list = list; raw_io.slot = slot;
            raw_io.src = rsp_ok ? g_rsp.dep() : g_pending.dp;
            raw_io.src_state = static_cast<uint32_t>(D3D12_RESOURCE_STATE_COPY_SOURCE);
            raw_io.w = rsp_ok ? sw : g_pending.w;
            raw_io.h = rsp_ok ? sh : g_pending.h;
            raw_io.fmt = rsp_ok ? DXGI_FORMAT_R32_FLOAT : g_pending.df;
            if (!mgpu::fg::xm::tx::texture_copy_dp(raw_io)) {
                g_pending.valid = false;
                ++g_m.fail_enc;
            }
        }
        // ★ 2026-12-16：颜色流（协议 kSpStream）**不在这里**读 backbuffer ——
        //   在 present 的拷贝队列里读游戏后缓冲会因状态已变（PRESENT）造成非法 barrier
        //   → 复现台实测 device removed 0x887A002B。颜色拷贝改在 on_record 的
        //   **游戏 open list** 上录制（xm_record_win.cpp: record_colour_on_title_list），
        //   与 UI patch 同一安全通路。
        // 55 §4：t2 = DP 段结束
        s_gtp.stamp(list);
        // ---- UI patch（13 §13.8）：P=backbuffer、H=hudless，几何 = 输出尺寸 ----
        //   结果（稀疏 R10 patch）编码进 stream UI 的码流槽；消费者用它重建 HUDless。
        //   只有真的 dispatch + encode 成功才置 g_patch_pending（= kFrameHasUi）。
        if (!g_patch_on_title && g_bisect != 1 &&
            g_pending.bb != nullptr && g_pending.dh != nullptr &&
            g_c->streams[xm::kStreamUi].slots != 0u &&
            g_c->streams[xm::kStreamUi].codec != 0u &&
            g_pending.pw >= 64u && g_pending.ph >= 64u) {
            bar(g_pending.bb, g_pending.bbs, D3D12_RESOURCE_STATE_NON_PIXEL_SHADER_RESOURCE);
            bar(g_pending.dh, g_pending.dhs, D3D12_RESOURCE_STATE_NON_PIXEL_SHADER_RESOURCE);
            const bool synth_ok = synth_patch(list, g_pending.bb, g_pending.dh,
                                             g_ui_local.Get(), g_pending.pw, g_pending.ph);
            bool patch_ok = false;
            if (synth_ok) {
                const uint32_t uslot = slot % g_c->streams[xm::kStreamUi].slots;
                // ★ B：UI 支撑域 sparse —— fr（R10 + UI_ALPHA_SPARSE）直写共享槽
                patch_ok = (mgpu::fg::xm::tx::impl_is_fr(xm::kStreamUi) ||
                            mgpu::fg::xm::tx::impl_is_fr_direct(xm::kStreamUi))
                    ? mgpu::fg::fr_encode_ui_direct(list, g_dev, g_ui_local.Get(),
                                                    D3D12_RESOURCE_STATE_COMMON,
                                                    g_slot[uslot].ui.Get(),
                                                    g_pending.pw, g_pending.ph)
                    : encode_patch_into_slot(list, g_slot[uslot].ui.Get(),
                                             uslot, g_pending.pw, g_pending.ph, true);
            }
            bar(g_pending.bb, D3D12_RESOURCE_STATE_NON_PIXEL_SHADER_RESOURCE, g_pending.bbs);
            bar(g_pending.dh, D3D12_RESOURCE_STATE_NON_PIXEL_SHADER_RESOURCE, g_pending.dhs);
            static bool told_synth = false;
            if (patch_ok) {
                g_patch_pending = true;
                mgpu::fg::fr_tilelen_tick_ui(list, g_dev);
                if (!told_synth) { told_synth = true; dbg("synth: UI patch encoded (stream UI, output-size)"); }
            } else if (!told_synth) {
                told_synth = true;
                dbg("synth: patch target unavailable - stream UI idles this frame");
            }
        }
        if (!rsp_ok) {
            bar(g_pending.mv, D3D12_RESOURCE_STATE_COPY_SOURCE, g_mvs);
            bar(g_pending.dp, D3D12_RESOURCE_STATE_COPY_SOURCE, g_dps);
        } else {
            bar(g_rsp.mv(), D3D12_RESOURCE_STATE_COPY_SOURCE, D3D12_RESOURCE_STATE_COMMON);
            bar(g_rsp.dep(), D3D12_RESOURCE_STATE_COPY_SOURCE, D3D12_RESOURCE_STATE_COMMON);
        }
        if (use_pool) {
            bar(mv_dst, D3D12_RESOURCE_STATE_COPY_DEST, D3D12_RESOURCE_STATE_COMMON);
            bar(dp_dst, D3D12_RESOURCE_STATE_COPY_DEST, D3D12_RESOURCE_STATE_COMMON);
        }
        // ★ 2026-12-22（stream 颜色统一机制）：颜色与 MV/DP/UI 在同一 g_list[cs]（g_copyq）
        //   录制 → 同一 ExecuteCommandLists → 同一 g_copy_done / slot fence / publish；
        //   不再走 g_pmr / post-present 专用路径。Present 钩子只传后缓冲指针。
        bool colour_fail = false;
        if (mgpu::fg::xm::tx::colour_unified_enabled()) {
            if (!mgpu::fg::xm::tx::colour_unified_record(list, slot)) {
                colour_fail = true;
                g_pending.valid = false;
                ++g_m.fail_enc;
            }
        }
        // 55 §4：t3 = H/UI/收尾段结束；resolve 后由 GpuTimer 两帧后读回
        s_gtp.stamp(list);
        s_gtp.resolve(list);
        // ★ 46：record CPU 时长（Reset → Close：所有 barrier + dispatch 的记录成本）
        g_m.rec_us_sum += (qpc_us_now() - g_t_rec0_us);
        // ★★ 2026-12-14（**残余竞态**）：入口 gate 用的是"进入本帧时"的心跳快照。
        //   如果本帧的录制/等待把时间拖过 1 s（复现台实测 93 ms 的 submit 就够），
        //   走到这里消费者已经过期，但帧仍会被提交 → 0x887A0001。
        //   ⇒ 提交前再确认一次；过期就 Close 但**不 Execute/不发布**（合法的空转，
        //     下一帧 allocator/list Reset 会复用）。
        if (g_sync != nullptr && g_sync->hb_consumer_ms != 0ull &&
            static_cast<uint64_t>(GetTickCount64()) > g_sync->hb_consumer_ms + 1000ull) {
            g_pending.valid = false;
            ++g_m.skip_no_consumer;
            stage::clear_pending();
            (void)list->Close();          // 已 Close 但未执行：下帧可 Reset
            static uint64_t s_nc2_ms = 0ull;
            const uint64_t now2 = static_cast<uint64_t>(GetTickCount64());
            if (now2 - s_nc2_ms >= 1000ull) {
                s_nc2_ms = now2;
                dbg("prod: consumer expired mid-frame -> frame not submitted");
            }
            metrics_log_1s(false);
            return false;
        }
        list->Close();
        // ★ 2026-12-19 FramePacket（整体打包）：若 present 钩子已挂起本帧颜色列表（stream+fr），
        //   与 MV/DP 列表在**同一队列、同一次 ExecuteCommandLists** 提交 → 单提交/单 fence，
        //   颜色与 MV/DP 必然同时到达（不再依赖两条队列 + 传递 wait）。
        const bool pkt_mode = mgpu::fg::xm::tx::packet_mode_enabled();
        const bool post_on = mgpu::fg::xm::tx::colour_post_present_enabled();
        ID3D12GraphicsCommandList* col_cl = (pkt_mode || post_on)
            ? mgpu::fg::xm::tx::packet_take_colour_list() : nullptr;
        const bool col_taken = (col_cl != nullptr);
        // ★ 2026-12-22（stream 颜色后置）：MGPU_COLOUR_POST_PRESENT=1 时，颜色列表不在这里
        //   与 MV/DP 一起执行，而是挂到 post-present（真实 Present 返回后、限帧等待期间）执行；
        //   槽 fence 也推迟到颜色列表之后 signal，consumer acquire 仍以 fence 完成为准。
        const bool defer_col = col_taken && post_on;
        const bool pkt_exec = col_taken && pkt_mode;   // 正常 packet：颜色+MVDP 同一次提交
        ID3D12CommandList* ls[2] = { list, list };
        UINT nls = 1u;
        ID3D12CommandQueue* exec_q = g_copyq.Get();
        if (pkt_exec && !defer_col) {
            ls[0] = col_cl; ls[1] = list; nls = 2u;
            exec_q = game_q;   // 同队列顺序：颜色列表在前、MV/DP 列表在后，一次提交
        } else if (defer_col && pkt_mode) {
            ls[0] = list; nls = 1u;
            exec_q = game_q;   // 快路径：MV/DP 在 Present 前走游戏队列；颜色 post-present 走 g_copyq
        }
        // ★ 2026-12-22（fr 并行 v2）：packet/fr 的 MV/DP 仍在 Present 前走游戏队列（避免上一版
        //   把 MVDP 挪到 g_copyq 后在游戏队列插 Wait(g_copy_done)，阻塞游戏下一帧渲染导致 25fps），
        //   但把 post-present 的颜色列表放到独立 DIRECT 队列 g_copyq 执行：与游戏下一帧渲染并发，
        //   且游戏队列上不再有 Wait/颜色工作。g_copyq 在颜色执行后 Wait(g_copy_done) 再 signal 槽 fence。
        // else(raw): exec_q 保持 g_copyq 执行 MV/DP（颜色列表 post 后另提交）
        g_t_sub0_us = qpc_us_now();
        exec_q->ExecuteCommandLists(nls, ls);
        if (pkt_exec && !defer_col) { mgpu::fg::xm::tx::packet_release_colour(exec_q); }
        ++g_copy_done_val;
        (void)exec_q->Signal(g_copy_done.Get(), g_copy_done_val);
        g_m.submit_us_sum += (qpc_us_now() - g_t_sub0_us);
        g_copy_slot_val[cs] = g_copy_done_val;   // ★ P1：本环槽的记账（下次复用它时只等这个值）
        ++g_fv[slot];
        published_val = g_fv[slot];
        // 槽 fence 的 Signal 推迟到元数据写完之后（见 ⑤ / ⑥）
        if (!defer_col) {
            sig_q = pkt_exec ? static_cast<ID3D12CommandQueue*>(queue_raw) : g_copyq.Get();
            sig_f = g_slot[slot].fence.Get();
        } else {
            sig_q = nullptr;
            sig_f = nullptr;
        }
        // ★★ 2026-12-14（packed wire）：DMA 长度取决于 GPU 算出的 total（word0）。
        //   本帧的 list 已在 g_copyq 执行；等 g_copy_done 后从 16B readback 读 total，
        //   把每条 packed pending copy 的 bytes 设为 hdr + total*4（向上取 512）。
        //   代价：每帧等一次编码完成（~0.3–1ms）。只有 packed 帧才走这里。
        bool packed_abort = false;
        {
            bool has_packed = false;
            for (uint32_t i = 0; i < stage::pending_count(); ++i) {
                if (stage::pending(i).packed != 0u) { has_packed = true; break; }
            }
            if (has_packed) {
                static HANDLE s_pev = nullptr;
                if (s_pev == nullptr) { s_pev = CreateEventW(nullptr, FALSE, FALSE, nullptr); }
                bool done = true;
                if (g_copy_done == nullptr || s_pev == nullptr) {
                    done = false;
                } else if (g_copy_done->GetCompletedValue() < g_copy_done_val) {
                    (void)g_copy_done->SetEventOnCompletion(g_copy_done_val, s_pev);
                    done = (WaitForSingleObject(s_pev, 100u) == WAIT_OBJECT_0);
                }
                if (!done) {
                    packed_abort = true;
                    ++g_m.fail_dma;
                    static int told_p_ab = 0;
                    if (told_p_ab < 3) { ++told_p_ab; dbg("packed: encode wait 100ms timeout -> frame NOT published"); }
                } else {
                    for (uint32_t i = 0; i < stage::pending_count(); ++i) {
                        stage::PendingCopy& pc = stage::pending_mut(i);
                        if (pc.packed == 0u || pc.hdr_rb == nullptr) { continue; }
                        void* mp = nullptr;
                        const D3D12_RANGE rr{ 0, 16 };
                        if (FAILED(pc.hdr_rb->Map(0, &rr, &mp)) || mp == nullptr) {
                            packed_abort = true; continue;
                        }
                        const uint32_t total = *reinterpret_cast<const uint32_t*>(mp);
                        const D3D12_RANGE wnr{ 0, 0 };
                        pc.hdr_rb->Unmap(0, &wnr);
                        // sanity：至少 1 word、至多 64MB/4（4K 单流最坏 ~8.5M words）
                        if (total == 0u || total > (16u << 20)) { packed_abort = true; continue; }
                        uint64_t bytes = pc.hdr_bytes + static_cast<uint64_t>(total) * 4ull;
                        if (pc.max_bytes != 0ull && bytes > pc.max_bytes) {
                            packed_abort = true; continue;   // ★ 2026-12-25：超槽宽 → 不发布
                        }
                        bytes = (bytes + 511ull) & ~511ull;
                        pc.bytes = bytes;
                        // 指标里的"字节"改成**真实 DMA 字节**（BW 才是线上带宽）
                        if (pc.stream == 0) { g_m.bytes_mv = bytes; }
                        else if (pc.stream == 1) { g_m.bytes_dp = bytes; }
                        else if (pc.stream == 2) { g_m.bytes_h = bytes; }
                    }
                }
            }
        }
        // ---- DMA：staging -> 跨卡槽的 bulk copy 交给**拷贝引擎** ----
        //   33MB 的跨卡 CopyBufferRegion 放在 3D 队列上会把 3D 引擎钉住 ~5-8ms；
        //   状态转移已在上面的 DIRECT list 上做完（COPY list 不能 barrier）。
        //   ★ P1：DMA 也按环槽（与 DIRECT 同一个 cs），只等本槽上次提交。
        // ★ dma_abort 提到块外：本次 DMA 若被放弃，后面必须**禁止发布**该槽。
        bool dma_abort = packed_abort;
        bool used_dma = false;
        if (!packed_abort && !pkt_exec && stage::pending_count() > 0u && g_dma_enabled && stage::dma_copy() &&
            g_dma_q && g_dma_alloc[cs] && g_dma_list[cs] && g_dma_done) {
            if (g_dma_ev == nullptr) { g_dma_ev = CreateEventW(nullptr, FALSE, FALSE, nullptr); }
            if (g_dma_ev != nullptr && g_dma_slot_val[cs] != 0ull &&
                g_dma_done->GetCompletedValue() < g_dma_slot_val[cs]) {
                const uint64_t w0 = qpc_us_now();
                (void)g_dma_done->SetEventOnCompletion(g_dma_slot_val[cs], g_dma_ev);
                // ★★ 2026-12-13（**真机/本地 TDR 的共同触发点**）：
                //   以前这里忽略 Wait 的结果，超时后照样 `Reset()` 一个**仍被 GPU 占用**的
                //   allocator ⇒ Reset 失败 ⇒ 本帧拷贝被丢弃，但 `published_val` 已经非 0
                //   ⇒ 消费者会去解一个**从没被填过/半填**的槽，按 fr 解析垃圾 tile 长度
                //   ⇒ GPU 乱读/超长循环 ⇒ 挂起(TDR)。GPU 越忙/消费者越慢越容易命中，
                //   正好解释"消费者消失或掉帧时必崩"。
                const DWORD wr = WaitForSingleObject(g_dma_ev, 50u);
                const uint64_t dt = qpc_us_now() - w0;
                g_m.wait_dma_us_sum += dt;
                if (dt > g_m.wait_dma_us_max) { g_m.wait_dma_us_max = dt; }
                if (wr != WAIT_OBJECT_0) {
                    dma_abort = true;
                    ++g_m.fail_dma;
                    static int told_ab = 0;
                    if (told_ab < 5) {
                        ++told_ab;
                        char b[176];
                        std::snprintf(b, sizeof(b),
                            "dma: slot %u still busy after %lluus -> frame NOT published "
                            "(no allocator reset)", cs,
                            static_cast<unsigned long long>(dt));
                        dbg(b);
                    }
                }
            }
            bool dma_ok = !dma_abort &&
                          SUCCEEDED(g_dma_alloc[cs]->Reset()) &&
                          SUCCEEDED(g_dma_list[cs]->Reset(g_dma_alloc[cs].Get(), nullptr));
            if (dma_ok) {
                for (uint32_t i = 0; i < stage::pending_count(); ++i) {
                    const stage::PendingCopy& pc = stage::pending(i);
                    ID3D12Resource* ssrc = (pc.src != nullptr) ? pc.src
                                             : g_stage[pc.stream].Get();
                    if (pc.dst == nullptr || ssrc == nullptr) { continue; }
                    mgpu::fg::fr_detail::dred_marker(g_dma_list[cs].Get(),
                                                     (pc.stream == 0) ? 0x1003ull : 0x1004ull);
                    g_dma_list[cs]->CopyBufferRegion(pc.dst, 0, ssrc, 0, pc.bytes);
                }
                dma_ok = SUCCEEDED(g_dma_list[cs]->Close());
            }
            if (dma_ok) {
                g_dma_q->Wait(g_copy_done.Get(), g_copy_done_val);
                ID3D12CommandList* dl[1] = { g_dma_list[cs].Get() };
                g_dma_q->ExecuteCommandLists(1, dl);
                (void)g_dma_q->Signal(g_dma_done.Get(), ++g_dma_done_value);
                g_dma_slot_val[cs] = g_dma_done_value;   // ★ P1：本环槽 DMA 记账
                sig_q = g_dma_q.Get();   // 槽 fence 由拷贝引擎在拷贝完成后 signal
                used_dma = true;
                // 下一帧：stage 仍是 COPY_SOURCE、槽仍是 COPY_DEST（状态表已记好）
            } else {
                static bool told_dma = false;
                if (!told_dma) { told_dma = true; dbg("dma: copy submit FAILED - frame NOT published"); }
                ++g_m.fail_dma;
                dma_abort = true;   // 槽没填上 => 禁止发布
            }
        }
        stage::clear_pending();
        if (dma_abort) {
            // 槽没有被填上：把本帧降级为"无数据帧"（published=0 => 消费端不会解它）。
            published_val = 0ull;
            sig_q = nullptr;
            g_pending.valid = false;
        }
        if (colour_fail) {
            published_val = 0ull;
            sig_q = nullptr;
            sig_f = nullptr;
            g_pending.valid = false;
        }
        if (use_pool) {
            // 通知消费者：该池的 MV/Depth 已填到 g_seq（消费者等槽 fence 后才用）
            g_c->pool_filled_seq[pidx] = g_seq;
            g_c->pool_last_seq = g_seq;
        }
        // ★ 2026-12-22：post-present 颜色挂起（此时 DMA/MVDP 实际使用的完成 fence/value 已确定）
        if (defer_col) {
            // ★ packet/fr：MV/DP 已在 game_q（Present 前）执行并 signal 了 g_copy_done；
            //   post 颜色改在 g_copyq 执行（与游戏下一帧渲染并发），执行后 g_copyq Wait 该
            //   fence，再 signal 槽 fence（consumer 仍只在 MVDP+颜色都完成时可见）。
            //   raw：MVDP 在 g_copyq（或 DMA），post 颜色在 game_q，执行后等对应完成 fence。
            ID3D12CommandQueue* post_q = pkt_mode ? g_copyq.Get() : game_q;
            ID3D12Fence* wf = nullptr;
            uint64_t wv = 0ull;
            if (used_dma && g_dma_done != nullptr) {
                wf = g_dma_done.Get(); wv = g_dma_done_value;
            } else if (g_copy_done != nullptr) {
                wf = g_copy_done.Get(); wv = g_copy_done_val;
            }
            mgpu::fg::xm::tx::colour_post_pending_set(
                col_cl, post_q, g_slot[slot].fence.Get(), published_val, wf, wv);
            sig_q = nullptr;
            sig_f = nullptr;
        }
    } else {
        ++g_m.skip_meta_only;
        stage::clear_pending();   // ★ 2026-12-19：meta-only 分支不清 pending 会让拷贝名单泄漏
        static bool told = false;
        if (!told) { told = true; dbg("present: copy mode 0 (metadata only, NO GPU work)"); }
    }
    return true;
}

}  // namespace xm_streams
#endif  // _WIN32
