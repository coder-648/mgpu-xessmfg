// ============================================================================
//  mgpu_xessmfg / src / runtime / producer_loader_win.cpp   （Windows 专用）
//
//  P1-2：fakerFG 加载 xess_mfg_producer.dll（12.6 方案 A）
//    · 先按“本 DLL 同目录”找，再退回系统搜索路径；
//    · 版本/表大小/必需函数指针全部校验后才 start；
//    · start 把 fg_api_table() 交给 producer —— 之后 producer 直接订阅记录；
//    · 日志（fakerFG.log）：`producer api vX loaded` / 失败原因。
//
//  回退：MGPU_LEGACY_MVRING=1 时不加载 producer，退回 fakerFG 内 MvDepthRing 路径。
// ============================================================================
#ifdef _WIN32
#ifndef NOMINMAX
#define NOMINMAX
#endif
#include <windows.h>
#include <cstdarg>
#include <cstdint>
#include <cstdio>
#include <cstdlib>
#include <cwchar>

#include "mgpu/runtime/fg_api.h"
#include "mgpu/runtime/fg_governor.h"
#include "mgpu/runtime/producer_loader.h"
#include "mgpu_contract/mgpu_producer_api.h"

#ifndef MGPU_LEGACY_MVRING
#define MGPU_LEGACY_MVRING 0
#endif

