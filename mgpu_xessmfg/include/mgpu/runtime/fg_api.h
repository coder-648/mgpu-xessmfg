// ============================================================================
//  mgpu_xessmfg / runtime / fg_api.h   （可移植声明；实现仅 _WIN32）
//
//  fakerFG.dll 的**记录发布口**：provider 在 DLSS-G Evaluate 里填一条
//  `MgpuFgFrame`（ABI 契约见 third_party/mgpu_contract/mgpu_fg_api.h），由本模块
//  同步投递给已订阅的 sink —— Track B 里唯一订阅者就是 xess_mfg_producer.dll
//  （fakerFG 加载它、调 api_start 把 MgpuFgApi 表交过去，12.6 方案 A）。
//
//  规则：
//   · 发布是同步的，且在标题的 Evaluate 线程/命令列表仍打开时发生；
//   · 本模块不持有资源、不做拷贝、不做限帧（那是 producer 的活）；
//   · 记录里的 `seq` 由本模块填（单调 +1），拒绝调用方自填。
// ============================================================================
#pragma once
#include <cstdint>

#include "mgpu_contract/mgpu_fg_api.h"

namespace mgpu::fg {

// 当前记录 ABI 版本（= MgpuFgApi 版本）。
inline constexpr uint32_t kFgRecordVersion = MGPU_FG_API_VERSION;

// fakerFG 自己的 MgpuFgApi 表（LoadLibrary 的 producer 通过 api_start 拿到它）。
const MgpuFgApi* fg_api_table();

// 一行日志进 fakerFG.log（与 producer 的 xess_mfg_producer.log 分开但同样式）。
void fg_log(const char* line);

// 发布一条记录：填 size/version/seq，再同步调用所有订阅 sink。
void fg_publish(MgpuFgFrame& frame);

// 后端模式 / 代次（resize、后端重启时 +1）；写进记录的 mode/generation。
void fg_set_mode(uint32_t mode);
void fg_bump_generation();

// 诊断：当前订阅者数量。
uint32_t fg_subscribers();

// 最新一条记录的 `seq`（0 = 还没有记录）。Present 钩子用它做“每输入帧只呈现一次”。
uint64_t fg_latest_seq();

}  // namespace mgpu::fg
