// ============================================================================
//  mgpu_xessmfg / src / runtime / fg_worker_win.cpp
//  ★ 2026-12-25（docs/rewrite/84 §4.3）：ConsumerWorker（W 端）状态机实现。
// ============================================================================
#ifdef _WIN32
#ifndef NOMINMAX
#define NOMINMAX
#endif
#include <windows.h>
#include <cstring>
#include "mgpu/runtime/fg_worker.h"

namespace mgpu::fg {

using namespace bus;

const char* FgWorker::state_name(uint32_t s) {
    switch (s) {
        case kInit: return "Init";
        case kHello: return "Hello";
        case kPrepare: return "Prepare";
        case kWaitingActive: return "WaitingActive";
        case kActive: return "Active";
        case kSuspended: return "Suspended";
        case kDrain: return "Drain";
        default: return "?";
    }
}

void FgWorker::ev_cb(void* u, const EvHdr& h, const void* p, uint32_t len) {
    static_cast<FgWorker*>(u)->on_ev(h, p, len);
}

bool FgWorker::start(const wchar_t* wlink, uint32_t sid, const Hooks& hooks, uint32_t ping_ms) {
    peer_.close();
    hooks_ = hooks;
    sid_ = sid;
    plan_id_ = 1u; gen_ = 0u; ready_gen_ = 0u;
    plan_sent_ = false; suspended_ = false; present_sent_ = false;
    exited_ = false; drained_ = false; exit_reason_ = kExitNone;
    cnt_ = Counters{};
    Peer::Config wc;
    wc.role = kRoleW;
    wc.ping_ms = ping_ms;
    wc.auto_ack = true; wc.auto_pong = true; wc.auto_resync = true;
    if (!peer_.start(wlink, wc, /*creator=*/false)) { return false; }   // S 是 S↔W 的 creator
    peer_.on_any(&FgWorker::ev_cb, this);
    t0_ = static_cast<uint64_t>(GetTickCount64());
    st_ = kHello;
    EvHello hi{};
    hi.proto_ver = kProtoVer; hi.role = kRoleW;
    hi.pid = static_cast<uint32_t>(GetCurrentProcessId());
    hi.instance = 3u; hi.sid = sid; hi.last_seq = 0u;
    (void)peer_.send_auto(kEvHello, &hi, sizeof(hi), sid);
    return true;
}

void FgWorker::send_plan() {
    if (hooks_.plan == nullptr) { return; }
    EvPlanUpdate pu{};
    pu.sid = sid_;
    uint32_t len = 0u, pace = 4u, plan_id = plan_id_;
    if (!hooks_.plan(hooks_.user, sid_, pu.plan, sizeof(pu.plan), &len, &pace, &plan_id)) { return; }
    if (len > sizeof(pu.plan)) { len = sizeof(pu.plan); }
    plan_id_ = plan_id;
    pu.plan_id = plan_id; pu.pace_k = pace; pu.plan_len = len;
    if (peer_.send_auto(kEvPlanUpdate, &pu, sizeof(pu), sid_) != 0u) {
        plan_sent_ = true; st_ = kPrepare;
    }
}

void FgWorker::send_worker_ready() {
    EvWorkerReady wr{};
    wr.sid = sid_;
    wr.pid = static_cast<uint32_t>(GetCurrentProcessId());
    wr.layout_gen = gen_;
    wr.plan_id = plan_id_;
    wr.xefg_ready = 1u;
    (void)peer_.send_auto(kEvWorkerReady, &wr, sizeof(wr), sid_);
    ready_gen_ = gen_;
    ++cnt_.worker_ready;
}

void FgWorker::begin_exit(uint32_t reason) {
    if (exited_) { return; }
    exit_reason_ = reason;
    EvWorkerExited ex{};
    ex.pid = static_cast<uint32_t>(GetCurrentProcessId());
    ex.code = 0u;
    ex.ran_ms = static_cast<uint32_t>(static_cast<uint64_t>(GetTickCount64()) - t0_);
    ex.reason = (reason == kExitStop) ? kRsnWorkerStop
              : (reason == kExitReject ? kRsnReject : kRsnSupExit);
    (void)peer_.send_auto(kEvWorkerExited, &ex, sizeof(ex), sid_);
    exited_ = true;
    st_ = kDrain;
}

void FgWorker::on_ev(const EvHdr& h, const void* p, uint32_t len) {
    switch (h.type) {
        case kEvHelloAck: {
            if (p == nullptr || len < sizeof(EvHelloAck)) { break; }
            const auto* a = static_cast<const EvHelloAck*>(p);
            if (a->accepted == 0) { begin_exit(kExitReject); }
            break;
        }
        case kEvPlanApplied: {
            if (p == nullptr || len < sizeof(EvPlanApplied)) { break; }
            const auto* ap = static_cast<const EvPlanApplied*>(p);
            if (ap->sid != sid_) { break; }
            if (ap->layout_gen != 0u) { gen_ = ap->layout_gen; }
            if (ap->plan_id != 0u) { plan_id_ = ap->plan_id; }
            if (st_ == kActive || st_ == kSuspended) { break; }   // 运行中换 gen 走 EvResetLayout
            if (ready_gen_ != gen_) { send_worker_ready(); }
            if (st_ == kHello || st_ == kPrepare) { st_ = kWaitingActive; }
            break;
        }
        case kEvResetLayout: {
            if (p == nullptr || len < sizeof(EvResetLayout)) { break; }
            const auto* rl = static_cast<const EvResetLayout*>(p);
            if (rl->sid != sid_) { break; }
            ++cnt_.reset_layout;
            if (hooks_.on_reset_layout != nullptr) {
                hooks_.on_reset_layout(hooks_.user, sid_, rl->gen, rl->w, rl->h);
            }
            if (rl->gen != 0u) { gen_ = rl->gen; }
            if (st_ != kDrain) { send_worker_ready(); }   // 重建完 → 再报 ready{gen}
            break;
        }
        case kEvSessionActive: {
            if (p == nullptr || len < sizeof(EvSessionActive)) { break; }
            const auto* sa = static_cast<const EvSessionActive*>(p);
            if (sa->sid != sid_) { break; }
            if (sa->layout_gen != 0u) { gen_ = sa->layout_gen; }
            const bool was = (st_ == kActive || st_ == kSuspended);
            st_ = kActive; suspended_ = false;
            if (!was) { present_sent_ = false; }   // 新一次 Active 边沿：允许再报一次首帧上屏
            ++cnt_.active;
            if (!was && hooks_.on_active != nullptr) { hooks_.on_active(hooks_.user, sid_, gen_); }
            break;
        }
        case kEvStreamPause: {
            if (p == nullptr || len < sizeof(EvStreamPause)) { break; }
            const auto* sp = static_cast<const EvStreamPause*>(p);
            if (sp->sid != sid_) { break; }
            suspended_ = true;
            if (st_ == kActive) { st_ = kSuspended; }
            ++cnt_.pause;
            if (hooks_.on_pause != nullptr) { hooks_.on_pause(hooks_.user, sid_, sp->reason); }
            break;
        }
        case kEvStreamResume: {
            if (p == nullptr || len < sizeof(EvStreamResume)) { break; }
            const auto* sr = static_cast<const EvStreamResume*>(p);
            if (sr->sid != sid_) { break; }
            suspended_ = false;
            if (st_ == kSuspended) { st_ = kActive; }
            ++cnt_.resume;
            if (hooks_.on_resume != nullptr) { hooks_.on_resume(hooks_.user, sid_); }
            break;
        }
        case kEvFlushHistory: {
            if (p == nullptr || len < sizeof(EvFlushHistory)) { break; }
            const auto* fh = static_cast<const EvFlushHistory*>(p);
            if (fh->sid != sid_) { break; }
            ++cnt_.flush;
            if (hooks_.on_flush != nullptr) { hooks_.on_flush(hooks_.user, sid_, fh->reason); }
            break;
        }
        case kEvResetXefg: {
            if (p == nullptr || len < sizeof(EvResetXefg)) { break; }
            const auto* rx = static_cast<const EvResetXefg*>(p);
            if (rx->sid != sid_) { break; }
            ++cnt_.reset_xefg;
            if (hooks_.on_reset_xefg != nullptr) {
                hooks_.on_reset_xefg(hooks_.user, sid_, rx->canvas_w, rx->canvas_h, rx->colour_mode);
            }
            break;
        }
        case kEvResetColour: {
            if (p == nullptr || len < sizeof(EvResetColour)) { break; }
            const auto* rc = static_cast<const EvResetColour*>(p);
            if (rc->sid != sid_) { break; }
            ++cnt_.reset_colour;
            if (hooks_.on_reset_colour != nullptr) {
                hooks_.on_reset_colour(hooks_.user, sid_, rc->codec, rc->colour_mode);
            }
            break;
        }
        case kEvSessionAssign: {
            // ★ 2026-12-26（P3 warm standby）：standby worker（sid=0）被 S 绑定到真实 sid →
            //   用新 sid 重走「Hello 之后」的 plan 上报（PlanUpdate{sid} → PlanApplied → WorkerReady）。
            if (p == nullptr || len < sizeof(EvSessionAssign)) { break; }
            const auto* as = static_cast<const EvSessionAssign*>(p);
            if (as->sid == 0u || sid_ == as->sid) { break; }
            sid_ = as->sid;
            if (as->layout_gen != 0u) { gen_ = as->layout_gen; }
            plan_sent_ = false;
            ready_gen_ = 0u;
            suspended_ = false;
            present_sent_ = false;
            if (st_ != kDrain) { st_ = kHello; send_plan(); }
            break;
        }
        case kEvWorkerStop: {
            if (p != nullptr && len >= sizeof(EvWorkerStop)) {
                const auto* ws = static_cast<const EvWorkerStop*>(p);
                ++cnt_.stop;
                if (hooks_.on_stop != nullptr) { hooks_.on_stop(hooks_.user, sid_, ws->reason); }
            }
            begin_exit(kExitStop);
            break;
        }
        case kEvBye: {
            begin_exit(kExitSupGone);
            break;
        }
        default:
            break;
    }
}

void FgWorker::notify_presented() {
    if (exited_ || drained_ || present_sent_ || sid_ == 0u) { return; }
    EvPresentReady pr{};
    pr.sid = sid_; pr.layout_gen = gen_;
    pr.pid = static_cast<uint32_t>(GetCurrentProcessId());
    pr.ms = static_cast<uint32_t>(static_cast<uint64_t>(GetTickCount64()) - t0_);
    if (peer_.send_auto(kEvPresentReady, &pr, sizeof(pr), sid_) != 0u) {
        present_sent_ = true;
    }
}

void FgWorker::pump(uint32_t timeout_ms) {
    if (exited_) {
        // Drain：把 EvWorkerExited 及其 ack 泵完再退出
        const uint32_t t = (timeout_ms > 5u) ? 5u : timeout_ms;
        (void)peer_.pump(t);
        if (peer_.unacked_count() == 0u) { drained_ = true; }
        return;
    }
    (void)peer_.pump(timeout_ms);
    if (st_ == kHello && !plan_sent_) { send_plan(); }
    if (peer_.peer_liveness() == 3u) { begin_exit(kExitSupGone); }
}

}  // namespace mgpu::fg
#endif  // _WIN32


