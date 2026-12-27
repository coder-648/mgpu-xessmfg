// ============================================================================
//  mgpu_xessmfg / src / shim / sl_proxy_win.cpp   （Windows 专用，自有实现）
//
//  Streamline interposer 代理（= sl.interposer.dll）：转发全部 SL_API 到真实
//  sl.interposer_real.dll；在 slSetConstants 里把相机常量投递给 sink。
//  用 SL_INTERPOSER 使 SL_API = extern "C" __declspec(dllexport)，从而可“定义”这些导出。
// ============================================================================
#ifdef _WIN32
#ifndef NOMINMAX
#define NOMINMAX
#endif
#endif
#define SL_INTERPOSER 1
#include <sl.h>
#include <sl_dlss_g.h>
#include <sl_pcl.h>
#ifdef _WIN32
#include <windows.h>
#include <d3d12.h>
#include <cstring>
#include "mgpu/shim/sl_constants_sink.h"
#include "mgpu/proto/camera.h"
#include "mgpu/proto/camera_build.h"
#include "mgpu/proto/sl_raw.h"
#include "mgpu/shim/sl_xefg_bridge.h"   // 2026-12-25: producer-side XeFG feed snapshot               // ★ v6：原始 SL Constants/tag 快照（跨 DLL 块）
#include "mgpu/proto/snap_fence.h"            // ★ v6.2：shim->producer 快照 fence（跨 DLL 块）
#include "mgpu/runtime/fg_api.h"
#include "mgpu/fg/hudless_snapshot_win.h"   // HUDless 稳定化（照 lock_frame 已验证实现）
#include "mgpu/shim/shim_ini_win.h"          // env 缺失时回退 exe 同目录 mgpu_shim.ini
#include "mgpu/runtime/trace_sink.h"         // ★ Step 0：PCL/Reflex marker 时间线（MGPU_PCL_TRACE）
#include "mgpu/runtime/qpc_us_win.h"         // QPC 微秒（与 marker / lim_trace 同一时钟）
#include <cstdio>
#include <cmath>
#include <limits>
#include <cstdlib>
#include <new>

// producer_loader_win.cpp（同 DLL，P2-7 门控）。
extern "C" void mgpu_producer_set_game_fg(int enabled);
// dlssg_provider_win.cpp（同 DLL）：SL tag lane 的发布入口。
extern "C" void mgpu_sl_fg_publish(void* cmd, void* colour, void* hudless, void* depth,
                                   void* mvs, unsigned w, unsigned h, float jx, float jy,
                                   float msx, float msy, unsigned hud_w, unsigned hud_h,
                                   void* ui, unsigned ui_w, unsigned ui_h);

namespace {
HMODULE g_real = nullptr;
HMODULE real() { if (!g_real) g_real = LoadLibraryW(L"sl.interposer_real.dll"); return g_real; }
template <class F> F fn(const char* n) { HMODULE m = real(); return m ? reinterpret_cast<F>(GetProcAddress(m, n)) : nullptr; }
sl::Result fail() { return sl::Result::eErrorFeatureFailedToLoad; }

// P2-7：DLSS-G 门控。`slDLSSGSetOptions` 在 sl_dlss_g.h 里是 inline helper，
// 只能通过 `slGetFeatureFunction(kFeatureDLSS_G, "slDLSSGSetOptions")` 拿到真函数；
// 我们在这里包一层 thunk，把 mode 广播给 producer（DfSync.fg_enabled/fg_epoch）。
// 前向声明：fake SL player 的实现放在文件后半（tag lane 附近）。
bool      fake_sl_player();
sl::Result fake_set_options(const sl::ViewportHandle&, const sl::DLSSGOptions&);
sl::Result fake_get_state(const sl::ViewportHandle&, sl::DLSSGState&, const sl::DLSSGOptions*);

PFun_slDLSSGSetOptions* g_real_dlssg_set = nullptr;

sl::Result slDLSSGSetOptions_thunk(const sl::ViewportHandle& vp, const sl::DLSSGOptions& opt) {
    // 剥插件后 g_real_dlssg_set 为空：由我们自己应答（否则游戏判定 FG 不可用）。
    if (g_real_dlssg_set == nullptr || fake_sl_player()) { return fake_set_options(vp, opt); }
    mgpu_producer_set_game_fg(opt.mode == sl::DLSSGMode::eOff ? 0 : 1);
    return g_real_dlssg_set(vp, opt);
}

// 跨 DLL 相机块（Local\mgpu_cam_v1，producer 创建）；未就绪返回 nullptr。
mgpu::fg::CameraFrame* cam_block() {
    static HANDLE h = nullptr;
    static mgpu::fg::CameraFrame* p = nullptr;
    if (p == nullptr) {
        if (h == nullptr) {
            h = OpenFileMappingW(FILE_MAP_ALL_ACCESS, FALSE, mgpu::fg::kCameraBlockName);
        }
        if (h != nullptr) {
            p = static_cast<mgpu::fg::CameraFrame*>(
                MapViewOfFile(h, FILE_MAP_ALL_ACCESS, 0, 0, sizeof(mgpu::fg::CameraFrame)));
        }
    }
    return p;
}

// ★ v6：Streamline 原始输入快照跨 DLL 块（Local\mgpu_slraw_v1，producer 创建）。
//   写者：shim（slSetConstants 全字段 + 每条 tag 元数据）；读者：producer xm_record。
//   写入用 seq 奇偶做 seqlock（偶数=稳定；producer 撕裂会重试）。
mgpu::fg::SlRawSnapshot* slraw_block() {
    static HANDLE h = nullptr;
    static mgpu::fg::SlRawSnapshot* p = nullptr;
    if (p == nullptr) {
        if (h == nullptr) {
            h = OpenFileMappingW(FILE_MAP_ALL_ACCESS, FALSE, mgpu::fg::kSlRawBlockName);
        }
        if (h != nullptr) {
            p = static_cast<mgpu::fg::SlRawSnapshot*>(
                MapViewOfFile(h, FILE_MAP_ALL_ACCESS, 0, 0, sizeof(mgpu::fg::SlRawSnapshot)));
        }
    }
    return p;
}
mgpu::fg::SlRawSnapshot g_slraw_local{};
uint32_t g_slraw_tag_frame = 0u;
// ★ 2026-12-27（PT/RR）：RR tag 模式切换（0x4180 出现/消失）时给 producer 一帧
//   kFrameResetHistory（consumer 侧会做 forced scene-cut + self-pair），
//   避免 XeFG 用非 RR 历史去插值 RR/PT 帧（PT 切换开始画面错乱）。
bool g_rr_reset_pending = false;
bool g_rr_seen = false;   // 本进程是否已见过 RR tags（Albedo/NormalRoughness）

void slraw_commit() {
    auto* p = slraw_block();
    if (p == nullptr) { return; }
    const uint32_t s = (g_slraw_local.seq & ~1u) + 2u;
    g_slraw_local.seq = s;
    g_slraw_local.magic = mgpu::fg::kSlRawMagic;
    g_slraw_local.version = mgpu::fg::kSlRawVersion;
    p->seq = s | 1u;
    MemoryBarrier();
    std::memcpy(p, &g_slraw_local, sizeof(*p));
    MemoryBarrier();
    p->seq = s;
}

void slraw_note_engine(int engine) {
    g_slraw_local.engine = engine;
    slraw_commit();
}


// ---------------------------------------------------------------------------
//  SL tag lane（= lock_frame 的 FgInput=DLSSG，2026-12-10）
//
//  Streamline 的 tag 是"游戏自己给的 FG 输入"：velocity / depth / HUDless。
//  把它采集下来、凑齐一帧就交给 producer 发布 —— **完全不依赖 DLSS-G 插件**，
//  所以插件可以被剥掉：游戏侧只 present 一次（没有 2x 重复帧），
//  颜色照旧由消费端 WGC 抓，渲染卡只传 MV/depth。
//
//  两个 per-game quirk 都按 OptiScaler 的原意做（PER_GAME_COMPAT §1.1）：
//    MGPU_SL_REQUIRE_HUDLESS=1   IgnoreTagsWithoutHudlessForFG（Arknights/ZZZ）
//    MGPU_SL_IGNORE_EVAL_TAGS=1  IgnoreValidUntilEvaluateForFG（007）
// ---------------------------------------------------------------------------
bool env_on(const char* n, bool dflt) {
    // env 优先；未设时回退 exe 同目录 mgpu_shim.ini（Steam 启动的游戏进程拿不到 launcher env）。
    return mgpu::shimini::cfg_flag(n, dflt ? 1 : 0) != 0;
}
bool sltag_lane()          { static const bool v = env_on("MGPU_SL_TAG_LANE", true);  return v; }
bool strip_dlssg()         { static const bool v = env_on("MGPU_STRIP_DLSSG", true); return v; }
bool quirk_need_hudless()  { static const bool v = env_on("MGPU_SL_REQUIRE_HUDLESS", false); return v; }
bool quirk_skip_eval_tags(){ static const bool v = env_on("MGPU_SL_IGNORE_EVAL_TAGS", false); return v; }

// 引擎类型：OptiScaler Streamline_Hooks.cpp:203-207 用 slInit 的 Preferences::engine 作 ground truth
// （eUnreal => ForceUnrealEngine），并在 Streamline_Inputs.cpp:219-226 对 Unreal 跳过
// cameraViewToClip 反推（UE 传的矩阵不是可用投影）、XeFG_Inputs_Dx12.cpp:465-474 对 UE 把
// 无限远平面换成有限 75000。
int  g_sl_engine = -1;              // sl::EngineType 数值；-1 = slInit 尚未报告
bool g_sl_engine_unreal = false;
bool sl_engine_unreal() { return g_sl_engine_unreal; }

struct SlStage {
    void*    mv = nullptr;       void* depth = nullptr;
    void*    colour = nullptr;   // ScalingOutputColor：含 UI 的最终帧
    void*    hudless = nullptr;  // HUDLessColor：干净场景（与 colour 配对算 ui-patch）
    uint32_t mw = 0, mh = 0, dw = 0, dh = 0, cw = 0, ch = 0, uw = 0, uh = 0;
    void*    ui = nullptr;       // ★ 2026-12-28：UIColorAndAlpha（UI 颜色+alpha，alpha=覆盖率）
    uint32_t uiw = 0, uih = 0, ui_state = 0xFFFFFFFFu;
    void*    cmd = nullptr;
    uint32_t mv_state = 0xFFFFFFFFu;      // MV 声明的资源状态（裁剪拷贝后还原）
    uint32_t depth_state = 0xFFFFFFFFu;   // depth 声明的资源状态（裁剪拷贝后还原）
    bool     from_eval_tag = false;   // 只由 eValidUntilEvaluate 的 tag 组成
    uint32_t frame_id = 0u;           // slSetTagForFrame / slSetConstants 的帧号（0 = 旧 API）
    bool     published = false;       // 本帧已发布（同帧后续 tag 只收集不再重复发布）
    // MV 原始逻辑网格（tag 时的 extent-or-desc）：unify（裁剪/重采样）后仍用它算 mv_scale。
    //   OptiScaler: SetMVScale(mvecScale * mvsWidth)（Streamline_Inputs.cpp:243-250）；
    //   重采样只是采样速度场、不缩放数值 ⇒ 乘数必须仍是原 MV 网格尺寸。
    uint32_t orig_mw = 0u, orig_mh = 0u;
};
SlStage g_stage{};
// 2026-12-25 (producer-side XeFG backend feed): snapshot of the last published frame +
//   the camera values computed in on_constants_impl, read by dxgi_hook -> g_chain.tag_frame.
static MgpuSlXefgTag g_xefg_tag{};
static bool g_xefg_tag_valid = false;
static float g_cam_near = 0.1f, g_cam_far = 10000.0f, g_cam_fov = 1.0471976f, g_cam_aspect = 1.777778f;
static int   g_cam_depth_inv = 0, g_cam_reset = 0;
static float g_xefg_view[16] = { 1,0,0,0, 0,1,0,0, 0,0,1,0, 0,0,0,1 };
static int   g_xefg_has_view = 0;
float   g_jit_x = 0.0f, g_jit_y = 0.0f;   // 来自 slSetConstants
float   g_mvs_x = 1.0f, g_mvs_y = 1.0f;   // sl::Constants::mvecScale（归一化系数）
unsigned long long g_pub = 0, g_tags = 0, g_mm = 0, g_nocol = 0;
// HUDless 诊断/稳定化（13 §13.8，照 lock_frame）：onlyValidNow 的 HUDLessColor 必须
// 在 tag 自己的 list 上快照，否则到 present 已经被复用（黑帧/尺寸不符）。
unsigned long long g_hud_seen = 0, g_hud_pub = 0, g_hud_snap_ok = 0;
// ★ 2026-12-28：UI tag（kBufferTypeUIColorAndAlpha）诊断 + “最近在给 UI”时间戳（决定是否等 UI 再发布）
unsigned long long g_ui_seen = 0, g_ui_pub = 0;
ULONGLONG g_ui_last_ms = 0;
mgpu::fg::HudlessSnapshot g_hud_snap;
ID3D12Resource*  g_hud_stable = nullptr;
ULONGLONG        g_hud_stable_ms = 0;

// MV/depth 同尺寸契约的兜底：把较大的那个按左上角裁到共同尺寸（PBZ/UE5 两个缓冲各自
//   取整，如 MV 2562x1441 vs depth 2564x1444，差 2~3px）。只做子矩形 CopyTextureRegion
//   （不缩放）；源资源按声明的 state 进出，快照纹理结束时留在 COMMON（= fill_stream 给
//   producer 的未知态约定）。4 槽环避免和 producer 异步读取竞争。尺寸一致时完全不介入。
struct CropCopy {
    static constexpr uint32_t kRing = 4u;
    ID3D12Resource* tex[kRing] = { nullptr, nullptr, nullptr, nullptr };
    uint32_t w[kRing] = { 0, 0, 0, 0 };
    uint32_t h[kRing] = { 0, 0, 0, 0 };
    DXGI_FORMAT fmt[kRing] = { DXGI_FORMAT_UNKNOWN, DXGI_FORMAT_UNKNOWN,
                               DXGI_FORMAT_UNKNOWN, DXGI_FORMAT_UNKNOWN };
    uint32_t idx = 0u;
    ID3D12Resource* ensure(ID3D12Device* dev, uint32_t nw, uint32_t nh, DXGI_FORMAT nf) {
        const uint32_t i = idx;
        if (tex[i] != nullptr && w[i] == nw && h[i] == nh && fmt[i] == nf) { return tex[i]; }
        if (tex[i] != nullptr) { tex[i]->Release(); tex[i] = nullptr; }
        D3D12_RESOURCE_DESC rd{};
        rd.Dimension = D3D12_RESOURCE_DIMENSION_TEXTURE2D;
        rd.Width = nw; rd.Height = nh; rd.DepthOrArraySize = 1; rd.MipLevels = 1;
        rd.Format = nf; rd.SampleDesc.Count = 1;
        D3D12_HEAP_PROPERTIES hp{}; hp.Type = D3D12_HEAP_TYPE_DEFAULT;
        hp.CreationNodeMask = 1; hp.VisibleNodeMask = 1;
        ID3D12Resource* t = nullptr;
        if (FAILED(dev->CreateCommittedResource(&hp, D3D12_HEAP_FLAG_NONE, &rd,
                D3D12_RESOURCE_STATE_COMMON, nullptr, IID_PPV_ARGS(&t)))) {
            return nullptr;
        }
        tex[i] = t; w[i] = nw; h[i] = nh; fmt[i] = nf;
        return tex[i];
    }
    ID3D12Resource* record(ID3D12GraphicsCommandList* cl, ID3D12Device* dev, ID3D12Resource* src,
                           D3D12_RESOURCE_STATES src_state, uint32_t sw, uint32_t sh,
                           uint32_t nw, uint32_t nh, DXGI_FORMAT src_fmt) {
        if (cl == nullptr || dev == nullptr || src == nullptr) { return nullptr; }
        if (sw < nw || sh < nh || nw == 0u || nh == 0u) { return nullptr; }  // 只能裁不能放大
        D3D12_RESOURCE_STATES ss = src_state;
        if (ss == static_cast<D3D12_RESOURCE_STATES>(0xFFFFFFFFu)) { ss = D3D12_RESOURCE_STATE_COMMON; }
        idx = (idx + 1u) % kRing;
        ID3D12Resource* dst = ensure(dev, nw, nh, src_fmt);
        if (dst == nullptr) { return nullptr; }
        if (dst == src) { return dst; }
        auto bar = [&](ID3D12Resource* r, D3D12_RESOURCE_STATES a, D3D12_RESOURCE_STATES b) {
            if (r == nullptr || a == b) { return; }
            D3D12_RESOURCE_BARRIER t{};
            t.Type = D3D12_RESOURCE_BARRIER_TYPE_TRANSITION;
            t.Transition.pResource = r;
            t.Transition.Subresource = D3D12_RESOURCE_BARRIER_ALL_SUBRESOURCES;
            t.Transition.StateBefore = a; t.Transition.StateAfter = b;
            cl->ResourceBarrier(1, &t);
        };
        bar(src, ss, D3D12_RESOURCE_STATE_COPY_SOURCE);
        bar(dst, D3D12_RESOURCE_STATE_COMMON, D3D12_RESOURCE_STATE_COPY_DEST);
        D3D12_TEXTURE_COPY_LOCATION sl{}; sl.pResource = src;
        sl.Type = D3D12_TEXTURE_COPY_TYPE_SUBRESOURCE_INDEX;
        D3D12_TEXTURE_COPY_LOCATION dl{}; dl.pResource = dst;
        dl.Type = D3D12_TEXTURE_COPY_TYPE_SUBRESOURCE_INDEX;
        const D3D12_BOX box{ 0, 0, 0, nw, nh, 1 };
        cl->CopyTextureRegion(&dl, 0, 0, 0, &sl, &box);
        bar(dst, D3D12_RESOURCE_STATE_COPY_DEST, D3D12_RESOURCE_STATE_COMMON);
        bar(src, D3D12_RESOURCE_STATE_COPY_SOURCE, ss);
        return dst;
    }
};
CropCopy g_mv_fix, g_dp_fix;
CropCopy g_mv_snap;   // ★ v6.1：MV 只在 tag 当下有效（eOnlyValidNow）-> 在游戏 cmd list 上立刻快照

// Wide depth (R32G8X24 / D32_FLOAT_S8X24, 8B/px) -> R32_FLOAT (4B/px) via compute.
//   producer canonical codec only accepts 32-bit depth formats; PBZ depth is
//   R32G8X24_TYPELESS, so read it with DXGI_FORMAT_R32_FLOAT_X8X24_TYPELESS SRV
//   (plain R32_FLOAT is an invalid SRV that removed the device on PBZ), write R32_FLOAT.
//   Shader uses integer Load (1:1 copy) and also crops depth to the common size.
struct DepthConvert {
    static constexpr uint32_t kRing = 4u;
    Microsoft::WRL::ComPtr<ID3D12RootSignature> rs;
    Microsoft::WRL::ComPtr<ID3D12DescriptorHeap> heap;
    Microsoft::WRL::ComPtr<ID3D12PipelineState> pso;
    Microsoft::WRL::ComPtr<ID3D12Resource> tex[kRing];
    uint32_t w[kRing] = { 0, 0, 0, 0 };
    uint32_t h[kRing] = { 0, 0, 0, 0 };
    uint32_t idx = 0u;
    bool ready = false;
    // ★ 2026-12-27（PRAGMATA）：RE Engine 的 slSetTag 在渲染 pass 内 → 游戏 list 上禁止
    //   SetPipelineState/SetComputeRootSignature/SetDescriptorHeaps。MGPU_DEPTH_CONVERT_OWN_QUEUE=1
    //   时把转换 pass 记到我们自己的队列/列表上（不碰游戏 list 状态）。
    Microsoft::WRL::ComPtr<ID3D12CommandQueue>        oq_;
    Microsoft::WRL::ComPtr<ID3D12CommandAllocator>    oq_alloc_;
    Microsoft::WRL::ComPtr<ID3D12GraphicsCommandList> oq_list_;
    Microsoft::WRL::ComPtr<ID3D12Fence>               oq_fence_;
    HANDLE oq_ev_ = nullptr;
    UINT64 oq_fv_ = 0ull;

