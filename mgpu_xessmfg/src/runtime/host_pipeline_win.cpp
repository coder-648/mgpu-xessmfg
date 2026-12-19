// ============================================================================
//  mgpu_xessmfg / runtime / host_pipeline_win.cpp
//
//  **输入面**：stage_capture（窗口重采纳 / xm 环 acquire / drain_game / 测试图节拍）
//  + stage_prepare（双槽 allocator / convert / MV 上采样 / HUDless / UI patch）
//  + worker_loop（R3：capture+prepare 在 worker 线程）。
//
//  所有权：prep_alloc/prep_list 只在这里用；alloc/list（呈现侧）一概不碰。
//  交付：只通过 PrepSlot（深度 1 交接）把"准备好的一帧"交给呈现侧。
// ============================================================================
// ★★ 2026-12-12 对齐 lock_frame 的纯逻辑配对核（mgpu_pair::find_exact）
#include "mgpu/transport/pair_core.h"
#include "mgpu/runtime/host_ctx.h"
#include "mgpu/runtime/dataset_dump.h"
#include "mgpu/runtime/colour_source.h"   // ★ 2026-12-16 颜色流协议（stream）
#include "mgpu/runtime/perf_stage.h"   // 55 §4：perf_stage.csv（GPU 分段导出）
#include "mgpu/runtime/pair_rate.h"   // MissGate：miss 按"每个新颜色一次"计
#include "mgpu/fg/fr_codec_bridge_win.h"   // X1b: fr_decode_ui_final
#include "mgpu/runtime/own_presenter_win.h"   // ★ 2026-12-15: own_presenter_wants_hudless
#include "mgpu/transport/shared_fence_wait.h"   // ★ 2026-12-19 P0：共享跨卡 fence 不用 GetCompletedValue

