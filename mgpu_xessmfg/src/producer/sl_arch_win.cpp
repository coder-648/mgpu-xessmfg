// ============================================================================
//  mgpu_xessmfg / src / producer / sl_arch_win.cpp   （Windows 专用，自有实现）
//
//  **Streamline 架构伪装**（读透 dynamic_frame/faker_fg/proxy_kernel.cpp 后重写）：
//  CP2077 的 `sl.dlss_g` 插件加载时读 `SystemCaps.adapters[].architecture`，非 RTX
//  架构会挡掉 DLSS-FG（菜单无选项）。我们在插件 `slOnPluginLoad` 里把 DLSS-G 插件的
//  架构临时改成 0xFFFFFFFF，调用真插件后**立即恢复**（防泄漏到后续插件/DLSS-SR）。
//
//  做法：逐插件模块 MinHook `slGetPluginFunction`，只替换其 `slOnPluginLoad` 回答；
//  用 ntdll!LdrLoadDll 钩子 + 启动时枚举已加载模块来发现插件。
//  改进点：仅此一职、无 JSON 依赖、架构值严格保存/恢复、按模块路径精确识别 DLSS-G。
// ============================================================================
#ifdef _WIN32
#ifndef NOMINMAX
#define NOMINMAX
#endif
#include <windows.h>
#include <winternl.h>
#include <psapi.h>
#include <cstring>
#include <cwchar>

#include <MinHook.h>
#include <sl.h>
#include <sl_dlss_g.h>
#include <sl_pcl.h>
#include <cstdio>
#include <cstdlib>
#include <vector>
#include "mgpu/runtime/fg_api.h"
#include "mgpu/shim/shim_ini_win.h"   // env 缺失时回退 exe 同目录 mgpu_shim.ini
#include "sl.param/parameters.h"

// reflex_hook_win.cpp（同 DLL，Step 0 观测）：nvapi 加载后装低延迟接口观察钩子
extern "C" bool MgpuReflexHookInstall(void);

