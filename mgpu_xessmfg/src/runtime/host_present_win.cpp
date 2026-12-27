// ============================================================================
//  mgpu_xessmfg / runtime / host_present_win.cpp
//
//  **呈现面**：从 PrepSlot 取一帧 → 后缓冲 list + tag → 提交 → 等 vblank 格 →
//  Present → ack/credit/心跳。
//  所有权：alloc/list、后缓冲、vpll/网格、pacer_* 全在这里。
// ============================================================================
#include "mgpu/runtime/host_ctx.h"
#include "mgpu/runtime/own_presenter_win.h"
#include "mgpu/fg/xefg_scene_detour_win.h"
#include "mgpu/runtime/trace_sink.h"   // ★ 2026-12-21 P0 埋点：每批 trace / 事件
#include "mgpu/runtime/k_ceiling.h"
#include "mgpu/runtime/gpu_busy_dxgk.h"   // ★★ 2026-12-27 DXGK 每进程真实 GPU 忙时（引擎无关）
namespace mgpu::host { double g_own_gpu_ms_last = 0.0; }   // ★★ 2026-12-27 最近一批消费者进程 GPU 忙时（DXGK，ms）    // ★ 2026-12-21 V4：新状态机（env MGPU_K_CEILING=1）
#include <cstdlib>
#include <cstring>

