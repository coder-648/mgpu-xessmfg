// ============================================================================
//  mgpu_xessmfg / src / shim / dlssg_provider_win.cpp   （Windows 专用，自有实现）
//
//  DLSS-G 提供者：导出 NVSDK_NGX_* 入口（游戏把 nvngx_dlssg.dll 当我们）。
//  - Init/Shutdown/GetParameters/GetCapabilityParameters：用自有 NgxParameter 存储。
//  - CreateFeature/ReleaseFeature：自管理句柄。
//  - EvaluateFeature：从参数读 Color/Depth/MotionVectors/Output/jitter/尺寸，
//    投递给 IDlssgSink（供 MV-depth 发布、marker、限帧）。**本 provider 不生成插值帧**
//    （插值由显示卡 XeSS-FG 完成）。
// ============================================================================
#include "mgpu/shim/ngx_parameter.h"
#include "mgpu/shim/dlssg_sink.h"
#include "mgpu/runtime/fg_api.h"
#include "mgpu/runtime/producer_loader.h"
#include "mgpu/runtime/fg_governor.h"   // ★ 2026-12-24（P2）：Shutdown 清 FgLink
#include "mgpu/shim/shim_ini_win.h"   // env 缺失时回退 exe 同目录 mgpu_shim.ini

#ifndef MGPU_LEGACY_MVRING
#define MGPU_LEGACY_MVRING 0
#endif

#ifdef _WIN32
#include <d3d12.h>
#include <cmath>
#include <atomic>

// sl_proxy_win.cpp（同 DLL）：当前 SL 常数（jitter / mvecScale）
extern "C" void mgpu_sl_constants_get(float*, float*, float*, float*);
extern "C" uint32_t mgpu_sl_flags_get();
// sl_proxy_win.cpp（同 DLL）：NGX/upscaler 车道用——宽深度转 R32_FLOAT + 裁到共同尺寸
extern "C" void* mgpu_shim_unify_tex(void* cmd, void* res, unsigned res_state,
                                     unsigned sw, unsigned sh, unsigned tw, unsigned th, int is_depth);
#include <nvsdk_ngx_defs.h>
#include <nvsdk_ngx_defs_dlssg.h>
#include <nvsdk_ngx_params.h>

// 补全 NVNGX 的 opaque 句柄
struct NVSDK_NGX_Handle { uint32_t magic; };

// ngx_exports_win.cpp：安装 SL 架构伪装（一次性；非 RTX 显示 FG 菜单靠它）。
extern "C" void NVSDK_CONV mgpu_shim_install_hooks_once(void);

// producer_runtime_win.cpp（旧 MvRing 路径专用）：首次 Evaluate 时建环 + sink。
extern "C" int MGPU_ProducerEnsureFromEval(void* device, uint32_t width, uint32_t height);

namespace mgpu::fg {
namespace {
ID3D12Device*  g_device = nullptr;
NgxParameter   g_caps;
NgxParameter   g_params;
IDlssgSink*    g_sink = nullptr;
constexpr uint32_t kHandleMagic = 0x4D474E47u;   // 'MGNG'

// DLSS-G 能力参数：让游戏菜单出现“帧生成”选项（否则 CP2077 会隐藏 FG）。
void seed_caps(NgxParameter& p) {
    static bool done = false;
    if (done) { return; }
    done = true;
    const unsigned int ok = static_cast<unsigned int>(NVSDK_NGX_Result_Success);
    p.Set(NVSDK_NGX_Parameter_FrameGeneration_Available, 1u);
    p.Set(NVSDK_NGX_Parameter_FrameInterpolation_Available, 1u);
    // DLSS-G 倍率上限：默认 1 = 2x（1 张插值帧）；`MGPU_FG_MULTIFRAME` 可改（0 = 试 1:1）。
    {
        const unsigned v = static_cast<unsigned>(mgpu::shimini::cfg_int("MGPU_FG_MULTIFRAME", 1));
        p.Set(NVSDK_NGX_DLSSG_Parameter_MultiFrameCountMax, v);
    }
    p.Set(NVSDK_NGX_Parameter_FrameGeneration_FeatureInitResult, ok);
    p.Set(NVSDK_NGX_Parameter_FrameInterpolation_FeatureInitResult, ok);
    p.Set(NVSDK_NGX_Parameter_FrameGeneration_NeedsUpdatedDriver, 0u);
    p.Set(NVSDK_NGX_Parameter_FrameInterpolation_NeedsUpdatedDriver, 0u);
    p.Set(NVSDK_NGX_Parameter_FrameGeneration_MinDriverVersionMajor, 0u);
    p.Set(NVSDK_NGX_Parameter_FrameGeneration_MinDriverVersionMinor, 0u);
    p.Set(NVSDK_NGX_Parameter_FrameInterpolation_MinDriverVersionMajor, 0u);
    p.Set(NVSDK_NGX_Parameter_FrameInterpolation_MinDriverVersionMinor, 0u);
}
}  // namespace
}  // namespace mgpu::fg

