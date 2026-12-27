// ============================================================================
//  mgpu_xessmfg / runtime / vrr_host_win.cpp
//
//  **legacy 入口**（= 96e 的 A/B 基线）：与 consumer_v4_win.cpp 共用同一套 host 模块，
//  只把 v4 的六项开关在"用户没显式设"时关掉（见 host_run_win.cpp::host_apply_profile）：
//    MGPU_V4_H_EQ_C=0 / MGPU_VRR_PRESENT=auto / MGPU_FLIP_ANCHOR=1 /
//    MGPU_VRR_POLICY_DRIVE=1 / MGPU_PACER=0 / MGPU_K_BAND_VSYNC=0 / MGPU_PF_THREAD=0
//  显式 env 永远赢，所以 harness 的 96e/96f 脚本照旧只需设 env。
//
//  实现：host_util/common/pacer/pacing/pipeline/present/window/init/run_win.cpp
// ============================================================================
#include "mgpu/runtime/host_ctx.h"
#include "mgpu/shim/shim_ini_win.h"   // ★ V22：mgpu_shim.ini（exe 同目录）→ env；env 优先

#ifdef _WIN32
int main() {
    (void)mgpu::shimini::buffer();   // ★ V22：把 bin\mgpu_shim.ini 的 MGPU_* 写入进程 env（早于任何静态 getenv）
    mgpu::host::HostRunDesc desc;
    desc.profile = mgpu::host::HostProfile::Legacy;
    desc.exe     = "mgpu_vrr_host";
    // ★ 2026-12-23：默认走 supervisor（FG 态开关 consumer；MGPU_FG_SUPERVISE=0 回退直接 host_run）
    return mgpu::host::host_supervise_run(desc);
}
#endif  // _WIN32
