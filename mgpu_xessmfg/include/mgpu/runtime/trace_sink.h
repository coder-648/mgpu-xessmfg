#pragma once
// ============================================================================
//  mgpu / runtime / trace_sink.h —— P0 埋点（docs/rewrite/65 §5.2）
//
//  轻量 CSV 追踪 sink：环境变量开关（默认关）、内存缓冲、按 1 Hz / 阈值落盘，
//  避免热路径逐行 printf / 逐行 fwrite。
//    · env 值："1" → <MGPU_LOG_DIR>/<default_name>（无 MGPU_LOG_DIR 则当前目录）
//              其他非空/"0" → 直接作为路径（相对路径拼到 MGPU_LOG_DIR 下）
//    · 线程安全（mutex）；进程退出被强杀时最多丢最后 ~1 s 缓冲。
//  本头文件只依赖标准库（Windows/Linux 均可编译）。
// ============================================================================
#include <chrono>
#include <cstdarg>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <mutex>
#include <string>
#include <vector>

namespace mgpu::trace {

inline double mono_ms() {
    using namespace std::chrono;
    return duration<double, std::milli>(steady_clock::now().time_since_epoch()).count();
}

inline std::string dir_of(const std::string& path) {
    const size_t p = path.find_last_of("\\/");
    return (p == std::string::npos) ? std::string() : path.substr(0, p + 1);
}

inline bool looks_abs_path(const char* p) {
    if (p == nullptr || *p == 0) { return false; }
    if (p[0] == '/' || p[0] == '\\') { return true; }
    if (p[1] == ':') { return true; }                    // C:\...
    return false;
}

inline std::string trace_resolve_path(const char* env_val, const char* default_name) {
    if (env_val == nullptr || env_val[0] == 0 || std::strcmp(env_val, "0") == 0) { return {}; }
    std::string name = (std::strcmp(env_val, "1") == 0) ? std::string(default_name) : std::string(env_val);
    if (looks_abs_path(name.c_str())) { return name; }
    const char* ld = std::getenv("MGPU_LOG_DIR");
    if (ld != nullptr && ld[0] != 0) {
        std::string s(ld);
        if (!s.empty() && s.back() != '/' && s.back() != '\\') { s += '\\'; }
        s += name;
        return s;
    }
    return name;
}

class TraceSink {
public:
    TraceSink() = default;
    TraceSink(const char* env_name, const char* default_name, const char* header,
              const char* override_env = nullptr, const char* override_default = nullptr) {
        Init(env_name, default_name, header, override_env, override_default);
    }

    // override_env：若设置则用它（"1"→override_default），否则用 env_name/default_name
    void Init(const char* env_name, const char* default_name, const char* header,
              const char* override_env = nullptr, const char* override_default = nullptr) {
        std::lock_guard<std::mutex> lk(mu_);
        if (inited_) { return; }
        inited_ = true;
        std::string path;
        const char* ov = (override_env != nullptr) ? std::getenv(override_env) : nullptr;
        if (ov != nullptr && ov[0] != 0 && std::strcmp(ov, "0") != 0) {
            path = trace_resolve_path(ov, (override_default != nullptr) ? override_default : default_name);
        } else {
            const char* ev = std::getenv(env_name);
            path = trace_resolve_path(ev, default_name);
        }
        if (path.empty()) { on_ = false; return; }
        path_ = path;
        fp_ = std::fopen(path_.c_str(), "wb");
        if (fp_ == nullptr) { on_ = false; return; }
        on_ = true;
        if (header != nullptr && header[0] != 0) {
            std::fputs(header, fp_);
            std::fputc('\n', fp_);
            std::fflush(fp_);
        }
        last_flush_ms_ = mono_ms();
    }

    bool on() const { return on_; }
    const std::string& path() const { return path_; }

    // 周期调用：仅在有缓冲且距上次落盘 ≥1s 时 flush（低频事件 sink 不调 Row 也不会丢尾行）
    void Tick() {
        if (!on_) { return; }
        std::lock_guard<std::mutex> lk(mu_);
        if (fp_ != nullptr && !buf_.empty() && (mono_ms() - last_flush_ms_) >= 1000.0) {
            FlushLocked();
        }
    }

