#pragma once
// ============================================================================
//  mgpu/runtime/gpu_frame_probe.h — GPU 帧忙时探针（fakerFG 游戏进程内，仅观测）
//
//  V20/V21：通过 vtable 钩 ID3D12CommandQueue::ExecuteCommandLists，在游戏每次提交
//  前后插入 timestamp-only command list（同队列 FIFO），按 Present 边界聚合为“帧 GPU 忙时”。
//  仅当 env MGPU_GPU_PROBE=1 时启用；结果写 CSV（MGPU_GPU_PROBE_CSV 或 cwd\gpu_busy.csv）。
// ============================================================================
#ifdef _WIN32
namespace mgpu::gpuprobe {
// 传入 CreateSwapChain* 的 pDevice（D3D12 下即 ID3D12CommandQueue）。幂等；多次调用只挂一次。
void on_queue(void* queue_or_device);
// 在游戏 Present 钩子入口调用（帧边界 + 异步读回驱动）。
void on_present();
}  // namespace mgpu::gpuprobe
#endif
