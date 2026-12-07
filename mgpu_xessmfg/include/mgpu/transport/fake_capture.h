// ============================================================================
//  mgpu_xessmfg / transport / fake_capture.h
//
//  测试/工具用的假抓取源（自有实现）。把预置的 FrameArrival 依次吐完。
// ============================================================================
#pragma once
#include <vector>
#include <cstddef>
#include "mgpu/transport/capture_source.h"

namespace mgpu::fg {

class FakeCaptureSource : public ICaptureSource {
public:
    void push(const FrameArrival& f) { q_.push_back(f); }
    bool next(FrameArrival& out) override {
        if (pos_ >= q_.size()) return false;
        out = q_[pos_++];
        return true;
    }
    void rewind() { pos_ = 0; }        // 模拟"抽干后下一次轮询再来新帧"
    void clear()  { q_.clear(); pos_ = 0; }
    size_t total() const { return q_.size(); }

private:
    std::vector<FrameArrival> q_;
    size_t pos_ = 0;
};

}  // namespace mgpu::fg