namespace mgpu::fg {
namespace sl_arch {

namespace {

constexpr int kMaxPlugins = 8;
constexpr uint32_t kMaxGpus = 8;
constexpr uint32_t kNvArchMax = 0xFFFFFFFFu;   // OptiScaler spoofArch(): maxArch
constexpr uint32_t kNvArchAd100 = 0x190u;      // NvAPI NV_GPU_ARCHITECTURE_AD100（OptiScaler spoofArch 的门限）
constexpr uint32_t kNvVendorId = 0x10DEu;      // Nvidia

// OptiScaler Streamline_Hooks.cpp:79-98 IsWritableMemory：写 SystemCaps 前先确认页面可写。
bool is_writable_memory(const void* address, size_t size) {
    if (address == nullptr) { return false; }
    MEMORY_BASIC_INFORMATION mbi{};
    if (VirtualQuery(address, &mbi, sizeof(mbi)) != sizeof(mbi)) { return false; }
    if (mbi.State != MEM_COMMIT || (mbi.Protect & (PAGE_GUARD | PAGE_NOACCESS)) != 0) { return false; }
    constexpr DWORD writable = PAGE_READWRITE | PAGE_WRITECOPY |
                               PAGE_EXECUTE_READWRITE | PAGE_EXECUTE_WRITECOPY;
    if ((mbi.Protect & writable) == 0) { return false; }
    const auto end = reinterpret_cast<uintptr_t>(address) + size;
    const auto region_end = reinterpret_cast<uintptr_t>(mbi.BaseAddress) + mbi.RegionSize;
    return end <= region_end;
}

struct SlAdapter {
    LUID     id{};
    uint32_t vendor{};
    uint32_t bit{};
    uint32_t architecture{};
    uint32_t implementation{};
    uint32_t revision{};
    uint32_t deviceId{};
    void*    nativeInterface{};
};

struct SlSystemCaps {
    uint32_t  gpuCount{};
    uint32_t  osVersionMajor{};
    uint32_t  osVersionMinor{};
    uint32_t  osVersionBuild{};
    uint32_t  driverVersionMajor{};
    uint32_t  driverVersionMinor{};
    SlAdapter adapters[kMaxGpus]{};
    uint32_t  gpuLoad[kMaxGpus]{};
    bool      hwsSupported{};
    bool      laptopDevice{};
};

using pfn_sl_get_plugin_function = void* (*)(const char*);
using pfn_sl_on_plugin_load = bool (*)(sl::param::IParameters*, const char*, const char**);
using pfn_ldr = NTSTATUS(NTAPI*)(PWSTR, PULONG, PUNICODE_STRING, PHANDLE);

struct Plugin {
    HMODULE  mod = nullptr;
    int      kind = 0;                 // 1 = DLSS(SR), 2 = DLSS-G, 0 其它
    pfn_sl_get_plugin_function original = nullptr;
    pfn_sl_on_plugin_load      on_load = nullptr;   // 真插件的 slOnPluginLoad
};

Plugin g_plugins[kMaxPlugins]{};
int    g_plugin_n = 0;
pfn_ldr g_real_ldr = nullptr;
bool    g_installed = false;

int plugin_kind(const wchar_t* path) {
    if (path == nullptr) { return 0; }
    const wchar_t* base = wcsrchr(path, L'\\');
    base = (base != nullptr) ? base + 1 : path;
    if (wcsstr(path, L"\\sl_dlss_g_") != nullptr || _wcsicmp(base, L"sl.dlss_g.dll") == 0) { return 2; }
    if (wcsstr(path, L"\\sl_dlss_") != nullptr || _wcsicmp(base, L"sl.dlss.dll") == 0) { return 1; }
    return 0;
}

// 真插件加载后：DLSS-G 插件临时抬架构，调用真 on_load，立即恢复。
//   对齐 OptiScaler Streamline_Hooks.cpp:911-1004 setArch/spoofArch：
//     · 只对 architecture < AD100 的适配器伪装（Ada+ 本身能过 DLSS-G 门）；
//     · 写前 IsWritableMemory 校验；伪装 architecture→max、vendor→Nvidia、
//       hwsSupported=true，且原 vendor 非 Nvidia 时 driverVersionMajor=999；
//     · 调用后全部恢复（arch/vendor/hws/driverVersion）。
template <int N>
bool sl_on_plugin_load(sl::param::IParameters* params, const char* loader_json,
                       const char** plugin_json) {
    SlSystemCaps* caps = nullptr;
    if (params != nullptr) {
        (void)sl::param::getPointerParam(params, sl::param::common::kSystemCaps, &caps, true);
    }
    uint32_t saved_arch[kMaxGpus]{};
    uint32_t saved_vendor[kMaxGpus]{};
    uint32_t saved_count = 0;
    bool     saved_hws = false;
    uint32_t saved_drv_major = 0;
    bool     spoofed = false;
    if (caps != nullptr && g_plugins[N].kind == 2) {
        if (!is_writable_memory(caps, sizeof(SlSystemCaps))) {
            static bool told_rw = false;
            if (!told_rw) {
                told_rw = true;
                mgpu::fg::fg_log("sl: SystemCaps not writable - skipping DLSS-G arch spoof");
            }
        } else {
            const uint32_t count = (caps->gpuCount < kMaxGpus) ? caps->gpuCount : kMaxGpus;
            uint32_t max_arch = 0;
            bool non_nv = false;
            for (uint32_t i = 0; i < count; ++i) {
                if (caps->adapters[i].architecture > max_arch) {
                    max_arch = caps->adapters[i].architecture;
                }
                if (caps->adapters[i].vendor != kNvVendorId) { non_nv = true; }
            }
            if (count > 0u && max_arch >= kNvArchAd100) {
                // 已经是 Ada+：OptiScaler spoofArch 不改 arch（只在 currentArch < AD100 时伪装）。
                static bool told_ad = false;
                if (!told_ad) {
                    told_ad = true;
                    char b[128];
                    std::snprintf(b, sizeof(b),
                                  "sl: DLSS-G arch spoof skipped (already >= AD100, arch=0x%X)", max_arch);
                    mgpu::fg::fg_log(b);
                }
            } else if (count > 0u) {
                for (uint32_t i = 0; i < count; ++i) {
                    saved_arch[i] = caps->adapters[i].architecture;
                    saved_vendor[i] = caps->adapters[i].vendor;
                    caps->adapters[i].architecture = kNvArchMax;
                    caps->adapters[i].vendor = kNvVendorId;
                }
                saved_hws = caps->hwsSupported;
                saved_drv_major = caps->driverVersionMajor;
                caps->hwsSupported = true;
                if (non_nv) { caps->driverVersionMajor = 999; }
                saved_count = count;
                spoofed = true;
                static bool told_sp = false;
                if (!told_sp) {
                    told_sp = true;
                    char b[192];
                    std::snprintf(b, sizeof(b),
                                  "sl: DLSS-G arch spoof: arch=0x%X -> max, vendor%s -> 0x10DE, hws=1, drv=%u",
                                  max_arch, non_nv ? "(non-NV)" : "", caps->driverVersionMajor);
                    mgpu::fg::fg_log(b);
                }
            }
        }
    }

    const bool ok = (g_plugins[N].on_load != nullptr)
                        ? g_plugins[N].on_load(params, loader_json, plugin_json)
                        : true;

    if (spoofed) {
        // 用加载前的 count 恢复（on_load 不会改 gpuCount，但别依赖它）。
        for (uint32_t i = 0; i < saved_count; ++i) {
            caps->adapters[i].architecture = saved_arch[i];
            caps->adapters[i].vendor = saved_vendor[i];
        }
        caps->hwsSupported = saved_hws;
        caps->driverVersionMajor = saved_drv_major;
    }
    return ok;
}

void* on_load_for(int slot) {
    switch (slot) {
    case 0: return reinterpret_cast<void*>(&sl_on_plugin_load<0>);
    case 1: return reinterpret_cast<void*>(&sl_on_plugin_load<1>);
    case 2: return reinterpret_cast<void*>(&sl_on_plugin_load<2>);
    case 3: return reinterpret_cast<void*>(&sl_on_plugin_load<3>);
    case 4: return reinterpret_cast<void*>(&sl_on_plugin_load<4>);
    case 5: return reinterpret_cast<void*>(&sl_on_plugin_load<5>);
    case 6: return reinterpret_cast<void*>(&sl_on_plugin_load<6>);
    default: return reinterpret_cast<void*>(&sl_on_plugin_load<7>);
    }
}

// 我们替换后的 slGetPluginFunction：只接管 slOnPluginLoad，其余原样返回。
template <int N>
void* plugin_get_function(const char* name) {
    if (name == nullptr || g_plugins[N].original == nullptr) { return nullptr; }
    if (strcmp(name, "slOnPluginLoad") == 0) {
        g_plugins[N].on_load = reinterpret_cast<pfn_sl_on_plugin_load>(g_plugins[N].original(name));
        return on_load_for(N);
    }
    return g_plugins[N].original(name);
}

void* get_fn_for(int slot) {
    switch (slot) {
    case 0: return reinterpret_cast<void*>(&plugin_get_function<0>);
    case 1: return reinterpret_cast<void*>(&plugin_get_function<1>);
    case 2: return reinterpret_cast<void*>(&plugin_get_function<2>);
    case 3: return reinterpret_cast<void*>(&plugin_get_function<3>);
    case 4: return reinterpret_cast<void*>(&plugin_get_function<4>);
    case 5: return reinterpret_cast<void*>(&plugin_get_function<5>);
    case 6: return reinterpret_cast<void*>(&plugin_get_function<6>);
    default: return reinterpret_cast<void*>(&plugin_get_function<7>);
    }
}

// 发现一个可能的插件模块：若是 DLSS-G 插件，钩它的 slGetPluginFunction。
void hook_sl_plugin(HMODULE m) {
    if (m == nullptr) { return; }
    wchar_t path[MAX_PATH]{};
    if (GetModuleFileNameW(m, path, MAX_PATH) == 0) { return; }
    if (plugin_kind(path) != 2) { return; }               // 只接管 DLSS-G 插件
    for (int i = 0; i < g_plugin_n; ++i) { if (g_plugins[i].mod == m) { return; } }
    if (g_plugin_n >= kMaxPlugins) { return; }
    void* addr = reinterpret_cast<void*>(GetProcAddress(m, "slGetPluginFunction"));
    if (addr == nullptr) { return; }

    const int slot = g_plugin_n;
    auto* original = reinterpret_cast<pfn_sl_get_plugin_function>(addr);
    if (MH_CreateHook(addr, get_fn_for(slot), reinterpret_cast<void**>(&original)) != MH_OK ||
        MH_EnableHook(addr) != MH_OK) {
        return;
    }
    g_plugins[slot].mod = m;
    g_plugins[slot].kind = 2;
    g_plugins[slot].original = original;
    ++g_plugin_n;
}

void hook_module(HMODULE m);   // 统一入口：sl.interposer.dll 或 DLSS-G 插件

// ntdll!LdrLoadDll：Streamline 用它加载插件；加载成功后登记、钩上。
NTSTATUS NTAPI hook_ldr(PWSTR search, PULONG flags, PUNICODE_STRING name, PHANDLE out) {
    const NTSTATUS st = (g_real_ldr != nullptr) ? g_real_ldr(search, flags, name, out) : static_cast<NTSTATUS>(0xC0000135);
    if (st == 0 && out != nullptr) { hook_module(reinterpret_cast<HMODULE>(*out)); }
    return st;
}

// 启动时把**已经加载**的插件也钩上（catches 早于我们安装的模块）。
void scan_existing() {
    HMODULE mods[512]{};
    DWORD needed = 0;
    if (EnumProcessModules(GetCurrentProcess(), mods, sizeof(mods), &needed) == FALSE) { return; }
    const DWORD n = needed / sizeof(HMODULE);
    for (DWORD i = 0; i < n && i < 512; ++i) { hook_module(mods[i]); }
}


// ---------------------------------------------------------------------------
//  sl.interposer.dll 的导出 inline hook（2026-12-10）
//
//  为什么必须 inline hook：Track-B 不替换 sl.interposer.dll（我们以 dxgi.dll /
//  nvngx_dlssg.dll 的身份装载），所以 sl_proxy_win.cpp 里“定义”的 slInit/slSetTag
//  永远没人调用。lock_frame 也是同一条路（proxy_streamline.cpp:1338
//  sl_install_if_possible -> MinHook 打 interposer 导出）。
//
//  钩三处：
//    slInit          -> 剥掉 sl::kFeatureDLSS_G（插件不加载 -> 游戏侧只 present 一次）
//    slSetTag        -> 采集 FG 输入（velocity/depth/HUDless）
//    slSetTagForFrame-> 同上（SL 新 API）
// ---------------------------------------------------------------------------
using pfn_sl_init = sl::Result (*)(const sl::Preferences&, uint64_t);
using pfn_sl_tag  = sl::Result (*)(const sl::ViewportHandle&, const sl::ResourceTag*,
                                   uint32_t, sl::CommandBuffer*);
using pfn_sl_tagf = sl::Result (*)(const sl::FrameToken&, const sl::ViewportHandle&,
                                   const sl::ResourceTag*, uint32_t, sl::CommandBuffer*);

pfn_sl_init g_real_sl_init = nullptr;
pfn_sl_tag  g_real_sl_tag  = nullptr;
pfn_sl_tagf g_real_sl_tagf = nullptr;
using pfn_sl_gff = sl::Result (*)(sl::Feature, const char*, void*&);
using pfn_sl_gff = sl::Result (*)(sl::Feature, const char*, void*&);
pfn_sl_gff  g_real_sl_gff  = nullptr;
// 剥插件后仍要让菜单里出现 DLSS-FG：feature 可用性必须由我们回答（lock_frame 同形）。
using pfn_sl_supported = sl::Result (*)(sl::Feature, const sl::AdapterInfo&);
using pfn_sl_loaded    = sl::Result (*)(sl::Feature, bool&);
using pfn_sl_setloaded = sl::Result (*)(sl::Feature, bool);
pfn_sl_supported g_real_sl_supported = nullptr;
pfn_sl_loaded    g_real_sl_loaded    = nullptr;
pfn_sl_setloaded g_real_sl_setloaded = nullptr;
// slSetConstants：相机/jitter/mvecScale 的唯一来源（真 interposer 上必须钩）。
using pfn_sl_constants = sl::Result (*)(const sl::Constants&, const sl::FrameToken&, const sl::ViewportHandle&);
pfn_sl_constants g_real_sl_constants = nullptr;
HMODULE     g_interposer = nullptr;

// sl_proxy_win.cpp（同 DLL）：把一批 SL tag 交给 tag lane（frame_id 来自 slSetTagForFrame，0=旧 API）。
extern "C" void mgpu_sl_lane_capture(const void* tags, unsigned n, void* cmd, unsigned frame_id);
// sl_proxy_win.cpp（同 DLL）：fake SL player 的 DLSS-G 函数表。
extern "C" void* mgpu_sl_dummy_feature_fn(const char* name);
// sl_proxy_win.cpp（同 DLL）：常数块落地（jitter / mvecScale / 相机块）。
extern "C" void mgpu_sl_on_constants(const void* values, unsigned frame_id);
// sl_proxy_win.cpp（同 DLL）：slInit 的引擎类型（OptiScaler Streamline_Hooks.cpp:203-207）。
extern "C" void mgpu_sl_on_engine_type(int engine);
// sl_proxy_win.cpp（同 DLL）：slEvaluateFeature(inputs) 里的 ResourceTag 采集。
extern "C" void mgpu_sl_harvest_inputs(const void* const* inputs, unsigned n, void* cmd, unsigned frame_id);
// sl_proxy_win.cpp（同 DLL）：PCL 标记 → 帧边界（ePresentStart 关闭 staged frame）。
extern "C" void mgpu_sl_on_pcl_marker(int marker, unsigned frame_id);

bool strip_dlssg() {
    // env 优先；未设时回退 exe 同目录 mgpu_shim.ini（默认=1/剥）。
    static const bool v = mgpu::shimini::cfg_flag("MGPU_STRIP_DLSSG", 1) != 0;
    return v;
}

// 2026-12-25（Win+Tab 实验）：MGPU_SL_LOAD_PLUGIN=1 —— DLSS-G 插件照常加载/初始化
//   （slSetFeatureLoaded/slIsFeatureLoaded/requirements/version/alloc/free 都转发真 interposer，
//    插件自己会像原版一样包 swapchain），但 slGetFeatureFunction(DLSS_G, "slDLSSGSetOptions"/
//    "slDLSSGGetState") 仍返回我们的 fake —— 游戏永远不真正打开插帧。
bool load_plugin_mode() {
    static const bool v = mgpu::shimini::cfg_flag("MGPU_SL_LOAD_PLUGIN", 0) != 0;
    return v;
}

sl::Result hk_sl_init(const sl::Preferences& p, uint64_t v) {
    // OptiScaler Streamline_Hooks.cpp:203-207: slInit 的 engine 是引擎判定的 ground truth。
    mgpu_sl_on_engine_type(static_cast<int>(p.engine));
    if (!strip_dlssg() || p.featuresToLoad == nullptr || p.numFeaturesToLoad == 0u) {
        return (g_real_sl_init != nullptr) ? g_real_sl_init(p, v)
                                           : sl::Result::eErrorFeatureFailedToLoad;
    }
    sl::Feature feats[16]{};
    uint32_t n = 0;
    for (uint32_t i = 0; i < p.numFeaturesToLoad && i < 16u; ++i) {
        if (p.featuresToLoad[i] == sl::kFeatureDLSS_G) { continue; }
        feats[n++] = p.featuresToLoad[i];
    }
    sl::Preferences local = p;
    local.featuresToLoad    = feats;
    local.numFeaturesToLoad = n;
    mgpu::fg::fg_log("sl.interposer: DLSS-G plugin STRIPPED (FG inputs via the SL tag lane)");
    return (g_real_sl_init != nullptr) ? g_real_sl_init(local, v)
                                       : sl::Result::eErrorFeatureFailedToLoad;
}

sl::Result hk_sl_tag(const sl::ViewportHandle& vp, const sl::ResourceTag* tags,
                     uint32_t n, sl::CommandBuffer* cmd) {
    mgpu_sl_lane_capture(tags, n, cmd, 0u);
    return (g_real_sl_tag != nullptr) ? g_real_sl_tag(vp, tags, n, cmd)
                                      : sl::Result::eErrorFeatureFailedToLoad;
}

sl::Result hk_sl_tagf(const sl::FrameToken& f, const sl::ViewportHandle& vp,
                      const sl::ResourceTag* tags, uint32_t n, sl::CommandBuffer* cmd) {
    mgpu_sl_lane_capture(tags, n, cmd, static_cast<unsigned>(f));
    return (g_real_sl_tagf != nullptr) ? g_real_sl_tagf(f, vp, tags, n, cmd)
                                       : sl::Result::eErrorFeatureFailedToLoad;
}


// slGetFeatureFunction：剥掉插件后 kFeatureDLSS_G 在真 interposer 里“未加载”，
//   游戏会拿到 null 从而判定 FG 不可用。这里把两个 DLSS-G 入口换成我们的实现
//   （= lock_frame 的 FakeSlDlssg / dummy SetOptions+GetState）。
extern "C" int mgpu_sl_fake_player_enabled();
using pfn_sl_pcl_marker = sl::Result (*)(sl::PCLMarker, const sl::FrameToken&);
sl::Result hk_sl_pcl_marker(sl::PCLMarker marker, const sl::FrameToken& f);
pfn_sl_pcl_marker g_real_sl_pcl_marker = nullptr;
// Reflex 插件的 slReflexSetMarker 与 slPCLSetMarker 同签名（OptiScaler Streamline_Hooks.cpp:1856-1868）。
using pfn_sl_reflex_marker = sl::Result (*)(sl::PCLMarker, const sl::FrameToken&);
sl::Result hk_sl_reflex_marker(sl::PCLMarker marker, const sl::FrameToken& f);
pfn_sl_reflex_marker g_real_sl_reflex_marker = nullptr;
sl::Result hk_sl_gff(sl::Feature feat, const char* name, void*& out_fn) {
    // PCL 帧边界：PBZ 通过 slGetFeatureFunction(feature=PCL, "slPCLSetMarker") 取函数指针
    // （OptiScaler hkslPCLSetMarker / lock_frame hk_get_func）。拿到真函数后换成我们的 thunk。
    if (feat == sl::kFeaturePCL && name != nullptr && std::strcmp(name, "slPCLSetMarker") == 0) {
        void* real = nullptr;
        const sl::Result gff = (g_real_sl_gff != nullptr) ? g_real_sl_gff(feat, name, real)
                                                          : sl::Result::eErrorFeatureMissing;
        if (gff == sl::Result::eOk && real != nullptr) {
            // 防自递归：某些 interposer 会把已 hook 的导出地址当插件函数返回。
            if (real != reinterpret_cast<void*>(&hk_sl_pcl_marker)) {
                g_real_sl_pcl_marker = reinterpret_cast<pfn_sl_pcl_marker>(real);
            }
            out_fn = reinterpret_cast<void*>(&hk_sl_pcl_marker);
            return sl::Result::eOk;
        }
        return gff;
    }
    // Reflex 插件的 slReflexSetMarker 也当 PCL 帧边界用（OptiScaler 在 FGInput==DLSSG 时同样接管）。
    if (feat == sl::kFeatureReflex && name != nullptr && std::strcmp(name, "slReflexSetMarker") == 0) {
        void* real = nullptr;
        const sl::Result gff = (g_real_sl_gff != nullptr) ? g_real_sl_gff(feat, name, real)
                                                          : sl::Result::eErrorFeatureMissing;
        if (gff == sl::Result::eOk && real != nullptr) {
            if (real != reinterpret_cast<void*>(&hk_sl_reflex_marker)) {
                g_real_sl_reflex_marker = reinterpret_cast<pfn_sl_reflex_marker>(real);
            }
            out_fn = reinterpret_cast<void*>(&hk_sl_reflex_marker);
            return sl::Result::eOk;
        }
        return gff;
    }
    if (feat == sl::kFeatureDLSS_G && name != nullptr) {
        if (void* d = mgpu_sl_dummy_feature_fn(name)) { out_fn = d; return sl::Result::eOk; }
        if (mgpu_sl_fake_player_enabled() && !load_plugin_mode()) {
            static int told_unk = 0;
            if (told_unk < 8) { ++told_unk;
                char ub[160];
                std::snprintf(ub, sizeof(ub), "sl: GetFeatureFunction(DLSS_G, [%s]) unknown -> eErrorFeatureMissing", name);
                mgpu::fg::fg_log(ub);
            }
            out_fn = nullptr;
            return sl::Result::eErrorFeatureMissing;
        }
    }
    return (g_real_sl_gff != nullptr) ? g_real_sl_gff(feat, name, out_fn)
                                      : sl::Result::eErrorFeatureMissing;
}


sl::Result hk_sl_supported(sl::Feature feat, const sl::AdapterInfo& info) {
    if (feat == sl::kFeatureDLSS_G) {
        // load_plugin 模式也始终报支持：菜单要有 FG 开关，UE 才会来问 slDLSSGSetOptions/GetState（走 fake）
        return sl::Result::eOk;
    }
    return (g_real_sl_supported != nullptr) ? g_real_sl_supported(feat, info)
                                            : sl::Result::eErrorFeatureMissing;
}
sl::Result hk_sl_loaded(sl::Feature feat, bool& loaded) {
    if (feat == sl::kFeatureDLSS_G) {
        if (load_plugin_mode() && g_real_sl_loaded != nullptr) {
            const sl::Result rr = g_real_sl_loaded(feat, loaded);
            if (rr == sl::Result::eOk) { return rr; }
        }
        loaded = true; return sl::Result::eOk;
    }
    return (g_real_sl_loaded != nullptr) ? g_real_sl_loaded(feat, loaded)
                                         : sl::Result::eErrorFeatureMissing;
}
sl::Result hk_sl_setloaded(sl::Feature feat, bool v) {
    if (feat == sl::kFeatureDLSS_G) {
        if (load_plugin_mode() && g_real_sl_setloaded != nullptr) { return g_real_sl_setloaded(feat, v); }
        return sl::Result::eOk;
    }
    return (g_real_sl_setloaded != nullptr) ? g_real_sl_setloaded(feat, v)
                                            : sl::Result::eErrorFeatureMissing;
}

extern "C" sl::Result mgpu_sl_fake_dlssg_set_options(const sl::ViewportHandle&, const sl::DLSSGOptions&);
extern "C" sl::Result mgpu_sl_fake_dlssg_get_state(const sl::ViewportHandle&, sl::DLSSGState&, const sl::DLSSGOptions*);
using pfn_dlssg_set = sl::Result (*)(const sl::ViewportHandle&, const sl::DLSSGOptions&);
using pfn_dlssg_get = sl::Result (*)(const sl::ViewportHandle&, sl::DLSSGState&, const sl::DLSSGOptions*);
pfn_dlssg_set g_real_dlssg_set = nullptr;
pfn_dlssg_get g_real_dlssg_get = nullptr;
sl::Result hk_dlssg_set(const sl::ViewportHandle& vp, const sl::DLSSGOptions& opt) {
    if (mgpu_sl_fake_player_enabled()) { return mgpu_sl_fake_dlssg_set_options(vp, opt); }
    return (g_real_dlssg_set != nullptr) ? g_real_dlssg_set(vp, opt) : sl::Result::eOk;
}
sl::Result hk_dlssg_get(const sl::ViewportHandle& vp, sl::DLSSGState& st, const sl::DLSSGOptions* opt) {
    if (mgpu_sl_fake_player_enabled()) { return mgpu_sl_fake_dlssg_get_state(vp, st, opt); }
    return (g_real_dlssg_get != nullptr) ? g_real_dlssg_get(vp, st, opt) : sl::Result::eErrorFeatureMissing;
}

sl::Result hk_sl_constants(const sl::Constants& c, const sl::FrameToken& f,
                           const sl::ViewportHandle& vp) {
    mgpu_sl_on_constants(&c, static_cast<unsigned>(f));
    return (g_real_sl_constants != nullptr) ? g_real_sl_constants(c, f, vp)
                                            : sl::Result::eOk;
}

// 剥掉 DLSS-G 插件后补齐 OptiScaler 的四个回答 + Evaluate/PCL 采集
// （OptiScaler Streamline_Hooks.cpp:371-407 / 677-726 / 1870-1948；lock_frame 同形）：
//   slGetFeatureRequirements(DLSS_G) -> eOk；slGetFeatureVersion(DLSS_G) -> SL/NGX 版本；
//   slAllocateResources/slFreeResources(DLSS_G) -> eOk（无副作用）；
//   slEvaluateFeature(DLSS_G, inputs=ResourceTag...) -> 采 inputs 里的 tag 再转发；
//   slPCLSetMarker -> ePresentStart 关闭 staged 帧再转发。
using pfn_sl_requirements = sl::Result (*)(sl::Feature, sl::FeatureRequirements&);
using pfn_sl_version      = sl::Result (*)(sl::Feature, sl::FeatureVersion&);
using pfn_sl_alloc        = sl::Result (*)(sl::CommandBuffer*, sl::Feature, const sl::ViewportHandle&);
using pfn_sl_free         = sl::Result (*)(sl::Feature, const sl::ViewportHandle&);
using pfn_sl_eval         = sl::Result (*)(sl::Feature, const sl::FrameToken&,
                                           const sl::BaseStructure**, uint32_t, sl::CommandBuffer*);
pfn_sl_requirements g_real_sl_requirements = nullptr;
pfn_sl_version      g_real_sl_version      = nullptr;
pfn_sl_alloc        g_real_sl_alloc        = nullptr;
pfn_sl_free         g_real_sl_free         = nullptr;
pfn_sl_eval         g_real_sl_eval         = nullptr;

sl::Result hk_sl_requirements(sl::Feature feat, sl::FeatureRequirements& req) {
    if (feat == sl::kFeatureDLSS_G) {
        if (load_plugin_mode() && g_real_sl_requirements != nullptr) { return g_real_sl_requirements(feat, req); }
        return sl::Result::eOk;
    }
    return (g_real_sl_requirements != nullptr) ? g_real_sl_requirements(feat, req)
                                               : sl::Result::eErrorFeatureMissing;
}
sl::Result hk_sl_version(sl::Feature feat, sl::FeatureVersion& ver) {
    if (feat == sl::kFeatureDLSS_G) {
        if (load_plugin_mode() && g_real_sl_version != nullptr) { return g_real_sl_version(feat, ver); }
        ver.versionSL  = { 2, 11, 1 };
        ver.versionNGX = { 4, 2, 0 };
        return sl::Result::eOk;
    }
    return (g_real_sl_version != nullptr) ? g_real_sl_version(feat, ver)
                                          : sl::Result::eErrorFeatureMissing;
}
sl::Result hk_sl_alloc(sl::CommandBuffer* cmd, sl::Feature feat, const sl::ViewportHandle& vp) {
    if (feat == sl::kFeatureDLSS_G) {
        if (load_plugin_mode() && g_real_sl_alloc != nullptr) { return g_real_sl_alloc(cmd, feat, vp); }
        return sl::Result::eOk;
    }
    return (g_real_sl_alloc != nullptr) ? g_real_sl_alloc(cmd, feat, vp)
                                        : sl::Result::eErrorFeatureMissing;
}
sl::Result hk_sl_free(sl::Feature feat, const sl::ViewportHandle& vp) {
    if (feat == sl::kFeatureDLSS_G) {
        if (load_plugin_mode() && g_real_sl_free != nullptr) { return g_real_sl_free(feat, vp); }
        return sl::Result::eOk;
    }
    return (g_real_sl_free != nullptr) ? g_real_sl_free(feat, vp)
                                       : sl::Result::eErrorFeatureMissing;
}
sl::Result hk_sl_eval(sl::Feature feat, const sl::FrameToken& f,
                      const sl::BaseStructure** inputs, uint32_t n, sl::CommandBuffer* cmd) {
    if (feat == sl::kFeatureDLSS_G && inputs != nullptr && n > 0u) {
        mgpu_sl_harvest_inputs(reinterpret_cast<const void* const*>(inputs), n, cmd,
                               static_cast<unsigned>(f));
    }
    return (g_real_sl_eval != nullptr) ? g_real_sl_eval(feat, f, inputs, n, cmd)
                                       : sl::Result::eOk;
}
sl::Result hk_sl_pcl_marker(sl::PCLMarker marker, const sl::FrameToken& f) {
    mgpu_sl_on_pcl_marker(static_cast<int>(marker), static_cast<unsigned>(f));
    if (g_real_sl_pcl_marker != nullptr && g_real_sl_pcl_marker != &hk_sl_pcl_marker) {
        return g_real_sl_pcl_marker(marker, f);
    }
    return sl::Result::eOk;
}
sl::Result hk_sl_reflex_marker(sl::PCLMarker marker, const sl::FrameToken& f) {
    mgpu_sl_on_pcl_marker(static_cast<int>(marker), static_cast<unsigned>(f));
    if (g_real_sl_reflex_marker != nullptr && g_real_sl_reflex_marker != &hk_sl_reflex_marker) {
        return g_real_sl_reflex_marker(marker, f);
    }
    return sl::Result::eOk;
}

// sl.interposer 文件版本（动态取 version.dll，避免链接依赖）。OptiScaler Streamline_Hooks.cpp:2247-2265
// 先读版本：major>=2 钩 SL2 导出，major==1 是 SL1 ABI（slSetTag 4 参 / slSetConstants 3 参，
// 与 SL2 参数个数不同）——绝不能拿 SL2 钩子去钩 SL1 导出。
int interposer_major_version(HMODULE m) {
    wchar_t path[MAX_PATH]{};
    if (GetModuleFileNameW(m, path, MAX_PATH) == 0) { return 0; }
    HMODULE ver = LoadLibraryW(L"version.dll");
    if (ver == nullptr) { return 0; }
    using FnSize = DWORD (APIENTRY*)(LPCWSTR, LPDWORD);
    using FnGet = BOOL (APIENTRY*)(LPCWSTR, DWORD, DWORD, LPVOID);
    using FnQuery = BOOL (APIENTRY*)(LPCVOID, LPCWSTR, LPVOID*, PUINT);
    auto fn_size = reinterpret_cast<FnSize>(reinterpret_cast<void*>(
        GetProcAddress(ver, "GetFileVersionInfoSizeW")));
    auto fn_get = reinterpret_cast<FnGet>(reinterpret_cast<void*>(
        GetProcAddress(ver, "GetFileVersionInfoW")));
    auto fn_query = reinterpret_cast<FnQuery>(reinterpret_cast<void*>(
        GetProcAddress(ver, "VerQueryValueW")));
    int major = 0;
    if (fn_size != nullptr && fn_get != nullptr && fn_query != nullptr) {
        DWORD dummy = 0;
        const DWORD sz = fn_size(path, &dummy);
        if (sz != 0) {
            std::vector<unsigned char> buf(sz);
            if (fn_get(path, 0, sz, buf.data())) {
                // VS_FIXEDFILEINFO（13 个 DWORD）
                struct FixedFileInfo {
                    DWORD sig, struc, fileMS, fileLS, prodMS, prodLS;
                    DWORD flagsMask, flags, os, type, sub, dateMS, dateLS;
                };
                void* p = nullptr;
                UINT len = 0;
                if (fn_query(buf.data(), L"\\", &p, &len) && p != nullptr &&
                    len >= sizeof(FixedFileInfo)) {
                    auto* ffi = reinterpret_cast<const FixedFileInfo*>(p);
                    if (ffi->sig == 0xFEEF04BDu) { major = static_cast<int>(HIWORD(ffi->fileMS)); }
                }
            }
        }
    }
    FreeLibrary(ver);
    return major;
}

void hook_interposer(HMODULE m) {
    if (m == nullptr || g_interposer == m) { return; }
    {
        const int sl_major = interposer_major_version(m);
        const bool has_sl2_export = (GetProcAddress(m, "slSetTagForFrame") != nullptr);
        if (sl_major == 1 || (sl_major == 0 && !has_sl2_export)) {
            g_interposer = m;   // 不再重试
            char sb[192];
            std::snprintf(sb, sizeof(sb),
                          "sl.interposer v%d detected (SL1 ABI) - SL2 hooks NOT installed "
                          "(unsupported: sl1:: signatures differ)", (sl_major != 0) ? sl_major : 1);
            mgpu::fg::fg_log(sb);
            return;
        }
    }
    int ok = 0;
    if (void* a = reinterpret_cast<void*>(GetProcAddress(m, "slInit"))) {
        if (MH_CreateHook(a, reinterpret_cast<void*>(&hk_sl_init),
                          reinterpret_cast<void**>(&g_real_sl_init)) == MH_OK &&
            MH_EnableHook(a) == MH_OK) { ++ok; }
    }
    if (void* a = reinterpret_cast<void*>(GetProcAddress(m, "slSetTag"))) {
        if (MH_CreateHook(a, reinterpret_cast<void*>(&hk_sl_tag),
                          reinterpret_cast<void**>(&g_real_sl_tag)) == MH_OK &&
            MH_EnableHook(a) == MH_OK) { ++ok; }
    }
    if (void* a = reinterpret_cast<void*>(GetProcAddress(m, "slSetTagForFrame"))) {
        if (MH_CreateHook(a, reinterpret_cast<void*>(&hk_sl_tagf),
                          reinterpret_cast<void**>(&g_real_sl_tagf)) == MH_OK &&
            MH_EnableHook(a) == MH_OK) { ++ok; }
    }
    if (void* a = reinterpret_cast<void*>(GetProcAddress(m, "slGetFeatureFunction"))) {
        if (MH_CreateHook(a, reinterpret_cast<void*>(&hk_sl_gff),
                          reinterpret_cast<void**>(&g_real_sl_gff)) == MH_OK &&
            MH_EnableHook(a) == MH_OK) { ++ok; }
    }
    if (void* a = reinterpret_cast<void*>(GetProcAddress(m, "slIsFeatureSupported"))) {
        if (MH_CreateHook(a, reinterpret_cast<void*>(&hk_sl_supported),
                          reinterpret_cast<void**>(&g_real_sl_supported)) == MH_OK &&
            MH_EnableHook(a) == MH_OK) { ++ok; }
    }
    if (void* a = reinterpret_cast<void*>(GetProcAddress(m, "slIsFeatureLoaded"))) {
        if (MH_CreateHook(a, reinterpret_cast<void*>(&hk_sl_loaded),
                          reinterpret_cast<void**>(&g_real_sl_loaded)) == MH_OK &&
            MH_EnableHook(a) == MH_OK) { ++ok; }
    }
    if (void* a = reinterpret_cast<void*>(GetProcAddress(m, "slSetFeatureLoaded"))) {
        if (MH_CreateHook(a, reinterpret_cast<void*>(&hk_sl_setloaded),
                          reinterpret_cast<void**>(&g_real_sl_setloaded)) == MH_OK &&
            MH_EnableHook(a) == MH_OK) { ++ok; }
    }
    if (void* a = reinterpret_cast<void*>(GetProcAddress(m, "slSetConstants"))) {
        if (MH_CreateHook(a, reinterpret_cast<void*>(&hk_sl_constants),
                          reinterpret_cast<void**>(&g_real_sl_constants)) == MH_OK &&
            MH_EnableHook(a) == MH_OK) { ++ok; }
    }
    if (void* a = reinterpret_cast<void*>(GetProcAddress(m, "slDLSSGSetOptions"))) {
        if (MH_CreateHook(a, reinterpret_cast<void*>(&hk_dlssg_set),
                          reinterpret_cast<void**>(&g_real_dlssg_set)) == MH_OK &&
            MH_EnableHook(a) == MH_OK) { ++ok; }
    }
    if (void* a = reinterpret_cast<void*>(GetProcAddress(m, "slDLSSGGetState"))) {
        if (MH_CreateHook(a, reinterpret_cast<void*>(&hk_dlssg_get),
                          reinterpret_cast<void**>(&g_real_dlssg_get)) == MH_OK &&
            MH_EnableHook(a) == MH_OK) { ++ok; }
    }
    if (void* a = reinterpret_cast<void*>(GetProcAddress(m, "slGetFeatureRequirements"))) {
        if (MH_CreateHook(a, reinterpret_cast<void*>(&hk_sl_requirements),
                          reinterpret_cast<void**>(&g_real_sl_requirements)) == MH_OK &&
            MH_EnableHook(a) == MH_OK) { ++ok; }
    }
    if (void* a = reinterpret_cast<void*>(GetProcAddress(m, "slGetFeatureVersion"))) {
        if (MH_CreateHook(a, reinterpret_cast<void*>(&hk_sl_version),
                          reinterpret_cast<void**>(&g_real_sl_version)) == MH_OK &&
            MH_EnableHook(a) == MH_OK) { ++ok; }
    }
    if (void* a = reinterpret_cast<void*>(GetProcAddress(m, "slAllocateResources"))) {
        if (MH_CreateHook(a, reinterpret_cast<void*>(&hk_sl_alloc),
                          reinterpret_cast<void**>(&g_real_sl_alloc)) == MH_OK &&
            MH_EnableHook(a) == MH_OK) { ++ok; }
    }
    if (void* a = reinterpret_cast<void*>(GetProcAddress(m, "slFreeResources"))) {
        if (MH_CreateHook(a, reinterpret_cast<void*>(&hk_sl_free),
                          reinterpret_cast<void**>(&g_real_sl_free)) == MH_OK &&
            MH_EnableHook(a) == MH_OK) { ++ok; }
    }
    if (void* a = reinterpret_cast<void*>(GetProcAddress(m, "slEvaluateFeature"))) {
        if (MH_CreateHook(a, reinterpret_cast<void*>(&hk_sl_eval),
                          reinterpret_cast<void**>(&g_real_sl_eval)) == MH_OK &&
            MH_EnableHook(a) == MH_OK) { ++ok; }
    }
    if (void* a = reinterpret_cast<void*>(GetProcAddress(m, "slPCLSetMarker"))) {
        if (MH_CreateHook(a, reinterpret_cast<void*>(&hk_sl_pcl_marker),
                          reinterpret_cast<void**>(&g_real_sl_pcl_marker)) == MH_OK &&
            MH_EnableHook(a) == MH_OK) { ++ok; }
    }
    if (void* a = reinterpret_cast<void*>(GetProcAddress(m, "slReflexSetMarker"))) {
        if (MH_CreateHook(a, reinterpret_cast<void*>(&hk_sl_reflex_marker),
                          reinterpret_cast<void**>(&g_real_sl_reflex_marker)) == MH_OK &&
            MH_EnableHook(a) == MH_OK) { ++ok; }
    }
    g_interposer = m;
    char b[160];
    std::snprintf(b, sizeof(b),
                  "sl.interposer hooked: %d/16 exports (slInit/Tag/TagForFrame/Constants/Feature*/Evaluate/PCL/Alloc/Free)", ok);
    mgpu::fg::fg_log(b);
}

// 把 sl.interposer.dll 也纳入“模块加载即接入”的扫描（见 hook_sl_plugin 的调用点）。
void hook_module(HMODULE m) {
    if (m == nullptr) { return; }
    wchar_t path[MAX_PATH]{};
    if (GetModuleFileNameW(m, path, MAX_PATH) == 0) { return; }
    const wchar_t* base = wcsrchr(path, L'\\');
    base = (base != nullptr) ? base + 1 : path;
    if (_wcsicmp(base, L"sl.interposer.dll") == 0) { hook_interposer(m); return; }
    // ★ Step 0（docs/rewrite/70）：nvapi 模块加载后立刻装 Reflex 观测钩子。
    if (_wcsicmp(base, L"nvapi64.dll") == 0 || _wcsicmp(base, L"nvapi.dll") == 0) {
        (void)MgpuReflexHookInstall();
        return;
    }
    hook_sl_plugin(m);
}

}  // namespace

bool install() {
    if (g_installed) { return true; }
    // 2026-12-25 二分开关：MGPU_SL_ARCH=0 不装 sl_arch（插件/模块钩子全不装）
    if (mgpu::shimini::cfg_flag("MGPU_SL_ARCH", 1) == 0) { g_installed = true; return true; }
    MH_STATUS mi = MH_Initialize();
    if (mi != MH_OK && mi != MH_ERROR_ALREADY_INITIALIZED) { return false; }

    HMODULE ntdll = GetModuleHandleW(L"ntdll.dll");
    bool hooked = false;
    if (ntdll != nullptr) {
        void* addr = reinterpret_cast<void*>(GetProcAddress(ntdll, "LdrLoadDll"));
        if (addr != nullptr && MH_CreateHook(addr, reinterpret_cast<void*>(&hook_ldr),
                                             reinterpret_cast<void**>(&g_real_ldr)) == MH_OK &&
            MH_EnableHook(addr) == MH_OK) {
            hooked = true;
        }
    }
    scan_existing();
    // ★ Step 0（docs/rewrite/70）：Reflex 观测钩子（env MGPU_REFLEX_LOG，默认关）。
    //   nvapi 若尚未加载，本调用只是登记开关；后续由 hook_module 在 nvapi 加载时重试。
    (void)MgpuReflexHookInstall();
    g_installed = true;
    return hooked;
}

}  // namespace sl_arch

// 供 producer 使用的一站式入口。
extern "C" bool MgpuSlArchInstall(void) {
    return mgpu::fg::sl_arch::install();
}

}  // namespace mgpu::fg
#endif  // _WIN32
