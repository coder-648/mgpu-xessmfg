// ============================================================================
//  mgpu_xessmfg / runtime / flip_batch.h
//
//  **一批输出帧的身份判定**（纯核，Linux 可单测）：flip queue 只在"认出这是同一批的
//  第 1..k 张输出"时才挂闸门，任何一处对不上就整批交回 SDK 自己的 pacing。
//
//  与 MFG-Unlocker V1.7.1 `sdk_pacing.cpp` 的 `GateBeforePresent` 等价（他们用批首
//  caller 0x220db2 + 栈帧校验识别批首；我们用 burst 里的插帧数与批内序号识别，
//  不需要新 hook —— 见 docs/findings/FLIP_QUEUE_MFG_UNLOCKER.md）。
//
//  规则（任一条不满足 ⇒ 不 gate，并把批次置为失效）：
//    - 批首（index==1，第一张生成帧）：outputs = generated+1；
//      `small_chain()` 判定链容量装不下这批 ⇒ 整批拒绝（native_chain_too_small）；
//    - 后续张必须序号连续、present 模式一致，真帧必须是最后一张；
//    - 出现任何不认识的调用 ⇒ 本批失效，下一批重新开始。
// ============================================================================
#ifndef MGPU_RUNTIME_FLIP_BATCH_H
#define MGPU_RUNTIME_FLIP_BATCH_H

#include <cstdint>

#include "mgpu/runtime/flip_buffer_clock.h"   // chain_capacity / small_chain

namespace mgpu::runtime {

struct FlipBatchDecision {
    bool gate = false;        // 这一张要不要挂闸门（GPU 侧 fence Wait）
    bool first = false;       // 批首（时钟要 submit + outputs）
    bool real = false;        // 真帧（批尾）
    uint32_t index = 0;       // 批内序号 1..outputs
    uint32_t outputs = 0;     // 本批输出帧数 = k（插帧数 + 1）
    const char* refuse = nullptr;   // 非空 = 拒绝原因（不 gate）
};

// 每个 XeFG 上下文一个；只在 presenting 线程上调用（不加锁）。
class FlipBatchTracker {
public:
    // native 链的 back buffers（mfg 抬到 8；XeFG 自己是 3）。
    void SetCapacity(uint32_t buffers, uint32_t base_latency = 3) noexcept {
        capacity_ = chain_capacity(buffers, base_latency);
    }
    uint32_t Capacity() const noexcept { return capacity_; }
    bool Active() const noexcept { return active_; }
    void Reset() noexcept { active_ = false; expected_ = 0; outputs_ = 0; }
    // 拒绝计数（日志用）
    uint64_t Refused() const noexcept { return refused_; }
    uint64_t Batches() const noexcept { return batches_; }

    // generated: 本批插帧数（burst[8]）；index: 批内序号（0 = 第一张生成帧，1..generated-1 = 中间帧，
    // generated = 真帧）；real: 是否真帧；mode_ok: sync/flags 是否属于可 gate 的模式。
    //
    // 批从 index 0 开始（真帧的序号 == generated，资源就在 frames[generated]）；
    // 2X（generated==1）也能 gate：0=生成帧、1=真帧。
    FlipBatchDecision OnOutput(uint32_t generated, uint32_t index, bool real, bool mode_ok) noexcept {
        FlipBatchDecision d{};
        d.index = index;
        d.real = real;
        if (!mode_ok) return Reject(d, "present_mode");
        if (real) {
            // 真帧（present flag bit0 == 0）：它的 burst 有时拿不到，序号由本批的期望值给。
            if (!active_) { d.refuse = nullptr; return d; }   // 1X / 非本批：不 gate、不算错
            const uint32_t at = expected_;
            if (at + 1u != outputs_) return Reject(d, "batch_layout");
            active_ = false;
            d.gate = true; d.real = true; d.index = at;
            d.outputs = outputs_;
            return d;
        }
        if (generated < 1u || generated > 5u) return Reject(d, "outputs_out_of_range");
        const uint32_t outputs = generated + 1u;
        d.outputs = outputs;
        if (!active_) {
            // 批首：第一个能解析的非真帧输出。正常是 index 0；万一第一张生成帧拿不到
            // frames 指针（实测如此），就从 index 1 开始记 —— 少 1 张的闸门，不影响整批。
            if (index >= outputs) return Reject(d, "batch_layout");
            if (small_chain(false, capacity_, generated)) return Reject(d, "native_chain_too_small");
            active_ = true;
            expected_ = index + 1u;
            outputs_ = outputs;
            ++batches_;
            d.gate = true;
            d.first = true;          // 批首（时钟的批首 = 本批第一张被 gate 的输出）
            return d;
        }
        // 后续张：序号必须连续、outputs 必须一致。
        const bool layout = outputs == outputs_ && index == expected_ && index + 1u <= outputs;
        if (!layout) return Reject(d, "batch_layout");
        ++expected_;
        d.gate = true;
        return d;
    }

private:
    // 拒绝：本批失效（active_=false），并把原因写进 decision 与 last_refuse_。
    FlipBatchDecision Reject(FlipBatchDecision d, const char* why) noexcept {
        active_ = false;
        ++refused_;
        last_refuse_ = why;
        d.refuse = why;
        return d;
    }
public:
    const char* LastRefuse() const noexcept { return last_refuse_; }

private:
    uint32_t capacity_{3}, expected_{}, outputs_{};
    bool active_{};
    uint64_t refused_{}, batches_{};
    const char* last_refuse_{nullptr};
};

}  // namespace mgpu::runtime

#endif  // MGPU_RUNTIME_FLIP_BATCH_H
