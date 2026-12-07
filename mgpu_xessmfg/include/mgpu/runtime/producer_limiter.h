// ============================================================================
//  mgpu_xessmfg / runtime / producer_limiter.h
//
//  **生产者侧组装**：把纯 RateLimiter + PublishGate 接到协议视图（PaceView）。
//  这就是旧仓所有限帧/心跳 bug 所在的接缝，这里做成无全局、可离线单测的类：
//
//    Step st = lim.on_frame(now_us, pace, presented_seq);
//    if (st.wait) 等到 st.wait_until_us 再发布;
//    发布后调用 lim.commit(now_us);   // 仅 engage 时推进
//
//  铁律：
//   · tick 由 k/refresh 本地推导；同值 set_tick 不重锚（RateLimiter 保证）。
//   · 心跳用"距上次 ack 的时长"，同一帧 ack 也算活（PublishGate 保证）。
//   · 不读 pace.gen 做任何重置（那是旧 bug：每 500ms 自增把限帧器清零）。
// ============================================================================
#pragma once
#include <cmath>
#include <cstdint>
#include "mgpu/core/rate_limiter.h"
#include "mgpu/core/publish_gate.h"
#include "mgpu/runtime/pace_view.h"

namespace mgpu::fg {

struct LimiterConfig {
    uint64_t ack_timeout_us = kAckTimeoutMs * 1000ull;   // 200ms
    // ★ 生产端持续"轻微欠供"：目标 = C·(1 − C/3600)（OptiScaler 的 VRR 目标，120Hz→116fps，约 3.3% 余量）。
    //   刚好越过 OptiScaler 判"贴着刷新率=被 cap、VRR 无效"的 ±3% 死区，损失小、又不因偶发超供丢帧。
    //   实现：把目标间隔放大 1/rs。rs = 1 − refresh/3600（随刷新率自适应，60→0.983 / 144→0.96）。
    bool     auto_headroom  = false;  // 默认关(保持库/单测精确 tick)；生产端显式开启
    double   rate_scale     = 1.0;    // 显式覆盖（<1 才生效）；1.0 = 走 auto
    bool     anti_burst     = true;   // 卡顿后不补发(永不快于目标)；消除速率冲高，默认开
};

class ProducerLimiter {
public:
    struct Step {
        bool     engage        = false;
        bool     wait          = false;
        uint64_t wait_until_us = 0;
    };

    explicit ProducerLimiter(LimiterConfig cfg = LimiterConfig{}) : cfg_(cfg) {
        lim_.set_anti_burst(cfg_.anti_burst);
    }

