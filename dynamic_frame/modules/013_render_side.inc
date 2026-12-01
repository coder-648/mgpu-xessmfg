// ============================================================================
//  dynamic_frame module: 013_render_side.inc
//
//  主卡（渲染卡）侧的可观测性：GPU 引擎利用率、按进程显存、时钟/温度。
//  设计见 docs/dynamic_frame/docs/DESIGN_RENDER_SIDE_2026-11-28.md。
//
//  为什么需要它：控制律里所有"渲染侧速率"都是从**被我们节流之后**的间隔推出来的
//  （g_game_in_ema / game_median_ms / 每 8 s 一次的 --df-probe）。那是闭环观察自己。
//  GPU 利用率与节流无关，于是 f_cap = f_t / L 可以在 credit 全程不放开的情况下
//  连续得到 —— 这正是它可以替代 probe 的依据。
//
//  R 组字段（写进 windows.jsonl）：
//    R1_gpu_3d_p25/p50/p95/max   游戏 pid × 渲染卡 LUID 的 3D 引擎利用率（0..1）
//    R2_gpu_copy_max         Copy 引擎利用率 = 我们跨卡拷贝在渲染卡上的开销
//    R3_vram_used_mb         游戏进程的显存（PDH `GPU Process Memory` 的 Local Usage）
//    R4_vram_budget_mb       适配器预算（DXGI QueryVideoMemoryInfo）
//    R5_vram_nonlocal_mb     游戏进程的 Non Local Usage（>0 = 正在换页）
//    R6_c_in_ms              = 1000 · L_p25 / f_t   （每输入帧的 GPU 成本，中位侧）
//    R7_f_cap_hz             = f_t / L_p25          （渲染卡容量，按中位侧估）
//    R6_c_in_p95_ms          = 1000 · L_p95 / f_t   （决策用的保守上界，2026-11-28 加）
//    R7_f_cap_p05_hz         = f_t / L_p95          （最坏 5% 时的容量）
//    R8_clock_mhz / R9_temp_c / R10_power_w          （NVML；取不到就 null）
//    R11_cpu_bound           1 = credit 空闲且 L 低 → 帧率不是 GPU 决定的
//    R12_rs_samples          本窗 L 采样数（0 = PDH 不可用，其余 R 字段缺失）
//
//  为什么两套口径都留着（清装第 1a 步）：p25 回答"这张卡大约能跑多快"，
//  p95 回答"最坏 5% 的帧会不会压爆" —— 控制律的约束 ② 必须用后者
//  （L_r = c_in_p95 · f_render / 1000 ≤ 1），否则 98% 的均值负载会被常数余量误杀
//  （DESIGN_CLEAN_SLATE §2.5 结论 2）。
//
//  2026-11-28 04:10 修正（第一轮真机跑出来三件事）：
//    1) `QueryVideoMemoryInfo` 报的是**本进程**用量 —— 消费者在渲染卡上不分配，
//       所以恒为 0。显存改用 PDH 的 `GPU Process Memory(*)\Local Usage`（按 pid）。
//    2) PDH 初始化失败时没有任何日志，且 pid 未就绪时会**永久 latch**。
//       现在：pid 为 0 时不 latch；每条失败路径都打状态码。
//    3) 引擎类型可能是 `engtype_High Priority 3D`（不是 `engtype_3D`），两者都匹配。
//
//  成本：每 250 ms 一次 PdhCollectQueryData + 最多 3 次数组格式化（~10-30 µs），
//        NVML 每 1 s；全部在消费者的 Present 线程，不在主卡零处理路径上。
//  失败即降级：任何一步失败都不影响 FG，只是对应字段缺失。
// ============================================================================
#include <pdh.h>
#include <pdhmsg.h>
#include <psapi.h>     // PROCESS_MEMORY_COUNTERS_EX / K32GetProcessMemoryInfo

static bool         g_rs_ready = false;
static bool         g_rs_tried = false;
static PDH_HQUERY   g_rs_query = nullptr;
static PDH_HCOUNTER g_rs_gpu = nullptr;          // \GPU Engine(*)\Utilization Percentage
static PDH_HCOUNTER g_rs_vram = nullptr;         // \GPU Process Memory(*)\Local Usage
static PDH_HCOUNTER g_rs_vram_nl = nullptr;      // \GPU Process Memory(*)\Non Local Usage
static wchar_t      g_rs_pid_tok[32] = {};
static wchar_t      g_rs_luid_tok[96] = {};

static const int kRsMax = 64;
static float g_rs_l3d[kRsMax] = {};
static int   g_rs_n3d = 0;
static float g_rs_l3dsum[kRsMax] = {};      // 3D + High Priority 3D 之和（判 max 是否少算）
static int   g_rs_n3dsum = 0;
static float g_rs_lprobe[kRsMax] = {};      // 只在 probe（放开 credit）窗口内采的 L
static int   g_rs_nprobe = 0;
static float g_rs_lprobesum[kRsMax] = {};
static int   g_rs_nprobesum = 0;
static float g_rs_lcopy[kRsMax] = {};
static int   g_rs_ncopy = 0;
static uint32_t      g_rs_nsamp = 0;        // v0.1.56：PDH 3D 采样数
static uint32_t      g_rs_nover = 0;        // v0.1.56：其中 sum(3D+HP3D) > 100% 的次数
static ULONGLONG g_rs_last_pdh = 0;
static ULONGLONG g_rs_last_slow = 0;

static uint64_t g_rs_vram_used_mb = 0;
static uint64_t g_rs_vram_budget_mb = 0;
static uint64_t g_rs_vram_nonlocal_mb = 0;
static uint32_t g_rs_clock_mhz = 0;
static uint32_t g_rs_temp_c = 0;
static uint32_t g_rs_power_w = 0;
// 我们进程自身的内存/句柄（CPU 侧泄漏）。GPU 显存已在 R3/R22 覆盖，这里是另一半。
static uint64_t g_rs_ws_mb = 0;        // working set
static uint64_t g_rs_private_mb = 0;   // commit（私有提交）
static uint32_t g_rs_handles = 0;
static uint32_t g_rs_gdi = 0;
static uint32_t g_rs_user = 0;

// 2026-11-28（第 2 步）：控制器的渲染卡容量约束要读这个 ——
// f_cap = min(f_cpu, 1000/c_in_p95)。0 = 没有可用样本（控制器就当它不存在）。
static double g_rs_c_in_p95_ms = 0.0;
static double   g_rs_game_busy = -1.0;      // v0.1.34：渲染卡 3D 忙时占比（0..1，EMA）
static double   g_rs_game_gpu_ms = 0.0;     // 每帧 GPU 忙时（ms）
static double   g_rs_gpu_cap_hz = 0.0;      // 1000 / gpu_ms = 卡能撑的上限帧率
static void df_gpu_cap_update(double busy01, double input_hz);

