// ============================================================================
//  mgpu_xessmfg / transport / xm_producer_win.cpp  （Windows，Track B 骨架）
//  在自有协议 v1 上把 fakerFG 的 MgpuFgFrame 传输到共享槽：
//   · 命名共享纹理 + 命名跨卡 fence（CreateSharedHandle），消费端按名打开；
//   · 独立 DIRECT 拷贝队列 + frame fence（游戏队列 Signal→拷贝队列 Wait→拷贝→Signal 槽 fence）；
//   · 写 XmFrameShared（相机/矩阵/flags/published）+ 会话/ack。
// ============================================================================
#ifdef _WIN32
#ifndef NOMINMAX
#define NOMINMAX
#endif
#include <windows.h>
#include <d3d12.h>
#include <d3dcompiler.h>
#include <dxgi.h>
#include <wrl/client.h>
#include <cstdio>
#include <cstring>
#include <cstdlib>
#include <cmath>
#include "mgpu_contract/mgpu_fg_api.h"
#include "mgpu_contract/mgpu_producer_api.h"
#include "mgpu/transport/xm_protocol.h"
#include "mgpu/transport/xm_session.h"
#include "mgpu/transport/xm_layout.h"
#include "mgpu/transport/xm_marker.h"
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
#include "mgpu/fg/mv_upscale_win.h"   // §27.17 降尺寸传输用的联合重采样（任意 in/out 尺寸）
#include "mgpu/fg/shader_cso.h"   // 构建期 CSO（颜色/UI/marker）
#include "mgpu_shared.h"                     // DfSync（12.6 方案 A 的 pace/ack 页）
#include "mgpu/runtime/session.h"            // 33：会话/角色/动作表（生命周期 + 动作表）

using namespace mgpu::fg;
using Microsoft::WRL::ComPtr;

