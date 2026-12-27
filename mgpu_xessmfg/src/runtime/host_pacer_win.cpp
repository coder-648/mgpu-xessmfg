// ============================================================================
//  mgpu_xessmfg / runtime / host_pacer_win.cpp
//
//  V1：名义 vblank 锁相 pacer（纯核见 mgpu/runtime/vblank_pll.h）。
//  只做三件事：把这一格等到、present 之后推进一格、用真实翻转做慢速矫正。
//  ★ 网格周期 = k/C（一次 Present = 一个 k 帧的批）；k 由控制面（host_pacing）决定。
// ============================================================================
#include "mgpu/runtime/host_ctx.h"

namespace mgpu::host {

// ============================================================================
//  v4 V1：名义 vblank 锁相 pacer（docs/rewrite/37 §3 V1 / 39 §2）
//
//  与 96e 的区别只有一句：**节拍源从"面板实际翻转"换成"名义 vblank 网格"**。
//    · 相位只来自 `GetFrameStatistics().SyncQPCTime`（真实边沿），且只取低频分量；
//    · 每格一个 present；**迟到 = 滑一格，绝不补帧**（补帧 = 两个 present 挤同一
//      vblank = 丢一帧，比迟到更糟 —— 见 vblank_pll.h 的注释）；
//    · waitable（`IDXGISwapChain2::GetFrameLatencyWaitableObject`）只当"有可渲染
//      后缓冲"的门，逐帧连等会超时（xefg_pacing 的教训），所以它只做**批级**流控。
//
//  env 回退：`MGPU_PACER=0`（完全不锁相，回到 96e 的"提交完立刻下一轮"）、
//            `MGPU_PACER_WAITABLE=0`（不用 waitable，只按 QPC 网格睡）。
// ============================================================================
// 网格周期 = k × (1/C)：**一次 host Present = 一个 k 帧的批**（XeFG 的 present thunk
//   会把批里的 k 帧一起交出，屏幕按连续 k 个 vblank 显示）。所以"每格"= k 个 vblank。
//   k 一变（band/gear/1X 切换）就重设周期，相位由下一次观测重新锁定。
void pacer_set_k(HostCtx& h, uint32_t k) {
    if (k < 1u) { k = 1u; }
    if (k == h.pacer_k) { return; }
    h.pacer_k = k;
    const double c = (h.panel_hz > 1.0) ? h.panel_hz : 120.0;
    // ★ 2026-12-21（66 §5.2）：vblank 格 + 步长（k）——换 k 只改 stride，保持相位不重锁。
    const int64_t grid_ns = static_cast<int64_t>(std::llround(1e9 / c));
    h.vpll.set_grid_stride(grid_ns, static_cast<int>(k));
    // ★ 2026-12-12 棘轮核对：一次 host Present = k 帧 ⇒ 网格必须是 k×(1/C)。
    std::printf("[host] pacer: k=%u -> period=%.3fms (C=%.1fHz)\n", k,
                static_cast<double>(k) * 1000.0 / c, c);
    std::fflush(stdout);
}

void pacer_observe(HostCtx& h) {
    bool ok = false;
    if (h.swap != nullptr && h.panel_hz > 1.0) {
        DXGI_FRAME_STATISTICS fs{};
        if (SUCCEEDED(h.swap->GetFrameStatistics(&fs)) && fs.SyncQPCTime.QuadPart != 0) {
            LARGE_INTEGER fq{};
            if (QueryPerformanceFrequency(&fq) && fq.QuadPart > 0) {
                const int64_t ns = static_cast<int64_t>(
                    static_cast<double>(fs.SyncQPCTime.QuadPart) * 1e9 /
                    static_cast<double>(fq.QuadPart));
                h.vpll.observe(ns);      // 重复/倒退/半格内的样本由纯核丢弃
                ok = true;
            }
        }
    }
    if (!ok && h.pacer_miss < 1000u) { ++h.pacer_miss; }
}

void pacer_wait(HostCtx& h) {
    if (!h.pacer_on) { return; }
    if (!h.vpll.locked()) {
        pacer_observe(h);                                  // 首帧：拿一次相位完成锁相
        if (!h.vpll.locked() && h.pacer_miss >= 10u) {
            // 拿不到真实翻转（例如 proxy 链不支持 GetFrameStatistics）⇒ 自由跑网格：
            //   把"现在"锚成刚过去的一格，于是**这一帧立刻提交**，之后按名义周期推进。
            //   （相位不再矫正；遥测里 pll 仍显示 1，corr 恒 0。）
            std::printf("[host] pacer: no frame statistics -> free-running grid "
                        "(%.2fms/batch, k=%u)\n",
                        1e-6 * static_cast<double>(h.vpll.config().period_ns), h.pacer_k);
            std::fflush(stdout);
            h.vpll.observe(qpc_ns_now() - h.vpll.config().period_ns);
        }
    }
    if (!h.vpll.locked()) { return; }                      // 仍拿不到：不锁相，照常 present
    const int64_t wait_ns = h.vpll.wait_ns(qpc_ns_now());
    if (wait_ns <= 0) { return; }                          // 已经晚了：直接提交，advance 会记成滑格
    // ★ 只等"不到一格"的量（S1b 真机抓到的坑）：
    //   如果要等一整格以上，说明我们已经错过 >=1 个槽（典型：批周期 > 网格周期，
    //   输入/采集欠供）。这时继续等只会把节奏拖成 2P（实测 rpp 1.51~1.64），
    //   而不会让画面更准 —— 应当**立刻提交**，让 advance() 去跳格、重新找回相位。
    if (wait_ns >= h.vpll.config().period_ns) { return; }
    // waitable 只做"有可渲染后缓冲"的门（超时 1ms 或剩余等待，二者取小）
    if (h.pacer_waitable && h.vblank_waitable != nullptr) {
        const int64_t want_ms = wait_ns / 1000000;
        const DWORD ms = static_cast<DWORD>((want_ms >= 1) ? want_ms : 1);
        (void)WaitForSingleObject(h.vblank_waitable, ms);
    }
    pace_until_ns(h.vpll.next_ns());
    ++h.pacer_waits;
}

// Present 成功之后调用：推进一格（迟到则跳格），并用刚才那次翻转做慢速矫正。
void pacer_advance(HostCtx& h) {
    if (!h.pacer_on || !h.vpll.locked()) { return; }
    const auto a = h.vpll.advance(qpc_ns_now());
    if (a.late) { h.pacer_late += a.skipped; }
    pacer_observe(h);
}

}  // namespace mgpu::host
