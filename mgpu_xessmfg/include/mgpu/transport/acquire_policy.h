// ============================================================================
//  mgpu_xessmfg / transport / acquire_policy.h
//
//  26_CONSUMER_V2 §26.12 的 `acquire_next()` 取帧策略（纯逻辑、可离线单测）。
//
//    fifo = false : 取**最新** publication（v1 行为；延迟最低，但会跳过中间帧 ——
//                   §26.14-2 明确禁止用于 v2）
//    fifo = true  : 取 **> last 的最小 key**（严格按 key 递增；只有在那个 key
//                   确实不存在时才跳，并把跳跃量报出来）
//
//  为什么要能报出跳跃量：v1 实测 `acq 49 / pub 61`、`jmp 11~17/s` —— 这个数字
//  就是"被吞掉的 publication"数，是判断 FIFO 有没有生效的唯一硬指标
//  （`[rate] jmp=` / `[self] jmp_total=`）。
// ============================================================================
#pragma once
#include <cstdint>

namespace mgpu::fg::xm {

struct PickResult {
    bool     found = false;
    uint32_t idx = 0;          // 选中的槽
    uint64_t key = 0;          // 选中的 key
    uint64_t jump = 0;         // 被跳过的 key 数（选中 key - last - 1；last==0 时为 0）
};

// keys[i] 必须是"该槽当前的 publication key"，present[i] = 该槽已发布（fence 已 signal）。
// last = 已消费到的最大 key（0 = 还没消费过）。
inline PickResult pick_next_key(const uint64_t* keys, const bool* present, uint32_t n,
                                uint64_t last, bool fifo) {
    PickResult r{};
    for (uint32_t i = 0; i < n; ++i) {
        if (!present[i] || keys[i] == 0ull || keys[i] <= last) { continue; }
        if (!r.found ||
            (fifo ? (keys[i] < r.key) : (keys[i] > r.key))) {
            r.found = true;
            r.idx = i;
            r.key = keys[i];
        }
    }
    if (r.found && last != 0ull && r.key > last + 1ull) { r.jump = r.key - last - 1ull; }
    return r;
}

}  // namespace mgpu::fg::xm
