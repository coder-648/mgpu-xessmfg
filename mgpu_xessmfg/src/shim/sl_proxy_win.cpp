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
#ifdef _WIN32
#include <windows.h>
#include <d3d12.h>
#include <cstring>
#include "mgpu/shim/sl_constants_sink.h"
#include "mgpu/proto/camera.h"
#include "mgpu/proto/camera_build.h"
#include "mgpu/runtime/fg_api.h"
#include "mgpu/fg/hudless_snapshot_win.h"   // HUDless 稳定化（照 lock_frame 已验证实现）
#include <cstdio>
#include <cstdlib>

// producer_loader_win.cpp（同 DLL，P2-7 门控）。
extern "C" void mgpu_producer_set_game_fg(int enabled);
// dlssg_provider_win.cpp（同 DLL）：SL tag lane 的发布入口。
extern "C" void mgpu_sl_fg_publish(void* cmd, void* colour, void* hudless, void* depth,
                                   void* mvs, unsigned w, unsigned h, float jx, float jy,
                                   float msx, float msy);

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
    const char* e = std::getenv(n);
    if (e == nullptr || e[0] == '\0') { return dflt; }
    return e[0] != '0';
}
bool sltag_lane()          { static const bool v = env_on("MGPU_SL_TAG_LANE", true);  return v; }
bool strip_dlssg()         { static const bool v = env_on("MGPU_STRIP_DLSSG", true); return v; }
bool quirk_need_hudless()  { static const bool v = env_on("MGPU_SL_REQUIRE_HUDLESS", false); return v; }
bool quirk_skip_eval_tags(){ static const bool v = env_on("MGPU_SL_IGNORE_EVAL_TAGS", false); return v; }

struct SlStage {
    void*    mv = nullptr;       void* depth = nullptr;
    void*    colour = nullptr;   // ScalingOutputColor：含 UI 的最终帧
    void*    hudless = nullptr;  // HUDLessColor：干净场景（与 colour 配对算 ui-patch）
    uint32_t mw = 0, mh = 0, dw = 0, dh = 0, cw = 0, ch = 0, uw = 0, uh = 0;
    void*    cmd = nullptr;
    bool     from_eval_tag = false;   // 只由 eValidUntilEvaluate 的 tag 组成
};
SlStage g_stage{};
float   g_jit_x = 0.0f, g_jit_y = 0.0f;   // 来自 slSetConstants
float   g_mvs_x = 1.0f, g_mvs_y = 1.0f;   // sl::Constants::mvecScale（归一化系数）
unsigned long long g_pub = 0, g_tags = 0, g_mm = 0, g_nocol = 0;
// HUDless 诊断/稳定化（13 §13.8，照 lock_frame）：onlyValidNow 的 HUDLessColor 必须
// 在 tag 自己的 list 上快照，否则到 present 已经被复用（黑帧/尺寸不符）。
unsigned long long g_hud_seen = 0, g_hud_pub = 0, g_hud_snap_ok = 0;
mgpu::fg::HudlessSnapshot g_hud_snap;
ID3D12Resource*  g_hud_stable = nullptr;
ULONGLONG        g_hud_stable_ms = 0;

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
                  " hud=%llu/%llu snap=%llu",
                  (g_pub * 1000ull) / (now - t0), (g_tags * 1000ull) / (now - t0), g_mm, g_nocol,
                  (g_hud_seen * 1000ull) / (now - t0), (g_hud_pub * 1000ull) / (now - t0),
                  (g_hud_snap_ok * 1000ull) / (now - t0));
    mgpu::fg::fg_log(b);
    g_pub = g_tags = 0ull; g_hud_seen = g_hud_pub = g_hud_snap_ok = 0ull; t0 = now;
}

