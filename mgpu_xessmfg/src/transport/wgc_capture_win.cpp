// ============================================================================
//  mgpu_xessmfg / src / transport / wgc_capture_win.cpp   （Windows 专用，自有实现）
// ============================================================================
#include "mgpu/proto/marker_snowflake.h"   // ★ 时空码几何/CRC（一比一对照 lock_frame）
#include <cmath>
#include "mgpu/transport/wgc_capture.h"
#include "mgpu/fg/marker_read.h"
#ifdef _WIN32

#include <windows.h>
#include <d3d11.h>
#include <dxgi1_2.h>
#include <wrl/client.h>
#include <vector>
#include <deque>
#include <thread>
#include <mutex>
#include <condition_variable>
#include <atomic>
#include <memory>
#include <chrono>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <winrt/base.h>
#include <winrt/Windows.Foundation.h>
#include <winrt/Windows.Graphics.Capture.h>
#include <winrt/Windows.Graphics.DirectX.h>
#include <winrt/Windows.Graphics.DirectX.Direct3D11.h>
#include <windows.graphics.capture.interop.h>
#include <windows.graphics.directx.direct3d11.interop.h>
#include "mgpu/proto/marker.h"

namespace mgpu::fg {

namespace {
using Microsoft::WRL::ComPtr;
namespace WGC = winrt::Windows::Graphics::Capture;
namespace WDX = winrt::Windows::Graphics::DirectX;
namespace WD3D = winrt::Windows::Graphics::DirectX::Direct3D11;

WGC::GraphicsCaptureItem item_for_window(HWND hwnd) {
    auto interop = winrt::get_activation_factory<WGC::GraphicsCaptureItem,
                                                 IGraphicsCaptureItemInterop>();
    WGC::GraphicsCaptureItem item{ nullptr };
    winrt::check_hresult(interop->CreateForWindow(
        hwnd, winrt::guid_of<WGC::GraphicsCaptureItem>(), winrt::put_abi(item)));
    return item;
}

WGC::GraphicsCaptureItem item_for_monitor(HWND hwnd) {
    auto interop = winrt::get_activation_factory<WGC::GraphicsCaptureItem,
                                                 IGraphicsCaptureItemInterop>();
    WGC::GraphicsCaptureItem item{ nullptr };
    const HMONITOR mon = MonitorFromWindow(hwnd, MONITOR_DEFAULTTOPRIMARY);
    winrt::check_hresult(interop->CreateForMonitor(
        mon, winrt::guid_of<WGC::GraphicsCaptureItem>(), winrt::put_abi(item)));
    return item;
}

// ---------------------------------------------------------------------------
// 2026-12-12 \u65f6\u7a7a\u7801\u89e3\u7801\uff08\u4e00\u6bd4\u4e00\u5bf9\u7167 lock_frame 115_marker.inc\uff09
//   \u6bcf\u89d2 6x6 \u5757\u30013x3 \u4e2a 2x2px \u5355\u5143\u683c\uff088 \u6570\u636e\u4f4d + 1 \u53c2\u8003\u683c\uff09\uff0cmin/max \u9608\u503c\u3001XOR 0x5A\u3001\u62fc 32 \u4f4d\u7801\u540e\u6821\u9a8c CRC-8\u3002
//   \u6293\u5e27\u683c\u5f0f\u662f R16G16B16A16_FLOAT \u21d2 8 \u5b57\u8282/\u50cf\u7d20\uff0c\u4eae\u5ea6\u53d6 max(r,g,b)\u3002
// ---------------------------------------------------------------------------
static inline float marker_half_to_f32(uint16_t h) {
    const uint32_t sg = (h >> 15) & 1u;
    const uint32_t e  = (h >> 10) & 0x1Fu;
    const uint32_t mm = h & 0x3FFu;
    float v = 0.0f;
    if (e == 0u) { v = (static_cast<float>(mm) / 1024.0f) * 6.103515625e-5f; }
    else if (e == 31u) { v = 65504.0f; }
    else { v = (1.0f + static_cast<float>(mm) / 1024.0f) * std::pow(2.0f, static_cast<float>(e) - 15.0f); }
    return (sg != 0u) ? -v : v;
}

static bool decode_marker_block(const uint8_t* base, size_t pitch, size_t bpp,
                                uint32_t side, uint32_t cells, uint8_t* out_byte) {
    float luma[mgpu::fg::snow::kMarkerSide][mgpu::fg::snow::kMarkerSide];
    float mn = 1.0e9f, mx = -1.0e9f;
    for (uint32_t y = 0; y < side; ++y) {
        const uint8_t* row = base + static_cast<size_t>(y) * pitch;
        for (uint32_t x = 0; x < side; ++x) {
            const uint8_t* px = row + x * bpp;
            float l = 0.0f;
            if (bpp >= 8u) {
                const float r = marker_half_to_f32(*reinterpret_cast<const uint16_t*>(px));
                const float g = marker_half_to_f32(*reinterpret_cast<const uint16_t*>(px + 2));
                const float b = marker_half_to_f32(*reinterpret_cast<const uint16_t*>(px + 4));
                l = (r > g) ? ((r > b) ? r : b) : ((g > b) ? g : b);
            } else {
                l = static_cast<float>(px[0] > px[1] ? (px[0] > px[2] ? px[0] : px[2])
                                                     : (px[1] > px[2] ? px[1] : px[2])) / 255.0f;
            }
            luma[y][x] = l;
            if (l < mn) { mn = l; }
            if (l > mx) { mx = l; }
        }
    }
    if (mx - mn < 0.02f) { return false; }
    const float thr = 0.5f * (mn + mx);
    uint32_t byte = 0u;
    int ref = -1;
    for (uint32_t cy = 0; cy < cells; ++cy) {
        for (uint32_t cx = 0; cx < cells; ++cx) {
            int ones = 0;
            for (uint32_t dy = 0; dy < 2u; ++dy) {
                for (uint32_t dx = 0; dx < 2u; ++dx) {
                    if (luma[cy * 2u + dy][cx * 2u + dx] > thr) { ++ones; }
                }
            }
            const int v = (ones >= 2) ? 1 : 0;
            const uint32_t idx = cy * cells + cx;
            if (idx < 8u) { byte |= static_cast<uint32_t>(v) << idx; }
            else { ref = v; }
        }
    }
    const int expect_ref = (byte == 0xFFu) ? 0 : 1;
    if (ref >= 0 && ref != expect_ref) { byte ^= 0xFFu; }
    *out_byte = static_cast<uint8_t>(byte ^ 0x5Au);
    return true;
}

// ★ 2026-12-14：marker 解码统计（验证生产端盖章↔消费端读回真的配对）
static void marker_stat_note(bool ok) {
    static uint64_t s_ok = 0ull, s_fail = 0ull;
    if (ok) { ++s_ok; } else { ++s_fail; }
    if (((s_ok + s_fail) % 300ull) == 0ull) {
        std::printf("[wgc] marker decode: ok=%llu fail=%llu\n",
                    static_cast<unsigned long long>(s_ok),
                    static_cast<unsigned long long>(s_fail));
        std::fflush(stdout);
    }
}

// ★ 2026-12-19：默认**借用** WGC 帧（省掉 emit 的 66MB FP16 环拷贝 + COPY_SYNC 自旋）。
//   实测默认 emit 0.99ms / 3.68ms → 借用后仅 marker 读取 0.44ms；WGC 帧由 live/live_prev
//   持有两轮（release 前做一次 D3D11 GPU 空闲确认，避免帧回池覆盖）。
//   `MGPU_WGC_NOCOPY=0` 可退回旧的整帧环拷贝路径做 A/B。
static bool wgc_borrow_enabled() {
    const char* e = std::getenv("MGPU_WGC_NOCOPY");
    return (e == nullptr) || (e[0] != '0');
}

// ★ 2026-12-19 定位实验用 QPC 毫秒时钟
static double exp_now_ms() {
    LARGE_INTEGER f{}, t{};
    QueryPerformanceFrequency(&f);
    QueryPerformanceCounter(&t);
    return (f.QuadPart > 0) ? (static_cast<double>(t.QuadPart) * 1000.0 /
                                static_cast<double>(f.QuadPart)) : 0.0;
}

// ★ 2026-12-19 P1：WGC FrameArrived 事件信号（shared_ptr 保证回调在 shutdown 期间安全）
struct ArrivalSignal {
    HANDLE h = nullptr;
    ~ArrivalSignal() { if (h != nullptr) { CloseHandle(h); h = nullptr; } }
};

}  // namespace

// 前置声明：impl lane 线程会用到（定义在本文件后面的匿名命名空间里）
namespace {
ComPtr<ID3D11Texture2D> wgc_surface_tex(const WGC::Direct3D11CaptureFrame& frame);
}

struct WgcCapture::Impl {
    ComPtr<ID3D11Device>        device;
    // ★ 2026-12-19（颜色动态尺寸）：记录 init 参数，窗口分辨率变化（4K<->2K）时可重建
    //   frame pool/session（WGC 的池尺寸绑定 item.Size，窗口缩放后必须重建）。
    HWND                        init_hwnd = nullptr;
    ComPtr<ID3D11Device>        init_dev;
    uint32_t                    init_buffers = 4u;
    ComPtr<ID3D11DeviceContext> ctx;
    WGC::GraphicsCaptureItem    item{ nullptr };
    WGC::Direct3D11CaptureFramePool pool{ nullptr };
    WGC::GraphicsCaptureSession session{ nullptr };
    uint32_t width = 0, height = 0;
    DXGI_FORMAT fmt = DXGI_FORMAT_R16G16B16A16_FLOAT;   // 与 FP16 scRGB 的 frame pool 一致
    std::vector<ComPtr<ID3D11Texture2D>> ring;
    // ★ 2026-12-16（对称颜色环）：每个环槽记录该帧 marker 身份（frame_id/qpc_ms），
    //   消费端不再直接借用 WGC 纹理，颜色与 MV/Depth 一样有“环 + id”存储。
    std::vector<uint32_t> ring_fid;
    std::vector<uint64_t> ring_qpc;
    uint32_t ring_i = 0;
    // ★ 2026-12-12 `MGPU_WGC_LAG1=1`：把最新帧**留到下一轮**再处理（那时它已被合成器
    //   释放），marker 的 Map(READ) 就不再等一整帧；seq 仍然来自**同一帧自己**的 marker，
    //   配对精度不变，只是整体延后一帧。
    WGC::Direct3D11CaptureFrame pend{ nullptr };
    ComPtr<ID3D11Texture2D> pend_tex;
    // ★★ 2026-12-13（**drain_game 14~19ms 的修复**）：借用模式下把 WGC 的帧留到下次
    //   next() 才 Close，使 `FrameArrival.native` 可以直接指向它（省掉一次 4K CopyResource）。
    //   CopyResource 走 D3D11 immediate context，会对 WGC 正在写的帧隐式等 GPU（实测 11.6ms）。
    WGC::Direct3D11CaptureFrame live{ nullptr };   // winrt 对象（与 pend 同型）
    ComPtr<ID3D11Texture2D> live_tex;
    // ★ 2026-12-16：非 lagmark 路径也要像 lagmark 一样让输出的 WGC 帧**多活一个 drain 间隔**
    //   （否则消费端 GPU 转换还没读完，纹理就被池复用 → 快速运动重影）。
    WGC::Direct3D11CaptureFrame live_prev{ nullptr };
    ComPtr<ID3D11Texture2D> live_prev_tex;
    // ★ 2026-12-19 P2：输入侧颜色队列（全量 drain + marker 去重 + 最旧优先 + 棘轮深度）。
    //   对应 lock_frame 的 slack/jbuf 思路；队列深度是上限而非固定延迟：只有一帧时立刻返回。
    struct QColour {
        WGC::Direct3D11CaptureFrame frame{ nullptr };
        ComPtr<ID3D11Texture2D> tex;
        uint32_t fid = 0u;
        uint64_t qpc = 0ull;
        uint64_t arrive = 0ull;   // ★ WGC 帧到达 lane 的时刻（GetTickCount64 ms；延迟分解用）
        uint64_t sysrel_us = 0ull; // ★ 2026-12-22 WGC 验证：frame.SystemRelativeTime()（100ns→µs）
        bool marker_ok = false;
    };
    std::deque<QColour> colq;
    bool     q_enabled = false;
    uint32_t q_base = 2u, q_max = 3u, q_cap = 2u;
    uint32_t q_last_fid = 0u;
    uint64_t q_dup = 0ull, q_ups = 0ull, q_drops = 0ull, q_acq = 0ull, q_downs = 0ull;
    ULONGLONG q_last_event_ms = 0ull;
    // ★ 2026-12-19 P4：独立 capture lane —— 持续 drain WGC 池 -> rawq FIFO，
    //   与 worker 的 pf_q.wait_room() 解耦；worker 只从 rawq 最旧优先取帧。
    bool lane_on = false;
    std::atomic<bool> onex{false};   // ★ 1X/菜单：跳过 marker 去重（见 set_onex）
    std::thread lane_thread;
    std::mutex lane_mu;
    std::condition_variable lane_cv;
    std::deque<QColour> rawq;
    uint32_t raw_cap = 4u;
    std::atomic<bool> lane_stop{false};
    uint64_t lane_pops = 0ull, lane_drops = 0ull;
    // ★ 2026-12-19 验证实验：块亮度采样 staging
    bool verify_on = false;
    ComPtr<ID3D11Texture2D> verify_stage;
    static constexpr UINT kVerifyBlock = 8u;
    static constexpr uint32_t kVerifyGw = 48u, kVerifyGh = 27u;
    void lane_loop() {
        try { winrt::init_apartment(winrt::apartment_type::multi_threaded); } catch (...) {}
        (void)SetThreadPriority(GetCurrentThread(), THREAD_PRIORITY_BELOW_NORMAL);
        while (!lane_stop.load()) {
            bool got = false;
            for (uint32_t n = 0; n < 64u && !lane_stop.load(); ++n) {
                auto f = pool.TryGetNextFrame();
                if (!f) { break; }
                // ★ 只搬 WinRT frame 引用；D3D11 texture 接口获取/marker 解码全部留给 worker 线程，
                //   避免 lane 与 worker 跨线程并发碰 D3D11/COM 资源（视觉伪影风险）。
                QColour q;
                q.frame = f;
                q.arrive = static_cast<uint64_t>(GetTickCount64());
                q.sysrel_us = static_cast<uint64_t>(f.SystemRelativeTime().count() / 10);
                {
                    std::lock_guard<std::mutex> lk(lane_mu);
                    while (rawq.size() >= raw_cap) {
                        auto& old = rawq.front();
                        ++lane_drops;
                        old.frame.Close();
                        rawq.pop_front();
                    }
                    rawq.push_back(std::move(q));
                }
                lane_cv.notify_one();
                got = true;
            }
            if (lane_stop.load()) { break; }
            if (!got) {
                if (arrival && arrival->h != nullptr) {
                    (void)WaitForSingleObject(arrival->h, 16u);
                } else {
                    Sleep(1);
                }
            }
        }
    }
    void stop_lane() {
        lane_stop.store(true);
        if (arrival && arrival->h != nullptr) { SetEvent(arrival->h); }
        lane_cv.notify_all();
        if (lane_thread.joinable()) { lane_thread.join(); }
        lane_stop.store(false);
        std::lock_guard<std::mutex> lk(lane_mu);
        for (auto& q : rawq) { if (q.frame) { q.frame.Close(); } }
        rawq.clear();
    }
    // ★★ 2026-12-13（**marker Map 阻塞 10ms 的修复**）：延迟一帧读 marker。
    //   D3D11 单 immediate context：Map(READ) 会等**所有已提交 GPU 命令**
    //   （上一帧 present copy + FG 插值），实测占 drain_game 的 ~10ms。
    //   真机同样走 WGC + marker，所以这是真瓶颈。做法：
    //     帧 N 到达时只**提交** N 的 marker 拷贝（lpatch→lstage），不 Map；
    //     同时 Map 帧 N-1 的 lstage（早已完成，不阻塞）并输出「N-1 的 tex + N-1 的 marker」
    //     ⇒ 每帧仍读一次 marker（配对精度不变），整体延迟 1 帧。
    //   `MGPU_WGC_LAGMARK=1` 开启（默认关，A/B 用）。
    Microsoft::WRL::ComPtr<ID3D11Texture2D> lpatch[2];
    Microsoft::WRL::ComPtr<ID3D11Texture2D> lstage[2];
    uint32_t lm_i = 0;                 // 本帧写哪个槽
    uint32_t lm_prev_i = 0;            // 上一帧写在哪个槽
    bool     lm_prev_tex_valid = false;
    WGC::Direct3D11CaptureFrame lm_prev{ nullptr };
    Microsoft::WRL::ComPtr<ID3D11Texture2D> lm_prev_tex;
    ComPtr<ID3D11Texture2D> patch;     // GPU 4x4 区域
    ComPtr<ID3D11Texture2D> staging;   // CPU 读回
    Microsoft::WRL::ComPtr<ID3D11Query> ev_query;   // ★ 2026-12-16 COPY_SYNC：等 ring 拷贝落地
    // ★ 2026-12-19 P1：FrameArrived 事件驱动
    std::shared_ptr<ArrivalSignal> arrival;
    winrt::event_token arrived_token{};
    bool arrived_hooked = false;
    bool inited = false;

