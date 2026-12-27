// ============================================================================
//  mgpu_xessmfg / runtime / prep_slot.h
//
//  **深度 1 的"准备 → 呈现"交接**（docs/rewrite/35_PROBE_POLICY_AND_PRESENTER
//  §3.3 / §3.4 / §6.3-R2）。纯核（无平台依赖、Linux 可单测）：
//  tests/test_pf_slot.cpp。
//
//  为什么深度 1（不是 2/3）：
//    v2 的 prepared ring 是"多深度 + 共享 sink"，直接导致 `bb=0` 冻屏
//    （docs/rewrite/27_CONSUMER_V3.md §26.14）。深度 1 + **显式所有权移交**
//    足够吸收"批晚到 ≤0.5 批"的抖动，且把竞态面降到最小；深度 2 留作后续
//    （需要 3 份 sink，见 §3.1）。
//
//  三态机（§3.3）：
//      Free ──fill──► Filled ──take──► Consuming ──release──► Free
//      生产侧：等到 Free → 落槽 → 置 Filled → 唤醒
//      呈现侧：等到 Filled → 置 Consuming → 用 → 置 Free → 唤醒
//      退出：close() 置 Closing 并唤醒两端；**已填的槽不丢**（呈现侧仍能取走）
//
//  两条不变量（缺一即坏，§3.4）：
//    I1 present 必须先于下一批的资源准备 —— 只有 `release()` 之后 `fill()`
//       才能返回，深度 1 天然满足。
//    I2 槽里的资源引用（sink / up_idx / mv_seq / prep_val）由**填充侧**给出、
//       呈现侧只读 —— 呈现侧不再读任何共享成员。
// ============================================================================
#ifndef MGPU_RUNTIME_PREP_SLOT_H
#define MGPU_RUNTIME_PREP_SLOT_H

#include <condition_variable>
#include <cstdint>
#include <cstdlib>
#include <mutex>
#include <atomic>
#include <thread>

namespace mgpu::runtime {

// SlotT 由调用方定义（host 侧就是 §3.3 的 PrepSlot）。本类只搬运，不管生命周期。
template <typename SlotT>
class Depth1Handoff {
public:
    // ---- 深度（2026-12-11）----
    //  `set_depth(1)` = 原语义（默认，逐字节等价）；`set_depth(2)` = 允许"准备下一批"
    //  与"呈现本批"重叠（给 JIT 供给留一批余量）。容量上限 = kCap。
    //   计数：count = 已填未取；held = 已取未放。
    //   生产侧 fill 阻塞条件：(count + held) >= depth  ⇒ depth=1 时就是"等 release"。
    static constexpr uint32_t kCap = 4u;
    void set_depth(uint32_t d) {
        std::lock_guard<std::mutex> lk{mu_};
        depth_ = (d < 1u) ? 1u : (d > kCap ? kCap : d);
        pub_hint();
    }
    uint32_t depth() const { std::lock_guard<std::mutex> lk{mu_}; return depth_; }
    // `st_` 只有三态；Closing 是**独立标志**（不是第四态）—— 这样 close() 不会
    //   把已填好的槽蒸发掉（§4.1「quit 时不丢 slot」）。state() 对外的返回值把
    //   两者合成一个可读标签。
    enum class State : uint8_t { Free = 0, Filled, Consuming, Closing };

    // ★★ 2026-12-13（**exp/thread-model-v2**）：cv 唤醒延迟（实测主线程 idle 2.7-6.3ms）。
    //   给 take/wait_room 加"自旋快路径"：先自旋读两个原子提示量，命中就直接进锁，
    //   不命中再退回 cv_wait（语义、生命周期完全不变，只是少一次线程唤醒）。
    //   `MGPU_PF_SPIN=0` 关闭（回到纯 cv 行为，逐字节等价）。
    static bool spin_on() {
        static const bool v = [] {
            // ★ 2026-12-13 实测：自旋对 k=2 只消掉 idle（period 不变），
            //   却让 k=4 从 120 退化到 113（与 worker 抢 CPU ⇒ drainfail 0->31/10s）。
            //   ⇒ **默认关**，仅供实验显式开启。
            const char* e = std::getenv("MGPU_PF_SPIN");
            return (e != nullptr) && (e[0] == '1');
        }();
        return v;
    }
    static uint32_t spin_iters() {
        static const uint32_t v = [] {
            const char* e = std::getenv("MGPU_PF_SPIN_ITERS");
            const int n = (e != nullptr) ? std::atoi(e) : 4000;
            return static_cast<uint32_t>((n >= 0 && n <= 200000) ? n : 4000);
        }();
        return v;
    }
    // 锁内调用：把 count/space 同步到原子提示量（仅供自旋快路径读）
    void pub_hint() {
        spin_count_.store(count_, std::memory_order_release);
        const uint32_t used = (count_ + held_ < depth_) ? (count_ + held_) : depth_;
        const uint32_t space = (count_ + held_ < depth_) ? (depth_ - used) : 0u;
        spin_space_.store(space, std::memory_order_release);
    }

    Depth1Handoff() = default;
    Depth1Handoff(const Depth1Handoff&) = delete;
    Depth1Handoff& operator=(const Depth1Handoff&) = delete;