void lane_publish_if_ready() {
    lane_diag();
    if (g_stage.mv == nullptr || g_stage.depth == nullptr) { return; }
    if (g_stage.mw == 0u || g_stage.mh == 0u) { stage_reset(); return; }
    // MV/depth 同尺寸契约（XeFG 要求同一张网格）；不一致就不喂，保持 1X 并计数。
    if (g_stage.mw != g_stage.dw || g_stage.mh != g_stage.dh) {
        ++g_mm;
        stage_reset();
        return;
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
    mgpu_sl_fg_publish(g_stage.cmd, g_stage.colour, hud,
                       g_stage.depth, g_stage.mv,
                       g_stage.mw, g_stage.mh, g_jit_x, g_jit_y,
                       g_mvs_x * static_cast<float>(g_stage.mw),
                       g_mvs_y * static_cast<float>(g_stage.mh));
    ++g_pub;
    stage_reset();
}

void lane_capture(const sl::ResourceTag* tags, uint32_t n, sl::CommandBuffer* cmd) {
    if (!sltag_lane() || tags == nullptr || n == 0u) { return; }
    for (uint32_t i = 0; i < n; ++i) {
        const sl::ResourceTag& t = tags[i];
        if (t.resource == nullptr || t.resource->native == nullptr) { continue; }
        // IgnoreValidUntilEvaluateForFG（007）：eValidUntilEvaluate 的 tag 不进 FG stage。
        if (quirk_skip_eval_tags() && t.lifecycle == sl::ResourceLifecycle::eValidUntilEvaluate) {
            continue;
        }
        ++g_tags;
        switch (t.type) {
        case sl::kBufferTypeMotionVectors:
            g_stage.mv = t.resource->native;
            tex_size(g_stage.mv, g_stage.mw, g_stage.mh);
            break;
        case sl::kBufferTypeDepth:
            g_stage.depth = t.resource->native;
            tex_size(g_stage.depth, g_stage.dw, g_stage.dh);
            break;
        case sl::kBufferTypeHUDLessColor: {
            g_stage.hudless = t.resource->native;
            tex_size(g_stage.hudless, g_stage.uw, g_stage.uh);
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
                        g_stage.uw = out_w;
                        g_stage.uh = out_h;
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
        case sl::kBufferTypeScalingOutputColor:
            // 含 UI 的最终帧 -> ui_synth 的 P；HUDless 是它的 Hs，两者必须分开保留。
            g_stage.colour = t.resource->native;
            tex_size(g_stage.colour, g_stage.cw, g_stage.ch);
            break;
        default: break;
        }
    }
    if (cmd != nullptr) { g_stage.cmd = cmd; }
    lane_publish_if_ready();
}


// ---- fake SL player（MGPU_FAKE_SL_PLAYER，默认 1）----------------------------
//   剥掉 sl.dlss_g 插件后，游戏仍会问 DLSS-G 的状态（菜单/SetOptions）。必须由我们
//   应答，否则游戏判定“FG 不可用”→ 不再 tag → 我们失去输入。
//   对齐 lock_frame 的 FakeSlDlssg（proxy_streamline.cpp:872-909 dummy 实现）。
bool fake_sl_player() { static const bool v = env_on("MGPU_FAKE_SL_PLAYER", true); return v; }

sl::Result fake_set_options(const sl::ViewportHandle& vp, const sl::DLSSGOptions& opt) {
    (void)vp;
    // 仍然把“游戏想要 FG 开/关”广播给 producer（DfSync.fg_enabled）。
    mgpu_producer_set_game_fg((opt.mode == sl::DLSSGMode::eOff) ? 0 : 1);
    static bool told = false;
    if (!told) { told = true; mgpu::fg::fg_log("sl: fake DLSS-G player (SetOptions answered by us)"); }
    return sl::Result::eOk;
}

sl::Result fake_get_state(const sl::ViewportHandle& vp, sl::DLSSGState& st,
                          const sl::DLSSGOptions* opt) {
    (void)vp; (void)opt;
    st = sl::DLSSGState{};
    st.numFramesToGenerateMax = 1;   // 2x 上限；输入速率保持原生，真正的插帧在消费端
    return sl::Result::eOk;
}

// 给 sl_arch_win.cpp 的 interposer 钩子用：名字 -> 我们的实现（不是就返回 nullptr）。
extern "C" void* mgpu_sl_dummy_feature_fn(const char* name) {
    if (name == nullptr || !fake_sl_player()) { return nullptr; }
    if (std::strcmp(name, "slDLSSGSetOptions") == 0) { return reinterpret_cast<void*>(&fake_set_options); }
    if (std::strcmp(name, "slDLSSGGetState") == 0) { return reinterpret_cast<void*>(&fake_get_state); }
    return nullptr;
}

}  // namespace

void on_constants_impl(const sl::Constants& values) {
    g_jit_x = values.jitterOffset.x;
    g_jit_y = values.jitterOffset.y;
    g_mvs_x = values.mvecScale.x;
    g_mvs_y = values.mvecScale.y;
}

extern "C" {

// 给 sl_arch_win.cpp 的 slSetConstants 钩子用（同 DLL）。
extern "C" void mgpu_sl_on_constants(const void* values) {
    if (values != nullptr) { on_constants_impl(*static_cast<const sl::Constants*>(values)); }
}

// 给 sl_arch_win.cpp 的 interposer 钩子用（同 DLL）。
extern "C" void mgpu_sl_lane_capture(const void* tags, unsigned n, void* cmd) {
    lane_capture(static_cast<const sl::ResourceTag*>(tags), n,
                 static_cast<sl::CommandBuffer*>(cmd));
}

SL_API sl::Result slInit(const sl::Preferences& p, uint64_t v) {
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
    lane_capture(tags, n, cmd);                       // 先采集（不影响转发）
    auto f = fn<PFun_slSetTagForFrame*>("slSetTagForFrame"); return f ? f(frame, vp, tags, n, cmd) : fail();
}
SL_API sl::Result slSetTag(const sl::ViewportHandle& vp, const sl::ResourceTag* tags, uint32_t n,
                           sl::CommandBuffer* cmd) {
    lane_capture(tags, n, cmd);                       // 先采集（不影响转发）
    auto f = fn<PFun_slSetTag*>("slSetTag"); return f ? f(vp, tags, n, cmd) : fail();
}
// 常数块落地：jitter / mvecScale / 相机块（view 分解）。
//   ★ 必须由**真 interposer** 的 slSetConstants 钩子调用 —— 否则游戏调用的是真
//   interposer，我们这两个入口永远不执行（camera/jitter 全 0 的根因）。
SL_API sl::Result slSetConstants(const sl::Constants& values, const sl::FrameToken& frame,
                                 const sl::ViewportHandle& vp) {
    on_constants_impl(values);
    // ★ 2026-12-12：MV 到底是不是**膨胀过**的？Streamline 自己在 Constants 里回答了
    //   （`sl_consts.h:233/235`：motionVectorsDilated / motionVectorsJittered），
    //   我们原来一个都没读 ⇒ "MV 是 dilated 还是 render-res" 一直靠猜。
    //   只打印一次（0=eFalse 未 dilate / 1=eTrue 已 dilate / 负数=eInvalid 未声明），
    //   用来决定要不要开 `MGPU_MV_PICK=1`，以及 XeFG 的 JITTERED_MV 该不该置。
    static bool flags_logged = false;
    if (!flags_logged) {
        flags_logged = true;
        char b[224];
        std::snprintf(b, sizeof(b),
                      "sl: constants flags dilated=%d jittered=%d depthInv=%d camMotion=%d"
                      " (-1 = 游戏未声明；见 sl_consts.h:233,235)",
                      static_cast<int>(values.motionVectorsDilated),
                      static_cast<int>(values.motionVectorsJittered),
                      static_cast<int>(values.depthInverted),
                      static_cast<int>(values.cameraMotionIncluded));
        mgpu::fg::fg_log(b);
    }
    if (auto* s = mgpu::fg::sl_get_constants_sink())
        s->on_constants(mgpu::fg::make_camera_constants(values));
    // 分解 viewToClip -> (view, projection) 并写入跨 DLL 相机块（供 producer 填槽）。
    if (auto* blk = cam_block()) {
        const mgpu::fg::CameraFrame cf = mgpu::fg::camera_from_vp(
            reinterpret_cast<const float*>(&values.cameraViewToClip),
            values.cameraFOV, values.cameraAspectRatio, values.cameraNear, values.cameraFar,
            static_cast<bool>(values.depthInverted),
            values.jitterOffset.x, values.jitterOffset.y,
            values.mvecScale.x, values.mvecScale.y);
        *blk = cf;
    }
    auto f = fn<PFun_slSetConstants*>("slSetConstants"); return f ? f(values, frame, vp) : fail();
}
SL_API sl::Result slGetFeatureRequirements(sl::Feature feature, sl::FeatureRequirements& req) {
    auto f = fn<PFun_slGetFeatureRequirements*>("slGetFeatureRequirements"); return f ? f(feature, req) : fail();
}
SL_API sl::Result slGetFeatureVersion(sl::Feature feature, sl::FeatureVersion& ver) {
    auto f = fn<PFun_slGetFeatureVersion*>("slGetFeatureVersion"); return f ? f(feature, ver) : fail();
}
SL_API sl::Result slAllocateResources(sl::CommandBuffer* cmd, sl::Feature feature, const sl::ViewportHandle& vp) {
    auto f = fn<PFun_slAllocateResources*>("slAllocateResources"); return f ? f(cmd, feature, vp) : fail();
}
SL_API sl::Result slFreeResources(sl::Feature feature, const sl::ViewportHandle& vp) {
    auto f = fn<PFun_slFreeResources*>("slFreeResources"); return f ? f(feature, vp) : fail();
}
SL_API sl::Result slEvaluateFeature(sl::Feature feature, const sl::FrameToken& frame,
                                    const sl::BaseStructure** inputs, uint32_t n, sl::CommandBuffer* cmd) {
    auto f = fn<PFun_slEvaluateFeature*>("slEvaluateFeature"); return f ? f(feature, frame, inputs, n, cmd) : fail();
}
SL_API sl::Result slUpgradeInterface(void** baseInterface) {
    auto f = fn<PFun_slUpgradeInterface*>("slUpgradeInterface"); return f ? f(baseInterface) : fail();
}
SL_API sl::Result slGetNativeInterface(void* proxy, void** base) {
    auto f = fn<PFun_slGetNativeInterface*>("slGetNativeInterface"); return f ? f(proxy, base) : fail();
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
    return rc;
}
SL_API sl::Result slGetNewFrameToken(sl::FrameToken*& token, const uint32_t* frameIndex) {
    auto f = fn<PFun_slGetNewFrameToken*>("slGetNewFrameToken"); return f ? f(token, frameIndex) : fail();
}
SL_API sl::Result slSetD3DDevice(void* d3dDevice) {
    auto f = fn<PFun_slSetD3DDevice*>("slSetD3DDevice"); return f ? f(d3dDevice) : fail();
}

}  // extern "C"
#endif  // _WIN32
