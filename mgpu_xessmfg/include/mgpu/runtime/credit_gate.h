// ============================================================================
//  mgpu_xessmfg / runtime / credit_gate.h
//
//  26_CONSUMER_V2 §26.5 的 **producer credit 闸门**（纯逻辑、可离线单测）。
//
//  语义（等价于单卡的 BufferCount 背压，不是“动态调整渲染负载”）：
//     生产者领先量 = seq - consumed_seq  <  in_flight_max
//  其中 consumed_seq = `DfSync.df_presented_seq`（消费端写的“已呈现或丢弃”最大
//  pub_seq）。达到上限时生产者在**发布前**等 `kDfAckEvent`，超时则放弃本次发布
//  并计 `credit_stall`（§26.9 超时矩阵：50ms -> 丢帧继续）。
//
//  为什么需要“基线”（base_seq/base_consumed）：
//   · `g_seq` 是**进程级单调**，消费端刚连上时 `df_presented_seq` 还是旧值/0；
//   · 直接用 `seq - consumed >= n` 会在挂接的瞬间算出一个巨大的领先量，然后每帧
//     都触发 50ms 超时（等于每帧丢一次），表现为“credit 死锁”。
//     §26.14-4（菜单/1X 停止 ack 会死锁）就是这个错误的另一种形态。
//   基线在第一次询问时静默锚定，`reset()` 让下一次询问重新锚定（会话/re-layout）。
//
//  所以真正判定的是**闸门生效之后新增的**领先量：
//     lag = (next_seq - base_seq) - (consumed - base_consumed)  >=  limit  -> 等
//  它对绝对 seq 偏置、会话切换、消费端重启都免疫。
// ============================================================================
#pragma once
#include <cstdint>
#include <cstdlib>

namespace mgpu::fg {

// §26.5：in_flight_max = clamp(1 + ceil(link / (k * vblank)), 2, 6)
inline constexpr uint32_t kCreditInflightMin = 2u;
inline constexpr uint32_t kCreditInflightMax = 3u;   // ★ 51：v4 是 1 帧交接，6 批=200ms 领先量与低延迟冲突
// 初始链路延迟估计（pub -> presented 的往返）：35ms -> k=2 时 4、k=3 时 3（§26.5）
inline constexpr uint32_t kCreditLinkInitUs   = 35000u;
// §26.9 超时矩阵：生产者 credit 等待 50ms 后丢帧继续
// ★ 50ms = 1.5 批。**不要**把它降到 1 批以下（2026-12-10 真机试过 12ms）：
//   credit 的"合法等待"本身就是一批（33ms，等消费者 ack），12ms 会把正常等待
//   当成异常 -> 每帧都超时 -> 丢帧（实测 in 掉到 23.7、out_decl 冲到 135）。
//   50ms 只在消费端真的卡住时才触发，是正确的安全阀。
inline constexpr uint64_t kCreditWaitTimeoutUs = 50000ull;
// 链路延迟 EMA 权重（1/8 ≈ 125ms@60Hz，足够慢到不被单帧抖动带偏）
inline constexpr uint32_t kCreditLinkEmaShift = 3u;
// **看门狗 1**（§26.8/§26.9：消费端崩溃 -> 生产者必须 free-run）：
// `df_presented_qpc` 超过这个年龄没有任何推进 = 消费端已退出 / 卡死 / 进了不 ack 的路径
// （实测 1X + re-layout 会走到这里），此时必须立刻停止闸门，否则整台游戏被钉在 12Hz。
inline constexpr uint64_t kCreditConsumerDeadUs = 200000ull;   // 200ms
// **看门狗 2**：连续这么多次 50ms 超时 -> 先 free-run 一帧，等消费端有进展再重新上闸。
// 这是“消费端还活着但喂不上”时的逃生阀，保证永远不会自锁。
inline constexpr uint32_t kCreditStallRowMax = 3u;

// in_flight_max = clamp(1 + ceil(link_us / (k * vblank_us)), 2, 6)。
// k 或刷新率未知时给最宽松值（6）：宁可不反压，也不能把游戏锁死。
inline uint32_t credit_inflight_for(uint32_t link_us, uint32_t k, uint32_t refresh_hz) {
    if (k == 0u || refresh_hz == 0u) { return kCreditInflightMax; }
    const uint64_t vblank_us = 1000000ull / static_cast<uint64_t>(refresh_hz);
    const uint64_t batch_us  = static_cast<uint64_t>(k) * (vblank_us != 0ull ? vblank_us : 1ull);
    const uint64_t n = 1ull + ((static_cast<uint64_t>(link_us) + batch_us - 1ull) / batch_us);
    if (n < static_cast<uint64_t>(kCreditInflightMin)) { return kCreditInflightMin; }
    if (n > static_cast<uint64_t>(kCreditInflightMax)) { return kCreditInflightMax; }
    return static_cast<uint32_t>(n);
}

// `MGPU_INFLIGHT` 解析：0 / 空 / 负数 / 非数字 -> 0 = 自动（用 link 推）。
// 其它值 clamp 到 [2,6]（BufferCount 语义；§26.14-8 禁止 >4 的真实交换链，
// 这里的 6 是“发布窗口”而不是交换链缓冲数）。
inline uint32_t credit_inflight_from_env(const char* v) {
    if (v == nullptr || *v == '\0') { return 0u; }
    const long n = std::strtol(v, nullptr, 10);
    if (n <= 0) { return 0u; }
    if (n < static_cast<long>(kCreditInflightMin)) { return kCreditInflightMin; }
    if (n > static_cast<long>(kCreditInflightMax)) { return kCreditInflightMax; }
    return static_cast<uint32_t>(n);
}

// 累计统计（只在生产者线程读写，无需原子）。
struct CreditStats {
    uint64_t waits = 0;          // 进入等待的次数
    uint64_t stalls = 0;         // 等待超时（credit_stall）
    uint64_t wait_us_sum = 0;    // 等待总时长
    uint32_t wait_us_max = 0;    // 单次最长等待
};

class CreditGate {
public:
    void set_enabled(bool on) { enabled_ = on; }
    bool enabled() const { return enabled_; }

