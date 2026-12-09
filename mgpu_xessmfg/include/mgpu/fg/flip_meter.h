// ============================================================================
//  mgpu_xessmfg / fg / flip_meter.h   （Windows 专用）
//
//  **Flip meter 的中立接口**：只描述"要什么"，不含任何一侧的实现细节。
//
//  两条互不耦合的实现线（见 docs/design/ROUTE_A_FLIPMETER_ALGO.md §8/§9）：
//
//    驱动级 DRIVER  =  MFG-Unlocker 方案（`sdk_pacing`：NVAPI FLIP_CONFIG_V2 /
//                     AmdExtFlipMeter 由**驱动/显示硬件**把每张 flip 保持在算出的时刻；
//                     本仓另有 `flip_queue_win.cpp` 作为它的"前端 + GPU fence 兜底"）。
//                     —— 只有拿到驱动接口才成立；RX 6000 分支没有 `AmdExtFlipMeter`。
//
//    软件级 SOFTWARE =  AMD FSR3 方案（`FrameInterpolationSwapchainDX12` 的 presenter）：
//                     专用线程按**绝对 QPC 时刻** present，
//                     T = mean₁₀(批间隔)/k − varianceFactor·stddev − safetyMargin。
//                     纯 CPU 实现，**不依赖任何厂商接口**。
//
//  选择规则（`MGPU_FLIP_METER`）：
//    auto（默认）  先探测驱动级；可用 → DRIVER，否则 → SOFTWARE（自动回退）
//    sw            强制软件级（FSR3）
//    os            强制 OptiScaler 级（绝对网格 + 闭环跟随）
//    drv           强制驱动级
//    off           都不装
//    未设置        保持历史行为（`MGPU_XEFG_PACING=self` + `MGPU_FLIP_QUEUE=1` ⇒ LEGACY_QUEUE）
//
//  LEGACY_QUEUE = `flip_queue_win.cpp`（我们移植的 unlocker 前端），保留用于 A/B 与
//                 驱动级前端调试；它与 SOFTWARE 互斥，二者都通过本接口暴露同一套入口。
// ============================================================================
#pragma once
#ifdef _WIN32
#include <cstdint>

namespace mgpu::fg::flip_meter {

// 实际生效的实现线。
enum class Lane {
    Off,           // 全关（回退到 app 侧 meter / 无 pacing）
    Software,      // 纯软件：FSR3 式 presenter（本仓 flip_meter_sw_win.cpp）
    OptiScaler,    // 纯软件：OptiScaler 式（绝对网格 + 闭环跟随，本仓 flip_meter_os_win.cpp）
    Driver,        // 驱动级：由上游 sdk_pacing 实施（本接口只负责"报告"，不实施）
    LegacyQueue,   // 无开关时的历史行为：flip_queue_win.cpp（unlocker 前端）
};

struct Stats {
    bool     live = false;
    Lane     lane = Lane::Off;
    uint64_t outputs = 0;          // 曾被排程的输出帧数
    uint64_t batches = 0;          // 批次数（Software 线 = 到达样本数）
    uint64_t refused = 0;          // 拒绝/异常帧数
    uint64_t late_outputs = 0;     // 实际发生时刻晚于目标槽位
    uint64_t ready_timeouts = 0;
    uint64_t watchdog = 0;
    uint32_t samples = 0;          // 率估计窗口内的样本数
    int64_t  interval_ns = 0;      // 每输出间隔 T
    int64_t  target_ns = 0;        // 目标缓冲/深度（Software 线 = 0）
    int64_t  latency_ns = 0;       // 本批 slot − submit（Software 线 = 0）
    int64_t  lead_ns = 0;          // 闸门提前量（Software 线 = 0）
    int64_t  pass_p50_ns = 0;
    int64_t  margin_ns = 0;
    int64_t  last_wait_ns = 0;     // 上一次真正等的时间（= hold 的实测值）
};

// 安装参数：两条线共用的上下文（各自只取需要的字段）。
struct InstallDesc {
    void*    ctx = nullptr;        // XeFG 上下文（Detour 第一个参数）
    void*    device = nullptr;     // ID3D12Device*
    void*    queue = nullptr;      // host 的命令队列（Driver/Legacy 用于建 fence）
    void*    swapchain = nullptr;  // proxy 链（Legacy 用于抬/降 maximum frame latency）
    uint32_t buffers = 8;          // 链的 back buffer 数
    uint32_t outputs = 2;          // 每批输出帧数 k
};

// "MGPU_FLIP_METER" 的解析（auto/drv/sw/off；其它串按 auto）。
Lane parse(const char* value) noexcept;
const char* name(Lane lane) noexcept;

// 驱动级是否可用（NVAPI FLIP_CONFIG_V2 / AmdExtFlipMeter）。why 可为空。
// 只做**便宜且无副作用**的探测：适配器厂商 + 厂商接口 DLL/入口是否存在。
// （精确判定见 `amd_flip_meter_win.cpp`，只能建 D3D 设备后做。）
bool driver_available(const char** why) noexcept;

// 只解析 + 探测，不安装：调用方据此决定是否启用上游 pacing / 是否装软件级。
Lane select() noexcept;

bool install(Lane lane, const InstallDesc& desc, const char** err) noexcept;
void uninstall() noexcept;
bool live() noexcept;
Lane active() noexcept;

// ---- 每张输出帧的两个入口（与 flip_queue 的语义一致）----------------------
// 返回 true = 已接管（Driver/Legacy 线挂上了 GPU 闸门；Software 线在内部等完即放行，返回 false）。
bool present_begin(void* ctx, uint32_t generated, uint32_t index, bool real,
                   uint32_t sync, uint32_t flags) noexcept;
void present_end(bool gated, int64_t entered_ns, int64_t returned_ns) noexcept;
void note_present() noexcept;

// ---- 宿主喂料 ------------------------------------------------------------
// 每输入批一次：本批 handover 时刻（ns，QPC 时基）+ 本批输出帧数 k。
void set_batch_submit(int64_t submit_ns, uint32_t outputs) noexcept;
// 每输入批一次：本批预算（ns）= 本批 k 帧要摊的时长。软件级用它做 T 的兜底
// （没有到达样本时）；驱动级用它做 floor（仅在 V-Sync 语义下）。
void set_source_period_ns(int64_t ns) noexcept;
void set_capacity(uint32_t buffers) noexcept;
void reset() noexcept;
// ★ k 变更时重锚计划网格（旧 k 的 ticks/相位全部作废）。
//   Software 线：清率窗口 + 锚点；OptiScaler 线：清 ticks/相位/follow。
void reanchor() noexcept;
// ★ 固定呈现节拍 T（ns）；0 = 自适应。目前只有 Software 线有实际动作。
//   cap 绑定时由宿主钉成 1e9/H —— 断掉"输出速率 ↔ 输入速率"的 credit 反馈环。
void set_fixed_interval_ns(int64_t ns) noexcept;
Stats stats() noexcept;

}  // namespace mgpu::fg::flip_meter
#endif  // _WIN32
