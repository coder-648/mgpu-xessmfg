// ============================================================================
//  mgpu_xessmfg / fg / xefg_pacing.h   （Windows 专用）
//
//  **XeFG 批内节奏接管**（docs/rewrite/29_XEFG_PACING_TAKEOVER.md）：
//   hook libxess_fg 内部 present / scheduler / timestamp 三个 thunk，
//   把一个真实帧对应的多个**中间生成帧**重新交给 provider 自己的调度器安排时序，
//   并用 sourcePeriodNs 修正 SDK deadline（掐"迟到即追加"的正反馈慢启动）。
//
//  ⚠ 这是**已加载 DLL 进程内存**的字节补丁（磁盘 DLL 不动），与本仓 xefg_unlock 同类；
//    补丁表与 DLL 版本强相关（= ec5e0c65… / 22,957,432 字节，逐字节已核验）。
//    每个 thunk 先做"模块身份+页属性+原始字节"三重校验，失败整体回滚、拒绝启用。
//    逻辑参考 Coldwood1026/OptiScaler 的 XeFGPacing.h（GPL-3.0）与 Magpie 的加固移植版，
//    见 docs/rewrite/29 与 XESSFG-COMPATIBILITY 声明。
// ============================================================================
#pragma once
#ifdef _WIN32
#include <windows.h>
#include <cstdint>

namespace mgpu::fg::xefg_pacing {

enum class Mode : uint32_t { Off = 0u, Observe = 1u, Takeover = 2u };

// 一个统计窗口（消费端每秒取一次）内的观测。
struct BatchStats {
    uint64_t outputs         = 0ull;   // present thunk 调用次数（= 输出提交次数）
    uint64_t scheduler_calls = 0ull;   // SchedFn 调用次数（takeover 真的在跑的硬证据）
    uint64_t extra_wait_ns   = 0ull;   // provider pacing 自身额外等待（诊断）
    uint32_t interval_samples = 0u;    // 批内输出提交间隔样本数（有界）
    double   interval_p50_ms = 0.0;
    double   interval_p95_ms = 0.0;
    double   interval_p99_ms = 0.0;
    double   interval_min_ms = 0.0;    // 最小提交间隔（判"并帧"）
    double   interval_max_ms = 0.0;    // 最大提交间隔（判"跳格"）
    // 以 1 vblank 为基准的形状计数（vblank_ms<=0 时不填）：
    uint32_t dup_lt_half_vb  = 0u;     // 间隔 < 0.5*vblank：两帧挤进同一 vblank（"并帧"）
    uint32_t gap_ge_1p5_vb   = 0u;     // 间隔 >= 1.5*vblank：漏掉一格（"跳格"/强卡顿）
};

// 在 XefgSwapChainD3D12CreateContext **之后**、首次 Present **之前** 调用。
//   module       : GetModuleHandleW(L"libxess_fg.dll")（必须已加载）
//   create_entry : GetProcAddress(module, "xefgSwapChainD3D12CreateContext")（身份校验）
//   interpolated : count = multiplier-1（2/3 = 3x/4x）；仅 2..3 走 takeover，其它只 observe
//   observe_only : true = 只装 Present 被动观测（不改 native 行为）
// 成功 true；*mode 输出实际生效模式；err 输出失败原因（可空）。
bool acquire(HMODULE module, void* create_entry, uint32_t interpolated, bool observe_only,
             Mode* mode, const char** err);

// 销毁上下文**之前**调用；workers_stopped 必须为"present 线程已退出 + 无在途回调"。
void release(bool workers_stopped);

void      set_source_period_ns(int64_t ns);   // 每 burst 前喂（tick=k/refresh，见 §11.3/§B1）
void      set_enabled(bool on);               // governor 暂停/恢复（不卸载 hook）
// P29：是否同时 hook timestamp thunk 改写 SDK deadline（默认 false = 只做 schedule-only，
//   把批内时序交回 provider 自己的调度器；deadline 让设计的 frame_render_ms 拥有，避免双控）。
void      set_deadline_fix(bool on);
// P29：是否把中间帧交给 provider 自己的调度器（SchedFn）。默认 true。与 set_deadline_fix 可独立组合：
//   - sched=1 ts=0: schedule-only
//   - sched=0 ts=1: 只改 deadline（PaceFrame/TsDetour）
//   - sched=1 ts=1: 完整接管
void      set_sched(bool on);
// DPL-Pacer（双卡 flip metering，见 docs/rewrite/30）：在 present thunk 里把每张输出钉到显示卡的
//   真实 vblank 槽位。flip anchor 每批由上层喂（GetFrameStatistics）。
void      set_meter(bool on);
void      set_flip_anchor(uint64_t sync_count, int64_t qpc_ns, int64_t period_ns);
// ★ 帧级 meter（正确做法，见 docs/rewrite/30 §30.10）：在 present thunk 里对**每张输出帧**
//   用**时间基准**(QPC + flip 锚定的 vblank 网格，MeterPace)把它延到下一个 vblank 槽再提交。
//   把批内 k 帧摊到真实显示周期（VRR 跟随），且输出率被网格钳到显示率 => over-supply 自消。
//   （注意：不能用 waitable 做逐帧——那是“可渲染缓冲数”计数信号，批内连等 k 次会超时；
//    waitable 只适合批级流控。handle 仅为后端据此跳过批级 wait 用。）
void      set_frame_meter(bool on);
void      set_frame_waitable(void* handle);
// trend 模式：MeterPace 改为**相位累加**(不再每次按真实 flip 重锚)，配合低频趋势周期，消除变量场景拍频。
void      set_meter_accumulate(bool on);
bool      frame_meter_live();                  // 是否在帧级 meter 模式（后端 present 据此跳过批级 wait）
bool      installed();                        // hook 是否已装（observe 或 takeover 都算）
Mode      mode();
BatchStats stats(double vblank_ms = 0.0);      // 取并清零本窗口统计（vblank_ms>0 时算并帧/跳格）
void      reset_stats();
// 诊断：帧级 meter（MeterPace）累计调用/真正阻塞等待次数 + 当前 vblank 网格周期（ns）。
//   host 每窗取差分即可判断"稳态 flip 抖动"是否由 meter 铺帧造成、以及网格周期是否偏离真实 vblank。
uint64_t  meter_calls();
uint64_t  meter_waits();
int64_t   meter_period_ns();

}  // namespace mgpu::fg::xefg_pacing

#endif  // _WIN32
