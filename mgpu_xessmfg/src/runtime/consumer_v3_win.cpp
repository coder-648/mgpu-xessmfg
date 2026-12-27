// ============================================================================
//  mgpu_xessmfg / runtime / consumer_v2_win.cpp   （26_CONSUMER_V2 §26.11 P2）
//
//  双线程消费者：**采集/准备（A）与呈现（B）彻底分离**。
//    A：drain WGC（全排空）→ colour.convert（双 sink 交替）→ acquire_next()（严格 FIFO）
//       → 取资源池 → copy(mv/depth，先等 producer fence) → (需要时) upscale
//       → Signal(prep_fence) → push Prepared → prep fence 完成后 ack + 推进 credit
//    B：pop → 等 prep fence（5ms 超时丢帧）→ tag_res/tag_constants/set_present_id
//       → 后缓冲拷贝 → fg.present(0) → 释放池 → 推进 credit
//
//  与 v1 的关系（§26.15）：独立二进制 `mgpu_consumer_v2.exe`、独立源文件，v1 一行不改。
//  首版刻意**不带** OSD / 输入穿透 / HUDless / JSONL —— 先把 `ps=60±1` 与 `acq==pub` 做出来。
// ============================================================================
#ifdef _WIN32
#ifndef NOMINMAX
#define NOMINMAX
#endif
#include <windows.h>
#include <d3d11.h>
#include <d3d12.h>
#include <dxgi1_6.h>
#include <dcomp.h>
#include <dwmapi.h>
#include <wrl/client.h>
#include <algorithm>
#include <atomic>
#include <chrono>
#include <cmath>
#include <cstdio>
#include <cstring>
#include <ctime>
#include <cwchar>
#include <mutex>
#include <thread>
#include <vector>

#include "mgpu/core/env_flag.h"
#include "mgpu/fg/colour_bridge_win.h"
#include "mgpu/fg/mv_upscale_win.h"
#include "mgpu/fg/codec_win.h"   // §27.7 无损码流（MV + Depth）
#include "mgpu/runtime/smooth_stats.h"
#include "mgpu/runtime/present_budget.h"
#include "mgpu/runtime/pacing_governor.h"   // P29：双卡安全治理器
#include "mgpu/fg/xefg_constants.h"
#include "mgpu/fg/xess_fg_backend.h"
#include "mgpu/fg/hudless_reconstruct_win.h"   // HUDless 支撑域重建（MGPU_TAG_HUDLESS=1）
#include "mgpu/fg/osd_panel_win.h"       // OSD（分层窗口，独立于交换链）
#include "mgpu/runtime/prepared_ring.h"
#include "mgpu/runtime/producer_runtime.h"   // publish_pace（v2 必须接管 pace）
#include "mgpu/runtime/consumer_control.h"     // 三态机 + MEASURE 里算 k（设计本意）
#include "mgpu/core/fsm.h"                    // measure_stable()
#include "mgpu/core/contract.h"               // kKMin / kMeasure*
#include "mgpu/transport/wgc_capture.h"
#include "mgpu/transport/xm_consumer.h"
#include "mgpu/transport/xm_protocol.h"
#include <xess_fg/xefg_swapchain.h>          // XeFG tag 结构（与 v1 同一头）
#include <xess_fg/xefg_swapchain_d3d12.h>
#include "mgpu_shared.h"

using Microsoft::WRL::ComPtr;
using namespace mgpu::fg;

namespace {

// ---------------------------------------------------------------- 小工具 ----
double now_ms() {
    static LARGE_INTEGER f{};
    if (f.QuadPart == 0) { QueryPerformanceFrequency(&f); }
    LARGE_INTEGER n{}; QueryPerformanceCounter(&n);
    return static_cast<double>(n.QuadPart) * 1000.0 / static_cast<double>(f.QuadPart);
}
uint64_t now_us() { return static_cast<uint64_t>(now_ms() * 1000.0); }

bool exe_matches(DWORD pid, const wchar_t* exe) {
    HANDLE h = OpenProcess(PROCESS_QUERY_LIMITED_INFORMATION, FALSE, pid);
    if (h == nullptr) { return false; }
    wchar_t path[MAX_PATH]{}; DWORD cap = MAX_PATH;
    const BOOL ok = QueryFullProcessImageNameW(h, 0, path, &cap);
    CloseHandle(h);
    if (!ok) { return false; }
    const wchar_t* base = wcsrchr(path, L'\\');
    return _wcsicmp(base ? base + 1 : path, exe) == 0;
}

struct FindCtx { const wchar_t* exe; HWND found; };
BOOL CALLBACK enum_cb(HWND hw, LPARAM lp) {
    auto* c = reinterpret_cast<FindCtx*>(lp);
    DWORD pid = 0; GetWindowThreadProcessId(hw, &pid);
    if (pid != 0 && exe_matches(pid, c->exe) && IsWindowVisible(hw)) {
        RECT r{}; GetClientRect(hw, &r);
        if ((r.right - r.left) >= 320 && (r.bottom - r.top) >= 240) { c->found = hw; return FALSE; }
    }
    return TRUE;
}
HWND find_game_window(const wchar_t* exe) {
    FindCtx c{ exe, nullptr };
    EnumWindows(enum_cb, reinterpret_cast<LPARAM>(&c));
    return c.found;
}

// §27.5.4 前台模式（MGPU_V3_FOREGROUND=1）：DWM 只给"前台全屏窗口"直翻/MPO，
// 所以要让**我们的窗口**成为前台窗口（VRR 的前提）。键盘焦点仍交给游戏
// （AttachThreadInput + SetFocus），鼠标靠 WS_EX_TRANSPARENT 穿透到游戏 —— 因此
// **不需要任何输入注入**。
static HWND g_game_hwnd = nullptr;   // 供 WndProc 把焦点还给游戏

LRESULT CALLBACK WndProc(HWND hw, UINT msg, WPARAM wp, LPARAM lp) {
    if (msg == WM_DESTROY) { PostQuitMessage(0); return 0; }
    // 与 v1/lock_frame 一致：显式给出箭头游标（否则会继承/停在“转圈”的 app-starting 游标）
    if (msg == WM_SETCURSOR) {
        SetCursor(LoadCursorW(nullptr, MAKEINTRESOURCEW(32512)));  // IDC_ARROW
        return TRUE;
    }
    // 防御性点击穿透（WS_EX_TRANSPARENT 已够，但某些标题要看命中测试结果）
    if (msg == WM_NCHITTEST) { return HTTRANSPARENT; }
    // 前台模式下我们会拿到激活/焦点：立刻把**键盘焦点**交回游戏，自己只保留"前台"身份
    if ((msg == WM_ACTIVATE || msg == WM_SETFOCUS) &&
        g_game_hwnd != nullptr && IsWindow(g_game_hwnd) != FALSE) {
        (void)SetFocus(g_game_hwnd);
    }
    return DefWindowProcW(hw, msg, wp, lp);
}

// 与 v1 同形：**先建隐藏窗口**（CreateSwapChainForHwnd 拒绝 topmost/已映射窗口）。
HWND create_window(uint32_t w, uint32_t h) {
    WNDCLASSW wc{};
    wc.lpfnWndProc = WndProc;
    wc.hInstance = GetModuleHandleW(nullptr);
    wc.lpszClassName = L"mgpu_consumer_v2";
    wc.hCursor = LoadCursorW(nullptr, MAKEINTRESOURCEW(32512));  // IDC_ARROW
    RegisterClassW(&wc);
    RECT r{ 0, 0, static_cast<LONG>(w), static_cast<LONG>(h) };
    AdjustWindowRect(&r, WS_OVERLAPPEDWINDOW, FALSE);
    HWND hw = CreateWindowExW(WS_EX_TOOLWINDOW, L"mgpu_consumer_v2", L"mgpu consumer v2",
                              WS_OVERLAPPEDWINDOW, 0, 0, r.right - r.left, r.bottom - r.top,
                              nullptr, nullptr, wc.hInstance, nullptr);
    if (hw != nullptr) {
        RECT client{}; GetClientRect(hw, &client);
        const LONG dw = static_cast<LONG>(w) - (client.right - client.left);
        const LONG dh = static_cast<LONG>(h) - (client.bottom - client.top);
        if (dw != 0 || dh != 0) {
            SetWindowPos(hw, nullptr, 0, 0, (r.right - r.left) + dw, (r.bottom - r.top) + dh,
                         SWP_NOZORDER | SWP_NOMOVE);
        }
    }
    return hw;
}

// OSD：独立分层窗口（点击穿透/不激活/置顶，与交换链无关，不打断独立翻转）。
HWND create_osd_window() {
    WNDCLASSW wc{};
    wc.lpfnWndProc = WndProc;
    wc.hInstance = GetModuleHandleW(nullptr);
    wc.lpszClassName = L"mgpu_osd_v2";
    wc.hCursor = LoadCursorW(nullptr, MAKEINTRESOURCEW(32512));  // IDC_ARROW
    RegisterClassW(&wc);
    return CreateWindowExW(WS_EX_LAYERED | WS_EX_TOPMOST | WS_EX_TRANSPARENT |
                               WS_EX_NOACTIVATE | WS_EX_TOOLWINDOW,
                           L"mgpu_osd_v2", L"mgpu osd v2", WS_POPUP, 0, 0, 8, 8,
                           nullptr, nullptr, wc.hInstance, nullptr);
}

// XeFG 要的两种 tag（与 v1 逐行同形，顺序不能改）。base/size 由帧元数据里的
// HUDless 逻辑尺寸算（xm::interp_rect_from_frame；OptiScaler XeFG_Dx12.cpp:944-992）。
bool tag_backbuffer_rect(XessFgBackend& fg, uint32_t pid, uint32_t base_x, uint32_t base_y,
                         uint32_t w, uint32_t h) {
    xefg_swapchain_d3d12_resource_data_t d{};
    d.type         = XEFG_SWAPCHAIN_RES_BACKBUFFER;
    d.validity     = XEFG_SWAPCHAIN_RV_UNTIL_NEXT_PRESENT;
    d.resourceBase = xefg_swapchain_2d_t{ base_x, base_y };
    d.resourceSize = xefg_swapchain_2d_t{ w, h };
    d.pResource    = nullptr;
    return fg.tag_resource(reinterpret_cast<ID3D12CommandList*>(1), pid, &d);
}
bool tag_res(XessFgBackend& fg, ID3D12CommandList* list, uint32_t pid, ID3D12Resource* res,
             xefg_swapchain_resource_type_t type) {
    if (res == nullptr) { return false; }
    const D3D12_RESOURCE_DESC desc = res->GetDesc();
    xefg_swapchain_d3d12_resource_data_t d{};
    d.type         = type;
    d.validity     = XEFG_SWAPCHAIN_RV_UNTIL_NEXT_PRESENT;
    d.resourceBase = xefg_swapchain_2d_t{ 0, 0 };
    d.resourceSize = xefg_swapchain_2d_t{ static_cast<uint32_t>(desc.Width),
                                         static_cast<uint32_t>(desc.Height) };
    d.pResource    = res;
    d.incomingState = D3D12_RESOURCE_STATE_COMMON;
    return fg.tag_resource(list, pid, &d);
}

// upscale 路径不占资源池（P3-1）
inline constexpr uint32_t kNoPool = 0xFFFFFFFFu;

// ---------------------------------------------------------------- 状态 ----
struct V2Ctx {
    ComPtr<ID3D12Device>  dev;
    ComPtr<ID3D12CommandQueue> q_pres;      // B：tag/Present/后缓冲拷贝
    ComPtr<ID3D12CommandQueue> q_prep;      // A：copy/upscale/colour convert
    ComPtr<ID3D12Fence>   prep_fence;
    uint64_t              prep_val = 0;
    // P3-2：**双 prep list**（各自 allocator），A 连续提交、不再 CPU 等自己的 fence
    ComPtr<ID3D12CommandAllocator>    prep_alloc[2];
    ComPtr<ID3D12GraphicsCommandList> prep_list[2];
    uint32_t                          prep_idx = 0;
    // 延迟 ack：下一轮开头确认上一帧的 fence 再 ack（§26.14-3 仍然满足）
    bool     push_pending = false;   // P3-2b：延迟一轮入环（B 侧 prep 等待≈0）
    bool     ack_pending = false;
    uint32_t ack_slot = 0;
    uint64_t ack_seq = 0;
    uint64_t ack_val = 0;
    Prepared pend_frame{};          // 待入环的帧（A 线程私有）
    // 三态机 + 自动 k（设计本意：1X / MEASURE / RUN，MEASURE 里用 w 算 k）
    mgpu::fg::ConsumerControl ctl{};
    bool     k_auto = false;         // MGPU_K 缺省或 0 -> 自动（三态）
    std::atomic<uint32_t> k_live{2}; // 生效 k（B 线程读）
    std::atomic<uint32_t> ctl_state{2};   // 0=RUN 1=MEASURE 2=1X（诊断）
    uint32_t ring_gen = 0;
    double   w_s[4]{}; uint32_t w_n = 0;
    uint64_t measure_ms = 0, ctl_ms = 0;
    uint64_t grid_n = 0;            // P3-5b：绝对面板网格计数（B 线程私有）
    double   grid_phase = 0.0;
    // 平滑度量化（§26.19）：B 线程喂呈现时刻，指标线程每秒取一次快照
    // §26.20：波动输入 -> 平滑输出
    mgpu::runtime::InputIntervalRing in_ring;   // 游戏时钟的输入间隔（16 样本）
    mgpu::runtime::PresentBudget    budget;     // 喂给 XeFG 的 frameRenderTime
    uint32_t                        rt_last_n = 0;   // 上一批张数（k 变了就重锚预算）
    // §26.21 分数批（移植 lock_frame 1.3.3 --interp-cadence）：
    //   rt > k*vblank 时，3 帧要摊 3.25 个 vblank，而 120Hz 一格只能出一帧
    //   -> 每秒约 9 帧被 vblank 量化扣住（实测吻合"严重掉帧"）。
    //   让每批张数在 k / k+1 之间按相位摆动，使 n*vblank ≈ 真实输入间隔。
    // ★ §26.26 对齐设计：FG 态是「**固定倍率** + 旧版控制方法（rt = max(k*vb, med)）」，
    //   所以"每批改 n"的分数批默认**关**；要实验再 MGPU_V2_CADENCE=1。
    bool                            cadence_on = false;  // MGPU_V2_CADENCE=1 才开
    double                          cad_phase = 0.0;
    uint32_t                        cad_n = 0;           // 本批张数（0 = 不分批）
    mgpu::runtime::SmoothStats smt;
    std::mutex               smt_mu;
    std::FILE*               jf = nullptr;      // JSONL 指标文件（MGPU_V2_JSONL=0 关闭）
    bool                     fg_early = false;  // MGPU_V2_EARLY_FG：MEASURE 末尾提前 enable
    bool                     fg_early_on = false;
    bool                     re_time = false;   // MGPU_V2_RETIME=1：B 侧按自适应网格 hold（默认关，见 §26.19.5）
    // P29-G0（双卡）：WGC 抓取改跑**独立 lane 线程**（MGPU_XEFG_WGC_LANE=1）。
    //   目的：present 线程一旦加长等待/阻塞，不再饿死 WGC 池 → 防 marker 配对失配（§29 B3）。
    //   默认关，保持现有单线程行为，便于 A/B；开启后 present 线程不再调 drain_wgc。
    bool                     wgc_lane = false;
    // P29：XeFG 批内节奏接管（§12.5 门控 + §12.6 治理）
    int                      pacing_mode = 0;      // MGPU_XEFG_PACING: 0=off 1=observe 2=takeover
    bool                     pacing_live = false;  // enable_pacing 成功
    mgpu::runtime::PacingGovernor pacer_gov{};     // 双卡安全治理器

    XmConsumer    ring;
    ColourBridge  colour;
    XessFgBackend fg;
    MvDepthUpscale up[2];
    mgpu::fg::HudlessReconstruct hud;   // HUDless（UI 不参与插值）
    bool tag_hudless = false;           // MGPU_TAG_HUDLESS=1 才启用
    WgcCapture    cap;
    ComPtr<ID3D11Device>        d11;
    ComPtr<ID3D11DeviceContext> d11ctx;

    HWND win = nullptr;
    HWND osd = nullptr;             // OSD 分层窗口
    int  osd_x = 0, osd_y = 0, dpi = 96;
    bool osd_on = true;             // MGPU_NO_OSD=1 关闭
    uint32_t W = 0, H = 0;                  // 输出尺寸
    uint32_t rw = 0, rh = 0;                // 渲染尺寸（MV/depth 原生）
    uint32_t k = 2, hz = 120;
    std::atomic<uint32_t> pres_sync{0};   // §26.24：可运行时回退（VRR 不可用 -> 切回 tearing）
    bool     win_full = false;            // 窗口铺满显示器（维持循环必须尊重它）
    bool     fg_mode = false;             // §27.5.4 前台模式（VRR 前提）
    ComPtr<ID3D12Resource> ui_local;      // §27.9 UI 支撑域解码目标（码流时）
    // §27.10 prefetch-inputs：上一帧 Present 期间预解码下一槽的 MV/Depth
    bool     prefetch_on = true;
    bool     pf_valid = false;
    uint32_t pf_slot = 0xFFFFFFFFu;
    uint32_t pf_pool = 0;
    bool     pool_predecoded = false;     // 本帧要用的 pool 已预解码
    uint64_t reinit_ms = 0;               // §27.12 poll_reinit 节拍
    // §27.13 raw 槽直挂：codec=0 时把 ring 槽纹理直接 tag 给 XeFG（省掉两次 66MB 拷贝）
    // §27.13/§27.15 raw 槽直挂（零拷贝）：生产者已按「具体格式 + UNKNOWN 布局 +
    //   无 ALLOW_CROSS_ADAPTER」放置槽，XeFG 可以接受，因此默认打开。
    //   失败（fmt/尺寸不符）会自动回退到 prefetch 拷贝路径，不会崩。
    //   MGPU_V3_DIRECT_TAG=0 可强制回退。
    bool     direct_tag_on = false;   // §27.15e 实测：XeFG 拒收共享堆资源（-4）-> 默认关
    uint64_t direct_ack_pending = 0;      // 直挂帧延迟一帧 ack（XeFG 的 RV_UNTIL_NEXT_PRESENT）
    // §27.16 方案A：池共享给生产者直写（消费者零拷贝）
    bool     pool_share_on = false;       // §27.16 A 方案需要反向 fence，暂关（MGPU_V3_POOL_SHARE=1 开启）
    bool     pool_from_producer = false;  // 本帧 pool 已由生产者填好（无需拷贝/解码）
    std::atomic<uint32_t> direct_used{0};
    std::atomic<uint32_t> direct_fallback{0};
    bool     tearing_ok = false;          // 适配器支持 ALLOW_TEARING（链总是带上，便于运行时切换）
    uint32_t pres_block_secs = 0;         // 连续多少秒 Present 阻塞（自动回退用）
    bool     auto_fallback = true;        // MGPU_V2_NO_AUTOFALLBACK=1 关闭
    ComPtr<IDXGISwapChain1> swap;
    ComPtr<IDXGISwapChain3> swap3;
    ComPtr<ID3D12Resource>  backbuf;
    uint32_t                backbuf_idx = 0xFFFFFFFFu;
    // 后缓冲状态跟踪（v1 同款）：FLIP_DISCARD 要求临 Present 前是 PRESENT 状态，
    // 留在 COMMON 会让运行时做隐式同步 -> 实测 Present 24~30ms（v1 只要 5ms）。
    D3D12_RESOURCE_STATES   bb_state[8] = {
        D3D12_RESOURCE_STATE_COMMON, D3D12_RESOURCE_STATE_COMMON,
        D3D12_RESOURCE_STATE_COMMON, D3D12_RESOURCE_STATE_COMMON,
        D3D12_RESOURCE_STATE_COMMON, D3D12_RESOURCE_STATE_COMMON,
        D3D12_RESOURCE_STATE_COMMON, D3D12_RESOURCE_STATE_COMMON };
    // D 指标（真实 publication 间隔，来自 producer 的 qpc_us）
    std::atomic<uint64_t> last_pub_us{0};
    std::atomic<uint32_t> last_D_us{0};

    // 资源池（A 写 / B 读；busy 由 B 在 Present 之后释放）
    // 池数量：2 个在"延迟归还 + Present 10ms"下周转不够（实测 A 每秒 drop 10~15），
    // 提到 4 个（1440p mv/dep 很小，4 组约 180MB）。
    ComPtr<ID3D12Resource> mv_pool[4], dep_pool[4];
    std::atomic<bool> pool_busy[4];

    PreparedRing ringq;
    std::atomic<bool> quit{false};
    std::atomic<uint32_t> pid{0};

    // credit（与 v1 同一协议：df_presented_seq + kDfAckEvent）
    mgpu::DfSync* sync = nullptr;
    bool credit_on = false;
    HANDLE ev_ack = nullptr;
    std::atomic<uint64_t> consumed{0};

    std::atomic<uint32_t> acq{0}, pushe{0}, dropped{0}, ack_to{0};
    std::atomic<uint32_t> pres{0}, pres_skip{0}, idle{0}, upscale_used{0};
    std::atomic<uint32_t> rt_feed_x100{0}, rt_med_x100{0};   // §26.20 诊断：预算/输入中位
    std::atomic<uint32_t> cad_n_last{0};                    // §26.21 诊断：本批张数
    std::atomic<uint64_t> ack_hi{0};                        // §26.27 单调 ack 高水位
    std::atomic<uint32_t> present_us_sum{0}, present_us_max{0};
    std::atomic<uint32_t> prep_wait_us_sum{0}, prep_wait_us_max{0};

