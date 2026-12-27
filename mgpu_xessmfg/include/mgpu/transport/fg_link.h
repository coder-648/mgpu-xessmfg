// ============================================================================
//  mgpu_xessmfg / include / mgpu / transport / fg_link.h
//  ★ 2026-12-23（76 顶层结构）：FgLink —— FgGovernor(fakerFG) / ConsumerSupervisor /
//  ProducerRuntime / ConsumerWorker 之间的常驻共享状态通道（单一写者分块）。
//  说明：本 header 只定义 POD 与常量；映射的创建/打开在 fg_link_win.cpp（每模块一份）。
// ============================================================================
#pragma once
#include <cstdint>

namespace mgpu::fg {

inline constexpr const wchar_t* kFgLinkName = L"Local\\mgpu_fg_link_v1";
// ★ 2026-12-24（审计 P1-8）：可用 env MGPU_FG_LINK_NAME 覆盖共享块名（多实例/测试隔离）；默认 kFgLinkName。
const wchar_t* fg_link_name();
inline constexpr uint32_t kFgLinkMagic   = 0x4B4E4C46u;   // 'FLNK'
inline constexpr uint32_t kFgLinkVersion = 1u;

enum FgGameState : uint32_t {
    kGameIdle = 0, kGamePrepare = 1, kGameActive = 2, kGameQuiesce = 3,
};
enum FgSupState : uint32_t {
    kSupIdle = 0, kSupWaitFg = 1, kSupSpawning = 2, kSupWorkerActive = 3, kSupStopping = 4,
};
enum FgWorkerState : uint32_t {
    kWorkerInit = 0, kWorkerHello = 1, kWorkerReady = 2, kWorkerActive = 3, kWorkerExiting = 4,
};

// 4 个 64B cache line（每块只有一个写者）：
//   A = FgGovernor/Producer（同一游戏进程）：game_epoch/game_fg/game_state/game_ack_epoch/
//       game_pid/game_hb_ms/producer_ready_epoch
//   B = ConsumerSupervisor：sup_epoch/user_enabled/sup_state/sup_hb_ms/worker_pid
//   C = 协商：req_epoch(FgGovernor 写) / active_epoch(Supervisor 写)
//   D = ConsumerWorker：worker_epoch/worker_ready_epoch/worker_state/worker_hb_ms
struct alignas(64) FgLink {
    uint32_t magic = kFgLinkMagic;
    uint32_t version = kFgLinkVersion;
    // ---- block A ----
    uint32_t game_epoch = 0;            // ++ every FG<->1X transition
    uint32_t game_fg = 0;               // 1 = game in FG (Evaluate/real frames), 0 = 1X
    uint32_t game_state = kGameIdle;    // FgGameState
    uint32_t game_ack_epoch = 0;
    uint32_t game_pid = 0;
    uint32_t game_hb_ms = 0;            // GetTickCount64 low32
    uint32_t producer_ready_epoch = 0;  // ProducerRuntime finished epoch reset/layout
    // ★ 2026-12-25（docs/rewrite/84 §17.4）：事件总线（MGPU_FG_BUS=1）派生快照（FgGovernor 写；
    //   producer/诊断读；bus 关闭时全 0 → 旧门控不变）。FgLink 的 4×64B 布局不变。
    uint32_t bus_on = 0;                // 1 = bus 已启用（发布门以 bus_pub_mode 为权威）
    uint32_t bus_pub_mode = 0;          // 0=None 1=ColourOnly 2=Full
    uint32_t bus_sid = 0;               // 当前会话 sid（0=无）
    uint32_t bus_state = 0;             // ProducerSup::State
    uint32_t _padA[3]{};
    // ---- block B ----
    uint32_t sup_epoch = 0;
    uint32_t user_enabled = 1;          // user toggle (default on)
    uint32_t sup_state = kSupIdle;
    uint32_t sup_hb_ms = 0;
    uint32_t worker_pid = 0;
    uint32_t _padB[11]{};
    // ---- block C ----
    uint32_t req_epoch = 0;             // FgGovernor requests activation for this epoch
    uint32_t active_epoch = 0;          // Supervisor: both ready -> ACTIVE epoch
    uint32_t _padC[14]{};
    // ---- block D ----
    uint32_t worker_epoch = 0;          // worker hello epoch
    uint32_t worker_ready_epoch = 0;    // worker mapped/prewarmed ready
    uint32_t worker_state = kWorkerInit;
    uint32_t worker_hb_ms = 0;
    uint32_t _padD[12]{};
};

inline bool fg_link_valid(const FgLink* l) {
    return l != nullptr && l->magic == kFgLinkMagic && l->version == kFgLinkVersion;
}

// 返回当前毫秒（GetTickCount64 截断到 32-bit；用于各块 hb）。实现见 fg_link_win.cpp。
uint32_t fg_link_tick_ms();
// 打开/创建共享映射并返回视图（同模块内单例；首次调用创建并初始化，幂等）。
FgLink* fg_link_open();
void    fg_link_close_all();

// ★ 2026-12-24（P1-11）worker graceful stop 事件（per worker pid）：
//   supervisor/console 置事件 → worker 主循环/控制面看到后走正常 host_shutdown 退出（缺省 fallback 才强杀）。
void fg_worker_stop_create(uint32_t pid);
bool fg_worker_stop_requested();
bool fg_worker_stop_signal(uint32_t pid);

}  // namespace mgpu::fg
