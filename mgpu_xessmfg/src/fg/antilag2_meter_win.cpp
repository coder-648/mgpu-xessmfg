// AMD Anti-Lag 2.0 实现（Windows/DX12）。include ffx 头（含 DEFINE_GUID，仅此 TU）。
#include "mgpu/fg/antilag2_meter.h"
#if defined(_WIN32)
#include <d3d12.h>
#include "mgpu/fg/ffx_antilag2_dx12.h"
namespace mgpu::fg {

static AMD::AntiLag2DX12::Context g_ctx{};

bool antilag2_init(void* device, long* hr_out) {
    if (device == nullptr) { if (hr_out) { *hr_out = static_cast<long>(E_INVALIDARG); } return false; }
    const HRESULT hr = AMD::AntiLag2DX12::Initialize(&g_ctx, reinterpret_cast<ID3D12Device*>(device));
    if (hr_out) { *hr_out = static_cast<long>(hr); }
    return hr == S_OK && g_ctx.m_pAntiLagAPI != nullptr;
}

void antilag2_update(unsigned maxFps, bool enable) {
    AMD::AntiLag2DX12::Update(&g_ctx, enable, maxFps);
}

void antilag2_set_interp(bool interpolated) {
    AMD::AntiLag2DX12::SetFrameGenFrameType(&g_ctx, interpolated);
}

void antilag2_shutdown() {
    if (g_ctx.m_pAntiLagAPI != nullptr) { AMD::AntiLag2DX12::DeInitialize(&g_ctx); }
}

}  // namespace mgpu::fg
#endif  // _WIN32