    // A 每帧的临时决定（record_frame 用；只在 A 线程读写）
    uint32_t fid = 0;
    bool     need_up = false;
    uint32_t up_idx = kNoUpscale;
    bool     single_list = true;    // MGPU_V2_SINGLE_LIST=0 -> 回退“两段提交（异步拷贝 + tag list）”
    bool     mark_real = false;     // MGPU_V2_MARK_REAL=1 -> 只在**真实帧**角落画色块（插值帧没有）
    ComPtr<ID3D12Resource> mark_tex;
    uint32_t kmax_env = 6u;         // MGPU_V2_KMAX=n -> 抬高自动 k 上限（放大插值占比）
    bool     interp0 = false;       // MGPU_V2_INTERP0=1 -> 强制 interp=0（A/B 验证插值是否上屏）
    bool     no_convert = false;    // MGPU_V2_NO_CONVERT=1 -> 跳过 4K 颜色转换（只用于定位 present 成本）
    bool     ring_upscale = true;   // MGPU_V2_RING_UPSCALE=0 -> 回退旧路径（先拷进池再上采样）
    std::atomic<bool> colour_dirty{false};   // 抓取 lane 置位 / A 消费
    std::atomic<uint32_t> wgc_lane_frames{0}; // P29-G0：独立 lane 每秒实际 WGC 抓取帧数（诊断/A-B）
    std::mutex colour_mu;                    // P3-3：update(C, D3D11) 与 convert(A, D3D12) 互斥
    std::thread lane_c;                      // P3-3：WGC/D3D11 抓取线程

    // B 的提交资源
    ComPtr<ID3D12CommandAllocator>    pres_alloc;
    ComPtr<ID3D12GraphicsCommandList> pres_list;
    ComPtr<ID3D12Fence>               pres_fence;
    uint64_t                          pres_val = 0;
    // 异步拷贝：Present 前一刻只提交 tag，4K 拷贝在此之前单独提交（v1 的形态）
    ComPtr<ID3D12CommandAllocator>     tag_alloc;
    ComPtr<ID3D12GraphicsCommandList>  tag_list;
    ComPtr<ID3D12Fence>                cpy_fence;
    uint64_t                           cpy_val = 0;
    // 池的“延迟释放”：XeFG 在 present 之后仍可能读 MV/depth，立即归还池会被 A 覆盖。
    int      rel_pool[4] = { -1, -1, -1, -1 };
    uint64_t rel_val[4] = { 0, 0, 0, 0 };

