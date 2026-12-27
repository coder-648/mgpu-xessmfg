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
//
// ★ 2026-12-27（PRAGMATA + Khazan 首会话「白屏/卡死」共同根因）：
//   producer 在 session adopt / keep_ring 路径里会**重建槽共享 fence**（新 fence 对象、计数从 0 起，
//   `xm: adopt recreated slot fences`），而环里旧槽的 `published / data_fence` 元数据可能仍是重建前的
//   旧值（比新 fence 将到达的值大，永远 signal 不到）。消费者若直接 `queue->Wait(f, 那个值)`，整条
//   队列（q_col / q_prep / ...）永久卡死 → exec/present 全部等不到 → 覆盖窗停在旧帧 = 白屏，
//   直到 producer 再次 relayout 换 ring 才恢复。
//   这里改为：先 CPU 有界等（默认 50ms，`MGPU_FENCE_QWAIT_CPU_MS` 可调）；仍未完成就**不排 GPU wait**
//   （最坏该帧读到尚未写完的数据 = 单帧瑕疵，远好于整体卡死）。首次出现会打日志便于定位。
inline void shared_fence_queue_wait(ID3D12CommandQueue* q, ID3D12Fence* f, uint64_t value) {
    if (q == nullptr || f == nullptr || value == 0ull) { return; }
    static const DWORD cpu_ms = [] {
        const char* e = std::getenv("MGPU_FENCE_QWAIT_CPU_MS");
        const int v = (e != nullptr) ? std::atoi(e) : 0;   // ★ 2026-12-28: 默认 0
        return static_cast<DWORD>(v < 0 ? 0 : v);
    }();
    if (cpu_ms == 0u) {
        // ★ 2026-12-28（统一配置 / 旧语义）：不 CPU 等，直接排 GPU 侧 wait。
        //   （曾经把这里写成“CPU 等 50ms，等不到就 SKIP 且**不排** GPU wait” → cpu_ms=0 时
        //     等于完全不等 → UE5 读到还没写完的槽 = 彩色乱码/画面与操作对不上。已修正。）
        (void)q->Wait(f, value);
        return;
    }
    // 保护模式（白屏/stale fence 用，显式 MGPU_FENCE_QWAIT_CPU_MS=50 才开）：CPU 有界等，
    // 完成则无需排 wait；超时则**不排**（宁丢一帧数据也不让整条队列卡死）。
    if (shared_fence_completed(f, value)) { return; }
    if (shared_fence_wait(f, value, cpu_ms)) { return; }
    static std::atomic<int> told{0};
    if (told.fetch_add(1) < 12) {
        std::printf("[fence-wait] SKIP GPU wait: value=%llu not reached (completed=%llu, cpu_wait=%lums)\n",
                    static_cast<unsigned long long>(value),
                    static_cast<unsigned long long>(f->GetCompletedValue()),
                    static_cast<unsigned long>(cpu_ms));
        std::fflush(stdout);
    }
}

}  // namespace mgpu::fg
#endif  // _WIN32
