// ============================================================================
//  mgpu_xessmfg / include / mgpu / runtime / fg_supervisor.h
//  ★ 2026-12-25（docs/rewrite/84 §4.2）：ConsumerSupervisor（S 端）状态机。
//
//  纯控制面（无 D3D）：作为 hub 连接 P（joiner）与 W（每个 worker 一条独立 link，S 为 creator）；
//  负责 spawn/kill worker（Job Object 收纳）、会话握手（Accept/Reset → Waiting → Active）、
//  1X 保活（Pause/Resume 转发）、Relayout（EvGeometry → EvResetLayout）、结束（End/EndAck）。
//  后续 `host_run_win.cpp` 内置 supervisor 与 `mgpu_console` 复用本类。
// ============================================================================
#pragma once
#include <cstdint>
#include <utility>
#include <vector>
#include <string>
#include "mgpu/runtime/fg_peer.h"

namespace mgpu::fg {

class Supervisor {
public:
    enum State : uint32_t {
        kDisconnected = 0, kConnected, kIdle, kSpawning, kWaitingReady,
        kActive, kSuspended, kRelayout, kStopping
    };
    struct Config {
        std::wstring worker_exe;            // worker 可执行（绝对路径）
        std::wstring worker_args;           // 支持 {link} {sid} 占位符
        uint32_t pid = 0, instance = 0;
        uint32_t user_enabled = 1;
        uint32_t spawn_timeout_ms = 2000;
        uint32_t ready_timeout_ms = 1500;
        uint32_t stop_timeout_ms = 1200;
        uint32_t end_ack_timeout_ms = 2500;
        uint32_t ping_ms = 250;
        uint32_t ctl_cap = 64u * 1024u, info_cap = 16u * 1024u;
        uint32_t worker_retry = 1;          // 运行中 worker 意外退出 → 同 sid 重拉次数（84 §4.2）
        uint32_t export_env = 1;            // spawn 前把 MGPU_FG_WORKER/BUS_WLINK/BUS_SID 写进 env
        // ★ 2026-12-26（P3 warm standby）：Idle 时预拉一个已完成初始化的 standby worker（sid=0）；
        //   EvSessionRequest 到达时直接绑定给它（[sup] standby reuse），省掉整段 ~1s 冷启动。
        //   默认 0（单测/旧行为不变）；host 内置 supervisor 按 env MGPU_FG_WARM_STANDBY 默认 1 打开。
        uint32_t warm_standby = 0;
        // ★ 2026-12-26（85 §16 / P3 增强）：会话进行中也保活一个备用 worker（hidden/不发布）；
        //   同 sid 重拉（exit42/fault）时直接绑定它（standby→同 sid），避免 ~1s 冷启动重拉。
        //   默认 0；host 内置 supervisor 按 env MGPU_FG_HOT_STANDBY 打开。
        uint32_t hot_standby = 0;
        // ★ 2026-12-26（85 §18）：Active 稳定这么久之后才预拉热备（避免会话刚开始就多一个 worker 抢 GPU 初始化）
        uint32_t hot_delay_ms = 1500;
        // ★ 2026-12-27（early supervisor）：在 Connected/Idle（尚无会话、游戏 FG 可能还没 ON）时
        //   预拉 spare worker（MGPU_FG_SPARE=1：只做 window/device/chain/targets/inputs_pre，不碰
        //   DfSync/plan/ring/capture）；首个 EvSessionRequest 直接提升为会话 worker。
        //   兼容早期启动：游戏启动/菜单/加载阶段即可完成重初始化，且不会因 FG off exit 43。
        uint32_t early_spare = 0;
    };
    struct Counters {
        uint32_t accept = 0, reject = 0, active = 0, end = 0, end_ack = 0, fault = 0;
        uint32_t pause_fwd = 0, resume_fwd = 0, flush_fwd = 0;
        uint32_t reset_session = 0, reset_layout = 0;
        uint32_t worker_spawn = 0, worker_exit = 0;
        uint32_t standby_spawn = 0, standby_reuse = 0;   // ★ P3 warm standby
    };

    bool start(const wchar_t* base_link, const Config& cfg);
    void shutdown();
    void tick(uint32_t timeout_ms);
    void set_user_enabled(bool on) { cfg_.user_enabled = on ? 1u : 0u; }