    // ===== ★ 2026-12-19 WGC 定位实验探针 =====================================
    // 1) MGPU_WGC_EXP_STABLE=N：每 N 帧对同一 WGC 帧在“刚取到”和“下一拍”各采样一次
    //    8×8 棋盘格（每格 32×32），比较内容是否变化 → 验证帧送达时是否尚未落定。
    // 2) MGPU_WGC_EXP_TIMING=1：打印 emit/marker Map/drain_before_release 时延均值/最大。
    int      exp_stable_period = 0;
    bool     exp_timing = false;
    uint32_t exp_frame_no = 0u;
    Microsoft::WRL::ComPtr<ID3D11Texture2D> exp_stage;      // 256×256 staging
    std::vector<uint8_t> exp_prev_snap;
    bool     exp_prev_valid = false;
    uint64_t exp_prev_t_ms = 0ull;
    int64_t  exp_prev_sr_ms = 0;
    // timing stats（每 300 帧打印并清零）
    uint64_t exp_t_n = 0u;
    double   exp_t_emit_sum = 0.0, exp_t_emit_max = 0.0;
    double   exp_t_rel_sum = 0.0, exp_t_rel_max = 0.0;
    uint64_t exp_t_rel_gt1 = 0u;
    double   exp_t_map_sum = 0.0, exp_t_map_max = 0.0;
    uint64_t exp_t_map_gt1 = 0u;
    uint64_t exp_t_map_n = 0u;

    // ★ 2026-12-19 P2：队列入队时解码 marker（与 emit 同序，四角 4x4 -> patch/staging）。
    bool read_marker_tex(ID3D11Texture2D* tex, uint32_t* out_fid, uint64_t* out_qpc) {
        if (tex == nullptr || ctx == nullptr || patch == nullptr || staging == nullptr) {
            return false;
        }
        D3D11_TEXTURE2D_DESC ctd{};
        tex->GetDesc(&ctd);
        const UINT mw = mgpu::fg::snow::kMarkerSide;
        const UINT mh = mgpu::fg::snow::kMarkerSide;
        for (int ci = 0; ci < 4; ++ci) {
            uint32_t cx = 0u, cy = 0u;
            mgpu::fg::snow::marker_corner(static_cast<uint32_t>(ci), ctd.Width, ctd.Height,
                                          &cx, &cy);
            const D3D11_BOX box{ cx, cy, 0, cx + mw, cy + mh, 1 };
            ctx->CopySubresourceRegion(patch.Get(), 0, 0, static_cast<UINT>(ci) * mh, 0,
                                       tex, 0, &box);
        }
        ctx->CopyResource(staging.Get(), patch.Get());
        D3D11_MAPPED_SUBRESOURCE m{};
        HRESULT hr = ctx->Map(staging.Get(), 0, D3D11_MAP_READ,
                              D3D11_MAP_FLAG_DO_NOT_WAIT, &m);
        if (hr == DXGI_ERROR_WAS_STILL_DRAWING) {
            hr = ctx->Map(staging.Get(), 0, D3D11_MAP_READ, 0, &m);
        }
        if (FAILED(hr) || m.pData == nullptr) { return false; }
        const size_t bpp = (ctd.Format == DXGI_FORMAT_R16G16B16A16_FLOAT) ? 8u : 4u;
        uint8_t bytes[4]{};
        int good = 0;
        for (int ci = 0; ci < 4; ++ci) {
            const uint8_t* base = static_cast<const uint8_t*>(m.pData) +
                                  static_cast<size_t>(ci * mh) * m.RowPitch;
            uint8_t b2 = 0u;
            if (decode_marker_block(base, m.RowPitch, bpp, mw,
                                    mgpu::fg::snow::kMarkerCells, &b2)) {
                bytes[ci] = b2;
                ++good;
            }
        }
        ctx->Unmap(staging.Get(), 0);
        if (good < 1) { return false; }
        const uint32_t code = static_cast<uint32_t>(bytes[0]) |
                              (static_cast<uint32_t>(bytes[1]) << 8) |
                              (static_cast<uint32_t>(bytes[2]) << 16) |
                              (static_cast<uint32_t>(bytes[3]) << 24);
        if (!mgpu::fg::snow::code_valid(code)) { return false; }
        *out_fid = mgpu::fg::snow::seq_from_payload(code);
        *out_qpc = mgpu::fg::snow::ms_from_payload(code);
        return true;
    }

    // 释放输入队列 + 借用帧；sync=true 时先等 D3D11 GPU 读完（drain_before_release）。
    void release_queued(bool sync) {
        if (sync && (live || live_prev)) { drain_before_release(); }
        for (auto& q : colq) {
            if (q.frame) { q.frame.Close(); }
        }
        colq.clear();
        if (live_prev) { live_prev.Close(); }
        live_prev = nullptr; live_prev_tex = nullptr;
        if (live) { live.Close(); }
        live = nullptr; live_tex = nullptr;
    }

