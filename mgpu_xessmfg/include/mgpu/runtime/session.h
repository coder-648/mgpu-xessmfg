// ============================================================================
//  mgpu_xessmfg / runtime / session.h
//
//  **会话 / 角色 / 动作表** —— 把"生产者(独立运行 or 连接运行)"与"消费者(只有连接
//  运行)"的**生命周期**，和"1X/MEASURE/RUN"的**模式**拆成两条正交的轴；再把每个
//  (生命周期 × 模式) 映射成一组**执行器动作**(cap / 限帧 tick / k / FG / 采集 / 发布 / 反压)。
//
//  设计动机（见 docs/rewrite/33_ROLE_SESSION_CONTROL_PLANE.md）：
//    · 握手只是"连接生命周期"的入口，散落的 if 不够；需要显式的 状态机 + 动作表。
//    · 生产者是**自治节点**：没有消费者时必须能独立跑(Standalone)，且**绝不能**被限帧
//      （这是旧 test_runtime/test_integration 的 1X 自由跑契约）。
//    · 消费者是**只能连接运行**的端点：它拥有面板时钟，是输出目标(cap/k/模式)的权威。
//      自治在生产者(节点)，权威在消费者(控制面) —— 两个不同的轴，同时成立。
//
//  本头是**纯核**（无 Windows、无全局、可在 Linux 单测），与 fsm.h / consumer_control.h
//  同一纪律：状态 + 输入 -> 新状态 + 输出（含动作），两侧运行时只消费输出。
// ============================================================================
#pragma once
#include <cstdint>
#include "mgpu/core/contract.h"
#include "mgpu/runtime/pace_view.h"   // PaceView / to_fg_state；内部含 mgpu_shared.h(DfSync)

