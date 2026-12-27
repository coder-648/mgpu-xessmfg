// ============================================================================
//  gpu_busy_probe_win.cpp — 验证：外部在 ExecuteCommandLists 前后插入
//  timestamp-only command list，能否逐帧准确测量 GPU 忙时（docs/rewrite/66 V20）
//
//  机制（与 shim 将采用的方式相同）：
//    - vtable patch ID3D12CommandQueue::ExecuteCommandLists（slot 10）
//    - 每次拦截到提交：在**同一队列**上先提交一条只写 EndQuery(TIMESTAMP) 的
//      极小 command list，再原提交，再提交一条 EndQuery(TIMESTAMP) → FIFO 保证
//      ts_before → work → ts_after 的 GPU 顺序；按“帧”（外部调用一次/多次提交）
//      聚合首尾 timestamp 得 GPU 忙时。
//    - 对照（ground truth）：workload command list 内部自带 start/end timestamp。
//    - 可 --sleep-ms 33 模拟外部限帧：验证测得的是 GPU 忙时而非帧间隔。
//    - 可 --alt a,b 逐帧交替不同 workload：验证逐帧精度。
//
//  用法: mgpu_gpu_busy_probe.exe [--frames 12] [--clears 400] [--alt 400,50]
//                               [--sleep-ms 0] [--w 2048] [--h 2048]
// ============================================================================
#define WIN32_LEAN_AND_MEAN
#include <windows.h>
#include <d3d12.h>
#include <dxgi1_6.h>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <vector>

static const UINT kQCap = 512;

struct FrameRec {
    int idxA = -1, idxB = -1;     // in-list ground truth
    int hkS = -1, hkT = -1;       // hook-inserted before/after
    int clears = 0;
    LARGE_INTEGER wall{ };
};

static ID3D12CommandQueue* g_q = nullptr;
static ID3D12Device* g_dev = nullptr;
static ID3D12Fence* g_fence = nullptr;
static HANDLE g_ev = nullptr;
static UINT64 g_fv = 0;
static ID3D12QueryHeap* g_qh = nullptr;
static ID3D12Resource* g_rb = nullptr;
static UINT64* g_rbPtr = nullptr;
static UINT64 g_tsFreq = 0;
static int g_qnext = 0;
static int g_curFrame = -1;
static std::vector<FrameRec> g_frames;
static int g_hookCalls = 0;
static void* g_origSlot = nullptr;

typedef void (STDMETHODCALLTYPE* ExecFn)(ID3D12CommandQueue*, UINT, ID3D12CommandList* const*);

static int AllocQ() {
    if (g_qnext >= (int)kQCap) { std::printf("FATAL: query ring exhausted\n"); std::exit(2); }
    return g_qnext++;
}

static void WaitFence(UINT64 fv) {
    if (fv == 0) { return; }
    if (g_fence->GetCompletedValue() >= fv) { return; }
    (void)g_fence->SetEventOnCompletion(fv, g_ev);
    (void)WaitForSingleObject(g_ev, 5000);
}

struct TsRing { ID3D12CommandAllocator* a = nullptr; ID3D12GraphicsCommandList* l = nullptr; UINT64 fv = 0; };
static TsRing g_ts[4];
static int g_tsNext = 0;

static void SubmitTs(int qidx) {
    TsRing& r = g_ts[g_tsNext++ & 3];
    if (r.a == nullptr) {
        if (FAILED(g_dev->CreateCommandAllocator(D3D12_COMMAND_LIST_TYPE_DIRECT, IID_PPV_ARGS(&r.a))) ||
            FAILED(g_dev->CreateCommandList(0, D3D12_COMMAND_LIST_TYPE_DIRECT, r.a, nullptr,
                                            IID_PPV_ARGS(&r.l)))) {
            std::printf("FATAL: ts list create failed\n"); std::exit(2);
        }
        (void)r.l->Close();
    }
    WaitFence(r.fv);
    r.a->Reset();
    r.l->Reset(r.a, nullptr);
    r.l->EndQuery(g_qh, D3D12_QUERY_TYPE_TIMESTAMP, (UINT)qidx);
    (void)r.l->Close();
    ID3D12CommandList* ls[1] = { r.l };
    ((ExecFn)g_origSlot)(g_q, 1, ls);
    const UINT64 fv = ++g_fv;
    (void)g_q->Signal(g_fence, fv);
    r.fv = fv;
}

