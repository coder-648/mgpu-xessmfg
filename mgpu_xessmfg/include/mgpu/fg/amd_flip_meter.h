// ============================================================================
//  mgpu_xessmfg / fg / amd_flip_meter.h  (Windows / DX12 / AMD 显示侧)
//  AMD 驱动级 flip metering（IAmdExtFlipMeter）**最小探测封装**（接口来自 FSR FG，见 OptiScaler）。
//  仅用于探测：AmdExtD3DCreateInterface(device, IID_IAmdExtD3DFactory) -> factory
//             -> factory->CreateInterface(realSwapChain, IID_IAmdExtFlipMeter) -> GetCaps/SetConfig/Present。
// ============================================================================
#pragma once
#ifndef _WIN32
namespace mgpu::fg {
class AmdFlipMeter {
public:
    bool create(void*, void*) { return false; }
    void configure(unsigned) {}
    void shutdown() {}
    const char* last_error() const { return "not windows"; }
    const char* module_info() const { return ""; }
    unsigned caps_modes() const { return 0; }
    unsigned max_gen() const { return 0; }
    unsigned last_status() const { return 0; }
    long last_hr = 0;
};
}  // namespace mgpu::fg
#else

#include <windows.h>
#include <unknwn.h>
#include <cstdint>

struct ID3D12Resource;
struct IDXGISwapChain;
struct ID3D12Device;

typedef HRESULT(__cdecl* PFN_AmdExtD3DCreateInterface)(IUnknown* pOuter, REFIID riid, void** ppvObject);

MIDL_INTERFACE("014937EC-9288-446F-A9AC-D75A8E3A984F")
IAmdExtD3DFactory : public IUnknown {
  public:
    virtual HRESULT CreateInterface(IUnknown* pOuter, REFIID riid, void** ppvObject) = 0;
};

enum AmdExtFlipMeterMode : uint32_t {
    AmdExtFlipMeterMode_Off = 0,
    AmdExtFlipMeterMode_FrameIndex = 1,
    AmdExtFlipMeterMode_Adaptive = 2,
    AmdExtFlipMeterMode_FixedRate = 3,
};
enum AmdExtFlipMeterCapsBits : uint32_t {
    AmdExtFlipMeterCaps_Mode1 = 1u << 0,
    AmdExtFlipMeterCaps_Adaptive = 1u << 1,
    AmdExtFlipMeterCaps_FixedRate = 1u << 2,
    AmdExtFlipMeterCaps_DoNotEnable = 1u << 3,
    AmdExtFlipMeterCaps_Bit5 = 1u << 5,
    AmdExtFlipMeterCaps_Bit6 = 1u << 6,
    AmdExtFlipMeterCaps_FlipTimer = 1u << 7,
};
enum AmdExtFlipMeterConfigFlags : uint32_t {
    AmdExtFlipMeterConfig_AllowFlipTimer = 1u << 0,
    AmdExtFlipMeterConfig_Bit1 = 1u << 1,
    AmdExtFlipMeterConfig_Bit2 = 1u << 2,
    AmdExtFlipMeterConfig_Bit3 = 1u << 3,
};
enum AmdExtFlipMeterStatus : uint32_t {
    AmdExtFlipMeterStatus_Ok = 0,
    AmdExtFlipMeterStatus_WindowNotEligible = 7,
    AmdExtFlipMeterStatus_NoPacingInfo = 8,
    AmdExtFlipMeterStatus_Retry = 10,
    AmdExtFlipMeterStatus_NotAvailable = 11,
};
struct AmdExtFlipMeterCaps {
    uint32_t supportedModes;
    uint32_t maxGeneratedFrames;
    uint32_t unknown08;
    uint32_t status;
};
struct AmdExtFlipMeterConfig {
    uint32_t mode;
    uint32_t targetRate;
    uint32_t generatedFrames;
    uint32_t flags;
    uint32_t pacerType;
    uint32_t status;
    uint32_t reserved18[10];
};
struct AmdExtFlipMeterPresentInfo {
    uint64_t presentId;
    uint64_t targetQpc;
    uint32_t frameTimeNs;
    uint32_t framesLeft;
    uint32_t flags;
    uint32_t reserved1C;
    uint64_t reserved20[4];
};

MIDL_INTERFACE("543820DD-06C9-4F7E-A3D0-CA260D794ADD")
IAmdExtFlipMeter : public IUnknown {
  public:
    virtual HRESULT GetCaps(uint32_t index, AmdExtFlipMeterCaps* caps, uint32_t capsSize) = 0;
    virtual HRESULT SetConfig(AmdExtFlipMeterConfig* config) = 0;
    virtual HRESULT GetConfig(AmdExtFlipMeterConfig* config) = 0;
    virtual HRESULT Present(ID3D12Resource* backBuffer, const AmdExtFlipMeterPresentInfo* info,
                            uint32_t* status) = 0;
};

namespace mgpu::fg {
class AmdFlipMeter {
public:
    bool create(ID3D12Device* dev, IDXGISwapChain* swap);
    void configure(uint32_t genFrames);
    void shutdown();
    const char* last_error() const { return _err; }
    uint32_t caps_modes() const { return _caps.supportedModes; }
    uint32_t max_gen() const { return _caps.maxGeneratedFrames; }
    uint32_t last_status() const { return _status; }
    const char* module_info() const { return _modinfo; }
    long last_hr = 0;

private:
    IAmdExtFlipMeter* _meter = nullptr;
    HMODULE _amd = nullptr;
    AmdExtFlipMeterCaps _caps{};
    uint32_t _status = 0;
    const char* _err = "not created";
    char _modinfo[300]{};
};

}  // namespace mgpu::fg
#endif  // _WIN32
