// ============================================================================
//  mgpu_xessmfg / runtime / consumer_control.h
//
//  **消费者侧组装**：把纯三态机 fsm_step + 唯一决策式 k_from_w 接到协议写回。
//  消费者是**唯一的决策者与时态所有者**；生产者只读 pace。
//
//  语义（与旧仓一致，但清爽）：
//   · 事件驱动：1X->FG 边沿 / 渲染尺寸变化 -> MEASURE；稳定或超时 -> DECIDE 一次 -> RUN。
//   · 1X / MEASURE 期间发布 k=1（生产者自由、供配对）；RUN 发布生效档位 k。
//   · pace.gen **只在 state/k 真的变化时 +1**（不再每 500ms 无条件自增——旧 bug 源头之一）。
// ============================================================================
#pragma once
#include <cstdint>
#include "mgpu_shared.h"
#include "mgpu/core/contract.h"
#include "mgpu/core/decide.h"
#include "mgpu/core/fsm.h"

namespace mgpu::fg {

struct ConsumerConfig {
    double   c_hz        = 120.0;   // 面板标称刷新率（决策用 C）
    double   out_min     = kOutMinDefault;
    uint32_t kmin        = kKMin;
    uint32_t kmax        = kKMaxDefault;
    uint32_t refresh_hz  = 120u;    // 发布给生产者的标称刷新率
};

struct ConsumerTickInput {
    uint64_t now_ms         = 0;
    bool     want_1x        = false;
    bool     size_event     = false;
    bool     measure_stable = false;
    bool     measure_timeout = false;
    double   w_ms           = 0.0;  // MEASURE 态的 work_p50（DECIDE 时采用）
    double   cap_lo_hz      = 0.0;  // DfSync.cap.lo（交付率）—— 档位区间下界用
    double   cap_hi_hz      = 0.0;  // DfSync.cap.hi（忙时反推）—— 上界用
};

struct ConsumerTickOutput {
    FgState  state         = FgState::OneX;
    bool     enter_measure = false;
    bool     decided       = false;   // 本拍做了 DECIDE（事件，不是稳态）
    uint32_t k             = kKMin;   // 决策目标档位（RUN 生效）
    bool     k_changed     = false;   // 换档（P4-3 的整体 reset 条件）
    bool     pace_dirty    = false;   // 需要 publish()
    uint32_t gen           = 0;
    uint32_t shift_gen     = 0;       // 换档世代（producer 据此重锚/清采样环）
};

class ConsumerControl {
public:
    explicit ConsumerControl(ConsumerConfig cfg = ConsumerConfig{}) : cfg_(cfg) {}

    // 面板网格时钟（消费者唯一拥有）：每拍更新，随 pace 一起发布。
    void set_clock(uint64_t qpc_period, uint64_t qpc_phase) {
        qpc_period_ = qpc_period;
        qpc_phase_  = qpc_phase;
    }

    ConsumerTickOutput tick(const ConsumerTickInput& in) {
        FsmInput fi;
        fi.want_1x         = in.want_1x;
        fi.size_event      = in.size_event;
        fi.measure_stable  = in.measure_stable;
        fi.measure_timeout = in.measure_timeout;
        fi.now_ms          = in.now_ms;

        const FsmOutput fo = fsm_step(fsm_, fi);
        state_ = fo.state;
        // I1：进入 MEASURE 必须清生产者采样环（shift_gen+1），否则 w 会混入
        // 测量前（FG/限帧仍在跑）的样本。
        if (fo.enter_measure) { ++shift_gen_; }

        const uint32_t prev_k = k_target_;
        if (fo.decide_now && in.w_ms > 0.2) {
            // 原版语义：w = 每输入帧 GPU 工作量；cap 区间内保持不动（迟滞）
            k_target_ = k_decide(in.w_ms, cfg_.c_hz, cfg_.out_min, cfg_.kmin, cfg_.kmax,
                                 k_target_, in.cap_lo_hz, in.cap_hi_hz);
        }
        const bool k_changed = (k_target_ != prev_k);

        ConsumerTickOutput o;
        o.state         = fo.state;
        o.enter_measure = fo.enter_measure;
        o.decided       = fo.decide_now;
        o.k             = k_target_;
        o.k_changed     = k_changed;

        // I5：换档 = 一次整体重置 —— shift_gen+1 让生产者重锚限帧器并清采样环。
        if (k_changed) { ++shift_gen_; }

        const uint32_t st = static_cast<uint32_t>(fo.state);
        if (st != last_state_ || k_target_ != last_k_) {
            ++gen_;
            last_state_ = st;
            last_k_     = k_target_;
            dirty_      = true;
        }
        o.pace_dirty = dirty_;
        o.gen        = gen_;
        o.shift_gen  = shift_gen_;
        return o;
    }