static ComPtr<IDXGIAdapter3> g_rs_adapter3;
static bool g_rs_adapter_tried = false;

// 静态缓冲：实测 574 个 GPU Engine 实例 = 90 KB；256 KB 足够（超出就跳过本次采样）。
static BYTE g_rs_buf[256 * 1024];

// v0.1.34（R33）：把"渲染卡 3D 忙时"换成每帧 GPU 毫秒与上限帧率。
// 这是**外部真值**：PDH 的实例按 pid+luid 过滤，量的是硬件为这个进程忙了多久，
// 与我们的 credit/深度门无关（被扣住时 GPU 是空闲的，忙时不会跟着变）。
static void df_gpu_cap_update(double busy01, double input_hz)
{
    if (!(busy01 >= 0.0) || busy01 > 1.0) { return; }
    g_rs_game_busy = (g_rs_game_busy >= 0.0) ? (g_rs_game_busy * 0.7 + busy01 * 0.3)
                                             : busy01;
    if (input_hz < 5.0) { return; }
    const double ms = g_rs_game_busy * 1000.0 / input_hz;
    if (ms < 0.05) { return; }
    g_rs_game_gpu_ms = ms;
    g_rs_gpu_cap_hz = 1000.0 / ms;
}

// ---------------------------------------------------------------- PDH
static bool rs_pdh_init()
{
    if (g_rs_ready) { return true; }
    if (g_rs_tried) { return false; }
    if (g_game_pid == 0) { return false; }   // 还没拿到游戏 pid：**不要 latch**，下次再试
    g_rs_tried = true;
    _snwprintf_s(g_rs_pid_tok, 32, _TRUNCATE, L"pid_%lu_",
                 static_cast<unsigned long>(g_game_pid));
    if (g_producer_luid != 0) {
        _snwprintf_s(g_rs_luid_tok, 96, _TRUNCATE, L"luid_0x%08lX_0x%08lX",
                     static_cast<unsigned long>(g_producer_luid >> 32),
                     static_cast<unsigned long>(g_producer_luid & 0xFFFFFFFFull));
    }
    PDH_STATUS st = PdhOpenQueryW(nullptr, 0, &g_rs_query);
    if (st != ERROR_SUCCESS) {
        logf_("[lock] render side: PdhOpenQuery failed 0x%08lX\n", (unsigned long)st);
        g_rs_query = nullptr;
        return false;
    }
    auto add = [&](const wchar_t* path, PDH_HCOUNTER* out, const char* what) {
        PDH_STATUS s = PdhAddEnglishCounterW(g_rs_query, path, 0, out);
        if (s != ERROR_SUCCESS) {
            // zh-CN 系统上英文名有时只有 009 键：退回本地化名再试一次。
            s = PdhAddCounterW(g_rs_query, path, 0, out);
        }
        if (s != ERROR_SUCCESS) {
            logf_("[lock] render side: add '%s' failed 0x%08lX (field will be missing)\n",
                  what, (unsigned long)s);
            *out = nullptr;
            return false;
        }
        return true;
    };
    const bool ok_gpu = add(L"\\GPU Engine(*)\\Utilization Percentage", &g_rs_gpu, "GPU Engine");
    add(L"\\GPU Process Memory(*)\\Local Usage", &g_rs_vram, "GPU Process Memory/Local");
    add(L"\\GPU Process Memory(*)\\Non Local Usage", &g_rs_vram_nl, "GPU Process Memory/NonLocal");
    if (!ok_gpu) {
        // 没有引擎利用率就没有容量模型：判不可用，避免写出误导性的 R6/R7。
        PdhCloseQuery(g_rs_query);
        g_rs_query = nullptr;
        return false;
    }
    g_rs_ready = true;
    logf_("[lock] render side: PDH opened (pid=%lu, %s; vram=%s, every %u ms)\n",
          static_cast<unsigned long>(g_game_pid),
          g_rs_luid_tok[0] ? "pid+luid" : "pid only - producer LUID unknown",
          g_rs_vram != nullptr ? "on" : "off", g_rs_pdh_ms);
    return true;
}

// 在"本游戏 pid × 渲染卡 LUID"的实例里取最大值。`engtype` 为 nullptr 时不过滤引擎类型
// （`GPU Process Memory` 的实例名里没有引擎段）。
static double rs_max_instance(PDH_HCOUNTER h, const wchar_t* engtype)
{
    if (h == nullptr) { return -1.0; }
    DWORD sz = 0, n = 0;
    if (PdhGetFormattedCounterArrayW(h, PDH_FMT_DOUBLE, &sz, &n, nullptr)
            != PDH_MORE_DATA || sz == 0 || sz > sizeof(g_rs_buf)) {
        return -1.0;
    }
    auto* items = reinterpret_cast<PDH_FMT_COUNTERVALUE_ITEM_W*>(g_rs_buf);
    if (PdhGetFormattedCounterArrayW(h, PDH_FMT_DOUBLE, &sz, &n, items)
            != ERROR_SUCCESS) {
        return -1.0;
    }
    double best = -1.0;
    for (DWORD i = 0; i < n; ++i) {
        const wchar_t* name = items[i].szName;
        if (name == nullptr || wcsstr(name, g_rs_pid_tok) == nullptr) { continue; }
        if (g_rs_luid_tok[0] != L'\0' && wcsstr(name, g_rs_luid_tok) == nullptr) { continue; }
        if (engtype != nullptr) {
            // 3D 队列在部分驱动上叫 "High Priority 3D"；两者都算 3D。
            const bool is_3d = (wcsstr(name, engtype) != nullptr) ||
                (wcscmp(engtype, L"engtype_3D") == 0 &&
                 wcsstr(name, L"engtype_High Priority 3D") != nullptr);
            if (!is_3d) { continue; }
        }
        if (items[i].FmtValue.CStatus != ERROR_SUCCESS) { continue; }
        const double v = items[i].FmtValue.doubleValue;
        if (v > best) { best = v; }
    }
    return best;
}

// `GPU Engine` 的 3D 工作可能落在两个实例上：`engtype_3D` 与
// `engtype_High Priority 3D`（后者是同一硬件的高优先级队列）。取 max 会**少算**
// —— 2026-11-28 04:12 实测：max 给 L=0.345（f_cap=116 Hz），而 probe 实测只有
// 58.3 fps，比值精确 1.99×。所以这里同时算 max 与 sum，由数据决定用哪个。
static bool rs_is_3d(const wchar_t* name)
{
    return wcsstr(name, L"engtype_3D") != nullptr ||
           wcsstr(name, L"engtype_High Priority 3D") != nullptr;
}

