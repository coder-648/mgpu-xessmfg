// ============================================================================
//  mgpu_xessmfg / src / fg / flip_meter_win.cpp   （Windows 专用）
//
//  **Flip meter 的选择器**：本文件是唯一知道"两条实现线各是谁"的地方。
//  两条线本身互不认识、不共享状态：
//
//    软件级  → `flip_meter_sw_win.cpp`   （AMD FSR3 presenter，纯 CPU，无需驱动接口）
//    驱动级  → `flip_queue_win.cpp`      （MFG-Unlocker 前端 + GPU fence 兜底；
//                                          真正的驱动 metering 由上游 `sdk_pacing` 实施，
//                                          本接口对 Driver 线只"报告"，不实施）
//
//  选择顺序（`MGPU_FLIP_METER`）：
//    未设置         → LegacyQueue（保持历史行为，零回归）
//    auto           → 探测驱动级：可用 = Driver（由上层启用上游 pacing）
//                                 不可用 = Software（**自动回退到纯软件**）
//    drv            → Driver（不可用也照走，由上游自己再判一次）
//    sw             → Software
//    off            → Off
// ============================================================================
#ifndef NOMINMAX
#define NOMINMAX
#endif
#include <windows.h>
#include <dxgi.h>

#include "mgpu/fg/flip_meter.h"

#ifdef _WIN32

#include <atomic>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <mutex>

#include "flip_meter_sw_win.h"
#include "flip_meter_os_win.h"
#include "mgpu/fg/flip_queue.h"

