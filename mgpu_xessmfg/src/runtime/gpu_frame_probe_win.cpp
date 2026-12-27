// ============================================================================
//  gpu_frame_probe_win.cpp — GPU 帧忙时探针（仅观测；V21b 线程安全/无阻塞版）
//
//  ★ V21b（2026-12-22）：修复真机 device removed（0x887A0005）崩溃：
//    · 旧版 4 槽 ts 环形 allocator 在“2ms 等待超时”后仍 Reset → 在飞重置 → device removed；
//      且无锁，UE5 多线程提交（~30 次 ExecuteCommandLists/帧）竞争。
//    · 新版：8 槽、**只用 fence 已完成的槽**（无阻塞等待；没有空闲槽就本帧不插桩）；
//      SRWLOCK 保护全部状态；每帧只插 2 条 ts-only list：
//        首提交前（start） + Present 入口（end，在限帧等待之前，排在所有渲染命令之后）。
//      busy = end − start = 从首个渲染提交到最后一帧工作完成（GPU 做满时≈GPU 忙时；
//      CPU-bound 且提交分散时会含提交间隙，属上界——先观测用）。
// ============================================================================
#ifdef _WIN32
#ifndef NOMINMAX
#define NOMINMAX
#endif
#include <windows.h>
#include <d3d12.h>
#include <dxgi1_6.h>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <cstdint>
#include <vector>
#include <utility>
#include "mgpu/runtime/gpu_frame_probe.h"
#include "mgpu/runtime/fg_api.h"   // fg_log（把 DXGK 状态写进 fakerFG.log）
#include "mgpu/runtime/gpu_busy_dxgk.h"   // ★★ 2026-12-27：DXGK 每进程真实 GPU 忙时（引擎无关）
#include "mgpu/shim/shim_ini_win.h"             // env 缺失时回退 exe 同目录 mgpu_shim.ini
#include "mgpu_shared.h"                       // DfSync.gpu（DfGpuBusy 发布给消费者）