namespace mgpu::fg {

// ---------------------------------------------------------------- 角色
enum class Role : uint32_t { Producer = 0u, Consumer = 1u };

// ---------------------------------------------------------------- 生命周期（连接态）
// 生产者：自治角色，可独立运行。
enum class ProducerPhase : uint32_t {
    Boot         = 0u,   // 传输未就绪（mapping/heap 未建）
    Standalone   = 1u,   // 无消费者 / 租约过期 -> **自由跑**（绝不限帧）
    Attached     = 2u,   // 见到消费者会话，基线(上限/初始 k/动作)未 ack
    ConnectedRun = 3u,   // 已 ack，按消费者 pace/cap 服务
};

// 消费者：只能连接运行（必须先有生产者）。
enum class ConsumerPhase : uint32_t {
    Searching    = 0u,   // 找不到生产者 / magic 不合法：空闲
    Handshaking  = 1u,   // 已写基线(cap/k_init/action) + hs_req++，等 ack
    ConnectedRun = 2u,   // 已 ack：拥有面板时钟，跑模式 FSM(1X/MEASURE/RUN)
};

// ---------------------------------------------------------------- 模式（数据面执行态）
// 与 pace.state 的 0/1/2 同值；只在 ConnectedRun 内有效。
enum class Mode : uint32_t { OneX = 0u, Measure = 1u, Run = 2u };

inline Mode to_mode(uint32_t st) {
    if (st == kStateRun)     return Mode::Run;
    if (st == kStateMeasure) return Mode::Measure;
    return Mode::OneX;
}

// 相位/角色/模式名字（日志 / OSD 用；纯核，可离线单测）。
inline const char* to_string(Role r) {
    return (r == Role::Consumer) ? "Consumer" : "Producer";
}
inline const char* to_string(ProducerPhase p) {
    switch (p) {
        case ProducerPhase::Boot:         return "Boot";
        case ProducerPhase::Standalone:   return "Standalone";
        case ProducerPhase::Attached:     return "Attached";
        case ProducerPhase::ConnectedRun: return "ConnectedRun";
    }
    return "?";
}
inline const char* to_string(ConsumerPhase p) {
    switch (p) {
        case ConsumerPhase::Searching:    return "Searching";
        case ConsumerPhase::Handshaking:  return "Handshaking";
        case ConsumerPhase::ConnectedRun: return "ConnectedRun";
    }
    return "?";
}
inline const char* to_string(Mode m) {
    switch (m) {
        case Mode::OneX:    return "1X";
        case Mode::Measure: return "Measure";
        case Mode::Run:     return "Run";
    }
    return "?";
}

// ---------------------------------------------------------------- 动作（执行器集合）
// 一次"状态"对执行器的完整意图。0 / false = 该执行器不动 / 解除。
//   这正是旧代码里散落在 ProducerLimiter / ConsumerControl / 握手块里的那些位。
struct Actuation {
    uint32_t out_cap_hz     = 0u;     // 全程输出上限 cap_max_hz（会话常量，0=关）
    uint64_t in_tick_us     = 0u;     // 限帧最小发布间隔（0=不 engage）
    uint32_t k              = 1u;     // 输出倍率
    bool     fg_on          = false;  // XeFG 是否在生成
    bool     capture_on     = false;  // 消费者是否抓取/产生 w（只 MEASURE）
    bool     publish_on     = false;  // 生产者是否发布槽
    bool     backpressure   = false;  // credit 反压是否开（RUN）
    bool     limiter_engage = false;  // 是否对游戏 Present 限帧（Standalone 必须为 false）
};

// ---------------------------------------------------------------- 会话档位（握手基线）
// 消费者在握手时确定、生产者据此执行；cap 是**会话常量**，模式切换不改它。
struct SessionProfile {
    uint32_t cap_hz     = 0u;    // 全程输出上限（0=关）
    uint32_t refresh_hz = 120u;  // 面板标称刷新率 C
    uint32_t k_init     = 1u;    // 握手初始倍率：**进 FG/RUN 前恒为 1**（k>1 只在 RUN 由 FSM 提升）
    uint32_t action     = 1u;    // 0=FG（进 measure/run），1=1X（仅 cap 限）
};

// ---------------------------------------------------------------- tick 计算（与 ProducerLimiter 一致）
// rs<1 放大间隔(=降速)；auto: 1 − C/3600（120→0.9667，即输出 ~116）。夹在 [0.85,1]。
inline double effective_rate_scale(double rate_scale, uint32_t refresh_hz) {
    double rs = rate_scale;
    if (rs >= 0.999) {
        rs = 1.0 - static_cast<double>(refresh_hz) / 3600.0;
    }
    if (rs < 0.85) { rs = 0.85; }
    if (rs > 1.0)  { rs = 1.0; }
    return rs;
}

// FG 目标间隔：k*(1e6/C)/rs。
inline uint64_t fg_tick_us(uint32_t k, uint32_t refresh_hz, double rs) {
    if (k < 1u || refresh_hz < 20u || rs <= 0.0) { return 0u; }
    return static_cast<uint64_t>(
        static_cast<double>(1e6) * static_cast<double>(k) /
        (static_cast<double>(refresh_hz) * rs) + 0.5);
}

// 上限间隔：k*(1e6/cap)。输出 = 输入×k ≤ cap ⇒ 输入间隔 ≥ 1e6·k/cap。
inline uint64_t cap_tick_us(uint32_t k, uint32_t cap_hz) {
    if (k < 1u || cap_hz < 20u) { return 0u; }
    return static_cast<uint64_t>(
        static_cast<double>(1e6) * static_cast<double>(k) /
        static_cast<double>(cap_hz) + 0.5);
}

// ---------------------------------------------------------------- 动作表
// 生产者：根据生命周期 + 模式 生成动作。Standalone 恒不 engage（自由跑契约）。
// rate_scale 语义与 ProducerLimiter 相同：<1 显式覆盖，>=1 走 auto。
inline Actuation producer_actuation(ProducerPhase phase, Mode mode,
                                    const PaceView& pace, const SessionProfile& prof,
                                    double rate_scale = 1.0) {
    Actuation a;
    switch (phase) {
        case ProducerPhase::Boot:
        case ProducerPhase::Standalone:
            // 独立运行：不发布、不采集、**不限帧**（不被消费者 pace 影响）。
            a.k = 1u;
            a.limiter_engage = false;
            return a;
        case ProducerPhase::Attached: {
            // 基线已应用但未 ack：只按 cap + 初始 k 限帧（output ≤ cap）。
            const uint32_t k   = (prof.k_init ? prof.k_init : 1u);
            const uint32_t cap = prof.cap_hz;
            a.out_cap_hz = cap;
            a.k          = k;
            a.publish_on = true;
            a.fg_on      = (prof.action == 0u);
            a.capture_on = false;
            a.backpressure = false;
            a.in_tick_us = cap_tick_us(k, cap);
            a.limiter_engage = (a.in_tick_us > 0u);
            return a;
        }
        case ProducerPhase::ConnectedRun:
        default: {
            // 连接运行：按 pace(state,k) 与会话 cap 服务。cap 来自 profile（会话常量）。
            const uint32_t C    = (pace.refresh_hz ? pace.refresh_hz : prof.refresh_hz);
            const uint32_t cap  = (prof.cap_hz ? prof.cap_hz : pace.cap_max_hz);
            const uint32_t k    = (pace.k ? pace.k : 1u);
            const Mode     m    = pace.valid ? to_mode(pace.state) : mode;   // pace 权威，缺省用入参
            const double   rs   = effective_rate_scale(rate_scale, C);
            const uint64_t fgt  = fg_tick_us(k, C, rs);
            const uint64_t capt = cap_tick_us(k, cap);
            a.out_cap_hz   = cap;
            a.k            = k;
            a.in_tick_us   = (fgt > capt) ? fgt : capt;
            a.fg_on        = (m != Mode::OneX);
            a.capture_on   = (m == Mode::Measure);
            a.publish_on   = true;
            a.backpressure = (m == Mode::Run);
            a.limiter_engage = (a.in_tick_us > 0u);
            return a;
        }
    }
}

// 消费者：握手基线"打算"施加的动作（用于日志/断言；消费者本身不限帧，只发布 profile）。
inline Actuation consumer_baseline_actuation(const SessionProfile& prof) {
    Actuation a;
    const uint32_t k   = (prof.k_init ? prof.k_init : 1u);
    const uint32_t cap = prof.cap_hz;
    a.out_cap_hz   = cap;
    a.k            = k;
    a.fg_on        = (prof.action == 0u);
    a.capture_on   = false;
    a.publish_on   = true;
    a.backpressure = false;
    a.in_tick_us   = cap_tick_us(k, cap);
    a.limiter_engage = (a.in_tick_us > 0u);
    return a;
}

// ---------------------------------------------------------------- 租约（心跳判活）
// 心跳 / 会话令牌已在协议里：消费者写 hb_consumer_ms，生产者写 hb_producer_ms。
// 会话变化（consumer_session / generation）由调用方在别处比较后作为 session_changed 传入。
struct PeerLease {
    bool     seen   = false;   // 曾经收到过心跳（会话建立过）
    bool     fresh  = false;   // 在 lease_ms 内仍新鲜（= 在线）
    uint64_t age_ms = 0;       // 距上次心跳的毫秒数（回退取 0）
};

inline PeerLease read_consumer_lease(const mgpu::DfSync& s, uint64_t now_ms,
                                     uint64_t lease_ms = kPeerLeaseMs) {
    PeerLease l;
    if (s.hb_consumer_ms == 0u) { return l; }
    l.seen   = true;
    l.age_ms = (now_ms >= s.hb_consumer_ms) ? (now_ms - s.hb_consumer_ms) : 0u;
    l.fresh  = (l.age_ms <= lease_ms);
    return l;
}

inline PeerLease read_producer_lease(const mgpu::DfSync& s, uint64_t now_ms,
                                     uint64_t lease_ms = kPeerLeaseMs) {
    PeerLease l;
    const uint64_t hb = s.hb_producer_ms;
    if (hb != 0u) {
        l.seen   = true;
        l.age_ms = (now_ms >= hb) ? (now_ms - hb) : 0u;
        l.fresh  = (l.age_ms <= lease_ms);
        return l;
    }
    // 无 hb_producer_ms 时退回 publication 水位（老生产者只写 pub_seq）。
    if (s.pub_seq != 0u) { l.seen = true; l.fresh = true; }
    return l;
}

// ---------------------------------------------------------------- 生产者会话机（长连接 / 切换稳定）
// 把双卡握手当成**长连接**：Standalone(独立跑) --消费者出现稳定--> Attached --ack+pace稳定-->
//   ConnectedRun；消费者断开(心跳过期)过 grace -> 回 Standalone 等下次连接。
//
// **切换纪律（关键）**：不是"条件一到立即跳"。每次切换要求目标条件**持续稳定**一段
//   (attach/connect/detach 各自的 settle)，且**提交后最小保持 hold** 才允许下一次切换；
//   上升**逐级**(Standalone→Attached→ConnectedRun 不跳级)，下降(→Standalone/Boot)随时安全。
//   这样心跳抖动/瞬时断连不会引起相位抖动，也不会"动作没落稳就切下一步"。
struct ProducerSession {
    ProducerPhase phase            = ProducerPhase::Boot;   // 已提交的相位
    ProducerPhase pending          = ProducerPhase::Boot;   // 正在趋向的目标
    uint64_t      pending_since_ms = 0u;                    // 目标开始计时（0=无）
    uint64_t      committed_ms     = 0u;                    // 上次提交时刻
    bool          committed_once    = false;

