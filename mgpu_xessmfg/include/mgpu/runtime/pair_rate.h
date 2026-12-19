// ============================================================================
//  mgpu_xessmfg / runtime / pair_rate.h
//
//  **配对率统计的纯核**（colour ↔ MV slot），修两个实测到的口径 bug：
//
//  ① `miss` 原来按**循环迭代**累加（`stage_capture` 等下一帧时是忙轮询，~36µs/次），
//     一次 GPU 挂起就能记出 1.3 万~2.7 万次 miss，而实际只错了 ~30 帧。
//     ⇒ `MissGate`：同一个颜色（cap_fid；无 marker 时用 cap_qpc_ms）最多记一次。
//
//  ② `cum` 原来是**会话累计且永不复位**，一秒的异常就把它永久钉在 1.88%，
//     而下一秒 `rate` 已经回到 100% ⇒ 指标不能再反映现状。
//     ⇒ `PairRate`：保留最近 N 个 1 Hz 窗口（默认 60 s）算滚动值，会话累计只作参考。
//
//  纯逻辑、无平台依赖（tests/test_pair_rate.cpp）。
// ============================================================================
#pragma once
#include <cstdint>

namespace mgpu::fg {

// 每个"新颜色"最多计一次 miss。
class MissGate {
public:
    // id：优先 cap_fid（marker 读到的颜色帧号），无 marker 时传 cap_qpc_ms。
    // 返回 true = 这次可以计数（本颜色第一次失败）。
    bool allow(uint64_t id) {
        if (id == 0ull) { return false; }      // 还没有颜色 → 不计
        if (id == last_id_) { return false; }  // 同一帧的重复轮询 → 不计
        last_id_ = id;
        return true;
    }
    void reset() { last_id_ = 0ull; }
    uint64_t last() const { return last_id_; }

private:
    uint64_t last_id_ = 0ull;
};

// 最近 N 个 1 Hz 窗口 + 会话累计。
class PairRate {
public:
    static constexpr unsigned kRing = 64u;

    void add(uint64_t hit, uint64_t miss, uint64_t dup) {
        w_[i_] = Win{hit, miss, dup};
        i_ = (i_ + 1u) % kRing;
        if (n_ < kRing) { ++n_; }
        hit_total_ += hit;
        miss_total_ += miss;
        dup_total_ += dup;
    }

    // 最近一个窗口（= 过去的 `rate=`）
    double window_pct() const { return pct(w_[idx(0)].hit, w_[idx(0)].miss); }

    // 最近 `secs` 个窗口的滚动值（默认 60 s）——PAIR_LOW 应该用这个
    double rolling_pct(unsigned secs = 60u) const {
        if (secs == 0u) { return window_pct(); }
        if (secs > n_) { secs = n_; }
        uint64_t h = 0ull, m = 0ull;
        for (unsigned k = 0; k < secs; ++k) {
            const Win& w = w_[idx(k)];
            h += w.hit;
            m += w.miss;
        }
        return pct(h, m);
    }

    // 会话累计（诊断；不参与 PAIR_LOW）
    double cum_pct() const { return pct(hit_total_, miss_total_); }
    uint64_t hit_total()  const { return hit_total_; }
    uint64_t miss_total() const { return miss_total_; }
    uint64_t dup_total()  const { return dup_total_; }
    unsigned windows()    const { return n_; }

    void reset() {
        for (auto& w : w_) { w = Win{}; }
        i_ = 0u; n_ = 0u;
        hit_total_ = miss_total_ = dup_total_ = 0ull;
    }

private:
    struct Win { uint64_t hit = 0ull, miss = 0ull, dup = 0ull; };

    // idx(0) = 最新
    unsigned idx(unsigned back) const {
        if (n_ == 0u) { return 0u; }
        const unsigned n = (n_ < kRing) ? n_ : kRing;
        const unsigned b = (back < n) ? back : (n - 1u);
        return (i_ + kRing - 1u - b) % kRing;
    }
    static double pct(uint64_t h, uint64_t m) {
        const uint64_t t = h + m;
        return (t == 0ull) ? 100.0 : (100.0 * static_cast<double>(h) / static_cast<double>(t));
    }

    Win      w_[kRing]{};
    unsigned i_ = 0u;
    unsigned n_ = 0u;
    uint64_t hit_total_ = 0ull;
    uint64_t miss_total_ = 0ull;
    uint64_t dup_total_ = 0ull;
};

}  // namespace mgpu::fg