    bool ensure_pipe(ID3D12Device* dev) {
        if (ready) { return true; }
        if (dev == nullptr) { return false; }
        D3D12_DESCRIPTOR_RANGE r[2]{};
        r[0].RangeType = D3D12_DESCRIPTOR_RANGE_TYPE_SRV; r[0].NumDescriptors = 1; r[0].BaseShaderRegister = 0;
        r[1].RangeType = D3D12_DESCRIPTOR_RANGE_TYPE_UAV; r[1].NumDescriptors = 1; r[1].BaseShaderRegister = 0;
        r[1].OffsetInDescriptorsFromTableStart = D3D12_DESCRIPTOR_RANGE_OFFSET_APPEND;
        D3D12_ROOT_PARAMETER p{};
        p.ParameterType = D3D12_ROOT_PARAMETER_TYPE_DESCRIPTOR_TABLE;
        p.DescriptorTable.NumDescriptorRanges = 2;
        p.DescriptorTable.pDescriptorRanges = r;
        p.ShaderVisibility = D3D12_SHADER_VISIBILITY_ALL;
        D3D12_ROOT_SIGNATURE_DESC rsd{};
        rsd.NumParameters = 1; rsd.pParameters = &p;
        Microsoft::WRL::ComPtr<ID3DBlob> sig, err;
        if (FAILED(D3D12SerializeRootSignature(&rsd, D3D_ROOT_SIGNATURE_VERSION_1, &sig, &err))) { return false; }
        if (FAILED(dev->CreateRootSignature(0, sig->GetBufferPointer(), sig->GetBufferSize(), IID_PPV_ARGS(&rs)))) { return false; }
        D3D12_DESCRIPTOR_HEAP_DESC hd{};
        hd.Type = D3D12_DESCRIPTOR_HEAP_TYPE_CBV_SRV_UAV;
        hd.NumDescriptors = 2;
        hd.Flags = D3D12_DESCRIPTOR_HEAP_FLAG_SHADER_VISIBLE;
        if (FAILED(dev->CreateDescriptorHeap(&hd, IID_PPV_ARGS(&heap)))) { return false; }
        void* raw = nullptr;
        const char* how = nullptr;
        if (!mgpu::fg::pso_from_cso_or_dev(dev, rs.Get(), "depth_to_r32",
                                           "shaders/depth_to_r32.hlsl", "main", &raw, &how)) { return false; }
        pso.Attach(static_cast<ID3D12PipelineState*>(raw));
        ready = true;
        char b[160];
        std::snprintf(b, sizeof(b), "sl: depth_to_r32 pso=%s (wide-depth -> R32_FLOAT)", (how != nullptr) ? how : "?");
        mgpu::fg::fg_log(b);
        return true;
    }

    ID3D12Resource* ensure_tex(ID3D12Device* dev, uint32_t i, uint32_t nw, uint32_t nh) {
        if (tex[i] && w[i] == nw && h[i] == nh) { return tex[i].Get(); }
        tex[i].Reset();
        D3D12_RESOURCE_DESC rd{};
        rd.Dimension = D3D12_RESOURCE_DIMENSION_TEXTURE2D;
        rd.Width = nw; rd.Height = nh; rd.DepthOrArraySize = 1; rd.MipLevels = 1;
        rd.Format = DXGI_FORMAT_R32_FLOAT; rd.SampleDesc.Count = 1;
        rd.Flags = D3D12_RESOURCE_FLAG_ALLOW_UNORDERED_ACCESS;
        D3D12_HEAP_PROPERTIES hp{}; hp.Type = D3D12_HEAP_TYPE_DEFAULT;
        hp.CreationNodeMask = 1; hp.VisibleNodeMask = 1;
        if (FAILED(dev->CreateCommittedResource(&hp, D3D12_HEAP_FLAG_NONE, &rd,
                D3D12_RESOURCE_STATE_COMMON, nullptr, IID_PPV_ARGS(&tex[i])))) { return nullptr; }
        w[i] = nw; h[i] = nh;
        return tex[i].Get();
    }

    ID3D12Resource* record(ID3D12GraphicsCommandList* cl, ID3D12Device* dev, ID3D12Resource* src,
                           D3D12_RESOURCE_STATES src_state, uint32_t sw, uint32_t sh,
                           uint32_t nw, uint32_t nh, bool wide) {
        if (cl == nullptr || dev == nullptr || src == nullptr) { return nullptr; }
        // ★ 2026-12-27（PRAGMATA 调试开关）：MGPU_NO_DEPTH_CONVERT=1 跳过 depth->R32 计算 pass
        //   （只在游戏 cmd list 上记录；用于二分"转换 pass 引发驱动崩溃"）。
        if (env_on("MGPU_NO_DEPTH_CONVERT", false)) { return nullptr; }
        if (sw < nw || sh < nh || nw == 0u || nh == 0u) { return nullptr; }
        if (!ensure_pipe(dev)) { return nullptr; }
        const bool ownq = env_on("MGPU_DEPTH_CONVERT_OWN_QUEUE", false);
        ID3D12GraphicsCommandList* tgt = cl;
        if (ownq) {
            if (!oq_) {
                D3D12_COMMAND_QUEUE_DESC qd{};
                qd.Type = D3D12_COMMAND_LIST_TYPE_DIRECT;
                (void)dev->CreateCommandQueue(&qd, IID_PPV_ARGS(&oq_));
                (void)dev->CreateCommandAllocator(D3D12_COMMAND_LIST_TYPE_DIRECT, IID_PPV_ARGS(&oq_alloc_));
                if (oq_alloc_ != nullptr) {
                    (void)dev->CreateCommandList(0, D3D12_COMMAND_LIST_TYPE_DIRECT, oq_alloc_.Get(),
                                                 nullptr, IID_PPV_ARGS(&oq_list_));
                    if (oq_list_ != nullptr) { (void)oq_list_->Close(); }
                }
                (void)dev->CreateFence(0, D3D12_FENCE_FLAG_NONE, IID_PPV_ARGS(&oq_fence_));
                oq_ev_ = CreateEventW(nullptr, FALSE, FALSE, nullptr);
            }
            if (oq_ == nullptr || oq_alloc_ == nullptr || oq_list_ == nullptr || oq_fence_ == nullptr) {
                return nullptr;
            }
            (void)oq_alloc_->Reset();
            (void)oq_list_->Reset(oq_alloc_.Get(), nullptr);
            tgt = oq_list_.Get();
        }
        idx = (idx + 1u) % kRing;
        ID3D12Resource* dst = ensure_tex(dev, idx, nw, nh);
        if (dst == nullptr) { return nullptr; }
        D3D12_RESOURCE_STATES ss = src_state;
        if (ss == static_cast<D3D12_RESOURCE_STATES>(0xFFFFFFFFu)) { ss = D3D12_RESOURCE_STATE_COMMON; }
        auto bar = [&](ID3D12Resource* r, D3D12_RESOURCE_STATES a, D3D12_RESOURCE_STATES b) {
            if (r == nullptr || a == b) { return; }
            D3D12_RESOURCE_BARRIER t{};
            t.Type = D3D12_RESOURCE_BARRIER_TYPE_TRANSITION;
            t.Transition.pResource = r;
            t.Transition.Subresource = D3D12_RESOURCE_BARRIER_ALL_SUBRESOURCES;
            t.Transition.StateBefore = a; t.Transition.StateAfter = b;
            tgt->ResourceBarrier(1, &t);
        };
        if (!ownq) { bar(src, ss, D3D12_RESOURCE_STATE_NON_PIXEL_SHADER_RESOURCE); }
        bar(dst, D3D12_RESOURCE_STATE_COMMON, D3D12_RESOURCE_STATE_UNORDERED_ACCESS);
        const UINT inc = dev->GetDescriptorHandleIncrementSize(D3D12_DESCRIPTOR_HEAP_TYPE_CBV_SRV_UAV);
        D3D12_CPU_DESCRIPTOR_HANDLE cpu = heap->GetCPUDescriptorHandleForHeapStart();
        D3D12_SHADER_RESOURCE_VIEW_DESC srv{};
        srv.Format = wide ? DXGI_FORMAT_R32_FLOAT_X8X24_TYPELESS : DXGI_FORMAT_R32_FLOAT;
        srv.ViewDimension = D3D12_SRV_DIMENSION_TEXTURE2D;
        srv.Shader4ComponentMapping = D3D12_DEFAULT_SHADER_4_COMPONENT_MAPPING;
        srv.Texture2D.MipLevels = 1;
        dev->CreateShaderResourceView(src, &srv, cpu);
        D3D12_CPU_DESCRIPTOR_HANDLE cpu_u = cpu; cpu_u.ptr += inc;
        D3D12_UNORDERED_ACCESS_VIEW_DESC uav{};
        uav.Format = DXGI_FORMAT_R32_FLOAT;
        uav.ViewDimension = D3D12_UAV_DIMENSION_TEXTURE2D;
        dev->CreateUnorderedAccessView(dst, nullptr, &uav, cpu_u);
        ID3D12DescriptorHeap* heaps[1] = { heap.Get() };
        // ★ 2026-12-27（PRAGMATA 调试开关）：MGPU_NO_DEPTH_HEAP=1 跳过 SetDescriptorHeaps + 根描述符表，
        //   只留 SetComputeRootSignature / SetPipelineState（二分"改堆/改 PSO 哪个弄崩 RE Engine"）。
        const bool skip_heap = env_on("MGPU_NO_DEPTH_HEAP", false);
        if (!skip_heap) { tgt->SetDescriptorHeaps(1, heaps); }
        tgt->SetComputeRootSignature(rs.Get());
        tgt->SetPipelineState(pso.Get());
        if (!skip_heap) { tgt->SetComputeRootDescriptorTable(0, heap->GetGPUDescriptorHandleForHeapStart()); }
        if (!env_on("MGPU_NO_DEPTH_DISPATCH", false)) {
            tgt->Dispatch((nw + 7u) / 8u, (nh + 7u) / 8u, 1);
            D3D12_RESOURCE_BARRIER u{};
            u.Type = D3D12_RESOURCE_BARRIER_TYPE_UAV;
            u.UAV.pResource = dst;
            tgt->ResourceBarrier(1, &u);
        }
        bar(dst, D3D12_RESOURCE_STATE_UNORDERED_ACCESS, D3D12_RESOURCE_STATE_COMMON);
        if (!ownq) { bar(src, D3D12_RESOURCE_STATE_NON_PIXEL_SHADER_RESOURCE, ss); }
        if (ownq) {
            if (SUCCEEDED(tgt->Close())) {
                ID3D12CommandList* ls2[1] = { tgt };
                oq_->ExecuteCommandLists(1, ls2);
                ++oq_fv_;
                (void)oq_->Signal(oq_fence_.Get(), oq_fv_);
                if (oq_ev_ != nullptr) {
                    (void)oq_fence_->SetEventOnCompletion(oq_fv_, oq_ev_);
                    (void)WaitForSingleObject(oq_ev_, 50u);
                }
            }
        }
        return dst;
    }
};
// ★ 2026-12-27（RT / Path Tracing / Ray Reconstruction 支持）：
//   CP2077 开光追/路追时 SL MotionVectors tag 可能变成 64bpp 格式（R32G32_FLOAT 或
//   R16G16B16A16_FLOAT）；producer canonical codec 只接受 32bpp 源（R16G16/R32_FLOAT）。
//   这里把 MV 转为 R16G16_FLOAT（XeFG 的 MV 网格约定不变），避免 producer 报
//   `source format is not 32-bit/pixel` 后整段回退 1X。
struct MvConvert {
    static constexpr uint32_t kRing = 4u;
    Microsoft::WRL::ComPtr<ID3D12RootSignature> rs;
    Microsoft::WRL::ComPtr<ID3D12DescriptorHeap> heap;
    Microsoft::WRL::ComPtr<ID3D12PipelineState> pso2;   // float2 source (R32G32_FLOAT)
    Microsoft::WRL::ComPtr<ID3D12PipelineState> pso4;   // float4 source (RGBA16F / RGBA32F)
    Microsoft::WRL::ComPtr<ID3D12Resource> tex[kRing];
    uint32_t w[kRing] = { 0, 0, 0, 0 };
    uint32_t h[kRing] = { 0, 0, 0, 0 };
    uint32_t idx = 0u;
    bool ready = false;

    bool ensure_pipe(ID3D12Device* dev) {
        if (ready) { return true; }
        if (dev == nullptr) { return false; }
        D3D12_DESCRIPTOR_RANGE r[2]{};
        r[0].RangeType = D3D12_DESCRIPTOR_RANGE_TYPE_SRV; r[0].NumDescriptors = 1;
        r[0].BaseShaderRegister = 0;
        r[1].RangeType = D3D12_DESCRIPTOR_RANGE_TYPE_UAV; r[1].NumDescriptors = 1;
        r[1].BaseShaderRegister = 0;
        r[1].OffsetInDescriptorsFromTableStart = D3D12_DESCRIPTOR_RANGE_OFFSET_APPEND;
        D3D12_ROOT_PARAMETER p[2]{};
        p[0].ParameterType = D3D12_ROOT_PARAMETER_TYPE_DESCRIPTOR_TABLE;
        p[0].DescriptorTable.NumDescriptorRanges = 1;
        p[0].DescriptorTable.pDescriptorRanges = &r[0];
        p[0].ShaderVisibility = D3D12_SHADER_VISIBILITY_ALL;
        p[1].ParameterType = D3D12_ROOT_PARAMETER_TYPE_DESCRIPTOR_TABLE;
        p[1].DescriptorTable.NumDescriptorRanges = 1;
        p[1].DescriptorTable.pDescriptorRanges = &r[1];
        p[1].ShaderVisibility = D3D12_SHADER_VISIBILITY_ALL;
        D3D12_ROOT_SIGNATURE_DESC rsd{};
        rsd.NumParameters = 2; rsd.pParameters = p;
        Microsoft::WRL::ComPtr<ID3DBlob> sig, err;
        if (FAILED(D3D12SerializeRootSignature(&rsd, D3D_ROOT_SIGNATURE_VERSION_1, &sig, &err))) {
            return false;
        }
        if (FAILED(dev->CreateRootSignature(0, sig->GetBufferPointer(), sig->GetBufferSize(),
                                            IID_PPV_ARGS(&rs)))) { return false; }
        D3D12_DESCRIPTOR_HEAP_DESC hd{};
        hd.Type = D3D12_DESCRIPTOR_HEAP_TYPE_CBV_SRV_UAV;
        hd.NumDescriptors = 2;
        hd.Flags = D3D12_DESCRIPTOR_HEAP_FLAG_SHADER_VISIBLE;
        if (FAILED(dev->CreateDescriptorHeap(&hd, IID_PPV_ARGS(&heap)))) { return false; }
        void* raw = nullptr;
        const char* how = nullptr;
        if (!mgpu::fg::pso_from_cso_or_dev(dev, rs.Get(), "mv_to_rg16",
                                           "shaders/mv_to_rg16.hlsl", "main", &raw, &how)) {
            return false;
        }
        pso2.Attach(static_cast<ID3D12PipelineState*>(raw));
        raw = nullptr; how = nullptr;
        if (!mgpu::fg::pso_from_cso_or_dev(dev, rs.Get(), "mv4_to_rg16",
                                           "shaders/mv4_to_rg16.hlsl", "main", &raw, &how)) {
            return false;
        }
        pso4.Attach(static_cast<ID3D12PipelineState*>(raw));
        ready = true;
        mgpu::fg::fg_log("sl: MV format convert ready (R32G32/RGBA16F -> R16G16_FLOAT)");
        return true;
    }

    ID3D12Resource* ensure_tex(ID3D12Device* dev, uint32_t i, uint32_t nw, uint32_t nh) {
        if (tex[i] && w[i] == nw && h[i] == nh) { return tex[i].Get(); }
        tex[i].Reset();
        D3D12_RESOURCE_DESC rd{};
        rd.Dimension = D3D12_RESOURCE_DIMENSION_TEXTURE2D;
        rd.Width = nw; rd.Height = nh; rd.DepthOrArraySize = 1; rd.MipLevels = 1;
        rd.Format = DXGI_FORMAT_R16G16_FLOAT; rd.SampleDesc.Count = 1;
        rd.Flags = D3D12_RESOURCE_FLAG_ALLOW_UNORDERED_ACCESS;
        D3D12_HEAP_PROPERTIES hp{}; hp.Type = D3D12_HEAP_TYPE_DEFAULT;
        hp.CreationNodeMask = 1; hp.VisibleNodeMask = 1;
        if (FAILED(dev->CreateCommittedResource(&hp, D3D12_HEAP_FLAG_NONE, &rd,
                D3D12_RESOURCE_STATE_COMMON, nullptr, IID_PPV_ARGS(&tex[i])))) { return nullptr; }
        w[i] = nw; h[i] = nh;
        return tex[i].Get();
    }


