// ============================================================================
//  mgpu_xessmfg / transport / ready_queue.h
//
//  消费者的 ready 队列：**满则丢最旧、留最新**（绝不"队列满就停手"——
//  停手会让 WGC 池满、反过来卡住游戏自己的 Present，这是旧仓 0.188 的教训）。
//  纯逻辑、可单测；元素类型由调用方决定（纹理句柄 / 帧描述均可）。
// ============================================================================
#pragma once
#include <deque>
#include <cstdint>
#include <utility>

namespace mgpu::fg {

template <class T>
class ReadyQueue {
public:
    explicit ReadyQueue(uint32_t capacity = 3u) : cap_(capacity ? capacity : 1u) {}

    void push(T v) {
        while (static_cast<uint32_t>(q_.size()) >= cap_) {
            q_.pop_front();       // 丢最旧
            ++dropped_;
        }
        q_.push_back(std::move(v));
    }

    bool pop(T& out) {
        if (q_.empty()) return false;
        out = std::move(q_.front());
        q_.pop_front();
        return true;
    }

    bool     empty()    const { return q_.empty(); }
    uint32_t size()     const { return static_cast<uint32_t>(q_.size()); }
    uint32_t dropped()  const { return dropped_; }
    uint32_t capacity() const { return cap_; }

private:
    std::deque<T> q_;
    uint32_t cap_;
    uint32_t dropped_ = 0;
};

}  // namespace mgpu::fg