namespace mgpu::fg {
namespace {

// 本模块内的一个字节：只用它的地址当模块锚点（函数指针 → LPCWSTR 在
// MSVC /permissive- 下不保证可移植）。
const char kModuleAnchor = 0;

// 取模块目录（本 TU 所在的 fakerFG.dll）。
bool module_dir(wchar_t* out, size_t cap) {
    if (out == nullptr || cap == 0) { return false; }
    out[0] = L'\0';
    HMODULE self = nullptr;
    if (GetModuleHandleExW(GET_MODULE_HANDLE_EX_FLAG_FROM_ADDRESS |
                               GET_MODULE_HANDLE_EX_FLAG_UNCHANGED_REFCOUNT,
                           reinterpret_cast<LPCWSTR>(&kModuleAnchor), &self) == FALSE ||
        self == nullptr) {
        return false;
    }
    wchar_t path[MAX_PATH]{};
    if (GetModuleFileNameW(self, path, MAX_PATH) == 0) { return false; }
    wchar_t* slash = wcsrchr(path, L'\\');
    if (slash == nullptr) { return false; }
    slash[1] = L'\0';
    const size_t n = wcslen(path);
    if (n + 1 > cap) { return false; }
    wmemcpy(out, path, n + 1);
    return true;
}

void logf(const char* fmt, ...) {
    char buf[256];
    va_list ap;
    va_start(ap, fmt);
    vsnprintf(buf, sizeof(buf), fmt, ap);
    va_end(ap);
    fg_log(buf);
}

}  // namespace

bool ProducerLoader::ensure_loaded() {
    if (started_) { return true; }
    // ★ 2026-12-27（PRAGMATA 调试开关）：MGPU_NO_PRODUCER=1 不加载 producer（只用于二分崩溃）。
    if (const char* np = std::getenv("MGPU_NO_PRODUCER"); np != nullptr && np[0] == '1') {
        return false;
    }
    const uint64_t now = static_cast<uint64_t>(GetTickCount64());
    if (attempted_ && now < next_attempt_ms_) { return false; }
    attempted_ = true;
    next_attempt_ms_ = now + 2000ull;   // ★ 失败冷却；成功则 started_=true 直接返回

#if MGPU_LEGACY_MVRING
    fg_log("producer: legacy MvRing mode (MGPU_LEGACY_MVRING=1), xm producer not loaded");
    return false;
#else
    wchar_t dir[MAX_PATH]{};
    wchar_t path[MAX_PATH]{};
    HMODULE dll = nullptr;
    const char* origin = "search path";
    if (module_dir(dir, MAX_PATH)) {
        _snwprintf_s(path, MAX_PATH, _TRUNCATE, L"%s%s", dir, MGPU_PRODUCER_DLL_NAME);
        dll = LoadLibraryW(path);
        origin = "module dir";
    }
    if (dll == nullptr) {
        dll = LoadLibraryW(MGPU_PRODUCER_DLL_NAME);
    }
    if (dll == nullptr) {
        logf("producer: LoadLibrary(%ls) failed, GetLastError=%lu",
             MGPU_PRODUCER_DLL_NAME, static_cast<unsigned long>(GetLastError()));
        return false;
    }

    auto get_api = reinterpret_cast<MgpuProducerGetApiFn>(
        reinterpret_cast<void*>(GetProcAddress(dll, MGPU_PRODUCER_API_EXPORT)));
    if (get_api == nullptr) {
        fg_log("producer: export MgpuProducerGetApi missing");
        FreeLibrary(dll);
        return false;
    }

    MgpuProducerApi* api = get_api(MGPU_PRODUCER_VERSION, MGPU_PRODUCER_VERSION);
    if (api == nullptr || api->version != MGPU_PRODUCER_VERSION ||
        api->size < sizeof(MgpuProducerApi) || api->start == nullptr ||
        api->present == nullptr) {
        logf("producer: ABI mismatch (want v%u size>=%u)",
             static_cast<unsigned>(MGPU_PRODUCER_VERSION),
             static_cast<unsigned>(sizeof(MgpuProducerApi)));
        FreeLibrary(dll);
        return false;
    }

    // ★ 2026-12-23（76）：FgGovernor 在 producer 加载时就位（FgLink/游戏会话登记）
    fg_governor_init();
    // ★ 2026-12-24（P1-9 多别名 fakerFG）：同一游戏进程里 dxgi.dll / nvngx_dlssg.dll / fakerFG.dll
    //   各自有一份静态 ProducerLoader；若都走 api->start 会重复订阅/初始化 producer。用 per-pid 命名
    //   mutex 选一个 owner 调 api->start；其它别名只 attach 已加载模块的 api 表（仍可 present/调用）。
    bool already = false;
    if (start_mu_ == nullptr) {
        wchar_t mn[96]{};
        _snwprintf_s(mn, 96, _TRUNCATE, L"Local\\mgpu_producer_start_%lu",
                     static_cast<unsigned long>(GetCurrentProcessId()));
        HANDLE h = CreateMutexW(nullptr, FALSE, mn);
        start_mu_ = h;
        if (h != nullptr) {
            already = (GetLastError() == ERROR_ALREADY_EXISTS);
            start_owner_ = !already;
        } else {
            start_owner_ = true;   // 创建失败不阻塞，退回原行为
        }
    } else {
        already = !start_owner_;
    }
    if (!already) {
        const int rc = api->start(fg_api_table());
        if (rc != 0) {
            logf("producer: api_start failed rc=%d", rc);
            if (api->shutdown != nullptr) { api->shutdown(); }
            FreeLibrary(dll);
            return false;
        }
    } else {
        logf("producer: another fakerFG alias already started producer -> attach only");
    }

    dll_ = dll;
    api_ = api;
    // ★ 2026-12-22：可选 post-present 导出（不升 ABI 版本；老 producer 无此符号 → 空操作）
    post_fn_ = reinterpret_cast<void*>(GetProcAddress(dll, "MgpuProducerPostPresent"));
    version_ = api->version;
    started_ = true;
    logf("producer api v%u loaded (from %s, fg api v%u, %s)",
         static_cast<unsigned>(version_), origin,
         static_cast<unsigned>(MGPU_FG_API_VERSION),
         already ? "attached" : "owner");
    return true;
#endif
}

void ProducerLoader::present(void* queue) {
    fg_governor_tick();
    auto* api = static_cast<MgpuProducerApi*>(api_);
    if (api != nullptr && api->present != nullptr) {
        api->present(queue != nullptr ? queue : queue_);
    }
}

// ★ v7：Present 前在最终后缓冲盖 marker（dxgi_hook_win.cpp 的 Present 钩子调用）。
void ProducerLoader::present_marker(void* swapchain) {
    auto* api = static_cast<MgpuProducerApi*>(api_);
    if (api != nullptr && api->version >= 7u && api->present_marker != nullptr &&
        swapchain != nullptr) {
        api->present_marker(queue_, swapchain);
    }
}

// ★ 2026-12-22：真实 Present 返回后通知 producer（stream 颜色后置异步执行）。
void ProducerLoader::post_present(void* swapchain) {
    if (post_fn_ == nullptr) { return; }
    using PostFn = void (*)(void*);
    auto fn = reinterpret_cast<PostFn>(post_fn_);
    fn(swapchain);
}

void ProducerLoader::capture_queue(void* queue) {
    if (queue == nullptr || queue == queue_) { return; }
    // 只捕获一次：标题通常只建一条 present 队列；后续实例（多窗口）沿用第一条。
    if (queue_ != nullptr) { return; }
    queue_ = queue;
    static_cast<IUnknown*>(queue_)->AddRef();
    fg_log("producer: present queue captured (frame fence source)");
}

void ProducerLoader::set_game_fg(int enabled) {
    // ★ 2026-12-23（76）：FgGovernor 是游戏态权威（写 FgLink），再转给 producer 做 quiet/兼容。
    fg_governor_set_options(enabled);
    auto* api = static_cast<MgpuProducerApi*>(api_);
    if (api != nullptr && api->version >= 5u && api->set_game_fg != nullptr) {
        api->set_game_fg(enabled);
    }
}

void ProducerLoader::frame_begin(void* queue) {
    auto* api = static_cast<MgpuProducerApi*>(api_);
    if (api != nullptr && api->version >= 6u && api->frame_begin != nullptr) {
        api->frame_begin(queue);
    }
}

void ProducerLoader::shutdown() {
    auto* api = static_cast<MgpuProducerApi*>(api_);
    // 只有启动 owner 才 shutdown 共享 producer（attach 别名不能把 owner 的 producer 关掉）
    if (api != nullptr && api->shutdown != nullptr && start_owner_) { api->shutdown(); }
    api_ = nullptr;
    post_fn_ = nullptr;
    started_ = false;
    attempted_ = false;
    next_attempt_ms_ = 0;
    version_ = 0;
    if (queue_ != nullptr) { static_cast<IUnknown*>(queue_)->Release(); queue_ = nullptr; }
    if (dll_ != nullptr) { FreeLibrary(static_cast<HMODULE>(dll_)); dll_ = nullptr; }
    if (start_mu_ != nullptr) { CloseHandle(static_cast<HANDLE>(start_mu_)); start_mu_ = nullptr; }
    start_owner_ = false;
}

const char* ProducerLoader::state() const {
#if MGPU_LEGACY_MVRING
    return "legacy";
#else
    if (started_) { return "loaded"; }
    return attempted_ ? "failed" : "not_loaded";
#endif
}

ProducerLoader& producer_loader() {
    static ProducerLoader loader;
    return loader;
}

}  // namespace mgpu::fg

// dxgi_hook_win.cpp：交换链创建时的 pDevice（D3D12 = ID3D12CommandQueue）。
extern "C" void mgpu_capture_present_queue(void* queue) {
    mgpu::fg::producer_loader().capture_queue(queue);
}

// sl_proxy_win.cpp（P2-7）：游戏侧 FG 门控 -> producer -> DfSync.fg_enabled。
extern "C" void mgpu_producer_set_game_fg(int enabled) {
    mgpu::fg::producer_loader().set_game_fg(enabled);
}
#endif  // _WIN32
