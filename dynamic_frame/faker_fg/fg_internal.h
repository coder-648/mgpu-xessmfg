// ============================================================================
//  fg_internal.h - everything fakerFG's own translation units share.
//
//  One module, three jobs, decided by the file name the game loaded us as:
//
//      dxgi.dll           proxy 1: forwarding DXGI exports + the one vtable entry
//                         that gives us the game's swap chain creation
//      nvngx_dlssg.dll    proxy 2: the DLSS-G provider the title talks to
//      nvngx_dlssg_real.dll  the title's own runtime, forwarded to in observe mode
//
//  The FG pipeline is ours end to end:
//
//      CreateFeature  -> our handle (magic), remember device
//      swap chain     -> XeFG created it, so it presents (generation on/off is ours)
//      Evaluate       -> harvest (MgpuFgFrame) + tag resources + present id
//      capture        -> MgpuFgGetApi()/acquire() reads the record and transports it
//
//  Design: docs/design/FAKER_FG.md. Provenance: the flow mirrors OptiScaler's
//  framegen/nvngx/Nvngx_FG.cpp + framegen/xefg/XeFG_Dx12.cpp (GPL-3.0).
// ============================================================================
#pragma once

#include <windows.h>
#include <d3d12.h>
#include <dxgi1_6.h>
#include <stdint.h>
#include <stdio.h>
#include <share.h>
#include <string>
#include <unordered_map>

#include "mgpu_fg_api.h"
#include "mgpu_shared.h"

// v22: src/mgpu_present_ring.h deleted (WGC pairing ring).

#include "nvsdk_ngx_defs.h"
#include "nvsdk_ngx_defs_dlssg.h"
#include "nvsdk_ngx_params.h"

