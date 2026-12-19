// ============================================================================
//  mgpu_xessmfg / include / mgpu / fg / xefg_internal_win.h
//
//  **XeFG 内部帧生成 API 的绑定**（libxess_fg 不导出它）。
//
//  为什么需要它（39 §17.4 + 2026-12-11 审计）：
//    公开 SDK 只有 `xefg_swapchain*` 这一层"替应用接管按序呈现"的封装，
//    它的 proxy Present 恒阻塞≈1 批，批内 k 帧的呈现由库自己的 presenter 线程做
//    ⇒ 我们拿不到呈现权，循环周期被库量化成 4~4.5 vblank，rpp 只能到 1.1x。
//    内部 API 把"插值"和"呈现"分开：
//        Execute(ctx, list, params) —— 只把 k-1 张插值帧记录到**我们的**命令列表，
//        输出纹理 outputs[] 由**调用方提供**。
//    于是可以：自己的链 + 自己的输出纹理 + 自己的 presenter（帧级 meter 定相位）。
//
//  来源：third_party/MFG-Unlocker-main/source/native/xess/vulkan/xefg_internal.{h,cpp}
//        （同仓第三方源码，已在生产路径使用）。布局/入口 RVA/witness 一字未改。
//
//  ★ 门禁（2026-12-11 本机离线校验，全部通过）：
//      libxess_fg.dll TimeDateStamp=0x69CB0F4D SizeOfImage=0x015ED000 CheckSum=0x015F3160
//      ⇒ 命中 fg78 (XeFG 1.3.1.78 / XeSS SDK 3.0.2)；
//      四个入口 0x1853B0/0x1871C0/0x185800/0x1874C0 的 32 字节 prologue 逐字节 MATCH。
//    换 DLL 必须先重新 profile，否则 Resolve 拒绝（绝不猜）。
//
//  资源状态约定（照 MFG-Unlocker 生产用法）：
//    输入（backbuffer/depth/motionVectors/ui/hudless）→ NON_PIXEL_SHADER_RESOURCE
//    输出（outputs[]）→ 创建带 ALLOW_UNORDERED_ACCESS，状态 UNORDERED_ACCESS
// ============================================================================
#pragma once
#ifndef NOMINMAX
#define NOMINMAX
#endif
#include <windows.h>
#include <d3d12.h>

#include <cstddef>
#include <cstdint>
#include <string>