    ID3D12Resource* record(ID3D12GraphicsCommandList* cl, ID3D12Device* dev,
                           ID3D12Resource* src, uint32_t src_state, DXGI_FORMAT fmt,
                           uint32_t nw, uint32_t nh) {
        if (cl == nullptr || dev == nullptr || src == nullptr || nw == 0u || nh == 0u) {
            return nullptr;
        }
        const bool is4 = (fmt == DXGI_FORMAT_R16G16B16A16_FLOAT ||
                          fmt == DXGI_FORMAT_R16G16B16A16_TYPELESS ||
                          fmt == DXGI_FORMAT_R32G32B32A32_FLOAT ||
                          fmt == DXGI_FORMAT_R32G32B32A32_TYPELESS);
        const bool is2 = (fmt == DXGI_FORMAT_R32G32_FLOAT ||
                          fmt == DXGI_FORMAT_R16G16_FLOAT ||
                          fmt == DXGI_FORMAT_R16G16_TYPELESS);
        if (!is4 && !is2) { return nullptr; }
        if (!ensure_pipe(dev)) { return nullptr; }
        idx = (idx + 1u) % kRing;
        ID3D12Resource* dst = ensure_tex(dev, idx, nw, nh);
        if (dst == nullptr) { return nullptr; }
        D3D12_RESOURCE_STATES ss = (src_state == 0xFFFFFFFFu)
            ? D3D12_RESOURCE_STATE_COMMON : static_cast<D3D12_RESOURCE_STATES>(src_state);
        auto bar = [&](ID3D12Resource* r, D3D12_RESOURCE_STATES a, D3D12_RESOURCE_STATES b) {
            if (r == nullptr || a == b) { return; }
            D3D12_RESOURCE_BARRIER t{};
            t.Type = D3D12_RESOURCE_BARRIER_TYPE_TRANSITION;
            t.Transition.pResource = r;
            t.Transition.Subresource = D3D12_RESOURCE_BARRIER_ALL_SUBRESOURCES;
            t.Transition.StateBefore = a; t.Transition.StateAfter = b;
            cl->ResourceBarrier(1, &t);
        };
        bar(src, ss, D3D12_RESOURCE_STATE_NON_PIXEL_SHADER_RESOURCE);
        bar(dst, D3D12_RESOURCE_STATE_COMMON, D3D12_RESOURCE_STATE_UNORDERED_ACCESS);
        const UINT inc = dev->GetDescriptorHandleIncrementSize(D3D12_DESCRIPTOR_HEAP_TYPE_CBV_SRV_UAV);
        D3D12_CPU_DESCRIPTOR_HANDLE cpu = heap->GetCPUDescriptorHandleForHeapStart();
        D3D12_SHADER_RESOURCE_VIEW_DESC srv{};
        srv.ViewDimension = D3D12_SRV_DIMENSION_TEXTURE2D;
        srv.Shader4ComponentMapping = D3D12_DEFAULT_SHADER_4_COMPONENT_MAPPING;
        srv.Texture2D.MipLevels = 1;
        if (is4) {
            srv.Format = (fmt == DXGI_FORMAT_R32G32B32A32_FLOAT ||
                          fmt == DXGI_FORMAT_R32G32B32A32_TYPELESS)
                             ? DXGI_FORMAT_R32G32B32A32_FLOAT : DXGI_FORMAT_R16G16B16A16_FLOAT;
        } else {
            srv.Format = (fmt == DXGI_FORMAT_R32G32_FLOAT) ? DXGI_FORMAT_R32G32_FLOAT
                                                           : DXGI_FORMAT_R16G16_FLOAT;
        }
        dev->CreateShaderResourceView(src, &srv, cpu);
        D3D12_CPU_DESCRIPTOR_HANDLE c1 = cpu; c1.ptr += inc;
        D3D12_UNORDERED_ACCESS_VIEW_DESC uv{};
        uv.Format = DXGI_FORMAT_R16G16_FLOAT;
        uv.ViewDimension = D3D12_UAV_DIMENSION_TEXTURE2D;
        dev->CreateUnorderedAccessView(dst, nullptr, &uv, c1);
        ID3D12DescriptorHeap* heaps[1] = { heap.Get() };
        cl->SetDescriptorHeaps(1, heaps);
        cl->SetComputeRootSignature(rs.Get());
        cl->SetPipelineState(is4 ? pso4.Get() : pso2.Get());
        D3D12_GPU_DESCRIPTOR_HANDLE gpu = heap->GetGPUDescriptorHandleForHeapStart();
        cl->SetComputeRootDescriptorTable(0, gpu);
        gpu.ptr += inc;
        cl->SetComputeRootDescriptorTable(1, gpu);
        cl->Dispatch((nw + 7u) / 8u, (nh + 7u) / 8u, 1);
        {
            D3D12_RESOURCE_BARRIER u{};
            u.Type = D3D12_RESOURCE_BARRIER_TYPE_UAV;
            u.UAV.pResource = dst;
            cl->ResourceBarrier(1, &u);
        }
        bar(dst, D3D12_RESOURCE_STATE_UNORDERED_ACCESS, D3D12_RESOURCE_STATE_COMMON);
        bar(src, D3D12_RESOURCE_STATE_NON_PIXEL_SHADER_RESOURCE, ss);
        return dst;
    }
};
MvConvert g_mv_convert;

DepthConvert g_dp_convert;

// MV 重采样（MV/depth 逻辑网格比例差大时；lock_frame mv_resample_frame 的同形最小版）。
//   复用已有 shaders/mv_depth_upscale.hlsl（SRV Mv+Depth → UAV OutMv/OutDepth；缩小用前景取
//   Mode=1、放大用深度引导双线性 Mode=0）。输出 MV 固定 R16G16_FLOAT（producer canonical）。
//   目的：XeFG 要求 MV 与 depth 的 resourceSize 相同（指南 795-801）；网格比例不同时
//   左上角裁切会得到与画面不对应的速度场（边缘/模型伪影），必须重采样。
struct MvResample {
    static constexpr uint32_t kRing = 4u;
    Microsoft::WRL::ComPtr<ID3D12RootSignature> rs;
    Microsoft::WRL::ComPtr<ID3D12DescriptorHeap> heap;
    Microsoft::WRL::ComPtr<ID3D12PipelineState> pso;
    Microsoft::WRL::ComPtr<ID3D12Resource> mv_tex[kRing];
    Microsoft::WRL::ComPtr<ID3D12Resource> dp_tex[kRing];
    uint32_t w[kRing] = { 0, 0, 0, 0 };
    uint32_t h[kRing] = { 0, 0, 0, 0 };
    uint32_t idx = 0u;
    bool fail = false;

    bool ensure_pipe(ID3D12Device* dev) {
        if (pso) { return true; }
        if (fail || dev == nullptr) { return false; }
        D3D12_DESCRIPTOR_RANGE srv[2]{};
        srv[0].RangeType = D3D12_DESCRIPTOR_RANGE_TYPE_SRV; srv[0].NumDescriptors = 1;
        srv[0].BaseShaderRegister = 0;
        srv[1].RangeType = D3D12_DESCRIPTOR_RANGE_TYPE_SRV; srv[1].NumDescriptors = 1;
        srv[1].BaseShaderRegister = 1;
        srv[1].OffsetInDescriptorsFromTableStart = D3D12_DESCRIPTOR_RANGE_OFFSET_APPEND;
        D3D12_DESCRIPTOR_RANGE uav[2]{};
        uav[0].RangeType = D3D12_DESCRIPTOR_RANGE_TYPE_UAV; uav[0].NumDescriptors = 1;
        uav[0].BaseShaderRegister = 0;
        uav[1].RangeType = D3D12_DESCRIPTOR_RANGE_TYPE_UAV; uav[1].NumDescriptors = 1;
        uav[1].BaseShaderRegister = 1;
        uav[1].OffsetInDescriptorsFromTableStart = D3D12_DESCRIPTOR_RANGE_OFFSET_APPEND;
        D3D12_ROOT_PARAMETER p[3]{};
        p[0].ParameterType = D3D12_ROOT_PARAMETER_TYPE_32BIT_CONSTANTS;
        p[0].Constants.Num32BitValues = 8; p[0].Constants.ShaderRegister = 0;
        p[0].ShaderVisibility = D3D12_SHADER_VISIBILITY_ALL;
        p[1].ParameterType = D3D12_ROOT_PARAMETER_TYPE_DESCRIPTOR_TABLE;
        p[1].DescriptorTable.NumDescriptorRanges = 2;
        p[1].DescriptorTable.pDescriptorRanges = srv;
        p[1].ShaderVisibility = D3D12_SHADER_VISIBILITY_ALL;
        p[2].ParameterType = D3D12_ROOT_PARAMETER_TYPE_DESCRIPTOR_TABLE;
        p[2].DescriptorTable.NumDescriptorRanges = 2;
        p[2].DescriptorTable.pDescriptorRanges = uav;
        p[2].ShaderVisibility = D3D12_SHADER_VISIBILITY_ALL;
        D3D12_ROOT_SIGNATURE_DESC rsd{};
        rsd.NumParameters = 3; rsd.pParameters = p;
        Microsoft::WRL::ComPtr<ID3DBlob> sig, err;
        if (FAILED(D3D12SerializeRootSignature(&rsd, D3D_ROOT_SIGNATURE_VERSION_1, &sig, &err)) ||
            FAILED(dev->CreateRootSignature(0, sig->GetBufferPointer(), sig->GetBufferSize(),
                                            IID_PPV_ARGS(&rs)))) {
            fail = true;
            mgpu::fg::fg_log("sl: MV resample root signature failed");
            return false;
        }
        void* raw = nullptr;
        const char* how = nullptr;
        if (!mgpu::fg::pso_from_cso_or_dev(dev, rs.Get(), "mv_depth_upscale",
                                           "shaders/mv_depth_upscale.hlsl", "main", &raw, &how)) {
            fail = true;
            mgpu::fg::fg_log("sl: MV resample pso unavailable (mv_depth_upscale.cso)");
            return false;
        }
        pso.Attach(static_cast<ID3D12PipelineState*>(raw));
        D3D12_DESCRIPTOR_HEAP_DESC hd{};
        hd.Type = D3D12_DESCRIPTOR_HEAP_TYPE_CBV_SRV_UAV;
        hd.NumDescriptors = 4;
        hd.Flags = D3D12_DESCRIPTOR_HEAP_FLAG_SHADER_VISIBLE;
        if (FAILED(dev->CreateDescriptorHeap(&hd, IID_PPV_ARGS(&heap)))) {
            fail = true;
            return false;
        }
        char b[160];
        std::snprintf(b, sizeof(b), "sl: MV resample ready (pso=%s)", (how != nullptr) ? how : "?");
        mgpu::fg::fg_log(b);
        return true;
    }

    bool ensure_tex(ID3D12Device* dev, uint32_t i, uint32_t nw, uint32_t nh) {
        if (mv_tex[i] && w[i] == nw && h[i] == nh) { return true; }
        mv_tex[i].Reset();
        dp_tex[i].Reset();
        auto mk = [&](DXGI_FORMAT fmt, Microsoft::WRL::ComPtr<ID3D12Resource>& out) -> bool {
            D3D12_RESOURCE_DESC rd{};
            rd.Dimension = D3D12_RESOURCE_DIMENSION_TEXTURE2D;
            rd.Width = nw; rd.Height = nh; rd.DepthOrArraySize = 1; rd.MipLevels = 1;
            rd.Format = fmt; rd.SampleDesc.Count = 1;
            rd.Flags = D3D12_RESOURCE_FLAG_ALLOW_UNORDERED_ACCESS;
            D3D12_HEAP_PROPERTIES hp{};
            hp.Type = D3D12_HEAP_TYPE_DEFAULT;
            hp.CreationNodeMask = 1; hp.VisibleNodeMask = 1;
            return SUCCEEDED(dev->CreateCommittedResource(&hp, D3D12_HEAP_FLAG_NONE, &rd,
                D3D12_RESOURCE_STATE_COMMON, nullptr, IID_PPV_ARGS(&out)));
        };
        if (!mk(DXGI_FORMAT_R16G16_FLOAT, mv_tex[i]) ||
            !mk(DXGI_FORMAT_R32_FLOAT, dp_tex[i])) { return false; }
        w[i] = nw; h[i] = nh;
        return true;
    }