    Step on_frame(uint64_t now_us, const PaceView& pace, uint64_t presented_seq) {
        // 心跳：presented 前进即刷新时间戳（同一帧 ack 也刷新 -> Gate 判活）
        if (presented_seq != seen_presented_) {
            seen_presented_ = presented_seq;
            last_ack_us_    = now_us;
            ack_valid_      = true;
        }
        // 限帧器用 k：优先 df_lim_k(预限帧目标)，否则 pace.k。两者只影响限帧节拍，不影响 FG 的 MV。
        const uint32_t lk = (pace.lim_k >= 1u) ? pace.lim_k : (pace.k ? pace.k : 1u);
        // FG 目标间隔：lk*(1e6/refresh) µs，rs<1 时放大(=降速)；rs = 显式 rate_scale 或 auto(1−C/3600)。
        uint64_t fg_tick = 0ull;
        if (pace.valid && lk >= 1u && pace.refresh_hz >= 20u) {
            double rs = cfg_.rate_scale;
            if (rs >= 0.999) {
                if (cfg_.auto_headroom) {
                    rs = 1.0 - static_cast<double>(pace.refresh_hz) / 3600.0;
                    if (rs < 0.85) { rs = 0.85; }
                    if (rs > 1.0)  { rs = 1.0; }
                } else {
                    rs = 1.0;
                }
            }
            fg_tick = static_cast<uint64_t>(
                std::llround(1e6 * static_cast<double>(lk) /
                             (static_cast<double>(pace.refresh_hz) * rs)));
        }
        // ★ 独立"全程上限"（与 FG 流程解耦）：输出 ≤ cap_max_hz（任意状态，含 1X/菜单）。
        //   输出 = 输入×k ⇒ 输入须 ≤ cap/k ⇒ 最小间隔 = 1e6·k/cap。用 max(fg_tick, cap_tick) 取更慢者。
        const bool cap_on = (pace.cap_max_hz >= 20u);
        const uint64_t cap_tick = cap_on
            ? static_cast<uint64_t>(std::llround(1e6 * static_cast<double>(lk) /
                                                 static_cast<double>(pace.cap_max_hz)))
            : 0ull;
        const uint64_t tick_us = (fg_tick > cap_tick) ? fg_tick : cap_tick;
        if (tick_us > 0ull) { lim_.set_tick(tick_us); }
        // 诊断快照（供生产端每秒日志打印，定位"为什么是这个 tick"）。
        last_lk_ = lk; last_cap_hz_ = pace.cap_max_hz; last_fg_tick_ = fg_tick;
        last_cap_tick_ = cap_tick; last_tick_ = tick_us;
        last_auto_ = cfg_.auto_headroom;

        GateInput g{};
        g.pace_valid  = pace.valid;
        g.state       = to_fg_state(pace.state);
        g.ack_valid   = ack_valid_;
        g.now         = now_us;
        g.last_ack    = last_ack_us_;
        g.ack_timeout = cfg_.ack_timeout_us;

        const bool fg_engage = limiter_should_engage(g);      // Run/Measure + 心跳
        // 上限独立于状态：只要 cap 开了、pace 有效、心跳新鲜 → engage（1X/菜单也限）
        const bool ack_fresh = g.ack_valid &&
            (g.now < g.last_ack || (g.now - g.last_ack) < g.ack_timeout);
        const bool cap_engage = cap_on && g.pace_valid && ack_fresh;
        engage_ = fg_engage || cap_engage;

        Step s;
        s.engage = engage_;
        if (engage_ && !lim_.allow(now_us)) {
            s.wait          = true;
            s.wait_until_us = lim_.next();
        }
        return s;
    }

    // 发布成功后调用：仅在 engage 时推进限帧器（迟到 clamp，不 burst）。
    void commit(uint64_t now_us) { if (engage_) lim_.commit(now_us); }

    uint64_t tick_us() const { return lim_.tick(); }
    bool     engaged() const { return engage_; }
    // 诊断（上一帧 on_frame 的计算快照）。
    uint32_t last_lk()       const { return last_lk_; }
    uint32_t last_cap_hz()   const { return last_cap_hz_; }
    uint64_t last_fg_tick()  const { return last_fg_tick_; }
    uint64_t last_cap_tick() const { return last_cap_tick_; }
    uint64_t last_tick()     const { return last_tick_; }
    bool     last_auto()     const { return last_auto_; }
    uint64_t resets()        const { return lim_.resets(); }
    // 运行时设置：显式 <1 覆盖 auto；传 1.0（或非法）= 回到 auto（1 − refresh/3600）。
    void     set_rate_scale(double s) { cfg_.rate_scale = (s > 0.05 && s < 0.999) ? s : 1.0; }
    // 关掉 auto（回到精确钉 C/k，rate_scale 生效与否看上面的显式设置）。
    void     set_auto_headroom(bool on) { cfg_.auto_headroom = on; }
    // 换档 / 渲染尺寸事件等"真实重规划"时显式重锚（非常规路径）。
    void reseed() { lim_.reseed(); }

private:
    LimiterConfig cfg_;
    RateLimiter   lim_;
    uint64_t seen_presented_ = 0;
    uint64_t last_ack_us_    = 0;
    bool     ack_valid_      = false;
    bool     engage_         = false;
    uint32_t last_lk_       = 0;
    uint32_t last_cap_hz_   = 0;
    uint64_t last_fg_tick_  = 0;
    uint64_t last_cap_tick_ = 0;
    uint64_t last_tick_     = 0;
    bool     last_auto_     = false;
};

}  // namespace mgpu::fg
