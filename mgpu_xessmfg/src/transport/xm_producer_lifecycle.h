#pragma once
// ============================================================================
//  mgpu_xessmfg / transport / xm_producer_lifecycle.h
//  **生命周期模块**：DLL 导出的 api_start / api_shutdown 与三个小回调
//  （ui_tag / set_game_fg / frame_begin）。负责环境开关解析、订阅 fg api、
//  初始化顺序（**不做任何传输初始化**：一切等消费者 TransportPlan）、退出清理。
// ============================================================================
#include <cstdint>
#include "mgpu_contract/mgpu_producer_api.h"

namespace xm_life {

int  MGPU_PRODUCER_CALL api_start(const void* fg_api);
int  MGPU_PRODUCER_CALL api_ui_tag(void*, void*, uint32_t, void*, uint32_t);
void MGPU_PRODUCER_CALL api_set_game_fg(int enabled);
void MGPU_PRODUCER_CALL api_frame_begin(void*);
void MGPU_PRODUCER_CALL api_shutdown();

}  // namespace xm_life