namespace mgpu::host {

// ★ 2026-12-21 P0 埋点状态（每批 trace + k_apply_effective / k_display_first）
//   仅 presenter 线程访问（PF_THREAD 开启时 worker 不碰 stage_present / stage_record_own 的这段）。
struct HostTraceState {
    uint64_t seq = 0;
    uint64_t last_t_us = 0;
    double   iv_ema_ms = 0.0;
    bool     have_ema = false;
    bool     have_prev = false;
    uint64_t prev_starve = 0, prev_drain = 0, prev_pair = 0, prev_acq = 0, prev_fail = 0, prev_late = 0;
    uint32_t last_applied_k = 0;
    bool     pending_display = false;
    uint32_t pending_k = 0;
    bool     have_fs = false;
    uint64_t prev_fs_sync_us = 0;
    uint32_t prev_fs_refresh = 0;
    uint32_t prev_fs_present = 0;
};
static HostTraceState g_htr;

// ★ 2026-12-22（exec-in-worker）：h.fval 的递增/Signal 可能分别来自 worker（B 段提交）与
//   presenter（1X real-only 分支），用一把小锁保护，避免两个线程同时 ++ 产生重复 fence 值。
static std::mutex g_fence_mu;

// ★ 2026-12-26（86 §4-1）：own_record_b 的「上一次 Execute 的 marker seq」（帧序列 gap 检测）。
//   原来它是函数内 static —— in-proc canvas 重建（换 presenter/context）后旧 seq 作废，
//   重建路径需要能把它清零，所以提到文件作用域。
static uint64_t g_own_exec_seq = 0ull;

// ★ V4：CeilingSelector 的每批观测状态（仅 presenter 线程）
struct KCeilMon {
    bool have_prev = false;
    uint64_t prev_starve = 0, prev_drain = 0, prev_pair = 0;
    bool have_epoch = false;
    uint32_t prev_epoch = 0;
    double wt[32]{};
    uint32_t wp[32]{};
    int wn = 0;
    bool have_fs = false;
    double last_fs_t = 0.0;
    uint32_t last_fs_p = 0;
    uint32_t last_fs_r = 0;
    // ★ V13：批级 ΔRefreshCount 基线 → slip（ΔRefresh − k_applied > 0 = 丢帧证据）
    bool have_batch_r = false;
    uint32_t prev_batch_r = 0;
};
static KCeilMon g_kcm;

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
    bool armed = true;
    // ★ 2026-12-22（方案 B v3）：async 提前释放交接槽 —— 本批 PrepSlot 是**按值拷贝**在本地 sl 里，
    //   presenter 呈现时只用 OwnPresenter 自己的批环槽（不再读 sink / ring local / up2）；
    //   提前 release 让 worker 在展示本批的同时就准备下一批（Execute 24ms 与展示重叠），
    //   而交接队列仍保持 depth1（不增加“多缓存一批”的输入延迟）。
    void release_now() { if (armed) { q.release(); armed = false; } }
    ~SlotRelease() { if (armed) { q.release(); } }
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
// ----------------------------------------------------------------------------
//  ★ 2026-12-22（方案 A）：自持呈现 B 段（XeFG Execute + 提交）。
//    slotMode=false：legacy —— presenter 线程在 h.alloc/h.list + sl.own_real 上记录并提交（h.fence）。
//    slotMode=true ：async  —— worker 线程在槽位 DIRECT list + 槽位 real/outs 上记录，
//                            提交到 p->queue 并 Signal p->fence（槽 execFv），presenter 只呈现。
//  说明：Async 下 1X/无 MV（不跑 Execute）也会提交一个 fence 点并标记 1X（present_slot 降 k=1）。
// ----------------------------------------------------------------------------
static StageResult own_record_b(LoopState& lc, PrepSlot& sl, bool slotMode, unsigned slot) {
    HostCtx& h = lc.h;
    auto* own = static_cast<mgpu::host::OwnPresenter*>(h.own_presenter);
    if (own == nullptr) { return StageResult::Quit; }
    ID3D12CommandAllocator* bAlc = nullptr;
    ID3D12GraphicsCommandList* bList = nullptr;
    // ★ 2026-12-22（方案 B 续）：async 下 Execute 在独立 qExec 提交 ⇒ 它的前置 Wait（copy/prep）也要排到 qExec。
    ID3D12CommandQueue* bq = h.queue.Get();
    if (slotMode) {
        ID3D12CommandQueue* eq = mgpu::host::own_presenter_async_exec_queue(own);
        if (eq != nullptr) { bq = eq; }
    }
    // ★ 2026-12-22：帧序列 gap 检测（上一次 Execute 的 marker seq；B 段原在 stage_record_own 里）
    //   ★ 2026-12-26：提到文件作用域（g_own_exec_seq），canvas 重建时清零。
    uint64_t& s_last_exec_seq = g_own_exec_seq;
    // ★ 2026-12-16（菜单卡死/1X 态修复）：1X（菜单/加载/生产者停发）时**不做 XeFG Execute**。
    //   原来即使 fg1x/starve1x、present 只呈真帧，这里仍每批用陈旧 MV/depth 跑 k-1 帧插值：
    //   ① 菜单 60fps 时每帧 28ms GPU 直接把显示卡压死（画面冻住）；
    //   ② XeFG history 被『陈旧 MV + 新颜色』污染，退出菜单/回来时 -4 或花屏。
    //   1X 只需要 worker A 段把新颜色拷进 realTex，present 的 realOnly 单帧呈现即可。
    static const bool s_force_real_only = []() {
        const char* e = std::getenv("MGPU_OWN_REAL_ONLY");
        return (e != nullptr) && (e[0] == '1');
    }();
    if (!sl.tag_mv || h.fg1x || h.mv_starve1x || sl.colour_only || s_force_real_only) {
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
            bq->Wait(h.copy_fence.Get(), h.copy_val_pending);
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
        if (slotMode) {
            // ★ 2026-12-22（方案 A）：1X 不跑 Execute，但仍要提交一个 fence 点并标 1X，
            //   presenter 的 present_slot 等 copy 排序、只呈真帧并释放槽。
            mgpu::host::own_presenter_async_mark_1x(own, slot);
            (void)mgpu::host::own_presenter_async_submit(own, slot, nullptr);
            sl.own_slot = static_cast<int>(slot);
            sl.own_real = slot;
            sl.submitted = true;
        }
        return StageResult::Ok;
    }
    HRESULT ha = E_FAIL, hl = E_FAIL;
    if (slotMode) {
        // ★ 2026-12-22（方案 A）：B 段用本槽专属 DIRECT allocator/list。
        ID3D12CommandAllocator* ba = nullptr;
        ID3D12GraphicsCommandList* bl = nullptr;
        if (mgpu::host::own_presenter_async_reset_slot_lists(own, slot, &ba, &bl) &&
            ba != nullptr && bl != nullptr) {
            bAlc = ba; bList = bl; ha = S_OK; hl = S_OK;
        }
    } else {
        bAlc = h.alloc.Get();
        bList = h.list.Get();
        ha = h.alloc->Reset();
        hl = SUCCEEDED(ha) ? h.list->Reset(bAlc, nullptr) : ha;
        if (FAILED(ha) || FAILED(hl)) {
            if (h.fence != nullptr && h.ev != nullptr) {
                (void)h.fence->SetEventOnCompletion(h.fval, h.ev);
                (void)WaitForSingleObject(h.ev, 200);
                ha = bAlc->Reset();
                hl = SUCCEEDED(ha) ? bList->Reset(bAlc, nullptr) : ha;
            }
        }
    }
    h.gt_pres.begin_frame();
    h.gt_pres.stamp(bList);                       // [0] 起点
    if (FAILED(ha) || FAILED(hl)) {
        std::printf("[own] record: alloc/list reset failed hr=0x%08lX/0x%08lX\n",
                    static_cast<unsigned long>(ha), static_cast<unsigned long>(hl));
        return StageResult::Quit;
    }
    // ★ L4：B 段（Execute）必须等这一批的 scratch 拷贝落地（GPU 侧，不阻塞 CPU）。
    if (h.copy_val_pending != 0ull && h.copy_fence != nullptr) {
        bq->Wait(h.copy_fence.Get(), h.copy_val_pending);
    }
    // prep 的产物（up2 / local / hudTex 源）也要按 GPU 侧排序（copy 路径下是传递的，
    // 这里显式写一遍，任何一条路径漏掉都不会把半成品喂给 XeFG）。
    if (sl.prep_val != 0ull && h.prep_fence != nullptr) {
        bq->Wait(h.prep_fence.Get(), sl.prep_val);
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
    // C-1：码流/raw 解码后的 local（尺寸 = MV 流几何）直接 tag 给 XeFG，跳过 up2。
    //   ★ 2026-12-12 对齐 lock_frame：本地纹理**每槽一份**，所以这里按 `sl.mv_slot` 取，
    //     previous 用 `sl.prev_slot`（不再用奇偶 ±1 猜）。
    // ★ 2026-12-20（DLSS 质量/平衡档伪影根因）：原来条件里卡了 `h.ssw == h.W && h.ssh == h.H`，
    //   MV/DP 变小（2560x1440 / 2227x1253）后这里不成立 ⇒ 回退到 `up2`（上采样副本）。
    //   但 `MGPU_MV_UPSCALE` 默认关，stage_prepare 的 `need_up` 为假 ⇒ up2 **根本没被写入**
    //   （旧内容/全零/NaN）⇒ XeFG 拿着脏 MV/DP 插值 ⇒ 大量伪影，且历史被污染后切回 DLAA
    //   也残留。XeFG 原生接受渲染分辨率的 MV/DP（下面 mw/mh/dw/dh 按实际 desc 传），
    //   所以只要 local 存在就直接用（不再要求等于输出尺寸）。
    if (!direct && h.ssw != 0u && h.ssh != 0u &&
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
                h.of_fb.record(bList, sl.sink, h.colour_mode_force,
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
    // ★ 2026-12-20（“生产端给什么就用什么”原则的防御）：XeFG 要求 MV 与 Depth 资源尺寸一致
    //   （xess_fg_developer_guide）。生产端 record() 已拒绝 md!=dd 的记录，这里再兜一层：
    //   若真的遇到不等（例如切换瞬间拿到旧环），本批强制 self-pair（不产生错配插值帧）。
    if (mvRes != nullptr && dpRes != nullptr && (mw != dw || mh != dh)) {
        static int told_mm = 0;
        if (told_mm < 5) { ++told_mm;
            std::printf("[own] mv/dp size mismatch mv=%ux%u dp=%ux%u -> self-pair this batch\n",
                        mw, mh, dw, dh);
            std::fflush(stdout);
        }
        mgpu::host::own_presenter_set_force_self_pair(own, true);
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
            // ★ 2026-12-20（DLSS 档位边缘伪影）：**不要再**乘 output/render_w！
            //   对照 lock_frame modules/140_frame.inc：XeFG 的 motionVectorScale 是
            //   「MV/Depth 网格像素」空间（CP2077 质量档报 2560x1440 就直接传 2560）；
            //   XeFG 自己用 depth/MV 资源尺寸与 Frame.outputWidth/Height 换算到输出网格。
            //   之前乘 W/render_w（2560→3840 放大 1.5×，平衡档 2227→3840 放大 1.72×）
            //   会让位移整体偏大 ⇒ 画面边缘/大位移区域拉丝伪影；1:1(DLAA) 时乘 1 才一直没暴露。
            //   producer 的 mv_scale 已是 mvecScale×MV 纹理宽（= 渲染/槽尺寸像素），verbatim 传入。
            kconsts.jitter_x = fm.jitter_x;
            kconsts.jitter_y = fm.jitter_y;
            // ★ 2026-12-27：producer 帧标志里的 reset_history（SL/NGX Reset、RR/PT 模式切换）
            //   之前只在旧 v3 路径消费，own/library 路径漏了 → 补上（own 会 forced scene-cut+self-pair）。
            if ((fm.flags & mgpu::fg::xm::kFrameResetHistory) != 0u) {
                kconsts.reset_history = 1u;
            }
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
        // ★ 2026-12-20：除首次（d_n==120）外，常量/几何发生明显变化时（≤2Hz）也打印 ——
        //   DLSS 档位切换后需要核对 view/proj/jitter/mv_scale/render_w 是否仍正确。
        static float l_msx = -1.f, l_msy = -1.f, l_jx = 0.f, l_jy = 0.f;
        static float l_v0 = 0.f, l_p0 = 0.f, l_p5 = 0.f;
        static uint32_t l_rw = 0u, l_rh = 0u;
        static uint64_t l_ms = 0ull;
        ++d_n;
        const bool first = (d_n == 120);
        bool chg = (kconsts.mv_scale_x != l_msx || kconsts.mv_scale_y != l_msy ||
                    kconsts.view[0] != l_v0 || kconsts.projection[0] != l_p0 ||
                    kconsts.projection[5] != l_p5 || h.ssw != l_rw || h.ssh != l_rh ||
                    kconsts.jitter_x != l_jx || kconsts.jitter_y != l_jy);
        const uint64_t nowms = static_cast<uint64_t>(GetTickCount64());
        if (d_on && (first || (chg && nowms - l_ms >= 500ull))) {
            l_ms = nowms;
            l_msx = kconsts.mv_scale_x; l_msy = kconsts.mv_scale_y;
            l_jx = kconsts.jitter_x; l_jy = kconsts.jitter_y;
            l_v0 = kconsts.view[0]; l_p0 = kconsts.projection[0]; l_p5 = kconsts.projection[5];
            l_rw = h.ssw; l_rh = h.ssh;
            {
                mgpu::fg::xm::XmFrameShared fmd{};
                const bool fmd_ok = h.ring.frame_meta(sl.mv_slot, &fmd);
                std::printf("[diag3] fm.mv_scale=(%.4f,%.4f) render=%ux%u mv=%ux%u ok=%d\n",
                            static_cast<double>(fmd.mv_scale_x), static_cast<double>(fmd.mv_scale_y),
                            fmd.render_w, fmd.render_h, h.ssw, h.ssh, fmd_ok ? 1 : 0);
                if (fmd_ok && fmd.sl_raw.valid != 0u) {
                    const auto& sr = fmd.sl_raw;
                    std::printf("[diag3] sl_raw: valid=%u engine=%d tags=0x%X mv=%ux%u/%ux%u "
                                "hud=%ux%u/%ux%u col=%ux%u/%ux%u d=%ux%u/%ux%u\n"
                                "               sl_mvec=%.6f/%.6f sl_jit=%.4f/%.4f nf=%.4f ff=%.1f "
                                "inv=%u dil=%u jit=%u rst=%u camM=%u ver=%u\n",
                                sr.valid, sr.engine, sr.tag_mask,
                                sr.mvs_logical_w, sr.mvs_logical_h, sr.mvs_res_w, sr.mvs_res_h,
                                sr.hudless_logical_w, sr.hudless_logical_h, sr.hudless_res_w, sr.hudless_res_h,
                                sr.colour_logical_w, sr.colour_logical_h, sr.colour_res_w, sr.colour_res_h,
                                sr.depth_logical_w, sr.depth_logical_h, sr.depth_res_w, sr.depth_res_h,
                                static_cast<double>(sr.mvec_scale_x), static_cast<double>(sr.mvec_scale_y),
                                static_cast<double>(sr.jitter_x), static_cast<double>(sr.jitter_y),
                                static_cast<double>(sr.camera_near), static_cast<double>(sr.camera_far),
                                sr.depth_inverted, sr.mv_dilated, sr.mv_jittered, sr.reset,
                                sr.camera_motion_included, sr.sl_struct_version);
                }
            }
            std::printf("[diag3] consts: mv_scale=(%.4f,%.4f) jitter=(%.4f,%.4f) "
                        "render_ms=%.2f view0=%.3f proj0=%.3f proj5=%.3f ssw=%ux%u k=%d\n",
                        static_cast<double>(kconsts.mv_scale_x),
                        static_cast<double>(kconsts.mv_scale_y),
                        static_cast<double>(kconsts.jitter_x),
                        static_cast<double>(kconsts.jitter_y),
                        static_cast<double>(kconsts.frame_render_ms),
                        static_cast<double>(kconsts.view[0]),
                        static_cast<double>(kconsts.projection[0]),
                        static_cast<double>(kconsts.projection[5]),
                        h.ssw, h.ssh, h.fg_k);
            std::printf("[diag3] exec: mv=%p dp=%p mvPrev=%p dpPrev=%p hud=%p up_idx=%u\n",
                        static_cast<void*>(mvRes), static_cast<void*>(dpRes),
                        static_cast<void*>(mvPrev), static_cast<void*>(dpPrev),
                        static_cast<void*>(hudCur), sl.up_idx);
            std::fflush(stdout);
        }
    }
    h.gt_pres.stamp(bList);                       // [1] copy+tag 之后
    // ★ 2026-12-15（动态 k）：本批 Execute 前把 host 生效的 k 下发 OwnPresenter。
    //   h.fg_k<=1（自动档 MEASURE/1X 占位）时传 2；真正的 1X 呈现由 present 的 realOnly 降为 1 帧。
    {
        const unsigned okk = (h.fg_k >= 2) ? static_cast<unsigned>(h.fg_k) : 2u;
        (void)mgpu::host::own_presenter_set_k(own, okk);
        // ★ P0：k 应用到"下一批 Execute"的生效事件（own_presenter 在 Execute 前按本值执行）
        const unsigned got = mgpu::host::own_presenter_k(own);
        const unsigned eff = (got != 0u) ? got : okk;
        if (g_htr.last_applied_k != 0u && g_htr.last_applied_k != eff) {
            mgpu::trace::host_event(qpc_us(), "k_apply_effective",
                                    "frame=%llu from=%u to=%u",
                                    static_cast<unsigned long long>(h.frame),
                                    g_htr.last_applied_k, eff);
            g_htr.pending_display = true;
            g_htr.pending_k = eff;
        }
        g_htr.last_applied_k = eff;
    }
    // ★ 2026-12-20（DLSS 档位切换伪影）：ring 重排版（尺寸变化）后作废 own_presenter 缓存的
    //   previous MV/DP（旧指针指向已释放的 ring local）并强制下一批整帧 self-pair。
    if (h.own_prev_invalid.exchange(false, std::memory_order_relaxed)) {
        mgpu::host::own_presenter_invalidate_prev(own);
        // ★ 2026-12-26（85 §16.2）：停发/加载/菜单恢复 → 2 批整帧 self-pair（本批 + 下一批），
        //   否则首插值批跨断层顶部出现果冻状错位（ev_loading_stall 恢复后可复现）。
        mgpu::host::own_presenter_set_force_self_pair_batches(own, 2);
        s_last_exec_seq = 0ull;
        std::printf("[own] prev invalidated (layout/menu reset) -> next batch self-pair\n");
        std::fflush(stdout);
    }
    // ★ 2026-12-19（gap/切场景伪影）：不仅 seq 跳变要 self-pair，1X/菜单/加载/无 Execute
    //   阶段结束后（s_last_exec_seq=0）的第一批 Execute 也必须 self-pair —— 否则库会拿
    //   切菜单/加载前的旧 previous 真帧 + 旧 MV 去插值新场景 ⇒ 成片残影/错位。
    if (!sl.fallback_degraded && sl.mv_seq != 0ull &&
        (s_last_exec_seq == 0ull || sl.mv_seq != s_last_exec_seq + 1ull)) {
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
    // ★ 插值 rect（OptiScaler Streamline_Inputs.cpp:418-421 + XeFG_Dx12.cpp:944-992）：
    //   用帧元数据里的 HUDless 逻辑尺寸（interp_w/h，SL tag.extent）；比输出小则居中，
    //   否则全屏。own_presenter 把它写进 Frame.backbuffer 的 base/size（outputWidth/Height 仍=W/H）。
    {
        mgpu::fg::xm::XmFrameShared fmr{};
        uint32_t rbx = 0u, rby = 0u, rw = h.W, rh = h.H;
        if (h.ring.frame_meta(sl.mv_slot, &fmr)) {
            mgpu::fg::xm::interp_rect_from_frame(fmr, h.W, h.H, rbx, rby, rw, rh);
        }
        mgpu::host::own_presenter_set_interp_rect(own, rbx, rby, rw, rh);
        // 注意：不要用 s_lw/s_lh/s_lx/s_ly 作名字——WinSock 把 s_lh 宏定义成 in_addr 字段。
        static uint32_t s_rect_w = 0u, s_rect_h = 0u, s_rect_x = 0u, s_rect_y = 0u;
        if (rw != s_rect_w || rh != s_rect_h || rbx != s_rect_x || rby != s_rect_y) {
            s_rect_w = rw; s_rect_h = rh; s_rect_x = rbx; s_rect_y = rby;
            std::printf("[own] interp rect %ux%u+%u+%u (canvas %ux%u)\n", rw, rh, rbx, rby, h.W, h.H);
            std::fflush(stdout);
        }
    }
    const bool ok = slotMode
        ? mgpu::host::own_presenter_async_execute(
              own, bList, slot, dpRes, mvRes, dpPrev, mvPrev,
              mw, mh, dw, dh, hudCur, nullptr, &kconsts)
        : mgpu::host::own_presenter_execute(
              own, bList, sl.own_real, dpRes, mvRes, dpPrev, mvPrev,
              mw, mh, dw, dh, hudCur, nullptr, &kconsts);
    h.gt_pres.stamp(bList);                       // [2] execute 之后
    h.gt_pres.resolve(bList, static_cast<uint64_t>(sl.mv_seq));   // ★ 2026-12-28: key for timeline
    const HRESULT hcl = bList->Close();
    if (FAILED(hcl)) {
        std::printf("[own] record: list Close hr=0x%08lX\n",
                    static_cast<unsigned long>(hcl));
        std::fflush(stdout);
        return StageResult::Quit;
    }
    host_stage("present-exec");
    if (slotMode) {
        // ★ 2026-12-22（方案 A）：提交槽位 Execute list → Signal p->fence(execFv)；presenter 首帧 GPU 等它。
        // ★ 2026-12-22（流式 Execute）：按输出拆了多条 list 时逐条提交并各自 Signal（presenter 逐帧等待）。
        if (mgpu::host::own_presenter_async_stream_ready(own, slot)) {
            (void)mgpu::host::own_presenter_async_submit_stream(own, slot, bList);
        } else {
            (void)mgpu::host::own_presenter_async_submit(own, slot, bList);
        }
        sl.own_slot = static_cast<int>(slot);
        sl.own_real = slot;
        sl.submitted = true;
    } else {
        ID3D12CommandList* ls[1] = { bList };
        h.queue->ExecuteCommandLists(1, ls);
        {
            std::lock_guard<std::mutex> flk(g_fence_mu);
            ++h.fval;
            (void)h.queue->Signal(h.fence.Get(), h.fval);
            h.fval_prev_b = h.fval;      // ★ L4：下一批的 copy 队列要等这个值（旧读者结束）
        }
        sl.submitted = true;
    }
    if (!ok) {
        std::printf("[own] Execute failed result=%d\n",
                    mgpu::host::own_presenter_last_result(own));
        std::fflush(stdout);
        // ★ 2026-12-27（FG 数据有效性）：通知 worker pipeline 走 DataHold1X 兜底
        h.data_exec_fail_seq.fetch_add(1u, std::memory_order_relaxed);
    }
    return StageResult::Ok;
}


// ----------------------------------------------------------------------------
//  ★ 2026-12-22（方案 A，docs/rewrite/71 §3）：worker 的异步 prep/exec 入口。
//   颜色+MV/DP 已就绪（stage_prepare 完成 convert/decode）后立刻执行：
//     1) acquire 异步批环槽（releaseFv 完成才可用，避免覆盖在飞/在显槽）
//     2) A 段：COPY 队列 sink/hud → 槽位 realTex/hudTex（GPU 等 prep_fence；fence 排序）
//     3) B 段：own_record_b(slotMode=true) —— 槽位 DIRECT list 上 Execute + submit(Signal execFv)
//   结果：sl.own_slot / sl.own_real=slot / sl.submitted=true；presenter 只做 present_slot。
//   失败（acquire 超时 / A 拷贝未入队）→ sl.own_drop=true（presenter ack+skip）。
// ----------------------------------------------------------------------------
StageResult stage_record_own_async(LoopState& lc, PrepSlot& sl) {
    HostCtx& h = lc.h;
    std::lock_guard<std::recursive_mutex> ring_lk(h.ring_mu);
    if (sl.sink == nullptr || h.own_presenter == nullptr) { return StageResult::Skip; }
    auto* own = static_cast<mgpu::host::OwnPresenter*>(h.own_presenter);
    if (!mgpu::host::own_presenter_async_on(own)) {
        // 环未建（MGPU_OWN_ASYNC 未生效 / create 失败）：退回 legacy（presenter 侧 Execute）
        return StageResult::Skip;
    }
    // ★ 尺寸变化：默认 MGPU_RESTART_ON_LAYOUT 直接退出进程；否则**不销毁** presenter
    //   （异步在飞批/槽还在用），只做 history reset（invalidate_prev + scene-cut）。
    if (h.own_recreate.exchange(false, std::memory_order_relaxed)) {
        static const bool want_restart = [] {
            const char* e = std::getenv("MGPU_RESTART_ON_LAYOUT");
            return !(e != nullptr && e[0] == '0');
        }();
        // ★ 2026-12-25（85 §9 / P2）：事件总线 + MGPU_BUS_INPROC_RESET=1 时**不重启**进程：
        //   走「保持 presenter、reset history」分支，由主线程 stage_present 完成进程内重置握手。
        static const bool bus_inproc_reset = ([] {
            const char* e = std::getenv("MGPU_BUS_INPROC_RESET");
            return e != nullptr && e[0] == '1';
        })();
        if (want_restart && !(bus_inproc_reset && mgpu::host::host_bus_worker_on())) {
            std::printf("[host] layout change (epoch=%u, mv/dp=%ux%u) -> restart consumer process (exit code 42)\n",
                        h.layout_epoch.load(std::memory_order_relaxed), h.ssw, h.ssh);
            std::fflush(stdout);
            TerminateProcess(GetCurrentProcess(), 42);
            return StageResult::Skip;
        }
        mgpu::host::own_presenter_invalidate_prev(own);
        mgpu::host::own_presenter_request_reset_history(own);
        h.own_prev_invalid.store(false, std::memory_order_relaxed);
        h.prev_mv_slot = 0u; h.mv_slot = 0u; h.mv_seq = 0ull;
        h.pf_valid = false; h.pf_up2 = false; h.pf_set_clear(); h.cur_fallback_degraded = false;
        h.frame_colour_only = false; h.prev_colour_only = false;
        h.ring.pair_update_watermark(0ull, 0u, 0u, true);
        h.cap_fid = 0u; h.cap_qpc_ms = 0ull;
        h.pair_last_seq = 0ull; h.pair_last_fid = 0u; h.pair_last_seq12 = 0u;
        h.pair_last_was_exact = false; h.pair_last_good_slot = -1; h.pair_last_good_seq = 0ull;
        std::printf("[own] ASYNC size change -> keep OwnPresenter (model16 kept), reset history only\n");
        std::fflush(stdout);
    }
    // 懒建：专用于 sink→scratch 拷贝的 allocator/list（与 legacy 同，COPY 队列 ring 4）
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
    if (!h.own_copy_q || h.q_copy == nullptr || h.copy_fence == nullptr ||
        h.own_cp_alloc == nullptr || h.own_cp_list == nullptr) {
        sl.own_drop = true;
        return StageResult::Ok;
    }
    // 1) acquire 槽（releaseFv 完成才可用；最多等 1s）
    const int aslot_i = mgpu::host::own_presenter_async_acquire(own);
    if (aslot_i < 0) {
        sl.own_drop = true;
        return StageResult::Ok;
    }
    const unsigned slot = static_cast<unsigned>(aslot_i);
    sl.own_slot = aslot_i;
    sl.own_real = slot;
    mgpu::host::own_presenter_async_set_fid(own, slot, h.cap_fid);
    mgpu::host::own_presenter_async_set_xell_id(own, slot, sl.xell_id);
    h.own_batch = (h.own_batch + 1u) & 0x3FFFFFFFu;
    // 2) A 段：COPY 队列 sink/hud → 槽位 realTex/hudTex
    {
        const uint32_t ci = h.cp_ring++ & 3u;
        bool copied = false;
        if (h.cp_alloc[ci] != nullptr && h.cp_list[ci] != nullptr &&
            SUCCEEDED(h.cp_alloc[ci]->Reset()) &&
            SUCCEEDED(h.cp_list[ci]->Reset(h.cp_alloc[ci].Get(), nullptr))) {
            ID3D12GraphicsCommandList* cq = h.cp_list[ci].Get();
            if (sl.prep_val != 0ull && h.prep_fence != nullptr) {
                h.q_copy->Wait(h.prep_fence.Get(), sl.prep_val);
            }
            copied = mgpu::host::own_presenter_async_copy_real_cq(own, cq, slot, sl.sink);
            (void)mgpu::host::own_presenter_async_copy_hudless_cq(
                own, cq, slot, sl.hud_ok ? h.hud.out.Get() : nullptr);
            if (mgpu::host::own_presenter_ui_mode(own) == 2) {
                (void)mgpu::host::own_presenter_async_copy_ui_cq(
                    own, cq, slot, sl.ui8_ok ? h.ui8_tex[sl.ui8_buf & 3u].Get() : nullptr);
            }
            if (copied && SUCCEEDED(cq->Close())) {
                ID3D12CommandList* l2[1] = { cq };
                h.q_copy->ExecuteCommandLists(1, l2);
                (void)h.q_copy->Signal(h.copy_fence.Get(), ++h.copy_val);
                h.copy_val_pending = h.copy_val;
                mgpu::host::own_presenter_async_set_copy_fv(own, slot, h.copy_val);
            } else {
                copied = false;
            }
        }
        if (!copied) {
            static int nskip = 0;
            if (nskip < 5) { ++nskip; std::printf("[own] ASYNC: A copy not queued -> drop batch\n"); }
            mgpu::host::own_presenter_async_cancel(own, slot);
            sl.own_slot = -1;
            sl.own_drop = true;
            return StageResult::Ok;
        }
    }
    // 3) B 段（Execute + submit）—— 与 legacy 共用 own_record_b（slotMode=true）
    if (sl.xell_id != 0u) {
        mgpu::host::own_presenter_xell_marker(own, sl.xell_id, 2u);   // RENDERSUBMIT_START
    }
    const StageResult rb = own_record_b(lc, sl, /*slotMode=*/true, slot);
    if (sl.xell_id != 0u) {
        mgpu::host::own_presenter_xell_marker(own, sl.xell_id, 3u);   // RENDERSUBMIT_END
    }
    if (rb != StageResult::Ok) {
        // Quit 路径：尽量归还槽（presenter 即将退出）
        mgpu::host::own_presenter_async_cancel(own, slot);
        sl.own_slot = -1;
        return rb;
    }
    return StageResult::Ok;
}

StageResult stage_record_own(LoopState& lc, PrepSlot& sl, bool do_exec) {
    HostCtx& h = lc.h;
    // ★ 2026-12-19（动态尺寸）：与 worker 的 ring.poll_reinit 互斥，防止重开映射时
    //   presenter 正在读旧 ring 资源/本地纹理。
    std::lock_guard<std::recursive_mutex> ring_lk(h.ring_mu);
    if (sl.sink == nullptr || h.own_presenter == nullptr) { return StageResult::Skip; }
    auto* own = static_cast<mgpu::host::OwnPresenter*>(h.own_presenter);
    // ★ 2026-12-16（帧序列 gap）：记录上一次 Execute 的 marker seq，用于检测接收侧丢帧(void skip / next_latest drain)。
    //   gap 时 XeFG 拿到的是非连续对（MV 仅描述相邻两帧）⇒ 插值幽灵/残影；因此本批强制自配对。
    static uint64_t s_last_exec_seq = 0ull;

    // ★ 2026-12-20（尺寸变化 → 完整重置）：颜色/MV/Depth 尺寸变化时，传输链路（ring/anchor）
    //   和资源（local/pool/WGC/ColourBridge）已重置，但 XeFG **内部模型/history** 仍留着旧
    //   几何状态 —— 仅 self-pair 清不掉（真机 Quality→DLAA 残余伪影实证）。这里在主线程
    //   （do_exec=true，且持有 ring_mu 与 worker/呈现互斥）重建 OwnPresenter（XeFG 上下文/模型），
    //   并为当前批重做一次 A 段 sink→realTex 拷贝。
    if (do_exec && h.own_recreate.exchange(false, std::memory_order_relaxed)) {
        // 2026-12-20: default = restart the consumer process on layout change (verified to clear the
        //   residual ghosting: re-launching the consumer is the only thing that fully resets XeFG state).
        //   MGPU_RESTART_ON_LAYOUT=0 disables (fallback to in-process reset/recreate below).
        static const bool want_restart = [] {
            const char* e = std::getenv("MGPU_RESTART_ON_LAYOUT");
            return !(e != nullptr && e[0] == '0');
        }();
        // ★ 2026-12-26（86 §4-1）：事件总线 + MGPU_BUS_INPROC_RESET=1 时**不重启**进程（与 async
        //   路径同一判据）：MV/DP 尺寸变化只 reset history；canvas 变化由 bus EvResetLayout 握手
        //   在 stage_present 里做 in-proc 重建。
        static const bool bus_inproc_reset = ([] {
            const char* e = std::getenv("MGPU_BUS_INPROC_RESET");
            return e != nullptr && e[0] == '1';
        })();
        if (want_restart && !(bus_inproc_reset && mgpu::host::host_bus_worker_on())) {
            std::printf("[host] layout change (epoch=%u, mv/dp=%ux%u) -> restart consumer process (exit code 42)\n",
                        h.layout_epoch.load(std::memory_order_relaxed), h.ssw, h.ssh);
            std::fflush(stdout);
            TerminateProcess(GetCurrentProcess(), 42);
            return StageResult::Skip;
        }
        static const bool want_recreate = [] {
            const char* e = std::getenv("MGPU_OWN_RECREATE");
            return (e != nullptr) && (e[0] == '1');   // 默认关：新思路=保持同一 context/port 只 reset history
        }();
        if (!want_recreate && own != nullptr) {
            // ★ 2026-12-20（新思路）：不销毁/重建 XeFG context、不冷重载、不 restore/reinstall port ——
            //   保持启动时建立的 port（model 16）通道，只做 history reset：
            //   invalidate_prev + forceSelfPair + 下一批 Execute 的 resetHistory（reserved0=1）。
            std::printf("[own] size change -> keep OwnPresenter (model16 kept), reset history only\n");
            std::fflush(stdout);
            mgpu::host::own_presenter_invalidate_prev(own);
            mgpu::host::own_presenter_request_reset_history(own);
            h.own_prev_invalid.store(false, std::memory_order_relaxed);
            h.prev_mv_slot = 0u; h.mv_slot = 0u; h.mv_seq = 0ull;
            h.pf_valid = false; h.pf_up2 = false; h.pf_set_clear(); h.cur_fallback_degraded = false;
            h.frame_colour_only = false; h.prev_colour_only = false;
            h.ring.pair_update_watermark(0ull, 0u, 0u, true);
            h.cap_fid = 0u; h.cap_qpc_ms = 0ull;
            h.pair_last_seq = 0ull; h.pair_last_fid = 0u; h.pair_last_seq12 = 0u;
            h.pair_last_was_exact = false; h.pair_last_good_slot = -1; h.pair_last_good_seq = 0ull;
            s_last_exec_seq = 0ull;
            std::printf("[own] consumer state reset for new layout (epoch=%u, mv/dp=%ux%u)\n",
                        h.layout_epoch.load(std::memory_order_relaxed), h.ssw, h.ssh);
            std::fflush(stdout);
        } else {
        std::printf("[own] size change -> recreating OwnPresenter (XeFG model reset)\n");
        std::fflush(stdout);
        mgpu::host::own_presenter_wait_idle(own);
        if (h.fence != nullptr && h.ev != nullptr && h.fval != 0ull &&
            h.fence->GetCompletedValue() < h.fval) {
            (void)h.fence->SetEventOnCompletion(h.fval, h.ev);
            (void)WaitForSingleObject(h.ev, 1000u);
        }
        if (h.copy_fence != nullptr && h.ev != nullptr && h.copy_val_pending != 0ull &&
            h.copy_fence->GetCompletedValue() < h.copy_val_pending) {
            (void)h.copy_fence->SetEventOnCompletion(h.copy_val_pending, h.ev);
            (void)WaitForSingleObject(h.ev, 1000u);
        }
        unsigned kk = (h.fg_k >= 2) ? static_cast<unsigned>(h.fg_k) : 2u;
        // ★ 2026-12-20（回 DLAA 残影的根因）：presenter 重建后的**首次 Execute 绝不能是 interp==1
        //   （k=2）**。XeFG 在 context 首次执行时按当前生成帧数选模型：count=1 → 2x 模型（model 18），
        //   而 no_reinit 补丁下不会在后续 k 升到 4 时重新初始化/切回 ported MFG 模型（16）⇒ 用 2x 模型
        //   做 3 帧插值 = 重影/伪影。
        //   真机实证：初始 DLAA（k=4 创建）/ 重启 consumer（k=4 创建）都正常；只有「平衡档 k=2 →
        //   切回 DLAA」时 presenter 以 k=2 新建 ⇒ 残影，且回主菜单重进（不重建 presenter）也不消失。
        //   修法：重建后把初始 k 抬到 4（并同步 h.fg_k / interp / 限帧 df_lim_k），随后 pacing 按新
        //   档位重新规划（k_reset_req 已置），如新档位适合 k=2 会再降下去（那是在首次 Execute 之后）。
        if (kk < 4u) {
            kk = 4u;
            h.fg_k = 4;
            (void)h.fg.set_interp(kk - 1u);
            if (h.sync != nullptr) { h.sync->df_lim_k = h.fg1x ? 1u : kk; }
        }
        // ★ 2026-12-20（XeFG 彻底重置）：先销毁旧 presenter（释放旧 XeFG context），
        //   还原 xefg-mfg ported model/shader 补丁，再重建（create 内会重新 Install port
        //   + 新建 context）—— 等价于对 XeFG 做“冷启动”，清掉跨 context 残留的库内状态。
        mgpu::host::own_presenter_destroy(own);
        own = nullptr;
        h.own_presenter = nullptr;
        mgpu::host::own_presenter_xefg_restore_port();
        // ★ 2026-12-25（85 §4 / uncertainFgLifetime）：上一次 XeFG context 销毁失败 → 不再重建，
        //   走 exit 42 让 supervisor 同 sid 重拉一个干净 worker。
        if (mgpu::host::own_presenter_xefg_lifetime_uncertain()) {
            std::printf("[host] xefg context lifetime uncertain -> restart consumer process (exit 42)\n");
            std::fflush(stdout);
            TerminateProcess(GetCurrentProcess(), 42);
            return StageResult::Skip;
        }
        // ★ 2026-12-20（切档彻底重置 · 库级冷重载）：把 libxess_fg.dll 复制成新文件名并加载
        //   一份全新实例（旧实例保留不卸载），让 XeFG 的**进程级静态状态**彻底归零 ——
        //   等价于“重启 consumer”（真机实验 A 验证：重开 consumer 后残影消失）。
        //   MGPU_XEFG_COLD_RELOAD=0 可关回旧行为（只 restore/reinstall port + 新 context）。
        if (mgpu::host::own_presenter_cold_reload_fg()) {
            std::printf("[own] xefg cold reload done (new libxess_fg instance, process state reset)\n");
            std::fflush(stdout);
        }
        auto* np = mgpu::host::own_presenter_create(h.dev.Get(), h.queue.Get(), h.swap.Get(),
                                                   h.W, h.H, 4u);
        if (np != nullptr) {
            h.own_presenter = np;
            own = np;
            mgpu::host::own_presenter_set_common_scratch(own, h.own_copy_q && h.q_copy != nullptr);
            (void)mgpu::host::own_presenter_set_k(own, kk);
            mgpu::host::own_presenter_set_real_only(
                own, h.fg1x.load(std::memory_order_relaxed) || h.mv_starve1x || sl.colour_only);
            mgpu::host::own_presenter_invalidate_prev(own);
            h.own_prev_invalid.store(false, std::memory_order_relaxed);
            s_last_exec_seq = 0ull;
            // 本批 A 段（sink→realTex）在旧实例上做的已作废：给新实例重做一次。
            bool copied = false;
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
                    copied = mgpu::host::own_presenter_copy_real_cq(own, cq, sl.own_real, sl.sink);
                    (void)mgpu::host::own_presenter_copy_hudless_cq(
                        own, cq, sl.own_real, sl.hud_ok ? h.hud.out.Get() : nullptr);
                    if (mgpu::host::own_presenter_ui_mode(own) == 2) {
                        (void)mgpu::host::own_presenter_copy_ui_cq(
                            own, cq, sl.own_real, sl.ui8_ok ? h.ui8_tex[sl.ui8_buf & 3u].Get() : nullptr);
                    }
                    if (SUCCEEDED(cq->Close())) {
                        ID3D12CommandList* l2[1] = { cq };
                        h.q_copy->ExecuteCommandLists(1, l2);
                        (void)h.q_copy->Signal(h.copy_fence.Get(), ++h.copy_val);
                        h.copy_val_pending = h.copy_val;
                    } else { copied = false; }
                }
            } else if (h.own_cp_alloc != nullptr && h.own_cp_list != nullptr &&
                       SUCCEEDED(h.own_cp_alloc->Reset()) &&
                       SUCCEEDED(h.own_cp_list->Reset(h.own_cp_alloc.Get(), nullptr))) {
                if (sl.prep_val != 0ull && h.prep_fence != nullptr) {
                    h.queue->Wait(h.prep_fence.Get(), sl.prep_val);
                }
                copied = mgpu::host::own_presenter_copy_real(
                    own, h.own_cp_list.Get(), sl.own_real, sl.sink);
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
            // ★ 2026-12-20（切档彻底重置 = 消费端“断开重连”）：除重建 XeFG presenter 外，
            //   复位 consumer 侧所有与上一档位几何/帧序相关的状态，等价于干净起点：
            //   · prev/MV 槽号与 seq（旧环的槽索引/配对序号作废，重新从新环取）
            //   · prefetch 状态（旧池/旧 up2 已随新尺寸重建，py/up2 不再沿用）
            //   · 配对水位（pair watermark 重新锚定）
            //   · k 探针/floor 退避由 k_reset_req 交给 stage_pacing 复位
            h.prev_mv_slot = 0u;
            h.mv_slot = 0u;
            h.mv_seq = 0ull;
            h.pf_valid = false;
            h.pf_up2 = false;
            h.pf_set_clear();
            h.cur_fallback_degraded = false;
            h.ring.pair_update_watermark(0ull, 0u, 0u, true);
            // ★ 2026-12-20：配对状态全量复位（v1/v2 的 last_* / good_slot / 颜色身份）
            h.cap_fid = 0u;
            h.cap_qpc_ms = 0ull;
            h.pair_last_seq = 0ull;
            h.pair_last_fid = 0u;
            h.pair_last_seq12 = 0u;
            h.pair_last_was_exact = false;
            h.pair_last_good_slot = -1;
            h.pair_last_good_seq = 0ull;
            s_last_exec_seq = 0ull;
            std::printf("[own] consumer state reset for new layout (epoch=%u, mv/dp=%ux%u)\n",
                        h.layout_epoch.load(std::memory_order_relaxed), h.ssw, h.ssh);
            std::printf("[own] presenter RECREATED (XeFG model reset) %ux%u k=%u copy=%d\n",
                        h.W, h.H, kk, copied ? 1 : 0);
            std::fflush(stdout);
            // 新 context 无历史：history reset（self-pair x2；内部 Execute 无 SceneDecision）
            mgpu::host::own_presenter_request_reset_history(own);
            std::printf("[own] history reset (self-pair x2) after presenter recreate\n");
            std::fflush(stdout);
        } else {
            std::printf("[own] presenter recreate FAILED -> own_mode disabled\n");
            std::fflush(stdout);
            h.own_mode = false;
            h.own_presenter = nullptr;
            own = nullptr;
        }
        }
    }

    if (h.own_presenter == nullptr) { return StageResult::Skip; }   // recreate 失败：等下次（own_mode 已关）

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
            if (mgpu::host::own_presenter_ui_mode(own) == 2) {
                (void)mgpu::host::own_presenter_copy_ui_cq(
                    own, cq, sl.own_real, sl.ui8_ok ? h.ui8_tex[sl.ui8_buf & 3u].Get() : nullptr);
            }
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
        if (mgpu::host::own_presenter_ui_mode(own) == 2) {
            (void)mgpu::host::own_presenter_copy_ui(
                own, h.own_cp_list.Get(), sl.own_real,
                sl.ui8_ok ? h.ui8_tex[sl.ui8_buf & 3u].Get() : nullptr);
        }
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

    if (!do_exec) { return StageResult::Ok; }
    // ★ 2026-12-22（方案 A）：B 段拆到 own_record_b（async 时同一函数跑在 worker 上、资源切到槽位）。
    return own_record_b(lc, sl, /*slotMode=*/false, 0u);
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
        {
            mgpu::fg::xm::XmFrameShared fmr{};
            uint32_t rbx = 0u, rby = 0u, rw = h.W, rh = h.H;
            if (h.ring.frame_meta(sl.mv_slot, &fmr)) {
                mgpu::fg::xm::interp_rect_from_frame(fmr, h.W, h.H, rbx, rby, rw, rh);
            }
            (void)tag_backbuffer_rect(h.fg, fg_pid_this, rbx, rby, rw, rh);
        }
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
                // ★ 2026-12-20：verbatim（MV/Depth 网格像素；见上一处的说明，不再乘 output/render）
                if (fm.mv_scale_x > 0.0f) { kconsts.mv_scale_x = fm.mv_scale_x; }
                if (fm.mv_scale_y > 0.0f) { kconsts.mv_scale_y = fm.mv_scale_y; }
                kconsts.jitter_x = fm.jitter_x;
                kconsts.jitter_y = fm.jitter_y;
                if ((fm.flags & mgpu::fg::xm::kFrameResetHistory) != 0u) {
                    kconsts.reset_history = 1u;
                }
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

// ============================================================================
//  ★ 2026-12-26（86 §4-1）：事件总线 EvResetLayout 的 in-proc canvas 重建
//
//    场景：新布局的 out 尺寸 != 当前 canvas（2k↔4k）。目标是**不重启 worker**：
//      暂停 pf worker → 排空旧槽 → GPU 空转 → 销毁 XeFG context → ResizeBuffers(自己的链)
//      → 按新尺寸重建 canvas 相关资源（colour sink / up / up2 / hud / lut / ui_local / of_fb）
//      → 重建 OwnPresenter(新 W×H, 首批 k=4) → 复位配对/history 状态 → 放行 worker。
//    失败（任一步/超时/lifetime uncertain）→ 返回 false，由调用方回落 exit 42 同 sid 重拉。
// ============================================================================
namespace {

// 心跳保持：重建期间（可达数百 ms，含 XeFG CreateContext）主循环不转，producer 侧的
//   "consumer 心跳 1s 过期" 闸门会把发布/编码停掉；每个阶段点补一次心跳。
inline void hb_touch(HostCtx& h) {
    if (h.sync != nullptr) {
        h.sync->hb_consumer_ms = static_cast<uint64_t>(GetTickCount64());
        MemoryBarrier();
    }
}

bool wait_fence_val(ID3D12Fence* f, uint64_t v, HANDLE ev, DWORD ms) {
    if (f == nullptr || v == 0ull) { return true; }
    if (f->GetCompletedValue() >= v) { return true; }
    if (ev == nullptr) { return false; }
    (void)f->SetEventOnCompletion(v, ev);
    return WaitForSingleObject(ev, ms) == WAIT_OBJECT_0;
}

// 被丢弃的 PrepSlot 清理（与 stage_present 里 latest-wins 丢槽同一套：ack + 归还 own 槽）
void drop_prep_slot(HostCtx& h, PrepSlot& d, mgpu::host::OwnPresenter* own) {
    if (h.mv_on && d.mv_seq != 0ull) { h.ring.ack(d.mv_seq); }
    if (own != nullptr && d.own_slot >= 0) {
        mgpu::host::own_presenter_async_discard(own, static_cast<unsigned>(d.own_slot));
    }
}

// 让 pf worker 停在 worker_loop 顶部（不在 capture/prepare/record 里），并把已填槽排空。
//   · 调用方（呈现侧/主线程）此刻**不持有** pf_q 槽位；
//   · 单线程模式（!pf_thread）没有 worker，直接返回 true；
//   · 返回 true 时 worker 处于 parked（rebuild_pause 仍为 true），由 unpark_pf_worker 放行。
bool park_pf_worker(HostCtx& h, uint32_t timeout_ms) {
    if (!h.pf_thread) { return true; }
    h.rebuild_pause.store(true, std::memory_order_release);
    auto* own = static_cast<mgpu::host::OwnPresenter*>(h.own_presenter);
    const uint64_t t0 = static_cast<uint64_t>(GetTickCount64());
    for (;;) {
        // 队列里若还有槽就取走丢弃（给 worker 腾 room：它可能正卡在 fill() 等空位）
        if (h.pf_q.state() == Depth1Handoff<PrepSlot>::State::Filled) {
            PrepSlot d{};
            if (h.pf_q.take(d)) {
                drop_prep_slot(h, d, own);
                h.pf_q.release();
            }
            continue;
        }
        if (h.rebuild_parked.load(std::memory_order_acquire)) { return true; }
        if (h.pf_quit.load(std::memory_order_relaxed)) { return false; }
        if (static_cast<uint64_t>(GetTickCount64()) - t0 > timeout_ms) {
            std::printf("[host] bus: canvas rebuild: pf worker park TIMEOUT (%ums) -> abort\n",
                        timeout_ms);
            std::fflush(stdout);
            h.rebuild_pause.store(false, std::memory_order_release);
            return false;
        }
        hb_touch(h);
        Sleep(1);
    }
}

void unpark_pf_worker(HostCtx& h) {
    if (!h.pf_thread) { return; }
    h.rebuild_pause.store(false, std::memory_order_release);
    const uint64_t t0 = static_cast<uint64_t>(GetTickCount64());
    while (h.rebuild_parked.load(std::memory_order_acquire) &&
           static_cast<uint64_t>(GetTickCount64()) - t0 < 100ull) {
        hb_touch(h);
        Sleep(1);
    }
}

}  // namespace

bool host_bus_canvas_rebuild(HostCtx& h, uint32_t nw, uint32_t nh) {
    auto* own = static_cast<mgpu::host::OwnPresenter*>(h.own_presenter);
    if (own == nullptr || !h.own_mode || !h.game_mode || h.dev == nullptr ||
        h.swap == nullptr || h.swap3 == nullptr) {
        std::printf("[host] bus: canvas rebuild unavailable (own=%d mode=%d game=%d dev=%p swap=%p)\n",
                    own != nullptr ? 1 : 0, h.own_mode ? 1 : 0, h.game_mode ? 1 : 0,
                    static_cast<void*>(h.dev.Get()), static_cast<void*>(h.swap.Get()));
        std::fflush(stdout);
        return false;
    }
    if (nw < 16u || nh < 16u) { return false; }
    if (h.fake_mv && h.mv_tex != nullptr) {
        // 合成的 MV/Depth 纹理是 canvas 尺寸、不在这条重建路径里（真机/复现台 game 模式走 xm 环）
        std::printf("[host] bus: canvas rebuild: fake MV/Depth not resizable -> abort (exit42)\n");
        std::fflush(stdout);
        return false;
    }
    const uint32_t oldW = h.W, oldH = h.H;
    const uint64_t t0 = static_cast<uint64_t>(GetTickCount64());
    hb_touch(h);

    // 1) GPU 空转：presenter 私有 fence + 宿主四条队列的 fence 都完成（旧资源才可以释放）
    mgpu::host::own_presenter_wait_idle(own);
    if (!(wait_fence_val(h.fence.Get(), h.fval, h.ev, 1000u) &&
          wait_fence_val(h.copy_fence.Get(), h.copy_val_pending, h.ev, 1000u) &&
          wait_fence_val(h.prep_fence.Get(), h.prep_val, h.ev, 1000u) &&
          wait_fence_val(h.col_fence.Get(), h.col_val, h.ev, 1000u))) {
        std::printf("[host] bus: canvas rebuild: GPU idle wait TIMEOUT -> abort\n");
        std::fflush(stdout);
        return false;
    }
    hb_touch(h);

    // 2) 销毁旧 presenter（XeFG context）→ 还原 xefg-mfg port 补丁（下次 create 会重新 Install）
    //    P0/P1 的守卫都在这条路径上生效：destroy 失败两次 → lifetime uncertain → 放弃（调用方 exit42）。
    mgpu::host::own_presenter_destroy(own);
    own = nullptr;
    h.own_presenter = nullptr;
    mgpu::host::own_presenter_xefg_restore_port();
    if (mgpu::host::own_presenter_xefg_lifetime_uncertain()) {
        std::printf("[host] bus: canvas rebuild: xefg context lifetime uncertain -> abort (exit42)\n");
        std::fflush(stdout);
        return false;
    }

    // 3) ResizeBuffers（只改尺寸；BufferCount/Format/Flags 全部沿用当前链）
    DXGI_SWAP_CHAIN_DESC1 d1{};
    if (FAILED(h.swap->GetDesc1(&d1))) {
        std::printf("[host] bus: canvas rebuild: GetDesc1 failed\n");
        std::fflush(stdout);
        return false;
    }
    for (uint32_t i = 0; i < HostCtx::kMaxChainBuffers; ++i) { h.backbuf[i].Reset(); }
    const UINT nb = (d1.BufferCount >= 2u) ? d1.BufferCount : h.bufs;
    const HRESULT hrb = h.swap->ResizeBuffers(nb, nw, nh, d1.Format, d1.Flags);
    if (FAILED(hrb)) {
        std::printf("[host] bus: canvas rebuild: ResizeBuffers(%ux%u) hr=0x%08lX -> abort\n",
                    nw, nh, static_cast<unsigned long>(hrb));
        std::fflush(stdout);
        return false;
    }
    h.W = nw; h.H = nh; h.bufs = nb;

    // 4) 重新取后缓冲 + 重建 RTV 堆（旧描述符指向已释放的后缓冲）
    //    ResizeBuffers 之后后缓冲处于 PRESENT（D3D12 语义）→ h.state[] 直接置 PRESENT，不再做 barrier。
    h.rtv_heap.Reset();
    {
        D3D12_DESCRIPTOR_HEAP_DESC hd{};
        hd.Type = D3D12_DESCRIPTOR_HEAP_TYPE_RTV;
        hd.NumDescriptors = nb;
        if (FAILED(h.dev->CreateDescriptorHeap(&hd, IID_PPV_ARGS(&h.rtv_heap)))) {
            std::printf("[host] bus: canvas rebuild: CreateDescriptorHeap(RTV) failed\n");
            std::fflush(stdout);
            return false;
        }
        h.rtv_size = h.dev->GetDescriptorHandleIncrementSize(D3D12_DESCRIPTOR_HEAP_TYPE_RTV);
        D3D12_CPU_DESCRIPTOR_HANDLE cpu = h.rtv_heap->GetCPUDescriptorHandleForHeapStart();
        for (UINT i = 0; i < HostCtx::kMaxChainBuffers; ++i) {
            h.state[i] = D3D12_RESOURCE_STATE_PRESENT;
        }
        for (UINT i = 0; i < nb; ++i) {
            if (FAILED(h.swap->GetBuffer(i, IID_PPV_ARGS(&h.backbuf[i])))) {
                std::printf("[host] bus: canvas rebuild: GetBuffer(%u) failed\n", i);
                std::fflush(stdout);
                return false;
            }
            D3D12_RENDER_TARGET_VIEW_DESC rd{};
            rd.Format = d1.Format;
            rd.ViewDimension = D3D12_RTV_DIMENSION_TEXTURE2D;
            h.dev->CreateRenderTargetView(h.backbuf[i].Get(), &rd, cpu);
            cpu.ptr += h.rtv_size;
        }
    }
    {
        const DXGI_COLOR_SPACE_TYPE cs = (h.colour_mode_force == 1u)
            ? DXGI_COLOR_SPACE_RGB_FULL_G2084_NONE_P2020
            : DXGI_COLOR_SPACE_RGB_FULL_G22_NONE_P709;
        (void)h.swap3->SetColorSpace1(cs);
    }
    h.bb_have.store(false, std::memory_order_relaxed);
    h.bb_last.store(0u, std::memory_order_relaxed);

    // 5) canvas 尺寸相关资源全部按新尺寸重建（源纹理/PSO 保留）
    if (!h.colour.resize_sink(h.dev.Get(), nw, nh)) {
        std::printf("[host] bus: canvas rebuild: colour sink resize failed\n");
        std::fflush(stdout);
        return false;
    }
    if (h.mv_on) {
        if (!h.up.init(h.dev.Get(), nw, nh)) {
            std::printf("[host] bus: canvas rebuild: up.init(%ux%u) failed\n", nw, nh);
            std::fflush(stdout);
            return false;
        }
        bool up_ok = true;
        for (int i = 0; i < 4 && up_ok; ++i) {
            up_ok = h.up2[i].init(h.dev.Get(), nw, nh);
        }
        if (!up_ok) {
            std::printf("[host] bus: canvas rebuild: up2[4].init(%ux%u) failed\n", nw, nh);
            std::fflush(stdout);
            return false;
        }
        if (h.hud.out != nullptr && !h.hud.init(h.dev.Get(), nw, nh)) {
            std::printf("[host] bus: canvas rebuild: hud.init(%ux%u) failed\n", nw, nh);
            std::fflush(stdout);
            return false;
        }
    }
    h.lut = mgpu::fg::HudlessLut{};      // LUT/映射输出按新尺寸懒建（ensure() 比对 w/h）
    h.ui_local.Reset();                  // UI patch 本地纹理按新尺寸懒建
    if (h.of_fb.ready()) { h.of_fb.shutdown(); }   // 光流兜底按新尺寸懒建
    hb_touch(h);

    // 6) 重建 OwnPresenter（新 canvas；首批必须 k=4 —— 与 legacy 重建同一条模型规则：
    //    context 首次 Execute 用 count=1 会选 2x 模型，ported 路线后续不会切回 model16）
    unsigned kk = (h.fg_k >= 2) ? static_cast<unsigned>(h.fg_k) : 2u;
    if (kk < 4u) {
        kk = 4u;
        h.fg_k = 4;
        h.fg_target_k = 4;
        (void)h.fg.set_interp(kk - 1u);
        if (h.sync != nullptr) {
            h.sync->df_lim_k = h.fg1x.load(std::memory_order_relaxed) ? 1u : kk;
        }
    }
    auto* np = mgpu::host::own_presenter_create(h.dev.Get(), h.queue.Get(), h.swap.Get(),
                                                h.W, h.H, kk);
    hb_touch(h);
    if (np == nullptr) {
        std::printf("[host] bus: canvas rebuild: own_presenter_create(%ux%u) FAILED -> abort\n",
                    nw, nh);
        std::fflush(stdout);
        h.own_mode = false;
        return false;
    }
    h.own_presenter = np;
    own = np;
    mgpu::host::own_presenter_set_common_scratch(own, h.own_copy_q && h.q_copy != nullptr);
    (void)mgpu::host::own_presenter_set_k(own, kk);
    mgpu::host::own_presenter_set_real_only(
        own, h.fg1x.load(std::memory_order_relaxed) || h.mv_starve1x);
    mgpu::host::own_presenter_invalidate_prev(own);
    // 新 context 无历史：history reset（self-pair x2；invalidate_prev 在上一行已置位）
    mgpu::host::own_presenter_request_reset_history(own);
    g_own_exec_seq = 0ull;
    h.own_batch = 0u;
    h.bus_canvas_rebuilds.fetch_add(1u, std::memory_order_relaxed);
    std::printf("[host] bus: in-proc canvas rebuild %ux%u -> %ux%u ok k=%u (%llums)\n",
                oldW, oldH, nw, nh, kk,
                static_cast<unsigned long long>(GetTickCount64() - t0));
    std::fflush(stdout);
    return true;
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
    double t_prep0 = lc.t_prep0;
    double t_prep1 = lc.t_prep1;
    const bool trace_on = lc.trace_on;
    const bool no_bar = lc.no_bar;
    const int env_present = lc.env_present;
    const double period = lc.period;      // 测试图（非 game）路径的 kmin 兜底

    // ★ 2026-12-25（85 §9 / P2）：事件总线 EvResetLayout 的**进程内**重置（不 exit42、不换 worker）：
    //   bus_on_reset_layout（泵线程）置 bus_reset_gen 并等这里写 bus_reset_done；这里在主线程、
    //   持 ring_mu（挡住 PF 线程的 record/own presenter 使用）做 history reset，presenter 保留
    //   （canvas 不变，仅 MV/DP 源尺寸由 ring 重开切换，与 MGPU_RESTART_ON_LAYOUT=0 的语义一致）。
    // ★ 2026-12-26（86 §4-1）：canvas 变了（新 out 尺寸 != 当前 canvas）则先做 in-proc canvas 重建
    //   （见 host_bus_canvas_rebuild）：pause worker → drain 旧槽 → resize 链 → 重建资源 → 新 presenter。
    //   失败（含 lifetime uncertain）→ 写 bus_reset_ok=false + done，请求 exit 42（同 sid 重拉）并 Skip。
    {
        const uint32_t rg = h.bus_reset_gen.load(std::memory_order_acquire);
        if (rg != 0u && rg != h.bus_reset_done.load(std::memory_order_relaxed)) {
            const uint32_t tw = h.bus_reset_w.load(std::memory_order_relaxed);
            const uint32_t th = h.bus_reset_h.load(std::memory_order_relaxed);
            const bool want_canvas = (tw >= 16u && th >= 16u && (tw != h.W || th != h.H));
            bool ok = true;
            bool parked = false;
            if (want_canvas) {
                const uint32_t ow = h.W, oh = h.H;
                ok = park_pf_worker(h, 1500u);
                parked = ok;
                if (ok) {
                    std::lock_guard<std::recursive_mutex> rlk(h.ring_mu);
                    ok = host_bus_canvas_rebuild(h, tw, th);
                }
                if (ok) {
                    std::printf("[host] bus: EvResetLayout canvas %ux%u -> %ux%u rebuilt in-proc\n",
                                ow, oh, tw, th);
                } else {
                    std::printf("[host] bus: EvResetLayout canvas %ux%u -> %ux%u rebuild FAILED\n",
                                ow, oh, tw, th);
                }
                std::fflush(stdout);
            }
            if (ok) {
                std::lock_guard<std::recursive_mutex> rlk(h.ring_mu);
                auto* ownR = static_cast<mgpu::host::OwnPresenter*>(h.own_presenter);
                if (ownR != nullptr) {
                    mgpu::host::own_presenter_invalidate_prev(ownR);
                    mgpu::host::own_presenter_request_reset_history(ownR);
                }
                h.own_prev_invalid.store(false, std::memory_order_relaxed);
                h.prev_mv_slot = 0u; h.mv_slot = 0u; h.mv_seq = 0ull;
                h.pf_valid = false; h.pf_up2 = false; h.pf_set_clear(); h.cur_fallback_degraded = false;
                h.frame_colour_only = false; h.prev_colour_only = false;
                h.ring.pair_update_watermark(0ull, 0u, 0u, true);
                h.cap_fid = 0u; h.cap_qpc_ms = 0ull;
                h.pair_last_seq = 0ull; h.pair_last_fid = 0u; h.pair_last_seq12 = 0u;
                h.pair_last_was_exact = false; h.pair_last_good_slot = -1; h.pair_last_good_seq = 0ull;
                g_own_exec_seq = 0ull;
                if (want_canvas) { h.k_reset_req.store(true, std::memory_order_relaxed); }
                // ★ 2026-12-26（复现台修复）：worker 必须在**状态复位之后**才放行 ——
                //   否则 worker 会在「重建完成 → 状态复位」之间抢 ring_mu 跑 host_maybe_reinit_ring/
                //   stage_record_own_async，再被状态复位覆盖（实测 worker 随机 0xC0000005/0xC0000409）。
                if (parked) { unpark_pf_worker(h); parked = false; }
                h.bus_reset_ok.store(true, std::memory_order_relaxed);
                h.bus_reset_done.store(rg, std::memory_order_release);
                std::printf("[host] bus: in-proc layout reset done gen=%u (%s)\n", rg,
                            want_canvas ? "canvas rebuilt, state reset" : "presenter kept, history reset");
                std::fflush(stdout);
                std::printf("[ev] who=W event=reset_layout_done gen=%u t_us=%llu\n", rg,
                            (unsigned long long)mgpu::host::qpc_us());
                std::fflush(stdout);
            } else {
                // 重建失败：不写 history reset 状态（presenter 可能已空/资源不一致）→ 回落 exit 42
                if (parked) { unpark_pf_worker(h); parked = false; }
                h.bus_reset_ok.store(false, std::memory_order_relaxed);
                h.bus_reset_done.store(rg, std::memory_order_release);
                std::printf("[host] bus: in-proc layout reset gen=%u FAILED -> exit 42 (same-sid respawn)\n",
                            rg);
                std::fflush(stdout);
                std::printf("[ev] who=W event=reset_layout_fail gen=%u t_us=%llu\n", rg,
                            (unsigned long long)mgpu::host::qpc_us());
                std::fflush(stdout);
                mgpu::host::host_request_exit(42);
                return StageResult::Skip;
            }
        }
    }

    // R2：从深度 1 交接里取本批（R2 单线程下就是 push 后立刻 pop；R3 起真的会阻塞
    //   等 worker 把下一批准备好）。take=false 只在 Closing 且槽为空时出现。
    PrepSlot sl{};
    const double t_take0 = now_ms();
    {
        // ★ 2026-12-23（P3/latest-wins）：深度>1 时可提前准备下一批；取最新、丢弃更旧积压。
        static const bool s_latest = [] {
            const char* e = std::getenv("MGPU_PF_LATEST");
            return !(e != nullptr && e[0] == '0');
        }();
        PrepSlot dropped[4]{};
        uint32_t nd = 0u;
        const bool tok = (s_latest && h.pf_q.depth() > 1u)
                             ? h.pf_q.take_newest(sl, dropped, 4u, nd)
                             : h.pf_q.take(sl);
        if (!tok) { return StageResult::Quit; }
        if (nd > 0u) {
            auto* ownD = static_cast<mgpu::host::OwnPresenter*>(h.own_presenter);
            for (uint32_t di = 0; di < nd && di < 4u; ++di) {
                const PrepSlot& d = dropped[di];
                if (h.mv_on && d.mv_seq != 0ull) { h.ring.ack(d.mv_seq); }
                if (ownD != nullptr && d.own_slot >= 0) {
                    mgpu::host::own_presenter_async_discard(ownD,
                                                            static_cast<unsigned>(d.own_slot));
                }
            }
            h.pf_dropped += nd;
            static uint64_t s_last_log = 0ull;
            if (h.pf_dropped - s_last_log >= 30ull) {
                s_last_log = h.pf_dropped;
                std::printf("[pf-latest] superseded=%llu (last take dropped %u)\n",
                            static_cast<unsigned long long>(h.pf_dropped), nd);
                std::fflush(stdout);
            }
        }
    }
    // ★ 2026-12-27（热备首帧 timing）：PF worker 的 t_prep0/1 在取到本批后才写入；入口拷贝在首帧是 0，
    //   导致 [host] loop submit=36e6ms / [perf] submit=3.6e6ms。取到槽后刷新为 worker 刚写的值。
    t_prep0 = lc.t_prep0;
    t_prep1 = lc.t_prep1;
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
    SlotRelease rel{ h.pf_q };     // 离开本函数（Quit/Skip/正常）时一律 release\n    // ★ 2026-12-20（切档彻底重置）：生产端已 re-layout（layout_epoch 变了）——本槽是旧档位几何
    //   （旧环 / 旧 MV 尺寸 / 旧常量）准备的：直接丢弃（ack + 不 Execute / 不 Present），
    //   等新 epoch 的槽；随后首批新槽会触发 OwnPresenter 重建 + 全量状态复位。
    {
        const uint32_t ep_now = h.layout_epoch.load(std::memory_order_relaxed);
        if (sl.epoch != 0u && sl.epoch != ep_now) {
            if (h.mv_on && sl.mv_seq != 0ull) { h.ring.ack(sl.mv_seq); }
            ++h.layout_drop_n;
            if (h.layout_drop_n <= 8ull || (h.layout_drop_n % 60ull) == 0ull) {
                std::printf("[host] layout reset: drop stale batch (slot epoch %u != %u, drop_n=%llu)\n",
                            sl.epoch, ep_now,
                            static_cast<unsigned long long>(h.layout_drop_n));
                std::fflush(stdout);
            }
            return StageResult::Skip;
        }
    }
    // ★ 2026-12-22（方案 A）：异步槽路径下 worker acquire/拷贝失败 → 干净丢弃本批（ack+skip）。
    if (sl.own_drop) {
        if (h.mv_on && sl.mv_seq != 0ull) { h.ring.ack(sl.mv_seq); }
        ack_advance(h, sl.mv_seq);
        ++h.frame;
        return StageResult::Skip;
    }
    // R3（§6.3.2 第 1 项）：h.iv_in 的**唯一写者**是呈现侧 —— 采集侧只把它
    //   暂存进槽（in_dt_ms）。放在 mv_ok 判定之前：原来自采集时就 push，
    //   缺 MV 的那一帧同样计入。
    // ★ 2026-12-23：colour-only / 1X 批不喂输入间隔（菜单帧率不得污染 FG 的 k/节拍）。
    if (sl.in_dt_ms > 0.0 && !sl.starve1x && !sl.colour_only) { (void)h.iv_in.push(sl.in_dt_ms); }
    // ★ v4：记录/提交已由 worker 完成（`sl.submitted`）。单线程回退时现场做。
    if (!sl.submitted) {
        // S2：ours 模式用"不碰后缓冲"的记录函数（worker 没做时在这里兜底）。
        const StageResult rs = h.own_mode ? stage_record_own(lc, sl)
                                          : stage_record_submit(lc, sl);
        if (rs != StageResult::Ok) { return rs; }
    }

    // ★★ V11/V16（2026-12-21）：masked warmup —— 启动前 GPU 预热（只 Execute 不 Present）
    //   env MGPU_K_CEIL_PREWARM_MS=<max ms>（默认 0 = 关）
    //   ★ V16：结束判据改为"exec 进入稳态"：连续 PREWARM_STEADY_N 个新 exec 样本的 (max−min) ≤ 15%·p50，
    //     且至少预热 PREWARM_MIN_MS（默认 1500ms）；到 PREWARM_MS 仍未稳态则按 max 结束。
    //   预热期照常 ring.ack/ack_advance/心跳（避免 producer 判消费者失联）。
    // ★ 2026-12-22（方案 A）：异步槽模式下 prewarm 与"批环同步"冲突（prewarm 不呈现 ⇒ 槽不释放），
    //   直接跳过（prewarm 仅 MGPU_K_CEIL_PREWARM_MS 显式开启时才跑）。
    const bool own_async_active = own_async_ready(h) &&
        mgpu::host::own_presenter_async_on(static_cast<const mgpu::host::OwnPresenter*>(h.own_presenter));
    if (h.own_mode && !own_async_active) {
        static const double s_pw_ms = [] {
            const char* e = std::getenv("MGPU_K_CEIL_PREWARM_MS");
            const double v = (e != nullptr) ? std::atof(e) : 0.0;
            return (v > 0.0 && v <= 30000.0) ? v : 0.0;
        }();
        if (s_pw_ms > 0.0) {
            static const double s_pw_min_ms = [] {
                const char* e = std::getenv("MGPU_K_CEIL_PREWARM_MIN_MS");
                const double v = (e != nullptr) ? std::atof(e) : 1500.0;
                return (v >= 0.0 && v <= 10000.0) ? v : 1500.0;
            }();
            static const int s_pw_steady_n = [] {
                const char* e = std::getenv("MGPU_K_CEIL_PREWARM_STEADY_N");
                const int v = (e != nullptr) ? std::atoi(e) : 6;
                return (v >= 3 && v <= 24) ? v : 6;
            }();
            static double s_pw_t0 = -1.0;
            static bool   s_pw_done = false;
            static uint64_t s_pw_n = 0;
            static uint64_t s_pw_exec_seq = 0;
            static double s_pw_ex[24]{};
            static int    s_pw_exn = 0;
            if (!s_pw_done) {
                const double tpn = now_ms();
                if (s_pw_t0 < 0.0) { s_pw_t0 = tpn; }
                const double el = tpn - s_pw_t0;
                bool steady = false;
                if (auto* own2 = static_cast<mgpu::host::OwnPresenter*>(h.own_presenter)) {
                    mgpu::host::own_presenter_prewarm_tick(own2);   // ★ V16：prewarm 期解析 exec query
                    uint64_t eseq = 0;
                    const double ex = mgpu::host::own_presenter_exec_ms(own2, &eseq);
                    if (ex > 0.0 && eseq != s_pw_exec_seq) {
                        s_pw_exec_seq = eseq;
                        if (s_pw_exn < 24) { s_pw_ex[s_pw_exn++] = ex; }
                        else {
                            for (int i = 1; i < 24; ++i) { s_pw_ex[i - 1] = s_pw_ex[i]; }
                            s_pw_ex[23] = ex;
                        }
                    }
                    if (s_pw_exn >= s_pw_steady_n && el >= s_pw_min_ms) {
                        double tmp[24];
                        for (int i = 0; i < s_pw_exn; ++i) { tmp[i] = s_pw_ex[i]; }
                        for (int i = 1; i < s_pw_exn; ++i) {
                            const double v = tmp[i]; int j = i - 1;
                            while (j >= 0 && tmp[j] > v) { tmp[j + 1] = tmp[j]; --j; }
                            tmp[j + 1] = v;
                        }
                        const double p50 = tmp[s_pw_exn / 2];
                        double lo = 1e9, hi = 0.0;
                        for (int i = s_pw_exn - s_pw_steady_n; i < s_pw_exn; ++i) {
                            if (s_pw_ex[i] < lo) { lo = s_pw_ex[i]; }
                            if (s_pw_ex[i] > hi) { hi = s_pw_ex[i]; }
                        }
                        if (lo > 0.2 && (hi - lo) <= 0.30 * p50) { steady = true; }   // V21o: 15%→30%（DLAA exec 30~50ms 波动下 15% 永不达标→总是跑满 max）
                    }
                }
                if (el < s_pw_ms && !steady) {
                    ++s_pw_n;
                    if (h.mv_on && sl.mv_seq != 0ull) { h.ring.ack(sl.mv_seq); }
                    ack_advance(h, sl.mv_seq);
                    if (h.sync != nullptr) {
                        LARGE_INTEGER qp{};
                        QueryPerformanceCounter(&qp);
                        h.sync->presented_qpc = static_cast<uint64_t>(qp.QuadPart);
                    }
                    if ((s_pw_n % 20ull) == 0ull) {
                        std::printf("[own] prewarm %.2fs/%.1fs batches=%llu exec_n=%d (no present)\n",
                                    el * 0.001, s_pw_ms * 0.001,
                                    static_cast<unsigned long long>(s_pw_n), s_pw_exn);
                        std::fflush(stdout);
                    }
                    return StageResult::Ok;
                }
                s_pw_done = true;
                std::printf("[own] prewarm done after %.2fs (reason=%s), %llu batches, exec_n=%d -> start presenting\n",
                            el * 0.001, steady ? "steady" : "max",
                            static_cast<unsigned long long>(s_pw_n), s_pw_exn);
                std::fflush(stdout);
            }
        }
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
    // ★★ 2026-12-27：DXGK 本进程（消费者）每批真实 GPU 忙时（XeFG exec + copy + flip）
    //   与游戏进程的 gpu_own 相加 = 渲染卡每批真实成本（自动 k 的“预算”判据）
    static double s_own_gpu_ms = 0.0;
    if (mgpu::gpu_busy::ready()) {
        const double smp = static_cast<double>(mgpu::gpu_busy::take_us()) / 1000.0;
        // 单批样本噪声大（拍点抖动/偶发空批）→ EMA 0.3；冷启动直接取样本
        s_own_gpu_ms = (s_own_gpu_ms <= 0.0) ? smp : (0.7 * s_own_gpu_ms + 0.3 * smp);
    }
    g_own_gpu_ms_last = s_own_gpu_ms;   // 供 1Hz 诊断打印（host_window）

    HRESULT hr = E_FAIL;
    const uint64_t tr_p0_us = qpc_us();   // ★ P0：present 开始（阻塞前）
    const double p0 = now_ms();
    // 路线 A / S0：本迭代的关键路径分解（period 用两次 Present 入口之差，等价循环周期）
    if (t_prep1 > 0.0 && t_prep0 > 0.0) { h.loop_sum_prep += (t_prep1 - t_prep0); }
    if (t_prep1 > 0.0) { h.loop_sum_submit += (p0 - t_prep1); }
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
        // ★ 2026-12-24（启动白/青闪修复）：覆盖窗必须等**第一帧真正 Present 之后**再显示。
        //   原来在 own_presenter_present_slot 之前 ShowWindow：此时 swapchain 从未 Present 过，
        //   窗口会先显示未定义的 backbuffer（实测白/青色闪屏），等首帧 Present 回来才正常。
        // ★ S2：自持呈现 —— real 先 Present，然后 gen1..gen(k-1) 逐帧"copy 到当前后缓冲 + Present"。
        auto* own = static_cast<mgpu::host::OwnPresenter*>(h.own_presenter);
        // ★★ 2026-12-14（菜单响应慢/延迟高）：1X（生产者关 FG / MV 环饿）时只呈现真实帧一次。
        //   原来 1X 仍走 k 帧循环（k×copy + k×Present，约 k 个 vblank），每批多 25ms 延迟。
        static const bool s_force_real_only2 = []() {
            const char* e = std::getenv("MGPU_OWN_REAL_ONLY");
            return (e != nullptr) && (e[0] == '1');
        }();
        // ★ 2026-12-23：用本批的 colour_only（随槽过河），不读全局 —— depth=2 下 worker
        //   已在准备下一帧，全局值属于别的批（否则 FG 批被按 1X 只呈真帧 / 菜单批走 FG）。
        const bool real_only_now = h.mv_starve1x || h.fg1x || !h.fg_on ||
                                   sl.colour_only || s_force_real_only2;
        mgpu::host::own_presenter_set_real_only(own, real_only_now);
        ID3D12Resource* bbs[HostCtx::kMaxChainBuffers]{};
        const uint32_t nb = (h.bufs < HostCtx::kMaxChainBuffers) ? h.bufs : HostCtx::kMaxChainBuffers;
        for (uint32_t i = 0; i < nb; ++i) { bbs[i] = h.backbuf[i].Get(); }
        // ★ 2026-12-22 延迟指标：把本批颜色的 marker frame_id 交给 presenter（写 flip_trace.cap_fid），
        //   并把 lat_pres 用的 cap 快照下来（避免 present 期间被并发 drain 改写）。
        const uint32_t lat_fid0 = h.cap_fid;
        const uint64_t lat_qpc_ms0 = h.cap_qpc_ms;
        mgpu::host::own_presenter_set_cap_fid(own, lat_fid0);
        // ★★ 2026-12-22（方案 A）：异步批环 —— B 段(Execute)已在 worker 完成并提交，
        //   这里只按 120Hz 逐帧 copy+Present（present_slot 内部等 execFv、批末 Signal 释放槽）。
        const bool slot_async = (sl.own_slot >= 0) && own_async_active;
        if (slot_async) {
            // ★ 2026-12-22（方案 B v3 实验，默认关）：提前归还 PrepSlot → worker 在本批展示期间就准备下一批。
            //   复现台实测：这等价于多缓存一批（pickup→gen0 +~33ms），把 flip 省下的 ~17ms 抵消还倒亏 ~12–17ms；
            //   仅 `MGPU_OWN_EARLY_RELEASE=1` 时启用，用于 A/B/研究。
            static const bool s_early_rel = [] {
                const char* e = std::getenv("MGPU_OWN_EARLY_RELEASE");
                return (e != nullptr) && (e[0] == '1');
            }();
            if (s_early_rel) { rel.release_now(); }
            hr = mgpu::host::own_presenter_present_slot(
                     own, h.swap.Get(), bbs, h.bufs,
                     static_cast<unsigned>(sl.own_slot), h.tearing_ok, real_only_now)
                     ? S_OK : E_FAIL;
        } else {
            hr = mgpu::host::own_presenter_present(own, h.swap.Get(), bbs, h.bufs,
                                                  sl.own_real, h.tearing_ok)
                     ? S_OK : E_FAIL;
        }
        // ★ 2026-12-24（启动白/青闪修复）：首批 k 帧已 Present 完成（最后一帧是 real）后再显示覆盖窗。
        if (hr == S_OK && !h.win_shown && !sl.own_drop) { host_show_overlay(h); }
        // ★ 2026-12-19（1X 顺序）：real-only 时 B 段早退（不 Execute、不 Signal h.fence）⇒
        //   下一批 worker 的 A 段（COPY 队列 sink→realTex）不会等本批 presenter 的
        //   realTex→后缓冲拷贝（读后写竞争）。这里补一次 Signal 并推进 fval_prev_b。
        //   （async 槽模式由 present_slot / submit 的 p->fence 处理，不走这里）
        if (!slot_async && hr == S_OK && real_only_now && h.fence != nullptr) {
            std::lock_guard<std::mutex> flk(g_fence_mu);
            ++h.fval;
            (void)h.queue->Signal(h.fence.Get(), h.fval);
            h.fval_prev_b = h.fval;
        }
        // ★ 2026-12-16 延迟诊断：marker 时间 → 真帧 Present 返回（含本批 4 帧摊开）
        if (hr == S_OK && lat_fid0 != 0u) {
            const uint64_t nowm = static_cast<uint64_t>(GetTickCount64());
            const uint32_t age = static_cast<uint32_t>((nowm - (lat_qpc_ms0 & 0xFFFu)) & 0xFFFu);
            if (age < 2000u) {
                h.lat_pres_sum_ms += age; ++h.lat_pres_n;
                if (age > h.lat_pres_max) { h.lat_pres_max = age; }
            }
        }
    } else if (h.fg_on) {
        if (!h.win_shown) { host_show_overlay(h); }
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
        // ★ 2026-12-23（P1.1 闭环）：把本批"批起点 − 槽 B 提交 readyUs"（实际提前量）的 32 批中位
        //   写回 DfSync；producer 用 lead ← lead − (obs − margin)/2 闭环收敛（与 Δfence/offset 无关）。
        if (h.sync != nullptr && own_async_active && sl.own_slot >= 0 && tr_p0_us != 0ull) {
            auto* ownR = static_cast<mgpu::host::OwnPresenter*>(h.own_presenter);
            const uint64_t rdy = mgpu::host::own_presenter_async_ready_us(
                ownR, static_cast<unsigned>(sl.own_slot));
            if (rdy != 0ull) {
                static int32_t s_r[32]{};
                static uint32_t s_n = 0u, s_i = 0u;
                const int64_t d64 = static_cast<int64_t>(tr_p0_us) - static_cast<int64_t>(rdy);
                if (d64 > -60000 && d64 < 60000) {
                    s_r[s_i] = static_cast<int32_t>(d64);
                    s_i = (s_i + 1u) & 31u;
                    if (s_n < 32u) { ++s_n; }
                    int32_t tmp[32];
                    for (uint32_t k = 0u; k < s_n; ++k) { tmp[k] = s_r[k]; }
                    for (uint32_t k = 1u; k < s_n; ++k) {
                        const int32_t v = tmp[k];
                        int j = static_cast<int>(k) - 1;
                        while (j >= 0 && tmp[j] > v) { tmp[j + 1] = tmp[j]; --j; }
                        tmp[j + 1] = v;
                    }
                    h.sync->phase_ready_lead_p50_us = static_cast<uint32_t>(tmp[s_n / 2u]);
                    h.sync->phase_ready_n = s_n;
                    MemoryBarrier();
                    ++h.sync->phase_gen;
                }
            }
        }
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
        if (g_htr.pending_display && g_htr.last_applied_k == g_htr.pending_k) {
            mgpu::trace::host_event(qpc_us(), "k_display_first",
                                    "frame=%llu k=%u",
                                    static_cast<unsigned long long>(h.frame),
                                    g_htr.pending_k);
            g_htr.pending_display = false;
        }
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
    // ================= ★ 2026-12-21 P0：每批 trace（env MGPU_PACING_TRACE；默认关） =======
    {
        mgpu::trace::TraceSink& tr = mgpu::trace::host_pacing_trace();
        if (tr.on()) {
            const uint64_t tr_end_us = qpc_us();
            auto* own2 = static_cast<mgpu::host::OwnPresenter*>(h.own_presenter);
            uint64_t exec_seq = 0;
            const double exec_ms = (own2 != nullptr)
                ? mgpu::host::own_presenter_exec_ms(own2, &exec_seq) : -1.0;
            const double in_ms = sl.in_dt_ms;
            if (in_ms > 0.0) {
                g_htr.iv_ema_ms = g_htr.have_ema ? (g_htr.iv_ema_ms + 0.1 * (in_ms - g_htr.iv_ema_ms))
                                                 : in_ms;
                g_htr.have_ema = true;
            }
            const double in_hz_tr = (g_htr.iv_ema_ms > 0.05) ? (1000.0 / g_htr.iv_ema_ms) : 0.0;
            const uint32_t k_app = (own2 != nullptr) ? mgpu::host::own_presenter_k(own2) : 0u;
            const double out_est = static_cast<double>(k_app) * in_hz_tr;
            const double batch_ms = (g_htr.last_t_us > 0 && tr_end_us > g_htr.last_t_us)
                ? (static_cast<double>(tr_end_us - g_htr.last_t_us) / 1000.0) : 0.0;
            const double prep_ms = t_prep1 - t_prep0;
            const double submit_ms = p0 - t_prep1;
            const double present_ms = dt;
            // 显示真值：按批差分 GetFrameStatistics（每批一次，仅 trace 开启时）
            int64_t fs_sync_us = 0;
            uint32_t fs_ref = 0u, fs_pres = 0u;
            double vper_batch_us = 0.0;
            if (h.swap != nullptr) {
                DXGI_FRAME_STATISTICS fs{};
                if (SUCCEEDED(h.swap->GetFrameStatistics(&fs)) && fs.SyncQPCTime.QuadPart != 0) {
                    LARGE_INTEGER fq{};
                    QueryPerformanceFrequency(&fq);
                    if (fq.QuadPart > 0) {
                        fs_sync_us = static_cast<int64_t>(
                            static_cast<double>(fs.SyncQPCTime.QuadPart) * 1e6 /
                            static_cast<double>(fq.QuadPart));
                    }
                    fs_ref = fs.SyncRefreshCount;
                    fs_pres = fs.PresentCount;
                    if (g_htr.have_fs && fs_ref > g_htr.prev_fs_refresh) {
                        const double dq = static_cast<double>(fs_sync_us -
                                                              static_cast<int64_t>(g_htr.prev_fs_sync_us));
                        const double d = dq / static_cast<double>(fs_ref - g_htr.prev_fs_refresh);
                        if (d > 1000.0 && d < 100000.0) { vper_batch_us = d; }
                    }
                    g_htr.prev_fs_sync_us = static_cast<uint64_t>(fs_sync_us);
                    g_htr.prev_fs_refresh = fs_ref;
                    g_htr.prev_fs_present = fs_pres;
                    g_htr.have_fs = true;
                }
            }
            const uint64_t c_starve = h.n_ring_starve.load(std::memory_order_relaxed);
            const uint64_t c_drain = h.n_drain_fail.load(std::memory_order_relaxed);
            const uint64_t c_pair = h.n_pair_miss_total.load(std::memory_order_relaxed);
            const uint64_t c_acq = h.n_acq.load(std::memory_order_relaxed);
            const uint64_t c_fail = static_cast<uint64_t>(n_fail);
            const uint64_t c_late = h.pacer_late;
            uint64_t d_starve = 0, d_drain = 0, d_pair = 0, d_acq = 0, d_fail = 0, d_late = 0;
            if (g_htr.have_prev) {
                d_starve = c_starve - g_htr.prev_starve;
                d_drain = c_drain - g_htr.prev_drain;
                d_pair = c_pair - g_htr.prev_pair;
                d_acq = c_acq - g_htr.prev_acq;
                d_fail = c_fail - g_htr.prev_fail;
                d_late = c_late - g_htr.prev_late;
            }
            g_htr.prev_starve = c_starve; g_htr.prev_drain = c_drain;
            g_htr.prev_pair = c_pair; g_htr.prev_acq = c_acq;
            g_htr.prev_fail = c_fail; g_htr.prev_late = c_late;
            g_htr.have_prev = true;
            const uint32_t df_lim = (h.sync != nullptr) ? h.sync->df_lim_k : 0u;
            const uint32_t k_tgt = h.ctl.k_target();
            char fl[64]{};
            std::snprintf(fl, sizeof(fl), "%s%s%s",
                          (k_app != 0u && k_app != g_htr.pending_k && g_htr.pending_display) ? "P" : "",
                          SUCCEEDED(hr) ? "ok" : "fail",
                          h.fg1x.load(std::memory_order_relaxed) ? ",1x" : "");
            tr.Row("%llu,%llu,%llu,%d,%u,%.3f,%.3f,%.1f,%.3f,%.3f,%.3f,%.2f,%llu,%.3f,"
                   "%llu,%llu,%lld,%u,%u,%.1f,%llu,%llu,%llu,%llu,%u,%llu,%llu,%d,%u,%u,%u,%u,0x%08lX,%s,%u",
                   static_cast<unsigned long long>(tr_end_us),
                   static_cast<unsigned long long>(++g_htr.seq),
                   static_cast<unsigned long long>(h.frame),
                   h.fg_k, k_app, in_ms, g_htr.iv_ema_ms, out_est,
                   batch_ms, prep_ms, submit_ms, exec_ms,
                   static_cast<unsigned long long>(exec_seq),
                   present_ms,
                   static_cast<unsigned long long>(tr_p0_us),
                   static_cast<unsigned long long>(tr_end_us),
                   static_cast<long long>(fs_sync_us), fs_ref, fs_pres, vper_batch_us,
                   static_cast<unsigned long long>(d_starve),
                   static_cast<unsigned long long>(d_drain),
                   static_cast<unsigned long long>(d_pair),
                   static_cast<unsigned long long>(d_acq),
                   0u,
                   static_cast<unsigned long long>(d_fail),
                   static_cast<unsigned long long>(d_late),
                   h.vpll.locked() ? 1 : 0,
                   df_lim, k_tgt, h.bufs, 0u,
                   static_cast<unsigned long>(hr), fl, h.cap_fid);
            g_htr.last_t_us = tr_end_us;
        }
    }
    // ================= ★ 2026-12-21 V4：CeilingSelector（MGPU_K_CEILING=1，每批） ==========
    if (h.k_auto) {
        static const bool s_ceil_on = [] {
            const char* e = std::getenv("MGPU_K_CEILING");
            return !(e != nullptr && e[0] == '0');   // ★ V22：默认开启；=0 回退
        }();
        if (s_ceil_on) {
            static mgpu::fg::CeilingSelector s_csel = [] {
                // ★ V10：暖机参数可由 env 覆盖（默认 Config{} = warmup 5000ms / 跳 kmax）
                mgpu::fg::CeilingSelector::Config c{};
                // ★ V12：若启用 masked prewarm（MGPU_K_CEIL_PREWARM_MS>0），GPU 已预热 →
                //   selector 自身暖机门控默认缩短到 1s（否则白等 5s，期间 k4@4K 仍会偶发丢 vblank）；
                //   显式 MGPU_K_CEIL_WARMUP_MS 仍可覆盖。
                if (const char* pe = std::getenv("MGPU_K_CEIL_PREWARM_MS")) {
                    const double pv = std::atof(pe);
                    if (pv > 0.0 && pv <= 30000.0) { c.warmup_ms = 1000.0; }
                }
                if (const char* e = std::getenv("MGPU_K_CEIL_WARMUP_MS")) {
                    const double v = std::atof(e);
                    if (v >= 0.0 && v < 60000.0) { c.warmup_ms = v; }
                }
                if (const char* e = std::getenv("MGPU_K_CEIL_CAP_UP")) {
                    if (e[0] == '0') { c.proactive_mode = 0; }   // 兼容旧开关
                }
                if (const char* e = std::getenv("MGPU_K_CEIL_PROACTIVE")) {
                    if (std::strcmp(e, "off") == 0) { c.proactive_mode = 0; }
                    else if (std::strcmp(e, "evidence") == 0) { c.proactive_mode = 1; }
                    else if (std::strcmp(e, "margin") == 0) { c.proactive_mode = 2; }
                }
                if (const char* e = std::getenv("MGPU_K_CEIL_GAMMA")) {
                    const double v = std::atof(e);
                    if (v >= 0.0 && v <= 0.5) { c.gamma_cons = v; }
                }
                if (const char* e = std::getenv("MGPU_K_CEILING_START_K")) {
                    const int v = std::atoi(e);
                    if (v >= 2 && v <= 6) { c.start_k = v; }
                }
                if (const char* e = std::getenv("MGPU_K_CEIL_DOWN_BLOCK")) {
                    c.down_block = (e[0] == '1');   // 默认 0=不封锁失败的降档目标（V21m 实验）
                }
                if (const char* e = std::getenv("MGPU_K_CEIL_RETRY_MS")) {
                    const double v = std::atof(e);
                    if (v >= 0.0 && v <= 3600000.0) { c.block_retry_ms = v; }
                }
                // ★ 2026-12-27（PBZ k 偏高一档）：容量表样本最大年龄（ms；0=永不过期=旧行为）
                if (const char* e = std::getenv("MGPU_K_CEIL_CONS_AGE_MS")) {
                    const double v = std::atof(e);
                    if (v >= 0.0 && v <= 3600000.0) { c.cons_max_age_ms = v; }
                }
                // ★ V24（VRR 带容忍）：短窗欠供容差 / slip 带门 —— A/B 用
                //   MGPU_K_CEIL_UNDER_SHORT=0.05（默认）|0=旧行为(99%)；MGPU_K_CEIL_SLIP_BAND=0 回旧 slip 升档
                if (const char* e = std::getenv("MGPU_K_CEIL_UNDER_SHORT")) {
                    const double v = std::atof(e);
                    if (v >= 0.0 && v <= 0.5) { c.under_short_frac = v; }
                }
                if (const char* e = std::getenv("MGPU_K_CEIL_SLIP_BAND")) {
                    c.slip_needs_out_below_band = !(e[0] == '0');
                }
                // ★ V25（带内不升档补全 + 退避）：A/B 用
                //   MGPU_K_CEIL_BAND_GATE=0   → 短窗/slip 不看长窗是否出带（旧 V24 行为）
                //   MGPU_K_CEIL_UNDER_SHORT_DEEP=<frac>（默认 0.15）→ 短窗深跌阈值
                //   MGPU_K_CEIL_DOWN_SHORT_MS=<ms>（默认 5000）→ down 后多久内被拉回算失败
                if (const char* e = std::getenv("MGPU_K_CEIL_BAND_GATE")) {
                    c.band_gate_short = !(e[0] == '0');
                }
                if (const char* e = std::getenv("MGPU_K_CEIL_UNDER_SHORT_DEEP")) {
                    const double v = std::atof(e);
                    if (v >= 0.0 && v <= 0.6) { c.under_short_deep_frac = v; }
                }
                if (const char* e = std::getenv("MGPU_K_CEIL_DOWN_SHORT_MS")) {
                    const double v = std::atof(e);
                    if (v >= 0.0 && v <= 60000.0) { c.down_short_ms = v; }
                }
                // ★ 2026-12-28（PRAGMATA 4→5 假升档）：升档带边容差 = 与 verify_tol 对齐
                //   （默认 0.01=旧行为 114.84；PRAGMATA 设 0.03 → 112.5，1s 瞬时跌到 114.3~114.5 不再升档）
                //   同时设 band_edge_frac（slip 证据门 outBelowBand 也按同一边界判，否则 slip≥3 仍会升档）
                if (const char* e = std::getenv("MGPU_K_CEIL_UNDER_FRAC")) {
                    const double v = std::atof(e);
                    if (v >= 0.0 && v <= 0.2) { c.under_frac = v; c.band_edge_frac = v; }
                }
                // ★ 2026-12-28：verify/升档口径 = exec（消费卡能否按节拍吐 k 帧）；
                //   不依赖 FrameStatistics 的 out/slip（消费卡无硬件 flip meter，flip 计数不可靠）
                // ★ 2026-12-28：名义输出“持续出带”才算欠供（躲开降档后游戏爬升的瞬态；gpu_busy 爬升中不变）
                if (const char* e = std::getenv("MGPU_K_CEIL_UNDER_SLOW_MS")) {
                    const double v = std::atof(e);
                    if (v >= 0.0 && v <= 10000.0) { c.under_slow_ms = v; }
                }
                // ★ 2026-12-28：k 只由 gpu_busy 决定
                if (const char* e = std::getenv("MGPU_K_CEIL_GPU_ONLY")) {
                    c.gpu_busy_only = (e[0] == '1');
                }
                if (const char* e = std::getenv("MGPU_K_CEIL_VERIFY")) {
                    c.verify_by_exec = (std::strcmp(e, "exec") == 0);
                    c.verify_skip    = (std::strcmp(e, "off") == 0);   // 取消 verify 环节
                }
                // ★ 2026-12-27（RE Engine PRAGMATA）：slipfast 钝化（连续 N 窗欠供才升档；默认 1=旧行为）
                if (const char* e = std::getenv("MGPU_K_CEIL_SLIP_HOLD")) {
                    const int v = std::atoi(e);
                    if (v >= 1 && v <= 8) { c.slip_fast_hold = v; }
                }
                // ★ 2026-12-27（RE Engine PRAGMATA）：busy/wall 门槛（限帧器压住游戏时 wall=tick，
                //   busy/wall≈0.35 → 旧 0.50 会把供给样本全丢）。默认 0.50。
                if (const char* e = std::getenv("MGPU_K_CEIL_GPU_BOUND")) {
                    const double v = std::atof(e);
                    if (v >= 0.05 && v <= 1.0) { c.gpu_bound_frac = v; }
                }
                // ★ 2026-12-27 late：DXGK 预算门（默认关；实测会误否决）
                if (const char* e = std::getenv("MGPU_K_CEIL_GPU_BUDGET")) {
                    c.gpu_own_budget = (e[0] == '1');
                }
                // ★ V23（VRR 区间 [C', C]）：c_hz 跟面板上限（MGPU_VRR_MAX_HZ，默认 120）；
                //   band 下界默认 = C·(1−C/3600)（120→116），也可用 MGPU_K_BAND_LO 直接指定 fps；
                //   之前这里 c_hz/target 写死 120/116 —— 换 144Hz 面板时判定带就错了。
                {
                    double hz = 120.0;
                    if (const char* e = std::getenv("MGPU_VRR_MAX_HZ")) {
                        const double v = std::atof(e);
                        if (v >= 30.0 && v <= 1000.0) { hz = v; }
                    }
                    c.c_hz = hz;
                    c.target_fps = hz - hz * hz / 3600.0;   // VRR 区间下界（C'）
                    if (const char* e = std::getenv("MGPU_K_BAND_LO")) {
                        const double v = std::atof(e);
                        if (v >= 20.0 && v <= hz) { c.target_fps = v; c.band_lo_fps = v; }
                    }
                    c.band_hi_fps = hz;                     // VRR 区间上界（C）
                }
                return mgpu::fg::CeilingSelector(c);
            }();
            auto* own3 = static_cast<mgpu::host::OwnPresenter*>(h.own_presenter);
            const uint64_t now_us = qpc_us();
            // ★ 过渡/撤销/初始化/冻结开始时清 out 滑窗：避免旧 k 的低输出污染新状态（V4 down45 观察到的假 UP）
            {
                static int s_prev_state = -1;
                const int st_now = static_cast<int>(s_csel.state());
                if (st_now != s_prev_state) {
                    if (st_now == static_cast<int>(mgpu::fg::CeilingSelector::State::Init) ||
                        st_now == static_cast<int>(mgpu::fg::CeilingSelector::State::Transition) ||
                        st_now == static_cast<int>(mgpu::fg::CeilingSelector::State::Undo) ||
                        st_now == static_cast<int>(mgpu::fg::CeilingSelector::State::Freeze)) {
                        g_kcm.wn = 0;
                    }
                    s_prev_state = st_now;
                }
            }
            // ★ 2026-12-28（PRAGMATA/RE 3↔4 假欠供）：**换档也清 out 滑窗**。
            //   实测（lim_trace）：限帧器节拍本身是精确的（tick=33.3/25.0ms ±0.1），但换档那 1s 内
            //   会混两档（如 19 批 k=4 + 15 批 k=3 → 34 帧/s）。0.6s 的 PresentCount 窗跨两次 k ⇒
            //   out_decl = in×k_new > 120（过供）→ 呈现被 120 上限削 → out_meas 掉到 112~115
            //   → 被 slipfast/under 误判成欠供 → 升档 → 又试探下降，来回抖。
            //   换档即清窗后 out/out_short 只在单一 k 下统计（out_settled 需 ≥0.4s 样本，verify 自然等齐）。
            {
                static int s_prev_k = -1;
                const int k_now = (own3 != nullptr)
                    ? static_cast<int>(mgpu::host::own_presenter_k(own3))
                    : (h.fg_k > 0 ? h.fg_k : 0);
                if (k_now != s_prev_k) {
                    if (s_prev_k > 0 && k_now > 0) { g_kcm.wn = 0; }
                    s_prev_k = k_now;
                }
            }
            // --- 显示真值：滑窗 out_fps（ΔPresentCount/Δt，约 0.6s 长窗 + ~0.18s 短窗） ---
            double out_fps = 0.0;
            double out_fps_short = 0.0;
            if (h.swap != nullptr) {
                DXGI_FRAME_STATISTICS fs{};
                if (SUCCEEDED(h.swap->GetFrameStatistics(&fs)) && fs.SyncQPCTime.QuadPart != 0) {
                    const double tnow = static_cast<double>(now_us) / 1e6;
                    if (g_kcm.have_fs) {
                        if (g_kcm.wn >= 32) {
                            for (int i = 1; i < 32; ++i) { g_kcm.wt[i-1] = g_kcm.wt[i]; g_kcm.wp[i-1] = g_kcm.wp[i]; }
                            g_kcm.wn = 31;
                        }
                        g_kcm.wt[g_kcm.wn] = tnow;
                        g_kcm.wp[g_kcm.wn] = fs.PresentCount;
                        ++g_kcm.wn;
                    }
                    g_kcm.have_fs = true;
                    g_kcm.last_fs_t = tnow;
                    g_kcm.last_fs_p = fs.PresentCount;
                    g_kcm.last_fs_r = fs.SyncRefreshCount;
                    int i0 = 0;
                    while (i0 + 2 < g_kcm.wn && (tnow - g_kcm.wt[i0]) > 0.6) { ++i0; }
                    if (g_kcm.wn - i0 >= 4) {
                        const double dt = g_kcm.wt[g_kcm.wn - 1] - g_kcm.wt[i0];
                        const uint32_t dp = g_kcm.wp[g_kcm.wn - 1] - g_kcm.wp[i0];
                        if (dt > 0.05 && dp > 0) { out_fps = static_cast<double>(dp) / dt; }
                    }
                    if (g_kcm.wn >= 2) {   // 短窗（~0.18s）：快速发现短暂欠供（V4 rand 待调项）
                        int j0 = g_kcm.wn - 1;
                        while (j0 > 0 && (tnow - g_kcm.wt[j0 - 1]) <= 0.18) { --j0; }
                        if (g_kcm.wn - j0 >= 2) {
                            const double dt2 = g_kcm.wt[g_kcm.wn - 1] - g_kcm.wt[j0];
                            const uint32_t dp2 = g_kcm.wp[g_kcm.wn - 1] - g_kcm.wp[j0];
                            if (dt2 > 0.02 && dp2 > 0) { out_fps_short = static_cast<double>(dp2) / dt2; }
                        }
                    }
                }
            }
            // ★ V15：out 窗口是否 settled（0.6s 长窗需至少累积 0.4s 样本；否则校验会被旧档翻转污染）
            bool out_settled = false;
            if (h.swap != nullptr && g_kcm.wn >= 4) {
                const double tnow2 = static_cast<double>(now_us) / 1e6;
                int i0s = 0;
                while (i0s + 2 < g_kcm.wn && (tnow2 - g_kcm.wt[i0s]) > 0.6) { ++i0s; }
                if (g_kcm.wn - i0s >= 4 &&
                    (g_kcm.wt[g_kcm.wn - 1] - g_kcm.wt[i0s]) >= 0.4) {
                    out_settled = true;
                }
            }
            // --- 供给能力样本：实验可注入 CAP_FPS；否则用 producer cap（默认仅在限帧器未压时） ---
            //   MGPU_K_CEIL_CAP_MODE=auto(默认)|period|work|nowait
            //     auto  : wait<1ms 时 period_p50（未限帧 = 游戏自身节奏）
            //     period: 始终 period_p50
            //     work  : 限帧器在压时用 work_p50（渲染侧帧耗时，P1 代理；bench 可能因 harness 睡眠被跳过而高估）
            //     nowait: 限帧器在压时用 work_p50 + outside_p50 = period − wait（去闸门周期）
            static const int s_cap_mode = [] {
                const char* e = std::getenv("MGPU_K_CEIL_CAP_MODE");
                if (e == nullptr) { return 0; }
                if (std::strcmp(e, "period") == 0) { return 1; }
                if (std::strcmp(e, "work") == 0) { return 2; }
                if (std::strcmp(e, "nowait") == 0) { return 3; }
                return 0;
            }();
            static const double s_fake_cap_fps = [] {
                const char* e = std::getenv("MGPU_K_CEIL_CAP_FPS");
                const double v = (e != nullptr) ? std::atof(e) : 0.0;
                return (v > 1.0 && v < 1000.0) ? v : 0.0;
            }();
            // ★ V21e/21f：短释放窗口（DfSync.probe）—— 默认关闭（实测会引起周期性掉帧/振荡且测到的是消费节奏）
            static const bool s_probe_opt_in = [] {
                const char* e = std::getenv("MGPU_K_CEIL_PROBE");
                return (e != nullptr) && (e[0] == '1');
            }();
            static uint32_t s_probeSeenGen = 0u;
            static double   s_probeNativeMs = 0.0;
            static uint32_t s_probeQpcMs = 0u;
            bool probe_new = false;
            if (h.sync != nullptr && s_probe_opt_in) {
                const uint32_t g1 = *static_cast<volatile uint32_t*>(&h.sync->probe.gen);
                const uint32_t nat = h.sync->probe.native_p50_us;
                const uint32_t pn = h.sync->probe.n;
                const uint32_t pq = h.sync->probe.qpc_ms;
                MemoryBarrier();
                const uint32_t g2 = *static_cast<volatile uint32_t*>(&h.sync->probe.gen);
                if (g1 == g2 && g1 != s_probeSeenGen && pn >= 3u && nat > 500u) {
                    s_probeSeenGen = g1;
                    s_probeNativeMs = static_cast<double>(nat) / 1000.0;
                    s_probeQpcMs = pq;
                    probe_new = true;
                }
            }
            double cap_ms = 0.0;
            if (s_fake_cap_fps > 0.0) {
                cap_ms = 1000.0 / s_fake_cap_fps;
            } else if (h.sync != nullptr &&
                       h.sync->cap.valid == mgpu::kDfSyncCapability &&
                       h.sync->cap.period_p50_us > 500u) {
                const double period_ms = static_cast<double>(h.sync->cap.period_p50_us) / 1000.0;
                const double work_ms = static_cast<double>(h.sync->cap.work_p50_us) / 1000.0;
                const double outside_ms = static_cast<double>(h.sync->cap.outside_p50_us) / 1000.0;
                const bool wait_high = (h.sync->cap.wait_p50_us >= 1000u);
                if (s_cap_mode == 1) {
                    cap_ms = period_ms;
                } else if (s_cap_mode == 2) {
                    cap_ms = (wait_high && work_ms > 0.2) ? work_ms : period_ms;
                } else if (s_cap_mode == 3) {
                    cap_ms = (wait_high && (work_ms + outside_ms) > 0.2)
                                 ? (work_ms + outside_ms) : period_ms;
                } else {
                    // ★ V18（真机实测）：auto 模式在限帧器压住（wait>=1ms）时改用 producer 的
                    //   work_p50（P2-5 三时间戳，限帧免疫的游戏自身帧耗时）——真机 PBZ 实测
                    //   wait=29ms 时 work=12.7ms（native≈78fps），而 auto 旧逻辑给 0 ⇒ 永无供给证据
                    //   ⇒ 无法降档（卡在 k=6，原始帧率仅 20fps）。
                    // ★ V21f：真机实测限帧器压住时 work≈tick（32ms）不可作供给；auto 仅未压时给 period
                    // ★ V23（Step 1b 真机 2077）：若 period 恰≈当前 tick（k·1000/C），说明输入仍被钉在
                    //   C/k（限帧器压着，但 producer 的 wait 信号被相位改动/缺失）→ 不能当原生供给：
                    //   否则 Ftail=1000/period=target/k，(k−1)·Ftail ≥ target·1.03 永不成立 ⇒ k 只升不降。
                    if (!wait_high) {
                        const double kk = static_cast<double>(h.fg_k > 0 ? h.fg_k : 1);
                        const double chz = (h.panel_hz > 1.0) ? h.panel_hz : 120.0;
                        const double tick_ms = kk * 1000.0 / chz;
                        const double d_tick = (period_ms > tick_ms) ? (period_ms - tick_ms)
                                                                    : (tick_ms - period_ms);
                        const bool period_is_tick = (tick_ms > 1.0) && (d_tick <= 0.02 * tick_ms);
                        if (!period_is_tick) { cap_ms = period_ms; }
                    }
                    (void)work_ms;
                }
            }
            // ★ V21e：短释放窗口原生帧间隔优先（新鲜 <20s）
            if (s_probeNativeMs > 0.5 && s_probeQpcMs != 0u) {
                const uint32_t nowms2 = static_cast<uint32_t>(GetTickCount64());
                if ((nowms2 - s_probeQpcMs) < 20000u) { cap_ms = s_probeNativeMs; }
            }
            // --- 每批 exec / 固定开销 ---
            uint64_t exec_seq = 0;
            double exec_ms = (own3 != nullptr) ? mgpu::host::own_presenter_exec_ms(own3, &exec_seq) : -1.0;
            const unsigned exec_k = (own3 != nullptr) ? mgpu::host::own_presenter_exec_k(own3) : 0u;
            if (exec_ms < 0.0) { exec_ms = 0.0; }
            const double ovh_ms = (t_prep1 - t_prep0) + (p0 - t_prep1);
            // --- 计数增量 / 生命周期 ---
            const uint64_t cs = h.n_ring_starve.load(std::memory_order_relaxed);
            const uint64_t cd = h.n_drain_fail.load(std::memory_order_relaxed);
            const uint64_t cp = h.n_pair_miss_total.load(std::memory_order_relaxed);
            bool starved = false;
            if (g_kcm.have_prev) {
                starved = (cs > g_kcm.prev_starve) || (cd > g_kcm.prev_drain) || (cp > g_kcm.prev_pair);
            }
            g_kcm.prev_starve = cs; g_kcm.prev_drain = cd; g_kcm.prev_pair = cp;
            g_kcm.have_prev = true;
            const uint32_t ep = h.layout_epoch.load(std::memory_order_relaxed);
            const bool layout_reset = g_kcm.have_epoch && (ep != g_kcm.prev_epoch);
            g_kcm.prev_epoch = ep; g_kcm.have_epoch = true;
            const bool frozen = h.fg1x.load(std::memory_order_relaxed) || !h.fg_on ||
                                sl.colour_only;
            // ★ V21e：周期性请求短释放窗口（12s；稳态且 k>kmin；ceiling auto cap 模式；非冻结）
            if (s_probe_opt_in && h.sync != nullptr && h.k_auto && s_cap_mode == 0 && s_csel.TargetK() > 2 && !frozen) {
                static uint32_t s_lastReqMs = 0u;
                const uint32_t nowms = static_cast<uint32_t>(GetTickCount64());
                if (s_lastReqMs == 0u || (nowms - s_lastReqMs) >= 12000u) {
                    s_lastReqMs = nowms;
                    InterlockedIncrement(reinterpret_cast<volatile LONG*>(&h.sync->probe.req));
                }
            }
            // ★ V13：slip（本批多出的 vblank = ΔRefreshCount − k_applied，>0 即丢帧证据）
            int slip_vbl = 0;
            if (h.swap != nullptr) {
                DXGI_FRAME_STATISTICS fsb{};
                if (SUCCEEDED(h.swap->GetFrameStatistics(&fsb)) && fsb.SyncQPCTime.QuadPart != 0) {
                    if (g_kcm.have_batch_r && fsb.SyncRefreshCount >= g_kcm.prev_batch_r) {
                        const int k_app_now = (own3 != nullptr)
                            ? static_cast<int>(mgpu::host::own_presenter_k(own3))
                            : (h.fg_k > 0 ? h.fg_k : 0);
                        const int dR = static_cast<int>(fsb.SyncRefreshCount - g_kcm.prev_batch_r);
                        if (k_app_now > 0) {
                            // ★ V13：带符号 ΔRefresh−k（批边界采样可有 ±1 噪声，selector 窗口求和抵消）
                            slip_vbl = dR - k_app_now;
                            if (slip_vbl > 4) { slip_vbl = 4; }
                            if (slip_vbl < -4) { slip_vbl = -4; }
                        }
                    }
                    g_kcm.prev_batch_r = fsb.SyncRefreshCount;
                    g_kcm.have_batch_r = true;
                }
            }
            // ★ V21e/V21h：读 DfSync.gpu（seqlock gen 双读）+ 1Hz 样本中位平滑 + 安全系数（默认 1.25）
            //   （真机：DLAA busy_p50=25.8 但实际帧 31~32ms —— GPU 忙时不含 CPU/引擎部分 → ×系数 估帧时间）
            // ★ Step 1c（A/B 实验）：系数可由 env MGPU_K_CEIL_GPU_SAFETY 覆盖（默认 1.25；
            //   设 1.00 = 不做放大，供给直接用 GPU busy 估计 → F_tail 更高、更激进降档）。
            static const double s_gpuSafety = []() {
                double v = 1.25;
                const char* e = std::getenv("MGPU_K_CEIL_GPU_SAFETY");
                if (e != nullptr && e[0] != '\0') {
                    const double x = std::atof(e);
                    if (x >= 0.5 && x <= 2.5) { v = x; }
                }
                std::printf("[host] k_ceil: gpu_safety=%.2f (MGPU_K_CEIL_GPU_SAFETY, default 1.25)\n", v);
                std::fflush(stdout);
                return v;
            }();
            // ★ V25（真机数据）：有 producer 成本时代码把系数用死 1.0 → F_tail 41–46 而真实 p90 只有 38.7
            //   （gpu busy p90 24.7+prod1.1 → 3×38.7=116.2 < 119.5）→ 每 15s 误试一次 k=3 并失败。
            //   现在 prod_ok 时也保留小安全系数（MGPU_K_CEIL_PROD_SAFETY，默认 1.10）。
            static const double s_prodSafety = []() {
                double v = 1.10;
                const char* e = std::getenv("MGPU_K_CEIL_PROD_SAFETY");
                if (e != nullptr && e[0] != '\0') {
                    const double x = std::atof(e);
                    if (x >= 0.8 && x <= 2.0) { v = x; }
                }
                std::printf("[host] k_ceil: prod_safety=%.2f (MGPU_K_CEIL_PROD_SAFETY, default 1.10)\n", v);
                std::fflush(stdout);
                return v;
            }();
            // ★ 2026-12-24（渲染卡成本模型）：读 producer 成本（CPU busy rec+sub + encode sum）。
            //   gpu-busy 探针只看到游戏自身队列；T_render = gpu_game_busy + prod_cost 才是渲染卡每帧真实成本。
            double prod_cost_ms = 0.0;
            bool prod_ok = false;
            if (h.sync != nullptr) {
                for (int tr = 0; tr < 2; ++tr) {
                    const uint32_t g1 = *static_cast<volatile uint32_t*>(&h.sync->render.gen);
                    if (h.sync->render.valid != mgpu::kDfRenderCostValid) { break; }
                    const uint32_t qpc = h.sync->render.qpc_ms;
                    const uint32_t cpu = h.sync->render.cpu_avg_us;
                    const uint32_t enc = h.sync->render.enc_sum_us;
                    MemoryBarrier();
                    const uint32_t g2 = *static_cast<volatile uint32_t*>(&h.sync->render.gen);
                    if (g1 == g2) {
                        const uint32_t now32 = static_cast<uint32_t>(GetTickCount64() & 0xFFFFFFFFull);
                        if (g1 != 0u && cpu > 0u && enc > 0u && (now32 - qpc) < 5000u) {
                            prod_cost_ms = (static_cast<double>(cpu) + static_cast<double>(enc)) / 1000.0;
                            prod_ok = true;
                        }
                        break;
                    }
                }
            }
            double gpu_game90 = 0.0, gpu_busy90 = 0.0, gpu_wall = 0.0;
            bool gpu_src_dxgk = false;
            if (h.sync != nullptr) {
                static uint64_t s_gpuSeenTok = 0ull;
                static double s_gb[8]{}; static double s_gw[8]{}; static int s_gn = 0, s_gi = 0;
                // ★ 2026-12-28：gpu_busy 来源选择（MGPU_K_CEIL_GPU_SRC=auto|dxgk|probe）
                //   dxgk  = gpu_own：内核 D3DKMTQueryStatistics(PROCESS_NODE).RunningTime 换算的
                //           **每进程每帧真实 GPU 忙时**（引擎无关：不看 ExecuteCommandLists 条数、
                //           不受我们限帧 wall 拉长影响）—— PRAGMATA/RE 上唯一可用的 gpu_busy。
                //   probe = 旧 ExecuteCommandLists timestamp 探针（h.sync->gpu；2077/PBZ/Wuchang 在用）
                //   两个来源共用 2077 的同一套口径：8×1Hz 中位 + 轻载快速跟随 + safety(1.10/1.25) + prodCost。
                static const int s_gpuSrc = [] {
                    const char* e = std::getenv("MGPU_K_CEIL_GPU_SRC");
                    if (e != nullptr && std::strcmp(e, "dxgk") == 0) { return 1; }
                    if (e != nullptr && std::strcmp(e, "probe") == 0) { return 2; }
                    return 0;   // auto：有 DXGK 就用 DXGK
                }();
                static const bool s_srcLogged = [] {
                    std::printf("[host] k_ceil: gpu_src=%s (MGPU_K_CEIL_GPU_SRC, auto=dxgk-if-valid)\n",
                                (s_gpuSrc == 1) ? "dxgk" : (s_gpuSrc == 2) ? "probe" : "auto");
                    std::fflush(stdout);
                    return true;
                }();
                (void)s_srcLogged;
                uint32_t sb50 = 0u, sw50 = 0u;
                uint64_t tok = 0ull;
                if (tok == 0ull && s_gpuSrc != 1) {   // (B/探针) 旧 ExecuteCommandLists timestamp（2077/PBZ/Wuchang 优先）
                    for (int tr = 0; tr < 2; ++tr) {
                        const uint32_t g1 = *static_cast<volatile uint32_t*>(&h.sync->gpu.gen);
                        if (h.sync->gpu.valid != mgpu::kDfGpuBusyValid) { break; }
                        const uint32_t b50 = h.sync->gpu.busy_p50_us;
                        const uint32_t w50 = h.sync->gpu.wall_p50_us;
                        const uint32_t ip50 = h.sync->gpu.intercepts_p50;
                        MemoryBarrier();
                        const uint32_t g2 = *static_cast<volatile uint32_t*>(&h.sync->gpu.gen);
                        if (g1 == g2) {
                            static const uint32_t s_gpuIpMin = []() -> uint32_t {
                                uint32_t v = 8u;
                                const char* e = std::getenv("MGPU_K_CEIL_GPU_IP_MIN");
                                if (e != nullptr && e[0] != '\0') {
                                    const int x = std::atoi(e);
                                    if (x >= 0 && x <= 4096) { v = static_cast<uint32_t>(x); }
                                }
                                std::printf("[host] k_ceil: gpu_ip_min=%u (MGPU_K_CEIL_GPU_IP_MIN, default 8)\n", v);
                                std::fflush(stdout);
                                return v;
                            }();
                            if (g1 != 0u && w50 > 500u && b50 > 200u && ip50 >= s_gpuIpMin) {
                                sb50 = b50; sw50 = w50; tok = (2ull << 32) | g1;
                            }
                            break;
                        }
                    }
                }
                if (tok == 0ull && s_gpuSrc != 2) {   // (A/DXGK) 内核统计（auto 时 = 探针无样本才用）
                    for (int tr = 0; tr < 2 && tok == 0ull; ++tr) {
                        const uint32_t o1 = *static_cast<volatile uint32_t*>(&h.sync->gpu_own.gen);
                        if (h.sync->gpu_own.valid != mgpu::kDfGpuOwnValid) { break; }
                        const uint32_t q   = h.sync->gpu_own.qpc_ms;
                        const uint32_t p50 = h.sync->gpu_own.p50_us;
                        const uint32_t p90 = h.sync->gpu_own.p90_us;
                        const uint32_t hz  = h.sync->gpu_own.sample_hz;
                        MemoryBarrier();
                        const uint32_t o2 = *static_cast<volatile uint32_t*>(&h.sync->gpu_own.gen);
                        if (o1 == o2) {
                            const uint32_t now32 = static_cast<uint32_t>(GetTickCount64() & 0xFFFFFFFFull);
                            // ★ 采样口径：MGPU_K_CEIL_GPU_SAMPLE=p50(默认, 与 2077 探针 b50 一致)|p90
                            //   （RE 场景帧时间方差大：p50≈19ms 而 p90≈27ms，k=3 需要 p90 才能判"不可行"）
                            static const int s_smp = [] {
                                const char* e = std::getenv("MGPU_K_CEIL_GPU_SAMPLE");
                                return (e != nullptr && std::strcmp(e, "p90") == 0) ? 1 : 0;
                            }();
                            const uint32_t use = (s_smp == 1 && p90 > 0u) ? p90 : p50;
                            if (o1 != 0u && use > 200u && hz > 0u && (now32 - q) < 5000u) {
                                sb50 = use;
                                sw50 = 1000000u / hz;      // 每帧 wall（≈ 1000/采样帧率）
                                tok = (1ull << 32) | o1;
                                gpu_src_dxgk = true;
                            }
                            break;
                        }
                    }
                }
                if (tok != 0ull && tok != s_gpuSeenTok) {
                    s_gpuSeenTok = tok;
                    s_gb[s_gi] = static_cast<double>(sb50) / 1000.0;
                    s_gw[s_gi] = static_cast<double>(sw50) / 1000.0;
                    s_gi = (s_gi + 1) % 8; if (s_gn < 8) { ++s_gn; }
                }
                if (s_gn > 0) {
                    double tb[8], tw[8];
                    for (int i = 0; i < s_gn; ++i) { tb[i] = s_gb[i]; tw[i] = s_gw[i]; }
                    for (int i = 1; i < s_gn; ++i) { double v = tb[i]; int j = i - 1; while (j >= 0 && tb[j] > v) { tb[j + 1] = tb[j]; --j; } tb[j + 1] = v; }
                    for (int i = 1; i < s_gn; ++i) { double v = tw[i]; int j = i - 1; while (j >= 0 && tw[j] > v) { tw[j + 1] = tw[j]; --j; } tw[j + 1] = v; }
                    double med = tb[s_gn / 2];
                    // ★ V22b（2077 数据）：负载变轻方向做快速跟随（最新样本 < 0.75×中位 → 最近 2 样本均值）。
                    if (s_gn >= 2) {
                        const double newest = s_gb[(s_gi + 7) % 8];
                        const double prev = s_gb[(s_gi + 6) % 8];
                        if (newest > 0.0 && newest < 0.75 * med) {
                            med = 0.5 * (newest + prev);
                        }
                    }
                    // ★ 2026-12-24：有 producer 成本时用加性模型（game_busy + cpu + encode）；
                    //   ★ V25：prod_ok 时也保留小安全系数 s_prodSafety（默认 1.10）。
                    gpu_game90 = med * (prod_ok ? s_prodSafety : s_gpuSafety);
                    gpu_busy90 = gpu_game90 + (prod_ok ? prod_cost_ms : 0.0);
                    gpu_wall = tw[s_gn / 2];
                }
            }

            mgpu::fg::CeilingSelector::Input in{};
            in.nowMs = static_cast<double>(now_us) * 0.001;
            in.kApplied = (own3 != nullptr) ? static_cast<int>(mgpu::host::own_presenter_k(own3))
                                            : (h.fg_k > 0 ? h.fg_k : 0);
            // ★ 2026-12-28（MGPU_K_CEIL_VERIFY=exec）：选择器不再吃 flip 计数（FrameStatistics 在无硬件
            //   flip meter 的消费卡上不可靠：2077/Wuchang 正常轮也只得 114.6~115.3 “flips/s” 而 out_meas
            //   116~120）。改成「名义输出 = 输入率 × k」（来自每批 in_dt_ms，我们自己测的交付节拍），
            //   且 slip=0 —— 即 k 只验证“消费卡能不能按节拍吐出 k 帧”，不问这些帧怎么上屏。
            static const bool s_verify_exec = [] {
                const char* e = std::getenv("MGPU_K_CEIL_VERIFY");
                // "exec" = exec verify + 名义输出；"off" = 跳过 verify 但仍用名义输出（不吃 flip 计数）
                return e != nullptr && (std::strcmp(e, "exec") == 0 || std::strcmp(e, "off") == 0);
            }();
            double out_sel = out_fps, out_sel_short = out_fps_short;
            bool out_sel_ready = true;   // verify_by_exec：名义输出窗口是否已攒够样本
            int slip_sel = slip_vbl;
            if (s_verify_exec) {
                // ★ 2026-12-28：名义输出 = **我们自己交付的批率（0.6s 滑窗）× kApplied**。
                //   原来用「每批 in_dt_ms」在换档瞬间会错：producer 的 tick 已是新 k（33.3/47.4…），
                //   而 presenter 的 kApplied 还是旧 k → in_hz×k 掉到 84~90 → under 触发 → 连锁升到 6
                //   （实测 outSel=90.4 inDt=33.20 / outSel=84.4 inDt=47.42）。窗口口径把这类瞬态平均掉。
                static double s_bt[64]{}; static int s_bn = 0, s_bi = 0, s_last_k = -1;
                const int kk_s = (in.kApplied > 0) ? in.kApplied : (h.fg_k > 0 ? h.fg_k : 0);
                // ★ 换档必须清窗：否则窗口里混着旧 k 的批（41.7ms）与新 k 的批（33.3ms）
                //   → rate×k 掉到 96~110 → verify 在 k=4 时判 fail → UNDO（反复 undo 就是这么来的）。
                if (kk_s != s_last_k) { s_last_k = kk_s; s_bn = 0; s_bi = 0; }
                const double tnow = static_cast<double>(now_us) / 1e6;
                s_bt[s_bi] = tnow; s_bi = (s_bi + 1) & 63; if (s_bn < 64) { ++s_bn; }
                int n_in = 0; double oldest = tnow;
                for (int i = 1; i <= s_bn; ++i) {
                    const int idx = (s_bi - 1 - i + 128) & 63;
                    const double t = s_bt[idx];
                    if (tnow - t > 0.6) { break; }
                    ++n_in; oldest = t;
                }
                const double span = tnow - oldest;
                out_sel = 0.0; out_sel_short = 0.0;
                out_sel_ready = false;
                // ★ 0.25s/4 批太短：换档后头几批偏慢会把 rate 拉到 28/s（×4=112）→ under 误触发。
                //   改成 ≥8 批且跨度 ≥0.45s 才算就绪（≈13 批@k4 / 11 批@k5）。
                if (n_in >= 8 && span >= 0.45 && kk_s > 0) {
                    const double rate = static_cast<double>(n_in) / span;
                    out_sel = rate * static_cast<double>(kk_s);
                    out_sel_short = out_sel;
                    out_sel_ready = true;
                }
                slip_sel = 0;
            }
            in.slipVblanks = slip_sel;
            in.capFrameMs = cap_ms;
            in.outFps = out_sel;
            in.outFpsShort = out_sel_short;
            in.outSettled = out_settled && out_sel_ready;   // verify_by_exec：名义输出窗口未就绪时同样视为“未 settle”
            // ★ 2026-12-27（PBZ k 偏高一档）：gqe 执行采样有 1 批滞后，跨档瞬间 exec 可能仍属于
            //   上一档（如 k=4→3 后第一批还是 k=4 的 27ms）→ 与当前档不匹配就不写入容量表，
            //   避免把 k=4 的 exec 记进 k=3（导致 ConsProven(3)=false / margin 误升档）。
            const bool exec_k_ok = (exec_k == 0u) || (in.kApplied <= 0) ||
                                   (exec_k == static_cast<unsigned>(in.kApplied));
            in.execMs = (exec_ms > 0.0 && exec_k_ok) ? exec_ms : 0.0;
            in.ovhMs = ovh_ms;
            // ★★ 2026-12-27（PRAGMATA/RE）：读 fakerFG 发布的**每进程真实 GPU 忙时**（DXGK，引擎无关）
            //   旧的 gpu-busy 探针依赖每帧提交条数/未被限帧压住，RE 上拿不到样本 → 自动 k 只升不降。
            double own_game_gpu_p50 = 0.0, own_game_gpu_p90 = 0.0;
            if (h.sync != nullptr) {
                for (int tr = 0; tr < 2; ++tr) {
                    const uint32_t o1 = *static_cast<volatile uint32_t*>(&h.sync->gpu_own.gen);
                    if (h.sync->gpu_own.valid != mgpu::kDfGpuOwnValid) { break; }
                    const uint32_t q = h.sync->gpu_own.qpc_ms;
                    const uint32_t p50 = h.sync->gpu_own.p50_us;
                    const uint32_t p90 = h.sync->gpu_own.p90_us;
                    MemoryBarrier();
                    const uint32_t o2 = *static_cast<volatile uint32_t*>(&h.sync->gpu_own.gen);
                    if (o1 == o2) {
                        const uint32_t now32 = static_cast<uint32_t>(GetTickCount64() & 0xFFFFFFFFull);
                        if (o1 != 0u && p50 > 50u && (now32 - q) < 5000u) {
                            own_game_gpu_p50 = static_cast<double>(p50) / 1000.0;
                            own_game_gpu_p90 = static_cast<double>(p90) / 1000.0;
                        }
                        break;
                    }
                }
            }
            // ★ 2026-12-28：不再单独喂 gameGpuMs（那是上一版"DXGK p50 直接当预算"的做法）；
            //   现在 DXGK 的 p50 与旧探针一样进入 2077 那套「8×1Hz 中位 + 快速跟随 + safety + prodCost」
            //   口径 → 经 in.gpuBusyP90Ms / gpuWallMs 进 Feed()（gpu_src_dxgk 时 gpuBusyAuthoritative
            //   让 Feed 跳过 busy/wall 门，因为内核统计不需要"必须 GPU-bound"这个前提）。
            in.gameGpuMs = 0.0;
            in.ownGpuMs  = (mgpu::gpu_busy::ready() ? s_own_gpu_ms : 0.0);
            in.gpuBusyP90Ms = gpu_game90;
            in.gpuWallMs = gpu_wall;
            in.gpuBusyAuthoritative = gpu_src_dxgk;
            in.prodCostMs = prod_cost_ms;
            in.prodCostValid = prod_ok;
            in.supplyFresh = probe_new;
            in.starved = starved;
            in.layoutReset = layout_reset;
            in.frozen = frozen;
            const int nk = s_csel.Update(in);
            if (nk != h.fg_k) {
                g_kcm.wn = 0;   // k 变更：out 滑窗清零（新 k 生效后重新累积）
                mgpu::trace::host_event(now_us, "k_ceil_request",
                    "from=%d to=%d state=%s reason=%s trigger=%s Ftail=%.1f out=%.1f cap_ms=%.2f exec=%.2f "
                    "slip=%d winN=%d mode=%d gamma=%.2f gpu90=%.1f/%.1f prod=%.2f probe=%.1f gpuOwnG=%.2f gpuOwnC=%.2f"
                    " outSel=%.1f outSelS=%.1f inDt=%.2f",
                    h.fg_k, nk, s_csel.StateName(), s_csel.ReasonName(), s_csel.TriggerName(),
                    s_csel.Ftail(), out_fps, cap_ms, exec_ms,
                    s_csel.SlipAccum(), s_csel.SlipWinN(), s_csel.ProactiveMode(),
                    s_csel.GammaCons(), gpu_busy90, gpu_wall, prod_cost_ms, s_probeNativeMs,
                    own_game_gpu_p90, s_own_gpu_ms, in.outFps, in.outFpsShort, sl.in_dt_ms);
                h.fg_k = nk;
                (void)h.fg.set_interp(nk > 1 ? static_cast<uint32_t>(nk - 1) : 0u);
                (void)h.fg.set_enabled(nk > 1);
                if (h.ctl.k_target() != static_cast<uint32_t>(nk)) {
                    h.ctl.set_fixed(static_cast<uint32_t>(nk));
                }
            }
            if (!frozen && h.sync != nullptr) {
                h.sync->df_lim_k = static_cast<uint32_t>(h.fg_k);
            }
            if (s_csel.LastReason() != mgpu::fg::CeilingSelector::Reason::None) {
                mgpu::trace::host_event(now_us, "k_ceil_state",
                    "k=%d state=%s reason=%s Ftail=%.1f out=%.1f cap_ms=%.2f exec=%.2f blocked=%d "
                    "slip=%d winN=%d mode=%d gamma=%.2f gpu90=%.1f/%.1f prod=%.2f probe=%.1f gpuOwnG=%.2f gpuOwnC=%.2f "
                    "band=%.1f-%.1f",
                    h.fg_k, s_csel.StateName(), s_csel.ReasonName(), s_csel.Ftail(),
                    out_fps, cap_ms, exec_ms, s_csel.BlockedK(),
                    s_csel.SlipAccum(), s_csel.SlipWinN(), s_csel.ProactiveMode(),
                    s_csel.GammaCons(), gpu_busy90, gpu_wall, prod_cost_ms, s_probeNativeMs,
                    own_game_gpu_p90, s_own_gpu_ms,
                    s_csel.BandLoHz(), s_csel.BandHiHz());
            }
            mgpu::trace::host_event_trace().Tick();   // 低频事件也按 1s 落盘（防尾行丢失）
        }
    }
    ++h.frame;
    return StageResult::Ok;
}

}  // namespace mgpu::host
