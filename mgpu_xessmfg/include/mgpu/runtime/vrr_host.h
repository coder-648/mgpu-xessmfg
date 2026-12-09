// ============================================================================
//  mgpu_xessmfg / runtime / vrr_host.h
//
//  **VRR 宿主策略**（28_VRR_HOST 的 §28.7 / §28.8）：与 Win32/D3D 无关，可 Linux 单测。
//
//  只做三件事：
//    1. VRR 判定状态机（Unknown -> Probing -> Active / NoVrr）—— 输入是"一秒窗口"的
//       统计量（present p50/p99/max、声明输出率、实测输出率、DWM 合成周期）；
//    2. 呈现模式选择（V1=Present(1,0) / V2=Present(0,ALLOW_TEARING) / Immediate=Present(0,0)）；
//    3. VRR 带（band）与 D 的夹紧/档位区间（k ∈ [D·C_min/1000, D·C_max/1000]）。
//
//  ★ 纪律（27/28 反复强调）：
//    · **不能**用 WaitForVBlank 当判据（窗口化下它测 DWM 合成节奏，本机立即返回）；
//      唯一可信真值是显示器 OSD；本头里的所有判定都是**代理**，日志必须标注 proxy。
//    · 判定绝不能读自己的 present 间隔当"输入速率"（自激）；out_meas 只用于
//      "声明是否兑现"的比对，不反馈给节奏器。
// ============================================================================
#pragma once
#include <algorithm>
#include <cmath>
#include <cstdint>

#include "mgpu/core/contract.h"   // kKMin / kKMaxDefault

namespace mgpu::runtime {

// ------------------------------------------------------------------ 枚举 ----
enum class VrrState : uint32_t {
    Unknown = 0u,   // 刚启动，样本不足
    Probing = 1u,   // 已采样，等待"快/慢"两类证据之一连续成立
    Active  = 2u,   // 判定 VRR 生效（面板跟随输出）
    NoVrr   = 3u,   // 判定无 VRR（应回退）
};

enum class PresentMode : uint32_t {
    Vsync     = 0u,   // Present(1, 0)        —— 默认；VRR 下驱动延长 vblank
    Tearing   = 1u,   // Present(0, ALLOW_TEARING) —— 链必须带 flag
    Immediate = 2u,   // Present(0, 0)        —— 无 VRR 时的非阻塞回退（v3 的形态）
};

inline const char* vrr_state_name(VrrState s) {
    switch (s) {
    case VrrState::Probing: return "probing";
    case VrrState::Active:  return "active";
    case VrrState::NoVrr:   return "novrr";
    default:                return "unknown";
    }
}

inline const char* present_mode_name(PresentMode m) {
    switch (m) {
    case PresentMode::Tearing:   return "V2";
    case PresentMode::Immediate: return "immediate";
    default:                     return "V1";
    }
}

// DXGI_PRESENT_ALLOW_TEARING（本头保持平台无关，不 include dxgi）
inline constexpr uint32_t kPresentAllowTearing = 0x200u;

inline uint32_t present_sync(PresentMode m) { return (m == PresentMode::Vsync) ? 1u : 0u; }
inline uint32_t present_flags(PresentMode m, bool chain_has_tearing) {
    return (m == PresentMode::Tearing && chain_has_tearing) ? kPresentAllowTearing : 0u;
}

// ------------------------------------------------------------------ 配置 ----
struct VrrConfig {
    double c_max_hz = 120.0;     // 面板最大刷新
    double c_min_hz = 48.0;      // VRR 下沿（DXGI 不暴露：MGPU_VRR_MIN_HZ）
    uint32_t kmin = mgpu::fg::kKMin;
    uint32_t kmax = mgpu::fg::kKMaxDefault;

