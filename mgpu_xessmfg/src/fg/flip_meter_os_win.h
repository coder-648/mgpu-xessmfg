// ============================================================================
//  mgpu_xessmfg / src / fg / flip_meter_os_win.h   （私有头，仅 selector 使用）
//
//  **第三条 lane：OptiScaler 的 flip meter**（与 `flip_meter_sw_win`（FSR3）、
//  `flip_queue_win`（驱动级 unlocker 前端）**同级、互不耦合**）。
//
//  算法层（`mgpu/runtime/flip_os_plan.h`，原样搬自 OptiScaler）：
//    · `PlanConstantRate`  相位累加的**绝对网格**（T 恒定，抖动只改变"这批出几张"）
//    · `FlipOsFollow`      **闭环**：用 `GetFrameStatistics().SyncQPCTime` 对 target 取中位，
//                          每组的 offset 偏出 usual 多少，下一组整体平移多少（限 ±MaxShift）
//  执行层：与软件级同样的 **GPU fence gate**（等待在 meter 线程，presenting 线程不阻塞）。
//
//  与 OptiScaler 原实现的差别（我们拿不到交换链所有权）：
//    原版把生成帧/真帧拷进**自己拥有的** real swapchain 再 Present；我们只能"在别人 Present 之前"
//    排 gate。因此：
//      · 组（group）= 一个输入批的 k 张输出，`groupId` 每批 +1；
//      · `target = planTick + 一批的流水延迟`（planTick 是**内容时刻**，落在刚过去的那个区间）；
//      · 迟到不能回头 ⇒ 记 `lateDebt`，从后续 target 里按有界步长扣回来（等价原版的 latency drain）。
// ============================================================================
#pragma once
#ifdef _WIN32
#include <cstdint>

#include "mgpu/fg/flip_meter.h"

namespace mgpu::fg::flip_meter_os {

using Stats = mgpu::fg::flip_meter::Stats;

bool install(const mgpu::fg::flip_meter::InstallDesc& desc, const char** err) noexcept;
void uninstall() noexcept;
bool live() noexcept;

// 每张输出帧：排队 + GPU 侧 Wait（返回 true = 已接管）。
bool before_present(uint32_t generated, uint32_t index, bool real, uint32_t sync,
                    uint32_t flags) noexcept;
// Present 返回后：给 `FlipOsFollow` 喂真实显示时刻（GetFrameStatistics / GetLastPresentCount）。
void present_end(bool gated, int64_t entered_ns, int64_t returned_ns) noexcept;
void note_present() noexcept;

void set_batch_submit(int64_t submit_ns, uint32_t outputs) noexcept;
void set_source_period_ns(int64_t ns) noexcept;
void set_capacity(uint32_t buffers) noexcept;
void reset() noexcept;
void reanchor() noexcept;   // k 变更后重锚网格（由 meter 线程消费）
Stats stats() noexcept;

}  // namespace mgpu::fg::flip_meter_os
#endif  // _WIN32
