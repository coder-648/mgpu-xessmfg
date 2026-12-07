// ============================================================================
//  mgpu_xessmfg / metrics / metric_sink.h
//
//  指标是**被动 sink**（绝不回灌控制回路）。热路径只做"本地累加 + 每秒一次 rotate"；
//  落盘由后台线程通过 pop() 取走已完成的窗口——**呈现线程零文件 I/O、零 DWM/报表**。
//
//  这是旧仓的教训：metrics 落盘 / 百分位报表 / 日志 flush 若跑在呈现线程，会周期性
//  推迟上屏（被误读成"FG 下周期性掉帧"）。
//
//  WindowCounters 是每窗口增量；热路径持有 live()，rotate 时拷贝进有界完成队列。
// ============================================================================
#pragma once
#include <cstdint>
#include <deque>
#include <mutex>

namespace mgpu::fg {

struct WindowCounters {
    uint64_t start_us = 0;
    uint64_t end_us   = 0;
    uint32_t frames_captured  = 0;
    uint32_t frames_presented = 0;
    uint32_t drop_oldest      = 0;   // 队列满丢最旧（我们丢的帧）
    uint32_t skip_empty       = 0;   // 该拍没帧 -> 跳过（欠供）
    uint32_t reuse_hold       = 0;   // 用上一批补齐（重复帧）
    uint32_t drop_dup         = 0;   // WGC 重复帧被丢
    uint32_t k_switches       = 0;
    uint32_t hitches          = 0;

    void reset() { *this = WindowCounters{}; }
};

class MetricSink {
public:
    explicit MetricSink(uint32_t queue_cap = 8u, uint64_t window_us = 1000000ull)
        : window_us_(window_us ? window_us : 1u), cap_(queue_cap ? queue_cap : 1u) {}

    // 热路径：就地累加（引用仅在调用线程内使用）。
    WindowCounters& live() { return live_; }

    // 热路径每个事件调用一次：窗口到点则 rotate（拷贝 live -> 完成队列，重置 live）。
    // 返回是否发生了 rotate。开销仅一次比较；rotate 每秒一次。
    bool tick(uint64_t now_us) {
        if (!started_) {
            started_ = true;
            start_us_ = now_us;
            live_.start_us = now_us;
            return false;
        }
        if (now_us - start_us_ < window_us_) return false;
        WindowCounters w = live_;
        w.start_us = start_us_;
        w.end_us   = now_us;
        {
            std::lock_guard<std::mutex> lk(mu_);
            while (static_cast<uint32_t>(done_.size()) >= cap_) {
                done_.pop_front();
                ++dropped_;
            }
            done_.push_back(w);
        }
        live_.reset();
        start_us_ = now_us;
        live_.start_us = now_us;
        return true;
    }

    // 后台写线程：取走一个已完成窗口。无则返回 false（**绝不阻塞热路径**）。
    bool pop(WindowCounters& out) {
        std::lock_guard<std::mutex> lk(mu_);
        if (done_.empty()) return false;
        out = done_.front();
        done_.pop_front();
        return true;
    }

    uint32_t dropped_windows() const {
        std::lock_guard<std::mutex> lk(mu_);
        return dropped_;
    }
    uint32_t queued() const {
        std::lock_guard<std::mutex> lk(mu_);
        return static_cast<uint32_t>(done_.size());
    }
    uint64_t window_us() const { return window_us_; }

private:
    WindowCounters live_{};
    uint64_t window_us_;
    uint64_t start_us_ = 0;
    bool     started_  = false;
    mutable std::mutex mu_;
    std::deque<WindowCounters> done_;
    uint32_t cap_;
    uint32_t dropped_ = 0;
};

}  // namespace mgpu::fg
