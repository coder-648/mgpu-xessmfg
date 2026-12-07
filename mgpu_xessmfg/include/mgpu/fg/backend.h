// ============================================================================
//  mgpu_xessmfg / fg / backend.h
//
//  **FG 后端抽象**（自有实现，平台无关的最小接口）。presenter 只依赖它：
//    set_interp(k-1) / set_present_id / present(sync) / last_status()
//  Windows 端由 `XessFgBackend : IFgBackend` 实现（动态加载 libxess_fg.dll）。
//  帧常量 tagging（游戏相机/抖动等，Intel 类型）属 shim 侧，不放进此抽象。
// ============================================================================
#pragma once
#include <cstdint>

namespace mgpu::fg {

struct FgPresentStatus {
    uint32_t frames_presented = 0;
    int32_t  result           = 0;   // 库结果码（0 = 成功）
    uint32_t enabled          = 0;
    bool ok() const { return result == 0; }
};

class IFgBackend {
public:
    virtual ~IFgBackend() = default;
    virtual bool set_enabled(bool on) = 0;
    virtual bool set_interp(uint32_t interpolated_frames) = 0;  // = k-1
    virtual bool set_present_id(uint64_t present_id) = 0;
    virtual bool present(uint32_t sync_interval) = 0;           // 通过代理 swapchain 呈现
    virtual FgPresentStatus last_status() = 0;
};

}  // namespace mgpu::fg
