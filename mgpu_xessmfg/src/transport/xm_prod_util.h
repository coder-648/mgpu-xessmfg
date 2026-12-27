#pragma once
// ============================================================================
//  mgpu_xessmfg / transport / xm_prod_util.h
//  **运行时工具模块**（与传输协议无关）：
//   · env_bool / qpc_us_now / wait_until_us —— 环境开关、QPC 微秒、精确等待
//   · open_sync / open_camera                  —— DfSync 热页、跨 DLL 相机块
//   · credit_*                                 —— producer credit 闸门（§26.5）
// ============================================================================
#include <cstdint>
#include <windows.h>

struct MgpuFgFrame;

namespace xm_util {

bool env_bool(const char* name, bool def);
uint64_t qpc_us_now();
void wait_until_us(uint64_t target_us);
// ★ 2026-12-21（66 §5.3）：可切片等待（≤ max_slice_us），供限帧器在等待中检测 tick 变更并重算；
//   内部复用线程级高精度定时器句柄，末段 ≈200µs 忙等（不再是每次创建/销毁定时器 + 1ms 忙等）。
void wait_until_us_slice(uint64_t target_us, uint64_t max_slice_us);

bool open_sync();
bool open_camera();
bool open_slraw();   // ★ v6：跨 DLL Streamline 原始输入快照块（Local\mgpu_slraw_v1）

void mkname(wchar_t* out, int cap, const char* ansi);

HANDLE credit_ack_event();
uint64_t credit_dead_us();
bool credit_live();
void credit_observe();
bool credit_allow_publish();
void credit_log_1s(uint64_t now_ms);

}  // namespace xm_util