    struct Input {
        uint64_t  now_ms          = 0u;
        bool      transport_ready = true;   // mapping/heap 是否就绪
        PeerLease consumer;
        bool      hs_acked        = false;  // hs_ack == hs_req 已观察到
        bool      pace_valid      = false;  // pace.valid == kDfPaceClockValid
        uint64_t  attach_settle_ms  = kAttachSettleMs;   // 在线持续此久才进 Attached
        uint64_t  connect_settle_ms = kConnectSettleMs;  // ack+pace 持续此久才进 ConnectedRun
        uint64_t  detach_grace_ms   = kDetachGraceMs;    // 失联持续此久才回 Standalone
        uint64_t  hold_ms           = kPhaseHoldMs;      // 提交后最小保持
    };
    struct Output {
        ProducerPhase phase    = ProducerPhase::Boot;
        bool          changed  = false;
        bool          detached = false;  // 本次由(Attached/ConnectedRun)降到 Standalone（必须解除限帧/停拷贝）
        bool          settling = false;  // 正在向 pending 过渡（尚未提交，动作还未落稳）
    };

    // 由条件直接推出的"理想相位"（不含逐级/消抖）。
    static ProducerPhase raw_desired(const Input& in) {
        if (!in.transport_ready) { return ProducerPhase::Boot; }
        if (!in.consumer.fresh)  { return ProducerPhase::Standalone; }
        if (in.hs_acked && in.pace_valid) { return ProducerPhase::ConnectedRun; }
        return ProducerPhase::Attached;
    }
    // 逐级：上升一次只走一步；下降(→Standalone/Boot)随时允许。
    static ProducerPhase step_toward(ProducerPhase cur, ProducerPhase desire) {
        if (desire == cur) { return cur; }
        if (desire == ProducerPhase::Standalone || desire == ProducerPhase::Boot) { return desire; }
        if (cur == ProducerPhase::Boot || cur == ProducerPhase::Standalone) { return ProducerPhase::Attached; }
        return ProducerPhase::ConnectedRun;   // Attached -> ConnectedRun
    }
    uint64_t settle_for(ProducerPhase target, const Input& in) const {
        switch (target) {
            case ProducerPhase::Standalone:   return (phase == ProducerPhase::Boot) ? 0u : in.detach_grace_ms;
            case ProducerPhase::Attached:     return in.attach_settle_ms;
            case ProducerPhase::ConnectedRun: return in.connect_settle_ms;
            case ProducerPhase::Boot:         return 0u;
        }
        return 0u;
    }