namespace mgpu::gpuprobe {
namespace {

constexpr UINT kQ = 1024;
constexpr int  kMaxFrames = 96;
constexpr int  kTsSlots = 64;

bool g_enabled = false;
bool g_inited = false;
// ★★ 2026-12-27：DXGK 每进程 GPU 忙时（独立于 timestamp 探针；引擎无关）
bool g_own_on = false;        // env MGPU_GPU_BUSY_DXGK（默认开）
bool g_own_inited = false;    // gpu_busy::init 成功过
constexpr int kOwnN = 128;    // 1Hz 统计环
double g_ownRing[kOwnN]{};
int    g_ownI = 0, g_ownCount = 0;
uint32_t g_ownLastUs = 0;
ULONGLONG g_ownLastPubMs = 0;
uint32_t g_ownWinSamples = 0;
ID3D12CommandQueue* g_q = nullptr;
ID3D12Device* g_dev = nullptr;
ID3D12Fence* g_fence = nullptr;
UINT64 g_fv = 0;
UINT64 g_tsFreq = 0;
ID3D12QueryHeap* g_qh = nullptr;
ID3D12Resource* g_rb = nullptr;
UINT64* g_rbPtr = nullptr;

using ExecFn = void (STDMETHODCALLTYPE*)(ID3D12CommandQueue*, UINT, ID3D12CommandList* const*);
ExecFn g_origExec = nullptr;
bool g_vtPatched = false;

struct TsSlot { ID3D12CommandAllocator* a = nullptr; ID3D12GraphicsCommandList* l = nullptr; UINT64 fv = 0; };
TsSlot g_ts[kTsSlots];
int g_tsNext = 0;
// resolve 专用持久对象
ID3D12CommandAllocator* g_rA = nullptr;
ID3D12GraphicsCommandList* g_rL = nullptr;
UINT64 g_rFv = 0;

SRWLOCK g_lk = SRWLOCK_INIT;

int g_qNext = 0;
int g_curFirst = -1, g_curLast = -1, g_curN = 0;   // 兼容保留（现用 g_curPairs）
struct FrameOut { std::vector<std::pair<int,int>> pairs; double wallMs; };
std::vector<FrameOut> g_pend;
std::vector<std::pair<int,int>> g_curPairs;
LARGE_INTEGER g_lastPresentQpc{};
bool g_haveLastPresent = false;
bool g_reading = false;
UINT64 g_readFv = 0;
std::vector<FrameOut> g_readFrames;
FILE* g_csv = nullptr;
UINT64 g_frameSeq = 0;
UINT64 g_emitted = 0;
UINT64 g_skipped = 0;
// ★ V21e：DfSync.gpu 发布（统计环 128 帧 + 1Hz 发布）
HANDLE g_syncMap = nullptr;
mgpu::DfSync* g_sync = nullptr;
constexpr int kStatN = 128;
double g_stBusy[kStatN]{};
double g_stWall[kStatN]{};
int    g_stPairs[kStatN]{};
int    g_stI = 0, g_stCount = 0;
ULONGLONG g_lastPubMs = 0;

void TryOpenSyncLocked() {
    if (g_sync != nullptr) { return; }
    HANDLE h = OpenFileMappingW(FILE_MAP_ALL_ACCESS, FALSE, mgpu::kDfSyncName);
    if (h == nullptr) { return; }
    void* v = MapViewOfFile(h, FILE_MAP_ALL_ACCESS, 0, 0, sizeof(mgpu::DfSync));
    if (v == nullptr) { CloseHandle(h); return; }
    g_syncMap = h;
    g_sync = static_cast<mgpu::DfSync*>(v);
}

void PublishGpuStatsLocked() {
    if (g_sync == nullptr || g_stCount < 8) { return; }
    const ULONGLONG nowMs = GetTickCount64();
    if (nowMs - g_lastPubMs < 1000ull) { return; }
    g_lastPubMs = nowMs;
    const int n = (g_stCount < kStatN) ? g_stCount : kStatN;
    double b[kStatN], w[kStatN]; int pp[kStatN];
    for (int i = 0; i < n; ++i) {
        const int idx = (g_stCount < kStatN) ? i : ((g_stI + i) % kStatN);
        b[i] = g_stBusy[idx]; w[i] = g_stWall[idx]; pp[i] = g_stPairs[idx];
    }
    auto sortd = [](double* a, int m) { for (int i = 1; i < m; ++i) { double v = a[i]; int j = i - 1; while (j >= 0 && a[j] > v) { a[j + 1] = a[j]; --j; } a[j + 1] = v; } };
    auto sorti = [](int* a, int m) { for (int i = 1; i < m; ++i) { int v = a[i]; int j = i - 1; while (j >= 0 && a[j] > v) { a[j + 1] = a[j]; --j; } a[j + 1] = v; } };
    sortd(b, n); sortd(w, n); sorti(pp, n);
    auto p = [n](double* a, double q) { return a[(int)(q * (n - 1))]; };
    auto pi = [n](int* a, double q) { return a[(int)(q * (n - 1))]; };
    g_sync->gpu.valid = mgpu::kDfGpuBusyValid;
    g_sync->gpu.qpc_ms = (uint32_t)nowMs;
    g_sync->gpu.frames = (uint32_t)n;
    g_sync->gpu.busy_p50_us = (uint32_t)(p(b, 0.50) * 1000.0);
    g_sync->gpu.busy_p90_us = (uint32_t)(p(b, 0.90) * 1000.0);
    g_sync->gpu.wall_p50_us = (uint32_t)(p(w, 0.50) * 1000.0);
    g_sync->gpu.intercepts_p50 = (uint32_t)pi(pp, 0.50);
    g_sync->gpu.window_ms = 1000u;
    MemoryBarrier();
    InterlockedIncrement(reinterpret_cast<volatile LONG*>(&g_sync->gpu.gen));
}


// 取一个 fence 已完成的 ts 槽；没有就返回 nullptr（不等待、不重置在飞对象）
TsSlot* FreeSlotLocked() {
    if (g_dev == nullptr || g_fence == nullptr) { return nullptr; }
    for (int i = 0; i < kTsSlots; ++i) {
        TsSlot& s = g_ts[(g_tsNext + i) % kTsSlots];
        if (s.fv != 0 && g_fence->GetCompletedValue() < s.fv) { continue; }
        if (s.a == nullptr) {
            if (FAILED(g_dev->CreateCommandAllocator(D3D12_COMMAND_LIST_TYPE_DIRECT, IID_PPV_ARGS(&s.a))) ||
                FAILED(g_dev->CreateCommandList(0, D3D12_COMMAND_LIST_TYPE_DIRECT, s.a, nullptr,
                                                IID_PPV_ARGS(&s.l)))) {
                return nullptr;
            }
            (void)s.l->Close();
        }
        g_tsNext = (g_tsNext + i + 1) % kTsSlots;
        return &s;
    }
    return nullptr;
}

bool SubmitTsLocked(int idx) {
    if (g_origExec == nullptr) { return false; }
    TsSlot* s = FreeSlotLocked();
    if (s == nullptr) { ++g_skipped; return false; }
    if (FAILED(s->a->Reset())) { s->fv = 0; ++g_skipped; return false; }
    s->l->Reset(s->a, nullptr);
    s->l->EndQuery(g_qh, D3D12_QUERY_TYPE_TIMESTAMP, (UINT)idx);
    (void)s->l->Close();
    ID3D12CommandList* ls[1] = { s->l };
    g_origExec(g_q, 1, ls);
    const UINT64 fv = ++g_fv;
    (void)g_q->Signal(g_fence, fv);
    s->fv = fv;
    return true;
}

void STDMETHODCALLTYPE HookExec(ID3D12CommandQueue* self, UINT n, ID3D12CommandList* const* ls) {
    if (g_origExec == nullptr) { return; }
    if (self != g_q) { g_origExec(self, n, ls); return; }
    int idxBefore = -1, idxAfter = -1;
    bool frameOpen = false;
    AcquireSRWLockExclusive(&g_lk);
    if (g_enabled && !g_reading && g_qNext + 2 <= (int)kQ) {
        // 每笔提交成对：(before, after) 两个 timestamp，duration_i = after_i − before_i
        idxBefore = g_qNext;
        if (SubmitTsLocked(idxBefore)) {
            idxAfter = g_qNext + 1;
            g_qNext += 2;
            frameOpen = true;
        }
    }
    ReleaseSRWLockExclusive(&g_lk);
    g_origExec(self, n, ls);
    if (frameOpen) {
        AcquireSRWLockExclusive(&g_lk);
        if (g_enabled && !g_reading && SubmitTsLocked(idxAfter)) {
            if (g_curFirst == -1) { g_curFirst = idxBefore; }
            g_curLast = idxAfter;
            ++g_curN;
            if (g_curPairs.size() < 128u) { g_curPairs.emplace_back(idxBefore, idxAfter); }
        }
        ReleaseSRWLockExclusive(&g_lk);
    }
}

void PatchVtable(ID3D12CommandQueue* q) {
    if (g_vtPatched) { return; }
    void** vt = *reinterpret_cast<void***>(q);
    if (vt == nullptr || vt[10] == nullptr) { return; }
    g_origExec = reinterpret_cast<ExecFn>(vt[10]);
    DWORD op = 0;
    if (VirtualProtect(&vt[10], sizeof(void*), PAGE_READWRITE, &op) == FALSE) { return; }
    vt[10] = reinterpret_cast<void*>(&HookExec);
    VirtualProtect(&vt[10], sizeof(void*), op, &op);
    g_vtPatched = true;
}

void OpenCsvLocked() {
    if (g_csv != nullptr) { return; }
    const char* p = std::getenv("MGPU_GPU_PROBE_CSV");
    if (p == nullptr || p[0] == '\0') { p = "gpu_busy.csv"; }
    // ★ V21g：每次游戏启动清空（原来 append 会跨轮累积，分析要手动切段）
    g_csv = std::fopen(p, "wb");
    if (g_csv != nullptr) {
        std::fprintf(g_csv, "t_ms,frame,busy_ms,wall_ms,intercepts\n");
        std::fflush(g_csv);
    }
}

void EmitResolvedLocked() {
    if (!g_reading || g_fence == nullptr) { return; }
    if (g_fence->GetCompletedValue() < g_readFv) { return; }
    OpenCsvLocked();
    LARGE_INTEGER fq{}; QueryPerformanceFrequency(&fq);
    LARGE_INTEGER now{}; QueryPerformanceCounter(&now);
    const double tMs = (fq.QuadPart > 0) ? ((double)now.QuadPart * 1000.0 / (double)fq.QuadPart) : 0.0;
    for (const FrameOut& f : g_readFrames) {
        double busy = 0.0;
        for (const auto& pr : f.pairs) {
            const UINT64 a = g_rbPtr[pr.first], b = g_rbPtr[pr.second];
            if (b > a) { busy += (double)(b - a); }
        }
        busy = busy * 1000.0 / (double)g_tsFreq;
        ++g_frameSeq; ++g_emitted;
        if (g_csv != nullptr) {
            std::fprintf(g_csv, "%.1f,%llu,%.3f,%.3f,%d\n", tMs,
                         (unsigned long long)g_frameSeq, busy, f.wallMs, (int)f.pairs.size());
        }
        // ★ V21e：进统计环（供 DfSync.gpu 发布）
        if (f.wallMs > 0.0 && busy >= 0.0) {
            g_stBusy[g_stI] = busy; g_stWall[g_stI] = f.wallMs; g_stPairs[g_stI] = (int)f.pairs.size();
            g_stI = (g_stI + 1) % kStatN;
            if (g_stCount < kStatN) { ++g_stCount; }
        }
    }
    PublishGpuStatsLocked();
    if (g_csv != nullptr) { std::fflush(g_csv); }
    g_readFrames.clear();
    g_reading = false;
    g_qNext = 0;
}

void StartResolveLocked() {
    if (g_pend.empty()) { return; }
    if (g_rA == nullptr || g_rL == nullptr) {
        if (FAILED(g_dev->CreateCommandAllocator(D3D12_COMMAND_LIST_TYPE_DIRECT, IID_PPV_ARGS(&g_rA))) ||
            FAILED(g_dev->CreateCommandList(0, D3D12_COMMAND_LIST_TYPE_DIRECT, g_rA, nullptr, IID_PPV_ARGS(&g_rL)))) {
            g_pend.clear(); g_qNext = 0; return;
        }
        (void)g_rL->Close();
    }
    if (g_rFv != 0 && g_fence->GetCompletedValue() < g_rFv) { return; }   // 上次还在飞：下帧再试（不阻塞）
    if (FAILED(g_rA->Reset())) { return; }
    g_rL->Reset(g_rA, nullptr);
    g_rL->ResolveQueryData(g_qh, D3D12_QUERY_TYPE_TIMESTAMP, 0u, (UINT)g_qNext, g_rb, 0u);
    (void)g_rL->Close();
    ID3D12CommandList* ls[1] = { g_rL };
    g_origExec(g_q, 1, ls);
    const UINT64 fv = ++g_fv;
    (void)g_q->Signal(g_fence, fv);
    g_rFv = fv;
    g_readFv = fv;
    g_readFrames.swap(g_pend);
    g_pend.clear();
    g_reading = true;
}

void Init() {
    if (g_inited) { return; }
    g_inited = true;
    (void)mgpu::shimini::buffer();   // 先应用 mgpu_shim.ini（Steam 启动拿不到 launcher env）
    const char* e = std::getenv("MGPU_GPU_PROBE");
    g_enabled = (e != nullptr && e[0] == '1');
    const char* eo = std::getenv("MGPU_GPU_BUSY_DXGK");
    g_own_on = !(eo != nullptr && eo[0] == '0');
}

}  // namespace

void on_queue(void* queue_or_device) {
    Init();
    if (queue_or_device == nullptr) { return; }
    // ★★ DXGK：timestamp 探针关闭时也要拿到 device/LUID 开统计（自动 k 的供给来源）
    if (g_own_on && !g_own_inited) {
        IUnknown* unk0 = static_cast<IUnknown*>(queue_or_device);
        ID3D12CommandQueue* q0 = nullptr;
        if (SUCCEEDED(unk0->QueryInterface(IID_PPV_ARGS(&q0))) && q0 != nullptr) {
            ID3D12Device* d0 = nullptr;
            if (SUCCEEDED(q0->GetDevice(IID_PPV_ARGS(&d0))) && d0 != nullptr) {
                const LUID l = d0->GetAdapterLuid();
                if (mgpu::gpu_busy::init(l)) {
                    g_own_inited = true;
                    char b[128];
                    std::snprintf(b, sizeof(b), "gpu busy (DXGK): %s", mgpu::gpu_busy::status());
                    mgpu::fg::fg_log(b);
                }
                d0->Release();
            }
            q0->Release();
        }
    }
    if (!g_enabled || g_q != nullptr) { return; }
    ID3D12CommandQueue* q = nullptr;
    IUnknown* unk = static_cast<IUnknown*>(queue_or_device);
    if (FAILED(unk->QueryInterface(IID_PPV_ARGS(&q))) || q == nullptr) { return; }
    ID3D12Device* dev = nullptr;
    if (FAILED(q->GetDevice(IID_PPV_ARGS(&dev))) || dev == nullptr) { q->Release(); return; }
    UINT64 freq = 0;
    if (FAILED(q->GetTimestampFrequency(&freq)) || freq == 0) { dev->Release(); q->Release(); return; }
    if (FAILED(dev->CreateFence(0, D3D12_FENCE_FLAG_NONE, IID_PPV_ARGS(&g_fence)))) { dev->Release(); q->Release(); return; }
    D3D12_QUERY_HEAP_DESC qhd{};
    qhd.Type = D3D12_QUERY_HEAP_TYPE_TIMESTAMP; qhd.Count = kQ;
    if (FAILED(dev->CreateQueryHeap(&qhd, IID_PPV_ARGS(&g_qh)))) { dev->Release(); q->Release(); return; }
    {
        D3D12_HEAP_PROPERTIES hp{}; hp.Type = D3D12_HEAP_TYPE_READBACK;
        D3D12_RESOURCE_DESC rd{}; rd.Dimension = D3D12_RESOURCE_DIMENSION_BUFFER;
        rd.Width = kQ * sizeof(UINT64); rd.Height = 1; rd.DepthOrArraySize = 1; rd.MipLevels = 1;
        rd.Format = DXGI_FORMAT_UNKNOWN; rd.SampleDesc.Count = 1;
        rd.Layout = D3D12_TEXTURE_LAYOUT_ROW_MAJOR;
        if (FAILED(dev->CreateCommittedResource(&hp, D3D12_HEAP_FLAG_NONE, &rd,
                D3D12_RESOURCE_STATE_COPY_DEST, nullptr, IID_PPV_ARGS(&g_rb))) ||
            FAILED(g_rb->Map(0, nullptr, (void**)&g_rbPtr))) {
            dev->Release(); q->Release(); return;
        }
    }
    AcquireSRWLockExclusive(&g_lk);
    g_q = q; g_dev = dev; g_tsFreq = freq;
    PatchVtable(g_q);
    OpenCsvLocked();
    TryOpenSyncLocked();
    ReleaseSRWLockExclusive(&g_lk);
}

void on_present() {
    Init();
    // ★★ 2026-12-27：DXGK 每进程真实 GPU 忙时（引擎无关；不依赖 timestamp 探针）
    if (g_own_on) {
        AcquireSRWLockExclusive(&g_lk);
        const uint64_t us = g_own_inited ? mgpu::gpu_busy::take_us() : 0ull;
        g_ownLastUs = static_cast<uint32_t>(us > 0xFFFFFFFFull ? 0xFFFFFFFFull : us);
        if (g_own_inited) { ++g_ownWinSamples; }
        g_ownRing[g_ownI] = static_cast<double>(g_ownLastUs);
        g_ownI = (g_ownI + 1) % kOwnN;
        if (g_ownCount < kOwnN) { ++g_ownCount; }
        if (g_sync == nullptr) { TryOpenSyncLocked(); }
        const ULONGLONG nowMs = GetTickCount64();
        if (g_sync != nullptr && g_ownCount >= 8 && (nowMs - g_ownLastPubMs) >= 1000ull) {
            g_ownLastPubMs = nowMs;
            double arr[kOwnN];
            const int n = (g_ownCount < kOwnN) ? g_ownCount : kOwnN;
            for (int i = 0; i < n; ++i) { arr[i] = g_ownRing[(g_ownI - n + i + 2 * kOwnN) % kOwnN]; }
            for (int i = 1; i < n; ++i) { double v = arr[i]; int j = i - 1; while (j >= 0 && arr[j] > v) { arr[j + 1] = arr[j]; --j; } arr[j + 1] = v; }
            auto& o = g_sync->gpu_own;
            o.valid = mgpu::kDfGpuOwnValid;
            o.qpc_ms = static_cast<uint32_t>(nowMs & 0xFFFFFFFFull);
            o.frames = static_cast<uint32_t>(n);
            o.p50_us = static_cast<uint32_t>(arr[static_cast<int>(0.50 * (n - 1))]);
            o.p90_us = static_cast<uint32_t>(arr[static_cast<int>(0.90 * (n - 1))]);
            o.last_us = g_ownLastUs;
            o.nodes = 0u;
            o.sample_hz = g_ownWinSamples;
            g_ownWinSamples = 0;
            MemoryBarrier();
            InterlockedIncrement(reinterpret_cast<volatile LONG*>(&o.gen));
        }
        ReleaseSRWLockExclusive(&g_lk);
    }
    if (!g_enabled) { return; }
    AcquireSRWLockExclusive(&g_lk);
    if (g_q == nullptr) { ReleaseSRWLockExclusive(&g_lk); return; }
    TryOpenSyncLocked();
    EmitResolvedLocked();
    LARGE_INTEGER now{}; QueryPerformanceCounter(&now);
    LARGE_INTEGER fq{}; QueryPerformanceFrequency(&fq);
    double wallMs = 0.0;
    if (g_haveLastPresent && fq.QuadPart > 0) {
        wallMs = (double)(now.QuadPart - g_lastPresentQpc.QuadPart) * 1000.0 / (double)fq.QuadPart;
    }
    g_lastPresentQpc = now;
    g_haveLastPresent = true;
    if (!g_reading && !g_curPairs.empty()) {
        FrameOut fo;
        fo.pairs.swap(g_curPairs);
        fo.wallMs = wallMs;
        g_pend.push_back(std::move(fo));
    }
    g_curPairs.clear();
    g_curFirst = -1; g_curLast = -1; g_curN = 0;
    if (!g_reading && (g_qNext + 8 > (int)kQ || (int)g_pend.size() >= kMaxFrames)) {
        StartResolveLocked();
    }
    ReleaseSRWLockExclusive(&g_lk);
}

}  // namespace mgpu::gpuprobe
#endif
