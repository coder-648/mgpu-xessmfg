// ============================================================================
//  mgpu_xessmfg / runtime / prepared_ring.h
//
//  26_CONSUMER_V2 §26.4：**prepared ring**（A 写 / B 读，SPSC，深度 2）+ `Prepared`。
//  纯逻辑（不含 D3D 类型），可离线单测：tests/test_prepared_ring.cpp。
//
//  为什么要有它（§26.1 不变量 2「缓冲环」）：
//    v1 是「采集 → Present」同一个循环，Present 阻塞会把采集一起停住（实测
//    present 5~14ms、pmax 27ms，输入 16.7ms 时直接漏帧）。v2 让 A 只做
//    「drain → convert → copy → upscale → push」，B 只做「pop → fence → tag →
//    Present → 释放」，两条线程之间只经过这个 2 深度的环 —— 迟一拍不丢帧，
//    也永远不会让 Present 反压采集。
//
//  纪律（§26.14）：
//    · 深度固定 2（>2 只会增延迟，不增吞吐）；
//    · head/tail 用 acquire/release 语义的原子索引（C++17 用 memory_order）；
//    · **满时由 A 丢最老**（并把它记进 consumed，见 §26.6 第 6 步），B 永不阻塞 A；
//    · 槽里的资源引用（池索引 / sink 指针）由 A 给出、B 释放，环本身不管生命周期。
// ============================================================================
#pragma once
#include <atomic>
#include <cstdint>

namespace mgpu::fg {

inline constexpr uint32_t kPreparedRingDepth = 2u;
inline constexpr uint32_t kNoUpscale = 0xFFFFFFFFu;

// 一帧“已经准备好、可以立刻 Present”的完整输入（颜色与 MV/Depth **绑定**在一起）。
// 这正是"双队列追及"的根治点：同一个结构里既有 sink（颜色）又有 mv/dep 池句柄，
// 不存在两条队列可以互相追（见 docs/rewrite/26_CONSUMER_V2.md §26.4）。
struct Prepared {
    uint64_t seq = 0;                 // publication key（= frame_key）
    uint32_t slot = 0;                // xm 槽（仅诊断）
    uint64_t qpc_us = 0;              // 真实时间戳（D 的唯一来源，§26.14-1）
    uint32_t pool = 0;                // mv/dep 资源池索引 0/1
    uint32_t up_idx = kNoUpscale;     // upscale 实例 0/1（无需上采样时为 kNoUpscale）
    void*    sink = nullptr;          // 本次 convert 写出的 sink（A 持有引用，B 释放）
    uint32_t sink_idx = 0;            // sink 池索引（ColourBridge 双 sink）
    uint64_t prep_val = 0;            // prep 队列 fence 值
    uint64_t col_val = 0;             // colour convert fence 值
    uint32_t pid = 0;                 // 该帧要用的 present id（B 侧分配则留 0）
    bool     valid = false;
    bool     predecoded = false;   // §27.10 MV/Depth 已在上一帧 Present 期间预解码到 pool
    bool     direct = false;       // §27.13 MV/Depth 直接来自 ring 槽（零拷贝，不占池）
    bool     pool_shared = false;  // §27.16 池由生产者直写（消费者零拷贝）
};

// SPSC 环：单写者（线程 A）push/丢弃，单读者（线程 B）pop。
class PreparedRing {
public:
    void reset() {
        head_.store(0u, std::memory_order_relaxed);
        tail_.store(0u, std::memory_order_relaxed);
        dropped_ = 0;
        pushed_ = 0;
        popped_ = 0;
    }

    uint32_t size() const {
        const uint32_t h = head_.load(std::memory_order_acquire);
        const uint32_t t = tail_.load(std::memory_order_acquire);
        return (h >= t) ? (h - t) : (h - t + 0xFFFFFFFFu + 1u);
    }
    bool empty() const { return size() == 0u; }
    bool full() const { return size() >= kPreparedRingDepth; }

    // A：尝试写入。返回 false = 环满（调用方必须**先把最老的丢掉**再重试，
    // 丢掉的老帧要把它自己的 seq 记进 consumed，否则生产端会等它，§26.6-6）。
    bool try_push(const Prepared& p) {
        if (full()) { return false; }
        const uint32_t h = head_.load(std::memory_order_relaxed);
        buf_[h % kPreparedRingDepth] = p;
        head_.store(h + 1u, std::memory_order_release);
        ++pushed_;
        return true;
    }

    // A：满时的处理（**只丢新帧，绝不碰 tail_**）。
    //   §26.6-6 原文是“丢最老”，但那要求写者推进读指针 = 两个消费者，SPSC 就不成立了
    //   （B 可能正在读被腾出来的那个槽，造成结构体数据竞争）。这里改成丢**新**帧：
    //   对 credit 的效果完全等价 —— 被丢的这帧立即作为“已丢弃”推进 consumed，
    //   生产端照样被反压；差别只是 B 会多呈现一拍稍旧的数据（深度 2 最多 33ms）。
    //   返回 false = 本次丢弃（`dropped_seq` 给出该帧 seq，调用方必须 ack 它）。
    bool try_push_or_drop(const Prepared& p, uint64_t& dropped_seq) {
        if (try_push(p)) { return true; }
        dropped_seq = p.seq;
        ++dropped_;
        return false;
    }

    // B：取最老。返回 false = 空。
    bool pop(Prepared& out) {
        const uint32_t t = tail_.load(std::memory_order_relaxed);
        const uint32_t h = head_.load(std::memory_order_acquire);
        if (t == h) { return false; }
        out = buf_[t % kPreparedRingDepth];
        tail_.store(t + 1u, std::memory_order_release);
        ++popped_;
        return true;
    }

    // 诊断
    uint64_t pushed() const { return pushed_; }
    uint64_t popped() const { return popped_; }
    uint64_t dropped() const { return dropped_; }

private:
    Prepared buf_[kPreparedRingDepth]{};
    std::atomic<uint32_t> head_{0};   // 写指针（A）
    std::atomic<uint32_t> tail_{0};   // 读指针（B）
    uint64_t pushed_ = 0, popped_ = 0, dropped_ = 0;
};

}  // namespace mgpu::fg