    // 诊断：后缓冲回读探针（每 N 帧拷 64x64 到 READBACK，打印均值）
    //   bb≈128 且起伏很小 = 后缓冲没被写入（链路断）；正常画面均值 60~200 且逐秒变化。
    ComPtr<ID3D12Resource> rb;
    uint32_t rb_mean = 0;
    bool     rb_pending = false;
    // ---- §27 v3 单线程专用 ----
    uint32_t flip = 0;                 // 上采样交替索引（原线程 A 的私有变量）
    ComPtr<IDCompositionDevice> dcomp;         // §27.5 composition 回退路线
    ComPtr<IDCompositionTarget> dcomp_target;
    ComPtr<IDCompositionVisual> dcomp_visual;
    // ---- §27.6 prep 三段计时（GPU timestamp query）----
    ComPtr<ID3D12QueryHeap> qheap;
    ComPtr<ID3D12Resource>  qread;
    uint64_t                ts_freq = 0;
    std::atomic<uint64_t>   pcv_sum{0}, pmv_sum{0}, pdp_sum{0};
    std::atomic<uint32_t>   pt_n{0};
    uint32_t sc_from = 0;              // 交换链来源：0=desc(XeFG 建) 1=hwnd 2=composition
    uint32_t vrr_state = 0;            // 0=未判定 1=VRR 生效 2=无 VRR(已回退)
    const char* sc_how = "desc";
    uint32_t colour_mode_force = 0xFFFFFFFFu;   // MGPU_V2_COLOUR_MODE（0/1/2）
};

// 渲染分辨率的 mv/depth 池（格式与 ring 的槽一致即可拷贝）
// §26.27 前向声明：单调 ack（定义在线程 A 之前）
void ack_advance(V2Ctx& c, uint64_t seq);

bool make_pool(V2Ctx& c) {
    // §27.16 方案A：池纹理以 SHARED 堆创建，句柄交给生产者直写（消费者零拷贝）。
    //   失败也不致命：publish_pools 返回 false 时走老的"槽 + 拷贝"路径。
    const D3D12_HEAP_FLAGS pool_heap_flags =
        c.pool_share_on ? D3D12_HEAP_FLAG_SHARED : D3D12_HEAP_FLAG_NONE;
    for (int i = 0; i < 4; ++i) {
        D3D12_RESOURCE_DESC rd{};
        rd.Dimension = D3D12_RESOURCE_DIMENSION_TEXTURE2D;
        rd.Width = c.rw; rd.Height = c.rh;
        rd.DepthOrArraySize = 1; rd.MipLevels = 1;
        rd.Format = DXGI_FORMAT_R16G16_FLOAT;
        rd.SampleDesc.Count = 1;
        rd.Layout = D3D12_TEXTURE_LAYOUT_UNKNOWN;
        // §27.10 允许 UAV：码流解码**直接写进池纹理**，省掉一次 4K 拷贝
        rd.Flags = D3D12_RESOURCE_FLAG_ALLOW_UNORDERED_ACCESS;
        D3D12_HEAP_PROPERTIES hp{}; hp.Type = D3D12_HEAP_TYPE_DEFAULT;
        hp.CreationNodeMask = 1; hp.VisibleNodeMask = 1;
        if (FAILED(c.dev->CreateCommittedResource(&hp, pool_heap_flags, &rd,
                D3D12_RESOURCE_STATE_COMMON, nullptr, IID_PPV_ARGS(&c.mv_pool[i])))) {
            return false;
        }
        rd.Format = DXGI_FORMAT_R32_FLOAT;
        if (FAILED(c.dev->CreateCommittedResource(&hp, pool_heap_flags, &rd,
                D3D12_RESOURCE_STATE_COMMON, nullptr, IID_PPV_ARGS(&c.dep_pool[i])))) {
            return false;
        }
        c.pool_busy[i].store(false);
    }
    if (c.pool_share_on) {
        ID3D12Resource* mvs[4] = { c.mv_pool[0].Get(), c.mv_pool[1].Get(),
                                   c.mv_pool[2].Get(), c.mv_pool[3].Get() };
        ID3D12Resource* dps[4] = { c.dep_pool[0].Get(), c.dep_pool[1].Get(),
                                   c.dep_pool[2].Get(), c.dep_pool[3].Get() };
        c.pool_share_on = c.ring.publish_pools(c.dev.Get(), mvs, dps, 4u, c.rw, c.rh);
        std::printf("[v3] pool share (producer writes MV/depth directly) = %d\n",
                    c.pool_share_on ? 1 : 0);
        std::fflush(stdout);
    }
    return true;
}

// A：本帧的 GPU 工作 + push（P3-1/P3-2）
//   · P3-1：需要上采样时**直接从 ring 槽读**（省掉 mv/dep 两次 1440p 拷贝 + 6 个 barrier）
//   · P3-2：提交后**不再 CPU 等自己的 fence**；ack 推迟到下一轮开头确认（延迟约一帧）
// §27.9 码流解码：buffer(SRV) -> scratch(UAV) -> dst 纹理（MV / Depth / UI 共用）
bool decode_codec_slot(V2Ctx& c, ID3D12GraphicsCommandList* cl, ID3D12Resource* buf,
                       ID3D12Resource* dst, uint32_t dw, uint32_t dh) {
    if (cl == nullptr || buf == nullptr || dst == nullptr) { return false; }
    static mgpu::fg::LosslessCodecGpu codec;
    static ComPtr<ID3D12Resource> scratch;
    static uint32_t sw = 0, sh = 0;
    if (!codec.init(c.dev.Get())) { return false; }
    if (!scratch || sw != dw || sh != dh) {
        scratch.Reset();
        D3D12_RESOURCE_DESC td{};
        td.Dimension = D3D12_RESOURCE_DIMENSION_TEXTURE2D;
        td.Width = dw; td.Height = dh;
        td.DepthOrArraySize = 1; td.MipLevels = 1;
        td.Format = DXGI_FORMAT_R32_TYPELESS;
        td.SampleDesc.Count = 1;
        td.Layout = D3D12_TEXTURE_LAYOUT_UNKNOWN;
        td.Flags = D3D12_RESOURCE_FLAG_ALLOW_UNORDERED_ACCESS;
        D3D12_HEAP_PROPERTIES hp{}; hp.Type = D3D12_HEAP_TYPE_DEFAULT;
        hp.CreationNodeMask = 1; hp.VisibleNodeMask = 1;
        (void)c.dev->CreateCommittedResource(&hp, D3D12_HEAP_FLAG_NONE, &td,
                D3D12_RESOURCE_STATE_COMMON, nullptr, IID_PPV_ARGS(&scratch));
        sw = dw; sh = dh;
    }
    if (!scratch) { return false; }
    auto bar = [&](ID3D12Resource* r, D3D12_RESOURCE_STATES a, D3D12_RESOURCE_STATES b) {
        if (r == nullptr || a == b) { return; }
        D3D12_RESOURCE_BARRIER t{};
        t.Type = D3D12_RESOURCE_BARRIER_TYPE_TRANSITION;
        t.Transition.pResource = r;
        t.Transition.Subresource = D3D12_RESOURCE_BARRIER_ALL_SUBRESOURCES;
        t.Transition.StateBefore = a; t.Transition.StateAfter = b;
        cl->ResourceBarrier(1, &t);
    };
    // 目标自己就能当 UAV 时直接解码进去（省一次 CopyTextureRegion）
    // §27.11 目标格式有 typed 变体时**直接解码进去**（零拷贝，照 lock_frame）；
    //   没有（例如 PSO 运行期编译失败）则退回 scratch + copy。
    const DXGI_FORMAT dst_fmt = dst->GetDesc().Format;
    const bool direct = codec.supports_typed(dst_fmt);
    bar(buf, D3D12_RESOURCE_STATE_COMMON, D3D12_RESOURCE_STATE_NON_PIXEL_SHADER_RESOURCE);
    if (direct) {
        bar(dst, D3D12_RESOURCE_STATE_COMMON, D3D12_RESOURCE_STATE_UNORDERED_ACCESS);
        codec.decode(cl, c.dev.Get(), buf, dst, dw, dh, dst_fmt);
        {
            D3D12_RESOURCE_BARRIER u{};
            u.Type = D3D12_RESOURCE_BARRIER_TYPE_UAV;
            u.UAV.pResource = dst;
            cl->ResourceBarrier(1, &u);
        }
        bar(dst, D3D12_RESOURCE_STATE_UNORDERED_ACCESS, D3D12_RESOURCE_STATE_COMMON);
        bar(buf, D3D12_RESOURCE_STATE_NON_PIXEL_SHADER_RESOURCE, D3D12_RESOURCE_STATE_COMMON);
        return true;
    }
    bar(scratch.Get(), D3D12_RESOURCE_STATE_COMMON, D3D12_RESOURCE_STATE_UNORDERED_ACCESS);
    codec.decode(cl, c.dev.Get(), buf, scratch.Get(), dw, dh);
    {
        D3D12_RESOURCE_BARRIER u{};
        u.Type = D3D12_RESOURCE_BARRIER_TYPE_UAV;
        u.UAV.pResource = scratch.Get();
        cl->ResourceBarrier(1, &u);
    }
    bar(scratch.Get(), D3D12_RESOURCE_STATE_UNORDERED_ACCESS, D3D12_RESOURCE_STATE_COPY_SOURCE);
    bar(buf, D3D12_RESOURCE_STATE_NON_PIXEL_SHADER_RESOURCE, D3D12_RESOURCE_STATE_COMMON);
    D3D12_TEXTURE_COPY_LOCATION sc{}; sc.pResource = scratch.Get();
    sc.Type = D3D12_TEXTURE_COPY_TYPE_SUBRESOURCE_INDEX; sc.SubresourceIndex = 0;
    D3D12_TEXTURE_COPY_LOCATION dc{}; dc.pResource = dst;
    dc.Type = D3D12_TEXTURE_COPY_TYPE_SUBRESOURCE_INDEX; dc.SubresourceIndex = 0;
    const D3D12_BOX bx{ 0, 0, 0, dw, dh, 1 };
    cl->CopyTextureRegion(&dc, 0, 0, 0, &sc, &bx);
    bar(scratch.Get(), D3D12_RESOURCE_STATE_COPY_SOURCE, D3D12_RESOURCE_STATE_COMMON);
    return true;
}

void record_frame(V2Ctx& c, uint32_t slot, uint64_t seq, uint32_t pool) {
    const uint32_t li = c.prep_idx & 1u;
    // §27.14 列表复用安全：上一批（含 prefetch 预取拷贝）可能还在跑，先确认完成，
    //   否则 Reset 一个仍在执行的 list 属于未定义行为。
    if (c.prep_fence != nullptr && c.prep_val != 0ull &&
        c.prep_fence->GetCompletedValue() < c.prep_val) {
        HANDLE ev0 = CreateEventW(nullptr, FALSE, FALSE, nullptr);
        if (ev0 != nullptr) {
            c.prep_fence->SetEventOnCompletion(c.prep_val, ev0);
            (void)WaitForSingleObject(ev0, 20);
            CloseHandle(ev0);
        }
    }
    c.prep_alloc[li]->Reset();
    c.prep_list[li]->Reset(c.prep_alloc[li].Get(), nullptr);
    ID3D12GraphicsCommandList* cl = c.prep_list[li].Get();
    // §27.6 三段计时：t0(前) t1(convert 后) t2(mv 后) t3(depth/upscale 后)
    const bool tq = (c.qheap != nullptr);
    auto ts = [&](uint32_t i) { if (tq) { cl->EndQuery(c.qheap.Get(), D3D12_QUERY_TYPE_TIMESTAMP, i); } };
    ts(0);
    ID3D12Resource* mv_src = c.ring.mv(slot);
    ID3D12Resource* dp_src = c.ring.depth(slot);
    // 颜色转换（4K）：与 mv/dep 同一 list；用 mutex 与抓取 lane 的 D3D11 拷贝互斥
    if (c.colour_dirty.exchange(false) && !c.no_convert) {
        std::lock_guard<std::mutex> g(c.colour_mu);
        if (c.colour.sink != nullptr) { c.colour.convert(cl, c.q_prep.Get()); }
    }
    ts(1);   // convert 结束
    auto bar = [&](ID3D12Resource* r, D3D12_RESOURCE_STATES a, D3D12_RESOURCE_STATES b) {
        if (r == nullptr || a == b) { return; }
        D3D12_RESOURCE_BARRIER t{};
        t.Type = D3D12_RESOURCE_BARRIER_TYPE_TRANSITION;
        t.Transition.pResource = r;
        t.Transition.Subresource = D3D12_RESOURCE_BARRIER_ALL_SUBRESOURCES;
        t.Transition.StateBefore = a; t.Transition.StateAfter = b;
        cl->ResourceBarrier(1, &t);
    };
    // §27.7 码流路径：ring 槽是 BUFFER（压缩），先 compute 解码到 scratch 再拷进池
    const bool mv_codec = c.ring.stream_codec(xm::kStreamMv);
    const bool dp_codec = c.ring.stream_codec(xm::kStreamDepth);
    const bool up_from_ring = c.need_up && c.ring_upscale;
    // §27.13 raw 槽直挂（零拷贝）：codec=0 且槽本身就是 XeFG 要的纹理时，
    //   **不做任何拷贝**，B 直接把 ring 槽 tag 成 MV/Depth。
    //   实测这次拷贝是 4K 66MB/流、两次共 7.4ms —— prep 的 75%。
    bool direct_ok = false;
    if (c.direct_tag_on && !mv_codec && !dp_codec && !c.need_up &&
        mv_src != nullptr && dp_src != nullptr) {
        const D3D12_RESOURCE_DESC dm = mv_src->GetDesc();
        const D3D12_RESOURCE_DESC dd = dp_src->GetDesc();
        // 槽是共享堆上按游戏真实格式放置的：MV 常见 R16G16_TYPELESS(34)，
        //   depth 常见 R32_TYPELESS(40)/R32_FLOAT(42)/D32_FLOAT(41)。
        //   typeless 对 XeFG 反而最好（tag 只传资源，视图由库自己按类型建）。
        const bool mv_fmt_ok = dm.Format == DXGI_FORMAT_R16G16_TYPELESS ||
                               dm.Format == DXGI_FORMAT_R16G16_FLOAT;
        const bool dp_fmt_ok = dd.Format == DXGI_FORMAT_R32_TYPELESS ||
                               dd.Format == DXGI_FORMAT_R32_FLOAT ||
                               dd.Format == DXGI_FORMAT_D32_FLOAT;
        direct_ok = dm.Dimension == D3D12_RESOURCE_DIMENSION_TEXTURE2D &&
                    dd.Dimension == D3D12_RESOURCE_DIMENSION_TEXTURE2D &&
                    mv_fmt_ok && dp_fmt_ok &&
                    dm.Width == c.rw && dm.Height == c.rh &&
                    dd.Width == c.rw && dd.Height == c.rh;
        static int told_shape = 0;
        if (!direct_ok && told_shape < 3) {
            ++told_shape;
            std::printf("[v3] direct tag miss: mv fmt=%d %llux%llu dim=%d | dp fmt=%d %llux%llu dim=%d"
                        " | want %ux%u codec=%d/%d need_up=%d\n",
                        static_cast<int>(dm.Format),
                        static_cast<unsigned long long>(dm.Width),
                        static_cast<unsigned long long>(dm.Height),
                        static_cast<int>(dm.Dimension),
                        static_cast<int>(dd.Format),
                        static_cast<unsigned long long>(dd.Width),
                        static_cast<unsigned long long>(dd.Height),
                        static_cast<int>(dd.Dimension),
                        c.rw, c.rh, mv_codec ? 1 : 0, dp_codec ? 1 : 0, c.need_up ? 1 : 0);
            std::fflush(stdout);
        }
        if (!direct_ok) { c.direct_fallback.fetch_add(1); }
    }
    if (up_from_ring) {
        // P3-1：ring 槽 -> upscale（一次 dispatch 同时出 MV+Depth）
        // ★ 不要在这里手动切状态：MvDepthUpscale::record() 自己按 COMMON -> SRV 处理
        //   （照 lock_frame 080_warp_upsample.inc:448-456）。以前这里重复切一次，
        //   第二个 barrier 的 StateBefore=COMMON 与实际(SRV)不符 —— 降尺寸后第一次
        //   真正走到这条分支就把设备打挂了。
        const uint32_t ui = (c.up_idx == kNoUpscale) ? 0u : (c.up_idx & 1u);
        c.up[ui].record(cl, mv_src, c.rw, c.rh, dp_src, c.rw, c.rh);
        ts(2); ts(3);   // upscale 一次出 MV+Depth（两段合并）
        c.upscale_used.fetch_add(1);
    } else {
        auto copy = [&](ID3D12Resource* src, ID3D12Resource* dst) {
            if (src == nullptr || dst == nullptr) { return; }
            D3D12_TEXTURE_COPY_LOCATION sc{}; sc.pResource = src;
            sc.Type = D3D12_TEXTURE_COPY_TYPE_SUBRESOURCE_INDEX; sc.SubresourceIndex = 0;
            D3D12_TEXTURE_COPY_LOCATION dc{}; dc.pResource = dst;
            dc.Type = D3D12_TEXTURE_COPY_TYPE_SUBRESOURCE_INDEX; dc.SubresourceIndex = 0;
            const D3D12_BOX box{ 0, 0, 0, c.rw, c.rh, 1 };
            cl->CopyTextureRegion(&dc, 0, 0, 0, &sc, &box);
        };
        if (direct_ok) {
            // §27.13 零拷贝：槽纹理原样交给 XeFG（tag_res 声明 incomingState=COMMON）
            ts(2); ts(3);
        } else if (c.pool_from_producer) {
            // §27.16 方案A：MV/Depth 已由生产者直接写进本池纹理 -> 消费者零拷贝
            ts(2); ts(3);
        } else if (c.pool_predecoded) {
            // §27.14 上一帧 Present 期间已把该槽预取进 pool（解码或拷贝），本帧零成本
            ts(2); ts(3);
        } else if (mv_codec || dp_codec) {
            // §27.7 码流：buffer -> scratch(UAV) -> 池纹理（省掉 66MB 的跨进程拷贝）
            if (mv_codec) { (void)decode_codec_slot(c, cl, mv_src, c.mv_pool[pool].Get(), c.rw, c.rh); }
            if (dp_codec) { (void)decode_codec_slot(c, cl, dp_src, c.dep_pool[pool].Get(), c.rw, c.rh); }
            ts(2); ts(3);
        } else {
            // §27.18 照 lock_frame 060_frame_io.inc:1452 / copy_content()：
            //   两侧都当 COMMON，**不写任何显式 barrier** —— CopyTextureRegion 的
            //   状态提升/降级由驱动隐式完成（显式声明反而会与隐式提升冲突，
            //   这正是前几次设备被打挂的那一类非法 transition）。
            copy(mv_src, c.mv_pool[pool].Get());
            ts(2);   // MV 拷贝结束
            copy(dp_src, c.dep_pool[pool].Get());
            ts(3);   // Depth 拷贝结束
        }
        if (c.need_up) {
            // 回退路径：先拷进池，再从池上采样（同样不手动切源状态，交给 record()）
            const uint32_t ui = (c.up_idx == kNoUpscale) ? 0u : (c.up_idx & 1u);
            c.up[ui].record(cl, c.mv_pool[pool].Get(), c.rw, c.rh,
                            c.dep_pool[pool].Get(), c.rw, c.rh);
        }
    }
    // §27.6 把 4 个时间戳解析到回读缓冲（必须在 Close 之前录制）
    if (tq && c.qread != nullptr) {
        cl->ResolveQueryData(c.qheap.Get(), D3D12_QUERY_TYPE_TIMESTAMP, 0, 4,
                             c.qread.Get(), 0);
    }
    cl->Close();
    ID3D12CommandList* ls[1] = { cl };
    c.q_prep->ExecuteCommandLists(1, ls);
    const uint64_t pv = ++c.prep_val;
    c.q_prep->Signal(c.prep_fence.Get(), pv);
    c.prep_idx++;

    Prepared p{};
    p.seq = seq; p.slot = slot; p.qpc_us = c.ring.frame_qpc_us(slot);
    p.pool = (up_from_ring || direct_ok) ? kNoPool : pool;  // 只有"ring 直读上采样/直挂"才不占池
    p.up_idx = c.up_idx;
    p.direct = direct_ok;
    p.pool_shared = c.pool_from_producer;
    if (direct_ok) {
        // 直挂不占池：capture_once 已把它标记为忙，这里立刻还回去
        if (pool < 4u) { c.pool_busy[pool].store(false); }
        c.direct_used.fetch_add(1);
    }
    // ★ §26.28 **sink 随帧绑定**（设计缺陷修复）：
    //   以前 `p.sink = nullptr`，B 每帧去读共享可变成员 `c.colour.sink`。
    //   A 的 convert 会把 sink 切到"刚写好的那张"，所以 B 可能读到**属于另一帧**的 sink
    //   -> 颜色与 MV/depth 错配（k 越大，错配越常态化）。
    //   lock_frame 里 colour + MV + depth 是同一次 run_frame 的局部变量，天然绑定。
    //   这里在 A 录制的那一刻把 sink 快照进 Prepared，B 只认它。
    p.sink = c.colour.sink.Get();
    p.prep_val = pv; p.col_val = pv; p.valid = true;
    // ★ P3-6 撤销（数据驱动）：曾把「等 prep fence」后移到下一轮，意图让 A 领先一拍，
    //   但 A 循环里没有别的事可做，于是等待只是从 A 转嫁给 B（B 等 12ms 超时 -> pres_skip）。
    //   实测代价：skip>0 的窗口 p99 从 33ms 升到 52~67ms（cv 0.08 -> 0.31），
    //   而 A 侧等待并没有减少（prep=8~9ms 依旧），所以是净亏。
    //   现在恢复「本帧等到 GPU 完成再入环」：B 拿到手的帧永远已就绪 -> skip=0。
    if (c.prep_fence->GetCompletedValue() < pv) {
        const uint64_t t0 = now_us();
        HANDLE ev = CreateEventW(nullptr, FALSE, FALSE, nullptr);
        if (ev != nullptr) {
            c.prep_fence->SetEventOnCompletion(pv, ev);
            if (WaitForSingleObject(ev, 20) != WAIT_OBJECT_0) { c.ack_to.fetch_add(1); }
            CloseHandle(ev);
        }
        const uint32_t wus = static_cast<uint32_t>(now_us() - t0);
        c.prep_wait_us_sum.fetch_add(wus);
        uint32_t mx = c.prep_wait_us_max.load();
        while (wus > mx && !c.prep_wait_us_max.compare_exchange_weak(mx, wus)) {}
    }
    // §27.6 本帧 prep 已完成 -> 读回三段 GPU 耗时（convert / mv / depth）
    if (tq && c.qread != nullptr) {
        void* pmap = nullptr;
        if (SUCCEEDED(c.qread->Map(0, nullptr, &pmap)) && pmap != nullptr) {
            const uint64_t* tt = static_cast<const uint64_t*>(pmap);
            if (tt[3] > tt[0] && c.ts_freq > 0ull) {
                auto seg = [&](uint32_t a, uint32_t b) -> uint64_t {
                    return (tt[b] > tt[a]) ? ((tt[b] - tt[a]) * 1000000ull / c.ts_freq) : 0ull;
                };
                c.pcv_sum.fetch_add(seg(0, 1));
                c.pmv_sum.fetch_add(seg(1, 2));
                c.pdp_sum.fetch_add(seg(2, 3));
                c.pt_n.fetch_add(1);
            }
            c.qread->Unmap(0, nullptr);
        }
    }
    c.ring.ack(seq);
    const bool pushed = c.ringq.try_push(p);
    if (!pushed) {
        c.dropped.fetch_add(1);
        if (p.pool != kNoPool) { c.pool_busy[p.pool].store(false); }
        ack_advance(c, seq);   // §26.27 单调 ack
        return;
    }
    c.pushe.fetch_add(1);
}

// ★ §26.27 单调 ack：环回绕/跳帧之后 `p.seq` 可能**小于**已 ack 的值，原来的
//   `if (seq > df_presented_seq)` 判断会让 ack **永久冻结** → 生产者 credit 看门狗
//   连续超时 → 自由跑 → `lead` 越过环深度 → 消费者读到被覆盖的槽 → **画面冻结**。
//   这里用"见过的最大 seq"推进，保证 df_presented_seq 只增不减。
void ack_advance(V2Ctx& c, uint64_t seq) {
    if (!c.credit_on || c.sync == nullptr) { return; }
    uint64_t cur = c.ack_hi.load(std::memory_order_relaxed);
    if (seq <= cur) { return; }
    while (!c.ack_hi.compare_exchange_weak(cur, seq, std::memory_order_relaxed)) {
        if (seq <= cur) { return; }
    }
    c.sync->df_presented_qpc = now_us();
    c.sync->df_presented_seq = seq;
    c.consumed.store(seq);
    if (c.ev_ack != nullptr) { SetEvent(c.ev_ack); }
}

// ---------------------------------------------------------------- 线程 C ----
// P3-3：抓取 lane 只做「WGC -> D3D11 拷贝（含 Flush）-> Signal」，把这些不可控抖动
// 从 A 的关键路径上移走。与 A 的颜色转换用 colour_mu 互斥。
void thread_capture_lane(V2Ctx& c) {
    while (!c.quit.load(std::memory_order_relaxed)) {
        FrameArrival fa;
        bool any = false;
        while (c.cap.next(fa)) {
            if (fa.native != nullptr) {
                std::lock_guard<std::mutex> g(c.colour_mu);
                c.colour.update(static_cast<ID3D11Texture2D*>(fa.native));
                c.wgc_lane_frames.fetch_add(1, std::memory_order_relaxed);   // P29-G0 诊断
            }
            any = true;
        }
        if (any) { c.colour_dirty.store(true); }
        else { std::this_thread::sleep_for(std::chrono::milliseconds(1)); }
    }
}

// ------------------------------------------------------- §27 v3 单线程 ----
// v3 不再有 A/B/C 三个线程：主循环里"抽干 WGC → 做一帧 prep → 立刻呈现"。
// 这样颜色/MV/depth 在同一次迭代内绑定（v1 的不变式），Present 阻塞即节奏（lock_frame）。
void drain_wgc(V2Ctx& c) {
    FrameArrival fa;
    bool any = false;
    while (c.cap.next(fa)) {
        if (fa.native != nullptr) {
            std::lock_guard<std::mutex> g(c.colour_mu);
            c.colour.update(static_cast<ID3D11Texture2D*>(fa.native));
        }
        any = true;
    }
    if (any) { c.colour_dirty.store(true); }
}

// 原线程 A 的**一轮**：取一帧 → 池 → 等 producer fence → record_frame()。
// 返回 true = 已把一帧推进 prepared ring（本线程随后立刻 pop 出来呈现）。
bool capture_once(V2Ctx& c) {
    if (c.ringq.full()) { return false; }        // 单线程下正常不会发生（pop 紧随其后）
    uint32_t slot = 0; uint64_t seq = 0; uint32_t fid = 0;
    if (!c.ring.acquire_next(slot, seq, fid)) {
        ack_advance(c, c.ring.published());      // §26.27 空转也把 ack 推到 head
        return false;
    }
    c.acq.fetch_add(1);
    c.pool_predecoded = false;
    const bool need_up = (c.rw != c.W || c.rh != c.H) && c.up[0].ready();
    const uint32_t up_idx = need_up ? (c.flip & 1u) : kNoUpscale;
    int pool = -1;
    c.pool_from_producer = false;
    const bool need_pool = (!need_up) || (!c.ring_upscale);
    // §27.16 方案A：池由生产者直写时，池号固定 = seq % pool_count（生产者按同一规则写）
    if (need_pool && !need_up && c.pool_share_on && c.ring.pool_count() >= 2u) {
        const uint32_t pn = c.ring.pool_count();
        pool = static_cast<int>(seq % pn);
        c.pool_busy[pool].store(true);          // 仅诊断/统计
        c.pool_from_producer = true;
        if (c.pf_valid) {                       // 预取池不再需要：还回去，避免池被永久占用
            if (c.pf_pool < 4u) { c.pool_busy[c.pf_pool].store(false); }
            c.pf_valid = false;
        }
    }
    if (need_pool && pool < 0) {
        // §27.10 上一帧已把这个槽预解码进 pf_pool 了吗？
        if (c.pf_valid && c.pf_slot == slot) {
            pool = static_cast<int>(c.pf_pool);
            c.pool_predecoded = true;
            c.pf_valid = false;
        }
        for (int i = 0; i < 4 && pool < 0; ++i) {
            if (!c.pool_busy[i].load()) { pool = i; break; }
        }
        if (pool < 0) {                          // 单线程：等一拍即可（池马上会被还）
            c.dropped.fetch_add(1);
            c.ring.ack(seq);
            return false;
        }
        c.pool_busy[pool].store(true);
    }
    // 等 producer 的槽 fence
    {
        ID3D12Fence* f = c.ring.fence(slot);
        const uint64_t fv = c.ring.fence_value(slot);
        if (f != nullptr && fv != 0ull && f->GetCompletedValue() < fv) {
            HANDLE ev = CreateEventW(nullptr, FALSE, FALSE, nullptr);
            if (ev != nullptr) {
                f->SetEventOnCompletion(fv, ev);
                (void)WaitForSingleObject(ev, 20);
                CloseHandle(ev);
            }
        }
    }
    c.need_up = need_up;
    c.up_idx = up_idx;
    record_frame(c, slot, seq, static_cast<uint32_t>(pool < 0 ? 0 : pool));
    ++c.flip;
    return true;
}

// ---------------------------------------------------------------- 线程 A ----
// 只做 D3D12 侧：convert / copy 或 upscale / push。XeFG 一次都不调（§26.3）。
void thread_capture(V2Ctx& c) {
    uint32_t flip = 0;
    while (!c.quit.load(std::memory_order_relaxed)) {
        // ① P3-6 已撤销：本帧的等待回到 record_frame 内（B 拿到手的帧必定已就绪）。
        //    这里保留一个兜底：遗留的 pending ack 若未处理，顺手清掉（正常不会触发）。
        if (c.ack_pending) {
            c.ring.ack(c.ack_seq);
            c.ack_pending = false;
        }
        // ①b 环满就不取：让 credit 去反压生产端，而不是“取了再丢”（实测 drop=11~44/s，
        //    这些帧被算成已消费 -> 生产端仍跑 64/s，B 只有 50/s，白白浪费）。
        if (c.ringq.full()) {
            std::this_thread::sleep_for(std::chrono::milliseconds(1));
            continue;
        }
        // ② 严格 FIFO 取帧
        uint32_t slot = 0; uint64_t seq = 0; uint32_t fid = 0;
        if (!c.ring.acquire_next(slot, seq, fid)) {
            ack_advance(c, c.ring.published());   // §26.27 空转也把 ack 推到 head
            std::this_thread::sleep_for(std::chrono::milliseconds(1));
            continue;
        }
        c.acq.fetch_add(1);
        const bool need_up = (c.rw != c.W || c.rh != c.H) && c.up[0].ready();
        const uint32_t up_idx = need_up ? (flip & 1u) : kNoUpscale;
        int pool = -1;
        const bool need_pool = (!need_up) || (!c.ring_upscale);
        if (need_pool) {
            // ③ 只有「不 upscale」时才需要池（P3-1：upscale 直读 ring 槽）
            for (int spin = 0; spin < 10 && pool < 0; ++spin) {
                for (int i = 0; i < 4; ++i) {
                    if (!c.pool_busy[i].load()) { pool = i; break; }
                }
                if (pool < 0) { Sleep(1); }
            }
            if (pool < 0) {
                c.dropped.fetch_add(1);
                c.ring.ack(seq);
                continue;
            }
            c.pool_busy[pool].store(true);
        }
        // ④ 等 producer 的槽 fence（A 可以阻塞，不影响 Present）
        {
            ID3D12Fence* f = c.ring.fence(slot);
            const uint64_t fv = c.ring.fence_value(slot);
            if (f != nullptr && fv != 0ull && f->GetCompletedValue() < fv) {
                HANDLE ev = CreateEventW(nullptr, FALSE, FALSE, nullptr);
                if (ev != nullptr) {
                    f->SetEventOnCompletion(fv, ev);
                    (void)WaitForSingleObject(ev, 20);
                    CloseHandle(ev);
                }
            }
        }
        c.need_up = need_up;
        c.up_idx = up_idx;
        record_frame(c, slot, seq, static_cast<uint32_t>(pool < 0 ? 0 : pool));
        ++flip;
    }
}

// ---------------------------------------------------------------- 线程 B ----
// 这里**独占** XeFG：tag_res / tag_constants / set_present_id / present 全在 B。
// Present 允许阻塞（只影响 B，不影响 A 的采集），这正是 v2 的核心。
void thread_present(V2Ctx& c) {
    const double vb_ms = 1000.0 / static_cast<double>(c.hz != 0u ? c.hz : 120u);
    double gap_ms = vb_ms * static_cast<double>(c.k != 0u ? c.k : 1u);
    double next_due = 0.0;
    // ★ retiming（§26.19.5）：用**实测输入间隔**做网格目标（EMA 平滑），
    //   否则固定 k*vblank=25ms 对上 26.5ms 的输入永远"晚到"，抖动原样透传。
    double ema_in_ms = 0.0;
    uint64_t prev_qpc_us = 0ull;
    XefgConstConfig xcfg{};
    while (!c.quit.load(std::memory_order_relaxed)) {
        // ① 每轮都处理"已完成"的池释放 —— **必须在 pop 之前**。
        //    实测教训：只放在 Present 之后的话，B 一旦没帧可呈现就再也不释放池，
        //    两个池被永久占用 -> A 拿不到池 -> 永远推不进环 -> B 永远空转 = 死锁
        //    （日志特征：ps=0、pool=0/2、ring=0、idle≈650/s、A 每秒 drop≈59）。
        if (c.pres_fence != nullptr) {
            const uint64_t done = c.pres_fence->GetCompletedValue();
            for (int i = 0; i < 4; ++i) {
                if (c.rel_pool[i] >= 0 && done >= c.rel_val[i]) {
                    c.pool_busy[c.rel_pool[i]].store(false);
                    c.rel_pool[i] = -1;
                    c.rel_val[i] = 0;
                }
            }
            // 探针回读（同一次提交里的拷贝已执行完）
            if (c.rb_pending && c.rb != nullptr && done >= c.pres_val) {
                void* ptr = nullptr;
                D3D12_RANGE rr{ 0, 64u * 4u * 64u };
                if (SUCCEEDED(c.rb->Map(0, &rr, &ptr)) && ptr != nullptr) {
                    const uint32_t* px = static_cast<const uint32_t*>(ptr);
                    uint64_t sum = 0;
                    for (uint32_t i = 0; i < 64u * 64u; ++i) {
                        const uint32_t v = px[i];
                        sum += (((v & 0x3FFu) + ((v >> 10) & 0x3FFu) + ((v >> 20) & 0x3FFu)) / 3u);
                    }
                    c.rb_mean = static_cast<uint32_t>(sum / (64u * 64u));
                    D3D12_RANGE wr{ 0, 0 };
                    c.rb->Unmap(0, &wr);
                }
                c.rb_pending = false;
            }
        }
        // ---- 三态机（设计本意：1X / MEASURE / RUN；k 在 MEASURE 里由 w 决定）----
        if (c.k_auto && c.sync != nullptr) {
            const double tc = now_ms();
            if (tc - static_cast<double>(c.ctl_ms) >= 100.0) {   // 100ms 一拍：MEASURE 决策更快
                c.ctl_ms = static_cast<uint64_t>(tc);
                // 原版设计：w = **每输入帧 GPU 工作量**（不是输入间隔）。
                // 生产者每秒发布 DfSync.cap（work_p50_us）；缺失时才退回实测周期。
                double w = static_cast<double>(c.last_D_us.load()) / 1000.0;
                const bool cap_ok = (c.sync->cap.valid == mgpu::kDfSyncCapability) &&
                                    (c.sync->cap.work_p50_us > 0u);
                if (cap_ok) { w = static_cast<double>(c.sync->cap.work_p50_us) / 1000.0; }
                if (w > 0.5) {
                    c.w_s[c.w_n & 3u] = w;
                    if (c.w_n < 4u) { ++c.w_n; }
                }
                const uint32_t ns = (c.w_n >= mgpu::fg::kMeasureStableSamples)
                                        ? mgpu::fg::kMeasureStableSamples : c.w_n;
                mgpu::fg::ConsumerTickInput tin{};
                tin.now_ms = static_cast<uint64_t>(tc);
                tin.want_1x = (c.sync->fg_valid == mgpu::kDfFgFlagValid &&
                               c.sync->fg_enabled == 0u);
                const uint32_t g = c.ring.generation();
                tin.size_event = (c.ring_gen != 0u && g != c.ring_gen);
                c.ring_gen = g;
                // MEASURE 最短停留：避开游戏启动期（着色器编译/加载）的假抖动，
                // 否则 k 会被 startup stall 拉偏，XeFG 的 enable 切换也可能撞在卡顿上。
                const bool measure_min_ok = (c.measure_ms != 0ull) &&
                                            ((tin.now_ms - c.measure_ms) >= mgpu::fg::kMeasureMinMs);
                tin.measure_stable = measure_min_ok &&
                                     (ns >= mgpu::fg::kMeasureStableSamples) &&
                                     mgpu::fg::measure_stable(c.w_s, ns);
                tin.measure_timeout = (c.measure_ms != 0ull) &&
                                      (tin.now_ms - c.measure_ms) > mgpu::fg::kMeasureTimeoutMs;
                // 用**样本中位**而不是最新单个样本做决策输入：单个样本被一次 GC/编译尖峰
                // 污染就会把 k 顶高一档（35~40fps 场景正是 k=3/k=4 的边界）。
                double w_med = w;
                if (c.w_n >= 2u) {
                    double tmp[4] = { c.w_s[0], c.w_s[1], c.w_s[2], c.w_s[3] };
                    const uint32_t n = c.w_n;
                    std::sort(tmp, tmp + n);
                    w_med = ((n & 1u) != 0u) ? tmp[n / 2u]
                                             : (0.5 * (tmp[n / 2u - 1u] + tmp[n / 2u]));
                }
                tin.w_ms = w_med;
                if (cap_ok) {
                    tin.cap_lo_hz = static_cast<double>(c.sync->cap.lo_hz_x100) / 100.0;
                    tin.cap_hi_hz = static_cast<double>(c.sync->cap.hi_hz_x100) / 100.0;
                }
                const mgpu::fg::ConsumerTickOutput o = c.ctl.tick(tin);
                if (o.enter_measure) { c.measure_ms = tin.now_ms; c.fg_early_on = false; }
                if (o.decided) { c.measure_ms = 0ull; }
                // MEASURE/1X 期间关闭 credit 反压（测量窗里生产者必须自由跑）
                c.sync->df_credit_flags = (o.state == mgpu::fg::FgState::Run)
                                              ? mgpu::kDfCreditPresented : 0u;
                {
                    LARGE_INTEGER fq{}, qp{};
                    QueryPerformanceFrequency(&fq); QueryPerformanceCounter(&qp);
                    const uint64_t period = (c.hz != 0u && fq.QuadPart > 0)
                        ? static_cast<uint64_t>(fq.QuadPart) / static_cast<uint64_t>(c.hz) : 0ull;
                    c.ctl.set_clock(period, static_cast<uint64_t>(qp.QuadPart));
                    c.ctl.publish(*c.sync);      // 每拍都刷新相位（gen 不变时生产者照样读字段）
                    const uint32_t kk = (o.state == mgpu::fg::FgState::Run) ? o.k : 1u;
                    c.k_live.store(kk);
                    const uint32_t prev_state = c.ctl_state.exchange(
                        static_cast<uint32_t>(o.state));
                    // MGPU_V2_EARLY_FG=1：MEASURE 收到第 2 个样本就把 XeFG enable 打开，
                    // 把 enable 切换（1~2 帧）藏在进 RUN 之前。代价：第 3 个 w 样本会被
                    // XeFG 抢 GPU 而略微偏高，所以**默认关闭**。
                    if (c.fg_early && !c.fg_early_on &&
                        o.state == mgpu::fg::FgState::Measure && c.w_n >= 2u) {
                        c.fg.set_enabled(true);
                        c.fg_early_on = true;
                    }
                    if (prev_state != static_cast<uint32_t>(o.state)) {
                        // 时态变化：同步 FG 使能。
                        // **只有 RUN 才 enable**：MEASURE 期间关掉 XeFG 才不会占用 GPU、
                        // 才不会把游戏的帧时间拉长（w 被抬高 -> k 偏大，实测 35~40fps 会算成 4）。
                        // MEASURE 本质是“临时 1X + 采样 w”，进 RUN 时一次 enable 切换（1~2 帧）。
                        c.fg.set_enabled(o.state == mgpu::fg::FgState::Run);
                        std::printf("[v3] ctl state=%u k=%u target=%u k_changed=%d shift=%u w=%.1fms\n",
                                    static_cast<unsigned>(o.state), kk, o.k,
                                    o.k_changed ? 1 : 0, o.shift_gen, w);
                        std::fflush(stdout);
                    }
                }
            }
        } else if (c.sync != nullptr) {
            // ★ §26.27 **固定档位模式**（MGPU_K != 0）：也必须发布同一套协议字段。
            //   否则生产者侧：engage=0（不限帧）+ live=0/dead=1（认为消费者已死）
            //   -> 自由跑 -> lead 涨到 50+ -> 16 槽环回绕 -> 消费者拿到旧帧 -> 画面冻结。
            const double tc2 = now_ms();
            if (tc2 - static_cast<double>(c.ctl_ms) >= 100.0) {
                c.ctl_ms = static_cast<uint64_t>(tc2);
                LARGE_INTEGER fq2{}, qp2{};
                QueryPerformanceFrequency(&fq2); QueryPerformanceCounter(&qp2);
                const uint64_t period2 = (c.hz != 0u && fq2.QuadPart > 0)
                    ? static_cast<uint64_t>(fq2.QuadPart) / static_cast<uint64_t>(c.hz) : 0ull;
                c.ctl.set_clock(period2, static_cast<uint64_t>(qp2.QuadPart));
                c.ctl.set_fixed(c.k);          // 固定档：state=RUN, k_target=k
                c.ctl.publish(*c.sync);        // pace 有效 -> 生产者限帧器可 engage
                c.k_live.store(c.k);
                // credit 只在 RUN 打开（与三态机同一语义）
                c.sync->df_credit_flags = mgpu::kDfCreditPresented;
                if (c.ctl_state.exchange(0u) != 0u) {
                    c.fg.set_enabled(true);    // 首次进入固定档 -> enable XeFG
                    std::printf("[v3] fixed-k mode: state=RUN k=%u (pace+credit published)\n", c.k);
                    std::fflush(stdout);
                }
            }
        }
        // ★ §27 v3 单线程：先抽干 WGC、再做一帧 prep，然后**立刻**呈现。
        //   这样 Present 的阻塞本身就是节奏（= lock_frame），不引入第二个节奏器。
        // §27.12 生产者重排版（分辨率变化）后必须重开映射，
        //   否则 c_ 指向已废弃的共享内存 -> 永远 acq=0、ack 冻结、生产者 dead=1。
        {
            const double tr = now_ms();
            if (tr - static_cast<double>(c.reinit_ms) >= 500.0) {
                c.reinit_ms = static_cast<uint64_t>(tr);
                if (c.ring.poll_reinit(c.dev.Get())) {
                    uint32_t nw = c.ring.stream_width(xm::kStreamMv);
                    uint32_t nh = c.ring.stream_height(xm::kStreamMv);
                    if (nw == 0u || nh == 0u) { nw = c.rw; nh = c.rh; }
                    std::printf("[v3] ring re-init after producer re-layout: %ux%u -> %ux%u codec(mv/dp/ui)=%d/%d/%d\n",
                                c.rw, c.rh, nw, nh,
                                c.ring.stream_codec(xm::kStreamMv) ? 1 : 0,
                                c.ring.stream_codec(xm::kStreamDepth) ? 1 : 0,
                                c.ring.stream_codec(xm::kStreamUi) ? 1 : 0);
                    std::fflush(stdout);
                    if (nw != c.rw || nh != c.rh) {
                        c.rw = nw; c.rh = nh;
                        (void)make_pool(c);   // 尺寸变了：重建 mv/depth 池
                    }
                }
            }
        }
        // P29-G0：WGC 抓取改在独立 lane 线程时，present 线程不再 drain（避免双取 + 防饿死）。
        if (!c.wgc_lane) { drain_wgc(c); }
        if (c.ringq.empty() && !capture_once(c)) {
            c.idle.fetch_add(1);            // 空转（不是丢帧）
            std::this_thread::sleep_for(std::chrono::milliseconds(1));
            continue;
        }
        Prepared p{};
        if (!c.ringq.pop(p)) {
            c.idle.fetch_add(1);            // 空转（不是丢帧）
            std::this_thread::sleep_for(std::chrono::milliseconds(1));
            continue;
        }
        // 等 A 的 prep fence（超时 5ms -> 丢这一帧并释放池，§26.9）
        if (c.prep_fence->GetCompletedValue() < p.prep_val) {
            HANDLE ev = CreateEventW(nullptr, FALSE, FALSE, nullptr);
            bool ok = false;
            if (ev != nullptr) {
                c.prep_fence->SetEventOnCompletion(p.prep_val, ev);
                // prep 实测 4~6ms：5ms 会让 B 大量丢帧（实测 ps 掉到 37）
                ok = (WaitForSingleObject(ev, 12) == WAIT_OBJECT_0);
                CloseHandle(ev);
            }
            if (!ok) {
                c.pres_skip.fetch_add(1);
                if (p.pool != kNoPool) { c.pool_busy[p.pool].store(false); }
                continue;
            }
        }
        // XeFG 自建链的当前后缓冲
        if (c.swap3 != nullptr) {
            const uint32_t idx = c.swap3->GetCurrentBackBufferIndex();
            if (!c.backbuf || c.backbuf_idx != idx) {
                c.backbuf.Reset();
                if (SUCCEEDED(c.swap->GetBuffer(idx, IID_PPV_ARGS(&c.backbuf)))) {
                    c.backbuf_idx = idx;
                }
            }
        }
        // ★ P3-1 的坑（本轮白屏闪退的直接原因）：upscale 路径 `p.pool == kNoPool`
        //   时 **不能**用 `mv_pool[p.pool]` 初始化（越界读 0xFFFFFFFF 下标 -> B 线程立刻挂，
        //   日志特征：ps=0 / pid=0 / push 很少 / ring 卡 2 帧 / 只有一行 [v2]）。
        ID3D12Resource* mv = nullptr;
        ID3D12Resource* dep = nullptr;
        if (p.pool != kNoPool) {
            mv = c.mv_pool[p.pool].Get();
            dep = c.dep_pool[p.pool].Get();
        }
        if (p.direct) {
            // §27.13 零拷贝：MV/Depth 直接用 ring 槽（生产者的 raw 拷贝已把它留在 COMMON）
            mv = c.ring.mv(p.slot);
            dep = c.ring.depth(p.slot);
            // 跨进程同步：等生产者把这个槽写完（共享 fence 排在呈现队列上）
            ID3D12Fence* sf = c.ring.fence(p.slot);
            const uint64_t sfv = c.ring.fence_value(p.slot);
            if (sf != nullptr && sfv != 0ull) { c.q_pres->Wait(sf, sfv); }
        }
        if (p.up_idx != kNoUpscale && c.up[p.up_idx & 1u].ready()) {
            mv = c.up[p.up_idx & 1u].mv();
            dep = c.up[p.up_idx & 1u].dep();
        }
        if (p.pool_shared) {
            // §27.16 池直写：MV/Depth 由生产者写进池，等它的槽 fence 覆盖这批拷贝
            ID3D12Fence* sf2 = c.ring.fence(p.slot);
            const uint64_t sfv2 = c.ring.fence_value(p.slot);
            if (sf2 != nullptr && sfv2 != 0ull) { c.q_pres->Wait(sf2, sfv2); }
        }
        if (mv == nullptr || dep == nullptr) {
            c.pres_skip.fetch_add(1);
            if (p.pool != kNoPool) { c.pool_busy[p.pool].store(false); }
            continue;
        }
        {
            const uint64_t prev = c.last_pub_us.exchange(p.qpc_us);
            if (prev != 0ull && p.qpc_us > prev && (p.qpc_us - prev) < 200000ull) {
                c.last_D_us.store(static_cast<uint32_t>(p.qpc_us - prev));
            }
        }
        // ★ §26.20 波动输入 -> 平滑输出（移植 lock_frame 1.3.3 的 rt_auto_feed_ms）：
        //   frameRenderTime 必须 >= max(n*vblank, **游戏时钟**的输入中位)。
        //   小于它，XeFG pacer 就会把两帧塞进同一个刷新周期（合成器只显示一帧）-> 顿挫；
        //   用我们自己的到达/呈现间隔会自激（Present 阻塞反过来抬高测量值）。
        {
            const uint64_t d = (prev_qpc_us != 0ull && p.qpc_us > prev_qpc_us)
                                   ? (p.qpc_us - prev_qpc_us) : 0ull;
            if (d != 0ull) { (void)c.in_ring.push(static_cast<double>(d) / 1000.0); }
            prev_qpc_us = p.qpc_us;
            const uint32_t nk = std::max(1u, c.k_live.load());
            if (nk != c.rt_last_n) {                 // k 变是台阶：预算与相位都重锚
                c.budget.reset();
                c.cad_phase = 0.0;
                c.rt_last_n = nk;
            }
            const double med = c.in_ring.median();
            ema_in_ms = c.in_ring.mean();
            // ★ §26.23 自洽规则（替代相位累加器）：
            //   · n = floor(本批实际经过的 vblank + 0.15)，夹在 [k, min(k+1,4)]
            //     （+0.15 容忍"刚好差一点"，例如 3.96 -> 4）
            //   · 预算 = max(n*vblank, 本批实际间隔)
            //       - >= n*vblank  <=> pacer 不会把两帧塞进同一格
            //       - >= 实际间隔  <=> 预算不撒谎（60/61 的 rt=25 < med=27 就是撒谎）
            //   两条同时满足，所以不会再出现"压缩/留空"的卡顿。
            const bool cad_ok = c.cadence_on && (c.ctl_state.load() == 0u) && nk >= 2u &&
                                (d != 0ull || med > 1.0);
            if (cad_ok) {
                const double d_ms = (d != 0ull) ? (static_cast<double>(d) / 1000.0) : med;
                const double vbs  = d_ms / vb_ms;              // 本批实际经过几个 vblank
                int n = static_cast<int>(std::floor(vbs + 0.15));
                const uint32_t cap = std::min<uint32_t>(nk + 1u, 4u);   // XeFG MFG 上限 4x
                if (n < static_cast<int>(nk))  { n = static_cast<int>(nk); }
                if (n > static_cast<int>(cap)) { n = static_cast<int>(cap); }
                c.cad_n = static_cast<uint32_t>(n);
                const double plan = vb_ms * static_cast<double>(n);
                gap_ms = (plan > d_ms) ? plan : d_ms;          // max(n*vblank, 实际间隔)
            } else {
                c.cad_n = 0u;
                c.budget.update(nk, vb_ms, med);
                gap_ms = c.budget.feed();        // 网格步进 = 喂给 XeFG 的预算（两者必须一致）
            }
            c.cad_n_last.store(c.cad_n >= 2u ? c.cad_n : nk);   // 与本行 rt 同帧快照
            c.rt_feed_x100.store(static_cast<uint32_t>(gap_ms * 100.0 + 0.5));
            c.rt_med_x100.store(static_cast<uint32_t>(c.in_ring.median() * 100.0 + 0.5));
        }
        const uint32_t thisPid = c.pid.load();
        // 与 v1 同序：tag_res(MV/DEPTH) -> tag_constants -> set_present_id -> BACKBUFFER
        //              -> 后缓冲拷贝 -> Present
        {
            // allocator 若仍在被 GPU 使用，Reset() 会返回 E_FAIL（之前静默忽略 ->
            // 后续 Close/Execute 变成 no-op = 后缓冲永远没被写入 = 画面发灰/花）。
            // 这里等到上一帧提交完成再重试一次，并只打印一次失败。
            HRESULT hr = c.pres_alloc->Reset();
            if (FAILED(hr)) {
                const uint64_t want = c.pres_val;
                for (int spin = 0; spin < 50 && c.pres_fence->GetCompletedValue() < want; ++spin) {
                    Sleep(1);
                }
                hr = c.pres_alloc->Reset();
                static int rn = 0;
                if (++rn <= 3) {
                    std::printf("[v3] pres_alloc reset retry hr=0x%08lX\n",
                                static_cast<unsigned long>(hr));
                    std::fflush(stdout);
                }
            }
            hr = c.pres_list->Reset(c.pres_alloc.Get(), nullptr);
            // convert 已在 A 完成（同一个 prep fence 保证就绪）
            // §26.28：只认 A 快照进来的 sink；缺失才回退到共享成员
            if (p.sink == nullptr) { p.sink = c.colour.sink.Get(); }
            static int ln = 0;
            if (FAILED(hr) && ++ln <= 3) {
                std::printf("[v3] pres_list reset hr=0x%08lX\n", static_cast<unsigned long>(hr));
                std::fflush(stdout);
            }
            if (c.backbuf && p.sink != nullptr) {
                auto bar = [&](ID3D12Resource* r, D3D12_RESOURCE_STATES a, D3D12_RESOURCE_STATES b) {
                    if (r == nullptr || a == b) { return; }
                    D3D12_RESOURCE_BARRIER t2{};
                    t2.Type = D3D12_RESOURCE_BARRIER_TYPE_TRANSITION;
                    t2.Transition.pResource = r;
                    t2.Transition.Subresource = D3D12_RESOURCE_BARRIER_ALL_SUBRESOURCES;
                    t2.Transition.StateBefore = a; t2.Transition.StateAfter = b;
                    c.pres_list->ResourceBarrier(1, &t2);
                };
                auto* sink = static_cast<ID3D12Resource*>(p.sink);
                bar(sink, D3D12_RESOURCE_STATE_COMMON, D3D12_RESOURCE_STATE_COPY_SOURCE);
                const uint32_t bidx = (c.backbuf_idx < 8u) ? c.backbuf_idx : 0u;
                bar(c.backbuf.Get(), c.bb_state[bidx], D3D12_RESOURCE_STATE_COPY_DEST);
                D3D12_TEXTURE_COPY_LOCATION sc{};
                sc.pResource = sink;
                sc.Type = D3D12_TEXTURE_COPY_TYPE_SUBRESOURCE_INDEX; sc.SubresourceIndex = 0;
                D3D12_TEXTURE_COPY_LOCATION dc{}; dc.pResource = c.backbuf.Get();
                dc.Type = D3D12_TEXTURE_COPY_TYPE_SUBRESOURCE_INDEX; dc.SubresourceIndex = 0;
                const D3D12_BOX box{ 0, 0, 0, c.W, c.H, 1 };
                c.pres_list->CopyTextureRegion(&dc, 0, 0, 0, &sc, &box);
                const uint32_t kk_mark = c.k_live.load();
                if (c.tag_hudless && c.hud.out != nullptr && c.ring.ui_valid(p.slot)) {
                    ID3D12Resource* patch = c.ring.ui(p.slot);
                    // §27.9 UI 支撑域是码流时：先解码到本地 R10 纹理，再交给重建
                    if (patch != nullptr && c.ring.stream_codec(xm::kStreamUi)) {
                        if (!c.ui_local) {
                            D3D12_RESOURCE_DESC ud{};
                            ud.Dimension = D3D12_RESOURCE_DIMENSION_TEXTURE2D;
                            ud.Width = c.W; ud.Height = c.H;
                            ud.DepthOrArraySize = 1; ud.MipLevels = 1;
                            ud.Format = DXGI_FORMAT_R10G10B10A2_UNORM;
                            ud.SampleDesc.Count = 1;
                            ud.Layout = D3D12_TEXTURE_LAYOUT_UNKNOWN;
                            // typed 解码写 UAV：缺这个 flag 会在 Execute 时报 INVALID_CALL
                            ud.Flags = D3D12_RESOURCE_FLAG_ALLOW_UNORDERED_ACCESS;
                            D3D12_HEAP_PROPERTIES hp{}; hp.Type = D3D12_HEAP_TYPE_DEFAULT;
                            hp.CreationNodeMask = 1; hp.VisibleNodeMask = 1;
                            (void)c.dev->CreateCommittedResource(&hp, D3D12_HEAP_FLAG_NONE, &ud,
                                    D3D12_RESOURCE_STATE_COMMON, nullptr, IID_PPV_ARGS(&c.ui_local));
                        }
                        if (c.ui_local) {
                            (void)decode_codec_slot(c, c.pres_list.Get(), patch, c.ui_local.Get(), c.W, c.H);
                            patch = c.ui_local.Get();
                        }
                    }
                    if (patch != nullptr) {
                        c.hud.record(c.pres_list.Get(), c.dev.Get(), static_cast<ID3D12Resource*>(p.sink), patch);
                    }
                }
                if (c.mark_real && c.mark_tex != nullptr && kk_mark != 0u &&
                    (thisPid % kk_mark) == 0u) {
                    // 只有**真实帧**盖这个红块：屏幕上红块每 k 帧闪一次 = 中间那些就是插值帧；
                    // 若每帧都亮 => 插值没上屏（看到的是真实帧连播）。
                    D3D12_TEXTURE_COPY_LOCATION ms{};
                    ms.pResource = c.mark_tex.Get();
                    ms.Type = D3D12_TEXTURE_COPY_TYPE_SUBRESOURCE_INDEX; ms.SubresourceIndex = 0;
                    D3D12_TEXTURE_COPY_LOCATION mdst{};
                    mdst.pResource = c.backbuf.Get();
                    mdst.Type = D3D12_TEXTURE_COPY_TYPE_SUBRESOURCE_INDEX; mdst.SubresourceIndex = 0;
                    const D3D12_BOX mbox{ 0, 0, 0, 16, 16, 1 };
                    c.pres_list->CopyTextureRegion(&mdst, 8, 8, 0, &ms, &mbox);
                }
                // FLIP_DISCARD：临 Present 前必须是 PRESENT（v1 同款；离开 PRESENT 会隐式同步）
                bar(c.backbuf.Get(), D3D12_RESOURCE_STATE_COPY_DEST, D3D12_RESOURCE_STATE_PRESENT);
                c.bb_state[bidx] = D3D12_RESOURCE_STATE_PRESENT;
                bar(sink, D3D12_RESOURCE_STATE_COPY_SOURCE, D3D12_RESOURCE_STATE_COMMON);
                // 诊断探针：把后缓冲中心 64x64 拷到回读缓冲（下一帧读，避免与 Present 抢）
                static uint32_t probe_n = 0;
                if (c.rb != nullptr && !c.rb_pending && (++probe_n % 30u) == 1u) {
                    bar(c.backbuf.Get(), D3D12_RESOURCE_STATE_PRESENT,
                        D3D12_RESOURCE_STATE_COPY_SOURCE);
                    D3D12_TEXTURE_COPY_LOCATION s2{};
                    s2.pResource = c.backbuf.Get();
                    s2.Type = D3D12_TEXTURE_COPY_TYPE_SUBRESOURCE_INDEX; s2.SubresourceIndex = 0;
                    D3D12_TEXTURE_COPY_LOCATION d2{};
                    d2.pResource = c.rb.Get();
                    d2.Type = D3D12_TEXTURE_COPY_TYPE_PLACED_FOOTPRINT;
                    d2.PlacedFootprint.Offset = 0;
                    d2.PlacedFootprint.Footprint.Format = DXGI_FORMAT_R10G10B10A2_UNORM;
                    d2.PlacedFootprint.Footprint.Width = 64;
                    d2.PlacedFootprint.Footprint.Height = 64;
                    d2.PlacedFootprint.Footprint.Depth = 1;
                    d2.PlacedFootprint.Footprint.RowPitch = 64u * 4u;
                    const D3D12_BOX pbox{ c.W / 2u, c.H / 2u, 0,
                                          c.W / 2u + 64u, c.H / 2u + 64u, 1 };
                    c.pres_list->CopyTextureRegion(&d2, 0, 0, 0, &s2, &pbox);
                    bar(c.backbuf.Get(), D3D12_RESOURCE_STATE_COPY_SOURCE,
                        D3D12_RESOURCE_STATE_PRESENT);
                    c.rb_pending = true;
                }
            }
            if (c.single_list) {
                (void)tag_res(c.fg, c.pres_list.Get(), thisPid, dep, XEFG_SWAPCHAIN_RES_DEPTH);
                (void)tag_res(c.fg, c.pres_list.Get(), thisPid, mv, XEFG_SWAPCHAIN_RES_MOTION_VECTOR);
                // HUDless：UI 不参与插值（MGPU_TAG_HUDLESS=1 且 producer 提供了 UI patch）
                if (c.tag_hudless && c.hud.out != nullptr && c.ring.ui_valid(p.slot)) {
                    (void)tag_res(c.fg, c.pres_list.Get(), thisPid, c.hud.out.Get(),
                                  XEFG_SWAPCHAIN_RES_HUDLESS_COLOR);
                }
            }
            c.pres_list->Close();
            ID3D12CommandList* ls[1] = { c.pres_list.Get() };
            // ★ 跨队列同步（之前漏了，是"颜色发灰 + Present 阻塞"的直接原因）：
            //   sink / mv / dep 都由 A 的 **COMPUTE 队列** 写出，B 在 **DIRECT 队列** 读它们。
            //   只做 CPU 侧 GetCompletedValue 等待不满足 D3D12 的队列家族规则：
            //   必须在提交侧 GPU 排一次 Wait，否则驱动可能读到旧内容（灰/脏）甚至插入隐式同步
            //   （实测 present 23~28ms，而 v1 只有 5ms —— v1 是单队列，天然有序）。
            c.q_pres->Wait(c.prep_fence.Get(), p.prep_val);
            c.q_pres->ExecuteCommandLists(1, ls);
            c.cpy_val = ++c.cpy_val;
            c.q_pres->Signal(c.cpy_fence.Get(), c.cpy_val);   // 拷贝异步跑，下面等节拍
        }
        // 节奏：**retiming 网格**（§26.19.5）——放在拷贝提交之后，
        // 让 4K 拷贝在等待期里并行完成，Present 时刻队列里只剩 tag（v1 的形态）。
        const double t = now_ms();
        {
            // ★ §26.23 网格 = **同一批的预算**（cadence: n·vblank；非 cadence: PresentBudget 的 feed）。
            //   绝对不能再按 k·vblank 或 EMA 另算一遍 —— 那正是 60/61 卡顿的根源：
            //   预算说 25ms（3 格），实际 27ms 一批 -> pacer 压缩 -> 两帧挤一格。
            //   规则：早到的帧先等（吸收抖动）；晚到的立即呈现（不追帧、不 burst）；
            //         **环里已有排队帧时绝不再等**（否则积压 -> 池枯 -> drop）。
            const bool backlog = (c.ringq.size() > 0u);
            if (next_due <= 0.0) { next_due = t; }
            const double wait_g = next_due - t;
            if (c.re_time && !backlog && wait_g > 0.5 * gap_ms) {
                std::this_thread::sleep_for(std::chrono::microseconds(
                    static_cast<int>((wait_g - 0.5 * gap_ms) * 1000.0)));
            }
        }
        // Present 前只提交 tag（几乎空）：tag_res(MV/DEPTH)，等拷贝 fence
        if (!c.single_list && c.tag_list != nullptr && c.tag_alloc != nullptr) {
            HRESULT th = c.tag_alloc->Reset();
            if (SUCCEEDED(th)) {
                th = c.tag_list->Reset(c.tag_alloc.Get(), nullptr);
            }
            if (SUCCEEDED(th)) {
                (void)tag_res(c.fg, c.tag_list.Get(), thisPid, dep, XEFG_SWAPCHAIN_RES_DEPTH);
                (void)tag_res(c.fg, c.tag_list.Get(), thisPid, mv, XEFG_SWAPCHAIN_RES_MOTION_VECTOR);
                c.tag_list->Close();
                ID3D12CommandList* tl[1] = { c.tag_list.Get() };
                if (c.cpy_val != 0ull) { c.q_pres->Wait(c.cpy_fence.Get(), c.cpy_val); }
                c.q_pres->ExecuteCommandLists(1, tl);
            }
        }
        // 帧常量（相机缺失时用共享帧元数据补齐，与 v1 同源）
        XefgFrameConstants kconsts{};
        {
            const uint32_t kk_now = std::max(1u, c.k_live.load());
            const CameraFrame cam = c.ring.camera(p.slot);
            kconsts = make_xefg_constants(cam, xcfg);
            xm::XmFrameShared fm{};
            if (c.ring.frame_meta(p.slot, &fm)) {
                if (kconsts.mv_scale_x == 0.0f) { kconsts.mv_scale_x = fm.mv_scale_x; }
                if (kconsts.mv_scale_y == 0.0f) { kconsts.mv_scale_y = fm.mv_scale_y; }
                if (kconsts.jitter_x == 0.0f) { kconsts.jitter_x = fm.jitter_x; }
                if (kconsts.jitter_y == 0.0f) { kconsts.jitter_y = fm.jitter_y; }
            }
            // ★ frameRenderTime = **这批 n 帧要摊的时间**（§26.20，不是裸输入间隔、也不是 k*vblank）。
            //   1.3.3 的真机结论：3 帧被告知要摊 5 个 vblank -> pacer 两个塞一格、下一个空着
            //   = 眼睛看到的"跳"。这里用 PresentBudget 整形后的值（>= max(n*vblank, 中位)）。
            // gap_ms 已在上面定好：cadence 模式 = n*vblank；否则 = PresentBudget 的 feed。
            // 两者都满足"预算 = 这批 n 帧要摊的时间"，绝不能小于 n*vblank（否则 pacer 压缩）。
            kconsts.frame_render_ms = static_cast<float>(gap_ms > 1.0 ? gap_ms : (vb_ms * kk_now));
        }
        // k=1 时必须 interp=0（不插值，输出=输入）；否则会白算一帧插值。
        const uint32_t kk_live = c.k_live.load();
        const uint32_t n_batch = (c.cad_n >= 2u) ? c.cad_n : kk_live;   // §26.23 每批张数
        // P29（§B1）：sourcePeriodNs = 限帧器目标 tick = k/refresh（ns），免疫 credit 反馈。
        if (c.pacing_live) {
            const uint32_t nk_src = (kk_live != 0u) ? kk_live : 1u;
            const int64_t tickNs = (c.hz != 0u)
                ? static_cast<int64_t>(std::llround(1e9 * static_cast<double>(nk_src) /
                                                    static_cast<double>(c.hz)))
                : 0;
            c.fg.pacing_set_source_period_ns(tickNs);
        }
        c.fg.set_interp(c.interp0 ? 0u : ((n_batch >= 2u) ? (n_batch - 1u) : 0u));
        c.fg.tag_constants(thisPid, &kconsts);
        c.fg.set_present_id(thisPid);
        {
            xm::XmFrameShared fmr{};
            uint32_t rbx = 0u, rby = 0u, rw = c.W, rh = c.H;
            if (c.ring.frame_meta(p.slot, &fmr)) {
                xm::interp_rect_from_frame(fmr, c.W, c.H, rbx, rby, rw, rh);
            }
            tag_backbuffer_rect(c.fg, thisPid, rbx, rby, rw, rh);
        }
        const uint64_t p0 = now_us();
        const bool pok = c.fg.present(c.pres_sync.load());
        const uint32_t dt_us = static_cast<uint32_t>(now_us() - p0);
        c.present_us_sum.fetch_add(dt_us);
        uint32_t mxs = c.present_us_max.load();
        while (dt_us > mxs && !c.present_us_max.compare_exchange_weak(mxs, dt_us)) {}
        if (pok) {
            c.pres.fetch_add(1);
            c.pid.fetch_add(1);                      // INV-3：只有真 Present 才 +1
            // ★ 生产者 PaceLimiter 的心跳/ack 是 DfSync.presented_seq（不是 df_presented_seq）。
            //   v2 之前没写它 -> pacer 认为消费者已死 -> engage=0 -> 生产者自由跑到 66~68/s。
            if (c.sync != nullptr) {
                LARGE_INTEGER qp{}; QueryPerformanceCounter(&qp);
                c.sync->presented_qpc = static_cast<uint64_t>(qp.QuadPart);
                c.sync->presented_seq = static_cast<uint64_t>(thisPid);
            }
            {
                // 平滑度样本：只有真正 Present 成功才算（skip 不算，否则统计被污染）
                std::lock_guard<std::mutex> g(c.smt_mu);
                c.smt.on_present(static_cast<double>(now_us()) / 1000.0);
            }
            ++c.grid_n;                      // 占掉这一格
        } else {
            c.pres_skip.fetch_add(1);
        }
        // retiming：网格推进（只有真 Present 才占一格）。
        //   落后超过一格就重锚到 now+gap，避免"追赶 burst"（实测绝对网格会系统性跳格）。
        if (pok) {
            const double tn = now_ms();
            next_due = ((next_due <= 0.0) ? tn : next_due) + gap_ms;
            if (next_due < tn - gap_ms) { next_due = tn + gap_ms; }
        }
        // 池的延迟归还：**这里只登记**，完成检查在每轮循环开头（见上）。
        {
            const uint64_t pv2 = ++c.pres_val;
            c.q_pres->Signal(c.pres_fence.Get(), pv2);
            bool slot = true;
            if (p.pool == kNoPool) { slot = true; }   // upscale 路径没有池要还
            for (int i = 0; i < 4 && p.pool != kNoPool; ++i) {
                if (c.rel_pool[i] < 0) {
                    slot = true;
                    c.rel_pool[i] = static_cast<int>(p.pool);
                    c.rel_val[i] = pv2;
                    slot = true;
                    break;
                }
            }
            if (!slot) {
                // 极端情况：两个释放槽都被占 -> 直接归还（宁可冒一次覆盖风险，也不赌死锁）
                c.pool_busy[p.pool].store(false);
            }
        }
        // credit：呈现即推进（§26.7）；消费端退出由生产者看门狗兜底
        if (p.direct) {
            // §27.13 tag 的 validity 是 UNTIL_NEXT_PRESENT -> 直挂帧要**晚一帧**才 ack，
            //   否则生产者可能在 XeFG 的 GPU 工作完成前覆盖槽内容（拖影/错位）。
            if (c.direct_ack_pending != 0ull) { ack_advance(c, c.direct_ack_pending); }
            c.direct_ack_pending = p.seq;
        } else {
            ack_advance(c, p.seq);   // §26.27 单调 ack
        }
        // ★ §27.10/§27.14 prefetch-inputs（lock_frame 的 --prefetch-inputs）：
        //   把**下一槽**的 MV/Depth 取进 pool（码流=解码、raw=拷贝）提交到 q_prep ——
        //   它会在本帧 Present 之后的空窗里跑完，下一帧只等 fence、不再占关键路径。
        //   §27.14：raw 拷贝（2×66MB ≈ 7.4ms）也走这里，于是 prep 关键路径只剩 color convert。
        if (c.prefetch_on && !c.pf_valid && p.pool != kNoPool && !p.direct && !c.need_up &&
            !p.pool_shared) {
            const uint32_t nslot = (p.slot + 1u) % c.ring.slots();
            ID3D12Fence* pf = c.ring.fence(nslot);
            const uint64_t pfv = c.ring.fence_value(nslot);
            if (pf != nullptr && pfv != 0ull && pf->GetCompletedValue() >= pfv) {
                int pfp = -1;
                for (int i = 0; i < 4; ++i) {
                    if (!c.pool_busy[i].load()) { pfp = i; break; }
                }
                if (pfp >= 0) {
                    const uint32_t li2 = c.prep_idx & 1u;
                    c.prep_alloc[li2]->Reset();
                    c.prep_list[li2]->Reset(c.prep_alloc[li2].Get(), nullptr);
                    ID3D12GraphicsCommandList* cl2 = c.prep_list[li2].Get();
                    bool did = false;
                    const bool mv_c = c.ring.stream_codec(xm::kStreamMv);
                    const bool dp_c = c.ring.stream_codec(xm::kStreamDepth);
                    auto bar2 = [&](ID3D12Resource* r, D3D12_RESOURCE_STATES a, D3D12_RESOURCE_STATES b) {
                        if (r == nullptr || a == b) { return; }
                        D3D12_RESOURCE_BARRIER t{};
                        t.Type = D3D12_RESOURCE_BARRIER_TYPE_TRANSITION;
                        t.Transition.pResource = r;
                        t.Transition.Subresource = D3D12_RESOURCE_BARRIER_ALL_SUBRESOURCES;
                        t.Transition.StateBefore = a;
                        t.Transition.StateAfter = b;
                        cl2->ResourceBarrier(1, &t);
                    };
                    auto cp2 = [&](ID3D12Resource* src, ID3D12Resource* dst) {
                        if (src == nullptr || dst == nullptr) { return; }
                        D3D12_TEXTURE_COPY_LOCATION sc{}; sc.pResource = src;
                        sc.Type = D3D12_TEXTURE_COPY_TYPE_SUBRESOURCE_INDEX; sc.SubresourceIndex = 0;
                        D3D12_TEXTURE_COPY_LOCATION dc{}; dc.pResource = dst;
                        dc.Type = D3D12_TEXTURE_COPY_TYPE_SUBRESOURCE_INDEX; dc.SubresourceIndex = 0;
                        const D3D12_BOX box{ 0, 0, 0, c.rw, c.rh, 1 };
                        cl2->CopyTextureRegion(&dc, 0, 0, 0, &sc, &box);
                    };
                    if (mv_c) {
                        did = decode_codec_slot(c, cl2, c.ring.mv(nslot),
                                                c.mv_pool[pfp].Get(), c.rw, c.rh) || did;
                    }
                    if (dp_c) {
                        did = decode_codec_slot(c, cl2, c.ring.depth(nslot),
                                                c.dep_pool[pfp].Get(), c.rw, c.rh) || did;
                    }
                    if (!mv_c && !dp_c) {
                        // §27.14 raw 预取拷贝：2×66MB 在本帧 Present 的空窗里搬完
                        ID3D12Resource* mvs = c.ring.mv(nslot);
                        ID3D12Resource* dps = c.ring.depth(nslot);
                        bar2(mvs, D3D12_RESOURCE_STATE_COMMON, D3D12_RESOURCE_STATE_COPY_SOURCE);
                        bar2(dps, D3D12_RESOURCE_STATE_COMMON, D3D12_RESOURCE_STATE_COPY_SOURCE);
                        bar2(c.mv_pool[pfp].Get(), D3D12_RESOURCE_STATE_COMMON,
                             D3D12_RESOURCE_STATE_COPY_DEST);
                        bar2(c.dep_pool[pfp].Get(), D3D12_RESOURCE_STATE_COMMON,
                             D3D12_RESOURCE_STATE_COPY_DEST);
                        cp2(mvs, c.mv_pool[pfp].Get());
                        cp2(dps, c.dep_pool[pfp].Get());
                        bar2(c.mv_pool[pfp].Get(), D3D12_RESOURCE_STATE_COPY_DEST,
                             D3D12_RESOURCE_STATE_COMMON);
                        bar2(c.dep_pool[pfp].Get(), D3D12_RESOURCE_STATE_COPY_DEST,
                             D3D12_RESOURCE_STATE_COMMON);
                        bar2(mvs, D3D12_RESOURCE_STATE_COPY_SOURCE, D3D12_RESOURCE_STATE_COMMON);
                        bar2(dps, D3D12_RESOURCE_STATE_COPY_SOURCE, D3D12_RESOURCE_STATE_COMMON);
                        did = (mvs != nullptr && dps != nullptr);
                    }
                    cl2->Close();
                    if (did) {
                        ID3D12CommandList* ls2[1] = { cl2 };
                        c.q_prep->ExecuteCommandLists(1, ls2);
                        c.q_prep->Signal(c.prep_fence.Get(), ++c.prep_val);
                        c.prep_idx++;
                        c.pool_busy[pfp].store(true);
                        c.pf_valid = true;
                        c.pf_slot  = nslot;
                        c.pf_pool  = static_cast<uint32_t>(pfp);
                    }
                }
            }
        }
    }
}

}  // namespace

