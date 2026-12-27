#pragma once
// ============================================================================
//  mgpu_xessmfg / transport / xm_tx_stage.h
//  **staging 池模块**：生产者侧所有"本地暂存 + 本帧待提交拷贝"的唯一拥有者。
//
//  三种传输（codec / raw / resample）都需要把本帧结果先写到本地暂存，再交给
//  拷贝引擎跨卡写槽。抽出来以后：
//    · codec：fr 专用 staging（UAV buffer）
//    · raw  ：纹理 -> 私有 staging buffer -> DMA -> 共享 buffer
//    · 名单 ：本帧待提交的 bulk copy（最多 4 条）
//  主文件不再持有任何 stage 资源；析构只调 release_all()。
// ============================================================================
#include <cstdint>

struct ID3D12Device;
struct ID3D12Resource;

namespace xm_tx {
namespace stage {

// 本帧待提交到拷贝引擎的 bulk copy（src=null → 用按 stream 的编码 staging）。
struct PendingCopy {
    int stream;
    uint32_t slot;
    ID3D12Resource* dst;
    uint64_t bytes;
    ID3D12Resource* src;
    // ★ 2026-12-14（packed wire）：packed=1 时 bytes 在 submit 前由 header 读回补全：
    //   bytes = align(hdr_bytes + total_words*4, 512)；hdr_bytes = 16 + tiles*8。
    uint32_t packed;
    uint64_t hdr_bytes;
    ID3D12Resource* hdr_rb;
    // ★ 2026-12-25（packed colour wire）：packed 帧实际字节上限（= 目标槽宽度）；0=不限。
    //   packed 最坏情况（几乎不可压帧）可能比目标槽大一点 ⇒ 超了就不发布（避免 DMA 越界写）。
    uint64_t max_bytes;
};

void bind_device(ID3D12Device* dev);

// MGPU_DMA_COPY（默认开）；MGPU_DMA_COPY=0 回退到 3D 引擎内联拷贝。
void set_dma_copy(bool on);
bool dma_copy();

// ★ 2026-12-24：fr 专用 staging 支持 2 格环（ring = slot&1），使 MV/DP 编码与上一帧
//   异步 DMA 读 staging 并行；非环调用默认 ring=0。
bool ensure_fr(int stream, uint64_t bytes, int ring = 0);
ID3D12Resource* fr(int stream, int ring = 0);

bool add_copy(int stream, uint32_t slot, ID3D12Resource* dst, uint64_t bytes,
              ID3D12Resource* src);
bool add_packed_copy(int stream, uint32_t slot, ID3D12Resource* dst, ID3D12Resource* src,
                     uint64_t hdr_bytes, ID3D12Resource* hdr_rb, uint64_t max_bytes = 0ull);
uint32_t pending_count();
const PendingCopy& pending(uint32_t i);
PendingCopy& pending_mut(uint32_t i);
void clear_pending();

ID3D12Resource* ensure_raw(int stream, uint64_t bytes);

// 消费者结束/停用时释放全部 staging（幂等）。
void release_all();

}  // namespace stage
}  // namespace xm_tx