    bool record(ID3D12GraphicsCommandList* cl, ID3D12Device* dev,
                ID3D12Resource* mv_src, D3D12_RESOURCE_STATES mv_state, DXGI_FORMAT mv_fmt,
                uint32_t mw, uint32_t mh,
                ID3D12Resource* dp_src, D3D12_RESOURCE_STATES dp_state, DXGI_FORMAT dp_fmt,
                uint32_t dw, uint32_t dh,
                ID3D12Resource** out_mv, ID3D12Resource** out_dp);
};
MvResample g_mv_resample;

bool MvResample::record(ID3D12GraphicsCommandList* cl, ID3D12Device* dev,
                        ID3D12Resource* mv_src, D3D12_RESOURCE_STATES mv_state, DXGI_FORMAT mv_fmt,
                        uint32_t mw, uint32_t mh,
                        ID3D12Resource* dp_src, D3D12_RESOURCE_STATES dp_state, DXGI_FORMAT dp_fmt,
                        uint32_t dw, uint32_t dh,
                        ID3D12Resource** out_mv, ID3D12Resource** out_dp) {
    if (cl == nullptr || dev == nullptr || mv_src == nullptr || dp_src == nullptr ||
        dw == 0u || dh == 0u || mw == 0u || mh == 0u || out_mv == nullptr || out_dp == nullptr) {
        return false;
    }
    if (!ensure_pipe(dev)) { return false; }
    idx = (idx + 1u) % kRing;
    if (!ensure_tex(dev, idx, dw, dh)) { return false; }
    const UINT inc = dev->GetDescriptorHandleIncrementSize(D3D12_DESCRIPTOR_HEAP_TYPE_CBV_SRV_UAV);
    D3D12_CPU_DESCRIPTOR_HANDLE cpu = heap->GetCPUDescriptorHandleForHeapStart();
    D3D12_SHADER_RESOURCE_VIEW_DESC sv{};
    sv.ViewDimension = D3D12_SRV_DIMENSION_TEXTURE2D;
    sv.Shader4ComponentMapping = D3D12_DEFAULT_SHADER_4_COMPONENT_MAPPING;
    sv.Texture2D.MipLevels = 1;
    sv.Format = mv_fmt;
    dev->CreateShaderResourceView(mv_src, &sv, cpu);
    D3D12_CPU_DESCRIPTOR_HANDLE c1 = cpu; c1.ptr += inc;
    sv.Format = dp_fmt;
    dev->CreateShaderResourceView(dp_src, &sv, c1);
    D3D12_UNORDERED_ACCESS_VIEW_DESC uv{};
    uv.ViewDimension = D3D12_UAV_DIMENSION_TEXTURE2D;
    D3D12_CPU_DESCRIPTOR_HANDLE c2 = cpu; c2.ptr += inc * 2u;
    uv.Format = DXGI_FORMAT_R16G16_FLOAT;
    dev->CreateUnorderedAccessView(mv_tex[idx].Get(), nullptr, &uv, c2);
    D3D12_CPU_DESCRIPTOR_HANDLE c3 = cpu; c3.ptr += inc * 3u;
    uv.Format = DXGI_FORMAT_R32_FLOAT;
    dev->CreateUnorderedAccessView(dp_tex[idx].Get(), nullptr, &uv, c3);
    auto bar = [&](ID3D12Resource* r, D3D12_RESOURCE_STATES a, D3D12_RESOURCE_STATES b) {
        if (r == nullptr || a == b) { return; }
        D3D12_RESOURCE_BARRIER t{};
        t.Type = D3D12_RESOURCE_BARRIER_TYPE_TRANSITION;
        t.Transition.pResource = r;
        t.Transition.Subresource = D3D12_RESOURCE_BARRIER_ALL_SUBRESOURCES;
        t.Transition.StateBefore = a; t.Transition.StateAfter = b;
        cl->ResourceBarrier(1, &t);
    };
    const auto mv_from = (mv_state == static_cast<D3D12_RESOURCE_STATES>(0xFFFFFFFFu))
                             ? D3D12_RESOURCE_STATE_COMMON : mv_state;
    const auto dp_from = (dp_state == static_cast<D3D12_RESOURCE_STATES>(0xFFFFFFFFu))
                             ? D3D12_RESOURCE_STATE_COMMON : dp_state;
    bar(mv_src, mv_from, D3D12_RESOURCE_STATE_NON_PIXEL_SHADER_RESOURCE);
    bar(dp_src, dp_from, D3D12_RESOURCE_STATE_NON_PIXEL_SHADER_RESOURCE);
    bar(mv_tex[idx].Get(), D3D12_RESOURCE_STATE_COMMON, D3D12_RESOURCE_STATE_UNORDERED_ACCESS);
    bar(dp_tex[idx].Get(), D3D12_RESOURCE_STATE_COMMON, D3D12_RESOURCE_STATE_UNORDERED_ACCESS);
    ID3D12DescriptorHeap* heaps[1] = { heap.Get() };
    cl->SetDescriptorHeaps(1, heaps);
    cl->SetComputeRootSignature(rs.Get());
    cl->SetPipelineState(pso.Get());
    // Mode：缩小用前景取(1)，放大/同尺寸用深度引导双线性(0)（mv_depth_upscale.hlsl 说明）。
    const uint32_t mode = (mw > dw || mh > dh) ? 1u : 0u;
    const float depth_k = 200.0f;   // 注意：shader 的 DepthK 是 float，按位传（不是 200u）。
    uint32_t depth_ku = 0u;
    std::memcpy(&depth_ku, &depth_k, sizeof(depth_ku));
    const uint32_t c[8] = { dw, dh, mw, mh, dw, dh, depth_ku, mode };
    cl->SetComputeRoot32BitConstants(0, 8, c, 0);
    D3D12_GPU_DESCRIPTOR_HANDLE gpu = heap->GetGPUDescriptorHandleForHeapStart();
    cl->SetComputeRootDescriptorTable(1, gpu);
    gpu.ptr += inc * 2u;
    cl->SetComputeRootDescriptorTable(2, gpu);
    cl->Dispatch((dw + 7u) / 8u, (dh + 7u) / 8u, 1);
    {
        D3D12_RESOURCE_BARRIER u{};
        u.Type = D3D12_RESOURCE_BARRIER_TYPE_UAV;
        u.UAV.pResource = mv_tex[idx].Get();
        cl->ResourceBarrier(1, &u);
        u.UAV.pResource = dp_tex[idx].Get();
        cl->ResourceBarrier(1, &u);
    }
    bar(mv_tex[idx].Get(), D3D12_RESOURCE_STATE_UNORDERED_ACCESS, D3D12_RESOURCE_STATE_COMMON);
    bar(dp_tex[idx].Get(), D3D12_RESOURCE_STATE_UNORDERED_ACCESS, D3D12_RESOURCE_STATE_COMMON);
    bar(mv_src, D3D12_RESOURCE_STATE_NON_PIXEL_SHADER_RESOURCE, mv_from);
    bar(dp_src, D3D12_RESOURCE_STATE_NON_PIXEL_SHADER_RESOURCE, dp_from);
    *out_mv = mv_tex[idx].Get();
    *out_dp = dp_tex[idx].Get();
    return true;
}

bool snapshot_enabled() { static const bool v = env_on("MGPU_SL_HUDLESS_SNAPSHOT", true); return v; }
// CP2077：声明 PIXEL|NON_PIXEL 实际是 UAV（lock_frame CyberpunkHudlessState）。
bool cp_hudless_uav_quirk() { static const bool v = env_on("MGPU_SL_CP_HUDLESS_UAV", true); return v; }

void tex_size(void* native, uint32_t& w, uint32_t& h) {
    w = h = 0;
    auto* r = static_cast<ID3D12Resource*>(native);
    if (r == nullptr) { return; }
    const D3D12_RESOURCE_DESC d = r->GetDesc();
    w = static_cast<uint32_t>(d.Width);
    h = d.Height;
}

void stage_reset() { g_stage = SlStage{}; }

void lane_diag() {
    static unsigned long long t0 = GetTickCount64();
    const unsigned long long now = GetTickCount64();
    if (now - t0 < 1000ull) { return; }
    char b[256];
    std::snprintf(b, sizeof(b),
                  "sl: tag lane pub=%llu/s tags=%llu/s mismatch=%llu nocolour=%llu"
                  " hud=%llu/%llu snap=%llu ui=%llu/%llu",
                  (g_pub * 1000ull) / (now - t0), (g_tags * 1000ull) / (now - t0), g_mm, g_nocol,
                  (g_hud_seen * 1000ull) / (now - t0), (g_hud_pub * 1000ull) / (now - t0),
                  (g_hud_snap_ok * 1000ull) / (now - t0),
                  (g_ui_seen * 1000ull) / (now - t0), (g_ui_pub * 1000ull) / (now - t0));
    mgpu::fg::fg_log(b);
    g_pub = g_tags = 0ull; g_hud_seen = g_hud_pub = g_hud_snap_ok = 0ull;
    g_ui_seen = g_ui_pub = 0ull; t0 = now;
}

// ★ 2026-12-28（PRAGMATA/RE）：UI 与 HUDless 的 tag **在 SR tag 之后单独一批才来**（已由 SL tag probe 证实：
//   同帧先 [3,4,0,1,13]，随后 [2,23]）。所以“最近还在给 UI”的期间要**等 UI 到齐再发布**，
//   否则这条 record 永远看不到 UI（实测 hud_seen=24/s 而 hud_pub=0/s）。
//   force=true：帧边界/发布前 flush，用上一帧已有的东西发布（不能把上一帧丢掉）。
bool ui_recent() {
    return g_ui_last_ms != 0ull && (GetTickCount64() - g_ui_last_ms) < 1500ull;
}

void lane_publish_if_ready(bool force = false) {
    lane_diag();
    if (g_stage.published) { return; }
    if (g_stage.mv == nullptr || g_stage.depth == nullptr) { return; }
    if (g_stage.mw == 0u || g_stage.mh == 0u) { stage_reset(); return; }
    // ★ 2026-12-28：真机上 HUDless 和 UI 会分两批到（[0,1,2] 然后 [23]）→ 只要“最近在给 UI”
    //   且本帧还没拿到 UI 就继续等（不能因为 hudless 到了就提前发布，那样 ui_pub 恒 0）。
    if (!force && ui_recent() && g_stage.ui == nullptr) { return; }
    // MV/depth same-size + depth-format unify:
    //   PBZ/UE5 allocates MV and depth 2-3 px apart (2562x1441 vs 2564x1444) and its
    //   depth is wide R32G8X24_TYPELESS (producer canonical codec rejects that).
    //   => convert depth to R32_FLOAT with compute (also cropping to the common size),
    //      and crop-copy whichever is larger for the remaining size difference.
    //   When sizes match and depth is already 32-bit, nothing is touched (CP2077 path).
    {
        auto* cl = static_cast<ID3D12GraphicsCommandList*>(g_stage.cmd);
        auto* mv_res = static_cast<ID3D12Resource*>(g_stage.mv);
        auto* dp_res = static_cast<ID3D12Resource*>(g_stage.depth);
        ID3D12Device* dev = nullptr;
        if (cl == nullptr || mv_res == nullptr || dp_res == nullptr ||
            FAILED(mv_res->GetDevice(IID_PPV_ARGS(&dev))) || dev == nullptr) {
            ++g_mm; stage_reset(); return;
        }
        const D3D12_RESOURCE_DESC mdesc = mv_res->GetDesc();
        const D3D12_RESOURCE_DESC ddesc = dp_res->GetDesc();
        {
            static uint32_t l_mvf = 0xFFFFFFFFu, l_dpf = 0xFFFFFFFFu;
            if (mdesc.Format != l_mvf || ddesc.Format != l_dpf) {
                l_mvf = mdesc.Format; l_dpf = ddesc.Format;
                char fmb[200];
                std::snprintf(fmb, sizeof(fmb),
                              "sl: lane formats mv=%ux%u fmt=%u depth=%ux%u fmt=%u"
                              " mv3d=%u ortho=%u tags=0x%X",
                              static_cast<unsigned>(mdesc.Width), static_cast<unsigned>(mdesc.Height),
                              static_cast<unsigned>(mdesc.Format),
                              static_cast<unsigned>(ddesc.Width), static_cast<unsigned>(ddesc.Height),
                              static_cast<unsigned>(ddesc.Format),
                              static_cast<unsigned>(g_slraw_local.motion_vectors_3d),
                              static_cast<unsigned>(g_slraw_local.orthographic),
                              static_cast<unsigned>(g_slraw_local.tag_mask));
                mgpu::fg::fg_log(fmb);
            }
        }
        const bool wide = (ddesc.Format == DXGI_FORMAT_R32G8X24_TYPELESS ||
                           ddesc.Format == DXGI_FORMAT_D32_FLOAT_S8X24_UINT);
        const bool dp32_ok = (ddesc.Format == DXGI_FORMAT_R32_FLOAT ||
                              ddesc.Format == DXGI_FORMAT_R32_TYPELESS ||
                              ddesc.Format == DXGI_FORMAT_R32_UINT);
        // ★ v6.2 诊断：在 tag 的 cmd list 上把原始 MV 中心 8x8 拷到 readback，下一帧打印样本，
        //   判断是 UE tag 资源本身为 0，还是快照/拷贝路径问题。
        {
            static bool s_probe_on = env_on("MGPU_SL_MV_PROBE", false);
            static ID3D12Resource* s_rb = nullptr;
            static bool s_pending = false;
            static int s_left = 5, s_n = 0;
            if (s_probe_on && s_rb == nullptr && dev != nullptr) {
                D3D12_HEAP_PROPERTIES hp{}; hp.Type = D3D12_HEAP_TYPE_READBACK;
                D3D12_RESOURCE_DESC bd{};
                bd.Dimension = D3D12_RESOURCE_DIMENSION_BUFFER;
                bd.Width = 256ull * 16ull; bd.Height = 1; bd.DepthOrArraySize = 1; bd.MipLevels = 1;
                bd.Format = DXGI_FORMAT_UNKNOWN; bd.SampleDesc.Count = 1;
                bd.Layout = D3D12_TEXTURE_LAYOUT_ROW_MAJOR;
                (void)dev->CreateCommittedResource(&hp, D3D12_HEAP_FLAG_NONE, &bd,
                    D3D12_RESOURCE_STATE_COPY_DEST, nullptr, IID_PPV_ARGS(&s_rb));
            }
            if (s_probe_on && s_pending && s_rb != nullptr) {
                void* pp = nullptr;
                const D3D12_RANGE rr{ 0, 256u * 16u };
                if (SUCCEEDED(s_rb->Map(0, &rr, &pp)) && pp != nullptr) {
                    const unsigned char* q = static_cast<const unsigned char*>(pp);
                    char b[256];
                    const unsigned char* q2 = q + 256u * 8u;
                    std::snprintf(b, sizeof(b),
                        "sl: mvprobe#%d raw=%02x%02x%02x%02x %02x%02x%02x%02x %02x%02x%02x%02x %02x%02x%02x%02x snap=%02x%02x%02x%02x %02x%02x%02x%02x",
                        s_n, q[0],q[1],q[2],q[3],q[4],q[5],q[6],q[7],
                        q[8],q[9],q[10],q[11],q[12],q[13],q[14],q[15],
                        q2[0],q2[1],q2[2],q2[3],q2[4],q2[5],q2[6],q2[7]);
                    mgpu::fg::fg_log(b);
                    const D3D12_RANGE wn{ 0, 0 };
                    s_rb->Unmap(0, &wn);
                }
                s_pending = false;
            }
            if (s_probe_on && s_rb != nullptr && s_left > 0 && cl != nullptr &&
                mdesc.Dimension == D3D12_RESOURCE_DIMENSION_TEXTURE2D &&
                mdesc.Width >= 8ull && mdesc.Height >= 8u) {
                D3D12_TEXTURE_COPY_LOCATION d{};
                d.pResource = s_rb; d.Type = D3D12_TEXTURE_COPY_TYPE_PLACED_FOOTPRINT;
                d.PlacedFootprint.Offset = 0;
                d.PlacedFootprint.Footprint.Format = mdesc.Format;
                d.PlacedFootprint.Footprint.Width = 8;
                d.PlacedFootprint.Footprint.Height = 8;
                d.PlacedFootprint.Footprint.Depth = 1;
                d.PlacedFootprint.Footprint.RowPitch = 256;
                D3D12_TEXTURE_COPY_LOCATION s{};
                s.pResource = mv_res; s.Type = D3D12_TEXTURE_COPY_TYPE_SUBRESOURCE_INDEX; s.SubresourceIndex = 0;
                const UINT cx = static_cast<UINT>(mdesc.Width / 2ull) - 4u;
                const UINT cy = static_cast<UINT>(mdesc.Height / 2u) - 4u;
                const D3D12_BOX box{ cx, cy, 0u, cx + 8u, cy + 8u, 1u };
                cl->CopyTextureRegion(&d, 0, 0, 0, &s, &box);
                s_pending = true; ++s_n; --s_left;
            }
        }
        // ★ v6.1（PBZ/UE5 MV 全 0 根因）：UE 把 MotionVectors 标成 eOnlyValidNow；资源在 tag 之后
        //   会被复用/清零，等到 Present 再拷就是 0。这里在 tag 自己的 cmd list 上立刻做一份
        //   快照（CropCopy 同尺寸拷贝，4 槽环），下游 unify/producer 都用快照。
        {
            static const bool s_mv_snap = env_on("MGPU_SL_MV_SNAPSHOT", true);
            if (s_mv_snap && mdesc.Dimension == D3D12_RESOURCE_DIMENSION_TEXTURE2D) {
                const uint32_t sw0 = (static_cast<uint32_t>(mdesc.Width) < g_stage.mw)
                                         ? static_cast<uint32_t>(mdesc.Width) : g_stage.mw;
                const uint32_t sh0 = (mdesc.Height < g_stage.mh) ? mdesc.Height : g_stage.mh;
                if (sw0 != 0u && sh0 != 0u) {
                    ID3D12Resource* snap = g_mv_snap.record(cl, dev, mv_res,
                        static_cast<D3D12_RESOURCE_STATES>(g_stage.mv_state),
                        sw0, sh0, sw0, sh0, mdesc.Format);
                    static int s_snaplog = 0;
                    if (snap != nullptr) {
                        mv_res = snap;
                        g_stage.mv_state = D3D12_RESOURCE_STATE_COMMON;
                        if (s_snaplog < 2) {
                            ++s_snaplog;
                            char sb[160];
                            std::snprintf(sb, sizeof(sb), "sl: mv snapshot used %ux%u ptr=%p",
                                          sw0, sh0, static_cast<void*>(snap));
                            mgpu::fg::fg_log(sb);
                        }
                    } else if (s_snaplog < 2) {
                        ++s_snaplog;
                        mgpu::fg::fg_log("sl: mv snapshot FAILED -> falling back to original tag resource");
                    }
                }
            }
        }
        // ★ v6.2 诊断：快照后的 MV 再采 8x8 到 readback 后半区（和 raw 对比）
        {
            static bool s_p2_on = env_on("MGPU_SL_MV_PROBE", false);
            static ID3D12Resource* s_rb2 = nullptr;
            static int s_left2 = 5;
            if (s_p2_on && cl != nullptr && mdesc.Dimension == D3D12_RESOURCE_DIMENSION_TEXTURE2D &&
                s_left2 > 0) {
                if (s_rb2 == nullptr) {
                    D3D12_HEAP_PROPERTIES hp{}; hp.Type = D3D12_HEAP_TYPE_READBACK;
                    D3D12_RESOURCE_DESC bd{};
                    bd.Dimension = D3D12_RESOURCE_DIMENSION_BUFFER;
                    bd.Width = 256ull * 8ull; bd.Height = 1; bd.DepthOrArraySize = 1; bd.MipLevels = 1;
                    bd.Format = DXGI_FORMAT_UNKNOWN; bd.SampleDesc.Count = 1;
                    bd.Layout = D3D12_TEXTURE_LAYOUT_ROW_MAJOR;
                    (void)dev->CreateCommittedResource(&hp, D3D12_HEAP_FLAG_NONE, &bd,
                        D3D12_RESOURCE_STATE_COPY_DEST, nullptr, IID_PPV_ARGS(&s_rb2));
                }
                if (s_rb2 != nullptr) {
                    void* pp2 = nullptr;
                    const D3D12_RANGE rr2{ 0, 256u * 8u };
                    if (SUCCEEDED(s_rb2->Map(0, &rr2, &pp2)) && pp2 != nullptr) {
                        const unsigned char* qq = static_cast<const unsigned char*>(pp2);
                        char b2[160];
                        std::snprintf(b2, sizeof(b2), "sl: mvprobe snap head=%02x%02x%02x%02x %02x%02x%02x%02x",
                                      qq[0],qq[1],qq[2],qq[3],qq[4],qq[5],qq[6],qq[7]);
                        mgpu::fg::fg_log(b2);
                        const D3D12_RANGE wn2{ 0, 0 };
                        s_rb2->Unmap(0, &wn2);
                    }
                    D3D12_TEXTURE_COPY_LOCATION d{};
                    d.pResource = s_rb2; d.Type = D3D12_TEXTURE_COPY_TYPE_PLACED_FOOTPRINT;
                    d.PlacedFootprint.Offset = 0;
                    d.PlacedFootprint.Footprint.Format = mdesc.Format;
                    d.PlacedFootprint.Footprint.Width = 8;
                    d.PlacedFootprint.Footprint.Height = 8;
                    d.PlacedFootprint.Footprint.Depth = 1;
                    d.PlacedFootprint.Footprint.RowPitch = 256;
                    D3D12_TEXTURE_COPY_LOCATION s{};
                    s.pResource = mv_res; s.Type = D3D12_TEXTURE_COPY_TYPE_SUBRESOURCE_INDEX; s.SubresourceIndex = 0;
                    const UINT cx = static_cast<UINT>(mdesc.Width / 2ull) - 4u;
                    const UINT cy = static_cast<UINT>(mdesc.Height / 2u) - 4u;
                    const D3D12_BOX box{ cx, cy, 0u, cx + 8u, cy + 8u, 1u };
                    cl->CopyTextureRegion(&d, 0, 0, 0, &s, &box);
                    --s_left2;
                }
            }
        }
        const uint32_t mw0 = g_stage.mw, mh0 = g_stage.mh;
        const uint32_t dw0 = g_stage.dw, dh0 = g_stage.dh;
        const uint32_t tw = (mw0 < dw0) ? mw0 : dw0;
        const uint32_t th = (mh0 < dh0) ? mh0 : dh0;
        const bool need_conv = (wide || !dp32_ok);
        ID3D12Resource* mv_fixed = mv_res;
        ID3D12Resource* dp_fixed = dp_res;
        bool ok = (tw != 0u && th != 0u);
        bool did_resample = false, did_conv = false, did_dp_crop = false, did_mv_crop = false;
        // 网格比例差大（尺寸比差 >12% 或宽高比不一致）：不能左上角裁切 —— 裁出来的 MV 与画面
        // 不对应。改为把 MV 重采样到 depth 网格（XeFG 要求 MV/depth 同 resourceSize）。
        const double rx = (dw0 != 0u) ? static_cast<double>(mw0) / static_cast<double>(dw0) : 1.0;
        const double ry = (dh0 != 0u) ? static_cast<double>(mh0) / static_cast<double>(dh0) : 1.0;
        const bool grid_mismatch = (mw0 != dw0 || mh0 != dh0) &&
            (std::fabs(rx - 1.0) > 0.12 || std::fabs(ry - 1.0) > 0.12 ||
             std::fabs(rx - ry) > 0.02);
        if (ok && grid_mismatch) {
            const bool dp_srv_ok = (ddesc.Format == DXGI_FORMAT_R32_FLOAT ||
                                    ddesc.Format == DXGI_FORMAT_R32_TYPELESS);
            const bool mv_fmt_ok = (mdesc.Format == DXGI_FORMAT_R16G16_FLOAT ||
                                    mdesc.Format == DXGI_FORMAT_R16G16_TYPELESS ||
                                    mdesc.Format == DXGI_FORMAT_R32G32_FLOAT);
            if (dp_srv_ok || need_conv) {
                if (need_conv) {
                    dp_fixed = g_dp_convert.record(cl, dev, dp_res,
                        static_cast<D3D12_RESOURCE_STATES>(g_stage.depth_state),
                        dw0, dh0, dw0, dh0, wide);
                    if (dp_fixed == nullptr) { ok = false; } else { did_conv = true; }
                }
                if (ok && mv_fmt_ok) {
                    const DXGI_FORMAT mv_fmt =
                        (mdesc.Format == DXGI_FORMAT_R16G16_TYPELESS)
                            ? DXGI_FORMAT_R16G16_FLOAT : mdesc.Format;
                    const D3D12_RESOURCE_STATES dp_st = need_conv
                        ? D3D12_RESOURCE_STATE_COMMON
                        : static_cast<D3D12_RESOURCE_STATES>(g_stage.depth_state);
                    ID3D12Resource* rmv = nullptr;
                    ID3D12Resource* rdp = nullptr;
                    if (g_mv_resample.record(cl, dev, mv_res,
                            static_cast<D3D12_RESOURCE_STATES>(g_stage.mv_state), mv_fmt,
                            mw0, mh0, dp_fixed, dp_st, DXGI_FORMAT_R32_FLOAT,
                            dw0, dh0, &rmv, &rdp)) {
                        mv_fixed = rmv;
                        dp_fixed = rdp;
                        did_resample = true;
                    }
                }
            }
        }
        // 重采样没成功时回到裁剪兜底（丢弃分支里可能做过的临时转换，不重复转）。
        if (ok && !did_resample && did_conv) { dp_fixed = dp_res; did_conv = false; }
        const bool need_dp_crop = !did_resample && !need_conv && (dw0 != tw || dh0 != th);
        const bool need_mv_crop = !did_resample && (mw0 != tw || mh0 != th);
        if (ok && need_conv) {
            dp_fixed = g_dp_convert.record(cl, dev, dp_res,
                static_cast<D3D12_RESOURCE_STATES>(g_stage.depth_state),
                dw0, dh0, tw, th, wide);
            if (dp_fixed == nullptr) { ok = false; }
        }
        if (ok && need_dp_crop) {
            dp_fixed = g_dp_fix.record(cl, dev, dp_res,
                static_cast<D3D12_RESOURCE_STATES>(g_stage.depth_state),
                dw0, dh0, tw, th, ddesc.Format);
            if (dp_fixed == nullptr) { ok = false; }
        }
        if (ok && need_mv_crop) {
            mv_fixed = g_mv_fix.record(cl, dev, mv_res,
                static_cast<D3D12_RESOURCE_STATES>(g_stage.mv_state),
                mw0, mh0, tw, th, mdesc.Format);
            if (mv_fixed == nullptr) { ok = false; }
        }
        // ★ 2026-12-27（RT/Path Tracing/RR）：MV 是 64bpp 格式时转成 R16G16_FLOAT（32bpp），
        //   否则 producer canonical codec 拒收（UNSUPPORTED: source format is not 32-bit/pixel）。
        bool did_mvconv = false;
        if (ok && !did_resample &&
            (mdesc.Format == DXGI_FORMAT_R32G32_FLOAT ||
             mdesc.Format == DXGI_FORMAT_R16G16B16A16_FLOAT ||
             mdesc.Format == DXGI_FORMAT_R16G16B16A16_TYPELESS ||
             mdesc.Format == DXGI_FORMAT_R32G32B32A32_FLOAT ||
             mdesc.Format == DXGI_FORMAT_R32G32B32A32_TYPELESS)) {
            ID3D12Resource* conv = g_mv_convert.record(
                cl, dev, mv_fixed,
                (mv_fixed == mv_res) ? g_stage.mv_state : 0xFFFFFFFFu,
                mdesc.Format, mw0, mh0);
            if (conv == nullptr) { ok = false; }
            else { mv_fixed = conv; did_mvconv = true; }
        }
        dev->Release();
        if (!ok) {
            ++g_mm;
            static ULONGLONG t_mm = 0;
            const ULONGLONG now_mm = GetTickCount64();
            if (now_mm - t_mm >= 1000ull) {
                t_mm = now_mm;
                char b[256];
                std::snprintf(b, sizeof(b),
                              "sl: MV/depth unify failed mv=%ux%u(fmt %u) depth=%ux%u(fmt %u) -> %ux%u",
                              static_cast<unsigned>(g_stage.mw), static_cast<unsigned>(g_stage.mh),
                              static_cast<unsigned>(mdesc.Format),
                              static_cast<unsigned>(g_stage.dw), static_cast<unsigned>(g_stage.dh),
                              static_cast<unsigned>(ddesc.Format),
                              static_cast<unsigned>(tw), static_cast<unsigned>(th));
                mgpu::fg::fg_log(b);
            }
            stage_reset();
            return;
        }
        if (did_resample) {
            g_stage.mv = mv_fixed; g_stage.mw = dw0; g_stage.mh = dh0;
            g_stage.depth = dp_fixed; g_stage.dw = dw0; g_stage.dh = dh0;
        } else {
            g_stage.mv = mv_fixed; g_stage.mw = tw; g_stage.mh = th;
            g_stage.depth = dp_fixed; g_stage.dw = tw; g_stage.dh = th;
        }
        if (need_conv || need_dp_crop || need_mv_crop || did_resample || did_mvconv) {
            static ULONGLONG t_fix = 0;
            const ULONGLONG now_fix = GetTickCount64();
            if (now_fix - t_fix >= 1000ull) {
                t_fix = now_fix;
                char b[256];
                std::snprintf(b, sizeof(b),
                              "sl: MV/depth unified to %ux%u (mv fmt %u depth fmt %u conv=%d dpcrop=%d mvcrop=%d resample=%d mvconv=%d)",
                              static_cast<unsigned>(g_stage.mw), static_cast<unsigned>(g_stage.mh),
                              static_cast<unsigned>(mdesc.Format), static_cast<unsigned>(ddesc.Format),
                              need_conv ? 1 : 0, need_dp_crop ? 1 : 0, need_mv_crop ? 1 : 0,
                              did_resample ? 1 : 0, did_mvconv ? 1 : 0);
                mgpu::fg::fg_log(b);
            }
        }
    }
    if (g_stage.colour == nullptr) {
        ++g_nocol;
        if (quirk_need_hudless()) { stage_reset(); return; }   // IgnoreTagsWithoutHudless
    }
    // mvecScale 是“归一化”系数：XeFG 要的是 texel->pixel 因子 = mvecScale * MV 尺寸
    // （lock_frame proxy_streamline.cpp:1236-1250 / OptiScaler Streamline_Inputs.cpp:231-238）。
    // HUDless：本批没有 HUDLessColor tag 时用最近一次的**稳定快照**（我们自己的纹理，
    // 200ms 内有效）。CP2077 把 HUDLess 标成 onlyValidNow，原始指针到 present 可能已被复用。
    ID3D12Resource* hud = static_cast<ID3D12Resource*>(g_stage.hudless);
    if (hud == nullptr && g_hud_stable != nullptr &&
        (GetTickCount64() - g_hud_stable_ms) < 200ull) {
        hud = g_hud_stable;
    }
    if (hud != nullptr) { ++g_hud_pub; }
    // ★ 2026-12-15：mvecScale 按 lock_frame 规则乘 MV 分辨率（归一化 → 像素），但若标题
    //   直接给的是像素单位（|mvecScale| > 4，如 CP2077 的 (3840,2160) 直报）就不重复乘。
    float msx = g_mvs_x, msy = g_mvs_y;
    // ★ 2026-12-15：mvecScale=0/未给时按“归一化 1.0”处理（否则 0*mw=0 → producer 回退成 1.0，
    //   XeFG 的 motionVectorScale 变成 1 而不是 3840 ⇒ MV 被缩小几千倍）。
    if (!(std::fabs(msx) > 1e-6f)) { msx = 1.0f; }
    if (!(std::fabs(msy) > 1e-6f)) { msy = 1.0f; }
    // ★ MV 网格尺寸用 tag 时的原始逻辑网格（orig_mw/mh）：裁剪/重采样后 XeFG 仍按
    //   「MV 值 × mvecScale×原网格宽」换算像素位移（重采样只是采样速度场、不缩放数值）。
    const float smw = (g_stage.orig_mw != 0u) ? static_cast<float>(g_stage.orig_mw)
                                              : static_cast<float>(g_stage.mw);
    const float smh = (g_stage.orig_mh != 0u) ? static_cast<float>(g_stage.orig_mh)
                                              : static_cast<float>(g_stage.mh);
    if (std::fabs(msx) <= 4.0f) { msx *= smw; }
    if (std::fabs(msy) <= 4.0f) { msy *= smh; }
    {
        static int told_ms = 0;
        if (told_ms < 2) { ++told_ms;
            char mb[224];
            std::snprintf(mb, sizeof(mb),
                          "sl: publish mv_scale=%.1f/%.1f (mvec=%.3f/%.3f mw=%u mh=%u orig=%u/%u)",
                          static_cast<double>(msx), static_cast<double>(msy),
                          static_cast<double>(g_mvs_x), static_cast<double>(g_mvs_y),
                          static_cast<unsigned>(g_stage.mw), static_cast<unsigned>(g_stage.mh),
                          static_cast<unsigned>(g_stage.orig_mw),
                          static_cast<unsigned>(g_stage.orig_mh));
            mgpu::fg::fg_log(mb);
        }
    }
    // ★ v6（A/B）：UE/PBZ 的 SL lane 只有 HUDless（无 ScalingOutputColor）。
    //   MGPU_SL_HUDLESS_AS_COLOUR=1 时把 HUDless 作为 colour 发布（配消费端
    //   MGPU_COLOUR_PROTO=stream 即得到 SL 原始 HUDless 颜色；用于伪影对照/raw dump）。
    void* pub_colour = g_stage.colour;
    if (pub_colour == nullptr && env_on("MGPU_SL_HUDLESS_AS_COLOUR", false) && hud != nullptr) {
        pub_colour = hud;
        static bool told_hc = false;
        if (!told_hc) {
            told_hc = true;
            mgpu::fg::fg_log("sl: colour missing -> using HUDless as colour (MGPU_SL_HUDLESS_AS_COLOUR=1)");
        }
    }
    // 2026-12-25: snapshot for the in-process XeFG backend (tag_frame -> 1X pipeline drive).
    {
        MgpuSlXefgTag t{};
        t.mv = g_stage.mv; t.mv_w = g_stage.mw; t.mv_h = g_stage.mh;
        t.dp = g_stage.depth; t.dp_w = g_stage.dw; t.dp_h = g_stage.dh;
        t.hud = hud; t.hud_w = g_stage.uw; t.hud_h = g_stage.uh;
        t.col_w = g_stage.cw; t.col_h = g_stage.ch;
        t.jitter_x = g_jit_x; t.jitter_y = g_jit_y;
        t.mv_scale_x = msx; t.mv_scale_y = msy;
        t.near_plane = g_cam_near; t.far_plane = g_cam_far;
        t.fov_y = g_cam_fov; t.aspect = g_cam_aspect;
        t.depth_inverted = g_cam_depth_inv; t.reset_history = g_cam_reset;
        std::memcpy(t.view, g_xefg_view, sizeof(t.view));
        t.has_view = g_xefg_has_view;
        g_xefg_tag = t;
        g_xefg_tag_valid = true;
    }
    mgpu_sl_fg_publish(g_stage.cmd, pub_colour, hud,
                       g_stage.depth, g_stage.mv,
                       g_stage.mw, g_stage.mh, g_jit_x, g_jit_y, msx, msy,
                       g_stage.uw, g_stage.uh,
                       g_stage.ui, g_stage.uiw, g_stage.uih);
    if (g_stage.ui != nullptr) { ++g_ui_pub; }
    ++g_pub;
    if (g_stage.frame_id != 0u) {
        // 帧号可用：保留本帧已收集的 tag（同一帧可能分多次 call 到的资源），只标记已发布；
        // 新帧到来时 lane_capture 会 stage_reset（对齐 OptiScaler Sl_Inputs::CheckForFrame）。
        g_stage.published = true;
    } else {
        stage_reset();
    }
}

// 逻辑尺寸：OptiScaler Streamline_Inputs.cpp:409-410 优先用 tag.extent（大纹理携带小有效区时
// 不能按资源 desc 放大），extent 为 0 才退回资源 desc。MV 尺寸决定 mvecScale 乘数，
// HUDless/colour 尺寸决定插值 rect，depth 尺寸参与 MV/depth 同网格契约。
void tag_size(const sl::ResourceTag& t, void* native, uint32_t& w, uint32_t& h) {
    tex_size(native, w, h);
    const uint32_t ew = static_cast<uint32_t>(t.extent.width);
    const uint32_t eh = static_cast<uint32_t>(t.extent.height);
    if (ew != 0u && eh != 0u) { w = ew; h = eh; }
}

// sl::Constants 的**全部**字段原样搬运（不解释/不换算）。
void slraw_note_constants(const sl::Constants& v) {
    auto& r = g_slraw_local;
    auto cp16 = [](float* d, const void* s) { std::memcpy(d, s, 16u * sizeof(float)); };
    cp16(r.cameraViewToClip, &v.cameraViewToClip);
    cp16(r.clipToCameraView, &v.clipToCameraView);
    cp16(r.clipToLensClip, &v.clipToLensClip);
    cp16(r.clipToPrevClip, &v.clipToPrevClip);
    cp16(r.prevClipToClip, &v.prevClipToClip);
    r.jitter_x = v.jitterOffset.x; r.jitter_y = v.jitterOffset.y;
    r.mvec_scale_x = v.mvecScale.x; r.mvec_scale_y = v.mvecScale.y;
    r.pinhole_x = v.cameraPinholeOffset.x; r.pinhole_y = v.cameraPinholeOffset.y;
    r.camera_pos[0] = v.cameraPos.x; r.camera_pos[1] = v.cameraPos.y; r.camera_pos[2] = v.cameraPos.z;
    r.camera_up[0] = v.cameraUp.x; r.camera_up[1] = v.cameraUp.y; r.camera_up[2] = v.cameraUp.z;
    r.camera_right[0] = v.cameraRight.x; r.camera_right[1] = v.cameraRight.y; r.camera_right[2] = v.cameraRight.z;
    r.camera_fwd[0] = v.cameraFwd.x; r.camera_fwd[1] = v.cameraFwd.y; r.camera_fwd[2] = v.cameraFwd.z;
    r.camera_near = v.cameraNear; r.camera_far = v.cameraFar;
    r.camera_fov = v.cameraFOV; r.camera_aspect = v.cameraAspectRatio;
    r.mv_invalid_value = v.motionVectorsInvalidValue;
    r.depth_inverted = static_cast<uint8_t>(v.depthInverted);
    r.camera_motion_included = static_cast<uint8_t>(v.cameraMotionIncluded);
    r.motion_vectors_3d = static_cast<uint8_t>(v.motionVectors3D);
    r.reset = static_cast<uint8_t>(v.reset);
    r.orthographic = static_cast<uint8_t>(v.orthographicProjection);
    r.mv_dilated = static_cast<uint8_t>(v.motionVectorsDilated);
    r.mv_jittered = static_cast<uint8_t>(v.motionVectorsJittered);
    r.sl_struct_version = static_cast<uint32_t>(v.structVersion);
    if (v.structVersion >= sl::kStructVersion2) {
        r.min_rel_linear_depth_sep = v.minRelativeLinearDepthObjectSeparation;
    }
    r.valid |= 1u;
    slraw_commit();
}

mgpu::fg::SlRawTagInfo* slraw_tag_slot(uint32_t type) {
    auto& r = g_slraw_local;
    for (uint32_t i = 0; i < r.tag_count && i < mgpu::fg::kSlRawMaxTags; ++i) {
        if (r.tags[i].type == type) { return &r.tags[i]; }
    }
    if (r.tag_count < mgpu::fg::kSlRawMaxTags) {
        auto& e = r.tags[r.tag_count++];
        e = mgpu::fg::SlRawTagInfo{};
        e.type = type;
        return &e;
    }
    return nullptr;
}

// 一条 SL ResourceTag 的原始元数据（extent / 资源 desc / fmt / state / lifecycle）。
void slraw_note_tag(const sl::ResourceTag& t, uint32_t frame_id) {
    auto& r = g_slraw_local;
    if (frame_id != 0u && frame_id != g_slraw_tag_frame) {
        g_slraw_tag_frame = frame_id;
        r.tag_count = 0u; r.tag_mask = 0u;
        for (uint32_t i = 0; i < mgpu::fg::kSlRawMaxTags; ++i) { r.tags[i] = mgpu::fg::SlRawTagInfo{}; }
    }
    if (frame_id != 0u) { r.tag_frame_id = frame_id; }
    const uint32_t type = static_cast<uint32_t>(t.type);
    if (type < 32u) { r.tag_mask |= (1u << type); }
    // ★ 2026-12-27（PT/RR）：首次出现 RR tags（Albedo=7 / SpecularAlbedo=8 / NormalRoughness=14）
    //   → 下一帧带 reset_history，让 consumer 强制 scene-cut + self-pair（避免跨 RT/PT 历史混用）。
    if ((type == 7u || type == 8u || type == 14u) && !g_rr_seen) {
        g_rr_seen = true;
        g_rr_reset_pending = true;
        mgpu::fg::fg_log("sl: RR tags detected (Albedo/NormalRoughness) -> request history reset");
    }
    auto* e = slraw_tag_slot(type);
    if (e == nullptr) { return; }
    e->type = type;
    e->extent_w = static_cast<uint32_t>(t.extent.width);
    e->extent_h = static_cast<uint32_t>(t.extent.height);
    e->extent_left = static_cast<uint32_t>(t.extent.left);
    e->extent_top = static_cast<uint32_t>(t.extent.top);
    e->lifecycle = static_cast<uint32_t>(t.lifecycle);
    e->validity = 0u;
    uint32_t rw = 0u, rh = 0u; uint32_t fmt = 0u; uint32_t st = 0xFFFFFFFFu;
    if (t.resource != nullptr) {
        st = t.resource->state;
        rw = t.resource->width; rh = t.resource->height;
        fmt = t.resource->nativeFormat;
        auto* res = static_cast<ID3D12Resource*>(t.resource->native);
        if (res != nullptr) {
            const D3D12_RESOURCE_DESC d = res->GetDesc();
            if (d.Width != 0ull && d.Height != 0u) {
                rw = static_cast<uint32_t>(d.Width); rh = d.Height;
            }
            if (d.Format != DXGI_FORMAT_UNKNOWN) { fmt = static_cast<uint32_t>(d.Format); }
        }
    }
    e->res_w = rw; e->res_h = rh; e->fmt = fmt; e->state = st;
    const uint32_t lw = (e->extent_w != 0u && e->extent_h != 0u) ? e->extent_w : rw;
    const uint32_t lh = (e->extent_w != 0u && e->extent_h != 0u) ? e->extent_h : rh;
    auto set_dims = [&](uint32_t& ow, uint32_t& oh, uint32_t& orw, uint32_t& orh) {
        ow = lw; oh = lh; orw = rw; orh = rh;
    };
    switch (type) {
    case sl::kBufferTypeMotionVectors: set_dims(r.mvs_logical_w, r.mvs_logical_h, r.mvs_res_w, r.mvs_res_h); break;
    case sl::kBufferTypeDepth:         set_dims(r.depth_logical_w, r.depth_logical_h, r.depth_res_w, r.depth_res_h); break;
    case sl::kBufferTypeHUDLessColor:  set_dims(r.hudless_logical_w, r.hudless_logical_h, r.hudless_res_w, r.hudless_res_h); break;
    case sl::kBufferTypeScalingOutputColor: set_dims(r.colour_logical_w, r.colour_logical_h, r.colour_res_w, r.colour_res_h); break;
    default: break;
    }
    r.valid |= 2u;
}

void lane_capture(const sl::ResourceTag* tags, uint32_t n, sl::CommandBuffer* cmd,
                  uint32_t frame_id) {
    if (!sltag_lane() || tags == nullptr || n == 0u) { return; }
    // 帧边界（对齐 OptiScaler Sl_Inputs::CheckForFrame / _frameIdIndex）：
    //   旧 API（frame_id==0）沿用原行为：发布后 stage_reset；
    //   slSetTagForFrame 带帧号时，只有帧号变化才清 stage —— 同一帧的多批 tag 累积，
    //   绝不会把上一帧残留的 MV/depth 和新帧的 constants（jitter）配在一起。
    if (frame_id != 0u) {
        if (g_stage.frame_id != frame_id) {
            // ★ 2026-12-28：新帧开始 → 先把上一帧未发布的 stage 强行发布（别丢帧，也别把 UI 漏掉）
            if (!g_stage.published && g_stage.mv != nullptr && g_stage.depth != nullptr) {
                lane_publish_if_ready(true);
            }
            stage_reset();
            g_stage.frame_id = frame_id;
        }
    } else if (g_stage.published) {
        stage_reset();
    }
    for (uint32_t i = 0; i < n; ++i) {
        const sl::ResourceTag& t = tags[i];
        if (t.resource == nullptr || t.resource->native == nullptr) { continue; }
        // IgnoreValidUntilEvaluateForFG（007）：eValidUntilEvaluate 的 tag 不进 FG stage。
        if (quirk_skip_eval_tags() && t.lifecycle == sl::ResourceLifecycle::eValidUntilEvaluate) {
            continue;
        }
        ++g_tags;
        slraw_note_tag(t, frame_id);   // ★ v6：原始 tag 元数据（extent/desc/fmt/state/lifecycle）
        {   // ★ v6.2 诊断（默认关；MGPU_SL_MV_PROBE=1 打开）：前 16 个 tag 的 type/fmt/size/指针
            static const bool s_taglog_on = env_on("MGPU_SL_MV_PROBE", false);
            static int s_taglog = 0;
            if (s_taglog_on && s_taglog < 16) {
                auto* rr = static_cast<ID3D12Resource*>(t.resource->native);
                const D3D12_RESOURCE_DESC dd = (rr != nullptr) ? rr->GetDesc() : D3D12_RESOURCE_DESC{};
                char tb[224];
                std::snprintf(tb, sizeof(tb),
                              "sl: tag#%d type=%u ptr=%p fmt=%u %ux%u ext=%ux%u state=0x%X life=%d",
                              s_taglog++, static_cast<unsigned>(t.type), static_cast<void*>(rr),
                              static_cast<unsigned>(dd.Format), static_cast<unsigned>(dd.Width),
                              static_cast<unsigned>(dd.Height), static_cast<unsigned>(t.extent.width),
                              static_cast<unsigned>(t.extent.height), t.resource->state,
                              static_cast<int>(t.lifecycle));
                mgpu::fg::fg_log(tb);
            }
        }
        switch (t.type) {
        case sl::kBufferTypeMotionVectors:
            g_stage.mv = t.resource->native;
            g_stage.mv_state = t.resource->state;
            tag_size(t, g_stage.mv, g_stage.mw, g_stage.mh);
            g_stage.orig_mw = g_stage.mw;
            g_stage.orig_mh = g_stage.mh;
            break;
        case sl::kBufferTypeDepth:
            g_stage.depth = t.resource->native;
            g_stage.depth_state = t.resource->state;
            tag_size(t, g_stage.depth, g_stage.dw, g_stage.dh);
            break;
        case sl::kBufferTypeHUDLessColor: {
            g_stage.hudless = t.resource->native;
            tag_size(t, g_stage.hudless, g_stage.uw, g_stage.uh);
            ++g_hud_seen;
            // onlyValidNow（CP2077 就是这种）：在 tag 自己的 list 上快照到我们的稳定
            // 纹理（FP16 scRGB -> R10 PQ），下游只读快照。eValidUntilPresent 的保持原样。
            const bool only_now = (t.lifecycle != sl::ResourceLifecycle::eValidUntilPresent);
            if (only_now && snapshot_enabled() && cmd != nullptr) {
                auto* src = static_cast<ID3D12Resource*>(t.resource->native);
                ID3D12Device* dev = nullptr;
                if (src != nullptr && SUCCEEDED(src->GetDevice(IID_PPV_ARGS(&dev))) && dev != nullptr) {
                    const D3D12_RESOURCE_DESC d = src->GetDesc();
                    D3D12_RESOURCE_STATES st = static_cast<D3D12_RESOURCE_STATES>(t.resource->state);
                    if (st == static_cast<D3D12_RESOURCE_STATES>(0xFFFFFFFFu)) {
                        st = D3D12_RESOURCE_STATE_COMMON;
                    }
                    ID3D12Resource* snap = nullptr;
                    uint32_t out_w = static_cast<uint32_t>(d.Width), out_h = d.Height;
                    snap = g_hud_snap.capture(
                        dev, static_cast<ID3D12GraphicsCommandList*>(cmd), src, st,
                        static_cast<uint32_t>(d.Width), d.Height, cp_hudless_uav_quirk());
                    out_w = static_cast<uint32_t>(d.Width); out_h = d.Height;
                    dev->Release();
                    if (snap != nullptr) {
                        g_hud_stable = snap;
                        g_hud_stable_ms = GetTickCount64();
                        g_stage.hudless = snap;
                        // 逻辑尺寸（extent 优先）保持不变：快照纹理按资源 desc 开，
                        // 但插值 rect / 流几何用的是 tag.extent（OptiScaler 同形）。
                        (void)out_w; (void)out_h;
                        ++g_hud_snap_ok;
                        static bool told_snap = false;
                        if (!told_snap) {
                            told_snap = true;
                            char b[224];
                            std::snprintf(b, sizeof(b),
                                          "sl: HUDLESS snapshot %ux%u fmt %u -> %ux%u R10 PQ"
                                          " (onlyValidNow, cp_uav_quirk=%d)",
                                          static_cast<unsigned>(d.Width), static_cast<unsigned>(d.Height),
                                          static_cast<unsigned>(d.Format),
                                          static_cast<unsigned>(out_w), static_cast<unsigned>(out_h),
                                          cp_hudless_uav_quirk() ? 1 : 0);
                            mgpu::fg::fg_log(b);
                        }
                    }
                }
            }
            break;
        }
        case sl::kBufferTypeUIColorAndAlpha: {
            g_stage.ui = t.resource->native;
            g_stage.ui_state = t.resource->state;
            tag_size(t, g_stage.ui, g_stage.uiw, g_stage.uih);
            ++g_ui_seen;
            g_ui_last_ms = GetTickCount64();
            break;
        }
        case sl::kBufferTypeScalingOutputColor:
            // 含 UI 的最终帧 -> ui_synth 的 P；HUDless 是它的 Hs，两者必须分开保留。
            g_stage.colour = t.resource->native;
            tag_size(t, g_stage.colour, g_stage.cw, g_stage.ch);
            break;
        default: break;
        }
    }
    if (cmd != nullptr) { g_stage.cmd = cmd; }
    if ((g_slraw_local.valid & 2u) != 0u) { slraw_commit(); }
    lane_publish_if_ready();
}


// ---- fake SL player（MGPU_FAKE_SL_PLAYER，默认 1）----------------------------
//   剥掉 sl.dlss_g 插件后，游戏仍会问 DLSS-G 的状态（菜单/SetOptions）。必须由我们
//   应答，否则游戏判定“FG 不可用”→ 不再 tag → 我们失去输入。
//   对齐 lock_frame 的 FakeSlDlssg（proxy_streamline.cpp:872-909 dummy 实现）。
bool fake_sl_player() { static const bool v = env_on("MGPU_FAKE_SL_PLAYER", true); return v; }
static bool g_last_enabled = false;   // 2026-12-25: initial = FG off (OptiScaler: not active until SetOptions eOn)

sl::Result fake_set_options(const sl::ViewportHandle& vp, const sl::DLSSGOptions& opt) {
    (void)vp;
    const bool enabled = (opt.mode != sl::DLSSGMode::eOff);
    const unsigned frames = (opt.structVersion >= sl::kStructVersion2) ? opt.numFramesToGenerate : 1u;
    // 仍然把“游戏想要 FG 开/关”广播给 producer（DfSync.fg_enabled）。
    mgpu_producer_set_game_fg(enabled ? 1 : 0);
    static int told = 0;
    if (told < 4 || enabled != g_last_enabled) { ++told;
        g_last_enabled = enabled;
        char b[160];
        std::snprintf(b, sizeof(b), "sl: fake DLSS-G SetOptions mode=%u enabled=%d frames=%u ver=%zu",
                      static_cast<unsigned>(opt.mode), enabled ? 1 : 0, frames,
                      static_cast<size_t>(opt.structVersion));
        mgpu::fg::fg_log(b);
    }
    return sl::Result::eOk;
}

sl::Result fake_get_state(const sl::ViewportHandle& vp, sl::DLSSGState& st,
                          const sl::DLSSGOptions* opt) {
    (void)vp; (void)opt;
    // ★ 2026-12-16 对齐 lock_frame dummy_get_state：菜单会读 status/VRAM/minWidth/v2 字段；
    //   原来只写 numFramesToGenerateMax，其余为 0（status=未知）可能让菜单逻辑走异常分支。
    st.numFramesActuallyPresented = 2u;
    st.status = sl::DLSSGStatus::eOk;
    st.estimatedVRAMUsageInBytes = 300ull * 1024ull * 1024ull;
    st.minWidthOrHeight = 128u;
    if (st.structVersion >= sl::kStructVersion2) {
        st.numFramesToGenerateMax = 1u;   // 2x 上限；输入速率保持原生，真正插帧在消费端
        st.bIsVsyncSupportAvailable = sl::Boolean::eTrue;
        st.bReserved4 = sl::Boolean::eFalse;
    }
    return sl::Result::eOk;
}

// 给 sl_arch_win.cpp 的 interposer 钩子用：名字 -> 我们的实现（不是就返回 nullptr）。
extern "C" sl::Result mgpu_sl_fake_dlssg_set_options(const sl::ViewportHandle& vp, const sl::DLSSGOptions& opt) {
    return fake_set_options(vp, opt);
}
extern "C" sl::Result mgpu_sl_fake_dlssg_get_state(const sl::ViewportHandle& vp, sl::DLSSGState& st, const sl::DLSSGOptions* opt) {
    return fake_get_state(vp, st, opt);
}

extern "C" int mgpu_sl_fake_player_enabled() { return fake_sl_player() ? 1 : 0; }

extern "C" void* mgpu_sl_dummy_feature_fn(const char* name) {
    if (name == nullptr || !fake_sl_player()) { return nullptr; }
    if (std::strcmp(name, "slDLSSGSetOptions") == 0) { return reinterpret_cast<void*>(&fake_set_options); }
    if (std::strcmp(name, "slDLSSGGetState") == 0) { return reinterpret_cast<void*>(&fake_get_state); }
    return nullptr;
}

}  // namespace