int main(int, char**) {
    // 关键：stdout 必须不缓冲。之前崩溃时缓冲区里的日志全丢 -> 日志 0 字节，什么也查不到。
    (void)setvbuf(stdout, nullptr, _IONBF, 0);
    std::printf("[v3] start pid=%lu build=%s %s\n",
                static_cast<unsigned long>(GetCurrentProcessId()), __DATE__, __TIME__);
    const bool vstep = mgpu::env_flag_value(std::getenv("MGPU_V2_VERBOSE"), false);
    std::fflush(stdout);
    SetProcessDpiAwarenessContext(DPI_AWARENESS_CONTEXT_PER_MONITOR_AWARE_V2);
    if (vstep) { std::printf("[v3] step: before dpi\n"); std::fflush(stdout); }

    (void)timeBeginPeriod(1);
    SetPriorityClass(GetCurrentProcess(), HIGH_PRIORITY_CLASS);

    V2Ctx c;
    if (vstep) { std::printf("[v3] step: before ctx\n"); std::fflush(stdout); }

    c.credit_on = mgpu::env_flag_value(std::getenv("MGPU_CREDIT"), false);
    // P3-1 回退开关：ring 槽直接上采样（默认开）；若某些卡对跨适配器共享资源建 SRV 报错，设 0 回退
    c.ring_upscale = mgpu::env_flag_value(std::getenv("MGPU_V2_RING_UPSCALE"), true);

    // JSONL 指标落盘（§26.19）：默认开，写 CWD 的 v2_metrics.jsonl，追加不覆盖。
    //   MGPU_V2_JSONL=0      -> 关闭
    //   MGPU_V2_JSONL=<path> -> 指定文件
    {
        const char* jv = std::getenv("MGPU_V2_JSONL");
        bool        on = true;
        const char* path = "v2_metrics.jsonl";
        if (jv != nullptr) {
            if (!mgpu::env_flag_value(jv, true)) {
                on = false;
            } else if (std::strcmp(jv, "1") != 0) {
                path = jv;
            }
        }
        if (on) {
            c.jf = std::fopen(path, "a");
            if (c.jf != nullptr) {
                std::printf("[v3] jsonl -> %s\n", path);
                std::fflush(stdout);
            }
        }
    }
    // 进 RUN 之前提前打开 XeFG（把 enable 切换藏起来）；默认关闭，见 fg_early 注释。
    c.fg_early = mgpu::env_flag_value(std::getenv("MGPU_V2_EARLY_FG"), false);
    // ★ §26.23：**网格默认打开**。cadence 模式把预算喂成 n*vblank 后，B 必须按同一个
    //   n*vblank 网格呈现，两者才自洽；否则"预算说 25ms、实际 27ms 一批"→ pacer 压缩 → 卡顿
    //   （60/61 实测 rt=25.0 vs med=26.7）。backlog 时不等，所以不会顶住池。
    // ★ §26.26 同上：B 侧自己再排一次网格 = 第二个节奏器，与"旧版控制方法"打架 → 默认**关**。
    c.re_time  = mgpu::env_flag_value(std::getenv("MGPU_V2_RETIME"), false);
    // ★ §27.3 固定倍率：cadence **必须默认关**（设计上 k 由 MEASURE 决定、不再逐批改 n）。
    //   之前这里 env 默认写成 true，把成员默认(false)覆盖掉了 -> n 在 3/4 之间跳、
    //   预算变成 33.33ms 而输入只有 29ms -> pacer 被迫 hold -> 卡顿（71/73 的 cv 0.21~0.33）。
    c.cadence_on = mgpu::env_flag_value(std::getenv("MGPU_V2_CADENCE"), false);
    // P29-G0：WGC 独立抓取 lane（§29 B3）。默认关（A/B）；开启后 WGC 抓取不再占 present 线程，
    //   present 线程的等待/阻塞不再饿死 WGC 池（防配对失配）。
    c.wgc_lane = mgpu::env_flag_value(std::getenv("MGPU_XEFG_WGC_LANE"), false);
    // P29：批内节奏接管模式（off/observe/takeover）。
    if (const char* pm = std::getenv("MGPU_XEFG_PACING")) {
        if (std::strcmp(pm, "takeover") == 0) { c.pacing_mode = 2; }
        else if (std::strcmp(pm, "observe") == 0) { c.pacing_mode = 1; }
        else if (std::strcmp(pm, "off") == 0) { c.pacing_mode = 0; }
        else { c.pacing_mode = std::atoi(pm) != 0 ? 2 : 0; }
    }
    c.auto_fallback = !mgpu::env_flag_value(std::getenv("MGPU_V2_NO_AUTOFALLBACK"), false);
    c.no_convert = mgpu::env_flag_value(std::getenv("MGPU_V2_NO_CONVERT"), false);
    c.interp0 = mgpu::env_flag_value(std::getenv("MGPU_V2_INTERP0"), false);
    c.mark_real = mgpu::env_flag_value(std::getenv("MGPU_V2_MARK_REAL"), false);
    // §27.8 UI 合成（= lock_frame 已验证的 v34 patch 路径 -> XeFG mode 4 BACKBUFFER_HUDLESS）：
    //   生产者把「UI 支撑域」写进 streams[kStreamUi]；消费者用 支撑域+颜色 重建 HUDless，
    //   然后 tag HUDLESS_COLOR（backbuffer 已 tag），XeFG 在 AUTO 下自动走 mode 4。
    //   默认**开启**（逐槽 ui_valid() 保证只在生产者真的发布了 patch 时才生效）；
    //   MGPU_TAG_HUDLESS=0 可关。
    // ★ 2026-12-20：HUDless/UI 默认关闭（性价比过低）。
    c.tag_hudless = mgpu::env_flag_value(std::getenv("MGPU_TAG_HUDLESS"), false);
    // §27.13/§27.15 raw 槽直挂（零拷贝）：默认开；MGPU_V3_DIRECT_TAG=0 强制走 prefetch 拷贝
    c.direct_tag_on = mgpu::env_flag_value(std::getenv("MGPU_V3_DIRECT_TAG"), false);
    c.pool_share_on = mgpu::env_flag_value(std::getenv("MGPU_V3_POOL_SHARE"), false);
    std::printf("[v3] direct tag (zero-copy MV/depth from ring) = %d\n",
                c.direct_tag_on ? 1 : 0);
    if (const char* e2 = std::getenv("MGPU_V2_KMAX")) {
        const int n = std::atoi(e2);
        if (n >= 2 && n <= 8) { c.kmax_env = static_cast<uint32_t>(n); }
    }
    c.single_list = mgpu::env_flag_value(std::getenv("MGPU_V2_SINGLE_LIST"), true);
    c.k_auto = true;                                  // 缺省 = 三态自动算 k
    if (const char* e = std::getenv("MGPU_K")) {
        const int kk = std::atoi(e);
        if (kk >= 1) { c.k = static_cast<uint32_t>(kk); c.k_auto = false; }
    }
    c.k_live.store(c.k);
    if (!c.k_auto) { c.ctl_state.store(0u); }   // 固定 k = 直接 RUN（三态机不参与）
    if (vstep) { std::printf("[v3] step: after env\n"); std::fflush(stdout); }

    if (const char* e = std::getenv("MGPU_REFRESH_HZ")) { c.hz = static_cast<uint32_t>(std::atoi(e)); }
    if (c.k == 0u) { c.k = 1u; }
    if (c.hz == 0u) { c.hz = 120u; }
    {
        // 三态机配置：c_hz/refresh 用面板标称，kmax 可由 MGPU_V2_KMAX 抬高（插值压力测试）
        mgpu::fg::ConsumerConfig ccfg;
        ccfg.c_hz = static_cast<double>(c.hz != 0u ? c.hz : 120u);
        ccfg.refresh_hz = (c.hz != 0u ? c.hz : 120u);
        ccfg.kmax = c.kmax_env;
        c.ctl = mgpu::fg::ConsumerControl(ccfg);
    if (vstep) { std::printf("[v3] step: after ctl\n"); std::fflush(stdout); }

    }
    // 消费者在线信号（producer 据此才发布记录）
    HANDLE ev_present = CreateEventW(nullptr, FALSE, FALSE, mgpu::kConsumerPresentEvent);
    if (vstep) { std::printf("[v3] step: before events\n"); std::fflush(stdout); }

    c.ev_ack = CreateEventW(nullptr, FALSE, FALSE, mgpu::kDfAckEvent);
    if (vstep) { std::printf("[v3] step: after events\n"); std::fflush(stdout); }


    // 等游戏窗口
    HWND game = nullptr;
    for (int i = 0; i < 2400 && game == nullptr; ++i) {
        game = find_game_window(L"Cyberpunk2077.exe");
        if (game == nullptr) {
            if ((i % 4) == 0) {
                std::printf("[v3] waiting for the game window ... %ds\n", i / 2);
                std::fflush(stdout);
            }
            Sleep(500);
        }
    }
    if (game == nullptr) { std::printf("[v3] game window not found\n"); return 2; }
    RECT gr{}; GetClientRect(game, &gr);
    uint32_t W = static_cast<uint32_t>(gr.right - gr.left);
    uint32_t H = static_cast<uint32_t>(gr.bottom - gr.top);
    if (W < 320u || H < 240u) { std::printf("[v3] bad game size\n"); return 2; }

    c.win = create_window(W, H);
    if (c.win == nullptr) { std::printf("[v3] create_window failed\n"); return 1; }

    // 显示适配器（呈现必须落在驱动显示器的那块卡上）
    ComPtr<IDXGIAdapter1> pick;
    ComPtr<IDXGIFactory2> factory;
    {
        ComPtr<IDXGIFactory1> f1;
        if (FAILED(CreateDXGIFactory1(IID_PPV_ARGS(&f1)))) { std::printf("[v3] FAIL CreateDXGIFactory1\n"); return 3; }
        f1.As(&factory);
        for (UINT i = 0; ; ++i) {
            ComPtr<IDXGIAdapter1> a;
            if (f1->EnumAdapters1(i, &a) == DXGI_ERROR_NOT_FOUND) { break; }
            ComPtr<IDXGIOutput> o;
            if (SUCCEEDED(a->EnumOutputs(0, &o))) {
                DXGI_OUTPUT_DESC od{};
                if (SUCCEEDED(o->GetDesc(&od)) && od.AttachedToDesktop) { pick = a; break; }
            }
        }
    }
    if (!pick) { std::printf("[v3] no display adapter\n"); return 3; }
    // §27.5.7 适配器归属诊断：证明"设备"和"显示器所在输出"是不是同一张卡。
    //   （之前把 WaitForVBlank 立即返回误读成 CrossAdapter —— 实际窗口化交换链
    //     并不拥有输出，vblank 归 DWM；这里用 DXGI 的真实归属来判定。）
    {
        DXGI_ADAPTER_DESC1 ad{};
        if (SUCCEEDED(pick->GetDesc1(&ad))) {
            std::printf("[v3] device adapter: vendor=0x%04X device=0x%04X luid=%08lX:%08lX '%ls'\n",
                        ad.VendorId, ad.DeviceId,
                        static_cast<unsigned long>(ad.AdapterLuid.HighPart),
                        static_cast<unsigned long>(ad.AdapterLuid.LowPart),
                        ad.Description);
            ComPtr<IDXGIOutput> o0;
            if (SUCCEEDED(pick->EnumOutputs(0, &o0)) && o0 != nullptr) {
                DXGI_OUTPUT_DESC od{};
                if (SUCCEEDED(o0->GetDesc(&od))) {
                    std::printf("[v3] monitor on same adapter: '%ls' monitor=%p attached=%d\n",
                                od.DeviceName, reinterpret_cast<void*>(od.Monitor),
                                od.AttachedToDesktop ? 1 : 0);
                }
            }
            std::fflush(stdout);
        }
    }
    if (vstep) { std::printf("[v3] step: adapter ok\n"); std::fflush(stdout); }
    if (FAILED(D3D12CreateDevice(pick.Get(), D3D_FEATURE_LEVEL_12_0, IID_PPV_ARGS(&c.dev)))) {
        std::printf("[v3] D3D12CreateDevice failed\n"); return 3;
    }
    {
        HRESULT hq = S_OK;
        D3D12_COMMAND_QUEUE_DESC qd{};
        // ★ 实测 GPU 99.6% 满载（gpu_busy 26.4ms / 输入 26.5ms）时，默认优先级的
        //   prep 会被游戏的图形工作排到后面，完成时间不可预测 -> A 等超时(prepto)、
        //   B 等超时(skip) -> 2× 间隔顿挫（49: 坏窗口 skip=3.18 vs 好窗口 0.04）。
        //   把两条队列提到 HIGH，让我们的 copy/convert 有确定的完成时刻。
        //   MGPU_V2_QPRIO=0 可回退。
        const bool qprio_hi = mgpu::env_flag_value(std::getenv("MGPU_V2_QPRIO"), true);
        if (qprio_hi) { qd.Priority = D3D12_COMMAND_QUEUE_PRIORITY_HIGH; }
        qd.Type = D3D12_COMMAND_LIST_TYPE_DIRECT;      // B
        hq = c.dev->CreateCommandQueue(&qd, IID_PPV_ARGS(&c.q_pres));
        if (FAILED(hq)) { std::printf("[v3] FAIL CreateCommandQueue(direct) hr=0x%08lX\n", (unsigned long)hq); return 3; }
        qd.Type = D3D12_COMMAND_LIST_TYPE_COMPUTE;     // A
        hq = c.dev->CreateCommandQueue(&qd, IID_PPV_ARGS(&c.q_prep));
        if (FAILED(hq)) { std::printf("[v3] FAIL CreateCommandQueue(compute) hr=0x%08lX\n", (unsigned long)hq); return 3; }
        // §27.6 prep 三段计时：timestamp query heap + 回读缓冲
        {
            D3D12_QUERY_HEAP_DESC qh{};
            qh.Type = D3D12_QUERY_HEAP_TYPE_TIMESTAMP;
            qh.Count = 4;
            if (SUCCEEDED(c.dev->CreateQueryHeap(&qh, IID_PPV_ARGS(&c.qheap)))) {
                D3D12_HEAP_PROPERTIES hp{};
                hp.Type = D3D12_HEAP_TYPE_READBACK;
                D3D12_RESOURCE_DESC rd{};
                rd.Dimension = D3D12_RESOURCE_DIMENSION_BUFFER;
                rd.Width = 4ull * sizeof(uint64_t);
                rd.Height = 1; rd.DepthOrArraySize = 1; rd.MipLevels = 1;
                rd.SampleDesc.Count = 1;
                rd.Layout = D3D12_TEXTURE_LAYOUT_ROW_MAJOR;
                if (FAILED(c.dev->CreateCommittedResource(&hp, D3D12_HEAP_FLAG_NONE, &rd,
                                                          D3D12_RESOURCE_STATE_COPY_DEST, nullptr,
                                                          IID_PPV_ARGS(&c.qread)))) {
                    c.qheap.Reset();
                }
            }
            if (c.qheap != nullptr && FAILED(c.q_prep->GetTimestampFrequency(&c.ts_freq))) {
                c.ts_freq = 0ull;
            }
            std::printf("[v3] prep timing: heap=%d freq=%llu\n", (c.qheap != nullptr) ? 1 : 0,
                        static_cast<unsigned long long>(c.ts_freq));
            std::fflush(stdout);
        }
        hq = c.dev->CreateFence(0, D3D12_FENCE_FLAG_NONE, IID_PPV_ARGS(&c.prep_fence));
        if (FAILED(hq)) { std::printf("[v3] FAIL CreateFence(prep) hr=0x%08lX\n", (unsigned long)hq); return 3; }
        hq = c.dev->CreateFence(0, D3D12_FENCE_FLAG_NONE, IID_PPV_ARGS(&c.pres_fence));
        if (FAILED(hq)) { std::printf("[v3] FAIL CreateFence(pres) hr=0x%08lX\n", (unsigned long)hq); return 3; }
        if (vstep) { std::printf("[v3] step: queues+fences ok\n"); std::fflush(stdout); }
        // 真实帧标记：8x8 R10 纯红纹理（UAV 清一次 -> COPY_SOURCE），每 k 帧拷到后缓冲左上角
        if (c.mark_real) {
            D3D12_RESOURCE_DESC md{};
            md.Dimension = D3D12_RESOURCE_DIMENSION_TEXTURE2D;
            md.Width = 16; md.Height = 16;
            md.DepthOrArraySize = 1; md.MipLevels = 1;
            md.Format = DXGI_FORMAT_R10G10B10A2_UNORM;
            md.SampleDesc.Count = 1;
            md.Flags = D3D12_RESOURCE_FLAG_ALLOW_UNORDERED_ACCESS;
            D3D12_HEAP_PROPERTIES hp{}; hp.Type = D3D12_HEAP_TYPE_DEFAULT;
            hp.CreationNodeMask = 1; hp.VisibleNodeMask = 1;
            if (SUCCEEDED(c.dev->CreateCommittedResource(&hp, D3D12_HEAP_FLAG_NONE, &md,
                    D3D12_RESOURCE_STATE_COMMON, nullptr, IID_PPV_ARGS(&c.mark_tex)))) {
                D3D12_DESCRIPTOR_HEAP_DESC hd{};
                hd.Type = D3D12_DESCRIPTOR_HEAP_TYPE_CBV_SRV_UAV;
                hd.NumDescriptors = 1;
                hd.Flags = D3D12_DESCRIPTOR_HEAP_FLAG_SHADER_VISIBLE;
                ComPtr<ID3D12DescriptorHeap> heap;
                if (SUCCEEDED(c.dev->CreateDescriptorHeap(&hd, IID_PPV_ARGS(&heap)))) {
                    D3D12_UNORDERED_ACCESS_VIEW_DESC uv{};
                    uv.ViewDimension = D3D12_UAV_DIMENSION_TEXTURE2D;
                    uv.Format = DXGI_FORMAT_R10G10B10A2_UNORM;
                    c.dev->CreateUnorderedAccessView(c.mark_tex.Get(), nullptr, &uv,
                                                     heap->GetCPUDescriptorHandleForHeapStart());
                    ComPtr<ID3D12CommandAllocator> ta;
                    ComPtr<ID3D12GraphicsCommandList> tl;
                    c.dev->CreateCommandAllocator(D3D12_COMMAND_LIST_TYPE_DIRECT, IID_PPV_ARGS(&ta));
                    c.dev->CreateCommandList(0, D3D12_COMMAND_LIST_TYPE_DIRECT, ta.Get(), nullptr, IID_PPV_ARGS(&tl));
                    if (ta != nullptr && tl != nullptr) {
                    D3D12_RESOURCE_BARRIER b{};
                    b.Type = D3D12_RESOURCE_BARRIER_TYPE_TRANSITION;
                    b.Transition.pResource = c.mark_tex.Get();
                    b.Transition.Subresource = D3D12_RESOURCE_BARRIER_ALL_SUBRESOURCES;
                    b.Transition.StateBefore = D3D12_RESOURCE_STATE_COMMON;
                    b.Transition.StateAfter = D3D12_RESOURCE_STATE_UNORDERED_ACCESS;
                    tl->ResourceBarrier(1, &b);
                    ID3D12DescriptorHeap* hs[1] = { heap.Get() };
                    tl->SetDescriptorHeaps(1, hs);
                    const FLOAT red[4] = { 1.0f, 0.0f, 0.0f, 1.0f };
                    tl->ClearUnorderedAccessViewFloat(
                        heap->GetGPUDescriptorHandleForHeapStart(),
                        heap->GetCPUDescriptorHandleForHeapStart(), c.mark_tex.Get(), red, 0, nullptr);
                    D3D12_RESOURCE_BARRIER u{};
                    u.Type = D3D12_RESOURCE_BARRIER_TYPE_UAV;
                    u.UAV.pResource = c.mark_tex.Get();
                    c.pres_list->ResourceBarrier(1, &u);
                    b.Transition.StateBefore = D3D12_RESOURCE_STATE_UNORDERED_ACCESS;
                    b.Transition.StateAfter = D3D12_RESOURCE_STATE_COPY_SOURCE;
                    tl->ResourceBarrier(1, &b);
                    tl->Close();
                    ID3D12CommandList* ml[1] = { tl.Get() };
                    c.q_pres->ExecuteCommandLists(1, ml);
                    }
                }
            }
        }
        // tag 用的第二对 allocator/list + 拷贝 fence（Present 前一刻只提交 tag）
        {
            D3D12_COMMAND_LIST_TYPE td = D3D12_COMMAND_LIST_TYPE_DIRECT;
            (void)c.dev->CreateCommandAllocator(td, IID_PPV_ARGS(&c.tag_alloc));
            (void)c.dev->CreateCommandList(0, td, c.tag_alloc.Get(), nullptr,
                                           IID_PPV_ARGS(&c.tag_list));
            if (c.tag_list != nullptr) { c.tag_list->Close(); }
            (void)c.dev->CreateFence(0, D3D12_FENCE_FLAG_NONE, IID_PPV_ARGS(&c.cpy_fence));
        }
        if (vstep) { std::printf("[v3] step: after mark\n"); std::fflush(stdout); }
        // 诊断探针的回读缓冲（64x64 R10，RowPitch=256B，共 16 KB）
        {
            D3D12_RESOURCE_DESC bd{};
            bd.Dimension = D3D12_RESOURCE_DIMENSION_BUFFER;
            bd.Width = 64ull * 4ull * 64ull;
            bd.Height = 1; bd.DepthOrArraySize = 1; bd.MipLevels = 1;
            bd.Format = DXGI_FORMAT_UNKNOWN; bd.SampleDesc.Count = 1;
            bd.Layout = D3D12_TEXTURE_LAYOUT_ROW_MAJOR;
            D3D12_HEAP_PROPERTIES hp{}; hp.Type = D3D12_HEAP_TYPE_READBACK;
            hp.CreationNodeMask = 1; hp.VisibleNodeMask = 1;
            (void)c.dev->CreateCommittedResource(&hp, D3D12_HEAP_FLAG_NONE, &bd,
                    D3D12_RESOURCE_STATE_COPY_DEST, nullptr, IID_PPV_ARGS(&c.rb));
        }
        D3D12_COMMAND_LIST_TYPE t1 = D3D12_COMMAND_LIST_TYPE_COMPUTE;
        for (int i = 0; i < 2; ++i) {          // P3-2：双 prep list
            if (FAILED(c.dev->CreateCommandAllocator(t1, IID_PPV_ARGS(&c.prep_alloc[i])))) {
                return 3;
            }
            if (FAILED(c.dev->CreateCommandList(0, t1, c.prep_alloc[i].Get(), nullptr,
                                                IID_PPV_ARGS(&c.prep_list[i])))) { return 3; }
            c.prep_list[i]->Close();
        }
        D3D12_COMMAND_LIST_TYPE t2 = D3D12_COMMAND_LIST_TYPE_DIRECT;
        if (FAILED(c.dev->CreateCommandAllocator(t2, IID_PPV_ARGS(&c.pres_alloc)))) { return 3; }
        if (FAILED(c.dev->CreateCommandList(0, t2, c.pres_alloc.Get(), nullptr,
                                            IID_PPV_ARGS(&c.pres_list)))) { return 3; }
        c.pres_list->Close();
    }
    if (vstep) { std::printf("[v3] step: after rb\n"); std::fflush(stdout); }
    // D3D11（WGC 抓取 + 颜色桥都建在同一块卡上）
    {
        const UINT flags11 = D3D11_CREATE_DEVICE_BGRA_SUPPORT;
        if (FAILED(D3D11CreateDevice(pick.Get(), D3D_DRIVER_TYPE_UNKNOWN, nullptr, flags11,
                                     nullptr, 0, D3D11_SDK_VERSION, &c.d11, nullptr,
                                     &c.d11ctx))) {
            std::printf("[v3] D3D11CreateDevice failed\n"); return 3;
        }
        if (vstep) { std::printf("[v3] step: d3d11 ok\n"); std::fflush(stdout); }
        c.cap.init(game, c.d11.Get(), 4u);
        if (vstep) { std::printf("[v3] step: wgc init done\n"); std::fflush(stdout); }
    }
    // xm ring（等 producer）
    for (int i = 0; i < 1800 && c.ring.slots() == 0u; ++i) {
        (void)c.ring.init(c.dev.Get());
        if (c.ring.slots() == 0u) { Sleep(100); }
    }
    if (c.ring.slots() == 0u) { std::printf("[v3] xm producer not ready\n"); return 5; }
    {
        ID3D12Resource* mv0 = c.ring.mv(0);
        if (mv0 == nullptr) { std::printf("[v3] ring slot 0 null\n"); return 5; }
        const D3D12_RESOURCE_DESC md = mv0->GetDesc();
        if (c.ring.stream_codec(xm::kStreamMv)) {
            // §27.7 码流时槽是 BUFFER：尺寸要取流的逻辑宽高，不能读 GetDesc()
            c.rw = c.ring.stream_width(xm::kStreamMv);
            c.rh = c.ring.stream_height(xm::kStreamMv);
        } else {
            c.rw = static_cast<uint32_t>(md.Width);
            c.rh = static_cast<uint32_t>(md.Height);
        }
        std::printf("[v3] render %ux%u fmt=%d, output %ux%u, k=%u hz=%u slots=%u\n",
                    c.rw, c.rh, static_cast<int>(md.Format), W, H, c.k, c.hz, c.ring.slots());
        std::fflush(stdout);
    }
    if (!make_pool(c)) { std::printf("[v3] pool alloc failed\n"); return 3; }
    if (c.tag_hudless) {
        if (c.hud.init(c.dev.Get(), W, H)) {
            std::printf("[v3] hudless reconstruct ready (MGPU_TAG_HUDLESS=1)\n");
        } else {
            c.tag_hudless = false;
            std::printf("[v3] hudless init failed -> tag off\n");
        }
        std::fflush(stdout);
    }
    if (vstep) { std::printf("[v3] step: pools ok\n"); std::fflush(stdout); }
    if (!c.colour.init(c.dev.Get(), c.d11.Get(), W, H)) {
        std::printf("[v3] colour.init failed\n"); return 3;
    }
    // 颜色空间：与 v1 同一判定（HDR10 面板 -> PQ(1)，否则 linear->sRGB(2)）。
    // 缺这一步的实测症状：画面有内容但颜色发灰/发白（PQ 当 sRGB 显示）。
    {
        bool hdr = false;
        ComPtr<IDXGIOutput> out0;
        if (SUCCEEDED(pick->EnumOutputs(0, &out0)) && out0 != nullptr) {
            ComPtr<IDXGIOutput6> o6;
            if (SUCCEEDED(out0.As(&o6)) && o6 != nullptr) {
                DXGI_OUTPUT_DESC1 od1{};
                if (SUCCEEDED(o6->GetDesc1(&od1))) {
                    hdr = (od1.ColorSpace == DXGI_COLOR_SPACE_RGB_FULL_G2084_NONE_P2020);
                }
            }
        }
        const uint32_t cmode = hdr ? 1u : 2u;
        c.colour_mode_force = cmode;
        {
            // A/B 用：MGPU_V2_COLOUR_MODE=0/1/2 覆盖自动判定（0=直通,1=PQ,2=sRGB）
            const char* e = std::getenv("MGPU_V2_COLOUR_MODE");
            if (e != nullptr && e[0] >= '0' && e[0] <= '2') {
                c.colour_mode_force = static_cast<uint32_t>(e[0] - '0');
            }
        }
        c.colour.set_mode(c.colour_mode_force);
        std::printf("[v3] colour mode=%u (%s)\n", c.colour_mode_force,
                    (c.colour_mode_force == 1u) ? "HDR10 PQ"
                                                : ((c.colour_mode_force == 2u) ? "SDR sRGB" : "passthrough"));
        std::fflush(stdout);
    }
    (void)c.up[0].init(c.dev.Get(), W, H);
    (void)c.up[1].init(c.dev.Get(), W, H);
    c.W = W; c.H = H;
    std::printf("[v3] init ok: pools=2 ring=%u\n", kPreparedRingDepth);
    std::fflush(stdout);

    // ---- §27.5 v3：**自建交换链**（阶梯回退），再交给 XeFG ----
    //   必须自建的理由：desc 路线下交换链归 XeFG 所有 —— BufferCount/Flags 不可控，
    //   切全屏会把库内部状态弄坏（68 实测 Present -> 0x887A0001）。
    //   lock_frame 1.3.3 也是"自己建 + InitFromSwapChain + Detach() 转移所有权"
    //   （040_cadence.inc:1188-1297）。
    DXGI_SWAP_CHAIN_DESC1 scd{};
    scd.Width = W; scd.Height = H;
    scd.Format = DXGI_FORMAT_R10G10B10A2_UNORM;      // XeFG 只收 HDR10
    scd.SampleDesc.Count = 1;
    scd.BufferUsage = DXGI_USAGE_RENDER_TARGET_OUTPUT;
    // BufferCount 默认 2 = lock_frame 的默认（--buffers 2..4）；MGPU_V3_BUFFERS=4 用 4。
    scd.BufferCount = mgpu::env_flag_value(std::getenv("MGPU_V3_BUFFERS"), false) ? 4u : 2u;
    scd.SwapEffect = DXGI_SWAP_EFFECT_FLIP_DISCARD;
    scd.AlphaMode = DXGI_ALPHA_MODE_IGNORE;
    bool tearing = false;
    {
        ComPtr<IDXGIFactory5> f5;
        if (factory && SUCCEEDED(factory.As(&f5)) && f5 != nullptr) {
            BOOL ok = FALSE;
            if (SUCCEEDED(f5->CheckFeatureSupport(DXGI_FEATURE_PRESENT_ALLOW_TEARING, &ok,
                                                  sizeof(ok)))) {
                tearing = (ok != FALSE);
            }
        }
    }
    c.tearing_ok = tearing;
    // §27.5.2 VRR：默认 **Present(1,0)**（驱动才能把刷新率拉长）。
    //   MGPU_V3_SYNC=0 强制非阻塞；MGPU_V3_TEARING=1 允许 tearing（与 sync=1 互斥）。
    const int sync_env = []() {
        const char* v = std::getenv("MGPU_V3_SYNC");
        if (v == nullptr || v[0] == 0) { return -1; }
        return (v[0] == '1') ? 1 : 0;
    }();
    // ★ §27.5.5 **Magpie 的结论**：VRR 靠 Present(0, ALLOW_TEARING)（不是 sync=1），
    //   窗口也不需要前台。PresenterBase.cpp: _vrr.PresentFlags() = ALLOW_TEARING。
    c.pres_sync.store((sync_env >= 0) ? static_cast<uint32_t>(sync_env) : 0u);
    const bool want_tearing = mgpu::env_flag_value(std::getenv("MGPU_V3_TEARING"), true) &&
                              c.tearing_ok && (c.pres_sync.load() == 0u);
    if (want_tearing) { scd.Flags |= DXGI_SWAP_CHAIN_FLAG_ALLOW_TEARING; }
    // lock_frame 的 --latency 1：把 DXGI 队列钉到 1（MGPU_V3_LATENCY=0 关闭）
    if (mgpu::env_flag_value(std::getenv("MGPU_V3_LATENCY"), true)) {
        ComPtr<IDXGIDevice1> dxgi_dev;
        if (SUCCEEDED(c.dev.As(&dxgi_dev)) && dxgi_dev != nullptr) {
            if (SUCCEEDED(dxgi_dev->SetMaximumFrameLatency(1u))) {
                std::printf("[v3] SetMaximumFrameLatency(1)\n");
                std::fflush(stdout);
            }
        }
    }
    // 阶梯：① 自建 hwnd 链（多组 format/effect）② composition + DirectComposition ③ desc 回退
    ComPtr<IDXGISwapChain1> app_swap;
    c.sc_from = 0; c.sc_how = "desc";
    // MGPU_V3_COMPOSITION=1：跳过 hwnd 路线，直接用 composition + DirectComposition
    //   （Magpie 的窗口就是 LAYERED|NOREDIRECTIONBITMAP + composition 交换链）
    const bool force_comp = mgpu::env_flag_value(std::getenv("MGPU_V3_COMPOSITION"), false);
    if (factory != nullptr && !force_comp) {
        struct Combo { DXGI_FORMAT f; DXGI_SWAP_EFFECT e; const char* n; };
        const Combo combos[] = {
            { DXGI_FORMAT_R10G10B10A2_UNORM, DXGI_SWAP_EFFECT_FLIP_DISCARD,    "10bit FLIP_DISCARD" },
            { DXGI_FORMAT_R10G10B10A2_UNORM, DXGI_SWAP_EFFECT_FLIP_SEQUENTIAL, "10bit FLIP_SEQ" },
            { DXGI_FORMAT_R8G8B8A8_UNORM,    DXGI_SWAP_EFFECT_FLIP_DISCARD,    "8bit FLIP_DISCARD" },
        };
        for (const Combo& cm : combos) {
            DXGI_SWAP_CHAIN_DESC1 d = scd;
            d.Format = cm.f; d.SwapEffect = cm.e;
            ComPtr<IDXGISwapChain1> tmp;
            const HRESULT h = factory->CreateSwapChainForHwnd(c.q_pres.Get(), c.win, &d,
                                                              nullptr, nullptr, &tmp);
            std::printf("[v3] CreateSwapChainForHwnd %-18s hr=0x%08lX\n", cm.n,
                        static_cast<unsigned long>(h));
            if (SUCCEEDED(h)) { app_swap = tmp; c.sc_from = 1; c.sc_how = "hwnd"; break; }
        }
    }
    // ② composition + DirectComposition（Magpie 的窗口形态；强制时也走这条）
    if (factory != nullptr && !app_swap) {
            DXGI_SWAP_CHAIN_DESC1 d = scd;
            d.AlphaMode = DXGI_ALPHA_MODE_PREMULTIPLIED;
            ComPtr<IDXGISwapChain1> tmp;
            const HRESULT h = factory->CreateSwapChainForComposition(c.q_pres.Get(), &d,
                                                                     nullptr, &tmp);
            std::printf("[v3] CreateSwapChainForComposition hr=0x%08lX\n",
                        static_cast<unsigned long>(h));
            if (SUCCEEDED(h)) {
                // ★ 必须用 **D3D11** 的 IDXGIDevice：DComposition 是 D3D11 合成器，
                //   传 D3D12 设备会返回 0x80004002 (E_NOINTERFACE) —— 75 那轮就是这个错。
                //   lock_frame 也是 g_d3d11.As(&d11_dxgi)。
                ComPtr<IDXGIDevice> dxdev;
                HRESULT hc = (c.d11 != nullptr) ? c.d11.As(&dxdev) : E_NOINTERFACE;
                if (FAILED(hc)) { hc = c.dev.As(&dxdev); }   // 兜底：没有 D11 设备时才用 D12
                if (SUCCEEDED(hc)) { hc = DCompositionCreateDevice(dxdev.Get(), IID_PPV_ARGS(&c.dcomp)); }
                if (SUCCEEDED(hc)) { hc = c.dcomp->CreateTargetForHwnd(c.win, TRUE, &c.dcomp_target); }
                if (SUCCEEDED(hc)) { hc = c.dcomp->CreateVisual(&c.dcomp_visual); }
                if (SUCCEEDED(hc)) { hc = c.dcomp_visual->SetContent(tmp.Get()); }
                if (SUCCEEDED(hc)) { hc = c.dcomp_target->SetRoot(c.dcomp_visual.Get()); }
                if (SUCCEEDED(hc)) { hc = c.dcomp->Commit(); }
                std::printf("[v3] DirectComposition attach hr=0x%08lX\n",
                            static_cast<unsigned long>(hc));
                if (SUCCEEDED(hc)) { app_swap = tmp; c.sc_from = 2; c.sc_how = "composition"; }
            }
        }
    // 强制 composition 但失败：窗口还带着 LAYERED|NOREDIRECTIONBITMAP，
    // XeFG 的 desc 路线在 layered 窗口上建不出链 -> 先把样式还原，否则整屏空白。
    if (force_comp && !app_swap) {
        SetWindowLongPtrW(c.win, GWL_EXSTYLE,
                          WS_EX_TOPMOST | WS_EX_TRANSPARENT | WS_EX_NOACTIVATE);
        SetWindowLongPtrW(c.win, GWL_STYLE, WS_POPUP);
        std::printf("[v3] composition failed -> window style restored for desc fallback\n");
        std::fflush(stdout);
    }
    // ★ §27.5.8 独占全屏：**在 fg.init 之前**、在**我们自己的**交换链上切。
    //   68 那次失败是因为在 XeFG 的代理链上、且 init 之后才切（库内部资源失效）。
    //   现在链归我们，XeFG 拿到的就是"已是独占全屏"的链 —— AMD FreeSync 在独占全屏下
    //   必定生效（这也是唯一能排除 DWM 合成的方式）。
    //   代价：输入会全部进我们窗口（需要转发）；此开关只用于验证 present/VRR。
    if (mgpu::env_flag_value(std::getenv("MGPU_V3_EXCL_FS"), false) && app_swap) {
        ComPtr<IDXGIOutput> fout;
        if (pick != nullptr) { (void)pick->EnumOutputs(0, &fout); }
        const HRESULT fs = app_swap->SetFullscreenState(TRUE, fout.Get());
        BOOL now = FALSE;
        (void)app_swap->GetFullscreenState(&now, nullptr);
        std::printf("[v3] SetFullscreenState(TRUE) on our swapchain hr=0x%08lX now=%d\n",
                    static_cast<unsigned long>(fs), now ? 1 : 0);
        std::fflush(stdout);
    }
    std::fflush(stdout);
    {
        XessFgInitDesc fd;
        fd.device = c.dev.Get();
        fd.command_queue = c.q_pres.Get();
        fd.max_interpolated = 0xFFFFFFFFu;   // USE_MAX_SUPPORTED
        if (app_swap) {
            // 所有权转移给 XeFG（库会持有并在退出时释放）
            fd.application_swapchain = app_swap.Detach();
            fd.swapchain_desc = nullptr;
        } else {
            fd.hwnd = c.win;
            fd.factory = factory.Get();
            fd.swapchain_desc = &scd;        // 回退：XeFG 代建
            c.sc_from = 0; c.sc_how = "desc";
        }
        if (!c.fg.init(fd)) { std::printf("[v3] fg.init failed\n"); return 4; }
        c.fg.set_allow_tearing(want_tearing);
        std::printf("[v3] swapchain=%s sync=%u tearing=%d buffers=%u\n",
                    c.sc_how, c.pres_sync.load(), want_tearing ? 1 : 0,
                    static_cast<unsigned>(scd.BufferCount));
        std::fflush(stdout);
    }
    // P29：批内节奏接管 gating（§12.5 / B2）。takeover 需 pres_sync==0 且 WGC 独立 lane。
    if (c.pacing_mode > 0) {
        const bool want_takeover = (c.pacing_mode >= 2) && (c.pres_sync.load() == 0u) && c.wgc_lane;
        if (c.pacing_mode >= 2 && !c.wgc_lane) {
            std::printf("[v3] P29: takeover 需 MGPU_XEFG_WGC_LANE=1（防饿死 WGC）-> 降级 observe\n");
            std::fflush(stdout);
        }
        // interp 传 2 只用于"装三个 hook"；运行时 TryPace 按 burst 实际 count 再判 3x/4x。
        c.pacing_live = c.fg.enable_pacing(!want_takeover, 2u);
        if (c.pacing_live) {
            std::printf("[v3] P29: pacing live mode=%u (takeover=%d pres_sync=%u lane=%d)\n",
                        c.fg.pacing_mode(), want_takeover ? 1 : 0, c.pres_sync.load(), c.wgc_lane ? 1 : 0);
            std::fflush(stdout);
        }
    }

    {
        IDXGISwapChain* proxy = c.fg.proxy_swapchain();
        if (proxy == nullptr) { std::printf("[v3] no proxy swapchain\n"); return 4; }
        ComPtr<IDXGISwapChain1> s1;
        if (FAILED(proxy->QueryInterface(IID_PPV_ARGS(&s1)))) {
            std::printf("[v3] proxy QI failed\n"); return 4;
        }
        c.swap = s1;
        c.swap.As(&c.swap3);
        // ★ §26.25 **独占全屏已判定不可用，不再执行**（保留开关只为打印原因）。
        //   实测（68 那轮）：SetFullscreenState(TRUE) 返回 0，但随后每次 Present 都是
        //   0x887A0001 = DXGI_ERROR_INVALID_CALL -> ps=0 全黑（"consumer 无法启动"）。
        //   原因：XeFG 的代理交换链在切换全屏后会重建后缓冲/格式，库内部缓存的
        //   视图与资源失效。要重启库（重建 exchange chain）才可能恢复，不值得。
        if (mgpu::env_flag_value(std::getenv("MGPU_V2_EXCL_FS"), false)) {
            std::printf("[v3] MGPU_V2_EXCL_FS ignored: XeFG proxy swapchain rejects exclusive"
                        " fullscreen (Present -> 0x887A0001). Use 67_v2_k4_30fps instead.\n");
            std::fflush(stdout);
        }
    }
    // 交换链建好后才可以显示窗口（topmost/已映射会让 CreateSwapChainForHwnd E_ACCESSDENIED）
    // ★ 颜色空间必须显式声明（v1 有这行，我漏了 = 本轮"发灰"的根因）：
    //   PQ(1) 数据 + 链默认 sRGB 色彩空间 -> 被当 sRGB 显示 = 发灰；
    //   mode0 直通 + sRGB 链 -> 过饱和；mode2 + sRGB 链 -> "看着对但非 HDR"。
    if (c.swap3 != nullptr) {
        const DXGI_COLOR_SPACE_TYPE cs = (c.colour_mode_force == 1u)
            ? DXGI_COLOR_SPACE_RGB_FULL_G2084_NONE_P2020
            : DXGI_COLOR_SPACE_RGB_FULL_G22_NONE_P709;
        if (SUCCEEDED(c.swap3->SetColorSpace1(cs))) {
            std::printf("[v3] swapchain colour space = %s\n",
                        (c.colour_mode_force == 1u) ? "RGB_FULL_G2084_NONE_P2020 (HDR10)"
                                                    : "RGB_FULL_G22_NONE_P709 (SDR)");
        } else {
            std::printf("[v3] SetColorSpace1 FAILED (keep default)\n");
        }
        std::fflush(stdout);
    }
    // v1 的 plan.style = WS_POPUP：叠窗必须无标题栏/无边框，客户区才等于 W x H
    //
    // ★ §26.24 为了 VRR（G-Sync/FreeSync）需要让 DWM 走 **independent flip**：
    //   DWM 只在"这个窗口覆盖整个输出、且上面没有任何别的可见窗口"时才直翻。
    //   所以：
    //     · MGPU_V2_WIN_FULL=1：窗口铺满**整块显示器**（不是游戏客户区），并去掉
    //       WS_EX_TOOLWINDOW（tool window 不容易被当成 fullscreen 窗口）；
    //     · OSD 必须关（layered 窗口压在上面会直接毁掉直翻/VRR）→ 见 MGPU_NO_OSD。
    //     · 呈现必须 Present(1,0)（MGPU_V2_SYNC=1）且不开 tearing。
    // §27.5.2：VRR 需要窗口覆盖整块显示器且不带 TOOLWINDOW -> v3 默认开启
    const bool win_full = mgpu::env_flag_value(std::getenv("MGPU_V3_WIN_FULL"), true);
    c.win_full = win_full;
    // §27.5.4 前台模式：让**我们的窗口**成为前台窗口（DWM 直翻/MPO/VRR 的前提）。
    //   鼠标靠 WS_EX_TRANSPARENT 穿透到游戏；键盘焦点用 AttachThreadInput+SetFocus 交给游戏。
    const bool fg_mode = mgpu::env_flag_value(std::getenv("MGPU_V3_FOREGROUND"), false);
    c.fg_mode = fg_mode;
    g_game_hwnd = game;
    SetWindowLongPtrW(c.win, GWL_STYLE, WS_POPUP);
    SetWindowLongPtrW(c.win, GWL_EXSTYLE,
                      // §27.5.5 composition 路线必须用 LAYERED|NOREDIRECTIONBITMAP（Magpie 的窗口）：
                      //   DComp 内容 + 无重定向位图；hwnd 路线不能用 LAYERED（flip 链会 E_INVALIDARG）。
                      (mgpu::env_flag_value(std::getenv("MGPU_V3_COMPOSITION"), false)
                           ? (WS_EX_TOPMOST | WS_EX_TRANSPARENT | WS_EX_NOACTIVATE |
                              WS_EX_LAYERED | WS_EX_NOREDIRECTIONBITMAP)
                       : win_full ? (WS_EX_TOPMOST | WS_EX_TRANSPARENT | (fg_mode ? 0 : WS_EX_NOACTIVATE))
                                 : (WS_EX_TOPMOST | WS_EX_TOOLWINDOW | WS_EX_NOACTIVATE |
                                    WS_EX_TRANSPARENT)));
    // 叠窗**贴着游戏客户区**（原来硬编码 0,0，多屏/窗口化时会错位），并在显示后把焦点还给游戏：
    // 这是“能正常操作游戏”的关键（叠窗不能抢前台）。
    POINT gorg{ 0, 0 };
    RECT  full_rc{ 0, 0, static_cast<LONG>(W), static_cast<LONG>(H) };
    if (win_full) {
        MONITORINFO mi{};
        mi.cbSize = sizeof(mi);
        HWND mon_src = (game != nullptr) ? game : c.win;
        if (GetMonitorInfoW(MonitorFromWindow(mon_src, MONITOR_DEFAULTTONEAREST), &mi)) {
            full_rc = mi.rcMonitor;
            gorg.x = mi.rcMonitor.left;
            gorg.y = mi.rcMonitor.top;
        }
        std::printf("[v3] window covers monitor %ldx%ld at (%ld,%ld)\n",
                    static_cast<long>(full_rc.right - full_rc.left),
                    static_cast<long>(full_rc.bottom - full_rc.top),
                    static_cast<long>(gorg.x), static_cast<long>(gorg.y));
        std::fflush(stdout);
    }
    if (game != nullptr) { (void)ClientToScreen(game, &gorg); }
    SetWindowPos(c.win, HWND_TOPMOST, full_rc.left, full_rc.top,
                 static_cast<int>(full_rc.right - full_rc.left),
                 static_cast<int>(full_rc.bottom - full_rc.top),
                 SWP_FRAMECHANGED | SWP_NOACTIVATE | SWP_SHOWWINDOW);
    ShowWindow(c.win, SW_SHOWNOACTIVATE);
    if (fg_mode) {
        // §27.5.4 抢前台（VRR 前提），但把**键盘焦点**留给游戏。
        //
        // 第一次实测失败（74 那轮）：`foreground` 仍是游戏、`focus=0`，而且
        // `SetActiveWindow(我们的窗)` 把游戏的激活状态抢走了 -> 游戏认为自己失活 ->
        // **输入无响应**。原因：Windows 的前台锁不允许后台进程直接 SetForegroundWindow。
        //
        // 正确写法（经典绕过前台锁）：**先把自己附加到"当前前台窗口"的输入队列**，
        // 再 SetForegroundWindow，最后分离；并且**不要**对游戏调用 SetActiveWindow。
        auto steal_fg = [&]() {
            const HWND fg = GetForegroundWindow();
            const DWORD fg_tid = (fg != nullptr) ? GetWindowThreadProcessId(fg, nullptr) : 0u;
            const DWORD my_tid = GetCurrentThreadId();
            (void)AllowSetForegroundWindow(ASFW_ANY);
            if (fg_tid != 0u && fg_tid != my_tid) {
                (void)AttachThreadInput(my_tid, fg_tid, TRUE);
            }
            (void)BringWindowToTop(c.win);
            (void)SetForegroundWindow(c.win);
            if (fg_tid != 0u && fg_tid != my_tid) {
                (void)AttachThreadInput(my_tid, fg_tid, FALSE);
            }
        };
        steal_fg();
        // 键盘焦点：先给我们的窗口（它现在是前台），再**立刻**交给游戏。
        //   SetFocus 只能对"同输入队列"的窗口生效，所以临时附加到游戏线程。
        {
            const DWORD my_tid = GetCurrentThreadId();
            const DWORD gtid = (game != nullptr) ? GetWindowThreadProcessId(game, nullptr) : 0u;
            if (gtid != 0u && gtid != my_tid) { (void)AttachThreadInput(my_tid, gtid, TRUE); }
            if (game != nullptr) { (void)SetFocus(game); }
            if (gtid != 0u && gtid != my_tid) { (void)AttachThreadInput(my_tid, gtid, FALSE); }
        }
        std::printf("[v3] foreground mode: our=%p foreground=%p game=%p focus=%p active=%p\n",
                    static_cast<void*>(c.win), static_cast<void*>(GetForegroundWindow()),
                    static_cast<void*>(game), static_cast<void*>(GetFocus()),
                    static_cast<void*>(GetActiveWindow()));
        std::fflush(stdout);
    } else if (game != nullptr) { (void)SetForegroundWindow(game); }
    // OSD（可 MGPU_NO_OSD=1 关）
    // §27.5.2：默认**不建** layered OSD 窗口（它会毁掉 DWM 直翻/MPO -> VRR 失效）。
    //   调试时 MGPU_V3_OSD=1 打开（那时 VRR 不保证）。
    c.osd_on = mgpu::env_flag_value(std::getenv("MGPU_V3_OSD"), false);
    if (c.osd_on) {
        c.osd = create_osd_window();
        c.dpi = static_cast<int>(GetDpiForWindow(c.win));
        const int pad = MulDiv(8, c.dpi, 96);
        c.osd_x = gorg.x + pad;
        c.osd_y = gorg.y + pad;
        std::printf("[v3] osd %s (game client at %d,%d)\n",
                    (c.osd != nullptr) ? "on" : "create failed", gorg.x, gorg.y);
        std::fflush(stdout);
    }
    c.fg.set_enabled(true);
    c.fg.set_interp((c.k > 1u) ? (c.k - 1u) : 1u);
    std::printf("[v3] up: %ux%u sync=%u tearing=%d k=%u hz=%u credit=%d\n",
                W, H, c.pres_sync.load(), want_tearing ? 1 : 0, c.k, c.hz, c.credit_on ? 1 : 0);
    std::fflush(stdout);

    // ---- credit（与 v1 同一协议：df_presented_seq + kDfAckEvent）----
    if (c.credit_on) {
        HANDLE sm = OpenFileMappingW(FILE_MAP_ALL_ACCESS, FALSE, mgpu::kDfSyncName);
        if (sm == nullptr) {
            sm = CreateFileMappingW(INVALID_HANDLE_VALUE, nullptr, PAGE_READWRITE, 0,
                                    mgpu::kDfSyncBytes, mgpu::kDfSyncName);
        }
        if (sm != nullptr) {
            void* v = MapViewOfFile(sm, FILE_MAP_ALL_ACCESS, 0, 0, mgpu::kDfSyncBytes);
            if (v != nullptr) {
                c.sync = static_cast<mgpu::DfSync*>(v);
                const uint32_t want = mgpu::kDfSyncMagic ^ mgpu::kDfSyncVersion;
                if (c.sync->magic != mgpu::kDfSyncMagic || c.sync->version != mgpu::kDfSyncVersion ||
                    c.sync->flavor != want) {
                    std::printf("[v3] DfSync flavor mismatch -> credit off\n");
                    c.sync = nullptr;
                } else {
                    c.sync->consumer_pid = GetCurrentProcessId();
                    c.sync->df_credit_flags = mgpu::kDfCreditPresented;
                    std::printf("[v3] credit on (df_presented_seq owned by v2)\n");
                }
            }
        }
        std::fflush(stdout);
    }

    // ---- 接管 pace（v1 是 pace 的所有者；v2 漏了这一步 = 生产者不被限帧）----
    // 实测症状：生产者自由跑到 65~67/s、D 抖动；k=3 时输入/输出节拍错配 -> present 300ms。
    if (c.sync != nullptr && !c.k_auto) {
        LARGE_INTEGER fq{}, qp{};
        QueryPerformanceFrequency(&fq); QueryPerformanceCounter(&qp);
        const uint64_t period = (c.hz != 0u && fq.QuadPart > 0)
            ? static_cast<uint64_t>(fq.QuadPart) / static_cast<uint64_t>(c.hz) : 0ull;
        mgpu::fg::publish_pace(*c.sync, mgpu::kDfStateRun, c.k, c.hz, period,
                               static_cast<uint64_t>(qp.QuadPart));
        std::printf("[v3] pace published (fixed k) k=%u hz=%u period_qpc=%llu\n",
                    c.k, c.hz, static_cast<unsigned long long>(period));
        std::fflush(stdout);
    }

    // ---- 双线程 ----
    // ★ §27 v3：**只有一个帧线程**（main 只做消息泵 / 指标 / OSD）
    // P29-G0：WGC 抓取独立 lane（§29 B3）——与 present 线程并行，present 阻塞不再饿死 WGC。
    if (c.wgc_lane) {
        c.lane_c = std::thread(thread_capture_lane, std::ref(c));
        std::printf("[v3] WGC capture lane thread started (P29-G0)\n");
        std::fflush(stdout);
    }
    std::thread tb(thread_present, std::ref(c));

    // ---- [v2] 每秒指标（§26.10）----
    // §27.5.6 VRR 判定探针所用的 DXGI 输出（= 显示器所在的那个 output）
    ComPtr<IDXGIOutput> vrr_out;
    if (pick != nullptr) { (void)pick->EnumOutputs(0, &vrr_out); }
    uint32_t p_acq = 0, p_pres = 0, p_pushe = 0, p_drop = 0, p_ack_to = 0, p_skip = 0, p_idle = 0;
    uint64_t p_pub = 0;

    double last_D = 0.0;
    while (!c.quit.load(std::memory_order_relaxed)) {
        MSG m{};
        while (PeekMessageW(&m, nullptr, 0, 0, PM_REMOVE)) {
            if (m.message == WM_QUIT) { c.quit.store(true); }
            TranslateMessage(&m); DispatchMessageW(&m);
        }
        // ---- v1 的 maintain_overlay 等价物：每秒把叠窗重新压到最前 -------------
        // 游戏（无边框全屏）会自己抢 topmost / 重建窗口，把叠窗压到下面；
        // 那样屏上看到的就是**游戏自己的画面**（OSD 因为独立 topmost 仍在上面）。
        if (c.win != nullptr && IsWindow(c.win) != FALSE) {
            // §26.24：win_full 时**不能**把 TOOLWINDOW 贴回去（tool window 拿不到 VRR/直翻）
            const LONG_PTR want = WS_EX_TOPMOST | WS_EX_TRANSPARENT |
                                  (c.fg_mode ? 0 : WS_EX_NOACTIVATE) |
                                  (c.win_full ? 0 : WS_EX_TOOLWINDOW);
            const LONG_PTR have = GetWindowLongPtrW(c.win, GWL_EXSTYLE);
            if ((have & want) != want) {
                SetWindowLongPtrW(c.win, GWL_EXSTYLE, (have & ~want) | want);
                SetWindowLongPtrW(c.win, GWL_STYLE, WS_POPUP);
                static int sn = 0;
                if (++sn <= 5) {
                    std::printf("[v3] overlay style re-applied (ex was 0x%08lX)\n",
                                static_cast<unsigned long>(have));
                    std::fflush(stdout);
                }
            }
            SetWindowPos(c.win, HWND_TOPMOST, 0, 0, 0, 0,
                         SWP_NOMOVE | SWP_NOSIZE | SWP_NOACTIVATE);
            // §27.5.4 前台模式：每秒确认"前台仍是我们"，并把键盘焦点仍留给游戏。
            //   游戏会自己抢前台（它会 SetForegroundWindow），抢回去就丢直翻/VRR。
            if (c.fg_mode) {
                const HWND fgh = GetForegroundWindow();
                if (fgh != c.win) {
                    // 与启动时同一套绕过前台锁的写法：附加到**当前前台**线程
                    const DWORD fg_tid = (fgh != nullptr)
                                             ? GetWindowThreadProcessId(fgh, nullptr) : 0u;
                    const DWORD my_tid = GetCurrentThreadId();
                    (void)AllowSetForegroundWindow(ASFW_ANY);
                    if (fg_tid != 0u && fg_tid != my_tid) {
                        (void)AttachThreadInput(my_tid, fg_tid, TRUE);
                    }
                    (void)BringWindowToTop(c.win);
                    (void)SetForegroundWindow(c.win);
                    if (fg_tid != 0u && fg_tid != my_tid) {
                        (void)AttachThreadInput(my_tid, fg_tid, FALSE);
                    }
                }
                // 键盘焦点永远给游戏（临时附加到游戏线程才能 SetFocus）
                if (game != nullptr && GetFocus() != game) {
                    const DWORD my_tid = GetCurrentThreadId();
                    const DWORD gtid = GetWindowThreadProcessId(game, nullptr);
                    if (gtid != 0u && gtid != my_tid) {
                        (void)AttachThreadInput(my_tid, gtid, TRUE);
                    }
                    (void)SetFocus(game);
                    if (gtid != 0u && gtid != my_tid) {
                        (void)AttachThreadInput(my_tid, gtid, FALSE);
                    }
                }
            }
            if (c.osd != nullptr && IsWindow(c.osd) != FALSE) {
                SetWindowPos(c.osd, HWND_TOPMOST, 0, 0, 0, 0,
                             SWP_NOMOVE | SWP_NOSIZE | SWP_NOACTIVATE);
            }
        }
        if (IsWindow(game) == FALSE) {
            std::printf("[v3] game window gone -> exit\n");
            std::fflush(stdout);
            c.quit.store(true);
            break;
        }
        // ★ 用“泵消息的等待”代替 Sleep(1000)：
        //   每秒只泵一次消息会让窗口被系统判成“无响应”，从而套上“转圈/loading”游标，
        //   并可能被 DWM 当作挂起窗口处理（可能扰动呈现）。这里 10ms 泵一次，
        //   期间顺便维持叠窗置顶（每 100ms 一次，廉价）。
        {
            const double tw0 = now_ms();
            int tick_n = 0;
            while (!c.quit.load(std::memory_order_relaxed) && (now_ms() - tw0) < 1000.0) {
                MSG wm{};
                while (PeekMessageW(&wm, nullptr, 0, 0, PM_REMOVE)) {
                    if (wm.message == WM_QUIT) { c.quit.store(true); }
                    TranslateMessage(&wm); DispatchMessageW(&wm);
                }
                // 置顶维持仍保持 **1 次/秒**（tick 10ms * 100）；太频繁会让 DWM 反复合成
                if ((++tick_n % 100) == 0 && c.win != nullptr && IsWindow(c.win) != FALSE) {
                    SetWindowPos(c.win, HWND_TOPMOST, 0, 0, 0, 0,
                                 SWP_NOMOVE | SWP_NOSIZE | SWP_NOACTIVATE);
                }
                Sleep(10);
            }
        }
        if (c.quit.load()) { break; }
        const uint32_t acq = c.acq.load(), pres = c.pres.load();
        const uint64_t pub_n = c.ring.published();
        const uint32_t a_d = acq - p_acq, p_d = pres - p_pres;
        const uint64_t pub_d = pub_n - p_pub;
        const uint32_t push_d = c.pushe.load() - p_pushe, drop_d = c.dropped.load() - p_drop;
        const uint32_t tmo_d = c.ack_to.load() - p_ack_to;
        const uint32_t skip_d = c.pres_skip.load() - p_skip;
        const uint32_t idle_d = c.idle.load() - p_idle;
        p_acq = acq; p_pres = pres; p_pub = pub_n; p_pushe = c.pushe.load();
        p_drop = c.dropped.load(); p_ack_to = c.ack_to.load(); p_skip = c.pres_skip.load();
        p_idle = c.idle.load();
        const double pres_avg = (p_d != 0u)
            ? static_cast<double>(c.present_us_sum.exchange(0)) / (static_cast<double>(p_d) * 1000.0)
            : 0.0;
        const double pres_max = static_cast<double>(c.present_us_max.exchange(0)) / 1000.0;
        // ★ §27.5.6 **VRR 判定探针**：DWM 当前的刷新周期（QPC 单位 -> ms）。
        //   VRR 生效：它跟着我们的输出速率走（例如 111Hz -> ~9.0ms，且逐秒变化）；
        //   固定刷新：恒为 1000/120 = 8.33ms。（Magpie 也是用 DWM 的 vblank 当唯一可信源）
        // ★ §27.5.6 **VRR 判定探针**：连续两次 WaitForVBlank 的间隔 = 显示器**当前真实**
        //   的 vblank 周期。
        //     VRR 生效 -> 跟着我们的输出速率走（111Hz 时 ~9.0ms，且逐秒变化）
        //     固定刷新 -> 恒为 1000/120 = 8.33ms
        //   这比任何"看起来是否平滑"的猜测都硬。
        double dwm_vb_ms = 0.0;
        if (vrr_out != nullptr) {
            LARGE_INTEGER qf{}, t0{}, t1{};
            QueryPerformanceFrequency(&qf);
            const HRESULT w0 = vrr_out->WaitForVBlank();
            QueryPerformanceCounter(&t0);
            const HRESULT w1 = vrr_out->WaitForVBlank();
            QueryPerformanceCounter(&t1);
            if (SUCCEEDED(w0) && SUCCEEDED(w1) && qf.QuadPart > 0 &&
                t1.QuadPart > t0.QuadPart) {
                dwm_vb_ms = 1000.0 * static_cast<double>(t1.QuadPart - t0.QuadPart) /
                            static_cast<double>(qf.QuadPart);
            }
            // WaitForVBlank 在本机**立即返回**（实测 0.08~0.43ms，本应是 ~8.33ms）：
            //   说明这个 output 的 vblank 不可观测（DWM 合成下 / 输出不在本设备上）。
            //   <1ms 一律当作"不可测"，打印 0.00，避免误读成"刷新率 1000Hz"。
            if (dwm_vb_ms < 1.0) { dwm_vb_ms = 0.0; }
        }
        const double prep_avg = (a_d != 0u)
            ? static_cast<double>(c.prep_wait_us_sum.exchange(0)) / static_cast<double>(a_d)
            : 0.0;
        const double prep_max = static_cast<double>(c.prep_wait_us_max.exchange(0));
        // §27.6 prep 三段 GPU 耗时（每秒平均，µs）
        const uint32_t ptn = c.pt_n.exchange(0);
        const double pcv = (ptn != 0u) ? (static_cast<double>(c.pcv_sum.exchange(0)) / ptn) : 0.0;
        const double pmv = (ptn != 0u) ? (static_cast<double>(c.pmv_sum.exchange(0)) / ptn) : 0.0;
        const double pdp = (ptn != 0u) ? (static_cast<double>(c.pdp_sum.exchange(0)) / ptn) : 0.0;
        last_D = static_cast<double>(c.last_D_us.load()) / 1000.0;
        // ---- 平滑度快照（目标间隔 = 1e3/(hz*k)）----
        mgpu::runtime::SmoothStats::Snap sm{};
        {
            // 参照间隔传 0：让统计自参照窗口内的 p50。
            // 原因：fg.present() 是**每输入帧**调一次（~27ms），而 1e3/(hz*k)=2.78ms 是
            // 输出帧间隔，用它当目标会让 hit 恒等于 n（第一版的真实 bug）。
            std::lock_guard<std::mutex> g(c.smt_mu);
            sm = c.smt.take(0.0);
        }
        if (sm.n >= 2u) {
            std::printf("[v3] smt n=%u p50=%.2f p99=%.2f max=%.2f jit=%.2f cv=%.3f hit=%u"
                        " sc=%.2f ref=%.2f\n",
                        sm.n, sm.p50, sm.p99, sm.max, sm.jitter, sm.cv, sm.hit, sm.score, sm.ref);
        }
        if (c.jf != nullptr) {
            // JSONL：raw string 免转义（§26.19）
            std::fprintf(c.jf, R"({"epoch":%lld,"ts":%.0f,"k":%u,"st":%u,"acq":%u,"pub":%llu,"ps":%u,)"
                               R"("pres_avg":%.2f,"pres_max":%.2f,"prep_avg":%.0f,"prep_max":%.0f,)"
                               R"("ring":%u,"jmp":%llu,"drop":%u,"skip":%u,"idle":%u,"prepto":%u,)"
                               R"("stall":%u,"D":%.2f,"smt_n":%u,"p50":%.2f,"p99":%.2f,"smax":%.2f,)"
                               R"("jit":%.3f,"cv":%.4f,"hit":%u,"sc":%.3f,"credit":%d,)"
                               R"("rt":%.2f,"med":%.2f})" "\n",
                         static_cast<long long>(std::time(nullptr)), now_ms(), c.k_live.load(),
                         c.ctl_state.load(), a_d, static_cast<unsigned long long>(pub_d), p_d,
                         pres_avg, pres_max, prep_avg, prep_max, c.ringq.size(),
                         static_cast<unsigned long long>(c.ring.jumped()), drop_d, skip_d, idle_d,
                         tmo_d,
                         (c.sync != nullptr) ? static_cast<unsigned>(c.sync->df_credit_stall) : 0u,
                         last_D, sm.n, sm.p50, sm.p99, sm.max, sm.jitter, sm.cv, sm.hit, sm.score,
                         c.credit_on ? 1 : 0,
                         c.rt_feed_x100.load() / 100.0, c.rt_med_x100.load() / 100.0);
            std::fflush(c.jf);
        }
        const mgpu::fg::FgPresentStatus fst = c.fg.last_status();
        std::printf("[v3] k=%u acq=%u pub=%u ps=%u ring=%u pool=%d/%d present=%.2fms pmax=%.2fms"
                    " prep=%.0fus pmax2=%.0fus pid=%u D=%.2f credit=%d stall=%u"
                    " push=%u drop=%u prepto=%u skip=%u idle=%u jmp=%llu bb=%u rt=%.2f med=%.2f n=%u dwmvb=%.2f"
                    " pcv=%.0f pmv=%.0f pdp=%.0f"
                    " frames=%u res=%d en=%u drt=%u dfb=%u\n",
                    c.k_live.load(), a_d, pub_d, p_d, c.ringq.size(),
                    (c.pool_busy[0].load() ? 0 : 1) + (c.pool_busy[1].load() ? 0 : 1) +
                        (c.pool_busy[2].load() ? 0 : 1) + (c.pool_busy[3].load() ? 0 : 1), 4,
                    pres_avg, pres_max, prep_avg, prep_max, c.pid.load(), last_D,
                    c.credit_on ? 1 : 0,
                    (c.sync != nullptr) ? static_cast<unsigned>(c.sync->df_credit_stall) : 0u,
                    push_d, drop_d, tmo_d, skip_d, idle_d,
                    static_cast<unsigned long long>(c.ring.jumped()), c.rb_mean,
                    c.rt_feed_x100.load() / 100.0, c.rt_med_x100.load() / 100.0,
                    c.cad_n_last.load(),                 // n=%u
                    dwm_vb_ms,                           // dwmvb=%.2f
                    pcv, pmv, pdp,                       // prep 三段（µs）
                    fst.frames_presented, static_cast<int>(fst.result),
                    (fst.enabled != 0u) ? 1u : 0u,
                    c.direct_used.exchange(0), c.direct_fallback.exchange(0));
        // P29-G0 诊断：独立 lane 模式的每秒实际 WGC 抓取帧数（用于 A/B：should ≈ 游戏/合成率）
        if (c.wgc_lane) {
            std::printf("[v3] wgc_lane=on drained=%u/s\n", c.wgc_lane_frames.exchange(0));
            std::fflush(stdout);
        }
        // P29（§12.6）：批内节奏统计 + 双卡安全治理器（每秒一拍）。
        //   observe 模式也给 interval p50/p95/p99 = 批内提交间隔（G1 的 A/B 基线）。
        if (c.pacing_live) {
            mgpu::runtime::PacingGovernor::Inputs gin{};
            gin.backlog = static_cast<uint32_t>(c.ringq.size());
            if (c.sync != nullptr && c.sync->df_presented_qpc != 0ull) {
                const uint64_t nowu = now_us();
                gin.ack_age_ms = (nowu > c.sync->df_presented_qpc)
                    ? static_cast<uint32_t>((nowu - c.sync->df_presented_qpc) / 1000ull) : 0u;
            }
            const XessFgBackend::PacingView pst = c.fg.pacing_stats();   // 取并清零本窗口
            gin.extra_wait_ns = pst.extra_wait_ns;
            const bool allow = c.pacer_gov.update(gin, /*requested=*/c.pacing_mode >= 2);
            c.fg.pacing_set_enabled(allow);
            std::printf("[v3] P29 mode=%u out=%llu sched=%llu ip50=%.2f ip95=%.2f ip99=%.2f"
                        " extra=%.2fms backlog=%u ack=%ums allow=%d\n",
                        c.fg.pacing_mode(),
                        static_cast<unsigned long long>(pst.outputs),
                        static_cast<unsigned long long>(pst.scheduler_calls),
                        pst.p50_ms, pst.p95_ms, pst.p99_ms,
                        pst.extra_wait_ns / 1e6, gin.backlog, gin.ack_age_ms, allow ? 1 : 0);
            std::fflush(stdout);
        }
        // ★ §26.22 安全阀诊断：Present 一旦阻塞（>5ms），B 会顶住 A 的池/环 -> credit 反压
        //   把游戏压慢 = 正反馈崩塌（实测 present 34ms、ps 30、jmp 37、stall 2）。
        // ★ §26.24 自动回退：sync=1 在没有 VRR 的机器上会每帧阻塞（实测 present 13~19ms、
        //   ring=2、pool=0/4、jmp 破千、最后游戏窗口消失）。连续 2 秒 >6ms 就切回 tearing。
        if (c.auto_fallback && c.pres_sync.load() != 0u) {
            if (pres_avg > 6.0) { ++c.pres_block_secs; } else { c.pres_block_secs = 0; }
            if (c.pres_block_secs >= 2u) {
                c.pres_sync.store(0u);
                // §27.5.3 回退到 sync=0；**不要再传 ALLOW_TEARING**（v3 的交换链默认没带
                //   那个 flag，传了就是 E_INVALIDARG/INVALID_CALL -> 全黑）。
                c.fg.set_allow_tearing(false);
                std::printf("[v3] AUTO-FALLBACK: Present 连续 %us 阻塞(%.1fms) -> sync=1 无 VRR，"
                            "切回 Present(0, 0)  [MGPU_V2_NO_AUTOFALLBACK=1 可关]\n",
                            c.pres_block_secs, pres_avg);
                std::fflush(stdout);
                c.pres_block_secs = 0;
            }
        }
        if (pres_avg > 5.0) {
            const auto noww = static_cast<uint64_t>(now_ms());
            static uint64_t last_warn = 0ull;
            if (noww - last_warn >= 5000ull) {
                last_warn = noww;
                std::printf("[v3] WARN present blocking %.1fms (pmax=%.1fms) -> A/B 被钉住；"
                            "可试 MGPU_V2_CADENCE=0 / MGPU_V2_TEARING=1 / MGPU_V2_LATENCY=0\n",
                            pres_avg, pres_max);
                std::fflush(stdout);
            }
        }
        const uint32_t fst_osd = c.fg.last_status().frames_presented;
        if (c.osd != nullptr) {
            const uint32_t kk = c.k_live.load();
            const uint32_t st = c.ctl_state.load();
            const wchar_t* sname = !c.k_auto ? L"FIX"
                : ((st == 0u) ? L"RUN" : ((st == 1u) ? L"MEAS" : L"1X"));
            wchar_t wline[192]{};
            swprintf(wline, 192, L"mgpu v2  k=%u %s  ps=%u out=%u  fr=%u  D=%.1fms  present=%.1fms  ring=%u",
                     kk, sname, p_d, p_d * (kk != 0u ? kk : 1u), fst_osd, last_D, pres_avg,
                     c.ringq.size());
            mgpu::fg::osd_panel_render(c.osd, wline, static_cast<int>(wcslen(wline)),
                                       c.osd_x, c.osd_y, c.dpi);
        }
        std::fflush(stdout);
    }

    // ---- 收尾（必须让生产者立即 free-run，否则游戏会被钉住）----
    // §26.24：如果用过独占全屏，退出前必须退出，否则桌面可能停在黑屏/花屏。
    if (c.swap != nullptr) {
        (void)c.swap->SetFullscreenState(FALSE, nullptr);
        std::printf("[v3] SetFullscreenState(FALSE) on exit\n");
        std::fflush(stdout);
    }
    c.quit.store(true);
    if (c.jf != nullptr) { std::fclose(c.jf); c.jf = nullptr; }
    if (tb.joinable()) { tb.join(); }
    if (c.lane_c.joinable()) { c.lane_c.join(); }   // P29-G0：quit 已置位，lane 会自行退出
    if (c.credit_on && c.sync != nullptr) {
        c.sync->df_credit_flags = 0u;
        if (c.ev_ack != nullptr) { SetEvent(c.ev_ack); }
        std::printf("[v3] credit disabled on producer side\n");
    }
    c.fg.set_enabled(false);
    Sleep(100);
    c.fg.shutdown();
    if (ev_present != nullptr) { CloseHandle(ev_present); }
    std::printf("[v3] exited\n");
    std::fflush(stdout);
    return 0;
}

#endif  // _WIN32

