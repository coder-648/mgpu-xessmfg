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

// ntdll!LdrLoadDll：Streamline 用它加载插件；加载成功后登记、钩上。
NTSTATUS NTAPI hook_ldr(PWSTR search, PULONG flags, PUNICODE_STRING name, PHANDLE out) {
    const NTSTATUS st = (g_real_ldr != nullptr) ? g_real_ldr(search, flags, name, out) : static_cast<NTSTATUS>(0xC0000135);
    if (st == 0 && out != nullptr) { hook_sl_plugin(reinterpret_cast<HMODULE>(*out)); }
    return st;
}

// 启动时把**已经加载**的插件也钩上（catches 早于我们安装的模块）。
void scan_existing() {
    HMODULE mods[512]{};
    DWORD needed = 0;
    if (EnumProcessModules(GetCurrentProcess(), mods, sizeof(mods), &needed) == FALSE) { return; }
    const DWORD n = needed / sizeof(HMODULE);
    for (DWORD i = 0; i < n && i < 512; ++i) { hook_sl_plugin(mods[i]); }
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