    State state() const { return st_; }
    uint32_t sid() const { return sid_; }
    uint32_t worker_pid() const { return wpid_; }
    uint32_t layout_gen() const { return layout_gen_; }
    bool worker_alive() const;
    bool worker_alive_spare() const;
    uint32_t spare_pid() const { return sb_wpid_; }
    const Counters& counters() const { return cnt_; }
    Peer& p_peer() { return peer_; }
    Peer& w_peer() { return *cur_; }
    static const char* state_name(uint32_t s);

private:
    static void p_cb(void* u, const bus::EvHdr& h, const void* p, uint32_t len);
    static void w_cb(void* u, const bus::EvHdr& h, const void* p, uint32_t len);
    void on_p(const bus::EvHdr& h, const void* p, uint32_t len);
    void on_w(const bus::EvHdr& h, const void* p, uint32_t len);
    void on_w_spare(const bus::EvHdr& h, const void* p, uint32_t len);
    bool spawn_spare();
    void swap_slots();
    void relay_to_p(uint32_t type, const void* p, uint32_t len, uint32_t sid);
    void relay_to_w(uint32_t type, const void* p, uint32_t len, uint32_t sid);
    bool spawn_worker(uint32_t sid);
    void try_active();
    void request_stop(const char* why, uint32_t reason);
    void finish_stop(bool from_p);
    void zombie_add(void* h);   // ★ 85 §18：已结束会话但还没退干净的旧 worker 句柄（后台回收）
    void cleanup_session();

    Peer peer_{}, wpeer_{};
    // ★ P3 增强：两个 worker 槽 —— cur_ = 当前会话/暖备；alt_ = 热备（spare）。
    //   Peer 对象不可移动 → 用指针角色 + 状态字段 swap（swap_slots）实现「备用提升为当前」。
    Peer* cur_ = &wpeer_;
    Peer* alt_ = nullptr;              // 构造后指向 sb_peer_（在 start() 里置位）
    Peer sb_peer_{};
    int  pump_slot_ = 0;               // 0=cur_ 在 pump / 1=alt_(spare) 在 pump（回调路由用）
    std::wstring sb_wbase_;
    void* sb_child_ = nullptr;
    uint32_t sb_wpid_ = 0u;
    bool sb_hello_ = false;
    bool sb_ready_ = false;            // spare 已完成 plan/ready 握手（可被提升）
    uint64_t sb_respawn_at_ = 0ull;
    Config cfg_{};
    std::wstring base_;
    std::wstring wbase_;
    void* job_ = nullptr;         // HANDLE
    void* child_ = nullptr;       // HANDLE
    uint32_t wpid_ = 0u;
    uint64_t child_t0_ = 0ull;
    State st_ = kDisconnected;
    uint32_t sid_ = 0u;
    uint32_t layout_gen_ = 0u;
    uint32_t pace_k_ = 0u;
    uint32_t plan_id_ = 0u;
    uint32_t w_ready_gen_ = 0u;
    uint32_t retries_left_ = 0u;
    uint32_t spawn_n_ = 0u;
    bool p_plan_applied_ = false;
    bool p_producer_ready_ = false;
    bool stop_from_p_ = false;
    bool standby_ = false;        // ★ P3：当前 child_ 是 warm standby worker（sid=0、未绑定会话）
    bool w_hello_ = false;        // ★ P3：本 wpeer_ 收到过 worker 的 EvHello（才允许把 standby 绑定给它）
    uint64_t standby_respawn_at_ = 0ull;   // standby 被杀/退出/冷启动失败后的重拉时刻（避免热循环）
    uint64_t active_since_ = 0ull;         // ★ 85 §18：本会话首次进 ACTIVE 的时刻（hot_delay_ms 基准；换 worker 不清）
    bool     early_end_ack_ = false;       // ★ 85 §18：on EvWorkerExited 记下，tick() 里（peer.pump 返回后）再做 EndAck+finish_stop
    std::vector<std::pair<void*, uint64_t>> zombies_;   // (HANDLE, 入列时刻)
    uint32_t assign_sid_pending_ = 0u;     // ★ P3 增强：请求早于 standby Hello → 等 Hello 再 assign
    uint64_t deadline_ = 0ull;    // spawn/ready/stop 超时
    Counters cnt_{};
};

}  // namespace mgpu::fg