static void STDMETHODCALLTYPE HookExec(ID3D12CommandQueue* self, UINT n, ID3D12CommandList* const* ls) {
    if (self == g_q && g_curFrame >= 0 && g_curFrame < (int)g_frames.size()) {
        ++g_hookCalls;
        FrameRec& f = g_frames[g_curFrame];
        const int s = AllocQ();
        SubmitTs(s);
        if (f.hkS < 0) { f.hkS = s; }
        ((ExecFn)g_origSlot)(self, n, ls);
        const int t = AllocQ();
        SubmitTs(t);
        f.hkT = t;
        return;
    }
    ((ExecFn)g_origSlot)(self, n, ls);
}

int main(int argc, char** argv) {
    int frames = 12;
    int clears = 400;
    int altA = -1, altB = -1;
    double sleepMs = 0.0;
    UINT w = 2048, h = 2048;
    for (int i = 1; i < argc; ++i) {
        auto next = [&]() -> const char* { return (i + 1 < argc) ? argv[++i] : ""; };
        if (!std::strcmp(argv[i], "--frames")) { frames = std::atoi(next()); }
        else if (!std::strcmp(argv[i], "--clears")) { clears = std::atoi(next()); }
        else if (!std::strcmp(argv[i], "--alt")) { const char* s = next(); altA = std::atoi(s); const char* c = std::strchr(s, ','); altB = c ? std::atoi(c + 1) : altA; }
        else if (!std::strcmp(argv[i], "--sleep-ms")) { sleepMs = std::atof(next()); }
        else if (!std::strcmp(argv[i], "--w")) { w = (UINT)std::atoi(next()); }
        else if (!std::strcmp(argv[i], "--h")) { h = (UINT)std::atoi(next()); }
    }
    if (frames > 100) { frames = 100; }
    g_frames.resize((size_t)frames);

    // ---- device / queue ----
    if (FAILED(D3D12CreateDevice(nullptr, D3D_FEATURE_LEVEL_11_0, IID_PPV_ARGS(&g_dev)))) {
        std::printf("FATAL: D3D12CreateDevice failed\n"); return 2;
    }
    D3D12_COMMAND_QUEUE_DESC qd{};
    qd.Type = D3D12_COMMAND_LIST_TYPE_DIRECT;
    if (FAILED(g_dev->CreateCommandQueue(&qd, IID_PPV_ARGS(&g_q)))) { std::printf("FATAL: queue\n"); return 2; }
    (void)g_q->GetTimestampFrequency(&g_tsFreq);
    if (FAILED(g_dev->CreateFence(0, D3D12_FENCE_FLAG_NONE, IID_PPV_ARGS(&g_fence)))) { std::printf("FATAL: fence\n"); return 2; }
    g_ev = CreateEventW(nullptr, FALSE, FALSE, nullptr);

    D3D12_QUERY_HEAP_DESC qhd{};
    qhd.Type = D3D12_QUERY_HEAP_TYPE_TIMESTAMP;
    qhd.Count = kQCap;
    if (FAILED(g_dev->CreateQueryHeap(&qhd, IID_PPV_ARGS(&g_qh)))) { std::printf("FATAL: query heap\n"); return 2; }
    {
        D3D12_HEAP_PROPERTIES hp{}; hp.Type = D3D12_HEAP_TYPE_READBACK;
        D3D12_RESOURCE_DESC rd{}; rd.Dimension = D3D12_RESOURCE_DIMENSION_BUFFER;
        rd.Width = kQCap * sizeof(UINT64); rd.Height = 1; rd.DepthOrArraySize = 1; rd.MipLevels = 1;
        rd.Format = DXGI_FORMAT_UNKNOWN; rd.SampleDesc.Count = 1;
        rd.Layout = D3D12_TEXTURE_LAYOUT_ROW_MAJOR;
        if (FAILED(g_dev->CreateCommittedResource(&hp, D3D12_HEAP_FLAG_NONE, &rd,
                D3D12_RESOURCE_STATE_COPY_DEST, nullptr, IID_PPV_ARGS(&g_rb))) ||
            FAILED(g_rb->Map(0, nullptr, (void**)&g_rbPtr))) {
            std::printf("FATAL: readback\n"); return 2;
        }
    }

    // ---- workload RT + RTV ----
    ID3D12Resource* rt = nullptr;
    {
        D3D12_HEAP_PROPERTIES hp{}; hp.Type = D3D12_HEAP_TYPE_DEFAULT;
        D3D12_RESOURCE_DESC rd{}; rd.Dimension = D3D12_RESOURCE_DIMENSION_TEXTURE2D;
        rd.Width = w; rd.Height = h; rd.DepthOrArraySize = 1; rd.MipLevels = 1;
        rd.Format = DXGI_FORMAT_R8G8B8A8_UNORM; rd.SampleDesc.Count = 1;
        rd.Flags = D3D12_RESOURCE_FLAG_ALLOW_RENDER_TARGET;
        D3D12_CLEAR_VALUE cv{}; cv.Format = DXGI_FORMAT_R8G8B8A8_UNORM;
        if (FAILED(g_dev->CreateCommittedResource(&hp, D3D12_HEAP_FLAG_NONE, &rd,
                D3D12_RESOURCE_STATE_RENDER_TARGET, &cv, IID_PPV_ARGS(&rt)))) {
            std::printf("FATAL: rt\n"); return 2;
        }
    }
    D3D12_DESCRIPTOR_HEAP_DESC hd{}; hd.Type = D3D12_DESCRIPTOR_HEAP_TYPE_RTV; hd.NumDescriptors = 1;
    ID3D12DescriptorHeap* rtvHeap = nullptr;
    if (FAILED(g_dev->CreateDescriptorHeap(&hd, IID_PPV_ARGS(&rtvHeap)))) { std::printf("FATAL: rtv heap\n"); return 2; }
    D3D12_CPU_DESCRIPTOR_HANDLE rtv = rtvHeap->GetCPUDescriptorHandleForHeapStart();
    g_dev->CreateRenderTargetView(rt, nullptr, rtv);

    // ---- vtable hook (slot 10 = ID3D12CommandQueue::ExecuteCommandLists) ----
    void*** vtbl = reinterpret_cast<void***>(g_q);
    g_origSlot = (*vtbl)[10];
    DWORD op = 0;
    VirtualProtect(&(*vtbl)[10], sizeof(void*), PAGE_READWRITE, &op);
    (*vtbl)[10] = reinterpret_cast<void*>(&HookExec);
    VirtualProtect(&(*vtbl)[10], sizeof(void*), op, &op);

    std::printf("device: gpu_ts_freq=%llu Hz  frames=%d clears=%d%s%s sleep_ms=%.1f\n",
                (unsigned long long)g_tsFreq, frames, clears,
                (altA >= 0) ? " alt=" : "", (altA >= 0) ? "set" : "", sleepMs);

    // ---- workload list ring ----
    ID3D12CommandAllocator* wA[4]{}; ID3D12GraphicsCommandList* wL[4]{}; UINT64 wFv[4]{};
    int wNext = 0;
    LARGE_INTEGER fq{}; QueryPerformanceFrequency(&fq);

    for (int f = 0; f < frames; ++f) {
        TsRing& r = g_ts[0]; (void)r;
        const int slot = wNext++ & 3;
        if (wA[slot] == nullptr) {
            if (FAILED(g_dev->CreateCommandAllocator(D3D12_COMMAND_LIST_TYPE_DIRECT, IID_PPV_ARGS(&wA[slot]))) ||
                FAILED(g_dev->CreateCommandList(0, D3D12_COMMAND_LIST_TYPE_DIRECT, wA[slot], nullptr,
                                                IID_PPV_ARGS(&wL[slot])))) {
                std::printf("FATAL: work list\n"); return 2;
            }
            (void)wL[slot]->Close();
        }
        WaitFence(wFv[slot]);
        wA[slot]->Reset();
        wL[slot]->Reset(wA[slot], nullptr);

        const int nc = (altA >= 0) ? ((f & 1) ? altB : altA) : clears;
        FrameRec& fr = g_frames[(size_t)f];
        fr.clears = nc;
        fr.idxA = AllocQ();
        fr.idxB = AllocQ();
        wL[slot]->EndQuery(g_qh, D3D12_QUERY_TYPE_TIMESTAMP, (UINT)fr.idxA);
        for (int c = 0; c < nc; ++c) {
            const FLOAT col[4] = { (FLOAT)((c * 7 + f * 13) & 255) / 255.0f, 0.25f, 0.5f, 1.0f };
            wL[slot]->ClearRenderTargetView(rtv, col, 0, nullptr);
        }
        wL[slot]->EndQuery(g_qh, D3D12_QUERY_TYPE_TIMESTAMP, (UINT)fr.idxB);
        (void)wL[slot]->Close();

        QueryPerformanceCounter(&fr.wall);
        g_curFrame = f;
        ID3D12CommandList* ls[1] = { wL[slot] };
        g_q->ExecuteCommandLists(1, ls);      // → 落入 HookExec
        g_curFrame = -1;
        const UINT64 fv = ++g_fv;
        (void)g_q->Signal(g_fence, fv);
        wFv[slot] = fv;
        if (sleepMs > 0.0) { Sleep((DWORD)sleepMs); }
    }

    // ---- resolve all timestamps ----
    WaitFence(g_fv);
    {
        ID3D12CommandAllocator* ra = nullptr; ID3D12GraphicsCommandList* rl = nullptr;
        g_dev->CreateCommandAllocator(D3D12_COMMAND_LIST_TYPE_DIRECT, IID_PPV_ARGS(&ra));
        g_dev->CreateCommandList(0, D3D12_COMMAND_LIST_TYPE_DIRECT, ra, nullptr, IID_PPV_ARGS(&rl));
        rl->ResolveQueryData(g_qh, D3D12_QUERY_TYPE_TIMESTAMP, 0, (UINT)g_qnext, g_rb, 0);
        (void)rl->Close();
        ID3D12CommandList* ls[1] = { rl };
        ((ExecFn)g_origSlot)(g_q, 1, ls);
        const UINT64 fv = ++g_fv;
        (void)g_q->Signal(g_fence, fv);
        WaitFence(fv);
    }

    std::printf("hook_calls=%d  query_used=%d\n", g_hookCalls, g_qnext);
    std::printf("frame  clears   inlist_ms  hook_ms   diff_us   wall_ms\n");
    double maxDiff = 0.0, sumHook = 0.0, sumIn = 0.0;
    for (int f = 0; f < frames; ++f) {
        const FrameRec& fr = g_frames[(size_t)f];
        const double inMs = (double)(g_rbPtr[fr.idxB] - g_rbPtr[fr.idxA]) * 1000.0 / (double)g_tsFreq;
        const double hkMs = (fr.hkS >= 0 && fr.hkT >= 0)
            ? (double)(g_rbPtr[fr.hkT] - g_rbPtr[fr.hkS]) * 1000.0 / (double)g_tsFreq : -1.0;
        const double diffUs = (hkMs - inMs) * 1000.0;
        double wallMs = 0.0;
        if (f > 0) { wallMs = (double)(fr.wall.QuadPart - g_frames[(size_t)f - 1].wall.QuadPart) * 1000.0 / (double)fq.QuadPart; }
        if (hkMs >= 0) { sumHook += hkMs; sumIn += inMs; if (diffUs < 0) diffUs; if ((diffUs > maxDiff) || (-diffUs > maxDiff)) { maxDiff = diffUs < 0 ? -diffUs : diffUs; } }
        std::printf("%5d  %6d   %8.3f  %8.3f  %+8.1f  %8.3f\n", f, fr.clears, inMs, hkMs, diffUs, wallMs);
    }
    std::printf("avg inlist=%.3f ms  avg hook=%.3f ms  max|diff|=%.1f us\n", sumIn / frames, sumHook / frames, maxDiff);
    return (g_hookCalls > 0) ? 0 : 3;
}
