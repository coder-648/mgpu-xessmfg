// ============================================================================
//  mgpu_xessmfg / runtime / session_registry.h
//
//  **多 worker 会话成员表 + 数据面绑定**（33 §7 纯核骨架）：leader(=消费者)聚合 N 个 worker，
//  每个成员绑定一条数据通道（`mgpu::DfSync`，与真实双卡同一结构），leader 统一 `sweep()` 读写。
//
//  角色与视图：
//    · 每个成员在 **leader 侧**持有一条 `ConsumerSession`（leader 通过该通道观测 worker 的存活/握手/连接）。
//      —— 用 ConsumerSession 而非 ProducerSession：worker 掉线时 leader 的视图才能正确回到 Searching。
//    · `sweep(now)` 对每个已绑定成员：写(hb_consumer/cap/基线 pace/hs_req)、读(hb_producer/hs_ack)、
//      推进该成员会话；然后按 TaskType 能力把 required 分派给在线成员。
//    · `healthy()` = required 里每个任务位都被某个 **ConnectedRun** 成员覆盖（leader 可运行判据）。
//    · 扩展解耦在成员表：加/减/失联一个 worker 只影响它自己。
//
//  纯核：无 Windows / 无全局；`mgpu::DfSync` 由 vendored shared 头提供（platform-free，可离线单测）。
// ============================================================================
#pragma once
#include <cstdint>
#include <atomic>
#include "mgpu/runtime/session.h"   // ConsumerSession / Actuation / SessionProfile / read_producer_lease / Role
#include "mgpu_shared.h"            // mgpu::DfSync（数据通道）

namespace mgpu::fg {

// TaskType：worker 能提供的"任务能力"位。
inline constexpr uint32_t kTaskFgInterp      = 1u << 0;   // 帧生成插值（主任务）
inline constexpr uint32_t kTaskSpatialUp     = 1u << 1;   // 空间上采样
inline constexpr uint32_t kTaskColourConvert = 1u << 2;   // 颜色转换
inline constexpr uint32_t kTaskUiSynth       = 1u << 3;   // UI 合成
inline constexpr uint32_t kTaskAll           = 0xFu;
inline constexpr uint32_t kTaskRequiredDefault = kTaskFgInterp;

inline constexpr uint32_t kMaxMembers = 8u;

// 一个会话成员（worker）。每个成员在 leader 侧持有一条会话视图 + 可选的数据通道。
struct SessionMember {
    bool            used   = false;
    uint32_t        id     = 0u;
    Role            role   = Role::Producer;
    uint32_t        tasks  = 0u;   // 声明能力位（TaskType）
    uint32_t        bound  = 0u;   // leader 当前分配给它的任务位（⊆ tasks，仅在线成员被绑）
    ConsumerSession sess;          // leader 侧对该 worker 的握手/存活视图
    mgpu::DfSync*   ch     = nullptr;  // 绑定的数据通道（leader 读写；nullptr=未绑）
    uint32_t        hs_last = 0u;      // leader 上次发起的 hs_req（诊断）
};

class SessionRegistry {
public:
    void set_profile(const SessionProfile& p) { profile_ = p; }
    const SessionProfile& profile() const { return profile_; }
    void set_required(uint32_t tasks) { required_ = tasks; rebind(); }
    uint32_t required() const { return required_; }

    int add(uint32_t id, Role role, uint32_t tasks) {
        if (find(id) >= 0) { return -1; }
        for (uint32_t i = 0; i < kMaxMembers; ++i) {
            if (!m_[i].used) {
                m_[i] = SessionMember{};
                m_[i].used = true; m_[i].id = id; m_[i].role = role; m_[i].tasks = tasks;
                rebind();
                return static_cast<int>(i);
            }
        }
        return -1;
    }
    bool remove(uint32_t id) {
        const int i = find(id);
        if (i < 0) { return false; }
        m_[static_cast<uint32_t>(i)] = SessionMember{};
        rebind();
        return true;
    }
    int find(uint32_t id) const {
        for (uint32_t i = 0; i < kMaxMembers; ++i) {
            if (m_[i].used && m_[i].id == id) { return static_cast<int>(i); }
        }
        return -1;
    }
    uint32_t member_count() const {
        uint32_t n = 0;
        for (uint32_t i = 0; i < kMaxMembers; ++i) { if (m_[i].used) { ++n; } }
        return n;
    }