    void Row(const char* fmt, ...) {
        if (!on_) { return; }
        char tmp[1024];
        va_list ap;
        va_start(ap, fmt);
        const int n = std::vsnprintf(tmp, sizeof(tmp), fmt, ap);
        va_end(ap);
        std::lock_guard<std::mutex> lk(mu_);
        if (fp_ == nullptr) { return; }
        if (n > 0) {
            buf_.emplace_back(tmp, static_cast<size_t>(n < static_cast<int>(sizeof(tmp)) ? n : (sizeof(tmp) - 1)));
        }
        const double now = mono_ms();
        if (buf_.size() >= 128u || (now - last_flush_ms_) >= 1000.0) { FlushLocked(); }
    }

    void Flush() {
        std::lock_guard<std::mutex> lk(mu_);
        FlushLocked();
    }

    // 以指定全路径直接打开（生产端派生 events 文件用）
    void InitPath(const std::string& path, const char* header) {
        std::lock_guard<std::mutex> lk(mu_);
        if (inited_) { return; }
        inited_ = true;
        if (path.empty()) { on_ = false; return; }
        path_ = path;
        fp_ = std::fopen(path_.c_str(), "wb");
        if (fp_ == nullptr) { on_ = false; return; }
        on_ = true;
        if (header != nullptr && header[0] != 0) {
            std::fputs(header, fp_);
            std::fputc('\n', fp_);
            std::fflush(fp_);
        }
        last_flush_ms_ = mono_ms();
    }

private:
    void FlushLocked() {
        if (fp_ == nullptr || buf_.empty()) { last_flush_ms_ = mono_ms(); return; }
        for (const std::string& s : buf_) {
            std::fwrite(s.data(), 1, s.size(), fp_);
            std::fputc('\n', fp_);
        }
        std::fflush(fp_);
        buf_.clear();
        last_flush_ms_ = mono_ms();
    }