namespace mgpu::fg::xefg_internal {

#pragma pack(push, 8)
// 一帧输入资源（在 NON_PIXEL_SHADER_RESOURCE 状态）。
struct Resource {
    ID3D12Resource* resource;
    uint32_t baseX, baseY;     // 有效区域
    uint32_t width, height;
};
static_assert(sizeof(Resource) == 0x18);

// 一个真帧；顺序是 swap chain 的（back buffer 在前，HUD-less 在后）。
struct Frame {
    Resource backbuffer;               // +0x00，带 UI
    Resource depth;                    // +0x18
    Resource motionVectors;            // +0x30
    Resource ui;                       // +0x48，带 alpha 的 UI 纹理
    Resource hudless;                  // +0x60
    float viewMatrix[16];              // +0x78，行主序
    float projectionMatrix[16];        // +0xB8，行主序
    float outputWidth, outputHeight;   // +0xF8，back buffer 尺寸
    float jitterX, jitterY;            // +0x100
    float motionVectorScaleX, motionVectorScaleY;   // +0x108
    uint32_t reserved0, reserved1;     // +0x110，swap chain 传 0
};
static_assert(sizeof(Frame) == 0x118);
static_assert(offsetof(Frame, viewMatrix) == 0x78 && offsetof(Frame, outputWidth) == 0xF8);

struct OutputBase { uint32_t x, y; };

struct ExecuteParams {
    Frame previous;                         // +0x000
    Frame current;                          // +0x118
    ID3D12Resource* const* outputs;         // +0x230 每张插值帧一个，最早的在前（**调用方提供**）
    const OutputBase* outputBases;          // +0x238 每个输出一个；swap chain 传 (0,0)
    uint8_t interpolatedFrames;             // +0x240
    uint8_t reserved241[3];
    uint32_t optional244;                   // +0x244 swap chain 传 0
    ID3D12DescriptorHeap* descriptorHeap;   // +0x248
    uint32_t descriptorHeapOffset;          // +0x250
    uint32_t uiComposition;                 // +0x254 0：只看 back buffer（UI mode NONE）
    uint32_t firstOutput;                   // +0x258
    uint32_t outputCount;                   // +0x25C（0 = 从 firstOutput 到全部）
};
static_assert(sizeof(ExecuteParams) == 0x260);
static_assert(offsetof(ExecuteParams, current) == 0x118 &&
              offsetof(ExecuteParams, outputs) == 0x230 &&
              offsetof(ExecuteParams, interpolatedFrames) == 0x240 &&
              offsetof(ExecuteParams, descriptorHeap) == 0x248 &&
              offsetof(ExecuteParams, uiComposition) == 0x254);

struct InitParams {
    uint32_t width, height;                 // +0x00 back buffer
    uint32_t format;                        // +0x08 DXGI_FORMAT
    uint32_t flags;                         // +0x0C xefg_swapchain_init_flags_t
    uint32_t maxInterpolatedFrames;         // +0x10 1..（解锁后的上限）
    uint32_t creationNodeMask;              // +0x14
    uint32_t visibleNodeMask;               // +0x18
    uint32_t reserved1c;
    ID3D12Heap* tempBufferHeap;             // +0x20 null：内部申请
    uint64_t bufferHeapOffset;              // +0x28
    ID3D12Heap* tempTextureHeap;            // +0x30 null：内部申请
    uint64_t textureHeapOffset;             // +0x38
    void* pipelineLibrary;                  // +0x40
    uint32_t uiMode;                        // +0x48 xefg_swapchain_ui_mode_t (< 6)
    uint32_t reserved4c;
};
static_assert(sizeof(InitParams) == 0x50);
static_assert(offsetof(InitParams, maxInterpolatedFrames) == 0x10 &&
              offsetof(InitParams, tempBufferHeap) == 0x20 &&
              offsetof(InitParams, uiMode) == 0x48);
#pragma pack(pop)

using Handle = void*;

// ★ 2026-12-12（源自 OptiScaler `XeFG_Dx12::QueryMaxInterpolationCount`）：
//   官方 SDK 头 xefg_swapchain.h 明确 —— **在 proxy swapchain 初始化之前**，
//   `xefgSwapChainGetProperties` 只回报 `maxSupportedInterpolations`，其它字段为 0。
//   这是判断"解锁到底有没有把上限从 2 抬到 4"的唯一权威读数（不需要 Execute）。
//   pack(8)：requiredDescriptorCount(+0x00, pad 到 8) / 三个 uint64(+0x08/+0x10/+0x18) /
//   maxSupportedInterpolations(+0x20)。
struct Properties {
    uint32_t requiredDescriptorCount;   // +0x00
    uint32_t reserved04;                // +0x04
    uint64_t tempBufferHeapSize;        // +0x08
    uint64_t tempTextureHeapSize;       // +0x10
    uint64_t constantBufferSize;        // +0x18
    uint32_t maxSupportedInterpolations;// +0x20
    uint32_t reserved24;                // +0x24
};
static_assert(sizeof(Properties) == 0x28);
static_assert(offsetof(Properties, maxSupportedInterpolations) == 0x20);

// 每个入口调用都可能抛 C++ 异常（库的 validator 会抛）；包装用 SEH 兜住并返回 kException。
constexpr int32_t kException = -1000;

struct Api {
    HMODULE module = nullptr;
    const char* family = nullptr;   // profile 的（"fg78" / "fg95"），静态字符串
    int32_t (*createContext)(ID3D12Device* device, Handle* context) = nullptr;
    int32_t (*init)(Handle context, const InitParams* params) = nullptr;
    int32_t (*execute)(Handle context, ID3D12GraphicsCommandList* list, const ExecuteParams* params) = nullptr;
    int32_t (*destroy)(Handle context) = nullptr;
    // 导出名 GetProcAddress 拿（不打补丁，因此不需要 profile/witness）
    int32_t (*getProperties)(Handle context, Properties* props) = nullptr;

    bool ok() const noexcept { return module != nullptr && execute != nullptr; }

    int32_t CreateContext(ID3D12Device* device, Handle* context) const noexcept;
    int32_t Init(Handle context, const InitParams& params) const noexcept;
    int32_t Execute(Handle context, ID3D12GraphicsCommandList* list, const ExecuteParams& params) const noexcept;
    int32_t Destroy(Handle context) const noexcept;
    // 未导出/未初始化时返回 kException。
    int32_t GetProperties(Handle context, Properties& props) const noexcept;
};

// 模块必须是 profile 过的镜像（PE 三字段 + 每个入口的 witness 字节）。
// 失败时 `reason` 给原因（"build_not_profiled" = 这个 DLL 没 profile 过），**不写**模块任何字节。
bool Resolve(HMODULE fg, Api& api, std::string& reason) noexcept;

// 诊断：profile 的版本串（"1.3.1.78"），未 resolve 时返回 "?"。
const char* ProfileVersion(const Api& api) noexcept;

// 结果码转文字（库的约定：0 = 成功，负 = 错误）。
const char* ResultText(int32_t r) noexcept;

}  // namespace mgpu::fg::xefg_internal