    // ---- 生产侧 ----------------------------------------------------------
    // 等到 Free 再落槽。返回 false = 已在 Closing（调用方必须退出循环；
    //   槽内资源**仍然属于调用方**，不会被吞掉）。
    // ---- 生产侧（深度 >1 时必须先调）-------------------------------------
    //  等"还有房间"再动手准备下一批：prep 本身会写 sink / up2 / local，
    //  若在没房间时先干完活再 fill，就会和"正在呈现的那一批"用同一份缓冲。
    bool wait_room() {
        if (spin_on()) {
            const uint32_t it = spin_iters();
            for (uint32_t i = 0; i < it; ++i) {
                if (spin_space_.load(std::memory_order_acquire) > 0u) { break; }
                std::this_thread::yield();
            }
        }
        std::unique_lock<std::mutex> lk{mu_};
        cv_.wait(lk, [this] { return closing_ || (count_ + held_) < depth_; });
        return !closing_;
    }

    bool fill(const SlotT& s) {
        std::unique_lock<std::mutex> lk{mu_};
        cv_.wait(lk, [this] { return closing_ || (count_ + held_) < depth_; });
        if (closing_) { return false; }
        ring_[tail_] = s;
        tail_ = (tail_ + 1u) % kCap;
        ++count_;
        ++n_filled_;
        pub_hint();
        cv_.notify_all();
        return true;
    }

    // ---- 呈现侧 ----------------------------------------------------------
    // 等到 Filled 再取。返回 false = 没有可取的帧（Closing 且槽是空的）。
    //   Close 前已经填好的槽**照样取得到**（§4.1「quit 时不丢 slot」）。
    bool take(SlotT& out) {
        // 自旋快路径：有帧就别让 cv 唤醒（主线程实测 idle 2.7-6.3ms 都在这里）
        if (spin_on()) {
            const uint32_t it = spin_iters();
            for (uint32_t i = 0; i < it; ++i) {
                if (spin_count_.load(std::memory_order_acquire) > 0u) { break; }
                std::this_thread::yield();
            }
        }
        std::unique_lock<std::mutex> lk{mu_};
        cv_.wait(lk, [this] { return closing_ || count_ > 0u; });
        if (count_ == 0u) { return false; }
        out = ring_[head_];
        head_ = (head_ + 1u) % kCap;
        --count_;
        ++held_;
        ++n_taken_;
        pub_hint();
        cv_.notify_all();
        return true;
    }

    // ★ 2026-12-23（latest-wins）：取**最新**已填槽，把更旧的已填槽丢进 dropped[] 交调用方清理。
    //   深度>1 时 FIFO 会形成持久 1 批积压（显示相位晚一批）；latest-wins 让"提前准备的那一批"
    //   在 presenter 空下来时立刻被取走。返回被丢弃数量（>max_drop 的只计数不拷出）。
    bool take_newest(SlotT& out, SlotT* dropped, uint32_t max_drop, uint32_t& n_drop) {
        n_drop = 0u;
        std::unique_lock<std::mutex> lk{mu_};
        cv_.wait(lk, [this] { return closing_ || count_ > 0u; });
        if (count_ == 0u) { return false; }
        while (count_ > 1u) {
            if (dropped != nullptr && n_drop < max_drop) { dropped[n_drop] = ring_[head_]; }
            ++n_drop;
            head_ = (head_ + 1u) % kCap;
            --count_;
        }
        out = ring_[head_];
        head_ = (head_ + 1u) % kCap;
        --count_;
        ++held_;
        ++n_taken_;
        pub_hint();
        cv_.notify_all();
        return true;
    }

    // 用完了 → 释放一次占用。只有 release 之后生产侧才能再用这份所有权（不变量 I1）。
    //   非占用时是空操作（quit 路径会重复调用，必须幂等）。
    void release() {
        std::lock_guard<std::mutex> lk{mu_};
        if (held_ > 0u) { --held_; }
        pub_hint();
        cv_.notify_all();
    }

    // ---- 退出 ------------------------------------------------------------
    // 置 Closing + 唤醒两端。**不覆盖** Filled/Consuming（呈现侧 join 之前
    //   还能把手里这一批做完）。幂等。
    void close() {
        std::lock_guard<std::mutex> lk{mu_};
        closing_ = true;
        cv_.notify_all();
    }

    // ---- 观测（单测 / 诊断）----------------------------------------------
    State state() const {
        std::lock_guard<std::mutex> lk{mu_};
        if (closing_) { return State::Closing; }
        if (count_ > 0u) { return State::Filled; }
        return (held_ > 0u) ? State::Consuming : State::Free;
    }
    bool closing() const {
        std::lock_guard<std::mutex> lk{mu_};
        return closing_;
    }
    // 槽还被占着（已填未取 / 已取未放）—— 退出时用来判"有没有丢帧"。
    bool held() const {
        std::lock_guard<std::mutex> lk{mu_};
        return count_ > 0u || held_ > 0u;
    }
    uint64_t filled() const {
        std::lock_guard<std::mutex> lk{mu_};
        return n_filled_;
    }
    uint64_t taken() const {
        std::lock_guard<std::mutex> lk{mu_};
        return n_taken_;
    }

private:
    mutable std::mutex      mu_{};
    std::condition_variable cv_{};
    SlotT    ring_[kCap]{};
    uint32_t head_    = 0u;      // take 位置
    uint32_t tail_    = 0u;      // fill 位置
    uint32_t count_   = 0u;      // 已填未取
    uint32_t held_    = 0u;      // 已取未放
    std::atomic<uint32_t> spin_count_{0};   // 提示：count_ 的原子镜像
    std::atomic<uint32_t> spin_space_{0};   // 提示：depth_ - count_ - held_
    uint32_t depth_   = 1u;      // 1 = 原深度 1 语义
    bool     closing_ = false;
    uint64_t n_filled_ = 0ull;
    uint64_t n_taken_  = 0ull;
};

}  // namespace mgpu::runtime

#endif  // MGPU_RUNTIME_PREP_SLOT_H
