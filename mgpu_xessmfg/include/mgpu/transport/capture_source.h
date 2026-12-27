// ============================================================================
//  mgpu_xessmfg / transport / capture_source.h
//
//  **抓取源抽象**（自有实现，平台无关）。消费者编排层只依赖这个接口：
//    while (src.next(f)) cp.on_capture(f.frame_id, f.qpc_ms);
//  或一次抽干：drain_capture(src, ready)（满丢最旧、绝不停手）。
//
//  Windows 端由 `WgcCapture : ICaptureSource` 实现（WGC 抓窗口 → 读 marker → 出帧）；
//  Linux/测试用 `FakeCaptureSource`。
// ============================================================================
#pragma once
#include <cstdint>
#include "mgpu/transport/ready_queue.h"
#include "mgpu/transport/drain.h"

namespace mgpu::fg {

struct FrameArrival {
    uint32_t frame_id = 0;      // 从 marker 解出的 12-bit id
    uint64_t qpc_ms   = 0;      // marker 里的毫秒时间
    uint64_t arrive_ms = 0;     // ★ 延迟深挖：WGC 帧被 capture lane 取到（入 rawq）的时刻（GetTickCount64 ms，0=未知）
    uint64_t sysrel_us = 0;     // ★ 2026-12-22 WGC 验证：Direct3D11CaptureFrame.SystemRelativeTime()（100ns→µs，WGC 捕获时刻）
    uint32_t width    = 0;
    uint32_t height   = 0;
    uint32_t flags    = 0;
    void*    native   = nullptr; // 后端纹理句柄（Windows: ID3D11Texture2D*）；抽象层不解释
};

class ICaptureSource {
public:
    virtual ~ICaptureSource() = default;
    // 取下一个到达帧；返回 false 表示来源已空（池暂时没有更多帧）。
    virtual bool next(FrameArrival& out) = 0;
};

// 把来源抽干到 ReadyQueue（队列满丢最旧），返回本次取走数量。绝不因满停手。
inline uint32_t drain_capture(ICaptureSource& src, ReadyQueue<FrameArrival>& q) {
    return drain_to_empty<FrameArrival>(
        [&](FrameArrival& f) { return src.next(f); }, q);
}

}  // namespace mgpu::fg
