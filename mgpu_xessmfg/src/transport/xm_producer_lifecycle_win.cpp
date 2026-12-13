// ============================================================================
//  mgpu_xessmfg / transport / xm_producer_lifecycle_win.cpp
//  生命周期模块实现（接口见 xm_producer_lifecycle.h）。
// ============================================================================
#ifdef _WIN32
#define NOMINMAX
#include <windows.h>
#include <atomic>
#include <d3d12.h>
#include <d3dcompiler.h>
#include <dxgi.h>
#include <wrl/client.h>
#include <cstdio>
#include <share.h>   // _fsopen/_SH_DENYNO：CSV 采集时也能被别人读
#include <cstring>
#include <cstdlib>
#include <cmath>
#include "mgpu_contract/mgpu_fg_api.h"
#include "mgpu_contract/mgpu_producer_api.h"
#include "mgpu/transport/xm_protocol.h"
#include "mgpu/transport/xm_session.h"
#include "mgpu/transport/xm_layout.h"
#include "mgpu/transport/xm_marker.h"
#include "mgpu/fg/h_geom_hook.h"   // 可选挂钩（每模块一份 inline 变量）
#include "mgpu/runtime/producer_runtime.h"   // ProducerPacer（读 DfSync.pace）
#include "mgpu/runtime/pace_view.h"
#include "mgpu/runtime/frame_times.h"
#include "mgpu/runtime/work_sampler.h"
#include "mgpu/runtime/cap.h"                // publish_cap
#include "mgpu/proto/camera_fill.h"
#include "mgpu/metrics/acc_stats.h"          // acc_p50 / acc_p90
#include "mgpu/metrics/telemetry.h"          // P5：生产者 JSONL（acc/head/tick）
#include "mgpu/core/env_flag.h"              // MGPU_CODEC / MGPU_PACE / MGPU_MARKER 按值解析
#include "mgpu/runtime/credit_gate.h"        // 26_CONSUMER_V2 §26.5：producer credit
#include "mgpu/proto/marker.h"
#include "mgpu/fg/codec_win.h"
#include "mgpu/fg/fr_codec_bridge_win.h"   // fr_codec（MGPU_FR_CODEC）
#include "mgpu/fg/mv_upscale_win.h"   // §27.17 降尺寸传输用的联合重采样（任意 in/out 尺寸）
#include "mgpu/fg/shader_cso.h"   // 构建期 CSO（颜色/UI/marker）
#include "xm_tx_internal.h"       // 传输协议（消费者协商 -> lane/pct/slots）
#include "xm_tx_diag.h"           // 基础设施：日志 + 源纹理诊断
#include "xm_tx_stage.h"          // staging 池（fr/raw 暂存 + 待提交拷贝）
#include "xm_producer_state.h"      // 共享状态模块（设备/槽/队列/会话/指标）
#include "xm_producer_lifecycle.h"
#include "xm_present_publish.h"
#include "xm_prod_util.h"
#include "xm_record.h"
#include "xm_tx_stage.h"

using namespace mgpu::fg;
using xm_tx::dbg;
namespace stage = xm_tx::stage;
using namespace xm_p;
using namespace xm_util;
using namespace xm_pub;
using namespace xm_rec;
using Microsoft::WRL::ComPtr;

