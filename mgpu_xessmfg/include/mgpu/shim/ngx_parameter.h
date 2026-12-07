// ============================================================================
//  mgpu_xessmfg / shim / ngx_parameter.h   （Windows 专用，自有实现）
//
//  NVSDK_NGX_Parameter 的自有实现：按名字存 {ull,float,double,uint,int,void*}。
//  DLSS-G 用“参数名 -> 值”把颜色/深度/MV/jitter/矩阵/尺寸等交给 provider；
//  provider 从这里读。资源（ID3D11/12Resource）以 void* 存。
//
//  ⚠ 仅 _WIN32；NVNGX 头在 third_party/dlss/include（外部库，不重写）。
// ============================================================================
#pragma once
#ifdef _WIN32
#include <d3d11.h>
#include <d3d12.h>
#include <cstdint>
#include <cstddef>
#include <string>
#include <unordered_map>
#include <nvsdk_ngx_defs.h>
#include <nvsdk_ngx_params.h>

namespace mgpu::fg {

class NgxParameter : public NVSDK_NGX_Parameter {
public:
    void Set(const char* name, unsigned long long v) override;
    void Set(const char* name, float v) override;
    void Set(const char* name, double v) override;
    void Set(const char* name, unsigned int v) override;
    void Set(const char* name, int v) override;
    void Set(const char* name, ID3D11Resource* v) override;
    void Set(const char* name, ID3D12Resource* v) override;
    void Set(const char* name, void* v) override;

    NVSDK_NGX_Result Get(const char* name, unsigned long long* out) const override;
    NVSDK_NGX_Result Get(const char* name, float* out) const override;
    NVSDK_NGX_Result Get(const char* name, double* out) const override;
    NVSDK_NGX_Result Get(const char* name, unsigned int* out) const override;
    NVSDK_NGX_Result Get(const char* name, int* out) const override;
    NVSDK_NGX_Result Get(const char* name, ID3D11Resource** out) const override;
    NVSDK_NGX_Result Get(const char* name, ID3D12Resource** out) const override;
    NVSDK_NGX_Result Get(const char* name, void** out) const override;

    void Reset() override;
    size_t size() const { return map_.size(); }

private:
    enum class Type { U64, F32, F64, U32, I32, Ptr };
    struct Val { Type t = Type::U64; uint64_t u = 0; double d = 0.0; void* p = nullptr; };
    const Val* find(const char* name) const;
    std::unordered_map<std::string, Val> map_;
};

}  // namespace mgpu::fg
#endif  // _WIN32
