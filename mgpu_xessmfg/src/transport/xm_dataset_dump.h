#pragma once
#include <cstdint>
struct ID3D12Device; struct ID3D12CommandQueue; struct ID3D12Resource;
namespace mgpu::fg::xm::tx {
// ★ 2026-12-19：真机数据集 dump（MGPU_DUMP_DATASET=<dir>, MGPU_DUMP_FRAMES=<n>；默认关）
//   colour = Present 的 swapchain 后缓冲（最终画面）；mv/dp = FG 输入（record/pending）同帧。
//   输出与 E:\\mgpu_dataset\\*\\seg-full 同格式：16B 头 {u32 w,u32 h,u32 fmt,u32 row_pitch} + 像素。
bool dataset_dump_enabled();
void dataset_dump_colour(ID3D12Device* dev, ID3D12CommandQueue* q, ID3D12Resource* bb,
                         uint32_t w, uint32_t h, uint32_t fmt, uint64_t seq, uint32_t flags,
                         uint32_t lane = 0u);
void dataset_dump_mvdp(ID3D12Device* dev, ID3D12CommandQueue* q,
                       ID3D12Resource* mv, uint32_t w, uint32_t h, uint32_t mv_fmt, uint32_t mv_state,
                       ID3D12Resource* dp, uint32_t dp_fmt, uint32_t dp_state, uint64_t seq,
                       uint32_t lane = 0u);
}  // namespace
