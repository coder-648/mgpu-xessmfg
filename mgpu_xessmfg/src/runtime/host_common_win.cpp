#include "mgpu/fg/fr_codec_bridge_win.h"
// ============================================================================
//  mgpu_xessmfg / runtime / host_common_win.cpp
//
//  跨段共享的"小机械"：
//    · 会话心跳（33：host_session_tick）
//    · 提交并等 GPU（submit_and_wait，只在初始化/退出用）
//    · barrier_to / drain_game / tag_* / decode_codec_slot
//    · 设备移除诊断（print_removed_reason + D3D12 消息）
//  这些函数**不拥有**任何一段的所有权（alloc/list 在 present、prep 在 pipeline）。
// ============================================================================
#include "mgpu/runtime/host_ctx.h"
#include <cstdlib>
#include <thread>

namespace mgpu::host {

// 33：会话驱动（每 100ms）：心跳 + 握手基线 + 连接状态机。
//   · **无论 phase 都先写 hb_consumer_ms**（GetTickCount64）——否则启动期生产者判消费端"不在"，
//     双方互等（消费者等生产者 fresh、生产者等消费者 hb）。
//   · ConsumerSession::step：Searching→Handshaking 时 send_baseline 落基线(cap/k_init/action/pace)+hs_req++；
//     ack 到达→ConnectedRun，置 sess_ready 才允许启动模式 FSM；生产者失联→回 Searching 并清 ready。
//   · 超时重发由 ConsumerSession 内部（kHandshakeTimeoutMs）处理，这里只负责"落基线"落盘动作。
// ★★ 2026-12-14（传输计划）：消费者选择"每条流用什么协议/参数"，握手时下发。
//   幂等：只在第一次发送；生产者应用到新布局后回 tp_plan_ack 时打一行日志。
void host_publish_plan(HostCtx& h) {
    if (h.sync == nullptr || h.tp_plan.magic != mgpu::fg::xm::kPlanMagic) { return; }
    // ★ 端到端对齐（消费者侧）：发布前做语义校验，并打印**规范化字符串**；
    //   生产者应用后会打印同一个 `PLAN=...`，两边机械 diff 即可证明协议一致。
    if (!h.tp_plan_logged) {
        const char* why = "ok";
        char pb[320];
        mgpu::fg::xm::plan_format(h.tp_plan, pb, sizeof(pb));
        if (!mgpu::fg::xm::plan_check(h.tp_plan, &why)) {
            std::printf("[host] PLAN INVALID: %s plan=%s\n", why, pb);
            std::fflush(stdout);
            return;
        }
        std::printf("[host] plan: %s\n", pb);
        std::fflush(stdout);
    }
    if (h.tp_plan_gen == 0ull) {
        h.tp_plan_gen = 1ull;
        h.sync->tp_plan_version = h.tp_plan.version;
        h.sync->tp_plan_count   = h.tp_plan.count;
        for (uint32_t i = 0; i < mgpu::fg::xm::kStreamCount; ++i) {
            h.sync->tp_s_proto[i] = h.tp_plan.s[i].protocol;
            h.sync->tp_s_impl[i]  = h.tp_plan.s[i].impl;
            h.sync->tp_s_w[i]     = h.tp_plan.s[i].width;
            h.sync->tp_s_h[i]     = h.tp_plan.s[i].height;
            h.sync->tp_s_pct[i]   = h.tp_plan.s[i].pct;
            h.sync->tp_s_slots[i] = h.tp_plan.s[i].slots;
            h.sync->tp_s_flags[i] = h.tp_plan.s[i].flags;
        }
        h.sync->tp_plan_crc   = h.tp_plan.crc;
        h.sync->tp_plan_state = mgpu::fg::xm::kTpStatePending;
        h.sync->tp_plan_gen   = 0u;
        MemoryBarrier();
        const uint64_t pid = static_cast<uint64_t>(GetCurrentProcessId());
        h.sync->tp_plan_req = (pid << 32) | h.tp_plan_gen;
        std::printf("[host] plan -> producer: mv(proto=%u impl=%u pct=%u slots=%u) "
                    "dp(proto=%u impl=%u) ui(proto=%u impl=%u)\n",
                    h.tp_plan.s[0].protocol, h.tp_plan.s[0].impl,
                    h.tp_plan.s[0].pct, h.tp_plan.s[0].slots,
                    h.tp_plan.s[1].protocol, h.tp_plan.s[1].impl,
                    h.tp_plan.s[2].protocol, h.tp_plan.s[2].impl);
        std::fflush(stdout);
    } else if (!h.tp_plan_logged && h.sync->tp_plan_ack == h.sync->tp_plan_req) {
        h.tp_plan_logged = true;
        char pb[320];
        mgpu::fg::xm::plan_format(h.tp_plan, pb, sizeof(pb));
        std::printf("[host] plan applied by producer: state=%u gen=%u PLAN=%s\n",
                    h.sync->tp_plan_state, h.sync->tp_plan_gen, pb);
        std::fflush(stdout);
    }
}

void host_session_tick(HostCtx& h) {
    if (h.sync == nullptr) { return; }
    const uint64_t sms = static_cast<uint64_t>(GetTickCount64());
    if (h.sess_ms != 0ull && sms - h.sess_ms < 100ull) { return; }
    h.sess_ms = sms;

    const uint32_t id = h.sess_member;
    const mgpu::fg::ConsumerPhase prev = h.sreg.phase(id);

    // 过渡可观测：settling(开始切换) —— 成员表内部 pending 变化时打一次。
    {
        static int s_prev_pending = -1;
        const int cp = static_cast<int>(h.sreg.pending(id));
        if (h.sreg.settling(id) && cp != s_prev_pending) {
            std::printf("[host] session: settling %s -> %s\n",
                        mgpu::fg::to_string(h.sreg.phase(id)), mgpu::fg::to_string(h.sreg.pending(id)));
        }
        s_prev_pending = cp;
    }

    // ★ 转正：SessionRegistry 成为真实驱动 —— 写 hb_consumer/cap/基线 pace/hs_req 到该 worker 通道。
    //   （退役了原来的单条 h.csess 直接驱动；成员表内部用逐级+settle+hold 的 ConsumerSession。）
    h.sreg.sweep(sms, /*publish=*/true);

    // ★★ 2026-12-14（传输计划）：消费者选择"每条流用什么协议/参数"，握手时下发。
    host_publish_plan(h);

    const mgpu::fg::ConsumerPhase cur = h.sreg.phase(id);
    h.sess_ready = h.sreg.connected(id);
    if (cur != prev) {
        if (cur == mgpu::fg::ConsumerPhase::Handshaking) {
            std::printf("[host] handshake: baseline k=1 cap=%u req=%u (registry-driven)\n",
                        h.sess_cap_hz, h.sync->hs_req);
        }
        std::printf("[host] session: %s -> %s%s\n",
                    mgpu::fg::to_string(prev), mgpu::fg::to_string(cur),
                    (cur == mgpu::fg::ConsumerPhase::ConnectedRun) ? " (ready; FSM start)" : "");
    }
}

// 提交一次并等 GPU（P0 只在建链后 / 退出前用）。
bool submit_and_wait(HostCtx& h) {
    h.list->Close();
    ID3D12CommandList* ls[1] = { h.list.Get() };
    h.queue->ExecuteCommandLists(1, ls);
    ++h.fval;
    if (FAILED(h.queue->Signal(h.fence.Get(), h.fval))) { return false; }
    if (h.ev == nullptr) { return false; }
    if (h.fence->GetCompletedValue() < h.fval) {
        h.fence->SetEventOnCompletion(h.fval, h.ev);
        return WaitForSingleObject(h.ev, 2000) == WAIT_OBJECT_0;
    }
    return true;
}

// ------------------------------------------------------- P1：抓取直通 ----
// 找游戏窗口（按进程 exe 名匹配；与 consumer_v3 的 find_game_window 同形）
bool exe_matches(DWORD pid, const wchar_t* exe) {
    HANDLE hp = OpenProcess(PROCESS_QUERY_LIMITED_INFORMATION, FALSE, pid);
    if (hp == nullptr) { return false; }
    wchar_t path[MAX_PATH]{};
    DWORD cap = MAX_PATH;
    const BOOL ok = QueryFullProcessImageNameW(hp, 0, path, &cap);
    CloseHandle(hp);
    if (!ok) { return false; }
    const wchar_t* base = wcsrchr(path, L'\\');
    return _wcsicmp(base ? base + 1 : path, exe) == 0;
}

struct FindCtx { const wchar_t* exe; HWND found; };
BOOL CALLBACK enum_game_cb(HWND hw, LPARAM lp) {
    auto* c = reinterpret_cast<FindCtx*>(lp);
    DWORD pid = 0;
    GetWindowThreadProcessId(hw, &pid);
    if (pid != 0u && IsWindowVisible(hw) && exe_matches(pid, c->exe)) {
        RECT r{};
        GetClientRect(hw, &r);
        if ((r.right - r.left) >= 320 && (r.bottom - r.top) >= 240) {
            c->found = hw;
            return FALSE;
        }
    }
    return TRUE;
}
HWND find_game_window(const wchar_t* exe) {
    FindCtx c{ exe, nullptr };
    EnumWindows(enum_game_cb, reinterpret_cast<LPARAM>(&c));
    return c.found;
}

// XeFG 要的 backbuffer tag（与 v3 逐行同形）。**必须**每帧打，否则 Present 返回
//   -14 INCORRECT_INPUT_RESOURCES（"Missing resource of type XEFG_RES_BACK_BUFFER"）。
bool tag_backbuffer_rect(mgpu::fg::XessFgBackend& fg, uint32_t pid, uint32_t w, uint32_t h) {
    xefg_swapchain_d3d12_resource_data_t d{};
    d.type         = XEFG_SWAPCHAIN_RES_BACKBUFFER;
    d.validity     = XEFG_SWAPCHAIN_RV_UNTIL_NEXT_PRESENT;
    d.resourceBase = xefg_swapchain_2d_t{ 0, 0 };
    d.resourceSize = xefg_swapchain_2d_t{ w, h };
    d.pResource    = nullptr;     // backbuffer 由库自己按 present_id 找，不传资源
    return fg.tag_resource(reinterpret_cast<ID3D12CommandList*>(1), pid, &d);
}

// XeFG 的 MV/Depth tag（resource 非空版）。必须传**真实的 command list**，
//   且资源在 tag 时处于 COMMON（incomingState 与 v3 一致）。
bool tag_res(mgpu::fg::XessFgBackend& fg, ID3D12CommandList* list, uint32_t pid,
             ID3D12Resource* res, xefg_swapchain_resource_type_t type) {
    if (res == nullptr) { return false; }
    const D3D12_RESOURCE_DESC desc = res->GetDesc();
    xefg_swapchain_d3d12_resource_data_t d{};
    d.type          = type;
    d.validity      = XEFG_SWAPCHAIN_RV_UNTIL_NEXT_PRESENT;
    d.resourceBase  = xefg_swapchain_2d_t{ 0, 0 };
    d.resourceSize  = xefg_swapchain_2d_t{ static_cast<uint32_t>(desc.Width),
                                          static_cast<uint32_t>(desc.Height) };
    d.pResource     = res;
    d.incomingState = D3D12_RESOURCE_STATE_COMMON;
    return fg.tag_resource(list, pid, &d);
}

// 抽干 WGC，把**最新**一帧拷进颜色桥。
//   ★ 必须**限次**（max_frames）：WGC 的池是生产者/消费者共用的，游戏持续出帧时
//     `while (next())` 可以永远不返回 -> 永远走不到 Present（实测就是只 copy 不呈现）。
//   每次最多取 max_frames（= 池深），拿不到就退出，剩下的下一轮再取。
//   返回 true = 本轮到过帧；false = 没有新帧（VRR 语义：不 present，面板保持上一帧）。
// 默认参数在头文件里（host_ctx.h）：这里**不能**再写 `= 4u`（C2572 重定义默认实参）。
bool drain_game(HostCtx& h, uint32_t max_frames) {
    bool any = false;
    mgpu::fg::FrameArrival fa{};
    // ★ 2026-12-12 性能：一次 `next_latest`（内部抽干帧池、**只拷最新一帧**）。
    //   原来是循环最多 4 次 `next()`，每次一整张 4K `CopyResource` —— `loop: dr`
    //   峰值 8~9ms 全在这里，而 k≥2 的批其实只要 1 帧颜色。
    //   `max_frames` 不再影响次数（保留签名兼容）；内部抽帧上限由 next_latest 自己控制。
    (void)max_frames;
    // ★★ 2026-12-13（**结构性验证**）：`MGPU_WGC_NOFAST=1` 时不"抽干取最新"，
    //   每批只取 1 帧 —— 相位漂移时不再丢中间帧。
    //   背景（§7.42）：`next_latest` 抽干会丢掉多出来的那帧 ⇒ drainfail 4.6/s、in 36.4 < pub 40。
    static const bool nofast = [] {
        const char* e = std::getenv("MGPU_WGC_NOFAST");
        return e != nullptr && e[0] == '1';
    }();
    // ★ NOFAST 也走 next_latest —— 不抽干由 next_latest 内部处理（保持延迟 marker，
    //   避免旧 emit 的同步 Map）。见 wgc_capture_win.cpp 的 lagmark 分支。
    (void)nofast;
    bool got1 = h.cap.next_latest(fa);
    // ★★ 2026-12-13（**drainfail 的最后一块**）：颜色帧到达与批节奏同频（k=3 时都是 25ms），
    //   相位抖动 1-2ms 就会让 next_latest 空手 ⇒ drainfail 2-3.5/s ⇒ out 从 120 掉到 103-112。
    //   worker 有 30% 余量，这里**短重试**（最多 3ms，每次 1ms）吸收抖动；
    //   注意：drain_game 在 worker 里调用（不持任何锁），Sleep 是安全的。
    if (!got1) {
        static const bool retry_on = [] {
            const char* e = std::getenv("MGPU_WGC_RETRY");
            return (e == nullptr) || (e[0] != '0');
        }();
        if (retry_on) {
            for (int i = 0; i < 3 && !got1; ++i) {
                Sleep(1);
                got1 = h.cap.next_latest(fa);
            }
        }
    }
    if (got1 && fa.native != nullptr &&
        h.colour.update(static_cast<ID3D11Texture2D*>(fa.native))) {
        any = true;
        h.cap_fid    = fa.frame_id;      // marker：颜色这一帧的身份
        h.cap_qpc_ms = fa.qpc_ms;
        ++h.cap_frames;
    }
    return any;
}

void barrier_to(HostCtx& h, uint32_t idx, D3D12_RESOURCE_STATES after) {
    if (h.state[idx] == after) { return; }
    D3D12_RESOURCE_BARRIER b{};
    b.Type = D3D12_RESOURCE_BARRIER_TYPE_TRANSITION;
    b.Transition.pResource = h.backbuf[idx].Get();
    b.Transition.Subresource = D3D12_RESOURCE_BARRIER_ALL_SUBRESOURCES;
    b.Transition.StateBefore = h.state[idx];
    b.Transition.StateAfter = after;
    h.list->ResourceBarrier(1, &b);
    h.state[idx] = after;
}

// ---------------------------------------------------------------- 诊断 ----
// UI 支撑域码流解码（v3 `decode_codec_slot` 的 typed 路径，一比一）：
//   buffer(SRV) --cs decode--> dst(UAV/R10)。dst 自己就能当 UAV，省一次 CopyTextureRegion。
//   没有 typed 变体时返回 false（调用方会退回"不 tag HUDless"，绝不喂错数据）。
bool decode_codec_slot(HostCtx& h, ID3D12GraphicsCommandList* cl, ID3D12Resource* buf,
                       ID3D12Resource* dst, uint32_t dw, uint32_t dh) {
    if (cl == nullptr || buf == nullptr || dst == nullptr) { return false; }
    static mgpu::fg::LosslessCodecGpu codec;
    if (!codec.init(h.dev.Get())) { return false; }
    const DXGI_FORMAT f = dst->GetDesc().Format;
    if (!codec.supports_typed(f)) {
        static bool told = false;
        if (!told) {
            told = true;
            std::printf("[host] codec: no typed path for fmt %d -> hudless patch off\n",
                        static_cast<int>(f));
        }
        return false;
    }
    auto bar = [&](ID3D12Resource* r, D3D12_RESOURCE_STATES a, D3D12_RESOURCE_STATES b) {
        if (r == nullptr || a == b) { return; }
        D3D12_RESOURCE_BARRIER t{};
        t.Type = D3D12_RESOURCE_BARRIER_TYPE_TRANSITION;
        t.Transition.pResource = r;
        t.Transition.Subresource = D3D12_RESOURCE_BARRIER_ALL_SUBRESOURCES;
        t.Transition.StateBefore = a;
        t.Transition.StateAfter  = b;
        cl->ResourceBarrier(1, &t);
    };
    bar(buf, D3D12_RESOURCE_STATE_COMMON, D3D12_RESOURCE_STATE_NON_PIXEL_SHADER_RESOURCE);
    bar(dst, D3D12_RESOURCE_STATE_COMMON, D3D12_RESOURCE_STATE_UNORDERED_ACCESS);
    const bool fr_dp3 = (f == DXGI_FORMAT_R32_FLOAT || f == DXGI_FORMAT_D32_FLOAT);
    // ★ B（UI patch）：按发布出来的 UI 流 lane 选解码器 —— fr/fr_direct 走 R10 fr 解码，
    //   否则走 legacy codec（sparse/普通）。之前固定先试 fr_decode(mv PSO) 会把 R10 解坏。
    const uint32_t ulane = h.ring.stream_lane(mgpu::fg::xm::kStreamUi);
    bool ui_fr = false;
    if (ulane == mgpu::fg::xm::kLaneFrCodec || ulane == mgpu::fg::xm::kLaneFrCodecDirect) {
        ui_fr = mgpu::fg::fr_decode_ui(cl, h.dev.Get(), buf, dst, dw, dh);
    }
    if (!ui_fr) {
        if (fr_dp3 && mgpu::fg::fr_decode(cl, h.dev.Get(), buf, dst, dw, dh, true)) {
            // depth（非 UI）path 保留
        } else {
            codec.decode(cl, h.dev.Get(), buf, dst, dw, dh, f);
        }
    }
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

//   并 SetEvent(kDfAckEvent)。用"见过的最大 seq"，避免环回绕后 ack 冻结。
void ack_advance(HostCtx& h, uint64_t seq) {
    if (!h.credit_on || h.sync == nullptr || seq == 0ull) { return; }
    // ★ 2026-12-11：marker/时间**配对**会让 seq 非单调（可能配到比上一批更旧的
    //   publication）。原来这里 `if (seq <= df_presented_seq) return;` 会让整个 ack
    //   停摆 ⇒ 生产端判 consumer 已死（credit: dead=1、lead 一路涨）⇒ 限帧器 engage=0
    //   ⇒ 游戏自由跑。现在：**心跳每次都刷新**，水位只前进、绝不后退。
    h.sync->df_presented_qpc = qpc_us();
    if (seq > h.sync->df_presented_seq) {
        h.sync->df_presented_seq = seq;
    }
    if (h.ev_ack != nullptr) { SetEvent(h.ev_ack); }
}

// 设备移除原因（0x887A0005 之后必须看它：HUNG / RESET / REMOVED ...）
const char* device_removed_reason_name(HRESULT hr) {
    switch (static_cast<unsigned long>(hr)) {
    case 0x887A0001ul: return "INVALID_CALL";
    case 0x887A0002ul: return "NOT_CURRENTLY_AVAILABLE";
    case 0x887A0004ul: return "UNSUPPORTED";
    case 0x887A0005ul: return "DEVICE_REMOVED";
    case 0x887A0006ul: return "DEVICE_HUNG";
    case 0x887A0007ul: return "DEVICE_RESET";
    case 0x887A0020ul: return "DRIVER_INTERNAL_ERROR";
    default:           return "?";
    }
}

volatile LONG g_host_tick = 0;
const char* volatile g_host_stage = "init";

// ★★ 2026-12-13（**异常感知：主循环看门狗**）：
//   为什么需要它：消费端"设备被打掉"时主线程常常**直接卡在某个 D3D 调用里**
//   （Reset / Execute / Present），既不返回错误也不打日志 —— 现场只剩"进程还在但不动"。
//   这个线程不碰 GPU，只读一个 tick 计数 + `GetDeviceRemovedReason()`，
//   卡住 1.5 s 就打印：卡在哪一步（stage）、设备是否已移除、以及 DRED 面包屑。
void host_watchdog_start(ID3D12Device* dev) {
    static bool started = false;
    if (started || dev == nullptr) { return; }
    // MGPU_WD=0 关闭（对照实验用：确认"稳定性"不是这个 250ms 线程带来的时序副作用）。
    const char* wd = std::getenv("MGPU_WD");
    if (wd != nullptr && wd[0] == '0') {
        std::printf("[wd] disabled by MGPU_WD=0\n");
        std::fflush(stdout);
        return;
    }
    started = true;
    std::thread([dev] {
        LONG seen = g_host_tick;
        ULONGLONG last = GetTickCount64();
        bool fired = false;
        for (;;) {
            Sleep(250);
            const LONG now = g_host_tick;
            if (now != seen) { seen = now; last = GetTickCount64(); fired = false; continue; }
            const ULONGLONG stuck_ms = GetTickCount64() - last;
            if (stuck_ms < 1500ull || fired) { continue; }
            fired = true;                     // 每次卡住只报一遍
            const HRESULT rr = dev->GetDeviceRemovedReason();
            std::printf("[wd] main loop stuck %llums stage=%s removed=0x%08lX (%s)\n",
                        static_cast<unsigned long long>(stuck_ms),
                        g_host_stage, static_cast<unsigned long>(rr),
                        device_removed_reason_name(rr));
            std::fflush(stdout);
            mgpu::fg::fr_detail::dred_report(dev);
        }
    }).detach();
}

void print_removed_reason(HostCtx& h, const char* where) {
    if (h.dev == nullptr) { return; }
    const HRESULT rr = h.dev->GetDeviceRemovedReason();
    std::printf("[host] device removed reason @%s: hr=0x%08lX (%s)\n", where,
                static_cast<unsigned long>(rr), device_removed_reason_name(rr));
    // ★★ 2026-12-13（异常感知）：让**驱动自己**点名崩在哪条 list、第几个命令、页错误地址。
    mgpu::fg::fr_detail::dred_report(h.dev.Get());
}

// 调试层：MGPU_HOST_DEBUG_LAYER=1 时启用，并在失败时把 D3D12 消息打到 stdout。
//   （需要 Windows 的 "图形工具" 可选功能；没有时 EnableDebugLayer 会失败，不影响运行）
void enable_debug_layer() {
    ComPtr<ID3D12Debug> dbg;
    if (SUCCEEDED(D3D12GetDebugInterface(IID_PPV_ARGS(&dbg))) && dbg != nullptr) {
        dbg->EnableDebugLayer();
        std::printf("[host] D3D12 debug layer ENABLED\n");
    } else {
        std::printf("[host] D3D12 debug layer unavailable (install 'Graphics Tools')\n");
    }
}

void dump_d3d12_messages(ID3D12Device* dev, const char* why) {
    if (dev == nullptr) { return; }
    ComPtr<ID3D12InfoQueue> iq;
    if (FAILED(dev->QueryInterface(IID_PPV_ARGS(&iq))) || iq == nullptr) { return; }
    const UINT64 n = iq->GetNumStoredMessages();
    std::printf("[host] --- D3D12 messages: %llu (after %s) ---\n",
                static_cast<unsigned long long>(n), why);
    for (UINT64 i = 0; i < n; ++i) {
        SIZE_T len = 0;
        if (FAILED(iq->GetMessage(i, nullptr, &len)) || len == 0) { continue; }
        std::vector<char> buf(len);
        auto* msg = reinterpret_cast<D3D12_MESSAGE*>(buf.data());
        if (FAILED(iq->GetMessage(i, msg, &len))) { continue; }
        std::printf("[d3d12] id=%d sev=%d: %s\n", static_cast<int>(msg->ID),
                    static_cast<int>(msg->Severity),
                    (msg->pDescription != nullptr) ? msg->pDescription : "?");
    }
    iq->ClearStoredMessages();
}

}  // namespace mgpu::host