    // ★ 2026-12-19：借用 WGC 帧释放前的轻量同步。WgcCapture 与 ColourBridge 共用同一
    //   D3D11 immediate context；End/Flush/GetData 等前面排队的 CopyResource(66MB) 落地，
    //   再 Close 帧，保证 WGC 帧池回收该纹理时 GPU 已不再读它（即使 marker 读取被关闭）。
    void drain_before_release() {
        if (ctx == nullptr || ev_query == nullptr) { return; }
        // ★ 2026-12-19 定位实验：跳过同步等待，验证 acquire 停顿是否就是这条 wait 造成的
        static const bool exp_nowait = [] {
            const char* e = std::getenv("MGPU_WGC_EXP_NOWAIT");
            return e != nullptr && e[0] == '1';
        }();
        if (exp_nowait) { return; }
        const double t0 = exp_now_ms();
        ctx->End(ev_query.Get());
        ctx->Flush();
        BOOL done = FALSE;
        for (int spin = 0; spin < 400000; ++spin) {
            if (ctx->GetData(ev_query.Get(), &done, sizeof(done), 0) == S_OK) { break; }
            YieldProcessor();
        }
        if (exp_timing) {
            const double dt = exp_now_ms() - t0;
            exp_t_rel_sum += dt;
            if (dt > exp_t_rel_max) { exp_t_rel_max = dt; }
            if (dt > 1.0) { ++exp_t_rel_gt1; }
        }
    }

    // 8×8 棋盘格（每格 32×32，FP16=8B/px → 256×256×8 = 512KB staging）快照
    bool exp_snapshot(ID3D11Texture2D* tex, std::vector<uint8_t>& out) {
        if (tex == nullptr || exp_stage == nullptr || ctx == nullptr) { return false; }
        D3D11_TEXTURE2D_DESC td{};
        tex->GetDesc(&td);
        const UINT P = 32u, G = 8u, SW = P * G, SH = P * G;
        for (UINT gy = 0; gy < G; ++gy) {
            for (UINT gx = 0; gx < G; ++gx) {
                UINT sx = (gx * td.Width) / G;
                UINT sy = (gy * td.Height) / G;
                if (sx + P > td.Width)  { sx = (td.Width  >= P) ? (td.Width  - P) : 0u; }
                if (sy + P > td.Height) { sy = (td.Height >= P) ? (td.Height - P) : 0u; }
                const D3D11_BOX box{ sx, sy, 0u, sx + P, sy + P, 1u };
                ctx->CopySubresourceRegion(exp_stage.Get(), 0u, gx * P, gy * P, 0u,
                                           tex, 0u, &box);
            }
        }
        D3D11_MAPPED_SUBRESOURCE m{};
        if (FAILED(ctx->Map(exp_stage.Get(), 0u, D3D11_MAP_READ, 0u, &m)) ||
            m.pData == nullptr) {
            return false;
        }
        const size_t bpp = (td.Format == DXGI_FORMAT_R16G16B16A16_FLOAT) ? 8u : 4u;
        const size_t rowbytes = static_cast<size_t>(SW) * bpp;
        out.resize(static_cast<size_t>(SH) * rowbytes);
        const uint8_t* src = static_cast<const uint8_t*>(m.pData);
        for (UINT y = 0; y < SH; ++y) {
            std::memcpy(out.data() + static_cast<size_t>(y) * rowbytes,
                        src + static_cast<size_t>(y) * m.RowPitch, rowbytes);
        }
        ctx->Unmap(exp_stage.Get(), 0u);
        return true;
    }

