// ============================================================================
//  mgpu_xessmfg / runtime / perf_stage.h
//
//  55 §4 的 Phase 2 埋点出口：把"按环节的 GPU 时间"累加进 10 s 窗口，写
//  `%MGPU_LOG_DIR%\perf_stage.csv`：
//      t_s,side,stage,us_per_frame
//   · side = P（渲染卡/生产者 DLL）或 C（显示卡/consumer exe）；
//   · stage = enc_mv / enc_dp / enc_tail / conv / dec_up2 / hud /
//             pres_copy / pres_exec …；
//   · 生产者按**帧**计；消费者目前按**批**计（stamp 包住整批 prep/pres 列表），
//     文档里明确标注（55 §8）。
//
//  实现要点：DLL 和 exe 各有一份 static 状态（两个进程各写各的行）；
//  文件按 append 打开，空文件才写表头；10 s 一次 flush，不打断帧。
// ============================================================================
#pragma once
#ifdef _WIN32
#include <windows.h>
#include <cstdio>
#include <cstdlib>
#include <cstring>

namespace mgpu::perf {

struct StageAgg {
    char  key[32]{};       // "P/enc_mv"
    double sum_us = 0.0;
    unsigned long long n = 0;
};

inline StageAgg* slot() {
    static StageAgg s[32]{};
    return &s[0];
}
inline int& slot_n() { static int n = 0; return n; }
inline unsigned long long& t0_ms() { static unsigned long long v = 0; return v; }
inline double& t_s() { static double v = 0.0; return v; }
inline FILE*& file() { static FILE* f = nullptr; return f; }

inline FILE* open_stage_csv() {
    FILE*& f = file();
    if (f != nullptr) { return f; }
    const char* ld = std::getenv("MGPU_LOG_DIR");
    char path[512];
    std::snprintf(path, sizeof(path), "%s\\perf_stage.csv", (ld != nullptr) ? ld : ".");
    f = std::fopen(path, "a");
    if (f == nullptr) { return nullptr; }
    // ★ "a" 在 MSVC 上初始位置是 0，ftell 会误判为空文件；先 seek 到末尾。
    (void)std::fseek(f, 0, SEEK_END);
    if (std::ftell(f) == 0) {
        std::fprintf(f, "t_s,side,stage,us_per_frame\n");
        (void)std::fflush(f);
    }
    return f;
}

inline void flush_window(bool force) {
    if (t0_ms() == 0) { t0_ms() = GetTickCount64(); }
    const unsigned long long now = GetTickCount64();
    if (!force && now - t0_ms() < 10000ull) { return; }
    FILE* f = open_stage_csv();
    if (f == nullptr) { return; }
    t_s() += static_cast<double>(now - t0_ms()) / 1000.0;
    StageAgg* s = slot();
    for (int i = 0; i < slot_n(); ++i) {
        if (s[i].n == 0) { continue; }
        const char* slash = std::strchr(s[i].key, '/');
        const char side = (slash != nullptr) ? s[i].key[0] : '?';
        const char* stage = (slash != nullptr) ? (slash + 1) : s[i].key;
        std::fprintf(f, "%.0f,%c,%s,%.1f\n", t_s(), side, stage,
                     s[i].sum_us / static_cast<double>(s[i].n));
        s[i].sum_us = 0.0; s[i].n = 0;
    }
    (void)std::fflush(f);
    t0_ms() = now;
}

// side: "P"/"C"；stage: 固定字符串（会被拷进表里，生命周期不限）。
inline void stage_add(const char* side, const char* stage, double us) {
    if (side == nullptr || stage == nullptr || us < 0.0) { return; }
    StageAgg* s = slot();
    char key[32];
    std::snprintf(key, sizeof(key), "%s/%s", side, stage);
    for (int i = 0; i < slot_n(); ++i) {
        if (std::strcmp(s[i].key, key) == 0) {
            s[i].sum_us += us; ++s[i].n;
            flush_window(false);
            return;
        }
    }
    if (slot_n() >= 32) { return; }
    StageAgg& a = s[slot_n()++];
    std::snprintf(a.key, sizeof(a.key), "%s", key);
    a.sum_us = us; a.n = 1;
    flush_window(false);
}

}  // namespace mgpu::perf
#endif  // _WIN32
