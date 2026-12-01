// ============================================================================
//  dynamic_frame module: 012_metrics.inc
//
//  采集底座：把"原始序列 + 运行清单 + 事件流"落到 <exe>\metrics\<stamp>\。
//  设计见 docs/design/SYSTEM_METRICS_INVENTORY.md / FG_OUTPUT_METRICS.md。
//
//  三条原则（文档 §0）：采集一次、派生多次；EMA 只给控制用；每个量带单位与口径。
//  成本：主卡零参与；消费卡每窗口一次 fprintf，frames.jsonl 默认关。
//
//  Include order: after 010_platform.inc, before anything that reports.
// ============================================================================

// mgpu_output_stats.h 由 dynamic_frame.cpp 包含（纯计算，tests/dynamic_frame_stats）。
#include <intrin.h>   // E9: __cpuid for the CPU brand string

static bool     g_dm_on = false;
static bool     g_dm_frames = false;         // --metrics-frames
static char     g_dm_dir[MAX_PATH] = {};
static FILE*    g_dm_windows = nullptr;
static FILE*    g_dm_frames_f = nullptr;
// v0.1.15：逐发布 trace（--df-trace）→ trace.jsonl。
// 为什么需要它：frames.jsonl 是"每批"一行（40 Hz），而"游戏的帧时间 vs 我们加的等待"
// 只能从**每次发布**（40–90 Hz）里分开；没有它，模型只能拿 I_game_ms 的 1 Hz 均值冒充，
// 也永远分不清 render 与 wait（pframe 高估 2× 就是这么来的）。
static FILE*    g_dm_trace_f = nullptr;
static bool     g_dm_trace_on = false;
static FILE*    g_dm_events = nullptr;
static mgpu_stats::OutputCadence g_dm_cad;
static double   g_dm_inv_freq = 0.0;         // 1 / QPC frequency
static double   g_dm_t0_ms = 0.0;

// P2: consumer per-pass cost, split out of `g_ms_work` (inventory §6 P2).
enum DmCostId {
    kDmColourCopy = 0,   // colour sink copy / convert
    kDmMvDecode,         // fr-codec MV decode
    kDmDepthDecode,      // fr-codec depth decode
    kDmMvPrepare,        // prepare/upsample (resample + convert)
    kDmUiUnblend,        // UI unblend (mode 4)
    kDmUiPatch,          // UI patch (mode 5)
    kDmTag,              // xefg tag / present constants
    kDmCostCount
};
static const char* const kDmCostName[kDmCostCount] = {
    "colour_copy", "mv_decode", "depth_decode", "mv_prepare", "ui_unblend", "ui_patch", "tag",
};
static double   g_dm_cost_ms[kDmCostCount] = {};    // window sum
static double   g_dm_cost_max[kDmCostCount] = {};   // window max
static uint32_t g_dm_cost_n[kDmCostCount] = {};

// P4: failure ledger, per 1000 displayed outputs.
enum DmLedgerId {
    kDmLedCoast = 0,     // presented a reused batch (no new publication)
    kDmLedOneX,          // presented the real frame, no FG tag
    kDmLedPairMiss,      // marker / no_slot failed
    kDmLedDegraded,      // fallback_pair (last good slot + optical flow)
    kDmLedSlotDrop,      // slot gate dropped the publication
    kDmLedGap,           // publication hole (A1)
    kDmLedReset,         // history reset applied (A1 or the game)
    kDmLedResetGame,     // history reset the title itself declared (DLSSG.Reset)
    kDmLedCount
};
static const char* const kDmLedgerName[kDmLedCount] = {
    "coast", "onex", "pair_miss", "degraded", "slot_drop", "gap", "reset", "reset_game",
};
static uint32_t g_dm_ledger[kDmLedCount] = {};
static uint32_t g_dm_outputs_win = 0;    // outputs presented this window
// 生产者侧的"让游戏等的时间" EMA 快照（140 每窗写，012 只读；012 在 040 之前看不到 df_sync_ok）
static uint32_t g_dm_bp_wait_us = 0;
// 控制面镜像的快照（140 每窗写；012 在 040 之前，看不到那些全局）
static double g_dm_f_cap_hz = 0.0;
static int    g_dm_f_cap_src = 0;
static int    g_dm_fg_off = 0;
// v0.1.13：最近一次 SetNumInterpolatedFrames 的耗时（µs）。切档的可见代价里，这一段
// 过去完全没测过；厂商说它"may be expensive"（可能换模型 + 触发 shader 编译）。
static uint32_t g_df_interp_call_us = 0;
static uint32_t g_dm_kernel_depth = 0;
// V3：我们的 DIRECT 列表的 GPU 时间（013 的 timestamp query，140 每窗快照）
static double g_dm_gpu_ours_ms = 0.0;
static double g_dm_gpu_ours_max = 0.0;
static uint32_t g_dm_mv_hist[8] = {};   // V4：本窗 |mv| 八桶计数（013 的 mvh_win 快照）

