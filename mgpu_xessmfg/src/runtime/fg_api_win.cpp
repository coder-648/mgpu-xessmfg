// ============================================================================
//  mgpu_xessmfg / src / runtime / fg_api_win.cpp   （Windows 专用，自有实现）
//
//  实现 `MgpuFgApi` 表（ABI v4，见 third_party/mgpu_contract/mgpu_fg_api.h）并导出
//  `MgpuFgGetApi`，供 xess_mfg_producer.dll 在 api_start 时拿到订阅口。
//
//  设计（12.6 方案 A）：
//   · 记录发布走订阅 sink（同步、Evaluate 线程、命令列表仍打开）；
//   · 本文件不含任何 GPU/传输代码，也不做限帧 —— fakerFG 只当“记录源”；
//   · 日志写 fakerFG.dll 同目录的 fakerFG.log，与 producer 自己的日志并列。
// ============================================================================
#ifdef _WIN32
#ifndef NOMINMAX
#define NOMINMAX
#endif
#include <windows.h>
#include <cstdio>
#include <cstring>
#include <cwchar>

#include "mgpu/runtime/fg_api.h"
#include "mgpu/runtime/fg_governor.h"

namespace mgpu::fg {
namespace {

constexpr int      kMaxSinks   = 4;
constexpr uint32_t kApiVersion = MGPU_FG_API_VERSION;

SRWLOCK           g_lock = SRWLOCK_INIT;
MgpuFgFrameSink   g_sink[kMaxSinks]{};
void*             g_user[kMaxSinks]{};
int               g_sink_n = 0;

MgpuFgFrame       g_record{};
uint64_t          g_seq = 0;          // 单调发布序号
uint32_t          g_mode = MGPU_FG_MODE_IDLE;
uint32_t          g_generation = 0;
bool              g_have = false;

// 本模块内的一个字节：只用它的**地址**当模块锚点（避免把函数指针
// reinterpret_cast 成 LPCWSTR，MSVC /permissive- 下更稳）。
const char kModuleAnchor = 0;

// fakerFG.log（模块同目录；失败则忽略日志，不影响功能）。
HANDLE log_handle() {
    static HANDLE h = INVALID_HANDLE_VALUE;
    static bool tried = false;
    if (h != INVALID_HANDLE_VALUE || tried) { return h; }
    tried = true;
    HMODULE self = nullptr;
    if (GetModuleHandleExW(GET_MODULE_HANDLE_EX_FLAG_FROM_ADDRESS |
                               GET_MODULE_HANDLE_EX_FLAG_UNCHANGED_REFCOUNT,
                           reinterpret_cast<LPCWSTR>(&kModuleAnchor), &self) == FALSE ||
        self == nullptr) {
        return h;
    }
    // MGPU_LOG_DIR（测试目录）优先：把日志写到独立测试目录，不污染游戏目录。
    char dir_a[MAX_PATH]{};
    if (GetEnvironmentVariableA("MGPU_LOG_DIR", dir_a, MAX_PATH) > 0 && dir_a[0] != '\0') {
        wchar_t dir_w[MAX_PATH]{};
        MultiByteToWideChar(CP_UTF8, 0, dir_a, -1, dir_w, MAX_PATH);
        wcscat_s(dir_w, MAX_PATH, (dir_a[strlen(dir_a) - 1] == '\\' || dir_a[strlen(dir_a) - 1] == '/')
                                      ? L"fakerFG.log" : L"\\fakerFG.log");
        h = CreateFileW(dir_w, FILE_APPEND_DATA, FILE_SHARE_READ | FILE_SHARE_WRITE, nullptr,
                        OPEN_ALWAYS, FILE_ATTRIBUTE_NORMAL, nullptr);
        if (h != INVALID_HANDLE_VALUE) { return h; }
    }
    wchar_t path[MAX_PATH]{};
    if (GetModuleFileNameW(self, path, MAX_PATH) == 0) { return h; }
    wchar_t* slash = wcsrchr(path, L'\\');
    if (slash == nullptr) { return h; }
    lstrcpyW(slash + 1, L"fakerFG.log");
    h = CreateFileW(path, FILE_APPEND_DATA, FILE_SHARE_READ | FILE_SHARE_WRITE, nullptr,
                    OPEN_ALWAYS, FILE_ATTRIBUTE_NORMAL, nullptr);
    return h;
}

// ---- MgpuFgApi v1..v4 表项 -------------------------------------------------
uint32_t MGPU_FG_CALL api_mode(void) { return g_mode; }

int MGPU_FG_CALL api_frame_available(void) { return g_have ? 1 : 0; }

int MGPU_FG_CALL api_acquire(MgpuFgFrame* out) {
    if (out == nullptr || !g_have) { return 1; }
    AcquireSRWLockShared(&g_lock);
    *out = g_record;
    ReleaseSRWLockShared(&g_lock);
    return 0;
}

void MGPU_FG_CALL api_release(void) { g_have = false; }

void MGPU_FG_CALL api_log(const char* line) { fg_log(line); }

void* MGPU_FG_CALL api_shared_block(uint32_t* out_version) {
    if (out_version != nullptr) { *out_version = 0u; }
    return nullptr;   // Track B 的共享块由 producer 自己建（xm v1），不走 fakerFG
}

int MGPU_FG_CALL api_subscribe(MgpuFgFrameSink sink, void* user) {
    if (sink == nullptr) { return 1; }
    AcquireSRWLockExclusive(&g_lock);
    int rc = 1;
    for (int i = 0; i < kMaxSinks; ++i) {
        if (g_sink[i] == sink && g_user[i] == user) { rc = 0; break; }   // 幂等
        if (g_sink[i] == nullptr) {
            g_sink[i] = sink;
            g_user[i] = user;
            ++g_sink_n;
            rc = 0;
            break;
        }
    }
    ReleaseSRWLockExclusive(&g_lock);
    return rc;
}

void MGPU_FG_CALL api_unsubscribe(void) {
    AcquireSRWLockExclusive(&g_lock);
    for (int i = 0; i < kMaxSinks; ++i) { g_sink[i] = nullptr; g_user[i] = nullptr; }
    g_sink_n = 0;
    ReleaseSRWLockExclusive(&g_lock);
}

const MgpuFgApi g_api{
    sizeof(MgpuFgApi),
    kApiVersion,
    &api_mode,
    &api_frame_available,
    &api_acquire,
    &api_release,
    &api_log,
    &api_shared_block,
    &api_subscribe,
    &api_unsubscribe,
};

}  // namespace

void fg_log(const char* line) {
    if (line == nullptr) { return; }
    const HANDLE h = log_handle();
    if (h == INVALID_HANDLE_VALUE || h == nullptr) { return; }
    DWORD written = 0;
    WriteFile(h, line, static_cast<DWORD>(std::strlen(line)), &written, nullptr);
    WriteFile(h, "\r\n", 2, &written, nullptr);
}

void fg_publish(MgpuFgFrame& frame) {
    // ★ 2026-12-23（76）：真实 FG 数据到达 = 游戏在出 FG 帧 → 通知 FgGovernor。
    fg_governor_fg_evidence();
    frame.size = static_cast<uint32_t>(sizeof(MgpuFgFrame));
    frame.version = kFgRecordVersion;
    frame.mode = g_mode;
    // 2026-12-20 diag: provider 用 frame.generation 携带来源 lane（1=SL 2=NGX 3=upscaler）；
    //   0 时退回普通 generation。
    frame.generation = (frame.generation != 0u) ? frame.generation : g_generation;

    AcquireSRWLockExclusive(&g_lock);
    frame.seq = ++g_seq;
    g_record = frame;          // 持有副本，供 poll 式 acquire()（v1 兼容）
    g_have = true;
    MgpuFgFrameSink sinks[kMaxSinks];
    void* users[kMaxSinks];
    int n = 0;
    for (int i = 0; i < kMaxSinks; ++i) {
        if (g_sink[i] == nullptr) { continue; }
        sinks[n] = g_sink[i];
        users[n] = g_user[i];
        ++n;
    }
    ReleaseSRWLockExclusive(&g_lock);

    // 同步投递：sink 里 producer 记录拷贝命令；必须在 Evaluate 窗口内完成。
    // 锁外调用，避免 sink 内再调用 api 时自锁。
    for (int i = 0; i < n; ++i) {
        sinks[i](&frame, users[i]);
    }
}

const MgpuFgApi* fg_api_table() { return &g_api; }

void fg_set_mode(uint32_t mode) {
    if (g_mode == mode) { return; }
    g_mode = mode;
    char line[96];
    std::snprintf(line, sizeof(line), "fg api: mode=%u", static_cast<unsigned>(mode));
    fg_log(line);
}

void fg_bump_generation() {
    ++g_generation;
    char line[96];
    std::snprintf(line, sizeof(line), "fg api: generation=%u",
                  static_cast<unsigned>(g_generation));
    fg_log(line);
}

uint64_t fg_latest_seq() {
    AcquireSRWLockShared(&g_lock);
    const uint64_t s = g_seq;
    ReleaseSRWLockShared(&g_lock);
    return s;
}

uint32_t fg_subscribers() {
    AcquireSRWLockShared(&g_lock);
    const uint32_t n = static_cast<uint32_t>(g_sink_n);
    ReleaseSRWLockShared(&g_lock);
    return n;
}

}  // namespace mgpu::fg

extern "C" __declspec(dllexport) const MgpuFgApi* MGPU_FG_CALL
MgpuFgGetApi(uint32_t min_version, uint32_t max_version) {
    if (min_version > MGPU_FG_API_VERSION || max_version < MGPU_FG_API_VERSION) {
        return nullptr;
    }
    return mgpu::fg::fg_api_table();
}
#endif  // _WIN32
