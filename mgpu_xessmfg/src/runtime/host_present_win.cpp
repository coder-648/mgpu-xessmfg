// ============================================================================
//  mgpu_xessmfg / runtime / host_present_win.cpp
//
//  **呈现面**：从 PrepSlot 取一帧 → 后缓冲 list + tag → 提交 → 等 vblank 格 →
//  Present → ack/credit/心跳。
//  所有权：alloc/list、后缓冲、vpll/网格、pacer_* 全在这里。
// ============================================================================
#include "mgpu/runtime/host_ctx.h"
#include "mgpu/runtime/own_presenter_win.h"
#include <cstdlib>
#include <cstring>

namespace mgpu::host {

// ★ 2026-12-19：XeFG 帧常量约定 A/B 开关（复现台逐项对照；**默认无操作**，生产路径不变）。
//   MGPU_XEFG_TRANSPOSE=1           view/projection 转置（行/列主序约定 A/B）
//   MGPU_JITTER_SIGN_X/Y=±1         jitter 符号 A/B
//   MGPU_JITTER_SCALE=<f>           jitter 缩放（0 = 关掉 jitter）
//   MGPU_MV_SIGN_X/Y=±1             MV 符号（乘到 mv_scale 上）
static void host_consts_apply_env(mgpu::fg::XefgFrameConstants& k) {
    const char* e = nullptr;
    if ((e = std::getenv("MGPU_XEFG_TRANSPOSE")) != nullptr && std::atoi(e) != 0) {
        float t[16];
        mgpu::fg::mat4_transpose(k.view, t);
        std::memcpy(k.view, t, sizeof(t));
        mgpu::fg::mat4_transpose(k.projection, t);
        std::memcpy(k.projection, t, sizeof(t));
    }
    if ((e = std::getenv("MGPU_JITTER_SIGN_X")) != nullptr && e[0] != 0) {
        k.jitter_x *= static_cast<float>(std::atof(e));
    }
    if ((e = std::getenv("MGPU_JITTER_SIGN_Y")) != nullptr && e[0] != 0) {
        k.jitter_y *= static_cast<float>(std::atof(e));
    }
    if ((e = std::getenv("MGPU_JITTER_SCALE")) != nullptr && e[0] != 0) {
        const float sv = static_cast<float>(std::atof(e));
        k.jitter_x *= sv; k.jitter_y *= sv;
    }
    if ((e = std::getenv("MGPU_MV_SIGN_X")) != nullptr && e[0] != 0) {
        k.mv_scale_x *= static_cast<float>(std::atof(e));
    }
    if ((e = std::getenv("MGPU_MV_SIGN_Y")) != nullptr && e[0] != 0) {
        k.mv_scale_y *= static_cast<float>(std::atof(e));
    }
}

// 呈现侧的护栏：离开 stage_present 的**任何**路径都要把槽还回去（§3.4-1：
//   present 必须先于下一批的资源准备）。RAII 比在每个 return 前手写 release 稳，
//   R3 之后它也保证 presenter 因 quit 提前返回时不会把 worker 永久挡住。
struct SlotRelease {
    Depth1Handoff<PrepSlot>& q;
    ~SlotRelease() { q.release(); }
    SlotRelease(const SlotRelease&) = delete;
    SlotRelease& operator=(const SlotRelease&) = delete;
};

// ----------------------------------------------------------------------------
//  stage_present —— 呈现面：后缓冲 list + tag + 提交 + 翻转统计/网格锚 + Present + ack
//    §6.4-2 prep_fence 是 **GPU 侧** Wait（不阻塞 CPU）；§6.4-8 fg_pid 在 tag 与
//    present 必须同一个值；§6.4-9 ack/credit/pace 两条路都要发；§6.4-11 每批锚网格。
// ----------------------------------------------------------------------------
// ----------------------------------------------------------------------------
//  stage_record_submit —— **记录 + 提交**（tag / sink 拷贝 / ExecuteCommandLists）。
//   ★ 2026-12-10 结构性改动：它在 **worker** 上执行，与上一批的 Present 重叠，
//   这样 presenter 的循环里只剩 Present + ack ⇒ 每批不再多花 1ms 去跨 vblank 边界。
//   单线程路径（MGPU_PF_THREAD=0）由 stage_present 现场调用，行为不变。
// ----------------------------------------------------------------------------
// ---- S2：自持呈现的记录（worker 安全）----
StageResult stage_record_own(LoopState& lc, PrepSlot& sl, bool do_exec) {
    HostCtx& h = lc.h;
    if (sl.sink == nullptr || h.own_presenter == nullptr) { return StageResult::Skip; }
    auto* own = static_cast<mgpu::host::OwnPresenter*>(h.own_presenter);
    // ★ 2026-12-16（帧序列 gap）：记录上一次 Execute 的 marker seq，用于检测接收侧丢帧(void skip / next_latest drain)。
    //   gap 时 XeFG 拿到的是非连续对（MV 仅描述相邻两帧）⇒ 插值幽灵/残影；因此本批强制自配对。
    static uint64_t s_last_exec_seq = 0ull;

    // 懒建：专用于 sink→scratch 拷贝的 allocator/list
    if (h.own_cp_alloc == nullptr) {
        (void)h.dev->CreateCommandAllocator(D3D12_COMMAND_LIST_TYPE_DIRECT,
                                            IID_PPV_ARGS(&h.own_cp_alloc));
        if (h.own_cp_alloc != nullptr) {
            (void)h.dev->CreateCommandList(0, D3D12_COMMAND_LIST_TYPE_DIRECT,
                                           h.own_cp_alloc.Get(), nullptr,
                                           IID_PPV_ARGS(&h.own_cp_list));
            if (h.own_cp_list != nullptr) { (void)h.own_cp_list->Close(); }
        }
    }

    // ---- A：sink → scratch（+ hudless → scratch）----
    //   ★ L4（2026-12-11，对齐 lock_frame 的 --input-copy-queue）：搬到 **COPY 队列**，
    //     用纯 fence 排序，**不做 CPU 等待**：
    //       copy 队列先等 (a) 上一批 B 段（旧读者已结束）
    //                    (b) prep fence（sink / hud 已写好）
    //       B 段在 Execute 之前排一个 GPU 侧 Wait(copy_fence)
    //     状态用 COMMON（不记录 barrier）：两张 scratch 只被 copy 队列写、被 Execute 读，
    //     两者由 fence 严格分开，正是 lock_frame 对跨队列共享纹理用的同一套纪律。
    bool scratch_ok = false;
    if (!do_exec) {
    if (h.own_copy_q && h.q_copy != nullptr && h.copy_fence != nullptr) {
        const uint32_t ci = h.cp_ring++ & 3u;
        if (h.cp_alloc[ci] != nullptr && h.cp_list[ci] != nullptr &&
            SUCCEEDED(h.cp_alloc[ci]->Reset()) &&
            SUCCEEDED(h.cp_list[ci]->Reset(h.cp_alloc[ci].Get(), nullptr))) {
            ID3D12GraphicsCommandList* cq = h.cp_list[ci].Get();
            if (h.fval_prev_b != 0ull) { h.q_copy->Wait(h.fence.Get(), h.fval_prev_b); }
            if (sl.prep_val != 0ull && h.prep_fence != nullptr) {
                h.q_copy->Wait(h.prep_fence.Get(), sl.prep_val);
            }
            scratch_ok = mgpu::host::own_presenter_copy_real_cq(own, cq, sl.own_real, sl.sink);
            (void)mgpu::host::own_presenter_copy_hudless_cq(own, cq, sl.own_real,
                                                            sl.hud_ok ? h.hud.out.Get() : nullptr);
            if (SUCCEEDED(cq->Close())) {
                ID3D12CommandList* l2[1] = { cq };
                h.q_copy->ExecuteCommandLists(1, l2);
                (void)h.q_copy->Signal(h.copy_fence.Get(), ++h.copy_val);
                h.copy_val_pending = h.copy_val;
            } else {
                scratch_ok = false;
            }
        }
        if (!scratch_ok) {
            // ★ 2026-12-11：A 段（worker）失败时**不能**只是 Skip —— presenter 之后仍会
            //   调 do_exec=true，而 A 段被跳过 ⇒ Execute 读一张没写过的 realTex ⇒ 闪烁。
            //   用槽里的 mv_ok=false 让呈现侧干净地 ack+丢这一批（已有那条路径）。
            static int nskip = 0;
            if (nskip < 5) { ++nskip; std::printf("[own] L4: scratch copy not queued -> drop batch\n"); }
            sl.mv_ok = false;
            return StageResult::Ok;
        }
    } else if (h.own_cp_alloc != nullptr && h.own_cp_list != nullptr &&
        SUCCEEDED(h.own_cp_alloc->Reset()) &&
        SUCCEEDED(h.own_cp_list->Reset(h.own_cp_alloc.Get(), nullptr))) {
        if (sl.prep_val != 0ull && h.prep_fence != nullptr) {
            h.queue->Wait(h.prep_fence.Get(), sl.prep_val);
        }
        (void)mgpu::host::own_presenter_copy_real(own, h.own_cp_list.Get(),
                                                  sl.own_real, sl.sink);
        // ★ UI mode 4：**每批**都要有 hudless —— 本批没重建出来就让 copy_hudless 复制另一格
        (void)mgpu::host::own_presenter_copy_hudless(own, h.own_cp_list.Get(),
                                                    sl.own_real,
                                                    sl.hud_ok ? h.hud.out.Get() : nullptr);
        if (SUCCEEDED(h.own_cp_list->Close())) {
            ID3D12CommandList* cl[1] = { h.own_cp_list.Get() };
            h.queue->ExecuteCommandLists(1, cl);
            ++h.fval;
            (void)h.queue->Signal(h.fence.Get(), h.fval);
            if (h.ev != nullptr && h.fence->GetCompletedValue() < h.fval) {
                (void)h.fence->SetEventOnCompletion(h.fval, h.ev);
                (void)WaitForSingleObject(h.ev, 100u);
            }
        }
    }
    }   // end if (!do_exec)：A 段（拷贝）只在 worker 上做

    // ---- B：Execute（**presenter 线程**，与该批 4 次 Present 严格串行）----
    //   ★ 2026-12-11 结构性修正：XeFG 的 Execute 是**有 history 的状态机**，它假设
    //   "previous = 上一次 Execute 的 current"且调用顺序与上屏顺序一致。原来 B 段在
    //   worker 上，会在第 N 批的 4 帧还没上屏时就跑完 Execute(N+1) ⇒ 库的 history
    //   跑到屏幕前面 ⇒ 重影/闪烁/撕裂（正是 39 §16 "呈现必须与库严格串行"）。
    if (!do_exec) { return StageResult::Ok; }
    // ★ 2026-12-16（菜单卡死/1X 态修复）：1X（菜单/加载/生产者停发）时**不做 XeFG Execute**。
    //   原来即使 fg1x/starve1x、present 只呈真帧，这里仍每批用陈旧 MV/depth 跑 k-1 帧插值：
    //   ① 菜单 60fps 时每帧 28ms GPU 直接把显示卡压死（画面冻住）；
    //   ② XeFG history 被『陈旧 MV + 新颜色』污染，退出菜单/回来时 -4 或花屏。
    //   1X 只需要 worker A 段把新颜色拷进 realTex，present 的 realOnly 单帧呈现即可。
    static const bool s_force_real_only = []() {
        const char* e = std::getenv("MGPU_OWN_REAL_ONLY");
        return (e != nullptr) && (e[0] == '1');
    }();
    if (!sl.tag_mv || h.fg1x || h.mv_starve1x || h.frame_colour_only || s_force_real_only) {
        // ★ 2026-12-19（菜单 1X 画面错序/撕裂）：presenter 接下来要做的
        //   realTex[own_real] → 后缓冲 CopyFull 必须排在 worker A 段（COPY 队列：
        //   sink → realTex）之后。原来这里直接 return，present 队列与 COPY 队列之间
        //   没有任何排序 ⇒ 会读到 4 批前的旧 realTex 或半更新的帧（菜单/1X 看起来
        //   "帧顺序错乱 / 撕裂"）。这里补 GPU 侧 Wait（不阻塞 CPU）。
        //   同时做自检计数：提交时 copy 若尚未完成 ⇒ 本批必然等过（曾观察到旧帧）。
        if (h.copy_val_pending != 0ull && h.copy_fence != nullptr) {
            static uint64_t s_n = 0ull, s_pend = 0ull;
            static double s_pend_ms = 0.0, s_last_log = 0.0;
            ++s_n;
            const double tw0 = now_ms();
            if (h.copy_fence->GetCompletedValue() < h.copy_val_pending) { ++s_pend; }
            h.queue->Wait(h.copy_fence.Get(), h.copy_val_pending);
            s_pend_ms += (now_ms() - tw0);
            const double tnow = now_ms();
            if (s_last_log == 0.0) { s_last_log = tnow; }
            else if (tnow - s_last_log >= 1000.0) {
                std::printf("[own] 1X order: batches=%llu copy_pending_at_present=%llu wait_sum=%.1fms\n",
                            static_cast<unsigned long long>(s_n),
                            static_cast<unsigned long long>(s_pend), s_pend_ms);
                std::fflush(stdout);
                s_n = 0ull; s_pend = 0ull; s_pend_ms = 0.0; s_last_log = tnow;
            }
        }
        s_last_exec_seq = 0ull;   // 1X/无 MV 后恢复时首帧自配对
        return StageResult::Ok;
    }
    HRESULT ha = h.alloc->Reset();
    HRESULT hl = SUCCEEDED(ha) ? h.list->Reset(h.alloc.Get(), nullptr) : ha;
    h.gt_pres.begin_frame();
    h.gt_pres.stamp(h.list.Get());                       // [0] 起点
    if (FAILED(ha) || FAILED(hl)) {
        if (h.fence != nullptr && h.ev != nullptr) {
            (void)h.fence->SetEventOnCompletion(h.fval, h.ev);
            (void)WaitForSingleObject(h.ev, 200);
            ha = h.alloc->Reset();
            hl = SUCCEEDED(ha) ? h.list->Reset(h.alloc.Get(), nullptr) : ha;
        }
    }
    if (FAILED(ha) || FAILED(hl)) {
        std::printf("[own] record: alloc/list reset failed hr=0x%08lX/0x%08lX\n",
                    static_cast<unsigned long>(ha), static_cast<unsigned long>(hl));
        return StageResult::Quit;
    }
    // ★ L4：B 段（Execute）必须等这一批的 scratch 拷贝落地（GPU 侧，不阻塞 CPU）。
    if (h.copy_val_pending != 0ull && h.copy_fence != nullptr) {
        h.queue->Wait(h.copy_fence.Get(), h.copy_val_pending);
    }
    // prep 的产物（up2 / local / hudTex 源）也要按 GPU 侧排序（copy 路径下是传递的，
    // 这里显式写一遍，任何一条路径漏掉都不会把半成品喂给 XeFG）。
    if (sl.prep_val != 0ull && h.prep_fence != nullptr) {
        h.queue->Wait(h.prep_fence.Get(), sl.prep_val);
    }
    // ★ 原生尺寸直喂：生产者传多大尺寸就用多大尺寸（不做上采样）。
    //   有 codec 或拿不到 ring 矩阵时回退到 up2（上采样后的副本）。
    // ★ 尺寸规则（2026-12-11）：XeFG 要求 MV 与 Depth **同尺寸**，且要与插值帧的
    //   backbuffer 对齐 —— 所以最终一律喂 **4K(W×H)**：
    //     · 生产者传的原生尺寸 == W×H  ⇒ **直通**（不做事，省一次上采样）
    //     · 更小（2K/2.5K）            ⇒ 走 up2（上采样到 W×H，MV/Depth 一起处理，保证同尺寸）
    static const bool allow_native = [] {
        const char* e = std::getenv("MGPU_OWN_NATIVE_MV");
        return (e == nullptr) || (e[0] != '0');
    }();
    ID3D12Resource* mvRes  = h.up2[sl.up_idx].mv();
    ID3D12Resource* dpRes  = h.up2[sl.up_idx].dep();
    ID3D12Resource* mvPrev = h.up2[(sl.up_idx + 3u) & 3u].mv();
    ID3D12Resource* dpPrev = h.up2[(sl.up_idx + 3u) & 3u].dep();
    bool direct = false;
    if (allow_native && h.mv_slot < h.ring.slots() &&
        !h.ring.stream_codec(mgpu::fg::xm::kStreamMv) &&
        !h.ring.stream_codec(mgpu::fg::xm::kStreamDepth) &&
        h.ssw == h.W && h.ssh == h.H) {
        ID3D12Resource* nmv = h.ring.mv(h.mv_slot);
        ID3D12Resource* ndp = h.ring.depth(h.mv_slot);
        if (nmv != nullptr && ndp != nullptr) {
            mvRes = nmv; dpRes = ndp; mvPrev = nullptr; dpPrev = nullptr;
            direct = true;
        }
    }
    // C-1：码流 + 100% 传输：解码后的 local 已是 W×H -> 直接 tag，跳过 up2
    //   ★ 2026-12-12 对齐 lock_frame：本地纹理**每槽一份**，所以这里按 `sl.mv_slot` 取，
    //     previous 用 `sl.prev_slot`（不再用奇偶 ±1 猜）。
    if (!direct && allow_native && h.ssw == h.W && h.ssh == h.H &&
        h.ring.mv_local_at(sl.mv_slot) != nullptr && h.ring.depth_local_at(sl.mv_slot) != nullptr) {
        mvRes = h.ring.mv_local_at(sl.mv_slot);
        dpRes = h.ring.depth_local_at(sl.mv_slot);
        // ★ 2026-12-11：**必须给上一帧的 MV/Depth**。原来置 nullptr ⇒ 库拿到
        //   "previous MV = current MV" ⇒ 按"没有运动"插值 ⇒ 错位/重影（真机确认）。
        mvPrev = h.ring.mv_local_at(sl.prev_slot);
        dpPrev = h.ring.depth_local_at(sl.prev_slot);
        if (mvPrev == nullptr || dpPrev == nullptr) { mvPrev = mvRes; dpPrev = dpRes; }
        direct = true;
    }

    // ★ 2026-12-16（v2 miss DEGRADED）：最后验证成功槽的 MV/depth + FFX OF
    //   （当前颜色 + depth 引导）生成更新运动场；失败则回退 last-slot MV/depth。
    bool of_fb_used = false;
    if (sl.fallback_degraded && h.ssw == h.W && h.ssh == h.H) {
        ID3D12Resource* const last_mv = h.ring.mv_local_at(sl.mv_slot);
        ID3D12Resource* const last_dp = h.ring.depth_local_at(sl.mv_slot);
        if (last_mv != nullptr && last_dp != nullptr && sl.sink != nullptr) {
            if (!h.of_fb.ready()) {
                if (!h.of_fb.init(h.dev.Get(), h.W, h.H)) {
                    static bool told_of_fail = false;
                    if (!told_of_fail) {
                        told_of_fail = true;
                        std::printf("[of] fallback unavailable -> last-slot MV/depth only\n");
                        std::fflush(stdout);
                    }
                }
            }
            if (h.of_fb.ready() &&
                h.of_fb.record(h.list.Get(), sl.sink, h.colour_mode_force,
                               last_dp, sl.mv_slot)) {
                mvRes = h.of_fb.mv();
                dpRes = last_dp;
                of_fb_used = true;
                ++h.n_of_fb_ok;
            } else {
                ++h.n_of_fb_fail;
                mvRes = last_mv;
                dpRes = last_dp;
            }
        }
    }

    // ★ 2026-12-12 诊断：槽位是否真的推进、本地纹理是否每槽独立（每 240 批一行）
    {
        static int dbg_slot_n = 0;
        if ((++dbg_slot_n % 240) == 0) {
            std::printf("[own] slots: nsl=%u mv_slot=%u prev_slot=%u up_idx=%u | local0=%p used=%p prev=%p\n"
                        "            qpc[0..3]=%llu %llu %llu %llu pub[0..3]=%llu %llu %llu %llu\n",
                        h.ring.slots(), sl.mv_slot, sl.prev_slot, sl.up_idx,   /*gen see below*/
                        static_cast<void*>(h.ring.mv_local_at(0u)),
                        static_cast<void*>(mvRes), static_cast<void*>(mvPrev),
                        static_cast<unsigned long long>(h.ring.frame_qpc_ms(0u)),
                        static_cast<unsigned long long>(h.ring.frame_qpc_ms(1u)),
                        static_cast<unsigned long long>(h.ring.frame_qpc_ms(2u)),
                        static_cast<unsigned long long>(h.ring.frame_qpc_ms(3u)),
                        static_cast<unsigned long long>(h.ring.published()),
                        static_cast<unsigned long long>(h.mv_seq),
                        static_cast<unsigned long long>(h.pair_last_seq),
                        static_cast<unsigned long long>(h.cap_qpc_ms));
            std::printf("[own] ctrl: gen=%u session=%llu head=%llu unsupported=%u data_name=%s\n",
                        h.ring.generation(),
                        static_cast<unsigned long long>(h.ring.session()),
                        static_cast<unsigned long long>(h.ring.head()),
                        h.ring.unsupported() ? 1u : 0u, h.ring.data_name());
            std::fflush(stdout);
            std::fflush(stdout);
        }
    }
    // ★ 2026-12-19：MV/DP 纹理尺寸按**实际资源**传给 XeFG（MV_SCALE_PCT<100 时槽更小；
    //   之前硬写 W×H 会把 1267×712 的 MV 当 4K 传给库 ⇒ 降档的 Execute 收益失效）。
    unsigned mw = h.W, mh = h.H, dw = h.W, dh = h.H;
    if (mvRes != nullptr) {
        const D3D12_RESOURCE_DESC md = mvRes->GetDesc();
        if (md.Width != 0ull && md.Height != 0u) {
            mw = static_cast<unsigned>(md.Width); mh = static_cast<unsigned>(md.Height);
        }
    }
    if (dpRes != nullptr) {
        const D3D12_RESOURCE_DESC dd = dpRes->GetDesc();
        if (dd.Width != 0ull && dd.Height != 0u) {
            dw = static_cast<unsigned>(dd.Width); dh = static_cast<unsigned>(dd.Height);
        }
    }
    (void)direct;

    ID3D12Resource* hudCur = (sl.hud_ok && h.hud.out != nullptr) ? h.hud.out.Get() : nullptr;
    // ★ 相机常量（与 library 路径同源： ring.camera + frame_meta 补齐）
    mgpu::fg::XefgFrameConstants kconsts{};
    {
        mgpu::fg::XefgConstConfig xcfg{};
        const mgpu::fg::CameraFrame cam = h.ring.camera(sl.mv_slot);
        kconsts = mgpu::fg::make_xefg_constants(cam, xcfg);
        mgpu::fg::xm::XmFrameShared fm{};
        if (h.ring.frame_meta(sl.mv_slot, &fm)) {
            // ★ 2026-12-15（真机伪影根因）：**帧元数据优先**。
            if (fm.mv_scale_x > 0.0f) { kconsts.mv_scale_x = fm.mv_scale_x; }
            if (fm.mv_scale_y > 0.0f) { kconsts.mv_scale_y = fm.mv_scale_y; }
            // ★ 2026-12-19：mv_scale 归一到**输出版**（mvecScale × outputW/renderW）。
            //   producer 的 mv_scale = mvecScale × 游戏 MV 纹理宽 ≈ mvecScale×render_w；
            //   这样 MV_SCALE_PCT<100（槽被重采样变小）时仍保持正确的像素位移缩放。
            if (fm.mv_scale_x > 0.0f && fm.render_w != 0u && fm.render_w != h.W) {
                kconsts.mv_scale_x = fm.mv_scale_x *
                    (static_cast<float>(h.W) / static_cast<float>(fm.render_w));
            }
            if (fm.mv_scale_y > 0.0f && fm.render_h != 0u && fm.render_h != h.H) {
                kconsts.mv_scale_y = fm.mv_scale_y *
                    (static_cast<float>(h.H) / static_cast<float>(fm.render_h));
            }
            kconsts.jitter_x = fm.jitter_x;
            kconsts.jitter_y = fm.jitter_y;
        }
    }
    if (of_fb_used) {
        // OF MV 按 lock_frame 约定：XeFG 乘以 OF 输出纹理尺寸。
        kconsts.mv_scale_x = static_cast<float>(h.W);
        kconsts.mv_scale_y = static_cast<float>(h.H);
    }
    host_consts_apply_env(kconsts);
    // ★ 2026-12-12 诊断②：读回**生产者的槽**前 16 字节（码流模式下它是 buffer），
    //   与 `mv_local_` 的读数一起判定：槽里有数据 ⇒ 消费者解码坏了；槽里全 0 ⇒ 生产者没发。
    {
        static const bool d_on = [] {
            const char* e = std::getenv("MGPU_OWN_DIAG");
            return (e != nullptr) && (e[0] == '1');
        }();
        static int d_n = 0;
        if (d_on && d_n >= 0 && (++d_n % 240) == 130) {
            ID3D12Resource* slotbuf = h.ring.slot_mv(sl.mv_slot);
            if (slotbuf != nullptr) {
                D3D12_HEAP_PROPERTIES hp{};
                hp.Type = D3D12_HEAP_TYPE_READBACK;
                D3D12_RESOURCE_DESC rd{};
                rd.Dimension = D3D12_RESOURCE_DIMENSION_BUFFER;
                rd.Width = 512; rd.Height = 1; rd.DepthOrArraySize = 1; rd.MipLevels = 1;
                rd.Format = DXGI_FORMAT_UNKNOWN; rd.SampleDesc.Count = 1;
                rd.Layout = D3D12_TEXTURE_LAYOUT_ROW_MAJOR;
                Microsoft::WRL::ComPtr<ID3D12Resource> rb;
                Microsoft::WRL::ComPtr<ID3D12CommandAllocator> ra;
                Microsoft::WRL::ComPtr<ID3D12GraphicsCommandList> rl;
                Microsoft::WRL::ComPtr<ID3D12Fence> rf;
                HANDLE rev = nullptr;
                if (SUCCEEDED(h.dev->CreateCommittedResource(&hp, D3D12_HEAP_FLAG_NONE, &rd,
                        D3D12_RESOURCE_STATE_COPY_DEST, nullptr, IID_PPV_ARGS(&rb))) &&
                    SUCCEEDED(h.dev->CreateCommandAllocator(D3D12_COMMAND_LIST_TYPE_DIRECT,
                                                            IID_PPV_ARGS(&ra))) &&
                    SUCCEEDED(h.dev->CreateCommandList(0, D3D12_COMMAND_LIST_TYPE_DIRECT,
                                                       ra.Get(), nullptr, IID_PPV_ARGS(&rl))) &&
                    SUCCEEDED(h.dev->CreateFence(0, D3D12_FENCE_FLAG_NONE, IID_PPV_ARGS(&rf)))) {
                    rev = CreateEventW(nullptr, FALSE, FALSE, nullptr);
                    D3D12_RESOURCE_BARRIER b{};
                    b.Type = D3D12_RESOURCE_BARRIER_TYPE_TRANSITION;
                    b.Transition.pResource = slotbuf;
                    b.Transition.Subresource = D3D12_RESOURCE_BARRIER_ALL_SUBRESOURCES;
                    b.Transition.StateBefore = D3D12_RESOURCE_STATE_COMMON;
                    b.Transition.StateAfter  = D3D12_RESOURCE_STATE_COPY_SOURCE;
                    rl->ResourceBarrier(1, &b);
                    rl->CopyBufferRegion(rb.Get(), 0, slotbuf, 0, 16);
                    b.Transition.StateBefore = D3D12_RESOURCE_STATE_COPY_SOURCE;
                    b.Transition.StateAfter  = D3D12_RESOURCE_STATE_COMMON;
                    rl->ResourceBarrier(1, &b);
                    if (SUCCEEDED(rl->Close())) {
                        ID3D12CommandList* ls2[1] = { rl.Get() };
                        h.queue->ExecuteCommandLists(1, ls2);
                        (void)h.queue->Signal(rf.Get(), 1);
                        if (rev != nullptr && rf->GetCompletedValue() < 1) {
                            (void)rf->SetEventOnCompletion(1, rev);
                            (void)WaitForSingleObject(rev, 1000);
                        }
                        void* mp = nullptr;
                        if (SUCCEEDED(rb->Map(0, nullptr, &mp)) && mp != nullptr) {
                            const uint32_t* u = static_cast<const uint32_t*>(mp);
                            std::printf("[diag2] producer slot %u (codec=%u %ux%u): "
                                        "bytes=%08X %08X %08X %08X\n",
                                        sl.mv_slot,
                                        h.ring.stream_codec(mgpu::fg::xm::kStreamMv) ? 1u : 0u,
                                        h.ring.stream_width(mgpu::fg::xm::kStreamMv),
                                        h.ring.stream_height(mgpu::fg::xm::kStreamMv),
                                        u[0], u[1], u[2], u[3]);
                            std::fflush(stdout);
                            rb->Unmap(0, nullptr);
                        }
                    }
                    if (rev != nullptr) { CloseHandle(rev); }
                }
                d_n = -1;   // 只做一次
            }
        }
    }
    // 诊断接线：把 4 个 parity 的本地 MV 交给 presenter（批末读回用；无开销）
    {
        const void* mvq[4] = { h.ring.mv_local_at(0u), h.ring.mv_local_at(1u),
                               h.ring.mv_local_at(2u), h.ring.mv_local_at(3u) };
        mgpu::host::own_presenter_set_diag_mv(own, mvq, 4u);
    }
    // ★★ 2026-12-12 修复：own 路径漏了 `frame_render_ms`（库路径一直有）。
    //   它是"这一批 k 帧要摊开的时长"；为 0 时 XeFG 认为这 k 帧没有时间跨度 ⇒
    //   **输出退化成同一帧**（真机症状：看起来像把一帧重复了 3 次）。
    {
        double d_ms = (lc.period > 0.5) ? lc.period : 16.7;
        if (h.game_mode) {
            const double ivm = lc.iv.median();
            if (ivm > 0.05) { d_ms = ivm; }
        }
        const uint32_t kk = (h.fg_k > 1u) ? h.fg_k : 1u;
        const double kmin_ms = static_cast<double>(kk) * 1000.0 / 120.0;
        if (d_ms < kmin_ms) { d_ms = kmin_ms; }
        kconsts.frame_render_ms = static_cast<float>(d_ms);
    }
    // ★ 2026-12-12 诊断③：把所有喂给 XeFG 的参数印一次（常量 + 资源指针）
    {
        static const bool d_on = [] {
            const char* e = std::getenv("MGPU_OWN_DIAG");
            return (e != nullptr) && (e[0] == '1');
        }();
        static int d_n = 0;
        if (d_on && ++d_n == 120) {
            {
                mgpu::fg::xm::XmFrameShared fmd{};
                const bool fmd_ok = h.ring.frame_meta(sl.mv_slot, &fmd);
                std::printf("[diag3] fm.mv_scale=(%.4f,%.4f) ok=%d\n",
                            static_cast<double>(fmd.mv_scale_x), static_cast<double>(fmd.mv_scale_y),
                            fmd_ok ? 1 : 0);
            }
            std::printf("[diag3] consts: mv_scale=(%.4f,%.4f) jitter=(%.4f,%.4f) "
                        "render_ms=%.2f view0=%.3f proj0=%.3f proj5=%.3f\n",
                        static_cast<double>(kconsts.mv_scale_x),
                        static_cast<double>(kconsts.mv_scale_y),
                        static_cast<double>(kconsts.jitter_x),
                        static_cast<double>(kconsts.jitter_y),
                        static_cast<double>(kconsts.frame_render_ms),
                        static_cast<double>(kconsts.view[0]),
                        static_cast<double>(kconsts.projection[0]),
                        static_cast<double>(kconsts.projection[5]));
            std::printf("[diag3] exec: mv=%p dp=%p mvPrev=%p dpPrev=%p hud=%p up_idx=%u\n",
                        static_cast<void*>(mvRes), static_cast<void*>(dpRes),
                        static_cast<void*>(mvPrev), static_cast<void*>(dpPrev),
                        static_cast<void*>(hudCur), sl.up_idx);
            std::fflush(stdout);
        }
    }
    h.gt_pres.stamp(h.list.Get());                       // [1] copy+tag 之后
    // ★ 2026-12-15（动态 k）：本批 Execute 前把 host 生效的 k 下发 OwnPresenter。
    //   h.fg_k<=1（自动档 MEASURE/1X 占位）时传 2；真正的 1X 呈现由 present 的 realOnly 降为 1 帧。
    {
        const unsigned okk = (h.fg_k >= 2) ? static_cast<unsigned>(h.fg_k) : 2u;
        (void)mgpu::host::own_presenter_set_k(own, okk);
    }
    if (!sl.fallback_degraded && sl.mv_seq != 0ull && s_last_exec_seq != 0ull &&
        sl.mv_seq != s_last_exec_seq + 1ull) {
        mgpu::host::own_presenter_set_force_self_pair(own, true);
        static uint32_t gap_n = 0u; ++gap_n;
        if ((gap_n <= 5u) || ((gap_n % 60u) == 0u)) {
            std::printf("[own] pair gap seq %llu -> %llu : self-pair (no interp this batch, gap_n=%u)\n",
                        static_cast<unsigned long long>(s_last_exec_seq),
                        static_cast<unsigned long long>(sl.mv_seq), gap_n);
            std::fflush(stdout);
        }
    }
    s_last_exec_seq = sl.mv_seq;
    const bool ok = mgpu::host::own_presenter_execute(
        own, h.list.Get(), sl.own_real, dpRes, mvRes, dpPrev, mvPrev,
        mw, mh, dw, dh, hudCur, nullptr, &kconsts);
    h.gt_pres.stamp(h.list.Get());                       // [2] execute 之后
    h.gt_pres.resolve(h.list.Get());
    const HRESULT hcl = h.list->Close();
    if (FAILED(hcl)) {
        std::printf("[own] record: list Close hr=0x%08lX\n",
                    static_cast<unsigned long>(hcl));
        std::fflush(stdout);
        return StageResult::Quit;
    }
    host_stage("present-exec");
    ID3D12CommandList* ls[1] = { h.list.Get() };
    h.queue->ExecuteCommandLists(1, ls);
    ++h.fval;
    (void)h.queue->Signal(h.fence.Get(), h.fval);
    h.fval_prev_b = h.fval;      // ★ L4：下一批的 copy 队列要等这个值（旧读者结束）
    sl.submitted = true;
    if (!ok) {
        std::printf("[own] Execute failed result=%d\n",
                    mgpu::host::own_presenter_last_result(own));
        std::fflush(stdout);
    }
    return StageResult::Ok;
}

StageResult stage_record_submit(LoopState& lc, PrepSlot& sl) {
    HostCtx& h = lc.h;
    InputIntervalRing& iv = lc.iv;
    const bool no_bar = lc.no_bar;
    const double period = lc.period;
    // ★ 路线 A / S2（R3-第6项）：**双缓冲命令槽** —— 只等"两批之前"那次提交。
    //   h.alloc/h.list 是**呈现侧独有**（§3.2），所以这一块从 prepare 搬到这里；
    //   位置在 mv_ok 判定之前 ⇒ 每迭代的交换/等待顺序与搬家前完全一致。
    //   交换 ComPtr 之后，下面所有 h.alloc / h.list 的使用自动落到新槽位。
    //   交换 ComPtr 之后，下面所有 h.alloc / h.list 的使用自动落到新槽位。
    if (h.prep_ahead && h.alloc2 != nullptr && h.list2 != nullptr) {
        h.alloc_slot ^= 1u;
        h.alloc.Swap(h.alloc2);
        h.list.Swap(h.list2);
        const uint64_t need = h.fval_slot[h.alloc_slot];
        if (need != 0ull && h.ev != nullptr && h.fence->GetCompletedValue() < need) {
            const double ta = now_ms();
            h.fence->SetEventOnCompletion(need, h.ev);
            (void)WaitForSingleObject(h.ev, 100);
            h.loop_sum_alloc += (now_ms() - ta);
        }
    } else if (h.fval > 0ull && h.ev != nullptr && h.fence->GetCompletedValue() < h.fval) {
        // 单槽回退（MGPU_PREP_AHEAD=0）：保持旧行为
        h.fence->SetEventOnCompletion(h.fval, h.ev);
        (void)WaitForSingleObject(h.ev, 100);
    }

    // ★ 缺 MV 的帧不能给 XeFG（-4）：ack 掉、不提交，下一轮再来。
    //   R2 起这条判据在**呈现侧**（原在 prep 块尾）：本帧已经交了槽，必须被消费掉，
    //   否则深度 1 会把下一批永久堵住。位置与原文一致（alloc Reset 之前）。
    if (!sl.mv_ok) {
        h.ring.ack(sl.mv_seq);
        ++h.frame;
        return StageResult::Skip;
    }

    // ★ 颜色桥还没出第一帧（MV/acquire 先到，flip queue 关闭时最容易撞上）⇒ 丢这一批。
    //   **必须在 alloc/list Reset 之前判定**：否则 list 已经被打开却没有 Close/提交，
    //   下一次 alloc->Reset() 会返回 E_FAIL(0x80004005)，整个 segment 直接终止
    //   （真机 2026-12-10 抓到：present p50 38ms 那一轮的前一次运行就是这样 frames=0）。
    if (h.game_mode && sl.sink == nullptr) {
        if (++h.n_sink_null < 300u) { return StageResult::Skip; }
        std::printf("[host] colour sink missing for %u batches -> abort\n", h.n_sink_null);
        return StageResult::Quit;
    }
    h.n_sink_null = 0u;

    HRESULT ha = h.alloc->Reset();
    HRESULT hl = SUCCEEDED(ha) ? h.list->Reset(h.alloc.Get(), nullptr) : ha;
    if (FAILED(ha) || FAILED(hl)) {
        // ★ 一次性补救（真机 2026-12-10）：上一批 GPU 还没跑完时 Reset 返回 E_FAIL。
        //   等一次 fence 再重试；仍失败才判真错。一次瞬态不该终止整个 segment。
        if (h.fence != nullptr && h.ev != nullptr) {
            (void)h.fence->SetEventOnCompletion(h.fval, h.ev);
            (void)WaitForSingleObject(h.ev, 200);
            ha = h.alloc->Reset();
            hl = SUCCEEDED(ha) ? h.list->Reset(h.alloc.Get(), nullptr) : ha;
        }
    }
    if (FAILED(ha) || FAILED(hl)) {
        std::printf("[host] alloc/list reset failed hr=0x%08lX/0x%08lX\n",
                    static_cast<unsigned long>(ha), static_cast<unsigned long>(hl));
        print_removed_reason(h, "reset");
        dump_d3d12_messages(h.dev.Get(), "reset");
        return StageResult::Quit;
    }
    // 本帧要写的后缓冲（从 prep 段搬过来：后缓冲属于呈现侧，§3.2）。
    //   取"当前"后缓冲 —— 本函数内还没有 Present，所以与搬来之前是同一个值。
    // 后缓冲索引：**直接用链的权威值**（此刻本批还没 Present，索引就是我们要写的那个）。
    //   ⚠ 不要用"上一批 + k"去预测：库在 Present 期间会轮转 k 个缓冲，
    //     我们并发写会撞上正在显示的缓冲 → 画面错乱（真机 2026-12-10 复现并回滚）。
    const uint32_t idx = (h.swap3 != nullptr) ? h.swap3->GetCurrentBackBufferIndex() : 0u;
    if (idx >= h.bufs) {
        std::printf("[host] bad backbuffer index %u\n", idx);
        return StageResult::Quit;
    }
    sl.bb_idx = idx;
    // 本帧的 XeFG present_id（tag 与 present 必须用同一个；§6.4-8）
    //   R1：id 也落进槽（`sl.fg_pid`）—— tag 与 present 读同一份，R3 后不依赖
    //   线程局部量。这里仍以 0 起步：未开 FG 时 present 心跳要写 0（与拆分前一致）。
    // prep 的产物（sink / up.mv() / up.dep()）必须就绪：在 present 队列上排一次
    //   GPU 侧 wait（不阻塞 CPU，§6.4-2）。放在这里对 game / test 两条路都成立。
    if (sl.prep_val != 0ull && h.prep_fence != nullptr) {
        h.queue->Wait(h.prep_fence.Get(), sl.prep_val);
    }
    uint32_t fg_pid_this = 0;
    if (h.game_mode) {
        // ---- P1：颜色桥（WGC -> sink），再把 sink 拷进后缓冲 ----
        // 颜色 convert 已在 prep 队列上做完（见上），这里只把 sink 拷进后缓冲。
        //   R1：sink 来自槽（本帧 convert 真的写的那一张），不再读 colour.sink。
        ID3D12Resource* sink = sl.sink;   // 已在上方（Reset 之前）校验过非空
        auto bar_res = [&](ID3D12Resource* r, D3D12_RESOURCE_STATES a,
                           D3D12_RESOURCE_STATES b) {
            if (r == nullptr || a == b) { return; }
            D3D12_RESOURCE_BARRIER t2{};
            t2.Type = D3D12_RESOURCE_BARRIER_TYPE_TRANSITION;
            t2.Transition.pResource = r;
            t2.Transition.Subresource = D3D12_RESOURCE_BARRIER_ALL_SUBRESOURCES;
            t2.Transition.StateBefore = a;
            t2.Transition.StateAfter = b;
            h.list->ResourceBarrier(1, &t2);
        };
        bar_res(sink, D3D12_RESOURCE_STATE_COMMON, D3D12_RESOURCE_STATE_COPY_SOURCE);
        barrier_to(h, idx, D3D12_RESOURCE_STATE_COPY_DEST);
        D3D12_TEXTURE_COPY_LOCATION sc{};
        sc.pResource = sink;
        sc.Type = D3D12_TEXTURE_COPY_TYPE_SUBRESOURCE_INDEX;
        sc.SubresourceIndex = 0;
        D3D12_TEXTURE_COPY_LOCATION dc{};
        dc.pResource = h.backbuf[idx].Get();
        dc.Type = D3D12_TEXTURE_COPY_TYPE_SUBRESOURCE_INDEX;
        dc.SubresourceIndex = 0;
        const D3D12_BOX box{ 0, 0, 0, h.W, h.H, 1 };
        h.list->CopyTextureRegion(&dc, 0, 0, 0, &sc, &box);
        bar_res(sink, D3D12_RESOURCE_STATE_COPY_SOURCE, D3D12_RESOURCE_STATE_COMMON);
        // HUDless 重建（v3 §27.8）：present(sink) + UI 支撑域 patch -> hud.out，
        //   随后 tag 成 HUDLESS_COLOR，XeFG 走 mode 4（UI 不参与插值）。
        if (false) {   // HUDless 已移到 prep 队列（v3 的 A 侧），这里只剩 tag
            ID3D12Resource* patch = h.ring.ui(sl.mv_slot);
            // §27.9：UI 支撑域是码流时，先解码到本地 R10 纹理再交给重建
            if (patch != nullptr && h.ring.stream_codec(mgpu::fg::xm::kStreamUi)) {
                if (!h.ui_local) {
                    D3D12_RESOURCE_DESC ud{};
                    ud.Dimension = D3D12_RESOURCE_DIMENSION_TEXTURE2D;
                    ud.Width = h.W; ud.Height = h.H;
                    ud.DepthOrArraySize = 1; ud.MipLevels = 1;
                    ud.Format = DXGI_FORMAT_R10G10B10A2_UNORM;
                    ud.SampleDesc.Count = 1;
                    ud.Layout = D3D12_TEXTURE_LAYOUT_UNKNOWN;
                    // typed 解码写 UAV（同 host_pipeline：缺 flag -> INVALID_CALL）
                    ud.Flags = D3D12_RESOURCE_FLAG_ALLOW_UNORDERED_ACCESS;
                    D3D12_HEAP_PROPERTIES hp{};
                    hp.Type = D3D12_HEAP_TYPE_DEFAULT;
                    hp.CreationNodeMask = 1; hp.VisibleNodeMask = 1;
                    (void)h.dev->CreateCommittedResource(
                        &hp, D3D12_HEAP_FLAG_NONE, &ud, D3D12_RESOURCE_STATE_COMMON,
                        nullptr, IID_PPV_ARGS(&h.ui_local));
                }
                if (h.ui_local != nullptr &&
                    decode_codec_slot(h, h.list.Get(), patch, h.ui_local.Get(),
                                      h.W, h.H)) {
                    patch = h.ui_local.Get();
                } else {
                    patch = nullptr;   // 解码不了就不 tag（宁可不糊也不喂错）
                }
            }
            if (patch != nullptr) {
                h.hud.record(h.list.Get(), h.dev.Get(), sink, patch);
            }
        }
    } else {
        barrier_to(h, idx, D3D12_RESOURCE_STATE_RENDER_TARGET);
        // 背景每"半秒"换一次亮度：肉眼可确认画面确实在更新，又不干扰亮条判读
        const float bg = ((h.frame / 60ull) & 1ull) ? 0.020f : 0.032f;
        const float clear[4] = { bg, bg * 0.8f, bg * 1.6f, 1.0f };
        D3D12_CPU_DESCRIPTOR_HANDLE rtv =
            h.rtv_heap->GetCPUDescriptorHandleForHeapStart();
        rtv.ptr += static_cast<SIZE_T>(idx) * h.rtv_size;
        h.list->ClearRenderTargetView(rtv, clear, 0, nullptr);
        if (!no_bar) {
            barrier_to(h, idx, D3D12_RESOURCE_STATE_COPY_DEST);
            // 亮条 x = present 计数 × 16px：**每次 Present 都移动**，漏一次就看见跳步
            const uint32_t span = (h.W > h.bar_w) ? (h.W - h.bar_w) : 1u;
            const uint32_t bx = static_cast<uint32_t>((h.frame * 16ull) % span);
            D3D12_TEXTURE_COPY_LOCATION dst{};
            dst.pResource = h.backbuf[idx].Get();
            dst.Type = D3D12_TEXTURE_COPY_TYPE_SUBRESOURCE_INDEX;
            // ★ 每个后缓冲是**独立资源**（单 subresource），所以这里恒为 0。
            //   写成 idx 会让 idx=1,2 时变成"1 个子资源的纹理的第 2 个子资源"= 非法，
            //   驱动侧直接丢设备（实测 Present -> 0x887A0005 DEVICE_REMOVED）。
            dst.SubresourceIndex = 0;
            D3D12_TEXTURE_COPY_LOCATION src{};
            src.pResource = h.bar.Get();
            src.Type = D3D12_TEXTURE_COPY_TYPE_PLACED_FOOTPRINT;
            src.PlacedFootprint = h.bar_fp;
            D3D12_BOX box{ 0, 0, 0, h.bar_w, h.H, 1 };
            h.list->CopyTextureRegion(&dst, bx, 0, 0, &src, &box);
        }
    }
    // ---- P2b：MV/Depth 已在 prep 队列上做完（槽 -> 本地 -> 上采样）----
    //   这里不需要再动 h.list：tag 会在下面用 up.mv()/up.dep()。
    (void)0;
    barrier_to(h, idx, D3D12_RESOURCE_STATE_PRESENT);
    // ---- P2：XeFG 的 tag 必须在 list **还开着**时打（MV/Depth 要带真实 list）----
    if (h.fg_on) {
        fg_pid_this = static_cast<uint32_t>(++h.fg_pid);
        sl.fg_pid = fg_pid_this;          // R1：tag 与 present 共用槽里这一份
        (void)tag_backbuffer_rect(h.fg, fg_pid_this, h.W, h.H);
        // R1：本帧要不要 tag MV/Depth 由**准备侧**判定（slot.tag_mv，§6.4-6），
        //     呈现侧不再自己重算一遍 —— 两处判据一旦漂移就会喂坏 MV 给 XeFG。
        if (sl.tag_mv) {
            // ★ 2026-12-11：100% 传输（`ssw==W && ssh==H`）时 **up2 不参与**
            //   （stage_prepare 跳过恒等上采样，解码直写 mv_local_/depth_local_）。
            //   库路径原来无条件 tag `h.up2[...]` ⇒ 交给 XeFG 的是从没写过的纹理
            //   ⇒ present 返回 **-4**（缺 MV/Depth）⇒ **完全不插帧**，屏上就是原生帧率。
            //   这里和 own 路径的 "C-1 直通" 保持同一判据。
            ID3D12Resource* mvTagT = h.up2[sl.up_idx].mv();
            ID3D12Resource* dpTagT = h.up2[sl.up_idx].dep();
            if (h.ssw == h.W && h.ssh == h.H &&
                h.ring.mv_local_at(sl.mv_slot) != nullptr &&
                h.ring.depth_local_at(sl.mv_slot) != nullptr) {
                mvTagT = h.ring.mv_local_at(sl.mv_slot);
                dpTagT = h.ring.depth_local_at(sl.mv_slot);
            }
            // 真 MV/Depth：上采样到输出尺寸后 tag（XeFG 要求与 colour 同尺寸）
            (void)tag_res(h.fg, h.list.Get(), fg_pid_this, mvTagT,
                          XEFG_SWAPCHAIN_RES_MOTION_VECTOR);
            (void)tag_res(h.fg, h.list.Get(), fg_pid_this, dpTagT,
                          XEFG_SWAPCHAIN_RES_DEPTH);
            // HUDless：UI 不参与插值（v3 §27.8 mode 4）。
            //   ★ 判据改成 slot.hud_ok（= 本帧**真的**重建出了 hud.out）：原来这里查
            //     ui_valid，解码失败时会 tag 上一帧的旧 hud.out（§6.4-7 明确禁止）。
            if (sl.hud_ok) {
                (void)tag_res(h.fg, h.list.Get(), fg_pid_this, h.hud.out.Get(),
                              XEFG_SWAPCHAIN_RES_HUDLESS_COLOR);
            }
        } else if (h.fg_k > 1 && h.fake_mv && !h.fg1x && !sl.starve1x) {
            (void)tag_res(h.fg, h.list.Get(), fg_pid_this, h.mv_tex.Get(),
                          XEFG_SWAPCHAIN_RES_MOTION_VECTOR);
            (void)tag_res(h.fg, h.list.Get(), fg_pid_this, h.dep_tex.Get(),
                          XEFG_SWAPCHAIN_RES_DEPTH);
        }
        // 帧常量（**与 v3 §27 逐行同源**，1:1）：
        //   相机 view/projection/jitter/mv_scale 来自 ring.camera(slot)，
        //   为 0 的字段用 frame_meta 补；XefgFrameConstants 与 xefg 结构同布局，
        //   所以可以直接把 &kconsts 交给 tag_constants（v3 就是这么做的）。
        //   ★ 之前这里填的是单位矩阵 + mv_scale=1 + jitter=0 —— 那是假数据，
        //     XeFG 会按错误的运动/抖动做插值（拖影/边缘抖动）。
        mgpu::fg::XefgFrameConstants kconsts{};
        {
            mgpu::fg::XefgConstConfig xcfg{};          // 与 v3 一致：全默认（不转置、符号 1）
            const mgpu::fg::CameraFrame cam = h.ring.camera(sl.mv_slot);
            kconsts = mgpu::fg::make_xefg_constants(cam, xcfg);
            mgpu::fg::xm::XmFrameShared fm{};
            if (h.ring.frame_meta(sl.mv_slot, &fm)) {
                // 同上：帧元数据优先（mv_scale 必须用 producer 的值，不能是相机默认 1.0）
                if (fm.mv_scale_x > 0.0f) { kconsts.mv_scale_x = fm.mv_scale_x; }
                if (fm.mv_scale_y > 0.0f) { kconsts.mv_scale_y = fm.mv_scale_y; }
                if (fm.mv_scale_x > 0.0f && fm.render_w != 0u && fm.render_w != h.W) {
                    kconsts.mv_scale_x = fm.mv_scale_x *
                        (static_cast<float>(h.W) / static_cast<float>(fm.render_w));
                }
                if (fm.mv_scale_y > 0.0f && fm.render_h != 0u && fm.render_h != h.H) {
                    kconsts.mv_scale_y = fm.mv_scale_y *
                        (static_cast<float>(h.H) / static_cast<float>(fm.render_h));
                }
                kconsts.jitter_x = fm.jitter_x;
                kconsts.jitter_y = fm.jitter_y;
            }
            double d_ms = (period > 0.5) ? period : 16.7;
            if (h.game_mode) {
                const double ivm = iv.median();
                if (ivm > 0.05) { d_ms = ivm; }
            }
            // v3 同源：渲染时长至少 k 个 120Hz 间隔（否则 XeFG 的 pacer 会把
            //   k 帧压进比面板更快的时间里 → 40fps x k=3 时反向拖慢输入）。
            const uint32_t kk = (h.fg_k > 1u) ? h.fg_k : 1u;
            const double kmin_ms = static_cast<double>(kk) * 1000.0 / 120.0;
            if (d_ms < kmin_ms) { d_ms = kmin_ms; }
            kconsts.frame_render_ms = static_cast<float>(d_ms);
            // P29（VRR 版）：sourcePeriodNs = 本批 k 帧要摊的时长 d_ms（= 已喂的 frameRenderTime），
            //   每个生成帧步长 = d_ms/k。与预算同源 → 不会自激（§11.3 的 VRR 形态）。
            if (h.pacing_live) {
                h.fg.pacing_set_source_period_ns(
                    static_cast<int64_t>(std::llround(d_ms * 1e6)));
            }
        }
        host_consts_apply_env(kconsts);
        (void)h.fg.tag_constants(fg_pid_this, &kconsts);
    }
    const HRESULT hcl = h.list->Close();
    if (FAILED(hcl)) {
        std::printf("[host] command list Close failed hr=0x%08lX\n",
                    static_cast<unsigned long>(hcl));
        print_removed_reason(h, "close");
        dump_d3d12_messages(h.dev.Get(), "close");
        return StageResult::Quit;
    }
    ID3D12CommandList* ls[1] = { h.list.Get() };
    h.queue->ExecuteCommandLists(1, ls);
    ++h.fval;
    (void)h.queue->Signal(h.fence.Get(), h.fval);
    // S2：记下这个槽位最近一次的 fence 值（下一轮换到该槽时只等它）
    h.fval_slot[h.alloc_slot] = h.fval;

    // 设备一旦移除，后面的 Present 只会连return同一错误：第一次就报清楚并退出。
    {
        const HRESULT rr = h.dev->GetDeviceRemovedReason();
        if (FAILED(rr)) {
            std::printf("[host] device removed right after ExecuteCommandLists\n");
            print_removed_reason(h, "execute");
            dump_d3d12_messages(h.dev.Get(), "execute");
            return StageResult::Quit;
        }
    }
    return StageResult::Ok;
}

StageResult stage_present(LoopState& lc) {
    HostCtx& h = lc.h;
    VrrConfig& vcfg = lc.vcfg;
    InputIntervalRing& iv = lc.iv;
    DurationRing& dur = lc.dur;
    double& last_present = lc.last_present;
    uint32_t& n_pres = lc.n_pres;
    uint32_t& n_fail = lc.n_fail;
    uint32_t& fail_streak = lc.fail_streak;
    const double t_prep0 = lc.t_prep0;
    const double t_prep1 = lc.t_prep1;
    const bool trace_on = lc.trace_on;
    const bool no_bar = lc.no_bar;
    const int env_present = lc.env_present;
    const double period = lc.period;      // 测试图（非 game）路径的 kmin 兜底

    // R2：从深度 1 交接里取本批（R2 单线程下就是 push 后立刻 pop；R3 起真的会阻塞
    //   等 worker 把下一批准备好）。take=false 只在 Closing 且槽为空时出现。
    PrepSlot sl{};
    const double t_take0 = now_ms();
    if (!h.pf_q.take(sl)) { return StageResult::Quit; }
    {
        const double tw = now_ms() - t_take0;
        h.sum_take += tw;
        if (tw > h.max_take) { h.max_take = tw; }
        ++h.n_take;
        // ★ 2026-12-19 P1：节点队列棘轮延迟 —— take 等待=节点欠载 ⇒ 快升档（加 1 批缓冲）；
        //   长期（8s）无等待 ⇒ 慢降档回 base。延迟边界 = 实测最大节点等待（1 批=33ms）。
        if (h.pf_ratchet_on && h.pf_thread) {
            const uint32_t cur = h.pf_q.depth();
            const double tnow = now_ms();
            if (tw > 2.0) {
                if (cur < h.pf_depth_max) {
                    const uint32_t nd = cur + 1u;
                    h.pf_q.set_depth(nd);
                    ++h.pf_ratch_up_n;
                    std::printf("[pf-ratchet] depth %u -> %u (take wait %.2fms, up=%u)\n",
                                cur, nd, tw,
                                static_cast<unsigned>(h.pf_ratch_up_n));
                    std::fflush(stdout);
                }
                h.pf_ratch_good_since_ms = tnow;
            } else {
                if (h.pf_ratch_good_since_ms == 0.0) { h.pf_ratch_good_since_ms = tnow; }
                if (cur > h.pf_depth_base && tnow - h.pf_ratch_good_since_ms > 8000.0) {
                    const uint32_t nd = cur - 1u;
                    h.pf_q.set_depth(nd);
                    ++h.pf_ratch_down_n;
                    std::printf("[pf-ratchet] depth %u -> %u (stable 8s, down=%u)\n",
                                cur, nd, static_cast<unsigned>(h.pf_ratch_down_n));
                    std::fflush(stdout);
                    h.pf_ratch_good_since_ms = tnow;
                }
            }
        }
    }
    SlotRelease rel{ h.pf_q };     // 离开本函数（Quit/Skip/正常）时一律 release
    // R3（§6.3.2 第 1 项）：h.iv_in 的**唯一写者**是呈现侧 —— 采集侧只把它
    //   暂存进槽（in_dt_ms）。放在 mv_ok 判定之前：原来自采集时就 push，
    //   缺 MV 的那一帧同样计入。
    if (sl.in_dt_ms > 0.0) { (void)h.iv_in.push(sl.in_dt_ms); }
    // ★ v4：记录/提交已由 worker 完成（`sl.submitted`）。单线程回退时现场做。
    if (!sl.submitted) {
        // S2：ours 模式用"不碰后缓冲"的记录函数（worker 没做时在这里兜底）。
        const StageResult rs = h.own_mode ? stage_record_own(lc, sl)
                                          : stage_record_submit(lc, sl);
        if (rs != StageResult::Ok) { return rs; }
    }


    const double tnow = now_ms();
    if (last_present > 0.0) { (void)iv.push(tnow - last_present); }
    last_present = tnow;

    // DPL-Pacer / 帧级 meter / buf / flip queue：每输入批喂显示卡真实翻转相位 + 交付时刻。
    if (h.pacing_live && (h.pacing_meter || h.frame_meter || h.flip_queue) && h.swap != nullptr) {
        DXGI_FRAME_STATISTICS fs{};
        const double tstat = now_ms();
        const HRESULT gs_hr0 = h.swap->GetFrameStatistics(&fs);
        h.loop_sum_stats += (now_ms() - tstat);
        if (SUCCEEDED(gs_hr0) && fs.SyncQPCTime.QuadPart != 0) {
            LARGE_INTEGER fq{};
            QueryPerformanceFrequency(&fq);
            const int64_t qpcNs = (fq.QuadPart > 0)
                ? static_cast<int64_t>(static_cast<double>(fs.SyncQPCTime.QuadPart) * 1e9 /
                                       static_cast<double>(fq.QuadPart)) : 0;
            // ★ 屏上节奏分布（2026-12-08）：vper 只是**平均**，会掩盖 burst ——
            //   "3 帧挤在 116Hz、然后一个 25ms 长空档" 的平均值仍然是 8.6ms，但人眼
            //   看到的是每批一次顿挫 + VRR 变频闪烁。这里按**真实刷新间隔**做分布统计：
            //   p50 = 常态刷新间隔，max/p50 = 1.0~1.2 说明连续；≥2 说明有整帧空档。
            {
                static int64_t vhLastQpc = 0;
                static uint32_t vhLastRefresh = 0;
                static uint32_t vhRing[256]{};
                static uint32_t vhN = 0, vhI = 0;
                const uint32_t rc = fs.SyncRefreshCount;
                if (vhLastQpc > 0 && rc > vhLastRefresh) {
                    const int64_t per = (qpcNs - vhLastQpc) / int64_t(rc - vhLastRefresh);
                    if (per > 100000 && per < 1000000000) {
                        vhRing[vhI % 256u] = static_cast<uint32_t>(per / 1000);
                        vhI = (vhI + 1u) % 256u;
                        if (vhN < 256u) { ++vhN; }
                        if (vhN >= 256u && (vhI % 256u) == 0u) {
                            uint32_t tmp[256];
                            for (uint32_t i = 0; i < vhN; ++i) { tmp[i] = vhRing[i]; }
                            for (uint32_t i = 1; i < vhN; ++i) {   // 插入排序(256)
                                const uint32_t v = tmp[i]; uint32_t j = i;
                                while (j > 0u && tmp[j - 1u] > v) { tmp[j] = tmp[j - 1u]; --j; }
                                tmp[j] = v;
                            }
                            const uint32_t p10 = tmp[vhN / 10u];
                            const uint32_t p50 = tmp[vhN / 2u];
                            const uint32_t p90 = tmp[(vhN * 9u) / 10u];
                            const uint32_t mx  = tmp[vhN - 1u];
                            std::printf("[host] vhist p10=%uus p50=%uus p90=%uus max=%uus "
                                        "spread=%.2f (n=%u)\n",
                                        p10, p50, p90, mx,
                                        p50 ? double(mx) / double(p50) : 0.0, vhN);
                            std::fflush(stdout);
                        }
                    }
                }
                vhLastQpc = qpcNs;
                vhLastRefresh = rc;
            }
            // §5.1：meter 网格周期 = **真实批间隔 / k**（短 EMA 直通），而非 1Hz 更新的
            //   period_p50 中位。波动负载下中位滞后/偏快 → 拍频 → 隔几帧漏拍(2×vblank)+dup
            //   的"稳态仍卡"；用真实间隔即可消除，稳态下真实≈中位、平滑保留。
            //   开关 MGPU_METER_GRID: trend(低频趋势+相位累加) | inst(纯真实直通) | out(period_p50) | max(名义) | buf(抖动缓冲时钟)
            static const char meter_grid_mode = [] {
                const char* e = std::getenv("MGPU_METER_GRID");
                if (e == nullptr) { return 't'; }          // 默认 trend
                if (e[0] == 'm' || e[0] == 'M') { return 'm'; }
                if (e[0] == 'o' || e[0] == 'O') { return 'o'; }
                if (e[0] == 'i' || e[0] == 'I') { return 'i'; }
                if (e[0] == 'b' || e[0] == 'B') { return 'b'; }   // 抖动缓冲时钟（网格周期不再使用）
                return 't';
            }();
            const double cap_hz_sel  = (h.sess_cap_hz >= 20u) ? static_cast<double>(h.sess_cap_hz)
                                     : (vcfg.c_max_hz > 20.0 ? vcfg.c_max_hz : 120.0);
            const double rmin_hz_sel = (vcfg.c_min_hz > 20.0 ? vcfg.c_min_hz : 48.0);
            const uint32_t k_sel = static_cast<uint32_t>(h.fg_k < 1 ? 1 : h.fg_k);
            // ★ buf/flip queue 模式：每输入批喂"交付时刻 + k"（批首要消费它）。
            //   k<2（1X/菜单/欠供直通）也要喂：时钟/outputs=1 时直接放行，不会按旧 k 压帧。
            // ★ 块 34：喂样条件不再只跟 buf_clock/flip_queue —— 任何 flip meter lane
            //   都需要"每输入批一次"的到达时刻（sw 线的率估计、os 线的网格都靠它）。
            if (h.buf_clock || h.flip_queue ||
                mgpu::fg::xefg_pacing::flip_meter_lane() != 0) {
                h.fg.pacing_set_buffer_batch(static_cast<int64_t>(std::llround(tnow * 1e6)), k_sel);
            }
            int64_t periodNs = (vcfg.c_max_hz > 0.0)
                ? static_cast<int64_t>(std::llround(1e9 / vcfg.c_max_hz)) : 0;
            if (meter_grid_mode == 't' && sl.trend_us > 1.0 && k_sel >= 2u) {
                // trend：低频趋势批间隔 /k（跟趋势、滤抖动）+ MeterPace 相位累加(去重锚)
                periodNs = mgpu::fg::meter_period_ns_from_interval(
                    sl.trend_us, k_sel, cap_hz_sel, rmin_hz_sel, periodNs);
            } else if (meter_grid_mode == 'i' && sl.batch_us > 1.0 && k_sel >= 2u) {
                // 纯真实批间隔直通（仅 FG，k≥2）
                periodNs = mgpu::fg::meter_period_ns_from_interval(
                    sl.batch_us, k_sel, cap_hz_sel, rmin_hz_sel, periodNs);
            } else if (meter_grid_mode != 'm' && h.sync != nullptr) {
                // out：period_p50 中位目标（旧行为）
                const double out_hz = mgpu::fg::meter_out_hz(
                    cap_hz_sel, static_cast<double>(h.sync->cap.period_p50_us), k_sel);
                if (out_hz > 20.0) {
                    int64_t p = static_cast<int64_t>(std::llround(1e9 / out_hz));
                    const int64_t p_fast = static_cast<int64_t>(std::llround(1e9 / cap_hz_sel));
                    const int64_t p_slow = static_cast<int64_t>(std::llround(1e9 / (cap_hz_sel * 0.80)));
                    if (p < p_fast) { p = p_fast; }
                    if (p > p_slow) { p = p_slow; }
                    periodNs = p;
                }
            }
            // B. Follow（MGPU_FOLLOW=1）：把"重锚基"从瞬时 SyncQPCTime 改成去偏后的值
            //   （减去"实际显示时刻 − 上一批目标"的中位残差），像 OptiScaler FlipMeterFollow 消系统滞后/抖动。
            int64_t fedBase = qpcNs;
            static const bool use_follow = [] {
                const char* e = std::getenv("MGPU_FOLLOW");
                return (e != nullptr) && (e[0] == '1');
            }();
            if (use_follow && periodNs > 0) {
                if (h.mf_last_base_ns > 0 && h.mf_last_period_ns > 0) {
                    const double predicted = static_cast<double>(h.mf_last_base_ns) +
                                             static_cast<double>(h.mf_last_period_ns);
                    const double res = static_cast<double>(qpcNs) - predicted;
                    if (res > -3.0 * static_cast<double>(periodNs) && res < 3.0 * static_cast<double>(periodNs)) {
                        h.mf_res[h.mf_res_i] = res;
                        h.mf_res_i = (h.mf_res_i + 1u) % 9u;
                        if (h.mf_res_n < 9u) { ++h.mf_res_n; }
                    }
                }
                if (h.mf_res_n >= 3u) {
                    double tmp[9];
                    for (uint32_t i = 0; i < h.mf_res_n; ++i) { tmp[i] = h.mf_res[i]; }
                    for (uint32_t i = 1; i < h.mf_res_n; ++i) {   // 插入排序(≤9)
                        const double v = tmp[i]; int j = static_cast<int>(i) - 1;
                        while (j >= 0 && tmp[j] > v) { tmp[j + 1] = tmp[j]; --j; }
                        tmp[j + 1] = v;
                    }
                    const double med = tmp[h.mf_res_n / 2u];
                    fedBase = qpcNs - static_cast<int64_t>(std::llround(med));
                }
                h.mf_last_base_ns = fedBase;
                h.mf_last_period_ns = periodNs;
            }
            // ★ v4 V0：非 VRR 下网格跟**名义 vblank**走（37 §3）——不再逐批把锚点
            //   拽到面板瞬时翻转（"单批晚到就移动整个网格相位"的成因之一，36 §4(b)）。
            if (h.flip_anchor) {
                h.fg.pacing_set_flip_anchor(fs.SyncRefreshCount, fedBase, periodNs);
            }
        }
    }

    // 模式：auto 用策略判定；env 1/2 强制（用于 A/B）
    PresentMode use = h.mode;
    if (env_present == 1) { use = PresentMode::Vsync; }
    else if (env_present == 2) { use = PresentMode::Tearing; }
    else if (env_present == 3) { use = PresentMode::Immediate; }   // sync=0 Present(0,0)
    // ★ v4 V1（39 §2）：先按名义 vblank 网格等到"这一格"，再提交。
    //   网格周期 = k/C（一次 Present = 一个 k 帧的批），k 由 band/gear 在 stage_pacing 决定。
    //   放在 p0 之前 ⇒ 下面的 present p50/p99 只量 Present 本身（不含我们的等待）。
    pacer_set_k(h, h.pf_k());
    pacer_wait(h);

    HRESULT hr = E_FAIL;
    const double p0 = now_ms();
    // 路线 A / S0：本迭代的关键路径分解（period 用两次 Present 入口之差，等价循环周期）
    h.loop_sum_prep   += (t_prep1 - t_prep0);
    h.loop_sum_submit += (p0 - t_prep1);
    if (h.loop_prev_p0 > 0.0) { h.loop_sum_period += (p0 - h.loop_prev_p0); }
    h.loop_prev_p0 = p0;
    if (trace_on) {
        std::printf("[trace] f=%llu present enter sync=%u flags=0x%X fg=%d\n",
                    static_cast<unsigned long long>(h.frame), present_sync(use),
                    present_flags(use, h.tearing_ok), h.fg_on ? 1 : 0);
    }
    // ★ 在 Present **之前**发布"下一批该写的后缓冲"：worker 正在（本批 Present 阻塞的
    //   这 33ms 里）记录下一批，所以"事后读"来不及。库一次 present 推进 **k 帧**
    //   ⇒ 预测 = 本批索引 + k（1X 时 k=1）。Present 之后再读真实值校正（自愈）。
    {
        const uint32_t kp = (h.fg_on && h.fg_k > 1) ? static_cast<uint32_t>(h.fg_k) : 1u;
        if (h.bufs > 0u) {
            h.bb_last.store((sl.bb_idx + kp) % h.bufs, std::memory_order_relaxed);
            h.bb_have.store(true, std::memory_order_relaxed);
        }
    }
    if (h.own_mode && h.own_presenter != nullptr) {
        // ★ S2：自持呈现 —— real 先 Present，然后 gen1..gen(k-1) 逐帧"copy 到当前后缓冲 + Present"。
        auto* own = static_cast<mgpu::host::OwnPresenter*>(h.own_presenter);
        // ★★ 2026-12-14（菜单响应慢/延迟高）：1X（生产者关 FG / MV 环饿）时只呈现真实帧一次。
        //   原来 1X 仍走 k 帧循环（k×copy + k×Present，约 k 个 vblank），每批多 25ms 延迟。
        static const bool s_force_real_only2 = []() {
            const char* e = std::getenv("MGPU_OWN_REAL_ONLY");
            return (e != nullptr) && (e[0] == '1');
        }();
        const bool real_only_now = h.mv_starve1x || h.fg1x || !h.fg_on ||
                                   h.frame_colour_only || s_force_real_only2;
        mgpu::host::own_presenter_set_real_only(own, real_only_now);
        ID3D12Resource* bbs[HostCtx::kMaxChainBuffers]{};
        const uint32_t nb = (h.bufs < HostCtx::kMaxChainBuffers) ? h.bufs : HostCtx::kMaxChainBuffers;
        for (uint32_t i = 0; i < nb; ++i) { bbs[i] = h.backbuf[i].Get(); }
        hr = mgpu::host::own_presenter_present(own, h.swap.Get(), bbs, h.bufs,
                                              sl.own_real, h.tearing_ok)
                 ? S_OK : E_FAIL;
        // ★ 2026-12-19（1X 顺序）：real-only 时 B 段早退（不 Execute、不 Signal h.fence）⇒
        //   下一批 worker 的 A 段（COPY 队列 sink→realTex）不会等本批 presenter 的
        //   realTex→后缓冲拷贝（读后写竞争）。这里补一次 Signal 并推进 fval_prev_b。
        if (hr == S_OK && real_only_now && h.fence != nullptr) {
            ++h.fval;
            (void)h.queue->Signal(h.fence.Get(), h.fval);
            h.fval_prev_b = h.fval;
        }
        // ★ 2026-12-16 延迟诊断：marker 时间 → 真帧 Present 返回（含本批 4 帧摊开）
        if (hr == S_OK && h.cap_fid != 0u) {
            const uint64_t nowm = static_cast<uint64_t>(GetTickCount64());
            const uint32_t age = static_cast<uint32_t>((nowm - (h.cap_qpc_ms & 0xFFFu)) & 0xFFFu);
            if (age < 2000u) {
                h.lat_pres_sum_ms += age; ++h.lat_pres_n;
                if (age > h.lat_pres_max) { h.lat_pres_max = age; }
            }
        }
    } else if (h.fg_on) {
        h.fg.set_present_id(sl.fg_pid);
        // ★ 路线 A / M3：把**真帧**的 Present 包起来 —— 上游据此拿到
        //   "游戏线程在这个 Present 里等了多久"（wall - CPU）作为该批 flip queue
        //   的 hold 证据，也是低延迟 sleep 的基准。End 必须在 Present 返回后、
        //   下一个 sleep 点之前。
        void* up_handle = h.upstream_pacing ? h.fg.xefg_handle() : nullptr;
        if (up_handle != nullptr) { mgpu::fg::mfg_pacing_host::begin_game_present(up_handle); }
        hr = h.fg.present(present_sync(use)) ? S_OK : E_FAIL;
        if (up_handle != nullptr) { mgpu::fg::mfg_pacing_host::end_game_present(); }
    } else {
        hr = h.swap->Present(present_sync(use), present_flags(use, h.tearing_ok));
    }
    const double dt = now_ms() - p0;
    h.loop_sum_present += dt;
    ++h.loop_n;
    if (trace_on) {
        std::printf("[trace] f=%llu present hr=0x%08lX dt=%.2fms\n",
                    static_cast<unsigned long long>(h.frame),
                    static_cast<unsigned long>(hr), dt);
    }
    if (SUCCEEDED(hr)) {
        // ★ 校正：Present 之后链的真实索引才是权威值（库可能少推进/多推进一帧）。
        //   worker 若已用预测值记录了下一批，则从**再下一批**开始生效 ⇒ 自愈。
        if (h.swap3 != nullptr && h.bufs > 0u) {
            h.bb_last.store(h.swap3->GetCurrentBackBufferIndex() % h.bufs,
                            std::memory_order_relaxed);
            h.bb_have.store(true, std::memory_order_relaxed);
        }
        dur.push(dt);
        ++n_pres;
        fail_streak = 0u;
        // P2b：这一帧真的上了屏 -> 把 xm 槽还回去（单调 ack，producer 复用）
        //   R1：seq 取自槽 —— ack 的一定是**这一批**（§3.2：ack 属于呈现侧）
        if (h.mv_on) { h.ring.ack(sl.mv_seq); }
        ack_advance(h, sl.mv_seq);      // credit：单调推进 df_presented_seq
        h.last_pres_ms = static_cast<uint64_t>(now_ms());
        // v3 同步：把 present 心跳写回 DfSync（producer 的限帧器/看门狗用它判断
        //   消费者是否还活着；不发布 pace 时它只是心跳，但 1:1 要写）。
        if (h.sync != nullptr) {
            LARGE_INTEGER qp{};
            QueryPerformanceCounter(&qp);
            h.sync->presented_qpc = static_cast<uint64_t>(qp.QuadPart);
            // ★ 2026-12-11 修复：own 模式下 `sl.fg_pid` **恒为 0**（它只在库路径的
            //   stage_record_submit 里赋值），于是 producer 的
            //   `ProducerLimiter::ack_valid_` 永远为 false ⇒ `fg_engage`/`cap_engage`
            //   双 false ⇒ **限帧器从不 engage**（真机：limcalls=32 / engoff=32），
            //   游戏自由跑到 44fps，`in` 也就永远回不到 30。
            //   这里用本批的 xm 发布序号（单调、与 credit 的 df_presented_seq 同源）。
            // ★ 用**单调计数**（配对会让 mv_seq 回溯，生产端只拿它判"还活着"）
            h.sync->presented_seq = ++h.present_seq_n;
        }
        ++h.flip;
        // ★ v4 V1：这一格用掉了 ⇒ 推进网格（迟到就滑格，绝不补帧）
        pacer_advance(h);
        if (h.frame == 0ull) {
            std::printf("[host] first present ok (mode=%s sync=%u flags=0x%X)\n",
                        present_mode_name(use), present_sync(use),
                        present_flags(use, h.tearing_ok));
        }
    } else {
        ++n_fail;
        ++fail_streak;
        if (hr == DXGI_ERROR_DEVICE_REMOVED || hr == DXGI_ERROR_DEVICE_HUNG ||
            hr == DXGI_ERROR_DEVICE_RESET) {
            std::printf("[host] Present hr=0x%08lX -> abort immediately\n",
                        static_cast<unsigned long>(hr));
            print_removed_reason(h, "present");
            dump_d3d12_messages(h.dev.Get(), "present");
            return StageResult::Quit;
        }
        if (fail_streak == 1u) {
            std::printf("[host] Present(hr=0x%08lX) failed: mode=%s sync=%u flags=0x%X\n",
                        static_cast<unsigned long>(hr), present_mode_name(use),
                        present_sync(use), present_flags(use, h.tearing_ok));
        }
        if (fail_streak >= 8u) {
            std::printf("[host] Present failed %u times in a row -> abort\n", fail_streak);
            print_removed_reason(h, "present-streak");
            dump_d3d12_messages(h.dev.Get(), "present-streak");
            return StageResult::Quit;
        }
    }
    ++h.frame;
    return StageResult::Ok;
}

}  // namespace mgpu::host