// ---------------------------------------------------------------------------
// 2026-12-15：相机 / 常量提取 —— 照 lock_frame `proxy_streamline.cpp:fill_camera_from_constants`
//   + `backend_xefg.cpp:tag_frame_constants` 移植（CP2077 实测口径）：
//    · CP2077 的 cameraFOV 是**度**（75/60），>3 rad 时转弧度；
//    · near/far/fov/aspect 对非 Unreal 标题**从 cameraViewToClip 反推**（矩阵
//      `[1.1792 0 0 0][0 2.0963 0 0][0 0 ~0 1][0 0 0.02 0]`：c=m10≈0 → far=∞，
//      zn=d/|e|，vfov=2*atan(1/|m5|)，aspect=|m5|/|m0|）；
//    · 投影矩阵用 LH：dinv 时交换 near/far 再建（等价我们的 UNDO 深度方向约定），
//      far=∞ 用极限形式 m10=1,m11=1,m14=-zn；
//    · view 矩阵由 cameraRight/Up/Fwd/Position 构造（pos 全 0 时退单位阵）；
//    · 另把 `mvecScale` 原值打进日志（2077 是 (1,1) 还是 (3840,2160) 决定要不要乘分辨率）。
// ---------------------------------------------------------------------------
static uint32_t g_sl_flags = 0u;   // 最近一次 SL constants 的帧标志（MGPU_FG_FRAME_* 位）

