// ============================================================================
//  mgpu_xessmfg / runtime / consumer_v4_win.cpp
//
//  **v4 消费端入口**（docs/rewrite/37 §2 的目标形态）：
//    游戏(1X, DLSSG/tag 输入) → xm 环(MV/depth/ui-patch) + WGC(颜色)
//      → stage_capture → stage_prepare → stage_present（vblank 锁相 + tag mode 4）
//      ← stage_pacing（vsync 带 k 环）/  stage_window（遥测）
//
//  与 legacy（vrr_host_win.cpp / 96e）的区别**只在 env 默认值**：
//    H = C、present sync=1、不锚面板翻转、策略不驱动模式、
//    名义 vblank 锁相 pacer、vsync 带 k 环、present/worker 拆线程。
//  这些都是"不依赖 VRR"的形态：面板开不开 FreeSync 行为一致。
//
//  实现全在同目录的 host_*.cpp（见 include/mgpu/runtime/host_ctx.h 的文件分工表）。
//
//  ---------------------------------------------------------------------------
//  v4 的开关（全部可回退；改完不用回滚二进制）—— 详表见 docs/rewrite/38 §4 / 39 §5
//  ---------------------------------------------------------------------------
//    V0  H = C（面板上限就是输出上限，不再 −3.3%）
//        MGPU_V4_H_EQ_C=0            回退 116Hz
//        MGPU_VRR_PRESENT=1|2|3|auto 1=sync=1（默认）2=tearing 3=immediate auto=策略
//        MGPU_FLIP_ANCHOR=0|1        1=恢复"每批锚到面板翻转"
//        MGPU_VRR_POLICY_DRIVE=0|1   1=恢复 VrrPolicy 驱动模式切换
//    V1  名义 vblank 锁相 pacer —— **默认关**（39 §15：网格由面板的 Present(sync=1) 提供）
//        MGPU_PACER=1                显式打开（无 credit/无面板节拍时才需要）
//        MGPU_PACER_WAITABLE=0       不用 waitable，只按 QPC 网格睡
//    V2  vsync 带 k 环（k·in ∈ [0.92C, C]，T 恒为 1/C）
//        MGPU_K_BAND_VSYNC=0         回退 k_gear_sw（34）
//        MGPU_FSR_KMIN/KMAX          带环的可动范围（也是"锁 k"的做法：KMIN=KMAX=N）
//    V3  MGPU_PF_THREAD=0            回退五段同线程（capture+prepare 放 worker 是默认）
//
//  链路 env（与 96e/96f 完全相同，不是 v4 专有）：
//    MGPU_HOST_SOURCE=game / MGPU_GAME_EXE / MGPU_HOST_FG=1 / MGPU_HOST_FG_MV=1 /
//    MGPU_HOST_CHAIN=desc / MGPU_HOST_BUFFERS / MGPU_HOST_WAITABLE /
//    MGPU_FLIP_QUEUE / MGPU_XEFG_PACING / MGPU_FLIP_METER / MGPU_FRAME_METER /
//    MGPU_HOST_CLICK_THROUGH / MGPU_HOST_INPUT_FORWARD / MGPU_HOST_JSONL …
// ============================================================================
#include "mgpu/runtime/host_ctx.h"
#include "mgpu/shim/shim_ini_win.h"

#ifdef _WIN32
int main() {
    (void)mgpu::shimini::buffer();
    mgpu::host::HostRunDesc desc;
    desc.profile = mgpu::host::HostProfile::V4;
    desc.exe     = "mgpu_consumer_v4";
    // ★ 2026-12-23：默认走 supervisor（FG 态开关 consumer；MGPU_FG_SUPERVISE=0 回退）
    return mgpu::host::host_supervise_run(desc);
}
#endif  // _WIN32
