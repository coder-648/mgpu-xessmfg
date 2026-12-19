// ============================================================================
//  mgpu_xessmfg / runtime / of_fallback_win.h
//
//  v2 配对 miss 的 DEGRADED 光流兜底：
//    AMD FidelityFX Optical Flow（DX12）+ 深度/颜色引导上采样 -> XeFG MV。
//    仅在 v2 FallbackLastSlot 批次按需运行（正常路径零开销）。
// ============================================================================
#pragma once
#ifdef _WIN32
#include <d3d12.h>
#include <cstdint>

namespace mgpu::host {

class OfFallback {
public:
    OfFallback() = default;
    ~OfFallback();
    OfFallback(const OfFallback&) = delete;
    OfFallback& operator=(const OfFallback&) = delete;

    // 懒初始化（首次 miss 调用）；失败永久 false（只打一次日志）。
    bool init(ID3D12Device* dev, uint32_t width, uint32_t height);
    bool ready() const;
    void shutdown();

    // 在 list 上记录：FFX OF（当前颜色）-> 深度/颜色引导 upsample -> mv()。
    //   color: 当前颜色（R10G10B10A2，state 需为 COMMON，返回后恢复 COMMON）
    //   depth_guide: 最后验证成功的深度（R32_FLOAT，同 MV 尺寸）
    //   color_mode: host colour bridge mode (1=HDR PQ, 2/0=SDR sRGB)
    //   depth_desc_slot: 0..15（深度描述符环索引）
    bool record(ID3D12GraphicsCommandList* list, ID3D12Resource* color,
                uint32_t color_mode, ID3D12Resource* depth_guide,
                uint32_t depth_desc_slot, bool reset = false);

    ID3D12Resource* mv() const;       // R16G16_FLOAT, width()xheight(), NON_PIXEL_SR
    uint32_t width() const;
    uint32_t height() const;

private:
    struct Impl;
    Impl* impl_ = nullptr;
};

}  // namespace mgpu::host
#endif  // _WIN32