    // ---- 数据面绑定 ----
    bool bind(uint32_t id, mgpu::DfSync* ch) {
        const int i = find(id);
        if (i < 0) { return false; }
        m_[static_cast<uint32_t>(i)].ch = ch;
        return true;
    }
    void unbind(uint32_t id) {
        const int i = find(id);
        if (i >= 0) { m_[static_cast<uint32_t>(i)].ch = nullptr; }
    }

    // 无通道手动步进（注入/测试用）。
    ConsumerPhase step(uint32_t id, const ConsumerSession::Input& in) {
        const int i = find(id);
        if (i < 0) { return ConsumerPhase::Searching; }
        const ConsumerPhase ph = m_[static_cast<uint32_t>(i)].sess.step(in).phase;
        rebind();
        return ph;
    }

    // leader 统一 tick：对每个已绑定通道的成员 写期望状态 + 读存活/ack + 推进会话 + 需要时发基线。
    //   写：hb_consumer_ms(leader 存活)、cap_max_hz(会话常量)；send_baseline 时写基线 pace + hs_req++。
    //   读：hb_producer_ms(worker 存活)、hs_ack。返回当前 connected 数。
    // ★ 2026-12-26（85 §18）：立即推进到 Handshaking 并写基线 + hs_req++（跳过 kAttachSettleMs 去抖）。
    //   用于热备提升等「producer 已在线」的快速路径：不必等 150ms 在线稳定窗才开始握手。
    bool kick_handshake(uint32_t id, uint64_t now_ms) {
        const int i = find(id);
        if (i < 0) { return false; }
        SessionMember& mm = m_[static_cast<uint32_t>(i)];
        mgpu::DfSync* ch = mm.ch;
        if (ch == nullptr) { return false; }
        ch->hb_consumer_ms = now_ms;
        ch->cap_max_hz      = (profile_.cap_hz >= 20u) ? profile_.cap_hz : 0u;
        ch->hs_k_init       = 1u;
        ch->hs_action       = 1u;
        ch->pace.state      = mgpu::kDfState1x;
        ch->pace.k          = 1u;
        ch->pace.k_target   = 0u;
        ch->pace.refresh_hz = profile_.refresh_hz;
        ch->pace.valid      = mgpu::kDfPaceClockValid;
        ch->hs_req          = ch->hs_req + 1u;
        mm.hs_last          = ch->hs_req;
        mm.sess.phase             = ConsumerPhase::Handshaking;
        mm.sess.pending           = ConsumerPhase::Handshaking;
        mm.sess.pending_since_ms  = 0ull;
        mm.sess.committed_ms      = now_ms;
        mm.sess.committed_once    = true;
        mm.sess.hs_since_ms       = now_ms;
        std::atomic_thread_fence(std::memory_order_seq_cst);
        rebind();
        return true;
    }