    // 判定阈值（28.7；初值，真机标定）
    double   present_active_ms = 3.0;    // p50 < 它 -> "快"（VRR）
    double   present_fixed_ms  = 6.0;    // p50 > 它 -> "慢"（固定刷新）
    uint32_t windows_to_probe  = 2u;     // Unknown -> Probing
    uint32_t windows_to_active = 3u;     // Probing -> Active（连续"快"）
    uint32_t windows_to_novrr  = 3u;     // Probing -> NoVrr（连续"慢"）
    uint32_t windows_to_drop   = 2u;     // Active  -> NoVrr（连续"慢"）

    double comp_tol_pct = 0.03;  // DWM 合成时钟"跟随"判据（旁证，不单独下结论）
    // 注：k=3 / D=26.32 时声明 114Hz，而固定 120Hz 面板的合成周期是 120Hz ——
    // 两者只差 5%，所以容差必须 ≤3%，否则这个代理恒为 true（永远"跟随"），失去意义。
    double band_tol_pct = 0.02;  // over_supply / lfc_risk 的容差
};

// ---------------------------------------------------------------- 一秒窗口 ----
struct VrrWindowSample {
    double   present_p50_ms = 0.0;   // 本秒 Present 调用耗时中位
    double   present_p99_ms = 0.0;
    double   present_max_ms = 0.0;
    double   out_decl_hz    = 0.0;   // k/D（host 声明）
    double   out_meas_hz    = 0.0;   // 1/p50(present 间隔)（实测，仅诊断）
    double   comp_period_ms = 0.0;   // DWM qpcRefreshPeriod；0 = 不可测
    double   D_ms           = 0.0;   // 本秒的 D 中位
    // ★ GetFrameStatistics 的**真实翻转**证据（比 present 耗时强得多）：
    //   flip_hz  = SyncRefreshCount 差分（面板实际扫描的帧数/秒）
    //   refresh_per_present = sync_delta / present_delta
    //     VRR 跟随   -> ≈ 1.0（每 present 恰好一次刷新）
    //     固定刷新   -> < 0.9（我们 present 90/s，面板仍扫 120/s）
    //   注意：只有"请求速率明显低于 C_max"时才有区分力（120/120 时恒为 1）。
    double   flip_hz             = 0.0;
    double   refresh_per_present = 0.0;
    // ★ 路线 A / D4（2026-12-08）：判据整改需要的两个输入
    //   `out_acq_hz` = **实际交付**率（acq×k）。原来的 `out_decl_hz` 是 `in×k`（抓帧率），
    //     宿主被 credit 顶住时它比真实交付高 → `flip ≈ out_decl` 的 ±10% 判据落进灰区，
    //     面板明明在跟随却被判 novrr（真机：out_decl=115 但真实 80）。
    //   `gated` = 有 GPU 侧门控在起作用（上游 flip queue 或我们的 gate）。
    //     有门控时 `present_p50` 变成"gate 让我们等多久"，**不能再当"面板是否跟随"的证据**
    //     （真机：present 4.3~18.6ms 全都会超过 6ms 的 slow 阈值）。
    double   out_acq_hz          = 0.0;
    bool     gated               = false;
    uint32_t k              = 1u;
    uint32_t presents       = 0u;    // 本秒成功 Present 次数
    uint32_t skipped        = 0u;    // 本秒跳过/失败次数
};

struct VrrWindowResult {
    VrrState    state  = VrrState::Unknown;
    PresentMode mode   = PresentMode::Vsync;
    bool changed   = false;   // 本窗发生了状态迁移
    bool force_off = false;
    bool comp_follow = false; // 旁证：DWM 合成周期 ≈ 声明输出率
    bool flip_vrr    = false; // 强证据：真实翻转 ≈ 每 present 一次（面板 1:1 跟随）
    bool flip_lfc    = false; // 强证据：面板 = 2× 我们（低于 C_min，LFC 复帧）
    bool flip_fixed  = false; // 强证据：真实翻转明显快于 present（面板固定）
    bool over_supply = false; // D/k < 1/C_max（超供：present 会排队）
    bool lfc_risk    = false; // D/k > 1/C_min（面板会倍帧）
    uint32_t k_band_lo = 0u;
    uint32_t k_band_hi = 0u;
};

// ------------------------------------------------------------ 纯函数：带 ----
// VRR 带：k ∈ [ceil(D·C_min/1000), floor(D·C_max/1000)]，再夹到 [kmin, kmax]。
// 区间塌缩（D 太极端）时返回 lo==hi，并把真实问题交给 over_supply/lfc_risk 标记。
inline void vrr_k_band(double D_ms, const VrrConfig& cfg, uint32_t& lo, uint32_t& hi) {
    const double cmin = (cfg.c_min_hz > 1.0) ? cfg.c_min_hz : 48.0;
    const double cmax = (cfg.c_max_hz > 1.0) ? cfg.c_max_hz : 120.0;
    const uint32_t kmin = std::max(1u, cfg.kmin);
    const uint32_t kmax = std::max(kmin, cfg.kmax);
    if (!(D_ms > 0.0)) { lo = kmin; hi = kmax; return; }
    // 1e-9 抵消浮点误差：D=1000/30 时 D*120/1000 可能是 3.9999999999999996，
    // 不做保护会得到 hi=3（少一档），与"整数比边界"的真实物理不符。
    const double klo = std::ceil(D_ms * cmin / 1000.0 - 1e-9);
    const double khi = std::floor(D_ms * cmax / 1000.0 + 1e-9);
    long a = static_cast<long>(klo > 0.0 ? klo : 0.0);
    long b = static_cast<long>(khi > 0.0 ? khi : 0.0);
    a = std::clamp<long>(a, static_cast<long>(kmin), static_cast<long>(kmax));
    b = std::clamp<long>(b, static_cast<long>(kmin), static_cast<long>(kmax));
    if (b < a) { b = a; }
    lo = static_cast<uint32_t>(a);
    hi = static_cast<uint32_t>(b);
}

// 延迟优先的档位：带内最小的 k（k 越小，批越短、延迟越低）。
inline uint32_t vrr_k_goal(double D_ms, const VrrConfig& cfg) {
    uint32_t lo = 0, hi = 0;
    vrr_k_band(D_ms, cfg, lo, hi);
    (void)hi;
    return lo;
}

// D 的物理夹紧：k/C_max ≤ D ≤ k/C_min。
inline double vrr_clamp_D(double D_ms, uint32_t k, const VrrConfig& cfg) {
    const double cmin = (cfg.c_min_hz > 1.0) ? cfg.c_min_hz : 48.0;
    const double cmax = (cfg.c_max_hz > 1.0) ? cfg.c_max_hz : 120.0;
    if (k < 1u) { k = 1u; }
    const double lo = static_cast<double>(k) * 1000.0 / cmax;
    const double hi = static_cast<double>(k) * 1000.0 / cmin;
    if (!(D_ms > 0.0)) { return lo; }
    return std::clamp(D_ms, lo, hi);
}

// D/k 是否越出 [1/C_max, 1/C_min]（带容差）。
inline bool vrr_over_supply(double D_ms, uint32_t k, const VrrConfig& cfg) {
    const double cmax = (cfg.c_max_hz > 1.0) ? cfg.c_max_hz : 120.0;
    const double interval = (k > 0u) ? D_ms / static_cast<double>(k) : D_ms;
    const double bound = 1000.0 / cmax;
    return interval < bound * (1.0 - std::fabs(cfg.band_tol_pct));
}

inline bool vrr_lfc_risk(double D_ms, uint32_t k, const VrrConfig& cfg) {
    const double cmin = (cfg.c_min_hz > 1.0) ? cfg.c_min_hz : 48.0;
    const double interval = (k > 0u) ? D_ms / static_cast<double>(k) : D_ms;
    const double bound = 1000.0 / cmin;
    return interval > bound * (1.0 + std::fabs(cfg.band_tol_pct));
}

// ---------------------------------------------------------------- 策略机 ----
class VrrPolicy {
public:
    explicit VrrPolicy(VrrConfig cfg = VrrConfig{}) : cfg_(cfg) { reset(); }

