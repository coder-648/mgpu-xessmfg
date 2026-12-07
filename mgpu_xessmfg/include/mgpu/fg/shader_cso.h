// ============================================================================
//  mgpu_xessmfg / fg / shader_cso.h
//
//  **构建期 CSO 的统一入口**（P3-1/P3-3，KICKOFF 约束 5）：
//    · 发布路径**不再运行时 D3DCompile**：优先从磁盘加载 `shaders/<name>.cso`
//      （搜索 `MGPU_CSO_DIR` → exe 目录/shaders → 当前目录/shaders）；
//    · 只有显式开发开关 `MGPU_DEV_D3DCOMPILE=1` 才退回编译 `shaders/<name>.hlsl`
//      （现场调参用，不是发布路径）；
//    · 两者都失败 → 返回 false，调用方降级（颜色/HUDless/码流各自有回退）。
//
//  `out_how` 回传 "cso" / "dev"，调用方打一行日志便于复盘。
// ============================================================================
#pragma once
#include <cstddef>

namespace mgpu::fg {

// 读整个文件到 malloc 缓冲（调用方用 cso_free 释放）。
bool cso_load(const char* name, void** out_data, size_t* out_size);
void cso_free(void* data);

// device/root_signature = ID3D12Device*/ID3D12RootSignature*；out_pso = ID3D12PipelineState*。
bool pso_from_cso_or_dev(void* device, void* root_signature, const char* name,
                         const char* source_path, const char* entry,
                         void** out_pso, const char** out_how);
void pso_release(void* pso);

}  // namespace mgpu::fg
