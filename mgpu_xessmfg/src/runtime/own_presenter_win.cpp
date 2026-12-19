// ============================================================================
//  mgpu_xessmfg / src / runtime / own_presenter_win.cpp
//
//  S2「自持呈现」接线前的门禁自检（见 own_presenter_win.h）。
//  在消费者自己的 device/队列/尺寸上跑：Resolve → (解锁) → CreateContext
//  → Init → 自建输出 → 一帧 Execute。不改渲染路径。
// ============================================================================
#ifndef NOMINMAX
#define NOMINMAX
#endif
#include "mgpu/runtime/own_presenter_win.h"
// ★ 真 MFG（ported model 15->16）：从 lock_frame/xefg_mfg 搬来
#include "mgpu/fg/xefg_mfg/xefg_mfg_port.h"
#include <dxgi1_4.h>
#include <wrl/client.h>

#ifdef _WIN32

#include <cstdio>
#include <cstdlib>
#include <cmath>
#include <cstring>
#include <filesystem>
#include <string>
#include <vector>

#include "mgpu/fg/xefg_internal_win.h"
#include "mgpu/fg/xefg_constants.h"
#include "mgpu/fg/xefg_unlock_win.h"

namespace mgpu::host {
namespace {

using mgpu::fg::xefg_internal::Api;
using mgpu::fg::xefg_internal::ExecuteParams;
using mgpu::fg::xefg_internal::Frame;
using mgpu::fg::xefg_internal::InitParams;
using mgpu::fg::xefg_internal::OutputBase;
using mgpu::fg::xefg_internal::Resource;

ID3D12Resource* MakeTex(ID3D12Device* dev, UINT w, UINT h, DXGI_FORMAT fmt,
                        D3D12_RESOURCE_STATES state, bool uav) {
    D3D12_HEAP_PROPERTIES hp{};
    hp.Type = D3D12_HEAP_TYPE_DEFAULT;
    D3D12_RESOURCE_DESC d{};
    d.Dimension = D3D12_RESOURCE_DIMENSION_TEXTURE2D;
    d.Width = w; d.Height = h; d.DepthOrArraySize = 1; d.MipLevels = 1;
    d.Format = fmt; d.SampleDesc.Count = 1; d.Layout = D3D12_TEXTURE_LAYOUT_UNKNOWN;
    d.Flags = uav ? D3D12_RESOURCE_FLAG_ALLOW_UNORDERED_ACCESS : D3D12_RESOURCE_FLAG_NONE;
    ID3D12Resource* r = nullptr;
    if (FAILED(dev->CreateCommittedResource(&hp, D3D12_HEAP_FLAG_NONE, &d, state, nullptr,
                                            IID_PPV_ARGS(&r)))) {
        return nullptr;
    }
    return r;
}

// 一帧的输入描述（与探针同形）。
void Describe(Frame& f, ID3D12Resource* bb, ID3D12Resource* dep, ID3D12Resource* mv,
              UINT w, UINT h) {
    f = {};
    f.backbuffer    = Resource{ bb,  0u, 0u, w, h };
    f.depth         = Resource{ dep, 0u, 0u, w, h };
    f.motionVectors = Resource{ mv,  0u, 0u, w, h };
    for (int i = 0; i < 16; ++i) { f.viewMatrix[i]       = (i % 5 == 0) ? 1.0f : 0.0f; }
    for (int i = 0; i < 16; ++i) { f.projectionMatrix[i] = (i % 5 == 0) ? 1.0f : 0.0f; }
    f.outputWidth  = static_cast<float>(w);
    f.outputHeight = static_cast<float>(h);
    f.motionVectorScaleX = 1.0f;
    f.motionVectorScaleY = 1.0f;
}

}  // namespace

// ★★ 2026-12-12 从 lock_frame/xefg_mfg 1:1 搬过来的"真 MFG"路线：
//   ShaderPort(54 个 DXIL) -> ModelPort(把 Intel 的 MFG 模型 15 改标成 16)
//   -> 解锁时 **不保留 fg_keep_2x_model**。
//   没有这一步时，XeFG 用 2x 模型渲染"额外"的插值帧 ⇒ 时间点错误（模糊/重复）。
//   数据目录：<exe 目录>/xefg_programs（programs.tsv + programs/*.dxil + shaders/）。
static std::filesystem::path mfg_payload_dir() {
    wchar_t exe[MAX_PATH]{};
    if (GetModuleFileNameW(nullptr, exe, MAX_PATH) > 0) {
        std::filesystem::path d = std::filesystem::path(exe).parent_path();
        for (int up = 0; up < 3; ++up) {
            const std::filesystem::path cand = d / L"xefg_programs";
            if (std::filesystem::is_regular_file(cand / L"programs.tsv")) { return cand; }
            if (!d.has_parent_path()) { break; }
            d = d.parent_path();
        }
    }
    return {};
}

static unsigned mfg_adapter_vendor(ID3D12Device* dev) {
    if (dev == nullptr) { return 0u; }
    const LUID luid = dev->GetAdapterLuid();
    Microsoft::WRL::ComPtr<IDXGIFactory4> f;
    if (FAILED(CreateDXGIFactory1(IID_PPV_ARGS(&f)))) { return 0u; }
    Microsoft::WRL::ComPtr<IDXGIAdapter1> a;
    if (FAILED(f->EnumAdapterByLuid(luid, IID_PPV_ARGS(&a)))) { return 0u; }
    DXGI_ADAPTER_DESC1 d{};
    if (FAILED(a->GetDesc1(&d))) { return 0u; }
    return d.VendorId;
}

// 安装 ported MFG model（幂等；失败就返回 false 让调用方回退 2x 模型）。
static bool mfg_install_port(HMODULE fg, ID3D12Device* dev) {
    if (fg == nullptr) { return false; }
    // ★ 2026-12-12：默认**不装**。ported model 在 AMD + libxess_fg 1.3.1.78 上会引起剧烈黑闪，
    //   需要继续分析后才能开。MGPU_MFG_PORT=1 显式打开。
    {
        static const bool want = [] {
            const char* e = std::getenv("MGPU_MFG_PORT");
            return (e != nullptr) && (e[0] == '1');
        }();
        if (!want) { return false; }
    }
    const std::filesystem::path dir = mfg_payload_dir();
    if (dir.empty()) {
        std::printf("[own] xefg-mfg: payload not found (xefg_programs/programs.tsv)\n");
        std::fflush(stdout);
        return false;
    }
    xefg_mfg::SetDataRoot(dir);
    std::string err;
    // ★ replaceAllIntel=true：把保留的 Intel unet shader 也换掉（lock_frame 的 g_mfg_replace_all）
    static const bool repl_all = [] {
        const char* e = std::getenv("MGPU_MFG_REPLACE_ALL");
        return (e != nullptr) && (e[0] == '1');
    }();
    if (xefg_mfg::Install(fg, mfg_adapter_vendor(dev), &err, repl_all)) {
        std::printf("[own] xefg-mfg: ported MFG model 15 -> 16 installed\n");
        std::fflush(stdout);
        return true;
    }
    std::printf("[own] xefg-mfg: port not used (%s) -> 2x-model route\n", err.c_str());
    std::fflush(stdout);
    return false;
}

// ★ 2026-12-12：内部 live count setter（RVA 0x21B860，libxess_fg 1.3.1.78）。
//   解锁补丁的 `fg_live_count` 站点(0x21B86B)就在这个函数体内 ⇒ 调它不会重初始化管线。
//   参数：(context, count)。用 SEH 兜住，签名不符时返回 -998 而不是崩。
static int32_t xefg_call_live_count(HMODULE fg, void* ctx, uint32_t n) {
    if (fg == nullptr || ctx == nullptr) { return -999; }
    auto fn = reinterpret_cast<int32_t (*)(void*, uint32_t)>(
        reinterpret_cast<void*>(reinterpret_cast<char*>(fg) + 0x21B860));
    __try {
        return fn(ctx, n);
    } __except (EXCEPTION_EXECUTE_HANDLER) {
        return -998;
    }
}

OwnPresenterSelftest own_presenter_selftest(ID3D12Device* dev, ID3D12CommandQueue* queue,
                                            unsigned width, unsigned height, unsigned k) {
    OwnPresenterSelftest out{};
    if (dev == nullptr || queue == nullptr || width < 16u || height < 16u) {
        std::snprintf(out.detail, sizeof(out.detail), "bad args");
        return out;
    }
    if (k < 2u) { k = 2u; }
    if (k > 6u) { k = 6u; }
    unsigned interp = k - 1u;

    // 1) 模块 + profile（PE 三字段 + 四个入口 witness）
    HMODULE dll = GetModuleHandleA("libxess_fg.dll");
    if (dll == nullptr) { dll = LoadLibraryA("libxess_fg.dll"); }
    if (dll == nullptr) {
        std::snprintf(out.detail, sizeof(out.detail), "LoadLibrary(libxess_fg) err=%lu",
                      GetLastError());
        return out;
    }
    Api api{};
    std::string why;
    if (!mgpu::fg::xefg_internal::Resolve(dll, api, why)) {
        std::snprintf(out.detail, sizeof(out.detail), "Resolve: %s", why.c_str());
        return out;
    }
    out.resolved = true;

    // 2) >2x 解锁（stock 在非 Intel 卡上会把 maxInterp 夹到 1）
    if (interp > 1u) {
        HMODULE ll = GetModuleHandleW(L"libxell.dll");
        if (ll == nullptr) { ll = LoadLibraryA("libxell.dll"); }
        std::string uerr;
        // ★ 先装 ported model（model 15 -> 16）；成功就不再保留 keep2x
        const bool ported = mfg_install_port(dll, dev);
        if (ll != nullptr && mgpu::fg::xefg_unlock::apply(dll, ll, mgpu::fg::kXefgCapacity, &uerr, !ported)) {
            out.unlocked = true;
        } else {
            std::snprintf(out.detail, sizeof(out.detail), "unlock failed (%s) -> 退回 2x",
                          uerr.empty() ? "no libxell" : uerr.c_str());
            interp = 1u;
        }
    }

    // 3) 上下文 + Init
    mgpu::fg::xefg_internal::Handle ctx = nullptr;
    out.createResult = api.CreateContext(dev, &ctx);
    if (out.createResult != 0 || ctx == nullptr) {
        std::snprintf(out.detail, sizeof(out.detail), "CreateContext -> %d (%s)",
                      out.createResult, mgpu::fg::xefg_internal::ResultText(out.createResult));
        return out;
    }
    InitParams ip{};
    ip.width = width; ip.height = height;
    ip.format = static_cast<uint32_t>(DXGI_FORMAT_R10G10B10A2_UNORM);
    ip.flags = 0u;
    ip.creationNodeMask = 1u; ip.visibleNodeMask = 1u;   // ★ 参考实现 d3d12_provider.cpp:543
    ip.maxInterpolatedFrames = mgpu::fg::kXefgCapacity;   // ★ A/B：容量=5，实际张数看 interpolatedFrames
    // ★ UI 模式（默认 4 = BACKBUFFER_HUDLESS：插值 hudless + 从 backbuffer 提取 UI）
    {
        // ★ 学 lock_frame：uiMode = AUTO(0)，由库根据「实际提供的资源」自己解析模式
        //   （提供 hudless ⇒ mode 4；不提供 ⇒ NONE）。硬写 4 会在某些批报 -12。
        // ★ 2026-12-12：默认 XEFG_SWAPCHAIN_UI_MODE_NONE(=1)。
        //   原因：开启 UI 合成时 XeFG 会把整屏当作 UI 提取，每张输出都可能变成
        //   “最近真帧的复制”（MFG-Unlocker xess_mod.cpp:738-746 的原文）；另外双卡链路还能省掉整条
        //   HUDless 流（synth + encode + transport + decode + unblend）。
        unsigned um = 1u;
        if (const char* e = std::getenv("MGPU_OWN_UI_MODE")) {
            const int v = std::atoi(e);
            if (v >= 0 && v <= 5) { um = static_cast<unsigned>(v); }
        }
        ip.uiMode = um;
        std::printf("[own] uiMode=%u\n", um);
    }
    std::printf("[own] ip(selftest): w=%u h=%u fmt=%u flags=%u maxI=%u node=%u/%u ui=%u\n",
                ip.width, ip.height, ip.format, ip.flags, ip.maxInterpolatedFrames,
                ip.creationNodeMask, ip.visibleNodeMask, ip.uiMode);
    std::fflush(stdout);
    // ★ 权威读数（OptiScaler `QueryMaxInterpolationCount` 同款）：**Init 之前**的
    //   `GetProperties` 只回报 maxSupportedInterpolations —— 用它判定解锁是否真的把上限
    //   从 stock 的 2 抬到 4/5。这是唯一不依赖 Execute 的可行性判据。
    {
        mgpu::fg::xefg_internal::Properties pr{};
        const int32_t prc = api.GetProperties(ctx, pr);
        std::printf("[own] props: has_fn=%d rc=%d maxSupportedInterpolations=%u\n",
                    (api.getProperties != nullptr) ? 1 : 0, prc, pr.maxSupportedInterpolations);
        std::fflush(stdout);
        out.maxInterp = pr.maxSupportedInterpolations;
    }
    out.initResult = api.Init(ctx, ip);
    if (out.initResult != 0 && interp > 1u) {
        ip.maxInterpolatedFrames = 1u;    // 再退一步
        out.initResult = api.Init(ctx, ip);
        interp = 1u;
    }
    if (out.initResult != 0) {
        std::snprintf(out.detail, sizeof(out.detail), "Init -> %d (%s)",
                      out.initResult, mgpu::fg::xefg_internal::ResultText(out.initResult));
        (void)api.Destroy(ctx);
        return out;
    }
    out.interp = interp;
    // ★ Init 之后再读一次（SDK 文档：Init 后所有字段都有效）—— 若这里能拿到
    //   maxSupportedInterpolations，就是解锁成功的权威证明。
    {
        mgpu::fg::xefg_internal::Properties pr{};
        const int32_t prc = api.GetProperties(ctx, pr);
        std::printf("[own] props(after init): rc=%d maxI=%u desc=%u cb=%llu\n",
                    prc, pr.maxSupportedInterpolations, pr.requiredDescriptorCount,
                    static_cast<unsigned long long>(pr.constantBufferSize));
        std::fflush(stdout);
        if (prc == 0) { out.maxInterp = pr.maxSupportedInterpolations; }
    }

    // 4) 自建资源 + 一帧 Execute（输出纹理由调用方提供 = 自持呈现的前提）
    const DXGI_FORMAT bbFmt = DXGI_FORMAT_R10G10B10A2_UNORM;
    const D3D12_RESOURCE_STATES stIn  = D3D12_RESOURCE_STATE_NON_PIXEL_SHADER_RESOURCE;
    const D3D12_RESOURCE_STATES stOut = D3D12_RESOURCE_STATE_UNORDERED_ACCESS;
    ID3D12Resource* bb[2]{};
    ID3D12Resource* dep[2]{};
    ID3D12Resource* mv[2]{};
    std::vector<ID3D12Resource*> outs(interp, nullptr);
    bool made = true;
    for (int i = 0; i < 2; ++i) {
        bb[i]  = MakeTex(dev, width, height, bbFmt, stIn, false);
        dep[i] = MakeTex(dev, width, height, DXGI_FORMAT_D32_FLOAT, stIn, false);
        mv[i]  = MakeTex(dev, width, height, DXGI_FORMAT_R16G16B16A16_FLOAT, stIn, false);
        made = made && (bb[i] != nullptr) && (dep[i] != nullptr) && (mv[i] != nullptr);
    }
    for (unsigned i = 0; i < interp; ++i) {
        outs[i] = MakeTex(dev, width, height, bbFmt, stOut, /*uav=*/true);
        made = made && (outs[i] != nullptr);
    }
    if (!made) {
        std::snprintf(out.detail, sizeof(out.detail), "资源创建失败（%ux%u）", width, height);
        (void)api.Destroy(ctx);
        return out;
    }
    std::vector<OutputBase> bases(interp, OutputBase{0u, 0u});
    ExecuteParams ep{};
    Describe(ep.previous, bb[0], dep[0], mv[0], width, height);
    Describe(ep.current,  bb[1], dep[1], mv[1], width, height);
    ep.outputs            = outs.data();
    ep.outputBases        = bases.data();
    ep.interpolatedFrames = static_cast<uint8_t>(interp);
    ep.uiComposition      = 0u;

    {
        ID3D12CommandAllocator* alloc = nullptr;
        ID3D12GraphicsCommandList* list = nullptr;
        ID3D12Fence* fence = nullptr;
        if (SUCCEEDED(dev->CreateCommandAllocator(D3D12_COMMAND_LIST_TYPE_DIRECT,
                                                  IID_PPV_ARGS(&alloc))) &&
            SUCCEEDED(dev->CreateCommandList(0, D3D12_COMMAND_LIST_TYPE_DIRECT, alloc, nullptr,
                                             IID_PPV_ARGS(&list))) &&
            SUCCEEDED(dev->CreateFence(0, D3D12_FENCE_FLAG_NONE, IID_PPV_ARGS(&fence)))) {
            LARGE_INTEGER fq{}, q0{}, q1{};
            QueryPerformanceFrequency(&fq);
            QueryPerformanceCounter(&q0);
            out.execResult = api.Execute(ctx, list, ep);
            QueryPerformanceCounter(&q1);
            out.execMs = (fq.QuadPart > 0)
                ? (static_cast<double>(q1.QuadPart - q0.QuadPart) * 1000.0 /
                   static_cast<double>(fq.QuadPart))
                : 0.0;
            if (out.execResult == 0) {
                (void)list->Close();
                ID3D12CommandList* ls[1] = { list };
                queue->ExecuteCommandLists(1, ls);
                (void)queue->Signal(fence, 1);
                if (fence->GetCompletedValue() < 1) {
                    HANDLE ev = CreateEventW(nullptr, FALSE, FALSE, nullptr);
                    if (ev != nullptr) {
                        (void)fence->SetEventOnCompletion(1, ev);
                        (void)WaitForSingleObject(ev, 3000u);
                        CloseHandle(ev);
                    }
                }
            }
        } else {
            std::snprintf(out.detail, sizeof(out.detail), "命令对象创建失败");
        }
        if (fence) { fence->Release(); }
        if (list)  { list->Release(); }
        if (alloc) { alloc->Release(); }
    }
    if (out.execResult != 0 && out.detail[0] == '\0') {
        std::snprintf(out.detail, sizeof(out.detail), "Execute -> %d (%s)",
                      out.execResult, mgpu::fg::xefg_internal::ResultText(out.execResult));
    }
    // ★★ 2026-12-12 格式对照：自检成功的参数用 RGBA16F/D32；
    //   批内实际用的是 R16G16_FLOAT MV + R32_FLOAT depth。这里再跑一次，直接判定格式是否是 -4 的成因。
    {
        ID3D12Resource* mv2 = MakeTex(dev, width, height, DXGI_FORMAT_R16G16_FLOAT, stIn, false);
        ID3D12Resource* dp2 = MakeTex(dev, width, height, DXGI_FORMAT_R32_FLOAT, stIn, false);
        if (mv2 != nullptr && dp2 != nullptr) {
            ID3D12CommandAllocator* alloc2 = nullptr;
            ID3D12GraphicsCommandList* list2 = nullptr;
            if (SUCCEEDED(dev->CreateCommandAllocator(D3D12_COMMAND_LIST_TYPE_DIRECT,
                                                      IID_PPV_ARGS(&alloc2))) &&
                SUCCEEDED(dev->CreateCommandList(0, D3D12_COMMAND_LIST_TYPE_DIRECT, alloc2, nullptr,
                                                 IID_PPV_ARGS(&list2)))) {
                ExecuteParams ep3 = ep;            // 同一形状：first=0/count=0/interp=3
                ep3.previous = ep3.current;        // self-pair，隔离"格式"这一个变量
                const int rc3 = api.Execute(ctx, list2, ep3);
                std::printf("[own] fmt probe: RGBA16F+D32(selftest)=%d  R16G16F+R32(batch)=%d\n",
                            out.execResult, rc3);
                std::fflush(stdout);
                // ★ 探针 3：后缓冲副本带 **ALLOW_UNORDERED_ACCESS**（批内的 realTex 就是这样建的）
                {
                    ID3D12Resource* bbU[2] = {
                        MakeTex(dev, width, height, bbFmt, stIn, /*uav=*/true),
                        MakeTex(dev, width, height, bbFmt, stIn, /*uav=*/true) };
                    if (bbU[0] != nullptr && bbU[1] != nullptr) {
                        ExecuteParams ep4 = ep;
                        Describe(ep4.previous, bbU[0], dp2, mv2, width, height);
                        Describe(ep4.current,  bbU[1], dp2, mv2, width, height);
                        ep4.previous = ep4.current;      // self-pair
                        const int rc4 = api.Execute(ctx, list2, ep4);
                        std::printf("[own] bbU probe (uav backbuffer) -> %d\n", rc4);
                        std::fflush(stdout);
                    }
                    for (int i = 0; i < 2; ++i) { if (bbU[i] != nullptr) { bbU[i]->Release(); } }
                }
                (void)list2->Close();
            }
            if (list2 != nullptr) { list2->Release(); }
            if (alloc2 != nullptr) { alloc2->Release(); }
        }
        if (mv2 != nullptr) { mv2->Release(); }
        if (dp2 != nullptr) { dp2->Release(); }
    }
    for (auto*& p : outs) { if (p != nullptr) { p->Release(); p = nullptr; } }
    for (int i = 0; i < 2; ++i) {
        if (bb[i]  != nullptr) { bb[i]->Release(); }
        if (dep[i] != nullptr) { dep[i]->Release(); }
        if (mv[i]  != nullptr) { mv[i]->Release(); }
    }
    (void)api.Destroy(ctx);
    return out;
}

struct OwnPresenter {
    Api api{};
    mgpu::fg::xefg_internal::Handle ctx = nullptr;
    ID3D12Device* dev = nullptr;
    ID3D12CommandQueue* queue = nullptr;
    unsigned W = 0, H = 0, k = 2;
    // ★ 2026-12-15（动态 k）：outs 按容量分配（capInterp 张/parity），运行时 set_k 只改 k；
    //   kExec[parity] 记录该批 Execute 实际用的 k，present 按同 parity 取，避免跨批改 k 竞态。
    unsigned capInterp = 0;
    unsigned kExec[2]{ 0u, 0u };
    // ★ 双缓冲（2026-12-11）：worker 的 Execute(N+1) 会在 presenter 还在拷批 N 的输出时
    //   重写它们 ⇒ 拷到下一批的插值帧 ⇒ 重影 + 闪烁。按 realIdx 奇偶分两套。
    std::vector<ID3D12Resource*> outs[2];   // [parity] × capInterp（使用前 interp=k-1 张）
    std::vector<OutputBase> bases;
    bool     havePrev = false;              // 首批没有 previous
    // ★ scratch 真帧（2026-12-11）：**不能**再用"上一个后缓冲"当 previous ——
    //   链每批轮转 k 次，bb[s0-1] 里已经是上一批最后一张 **gen** 帧（真机症状：重影）。
    ID3D12Resource* realTex[4]{};   // 深度 2：4 格（当前/上一/正在写）
    D3D12_RESOURCE_STATES realSt[4]{};
    ID3D12Resource* hudTex[4]{};         // 深度 2：4 格
    D3D12_RESOURCE_STATES hudSt[4]{};
    unsigned realSlot = 0;                  // 本批 real 写入 realTex[realSlot]
    unsigned lastRealIdx = 0;               // present 阶段最后一张要显示的 real
    // ★ 2026-12-11 一次性诊断（`MGPU_OWN_DIAG=1`）：证明插值帧是不是真实帧的拷贝。
    //   批末读回 realTex / outs[parity][0] / mv 各 1 个像素。
    ID3D12Resource*          lastMv = nullptr;
    ID3D12Resource*          lastDepth = nullptr;
    ID3D12Resource*          lastMvPrev = nullptr;
    ID3D12Resource*          lastDepthPrev = nullptr;
    // ★★ 2026-12-12 对齐 MFG-Unlocker：`ExecuteParams` 与 outputs 指针数组必须**活到下一批**
    //   （参考实现把 f.exec / f.execOutputs 存成成员："the slots it names stay until the
    //   next batch"）。原来它们是局部变量，函数返回即悬空 ⇒ 库之后再读就是野指针。
    mgpu::fg::xefg_internal::ExecuteParams lastExec{};
    ID3D12Resource*          lastOuts[8]{};
    // ★ 2026-12-12：呈现器自己记住"上一有效批"的三张资源（参考实现的 Slot 环）。
    //   不再依赖槽位管道的 prev_slot（那里拿不到时会退回"= 当前"，
    //   形成「颜色两帧 + MV/Depth 同图」的混搭对 ⇒ Execute -4）。
    ID3D12Resource*          prevMvRes = nullptr;
    ID3D12Resource*          prevDepthRes = nullptr;
    ID3D12Resource*          prevRealRes = nullptr;
    bool                     havePrevBatch = false;
    bool                     forceSelfPair = false;
    // ★ 2026-12-15（对齐 lock_frame/OptiScaler）：上一批的帧常量（相机 jitter/矩阵/mv_scale 每帧变）。
    //   原来 previous/current 用同一份 current 常量 ⇒ 运动/抖动时上一帧的重投影用错相机与 jitter
    //   ⇒ 边缘伪影。这里保存上一批 current，下一批作为 previous 传回。
    float                    prevView[16]{};
    float                    prevProj[16]{};
    float                    prevJitX = 0.0f, prevJitY = 0.0f;
    float                    prevMsx = 1.0f, prevMsy = 1.0f;
    bool                     havePrevConst = false;
    uint32_t                 prevReset = 0u;
    unsigned                 prevRs = 0;
    // ★ 2026-12-12 诊断：把 Execute 失败分类（A: 无上一批 / B: 有上一批但 MV 是同一张）
    uint64_t                 dbgBatches = 0;
    uint64_t                 dbgFail = 0;
    uint64_t                 dbgFailNoPrev = 0;
    uint64_t                 dbgFailSameMv = 0;
    uint64_t                 dbgSameMv = 0;      // 本批的 previous MV == current MV（不论成败）
    uint64_t                 dbgOk = 0;
    // ★★ 2026-12-12：真多帧的"实时帧数"——XeLL 的 xellSetGeneratedFramesCount(ctx, frameId, count)。
    //   不调用它，库永远按 count=1 生成（只产出一张插值图，复制到所有 outputs）。
    void*                    xellCtx = nullptr;
    int (*xellSetCount)(void*, uint32_t, uint32_t) = nullptr;
    int (*xellSetFgOn)(void*, uint32_t, uint32_t) = nullptr;
    int (*xellAppQueue)(void*, ID3D12CommandQueue*) = nullptr;
    int (*xellLastFid)(void*, uint32_t*) = nullptr;
    uint64_t                 xellFrameId = 0;
    unsigned                 lastRs = 0;
    ID3D12Resource*          diagBuf = nullptr;
    ID3D12CommandAllocator*  diagAlloc = nullptr;
    ID3D12GraphicsCommandList* diagList = nullptr;
    ID3D12Fence*             diagFence = nullptr;
    HANDLE                   diagEv = nullptr;
    bool                     diagDone = false;
    // ★★ 2026-12-12 GPU 计时（学 MFG-Unlocker `ngx_provider` 的 TimingRecord/GpuTiming）：
    //   TIMESTAMP 查询对包住 Execute ⇒ 直接量出**补帧卡上 XeFG 自己的 GPU 时间**，
    //   用来判定 4x 到底是"模型算不动"还是"呈现/拷贝顶住"。
    //   heap 2 个槽（exec 前/后），每批复用同一对（只读最新值）。
    ID3D12QueryHeap*         gqHeap = nullptr;
    ID3D12Resource*          gqBuf = nullptr;      // 16B，常驻 COPY_DEST
    uint64_t                 gqFreq = 0;
    uint64_t                 gqVal = 0;
    double                   gqExecMs = -1.0;      // 最近一次实测（ms）
    uint64_t                 gqSamples = 0;
    ID3D12Resource*          diagMv[4]{};
    unsigned uiMode = 4;                    // XeFG UI 模式（4 = BACKBUFFER_HUDLESS）
    unsigned initFlags = 0u;                // XeFG init flags（bit0=INVERTED_DEPTH）——兜底投影须与之一致
    int64_t  leadNs = 600000;               // MGPU_OWN_LEAD_US（默认 600µs）
    // ★ 单调 vblank 累加器（2026-12-11）：SyncQPCTime 只有 Present 才更新，深链下会滞后，
    //   拿它直接算"下一个 vblank"会算到过去 ⇒ 不再等待 ⇒ 跑到面板前面 ⇒ OVER_SUPPLY/卡顿。
    int64_t  nextVbNs = 0;
    int64_t  perNs = 8333333;               // 实测 vblank 周期（自适应，初值 1/120）
    // ★ 2026-12-13：**与状态无关的呈现硬上限**（每秒最多 C 次）。
    //   `MGPU_OWN_PRESENT_SYNC=0` 时上面那套网格整段跳过，于是"未 engage/掉线"
    //   期间这条路径没有任何限速 —— 积压批次一解锁就全放（0→170→0 的瞬发）。
    int64_t  capNextNs = 0;                 // 下次允许呈现的最早时刻
    uint64_t capLate   = 0;                 // 迟到（网格被重置）次数
    // ★ 2026-12-13：**逐 present 下限**（相邻 Present ≥ 1/C）的计数。
    //   waits>0 ⇒ 层间 burst 被掐住（启动/掉线窗口）；late ⇒ 真的跟不上（重锚，不追补）。
    uint64_t frameFloorWaits = 0;
    uint64_t frameFloorLate  = 0;
    // ★ 2026-12-13 性能埋点：两个限速器的**等待耗时**（批周期与 present/prep/submit 的差额来源）
    uint64_t capWaitN = 0;   double capWaitMs = 0.0;
    uint64_t floorWaitN = 0; double floorWaitMs = 0.0;