namespace {

constexpr int N = static_cast<int>(xm::kMaxSlots);
const MgpuFgApi* g_fg = nullptr;
HANDLE            g_map = nullptr;
xm::XmControl*    g_c = nullptr;
ID3D12Device*     g_dev = nullptr;
ComPtr<ID3D12Heap> g_heap;
uint64_t g_mv_slot = 0, g_dp_slot = 0;
uint32_t g_slw = 0, g_slh = 0;
DXGI_FORMAT g_hmvf = DXGI_FORMAT_UNKNOWN, g_hdf = DXGI_FORMAT_UNKNOWN;
// 档位切换：数据映射带 generation 名；anchor（固定名）指向当前数据映射。
HANDLE           g_anchor_map = nullptr;
xm::XmAnchor*    g_anchor = nullptr;
uint32_t         g_gen = 0;
volatile LONG    g_init_pending = 0;   // 初始化/重建线程是否在跑

struct Slot {
    ComPtr<ID3D12Resource> mv, dp, ui, dh;
    ComPtr<ID3D12Fence>    fence;
    HANDLE mv_h = nullptr, dp_h = nullptr, fe_h = nullptr;
    uint32_t w = 0, h = 0;
    DXGI_FORMAT mvf = DXGI_FORMAT_UNKNOWN, df = DXGI_FORMAT_UNKNOWN;
};
Slot g_slot[N];

ComPtr<ID3D12CommandQueue>     g_copyq;
ComPtr<ID3D12CommandAllocator> g_alloc;
ComPtr<ID3D12GraphicsCommandList> g_list;
ComPtr<ID3D12Fence>            g_frame_fence;
UINT64  g_frame_val = 0;
UINT64  g_fv[N]{};
uint64_t g_seq = 1;

// ---- P1-3：DfSync（pace/ack）+ 限帧 + 发布间隔统计 + 会话水位 --------------
void dbg(const char* s);   // 定义在下方（日志文件），这里先用

#ifndef CREATE_WAITABLE_TIMER_HIGH_RESOLUTION
#define CREATE_WAITABLE_TIMER_HIGH_RESOLUTION 0x00000002
#endif

HANDLE         g_sync_map = nullptr;
mgpu::DfSync*  g_sync = nullptr;
uint64_t       g_seen_session = 0;
bool           g_pace_on = false;    // MGPU_PACE（按值解析，20.3）
bool           g_codec_on = false;   // MGPU_CODEC（按值解析，20.3）
uint64_t       g_frame_begin_us = 0; // frame_begin() 时间戳（P2-5 用）
uint64_t       g_last_stats_ms = 0;
mgpu::fg::ProducerPacer g_pacer;
// ---- 33：会话生命周期（生产者自治：Standalone 自由跑 / ConnectedRun 按 pace 服务）----
mgpu::fg::ProducerSession        g_psess;
mgpu::fg::ProducerSession::Output g_psess_out;
bool                             g_psess_engage = true;   // 会话是否允许限帧（Standalone=false）
mgpu::fg::AccStats      g_acc;
// 33 诊断：present 间隔 max（突发探测）+ df_lim_k 变化次数 + set_tick 重置（g_pacer.resets()）。
uint64_t g_prev_end_us = 0;
uint64_t g_pdt_max_us  = 0;
uint64_t g_dlk_chg     = 0;
uint32_t g_prev_dlk    = 0;
// 限帧覆盖率诊断：到达本次 present 次数 / before_present 调用次数 / engage=false 次数 / 跳过(相位非engage)次数
uint64_t g_pres_frames = 0, g_lim_calls = 0, g_lim_engoff = 0, g_lim_gateoff = 0;

// ---- 26_CONSUMER_V2 §26.5：**producer credit**（MGPU_CREDIT=1 才启用）------
// v1 默认行为不变：`MGPU_CREDIT` 未设/为 0 时，下面的字段一个都不读、不写。
// 闸门本身是纯逻辑（include/mgpu/runtime/credit_gate.h，可离线单测）。
mgpu::fg::CreditGate g_credit;
bool     g_credit_on = false;          // MGPU_CREDIT（默认 0：v1 行为不变）
HANDLE   g_ack_ev = nullptr;           // kDfAckEvent（消费端创建，auto-reset）
uint64_t g_ack_ev_tried_ms = 0;
bool     g_credit_drop_frame = false;  // on_record 被 credit 挡掉 -> api_present 不发布
uint64_t g_credit_seen_consumed = 0;
uint32_t g_credit_wait_us_last = 0;
uint64_t g_credit_last_log_ms = 0;
uint64_t g_credit_gated_seq = 0;       // 已在本帧 on_record 过闸的 seq（避免二次等待）
uint64_t g_credit_meta_skip = 0;       // credit live 时被丢弃的“无数据帧”数
bool g_credit_dead = false;            // 看门狗 1：消费端静默（free-run 中）
bool g_credit_starve = false;          // 看门狗 2：连续超时（free-run 中）

// ---- P2：布局/相机/三时间戳/cap/marker -------------------------------------
xm::Layout      g_layout{};
bool            g_ui_patch = true;     // MGPU_UI_PATCH（默认开）
bool            g_marker_on = false;   // MGPU_MARKER（默认关，P8 标定）
uint32_t        g_mv_percent = 100;    // MGPU_MV_PERCENT
uint32_t        g_depth_percent = 100;// MGPU_DEPTH_PERCENT
HANDLE          g_cam_map = nullptr;
mgpu::fg::CameraFrame* g_cam = nullptr;
mgpu::fg::WorkSampler  g_work;
mgpu::fg::FrameTimes   g_ft;
uint64_t        g_last_cap_ms = 0;

// P8：拷贝模式（MGPU_RECORD_COPY）
//   0 = 不碰游戏资源（只发元数据；画面应与原生一致）——排查/首亮用，默认
//   1 = present-staged：我们自己的队列拷贝（跨队列竞争，可能花屏）
//   2 = CMD_OPEN：在游戏打开的 list 上记录拷贝（推荐；present 后只 signal 槽 fence）
int             g_copy_mode = 0;
uint32_t        g_cmd_slot = 0;      // mode 2 在记录阶段选好的槽
bool            g_cmd_open_pending = false;

// P5：生产者侧 JSONL（head/acc_p50/p90/tick/k/cap）+ 崩溃安全事件行
mgpu::fg::Telemetry g_tel;
std::FILE*          g_tel_f = nullptr;
std::FILE*          g_tel_ev = nullptr;
uint64_t            g_tel_session = 0;
uint64_t            g_tel_last_ms = 0;

bool env_bool(const char* name, bool def) {
    return mgpu::env_flag_value(std::getenv(name), def);
}

// QPC 微秒（与 ProducerPacer/WorkSampler 同单位）。
uint64_t qpc_us_now() {
    static LARGE_INTEGER f{};
    if (f.QuadPart == 0) { QueryPerformanceFrequency(&f); }
    LARGE_INTEGER n{};
    QueryPerformanceCounter(&n);
    return static_cast<uint64_t>((n.QuadPart * 1000000ull) /
                                 static_cast<uint64_t>(f.QuadPart == 0 ? 1 : f.QuadPart));
}

// 精确等待：高分辨率可等待计时器 + 末段忙等（**不用 Sleep(1ms)**，18.5/02 I6）。
// 末段 <1ms 忙等，落点精度 ~100µs；超过 100ms 的目标视为异常，不等待（防呆）。
void wait_until_us(uint64_t target_us) {
    const uint64_t start = qpc_us_now();
    if (target_us <= start || target_us - start > 100000ull) { return; }
    for (;;) {
        const uint64_t now = qpc_us_now();
        if (now >= target_us) { return; }
        const uint64_t remain = target_us - now;
        if (remain <= 1000ull) { continue; }             // 末段忙等（≤1ms）
        HANDLE t = CreateWaitableTimerExW(nullptr, nullptr,
                                          CREATE_WAITABLE_TIMER_HIGH_RESOLUTION,
                                          TIMER_ALL_ACCESS);
        if (t == nullptr) {
            Sleep(static_cast<DWORD>((remain - 1000ull + 999ull) / 1000ull));
            continue;
        }
        LARGE_INTEGER due{};
        due.QuadPart = -static_cast<LONGLONG>((remain - 1000ull) * 10ull);   // 100ns 单位
        if (SetWaitableTimer(t, &due, 0, nullptr, nullptr, FALSE)) {
            WaitForSingleObject(t, 50);
        }
        CloseHandle(t);
    }
}

// 打开（或创建）DfSync 热页。12.6 决策 4：flavor 统一为 magic^version，并**校验**。
bool open_sync() {
    if (g_sync != nullptr) { return true; }
    g_sync_map = OpenFileMappingW(FILE_MAP_ALL_ACCESS, FALSE, mgpu::kDfSyncName);
    const bool created = (g_sync_map == nullptr);
    if (created) {
        g_sync_map = CreateFileMappingW(INVALID_HANDLE_VALUE, nullptr, PAGE_READWRITE, 0,
                                        mgpu::kDfSyncBytes, mgpu::kDfSyncName);
    }
    if (g_sync_map == nullptr) { dbg("sync: map fail"); return false; }
    void* view = MapViewOfFile(g_sync_map, FILE_MAP_ALL_ACCESS, 0, 0, mgpu::kDfSyncBytes);
    if (view == nullptr) { dbg("sync: view fail"); return false; }
    g_sync = static_cast<mgpu::DfSync*>(view);
    const uint32_t want_flavor = mgpu::kDfSyncMagic ^ mgpu::kDfSyncVersion;
    if (created) {
        g_sync->magic        = mgpu::kDfSyncMagic;
        g_sync->version      = mgpu::kDfSyncVersion;
        g_sync->flavor       = want_flavor;
        g_sync->generation   = 1u;
        g_sync->producer_pid = GetCurrentProcessId();
        dbg("sync: created (flavor=magic^version)");
    } else if (g_sync->magic != mgpu::kDfSyncMagic ||
               g_sync->version != mgpu::kDfSyncVersion ||
               g_sync->flavor != want_flavor) {
        char b[160];
        std::snprintf(b, sizeof(b), "sync: flavor/version mismatch m=%08x v=%u f=%08x (want f=%08x)",
                      g_sync->magic, g_sync->version, g_sync->flavor, want_flavor);
        dbg(b);
        UnmapViewOfFile(g_sync); g_sync = nullptr;
        CloseHandle(g_sync_map); g_sync_map = nullptr;
        return false;
    }
    if (g_sync->producer_pid == 0u) { g_sync->producer_pid = GetCurrentProcessId(); }
    const auto pv = mgpu::fg::make_pace_view(*g_sync);
    char b[160];
    std::snprintf(b, sizeof(b), "sync: ok pace.valid=%d k=%u hz=%u state=%u",
                  pv.valid ? 1 : 0, pv.k, pv.refresh_hz, pv.state);
    dbg(b);
    return true;
}

// P2-8：跨 DLL 相机块（SL 代理写、producer 读）。缺失则创建并清零。
bool open_camera() {
    if (g_cam != nullptr) { return true; }
    g_cam_map = CreateFileMappingW(INVALID_HANDLE_VALUE, nullptr, PAGE_READWRITE, 0,
                                   static_cast<DWORD>(sizeof(mgpu::fg::CameraFrame)),
                                   mgpu::fg::kCameraBlockName);
    if (g_cam_map == nullptr) { return false; }
    void* v = MapViewOfFile(g_cam_map, FILE_MAP_ALL_ACCESS, 0, 0,
                            sizeof(mgpu::fg::CameraFrame));
    if (v == nullptr) { CloseHandle(g_cam_map); g_cam_map = nullptr; return false; }
    g_cam = static_cast<mgpu::fg::CameraFrame*>(v);
    if (GetLastError() != ERROR_ALREADY_EXISTS) { std::memset(g_cam, 0, sizeof(*g_cam)); }
    return true;
}

struct Pending { bool valid = false; ID3D12Resource* mv = nullptr; ID3D12Resource* dp = nullptr;
                 ID3D12Resource* ui = nullptr; ID3D12Resource* dh = nullptr;
                 DXGI_FORMAT uif = DXGI_FORMAT_UNKNOWN, dhf = DXGI_FORMAT_UNKNOWN;
                 D3D12_RESOURCE_STATES uis = D3D12_RESOURCE_STATE_COMMON,
                                      dhs = D3D12_RESOURCE_STATE_COMMON;
                 uint32_t w = 0, h = 0; DXGI_FORMAT mvf = DXGI_FORMAT_UNKNOWN, df = DXGI_FORMAT_UNKNOWN; };
Pending g_pending;

void mkname(wchar_t* out, int cap, const char* ansi) { MultiByteToWideChar(CP_UTF8, 0, ansi, -1, out, cap); }

void dbg(const char* s) {
    static HANDLE h = INVALID_HANDLE_VALUE; static bool tried = false;
    if (h == INVALID_HANDLE_VALUE && !tried) {
        tried = true;
        char dir_a[MAX_PATH]{};
        if (GetEnvironmentVariableA("MGPU_LOG_DIR", dir_a, MAX_PATH) > 0 && dir_a[0] != '\0') {
            char full[MAX_PATH * 2]{};
            std::snprintf(full, sizeof(full), "%s%s%s", dir_a,
                          (dir_a[strlen(dir_a) - 1] == '\\' || dir_a[strlen(dir_a) - 1] == '/')
                              ? "" : "\\", "xess_mfg_producer.log");
            wchar_t wfull[MAX_PATH]{};
            MultiByteToWideChar(CP_UTF8, 0, full, -1, wfull, MAX_PATH);
            h = CreateFileW(wfull, FILE_APPEND_DATA, FILE_SHARE_READ | FILE_SHARE_WRITE,
                            nullptr, OPEN_ALWAYS, FILE_ATTRIBUTE_NORMAL, nullptr);
            if (h != INVALID_HANDLE_VALUE) { return; }
        }
        wchar_t p[MAX_PATH]{};
        if (GetModuleFileNameW(nullptr, p, MAX_PATH) != 0) {
            wchar_t* sl = wcsrchr(p, L'\\');
            if (sl != nullptr) {
                lstrcpyW(sl + 1, L"xm_producer.log");
                h = CreateFileW(p, FILE_APPEND_DATA, FILE_SHARE_READ | FILE_SHARE_WRITE,
                                nullptr, OPEN_ALWAYS, FILE_ATTRIBUTE_NORMAL, nullptr);
            }
        }
    }
    if (h != INVALID_HANDLE_VALUE && h != nullptr) {
        DWORD w = 0; WriteFile(h, s, static_cast<DWORD>(strlen(s)), &w, nullptr);
        WriteFile(h, "\r\n", 2, &w, nullptr);
    }
}

// ---- 26_CONSUMER_V2 §26.5：producer credit 的运行时接线 ---------------------
// 设计要点（对应 §26.14 的历史教训）：
//   · 只有消费端在 DfSync 里置了 `kDfCreditPresented` 才启用 —— 老 consumer / 没有
//     consumer 时生产者 free-run，**绝不会**因为等 ack 而死锁（§26.14-4）；
//   · 判定的是“闸门生效之后新增的”领先量（CreditGate 基线），所以挂接/重启/会话
//     切换都不会被绝对 seq 偏置骗成“永远超上限”；
//   · 超时 50ms 后放弃本次发布（丢帧继续），计 credit_stall（§26.9）。
HANDLE credit_ack_event() {
    if (g_ack_ev != nullptr) { return g_ack_ev; }
    const uint64_t now_ms = static_cast<uint64_t>(GetTickCount64());
    if (g_ack_ev_tried_ms != 0ull && now_ms - g_ack_ev_tried_ms < 1000ull) { return nullptr; }
    g_ack_ev_tried_ms = now_ms;
    // 消费端用 CreateEventW 建的同名 auto-reset 事件（v1 consumer 已有）。
    g_ack_ev = OpenEventW(SYNCHRONIZE | EVENT_MODIFY_STATE, FALSE, mgpu::kDfAckEvent);
    if (g_ack_ev == nullptr) { dbg("credit: ack event missing -> timed polling wait"); }
    return g_ack_ev;
}

// credit 是否真的可用（开关 + 共享页 + 消费端能力位 + 两个看门狗）。
// 看门狗是本轮 T3 实测的教训：消费端进 1X / 退出后不再推进 df_presented_seq，
// 若还继续上闸，生产者会每帧等 50~100ms -> 整个游戏被钉在 12Hz（退出 consumer 也不恢复）。
// 因此：消费端静默 > kCreditConsumerDeadUs，或连续 kCreditStallRowMax 次超时 -> 立刻 free-run。
bool credit_live() {
    if (!g_credit_on || g_sync == nullptr) { return false; }
    if ((g_sync->df_credit_flags & mgpu::kDfCreditPresented) == 0u) { return false; }
    const uint64_t ack_us = g_sync->df_presented_qpc;
    if (ack_us == 0ull) { return false; }                 // 还没连上（从未推进过）
    const uint64_t now_us = qpc_us_now();
    if (now_us > ack_us && (now_us - ack_us) > mgpu::fg::kCreditConsumerDeadUs) {
        if (!g_credit_dead) {
            g_credit_dead = true;
            char b[160];
            std::snprintf(b, sizeof(b),
                          "credit: consumer silent %llums -> free-run (game unthrottled)",
                          static_cast<unsigned long long>((now_us - ack_us) / 1000ull));
            dbg(b);
        }
        return false;
    }
    if (g_credit.stall_row() >= mgpu::fg::kCreditStallRowMax) {
        if (!g_credit_starve) {
            g_credit_starve = true;
            dbg("credit: 3 stalls in a row -> free-run until the consumer advances");
        }
        return false;
    }
    return true;
}

// 每帧**不等待地**喂闸门：速率（pace.k/refresh_hz）与链路延迟（pub -> 呈现/丢弃）。
// 注意：这里**不能**用 credit_live() 做前置判断 —— 看门狗正是靠这里观察消费端是否恢复
// （consumed 前进 -> 清掉 dead/starve 闩锁并重锚基线），否则闩锁永远解不开。
void credit_observe() {
    if (!g_credit_on || g_sync == nullptr) { return; }
    if ((g_sync->df_credit_flags & mgpu::kDfCreditPresented) == 0u) { return; }
    g_credit.set_rate(g_sync->pace.k, g_sync->pace.refresh_hz);
    const uint64_t consumed = g_sync->df_presented_seq;
    if (consumed == g_credit_seen_consumed) { return; }
    g_credit_seen_consumed = consumed;
    // 消费端又动了：看门狗闩锁解除，基线重锚（它会自己静默锚定，不会产生瞬时不等待）。
    if (g_credit_dead || g_credit_starve) {
        g_credit_dead = false;
        g_credit_starve = false;
        g_credit.clear_stall_row();
        g_credit.reset();
        dbg("credit: consumer advancing again -> gate re-armed");
    }
    const uint64_t ack_us = g_sync->df_presented_qpc;   // 消费端写的 QPC 微秒
    if (g_c == nullptr || consumed == 0ull || ack_us == 0ull) { return; }
    const uint32_t slots = (g_c->slots != 0u) ? g_c->slots : xm::kMaxSlots;
    const uint32_t s = xm::slot_for_seq(consumed, slots);
    // 该 publication 的真实时间戳（§26.14-1：绝不用 present 间隔）
    const uint64_t pub_us = (g_c->frames[s].frame_key == consumed) ? g_c->frames[s].qpc_us : 0ull;
    if (pub_us == 0ull || ack_us <= pub_us) { return; }
    const uint64_t d = ack_us - pub_us;
    if (d > 500000ull) { return; }                       // 陈旧/异常值不喂 EMA
    g_credit.note_link_us(static_cast<uint32_t>(d));
}

// 发布（或记录拷贝）前等 credit。true = 继续；false = 超时，调用方**丢这一帧**。
// 注意：mode 2（CMD_OPEN）的拷贝发生在 on_record，那里必须用同一个闸门，
// 否则“先覆盖槽、后判断 credit”就是 §26.14-3（重影）。
bool credit_allow_publish() {
    if (!credit_live()) { return true; }
    if (!g_credit.must_wait(g_seq, g_sync->df_presented_seq)) {
        g_sync->df_credit_inflight = g_credit.limit();
        return true;
    }
    const uint64_t t0 = qpc_us_now();
    bool timed_out = true;
    for (;;) {
        if (!g_credit.must_wait(g_seq, g_sync->df_presented_seq)) { timed_out = false; break; }
        const uint64_t spent = qpc_us_now() - t0;
        if (spent >= mgpu::fg::kCreditWaitTimeoutUs) { break; }
        // 5ms 一步（不是 50ms）：保证一次等待封顶 ≈50ms。实测用 50ms 一步会拖到 100ms，
        // 12 次/秒就把游戏钉到 12Hz（T3）。
        const uint32_t step_ms = static_cast<uint32_t>(
            (mgpu::fg::kCreditWaitTimeoutUs - spent + 999ull) / 1000ull);
        HANDLE ev = credit_ack_event();
        if (ev != nullptr) {
            (void)WaitForSingleObject(ev, (step_ms < 5u) ? step_ms : 5u);
        } else {
            Sleep((step_ms < 5u) ? step_ms : 5u);
        }
    }
    const uint64_t spent = qpc_us_now() - t0;
    const uint32_t waited = static_cast<uint32_t>(spent > 0xFFFFFFFFull ? 0xFFFFFFFFull : spent);
    g_credit.note_wait(waited, timed_out);
    g_credit_wait_us_last = waited;
    // 诊断回写（消费端 [v2] 打印 stall/inflight；§26.10）
    g_sync->df_credit_inflight = g_credit.limit();
    g_sync->df_credit_wait_us  = waited;
    g_sync->df_credit_stall    = static_cast<uint32_t>(g_credit.stats().stalls);
    return !timed_out;
}

// 每秒一行 credit 自检（生产者日志；与 [rate]/[v2] 对照用）。
void credit_log_1s(uint64_t now_ms) {
    if (!g_credit_on || g_sync == nullptr) { return; }
    if (now_ms - g_credit_last_log_ms < 1000ull) { return; }
    g_credit_last_log_ms = now_ms;
    char b[256];
    std::snprintf(b, sizeof(b),
        "credit: live=%d inflight=%u link=%uus stall=%llu waits=%llu wait_last=%uus"
        " consumed=%llu head=%llu wait_avg=%uus lead=%llu meta_skip=%llu dead=%d row=%u",
        credit_live() ? 1 : 0, g_credit.limit(), g_credit.link_us(),
        static_cast<unsigned long long>(g_credit.stats().stalls),
        static_cast<unsigned long long>(g_credit.stats().waits), g_credit_wait_us_last,
        static_cast<unsigned long long>(g_sync->df_presented_seq),
        static_cast<unsigned long long>(g_seq), g_credit.wait_us_avg(),
        static_cast<unsigned long long>(
            (g_seq > g_sync->df_presented_seq) ? (g_seq - g_sync->df_presented_seq) : 0ull),
        static_cast<unsigned long long>(g_credit_meta_skip),
        (g_credit_dead || g_credit_starve) ? 1 : 0, g_credit.stall_row());
    dbg(b);
}

bool ensure_queues() {
    if (g_copyq) { return true; }
    D3D12_COMMAND_QUEUE_DESC qd{}; qd.Type = D3D12_COMMAND_LIST_TYPE_DIRECT;
    if (FAILED(g_dev->CreateCommandQueue(&qd, IID_PPV_ARGS(&g_copyq)))) { return false; }
    if (FAILED(g_dev->CreateCommandAllocator(qd.Type, IID_PPV_ARGS(&g_alloc)))) { return false; }
    if (FAILED(g_dev->CreateCommandList(0, qd.Type, g_alloc.Get(), nullptr, IID_PPV_ARGS(&g_list)))) { return false; }
    g_list->Close();
    if (FAILED(g_dev->CreateFence(0, D3D12_FENCE_FLAG_NONE, IID_PPV_ARGS(&g_frame_fence)))) { return false; }
    return true;
}

static int fmt_family(DXGI_FORMAT f) {
    switch (f) {
    case DXGI_FORMAT_R32_TYPELESS:
    case DXGI_FORMAT_R32_FLOAT:
    case DXGI_FORMAT_D32_FLOAT: return 32;
    default: return static_cast<int>(f);
    }
}
static bool copy_formats_ok(DXGI_FORMAT a, DXGI_FORMAT b) { return fmt_family(a) == fmt_family(b); }
// ---- UI 支撑域合成（干净重写）--------------------------------------------
// P（backbuffer，含 UI）与 H（HUDless）都在渲染卡上：支撑 = |P-H| > 阈值；
// 只把“支撑区的 HUDless 像素”写进小流（R10，alpha=1 标记支撑）。消费端用 WGC
// 颜色 + 该 patch 重建 HUDless —— 不传整帧颜色/HUDless。
ComPtr<ID3D12RootSignature> g_srs;
ComPtr<ID3D12DescriptorHeap> g_sheap;
ComPtr<ID3D12PipelineState> g_spso;
ComPtr<ID3D12Resource> g_ui_local;   // 本地 R10（UAV 写），再拷进跨卡槽
uint32_t g_ui_w = 0, g_ui_h = 0;

bool ensure_synth() {
    if (g_spso) { return true; }
    // 本地 UAV 目标（跨卡槽不能带 UAV；synth 先写这里，再拷进槽）。
    if (!g_ui_local) {
        D3D12_RESOURCE_DESC rd{};
        rd.Dimension = D3D12_RESOURCE_DIMENSION_TEXTURE2D;
        rd.Width = g_ui_w; rd.Height = g_ui_h;
        rd.DepthOrArraySize = 1; rd.MipLevels = 1;
        rd.Format = DXGI_FORMAT_R10G10B10A2_UNORM;
        rd.SampleDesc.Count = 1;
        rd.Layout = D3D12_TEXTURE_LAYOUT_UNKNOWN;
        rd.Flags = D3D12_RESOURCE_FLAG_ALLOW_UNORDERED_ACCESS;
        D3D12_HEAP_PROPERTIES hp{}; hp.Type = D3D12_HEAP_TYPE_DEFAULT;
        hp.CreationNodeMask = 1; hp.VisibleNodeMask = 1;
        if (FAILED(g_dev->CreateCommittedResource(&hp, D3D12_HEAP_FLAG_NONE, &rd,
                D3D12_RESOURCE_STATE_COMMON, nullptr, IID_PPV_ARGS(&g_ui_local)))) {
            dbg("synth: local ui alloc fail"); return false;
        }
    }
    D3D12_DESCRIPTOR_RANGE range{};
    range.RangeType = D3D12_DESCRIPTOR_RANGE_TYPE_SRV;
    range.NumDescriptors = 2; range.BaseShaderRegister = 0;
    D3D12_ROOT_PARAMETER params[2]{};
    params[0].ParameterType = D3D12_ROOT_PARAMETER_TYPE_32BIT_CONSTANTS;
    params[0].Constants.Num32BitValues = 3; params[0].Constants.ShaderRegister = 0;
    params[1].ParameterType = D3D12_ROOT_PARAMETER_TYPE_DESCRIPTOR_TABLE;
    params[1].DescriptorTable.NumDescriptorRanges = 1;
    params[1].DescriptorTable.pDescriptorRanges = &range;
    D3D12_ROOT_SIGNATURE_DESC rsd{}; rsd.NumParameters = 2; rsd.pParameters = params;
    ComPtr<ID3DBlob> sig, err;
    if (FAILED(D3D12SerializeRootSignature(&rsd, D3D_ROOT_SIGNATURE_VERSION_1, &sig, &err))) { return false; }
    if (FAILED(g_dev->CreateRootSignature(0, sig->GetBufferPointer(), sig->GetBufferSize(),
                                          IID_PPV_ARGS(&g_srs)))) { return false; }
    D3D12_DESCRIPTOR_HEAP_DESC hd{};
    hd.Type = D3D12_DESCRIPTOR_HEAP_TYPE_CBV_SRV_UAV;
    hd.NumDescriptors = 3; hd.Flags = D3D12_DESCRIPTOR_HEAP_FLAG_SHADER_VISIBLE;
    if (FAILED(g_dev->CreateDescriptorHeap(&hd, IID_PPV_ARGS(&g_sheap)))) { return false; }
    // P2-3：构建期 CSO（shaders/ui_synth.cso）；发布不 D3DCompile。
    void* raw = nullptr;
    const char* how = nullptr;
    if (!mgpu::fg::pso_from_cso_or_dev(g_dev, g_srs.Get(), "ui_synth",
                                       "shaders/ui_synth.hlsl", "main", &raw, &how)) {
        dbg("synth: pso unavailable (cso missing / dev compile off)");
        return false;
    }
    g_spso.Attach(static_cast<ID3D12PipelineState*>(raw));
    char b[96]; std::snprintf(b, sizeof(b), "synth: pso=%s", (how != nullptr) ? how : "?");
    dbg(b);
    return true;
}

void synth_patch(ID3D12GraphicsCommandList* cl, ID3D12Resource* P, ID3D12Resource* Hs,
                 ID3D12Resource* out, uint32_t w, uint32_t h) {
    if (cl == nullptr || P == nullptr || Hs == nullptr || out == nullptr || !ensure_synth()) { return; }
    const auto inc = g_dev->GetDescriptorHandleIncrementSize(D3D12_DESCRIPTOR_HEAP_TYPE_CBV_SRV_UAV);
    D3D12_CPU_DESCRIPTOR_HANDLE cpu = g_sheap->GetCPUDescriptorHandleForHeapStart();
    D3D12_SHADER_RESOURCE_VIEW_DESC sv{};
    sv.ViewDimension = D3D12_SRV_DIMENSION_TEXTURE2D;
    sv.Shader4ComponentMapping = D3D12_DEFAULT_SHADER_4_COMPONENT_MAPPING;
    sv.Texture2D.MipLevels = 1;
    sv.Format = DXGI_FORMAT_UNKNOWN;   // 用资源自身格式（P 可能是 R10 或 RGBA8）
    g_dev->CreateShaderResourceView(P, &sv, cpu);
    D3D12_CPU_DESCRIPTOR_HANDLE c2 = cpu; c2.ptr += inc;
    g_dev->CreateShaderResourceView(Hs, &sv, c2);
    D3D12_UNORDERED_ACCESS_VIEW_DESC uv{};
    uv.Format = DXGI_FORMAT_R10G10B10A2_UNORM;
    uv.ViewDimension = D3D12_UAV_DIMENSION_TEXTURE2D;
    D3D12_CPU_DESCRIPTOR_HANDLE c3 = c2; c3.ptr += inc;
    g_dev->CreateUnorderedAccessView(out, nullptr, &uv, c3);
    ID3D12DescriptorHeap* heaps[1] = { g_sheap.Get() };
    cl->SetDescriptorHeaps(1, heaps);
    cl->SetComputeRootSignature(g_srs.Get());
    cl->SetPipelineState(g_spso.Get());
    const uint32_t params[3] = { w, h, 0u };   // 阈值 0 -> 任何差异都算支撑（保守）
    cl->SetComputeRoot32BitConstants(0, 3, params, 0);
    cl->SetComputeRootDescriptorTable(1, g_sheap->GetGPUDescriptorHandleForHeapStart());
    cl->Dispatch((w + 7u) / 8u, (h + 7u) / 8u, 1);
    D3D12_RESOURCE_BARRIER u{};
    u.Type = D3D12_RESOURCE_BARRIER_TYPE_UAV;
    u.UAV.pResource = out;
    cl->ResourceBarrier(1, &u);
}



bool ensure_slots_impl(uint32_t w, uint32_t h, DXGI_FORMAT mvf, DXGI_FORMAT df) {
    if (w == 0 || h == 0 || g_dev == nullptr) { return false; }
    if (g_heap && g_slw == w && g_slh == h && g_hmvf == mvf && g_hdf == df) { return true; }
    // 重建：先释放旧的映射/堆/槽（consumer 若还持有旧句柄，会在看到 anchor
    // generation 变化后重开；旧对象由 consumer 的最后引用释放）。
    if (g_c != nullptr) { UnmapViewOfFile(g_c); g_c = nullptr; }
    if (g_map != nullptr) { CloseHandle(g_map); g_map = nullptr; }
    g_heap.Reset();
    for (int i = 0; i < N; ++i) {
        if (g_slot[i].mv_h != nullptr) { CloseHandle(g_slot[i].mv_h); g_slot[i].mv_h = nullptr; }
        if (g_slot[i].dp_h != nullptr) { CloseHandle(g_slot[i].dp_h); g_slot[i].dp_h = nullptr; }
        if (g_slot[i].fe_h != nullptr) { CloseHandle(g_slot[i].fe_h); g_slot[i].fe_h = nullptr; }
        g_slot[i] = Slot{};
        g_fv[i] = 0;
    }
    g_cmd_open_pending = false;
    uint32_t slots = xm::kMaxSlots;
    {
        // kernel-depth：producer 槽环深度 = 在飞 publication 上限。
        // ★ 我们的 producer **没有实现“等消费者 ack 才复用槽”的 credit**，
        //   所以槽太浅时会在 consumer copy 之前被覆盖 → MV/颜色错帧（实测 slots=4 出现严重重影）。
        //   因此默认仍用 16（安全）；想验证 Little 定律必须同时实现 credit。
        //   MGPU_XM_SLOTS=N 仅供不带 credit 的实验/取证。
        const char* ss = std::getenv("MGPU_XM_SLOTS");
        if (ss != nullptr) {
            const int n = std::atoi(ss);
            if (n >= 2 && n <= static_cast<int>(xm::kMaxSlots)) {
                slots = static_cast<uint32_t>(n);
            }
        }
        uint32_t k = 2u;
        if (g_sync != nullptr && g_sync->pace.valid == mgpu::kDfPaceClockValid &&
            g_sync->pace.k >= 1u) {
            k = g_sync->pace.k;
        }
        const int little = 1 + static_cast<int>(std::ceil(35.0 / (static_cast<double>(k) * (1000.0 / 120.0))));
        char lb[128];
        std::snprintf(lb, sizeof(lb), "slots: using %u (little-law recommends %d; credit not implemented)",
                      slots, little);
        dbg(lb);
    }
    g_ui_w = w; g_ui_h = h;
    g_codec_on = env_bool("MGPU_CODEC", false);   // 按值解析：`MGPU_CODEC=0` 不再误开
    // §27.7 **全部走码流**（MV 也压缩，lock_frame 验证过的高性能方案）
    const bool codec_depth = g_codec_on;
    const bool codec_mv    = g_codec_on;

    // P2-9：几何/槽数由 stream_plan 决定（16 槽、UI 短环、needs_rebuild 可见）。
    xm::LayoutRequest lreq{};
    lreq.transport_slots = slots;
    lreq.ui_slots = 4;
    lreq.ui_patch = g_ui_patch;
    lreq.mv_percent = g_mv_percent;
    lreq.depth_percent = g_depth_percent;
    lreq.codec_depth = codec_depth;
    g_layout = xm::plan_layout(w, h, lreq);
    if (!g_layout.ok) {
        char b[160];
        std::snprintf(b, sizeof(b), "slots: layout failed (%s)", g_layout.error);
        dbg(b);
        return false;
    }

    // 物理槽大小：layout 与驱动分配取大者（plan 用 bpp 估算；驱动可能更大）。
    // offset 仍按 64K 递增，保证不重叠。
    // §27.15 XeFG 只接受**具体格式 + UNKNOWN 布局 + 无 cross-adapter 标志**的资源。
    //   槽原先按 typeless / ROW_MAJOR / ALLOW_CROSS_ADAPTER 放置，tag 进 XeFG 直接 -4。
    //   生产者与消费者**必须用同一描述符**（消费者从 streams[].format 读回具体格式）。
    auto concrete = [](DXGI_FORMAT f) -> DXGI_FORMAT {
        switch (f) {
        case DXGI_FORMAT_R16G16_TYPELESS: return DXGI_FORMAT_R16G16_FLOAT;
        case DXGI_FORMAT_R32_TYPELESS:    return DXGI_FORMAT_R32_FLOAT;
        case DXGI_FORMAT_D32_FLOAT:       return DXGI_FORMAT_R32_FLOAT;   // 不需要 DSV
        default: return f;
        }
    };
    const DXGI_FORMAT mvf_c = concrete(mvf);
    const DXGI_FORMAT df_c  = concrete(df);
    // §27.17 传输降尺寸（默认 67% = 2/3，等价 "150%" 配置）：
    //   MV/Depth 槽按比例缩小，消费者侧再用 mv_depth_upscale 放大回输出尺寸，
    //   跨进程拷贝带宽按比例平方下降（2/3 -> 4/9）。
    static uint32_t g_scale_pct = 0u;
    if (g_scale_pct == 0u) {
        g_scale_pct = 67u;
        if (const char* e = std::getenv("MGPU_MV_SCALE_PCT")) {
            const int v = std::atoi(e);
            if (v >= 25 && v <= 100) { g_scale_pct = static_cast<uint32_t>(v); }
        }
        char sb[96];
        std::snprintf(sb, sizeof(sb), "slots: mv/depth scale = %u%% (of render size)", g_scale_pct);
        dbg(sb);
    }
    const uint32_t w_s = (g_scale_pct >= 100u) ? w
        : static_cast<uint32_t>(std::max<int64_t>(1, (static_cast<int64_t>(w) * g_scale_pct) / 100));
    const uint32_t h_s = (g_scale_pct >= 100u) ? h
        : static_cast<uint32_t>(std::max<int64_t>(1, (static_cast<int64_t>(h) * g_scale_pct) / 100));
    // §27.15d 实测：共享堆上只能放 ROW_MAJOR + ALLOW_CROSS_ADAPTER 的纹理
    //   （UNKNOWN 布局 4K 下 CreatePlacedResource 直接失败，与对齐无关）。
    //   本次唯一改动是「格式」：typeless -> 具体格式。偏移/槽大小仍按驱动 Alignment 排布。
    auto align_up = [](uint64_t x, uint64_t a) { return (a <= 1ull) ? x : ((x + a - 1ull) / a) * a; };
    uint64_t al_mv = 65536ull, al_dp = 65536ull, al_ui = 65536ull, al_dh = 65536ull;
    auto alloc_al = [&](DXGI_FORMAT f, uint64_t* out_align) -> uint64_t {
        D3D12_RESOURCE_DESC rd{};
        rd.Dimension = D3D12_RESOURCE_DIMENSION_TEXTURE2D; rd.Width = w; rd.Height = h;
        rd.DepthOrArraySize = 1; rd.MipLevels = 1; rd.Format = f; rd.SampleDesc.Count = 1;
        rd.Layout = D3D12_TEXTURE_LAYOUT_ROW_MAJOR;   // 共享堆强制要求（与 cross-adapter 成对）
        rd.Flags = D3D12_RESOURCE_FLAG_ALLOW_CROSS_ADAPTER;
        const D3D12_RESOURCE_ALLOCATION_INFO ai = g_dev->GetResourceAllocationInfo(0, 1, &rd);
        uint64_t a = (ai.Alignment > 65536ull) ? ai.Alignment : 65536ull;
        if (a & (a - 1ull)) { a = 65536ull; }        // 只接受 2 的幂；否则退回 64K
        if (out_align != nullptr) { *out_align = a; }
        return align_up(ai.SizeInBytes, a);
    };
    const uint64_t mv_slot = codec_mv
        ? xm::align64k(mgpu::fg::LosslessCodecGpu::bytes(w, h))
        : ((alloc_al(mvf_c, &al_mv) > g_layout.streams[xm::kStreamMv].slot_bytes)
               ? align_up(alloc_al(mvf_c, &al_mv), al_mv)
               : align_up(g_layout.streams[xm::kStreamMv].slot_bytes, al_mv));
    const uint64_t dp_slot = codec_depth
        ? xm::align64k(mgpu::fg::LosslessCodecGpu::bytes(w, h))
        : ((alloc_al(df_c, &al_dp) > g_layout.streams[xm::kStreamDepth].slot_bytes)
               ? align_up(alloc_al(df_c, &al_dp), al_dp)
               : align_up(g_layout.streams[xm::kStreamDepth].slot_bytes, al_dp));
    const bool ui_on = g_layout.streams[xm::kStreamUi].slots != 0u;
    const uint32_t ui_slots = ui_on ? g_layout.streams[xm::kStreamUi].slots : 0u;
    const bool codec_ui = ui_on && g_codec_on;   // §27.9 UI 支撑域也走无损码流
    const uint64_t ui_slot = !ui_on ? 0ull
        : (codec_ui ? xm::align64k(mgpu::fg::LosslessCodecGpu::bytes(w, h))
                    : align_up(alloc_al(DXGI_FORMAT_R10G10B10A2_UNORM, &al_ui), al_ui));
    const uint64_t dh_slot = 0;   // HUDLESS 不传（支撑域 patch 取代）

    const uint64_t mv_off = align_up(xm::align64k(xm::kDataStart), al_mv);
    const uint64_t dp_off = align_up(mv_off + slots * mv_slot, al_dp);
    const uint64_t ui_off = align_up(dp_off + slots * dp_slot, al_ui);
    const uint64_t total   = ui_on ? (ui_off + ui_slots * ui_slot) : ui_off;
    {
        char ab[160];
        std::snprintf(ab, sizeof(ab), "slots: align mv=%llu dp=%llu ui=%llu slot mv=%llu dp=%llu",
                      static_cast<unsigned long long>(al_mv), static_cast<unsigned long long>(al_dp),
                      static_cast<unsigned long long>(al_ui),
                      static_cast<unsigned long long>(mv_slot), static_cast<unsigned long long>(dp_slot));
        dbg(ab);
    }
    char data_name[80]{};
    ++g_gen;
    std::snprintf(data_name, sizeof(data_name), "Local\\mgpu_xessmfg_v1_p%lu_g%u",
                  static_cast<unsigned long>(GetCurrentProcessId()), g_gen);
    g_map = CreateFileMappingA(INVALID_HANDLE_VALUE, nullptr, PAGE_READWRITE, 0,
                               static_cast<DWORD>(total), data_name);
    if (g_map == nullptr) { dbg("slots: map fail"); return false; }
    g_c = static_cast<xm::XmControl*>(MapViewOfFile(g_map, FILE_MAP_ALL_ACCESS, 0, 0, static_cast<SIZE_T>(total)));
    if (g_c == nullptr) { dbg("slots: view fail"); return false; }
    g_c->magic = xm::kMagic; g_c->version = xm::kVersion; g_c->flavor = xm::kFlavor;
    g_c->slots = slots; g_c->stream_count = xm::kMaxStreams;
    g_c->mapping_size = total; g_c->producer_pid = GetCurrentProcessId();
    {
        char lb[160];
        std::snprintf(lb, sizeof(lb), "layout: ctl=%zu frame=%zu puboff=%zu",
                      sizeof(xm::XmControl), sizeof(xm::XmFrameShared),
                      static_cast<size_t>(offsetof(xm::XmControl, frames_published)));
        dbg(lb);
    }
    g_c->generation = 1u;
    g_c->streams[xm::kStreamMv].offset = mv_off;
    g_c->streams[xm::kStreamMv].slot_size = mv_slot;
    g_c->streams[xm::kStreamMv].slot_w = w_s; g_c->streams[xm::kStreamMv].slot_h = h_s;
    g_c->streams[xm::kStreamMv].slots = slots;
    g_c->streams[xm::kStreamMv].width = w_s; g_c->streams[xm::kStreamMv].height = h_s;
    g_c->streams[xm::kStreamMv].format = static_cast<uint32_t>(codec_mv ? mvf : mvf_c);
    g_c->streams[xm::kStreamDepth].offset = dp_off;
    g_c->streams[xm::kStreamDepth].slot_size = dp_slot;
    g_c->streams[xm::kStreamDepth].slot_w = w_s; g_c->streams[xm::kStreamDepth].slot_h = h_s;
    g_c->streams[xm::kStreamDepth].slots = slots;
    g_c->streams[xm::kStreamDepth].width = w_s; g_c->streams[xm::kStreamDepth].height = h_s;
    g_c->streams[xm::kStreamDepth].format = static_cast<uint32_t>(codec_depth ? df : df_c);
    g_c->streams[xm::kStreamMv].codec = codec_mv ? 1u : 0u;
    g_c->streams[xm::kStreamDepth].codec = codec_depth ? 1u : 0u;
    g_c->streams[xm::kStreamUi].offset = ui_on ? ui_off : 0ull;
    g_c->streams[xm::kStreamUi].slot_size = ui_slot;
    g_c->streams[xm::kStreamUi].slot_w = w; g_c->streams[xm::kStreamUi].slot_h = h;
    g_c->streams[xm::kStreamUi].slots = ui_slots; g_c->streams[xm::kStreamUi].width = w;
    g_c->streams[xm::kStreamUi].height = h; g_c->streams[xm::kStreamUi].format = (uint32_t)DXGI_FORMAT_R10G10B10A2_UNORM;
    g_c->streams[xm::kStreamUi].codec = codec_ui ? 1u : 0u;
    g_c->streams[xm::kStreamHudless].offset = 0;

    g_c->streams[xm::kStreamHudless].slot_size = dh_slot;
    g_c->streams[xm::kStreamHudless].slot_w = w; g_c->streams[xm::kStreamHudless].slot_h = h;
    g_c->streams[xm::kStreamHudless].slots = 0; g_c->streams[xm::kStreamHudless].width = w;
    g_c->streams[xm::kStreamHudless].height = h; g_c->streams[xm::kStreamHudless].format = (uint32_t)DXGI_FORMAT_R10G10B10A2_UNORM;
    Microsoft::WRL::ComPtr<ID3D12Device3> d3;
    if (FAILED(g_dev->QueryInterface(IID_PPV_ARGS(&d3))) || !d3) { dbg("slots: no dev3"); return false; }
    if (FAILED(d3->OpenExistingHeapFromFileMapping(g_map, IID_PPV_ARGS(&g_heap)))) { dbg("slots: open heap fail"); return false; }
    Microsoft::WRL::ComPtr<ID3D12Device1> d1;
    if (FAILED(g_dev->QueryInterface(IID_PPV_ARGS(&d1))) || !d1) { dbg("slots: no dev1"); return false; }
    for (uint32_t i = 0; i < slots; ++i) {
        auto place = [&](uint64_t off, DXGI_FORMAT f, ComPtr<ID3D12Resource>& r, const char* kind) -> bool {
            D3D12_RESOURCE_DESC rd{};
            rd.Dimension = D3D12_RESOURCE_DIMENSION_TEXTURE2D; rd.Width = w_s; rd.Height = h_s;
            rd.DepthOrArraySize = 1; rd.MipLevels = 1; rd.Format = f; rd.SampleDesc.Count = 1;
            // §27.15d 共享堆强制 ROW_MAJOR + ALLOW_CROSS_ADAPTER（二者必须成对）；
            //   本次只改「格式」：typeless -> 具体格式。
            rd.Layout = D3D12_TEXTURE_LAYOUT_ROW_MAJOR;   // 共享堆强制要求（与 cross-adapter 成对）
            rd.Flags = D3D12_RESOURCE_FLAG_ALLOW_CROSS_ADAPTER;
            if (FAILED(g_dev->CreatePlacedResource(g_heap.Get(), off, &rd, D3D12_RESOURCE_STATE_COMMON,
                                                   nullptr, IID_PPV_ARGS(&r)))) {
                dbg(kind); return false;
            }
            return true;
        };
        if (codec_mv) {
            D3D12_RESOURCE_DESC bd{};
            bd.Dimension = D3D12_RESOURCE_DIMENSION_BUFFER;
            bd.Width = mv_slot; bd.Height = 1; bd.DepthOrArraySize = 1; bd.MipLevels = 1;
            bd.Format = DXGI_FORMAT_UNKNOWN; bd.SampleDesc.Count = 1;
            bd.Layout = D3D12_TEXTURE_LAYOUT_ROW_MAJOR;
            bd.Flags = D3D12_RESOURCE_FLAG_ALLOW_CROSS_ADAPTER | D3D12_RESOURCE_FLAG_ALLOW_UNORDERED_ACCESS;
            if (FAILED(g_dev->CreatePlacedResource(g_heap.Get(),
                    g_c->streams[xm::kStreamMv].offset + static_cast<uint64_t>(i) * mv_slot,
                    &bd, D3D12_RESOURCE_STATE_COMMON, nullptr, IID_PPV_ARGS(&g_slot[i].mv)))) {
                dbg("slots: place mv buf fail"); return false;
            }
        } else if (!place(g_c->streams[xm::kStreamMv].offset + static_cast<uint64_t>(i) * mv_slot, mvf_c, g_slot[i].mv, "slots: place mv fail")) return false;
        if (codec_depth) {
            D3D12_RESOURCE_DESC bd{};
            bd.Dimension = D3D12_RESOURCE_DIMENSION_BUFFER;
            bd.Width = dp_slot; bd.Height = 1; bd.DepthOrArraySize = 1; bd.MipLevels = 1;
            bd.Format = DXGI_FORMAT_UNKNOWN; bd.SampleDesc.Count = 1;
            bd.Layout = D3D12_TEXTURE_LAYOUT_ROW_MAJOR;
            bd.Flags = D3D12_RESOURCE_FLAG_ALLOW_CROSS_ADAPTER | D3D12_RESOURCE_FLAG_ALLOW_UNORDERED_ACCESS;
            if (FAILED(g_dev->CreatePlacedResource(g_heap.Get(),
                    g_c->streams[xm::kStreamDepth].offset + static_cast<uint64_t>(i) * dp_slot,
                    &bd, D3D12_RESOURCE_STATE_COMMON, nullptr, IID_PPV_ARGS(&g_slot[i].dp)))) {
                dbg("slots: place dp buf fail"); return false;
            }
        } else if (!place(g_c->streams[xm::kStreamDepth].offset + static_cast<uint64_t>(i) * dp_slot, df_c, g_slot[i].dp, "slots: place dp fail")) return false;
        if (FAILED(g_dev->CreateFence(0, D3D12_FENCE_FLAG_SHARED | D3D12_FENCE_FLAG_SHARED_CROSS_ADAPTER, IID_PPV_ARGS(&g_slot[i].fence)))) { dbg("slots: fence create fail"); return false; }
        if (FAILED(d1->CreateSharedHandle(g_slot[i].fence.Get(), nullptr, GENERIC_ALL, nullptr, &g_slot[i].fe_h))) { dbg("slots: fence handle fail"); return false; }
        {
            D3D12_RESOURCE_DESC rd{};
            rd.Dimension = D3D12_RESOURCE_DIMENSION_TEXTURE2D; rd.Width = w; rd.Height = h;
            rd.DepthOrArraySize = 1; rd.MipLevels = 1; rd.SampleDesc.Count = 1;
            rd.Layout = D3D12_TEXTURE_LAYOUT_ROW_MAJOR;   // 共享堆强制要求（与 cross-adapter 成对）
            rd.Flags = D3D12_RESOURCE_FLAG_ALLOW_CROSS_ADAPTER;
            rd.Format = DXGI_FORMAT_R10G10B10A2_UNORM;
            if (i >= ui_slots) { /* 超出 UI 环容量：跳过 */ }
            else if (codec_ui && FAILED([&]() {
                D3D12_RESOURCE_DESC bd{};
                bd.Dimension = D3D12_RESOURCE_DIMENSION_BUFFER;
                bd.Width = ui_slot; bd.Height = 1; bd.DepthOrArraySize = 1; bd.MipLevels = 1;
                bd.Format = DXGI_FORMAT_UNKNOWN; bd.SampleDesc.Count = 1;
                bd.Layout = D3D12_TEXTURE_LAYOUT_ROW_MAJOR;
                bd.Flags = D3D12_RESOURCE_FLAG_ALLOW_CROSS_ADAPTER | D3D12_RESOURCE_FLAG_ALLOW_UNORDERED_ACCESS;
                return g_dev->CreatePlacedResource(g_heap.Get(),
                    g_c->streams[xm::kStreamUi].offset + static_cast<uint64_t>(i) * ui_slot,
                    &bd, D3D12_RESOURCE_STATE_COMMON, nullptr, IID_PPV_ARGS(&g_slot[i].ui));
            }())) {
                static bool told_ui = false;
                if (!told_ui) { told_ui = true; dbg("slots: place ui buf fail (patch disabled)"); }
                g_c->streams[xm::kStreamUi].slot_size = 0;
                g_c->streams[xm::kStreamUi].slots = 0;
            }
            else if (!codec_ui && FAILED(g_dev->CreatePlacedResource(g_heap.Get(),
                    g_c->streams[xm::kStreamUi].offset + static_cast<uint64_t>(i) * ui_slot,
                    &rd, D3D12_RESOURCE_STATE_COMMON, nullptr, IID_PPV_ARGS(&g_slot[i].ui)))) {
                static bool told_ui = false;
                if (!told_ui) { told_ui = true; dbg("slots: place ui fail (patch disabled)"); }
                g_c->streams[xm::kStreamUi].slot_size = 0;
                g_c->streams[xm::kStreamUi].slots = 0;
            }
            rd.Format = DXGI_FORMAT_R10G10B10A2_UNORM;
            // HUDless 流默认不发布（dh_slot == 0）：**不能**在 offset 0 放置资源，
            // 否则会盖住 XmControl 控制块（12.2.1 的 kDataStart 事故）。
            if (dh_slot != 0ull && g_c->streams[xm::kStreamHudless].slots != 0u &&
                i < g_c->streams[xm::kStreamHudless].slots) {
                if (FAILED(g_dev->CreatePlacedResource(g_heap.Get(),
                        g_c->streams[xm::kStreamHudless].offset + static_cast<uint64_t>(i) * dh_slot,
                        &rd, D3D12_RESOURCE_STATE_COMMON, nullptr, IID_PPV_ARGS(&g_slot[i].dh)))) {
                    dbg("slots: place hudless fail"); return false;
                }
            }
        }
        g_slot[i].w = w_s; g_slot[i].h = h_s; g_slot[i].mvf = mvf; g_slot[i].df = df;
        g_c->fence_forward[i] = static_cast<uint64_t>(reinterpret_cast<uintptr_t>(g_slot[i].fe_h));
    }
    g_slw = w; g_slh = h; g_hmvf = mvf; g_hdf = df;
    // anchor：固定名的小映射，指向 current data mapping（generation 最后写）。
    if (g_anchor_map == nullptr) {
        g_anchor_map = CreateFileMappingA(INVALID_HANDLE_VALUE, nullptr, PAGE_READWRITE, 0,
                                          sizeof(xm::XmAnchor), xm::kAnchorName);
        if (g_anchor_map != nullptr) {
            g_anchor = static_cast<xm::XmAnchor*>(
                MapViewOfFile(g_anchor_map, FILE_MAP_ALL_ACCESS, 0, 0, sizeof(xm::XmAnchor)));
        }
    }
    if (g_anchor != nullptr) {
        g_anchor->magic = xm::kMagic;
        g_anchor->version = xm::kVersion;
        std::snprintf(g_anchor->data_name, sizeof(g_anchor->data_name), "%s", data_name);
        g_anchor->width = w; g_anchor->height = h; g_anchor->slots = slots;
        MemoryBarrier();
        g_anchor->generation = g_gen;   // release-ish：最后写
    }
    dbg("slots: ok");
    return true;
}

// 验证版结论：OpenExistingHeapFromFileMapping + 放置必须在工作线程做。在标题的
// Evaluate/渲染线程里做会长时间阻塞并导致崩溃（PBZ 实测）。
volatile LONG g_slots_state = 0;  // 0=none 1=running 2=ok -1=fail

struct SlotInitArgs { ID3D12Device* dev; uint32_t w; uint32_t h; DXGI_FORMAT mvf; DXGI_FORMAT df; };

DWORD WINAPI slot_init_thread(void* p) {
    SlotInitArgs* a = static_cast<SlotInitArgs*>(p);
    if (a == nullptr) { return 1; }
    g_dev = a->dev;
    const bool ok = ensure_slots_impl(a->w, a->h, a->mvf, a->df);
    InterlockedExchange(&g_slots_state, ok ? 2 : -1);
    InterlockedExchange(&g_init_pending, 0);
    if (a->dev != nullptr) { a->dev->Release(); }
    delete a;
    return 0;
}

void start_slot_init(uint32_t w, uint32_t h, DXGI_FORMAT mvf, DXGI_FORMAT df) {
    auto* a = new SlotInitArgs{ g_dev, w, h, mvf, df };
    g_dev->AddRef();
    HANDLE th = CreateThread(nullptr, 0, &slot_init_thread, a, 0, nullptr);
    if (th != nullptr) { CloseHandle(th); }
    else { InterlockedExchange(&g_slots_state, -1); if (a->dev) { a->dev->Release(); } delete a; }
}

xm::XmFrameShared g_meta{};
D3D12_RESOURCE_STATES g_mvs = D3D12_RESOURCE_STATE_COMMON;
D3D12_RESOURCE_STATES g_dps = D3D12_RESOURCE_STATE_COMMON;

D3D12_RESOURCE_STATES to_state(uint32_t s) {
    return (s == 0xFFFFFFFFu) ? D3D12_RESOURCE_STATE_COMMON : static_cast<D3D12_RESOURCE_STATES>(s);
}

void MGPU_FG_CALL on_record(const MgpuFgFrame* f, void* /*user*/) {
    if (f == nullptr) { return; }
    auto* mv = static_cast<ID3D12Resource*>(f->stream[MGPU_FG_STREAM_MV].resource);
    auto* dp = static_cast<ID3D12Resource*>(f->stream[MGPU_FG_STREAM_DEPTH].resource);
    if (mv == nullptr || dp == nullptr) { return; }
    if (g_dev == nullptr) {
        Microsoft::WRL::ComPtr<ID3D12Device> dv;
        if (SUCCEEDED(mv->GetDevice(IID_PPV_ARGS(&dv))) && dv) {
            g_dev = dv.Detach();
            char b[64]; std::snprintf(b, sizeof(b), "dev: from MV (not f->device)"); dbg(b);
        } else if (f->device != nullptr) {
            g_dev = static_cast<ID3D12Device*>(f->device);
            dbg("dev: from f->device");
        }
    }
    if (g_dev == nullptr) { return; }
    const D3D12_RESOURCE_DESC md = mv->GetDesc();
    const D3D12_RESOURCE_DESC dd = dp->GetDesc();
    if (md.Width != dd.Width || md.Height != dd.Height) { return; }
    static int rn = 0;
    if (rn < 5) { ++rn; char b[160]; std::snprintf(b, sizeof(b),
        "rec w=%u h=%u mvf=%u df=%u dev=%p", (unsigned)md.Width, (unsigned)md.Height,
        (unsigned)md.Format, (unsigned)dd.Format, (void*)g_dev); dbg(b); }
    // ★ 身份诊断（rec2）：把"标题自己声明的 render/output 尺寸 + mode + generation"
    //   和实际的 MV 资源一起打出来。用来判断 2560x1440 到底是
    //     (a) 另一个 NGX 特征（render=output=3840 但 MV=1440）还是
    //     (b) 真的 DLSS-Quality（render=2560、output=3840）。
    //   前 8 条全打，之后只在"元组变化"时打。
    {
        static int dn = 0;
        static uint32_t l_mw = 0, l_mh = 0, l_rw = 0, l_rh = 0, l_ow = 0, l_oh = 0;
        static uint32_t l_mode = 0xFFFFFFFFu, l_gen = 0xFFFFFFFFu;
        static void*    l_res = nullptr;
        const bool chg = (static_cast<uint32_t>(md.Width) != l_mw ||
                          static_cast<uint32_t>(md.Height) != l_mh ||
                          f->render_w != l_rw || f->render_h != l_rh ||
                          f->output_w != l_ow || f->output_h != l_oh ||
                          f->mode != l_mode || f->generation != l_gen || mv != l_res);
        if (dn < 8 || chg) {
            ++dn;
            char b[288];
            std::snprintf(b, sizeof(b),
                          "rec2: mv=%ux%u fmt=%u | render=%ux%u output=%ux%u mode=%u gen=%u"
                          " | dpid=%llu cmd=%p mvres=%p",
                          static_cast<unsigned>(md.Width), static_cast<unsigned>(md.Height),
                          static_cast<unsigned>(md.Format),
                          f->render_w, f->render_h, f->output_w, f->output_h,
                          f->mode, f->generation,
                          static_cast<unsigned long long>(f->present_id),
                          f->cmd_list, static_cast<void*>(mv));
            dbg(b);
            l_mw = static_cast<uint32_t>(md.Width); l_mh = static_cast<uint32_t>(md.Height);
            l_rw = f->render_w; l_rh = f->render_h; l_ow = f->output_w; l_oh = f->output_h;
            l_mode = f->mode; l_gen = f->generation; l_res = mv;
        }
    }
    const uint32_t rw = static_cast<uint32_t>(md.Width), rh = static_cast<uint32_t>(md.Height);
    const LONG st = InterlockedCompareExchange(&g_slots_state, 0, 0);
    // ★ DLSS 档位切换会改渲染分辨率。槽是按首帧尺寸放置的，如果继续往旧尺寸槽里
    //   CopyTextureRegion 新尺寸 -> 设备移除/游戏崩溃（22:35 实测）。这里直接停发
    //   记录（consumer 会回 1X），并提示需要重启 consumer；绝不越界拷贝。
    if (st == 2 && (rw != g_slw || rh != g_slh || md.Format != g_hmvf)) {
        // ★ 先判"变小"：那不是渲染尺寸变了，而是**另一个 NGX 特征**的记录上来了。
        //   实测 CP2077 用 DLAA（渲染=输出=3840x2160）时会交替收到 2560x1440 的 MV
        //   （=4K 的 DLSS-Quality 比例，来自 DLSS Ray Reconstruction/降噪那条链路）。
        //   那种记录对 FG 无用（我们的 colour 是 4K），**绝不能用它重建槽** ——
        //   否则每帧都触发 1GB 重排（历史：一局 175 次 + 与 publish 竞态导致崩溃）。
        if (rw <= g_slw && rh <= g_slh && md.Format == g_hmvf) {
            static uint32_t small_n = 0;
            ++small_n;
            if (small_n <= 5 || (small_n % 500u) == 0u) {
                char b[192];
                std::snprintf(b, sizeof(b),
                              "record: ignore %ux%u (slots at %ux%u) - other NGX feature, n=%u",
                              rw, rh, g_slw, g_slh, small_n);
                dbg(b);
            }
            // ★ 不要清 g_pending：同一游戏帧里我们可能已经收到过 4K 那份记录，
            //   这一份只是同帧的另一个特征；清了就等于把这一帧整帧丢掉（消费者饿死）。
            return;
        }
        // 只有**更大**的尺寸才是真的换了输出分辨率 -> 重建
        static uint32_t relayout_n = 0;
        char b[224];
        std::snprintf(b, sizeof(b),
                      "record: render size GROW %ux%u -> %ux%u (fmt %u->%u);"
                      " re-layout slots #%u (consumer reopens via anchor)",
                      g_slw, g_slh, rw, rh, (unsigned)g_hmvf, (unsigned)md.Format,
                      ++relayout_n);
        dbg(b);
        g_pending.valid = false;
        g_cmd_open_pending = false;
        // 异步按新尺寸重建槽/映射；期间停发记录（consumer 会回 1X）。
        if (InterlockedCompareExchange(&g_init_pending, 1, 0) == 0) {
            InterlockedExchange(&g_slots_state, 0);
            start_slot_init(rw, rh, md.Format, DXGI_FORMAT_R32_TYPELESS);
        }
        return;
    }
    if (st == 0) {
        if (InterlockedCompareExchange(&g_init_pending, 1, 0) == 0) {
            InterlockedExchange(&g_slots_state, 1);
            dbg("slots: init async");
            start_slot_init(rw, rh, md.Format, DXGI_FORMAT_R32_TYPELESS);
        }
        return;
    }
    if (st != 2) { return; }
    g_pending.valid = true; g_pending.mv = mv; g_pending.dp = dp;
    g_pending.w = static_cast<uint32_t>(md.Width); g_pending.h = static_cast<uint32_t>(md.Height);
    g_pending.mvf = md.Format; g_pending.df = dd.Format;
    g_mvs = to_state(f->stream[MGPU_FG_STREAM_MV].state);
    g_dps = to_state(f->stream[MGPU_FG_STREAM_DEPTH].state);
    // UI / HUDless：标题提供了就顺手带过去（尺寸必须与 MV 一致）。
    g_pending.ui = nullptr; g_pending.dh = nullptr;
    if (auto* ui = static_cast<ID3D12Resource*>(f->stream[MGPU_FG_STREAM_UI_COLOR].resource)) {
        const D3D12_RESOURCE_DESC ud = ui->GetDesc();
        if (ud.Width == md.Width && ud.Height == md.Height) {
            g_pending.ui = ui; g_pending.uif = ud.Format;
            g_pending.uis = to_state(f->stream[MGPU_FG_STREAM_UI_COLOR].state);
        }
    }
    if (auto* dh = static_cast<ID3D12Resource*>(f->stream[MGPU_FG_STREAM_HUDLESS].resource)) {
        const D3D12_RESOURCE_DESC hd = dh->GetDesc();
        if (hd.Width == md.Width && hd.Height == md.Height) {
            g_pending.dh = dh; g_pending.dhf = hd.Format;
            g_pending.dhs = to_state(f->stream[MGPU_FG_STREAM_HUDLESS].state);
        }
    }

    std::memset(&g_meta, 0, sizeof(g_meta));
    g_meta.frame_id = static_cast<uint32_t>(f->seq & 0xFFFu);
    g_meta.render_w = f->render_w; g_meta.render_h = f->render_h;
    g_meta.frame_key = f->seq; g_meta.qpc_ms = f->frame_qpc_ms;
    g_meta.jitter_x = f->jitter_x; g_meta.jitter_y = f->jitter_y;
    g_meta.mv_scale_x = f->mv_scale_x ? f->mv_scale_x : 1.0f;
    g_meta.mv_scale_y = f->mv_scale_y ? f->mv_scale_y : 1.0f;
    g_meta.near_plane = f->camera_near; g_meta.far_plane = f->camera_far;
    g_meta.vfov_rad = f->camera_fov_y;
    std::memcpy(g_meta.view_to_clip, f->view_to_clip, sizeof(g_meta.view_to_clip));
    uint32_t fl = 0;
    if (f->flags & MGPU_FG_FRAME_DEPTH_INVERTED) { fl |= xm::kFrameDepthInverted; }
    if (f->flags & MGPU_FG_FRAME_MV_ACTIVE)      { fl |= xm::kFrameMvActive; }
    if (f->flags & MGPU_FG_FRAME_MV_JITTERED)    { fl |= xm::kFrameMvJittered; }
    if (f->flags & MGPU_FG_FRAME_HI_RES_MV)      { fl |= xm::kFrameHiResMv; }
    if (f->flags & MGPU_FG_FRAME_HAS_CAMERA)     { fl |= xm::kFrameHasCamera; }
    if (f->flags & MGPU_FG_FRAME_HAS_MATRIX)     { fl |= xm::kFrameHasMatrix; }
    if (f->flags & MGPU_FG_FRAME_RESET_HISTORY)  { fl |= xm::kFrameResetHistory; }
    if (f->flags & MGPU_FG_FRAME_MV_INVERT_X)    { fl |= xm::kFrameMvInvertX; }
    if (f->flags & MGPU_FG_FRAME_MV_INVERT_Y)    { fl |= xm::kFrameMvInvertY; }
    g_meta.flags = fl;
    if (g_pending.ui != nullptr) { g_meta.flags |= xm::kFrameHasUi; }

    // P2-5：三时间戳的 begin（**上一帧 Present 之后** = 本帧开始）。
    // 原版帧首标记挂在游戏的 ExecuteCommandLists 上；用“上一次 present_us”近似，
    // 这样 work = end_work - begin ≈ 游戏自身的帧间隔（40fps -> 25ms -> k=3）。
    // 之前用 Evaluate 时刻，work 只有 3ms，k 永远停在 kmin=2。
    {
        const uint64_t now_us = qpc_us_now();
        g_ft.begin_us = (g_ft.present_us != 0ull && g_ft.present_us < now_us)
                            ? g_ft.present_us : now_us;
    }
    g_ft.frame_id  = static_cast<uint32_t>(g_seq & 0xFFFull);
    g_meta.frame_id = g_ft.frame_id;      // 与 marker 同源；发布时不再改

    // P2-8：相机（SL 代理写进跨 DLL 块）；没有相机就不动记录。
    if (open_camera() && g_cam != nullptr && g_cam->valid != 0u) {
        (void)mgpu::fg::fill_camera_frame(g_meta, *g_cam);
        static int cn = 0;
        if (cn < 3) { ++cn; dbg("camera: filled from sl block"); }
    }

    // P2-2：marker 盖章（MGPU_MARKER=1；只在 Evaluate 的 open list、格式支持时）。
    if (g_marker_on && g_dev != nullptr) {
        if (!mgpu::fg::marker_ready()) { (void)mgpu::fg::marker_init(g_dev); }
        auto* bb = static_cast<ID3D12Resource*>(f->stream[MGPU_FG_STREAM_BACKBUFFER].resource);
        const uint32_t bb_fmt = f->stream[MGPU_FG_STREAM_BACKBUFFER].format;
        if (bb != nullptr && f->cmd_list != nullptr && (f->flags & MGPU_FG_FRAME_CMD_OPEN)) {
            const uint32_t st = f->stream[MGPU_FG_STREAM_BACKBUFFER].state;
            const uint32_t state = (st == 0xFFFFFFFFu) ? 0u : st;
            const uint32_t bw = f->stream[MGPU_FG_STREAM_BACKBUFFER].width;
            const uint32_t bh = f->stream[MGPU_FG_STREAM_BACKBUFFER].height;
            (void)mgpu::fg::marker_stamp(f->cmd_list, bb, bb_fmt, state, g_meta, bw, bh);
        }
    }

    // P8 mode 2（CMD_OPEN）：在**游戏打开的 list** 上记录拷贝。
    // 好处：barrier/拷贝跟随游戏自己的提交顺序，不会跨队列改写游戏资源（黑块的根因）。
    g_cmd_open_pending = false;
    // 33：**Standalone（无消费者/已断连）不记录拷贝** —— 拷贝是重操作（在游戏自己的 list 上
    //     加 barrier + CopyTextureRegion），没有消费者时纯属浪费游戏 GPU 时间。连接态才拷。
    if (g_copy_mode == 2 && g_psess_engage && g_c != nullptr && g_dev != nullptr &&
        (f->flags & MGPU_FG_FRAME_CMD_OPEN) && f->cmd_list != nullptr &&
        g_c->streams[xm::kStreamDepth].codec == 0u) {
        // 26_CONSUMER_V2 §26.5：credit 必须在**写槽之前**判定（拷贝就是写槽）。
        // 超时 -> 本帧不拷贝、不发布（丢帧继续），把预算留给还没呈现的上一批。
        if (g_credit_on && !credit_allow_publish()) {
            g_credit_gated_seq = g_seq;   // 本帧已过闸（超时 -> 丢帧）
            g_credit_drop_frame = true;
            g_pending.valid = false;      // 没有待发布数据（api_present 会直接返回）
            static int cn = 0;
            if (cn < 5) { ++cn; dbg("record: credit stall -> skip copies/publish"); }
            g_tel.events.push(qpc_us_now(), mgpu::fg::kEvCreditStall, mgpu::fg::EvLevel::Warn);
            return;
        }
        g_credit_gated_seq = g_seq;       // 放行（本帧已过闸，api_present 不再等）
        auto* cl = static_cast<ID3D12GraphicsCommandList*>(f->cmd_list);
        auto* mv = static_cast<ID3D12Resource*>(f->stream[MGPU_FG_STREAM_MV].resource);
        auto* dp = static_cast<ID3D12Resource*>(f->stream[MGPU_FG_STREAM_DEPTH].resource);
        const uint32_t w = f->stream[MGPU_FG_STREAM_MV].width;
        const uint32_t h = f->stream[MGPU_FG_STREAM_MV].height;
        uint32_t slot = 0;
        if (mv != nullptr && dp != nullptr && w != 0u && h != 0u &&
            xm::pick_slot(*g_c, g_seq, slot)) {
            const auto src_mv = to_state(f->stream[MGPU_FG_STREAM_MV].state);
            const auto src_dp = to_state(f->stream[MGPU_FG_STREAM_DEPTH].state);
            auto bar = [&](ID3D12Resource* r, D3D12_RESOURCE_STATES a, D3D12_RESOURCE_STATES b) {
                if (r == nullptr || a == b) { return; }
                D3D12_RESOURCE_BARRIER t{};
                t.Type = D3D12_RESOURCE_BARRIER_TYPE_TRANSITION;
                t.Transition.pResource = r;
                t.Transition.Subresource = D3D12_RESOURCE_BARRIER_ALL_SUBRESOURCES;
                t.Transition.StateBefore = a; t.Transition.StateAfter = b;
                cl->ResourceBarrier(1, &t);
            };
            auto cp = [&](ID3D12Resource* src, ID3D12Resource* dst) {
                if (src == nullptr || dst == nullptr) { return; }
                // 内容尺寸永远不超过槽容量（尺寸变化时上面已经 return；这是最后一道保险）。
                const uint32_t cw = (w < g_slot[slot].w) ? w : g_slot[slot].w;
                const uint32_t ch = (h < g_slot[slot].h) ? h : g_slot[slot].h;
                D3D12_TEXTURE_COPY_LOCATION sc{};
                sc.pResource = src; sc.Type = D3D12_TEXTURE_COPY_TYPE_SUBRESOURCE_INDEX;
                D3D12_TEXTURE_COPY_LOCATION dc{};
                dc.pResource = dst; dc.Type = D3D12_TEXTURE_COPY_TYPE_SUBRESOURCE_INDEX;
                const D3D12_BOX box{ 0, 0, 0, cw, ch, 1 };
                cl->CopyTextureRegion(&dc, 0, 0, 0, &sc, &box);
            };
            bar(mv, src_mv, D3D12_RESOURCE_STATE_COPY_SOURCE);
            bar(dp, src_dp, D3D12_RESOURCE_STATE_COPY_SOURCE);
            cp(mv, g_slot[slot].mv.Get());
            cp(dp, g_slot[slot].dp.Get());
            bar(mv, D3D12_RESOURCE_STATE_COPY_SOURCE, src_mv);
            bar(dp, D3D12_RESOURCE_STATE_COPY_SOURCE, src_dp);
            g_cmd_slot = slot;
            g_cmd_open_pending = true;
            static int cn = 0;
            if (cn < 3) { ++cn; dbg("record: cmd_open copies recorded on title list"); }
        }
    }
}

// §27.16 方案A：把消费者的池纹理（SHARED 堆 committed，XeFG 认可）打开成本地资源，
//   之后生产者的 MV/Depth 拷贝直接写进池 -> 消费者侧零拷贝。
//   消费者重启（pid/句柄变化）会自动重开。
static Microsoft::WRL::ComPtr<ID3D12Resource> g_pool_mv[xm::kMaxPools];
static Microsoft::WRL::ComPtr<ID3D12Resource> g_pool_dp[xm::kMaxPools];
static HANDLE   g_pool_proc = nullptr;
static uint32_t g_pool_pid = 0, g_pool_n = 0, g_pool_w = 0, g_pool_h = 0;
static bool     g_pool_ok = false;

static void reset_pools() {
    for (uint32_t i = 0; i < xm::kMaxPools; ++i) { g_pool_mv[i].Reset(); g_pool_dp[i].Reset(); }
    if (g_pool_proc != nullptr) { CloseHandle(g_pool_proc); g_pool_proc = nullptr; }
    g_pool_pid = 0; g_pool_n = 0; g_pool_w = 0; g_pool_h = 0; g_pool_ok = false;
}

static bool ensure_pools() {
    if (g_c == nullptr || g_dev == nullptr) { return false; }
    if (g_c->pool_count == 0u || g_c->consumer_pid == 0u) { return false; }
    if (g_pool_ok && g_pool_pid == g_c->consumer_pid && g_pool_n == g_c->pool_count) { return true; }
    reset_pools();
    const uint32_t n = g_c->pool_count;
    if (n > xm::kMaxPools) { return false; }
    g_pool_proc = OpenProcess(PROCESS_DUP_HANDLE, FALSE, static_cast<DWORD>(g_c->consumer_pid));
    if (g_pool_proc == nullptr) { return false; }
    for (uint32_t i = 0; i < n; ++i) {
        auto open = [&](uint64_t hv, ComPtr<ID3D12Resource>& out) -> bool {
            HANDLE src = reinterpret_cast<HANDLE>(static_cast<uintptr_t>(hv));
            if (src == nullptr) { return false; }
            HANDLE dup = nullptr;
            if (!DuplicateHandle(g_pool_proc, src, GetCurrentProcess(), &dup,
                                 0, FALSE, DUPLICATE_SAME_ACCESS)) {
                return false;
            }
            const HRESULT hr = g_dev->OpenSharedHandle(dup, IID_PPV_ARGS(&out));
            CloseHandle(dup);
            return SUCCEEDED(hr);
        };
        if (!open(g_c->pool_mv_handle[i], g_pool_mv[i])) { reset_pools(); return false; }
        if (!open(g_c->pool_dp_handle[i], g_pool_dp[i])) { reset_pools(); return false; }
    }
    g_pool_pid = g_c->consumer_pid;
    g_pool_n = n;
    g_pool_w = g_c->pool_w;
    g_pool_h = g_c->pool_h;
    g_pool_ok = true;
    dbg("slots: pool share ok -> producer writes MV/depth into consumer pools");
    return true;
}

void MGPU_PRODUCER_CALL api_present(void* queue_raw) {
    // 26_CONSUMER_V2 §26.5：on_record 已经被 credit 挡掉（mode 2 没有记录拷贝）。
    // 必须在 `!g_pending.valid` 的早退**之前**清标志，否则标志会残留到下一帧。
    if (g_credit_drop_frame) {
        g_credit_drop_frame = false;
        g_pending.valid = false;
        credit_log_1s(static_cast<uint64_t>(GetTickCount64()));
        return;
    }
    if (!g_pending.valid || g_dev == nullptr || g_c == nullptr) {
        static int pn = 0; if (pn < 5) { ++pn; dbg(g_pending.valid ? "present: no dev/c" : "present: no pending"); }
        return;
    }
    // ★ 重建窗口硬门：工作线程在 ensure_slots_impl 里会 Unmap g_c / Reset g_slot[] 的
    //   ComPtr / CloseHandle。present 线程此刻若继续 pick_slot + 往槽里拷，就是
    //   use-after-free（= 设备移除 / 游戏崩溃；长时间跑 + 渲染尺寸抖动时命中率很高）。
    //   g_slots_state: 0=rebuilding 1=starting 2=ok -1=fail
    if (InterlockedCompareExchange(&g_slots_state, 0, 0) != 2) {
        g_pending.valid = false;
        static int rn = 0;
        if (rn < 5) { ++rn; dbg("present: slots re-layout in progress -> skip publish"); }
        return;
    }
    if (!ensure_queues()) { return; }

    // ① DfSync（懒打开）+ 会话/水位（P1-7）：consumer_session 变化即作废旧 ACK。
    if (g_sync == nullptr) { (void)open_sync(); }
    if (g_sync != nullptr && xm::session_changed(*g_c, g_seen_session)) {
        g_seen_session = g_c->consumer_session;
        xm::reset_for_session(*g_c, g_seen_session);
        g_acc.reset();
        // 26_CONSUMER_V2 §26.5：新会话 = 旧 credit 水位全部作废（§26.14-4 的死锁源）。
        // 只丢基线，下一次判定会静默重锚（绝不会因为绝对 seq 偏置而每帧超时）。
        g_credit.reset();
        g_credit_seen_consumed = 0ull;
        g_credit_drop_frame = false;
        dbg("xm: new consumer session -> ack/watermark reset");
        g_tel.events.push(qpc_us_now(), mgpu::fg::kEvSessionReset, mgpu::fg::EvLevel::Info);
    }

    // ①b credit：先做无等待观测（速率/链路，喂给 §26.5 的 in_flight_max 公式）。
    if (g_credit_on) { credit_observe(); }

    // P4-1（I1）：换档/进入 MEASURE 时 consumer 抬 shift_gen -> 清采样环，DECIDE 只读新样本。
    if (g_sync != nullptr) {
        static uint32_t seen_shift = 0u;
        if (g_sync->pace.shift_gen != seen_shift) {
            seen_shift = g_sync->pace.shift_gen;
            g_work.reset();
            g_acc.reset();
            char b[128];
            std::snprintf(b, sizeof(b), "xm: shift_gen=%u -> work sampler/acc reset",
                          seen_shift);
            dbg(b);
            g_tel.events.push(qpc_us_now(), mgpu::fg::kEvCapShift, mgpu::fg::EvLevel::Info);
        }
    }

    // ② 限帧（唯一执行器）：只在 engage（RUN + pace 有效 + 心跳活）时等；1X/MEASURE 豁免。
    uint64_t now_us = qpc_us_now();
    g_ft.end_work_us = now_us;      // P2-5：endw = Present 入口、**等待之前**（work 免疫限帧）
    ++g_pres_frames;                // 诊断：到达本次 present（限帧前）次数
    // ---- 会话生命周期（33）：显式 phase；Standalone/断连 -> 解除限帧（自由跑契约）----
    if (g_sync != nullptr) {
        ProducerSession::Input si{};
        si.now_ms          = static_cast<uint64_t>(GetTickCount64());
        si.transport_ready = true;
        si.consumer        = read_consumer_lease(*g_sync, si.now_ms);
        si.hs_acked        = (g_sync->hs_req != 0u && g_sync->hs_ack == g_sync->hs_req);
        si.pace_valid      = (g_sync->pace.valid == mgpu::kDfPaceClockValid);
        g_psess_out = g_psess.step(si);
        // 33：相位过渡可观测 —— "开始切换(settling)" 与 "提交(from->to)"。
        {
            static int s_prev_phase   = -1;
            static int s_prev_pending = -1;
            const int cur_phase   = static_cast<int>(g_psess.phase);
            const int cur_pending = static_cast<int>(g_psess.pending);
            if (g_psess.pending != g_psess.phase && cur_pending != s_prev_pending) {
                char b[112];
                std::snprintf(b, sizeof(b), "sess: settling %s -> %s",
                              mgpu::fg::to_string(g_psess.phase),
                              mgpu::fg::to_string(g_psess.pending));
                dbg(b);
            }
            if (g_psess_out.changed) {
                char b[128];
                std::snprintf(b, sizeof(b), "sess: %s -> %s%s",
                              (s_prev_phase < 0) ? "?" : mgpu::fg::to_string(static_cast<ProducerPhase>(s_prev_phase)),
                              mgpu::fg::to_string(g_psess.phase),
                              g_psess_out.detached ? " (detached; limiter/copy off)" : "");
                dbg(b);
                // 33：把相位过渡写进 telemetry 事件环（离线出相位时间轴）。
                const uint32_t ev = g_psess_out.detached ? mgpu::fg::kEvSessDetach
                    : (g_psess.phase == ProducerPhase::ConnectedRun ? mgpu::fg::kEvSessConnected
                       : (g_psess.phase == ProducerPhase::Attached ? mgpu::fg::kEvSessAttached
                                                                   : mgpu::fg::kEvSessStandalone));
                g_tel.events.push(qpc_us_now(), ev,
                                  g_psess_out.detached ? mgpu::fg::EvLevel::Warn : mgpu::fg::EvLevel::Info);
            }
            s_prev_phase = cur_phase; s_prev_pending = cur_pending;
        }
        g_psess_engage = (g_psess.phase == ProducerPhase::Attached ||
                          g_psess.phase == ProducerPhase::ConnectedRun);
    }
    if (g_sync != nullptr && g_pace_on && g_psess_engage) {
        const auto st = g_pacer.before_present(now_us, *g_sync);
        ++g_lim_calls;
        if (!st.engage) { ++g_lim_engoff; }   // 诊断：调了限帧但 engage=false（ack 过期/状态不对）
        if (st.wait && st.wait_until_us > now_us) {
            wait_until_us(st.wait_until_us);
            now_us = qpc_us_now();
        }
    } else if (g_sync != nullptr && g_pace_on) {
        ++g_lim_gateoff;   // 诊断：已同步但会话相位非 engage（Standalone/过渡）→ 本帧没走限帧
    }
    // ★ 握手 ack：本帧已按 pace/cap 应用限帧后，若 hs_req 有变化就回 hs_ack（consumer 等到它才进常规流程）。
    if (g_sync != nullptr) {
        static uint32_t hs_seen_ack = 0u;
        const uint32_t hq = g_sync->hs_req;
        if (hq != hs_seen_ack) { hs_seen_ack = hq; g_sync->hs_ack = hq; }
    }

    // ②b credit（本帧还没过闸的都要过）：发布前等“消费端已呈现/丢弃到 seq - in_flight_max”。
    //     超时 -> 本次不发布（丢帧继续，计 credit_stall；§26.9）。
    //     注意：mode 2 的**拷贝**已在 on_record 过闸（g_credit_gated_seq == g_seq）；
    //     但 mode 2 也可能走到这里的「无数据帧」分支（title 没给 CMD_OPEN / mv 为空），
    //     那种帧同样不许绕过闸门 —— 实测它会以 ~50/s 推进 head，把 lead 越拉越大。
    if (g_credit_on && g_credit_gated_seq != g_seq && !credit_allow_publish()) {
        g_pending.valid = false;
        static int csn = 0;
        if (csn < 5) { ++csn; dbg("present: credit stall -> skip publish"); }
        g_tel.events.push(qpc_us_now(), mgpu::fg::kEvCreditStall, mgpu::fg::EvLevel::Warn);
        credit_log_1s(static_cast<uint64_t>(GetTickCount64()));
        return;
    }

    // ③ 选槽：优先 seq%slots，冲突时顺延；都不可用就跳过本次（不覆盖在飞数据）。
    uint32_t slot = 0;
    if (!xm::pick_slot(*g_c, g_seq, slot)) {
        ++g_c->no_slot;
        g_pending.valid = false;
        static int sn = 0;
        if (sn < 5) { ++sn; dbg("present: no reusable slot -> skip publish"); }
        g_tel.events.push(qpc_us_now(), mgpu::fg::kEvDropOldest, mgpu::fg::EvLevel::Warn);
        return;
    }

    // ④ 按模式决定 GPU 工作（P8 排查：默认 0 = 完全不碰游戏资源）
    //   0 = 只发元数据（published=0，消费端不配对；画面应与原生一致）
    //   1 = present-staged：自己的队列拷贝（跨队列改写游戏资源，可能花屏）
    //   2 = CMD_OPEN：拷贝已在游戏的 list 上记录，这里只 signal 槽 fence
    uint64_t published_val = 0ull;
    if (g_copy_mode == 2 && g_cmd_open_pending) {
        auto* gq = static_cast<ID3D12CommandQueue*>(queue_raw);
        if (gq == nullptr) { g_pending.valid = false; return; }
        slot = g_cmd_slot;
        ++g_fv[slot];
        if (FAILED(gq->Signal(g_slot[slot].fence.Get(), g_fv[slot]))) {
            static bool told = false;
            if (!told) { told = true; dbg("present: cmd_open signal failed"); }
            g_pending.valid = false;
            return;
        }
        published_val = g_fv[slot];
    } else if (g_copy_mode == 1 && g_psess_engage) {   // 33：Standalone 不做双队列拷贝+重采样
        auto* game_q = static_cast<ID3D12CommandQueue*>(queue_raw);
        if (game_q == nullptr) {
            static int qn = 0;
            if (qn < 5) { ++qn; dbg("present: queue=nullptr -> publish skipped (no frame fence)"); }
            g_pending.valid = false;
            return;
        }
        Microsoft::WRL::ComPtr<ID3D12Device> qdev;
        game_q->GetDevice(IID_PPV_ARGS(&qdev));
        if (qdev.Get() != g_dev) {
            static bool warned = false;
            if (!warned) { warned = true; dbg("present: queue device != g_dev -> publish skipped"); }
            g_pending.valid = false;
            return;
        }
        ++g_frame_val;
        game_q->Signal(g_frame_fence.Get(), g_frame_val);
        g_copyq->Wait(g_frame_fence.Get(), g_frame_val);
        g_alloc->Reset();
        g_list->Reset(g_alloc.Get(), nullptr);
        auto bar = [&](ID3D12Resource* r, D3D12_RESOURCE_STATES a, D3D12_RESOURCE_STATES b) {
            if (r == nullptr || a == b) { return; }
            D3D12_RESOURCE_BARRIER t{};
            t.Type = D3D12_RESOURCE_BARRIER_TYPE_TRANSITION;
            t.Transition.pResource = r;
            t.Transition.Subresource = D3D12_RESOURCE_BARRIER_ALL_SUBRESOURCES;
            t.Transition.StateBefore = a; t.Transition.StateAfter = b;
            g_list->ResourceBarrier(1, &t);
        };
        // §27.17 降尺寸传输（MGPU_MV_SCALE_PCT，默认 67 ≈ 2/3）：
        //   槽比渲染尺寸小，先把游戏 MV/Depth 联合重采样到槽尺寸（复用
        //   mv_depth_upscale.hlsl —— 它对任意输入/输出尺寸都成立），再按**槽尺寸**拷贝。
        static mgpu::fg::MvDepthUpscale g_rsp;
        static uint32_t rsp_w = 0, rsp_h = 0;
        const uint32_t sw = g_slot[slot].w, sh = g_slot[slot].h;
        const bool need_rsp = (sw != g_pending.w || sh != g_pending.h);
        if (need_rsp && (rsp_w != sw || rsp_h != sh)) {
            g_rsp = mgpu::fg::MvDepthUpscale{};
            if (!g_rsp.init(g_dev, sw, sh)) { dbg("present: resample init fail -> full-size copy"); }
            rsp_w = sw; rsp_h = sh;
        }
        const bool rsp_ok = need_rsp && g_rsp.ready();
        if (rsp_ok) {
            g_rsp.record(g_list.Get(), g_pending.mv, g_pending.w, g_pending.h,
                         g_pending.dp, g_pending.w, g_pending.h);
            bar(g_rsp.mv(), D3D12_RESOURCE_STATE_COMMON, D3D12_RESOURCE_STATE_COPY_SOURCE);
            bar(g_rsp.dep(), D3D12_RESOURCE_STATE_COMMON, D3D12_RESOURCE_STATE_COPY_SOURCE);
            // 注意：record() 结束时已把 g_pending.mv/dp 还原为 COMMON
        } else {
            bar(g_pending.mv, g_mvs, D3D12_RESOURCE_STATE_COPY_SOURCE);
            bar(g_pending.dp, g_dps, D3D12_RESOURCE_STATE_COPY_SOURCE);
        }
        auto texcopy = [&](ID3D12Resource* src, ID3D12Resource* dst, DXGI_FORMAT sf, DXGI_FORMAT df2,
                           uint32_t bw, uint32_t bh) {
            if (src == nullptr || dst == nullptr) { return; }
            if (!copy_formats_ok(sf, df2)) {
                static bool told = false;
                if (!told) { told = true; dbg("present: src/dst format family mismatch, copy skipped"); }
                return;
            }
            D3D12_TEXTURE_COPY_LOCATION sc{};
            sc.pResource = src; sc.Type = D3D12_TEXTURE_COPY_TYPE_SUBRESOURCE_INDEX; sc.SubresourceIndex = 0;
            D3D12_TEXTURE_COPY_LOCATION dc{};
            dc.pResource = dst; dc.Type = D3D12_TEXTURE_COPY_TYPE_SUBRESOURCE_INDEX; dc.SubresourceIndex = 0;
            const D3D12_BOX box{ 0, 0, 0, bw, bh, 1 };
            g_list->CopyTextureRegion(&dc, 0, 0, 0, &sc, &box);
        };
        static mgpu::fg::LosslessCodecGpu g_codec;   // MV/Depth 共用一个实例（同队列顺序执行）
        // §27.16 方案A：池可用且尺寸一致 -> 生产者的拷贝直接写进消费者池（消费者零拷贝）
        const bool use_pool = ensure_pools() && g_pending.w == g_pool_w && g_pending.h == g_pool_h;
        const uint32_t pidx = use_pool ? static_cast<uint32_t>(g_seq % g_pool_n) : 0u;
        ID3D12Resource* mv_dst = use_pool ? g_pool_mv[pidx].Get() : g_slot[slot].mv.Get();
        ID3D12Resource* dp_dst = use_pool ? g_pool_dp[pidx].Get() : g_slot[slot].dp.Get();
        const DXGI_FORMAT mv_df = use_pool ? DXGI_FORMAT_R16G16_FLOAT : g_slot[slot].mvf;
        const DXGI_FORMAT dp_df = use_pool ? DXGI_FORMAT_R32_FLOAT : g_slot[slot].df;
        if (use_pool) {
            bar(mv_dst, D3D12_RESOURCE_STATE_COMMON, D3D12_RESOURCE_STATE_COPY_DEST);
            bar(dp_dst, D3D12_RESOURCE_STATE_COMMON, D3D12_RESOURCE_STATE_COPY_DEST);
        }
        if (!rsp_ok && g_c->streams[xm::kStreamMv].codec != 0u) {
            if (g_codec.init(g_dev)) {
                bar(g_pending.mv, D3D12_RESOURCE_STATE_COPY_SOURCE, D3D12_RESOURCE_STATE_NON_PIXEL_SHADER_RESOURCE);
                bar(g_slot[slot].mv.Get(), D3D12_RESOURCE_STATE_COMMON, D3D12_RESOURCE_STATE_UNORDERED_ACCESS);
                g_codec.encode(g_list.Get(), g_dev, g_pending.mv, g_slot[slot].mv.Get(),
                               g_pending.w, g_pending.h);
                bar(g_slot[slot].mv.Get(), D3D12_RESOURCE_STATE_UNORDERED_ACCESS, D3D12_RESOURCE_STATE_COMMON);
                bar(g_pending.mv, D3D12_RESOURCE_STATE_NON_PIXEL_SHADER_RESOURCE, D3D12_RESOURCE_STATE_COPY_SOURCE);
            }
        } else {
            texcopy(rsp_ok ? g_rsp.mv() : g_pending.mv, mv_dst,
                    rsp_ok ? DXGI_FORMAT_R16G16_FLOAT : g_pending.mvf, mv_df,
                    rsp_ok ? sw : g_pending.w, rsp_ok ? sh : g_pending.h);
        }
        if (!rsp_ok && g_c->streams[xm::kStreamDepth].codec != 0u) {
            if (g_codec.init(g_dev)) {
                bar(g_pending.dp, D3D12_RESOURCE_STATE_COPY_SOURCE, D3D12_RESOURCE_STATE_NON_PIXEL_SHADER_RESOURCE);
                bar(g_slot[slot].dp.Get(), D3D12_RESOURCE_STATE_COMMON, D3D12_RESOURCE_STATE_UNORDERED_ACCESS);
                g_codec.encode(g_list.Get(), g_dev, g_pending.dp, g_slot[slot].dp.Get(),
                               g_pending.w, g_pending.h);
                bar(g_slot[slot].dp.Get(), D3D12_RESOURCE_STATE_UNORDERED_ACCESS, D3D12_RESOURCE_STATE_COMMON);
                bar(g_pending.dp, D3D12_RESOURCE_STATE_NON_PIXEL_SHADER_RESOURCE, D3D12_RESOURCE_STATE_COPY_SOURCE);
            }
        } else {
            texcopy(rsp_ok ? g_rsp.dep() : g_pending.dp, dp_dst,
                    rsp_ok ? DXGI_FORMAT_R32_FLOAT : g_pending.df, dp_df,
                    rsp_ok ? sw : g_pending.w, rsp_ok ? sh : g_pending.h);
        }
        // UI 支撑域：P(backbuffer, 含 UI) 与 H(HUDless) 做差 -> 只写支撑区的 H 像素。
        if (g_ui_patch && g_pending.ui && g_pending.dh &&
            g_c->streams[xm::kStreamUi].slots != 0u) {
            bar(g_pending.ui, g_pending.uis, D3D12_RESOURCE_STATE_NON_PIXEL_SHADER_RESOURCE);
            bar(g_pending.dh, g_pending.dhs, D3D12_RESOURCE_STATE_NON_PIXEL_SHADER_RESOURCE);
            synth_patch(g_list.Get(), g_pending.ui, g_pending.dh, g_ui_local.Get(),
                        g_pending.w, g_pending.h);
            if (g_ui_local) {
                const uint32_t uslot = (g_c->streams[xm::kStreamUi].slots != 0u)
                    ? (slot % g_c->streams[xm::kStreamUi].slots) : 0u;
                if (g_c->streams[xm::kStreamUi].codec != 0u) {
                    bar(g_ui_local.Get(), D3D12_RESOURCE_STATE_UNORDERED_ACCESS,
                        D3D12_RESOURCE_STATE_NON_PIXEL_SHADER_RESOURCE);
                    bar(g_slot[uslot].ui.Get(), D3D12_RESOURCE_STATE_COMMON,
                        D3D12_RESOURCE_STATE_UNORDERED_ACCESS);
                    g_codec.encode(g_list.Get(), g_dev, g_ui_local.Get(), g_slot[uslot].ui.Get(),
                                   g_pending.w, g_pending.h);
                    bar(g_slot[uslot].ui.Get(), D3D12_RESOURCE_STATE_UNORDERED_ACCESS,
                        D3D12_RESOURCE_STATE_COMMON);
                    bar(g_ui_local.Get(), D3D12_RESOURCE_STATE_NON_PIXEL_SHADER_RESOURCE,
                        D3D12_RESOURCE_STATE_COMMON);
                } else {
                bar(g_ui_local.Get(), D3D12_RESOURCE_STATE_UNORDERED_ACCESS, D3D12_RESOURCE_STATE_COPY_SOURCE);
                bar(g_slot[uslot].ui.Get(), D3D12_RESOURCE_STATE_COMMON, D3D12_RESOURCE_STATE_COPY_DEST);
                D3D12_TEXTURE_COPY_LOCATION sc{};
                sc.pResource = g_ui_local.Get();
                sc.Type = D3D12_TEXTURE_COPY_TYPE_SUBRESOURCE_INDEX; sc.SubresourceIndex = 0;
                D3D12_TEXTURE_COPY_LOCATION dc{};
                dc.pResource = g_slot[uslot].ui.Get();
                dc.Type = D3D12_TEXTURE_COPY_TYPE_SUBRESOURCE_INDEX; dc.SubresourceIndex = 0;
                const D3D12_BOX ubox{ 0, 0, 0, g_pending.w, g_pending.h, 1 };
                g_list->CopyTextureRegion(&dc, 0, 0, 0, &sc, &ubox);
                bar(g_slot[uslot].ui.Get(), D3D12_RESOURCE_STATE_COPY_DEST, D3D12_RESOURCE_STATE_COMMON);
                bar(g_ui_local.Get(), D3D12_RESOURCE_STATE_COPY_SOURCE, D3D12_RESOURCE_STATE_COMMON);
                }
            }
            bar(g_pending.ui, D3D12_RESOURCE_STATE_NON_PIXEL_SHADER_RESOURCE, g_pending.uis);
            bar(g_pending.dh, D3D12_RESOURCE_STATE_NON_PIXEL_SHADER_RESOURCE, g_pending.dhs);
            static bool told_synth = false;
            if (!told_synth) { told_synth = true; dbg("synth: UI support patch written"); }
        }
        if (!rsp_ok) {
            bar(g_pending.mv, D3D12_RESOURCE_STATE_COPY_SOURCE, g_mvs);
            bar(g_pending.dp, D3D12_RESOURCE_STATE_COPY_SOURCE, g_dps);
        } else {
            bar(g_rsp.mv(), D3D12_RESOURCE_STATE_COPY_SOURCE, D3D12_RESOURCE_STATE_COMMON);
            bar(g_rsp.dep(), D3D12_RESOURCE_STATE_COPY_SOURCE, D3D12_RESOURCE_STATE_COMMON);
        }
        if (use_pool) {
            bar(mv_dst, D3D12_RESOURCE_STATE_COPY_DEST, D3D12_RESOURCE_STATE_COMMON);
            bar(dp_dst, D3D12_RESOURCE_STATE_COPY_DEST, D3D12_RESOURCE_STATE_COMMON);
        }
        g_list->Close();
        ID3D12CommandList* ls[1] = { g_list.Get() };
        g_copyq->ExecuteCommandLists(1, ls);
        ++g_fv[slot];
        g_copyq->Signal(g_slot[slot].fence.Get(), g_fv[slot]);
        published_val = g_fv[slot];
        if (use_pool) {
            // 通知消费者：该池的 MV/Depth 已填到 g_seq（消费者等槽 fence 后才用）
            g_c->pool_filled_seq[pidx] = g_seq;
            g_c->pool_last_seq = g_seq;
        }
    } else {
        static bool told = false;
        if (!told) { told = true; dbg("present: copy mode 0 (metadata only, NO GPU work)"); }
    }

    // ④b credit live 时**不发布“无数据帧”**（published_val == 0）：
    //     消费者永远拿不到它，只会让 head/frames_published 虚增 —— `acq≈pub` 永远不成立；
    //     而且这条路径会绕过闸门（实测：consumer 退出后 head 仍以 ~50/s 前进，
    //     consumed 冻结，lead 从 52 一路涨到 192+）。
    //     例外：mode 0（MGPU_RECORD_COPY=0）本来就是“纯元数据”诊断模式，保持原行为。
    if (g_credit_on && g_copy_mode != 0 && published_val == 0ull && credit_live()) {
        g_pending.valid = false;
        ++g_credit_meta_skip;
        static int msn = 0;
        if (msn < 5) { ++msn; dbg("present: no data (record skipped) -> publish suppressed"); }
        return;
    }

    // ⑤ 发布元数据：frame_id 在记录时定（与 marker 同源），qpc_ms 保持 Evaluate 时刻。
    const uint64_t now_ms = static_cast<uint64_t>(GetTickCount64());
    g_meta.frame_key      = g_seq;
    g_meta.qpc_us         = qpc_us_now();   // 真实微秒时间戳（D/延迟的唯一可信来源）
    if (g_meta.qpc_ms == 0ull) { g_meta.qpc_ms = now_ms; }   // 与 provider 同一时钟域
    g_meta.published      = published_val;   // 0 = 本帧没有可读槽（mode 0）
    g_c->frames[slot]     = g_meta;
    g_c->frames_published = g_seq;          // head（12.5 验收：head 单调增长）
    ++g_seq;
    g_pending.valid = false;

    // ⑥ 限帧推进（仅 engage）+ 三时间戳采样 + cap 发布 + 发布间隔统计。
    const uint64_t end_us = qpc_us_now();
    g_ft.present_us = end_us;
    // 33 诊断：present 间隔 max（若某拍间隔远大于 tick，说明有漏拍后在别处补发/突发）。
    if (g_prev_end_us != 0ull && end_us > g_prev_end_us) {
        const uint64_t dt = end_us - g_prev_end_us;
        if (dt > g_pdt_max_us) { g_pdt_max_us = dt; }
    }
    g_prev_end_us = end_us;
    if (g_sync != nullptr) {
        const uint32_t dk = g_sync->df_lim_k;
        if (dk != g_prev_dlk) { g_prev_dlk = dk; ++g_dlk_chg; }
    }
    (void)mgpu::fg::frame_times_feed(g_work, g_ft);   // work = end_work - begin
    if (g_sync != nullptr && now_ms - g_last_cap_ms >= 1000ull && g_work.ready()) {
        g_last_cap_ms = now_ms;
        if (mgpu::fg::publish_cap(g_work, *g_sync, g_acc.p50())) {
            char b[176];
            std::snprintf(b, sizeof(b), "cap: work_p50=%llu us work_p95=%llu us wait_p50=%llu us n=%u",
                          static_cast<unsigned long long>(g_work.work_p50()),
                          static_cast<unsigned long long>(g_work.work_p95()),
                          static_cast<unsigned long long>(g_work.wait_p50()),
                          g_work.samples());
            dbg(b);
        }
    }
    if (g_sync != nullptr && g_pace_on && g_psess_engage) {
        g_pacer.after_present(end_us);
        g_sync->pub_qpc = end_us;           // 纪律：先写 qpc，再 release 写 seq
        g_sync->pub_seq = g_seq;
        g_sync->fg_enabled = 1u;            // 发布本身就是“FG 在跑”的证据
        g_sync->fg_valid = mgpu::kDfFgFlagValid;
    }
    // 33：生产者心跳（GetTickCount64，与消费端 read_producer_lease 同域）。
    if (g_sync != nullptr) {
        g_sync->hb_producer_ms = static_cast<uint64_t>(GetTickCount64());
    }
    (void)g_acc.add(end_us);
    // P5-3：把 acc/head/tick/k/cap 写进生产者 JSONL（每秒一行 + 事件行）。
    g_tel.c.frames_pub = g_seq;
    g_tel.c.no_slot = g_c->no_slot;
    g_tel.c.overrun = g_c->overrun;
    g_tel.c.acc_p50_us = g_acc.p50();
    g_tel.c.acc_p90_us = g_acc.p90();
    g_tel.c.tick_us = g_pacer.tick_us();
    g_tel.c.pub_seq = g_c->frames_published;
    // 26_CONSUMER_V2 §26.5：credit 诊断（MGPU_CREDIT=0 时全 0，schema 不变）
    g_tel.c.credit_stall = g_credit.stats().stalls;
    g_tel.c.credit_waits = g_credit.stats().waits;
    g_tel.c.credit_inflight = g_credit_on ? g_credit.limit() : 0u;
    g_tel.c.credit_wait_us = g_credit_wait_us_last;
    if (g_sync != nullptr) {
        g_tel.c.pace_state = g_sync->pace.state;
        g_tel.c.k = g_sync->pace.k;
        g_tel.c.refresh_hz = g_sync->pace.refresh_hz;
        g_tel.cap_lo_hz = g_sync->cap.lo_hz_x100 / 100u;
        g_tel.cap_hi_hz = g_sync->cap.hi_hz_x100 / 100u;
        g_tel.gpu_busy_p50_us = g_sync->cap.work_p50_us;
        g_tel.gpu_period_p50_us = g_sync->cap.period_p50_us;
    }
    // 33：会话相位（每秒 JSONL 行内）—— 离线直接读出相位/过渡/是否允许限帧+拷贝。
    g_tel.c.sess_phase    = static_cast<uint32_t>(g_psess.phase);
    g_tel.c.sess_settling = (g_psess.pending != g_psess.phase) ? 1u : 0u;
    g_tel.c.sess_engage   = g_psess_engage ? 1u : 0u;
    credit_log_1s(now_ms);
    if (g_tel_f != nullptr && now_ms - g_tel_last_ms >= 1000ull) {
        g_tel_last_ms = now_ms;
        const std::string line = g_tel.to_json_line(g_tel_session, now_ms);
        std::fwrite(line.data(), 1, line.size(), g_tel_f);
        std::fflush(g_tel_f);
        if (g_tel_ev != nullptr) { g_tel.events.write_lines(g_tel_ev, g_tel_session); }
        g_tel.events.clear();
    }
    if (g_acc.samples() >= 8u && now_ms - g_last_stats_ms >= 1000ull) {
        g_last_stats_ms = now_ms;
        char b[560];
        std::snprintf(b, sizeof(b),
            "xm: slots=%u head=%llu acc_p50=%llu us acc_p90=%llu us tick=%llu us engage=%d"
            " dlk=%u cap=%u k=%u hz=%u auto=%d fgt=%llu capt=%llu"
            " resets=%llu dlkchg=%llu dmax_us=%llu frames=%llu limcalls=%llu engoff=%llu gateoff=%llu",
            static_cast<unsigned>(xm::kMaxSlots),
            static_cast<unsigned long long>(g_c->frames_published),
            static_cast<unsigned long long>(g_acc.p50()),
            static_cast<unsigned long long>(g_acc.p90()),
            static_cast<unsigned long long>(g_pacer.tick_us()),
            g_pacer.engaged() ? 1 : 0,
            g_pacer.last_lk(), g_pacer.last_cap_hz(),
            (g_sync != nullptr) ? g_sync->pace.k : 0u,
            (g_sync != nullptr) ? g_sync->pace.refresh_hz : 0u,
            g_pacer.last_auto() ? 1 : 0,
            static_cast<unsigned long long>(g_pacer.last_fg_tick()),
            static_cast<unsigned long long>(g_pacer.last_cap_tick()),
            static_cast<unsigned long long>(g_pacer.resets()),
            static_cast<unsigned long long>(g_dlk_chg),
            static_cast<unsigned long long>(g_pdt_max_us),
            static_cast<unsigned long long>(g_pres_frames),
            static_cast<unsigned long long>(g_lim_calls),
            static_cast<unsigned long long>(g_lim_engoff),
            static_cast<unsigned long long>(g_lim_gateoff));
        dbg(b);
        g_pdt_max_us = 0ull;   // 每窗重置（delta 类）
        g_dlk_chg    = 0ull;
        g_pres_frames = 0ull; g_lim_calls = 0ull; g_lim_engoff = 0ull; g_lim_gateoff = 0ull;
    }
    static int wn = 0;
    if (wn < 5) {
        ++wn;
        const uint32_t code = mgpu::fg::marker_encode(
            mgpu::fg::MarkerId{ g_meta.frame_id,
                                static_cast<uint32_t>(g_meta.qpc_ms & mgpu::fg::kMarkerMsMask) });
        char b[192];
        std::snprintf(b, sizeof(b), "published slot=%u val=%llu seq=%llu marker=%08x",
                      slot, static_cast<unsigned long long>(g_fv[slot]),
                      static_cast<unsigned long long>(g_seq), code);
        dbg(b);
    }
}

int MGPU_PRODUCER_CALL api_start(const void* fg_api) {
    g_fg = static_cast<const MgpuFgApi*>(fg_api);
    if (g_fg == nullptr || g_fg->subscribe == nullptr) { return 1; }

    // 20.3：环境开关**按值解析**（`MGPU_PACE=0` / `MGPU_CODEC=0` 不再误开）。
    g_pace_on  = env_bool("MGPU_PACE", true);
    g_codec_on = env_bool("MGPU_CODEC", false);
    g_ui_patch = env_bool("MGPU_UI_PATCH", true);
    g_marker_on = env_bool("MGPU_MARKER", false);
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
        char b[192];
        std::snprintf(b, sizeof(b),
                      "start: PACE=%d CODEC=%d UI_PATCH=%d MARKER=%d COPY=%d mv=%u%% depth=%u%%"
                      " CREDIT=%d inflight=%u(0=auto;live value in `credit:` line)",
                      g_pace_on ? 1 : 0, g_codec_on ? 1 : 0, g_ui_patch ? 1 : 0,
                      g_marker_on ? 1 : 0, g_copy_mode, g_mv_percent, g_depth_percent,
                      g_credit_on ? 1 : 0, g_credit.fixed_limit());
        dbg(b);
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
    if (g_fg != nullptr && g_fg->unsubscribe != nullptr) { g_fg->unsubscribe(); }
    g_fg = nullptr;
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

MgpuProducerApi g_api{ sizeof(MgpuProducerApi), MGPU_PRODUCER_VERSION,
                       &api_start, &api_present, nullptr, nullptr, &api_shutdown,
                       &api_ui_tag, &api_set_game_fg, &api_frame_begin };

}  // namespace

extern "C" __declspec(dllexport) MgpuProducerApi* MGPU_PRODUCER_CALL
MgpuProducerGetApi(uint32_t, uint32_t) { return &g_api; }
#endif  // _WIN32