    void exp_compare_and_print(const std::vector<uint8_t>& cur, bool fp16) {
        if (cur.size() != exp_prev_snap.size() || cur.empty()) { return; }
        const size_t bpp = fp16 ? 8u : 4u;
        const UINT SW = 256u, SH = 256u;
        size_t diff_pix = 0u, diff_bytes = 0u;
        int max_abs = 0;
        uint64_t patch_mask = 0ull;
        const uint8_t* a = exp_prev_snap.data();
        const uint8_t* b = cur.data();
        const size_t rowbytes = static_cast<size_t>(SW) * bpp;
        for (UINT y = 0; y < SH; ++y) {
            for (UINT x = 0; x < SW; ++x) {
                const size_t off = static_cast<size_t>(y) * rowbytes +
                                   static_cast<size_t>(x) * bpp;
                bool pdiff = false;
                for (size_t i = 0; i < bpp; ++i) {
                    const int d = static_cast<int>(a[off + i]) - static_cast<int>(b[off + i]);
                    if (d != 0) {
                        ++diff_bytes;
                        pdiff = true;
                        const int ad = (d < 0) ? -d : d;
                        if (ad > max_abs) { max_abs = ad; }
                    }
                }
                if (pdiff) {
                    ++diff_pix;
                    const UINT gx = x / 32u, gy = y / 32u;
                    patch_mask |= (1ull << (gy * 8u + gx));
                }
            }
        }
        const uint64_t nowm = static_cast<uint64_t>(GetTickCount64());
        const uint64_t dt = (nowm >= exp_prev_t_ms) ? (nowm - exp_prev_t_ms) : 0ull;
        std::printf("[wgc-exp] stable dt=%llums diff_pix=%zu/%u diff_bytes=%zu max_abs=%d patches=0x%016llX\n",
                    static_cast<unsigned long long>(dt), diff_pix, SW * SH, diff_bytes,
                    max_abs, static_cast<unsigned long long>(patch_mask));
        std::fflush(stdout);
    }
};

WgcCapture::WgcCapture() : impl_(std::make_unique<Impl>()) {}
WgcCapture::~WgcCapture() { shutdown(); }

void WgcCapture::shutdown() {
    if (!impl_) return;
    try {
        impl_->stop_lane();
        if (impl_->arrived_hooked && impl_->pool) {
            try { impl_->pool.FrameArrived(impl_->arrived_token); } catch (...) {}
        }
        impl_->arrived_hooked = false;
        impl_->arrival.reset();
        impl_->release_queued(impl_->ctx != nullptr);
        if (impl_->session) { impl_->session.Close(); impl_->session = nullptr; }
        if (impl_->pool)    { impl_->pool.Close();    impl_->pool = nullptr; }
    } catch (...) {}
    impl_->ring.clear();
    impl_->patch.Reset();
    impl_->staging.Reset();
    impl_->ctx.Reset();
    impl_->device.Reset();
    impl_->inited = false;
}

bool WgcCapture::init(HWND hwnd, ID3D11Device* device, uint32_t buffers) {
    if (hwnd == nullptr || device == nullptr) return false;
    try { winrt::init_apartment(winrt::apartment_type::multi_threaded); } catch (...) {}
    if (buffers == 0u) buffers = 4u;
    impl_->init_hwnd = hwnd;
    impl_->init_dev = device;
    impl_->init_buffers = buffers;

    // ★ 2026-12-19 P4：重采纳/重建前先停旧 lane 并释放旧队列/借用帧。
    impl_->stop_lane();
    if (impl_->inited || impl_->ctx != nullptr) {
        impl_->release_queued(impl_->ctx != nullptr);
    }
    {
        // ★ 2026-12-19 P3：档位（MGPU_WGC_PROFILE=lowlat|balanced|smooth；显式 env 可覆盖）
        //   lowlat   : 输入队列关（最低延迟，偶发单帧 gap）
        //   balanced : 输入队列 max2（默认，延迟/流畅折中）
        //   smooth   : 输入队列 max3（最平滑，延迟最高）
        const char* prof = std::getenv("MGPU_WGC_PROFILE");
        const bool prof_smooth = (prof != nullptr) && (std::strcmp(prof, "smooth") == 0);
        const bool prof_balanced = (prof != nullptr) && (std::strcmp(prof, "balanced") == 0);
        // ★ 2026-12-19 默认档 = lowlat（未设置或其他值也按 lowlat）；显式 balanced/smooth 可切换。
        const bool prof_lowlat = !(prof_smooth || prof_balanced);
        const bool qon_prof = !prof_lowlat;
        int qm_prof = prof_smooth ? 3 : 2;
        const char* qe = std::getenv("MGPU_WGC_QUEUE");
        const bool qon = (qe != nullptr) ? (qe[0] != '0') : qon_prof;
        const char* lm = std::getenv("MGPU_WGC_LAGMARK");
        const char* l1 = std::getenv("MGPU_WGC_LAG1");
        const bool lagmark_on = (lm != nullptr && lm[0] == '1');
        const bool lag1_on = (l1 != nullptr && l1[0] == '1');
        impl_->q_enabled = qon && wgc_borrow_enabled() && !lagmark_on && !lag1_on;
        int qb = 1;
        if (const char* e = std::getenv("MGPU_WGC_QDEPTH")) { qb = std::atoi(e); }
        if (qb < 1) { qb = 1; }
        if (qb > 4) { qb = 4; }
        int qm = (qm_prof < qb) ? qb : qm_prof;
        if (const char* e = std::getenv("MGPU_WGC_QDEPTH_MAX")) { qm = std::atoi(e); }
        if (qm < qb) { qm = qb; }
        if (qm > 4) { qm = 4; }
        impl_->q_base = static_cast<uint32_t>(qb);
        impl_->q_max  = static_cast<uint32_t>(qm);
        impl_->q_cap  = impl_->q_base;
        impl_->q_last_fid = 0u;
        impl_->q_last_event_ms = 0ull;
        const char* le = std::getenv("MGPU_WGC_LANE");
        // ★ 2026-12-19 默认开启 capture lane（残影根因：取帧顺序已修复并验证颜色/MV 同帧）；
        //   MGPU_WGC_LANE=0 可回退旧 next_latest/next_queued 路径。
        const bool lane_req = (le == nullptr) || (le[0] != '0');
        impl_->lane_on = lane_req && wgc_borrow_enabled() && !lagmark_on && !lag1_on;
        int rc = 4;
        if (const char* e = std::getenv("MGPU_WGC_RAWCAP")) { rc = std::atoi(e); }
        if (rc < 2) { rc = 2; }
        if (rc > 6) { rc = 6; }
        impl_->raw_cap = static_cast<uint32_t>(rc);
        uint32_t need = 0u;
        if (impl_->q_enabled) { need = static_cast<uint32_t>(qm + 3); }
        if (impl_->lane_on) {
            const uint32_t ln = impl_->raw_cap + 3u;   // rawq + live + live_prev + 到达余量
            if (ln > need) { need = ln; }
        }
        if (need > 8u) { need = 8u; }
        if (buffers < need) { buffers = need; }
    }

    impl_->device = device;
    device->GetImmediateContext(&impl_->ctx);
    if (!impl_->ctx) return false;

    // 捕获对象：窗口（默认）或显示器（MGPU_CAPTURE_MONITOR=1）。
    // 显示器捕获不受“窗口被 overlay 完全遮挡 → DWM 不做合成 → WGC 降频”的影响；
    // 代价是拿到的是合成后的桌面，可能出现重复帧（画质/插值输入变差）。
    {
        const char* ms = std::getenv("MGPU_CAPTURE_MONITOR");
        const bool cap_mon = (ms != nullptr && ms[0] == '1');
        bool got = false;
        if (cap_mon) {
            try { impl_->item = item_for_monitor(hwnd); got = impl_->item != nullptr; }
            catch (...) { got = false; }
        }
        if (!got) {
            // ★ 2026-12-13：**必须接住 winrt 异常** —— 以前这里直接抛到 main 里变成
            //   std::terminate ⇒ 进程以 0xC0000409（__fastfail）静默死掉。
            //   任何"抓不了"的窗口（非顶层/排除捕获/跨会话）都应该只是 init 失败。
            try {
                impl_->item = item_for_window(hwnd);
            } catch (const winrt::hresult_error& e) {
                std::printf("[wgc] CreateForWindow failed hr=0x%08lX hwnd=%p\n",
                            static_cast<unsigned long>(e.code().value),
                            static_cast<void*>(hwnd));
                std::fflush(stdout);
                return false;
            } catch (...) {
                std::printf("[wgc] CreateForWindow threw (unknown) hwnd=%p\n",
                            static_cast<void*>(hwnd));
                std::fflush(stdout);
                return false;
            }
            if (!impl_->item) { return false; }
        }
        std::printf("[wgc] capture item = %s\n", (got ? "monitor" : "window"));
        std::fflush(stdout);
    }
    const auto size = impl_->item.Size();
    impl_->width  = static_cast<uint32_t>(size.Width);
    impl_->height = static_cast<uint32_t>(size.Height);
    if (impl_->width == 0u || impl_->height == 0u) return false;

    // ID3D11Device -> WinRT IDirect3DDevice
    ComPtr<IDXGIDevice> dxgi;
    if (FAILED(device->QueryInterface(IID_PPV_ARGS(&dxgi)))) return false;
    winrt::com_ptr<::IInspectable> inspectable;
    if (FAILED(CreateDirect3D11DeviceFromDXGIDevice(dxgi.Get(), inspectable.put()))) return false;
    const auto directDevice = inspectable.as<WD3D::IDirect3DDevice>();

    impl_->pool = nullptr;
    impl_->session = nullptr;
    try {
        impl_->pool = WGC::Direct3D11CaptureFramePool::CreateFreeThreaded(
            // 与老消费者一致用 **FP16 scRGB**（线性光，1.0 = 80 nits）：
            //   · BGRA8 是编码后的 SDR，HDR 桌面上 WGC 会做一次 tone-map，颜色会发灰；
            //   · FP16 拿到的就是线性值，SDR/HDR 两种链都由 colour_convert 的 Mode 决定。
            directDevice, WDX::DirectXPixelFormat::R16G16B16A16Float,
            static_cast<int32_t>(buffers), size);
        impl_->session = impl_->pool.CreateCaptureSession(impl_->item);
    } catch (const winrt::hresult_error& e) {
        std::printf("[wgc] frame pool/session failed hr=0x%08lX\n",
                    static_cast<unsigned long>(e.code().value));
        std::fflush(stdout);
        return false;
    } catch (...) {
        std::printf("[wgc] frame pool/session threw (unknown)\n");
        std::fflush(stdout);
        return false;
    }
    if (!impl_->pool || !impl_->session) { return false; }
    // ★ 2026-12-19：默认捕获光标（暂停菜单背景静止 + WGC 不抓硬件光标 ⇒ 菜单看起来"卡死"）。
    //   游戏中光标通常被游戏隐藏；如不需可 MGPU_WGC_CURSOR=0 关闭。
    {
        bool cap_cursor = true;
        if (const char* ce = std::getenv("MGPU_WGC_CURSOR")) { cap_cursor = (ce[0] != '0'); }
        try { impl_->session.IsCursorCaptureEnabled(cap_cursor); } catch (...) {}
    }
    // Win11 22H2+：边框与“附带其它窗口”都不要（会进入颜色，且增加工作量）。
    try { impl_->session.IsBorderRequired(false); } catch (...) {}
    try { impl_->session.IncludeSecondaryWindows(false); } catch (...) {}
    // ★ WGC 的投递节流：MinUpdateInterval 默认是“一个合成间隔”（~16.6ms → ≤60fps，
    //   合成器忙时更低），这是“WGC 抓到 45fps 而游戏 74fps”的根因。
    //   设 0 取消节流；个别 OS 只接受 1ms 回退，读回实际值确认。
    {
        bool ok = false;
        try {
            impl_->session.MinUpdateInterval(std::chrono::milliseconds(0));
            ok = true;
        } catch (...) { ok = false; }
        long long applied_ms = -1;
        try {
            applied_ms = std::chrono::duration_cast<std::chrono::milliseconds>(
                             impl_->session.MinUpdateInterval()).count();
        } catch (...) {}
        std::printf("[wgc] MinUpdateInterval zero %s (applied=%lldms)\n",
                    ok ? "accepted" : "REJECTED", applied_ms);
        std::fflush(stdout);
    }
    // ★ 2026-12-19 P1：注册 FrameArrived 事件（CreateFreeThreaded 内部线程只 SetEvent）
    try {
        impl_->arrival = std::make_shared<ArrivalSignal>();
        impl_->arrival->h = CreateEventW(nullptr, FALSE, FALSE, nullptr);
        if (impl_->arrival->h != nullptr) {
            auto sig = impl_->arrival;
            impl_->arrived_token = impl_->pool.FrameArrived(
                [sig](const WGC::Direct3D11CaptureFramePool&,
                      const winrt::Windows::Foundation::IInspectable&) {
                    if (sig && sig->h != nullptr) { SetEvent(sig->h); }
                });
            impl_->arrived_hooked = true;
        }
    } catch (...) { impl_->arrived_hooked = false; }
    impl_->session.StartCapture();

    // 颜色环纹理
    D3D11_TEXTURE2D_DESC td{};
    td.Width = impl_->width; td.Height = impl_->height; td.MipLevels = 1; td.ArraySize = 1;
    td.Format = impl_->fmt; td.SampleDesc.Count = 1;
    td.Usage = D3D11_USAGE_DEFAULT; td.BindFlags = D3D11_BIND_SHADER_RESOURCE;
    // 借用模式（默认）不使用整帧环；只留 1 张兜底，避免白占 4K FP16 VRAM。
    const uint32_t ring_n = wgc_borrow_enabled() ? 1u : buffers;
    impl_->ring.resize(ring_n);
    impl_->ring_fid.assign(ring_n, 0u);
    impl_->ring_qpc.assign(ring_n, 0ull);
    for (auto& t : impl_->ring) {
        if (FAILED(device->CreateTexture2D(&td, nullptr, t.GetAddressOf()))) return false;
    }

    // ★ COPY_SYNC 用的 event query（可选）
    {
        D3D11_QUERY_DESC qd{}; qd.Query = D3D11_QUERY_EVENT;
        device->CreateQuery(&qd, impl_->ev_query.GetAddressOf());
    }
    // marker patch（GPU）+ 读回 staging —— ★ 四角：patch/staging 做成 4×16（4 个 4×4 块）
    D3D11_TEXTURE2D_DESC mp{};
    mp.Width = mgpu::fg::snow::kMarkerSide; mp.Height = mgpu::fg::snow::kMarkerSide * 4u;
    mp.MipLevels = 1; mp.ArraySize = 1; mp.Format = impl_->fmt; mp.SampleDesc.Count = 1;
    mp.Usage = D3D11_USAGE_DEFAULT; mp.BindFlags = 0;
    if (FAILED(device->CreateTexture2D(&mp, nullptr, impl_->patch.GetAddressOf()))) return false;
    mp.Usage = D3D11_USAGE_STAGING; mp.BindFlags = 0; mp.CPUAccessFlags = D3D11_CPU_ACCESS_READ;
    if (FAILED(device->CreateTexture2D(&mp, nullptr, impl_->staging.GetAddressOf()))) return false;
    // ★ 验证实验：MGPU_WGC_VERIFY=1 时建 128x72 FP16 staging（16x9 块 x 8x8）
    {
        const char* ve = std::getenv("MGPU_WGC_VERIFY");
        impl_->verify_on = (ve != nullptr) && (ve[0] == '1');
        if (impl_->verify_on) {
            D3D11_TEXTURE2D_DESC vd{};
            vd.Width = impl_->kVerifyGw * impl_->kVerifyBlock;
            vd.Height = impl_->kVerifyGh * impl_->kVerifyBlock;
            vd.MipLevels = 1; vd.ArraySize = 1; vd.Format = impl_->fmt;
            vd.SampleDesc.Count = 1; vd.Usage = D3D11_USAGE_STAGING;
            vd.BindFlags = 0; vd.CPUAccessFlags = D3D11_CPU_ACCESS_READ;
            if (FAILED(device->CreateTexture2D(&vd, nullptr,
                                               impl_->verify_stage.GetAddressOf()))) {
                impl_->verify_on = false;
            }
        }
    }
    // lagmark 用的双缓冲（同样的 desc）
    {
        D3D11_TEXTURE2D_DESC lmp{};
        lmp.Width = mgpu::fg::snow::kMarkerSide;
        lmp.Height = mgpu::fg::snow::kMarkerSide * 4u;
        lmp.MipLevels = 1; lmp.ArraySize = 1; lmp.Format = impl_->fmt;
        lmp.SampleDesc.Count = 1; lmp.Usage = D3D11_USAGE_DEFAULT; lmp.BindFlags = 0;
        for (int i = 0; i < 2; ++i) {
            if (FAILED(device->CreateTexture2D(&lmp, nullptr, impl_->lpatch[i].GetAddressOf()))) return false;
        }
        lmp.Usage = D3D11_USAGE_STAGING; lmp.BindFlags = 0; lmp.CPUAccessFlags = D3D11_CPU_ACCESS_READ;
        for (int i = 0; i < 2; ++i) {
            if (FAILED(device->CreateTexture2D(&lmp, nullptr, impl_->lstage[i].GetAddressOf()))) return false;
        }
    }

    // ★ 2026-12-19 定位实验：可选采样 staging + timing
    {
        if (const char* es = std::getenv("MGPU_WGC_EXP_STABLE")) {
            impl_->exp_stable_period = std::atoi(es);
            if (impl_->exp_stable_period < 0) { impl_->exp_stable_period = 0; }
        }
        if (const char* et = std::getenv("MGPU_WGC_EXP_TIMING")) {
            impl_->exp_timing = (et[0] == '1');
        }
        if (impl_->exp_stable_period > 0) {
            D3D11_TEXTURE2D_DESC ed{};
            ed.Width = 256u; ed.Height = 256u; ed.MipLevels = 1; ed.ArraySize = 1;
            ed.Format = impl_->fmt; ed.SampleDesc.Count = 1;
            ed.Usage = D3D11_USAGE_STAGING; ed.BindFlags = 0;
            ed.CPUAccessFlags = D3D11_CPU_ACCESS_READ;
            if (FAILED(device->CreateTexture2D(&ed, nullptr,
                                               impl_->exp_stage.GetAddressOf()))) {
                std::printf("[wgc-exp] create staging failed -> stable probe disabled\n");
                impl_->exp_stable_period = 0;
            }
        }
    }
    impl_->ring_i = 0;
    impl_->inited = true;
    {
        const char* lm = std::getenv("MGPU_WGC_LAGMARK");
        const char* l1 = std::getenv("MGPU_WGC_LAG1");
        std::printf("[wgc] init: lagmark=%d lag1=%d buffers=%u borrow=%d queue=%d qdepth=%u/%u exp_stable=%d exp_timing=%d\n",
                    (lm != nullptr && lm[0] == '1') ? 1 : 0,
                    (l1 != nullptr && l1[0] == '1') ? 1 : 0, buffers,
                    wgc_borrow_enabled() ? 1 : 0,
                    impl_->q_enabled ? 1 : 0, impl_->q_cap, impl_->q_max,
                    impl_->exp_stable_period, impl_->exp_timing ? 1 : 0);
        if (impl_->verify_on) { std::printf("[wgc] verify_sample=1 (48x27 blocks)\n"); }
        { const char* pr = std::getenv("MGPU_WGC_PROFILE");
          std::printf("[wgc] profile=%s (lowlat=queue0; balanced=queue1..2; smooth=queue1..3) lane=%d rawcap=%u\n",
                      (pr != nullptr && pr[0] != '\0') ? pr : "lowlat",
                      impl_->lane_on ? 1 : 0, impl_->raw_cap);
          std::fflush(stdout); }
    }
    return true;
}

uint32_t WgcCapture::width() const { return impl_ ? impl_->width : 0u; }
uint32_t WgcCapture::height() const { return impl_ ? impl_->height : 0u; }

void WgcCapture::set_onex(bool on) {
    if (impl_) { impl_->onex.store(on, std::memory_order_relaxed); }
}

// ★ 2026-12-19（颜色动态尺寸）：检查被捕获窗口的尺寸是否变化；变化则重建 frame pool/
//   session（旧池尺寸与新窗口不一致时 WGC 不再正常交付）。重建后 ColourBridge 会在
//   update() 里按新源尺寸重建 source（sink 仍保持输出分辨率 4K，缩放由 convert pass 做）。
bool WgcCapture::refresh_size() {
    if (!impl_ || !impl_->inited || !impl_->item) { return false; }
    uint32_t nw = 0u, nh = 0u;
    try {
        const auto sz = impl_->item.Size();
        nw = static_cast<uint32_t>(sz.Width);
        nh = static_cast<uint32_t>(sz.Height);
    } catch (...) { return false; }
    if (nw == 0u || nh == 0u) { return false; }
    if (nw == impl_->width && nh == impl_->height) { return false; }
    HWND hw = impl_->init_hwnd;
    uint32_t bufs = impl_->init_buffers;
    Microsoft::WRL::ComPtr<ID3D11Device> dev = impl_->init_dev;
    if (hw == nullptr || dev == nullptr) { return false; }
    std::printf("[wgc] item size changed %ux%u -> %ux%u: recreate capture pool/session\n",
                impl_->width, impl_->height, nw, nh);
    std::fflush(stdout);
    shutdown();
    return init(hw, dev.Get(), bufs);
}

bool WgcCapture::wait_arrival(uint32_t timeout_ms) {
    if (!impl_ || !impl_->arrival || impl_->arrival->h == nullptr) { return false; }
    return WaitForSingleObject(impl_->arrival->h, static_cast<DWORD>(timeout_ms)) ==
           WAIT_OBJECT_0;
}

bool WgcCapture::verify_sample(ID3D11Texture2D* tex, float* out_luma,
                               uint32_t gw, uint32_t gh) {
    if (!impl_ || !impl_->verify_on || !impl_->verify_stage || !impl_->ctx ||
        tex == nullptr || out_luma == nullptr || gw == 0u || gh == 0u) {
        return false;
    }
    Impl& I = *impl_;
    if (gw > I.kVerifyGw || gh > I.kVerifyGh) { return false; }
    D3D11_TEXTURE2D_DESC sd{};
    tex->GetDesc(&sd);
    const UINT B = I.kVerifyBlock;
    if (sd.Width < B || sd.Height < B) { return false; }
    for (uint32_t gy = 0; gy < gh; ++gy) {
        for (uint32_t gx = 0; gx < gw; ++gx) {
            const double fx = (static_cast<double>(gx) + 0.5) / static_cast<double>(gw);
            const double fy = (static_cast<double>(gy) + 0.5) / static_cast<double>(gh);
            UINT cx = static_cast<UINT>(fx * static_cast<double>(sd.Width));
            UINT cy = static_cast<UINT>(fy * static_cast<double>(sd.Height));
            if (cx + B > sd.Width) { cx = sd.Width - B; }
            if (cy + B > sd.Height) { cy = sd.Height - B; }
            const D3D11_BOX box{ cx, cy, 0u, cx + B, cy + B, 1u };
            I.ctx->CopySubresourceRegion(I.verify_stage.Get(), 0u, gx * B, gy * B, 0u,
                                         tex, 0u, &box);
        }
    }
    D3D11_MAPPED_SUBRESOURCE m{};
    if (FAILED(I.ctx->Map(I.verify_stage.Get(), 0u, D3D11_MAP_READ, 0u, &m)) ||
        m.pData == nullptr) { return false; }
    const bool fp16 = (sd.Format == DXGI_FORMAT_R16G16B16A16_FLOAT);
    const bool r10 = (sd.Format == DXGI_FORMAT_R10G10B10A2_UNORM ||
                      sd.Format == DXGI_FORMAT_R10G10B10A2_TYPELESS);
    if (!fp16 && !r10) { I.ctx->Unmap(I.verify_stage.Get(), 0u); return false; }
    for (uint32_t gy = 0; gy < gh; ++gy) {
        for (uint32_t gx = 0; gx < gw; ++gx) {
            double sum = 0.0;
            for (UINT y = 0; y < B; ++y) {
                const uint8_t* row = static_cast<const uint8_t*>(m.pData) +
                    static_cast<size_t>(gy * B + y) * m.RowPitch;
                for (UINT x = 0; x < B; ++x) {
                    float l = 0.0f;
                    if (fp16) {
                        const uint16_t* p = reinterpret_cast<const uint16_t*>(row + (gx * B + x) * 8u);
                        const float r = marker_half_to_f32(p[0]);
                        const float g = marker_half_to_f32(p[1]);
                        const float b = marker_half_to_f32(p[2]);
                        l = (r > g) ? ((r > b) ? r : b) : ((g > b) ? g : b);
                    } else {
                        uint32_t v = 0u;
                        std::memcpy(&v, row + (gx * B + x) * 4u, 4u);
                        const float r = static_cast<float>(v & 0x3FFu) / 1023.0f;
                        const float g = static_cast<float>((v >> 10) & 0x3FFu) / 1023.0f;
                        const float b = static_cast<float>((v >> 20) & 0x3FFu) / 1023.0f;
                        l = (r > g) ? ((r > b) ? r : b) : ((g > b) ? g : b);
                    }
                    sum += static_cast<double>(l);
                }
            }
            out_luma[gy * gw + gx] = static_cast<float>(sum / static_cast<double>(B * B));
        }
    }
    I.ctx->Unmap(I.verify_stage.Get(), 0u);
    return true;
}

namespace {
// WGC 帧 -> ID3D11Texture2D（不接管生命周期：调用方负责 frame.Close()）
ComPtr<ID3D11Texture2D> wgc_surface_tex(
    const WGC::Direct3D11CaptureFrame& frame) {
    ComPtr<ID3D11Texture2D> tex;
    if (!frame) return tex;
    Microsoft::WRL::ComPtr<::Windows::Graphics::DirectX::Direct3D11::IDirect3DDxgiInterfaceAccess> access;
    if (FAILED(winrt::get_unknown(frame.Surface())->QueryInterface(IID_PPV_ARGS(&access)))) {
        return tex;
    }
    (void)access->GetInterface(IID_PPV_ARGS(&tex));
    return tex;
}
}  // namespace

bool WgcCapture::next(FrameArrival& out) {
    if (!impl_ || !impl_->inited) return false;
    auto frame = impl_->pool.TryGetNextFrame();
    if (!frame) return false;
    ComPtr<ID3D11Texture2D> tex = wgc_surface_tex(frame);
    if (!tex) { frame.Close(); return false; }
    const bool ok = emit(tex.Get(), out);
    if (ok && wgc_borrow_enabled()) {
        // 借用模式：out.native 直接指向 WGC 纹理，必须持有 frame 到后续轮次。
        if (impl_->live_prev) {
            impl_->drain_before_release();
            impl_->live_prev.Close(); impl_->live_prev_tex = nullptr;
        }
        impl_->live_prev = impl_->live; impl_->live_prev_tex = impl_->live_tex;
        impl_->live = frame; impl_->live_tex = tex;
    } else {
        frame.Close();
    }
    return ok;
}

// ★ 2026-12-12：抽干帧池但**只拷最新一帧**（拷贝 4 → 1）。旧帧必须 Close（否则
//   WGC 池不再给新帧），但**不拷贝** —— `loop: dr` 的 8~9ms 就是那几张 4K 拷贝。
bool WgcCapture::next_from_lane(FrameArrival& out) {
    if (!impl_ || !impl_->inited || !impl_->lane_on) return false;
    Impl& I = *impl_;
    // ★ 惰性启动：warmup 走旧 next() 路径，首次真正 acquire 时才起 lane，
    //   并清掉旧路径/warmup 残留，避免启动积压把 colq 常驻抬高。
    if (!I.lane_thread.joinable()) {
        for (auto& q : I.colq) { if (q.frame) { q.frame.Close(); } }
        I.colq.clear();
        { std::lock_guard<std::mutex> lk(I.lane_mu);
          for (auto& q : I.rawq) { if (q.frame) { q.frame.Close(); } }
          I.rawq.clear(); }
        // ★ 启动前把 MEASURE/warmup 留下的 WGC 池积压清掉，只保留最新一帧，
        //   否则 lane 一开就把 4–6 帧旧历史抽进 rawq，colq 会永久背 1–3 帧延迟。
        {
            WGC::Direct3D11CaptureFrame kept{ nullptr };
            for (uint32_t n = 0; n < 64u; ++n) {
                auto f = I.pool.TryGetNextFrame();
                if (!f) { break; }
                if (kept) { kept.Close(); }
                kept = f;
            }
            if (kept) {
                Impl::QColour q; q.frame = kept;
                q.arrive = static_cast<uint64_t>(GetTickCount64());
                q.sysrel_us = static_cast<uint64_t>(kept.SystemRelativeTime().count() / 10);
                std::lock_guard<std::mutex> lk(I.lane_mu);
                I.rawq.push_back(std::move(q));
            }
        }
        I.lane_stop.store(false);
        I.lane_thread = std::thread([this]() { impl_->lane_loop(); });
    }
    // ★ 两轮借用生命周期（与旧 next_latest 一致）：只释放上上帧（live_prev），
    //   上帧从 live 移到 live_prev 继续持有到下一轮，降低 GPU 拷贝未完成即回收纹理的风险。
    if (I.live_prev) {
        I.drain_before_release();
        I.live_prev.Close();
        I.live_prev_tex = nullptr;
    }
    I.live_prev = I.live;
    I.live_prev_tex = I.live_tex;
    I.live = nullptr;
    I.live_tex = nullptr;
    // 1) 把 lane 已收走的 rawq 一次性搬到本地（不阻塞 lane），逐帧解 marker + 去重入 colq。
    std::deque<Impl::QColour> batch;
    {
        std::unique_lock<std::mutex> lk(I.lane_mu);
        if (I.rawq.empty()) {
            I.lane_cv.wait_for(lk, std::chrono::milliseconds(1),
                               [&] { return !I.rawq.empty() || I.lane_stop.load(); });
        }
        batch.swap(I.rawq);
    }
    const bool onex_now = I.onex.load(std::memory_order_relaxed);
    for (auto& q : batch) {
        if (!q.tex && q.frame) { q.tex = wgc_surface_tex(q.frame); }
        if (!q.tex) { if (q.frame) q.frame.Close(); continue; }
        if (onex_now) {
            // ★ 1X/菜单：生产端 marker 冻结/缺失，不能按 fid 去重（否则实时的菜单/
            //   加载画面全被当重复丢弃 → worker Skip、主线程 take 卡 ~1s）。
            //   跳过 marker 解码（Map 同步 ~15ms/帧也省掉），每帧都作为新颜色交付。
            q.fid = 0u;
            q.qpc = static_cast<uint64_t>(GetTickCount64());
            q.marker_ok = false;
            I.colq.push_back(std::move(q));
            continue;
        }
        uint32_t fid = 0u;
        uint64_t qpc = 0ull;
        const bool mok = I.read_marker_tex(q.tex.Get(), &fid, &qpc);
        marker_stat_note(mok);
        // WGC 合法重复合成帧（同一 marker 身份）→ 立即丢弃，不占输入队列。
        if (mok && I.q_last_fid != 0u && fid == I.q_last_fid) {
            ++I.q_dup;
            if (q.frame) q.frame.Close();
            continue;
        }
        if (mok) { I.q_last_fid = fid; }
        q.fid = fid;
        q.qpc = mok ? qpc : static_cast<uint64_t>(GetTickCount64());
        q.marker_ok = mok;
        I.colq.push_back(std::move(q));
    }
    if (I.colq.empty()) { return false; }
    // 2) 最旧优先返回；lane 也按档位限制 colq 深度（lowlat=1 / balanced=2 / smooth=3）。
    //    稳态 lane 逐帧供给不应积压；这里只在启动/异常积压时丢最旧，防止延迟被永久抬高。
    const size_t qcap = I.q_enabled ? static_cast<size_t>(I.q_max) : 1u;
    while (I.colq.size() > qcap) {
        auto& old = I.colq.front();
        if (old.marker_ok) { ++I.q_drops; }
        if (old.frame) old.frame.Close();
        I.colq.pop_front();
    }
    Impl::QColour e = std::move(I.colq.front());
    I.colq.pop_front();
    I.live = e.frame;
    I.live_tex = e.tex;
    out = {};
    out.frame_id = e.fid;
    out.qpc_ms = e.qpc;
    out.arrive_ms = e.arrive;
    out.sysrel_us = e.sysrel_us;
    out.flags = e.marker_ok ? 0u : 1u;
    D3D11_TEXTURE2D_DESC td{};
    e.tex->GetDesc(&td);
    out.width = td.Width;
    out.height = td.Height;
    out.native = e.tex.Get();
    ++I.lane_pops;
    if ((I.lane_pops % 300ull) == 0ull) {
        size_t qsz = 0u, rsz = 0u;
        { std::lock_guard<std::mutex> lk(I.lane_mu); rsz = I.rawq.size(); }
        qsz = I.colq.size();
        std::printf("[wgc-lane] n=%llu colq=%llu rawq=%llu raw_drop=%llu dup=%llu rawcap=%u\n",
                    static_cast<unsigned long long>(I.lane_pops),
                    static_cast<unsigned long long>(qsz),
                    static_cast<unsigned long long>(rsz),
                    static_cast<unsigned long long>(I.lane_drops),
                    static_cast<unsigned long long>(I.q_dup),
                    I.raw_cap);
        std::fflush(stdout);
    }
    return true;
}

bool WgcCapture::next_latest(FrameArrival& out) {
    if (!impl_ || !impl_->inited) return false;
    if (impl_->lane_on) return next_from_lane(out);
    // 上一轮借用的帧到这次才释放（borrow 模式：native 直接指向 WGC 纹理）
    static const bool borrow = wgc_borrow_enabled();
    if (impl_->live_prev) {
        if (borrow) { impl_->drain_before_release(); }
        impl_->live_prev.Close(); impl_->live_prev_tex = nullptr;
    }
    impl_->live_prev = impl_->live; impl_->live_prev_tex = impl_->live_tex;
    impl_->live = nullptr; impl_->live_tex = nullptr;
    // ★ 2026-12-19 定位实验：上一拍抽样的同一帧 now（此时 live_prev_tex 仍是那帧）
    if (impl_->exp_prev_valid && impl_->live_prev_tex != nullptr) {
        std::vector<uint8_t> cur;
        if (impl_->exp_snapshot(impl_->live_prev_tex.Get(), cur)) {
            impl_->exp_compare_and_print(cur,
                impl_->fmt == DXGI_FORMAT_R16G16B16A16_FLOAT);
        }
        impl_->exp_prev_valid = false;
    }
    // ★ lagmark：延迟一帧读 marker（见 impl 里的说明）。
    static const bool lagmark = [] {
        const char* e = std::getenv("MGPU_WGC_LAGMARK");
        return (e != nullptr) && (e[0] == '1');
    }();
    // ★★ 2026-12-13（**关键**）：`MGPU_WGC_NOFAST=1` 时**不抽干**（每批只取 1 帧），
    //   但仍然走 lagmark 的**延迟 marker**（Map 不阻塞）。
    //   注意：之前 NOFAST 直接走 `cap.next()`（旧 emit，含同步 Map）⇒ dr 3.2→22.5ms，
    //   那不是"抽干"的错，而是"同步 Map"的错。两者必须组合。
    static const bool nofast = [] {
        const char* e = std::getenv("MGPU_WGC_NOFAST");
        return e != nullptr && e[0] == '1';
    }();
    if (lagmark) {
        // 1) 取帧：默认抽干取最新；NOFAST 时只取 1 帧（不丢中间帧）
        WGC::Direct3D11CaptureFrame cur{ nullptr };
        ComPtr<ID3D11Texture2D> curTex;
        for (;;) {
            auto f = impl_->pool.TryGetNextFrame();
            if (!f) { break; }
            ComPtr<ID3D11Texture2D> t = wgc_surface_tex(f);
            if (!t) { f.Close(); continue; }
            if (cur) { cur.Close(); }
            cur = f; curTex = t;
            if (nofast) { break; }
        }
        if (!cur || !curTex) { return false; }
        // ★ 2026-12-19 定位实验（lagmark 路径）：比较上一拍抽样的同一帧 (lm_prev_tex)
        if (impl_->exp_prev_valid && impl_->lm_prev_tex != nullptr) {
            std::vector<uint8_t> snap;
            if (impl_->exp_snapshot(impl_->lm_prev_tex.Get(), snap)) {
                impl_->exp_compare_and_print(snap,
                    impl_->fmt == DXGI_FORMAT_R16G16B16A16_FLOAT);
            }
            impl_->exp_prev_valid = false;
        }
        if (impl_->exp_stable_period > 0 &&
            ((++impl_->exp_frame_no % static_cast<uint32_t>(impl_->exp_stable_period)) == 0u)) {
            if (impl_->exp_snapshot(curTex.Get(), impl_->exp_prev_snap)) {
                impl_->exp_prev_valid = true;
                impl_->exp_prev_t_ms = static_cast<uint64_t>(GetTickCount64());
                const int64_t sr_ms = std::chrono::duration_cast<std::chrono::milliseconds>(
                    cur.SystemRelativeTime()).count();
                impl_->exp_prev_sr_ms = sr_ms;
                std::printf("[wgc-exp] snap n=%u sr_ms=%lld deliver_age_ms=%lld\n",
                            impl_->exp_frame_no,
                            static_cast<long long>(sr_ms),
                            static_cast<long long>(static_cast<int64_t>(impl_->exp_prev_t_ms) - sr_ms));
                std::fflush(stdout);
            }
        }
        // 2) 只**提交**本帧的 marker 拷贝（不 Map）
        D3D11_TEXTURE2D_DESC ctd{};
        curTex->GetDesc(&ctd);
        const UINT mw = mgpu::fg::snow::kMarkerSide;
        const UINT mh = mgpu::fg::snow::kMarkerSide;
        if (impl_->lpatch[impl_->lm_i] != nullptr) {
            for (int ci = 0; ci < 4; ++ci) {
                uint32_t cx = 0u, cy = 0u;
                mgpu::fg::snow::marker_corner(static_cast<uint32_t>(ci), ctd.Width, ctd.Height,
                                              &cx, &cy);
                const D3D11_BOX box{ cx, cy, 0, cx + mw, cy + mh, 1 };
                impl_->ctx->CopySubresourceRegion(impl_->lpatch[impl_->lm_i].Get(), 0, 0,
                                                  static_cast<UINT>(ci) * mh, 0,
                                                  curTex.Get(), 0, &box);
            }
            impl_->ctx->CopyResource(impl_->lstage[impl_->lm_i].Get(),
                                     impl_->lpatch[impl_->lm_i].Get());
        }
        // 3) 读**上一帧**的 marker（已提交一帧，早完成 ⇒ 不阻塞），输出上一帧的 tex
        bool ok = false;
        if (impl_->lm_prev_tex_valid && impl_->lm_prev_tex != nullptr) {
            out.frame_id = 0u;
            out.qpc_ms   = static_cast<uint64_t>(GetTickCount64());
            out.flags    = 1u;
            D3D11_MAPPED_SUBRESOURCE m{};
            bool dec_ok = false;
            if (impl_->lstage[impl_->lm_prev_i] != nullptr &&
                SUCCEEDED(impl_->ctx->Map(impl_->lstage[impl_->lm_prev_i].Get(), 0,
                                          D3D11_MAP_READ, 0, &m))) {
                const size_t bpp = (impl_->fmt == DXGI_FORMAT_R16G16B16A16_FLOAT) ? 8u : 4u;
                uint8_t bytes[4]{};
                int good = 0;
                for (int ci = 0; ci < 4; ++ci) {
                    const uint8_t* base = static_cast<const uint8_t*>(m.pData) +
                                          static_cast<size_t>(ci * mh) * m.RowPitch;
                    uint8_t b2 = 0u;
                    if (decode_marker_block(base, m.RowPitch, bpp, mw,
                                            mgpu::fg::snow::kMarkerCells, &b2)) {
                        bytes[ci] = b2;
                        ++good;
                    }
                }
                impl_->ctx->Unmap(impl_->lstage[impl_->lm_prev_i].Get(), 0);
                if (good >= 1) {
                    const uint32_t code = static_cast<uint32_t>(bytes[0]) |
                                          (static_cast<uint32_t>(bytes[1]) << 8) |
                                          (static_cast<uint32_t>(bytes[2]) << 16) |
                                          (static_cast<uint32_t>(bytes[3]) << 24);
                    if (mgpu::fg::snow::code_valid(code)) {
                        out.frame_id = mgpu::fg::snow::seq_from_payload(code);
                        out.qpc_ms   = mgpu::fg::snow::ms_from_payload(code);
                        out.flags    = 0u;
                        dec_ok = true;
                    }
                }
            }
            marker_stat_note(dec_ok);
            D3D11_TEXTURE2D_DESC ptd{};
            impl_->lm_prev_tex->GetDesc(&ptd);
            out.width  = ptd.Width;
            out.height = ptd.Height;
            out.native = impl_->lm_prev_tex.Get();   // 借用（由 lm_prev 持有到下次）
            ok = true;
        }
        // 4) prev = cur；释放更早的
        if (impl_->lm_prev_tex_valid) { impl_->lm_prev.Close(); impl_->lm_prev_tex = nullptr; }
        impl_->lm_prev = cur; impl_->lm_prev_tex = curTex;
        impl_->lm_prev_tex_valid = true;
        impl_->lm_prev_i = impl_->lm_i;
        impl_->lm_i ^= 1u;
        {
            static uint32_t n = 0; ++n;
            if ((n % 300u) == 0u) {
                const uint64_t nowm = static_cast<uint64_t>(GetTickCount64());
                const uint32_t age = out.frame_id ? static_cast<uint32_t>((nowm - (out.qpc_ms & 0xFFFu)) & 0xFFFu) : 0u;
                std::printf("[wgc] lagmark emit: n=%u fid=%u age=%ums\n", n, out.frame_id, age);
                std::fflush(stdout);
            }
        }
        return ok;
    }
    // ★ `MGPU_WGC_LAG1=1`：只处理**上一轮留下**的那一帧（已合成完成 ⇒ marker 的
    //   Map(READ)/4K 拷贝都不再等一帧），seq 仍是该帧自己的 marker ⇒ 配对精度不变。
    static const bool lag1 = [] {
        const char* e = std::getenv("MGPU_WGC_LAG1");
        return (e != nullptr) && (e[0] == '1');
    }();
    if (lag1) {
        uint32_t piled = 0u;
        while (piled < 64u) {
            auto frame = impl_->pool.TryGetNextFrame();
            if (!frame) { break; }
            ++piled;
            ComPtr<ID3D11Texture2D> tex = wgc_surface_tex(frame);
            if (!tex) { frame.Close(); continue; }
            if (impl_->pend) { impl_->pend.Close(); }
            impl_->pend = frame;
            impl_->pend_tex = tex;
        }
        if (!impl_->pend || !impl_->pend_tex) { return false; }
        WGC::Direct3D11CaptureFrame use = impl_->pend;
        ComPtr<ID3D11Texture2D> useTex = impl_->pend_tex;
        impl_->pend = nullptr;
        impl_->pend_tex = nullptr;
        const bool ok = emit(useTex.Get(), out);
        if (ok && wgc_borrow_enabled()) {
            // 借用模式下 out.native 指向 useTex，不能在返回前 Close()；
            // 与 next_latest 一致把 frame 持有到后续轮次。
            if (impl_->live_prev) {
                impl_->drain_before_release();
                impl_->live_prev.Close(); impl_->live_prev_tex = nullptr;
            }
            impl_->live_prev = impl_->live; impl_->live_prev_tex = impl_->live_tex;
            impl_->live = use; impl_->live_tex = useTex;
        } else {
            use.Close();
        }
        return ok;
    }
    WGC::Direct3D11CaptureFrame held{ nullptr };
    ComPtr<ID3D11Texture2D> heldTex;
    // ★ 诊断用时钟（抽帧段也要计时）
    LARGE_INTEGER fq{}, q0{}, q1{};
    QueryPerformanceFrequency(&fq);
    auto ms0 = [&]() {
        LARGE_INTEGER t{};
        QueryPerformanceCounter(&t);
        return static_cast<double>(t.QuadPart) * 1000.0 / static_cast<double>(fq.QuadPart);
    };
    const double t_loop0 = ms0();
    uint32_t drained = 0u;
    while (drained < 64u) {
        auto frame = impl_->pool.TryGetNextFrame();
        if (!frame) { break; }
        ++drained;
        ComPtr<ID3D11Texture2D> tex = wgc_surface_tex(frame);
        if (!tex) { frame.Close(); continue; }
        if (held) { held.Close(); }      // 更旧的一帧：丢弃，不拷贝
        held = frame;
        heldTex = tex;
    }
    if (!held || !heldTex) { return false; }
    // ★ 2026-12-19 定位实验：刚取到帧 N 时立即采样一次棋盘格（T0），下一拍再采样同一帧比较
    if (impl_->exp_stable_period > 0 &&
        ((++impl_->exp_frame_no % static_cast<uint32_t>(impl_->exp_stable_period)) == 0u)) {
        if (impl_->exp_snapshot(heldTex.Get(), impl_->exp_prev_snap)) {
            impl_->exp_prev_valid = true;
            impl_->exp_prev_t_ms = static_cast<uint64_t>(GetTickCount64());
            const int64_t sr_ms = std::chrono::duration_cast<std::chrono::milliseconds>(
                held.SystemRelativeTime()).count();
            impl_->exp_prev_sr_ms = sr_ms;
            std::printf("[wgc-exp] snap n=%u sr_ms=%lld deliver_age_ms=%lld\n",
                        impl_->exp_frame_no,
                        static_cast<long long>(sr_ms),
                        static_cast<long long>(static_cast<int64_t>(impl_->exp_prev_t_ms) - sr_ms));
            std::fflush(stdout);
        }
    }
    // ★ 2026-12-16（LAGMARK=0 当前帧稳定试验）：证据显示 lag0 残影来自
    //   WGC 当前帧纹理在送达时尚未完全稳定（待 copy/合成），而非 ring/配对协议。
    //   MGPU_WGC_SETTLE_MS=N：交付前等 N ms 让纹理完成（用小延迟换稳定画面）；0=关。
    {
        static const double s_settle_ms = []() {
            const char* e = std::getenv("MGPU_WGC_SETTLE_MS");
            // ★ 2026-12-16 lock_frame 风格：默认不再 Sleep；marker 同步 Map + 颜色拷贝同步。
            const double v = (e != nullptr && e[0] != 0) ? std::atof(e) : 0.0;
            return (v > 0.0) ? ((v > 50.0) ? 50.0 : v) : 0.0;
        }();
        if (s_settle_ms > 0.0) { Sleep(static_cast<DWORD>(s_settle_ms + 0.5)); }
    }
    // ★ 诊断：分段计时（抽帧 / 一次拷贝 / Close），每 60 次打一行
    const double t_drain1 = ms0();
    const double t_emit0 = t_drain1;
    const bool ok = emit(heldTex.Get(), out);
    const double t_emit1 = ms0();
    if (impl_->exp_timing) {
        const double ems = t_emit1 - t_emit0;
        impl_->exp_t_emit_sum += ems;
        if (ems > impl_->exp_t_emit_max) { impl_->exp_t_emit_max = ems; }
        if ((++impl_->exp_t_n % 300u) == 0u) {
            const double n = 300.0;
            std::printf("[wgc-exp] timing n=300 emit_avg=%.3f max=%.3f rel_avg=%.3f rel_max=%.3f rel_gt1=%llu map_n=%llu map_avg=%.3f map_max=%.3f map_gt1=%llu\n",
                        impl_->exp_t_emit_sum / n, impl_->exp_t_emit_max,
                        impl_->exp_t_rel_sum / n, impl_->exp_t_rel_max,
                        static_cast<unsigned long long>(impl_->exp_t_rel_gt1),
                        static_cast<unsigned long long>(impl_->exp_t_map_n),
                        (impl_->exp_t_map_n > 0u)
                            ? (impl_->exp_t_map_sum / static_cast<double>(impl_->exp_t_map_n)) : 0.0,
                        impl_->exp_t_map_max,
                        static_cast<unsigned long long>(impl_->exp_t_map_gt1));
            std::fflush(stdout);
            impl_->exp_t_emit_sum = impl_->exp_t_emit_max = 0.0;
            impl_->exp_t_rel_sum = impl_->exp_t_rel_max = 0.0;
            impl_->exp_t_rel_gt1 = 0u;
            impl_->exp_t_map_sum = impl_->exp_t_map_max = 0.0;
            impl_->exp_t_map_gt1 = 0u;
            impl_->exp_t_map_n = 0u;
        }
    }
    {
        // ★ 2026-12-16：无论 borrow 与否都持有本源帧到下一个 drain（NOCOPY=0 时 CopyResource 异步，
        //   立即 Close 会让源纹理回池覆盖 → 重影）。消费端读的是 ring（!borrow）或该纹理（borrow）。
        if (ok) { impl_->live = held; impl_->live_tex = heldTex; }
        else { held.Close(); }
    }
    const double t_close = ms0();
    (void)q0; (void)q1; (void)q1;
    {
        static double s_emit = 0.0, s_close = 0.0;
        static uint64_t s_n = 0u, s_drained = 0u, s_maxdrain = 0u;
        static double s_drain = 0.0;
        s_drain += (t_drain1 - t_loop0);
        s_emit += (t_emit1 - t_emit0);
        s_close += (t_close - t_emit1);
        s_drained += drained;
        if (drained > s_maxdrain) { s_maxdrain = drained; }
        if ((++s_n % 600u) == 0u) {
            std::printf("[wgc] next_latest: drain=%.2fms emit=%.2fms close=%.2fms drained/loop=%.2f max=%llu (n=%llu)\n",
                        s_drain / 600.0, s_emit / 600.0, s_close / 600.0,
                        static_cast<double>(s_drained) / 600.0,
                        static_cast<unsigned long long>(s_maxdrain),
                        static_cast<unsigned long long>(s_n));
            std::fflush(stdout);
            s_drain = s_emit = s_close = 0.0; s_drained = 0u; s_maxdrain = 0u;
        }
    }
    return ok;
}

// ★ 2026-12-19 P2：lock_frame 式输入颜色队列。
//   - 全量 drain WGC frame pool（不再 next_latest 丢中间帧）；
//   - marker 身份去重：WGC 重复交付立即 Close，不入队；
//   - 队列最旧优先；深度是上限不是固定延迟（只有一帧就立刻返回，稳态不加 latency）；
//   - 棘轮：即将溢出丢真实帧才升档（base 2 -> max 3），15s 无溢出慢降回 base。
bool WgcCapture::next_queued(FrameArrival& out) {
    if (!impl_ || !impl_->inited) return false;
    if (impl_->lane_on) return next_from_lane(out);
    if (!impl_->q_enabled) return next_latest(out);
    Impl& I = *impl_;
    // 上一帧已交给 ColourBridge.update（D3D11 拷贝）；先确认 GPU 读完再释放借用帧。
    if (I.live || I.live_prev) {
        I.drain_before_release();
        if (I.live_prev) { I.live_prev.Close(); I.live_prev_tex = nullptr; }
        if (I.live) { I.live.Close(); I.live_tex = nullptr; }
    }
    // 1) 全量 drain（上限 64 防失控）
    uint32_t drained = 0u;
    while (drained < 64u) {
        auto frame = I.pool.TryGetNextFrame();
        if (!frame) { break; }
        ++drained;
        ComPtr<ID3D11Texture2D> tex = wgc_surface_tex(frame);
        if (!tex) { frame.Close(); continue; }
        uint32_t fid = 0u;
        uint64_t qpc = 0ull;
        bool mok = false;
        if (I.onex.load(std::memory_order_relaxed)) {
            // ★ 1X/菜单：跳过 marker 去重，每帧都是新颜色（见 set_onex）。
        } else {
            mok = I.read_marker_tex(tex.Get(), &fid, &qpc);
            marker_stat_note(mok);
            // WGC 合法重复交付（同一 marker 身份）→ 立即回池，不算输入帧。
            if (mok && I.q_last_fid != 0u && fid == I.q_last_fid) {
                ++I.q_dup;
                frame.Close();
                continue;
            }
            if (mok) { I.q_last_fid = fid; }
        }
        Impl::QColour q;
        q.frame = frame;
        q.tex = tex;
        q.fid = fid;
        q.qpc = mok ? qpc : static_cast<uint64_t>(GetTickCount64());
        q.marker_ok = mok;
        I.colq.push_back(std::move(q));
    }
    const ULONGLONG nowm = static_cast<ULONGLONG>(GetTickCount64());
    // 2) 棘轮快升：只有队列装不下（即将丢真实帧）才加 1 档。
    bool overflow = I.colq.size() > I.q_cap;
    if (overflow && I.q_cap < I.q_max) {
        const uint32_t old = I.q_cap;
        while (I.q_cap < I.q_max && I.colq.size() > I.q_cap) { ++I.q_cap; }
        ++I.q_ups;
        I.q_last_event_ms = nowm;
        std::printf("[wgc-q] cap %u -> %u (overflow q=%llu up=%llu)\n",
                    old, I.q_cap, static_cast<unsigned long long>(I.colq.size()),
                    static_cast<unsigned long long>(I.q_ups));
        std::fflush(stdout);
        overflow = I.colq.size() > I.q_cap;
    }
    // 3) 仍超上限：丢最旧（真实帧才计 q_drops）
    while (I.colq.size() > I.q_cap) {
        auto& f = I.colq.front();
        if (f.marker_ok) { ++I.q_drops; }
        f.frame.Close();
        I.colq.pop_front();
        I.q_last_event_ms = nowm;
        overflow = true;
    }
    if (overflow) { I.q_last_event_ms = nowm; }
    // 4) 慢降：只有队列已经排空（pop 后为空）且 10s 无溢出 → 回 base。
    //    队列里还压着帧时（q>=2，pop 后仍有 1 帧）说明缓冲正在被使用，不能降档，
    //    否则下一拍会立刻 1->2 抖动循环。
    if (I.q_cap > I.q_base && I.colq.size() <= 1u && I.q_last_event_ms != 0ull &&
        nowm > I.q_last_event_ms && (nowm - I.q_last_event_ms) >= 10000ull) {
        const uint32_t old = I.q_cap;
        --I.q_cap;
        ++I.q_downs;
        I.q_last_event_ms = nowm;
        std::printf("[wgc-q] cap %u -> %u (stable 10s down=%llu)\n",
                    old, I.q_cap, static_cast<unsigned long long>(I.q_downs));
        std::fflush(stdout);
    }
    if (I.colq.empty()) { return false; }
    // 5) 最旧优先输出
    Impl::QColour e = std::move(I.colq.front());
    I.colq.pop_front();
    I.live = e.frame;
    I.live_tex = e.tex;
    out = {};
    out.frame_id = e.fid;
    out.qpc_ms = e.qpc;
    out.arrive_ms = e.arrive;
    out.sysrel_us = e.sysrel_us;
    out.flags = e.marker_ok ? 0u : 1u;
    D3D11_TEXTURE2D_DESC td{};
    e.tex->GetDesc(&td);
    out.width = td.Width;
    out.height = td.Height;
    out.native = e.tex.Get();
    ++I.q_acq;
    if ((I.q_acq % 300ull) == 0ull) {
        std::printf("[wgc-q] n=%llu cap=%u/%u q=%llu dup=%llu up=%llu down=%llu drop=%llu\n",
                    static_cast<unsigned long long>(I.q_acq), I.q_cap, I.q_max,
                    static_cast<unsigned long long>(I.colq.size()),
                    static_cast<unsigned long long>(I.q_dup),
                    static_cast<unsigned long long>(I.q_ups),
                    static_cast<unsigned long long>(I.q_downs),
                    static_cast<unsigned long long>(I.q_drops));
        std::fflush(stdout);
    }
    return true;
}

bool WgcCapture::emit(ID3D11Texture2D* src, FrameArrival& out) {
    ID3D11Texture2D* const tex = src;
    if (tex == nullptr) { return false; }

    // ========================================================================
    // 2026-12-16（按 lock_frame 做法改造 LAGMARK=0）：
    //   1) 先从**当前 WGC 帧**读 marker：四角 6x6 拷进 patch/staging，Map
    //      （DO_NOT_WAIT 先试，忙则阻塞一次；lock_frame 115_marker.inc 同序）；
    //      这次 Map 同时充当 GPU 同步点；
    //   2) 默认（borrow=1）跳过整帧 CopyResource/COPY_SYNC，直接返回 WGC 帧纹理；
    //      `MGPU_WGC_NOCOPY=0` 时才走旧路径：整帧 CopyResource 到自有 ring + query 等落地；
    //   3) 不再 Sleep(settle)；WGC frame 由 next_latest 的 live/live_prev 持有两轮，
    //      Close 前 drain_before_release() 确认 D3D11 GPU 已不再读该纹理。
    // ========================================================================
    static const bool borrow = wgc_borrow_enabled();   // ★ 2026-12-19：默认借用 WGC 帧纹理（NOCOPY=0 退回环拷贝）
    static const int s_marker_every = []() {
        const char* e = std::getenv("MGPU_MARKER_READ");
        if (e == nullptr || e[0] == '\0') { return 0; }
        const int v = std::atoi(e);
        return (v > 0) ? v : 0;
    }();
    static uint32_t s_marker_n = 0u;
    const bool want_marker = (s_marker_every > 0) &&
                             !impl_->onex.load(std::memory_order_relaxed) &&
                             ((s_marker_n++ % static_cast<uint32_t>(s_marker_every)) == 0u);
    MarkerReadResult mr{};
    if (want_marker) {
        D3D11_TEXTURE2D_DESC ctd{};
        tex->GetDesc(&ctd);
        const UINT mw = mgpu::fg::snow::kMarkerSide;
        const UINT mh = mgpu::fg::snow::kMarkerSide;
        for (int ci = 0; ci < 4; ++ci) {
            uint32_t cx = 0u, cy = 0u;
            mgpu::fg::snow::marker_corner(static_cast<uint32_t>(ci), ctd.Width, ctd.Height, &cx, &cy);
            const D3D11_BOX box{ cx, cy, 0, cx + mw, cy + mh, 1 };
            impl_->ctx->CopySubresourceRegion(impl_->patch.Get(), 0, 0,
                                              static_cast<UINT>(ci) * mh, 0, tex, 0, &box);
        }
        impl_->ctx->CopyResource(impl_->staging.Get(), impl_->patch.Get());
        D3D11_MAPPED_SUBRESOURCE m{};
        HRESULT hr = impl_->ctx->Map(impl_->staging.Get(), 0, D3D11_MAP_READ,
                                     D3D11_MAP_FLAG_DO_NOT_WAIT, &m);
        double map_wait_ms = 0.0;
        if (hr == DXGI_ERROR_WAS_STILL_DRAWING) {
            LARGE_INTEGER fq{}, t0{}, t1{};
            QueryPerformanceFrequency(&fq); QueryPerformanceCounter(&t0);
            hr = impl_->ctx->Map(impl_->staging.Get(), 0, D3D11_MAP_READ, 0, &m);
            QueryPerformanceCounter(&t1);
            const double wms = (fq.QuadPart > 0)
                ? (static_cast<double>(t1.QuadPart - t0.QuadPart) * 1000.0 /
                   static_cast<double>(fq.QuadPart)) : 0.0;
            map_wait_ms = wms;
            if (SUCCEEDED(hr) && wms > 1.0) {
                static bool told = false;
                if (!told) {
                    told = true;
                    std::printf("[wgc] marker staging Map waited %.2fms\n", wms);
                    std::fflush(stdout);
                }
            }
        }
        if (impl_->exp_timing) {
            ++impl_->exp_t_map_n;
            impl_->exp_t_map_sum += map_wait_ms;
            if (map_wait_ms > impl_->exp_t_map_max) { impl_->exp_t_map_max = map_wait_ms; }
            if (map_wait_ms > 1.0) { ++impl_->exp_t_map_gt1; }
        }
        if (SUCCEEDED(hr) && m.pData != nullptr) {
            const size_t bpp = (impl_->fmt == DXGI_FORMAT_R16G16B16A16_FLOAT) ? 8u : 4u;
            uint8_t bytes[4]{};
            int good = 0;
            for (int ci = 0; ci < 4; ++ci) {
                const uint8_t* base = static_cast<const uint8_t*>(m.pData) +
                                      static_cast<size_t>(ci * mh) * m.RowPitch;
                uint8_t b2 = 0u;
                if (decode_marker_block(base, m.RowPitch, bpp, mw,
                                        mgpu::fg::snow::kMarkerCells, &b2)) {
                    bytes[ci] = b2;
                    ++good;
                }
            }
            impl_->ctx->Unmap(impl_->staging.Get(), 0);
            if (good >= 1) {
                const uint32_t code = static_cast<uint32_t>(bytes[0]) |
                                      (static_cast<uint32_t>(bytes[1]) << 8) |
                                      (static_cast<uint32_t>(bytes[2]) << 16) |
                                      (static_cast<uint32_t>(bytes[3]) << 24);
                if (mgpu::fg::snow::code_valid(code)) {
                    mr.ok = true;
                    mr.frame_id = mgpu::fg::snow::seq_from_payload(code);
                    mr.qpc_ms = mgpu::fg::snow::ms_from_payload(code);
                    mr.votes = static_cast<uint32_t>(good);
                }
            }
        }
    }

    // 颜色整帧快照：lock_frame 式 keyed-mutex + CopyResource + fence；
    // 我们在 D3D11 immediate context 提交后 End(query)+Flush+GetData 等它完成。
    ID3D11Texture2D* native = nullptr;
    uint32_t ring_slot_used = 0xFFFFFFFFu;
    if (!borrow) {
        ring_slot_used = impl_->ring_i;
        auto& dst = impl_->ring[impl_->ring_i];
        impl_->ctx->CopyResource(dst.Get(), tex);
        static const bool copy_sync = [] {
            const char* e = std::getenv("MGPU_WGC_COPY_SYNC");
            return (e == nullptr) || (e[0] != '0');
        }();
        if (copy_sync && impl_->ev_query != nullptr) {
            impl_->ctx->End(impl_->ev_query.Get());
            impl_->ctx->Flush();
            BOOL done = FALSE;
            for (int spin = 0; spin < 400000; ++spin) {
                if (impl_->ctx->GetData(impl_->ev_query.Get(), &done, sizeof(done), 0) == S_OK) { break; }
                YieldProcessor();
            }
        }
        native = dst.Get();
        impl_->ring_i = (impl_->ring_i + 1u) % static_cast<uint32_t>(impl_->ring.size());
    } else {
        native = tex;
    }

    D3D11_TEXTURE2D_DESC td{};
    native->GetDesc(&td);
    if (mr.ok) {
        out.frame_id = mr.frame_id;
        out.qpc_ms   = mr.qpc_ms;
        out.flags    = 0u;
    } else {
        out.frame_id = 0u;
        out.qpc_ms   = static_cast<uint64_t>(GetTickCount64());
        out.flags    = 1u;
    }
    if (!impl_->onex.load(std::memory_order_relaxed)) { marker_stat_note(mr.ok); }
    if (ring_slot_used != 0xFFFFFFFFu && ring_slot_used < impl_->ring_fid.size()) {
        impl_->ring_fid[ring_slot_used] = out.frame_id;
        impl_->ring_qpc[ring_slot_used] = out.qpc_ms;
    }
    out.width    = td.Width;
    out.height   = td.Height;
    out.native   = native;
    {
        static uint32_t n = 0; ++n;
        if ((n % 300u) == 0u) {
            const uint64_t nowm = static_cast<uint64_t>(GetTickCount64());
            const uint32_t age = out.frame_id ? static_cast<uint32_t>((nowm - (out.qpc_ms & 0xFFFu)) & 0xFFFu) : 0u;
            std::printf("[wgc] normal emit: n=%u fid=%u age=%ums\n", n, out.frame_id, age);
            std::fflush(stdout);
        }
    }
    return true;
}

}  // namespace mgpu::fg
#endif  // _WIN32