    // 把时态/档位/网格时钟发布到共享协议（gen 已在变化时 +1，最后写）。
    void publish(mgpu::DfSync& s) {
        s.pace.qpc_period = qpc_period_;
        s.pace.qpc_phase  = qpc_phase_;
        s.pace.refresh_hz = cfg_.refresh_hz;
        s.pace.state      = static_cast<uint32_t>(state_);
        // 1X / MEASURE 发布 k=1（生产者自由）；RUN 发布生效档位。
        s.pace.k          = (state_ == FgState::Run) ? k_target_ : 1u;
        s.pace.shift_gen  = shift_gen_;
        s.pace.valid      = mgpu::kDfPaceClockValid;
        s.pace.gen        = gen_;      // 最后写（读者做 gen 双读）
        dirty_ = false;
    }

    // 当前时态镜像 / 决策目标（诊断用）
    FgState  state()     const { return state_; }
    uint32_t k_target()  const { return k_target_; }
    uint32_t gen()       const { return gen_; }
    uint32_t shift_gen() const { return shift_gen_; }
    bool     dirty()     const { return dirty_; }
    const ConsumerConfig& config() const { return cfg_; }

    // ------------------------------------------------------------------
    // ★ §26.27 **固定档位模式**（MGPU_K != 0，不进三态机）：
    //   v2 之前把"发布 pace / credit 标志"整段写在 `if (k_auto)` 里，
    //   于是固定 k 时生产者看到的 pace.valid=0、df_credit_flags=0 ->
    //      · 限帧器永不 engage（engage=0，游戏不被限帧）
    //      · credit 判定消费者已死（live=0 / dead=1）-> 自由跑 -> lead=53
    //        -> 16 槽环被回绕覆盖 -> 消费者拿到旧帧 -> **画面冻结**
    //   这里给一个显式的固定档入口，让两种模式发布同一套协议字段。
    void set_fixed(uint32_t k) {
        state_ = FgState::Run;
        // ★★ 2026-12-13（**k 抖动 / "回落到 30" 的根因**）：
        //   `tick()` 每次都用 `fsm_step(fsm_, …)` 的结果覆盖 `state_`，
        //   而这里原来只改 `state_`、**没同步 fsm_.state** ⇒ 下一拍 tick 立刻
        //   把状态写回 OneX（实测 `[fsm] state=0` 永远是 0，即使 k_target=3 已生效）,
        //   于是 `host_pacing` 里 `over || state==Run` 的保护失效 → 每 50ms
        //   `set_pace_free()` → k 在 1/2/3 之间来回抖（用户看到 120→30→80）。
        //   ⇒ 落位固定档时必须把 FSM 一起推进到 Run，并标记"已决策过"，
        //     避免它再去 Measure/OneX 绕一圈。
        fsm_.state          = FgState::Run;
        fsm_.measure_active = false;
        fsm_.decided_once   = true;
        fsm_.onex_gated     = false;
        fsm_.quiet_active   = false;
        if (k < cfg_.kmin) { k = cfg_.kmin; }
        if (k > cfg_.kmax) { k = cfg_.kmax; }
        if (k_target_ != k) { k_target_ = k; ++gen_; }
        dirty_ = true;
    }

    // ★ S4（2026-12-08）：把发布态退回 **1X**，于是 `publish()` 写 `k=1` ⇒ 生产端不做限帧
    //   （consumer_control.h 的注释：\"1X / MEASURE 发布 k=1（生产者自由）\"）。
    //   用于弱反压 lane 且**未超供**时：那里我们要的是\"输入自由\"，只在 k·in > VRR_max 时才限帧。
    void set_pace_free() {
        // ★★ 2026-12-13：**只在真正切换时**才重置 FSM，否则调用方每 50ms 调一次会把
        //   `quiet_active` 一直清掉 ⇒ FSM 的 100ms 去抖永远完不成 ⇒ 永久粘在 1X
        //   （实测 `rate=60 k=1 out_in=0`：生产者被 credit 关停，画面是重复帧）。
        if (state_ != FgState::OneX) {
            state_ = FgState::OneX;
            ++gen_;
            fsm_.state          = FgState::OneX;
            fsm_.measure_active = false;
            fsm_.onex_gated     = false;
            fsm_.quiet_active   = false;   // 重新开始去抖（只此一次）
        }
        dirty_ = true;
    }

private:
    ConsumerConfig cfg_;
    FsmState  fsm_;
    FgState   state_      = FgState::OneX;
    uint32_t  k_target_   = kKMin;
    uint32_t  gen_        = 0;
    uint32_t  shift_gen_  = 0;
    uint64_t  qpc_period_ = 0;
    uint64_t  qpc_phase_  = 0;
    bool      dirty_      = true;            // 首次 tick 必发布初始时态
    uint32_t  last_state_ = 0xFFFFFFFFu;     // 哨兵：第一拍视为"变化"
    uint32_t  last_k_     = 0xFFFFFFFFu;
};

}  // namespace mgpu::fg