    int64_t  lastFlipNs = 0;
    uint32_t lastFlipCount = 0;
    uint64_t paceSkips = 0;                 // 迟到推进一格的次数（诊断）
    uint64_t paceLate2 = 0;                 // 迟到超过一格（被迫重锚）的次数
    int64_t  lastCorr  = 0;                 // 上一次慢速相位矫正量（ns）
    uint64_t paceWaits = 0;
    // ★ ring 等待诊断（判定 GPU 是否排队到成为瓶颈）
    double   sumRingWaitMs = 0.0;
    double   maxRingWaitMs = 0.0;
    uint64_t nRingWait = 0;
    // 每个后缓冲槽"我已声明的状态"（0 = COMMON，链刚建好时的真实状态）
    D3D12_RESOURCE_STATES st[16]{};
    // 逐帧 copy+Present 用的私有提交对象（不宿主共享）
    IDXGISwapChain3* sw3 = nullptr;
    // ★ 3 深提交环（2026-12-11）：单 allocator 会在复用时被迫等上一帧 GPU 完成，
    //   而 Execute（k-1 帧 4K 插值）的 GPU 时间也被串进这次等待 ⇒ 每批多 3~7ms。
    ID3D12CommandAllocator* alloc[8]{};
    ID3D12GraphicsCommandList* list[8]{};
    UINT64   slotFv[8]{};
    unsigned ring = 0;
    ID3D12Fence* fence = nullptr;
    HANDLE   ev = nullptr;
    UINT64   fv = 0;
    int      lastResult = 0;
    double   lastMs = 0.0;
    // ★★ 2026-12-14（**1X 延迟**）：菜单/无 MV/库关 FG 时只呈现真实帧一次。
    //   原来 1X 仍走 k 帧循环（copy+Present × k）⇒ 每批多 3 个 vblank + 3 次 4K copy，
    //   真机菜单"响应特别慢"就是这个（present≈29-33ms/批、take max>100ms）。
    bool     realOnly = false;
    // ★ 2026-12-11（对齐 lock_frame）：Present 的 sync interval。
    //   lock_frame 用 Present(0,0) + SetMaximumFrameLatency(1) + buffers=2 让**面板深度 1**
    //   自己节流（modules/140_frame.inc:1890 / 040_cadence.inc:1340-1347）。
    //   我们默认仍用 1（vsync 阻塞），`MGPU_OWN_PRESENT_SYNC=0` 切到 lock_frame 形态做 A/B。
    UINT     presentSync = 1;
    // ★ L4：两张 scratch 全程 COMMON（拷贝走 COPY 队列，靠 fence 而非 barrier 排序）。
    //   true 时 present/execute 里对 realTex/hudTex 的显式迁移全部跳过。
    bool     commonScratch = false;
    // ★ 2026-12-11：供给被限帧器钉成 30.000 之后，这套**每帧自旋定相**就是第二套节拍器
    //   （39 §9 的 S8/S9：关掉它 present 33.15→33.10、p95 35.7→33.2）。
    //   `MGPU_OWN_PACE=0` 关掉它，只保留 `Present(1,0)` 自己的 vsync 阻塞当网格。
    bool     paceOff = false;
    // ★ `MGPU_OWN_UI_FORCE=1`：恢复 R3 的语义 —— 无条件 uiComposition=1 并提供 hudless
    //   （本批没重建就拷另一格）。那次真机"画面相对正常"，用于 A/B 定位。
    bool     uiForce = false;
};

namespace {

// 统一的状态迁移（PRESENT 是"空闲"态：本批之前它一定被呈现过或刚创建）。
void Bar(ID3D12GraphicsCommandList* l, ID3D12Resource* r,
         D3D12_RESOURCE_STATES from, D3D12_RESOURCE_STATES to) {
    if (r == nullptr || from == to) { return; }
    D3D12_RESOURCE_BARRIER b{};
    b.Type = D3D12_RESOURCE_BARRIER_TYPE_TRANSITION;
    b.Transition.pResource = r;
    b.Transition.Subresource = D3D12_RESOURCE_BARRIER_ALL_SUBRESOURCES;
    b.Transition.StateBefore = from;
    b.Transition.StateAfter = to;
    l->ResourceBarrier(1, &b);
}

void CopyFull(ID3D12GraphicsCommandList* l, ID3D12Resource* src, ID3D12Resource* dst,
              unsigned w, unsigned h) {
    D3D12_TEXTURE_COPY_LOCATION s{};
    s.pResource = src;
    s.Type = D3D12_TEXTURE_COPY_TYPE_SUBRESOURCE_INDEX;
    s.SubresourceIndex = 0;
    D3D12_TEXTURE_COPY_LOCATION d{};
    d.pResource = dst;
    d.Type = D3D12_TEXTURE_COPY_TYPE_SUBRESOURCE_INDEX;
    d.SubresourceIndex = 0;
    const D3D12_BOX box{ 0, 0, 0, w, h, 1 };
    l->CopyTextureRegion(&d, 0, 0, 0, &s, &box);
}

}  // namespace

OwnPresenter* own_presenter_create(ID3D12Device* dev, ID3D12CommandQueue* queue,
                                   IDXGISwapChain* chain,
                                   unsigned width, unsigned height, unsigned k) {
    if (dev == nullptr || queue == nullptr || chain == nullptr ||
        width < 16u || height < 16u) { return nullptr; }
    if (k < 2u) { k = 2u; }
    if (k > 6u) { k = 6u; }
    unsigned interp = k - 1u;

    HMODULE dll = GetModuleHandleA("libxess_fg.dll");
    if (dll == nullptr) { dll = LoadLibraryA("libxess_fg.dll"); }
    if (dll == nullptr) { return nullptr; }

    auto* p = new OwnPresenter();
    p->dev = dev; p->queue = queue; p->W = width; p->H = height; p->k = k;
    std::string why;
    if (!mgpu::fg::xefg_internal::Resolve(dll, p->api, why)) {
        std::printf("[own] Resolve failed: %s\n", why.c_str());
        delete p;
        return nullptr;
    }
    if (interp > 1u) {
        HMODULE ll = GetModuleHandleW(L"libxell.dll");
        if (ll == nullptr) { ll = LoadLibraryA("libxell.dll"); }
        std::string uerr;
        const bool ported = mfg_install_port(dll, dev);   // ★ 真 MFG 路线
        if (ll == nullptr || !mgpu::fg::xefg_unlock::apply(dll, ll, mgpu::fg::kXefgCapacity, &uerr, !ported)) {
            std::printf("[own] unlock failed (%s) -> 退回 2x\n",
                        uerr.empty() ? "no libxell" : uerr.c_str());
            interp = 1u;
        }
    }
    // ★★ 2026-12-12：**真多帧**的实时帧数由 XeLL 的 `xellSetGeneratedFramesCount(ctx, frameId, count)`
    //   决定（参考实现注释：pipeline 按容量创建，live count 决定实际生成几张）。
    //   不调用它 ⇒ 库按 count=1 生成 ⇒ 只产出一张插值图并复制进所有 outputs
    //   （真机判据：[diag3] 4X-VERDICT = NOT-4X，out0==out1==out2）。
    static const bool want_xell = [] {
        const char* e = std::getenv("MGPU_OWN_XELL");
        return (e != nullptr) && (e[0] == '1');   // ★ 默认关：多余的 XeLL 上下文可能让 XeFG 的 Execute 一直 -4
    }();
    if (want_xell) {
        HMODULE xl = GetModuleHandleW(L"libxell.dll");
        if (xl == nullptr) { xl = LoadLibraryA("libxell.dll"); }
        if (xl != nullptr) {
            auto crt = reinterpret_cast<int (*)(ID3D12Device*, void**)>(
                reinterpret_cast<void*>(GetProcAddress(xl, "xellD3D12CreateContext")));
            auto sc = reinterpret_cast<int (*)(void*, uint32_t, uint32_t)>(
                reinterpret_cast<void*>(GetProcAddress(xl, "xellSetGeneratedFramesCount")));
            auto fe = reinterpret_cast<int (*)(void*, uint32_t, uint32_t)>(
                reinterpret_cast<void*>(GetProcAddress(xl, "xellSetFgEnabled")));
            void* xc = nullptr;
            const int xrc = (crt != nullptr) ? crt(dev, &xc) : -1;
            std::printf("[own] xell: CreateContext rc=%d ctx=%p setCount=%p setFg=%p\n",
                        xrc, xc, reinterpret_cast<void*>(sc), reinterpret_cast<void*>(fe));
            std::fflush(stdout);
            auto aq = reinterpret_cast<int (*)(void*, ID3D12CommandQueue*)>(
                reinterpret_cast<void*>(GetProcAddress(xl, "xellD3D12SetAppQueue")));
            auto lf = reinterpret_cast<int (*)(void*, uint32_t*)>(
                reinterpret_cast<void*>(GetProcAddress(xl, "xellGetLastPresentStartFrameId")));
            if (xrc == 0 && xc != nullptr && sc != nullptr) {
                p->xellCtx = xc;
                p->xellSetCount = sc;
                p->xellSetFgOn = fe;
                p->xellAppQueue = aq;
                p->xellLastFid = lf;
                if (aq != nullptr) {
                    const int aqr = aq(xc, queue);
                    std::printf("[own] xell: SetAppQueue -> %d\n", aqr);
                    std::fflush(stdout);
                }
            }
        } else {
            std::printf("[own] xell: libxell.dll not loadable -> live count unavailable\n");
            std::fflush(stdout);
        }
    }
    if (p->api.CreateContext(dev, &p->ctx) != 0 || p->ctx == nullptr) {
        std::printf("[own] CreateContext failed\n");
        delete p;
        return nullptr;
    }
    mgpu::fg::xefg_internal::InitParams ip{};
    ip.width = width; ip.height = height;
    ip.format = static_cast<uint32_t>(DXGI_FORMAT_R10G10B10A2_UNORM);
    // ★★★ 2026-12-12 **-4 的根因**：node mask 必须是 1（自检里是 1/1 所以成功）；
    //   这里原来漏了 ⇒ `visibleNodeMask = 0` = "没有可见节点" ⇒ 库对任何资源判
    //   INVALID_ARGUMENT ⇒ Execute 恒 -4（真机：ip(real) node=0/0 vs ip(selftest) node=1/1）。
    ip.flags = 0u;
    // ★ 2026-12-15（真机边缘伪影）：XeFG init flags 必须与输入语义一致。CP2077 的 depth 是
    //   **reversed-Z**（旧文档 FG_INPUT_V13_2077：depth=reversed measured），而这里一直写 0
    //   （forward depth）⇒ 库按 [0=近,1=远] 反投影，遮挡/去重影判定整片错 ⇒ 屏幕/模型边缘伪影。
    //   用 env 显式设置（bench 合成为 forward depth，保持默认 0）：
    //     MGPU_OWN_DEPTH_INV=1   -> XEFG_SWAPCHAIN_INIT_FLAG_INVERTED_DEPTH (1<<0)
    //     MGPU_OWN_NDC_MV=1      -> XEFG_SWAPCHAIN_INIT_FLAG_USE_NDC_VELOCITY (1<<3)
    //     MGPU_OWN_JITTERED_MV=1 -> XEFG_SWAPCHAIN_INIT_FLAG_JITTERED_MV (1<<4)
    {
        unsigned fl = 0u;
        if (const char* e = std::getenv("MGPU_OWN_DEPTH_INV"))    { if (std::atoi(e) != 0) { fl |= 1u << 0; } }
        if (const char* e = std::getenv("MGPU_OWN_NDC_MV"))       { if (std::atoi(e) != 0) { fl |= 1u << 3; } }
        if (const char* e = std::getenv("MGPU_OWN_JITTERED_MV"))  { if (std::atoi(e) != 0) { fl |= 1u << 4; } }
        ip.flags = fl;
        p->initFlags = fl;
        if (fl != 0u) { std::printf("[own] init flags=0x%X (depth_inv=%u ndc_mv=%u jittered_mv=%u)\n",
                                    fl, (fl & 1u) ? 1u : 0u, (fl & 8u) ? 1u : 0u, (fl & 16u) ? 1u : 0u); }
    }
    ip.creationNodeMask = 1u;
    ip.visibleNodeMask = 1u;
    ip.maxInterpolatedFrames = mgpu::fg::kXefgCapacity;   // ★ A/B：容量=5，实际张数看 interpolatedFrames
    // ★ UI 模式（默认 4 = BACKBUFFER_HUDLESS：插值 hudless + 从 backbuffer 提取 UI）
    {
        // ★ 学 lock_frame：uiMode = AUTO(0)，由库根据「实际提供的资源」自己解析模式
        //   （提供 hudless ⇒ mode 4；不提供 ⇒ NONE）。硬写 4 会在某些批报 -12。
        // ★ 2026-12-12：默认 XEFG_SWAPCHAIN_UI_MODE_NONE(=1)。
        //   原因：开启 UI 合成时 XeFG 会把整屏当作 UI 提取，每张输出都可能变成
        //   “最近真帧的复制”（MFG-Unlocker xess_mod.cpp:738-746 的原文）；另外双卡链路还能省掉整条
        //   HUDless 流（synth + encode + transport + decode + unblend）。
        unsigned um = 1u;
        if (const char* e = std::getenv("MGPU_OWN_UI_MODE")) {
            const int v = std::atoi(e);
            if (v >= 0 && v <= 5) { um = static_cast<unsigned>(v); }
        }
        ip.uiMode = um;
        p->uiMode = um;
        std::printf("[own] uiMode=%u\n", um);
    }
    std::printf("[own] ip(real): w=%u h=%u fmt=%u flags=%u maxI=%u node=%u/%u ui=%u\n",
                ip.width, ip.height, ip.format, ip.flags, ip.maxInterpolatedFrames,
                ip.creationNodeMask, ip.visibleNodeMask, ip.uiMode);
    std::fflush(stdout);
    if (p->api.Init(p->ctx, ip) != 0 && interp > 1u) {
        ip.maxInterpolatedFrames = 1u;
        if (p->api.Init(p->ctx, ip) != 0) {
            std::printf("[own] Init failed\n");
            (void)p->api.Destroy(p->ctx);
            delete p;
            return nullptr;
        }
        interp = 1u;
    }
    // ★★ 2026-12-12 关键：**每批生成几张**靠 `xefgSwapChainSetNumInterpolatedFrames`。
    //   不调用它，库永远只生成 1 张插值图（真机判据：4X-VERDICT=NOT-4X / out0==out1==out2）。
    //   `maxInterpolatedFrames` 只是**容量**；实际张数是这个 setter（内部即解锁注释里的 live count）。
    static const bool use_live_count = [] {
        const char* e = std::getenv("MGPU_OWN_LIVE_COUNT");
        return (e != nullptr) && (e[0] == '1');   // ★ 默认**关**：按 RVA 猜签名的内部调用可能弄坏上下文
    }();
    if (interp > 1u && use_live_count) {
        HMODULE fgmod = GetModuleHandleA("libxess_fg.dll");
        const int32_t rn = xefg_call_live_count(fgmod, p->ctx, static_cast<uint32_t>(interp));
        std::printf("[own] live_count(ctx, %u) -> %d\n", static_cast<unsigned>(interp), rn);
        std::fflush(stdout);
    }
    // ★★ 2026-12-12 诊断：在**真实 context** 上做一次"自检式"Execute（全新小资源、self-pair）。
    //   返回 0 ⇒ context 正常，问题在我们传的资源；返回 -4 ⇒ context 本身就异于自检。
    //   ★ 该探针已完成使命（证明了 -4 来自 `outputBases=null` / `interpolatedFrames=0`），
    //     默认关闭：它会在每次创建时临时分配 3 张 4K 输入 + interp 张 4K 输出（~150MB）。
    //     `MGPU_OWN_PROBE=1` 才跑。
    static const bool want_probe = [] {
        const char* e = std::getenv("MGPU_OWN_PROBE");
        return (e != nullptr) && (e[0] == '1');
    }();
    if (interp > 0u && want_probe) {
        ID3D12Resource* bbA = MakeTex(dev, width, height, DXGI_FORMAT_R10G10B10A2_UNORM,
                                      D3D12_RESOURCE_STATE_NON_PIXEL_SHADER_RESOURCE, false);
        ID3D12Resource* depA = MakeTex(dev, width, height, DXGI_FORMAT_D32_FLOAT,
                                       D3D12_RESOURCE_STATE_NON_PIXEL_SHADER_RESOURCE, false);
        ID3D12Resource* mvA = MakeTex(dev, width, height, DXGI_FORMAT_R16G16B16A16_FLOAT,
                                      D3D12_RESOURCE_STATE_NON_PIXEL_SHADER_RESOURCE, false);
        ID3D12Resource* outA[8]{};
        for (unsigned i = 0; i < interp && i < 8u; ++i) {
            outA[i] = MakeTex(dev, width, height, DXGI_FORMAT_R10G10B10A2_UNORM,
                              D3D12_RESOURCE_STATE_UNORDERED_ACCESS, true);
        }
        if (bbA != nullptr && depA != nullptr && mvA != nullptr) {
            // ★ 与自检**逐字段相同**（尤其 outputBases 必须非 null —— 参考实现
            //   d3d12_provider.cpp:794 里它是 `execBases.data()`，从不留空）
            std::vector<OutputBase> basesA(interp > 8u ? 8u : interp, OutputBase{ 0u, 0u });
            mgpu::fg::xefg_internal::ExecuteParams ep{};
            Describe(ep.previous, bbA, depA, mvA, width, height);
            Describe(ep.current,  bbA, depA, mvA, width, height);   // self-pair
            ep.outputs = outA;
            ep.outputBases = basesA.data();
            ep.interpolatedFrames = static_cast<uint8_t>(interp);
            ep.uiComposition = 0u;
            ID3D12CommandAllocator* al = nullptr;
            ID3D12GraphicsCommandList* cl = nullptr;
            if (SUCCEEDED(dev->CreateCommandAllocator(D3D12_COMMAND_LIST_TYPE_DIRECT, IID_PPV_ARGS(&al))) &&
                SUCCEEDED(dev->CreateCommandList(0, D3D12_COMMAND_LIST_TYPE_DIRECT, al, nullptr,
                                                 IID_PPV_ARGS(&cl)))) {
                const int rc = p->api.Execute(p->ctx, cl, ep);
                std::printf("[own] real-ctx probe (fresh res, self-pair) -> %d\n", rc);
                std::fflush(stdout);
                (void)cl->Close();
            }
            if (cl != nullptr) { cl->Release(); }
            if (al != nullptr) { al->Release(); }
        }
        for (unsigned i = 0; i < 8u; ++i) { if (outA[i] != nullptr) { outA[i]->Release(); } }
        if (bbA != nullptr) { bbA->Release(); }
        if (depA != nullptr) { depA->Release(); }
        if (mvA != nullptr) { mvA->Release(); }
    }
    p->k = interp + 1u;                   // 库实际接受的值就是我们的 k
    // ★ 2026-12-12 诊断：库**回写**的 maxInterpolatedFrames（请求 vs 实际）
    if (interp > 1u) {
        std::printf("[own] init accepted: maxInterpolatedFrames=%u (requested %u)\n",
                    static_cast<unsigned>(ip.maxInterpolatedFrames),
                    static_cast<unsigned>(interp));
        std::fflush(stdout);
    }
    if (const char* e = std::getenv("MGPU_OWN_LEAD_US")) {
        const int v = std::atoi(e);
        if (v >= 0 && v <= 5000) { p->leadNs = static_cast<int64_t>(v) * 1000; }
    }
    // ★ 2026-12-15（动态 k）：按容量分配 outputs。至少容纳 k=4（自动档 kmax=4）；
    //   若库回写的 maxInterpolatedFrames 更小则夹到它（不越界）。
    unsigned cap_interp = (interp > 3u) ? interp : 3u;
    if (ip.maxInterpolatedFrames >= 1u && cap_interp > ip.maxInterpolatedFrames) {
        cap_interp = ip.maxInterpolatedFrames;
    }
    if (cap_interp < interp) { cap_interp = interp; }
    p->capInterp = cap_interp;
    p->outs[0].assign(cap_interp, nullptr);
    p->outs[1].assign(cap_interp, nullptr);
    p->bases.assign(cap_interp, OutputBase{0u, 0u});
    // ★ GPU 计时资源（失败就静默跳过，不影响主路径）
    {
        D3D12_QUERY_HEAP_DESC qh{};
        qh.Type = D3D12_QUERY_HEAP_TYPE_TIMESTAMP;
        qh.Count = 2u;
        D3D12_HEAP_PROPERTIES hp{};
        hp.Type = D3D12_HEAP_TYPE_READBACK;
        D3D12_RESOURCE_DESC bd{};
        bd.Dimension = D3D12_RESOURCE_DIMENSION_BUFFER;
        bd.Width = 16u; bd.Height = 1u; bd.DepthOrArraySize = 1u;
        bd.MipLevels = 1u; bd.Format = DXGI_FORMAT_UNKNOWN;
        bd.SampleDesc.Count = 1u; bd.Layout = D3D12_TEXTURE_LAYOUT_ROW_MAJOR;
        if (SUCCEEDED(dev->CreateQueryHeap(&qh, IID_PPV_ARGS(&p->gqHeap))) &&
            SUCCEEDED(dev->CreateCommittedResource(&hp, D3D12_HEAP_FLAG_NONE, &bd,
                                                   D3D12_RESOURCE_STATE_COPY_DEST, nullptr,
                                                   IID_PPV_ARGS(&p->gqBuf))) &&
            SUCCEEDED(queue->GetTimestampFrequency(&p->gqFreq)) && p->gqFreq != 0u) {
            std::printf("[own] gpu timer ready (freq=%llu)\n",
                        static_cast<unsigned long long>(p->gqFreq));
        } else {
            if (p->gqHeap != nullptr) { p->gqHeap->Release(); p->gqHeap = nullptr; }
            if (p->gqBuf != nullptr) { p->gqBuf->Release(); p->gqBuf = nullptr; }
        }
        std::fflush(stdout);
    }
    for (unsigned i = 0; i < cap_interp; ++i) {
        for (int q = 0; q < 2; ++q) {
            p->outs[q][i] = MakeTex(dev, width, height, DXGI_FORMAT_R10G10B10A2_UNORM,
                                    D3D12_RESOURCE_STATE_UNORDERED_ACCESS, /*uav=*/true);
            if (p->outs[q][i] == nullptr) {
                std::printf("[own] output[%d][%u] create failed\n", q, i);
                own_presenter_destroy(p);
                return nullptr;
            }
        }
    }
    // ★★ 关键（2026-12-11）：flip 队列深度默认是 **1**（DXGI SetMaximumFrameLatency 默认值），
    //   于是 Present 必须等上一帧真正翻转完才返回 ⇒ 每批开头的 Execute
    //   （k-1 帧 4K 插值，GPU 5~8ms）直接吃掉下一格窗口 ⇒ 每 120 帧晚 12~22 帧。
    //   把它抬到 bufs-1 后，Present 可以提前入队，节奏由我们的 pacer 决定。
    {
        IDXGISwapChain2* sw2 = nullptr;
        if (SUCCEEDED(chain->QueryInterface(IID_PPV_ARGS(&sw2))) && sw2 != nullptr) {
            UINT ml = 6u;
            if (const char* e = std::getenv("MGPU_OWN_MAXLAT")) {
                const int v = std::atoi(e);
                if (v >= 1 && v <= 16) { ml = static_cast<UINT>(v); }
            }
            const HRESULT hm = sw2->SetMaximumFrameLatency(ml);
            std::printf("[own] SetMaximumFrameLatency(%u) hr=0x%08lX\n", ml,
                        static_cast<unsigned long>(hm));
            sw2->Release();
        }
    }

    // 逐帧 copy+Present 的私有提交对象 + 链的 SwapChain3（取当前后缓冲索引）
    if (FAILED(chain->QueryInterface(IID_PPV_ARGS(&p->sw3))) || p->sw3 == nullptr) {
        std::printf("[own] chain is not IDXGISwapChain3\n");
        own_presenter_destroy(p);
        return nullptr;
    }
    bool ring_ok = true;
    for (int i = 0; i < 8; ++i) {
        ring_ok = ring_ok &&
            SUCCEEDED(dev->CreateCommandAllocator(D3D12_COMMAND_LIST_TYPE_DIRECT,
                                                  IID_PPV_ARGS(&p->alloc[i]))) &&
            SUCCEEDED(dev->CreateCommandList(0, D3D12_COMMAND_LIST_TYPE_DIRECT, p->alloc[i],
                                             nullptr, IID_PPV_ARGS(&p->list[i])));
        if (p->list[i] != nullptr) { (void)p->list[i]->Close(); }
    }
    if (!ring_ok ||
        FAILED(dev->CreateFence(0, D3D12_FENCE_FLAG_NONE, IID_PPV_ARGS(&p->fence)))) {
        std::printf("[own] private submit objects create failed\n");
        own_presenter_destroy(p);
        return nullptr;
    }
    p->ev = CreateEventW(nullptr, FALSE, FALSE, nullptr);
    // ★ 对齐 lock_frame：`MGPU_OWN_PRESENT_SYNC=0` ⇒ Present(0,0)（sync 0），
    //   配合 `MGPU_OWN_MAXLAT=1` + 小 buffers，由**面板深度 1**自己节流；
    //   默认 1 = 现有行为（Present(1,0)，vsync 阻塞）。
    {
        int sv = 1;
        if (const char* e = std::getenv("MGPU_OWN_PRESENT_SYNC")) { sv = std::atoi(e); }
        p->presentSync = (sv <= 0) ? 0u : 1u;
        // 第二套节拍器（每帧自旋定相）：供给被限帧器钉住后必须关掉（见结构体注释）。
        int pv = 1;
        if (const char* e = std::getenv("MGPU_OWN_PACE")) { pv = std::atoi(e); }
        p->paceOff = (pv <= 0);
        {
            int fv = 0;
            if (const char* e = std::getenv("MGPU_OWN_UI_FORCE")) { fv = std::atoi(e); }
            p->uiForce = (fv != 0);
        }
        std::printf("[own] present sync=%u pace=%s (0 = lock_frame form: panel depth-1 clocks)\n",
                    p->presentSync, p->paceOff ? "off (Present is the grid)" : "on (software grid)");
    }
    // scratch 真帧（XeFG 的 previous/current 必须是**真帧**，不能用后缓冲）
    for (int i = 0; i < 4; ++i) {   // ★ 4 格（4 个 parity 环）
        p->realTex[i] = MakeTex(dev, width, height, DXGI_FORMAT_R10G10B10A2_UNORM,
                                D3D12_RESOURCE_STATE_COMMON, /*uav=*/false);
        if (p->realTex[i] == nullptr) {
            std::printf("[own] realTex[%d] create failed\n", i);
            own_presenter_destroy(p);
            return nullptr;
        }
    }

    for (int i = 0; i < 4; ++i) {   // ★ 4 格
        p->hudTex[i] = MakeTex(dev, width, height, DXGI_FORMAT_R10G10B10A2_UNORM,
                               D3D12_RESOURCE_STATE_COMMON, /*uav=*/false);
        if (p->hudTex[i] == nullptr) { std::printf("[own] hudTex[%d] failed\n", i); }
    }
    std::printf("[own] live: k=%u interp=%u %ux%u profile=%s\n", p->k, interp, width, height,
                mgpu::fg::xefg_internal::ProfileVersion(p->api));
    std::fflush(stdout);
    return p;
}

void own_presenter_destroy(OwnPresenter* p) {
    if (p == nullptr) { return; }
    if (p->ev != nullptr) { CloseHandle(p->ev); p->ev = nullptr; }
    if (p->fence != nullptr) { p->fence->Release(); p->fence = nullptr; }
    for (int i = 0; i < 8; ++i) {
        if (p->list[i] != nullptr)  { p->list[i]->Release();  p->list[i] = nullptr; }
        if (p->alloc[i] != nullptr) { p->alloc[i]->Release(); p->alloc[i] = nullptr; }
    }
    if (p->sw3 != nullptr)   { p->sw3->Release();   p->sw3 = nullptr; }
    if (p->diagEv != nullptr) { CloseHandle(p->diagEv); p->diagEv = nullptr; }
    if (p->gqHeap != nullptr) { p->gqHeap->Release(); p->gqHeap = nullptr; }
    if (p->gqBuf != nullptr)  { p->gqBuf->Release();  p->gqBuf = nullptr; }
    if (p->diagFence != nullptr) { p->diagFence->Release(); p->diagFence = nullptr; }
    if (p->diagList != nullptr)  { p->diagList->Release();  p->diagList = nullptr; }
    if (p->diagAlloc != nullptr) { p->diagAlloc->Release(); p->diagAlloc = nullptr; }
    if (p->diagBuf != nullptr)   { p->diagBuf->Release();   p->diagBuf = nullptr; }
    for (int i = 0; i < 4; ++i) {
        if (p->hudTex[i] != nullptr) { p->hudTex[i]->Release(); p->hudTex[i] = nullptr; }
    }
    for (int q = 0; q < 2; ++q) {
        for (auto*& o : p->outs[q]) {
            if (o != nullptr) { o->Release(); o = nullptr; }
        }
    }
    if (p->ctx != nullptr) { (void)p->api.Destroy(p->ctx); p->ctx = nullptr; }
    delete p;
}

// ---- L4：COPY 队列版本（不记录 barrier，全程 COMMON）----
void own_presenter_set_common_scratch(OwnPresenter* p, bool on) {
    if (p != nullptr) { p->commonScratch = on; }
}

bool own_presenter_copy_real_cq(OwnPresenter* p, ID3D12GraphicsCommandList* copy_list,
                                unsigned realIdx, ID3D12Resource* sink) {
    if (p == nullptr || copy_list == nullptr || sink == nullptr) { return false; }
    const unsigned rs = realIdx & 3u;
    if (p->realTex[rs] == nullptr) { return false; }
    CopyFull(copy_list, sink, p->realTex[rs], p->W, p->H);
    return true;
}

bool own_presenter_copy_hudless_cq(OwnPresenter* p, ID3D12GraphicsCommandList* copy_list,
                                   unsigned realIdx, ID3D12Resource* hudSrc) {
    if (p == nullptr || copy_list == nullptr) { return false; }
    const unsigned rs = realIdx & 3u;
    if (p->hudTex[rs] == nullptr) { return false; }
    // ★ 2026-12-11：本批没重建出 H 就**什么都不拷**（也不开 uiComposition，见 execute）。
    //   拷贝另一格只是把 33MB 的无用数据搬一遍，而且那格可能是未初始化内存。
    if (hudSrc == nullptr) {
        if (!p->uiForce || p->hudTex[(realIdx & 3u) ^ 1u] == nullptr) { return true; }
        hudSrc = p->hudTex[(realIdx & 3u) ^ 1u];   // uiForce：拷另一格（R3 语义）
    }
    CopyFull(copy_list, hudSrc, p->hudTex[rs], p->W, p->H);
    return true;
}

bool own_presenter_copy_real(OwnPresenter* p, ID3D12GraphicsCommandList* list,
                             unsigned realIdx, ID3D12Resource* sink) {
    if (p == nullptr || list == nullptr || sink == nullptr) { return false; }
    const auto stPs = D3D12_RESOURCE_STATE_NON_PIXEL_SHADER_RESOURCE;
    const auto stSrc = D3D12_RESOURCE_STATE_COPY_SOURCE;
    const auto stDst = D3D12_RESOURCE_STATE_COPY_DEST;
    const unsigned rs = realIdx & 3u;
    Bar(list, sink, D3D12_RESOURCE_STATE_COMMON, stSrc);
    Bar(list, p->realTex[rs], p->realSt[rs], stDst);
    CopyFull(list, sink, p->realTex[rs], p->W, p->H);
    Bar(list, p->realTex[rs], stDst, stPs);
    p->realSt[rs] = stPs;
    Bar(list, sink, stSrc, D3D12_RESOURCE_STATE_COMMON);
    return true;
}

bool own_presenter_copy_hudless(OwnPresenter* p, ID3D12GraphicsCommandList* list,
                                unsigned realIdx, ID3D12Resource* hudSrc) {
    if (p == nullptr || list == nullptr) { return false; }
    const unsigned rs = realIdx & 3u;
    if (p->hudTex[rs] == nullptr) { return false; }
    // ★ mode 4 下**每批都必须有 hudless**：本批没重建出来就拿另一格复制
    //   （否则 uiComposition=0 与 Init 的 uiMode=4 不匹配 ⇒ Execute -12）。
    if (hudSrc == nullptr) {
        if (p->hudTex[rs ^ 1u] == nullptr) { return false; }
        hudSrc = p->hudTex[rs ^ 1u];
        Bar(list, hudSrc, p->hudSt[rs ^ 1u], D3D12_RESOURCE_STATE_COPY_SOURCE);
        Bar(list, p->hudTex[rs], p->hudSt[rs], D3D12_RESOURCE_STATE_COPY_DEST);
        CopyFull(list, hudSrc, p->hudTex[rs], p->W, p->H);
        Bar(list, p->hudTex[rs], D3D12_RESOURCE_STATE_COPY_DEST,
            D3D12_RESOURCE_STATE_NON_PIXEL_SHADER_RESOURCE);
        p->hudSt[rs] = D3D12_RESOURCE_STATE_NON_PIXEL_SHADER_RESOURCE;
        Bar(list, hudSrc, D3D12_RESOURCE_STATE_COPY_SOURCE, p->hudSt[rs ^ 1u]);
        return true;
    }
    const auto stPs = D3D12_RESOURCE_STATE_NON_PIXEL_SHADER_RESOURCE;
    Bar(list, hudSrc, D3D12_RESOURCE_STATE_COMMON, D3D12_RESOURCE_STATE_COPY_SOURCE);
    Bar(list, p->hudTex[rs], p->hudSt[rs], D3D12_RESOURCE_STATE_COPY_DEST);
    CopyFull(list, hudSrc, p->hudTex[rs], p->W, p->H);
    Bar(list, p->hudTex[rs], D3D12_RESOURCE_STATE_COPY_DEST, stPs);
    p->hudSt[rs] = stPs;
    Bar(list, hudSrc, D3D12_RESOURCE_STATE_COPY_SOURCE, D3D12_RESOURCE_STATE_COMMON);
    return true;
}

bool own_presenter_execute(OwnPresenter* p, ID3D12GraphicsCommandList* list,
                           unsigned realIdx, ID3D12Resource* depth, ID3D12Resource* mv,
                           ID3D12Resource* prevDepth, ID3D12Resource* prevMv,
                           unsigned mvW, unsigned mvH, unsigned dpW, unsigned dpH,
                           ID3D12Resource* hudCur, ID3D12Resource* hudPrev,
                           const void* xefgConsts) {
    if (p == nullptr || list == nullptr) { return false; }
    const unsigned k = p->k;
    const unsigned interp = k - 1u;
    p->kExec[realIdx & 1u] = k;   // 本批 Execute 的 k（present 按同 parity 取）
    const auto stPs = D3D12_RESOURCE_STATE_NON_PIXEL_SHADER_RESOURCE;
    const auto stSrc = D3D12_RESOURCE_STATE_COPY_SOURCE;
    const unsigned rs = realIdx & 3u;
    const unsigned rp = (rs + 3u) & 3u;
    // ★★ 2026-12-12：previous 用**呈现器自己记住**的上一有效批（参考实现的 Slot 环），
    //   而不是槽位管道给的 prev_slot —— 后者拿不到时会退回"= 当前"，
    //   形成「颜色两帧 + MV/Depth 同图」的混搭对 ⇒ Execute -4 (INVALID_ARGUMENT)。
    if (p->havePrevBatch) {
        if (p->prevMvRes != nullptr)    { prevMv = p->prevMvRes; }
        if (p->prevDepthRes != nullptr) { prevDepth = p->prevDepthRes; }
    }
    const bool hadPrevBatch = p->havePrevBatch;
    // previous 的 scratch 索引：有上一批就用它自己的那张（否则退回 rp）
    const unsigned prs = (p->havePrevBatch && p->prevRealRes != nullptr) ? p->prevRs : rp;

    static const bool no_exec = [] {
        const char* e = std::getenv("MGPU_OWN_NO_EXEC");
        return (e != nullptr) && (e[0] == '1');
    }();
    // ★ 2026-12-11 诊断：Execute 返回 -4 时把这次传进去的资源打一次（定位缺哪个）
    static bool told_fail = false;
    if (!p->havePrev || no_exec) {
        p->havePrev = true;
        p->lastResult = 0;
        p->lastMs = 0.0;
        return true;
    }

    // previous 的 scratch：presenter 拷完后停在 COMMON，这里按真实状态迁到 stPs
    // ★★★ 2026-12-12（修 -4）：参考实现 `d3d12_provider.cpp:38` 要求后缓冲副本是
    //   `kBackbufferState = NON_PIXEL_SHADER_RESOURCE`。我们原来在 COPY 队列模式
    //   （commonScratch）下**完全不做迁移** ⇒ 库拿到 COMMON ⇒ Execute = -4
    //   (INVALID_ARGUMENT)。这里 current/previous 都显式迁到 SR，Execute 后还原 COMMON
    //   （拷贝队列写回时要求 COMMON）。
    const bool realSrMoved = (p->realTex[rs] != nullptr);
    if (realSrMoved) { Bar(list, p->realTex[rs], p->realSt[rs], stPs); p->realSt[rs] = stPs; }
    const bool prevSrMoved = (p->realTex[prs] != nullptr && prs != rs);
    if (prevSrMoved) { Bar(list, p->realTex[prs], p->realSt[prs], stPs); p->realSt[prs] = stPs; }
    // ★ 2026-12-11 流程修正：这几张是**本地解码纹理**，`copy_to_local()` 结束时
    //   把它们留在 COMMON（decode_to_local 末尾 `bar(dst, UAV, COMMON)`）。
    //   原来写 `from = COPY_SOURCE/SR`（猜的）⇒ 库看到非法状态 ⇒ Execute = -4。
    // ★ 对齐 lock_frame `kSlotState`：本地 MV/Depth 常驻 NON_PIXEL_SR（库在两次 Execute 之间要读）
    const auto stLocal = D3D12_RESOURCE_STATE_NON_PIXEL_SHADER_RESOURCE;
    if (depth != nullptr) { Bar(list, depth, stLocal, stPs); }
    if (mv != nullptr)    { Bar(list, mv,    stLocal, stPs); }
    if (prevDepth != nullptr && prevDepth != depth) { Bar(list, prevDepth, stLocal, stPs); }
    if (prevMv != nullptr && prevMv != mv)          { Bar(list, prevMv,    stLocal, stPs); }

    ExecuteParams ep{};
    // 诊断：记住本批的 MV/Depth 与 parity（供 present 末尾的读回）
    p->lastMv = mv;
    p->lastDepth = depth;
    p->lastMvPrev = prevMv;
    p->lastDepthPrev = prevDepth;
    p->lastRs = rs;

    // ★ 原生尺寸：MV/Depth 用生产者传来的尺寸（不做上采样）
    const unsigned mw = (mvW != 0u) ? mvW : p->W;
    const unsigned mh = (mvH != 0u) ? mvH : p->H;
    const unsigned dw = (dpW != 0u) ? dpW : mw;
    const unsigned dh = (dpH != 0u) ? dpH : mh;
    ep.previous = {};
    ep.previous.backbuffer    = { p->realTex[prs], 0u, 0u, p->W, p->H };
    ep.previous.motionVectors = { (prevMv != nullptr) ? prevMv : mv, 0u, 0u, mw, mh };
    ep.previous.depth         = { (prevDepth != nullptr) ? prevDepth : depth, 0u, 0u, dw, dh };
    ep.previous.outputWidth   = static_cast<float>(p->W);
    ep.previous.outputHeight  = static_cast<float>(p->H);
    ep.previous.motionVectorScaleX = 1.0f;
    ep.previous.motionVectorScaleY = 1.0f;
    ep.current = {};
    ep.current.backbuffer    = { p->realTex[rs], 0u, 0u, p->W, p->H };
    ep.current.motionVectors = { mv, 0u, 0u, mw, mh };
    ep.current.depth         = { depth, 0u, 0u, dw, dh };
    ep.current.outputWidth   = static_cast<float>(p->W);
    ep.current.outputHeight  = static_cast<float>(p->H);
    // ★★★ 2026-12-12（修 Execute -4 的根因）：参考实现 `d3d12_provider.cpp:785`
    //   遇到"未配对"的帧时是**整帧 self-pair**（`previous = slot`，连 backbuffer 一起），
    //   因为 XeFG 要求 previous/current 是**同一个对**：要么颜色和 MV/Depth 都是两帧，
    //   要么全部同一帧。我们原来只在 MV/Depth 不可用时退回"= 当前"，形成
    //   「颜色两帧 + MV/Depth 同图」的**混搭对** ⇒ Execute 返回 -4 (INVALID_ARGUMENT)。
    bool selfPair = (prevMv == nullptr || prevDepth == nullptr || prevMv == mv || prevDepth == depth);
    if (p->forceSelfPair) { p->forceSelfPair = false; selfPair = true; }
    if (selfPair) {
        ep.previous = ep.current;      // 整帧 self-pair（合未配对语义）
    }
    // ★★ 2026-12-12 对齐 MFG-Unlocker `source/native/xess/d3d12_provider.cpp:650-665`（DescribeFrame）：
    //   · viewMatrix 用**单位矩阵**（参考实现：`(i % 5 == 0) ? 1 : 0`），**绝不是全零**；
    //   · projectionMatrix 用 `xemfg_standalone::Projection(aspect, near, far, fov)`，无相机信息时
    //     near=0.1 / far=10000 / fov=60°；
    //   · motionVectorScale 用 `NgxDlssgMotionScale(mvec, motionW, motionH, targetW, targetH)`。
    //   之前我们把 view/proj 原样交给库，而生产者一直发的是**全零矩阵**（[diag3] view0=0 proj0=0）
    //   ⇒ 库无法把 depth/MV 反投影到屏幕空间 ⇒ 插值退化（真机表现：out1==out2、画面踏步）。
    {
        // 单位 view
        float viewI[16]{};
        for (int i = 0; i < 16; ++i) { viewI[i] = (i % 5 == 0) ? 1.0f : 0.0f; }
        // Projection（照抄 standalone_policy.h:276）
        float projD[16]{};
        {
            const float aspect = (p->H != 0u) ? (static_cast<float>(p->W) / static_cast<float>(p->H)) : 1.0f;
            // ★ 2026-12-15：相机无效时（2077 的 sl::Constants 前两次是占位值）可由 env 覆盖
            //   兜底投影参数（A/B 定位边缘伪影用）：MGPU_OWN_FOV_DEG（**垂直** FOV，度）/
            //   MGPU_OWN_NEAR / MGPU_OWN_FAR；默认仍是 60° / 0.1 / 10000。
            float fovDeg = 60.0f, nearP = 0.1f, farP = 10000.0f;
            if (const char* e = std::getenv("MGPU_OWN_FOV_DEG")) { const int v = std::atoi(e); if (v >= 20 && v <= 150) { fovDeg = static_cast<float>(v); } }
            if (const char* e = std::getenv("MGPU_OWN_NEAR"))    { const double v = std::atof(e); if (v > 1e-5 && v < 1.0) { nearP = static_cast<float>(v); } }
            if (const char* e = std::getenv("MGPU_OWN_FAR"))     { const double v = std::atof(e); if (v > 100.0 && v < 1.0e7) { farP = static_cast<float>(v); } }
            static bool told_fov = false;
            if (!told_fov) { told_fov = true;
                std::printf("[own] fallback projection: fov_v=%.1fdeg near=%.3f far=%.0f aspect=%.3f\n",
                            static_cast<double>(fovDeg), static_cast<double>(nearP),
                            static_cast<double>(farP), static_cast<double>(aspect));
                std::fflush(stdout);
            }
            const float y = 1.0f / std::tan(0.5f * fovDeg * 3.14159265f / 180.0f);
            const float x = y / ((aspect > 0.0f) ? aspect : 1.0f);
            // ★ 2026-12-19：兜底投影的 z 方向必须与 XeFG init flag INVERTED_DEPTH 一致
            //   （之前恒为非反向 Z；真机/复现台 INVERTED_DEPTH=1 时深度反投影整片错 → 边缘伪影）。
            const bool invDepth = (p->initFlags & 1u) != 0u;
            float depth = farP / (farP - nearP);
            float offset = -nearP * depth;
            if (invDepth) { depth = nearP / (nearP - farP); offset = (nearP * farP) / (farP - nearP); }
            const float m[16] = { x, 0, 0, 0, 0, y, 0, 0, 0, 0, depth, 1, 0, 0, offset, 0 };
            std::memcpy(projD, m, sizeof(m));
        }
        mgpu::fg::XefgFrameConstants kc{};
        if (xefgConsts != nullptr) { kc = *static_cast<const mgpu::fg::XefgFrameConstants*>(xefgConsts); }
        const bool viewDegenerate = (kc.view[0] == 0.0f && kc.view[5] == 0.0f);
        const bool projDegenerate = (kc.projection[0] == 0.0f && kc.projection[5] == 0.0f);
        const float* viewUse = viewDegenerate ? viewI : kc.view;
        const float* projUse = projDegenerate ? projD : kc.projection;
        // ★ 2026-12-19：kc.mv_scale_* 已由 host 归一到输出版（mvecScale×output/render_w）；
        //   mw/mh 现在是 MV/DP 纹理真实尺寸（MV_SCALE_PCT<100 时小于输出）——
        //   不能再乘 W/mw（会把位移放大 W/mw 倍，MV 降档时错位）。
        float sx = (kc.mv_scale_x != 0.0f) ? kc.mv_scale_x : 1.0f;
        float sy = (kc.mv_scale_y != 0.0f) ? kc.mv_scale_y : 1.0f;
        for (int i = 0; i < 16; ++i) {
            ep.current.viewMatrix[i]       = viewUse[i];
            ep.current.projectionMatrix[i] = projUse[i];
        }
        ep.current.jitterX = kc.jitter_x;
        ep.current.jitterY = kc.jitter_y;
        ep.current.motionVectorScaleX = sx;
        ep.current.motionVectorScaleY = sy;
        if (selfPair || !p->havePrevConst) {
            // 首拍/未配对：previous 与 current 同常量（保持整帧 self-pair 语义）
            for (int i = 0; i < 16; ++i) {
                ep.previous.viewMatrix[i]       = viewUse[i];
                ep.previous.projectionMatrix[i] = projUse[i];
            }
            ep.previous.jitterX = kc.jitter_x;
            ep.previous.jitterY = kc.jitter_y;
            ep.previous.motionVectorScaleX = sx;
            ep.previous.motionVectorScaleY = sy;
        } else {
            // ★ 上一批的真实常量（相机每帧动 / jitter 每帧变；lock_frame 每帧 TagFrameConstants 由库记住 previous）
            for (int i = 0; i < 16; ++i) {
                ep.previous.viewMatrix[i]       = p->prevView[i];
                ep.previous.projectionMatrix[i] = p->prevProj[i];
            }
            ep.previous.jitterX = p->prevJitX;
            ep.previous.jitterY = p->prevJitY;
            ep.previous.motionVectorScaleX = p->prevMsx;
            ep.previous.motionVectorScaleY = p->prevMsy;
        }
        // 记住本批常量，供下一批当 previous
        for (int i = 0; i < 16; ++i) { p->prevView[i] = viewUse[i]; p->prevProj[i] = projUse[i]; }
        p->prevJitX = kc.jitter_x; p->prevJitY = kc.jitter_y;
        p->prevMsx = sx; p->prevMsy = sy;
        p->prevReset = kc.reset_history;
        p->havePrevConst = true;
        // 诊断：把最终交给库的矩阵首元素印一次（0 = 还是退化）
        {
            static int told_k = 0;
            if (told_k < 3) { ++told_k;
                std::printf("[own] consts->lib: view0=%.3f proj0=%.3f proj5=%.3f mvscale=(%.3f,%.3f)\n",
                            static_cast<double>(viewUse[0]), static_cast<double>(projUse[0]),
                            static_cast<double>(projUse[5]), static_cast<double>(sx),
                            static_cast<double>(sy));
                std::fflush(stdout);
            }
        }
    }
    ep.current.motionVectorScaleX = (ep.current.motionVectorScaleX != 0.0f) ? ep.current.motionVectorScaleX : 1.0f;
    ep.current.motionVectorScaleY = (ep.current.motionVectorScaleY != 0.0f) ? ep.current.motionVectorScaleY : 1.0f;

    // ★ UI mode 4：用**我们双缓冲的 hudTex**（不能给单缓冲的 h.hud.out，否则又是竞态）
    //   ★★ 2026-12-11 修复（"两张大小不同的画面叠加"）：**只有本批真的重建出 H**
    //   （hudCur != nullptr）才提供 hudless 并打开 uiComposition。
    //   之前是无条件 `uiComposition=1` + `hudTex[rs]`：H 车道没产出时（hud=0.00）
    //   那一格是未初始化/上一批的旧纹理，库会把它当 HUDless 合成进插值帧，
    //   表现就是"另一张（尺寸/内容都不对的）画面叠在上面"。
    //   Track B 的颜色来自 WGC（HUD 已烘在颜色里），没有 H 就应该**关掉合成**。
    ep.uiComposition = 0u;
    // ★ 2026-12-16：显式清零 UI/HUDless 指针（防止任何情况下把不存在的 hudless/ui 传给库）。
    //   uiMode=NONE(1) 时两帧的 hudless/ui 必须都是 nullptr、uiComposition=0。
    ep.current.ui = {};
    ep.previous.ui = {};
    ep.current.hudless = {};
    ep.previous.hudless = {};
    // ★ 2026-12-12：只有本批真的重建出 H（hudCur != nullptr）才给 hudless 并开合成。
    //   （"ui_mode 4 + HUDless 时每张输出都可能变成最近真帧的复制" 的问题记录在
    //     MFG-Unlocker `xess_mod.cpp:738-746`；这里先保持 R27 已验证可用的行为，
    //     若要关合成请用 `MGPU_OWN_UI_MODE=5`（显式 NONE）而不是中途不传。）
    if ((p->uiMode == 0u || p->uiMode == 4u) &&
        p->hudTex[rs] != nullptr && hudCur != nullptr) {
        // mode 4：恒开合成（hudless 已由 phase A 保证每批有效）
        if (!p->commonScratch) { Bar(list, p->hudTex[rs], p->hudSt[rs], stPs); }
        ep.current.hudless = { p->hudTex[rs], 0u, 0u, p->W, p->H };
        if (p->hudTex[rp] != nullptr) {
            if (!p->commonScratch) { Bar(list, p->hudTex[rp], p->hudSt[rp], stPs); }
            ep.previous.hudless = { p->hudTex[rp], 0u, 0u, p->W, p->H };
        } else {
            ep.previous.hudless = ep.current.hudless;
        }
        ep.uiComposition = 1u;
    }
    std::vector<ID3D12Resource*> outp(interp, nullptr);
    // outs 只有 2 格（Execute 的产物只在本批内使用，N/N+1 低位必不同）
    for (unsigned i = 0; i < interp; ++i) { outp[i] = p->outs[rs & 1u][i]; }
    // ★ 持久化：outputs 指针数组 + ExecuteParams 都要活到下一批（对齐参考实现的成员状态）
    for (unsigned i = 0; i < interp && i < 8u; ++i) { p->lastOuts[i] = outp[i]; }
    for (unsigned i = interp; i < 8u; ++i) { p->lastOuts[i] = nullptr; }
    // ★★★ 2026-12-12 **`Execute` 恒 -4 的真正根因** ★★★
    //   原来这里是：`ep.outputs = p->lastOuts; p->lastExec = ep;` 然后再给
    //   `ep.outputBases` / `ep.interpolatedFrames` 赋值 —— 顺序反了：
    //   `p->lastExec` 先被拷贝，里面 **interpolatedFrames == 0**（ExecuteParams ep{} 的零值），
    //   而带 `interpolatedFrames=0` 调 Execute 就是 `ERROR_INVALID_ARGUMENT`(-4)。
    //   自检（`own_presenter_selftest`）与 real-ctx 探针都是"先把参数填完再调"，
    //   所以它们返回 0、批路径恒 -4 —— 与 context / XeLL / 资源格式全都无关。
    //   对齐参考实现 `d3d12_provider.cpp:788-796`：**所有字段填完，最后才交给库**。
    ep.outputs            = p->lastOuts;
    ep.outputBases        = p->bases.data();
    ep.interpolatedFrames = static_cast<uint8_t>(interp);
    // ★ 2026-12-12 对齐 MFG-Unlocker `ExecuteRange`：整批形态是 first=0/count=0
    //   （count=0 = 从 firstOutput 到全部）。
    ep.firstOutput        = 0u;
    ep.outputCount        = 0u;
    p->lastExec = ep;                      // ★ 必须在所有字段赋值**之后**
    {
        static int told_inp = 0;
        if (told_inp < 2) { ++told_inp;
            std::printf("[own] exec inputs: uiMode=%u uiComp=%u | cur ui=%p hud=%p | prev ui=%p hud=%p "
                        "| cur mv=%p dp=%p bb=%p | outputs=%u\n",
                        p->uiMode, ep.uiComposition,
                        static_cast<void*>(ep.current.ui.resource),
                        static_cast<void*>(ep.current.hudless.resource),
                        static_cast<void*>(ep.previous.ui.resource),
                        static_cast<void*>(ep.previous.hudless.resource),
                        static_cast<void*>(ep.current.motionVectors.resource),
                        static_cast<void*>(ep.current.depth.resource),
                        static_cast<void*>(ep.current.backbuffer.resource),
                        static_cast<unsigned>(ep.interpolatedFrames));
            std::fflush(stdout);
        }
    }

    LARGE_INTEGER fq{}, q0{}, q1{};
    QueryPerformanceFrequency(&fq);
    QueryPerformanceCounter(&q0);
    // ★★ 2026-12-12 关键修复（MFG-Unlocker `ngx_provider::ExecuteRange`）：
    //   `WholeBatch()` 默认 **false**（未设 RTXMFG_PROVIDER_WHOLE_BATCH 时）⇒ 正确协议是
    //   **每张插值帧各 Evaluate 一次**，每次只填一段输出：
    //       newBatch:      first=0,     count=index(=1)
    //       后续 Evaluate: first=index-1, count=1
    //   我们原来只调一次并让库填“整批”(count=0) ⇒ 库只产出 1~2 张，其余保持重复
    //   （真机：out1==out2 字节级相同、屏幕踏步）。
    p->lastResult = 0;
    // ★★ 2026-12-12（重试；此时"假 hudless"黑闪 bug 已修）：参考实现的**自持呈现**协议 ——
    //   每张插值帧各调一次 Execute：第 1 次 `first=0/count=1`（含本批"共享工作"），
    //   之后 `first=i/count=1`。库内部复用批内共享工作，只推理这一帧
    //   ⇒ 不是"串行跑 k 次 x2"。（之前实测黑闪来自假 hudless，与协议无关。）
    //   `d3d12_provider.cpp:901-923`：每次 Evaluate 只填一段输出，随后把
    //   `f.outputs[index-1]` 复制到**自己的**纹理再自己 Present。
    static const bool per_frame_exec = [] {
        const char* e = std::getenv("MGPU_PER_FRAME_EXEC");
        // 默认**关**：本机 libxess_fg 1.3.1.78 的 context API 对 `first=i/count=1`
        // 返回 -4（且没有 SetPresentId 可用）；整批单次调用才稳定（=2x）。
        return (e != nullptr) && (e[0] == '1');
    }();
    // ★ 每批设置"生成几张"（live count）。XeLL 的 >3 门槛已由解锁补丁（ll_gate）放开。
    if (p->xellSetCount != nullptr) {
        uint32_t fid = static_cast<uint32_t>(++p->xellFrameId);
        if (p->xellLastFid != nullptr) {
            uint32_t lfx = 0u;
            if (p->xellLastFid(p->xellCtx, &lfx) == 0 && lfx != 0u) { fid = lfx; }
        }
        if (p->xellSetFgOn != nullptr) { (void)p->xellSetFgOn(p->xellCtx, 1u, fid); }
        const int xrc = p->xellSetCount(p->xellCtx, fid, static_cast<uint32_t>(interp));
        static int told_xc = 0;
        if (told_xc < 4) { ++told_xc;
            std::printf("[own] xellSetGeneratedFramesCount(fid=%u, count=%u) -> %d\n",
                        fid, static_cast<unsigned>(interp), xrc);
            std::fflush(stdout);
        }
    }
    // ★ 逐帧调用（per_frame_exec）；整批一次的老路径保留在 else 里做 A/B
    if (per_frame_exec && interp > 0u) {
        // 照 `d3d12_provider.cpp:745-748`：批开始把所有 outputs 迁到 UAV
        for (unsigned i = 0; i < interp; ++i) {
            if (p->outs[rs & 1u][i] != nullptr) {
                Bar(list, p->outs[rs & 1u][i], D3D12_RESOURCE_STATE_COPY_SOURCE,
                    D3D12_RESOURCE_STATE_UNORDERED_ACCESS);
            }
        }
        for (unsigned i = 0; i < interp; ++i) {
            p->lastExec.firstOutput = i;
            p->lastExec.outputCount = 1u;
            const int rc = p->api.Execute(p->ctx, list, p->lastExec);
            if (rc != 0) { p->lastResult = rc; break; }
            // 照 `d3d12_provider.cpp:681-685`：本次填好的输出 → COPY_SOURCE
            if (p->outs[rs & 1u][i] != nullptr) {
                Bar(list, p->outs[rs & 1u][i], D3D12_RESOURCE_STATE_UNORDERED_ACCESS,
                    D3D12_RESOURCE_STATE_COPY_SOURCE);
            }
        }
        // 呈现侧要求 gen 帧是 UAV，迁回去
        for (unsigned i = 0; i < interp; ++i) {
            if (p->outs[rs & 1u][i] != nullptr) {
                Bar(list, p->outs[rs & 1u][i], D3D12_RESOURCE_STATE_COPY_SOURCE,
                    D3D12_RESOURCE_STATE_UNORDERED_ACCESS);
            }
        }
    } else {
        p->lastExec.firstOutput = 0u;
        p->lastExec.outputCount = 0u;
        // ★ 2026-12-12 诊断：`MGPU_OWN_EXEC_SEP_LIST=1` 用**独立命令列表**记录 Execute
        //   （自检用的是全新 list 且成功；批内的 h.list 已记录 convert/decode/barrier）
        static const bool sep_list = [] {
            const char* e = std::getenv("MGPU_OWN_EXEC_SEP_LIST");
            return (e != nullptr) && (e[0] == '1');
        }();
        // 独立 list 需要先创建（原本是 diag 惰性建的）
        if (sep_list && p->diagAlloc == nullptr) {
            (void)p->dev->CreateCommandAllocator(D3D12_COMMAND_LIST_TYPE_DIRECT,
                                                IID_PPV_ARGS(&p->diagAlloc));
            if (p->diagAlloc != nullptr) {
                (void)p->dev->CreateCommandList(0, D3D12_COMMAND_LIST_TYPE_DIRECT,
                                                p->diagAlloc, nullptr, IID_PPV_ARGS(&p->diagList));
                if (p->diagList != nullptr) { (void)p->diagList->Close(); }
            }
        }
        if (sep_list && interp > 0u && p->diagAlloc != nullptr && p->diagList != nullptr &&
            SUCCEEDED(p->diagAlloc->Reset()) &&
            SUCCEEDED(p->diagList->Reset(p->diagAlloc, nullptr))) {
            if (p->gqHeap != nullptr) { p->diagList->EndQuery(p->gqHeap, D3D12_QUERY_TYPE_TIMESTAMP, 0u); }
            p->lastResult = p->api.Execute(p->ctx, p->diagList, p->lastExec);
            if (p->gqHeap != nullptr) { p->diagList->EndQuery(p->gqHeap, D3D12_QUERY_TYPE_TIMESTAMP, 1u); }
            if (SUCCEEDED(p->diagList->Close())) {
                ID3D12CommandList* ls2[1] = { p->diagList };
                p->queue->ExecuteCommandLists(1, ls2);
            }
            static int told_sep = 0;
            if (told_sep < 3) { ++told_sep;
                std::printf("[own] exec on SEPARATE list -> %d\n", p->lastResult);
                std::fflush(stdout);
            }
        } else {
            if (interp > 0u && p->gqHeap != nullptr) { list->EndQuery(p->gqHeap, D3D12_QUERY_TYPE_TIMESTAMP, 0u); }
            p->lastResult = (interp > 0u) ? p->api.Execute(p->ctx, list, p->lastExec) : 0;
            if (interp > 0u && p->gqHeap != nullptr) { list->EndQuery(p->gqHeap, D3D12_QUERY_TYPE_TIMESTAMP, 1u); }
        }
    }
    // ★ 诊断：失败后用“自检形态”（previous=current）重试一次，
    //   一次运行就能区分：对、错配对   vs   资源/格式问题。
    if (p->lastResult != 0) {
        static int told_retry = 0;
        mgpu::fg::xefg_internal::ExecuteParams ep2 = p->lastExec;
        ep2.previous = ep2.current;
        ep2.firstOutput = 0u;
        ep2.outputCount = 0u;
        const int rc2 = p->api.Execute(p->ctx, list, ep2);
        if (told_retry < 3) { ++told_retry;
            std::printf("[own] exec retry(self-pair) -> %d (orig %d)\n", rc2, p->lastResult);
            std::fflush(stdout);
        }
    }
    QueryPerformanceCounter(&q1);
    p->lastMs = (fq.QuadPart > 0)
        ? (static_cast<double>(q1.QuadPart - q0.QuadPart) * 1000.0 /
           static_cast<double>(fq.QuadPart))
        : 0.0;

    // 用完**还原成 COMMON**：下一批的 `copy_to_local()` 以 COMMON 为 from 解码，
    //   如果这里还原成 COPY_SOURCE，下一批的 decode 状态就会错（同类 bug）。
    if (depth != nullptr) { Bar(list, depth, stPs, stLocal); }
    if (mv != nullptr)    { Bar(list, mv,    stPs, stLocal); }
    if (prevDepth != nullptr && prevDepth != depth) { Bar(list, prevDepth, stPs, stLocal); }
    if (prevMv != nullptr && prevMv != mv)          { Bar(list, prevMv,    stPs, stLocal); }
    // ★ 后缓冲副本还原成 COMMON（下一批由拷贝队列写入，要求 COMMON）
    if (realSrMoved) { Bar(list, p->realTex[rs], p->realSt[rs], stLocal); p->realSt[rs] = stLocal; }
    if (prevSrMoved) { Bar(list, p->realTex[prs], p->realSt[prs], stLocal); p->realSt[prs] = stLocal; }
    // ★★★ 2026-12-12：**无条件**记住本批为"上一批"。
    //   原来只在成功时更新 ⇒ 一旦首批失败就永远停在"第一批"状态（previous MV == current MV）
    //   ⇒ 每批都 -4 ⇒ **死循环**（真机：ok=0 / havePrev=0 连续 840 批）。
    //   本批的 MV/Depth 数据本身是有效的（刚解码），可以合法地当下一批的 previous。
    p->prevMvRes = mv;
    p->prevDepthRes = depth;
    p->prevRealRes = p->realTex[rs];
    p->prevRs = rs;
    p->havePrevBatch = true;
    // ★ 失败分类计数（每 120 批一行）
    {
        const bool hadPrev = hadPrevBatch;
        const bool sameMv = (prevMv == nullptr) || (prevMv == mv);
        ++p->dbgBatches;
        if (sameMv) { ++p->dbgSameMv; }
        if (p->lastResult == 0) { ++p->dbgOk; }
        else {
            ++p->dbgFail;
            if (!hadPrev) { ++p->dbgFailNoPrev; }
            else if (sameMv) { ++p->dbgFailSameMv; }
        }
        if ((p->dbgBatches % 120ull) == 0ull) {
            std::printf("[own] exec stats: batches=%llu ok=%llu fail=%llu "
                        "(A_noPrev=%llu B_sameMv=%llu) sameMv=%llu havePrev=%d\n",
                        static_cast<unsigned long long>(p->dbgBatches),
                        static_cast<unsigned long long>(p->dbgOk),
                        static_cast<unsigned long long>(p->dbgFail),
                        static_cast<unsigned long long>(p->dbgFailNoPrev),
                        static_cast<unsigned long long>(p->dbgFailSameMv),
                        static_cast<unsigned long long>(p->dbgSameMv),
                        p->havePrevBatch ? 1 : 0);
            std::printf("[own] exec ptrs: mv=%p prevMv=%p depth=%p prevDepth=%p real=%p prevReal=%p rs=%u prevRs=%u\n",
                        static_cast<void*>(mv), static_cast<void*>(prevMv),
                        static_cast<void*>(depth), static_cast<void*>(prevDepth),
                        static_cast<void*>(p->realTex[rs]), static_cast<void*>(p->realTex[prs]),
                        rs, prs);
            std::fflush(stdout);
        }
    }
    if (p->lastResult != 0 && !told_fail) {
        told_fail = true;
        std::printf("[own] Execute FAILED %d: prev=%p cur=%p mv=%p(%p) dp=%p(%p) mw/mh=%u/%u "
                    "| uiMode=%u uiComp=%u interp=%u first=%u count=%u W/H=%u/%u prevEqCur=%d prevMvEqCur=%d\n",
                    p->lastResult, static_cast<void*>(p->realTex[rp]),
                    static_cast<void*>(p->realTex[rs]), static_cast<void*>(mv),
                    static_cast<void*>(ep.previous.motionVectors.resource),
                    static_cast<void*>(depth),
                    static_cast<void*>(ep.previous.depth.resource),
                    mw, mh, p->uiMode, ep.uiComposition,
                    static_cast<unsigned>(interp), p->lastExec.firstOutput,
                    p->lastExec.outputCount, p->W, p->H,
                    (p->realTex[rp] == p->realTex[rs]) ? 1 : 0,
                    (ep.previous.motionVectors.resource == mv) ? 1 : 0);
        std::fflush(stdout);
    }
    return p->lastResult == 0;
}

// ★ 2026-12-11 一次性诊断（`MGPU_OWN_DIAG=1`）：批末把 3 个像素读回并打印。
//   real = realTex（真实帧）/ out = outs[parity][0]（插值帧）/ mv = 本批 MV
//   · mv == 0              ⇒ 运动矢量在传输/解码里丢了
//   · mv != 0 且 out ≈ real ⇒ XeFG 收到 MV 仍在复制（previous/current 参数问题）
void DiagReadback(OwnPresenter* p) {
    if (p == nullptr || p->dev == nullptr) { return; }
    // ★ 2026-12-12：改为**周期性**复查（原来只跑一次）—— 一次性快照若正好落在静止
    //   画面上，`out0/out1/out2` 本来就应该几乎相同，会误判 NOT-4X。
    //   每 600 批（≈20s@30fps）取一次样本，日志里能看到多次判定。
    static uint64_t lastDiagBatch = 0;
    static bool diagEverRan = false;
    if (diagEverRan && (p->dbgBatches - lastDiagBatch) < 600u) { return; }
    diagEverRan = true;
    lastDiagBatch = p->dbgBatches;
    p->diagDone = true;
    if (p->diagBuf == nullptr) {
        D3D12_HEAP_PROPERTIES hp{};
        hp.Type = D3D12_HEAP_TYPE_READBACK;
        D3D12_RESOURCE_DESC rd{};
        rd.Dimension = D3D12_RESOURCE_DIMENSION_BUFFER;
        rd.Width = 163840; rd.Height = 1; rd.DepthOrArraySize = 1; rd.MipLevels = 1;
        rd.Format = DXGI_FORMAT_UNKNOWN; rd.SampleDesc.Count = 1;
        rd.Layout = D3D12_TEXTURE_LAYOUT_ROW_MAJOR;
        if (FAILED(p->dev->CreateCommittedResource(&hp, D3D12_HEAP_FLAG_NONE, &rd,
                D3D12_RESOURCE_STATE_COPY_DEST, nullptr, IID_PPV_ARGS(&p->diagBuf)))) { return; }
        if (FAILED(p->dev->CreateCommandAllocator(D3D12_COMMAND_LIST_TYPE_DIRECT,
                                                  IID_PPV_ARGS(&p->diagAlloc)))) { return; }
        if (FAILED(p->dev->CreateCommandList(0, D3D12_COMMAND_LIST_TYPE_DIRECT,
                                             p->diagAlloc, nullptr,
                                             IID_PPV_ARGS(&p->diagList)))) { return; }
        (void)p->diagList->Close();
        if (FAILED(p->dev->CreateFence(0, D3D12_FENCE_FLAG_NONE,
                                       IID_PPV_ARGS(&p->diagFence)))) { return; }
        p->diagEv = CreateEventW(nullptr, FALSE, FALSE, nullptr);
    }
    if (p->diagBuf == nullptr || p->diagList == nullptr || p->diagAlloc == nullptr) { return; }
    (void)p->diagAlloc->Reset();
    if (FAILED(p->diagList->Reset(p->diagAlloc, nullptr))) { return; }
    // ★ 2026-12-12：单像素 `one()` 采样已移除（它写在 offset 0/512/1024，会覆盖下面的 real 块）
    const unsigned rs = p->lastRs & 3u;
    // ★ 2026-12-12 重写：干净偏移（每块 64x64 = 16KB，互不重叠）+ **画面中心**采样。
    //   旧版 real(0..16383) 与 cur.mv(8192) 重叠，读数被覆盖；采样点在上方静止区，
    //   导致 out0/out1/out2 "恒等" 的假结论。
    enum : UINT { OFF_REAL = 0x00000u, OFF_OUT0 = 0x04000u, OFF_OUT1 = 0x08000u,
                  OFF_OUT2 = 0x0C000u, OFF_PREV = 0x10000u, OFF_CMV = 0x14000u,
                  OFF_PMV = 0x18000u, OFF_CDP = 0x1C000u, OFF_PDP = 0x20000u };
    auto block = [&](ID3D12Resource* src, UINT off, DXGI_FORMAT fmt, const char* tag,
                     D3D12_RESOURCE_STATES from = D3D12_RESOURCE_STATE_COMMON) {
        if (src == nullptr) {
            std::printf("[diag3] %-8s = NULL\n", tag); std::fflush(stdout); return;
        }
        Bar(p->diagList, src, from, D3D12_RESOURCE_STATE_COPY_SOURCE);
        D3D12_TEXTURE_COPY_LOCATION sc{};
        sc.pResource = src; sc.Type = D3D12_TEXTURE_COPY_TYPE_SUBRESOURCE_INDEX; sc.SubresourceIndex = 0;
        D3D12_TEXTURE_COPY_LOCATION dc{};
        dc.pResource = p->diagBuf; dc.Type = D3D12_TEXTURE_COPY_TYPE_PLACED_FOOTPRINT;
        dc.PlacedFootprint.Offset = off;
        dc.PlacedFootprint.Footprint.Format = fmt;
        dc.PlacedFootprint.Footprint.Width = 64;
        dc.PlacedFootprint.Footprint.Height = 64;
        dc.PlacedFootprint.Footprint.Depth = 1;
        dc.PlacedFootprint.Footprint.RowPitch = 256;
        // ★★ 2026-12-14：采样框必须按**该资源自己的尺寸**取中心。
        //   原来写死 presenter 输出尺寸（4K），而 MV/Depth 本地纹理是码流几何
        //   （1267x712）⇒ 越界拷贝 ⇒ [diag3] cur.mv 永远 0（假阴性，误导排查）。
        const D3D12_RESOURCE_DESC rd = src->GetDesc();
        const UINT rw = static_cast<UINT>(rd.Width);
        const UINT rh = static_cast<UINT>(rd.Height);
        const UINT bx = (rw > 64u) ? (rw / 2u - 32u) : 0u;
        const UINT by = (rh > 64u) ? (rh / 2u - 32u) : 0u;
        const D3D12_BOX box{ bx, by, 0, bx + 64u, by + 64u, 1 };
        p->diagList->CopyTextureRegion(&dc, 0, 0, 0, &sc, &box);
        Bar(p->diagList, src, D3D12_RESOURCE_STATE_COPY_SOURCE, from);
        (void)tag;
    };
    block(p->realTex[rs],            OFF_REAL, DXGI_FORMAT_R10G10B10A2_UNORM, "real");
    block(p->realTex[(rs + 3u) & 3u], OFF_PREV, DXGI_FORMAT_R10G10B10A2_UNORM, "prevreal");
    block(p->outs[rs & 1u].size() > 0u ? p->outs[rs & 1u][0] : nullptr, OFF_OUT0,
          DXGI_FORMAT_R10G10B10A2_UNORM, "out0", D3D12_RESOURCE_STATE_UNORDERED_ACCESS);
    block(p->outs[rs & 1u].size() > 1u ? p->outs[rs & 1u][1] : nullptr, OFF_OUT1,
          DXGI_FORMAT_R10G10B10A2_UNORM, "out1", D3D12_RESOURCE_STATE_UNORDERED_ACCESS);
    block(p->outs[rs & 1u].size() > 2u ? p->outs[rs & 1u][2] : nullptr, OFF_OUT2,
          DXGI_FORMAT_R10G10B10A2_UNORM, "out2", D3D12_RESOURCE_STATE_UNORDERED_ACCESS);
    block(p->lastMv,        OFF_CMV, DXGI_FORMAT_R16G16_FLOAT, "cur.mv");
    block(p->lastMvPrev,    OFF_PMV, DXGI_FORMAT_R16G16_FLOAT, "prev.mv");
    block(p->lastDepth,     OFF_CDP, DXGI_FORMAT_R32_FLOAT,    "cur.dp");
    block(p->lastDepthPrev, OFF_PDP, DXGI_FORMAT_R32_FLOAT,    "prev.dp");
    // ★ 解析 Execute 的 TIMESTAMP 查询（在 diag 列表里解析：它在本批之后提交，
    //   同一 queue ⇒ 顺序保证；只读最近一次写入的那一对）
    if (p->gqHeap != nullptr && p->gqBuf != nullptr) {
        p->diagList->ResolveQueryData(p->gqHeap, D3D12_QUERY_TYPE_TIMESTAMP, 0u, 2u, p->gqBuf, 0u);
    }
    (void)p->diagList->Close();
    ID3D12CommandList* ls[1] = { p->diagList };
    p->queue->ExecuteCommandLists(1, ls);
    // ★ 每次复查用新的 fence 值（原来恒为 1 ⇒ 第二次起等不到、读到旧数据）
    static uint64_t diagFenceVal = 0;
    const uint64_t fv = ++diagFenceVal;
    (void)p->queue->Signal(p->diagFence, fv);
    if (p->diagEv != nullptr && p->diagFence->GetCompletedValue() < fv) {
        (void)p->diagFence->SetEventOnCompletion(fv, p->diagEv);
        (void)WaitForSingleObject(p->diagEv, 1000);
    }
    void* mp = nullptr;
    if (SUCCEEDED(p->diagBuf->Map(0, nullptr, &mp)) && mp != nullptr) {
        auto at = [&](UINT off) {
            return reinterpret_cast<const uint32_t*>(
                reinterpret_cast<const unsigned char*>(mp) + off);
        };
        struct Blk { UINT off; const char* name; };
        const Blk blks[9] = { { OFF_REAL, "real" }, { OFF_PREV, "prevreal" },
                              { OFF_OUT0, "out0" }, { OFF_OUT1, "out1" }, { OFF_OUT2, "out2" },
                              { OFF_CMV, "cur.mv" }, { OFF_PMV, "prev.mv" },
                              { OFF_CDP, "cur.dp" }, { OFF_PDP, "prev.dp" } };
        for (int bi = 0; bi < 9; ++bi) {
            const uint32_t* b2 = at(blks[bi].off);
            uint32_t nz = 0u, mx = 0u;
            for (uint32_t k2 = 0u; k2 < 64u * 64u; ++k2) {
                const uint32_t v = b2[k2];
                if (v != 0u) { ++nz; }
                const int32_t hi = static_cast<int32_t>(v >> 16);
                const uint32_t a2 = static_cast<uint32_t>(hi < 0 ? -hi : hi);
                if (a2 > mx) { mx = a2; }
            }
            std::printf("[diag3] %-8s nonzero=%u/4096 maxabs=%u\n", blks[bi].name, nz, mx);
        }
        // ★ 4x 判定：三张插值帧两两比较（平均绝对差 + 明显不同的像素数）
        auto cmp2 = [&](const uint32_t* a, const uint32_t* b, double* mad, uint32_t* big) {
            uint64_t acc = 0; uint32_t n2 = 0, bg = 0;
            for (uint32_t q2 = 0; q2 < 64u * 64u; ++q2) {
                const int32_t r1 = int32_t(a[q2] & 1023u), g1 = int32_t((a[q2] >> 10) & 1023u);
                const int32_t r2 = int32_t(b[q2] & 1023u), g2 = int32_t((b[q2] >> 10) & 1023u);
                const int32_t dr = r1 - r2, dg = g1 - g2;
                acc += static_cast<uint64_t>(std::abs(dr) + std::abs(dg));
                if (std::abs(dr) > 8 || std::abs(dg) > 8) { ++bg; }
                n2 += 2u;
            }
            *mad = n2 ? static_cast<double>(acc) / static_cast<double>(n2) : 0.0;
            *big = bg;
        };
        const uint32_t* pr = at(OFF_REAL);
        const uint32_t* pv = at(OFF_PREV);
        const uint32_t* p0 = at(OFF_OUT0);
        const uint32_t* p1 = at(OFF_OUT1);
        const uint32_t* p2 = at(OFF_OUT2);
        double m_r0, m_01, m_12, m_2r, m_pr, m_0r;
        uint32_t b_r0, b_01, b_12, b_2r, b_pr, b0r;
        cmp2(pr, p0, &m_r0, &b_r0);
        cmp2(p0, p1, &m_01, &b_01);
        cmp2(p1, p2, &m_12, &b_12);
        cmp2(p2, pr, &m_2r, &b_2r);
        cmp2(pv, pr, &m_pr, &b_pr);
        cmp2(p0, p0, &m_0r, &b0r);
        std::printf("[diag3] 4X-CHECK@center: mad real-out0=%.1f(%u) out0-out1=%.1f(%u)"
                    " out1-out2=%.1f(%u) out2-real=%.1f(%u) | prev-real=%.1f(%u)\n",
                    m_r0, b_r0, m_01, b_01, m_12, b_12, m_2r, b_2r, m_pr, b_pr);
        // 结论：三帧两两都"明显不同"才算真 4x（阈值 mad>2 或 明显像素>50）
        const bool d01 = (m_01 > 2.0 || b_01 > 50u);
        const bool d12 = (m_12 > 2.0 || b_12 > 50u);
        const bool d0r = (m_r0 > 2.0 || b_r0 > 50u);
        std::printf("[diag3] 4X-VERDICT: %s (out0!=out1:%d out1!=out2:%d out0!=real:%d)\n",
                    (d01 && d12 && d0r) ? "TRUE-4X" : "NOT-4X",
                    d01 ? 1 : 0, d12 ? 1 : 0, d0r ? 1 : 0);
        std::fflush(stdout);
        p->diagBuf->Unmap(0, nullptr);
    }
    // ★ GPU：XeFG Execute 的实测耗时（补帧卡上）
    if (p->gqBuf != nullptr && p->gqFreq != 0u) {
        void* gq = nullptr;
        if (SUCCEEDED(p->gqBuf->Map(0, nullptr, &gq)) && gq != nullptr) {
            const uint64_t* ts = static_cast<const uint64_t*>(gq);
            if (ts[1] > ts[0]) {
                p->gqExecMs = static_cast<double>(ts[1] - ts[0]) * 1000.0 /
                              static_cast<double>(p->gqFreq);
                ++p->gqSamples;
            }
            p->gqBuf->Unmap(0, nullptr);
            // ★ 48/49：加 [ms] 前缀 + 每批插值张数（`interp`）—— 与 bench 的 `k/interp` 对照用。
            //   生产端 exec 与 bench 差 2× 时，第一件事就是核对这里的 interp。
            std::printf("[%llu][own] gpu: exec=%.2fms (k=%u interp=%u n=%llu)\n",
                        static_cast<unsigned long long>(GetTickCount64()),
                        p->gqExecMs, p->k,
                        static_cast<unsigned>(p->lastExec.interpolatedFrames),
                        static_cast<unsigned long long>(p->gqSamples));
            std::fflush(stdout);
        }
    }
}

void own_presenter_set_diag_mv(OwnPresenter* p, const void* const* texs, unsigned n) {
    if (p == nullptr || texs == nullptr) { return; }
    for (unsigned i = 0; i < 4u && i < n; ++i) {
        p->diagMv[i] = const_cast<ID3D12Resource*>(static_cast<const ID3D12Resource*>(texs[i]));
    }
}

// ----------------------------------------------------------------------------
//  ★ 2026-12-19（画面对比工具）：1X/real-only 时把**实际呈现的真帧源**（realTex）读回并存 BMP。
//    环境变量：MGPU_DUMP_1X_FRAMES=<n>（要 dump 的帧数，0=关；默认关）
//              MGPU_DUMP_1X_DIR=<目录>（默认当前目录）
//    文件名：mgpu_1x_0001.bmp ...（BGRA32 自下而上，R10G10B10A2 线性映射到 8bit）
//    用于 WGC vs stream、以及"是否显示了旧帧/撕裂"的肉眼对比。
// ----------------------------------------------------------------------------
namespace {
struct Dump1xState {
    bool     inited = false;
    int      remain = 0;
    uint64_t seq    = 0;
    ID3D12Resource* rb = nullptr;
    unsigned W = 0, H = 0;
    uint32_t rowPitch = 0;
    std::string dir;
};
Dump1xState g_dump1x{};

void dump1x_record(const OwnPresenter* p, ID3D12GraphicsCommandList* lst, ID3D12Resource* src) {
    if (p == nullptr || lst == nullptr || src == nullptr) { return; }
    if (!g_dump1x.inited) {
        g_dump1x.inited = true;
        if (const char* e = std::getenv("MGPU_DUMP_1X_FRAMES")) { g_dump1x.remain = std::atoi(e); }
        if (const char* d = std::getenv("MGPU_DUMP_1X_DIR")) { g_dump1x.dir = d; }
        if (g_dump1x.remain > 0) {
            std::printf("[own] 1X dump: frames=%d dir=%s\n", g_dump1x.remain,
                        g_dump1x.dir.empty() ? "." : g_dump1x.dir.c_str());
            std::fflush(stdout);
        }
    }
    if (g_dump1x.remain <= 0) { return; }
    if (g_dump1x.rb == nullptr) {
        const uint32_t pitch = ((p->W * 4u) + 255u) & ~255u;
        D3D12_HEAP_PROPERTIES hp{}; hp.Type = D3D12_HEAP_TYPE_READBACK;
        D3D12_RESOURCE_DESC rd{};
        rd.Dimension = D3D12_RESOURCE_DIMENSION_BUFFER;
        rd.Width = static_cast<UINT64>(pitch) * static_cast<UINT64>(p->H);
        rd.Height = 1; rd.DepthOrArraySize = 1; rd.MipLevels = 1;
        rd.Format = DXGI_FORMAT_UNKNOWN; rd.SampleDesc.Count = 1;
        rd.Layout = D3D12_TEXTURE_LAYOUT_ROW_MAJOR;
        if (FAILED(p->dev->CreateCommittedResource(&hp, D3D12_HEAP_FLAG_NONE, &rd,
                D3D12_RESOURCE_STATE_COPY_DEST, nullptr, IID_PPV_ARGS(&g_dump1x.rb))) ||
            g_dump1x.rb == nullptr) {
            std::printf("[own] 1X dump: readback alloc failed -> off\n");
            std::fflush(stdout);
            g_dump1x.remain = 0;
            return;
        }
        g_dump1x.W = p->W; g_dump1x.H = p->H; g_dump1x.rowPitch = pitch;
    }
    D3D12_TEXTURE_COPY_LOCATION s{};
    s.pResource = src;
    s.Type = D3D12_TEXTURE_COPY_TYPE_SUBRESOURCE_INDEX;
    s.SubresourceIndex = 0;
    D3D12_TEXTURE_COPY_LOCATION d{};
    d.pResource = g_dump1x.rb;
    d.Type = D3D12_TEXTURE_COPY_TYPE_PLACED_FOOTPRINT;
    d.PlacedFootprint.Offset = 0;
    d.PlacedFootprint.Footprint.Format = DXGI_FORMAT_R10G10B10A2_UNORM;
    d.PlacedFootprint.Footprint.Width = g_dump1x.W;
    d.PlacedFootprint.Footprint.Height = g_dump1x.H;
    d.PlacedFootprint.Footprint.Depth = 1;
    d.PlacedFootprint.Footprint.RowPitch = g_dump1x.rowPitch;
    lst->CopyTextureRegion(&d, 0, 0, 0, &s, nullptr);
}

void dump1x_finish(const OwnPresenter* p, uint64_t fv) {
    if (g_dump1x.remain <= 0 || g_dump1x.rb == nullptr) { return; }
    if (p->fence->GetCompletedValue() < fv) {
        (void)p->fence->SetEventOnCompletion(fv, p->ev);
        (void)WaitForSingleObject(p->ev, 500u);
    }
    if (p->fence->GetCompletedValue() < fv) { return; }
    void* ptr = nullptr;
    if (FAILED(g_dump1x.rb->Map(0, nullptr, &ptr)) || ptr == nullptr) { return; }
    char path[512];
    const char* dir = g_dump1x.dir.empty() ? "." : g_dump1x.dir.c_str();
    std::snprintf(path, sizeof(path), "%s\\mgpu_1x_%04llu.bmp", dir,
                  static_cast<unsigned long long>(++g_dump1x.seq));
    FILE* f = std::fopen(path, "wb");
    if (f != nullptr) {
        const uint32_t w = g_dump1x.W, h = g_dump1x.H;
        const uint32_t img_bytes = w * h * 4u;
        uint8_t hdr[54]{};
        hdr[0] = 'B'; hdr[1] = 'M';
        const uint32_t fsz = 54u + img_bytes;
        std::memcpy(hdr + 2, &fsz, 4);
        const uint32_t off = 54u; std::memcpy(hdr + 10, &off, 4);
        const uint32_t bi = 40u; std::memcpy(hdr + 14, &bi, 4);
        std::memcpy(hdr + 18, &w, 4); std::memcpy(hdr + 22, &h, 4);
        const uint16_t planes = 1u, bpp = 32u;
        std::memcpy(hdr + 26, &planes, 2); std::memcpy(hdr + 28, &bpp, 2);
        std::fwrite(hdr, 1, 54, f);
        const uint8_t* base = static_cast<const uint8_t*>(ptr);
        std::vector<uint8_t> row(static_cast<size_t>(w) * 4u);
        for (uint32_t y = 0; y < h; ++y) {        // BMP 自下而上
            const uint32_t sy = h - 1u - y;
            const uint32_t* sp = reinterpret_cast<const uint32_t*>(base + static_cast<size_t>(sy) * g_dump1x.rowPitch);
            uint8_t* dp = row.data();
            for (uint32_t x = 0; x < w; ++x) {
                const uint32_t v = sp[x];
                const uint32_t r10 = v & 0x3FFu, g10 = (v >> 10) & 0x3FFu, b10 = (v >> 20) & 0x3FFu;
                dp[x * 4u + 0u] = static_cast<uint8_t>((b10 * 255u + 511u) / 1023u);
                dp[x * 4u + 1u] = static_cast<uint8_t>((g10 * 255u + 511u) / 1023u);
                dp[x * 4u + 2u] = static_cast<uint8_t>((r10 * 255u + 511u) / 1023u);
                dp[x * 4u + 3u] = 0xFFu;
            }
            std::fwrite(dp, 1, row.size(), f);
        }
        std::fclose(f);
        std::printf("[own] 1X dump: %s (real-only #%llu)\n", path,
                    static_cast<unsigned long long>(g_dump1x.seq));
        std::fflush(stdout);
    }
    g_dump1x.rb->Unmap(0, nullptr);
    --g_dump1x.remain;
}
}  // namespace

bool own_presenter_present(OwnPresenter* p, IDXGISwapChain* chain,
                           ID3D12Resource* const* bb, unsigned bufs, unsigned realIdx,
                           bool allow_tearing) {
    p->lastRealIdx = realIdx & 3u;      // 本批的 real（按批传入）
    if (p == nullptr || chain == nullptr || bb == nullptr || p->sw3 == nullptr ||
        p->alloc[0] == nullptr || p->list[0] == nullptr || p->fence == nullptr) {
        return false;
    }
    (void)allow_tearing;
    // ★ 1X（realOnly）：只呈现真实帧 —— k 临时降为 1，不再拷/呈 k-1 张生成帧。
    // ★ 2026-12-15：按本批 parity 取 Execute 时的 k（动态 k 改档不会跨批串扰）。
    const unsigned ke = p->kExec[p->lastRealIdx & 1u];
    const unsigned k = p->realOnly ? 1u : (ke >= 2u ? ke : p->k);
    const unsigned interp = (k > 0u) ? (k - 1u) : 0u;

    // ★★ 2026-12-13（B：**批次级限速**，`MGPU_BATCH_CAP`，默认开）
    //   为什么放在批次而不是单帧：同一批的 k 帧必须**一次提交**（逐帧卡 1/C 会退化成
    //   2.5 批/秒，已实测）。这里只限制**批间隔** = k × (1/C)，于是批率 ≤ C/k，
    //   与 session 相位 / `presentSync` **无关** ⇒ 冷启动/掉线窗口里的
    //   "0 → 170 → 0" 突发被掐掉（那正是 stall→burst→TDR 的入口）。
    //   迟到只**重置锚点**、绝不追补，避免形成第二次突发。
    {
        static int64_t  s_cap_next = 0;
        static uint64_t s_cap_late = 0;
        static uint64_t s_cap_waits = 0;
        const char* e = std::getenv("MGPU_BATCH_CAP");
        const bool on = (e == nullptr) || (e[0] != '0');
        // ★★ 2026-12-13（**两个限速器互相踩**）：`Present(sync=1)` 形态下已经有了
        //   「逐 present 下限」（相邻 Present ≥ 1/C，见下面 floor 段），它本身就等价于
        //   「批率 ≤ C/k」，再从批首额外等 k×1/C 就是**双重限速**：
        //     批总周期 = cap(33.3ms) + 批内摊开(25.8ms) ≈ 59ms ⇒ 实测批率只有 26/s
        //   （period=38.9ms，`other` 里被 cap 吃掉 7ms）。
        //   ⇒ sync=1 时交给 floor 独管；cap 只在 sync=0（没有 floor）时兜底。
        if (on && p->presentSync == 0u && p->perNs > 0 && k > 0u) {
            const int64_t interval = p->perNs * static_cast<int64_t>(k);
            LARGE_INTEGER fq{}, nw{};
            QueryPerformanceFrequency(&fq);
            QueryPerformanceCounter(&nw);
            if (fq.QuadPart > 0) {
                const double to_ns = 1e9 / static_cast<double>(fq.QuadPart);
                const int64_t nowNs =
                    static_cast<int64_t>(static_cast<double>(nw.QuadPart) * to_ns);
                if (s_cap_next == 0) { s_cap_next = nowNs + interval; }
                if (nowNs < s_cap_next) {
                    const int64_t d = s_cap_next - nowNs;
                    ++p->capWaitN;
                    p->capWaitMs += static_cast<double>(d) / 1e6;
                    if (d > 1500000) { Sleep(static_cast<DWORD>((d / 1000000) - 1)); }
                    for (;;) {
                        LARGE_INTEGER t{}; QueryPerformanceCounter(&t);
                        const int64_t n2 =
                            static_cast<int64_t>(static_cast<double>(t.QuadPart) * to_ns);
                        if (n2 >= s_cap_next) { break; }
                        YieldProcessor();
                    }
                    s_cap_next += interval;
                    ++s_cap_waits;
                } else {
                    s_cap_next = nowNs + interval;
                    ++s_cap_late;
                }
                if (((s_cap_waits + s_cap_late) % 240ull) == 0ull) {
                    std::printf("[own] batch-cap: interval=%.2fms waits=%llu late=%llu\n",
                                static_cast<double>(interval) / 1e6,
                                static_cast<unsigned long long>(s_cap_waits),
                                static_cast<unsigned long long>(s_cap_late));
                    std::fflush(stdout);
                }
            }
        }
    }

    // ★ 顺序 = real, gen1..gen(k-1)（与 FSR3/FSR3-framegen 一致）。
    //   第 0 帧就是当前后缓冲里的内容（颜色桥刚写进去的 real），直接 Present。
    //   之后每帧：取**当前**后缓冲 → copy 一张 gen → Present。绝不预填/预转换非当前缓冲
    //   （flip 模型禁止，否则 Close 直接 E_INVALIDARG —— 2026-12-11 真机已证）。
    // ★ 定相只在**逐帧**里做（见循环内）：批首再做一次会重复等，实测多占一个 vblank。

    // ★ 2026-12-12 黑帧保护：本批 Execute 失败时不要呈现未写入的 outs（那就是黑帧），
    //   该批全部显示真帧（丢插值但不黑）。
    const bool gen_ok = (p->lastResult == 0);
    for (unsigned i = 0; i < k; ++i) {
        const bool is_real = (i >= interp) || !gen_ok;
        ID3D12Resource* src = is_real ? p->realTex[p->lastRealIdx & 3u]
                                      : p->outs[p->lastRealIdx & 1u][i];
        if (src == nullptr) { return false; }
        const unsigned idx = p->sw3->GetCurrentBackBufferIndex();
        if (idx >= bufs || bb[idx] == nullptr) { return false; }

        // ★ 3 深环：只等"本槽 3 帧前"的那次提交（此时通常早已完成），不把 Execute 的
        //   GPU 时间串进等待里（单 allocator 时每批会多 3~7ms）。
        const unsigned r = p->ring++ % 8u;
        LARGE_INTEGER rw0{}; QueryPerformanceCounter(&rw0);
        const bool need_ring_wait = (p->slotFv[r] > 0 && p->fence->GetCompletedValue() < p->slotFv[r]);
        if (need_ring_wait) {
            (void)p->fence->SetEventOnCompletion(p->slotFv[r], p->ev);
            (void)WaitForSingleObject(p->ev, 1000u);
        }
        {
            LARGE_INTEGER rw1{}, rqf{}; QueryPerformanceCounter(&rw1);
            QueryPerformanceFrequency(&rqf);
            if (need_ring_wait && rqf.QuadPart > 0) {
                const double ms = static_cast<double>(rw1.QuadPart - rw0.QuadPart) * 1000.0 /
                                  static_cast<double>(rqf.QuadPart);
                p->sumRingWaitMs += ms;
                if (ms > p->maxRingWaitMs) { p->maxRingWaitMs = ms; }
            }
            ++p->nRingWait;
        }
        ID3D12CommandAllocator* const alc = p->alloc[r];
        ID3D12GraphicsCommandList* const lst = p->list[r];
        (void)alc->Reset();
        (void)lst->Reset(alc, nullptr);
        Bar(lst, bb[idx], D3D12_RESOURCE_STATE_PRESENT, D3D12_RESOURCE_STATE_COPY_DEST);
        if (is_real) {
            // ★ L4：COPY 队列模式下一律 COMMON（不记录迁移）
            if (!p->commonScratch) {
                Bar(lst, src, D3D12_RESOURCE_STATE_NON_PIXEL_SHADER_RESOURCE,
                    D3D12_RESOURCE_STATE_COPY_SOURCE);
            }
        } else {
            Bar(lst, src, D3D12_RESOURCE_STATE_UNORDERED_ACCESS,
                D3D12_RESOURCE_STATE_COPY_SOURCE);
        }
        CopyFull(lst, src, bb[idx], p->W, p->H);
        const bool dump_this = (is_real && p->realOnly);
        if (dump_this) { dump1x_record(p, lst, src); }
        Bar(lst, bb[idx], D3D12_RESOURCE_STATE_COPY_DEST, D3D12_RESOURCE_STATE_PRESENT);
        if (is_real) {
            // ★ scratch 用完回 COMMON：record（worker）下次用它时声明的就是 COMMON → COPY_DST。
            if (!p->commonScratch) {
                Bar(lst, src, D3D12_RESOURCE_STATE_COPY_SOURCE,
                    D3D12_RESOURCE_STATE_COMMON);
            }
        } else {
            Bar(lst, src, D3D12_RESOURCE_STATE_COPY_SOURCE,
                D3D12_RESOURCE_STATE_UNORDERED_ACCESS);
        }
        const HRESULT hc = lst->Close();
        if (FAILED(hc)) {
            std::printf("[own] frame list Close hr=0x%08lX\n", static_cast<unsigned long>(hc));
            std::fflush(stdout);
            return false;
        }
        ID3D12CommandList* ls[1] = { lst };
        p->queue->ExecuteCommandLists(1, ls);
        ++p->fv;
        (void)p->queue->Signal(p->fence, p->fv);
        p->slotFv[r] = p->fv;

        // ★★ 逐帧定相（2026-12-11 v2）：三个机制一起上
        //   1) 每帧用**真实翻转**重锚：网格跟面板走，消除“名义 1/120 与实际周期”的累积漂移；
        //   2) 周期自适应：用 SyncRefreshCount/SyncQPCTime 差分估计，EMA 平滑；
        //   3) 迟到整格跳过（不传染）：已经过了目标 vblank 就直接跳到下一格。
        // ★ lock_frame 形态（MGPU_OWN_PRESENT_SYNC=0）：**整段跳过**。
        //   那边是 Present(0,0) + maxlat=1 + 小 buffers，由面板深度 1 自己节流，
        //   软件定相只会把提交压到 vblank 前 0.6ms，反而让 copy 没时间落地（41 §3 的 H1/H3）。
        // ★ 2026-12-11（MGPU_OWN_PACE=0）：供给被限帧器钉成 30.000 时同样要跳过 ——
        //   两套同频率、不同相位的网格只会互相抢格（真机：skips=361 ⇒ present 37.9~40.6ms）。
        if (p->presentSync != 0u && !p->paceOff) {
            LARGE_INTEGER fq{}, nw{};
            QueryPerformanceFrequency(&fq);
            QueryPerformanceCounter(&nw);
            if (fq.QuadPart > 0) {
                const double to_ns = 1e9 / static_cast<double>(fq.QuadPart);
                const int64_t nowNs = static_cast<int64_t>(static_cast<double>(nw.QuadPart) * to_ns);
                // ★ 2026-12-12：**单调网格 + 慢速相位矫正**（不再每帧用滞后的 flipNs 硬重锚）。
                //   旧实现 `nextVb = flipNs + per` + `while(now>nextVb) += per` 会在每次迟到时
                //   把整批推成 5~6 个 vblank（真机 `present p95=42~51ms`、`pdx 108~112`），
                //   而"只要稳 120Hz 画面就正常"⇒ 唯一要做的就是**永不滑格**。
                if (p->nextVbNs == 0) { p->nextVbNs = nowNs + p->perNs; }
                // 周期自适应（仍用真实翻转差分，只调 perNs，不动相位）
                DXGI_FRAME_STATISTICS fs{};
                int64_t flipNs = 0;
                uint32_t rcNow = 0;
                if (SUCCEEDED(chain->GetFrameStatistics(&fs)) && fs.SyncQPCTime.QuadPart != 0) {
                    flipNs = static_cast<int64_t>(static_cast<double>(fs.SyncQPCTime.QuadPart) * to_ns);
                    rcNow = fs.SyncRefreshCount;
                    if (p->lastFlipNs > 0 && rcNow > p->lastFlipCount) {
                        const double d = static_cast<double>(flipNs - p->lastFlipNs) /
                                         static_cast<double>(rcNow - p->lastFlipCount);
                        if (d > 7.0e6 && d < 9.5e6) {
                            p->perNs = static_cast<int64_t>(0.95 * static_cast<double>(p->perNs) + 0.05 * d);
                        }
                    }
                    p->lastFlipNs = flipNs; p->lastFlipCount = rcNow;
                }
                // 慢速矫正：只把网格往面板相位上拉，单次 ≤0.1ms，绝不重锚
                if (flipNs > 0) {
                    int64_t err = (p->nextVbNs - flipNs) % p->perNs;
                    if (err < 0) { err += p->perNs; }
                    if (err > p->perNs / 2) { err -= p->perNs; }
                    int64_t corr = err / 32;
                    if (corr >  100000) { corr =  100000; }
                    if (corr < -100000) { corr = -100000; }
                    p->nextVbNs -= corr;
                    p->lastCorr = corr;
                }
                // 推进到"下一个网格点"；迟到只推 1 格（不追赶、不跳格）
                if (nowNs >= p->nextVbNs) {
                    ++p->paceSkips;
                    p->nextVbNs += p->perNs;
                    if (nowNs >= p->nextVbNs) { p->nextVbNs = nowNs + p->perNs; ++p->paceLate2; }
                }
                const int64_t wt = p->nextVbNs - p->leadNs;
                if (wt > nowNs + 70000) {
                    ++p->paceWaits;
                    const int64_t ms = (wt - nowNs) / 1000000 - 1;
                    if (ms > 0) { Sleep(static_cast<DWORD>(ms)); }
                    for (;;) {
                        LARGE_INTEGER t{};
                        QueryPerformanceCounter(&t);
                        if (static_cast<int64_t>(static_cast<double>(t.QuadPart) * to_ns) >= wt) { break; }
                        YieldProcessor();
                    }
                }
            }
        }

        // 诊断：每 120 帧打一次定相器状态（周期/跳过/等待）
        if (p->fv > 0 && (p->fv % 120ull) == 0ull) {
            std::printf("[own] pacer: per=%.3fms skips=%llu waits=%llu | floor w/l=%llu/%llu | "
                        "ringWait avg=%.2fms max=%.2fms n=%llu | capW=%.2fms/%.0f floorW=%.2fms/%.0f\n",
                        static_cast<double>(p->perNs) / 1e6,
                        static_cast<unsigned long long>(p->paceSkips),
                        static_cast<unsigned long long>(p->paceWaits),
                        static_cast<unsigned long long>(p->frameFloorWaits),
                        static_cast<unsigned long long>(p->frameFloorLate),
                        (p->nRingWait > 0 ? p->sumRingWaitMs / static_cast<double>(p->nRingWait) : 0.0),
                        p->maxRingWaitMs,
                        static_cast<unsigned long long>(p->nRingWait),
                        (p->capWaitN > 0) ? p->capWaitMs / static_cast<double>(p->capWaitN) : 0.0,
                        static_cast<double>(p->capWaitN),
                        (p->floorWaitN > 0) ? p->floorWaitMs / static_cast<double>(p->floorWaitN) : 0.0,
                        static_cast<double>(p->floorWaitN));
            p->sumRingWaitMs = 0.0; p->maxRingWaitMs = 0.0; p->nRingWait = 0;
            std::fflush(stdout);
        }

        const int64_t rateCapNs = [] (const void* pv) -> int64_t {
            const char* e = std::getenv("MGPU_OWN_RATE_CAP");
            // ★ 默认关：实测“逐 present 卡 1/C”会把批次拉到 2/s（同批 k 帧本该一次提交），
            //   待改成“按批次”上限后再启用。
            const bool on = (e != nullptr) && (e[0] == '1');
            if (!on) { return 0; }
            return static_cast<const OwnPresenter*>(pv)->perNs;   // 1/C
        }(p);

        // ★★ 2026-12-13（**0→170→0 的过冲**）：会话相位/网格无关的硬上限。
        //   迟到了就**重置网格**（绝不追补），所以不会造成第二次突发。
        if (rateCapNs > 0) {
            LARGE_INTEGER fq2{}, nw2{};
            QueryPerformanceFrequency(&fq2);
            QueryPerformanceCounter(&nw2);
            if (fq2.QuadPart > 0) {
                const double to_ns2 = 1e9 / static_cast<double>(fq2.QuadPart);
                const int64_t now2 = static_cast<int64_t>(static_cast<double>(nw2.QuadPart) * to_ns2);
                if (p->capNextNs == 0) { p->capNextNs = now2 + rateCapNs; }
                if (now2 < p->capNextNs) {
                    const int64_t d = p->capNextNs - now2;
                    if (d > 1500000) { Sleep(static_cast<DWORD>((d / 1000000) - 1)); }
                    for (;;) {
                        LARGE_INTEGER t2{}; QueryPerformanceCounter(&t2);
                        const int64_t n2 = static_cast<int64_t>(static_cast<double>(t2.QuadPart) * to_ns2);
                        if (n2 >= p->capNextNs) { break; }
                        YieldProcessor();
                    }
                    p->capNextNs += rateCapNs;
                } else {
                    p->capNextNs = now2 + rateCapNs;
                    ++p->capLate;
                }
            }
        }
        // ★★ 2026-12-13（**0→200→0 卡顿的真实机制 + 修复**）
        //   实测证据（本地复现台 k=4、C=120，1 Hz 分段计时）：
        //     启动第 2~4 秒：period=39~45ms 但 **present=2.4~2.7ms**
        //        ⇒ 一批 4 帧在 2.5ms 内全部 Present ⇒ 瞬时 4/0.0025 ≈ 1600fps
        //          （RTSS 采样到 200+），随后 33ms 一次都不刷（RTSS 读到 0）＝ 卡顿；
        //     稳态：present=27.5ms ⇒ 4 帧被 Present 的 maxlat/等待自然摊开 ＝ 正常。
        //   ⇒ **卡顿的根因是"批内 burst"，不是批率太高**；batch-cap 只管批间隔，
        //     永远挡不住它：上游批间隔 39ms > cap 33.3ms 时每批都走 "late 放行"，
        //     日志实证 late 只在最初 75 批增长（waits=165/late=75 后 late 冻结）。
        //   ⇒ 这里补一条与相位 / presentSync / paceOff **全都无关**的逐 present 下限：
        //     任意相邻两次 Present 至少间隔 1/C（= 面板一个 vblank）。
        //     迟到时把锚点重锚到 now（**绝不追补**），所以不会二次突发；
        //     稳态时 Present 自身已经等了更久，这条几乎不触发（wait≈0）。
        //   为什么不是"逐 present 卡 1/C 会把批率压到 2/s"：那个失败实现把**批首**也卡了
        //   且锚点跨批累积；这里只约束**相邻 present 间隔**，批首用上一批末帧作锚，
        //   批总时长 ≈ (k-1)×1/C = 25ms < cap 33.3ms ⇒ 批率仍是 30/s。
        {
            static const bool floor_on = [] {
                const char* e = std::getenv("MGPU_FRAME_FLOOR");
                return (e == nullptr) || (e[0] != '0');
            }();
            static int64_t s_last_pres_ns = 0;
            // ★★ 2026-12-13（**重要**）：floor 只在 `Present(sync=1)` 形态下启用。
            //   实测（复现台）：`MGPU_OWN_PRESENT_SYNC=0` + floor ⇒ 主线程在 25.7ms 里
            //   Sleep/spin，**不抽干 WGC** ⇒ 帧池溢出 ⇒ `ring_starve` 每毫秒涨数千、
            //   批率掉到 1–4/s（`other.idle` 2.5s）。而 `sync=0` 下 Present(0,0) 不阻塞，
            //   burst 的根因就在那里 —— 正确做法是把 sync 设回 1，不是靠软件睡。
            static bool s_warned = false;
            if (floor_on && p->presentSync == 0u && !s_warned) {
                s_warned = true;
                std::printf("[own] WARN: presentSync=0 -> frame-floor disabled "
                            "(它会饿死 WGC)；burst/0-200-0 请改用 MGPU_OWN_PRESENT_SYNC=1\n");
                std::fflush(stdout);
            }
            if (floor_on && p->presentSync != 0u && p->perNs > 0) {
                LARGE_INTEGER fq3{}, nw3{};
                QueryPerformanceFrequency(&fq3);
                QueryPerformanceCounter(&nw3);
                if (fq3.QuadPart > 0) {
                    const double to_ns3 = 1e9 / static_cast<double>(fq3.QuadPart);
                    const int64_t now3 =
                        static_cast<int64_t>(static_cast<double>(nw3.QuadPart) * to_ns3);
                    if (s_last_pres_ns == 0) { s_last_pres_ns = now3; }
                    const int64_t due = s_last_pres_ns + p->perNs;
                    if (now3 < due) {
                        const int64_t d = due - now3;
                        ++p->floorWaitN;
                        p->floorWaitMs += static_cast<double>(d) / 1e6;
                        // ★ 2026-12-13：floor 的自旋会**抢占 worker 的 CPU**（PF_THREAD 下主线程
                        //   submit 实测要等 19.4ms，而 worker 只需 9.3ms）。
                        //   `MGPU_FLOOR_SLEEP=1` 时提前 Sleep 让出 CPU（精度损失 <1ms）。
                        static const DWORD s_spin_thr_us = [] {
                            const char* e = std::getenv("MGPU_FLOOR_SLEEP");
                            return (e != nullptr && e[0] == '1') ? 800u : 1500u;
                        }();
                        if (d > static_cast<int64_t>(s_spin_thr_us) * 1000) {
                            Sleep(static_cast<DWORD>((d / 1000000) - 1));
                        }
                        for (;;) {
                            LARGE_INTEGER t3{}; QueryPerformanceCounter(&t3);
                            const int64_t n3 =
                                static_cast<int64_t>(static_cast<double>(t3.QuadPart) * to_ns3);
                            if (n3 >= due) { break; }
                            YieldProcessor();
                        }
                        ++p->frameFloorWaits;
                        s_last_pres_ns = due;
                    } else {
                        ++p->frameFloorLate;
                        s_last_pres_ns = now3;      // 迟到：重锚到 now，绝不追补
                    }
                }
            }
        }

        const HRESULT hr = chain->Present(p->presentSync, 0u);
        if (FAILED(hr)) {
            std::printf("[own] Present[%u/%u] hr=0x%08lX\n", i + 1u, k,
                        static_cast<unsigned long>(hr));
            std::fflush(stdout);
            return false;
        }
        if (dump_this) { dump1x_finish(p, p->fv); }
    }
    {
        static const bool diag_on = [] {
            const char* e = std::getenv("MGPU_OWN_DIAG");
            return (e != nullptr) && (e[0] == '1');
        }();
        // ★ 必须等到 Execute 真的跑过（首批 havePrev=false 会跳过）
        // ★ 2026-12-12：改成**周期性**（每 240 批 ≈ 8s），否则一旦第一次采样落在
        //   加载画面/菜单上，之后所有读数都是过期的（真机踩过）。
        static uint64_t diag_n = 0ull;
        // ★ 只在 Execute 成功的批采样：失败批的 outs 是旧内容，会让判定失真
        if (diag_on && p->lastMv != nullptr && p->lastResult == 0 &&
            (++diag_n % 240ull) == 120ull) {
            DiagReadback(p);
        }
    }
    return true;
}


// ★★ 2026-12-13（exp/thread-model-v2 第 1 步）：**单帧呈现**（呈现线程专用）。
//   与 own_presenter_present 的批内单帧逻辑一致（ring wait / 状态转移 / CopyFull /
//   Execute / Signal / Present(1,0)），但**不含**批级节奏（batch cap / 逐帧定相 / floor）——
//   节奏改由调用方按 vblank 控制。present_batch 的行为不受影响。
bool own_presenter_present_frame(OwnPresenter* p, IDXGISwapChain* chain,
                                 ID3D12Resource* const* bb, unsigned bufs,
                                 ID3D12Resource* src, bool is_real, bool allow_tearing) {
    if (p == nullptr || chain == nullptr || bb == nullptr || src == nullptr ||
        p->sw3 == nullptr || p->alloc[0] == nullptr || p->list[0] == nullptr ||
        p->fence == nullptr) {
        return false;
    }
    (void)allow_tearing;
    const unsigned idx = p->sw3->GetCurrentBackBufferIndex();
    if (idx >= bufs || bb[idx] == nullptr) { return false; }
    const unsigned r = p->ring++ % 8u;
    if (p->slotFv[r] > 0 && p->fence->GetCompletedValue() < p->slotFv[r]) {
        (void)p->fence->SetEventOnCompletion(p->slotFv[r], p->ev);
        (void)WaitForSingleObject(p->ev, 1000u);
    }
    ID3D12CommandAllocator* const alc = p->alloc[r];
    ID3D12GraphicsCommandList* const lst = p->list[r];
    (void)alc->Reset();
    (void)lst->Reset(alc, nullptr);
    auto Bar2 = [&](ID3D12Resource* res, D3D12_RESOURCE_STATES a, D3D12_RESOURCE_STATES b2) {
        if (res == nullptr || a == b2) { return; }
        D3D12_RESOURCE_BARRIER t{};
        t.Type = D3D12_RESOURCE_BARRIER_TYPE_TRANSITION;
        t.Transition.pResource = res;
        t.Transition.Subresource = D3D12_RESOURCE_BARRIER_ALL_SUBRESOURCES;
        t.Transition.StateBefore = a;
        t.Transition.StateAfter  = b2;
        lst->ResourceBarrier(1, &t);
    };
    Bar2(bb[idx], D3D12_RESOURCE_STATE_PRESENT, D3D12_RESOURCE_STATE_COPY_DEST);
    if (is_real) {
        if (!p->commonScratch) {
            Bar2(src, D3D12_RESOURCE_STATE_NON_PIXEL_SHADER_RESOURCE,
                 D3D12_RESOURCE_STATE_COPY_SOURCE);
        }
    } else {
        Bar2(src, D3D12_RESOURCE_STATE_UNORDERED_ACCESS, D3D12_RESOURCE_STATE_COPY_SOURCE);
    }
    CopyFull(lst, src, bb[idx], p->W, p->H);
    Bar2(bb[idx], D3D12_RESOURCE_STATE_COPY_DEST, D3D12_RESOURCE_STATE_PRESENT);
    if (is_real) {
        if (!p->commonScratch) {
            Bar2(src, D3D12_RESOURCE_STATE_COPY_SOURCE, D3D12_RESOURCE_STATE_COMMON);
        }
    } else {
        Bar2(src, D3D12_RESOURCE_STATE_COPY_SOURCE, D3D12_RESOURCE_STATE_UNORDERED_ACCESS);
    }
    const HRESULT hc = lst->Close();
    if (FAILED(hc)) { return false; }
    ID3D12CommandList* ls[1] = { lst };
    p->queue->ExecuteCommandLists(1, ls);
    ++p->fv;
    (void)p->queue->Signal(p->fence, p->fv);
    p->slotFv[r] = p->fv;
    const HRESULT hr = chain->Present(1u, 0u);
    return SUCCEEDED(hr);
}

int      own_presenter_last_result(const OwnPresenter* p) { return p ? p->lastResult : -1; }
double   own_presenter_last_ms(const OwnPresenter* p)     { return p ? p->lastMs : 0.0; }
unsigned own_presenter_k(const OwnPresenter* p)           { return p ? p->k : 0u; }

// ★ 2026-12-15：自持呈现只有在 uiMode=AUTO(0)/BACKBUFFER_HUDLESS(4) 时才把 hudless
//   交给库（见 Execute 里的 uiComposition 判定）。其余模式（NONE=1 等）不看 hudless ⇒
//   宿主 prep 侧可跳过整条 HUDless 重建（真机实测 hud=2.0~5.5ms/批纯浪费）。
bool own_presenter_wants_hudless(const OwnPresenter* p) {
    return p != nullptr && (p->uiMode == 0u || p->uiMode == 4u);
}

// ★ 2026-12-15（动态 k）：只改下次 Execute/present 的插值张数（不重建 context/资源）。
//   容量在 create 时按 capInterp 分配（默认至少 3 张 = 支持 k≤4）；超出会被 clamp 到 cap。
bool own_presenter_set_k(OwnPresenter* p, unsigned k) {
    if (p == nullptr) { return false; }
    const unsigned cap_k = (p->capInterp >= 1u) ? (p->capInterp + 1u) : p->k;
    if (k < 2u) { k = 2u; }
    const bool clamped = (k > cap_k);
    if (clamped) { k = cap_k; }
    if (k != p->k) {
        std::printf("[own] set_k %u -> %u (interp=%u, cap_k=%u)\n",
                    p->k, k, k - 1u, cap_k);
        std::fflush(stdout);
        p->k = k;
    }
    return !clamped;
}

// ★★ 2026-12-14：1X 只呈现真实帧（低延迟）。只在状态真的变化时打一行日志。
void own_presenter_set_real_only(OwnPresenter* p, bool on) {
    if (p == nullptr || p->realOnly == on) { return; }
    p->realOnly = on;
    std::printf("[own] 1X present: %s (k %u -> %u)\n",
                on ? "REAL-ONLY (single present/frame)" : "FG batch",
                on ? p->k : 1u, on ? 1u : p->k);
    std::fflush(stdout);
}


void own_presenter_set_force_self_pair(OwnPresenter* p, bool on) {
    if (p != nullptr) { p->forceSelfPair = on; }
}

}  // namespace mgpu::host


#endif  // _WIN32

