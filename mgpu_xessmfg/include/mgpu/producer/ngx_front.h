// ============================================================================
//  mgpu_xessmfg / producer / ngx_front.h   （Windows 专用，自有实现）
//
//  NGX 前置层对外接口：host（采集实现）+ 安装/查询。仅 _WIN32。
// ============================================================================
#pragma once
#ifdef _WIN32
#include <windows.h>
#include <d3d12.h>
#include <nvsdk_ngx_defs.h>
#include <nvsdk_ngx_params.h>

namespace mgpu::fg {

// host 由 producer 注入：只有 FrameGeneration 会到这里。
struct INgxFrontHost {
    virtual ~INgxFrontHost() = default;
    virtual bool     fg_create(ID3D12GraphicsCommandList* list, NVSDK_NGX_Parameter* params,
                               NVSDK_NGX_Handle** out) = 0;
    virtual unsigned fg_eval(ID3D12GraphicsCommandList* list, const NVSDK_NGX_Handle* handle,
                             const NVSDK_NGX_Parameter* params) = 0;
    virtual unsigned fg_release(NVSDK_NGX_Handle* handle) = 0;
};

namespace ngx_front {
void  set_host(INgxFrontHost* host);
bool  install();
void* real_get_proc(HMODULE m, const char* name);
bool  installed();
// 单向撤回"支持 FG"的承诺：一旦本侧决定不承接标题的原生 DLSS-G（我们生成不了
//   插值帧），就不能再承诺 —— 否则标题每帧都会重试 CreateFeature。
//   对齐 lock_frame/faker_fg/provider.cpp 的 provider_block_fg()/
//   nvngx_withdraw_frame_generation()。
void  withdraw_fg();
}  // namespace ngx_front

}  // namespace mgpu::fg
#endif  // _WIN32
