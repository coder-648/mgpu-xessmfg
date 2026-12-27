// ============================================================================
//  mgpu_xessmfg / fg / xefg_unlock_win.h   （Windows 专用）
//
//  解锁 XeSS MFG（>2x）：stock libxess_fg 在**非 Intel 适配器**上把
//  maxInterpolatedFrames 夹成 1（2x）——四处 one-byte 检查 + libxell 一处。
//  这里按 Universal MFG Unlocker（MIT）的补丁表改写已加载 DLL 的机器码。
//
//  ⚠ 个人研究用：改写商业 DLL 内存可能违反厂商 EULA；DLL 不随本项目分发。
//  补丁表与 DLL 版本强相关（本机 libxess_fg 1.3.1.78 / libxell 1.3.2.x）；
//  每个站点先做“模块归属 + 页属性 + 原始字节”三重校验，失败即整体回滚。
//
//  对照：`dynamic_frame/include/xefg_unlock.h` + `modules/150_probe_mfg.inc`。
// ============================================================================
#pragma once
#ifdef _WIN32
#include <windows.h>
#include <cstdint>
#include <cstring>
#include <string>

namespace mgpu::fg {
// ★★ 2026-12-12（对齐 MFG-Unlocker `kMaxGenerated = 5`）：
//   解锁与 Init 用的是**容量**，不是每批的请求帧数。
//   每批实际生成几张由 `ExecuteParams::interpolatedFrames` 给。
//   把容量也补成请求值会让库的输出数组处于边界（真机：output[1]==output[2]）。
inline constexpr unsigned kXefgCapacity = 5u;
}