// ---------------------------------------------------------------- 消费卡（我们自己）
// 故障（2026-11-28 04:33 的 df_16：t=362 s 一次 P_throttle=932 ms、正常只有 1.5 ms）
// 发生在**消费卡**上：`g_ms_throttle` 的定义是"等消费卡 GPU 做完上一帧"，而 R 组此前
// 只测了渲染卡（那时渲染卡时钟还在升、利用率还降了）。所以这里用同一套 PDH 数组，
// 换成 `pid_<我们的 pid>` + 消费卡 LUID 再走一遍 —— 不新增计数器，只多两次格式化。
// v3.9/A18：消费卡（我们 + XeFG 插值）的**忙时** = 本进程 3D 各实例之和 + Copy，夹到 1.0。
// 这是"含 XeFG 的每输出帧 GPU 时间"的数据源（PDH 1 Hz；per-frame 只能靠离线 ETW）。
static double   g_rs_cons_busy = 0.0;          // EMA，0..1
static double   g_rs_cons_busy_max = 0.0;
static float    g_rs_c3d[kRsMax] = {};
static int      g_rs_nc3d = 0;
static float    g_rs_ccopy[kRsMax] = {};
static int      g_rs_nccopy = 0;
static uint64_t g_rs_cvram_used_mb = 0;
static uint64_t g_rs_cvram_nl_mb = 0;
static uint64_t g_rs_cvram_budget_mb = 0;
static wchar_t  g_rs_cpid_tok[32] = {};
static wchar_t  g_rs_cluid_tok[96] = {};
static bool     g_rs_cons_tried = false;
static ComPtr<IDXGIAdapter3> g_rs_cons_adapter3;

static void rs_cons_tokens()
{
    if (g_rs_cons_tried) { return; }
    g_rs_cons_tried = true;
    _snwprintf_s(g_rs_cpid_tok, 32, _TRUNCATE, L"pid_%lu_",
                 static_cast<unsigned long>(GetCurrentProcessId()));
    if (g_consumer_desc.Description[0] != L'\0') {
        const uint64_t luid = pack_luid(g_consumer_desc.AdapterLuid);
        _snwprintf_s(g_rs_cluid_tok, 96, _TRUNCATE, L"luid_0x%08lX_0x%08lX",
                     static_cast<unsigned long>(luid >> 32),
                     static_cast<unsigned long>(luid & 0xFFFFFFFFull));
    }
    if (g_consumer_adapter) {
        g_consumer_adapter.As(&g_rs_cons_adapter3);
    }
    logf_("[lock] render side: consumer card sampling %s (pid=%lu)\n",
          g_rs_cluid_tok[0] ? "on" : "off - consumer LUID unknown",
          static_cast<unsigned long>(GetCurrentProcessId()));
}

// 同一份 `GPU Engine` 数组，按给定 pid/luid 过滤，取 3D 的最大值与 Copy 的最大值。
//
// v0.1.56（R53）：**拆成两步** —— `rs_pdh_sample` 已经把整张数组格式化好了（574 个
// 实例、约 250 µs），消费卡那一路以前又格式化一遍。现在复用同一份 items。
static void rs_engine_from_items(const PDH_FMT_COUNTERVALUE_ITEM_W* items, DWORD n,
                                 const wchar_t* pid_tok, const wchar_t* luid_tok,
                                 double* out_3d, double* out_copy,
                                 double* out_3d_sum, double* out_copy_sum)
{
    *out_3d = -1.0;
    *out_copy = -1.0;
    if (out_3d_sum) { *out_3d_sum = 0.0; }
    if (out_copy_sum) { *out_copy_sum = 0.0; }
    if (items == nullptr || pid_tok == nullptr || pid_tok[0] == L'\0') { return; }
    for (DWORD i = 0; i < n; ++i) {
        const wchar_t* name = items[i].szName;
        if (name == nullptr || wcsstr(name, pid_tok) == nullptr) { continue; }
        if (luid_tok != nullptr && luid_tok[0] != L'\0' &&
            wcsstr(name, luid_tok) == nullptr) { continue; }
        if (items[i].FmtValue.CStatus != ERROR_SUCCESS) { continue; }
        const double v = items[i].FmtValue.doubleValue;
        if (rs_is_3d(name)) {
            if (v > *out_3d) { *out_3d = v; }
            if (out_3d_sum) { *out_3d_sum += v; }     // v3.9/A18：3D + HP3D 之和 = 忙时
        } else if (wcsstr(name, L"engtype_Copy") != nullptr) {
            if (v > *out_copy) { *out_copy = v; }
            if (out_copy_sum) { *out_copy_sum += v; }
        }
    }
}

static void rs_engine_for(const wchar_t* pid_tok, const wchar_t* luid_tok,
                          double* out_3d, double* out_copy,
                          double* out_3d_sum = nullptr, double* out_copy_sum = nullptr)
{
    *out_3d = -1.0;
    *out_copy = -1.0;
    if (out_3d_sum) { *out_3d_sum = 0.0; }
    if (out_copy_sum) { *out_copy_sum = 0.0; }
    if (g_rs_gpu == nullptr || pid_tok == nullptr || pid_tok[0] == L'\0') { return; }
    DWORD sz = 0, n = 0;
    if (PdhGetFormattedCounterArrayW(g_rs_gpu, PDH_FMT_DOUBLE, &sz, &n, nullptr)
            != PDH_MORE_DATA || sz == 0 || sz > sizeof(g_rs_buf)) {
        return;
    }
    auto* items = reinterpret_cast<PDH_FMT_COUNTERVALUE_ITEM_W*>(g_rs_buf);
    if (PdhGetFormattedCounterArrayW(g_rs_gpu, PDH_FMT_DOUBLE, &sz, &n, items)
            != ERROR_SUCCESS) {
        return;
    }
    rs_engine_from_items(items, n, pid_tok, luid_tok, out_3d, out_copy,
                         out_3d_sum, out_copy_sum);
}

