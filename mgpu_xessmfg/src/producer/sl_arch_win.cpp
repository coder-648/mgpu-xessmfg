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
#include <cstdio>
#include <cstdlib>
#include "mgpu/runtime/fg_api.h"
#include "sl.param/parameters.h"

namespace mgpu::fg {
namespace sl_arch {

namespace {

constexpr int kMaxPlugins = 8;
constexpr uint32_t kMaxGpus = 8;
constexpr uint32_t kNvArchMax = 0xFFFFFFFFu;   // OptiScaler spoofArch(): maxArch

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
template <int N>
bool sl_on_plugin_load(sl::param::IParameters* params, const char* loader_json,
                       const char** plugin_json) {
    SlSystemCaps* caps = nullptr;
    if (params != nullptr) {
        (void)sl::param::getPointerParam(params, sl::param::common::kSystemCaps, &caps, true);
    }
    uint32_t saved[kMaxGpus]{};
    bool spoofed = false;
    if (caps != nullptr && g_plugins[N].kind == 2) {
        const uint32_t count = (caps->gpuCount < kMaxGpus) ? caps->gpuCount : kMaxGpus;
        for (uint32_t i = 0; i < count; ++i) {
            saved[i] = caps->adapters[i].architecture;
            caps->adapters[i].architecture = kNvArchMax;
        }
        spoofed = (count > 0);
    }

    const bool ok = (g_plugins[N].on_load != nullptr)
                        ? g_plugins[N].on_load(params, loader_json, plugin_json)
                        : true;

    if (spoofed) {
        const uint32_t count = (caps->gpuCount < kMaxGpus) ? caps->gpuCount : kMaxGpus;
        for (uint32_t i = 0; i < count; ++i) { caps->adapters[i].architecture = saved[i]; }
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

// sl_proxy_win.cpp（同 DLL）：把一批 SL tag 交给 tag lane。
extern "C" void mgpu_sl_lane_capture(const void* tags, unsigned n, void* cmd);
// sl_proxy_win.cpp（同 DLL）：fake SL player 的 DLSS-G 函数表。
extern "C" void* mgpu_sl_dummy_feature_fn(const char* name);
// sl_proxy_win.cpp（同 DLL）：常数块落地（jitter / mvecScale / 相机块）。
extern "C" void mgpu_sl_on_constants(const void* values);

bool strip_dlssg() {
    static const bool v = [] {
        const char* e = std::getenv("MGPU_STRIP_DLSSG");
        return !(e != nullptr && e[0] == '0');
    }();
    return v;
}

sl::Result hk_sl_init(const sl::Preferences& p, uint64_t v) {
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
    mgpu_sl_lane_capture(tags, n, cmd);
    return (g_real_sl_tag != nullptr) ? g_real_sl_tag(vp, tags, n, cmd)
                                      : sl::Result::eErrorFeatureFailedToLoad;
}

sl::Result hk_sl_tagf(const sl::FrameToken& f, const sl::ViewportHandle& vp,
                      const sl::ResourceTag* tags, uint32_t n, sl::CommandBuffer* cmd) {
    mgpu_sl_lane_capture(tags, n, cmd);
    return (g_real_sl_tagf != nullptr) ? g_real_sl_tagf(f, vp, tags, n, cmd)
                                       : sl::Result::eErrorFeatureFailedToLoad;
}


// slGetFeatureFunction：剥掉插件后 kFeatureDLSS_G 在真 interposer 里“未加载”，
//   游戏会拿到 null 从而判定 FG 不可用。这里把两个 DLSS-G 入口换成我们的实现
//   （= lock_frame 的 FakeSlDlssg / dummy SetOptions+GetState）。
extern "C" int mgpu_sl_fake_player_enabled();
sl::Result hk_sl_gff(sl::Feature feat, const char* name, void*& out_fn) {
    if (feat == sl::kFeatureDLSS_G && name != nullptr) {
        if (void* d = mgpu_sl_dummy_feature_fn(name)) { out_fn = d; return sl::Result::eOk; }
        if (mgpu_sl_fake_player_enabled()) {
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
    if (feat == sl::kFeatureDLSS_G) { return sl::Result::eOk; }   // 菜单必须有 FG 选项
    return (g_real_sl_supported != nullptr) ? g_real_sl_supported(feat, info)
                                            : sl::Result::eErrorFeatureMissing;
}
sl::Result hk_sl_loaded(sl::Feature feat, bool& loaded) {
    if (feat == sl::kFeatureDLSS_G) { loaded = true; return sl::Result::eOk; }
    return (g_real_sl_loaded != nullptr) ? g_real_sl_loaded(feat, loaded)
                                         : sl::Result::eErrorFeatureMissing;
}
sl::Result hk_sl_setloaded(sl::Feature feat, bool v) {
    if (feat == sl::kFeatureDLSS_G) { return sl::Result::eOk; }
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
    mgpu_sl_on_constants(&c);
    return (g_real_sl_constants != nullptr) ? g_real_sl_constants(c, f, vp)
                                            : sl::Result::eOk;
}

void hook_interposer(HMODULE m) {
    if (m == nullptr || g_interposer == m) { return; }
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
    g_interposer = m;
    char b[160];
    std::snprintf(b, sizeof(b),
                  "sl.interposer hooked: %d/8 exports (slInit/slSetTag/slSetTagForFrame/slGetFeatureFunction/IsFeature*/slSetConstants)", ok);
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
    hook_sl_plugin(m);
}

}  // namespace

bool install() {
    if (g_installed) { return true; }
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
