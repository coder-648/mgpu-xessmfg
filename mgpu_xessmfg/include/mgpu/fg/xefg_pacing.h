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
// ★ 抖动缓冲时钟（`mgpu/runtime/flip_buffer_clock.h`，2026-12-08；见
//   docs/findings/FLIP_QUEUE_MFG_UNLOCKER.md §4/§6A）：MeterPace 不再把每张输出"钉到网格槽"，
//   而是用 **率(批间隔/k) + 相位(±4%) + 目标缓冲** 三件套算出该帧的 release 时刻 ——
//   游戏/生产的抖动被存进缓冲深度，而不是原样传到屏上。host 每批喂一次 set_buffer_batch()。
//   - buffered=true  : 允许缓冲（SetFirstAtReadiness(false)），批首也按槽位放；
//   - buffered=false : 批首就绪即放、只保证 0.9×interval 间隔（flip queue 默认形态）。
//   开关：`MGPU_METER_GRID=buf`（host 侧解析），默认关闭 ⇒ 行为与 96 完全一致。
void      set_buffer_clock(bool on, uint32_t buffers, bool buffered);
void      set_buffer_batch(int64_t submit_ns, uint32_t outputs);
bool      buffer_clock_live();
void      buffer_clock_reset();
// 诊断（buf 模式）：每输出间隔/目标缓冲/相位修正(ppm)/批首迟到/深缓冲衰减（host 每窗取差分）。
int64_t   buffer_clock_interval_ns();
int64_t   buffer_clock_target_ns();
int32_t   buffer_clock_correction_ppm();
uint64_t  buffer_clock_late_firsts();
uint64_t  buffer_clock_deep();
int64_t   buffer_clock_last_wait_ns();
int64_t   buffer_clock_wait_margin_ns();

// ★ flip queue（MFG-Unlocker V1.7.1 的呈现方案，见 include/mgpu/fg/flip_queue.h）：
//   每张输出在 native Present **之前**往 XeFG 的 presentation queue 上排
//   `Signal(ready)+Wait(gate)`，由独立 TIME_CRITICAL meter 线程按抖动缓冲时钟开闸。
//   present 线程不再为显示时序睡；flip 时刻 = later(拷贝就绪, 槽位)，由 GPU 队列顺序保证。
//   buffers = native 链 back buffers（容量上限；8 才装得下 5X/6X 整批）。
void      set_flip_queue(bool on, uint32_t buffers);
// device/queue: 建 fence 用；swapchain: XeFG 的 proxy 链（idlelatency.1 按批次抬/降 frame latency）。
void      set_flip_queue_owner(void* device, void* queue, void* swapchain);
bool      flip_queue_live();
void      flip_queue_reset();
// ★ flip meter 分模块（2026-12-08）：当前生效的实现线，供 host 做 lane 感知决策。
//   0 = off，1 = software(fsr3)，2 = optiscaler，3 = driver(unlocker)，4 = legacy-flip-queue
int       flip_meter_lane();
// ★ k 变更后重锚计划网格（sw/os lane 生效）。
void      flip_meter_reanchor();
// ★ 固定呈现节拍 T（ns，0=自适应）；目前只有 software(fsr3) lane 有实际动作。
void      flip_meter_set_fixed_interval(int64_t ns);
struct FlipQueueStats {
    bool     live = false;
    uint64_t outputs = 0, batches = 0, refused = 0, ready_timeouts = 0;
    uint64_t late_firsts = 0, deep = 0, late_outputs = 0, watchdog = 0, pass_samples = 0;
    int64_t  interval_ns = 0, target_ns = 0, latency_ns = 0;
    int64_t  lead_ns = 0, pass_p50_ns = 0, margin_ns = 0, last_wait_ns = 0;
};
FlipQueueStats flip_queue_stats();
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
