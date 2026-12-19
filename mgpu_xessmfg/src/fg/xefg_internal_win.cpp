// ============================================================================
//  mgpu_xessmfg / src / fg / xefg_internal_win.cpp
//
//  XeFG 内部 API 绑定：profile 表 + witness 校验 + SEH 保护调用。
//  移植自 third_party/MFG-Unlocker-main/source/native/xess/vulkan/xefg_internal.cpp
//  （结构与字节表未改，命名空间改为 mgpu::fg::xefg_internal）。
// ============================================================================
#ifndef NOMINMAX
#define NOMINMAX
#endif
#include "mgpu/fg/xefg_internal_win.h"

#ifdef _WIN32

#include <cstring>

namespace mgpu::fg::xefg_internal {
namespace {

struct Entry {
    const char* name;
    uint32_t rva;
    uint8_t bytes[32];   // prologue + 栈 cookie 载入（mov rax,[rip+disp32] -> __security_cookie）
};

enum EntryIndex : size_t { kCreateContext, kInit, kExecute, kDestroy, kEntryCount };

struct Profile {
    const char* family;
    const char* version;
    uint32_t timeDateStamp;      // IMAGE_FILE_HEADER.TimeDateStamp
    uint32_t sizeOfImage;        // OptionalHeader.SizeOfImage
    uint32_t checkSum;           // OptionalHeader.CheckSum
    uint32_t securityCookie;     // __security_cookie 的 RVA（witness）
    Entry entries[kEntryCount];
};

// ★ fg78 已在本机 libxess_fg.dll 上离线校验通过（PE 三字段 + 四个入口字节）。
//   fg95 来自同一份逆向（本机未验证，保留以便升级时不返工）。
constexpr Profile kProfiles[] = {
    {"fg78", "1.3.1.78", 0x69CB0F4D, 0x015ED000, 0x015F3160, 0x015BA2A8,
     {{"create_context", 0x1853B0,
       {0x48, 0x89, 0x5c, 0x24, 0x18, 0x48, 0x89, 0x74, 0x24, 0x20, 0x57, 0x41, 0x56, 0x41, 0x57, 0x48,
        0x81, 0xec, 0x50, 0x01, 0x00, 0x00, 0x48, 0x8b, 0x05, 0xdb, 0x4e, 0x43, 0x01, 0x48, 0x33, 0xc4}},
      {"init", 0x1871C0,
       {0x48, 0x89, 0x5c, 0x24, 0x18, 0x57, 0x48, 0x81, 0xec, 0x60, 0x01, 0x00, 0x00, 0x48, 0x8b, 0x05,
        0xd4, 0x30, 0x43, 0x01, 0x48, 0x33, 0xc4, 0x48, 0x89, 0x84, 0x24, 0x50, 0x01, 0x00, 0x00, 0x48}},
      {"execute", 0x185800,
       {0x40, 0x53, 0x56, 0x57, 0x41, 0x54, 0x41, 0x55, 0x41, 0x56, 0x41, 0x57, 0x48, 0x81, 0xec, 0x20,
        0x05, 0x00, 0x00, 0x48, 0x8b, 0x05, 0x8e, 0x4a, 0x43, 0x01, 0x48, 0x33, 0xc4, 0x48, 0x89, 0x84}},
      {"destroy", 0x1874C0,
       {0x40, 0x53, 0x48, 0x81, 0xec, 0xc0, 0x00, 0x00, 0x00, 0x48, 0x8b, 0x05, 0xd8, 0x2d, 0x43, 0x01,
        0x48, 0x33, 0xc4, 0x48, 0x89, 0x84, 0x24, 0xb0, 0x00, 0x00, 0x00, 0x48, 0x8b, 0xd9, 0x48, 0x89}}}},
    {"fg95", "1.3.4.95", 0x6A95ED0F, 0x015D7000, 0x015D0F53, 0x015A42A8,
     {{"create_context", 0x1856A0,
       {0x48, 0x89, 0x5c, 0x24, 0x18, 0x48, 0x89, 0x74, 0x24, 0x20, 0x57, 0x41, 0x56, 0x41, 0x57, 0x48,
        0x81, 0xec, 0x50, 0x01, 0x00, 0x00, 0x48, 0x8b, 0x05, 0xeb, 0xeb, 0x41, 0x01, 0x48, 0x33, 0xc4}},
      {"init", 0x1874B0,
       {0x48, 0x89, 0x5c, 0x24, 0x18, 0x57, 0x48, 0x81, 0xec, 0x60, 0x01, 0x00, 0x00, 0x48, 0x8b, 0x05,
        0xe4, 0xcd, 0x41, 0x01, 0x48, 0x33, 0xc4, 0x48, 0x89, 0x84, 0x24, 0x50, 0x01, 0x00, 0x00, 0x48}},
      {"execute", 0x185AF0,
       {0x40, 0x53, 0x56, 0x57, 0x41, 0x54, 0x41, 0x55, 0x41, 0x56, 0x41, 0x57, 0x48, 0x81, 0xec, 0x20,
        0x05, 0x00, 0x00, 0x48, 0x8b, 0x05, 0x9e, 0xe7, 0x41, 0x01, 0x48, 0x33, 0xc4, 0x48, 0x89, 0x84}},
      {"destroy", 0x1877B0,
       {0x40, 0x53, 0x48, 0x81, 0xec, 0xc0, 0x00, 0x00, 0x00, 0x48, 0x8b, 0x05, 0xe8, 0xca, 0x41, 0x01,
        0x48, 0x33, 0xc4, 0x48, 0x89, 0x84, 0x24, 0xb0, 0x00, 0x00, 0x00, 0x48, 0x8b, 0xd9, 0x48, 0x89}}}},
};

const Profile* FindProfile(uint32_t timeDateStamp, uint32_t sizeOfImage, uint32_t checkSum) noexcept {
    for (const Profile& p : kProfiles) {
        if (p.timeDateStamp == timeDateStamp && p.sizeOfImage == sizeOfImage && p.checkSum == checkSum) {
            return &p;
        }
    }
    return nullptr;
}

const Profile* g_lastProfile = nullptr;   // 仅用于 ProfileVersion 诊断

bool Executable(const uint8_t* address, HMODULE module) noexcept {
    MEMORY_BASIC_INFORMATION info{};
    if (VirtualQuery(address, &info, sizeof(info)) == 0 || info.State != MEM_COMMIT ||
        info.Type != MEM_IMAGE || info.AllocationBase != module) {
        return false;
    }
    constexpr DWORD kExec = PAGE_EXECUTE | PAGE_EXECUTE_READ;
    return ((info.Protect & kExec) != 0u) && ((info.Protect & PAGE_GUARD) == 0u);
}

int32_t Guard(int32_t (*call)(void*), void* context) noexcept {
    __try { return call(context); }
    __except (EXCEPTION_EXECUTE_HANDLER) { return kException; }
}

enum class Check { Ok, NotPe, NotPe64, Build, NotExecutable, Bytes, Fault };

// 先按 PE 三字段定 profile，再校验每个入口的 witness 字节（都在可执行镜像页里）。
Check CheckImage(const uint8_t* base, HMODULE fg, const Profile*& profile, size_t& failed) noexcept {
    __try {
        const auto* dos = reinterpret_cast<const IMAGE_DOS_HEADER*>(base);
        if (dos->e_magic != IMAGE_DOS_SIGNATURE) { return Check::NotPe; }
        const auto* nt = reinterpret_cast<const IMAGE_NT_HEADERS64*>(base + dos->e_lfanew);
        if (nt->Signature != IMAGE_NT_SIGNATURE ||
            nt->OptionalHeader.Magic != IMAGE_NT_OPTIONAL_HDR64_MAGIC) {
            return Check::NotPe64;
        }
        profile = FindProfile(nt->FileHeader.TimeDateStamp,
                              nt->OptionalHeader.SizeOfImage,
                              nt->OptionalHeader.CheckSum);
        if (profile == nullptr) { return Check::Build; }
        for (size_t i = 0; i < kEntryCount; ++i) {
            failed = i;
            const uint8_t* address = base + profile->entries[i].rva;
            if (!Executable(address, fg)) { return Check::NotExecutable; }
            if (std::memcmp(address, profile->entries[i].bytes,
                            sizeof(profile->entries[i].bytes)) != 0) {
                return Check::Bytes;
            }
        }
        return Check::Ok;
    } __except (EXCEPTION_EXECUTE_HANDLER) { return Check::Fault; }
}

}  // namespace

bool Resolve(HMODULE fg, Api& api, std::string& reason) noexcept {
    api = {};
    if (fg == nullptr) { reason = "no_module"; return false; }
    const auto* base = reinterpret_cast<const uint8_t*>(fg);
    const Profile* profile = nullptr;
    size_t failed = 0;
    switch (CheckImage(base, fg, profile, failed)) {
    case Check::Ok: break;
    case Check::NotPe:   reason = "not_pe";   return false;
    case Check::NotPe64: reason = "not_pe64"; return false;
    case Check::Build:   reason = "build_not_profiled"; return false;
    case Check::NotExecutable:
        reason = std::string(profile->family) + "_entry_not_executable_" + profile->entries[failed].name;
        return false;
    case Check::Bytes:
        reason = std::string(profile->family) + "_entry_bytes_" + profile->entries[failed].name;
        return false;
    default: reason = "header_read_fault"; return false;
    }
    uint8_t* image = const_cast<uint8_t*>(base);
    api.module       = fg;
    api.family       = profile->family;
    api.createContext = reinterpret_cast<decltype(api.createContext)>(image + profile->entries[kCreateContext].rva);
    api.init          = reinterpret_cast<decltype(api.init)>(image + profile->entries[kInit].rva);
    api.execute       = reinterpret_cast<decltype(api.execute)>(image + profile->entries[kExecute].rva);
    api.destroy       = reinterpret_cast<decltype(api.destroy)>(image + profile->entries[kDestroy].rva);
    // 导出名解析（只读调用，不改字节 ⇒ 不需要 profile 条目）。
    api.getProperties = reinterpret_cast<decltype(api.getProperties)>(
        GetProcAddress(fg, "xefgSwapChainGetProperties"));
    g_lastProfile     = profile;
    reason.clear();
    return true;
}

const char* ProfileVersion(const Api& api) noexcept {
    (void)api;
    return (g_lastProfile != nullptr) ? g_lastProfile->version : "?";
}

const char* ResultText(int32_t r) noexcept {
    switch (r) {
    case 0:    return "SUCCESS";
    case 2:    return "WARNING_OLD_DRIVER";
    case 3:    return "WARNING_TOO_FEW_FRAMES";
    case 4:    return "WARNING_FRAMES_ID_MISMATCH";
    case 5:    return "WARNING_MISSING_PRESENT_STATUS";
    case 6:    return "WARNING_RESOURCE_SIZES_MISMATCH";
    case -1:   return "ERROR_UNSUPPORTED_DEVICE";
    case -2:   return "ERROR_UNSUPPORTED_DRIVER";
    case -3:   return "ERROR_UNINITIALIZED";
    case -4:   return "ERROR_INVALID_ARGUMENT";
    case -5:   return "ERROR_DEVICE_OUT_OF_MEMORY";
    case -6:   return "ERROR_DEVICE";
    case -7:   return "ERROR_NOT_IMPLEMENTED";
    case -8:   return "ERROR_INVALID_CONTEXT";
    case -9:   return "ERROR_OPERATION_IN_PROGRESS";
    case -10:  return "ERROR_UNSUPPORTED";
    case -11:  return "ERROR_CANT_LOAD_LIBRARY";
    case -12:  return "ERROR_MISMATCH_INPUT_RESOURCES";
    case -13:  return "ERROR_INCORRECT_OUTPUT_RESOURCES";
    case -14:  return "ERROR_INCORRECT_INPUT_RESOURCES";
    case -15:  return "ERROR_LATENCY_REDUCTION_UNSUPPORTED";
    case -16:  return "ERROR_LATENCY_REDUCTION_FUNCTION_MISSING";
    case -17:  return "ERROR_HRESULT_FAILURE";
    case -18:  return "ERROR_DXGI_INVALID_CALL";
    case -19:  return "ERROR_POINTER_STILL_IN_USE";
    case -20:  return "ERROR_INVALID_DESCRIPTOR_HEAP";
    case -21:  return "ERROR_WRONG_CALL_ORDER";
    case kException: return "EXCEPTION";
    default:   return (r < 0) ? "ERROR_UNKNOWN" : "WARNING_UNKNOWN";
    }
}

namespace {
struct CreateArgs { const Api* api; ID3D12Device* device; Handle* context; };
struct InitArgs   { const Api* api; Handle context; const InitParams* params; };
struct ExecArgs   { const Api* api; Handle context; ID3D12GraphicsCommandList* list;
                    const ExecuteParams* params; };
struct DestroyArgs { const Api* api; Handle context; };
struct PropsArgs   { const Api* api; Handle context; Properties* props; };
}  // namespace

int32_t Api::CreateContext(ID3D12Device* device, Handle* context) const noexcept {
    if (createContext == nullptr || device == nullptr || context == nullptr) { return kException; }
    CreateArgs a{this, device, context};
    return Guard([](void* p) {
        auto* x = static_cast<CreateArgs*>(p);
        return x->api->createContext(x->device, x->context);
    }, &a);
}

int32_t Api::Init(Handle context, const InitParams& params) const noexcept {
    if (init == nullptr || context == nullptr) { return kException; }
    InitArgs a{this, context, &params};
    return Guard([](void* p) {
        auto* x = static_cast<InitArgs*>(p);
        return x->api->init(x->context, x->params);
    }, &a);
}

int32_t Api::Execute(Handle context, ID3D12GraphicsCommandList* list,
                     const ExecuteParams& params) const noexcept {
    if (execute == nullptr || context == nullptr || list == nullptr) { return kException; }
    ExecArgs a{this, context, list, &params};
    return Guard([](void* p) {
        auto* x = static_cast<ExecArgs*>(p);
        return x->api->execute(x->context, x->list, x->params);
    }, &a);
}

int32_t Api::Destroy(Handle context) const noexcept {
    if (destroy == nullptr || context == nullptr) { return kException; }
    DestroyArgs a{this, context};
    return Guard([](void* p) {
        auto* x = static_cast<DestroyArgs*>(p);
        return x->api->destroy(x->context);
    }, &a);
}

int32_t Api::GetProperties(Handle context, Properties& props) const noexcept {
    if (getProperties == nullptr || context == nullptr) { return kException; }
    std::memset(&props, 0, sizeof(props));
    PropsArgs a{this, context, &props};
    return Guard([](void* p) {
        auto* x = static_cast<PropsArgs*>(p);
        return x->api->getProperties(x->context, x->props);
    }, &a);
}

}  // namespace mgpu::fg::xefg_internal

#endif  // _WIN32