static double rs_vram_for(PDH_HCOUNTER h, const wchar_t* pid_tok, const wchar_t* luid_tok)
{
    if (h == nullptr || pid_tok == nullptr || pid_tok[0] == L'\0') { return -1.0; }
    DWORD sz = 0, n = 0;
    if (PdhGetFormattedCounterArrayW(h, PDH_FMT_DOUBLE, &sz, &n, nullptr)
            != PDH_MORE_DATA || sz == 0 || sz > sizeof(g_rs_buf)) {
        return -1.0;
    }
    auto* items = reinterpret_cast<PDH_FMT_COUNTERVALUE_ITEM_W*>(g_rs_buf);
    if (PdhGetFormattedCounterArrayW(h, PDH_FMT_DOUBLE, &sz, &n, items)
            != ERROR_SUCCESS) {
        return -1.0;
    }
    double best = -1.0;
    for (DWORD i = 0; i < n; ++i) {
        const wchar_t* name = items[i].szName;
        if (name == nullptr || wcsstr(name, pid_tok) == nullptr) { continue; }
        if (luid_tok != nullptr && luid_tok[0] != L'\0' &&
            wcsstr(name, luid_tok) == nullptr) { continue; }
        if (items[i].FmtValue.CStatus != ERROR_SUCCESS) { continue; }
        if (items[i].FmtValue.doubleValue > best) { best = items[i].FmtValue.doubleValue; }
    }
    return best;
}

// v0.1.56（R53）：把"消费卡的 3D/Copy 数组结果"与"怎么拿到数组"分开 ——
// `rs_pdh_sample` 复用同一份已格式化的 items（省掉一次 574 实例的格式化）。
static void rs_cons_apply(double c3d, double ccopy, double c3d_sum, double ccopy_sum)
{
    if (c3d >= 0.0) {
        double busy = (c3d_sum + ccopy_sum) / 100.0;
        if (busy > 1.0) { busy = 1.0; }
        g_rs_cons_busy = (g_rs_cons_busy > 0.0) ? (g_rs_cons_busy * 0.8 + busy * 0.2) : busy;
        if (busy > g_rs_cons_busy_max) { g_rs_cons_busy_max = busy; }
    }
    if (c3d >= 0.0 && g_rs_nc3d < kRsMax) {
        g_rs_c3d[g_rs_nc3d++] = static_cast<float>(c3d / 100.0);
    }
    if (ccopy >= 0.0 && g_rs_nccopy < kRsMax) {
        g_rs_ccopy[g_rs_nccopy++] = static_cast<float>(ccopy / 100.0);
    }
}

static void rs_cons_sample()
{
    rs_cons_tokens();
    if (g_rs_cpid_tok[0] == L'\0') { return; }
    double c3d = -1.0, ccopy = -1.0, c3d_sum = 0.0, ccopy_sum = 0.0;
    rs_engine_for(g_rs_cpid_tok, g_rs_cluid_tok, &c3d, &ccopy, &c3d_sum, &ccopy_sum);
    rs_cons_apply(c3d, ccopy, c3d_sum, ccopy_sum);
}

// v0.1.56（R53）：显存从 250 ms 路径挪到 1 s 慢路径（它不需要 4 Hz）。
static void rs_vram_tick()
{
    rs_cons_tokens();
    if (g_rs_cpid_tok[0] == L'\0') { return; }
    const double vl = rs_vram_for(g_rs_vram, g_rs_cpid_tok, g_rs_cluid_tok);
    if (vl > 0.0) { g_rs_cvram_used_mb = static_cast<uint64_t>(vl / (1024.0 * 1024.0)); }
    const double vn = rs_vram_for(g_rs_vram_nl, g_rs_cpid_tok, g_rs_cluid_tok);
    if (vn >= 0.0) { g_rs_cvram_nl_mb = static_cast<uint64_t>(vn / (1024.0 * 1024.0)); }
}