namespace mgpu::fg::xefg_unlock {

struct Site {
    const char* name;
    bool        in_fg;
    uint32_t    rva;
    const uint8_t* before;
    size_t      before_n;
    uint8_t     after[10];
    size_t      after_n;
};

inline const uint8_t kOverrideClamp[] = { 0xC7,0x87,0x6C,0x01,0x00,0x00,0x01,0x00,0x00,0x00 };
inline const uint8_t kDefaultCeiling[]= { 0xBB,0x03,0x00,0x00,0x00 };
inline const uint8_t kReportedMax[]   = { 0xB8,0x01,0x00,0x00,0x00 };
inline const uint8_t kKeep2xModel[]   = { 0x74,0x09 };
inline const uint8_t kLiveCount[]     = { 0x83,0xF8,0x01,0x74,0x0F,0x83,0xFA,0x01,0x74,0x0A };
inline const uint8_t kLlGate[]        = { 0x83,0xFB,0x03,0x76,0x07 };

// interp = 每真实帧插几帧（2..5 -> 3x..6x）。keep2x=true 保留 fg_keep_2x_model
// （每个生成帧复用 2x 模型；质量不是真 MFG，但不需要 ModelPort）。
// live_no_reinit=true 改写 fg_live_count（count 1<->N 时**不**重初始化 XeFG，MFG-Unlocker 的
//   `fg_live_count_no_reinit` 站点）：所有 count 都跑在 capacity=5 的 pipeline 上，2x 由 ported MFG
//   模型（16）的 t=1/2 帧提供。=false 是 stock 行为（解锁下不推荐）：count 变到/离开 1 时整管线
//   重初始化（100-350ms，调用线程）+ count=1 改用 XeFG 原生 2x 模型（18）。
//   依据：MFG-Unlocker source/native/xess/host_unlock.h 的 fg 0x21B86B 注释 + xess_policy.h。
inline int build_sites(unsigned interp, bool keep2x, Site out[6], bool live_no_reinit = true) {
    const uint8_t n = static_cast<uint8_t>(interp);
    int c = 0;
    Site s{};
    auto add = [&](const char* name, bool in_fg, uint32_t rva,
                   const uint8_t* before, size_t before_n, const uint8_t* after, size_t after_n) {
        s.name = name; s.in_fg = in_fg; s.rva = rva;
        s.before = before; s.before_n = before_n;
        std::memset(s.after, 0, sizeof(s.after));
        std::memcpy(s.after, after, after_n); s.after_n = after_n;
        out[c++] = s;
    };
    uint8_t oc[sizeof(kOverrideClamp)]; std::memcpy(oc, kOverrideClamp, sizeof(oc)); oc[6] = n;
    uint8_t dc[sizeof(kDefaultCeiling)]; std::memcpy(dc, kDefaultCeiling, sizeof(dc)); dc[1] = n;
    uint8_t rm[sizeof(kReportedMax)]; std::memcpy(rm, kReportedMax, sizeof(rm)); rm[1] = n;
    uint8_t lc[sizeof(kLiveCount)]; std::memcpy(lc, kLiveCount, sizeof(lc)); lc[2] = 0; lc[7] = 0;
    uint8_t ll[sizeof(kLlGate)]; std::memcpy(ll, kLlGate, sizeof(ll)); ll[2] = n;
    const uint8_t k2m[2] = { 0xEB, 0x06 };   // je +9 -> jmp +6：永远保留 2x 模型

    add("fg_override_clamp",  true,  0x1A45C2, kOverrideClamp, sizeof(kOverrideClamp), oc, sizeof(oc));
    add("fg_default_ceiling", true,  0x1A517D, kDefaultCeiling, sizeof(kDefaultCeiling), dc, sizeof(dc));
    add("fg_reported_maximum",true,  0x20973B, kReportedMax, sizeof(kReportedMax), rm, sizeof(rm));
    if (keep2x) { add("fg_keep_2x_model", true, 0x1A5DE4, kKeep2xModel, sizeof(kKeep2xModel), k2m, sizeof(k2m)); }
    if (live_no_reinit) {
        add("fg_live_count",  true,  0x21B86B, kLiveCount, sizeof(kLiveCount), lc, sizeof(lc));
    }
    add("ll_generated_gate",  false, 0x00D1C9, kLlGate, sizeof(kLlGate), ll, sizeof(ll));
    return c;
}

// 全成或全不成：先校验所有站点，再写；任一失败按反向回滚。
inline bool apply(HMODULE fg, HMODULE ll, unsigned interp, std::string* err,
                  bool keep2x = true, bool live_no_reinit = true) {
    if (interp < 2u || interp > 5u) { if (err) *err = "interp out of range (2..5)"; return false; }
    if (fg == nullptr || ll == nullptr) { if (err) *err = "module handle missing"; return false; }

    Site sites[6];
    const int n = build_sites(interp, keep2x, sites, live_no_reinit);
    uint8_t* addr[6]{};
    bool already[6]{};
    for (int i = 0; i < n; ++i) {
        HMODULE m = sites[i].in_fg ? fg : ll;
        uint8_t* a = reinterpret_cast<uint8_t*>(m) + sites[i].rva;
        MEMORY_BASIC_INFORMATION mi{};
        if (VirtualQuery(a, &mi, sizeof(mi)) != sizeof(mi) || mi.AllocationBase != m ||
            mi.State != MEM_COMMIT || mi.Type != MEM_IMAGE ||
            (mi.Protect & (PAGE_EXECUTE | PAGE_EXECUTE_READ | PAGE_EXECUTE_READWRITE |
                           PAGE_EXECUTE_WRITECOPY)) == 0) {
            if (err) *err = std::string(sites[i].name) + "_ownership";
            return false;
        }
        if (std::memcmp(a, sites[i].after, sites[i].after_n) == 0) {
            already[i] = true; addr[i] = a;
        } else if (std::memcmp(a, sites[i].before, sites[i].before_n) == 0) {
            addr[i] = a;
        } else {
            if (err) *err = std::string(sites[i].name) + "_unexpected_bytes";
            return false;
        }
    }

    int done = 0;
    for (int i = 0; i < n; ++i) {
        if (already[i]) { ++done; continue; }
        DWORD prior = 0;
        if (!VirtualProtect(addr[i], sites[i].after_n, PAGE_EXECUTE_READWRITE, &prior)) {
            if (err) *err = std::string(sites[i].name) + "_writable"; break;
        }
        std::memcpy(addr[i], sites[i].after, sites[i].after_n);
        const bool flushed = FlushInstructionCache(GetCurrentProcess(), addr[i],
                                                   sites[i].after_n) != FALSE;
        DWORD tmp = 0;
        const bool restored = VirtualProtect(addr[i], sites[i].after_n, prior, &tmp) != FALSE;
        const bool ok = std::memcmp(addr[i], sites[i].after, sites[i].after_n) == 0;
        if (!flushed || !restored || !ok) {
            if (err) *err = std::string(sites[i].name) + "_verify"; break;
        }
        ++done;
    }
    if (done == n) { return true; }

    for (int i = 0; i < n; ++i) {   // 回滚已写站点
        if (already[i] || addr[i] == nullptr) { continue; }
        DWORD prior = 0;
        if (VirtualProtect(addr[i], sites[i].after_n, PAGE_EXECUTE_READWRITE, &prior)) {
            std::memcpy(addr[i], sites[i].before, sites[i].before_n);
            FlushInstructionCache(GetCurrentProcess(), addr[i], sites[i].before_n);
            DWORD tmp = 0;
            VirtualProtect(addr[i], sites[i].after_n, prior, &tmp);
        }
    }
    if (err && err->empty()) *err = "write_failed";
    return false;
}

}  // namespace mgpu::fg::xefg_unlock
#endif  // _WIN32
