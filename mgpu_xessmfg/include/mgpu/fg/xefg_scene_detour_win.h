// ============================================================================
//  mgpu_xessmfg / include / mgpu / fg / xefg_scene_detour_win.h
//
//  XeFG 内部 SceneDecision（libxess_fg 1.3.1.78 / fg78: RVA 0x18A300）的 detour。
//  照 MFG-Unlocker source/native/xess/{host_unlock.h,xess_mod.cpp} 的做法（SceneDetour）：
//    bool SceneDecision(void* swapChain, const float* previousView, const float* currentView);
//    当两真帧 view-matrix column 2（元素 2,6,10）的点积 < 阈值（默认 0.7）→ 视为 scene cut：
//    该批所有生成输出 = 真帧副本（freeze）+ 历史重置。
//  我们：
//    · 默认复刻原判定（dot < 0.7f）；
//    · 收到 request_cut(n) 后，接下来 n 批判定强制返回 true（强制 scene cut → 整批真帧 + 重算历史）。
//  入口 12 字节 witness（与 MFG-Unlocker kEntry 一致）：
//    48 83 EC 48 F3 0F 10 6A 08 0F 57 C0  →  mov rax, imm64(decide) ; jmp rax  (48 B8 .. FF E0)
//  说明：MFG-Unlocker host_unlock.h 还写明「The game's resetHistory takes another path and still resets」，
//        resetHistory 与 scene-cut 是两条独立的重置路径；这里用 scene-cut 作为“切档后强制重置历史”的手段。
// ============================================================================
#pragma once
#ifdef _WIN32
#include <windows.h>
#include <atomic>
#include <cstdint>
#include <cstdio>
#include <cstdlib>
#include <cstring>

namespace mgpu::fg::xefg_scene {

// 剩余要强制 scene-cut 的批数（>0 时 decide 返回 true 并自减）。
inline std::atomic<int>& force_count() {
    static std::atomic<int> n{ 0 };
    return n;
}
inline void request_cut(int batches) {
    if (batches < 1) { batches = 1; }
    force_count().store(batches, std::memory_order_relaxed);
}

// ★ 2026-12-23：decide 返回 true 的累计次数（强制 + 原规则）；DiagReadback 用它判断
//   本批 Execute 是否被 SceneDecision 判成 scene-cut（输出=真帧副本属预期，不是 4X 退化）。
inline std::atomic<uint32_t>& cut_count() {
    static std::atomic<uint32_t> n{ 0u };
    return n;
}

// ★ 2026-12-23：`[scene]` 调试打印改为 env 开关（默认关；`MGPU_XEFG_SCENE_DBG=1` 才打前 6 次）。
inline bool debug_enabled() {
    static const bool on = [] {
        const char* e = std::getenv("MGPU_XEFG_SCENE_DBG");
        return (e != nullptr) && (e[0] == '1');
    }();
    return on;
}

// 我们的 SceneDecision 实现（替换原函数入口）。
inline bool decide(void* chain, const float* previousView, const float* currentView) noexcept {
    (void)chain;
    const int fc = force_count().load(std::memory_order_relaxed);
    static int s_dbg = 0;
    const bool dbg = debug_enabled() && (s_dbg < 6);
    if (fc > 0) {
        force_count().fetch_sub(1, std::memory_order_relaxed);
        cut_count().fetch_add(1u, std::memory_order_relaxed);
        if (dbg) { ++s_dbg; std::printf("[scene] CUT forced fc=%d", fc); std::putchar(10); std::fflush(stdout); }
        return true;   // force scene cut
    }
    if (previousView == nullptr || currentView == nullptr) { return false; }
    const float dot = previousView[2] * currentView[2] +
                      previousView[6] * currentView[6] +
                      previousView[10] * currentView[10];
    if (dbg) {
        ++s_dbg;
        std::printf("[scene] p=%.3f %.3f %.3f %.3f %.3f %.3f %.3f %.3f %.3f %.3f %.3f %.3f c=%.3f %.3f %.3f %.3f %.3f %.3f %.3f %.3f %.3f %.3f %.3f %.3f dot=%.3f",
                    previousView[0],previousView[1],previousView[2],previousView[3],previousView[4],previousView[5],previousView[6],previousView[7],previousView[8],previousView[9],previousView[10],previousView[11],
                    currentView[0],currentView[1],currentView[2],currentView[3],currentView[4],currentView[5],currentView[6],currentView[7],currentView[8],currentView[9],currentView[10],currentView[11],
                    static_cast<double>(dot));
        std::putchar(10); std::fflush(stdout);
    }
    if (dot < 0.7f) {
        cut_count().fetch_add(1u, std::memory_order_relaxed);
        return true;   // original rule
    }
    return false;
}

inline constexpr uint32_t kSceneDecisionRva = 0x18A300u;   // fg78 (libxess_fg 1.3.1.78)

// 安装 detour（对每个新加载的 libxess_fg 实例单独调用；已安装则直接返回 true）。
inline bool install(HMODULE fg) {
    if (fg == nullptr) { return false; }
    // ★ 2026-12-23 调试开关：MGPU_XEFG_SCENE_DETOUR=0 跳过安装（排查 scene-cut 是否被误判）。
    static const bool s_off = [] {
        const char* e = std::getenv("MGPU_XEFG_SCENE_DETOUR");
        return (e != nullptr) && (e[0] == '0');
    }();
    if (s_off) { std::printf("[own] scene-detour DISABLED by env\n"); std::fflush(stdout); return false; }
    static const uint8_t kEntry[12] = { 0x48, 0x83, 0xEC, 0x48, 0xF3, 0x0F, 0x10, 0x6A, 0x08, 0x0F, 0x57, 0xC0 };
    uint8_t* at = reinterpret_cast<uint8_t*>(fg) + kSceneDecisionRva;
    uint8_t after[12];
    after[0] = 0x48; after[1] = 0xB8;                       // mov rax, imm64
    const uint64_t target = reinterpret_cast<uint64_t>(&decide);
    std::memcpy(after + 2, &target, 8);
    after[10] = 0xFF; after[11] = 0xE0;                     // jmp rax
    if (std::memcmp(at, after, sizeof(after)) == 0) { return true; }   // already installed
    if (std::memcmp(at, kEntry, sizeof(kEntry)) != 0) { return false; } // unexpected bytes (other build)
    MEMORY_BASIC_INFORMATION mi{};
    if (VirtualQuery(at, &mi, sizeof(mi)) != sizeof(mi) || mi.AllocationBase != fg ||
        mi.State != MEM_COMMIT || mi.Type != MEM_IMAGE) {
        return false;
    }
    DWORD old = 0;
    if (!VirtualProtect(at, sizeof(after), PAGE_EXECUTE_READWRITE, &old)) { return false; }
    std::memcpy(at, after, sizeof(after));
    FlushInstructionCache(GetCurrentProcess(), at, sizeof(after));
    DWORD tmp = 0;
    (void)VirtualProtect(at, sizeof(after), old, &tmp);
    return std::memcmp(at, after, sizeof(after)) == 0;
}

}  // namespace mgpu::fg::xefg_scene
#endif  // _WIN32