#pragma once
#include <cstdint>
struct ID3D12Device; struct ID3D12CommandQueue; struct ID3D12GraphicsCommandList;
struct ID3D12Resource; struct ID3D12Fence;
namespace mgpu::host {
// ★ 2026-12-19：consumer（副卡/采集卡）侧数据集 dump（MGPU_DUMP_DATASET=<dir>）
//   prepare 时把同 seq 的 colour/mv/depth 槽（raw buffer）读回到显示卡 readback，
//   prep 提交后用同一 prep fence 交给写盘线程 → 主卡零参与。
bool cdump_enabled();
void cdump_set_queue(void* q);   // 采集 flush 用（host q_prep）
// 在 cl 上录 3 个拷贝（colour + mv + depth）；内部只接收首个未 commit 的帧
void cdump_frame(void* dev, void* queue, ID3D12GraphicsCommandList* cl,
                 ID3D12Resource* col, ID3D12Resource* mv, ID3D12Resource* dp,
                 uint32_t w, uint32_t h, uint32_t col_fmt, uint64_t seq);
// prep 提交后调用：绑定 (fence,val) 并压入写盘队列
void cdump_commit(ID3D12Fence* fence, uint64_t val);
// ★ 2026-12-19：内存缓冲模式 —— 采集期间只写内存、采后统一落盘
void cdump_begin_flush();          // 允许写盘线程开始落盘
bool cdump_busy();                 // 还有内存队列/未完成？
void cdump_status(uint64_t* ram_mb, uint64_t* written, uint64_t* dropped);
// ★ 2026-12-19：逐流帧号（写入 meta 便于离线校验同帧）
void cdump_note_keys(uint64_t kmv, uint64_t kdp, uint64_t kpres);
// ★ 2026-12-19：颜色槽是否为 fr 码流（写入 meta：codec fr/raw，方便离线解码）
void cdump_note_colour_fr(bool fr);
// ★ 2026-12-19：逐帧元数据（XmFrameShared 原样：camera/view_to_clip/jitter/mv_scale/
//   near-far-vfov/flags/keys…）—— 采集时一起落盘 fNNNNNN_frame.bin，供复现台原样重放。
void cdump_note_meta(const void* data, uint32_t bytes);
}  // namespace mgpu::host
