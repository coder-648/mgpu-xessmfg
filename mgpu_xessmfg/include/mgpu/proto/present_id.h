// ============================================================================
//  mgpu_xessmfg / proto / present_id.h
//
//  自有实现：呈现 id 序列。XeSS-FG 要求每个交给库的基础帧带**单调递增**的
//  present id；换档/重建时重置。纯计数器、可离线单测。
// ============================================================================
#pragma once
#include <cstdint>

namespace mgpu::fg {

class PresentIdSequencer {
public:
    explicit PresentIdSequencer(uint64_t start = 1u) : next_(start ? start : 1u) {}

    uint64_t peek() const { return next_; }

    // 取下一个 id（每批基础帧调用一次），并自增。
    uint64_t next() { return next_++; }

    // 场景重建 / 库重初始化时重置。
    void reset(uint64_t start = 1u) { next_ = start ? start : 1u; }

private:
    uint64_t next_;
};

}  // namespace mgpu::fg
