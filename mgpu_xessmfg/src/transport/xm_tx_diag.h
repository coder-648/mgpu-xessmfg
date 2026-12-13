#pragma once
// ============================================================================
//  mgpu_xessmfg / transport / xm_tx_diag.h
//  生产者侧**基础设施模块**（与传输协议无关）：
//   · dbg()            —— 日志（MGPU_LOG_DIR/xess_mfg_producer.log，带 [ms] 前缀）
//   · diag_src_block() —— 一次性读回源纹理 64x64，判断"游戏有没有写 MV"
//  这两个能力被所有传输策略（codec/raw/resample）共用，所以独立成模块。
// ============================================================================
#include <cstdint>

struct ID3D12Device;
struct ID3D12CommandQueue;
struct ID3D12Resource;

namespace xm_tx {

void dbg(const char* s);

void diag_src_block(ID3D12Device* dev, ID3D12CommandQueue* cq, ID3D12Resource* tex,
                    uint32_t w, uint32_t h, const char* tag);

}  // namespace xm_tx
