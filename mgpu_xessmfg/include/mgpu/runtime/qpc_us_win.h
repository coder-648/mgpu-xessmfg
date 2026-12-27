#pragma once
// ============================================================================
//  mgpu / runtime / qpc_us_win.h —— QPC 微秒（Windows 专用，头文件内联）
//
//  与 producer 的 `qpc_us_now()` / consumer 的 `qpc_us()` 同一时钟、同一单位
//  （QPC 是系统级的，跨进程直接可比）。只给 shim / dxgi_hook / reflex_hook
//  这类没有现成 helper 的 TU 用。
// ============================================================================
#ifdef _WIN32
#ifndef NOMINMAX
#define NOMINMAX
#endif
#include <windows.h>
#include <cstdint>

namespace mgpu::qpc {

inline uint64_t us_now() {
    static LARGE_INTEGER f{};
    if (f.QuadPart == 0) { (void)QueryPerformanceFrequency(&f); }
    LARGE_INTEGER n{};
    (void)QueryPerformanceCounter(&n);
    const uint64_t fq = static_cast<uint64_t>(f.QuadPart == 0 ? 1 : f.QuadPart);
    return static_cast<uint64_t>((static_cast<unsigned long long>(n.QuadPart) * 1000000ull) / fq);
}

}  // namespace mgpu::qpc
#endif  // _WIN32