namespace {
// P1-2：把 DLSS-G Evaluate 的资源/参数翻译成一条 MgpuFgFrame 记录，
// 经 fg_api.h 同步投递（Track B 的订阅者 = xess_mfg_producer.dll）。
uint64_t g_present_id = 0;

void fill_stream(MgpuFgResource& r, void* res, void* cmd, uint32_t w, uint32_t h) {
    auto* resource = static_cast<ID3D12Resource*>(res);
    r.resource = res;
    r.validity = MGPU_FG_RV_ONLY_NOW;     // 标题随时可能复用，消费侧必须当场拷
    r.state = 0xFFFFFFFFu;                // unknown -> producer 按 COMMON 处理（提升语义）
    r.width = w;
    r.height = h;
    if (resource != nullptr) {
        const D3D12_RESOURCE_DESC d = resource->GetDesc();
        r.width = static_cast<uint32_t>(d.Width);
        r.height = static_cast<uint32_t>(d.Height);
        r.format = static_cast<uint32_t>(d.Format);
    }
    (void)cmd;
}

// 与旧 provider.cpp 一致：输出资源按 COMMON 进出，在游戏**打开的 list** 上拷贝。
void copy_common(ID3D12GraphicsCommandList* cl, ID3D12Resource* src, ID3D12Resource* dst) {
    if (cl == nullptr || src == nullptr || dst == nullptr || src == dst) { return; }
    // CopyResource 要求尺寸/格式完全一致。DLSS 档位切换会改资源尺寸；
    // 不一致时直接跳过（否则 D3D12 会 DEVICE_REMOVED -> 游戏崩溃）。
    const D3D12_RESOURCE_DESC sd = src->GetDesc();
    const D3D12_RESOURCE_DESC dd = dst->GetDesc();
    if (sd.Width != dd.Width || sd.Height != dd.Height || sd.Format != dd.Format) {
        static bool told = false;
        if (!told) {
            told = true;
            char b[192];
            std::snprintf(b, sizeof(b),
                          "provider: output size mismatch %llux%u fmt=%u -> %llux%u fmt=%u (skip copy)",
                          static_cast<unsigned long long>(sd.Width), sd.Height,
                          static_cast<unsigned>(sd.Format),
                          static_cast<unsigned long long>(dd.Width), dd.Height,
                          static_cast<unsigned>(dd.Format));
            mgpu::fg::fg_log(b);
        }
        return;
    }
    D3D12_RESOURCE_BARRIER b[2]{};
    b[0].Type = D3D12_RESOURCE_BARRIER_TYPE_TRANSITION;
    b[0].Transition.pResource = dst;
    b[0].Transition.StateBefore = D3D12_RESOURCE_STATE_COMMON;
    b[0].Transition.StateAfter = D3D12_RESOURCE_STATE_COPY_DEST;
    b[0].Transition.Subresource = D3D12_RESOURCE_BARRIER_ALL_SUBRESOURCES;
    b[1].Type = D3D12_RESOURCE_BARRIER_TYPE_TRANSITION;
    b[1].Transition.pResource = src;
    b[1].Transition.StateBefore = D3D12_RESOURCE_STATE_COMMON;
    b[1].Transition.StateAfter = D3D12_RESOURCE_STATE_COPY_SOURCE;
    b[1].Transition.Subresource = D3D12_RESOURCE_BARRIER_ALL_SUBRESOURCES;
    cl->ResourceBarrier(2, b);
    cl->CopyResource(dst, src);
    b[0].Transition.StateBefore = D3D12_RESOURCE_STATE_COPY_DEST;
    b[0].Transition.StateAfter = D3D12_RESOURCE_STATE_COMMON;
    b[1].Transition.StateBefore = D3D12_RESOURCE_STATE_COPY_SOURCE;
    b[1].Transition.StateAfter = D3D12_RESOURCE_STATE_COMMON;
    cl->ResourceBarrier(2, b);
}

// DLSS-G 契约：OutputReal / OutputInterpolated 由 provider 写。
// 我们是双卡方案，不在游戏进程里生成插值帧 —— 用真实帧填充（keep-alive），
// 游戏自己呈现的就是有效画面；真正的插帧由消费卡的 XeFG 完成。
void fill_fg_outputs(ID3D12GraphicsCommandList* cl, const NVSDK_NGX_Parameter* params,
                     const mgpu::fg::DlssgEvalInput& in) {
    if (cl == nullptr || params == nullptr) { return; }
    auto* src = static_cast<ID3D12Resource*>(in.color);
    if (src == nullptr) { return; }
    ID3D12Resource* real = nullptr;
    ID3D12Resource* interp = nullptr;
    (void)params->Get(NVSDK_NGX_DLSSG_Parameter_OutputReal, &real);
    (void)params->Get(NVSDK_NGX_DLSSG_Parameter_OutputInterpolated, &interp);
    char diag[192];
    std::snprintf(diag, sizeof(diag),
                  "provider: fill src=%p real=%p interp=%p %ux%u",
                  src, real, interp, in.width, in.height);
    static bool told0 = false;
    if (!told0) { told0 = true; mgpu::fg::fg_log(diag); }
    if (real != nullptr) {
        copy_common(cl, src, real);
        static bool told = false;
        if (!told) { told = true; mgpu::fg::fg_log("provider: OutputReal <- Backbuffer"); }
    }
    // WriteOutputInterp 默认 **0**（= lock_frame 的默认）：那条 keep-alive 拷贝
    //   是给“真 DLSS-G 插件以为有人产出”用的；双卡/tag lane 下只是白烧 33MB/帧。
    //   `MGPU_WRITE_OUTPUT_INTERP=1` 可恢复。
    static const bool write_interp = mgpu::shimini::cfg_int("MGPU_WRITE_OUTPUT_INTERP", 0) == 1;
    if (interp != nullptr && write_interp) {
        copy_common(cl, src, interp);
        static bool told2 = false;
        if (!told2) { told2 = true; mgpu::fg::fg_log("provider: OutputInterpolated <- Backbuffer (keep-alive)"); }
    }
}

void mgpu_publish_eval(const mgpu::fg::DlssgEvalInput& in) {
    // 一源帧一条记录（对齐 lock_frame producer.cpp:4758 "Dedup by SEQ"）：
    //   游戏在 FG 模式下对同一渲染帧会 Evaluate 两次（真实帧 + 插值帧），两次的参数块
    //   完全相同 ⇒ 按 (mv,depth,colour,jitter) + 4ms 窗口去重，否则环 head 以 2x 前进、
    //   消费端看到的“帧率”就是 fg 之后的数。
    {
        static const void* l_mv = nullptr;
        static const void* l_dp = nullptr;
        static const void* l_cb = nullptr;
        static const void* l_ui = nullptr;   // ★ 2026-12-28：带 UI 的补发不算重复
        static int l_jx = 0, l_jy = 0;
        static unsigned long long l_ms = 0ull;
        const int jx = static_cast<int>(in.jitter_x * 1000.0f);
        const int jy = static_cast<int>(in.jitter_y * 1000.0f);
        const unsigned long long now = GetTickCount64();
        if (in.motion == l_mv && in.depth == l_dp && in.color == l_cb && in.ui == l_ui &&
            jx == l_jx && jy == l_jy && (now - l_ms) <= 4ull) {
            return;                        // 同一源帧的第二次 Evaluate -> 丢弃
        }
        l_mv = in.motion; l_dp = in.depth; l_cb = in.color; l_ui = in.ui;
        l_jx = jx; l_jy = jy; l_ms = now;
    }
    MgpuFgFrame f{};
    f.size = static_cast<uint32_t>(sizeof(MgpuFgFrame));
    f.version = MGPU_FG_API_VERSION;
    f.present_id = ++g_present_id;
    f.frame_qpc_ms = static_cast<uint64_t>(GetTickCount64());
    f.cmd_list = in.command_list;
    f.device = mgpu::fg::g_device;

    fill_stream(f.stream[MGPU_FG_STREAM_MV], in.motion, in.command_list, in.width, in.height);
    fill_stream(f.stream[MGPU_FG_STREAM_DEPTH], in.depth, in.command_list, in.width, in.height);
    fill_stream(f.stream[MGPU_FG_STREAM_BACKBUFFER], in.color, in.command_list, in.width, in.height);
    fill_stream(f.stream[MGPU_FG_STREAM_OUTPUT_REAL], in.output, in.command_list, in.width, in.height);
    // HUDless：与 BACKBUFFER(含 UI) 一起喂给生产端的 ui_synth pass
    //   （shaders/ui_synth.hlsl: P vs Hs 取差 -> patch，alpha=1 标记支撑域）。
    fill_stream(f.stream[MGPU_FG_STREAM_HUDLESS], in.hudless, in.command_list, in.width, in.height);
    // ★ 2026-12-28：UI（颜色+alpha）→ 独立流（MGPU_FG_STREAM_UI_COLOR）
    fill_stream(f.stream[MGPU_FG_STREAM_UI_COLOR], in.ui, in.command_list, in.width, in.height);
    if (in.ui != nullptr && in.ui_w >= 8u && in.ui_h >= 8u) {
        f.stream[MGPU_FG_STREAM_UI_COLOR].width  = in.ui_w;
        f.stream[MGPU_FG_STREAM_UI_COLOR].height = in.ui_h;
    }
    // SL tag 的逻辑 extent（OptiScaler Streamline_Inputs.cpp:418-421）：资源 desc 可能更大/带对齐，
    // 插值 rect 与流几何要用 extent。fill_stream 用 desc 覆盖过宽高，这里改回逻辑尺寸。
    if (in.hudless != nullptr && in.hudless_w >= 8u && in.hudless_h >= 8u) {
        f.stream[MGPU_FG_STREAM_HUDLESS].width  = in.hudless_w;
        f.stream[MGPU_FG_STREAM_HUDLESS].height = in.hudless_h;
    }
    for (int i = 0; i < MGPU_FG_STREAM_COUNT; ++i) {
        if (f.stream[i].resource != nullptr) { f.stream_cmd[i] = in.command_list; }
    }

    // ★ 2026-12-19（动态尺寸）：render = MV/Depth 实际尺寸（渲染分辨率），
    //   output = 颜色/后缓冲实际尺寸（面板/输出分辨率）。DLSS 质量档下二者不同：
    //   consumer 用 render_w 把 mv_scale 归一化到输出像素。
    {
        auto res_dims = [](void* p, uint32_t& rw, uint32_t& rh) {
            rw = rh = 0u;
            auto* r = static_cast<ID3D12Resource*>(p);
            if (r == nullptr) { return; }
            const D3D12_RESOURCE_DESC d = r->GetDesc();
            rw = static_cast<uint32_t>(d.Width);
            rh = static_cast<uint32_t>(d.Height);
        };
        uint32_t mw = 0u, mh = 0u, cw = 0u, ch = 0u, ow = 0u, oh = 0u;
        res_dims(in.motion, mw, mh);
        res_dims(in.color, cw, ch);
        res_dims(in.output, ow, oh);
        f.render_w = (mw != 0u && mh != 0u) ? mw : in.width;
        f.render_h = (mw != 0u && mh != 0u) ? mh : in.height;
        f.output_w = (cw != 0u && ch != 0u) ? cw : ((ow != 0u && oh != 0u) ? ow : in.width);
        f.output_h = (cw != 0u && ch != 0u) ? ch : ((ow != 0u && oh != 0u) ? oh : in.height);
    }
    f.declared_frames = 1;
    f.generation = in.lane;   // 2026-12-20 diag: 来源 lane（record 里写入 g_meta._pad_v4）
    f.flags = MGPU_FG_FRAME_MV_ACTIVE | MGPU_FG_FRAME_CMD_OPEN | mgpu_sl_flags_get();
    f.jitter_x = in.jitter_x;
    f.jitter_y = in.jitter_y;
    // mvecScale 由常数块给出（SL lane）；NGX lane 没有就保持 1.0。
    f.mv_scale_x = in.mv_scale_x;
    f.mv_scale_y = in.mv_scale_y;

    mgpu::fg::fg_publish(f);
}

// ---------------------------------------------------------------------------
//  SL tag lane 的发布入口（2026-12-10，对齐 lock_frame 的 FgInput=DLSSG）。
//  sl_proxy_win.cpp 采集到一帧完整的 Streamline tag（velocity / depth / HUDless）
//  之后调用这里；走的是和 NGX 车道**完全相同**的发布通路（缩放/记录/环）。
// ---------------------------------------------------------------------------
// ★ 2026-12-20（DLSS-G 输入车道锚定，参照 OptiScaler `FGInput` 单选车道）:
//   OptiScaler 用配置 FGInput 一次性选定输入车道（对使用 Streamline 的游戏是
//   FGInput::DLSSG "DLSSG via Streamline"：只采 slSetTag/slSetConstants 的 tag 车道），
//   其它车道（NGX upscaler / Evaluate 参数）在代码里直接 `!= FGInput::... return;` 关掉，
//   两条车道绝不同时供同一帧的 FG 输入。
//   我们这里同样锚定：只要 SL tag 车道在供数（最近 5s 内有 publish），
//   NGX Evaluate 车道就不再 publish（只保留 fill_fg_outputs 把游戏 FG 输出写成真实帧）。
//   若 SL 车道停了 >5s（非 Streamline 游戏 / SL 失效），才回退到 NGX 车道。
static std::atomic<uint64_t> g_sl_pub_n{0};
static std::atomic<uint64_t> g_sl_last_ms{0};

// 2026-12-20: 消费者在 TransportPlan.fg_lane 里选定 FG 输入车道（0=auto 1=SL 2=NGX 3=upscaler）；
//   生产端导出 mgpu_producer_fg_lane()，同进程 shim 直接查询。
static uint32_t query_fg_lane_sel() {
    using Fn = uint32_t (*)(void);
    static Fn fn = nullptr;
    static bool tried = false;
    if (!tried) {
        tried = true;
        HMODULE m = GetModuleHandleA("xess_mfg_producer.dll");
        if (m == nullptr) { m = GetModuleHandleW(L"xess_mfg_producer.dll"); }
        if (m != nullptr) {
            fn = reinterpret_cast<Fn>(reinterpret_cast<void*>(GetProcAddress(m, "mgpu_producer_fg_lane")));
        }
    }
    return (fn != nullptr) ? fn() : 0u;
}
// 本 lane 是否允许 publish。
//   plan=1/2/3 ⇒ 只有对应 lane 允许（其它 lane 关掉，日志一次）；
//   plan=0(auto) ⇒ 旧行为：SL tag 优先（5s 内 SL 有 publish ⇒ NGX/upscaler 关）。
static bool fg_lane_allowed(uint32_t lane, const char* name) {
    const uint32_t sel = query_fg_lane_sel();
    bool allow = false;
    if (sel == 1u)      { allow = (lane == 1u); }
    else if (sel == 2u) { allow = (lane == 2u); }
    else if (sel == 3u) { allow = (lane == 3u); }
    else {
        const uint64_t sln = g_sl_pub_n.load(std::memory_order_relaxed);
        const uint64_t sll = g_sl_last_ms.load(std::memory_order_relaxed);
        const uint64_t now = static_cast<uint64_t>(GetTickCount64());
        const bool sl_anchor = (sln > 0ull) && (now < sll + 5000ull);
        allow = (lane == 1u) ? true : !sl_anchor;
    }
    if (!allow) {
        static bool told[4] = { false, false, false, false };
        if (lane < 4u && !told[lane]) {
            told[lane] = true;
            char b[160];
            std::snprintf(b, sizeof(b), "provider: FG input lane %s (%u) suppressed (plan fg_lane=%u)",
                          name, lane, sel);
            mgpu::fg::fg_log(b);
        }
    }
    return allow;
}

extern "C" __declspec(dllexport) void mgpu_sl_fg_publish(
    void* cmd, void* colour, void* hudless, void* depth, void* mvs,
    unsigned w, unsigned h, float jx, float jy, float msx, float msy,
    unsigned hud_w, unsigned hud_h, void* ui, unsigned ui_w, unsigned ui_h) {
    if (mvs == nullptr || depth == nullptr || w == 0u || h == 0u) { return; }
    if (!fg_lane_allowed(1u, "SL")) { return; }
    mgpu::fg::DlssgEvalInput in{};
    in.command_list = cmd;
    in.color        = colour;     // 含 UI 的最终帧（ScalingOutputColor）
    in.hudless      = hudless;    // 干净场景（HUDLessColor）
    in.depth        = depth;
    in.motion       = mvs;
    in.jitter_x     = jx;
    in.jitter_y     = jy;
    in.mv_scale_x   = msx;
    in.mv_scale_y   = msy;
    in.width        = w;
    in.height       = h;
    in.hudless_w    = hud_w;      // HUDless 逻辑尺寸（tag.extent）→ 插值 rect
    in.hudless_h    = hud_h;
    // ★ 2026-12-28：SL kBufferTypeUIColorAndAlpha（UI 颜色+alpha）→ 让 XeFG 走 uiMode=2（精修 UI）
    in.ui           = ui;
    in.ui_w         = ui_w;
    in.ui_h         = ui_h;
    in.lane         = 1u;   // SL tag lane
    g_sl_pub_n.fetch_add(1ull, std::memory_order_relaxed);
    g_sl_last_ms.store(static_cast<uint64_t>(GetTickCount64()), std::memory_order_relaxed);
    mgpu_publish_eval(in);
}

// 从 NVSDK 参数填充 DlssgEvalInput 并投递给 sink（EvaluateFeature 与 _C 变体共用）。
// 从 NGX 参数块抽取本帧输入（FG 与 upscaler 两条 lane 共用）。
void build_input(ID3D12GraphicsCommandList* cmd, const NVSDK_NGX_Parameter* params,
                 mgpu::fg::DlssgEvalInput& in) {
    in.command_list = cmd;
    bool mv_from_sr = false;   // true = MV 是从 SR lane（Color/Depth/MotionVectors）取的
    // 参数块可能是真核（驱动 nvngx.dll）的对象：只用虚接口读写，绝不强转成本类。
    if (const NVSDK_NGX_Parameter* p = params) {
        // DLSS-G lane 用 DLSSG.* 的名字；DLSS-SR lane 用 Color/Depth/MotionVectors。
        // 先按 FG 名字取，取不到再退回 SR 名字。返回值 = true 表示"用的是 SR 名字"。
        auto get_res = [&](const char* primary, const char* alt, void*& slot) -> bool {
            ID3D12Resource* r = nullptr;
            if (primary != nullptr && p->Get(primary, &r) == NVSDK_NGX_Result_Success && r != nullptr) {
                slot = r; return false;
            }
            r = nullptr;
            if (alt != nullptr && p->Get(alt, &r) == NVSDK_NGX_Result_Success && r != nullptr) {
                slot = r; return true;
            }
            return false;
        };
        get_res(NVSDK_NGX_DLSSG_Parameter_Backbuffer, NVSDK_NGX_Parameter_Color, in.color);
        get_res(NVSDK_NGX_DLSSG_Parameter_Depth,      NVSDK_NGX_Parameter_Depth, in.depth);
        const bool sr_lane =
            get_res(NVSDK_NGX_DLSSG_Parameter_MVecs, NVSDK_NGX_Parameter_MotionVectors, in.motion);
        mv_from_sr = sr_lane;
        {
            ID3D12Resource* r = nullptr;
            if (p->Get(NVSDK_NGX_Parameter_Output, &r) == NVSDK_NGX_Result_Success) { in.output = r; }
        }
        unsigned w = 0u, h = 0u;
        if (p->Get(NVSDK_NGX_Parameter_Width, &w) == NVSDK_NGX_Result_Success)  in.width = w;
        if (p->Get(NVSDK_NGX_Parameter_Height, &h) == NVSDK_NGX_Result_Success) in.height = h;
        float jx = 0.0f, jy = 0.0f;
        (void)p->Get(NVSDK_NGX_DLSSG_Parameter_JitterOffsetX, &jx);
        (void)p->Get(NVSDK_NGX_DLSSG_Parameter_JitterOffsetY, &jy);
        if (jx == 0.0f && jy == 0.0f) {
            (void)p->Get(NVSDK_NGX_Parameter_Jitter_Offset_X, &jx);
            (void)p->Get(NVSDK_NGX_Parameter_Jitter_Offset_Y, &jy);
        }
        float msx = 0.0f, msy = 0.0f;
        (void)p->Get(NVSDK_NGX_DLSSG_Parameter_MvecScaleX, &msx);
        (void)p->Get(NVSDK_NGX_DLSSG_Parameter_MvecScaleY, &msy);
        if (msx == 0.0f || msy == 0.0f) {
            (void)p->Get(NVSDK_NGX_Parameter_MV_Scale_X, &msx);
            (void)p->Get(NVSDK_NGX_Parameter_MV_Scale_Y, &msy);
        }
        // ★ 2026-12-15：NGX lane 原来完全不读 MvecScale/Jitter ⇒ f.mv_scale=0 → 槽里写 1.0
        //   （2077 同时走 SL tag lane + NGX lane 两套发布，消费者按 marker 有时配到后者）。
        //   fallback 到 SL 常数（同一 DLL 的 sl_proxy globals）。
        float sjx = 0.0f, sjy = 0.0f, smsx = 0.0f, smsy = 0.0f;
        mgpu_sl_constants_get(&sjx, &sjy, &smsx, &smsy);
        if (jx == 0.0f && jy == 0.0f) { jx = sjx; jy = sjy; }
        if (msx == 0.0f || msy == 0.0f) { msx = smsx; msy = smsy; }
        // 归一化 → MV 像素（与 SL lane 同规则：|mvec|<=4 时乘 MV 分辨率；为 0 当 1.0）
        float mw = 0.0f, mh = 0.0f;
        if (in.motion != nullptr) {
            const D3D12_RESOURCE_DESC md = static_cast<ID3D12Resource*>(in.motion)->GetDesc();
            mw = static_cast<float>(md.Width); mh = static_cast<float>(md.Height);
        }
        if (!(std::fabs(msx) > 1e-6f)) { msx = 1.0f; }
        if (!(std::fabs(msy) > 1e-6f)) { msy = 1.0f; }
        if (mw > 1.0f && mh > 1.0f) {
            if (std::fabs(msx) <= 4.0f) { msx *= mw; }
            if (std::fabs(msy) <= 4.0f) { msy *= mh; }
        }
        in.jitter_x = jx; in.jitter_y = jy;
        in.mv_scale_x = msx; in.mv_scale_y = msy;
    }
    if ((in.width == 0u || in.height == 0u) && in.color != nullptr) {
        const D3D12_RESOURCE_DESC d = static_cast<ID3D12Resource*>(in.color)->GetDesc();
        in.width  = static_cast<uint32_t>(d.Width);
        in.height = static_cast<uint32_t>(d.Height);
    }
    // ★ 2026-12-19（动态尺寸）：不再丢弃 render<output 的 SR-lane MV/Depth。
    //   DLSS 质量/平衡档下 MV/Depth 是**渲染分辨率**（如 2560x1440 / 2227x1253），
    //   颜色/输出仍是 4K；producer 现在按实际尺寸动态重排槽，consumer 用
    //   frame_meta.render_w 把 mv_scale 归一到输出像素（mvecScale × W/render_w）。
    //   `MGPU_DROP_SR_LANE_MV=1` 可回退旧的丢弃行为（A/B）。
    if (mv_from_sr && in.motion != nullptr && in.output != nullptr) {
        static const bool drop_old = mgpu::shimini::cfg_int("MGPU_DROP_SR_LANE_MV", 0) == 1;
        const D3D12_RESOURCE_DESC od = static_cast<ID3D12Resource*>(in.output)->GetDesc();
        const uint32_t ow = static_cast<uint32_t>(od.Width);
        const uint32_t oh = static_cast<uint32_t>(od.Height);
        if (drop_old && ow != 0u && (in.width != ow || in.height != oh)) {
            static uint32_t n = 0;
            ++n;
            if (n <= 5u || (n % 500u) == 0u) {
                char b[192];
                std::snprintf(b, sizeof(b),
                              "provider: drop SR-lane MV %ux%u != output %ux%u"
                              " (render<output, n=%u)",
                              in.width, in.height, ow, oh, n);
                mgpu::fg::fg_log(b);
            }
            in.motion = nullptr;
            in.depth  = nullptr;
        }
    }
}

// NGX / upscaler lanes: unify MV/depth to a common size and convert wide depth -> R32_FLOAT
// (reuses the SL lane helpers in sl_proxy_win.cpp). Without this the producer rejects the
// frame (unsupported depth format / size mismatch).
static void unify_eval_inputs(mgpu::fg::DlssgEvalInput& in) {
    if (in.command_list == nullptr || in.motion == nullptr || in.depth == nullptr) { return; }
    auto* mvr = static_cast<ID3D12Resource*>(in.motion);
    auto* dpr = static_cast<ID3D12Resource*>(in.depth);
    const D3D12_RESOURCE_DESC md = mvr->GetDesc();
    const D3D12_RESOURCE_DESC dd = dpr->GetDesc();
    const unsigned mw = static_cast<unsigned>(md.Width), mh = static_cast<unsigned>(md.Height);
    const unsigned dw = static_cast<unsigned>(dd.Width), dh = static_cast<unsigned>(dd.Height);
    const unsigned tw = (mw < dw) ? mw : dw;
    const unsigned th = (mh < dh) ? mh : dh;
    if (tw == 0u || th == 0u) { in.motion = nullptr; in.depth = nullptr; return; }
    void* dp = mgpu_shim_unify_tex(in.command_list, in.depth, 0xFFFFFFFFu, dw, dh, tw, th, 1);
    if (dp == nullptr) { in.motion = nullptr; in.depth = nullptr; return; }
    void* mv = mgpu_shim_unify_tex(in.command_list, in.motion, 0xFFFFFFFFu, mw, mh, tw, th, 0);
    if (mv == nullptr) { in.motion = nullptr; in.depth = nullptr; return; }
    in.depth = dp;
    in.motion = mv;
    in.width = tw;
    in.height = th;
}

void mgpu_do_eval(ID3D12GraphicsCommandList* cmd, const NVSDK_NGX_Parameter* params) {
    mgpu::fg::DlssgEvalInput in{};
    build_input(cmd, params, in);
    in.lane = 2u;   // NGX Evaluate lane
    // FG lane：先把游戏的 FG 输出写成真实帧（否则它呈现没人写过的资源 -> 黑屏/彩点）。
    fill_fg_outputs(cmd, params, in);
#if MGPU_LEGACY_MVRING
    if (mgpu::fg::g_device && in.width && in.height) {
        MGPU_ProducerEnsureFromEval(mgpu::fg::g_device, in.width, in.height);
    }
    if (mgpu::fg::g_sink) mgpu::fg::g_sink->on_dlssg_eval(in);
#else
    if (in.width != 0u && in.height != 0u) {
        // ★ 2026-12-20：按消费者 plan 的 fg_lane 选车道（auto=SL 优先 + 5s 回退）
        if (fg_lane_allowed(2u, "NGX")) {
            unify_eval_inputs(in);
            if (in.motion != nullptr && in.depth != nullptr) { mgpu_publish_eval(in); }
        }
    } else {
        static bool told = false;
        if (!told) { told = true; mgpu::fg::fg_log("provider: eval without dimensions, record skipped"); }
    }
#endif
}
}  // namespace

