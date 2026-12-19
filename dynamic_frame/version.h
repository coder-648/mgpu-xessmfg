// ============================================================================
//  dynamic_frame/version.h - 正式版版本号（消费者 / UI / 发布脚本共用）
//
//  协议版本仍在 include/mgpu_shared.h 的 kSharedVersion；这里只放产品版本。
//  发布脚本会读取 DYNAMIC_FRAME_VERSION_STRING 生成 manifest 和包名。
// ============================================================================
#pragma once

#define DYNAMIC_FRAME_VERSION_MAJOR 0
#define DYNAMIC_FRAME_VERSION_MINOR 1
#define DYNAMIC_FRAME_VERSION_PATCH 194
#define DYNAMIC_FRAME_VERSION_STRING "0.1.194"
#define DYNAMIC_FRAME_VERSION_WSTRING L"0.1.194"