    mutable std::mutex mu_;
    bool on_ = false;
    bool inited_ = false;
    std::string path_;
    FILE* fp_ = nullptr;
    std::vector<std::string> buf_;
    double last_flush_ms_ = 0.0;
};

// ---------------------------------------------------------------- host（consumer）
inline TraceSink& host_pacing_trace() {
    static TraceSink s("MGPU_PACING_TRACE", "pacing_trace.csv",
        "t_us,batch_seq,frame_id,k_req,k_applied,in_iv_ms,iv_ema_ms,out_est,"
        "batch_period_ms,prep_ms,submit_ms,exec_ms,exec_seq,"
        "present_ms,present_begin_us,present_end_us,"
        "fs_sync_us,fs_refresh,fs_present,vper_batch_us,"
        "starve,drainfail,pairmiss,acq,credit_stall,skip,late,pll,"
        "df_lim_k,k_target,bufs,ring_avail,hr,flags,cap_fid");
    return s;
}
// ★ 2026-12-22 WGC 验证（docs/rewrite/70 §16）：每捕获一帧一行——把 WGC 的
//   SystemRelativeTime（捕获时刻）与 marker 时间（SL tag 时刻）、lane 到达、worker 取走
//   放进同一张表，离线可把 PresentEnd→WGC capture / capture→pickup 直接拆开。
//   MGPU_WGC_TRACE=1 -> <MGPU_LOG_DIR>/wgc_trace.csv
inline TraceSink& host_wgc_trace() {
    static TraceSink s("MGPU_WGC_TRACE", "wgc_trace.csv",
        "pickup_qpc_us,pickup_tick_ms,frame_id,marker_ms,sysrel_us,lane_arrive_ms,width,height,marker_ok");
    return s;
}
inline TraceSink& host_event_trace() {
    static TraceSink s("MGPU_EVENT_TRACE", "events_consumer.csv", "t_us,kind,detail");
    return s;
}
inline void host_event(uint64_t t_us, const char* kind, const char* fmt, ...) {
    TraceSink& ev = host_event_trace();
    if (!ev.on()) { return; }
    char detail[512];
    va_list ap;
    va_start(ap, fmt);
    std::vsnprintf(detail, sizeof(detail), fmt, ap);
    va_end(ap);
    ev.Row("%llu,%s,%s", static_cast<unsigned long long>(t_us), kind, detail);
}

constexpr const char* kLimTraceHeader =
    "t_enter_us,t_after_us,frame_seq,df_lim_k,pace_k,tick_us,next_before_us,next_after_us,"
    "wait_req_us,wait_act_us,resets,work_us,engage";

// ---------------------------------------------------------------- producer
// 2026-12-21 P1：翻转级显示真值（own presenter 每次 Present 一行）
inline TraceSink& flip_trace() {
    static TraceSink s("MGPU_FLIP_TRACE", "flip_trace.csv",
        "t_present_us,present_seq,batch_fv,frame_in_batch,k,is_real,hr,"
        "fs_sync_us,fs_refresh,fs_present,cap_fid,t_pcall_us,cs_ready_us");
    return s;
}

inline TraceSink& prod_lim_trace() {
    static TraceSink s("MGPU_LIM_TRACE", "lim_trace.csv", kLimTraceHeader);
    return s;
}
inline TraceSink& prod_event_trace() {
    static TraceSink s;
    static bool inited = false;
    if (!inited) {                       // 仅 producer present 线程首次调用
        inited = true;
        const char* lm = std::getenv("MGPU_LIM_TRACE");
        const bool lm_on = (lm != nullptr && lm[0] != 0 && std::strcmp(lm, "0") != 0);
        const char* ev = std::getenv("MGPU_PROD_EVENTS");
        const bool ev_on = (ev != nullptr && ev[0] != 0 && std::strcmp(ev, "0") != 0);
        if (lm_on || ev_on) {
            std::string path;
            if (ev_on) {
                path = trace_resolve_path(ev, "events_producer.csv");
            } else {
                const std::string lp = trace_resolve_path(lm, "lim_trace.csv");
                path = dir_of(lp) + "events_producer.csv";
            }
            s.InitPath(path, "t_us,kind,detail");
        }
    }
    return s;
}
inline void prod_event(uint64_t t_us, const char* kind, const char* fmt, ...) {
    TraceSink& ev = prod_event_trace();
    if (!ev.on()) { return; }
    char detail[512];
    va_list ap;
    va_start(ap, fmt);
    std::vsnprintf(detail, sizeof(detail), fmt, ap);
    va_end(ap);
    ev.Row("%llu,%s,%s", static_cast<unsigned long long>(t_us), kind, detail);
}

// ---------------------------------------------------------------- Reflex 观测（docs/rewrite/70 Step 0）
//   MGPU_REFLEX_LOG=1 -> reflex_sleep.csv（nvapi 低延迟接口调用与耗时；只观察、原样转发）
//   MGPU_PCL_TRACE=1  -> reflex_markers.csv（SL PCL / Reflex marker 时间线）
//   值也可以直接给绝对路径；相对名拼到 MGPU_LOG_DIR 下（与其它 trace 一致）。
inline TraceSink& prod_reflex_trace() {
    static TraceSink s("MGPU_REFLEX_LOG", "reflex_sleep.csv", "t_qpc_us,kind,thread_id,detail");
    return s;
}
inline TraceSink& prod_pcl_trace() {
    static TraceSink s("MGPU_PCL_TRACE", "reflex_markers.csv",
                       "t_qpc_us,marker,name,frame_id,thread_id");
    return s;
}

// ★ Step 1（docs/rewrite/70）：fakerFG（dxgi_hook）自己的 Present 事件 sink。
//   与 producer DLL 的 events_producer.csv **分开文件**：trace_sink.h 的静态 sink 是每个
//   DLL 各一份，两个 DLL 同时以 "wb" 打开同一个 MGPU_PROD_EVENTS 文件会互相截断/留空洞。
inline TraceSink& prod_present_trace() {
    static TraceSink s("MGPU_PRESENT_TRACE", "present_trace.csv", "t_us,kind,detail");
    return s;
}

}  // namespace mgpu::trace