namespace mgpu::fg::flip_meter {
namespace {

std::atomic<Lane> g_active{Lane::Off};
std::atomic<uint32_t> g_logs{};
std::mutex g_installMutex;

constexpr WORD kNvidia = 0x10DE, kAmd = 0x1002, kIntel = 0x8086;

// 适配器厂商（便宜：只建 factory + 枚举 adapter 0，不建 D3D 设备）。
WORD AdapterVendor() noexcept {
    IDXGIFactory1* factory = nullptr;
    if (FAILED(CreateDXGIFactory1(__uuidof(IDXGIFactory1),
                                  reinterpret_cast<void**>(&factory))) || factory == nullptr) {
        return 0;
    }
    WORD vendor = 0;
    IDXGIAdapter1* adapter = nullptr;
    if (SUCCEEDED(factory->EnumAdapters1(0, &adapter)) && adapter != nullptr) {
        DXGI_ADAPTER_DESC1 desc{};
        if (SUCCEEDED(adapter->GetDesc1(&desc))) vendor = desc.VendorId;
        adapter->Release();
    }
    factory->Release();
    return vendor;
}

bool EnvFlag(const char* name) noexcept {
    const char* e = std::getenv(name);
    return e != nullptr && e[0] == '1';
}

}  // namespace

Lane parse(const char* value) noexcept {
    if (value == nullptr || value[0] == '\0') return Lane::LegacyQueue;   // 未设置 = 历史行为
    if (value[0] == 's' || value[0] == 'S') return Lane::Software;
    if (value[0] == 'o' && (value[1] == 's' || value[1] == 'S')) return Lane::OptiScaler;
    if (value[0] == 'o' || value[0] == 'O') return Lane::Off;
    if (value[0] == 'd' || value[0] == 'D') return Lane::Driver;
    if (value[0] == 'l' || value[0] == 'L') return Lane::LegacyQueue;
    if (value[0] == 'p' || value[0] == 'P') return Lane::OptiScaler;      // "optiscaler"
    return Lane::LegacyQueue;   // 未知串：保持历史行为最安全
}

const char* name(Lane lane) noexcept {
    switch (lane) {
        case Lane::Software:    return "software(fsr3)";
        case Lane::OptiScaler:  return "optiscaler";
        case Lane::Driver:      return "driver(unlocker)";
        case Lane::LegacyQueue: return "legacy-flip-queue";
        default:                return "off";
    }
}

// 驱动级可用性：只做便宜、无副作用的探测。
//   · MGPU_FLIP_METER_DRIVER=1 强制认为可用（调试用）
//   · NVIDIA：nvapi64.dll 可加载（FLIP_CONFIG_V2 走 nvapi_QueryInterface）
//   · AMD   ：`amdxc64.dll!AmdExtD3DCreateInterface` 存在**也不够**——RX 6000 分支
//             有入口却没有 `IAmdExtFlipMeter`（E_NOINTERFACE），该判断只能建 D3D 设备后做，
//             故默认判"不可用"，需要 env 强制。
bool driver_available(const char** why) noexcept {
    if (EnvFlag("MGPU_FLIP_METER_DRIVER")) {
        if (why) *why = "forced_by_env";
        return true;
    }
    const WORD vendor = AdapterVendor();
    if (vendor == kNvidia) {
        HMODULE m = LoadLibraryW(L"nvapi64.dll");
        if (m != nullptr) {
            const bool ok = GetProcAddress(m, "nvapi_QueryInterface") != nullptr;
            FreeLibrary(m);
            if (why) *why = ok ? "nvidia_nvapi" : "nvidia_no_query";
            return ok;
        }
        if (why) *why = "nvidia_no_nvapi_dll";
        return false;
    }
    if (vendor == kAmd) { if (why) *why = "amd_flip_meter_unverified"; return false; }
    if (vendor == kIntel) { if (why) *why = "intel_unmetered"; return false; }
    if (why) *why = "unknown_vendor";
    return false;
}

Lane select() noexcept {
    const char* env = std::getenv("MGPU_FLIP_METER");
    if (env == nullptr || env[0] == '\0') {
        return Lane::LegacyQueue;    // 未设置：完全保持历史行为
    }
    if (env[0] == 'a' || env[0] == 'A') {   // auto
        const char* why = nullptr;
        const bool drv = driver_available(&why);
        const Lane lane = drv ? Lane::Driver : Lane::Software;
        if (g_logs.fetch_add(1, std::memory_order_relaxed) < 4) {
            std::printf("[fg] flip meter: AUTO -> %s (driver=%d reason=%s)\n",
                        name(lane), drv ? 1 : 0, why ? why : "?");
            std::fflush(stdout);
        }
        return lane;
    }
    const Lane lane = parse(env);
    if (g_logs.fetch_add(1, std::memory_order_relaxed) < 4) {
        std::printf("[fg] flip meter: %s -> %s\n", env, name(lane));
        std::fflush(stdout);
    }
    return lane;
}

// ---- 安装与转发 -----------------------------------------------------------

bool install(Lane lane, const InstallDesc& desc, const char** err) noexcept {
    std::lock_guard<std::mutex> lock(g_installMutex);
    if (g_active.load(std::memory_order_acquire) != Lane::Off) return true;
    switch (lane) {
        case Lane::Off:
            if (err) *err = "off";
            return false;
        case Lane::Driver:
            // 驱动级由上游 `sdk_pacing` 自行安装（它有自己的 Present hook）。
            // 本接口不实施，只把选择结果报告给上层，由上层启用上游 pacing 通道。
            if (err) *err = "driver_lane_upstream";
            return false;
        case Lane::Software:
            if (!flip_meter_sw::install(desc, err)) return false;
            g_active.store(Lane::Software, std::memory_order_release);
            return true;
        case Lane::OptiScaler:
            if (!flip_meter_os::install(desc, err)) return false;
            g_active.store(Lane::OptiScaler, std::memory_order_release);
            return true;
        case Lane::LegacyQueue:
        default:
            if (!mgpu::fg::flip_queue::install(desc.ctx, desc.device, desc.queue, desc.swapchain,
                                               desc.buffers, err)) {
                return false;
            }
            g_active.store(Lane::LegacyQueue, std::memory_order_release);
            return true;
    }
}

void uninstall() noexcept {
    std::lock_guard<std::mutex> lock(g_installMutex);
    const Lane lane = g_active.exchange(Lane::Off, std::memory_order_acq_rel);
    if (lane == Lane::Software) flip_meter_sw::uninstall();
    else if (lane == Lane::OptiScaler) flip_meter_os::uninstall();
    else if (lane == Lane::LegacyQueue) mgpu::fg::flip_queue::uninstall();
}

bool live() noexcept {
    switch (g_active.load(std::memory_order_acquire)) {
        case Lane::Software:    return flip_meter_sw::live();
        case Lane::OptiScaler:  return flip_meter_os::live();
        case Lane::LegacyQueue: return mgpu::fg::flip_queue::live();
        default:                return false;
    }
}

Lane active() noexcept { return g_active.load(std::memory_order_acquire); }

bool present_begin(void* ctx, uint32_t generated, uint32_t index, bool real,
                   uint32_t sync, uint32_t flags) noexcept {
    switch (g_active.load(std::memory_order_acquire)) {
        case Lane::Software:
            return flip_meter_sw::before_present(generated, index, real, sync, flags);
        case Lane::OptiScaler:
            return flip_meter_os::before_present(generated, index, real, sync, flags);
        case Lane::LegacyQueue:
            return mgpu::fg::flip_queue::before_present(ctx, generated, index, real, sync, flags);
        default:
            return false;
    }
}

void present_end(bool gated, int64_t entered_ns, int64_t returned_ns) noexcept {
    switch (g_active.load(std::memory_order_acquire)) {
        case Lane::Software:
            flip_meter_sw::present_end(gated, entered_ns, returned_ns);
            break;
        case Lane::OptiScaler:
            flip_meter_os::present_end(gated, entered_ns, returned_ns);
            break;
        case Lane::LegacyQueue:
            mgpu::fg::flip_queue::after_present(gated, entered_ns, returned_ns);
            break;
        default: break;
    }
}

void note_present() noexcept {
    if (g_active.load(std::memory_order_acquire) == Lane::LegacyQueue) {
        mgpu::fg::flip_queue::note_present();
    }
}

void set_batch_submit(int64_t submit_ns, uint32_t outputs) noexcept {
    switch (g_active.load(std::memory_order_acquire)) {
        case Lane::Software:    flip_meter_sw::set_batch_submit(submit_ns, outputs); break;
        case Lane::OptiScaler:  flip_meter_os::set_batch_submit(submit_ns, outputs); break;
        case Lane::LegacyQueue: mgpu::fg::flip_queue::set_batch_submit(submit_ns); break;
        default: break;
    }
}

void set_source_period_ns(int64_t ns) noexcept {
    switch (g_active.load(std::memory_order_acquire)) {
        case Lane::Software:    flip_meter_sw::set_source_period_ns(ns); break;
        case Lane::OptiScaler:  flip_meter_os::set_source_period_ns(ns); break;
        case Lane::LegacyQueue: mgpu::fg::flip_queue::set_floor_ns(ns); break;
        default: break;
    }
}

void set_capacity(uint32_t buffers) noexcept {
    switch (g_active.load(std::memory_order_acquire)) {
        case Lane::Software:    flip_meter_sw::set_capacity(buffers); break;
        case Lane::OptiScaler:  flip_meter_os::set_capacity(buffers); break;
        case Lane::LegacyQueue: mgpu::fg::flip_queue::set_capacity(buffers); break;
        default: break;
    }
}

void reanchor() noexcept {
    const Lane lane = g_active.load(std::memory_order_acquire);
    if (lane == Lane::OptiScaler) flip_meter_os::reanchor();
    else if (lane == Lane::Software) flip_meter_sw::reanchor();
}

void set_fixed_interval_ns(int64_t ns) noexcept {
    if (g_active.load(std::memory_order_acquire) == Lane::Software) {
        flip_meter_sw::set_fixed_interval_ns(ns);
    }
}

void reset() noexcept {
    switch (g_active.load(std::memory_order_acquire)) {
        case Lane::Software:    flip_meter_sw::reset(); break;
        case Lane::OptiScaler:  flip_meter_os::reset(); break;
        case Lane::LegacyQueue: mgpu::fg::flip_queue::reset(); break;
        default: break;
    }
}

Stats stats() noexcept {
    const Lane lane = g_active.load(std::memory_order_acquire);
    if (lane == Lane::Software) return flip_meter_sw::stats();
    if (lane == Lane::OptiScaler) return flip_meter_os::stats();
    if (lane == Lane::LegacyQueue) {
        const auto s = mgpu::fg::flip_queue::stats();
        Stats out{};
        out.live = s.live;
        out.lane = Lane::LegacyQueue;
        out.outputs = s.outputs;
        out.batches = s.batches;
        out.refused = s.refused;
        out.late_outputs = s.late_outputs;
        out.ready_timeouts = s.ready_timeouts;
        out.watchdog = s.watchdog;
        out.samples = static_cast<uint32_t>(s.pass_samples);
        out.interval_ns = s.interval_ns;
        out.target_ns = s.target_ns;
        out.latency_ns = s.latency_ns;
        out.lead_ns = s.lead_ns;
        out.pass_p50_ns = s.pass_p50_ns;
        out.margin_ns = s.margin_ns;
        out.last_wait_ns = s.last_wait_ns;
        return out;
    }
    Stats out{};
    out.lane = lane;
    return out;
}

}  // namespace mgpu::fg::flip_meter

#endif  // _WIN32