extern "C" {

__declspec(dllexport) NVSDK_NGX_Result NVSDK_CONV
NVSDK_NGX_D3D12_Init(unsigned long long, const wchar_t*, ID3D12Device* device,
                     const NVSDK_NGX_FeatureCommonInfo*, NVSDK_NGX_Version) {
    mgpu::fg::g_device = device;
    mgpu_shim_install_hooks_once();     // P8：架构伪装（DLSS-G 菜单）
    mgpu::fg::fg_log("provider: NGX Init");
    // P1-2：设备已就绪（不在 DllMain 里）——加载 producer 并交出 fg api 表。
    mgpu::fg::fg_set_mode(MGPU_FG_MODE_BRIDGE);
    mgpu::fg::producer_loader().ensure_loaded();
    return NVSDK_NGX_Result_Success;
}

__declspec(dllexport) NVSDK_NGX_Result NVSDK_CONV NVSDK_NGX_D3D12_Shutdown(void) {
    mgpu::fg::g_device = nullptr;
    mgpu::fg::fg_governor_shutdown();   // ★ 2026-12-24（P2）：正常关闭清 FgLink，supervisor 立即退出
    return NVSDK_NGX_Result_Success;
}

__declspec(dllexport) NVSDK_NGX_Result NVSDK_CONV
NVSDK_NGX_D3D12_Shutdown1(ID3D12Device*) {
    mgpu::fg::g_device = nullptr;
    mgpu::fg::fg_governor_shutdown();   // ★ 2026-12-24（P2）
    return NVSDK_NGX_Result_Success;
}

__declspec(dllexport) NVSDK_NGX_Result NVSDK_CONV
NVSDK_NGX_D3D12_GetParameters(NVSDK_NGX_Parameter** out) {
    if (!out) return NVSDK_NGX_Result_FAIL_InvalidParameter;
    *out = &mgpu::fg::g_params;
    return NVSDK_NGX_Result_Success;
}

__declspec(dllexport) NVSDK_NGX_Result NVSDK_CONV
NVSDK_NGX_D3D12_GetCapabilityParameters(NVSDK_NGX_Parameter** out) {
    if (!out) return NVSDK_NGX_Result_FAIL_InvalidParameter;
    mgpu::fg::seed_caps(mgpu::fg::g_caps);
    mgpu::fg::fg_log("provider: GetCapabilityParameters (FG available=1)");
    *out = &mgpu::fg::g_caps;
    return NVSDK_NGX_Result_Success;
}

__declspec(dllexport) NVSDK_NGX_Result NVSDK_CONV
NVSDK_NGX_D3D12_CreateFeature(ID3D12GraphicsCommandList*, NVSDK_NGX_Feature,
                              NVSDK_NGX_Parameter*, NVSDK_NGX_Handle** out) {
    if (!out) return NVSDK_NGX_Result_FAIL_InvalidParameter;
    auto* h = new NVSDK_NGX_Handle{};
    h->magic = mgpu::fg::kHandleMagic;
    *out = h;
    mgpu::fg::fg_log("provider: CreateFeature");
    return NVSDK_NGX_Result_Success;
}

__declspec(dllexport) NVSDK_NGX_Result NVSDK_CONV
NVSDK_NGX_D3D12_EvaluateFeature(ID3D12GraphicsCommandList* cmd, const NVSDK_NGX_Handle*,
                                const NVSDK_NGX_Parameter* params, PFN_NVSDK_NGX_ProgressCallback) {
    mgpu_do_eval(cmd, params);
    return NVSDK_NGX_Result_Success;
}

__declspec(dllexport) NVSDK_NGX_Result NVSDK_CONV
NVSDK_NGX_D3D12_EvaluateFeature_C(ID3D12GraphicsCommandList* cmd, const NVSDK_NGX_Handle*,
                                  const NVSDK_NGX_Parameter* params,
                                  PFN_NVSDK_NGX_ProgressCallback_C) {
    mgpu_do_eval(cmd, params);
    return NVSDK_NGX_Result_Success;
}

__declspec(dllexport) NVSDK_NGX_Result NVSDK_CONV
NVSDK_NGX_D3D12_ReleaseFeature(NVSDK_NGX_Handle* h) {
    delete h;
    return NVSDK_NGX_Result_Success;
}

// ---- 补充常见 NVSDK 导出，提高游戏加载/调用成功率（多为 no-op/Success）----
__declspec(dllexport) NVSDK_NGX_Result NVSDK_CONV
NVSDK_NGX_D3D12_AllocateParameters(NVSDK_NGX_Parameter** out) {
    if (!out) return NVSDK_NGX_Result_FAIL_InvalidParameter;
    *out = new mgpu::fg::NgxParameter();
    return NVSDK_NGX_Result_Success;
}

__declspec(dllexport) NVSDK_NGX_Result NVSDK_CONV
NVSDK_NGX_D3D12_DestroyParameters(NVSDK_NGX_Parameter* p) {
    delete static_cast<mgpu::fg::NgxParameter*>(p);
    return NVSDK_NGX_Result_Success;
}

__declspec(dllexport) NVSDK_NGX_Result NVSDK_CONV
NVSDK_NGX_D3D12_GetScratchBufferSize(NVSDK_NGX_Feature, const NVSDK_NGX_Parameter*, size_t* out) {
    if (out) { *out = 0u; }
    return NVSDK_NGX_Result_Success;
}

__declspec(dllexport) NVSDK_NGX_Result NVSDK_CONV
NVSDK_NGX_D3D12_GetFeatureRequirements(IDXGIAdapter*, const NVSDK_NGX_FeatureDiscoveryInfo*,
                                       NVSDK_NGX_FeatureRequirement* out_supported) {
    if (out_supported) {
        out_supported->FeatureSupported = static_cast<NVSDK_NGX_Feature_Support_Result>(0); // 0 = 支持
        out_supported->MinHWArchitecture = 0u;
        out_supported->MinOSVersion[0] = '\0';
    }
    return NVSDK_NGX_Result_Success;
}

__declspec(dllexport) NVSDK_NGX_Result NVSDK_CONV
NVSDK_NGX_D3D12_Init_Ext(unsigned long long, const wchar_t*, ID3D12Device* device,
                         NVSDK_NGX_Version, const NVSDK_NGX_Parameter*) {
    mgpu::fg::g_device = device;
    mgpu::fg::fg_set_mode(MGPU_FG_MODE_BRIDGE);
    mgpu::fg::producer_loader().ensure_loaded();
    return NVSDK_NGX_Result_Success;
}

__declspec(dllexport) NVSDK_NGX_Result NVSDK_CONV
NVSDK_NGX_D3D12_Init_with_ProjectID(const char*, NVSDK_NGX_EngineType, const char*,
                                    const wchar_t*, ID3D12Device* device,
                                    const NVSDK_NGX_FeatureCommonInfo*, NVSDK_NGX_Version) {
    mgpu::fg::g_device = device;
    mgpu::fg::fg_set_mode(MGPU_FG_MODE_BRIDGE);
    mgpu::fg::producer_loader().ensure_loaded();
    return NVSDK_NGX_Result_Success;
}

// ---- P8：upscaler lane（与旧内核一致：FG 保持关闭，从 DLSS-SR 采 MV/depth）----
extern "C" __declspec(dllexport) void mgpu_fg_set_device(void* device) {
    mgpu::fg::g_device = static_cast<ID3D12Device*>(device);
}

extern "C" __declspec(dllexport) void mgpu_fg_publish_upscaler_eval(void* cmd, const void* params) {
    if (params == nullptr) { return; }
    mgpu::fg::DlssgEvalInput in{};
    build_input(static_cast<ID3D12GraphicsCommandList*>(cmd),
                static_cast<const NVSDK_NGX_Parameter*>(params), in);
    if (in.width == 0u || in.height == 0u || in.motion == nullptr) { return; }
    // 首次拿到设备/记录时加载 producer（FG 关闭时 Init 可能不经过我们）。
    mgpu::fg::producer_loader().ensure_loaded();
    in.lane = 3u;   // upscaler lane（DLSS-SR Evaluate / NGX 参数）
    // ★ 2026-12-20：按消费者 plan 的 fg_lane 选车道（auto=SL 优先 + 5s 回退）
    if (fg_lane_allowed(3u, "upscaler")) {
        unify_eval_inputs(in);
        if (in.motion != nullptr && in.depth != nullptr) {
            mgpu_publish_eval(in);
            static int n = 0;
            if (n < 3) { ++n; mgpu::fg::fg_log("provider: upscaler-lane record published"); }
        }
    }
}

}  // extern "C"

namespace mgpu::fg {
void dlssg_set_sink(IDlssgSink* sink) { g_sink = sink; }
}  // namespace mgpu::fg
#endif  // _WIN32