namespace mgpu::host {

// 2026-12-13（51 §7）：同一个颜色帧最多记一次 miss（忙轮询不再放大分母）。
static mgpu::fg::MissGate s_miss_gate{};

// ----------------------------------------------------------------------------
//  stage_capture_packet —— ★ 2026-12-18：packet 颜色来源（stream）专用输入路径。
//    颜色=MV=DP=UI 在同一个环 publication（同槽同 fence）：取一个 publication 就是
//    “组批所需的全部输入”，不需要 WGC 重复守卫 / marker 配对协议 / pub_stall。
//    WGC 路径完全不走这里（两者互不干扰）。
// ----------------------------------------------------------------------------
static StageResult stage_capture_packet(LoopState& lc) {
    HostCtx& h = lc.h;
    if (h.colour_source == nullptr) { return StageResult::Skip; }
    // 窗口失效重采纳（与 WGC 路径同语义；重绑定由 source 自己处理）
    if (h.game != nullptr && IsWindow(h.game) == FALSE) {
        static int gone_ticks_p = 0;
        HWND ng = find_game_window(lc.game_exe);
        if (ng != nullptr) {
            std::printf("[host] game window re-adopt -> %p\n", static_cast<void*>(ng));
            h.game = ng;
            DWORD gpid = 0u; (void)GetWindowThreadProcessId(ng, &gpid); h.game_pid = gpid;
            fwd::target = ng;
            h.colour_source->on_window_reacquire(h);
            gone_ticks_p = 0;
        } else if (++gone_ticks_p < 320) {
            Sleep(16); return StageResult::Skip;
        } else {
            std::printf("[host] game window gone -> exit\n");
            return StageResult::Quit;
        }
    }
    const bool wg_fg1x = h.pf_fg1x() || h.ring.unsupported();
    if (!h.colour_source->acquire(h)) {
        ++h.idle_ticks;
        // 120ms 无 publication -> 1X（与 WGC ring starve 同口径）
        if (!wg_fg1x && !h.mv_starve1x) {
            const uint64_t nowsr = GetTickCount64();
            if (h.mv_starve_run == 0u) { h.mv_starve_t0_ms = nowsr; }
            ++h.mv_starve_run;
            if (nowsr - h.mv_starve_t0_ms >= 120ull) {
                h.mv_starve1x = true;
                h.fg1x_k = h.fg_k;
                (void)h.fg.set_enabled(false);
                std::printf("[host] stream starve -> 1X colour, interp KEPT at k=%d\n", h.fg1x_k);
            }
        }
        { const double ti = now_ms(); Sleep(0);
          h.loop_sum_idle += (now_ms() - ti); ++h.loop_idle_n; }
        return StageResult::Skip;
    }
    h.mv_starve_run = 0;
    // packet：槽号即帧身份（颜色与 MV/DP 同槽同 fence）——无 marker、无配对协议
    h.frame_colour_only = h.colour_source->packet_colour_only();
    const uint32_t slot = h.colour_source->packet_slot();
    const uint64_t seq  = h.colour_source->packet_seq();
    h.mv_slot = slot;
    h.mv_seq  = seq;
    h.pair_last_seq = seq;
    h.pair_last_fid = h.cap_fid;
    h.pair_last_seq12 = static_cast<uint32_t>(seq & 0xFFFu);
    h.pair_last_was_exact = true;
    h.pair_last_good_slot = static_cast<int>(slot);
    h.pair_last_good_seq = seq;
    h.n_pair_hit++; h.n_pair_hit_total++;
    ++h.n_pair_seq1;   // packet 模式天然 seq1（同一槽=帧），保持 [pair2] strict 可观测性
    ++h.n_acq;
    { double dt_ms = 0.0; if (h.colour_source->packet_in_dt(&dt_ms)) { h.pf_in_dt_ms = dt_ms; } }
    if (h.mv_starve1x) {
        h.mv_starve1x = false;
        (void)h.fg.set_enabled(true);
        const uint32_t cfgk = (h.fg_k > 1) ? static_cast<uint32_t>(h.fg_k) : 1u;
        const uint32_t wask = (h.fg1x_k > 1) ? static_cast<uint32_t>(h.fg1x_k) : 1u;
        const bool need_int = (cfgk != wask);
        if (need_int) { (void)h.fg.set_interp(cfgk > 1u ? (cfgk - 1u) : 0u); }
        std::printf("[host] stream resumed -> FG on (k=%u interp_changed=%d)\n",
                    cfgk, need_int ? 1 : 0);
    }
    return StageResult::Ok;
}

// ----------------------------------------------------------------------------
//  ★ 2026-12-19 P1（借 lock_frame prefetch_publications / --pub-fifo）：
//    copy-on-publication 预取。不等“下一槽猜测”：扫 producer 环里真实新发布的槽
//    （frame_key > pair_last_seq），取最旧的新 publication；fence 已就绪后，在 q_prep 上
//    GPU Wait(fwd, published) + 解码到该槽 local（keyed 精确 pf_seq），在等 WGC 颜色的窗口里
//    与捕获并行跑完。命中条件仍是 pf_slot+pf_seq==mv_slot+mv_seq（绝不复用旧槽）。
//  codec 流用专用 pf_alloc/pf_list（COMPUTE 队列，q_prep 是 COMPUTE，不能放 DIRECT/COPY）。
// ----------------------------------------------------------------------------
static void try_prefetch_new_publication(HostCtx& h) {
    if (!h.mv_on || !h.prefetch_on || h.pf_valid || h.pf_up2) { return; }
    if (!(h.ring.stream_codec(mgpu::fg::xm::kStreamMv) ||
          h.ring.stream_codec(mgpu::fg::xm::kStreamDepth))) { return; }
    const uint32_t ns = h.ring.slots();
    if (ns < 2u || h.q_prep == nullptr || h.prep_fence == nullptr) { return; }
    uint32_t best_slot = 0u;
    uint64_t best_key = ~0ull;
    mgpu::fg::xm::XmFrameShared best_fm{};
    bool found = false;
    for (uint32_t s = 0; s < ns; ++s) {
        mgpu::fg::xm::XmFrameShared fm{};
        if (!h.ring.frame_meta(s, &fm)) { continue; }
        if (fm.published == 0ull || fm.frame_key == 0ull) { continue; }
        if (fm.frame_key <= h.pair_last_seq) { continue; }
        if (fm.frame_key < best_key) {
            best_key = fm.frame_key; best_slot = s; best_fm = fm; found = true;
        }
    }
    if (!found) { return; }
    // 二次读回 metadata，防 producer 同时覆写同一槽造成 key/published 撕裂
    mgpu::fg::xm::XmFrameShared fm2{};
    if (!h.ring.frame_meta(best_slot, &fm2) ||
        fm2.frame_key != best_fm.frame_key || fm2.published != best_fm.published) {
        return;
    }
    ID3D12Fence* f = h.ring.fence(best_slot);
    // 先确认这一次 publication 已 signal 完成（不把未来 fence 值排进 GPU 队列）
    if (f != nullptr && !mgpu::fg::shared_fence_completed(f, best_fm.published)) { return; }
    if (h.pf_alloc == nullptr) {
        if (h.dev == nullptr ||
            FAILED(h.dev->CreateCommandAllocator(D3D12_COMMAND_LIST_TYPE_COMPUTE,
                                                 IID_PPV_ARGS(&h.pf_alloc)))) { return; }
    }
    if (h.pf_list == nullptr) {
        if (FAILED(h.dev->CreateCommandList(0, D3D12_COMMAND_LIST_TYPE_COMPUTE,
                                            h.pf_alloc.Get(), nullptr,
                                            IID_PPV_ARGS(&h.pf_list)))) { return; }
        (void)h.pf_list->Close();
    }
    // 上一次预取还没跑完则本次跳过（下次 stage_capture 再试），不阻塞 capture
    if (h.pf_fence_val != 0ull &&
        h.prep_fence->GetCompletedValue() < h.pf_fence_val) { return; }
    if (FAILED(h.pf_alloc->Reset())) { return; }
    if (FAILED(h.pf_list->Reset(h.pf_alloc.Get(), nullptr))) { return; }
    ID3D12GraphicsCommandList* cl = h.pf_list.Get();
    const bool ok = h.ring.copy_to_local(best_slot, cl, best_slot);
    (void)cl->Close();
    if (!ok) { return; }
    mgpu::fg::shared_fence_queue_wait(h.q_prep.Get(), f, best_fm.published);
    ID3D12CommandList* ls[1] = { cl };
    h.q_prep->ExecuteCommandLists(1, ls);
    ++h.prep_val;
    (void)h.q_prep->Signal(h.prep_fence.Get(), h.prep_val);
    h.pf_fence_val = h.prep_val;
    h.pf_valid = true;
    h.pf_up2   = true;
    h.pf_slot  = best_slot;
    h.pf_seq   = best_fm.frame_key;
    h.pf_pool  = 0u;
    static const bool s_pfdbg = [] {
        const char* e = std::getenv("MGPU_PF_DEBUG");
        return e != nullptr && e[0] == '1';
    }();
    if (s_pfdbg) {
        std::printf("[pfdbg] early slot=%u key=%llu fid=%llu pub=%llu last_seq=%llu\n",
                    best_slot,
                    static_cast<unsigned long long>(best_fm.frame_key),
                    static_cast<unsigned long long>(best_fm.frame_id),
                    static_cast<unsigned long long>(best_fm.published),
                    static_cast<unsigned long long>(h.pair_last_seq));
        std::fflush(stdout);
    }
}

// ----------------------------------------------------------------------------
//  stage_capture —— 输入面：窗口重采纳 + xm 环 acquire/starve + drain_game + 测试图节拍
//    §6.4-3 acquire 失败 Sleep(1) 轮询、60 次切 1X；§6.4-4 drain 最多 4 帧只留最新；
//    §6.4-12 1X/mv_starve1x 不进 prep、不进队列（由 stage_capture 的 Skip 体现）。
// ----------------------------------------------------------------------------
StageResult stage_capture(LoopState& lc) {
    HostCtx& h = lc.h;
    // ★ 2026-12-18：按颜色来源实现分派 —— packet(stream) 走独立路径；WGC 保持原路径。
    if (h.colour_source != nullptr && h.colour_source->packet_paired()) {
        return stage_capture_packet(lc);
    }
    // ★ 2026-12-19 P1：在等 WGC 颜色/配对之前，先把刚发布的新 MV/DP 解到 local（GPU 等待）
    try_prefetch_new_publication(h);
    // ★ 2026-12-19：lane 模式下先取新颜色、再配对，且本轮末尾不再 drain 下一帧颜色，
    //   保证 stage_prepare 使用的颜色与配对得到的 MV/DP 是同一帧（避免 lane 预取使
    //   “颜色 F+1 + MV/DP F”错一帧 → 残影）。非 lane 路径保持原顺序。
    static const bool s_wgc_lane = [] {
        const char* e = std::getenv("MGPU_WGC_LANE");
        return (e != nullptr) && (e[0] == '1');
    }();
    const bool lane_mode = s_wgc_lane && h.game_mode && h.colour_source != nullptr;
    if (lane_mode && (h.cap_fid == 0u || h.cap_fid == h.pair_last_fid)) {
        const double tl0 = now_ms();
        const bool got_pre = drain_game(h);
        h.loop_sum_drain += (now_ms() - tl0);
        if (!got_pre) { return StageResult::Skip; }
    }
    double& next = lc.next;
    const double period = lc.period;
    const bool trace_on = lc.trace_on;
    const wchar_t* game_exe = lc.game_exe;
    // R3（§6.3.2 第 3 项）：k / fg1x 由主线程发布成**一个原子字**，这里只读一次。
    //   未开 MGPU_PF_THREAD 时 pf_k()/pf_fg1x() 直接读 HostCtx ⇒ 逐字节等价于重构前。
    const uint32_t wg_k    = h.pf_k();
    // ★ 2026-12-15：重复守卫已经 drain_game() 拿到新颜色后，后面不能再 drain 一次——
    //   第二次拿不到帧会在 drain_game 内部重试 3×Sleep(1)（~3ms/帧）且 drainfail 每帧 +1
    //   （44s 实测 acq=599/drainfail=598、dr 5.4ms 就是它）。记录 pre_drained_col。
    bool pre_drained_col = false;
    // 诊断（MGPU_DRAIN_TRACE=1）：打印每轮 drain/配对的顺序，定位 drainfail 来源
    static const bool s_dtr = [] {
        const char* e = std::getenv("MGPU_DRAIN_TRACE");
        return e != nullptr && e[0] == '1';
    }();
    static int s_dtr_n = 0;
    auto dtr = [&](const char* tag, unsigned a, unsigned b, long long c) {
        if (s_dtr && s_dtr_n < 400) {
            ++s_dtr_n;
            std::printf("[dtr] %s a=%u b=%u c=%lld\n", tag, a, b, c);
            std::fflush(stdout);
        }
    };
    // ★ 2026-12-11（对齐 lock_frame `lp.duplicate`）：同一帧身份被 WGC **重复交付**
    //   （菜单/暂停/游戏不刷新）时不要当成新帧 Present —— 那会让"颜色"和 MV 的配对
    //   整体错位一拍，正是重影的来源之一。lock_frame 的做法就是直接丢这一帧。
    if (!h.fg1x.load(std::memory_order_relaxed) &&
        h.mv_on && h.cap_fid != 0u && h.cap_fid == h.pair_last_fid &&
        h.pair_last_fid != 0u) {
        // ★★ 2026-12-14（marker 启用后暴露的活锁）：cap_fid 只在 drain_game() 里更新，
        //   原来在这里**不 drain 就直接 Skip** ⇒ marker 解出 fid 后每轮都看到同一个
        //   cap_fid，永远 Skip、不再 Present（实测 24 帧后彻底停住）。先 drain 再判重：
        //   · 拿到新颜色（新 fid）→ 继续走配对；
        //   · 仍是同一 fid（面板 120Hz 重复交付 / 无新帧）→ 才 Skip。
        const double td0 = now_ms();
        dtr("guard_in", h.cap_fid, h.pair_last_fid, 0);
        const bool gc = drain_game(h);
        if (gc) { h.col_pre_drained = true; }
        dtr("guard_gc", h.cap_fid, h.pair_last_fid, gc ? 1 : 0);
        h.loop_sum_drain += (now_ms() - td0);
        pre_drained_col = gc;   // 已经 drain 过：后面不再 drain 第二次（且不算 drainfail）
        if (h.cap_fid != 0u && h.cap_fid == h.pair_last_fid && h.pair_last_fid != 0u) {
            // v2（lock_frame 语义）：producer 已前进时让这张旧颜色走 miss/reanchor，
            // 不能在这里永久丢弃（否则消费者会卡在旧 seq）。
            const bool v2_stale_pass = (h.pair_proto_id == mgpu_pair_proto::kPairProtoV2) &&
                                       (h.ring.published() > h.pair_last_seq);
            if (!v2_stale_pass) {
                ++h.n_pair_dup;
                dtr("guard_skip", h.cap_fid, h.pair_last_fid, 0);
                return StageResult::Skip;
            }
        }
    }
    // v4 canonical（13 §13.8）：会话不是"100% 码流 + patch"形态 -> 停在 1X（不 tag/不插帧）。
    const bool     wg_fg1x = h.pf_fg1x() || h.ring.unsupported();

    if (h.game != nullptr && IsWindow(h.game) == FALSE) {
        // 菜单/加载/窗口重建 -> 句柄瞬时失效：重找窗口容忍，别直接退出。
        static int gone_ticks = 0;
        HWND ng = find_game_window(game_exe);
        if (ng != nullptr) {
            std::printf("[host] game window re-adopt -> %p\n", static_cast<void*>(ng));
            h.game = ng;
            DWORD gpid = 0u; (void)GetWindowThreadProcessId(ng, &gpid); h.game_pid = gpid;
            fwd::target = ng;
            if (h.game_mode && h.colour_source != nullptr) {
                h.colour_source->on_window_reacquire(h);
            }
            gone_ticks = 0;
        } else if (++gone_ticks < 320) {
            Sleep(16); return StageResult::Skip;  // 最多等 ~5s
        } else {
            std::printf("[host] game window gone -> exit\n");
            return StageResult::Quit;
        }
    }
    // P2b：真 MV 要按 FIFO 从 xm 环取下一帧。
    //   ★ 1X/菜单（fg1x）时生产者停发 MV/Depth —— 跳过环路、直接呈现颜色。
    //   ★★ 生产者停发但 fg_enabled 仍=1（CP2077 菜单实测）时：**不能 continue 冻结**，
    //      累计失败到阈值就切"颜色直通"(mv_starve1x)，把 WGC 的实时画面(菜单)呈现出来，
    //      生产者恢复后自动回 FG。
    // 33-A：present 只按"有新内容"节流（新 MV 或新颜色），不再无脑每 loop 重复陈旧颜色。
    //   否则 k=1 / mv_starve1x 直通时 present 循环每个 iteration 都 present（按 CPU 循环速率
    //   ~100+/s 重复同一张颜色）→ 起飞阶段 over-present（面板顶 116/120），切 MV 后又骤降出 80 谷。
    bool have_content = false;
    bool pub_stall = false;
    if (h.mv_on && wg_k > 1 && !wg_fg1x) {
        uint32_t fid_mv = 0;
        // ★ 节拍（对齐 lock_frame 的 `TryGetNextFrame` 语义）：**等一个新的 publication**。
        //   WGC 是按**面板速率（120Hz）重复交付同一帧颜色**的，所以"有新颜色"不能当节拍：
        //   那会让同一 publication 被消费 k 次 ⇒ 每批 Present k 次 ⇒ 往 120Hz 面板灌
        //   ~k×120 帧 ⇒ 抖动/重影/闪烁/掉帧。这里以**生产者的发布**为节拍。
        const bool pub_paced = (h.pair_proto != nullptr)
                                   ? h.pair_proto->publication_paced()
                                   : (h.pair_proto_id == mgpu_pair_proto::kPairProtoV1);
        if (pub_paced && h.pair_last_seq != 0ull && h.ring.published() <= h.pair_last_seq) {
            // ★★ 2026-12-14（真机"打开菜单画面卡死"的根因）：
            //   生产者停发（菜单/暂停/切场景/DLSS-FG 被关）时 published 永不前进，
            //   原来这里**无条件 Skip** ⇒ worker 永远不填队列 ⇒ 主线程阻塞在
            //   pf_q.take()（看门狗打出 `[wd] ... stage=pacing`）⇒ 自绘覆盖层停在
            //   最后一帧、把游戏菜单整块挡住 = 看起来"画面卡死"。
            //   ⇒ 只等 ~60 个循环（≈60-120ms）；超时后切 1X 颜色直通，让 WGC 的
            //      实时画面（菜单）继续 Present；生产者恢复后自动回 FG。
            // ★ 2026-12-16：改用**时长**阈值（≥120ms），与 ring starve 同口径。
            //   原来 60 次循环 × Sleep(1)：Windows 默认定时器粒度 ~15.6ms 时单次
            //   Sleep(1) 实际睡 ~15.6ms ⇒ 60 次 ≈ 0.94–1.1s；真机开暂停菜单
            //   （生产端停发 pub=0）时 worker 空转这么久才切 1X，主线程卡在
            //   pf_q.take() ⇒ [own] take max=1060–1145ms（用户看到菜单卡 1s+）。
            {
                const uint64_t nowsr = GetTickCount64();
                if (h.pub_stall_run == 0u) { h.pub_stall_t0_ms = nowsr; }
                ++h.pub_stall_run;
                if (nowsr - h.pub_stall_t0_ms < 120ull) {
                    { const double ti = now_ms(); Sleep(0);
                      h.loop_sum_idle += (now_ms() - ti); ++h.loop_idle_n; }
                    return StageResult::Skip;
                }
            }
            pub_stall = true;
            if (!h.mv_starve1x) {
                h.mv_starve1x = true;
                // ★ 1X **只关 enabled，不动 interp**（见 host_ctx.h / 47：改 count 会重建
                //   XeFG 资源，真机开关菜单冻 4–6 s，竞态时表现为卡死）。
                h.fg1x_k = h.fg_k;
                (void)h.fg.set_enabled(false);
                std::printf("[host] pub stall %llu -> 1X present colour (menu/paused), "
                            "interp KEPT at k=%d\n",
                            static_cast<unsigned long long>(h.ring.published()), h.fg1x_k);
                std::fflush(stdout);
            }
        } else if (h.pub_stall_run != 0u) {
            h.pub_stall_run = 0u;   // 有新 publication：退出停发状态（下面会恢复 FG）
            h.pub_stall_t0_ms = 0u;
        }
        // pub_stall：本迭代跳过配对/取帧（否则 dup/acquire 分支还会继续空转 Skip）
        if (!pub_stall) {
        // ★ 2026-12-11（**照 lock_frame 的配对规则**，110_pair_dump.inc:24-37）：
        //   取"**最新的、且时间戳不晚于这一帧颜色**"的 publication：
        //       dt = colour_ms - pub_ms,  要求 -2 <= dt <= 250,  取 dt 最小者。
        //   · 只允许 pub 在颜色之前（-2ms 容差）⇒ 永远不会拿"还没上屏的那一帧"的 MV；
        //   · 250ms 上限 ⇒ 生产者停发时不会配到很久以前的槽；
        //   · 时间域：生产者的 frames[].qpc_ms 与 WGC 的抓取时刻都是 GetTickCount64（ms）。
        //   配不上才退回 acquire_next（并计数，供 [pair] 行判断）。
        bool got = false;
        mgpu_pair_proto::PairDecision pd{};
        {
            const uint32_t nsl2 = (h.ring.slots() < mgpu::fg::xm::kMaxSlots)
                                      ? h.ring.slots() : mgpu::fg::xm::kMaxSlots;
            mgpu_pair::SlotView views[mgpu::fg::xm::kMaxSlots]{};
            uint64_t newest_key = h.ring.published();
            for (uint32_t sIdx = 0; sIdx < nsl2; ++sIdx) {
                mgpu::fg::xm::XmFrameShared fm{};
                if (!h.ring.frame_meta(sIdx, &fm)) { continue; }
                views[sIdx].frame_id     = fm.frame_id;
                views[sIdx].frame_qpc_ms = fm.qpc_ms;
                views[sIdx].published    = fm.published;
                views[sIdx].frame_key    = fm.frame_key;
                if (fm.frame_key > newest_key) { newest_key = fm.frame_key; }
            }
            mgpu_pair_proto::PairContext pc{};
            pc.pair_on          = h.pair_on;
            pc.marker_ok        = (h.cap_fid != 0u);
            pc.marker_seq12     = static_cast<uint32_t>(h.cap_fid & 0xFFFu);
            pc.marker_ms12      = static_cast<uint32_t>(h.cap_qpc_ms & 0xFFFu);
            pc.cap_fid          = h.cap_fid;
            pc.cap_qpc_ms       = h.cap_qpc_ms;
            pc.slots            = views;
            pc.nslots           = static_cast<int>(nsl2);
            pc.last_seq         = h.pair_last_seq;
            pc.last_seq12       = h.pair_last_seq12;
            pc.last_was_exact   = h.pair_last_was_exact;
            pc.producer_newest  = newest_key;
            pc.have_last_slot   = (h.pair_last_good_slot >= 0 &&
                                   h.pair_last_good_slot < static_cast<int>(nsl2));
            pc.last_slot        = h.pair_last_good_slot;
            pc.last_slot_seq    = h.pair_last_good_seq;
            h.cur_fallback_degraded = false;
            const mgpu_pair_proto::IPairProtocol* pp = (h.pair_proto != nullptr)
                ? h.pair_proto : &mgpu_pair_proto::protocol_v1();
            pd = pp->evaluate(pc, h.pair_proto_flags);
            // 诊断：MGPU_PAIR_TEST_DEGRADE_EVERY=N 每 N 帧强制走一次降级路径（验证 OF fallback）。
            {
                static const int s_deg_every = []() {
                    const char* e = std::getenv("MGPU_PAIR_TEST_DEGRADE_EVERY");
                    return (e != nullptr) ? std::atoi(e) : 0;
                }();
                static uint64_t s_deg_n = 0ull;
                if (s_deg_every > 0 && pd.kind == mgpu_pair_proto::PairDecisionKind::Paired) {
                    ++s_deg_n;
                    if ((s_deg_n % static_cast<uint64_t>(s_deg_every)) == 0ull &&
                        pc.have_last_slot) {
                        pd.kind = mgpu_pair_proto::PairDecisionKind::FallbackLastSlot;
                        pd.slot = pc.last_slot;
                        pd.seq = pc.last_slot_seq;
                        pd.reanchor = false;
                        pd.reason = "test_degrade";
                    }
                }
            }
            if (pd.kind == mgpu_pair_proto::PairDecisionKind::Paired) {
                if (pd.gap) { ++h.n_pair_gap; } else { ++h.n_pair_seq1; }
                h.mv_slot = static_cast<uint32_t>(pd.slot);
                h.mv_seq  = pd.seq;
                h.pair_last_seq = pd.seq;
                h.pair_last_fid = h.cap_fid;
                h.pair_last_seq12 = pd.seq12;
                h.pair_last_was_exact = true;
                h.pair_last_good_slot = pd.slot;
                h.pair_last_good_seq  = pd.seq;
                if (h.pair_proto_id == mgpu_pair_proto::kPairProtoV2) {
                    h.pair_watermark_key = pd.seq;
                    h.ring.pair_update_watermark(pd.seq, pd.seq12, pd.ms12, false);
                }
                got = true;
                if (std::strcmp(pd.reason, "pair_ts") == 0) {
                    dtr("pair_ts", h.cap_fid, h.pair_last_fid, 0);
                }
                ++h.n_pair_hit; ++h.n_pair_hit_total;
            } else if (pd.kind == mgpu_pair_proto::PairDecisionKind::FallbackLastSlot) {
                // v2 DEGRADED：miss 但有 last verified 槽（lock_frame 风格）：
                // 当前颜色 + 上一个验证成功的 MV/Depth 维持输出（OF 下一步提供
                // 更新运动场）；不推进 pair_last_seq/水位为 verified，重锚仍然生效。
                ++h.n_pair_degraded;
                h.cur_fallback_degraded = true;
                h.pair_last_was_exact = false;
                h.pair_last_seq12 = pd.seq12;
                h.mv_slot = static_cast<uint32_t>(pd.slot);
                h.mv_seq  = pd.seq;
                h.pair_last_fid = h.cap_fid;
                if (h.pair_proto != nullptr && h.pair_proto->reanchor_on_miss() && pd.reanchor) {
                    ++h.n_pair_reanchor;
                    if (pd.reanchor_key != 0ull) {
                        h.pair_watermark_key = pd.reanchor_key;
                        h.ring.pair_update_watermark(pd.reanchor_key, pd.seq12, pd.ms12, true);
                    } else {
                        h.ring.pair_update_watermark(0ull, pd.seq12, pd.ms12, true);
                    }
                }
                got = true;
                ++h.n_pair_hit; ++h.n_pair_hit_total;
                static uint64_t s_deg_logged = 0ull;
                if (static_cast<uint64_t>(h.n_pair_degraded) - s_deg_logged >= 30ull) {
                    s_deg_logged = static_cast<uint64_t>(h.n_pair_degraded);
                    std::printf("[pair2] v2 degraded reason=%s -> reuse last slot=%d seq=%llu (n=%llu)\n",
                                pd.reason, pd.slot, static_cast<unsigned long long>(pd.seq),
                                static_cast<unsigned long long>(h.n_pair_degraded));
                    std::fflush(stdout);
                }
            } else if (pd.kind == mgpu_pair_proto::PairDecisionKind::Duplicate) {
                ++h.n_pair_dup;
                if (drain_game(h)) { h.col_pre_drained = true; }
                { const double ti = now_ms(); Sleep(1);
                  h.loop_sum_idle += (now_ms() - ti); ++h.loop_idle_n; }
                return StageResult::Skip;
            } else {
                h.pair_last_was_exact = false;
                if (h.pair_proto != nullptr && h.pair_proto->reanchor_on_miss() && pd.reanchor) {
                    ++h.n_pair_reanchor;
                    if (pd.reanchor_key != 0ull) {
                        h.pair_watermark_key = pd.reanchor_key;
                        h.ring.pair_update_watermark(pd.reanchor_key, pd.seq12, pd.ms12, true);
                    } else {
                        h.ring.pair_update_watermark(0ull, pd.seq12, pd.ms12, true);
                    }
                    static uint64_t s_ra_logged = 0ull;
                    if (static_cast<uint64_t>(h.n_pair_reanchor) - s_ra_logged >= 60ull) {
                        s_ra_logged = static_cast<uint64_t>(h.n_pair_reanchor);
                        std::printf("[pair2] v2 miss reason=%s fid=%u ms12=%u -> reanchor wm=%llu (n=%llu)\n",
                                    pd.reason, h.cap_fid, pd.ms12,
                                    static_cast<unsigned long long>(pd.reanchor_key),
                                    static_cast<unsigned long long>(h.n_pair_reanchor));
                        std::fflush(stdout);
                    }
                }
            }
        }
        // ★ 2026-12-13（51 §7）：miss 按"**每个新颜色帧最多一次**"计。
        //   这段在等下一帧时是忙轮询（~36µs/迭代），原来每个迭代都 +1：
        //   一次 GPU 挂起就能记出 1.3 万~2.7 万次 miss（实际只错 ~30 帧），
        //   把 cum 的分母彻底污染（k=3 那轮 rate 已回到 100%、cum 却停在 1.88%）。
        if (!got) {
            const bool have_pub  = (h.sync != nullptr && h.sync->pub_seq != 0ull);
            const bool connected = h.sreg.connected(h.sess_member);
            // 颜色身份：优先 marker 读到的 frame_id；无 marker 时用抓取时间戳。
            const uint64_t colour_id = (h.cap_fid != 0u)
                ? static_cast<uint64_t>(h.cap_fid)
                : h.cap_qpc_ms;
            // 环里 publication 的 frame_id 范围：cap_fid 比最老的还老 ⇒ **陈旧交付**；
            // 比最新的还新 ⇒ **生产者还没发**（正常等待，下一拍就能配上）。两者都不是配对失败。
            uint64_t min_fid = ~0ull;
            uint64_t max_fid = 0ull;
            {
                const uint32_t nsl = h.ring.slots();
                for (uint32_t sIdx = 0; sIdx < nsl; ++sIdx) {
                    mgpu::fg::xm::XmFrameShared fm{};
                    if (!h.ring.frame_meta(sIdx, &fm)) { continue; }
                    if (fm.frame_id == 0ull) { continue; }
                    if (fm.frame_id < min_fid) { min_fid = fm.frame_id; }
                    if (fm.frame_id > max_fid) { max_fid = fm.frame_id; }
                }
            }
            const bool stale = (h.cap_fid != 0u) && (min_fid != ~0ull) &&
                               (static_cast<uint64_t>(h.cap_fid) < min_fid);
            const bool not_yet = (h.cap_fid != 0u) && (max_fid != 0ull) &&
                                 (static_cast<uint64_t>(h.cap_fid) > max_fid);
            if (have_pub && connected && s_miss_gate.allow(colour_id)) {
              if (stale) {
                ++h.n_pair_stale;
              } else if (not_yet) {
                ++h.n_pair_notyet;      // 正常等待：生产者还没发布这一帧
              } else {
                ++h.n_pair_miss; ++h.n_pair_miss_total;
                // 一次性诊断（前 40 次）：把"配不上"的三类原因分开。
                //   ① 没有任何槽的 seq12 == cap_fid&0xFFF  → marker/序号对不上；
                //   ② 有同 seq12 但 ms12 距离 > 120        → 时钟窗超了（挂起/掉帧）；
                //   ③ published <= pair_last_seq           → 这一帧已经消费过。
                static uint32_t s_diag_n = 0u;
                if (s_diag_n < 40u) {
                    ++s_diag_n;
                    const uint32_t seq12 = static_cast<uint32_t>(h.cap_fid & 0xFFFu);
                    const uint32_t ms12  = static_cast<uint32_t>(h.cap_qpc_ms & 0xFFFu);
                    int      same_seq = -1;
                    uint32_t best_ms  = 0xFFFFFFFFu;
                    uint64_t best_pub = 0ull;
                    const uint32_t nsl = h.ring.slots();
                    for (uint32_t sIdx = 0; sIdx < nsl; ++sIdx) {
                        mgpu::fg::xm::XmFrameShared fm{};
                        if (!h.ring.frame_meta(sIdx, &fm)) { continue; }
                        if (fm.frame_id == 0ull) { continue; }
                        if (static_cast<uint32_t>(fm.frame_id & 0xFFFu) != seq12) { continue; }
                        const uint32_t d = static_cast<uint32_t>(
                            mgpu_pair::ms12_distance(mgpu_pair::ms12_of(fm.qpc_ms), ms12));
                        if (d < best_ms) { best_ms = d; same_seq = static_cast<int>(sIdx); }
                        if (fm.frame_key > best_pub) { best_pub = fm.frame_key; }
                    }
                    const char* why = (same_seq < 0) ? "no_seq12"
                                    : (best_ms > 120u) ? "ms_win"
                                    : (best_pub <= h.pair_last_seq) ? "consumed"
                                                                    : "ambiguous";
                    std::printf("[pair] miss#%u why=%s fid=%u ms12=%u slot=%d d_ms=%u "
                                "pub=%llu last_seq=%llu nsl=%u\n",
                                s_diag_n, why, h.cap_fid, ms12, same_seq,
                                (same_seq < 0) ? 0u : best_ms,
                                static_cast<unsigned long long>(best_pub),
                                static_cast<unsigned long long>(h.pair_last_seq), nsl);
                }
              }   // else (!stale)
            }
        }
        // ★ 2026-12-11：配对成功也要走"取到新输入"的路径（原来只在 acquire_next 成功
        //   分支里清理 mv_starve1x ⇒ 启动时饿一下就会**永久停在 1X**，屏上表现为
        //   "FG 没了、帧率等于原生"，库的 present 同时返回 -4（缺 MV/Depth tag））。
        bool have_input = false;
        if (got) {
            have_input = true;
            h.pair_wait_run = 0u;
        } else if (h.cap_fid != 0u) {
            // ★ v2（WGC-anchor）：miss 不在这里等 MV（不拖移节拍）：本帧颜色丢弃，重锚已在上面写回，直接换下一张 WGC 帧。
            if (h.pair_proto != nullptr && h.pair_proto->miss_wait_iterations() == 0u) {
                ++h.n_pair_miss_v2;
                h.pair_last_fid = h.cap_fid;
                if (drain_game(h)) { h.col_pre_drained = true; }
                { const double ti = now_ms(); Sleep(1);
                  h.loop_sum_idle += (now_ms() - ti); ++h.loop_idle_n; }
                return StageResult::Skip;
            }
            // ★ 2026-12-16（颜色可能比 MV/Depth 发布快/慢 1 帧）：marker 配对失败时**绝不 acquire_next
            //   拿别的槽硬配**（那会拿 N+1 颜色配 N 的 MV → 重影/残影，且旧指标看不见）。
            //   在 ~20–40ms 内等这个 marker 对应的 publication 出现；仍没有就丢弃该颜色（不计错配呈现）。
            if (++h.pair_wait_run <= 400u) {
                { const double ti = now_ms(); Sleep(0);
                  h.loop_sum_idle += (now_ms() - ti); ++h.loop_idle_n; }
                return StageResult::Skip;
            }
            ++h.n_pair_fallback;          // 等不到（超时）→ 记失败并丢弃该颜色
            h.pair_wait_run = 0u;
            h.pair_last_fid = h.cap_fid;
            return StageResult::Skip;
        } else if (h.pair_proto != nullptr && !h.pair_proto->allow_timestamp_fallback()) {
            // v2 强制 WGC 鞋点：颜色无 marker/未匹配 → 丢弃当前颜色，绝不 acquire_next 猜槽。
            ++h.n_pair_miss_v2;
            if (drain_game(h)) { h.col_pre_drained = true; }
            { const double ti = now_ms(); Sleep(1);
              h.loop_sum_idle += (now_ms() - ti); ++h.loop_idle_n; }
            return StageResult::Skip;
        } else {
            have_input = h.ring.acquire_next(h.mv_slot, h.mv_seq, fid_mv);
        }
        if (!have_input) {
            ++h.n_ring_starve;
            ack_advance(h, h.ring.published());
            ++h.idle_ticks;
            if (!h.mv_starve1x) {
                // ★ 2026-12-15：阈值改为**时长**（≥120ms）。原来 60 个 Sleep(0) 循环只有 ~2ms，
                //   生产端一次瞬时落后（或配对 miss）就会切 1X 颜色；WGC 实时颜色比刚呈现的
                //   插值帧旧 1–2 帧 ⇒ 屏上表现为"画面突然回放上一两帧"。瞬时落后应该只是
                //   不呈现（等下一个 publication），真正的停发（菜单/加载）才切 1X。
                const uint64_t nowsr = GetTickCount64();
                if (h.mv_starve_run == 0u) { h.mv_starve_t0_ms = nowsr; }
                ++h.mv_starve_run;
                if (nowsr - h.mv_starve_t0_ms >= 120ull) {
                    h.mv_starve1x = true;
                    // ★★ 2026-12-14（真机"开菜单冻 4–6 s / 卡死"的根因）：
                    //   1X **只关 enabled，不动 interp** —— SetNumInterpolatedFrames
                    //   会让 XeFG 重建资源（模型/描述符/历史），原来进菜单 set_interp(0)、
                    //   出菜单再 set_interp(k-1) ⇒ 每次开关菜单冻 4–6 s，与 present
                    //   竞态时直接卡死。OptiScaler 的 1X 也只调 SetEnabled。
                    h.fg1x_k = h.fg_k;
                    (void)h.fg.set_enabled(false);
                    std::printf("[host] ring starve -> 1X present colour (menu/loading), "
                                "interp KEPT at k=%d\n", h.fg1x_k);
                } else {
                    // ★ 2026-12-11：这里原来 `Sleep(1)`。供给被限帧器钉成 30.000 之后，
                    //   "等下一个 publication"就是关键路径上的最后一段余量（实测 take≈11ms）；
                    //   Sleep(1) 在 Windows 上可能睡 1~15ms ⇒ 一批就被推过格 ⇒ 丢批。
                    //   改成让出式轮询（不睡定时器），把方差压到微秒级。
                    { const double ti = now_ms(); Sleep(0);
                      h.loop_sum_idle += (now_ms() - ti); ++h.loop_idle_n; }
                    return StageResult::Skip;  // 阈值前短暂空转（约 60ms）
                }
            }
            // mv_starve1x：fall through 呈现颜色（present(sync) 自带节流）
        } else {
            h.mv_starve_run = 0;
            ++h.n_acq;   // 诊断：成功取到一帧（新输入）
            have_content = true;   // 有新 MV → 本 iteration 可以 present
            if (h.mv_starve1x) {
                h.mv_starve1x = false;
                (void)h.fg.set_enabled(true);
                // 只有目标 k 与"进 1X 时的 k"不同才改 interp（正常菜单开关 ⇒ 一次也不改）
                const uint32_t cfgk = (h.fg_k > 1) ? static_cast<uint32_t>(h.fg_k) : 1u;
                const uint32_t wask = (h.fg1x_k > 1) ? static_cast<uint32_t>(h.fg1x_k) : 1u;
                const bool need_int = (cfgk != wask);
                if (need_int) {
                    (void)h.fg.set_interp(cfgk > 1 ? (cfgk - 1u) : 0u);
                }
                std::printf("[host] ring resumed -> FG on (k=%u interp_changed=%d)\n",
                            cfgk, need_int ? 1 : 0);
            }
        }
        if (!h.mv_starve1x) {
        // 输入间隔：用**生产者时钟**（frame_qpc_us 差分）喂决策环
        {
            const double t_us = static_cast<double>(h.ring.frame_qpc_us(h.mv_slot));
            if (t_us > 0.0) {
                if (h.last_in_us > 0.0 && t_us > h.last_in_us) {
                    const double dt_ms = (t_us - h.last_in_us) / 1000.0;
                    // R3（§6.3.2 第 1 项）：**不在这里 push** —— h.iv_in 只允许呈现侧写，
                    //   采集侧写到 h.pf_in_dt_ms，随槽过河后由 present 推进环里。
                    h.pf_in_dt_ms = dt_ms;
                    // §5.1：**纯真实批间隔**（不做统计/EMA）——网格 = 这一批的真实时长 / k。
                    //   实测：内容 33~37fps 时中位/EMA 会滞后偏快 -> 拍频；真实值直通可消除。
                    //   2~120ms 之外视为 seek/hitch 异常，丢弃（保持上一个真实值）。
                    if (dt_ms >= 2.0 && dt_ms <= 120.0) {
                        h.meter_batch_us = dt_ms * 1000.0;
                        // trend：低频趋势(一阶低通 α=0.18) —— 跟输入速率慢趋势、滤掉逐帧抖动。
                        h.meter_trend_us = (h.meter_trend_us <= 0.0)
                            ? h.meter_batch_us
                            : (h.meter_trend_us + 0.40 * (h.meter_batch_us - h.meter_trend_us));
                    }
                }
                h.last_in_us = t_us;
            }
        }
        // producer 还没写完这个槽时不能读：但**绝不能把跨进程 fence 的未来值排进
        // GPU 队列** —— 生产者一旦掉到 Standalone 停发，这个值永远不会到达，
        // 整条 present 队列被挂死 1~2s ⇒ 驱动以 0x887A0001 移除设备（真机/本地都复现）。
        // 改成**有界 CPU 预等**（≤20ms）；等不到就把这一槽视为"没就绪"，
        // 让本批走 1X 直通（不计 mv 失败，只计 starve）。
        ID3D12Fence* sf = h.ring.fence(h.mv_slot);
        const uint64_t sfv = h.ring.fence_value(h.mv_slot);
        if (sf != nullptr && sfv != 0ull && !mgpu::fg::shared_fence_completed(sf, sfv)) {
            bool ready = false;
            // ★ 2026-12-19 P0（lock_frame 教训）：跨卡共享 fence 不用 GetCompletedValue；
            //   每次用新 event + SetEventOnCompletion 有界等待（3×20ms），确认后再读槽。
            for (int attempt = 0; attempt < 3 && !ready; ++attempt) {
                ready = mgpu::fg::shared_fence_wait(sf, sfv, 20u);
            }
            if (!ready) {
                // 槽没就绪：不排 GPU 等待，本批按"没有 MV"处理（颜色直通/1X）。
                // 这样 GPU 队列里永远只有一定能完成的提交。
                // ★ 2026-12-15：槽 fence 瞬时未就绪（生产端拷贝队列/跨卡传输偶发落后 >20ms）时，
                //   原来直接 `mv_starve1x = true` ⇒ 本批切 1X 呈现 WGC 实时颜色；那张颜色
                //   比刚呈现的插值帧旧 1–2 帧 ⇒ 观感就是"突然回放了一两帧"。
                //   ⇒ 先 Skip 重试（不呈现，保持上一帧在屏上）；连续 6 次（≈120ms）仍不就绪
                //   （生产端真的停发/菜单）才切 1X 颜色直通。
                ++h.sf_retry_run;
                static int told_sf = 0;
                if (told_sf < 3) { ++told_sf;
                    std::printf("[host] slot fence not ready (want=%llu) -> retry %u (skip)\n",
                                static_cast<unsigned long long>(sfv),
                                static_cast<unsigned>(h.sf_retry_run));
                    std::fflush(stdout);
                }
                if (h.sf_retry_run >= 6u) {
                    h.sf_retry_run = 0u;
                    h.mv_starve1x = true;
                    std::printf("[host] slot fence stalled (want=%llu) -> 1X present colour\n",
                                static_cast<unsigned long long>(sfv));
                    std::fflush(stdout);
                } else {
                    { const double ti = now_ms(); Sleep(0);
                      h.loop_sum_idle += (now_ms() - ti); ++h.loop_idle_n; }
                    return StageResult::Skip;
                }
            } else {
                h.sf_retry_run = 0u;
            }
        }
        }   // end if (!h.mv_starve1x)
        }   // end if (!pub_stall)
    }
    if (h.game_mode) {
        // ★ present 节奏由"是否有新内容"驱动：新 MV(acquire 成功) 或 新颜色(got_col)。
        //   k=1 / 菜单直通：只有新颜色才 present（按颜色到达率=游戏原生帧率，不再按 CPU 循环
        //   速率重复陈旧颜色 → 消 over-present）；FG：acquire 成功即有新 MV → present。
        const double tdrain = now_ms();
        // ★ 2026-12-15：本迭代若已在重复守卫/配对 dup 分支 drain 到新颜色（含上一迭代
        //   Skip 前 drain 的 `h.col_pre_drained`），主路径直接消费它，不再重复 drain_game
        //   （否则 1:1 取帧时每批都白等 3×Sleep(1) 重试 + drainfail++）。
        const bool had_col = pre_drained_col || h.col_pre_drained;
        dtr("main_in", h.cap_fid, h.pair_last_fid, had_col ? 1 : 0);
        bool got_col = had_col;
        if (had_col) {
            h.col_pre_drained = false;
        } else if (lane_mode) {
            // lane：颜色已在 stage_capture 开头取得并与本批 MV/DP 配对；这里绝不推进到下一帧
            got_col = true;
        } else {
            got_col = drain_game(h);
        }
        dtr("main_got", h.cap_fid, h.pair_last_fid, got_col ? 1 : 0);
        if (!pre_drained_col) { h.loop_sum_drain += (now_ms() - tdrain); }
        if (!got_col) { ++h.n_drain_fail; }
        if (got_col) { have_content = true; }
        if (!have_content) {
            ++h.idle_ticks;
            if (!h.mv_on && h.cap_frames == 0ull && (h.idle_ticks % 3000ull) == 1ull) {
                std::printf("[host] no frames from WGC yet - if the game is exclusive"
                            " fullscreen, switch it to borderless/windowed\n");
            }
            // ★★ 2026-12-13（**"卡住后切窗口才恢复"的根因**）：
            //   WGC 一旦不出帧（窗口被完全遮挡 / 切换桌面 / 驱动暂停合成），这里原本
            //   直接 `return Skip` ⇒ **完全不 Present**：
            //     · RTSS 读到 0（实测：Win+Alt 切出再切回就恢复 ⇒ DWM 重新合成让 WGC 出帧）；
            //     · 消费者不再推进 present，生产者 credit/心跳随之判"消费端不在"⇒ 停发
            //       ⇒ 双方互等，看起来就是"驱动超时/两边一起挂"。
            //   ⇒ 只要**已经呈现过至少一帧**，就继续按 vblank 重复呈现上一帧：
            //     呈现链保持活着、ack/credit 继续前进，WGC 一恢复就立刻接上真实新帧。
            //   （k=1 且从未抓到过帧时仍然 Skip —— 那说明游戏窗口根本没给内容。）
            if (h.frame > 0ull) {
                static bool s_told_rep = false;
                if (!s_told_rep) {
                    s_told_rep = true;
                    std::printf("[host] no new content -> repeat last frame "
                                "(keep present/credit alive)\n");
                    std::fflush(stdout);
                }
                ack_advance(h, h.ring.published());
                have_content = true;      // fall through：重复呈现上一帧
            } else {
                // ★★ 2026-12-13：完全没有内容时**每 1.5 s 说一次到底为什么**，
                //   不再静默冻结（RTSS=0 且无日志 = 最难查的现场）。
                static unsigned long long s_last_cry = 0ull;
                const unsigned long long nowc = GetTickCount64();
                if (nowc - s_last_cry > 1500ull) {
                    s_last_cry = nowc;
                    std::printf("[wgc] starved %.1fs (cap=%llu drain_fail=%llu ring_pub=%llu) "
                                "-> 源窗口不出帧：若被覆盖层完全遮挡，设 "
                                "MGPU_HOST_OVERLAY_INSET=8 露出边框\n",
                                static_cast<double>(h.idle_ticks) / 1000.0,
                                static_cast<unsigned long long>(h.cap_frames),
                                static_cast<unsigned long long>(h.n_drain_fail),
                                static_cast<unsigned long long>(h.ring.published()));
                    std::fflush(stdout);
                }
                { const double ti = now_ms(); Sleep(0);
                  h.loop_sum_idle += (now_ms() - ti); ++h.loop_idle_n; }
                return StageResult::Skip;
            }
        }
        if (trace_on) {
            std::printf("[trace] f=%llu drained cap=%llu idle=%llu\n",
                        static_cast<unsigned long long>(h.frame),
                        static_cast<unsigned long long>(h.cap_frames),
                        static_cast<unsigned long long>(h.idle_ticks));
        }
    } else {
        // 绝对时基：next 只按 period 前进，**不**用"睡醒时刻"重锚（否则超时会累加）。
        pace_until(next);
        const double t = now_ms();
        if (t - next > period) {
            // 落后超过一整拍（系统抢占/驱动抖动）：重锚一次，避免补帧 burst
            std::printf("[host] pacer: behind %.2fms -> re-anchor\n", t - next);
            next = t;
        }
        next += period;
    }
    return StageResult::Ok;      // 走到这里 = 本批有内容，继续 prepare/present
}

// ----------------------------------------------------------------------------
//  ★ 2026-12-19 MV/DP 验证采样（只在 MGPU_WGC_VERIFY_MVDP=1 时启用）：
//    在 prep_list 上把本批实际使用的 mvsrc/dpsrc 采样成 32x18 块（每块 8x8）copy 到
//    READBACK buffer；prep fence 完成后 Map 并写 wgc_verify_mvdp.csv。
// ----------------------------------------------------------------------------
// ★ 2026-12-19 MV/DP 验证采样（实现放在文件末尾，先声明）
bool verify_mvdp_record(HostCtx& h, ID3D12GraphicsCommandList* cl,
                        ID3D12Resource* mv, ID3D12Resource* dp);
void verify_mvdp_finish(HostCtx& h, uint64_t fence_val);

// ----------------------------------------------------------------------------
//  stage_prepare —— 准备面：双槽 allocator 复用等待 + prep 提交（convert/MV/HUDless）
//    §6.4-1 复用前等"两批前"的 prep_val-1；§6.4-5 sink A/B 交替 + q->Wait(f12,fv)；
//    §6.4-6 up2[flip&1] 双缓冲 + ready() 检查，失败必须 ack 并 skip 本帧。
// ----------------------------------------------------------------------------
StageResult stage_prepare(LoopState& lc) {
    HostCtx& h = lc.h;
    double& t_prep0 = lc.t_prep0;
    double& t_prep1 = lc.t_prep1;
    // R3（§6.3.2 第 3/5 项）：k/fg1x 读主线程发布的快照；up2 的奇偶由**本侧**按批推进
    //   （present 只读槽里的 up_idx，所以两边天然同一张缓冲，不依赖 h.flip）。
    const uint32_t wg_k    = h.pf_k();
    const bool     wg_fg1x = h.pf_fg1x() || h.ring.unsupported();
    const uint32_t up_idx  = h.pf_up & 3u;

    // ★ 路线 A / M3：把**上一真帧**的低延迟 sleep 放到这里（producer 等待点之后、
    //   提交之前）。上游把"真帧 Present 里那部分每次都会有的 hold"搬到游戏读取输入
    //   之前的 sleep 点，这样面板上的呈现时刻不变、而输入延迟变小。
    //   proven=false：这是宿主自有的回退点（不是游戏自己的 XeLL/Reflex sleep），
    //   上游明确支持；没有上游接管时这次调用是空操作。
    if (h.upstream_pacing) { mgpu::fg::mfg_pacing_host::sleep_before_input(h.latency_proven); }
    // 路线 A / S0：关键路径分段计时（本迭代的 prep CPU 提交 / 提交+tag / Present）
    t_prep0 = now_ms();
    t_prep1 = t_prep0;
    // ★ 后缓冲索引的读取搬到 stage_present（R0 时它在这里声明、却在呈现段用）：
    //   取的是"当前"后缓冲，两次调用之间没有 Present，值不变 —— 但所有权现在
    //   干净了（后缓冲/list 属于呈现侧，§3.2）。
    // ===== ① prep（COMPUTE 队列）：颜色 convert + MV/Depth 拷贝/上采样 =====
    //   搬到 prep 队列后，Present 那条 list 只剩 sink->后缓冲 + tag + Present，
    //   present 耗时不再被 ~7ms 的准备撑大（否则后续所有"是否阻塞"的结论都不干净）。
    bool mv_ok = true;
    bool hud_ok = false;      // R1：本帧是否真的产出了 hud.out（→ 呈现侧才 tag HUDLESS）
    if (h.game_mode || (h.mv_on && wg_k > 1)) {
        // 复用 prep allocator 前，确保两条前的 list 已跑完（双缓冲）
        if (h.prep_val >= 4ull && h.prep_fence != nullptr &&
            h.prep_fence->GetCompletedValue() < h.prep_val - 3ull) {
            const double t0 = now_ms();
            while (h.prep_fence->GetCompletedValue() < h.prep_val - 3ull &&
                   (now_ms() - t0) < 100.0) { Sleep(0); }
        }
        const uint32_t pi = h.prep_idx & 3u;
        h.prep_idx = (h.prep_idx + 1u) & 1u;
        host_stage("prep-alloc-reset");
        (void)h.prep_alloc[pi]->Reset();
        (void)h.prep_list[pi]->Reset(h.prep_alloc[pi].Get(), nullptr);
        if (!h.gt_prep.ready) {
            // 惰性初始化（host_init 里 prep 队列还没建）
            if (h.gt_prep.init(h.dev.Get(), h.q_prep.Get()) &&
                h.gt_pres.init(h.dev.Get(), h.queue.Get())) {
                std::printf("[host] gpu timer ready (freq=%llu)\n",
                            static_cast<unsigned long long>(h.gt_prep.freq));
            } else {
                std::printf("[host] gpu timer unavailable\n");
            }
            std::fflush(stdout);
        }
        h.gt_prep.begin_frame();
        h.gt_prep.stamp(h.prep_list[pi].Get());          // [0] 起点
        // ★ L4（2026-12-11）：sink 是单缓冲，上一批的 sink→scratch 拷贝必须先落地，
        //   否则这次 convert 会覆盖它。**GPU 侧等待**（不是原来那次 CPU 等待）：
        //   worker 从此没有同步点，这正是 lock_frame `--input-copy-queue` 的形状。
        if (h.copy_val_pending != 0ull && h.copy_fence != nullptr) {
            h.q_prep->Wait(h.copy_fence.Get(), h.copy_val_pending);
        }
        if (h.game_mode) {
            // ★ 2026-12-18：颜色来源准备（WGC: 空操作；stream: 槽 buffer -> bridge D3D12 纹理）
            if (h.colour_source != nullptr) {
                h.colour_source->prepare(h, h.prep_list[pi].Get());
            }
            h.colour.convert(h.prep_list[pi].Get(), h.q_prep.Get());
        }
        h.gt_prep.stamp(h.prep_list[pi].Get());          // [1] convert 之后
        if (h.mv_on && wg_k > 1 && !wg_fg1x && !h.mv_starve1x && !h.frame_colour_only) {
            // v3 §27.10：prefetch 命中就直接用 pool（拷贝已在上帧空窗里做完），
            //   否则走 copy_to_local（槽 -> 本地副本）。两者都再联合上采样到输出尺寸。
            // ★ L5（2026-12-11）：预取有两种形态 ——
            //   · `pf_up2`：码流路径，上一批已把**下一槽**解码(+上采样)进 up2 的另一格
            //     ⇒ 本批完全不做这一步（decode/up2 都已在 present 窗口里跑完）
            //   · `pf_pool`：纹理路径，拷进 pool（原逻辑）
            ID3D12Resource* mvsrc = nullptr;
            ID3D12Resource* dpsrc = nullptr;
            // 预取的槽猜错了（生产者换序/跳过）⇒ 作废，否则 `pf_valid` 会永久挡住下一次预取。
            if (h.pf_valid && (h.pf_slot != h.mv_slot || h.pf_seq != h.mv_seq)) {
                h.pf_valid = false;
                h.pf_up2   = false;
            }
            const bool hit_up2 = h.prefetch_on && h.pf_valid && h.pf_up2 &&
                                 h.pf_slot == h.mv_slot && h.pf_seq == h.mv_seq;
            if (hit_up2) {
                h.pf_valid = false;
                h.pf_up2 = false;                      // 只消费一次
                mv_ok = true;
            } else if (h.prefetch_on && h.pf_valid && h.pf_slot == h.mv_slot &&
                       h.pf_seq == h.mv_seq) {
                mvsrc = h.mv_pool[h.pf_pool].Get();
                dpsrc = h.dep_pool[h.pf_pool].Get();
                h.pf_valid = false;                    // 只消费一次
            } else {
                // ★ 2026-12-12 对齐 lock_frame：解码目标 = **本槽**的 local（不再是奇偶环）。
                mv_ok = h.ring.copy_to_local(h.mv_slot, h.prep_list[pi].Get(), h.mv_slot);
            }
            if (hit_up2 || mv_ok) {
                mvsrc = h.ring.mv_local_at(h.mv_slot);
                dpsrc = h.ring.depth_local_at(h.mv_slot);
            }
            // C-1：local 已是"传输尺寸"。★ 2026-12-12：**默认不再上采样**，把原生
            //   （可能更小的）MV/DP 直接交给 XeFG —— 对应 XeSS 的 fine/middle/coarse
            //   三档，4K 以上用 coarse 更快且观感无差（用户实测 Execute 成本明显下降）。
            //   `MGPU_MV_UPSCALE=1` 恢复旧的"放大回输出尺寸"行为。
            static const bool want_up = [] {
                const char* e = std::getenv("MGPU_MV_UPSCALE");
                return (e != nullptr) && (e[0] == '1');
            }();
            const bool need_up = want_up && (h.ssw != h.W || h.ssh != h.H);
            if (mv_ok && mvsrc != nullptr && dpsrc != nullptr && need_up) {
                h.up2[up_idx].record(h.prep_list[pi].Get(), mvsrc, h.ssw, h.ssh,
                                     dpsrc, h.ssw, h.ssh);
                mv_ok = h.up2[up_idx].ready();
                if (mv_ok) { mvsrc = h.up2[up_idx].mv(); dpsrc = h.up2[up_idx].dep(); }
            }
            if (mvsrc == nullptr || dpsrc == nullptr) { mv_ok = false; }
            if (mv_ok) {
                (void)verify_mvdp_record(h, h.prep_list[pi].Get(), mvsrc, dpsrc);
            }
            if (!mv_ok) {
        ++h.n_mv_fail;
                static int mvn = 0;
                if (mvn < 5) { ++mvn; std::printf("[host] MV/Depth copy+upscale failed -> skip frame\n"); }
            }
        }
        h.gt_prep.stamp(h.prep_list[pi].Get());          // [2] decode+up2 之后
        // HUDless 重建（v3 §27.8）：**在 prep 队列**上做（v3 的 A 侧），
        //   present 那条 list 只留 sink->后缓冲 + tag + Present。
        // ★ 2026-12-15：自持呈现 uiMode=NONE(1) 时 OwnPresenter 根本不消费 hudless
        //   （Execute 只在 uiMode=0/4 才传 hudless + uiComposition）⇒ 这条重建是纯浪费。
        //   真机 2077 实测 hud=2.0~5.5ms/批 显示卡 GPU，正好把 33.3ms 预算挤爆
        //   （exec 27~37ms + hud + copies ⇒ 掉 vblank）。这里按 presenter 的 uiMode 跳过。
        const bool own_wants_hud =
            (h.own_mode && h.own_presenter != nullptr)
                ? mgpu::host::own_presenter_wants_hudless(
                      static_cast<const mgpu::host::OwnPresenter*>(h.own_presenter))
                : true;
        if (own_wants_hud && h.tag_hudless && h.mv_on && wg_k > 1 && !wg_fg1x && !h.mv_starve1x &&
            !h.frame_colour_only &&
            h.hud.out != nullptr && h.ring.ui_valid(h.mv_slot) && h.colour.sink != nullptr) {
            ID3D12Resource* patch = h.ring.ui(h.mv_slot);
            if (patch != nullptr && h.ring.stream_codec(mgpu::fg::xm::kStreamUi)) {
                // ★ X1b：非 LUT 重建帧走“解码 + LUT 映射 + 重建”融合单 pass（共享槽 -> hud.out）
                static uint32_t s_ui_frame = 0u;
                static int s_ui_every = -1;
                if (s_ui_every < 0) {
                    int v = 4;
                    if (const char* e = std::getenv("MGPU_LUT_EVERY")) { v = std::atoi(e); }
                    s_ui_every = (v < 1) ? 1 : ((v > 8) ? 8 : v);
                }
                const bool ui_build = ((s_ui_frame++ % static_cast<uint32_t>(s_ui_every)) == 0u);
                if (!ui_build && h.lut.cur_lut_res() != nullptr &&
                    mgpu::fg::fr_decode_ui_final(h.prep_list[pi].Get(), h.dev.Get(), patch,
                                                 h.colour.sink.Get(), h.lut.cur_lut_res(),
                                                 h.hud.out.Get(), h.W, h.H)) {
                    hud_ok = true;
                    patch = nullptr;
                }
                if (patch != nullptr && !h.ui_local) {
                    D3D12_RESOURCE_DESC ud{};
                    ud.Dimension = D3D12_RESOURCE_DIMENSION_TEXTURE2D;
                    ud.Width = h.W; ud.Height = h.H;
                    ud.DepthOrArraySize = 1; ud.MipLevels = 1;
                    ud.Format = DXGI_FORMAT_R10G10B10A2_UNORM;
                    ud.SampleDesc.Count = 1;
                    ud.Layout = D3D12_TEXTURE_LAYOUT_UNKNOWN;
                    // ★ typed 解码要写 UAV：没有这个 flag，UAV 创建失败 → Dispatch 非法
                    //   → Execute 时 DXGI_ERROR_INVALID_CALL（2026-12-11 真机 device removed）。
                    ud.Flags = D3D12_RESOURCE_FLAG_ALLOW_UNORDERED_ACCESS;
                    D3D12_HEAP_PROPERTIES hp{};
                    hp.Type = D3D12_HEAP_TYPE_DEFAULT;
                    hp.CreationNodeMask = 1; hp.VisibleNodeMask = 1;
                    (void)h.dev->CreateCommittedResource(
                        &hp, D3D12_HEAP_FLAG_NONE, &ud, D3D12_RESOURCE_STATE_COMMON,
                        nullptr, IID_PPV_ARGS(&h.ui_local));
                }
                if (patch != nullptr && h.ui_local != nullptr &&
                    decode_codec_slot(h, h.prep_list[pi].Get(), patch,
                                      h.ui_local.Get(), h.W, h.H)) {
                    patch = h.ui_local.Get();
                    // ★ X1：LUT apply + hudless_reconstruct 融合成一个 pass，直接写 hud.out。
                    //   ui_build 帧强制重建 LUT（供后续 X1b 融合解码帧复用）。
                    if (h.lut.apply(h.dev.Get(), h.prep_list[pi].Get(), h.colour.sink.Get(),
                                    patch, h.W, h.H, h.hud.out.Get(), ui_build) != nullptr) {
                        hud_ok = true;
                        patch = nullptr;
                    } else if (ID3D12Resource* mapped = h.lut.apply(
                                   h.dev.Get(), h.prep_list[pi].Get(), h.colour.sink.Get(),
                                   patch, h.W, h.H)) {
                        patch = mapped;
                    }
                } else {
                    patch = nullptr;
                }
            }
            if (patch != nullptr) {
                h.hud.record(h.prep_list[pi].Get(), h.dev.Get(),
                             h.colour.sink.Get(), patch);
                hud_ok = true;    // R1：真的写了 hud.out → 呈现侧才 tag HUDLESS_COLOR
            }
        }
        h.gt_prep.stamp(h.prep_list[pi].Get());          // [3] hudless/compose 之后
        h.gt_prep.resolve(h.prep_list[pi].Get());
        {
            // 1 Hz：打印**两帧前**的分段 GPU 时间（每段 = 相邻两个 timestamp）
            const double tnow = now_ms();
            if (h.gt_last_log_ms == 0.0) {
                h.gt_last_log_ms = tnow;
            } else if (tnow - h.gt_last_log_ms >= 1000.0) {
                h.gt_last_log_ms = tnow;
                double pm[16]{};
                uint32_t pc = 0;
                double sm[16]{};
                uint32_t sc = 0;
                if (h.gt_prep.collect(pm, &pc)) {
                    // ★ 48：加 [ms] 前缀，便于和 `[own] gpu: exec` 按时间对齐看并发
                    std::printf("[%llu][gpu] prep conv=%.2f dec+up2=%.2f hud=%.2f ms (n=%u)\n",
                                static_cast<unsigned long long>(GetTickCount64()),
                                pm[0], (pc > 1u) ? pm[1] : 0.0, (pc > 2u) ? pm[2] : 0.0, pc);
                    // 55 §4：导出到 perf_stage.csv（消费者按**批**计：stamp 包住整批 prep 列表）
                    mgpu::perf::stage_add("C", "conv", pm[0] * 1000.0);
                    if (pc > 1u) { mgpu::perf::stage_add("C", "dec_up2", pm[1] * 1000.0); }
                    if (pc > 2u) { mgpu::perf::stage_add("C", "hud", pm[2] * 1000.0); }
                }
                if (h.gt_pres.collect(sm, &sc)) {
                    std::printf("[%llu][gpu] pres copy+tag=%.2f exec=%.2f ms (n=%u)\n",
                                static_cast<unsigned long long>(GetTickCount64()),
                                sm[0], (sc > 1u) ? sm[1] : 0.0, sc);
                    mgpu::perf::stage_add("C", "pres_copy", sm[0] * 1000.0);
                    if (sc > 1u) { mgpu::perf::stage_add("C", "pres_exec", sm[1] * 1000.0); }
                }
                std::fflush(stdout);
            }
        }
        (void)h.prep_list[pi]->Close();
        ID3D12CommandList* pl[1] = { h.prep_list[pi].Get() };
        host_stage("prep-submit");
        h.q_prep->ExecuteCommandLists(1, pl);
        ++h.prep_val;
        (void)h.q_prep->Signal(h.prep_fence.Get(), h.prep_val);
        mgpu::host::cdump_commit(h.prep_fence.Get(), h.prep_val);
        verify_mvdp_finish(h, h.prep_val);   // ★ 验证实验：等 prep fence 完成读回 MV/DP 采样
        t_prep1 = now_ms();   // S0：prep 的 CPU 提交到此结束
    }
    // ---- R1/R2：把本批的"呈现依据"一次性落进 PrepSlot，并交给深度 1 交接 ----
    //   ★ 呈现侧从这里之后**不再读** colour.sink / up2[flip&1] / mv_seq / mv_slot /
    //     prep_val / ui_valid —— 那些值可能已经属于下一批（R3 起是另一个线程在改）。
    //   tag_mv 与上面 MV/Depth 上采样的判据**同源**，避免两侧各算一次而漂移（§6.4-6）。
    //   ★ fill() 会**阻塞到呈现侧上一次 release**（深度 1 的不变量 I1）：
    //     present 没做完之前不允许准备下一批 —— 这正是 v2 的 prepared ring 缺的纪律。
    {
        PrepSlot s{};
        s.mv_slot  = h.mv_slot;
        s.mv_seq   = h.mv_seq;
        s.sink     = h.colour.sink.Get();
        s.up_idx    = up_idx;
        s.prev_slot = h.prev_mv_slot;     // ★ 上一真帧槽号（previous MV/Depth）
        s.fallback_degraded = h.cur_fallback_degraded;
        h.prev_mv_slot = h.mv_slot;
        h.pf_up   = (h.pf_up + 1u) & 3u;   // 深度 2：up2 用 4 格环
        s.prep_val = h.prep_val;
        s.tag_mv   = (h.mv_on && wg_k > 1 && !wg_fg1x && !h.mv_starve1x && !h.frame_colour_only);
        s.hud_ok   = hud_ok;
        s.mv_ok    = mv_ok;
        // R3 数据通道（§6.3.2 第 1/2/4 项）：采集侧才有的三个事实随槽过河。
        s.in_dt_ms = h.pf_in_dt_ms;
        h.pf_in_dt_ms = 0.0;          // 只消费一次（否则同一批间隔会被重复计入）
        s.batch_us = h.meter_batch_us;
        s.trend_us = h.meter_trend_us;
        s.starve1x = h.mv_starve1x;
        // ⚠ 2026-12-10 回滚：把记录/提交放到 worker 与库的 Present 并发写后缓冲
        //   ⇒ 库正在轮转 k 个缓冲，我们同时往里画 → 画面错乱/疯狂闪烁（真机复现）。
        //   所以记录仍留在 presenter（见 stage_present 的 `!sl.submitted` 分支）。
        // ★ S2（2026-12-11）：ours 模式下记录（colour→scratch + Execute）在 **worker** 完成。
        //   它不碰链的后缓冲（只用 sink 与自己的 scratch），所以不会和 presenter 并发写。
        if (h.own_mode && h.own_presenter != nullptr) {
            s.own_real = h.own_batch & 3u;   // 深度 2：realTex 4 格环
            ++h.own_batch;
            // ★ 只做 A 段（sink→realTex 拷贝）；B 段（XeFG Execute）搬到 presenter，
            //   与该批 4 次 Present 严格串行（39 §16）。
            const StageResult rs = stage_record_own(lc, s, /*do_exec=*/false);
            if (rs == StageResult::Quit) { return StageResult::Quit; }
        }
        if (!h.pf_q.fill(s)) { return StageResult::Quit; }   // 已在 Closing（退出路径）
    }
    // ★ mv_ok（缺 MV 不能喂 XeFG）的处置搬到**呈现侧**：本帧交了槽就必须被消费掉，
    //   否则深度 1 会永久堵住下一批（§6.4-6 的"失败必须 ack 并 skip"）。
    // ★ v3 §27.10（R3-第7项）：本批 prep **提交之后**、present 期间，把"下一槽"预拷进另一台 pool。
    //   原来是 present 成功后立刻做 —— 那里动 prep_alloc/prep_list 是**越界所有权**（§3.2）。
    //   放在本批 prep 提交之后 ⇒ 在 q_prep 上排在其后，GPU 仍在 present 期间把它跑完（与原来同一空窗）。
    // ★ v3 §27.10：Present 成功后立刻把**下一槽**拷进另一台 pool ——
    //   它在 prep 队列的空窗里跑完，下一帧的 prep 就不再占关键路径。
    if (h.mv_on && h.prefetch_on && wg_k > 1 && !h.pf_valid && !h.frame_colour_only &&
        !h.ring.stream_codec(mgpu::fg::xm::kStreamMv) &&
        !h.ring.stream_codec(mgpu::fg::xm::kStreamDepth)) {
        const uint32_t ns = h.ring.slots();
        if (ns > 0u) {
            const uint32_t nslot = (h.mv_slot + 1u) % ns;
            ID3D12Fence* pfs = h.ring.fence(nslot);
            // ★ 2026-12-19 修复：预取前必须确认槽元数据就是**下一帧**（frame_key == mv_seq+1）
            //   且该帧 fence 已完成；否则槽里可能是 16 帧前的旧帧（旧 fence 已完成）或正被
            //   producer 覆写（半写数据）→ 预取旧/撕裂 MV/DP，下批新帧命中它造成画面异常。
            bool pf_ok = false;
            uint64_t pf_key = 0ull;
            uint64_t pf_pub = 0ull;
            {
                mgpu::fg::xm::XmFrameShared pfm{};
                const bool mok = h.ring.frame_meta(nslot, &pfm);
                if (mok && pfm.published != 0ull && h.mv_seq != ~0ull &&
                    pfm.frame_key == (h.mv_seq + 1ull) &&
                    pfs != nullptr &&
                    mgpu::fg::shared_fence_completed(pfs, pfm.published)) {
                    // 二次读回，防止检查期间 producer 正在覆写同一槽（防撕裂）
                    mgpu::fg::xm::XmFrameShared pfm2{};
                    pf_ok = h.ring.frame_meta(nslot, &pfm2) &&
                            pfm2.frame_key == pfm.frame_key &&
                            pfm2.published == pfm.published;
                    pf_key = pfm.frame_key;
                    pf_pub = pfm.published;
                    static const bool s_pfdbg = [] {
                        const char* e = std::getenv("MGPU_PF_DEBUG");
                        return e != nullptr && e[0] == '1';
                    }();
                    if (s_pfdbg) {
                        static uint64_t s_n = 0ull;
                        ++s_n;
                        if (s_n <= 20ull || (s_n % 100ull) == 0ull) {
                            std::printf("[pfdbg] tex nslot=%u slot=%u key=%llu fid=%llu pub=%llu mv_seq=%llu last_seq=%llu ok=%d\n",
                                        nslot, h.mv_slot,
                                        static_cast<unsigned long long>(pfm.frame_key),
                                        static_cast<unsigned long long>(pfm.frame_id),
                                        static_cast<unsigned long long>(pfm.published),
                                        static_cast<unsigned long long>(h.mv_seq),
                                        static_cast<unsigned long long>(h.pair_last_seq),
                                        pf_ok ? 1 : 0);
                            std::fflush(stdout);
                        }
                    }
                }
            }
            if (pf_ok) {
                const uint32_t pfp = (h.pf_pool == 0u) ? 1u : 0u;
                const uint32_t pi2 = h.prep_idx & 3u;
                if (SUCCEEDED(h.prep_alloc[pi2]->Reset()) &&
                    SUCCEEDED(h.prep_list[pi2]->Reset(h.prep_alloc[pi2].Get(), nullptr))) {
                    ID3D12GraphicsCommandList* cl2 = h.prep_list[pi2].Get();
                    auto bar2 = [&](ID3D12Resource* r, D3D12_RESOURCE_STATES a,
                                    D3D12_RESOURCE_STATES b2) {
                        if (r == nullptr || a == b2) { return; }
                        D3D12_RESOURCE_BARRIER t2{};
                        t2.Type = D3D12_RESOURCE_BARRIER_TYPE_TRANSITION;
                        t2.Transition.pResource = r;
                        t2.Transition.Subresource =
                            D3D12_RESOURCE_BARRIER_ALL_SUBRESOURCES;
                        t2.Transition.StateBefore = a;
                        t2.Transition.StateAfter  = b2;
                        cl2->ResourceBarrier(1, &t2);
                    };
                    auto cp2 = [&](ID3D12Resource* src, ID3D12Resource* dst) {
                        if (src == nullptr || dst == nullptr) { return; }
                        D3D12_TEXTURE_COPY_LOCATION s2{};
                        s2.pResource = src;
                        s2.Type = D3D12_TEXTURE_COPY_TYPE_SUBRESOURCE_INDEX;
                        s2.SubresourceIndex = 0;
                        D3D12_TEXTURE_COPY_LOCATION d2{};
                        d2.pResource = dst;
                        d2.Type = D3D12_TEXTURE_COPY_TYPE_SUBRESOURCE_INDEX;
                        d2.SubresourceIndex = 0;
                        const D3D12_BOX box{ 0, 0, 0, h.ssw, h.ssh, 1 };
                        cl2->CopyTextureRegion(&d2, 0, 0, 0, &s2, &box);
                    };
                    ID3D12Resource* mvs = h.ring.mv(nslot);
                    ID3D12Resource* dps = h.ring.depth(nslot);
                    bool ok = (mvs != nullptr && dps != nullptr);
                    if (ok) {
                        bar2(mvs, D3D12_RESOURCE_STATE_COMMON,
                             D3D12_RESOURCE_STATE_COPY_SOURCE);
                        bar2(dps, D3D12_RESOURCE_STATE_COMMON,
                             D3D12_RESOURCE_STATE_COPY_SOURCE);
                        bar2(h.mv_pool[pfp].Get(), D3D12_RESOURCE_STATE_COMMON,
                             D3D12_RESOURCE_STATE_COPY_DEST);
                        bar2(h.dep_pool[pfp].Get(), D3D12_RESOURCE_STATE_COMMON,
                             D3D12_RESOURCE_STATE_COPY_DEST);
                        cp2(mvs, h.mv_pool[pfp].Get());
                        cp2(dps, h.dep_pool[pfp].Get());
                        bar2(h.mv_pool[pfp].Get(), D3D12_RESOURCE_STATE_COPY_DEST,
                             D3D12_RESOURCE_STATE_COMMON);
                        bar2(h.dep_pool[pfp].Get(), D3D12_RESOURCE_STATE_COPY_DEST,
                             D3D12_RESOURCE_STATE_COMMON);
                        bar2(mvs, D3D12_RESOURCE_STATE_COPY_SOURCE,
                             D3D12_RESOURCE_STATE_COMMON);
                        bar2(dps, D3D12_RESOURCE_STATE_COPY_SOURCE,
                             D3D12_RESOURCE_STATE_COMMON);
                    }
                    (void)cl2->Close();
                    if (ok) {
                        ID3D12CommandList* ls2[1] = { cl2 };
                        // ★ 2026-12-19 P0：GPU 侧顺序等待 producer 槽 fence（不是靠 GetCompletedValue）
                        mgpu::fg::shared_fence_queue_wait(h.q_prep.Get(), pfs, pf_pub);
                        h.q_prep->ExecuteCommandLists(1, ls2);
                        ++h.prep_val;
                        (void)h.q_prep->Signal(h.prep_fence.Get(), h.prep_val);
                        h.pf_valid = true;
                        h.pf_slot  = nslot;
                        h.pf_seq   = pf_key;
                        h.pf_pool  = pfp;
                        h.pf_up2   = false;      // 纹理槽路径：命中的是 pool，不是 up2
                    }
                }
            }
        }
    }
    // ★ L5（2026-12-11，对齐 lock_frame 的 `--prefetch-inputs`）：**码流路径**的预取。
    //   上一块只服务纹理槽（pool）。canonical 是码流，所以这里把"下一槽"的解码
    //   （+需要时的上采样）记录到 q_prep 上，落在本批 prep 之后 ⇒ 在 present 的
    //   一整个批窗口里跑完；下一批命中就直接用 up2 的另一格，不再 decode/up2。
    //   · 只在**已发布**时预取（CPU 判定）；没发布就跳过，避免 GPU 侧把头堵住。
    //   · 目标格 = `h.pf_up & 1`（= 下一批的 up_idx）；本批 Execute 读的是另一格。
    if (h.mv_on && h.prefetch_on && wg_k > 1 && !h.pf_valid && !h.pf_up2 && !wg_fg1x &&
        !h.mv_starve1x && !h.frame_colour_only && h.ssw > 0u && h.ssh > 0u &&
        (h.ring.stream_codec(mgpu::fg::xm::kStreamMv) ||
         h.ring.stream_codec(mgpu::fg::xm::kStreamDepth))) {
        const uint32_t ns = h.ring.slots();
        const uint32_t nslot = (ns > 1u) ? ((h.mv_slot + 1u) % ns) : 0u;
        ID3D12Fence* pfs = (ns > 1u) ? h.ring.fence(nslot) : nullptr;
        // ★ 2026-12-19 修复：同纹理路径——预取槽必须是**下一帧**且 fence 已完成，二次读回防撕裂
        bool pf_ok = false;
        uint64_t pf_key = 0ull;
        uint64_t pf_pub = 0ull;
        {
            mgpu::fg::xm::XmFrameShared pfm{};
            const bool mok = h.ring.frame_meta(nslot, &pfm);
            if (mok && pfm.published != 0ull && h.mv_seq != ~0ull &&
                pfm.frame_key == (h.mv_seq + 1ull) &&
                pfs != nullptr &&
                mgpu::fg::shared_fence_completed(pfs, pfm.published)) {
                mgpu::fg::xm::XmFrameShared pfm2{};
                pf_ok = h.ring.frame_meta(nslot, &pfm2) &&
                        pfm2.frame_key == pfm.frame_key &&
                        pfm2.published == pfm.published;
                pf_key = pfm.frame_key;
                pf_pub = pfm.published;
                static const bool s_pfdbg = [] {
                    const char* e = std::getenv("MGPU_PF_DEBUG");
                    return e != nullptr && e[0] == '1';
                }();
                if (s_pfdbg) {
                    static uint64_t s_n = 0ull;
                    ++s_n;
                    if (s_n <= 20ull || (s_n % 100ull) == 0ull) {
                        std::printf("[pfdbg] codec nslot=%u slot=%u key=%llu fid=%llu pub=%llu mv_seq=%llu last_seq=%llu ok=%d\n",
                                    nslot, h.mv_slot,
                                    static_cast<unsigned long long>(pfm.frame_key),
                                    static_cast<unsigned long long>(pfm.frame_id),
                                    static_cast<unsigned long long>(pfm.published),
                                    static_cast<unsigned long long>(h.mv_seq),
                                    static_cast<unsigned long long>(h.pair_last_seq),
                                    pf_ok ? 1 : 0);
                        std::fflush(stdout);
                    }
                }
            }
        }
        if (pf_ok) {
            const uint32_t npar = h.pf_up & 3u;          // 下一批的 up2 格
            const uint32_t pi3  = h.prep_idx & 3u;
            if (SUCCEEDED(h.prep_alloc[pi3]->Reset()) &&
                SUCCEEDED(h.prep_list[pi3]->Reset(h.prep_alloc[pi3].Get(), nullptr))) {
                ID3D12GraphicsCommandList* cl3 = h.prep_list[pi3].Get();
                // ★ 对齐 lock_frame：预取也是写**目标槽自己**的 local，所以命中判定只看槽号。
                const bool ok = h.ring.copy_to_local(nslot, cl3, nslot);
                const bool need_up = (h.ssw != h.W || h.ssh != h.H);
                if (ok && need_up) {
                    h.up2[npar].record(cl3, h.ring.mv_local_at(nslot), h.ssw, h.ssh,
                                       h.ring.depth_local_at(nslot), h.ssw, h.ssh);
                }
                (void)cl3->Close();
                if (ok) {
                    ID3D12CommandList* ls3[1] = { cl3 };
                    // ★ 2026-12-19 P0：GPU 侧顺序等待 producer 槽 fence
                    mgpu::fg::shared_fence_queue_wait(h.q_prep.Get(), pfs, pf_pub);
                    h.q_prep->ExecuteCommandLists(1, ls3);
                    ++h.prep_val;
                    (void)h.q_prep->Signal(h.prep_fence.Get(), h.prep_val);
                    h.pf_valid = true;
                    h.pf_up2   = true;                   // 命中判定用
                    h.pf_slot  = nslot;
                    h.pf_seq   = pf_key;
                    h.pf_pool  = 0u;
                    static bool told_pf = false;
                    if (!told_pf) {
                        told_pf = true;
                        std::printf("[host] L5 prefetch: codec path, slot %u -> up2[%u]"
                                    " (decoded during the present window)\n", nslot, npar);
                        std::fflush(stdout);
                    }
                }
            }
        }
    }
    return StageResult::Ok;
}

// ----------------------------------------------------------------------------
//  R3 worker（= FSR3 的 interpolationThread）：只做 capture + prepare，
//  然后把深度 1 的槽交给呈现侧。**不碰** alloc/list、网格、fg.present（§3.2）。
//  退出：pf_quit，或队列 Closing（present 侧 Quit / 段结束都会 close）。
// ----------------------------------------------------------------------------
void worker_loop(LoopState& lc) {
    HostCtx& h = lc.h;
    // ★★ 2026-12-13（**结构化拆解**）：worker 每批 20ms 里到底花在哪。
    //   room   = 等队列空位（主线程没消费 ⇒ 深度不够）
    //   capture= drain_game（WGC 取帧 + marker + colour.update）
    //   prepare= 解码记录 + fill（推队列）
    //   1 Hz 打印 `[wf]`，用于判断"等颜色 vblank" vs "队列/锁"。
    static double s_room = 0.0, s_cap = 0.0, s_prep = 0.0, s_t_last = 0.0;
    static uint64_t s_n = 0;
    auto nowms = [] { return static_cast<double>(GetTickCount64()); };
    for (;;) {
        if (h.pf_quit.load(std::memory_order_relaxed)) { break; }
        const double t0 = nowms();
        // ★ 深度 2：先等"有房间"再动手（prep 会写 sink/up2，不能和正在呈现的那批撞）
        if (!h.pf_q.wait_room()) { h.pf_quit.store(true); h.pf_q.close(); break; }
        const double t1 = nowms();
        StageResult r = stage_capture(lc);
        const double t2 = nowms();
        if (r == StageResult::Quit) { h.pf_quit.store(true); h.pf_q.close(); break; }
        if (r == StageResult::Skip) {
            s_room += (t1 - t0); s_cap += (t2 - t1); ++s_n;
            if (t2 - s_t_last >= 1000.0) {
                s_t_last = t2;
                std::printf("[wf] n=%llu room=%.1fms capture=%.1fms prepare=0.0ms (skip)\n",
                            static_cast<unsigned long long>(s_n),
                            s_n ? s_room / s_n : 0.0, s_n ? s_cap / s_n : 0.0);
                std::fflush(stdout);
                s_room = s_cap = s_prep = 0.0; s_n = 0;
            }
            continue;
        }
        r = stage_prepare(lc);
        const double t3 = nowms();
        s_room += (t1 - t0); s_cap += (t2 - t1); s_prep += (t3 - t2); ++s_n;
        if (t3 - s_t_last >= 1000.0) {
            s_t_last = t3;
            std::printf("[wf] n=%llu room=%.1fms capture=%.1fms prepare=%.1fms\n",
                        static_cast<unsigned long long>(s_n),
                        s_n ? s_room / s_n : 0.0, s_n ? s_cap / s_n : 0.0,
                        s_n ? s_prep / s_n : 0.0);
            std::fflush(stdout);
            s_room = s_cap = s_prep = 0.0; s_n = 0;
        }
        if (r == StageResult::Quit) { h.pf_quit.store(true); h.pf_q.close(); break; }
    }
}

// ---- MV/DP verify helpers (originally declared above) ----
constexpr uint32_t kMvdpGw = 32u, kMvdpGh = 18u, kMvdpB = 8u;
constexpr uint32_t kMvdpRw = kMvdpGw * kMvdpB;   // 256
constexpr uint32_t kMvdpRh = kMvdpGh * kMvdpB;   // 144
constexpr uint32_t kMvdpPitch = kMvdpRw * 4u;    // 1024
constexpr uint32_t kMvdpBytes = kMvdpPitch * kMvdpRh;
float mvdp_half_to_f32(uint16_t h) {
    const uint32_t sg = (h >> 15) & 1u, e = (h >> 10) & 0x1Fu, mm = h & 0x3FFu;
    float v;
    if (e == 0u) { v = (static_cast<float>(mm) / 1024.0f) * 6.103515625e-5f; }
    else if (e == 31u) { v = 65504.0f; }
    else { v = (1.0f + static_cast<float>(mm) / 1024.0f) * std::pow(2.0f, static_cast<float>(e) - 15.0f); }
    return (sg != 0u) ? -v : v;
}
struct MvdpVerify {
    bool inited = false, on = false, pending = false;
    int every = 5, maxn = 600, seen = 0, n = 0;
    ComPtr<ID3D12Resource> rb_mv, rb_dp;
    FILE* fp = nullptr;
    uint32_t vfid = 0;
    uint64_t vkey = 0, vqpc = 0;
    float vout = 0.0f;
};
MvdpVerify& mvdp() { static MvdpVerify s; return s; }

bool verify_mvdp_prepare(HostCtx& h) {
    MvdpVerify& v = mvdp();
    if (v.inited) { return v.on; }
    v.inited = true;
    const char* e = std::getenv("MGPU_WGC_VERIFY_MVDP");
    v.on = (e != nullptr) && (e[0] == '1');
    if (!v.on) { return false; }
    if (const char* ev = std::getenv("MGPU_WGC_VERIFY_EVERY")) { int q = std::atoi(ev); if (q > 0) v.every = q; }
    if (const char* em = std::getenv("MGPU_WGC_VERIFY_MAX")) { int q = std::atoi(em); if (q > 0) v.maxn = q; }
    D3D12_HEAP_PROPERTIES hp{}; hp.Type = D3D12_HEAP_TYPE_READBACK;
    D3D12_RESOURCE_DESC bd{}; bd.Dimension = D3D12_RESOURCE_DIMENSION_BUFFER;
    bd.Width = kMvdpBytes; bd.Height = 1; bd.DepthOrArraySize = 1; bd.MipLevels = 1;
    bd.Format = DXGI_FORMAT_UNKNOWN; bd.SampleDesc.Count = 1;
    bd.Layout = D3D12_TEXTURE_LAYOUT_ROW_MAJOR;
    if (FAILED(h.dev->CreateCommittedResource(&hp, D3D12_HEAP_FLAG_NONE, &bd,
            D3D12_RESOURCE_STATE_COMMON, nullptr, IID_PPV_ARGS(&v.rb_mv))) ||
        FAILED(h.dev->CreateCommittedResource(&hp, D3D12_HEAP_FLAG_NONE, &bd,
            D3D12_RESOURCE_STATE_COMMON, nullptr, IID_PPV_ARGS(&v.rb_dp)))) {
        v.on = false; return false;
    }
    char path[1024] = "wgc_verify_mvdp.csv";
    if (const char* dir = std::getenv("MGPU_LOG_DIR")) {
        if (dir != nullptr && dir[0] != '\0') std::snprintf(path, sizeof(path), "%s\\wgc_verify_mvdp.csv", dir);
    }
    v.fp = std::fopen(path, "w");
    if (v.fp != nullptr) {
        std::printf("[host] wgc verify mvdp -> %s\n", path); std::fflush(stdout);
        std::fprintf(v.fp, "fid,frame_key,qpc_ms,out_hz");
        for (uint32_t i = 0; i < kMvdpGw * kMvdpGh; ++i) {
            std::fprintf(v.fp, ",mu%u,mv%u,dp%u", i, i, i);
        }
        std::fputc('\n', v.fp);
    }
    return true;
}

static void mvdp_bar(ID3D12GraphicsCommandList* cl, ID3D12Resource* r,
                      D3D12_RESOURCE_STATES a, D3D12_RESOURCE_STATES b) {
    if (r == nullptr || a == b) { return; }
    D3D12_RESOURCE_BARRIER t{}; t.Type = D3D12_RESOURCE_BARRIER_TYPE_TRANSITION;
    t.Transition.pResource = r; t.Transition.Subresource = D3D12_RESOURCE_BARRIER_ALL_SUBRESOURCES;
    t.Transition.StateBefore = a; t.Transition.StateAfter = b;
    cl->ResourceBarrier(1, &t);
}
static void mvdp_copy_grid(ID3D12GraphicsCommandList* cl, ID3D12Resource* src,
                           ID3D12Resource* rb, DXGI_FORMAT fmt) {
    D3D12_RESOURCE_DESC sd = src->GetDesc();
    if (sd.Width < kMvdpB || sd.Height < kMvdpB) { return; }
    D3D12_TEXTURE_COPY_LOCATION sc{};
    sc.pResource = src; sc.Type = D3D12_TEXTURE_COPY_TYPE_SUBRESOURCE_INDEX; sc.SubresourceIndex = 0;
    D3D12_TEXTURE_COPY_LOCATION dc{};
    dc.pResource = rb; dc.Type = D3D12_TEXTURE_COPY_TYPE_PLACED_FOOTPRINT;
    dc.PlacedFootprint.Offset = 0;
    dc.PlacedFootprint.Footprint.Format = fmt;
    dc.PlacedFootprint.Footprint.Width = kMvdpRw;
    dc.PlacedFootprint.Footprint.Height = kMvdpRh;
    dc.PlacedFootprint.Footprint.Depth = 1;
    dc.PlacedFootprint.Footprint.RowPitch = kMvdpPitch;
    for (uint32_t gy = 0; gy < kMvdpGh; ++gy) {
        for (uint32_t gx = 0; gx < kMvdpGw; ++gx) {
            const double fx = (static_cast<double>(gx) + 0.5) / static_cast<double>(kMvdpGw);
            const double fy = (static_cast<double>(gy) + 0.5) / static_cast<double>(kMvdpGh);
            UINT cx = static_cast<UINT>(fx * static_cast<double>(sd.Width));
            UINT cy = static_cast<UINT>(fy * static_cast<double>(sd.Height));
            if (cx + kMvdpB > sd.Width) { cx = sd.Width - kMvdpB; }
            if (cy + kMvdpB > sd.Height) { cy = sd.Height - kMvdpB; }
            const D3D12_BOX box{ cx, cy, 0u, cx + kMvdpB, cy + kMvdpB, 1u };
            cl->CopyTextureRegion(&dc, gx * kMvdpB, gy * kMvdpB, 0u, &sc, &box);
        }
    }
}
bool verify_mvdp_record(HostCtx& h, ID3D12GraphicsCommandList* cl,
                        ID3D12Resource* mv, ID3D12Resource* dp) {
    MvdpVerify& s = mvdp();
    if (!verify_mvdp_prepare(h)) { return false; }
    if (!s.on || cl == nullptr || mv == nullptr || dp == nullptr || s.pending || s.n >= s.maxn) { return false; }
    const float out_now = h.out_meas_last.load(std::memory_order_relaxed);
    const bool stable = (h.fg_k >= 2) && (out_now >= 118.0f) && (out_now <= 124.0f);
    const bool take = stable && ((s.seen++ % s.every) == 0);
    if (!take) { return false; }
    mvdp_bar(cl, mv, D3D12_RESOURCE_STATE_NON_PIXEL_SHADER_RESOURCE, D3D12_RESOURCE_STATE_COPY_SOURCE);
    mvdp_bar(cl, dp, D3D12_RESOURCE_STATE_NON_PIXEL_SHADER_RESOURCE, D3D12_RESOURCE_STATE_COPY_SOURCE);
    mvdp_copy_grid(cl, mv, s.rb_mv.Get(), DXGI_FORMAT_R16G16_FLOAT);
    mvdp_copy_grid(cl, dp, s.rb_dp.Get(), DXGI_FORMAT_R32_FLOAT);
    mvdp_bar(cl, mv, D3D12_RESOURCE_STATE_COPY_SOURCE, D3D12_RESOURCE_STATE_NON_PIXEL_SHADER_RESOURCE);
    mvdp_bar(cl, dp, D3D12_RESOURCE_STATE_COPY_SOURCE, D3D12_RESOURCE_STATE_NON_PIXEL_SHADER_RESOURCE);
    s.pending = true;
    s.vfid = h.cap_fid;
    s.vkey = h.pair_last_seq;
    s.vqpc = h.cap_qpc_ms;
    s.vout = out_now;
    return true;
}

void verify_mvdp_finish(HostCtx& h, uint64_t fence_val) {
    MvdpVerify& v = mvdp();
    if (!v.pending || !v.on) { return; }
    if (h.prep_fence != nullptr) {
        const double t0 = now_ms();
        while (h.prep_fence->GetCompletedValue() < fence_val && (now_ms() - t0) < 200.0) { Sleep(0); }
        if (h.prep_fence->GetCompletedValue() < fence_val) { v.pending = false; return; }
    }
    void* pmv = nullptr; void* pdp = nullptr;
    if (FAILED(v.rb_mv->Map(0, nullptr, &pmv)) || FAILED(v.rb_dp->Map(0, nullptr, &pdp)) ||
        pmv == nullptr || pdp == nullptr) { v.pending = false; return; }
    if (v.fp != nullptr) {
        std::fprintf(v.fp, "%u,%llu,%llu,%.2f", v.vfid,
                     static_cast<unsigned long long>(v.vkey),
                     static_cast<unsigned long long>(v.vqpc), v.vout);
        for (uint32_t gy = 0; gy < kMvdpGh; ++gy) {
            for (uint32_t gx = 0; gx < kMvdpGw; ++gx) {
                double su = 0.0, sv = 0.0, sd = 0.0;
                for (uint32_t y = 0; y < kMvdpB; ++y) {
                    const uint8_t* mrow = static_cast<const uint8_t*>(pmv) +
                        static_cast<size_t>(gy * kMvdpB + y) * kMvdpPitch;
                    const uint8_t* drow = static_cast<const uint8_t*>(pdp) +
                        static_cast<size_t>(gy * kMvdpB + y) * kMvdpPitch;
                    for (uint32_t x = 0; x < kMvdpB; ++x) {
                        const size_t off = static_cast<size_t>(gx * kMvdpB + x) * 4u;
                        const uint16_t* hp = reinterpret_cast<const uint16_t*>(mrow + off);
                        su += static_cast<double>(mvdp_half_to_f32(hp[0]));
                        sv += static_cast<double>(mvdp_half_to_f32(hp[1]));
                        float df = 0.0f; std::memcpy(&df, drow + off, 4u);
                        sd += static_cast<double>(df);
                    }
                }
                std::fprintf(v.fp, ",%.6f,%.6f,%.6f", su / 64.0, sv / 64.0, sd / 64.0);
            }
        }
        std::fputc('\n', v.fp);
        if ((v.n & 7) == 0) { std::fflush(v.fp); }
    }
    v.rb_mv->Unmap(0, nullptr);
    v.rb_dp->Unmap(0, nullptr);
    v.pending = false;
    ++v.n;
}


}  // namespace mgpu::host
