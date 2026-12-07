// ============================================================================
//  mgpu_xessmfg / src / runtime / producer_runtime_win.cpp   （Windows 专用，自有实现）
//
//  游戏侧 producer 运行时（在 fakerFG.dll 内）。**两种模式**（P1-1 编译开关）：
//
//   MGPU_LEGACY_MVRING=1（回退路径，G1 后删除）
//     · 打开/创建 DfSync；ProducerPacer 在 Present 入口限帧（Sleep）；
//     · Evaluate 时建 MV/depth 共享环 + marker stamper + ProducerSink。
//
//   MGPU_LEGACY_MVRING=0（默认，12.6 方案 A）
//     · 不碰共享内存、不做数据面、不做限帧；
//     · 只在 Present（标题已提交命令列表）时调 producer_loader().present()，
//       把“已提交”通知给 xess_mfg_producer.dll —— 槽/拷贝/marker/限帧都在那边。
//
//  ⚠ 真正的“把游戏 swapchain 换成 ProxySwapChain / 在 Present 里调本 hook”属于 DXGI
//     工厂钩子，需在真机上按游戏导入表完成。本类只提供可被钩子调用的、可编译运行时。
// ============================================================================
#ifdef _WIN32
#ifndef NOMINMAX
#define NOMINMAX
#endif
#include <windows.h>
#include <d3d12.h>
#include <cstdint>
#include <cstddef>
#include <cstring>

#include "mgpu/runtime/producer_runtime.h"
#include "mgpu/runtime/producer_loader.h"
#include "mgpu/shim/proxy_swapchain.h"   // IPresentHook

// P1-1 回退开关：0 = 12.6 方案 A（数据面在 xess_mfg_producer.dll），
//                 1 = 旧 MvDepthRing/ProducerSink 路径（G1 通过后删除）。
#ifndef MGPU_LEGACY_MVRING
#define MGPU_LEGACY_MVRING 0
#endif

#include "mgpu/transport/mv_ring.h"
#include "mgpu/shim/dlssg_sink.h"     // IDlssgSink（sink() 返回类型，两种模式都要可见）
#include "mgpu_shared.h"                 // DfSync 类型（旧路径读写；方案 A 只出现在导出签名里）

#if MGPU_LEGACY_MVRING
#include "mgpu/shim/marker_stamper.h"
#include "mgpu/shim/producer_sink.h"
#endif

namespace mgpu::fg {

namespace {
#if MGPU_LEGACY_MVRING
uint64_t qpc_us() {
    static LARGE_INTEGER f{};
    if (f.QuadPart == 0) { QueryPerformanceFrequency(&f); }
    LARGE_INTEGER n{};
    QueryPerformanceCounter(&n);
    return static_cast<uint64_t>((n.QuadPart * 1000000ull) / static_cast<uint64_t>(f.QuadPart));
}
#endif
}  // namespace

class ProducerRuntimeWin : public IPresentHook {
public:
    ~ProducerRuntimeWin() { close(); }

    // 旧路径：打开（或创建）DfSync，自建跨 DLL 相机块。
    // 方案 A：DfSync 页由 xess_mfg_producer.dll 创建/持有；这里不碰任何共享内存。
    bool open_sync() {
#if MGPU_LEGACY_MVRING
        if (sync_ != nullptr) { return true; }
        map_ = OpenFileMappingW(FILE_MAP_ALL_ACCESS, FALSE, mgpu::kDfSyncName);
        const bool created = (map_ == nullptr);
        if (created) {
            map_ = CreateFileMappingW(INVALID_HANDLE_VALUE, nullptr, PAGE_READWRITE, 0,
                                      mgpu::kDfSyncBytes, mgpu::kDfSyncName);
        }
        if (map_ == nullptr) { return false; }
        sync_ = static_cast<mgpu::DfSync*>(MapViewOfFile(map_, FILE_MAP_ALL_ACCESS, 0, 0,
                                                         mgpu::kDfSyncBytes));
        if (sync_ == nullptr) { return false; }
        if (created) {
            sync_->magic   = mgpu::kDfSyncMagic;
            sync_->version = mgpu::kDfSyncVersion;
            sync_->flavor  = mgpu::kDfSyncMagic ^ mgpu::kDfSyncVersion;
            sync_->generation = 1u;
        }
        // 跨 DLL 相机通道（Local\mgpu_cam_v1）：生产者创建清零，sl 代理写入。
        if (cam_map_ == nullptr) {
            cam_map_ = CreateFileMappingW(INVALID_HANDLE_VALUE, nullptr, PAGE_READWRITE, 0,
                                          static_cast<DWORD>(sizeof(CameraFrame)),
                                          mgpu::fg::kCameraBlockName);
            if (cam_map_ != nullptr) {
                cam_shared_ = static_cast<CameraFrame*>(
                    MapViewOfFile(cam_map_, FILE_MAP_ALL_ACCESS, 0, 0, sizeof(CameraFrame)));
                if (cam_shared_ != nullptr && GetLastError() != ERROR_ALREADY_EXISTS) {
                    std::memset(cam_shared_, 0, sizeof(CameraFrame));
                }
            }
        }
        return true;
#else
        return true;
#endif
    }