void on_constants_impl(const sl::Constants& values, unsigned frame_id = 0u) {
    // 帧边界：新帧号开始时丢掉上一帧未发布的 tag stage，避免旧 MV/depth 配新 jitter
    // （对齐 OptiScaler Sl_Inputs::CheckForFrame）。lane_capture 侧按帧号同样会重置。
    if (frame_id != 0u) {
        static unsigned s_last_fid = 0u;
        if (frame_id != s_last_fid) {
            s_last_fid = frame_id;
            if (g_stage.frame_id != 0u && g_stage.frame_id != frame_id) { stage_reset(); }
        }
    }
    g_jit_x = values.jitterOffset.x;
    g_jit_y = values.jitterOffset.y;
    g_mvs_x = values.mvecScale.x;
    g_mvs_y = values.mvecScale.y;

    const bool inv_depth = (values.depthInverted == sl::Boolean::eTrue);
    {   // 帧 flags（对齐 lock_frame：DEPTH_INVERTED=1<<0 / MV_JITTERED=1<<2 / RESET=1<<9 / DILATED=1<<10 / 3D=1<<11 / CAM_MOTION=1<<12）
        static uint32_t s_fl = 0; (void)s_fl;
        g_sl_flags = 0u;
        if (inv_depth) g_sl_flags |= (1u << 0);
        if (values.motionVectorsJittered == sl::Boolean::eTrue) g_sl_flags |= (1u << 2);
        if (values.reset == sl::Boolean::eTrue) g_sl_flags |= (1u << 9);
        // dilated 同时置 HI_RES_MV(1<<3) 与 MV_DILATED(1<<10)：xm_record 与契约里两个名字都有
        // （OptiScaler: motionVectorsDilated→DisplayResolutionMVs→XeFG HIGH_RES_MV）。
        if (values.motionVectorsDilated == sl::Boolean::eTrue) g_sl_flags |= (1u << 10) | (1u << 3);
        if (values.motionVectors3D == sl::Boolean::eTrue) g_sl_flags |= (1u << 11);
        if (values.cameraMotionIncluded == sl::Boolean::eTrue) g_sl_flags |= (1u << 12);
        if (g_rr_reset_pending) { g_sl_flags |= (1u << 9); g_rr_reset_pending = false; }
    }
    float fov = values.cameraFOV;
    if (fov > 3.0f) { fov *= 0.017453292519943295f; }   // CP2077: 度 -> 弧度
    const float sl_fov = fov;                            // sl::Constants 自带 FOV（已转弧度）
    float aspect = values.cameraAspectRatio;
    float zn = values.cameraNear;
    float zf = values.cameraFar;

    // OptiScaler Streamline_Inputs.cpp:215-226 的粘滞兜底：一旦某帧见到 cameraNear/Far < 0
    // （坏 cameraViewToClip 的标题），永久停用矩阵反推，保留 sl::Constants 显式相机字段。
    static bool s_dont_recalc = false;
    if (!s_dont_recalc && (values.cameraNear < 0.0f || values.cameraFar < 0.0f)) {
        s_dont_recalc = true;
        mgpu::fg::fg_log("sl: cameraNear/Far < 0 -> cameraViewToClip recalc disabled (sticky)");
    }
    const float* vp = reinterpret_cast<const float*>(&values.cameraViewToClip);
    bool derived = false;
    {
        bool any = false;
        for (int k = 0; k < 16; ++k) { if (vp[k] != 0.0f && vp[k] == vp[k]) { any = true; break; } }
        const bool identity = (vp[0] == 1.0f && vp[5] == 1.0f && vp[10] == 1.0f &&
                               vp[1] == 0.0f && vp[2] == 0.0f && vp[3] == 0.0f &&
                               vp[4] == 0.0f && vp[6] == 0.0f && vp[7] == 0.0f &&
                               vp[8] == 0.0f && vp[9] == 0.0f && vp[11] == 0.0f &&
                               vp[12] == 0.0f && vp[13] == 0.0f && vp[14] == 0.0f && vp[15] == 1.0f);
        if (!s_dont_recalc && any && !identity && values.orthographicProjection != sl::Boolean::eTrue) {
            const double b  = vp[5];
            const double cc = vp[10];
            const double d  = vp[14];
            const double e  = vp[11];
            if (std::fabs(std::fabs(e) - 1.0) <= 1.0e-3 && std::isfinite(d) && std::fabs(b) > 1e-6) {
                double dzn = 0.0, dzf = 0.0;
                bool ok = true;
                if (std::fabs(cc) <= 1.0e-9) {
                    if (!(d > 0.0)) { ok = false; }
                    else { dzn = d / std::fabs(e); dzf = std::numeric_limits<double>::infinity(); }
                } else {
                    const double z0 = std::fabs(-d / cc);
                    const double z1 = std::fabs(d / (e - cc));
                    if (!std::isfinite(z0) || !std::isfinite(z1)) { ok = false; }
                    else {
                        dzn = (z0 < z1) ? z0 : z1;
                        dzf = (z0 < z1) ? z1 : z0;
                        if (!(dzn > 0.0) || !(dzf > dzn * 1.001)) { ok = false; }
                    }
                }
                const double dfov = 2.0 * std::atan(1.0 / std::fabs(b));
                if (ok && std::isfinite(dzn) && dfov > 0.05 && dfov < 2.5) {
                    zn = static_cast<float>(dzn);
                    zf = static_cast<float>(dzf);
                    fov = static_cast<float>(dfov);
                    if (vp[0] != 0.0f) {
                        const double da = std::fabs(b) / std::fabs(vp[0]);
                        if (da > 0.1 && da < 10.0) { aspect = static_cast<float>(da); }
                    }
                    derived = true;
                }
            }
        }
    }

    // camera-plane source（OptiScaler Streamline_Inputs.cpp:219-226）：
    //   非 Unreal：near/far/fov/aspect 总是从 cameraViewToClip 反推；
    //   Unreal  ：cameraViewToClip 不是可用投影，跳过反推，改用 sl::Constants 显式相机字段。
    // MGPU_CAM_MODE: 未设/-1 = auto（OptiScaler 规则），0 = 强制矩阵反推，
    //                1 = 强制 sl 字段（near/far/fov/aspect），2 = sl near/far + 矩阵 fov/aspect。
    {
        const auto sane = [](float v) { return std::isfinite(v) && std::fabs(v) < 1.0e30f; };
        const int cam_mode = mgpu::shimini::cfg_int("MGPU_CAM_MODE", -1);
        const bool unreal = sl_engine_unreal();
        const bool sl_far_ok = (sane(values.cameraFar) && values.cameraFar >= 0.0f) ||
                               (values.cameraFar == sl::INVALID_FLOAT);   // INVALID/0 => 无限远
        const bool sl_ok = sane(values.cameraNear) && values.cameraNear > 0.0f && sl_far_ok &&
                           sane(sl_fov) && sl_fov > 0.05f && sl_fov < 2.5f &&
                           sane(values.cameraAspectRatio) &&
                           values.cameraAspectRatio > 0.1f && values.cameraAspectRatio < 10.0f;
        const bool use_sl = (cam_mode == 1 || cam_mode == 2) || (cam_mode < 0 && unreal && sl_ok);
        if (use_sl) {
            if (sane(values.cameraNear) && values.cameraNear > 0.0f) { zn = values.cameraNear; }
            if (sane(values.cameraFar) && (values.cameraFar == 0.0f || values.cameraFar > zn)) {
                zf = values.cameraFar;
            } else if (values.cameraFar == sl::INVALID_FLOAT) {
                zf = 0.0f;                                  // 无限远（下面按 infinite 处理）
            }
            if (cam_mode != 2) {
                if (sane(sl_fov) && sl_fov > 0.05f && sl_fov < 2.5f) { fov = sl_fov; }
                if (sane(values.cameraAspectRatio) && values.cameraAspectRatio > 0.1f &&
                    values.cameraAspectRatio < 10.0f) {
                    aspect = values.cameraAspectRatio;
                }
            }
            derived = true;
        }
    }
    bool infinite = !std::isfinite(zf) || (zn > 0.0f && zf == 0.0f);
    // OptiScaler Unreal 规则（XeFG_Inputs_Dx12.cpp:465-474）：Unreal 的投影远平面是无限远，但并非
    // 每个 FG 后端都接受无限远平面（UE 自己的 DLSSG 集成用 r.Streamline.CustomCameraFarPlane 发
    // 有限值）。引擎=Unreal 时把无限远换成有限 75000（lock_frame --fg-far-finite 75000 已在 PBZ 验证）。
    // MGPU_UE_FAR_FINITE=0 关回无限远；MGPU_UE_FAR=<v> 改数值。
    if (infinite && sl_engine_unreal()) {
        static const float ue_far = []() {
            if (mgpu::shimini::cfg_flag("MGPU_UE_FAR_FINITE", 1) == 0) { return 0.0f; }
            const int v = mgpu::shimini::cfg_int("MGPU_UE_FAR", 75000);
            return (v > 0) ? static_cast<float>(v) : 75000.0f;
        }();
        if (ue_far > 0.0f) {
            zf = ue_far;
            infinite = false;
        }
    }
    if (zn > 0.0f && zf == 0.0f) { zf = zn + 1.0f; }
    if (!std::isfinite(zf)) { zf = (zn > 0.0f) ? (zn + 1.0f) : 1.0f; }

    // 投影（LH，row-major；lock_frame 的 depth_inverted 交换 near/far 做法）
    float P[16]{};
    bool proj_ok = false;
    if (zn > 0.0f && fov > 0.05f && fov < 2.5f && aspect > 0.1f && aspect < 10.0f) {
        float n2 = zn, f2 = zf;
        if (inv_depth) { const float t = n2; n2 = f2; f2 = t; }
        // 交换后处理 infinite（照 lock_frame：infinite 在交换后的哪一侧就设哪侧为 inf）
        float inf_n = n2, inf_f = f2;
        if (infinite) {
            if (f2 > n2) { inf_f = std::numeric_limits<float>::infinity(); }
            else if (n2 > f2) { inf_n = std::numeric_limits<float>::infinity(); }
        }
        const float fl = 1.0f / std::tan(fov * 0.5f);
        for (int k = 0; k < 16; ++k) { P[k] = 0.0f; }
        P[0] = fl / aspect;
        P[5] = fl;
        if (infinite) {
            P[11] = 1.0f;
            if (!std::isfinite(inf_n) && std::isfinite(inf_f)) {
                // reversed-Z infinite (near -> 1): limit of the finite formula ->
                // m22 = 0, m32 = +near (matches the game's own matrix / finite-limit).
                // (PBZ/UE hits this; CP2077 had a tiny nonzero m22 so it used the finite branch.)
                P[10] = 0.0f;
                P[14] = inf_f;
            } else {
                // standard-Z infinite (near -> 0): m22 = 1, m32 = -near
                const float zn2 = std::isfinite(inf_n) ? inf_n
                                  : (std::isfinite(inf_f) ? inf_f : 1.0f);
                P[10] = 1.0f;
                P[14] = -zn2;
            }
        } else {
            if (std::fabs(inf_f - inf_n) < 1e-5f) { inf_f = inf_n + 1.0f; }
            P[10] = inf_f / (inf_f - inf_n);
            P[11] = 1.0f;
            P[14] = -(inf_n * inf_f) / (inf_f - inf_n);
        }
        proj_ok = true;
    }

    // view：由 cameraRight/Up/Fwd/Position 构造（全 0 时单位阵）。
    //   ★ 对齐 lock_frame：标题不是每次 constants 都带 basis ⇒ 保留最近一次有效 basis（g_cam_* 语义）。
    float V[16]{};
    for (int k = 0; k < 16; ++k) { V[k] = (k % 5 == 0) ? 1.0f : 0.0f; }
    static float s_r[3]{}, s_u[3]{}, s_f[3]{}, s_p[3]{};
    static bool s_basis = false;
    {
        const float rx = values.cameraRight.x, ry = values.cameraRight.y, rz = values.cameraRight.z;
        const float ux = values.cameraUp.x,    uy = values.cameraUp.y,    uz = values.cameraUp.z;
        const float fx = values.cameraFwd.x,   fy = values.cameraFwd.y,   fz = values.cameraFwd.z;
        const float px = values.cameraPos.x,   py = values.cameraPos.y,   pz = values.cameraPos.z;
        const bool basis_ok = (rx != 0.0f || ry != 0.0f || rz != 0.0f) &&
                              (ux != 0.0f || uy != 0.0f || uz != 0.0f) &&
                              (fx != 0.0f || fy != 0.0f || fz != 0.0f);
        const bool pos_ok = (px != 0.0f || py != 0.0f || pz != 0.0f);
        if (basis_ok && pos_ok) {
            s_r[0]=rx; s_r[1]=ry; s_r[2]=rz;
            s_u[0]=ux; s_u[1]=uy; s_u[2]=uz;
            s_f[0]=fx; s_f[1]=fy; s_f[2]=fz;
            s_p[0]=px; s_p[1]=py; s_p[2]=pz;
            s_basis = true;
        }
        if (s_basis) {
            V[0] = s_r[0];  V[1] = s_u[0];  V[2]  = s_f[0];  V[3]  = 0.0f;
            V[4] = s_r[1];  V[5] = s_u[1];  V[6]  = s_f[1];  V[7]  = 0.0f;
            V[8] = s_r[2];  V[9] = s_u[2];  V[10] = s_f[2];  V[11] = 0.0f;
            V[12] = -(s_p[0] * s_r[0] + s_p[1] * s_r[1] + s_p[2] * s_r[2]);
            V[13] = -(s_p[0] * s_u[0] + s_p[1] * s_u[1] + s_p[2] * s_u[2]);
            V[14] = -(s_p[0] * s_f[0] + s_p[1] * s_f[1] + s_p[2] * s_f[2]);
            V[15] = 1.0f;
        }
    }

    g_cam_near = zn; g_cam_far = zf; g_cam_fov = fov; g_cam_aspect = aspect;
    g_cam_depth_inv = inv_depth ? 1 : 0;
    g_cam_reset = (values.reset == sl::Boolean::eTrue) ? 1 : 0;
    static int cam_log_n = 0;
    static bool cam_prev_ok = false;
    static uint64_t cam_calls = 0;
    ++cam_calls;
    const bool cam_ok = proj_ok;
    if (cam_log_n < 3 || cam_ok != cam_prev_ok || (cam_calls % 600ull) == 0ull) {
        ++cam_log_n;
        cam_prev_ok = cam_ok;
        char b[320];
        std::snprintf(b, sizeof(b),
                      "sl: constants cam#%llu fov=%.4f aspect=%.4f near=%.4f far=%.1f inv=%d derived=%d"
                      " ok=%d mvec=%.3f/%.3f jit=%.3f/%.3f | mv dilated=%d jittered=%d camMotion=%d"
                      " | vp=%.3f/%.3f/%.3f/%.3f | engine=%d ue=%d norecalc=%d",
                      static_cast<unsigned long long>(cam_calls),
                      static_cast<double>(fov), static_cast<double>(aspect),
                      static_cast<double>(zn), static_cast<double>(zf), inv_depth ? 1 : 0,
                      derived ? 1 : 0, cam_ok ? 1 : 0,
                      static_cast<double>(values.mvecScale.x), static_cast<double>(values.mvecScale.y),
                      static_cast<double>(values.jitterOffset.x), static_cast<double>(values.jitterOffset.y),
                      static_cast<int>(values.motionVectorsDilated),
                      static_cast<int>(values.motionVectorsJittered),
                      static_cast<int>(values.cameraMotionIncluded),
                      static_cast<double>(vp[0]), static_cast<double>(vp[5]),
                      static_cast<double>(vp[10]), static_cast<double>(vp[14]),
                      g_sl_engine, sl_engine_unreal() ? 1 : 0, s_dont_recalc ? 1 : 0);
        mgpu::fg::fg_log(b);
        {
            char bb[320];
            std::snprintf(bb, sizeof(bb),
                          "sl: camera view basis=%d reset=%d | proj p10=%.6f p14=%.3f p11=%.1f"
                          " inv=%d inf=%d | sl_cam near=%.3f far=%.1f fov=%.4f aspect=%.4f",
                          s_basis ? 1 : 0, (values.reset == sl::Boolean::eTrue) ? 1 : 0,
                          static_cast<double>(P[10]), static_cast<double>(P[14]),
                          static_cast<double>(P[11]), inv_depth ? 1 : 0, infinite ? 1 : 0,
                          static_cast<double>(values.cameraNear), static_cast<double>(values.cameraFar),
                          static_cast<double>(values.cameraFOV), static_cast<double>(values.cameraAspectRatio));
            mgpu::fg::fg_log(bb);
        }
    }
    if (proj_ok) {
        if (auto* blk = cam_block()) {
            mgpu::fg::CameraFrame cf{};
            std::memcpy(cf.view, V, sizeof(V));
            std::memcpy(g_xefg_view, V, sizeof(V));
            g_xefg_has_view = s_basis ? 1 : 0;
            std::memcpy(cf.projection, P, sizeof(P));
            cf.jitter_x = values.jitterOffset.x;
            cf.jitter_y = values.jitterOffset.y;
            // ★ 2026-12-16：这里必须写 0 —— 否则 producer `fill_camera_frame` 会用
            //   `if (cam.mvec_scale_x != 0) f.mv_scale_x = cam.mvec_scale_x` 把 g_meta 里
            //   producer 已算好的 mv_scale(3840/2160) 覆盖回相机原始 mvecScale(1.0)！
            cf.mvec_scale_x = 0.0f;
            cf.mvec_scale_y = 0.0f;
            cf.near_z = zn;
            cf.far_z = zf;
            cf.reset_history = (values.reset == sl::Boolean::eTrue) ? 1u : 0u;
            cf.valid = 1u;
            *blk = cf;
        }
    }
    slraw_note_constants(values);   // ★ v6：原始 sl::Constants 全字段快照（dump/replay 用）
}

