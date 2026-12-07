// AMD 驱动 flip meter 最小探测实现（Windows/DX12）。
#include "mgpu/fg/amd_flip_meter.h"
#if defined(_WIN32)
#include <cstdio>
namespace mgpu::fg {

bool AmdFlipMeter::create(ID3D12Device* dev, IDXGISwapChain* swap) {
    if (dev == nullptr || swap == nullptr) { _err = "null dev/swap"; return false; }
    // 用 d3d12 为该设备驱动**已加载**的 amdxc64（GetModuleHandle 优先），而非系统通用那份。
    bool fromLoad = false;
    _amd = GetModuleHandleA("amdxc64.dll");
    if (_amd == nullptr) { _amd = LoadLibraryA("amdxc64.dll"); fromLoad = true; }
    if (_amd == nullptr) { _err = "no amdxc64.dll"; return false; }
    {
        char path[MAX_PATH]{};
        GetModuleFileNameA(_amd, path, MAX_PATH);
        std::snprintf(_modinfo, sizeof(_modinfo), "%s [%s]", path,
                      fromLoad ? "LoadLibrary" : "GetModuleHandle");
    }
    auto proc = reinterpret_cast<PFN_AmdExtD3DCreateInterface>(
        reinterpret_cast<void*>(GetProcAddress(_amd, "AmdExtD3DCreateInterface")));
    if (proc == nullptr) { _err = "no AmdExtD3DCreateInterface"; return false; }

    IAmdExtD3DFactory* fac = nullptr;
    long hr = static_cast<long>(proc(reinterpret_cast<IUnknown*>(dev), __uuidof(IAmdExtD3DFactory),
                                     reinterpret_cast<void**>(&fac)));
    last_hr = hr;
    if (FAILED(static_cast<HRESULT>(hr)) || fac == nullptr) { _err = "factory fail"; return false; }
    hr = static_cast<long>(fac->CreateInterface(reinterpret_cast<IUnknown*>(swap), __uuidof(IAmdExtFlipMeter),
                                                reinterpret_cast<void**>(&_meter)));
    last_hr = hr;
    fac->Release();
    if (FAILED(static_cast<HRESULT>(hr)) || _meter == nullptr) { _err = "flipmeter fail"; return false; }

    _status = AmdExtFlipMeterStatus_NotAvailable;
    if (FAILED(_meter->GetCaps(0, &_caps, sizeof(_caps)))) {
        _err = "GetCaps fail"; _meter->Release(); _meter = nullptr; return false;
    }
    _err = "ok";
    return true;
}

void AmdFlipMeter::configure(uint32_t genFrames) {
    if (_meter == nullptr) { return; }
    const uint32_t g = (genFrames > _caps.maxGeneratedFrames) ? _caps.maxGeneratedFrames : genFrames;
    AmdExtFlipMeterConfig c{};
    c.mode = ((_caps.supportedModes & AmdExtFlipMeterCaps_Adaptive) != 0u) &&
             ((_caps.supportedModes & AmdExtFlipMeterCaps_DoNotEnable) == 0u)
                 ? AmdExtFlipMeterMode_Adaptive : AmdExtFlipMeterMode_FrameIndex;
    c.generatedFrames = (g == 0u) ? 1u : g;
    if ((_caps.supportedModes & AmdExtFlipMeterCaps_FlipTimer) != 0u) { c.flags |= AmdExtFlipMeterConfig_AllowFlipTimer; }
    if ((_caps.supportedModes & AmdExtFlipMeterCaps_Bit5) != 0u) { c.flags |= AmdExtFlipMeterConfig_Bit1; }
    if ((_caps.supportedModes & AmdExtFlipMeterCaps_Bit6) != 0u) { c.flags |= AmdExtFlipMeterConfig_Bit2; }
    c.status = AmdExtFlipMeterStatus_NotAvailable;
    (void)_meter->SetConfig(&c);
    _status = c.status;
}

void AmdFlipMeter::shutdown() {
    if (_meter != nullptr) { _meter->Release(); _meter = nullptr; }
    // 不 FreeLibrary：amdxc64 通常是 d3d12 已加载的(GetModuleHandle)，FreeLibrary 会误减引用。
    _amd = nullptr;
}

}  // namespace mgpu::fg
#endif  // _WIN32
