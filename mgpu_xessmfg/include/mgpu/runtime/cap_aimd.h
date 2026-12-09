// ============================================================================
//  mgpu_xessmfg / runtime / cap_aimd.h
//
//  **cap 的 AIMD 能力跟踪器**（纯核、无平台依赖、Linux 可单测）。
//
//  背景（2026-12-08 结论，见 docs/design/ROUTE_A_FLIPMETER_ALGO.md §16）：
//    输出要恒定 `out = C·η`，输入必须被锁在场景能力**下界**上。
//    但"能力"在 cap 生效时**测不到**（输入被钉住了），
//    全量放开采样会带来 17~40% 超供（present 20~40ms + 静默丢帧，实测 15% 时间劣化）。
//    可行解：**用 cap 自己做探针**（AIMD，与 TCP 拥塞控制同构）——
//      · 只在"cap 正在绑定"（输入顶在 cap 上）时才探，说明确实有余量可测；
//      · 探针只 +5%、只持续 0.5s、每 10s 一次 ⇒ 最坏丢 ~3 帧（0.25% 占空比）；
//      · 探针没跟上 ⇒ 立刻回退 ×0.97，并把该次实测记为能力下界 L。
//
//  与 FSR3 棘轮的关系：
//    FSR3 的 `I ≥ mean₁₀ − k·Δ` 是**单边**钳位 ⇒ 只降不升（永久停在会话最差时刻）。
//    本模块补上它缺的另一半：**非对称**——
//      · 下界 `L` 快速跟随（跌落立即）
//      · 上界（cap）只在"有证据（pinned）"时才小步上探
// ============================================================================
#ifndef MGPU_RUNTIME_CAP_AIMD_H
#define MGPU_RUNTIME_CAP_AIMD_H

#include <algorithm>
#include <cstdint>

namespace mgpu::runtime {

struct CapAimdConfig {
    double  probe_gain     = 1.05;   // 探针 +5%（步长要小：k 是 33% 粒度，cap 才是细调节）
    double  backoff        = 0.97;   // 探针失败回退 -3%
    int64_t probe_hold_ns  = 500000000LL;    // 探针持续 0.5s
    int64_t probe_every_ns = 10000000000LL;  // 周期 10s
    double  pinned_ratio   = 0.98;   // in ≥ cap×0.98 视为"cap 在绑定"（= 有富余可探）
    double  follow_ratio   = 0.98;   // 探针期间 in ≥ probe×0.98 视为"跟上了"
    double  cap_min_hz     = 20.0;   // 安全钳制
    double  cap_max_hz     = 200.0;
};

class CapAimd {
public:
    struct Output {
        double cap_hz     = 0.0;   // 当前允许的输入上限（发布给 producer）
        bool   probing    = false; // 是否在探针中
        bool   grew       = false; // 本次窗口确认了上探（cap 已抬）
        bool   shrank     = false; // 本次窗口回退了
        bool   pinned     = false; // 输入正顶在 cap 上（= cap 是绑定约束）
        double in_hz      = 0.0;   // 本次窗口实测输入速率
        double lo_hz      = 0.0;   // 能力下界估计 L（未 pin 时的慢速下界）
        double hi_hz      = 0.0;   // 能力上界估计 U（pin 时证明"至少这么快"）
        double headroom   = 0.0;   // U/L 之比（1.0 = 无余量）
    };

    explicit CapAimd(CapAimdConfig cfg = CapAimdConfig{}) : cfg_(cfg) {}

    // 初始 cap（= MEASURE 给的保守值，例如 C·η/k_hi）。
    void SetCap(double hz) {
        cap_hz_ = Clamp(hz);
        pre_probe_hz_ = cap_hz_;
        probing_ = false;
        probe_until_ns_ = 0;
        next_probe_ns_ = 0;
        probe_backoff_ = 1.0;
    }

