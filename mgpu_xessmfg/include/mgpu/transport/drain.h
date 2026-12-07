// ============================================================================
//  mgpu_xessmfg / transport / drain.h
//
//  "永远把来源抽干"——绝不因队列满而停手。停手会让 WGC 池满，反过来卡住
//  游戏自己的 Present（旧仓 0.188 的真机教训：content_ms p90 8.6s、菜单长卡）。
//  队列内部在满时丢最旧（见 ReadyQueue），所以抽干是对的。
// ============================================================================
#pragma once
#include <cstdint>
#include <utility>
#include "ready_queue.h"

namespace mgpu::fg {

// next(out) -> bool：来源取出一个返回 true；来源已空返回 false。
// 返回本次共取走多少个（无论队列是否丢过）。
template <class Frame, class NextFn>
uint32_t drain_to_empty(NextFn&& next, ReadyQueue<Frame>& q) {
    uint32_t taken = 0;
    Frame f;
    while (next(f)) {
        q.push(std::move(f));
        ++taken;
    }
    return taken;
}

}  // namespace mgpu::fg
