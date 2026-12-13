#pragma once
// ============================================================================
//  mgpu_xessmfg / transport / xm_record.h
//  **记录模块**：fakerFG 的 Record 回调。
//  职责：按消费者计划 claim 槽、抓 P/H、把编码/patch 提交记录到游戏的 list；
//  不直接接触跨卡槽的发布（那是 api_present 的职责）。
// ============================================================================
#include <cstdint>
#include "mgpu_contract/mgpu_fg_api.h"

namespace xm_rec {

void MGPU_FG_CALL on_record(const MgpuFgFrame* f, void* user);

}  // namespace xm_rec