    // 每个统计窗口一次。in_hz = 本窗实测输入速率。
    Output OnWindow(int64_t now_ns, double in_hz) {
        Output o;
        o.in_hz = in_hz;
        if (in_hz <= 0.0) { Fill(&o); return o; }

        // ---- 1) 估计 L（能力下界）：只在"没被 cap 顶住"时采，慢速释放 ----
        const bool pinned = (in_hz >= cap_hz_ * cfg_.pinned_ratio);
        if (!pinned) {
            lo_hz_ = (lo_hz_ <= 0.0) ? in_hz : lo_hz_ + (in_hz - lo_hz_) / 8.0;   // 快跟
        } else {
            lo_hz_ = (lo_hz_ <= 0.0) ? cap_hz_ : lo_hz_ + (cap_hz_ - lo_hz_) / 64.0; // 慢放
            if (cap_hz_ > hi_hz_) hi_hz_ = cap_hz_;                               // 上界证据
        }
        o.pinned = pinned;

        // ---- 2) 探针状态机 ----
        if (probing_) {
            if (now_ns >= probe_until_ns_) {
                // 收尾：探针期间跟上了就保留，否则**只回退到探针前、不额外降**。
                //   ★ 2026-12-08 真机教训：原来失败时再 ×backoff，而探针在真能力附近几乎必失败
                //   ⇒ cap 每窗 −3% 一路螺旋下滑（36.5 → 35.4 → 34.3 …），out 被自己压死。
                if (in_hz >= cap_hz_ * cfg_.follow_ratio) {
                    o.grew = true;
                    probe_backoff_ = 1.0;                      // 成功 ⇒ 探针间隔复位
                } else {
                    cap_hz_ = Clamp(pre_probe_hz_);            // 纯回退，无衰减
                    o.shrank = true;
                    probe_backoff_ = (std::min)(probe_backoff_ * 2.0, 8.0);   // 间隔指数退避（≤64s）
                    lo_hz_ = (lo_hz_ <= 0.0) ? cap_hz_ : lo_hz_ + (cap_hz_ - lo_hz_) / 2.0;
                }
                probing_ = false;
                next_probe_ns_ = now_ns + int64_t(double(cfg_.probe_every_ns) * probe_backoff_);
            }
        } else if (now_ns >= next_probe_ns_ && pinned) {
            // 只有"确有余量"（cap 正在绑定）时才探
            pre_probe_hz_ = cap_hz_;
            cap_hz_ = Clamp(cap_hz_ * cfg_.probe_gain);
            probing_ = true;
            probe_until_ns_ = now_ns + cfg_.probe_hold_ns;
            if (next_probe_ns_ == 0) next_probe_ns_ = now_ns;   // 首个窗口允许起探
        }

        Fill(&o);
        return o;
    }

    double Cap()  const { return cap_hz_; }
    double Lo()   const { return lo_hz_; }
    double Hi()   const { return hi_hz_; }
    bool   Probing() const { return probing_; }
    void Reset() { lo_hz_ = hi_hz_ = 0.0; probing_ = false; probe_until_ns_ = next_probe_ns_ = 0; }

private:
    double Clamp(double hz) const {
        if (hz < cfg_.cap_min_hz) return cfg_.cap_min_hz;
        if (hz > cfg_.cap_max_hz) return cfg_.cap_max_hz;
        return hz;
    }
    void Fill(Output* o) const {
        o->cap_hz   = cap_hz_;
        o->probing  = probing_;
        o->lo_hz    = lo_hz_;
        o->hi_hz    = hi_hz_;
        o->headroom = (lo_hz_ > 0.0 && hi_hz_ > 0.0) ? (hi_hz_ / lo_hz_) : 1.0;
    }

    CapAimdConfig cfg_{};
    double  cap_hz_{0.0};
    double  pre_probe_hz_{0.0};
    double  lo_hz_{0.0}, hi_hz_{0.0};
    bool    probing_{false};
    int64_t probe_until_ns_{0}, next_probe_ns_{0};
    double  probe_backoff_{1.0};   // 探针间隔倍数（失败翻倍，成功复位）
};

}  // namespace mgpu::runtime

#endif  // MGPU_RUNTIME_CAP_AIMD_H
