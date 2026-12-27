// ============================================================================
//  mgpu_xessmfg / src / runtime / host_colour_wgc_win.cpp
//
//  ★ 2026-12-18：颜色来源实现之一 —— **WGC 窗口抓取**（旧主路径，完全隔离）。
//    负责：WgcCapture 初始化/重采纳、首帧预热、每轮 drain_game（WGC 取帧 +
//    ColourBridge.update(D3D11 共享纹理) + marker 延迟统计）。
//    与 stream 实现互不引用；流水线通过 IColourSource 调用。
// ============================================================================
#include "mgpu/runtime/host_ctx.h"
#include "mgpu/runtime/colour_source.h"
#include "mgpu/runtime/trace_sink.h"   // ★ 2026-12-22 WGC 验证：host_wgc_trace()
#ifdef _WIN32
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <algorithm>

namespace mgpu::host {

namespace {

double wgc_exp_now_ms() {
    LARGE_INTEGER f{}, t{};
    QueryPerformanceFrequency(&f);
    QueryPerformanceCounter(&t);
    return (f.QuadPart > 0) ? (static_cast<double>(t.QuadPart) * 1000.0 /
                                static_cast<double>(f.QuadPart)) : 0.0;
}

// ★ 2026-12-19 验证实验：WGC 颜色块亮度指纹 -> wgc_verify.csv（供离线对比数据集）
static FILE* verify_csv_open() {
    static FILE* fp = nullptr;
    static bool tried = false;
    if (tried) { return fp; }
    tried = true;
    char path[1024] = "wgc_verify.csv";
    if (const char* dir = std::getenv("MGPU_LOG_DIR")) {
        if (dir != nullptr && dir[0] != '\0') {
            std::snprintf(path, sizeof(path), "%s\\wgc_verify.csv", dir);
        }
    }
    fp = std::fopen(path, "w");
    if (fp != nullptr) {
        std::printf("[host] wgc verify -> %s\n", path);
        std::fflush(stdout);
        std::fprintf(fp, "fid,qpc_ms,out_hz");
        for (int i = 0; i < 48 * 27; ++i) { std::fprintf(fp, ",g%d", i); }
        std::fputc('\n', fp);
    }
    return fp;
}

class WgcColourSource final : public IColourSource {
public:
    const char* name() const override { return "wgc"; }
    bool packet_paired() const override { return false; }

    bool init(HostCtx& h) override {
        // D3D11 设备在 host_init 早期已创建（XeFG 初始化也依赖它）。
        if (h.d11 == nullptr) {
            std::printf("[host] WGC colour source: D3D11 device missing\n");
            return false;
        }
        std::printf("[init] wgc capture init ... win=%p\n", static_cast<void*>(h.game));
        std::fflush(stdout);
        if (!h.cap.init(h.game, h.d11.Get(), 4u)) {
            std::printf("[host] WgcCapture::init failed\n");
            return false;
        }
        std::printf("[init] colour bridge init %ux%u ...\n", h.W, h.H);
        std::fflush(stdout);
        // sink 尺寸 = 我们的后缓冲（转换 pass 会把源缩放到这个尺寸）
        if (!h.colour.init(h.dev.Get(), h.d11.Get(), h.W, h.H)) {
            std::printf("[host] ColourBridge::init failed\n");
            return false;
        }
        // ★ init() 内部会用 MGPU_HDR 覆盖 mode —— 必须在 init **之后**再设一次，
        //   否则 HDR 输出下 sink 仍是 SDR sRGB（实测：链是 G2084，sink 打 "SDR sRGB"）。
        h.colour.set_mode(h.colour_mode_force);
        std::printf("[host] colour bridge mode=%u (%s)\n", h.colour_mode_force,
                    (h.colour_mode_force == 1u) ? "HDR10 PQ"
                    : ((h.colour_mode_force == 2u) ? "SDR sRGB" : "passthrough"));
        std::fflush(stdout);
        return true;
    }

    void warmup(HostCtx& h) override {
        // ★★ 2026-12-13（**握手/MEASURE 阶段预热**）：同步等第一帧颜色（最多 3 s），
        //   把 WGC frame pool 第一帧、颜色桥 update 首用全部在 MEASURE 之前做完。
        const unsigned long long t0 = GetTickCount64();
        mgpu::fg::FrameArrival fa{};
        bool got = false;
        while ((GetTickCount64() - t0) < 3000ull) {
            if (h.cap.next(fa)) {
                if (fa.native != nullptr) {
                    h.colour.update(static_cast<ID3D11Texture2D*>(fa.native));
                    got = true;
                }
                break;
            }
            Sleep(1);
        }
        std::printf("[host] warmup: first WGC colour %s in %llums%s\n",
                    got ? "OK" : "MISSING",
                    static_cast<unsigned long long>(GetTickCount64() - t0),
                    got ? "" : "  (源窗口可能被覆盖层完全遮挡 -> WGC 不出帧)");
        std::fflush(stdout);
    }

