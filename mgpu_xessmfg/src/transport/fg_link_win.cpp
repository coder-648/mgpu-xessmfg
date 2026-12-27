// ============================================================================
//  mgpu_xessmfg / src / transport / fg_link_win.cpp
//  ★ 2026-12-23：FgLink 共享映射的创建/打开（fakerFG / producer DLL / console supervisor /
//  worker 各自一份视图；共享内存本身是同一块）。
// ============================================================================
#ifdef _WIN32
#ifndef NOMINMAX
#define NOMINMAX
#endif
#include <windows.h>
#include <string>
#include <cstdlib>
#include "mgpu/transport/fg_link.h"

namespace mgpu::fg {

namespace {
HANDLE  g_map = nullptr;
FgLink* g_view = nullptr;
HANDLE  g_stop_ev = nullptr;
}

uint32_t fg_link_tick_ms() {
    return static_cast<uint32_t>(GetTickCount64() & 0xFFFFFFFFull);
}

const wchar_t* fg_link_name() {
    static const std::wstring s_name = [] {
        const wchar_t* e = _wgetenv(L"MGPU_FG_LINK_NAME");
        return (e != nullptr && e[0] != L'\0') ? std::wstring(e) : std::wstring(kFgLinkName);
    }();
    return s_name.c_str();
}

FgLink* fg_link_open() {
    if (g_view != nullptr) { return g_view; }
    HANDLE h = CreateFileMappingW(INVALID_HANDLE_VALUE, nullptr, PAGE_READWRITE, 0,
                                  static_cast<DWORD>(sizeof(FgLink)), fg_link_name());
    if (h == nullptr) { return nullptr; }
    const bool existed = (GetLastError() == ERROR_ALREADY_EXISTS);
    void* v = MapViewOfFile(h, FILE_MAP_ALL_ACCESS, 0, 0, sizeof(FgLink));
    if (v == nullptr) { CloseHandle(h); return nullptr; }
    auto* p = static_cast<FgLink*>(v);
    // 并发创建保护：existed 但 magic 还没写完时等一小会儿再读，仍无效才重置。
    bool ok = existed && fg_link_valid(p);
    if (existed && !ok) {
        for (int i = 0; i < 20 && !ok; ++i) {
            Sleep(5);
            MemoryBarrier();
            ok = fg_link_valid(p);
        }
    }
    if (!ok) {
        // 全新（或旧/损坏）映射：初始化。user_enabled 默认 1（可由 env/UI 改）。
        ZeroMemory(p, sizeof(FgLink));
        p->magic = kFgLinkMagic;
        p->version = kFgLinkVersion;
        p->user_enabled = 1u;
        MemoryBarrier();
    }
    g_map = h;
    g_view = p;
    return g_view;
}

void fg_link_close_all() {
    if (g_view != nullptr) { UnmapViewOfFile(g_view); g_view = nullptr; }
    if (g_map != nullptr) { CloseHandle(g_map); g_map = nullptr; }
}

// ★ 2026-12-24（P1-11）：per-pid stop event（Local\mgpu_worker_stop_<pid>）。
static std::wstring stop_event_name(uint32_t pid) {
    wchar_t b[96]{};
    _snwprintf_s(b, 96, _TRUNCATE, L"Local\\mgpu_worker_stop_%u", pid);
    return std::wstring(b);
}
void fg_worker_stop_create(uint32_t pid) {
    if (pid == 0u || g_stop_ev != nullptr) { return; }
    g_stop_ev = CreateEventW(nullptr, TRUE, FALSE, stop_event_name(pid).c_str());
}
bool fg_worker_stop_requested() {
    return (g_stop_ev != nullptr) && (WaitForSingleObject(g_stop_ev, 0) == WAIT_OBJECT_0);
}
bool fg_worker_stop_signal(uint32_t pid) {
    if (pid == 0u) { return false; }
    HANDLE ev = OpenEventW(EVENT_MODIFY_STATE, FALSE, stop_event_name(pid).c_str());
    if (ev == nullptr) { return false; }
    const bool ok = (SetEvent(ev) != FALSE);
    CloseHandle(ev);
    return ok;
}

}  // namespace mgpu::fg
#endif  // _WIN32
