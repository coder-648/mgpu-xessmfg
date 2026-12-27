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

#include <atomic>
#include <cstdio>
#include <cstdlib>
#include <cmath>
#include <cstring>
#include <filesystem>
#include <mutex>
#include <string>
#include <vector>

#include "mgpu/fg/xefg_internal_win.h"
#include "mgpu/fg/xefg_constants.h"
#include "mgpu/fg/xefg_unlock_win.h"
#include "mgpu/fg/xefg_scene_detour_win.h"
#include "mgpu/runtime/trace_sink.h"   // ★ 2026-12-21 P1：翻转级显示 trace

namespace mgpu::host {
namespace {

// ★ 2026-12-27（FG 数据有效性，89 §2 / 90）：diag NOT-4X（k=4 且非静止/非预期）单调计数，
//   host pipeline 用它作为「Execute 输出退化」的轻量信号 → DataHold1X。
std::atomic<uint64_t> g_degen_count{0};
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

// ★ 2026-12-20：当前生效的 libxess_fg 模块句柄（冷重载后会指向新副本实例）。
static HMODULE g_fg_module = nullptr;   // nullptr = 默认按原名取（启动首次）

// ★ 2026-12-20：fg_live_count 站点（0x21B86B）。**默认打补丁（no-reinit）**，与 MFG-Unlocker 一致。
//   MFG-Unlocker host_unlock.h 原文：
//     "The live count setter (0x21B860) re-initializes the whole pipeline when the count changes
//      to or from 1 (100-350 ms on the caller's thread, and 1 gets the 2x model); both compares
//      are made to never match, so every live count runs on the pipeline created at capacity.
//      2x then comes from the model that serves the other counts (the ported MFG model ...)"
//   即：解锁后的“stock re-init”不是正常路径 —— 它会 100~350ms 重建整管线，且 count=1 拿 XeFG 原生
//   2x 模型（18）；而 no-reinit 让所有 count 共用 capacity=5 的管线（2x 由 ported MFG 模型 16 服务）。
//   ⇒ 默认 live_no_reinit=true。MGPU_XEFG_LIVE_NO_REINIT=0 才恢复 stock re-init（仅实验用）。
static bool xefg_live_no_reinit() {
    static const bool v = [] {
        const char* e = std::getenv("MGPU_XEFG_LIVE_NO_REINIT");
        return !(e != nullptr && e[0] == '0');
    }();
    return v;
}

// ★ 2026-12-20（每次 create 都打印，确认重建/冷重载后的补丁状态）：
//   直接读 libxess_fg 1.3.1.78 上的 3 个关键站点字节 ——
//     fg_keep_2x_model 0x1A5DE4 : {74 09}=未 patch（stock：>1 帧用 model 16；==1 用 18）/ {EB 06}=已 patch（全程 model 18）
//     fg_live_count    0x21B86B : 第3字节 00 = no-reinit（capacity 管线服务全部 count）/ 01 = stock re-init
//     fg_override_clamp 0x1A45C2: 第7字节 = capacity 立即数（应为 5）
static void log_unlock_sites(HMODULE fg, bool ported) {
    if (fg == nullptr) { return; }
    const uint8_t* b = reinterpret_cast<const uint8_t*>(fg);
    const uint8_t* k2 = b + 0x1A5DE4;
    const uint8_t* lc = b + 0x21B86B;
    const uint8_t* oc = b + 0x1A45C2;
    const bool k2_patched = (k2[0] == 0xEB);
    const bool live_nr = (lc[2] == 0x00);
    std::printf("[own] unlock check: module=%p ported=%d keep2x_site=%02X %02X -> %s | "
                "live_site=%02X %02X %02X %02X -> %s | clamp_n=%u\n",
                static_cast<void*>(fg), ported ? 1 : 0, k2[0], k2[1],
                k2_patched ? "PATCHED(2x model 18 for all)" : "stock(model 16 for >1)",
                lc[0], lc[1], lc[2], lc[3], live_nr ? "no-reinit" : "stock-reinit",
                static_cast<unsigned>(oc[6]));
    std::fflush(stdout);
}

// 安装 ported MFG model（幂等；失败就返回 false 让调用方回退 2x 模型）。
static bool mfg_install_port(HMODULE fg, ID3D12Device* dev) {
    if (fg == nullptr) { return false; }
    // ★ 2026-12-20：默认**安装**（对齐 MFG-Unlocker 的 ported_mfg_model 路线：全程 model 16，
    //   含 k=2 由 model 16 的 t=1/2 帧提供；舍弃 XeFG 自带 2x 模型 18）。
    //   MGPU_MFG_PORT=0 可关回旧的 2x-model 路线（keep2x=true，全程 model 18）。
    {
        static const bool want = [] {
            const char* e = std::getenv("MGPU_MFG_PORT");
            return !(e != nullptr && e[0] == '0');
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
    HMODULE dll = g_fg_module;
    if (dll == nullptr) { dll = GetModuleHandleA("libxess_fg.dll"); }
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
        if (ll != nullptr && mgpu::fg::xefg_unlock::apply(dll, ll, mgpu::fg::kXefgCapacity, &uerr, !ported,
                                                           xefg_live_no_reinit())) {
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
    // ★ 2026-12-28：selftest 不提供 UI 纹理 → uiMode=2 会误报 -12（ERROR_MISMATCH_INPUT_RESOURCES）；
    //   自检用一个不带 UI 的模式（NONE），真正 init 再用用户/环境给的 uiMode。
    if (ip.uiMode == 2u) { ip.uiMode = 1u; }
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
    // ★ 2026-12-22（方案 A，docs/rewrite/71 §3）：异步批环槽位 0..kAsyncMaxSlots-1 也复用这两组数组
    //   （legacy 轮转只用 0..3）。async 模式下每个槽位的 real/hud 就是 realTex[slot]/hudTex[slot]。
    ID3D12Resource* realTex[8]{};   // 深度 2（legacy 4 格；async 每槽 1 格）
    D3D12_RESOURCE_STATES realSt[8]{};
    ID3D12Resource* hudTex[8]{};         // 深度 2（legacy 4 格；async 每槽 1 格）
    D3D12_RESOURCE_STATES hudSt[8]{};
    // ★ 2026-12-28：UI 原图（RGBA8_SRGB，XeFG uiMode=2 BACKBUFFER_UITEXTURE）双缓冲
    ID3D12Resource* uiTex[8]{};
    D3D12_RESOURCE_STATES uiSt[8]{};
    uint32_t capFid = 0u;                   // 延迟指标：本批颜色的 marker frame_id（-- 写 flip_trace）
    unsigned realSlot = 0;                  // 本批 real 写入 realTex[realSlot]
    unsigned lastRealIdx = 0;               // present 阶段最后一张要显示的 real
    // ★ V30（`MGPU_OWN_CHAIN_TRIM`）：输出链一次性前移剩余张数（启动时武装一次）。
    int      chainTrimLeft = 0;
    int      chainTrimInit = 0;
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
    bool                     resetHistoryNext = false;   // ★ 2026-12-20: 下一批 Execute 设 resetHistory
    int                      forceSelfPairN = 0;        // ★ 2026-12-26（85 §16.2）：接下来 N 批整帧 self-pair（恢复期 settle）
    // ★ 插值 rect（OptiScaler XeFG_Dx12.cpp:944-992）：Frame.backbuffer 的有效区。
    //   interpW/H == 0 或 > W/H ⇒ 全屏 (0,0,W,H)（默认）。outputWidth/Height 始终是 W/H。
    uint32_t                 interpX = 0u, interpY = 0u, interpW = 0u, interpH = 0u;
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
    // ★ 2026-12-21 P0 埋点：每批 exec 环（16 批）。与上面 diag 用 gqHeap 独立。
    //   execute 写 pair[gs] → present 首帧 copy list 里 ResolveQueryData 到 gqeBuf →
    //   后续 present 用 p->fence 判断完成后再 Map 读回（异步、不额外 wait）。
    static constexpr unsigned kGqeRing = 16u;
    ID3D12QueryHeap*         gqeHeap = nullptr;
    ID3D12Resource*          gqeBuf = nullptr;     // READBACK，kGqeRing*16B
    bool                     gqeOn = false;
    uint64_t                 gqeSeq = 0;           // 已排队的批序号（execute 自增）
    uint64_t                 gqeSlotSeq[kGqeRing]{};
    uint64_t                 gqeSlotFv[kGqeRing]{};   // resolve 所在 list 的 fence 值（0=未 resolve）
    bool                     gqeSlotValid[kGqeRing]{}; // 已写 query、待读取
    double                   gqeRingMs[kGqeRing]{};
    bool                     gqeArm = false;       // 本批 query 已写、待 present resolve
    unsigned                 gqeArmSlot = 0;
    uint64_t                 gqeArmSeq = 0;
    // ★ 2026-12-22（exec-in-worker）：待 resolve 的 query 按 parity/槽记，防止跨批覆盖
    //   （async 模式按槽 0..7；legacy 只用 0..1）
    bool                     gqeArmP[8]{};
    unsigned                 gqeArmSlotP[8]{};
    uint64_t                 gqeArmSeqP[8]{};
    double                   gqeLastMs = -1.0;
    uint64_t                 gqeLastSeq = 0;
    // ★ 2026-12-27（PBZ k 偏高一档）：给每批 exec 样本打上该批 Execute 的 k 标签，
    //   host 端按 kApplied 过滤，避免跨档时把上一档的 exec 记进当前档容量表。
    uint32_t                 gqeSlotK[kGqeRing]{};   // 该 ring 槽采样所属的 Execute k
    uint32_t                 gqeLastK = 0;          // 最近一次采样的 k
    uint64_t                 gqeSamples = 0;
    // ★ V16：prewarm 期（不 Present）解析 exec query 用的独立 allocator/list
    ID3D12CommandAllocator*   pwAlloc = nullptr;
    ID3D12GraphicsCommandList* pwList = nullptr;
    uint64_t                  pwLastFv = 0;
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
    // ★ 2026-12-22（exec-in-worker）：presenter 与 worker 可能跨批并发 ⇒ Execute 结果按 parity 存，
    //   present 只读本批 parity 的结果（同 kExec）。
    int      lastResultP[2]{ 0, 0 };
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

    // ========================================================================
    //  ★★ 2026-12-22（方案 A，docs/rewrite/71 §3.2/§3.3）：**异步 prep/exec 批环**
    //  MGPU_OWN_ASYNC=1 时启用：
    //    · 每个批槽 s 有独立资源（real/hud/outs）+ 独立 DIRECT allocator/list + 生命周期 fence；
    //    · worker 在"颜色+MV/DP 就绪"（pickup）后立刻 acquire 槽 → A 拷贝 → B Execute → submit；
    //    · presenter 只按 120Hz 逐帧 copy+Present，不再做 Execute（避免跨线程同队列无 fence 的竞态）。
    //  同步纪律（消掉 lat2b 闪烁/鬼影）：
    //    · 槽占用前必须等它的 releaseFv 完成（GPU 已读完），acquire 在 CPU 侧等；
    //    · 每次 Execute/present copy 的提交都在 fvMu 内 ++fv + Signal，保证 fence 值顺序 = 提交顺序；
    //    · present 首帧 copy 前 queue->Wait(execFv)（GPU 侧）= 显式等本批 Execute 结果。
    // 内存：slots × (real + hud + capInterp outs) 张 4K 纹理（默认 4 槽，uiMode=NONE 时 hud 不参与）。
    // ========================================================================
    struct AsyncSlot {
        std::vector<ID3D12Resource*> outs;   // capInterp 张插值输出（本槽专属）
        ID3D12CommandAllocator*    alloc = nullptr;
        ID3D12GraphicsCommandList* list  = nullptr;
        uint64_t execFv    = 0ull;   // B 段提交后的 p->fence 值（present 等它）
        uint64_t releaseFv = 0ull;   // presenter 呈现完本批后的 p->fence 值（worker 等它）
        uint64_t copyFv    = 0ull;   // A 段（COPY 队列）fence 值（仅诊断）
        uint64_t readyUs   = 0ull;   // B 提交时刻（QPC us，写 flip_trace.cs_ready_us）
        unsigned k      = 0u;        // 本批 Execute 的 k
        int      result = 0;         // 本批 Execute 返回值
        bool     executed = false;   // 本批真的跑了 Execute（1X/无 MV 时为 false）
        uint32_t capFid = 0u;        // 本批颜色的 marker frame_id
        bool     gqeArmed = false;   // 本批 exec timestamp query 已写、待 present 首帧 resolve
        unsigned gqeSlot = 0u;
        uint64_t gqeSeq = 0ull;
        bool     inUse = false;
        // ★ 2026-12-22（流式 Execute，MGPU_OWN_STREAM_EXEC=1）：每个输出一条独立命令列表 + 独立 fence 值；
        //   presenter 逐帧等 outFv[i]（gen0 需等 L0 完成即可，不必等整批 Execute）。
        std::vector<ID3D12CommandAllocator*> oAlloc;
        std::vector<ID3D12GraphicsCommandList*> oList;
        std::vector<uint64_t> outFv;
        unsigned streamN = 0u;
        uint32_t xellId = 0u;    // ★ XeLL 分时 marker：本批的 frame_id（worker begin_batch 分配）
        // ★ 2026-12-23（DiagReadback 归因）：本批执行时的关键状态（presenter 可能已跑到更后面的批，
        //   所以必须按槽记录，不能读 p->last*）。prevRealRes 用于 slotMode 的 prevreal 采样。
        ID3D12Resource* realRes = nullptr;
        ID3D12Resource* prevRealRes = nullptr;
        bool     selfPair = false;
        bool     hostReset = false;
        uint32_t sceneCuts = 0u;
    };
    static constexpr unsigned kAsyncMaxSlots = 8u;
    bool asyncOn = false;
    std::vector<AsyncSlot> aSlots;
    // ★ 2026-12-22 真机修复（2077 lat6 重复帧）：槽必须**轮转**使用，且绝不复用"上一批 Execute 的槽"。
    //   原 acquire 总是从 0 扫描 → 释放 fence 很快完成时每批都拿 slot0 ⇒ previous/current 指向同一张
    //   realTex（log: real=..AA20 prevReal=..AA20 rs=0 prevRs=0）⇒ XeFG 等价整帧 self-pair ⇒ 输出全是真帧重复。
    unsigned asyncNextSlot = 0u;       // 轮转游标（取到 i 后指向 i+1）
    unsigned asyncLastExec = 0xFFFFFFFFu;  // 最近一次 submit 的槽（上一批 Execute 的 current real）
    std::mutex fvMu;             // 串行化 {ExecuteCommandLists + ++fv + Signal}（worker/presenter 共享 queue）
    // ★ 2026-12-22（方案 B 续）：把 worker 的 Execute 提交拆到**独立 DIRECT 队列** qExec 上，
    //   避免浅 Present 队列（waitable/小 MAXLAT）被 24ms 的 Execute 堵住导致掉速；
    //   presenter 的 copy 队列在首帧 queue->Wait(execFence, execFv) 等本批 Execute 完成。
    ID3D12CommandQueue* qExec = nullptr;
    ID3D12Fence*        execFence = nullptr;
    uint64_t            execFvCounter = 0ull;
    // ★ 2026-12-22（流式 Execute）：MGPU_OWN_STREAM_EXEC=1 时按输出拆命令列表/ fence，逐帧呈现。
    bool                streamExec = false;
    // ★ 2026-12-22（消费端 XeLL，MGPU_OWN_XELL_PACE=1）：在消费卡自己的 device 上建唯一 XeLL context，
    //   按批喂 markers（SIMULATION/RENDERSUBMIT/PRESENT）+ 批末 xellSleep（低延迟模式），作为消费端节拍实验。
    //   注意：不走旧的 MGPU_OWN_XELL 分支（那个会建 second context + SetAppQueue 导致 Execute -4）。
    bool                xellPaceOn = false;
    void*               xellPaceCtx = nullptr;
    int  (*xellSetSleepModeP)(void*, const void*) = nullptr;
    int  (*xellSleepP)(void*, uint32_t) = nullptr;
    int  (*xellAddMarkerP)(void*, uint32_t, uint32_t) = nullptr;
    int  (*xellDestroyP)(void*) = nullptr;
    uint32_t            xellPaceId = 0u;
    uint64_t            xellSleeps = 0ull;
    double              xellSleepMs = 0.0;

    // ========================================================================
    //  ★★ 2026-12-22（方案 B，docs/rewrite/71 §4）：waitable swapchain 门控 + 浅在飞帧
    //  `MGPU_OWN_WAITABLE=1` 时启用（链需带 FRAME_LATENCY_WAITABLE_OBJECT，即 MGPU_HOST_WAITABLE=1）：
    //    · 每帧取后缓冲前 WaitForSingleObjectEx(waitable)（限制呈现队列深度；配合较小的 MGPU_OWN_MAXLAT=2/1）；
    //    · `MGPU_OWN_WAITABLE_PRESENT0=1` 时 Present(0,0) 不阻塞，帧间隔由 floor(1/C) 提供；
    //    · 默认 0 = 现路径（Present(presentSync,0) + 软件 floor，可回退）。
    // ========================================================================
    HANDLE   waitable = nullptr;
    DWORD    waitableTimeoutMs = 100u;
    bool     waitableGate = false;
    bool     waitablePresent0 = false;
    uint64_t waitableWaits = 0ull;
    uint64_t waitableTimeouts = 0ull;
    double   waitableWaitMs = 0.0;
    double   waitableWaitMaxMs = 0.0;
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

    HMODULE dll = g_fg_module;
    if (dll == nullptr) { dll = GetModuleHandleA("libxess_fg.dll"); }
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
    // ★ 2026-12-20（MFG-Unlocker 成熟方案）：在 XeFG 内部 SceneDecision（fg78 0x18A300）装 detour，
    //   默认复刻原判定（dot<0.7），xefg_scene::request_cut(n) 时强制 scene-cut（整批真帧 + 重算历史）。
    {
        static bool s_told_sc = false;
        if (mgpu::fg::xefg_scene::install(dll)) {
            if (!s_told_sc) { s_told_sc = true;
                std::printf("[own] scene-detour installed (0x18A300 -> xefg_scene::decide, force-cut capable)\n");
                std::fflush(stdout); }
        } else if (!s_told_sc) { s_told_sc = true;
            std::printf("[own] scene-detour NOT installed (entry bytes mismatch / other build)\n");
            std::fflush(stdout); }
    }
    {
        HMODULE ll = GetModuleHandleW(L"libxell.dll");
        if (ll == nullptr) { ll = LoadLibraryA("libxell.dll"); }
        std::string uerr;
        const bool ported = mfg_install_port(dll, dev);   // ★ 真 MFG 路线（model 16）
        const bool live_noreinit = xefg_live_no_reinit();
        if (ll == nullptr || !mgpu::fg::xefg_unlock::apply(dll, ll, mgpu::fg::kXefgCapacity, &uerr, !ported,
                                                            live_noreinit)) {
            std::printf("[own] unlock failed (%s) -> 退回 2x\n",
                        uerr.empty() ? "no libxell" : uerr.c_str());
            interp = 1u;
        } else {
            static bool s_told_live = false;
            if (!s_told_live) {
                s_told_live = true;
                // keep2x = !ported：ported 路线下 keep2x=false → **全程 model 16**（k=2 由 16 的 t=1/2 帧提供）；
                // 只有 port 没装成功（回退）时 keep2x=true → 全程 model 18。
                std::printf("[own] unlock: keep2x=%d -> model route = %s | live_count 1<->N re-init = %s (MGPU_XEFG_LIVE_NO_REINIT=%d)\n",
                            ported ? 0 : 1,
                            ported ? "model16 (ported MFG; all counts incl 2x)" : "model18 (2x-model keep2x route)",
                            live_noreinit ? "suppressed (capacity pipeline serves all counts)"
                                          : "stock (XeFG re-inits pipeline on count 1<->N)",
                            live_noreinit ? 1 : 0);
                std::fflush(stdout);
            }
            // ★ 2026-12-20：每次 create（含切档重建/冷重载后）都核对实际补丁状态（不是只看 env 意图）。
            log_unlock_sites(dll, ported);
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
        // ★ 2026-12-28（uiMode=2 UI 边缘伪影 A/B）：UI 纹理 RGB 是否**未**预乘 alpha
        //   XEFG_SWAPCHAIN_INIT_FLAG_UITEXTURE_NOT_PREMUL_ALPHA = 1<<5
        if (const char* e = std::getenv("MGPU_OWN_UI_NOT_PREMUL")) { if (std::atoi(e) != 0) { fl |= 1u << 5; } }
        ip.flags = fl;
        p->initFlags = fl;
        if (fl != 0u) { std::printf("[own] init flags=0x%X (depth_inv=%u ndc_mv=%u jittered_mv=%u ui_not_premul=%u)\n",
                                    fl, (fl & 1u) ? 1u : 0u, (fl & 8u) ? 1u : 0u, (fl & 16u) ? 1u : 0u,
                                    (fl & 32u) ? 1u : 0u); }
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
        HMODULE fgmod = g_fg_module ? g_fg_module : GetModuleHandleA("libxess_fg.dll");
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
    // ★ V30（输出链一次性前移，`MGPU_OWN_CHAIN_TRIM`，默认 1 张 = 8.33ms）：
    //   批内顺序是 gen0..gen(k-2), real，输出链连续 120Hz；把某一批的插值帧少呈现 N 张（只此一次），
    //   整条链就提前 N 个 vblank ⇒ real 帧的显示时刻提前 N×8.33ms（端到端 −8ms 左右），
    //   之后批次照常。0 = 关闭（旧行为）。上限 3（再多会吃掉数据就绪余量）。
    // ★ V31c：默认改为 0 —— 真机 A/B（auto trim=1 vs auto_notrim trim=0）整段 p50 相同（72.1 vs 72.2），
    //   一次性前移只带来 ~4ms/20~30s 的瞬态收益（随后被输入网格↔vblank 慢漂抹平），还多一次启动掉帧。
    //   `MGPU_OWN_CHAIN_TRIM=1..3` 可手动开。
    p->chainTrimInit = 0;
    if (const char* e = std::getenv("MGPU_OWN_CHAIN_TRIM")) {
        const int v = std::atoi(e);
        if (v >= 0 && v <= 3) { p->chainTrimInit = v; }
    }
    p->chainTrimLeft = p->chainTrimInit;
    if (p->chainTrimInit > 0) {
        std::printf("[own] chain-trim armed: -%d interp frame(s) once (%.2fms earlier on the 120Hz chain)\n",
                    p->chainTrimInit, static_cast<double>(p->chainTrimInit) * 8.3333);
        std::fflush(stdout);
    }
    // ★ 2026-12-15（动态 k）：按容量分配 outputs。至少容纳 k=4（自动档 kmax=4）；
    //   若库回写的 maxInterpolatedFrames 更小则夹到它（不越界）。
    unsigned cap_interp = (interp > mgpu::fg::kXefgCapacity) ? interp : mgpu::fg::kXefgCapacity;
    if (ip.maxInterpolatedFrames >= 1u && cap_interp > ip.maxInterpolatedFrames) {
        cap_interp = ip.maxInterpolatedFrames;
    }
    if (cap_interp < interp) { cap_interp = interp; }
    p->capInterp = cap_interp;
    p->outs[0].assign(cap_interp, nullptr);
    p->outs[1].assign(cap_interp, nullptr);
    p->bases.assign(cap_interp, OutputBase{0u, 0u});
    // ★★ 2026-12-22（方案 A）：`MGPU_OWN_ASYNC=1` → 建异步批环（每槽独立 real/hud/outs/alloc/list）
    {
        const char* ae = std::getenv("MGPU_OWN_ASYNC");
        p->asyncOn = (ae != nullptr) && (ae[0] == '1');
        if (p->asyncOn) {
            unsigned nsl = 4u;
            if (const char* es = std::getenv("MGPU_OWN_ASYNC_SLOTS")) {
                const int v = std::atoi(es);
                if (v >= 3 && v <= 6) { nsl = static_cast<unsigned>(v); }
            }
            if (nsl > OwnPresenter::kAsyncMaxSlots) { nsl = OwnPresenter::kAsyncMaxSlots; }
            {
                const char* se = std::getenv("MGPU_OWN_STREAM_EXEC");
                p->streamExec = (se != nullptr) && (se[0] == '1');
            }
            p->aSlots.resize(nsl);
            bool aok = true;
            unsigned as_fail = 0u;
            for (unsigned s = 0; s < nsl && aok; ++s) {
                as_fail = s;
                auto& as = p->aSlots[s];
                as.outs.assign(cap_interp, nullptr);
                p->realTex[s] = MakeTex(dev, width, height, DXGI_FORMAT_R10G10B10A2_UNORM,
                                        D3D12_RESOURCE_STATE_COMMON, /*uav=*/false);
                p->hudTex[s]  = MakeTex(dev, width, height, DXGI_FORMAT_R10G10B10A2_UNORM,
                                        D3D12_RESOURCE_STATE_COMMON, /*uav=*/false);
                p->uiTex[s]   = MakeTex(dev, width, height, DXGI_FORMAT_R8G8B8A8_UNORM_SRGB,
                                        D3D12_RESOURCE_STATE_COMMON, /*uav=*/false);
                if (p->realTex[s] == nullptr || p->hudTex[s] == nullptr) { aok = false; break; }
                for (unsigned i = 0; i < cap_interp; ++i) {
                    as.outs[i] = MakeTex(dev, width, height, DXGI_FORMAT_R10G10B10A2_UNORM,
                                         D3D12_RESOURCE_STATE_UNORDERED_ACCESS, /*uav=*/true);
                    if (as.outs[i] == nullptr) { aok = false; break; }
                }
                if (!aok) { break; }
                if (FAILED(dev->CreateCommandAllocator(D3D12_COMMAND_LIST_TYPE_DIRECT,
                                                       IID_PPV_ARGS(&as.alloc))) ||
                    FAILED(dev->CreateCommandList(0, D3D12_COMMAND_LIST_TYPE_DIRECT, as.alloc,
                                                  nullptr, IID_PPV_ARGS(&as.list)))) {
                    aok = false; break;
                }
                (void)as.list->Close();
                // ★ 流式 Execute：每槽按输出数再建 capInterp 套 allocator/list（oList[0] 未用，L0 复用宿主 bList）
                if (p->streamExec) {
                    as.oAlloc.assign(cap_interp, nullptr);
                    as.oList.assign(cap_interp, nullptr);
                    for (unsigned i = 0; i < cap_interp && aok; ++i) {
                        if (FAILED(dev->CreateCommandAllocator(D3D12_COMMAND_LIST_TYPE_DIRECT,
                                                               IID_PPV_ARGS(&as.oAlloc[i]))) ||
                            FAILED(dev->CreateCommandList(0, D3D12_COMMAND_LIST_TYPE_DIRECT,
                                                          as.oAlloc[i], nullptr,
                                                          IID_PPV_ARGS(&as.oList[i])))) {
                            aok = false; break;
                        }
                        (void)as.oList[i]->Close();
                    }
                }
            }
            if (!aok) {
                std::printf("[own] ASYNC slot alloc failed (slot=%u, slots=%u capInterp=%u)\n",
                            as_fail, nsl, cap_interp);
                std::fflush(stdout);
                own_presenter_destroy(p);
                return nullptr;
            }
            // ★ 方案 B 续：独立 Execute 队列（失败则退回同队列）
            {
                D3D12_COMMAND_QUEUE_DESC qd{};
                qd.Type = D3D12_COMMAND_LIST_TYPE_DIRECT;
                qd.Priority = D3D12_COMMAND_QUEUE_PRIORITY_NORMAL;
                qd.Flags = D3D12_COMMAND_QUEUE_FLAG_NONE;
                qd.NodeMask = 0u;
                if (SUCCEEDED(dev->CreateCommandQueue(&qd, IID_PPV_ARGS(&p->qExec))) &&
                    SUCCEEDED(dev->CreateFence(0, D3D12_FENCE_FLAG_NONE, IID_PPV_ARGS(&p->execFence)))) {
                    std::printf("[own] ASYNC exec queue separate ON (qExec=%p)\n",
                                static_cast<void*>(p->qExec));
                } else {
                    if (p->qExec != nullptr) { p->qExec->Release(); p->qExec = nullptr; }
                    if (p->execFence != nullptr) { p->execFence->Release(); p->execFence = nullptr; }
                    std::printf("[own] WARN: separate exec queue create failed -> same queue fallback\n");
                }
            }
            std::printf("[own] ASYNC batch ring ON: slots=%u capInterp=%u (%u textures/slot, "
                        "slot outs/realTex/hudTex + per-slot DIRECT alloc/list + fence sync)\n",
                        nsl, cap_interp, cap_interp + 2u);
            std::fflush(stdout);
        }
    }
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
    // ★ 2026-12-21 P0：每批 exec 环（env 开启 pacing/event trace 时才建，默认关零开销）
    {
        auto env_on = [](const char* e) {
            return e != nullptr && e[0] != 0 && std::strcmp(e, "0") != 0;
        };
        if (env_on(std::getenv("MGPU_PACING_TRACE")) ||
            env_on(std::getenv("MGPU_EVENT_TRACE")) ||
            env_on(std::getenv("MGPU_K_CEILING"))) {
            D3D12_QUERY_HEAP_DESC qh{};
            qh.Type = D3D12_QUERY_HEAP_TYPE_TIMESTAMP;
            qh.Count = 2u * OwnPresenter::kGqeRing;
            D3D12_HEAP_PROPERTIES hp{};
            hp.Type = D3D12_HEAP_TYPE_READBACK;
            D3D12_RESOURCE_DESC bd{};
            bd.Dimension = D3D12_RESOURCE_DIMENSION_BUFFER;
            bd.Width = 16u * OwnPresenter::kGqeRing; bd.Height = 1; bd.DepthOrArraySize = 1; bd.MipLevels = 1;
            bd.Format = DXGI_FORMAT_UNKNOWN; bd.SampleDesc.Count = 1;
            bd.Layout = D3D12_TEXTURE_LAYOUT_ROW_MAJOR;
            if (SUCCEEDED(dev->CreateQueryHeap(&qh, IID_PPV_ARGS(&p->gqeHeap))) &&
                SUCCEEDED(dev->CreateCommittedResource(&hp, D3D12_HEAP_FLAG_NONE, &bd,
                                                       D3D12_RESOURCE_STATE_COPY_DEST, nullptr,
                                                       IID_PPV_ARGS(&p->gqeBuf))) &&
                p->gqFreq != 0u) {
                p->gqeOn = true;
                std::printf("[own] per-batch exec trace ON (ring=%u)\n",
                            static_cast<unsigned>(OwnPresenter::kGqeRing));
                std::fflush(stdout);
            } else {
                if (p->gqeHeap != nullptr) { p->gqeHeap->Release(); p->gqeHeap = nullptr; }
                if (p->gqeBuf != nullptr) { p->gqeBuf->Release(); p->gqeBuf = nullptr; }
            }
        }
    }
    if (!p->asyncOn) {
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
            // ★ 2026-12-22（方案 B）：waitable swapchain 门控（默认关，A/B）
            {
                const char* we = std::getenv("MGPU_OWN_WAITABLE");
                if (we != nullptr && we[0] == '1') {
                    p->waitable = sw2->GetFrameLatencyWaitableObject();
                    if (p->waitable != nullptr) {
                        p->waitableGate = true;
                        if (const char* e = std::getenv("MGPU_OWN_WAITABLE_TIMEOUT_MS")) {
                            const int v = std::atoi(e);
                            if (v >= 1 && v <= 5000) { p->waitableTimeoutMs = static_cast<DWORD>(v); }
                        }
                        if (const char* e = std::getenv("MGPU_OWN_WAITABLE_PRESENT0")) {
                            const int v = std::atoi(e);
                            if (v != 0) { p->waitablePresent0 = true; }
                        }
                        std::printf("[own] waitable gate ON (handle=%p timeout=%ums maxlat=%u present0=%d)\n",
                                    static_cast<void*>(p->waitable),
                                    static_cast<unsigned>(p->waitableTimeoutMs), ml,
                                    p->waitablePresent0 ? 1 : 0);
                    } else {
                        std::printf("[own] WARN: MGPU_OWN_WAITABLE=1 but GetFrameLatencyWaitableObject()=null "
                                    "(chain needs MGPU_HOST_WAITABLE=1 + FRAME_LATENCY_WAITABLE_OBJECT flag)\n");
                    }
                }
            }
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
    // ★ 2026-12-22：async 模式已按槽分配（realTex[s]/hudTex[s]），legacy 才分配 4 格环。
    if (!p->asyncOn) {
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
            p->uiTex[i] = MakeTex(dev, width, height, DXGI_FORMAT_R8G8B8A8_UNORM_SRGB,
                                  D3D12_RESOURCE_STATE_COMMON, /*uav=*/false);
        }
    }
    // ★ 2026-12-22（消费端 XeLL 节拍实验，MGPU_OWN_XELL_PACE=1，默认关）：
    //   建唯一 XeLL context（lowLatency=1），供本类在批边界喂 markers + xellSleep；不调用 SetAppQueue，
    //   避免旧 MGPU_OWN_XELL 分支的 Execute -4。失败即静默关闭。
    {
        const char* xe = std::getenv("MGPU_OWN_XELL_PACE");
        if (xe != nullptr && xe[0] == '1') {
            HMODULE xl = GetModuleHandleW(L"libxell.dll");
            if (xl == nullptr) { xl = LoadLibraryA("libxell.dll"); }
            using XellCreateFn = int (*)(ID3D12Device*, void**);
            using XellSleepModeFn = int (*)(void*, const void*);
            using XellSleepFn = int (*)(void*, uint32_t);
            using XellMarkerFn = int (*)(void*, uint32_t, uint32_t);
            using XellDestroyFn = int (*)(void*);
            auto xproc = [xl](const char* nm) -> void* {
                return (xl != nullptr) ? reinterpret_cast<void*>(GetProcAddress(xl, nm)) : nullptr;
            };
            XellCreateFn crt = reinterpret_cast<XellCreateFn>(xproc("xellD3D12CreateContext"));
            XellSleepModeFn ssm = reinterpret_cast<XellSleepModeFn>(xproc("xellSetSleepMode"));
            XellSleepFn slp = reinterpret_cast<XellSleepFn>(xproc("xellSleep"));
            XellMarkerFn mk = reinterpret_cast<XellMarkerFn>(xproc("xellAddMarkerData"));
            XellDestroyFn dst = reinterpret_cast<XellDestroyFn>(xproc("xellDestroyContext"));
            void* xc = nullptr;
            const int xrc = (crt != nullptr) ? crt(dev, &xc) : -1;
            if (xrc == 0 && xc != nullptr && ssm != nullptr && slp != nullptr && mk != nullptr) {
                // xell_sleep_params_t { uint32_t minimumIntervalUs; uint32_t flags(bit0=lowLatency) }
                uint32_t sp[2] = { 0u, 1u };
                if (const char* mu = std::getenv("MGPU_OWN_XELL_MIN_US")) {
                    const int v = std::atoi(mu);
                    if (v > 0) { sp[0] = static_cast<uint32_t>(v); }
                }
                const int src = ssm(xc, sp);
                // 可选：MGPU_OWN_XELL_APPQ=1 时把消费端队列告诉 XeLL（默认关；避免旧路径的 Execute -4 风险）
                if (const char* aq = std::getenv("MGPU_OWN_XELL_APPQ")) {
                    if (aq[0] == '1') {
                        using XellAppQueueFn = int (*)(void*, ID3D12CommandQueue*);
                        XellAppQueueFn aqf = reinterpret_cast<XellAppQueueFn>(xproc("xellD3D12SetAppQueue"));
                        std::printf("[own] XeLL SetAppQueue -> %d\n",
                                    (aqf != nullptr) ? aqf(xc, queue) : -99);
                    }
                }
                p->xellPaceCtx = xc;
                p->xellSetSleepModeP = ssm;
                p->xellSleepP = slp;
                p->xellAddMarkerP = mk;
                p->xellDestroyP = dst;
                p->xellPaceOn = true;
                std::printf("[own] XeLL pace ON (ctx=%p sleepModeRc=%d minUs=%u lowLat=1)\n",
                            xc, src, sp[0]);
            } else {
                std::printf("[own] WARN: MGPU_OWN_XELL_PACE=1 but xell create/sleepMode unavailable "
                            "(create=%d ctx=%p exports=%p/%p/%p)\n",
                            xrc, xc, reinterpret_cast<void*>(ssm),
                            reinterpret_cast<void*>(slp), reinterpret_cast<void*>(mk));
            }
            std::fflush(stdout);
        }
    }
    std::printf("[own] live: k=%u interp=%u %ux%u profile=%s\n", p->k, interp, width, height,
                mgpu::fg::xefg_internal::ProfileVersion(p->api));
    std::fflush(stdout);
    return p;
}

// ★ 2026-12-25（85 §4 / MFG-Unlocker 的 uncertainFgLifetime）：XeFG context 销毁两次都失败 →
//   库里该 context 其实还活着（引用计数/在飞 tag），此时再新建 context 会踩 UAF；
//   置位后宿主看到就改走“重启”（exit 42）兜底，而不是继续重建。
static std::atomic<bool> g_xefg_destroy_failed{false};
bool own_presenter_xefg_lifetime_uncertain() {
    return g_xefg_destroy_failed.load(std::memory_order_relaxed);
}

void own_presenter_destroy(OwnPresenter* p) {
    if (p == nullptr) { return; }
    // ★ 2026-12-25（xess_fg 开发指南 / MFG-Unlocker xess_mod.cpp 的销毁次序）：
    //   XeLL context 必须在 xefgSwapChainDestroy **之后** 才销毁（destroy 时 XeLL 仍须可用）。
    //   原来在函数头部先 xellDestroyP() —— 违反 SDK 规则（见 xess_fg_developer_guide §Shutdown）。
    //   这里保留指针，挪到下面 xefg context 销毁之后。
    if (p->waitable != nullptr) { CloseHandle(p->waitable); p->waitable = nullptr; }
    if (p->execFence != nullptr) { p->execFence->Release(); p->execFence = nullptr; }
    if (p->qExec != nullptr)     { p->qExec->Release();     p->qExec = nullptr; }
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
    if (p->gqeHeap != nullptr) { p->gqeHeap->Release(); p->gqeHeap = nullptr; }
    if (p->gqeBuf != nullptr)  { p->gqeBuf->Release();  p->gqeBuf = nullptr; }
    if (p->pwList != nullptr)  { p->pwList->Release();  p->pwList = nullptr; }
    if (p->pwAlloc != nullptr) { p->pwAlloc->Release(); p->pwAlloc = nullptr; }
    if (p->diagFence != nullptr) { p->diagFence->Release(); p->diagFence = nullptr; }
    if (p->diagList != nullptr)  { p->diagList->Release();  p->diagList = nullptr; }
    if (p->diagAlloc != nullptr) { p->diagAlloc->Release(); p->diagAlloc = nullptr; }
    if (p->diagBuf != nullptr)   { p->diagBuf->Release();   p->diagBuf = nullptr; }
    for (int i = 0; i < 8; ++i) {
        if (p->hudTex[i] != nullptr) { p->hudTex[i]->Release(); p->hudTex[i] = nullptr; }
        if (p->uiTex[i] != nullptr) { p->uiTex[i]->Release(); p->uiTex[i] = nullptr; }
        if (p->realTex[i] != nullptr) { p->realTex[i]->Release(); p->realTex[i] = nullptr; }
    }
    for (auto& as : p->aSlots) {
        for (auto*& o : as.outs) {
            if (o != nullptr) { o->Release(); o = nullptr; }
        }
        for (auto*& l : as.oList)  { if (l != nullptr) { l->Release();  l = nullptr; } }
        for (auto*& a : as.oAlloc) { if (a != nullptr) { a->Release();  a = nullptr; } }
        as.oList.clear(); as.oAlloc.clear(); as.outFv.clear();
        if (as.list != nullptr)  { as.list->Release();  as.list = nullptr; }
        if (as.alloc != nullptr) { as.alloc->Release(); as.alloc = nullptr; }
    }
    p->aSlots.clear();
    for (int q = 0; q < 2; ++q) {
        for (auto*& o : p->outs[q]) {
            if (o != nullptr) { o->Release(); o = nullptr; }
        }
    }
    if (p->ctx != nullptr) {
        int32_t dr = p->api.Destroy(p->ctx);
        if (dr < 0) {
            // SDK: destroy 在还有 proxy swapchain 引用 / 仍有 tag 在飞时返回错误；重试一次并显式记录。
            std::printf("[own] xefg context destroy failed rc=%d -> retry\n", static_cast<int>(dr));
            std::fflush(stdout);
            dr = p->api.Destroy(p->ctx);
            if (dr < 0) {
                std::printf("[own] xefg context destroy FAILED rc=%d (context leaked, lifetime uncertain)\n",
                            static_cast<int>(dr));
                std::fflush(stdout);
                g_xefg_destroy_failed.store(true, std::memory_order_relaxed);
            }
        }
        p->ctx = nullptr;
    }
    // XeFG 已销毁 -> 再销毁 XeLL（SDK: XeLL context 在 XeSS-FG context 之后销毁）
    if (p->xellPaceCtx != nullptr) {
        if (p->xellDestroyP != nullptr) { (void)p->xellDestroyP(p->xellPaceCtx); }
        p->xellPaceCtx = nullptr;
    }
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

// ★ 2026-12-28：UI 原图 → uiTex[]（XeFG uiMode=2 BACKBUFFER_UITEXTURE；与 copy_hudless 同形）
bool own_presenter_copy_ui_cq(OwnPresenter* p, ID3D12GraphicsCommandList* copy_list,
                              unsigned realIdx, ID3D12Resource* uiSrc) {
    if (p == nullptr || copy_list == nullptr) { return false; }
    const unsigned rs = realIdx & 3u;
    if (p->uiTex[rs] == nullptr) { return false; }
    // 本批没有新 UI（uiSrc==null）→ 用另一格（上一批）兜底，避免 uiTex[rs] 是更旧的帧
    if (uiSrc == nullptr) {
        if (p->uiTex[rs ^ 1u] == nullptr) { return false; }
        uiSrc = p->uiTex[rs ^ 1u];
    }
    CopyFull(copy_list, uiSrc, p->uiTex[rs], p->W, p->H);
    return true;
}

bool own_presenter_copy_ui(OwnPresenter* p, ID3D12GraphicsCommandList* list,
                           unsigned realIdx, ID3D12Resource* uiSrc) {
    if (p == nullptr || list == nullptr || uiSrc == nullptr) { return false; }
    const unsigned rs = realIdx & 3u;
    if (p->uiTex[rs] == nullptr) { return false; }
    const auto stPs = D3D12_RESOURCE_STATE_NON_PIXEL_SHADER_RESOURCE;
    Bar(list, uiSrc, D3D12_RESOURCE_STATE_COMMON, D3D12_RESOURCE_STATE_COPY_SOURCE);
    Bar(list, p->uiTex[rs], p->uiSt[rs], D3D12_RESOURCE_STATE_COPY_DEST);
    CopyFull(list, uiSrc, p->uiTex[rs], p->W, p->H);
    Bar(list, p->uiTex[rs], D3D12_RESOURCE_STATE_COPY_DEST, stPs);
    p->uiSt[rs] = stPs;
    Bar(list, uiSrc, D3D12_RESOURCE_STATE_COPY_SOURCE, D3D12_RESOURCE_STATE_COMMON);
    return true;
}

bool own_presenter_async_copy_ui_cq(OwnPresenter* p, ID3D12GraphicsCommandList* copy_list,
                                    unsigned slot, ID3D12Resource* uiSrc) {
    if (p == nullptr || copy_list == nullptr) { return false; }
    if (!p->asyncOn || slot >= p->aSlots.size()) { return false; }
    const unsigned rs = slot & 7u;
    if (p->uiTex[rs] == nullptr) { return false; }
    if (uiSrc == nullptr) {
        if (p->uiTex[rs ^ 1u] == nullptr) { return false; }
        uiSrc = p->uiTex[rs ^ 1u];
    }
    CopyFull(copy_list, uiSrc, p->uiTex[rs], p->W, p->H);
    return true;
}

bool own_presenter_async_copy_ui(OwnPresenter* p, ID3D12GraphicsCommandList* list,
                                 unsigned slot, ID3D12Resource* uiSrc) {
    if (p == nullptr || list == nullptr || uiSrc == nullptr) { return false; }
    if (!p->asyncOn || slot >= p->aSlots.size()) { return false; }
    const unsigned rs = slot & 7u;
    if (p->uiTex[rs] == nullptr) { return false; }
    const auto stPs = D3D12_RESOURCE_STATE_NON_PIXEL_SHADER_RESOURCE;
    Bar(list, uiSrc, D3D12_RESOURCE_STATE_COMMON, D3D12_RESOURCE_STATE_COPY_SOURCE);
    Bar(list, p->uiTex[rs], p->uiSt[rs], D3D12_RESOURCE_STATE_COPY_DEST);
    CopyFull(list, uiSrc, p->uiTex[rs], p->W, p->H);
    Bar(list, p->uiTex[rs], D3D12_RESOURCE_STATE_COPY_DEST, stPs);
    p->uiSt[rs] = stPs;
    Bar(list, uiSrc, D3D12_RESOURCE_STATE_COPY_SOURCE, D3D12_RESOURCE_STATE_COMMON);
    return true;
}

// ============================================================================
//  ★ 2026-12-22（方案 A）：异步批环的 A 段（sink/hud → 槽位 realTex/hudTex）。
//   · cq 版本用于 COPY 队列（worker 的 A 路径；不记录 barrier，资源全程 COMMON，靠 fence 排序）；
//   · 非 cq 版本给 direct list（MGPU_OWN_COPY_Q=0 的兜底；带状态迁移）。
// ============================================================================
bool own_presenter_async_copy_real_cq(OwnPresenter* p, ID3D12GraphicsCommandList* copy_list,
                                      unsigned slot, ID3D12Resource* sink) {
    if (p == nullptr || copy_list == nullptr || sink == nullptr) { return false; }
    if (!p->asyncOn || slot >= p->aSlots.size()) { return false; }
    const unsigned rs = slot & 7u;
    if (p->realTex[rs] == nullptr) { return false; }
    CopyFull(copy_list, sink, p->realTex[rs], p->W, p->H);
    return true;
}

bool own_presenter_async_copy_hudless_cq(OwnPresenter* p, ID3D12GraphicsCommandList* copy_list,
                                         unsigned slot, ID3D12Resource* hudSrc) {
    if (p == nullptr || copy_list == nullptr) { return false; }
    if (!p->asyncOn || slot >= p->aSlots.size()) { return false; }
    const unsigned rs = slot & 7u;
    if (p->hudTex[rs] == nullptr) { return false; }
    // 与 legacy 同义：本批没重建出 H 就不拷（也不开 uiComposition）。
    if (hudSrc == nullptr) { return true; }
    CopyFull(copy_list, hudSrc, p->hudTex[rs], p->W, p->H);
    return true;
}

bool own_presenter_async_copy_real(OwnPresenter* p, ID3D12GraphicsCommandList* list,
                                   unsigned slot, ID3D12Resource* sink) {
    if (p == nullptr || list == nullptr || sink == nullptr) { return false; }
    if (!p->asyncOn || slot >= p->aSlots.size()) { return false; }
    const auto stPs = D3D12_RESOURCE_STATE_NON_PIXEL_SHADER_RESOURCE;
    const auto stSrc = D3D12_RESOURCE_STATE_COPY_SOURCE;
    const auto stDst = D3D12_RESOURCE_STATE_COPY_DEST;
    const unsigned rs = slot & 7u;
    if (p->realTex[rs] == nullptr) { return false; }
    Bar(list, sink, D3D12_RESOURCE_STATE_COMMON, stSrc);
    Bar(list, p->realTex[rs], p->realSt[rs], stDst);
    CopyFull(list, sink, p->realTex[rs], p->W, p->H);
    Bar(list, p->realTex[rs], stDst, stPs);
    p->realSt[rs] = stPs;
    Bar(list, sink, stSrc, D3D12_RESOURCE_STATE_COMMON);
    return true;
}

bool own_presenter_async_copy_hudless(OwnPresenter* p, ID3D12GraphicsCommandList* list,
                                      unsigned slot, ID3D12Resource* hudSrc) {
    if (p == nullptr || list == nullptr) { return false; }
    if (!p->asyncOn || slot >= p->aSlots.size()) { return false; }
    const unsigned rs = slot & 7u;
    if (p->hudTex[rs] == nullptr) { return false; }
    if (hudSrc == nullptr) { return true; }
    const auto stPs = D3D12_RESOURCE_STATE_NON_PIXEL_SHADER_RESOURCE;
    Bar(list, hudSrc, D3D12_RESOURCE_STATE_COMMON, D3D12_RESOURCE_STATE_COPY_SOURCE);
    Bar(list, p->hudTex[rs], p->hudSt[rs], D3D12_RESOURCE_STATE_COPY_DEST);
    CopyFull(list, hudSrc, p->hudTex[rs], p->W, p->H);
    Bar(list, p->hudTex[rs], D3D12_RESOURCE_STATE_COPY_DEST, stPs);
    p->hudSt[rs] = stPs;
    Bar(list, hudSrc, D3D12_RESOURCE_STATE_COPY_SOURCE, D3D12_RESOURCE_STATE_COMMON);
    return true;
}

// ★ 2026-12-22（方案 A）：Execute 的统一实现。
//   slotMode=false → legacy（realIdx & 3，双 parity outs[2] / kExec[2] / lastResultP[2]）；
//   slotMode=true  → 异步批环（ridx = 槽号 0..7，资源为 realTex[slot]/hudTex[slot]/aSlots[slot].outs，
//                    结果/k/executed 记在 aSlots[slot] 上，present_slot 读取）。
static bool own_execute_impl(OwnPresenter* p, ID3D12GraphicsCommandList* list,
                             unsigned ridx, bool slotMode,
                             ID3D12Resource* depth, ID3D12Resource* mv,
                             ID3D12Resource* prevDepth, ID3D12Resource* prevMv,
                             unsigned mvW, unsigned mvH, unsigned dpW, unsigned dpH,
                             ID3D12Resource* hudCur, ID3D12Resource* hudPrev,
                             const void* xefgConsts) {
    if (p == nullptr || list == nullptr) { return false; }
    if (slotMode && ridx >= p->aSlots.size()) { return false; }
    const unsigned k = p->k;
    const unsigned interp = k - 1u;
    if (slotMode) {
        p->aSlots[ridx].k = k;
    } else {
        p->kExec[ridx & 1u] = k;   // 本批 Execute 的 k（present 按同 parity 取）
    }
    const auto stPs = D3D12_RESOURCE_STATE_NON_PIXEL_SHADER_RESOURCE;
    const auto stSrc = D3D12_RESOURCE_STATE_COPY_SOURCE;
    const unsigned rs = slotMode ? ridx : (ridx & 3u);
    // 上一批的真帧槽：legacy = (rs+3)&3（4 格轮转）；async = 记住的上一批槽（无上一批则= 当前槽）。
    const unsigned rp = slotMode
        ? ((p->havePrevBatch && p->prevRealRes != nullptr) ? (p->prevRs & 7u) : rs)
        : ((rs + 3u) & 3u);
    // ★ 2026-12-22（exec-in-worker）：本批 parity；结果同时写 legacy lastResult 与 parity/槽 数组
    const unsigned epar = rs & 1u;
    auto setRes = [p, epar, ridx, slotMode](int r) {
        p->lastResult = r;
        if (slotMode) { p->aSlots[ridx].result = r; }
        else { p->lastResultP[epar] = r; }
    };
    // 本批输出数组（legacy: 按 parity 两套；async: 本槽专属）
    auto& ob = slotMode ? p->aSlots[ridx].outs : p->outs[rs & 1u];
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
        setRes(0);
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
    // 插值 rect（HUDless 逻辑尺寸；默认全屏）：Frame.backbuffer 的 base/size，画布仍 W/H。
    const bool have_rect = (p->interpW >= 16u && p->interpH >= 16u &&
                            p->interpW <= p->W && p->interpH <= p->H);
    const unsigned rbx = have_rect ? p->interpX : 0u;
    const unsigned rby = have_rect ? p->interpY : 0u;
    const unsigned rw  = have_rect ? p->interpW : p->W;
    const unsigned rh  = have_rect ? p->interpH : p->H;
    ep.previous = {};
    ep.previous.backbuffer    = { p->realTex[prs], rbx, rby, rw, rh };
    ep.previous.motionVectors = { (prevMv != nullptr) ? prevMv : mv, 0u, 0u, mw, mh };
    ep.previous.depth         = { (prevDepth != nullptr) ? prevDepth : depth, 0u, 0u, dw, dh };
    ep.previous.outputWidth   = static_cast<float>(p->W);
    ep.previous.outputHeight  = static_cast<float>(p->H);
    ep.previous.motionVectorScaleX = 1.0f;
    ep.previous.motionVectorScaleY = 1.0f;
    ep.current = {};
    ep.current.backbuffer    = { p->realTex[rs], rbx, rby, rw, rh };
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
    // ★ 2026-12-19：场景切换/瞬移时生产者置 reset_history（kFrameResetHistory）；own 路径
    //   没有独立 resetHistory 字段，用整帧 self-pair（previous=current）作等价的 history 重置。
    const bool hostReset = (xefgConsts != nullptr) &&
        (static_cast<const mgpu::fg::XefgFrameConstants*>(xefgConsts)->reset_history != 0u);
    if (p->forceSelfPairN > 0) {
        // ★ 2026-12-26（85 §16.2）：停发/加载恢复后的 settle —— 连续 2 批整帧 self-pair（真帧），
        //   给 XeFG 内部 history 两帧新内容再开始插值（只 1 批 self-pair 时，下一批跨断层插值
        //   顶部出现果冻状错位/残影）。
        --p->forceSelfPairN; p->forceSelfPair = false; selfPair = true;
    } else if (p->forceSelfPair || hostReset) { p->forceSelfPair = false; selfPair = true; }
    if (hostReset) {
        // ★ 2026-12-20（对齐 MFG-Unlocker 的“resetHistory 走另一条路径且仍会重置”）：生产者/游戏的
        //   reset_history（kFrameResetHistory，来自 DLSS-G/NGX Reset）除了 self-pair 外，还要经过我们
        //   的 SceneDecision detour 强制本批 scene-cut（整批真帧 + 重算历史）。
        mgpu::fg::xefg_scene::request_cut(1);
        static int told_hr = 0;
        if (told_hr < 5) { ++told_hr; std::printf("[own] host reset_history -> forced scene-cut (1 batch) + self-pair\n"); std::fflush(stdout); }
    }
    if (selfPair) {
        ep.previous = ep.current;      // 整帧 self-pair（合未配对语义）
    }
    // ★ 2026-12-23（DiagReadback 归因）：按槽记录本批的自配对/重置/scene-cut 状态，
    //   供批末读回判定（异步槽在 presenter 读到之前可能已被 worker 复用，所以不能用全局 last*）。
    const uint32_t cutsBefore = mgpu::fg::xefg_scene::cut_count().load(std::memory_order_relaxed);
    if (slotMode) {
        auto& asd = p->aSlots[ridx];
        asd.realRes      = p->realTex[rs];
        asd.prevRealRes  = ep.previous.backbuffer.resource;
        asd.selfPair     = selfPair;
        asd.hostReset    = hostReset;
        asd.sceneCuts    = 0u;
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
        // 2026-12-20 MV sign/scale A/B (no game restart needed):
        //   MGPU_OWN_MV_SIGN=1|-1 ; MGPU_OWN_MV_SCALE_FORCE=<v> ; MGPU_OWN_MV_SCALE_MUL=<m>
        {
            static const float s_mv_sign = [] {
                const char* e = std::getenv("MGPU_OWN_MV_SIGN");
                float v = (e != nullptr && e[0] != '\0') ? static_cast<float>(std::atof(e)) : 1.0f;
                return (v < 0.0f) ? -1.0f : 1.0f;
            }();
            if (const char* e = std::getenv("MGPU_OWN_MV_SCALE_FORCE")) {
                const float v = static_cast<float>(std::atof(e));
                if (v != 0.0f) { sx = v; sy = v; }
            }
            if (const char* e = std::getenv("MGPU_OWN_MV_SCALE_MUL")) {
                const float m = static_cast<float>(std::atof(e));
                if (m != 0.0f) { sx *= m; sy *= m; }
            }
            sx *= s_mv_sign; sy *= s_mv_sign;
        }
        // 2026-12-20 jitter A/B: PBZ_NOTES says UE bakes jitter into cameraViewToClip and the
        // jitterOffset y sign is opposite. MGPU_OWN_JITTER_MODE: 0=as-is 1=zero 2=flip.
        int jit_mode = 0;
        if (const char* je = std::getenv("MGPU_OWN_JITTER_MODE")) { jit_mode = std::atoi(je); }
        float jx = kc.jitter_x, jy = kc.jitter_y;
        if (jit_mode == 1) { jx = 0.0f; jy = 0.0f; }
        else if (jit_mode == 2) { jx = -jx; jy = -jy; }
        for (int i = 0; i < 16; ++i) {
            ep.current.viewMatrix[i]       = viewUse[i];
            ep.current.projectionMatrix[i] = projUse[i];
        }
        ep.current.jitterX = jx;
        ep.current.jitterY = jy;
        ep.current.motionVectorScaleX = sx;
        ep.current.motionVectorScaleY = sy;
        if (selfPair || !p->havePrevConst) {
            // 首拍/未配对：previous 与 current 同常量（保持整帧 self-pair 语义）
            for (int i = 0; i < 16; ++i) {
                ep.previous.viewMatrix[i]       = viewUse[i];
                ep.previous.projectionMatrix[i] = projUse[i];
            }
            ep.previous.jitterX = jx;
            ep.previous.jitterY = jy;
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
        p->prevJitX = jx; p->prevJitY = jy;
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
    // ★ 2026-12-19 回滚：self-pair 时把 motionVectorScale 归零会让 XeFG Execute 返回 -4
    //   （真机长跑 222 次失败；上一轮 0 次）。previous=current 本身已足够表达未配对。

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
    // ★★ 2026-12-28：uiMode=2 (BACKBUFFER_UITEXTURE) —— 插值 backbuffer + 用 UI 纹理(颜色+alpha)精修 UI
    if (p->uiMode == 2u && p->uiTex[rs] != nullptr) {
        if (!p->commonScratch) { Bar(list, p->uiTex[rs], p->uiSt[rs], stPs); }
        ep.current.ui = { p->uiTex[rs], 0u, 0u, p->W, p->H };
        if (p->uiTex[rp] != nullptr) {
            if (!p->commonScratch) { Bar(list, p->uiTex[rp], p->uiSt[rp], stPs); }
            ep.previous.ui = { p->uiTex[rp], 0u, 0u, p->W, p->H };
        } else {
            ep.previous.ui = ep.current.ui;
        }
        ep.uiComposition = 1u;
    }
    std::vector<ID3D12Resource*> outp(interp, nullptr);
    // outs：legacy 2 格 parity / async 本槽专属（Execute 的产物只在本槽内使用）
    for (unsigned i = 0; i < interp; ++i) { outp[i] = ob[i]; }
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
    // ★ 2026-12-22：本次 Execute 的 parity/槽 结果清零（切 k/异常时旧值不应被当成成功）
    if (slotMode) { p->aSlots[ridx].result = 0; }
    else { p->lastResultP[epar] = 0; }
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
    // ★ 2026-12-22（流式 Execute，MGPU_OWN_STREAM_EXEC=1 + async + qExec）：
    //   把每张插值帧各记录到**独立命令列表**（L0=宿主 bList，其余 aSlots.oList[i]），
    //   逐条提交到 qExec 并分别 Signal execFence；presenter 呈现第 i 张时只等该张的 fence
    //   ⇒ gen0 只需等第一张算完即可上屏，后续帧的 Execute 尾部与展示重叠。
    ID3D12GraphicsCommandList* postList = list;
    bool streamReady = false;
    // ★ 2026-12-23（切换测试定位）：self-pair / history 重置批**不要**走按输出拆 list 的流式 Execute
    //   —— 库在“断流恢复后首个 self-pair”批上对 Execute(first=i,count=1) 返回 -1000
    //   (XEFG_SWAPCHAIN_RESULT_ERROR_UNKNOWN)，而同一批整批 Execute(first=0,count=0) 返回 0。
    //   self-pair 批只在启动/gap/切场景出现（极少），改走整批路径对性能无影响。
    if (slotMode && p->streamExec && p->qExec != nullptr && p->execFence != nullptr &&
        interp > 1u && !selfPair) {
        auto& asx = p->aSlots[ridx];
        if (asx.oAlloc.size() >= interp && asx.oList.size() >= interp &&
            asx.oAlloc[1] != nullptr && asx.oList[1] != nullptr && asx.oList[interp - 1u] != nullptr) {
            streamReady = true;
            postList = asx.oList[interp - 1u];
        }
    }
    bool streamClosedLast = false;   // 最后一条 oList 是否已 Close（避免失败路径重复 Close → 掩盖原始错误码）
    if (streamReady) {
        bool sfail = false;
        auto& asx = p->aSlots[ridx];
        for (unsigned i = 0; i < interp; ++i) {
            ID3D12GraphicsCommandList* Li = (i == 0u) ? list : asx.oList[i];
            if (i >= 1u) {
                if (FAILED(asx.oAlloc[i]->Reset()) || FAILED(asx.oList[i]->Reset(asx.oAlloc[i], nullptr))) {
                    setRes(-3); sfail = true; break;
                }
            }
            p->lastExec.firstOutput = i;
            p->lastExec.outputCount = 1u;
            const int rc = p->api.Execute(p->ctx, Li, p->lastExec);
            if (rc != 0) {
                setRes(rc); sfail = true;
                if (i >= 1u) {
                    (void)Li->Close();
                    if (i == interp - 1u) { streamClosedLast = true; }
                }
                break;
            }
            // 中间输出列表立即 Close 待提交；最后一张保持打开以记录 post-barriers。
            if (i >= 1u && i < interp - 1u) {
                if (FAILED(Li->Close())) { setRes(-4); sfail = true; break; }
            }
        }
        p->lastExec.firstOutput = 0u;
        p->lastExec.outputCount = 0u;
        if (sfail) {
            // 失败：关闭最后一张（若尚未关闭）并放弃流式（宿主只提交 L0 / 失败批只呈真帧）。
            if (!streamClosedLast && asx.oList[interp - 1u] != nullptr) {
                (void)asx.oList[interp - 1u]->Close();
                streamClosedLast = true;
            }
            asx.streamN = 0u;
            postList = list;
        }
    } else if (per_frame_exec && interp > 0u) {
        // 照 `d3d12_provider.cpp:745-748`：批开始把所有 outputs 迁到 UAV
        for (unsigned i = 0; i < interp; ++i) {
            if (ob[i] != nullptr) {
                Bar(list, ob[i], D3D12_RESOURCE_STATE_COPY_SOURCE,
                    D3D12_RESOURCE_STATE_UNORDERED_ACCESS);
            }
        }
        for (unsigned i = 0; i < interp; ++i) {
            p->lastExec.firstOutput = i;
            p->lastExec.outputCount = 1u;
            const int rc = p->api.Execute(p->ctx, list, p->lastExec);
            if (rc != 0) { setRes(rc); break; }
            // 照 `d3d12_provider.cpp:681-685`：本次填好的输出 → COPY_SOURCE
            if (ob[i] != nullptr) {
                Bar(list, ob[i], D3D12_RESOURCE_STATE_UNORDERED_ACCESS,
                    D3D12_RESOURCE_STATE_COPY_SOURCE);
            }
        }
        // 呈现侧要求 gen 帧是 UAV，迁回去
        for (unsigned i = 0; i < interp; ++i) {
            if (ob[i] != nullptr) {
                Bar(list, ob[i], D3D12_RESOURCE_STATE_COPY_SOURCE,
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
            setRes(p->api.Execute(p->ctx, p->diagList, p->lastExec));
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
            // ★ 2026-12-21 P0：每批 exec 环（默认关；gqeOn 时在 Execute 前后写一对 timestamp）
            unsigned gqe_gs = 0u;
            bool gqe_wrote = false;
            if (interp > 0u && p->gqeOn && p->gqeHeap != nullptr && p->gqeBuf != nullptr &&
                p->fence != nullptr) {
                gqe_gs = static_cast<unsigned>(p->gqeSeq % OwnPresenter::kGqeRing);
                if (p->gqeSlotFv[gqe_gs] == 0 ||
                    p->fence->GetCompletedValue() >= p->gqeSlotFv[gqe_gs]) {
                    p->gqeSlotSeq[gqe_gs] = p->gqeSeq;
                    p->gqeSlotK[gqe_gs] = slotMode ? p->aSlots[ridx].k : p->kExec[epar];
                    p->gqeSlotValid[gqe_gs] = true;
                    p->gqeSlotFv[gqe_gs] = 0;
                    list->EndQuery(p->gqeHeap, D3D12_QUERY_TYPE_TIMESTAMP, gqe_gs * 2u);
                    gqe_wrote = true;
                }
            }
            if (interp > 0u && p->gqHeap != nullptr) { list->EndQuery(p->gqHeap, D3D12_QUERY_TYPE_TIMESTAMP, 0u); }
            setRes((interp > 0u) ? p->api.Execute(p->ctx, list, p->lastExec) : 0);
            if (interp > 0u && p->gqHeap != nullptr) { list->EndQuery(p->gqHeap, D3D12_QUERY_TYPE_TIMESTAMP, 1u); }
            if (gqe_wrote) {
                list->EndQuery(p->gqeHeap, D3D12_QUERY_TYPE_TIMESTAMP, gqe_gs * 2u + 1u);
                p->gqeArm = true;
                p->gqeArmSlot = gqe_gs;
                p->gqeArmSeq = p->gqeSlotSeq[gqe_gs];
                if (slotMode) {
                    p->aSlots[ridx].gqeArmed = true;
                    p->aSlots[ridx].gqeSlot = gqe_gs;
                    p->aSlots[ridx].gqeSeq = p->gqeSlotSeq[gqe_gs];
                } else {
                    p->gqeArmP[epar] = true;
                    p->gqeArmSlotP[epar] = gqe_gs;
                    p->gqeArmSeqP[epar] = p->gqeSlotSeq[gqe_gs];
                }
                p->gqeSeq++;
            }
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
    if (slotMode) {
        p->aSlots[ridx].sceneCuts =
            mgpu::fg::xefg_scene::cut_count().load(std::memory_order_relaxed) - cutsBefore;
    }

    // 用完**还原成 COMMON**：下一批的 `copy_to_local()` 以 COMMON 为 from 解码，
    //   如果这里还原成 COPY_SOURCE，下一批的 decode 状态就会错（同类 bug）。
    if (depth != nullptr) { Bar(postList, depth, stPs, stLocal); }
    if (mv != nullptr)    { Bar(postList, mv,    stPs, stLocal); }
    if (prevDepth != nullptr && prevDepth != depth) { Bar(postList, prevDepth, stPs, stLocal); }
    if (prevMv != nullptr && prevMv != mv)          { Bar(postList, prevMv,    stPs, stLocal); }
    // ★ 后缓冲副本还原成 COMMON（下一批由拷贝队列写入，要求 COMMON）
    if (realSrMoved) { Bar(postList, p->realTex[rs], p->realSt[rs], stLocal); p->realSt[rs] = stLocal; }
    if (prevSrMoved) { Bar(postList, p->realTex[prs], p->realSt[prs], stLocal); p->realSt[prs] = stLocal; }
    if (streamReady) {
        // 关闭最后一条输出列表（post-barriers 已在上面记入），并按成功与否决定 streamN。
        auto& asx = p->aSlots[ridx];
        bool okClose = streamClosedLast ||
                       ((asx.oList[interp - 1u] != nullptr) &&
                        SUCCEEDED(asx.oList[interp - 1u]->Close()));
        if (okClose && p->lastResult == 0) { asx.streamN = interp; }
        else { asx.streamN = 0u; if (!okClose) { setRes(-5); } }
    }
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
    if (slotMode) {
        p->aSlots[ridx].executed = true;
        p->aSlots[ridx].result = p->lastResult;
    }
    return p->lastResult == 0;
}

bool own_presenter_execute(OwnPresenter* p, ID3D12GraphicsCommandList* list,
                           unsigned realIdx, ID3D12Resource* depth, ID3D12Resource* mv,
                           ID3D12Resource* prevDepth, ID3D12Resource* prevMv,
                           unsigned mvW, unsigned mvH, unsigned dpW, unsigned dpH,
                           ID3D12Resource* hudCur, ID3D12Resource* hudPrev,
                           const void* xefgConsts) {
    return own_execute_impl(p, list, realIdx, /*slotMode=*/false, depth, mv, prevDepth, prevMv,
                            mvW, mvH, dpW, dpH, hudCur, hudPrev, xefgConsts);
}

// ★ 2026-12-22（方案 A）：异步批环槽位版 Execute（worker 线程调用；结果/executed/k 记在槽上）。
bool own_presenter_async_execute(OwnPresenter* p, ID3D12GraphicsCommandList* list,
                                 unsigned slot, ID3D12Resource* depth, ID3D12Resource* mv,
                                 ID3D12Resource* prevDepth, ID3D12Resource* prevMv,
                                 unsigned mvW, unsigned mvH, unsigned dpW, unsigned dpH,
                                 ID3D12Resource* hudCur, ID3D12Resource* hudPrev,
                                 const void* xefgConsts) {
    return own_execute_impl(p, list, slot, /*slotMode=*/true, depth, mv, prevDepth, prevMv,
                            mvW, mvH, dpW, dpH, hudCur, hudPrev, xefgConsts);
}

// ★ 2026-12-23（DiagReadback 归因快照）：present_batch 在开头（本槽 release 之前）取一次，
//   避免槽被 worker 重新 acquire 后字段被改写。
struct DiagSlotSnap {
    ID3D12Resource* realRes = nullptr;
    ID3D12Resource* prevRealRes = nullptr;
    bool     selfPair = false;
    bool     hostReset = false;
    uint32_t sceneCuts = 0u;
    uint32_t k = 0u;            // ★ 2026-12-27：本批 Execute 的 k（k-1 = interp）；4X 判定 k==4 / k==5
    bool     valid = false;
};

// ★ 2026-12-11 一次性诊断（`MGPU_OWN_DIAG=1`）：批末把 3 个像素读回并打印。
//   real = realTex（真实帧）/ out = outs[parity][0]（插值帧）/ mv = 本批 MV
//   · mv == 0              ⇒ 运动矢量在传输/解码里丢了
//   · mv != 0 且 out ≈ real ⇒ XeFG 收到 MV 仍在复制（previous/current 参数问题）
void DiagReadback(OwnPresenter* p, bool slotModeIn, const DiagSlotSnap* snapIn = nullptr) {
    if (p == nullptr || p->dev == nullptr) { return; }
    // 读回块偏移（每块 64x64 = 16KB，互不重叠）：录制与（推迟的）读回两处都要用，放函数作用域顶部
    enum : UINT { OFF_REAL = 0x00000u, OFF_OUT0 = 0x04000u, OFF_OUT1 = 0x08000u,
                  OFF_OUT2 = 0x0C000u, OFF_PREV = 0x10000u, OFF_CMV = 0x14000u,
                  OFF_PMV = 0x18000u, OFF_CDP = 0x1C000u, OFF_PDP = 0x20000u,
                  // ★ 2026-12-27：k=5（interp=4）第 4 张插值帧（diagBuf=163840=10×16KB，正好剩一块）
                  OFF_OUT3 = 0x24000u };
    // ★ 2026-12-12：改为**周期性**复查（原来只跑一次）—— 一次性快照若正好落在静止
    //   画面上，`out0/out1/out2` 本来就应该几乎相同，会误判 NOT-4X。
    // ★ 2026-12-23：间隔从 600 改为 251（600 = 4×150，正好与 150 帧数据集的循环周期
    //   锁相 ⇒ 每次都采到同一段静止帧，误判成“streamExec 4X 退化”）。
    // ★ 2026-12-25（消费卡）：**不再阻塞 presenter 线程**。原来提交 diag 列表后直接
    //   WaitForSingleObject(diagEv,1000) 再 Map/打印（实测把 Present 拖到 ~200ms，每 ~8s 一次）。
    //   现在：本轮只提交，读回/打印推迟到下一轮触发（fence 早已完成，只查 GetCompletedValue；
    //   还没完成就跳过本轮，完全不等待）。
    static uint64_t lastDiagBatch = 0;
    static bool diagEverRan = false;
    static bool s_pending = false;
    static uint64_t s_pendingFv = 0;
    static bool s_slotMode = false;
    static bool s_havePrev = true;
    static DiagSlotSnap s_snap{};
    bool slotMode = slotModeIn;
    const DiagSlotSnap* snap = snapIn;
    const bool doDeferred = s_pending;
    if (doDeferred) {
        if (p->diagFence == nullptr || p->diagBuf == nullptr) { s_pending = false; return; }
        if (p->diagFence->GetCompletedValue() < s_pendingFv) { return; }
        s_pending = false;
        slotMode = s_slotMode;
        snap = &s_snap;
    } else if (diagEverRan && (p->dbgBatches - lastDiagBatch) < 251u) {
        return;
    }
    if (!doDeferred) {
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
    const unsigned rs = slotMode ? (p->lastRealIdx & 7u) : (p->lastRs & 3u);
    // ★ 2026-12-12 重写：干净偏移（每块 64x64 = 16KB，互不重叠）+ **画面中心**采样。
    //   旧版 real(0..16383) 与 cur.mv(8192) 重叠，读数被覆盖；采样点在上方静止区，
    //   导致 out0/out1/out2 "恒等" 的假结论。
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
    // ★ 2026-12-20：读回用**真实状态**做 StateBefore（以前写死 COMMON，而 Execute 后
    //   real/MV/DP 实际在 NON_PIXEL_SR ⇒ 非法 barrier，且读回后还原成 COMMON ⇒ 下一轮
    //   decode 的 `Bar(dst, NON_PIXEL_SR->COPY_DEST)` 声明错，偶发解码异常（白点/残影）。
    const auto stMvDp = D3D12_RESOURCE_STATE_NON_PIXEL_SHADER_RESOURCE;
    const D3D12_RESOURCE_STATES stReal = slotMode ? D3D12_RESOURCE_STATE_COMMON : p->realSt[rs];
    ID3D12Resource* realRes = (slotMode && snap != nullptr && snap->realRes != nullptr)
        ? snap->realRes : p->realTex[rs];
    block(realRes,                   OFF_REAL, DXGI_FORMAT_R10G10B10A2_UNORM, "real", stReal);
    ID3D12Resource* prevRealRes = nullptr;
    if (slotMode) {
        // ★ 2026-12-23：slotMode 也能采 prevreal（按槽记录的本批 previous real；self-pair 时=当前帧）
        prevRealRes = (snap != nullptr) ? snap->prevRealRes : nullptr;
        if (prevRealRes == realRes) { prevRealRes = nullptr; }
        block(prevRealRes, OFF_PREV, DXGI_FORMAT_R10G10B10A2_UNORM, "prevreal",
              D3D12_RESOURCE_STATE_COMMON);
    } else {
        prevRealRes = p->realTex[(rs + 3u) & 3u];
        block(prevRealRes, OFF_PREV, DXGI_FORMAT_R10G10B10A2_UNORM, "prevreal",
              p->realSt[(rs + 3u) & 3u]);
    }
    if (slotMode && snap != nullptr && snap->valid) {
        std::printf("[diag3] slot=%u selfPair=%d hostReset=%d sceneCuts=%u prevReal=%p\n",
                    rs, snap->selfPair ? 1 : 0, snap->hostReset ? 1 : 0,
                    snap->sceneCuts, static_cast<void*>(prevRealRes));
    }
    auto* outv = slotMode ? (p->aSlots[rs].outs.empty() ? nullptr : &p->aSlots[rs].outs)
                          : &p->outs[rs & 1u];
    block((outv != nullptr && outv->size() > 0u) ? (*outv)[0] : nullptr, OFF_OUT0,
          DXGI_FORMAT_R10G10B10A2_UNORM, "out0", D3D12_RESOURCE_STATE_UNORDERED_ACCESS);
    block((outv != nullptr && outv->size() > 1u) ? (*outv)[1] : nullptr, OFF_OUT1,
          DXGI_FORMAT_R10G10B10A2_UNORM, "out1", D3D12_RESOURCE_STATE_UNORDERED_ACCESS);
    block((outv != nullptr && outv->size() > 2u) ? (*outv)[2] : nullptr, OFF_OUT2,
          DXGI_FORMAT_R10G10B10A2_UNORM, "out2", D3D12_RESOURCE_STATE_UNORDERED_ACCESS);
    // ★ 2026-12-27：k=5 才需要第 4 张（k<5 时 outs[3] 未写入且状态不确定 → 不拷，避免非法 barrier）
    const uint32_t diagK = (slotMode && snap != nullptr) ? snap->k
                          : static_cast<uint32_t>(p->kExec[rs & 1u]);
    if (diagK >= 5u) {
        block((outv != nullptr && outv->size() > 3u) ? (*outv)[3] : nullptr, OFF_OUT3,
              DXGI_FORMAT_R10G10B10A2_UNORM, "out3", D3D12_RESOURCE_STATE_UNORDERED_ACCESS);
    }
    block(p->lastMv,        OFF_CMV, DXGI_FORMAT_R16G16_FLOAT, "cur.mv",  stMvDp);
    block(p->lastMvPrev,    OFF_PMV, DXGI_FORMAT_R16G16_FLOAT, "prev.mv", stMvDp);
    block(p->lastDepth,     OFF_CDP, DXGI_FORMAT_R32_FLOAT,    "cur.dp",  stMvDp);
    block(p->lastDepthPrev, OFF_PDP, DXGI_FORMAT_R32_FLOAT,    "prev.dp", stMvDp);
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
    // ★ 2026-12-25：不等待、不在此 Map/打印 —— 记 pending，读回推到下一轮触发
    s_pending = true; s_pendingFv = fv; s_slotMode = slotMode;
    s_havePrev = (!slotMode) || (prevRealRes != nullptr);
    s_snap = (snap != nullptr) ? *snap : DiagSlotSnap{};
    return;
    }  // if (!doDeferred)
    void* mp = nullptr;
    if (SUCCEEDED(p->diagBuf->Map(0, nullptr, &mp)) && mp != nullptr) {
        auto at = [&](UINT off) {
            return reinterpret_cast<const uint32_t*>(
                reinterpret_cast<const unsigned char*>(mp) + off);
        };
        struct Blk { UINT off; const char* name; };
        const Blk blks[10] = { { OFF_REAL, "real" }, { OFF_PREV, "prevreal" },
                              { OFF_OUT0, "out0" }, { OFF_OUT1, "out1" }, { OFF_OUT2, "out2" },
                              { OFF_OUT3, "out3" },
                              { OFF_CMV, "cur.mv" }, { OFF_PMV, "prev.mv" },
                              { OFF_CDP, "cur.dp" }, { OFF_PDP, "prev.dp" } };
        for (int bi = 0; bi < 10; ++bi) {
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
        const uint32_t* p3 = at(OFF_OUT3);   // ★ 2026-12-27：k=5 第 4 张插值帧
        double m_r0, m_01, m_12, m_23, m_3r, m_2r, m_pr, m_0r;
        uint32_t b_r0, b_01, b_12, b_23, b_3r, b_2r, b_pr, b0r;
        cmp2(pr, p0, &m_r0, &b_r0);
        cmp2(p0, p1, &m_01, &b_01);
        cmp2(p1, p2, &m_12, &b_12);
        cmp2(p2, p3, &m_23, &b_23);
        cmp2(p3, pr, &m_3r, &b_3r);
        cmp2(p2, pr, &m_2r, &b_2r);
        cmp2(pv, pr, &m_pr, &b_pr);
        cmp2(p0, p0, &m_0r, &b0r);
        // ★ 2026-12-27：k<5 时 out3 未拷贝（读回是旧内容/零）→ 不打印伪读数
        const uint32_t kSnap = (slotMode && snap != nullptr) ? snap->k : 4u;
        if (kSnap < 5u) { m_23 = -1.0; b_23 = 0u; m_3r = -1.0; b_3r = 0u; }
        std::printf("[diag3] 4X-CHECK@center: mad real-out0=%.1f(%u) out0-out1=%.1f(%u)"
                    " out1-out2=%.1f(%u) out2-real=%.1f(%u) out2-out3=%.1f(%u)"
                    " out3-real=%.1f(%u) | prev-real=%.1f(%u)\n",
                    m_r0, b_r0, m_01, b_01, m_12, b_12, m_2r, b_2r,
                    m_23, b_23, m_3r, b_3r, m_pr, b_pr);
        // 结论：相邻帧两两都"明显不同"才算真 4x/5x（阈值 mad>2 或 明显像素>50）
        const bool d01 = (m_01 > 2.0 || b_01 > 50u);
        const bool d12 = (m_12 > 2.0 || b_12 > 50u);
        const bool d0r = (m_r0 > 2.0 || b_r0 > 50u);
        const bool d23 = (m_23 > 2.0 || b_23 > 50u);
        const bool d3r = (m_3r > 2.0 || b_3r > 50u);
        // ★ 2026-12-23：区分“插值退化”与“本批本来就不该有插值”：
        //   · selfPair / hostReset / sceneCuts>0：库按设计输出真帧副本 → EXPECTED-REAL；
        //   · prev≈real（静止/低运动对，m_pr 很小）：out≈real 本来就是正确结果 → STATIC-PAIR。
        //   只有两者都不是、且三帧不互异时才是 NOT-4X。
        const bool selfPair  = slotMode && (snap != nullptr) && snap->selfPair;
        const bool hostReset = slotMode && (snap != nullptr) && snap->hostReset;
        const uint32_t cuts  = (slotMode && snap != nullptr) ? snap->sceneCuts : 0u;
        const bool expectedReal = selfPair || hostReset || (cuts > 0u);
        const bool havePrevReal = s_havePrev;   // ★ 2026-12-25：读回改为推迟，用提交时快照的值
        // 静止/近静止对：中心 64x64 的 prev-real 平均差极小（运动对通常 >50）；此时三张输出≈real 属正确
        // （b_pr 在近静止对里也可能上百个像素差>8，故只用 MAD 判定，阈值 3.0）。
        const bool staticPair = havePrevReal && (m_pr <= 3.0);
        // ★ 2026-12-27：4X 判定要求 k==4（interp==3，正好 out0/out1/out2）；k=3 只有 2 张插值
        //   （out2 是旧批残留）→ SKIP-K；k==5（interp==4）新增 out3 相邻校验 → TRUE-5X/NOT-5X。
        const uint32_t interpSnap = (kSnap >= 2u) ? (kSnap - 1u) : 0u;
        const bool verdict4x = (kSnap == 4u || kSnap == 0u);
        const bool verdict5x = (kSnap == 5u);
        const char* verdict = expectedReal ? "EXPECTED-REAL"
                            : staticPair   ? "STATIC-PAIR"
                            : verdict5x    ? ((d01 && d12 && d23 && d3r) ? "TRUE-5X" : "NOT-5X")
                            : (!verdict4x  ? "SKIP-K"
                                           : ((d01 && d12 && d0r) ? "TRUE-4X" : "NOT-4X"));
        std::printf("[diag3] 4X-VERDICT: %s (out0!=out1:%d out1!=out2:%d out0!=real:%d"
                    " out2!=out3:%d out3!=real:%d"
                    " | selfPair=%d hostReset=%d sceneCuts=%u staticPair=%d havePrevReal=%d k=%u interp=%u)\n",
                    verdict, d01 ? 1 : 0, d12 ? 1 : 0, d0r ? 1 : 0,
                    d23 ? 1 : 0, d3r ? 1 : 0,
                    selfPair ? 1 : 0, hostReset ? 1 : 0, cuts,
                    staticPair ? 1 : 0, havePrevReal ? 1 : 0, kSnap, interpSnap);
        std::fflush(stdout);
        if (std::strcmp(verdict, "NOT-4X") == 0 || std::strcmp(verdict, "NOT-5X") == 0) {
            // ★ 2026-12-27（Wuchang 日志）：低运动边缘也会 NOT-4X（out0≈out1≈out2，但
            //   out 与 real 仍差 2.6–3.0 MAD）→ 不是输出退化，不能触发 DataHold1X。
            //   只有输出帧两两几乎全等且与 real 也几乎全等（MAD<=1.0 且像素<=20）才计。
            const bool allEq = verdict5x
                ? (m_01 <= 1.0 && m_12 <= 1.0 && m_23 <= 1.0 && m_r0 <= 1.0 && b_r0 <= 20u)
                : (m_01 <= 1.0 && m_12 <= 1.0 && m_r0 <= 1.0 && b_r0 <= 20u);
            if (allEq) {
                g_degen_count.fetch_add(1ull, std::memory_order_relaxed);
            }
        }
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
    // ★ 2026-12-26：canvas 尺寸变化（in-proc canvas 重建 / 2k↔4k）→ 重建 readback 并按新尺寸继续
    //   （原来 rb 按首次尺寸建好就固定，换尺寸后 CopyTextureRegion 的 footprint 会与源纹理不符）
    if (g_dump1x.rb != nullptr && (g_dump1x.W != p->W || g_dump1x.H != p->H)) {
        g_dump1x.rb->Release();
        g_dump1x.rb = nullptr;
        g_dump1x.W = 0; g_dump1x.H = 0; g_dump1x.rowPitch = 0;
    }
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

// ★ 2026-12-21 P0：轮询已完成的每批 exec timestamp（映射读回缓冲；无等待）
static void gqe_poll(OwnPresenter* p) {
    if (p == nullptr || !p->gqeOn || p->gqeHeap == nullptr || p->gqeBuf == nullptr ||
        p->fence == nullptr) {
        return;
    }
    bool any = false;
    for (unsigned i = 0; i < OwnPresenter::kGqeRing; ++i) {
        if (p->gqeSlotValid[i] && p->gqeSlotFv[i] != 0 &&
            p->fence->GetCompletedValue() >= p->gqeSlotFv[i]) {
            any = true;
            break;
        }
    }
    if (!any) { return; }
    void* ptr = nullptr;
    if (FAILED(p->gqeBuf->Map(0, nullptr, &ptr)) || ptr == nullptr) { return; }
    const uint64_t* ts = static_cast<const uint64_t*>(ptr);
    for (unsigned i = 0; i < OwnPresenter::kGqeRing; ++i) {
        if (!(p->gqeSlotValid[i] && p->gqeSlotFv[i] != 0 &&
              p->fence->GetCompletedValue() >= p->gqeSlotFv[i])) {
            continue;
        }
        const uint64_t a = ts[i * 2u];
        const uint64_t b = ts[i * 2u + 1u];
        if (b > a && p->gqFreq != 0u) {
            p->gqeRingMs[i] = static_cast<double>(b - a) * 1000.0 /
                              static_cast<double>(p->gqFreq);
            p->gqeLastMs = p->gqeRingMs[i];
            p->gqeLastSeq = p->gqeSlotSeq[i];
            p->gqeLastK = p->gqeSlotK[i];
            // ★ 2026-12-27：diag 日志里的 `[own] gpu: exec=` 也跟随 per-batch 采样值
            //   （原来只在 251 批一次的 DiagReadback 里更新，肉眼看起来 10s 才变一次）。
            p->gqExecMs = p->gqeLastMs;
            ++p->gqeSamples;
        }
        p->gqeSlotValid[i] = false;
        p->gqeSlotFv[i] = 0;
    }
    p->gqeBuf->Unmap(0, nullptr);
}

// ★★ V16：prewarm 期每批调用 —— 解析已 armed 的 exec timestamp query（不 Present），
//   然后非阻塞读回（gqe_poll），让 warmup 结束判据能拿到 GPU exec 样本。
void own_presenter_prewarm_tick(OwnPresenter* p) {
    if (p == nullptr || !p->gqeOn || p->gqeHeap == nullptr || p->gqeBuf == nullptr ||
        p->fence == nullptr || p->queue == nullptr) {
        return;
    }
    if (p->gqeArm) {
        if (p->pwAlloc == nullptr || p->pwList == nullptr) {
            if (p->dev == nullptr) { return; }
            if (FAILED(p->dev->CreateCommandAllocator(D3D12_COMMAND_LIST_TYPE_DIRECT,
                                                      IID_PPV_ARGS(&p->pwAlloc)))) { return; }
            if (FAILED(p->dev->CreateCommandList(0, D3D12_COMMAND_LIST_TYPE_DIRECT,
                                                 p->pwAlloc, nullptr,
                                                 IID_PPV_ARGS(&p->pwList)))) { return; }
            (void)p->pwList->Close();
        }
        if (p->pwLastFv != 0ull && p->fence->GetCompletedValue() < p->pwLastFv) {
            if (p->ev != nullptr) {
                (void)p->fence->SetEventOnCompletion(p->pwLastFv, p->ev);
                (void)WaitForSingleObject(p->ev, 50u);
            }
        }
        p->pwAlloc->Reset();
        p->pwList->Reset(p->pwAlloc, nullptr);
        const unsigned gs = p->gqeArmSlot;
        p->pwList->ResolveQueryData(p->gqeHeap, D3D12_QUERY_TYPE_TIMESTAMP,
                                    gs * 2u, 2u, p->gqeBuf, 0u);
        (void)p->pwList->Close();
        ID3D12CommandList* ls[1] = { p->pwList };
        p->queue->ExecuteCommandLists(1, ls);
        ++p->fv;
        (void)p->queue->Signal(p->fence, p->fv);
        p->gqeSlotFv[gs] = p->fv;
        p->pwLastFv = p->fv;
        p->gqeArm = false;
    }
    gqe_poll(p);
}

// ★ 2026-12-22（方案 A）：统一的批呈现实现。
//   slotMode=false：legacy（realIdx & 3；kExec[parity]/lastResultP[parity]/outs[parity]）；
//   slotMode=true ：异步批环（ridx = 槽号；资源/k/result/executed 全部来自 aSlots[ridx]，
//                  首帧 copy 前 queue->Wait(execFv)，批末 Signal 释放槽）。
static bool own_present_batch(OwnPresenter* p, IDXGISwapChain* chain,
                              ID3D12Resource* const* bb, unsigned bufs, unsigned ridx,
                              bool slotMode, bool forceRealOnly, bool allow_tearing) {
    if (p == nullptr || chain == nullptr || bb == nullptr || p->sw3 == nullptr ||
        p->alloc[0] == nullptr || p->list[0] == nullptr || p->fence == nullptr) {
        return false;
    }
    if (slotMode && ridx >= p->aSlots.size()) { return false; }
    const unsigned rslot = slotMode ? (ridx & 7u) : (ridx & 3u);
    p->lastRealIdx = rslot;      // 本批的 real 槽（DiagReadback/诊断用）
    // ★ 2026-12-23：在批首快照本槽的 Execute 归因状态（释放前取，避免被 worker 下一批改写）。
    DiagSlotSnap diagSnap{};
    if (slotMode && rslot < p->aSlots.size()) {
        const auto& sd = p->aSlots[rslot];
        diagSnap.realRes = sd.realRes;
        diagSnap.prevRealRes = sd.prevRealRes;
        diagSnap.selfPair = sd.selfPair;
        diagSnap.hostReset = sd.hostReset;
        diagSnap.sceneCuts = sd.sceneCuts;
        diagSnap.k = sd.k;
        diagSnap.valid = true;
    }
    const unsigned ppar = (slotMode ? rslot : (ridx & 1u));   // legacy: parity；async: gqe 槽位索引
    gqe_poll(p);
    (void)allow_tearing;
    // ★ 1X（realOnly）：只呈现真实帧 —— k 临时降为 1，不再拷/呈 k-1 张生成帧。
    // ★ 2026-12-15：按本批 parity 取 Execute 时的 k（动态 k 改档不会跨批串扰）。
    const unsigned ke = slotMode ? p->aSlots[rslot].k : p->kExec[ridx & 1u];
    const bool slot_gen_ok = slotMode && p->aSlots[rslot].executed && p->aSlots[rslot].result == 0;
    const bool real_only_eff = p->realOnly || forceRealOnly ||
                               (slotMode && !slot_gen_ok);
    unsigned k = real_only_eff ? 1u : (ke >= 2u ? ke : p->k);
    unsigned interp = (k > 0u) ? (k - 1u) : 0u;
    // ★ V30：输出链一次性前移（见 init 处注释）。只在本批有插值帧时执行，执行后清零。
    if (!real_only_eff && interp > 0u && p->chainTrimLeft > 0) {
        const unsigned trim = (static_cast<unsigned>(p->chainTrimLeft) < interp)
                                  ? static_cast<unsigned>(p->chainTrimLeft) : interp;
        interp -= trim;
        k = interp + 1u;
        p->chainTrimLeft -= static_cast<int>(trim);
        std::printf("[own] chain-trim: dropped %u interp frame(s) this batch (k -> %u)\n", trim, k);
        std::fflush(stdout);
    }
    // ★ 2026-12-22（方案 A/B）：async 模式首帧 copy 前显式等本批 Execute 完成（GPU 侧，不阻塞 CPU）。
    //   Execute 在独立 qExec 上时，等 execFence；否则等 present 队列的 p->fence。
    //   流式 Execute（slot.outFv 非空）：改为**逐帧**在循环内等 outFv[i]（见下），这里不再整批等。
    const bool streamPerFrame = slotMode && !p->aSlots[rslot].outFv.empty();
    if (slotMode && !streamPerFrame && p->aSlots[rslot].execFv != 0ull) {
        if (p->qExec != nullptr && p->execFence != nullptr) {
            p->queue->Wait(p->execFence, p->aSlots[rslot].execFv);
        } else {
            p->queue->Wait(p->fence, p->aSlots[rslot].execFv);
        }
    }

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
        if (on && p->presentSync == 0u && !p->waitableGate && p->perNs > 0 && k > 0u) {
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

    // ★ 2026-12-22（消费端 XeLL 分时 markers）：async 批的 frame_id 由 worker 在本批 prepare 开始时分配
    //   （SIM_START/SIM_END 由 worker 发，RENDERSUBMIT 在 own_record_b 前后发），presenter 这里只发
    //   PRESENT_START/PRESENT_END；非 async 或没分配到 id 时退回在批首一次发齐 0..4。
    uint32_t xellId = 0u;
    bool xellSplit = false;
    if (p->xellPaceOn) {
        if (slotMode && p->aSlots[rslot].xellId != 0u) {
            xellId = p->aSlots[rslot].xellId;
            xellSplit = true;
        } else {
            xellId = ++p->xellPaceId;
        }
        if (p->xellAddMarkerP != nullptr && p->xellPaceCtx != nullptr) {
            if (!xellSplit) {
                (void)p->xellAddMarkerP(p->xellPaceCtx, xellId, 0u);   // SIMULATION_START
                (void)p->xellAddMarkerP(p->xellPaceCtx, xellId, 1u);   // SIMULATION_END
                (void)p->xellAddMarkerP(p->xellPaceCtx, xellId, 2u);   // RENDERSUBMIT_START
                (void)p->xellAddMarkerP(p->xellPaceCtx, xellId, 3u);   // RENDERSUBMIT_END
            }
            (void)p->xellAddMarkerP(p->xellPaceCtx, xellId, 4u);       // PRESENT_START
        }
    }
    // ★ 2026-12-12 黑帧保护：本批 Execute 失败时不要呈现未写入的 outs（那就是黑帧），
    //   该批全部显示真帧（丢插值但不黑）。
    const bool gen_ok = slotMode ? slot_gen_ok : (p->lastResultP[ridx & 1u] == 0);
    for (unsigned i = 0; i < k; ++i) {
        const bool is_real = (i >= interp) || !gen_ok;
        ID3D12Resource* src = is_real ? p->realTex[rslot]
                                      : (slotMode ? p->aSlots[rslot].outs[i]
                                                  : p->outs[ridx & 1u][i]);
        if (src == nullptr) { return false; }
        // ★ 2026-12-22（流式 Execute）：第 i 张只等它自己的 Execute 列表完成（outFv[i]）。
        if (streamPerFrame) {
            const auto& asx = p->aSlots[rslot];
            const uint64_t wfv = (i < asx.outFv.size()) ? asx.outFv[i] : asx.execFv;
            if (wfv != 0ull) {
                if (p->qExec != nullptr && p->execFence != nullptr) {
                    p->queue->Wait(p->execFence, wfv);
                } else {
                    p->queue->Wait(p->fence, wfv);
                }
            }
        }
        // ★ 2026-12-22（方案 B）：waitable 门控 —— 取后缓冲之前等一帧空位（限制在飞帧深度）。
        if (p->waitableGate && p->waitable != nullptr) {
            LARGE_INTEGER w0{}, w1{}, wf{};
            QueryPerformanceCounter(&w0);
            const DWORD wr = WaitForSingleObjectEx(p->waitable, p->waitableTimeoutMs, FALSE);
            QueryPerformanceCounter(&w1);
            QueryPerformanceFrequency(&wf);
            double wms = 0.0;
            if (wf.QuadPart > 0) {
                wms = static_cast<double>(w1.QuadPart - w0.QuadPart) * 1000.0 /
                      static_cast<double>(wf.QuadPart);
            }
            ++p->waitableWaits;
            p->waitableWaitMs += wms;
            if (wms > p->waitableWaitMaxMs) { p->waitableWaitMaxMs = wms; }
            if (wr == WAIT_TIMEOUT) {
                ++p->waitableTimeouts;
                if ((p->waitableTimeouts % 120ull) == 1ull) {
                    std::printf("[own] WARN: waitable timeout #%llu (timeout=%ums, batch=%llu frame=%u/%u)\n",
                                static_cast<unsigned long long>(p->waitableTimeouts),
                                static_cast<unsigned>(p->waitableTimeoutMs),
                                static_cast<unsigned long long>(p->fv), i + 1u, k);
                    std::fflush(stdout);
                }
            }
        }
        const unsigned idx = p->sw3->GetCurrentBackBufferIndex();
        if (idx >= bufs || bb[idx] == nullptr) { return false; }

        // ★ 3 深环：只等"本槽 3 帧前"的那次提交（此时通常早已完成），不把 Execute 的
        //   GPU 时间串进等待里（单 allocator 时每批会多 3~7ms）。
        const unsigned r = p->ring++ % 8u;
        LARGE_INTEGER rw0{}; QueryPerformanceCounter(&rw0);
        const bool need_ring_wait = (p->slotFv[r] > 0 && p->fence->GetCompletedValue() < p->slotFv[r]);
        if (need_ring_wait) {
            (void)p->fence->SetEventOnCompletion(p->slotFv[r], p->ev);
            const DWORD wr = WaitForSingleObject(p->ev, 1000u);
            // ★ 2026-12-27（Khazan 诊断）：present 队列 ring wait 超时 = 上一批的 copy/Present 还没被 GPU 完成。
            if (wr != WAIT_OBJECT_0) {
                static uint64_t s_rto = 0ull;
                if (s_rto < 3ull || (s_rto % 60ull) == 0ull) {
                    const uint64_t doneP = p->fence->GetCompletedValue();
                    const uint64_t doneE = (p->execFence != nullptr) ? p->execFence->GetCompletedValue() : 0ull;
                    std::printf("[own] WARN: ring wait timeout (slotFv=%llu fence=%llu"
                                " execFence=%llu fv=%llu slot=%u k=%u)\n",
                                static_cast<unsigned long long>(p->slotFv[r]),
                                static_cast<unsigned long long>(doneP),
                                static_cast<unsigned long long>(doneE),
                                static_cast<unsigned long long>(p->fv), rslot, k);
                    std::fflush(stdout);
                }
                ++s_rto;
            }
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
        // ★ 2026-12-21 P0：本批 Execute 的 timestamp pair 在这里（首帧 list）Resolve 到读回缓冲；
        //   同一队列、Execute list 已在本批更早提交 ⇒ 顺序保证。完成由本 list 的 fence 标记。
        int gqe_resolve_slot = -1;
        if (slotMode) {
            if (i == 0u && p->gqeOn && p->aSlots[rslot].gqeArmed &&
                p->gqeHeap != nullptr && p->gqeBuf != nullptr) {
                const unsigned gs = p->aSlots[rslot].gqeSlot;
                lst->ResolveQueryData(p->gqeHeap, D3D12_QUERY_TYPE_TIMESTAMP, gs * 2u, 2u,
                                      p->gqeBuf, gs * 16u);
                p->aSlots[rslot].gqeArmed = false;
                if (p->gqeArmSlot == gs) { p->gqeArm = false; }
                p->gqeSlotFv[gs] = 0;
                gqe_resolve_slot = static_cast<int>(gs);
            }
        } else if (i == 0u && p->gqeOn && p->gqeArmP[ppar] && p->gqeHeap != nullptr && p->gqeBuf != nullptr) {
            const unsigned gs = p->gqeArmSlotP[ppar];
            lst->ResolveQueryData(p->gqeHeap, D3D12_QUERY_TYPE_TIMESTAMP, gs * 2u, 2u,
                                  p->gqeBuf, gs * 16u);
            p->gqeArmP[ppar] = false;
            if (p->gqeArmSlot == gs) { p->gqeArm = false; }
            p->gqeSlotFv[gs] = 0;
            gqe_resolve_slot = static_cast<int>(gs);
        }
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
        uint64_t cfv = 0ull;
        {
            // ★ 2026-12-22（方案 A）：与 worker 的 Execute 提交共用 p->queue/p->fv → 串行化
            std::lock_guard<std::mutex> flk(p->fvMu);
            p->queue->ExecuteCommandLists(1, ls);
            ++p->fv;
            (void)p->queue->Signal(p->fence, p->fv);
            cfv = p->fv;
        }
        p->slotFv[r] = cfv;
        if (gqe_resolve_slot >= 0) {
            p->gqeSlotFv[static_cast<unsigned>(gqe_resolve_slot)] = cfv;
            gqe_resolve_slot = -1;
        }

        // ★★ 逐帧定相（2026-12-11 v2）：三个机制一起上
        //   1) 每帧用**真实翻转**重锚：网格跟面板走，消除“名义 1/120 与实际周期”的累积漂移；
        //   2) 周期自适应：用 SyncRefreshCount/SyncQPCTime 差分估计，EMA 平滑；
        //   3) 迟到整格跳过（不传染）：已经过了目标 vblank 就直接跳到下一格。
        // ★ lock_frame 形态（MGPU_OWN_PRESENT_SYNC=0）：**整段跳过**。
        //   那边是 Present(0,0) + maxlat=1 + 小 buffers，由面板深度 1 自己节流，
        //   软件定相只会把提交压到 vblank 前 0.6ms，反而让 copy 没时间落地（41 §3 的 H1/H3）。
        // ★ 2026-12-11（MGPU_OWN_PACE=0）：供给被限帧器钉成 30.000 时同样要跳过 ——
        //   两套同频率、不同相位的网格只会互相抢格（真机：skips=361 ⇒ present 37.9~40.6ms）。
        // ★ 2026-12-22（方案 B）：Present(0,0)+waitable 时也允许用软件 vblank 网格（MGPU_OWN_PACE=1）
        //   把每次 Present 对齐到面板 vblank，避免 sync=0 + floor 的相位漂移丢 vblank。
        if ((p->presentSync != 0u || (p->waitableGate && p->waitablePresent0)) && !p->paceOff) {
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
                        "ringWait avg=%.2fms max=%.2fms n=%llu | capW=%.2fms/%.0f floorW=%.2fms/%.0f | "
                        "waitable n=%llu avg=%.2fms max=%.2fms to=%llu | xell n=%llu avg=%.2fms\n",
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
                        static_cast<double>(p->floorWaitN),
                        static_cast<unsigned long long>(p->waitableWaits),
                        (p->waitableWaits > 0 ? p->waitableWaitMs / static_cast<double>(p->waitableWaits) : 0.0),
                        p->waitableWaitMaxMs,
                        static_cast<unsigned long long>(p->waitableTimeouts),
                        static_cast<unsigned long long>(p->xellSleeps),
                        (p->xellSleeps > 0 ? p->xellSleepMs / static_cast<double>(p->xellSleeps) : 0.0));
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
            // ★ 2026-12-22：waitable（frame-latency waitable）+ Present(1,0) 时，DXGI waitable 本身
            //   就是 120Hz 节拍门（无 floor 时 waitable 阻塞 avg ~6.1ms）；但复现台 3 轮 A/B：
            //     nofloor: ratio 0.9916 / 0.9596(离群) / 0.9947，submit_stall 11~38
            //     floor  : ratio 0.9825 / 0.9779 / 0.9916，submit_stall 3~4
            //   nofloor 偶发提交 stall 明显更多、延迟中位数互有胜负（2077 未做真机 A/B），
            //   故**默认保持 floor ON**；`MGPU_FRAME_FLOOR=0` 关闭（省 CPU/让 waitable 节拍），
            //   `=auto` 仅在 waitable+Present(1,0) 时自动关。
            static const int floor_mode = [] {
                const char* e = std::getenv("MGPU_FRAME_FLOOR");
                if (e == nullptr || e[0] == '\0') { return 1; }       // 默认 ON
                if (e[0] == '0') { return 0; }                         // 强制 OFF
                if (e[0] == 'a' || e[0] == 'A') { return 2; }          // auto
                return 1;                                              // '1' 强制 ON
            }();
            const bool floor_auto_off =
                (floor_mode == 2) && p->waitableGate && (p->waitable != nullptr) &&
                (p->presentSync != 0u);
            static bool s_warned_auto = false;
            if (floor_auto_off && !s_warned_auto) {
                s_warned_auto = true;
                std::printf("[own] floor: auto-off (waitable gate + Present(1,0)) \n");
                std::fflush(stdout);
            }
            const bool floor_on = (floor_mode != 0) && !floor_auto_off;
            static int64_t s_last_pres_ns = 0;
            // ★★ 2026-12-13（**重要**）：floor 只在 `Present(sync=1)` 形态下启用。
            //   实测（复现台）：`MGPU_OWN_PRESENT_SYNC=0` + floor ⇒ 主线程在 25.7ms 里
            //   Sleep/spin，**不抽干 WGC** ⇒ 帧池溢出 ⇒ `ring_starve` 每毫秒涨数千、
            //   批率掉到 1–4/s（`other.idle` 2.5s）。而 `sync=0` 下 Present(0,0) 不阻塞，
            //   burst 的根因就在那里 —— 正确做法是把 sync 设回 1，不是靠软件睡。
            static bool s_warned = false;
            if (floor_on && p->presentSync == 0u && !p->waitableGate && !s_warned) {
                s_warned = true;
                std::printf("[own] WARN: presentSync=0 -> frame-floor disabled "
                            "(它会饿死 WGC)；burst/0-200-0 请改用 MGPU_OWN_PRESENT_SYNC=1\n");
                std::fflush(stdout);
            }
            if (floor_on && (p->presentSync != 0u || p->waitableGate) && p->perNs > 0) {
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

        // ★ 2026-12-22：PresentationStart 时间戳（flip_trace.t_pcall_us；纯 trace，关时零开销）
        int64_t t_pcall_us = 0;
        {
            mgpu::trace::TraceSink& ft0 = mgpu::trace::flip_trace();
            if (ft0.on()) {
                LARGE_INTEGER fq{}, qp{};
                QueryPerformanceFrequency(&fq);
                QueryPerformanceCounter(&qp);
                if (fq.QuadPart > 0) {
                    t_pcall_us = static_cast<int64_t>(static_cast<double>(qp.QuadPart) * 1e6 /
                                                      static_cast<double>(fq.QuadPart));
                }
            }
        }
        const UINT psync = p->waitablePresent0 ? 0u : p->presentSync;
        const HRESULT hr = chain->Present(psync, 0u);
        // ★ 2026-12-21 P1：翻转级显示真值（MGPU_FLIP_TRACE=1；默认关）
        {
            mgpu::trace::TraceSink& ft = mgpu::trace::flip_trace();
            if (ft.on()) {
                LARGE_INTEGER fq{}, qp{};
                QueryPerformanceFrequency(&fq);
                QueryPerformanceCounter(&qp);
                const int64_t t_us = (fq.QuadPart > 0)
                    ? static_cast<int64_t>(static_cast<double>(qp.QuadPart) * 1e6 /
                                           static_cast<double>(fq.QuadPart)) : 0;
                DXGI_FRAME_STATISTICS fs{};
                int64_t sync_us = 0; uint32_t fr = 0u, fp = 0u;
                if (SUCCEEDED(chain->GetFrameStatistics(&fs)) && fs.SyncQPCTime.QuadPart != 0) {
                    if (fq.QuadPart > 0) {
                        sync_us = static_cast<int64_t>(
                            static_cast<double>(fs.SyncQPCTime.QuadPart) * 1e6 /
                            static_cast<double>(fq.QuadPart));
                    }
                    fr = fs.SyncRefreshCount; fp = fs.PresentCount;
                }
                static uint64_t s_fseq = 0;
                const uint32_t capfid_row = slotMode ? p->aSlots[rslot].capFid : p->capFid;
                const int64_t ready_us_row = slotMode
                    ? static_cast<int64_t>(p->aSlots[rslot].readyUs) : 0;
                ft.Row("%lld,%llu,%llu,%u,%u,%d,0x%08lX,%lld,%u,%u,%u,%lld,%lld",
                       static_cast<long long>(t_us),
                       static_cast<unsigned long long>(++s_fseq),
                       static_cast<unsigned long long>(cfv),
                       i, k, is_real ? 1 : 0, static_cast<unsigned long>(hr),
                       static_cast<long long>(sync_us), fr, fp, capfid_row,
                       static_cast<long long>(t_pcall_us),
                       static_cast<long long>(ready_us_row));
                ft.Tick();
            }
        }
        if (FAILED(hr)) {
            std::printf("[own] Present[%u/%u] hr=0x%08lX\n", i + 1u, k,
                        static_cast<unsigned long>(hr));
            std::fflush(stdout);
            return false;
        }
        if (dump_this) { dump1x_finish(p, p->fv); }
    }
    // ★ 2026-12-22（消费端 XeLL 节拍实验）：批末 PRESENT_END + xellSleep(id+1)（模拟 MFG-Unlocker 的 AfterPresent）。
    if (p->xellPaceOn && p->xellPaceCtx != nullptr) {
        if (p->xellAddMarkerP != nullptr) {
            (void)p->xellAddMarkerP(p->xellPaceCtx, xellId, 5u);   // PRESENT_END
        }
        if (p->xellSleepP != nullptr) {
            LARGE_INTEGER xs0{}, xs1{}, xsf{};
            QueryPerformanceCounter(&xs0);
            (void)p->xellSleepP(p->xellPaceCtx, xellId + 1u);
            QueryPerformanceCounter(&xs1);
            QueryPerformanceFrequency(&xsf);
            if (xsf.QuadPart > 0) {
                p->xellSleepMs += static_cast<double>(xs1.QuadPart - xs0.QuadPart) * 1000.0 /
                                  static_cast<double>(xsf.QuadPart);
            }
            ++p->xellSleeps;
        }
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
        // ★ 2026-12-24（P2 DiagReadback race）：采样必须在 slotMode 释放槽（Signal + inUse=false）
        //   **之前**执行 —— 否则 worker 可在 DiagReadback 拷贝这些槽资源的同时复用/覆盖该槽。
        // ★ 2026-12-25：DiagReadback 改非阻塞后，**每 60 批都问一次**（它内部仍按 251 批节流提交；
        //   推迟的读回/打印在 fence 完成后的下一次 60 批 tick 立即打印，短 epoch 也能看到 4X-VERDICT）。
        if (diag_on && p->lastMv != nullptr &&
            (slotMode || p->lastResultP[ppar] == 0) &&
            (++diag_n % 60ull) == 0ull) {
            DiagReadback(p, slotMode, &diagSnap);
        }
    }
    // ★ 2026-12-22（方案 A）：async 槽批呈现完毕 → Signal 释放槽（GPU 侧完成所有本批 copy 后 worker 可复用）。
    if (slotMode) {
        std::lock_guard<std::mutex> flk(p->fvMu);
        ++p->fv;
        (void)p->queue->Signal(p->fence, p->fv);
        p->aSlots[rslot].releaseFv = p->fv;
        p->aSlots[rslot].inUse = false;
    }
    return true;
}

bool own_presenter_present(OwnPresenter* p, IDXGISwapChain* chain,
                           ID3D12Resource* const* bb, unsigned bufs, unsigned realIdx,
                           bool allow_tearing) {
    return own_present_batch(p, chain, bb, bufs, realIdx & 3u, /*slotMode=*/false,
                             /*forceRealOnly=*/false, allow_tearing);
}

// ★ 2026-12-22（方案 A）：异步批环槽位呈现（presenter 线程；Execute 已在 worker 完成）。
bool own_presenter_present_slot(OwnPresenter* p, IDXGISwapChain* chain,
                                ID3D12Resource* const* bb, unsigned bufs, unsigned slot,
                                bool allow_tearing, bool force_real_only) {
    return own_present_batch(p, chain, bb, bufs, slot, /*slotMode=*/true,
                             force_real_only, allow_tearing);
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
// ★ 2026-12-27（FG 数据有效性）：Execute 输出退化（diag NOT-4X）单调计数
uint64_t own_presenter_degenerate_count() {
    return g_degen_count.load(std::memory_order_relaxed);
}

double own_presenter_exec_ms(const OwnPresenter* p, uint64_t* out_seq) {
    if (out_seq != nullptr) { *out_seq = (p != nullptr) ? p->gqeLastSeq : 0ull; }
    if (p == nullptr || !p->gqeOn || p->gqeLastMs < 0.0) { return -1.0; }
    return p->gqeLastMs;
}

// ★ 2026-12-27：最近一次 exec 样本对应的 Execute k（0=未知）；host 用来丢弃跨档样本。
unsigned own_presenter_exec_k(const OwnPresenter* p) {
    if (p == nullptr || !p->gqeOn || p->gqeLastMs < 0.0) { return 0u; }
    return p->gqeLastK;
}

// ★ 2026-12-15：自持呈现只有在 uiMode=AUTO(0)/BACKBUFFER_HUDLESS(4) 时才把 hudless
//   交给库（见 Execute 里的 uiComposition 判定）。其余模式（NONE=1 等）不看 hudless ⇒
//   宿主 prep 侧可跳过整条 HUDless 重建（真机实测 hud=2.0~5.5ms/批纯浪费）。
int own_presenter_ui_mode(const OwnPresenter* p) {
    return (p != nullptr) ? static_cast<int>(p->uiMode) : 0;
}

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
void own_presenter_set_interp_rect(OwnPresenter* p, uint32_t base_x, uint32_t base_y,
                                   uint32_t w, uint32_t h) {
    if (p == nullptr) { return; }
    // 与 OptiScaler XeFG_Dx12.cpp:950-966 同形：0/过大 ⇒ 调用方传画布尺寸；这里原样存，
    // Execute 时再判 have_rect（w/h 落在 (16..W/H) 才用 base/size，否则全屏）。
    if (w == 0u || h == 0u || w > p->W || h > p->H) {
        p->interpX = 0u; p->interpY = 0u; p->interpW = 0u; p->interpH = 0u;
        return;
    }
    p->interpX = base_x; p->interpY = base_y; p->interpW = w; p->interpH = h;
}

void own_presenter_set_cap_fid(OwnPresenter* p, uint32_t cap_fid) {
    if (p != nullptr) { p->capFid = cap_fid; }
}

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

void own_presenter_set_force_self_pair_batches(OwnPresenter* p, int n) {
    if (p != nullptr) { p->forceSelfPairN = (n > 0) ? n : 0; }
}

// ★ 2026-12-20：切档只做 history reset（不重建 context/port）——改成走 MFG-Unlocker 的成熟方案：
//   SceneDecision detour 强制接下来若干批 scene-cut（整批真帧副本 + 重算历史）。
//   之前实验性的 current.reserved0=1 已被回退（真机 2077 崩溃）。
void own_presenter_request_reset_history(OwnPresenter* p) {
    // ★ 2026-12-26（85 §17）：静态/动态核实：libxess_fg 1.3.1.78 的 SceneDecision（0x18A300）只被
    //   SDK swapchain 包装层的 vtable 方法（0x18B210，经 thunk 0x4670）调用；内部 Execute 入口
    //   0x185800（函数 0x185800-0x1865B1）的调用图到不了那里，全套日志 cut_count 恒 0。
    //   ⇒ 本路径下 scene-cut 由调用方语义等价实现：self-pair（previous=current，整帧自配）——
    //   该批输出=真帧副本 + XeFG 零运动重算 history；连续 2 批（本批 + 下一批）保证首个真插值批
    //   不跨断层（85 §16.2 的停发恢复 settle 同此机制）。
    if (p != nullptr) {
        p->forceSelfPair = true;
        if (p->forceSelfPairN < 2) { p->forceSelfPairN = 2; }
    }
    mgpu::fg::xefg_scene::request_cut(2);   // 保留（若将来改走 SDK swapchain 路径仍生效）
    std::printf("[own] history reset: force 2 self-pair batches "
                "(prev=current; internal Execute has no SceneDecision)\n");
    std::fflush(stdout);
}

// ★ 2026-12-20（DLSS 档位切换伪影）：ring 重排版后旧的 previous MV/DP 指针已失效
//   （ring shutdown 释放了 mv_local_/depth_local_）。清掉缓存并强制下一批 self-pair，
//   同时清 previous 常量记忆（换尺寸后投影/jitter 语义重置）。
void own_presenter_invalidate_prev(OwnPresenter* p) {
    if (p == nullptr) { return; }
    p->prevMvRes     = nullptr;
    p->prevDepthRes  = nullptr;
    p->prevRealRes   = nullptr;
    p->havePrevBatch = false;
    p->havePrevConst = false;
    p->lastMvPrev    = nullptr;
    p->lastDepthPrev = nullptr;
    p->forceSelfPair = true;
    // ★ 2026-12-20（重建 presenter 后）：新实例的 havePrev 为 false 会让 Execute 直接早退
    //   而不写 outputs（present 会呈现未初始化 output）；置 true 后按 forceSelfPair 走
    //   整帧 self-pair 的完整 Execute（输出=当前真帧）。
    p->havePrev      = true;
}

// ★ 2026-12-20（切档彻底重置 · 库级冷重载）：见头文件说明。
//   旧实例不卸载（libxess_fg 的 DllMain detach 已知会 0xC0000005），每次都复制一个新文件名
//   libxess_fg_g<N>.dll 并 LoadLibrary，得到全新的库进程级静态状态。
bool own_presenter_cold_reload_fg() {
    static const bool en = [] {
        const char* e = std::getenv("MGPU_XEFG_COLD_RELOAD");
        return !(e != nullptr && e[0] == '0');       // 默认开；=0 回到旧行为（只 restore/reinstall port）
    }();
    if (!en) { return false; }
    HMODULE cur = GetModuleHandleA("libxess_fg.dll");
    if (cur == nullptr) { return false; }
    wchar_t src[MAX_PATH]{};
    if (GetModuleFileNameW(cur, src, MAX_PATH) == 0) { return false; }
    std::filesystem::path p(src);
    const std::wstring dir = p.parent_path().wstring();
    const std::wstring stem = p.stem().wstring();          // "libxess_fg"
    static unsigned s_gen = 0;
    wchar_t dst[MAX_PATH]{};
    for (int t = 0; t < 1000; ++t) {
        ++s_gen;
        std::wstring name = stem + L"_g" + std::to_wstring(s_gen) + L".dll";
        const wchar_t* fmt = (dir.back() == L'\\' || dir.back() == L'/') ? L"%s%s" : L"%s\\%s";
        std::swprintf(dst, MAX_PATH, fmt, dir.c_str(), name.c_str());
        if (GetFileAttributesW(dst) == INVALID_FILE_ATTRIBUTES) { break; }
    }
    if (!CopyFileW(src, dst, FALSE)) {
        std::printf("[own] xfg cold reload: CopyFileW failed err=%lu\n", GetLastError());
        std::fflush(stdout);
        return false;
    }
    HMODULE nm = LoadLibraryW(dst);
    if (nm == nullptr) {
        std::printf("[own] xfg cold reload: LoadLibraryW failed err=%lu (%ls)\n", GetLastError(), dst);
        std::fflush(stdout);
        return false;
    }
    g_fg_module = nm;
    std::printf("[own] xfg cold reload: new libxess_fg instance gen=%u base=%p (old kept loaded)\n",
                s_gen, static_cast<void*>(nm));
    std::fflush(stdout);
    return true;
}

// ★ 2026-12-20（尺寸变化 → XeFG 模型重置）：等 presenter 所有 GPU 提交完成（销毁前）。
// 2026-12-20（切档彻底重置）：还原 xefg-mfg ported model / shader port 的补丁；
//   下一次 own_presenter_create -> mfg_install_port() 会重新 Install（State() 为空 → 真正重装）。
void own_presenter_xefg_restore_port() {
    if (xefg_mfg::Installed()) {
        xefg_mfg::Restore();
        std::printf("[own] xefg-mfg port restored (will re-install on recreate)\n");
        std::fflush(stdout);
    }
}

// ============================================================================
//  ★ 2026-12-22（方案 A，docs/rewrite/71 §3）：异步批环的 worker/presenter 接口。
// ============================================================================
static uint64_t own_qpc_us() {
    LARGE_INTEGER fq{}, qp{};
    QueryPerformanceFrequency(&fq);
    QueryPerformanceCounter(&qp);
    if (fq.QuadPart <= 0) { return 0ull; }
    return static_cast<uint64_t>(static_cast<double>(qp.QuadPart) * 1e6 /
                                 static_cast<double>(fq.QuadPart));
}

bool own_presenter_async_on(const OwnPresenter* p) {
    return p != nullptr && p->asyncOn;
}

unsigned own_presenter_async_slots(const OwnPresenter* p) {
    return (p != nullptr) ? static_cast<unsigned>(p->aSlots.size()) : 0u;
}

// 取一个空闲槽：必须 !inUse 且 releaseFv 已完成（GPU 读完该槽的旧内容）。
// 返回槽号；超时/未启用返回 -1。
int own_presenter_async_acquire(OwnPresenter* p) {
    if (p == nullptr || !p->asyncOn || p->aSlots.empty()) { return -1; }
    const uint64_t t0 = own_qpc_us();
    const unsigned n = static_cast<unsigned>(p->aSlots.size());
    for (;;) {
        const uint64_t done = (p->fence != nullptr) ? p->fence->GetCompletedValue() : 0ull;
        // ★ 轮转取槽；且禁止复用上一批 Execute 的槽（previous real 必须与 current 不同）。
        for (unsigned k = 0; k < n; ++k) {
            const unsigned i = (p->asyncNextSlot + k) % n;
            if (i == p->asyncLastExec) { continue; }
            auto& s = p->aSlots[i];
            if (s.inUse) { continue; }
            if (s.releaseFv != 0ull && done < s.releaseFv) { continue; }
            // 被 discard 的槽：Execute 可能仍在 qExec 上执行 → 未完成前不复用。
            if (s.execFv != 0ull && p->execFence != nullptr &&
                p->execFence->GetCompletedValue() < s.execFv) { continue; }
            p->asyncNextSlot = (i + 1u) % n;
            s.inUse = true;
            s.execFv = 0ull;
            s.releaseFv = 0ull;
            s.copyFv = 0ull;
            s.readyUs = 0ull;
            s.k = 0u;
            s.result = 0;
            s.executed = false;
            s.capFid = 0u;
            s.gqeArmed = false;
            s.gqeSlot = 0u;
            s.gqeSeq = 0ull;
            s.outFv.clear();
            s.streamN = 0u;
            s.xellId = 0u;
            s.realRes = nullptr;
            s.prevRealRes = nullptr;
            s.selfPair = false;
            s.hostReset = false;
            s.sceneCuts = 0u;
            return static_cast<int>(i);
        }
        const uint64_t el = own_qpc_us() - t0;
        if (el > 1000000ull) {
            static uint64_t s_told = 0ull;
            // ★ 2026-12-27（Khazan 白屏/卡死诊断）：超时时把 4 个槽的状态 + 两条 fence 进度打出来
            //   （inUse / releaseFv(p->fence) / execFv(execFence)），定位是 present 队列卡住还是
            //   qExec 的 Execute 没完成。
            if (s_told < 3ull || (s_told % 50ull) == 0ull) {
                const uint64_t doneP = (p->fence != nullptr) ? p->fence->GetCompletedValue() : 0ull;
                const uint64_t doneE = (p->execFence != nullptr) ? p->execFence->GetCompletedValue() : 0ull;
                std::printf("[own] ASYNC acquire timeout (>1s, slots=%u) -> drop batch"
                            " (told=%llu lastExec=%d fence=%llu execFence=%llu)\n",
                            static_cast<unsigned>(p->aSlots.size()),
                            static_cast<unsigned long long>(s_told),
                            (p->asyncLastExec == 0xFFFFFFFFu) ? -1 : static_cast<int>(p->asyncLastExec),
                            static_cast<unsigned long long>(doneP),
                            static_cast<unsigned long long>(doneE));
                for (unsigned i = 0; i < n; ++i) {
                    const auto& sd = p->aSlots[i];
                    std::printf("[own]   slot%u inUse=%d relFv=%llu(wait=%d) execFv=%llu(wait=%d)"
                                " k=%u res=%d exec=%d\n",
                                i, sd.inUse ? 1 : 0,
                                static_cast<unsigned long long>(sd.releaseFv),
                                (sd.releaseFv != 0ull && doneP < sd.releaseFv) ? 1 : 0,
                                static_cast<unsigned long long>(sd.execFv),
                                (sd.execFv != 0ull && doneE < sd.execFv) ? 1 : 0,
                                sd.k, sd.result, sd.executed ? 1 : 0);
                }
                std::fflush(stdout);
            }
            ++s_told;
            return -1;
        }
        Sleep(0);
    }
}

// B 段：重置本槽的 DIRECT allocator/list 并返回（worker 在其上记录 Execute）。
bool own_presenter_async_reset_slot_lists(OwnPresenter* p, unsigned slot,
                                          ID3D12CommandAllocator** out_alloc,
                                          ID3D12GraphicsCommandList** out_list) {
    if (p == nullptr || !p->asyncOn || slot >= p->aSlots.size()) { return false; }
    auto& s = p->aSlots[slot];
    if (s.alloc == nullptr || s.list == nullptr) { return false; }
    if (out_alloc != nullptr) { *out_alloc = s.alloc; }
    if (out_list != nullptr) { *out_list = s.list; }
    if (FAILED(s.alloc->Reset()) || FAILED(s.list->Reset(s.alloc, nullptr))) { return false; }
    return true;
}

void own_presenter_async_set_copy_fv(OwnPresenter* p, unsigned slot, uint64_t fv) {
    if (p == nullptr || !p->asyncOn || slot >= p->aSlots.size()) { return; }
    p->aSlots[slot].copyFv = fv;
}

void own_presenter_async_set_fid(OwnPresenter* p, unsigned slot, uint32_t cap_fid) {
    if (p == nullptr || !p->asyncOn || slot >= p->aSlots.size()) { return; }
    p->aSlots[slot].capFid = cap_fid;
}

// 1X/无 MV（不跑 Execute）：标成本批只呈真帧（present_slot 会降为 k=1）。
void own_presenter_async_mark_1x(OwnPresenter* p, unsigned slot) {
    if (p == nullptr || !p->asyncOn || slot >= p->aSlots.size()) { return; }
    auto& s = p->aSlots[slot];
    s.executed = false;
    s.result = 0;
    s.k = 1u;
}

// ★ 2026-12-23（P1.1 闭环）：某槽的 B 提交时刻（QPC µs，readyUs；0=未提交）。
uint64_t own_presenter_async_ready_us(const OwnPresenter* p, unsigned slot) {
    if (p == nullptr || !p->asyncOn || slot >= p->aSlots.size()) { return 0ull; }
    return p->aSlots[slot].readyUs;
}

// ★ 2026-12-23（latest-wins 丢弃）：已提交但决定不呈现的槽。
//   保留 execFv：acquire 在 qExec 完成前会跳过它（GPU 还在用它的资源）；不 Signal 释放。
void own_presenter_async_discard(OwnPresenter* p, unsigned slot) {
    if (p == nullptr || !p->asyncOn || slot >= p->aSlots.size()) { return; }
    auto& s = p->aSlots[slot];
    s.inUse = false;
    s.releaseFv = 0ull;
    s.k = 0u;
    s.result = -1;
}

// 放弃一个已 acquire 但未提交的槽（A 拷贝失败等）：直接归还，不呈现、不 Signal。
void own_presenter_async_cancel(OwnPresenter* p, unsigned slot) {
    if (p == nullptr || !p->asyncOn || slot >= p->aSlots.size()) { return; }
    auto& s = p->aSlots[slot];
    s.execFv = 0ull;
    s.releaseFv = 0ull;
    s.executed = false;
    s.result = -1;
    s.k = 0u;
    s.inUse = false;
}

// 提交本批（B list 可空 = 无 Execute，只排 fence 顺序）：
//   {queue waits 已由调用方在此之前排好} + ExecuteCommandLists + ++fv + Signal(p->fence, fv)
//   写入槽的 execFv/readyUs。全部在 fvMu 内（fence 值顺序 = 提交顺序）。
uint64_t own_presenter_async_submit(OwnPresenter* p, unsigned slot, ID3D12CommandList* list) {
    if (p == nullptr || !p->asyncOn || slot >= p->aSlots.size() ||
        p->queue == nullptr || p->fence == nullptr) {
        return 0ull;
    }
    std::lock_guard<std::mutex> flk(p->fvMu);
    auto& s = p->aSlots[slot];
    if (p->qExec != nullptr && p->execFence != nullptr) {
        // ★ 方案 B 续：Execute 在独立 qExec 上提交并 Signal execFence（不与 present copy 抢队列）。
        if (list != nullptr) {
            ID3D12CommandList* ls[1] = { list };
            p->qExec->ExecuteCommandLists(1, ls);
        }
        ++p->execFvCounter;
        (void)p->qExec->Signal(p->execFence, p->execFvCounter);
        s.execFv = p->execFvCounter;
        s.readyUs = own_qpc_us();
        p->asyncLastExec = slot;
        return p->execFvCounter;
    }
    if (list != nullptr) {
        ID3D12CommandList* ls[1] = { list };
        p->queue->ExecuteCommandLists(1, ls);
    }
    ++p->fv;
    (void)p->queue->Signal(p->fence, p->fv);
    s.execFv = p->fv;
    s.readyUs = own_qpc_us();
    // 记录"上一批 Execute 的槽"：acquire 会跳过它，保证下一批 previous real ≠ current real。
    p->asyncLastExec = slot;
    return p->fv;
}

// ★ 方案 B 续：返回独立 Execute 队列（nullptr = 未启用/创建失败，调用方应退回 h.queue）。
ID3D12CommandQueue* own_presenter_async_exec_queue(const OwnPresenter* p) {
    return (p != nullptr && p->asyncOn) ? p->qExec : nullptr;
}

// ★ 2026-12-22（流式 Execute）：提交按输出拆分的命令列表，逐条 Signal execFence，写 slot.outFv[]。
bool own_presenter_async_stream_ready(const OwnPresenter* p, unsigned slot) {
    if (p == nullptr || !p->asyncOn || slot >= p->aSlots.size()) { return false; }
    return p->aSlots[slot].streamN > 1u;
}

uint64_t own_presenter_async_submit_stream(OwnPresenter* p, unsigned slot, ID3D12CommandList* list0) {
    if (p == nullptr || !p->asyncOn || slot >= p->aSlots.size() ||
        p->qExec == nullptr || p->execFence == nullptr || p->queue == nullptr || p->fence == nullptr) {
        return 0ull;
    }
    std::lock_guard<std::mutex> flk(p->fvMu);
    auto& s = p->aSlots[slot];
    const unsigned n = (s.streamN > 1u) ? s.streamN : 1u;
    s.outFv.clear();
    if (list0 != nullptr) {
        ID3D12CommandList* ls[1] = { list0 };
        p->qExec->ExecuteCommandLists(1, ls);
    }
    ++p->execFvCounter;
    (void)p->qExec->Signal(p->execFence, p->execFvCounter);
    s.outFv.push_back(p->execFvCounter);
    for (unsigned i = 1; i < n; ++i) {
        if (i < s.oList.size() && s.oList[i] != nullptr) {
            ID3D12CommandList* ls[1] = { s.oList[i] };
            p->qExec->ExecuteCommandLists(1, ls);
        }
        ++p->execFvCounter;
        (void)p->qExec->Signal(p->execFence, p->execFvCounter);
        s.outFv.push_back(p->execFvCounter);
    }
    s.execFv = p->execFvCounter;
    s.readyUs = own_qpc_us();
    p->asyncLastExec = slot;
    s.streamN = 0u;
    return p->execFvCounter;
}

bool own_presenter_xell_pace_on(const OwnPresenter* p) {
    return p != nullptr && p->xellPaceOn && p->xellPaceCtx != nullptr;
}

// ★ 2026-12-22（XeLL 分时 markers）：worker 在批 prepare 开始时调用 —— 递增 frame_id 并发 SIMULATION_START。
uint32_t own_presenter_xell_begin_batch(OwnPresenter* p) {
    if (p == nullptr || !p->xellPaceOn || p->xellPaceCtx == nullptr) { return 0u; }
    const uint32_t id = ++p->xellPaceId;
    if (p->xellAddMarkerP != nullptr) {
        (void)p->xellAddMarkerP(p->xellPaceCtx, id, 0u);   // SIMULATION_START
    }
    return id;
}

void own_presenter_xell_marker(OwnPresenter* p, uint32_t id, uint32_t marker) {
    if (p == nullptr || !p->xellPaceOn || p->xellPaceCtx == nullptr ||
        p->xellAddMarkerP == nullptr || id == 0u) { return; }
    (void)p->xellAddMarkerP(p->xellPaceCtx, id, marker);
}

void own_presenter_async_set_xell_id(OwnPresenter* p, unsigned slot, uint32_t id) {
    if (p == nullptr || !p->asyncOn || slot >= p->aSlots.size()) { return; }
    p->aSlots[slot].xellId = id;
}

void own_presenter_wait_idle(OwnPresenter* p) {
    if (p == nullptr) { return; }
    if (p->execFence != nullptr && p->execFvCounter > 0ull &&
        p->execFence->GetCompletedValue() < p->execFvCounter) {
        if (p->ev == nullptr) { p->ev = CreateEventW(nullptr, FALSE, FALSE, nullptr); }
        if (p->ev != nullptr) {
            (void)p->execFence->SetEventOnCompletion(p->execFvCounter, p->ev);
            (void)WaitForSingleObject(p->ev, 1000u);
        }
    }
    if (p->fence == nullptr) { return; }
    uint64_t maxv = 0ull;
    for (int i = 0; i < 8; ++i) { if (p->slotFv[i] > maxv) { maxv = p->slotFv[i]; } }
    for (const auto& s : p->aSlots) {
        if (s.releaseFv > maxv) { maxv = s.releaseFv; }
    }
    if (maxv == 0ull) { return; }
    if (p->fence->GetCompletedValue() < maxv) {
        if (p->ev == nullptr) { p->ev = CreateEventW(nullptr, FALSE, FALSE, nullptr); }
        if (p->ev != nullptr) {
            (void)p->fence->SetEventOnCompletion(maxv, p->ev);
            (void)WaitForSingleObject(p->ev, 1000u);
        }
    }
}

}  // namespace mgpu::host


#endif  // _WIN32

