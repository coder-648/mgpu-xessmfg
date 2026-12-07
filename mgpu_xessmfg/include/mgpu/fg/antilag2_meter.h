// AMD Anti-Lag 2.0 最小探测/驱动级 present 对齐（Windows/DX12）。薄封装，头不引 ffx 头避免 GUID 重复。
#pragma once
namespace mgpu::fg {
// 建 AntiLag2 上下文（device = ID3D12Device*）。返回是否成功；hr_out 回填 HRESULT。
bool antilag2_init(void* device, long* hr_out);
// 每帧/每 present：UpdateAntiLagState(nullptr) 插入"降低延迟的等待"(驱动把 present 对齐 vblank)；maxFps 限帧。
void antilag2_update(unsigned maxFps, bool enable);
// FG：标记即将 present 的帧是"生成帧(true)/真实帧(false)"。
void antilag2_set_interp(bool interpolated);
void antilag2_shutdown();
}  // namespace mgpu::fg
