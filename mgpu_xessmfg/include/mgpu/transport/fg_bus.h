// ============================================================================
//  mgpu_xessmfg / include / mgpu / transport / fg_bus.h
//  ★ 2026-12-25（docs/rewrite/84）：FG Event Bus v2 —— 控制面事件总线（架构基石）。
//
//  设计（详见 84）：
//    · 星形拓扑 P ↔ S ↔ W；每条链路双向各一条 1写1读 共享内存 ring + 一个命名事件唤醒。
//    · ring 记录 = {uint32_t len; EvHdr hdr; uint8_t payload[len - sizeof(EvHdr)]}，len 含头。
//    · 双 lane：ctrl（不可丢，预留容量，满了写者返回 false 由上层处理）+ info（可丢，计 overflow）。
//    · header 分两条 cache line：写者字段（head/overflow/hb/peer 身份）+ 读者字段（ack 游标）。
//    · 纯 POD；实现见 src/transport/fg_bus_win.cpp，端点（Peer）见 mgpu/runtime/fg_peer.h。
// ============================================================================
#pragma once
#include <cstdint>
#include <cstddef>

namespace mgpu::fg::bus {

inline constexpr uint32_t kMagic       = 0x32534246u;   // 'FBS2'
inline constexpr uint32_t kProtoVer    = 2u;

inline constexpr uint32_t kCtlCap      = 64u * 1024u;   // 控制 lane 容量（2 的幂）
inline constexpr uint32_t kInfoCap     = 16u * 1024u;   // 诊断 lane 容量（2 的幂）
inline constexpr uint32_t kEvCtlMax    = 512u;          // 单条控制记录上限（含 EvHdr）
inline constexpr uint32_t kEvInfoMax   = 256u;          // 单条诊断记录上限（含 EvHdr）
inline constexpr uint32_t kReplayMax   = 64u;           // 未确认/重放窗口

// 发现对象（多实例）：`Local\mgpu_fg_bus_v2`
inline constexpr const wchar_t* kDiscoveryName = L"Local\\mgpu_fg_bus_v2";
inline constexpr uint32_t kMaxInstances = 8u;

enum Role : uint32_t { kRoleNone = 0u, kRoleP = 1u, kRoleS = 2u, kRoleW = 3u };

// 事件类型（编号稳定，只追加不重排）
enum EvType : uint32_t {
    kEvNone = 0u,
    // ---- 连接 ----
    kEvHello = 1u, kEvHelloAck, kEvFullState, kEvPing, kEvPong, kEvBye, kEvResync,
    // ---- 游戏 / FG 状态（权威 = P）----
    kEvGameFgOn, kEvGameFgOff, kEvGameGone, kEvGeometry, kEvUserEnabled,
    // ---- 会话（sid 生命周期）----
    kEvSessionRequest, kEvSessionAccept, kEvSessionReject,
    kEvPlanUpdate, kEvPlanApplied, kEvProducerReady, kEvWorkerReady,
    kEvSessionActive, kEvStreamPause, kEvStreamResume,
    kEvSessionEnd, kEvSessionEndAck,
    // ---- 重置 ----
    kEvResetSession, kEvResetLayout, kEvResetXefg, kEvResetColour, kEvFlushHistory,
    kEvWorkerStop, kEvWorkerExited, kEvWorkerFault,
    // ---- 通用 ----
    kEvAck, kEvFault, kEvOutputChanged, kEvOverflowDrop, kEvStat,
    // ★ 2026-12-26（85 §14 / P3 warm standby）：S→W：把一个 warm standby worker 绑定到真实 sid
    //   （standby worker 以 sid=0 启动/完成初始化；收到本事件后改用自己的 sid 重发 PlanUpdate）。
    kEvSessionAssign,
    // ★ 2026-12-26（85 §15 / P3 增强）：W→S 真上屏信号 —— 首帧真的 Present（overlay 显示）后发一次；
    //   与 EvWorkerReady（PlanApplied 即发、早于 host init）区分开，用于 make-before-break 切换门与冷启动真实时延度量。
    kEvPresentReady,
    kEvCount
};

inline constexpr uint16_t kEvFlagNeedAck = 0x0001u;   // ★：需要接收方回 EvAck
inline constexpr uint16_t kEvFlagReply   = 0x0002u;   // 这是对某事件的应答
inline constexpr uint16_t kEvFlagInfo    = 0x0004u;   // 走 info lane（可丢）
inline constexpr uint16_t kEvFlagLocal   = 0x0008u;   // 本进程内（inbox）产生

// 原因码（各事件共用；含义见 84 §3）
inline constexpr uint32_t kRsnNone = 0u;
inline constexpr uint32_t kRsnSetOptions = 1u, kRsnEvidence = 2u, kRsnResume = 3u, kRsnShutdown = 4u;
inline constexpr uint32_t kRsnUserOff = 5u, kRsnUnsupported = 6u, kRsnBusy = 7u;
inline constexpr uint32_t kRsnGame1x = 8u, kRsnIdle = 9u, kRsnGeometry = 10u, kRsnFault = 11u,
                          kRsnGameGone = 12u, kRsnSupExit = 13u, kRsnReject = 14u;
inline constexpr uint32_t kRsnSelfExit = 15u, kRsnWorkerStop = 16u, kRsnResize = 17u;
inline constexpr uint32_t kRsnVersion = 100u;

// 会话结束原因（EvSessionEnd.reason）
inline constexpr uint32_t kEndGame1x = 1u, kEndIdle = 2u, kEndUserOff = 3u, kEndGeometry = 4u,
                          kEndFault = 5u, kEndGameGone = 6u, kEndSupExit = 7u;

// 统一事件头（32B）
struct EvHdr {
    uint32_t type = 0u;      // EvType
    uint16_t ver = 1u;       // payload 版本
    uint16_t flags = 0u;     // kEvFlag*
    uint32_t src = 0u;       // Role
    uint32_t seq = 0u;       // 每 src 单调（1..）
    uint32_t corr = 0u;      // 关联（= 被应答/引用的 seq）
    uint32_t sid = 0u;       // 会话号（连接级事件为 0）
    uint64_t t_us = 0u;      // 发送端 QPC 微秒
};
static_assert(sizeof(EvHdr) == 32, "EvHdr must be 32 bytes");

// ---- 连接类 payload ----
struct EvHello     { uint32_t proto_ver; uint32_t role; uint32_t pid; uint32_t instance; uint32_t sid; uint32_t last_seq; };
struct EvHelloAck  { int32_t  accepted;  uint32_t reason; uint32_t sid; uint32_t layout_gen; uint32_t peer_instance; uint32_t replay_from; };
struct EvPing      { uint64_t t_us; };
struct EvPong      { uint64_t t_us; };
struct EvBye       { uint32_t reason; };
struct EvResync    { uint32_t from_seq; };
struct EvFullState {
    uint32_t sid; uint32_t layout_gen; uint32_t plan_id; uint32_t flags;
    uint32_t game_fg; uint32_t user_enabled; uint32_t active_sid; uint32_t worker_pid;
    uint32_t suspended; uint32_t game_w; uint32_t game_h; uint32_t out_w; uint32_t out_h;
};

// ---- 游戏 / FG ----
struct EvGameFgOn  { uint32_t reason; uint32_t game_w, game_h, out_w, out_h; uint32_t fmt; uint32_t colour_space; };
struct EvGameFgOff { uint32_t sid; uint32_t reason; };
struct EvGeometry  { uint32_t sid; uint32_t gen; uint32_t render_w, render_h; uint32_t out_w, out_h; uint32_t colour_space; uint32_t fmt; };
struct EvUserEnabled { uint32_t on; uint32_t user_seq; };

// ---- 会话 ----
struct EvSessionRequest { uint32_t sid; uint32_t req_flags; };
struct EvSessionAccept  { uint32_t sid; uint32_t worker_pid; };
struct EvSessionReject  { uint32_t sid; uint32_t reason; };
struct EvPlanUpdate  { uint32_t sid; uint32_t plan_id; uint32_t pace_k; uint32_t plan_len; uint8_t plan[240]; };
struct EvPlanApplied { uint32_t sid; uint32_t plan_id; uint32_t layout_gen; uint32_t reused; uint32_t w; uint32_t h; };
struct EvProducerReady { uint32_t sid; uint32_t plan_id; uint32_t layout_gen; uint32_t w; uint32_t h; };
struct EvWorkerReady { uint32_t sid; uint32_t pid; uint32_t layout_gen; uint32_t plan_id; uint32_t xefg_ready; };
struct EvSessionActive { uint32_t sid; uint32_t worker_pid; uint32_t layout_gen; uint32_t pace_k; uint32_t worker_gen; };
struct EvStreamPause  { uint32_t sid; uint32_t reason; };
struct EvStreamResume { uint32_t sid; uint32_t reason; };
struct EvSessionEnd   { uint32_t sid; uint32_t reason; uint32_t who; };
struct EvSessionEndAck{ uint32_t sid; uint32_t gpu_idle_ms; };

// ---- 重置 / worker ----
struct EvResetSession { uint32_t sid; uint32_t scope; uint32_t reason; };
struct EvResetLayout  { uint32_t sid; uint32_t gen; uint32_t w, h; uint32_t colour_space; };
struct EvResetXefg    { uint32_t sid; uint32_t reason; uint32_t canvas_w, canvas_h; uint32_t colour_mode; };
struct EvResetColour  { uint32_t sid; uint32_t codec; uint32_t packed; uint32_t colour_mode; uint32_t fmt; };
struct EvFlushHistory { uint32_t sid; uint32_t reason; };
struct EvWorkerStop   { uint32_t sid; uint32_t graceful; uint32_t reason; };
struct EvWorkerExited { uint32_t pid; uint32_t code; uint32_t ran_ms; uint32_t reason; };
struct EvWorkerFault  { uint32_t sid; int32_t hr; uint32_t stage; };
// ★ 2026-12-26（P3 warm standby）：S→W 会话绑定（standby worker 由 sid=0 改为真实 sid）
struct EvSessionAssign { uint32_t sid; uint32_t layout_gen; };
struct EvPresentReady { uint32_t sid; uint32_t layout_gen; uint32_t pid; uint32_t ms; };

// ---- 通用 ----
struct EvAck         { uint32_t ack_type; uint32_t ack_corr; uint32_t ok; };
struct EvFault       { uint32_t sid; uint32_t who; int32_t code; uint32_t stage; };
struct EvOutputChanged { uint32_t w, h; uint32_t reason; };

// 单条 payload 上限（记录上限减去头）
inline constexpr uint32_t kEvCtlMaxPayload  = kEvCtlMax  - sizeof(EvHdr);
inline constexpr uint32_t kEvInfoMaxPayload = kEvInfoMax - sizeof(EvHdr);
static_assert(sizeof(EvPlanUpdate) <= kEvCtlMaxPayload, "EvPlanUpdate too big for ctrl record");
static_assert(sizeof(EvFullState)  <= kEvCtlMaxPayload, "EvFullState too big");
static_assert(sizeof(EvHello)      <= kEvCtlMaxPayload, "EvHello too big");

// ---------------------------------------------------------------------------
//  ring header（2 条 cache line：line0 = 写者字段，line1 = 读者字段）
// ---------------------------------------------------------------------------
struct alignas(64) FgRingHdr {
    // ---- line 0：写者写 ----
    uint32_t magic = kMagic;
    uint32_t ver = kProtoVer;
    uint32_t rec_max = kEvCtlMax;
    uint32_t ctl_cap = kCtlCap;
    uint32_t info_cap = kInfoCap;
    uint32_t ctl_head = 0u;         // 写者已提交偏移（单调，容量掩码取模）
    uint32_t info_head = 0u;
    uint32_t peer_pid = 0u;         // 写者进程 pid（判活）
    uint32_t peer_instance = 0u;
    uint32_t hb_tick_us = 0u;       // 写者每次 tick 落（stall 判定）
    uint32_t overflow_info = 0u;    // info lane 丢弃计数
    uint32_t overflow_ctrl = 0u;    // ctrl lane 空间不足次数（应为 0）
    uint32_t drops = 0u;
    uint32_t _pad0 = 0u;
    // ---- line 1：读者写 ----
    uint32_t ctl_ack = 0u;          // 读者已处理偏移（transport 级 ack）
    uint32_t info_ack = 0u;
    uint32_t reader_pid = 0u;
    uint32_t reader_instance = 0u;
    uint32_t info_drops_seen = 0u;
    uint32_t _pad1[11]{};
};
static_assert(sizeof(FgRingHdr) == 128, "FgRingHdr must be 2 cache lines");

// 记录前缀：len = 整条记录字节数（含 len 4B + EvHdr + payload）
struct EvRecPrefix { uint32_t len; };
inline constexpr uint32_t kRecOverhead = sizeof(EvRecPrefix) + sizeof(EvHdr);

inline uint32_t next_pow2(uint32_t v) { uint32_t p = 64u; while (p < v) { p <<= 1; } return p; }
inline uint32_t rec_len_for(uint32_t payload_len) { return kRecOverhead + payload_len; }

// 判活（进程是否还在；不依赖心跳）
bool process_alive(uint32_t pid);
uint32_t tick_ms();
uint64_t qpc_us();

}  // namespace mgpu::fg::bus

