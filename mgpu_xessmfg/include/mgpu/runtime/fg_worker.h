// ============================================================================
//  mgpu_xessmfg / include / mgpu / runtime / fg_worker.h
//  ★ 2026-12-25（docs/rewrite/84 §4.3 / §18.3 切片 3b-2）：ConsumerWorker（W 端）状态机。
//
//  纯控制面（无 D3D）：作为 S↔W 链路的 joiner，走
//    Init → Hello → (EvPlanUpdate) → Prepare → WaitingActive → Active ⇄ Suspended → Drain
//  把事件翻译成 hooks（真实 worker 用它们驱动 fg1x / reset_history / reset_xefg / 退出）。
//  S 死了 / 收到 EvWorkerStop / EvHelloAck{accepted=0} → Drain（发 EvWorkerExited 后退出）。
// ============================================================================
#pragma once
#include <cstdint>
#include "mgpu/runtime/fg_peer.h"

namespace mgpu::fg {

class FgWorker {
public:
    enum State : uint32_t { kInit = 0, kHello, kPrepare, kWaitingActive, kActive, kSuspended, kDrain };
    enum ExitReason : uint32_t { kExitNone = 0, kExitStop = 1, kExitReject = 2, kExitSupGone = 3 };

    struct Hooks {
        void* user = nullptr;
        // 生成/读取 TransportPlan 字节（返回 false = 暂时还提供不了 → 保持 Hello 等待）
        bool (*plan)(void* u, uint32_t sid, uint8_t* out, uint32_t cap,
                     uint32_t* out_len, uint32_t* out_pace_k, uint32_t* out_plan_id) = nullptr;
        void (*on_active)(void* u, uint32_t sid, uint32_t layout_gen) = nullptr;
        void (*on_pause)(void* u, uint32_t sid, uint32_t reason) = nullptr;
        void (*on_resume)(void* u, uint32_t sid) = nullptr;
        void (*on_flush)(void* u, uint32_t sid, uint32_t reason) = nullptr;
        void (*on_reset_layout)(void* u, uint32_t sid, uint32_t gen, uint32_t w, uint32_t h) = nullptr;
        void (*on_reset_xefg)(void* u, uint32_t sid, uint32_t canvas_w, uint32_t canvas_h, uint32_t colour_mode) = nullptr;
        void (*on_reset_colour)(void* u, uint32_t sid, uint32_t codec, uint32_t colour_mode) = nullptr;
        void (*on_stop)(void* u, uint32_t sid, uint32_t reason) = nullptr;
    };
    struct Counters {
        uint32_t worker_ready = 0, active = 0, pause = 0, resume = 0, flush = 0;
        uint32_t reset_layout = 0, reset_xefg = 0, reset_colour = 0, stop = 0;
    };

    bool start(const wchar_t* wlink, uint32_t sid, const Hooks& hooks, uint32_t ping_ms = 250u);
    void pump(uint32_t timeout_ms);        // drain + plan 上报 + 退出收尾
    // ★ 2026-12-26（85 §15 / P3 增强）：宿主首帧真的 Present（overlay 显示）→ 发 EvPresentReady（每次绑定一次）
    void notify_presented();
    bool should_exit() const { return exited_ && drained_; }
    uint32_t exit_reason() const { return exit_reason_; }

    State state() const { return st_; }
    uint32_t sid() const { return sid_; }
    uint32_t layout_gen() const { return gen_; }
    uint32_t plan_id() const { return plan_id_; }
    bool suspended() const { return suspended_; }
    const Counters& counters() const { return cnt_; }
    Peer& peer() { return peer_; }
    static const char* state_name(uint32_t s);

private:
    static void ev_cb(void* u, const bus::EvHdr& h, const void* p, uint32_t len);
    void on_ev(const bus::EvHdr& h, const void* p, uint32_t len);
    void send_plan();
    void send_worker_ready();
    void begin_exit(uint32_t reason);

    Peer peer_{};
    Hooks hooks_{};
    State st_ = kInit;
    uint32_t sid_ = 0u, plan_id_ = 1u, gen_ = 0u;
    uint32_t ready_gen_ = 0u;
    bool plan_sent_ = false;
    bool suspended_ = false;
    bool present_sent_ = false;
    bool exited_ = false, drained_ = false;
    uint32_t exit_reason_ = kExitNone;
    uint64_t t0_ = 0ull;
    Counters cnt_{};
};

}  // namespace mgpu::fg