    Output step(const Input& in) {
        Output o;
        const ProducerPhase target = step_toward(phase, raw_desired(in));

        // 已稳定在当前相位：取消任何 pending。
        if (target == phase) {
            pending = phase; pending_since_ms = 0u;
            o.phase = phase;
            return o;
        }
        // 目标变化 -> 重新计时（条件回退会自然取消上一条 pending）。
        if (target != pending) { pending = target; pending_since_ms = (in.now_ms ? in.now_ms : 1u); }

        const uint64_t held = (in.now_ms >= pending_since_ms) ? (in.now_ms - pending_since_ms) : 0u;
        const uint64_t since_commit = (in.now_ms >= committed_ms) ? (in.now_ms - committed_ms) : 0u;
        const bool hold_ok = (!committed_once) || (since_commit >= in.hold_ms);
        o.settling = true;
        if (held >= settle_for(pending, in) && hold_ok) {
            const ProducerPhase from = phase;
            phase = pending;
            committed_ms = (in.now_ms ? in.now_ms : 1u);
            committed_once = true;
            pending = phase; pending_since_ms = 0u;
            o.changed = true;
            // detached 仅表示"曾经连上过、随后掉线"：只从 Attached/ConnectedRun 落到 Standalone 才算；
            // Boot->Standalone（初始进入独立态）不算 detached。
            o.detached = ((from == ProducerPhase::Attached || from == ProducerPhase::ConnectedRun) &&
                          phase == ProducerPhase::Standalone);
            o.settling = false;
        }
        o.phase = phase;
        return o;
    }
};

// ---------------------------------------------------------------- 消费者会话机（长连接 / 切换稳定）
// 只能连接运行：无生产者 -> Searching；生产者稳定在线 -> Handshaking(发基线)；ack 稳定 -> ConnectedRun；
// 生产者失联过 grace -> 回 Searching。与生产者同一套**切换纪律**：逐级 + 消抖 settle + 提交后 hold，
// 心跳抖动不会让消费者在 Searching<->Handshaking 反复横跳。
struct ConsumerSession {
    ConsumerPhase phase            = ConsumerPhase::Searching;   // 已提交
    ConsumerPhase pending          = ConsumerPhase::Searching;   // 正在趋向
    uint64_t      pending_since_ms = 0u;
    uint64_t      committed_ms     = 0u;
    bool          committed_once    = false;
    uint64_t      hs_since_ms       = 0u;   // 握手起算（重发用）

