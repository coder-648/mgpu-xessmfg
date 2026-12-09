// ============================================================================
//  mgpu_xessmfg / fg / flip_queue.h   （Windows 专用）
//
//  ⚠ 路线 A / M5：**回退专用**（fallback only）。
//    自 M2 起，主线是上游 `sdk_pacing`（`mfg_pacing_host.h` + `MGPU_FLIP_QUEUE=1`）。
//    本文件只在这些情况下生效：
//      · `MGPU_XEFG_PACING=self` 显式回退；
//      · 上游 Install/Register 失败时的自动退回；
//      · 构建里没有 MFG-Unlocker 上游树（`MGPU_HAVE_MFG_PACING` 未定义）。
//    默认（96c 正常路径）**不会**走到这里。
//
//  **flip queue**：MFG-Unlocker V1.7.1 的呈现方案（`source/native/xess/sdk_pacing.cpp`
//  QueueThread/GateBeforePresent）在本仓的落地形态。
//
//  与旧的 app 侧 meter（`MeterPace` 里 CPU 睡到网格槽 / 时钟给的 release）的根本区别：
//    每张输出帧在 native Present **之前**，往 XeFG 的 presentation queue 上排
//    `Signal(ready, v)` + `Wait(gate, v)`；由独立 TIME_CRITICAL meter 线程在
//    "槽位 − lead" 时刻 `Signal(gate, v)` 放行。于是
//      · present 线程**不睡**（只被 GPU 队列顺序挡住），CPU 唤醒抖动不再进 flip；
//      · flip 时刻 = later(拷贝就绪, 槽位)，由 GPU 队列顺序保证；
//      · 节奏由 `FlipBufferClock` 给（率/相位/目标缓冲 + 反自锁）。
//  分析与取舍见 docs/findings/FLIP_QUEUE_MFG_UNLOCKER.md。
//
//  纯核部分：`mgpu/runtime/flip_batch.h`（批次身份）、`flip_buffer_clock.h`（时钟）。
// ============================================================================
#pragma once
#ifdef _WIN32
#include <cstdint>

namespace mgpu::fg::flip_queue {

struct Stats {
    bool     live = false;
    uint64_t outputs = 0;          // 成功挂过闸门的输出帧数
    uint64_t batches = 0;          // 批次开始数
    uint64_t refused = 0;          // 因链路/布局拒绝
    uint64_t ready_timeouts = 0;   // 等拷贝就绪超时（250ms）
    uint64_t late_firsts = 0;      // 批首迟到（上一 flip + interval 之后才就绪）
    uint64_t deep = 0;             // 深缓冲衰减次数
    uint64_t late_outputs = 0;     // 闸门信号晚于槽位（meter 线程被抢占）
    uint64_t watchdog = 0;         // 停滞看门狗触发次数
    uint64_t pass_samples = 0;
    int64_t  interval_ns = 0;      // 每输出间隔
    int64_t  target_ns = 0;        // 目标缓冲
    int64_t  latency_ns = 0;       // 本批 slot - submit
    int64_t  lead_ns = 0;          // 闸门提前量（学习后的中位；=500µs 表示未学到）
    int64_t  pass_p50_ns = 0;      // 闸门"signal → 真被越过"的中位延迟
    int64_t  margin_ns = 0;        // 定时器唤醒余量
    int64_t  last_wait_ns = 0;     // 上一次 meter 线程真正等的时间
};

// ctx: XeFG 上下文（Detour 的第一个参数）；device/queue: 宿主的 D3D12 设备与命令队列；
// swapchain: 宿主侧的链（XeFG 的 proxy，用于按批次抬/降 maximum frame latency，见 idlelatency.1）。
// 成功返回 true；失败填 err（不抛、不崩溃，调用方回退到旧 meter）。
bool install(void* ctx, void* device, void* queue, void* swapchain, uint32_t buffers, const char** err);
void uninstall();
bool live();
// 一个"不属于任何批次"的 Present（帧生成关着/菜单）：连续 16 次后把链的 maximum frame latency
// 降回 XeFG 自己的值（MFG-Unlocker V1.7.3 idlelatency.1：别在没出帧时也抬着延迟）。
void note_present();
// host 每输入批喂一次"本批交付时刻"（ns，QPC 时基）；批首会消费它。
void set_batch_submit(int64_t submit_ns);
// ★ F1（2026-12-08）：每输出间隔的**物理下限**（= 本批预算 / k，即一个刷新周期量级）。
//   时钟用它当 interval 的地板，避免"宿主 burst → 学出 2.7ms 假节奏 → 判跑飞 → 重置"的死环。
void set_floor_ns(int64_t ns);
void set_capacity(uint32_t buffers);
// 每张输出帧：在 native Present **之前**调用。返回 true = 已挂闸门（Present 返回后调 after）。
//   generated: 本批插帧数（burst+8）；index: 批内序号（1 起，真帧 = generated）；
//   real: 真帧；sync/flags: 本次 Present 参数。
bool before_present(void* ctx, uint32_t generated, uint32_t index, bool real,
                    uint32_t sync, uint32_t flags);
// Present 返回后：gated = before_present 的返回值（用于识别"被我们顶住"的证据）。
void after_present(bool gated, int64_t entered_ns, int64_t returned_ns);
Stats stats();
// 会话复位（FG 开关/换 k / 重连）：时钟与批次状态清零，闸门继续可用。
void reset();

}  // namespace mgpu::fg::flip_queue
#endif  // _WIN32
