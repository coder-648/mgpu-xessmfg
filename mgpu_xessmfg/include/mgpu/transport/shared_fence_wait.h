// ============================================================================
//  mgpu_xessmfg / transport / shared_fence_wait.h
//
//  ★ 2026-12-19（借 lock_frame 060_frame_io.inc 的教训）：
//    跨卡 SHARED_CROSS_ADAPTER fence 在消费节点上 GetCompletedValue() 不可信
//    （lock_frame 同机实测返回 UINT64_MAX），用它判断槽是否就绪会变成空操作，
//    导致读到 producer 尚未写完的 MV/DP（鬼影/错位）。
//    这里统一改成：每次新建 event + SetEventOnCompletion(value) 来查/等完成；
//    事件不复用（超时后残留的注册会污染下一次检查）。
//  GPU 侧读槽前再用 queue->Wait(fence, value) 做顺序保证。
// ============================================================================
#pragma once
#ifdef _WIN32
#include <windows.h>
#include <d3d12.h>
#include <cstdint>
#include <cstdio>
#include <cstdlib>
#include <atomic>

namespace mgpu::fg {

inline bool shared_fence_debug_enabled() {
    static const bool on = [] {
        const char* e = std::getenv("MGPU_FENCE_DEBUG");
        return e != nullptr && e[0] == '1';
    }();
    return on;
}

// 非阻塞查询（value==0 或 fence 为空视为就绪，兼容旧“无 fence”路径）
inline bool shared_fence_completed(ID3D12Fence* f, uint64_t value) {
    if (f == nullptr || value == 0ull) { return true; }
    HANDLE ev = CreateEventW(nullptr, FALSE, FALSE, nullptr);
    bool done = false;
    if (ev != nullptr) {
        const HRESULT hr = f->SetEventOnCompletion(value, ev);
        if (SUCCEEDED(hr)) {
            done = (WaitForSingleObject(ev, 0u) == WAIT_OBJECT_0);
        } else {
            done = (f->GetCompletedValue() >= value);
        }
        CloseHandle(ev);
    } else {
        done = (f->GetCompletedValue() >= value);
    }
    if (shared_fence_debug_enabled()) {
        static std::atomic<int> n{0};
        const int i = n.fetch_add(1);
        if (i < 12) {
            std::printf("[fence-dbg] shared completed=%d want=%llu GetCompletedValue=%llu\n",
                        done ? 1 : 0, static_cast<unsigned long long>(value),
                        static_cast<unsigned long long>(f->GetCompletedValue()));
            std::fflush(stdout);
        }
    }
    return done;
}

// 有界阻塞等待（用于 CPU 必须确认槽就绪后，再提交 GPU 读）
inline bool shared_fence_wait(ID3D12Fence* f, uint64_t value, DWORD timeout_ms) {
    if (f == nullptr || value == 0ull) { return true; }
    HANDLE ev = CreateEventW(nullptr, FALSE, FALSE, nullptr);
    if (ev == nullptr) { return shared_fence_completed(f, value); }
    const ULONGLONG t0 = GetTickCount64();
    bool done = false;
    for (;;) {
        const HRESULT hr = f->SetEventOnCompletion(value, ev);
        if (FAILED(hr)) { break; }
        const ULONGLONG spent = GetTickCount64() - t0;
        if (spent >= timeout_ms) {
            done = (WaitForSingleObject(ev, 0u) == WAIT_OBJECT_0);
            break;
        }
        const DWORD wr = WaitForSingleObject(ev,
                                             static_cast<DWORD>(timeout_ms - spent));
        if (wr == WAIT_OBJECT_0) { done = true; break; }
        if (GetTickCount64() - t0 >= timeout_ms) { done = false; break; }
    }
    CloseHandle(ev);
    return done;
}

// GPU 侧顺序等待（只在已经确认该值已/将被 signal 后使用；共享跨卡 fence 支持 queue->Wait）
inline void shared_fence_queue_wait(ID3D12CommandQueue* q, ID3D12Fence* f, uint64_t value) {
    if (q != nullptr && f != nullptr && value != 0ull) {
        (void)q->Wait(f, value);
    }
}

}  // namespace mgpu::fg
#endif  // _WIN32
