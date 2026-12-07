// ============================================================================
//  mgpu_xessmfg / shim / marker_stamper.h   （Windows 专用，自有实现）
//
//  用自有 marker.hlsl（compute）把 marker code 写进颜色帧左上区域。
//  目标需支持 R8G8B8A8_UINT 的 UAV 视图（SDR 颜色路径）；UAV 由本类在
//  自有 descriptor heap 里按调用创建。资源状态切换由调用方负责。
//
//  ⚠ CSO 由调用方传入（init 的 cso 参数），便于嵌入/热更；本类不内嵌二进制。
// ============================================================================
#pragma once
#ifdef _WIN32
#include <windows.h>
#include <d3d12.h>
#include <cstdint>
#include <cstddef>
#include <memory>

namespace mgpu::fg {

class MarkerStamper {
public:
    MarkerStamper();
    ~MarkerStamper();
    MarkerStamper(const MarkerStamper&) = delete;
    MarkerStamper& operator=(const MarkerStamper&) = delete;

    bool init(ID3D12Device* device, const void* cso, size_t cso_size);
    void shutdown();

    // 在 target 左上 (ox,oy) 起 size×size 写 code（marker_encode 值）。
    // uav_format 建议 DXGI_FORMAT_R8G8B8A8_UINT（与 WgcCapture 读回字节序一致）。
    // 调用方负责把 target 切到 D3D12_RESOURCE_STATE_UNORDERED_ACCESS / 转回。
    bool stamp(ID3D12GraphicsCommandList* cl, ID3D12Resource* target,
               DXGI_FORMAT uav_format, uint32_t code, uint32_t ox, uint32_t oy, uint32_t size);

private:
    struct Impl;
    std::unique_ptr<Impl> impl_;
};

}  // namespace mgpu::fg
#endif  // _WIN32