    void on_window_reacquire(HostCtx& h) override {
        if (h.game_mode && h.d11 != nullptr) {
            (void)h.cap.init(h.game, h.d11.Get(), 4u);
        }
    }

    void shutdown(HostCtx& /*h*/) override {}

    bool acquire(HostCtx& h) override {
        // ★ 2026-12-19（1X/菜单延迟修复）：fg_enabled=0 / MV 环饿时生产端 marker 冻结
        //   或缺失；让 WGC 抓取进入 onex 直通模式（跳过 marker 去重，每帧都是新颜色）。
        h.cap.set_onex(h.fg1x.load(std::memory_order_relaxed) || h.mv_starve1x);
        const bool onex_now = h.fg1x.load(std::memory_order_relaxed) || h.mv_starve1x;
        // 原 drain_game 的 WGC 分支（行为逐行不变，只从 host_common 移到这里）。
        bool any = false;
        mgpu::fg::FrameArrival fa{};
        // ★ 2026-12-12 性能：一次 `next_latest`（内部抽干帧池、只拷最新一帧）。
        static const bool nofast = [] {
            const char* e = std::getenv("MGPU_WGC_NOFAST");
            return e != nullptr && e[0] == '1';
        }();
        (void)nofast;
        // ★ 2026-12-19 定位实验：host 侧 acquire 各段时延分位数
        static const bool exp_timing = [] {
            const char* e = std::getenv("MGPU_WGC_EXP_TIMING");
            return e != nullptr && e[0] == '1';
        }();
        const double ta0 = exp_timing ? wgc_exp_now_ms() : 0.0;
        // ★ 2026-12-19（颜色动态尺寸）：游戏窗口尺寸变化（4K<->2K）→ 重建 WGC 池/会话；
        //   ColourBridge 会按新源尺寸重建 source（sink 保持输出尺寸）。
        (void)h.cap.refresh_size();
        bool got1 = h.cap.next_queued(fa);
        const double ta1 = exp_timing ? wgc_exp_now_ms() : 0.0;
        int retry_n = 0;
        // ★★ 2026-12-19 P1：用 FrameArrived 事件等待替代 Sleep(1) 轮询重试。
        //   事件由 WGC CreateFreeThreaded 内部线程 SetEvent；已经到达的帧会立即唤醒。
        // ★ 2026-12-19 P3（激进轮询 A/B）：MGPU_WGC_POLL=1 时先用短自旋轮询
        //   MGPU_WGC_POLL_MS（默认 1ms，SwitchToThread/Sleep(0)），再回落到事件等待；
        //   目的只是消除事件唤醒调度延迟，CPU 有界；无法突破 DWM/WGC 固有捕获延迟。
        if (!got1 && !onex_now) {
            // ★ 2026-12-19（菜单/1X 帧率）：onex（菜单/加载）下不做 poll/事件的 8ms 重试等待，
            //   没新帧立即返回 false ⇒ worker 立刻走 repeat-last-frame，按面板 120Hz 重复
            //   最近真帧（新 WGC 帧到达时自然替换），避免菜单期掉到 ~40Hz / Present 阻塞。
            static const bool retry_on = [] {
                const char* e = std::getenv("MGPU_WGC_RETRY");
                return (e == nullptr) || (e[0] != '0');
            }();
            static const bool poll_on = [] {
                const char* e = std::getenv("MGPU_WGC_POLL");
                if (e != nullptr) { return e[0] == '1'; }
                return true;   // ★ P3：balanced/smooth/lowlat 默认开启短轮询（低风险）
            }();
            static const DWORD s_poll_ms = [] {
                if (const char* e = std::getenv("MGPU_WGC_POLL_MS")) {
                    const int v = std::atoi(e);
                    return static_cast<DWORD>((v >= 0 && v <= 6) ? v : 1);
                }
                const char* pr = std::getenv("MGPU_WGC_PROFILE");
                // 默认档 lowlat（未设置也按 lowlat）→ poll_ms=2
                if (pr == nullptr || pr[0] == '\0' || std::strcmp(pr, "lowlat") == 0) {
                    return static_cast<DWORD>(2);
                }
                return static_cast<DWORD>(1);
            }();
            static const DWORD s_wait_total_ms = [] {
                const char* e = std::getenv("MGPU_WGC_EVENT_WAIT_MS");
                const int v = (e != nullptr) ? std::atoi(e) : 6;
                return static_cast<DWORD>((v >= 0 && v <= 50) ? v : 6);
            }();
            if (retry_on) {
                static bool s_told_poll = false;
                if (poll_on && !s_told_poll) {
                    s_told_poll = true;
                    std::printf("[host] wgc retry: poll=on poll_ms=%u total_ms=%u\n",
                                static_cast<unsigned>(s_poll_ms),
                                static_cast<unsigned>(s_wait_total_ms));
                    std::fflush(stdout);
                }
                const ULONGLONG t0 = GetTickCount64();
                if (poll_on && s_poll_ms > 0) {
                    const ULONGLONG poll_end = t0 + s_poll_ms;
                    while (!got1 && GetTickCount64() < poll_end) {
                        ++retry_n;
                        got1 = h.cap.next_queued(fa);
                        if (got1) { break; }
                        SwitchToThread();
                    }
                }
                for (int i = 0; i < 6 && !got1; ++i) {
                    const ULONGLONG spent = GetTickCount64() - t0;
                    if (spent >= s_wait_total_ms) { break; }
                    ++retry_n;
                    const DWORD rem = static_cast<DWORD>(s_wait_total_ms - spent);
                    (void)h.cap.wait_arrival(rem);
                    got1 = h.cap.next_queued(fa);
                }
            }
        }
        const double ta2 = exp_timing ? wgc_exp_now_ms() : 0.0;
        bool upd_ok = false;
        if (got1 && fa.native != nullptr) {
            upd_ok = h.colour.update(static_cast<ID3D11Texture2D*>(fa.native));
        }
        const double ta3 = exp_timing ? wgc_exp_now_ms() : 0.0;
        if (got1 && upd_ok) {
            any = true;
            h.cap_fid    = fa.frame_id;      // marker：颜色这一帧的身份
            h.cap_qpc_ms = fa.qpc_ms;
            // ★ 2026-12-22 WGC 验证：逐帧落盘（纯观测）——pickup QPC + 双时钟 + marker + SystemRelativeTime
            {
                mgpu::trace::TraceSink& wt = mgpu::trace::host_wgc_trace();
                if (wt.on()) {
                    wt.Row("%llu,%llu,%u,%llu,%llu,%llu,%u,%u,%u",
                           static_cast<unsigned long long>(qpc_us()),
                           static_cast<unsigned long long>(static_cast<uint64_t>(GetTickCount64())),
                           fa.frame_id,
                           static_cast<unsigned long long>(fa.qpc_ms & 0xFFFull),
                           static_cast<unsigned long long>(fa.sysrel_us),
                           static_cast<unsigned long long>(fa.arrive_ms),
                           fa.width, fa.height,
                           (fa.flags & 1u) ? 0u : 1u);
                }
            }
            ++h.cap_frames;
            // ★ 2026-12-20（切档彻底重置）：颜色源尺寸变化（WGC 源窗口/游戏输出分辨率变化）
            //   与 MV/DP 尺寸变化同等对待 —— 触发 layout epoch++ / 重建 presenter / 清理状态。
            if (fa.width != 0u && fa.height != 0u) {
                if (h.colour_w == 0u) { h.colour_w = fa.width; h.colour_h = fa.height; }
                else if (fa.width != h.colour_w || fa.height != h.colour_h) {
                    std::printf("[host] colour size changed %ux%u -> %ux%u -> layout reset (epoch=%u)\n",
                                h.colour_w, h.colour_h, fa.width, fa.height,
                                h.layout_epoch.load(std::memory_order_relaxed) + 1u);
                    std::fflush(stdout);
                    h.colour_w = fa.width; h.colour_h = fa.height;
                    h.layout_epoch.fetch_add(1u, std::memory_order_relaxed);
                    h.own_recreate.store(true, std::memory_order_relaxed);
                    h.own_prev_invalid.store(true, std::memory_order_relaxed);
                    h.k_reset_req.store(true, std::memory_order_relaxed);
                }
            }
            // ★ 验证实验：只在显式 MGPU_WGC_VERIFY=1 时采样指纹（每帧开销仅用于实验）
            {
                static const bool v_on = [] {
                    const char* e = std::getenv("MGPU_WGC_VERIFY");
                    return (e != nullptr) && (e[0] == '1');
                }();
                static const int v_max = [] {
                    const char* e = std::getenv("MGPU_WGC_VERIFY_MAX");
                    const int v = (e != nullptr) ? std::atoi(e) : 900;
                    return (v > 0) ? v : 900;
                }();
                static const int v_every = [] {
                    const char* e = std::getenv("MGPU_WGC_VERIFY_EVERY");
                    const int v = (e != nullptr) ? std::atoi(e) : 5;
                    return (v > 0) ? v : 5;
                }();
                static int v_n = 0, v_seen = 0;
                const float out_now = h.out_meas_last.load(std::memory_order_relaxed);
                // ★ 只采 FG 稳定 out≈120Hz 的区间（排除预热/启动/不稳定窗口）；
                //   每 v_every 帧采一次，避免 48×27 读回本身把输出拖离 120Hz。
                const bool v_stable = (h.fg_k >= 2) && (out_now >= 118.0f) && (out_now <= 124.0f);
                const bool v_take = v_stable && ((v_seen++ % v_every) == 0);
                if (v_on && v_take && v_n < v_max) {
                    float grid[48 * 27]{};
                    if (h.cap.verify_sample(static_cast<ID3D11Texture2D*>(fa.native),
                                            grid, 48u, 27u)) {
                        FILE* fp = verify_csv_open();
                        if (fp != nullptr) {
                            std::fprintf(fp, "%u,%llu,%.2f", fa.frame_id,
                                         static_cast<unsigned long long>(fa.qpc_ms), out_now);
                            for (int i = 0; i < 48 * 27; ++i) {
                                std::fprintf(fp, ",%.6f", grid[i]);
                            }
                            std::fputc('\n', fp);
                            if ((v_n & 7) == 0) { std::fflush(fp); }
                        }
                        ++v_n;
                    }
                }
            }
            if (fa.frame_id != 0u) {
                const uint64_t nowm = static_cast<uint64_t>(GetTickCount64());
                const uint32_t lag = static_cast<uint32_t>((nowm - (fa.qpc_ms & 0xFFFu)) & 0xFFFu);
                if (lag < 1500u) {
                    h.lat_cap_sum_ms += lag; ++h.lat_cap_n;
                    if (lag > h.lat_cap_max) { h.lat_cap_max = lag; }
                }
                // ★ 延迟深挖：marker(PresentStart) → WGC 帧到达 capture lane（与上面“worker 取走”分开）
                if (fa.arrive_ms != 0ull) {
                    const uint32_t alag = static_cast<uint32_t>(
                        (fa.arrive_ms - (fa.qpc_ms & 0xFFFu)) & 0xFFFu);
                    if (alag < 1500u) {
                        h.lat_arr_sum_ms += alag; ++h.lat_arr_n;
                        if (alag > h.lat_arr_max) { h.lat_arr_max = alag; }
                    }
                }
            }
        }
        if (exp_timing) {
            static double tot[300]{}, nxt[300]{}, upd[300]{};
            static int idx = 0, n = 0, retry_sum = 0, got0 = 0;
            const double totv = ta3 - ta0, nxtv = ta2 - ta0, updv = ta3 - ta2;
            tot[idx] = totv; nxt[idx] = nxtv; upd[idx] = updv;
            idx = (idx + 1) % 300; if (n < 300) { ++n; }
            retry_sum += retry_n; if (!upd_ok) { ++got0; }
            static int frames = 0;
            if ((++frames % 300) == 0) {
                std::sort(tot, tot + n); std::sort(nxt, nxt + n); std::sort(upd, upd + n);
                auto pct = [&](const double* a, double p) {
                    if (n <= 0) return 0.0;
                    int i = static_cast<int>(p * (n - 1));
                    if (i < 0) i = 0; if (i >= n) i = n - 1;
                    return a[i];
                };
                std::printf("[wgc-exp] host-acq n=%d tot p50=%.2f p95=%.2f p99=%.2f max=%.2f | next p50=%.2f p99=%.2f max=%.2f | upd p50=%.2f max=%.2f | retries=%d fail=%d\n",
                            n, pct(tot, 0.50), pct(tot, 0.95), pct(tot, 0.99), tot[n - 1],
                            pct(nxt, 0.50), pct(nxt, 0.99), nxt[n - 1],
                            pct(upd, 0.50), upd[n - 1], retry_sum, got0);
                std::fflush(stdout);
                idx = 0; n = 0; retry_sum = 0; got0 = 0;
            }
        }
        return any;
    }

    // WGC 颜色在 acquire() 里已经 update 到 bridge 的 D3D11 共享纹理；prep 只需 convert。
    void prepare(HostCtx& /*h*/, ID3D12GraphicsCommandList* /*cl*/) override {}
};

}  // namespace

std::unique_ptr<IColourSource> make_wgc_colour_source() {
    return std::make_unique<WgcColourSource>();
}

}  // namespace mgpu::host
#endif  // _WIN32