namespace fakerfg {

// ---------------------------------------------------------------- config
// fakerFG.ini next to the game exe. Read once (rule 7): a mode change is a restart.
enum class FgInputSource : uint32_t
{
    NoFG = 0,
    Upscaler = 1,
    DLSSG = 2,      // Streamline slSetTag/slEvaluateFeature
    NVNGX = 3,      // NVSDK_NGX_DLSSG parameter block
    FSR = 4         // FFX 3.1 FFX FrameGenerationPrepare / legacy FSR3
};

enum class FgOutputSink : uint32_t
{
    NoFG = 0,       // no output backend
    XeFG = 1,       // local XeFG presenter
    Capture = 2     // producer/consumer only, no game-side FG
};

struct Config
{
    int     interpolated    = 1;            // generated frames per real frame (local)
    int     inject_reshade  = 1;
    int     own_swapchain   = 1;
    int     passthrough     = 0;            // 1 = never answer, never take over
    int     depth_inverted  = 1;            // reversed-Z: true for CP2077 / UE5 / RE
    int     mv_jittered     = 0;
    int     high_res_mv     = 0;
    // Full-resolution motion vectors onto the interpolation size (shaders/mv_resample.hlsl).
    // After this pass the input really is render-sized, so LowResMV is true by construction -
    // OptiScaler's gate passes for a legitimate reason and no size is faked.
    int     mv_resample      = 0;
    // Streamline's sl::Constants::mvecScale normalizes the MV texels ("scale factors used to
    // normalize motion vectors", sl_consts.h:197), so the texel -> pixel factor XeFG wants is
    // mvecScale * (MV width, MV height). OptiScaler does exactly that multiplication in
    // Sl_Inputs::CaptureConstants (Streamline_Inputs.cpp:231-238). 0 hands the raw value
    // through for a title whose mvecScale is already in pixels.
    int     mv_scale_resolution = 1;
    // OptiScaler [FrameGen] FGDepthValidNow / FGVelocityValidNow / FGHudlessValidNow:
    // the title's tag lifecycle is wrong on some titles, so force ValidNow (copy while the
    // Evaluate command list is still open) for that resource. OptiScaler's defaults: off.
    int     fg_depth_valid_now    = 0;
    int     fg_velocity_valid_now = 0;
    int     fg_hudless_valid_now  = 0;
    // v34: 0 = Auto (CP2077 quirk uses ScalingOutputColor), 1 = force ScalingOutputColor,
    //       2 = force HUDLess snapshot.
    int     hudless_source        = 0;
    // 1 = hand the title the swap chain libxess created and detour its vtable, the way
    // OptiScaler does (FGHooks::HookFGSwapchain). 0 = our own facade object.
    int     real_swapchain_object = 0;
    // 1 = answer the DLSS-G CreateFeature ourselves (our fake handle). OptiScaler never does
    // this: Nvngx_FG::D3D12_CreateFeature forwards to a real provider and answers Fail when
    // there is none (Nvngx_FG.cpp:312-344), so the title turns its own FG off and renders its
    // own frame. 0 = the same behaviour here.
    int     fake_dlssg_feature = 1;
    // v0.1.90（R87）：0 = 只做转发，FG 的回答/捕获全交给真 DLSS-G。已有的 A/B 开关
    // （README/HANDOFF 里的 `FgBackendOurs=0`），现在真的接上了。
    int     fg_backend_ours = 1;
    // v0.1.90（R87）加了"没有桥接就不回答 FG 可用"的开关；v0.1.91 起默认**改回 1**：
    //   用户的正常顺序是"先开游戏、后开桥接"，把 FG 可用性挂在桥接上不符合直觉。
    //   正确的做法是让伪装更深：游戏相信 FG 时，它的呈现仍然和没开 FG 一样（见 FgTrace）。
    //   0 = 只在桥接在跑时才回答可用（诊断/对比用）。
    int     fg_available_always = 1;
    // v0.1.91（R88）：呈现链路 trace。黑闪在"我们的钩子全部缺席"时也会出现（用户实测
    // 0.1.90 前的 D 组），所以 FG 开/关的差别一定落在链路的这几个调用上：链的 desc、
    // Present 的 (sync, flags) 分布、每秒帧数、帧间隔抖动、ResizeTarget/SetFullscreenState。
    // 两个状态各跑一遍就能 diff。开销：只在变化/每 2 s 汇总时写日志。
    int     fg_trace = 1;
    // 1 = on every DLSS-G Evaluate, copy the frame the title declared (DLSSG.Backbuffer) into
    // the contract's OutputReal, on the title's own command list. That is the provider's job
    // for a title that consumes the NGX contract, and it is what lets the title present its
    // own frame while we keep every input for our own generator.
    int     write_output_real = 0;
    // 1 = also fill OutputInterpolated with the real frame. A real DLSS-G plugin expects
    // the provider to produce something; without this it can ReleaseFeature after a few
    // hundred evaluations. For the dual-GPU path this is a keep-alive copy, not the frame
    // the consumer generates.
    int     write_output_interp = 0;
    // OptiScaler's present/evaluate shader passes (FGDrawUIOverFG / FGUIPremultipliedAlpha /
    // FGHudCutoff / fgHudlessCompare). Same names, same defaults: all off.
    int     fg_draw_ui_over_fg = 0;
    int     fg_ui_premultiplied = 1;
    int     fg_hud_cutoff      = 0;      // /10 -> DiffThreshold, like OptiScaler
    int     fg_hudless_compare = 0;
    int     ui_premultiplied = 0;           // 1 = the UI texture is already premultiplied
    // v4 experiment: run the UI synth on the HUDless tag's command list and skip the
    // full-resolution HUDless snapshot. Default off: inserting the dispatch/barriers into
    // the title's list perturbs its render queue, and the tag-time P is not always the
    // final composed frame.
    int     ui_tag_synth = 0;
    // 1 = convert the FP16 HUDless snapshot to R10 PQ (halves the snapshot + later H
    // reads). 0 = the old exact FP16 copy, for A/B.
    int     ui_snapshot_pq = 0;
    int     tag_hudless     = 0;            // tag DLSSG.HUDLess as the colour source
    // Send the backbuffer tag (which is also the only carrier of the interpolation rect in
    // this API version) in the Upscaler lane too. 1 = send, 0 = OptiScaler's
    // XeFG_Dx12.cpp:951 behaviour for that lane.
    int     tag_backbuffer  = 1;
    // 1 = tag MV/depth inside the upscaler's own Evaluate instead of at present time.
    // This is OptiScaler's actual code path (Upscaler_Inputs_Dx12: `res.cmdList = InCmdList;
    // res.validity = ValidNow;`), so it is the default. 0 keeps the old present-path tag
    // (`UntilPresent`) purely as an A/B escape hatch.
    int     tag_at_evaluate = 1;
    // Interpolation rectangle inside XeFG's own backbuffer; OptiScaler's FGRectLeft /
    // FGRectTop / FGRectWidth / FGRectHeight. 0 = whole backbuffer (the normal case).
    int     rect_left       = 0;
    int     rect_top        = 0;
    int     rect_w          = 0;
    int     rect_h          = 0;
    int     tag_ui          = 0;            // tag DLSSG.UI (+alpha) for recomposition
    // OptiScaler FGOnlyAcceptFirstHudless: keep the first HUDless tag of a frame instead
    // of letting a later one overwrite it. Off by default; set per title in the ini.
    int     hudless_first   = 0;
    // P1-B: refuse Evaluate when the staged tag/constants token differs. Title escape hatch
    // if a game legitimately tags one frame ahead of its Evaluate.
    int     strict_frame_token = 1;
    int     strip_dlssg     = 0;            // 1 = keep sl.dlss_g out (we answer it directly)
    int     fake_sl_player  = 1;            // 1 = answer slDLSSGSetOptions/GetState ourselves (OptiScaler: always)
    int     ngx_core_proxy  = 0;            // 1 = interpose nvngx.dll/_nvngx.dll (WIP: breaks DLSS-SR)
    int     arch_spoof      = 1;            // answer the Streamline arch gate (see nvapi_arch.cpp)
    // 1 = XEFG_SWAPCHAIN_DEBUG_FEATURE_TAG_INTERPOLATED_FRAMES (interpolated frames carry a
    // marker). OptiScaler's FGXeFGDebugView - the quickest way to see whether generated
    // frames are really reaching the screen.
    int     debug_view      = 0;
    int     debug_only_generated = 0;       // XEFG_SWAPCHAIN_DEBUG_FEATURE_SHOW_ONLY_INTERPOLATION
    // OptiScaler FGXeFGIgnoreInitChecks: activate XeFG even when neither low-res MV nor
    // native AA is detected.
    int     ignore_init_checks = 0;
    // UpscalerInputs::GetCameraValues, verbatim: the Upscaler lane does NOT use the
    // title's camera; it uses these (FsrCameraNear/Far = 0.1/100000, FsrVerticalFov = 60
    // degrees) unless the upscaler's block carries the FSR keys.
    float   camera_near     = 0.1f;
    float   camera_far      = 100000.0f;
    float   vertical_fov_deg = 60.0f;
    // OptiScaler [Hotfix] MotionVectorResourceBarrier / DepthResourceBarrier. 0 = their
    // default, D3D12_RESOURCE_STATE_NON_PIXEL_SHADER_RESOURCE (0x40 = 64).
    int     mv_state        = 0;
    int     depth_state     = 0;
    // The colour the upscaler writes (NVSDK_NGX_Parameter_Output) has no declared state in
    // its parameter block; 0 = hand the library UINT_MAX, i.e. "no state declared", the
    // same thing OptiScaler does for a tag that carries none.
    int     color_state     = 0;
    // XeFG cannot interpolate in exclusive fullscreen: the facade swallows the title's
    // SetFullscreenState(TRUE) (OptiScaler FGXeFGForceBorderless). Off by default like
    // theirs (Config.h:731); a title that really runs exclusive fullscreen needs it - XeFG
    // otherwise answers "Interpolation is not supported in fullscreen mode" and disables
    // generation (measured on Wuchang, docs/design/FAKER_FG_PORT.md 12).
    int     force_borderless = 0;
    // v0.1.80：ini 里**真的写了** ForceBorderless（区别于 profile 默认）。只有显式写下它，
    // capture lane（fakerFG 在本进程不生成帧）才会继续做无边框模拟；默认不再做。
    int     force_borderless_explicit = 0;
    // OptiScaler Config.h:514 `SkipFirstFrames` (NVNGX_DLSS_Dx12.cpp:933): the first N
    // upscaler evaluations are not forwarded at all. Wuchang's GameConfigs entry is 10
    // ("Skip 1 frame use of upscaler which cause crash").
    int     skip_first_frames = 0;
    // OptiScaler SimulateWaitableObject: hand out our own frame-latency semaphore instead of
    // the proxy chain's (that chain has none). Off by default, exactly like theirs.
    int     simulate_waitable = 0;
    // v0.1.88（R86）：**把撕裂式 Present 规整成“合成安全”的 Present**（默认开）。
    // 实测 CP2077（FG 开）：`Present(sync=0, flags=0x200)` = ALLOW_TEARING + 不等待 vblank。
    // 撕裂只在真全屏/独立 flip 下成立；只要 DWM 必须合成（任何窗口压在游戏上），这种提交
    // 就会被丢弃/撕裂 —— 就是“疯狂黑闪”。真 nvngx_dlssg 会接管 Present 并把它规整掉，
    // 我们的假插件不接管，所以必须自己做：撕掉 ALLOW_TEARING、sync 改成 1。
    // `ForceVsync=0` 恢复旧行为（A/B）。与 OverrideVsync 冲突时以 ForceVsync 为准。
    // v0.1.93（R90）：默认**关**。理由（真机 A/B 日志，2026-12-01）：
    //   * 原版 CP2077（我们的 DLL 全 .off）也是 `Present(sync=0, flags=0x200)`、120/s，
    //     而它**不闪**；
    //   * 我们的链带 `FRAME_LATENCY_WAITABLE_OBJECT`（flags=0x840），游戏用它做自由提交
    //     节拍；强行 sync=1 会让 Present 阻塞在 vblank 上，与游戏的 waitable 握手打架
    //     （DWM 合成时更明显）。
    //   目标模型是"x1 伪装"：游戏相信自己开着 FG，但**呈现要和没开 FG 一模一样** ——
    //   所以默认不碰 Present 参数。1 = 打开旧规整（诊断用）。
    int     force_vsync = 0;
    // OptiScaler FGPreserveSwapChain = false (Wuthering Waves / NINJA GAIDEN 4 / DoA6 /
    // Talos 2 / RDR2): a second swap chain for the same window must destroy the old XeFG
    // context and create a new one instead of ResizeBuffers-ing the old chain.
    int     recreate_swapchain = 0;
    // OptiScaler OverrideVsync = true (Dead Space): present the XeFG chain with sync interval
    // 0 even when the title asks for vsync.
    int     override_vsync = 0;
    // OptiScaler's [FrameGen] FGInput / FGOutput: ONE input lane, ONE output, chosen by
    // config - there is no automatic lane. Codes are theirs:
    //   FgInput:  NoFG (default) | Upscaler | DLSSG | NVNGX | FSR
    //   FgOutput: NoFG (default) | XeFG
    // FSR is the FFX 3.1 FrameGenerationPrepare lane; DLSSG is Streamline's tag lane;
    // NVNGX is the NVSDK_NGX_DLSSG parameter block.
    int     fg_input        = 0;            // FgInputSource
    int     fg_output       = 0;            // FgOutputSink: 0 NoFG, 1 XeFG, 2 Capture
    int     log             = 1;
    // 1 = publish nothing at all: no record snapshot, no sink call, no transport work.
    // Measurement switch for the publish/subscribe cost (docs/design/XESS_MFG_PRODUCER.md).
    int     no_publish      = 0;
};

Config& cfg();
// Derived from Passthrough + FgOutput. MgpuFgFrame.mode still travels on the API for
// producer.cpp's MGPU_FG_MODE_OFF check; it is no longer a user setting.
uint32_t api_mode();
// Capture output ownership: one native publication allows one real Present.
void xefg_native_frame();
bool xefg_should_present();
void xefg_capture_disable();

// ---------------------------------------------------------------- game quirks
// OptiScaler misc/Quirks.h + misc/GameConfigs.cpp: per-title adjustments keyed by the
// executable name and by the engine Streamline reports. Only the ones this port uses.
enum GameQuirk : unsigned
{
    Quirk_None                  = 0u,
    Quirk_ForceUnrealEngine     = 1u << 0,   // ForceUnrealEngine
    Quirk_NoFSRFGFirstSwapchain = 1u << 1,   // NoFSRFGFirstSwapchain: first chain passes through
    Quirk_ForceFGRenderSizeMVs  = 1u << 2,   // ForceFGRenderSizeMVs: activate without low-res MV
    Quirk_CyberpunkHudlessState = 1u << 3,   // CyberpunkHudlessState: PIXEL|NON_PIXEL means UAV
    // OptiScaler GameConfigs IgnoreTagsWithoutHudlessForFG (Arknights: Endfield,
    // Zenless Zone Zero): a DLSS-SR tag batch (depth+MV, no HUDless) must not overwrite
    // the DLSS-G frame's inputs. Streamline_Hooks.cpp:487-515.
    Quirk_IgnoreTagsWithoutHudless = 1u << 5,
    // OptiScaler GameConfigs IgnoreValidUntilEvaluateForFG (007 First Light): drop
    // sl::eValidUntilEvaluate tags in the FG lane. Streamline_Inputs.cpp:316-323.
    Quirk_IgnoreValidUntilEvaluate = 1u << 6,
    // The Witcher 3's velocity alpha==0 means "only the camera moved"; OptiScaler fills
    // those pixels with CM_Dx12. We only transport RG16, so the fill is not implemented yet.
    Quirk_XeFGCameraMotionFill = 1u << 7,
    // OptiScaler DLSSGFrameLatencyWaitable (KCD2): create the FG chain with
    // DXGI_SWAP_CHAIN_FLAG_FRAME_LATENCY_WAITABLE_OBJECT so the game's own waitable is
    // real and SL does not have to consume a simulated signal.
    Quirk_DLSSGFrameLatencyWaitable = 1u << 8,
};

unsigned game_quirks();
void     set_game_quirk(GameQuirk q);
bool     has_game_quirk(GameQuirk q);

// ---------------------------------------------------------------- logging
// One file: <exe>_fakerFG.log. Every subsystem writes here, so a session has a
// single timeline (the capture's log is a second one, on purpose).
void log_open();
void logf(const char* fmt, ...);
void log_flush();

// Persist the three XeFG init flags that come from the upscaler's create flags
// (OptiScaler's Config::SaveXeFG): XeFG's context is created before the upscaler
// initialises, so the values only take effect on the next init.
void cfg_save_upscaler_flags(int depth_inverted, int mv_jittered, int high_res_mv);

// crash reporting: writes exception code, faulting address and the stack frames that
// resolve to a loaded module, so a dead process says *who* died instead of only that it did.
void install_crash_log();

// ---------------------------------------------------------------- producer link
// xess_mfg_producer.dll (optional): loads on the loader thread, subscribes to the
// record, and is ticked from the Present path. Absent = no transport, no change to
// the FG chain.
void producer_link_start();
void producer_present(void* queue);
// v0.1.99：帧首标记（api v6）。老 producer 直接返回 —— 它不发布能力区间。
void producer_frame_begin(void* queue);
// v4: tag-time UI synth. Records the producer's synth on `cmd` while the HUDless tag is
// still valid; returns true when the next record can reuse it (no snapshot copy).
bool producer_ui_tag(void* cmd, void* backbuffer, uint32_t backbuffer_state,
                     void* hudless, uint32_t hudless_state);
// v5: 游戏侧 FG 门控广播。DLSS-G 关掉（菜单/加载/设置）时立刻告诉 producer，消费者
// 就能马上切 1X，而不是等“停发 200 ms”的推断。老 producer（v2-v4）没有这个入口，
// 直接跳过 —— 那时行为与 0.1.76 完全一致。
void producer_game_fg(bool enabled);

// ---------------------------------------------------------------- lifecycle
// Loader work starts on our own thread: DllMain must not LoadLibrary anything
// that can call back into us, and rules forbid hooks under the loader lock.
void start_loader_thread();

// ---------------------------------------------------------------- real runtime
// `nvngx_dlssg_real.dll` (the file we displaced). Absent is a normal state:
// then there is nothing to forward to and the provider must stand alone.
bool load_real_ngx();
void* real_ngx(const char* export_name);

// ---------------------------------------------------------------- record / API
void publish_record(const MgpuFgFrame& f);

// True from an accepted publish_record() until the next producer_present(). A second
// lane (typically the PCL ePresentStart staged fallback) must not allocate another seq
// for the same presentation: the producer keeps the first record, while the marker would
// use the second -> one guaranteed no_slot per extra call.
bool fg_record_pending();
void fg_present_done();
// Route one completed record to the selected FG output sink. Capture-only output
// returns immediately: the producer is already fed by publish_record().
void fg_output_submit(const MgpuFgFrame& f);
void clear_record();
MgpuFgFrame make_empty_record();
// ---------------------------------------------------------------- instance bridge
// The module is deployed twice (dxgi.dll and nvngx_dlssg.dll), and the loader
// creates a separate instance for each name - so the instance that took the swap
// chain is NOT the one Streamline calls CreateFeature on. The dxgi instance is
// always the primary (a D3D12 title imports dxgi at load); the DLSS-G instance
// forwards the contract to it through this table instead of keeping a second,
// useless copy of the pipeline.
struct NgxBridge
{
    uint32_t size;
    NVSDK_NGX_Result (NVSDK_CONV* create)(ID3D12GraphicsCommandList*, NVSDK_NGX_Feature,
                                          NVSDK_NGX_Parameter*, NVSDK_NGX_Handle**);
    NVSDK_NGX_Result (NVSDK_CONV* evaluate)(ID3D12GraphicsCommandList*,
                                            const NVSDK_NGX_Handle*,
                                            const NVSDK_NGX_Parameter*, void*);
    NVSDK_NGX_Result (NVSDK_CONV* release)(NVSDK_NGX_Handle*);
    NVSDK_NGX_Result (NVSDK_CONV* requirements)(IDXGIAdapter*,
                                                const NVSDK_NGX_FeatureDiscoveryInfo*,
                                                NVSDK_NGX_FeatureRequirement*);
    NVSDK_NGX_Result (NVSDK_CONV* capability)(NVSDK_NGX_Parameter**);
    NVSDK_NGX_Result (NVSDK_CONV* populate)(NVSDK_NGX_Parameter*);
};

const MgpuFgApi* api_table();          // the table MgpuFgGetApi hands out


// ---------------------------------------------------------------- XeFG backend
bool     xefg_ready();
bool     xefg_start(ID3D12Device* device, ID3D12CommandQueue* queue, IDXGIFactory2* factory,
                    HWND hwnd, const DXGI_SWAP_CHAIN_DESC1* desc,
                    const DXGI_SWAP_CHAIN_FULLSCREEN_DESC* fs, bool title_fullscreen,
                    IDXGISwapChain1** out_chain);
// The chain we already own, for the same window (OptiScaler's FGPreserveSwapChain), with
// one reference for the caller. nullptr when the window differs or nothing is owned.
IDXGISwapChain1* xefg_owned_chain(HWND hwnd, const DXGI_SWAP_CHAIN_DESC1* desc);
// FGPreserveSwapChain=false: destroy the current XeFG context/chain so the next
// CreateSwapChainForHwnd builds a fresh one. Returns false when the old context could not
// be destroyed (in which case the caller must pass the new chain through).
bool     xefg_prepare_recreate();
void     xefg_enable(bool on);
void     xefg_set_count(unsigned n);
unsigned xefg_max_interp();
uint32_t xefg_next_frame_id();
// Record the id whose tags were just accepted, so the present path can dispatch exactly
// that frame for the lanes that tag inside Evaluate (DLSSG / NVNGX / FSR). Kept separate
// from xefg_tag() because a tag that failed must not be dispatched.
void     xefg_note_submit(uint32_t present_id);
// QueryPerformanceCounter in milliseconds. WGC's SystemRelativeTime is QPC-based,
// so every producer-side frame timestamp must use this clock, not GetTickCount64.
uint64_t now_qpc_ms();
// Present-time ring: begin() snapshots the record about to be presented, commit()
// writes the entry after the real Present. The consumer uses it to pair WGC colour
// with the producer's frame_id.

// v22: present-ring prototypes removed (publication slot is the identity).
// v3 producer sidecar: record the 16x16 pre-marker tile (R10) into the scar slot
// of THIS frame's publication, on `list`. `origin_x/y` are the marker's chain-space
// coordinates (published as metadata). Returns 0 on success; non-zero is the
// producer's reason (2 = not ready / no slot, -1 = API absent).
// (producer_record_scar is gone: the marker carries only a 32-bit code)
// Tag the frame's inputs. `list` must be the command list the title handed the frame
// over on: OptiScaler's SetResource records the tags there. `upscaler_lane` says the MV
// and depth came from the upscaler (FGInput=Upscaler), which also decides whether the
// backbuffer tag is sent (Dispatch() skips it for that lane).
void     xefg_tag(ID3D12GraphicsCommandList* list, uint32_t present_id, const MgpuFgFrame& f,
                  bool upscaler_lane = false);
void     xefg_log_status();
void     xefg_frame_feedback(bool tags_complete);
// The device the chain runs on (the transport places its slots on it).
ID3D12Device* xefg_device();
// Did the last xefg_tag() actually hand XeFG a depth and a velocity? Generation must
// stay off when it did not (XeFG_Dx12::Dispatch's own gate).
bool     xefg_tags_complete();
// TagAtEvaluate: record the tags where OptiScaler records them, inside the upscaler's
// Evaluate and on the title's still-open command list.
//   EvalTag_Inputs - before the real Evaluate is forwarded (Upscaler_Inputs_Dx12
//                    UpscaleStart): MV/depth (+ backbuffer/rect), ValidNow.
//   EvalTag_Color  - after it (UpscaleEnd): the upscaler's output has been written by
//                    then, so a ValidNow colour tag copies the frame that was produced.
// Returns true when `stage` actually tagged something; the caller only sends the colour
// stage when the inputs stage returned true.
enum EvalTagStage { EvalTag_Inputs = 0, EvalTag_Color = 1 };
bool     xefg_tag_at_evaluate(void* cmd_list, int stage);

// FFX/FSR input lane (proxy_ffx.cpp): called for each loaded module and once at
// startup for modules that were already present.
void     ffx_module_loaded(HMODULE module);
void     ffx_scan_loaded_modules();
// The frame the evaluate-side tag produced (post-MvResample), for the capture record.
// False when no upscaler tag happened since the last present.
bool     xefg_last_eval_frame(MgpuFgFrame* out);
bool     xefg_wants_generation();
// v0.1.80：fakerFG 在**本进程**里是否真的生成帧（只看配置：FgOutput=XeFG 且有输入源）。
// Capture lane 只是“发布”（生成在消费卡上），所以它是 false。
bool     xefg_generates_in_process();
// v0.1.82（R80）：capture lane 的挂接入口 —— 把 Present/Resize 钩子装到**标题自己的**
// swap chain 上（不替换它）。这样 DWM/flip/HDR/VRR 的语义完全由游戏决定，而且窗口
// 重建（关光追、改画质）后可以重新挂上，FG 不会永久失效。
void     xefg_capture_attach(IDXGISwapChain* chain, ID3D12CommandQueue* queue, HWND owner,
                             ID3D12Device* device);
// The sl::Constants camera frame (right/up/forward/position), used to build the view matrix.
void     xefg_camera(const float right[3], const float up[3], const float forward[3],
                     const float position[3]);
// Streamline's sl::Preferences::engine (proxy_streamline.cpp). Used for the UE far-plane
// rule (OptiScaler XeFG_Inputs_Dx12.cpp:464-478) and for the camera-value policy.
bool     sl_engine_unreal();
void     backend_shutdown();

// ---------------------------------------------------------------- provider
// Answer the game? Only when we actually own the output path (see §9 risk 4:
// answering without a presenter is the one failure mode that shows a black
// screen, so it is not allowed).
bool provider_answers();          // capability / requirements
// v0.1.90: is the bridge (dynamic_frame.exe consumer) running? Its named event
// (mgpu_shared.h:675) is the session-liveness signal: present, it exists from the
// consumer's first millisecond to its last.
bool bridge_live();
bool provider_owns_output();      // take over CreateFeature/Evaluate
bool provider_capture_dlssg();    // DLSSG input + Capture: block native FG even without XeFG chain
// Once the title's own inputs show XeFG cannot run (Activate()'s gate), the DLSS-G contract
// stops answering: the title then composes and presents its own frame at 1X instead of
// leaving the picture to a provider that is not generating (the black-screen shape).
void provider_block_fg(const char* why);
bool provider_fg_blocked();
void nvngx_withdraw_frame_generation();   // un-patches FrameGeneration.Available on the real block
// Full-resolution MV -> interpolation size (MvResample). Records one compute dispatch on the
// title's command list and rewrites f->stream[MV] to the resampled texture. `force` bypasses
// the MvResample ini switch (used by the DLSSG lane when the title's MV/depth extents differ).
bool mv_resample_frame(ID3D12CommandList* list, MgpuFgFrame* f, bool force = false);
void mv_resample_set_device(ID3D12Device* device);
// OptiScaler's shader passes (passes.cpp).
void pass_set_device(ID3D12Device* device);
// Swap chain vtable hooks (fg_swapchain_hooks.cpp), OptiScaler's shape.
bool fg_hook_swapchain(IDXGISwapChain* chain);
// v0.1.95（R92）：capture lane 的只读安装（Present/Present1 + ResizeBuffers*），
// 只记录不改变任何呈现语义。DLSSG 输入 + capture 输出的形态用这个。
bool fg_hook_swapchain_observer(IDXGISwapChain* chain);
// v0.1.80：是否需要“无边框模拟”（拦截 SetFullscreenState / 改写 FSE 链 / 去掉
// ALLOW_MODE_SWITCH）。capture lane（fakerFG 不生成帧）默认 false；ini 里显式
// ForceBorderless=1 仍然生效。定义在 faker_fg.cpp（fg_swapchain.h 也声明了它）。
bool force_borderless();
// FGPreserveSwapChain=false: forget the old chain identity before the next
// fg_hook_swapchain() call. The old vtable hooks stay installed but pass through because
// their identity check no longer matches.
void fg_reset_swapchain_hook();

// Bridges the detours use, implemented in backend_xefg.cpp.
void xefg_before_present(bool real_present);
void xefg_present_result(long hr);
void xefg_after_resize();
bool pass_render_ui(ID3D12CommandList* list, ID3D12Resource* sc_buffer, UINT w, UINT h,
                    ID3D12Resource* ui, uint32_t ui_state);
// code = 32-bit short-snowflake marker code (payload24 | crc8<<24).
bool pass_marker(ID3D12CommandList* list, ID3D12Resource* sc_buffer,
                 UINT w, UINT h, uint32_t code);
// (pass_norm_tile is gone with the scar tile transport)
bool pass_hud_copy(ID3D12CommandList* list, ID3D12Resource* hudless, ID3D12Resource* present,
                   uint32_t hudless_state, uint32_t present_state, float threshold);
// v4: convert an FP16 scRGB HUDless snapshot to R10 PQ on the tag list. Used by
// snapshot_hudless so the UI synth reads 33 MB instead of 66 MB of H per frame.
bool pass_hudless_to_pq(ID3D12CommandList* list, ID3D12Resource* hudless,
                        uint32_t hudless_state, ID3D12Resource* out_r10,
                        UINT w, UINT h);
// The UI resource the title declared (FGDrawUIOverFG).
void xefg_set_dlssg_ui(void* resource, uint32_t state);
// The upscaler lane's real colour resource (g_sr.color), used for the marker
// sidecar; the chain buffer is not guaranteed to hold it at present time.
void xefg_set_marker_color(void* resource, uint32_t format, uint32_t state,
                           uint32_t w, uint32_t h);
// v22: hand the current chain back buffer to the record as its colour stream. The title
// renders into this buffer (OwnSwapchain=1), so it is the frame the consumer must
// interpolate - the upscaler lane deliberately carries no colour.
bool xefg_record_backbuffer(MgpuFgFrame* f);
// Record the DLSS-G backbuffer -> current chain buffer copy on the title's own command list:
// OptiScaler's HudCopy placement (Nvngx_FG::D3D12_EvaluateFeature). False when it did not
// happen, in which case the present path does it itself.
bool xefg_copy_dlssg_backbuffer(ID3D12GraphicsCommandList* list, void* source,
                                unsigned long long eval_seq);
bool provider_create(ID3D12Device* device, ID3D12GraphicsCommandList* list, void* params,
                     void** out_handle);
bool provider_ours(const void* handle);
unsigned provider_evaluate(ID3D12GraphicsCommandList* list, const void* handle, void* params);
unsigned provider_release(const void* handle);
void provider_shutdown();

// Harvest: parameter block -> MgpuFgFrame (one frame).
void harvest(void* params, ID3D12GraphicsCommandList* list, MgpuFgFrame& out);

// Our own NVSDK_NGX_Parameter, for the case where no real runtime is present.
NVSDK_NGX_Parameter* new_parameter_block();
void destroy_parameter_block(NVSDK_NGX_Parameter* p);

// Streamline asks NvAPI for the GPU architecture before slInit; we answer it.
void arch_install_if_possible();

// The Streamline tag lane: the resources the title declared for this frame, with the state
// and lifecycle it chose (OptiScaler's Sl_Inputs). Returns how many it provided.
int sl_stage_inputs(MgpuFgFrame& f);

// The Streamline layer: the DLSS-G menu gate and our tag/Evaluate input path.
void sl_install_if_possible();
// Present-side fallback for titles that stage Streamline tags but never call
// slEvaluateFeature(DLSS_G). Publishes the currently staged resources.
void sl_publish_staged();
// Signalled by the module-load hook when sl.interposer.dll appears; the loader thread waits
// on it instead of polling GetModuleHandleW (which takes the loader lock while the game is
// loading its own DLLs).
void sl_wait_for_interposer(unsigned ms);
// Loads our own sl.interposer.dll + nvngx_dlssg.dll from <exe>\fakerFG\streamline\ by full
// path before the game asks for them (OptiScaler: proxies/Streamline_Proxy.h:88-105). The
// loader keys modules by base name, so the title's copies are never used and the layout of
// each game stops mattering. Returns true when our copy is in place.
bool sl_preload_own_copy();
bool sl_installed();

// The upscaler lane: OptiScaler's CP2077 profile takes MV/depth from DLSS-SR
// (`FGInput=Upscaler`), not from the DLSS-G parameter block - the SR textures are the
// two-channel / R32 pair XeFG expects. Recorded while forwarding, used by Evaluate.
void sr_harvest(void* ngx_params);
// True while the upscaler lane is live: a DLSS-SR Evaluate was seen in the last couple of
// seconds. `FgInput=Upscaler` must not claim the FG output without it (that is the
// black-screen shape: FG on, our chain in the title's hands, nothing to interpolate).
bool sr_lane_ready();
// Monotonic count of upscaler Evaluates (diagnostic: growth vs presents tells whether the
// lane is sparse or dead).
unsigned sr_harvest_count();
void   sr_note_command_list(void* cmd_list);
void*  sr_command_list();
// The present counter both files share: the input lane is judged per FRAME (OptiScaler:
// `_fgFramePresentId - _lastFGFramePresentId > 3`), never by wall clock.
extern uint32_t g_present_counter;
// Apply the upscaler's last frame (its MV/depth/render size/jitter/MV scale) to `f`.
// Returns false when the upscaler did not evaluate this frame.
bool sr_apply(MgpuFgFrame& f);

// No resource-state tracking and no barrier of a title resource: OptiScaler never
// touches one for XeFG (Sl_Inputs forwards the state the title declared), so there is
// nothing to track. res_track.cpp is not part of the build any more.

// OptiScaler's LibraryLoad_Hooks: the NGX core request is answered with our own module, so
// every NGX entry point of every plugin (DLSS-SR included) is routed through us.
void kernel_install_if_possible();
HMODULE ngx_real_core();   // the driver's own nvngx.dll/_nvngx.dll, used as forward target

// GetProcAddress interposition for the driver's NGX core (nvngx.dll / _nvngx.dll).
void nvngx_install_if_possible();
// The real GetProcAddress, so a forward target is never one of our own thunks.
void* ngx_real_get_proc(HMODULE m, const char* name);
void nvngx_scan_upscalers();   // hooks the upscaler modules' Evaluate export
bool nvngx_installed();

// ---------------------------------------------------------------- DXGI proxy
// The exports live in proxy_dxgi.cpp; these are the two things the rest of the
// module needs from them.
bool    dxgi_install_factory_hook(IUnknown* factory);
bool    dxgi_took_over_swapchain();
HMODULE dxgi_ensure_real();
void    dxgi_set_real_module(HMODULE m);
HMODULE dxgi_real_module();

} // namespace fakerfg