extern "C" {

// For the NGX / upscaler lanes (dlssg_provider): convert wide depth -> R32_FLOAT and/or
// crop MV/depth to a common size, reusing the same helpers as the SL tag lane.
// Returns the resource to feed (the original if nothing to do), or nullptr on failure.
extern "C" __declspec(dllexport) void* mgpu_shim_unify_tex(
    void* cmd_raw, void* res_raw, unsigned res_state,
    unsigned sw, unsigned sh, unsigned tw, unsigned th, int is_depth) {
    auto* cl = static_cast<ID3D12GraphicsCommandList*>(cmd_raw);
    auto* res = static_cast<ID3D12Resource*>(res_raw);
    if (cl == nullptr || res == nullptr || sw == 0u || sh == 0u || tw == 0u || th == 0u ||
        tw > sw || th > sh) { return nullptr; }
    // ★ 2026-12-27（PRAGMATA 调试开关）：MGPU_NO_UNIFY=1 跳过在游戏 cmd list 上的
    //   depth->R32 / MV 裁剪转换，直接返回原资源（只用于二分崩溃）。
    if (env_on("MGPU_NO_UNIFY", false)) { return res; }
    const D3D12_RESOURCE_DESC sd = res->GetDesc();
    if (is_depth) {
        const bool wide = (sd.Format == DXGI_FORMAT_R32G8X24_TYPELESS ||
                           sd.Format == DXGI_FORMAT_D32_FLOAT_S8X24_UINT);
        const bool dp32 = (sd.Format == DXGI_FORMAT_R32_FLOAT ||
                           sd.Format == DXGI_FORMAT_R32_TYPELESS ||
                           sd.Format == DXGI_FORMAT_R32_UINT);
        if (!wide && dp32 && sw == tw && sh == th) { return res; }
        ID3D12Device* dev = nullptr;
        if (FAILED(res->GetDevice(IID_PPV_ARGS(&dev))) || dev == nullptr) { return nullptr; }
        ID3D12Resource* out = nullptr;
        if (wide || !dp32) {
            out = g_dp_convert.record(cl, dev, res, static_cast<D3D12_RESOURCE_STATES>(res_state),
                                      sw, sh, tw, th, wide);
        } else {
            out = g_dp_fix.record(cl, dev, res, static_cast<D3D12_RESOURCE_STATES>(res_state),
                                  sw, sh, tw, th, sd.Format);
        }
        dev->Release();
        return out;
    }
    if (sw == tw && sh == th) { return res; }
    ID3D12Device* dev = nullptr;
    if (FAILED(res->GetDevice(IID_PPV_ARGS(&dev))) || dev == nullptr) { return nullptr; }
    ID3D12Resource* out = g_mv_fix.record(cl, dev, res,
        static_cast<D3D12_RESOURCE_STATES>(res_state), sw, sh, tw, th, sd.Format);
    dev->Release();
    return out;
}

}  // extern "C"（以下三个是 C++ 链接的辅助，避免在 C 链接块里返回/传递 sl::Constants）

// sl::Constants 结构版本提升（OptiScaler Streamline_Inputs.cpp:63-82 / lock_frame hk_set_constants）：
//   v1 或 version=0 的游戏把 v1 前缀拷进零初始化 v2 结构，避免把 v2 尾巴
//   (minRelativeLinearDepthObjectSeparation) 当有效字段从更小的结构里读出；更新版本按我方前缀读。
static sl::Constants promote_constants(const sl::Constants& values) {
    sl::Constants c{};
    if (values.structVersion == c.structVersion) {
        c = values;
    } else if ((c.structVersion == sl::kStructVersion2 && values.structVersion == sl::kStructVersion1) ||
               values.structVersion == 0) {
        sl::BaseStructure* next = c.next;
        const size_t v1_size = sizeof(sl::Constants) - sizeof(float);
        std::memcpy(&c, &values, v1_size);
        c.structVersion = sl::kStructVersion2;
        c.next = next;
    } else {
        std::memcpy(&c, &values, sizeof(sl::Constants));
    }
    return c;
}

// 给 sl_arch_win.cpp 的 slSetConstants 钩子用（同 DLL）。frame_id = FrameToken 数值。
extern "C" void mgpu_sl_on_constants(const void* values, unsigned frame_id) {
    if (values != nullptr) {
        const sl::Constants c = promote_constants(*static_cast<const sl::Constants*>(values));
        on_constants_impl(c, frame_id);
    }
}

// 给 sl_arch_win.cpp 的 slEvaluateFeature 钩子 / 导出 slEvaluateFeature 用：
//   OptiScaler Streamline_Hooks.cpp:684-707 会把 inputs[] 里的 ResourceTag 也当 FG 输入采；
//   有些标题只走 slEvaluateFeature(inputs=ResourceTag...) 而不调 slSetTag，这里补上。
extern "C" void mgpu_sl_harvest_inputs(const void* const* inputs_raw, unsigned n, void* cmd,
                                       unsigned frame_id) {
    if (inputs_raw == nullptr || n == 0u) { return; }
    auto* inputs = reinterpret_cast<const sl::BaseStructure* const*>(inputs_raw);
    // sl::ResourceTag 没有默认构造（BaseStructure 的默认 ctor 被 delete），不能直接开数组，
    // 用对齐缓冲 + 拷贝构造。最多取 16 个 tag，够用且避免大对象栈开销。
    alignas(sl::ResourceTag) unsigned char storage[sizeof(sl::ResourceTag) * 16u];
    sl::ResourceTag* tmp = reinterpret_cast<sl::ResourceTag*>(storage);
    uint32_t cnt = 0u;
    for (uint32_t i = 0; i < n && cnt < 16u; ++i) {
        if (inputs[i] == nullptr) { continue; }
        if (inputs[i]->structType == sl::ResourceTag::s_structType) {
            new (tmp + cnt) sl::ResourceTag(*reinterpret_cast<const sl::ResourceTag*>(inputs[i]));
            ++cnt;
        }
    }
    if (cnt != 0u) {
        lane_capture(tmp, cnt, static_cast<sl::CommandBuffer*>(cmd), frame_id);
    }
}