    void set_config(const VrrConfig& cfg) {
        cfg_ = cfg;
        windows_ = fast_windows_ = slow_windows_ = 0u;
        if (force_off_) { state_ = VrrState::NoVrr; }
        last_mode_ = effective_mode();
    }
    const VrrConfig& config() const { return cfg_; }

    void reset(VrrState s = VrrState::Unknown) {
        state_ = force_off_ ? VrrState::NoVrr : s;
        prev_state_ = state_;
        windows_ = fast_windows_ = slow_windows_ = revive_windows_ = 0u;
        last_mode_ = effective_mode();
    }

    VrrState state() const { return state_; }

    // 判定给出的模式（不含强制覆盖）
    PresentMode mode() const {
        // NoVrr -> Immediate（sync=0, flags=0）：与 v3 的 auto-fallback 同一形态。
        return (state_ == VrrState::NoVrr) ? PresentMode::Immediate : PresentMode::Vsync;
    }
    // 实际使用的模式：MGPU_VRR_PRESENT=2 时强制 V2（探针/AB 用）
    PresentMode effective_mode() const {
        return force_tearing_ ? PresentMode::Tearing : mode();
    }

    bool force_off() const { return force_off_; }
    void set_force_off(bool on) {
        force_off_ = on;
        if (on) { state_ = VrrState::NoVrr; }
        last_mode_ = effective_mode();
    }
    bool force_tearing() const { return force_tearing_; }
    void set_force_tearing(bool on) { force_tearing_ = on; last_mode_ = effective_mode(); }

