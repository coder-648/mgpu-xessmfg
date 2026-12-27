// ============================================================================
//  mgpu_xessmfg / include / mgpu / runtime / fg_governor.h
//  ★ 2026-12-23（76）：FgGovernor —— fakerFG（游戏进程）侧的生产者 supervisor。
//  唯一写 FgLink block A（game_fg/game_epoch/game_state/req_epoch...）。
//  输入：游戏 slDLSSGSetOptions（set_options）、真实 FG 帧发布证据（fg_evidence）、
//        每个 Present 的 tick（超时/状态推进）。
// ============================================================================
#pragma once
#ifdef _WIN32
#include <cstdint>
namespace mgpu::fg {

void     fg_governor_init();              // 创建/打开 FgLink，登记新游戏会话
void     fg_governor_set_options(int enabled);  // 来自 SetOptions(eOn/eOff)
void     fg_governor_fg_evidence();       // 收到真实 FG 数据（publish/tag/Evaluate）
void     fg_governor_tick();              // 每 Present 调用：心跳/超时/状态推进
uint32_t fg_governor_req_epoch();
uint32_t fg_governor_game_epoch();
bool     fg_governor_in_fg();
void     fg_governor_shutdown();          // 游戏正常关闭：清 game_fg/req/pid（supervisor 立即看到 governor 消失）

// ★ 2026-12-25（docs/rewrite/84 §16.4）：事件总线（MGPU_FG_BUS=1）P 端点可观测接口。
//   bus 未开启时 bus_state/pub_mode/sid 返回 0、bus_on 返回 false（调用方走旧 FgLink 路径）。
uint32_t fg_governor_bus_state();         // ProducerSup::State（0=Idle..9=Quiescing）
uint32_t fg_governor_pub_mode();          // 0=None 1=ColourOnly 2=Full（84 §2.6 发布门）
uint32_t fg_governor_bus_sid();
uint32_t fg_governor_bus_gen();           // 当前 layout_gen（bus 关时 0）
bool     fg_governor_bus_on();

// ★ 2026-12-25（84 §17.5）：交换链几何/颜色空间变化（dxgi hook 调；值不变时不发事件）。
void     fg_governor_set_geometry(uint32_t game_w, uint32_t game_h, uint32_t out_w, uint32_t out_h,
                                  uint32_t fmt, uint32_t colour_space);

}  // namespace mgpu::fg
#endif
