// ============================================================================
//  mgpu_xessmfg / runtime / gpu_busy_dxgk.h
//
//  ★★ 2026-12-27：**每进程真实 GPU 忙时**（引擎无关的权威来源）
//
//  背景（PRAGMATA / RE Engine 暴露的问题）：
//    · 旧的“GPU 帧忙时探针”（gpu_frame_probe_win.cpp）靠 hook 游戏的
//      ID3D12CommandQueue::ExecuteCommandLists，按帧把逐提交 timestamp 求和。
//      它有两个**引擎形态依赖**：
//        1) 每帧提交条数（UE 15~30 条；RE 只有 6~7 条 → 旧的 intercepts≥8 过滤把它们全丢）；
//        2) 帧边界 = 我们的 Present 钩子，而启用 Reflex 相位限帧后，轮询的 wall 就是 k 的 tick
//           （busy/wall≈0.35 → 旧的 gpu_bound_frac=0.5 判定也把它丢掉）。
//    · 而 GPU busy 正是自动 k（供给 F_tail / 容量余量）最核心的输入 ⇒ 自动 k 退化为“只升不降”。
//
//  本模块改用 **DXGK 内核自带统计**（gdi32!D3DKMTQueryStatistics，PROCESS_NODE.RunningTime，µs）：
//    · 内核按「进程 × 引擎(node)」累计**真实 GPU 执行时间**（与提交方式、条数、队列数无关）；
//    · 不受我们自己的限帧等待影响（wall 被拉长时它不变）；
//    · 本进程（shim 在游戏进程内）测得 = 游戏自身 GPU 成本；消费者进程测得 = 我们（XeFG/copy/flip）的成本；
//    · 两者相加就是「渲染卡每批真实成本」，可做 abs 预算判据（以前只能分开猜）。
//  实测成本（RX 6750 GRE / 15 nodes）：0.52 µs/节点，15 节点 8.6 µs/次 → 每帧调用可忽略。
//  ★ 单位：内核字段是 **100 ns**（实测校准：10×1GiB 拷贝 wall 74.7ms ↔ 增量 741424 → 74.1ms）；
//   本模块对外统一换算成 µs。
//
//  用法：init(luid) 一次（luid 来自 ID3D12Device::GetAdapterLuid 或 DXGI adapter）；
//        每帧/每批调一次 take_us() → 返回自上次调用以来本进程用掉的 GPU µs（0=不可用）。
// ============================================================================
#pragma once
#ifdef _WIN32
#ifndef NOMINMAX
#define NOMINMAX
#endif
#include <windows.h>
#include <cstdint>

namespace mgpu::gpu_busy {

// 打开适配器统计（幂等）。失败返回 false（之后 take_us() 恒 0）。
bool init(const LUID& luid);

// 是否可用
bool ready();

// 自上次调用以来本进程在 **node0（3D/graphics 引擎）** 上的 GPU 运行时间（µs）。
//   ★ 不要所有 node 相加：compute/SDMA/视频等是并行引擎，会重复计时（见 .cpp 注释）。
uint64_t take_us();

// 诊断：所有 node 之和（并行引擎会重复计时，别用于预算）。
uint64_t take_sum_us();

// 自上次调用以来 **整卡 node0（全部进程）** 的 GPU 忙时（µs）——诊断用（核对进程之和≈整卡）。
uint64_t take_total_us();

// 最近一次 take_us() 的数值（不推进）
uint64_t last_us();

// 调试：'ok' / 'unavailable(...)' / 'nodes=N'
const char* status();

void shutdown();

}  // namespace mgpu::gpu_busy
#endif
