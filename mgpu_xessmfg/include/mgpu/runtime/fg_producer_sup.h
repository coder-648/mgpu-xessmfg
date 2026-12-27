// ============================================================================
//  mgpu_xessmfg / include / mgpu / runtime / fg_producer_sup.h
//  ★ 2026-12-25（docs/rewrite/84 §4.1/§13）：ProducerSupervisor（P 端）状态机。
//
//  纯控制面：不碰 D3D/槽；只根据 游戏 FG 意图 / 证据 / 几何 发事件、维护状态与发布门。
//  可注入虚拟时钟（advance(now_ms)）→ 复现台可秒级验证 OffGrace / 1X 保活 / 回收。
//  对应 84 §4.1 的状态与边：Idle → OnQuiet → SessionRequested → Preparing → WaitingActive
//  → Active ⇄ (OffGrace) → Suspended → Quiescing → Idle；Relayout；WaitUser。
// ============================================================================
#pragma once
#include <cstdint>
#include "mgpu/runtime/fg_peer.h"

namespace mgpu::fg {

class ProducerSup {
public:
    enum State : uint32_t {
        kIdle = 0, kOnQuiet, kSessionRequested, kWaitUser, kPreparing,
        kWaitingActive, kActive, kSuspended, kRelayout, kQuiescing, kStateCount
    };
    // 发布门（84 §2.6 不变式 4）：None / 仅颜色 / 完整 FG
    enum PublishMode : uint32_t { kPubNone = 0, kPubColourOnly = 1, kPubFull = 2 };

    struct Config {
        uint32_t pid = 0, instance = 0;
        uint32_t on_quiet_ms = 600;            // SetOptions(eOn) 后的稳定窗
        uint32_t evidence_timeout_ms = 450;    // 无 FG 证据 → 视作 off（0 = 不判）
        uint32_t off_grace_ms = 1500;          // 抖动合并宽限（MGPU_FG_OFF_GRACE_MS）
        uint32_t standby_teardown_ms = 10000;  // 1X 保活回收（MGPU_FG_STANDBY_TEARDOWN_MS）
        uint32_t accept_timeout_ms = 1500;     // SessionRequest 重发
        uint32_t layout_settle_ms = 0;         // 拆旧后等 GPU 静默（真机 2000）
        uint32_t gpu_quiet_ms = 0;             // EvSessionEndAck 延迟（真机 2000）
        uint32_t ping_ms = 250;
        uint32_t game_w = 0, game_h = 0, out_w = 0, out_h = 0, fmt = 0, colour_space = 0;
    };

    struct Counters {
        uint32_t session_req = 0, accepted = 0, active = 0, session_end_sent = 0;
        uint32_t pause_sent = 0, resume_sent = 0, flush_sent = 0;
        uint32_t plan_applied = 0, plan_reused = 0;
        uint32_t grace_cancelled = 0, end_ack_sent = 0, relayout_req = 0;
    };

    bool start(const wchar_t* base_link, const Config& cfg);
    void close();
    bool running() const { return peer_.running(); }

    // ---- 游戏侧输入（对应 fg_governor 的 SetOptions / 证据 / 几何变化）----
    void set_game_fg(bool on);
    void fg_evidence();
    void geometry(uint32_t game_w, uint32_t game_h, uint32_t out_w, uint32_t out_h,
                  uint32_t fmt, uint32_t colour_space);
    // 用户开关（S 通过 EvUserEnabled 下发；也可本地注入）
    void set_user_enabled(bool on);

    // ---- 驱动 ----
    void advance(uint64_t now_ms);          // 状态机 + 定时器（可用虚拟时钟）
    uint32_t pump(uint32_t timeout_ms);     // peer.pump + advance(tick_ms())

    // ---- 对外状态 ----
    PublishMode publish_mode() const;
    bool allow_full() const { return publish_mode() == kPubFull; }
    bool allow_colour_only() const { return publish_mode() != kPubNone; }
    State state() const { return st_; }
    uint32_t sid() const { return sid_; }
    uint32_t layout_gen() const { return layout_gen_; }
    uint32_t active_gen() const { return active_gen_; }
    bool user_enabled() const { return user_enabled_; }
    const Counters& counters() const { return cnt_; }
    Peer& peer() { return peer_; }
    static const char* state_name(uint32_t s);

private:
    void on_ev(const bus::EvHdr& h, const void* p, uint32_t len);
    static void ev_cb(void* u, const bus::EvHdr& h, const void* p, uint32_t len);
    void send_end(uint32_t reason, bool i_initiate);
    void start_session();
    void enter_suspend();
    uint32_t alloc_sid();

    Peer peer_{};
    Config cfg_{};
    uint64_t clock_ = 0ull;
    State st_ = kIdle;
    bool want_fg_ = false;
    bool user_enabled_ = true;
    bool have_evidence_ = false;
    uint64_t last_evidence_ = 0ull;
    uint64_t on_quiet_until_ = 0ull;
    uint64_t grace_deadline_ = 0ull;          // 0 = 无（不在宽限中）
    uint64_t standby_deadline_ = 0ull;
    uint64_t accept_deadline_ = 0ull;
    uint64_t settle_deadline_ = 0ull;         // 0 = 无
    uint64_t end_ack_deadline_ = 0ull;        // S 发起 End → P 延迟 ack
    bool     waiting_s_ack_ = false;          // P 发起 End → 等 S 的 ack
    bool     pending_ready_ = false;          // 待发 ProducerReady
    uint32_t sid_ = 0u, sid_ctr_ = 0u;
    uint32_t layout_gen_ = 0u, active_gen_ = 0u;
    uint32_t plan_id_ = 0u, plan_len_ = 0u;
    bool     plan_valid_ = false;
    uint8_t  plan_[240]{};
    bool     pending_plan_ = false;
    Counters cnt_{};
};

}  // namespace mgpu::fg
