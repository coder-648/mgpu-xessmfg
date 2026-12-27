#pragma once
#include <cstdint>
namespace mgpu::fg {
// 跨 DLL：shim 在游戏 command list 上记录 MV 快照/depth 转换后 Signal 本 fence；
// producer 的拷贝队列在读取这些资源前 Wait 该 fence，保证不抢在游戏 list 执行之前。
inline constexpr wchar_t kSnapFenceBlockName[] = L"Local\\mgpu_snapfence_v1";
inline constexpr uint32_t kSnapFenceMagic = 0x31534653u; // 'SFS1'
struct SnapFenceBlock {
    uint32_t magic = kSnapFenceMagic;
    uint32_t seq = 0u;
    void*    fence = nullptr;   // ID3D12Fence* (same process)
    uint64_t value = 0ull;
};
}  // namespace mgpu::fg