    // 固定上限（`MGPU_INFLIGHT`）；0 = 自动（用观测到的 link 推）。
    void set_fixed_limit(uint32_t n) { fixed_limit_ = n; }
    uint32_t fixed_limit() const { return fixed_limit_; }

    // 速率（producer 从 DfSync.pace 读；未知就传 0）。
    void set_rate(uint32_t k, uint32_t refresh_hz) {
        if (k != 0u) { k_ = k; }
        if (refresh_hz != 0u) { refresh_hz_ = refresh_hz; }
    }
    void note_link_us(uint32_t observed_us) {
        if (observed_us == 0u) { return; }
        if (link_us_ == 0u) { link_us_ = observed_us; return; }
        const uint64_t prev = static_cast<uint64_t>(link_us_) * ((1u << kCreditLinkEmaShift) - 1u);
        link_us_ = static_cast<uint32_t>((prev + observed_us) >> kCreditLinkEmaShift);
    }
    uint32_t link_us() const { return link_us_; }

    // 当前生效的 in_flight_max。
    uint32_t limit() const {
        if (fixed_limit_ != 0u) { return fixed_limit_; }
        return credit_inflight_for(link_us_, k_, refresh_hz_);
    }

    bool armed() const { return armed_; }
    uint64_t base_seq() const { return base_seq_; }
    uint64_t base_consumed() const { return base_consumed_; }

    // 会话 / re-layout：丢基线，下一次 must_wait() 重新锚定（统计不清，累计值保留）。
    void reset() { armed_ = false; }
    void clear_stats() { st_ = CreditStats{}; }

    // 还能不能立刻发布？false = 现在必须等（已到 in_flight_max）。
    // 未锚定 -> 锚定并放行（挂接瞬间绝不等待）。
    bool must_wait(uint64_t next_seq, uint64_t consumed) {
        if (!enabled_) { return false; }
        if (!armed_) {
            base_seq_ = next_seq;
            base_consumed_ = consumed;
            armed_ = true;
            return false;
        }
        const uint64_t taken = (consumed > base_consumed_) ? (consumed - base_consumed_) : 0ull;
        const uint64_t published = (next_seq > base_seq_) ? (next_seq - base_seq_) : 0ull;
        const uint64_t lag = (published > taken) ? (published - taken) : 0ull;
        return lag >= static_cast<uint64_t>(limit());
    }

    // 记录一次等待（timed_out = 超时放行/丢帧）。
    // `stall_row_` = 连续超时次数（看门狗 2 的输入）：成功放行时清零。
    void note_wait(uint32_t waited_us, bool timed_out) {
        ++st_.waits;
        if (timed_out) {
            ++st_.stalls;
            ++stall_row_;
        } else {
            stall_row_ = 0;
        }
        st_.wait_us_sum += waited_us;
        if (waited_us > st_.wait_us_max) { st_.wait_us_max = waited_us; }
    }

    // 连续超时次数（生产者据此先 free-run，避免自锁）。
    uint32_t stall_row() const { return stall_row_; }
    void clear_stall_row() { stall_row_ = 0; }

    const CreditStats& stats() const { return st_; }
    // 最近一次等待时长的平均值（0 = 没有等待）。
    uint32_t wait_us_avg() const {
        return (st_.waits != 0ull)
            ? static_cast<uint32_t>(st_.wait_us_sum / st_.waits) : 0u;
    }

private:
    bool     enabled_ = false;
    uint32_t fixed_limit_ = 0;                    // 0 = 自动
    uint32_t link_us_ = kCreditLinkInitUs;
    uint32_t k_ = 2u;
    uint32_t refresh_hz_ = 0u;                    // 0 = 未知 -> 最宽松
    bool     armed_ = false;
    uint64_t base_seq_ = 0;
    uint64_t base_consumed_ = 0;
    uint32_t stall_row_ = 0;                      // 连续超时次数（看门狗 2）
    CreditStats st_{};
};

}  // namespace mgpu::fg