    uint32_t sweep(uint64_t now_ms, bool publish = true) {
        for (uint32_t i = 0; i < kMaxMembers; ++i) {
            SessionMember& mm = m_[i];
            if (!mm.used || mm.ch == nullptr) { continue; }
            mgpu::DfSync* ch = mm.ch;
            if (publish) {
                ch->hb_consumer_ms = now_ms;                                   // leader 存活 -> 该 worker
                ch->cap_max_hz = (profile_.cap_hz >= 20u) ? profile_.cap_hz : 0u;
            }
            ConsumerSession::Input in{};
            in.now_ms   = now_ms;
            in.producer = read_producer_lease(*ch, now_ms);
            in.ack_seen = (ch->hs_req != 0u && ch->hs_ack == ch->hs_req);
            const ConsumerSession::Output so = mm.sess.step(in);
            if (publish && so.send_baseline) {
                ch->cap_max_hz      = (profile_.cap_hz >= 20u) ? profile_.cap_hz : 0u;
                ch->hs_k_init       = 1u;
                ch->hs_action       = 1u;
                ch->pace.state      = mgpu::kDfState1x;   // 进 FG 前 k=1（见 §5 不变量）
                ch->pace.k          = 1u;
                ch->pace.k_target   = 0u;
                ch->pace.refresh_hz = profile_.refresh_hz;
                ch->pace.valid      = mgpu::kDfPaceClockValid;
                ch->hs_req          = ch->hs_req + 1u;
                mm.hs_last          = ch->hs_req;
            }
        }
        rebind();
        return connected_count();
    }

    ConsumerPhase phase(uint32_t id) const {
        const int i = find(id);
        return (i < 0) ? ConsumerPhase::Searching : m_[static_cast<uint32_t>(i)].sess.phase;
    }
    bool connected(uint32_t id) const { return phase(id) == ConsumerPhase::ConnectedRun; }
    ConsumerPhase pending(uint32_t id) const {
        const int i = find(id);
        return (i < 0) ? ConsumerPhase::Searching : m_[static_cast<uint32_t>(i)].sess.pending;
    }
    bool settling(uint32_t id) const {
        const int i = find(id);
        return i >= 0 && (m_[static_cast<uint32_t>(i)].sess.pending !=
                          m_[static_cast<uint32_t>(i)].sess.phase);
    }

    // 该成员"期望"的动作表（connected -> ConnectedRun，否则 Standalone；用会话 profile）。
    Actuation actuation(uint32_t id, Mode mode = Mode::Run,
                        const PaceView& pace = PaceView{}, double rate_scale = 1.0) const {
        if (find(id) < 0) { return Actuation{}; }
        const ProducerPhase ph = connected(id) ? ProducerPhase::ConnectedRun : ProducerPhase::Standalone;
        return producer_actuation(ph, mode, pace, profile_, rate_scale);
    }

    bool covered(uint32_t task_bit) const {
        for (uint32_t i = 0; i < kMaxMembers; ++i) {
            if (m_[i].used && (m_[i].tasks & task_bit) &&
                m_[i].sess.phase == ConsumerPhase::ConnectedRun) { return true; }
        }
        return false;
    }
    void rebind() {
        for (uint32_t i = 0; i < kMaxMembers; ++i) { m_[i].bound = 0u; }
        for (uint32_t bit = 1u; bit != 0u && bit <= kTaskAll; bit <<= 1) {
            if ((required_ & bit) == 0u) { continue; }
            for (uint32_t i = 0; i < kMaxMembers; ++i) {
                if (m_[i].used && (m_[i].tasks & bit) &&
                    m_[i].sess.phase == ConsumerPhase::ConnectedRun) {
                    m_[i].bound |= bit;
                    break;
                }
            }
        }
    }
    uint32_t bound_of(uint32_t id) const {
        const int i = find(id);
        return (i < 0) ? 0u : m_[static_cast<uint32_t>(i)].bound;
    }

    bool healthy() const {
        if (required_ == 0u) { return false; }
        for (uint32_t bit = 1u; bit != 0u && bit <= kTaskAll; bit <<= 1) {
            if ((required_ & bit) != 0u && !covered(bit)) { return false; }
        }
        return true;
    }
    uint32_t connected_count() const {
        uint32_t n = 0;
        for (uint32_t i = 0; i < kMaxMembers; ++i) {
            if (m_[i].used && m_[i].sess.phase == ConsumerPhase::ConnectedRun) { ++n; }
        }
        return n;
    }

private:
    SessionMember  m_[kMaxMembers]{};
    SessionProfile profile_{};
    uint32_t       required_ = kTaskRequiredDefault;
};

}  // namespace mgpu::fg