    // 一秒一个窗口。返回本窗判定与派生标记（含状态迁移）。
    VrrWindowResult on_window(const VrrWindowSample& s);

private:
    static bool comp_follows(const VrrWindowSample& s, const VrrConfig& cfg) {
        if (!(s.comp_period_ms > 0.1) || !(s.out_decl_hz > 1.0)) { return false; }
        const double comp_hz = 1000.0 / s.comp_period_ms;
        const double tol = std::fabs(cfg.comp_tol_pct) * s.out_decl_hz;
        return std::fabs(comp_hz - s.out_decl_hz) <= tol;
    }

    VrrConfig   cfg_{};
    VrrState    state_         = VrrState::Unknown;
    VrrState    prev_state_    = VrrState::Unknown;
    uint32_t    windows_       = 0u;
    uint32_t    fast_windows_  = 0u;
    uint32_t    slow_windows_  = 0u;
    uint32_t    revive_windows_ = 0u;   // NoVrr 下连续 flip_vrr 计数（欠供后 VRR 迟介入 -> 复活）
    PresentMode last_mode_     = PresentMode::Vsync;
    bool        force_off_     = false;
    bool        force_tearing_ = false;
};

inline VrrWindowResult VrrPolicy::on_window(const VrrWindowSample& s) {
    VrrWindowResult r;
    const PresentMode prev_mode = last_mode_;

    // 旁证与带检查（与状态无关，每窗都算）
    r.comp_follow = comp_follows(s, cfg_);
    const double D = (s.D_ms > 0.0)
                         ? s.D_ms
                         : ((s.out_decl_hz > 1.0 && s.k > 0u)
                                ? (static_cast<double>(s.k) * 1000.0 / s.out_decl_hz)
                                : 0.0);
    const uint32_t k = (s.k > 0u) ? s.k : 1u;
    vrr_k_band(D, cfg_, r.k_band_lo, r.k_band_hi);
    r.over_supply = (D > 0.0) && vrr_over_supply(D, k, cfg_);
    r.lfc_risk    = (D > 0.0) && vrr_lfc_risk(D, k, cfg_);

    // ★ 强证据：真实翻转率（§25.6）。只有"请求速率明显低于 C_max"时才有区分力
    //   （120 请求 / 120 面板时恒为 1，判不出东西）。
    //   优先用**绝对值**（flip_hz vs 声明值 / C_max），比 rpp 比值更不含糊：
    //     flip ≈ 我们的输出率      -> 1:1 跟随（VRR）
    //     flip 钉在 C_max          -> 固定刷新（面板按自己的频率扫）
    //     flip 比我们快但没钉住    -> LFC 复帧（低于 VRR 下沿，倍数可以是 1.3~2.x）
    //   没有 flip_hz 时退回 rpp 比值（旧路径，保留兼容）。
    //   ★ 判据窗口放宽到 0.97·C：生产端 auto 目标 = C·(1−C/3600)（120→116，3.3% 下方），正好落在
    //     旧 0.95·C=114 之外而被误判 novrr；放宽后 116 才进 flip 判据。pinned 容差 5%→2%：116（3.3% 下方）
    //     不再算"贴 120"，才能判成 flip_vrr（面板已跟随降频）。
    // ★ 路线 A / D4：优先用**实际交付率**（acq×k）。宿主被 credit 顶住时 out_decl(=in×k)
    //   会比真实交付高 → `flip ≈ out_decl` 的 ±10% 判据落进灰区（真机 out_decl=115 / 真实 80）。
    const double delivered = (s.out_acq_hz > 1.0) ? s.out_acq_hz : s.out_decl_hz;
    const bool below_max = (delivered > 1.0) && (delivered < cfg_.c_max_hz * 0.97);
    if (below_max) {
        const double cmax = (cfg_.c_max_hz > 1.0) ? cfg_.c_max_hz : 120.0;
        if (s.flip_hz > 1.0) {
            // pinned 容差 2% → **3%**：117.8 vs 120 只差 1.8%，原来的 2% 会把它判成"钉死刷新"
            const bool pinned = (std::fabs(s.flip_hz - cmax) <= 0.03 * cmax);
            const bool equal  = (std::fabs(s.flip_hz - delivered) <= 0.10 * delivered);
            r.flip_vrr   = equal && !pinned;
            r.flip_fixed = pinned;
            r.flip_lfc   = !equal && !pinned && (s.flip_hz > delivered * 1.15);
        } else if (s.refresh_per_present > 1e-6) {
            const double rpp = s.refresh_per_present;
            r.flip_vrr   = (std::fabs(rpp - 1.0) <= 0.10);
            r.flip_lfc   = (rpp >= 1.20 && rpp < 2.80);
            r.flip_fixed = (rpp <= 0.90) || (rpp >= 2.80);
        }
    }

    if (force_off_) {
        state_ = VrrState::NoVrr;
    } else {
        // 时间证据（弱）先算，翻转证据（强）**覆盖**它：两者矛盾时以真实翻转为准。
        bool fast = false, slow = false;
        if (!s.gated) {
            // ★ D4：**有 GPU 侧门控时，present_p50 是"gate 让我们等多久"，不是"面板是否跟随"**。
            //   真机 β：present 4.3ms（< 6ms 但仍 > 3ms）、α：18.6ms —— 都会把 slow/fast 判错。
            //   门控期间只信翻转证据；翻转证据也不成立时保持原状态（不推进、不误降级）。
            fast = (s.present_p50_ms > 0.0) && (s.present_p50_ms < cfg_.present_active_ms);
            slow = (s.present_p50_ms > 0.0) && (s.present_p50_ms > cfg_.present_fixed_ms);
        }
        // ★ 超供时 Present 阻塞是**我们自己的错**（k/D > C_max，队列满），不能当成"VRR 没了"。
        //   实测：k=3 @42.9fps -> out_decl=128.8 > 120，present=17.7ms，旧逻辑直接切 immediate。
        if (r.over_supply) { fast = false; slow = false; }
        if (r.flip_vrr) { fast = true;  slow = false; }
        else if (r.flip_lfc) { fast = true; slow = false; }   // VRR 在跟随，只是低于下沿复帧
        else if (r.flip_fixed) { slow = true; fast = false; }
        switch (state_) {
        case VrrState::Unknown:
            if (++windows_ >= cfg_.windows_to_probe) {
                state_ = VrrState::Probing;
                windows_ = 0u;
            }
            break;
        case VrrState::Probing:
            if (fast) {
                ++fast_windows_; slow_windows_ = 0u;
                if (fast_windows_ >= cfg_.windows_to_active) {
                    state_ = VrrState::Active; fast_windows_ = 0u;
                }
            } else if (slow) {
                ++slow_windows_; fast_windows_ = 0u;
                if (slow_windows_ >= cfg_.windows_to_novrr) {
                    state_ = VrrState::NoVrr; slow_windows_ = 0u;
                }
            } else {
                fast_windows_ = slow_windows_ = 0u;   // 中间态：不推进
            }
            break;
        case VrrState::Active:
            if (slow) {
                ++slow_windows_;
                if (slow_windows_ >= cfg_.windows_to_drop) {
                    state_ = VrrState::NoVrr; slow_windows_ = 0u;
                }
            } else {
                slow_windows_ = 0u;
            }
            break;
        case VrrState::NoVrr:
            // ★ 欠供时面板要几秒才真正进入 VRR（前期 flip 仍钉 cmax，会被误判 fixed/slow 而锁死 novrr）。
            //   一旦出现强证据 flip_vrr（真实翻转跟随输出率），连续 windows_to_active 窗即**复活为 Active**，
            //   不再把 NoVrr 当终态（否则 flip 后来跟到 108 也不回头，见 2026-12 真机 0.90 日志）。
            if (r.flip_vrr) {
                if (++revive_windows_ >= cfg_.windows_to_active) {
                    state_ = VrrState::Active; revive_windows_ = 0u; slow_windows_ = 0u;
                }
            } else {
                revive_windows_ = 0u;
            }
            break;
        }
    }

    r.state     = state_;
    r.mode      = effective_mode();
    r.force_off = force_off_;
    r.changed   = (r.mode != prev_mode) || (r.state != prev_state_);
    prev_state_ = r.state;
    last_mode_  = r.mode;
    return r;
}

// ------------------------------------------------------- D 的慢跟随整形 ----
// 28.8.3：固定刷新版 PresentBudget 的 2% 死区在 VRR 下有害（会把振荡保留成刷新率跳变）。
// 这里改为慢跟随 + 双向限速；输出永远夹在 VRR 带内。
struct VrrBudgetConfig {
    double hold_ms      = 0.4;   // 死区：±0.4ms 内不动（稳态误差 ≤ hold_ms，≈1% 刷新率）
    double ramp_up_ms   = 0.30;  // 每批最多放宽
    double ramp_down_ms = 0.50;  // 每批最多收紧
};

class VrrBudget {
public:
    using Config = VrrBudgetConfig;

    void reset() { feed_ = 0.0; }
    double feed() const { return feed_; }

    // goal_ms 由调用方算：max(k/C_max, p50(W))；k 用于夹紧 VRR 带。
    double update(double goal_ms, uint32_t k, const VrrConfig& vcfg,
                  VrrBudgetConfig cfg = VrrBudgetConfig{}) {
        const double g = vrr_clamp_D(goal_ms, k, vcfg);
        if (!(feed_ > 0.0)) { feed_ = g; return feed_; }
        if (std::fabs(g - feed_) < cfg.hold_ms) { return feed_; }
        if (g > feed_) {
            feed_ = std::min(g, feed_ + cfg.ramp_up_ms);
        } else {
            feed_ = std::max(g, feed_ - cfg.ramp_down_ms);
        }
        feed_ = vrr_clamp_D(feed_, k, vcfg);
        return feed_;
    }

private:
    double feed_ = 0.0;
};

}  // namespace mgpu::runtime
