// ============================================================================
//  mgpu_xessmfg / transport / wgc_capture.h   （Windows 专用，自有实现）
//
//  ICaptureSource 的 Windows 实现：用 Windows.Graphics.Capture(WGC) 抓游戏窗口，
//  每帧：取 Frame → 颜色拷进内部环纹理 → 读左上角 marker patch 解码 frame_id/qpc_ms。
//
//  ⚠ 仅 _WIN32 有效；需要 Windows SDK 的 C++/WinRT 头。CMake 里作为独立 WIN32 目标，
//     不进入 Linux 构建；`WgcCapture` 不能在 Linux 单测，编排层用 FakeCaptureSource 测。
//
//  标记 patch 约定：颜色帧左上角 kMarkerRect(4x4) 区域，第一像素 4 字节即 marker 的
//  marker_encode() 的小端字节序（生产者按此盖，消费者按此读）。
// ============================================================================
#pragma once
#include "mgpu/transport/capture_source.h"

#ifdef _WIN32
#include <windows.h>
#include <d3d11.h>
#include <memory>

namespace mgpu::fg {

struct MarkerRect { uint32_t x, y, w, h; };
inline constexpr MarkerRect kMarkerRect{ 0u, 0u, 4u, 4u };

class WgcCapture : public ICaptureSource {
public:
    WgcCapture();
    ~WgcCapture() override;
    WgcCapture(const WgcCapture&) = delete;
    WgcCapture& operator=(const WgcCapture&) = delete;

    // 初始化：用 device 建 frame pool / 颜色环纹理 / marker staging。
    bool init(HWND hwnd, ID3D11Device* device, uint32_t buffers = 4u);
    void shutdown();

    // 取下一帧；无帧返回 false。out.native 指内部环纹理（在下一次覆盖前有效）。
    bool next(FrameArrival& out) override;

    // 抓取的**物理**像素尺寸（WGC item.Size()，已含 DPI 缩放）。
    // 注意 GetClientRect 给的是逻辑尺寸（本机 3072x1728 vs 物理 3840x2160 = 125%）。
    uint32_t width() const;
    uint32_t height() const;

private:
    struct Impl;
    std::unique_ptr<Impl> impl_;
};

}  // namespace mgpu::fg
#endif  // _WIN32