static void rs_pdh_sample()
{
    if (!rs_pdh_init()) { return; }
    if (PdhCollectQueryData(g_rs_query) != ERROR_SUCCESS) { return; }
    bool cons_done = false;      // v0.1.56：消费卡是否已经用同一份数组算过

    if (g_rs_gpu != nullptr) {
        DWORD sz = 0, n = 0;
        if (PdhGetFormattedCounterArrayW(g_rs_gpu, PDH_FMT_DOUBLE, &sz, &n, nullptr)
                == PDH_MORE_DATA && sz != 0 && sz <= sizeof(g_rs_buf)) {
            auto* items = reinterpret_cast<PDH_FMT_COUNTERVALUE_ITEM_W*>(g_rs_buf);
            if (PdhGetFormattedCounterArrayW(g_rs_gpu, PDH_FMT_DOUBLE, &sz, &n, items)
                    == ERROR_SUCCESS) {
                double mx = -1.0, sum3d = 0.0, cpmx = -1.0;
                bool any3d = false, any_copy = false;
                for (DWORD i = 0; i < n; ++i) {
                    const wchar_t* name = items[i].szName;
                    if (name == nullptr || wcsstr(name, g_rs_pid_tok) == nullptr) { continue; }
                    if (g_rs_luid_tok[0] != L'\0' &&
                        wcsstr(name, g_rs_luid_tok) == nullptr) { continue; }
                    if (items[i].FmtValue.CStatus != ERROR_SUCCESS) { continue; }
                    const double v = items[i].FmtValue.doubleValue;
                    if (rs_is_3d(name)) {
                        any3d = true;
                        if (v > mx) { mx = v; }
                        sum3d += v;
                    } else if (wcsstr(name, L"engtype_Copy") != nullptr) {
                        any_copy = true;
                        if (v > cpmx) { cpmx = v; }
                    }
                }
                // v0.1.56（R53）：**复用这份 items** 给消费卡（省一次 574 实例格式化）。
                // 这一路以前在 rs_cons_sample() 里又格式化一遍整张数组。
                {
                    double cc3d = -1.0, cccopy = -1.0, cs3d = 0.0, csc = 0.0;
                    rs_cons_tokens();
                    rs_engine_from_items(items, n, g_rs_cpid_tok, g_rs_cluid_tok,
                                         &cc3d, &cccopy, &cs3d, &csc);
                    rs_cons_apply(cc3d, cccopy, cs3d, csc);
                    cons_done = true;
                }
                // v0.1.56（R53）：超饱和诊断 —— `sum3d` 会被 min(1.0,…) 截断，
                // 这里先记下"两个 3D 队列之和 > 100%"的采样占比。
                ++g_rs_nsamp;
                if (sum3d > 100.0) { ++g_rs_nover; }
                const ULONGLONG now = GetTickCount64();
                const bool in_probe = (g_df_probe_until_ms != 0 &&
                                       now < g_df_probe_until_ms + 150);
                if (any3d && g_rs_n3d < kRsMax) {
                    g_rs_l3d[g_rs_n3d++] = static_cast<float>(mx / 100.0);
                }
                if (any3d && g_rs_n3dsum < kRsMax) {
                    g_rs_l3dsum[g_rs_n3dsum++] = static_cast<float>(sum3d / 100.0);
                }
                if (any3d) {
                    // v0.1.50（R48）：**窗口对齐**。以前用 `g_game_in_ema`（发布间隔的 EMA，
                    // 另一个窗口）去折算 PDH 的 1 s 忙时 —— 两个窗口不对齐是这个数最大
                    // 的误差源（真机 81 里足以把 59.0 判成 58.2）。
                    // 现在用**同一段**的发布计数：本次采样与上次采样之间的 pub_seq 差 / 经过的 ms。
                    static uint64_t  s_seq_at_sample = 0;
                    static ULONGLONG s_ms_at_sample  = 0;
                    // 013 在 040 之前 include，看不到 g_df_sync；用 SharedControl 里的
                    // frame_published（生产者每发布一帧 +1，语义相同）。
                    const uint64_t seq = (g_ctl != nullptr) ? g_ctl->frame_published : 0;
                    const ULONGLONG tnow = GetTickCount64();
                    double in_hz = 0.0;
                    if (s_ms_at_sample != 0 && seq > s_seq_at_sample &&
                        tnow > s_ms_at_sample) {
                        const double elapsed = static_cast<double>(tnow - s_ms_at_sample);
                        const uint64_t df = seq - s_seq_at_sample;
                        if (elapsed > 200.0) {
                            in_hz = static_cast<double>(df) * 1000.0 / elapsed;
                        }
                    }
                    s_seq_at_sample = seq;
                    s_ms_at_sample  = tnow;
                    if (in_hz > 1.0) {
                        df_gpu_cap_update(std::min(1.0, sum3d / 100.0), in_hz);
                    }
                }
                if (in_probe && any3d) {
                    if (g_rs_nprobe < kRsMax) {
                        g_rs_lprobe[g_rs_nprobe++] = static_cast<float>(mx / 100.0);
                    }
                    if (g_rs_nprobesum < kRsMax) {
                        g_rs_lprobesum[g_rs_nprobesum++] = static_cast<float>(sum3d / 100.0);
                    }
                }
                if (any_copy && g_rs_ncopy < kRsMax) {
                    g_rs_lcopy[g_rs_ncopy++] = static_cast<float>(cpmx / 100.0);
                }
                static bool told_empty = false;
                if (!any3d && !told_empty) {
                    told_empty = true;
                    logf_("[lock] render side: no 3D engine instance for pid=%lu (%s)\n",
                          static_cast<unsigned long>(g_game_pid),
                          g_rs_luid_tok[0] ? "luid filter on" : "no luid filter");
                }
            }
        }
    }
    // 按进程显存（字节 -> MB）。同一 pid+luid 只有一个实例，取 max 只是保险。
    const double vl = rs_max_instance(g_rs_vram, nullptr);
    if (vl > 0.0) { g_rs_vram_used_mb = static_cast<uint64_t>(vl / (1024.0 * 1024.0)); }
    const double vnl = rs_max_instance(g_rs_vram_nl, nullptr);
    if (vnl >= 0.0) { g_rs_vram_nonlocal_mb = static_cast<uint64_t>(vnl / (1024.0 * 1024.0)); }

    // 消费卡（我们的进程）：故障发生的那一侧。v0.1.56 起正常情况下已在上面用同一份
    // 数组算过（cons_done），这里只在格式化失败时退回"自己再取一次"。
    if (!cons_done) { rs_cons_sample(); }
}