// 2026-11-28：T3 = "捕获 -> 呈现"，我们能控的那半段延迟。阶段 A（深度约束）的直接判据。
// 来源：消费端 Present 时刻 − 该帧 producer 捕获的 QPC（frames[slot].frame_qpc_ms）。
// 它比 pending 更直接：pending 只能说队列有多深，T3 说玩家实际等了多久。
static float g_dm_t3_us[64] = {};
static int   g_dm_t3_n = 0;
static void dm_note_pub_to_present(float us)
{
    if (g_dm_t3_n < 64) { g_dm_t3_us[g_dm_t3_n++] = us; }
}
static float dm_pct_of(const float* a, int n, float q)
{
    if (n <= 0) { return 0.0f; }
    float tmp[64];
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
// 最近一次显示间距（vblank），给 frames.jsonl 的 out_vb 用（140_frame.inc 里每批次一行）。
static double   g_dm_last_out_vb = 0.0;
static uint32_t g_dm_emitted_miss = 0;   // expected - actual (F5 switch loss)

static double dm_qpc_ms()
{
    if (g_dm_inv_freq <= 0.0) {
        LARGE_INTEGER f{};
        QueryPerformanceFrequency(&f);
        g_dm_inv_freq = (f.QuadPart > 0) ? 1000.0 / static_cast<double>(f.QuadPart) : 0.0;
    }
    LARGE_INTEGER c{};
    QueryPerformanceCounter(&c);
    return static_cast<double>(c.QuadPart) * g_dm_inv_freq;
}

// DXGI_FRAME_STATISTICS.SyncQPCTime is a raw QPC value; converting it needs the frequency.
static uint64_t dm_qpc_freq()
{
    static uint64_t f = 0;
    if (f == 0) {
        LARGE_INTEGER t{};
        QueryPerformanceFrequency(&t);
        f = static_cast<uint64_t>(t.QuadPart ? t.QuadPart : 1);
    }
    return f;
}

// ---------------------------------------------------------------- JSON writing
// 手写的小 writer：本文件的输出是"每行一个对象"，不为它引入第三方库。
struct DmJson
{
    FILE* f = nullptr;
    bool  first = true;

    void Begin() { first = true; if (f) { fputc('{', f); } }
    void Key(const char* k)
    {
        if (!f) { return; }
        if (!first) { fputc(',', f); }
        first = false;
        fputc('"', f);
        fputs(k, f);
        fputs("\":", f);
    }
    void Int(const char* k, long long v) { if (!f) { return; } Key(k); fprintf(f, "%lld", v); }
    void UInt(const char* k, unsigned long long v) { if (!f) { return; } Key(k); fprintf(f, "%llu", v); }
    void Num(const char* k, double v, int dp = 3)
    {
        if (!f) { return; }
        Key(k);
        if (!(v == v)) { fputs("null", f); return; }        // NaN -> null
        fprintf(f, "%.*f", dp, v);
    }
    void Bool(const char* k, bool v) { if (!f) { return; } Key(k); fputs(v ? "true" : "false", f); }
    // 字符串最小转义（" \ 与控制字符）。日志里的路径可能含反斜杠。
    void Str(const char* k, const char* v)
    {
        if (!f) { return; }
        Key(k);
        if (v == nullptr) { fputs("null", f); return; }
        fputc('"', f);
        for (const char* p = v; *p; ++p) {
            const unsigned char c = static_cast<unsigned char>(*p);
            if (c == '"' || c == '\\') { fputc('\\', f); fputc(c, f); }
            else if (c < 0x20) { fprintf(f, "\\u%04x", c); }
            else { fputc(c, f); }
        }
        fputc('"', f);
    }
    void End() { if (f) { fputs("}\n", f); } }
};

// <exe dir>\metrics\<stamp>\  —— 消费进程是自己的 exe，GetModuleFileName 直接可用。
static void dm_open()
{
    if (g_dm_on || g_dm_dir[0] != '\0') { return; }
    if (wcsstr(GetCommandLineW(), L"--no-metrics")) { return; }
    g_dm_frames = (wcsstr(GetCommandLineW(), L"--metrics-frames") != nullptr);

    char exe[MAX_PATH]{};
    if (GetModuleFileNameA(nullptr, exe, MAX_PATH) == 0) { return; }
    char* slash = strrchr(exe, '\\');
    if (slash) { *slash = '\0'; }

    SYSTEMTIME st{};
    GetLocalTime(&st);
    char root[MAX_PATH]{};
    _snprintf_s(root, sizeof(root), _TRUNCATE, "%s\\metrics", exe);
    CreateDirectoryA(root, nullptr);
    _snprintf_s(g_dm_dir, sizeof(g_dm_dir), _TRUNCATE,
                "%s\\%04u%02u%02u-%02u%02u%02u", root,
                st.wYear, st.wMonth, st.wDay, st.wHour, st.wMinute, st.wSecond);
    CreateDirectoryA(g_dm_dir, nullptr);

    char path[MAX_PATH]{};
    _snprintf_s(path, sizeof(path), _TRUNCATE, "%s\\windows.jsonl", g_dm_dir);
    g_dm_windows = fopen(path, "a");
    _snprintf_s(path, sizeof(path), _TRUNCATE, "%s\\events.jsonl", g_dm_dir);
    g_dm_events = fopen(path, "a");
    if (g_dm_frames) {
        _snprintf_s(path, sizeof(path), _TRUNCATE, "%s\\frames.jsonl", g_dm_dir);
        g_dm_frames_f = fopen(path, "a");
    }
    if (wcsstr(GetCommandLineW(), L"--df-trace")) {
        _snprintf_s(path, sizeof(path), _TRUNCATE, "%s\\trace.jsonl", g_dm_dir);
        g_dm_trace_f = fopen(path, "a");
        g_dm_trace_on = (g_dm_trace_f != nullptr);
        // trace 的落盘点在"每批次 trace"块里（140_frame.inc），那里被 --metrics-frames 门控。
        // 单独开 --df-trace 会静默无输出 —— 不静默失败，直接告诉用户。
        if (g_dm_trace_on && !g_dm_frames) {
            logf_("[lock] df trace: file opened but rows are written with --metrics-frames;"
                  " add it or trace.jsonl stays empty\n");
        }
    }
    g_dm_on = (g_dm_windows != nullptr);
    g_dm_t0_ms = dm_qpc_ms();
    if (g_dm_on) {
        logf_("[lock] metrics -> %s (windows%s%s)\n", g_dm_dir,
              g_dm_events ? "+events" : "", g_dm_frames_f ? "+frames" : "");
    } else {
        // 不静默失败：多半是游戏目录只读/权限不足，用户需要知道为什么没有数据。
        logf_("[lock] metrics: cannot write under %s (read-only?) - collection disabled\n",
              g_dm_dir);
    }
}

static void dm_flush()
{
    if (g_dm_windows) { fflush(g_dm_windows); }
    if (g_dm_frames_f) { fflush(g_dm_frames_f); }
    if (g_dm_trace_f) { fflush(g_dm_trace_f); }
    if (g_dm_events) { fflush(g_dm_events); }
}

static void dm_close()
{
    dm_flush();
    if (g_dm_windows) { fclose(g_dm_windows); g_dm_windows = nullptr; }
    if (g_dm_frames_f) { fclose(g_dm_frames_f); g_dm_frames_f = nullptr; }
    if (g_dm_trace_f) { fclose(g_dm_trace_f); g_dm_trace_f = nullptr; }
    if (g_dm_events) { fclose(g_dm_events); g_dm_events = nullptr; }
}

// ---------------------------------------------------------------- run.json
// `expect` 是**运行前**写下但算法意图；没有它就只能比大小、判断不了对错（文档 §9.1）。
// E9: CPU 型号与逻辑核数。用 cpuid 的品牌字符串，避免引入 advapi32（注册表）依赖。
static void dm_cpu_name(char* out, size_t cap)
{
    out[0] = '\0';
    char brand[49] = {};
    int regs[4] = {};
    for (int i = 0; i < 3; ++i) {
        __cpuid(regs, 0x80000002 + i);
        memcpy(brand + i * 16, regs, 16);
    }
    brand[48] = '\0';
    const char* p = brand;
    while (*p == ' ' || *p == '\t') { ++p; }
    _snprintf_s(out, cap, _TRUNCATE, "%s", p);
}

static int dm_cpu_cores()
{
    SYSTEM_INFO si{};
    GetNativeSystemInfo(&si);
    return static_cast<int>(si.dwNumberOfProcessors);
}

// run.json 的入参：都是启动时已经知道的标量，避免在调用点手拼 JSON（拼错就是坏文件）。
struct DmRunInfo
{
    const char*    args = nullptr;          // 原始命令行，作为字符串写出（转义在 DmJson::Str）
    const char*    consumer_ver = nullptr;
    const char*    protocol = nullptr;
    const char*    xefg_ver = nullptr;
    const char*    driver = nullptr;        // E4: UMD version
    const char*    cpu = nullptr;           // E9
    int            cores = 0;               // E9
    int            colour_mode = 0;         // E6: 0 HDR10+2020, 1 HDR10, 2 SDR
    const wchar_t* gpu = nullptr;
    double         refresh_hz = 0.0;
    int render_w = 0, render_h = 0, out_w = 0, out_h = 0;
    int k_start = 0, k_max = 0, quality_cap = 0, queue = 0;
    int intent_hz = 0;                      // 0 = 游戏没声明 DLSSG.TargetFrameRate
    bool vblank_anchor = false, gpu_wait = false, probe = false, backpressure = false;
};

static void dm_narrow(const wchar_t* w, char* out, size_t cap)
{
    out[0] = '\0';
    if (w == nullptr || cap == 0) { return; }
    WideCharToMultiByte(CP_UTF8, 0, w, -1, out, static_cast<int>(cap), nullptr, nullptr);
    out[cap - 1] = '\0';
}

// 把任意窄字符串转义进缓冲区（只处理 " 与 \ 和 <0x20），用于嵌进手写的 JSON 片段。
static void dm_escape_into(const char* in, char* out, size_t cap)
{
    size_t w = 0;
    if (cap == 0) { return; }
    if (in != nullptr) {
        for (size_t i = 0; in[i] != '\0' && w + 2 < cap; ++i) {
            const unsigned char c = static_cast<unsigned char>(in[i]);
            if (c == '"' || c == '\\') { out[w++] = '\\'; }
            out[w++] = static_cast<char>(c);
        }
    }
    out[w] = '\0';
}

static void dm_run_json(const DmRunInfo& r)
{
    dm_open();
    if (g_dm_dir[0] == '\0') { return; }
    char path[MAX_PATH]{};
    _snprintf_s(path, sizeof(path), _TRUNCATE, "%s\\run.json", g_dm_dir);
    FILE* f = fopen(path, "w");
    if (f == nullptr) { return; }

    char gpu[256]{};
    dm_narrow(r.gpu, gpu, sizeof(gpu));
    char cpu[128]{};
    if (r.cpu != nullptr && r.cpu[0] != '\0') {
        _snprintf_s(cpu, sizeof(cpu), _TRUNCATE, "%s", r.cpu);
    } else {
        dm_cpu_name(cpu, sizeof(cpu));
    }
    SYSTEMTIME st{};
    GetLocalTime(&st);
    char stamp[64]{};
    _snprintf_s(stamp, sizeof(stamp), _TRUNCATE, "%04u-%02u-%02uT%02u:%02u:%02u",
                st.wYear, st.wMonth, st.wDay, st.wHour, st.wMinute, st.wSecond);

    DmJson j{f};
    j.Begin();
    j.Str("schema", "df-run-1");
    j.Str("t_start", stamp);
    j.UInt("pid", GetCurrentProcessId());
    j.Str("args", r.args);
    j.Str("consumer", r.consumer_ver);
    j.Str("protocol", r.protocol);
    j.Str("xefg", r.xefg_ver);
    // env（嵌套对象）：GPU 名字来自 DXGI_ADAPTER_DESC::Description（宽字符），先转窄再转义。
    char gpu_esc[600]{};
    dm_escape_into(gpu, gpu_esc, sizeof(gpu_esc));
    char cpu_esc[300]{};
    dm_escape_into(cpu, cpu_esc, sizeof(cpu_esc));
    char drv_esc[64]{};
    dm_escape_into(r.driver, drv_esc, sizeof(drv_esc));
    j.Key("env");
    fprintf(f, "{\"gpu\":\"%s\",\"driver\":\"%s\",\"cpu\":\"%s\",\"cores\":%d,"
               "\"refresh_hz\":%.3f,\"colour_mode\":%d}",
            gpu_esc, drv_esc, cpu_esc,
            (r.cores > 0) ? r.cores : dm_cpu_cores(), r.refresh_hz, r.colour_mode);
    // config（生效值）
    j.Key("config");
    fprintf(f, "{\"render_w\":%d,\"render_h\":%d,\"out_w\":%d,\"out_h\":%d,"
               "\"k_start\":%d,\"k_max\":%d,\"quality_cap\":%d,\"queue\":%d,"
               "\"vblank_anchor\":%s,\"gpu_wait\":%s,\"probe\":%s,\"backpressure\":%s}",
            r.render_w, r.render_h, r.out_w, r.out_h, r.k_start, r.k_max,
            r.quality_cap, r.queue,
            r.vblank_anchor ? "true" : "false", r.gpu_wait ? "true" : "false",
            r.probe ? "true" : "false", r.backpressure ? "true" : "false");
    j.Key("expect");
    fprintf(f, "{\"k\":[2,%d],\"intent_hz\":%d,\"output\":%d}", r.k_max, r.intent_hz,
            static_cast<int>(r.refresh_hz + 0.5));
    j.Str("verdict", nullptr);
    j.End();
    fclose(f);
}

// ---------------------------------------------------------------- events
// 2026-11-28：present 状态码直方图（F6）与 DXGI PresentCount 交叉验证（M10）。
// 前者回答"XeFG 有没有静默吞掉插值帧"，后者回答"DXGI 实际看到的 present 数
// 与我们以为的 flip 数是否一致"（一次 Present 出 k 张，DXGI 只认一次）。
static const char* const kDmPsName[8] = {
    "ok", "code1", "old_driver", "too_few_frames", "id_mismatch",
    "missing_status", "size_mismatch", "other"
};
static uint32_t g_dm_ps_code[8] = {};      // 0..6 = 命中状态码，7 = 其它
static long long g_dm_ps_frames_sum = 0;   // 本窗 framesPresented 之和
static uint32_t g_dm_pc_delta = 0;         // 本窗 PresentCount 的增量
static uint32_t g_dm_pc_refresh_delta = 0;// 本窗 SyncRefreshCount 的增量
static void dm_note_present_status(int code, uint32_t frames_presented)
{
    const int b = (code >= 0 && code <= 6) ? code : 7;
    ++g_dm_ps_code[b];
    g_dm_ps_frames_sum += static_cast<long long>(frames_presented);
}
static void dm_note_present_count(uint32_t present_delta, uint32_t refresh_delta)
{
    g_dm_pc_delta += present_delta;
    g_dm_pc_refresh_delta += refresh_delta;
}

// 决策轨迹（events.jsonl，每秒一条）。以前只有换档时才留下痕迹，"稳定的一场"
// 离线看不出控制器在算什么；这条把 f_cap/来源/k/pending/waitShare 全部落盘。
// v0.1.17：探针窗口事件。以前只有文本日志（"window closed, free=… (N pubs)"），
// 无法把"探针的代价"与 alt 尖峰逐窗对齐（DATA_PLAN 的缺口 ③）。
static void dm_event_probe(const char* what, double f_meas, unsigned dpub, unsigned dt_us,
                           bool accepted, unsigned period_ms)
{
    if (g_dm_events == nullptr) { return; }
    DmJson j{g_dm_events};
    j.Begin();
    j.Num("t_ms", dm_qpc_ms() - g_dm_t0_ms, 3);
    j.Str("kind", "probe");
    j.Str("sev", accepted ? "info" : "warn");
    j.Str("why", what);
    j.Num("f_meas", f_meas, 2);
    j.UInt("dpub", dpub);
    j.UInt("dt_us", dt_us);
    j.Int("accepted", accepted ? 1 : 0);
    j.UInt("period_ms", period_ms);
    j.End();
}

static void dm_event_decision(double f_cap, const char* src, int k, double pending,
                              double wait_share, int kernel_depth, int fg_off)
{
    if (g_dm_events == nullptr) { return; }
    DmJson j{g_dm_events};
    j.Begin();
    j.Num("t_ms", dm_qpc_ms() - g_dm_t0_ms, 3);
    j.Str("kind", "decision");
    j.Str("sev", "info");
    j.Str("src", src);
    j.Num("f_cap", f_cap, 2);
    j.Int("k", k);
    j.Num("pending", pending, 2);
    j.Num("wait_share", wait_share, 3);
    j.Int("kernel_depth", kernel_depth);
    j.Int("fg_off", fg_off);
    j.End();
}

// v0.1.19（R16/P1）：换档事件的完整归因。以前只有 `2->3`，离线看不出是谁让它变的
// （能力估计 / 画质阶梯 / beat / 成本闸门 / 裁决回滚 / dev 强切）。
static void dm_event_k_switch(int from_k, int to_k, double f_cap, const char* src,
                              int state, double f_est, double wait_share,
                              const char* bound_by)
{
    if (g_dm_events == nullptr) { return; }
    DmJson j{g_dm_events};
    j.Begin();
    j.Num("t_ms", dm_qpc_ms() - g_dm_t0_ms, 3);
    j.Str("kind", "k_switch");
    j.Str("sev", "info");
    char why[32]{};
    _snprintf_s(why, sizeof(why), _TRUNCATE, "%d->%d", from_k, to_k);
    j.Str("why", why);
    j.Int("from", from_k);
    j.Int("to", to_k);
    j.Num("v", static_cast<double>(to_k), 3);
    j.Num("f_cap", f_cap, 2);
    j.Str("src", src);
    j.Int("state", state);
    j.Num("f_est", f_est, 2);
    j.Num("wait", wait_share, 3);
    j.Str("bound_by", bound_by);
    j.End();
}

// v0.1.19（R16/P3）：升档试验的结论。失败（欠供）时 f_avail = out/to_k 就是一次
// **能力测量**——它比任何自由速率估计都更贴近"在候选 k 下真实达到的输入率"。
static void dm_event_trial(int from_k, int to_k, int result, double out_after,
                           double f_avail)
{
    if (g_dm_events == nullptr) { return; }
    DmJson j{g_dm_events};
    j.Begin();
    j.Num("t_ms", dm_qpc_ms() - g_dm_t0_ms, 3);
    j.Str("kind", "trial");
    j.Str("sev", (result == 1) ? "info" : "warn");
    j.Int("from", from_k);
    j.Int("to", to_k);
    j.Int("result", result);              // 1 兑现 / 2 欠供 / 3 超调(中止)
    j.Num("out_after", out_after, 2);
    j.Num("f_avail", f_avail, 2);
    j.End();
}

// v0.1.19（R16/P4）：能力区间。只在"区间的想法 != 实际决策"时写，避免每秒一条。
static void dm_event_cap_band(double f_lo, double f_hi, int would, int applied)
{
    if (g_dm_events == nullptr) { return; }
    DmJson j{g_dm_events};
    j.Begin();
    j.Num("t_ms", dm_qpc_ms() - g_dm_t0_ms, 3);
    j.Str("kind", "cap_band");
    j.Str("sev", "info");
    j.Str("why", "would_differs");
    j.Int("would", would);                // 0 hold / 1 k-1 / 2 k+1
    j.Int("applied", applied);
    j.Num("f_lo", f_lo, 2);
    j.Num("f_hi", f_hi, 2);
    j.End();
}

static void dm_event(const char* kind, const char* sev, const char* why, double v, bool has_v)
{
    if (g_dm_events == nullptr) { return; }
    DmJson j{g_dm_events};
    j.Begin();
    j.Num("t_ms", dm_qpc_ms() - g_dm_t0_ms, 3);
    j.Str("kind", kind);
    j.Str("sev", sev);
    if (why != nullptr) { j.Str("why", why); }
    if (has_v) { j.Num("v", v, 3); }
    j.End();
}

// ---------------------------------------------------------------- cost / ledger
static void dm_cost_add(int id, double ms)
{
    if (id < 0 || id >= kDmCostCount) { return; }
    g_dm_cost_ms[id] += ms;
    ++g_dm_cost_n[id];
    if (ms > g_dm_cost_max[id]) { g_dm_cost_max[id] = ms; }
}

// 每批次一行的 trace（--metrics-frames）。gap/reset 由 dm_ledger_add 在当帧记录，
// 这里消费后清零，所以它们是"这一帧发生过没有"而不是累计值。
static uint32_t g_dm_f_gap = 0;
static uint32_t g_dm_f_reset = 0;

// P3: ready-queue depth histogram (0..7, 7 = ">=7"). Instantaneous depth was already
// printed; a distribution is what tells "always 2" from "oscillates 0..4".
static uint32_t g_dm_qdepth[8] = {};

static void dm_note_queue_depth(uint32_t d)
{
    if (d > 7) { d = 7; }
    ++g_dm_qdepth[d];
}

static void dm_ledger_add(int id, uint32_t n = 1)
{
    if (id >= 0 && id < kDmLedCount) { g_dm_ledger[id] += n; }
    if (id == kDmLedGap)   { g_dm_f_gap += n; }
    if (id == kDmLedReset) { g_dm_f_reset += n; }
}

// 每个 Present 之后调用（140_frame.inc）：喂显示间距样本 + 实发张数（M1–M4）。
static void dm_note_present_sample(double spacing_vb, int refreshes, int emitted, int expected,
                                   uint32_t outputs)
{
    g_dm_cad.Add({spacing_vb, refreshes});
    if (spacing_vb > 0.0) { g_dm_last_out_vb = spacing_vb; }
    g_dm_cad.NoteEmitted(emitted, expected);
    if (expected > emitted) { g_dm_emitted_miss += static_cast<uint32_t>(expected - emitted); }
    g_dm_outputs_win += outputs;
}


// ---------------------------------------------------------------- window payload
// 把 L1 输出节奏（M3–M9）、P2 逐 pass 成本、P4 失败账本写进本窗口的 JSON，然后清零。
// `window_vblanks` = 本窗时长（QPC！）× 刷新率，用于 M4 刷新预算守恒。
static void dm_emit_derived(DmJson& j, double window_vblanks, double target_vb)
{
    // --- L1 输出节奏：只有这里能回答"均匀吗"，因为它来自显示的 SyncRefreshCount/QPCTime。
    j.Num("M6_q_meas", g_dm_cad.QMeasured(), 4);
    j.Num("M7_cv", g_dm_cad.Cv(), 4);
    j.Int("M8_alt", g_dm_cad.Alternatives());
    j.Int("M8_run", g_dm_cad.LongestRun());
    j.Num("M1_mean_vb", g_dm_cad.Mean(), 3);
    j.Num("M2_std_vb", g_dm_cad.Std(), 3);
    j.Int("M5_hold1", g_dm_cad.HoldCount(1));
    j.Int("M5_hold2", g_dm_cad.HoldCount(2));
    j.Int("M5_hold3", g_dm_cad.HoldCount(3));
    j.Int("M5_hold4", g_dm_cad.HoldCount(4));
    j.Int("M5_hold5p", g_dm_cad.Count() - g_dm_cad.HoldCount(1) - g_dm_cad.HoldCount(2) -
                       g_dm_cad.HoldCount(3) - g_dm_cad.HoldCount(4));
    j.Int("M1_batches", g_dm_cad.Count());
    j.Int("M9_short", g_dm_cad.ShortBatches(target_vb));   // 比 k*m 少一个刷新
    j.Int("M4_budget_err", g_dm_cad.BudgetError(static_cast<int>(window_vblanks + 0.5)));
    j.Int("M3_emitted_miss", g_dm_cad.EmittedMiss());
    j.Int("F5_switch_loss", static_cast<int>(g_dm_emitted_miss));
    j.Int("P4_outputs", g_dm_outputs_win);

    // --- P2 消费侧逐 pass 成本（取代 `work` 这个黑盒）。
    for (int i = 0; i < kDmCostCount; ++i) {
        char k[64];
        _snprintf_s(k, sizeof(k), _TRUNCATE, "P2_%s_ms", kDmCostName[i]);
        j.Num(k, (g_dm_cost_n[i] > 0) ? g_dm_cost_ms[i] / g_dm_cost_n[i] : 0.0, 3);
        _snprintf_s(k, sizeof(k), _TRUNCATE, "P2_%s_max", kDmCostName[i]);
        j.Num(k, g_dm_cost_max[i], 3);
    }

    // --- P3 ready 队列深度分布（0..6 精确，7 = ">=7"）。
    for (int i = 0; i < 8; ++i) {
        char k[16];
        _snprintf_s(k, sizeof(k), _TRUNCATE, "P3_q%d", i);
        j.Int(k, static_cast<int>(g_dm_qdepth[i]));
    }

    // --- P4 失败账本，换算成"每 1000 张输出"。
    const double per = (g_dm_outputs_win > 0) ? 1000.0 / g_dm_outputs_win : 0.0;
    for (int i = 0; i < kDmLedCount; ++i) {
        char k[64];
        _snprintf_s(k, sizeof(k), _TRUNCATE, "P4_%s_per1k", kDmLedgerName[i]);
        j.Num(k, g_dm_ledger[i] * per, 2);
    }

    // --- T3 / 控制面镜像（2026-11-28）-------------------------------------------
    // T3：捕获→呈现（我们能控的那半段）。阶段 A 的判据。
    j.Int("T3_p2p_n", g_dm_t3_n);
    if (g_dm_t3_n > 0) {
        j.Num("T3_pub_to_present_p50_us", dm_pct_of(g_dm_t3_us, g_dm_t3_n, 0.50f), 1);
        j.Num("T3_pub_to_present_p95_us", dm_pct_of(g_dm_t3_us, g_dm_t3_n, 0.95f), 1);
    }
    // 控制面镜像：这样离线可以直接把"决策"和"实测的 hold/延迟"画在同一时间轴上，
    // 不用再从日志里猜（以前 f_cap 只出现在 df state 行里）。
    j.Num("K_f_cap_hz", g_dm_f_cap_hz, 2);
    j.Int("K_f_cap_src", g_dm_f_cap_src);          // 0 none/1 probe/2 median/3 gpu_p95/4 pframe/5 capped
    j.Int("K_fg_off", g_dm_fg_off);                // 1 = k=1（关帧生成）
    j.UInt("K_interp_call_us", g_df_interp_call_us);  // v0.1.13 最近一次换倍率的调用耗时
    j.UInt("K_kernel_depth", g_dm_kernel_depth);   // 阶段 A：0 = 关
    j.UInt("K_bp_wait_us", g_dm_bp_wait_us);        // 生产者让游戏等的时间（140 采样）
    // 注意：R16/R17/R20 的 K_ 字段在 140_frame.inc 里发（040 的全局在这里还不可见——
    // 012 在 040 之前被 include，这也是 0.1.22 第一次构建失败的原因）。

    // --- F6 / M10（2026-11-28）-------------------------------------------------
    for (int i = 0; i < 8; ++i) {
        char k[24];
        _snprintf_s(k, sizeof(k), _TRUNCATE, "F6_status_%s", kDmPsName[i]);
        j.Int(k, static_cast<int>(g_dm_ps_code[i]));
    }
    j.Int("F6_frames_presented", static_cast<int>(g_dm_ps_frames_sum));
    j.UInt("M10_presentcount_delta", g_dm_pc_delta);
    j.UInt("M10_refreshcount_delta", g_dm_pc_refresh_delta);
    // --- V3：我们自己的 GPU 时间（convert + 重建 + 拷贝 + tag；XeFG 的插值量不到）----
    j.Num("G1_ours_gpu_ms", g_dm_gpu_ours_ms, 3);
    j.Num("G1_ours_gpu_max", g_dm_gpu_ours_max, 3);
    // --- V4：运动能量（|mv| 的 UV 幅度八桶，窗口内累计）------------------------
    {
        uint64_t tot = 0;
        for (int i = 0; i < 8; ++i) { tot += g_dm_mv_hist[i]; }
        j.UInt("V4_mv_samples", static_cast<uint32_t>(tot));
        for (int i = 0; i < 8; ++i) {
            char k[16];
            _snprintf_s(k, sizeof(k), _TRUNCATE, "V4_mv_b%d", i);
            j.UInt(k, g_dm_mv_hist[i]);
        }
        // 加权平均幅度（桶中心：0.001/0.0035/0.0075/0.015/0.03/0.06/0.115/0.25）
        static const double kCenter[8] = {0.001, 0.0035, 0.0075, 0.015,
                                          0.03, 0.06, 0.115, 0.25};
        double wsum = 0.0;
        for (int i = 0; i < 8; ++i) { wsum += kCenter[i] * static_cast<double>(g_dm_mv_hist[i]); }
        j.Num("V4_mv_mag", (tot > 0) ? (wsum / static_cast<double>(tot)) : 0.0, 5);
    }

    // 清零：窗口统计从下一窗重新开始。
    g_dm_cad.Reset();
    g_dm_t3_n = 0;
    for (int i = 0; i < 8; ++i) { g_dm_ps_code[i] = 0; }
    g_dm_ps_frames_sum = 0;
    g_dm_pc_delta = 0;
    g_dm_pc_refresh_delta = 0;
    for (int i = 0; i < 8; ++i) { g_dm_mv_hist[i] = 0; }
    g_dm_outputs_win = 0;
    g_dm_emitted_miss = 0;
    for (int i = 0; i < kDmCostCount; ++i) {
        g_dm_cost_ms[i] = 0.0;
        g_dm_cost_max[i] = 0.0;
        g_dm_cost_n[i] = 0;
    }
    for (int i = 0; i < kDmLedCount; ++i) { g_dm_ledger[i] = 0; }
    for (int i = 0; i < 8; ++i) { g_dm_qdepth[i] = 0; }
}

// v0.1.15：一次发布一行。`t_ms` 是写入时刻，`pub_ms` 是那次发布的时刻（都与 windows/events
// 同源，相对 g_dm_t0_ms）—— 这样"游戏帧时间 vs 我们的等待"第一次能按帧分开。
static void dm_trace_row(double t_ms, double pub_ms, uint32_t wait_us, int k, double pending)
{
    if (g_dm_trace_f == nullptr) { return; }
    DmJson j{g_dm_trace_f};
    j.Begin();
    j.Num("t_ms", t_ms, 3);
    j.Num("pub_ms", pub_ms, 3);
    j.UInt("wait_us", wait_us);
    j.Int("k", k);
    j.Num("pending", pending, 2);
    j.End();
}

// 每批次一行（--metrics-frames）。gap/reset 取当帧标志（见上面的 g_dm_f_*）。
static void dm_frame_row(double t_ms, unsigned present_id, unsigned long long pub_seq, int slot,
                         int k, int m, int emitted, int coast, int onex,
                         double content_ms, double sync_qpc_ms, unsigned sync_refresh,
                         double out_vb, double phase, double total_ms, double late_ms)
{
    if (g_dm_frames_f == nullptr) { return; }
    DmJson j{g_dm_frames_f};
    j.Begin();
    j.Num("t_ms", t_ms, 3);
    j.UInt("present_id", present_id);
    j.UInt("pub_seq", pub_seq);
    j.Int("slot", slot);
    j.Int("k", k);
    j.Int("m", m);
    j.Int("emitted", emitted);
    j.Int("coast", coast);
    j.Int("onex", onex);
    j.Int("gap", static_cast<int>(g_dm_f_gap));
    j.Int("reset", static_cast<int>(g_dm_f_reset));
    j.Num("content_ms", content_ms, 3);
    j.Num("sync_qpc_ms", sync_qpc_ms, 3);
    j.UInt("sync_refresh", sync_refresh);
    j.Num("out_vb", out_vb, 3);
    j.Num("phase", phase, 4);
    j.Num("total_ms", total_ms, 3);
    // v3.9/A17d：这一拍比目标晚了多少（t_present − next_tick）。A6 之后过冲不再被
    // 下一拍抵消，所以它是"呈现间隔偏置"的直接证据（第七轮 T2 中位 +0.3 ms，T1/T3 ≈ 0）。
    j.Num("late_ms", late_ms, 3);
    j.End();
    g_dm_f_gap = 0;
    g_dm_f_reset = 0;
}