    struct Input {
        uint64_t  now_ms     = 0u;
        PeerLease producer;
        bool      ack_seen   = false;   // 已看到生产者 hs_ack==hs_req
        uint64_t  producer_settle_ms = kAttachSettleMs;   // 生产者在线持续此久才开始握手
        uint64_t  connect_settle_ms  = kConnectSettleMs;  // ack 持续此久才进 ConnectedRun
        uint64_t  detach_grace_ms    = kDetachGraceMs;    // 失联持续此久才回 Searching
        uint64_t  hold_ms            = kPhaseHoldMs;      // 提交后最小保持
        uint64_t  timeout_ms         = kHandshakeTimeoutMs; // 握手重发超时
    };
    struct Output {
        ConsumerPhase phase         = ConsumerPhase::Searching;
        bool          changed       = false;
        bool          send_baseline = false;  // 需要写 cap/k_init/action 并 hs_req++（进入握手 / 超时重发）
        bool          ready_to_run  = false;  // 刚进入 ConnectedRun（可启动模式 FSM）
        bool          settling      = false;  // 正在过渡（尚未提交）
    };

    static ConsumerPhase raw_desired(const Input& in) {
        if (!in.producer.fresh) { return ConsumerPhase::Searching; }
        if (in.ack_seen)        { return ConsumerPhase::ConnectedRun; }
        return ConsumerPhase::Handshaking;
    }
    static ConsumerPhase step_toward(ConsumerPhase cur, ConsumerPhase desire) {
        if (desire == cur) { return cur; }
        if (desire == ConsumerPhase::Searching) { return ConsumerPhase::Searching; }   // 下降随时安全
        if (cur == ConsumerPhase::Searching)    { return ConsumerPhase::Handshaking; }
        return ConsumerPhase::ConnectedRun;    // Handshaking -> ConnectedRun（ConnectedRun 不回退到 Handshaking）
    }
    uint64_t settle_for(ConsumerPhase target, const Input& in) const {
        switch (target) {
            case ConsumerPhase::Searching:    return (phase == ConsumerPhase::Searching) ? 0u : in.detach_grace_ms;
            case ConsumerPhase::Handshaking:  return in.producer_settle_ms;
            case ConsumerPhase::ConnectedRun: return in.connect_settle_ms;
        }
        return 0u;
    }

    Output step(const Input& in) {
        Output o;
        const ConsumerPhase target = step_toward(phase, raw_desired(in));

        // 已稳定在当前相位：取消 pending；握手态下按超时重发基线。
        if (target == phase) {
            pending = phase; pending_since_ms = 0u;
            o.phase = phase;
            if (phase == ConsumerPhase::Handshaking && !in.ack_seen) {
                if (hs_since_ms == 0u) { hs_since_ms = (in.now_ms ? in.now_ms : 1u); }
                const uint64_t age = (in.now_ms >= hs_since_ms) ? (in.now_ms - hs_since_ms) : 0u;
                if (age >= in.timeout_ms) { o.send_baseline = true; hs_since_ms = (in.now_ms ? in.now_ms : 1u); }
            }
            return o;
        }
        if (target != pending) { pending = target; pending_since_ms = (in.now_ms ? in.now_ms : 1u); }
        const uint64_t held = (in.now_ms >= pending_since_ms) ? (in.now_ms - pending_since_ms) : 0u;
        const uint64_t since_commit = (in.now_ms >= committed_ms) ? (in.now_ms - committed_ms) : 0u;
        const bool hold_ok = (!committed_once) || (since_commit >= in.hold_ms);
        o.settling = true;
        if (held >= settle_for(pending, in) && hold_ok) {
            phase = pending;
            committed_ms = (in.now_ms ? in.now_ms : 1u);
            committed_once = true;
            pending = phase; pending_since_ms = 0u;
            o.changed = true;
            o.settling = false;
            if (phase == ConsumerPhase::Handshaking) {
                o.send_baseline = true; hs_since_ms = (in.now_ms ? in.now_ms : 1u);
            } else if (phase == ConsumerPhase::ConnectedRun) {
                o.ready_to_run = true;
            }
        }
        o.phase = phase;
        return o;
    }
};

}  // namespace mgpu::fg