    mgpu::DfSync* sync() {
#if MGPU_LEGACY_MVRING
        return sync_;
#else
        return nullptr;
#endif
    }

    // 建 MV/depth 共享环（旧路径；名字须与消费者 MvDepthRingConsumer.init 一致）。
    bool ensure_ring(ID3D12Device* dev, uint32_t w, uint32_t h,
                     DXGI_FORMAT mv_fmt, DXGI_FORMAT depth_fmt, const wchar_t* name) {
#if MGPU_LEGACY_MVRING
        if (ring_ok_ || dev == nullptr || w == 0u || h == 0u) { return ring_ok_; }
        ring_ok_ = ring_.init(dev, 8u, w, h, mv_fmt, depth_fmt, name);
        return ring_ok_;
#else
        (void)dev; (void)w; (void)h; (void)mv_fmt; (void)depth_fmt; (void)name;
        return false;   // 方案 A：槽/环在 producer 里（xm v1）
#endif
    }

    // 建 marker stamper + ProducerSink（旧路径；cso 为空时只发 MV/depth）。
    bool ensure_sink(ID3D12Device* dev, const void* cso, size_t cso_size) {
#if MGPU_LEGACY_MVRING
        if (sink_ok_) { return true; }
        if (dev == nullptr || !ring_ok_) { return false; }
        if (cso != nullptr && cso_size > 0u) {
            if (!stamper_.init(dev, cso, cso_size)) { return false; }
            stamper_ok_ = true;
        }
        ProducerSinkDeps d{};
        d.device  = dev;
        d.ring    = &ring_;
        d.stamper = stamper_ok_ ? &stamper_ : nullptr;
        d.shared_camera = cam_shared_;
        sink_ok_ = sink_.init(d);
        if (sink_ok_) { dlssg_set_sink(&sink_); }
        return sink_ok_;
#else
        (void)dev; (void)cso; (void)cso_size;
        return false;   // 方案 A：sink 由 producer 自己向 fg api 订阅
#endif
    }

    IDlssgSink* sink() {
#if MGPU_LEGACY_MVRING
        return sink_ok_ ? &sink_ : nullptr;
#else
        return nullptr;
#endif
    }

    MvDepthRingPublisher* ring() {
#if MGPU_LEGACY_MVRING
        return ring_ok_ ? &ring_ : nullptr;
#else
        return nullptr;
#endif
    }

    // IPresentHook：游戏 Present 入口调用（标题已提交命令列表）。
    // 旧路径：ProducerPacer 限帧 + Sleep；
    // 方案 A：只把“已提交”通知 producer（限帧器在 producer 内，18.5）。
    void on_before_present(UINT, UINT) override {
#if MGPU_LEGACY_MVRING
        if (sync_ == nullptr) { return; }
        const uint64_t now = qpc_us();
        const ProducerPacer::Step st = pacer_.before_present(now, *sync_);
        if (st.wait && st.wait_until_us > now) {
            uint64_t d = st.wait_until_us - now;
            if (d > 50000ull) { d = 50000ull; }        // 单次最多睡 50ms，防呆
            Sleep(static_cast<DWORD>((d + 999ull) / 1000ull));
        }
        pacer_.after_present(qpc_us());
#else
        producer_loader().present(nullptr);
#endif
    }

