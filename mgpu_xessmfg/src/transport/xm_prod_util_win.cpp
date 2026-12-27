// ============================================================================
//  mgpu_xessmfg / transport / xm_prod_util_win.cpp
//  运行时工具模块实现（接口见 xm_prod_util.h）。
// ============================================================================
#ifdef _WIN32
#define NOMINMAX
#include <windows.h>
#include <atomic>
#include <mutex>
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
#include "xm_prod_util.h"

using namespace mgpu::fg;
using xm_tx::dbg;
using namespace xm_p;
using Microsoft::WRL::ComPtr;

namespace xm_util {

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

// 精确等待（切片版）：复用线程级高精度可等待定时器；末段 ~200µs 忙等。
//   ★ 2026-12-21（66 §5.3）：不再每次 wait 创建/销毁定时器（原实现每次 Create+Close + 末段 1ms 忙等）；
//     切片上限由调用者给（限帧器用 1ms 以便检测 pace/tick 变化并重算）。
void wait_until_us_slice(uint64_t target_us, uint64_t max_slice_us) {
    const uint64_t start = qpc_us_now();
    if (target_us <= start) { return; }
    uint64_t goal = target_us;
    if (max_slice_us > 0ull && target_us - start > max_slice_us) { goal = start + max_slice_us; }
    static thread_local HANDLE tl_timer = nullptr;
    for (;;) {
        const uint64_t now = qpc_us_now();
        if (now >= goal) { return; }
        const uint64_t remain = goal - now;
        if (remain <= 400ull) { YieldProcessor(); continue; }      // 末段忙等 ≤400µs（吸收定时器唤醒误差）
        if (tl_timer == nullptr) {
            tl_timer = CreateWaitableTimerExW(nullptr, nullptr,
                                              CREATE_WAITABLE_TIMER_HIGH_RESOLUTION,
                                              TIMER_ALL_ACCESS);
        }
        if (tl_timer != nullptr) {
            LARGE_INTEGER due{};
            const uint64_t wait_us = (remain > 350ull) ? (remain - 350ull) : 0ull;
            due.QuadPart = -static_cast<LONGLONG>(wait_us * 10ull);   // 100ns 单位
            if (SetWaitableTimer(tl_timer, &due, 0, nullptr, nullptr, FALSE)) {
                const DWORD to_ms = static_cast<DWORD>((remain / 1000ull) + 2ull);
                (void)WaitForSingleObject(tl_timer, to_ms);
            } else {
                Sleep(static_cast<DWORD>((remain + 999ull) / 1000ull));
            }
        } else {
            Sleep(static_cast<DWORD>((remain + 999ull) / 1000ull));
        }
    }
}

// 兼容旧签名：整体等到 target（内部按 2ms 切片；>100ms 的目标视为异常不等待）
void wait_until_us(uint64_t target_us) {
    const uint64_t start = qpc_us_now();
    if (target_us <= start || target_us - start > 100000ull) { return; }
    for (;;) {
        const uint64_t now = qpc_us_now();
        if (now >= target_us) { return; }
        wait_until_us_slice(target_us, 2000ull);
    }
}

// 打开（或创建）DfSync 热页。12.6 决策 4：flavor 统一为 magic^version，并**校验**。
// ★ 2026-12-22 修复（真机/复现台偶发 "sync: flavor/version mismatch m=00000000"）：
//   open_sync() 会被 lifecycle/present/gate 多个线程并发调用；原实现无锁且用同一组
//   全局 g_sync_map/g_sync：线程 A 刚 CreateFileMapping（还没写 magic）时线程 B Open 成功
//   看到 magic=0 → mismatch 分支把**共享的** g_sync_map/g_sync 关掉/清空 ⇒ 整个 producer
//   的 DfSync 永久失效（consumer 报 "DfSync unavailable" / "xm producer not ready"）。
//   ⇒ 加锁串行 + 锁内二次检查；mismatch 时不破坏已存在的全局态（随后重试即可）。
bool open_sync() {
    static std::mutex s_mu;
    std::lock_guard<std::mutex> lk(s_mu);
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
    } else if (g_sync->magic == 0u && g_sync->version == 0u && g_sync->flavor == 0u) {
        // ★ 2026-12-22：若 mapping 已存在但全零（例如 consumer 先启动时 CreateFileMapping 后未初始化），
        //   由 producer 接管初始化（否则会永久 mismatch）。
        g_sync->magic        = mgpu::kDfSyncMagic;
        g_sync->version      = mgpu::kDfSyncVersion;
        g_sync->flavor       = want_flavor;
        g_sync->generation   = 1u;
        g_sync->producer_pid = GetCurrentProcessId();
        dbg("sync: adopted uninitialized mapping (init flavor=magic^version)");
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

// ★ v6：跨 DLL Streamline 原始输入快照块（shim 写、producer 读；同 open_camera）。
bool open_slraw() {
    if (g_slraw != nullptr) { return true; }
    g_slraw_map = CreateFileMappingW(INVALID_HANDLE_VALUE, nullptr, PAGE_READWRITE, 0,
                                     static_cast<DWORD>(sizeof(mgpu::fg::SlRawSnapshot)),
                                     mgpu::fg::kSlRawBlockName);
    if (g_slraw_map == nullptr) { return false; }
    void* v = MapViewOfFile(g_slraw_map, FILE_MAP_ALL_ACCESS, 0, 0,
                            sizeof(mgpu::fg::SlRawSnapshot));
    if (v == nullptr) { CloseHandle(g_slraw_map); g_slraw_map = nullptr; return false; }
    g_slraw = static_cast<mgpu::fg::SlRawSnapshot*>(v);
    if (GetLastError() != ERROR_ALREADY_EXISTS) {
        std::memset(g_slraw, 0, sizeof(*g_slraw));
        g_slraw->magic = mgpu::fg::kSlRawMagic;
        g_slraw->version = mgpu::fg::kSlRawVersion;
    }
    return true;
}


void mkname(wchar_t* out, int cap, const char* ansi) { MultiByteToWideChar(CP_UTF8, 0, ansi, -1, out, cap); }

// ★ 45 §2（P2）：shim（同一 DLL）的 H 几何发布口 —— 快照据此直出 H 尺寸。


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
    g_ack_ev = OpenEventW(SYNCHRONIZE | EVENT_MODIFY_STATE, FALSE, ::mgpu::kDfAckEvent);
    if (g_ack_ev == nullptr) { dbg("credit: ack event missing -> timed polling wait"); }
    return g_ack_ev;
}

// credit 是否真的可用（开关 + 共享页 + 消费端能力位 + 两个看门狗）。
// 看门狗是本轮 T3 实测的教训：消费端进 1X / 退出后不再推进 df_presented_seq，
// 若还继续上闸，生产者会每帧等 50~100ms -> 整个游戏被钉在 12Hz（退出 consumer 也不恢复）。
// 因此：消费端静默 > kCreditConsumerDeadUs，或连续 kCreditStallRowMax 次超时 -> 立刻 free-run。
// ★ 2026-12-13：阈值可用 `MGPU_CREDIT_DEAD_MS` 覆盖（A/B 用）。
//   复现台证据：`consumer silent 208ms -> free-run` 与随后
//   `dev_removed=0x887A0001` 是同一时刻 —— free-run 允许复用消费者还在解码的槽，
//   跨进程同步被破坏 ⇒ AMD 以 INVALID_CALL 移除设备。把它调大即可验证这条因果。
uint64_t credit_dead_us() {
    static uint64_t cached = 0ull;
    if (cached != 0ull) { return cached; }
    const char* e = std::getenv("MGPU_CREDIT_DEAD_MS");
    const int ms = (e != nullptr) ? std::atoi(e) : 0;
    cached = (ms > 0) ? static_cast<uint64_t>(ms) * 1000ull
                      : mgpu::fg::kCreditConsumerDeadUs;
    return cached;
}

bool credit_live() {
    if (!g_credit_on || g_sync == nullptr) { return false; }
    if ((g_sync->df_credit_flags & ::mgpu::kDfCreditPresented) == 0u) { return false; }
    const uint64_t ack_us = g_sync->df_presented_qpc;
    if (ack_us == 0ull) { return false; }                 // 还没连上（从未推进过）
    const uint64_t now_us = qpc_us_now();
    if (now_us > ack_us && (now_us - ack_us) > credit_dead_us()) {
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
    if ((g_sync->df_credit_flags & ::mgpu::kDfCreditPresented) == 0u) { return; }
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

}  // namespace xm_util
#endif  // _WIN32
