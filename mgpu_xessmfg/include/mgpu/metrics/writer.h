// ============================================================================
//  mgpu_xessmfg / metrics / writer.h
//
//  **metrics 后台写线程**（自有实现，可移植、可离线验证）。
//  热路径只往 MetricSink::live() 累加 + tick()（每秒一次 rotate），零文件 I/O；
//  这里的后台线程周期性 pop() 已完成窗口并写 windows.jsonl。写不动时只会积压/丢最旧
//  （MetricSink 有界完成队列），**绝不阻塞呈现线程**。
// ============================================================================
#pragma once
#include <cstdio>
#include <cstdint>
#include <string>
#include <thread>
#include <atomic>
#include <chrono>
#include "mgpu/metrics/metric_sink.h"

namespace mgpu::fg {

// 一行 windows.jsonl（纯格式化，无副作用）。
inline std::string format_window_json(const WindowCounters& w) {
    const double win_ms = (w.end_us >= w.start_us)
                        ? static_cast<double>(w.end_us - w.start_us) / 1000.0 : 0.0;
    char buf[512];
    std::snprintf(buf, sizeof(buf),
        "{\"t_ms\":%.3f,\"win_ms\":%.3f,\"cap\":%u,\"pres\":%u,"
        "\"drop_oldest\":%u,\"skip_empty\":%u,\"reuse_hold\":%u,\"drop_dup\":%u,"
        "\"k_sw\":%u,\"hitch\":%u}\n",
        static_cast<double>(w.start_us) / 1000.0, win_ms,
        w.frames_captured, w.frames_presented,
        w.drop_oldest, w.skip_empty, w.reuse_hold, w.drop_dup,
        w.k_switches, w.hitches);
    return std::string(buf);
}

// 抽干 MetricSink 中已完成窗口 -> f；返回写入行数（不阻塞、不 sleep）。
inline uint32_t drain_windows_to_file(MetricSink& sink, std::FILE* f) {
    if (f == nullptr) return 0u;
    uint32_t n = 0;
    WindowCounters w;
    while (sink.pop(w)) {
        const std::string line = format_window_json(w);
        if (std::fwrite(line.data(), 1u, line.size(), f) != line.size()) break;
        ++n;
    }
    if (n != 0u) std::fflush(f);
    return n;
}

// 后台写线程：周期性抽干。stop() 时再抽一次并 join。
class MetricWriter {
public:
    MetricWriter(MetricSink& sink, std::FILE* f, uint32_t poll_ms = 50u)
        : sink_(sink), f_(f), poll_ms_(poll_ms ? poll_ms : 1u) {}
    ~MetricWriter() { stop(); }

    void start() {
        if (running_.exchange(true)) return;
        thread_ = std::thread([this] { loop(); });
    }

    void stop() {
        running_.store(false);
        if (thread_.joinable()) thread_.join();
        written_.fetch_add(drain_windows_to_file(sink_, f_));   // 收尾
    }

    uint64_t written() const { return written_.load(); }

private:
    void loop() {
        while (running_.load()) {
            const uint32_t n = drain_windows_to_file(sink_, f_);
            written_.fetch_add(n);
            std::this_thread::sleep_for(std::chrono::milliseconds(poll_ms_));
        }
    }

    MetricSink&           sink_;
    std::FILE*            f_;
    uint32_t              poll_ms_;
    std::thread           thread_;
    std::atomic<bool>     running_{ false };
    std::atomic<uint64_t> written_{ 0 };
};

}  // namespace mgpu::fg
