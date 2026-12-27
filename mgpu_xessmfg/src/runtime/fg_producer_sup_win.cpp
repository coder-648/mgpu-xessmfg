// ============================================================================
//  mgpu_xessmfg / src / runtime / fg_producer_sup_win.cpp
//  ★ 2026-12-25（docs/rewrite/84 §4.1）：ProducerSupervisor（P 端）状态机实现。
// ============================================================================
#ifdef _WIN32
#include <cstdio>
#include <cstring>
#include "mgpu/runtime/fg_producer_sup.h"

namespace mgpu::fg {

using namespace bus;

const char* ProducerSup::state_name(uint32_t s) {
    switch (s) {
        case kIdle: return "Idle";
        case kOnQuiet: return "OnQuiet";
        case kSessionRequested: return "SessionRequested";
        case kWaitUser: return "WaitUser";
        case kPreparing: return "Preparing";
        case kWaitingActive: return "WaitingActive";
        case kActive: return "Active";
        case kSuspended: return "Suspended";
        case kRelayout: return "Relayout";
        case kQuiescing: return "Quiescing";
        default: return "?";
    }
}

void ProducerSup::ev_cb(void* u, const EvHdr& h, const void* p, uint32_t len) {
    static_cast<ProducerSup*>(u)->on_ev(h, p, len);
}

bool ProducerSup::start(const wchar_t* base_link, const Config& cfg) {
    close();
    cfg_ = cfg;
    Peer::Config pc;
    pc.role = kRoleP;
    pc.pid = cfg.pid;
    pc.instance = cfg.instance;
    pc.ping_ms = cfg.ping_ms;
    pc.auto_ack = true; pc.auto_pong = true; pc.auto_resync = true;
    if (!peer_.start(base_link, pc, /*creator=*/true)) { return false; }
    peer_.on_any(&ProducerSup::ev_cb, this);
    clock_ = static_cast<uint64_t>(tick_ms());
    st_ = kIdle; sid_ = 0u; sid_ctr_ = 0u; layout_gen_ = 0u; active_gen_ = 0u;
    plan_valid_ = false; pending_ready_ = false; settle_deadline_ = 0ull;
    grace_deadline_ = 0ull; standby_deadline_ = 0ull; accept_deadline_ = 0ull;
    end_ack_deadline_ = 0ull; waiting_s_ack_ = false; pending_plan_ = false;
    want_fg_ = false; have_evidence_ = false; user_enabled_ = true;
    cnt_ = Counters{};
    EvHello hi{};
    hi.proto_ver = kProtoVer; hi.role = kRoleP;
    hi.pid = peer_.config().pid ? peer_.config().pid : 0u;
    hi.instance = peer_.config().instance; hi.sid = 0u; hi.last_seq = 0u;
    (void)peer_.send_auto(kEvHello, &hi, sizeof(hi), 0u);
    return true;
}

void ProducerSup::close() {
    peer_.close();
    st_ = kIdle; sid_ = 0u; plan_valid_ = false; pending_ready_ = false;
}

uint32_t ProducerSup::alloc_sid() {
    const uint32_t inst = (cfg_.instance != 0u) ? (cfg_.instance & 0xFFFu) : 1u;
    uint32_t s = (inst << 20) | ((++sid_ctr_) & 0xFFFFFu);
    if (s == 0u) { s = (inst << 20) | 1u; }
    return s;
}

void ProducerSup::fg_evidence() {
    have_evidence_ = true;
    last_evidence_ = clock_;
}

void ProducerSup::geometry(uint32_t game_w, uint32_t game_h, uint32_t out_w,
                           uint32_t out_h, uint32_t fmt, uint32_t colour_space) {
    cfg_.game_w = game_w; cfg_.game_h = game_h;
    cfg_.out_w = out_w; cfg_.out_h = out_h;
    cfg_.fmt = fmt; cfg_.colour_space = colour_space;
    if (st_ != kActive && st_ != kSuspended) { return; }
    EvGeometry g{};
    g.sid = sid_; g.gen = layout_gen_ + 1u;
    g.render_w = game_w; g.render_h = game_h;
    g.out_w = out_w; g.out_h = out_h;
    g.colour_space = colour_space; g.fmt = fmt;
    (void)peer_.send_auto(kEvGeometry, &g, sizeof(g), sid_);
    std::printf("[ev] who=P event=geometry_tx sid=%u t_us=%llu\n", sid_, (unsigned long long)bus::qpc_us());
    std::fflush(stdout);
}

void ProducerSup::set_user_enabled(bool on) { user_enabled_ = on; }

void ProducerSup::set_game_fg(bool on) {
    if (on) {
        want_fg_ = true;
        if (st_ == kActive) {
            if (grace_deadline_ != 0ull) { grace_deadline_ = 0ull; ++cnt_.grace_cancelled; }
        } else if (st_ == kSuspended) {
            EvStreamResume rs{}; rs.sid = sid_; rs.reason = kRsnResume;
            (void)peer_.send_auto(kEvStreamResume, &rs, sizeof(rs), sid_);
            ++cnt_.resume_sent;
            EvFlushHistory fh{}; fh.sid = sid_; fh.reason = kRsnResume;
            (void)peer_.send_auto(kEvFlushHistory, &fh, sizeof(fh), sid_);
            ++cnt_.flush_sent;
            st_ = kActive; grace_deadline_ = 0ull; standby_deadline_ = 0ull;
            std::printf("[ev] who=P event=resume_tx sid=%u t_us=%llu\n", sid_, (unsigned long long)bus::qpc_us());
            std::fflush(stdout);
        } else if (st_ == kOnQuiet) {
            on_quiet_until_ = clock_ + cfg_.on_quiet_ms;
        }
    } else {
        want_fg_ = false;
        if (st_ == kActive && grace_deadline_ == 0ull) {
            grace_deadline_ = clock_ + cfg_.off_grace_ms;
        }
    }
}

void ProducerSup::start_session() {
    sid_ = alloc_sid();
    st_ = kSessionRequested;
    accept_deadline_ = clock_ + cfg_.accept_timeout_ms;
    EvGameFgOn on{};
    on.reason = kRsnSetOptions;
    on.game_w = cfg_.game_w; on.game_h = cfg_.game_h;
    on.out_w = cfg_.out_w; on.out_h = cfg_.out_h;
    on.fmt = cfg_.fmt; on.colour_space = cfg_.colour_space;
    (void)peer_.send_auto(kEvGameFgOn, &on, sizeof(on), 0u);
    EvSessionRequest rq{}; rq.sid = sid_; rq.req_flags = 0u;
    (void)peer_.send_auto(kEvSessionRequest, &rq, sizeof(rq), sid_);
    ++cnt_.session_req;
    std::printf("[ev] who=P event=req_tx sid=%u t_us=%llu\n", sid_, (unsigned long long)bus::qpc_us());
    std::fflush(stdout);
}

void ProducerSup::enter_suspend() {
    EvGameFgOff off{}; off.sid = sid_; off.reason = kRsnSetOptions;
    (void)peer_.send_auto(kEvGameFgOff, &off, sizeof(off), sid_);
    EvStreamPause sp{}; sp.sid = sid_; sp.reason = kRsnSetOptions;
    (void)peer_.send_auto(kEvStreamPause, &sp, sizeof(sp), sid_);
    ++cnt_.pause_sent;
    EvFlushHistory fh{}; fh.sid = sid_; fh.reason = kRsnGame1x;
    (void)peer_.send_auto(kEvFlushHistory, &fh, sizeof(fh), sid_);
    ++cnt_.flush_sent;
    st_ = kSuspended;
    standby_deadline_ = clock_ + cfg_.standby_teardown_ms;
    std::printf("[ev] who=P event=pause_tx sid=%u t_us=%llu\n", sid_, (unsigned long long)bus::qpc_us());
    std::fflush(stdout);
}

void ProducerSup::send_end(uint32_t reason, bool i_initiate) {
    if (st_ == kQuiescing) { return; }
    EvSessionEnd e{}; e.sid = sid_; e.reason = reason; e.who = kRoleP;
    (void)peer_.send_auto(kEvSessionEnd, &e, sizeof(e), sid_);
    ++cnt_.session_end_sent;
    std::printf("[ev] who=P event=end_tx sid=%u t_us=%llu\n", sid_, (unsigned long long)bus::qpc_us());
    std::fflush(stdout);
    st_ = kQuiescing;
    grace_deadline_ = 0ull; standby_deadline_ = 0ull;
    if (i_initiate) { waiting_s_ack_ = true; end_ack_deadline_ = 0ull; }
}

ProducerSup::PublishMode ProducerSup::publish_mode() const {
    if (st_ == kActive && plan_valid_ && active_gen_ == layout_gen_ && layout_gen_ != 0u) {
        return kPubFull;
    }
    if (st_ == kSuspended || st_ == kRelayout) { return kPubColourOnly; }
    return kPubNone;
}

void ProducerSup::advance(uint64_t now_ms) {
    if (now_ms > clock_) { clock_ = now_ms; }
    // 证据超时视作 off（只在有证据历史时）
    if (cfg_.evidence_timeout_ms != 0u && st_ == kActive && grace_deadline_ == 0ull &&
        want_fg_ && have_evidence_ && clock_ > last_evidence_ + cfg_.evidence_timeout_ms) {
        grace_deadline_ = clock_ + cfg_.off_grace_ms;
    }
    // ★ 2026-12-25（84 §27）：want_fg_ == false 但还没武装 grace（例如 off 先于 ACTIVE / 取消后再次 off）
    if (st_ == kActive && !want_fg_ && grace_deadline_ == 0ull) {
        grace_deadline_ = clock_ + cfg_.off_grace_ms;
    }
    if ((st_ == kIdle || st_ == kWaitUser) && want_fg_ && user_enabled_) {
        st_ = kOnQuiet;
        on_quiet_until_ = clock_ + cfg_.on_quiet_ms;
    }
    if (st_ == kOnQuiet) {
        if (!want_fg_) {
            st_ = kIdle;
        } else if (clock_ >= on_quiet_until_ &&
                   (cfg_.evidence_timeout_ms == 0u ||
                    (have_evidence_ && clock_ <= last_evidence_ + cfg_.evidence_timeout_ms))) {
            start_session();
        }
    }
    if (st_ == kSessionRequested && accept_deadline_ != 0ull && clock_ >= accept_deadline_) {
        EvSessionRequest rq{}; rq.sid = sid_;
        (void)peer_.send_auto(kEvSessionRequest, &rq, sizeof(rq), sid_);
        ++cnt_.session_req;
        accept_deadline_ = clock_ + cfg_.accept_timeout_ms;
    }
    if (pending_ready_ && settle_deadline_ != 0ull && clock_ >= settle_deadline_) {
        pending_ready_ = false; settle_deadline_ = 0ull;
        EvProducerReady pr{}; pr.sid = sid_; pr.plan_id = plan_id_; pr.layout_gen = layout_gen_;
        pr.w = cfg_.out_w; pr.h = cfg_.out_h;
        (void)peer_.send_auto(kEvProducerReady, &pr, sizeof(pr), sid_);
        if (sid_ != 0u) {
            std::printf("[ev] who=P event=producer_ready_tx sid=%u gen=%u t_us=%llu\n", sid_, layout_gen_, (unsigned long long)bus::qpc_us());
            std::fflush(stdout);
        }
        if (st_ == kPreparing) { st_ = kWaitingActive; }
    }
    if (st_ == kActive && grace_deadline_ != 0ull && clock_ >= grace_deadline_) { enter_suspend(); }
    // ★ 2026-12-27（Wuchang 地图传送/载入）：证据超时触发的 Suspended（want_fg_ 仍为 true，游戏没调 eOff）
    //   在证据恢复后立刻同 sid resume（不必等 End 重建会话 / 600ms on_quiet）。真实 eOff 时 want_fg_=false，不会走这里。
    if (st_ == kSuspended && want_fg_ && user_enabled_ && have_evidence_ &&
        (cfg_.evidence_timeout_ms == 0u || clock_ <= last_evidence_ + cfg_.evidence_timeout_ms)) {
        EvStreamResume rs{}; rs.sid = sid_; rs.reason = kRsnResume;
        (void)peer_.send_auto(kEvStreamResume, &rs, sizeof(rs), sid_);
        ++cnt_.resume_sent;
        EvFlushHistory fh{}; fh.sid = sid_; fh.reason = kRsnResume;
        (void)peer_.send_auto(kEvFlushHistory, &fh, sizeof(fh), sid_);
        ++cnt_.flush_sent;
        st_ = kActive; grace_deadline_ = 0ull; standby_deadline_ = 0ull;
        std::printf("[ev] who=P event=resume_tx sid=%u t_us=%llu (evidence)\n",
                    sid_, (unsigned long long)bus::qpc_us());
        std::fflush(stdout);
    }
    if (st_ == kSuspended && standby_deadline_ != 0ull && clock_ >= standby_deadline_) {
        send_end(kEndIdle, true);
    }
    if (!user_enabled_ && (st_ == kActive || st_ == kSuspended)) { send_end(kEndUserOff, true); }
    if (st_ == kQuiescing && end_ack_deadline_ != 0ull && clock_ >= end_ack_deadline_) {
        EvSessionEndAck a{}; a.sid = sid_; a.gpu_idle_ms = cfg_.gpu_quiet_ms;
        (void)peer_.send_auto(kEvSessionEndAck, &a, sizeof(a), sid_);
        ++cnt_.end_ack_sent;
        end_ack_deadline_ = 0ull; st_ = kIdle; sid_ = 0u;
    }
}

uint32_t ProducerSup::pump(uint32_t timeout_ms) {
    const uint32_t n = peer_.pump(timeout_ms);
    advance(static_cast<uint64_t>(tick_ms()));
    return n;
}

void ProducerSup::on_ev(const EvHdr& h, const void* p, uint32_t len) {
    switch (h.type) {
        case kEvSessionAccept: {
            if (p == nullptr || len < sizeof(EvSessionAccept)) { break; }
            const auto* a = static_cast<const EvSessionAccept*>(p);
            if (st_ == kSessionRequested && a->sid == sid_) {
                st_ = kPreparing; accept_deadline_ = 0ull; ++cnt_.accepted;
            }
            break;
        }
        case kEvSessionReject: {
            if (p == nullptr || len < sizeof(EvSessionReject)) { break; }
            const auto* rj = static_cast<const EvSessionReject*>(p);
            if (rj->sid != sid_) { break; }
            if (rj->reason == kRsnUserOff) {
                st_ = kWaitUser;
            } else {
                st_ = kIdle; sid_ = 0u; want_fg_ = false;
            }
            accept_deadline_ = 0ull;
            break;
        }
        case kEvPlanUpdate: {
            if (p == nullptr || len < sizeof(EvPlanUpdate)) { break; }
            const auto* pu = static_cast<const EvPlanUpdate*>(p);
            if (pu->sid == 0u && sid_ != 0u) {
                // ★ 2026-12-26（85 §16 / P3 增强）：活动会话期间 hot standby 的 plan 握手 ——
                //   不动会话 plan/状态/[ev] 指标；plan 相同则静默回 reused=1（让备用 worker 完成 Ready）。
                uint32_t plen = pu->plan_len;
                if (plen > sizeof(plan_)) { plen = sizeof(plan_); }
                const bool hsame = plan_valid_ && plen == plan_len_ &&
                                   (plen == 0u || std::memcmp(plan_, pu->plan, plen) == 0);
                if (hsame) {
                    EvPlanApplied ap{};
                    ap.sid = 0u; ap.plan_id = pu->plan_id; ap.layout_gen = layout_gen_;
                    ap.reused = 1u; ap.w = cfg_.out_w; ap.h = cfg_.out_h;
                    (void)peer_.send_auto(kEvPlanApplied, &ap, sizeof(ap), 0u);
                    EvProducerReady pr{};
                    pr.sid = 0u; pr.plan_id = ap.plan_id; pr.layout_gen = layout_gen_;
                    pr.w = cfg_.out_w; pr.h = cfg_.out_h;
                    (void)peer_.send_auto(kEvProducerReady, &pr, sizeof(pr), 0u);
                }
                break;
            }
            if (pu->sid != sid_) { break; }
            uint32_t plen = pu->plan_len;
            if (plen > sizeof(plan_)) { plen = sizeof(plan_); }
            // ★ 2026-12-27（85 §18）：会话结束（EndAck）后缓存 plan 仍保留 → 同内容下个会话直接 reused=1，
            //   不再走 layout_settle_ms(2000ms) 等 ProducerReady（长 off 暖备恢复的 active 2.2s → ~0）。
            const bool same = (plan_valid_ || plan_len_ > 0u) && plen == plan_len_ &&
                              (plen == 0u || std::memcmp(plan_, pu->plan, plen) == 0);
            uint32_t reused = 0u;
            if (same) {
                reused = 1u; ++cnt_.plan_reused;
                plan_valid_ = true;
            } else {
                if (plen > 0u) { std::memcpy(plan_, pu->plan, plen); }
                plan_len_ = plen; plan_valid_ = true; ++layout_gen_;
                ++cnt_.plan_applied;
            }
            plan_id_ = pu->plan_id;
            EvPlanApplied ap{};
            ap.sid = sid_; ap.plan_id = pu->plan_id; ap.layout_gen = layout_gen_;
            ap.reused = reused; ap.w = cfg_.out_w; ap.h = cfg_.out_h;
            (void)peer_.send_auto(kEvPlanApplied, &ap, sizeof(ap), sid_);
            if (sid_ != 0u) {   // ★ 2026-12-26（P3）：standby(sid=0) 的 plan 握手不发 [ev]（不污染时延指标）
                std::printf("[ev] who=P event=plan_applied_tx sid=%u gen=%u t_us=%llu\n", sid_, layout_gen_, (unsigned long long)bus::qpc_us());
                std::fflush(stdout);
            }
            const uint32_t settle = reused ? 0u : cfg_.layout_settle_ms;
            if (settle == 0u) {
                EvProducerReady pr{};
                pr.sid = sid_; pr.plan_id = plan_id_; pr.layout_gen = layout_gen_;
                pr.w = cfg_.out_w; pr.h = cfg_.out_h;
                (void)peer_.send_auto(kEvProducerReady, &pr, sizeof(pr), sid_);
                if (sid_ != 0u) {
                    std::printf("[ev] who=P event=producer_ready_tx sid=%u gen=%u t_us=%llu\n", sid_, layout_gen_, (unsigned long long)bus::qpc_us());
                    std::fflush(stdout);
                }
                if (st_ == kPreparing) { st_ = kWaitingActive; }
            } else {
                pending_ready_ = true; settle_deadline_ = clock_ + settle;
            }
            break;
        }
        case kEvSessionActive: {
            if (p == nullptr || len < sizeof(EvSessionActive)) { break; }
            const auto* sa = static_cast<const EvSessionActive*>(p);
            if (sa->sid != sid_) { break; }
            if (sa->layout_gen != 0u) { layout_gen_ = sa->layout_gen; }
            active_gen_ = layout_gen_;
            st_ = kActive; grace_deadline_ = 0ull; standby_deadline_ = 0ull;
            // ★ 2026-12-25（84 §27）：进入 ACTIVE 时若 game FG 已经 wants off（off 早于 ACTIVE 到达），
            //   立即武装 OffGrace —— 否则这次 off 会被吞掉（ev_long_off_teardown 首轮 off 即此）
            if (!want_fg_) { grace_deadline_ = clock_ + cfg_.off_grace_ms; }
            pending_ready_ = false;
            ++cnt_.active;
            std::printf("[ev] who=P event=active_rx sid=%u gen=%u t_us=%llu\n", sid_, layout_gen_, (unsigned long long)bus::qpc_us());
            std::fflush(stdout);
            break;
        }
        case kEvResetLayout: {
            if (p == nullptr || len < sizeof(EvResetLayout)) { break; }
            const auto* rl = static_cast<const EvResetLayout*>(p);
            if (rl->sid != sid_) { break; }
            if (rl->gen != 0u) { layout_gen_ = rl->gen; }
            st_ = kRelayout; ++cnt_.relayout_req;
            // 新布局应用：EvPlanApplied{reused=0} → EvProducerReady（84 §3.4）
            {
                EvPlanApplied ap{};
                ap.sid = sid_; ap.plan_id = plan_id_; ap.layout_gen = layout_gen_;
                ap.reused = 0u; ap.w = cfg_.out_w; ap.h = cfg_.out_h;
                (void)peer_.send_auto(kEvPlanApplied, &ap, sizeof(ap), sid_);
            }
            if (cfg_.layout_settle_ms == 0u) {
                EvProducerReady pr{};
                pr.sid = sid_; pr.plan_id = plan_id_; pr.layout_gen = layout_gen_;
                pr.w = cfg_.out_w; pr.h = cfg_.out_h;
                (void)peer_.send_auto(kEvProducerReady, &pr, sizeof(pr), sid_);
            } else {
                pending_ready_ = true; settle_deadline_ = clock_ + cfg_.layout_settle_ms;
            }
            break;
        }
        case kEvSessionEnd: {
            if (p == nullptr || len < sizeof(EvSessionEnd)) { break; }
            const auto* se = static_cast<const EvSessionEnd*>(p);
            if (se->sid != sid_) { break; }
            if (st_ == kQuiescing && waiting_s_ack_) { break; }   // 自己发起的：等 ack
            st_ = kQuiescing; waiting_s_ack_ = false;
            end_ack_deadline_ = clock_ + cfg_.gpu_quiet_ms;
            break;
        }
        case kEvSessionEndAck: {
            if (p == nullptr || len < sizeof(EvSessionEndAck)) { break; }
            const auto* ea = static_cast<const EvSessionEndAck*>(p);
            if (waiting_s_ack_ && ea->sid == sid_) {
                waiting_s_ack_ = false; st_ = kIdle; sid_ = 0u;
                // ★ 2026-12-27（85 §18）：保留 plan_/plan_valid_/layout_gen_（同 plan 下个会话 reused=1）；
                //   不同 plan 内容不等 → 仍走新布局（layout_gen_+1 + layout_settle）。
                active_gen_ = 0u;
            }
            break;
        }
        case kEvUserEnabled: {
            if (p == nullptr || len < sizeof(EvUserEnabled)) { break; }
            const auto* ue = static_cast<const EvUserEnabled*>(p);
            user_enabled_ = (ue->on != 0u);
            break;
        }
        case kEvBye: {
            st_ = kIdle; sid_ = 0u; waiting_s_ack_ = false; want_fg_ = false;
            plan_valid_ = false; layout_gen_ = 0u; active_gen_ = 0u;
            break;
        }
        default:
            break;
    }
}

}  // namespace mgpu::fg
#endif  // _WIN32



