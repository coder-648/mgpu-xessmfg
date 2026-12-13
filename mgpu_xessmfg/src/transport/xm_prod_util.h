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

bool open_sync();
bool open_camera();

void mkname(wchar_t* out, int cap, const char* ansi);

HANDLE credit_ack_event();
uint64_t credit_dead_us();
bool credit_live();
void credit_observe();
bool credit_allow_publish();
void credit_log_1s(uint64_t now_ms);

}  // namespace xm_util
