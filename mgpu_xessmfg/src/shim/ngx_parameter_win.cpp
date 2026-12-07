// ============================================================================
//  mgpu_xessmfg / src / shim / ngx_parameter_win.cpp   （Windows 专用，自有实现）
// ============================================================================
#include "mgpu/shim/ngx_parameter.h"
#ifdef _WIN32

#include <cstring>

namespace mgpu::fg {

const NgxParameter::Val* NgxParameter::find(const char* name) const {
    if (!name) return nullptr;
    auto it = map_.find(name);
    return (it == map_.end()) ? nullptr : &it->second;
}

void NgxParameter::Set(const char* n, unsigned long long v) { if (n) map_[n] = Val{Type::U64, v, static_cast<double>(v), nullptr}; }
void NgxParameter::Set(const char* n, float v)  { if (n) map_[n] = Val{Type::F32, 0, static_cast<double>(v), nullptr}; }
void NgxParameter::Set(const char* n, double v) { if (n) map_[n] = Val{Type::F64, 0, v, nullptr}; }
void NgxParameter::Set(const char* n, unsigned int v) { if (n) map_[n] = Val{Type::U32, v, static_cast<double>(v), nullptr}; }
void NgxParameter::Set(const char* n, int v)    { if (n) map_[n] = Val{Type::I32, static_cast<uint64_t>(static_cast<int64_t>(v)), static_cast<double>(v), nullptr}; }
void NgxParameter::Set(const char* n, ID3D11Resource* v) { if (n) map_[n] = Val{Type::Ptr, 0, 0.0, v}; }
void NgxParameter::Set(const char* n, ID3D12Resource* v) { if (n) map_[n] = Val{Type::Ptr, 0, 0.0, v}; }
void NgxParameter::Set(const char* n, void* v)  { if (n) map_[n] = Val{Type::Ptr, 0, 0.0, v}; }

NVSDK_NGX_Result NgxParameter::Get(const char* n, unsigned long long* out) const {
    const Val* v = find(n); if (!v || !out) return NVSDK_NGX_Result_FAIL_InvalidParameter;
    *out = v->u; return NVSDK_NGX_Result_Success;
}
NVSDK_NGX_Result NgxParameter::Get(const char* n, float* out) const {
    const Val* v = find(n); if (!v || !out) return NVSDK_NGX_Result_FAIL_InvalidParameter;
    *out = static_cast<float>(v->t == Type::F32 || v->t == Type::F64 ? v->d : static_cast<double>(v->u));
    return NVSDK_NGX_Result_Success;
}
NVSDK_NGX_Result NgxParameter::Get(const char* n, double* out) const {
    const Val* v = find(n); if (!v || !out) return NVSDK_NGX_Result_FAIL_InvalidParameter;
    *out = (v->t == Type::F32 || v->t == Type::F64) ? v->d : static_cast<double>(v->u);
    return NVSDK_NGX_Result_Success;
}
NVSDK_NGX_Result NgxParameter::Get(const char* n, unsigned int* out) const {
    const Val* v = find(n); if (!v || !out) return NVSDK_NGX_Result_FAIL_InvalidParameter;
    *out = static_cast<unsigned int>(v->u); return NVSDK_NGX_Result_Success;
}
NVSDK_NGX_Result NgxParameter::Get(const char* n, int* out) const {
    const Val* v = find(n); if (!v || !out) return NVSDK_NGX_Result_FAIL_InvalidParameter;
    *out = static_cast<int>(static_cast<int64_t>(v->u)); return NVSDK_NGX_Result_Success;
}
NVSDK_NGX_Result NgxParameter::Get(const char* n, ID3D11Resource** out) const {
    const Val* v = find(n); if (!v || !out) return NVSDK_NGX_Result_FAIL_InvalidParameter;
    *out = static_cast<ID3D11Resource*>(v->p); return NVSDK_NGX_Result_Success;
}
NVSDK_NGX_Result NgxParameter::Get(const char* n, ID3D12Resource** out) const {
    const Val* v = find(n); if (!v || !out) return NVSDK_NGX_Result_FAIL_InvalidParameter;
    *out = static_cast<ID3D12Resource*>(v->p); return NVSDK_NGX_Result_Success;
}
NVSDK_NGX_Result NgxParameter::Get(const char* n, void** out) const {
    const Val* v = find(n); if (!v || !out) return NVSDK_NGX_Result_FAIL_InvalidParameter;
    *out = v->p; return NVSDK_NGX_Result_Success;
}

void NgxParameter::Reset() { map_.clear(); }

}  // namespace mgpu::fg
#endif  // _WIN32