// ---------------------------------------------------------------- VRAM 预算 / NVML
static void rs_slow_sample()
{
    if (!g_rs_adapter_tried) {
        g_rs_adapter_tried = true;
        ComPtr<IDXGIFactory1> f;
        if (SUCCEEDED(CreateDXGIFactory1(IID_PPV_ARGS(&f)))) {
            const uint64_t consumer_luid =
                (g_consumer_desc.Description[0] != L'\0')
                    ? pack_luid(g_consumer_desc.AdapterLuid) : 0;
            for (UINT i = 0;; ++i) {
                ComPtr<IDXGIAdapter1> a;
                if (f->EnumAdapters1(i, &a) == DXGI_ERROR_NOT_FOUND) { break; }
                DXGI_ADAPTER_DESC1 d{};
                if (FAILED(a->GetDesc1(&d))) { continue; }
                if ((d.Flags & DXGI_ADAPTER_FLAG_SOFTWARE) != 0) { continue; }
                const uint64_t luid = pack_luid(d.AdapterLuid);
                const bool is_producer = (g_producer_luid != 0 && luid == g_producer_luid);
                const bool fallback = (g_producer_luid == 0 && consumer_luid != 0 &&
                                       luid != consumer_luid);
                if (is_producer || fallback) {
                    if (SUCCEEDED(a.As(&g_rs_adapter3))) {
                        logf_("[lock] render side: budget from '%ls'%s\n", d.Description,
                              is_producer ? " (--producer-luid)" : " (not the consumer)");
                        break;
                    }
                }
            }
        }
    }
    if (g_rs_adapter3) {
        // 只取 Budget：CurrentUsage 是**本进程**的，消费者在渲染卡上不分配，恒为 0。
        DXGI_QUERY_VIDEO_MEMORY_INFO info{};
        if (SUCCEEDED(g_rs_adapter3->QueryVideoMemoryInfo(
                0, DXGI_MEMORY_SEGMENT_GROUP_LOCAL, &info))) {
            g_rs_vram_budget_mb = info.Budget / (1024ull * 1024ull);
        }
    }
    // 消费卡的显存预算（我们自己的进程在那张卡上的额度）。
    if (g_rs_cons_adapter3) {
        DXGI_QUERY_VIDEO_MEMORY_INFO info{};
        if (SUCCEEDED(g_rs_cons_adapter3->QueryVideoMemoryInfo(
                0, DXGI_MEMORY_SEGMENT_GROUP_LOCAL, &info))) {
            g_rs_cvram_budget_mb = info.Budget / (1024ull * 1024ull);
        }
    }

    // 我们进程自身的内存/句柄：泄漏的 CPU 侧那一半（GPU 侧是 R3/R22）。
    {
        PROCESS_MEMORY_COUNTERS_EX pmc{};
        if (K32GetProcessMemoryInfo(GetCurrentProcess(),
                                    reinterpret_cast<PROCESS_MEMORY_COUNTERS*>(&pmc),
                                    sizeof(pmc))) {
            g_rs_ws_mb = static_cast<uint64_t>(pmc.WorkingSetSize) >> 20;
            g_rs_private_mb = static_cast<uint64_t>(pmc.PrivateUsage) >> 20;
        }
        DWORD hc = 0;
        if (GetProcessHandleCount(GetCurrentProcess(), &hc)) { g_rs_handles = hc; }
        g_rs_gdi = GetGuiResources(GetCurrentProcess(), GR_GDIOBJECTS);
        g_rs_user = GetGuiResources(GetCurrentProcess(), GR_USEROBJECTS);
    }

    // NVML（NVIDIA 渲染卡）：时钟/温度/功耗。LoadLibrary 避免链接期依赖厂商 SDK。
    static bool nv_tried = false;
    static void* nv_dev = nullptr;
    typedef int (*NvInit)();
    typedef int (*NvHandle)(unsigned, void**);
    typedef int (*NvU32Fn)(void*, int, unsigned*);
    typedef int (*NvPowerFn)(void*, unsigned*);      // nvmlDeviceGetPowerUsage 只有 2 个参数
    static NvU32Fn nv_clock = nullptr;
    static NvPowerFn nv_power = nullptr;
    static NvU32Fn nv_temp = nullptr;
    if (!nv_tried) {
        nv_tried = true;
        HMODULE h = LoadLibraryW(L"nvml.dll");
        if (h != nullptr) {
            auto init = reinterpret_cast<NvInit>(GetProcAddress(h, "nvmlInit_v2"));
            auto get = reinterpret_cast<NvHandle>(GetProcAddress(h, "nvmlDeviceGetHandleByIndex_v2"));
            nv_clock = reinterpret_cast<NvU32Fn>(GetProcAddress(h, "nvmlDeviceGetClockInfo"));
            nv_power = reinterpret_cast<NvPowerFn>(GetProcAddress(h, "nvmlDeviceGetPowerUsage"));
            nv_temp = reinterpret_cast<NvU32Fn>(GetProcAddress(h, "nvmlDeviceGetTemperature"));
            if (init != nullptr && get != nullptr && init() == 0) {
                void* dev = nullptr;
                if (get(0, &dev) == 0) {
                    nv_dev = dev;
                    logf_("[lock] render side: NVML attached (clock/temp/power)\n");
                }
            }
        }
    }
    if (nv_dev != nullptr) {
        unsigned v = 0;
        if (nv_clock != nullptr && nv_clock(nv_dev, 0 /*NVML_CLOCK_GRAPHICS*/, &v) == 0) {
            g_rs_clock_mhz = v;
        }
        if (nv_temp != nullptr && nv_temp(nv_dev, 0 /*NVML_TEMPERATURE_GPU*/, &v) == 0) {
            g_rs_temp_c = v;
        }
        if (nv_power != nullptr && nv_power(nv_dev, &v) == 0) {
            g_rs_power_w = v / 1000u;      // mW -> W
        }
    }
    // v0.1.56（R53）：显存只需要 1 Hz（以前挂在 250 ms 的 PDH 路径上，白格式化两次）。
    rs_vram_tick();
}

// 每批次调用一次；内部按 250 ms / 1 s 限频。
static void rs_tick()
{
    const ULONGLONG now = GetTickCount64();
    if (g_rs_last_pdh == 0 || now - g_rs_last_pdh >= g_rs_pdh_ms) {
        g_rs_last_pdh = now;
        rs_pdh_sample();
    }
    if (g_rs_last_slow == 0 || now - g_rs_last_slow >= 1000) {
        g_rs_last_slow = now;
        rs_slow_sample();
    }
}


// ---------------------------------------------------------------- window fields
// 最近秩分位（n ≤ 64）：文档明确用 p25 作保守侧，不做插值。
static float rs_pct(const float* a, int n, float q)
{
    if (n <= 0) { return 0.0f; }
    float tmp[kRsMax];
    memcpy(tmp, a, sizeof(float) * static_cast<size_t>(n));
    for (int i = 1; i < n; ++i) {
        const float v = tmp[i];
        int j = i - 1;
        while (j >= 0 && tmp[j] > v) { tmp[j + 1] = tmp[j]; --j; }
        tmp[j + 1] = v;
    }
    int idx = static_cast<int>(q * static_cast<float>(n - 1) + 0.5f);
    if (idx < 0) { idx = 0; }
    if (idx >= n) { idx = n - 1; }
    return tmp[idx];
}

