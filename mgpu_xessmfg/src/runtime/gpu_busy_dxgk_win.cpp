// ============================================================================
//  gpu_busy_dxgk_win.cpp — 每进程真实 GPU 忙时（DXGK RunningTime）
//  见 include/mgpu/runtime/gpu_busy_dxgk.h 的设计说明。
// ============================================================================
#ifdef _WIN32
#ifndef NOMINMAX
#define NOMINMAX
#endif
#include <windows.h>
#include <d3dkmthk.h>
#include <cstdio>
#include <cstdint>
#include "mgpu/runtime/gpu_busy_dxgk.h"

namespace mgpu::gpu_busy {
namespace {

using QueryFn        = NTSTATUS (APIENTRY*)(const D3DKMT_QUERYSTATISTICS*);
using OpenLuidFn     = NTSTATUS (APIENTRY*)(D3DKMT_OPENADAPTERFROMLUID*);
using CloseAdapterFn = NTSTATUS (APIENTRY*)(const D3DKMT_CLOSEADAPTER*);

constexpr ULONG kMaxNodes = 32;

struct State {
    bool           tried = false;
    bool           ok = false;
    QueryFn        q = nullptr;
    CloseAdapterFn close_adapter = nullptr;
    D3DKMT_HANDLE  adapter = 0;
    LUID           luid{};
    HANDLE         hproc = nullptr;      // 真句柄（OpenProcess）；失败则用伪句柄
    ULONG          nodes = 0;
    uint64_t       prev[kMaxNodes]{};
    uint64_t       last_us = 0;
    uint64_t       calls = 0;
    uint64_t       prev_total = 0;
    char           stat[64] = "uninit";
};
State  g;
SRWLOCK g_lk = SRWLOCK_INIT;

void set_stat(const char* s) {
    std::snprintf(g.stat, sizeof(g.stat), "%s", (s != nullptr) ? s : "");
}

bool query_node(ULONG node, uint64_t* out_us) {
    if (g.q == nullptr) { return false; }
    D3DKMT_QUERYSTATISTICS qs{};
    qs.Type = D3DKMT_QUERYSTATISTICS_PROCESS_NODE;
    qs.AdapterLuid = g.luid;
    qs.hProcess = g.hproc;
    qs.QueryNode.NodeId = node;
    const NTSTATUS st = g.q(&qs);
    if (st != 0) { return false; }
    const LARGE_INTEGER rt = qs.QueryResult.ProcessNodeInformation.RunningTime;
    *out_us = (rt.QuadPart > 0) ? static_cast<uint64_t>(rt.QuadPart) : 0ull;
    return true;
}

}  // namespace

bool init(const LUID& luid) {
    AcquireSRWLockExclusive(&g_lk);
    if (g.tried) { const bool r = g.ok; ReleaseSRWLockExclusive(&g_lk); return r; }
    g.tried = true;
    HMODULE m = GetModuleHandleW(L"gdi32.dll");
    if (m == nullptr) { m = LoadLibraryW(L"gdi32.dll"); }
    if (m == nullptr) { set_stat("unavailable(no gdi32)"); ReleaseSRWLockExclusive(&g_lk); return false; }
    g.q = reinterpret_cast<QueryFn>(reinterpret_cast<void*>(GetProcAddress(m, "D3DKMTQueryStatistics")));
    const OpenLuidFn oa = reinterpret_cast<OpenLuidFn>(
        reinterpret_cast<void*>(GetProcAddress(m, "D3DKMTOpenAdapterFromLuid")));
    g.close_adapter = reinterpret_cast<CloseAdapterFn>(
        reinterpret_cast<void*>(GetProcAddress(m, "D3DKMTCloseAdapter")));
    if (g.q == nullptr || oa == nullptr) {
        set_stat("unavailable(no export)");
        ReleaseSRWLockExclusive(&g_lk);
        return false;
    }
    D3DKMT_OPENADAPTERFROMLUID o{};
    o.AdapterLuid = luid;
    const NTSTATUS st = oa(&o);
    if (st != 0 || o.hAdapter == 0) {
        std::snprintf(g.stat, sizeof(g.stat), "unavailable(open nt=0x%08X)", static_cast<unsigned>(st));
        ReleaseSRWLockExclusive(&g_lk);
        return false;
    }
    g.adapter = o.hAdapter;
    g.luid = luid;
    g.hproc = OpenProcess(PROCESS_QUERY_INFORMATION | PROCESS_ALL_ACCESS, FALSE, GetCurrentProcessId());
    if (g.hproc == nullptr) { g.hproc = GetCurrentProcess(); }   // 伪句柄也能用（实测）
    if (g.hproc == INVALID_HANDLE_VALUE) { g.hproc = GetCurrentProcess(); }
    // NodeCount
    {
        D3DKMT_QUERYSTATISTICS qs{};
        qs.Type = D3DKMT_QUERYSTATISTICS_PROCESS;
        qs.AdapterLuid = luid;
        qs.hProcess = g.hproc;
        const NTSTATUS s2 = g.q(&qs);
        if (s2 == 0) {
            ULONG nc = qs.QueryResult.ProcessInformation.NodeCount;
            if (nc == 0) { nc = 1; }
            g.nodes = (nc > kMaxNodes) ? kMaxNodes : nc;
        } else {
            g.nodes = 1;
        }
    }
    // 播种（避免首个 delta 把历史累计算进来）
    for (ULONG n = 0; n < g.nodes; ++n) { (void)query_node(n, &g.prev[n]); }
    {   // 整卡 node0 也播种
        D3DKMT_QUERYSTATISTICS qn{};
        qn.Type = D3DKMT_QUERYSTATISTICS_NODE;
        qn.AdapterLuid = luid;
        qn.QueryNode.NodeId = 0;
        if (g.q(&qn) == 0) {
            const LARGE_INTEGER rt = qn.QueryResult.NodeInformation.GlobalInformation.RunningTime;
            g.prev_total = (rt.QuadPart > 0) ? static_cast<uint64_t>(rt.QuadPart) : 0ull;
        }
    }
    g.ok = true;
    std::snprintf(g.stat, sizeof(g.stat), "ok(nodes=%u luid=%08lX:%08lX)",
                  static_cast<unsigned>(g.nodes),
                  static_cast<unsigned long>(luid.HighPart), static_cast<unsigned long>(luid.LowPart));
    ReleaseSRWLockExclusive(&g_lk);
    return true;
}

bool ready() {
    AcquireSRWLockShared(&g_lk);
    const bool r = g.ok;
    ReleaseSRWLockShared(&g_lk);
    return r;
}

// ★ 2026-12-27 实测（RX 6750 GRE）：RunningTime 的单位是 **100 ns**（不是头文件注释写的 µs）
//   校准：10×1GiB 拷贝 wall=74.7ms，RunningTime 增量 741424 → 741424×100ns = 74.1ms ✔
//   （满负荷 7s 循环：增量/1e7 = 6.93s = 99% 占用；两进程并发各 ≈49%；均与 wall 一致）
static inline uint64_t raw100ns_to_us(uint64_t raw) { return raw / 10ull; }

// ★★ 2026-12-27（真机发现）：**不能把 15 个 node 相加**。不同 node 是并行的引擎
//   （显卡 node0=3D、还有 compute / SDMA / 视频 等），同一时刻多个 node 可以同时在跑 →
//   相加会超过 100%（PRAGMATA 实测 sum=29ms/帧 + 消费者 sum=37ms/批 > tick 41.7ms，
//   而旧的队列探针只有 17ms）。自动 k 的 tick 预算只对「3D/graphics 引擎」有意义 ⇒
//   对外 give_us() = **node0（graphics node）** 的增量；另外保留 sum 作诊断（DEBUG 用）。
uint64_t take_us() {
    AcquireSRWLockExclusive(&g_lk);
    if (!g.ok) { ReleaseSRWLockExclusive(&g_lk); return 0ull; }
    uint64_t d = 0ull;
    // 先把所有 node 的 prev 都推进（避免以后单独取某个 node 时把历史算进来）
    for (ULONG n = 0; n < g.nodes; ++n) {
        uint64_t cur = 0ull;
        if (!query_node(n, &cur)) { continue; }
        const uint64_t delta = (cur >= g.prev[n]) ? (cur - g.prev[n]) : 0ull;
        g.prev[n] = cur;
        if (n == 0u) { d = delta; }
    }
    ++g.calls;
    g.last_us = raw100ns_to_us(d);
    ReleaseSRWLockExclusive(&g_lk);
    return g.last_us;
}

// 诊断：所有 node 之和（并行引擎会重复计时，**不要**用它做预算）
uint64_t take_sum_us() {
    AcquireSRWLockExclusive(&g_lk);
    if (!g.ok) { ReleaseSRWLockExclusive(&g_lk); return 0ull; }
    uint64_t sum = 0ull;
    for (ULONG n = 0; n < g.nodes; ++n) {
        uint64_t cur = 0ull;
        if (!query_node(n, &cur)) { continue; }
        if (cur >= g.prev[n]) { sum += (cur - g.prev[n]); }
        g.prev[n] = cur;
    }
    ReleaseSRWLockExclusive(&g_lk);
    return raw100ns_to_us(sum);
}

// ★ 诊断：整卡（全部进程）node0 的 GPU 忙时增量（µs）——用来核对「进程之和 ≈ 整卡」
uint64_t take_total_us() {
    AcquireSRWLockExclusive(&g_lk);
    if (!g.ok || g.q == nullptr) { ReleaseSRWLockExclusive(&g_lk); return 0ull; }
    D3DKMT_QUERYSTATISTICS qs{};
    qs.Type = D3DKMT_QUERYSTATISTICS_NODE;
    qs.AdapterLuid = g.luid;
    qs.QueryNode.NodeId = 0;
    uint64_t cur = 0ull;
    if (g.q(&qs) == 0) {
        const LARGE_INTEGER rt = qs.QueryResult.NodeInformation.GlobalInformation.RunningTime;
        cur = (rt.QuadPart > 0) ? static_cast<uint64_t>(rt.QuadPart) : 0ull;
    }
    uint64_t d = 0ull;
    if (cur >= g.prev_total) { d = cur - g.prev_total; }
    g.prev_total = cur;
    ReleaseSRWLockExclusive(&g_lk);
    return raw100ns_to_us(d);
}

uint64_t last_us() {
    AcquireSRWLockShared(&g_lk);
    const uint64_t v = g.last_us;
    ReleaseSRWLockShared(&g_lk);
    return v;
}

const char* status() { return g.stat; }

void shutdown() {
    AcquireSRWLockExclusive(&g_lk);
    if (g.ok && g.close_adapter != nullptr && g.adapter != 0) {
        D3DKMT_CLOSEADAPTER ca{};
        ca.hAdapter = g.adapter;
        (void)g.close_adapter(&ca);
    }
    if (g.hproc != nullptr && g.hproc != INVALID_HANDLE_VALUE &&
        g.hproc != GetCurrentProcess()) {
        CloseHandle(g.hproc);
    }
    g.adapter = 0; g.hproc = nullptr; g.ok = false; g.tried = true;
    set_stat("closed");
    ReleaseSRWLockExclusive(&g_lk);
}

}  // namespace mgpu::gpu_busy
#endif