// PCL 帧边界（OptiScaler Streamline_Hooks.cpp:1870-1948 hkslPCLSetMarker +
// lock_frame hk_pcl_marker）：ePresentStart 关闭本帧的 staged tag。
//   · slSetTagForFrame 路径：帧号变化时 lane_capture 已负责重置，这里只记录/日志。
//   · 旧 slSetTag（无帧号）路径：ePresentStart 是唯一的帧边界 ⇒ 清掉未发布的半帧
//     （尤其 PBZ 只 stage tag、不调 Evaluate 的情况），避免旧 MV/depth 跨帧配新 jitter。
// ★ Step 0（docs/rewrite/70）：SL PCL / Reflex marker 名称（数值见 sl_pcl.h:60-80）。
const char* pcl_marker_name(int m) {
    switch (m) {
    case 0:  return "SimulationStart";
    case 1:  return "SimulationEnd";
    case 2:  return "RenderSubmitStart";
    case 3:  return "RenderSubmitEnd";
    case 4:  return "PresentStart";
    case 5:  return "PresentEnd";
    case 7:  return "TriggerFlash";
    case 8:  return "PCLatencyPing";
    case 9:  return "OutOfBandRenderSubmitStart";
    case 10: return "OutOfBandRenderSubmitEnd";
    case 11: return "OutOfBandPresentStart";
    case 12: return "OutOfBandPresentEnd";
    case 13: return "ControllerInputSample";
    case 14: return "DeltaTCalculation";
    case 17: return "CameraConstructed";
    default: return "Other";
    }
}

void on_pcl_marker_impl(int marker, unsigned frame_id) {
    // ★ Step 0（docs/rewrite/70）：PCL/Reflex marker 时间线（env MGPU_PCL_TRACE / 绝对路径；默认关）。
    //   独立于下面的 staged-frame 逻辑，只记录、不改行为。
    {
        static const bool pcl_trace_ini = []() {
            (void)mgpu::shimini::buffer();   // ini 里的 MGPU_PCL_TRACE 也要生效
            return true;
        }();
        (void)pcl_trace_ini;
        mgpu::trace::TraceSink& tr = mgpu::trace::prod_pcl_trace();
        if (tr.on()) {
            tr.Row("%llu,%d,%s,%u,%lu",
                   static_cast<unsigned long long>(mgpu::qpc::us_now()), marker,
                   pcl_marker_name(marker), frame_id,
                   static_cast<unsigned long>(GetCurrentThreadId()));
        }
    }
    if (marker == static_cast<int>(sl::PCLMarker::ePresentStart)) {
        // OptiScaler 的 evaluateState（Streamline_Inputs.cpp:267-297）：帧计数连续重复 >10 次
        // 视为停帧。跨进程消费端停 FG 由 consumer 的 fg gate/1X 管，这里只做检测+告警。
        static unsigned s_last_tok = 0u;
        static unsigned s_repeat = 0u;
        if (frame_id != 0u && frame_id == s_last_tok) {
            if (++s_repeat == 11u) {
                char sb[160];
                std::snprintf(sb, sizeof(sb),
                              "sl: PCL present token %u repeated >10 frames (game stalled / no new frames?)",
                              frame_id);
                mgpu::fg::fg_log(sb);
            }
        } else {
            s_last_tok = frame_id;
            s_repeat = 0u;
        }
        if (g_stage.frame_id == 0u && (g_stage.mv != nullptr || g_stage.depth != nullptr)) {
            stage_reset();
        }
        static unsigned told = 0;
        if (++told <= 8u) {
            char b[128];
            std::snprintf(b, sizeof(b), "sl: PCL present frame=%u", frame_id);
            mgpu::fg::fg_log(b);
        }
    }
}

using pfn_sl_pcl_marker = sl::Result (*)(sl::PCLMarker, const sl::FrameToken&);
static pfn_sl_pcl_marker g_real_pcl_marker = nullptr;
static sl::Result slPCLSetMarker_thunk(sl::PCLMarker marker, const sl::FrameToken& frame) {
    on_pcl_marker_impl(static_cast<int>(marker), static_cast<unsigned>(frame));
    return (g_real_pcl_marker != nullptr) ? g_real_pcl_marker(marker, frame) : sl::Result::eOk;
}
// Reflex 插件的 slReflexSetMarker 与 slPCLSetMarker 同签名（OptiScaler 把两者都接到 PCL 帧边界）。
static pfn_sl_pcl_marker g_real_reflex_marker = nullptr;
static sl::Result slReflexSetMarker_thunk(sl::PCLMarker marker, const sl::FrameToken& frame) {
    on_pcl_marker_impl(static_cast<int>(marker), static_cast<unsigned>(frame));
    return (g_real_reflex_marker != nullptr) ? g_real_reflex_marker(marker, frame) : sl::Result::eOk;
}

extern "C" {

// 给 sl_arch_win.cpp 的 PCL 钩子用（它自己转发真实函数）。
extern "C" void mgpu_sl_on_pcl_marker(int marker, unsigned frame_id) {
    on_pcl_marker_impl(marker, frame_id);
}

// 给 sl_arch_win.cpp 的 slInit 钩子 / 导出 slInit 用：记录 sl::Preferences::engine
// （OptiScaler Streamline_Hooks.cpp:203-207 的 ground truth；MGPU_FORCE_UNREAL=1 可强开）。
extern "C" void mgpu_sl_on_engine_type(int engine) {
    g_sl_engine = engine;
    slraw_note_engine(engine);
    bool unreal = (engine == static_cast<int>(sl::EngineType::eUnreal));
    if (mgpu::shimini::cfg_flag("MGPU_FORCE_UNREAL", 0) != 0) { unreal = true; }
    const bool changed = (unreal != g_sl_engine_unreal);
    g_sl_engine_unreal = unreal;
    static bool told = false;
    if (!told || changed) {
        told = true;
        char b[160];
        std::snprintf(b, sizeof(b), "sl: engine type=%d (0=custom 1=unreal 2=unity) -> unreal=%d",
                      g_sl_engine, g_sl_engine_unreal ? 1 : 0);
        mgpu::fg::fg_log(b);
    }
}

// 给 sl_arch_win.cpp 的 interposer 钩子用（同 DLL）。
// ★ 2026-12-15：给 dlssg_provider（NGX DLSSG lane）取当前 SL 常数（jitter / mvecScale）。
//   2077 同时走 SL tag lane 和 NGX DLSS-G lane 发布两套记录；NGX lane 原来没有 mv_scale
//   ⇒ 写进槽的是 1.0，消费者按 marker 配对有时拿到它 ⇒ XeFG motionVectorScale 错。
extern "C" uint32_t mgpu_sl_flags_get() { return g_sl_flags; }

extern "C" void mgpu_sl_constants_get(float* jx, float* jy, float* msx, float* msy) {
    if (jx)  { *jx = g_jit_x; }
    if (jy)  { *jy = g_jit_y; }
    if (msx) { *msx = g_mvs_x; }
    if (msy) { *msy = g_mvs_y; }
}

extern "C" void mgpu_sl_lane_capture(const void* tags, unsigned n, void* cmd, unsigned frame_id) {
    lane_capture(static_cast<const sl::ResourceTag*>(tags), n,
                 static_cast<sl::CommandBuffer*>(cmd), frame_id);
}

SL_API sl::Result slInit(const sl::Preferences& p, uint64_t v) {
    mgpu_sl_on_engine_type(static_cast<int>(p.engine));
    // ★ 2026-12-10（对齐 lock_frame 的 FgInput=DLSSG）：**剥掉 DLSS-G 插件**。
    //   Streamline 的 tag 才是我们要的 FG 输入（velocity/depth/HUDless），插件本身
    //   只做两件我们不想要的事：调我们的 NGX provider、并插入它自己的第二次 Present
    //   （= 游戏侧 2x 重复帧，实测 publish 66/s 而游戏只能渲染 30-45Hz）。
    //   剥掉之后：游戏侧只 present 一次，FG 输入由下面的 tag lane 提供。
    //   `MGPU_STRIP_DLSSG=0` 回退旧行为（插件加载 + NGX 车道）。
    if (strip_dlssg() && p.featuresToLoad != nullptr) {
        sl::Feature feats[16]{};
        uint32_t n = 0;
        for (uint32_t i = 0; i < p.numFeaturesToLoad && i < 16u; ++i) {
            if (p.featuresToLoad[i] == sl::kFeatureDLSS_G) { continue; }
            feats[n++] = p.featuresToLoad[i];
        }
        sl::Preferences local = p;
        local.featuresToLoad    = feats;
        local.numFeaturesToLoad = n;
        mgpu::fg::fg_log("sl: slInit - DLSS-G plugin STRIPPED (FG inputs come from the SL tag lane)");
        auto f = fn<PFun_slInit*>("slInit");
        return f ? f(local, v) : fail();
    }
    auto f = fn<PFun_slInit*>("slInit"); return f ? f(p, v) : fail();
}
SL_API sl::Result slShutdown() {
    auto f = fn<PFun_slShutdown*>("slShutdown"); return f ? f() : fail();
}
SL_API sl::Result slIsFeatureSupported(sl::Feature feature, const sl::AdapterInfo& info) {
    auto f = fn<PFun_slIsFeatureSupported*>("slIsFeatureSupported"); return f ? f(feature, info) : fail();
}
SL_API sl::Result slIsFeatureLoaded(sl::Feature feature, bool& loaded) {
    auto f = fn<PFun_slIsFeatureLoaded*>("slIsFeatureLoaded"); return f ? f(feature, loaded) : fail();
}
SL_API sl::Result slSetFeatureLoaded(sl::Feature feature, bool loaded) {
    auto f = fn<PFun_slSetFeatureLoaded*>("slSetFeatureLoaded"); return f ? f(feature, loaded) : fail();
}
SL_API sl::Result slSetTagForFrame(const sl::FrameToken& frame, const sl::ViewportHandle& vp,
                                   const sl::ResourceTag* tags, uint32_t n, sl::CommandBuffer* cmd) {
    lane_capture(tags, n, cmd, static_cast<uint32_t>(frame));   // 先采集（不影响转发）
    auto f = fn<PFun_slSetTagForFrame*>("slSetTagForFrame"); return f ? f(frame, vp, tags, n, cmd) : fail();
}
SL_API sl::Result slSetTag(const sl::ViewportHandle& vp, const sl::ResourceTag* tags, uint32_t n,
                           sl::CommandBuffer* cmd) {
    lane_capture(tags, n, cmd, 0u);                   // 先采集（不影响转发）
    auto f = fn<PFun_slSetTag*>("slSetTag"); return f ? f(vp, tags, n, cmd) : fail();
}
// 常数块落地：jitter / mvecScale / 相机块（view 分解）。
//   ★ 必须由**真 interposer** 的 slSetConstants 钩子调用 —— 否则游戏调用的是真
//   interposer，我们这两个入口永远不执行（camera/jitter 全 0 的根因）。
SL_API sl::Result slSetConstants(const sl::Constants& values, const sl::FrameToken& frame,
                                 const sl::ViewportHandle& vp) {
    // 结构版本提升（OptiScaler Streamline_Inputs.cpp:63-82）：v1/0 结构不读 v2 尾巴。
    const sl::Constants c = promote_constants(values);
    on_constants_impl(c, static_cast<unsigned>(frame));
    static bool flags_logged = false;
    if (!flags_logged) {
        flags_logged = true;
        char b[224];
        std::snprintf(b, sizeof(b),
                      "sl: constants flags dilated=%d jittered=%d depthInv=%d camMotion=%d"
                      " (-1 = 游戏未声明；见 sl_consts.h:233,235)",
                      static_cast<int>(c.motionVectorsDilated),
                      static_cast<int>(c.motionVectorsJittered),
                      static_cast<int>(c.depthInverted),
                      static_cast<int>(c.cameraMotionIncluded));
        mgpu::fg::fg_log(b);
    }
    if (auto* s = mgpu::fg::sl_get_constants_sink())
        s->on_constants(mgpu::fg::make_camera_constants(c));
    // 相机块已由 on_constants_impl（内部按引擎类型选矩阵反推 / sl 字段 + UE 远平面规则）写入；
    // 这里不要再写一遍 camera_from_vp —— UE 的 cameraViewToClip 不是可用投影，会把正确值覆盖坏。
    auto f = fn<PFun_slSetConstants*>("slSetConstants"); return f ? f(values, frame, vp) : fail();
}
// 剥掉 DLSS-G 插件后，下面四个必须由我们回答（OptiScaler Streamline_Hooks.cpp:371-407, 710-726；
// lock_frame hk_requirements/hk_version）：否则真 interposer 对“未加载的 DLSS_G”返回错误，
// 游戏菜单/引擎会判定 FG 不可用。
SL_API sl::Result slGetFeatureRequirements(sl::Feature feature, sl::FeatureRequirements& req) {
    if (feature == sl::kFeatureDLSS_G) { return sl::Result::eOk; }
    auto f = fn<PFun_slGetFeatureRequirements*>("slGetFeatureRequirements"); return f ? f(feature, req) : fail();
}
SL_API sl::Result slGetFeatureVersion(sl::Feature feature, sl::FeatureVersion& ver) {
    if (feature == sl::kFeatureDLSS_G) {
        ver.versionSL  = { 2, 11, 1 };
        ver.versionNGX = { 4, 2, 0 };
        return sl::Result::eOk;
    }
    auto f = fn<PFun_slGetFeatureVersion*>("slGetFeatureVersion"); return f ? f(feature, ver) : fail();
}
SL_API sl::Result slAllocateResources(sl::CommandBuffer* cmd, sl::Feature feature, const sl::ViewportHandle& vp) {
    if (feature == sl::kFeatureDLSS_G) { return sl::Result::eOk; }
    auto f = fn<PFun_slAllocateResources*>("slAllocateResources"); return f ? f(cmd, feature, vp) : fail();
}
SL_API sl::Result slFreeResources(sl::Feature feature, const sl::ViewportHandle& vp) {
    if (feature == sl::kFeatureDLSS_G) { return sl::Result::eOk; }
    auto f = fn<PFun_slFreeResources*>("slFreeResources"); return f ? f(feature, vp) : fail();
}
SL_API sl::Result slEvaluateFeature(sl::Feature feature, const sl::FrameToken& frame,
                                    const sl::BaseStructure** inputs, uint32_t n, sl::CommandBuffer* cmd) {
    // OptiScaler Streamline_Hooks.cpp:684-707：DLSS-G 输入也会通过 EvaluateFeature(inputs) 传 ResourceTag。
    if (feature == sl::kFeatureDLSS_G && inputs != nullptr && n > 0u) {
        mgpu_sl_harvest_inputs(reinterpret_cast<const void* const*>(inputs), n, cmd,
                               static_cast<uint32_t>(frame));
    }
    auto f = fn<PFun_slEvaluateFeature*>("slEvaluateFeature"); return f ? f(feature, frame, inputs, n, cmd) : fail();
}
SL_API sl::Result slUpgradeInterface(void** baseInterface) {
    auto f = fn<PFun_slUpgradeInterface*>("slUpgradeInterface");
    void* before = (baseInterface != nullptr) ? *baseInterface : nullptr;
    const sl::Result rc = f ? f(baseInterface) : fail();
    static int n = 0;
    if (n < 8) {
        ++n;
        char b[192];
        std::snprintf(b, sizeof(b), "sl: slUpgradeInterface %p -> %p rc=%d", before,
                      (baseInterface != nullptr) ? *baseInterface : nullptr, static_cast<int>(rc));
        mgpu::fg::fg_log(b);
    }
    return rc;
}
SL_API sl::Result slGetNativeInterface(void* proxy, void** base) {
    auto f = fn<PFun_slGetNativeInterface*>("slGetNativeInterface");
    const sl::Result rc = f ? f(proxy, base) : fail();
    static int n = 0;
    if (n < 8) {
        ++n;
        char b[192];
        std::snprintf(b, sizeof(b), "sl: slGetNativeInterface %p -> %p rc=%d", proxy,
                      (base != nullptr) ? *base : nullptr, static_cast<int>(rc));
        mgpu::fg::fg_log(b);
    }
    return rc;
}
SL_API sl::Result slGetFeatureFunction(sl::Feature feature, const char* name, void*& function) {
    auto f = fn<PFun_slGetFeatureFunction*>("slGetFeatureFunction");
    if (f == nullptr) { return fail(); }
    const sl::Result rc = f(feature, name, function);
    if (rc == sl::Result::eOk && feature == sl::kFeatureDLSS_G && name != nullptr &&
        std::strcmp(name, "slDLSSGSetOptions") == 0) {
        g_real_dlssg_set = reinterpret_cast<PFun_slDLSSGSetOptions*>(function);
        function = reinterpret_cast<void*>(&slDLSSGSetOptions_thunk);
    }
    // PCL 帧边界（OptiScaler hkslPCLSetMarker / lock_frame hk_get_func）：PBZ 通过
    // slGetFeatureFunction(feature=PCL, "slPCLSetMarker") 取函数指针。
    if (rc == sl::Result::eOk && feature == sl::kFeaturePCL && name != nullptr &&
        std::strcmp(name, "slPCLSetMarker") == 0 && function != nullptr) {
        g_real_pcl_marker = reinterpret_cast<pfn_sl_pcl_marker>(function);
        function = reinterpret_cast<void*>(&slPCLSetMarker_thunk);
    }
    // 有些游戏用 Reflex 插件的 slReflexSetMarker（OptiScaler Streamline_Hooks.cpp:1856-1868）。
    if (rc == sl::Result::eOk && feature == sl::kFeatureReflex && name != nullptr &&
        std::strcmp(name, "slReflexSetMarker") == 0 && function != nullptr) {
        g_real_reflex_marker = reinterpret_cast<pfn_sl_pcl_marker>(function);
        function = reinterpret_cast<void*>(&slReflexSetMarker_thunk);
    }
    return rc;
}
SL_API sl::Result slGetNewFrameToken(sl::FrameToken*& token, const uint32_t* frameIndex) {
    auto f = fn<PFun_slGetNewFrameToken*>("slGetNewFrameToken"); return f ? f(token, frameIndex) : fail();
}
SL_API sl::Result slSetD3DDevice(void* d3dDevice) {
    auto f = fn<PFun_slSetD3DDevice*>("slSetD3DDevice");
    const sl::Result rc = f ? f(d3dDevice) : fail();
    static int n = 0;
    if (n < 4) {
        ++n;
        char b[160];
        std::snprintf(b, sizeof(b), "sl: slSetD3DDevice dev=%p rc=%d", d3dDevice, static_cast<int>(rc));
        mgpu::fg::fg_log(b);
    }
    return rc;
}

}  // extern "C"

// 2026-12-25: producer-side XeFG backend feed (see include/mgpu/shim/sl_xefg_bridge.h).
extern "C" int mgpu_sl_xefg_fg_on(void) { return g_last_enabled ? 1 : 0; }

extern "C" bool mgpu_sl_xefg_tag(MgpuSlXefgTag* out) {
    if (out == nullptr || !g_xefg_tag_valid) { return false; }
    *out = g_xefg_tag;
    return true;
}

#endif  // _WIN32