// `pending` = newest - presented（由 140 传入，避免这里的 include order 依赖）。
static void dm_emit_render_side(DmJson& j, int k, uint64_t pending)
{
    const double R = (g_refresh_hz > 0.0) ? static_cast<double>(g_refresh_hz) : 120.0;
    const double ft = (k >= 2) ? (R / static_cast<double>(k)) : 0.0;   // 输入目标率
    const int n = g_rs_n3d;
    j.Int("R12_rs_samples", n);            // 0 = PDH 不可用（其余 R 字段缺失）
    if (n == 0) { g_rs_c_in_p95_ms = 0.0; }
    if (n > 0) {
        const double l25 = rs_pct(g_rs_l3d, n, 0.25f);
        const double l95 = rs_pct(g_rs_l3d, n, 0.95f);
        j.Num("R1_gpu_3d_p25", l25, 4);
        j.Num("R1_gpu_3d_p50", rs_pct(g_rs_l3d, n, 0.50f), 4);
        j.Num("R1_gpu_3d_p95", l95, 4);
        j.Num("R1_gpu_3d_max", rs_pct(g_rs_l3d, n, 1.00f), 4);
        if (g_rs_ncopy > 0) {
            j.Num("R2_gpu_copy_max", rs_pct(g_rs_lcopy, g_rs_ncopy, 1.00f), 4);
        }
        if (l25 > 0.02 && ft > 1.0) {
            // c_in = L / f_t（L 是占比、f_t 是 Hz → 秒），换成 ms
            j.Num("R6_c_in_ms", 1000.0 * l25 / ft, 3);
            j.Num("R7_f_cap_hz", ft / l25, 2);
        }
        if (l95 > 0.02 && ft > 1.0) {
            // 2026-11-28（清装第 1a 步）：p95 口径 = 决策用的保守上界。
            // 求解器问的是"最坏 5% 的帧会不会压爆渲染卡"，所以约束 ② 用这个而不是 p25：
            //   L_r = c_in_p95 · f_render / 1000 ≤ 1
            // 与 R6/R7（p25 口径，估容量）成对存在，两者都留，方便对照 p95/p50。
            //
            // v0.1.56（R53）：**聚合方式改用 sum(3D + HP3D)**，与运行时的 `K_game_gpu_ms`
            // 对齐。旧代码用 `mx`（单实例最大）—— 2026-11-28 实测 max 给 L=0.345
            // （f_cap=116 Hz），而 probe 真跑只有 58.3 fps，比值精确 1.99×。
            // R1_* 保留 max 作为"单实例占用"的诊断值，但**不要**再拿它算容量。
            const bool have_sum = (g_rs_n3dsum > 0);
            const double l95c = have_sum ? rs_pct(g_rs_l3dsum, g_rs_n3dsum, 0.95f) : l95;
            if (l95c > 0.02) {
                g_rs_c_in_p95_ms = 1000.0 * l95c / ft;
                j.Num("R6_c_in_p95_ms", g_rs_c_in_p95_ms, 3);
                j.Num("R6_c_in_sum_p95_ms", g_rs_c_in_p95_ms, 3);
                j.Num("R7_f_cap_p05_hz", ft / l95c, 2);
            } else {
                // v0.1.56（R53）：没有证据就**不要夹** f_cap（以前会留着上一窗的旧值）。
                g_rs_c_in_p95_ms = 0.0;
            }
        } else {
            // GPU 几乎不忙（l95 太小）或 1x 模式：同样没有容量证据。
            g_rs_c_in_p95_ms = 0.0;
        }
        // max 是否少算：sum(3D + High Priority 3D) 与 max 一起报，由 probe 裁决
        if (g_rs_n3dsum > 0) {
            const double s25 = rs_pct(g_rs_l3dsum, g_rs_n3dsum, 0.25f);
            j.Num("R13_gpu_3d_sum_p25", s25, 4);
            j.Num("R13_gpu_3d_sum_p50", rs_pct(g_rs_l3dsum, g_rs_n3dsum, 0.50f), 4);
            if (s25 > 0.02 && ft > 1.0) {
                j.Num("R13_c_in_sum_ms", 1000.0 * s25 / ft, 3);
                j.Num("R13_f_cap_sum_hz", ft / s25, 2);
            }
        }
        // probe 窗口内的占用：接近 100% = GPU 受限；明显低 = CPU/引擎受限
        j.Int("R15_probe_samples", g_rs_nprobe);
        if (g_rs_nprobe > 0) {
            j.Num("R14_probe_Lmax_p50", rs_pct(g_rs_lprobe, g_rs_nprobe, 0.50f), 4);
            j.Num("R14_probe_Lmax_p95", rs_pct(g_rs_lprobe, g_rs_nprobe, 0.95f), 4);
        }
        if (g_rs_nprobesum > 0) {
            j.Num("R14_probe_Lsum_p50", rs_pct(g_rs_lprobesum, g_rs_nprobesum, 0.50f), 4);
            j.Num("R14_probe_Lsum_p95", rs_pct(g_rs_lprobesum, g_rs_nprobesum, 0.95f), 4);
        }
        // GPU 不忙，而我们也没在压队列 → 帧率不是 GPU 决定的（CPU / 外部限帧）
        j.Int("R11_cpu_bound", (l25 < 0.70 && pending <= 1) ? 1 : 0);
    }
    j.UInt("R3_vram_used_mb", g_rs_vram_used_mb);
    j.UInt("R4_vram_budget_mb", g_rs_vram_budget_mb);
    j.UInt("R5_vram_nonlocal_mb", g_rs_vram_nonlocal_mb);
    // 消费卡（我们自己的进程）—— `P_throttle_ms` 那一侧
    j.Int("R25_cons_samples", g_rs_nc3d);
    if (g_rs_nc3d > 0) {
        j.Num("R20_cons_3d_p50", rs_pct(g_rs_c3d, g_rs_nc3d, 0.50f), 4);
        j.Num("R20_cons_3d_p95", rs_pct(g_rs_c3d, g_rs_nc3d, 0.95f), 4);
        j.Num("R20_cons_3d_max", rs_pct(g_rs_c3d, g_rs_nc3d, 1.00f), 4);
    }
    if (g_rs_nccopy > 0) {
        j.Num("R21_cons_copy_max", rs_pct(g_rs_ccopy, g_rs_nccopy, 1.00f), 4);
    }
    j.UInt("R22_cons_vram_used_mb", g_rs_cvram_used_mb);
    j.UInt("R23_cons_vram_budget_mb", g_rs_cvram_budget_mb);
    j.UInt("R24_cons_vram_nonlocal_mb", g_rs_cvram_nl_mb);
    // 我们进程自身（CPU 侧泄漏）
    j.UInt("R26_ws_mb", g_rs_ws_mb);
    j.UInt("R27_private_mb", g_rs_private_mb);
    j.UInt("R28_handles", g_rs_handles);
    j.UInt("R29_gdi", g_rs_gdi);
    j.UInt("R30_user", g_rs_user);
    if (g_rs_clock_mhz != 0) { j.UInt("R8_clock_mhz", g_rs_clock_mhz); }
    if (g_rs_temp_c != 0)    { j.UInt("R9_temp_c", g_rs_temp_c); }
    if (g_rs_power_w != 0)   { j.UInt("R10_power_w", g_rs_power_w); }
    g_rs_n3d = 0;
    g_rs_ncopy = 0;
    g_rs_n3dsum = 0;
    g_rs_nprobe = 0;
    g_rs_nprobesum = 0;
    g_rs_nc3d = 0;
    g_rs_nccopy = 0;
    // v0.1.56（R53）：超饱和诊断按**窗**统计（和上面那些数组同一个生命周期）。
    g_rs_nsamp = 0;
    g_rs_nover = 0;
}

// ============================================================================
//  V3（2026-11-28）：我们的命令列表在 GPU 上花了多久。
//
//  为什么需要它：A11 与 OptiScaler 的"每张生成的帧必须赚到 30% 速率"都以"一帧的
//  成本"为单位，而我们此前只有 CPU 侧（g_ms_work ≈ 0.4 ms），那个数接近失效。
//  convert / 重建 / 拷贝 / tag 全在 GPU 上，只有 timestamp query 能给出真值。
//
//  测量范围：一帧的 DIRECT 列表（convert + MV/depth 重建 + 拷贝 + present 前的 tag）。
//  XeFG 自己的插值跑在它自己的队列上，这里量不到（那是库内部）。
//
//  读回延迟 2 帧（readback 堆 + 4 帧环），每次读到的值做一次合理性检查。
// ============================================================================
static const int kTsFrames = 4;
static ComPtr<ID3D12QueryHeap> g_ts_heap;
static ComPtr<ID3D12Resource>  g_ts_buf;
static UINT   g_ts_i = 0;                 // 当前帧的槽
static UINT   g_ts_filled = 0;            // 已经写过的槽数（<2 时不读）
static UINT64 g_ts_freq = 0;
static double g_gpu_ours_ms = 0.0;        // EMA
static double g_gpu_ours_max = 0.0;
static bool   g_ts_broken = false;        // 初始化失败就永久跳过

