// ============================================================================
//  mgpu_xessmfg / src / fg / flip_meter_sw_win.h   （私有头，仅 selector 使用）
//
//  **软件级 flip meter（AMD FSR3 方案）**的模块边界。
//  与驱动级（unlocker / flip_queue）**零耦合**：不共享状态、不互相调用，
//  只通过 `flip_meter` 这个中立接口被选择与转发。
//
//  实施方案（逐条对应 FSR3 `FrameInterpolationSwapchainDX12.cpp`）：
//    · `presenterThread` 的绝对时刻表 → `before_present` 在同一线程内**等到目标时刻**再放行
//      （`target = anchor + T`；`anchor` = 上一张**实际**放行时刻 ⇒ 迟到不传染）；
//    · `interpolationThread` 的率估计 → `mgpu::runtime::FlipMeterCadence`
//      （`T = mean₁₀(批间隔)/k − varianceFactor·stddev − safetyMargin`）；
//    · `waitForPerformanceCount` 的精度纪律 → 高精度 waitable timer 睡到 `target − spin`，
//      最后 `spin` 段纯自旋。
//  返回 false（不挂 GPU 闸门）：纯软件线**不改变 GPU 队列**，只在 CPU 侧决定 present 时刻。
// ============================================================================
#pragma once
#ifdef _WIN32
#include <cstdint>

#include "mgpu/fg/flip_meter.h"

namespace mgpu::fg::flip_meter_sw {

using Stats = mgpu::fg::flip_meter::Stats;

bool install(const mgpu::fg::flip_meter::InstallDesc& desc, const char** err) noexcept;
void uninstall() noexcept;
bool live() noexcept;

// 每张输出帧：内部按绝对时刻等待后返回 false（= 不接管 GPU 闸门）。
bool before_present(uint32_t generated, uint32_t index, bool real, uint32_t sync,
                    uint32_t flags) noexcept;
void present_end(bool gated, int64_t entered_ns, int64_t returned_ns) noexcept;
void note_present() noexcept;

void set_batch_submit(int64_t submit_ns, uint32_t outputs) noexcept;
void set_source_period_ns(int64_t ns) noexcept;
void set_capacity(uint32_t buffers) noexcept;
void reset() noexcept;
// ★ k 变更后重锚（见 docs/rewrite/34_FSR_LANE_REGULATOR.md §6）：
//   清掉 10 样本率窗口 + 锚点，避免"旧 k 的 cap 速率 + 新 k 的 cap 速率"混在 mean 里
//   （混合 mean 会让 T 错 ~10 批）。保留 fallbackPeriodNs 与固定 T，reset 期仍有 pacing。
void reanchor() noexcept;
// ★ 固定呈现节拍 T（ns）；0 = 回到自适应（T = mean/k）。
//   cap 绑定时由 host 钉成 1e9/H —— 这是断掉"输出速率 ↔ 输入速率"credit 环的关键。
void set_fixed_interval_ns(int64_t ns) noexcept;
Stats stats() noexcept;

}  // namespace mgpu::fg::flip_meter_sw
#endif  // _WIN32