    bool     engaged() const {
#if MGPU_LEGACY_MVRING
        return pacer_.engaged();
#else
        return false;
#endif
    }
    uint64_t tick_us() const {
#if MGPU_LEGACY_MVRING
        return pacer_.tick_us();
#else
        return 0ull;
#endif
    }

    void close() {
#if MGPU_LEGACY_MVRING
        dlssg_set_sink(nullptr);
        if (sync_ != nullptr) { UnmapViewOfFile(sync_); sync_ = nullptr; }
        if (map_ != nullptr) { CloseHandle(map_); map_ = nullptr; }
        if (cam_shared_ != nullptr) { UnmapViewOfFile(cam_shared_); cam_shared_ = nullptr; }
        if (cam_map_ != nullptr) { CloseHandle(cam_map_); cam_map_ = nullptr; }
        ring_.shutdown();
        stamper_.shutdown();
        ring_ok_ = stamper_ok_ = sink_ok_ = false;
#endif
    }

private:
#if MGPU_LEGACY_MVRING
    HANDLE        map_ = nullptr;
    mgpu::DfSync* sync_ = nullptr;
    HANDLE        cam_map_ = nullptr;
    CameraFrame*  cam_shared_ = nullptr;
    ProducerPacer pacer_{};
    MvDepthRingPublisher ring_{};
    MarkerStamper stamper_{};
    ProducerSink  sink_{};
    bool ring_ok_ = false, stamper_ok_ = false, sink_ok_ = false;
#endif
};

namespace {
ProducerRuntimeWin* g_runtime = nullptr;
ProducerRuntimeWin* runtime() {
    if (g_runtime == nullptr) { g_runtime = new ProducerRuntimeWin(); }
    return g_runtime;
}
}  // namespace

// 游戏侧钩子调用的一站式引导：打开同步块、建环、建 sink，返回 IPresentHook*。
// cso/cso_size：已编译的 marker.cso 字节；name：与消费者一致的环名。
extern "C" __declspec(dllexport) void* MGPU_ProducerBootstrap(
    ID3D12Device* device, uint32_t width, uint32_t height,
    uint32_t mv_fmt, uint32_t depth_fmt,
    const void* marker_cso, size_t marker_cso_size, const wchar_t* ring_name) {
    ProducerRuntimeWin* rt = runtime();
    rt->open_sync();
    rt->ensure_ring(device, width, height,
                    static_cast<DXGI_FORMAT>(mv_fmt), static_cast<DXGI_FORMAT>(depth_fmt),
                    ring_name);
    rt->ensure_sink(device, marker_cso, marker_cso_size);
    return static_cast<IPresentHook*>(rt);
}

extern "C" __declspec(dllexport) mgpu::DfSync* MGPU_ProducerSync() {
    ProducerRuntimeWin* rt = runtime();
    rt->open_sync();
    return rt->sync();
}

// DXGI 钩子用它把 ProxySwapChain 与本 hook 绑起来（不建环，只确保同步块可读）。
extern "C" __declspec(dllexport) void* MGPU_ProducerHook() {
    ProducerRuntimeWin* rt = runtime();
    rt->open_sync();
    return static_cast<IPresentHook*>(rt);
}

// 首次 DLSS-G Evaluate：已知 device + 渲染尺寸，建 MV/depth 环 + sink。
// 格式先按常见 DLSS-G 约定（MV=R16G16_FLOAT, depth=R32_FLOAT）；真机按游戏实际调整。
extern "C" __declspec(dllexport) int MGPU_ProducerEnsureFromEval(void* device, uint32_t width,
                                                               uint32_t height) {
    auto* dev = static_cast<ID3D12Device*>(device);
    ProducerRuntimeWin* rt = runtime();
    rt->open_sync();
    if (!rt->ensure_ring(dev, width, height, DXGI_FORMAT_R16G16_FLOAT, DXGI_FORMAT_R32_FLOAT,
                         L"mgpu_mvring")) {
        return 0;
    }
    return rt->ensure_sink(dev, nullptr, 0) ? 1 : 0;
}

}  // namespace mgpu::fg
#endif  // _WIN32