static bool ts_init()
{
    if (g_ts_heap) { return true; }
    if (g_ts_broken || !g_device || !g_queue) { return false; }
    D3D12_QUERY_HEAP_DESC hd{};
    hd.Type = D3D12_QUERY_HEAP_TYPE_TIMESTAMP;
    hd.Count = kTsFrames * 2;
    if (FAILED(g_device->CreateQueryHeap(&hd, IID_PPV_ARGS(&g_ts_heap)))) {
        g_ts_broken = true; return false;
    }
    D3D12_RESOURCE_DESC bd{};
    bd.Dimension = D3D12_RESOURCE_DIMENSION_BUFFER;
    bd.Width = static_cast<UINT64>(kTsFrames) * 2 * sizeof(UINT64);
    bd.Height = 1; bd.DepthOrArraySize = 1; bd.MipLevels = 1;
    bd.Format = DXGI_FORMAT_UNKNOWN;
    bd.SampleDesc.Count = 1;
    bd.Layout = D3D12_TEXTURE_LAYOUT_ROW_MAJOR;
    D3D12_HEAP_PROPERTIES hp{};
    hp.Type = D3D12_HEAP_TYPE_READBACK;
    if (FAILED(g_device->CreateCommittedResource(&hp, D3D12_HEAP_FLAG_NONE, &bd,
                                                 D3D12_RESOURCE_STATE_COPY_DEST, nullptr,
                                                 IID_PPV_ARGS(&g_ts_buf)))) {
        g_ts_broken = true; return false;
    }
    if (FAILED(g_queue->GetTimestampFrequency(&g_ts_freq)) || g_ts_freq == 0) {
        g_ts_broken = true; return false;
    }
    logf_("[lock] gpu time: timestamp queries ready (freq=%llu)\n",
          static_cast<unsigned long long>(g_ts_freq));
    return true;
}

// 记录到本帧的 list（Close 之前）
static void ts_mark_begin(ID3D12GraphicsCommandList* l)
{
    if (!ts_init()) { return; }
    l->EndQuery(g_ts_heap.Get(), D3D12_QUERY_TYPE_TIMESTAMP, g_ts_i * 2);
}
static void ts_mark_end(ID3D12GraphicsCommandList* l)
{
    if (!g_ts_heap) { return; }
    l->EndQuery(g_ts_heap.Get(), D3D12_QUERY_TYPE_TIMESTAMP, g_ts_i * 2 + 1);
    // ResolveQueryData 是**命令列表**上的调用（Close 之前），不是队列上的。
    l->ResolveQueryData(g_ts_heap.Get(), D3D12_QUERY_TYPE_TIMESTAMP,
                        g_ts_i * 2, 2, g_ts_buf.Get(),
                        static_cast<UINT64>(g_ts_i) * 2 * sizeof(UINT64));
    ++g_ts_filled;
    g_ts_i = (g_ts_i + 1) % static_cast<UINT>(kTsFrames);
}
// Execute 之后什么也不用做（resolve 已经记在同一条 list 上）；保留空实现让调用点稳定。
static void ts_resolve() {}
// 下一帧开头读"两帧前"的那组（此时 GPU 一定已完成那个 resolve）
static void ts_read()
{
    if (!g_ts_heap || g_ts_filled < 3) { return; }
    const UINT slot = (g_ts_i + 2) % static_cast<UINT>(kTsFrames);
    UINT64 ts[2] = {0, 0};
    const D3D12_RANGE rr{static_cast<SIZE_T>(slot) * 2 * sizeof(UINT64),
                         static_cast<SIZE_T>(slot) * 2 * sizeof(UINT64) + sizeof(ts)};
    void* p = nullptr;
    if (FAILED(g_ts_buf->Map(0, &rr, &p)) || p == nullptr) { return; }
    memcpy(ts, static_cast<const char*>(p) + slot * 2 * sizeof(UINT64), sizeof(ts));
    const D3D12_RANGE wr{0, 0};
    g_ts_buf->Unmap(0, &wr);
    if (ts[1] > ts[0]) {
        const double ms = static_cast<double>(ts[1] - ts[0]) * 1000.0 /
                          static_cast<double>(g_ts_freq);
        if (ms > 0.0 && ms < 200.0) {
            g_gpu_ours_ms = g_gpu_ours_ms * 0.9 + ms * 0.1;
            if (ms > g_gpu_ours_max) { g_gpu_ours_max = ms; }
        }
    }
}

// ============================================================================
//  V4（2026-11-28）：运动能量直方图的读回侧。
//  GPU 在 upsample_joint 的同一次 dispatch 里累加 8 个桶（见该 shader 的 OutHist），
//  这里每帧 map 一次 readback，把"相对上次读到的增量"累进本窗计数。
//  不做清零：GPU 侧只增不减，读差值即可（少一条 clear 路径，也少一个描述符堆）。
// ============================================================================
// V4（2026-11-28）：运动能量直方图。8 个 uint 只累加、不清零；CPU 每窗读差值。
// stride = 采样步长（像素），0 = 关闭（--no-mv-hist）。声明在 013（最早用它的模块之前）。
static ComPtr<ID3D12Resource> g_mvhist;
static ComPtr<ID3D12Resource> g_mvhist_rb;
static UINT                   g_mv_hist_stride = 8;
static uint32_t g_mvh_last[8] = {};
static uint32_t g_mvh_win[8] = {};      // 本窗增量（140 快照给 012）

static void mvh_read()
{
    if (!g_mvhist || !g_mvhist_rb) { return; }
    void* p = nullptr;
    const D3D12_RANGE rr{0, 8 * sizeof(uint32_t)};
    if (FAILED(g_mvhist_rb->Map(0, &rr, &p)) || p == nullptr) { return; }
    uint32_t cur[8] = {};
    memcpy(cur, p, sizeof(cur));
    const D3D12_RANGE wr{0, 0};
    g_mvhist_rb->Unmap(0, &wr);
    for (int i = 0; i < 8; ++i) {
        if (cur[i] >= g_mvh_last[i]) { g_mvh_win[i] += cur[i] - g_mvh_last[i]; }
        g_mvh_last[i] = cur[i];
    }
}