namespace xm_life {

int MGPU_PRODUCER_CALL api_start(const void* fg_api) {
    g_fg = static_cast<const MgpuFgApi*>(fg_api);
    if (g_fg == nullptr || g_fg->subscribe == nullptr) { return 1; }

    // 20.3：环境开关**按值解析**（`MGPU_PACE=0` / `MGPU_CODEC=0` 不再误开）。
    g_pace_on  = env_bool("MGPU_PACE", true);
    g_ui_patch = env_bool("MGPU_UI_PATCH", true);
    g_marker_on = env_bool("MGPU_MARKER", false);
    mgpu::fg::marker_set_log([](const char* s2) { if (s2 != nullptr) { dbg(s2); } });
    // ---- 传输形态（13 §13.8，2026-12-11 定版）----
    //   默认 codec = **100% 无损码流 + 独立队列 + 完整元数据 + UI patch**。
    //   `MGPU_TRANSPORT=resample` 是**显式降级**（升降采样/纹理槽），默认关。
    g_transport = kTransportCodec;
    if (const char* e = std::getenv("MGPU_TRANSPORT")) {
        if (_stricmp(e, "resample") == 0 || _stricmp(e, "texture") == 0) {
            g_transport = kTransportResample;
        }
    }
    // ★★ 2026-12-14（传输计划）：env 不再是传输默认；生产者启动时**不建任何传输资源**，
    //   等消费者握手时下发 TransportPlan 才创建。g_transport 仅代表"canonical 行为"。
    mgpu::fg::xm::tx::init_no_transport();
    g_transport = kTransportCodec;
    g_codec_on = false;
    // H 车道：默认开（HUDless 和 depth 同一条 off-frame 车道）
    g_h_mode = env_bool("MGPU_H_MODE", true);
    stage::set_dma_copy(env_bool("MGPU_DMA_COPY", true));
    if (const char* e = std::getenv("MGPU_H_DIV")) {
        const int v = std::atoi(e);
        if (v == 2 || v == 4) { g_h_div = static_cast<uint32_t>(v); }
    }
    if (const char* e = std::getenv("MGPU_CANONICAL_BISECT")) {
        g_bisect = std::atoi(e);
        if (g_bisect < 0) { g_bisect = 0; }
        if (g_bisect > 2) { g_bisect = 2; }
    }
    if (g_transport == kTransportCodec) {
        // canonical 原本强制 patch；`MGPU_UI_PATCH=0` 现在**允许**关闭整条 UI 通路
        // （生产者不再合成/降采样/编码 HUDless，消费者 uiMode=NONE）——
        // 双卡链路上省掉一整条流（synth + encode + transport + decode + unblend）。
        if (g_ui_patch) {
            dbg("start: UI patch ON (canonical default)");
        } else {
            g_h_mode = false;   // H 车道一起关
            dbg("start: UI patch OFF -> no UI/HUDless stream, H lane disabled");
        }
    }
    // 26_CONSUMER_V2 §26.5：producer credit（默认 0 = v1 行为完全不变）。
    // `MGPU_INFLIGHT` 覆盖自动上限（0/空 = 按 link 延迟自动；clamp 到 2..6）。
    g_credit_on = env_bool("MGPU_CREDIT", false);
    g_credit.set_enabled(g_credit_on);
    // ★ 生产端持续轻微欠供（OptiScaler VRR 目标 = C·(1 − C/3600)，120Hz→116fps，约 3.3% 余量）。
    //   生产端默认开 auto；MGPU_PACE_HEADROOM=0 关掉（回到精确钉 C/k）。
    {
        bool auto_h = true;
        if (const char* e = std::getenv("MGPU_PACE_HEADROOM")) { auto_h = std::atoi(e) != 0; }
        g_pacer.set_auto_headroom(auto_h);
    }
    // 显式覆盖（A/B）：数值 <1 生效（如 0.90 做深欠供压力测试）；"auto"/空/≥1 → 回 auto。
    if (const char* e = std::getenv("MGPU_PACE_RATE_SCALE")) {
        g_pacer.set_rate_scale(std::atof(e));
    }
    if (const char* e = std::getenv("MGPU_INFLIGHT")) {
        g_credit.set_fixed_limit(mgpu::fg::credit_inflight_from_env(e));
    }
    if (g_credit_on && g_sync == nullptr) { (void)open_sync(); }   // 开关打开就尽早拿到共享页
    if (const char* e = std::getenv("MGPU_RECORD_COPY")) {
        g_copy_mode = std::atoi(e);
        if (g_copy_mode < 0) { g_copy_mode = 0; }
        if (g_copy_mode > 2) { g_copy_mode = 2; }
    }
    if (g_transport == kTransportCodec && g_copy_mode != 1) {
        // canonical = 独立队列（游戏队列 Signal → 拷贝/编码队列 Wait → Execute → Signal）。
        // 内联（2）/纯元数据（0）都不是定版形态：这里直接拉回 1，避免"看起来能跑"。
        char b[160];
        std::snprintf(b, sizeof(b),
                      "start: MGPU_RECORD_COPY=%d ignored - canonical uses copy mode 1 (own queue)",
                      g_copy_mode);
        dbg(b);
        g_copy_mode = 1;
    }
    if (const char* e = std::getenv("MGPU_MV_PERCENT")) {
        g_mv_percent = static_cast<uint32_t>(std::atoi(e));
        if (g_mv_percent < 100u) { g_mv_percent = 100u; }
        if (g_mv_percent > 400u) { g_mv_percent = 400u; }
    }
    if (const char* e = std::getenv("MGPU_DEPTH_PERCENT")) {
        g_depth_percent = static_cast<uint32_t>(std::atoi(e));
        if (g_depth_percent < 100u) { g_depth_percent = 100u; }
        if (g_depth_percent > 400u) { g_depth_percent = 400u; }
    }
    {
        char b[320];
        std::snprintf(b, sizeof(b),
                      "start: TRANSPORT=%s PACE=%d CODEC=%d UI_PATCH=%d MARKER=%d COPY=%d"
                      " mv=%u%% depth=%u%% CREDIT=%d inflight=%u(0=auto) BISECT=%d",
                      (g_transport == kTransportCodec) ? "canonical(codec 100% + own queue + patch)"
                                                       : "DEGRADED(resample copy)",
                      g_pace_on ? 1 : 0, g_codec_on ? 1 : 0, g_ui_patch ? 1 : 0,
                      g_marker_on ? 1 : 0, g_copy_mode, g_mv_percent, g_depth_percent,
                      g_credit_on ? 1 : 0, g_credit.fixed_limit(), g_bisect);
        dbg(b);
        {
            char c[320];
            const char* ec = std::getenv("MGPU_CODEC");
            const char* er = std::getenv("MGPU_RECORD_COPY");
            const char* ek = std::getenv("MGPU_CREDIT");
            const char* et = std::getenv("MGPU_TRANSPORT");
            const char* es = std::getenv("MGPU_MV_SCALE_PCT");
            std::snprintf(c, sizeof(c),
                          "BUILD=2026-12-11T-canonical codec-100 | raw env: TRANSPORT=%s"
                          " CODEC=%s RECORD_COPY=%s CREDIT=%s MV_SCALE_PCT=%s",
                          et ? et : "(unset)", ec ? ec : "(unset)", er ? er : "(unset)",
                          ek ? ek : "(unset)", es ? es : "(unset)");
            dbg(c);
        }
    }
    (void)open_sync();   // DfSync 在 start 就绪：pace/ack 从这里开始有效
    if (g_tel_f == nullptr) {
        char dir[MAX_PATH]{};
        const bool has_dir = GetEnvironmentVariableA("MGPU_LOG_DIR", dir, MAX_PATH) > 0 && dir[0] != '\0';
        char pm[MAX_PATH * 2]{}, pe[MAX_PATH * 2]{};
        if (has_dir) {
            const char* sep = (dir[strlen(dir) - 1] == '\\' || dir[strlen(dir) - 1] == '/') ? "" : "\\";
            std::snprintf(pm, sizeof(pm), "%s%sxess_mfg_producer_metrics.jsonl", dir, sep);
            std::snprintf(pe, sizeof(pe), "%s%sxess_mfg_producer_events.jsonl", dir, sep);
        } else {
            std::snprintf(pm, sizeof(pm), "xess_mfg_producer_metrics.jsonl");
            std::snprintf(pe, sizeof(pe), "xess_mfg_producer_events.jsonl");
        }
        g_tel_f = std::fopen(pm, "w");
        g_tel_ev = std::fopen(pe, "w");
        g_tel_session = (static_cast<uint64_t>(GetCurrentProcessId()) << 32) ^
                        (static_cast<uint64_t>(GetTickCount64()) | 1ull);
    }

    const int rc = g_fg->subscribe(&on_record, nullptr);
    dbg(rc == 0 ? "start: subscribed" : "start: subscribe failed");
    return rc;
}
int MGPU_PRODUCER_CALL api_ui_tag(void*, void*, uint32_t, void*, uint32_t) { return 0; }

// P2-7：游戏侧 FG 门控 -> DfSync（消费者立刻切 1X，不等 200ms 停发推断）。
void MGPU_PRODUCER_CALL api_set_game_fg(int enabled) {
    if (g_sync == nullptr) { (void)open_sync(); }
    if (g_sync == nullptr) { return; }
    g_sync->fg_enabled = enabled ? 1u : 0u;
    ++g_sync->fg_epoch;
    g_sync->fg_valid = mgpu::kDfFgFlagValid;
    char b[96];
    std::snprintf(b, sizeof(b), "fg gate: enabled=%d epoch=%u", enabled ? 1 : 0,
                  g_sync->fg_epoch);
    dbg(b);
}

// P2-5：帧首时间戳（GPU 忙碌区间起点；work = end - begin）。
void MGPU_PRODUCER_CALL api_frame_begin(void*) { g_frame_begin_us = qpc_us_now(); }

void MGPU_PRODUCER_CALL api_shutdown() {
    metrics_log_1s(true);           // ★ 46：退出前把最后一个窗口打出来
    if (g_fg != nullptr && g_fg->unsubscribe != nullptr) { g_fg->unsubscribe(); }
    g_fg = nullptr;
    // ★ 兜底 HUDless 是我们 AddRef 住的（防悬空），退出时必须还回去。
    if (g_last_hudless != nullptr) { g_last_hudless->Release(); g_last_hudless = nullptr; }
    mgpu::fg::marker_shutdown();
    if (g_tel_f != nullptr) { std::fclose(g_tel_f); g_tel_f = nullptr; }
    if (g_tel_ev != nullptr) { std::fclose(g_tel_ev); g_tel_ev = nullptr; }
    if (g_sync != nullptr) { UnmapViewOfFile(g_sync); g_sync = nullptr; }
    if (g_sync_map != nullptr) { CloseHandle(g_sync_map); g_sync_map = nullptr; }
    if (g_cam != nullptr) { UnmapViewOfFile(g_cam); g_cam = nullptr; }
    if (g_cam_map != nullptr) { CloseHandle(g_cam_map); g_cam_map = nullptr; }
    if (g_ack_ev != nullptr) { CloseHandle(g_ack_ev); g_ack_ev = nullptr; }
    if (g_c != nullptr) { UnmapViewOfFile(g_c); g_c = nullptr; }
    if (g_map != nullptr) { CloseHandle(g_map); g_map = nullptr; }
}

}  // namespace xm_life
#endif  // _WIN32
